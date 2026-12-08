#include "SteamSocketsTransport.h"
#include "SteamEndReason.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <limits>
#include <format>
#include <string>
#include <string_view>
#include <unordered_map>

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4996)
#endif
#include <steam/steam_api.h>
#include <steam/isteamnetworkingsockets.h>
#include <steam/isteamnetworkingutils.h>
#ifdef _MSC_VER
#pragma warning(pop)
#endif

static_assert(std::string_view(STEAMNETWORKINGSOCKETS_INTERFACE_VERSION) == "SteamNetworkingSockets012", "SteamSocketsTransport was tested with SteamNetworkingSockets012");
static_assert(std::string_view(STEAMNETWORKINGUTILS_INTERFACE_VERSION) == "SteamNetworkingUtils004", "SteamSocketsTransport was tested with SteamNetworkingUtils004");

namespace Dingo::Net
{

	namespace
	{
		constexpr int LANE_RELIABLE = 0;
		constexpr int LANE_UNRELIABLE = 1;
		constexpr int LANE_SEQUENCED = 2;
		constexpr int LANE_COUNT = 3;
		constexpr int END_NOT_IN_LOBBY = k_ESteamNetConnectionEnd_App_Min + 1;
		constexpr int END_BUSY = k_ESteamNetConnectionEnd_App_Min + 2;
		constexpr int END_SEND_FAILED = k_ESteamNetConnectionEnd_App_Min + 3;
		constexpr size_t SEQUENCE_BYTES = 2;
		constexpr int POLL_BATCH = 64;

		SteamNetworkingIdentity Identity(uint64_t steamId)
		{
			SteamNetworkingIdentity identity;
			identity.SetSteamID64(steamId);
			return identity;
		}
	}

	struct SteamSocketsTransport::Impl
	{
		struct Conn
		{
			uint64_t SteamId = 0;
			PeerId Peer = 0;
			bool LanesReady = false;
			bool LanesTried = false;
			bool LanesWarned = false;
			bool Verified = false;
			bool Announced = false;
			bool Ended = false;
			bool Freed = false;
			uint16_t SendSeq = 0;
			bool HasLast = false;
			uint16_t LastSeq = 0;
			bool WarnedShort = false;
			bool WarnedSend = false;
			PeerEvent EndEvent;
		};

		struct Waiting
		{
			uint64_t SteamId = 0;
			std::chrono::steady_clock::time_point Until;
		};

		ISteamNetworkingSockets* Sockets = nullptr;
		ISteamNetworkingUtils* Utils = nullptr;
		Allowed Allow;
		SteamSocketsParams Params;
		uint64_t Host = 0;
		HSteamListenSocket Listen = k_HSteamListenSocket_Invalid;
		HSteamNetPollGroup Group = k_HSteamNetPollGroup_Invalid;
		PeerId NextPeer = 1;
		std::unordered_map<HSteamNetConnection, Conn> Conns;
		std::unordered_map<PeerId, HSteamNetConnection> ByPeer;
		std::unordered_map<HSteamNetConnection, Waiting> Pending;
		std::vector<PeerEvent> Queued;
		bool Closed = false;

		SteamNetworkingConfigValue_t SendBuffer;

		int OptionCount() const
		{
			return Params.SendBufferBytes > 0 ? 1 : 0;
		}

		const SteamNetworkingConfigValue_t* Options()
		{
			if (Params.SendBufferBytes == 0) return nullptr;
			const size_t limit = static_cast<size_t>((std::numeric_limits<int32_t>::max)());
			SendBuffer.SetInt32(k_ESteamNetworkingConfig_SendBufferSize, static_cast<int32_t>((std::min)(Params.SendBufferBytes, limit)));
			return &SendBuffer;
		}

		static bool IsDead(ESteamNetworkingConnectionState state)
		{
			return state == k_ESteamNetworkingConnectionState_ClosedByPeer || state == k_ESteamNetworkingConnectionState_ProblemDetectedLocally;
		}

		bool IsClient() const
		{
			return Host != 0;
		}

		bool Alive() const
		{
			return !Params.IsAlive || Params.IsAlive();
		}

		bool Usable() const
		{
			return !Closed && Alive();
		}

		std::chrono::steady_clock::time_point Now() const
		{
			return Params.Clock ? Params.Clock() : std::chrono::steady_clock::now();
		}

		void Say(LogLevel level, const std::string& message) const
		{
			if (Params.Log) Params.Log(level, message);
		}

		Conn* Find(PeerId peer)
		{
			const auto byPeer = ByPeer.find(peer);
			if (byPeer == ByPeer.end()) return nullptr;
			const auto it = Conns.find(byPeer->second);
			return it == Conns.end() ? nullptr : &it->second;
		}

		HSteamNetConnection HandleOf(PeerId peer) const
		{
			const auto it = ByPeer.find(peer);
			return it == ByPeer.end() ? k_HSteamNetConnection_Invalid : it->second;
		}

		bool Adopt(HSteamNetConnection handle, uint64_t steamId)
		{
			const PeerId peer = NextPeer++;
			if (!Sockets->SetConnectionUserData(handle, static_cast<int64>(peer)) || !Sockets->SetConnectionPollGroup(handle, Group))
			{
				Say(LogLevel::Error, std::format("could not set up the Steam connection with {}", steamId));
				Sockets->CloseConnection(handle, 0, "setup failed", false);
				return false;
			}
			Conn& conn = Conns[handle];
			conn.SteamId = steamId;
			conn.Peer = peer;
			ByPeer[peer] = handle;
			return true;
		}

		bool Accept(HSteamNetConnection handle, uint64_t steamId)
		{
			if (Sockets->AcceptConnection(handle) != k_EResultOK)
			{
				Say(LogLevel::Warn, std::format("could not accept the Steam connection from {}", steamId));
				Sockets->CloseConnection(handle, 0, "accept failed", false);
				return false;
			}
			return Adopt(handle, steamId);
		}

		void End(Conn& conn, DisconnectReason reason, std::string detail)
		{
			conn.Ended = true;
			conn.EndEvent.Type = PeerEvent::Kind::Disconnected;
			conn.EndEvent.Peer = conn.Peer;
			conn.EndEvent.Reason = reason;
			conn.EndEvent.Detail = std::move(detail);
		}

		void EnsureLanes(HSteamNetConnection handle, Conn& conn, bool retry)
		{
			if (conn.LanesReady || (conn.LanesTried && !retry)) return;
			conn.LanesTried = true;
			if (Sockets->ConfigureConnectionLanes(handle, LANE_COUNT, nullptr, nullptr) == k_EResultOK)
			{
				conn.LanesReady = true;
				return;
			}
			if (!conn.LanesWarned)
			{
				conn.LanesWarned = true;
				Say(LogLevel::Error, std::format("could not configure the Steam lanes for {}", conn.SteamId));
			}
		}

		bool VerifyHost(HSteamNetConnection handle, Conn& conn)
		{
			if (!IsClient() || conn.Verified) return true;
			SteamNetConnectionInfo_t info;
			if (!Sockets->GetConnectionInfo(handle, &info)) return false;
			if (info.m_identityRemote.GetSteamID64() != Host)
			{
				Say(LogLevel::Error, std::format("Steam connected to {} instead of host {}", info.m_identityRemote.GetSteamID64(), Host));
				Sockets->CloseConnection(handle, 0, "unexpected host", false);
				conn.Freed = true;
				End(conn, DisconnectReason::ConnectFailed, "connected to an unexpected identity");
				return false;
			}
			conn.Verified = true;
			return true;
		}

		bool Announce(HSteamNetConnection handle, Conn& conn, std::vector<PeerEvent>& events, bool fromCallback)
		{
			if (!VerifyHost(handle, conn)) return false;
			EnsureLanes(handle, conn, fromCallback);
			if (conn.Announced) return true;
			conn.Announced = true;
			PeerEvent event;
			event.Type = PeerEvent::Kind::Connected;
			event.Peer = conn.Peer;
			events.push_back(std::move(event));
			return true;
		}

		void Forget(HSteamNetConnection handle)
		{
			const auto it = Conns.find(handle);
			if (it == Conns.end()) return;
			const PeerId peer = it->second.Peer;
			ByPeer.erase(peer);
			Conns.erase(it);
			std::erase_if(Queued, [peer](const PeerEvent& event) { return event.Peer == peer; });
		}

		STEAM_CALLBACK(Impl, OnStatus, SteamNetConnectionStatusChangedCallback_t);
	};

	void SteamSocketsTransport::Impl::OnStatus(SteamNetConnectionStatusChangedCallback_t* status)
	{
		if (!Usable()) return;
		const HSteamNetConnection handle = status->m_hConn;
		const SteamNetConnectionInfo_t& info = status->m_info;
		const ESteamNetworkingConnectionState state = info.m_eState;
		if (state == k_ESteamNetworkingConnectionState_None) return;

		const auto owned = Conns.find(handle);
		if (owned != Conns.end())
		{
			Conn& conn = owned->second;
			if (conn.Ended || conn.Freed) return;
			if (state == k_ESteamNetworkingConnectionState_Connected)
			{
				Announce(handle, conn, Queued, true);
			}
			else if (state == k_ESteamNetworkingConnectionState_ClosedByPeer || state == k_ESteamNetworkingConnectionState_ProblemDetectedLocally)
			{
				if (!conn.Announced)
				{
					if (info.m_eEndReason == END_NOT_IN_LOBBY)
						End(conn, DisconnectReason::ConnectFailed, "not in the lobby");
					else if (info.m_eEndReason == END_BUSY)
						End(conn, DisconnectReason::ConnectFailed, "the host is busy (too many pending connections)");
					else
						End(conn, DisconnectReason::ConnectFailed, std::format("STEAM {}: {}", static_cast<int>(info.m_eEndReason), info.m_szEndDebug));
				}
				else if (info.m_eEndReason == END_SEND_FAILED)
					End(conn, DisconnectReason::Error, "the peer closed the connection after a failed reliable send");
				else
					End(conn, Internal::MapEndReason(info.m_eEndReason), std::format("STEAM {}: {}", static_cast<int>(info.m_eEndReason), info.m_szEndDebug));
			}
			return;
		}

		const auto waiting = Pending.find(handle);
		if (waiting != Pending.end())
		{
			if (state == k_ESteamNetworkingConnectionState_ClosedByPeer || state == k_ESteamNetworkingConnectionState_ProblemDetectedLocally)
			{
				Sockets->CloseConnection(handle, 0, nullptr, false);
				Pending.erase(waiting);
			}
			return;
		}

		if (Listen == k_HSteamListenSocket_Invalid || info.m_hListenSocket != Listen) return;
		if (state != k_ESteamNetworkingConnectionState_Connecting && !IsDead(state)) return;

		SteamNetConnectionInfo_t current;
		if (!Sockets->GetConnectionInfo(handle, &current) || current.m_hListenSocket != Listen) return;
		if (IsDead(current.m_eState))
		{
			Sockets->CloseConnection(handle, 0, nullptr, false);
			return;
		}
		if (state != k_ESteamNetworkingConnectionState_Connecting || current.m_eState != k_ESteamNetworkingConnectionState_Connecting) return;

		const uint64_t from = info.m_identityRemote.GetSteamID64();
		if (!Allow)
		{
			Sockets->CloseConnection(handle, END_NOT_IN_LOBBY, "not in the lobby", false);
			return;
		}
		const bool allowed = Allow(from);
		if (!Usable()) return;
		if (allowed)
			Accept(handle, from);
		else if (Pending.size() >= Params.MaxPendingConnects)
		{
			Say(LogLevel::Warn, std::format("refused a Steam connection from {} (already {} waiting)", from, Params.MaxPendingConnects));
			Sockets->CloseConnection(handle, END_BUSY, "too many pending connections", false);
		}
		else
			Pending.emplace(handle, Waiting{ from, Now() + Params.AdmitWait });
	}

	std::unique_ptr<SteamSocketsTransport> SteamSocketsTransport::Listen(ISteamNetworkingSockets* sockets, ISteamNetworkingUtils* utils, Allowed allowed, SteamSocketsParams params)
	{
		if (!sockets || !utils || (params.IsAlive && !params.IsAlive())) return nullptr;
		sockets->InitAuthentication();
		utils->InitRelayNetworkAccess();

		std::unique_ptr<SteamSocketsTransport> t(new SteamSocketsTransport());
		t->m_Impl = std::make_unique<Impl>();
		Impl& impl = *t->m_Impl;
		impl.Sockets = sockets;
		impl.Utils = utils;
		impl.Allow = std::move(allowed);
		impl.Params = std::move(params);
		if (!impl.Allow) impl.Say(LogLevel::Warn, "Steam host has no `allowed` callback: every connection is refused");
		impl.Listen = sockets->CreateListenSocketP2P(impl.Params.VirtualPort, impl.OptionCount(), impl.Options());
		if (impl.Listen == k_HSteamListenSocket_Invalid)
		{
			impl.Say(LogLevel::Error, std::format("could not listen on Steam virtual port {}", impl.Params.VirtualPort));
			impl.Closed = true;
			return nullptr;
		}
		impl.Group = sockets->CreatePollGroup();
		if (impl.Group == k_HSteamNetPollGroup_Invalid)
		{
			impl.Say(LogLevel::Error, "could not create a Steam poll group");
			sockets->CloseListenSocket(impl.Listen);
			impl.Closed = true;
			return nullptr;
		}
		return t;
	}

	std::unique_ptr<SteamSocketsTransport> SteamSocketsTransport::Connect(ISteamNetworkingSockets* sockets, ISteamNetworkingUtils* utils, uint64_t hostSteamId, SteamSocketsParams params)
	{
		if (!sockets || !utils || hostSteamId == 0 || (params.IsAlive && !params.IsAlive())) return nullptr;
		sockets->InitAuthentication();
		utils->InitRelayNetworkAccess();

		std::unique_ptr<SteamSocketsTransport> t(new SteamSocketsTransport());
		t->m_Impl = std::make_unique<Impl>();
		Impl& impl = *t->m_Impl;
		impl.Sockets = sockets;
		impl.Utils = utils;
		impl.Params = std::move(params);
		impl.Host = hostSteamId;
		impl.Group = sockets->CreatePollGroup();
		if (impl.Group == k_HSteamNetPollGroup_Invalid)
		{
			impl.Say(LogLevel::Error, "could not create a Steam poll group");
			impl.Closed = true;
			return nullptr;
		}
		const HSteamNetConnection handle = sockets->ConnectP2P(Identity(hostSteamId), impl.Params.VirtualPort, impl.OptionCount(), impl.Options());
		if (handle == k_HSteamNetConnection_Invalid)
		{
			impl.Say(LogLevel::Error, std::format("could not connect to {} on Steam virtual port {}", hostSteamId, impl.Params.VirtualPort));
			sockets->DestroyPollGroup(impl.Group);
			impl.Closed = true;
			return nullptr;
		}
		if (!impl.Adopt(handle, hostSteamId))
		{
			sockets->DestroyPollGroup(impl.Group);
			impl.Closed = true;
			return nullptr;
		}
		return t;
	}

	SteamSocketsTransport::~SteamSocketsTransport()
	{
		Close();
	}

	uint64_t SteamSocketsTransport::SteamIdOf(PeerId peer) const
	{
		if (!m_Impl) return 0;
		const auto byPeer = m_Impl->ByPeer.find(peer);
		if (byPeer == m_Impl->ByPeer.end()) return 0;
		const auto it = m_Impl->Conns.find(byPeer->second);
		return it == m_Impl->Conns.end() ? 0 : it->second.SteamId;
	}

	TransportCapabilities SteamSocketsTransport::Capabilities() const
	{
		return { static_cast<size_t>(k_cbMaxSteamNetworkingSocketsMessageSizeSend), MAX_UNRELIABLE_BYTES, true, true };
	}

	void SteamSocketsTransport::SetSessionStartTest(SessionStartTest test)
	{
		(void)test;
	}

	void SteamSocketsTransport::Send(PeerId to, std::span<const uint8_t> data, Delivery delivery)
	{
		if (!m_Impl || !m_Impl->Usable()) return;
		Impl& impl = *m_Impl;
		if (IsUnreliable(delivery) && data.size() > MAX_UNRELIABLE_BYTES)
		{
			impl.Say(LogLevel::Error, std::format("dropped an unreliable packet of {} bytes (max {})", data.size(), MAX_UNRELIABLE_BYTES));
			return;
		}
		if (delivery == Delivery::Reliable && data.size() > static_cast<size_t>(k_cbMaxSteamNetworkingSocketsMessageSizeSend))
		{
			impl.Say(LogLevel::Error, std::format("dropped a reliable packet of {} bytes (max {})", data.size(), k_cbMaxSteamNetworkingSocketsMessageSizeSend));
			return;
		}
		const HSteamNetConnection handle = impl.HandleOf(to);
		const auto it = impl.Conns.find(handle);
		if (it == impl.Conns.end() || it->second.Ended || it->second.Freed) return;
		Impl::Conn& conn = it->second;
		if (delivery != Delivery::Reliable && !conn.LanesReady) return;

		const bool sequenced = delivery == Delivery::UnreliableSequenced;
		const size_t size = data.size() + (sequenced ? SEQUENCE_BYTES : 0);
		SteamNetworkingMessage_t* message = impl.Utils->AllocateMessage(static_cast<int>(size));
		if (!message)
		{
			impl.Say(LogLevel::Error, std::format("could not allocate a Steam message of {} bytes", size));
			return;
		}
		uint8_t* out = static_cast<uint8_t*>(message->m_pData);
		if (sequenced)
		{
			out[0] = static_cast<uint8_t>(conn.SendSeq & 0xFF);
			out[1] = static_cast<uint8_t>(conn.SendSeq >> 8);
			conn.SendSeq = static_cast<uint16_t>(conn.SendSeq + 1);
			out += SEQUENCE_BYTES;
		}
		if (!data.empty()) std::memcpy(out, data.data(), data.size());
		message->m_conn = handle;
		message->m_nFlags = delivery == Delivery::Reliable ? k_nSteamNetworkingSend_Reliable : k_nSteamNetworkingSend_UnreliableNoNagle;
		message->m_idxLane = static_cast<uint16>(delivery == Delivery::Reliable ? LANE_RELIABLE : (sequenced ? LANE_SEQUENCED : LANE_UNRELIABLE));

		int64 result = 0;
		impl.Sockets->SendMessages(1, &message, &result);
		if (result <= 0)
		{
			const int code = static_cast<int>(-result);
			if (delivery == Delivery::Reliable)
			{
				impl.Say(LogLevel::Error, std::format("Steam reliable send of {} bytes to {} failed (EResult {}); closing the connection", data.size(), conn.SteamId, code));
				impl.Sockets->CloseConnection(handle, END_SEND_FAILED, "reliable send failed", false);
				conn.Freed = true;
				impl.End(conn, DisconnectReason::Error, std::format("reliable send failed (EResult {})", code));
			}
			else if (!conn.WarnedSend)
			{
				conn.WarnedSend = true;
				impl.Say(LogLevel::Error, std::format("Steam send of {} bytes to {} failed (EResult {}); further failures on this connection are not logged", data.size(), conn.SteamId, code));
			}
			return;
		}
		BytesOut += data.size();
	}

	void SteamSocketsTransport::Poll(std::vector<Packet>& packets, std::vector<PeerEvent>& events)
	{
		if (!m_Impl || !m_Impl->Usable()) return;
		Impl& impl = *m_Impl;

		const auto now = impl.Now();
		std::vector<HSteamNetConnection> waiting;
		for (const auto& entry : impl.Pending) waiting.push_back(entry.first);
		for (const HSteamNetConnection handle : waiting)
		{
			auto it = impl.Pending.find(handle);
			if (it == impl.Pending.end()) continue;
			const Impl::Waiting entry = it->second;
			const bool allowed = impl.Allow && impl.Allow(entry.SteamId);
			if (!impl.Usable()) return;
			it = impl.Pending.find(handle);
			if (it == impl.Pending.end()) continue;
			if (allowed)
			{
				impl.Pending.erase(it);
				impl.Accept(handle, entry.SteamId);
			}
			else if (entry.Until <= now)
			{
				impl.Say(LogLevel::Warn, std::format("refused a Steam connection from {} (not in the lobby)", entry.SteamId));
				impl.Sockets->CloseConnection(handle, END_NOT_IN_LOBBY, "not in the lobby", false);
				impl.Pending.erase(it);
			}
		}

		for (PeerEvent& event : impl.Queued) events.push_back(std::move(event));
		impl.Queued.clear();

		SteamNetworkingMessage_t* messages[POLL_BATCH];
		size_t read = 0;
		bool drained = true;
		while (true)
		{
			const int count = impl.Sockets->ReceiveMessagesOnPollGroup(impl.Group, messages, POLL_BATCH);
			for (int i = 0; i < count; ++i)
			{
				SteamNetworkingMessage_t* m = messages[i];
				read += static_cast<size_t>(m->m_cbSize);
				const auto byPeer = impl.ByPeer.find(static_cast<PeerId>(m->m_nConnUserData));
				const auto found = byPeer == impl.ByPeer.end() ? impl.Conns.end() : impl.Conns.find(byPeer->second);
				if (found != impl.Conns.end() && !found->second.Freed)
				{
					Impl::Conn& conn = found->second;
					const uint8_t* bytes = static_cast<const uint8_t*>(m->m_pData);
					size_t size = static_cast<size_t>(m->m_cbSize);
					bool take = true;
					if (m->m_idxLane == LANE_SEQUENCED)
					{
						if (size < SEQUENCE_BYTES)
						{
							take = false;
							if (!conn.WarnedShort)
							{
								conn.WarnedShort = true;
								impl.Say(LogLevel::Warn, std::format("dropped a sequenced Steam packet of {} bytes from {} (too short for its sequence number)", size, conn.SteamId));
							}
						}
						else
						{
							const uint16_t seq = static_cast<uint16_t>(bytes[0] | (bytes[1] << 8));
							if (conn.HasLast && static_cast<int16_t>(static_cast<uint16_t>(seq - conn.LastSeq)) <= 0)
								take = false;
							else
							{
								conn.HasLast = true;
								conn.LastSeq = seq;
							}
							bytes += SEQUENCE_BYTES;
							size -= SEQUENCE_BYTES;
						}
					}
					if (take && impl.Announce(found->first, conn, events, false))
					{
						packets.push_back({ conn.Peer, std::vector<uint8_t>(bytes, bytes + size) });
						BytesIn += size;
					}
				}
				m->Release();
			}
			if (count < POLL_BATCH) break;
			if (read >= impl.Params.MaxReadBytesPerPoll)
			{
				drained = false;
				break;
			}
		}

		for (auto it = impl.Conns.begin(); drained && it != impl.Conns.end();)
		{
			Impl::Conn& conn = it->second;
			if (!conn.Ended)
			{
				++it;
				continue;
			}
			if (!conn.Freed) impl.Sockets->CloseConnection(it->first, 0, nullptr, false);
			if (conn.Announced || impl.IsClient()) events.push_back(std::move(conn.EndEvent));
			impl.ByPeer.erase(conn.Peer);
			it = impl.Conns.erase(it);
		}
	}

	void SteamSocketsTransport::Disconnect(PeerId peer)
	{
		if (!m_Impl || !m_Impl->Usable()) return;
		Impl& impl = *m_Impl;
		const HSteamNetConnection handle = impl.HandleOf(peer);
		const auto it = impl.Conns.find(handle);
		if (it == impl.Conns.end()) return;
		if (!it->second.Freed) impl.Sockets->CloseConnection(handle, 0, nullptr, true);
		impl.Forget(handle);
	}

	void SteamSocketsTransport::Close()
	{
		if (!m_Impl || m_Impl->Closed) return;
		Impl& impl = *m_Impl;
		impl.Closed = true;
		if (impl.Alive())
		{
			for (const auto& [handle, conn] : impl.Conns)
				if (!conn.Freed) impl.Sockets->CloseConnection(handle, 0, nullptr, true);
			for (const auto& [handle, waiting] : impl.Pending)
				impl.Sockets->CloseConnection(handle, 0, nullptr, false);
			if (impl.Listen != k_HSteamListenSocket_Invalid) impl.Sockets->CloseListenSocket(impl.Listen);
			if (impl.Group != k_HSteamNetPollGroup_Invalid) impl.Sockets->DestroyPollGroup(impl.Group);
		}
		impl.Conns.clear();
		impl.ByPeer.clear();
		impl.Pending.clear();
		impl.Queued.clear();
	}

	std::string SteamSocketsTransport::Describe() const
	{
		if (!m_Impl) return "steam sockets (off)";
		if (m_Impl->IsClient()) return std::format("steam sockets -> {} (vport {})", m_Impl->Host, m_Impl->Params.VirtualPort);
		return std::format("steam sockets host (vport {})", m_Impl->Params.VirtualPort);
	}

}
