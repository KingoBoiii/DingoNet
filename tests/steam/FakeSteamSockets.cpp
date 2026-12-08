#include "FakeSteamSockets.h"

#include "TestFramework.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <utility>

ISteamNetworkingSockets::~ISteamNetworkingSockets() {}
ISteamNetworkingUtils::~ISteamNetworkingUtils() {}

namespace FakeSteam
{

	namespace
	{

		int s_LiveMessages = 0;

		struct FakeMessage : SteamNetworkingMessage_t
		{
			Bytes Storage;
		};

		void ReportUnsupported(const char* name)
		{
			::TestFramework::ReportFailure(name, "unsupported call into the Steam fake", 0);
		}

	}

#define FAKE_UNSUPPORTED(value) 	{ 		Calls++; 		ReportUnsupported(__func__); 		return value; 	}

#define FAKE_UNSUPPORTED_VOID() 	{ 		Calls++; 		ReportUnsupported(__func__); 	}

	int LiveMessageCount()
	{
		return s_LiveMessages;
	}

	SteamNetworkingMessage_t* AllocateFakeMessage(int size)
	{
		auto* message = new FakeMessage();
		message->Storage.resize(static_cast<size_t>(size));
		message->m_pData = message->Storage.data();
		message->m_cbSize = size;
		message->m_pfnRelease = [](SteamNetworkingMessage_t* released)
		{
			s_LiveMessages--;
			delete static_cast<FakeMessage*>(released);
		};
		s_LiveMessages++;
		return message;
	}

	FakeSteamSockets::FakeSteamSockets(FakeSteamNetwork& network, uint64_t self)
		: m_Network(network), m_Self(self)
	{
	}

	void FakeSteamSockets::SetUnreliableFaults(uint16 lane, UnreliableFaults faults)
	{
		m_Faults[lane] = faults;
	}

	void FakeSteamSockets::Reseed(uint32_t seed)
	{
		m_Rng.seed(seed);
	}

	void FakeSteamSockets::FlushReorderBuffers()
	{
		for (auto& entry : m_Connections)
		{
			std::vector<uint16> lanes;
			for (const auto& held : entry.second.Reordering)
			{
				lanes.push_back(held.first);
			}
			for (uint16 lane : lanes)
			{
				FlushLane(entry.second, lane);
			}
		}
	}

	void FakeSteamSockets::BreakConnection(HSteamNetConnection conn, int endReason, const char* debug, bool notifyPeer)
	{
		Connection* connection = Find(conn);
		if (connection && IsLive(*connection))
		{
			const uint64_t remote = connection->Remote;
			const HSteamNetConnection peerHandle = connection->Peer;
			connection->EndReason = endReason;
			connection->EndDebug = debug;
			connection->Inbox.clear();
			connection->Outgoing.clear();
			connection->Reordering.clear();
			SetState(conn, *connection, k_ESteamNetworkingConnectionState_ProblemDetectedLocally);
			if (notifyPeer)
			{
				if (FakeSteamSockets* peer = m_Network.FindSockets(remote))
				{
					peer->BreakConnection(peerHandle, k_ESteamNetConnectionEnd_Misc_Timeout, "peer vanished");
				}
			}
		}
	}

	void FakeSteamSockets::CloseAll()
	{
		for (HSteamNetConnection handle : Connections())
		{
			DestroyConnection(handle, 0, "", false);
		}
		m_Listens.clear();
		m_Groups.clear();
	}

	void FakeSteamSockets::ExpirePending()
	{
		for (HSteamNetConnection handle : Connections())
		{
			const Connection* connection = Find(handle);
			if (connection && connection->Incoming && connection->State == k_ESteamNetworkingConnectionState_Connecting
				&& m_Network.Now() - connection->Created >= CONNECT_TIMEOUT)
			{
				BreakConnection(handle, k_ESteamNetConnectionEnd_Misc_Timeout, "connect timed out", true);
			}
		}
	}

	bool FakeSteamSockets::Exists(HSteamNetConnection conn) const
	{
		return Find(conn) != nullptr;
	}

	ESteamNetworkingConnectionState FakeSteamSockets::StateOf(HSteamNetConnection conn) const
	{
		const Connection* connection = Find(conn);
		return connection ? connection->State : k_ESteamNetworkingConnectionState_None;
	}

	std::vector<HSteamNetConnection> FakeSteamSockets::Connections() const
	{
		std::vector<HSteamNetConnection> handles;
		for (const auto& entry : m_Connections)
		{
			handles.push_back(entry.first);
		}
		return handles;
	}

	bool FakeSteamSockets::IsLive(const Connection& connection)
	{
		return connection.State == k_ESteamNetworkingConnectionState_Connecting || connection.State == k_ESteamNetworkingConnectionState_Connected;
	}

	FakeSteamSockets::Connection* FakeSteamSockets::Find(HSteamNetConnection conn)
	{
		const auto it = m_Connections.find(conn);
		return it == m_Connections.end() ? nullptr : &it->second;
	}

	const FakeSteamSockets::Connection* FakeSteamSockets::Find(HSteamNetConnection conn) const
	{
		const auto it = m_Connections.find(conn);
		return it == m_Connections.end() ? nullptr : &it->second;
	}

	void FakeSteamSockets::SetState(HSteamNetConnection handle, Connection& connection, ESteamNetworkingConnectionState state)
	{
		const ESteamNetworkingConnectionState old = connection.State;
		connection.State = state;
		Post(handle, connection, old);
	}

	void FakeSteamSockets::Post(HSteamNetConnection handle, const Connection& connection, ESteamNetworkingConnectionState oldState)
	{
		SteamNetConnectionStatusChangedCallback_t callback;
		std::memset(&callback, 0, sizeof(callback));
		callback.m_hConn = handle;
		callback.m_eOldState = oldState;
		SteamNetConnectionInfo_t& info = callback.m_info;
		info.m_identityRemote.Clear();
		info.m_identityRemote.SetSteamID64(connection.Remote);
		info.m_nUserData = connection.UserData;
		info.m_hListenSocket = connection.Listen;
		info.m_eState = connection.State;
		info.m_eEndReason = connection.EndReason;
		std::snprintf(info.m_szEndDebug, sizeof(info.m_szEndDebug), "%s", connection.EndDebug.c_str());
		m_Network.m_Callbacks.push_back(callback);
	}

	HSteamNetConnection FakeSteamSockets::AcceptIncoming(uint64_t from, HSteamNetConnection peer, HSteamListenSocket listen)
	{
		const HSteamNetConnection handle = m_Network.NextHandle();
		Connection& connection = m_Connections[handle];
		connection.Remote = from;
		connection.Peer = peer;
		connection.Listen = listen;
		connection.Incoming = true;
		const auto buffer = m_ListenSendBuffers.find(listen);
		connection.SendBuffer = buffer == m_ListenSendBuffers.end() ? 0 : buffer->second;
		connection.Created = m_Network.Now();
		SetState(handle, connection, k_ESteamNetworkingConnectionState_Connecting);
		return handle;
	}

	void FakeSteamSockets::PeerAccepted(HSteamNetConnection handle)
	{
		Connection* connection = Find(handle);
		if (!connection || connection->State != k_ESteamNetworkingConnectionState_Connecting)
		{
			return;
		}
		SetState(handle, *connection, k_ESteamNetworkingConnectionState_Connected);
		std::vector<Inbound> outgoing = std::move(connection->Outgoing);
		connection->Outgoing.clear();
		for (Inbound& message : outgoing)
		{
			Transmit(*connection, std::move(message));
		}
	}

	void FakeSteamSockets::PeerClosed(HSteamNetConnection handle, int reason, const std::string& debug, bool linger)
	{
		Connection* connection = Find(handle);
		if (!connection || !IsLive(*connection))
		{
			return;
		}
		std::erase_if(connection->Inbox, [linger](const Inbound& message) { return !(linger && (message.Flags & k_nSteamNetworkingSend_Reliable)); });
		connection->Outgoing.clear();
		connection->Reordering.clear();
		connection->EndReason = reason;
		connection->EndDebug = debug;
		SetState(handle, *connection, k_ESteamNetworkingConnectionState_ClosedByPeer);
	}

	void FakeSteamSockets::DestroyConnection(HSteamNetConnection handle, int reason, const std::string& debug, bool linger)
	{
		const auto it = m_Connections.find(handle);
		if (it == m_Connections.end())
		{
			return;
		}
		Connection& connection = it->second;
		if (IsLive(connection))
		{
			if (FakeSteamSockets* peer = m_Network.FindSockets(connection.Remote))
			{
				peer->PeerClosed(connection.Peer, reason != 0 ? reason : k_ESteamNetConnectionEnd_App_Generic, debug, linger);
			}
		}
		const ESteamNetworkingConnectionState old = connection.State;
		connection.State = k_ESteamNetworkingConnectionState_None;
		Post(handle, connection, old);
		m_Connections.erase(it);
	}

	EResult FakeSteamSockets::Submit(HSteamNetConnection handle, const void* data, size_t size, int flags, uint16 lane, int64* outNumber)
	{
		Connection* connection = Find(handle);
		if (!connection)
		{
			return k_EResultNoConnection;
		}
		const bool held = connection->State == k_ESteamNetworkingConnectionState_Connecting && !connection->Incoming;
		if (connection->State != k_ESteamNetworkingConnectionState_Connected && !held)
		{
			return IsLive(*connection) ? k_EResultInvalidState : k_EResultNoConnection;
		}
		if (lane >= connection->Lanes || size > static_cast<size_t>(k_cbMaxSteamNetworkingSocketsMessageSizeSend))
		{
			return k_EResultInvalidParam;
		}
		if (connection->FailWith != k_EResultOK)
		{
			return connection->FailWith;
		}
		if (connection->SendBuffer > 0 && UnreadBytesToPeer(*connection) + size > static_cast<size_t>(connection->SendBuffer))
		{
			return k_EResultLimitExceeded;
		}
		Inbound message;
		const auto* bytes = static_cast<const uint8_t*>(data);
		message.Data.assign(bytes, bytes + size);
		message.Flags = flags;
		message.Lane = lane;
		message.Number = connection->NextNumber++;
		if (outNumber)
		{
			*outNumber = message.Number;
		}
		Sent.push_back({ handle, lane, flags, message.Data });
		if (held)
		{
			connection->Outgoing.push_back(std::move(message));
		}
		else
		{
			Transmit(*connection, std::move(message));
		}
		return k_EResultOK;
	}

	void FakeSteamSockets::Transmit(Connection& from, Inbound message)
	{
		if (!(message.Flags & k_nSteamNetworkingSend_Reliable))
		{
			const auto it = m_Faults.find(message.Lane);
			if (it != m_Faults.end())
			{
				const UnreliableFaults faults = it->second;
				if (faults.DropRate > 0.0 && static_cast<double>(m_Rng()) / 4294967296.0 < faults.DropRate)
				{
					return;
				}
				if (faults.ReorderWindow > 1)
				{
					const uint16 lane = message.Lane;
					std::vector<Inbound>& held = from.Reordering[lane];
					held.push_back(std::move(message));
					if (held.size() >= faults.ReorderWindow)
					{
						FlushLane(from, lane);
					}
					return;
				}
			}
		}
		Enqueue(from, std::move(message));
	}

	void FakeSteamSockets::FlushLane(Connection& from, uint16 lane)
	{
		const auto it = from.Reordering.find(lane);
		if (it == from.Reordering.end())
		{
			return;
		}
		std::vector<Inbound> held = std::move(it->second);
		from.Reordering.erase(it);
		for (auto message = held.rbegin(); message != held.rend(); ++message)
		{
			Enqueue(from, std::move(*message));
		}
	}

	void FakeSteamSockets::Enqueue(const Connection& from, Inbound message)
	{
		FakeSteamSockets* peer = m_Network.FindSockets(from.Remote);
		Connection* target = peer ? peer->Find(from.Peer) : nullptr;
		if (!target || !IsLive(*target))
		{
			return;
		}
		message.Arrival = m_Network.NextArrival();
		target->Inbox.push_back(std::move(message));
	}

	SteamNetworkingMessage_t* FakeSteamSockets::Materialize(HSteamNetConnection handle, const Connection& connection, Inbound message) const
	{
		SteamNetworkingMessage_t* out = AllocateFakeMessage(static_cast<int>(message.Data.size()));
		if (!message.Data.empty())
		{
			std::memcpy(out->m_pData, message.Data.data(), message.Data.size());
		}
		out->m_conn = handle;
		out->m_identityPeer.Clear();
		out->m_identityPeer.SetSteamID64(connection.Remote);
		out->m_nConnUserData = connection.UserData;
		out->m_usecTimeReceived = m_Network.Now();
		out->m_nMessageNumber = message.Number;
		out->m_nFlags = message.Flags & k_nSteamNetworkingSend_Reliable;
		out->m_idxLane = message.Lane;
		return out;
	}

	int FakeSteamSockets::SendBufferOf(int options, const SteamNetworkingConfigValue_t* values)
	{
		int bytes = 0;
		for (int i = 0; i < options; i++)
		{
			if (values[i].m_eValue == k_ESteamNetworkingConfig_SendBufferSize && values[i].m_eDataType == k_ESteamNetworkingConfig_Int32)
			{
				bytes = values[i].m_val.m_int32;
			}
			else
			{
				ReportUnsupported("an option other than SendBufferSize");
			}
		}
		return bytes;
	}

	void FakeSteamSockets::SetSendBuffer(HSteamNetConnection conn, int bytes)
	{
		if (Connection* connection = Find(conn))
		{
			connection->SendBuffer = bytes;
		}
	}

	void FakeSteamSockets::FailSends(HSteamNetConnection conn, EResult result)
	{
		if (Connection* connection = Find(conn))
		{
			connection->FailWith = result;
		}
	}

	size_t FakeSteamSockets::UnreadBytesToPeer(const Connection& connection) const
	{
		size_t bytes = 0;
		for (const Inbound& message : connection.Outgoing)
		{
			bytes += message.Data.size();
		}
		if (const FakeSteamSockets* remote = m_Network.FindSockets(connection.Remote))
		{
			if (const Connection* peer = remote->Find(connection.Peer))
			{
				for (const Inbound& message : peer->Inbox)
				{
					bytes += message.Data.size();
				}
			}
		}
		return bytes;
	}

	HSteamListenSocket FakeSteamSockets::CreateListenSocketP2P(int virtualPort, int options, const SteamNetworkingConfigValue_t* values)
	{
		Calls++;
		const int sendBuffer = SendBufferOf(options, values);
		if (options > 0) LastListenSendBuffer = sendBuffer;
		for (const auto& entry : m_Listens)
		{
			if (entry.second == virtualPort)
			{
				return 0;
			}
		}
		const HSteamListenSocket socket = m_Network.NextHandle();
		m_Listens[socket] = virtualPort;
		m_ListenSendBuffers[socket] = sendBuffer;
		return socket;
	}

	HSteamNetConnection FakeSteamSockets::ConnectP2P(const SteamNetworkingIdentity& remote, int virtualPort, int options, const SteamNetworkingConfigValue_t* values)
	{
		Calls++;
		const int sendBuffer = SendBufferOf(options, values);
		if (options > 0) LastConnectSendBuffer = sendBuffer;
		if (remote.m_eType != k_ESteamNetworkingIdentityType_SteamID)
		{
			return 0;
		}
		const uint64_t target = remote.GetSteamID64();
		const HSteamNetConnection handle = m_Network.NextHandle();
		Connection& connection = m_Connections[handle];
		connection.Remote = target;
		connection.SendBuffer = sendBuffer;
		SetState(handle, connection, k_ESteamNetworkingConnectionState_Connecting);

		FakeSteamSockets* peer = target != m_Self ? m_Network.FindSockets(target) : nullptr;
		HSteamListenSocket listen = 0;
		if (peer)
		{
			for (const auto& entry : peer->m_Listens)
			{
				if (entry.second == virtualPort)
				{
					listen = entry.first;
				}
			}
		}
		if (listen == 0)
		{
			connection.EndReason = k_ESteamNetConnectionEnd_Misc_Timeout;
			connection.EndDebug = "no listener";
			SetState(handle, connection, k_ESteamNetworkingConnectionState_ProblemDetectedLocally);
			return handle;
		}
		connection.Peer = peer->AcceptIncoming(m_Self, handle, listen);
		return handle;
	}

	EResult FakeSteamSockets::AcceptConnection(HSteamNetConnection conn)
	{
		Calls++;
		Connection* connection = Find(conn);
		if (!connection)
		{
			return k_EResultInvalidParam;
		}
		if (!connection->Incoming || connection->State != k_ESteamNetworkingConnectionState_Connecting)
		{
			return k_EResultInvalidState;
		}
		SetState(conn, *connection, k_ESteamNetworkingConnectionState_Connected);
		if (FakeSteamSockets* peer = m_Network.FindSockets(connection->Remote))
		{
			peer->PeerAccepted(connection->Peer);
		}
		return k_EResultOK;
	}

	bool FakeSteamSockets::CloseConnection(HSteamNetConnection conn, int reason, const char* debug, bool linger)
	{
		Calls++;
		if (!Find(conn))
		{
			WastedCloses++;
			return false;
		}
		DestroyConnection(conn, reason, debug ? debug : "", linger);
		return true;
	}

	bool FakeSteamSockets::CloseListenSocket(HSteamListenSocket socket)
	{
		Calls++;
		if (m_Listens.erase(socket) == 0)
		{
			return false;
		}
		std::vector<HSteamNetConnection> accepted;
		for (const auto& entry : m_Connections)
		{
			if (entry.second.Listen == socket)
			{
				accepted.push_back(entry.first);
			}
		}
		for (HSteamNetConnection handle : accepted)
		{
			DestroyConnection(handle, k_ESteamNetConnectionEnd_App_Generic, "listen socket closed", false);
		}
		return true;
	}

	bool FakeSteamSockets::SetConnectionUserData(HSteamNetConnection conn, int64 userData)
	{
		Calls++;
		Connection* connection = Find(conn);
		if (!connection)
		{
			return false;
		}
		connection->UserData = userData;
		return true;
	}

	int64 FakeSteamSockets::GetConnectionUserData(HSteamNetConnection conn)
	{
		Calls++;
		const Connection* connection = Find(conn);
		return connection ? connection->UserData : -1;
	}

	void FakeSteamSockets::SetConnectionName(HSteamNetConnection, const char*)
	FAKE_UNSUPPORTED_VOID()

	bool FakeSteamSockets::GetConnectionName(HSteamNetConnection, char*, int)
	FAKE_UNSUPPORTED(false)

	EResult FakeSteamSockets::SendMessageToConnection(HSteamNetConnection conn, const void* data, uint32 size, int flags, int64* outNumber)
	{
		Calls++;
		return Submit(conn, data, size, flags, 0, outNumber);
	}

	void FakeSteamSockets::SendMessages(int count, SteamNetworkingMessage_t* const* messages, int64* outNumberOrResult)
	{
		Calls++;
		for (int i = 0; i < count; i++)
		{
			SteamNetworkingMessage_t* message = messages[i];
			int64 number = 0;
			const EResult result = Submit(message->m_conn, message->m_pData, static_cast<size_t>(message->m_cbSize), message->m_nFlags, message->m_idxLane, &number);
			if (outNumberOrResult)
			{
				outNumberOrResult[i] = result == k_EResultOK ? number : -static_cast<int64>(result);
			}
			message->Release();
		}
	}

	EResult FakeSteamSockets::FlushMessagesOnConnection(HSteamNetConnection conn)
	{
		Calls++;
		return Find(conn) ? k_EResultOK : k_EResultNoConnection;
	}

	int FakeSteamSockets::ReceiveMessagesOnConnection(HSteamNetConnection conn, SteamNetworkingMessage_t** out, int max)
	{
		Calls++;
		Connection* connection = Find(conn);
		if (!connection)
		{
			return -1;
		}
		if (connection->Group != 0)
		{
			ReportUnsupported("ReceiveMessagesOnConnection on a connection in a poll group");
			return 0;
		}
		int count = 0;
		while (count < max && !connection->Inbox.empty())
		{
			Inbound message = std::move(connection->Inbox.front());
			connection->Inbox.pop_front();
			out[count++] = Materialize(conn, *connection, std::move(message));
		}
		return count;
	}

	bool FakeSteamSockets::GetConnectionInfo(HSteamNetConnection conn, SteamNetConnectionInfo_t* info)
	{
		Calls++;
		const Connection* connection = Find(conn);
		if (!connection)
		{
			return false;
		}
		std::memset(info, 0, sizeof(*info));
		info->m_identityRemote.SetSteamID64(connection->Remote);
		info->m_nUserData = connection->UserData;
		info->m_hListenSocket = connection->Listen;
		info->m_eState = connection->State;
		info->m_eEndReason = connection->EndReason;
		std::snprintf(info->m_szEndDebug, sizeof(info->m_szEndDebug), "%s", connection->EndDebug.c_str());
		return true;
	}

	EResult FakeSteamSockets::GetConnectionRealTimeStatus(HSteamNetConnection, SteamNetConnectionRealTimeStatus_t*, int, SteamNetConnectionRealTimeLaneStatus_t*)
	FAKE_UNSUPPORTED(k_EResultFail)

	int FakeSteamSockets::GetDetailedConnectionStatus(HSteamNetConnection, char*, int)
	FAKE_UNSUPPORTED(-1)

	bool FakeSteamSockets::GetListenSocketAddress(HSteamListenSocket, SteamNetworkingIPAddr*)
	FAKE_UNSUPPORTED(false)

	bool FakeSteamSockets::CreateSocketPair(HSteamNetConnection*, HSteamNetConnection*, bool, const SteamNetworkingIdentity*, const SteamNetworkingIdentity*)
	FAKE_UNSUPPORTED(false)

	EResult FakeSteamSockets::ConfigureConnectionLanes(HSteamNetConnection conn, int lanes, const int*, const uint16*)
	{
		Calls++;
		Connection* connection = Find(conn);
		if (!connection || !IsLive(*connection))
		{
			return k_EResultNoConnection;
		}
		if (lanes < 1 || lanes > 255)
		{
			return k_EResultInvalidParam;
		}
		connection->Lanes = lanes;
		return k_EResultOK;
	}

	bool FakeSteamSockets::GetIdentity(SteamNetworkingIdentity* identity)
	{
		Calls++;
		identity->Clear();
		identity->SetSteamID64(m_Self);
		return true;
	}

	ESteamNetworkingAvailability FakeSteamSockets::InitAuthentication()
	{
		Calls++;
		return k_ESteamNetworkingAvailability_Current;
	}

	ESteamNetworkingAvailability FakeSteamSockets::GetAuthenticationStatus(SteamNetAuthenticationStatus_t*)
	FAKE_UNSUPPORTED(k_ESteamNetworkingAvailability_Unknown)

	HSteamNetPollGroup FakeSteamSockets::CreatePollGroup()
	{
		Calls++;
		const HSteamNetPollGroup group = m_Network.NextHandle();
		m_Groups[group] = true;
		return group;
	}

	bool FakeSteamSockets::DestroyPollGroup(HSteamNetPollGroup group)
	{
		Calls++;
		if (m_Groups.erase(group) == 0)
		{
			return false;
		}
		for (auto& entry : m_Connections)
		{
			if (entry.second.Group == group)
			{
				entry.second.Group = 0;
			}
		}
		return true;
	}

	bool FakeSteamSockets::SetConnectionPollGroup(HSteamNetConnection conn, HSteamNetPollGroup group)
	{
		Calls++;
		Connection* connection = Find(conn);
		if (!connection || (group != 0 && !m_Groups.contains(group)))
		{
			return false;
		}
		connection->Group = group;
		return true;
	}

	int FakeSteamSockets::ReceiveMessagesOnPollGroup(HSteamNetPollGroup group, SteamNetworkingMessage_t** out, int max)
	{
		Calls++;
		if (!m_Groups.contains(group))
		{
			return -1;
		}
		int count = 0;
		while (count < max)
		{
			HSteamNetConnection bestHandle = 0;
			Connection* best = nullptr;
			for (auto& entry : m_Connections)
			{
				Connection& candidate = entry.second;
				if (candidate.Group == group && !candidate.Inbox.empty() && (!best || candidate.Inbox.front().Arrival < best->Inbox.front().Arrival))
				{
					best = &candidate;
					bestHandle = entry.first;
				}
			}
			if (!best)
			{
				break;
			}
			Inbound message = std::move(best->Inbox.front());
			best->Inbox.pop_front();
			out[count++] = Materialize(bestHandle, *best, std::move(message));
		}
		return count;
	}

	bool FakeSteamSockets::ReceivedRelayAuthTicket(const void*, int, SteamDatagramRelayAuthTicket*)
	FAKE_UNSUPPORTED(false)

	int FakeSteamSockets::FindRelayAuthTicketForServer(const SteamNetworkingIdentity&, int, SteamDatagramRelayAuthTicket*)
	FAKE_UNSUPPORTED(0)

	HSteamNetConnection FakeSteamSockets::ConnectToHostedDedicatedServer(const SteamNetworkingIdentity&, int, int, const SteamNetworkingConfigValue_t*)
	FAKE_UNSUPPORTED(0)

	uint16 FakeSteamSockets::GetHostedDedicatedServerPort()
	FAKE_UNSUPPORTED(0)

	SteamNetworkingPOPID FakeSteamSockets::GetHostedDedicatedServerPOPID()
	FAKE_UNSUPPORTED(0)

	EResult FakeSteamSockets::GetHostedDedicatedServerAddress(SteamDatagramHostedAddress*)
	FAKE_UNSUPPORTED(k_EResultFail)

	HSteamListenSocket FakeSteamSockets::CreateHostedDedicatedServerListenSocket(int, int, const SteamNetworkingConfigValue_t*)
	FAKE_UNSUPPORTED(0)

	EResult FakeSteamSockets::GetGameCoordinatorServerLogin(SteamDatagramGameCoordinatorServerLogin*, int*, void*)
	FAKE_UNSUPPORTED(k_EResultFail)

	HSteamNetConnection FakeSteamSockets::ConnectP2PCustomSignaling(ISteamNetworkingConnectionSignaling*, const SteamNetworkingIdentity*, int, int, const SteamNetworkingConfigValue_t*)
	FAKE_UNSUPPORTED(0)

	bool FakeSteamSockets::ReceivedP2PCustomSignal(const void*, int, ISteamNetworkingSignalingRecvContext*)
	FAKE_UNSUPPORTED(false)

	bool FakeSteamSockets::GetCertificateRequest(int*, void*, SteamNetworkingErrMsg&)
	FAKE_UNSUPPORTED(false)

	bool FakeSteamSockets::SetCertificate(const void*, int, SteamNetworkingErrMsg&)
	FAKE_UNSUPPORTED(false)

	void FakeSteamSockets::ResetIdentity(const SteamNetworkingIdentity*)
	FAKE_UNSUPPORTED_VOID()

	void FakeSteamSockets::RunCallbacks()
	FAKE_UNSUPPORTED_VOID()

	bool FakeSteamSockets::BeginAsyncRequestFakeIP(int)
	FAKE_UNSUPPORTED(false)

	void FakeSteamSockets::GetFakeIP(int, SteamNetworkingFakeIPResult_t*)
	FAKE_UNSUPPORTED_VOID()

	HSteamListenSocket FakeSteamSockets::CreateListenSocketP2PFakeIP(int, int, const SteamNetworkingConfigValue_t*)
	FAKE_UNSUPPORTED(0)

	EResult FakeSteamSockets::GetRemoteFakeIPForConnection(HSteamNetConnection, SteamNetworkingIPAddr*)
	FAKE_UNSUPPORTED(k_EResultFail)

	ISteamNetworkingFakeUDPPort* FakeSteamSockets::CreateFakeUDPPort(int)
	FAKE_UNSUPPORTED(nullptr)

	HSteamListenSocket FakeSteamSockets::CreateListenSocketIP(const SteamNetworkingIPAddr&, int, const SteamNetworkingConfigValue_t*)
	FAKE_UNSUPPORTED(0)

	HSteamNetConnection FakeSteamSockets::ConnectByIPAddress(const SteamNetworkingIPAddr&, int, const SteamNetworkingConfigValue_t*)
	FAKE_UNSUPPORTED(0)

	FakeSteamUtils::FakeSteamUtils(FakeSteamNetwork& network)
		: m_Network(network)
	{
	}

	SteamNetworkingMessage_t* FakeSteamUtils::AllocateMessage(int size)
	{
		Calls++;
		return AllocateFakeMessage(size);
	}

	ESteamNetworkingAvailability FakeSteamUtils::GetRelayNetworkStatus(SteamRelayNetworkStatus_t* details)
	{
		Calls++;
		if (details)
		{
			std::memset(details, 0, sizeof(*details));
			details->m_eAvail = k_ESteamNetworkingAvailability_Current;
			details->m_eAvailNetworkConfig = k_ESteamNetworkingAvailability_Current;
			details->m_eAvailAnyRelay = k_ESteamNetworkingAvailability_Current;
		}
		return k_ESteamNetworkingAvailability_Current;
	}

	float FakeSteamUtils::GetLocalPingLocation(SteamNetworkPingLocation_t&)
	FAKE_UNSUPPORTED(-1.0f)

	int FakeSteamUtils::EstimatePingTimeBetweenTwoLocations(const SteamNetworkPingLocation_t&, const SteamNetworkPingLocation_t&)
	FAKE_UNSUPPORTED(-1)

	int FakeSteamUtils::EstimatePingTimeFromLocalHost(const SteamNetworkPingLocation_t&)
	FAKE_UNSUPPORTED(-1)

	void FakeSteamUtils::ConvertPingLocationToString(const SteamNetworkPingLocation_t&, char*, int)
	FAKE_UNSUPPORTED_VOID()

	bool FakeSteamUtils::ParsePingLocationString(const char*, SteamNetworkPingLocation_t&)
	FAKE_UNSUPPORTED(false)

	bool FakeSteamUtils::CheckPingDataUpToDate(float)
	{
		Calls++;
		return true;
	}

	int FakeSteamUtils::GetPingToDataCenter(SteamNetworkingPOPID, SteamNetworkingPOPID*)
	FAKE_UNSUPPORTED(-1)

	int FakeSteamUtils::GetDirectPingToPOP(SteamNetworkingPOPID)
	FAKE_UNSUPPORTED(-1)

	int FakeSteamUtils::GetPOPCount()
	FAKE_UNSUPPORTED(0)

	int FakeSteamUtils::GetPOPList(SteamNetworkingPOPID*, int)
	FAKE_UNSUPPORTED(0)

	SteamNetworkingMicroseconds FakeSteamUtils::GetLocalTimestamp()
	{
		Calls++;
		return m_Network.Now();
	}

	void FakeSteamUtils::SetDebugOutputFunction(ESteamNetworkingSocketsDebugOutputType, FSteamNetworkingSocketsDebugOutput)
	FAKE_UNSUPPORTED_VOID()

	ESteamNetworkingFakeIPType FakeSteamUtils::GetIPv4FakeIPType(uint32)
	FAKE_UNSUPPORTED(k_ESteamNetworkingFakeIPType_Invalid)

	EResult FakeSteamUtils::GetRealIdentityForFakeIP(const SteamNetworkingIPAddr&, SteamNetworkingIdentity*)
	FAKE_UNSUPPORTED(k_EResultFail)

	bool FakeSteamUtils::SetConfigValue(ESteamNetworkingConfigValue, ESteamNetworkingConfigScope, intptr_t, ESteamNetworkingConfigDataType, const void*)
	FAKE_UNSUPPORTED(false)

	ESteamNetworkingGetConfigValueResult FakeSteamUtils::GetConfigValue(ESteamNetworkingConfigValue, ESteamNetworkingConfigScope, intptr_t, ESteamNetworkingConfigDataType*, void*, size_t*)
	FAKE_UNSUPPORTED(k_ESteamNetworkingGetConfigValue_BadValue)

	const char* FakeSteamUtils::GetConfigValueInfo(ESteamNetworkingConfigValue, ESteamNetworkingConfigDataType*, ESteamNetworkingConfigScope*)
	FAKE_UNSUPPORTED(nullptr)

	ESteamNetworkingConfigValue FakeSteamUtils::IterateGenericEditableConfigValues(ESteamNetworkingConfigValue, bool)
	FAKE_UNSUPPORTED(k_ESteamNetworkingConfig_Invalid)

	void FakeSteamUtils::SteamNetworkingIPAddr_ToString(const SteamNetworkingIPAddr&, char*, size_t, bool)
	FAKE_UNSUPPORTED_VOID()

	bool FakeSteamUtils::SteamNetworkingIPAddr_ParseString(SteamNetworkingIPAddr*, const char*)
	FAKE_UNSUPPORTED(false)

	ESteamNetworkingFakeIPType FakeSteamUtils::SteamNetworkingIPAddr_GetFakeIPType(const SteamNetworkingIPAddr&)
	FAKE_UNSUPPORTED(k_ESteamNetworkingFakeIPType_Invalid)

	void FakeSteamUtils::SteamNetworkingIdentity_ToString(const SteamNetworkingIdentity&, char*, size_t)
	FAKE_UNSUPPORTED_VOID()

	bool FakeSteamUtils::SteamNetworkingIdentity_ParseString(SteamNetworkingIdentity*, const char*)
	FAKE_UNSUPPORTED(false)

	FakeSteamSockets& FakeSteamNetwork::Sockets(uint64_t steamId)
	{
		auto& slot = m_Sockets[steamId];
		if (!slot)
		{
			slot = std::make_unique<FakeSteamSockets>(*this, steamId);
		}
		return *slot;
	}

	FakeSteamUtils& FakeSteamNetwork::Utils(uint64_t steamId)
	{
		auto& slot = m_Utils[steamId];
		if (!slot)
		{
			slot = std::make_unique<FakeSteamUtils>(*this);
		}
		return *slot;
	}

	FakeSteamSockets* FakeSteamNetwork::FindSockets(uint64_t steamId)
	{
		const auto it = m_Sockets.find(steamId);
		return it == m_Sockets.end() ? nullptr : it->second.get();
	}

	FakeSteamNetwork::~FakeSteamNetwork()
	{
		if (AllowOpenAtDestruction)
		{
			return;
		}
		for (const auto& entry : m_Sockets)
		{
			const FakeSteamSockets& sockets = *entry.second;
			if (!sockets.Connections().empty() || sockets.ListenSocketCount() != 0 || sockets.PollGroupCount() != 0)
			{
				::TestFramework::ReportFailure("Steam fake destroyed with a connection, listen socket or poll group still open", __FILE__, __LINE__);
			}
		}
	}

	void FakeSteamNetwork::AdvanceClock(SteamNetworkingMicroseconds microseconds)
	{
		m_Clock += microseconds;
		for (auto& entry : m_Sockets)
		{
			entry.second->ExpirePending();
		}
	}

	void FakeSteamNetwork::CloseAll()
	{
		for (auto& entry : m_Sockets)
		{
			entry.second->CloseAll();
		}
	}

	size_t FakeSteamNetwork::RunCallbacks()
	{
		const size_t count = m_Callbacks.size();
		for (size_t i = 0; i < count; i++)
		{
			SteamNetConnectionStatusChangedCallback_t callback = m_Callbacks.front();
			m_Callbacks.pop_front();
			CCallbackMgr::Dispatch(callback);
		}
		return count;
	}

	void FakeSteamNetwork::FlushReorderBuffers()
	{
		for (auto& entry : m_Sockets)
		{
			entry.second->FlushReorderBuffers();
		}
	}

	int FakeSteamNetwork::CallsFor(uint64_t steamId)
	{
		const auto sockets = m_Sockets.find(steamId);
		const auto utils = m_Utils.find(steamId);
		return (sockets == m_Sockets.end() ? 0 : sockets->second->Calls) + (utils == m_Utils.end() ? 0 : utils->second->Calls);
	}

	void FakeSteamNetwork::ResetCalls()
	{
		for (auto& entry : m_Sockets)
		{
			entry.second->Calls = 0;
		}
		for (auto& entry : m_Utils)
		{
			entry.second->Calls = 0;
		}
	}

}
