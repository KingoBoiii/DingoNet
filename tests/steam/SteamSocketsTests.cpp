#include "TestFramework.h"

#include "FakeSteamSockets.h"
#include "SteamSocketsTransport.h"
#include "TransportTestUtils.h"

#include <DingoNet/Testing/TransportConformance.h>

#include <chrono>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace Dingo::Net;

namespace
{

	using Bytes = std::vector<uint8_t>;
	using Kind = PeerEvent::Kind;

	constexpr uint64_t HOST = 76561190000000001ull;
	constexpr uint64_t HOST2 = 76561190000000008ull;
	constexpr uint64_t ANN = 76561190000000002ull;
	constexpr uint64_t BOB = 76561190000000003ull;
	constexpr uint64_t CAL = 76561190000000004ull;
	constexpr uint64_t DEE = 76561190000000005ull;

	struct Logs
	{
		int Warns = 0;
		int Errors = 0;
	};

	struct Polled
	{
		std::vector<Packet> Packets;
		std::vector<PeerEvent> Events;

		void From(Transport& transport)
		{
			Packets.clear();
			Events.clear();
			transport.Poll(Packets, Events);
		}
	};

	struct Tape
	{
		int Polls = 0;
		std::vector<std::pair<int, char>> Items;

		void From(Transport& transport)
		{
			Polled polled;
			polled.From(transport);
			Polls++;
			for (size_t i = 0; i < polled.Packets.size(); i++)
			{
				Items.push_back({ Polls, 'P' });
			}
			for (const PeerEvent& event : polled.Events)
			{
				if (event.Type == Kind::Disconnected) Items.push_back({ Polls, 'D' });
			}
		}

		size_t Count(char tag) const
		{
			size_t count = 0;
			for (const auto& item : Items)
			{
				if (item.second == tag) count++;
			}
			return count;
		}

		int PollOf(char tag) const
		{
			for (const auto& item : Items)
			{
				if (item.second == tag) return item.first;
			}
			return 0;
		}

		bool NoPacketAfterDisconnect() const
		{
			const int disconnected = PollOf('D');
			for (const auto& item : Items)
			{
				if (item.second == 'P' && disconnected != 0 && item.first > disconnected) return false;
			}
			return true;
		}
	};

	struct Rig
	{
		FakeSteam::FakeSteamNetwork Net;
		Logs HostLogs;
		Logs ClientLogs;
		bool Alive = true;
		std::chrono::steady_clock::time_point Time{};
		std::unique_ptr<SteamSocketsTransport> Host;
		std::unique_ptr<SteamSocketsTransport> Client;

		SteamSocketsParams Params(Logs& logs, std::chrono::milliseconds admitWait = std::chrono::milliseconds(3000))
		{
			SteamSocketsParams params;
			params.VirtualPort = 7;
			params.AdmitWait = admitWait;
			params.Log = [&logs](LogLevel level, std::string_view)
			{
				if (level == LogLevel::Warn) logs.Warns++;
				if (level == LogLevel::Error) logs.Errors++;
			};
			params.IsAlive = [this] { return Alive; };
			params.Clock = [this] { return Time; };
			return params;
		}

		std::unique_ptr<SteamSocketsTransport> MakeHost(uint64_t self, SteamSocketsTransport::Allowed allowed, SteamSocketsParams params)
		{
			return SteamSocketsTransport::Listen(&Net.Sockets(self), &Net.Utils(self), std::move(allowed), std::move(params));
		}

		std::unique_ptr<SteamSocketsTransport> MakeClient(uint64_t self, uint64_t host, SteamSocketsParams params)
		{
			return SteamSocketsTransport::Connect(&Net.Sockets(self), &Net.Utils(self), host, std::move(params));
		}

		void Settle()
		{
			for (int i = 0; i < 10 && Net.PendingCallbacks() > 0; i++)
			{
				Net.RunCallbacks();
			}
		}

		void Open(uint64_t client = ANN)
		{
			Host = MakeHost(HOST, [client](uint64_t id) { return id == client; }, Params(HostLogs));
			Client = MakeClient(client, HOST, Params(ClientLogs));
			Settle();
			Polled p;
			p.From(*Host);
			p.From(*Client);
		}
	};

	HSteamNetConnection OnlyConnection(FakeSteam::FakeSteamSockets& sockets)
	{
		const auto handles = sockets.Connections();
		return handles.size() == 1 ? handles[0] : 0;
	}

	void Inject(Rig& rig, uint64_t from, HSteamNetConnection conn, int size, uint16 lane)
	{
		SteamNetworkingMessage_t* message = rig.Net.Utils(from).AllocateMessage(size);
		std::memset(message->m_pData, 0, static_cast<size_t>(size));
		message->m_conn = conn;
		message->m_nFlags = k_nSteamNetworkingSend_UnreliableNoNagle;
		message->m_idxLane = lane;
		int64 result = 0;
		rig.Net.Sockets(from).SendMessages(1, &message, &result);
	}

	class PumpedTransport final : public TransportDecorator
	{
	public:
		PumpedTransport(std::shared_ptr<FakeSteam::FakeSteamNetwork> network, std::unique_ptr<Transport> inner) : TransportDecorator(std::move(inner)), m_Network(std::move(network)) {}

		~PumpedTransport() override
		{
			m_Inner.reset();
		}

		void Poll(std::vector<Packet>& packets, std::vector<PeerEvent>& events) override
		{
			m_Network->RunCallbacks();
			TransportDecorator::Poll(packets, events);
		}

	private:
		std::shared_ptr<FakeSteam::FakeSteamNetwork> m_Network;
	};

}

TEST(SteamSocketsConnectAnnouncesBothEndsWithCounterPeerIds)
{
	Rig rig;
	rig.Host = rig.MakeHost(HOST, [](uint64_t id) { return id == ANN; }, rig.Params(rig.HostLogs));
	rig.Client = rig.MakeClient(ANN, HOST, rig.Params(rig.ClientLogs));
	CHECK(rig.Host && rig.Client);
	rig.Settle();
	Polled host;
	Polled client;
	host.From(*rig.Host);
	client.From(*rig.Client);
	CHECK(host.Events.size() == 1 && host.Events[0].Type == Kind::Connected && host.Events[0].Peer == 1);
	CHECK(client.Events.size() == 1 && client.Events[0].Type == Kind::Connected && client.Events[0].Peer == 1);
	CHECK(rig.Host->SteamIdOf(1) == ANN && rig.Client->SteamIdOf(1) == HOST && rig.Host->SteamIdOf(2) == 0);

	const uint8_t hello[] = { 1, 2, 3 };
	rig.Client->Send(1, hello, Delivery::Reliable);
	host.From(*rig.Host);
	CHECK(host.Packets.size() == 1 && host.Packets[0].From == 1 && host.Packets[0].Data == Bytes(hello, hello + 3) && host.Events.empty());
	CHECK(rig.Host->BytesIn == 3 && rig.Client->BytesOut == 3);
}

TEST(SteamSocketsHostRefusesAUserOutsideTheLobbyAfterAdmitWait)
{
	Rig rig;
	rig.Host = rig.MakeHost(HOST, [](uint64_t id) { return id == ANN; }, rig.Params(rig.HostLogs, std::chrono::milliseconds(60)));
	rig.Client = rig.MakeClient(BOB, HOST, rig.Params(rig.ClientLogs));
	rig.Settle();
	Polled host;
	Polled client;
	host.From(*rig.Host);
	client.From(*rig.Client);
	CHECK(host.Events.empty() && client.Events.empty());
	CHECK(rig.Net.Sockets(HOST).Connections().size() == 1);

	rig.Time += std::chrono::milliseconds(100);
	host.From(*rig.Host);
	rig.Settle();
	client.From(*rig.Client);
	CHECK(host.Events.empty() && rig.HostLogs.Warns == 1);
	CHECK(client.Events.size() == 1 && client.Events[0].Type == Kind::Disconnected);
	CHECK(client.Events[0].Reason == DisconnectReason::ConnectFailed && client.Events[0].Detail.find("not in the lobby") != std::string::npos);
	CHECK(rig.Net.Sockets(HOST).Connections().empty() && rig.Net.Sockets(BOB).Connections().empty());
}

TEST(SteamSocketsHostAdmitsAUserTheLobbyListsLate)
{
	Rig rig;
	bool listed = false;
	rig.Host = rig.MakeHost(HOST, [&listed](uint64_t id) { return listed && id == ANN; }, rig.Params(rig.HostLogs, std::chrono::milliseconds(1000)));
	rig.Client = rig.MakeClient(ANN, HOST, rig.Params(rig.ClientLogs));
	rig.Settle();
	Polled host;
	Polled client;
	host.From(*rig.Host);
	rig.Time += std::chrono::milliseconds(50);
	host.From(*rig.Host);
	CHECK(host.Events.empty());

	listed = true;
	host.From(*rig.Host);
	rig.Settle();
	host.From(*rig.Host);
	client.From(*rig.Client);
	CHECK(host.Events.size() == 1 && host.Events[0].Type == Kind::Connected);
	CHECK(client.Events.size() == 1 && client.Events[0].Type == Kind::Connected);
	CHECK(rig.HostLogs.Warns == 0);
}

TEST(SteamSocketsPendingCapRefusesTheOverflowAtOnce)
{
	Rig rig;
	SteamSocketsParams params = rig.Params(rig.HostLogs, std::chrono::milliseconds(5000));
	params.MaxPendingConnects = 2;
	rig.Host = rig.MakeHost(HOST, [](uint64_t) { return false; }, params);
	auto first = rig.MakeClient(ANN, HOST, rig.Params(rig.ClientLogs));
	auto second = rig.MakeClient(BOB, HOST, rig.Params(rig.ClientLogs));
	auto third = rig.MakeClient(CAL, HOST, rig.Params(rig.ClientLogs));
	rig.Settle();
	Polled p;
	p.From(*first);
	CHECK(p.Events.empty());
	p.From(*second);
	CHECK(p.Events.empty());
	p.From(*third);
	CHECK(p.Events.size() == 1 && p.Events[0].Reason == DisconnectReason::ConnectFailed && p.Events[0].Detail.find("busy") != std::string::npos);
	CHECK(p.Events[0].Detail.find("not in the lobby") == std::string::npos);
	CHECK(rig.HostLogs.Warns == 1);
	CHECK(rig.Net.Sockets(HOST).Connections().size() == 2);
}

TEST(SteamSocketsAReliableSendSteamRefusesEndsTheConnectionWithError)
{
	Rig rig;
	rig.Open();
	auto& hostSockets = rig.Net.Sockets(HOST);
	hostSockets.SetSendBuffer(OnlyConnection(hostSockets), 1000);
	const Bytes chunk(600, 5);
	rig.Host->Send(1, chunk, Delivery::Reliable);
	CHECK(rig.HostLogs.Errors == 0);
	rig.Host->Send(1, chunk, Delivery::Reliable);
	CHECK(rig.HostLogs.Errors == 1);
	rig.Host->Send(1, chunk, Delivery::Reliable);
	CHECK(rig.HostLogs.Errors == 1);

	Polled host;
	host.From(*rig.Host);
	CHECK(host.Events.size() == 1 && host.Events[0].Type == Kind::Disconnected && host.Events[0].Peer == 1 && host.Events[0].Reason == DisconnectReason::Error);
	CHECK(hostSockets.Connections().empty() && rig.Host->SteamIdOf(1) == 0);

	rig.Settle();
	Polled client;
	client.From(*rig.Client);
	CHECK(client.Events.size() == 1 && client.Events[0].Type == Kind::Disconnected && client.Events[0].Reason == DisconnectReason::Error);
	CHECK(client.Packets.size() <= 1);
	CHECK(rig.Net.Sockets(ANN).Connections().empty());
	host.From(*rig.Host);
	CHECK(host.Events.empty());
}

TEST(SteamSocketsAnUnreliableSendSteamRefusesIsLoggedOncePerConnectionAndKeepsItUp)
{
	Rig rig;
	rig.Open();
	auto& hostSockets = rig.Net.Sockets(HOST);
	hostSockets.SetSendBuffer(OnlyConnection(hostSockets), 100);
	const Bytes packet(80, 1);
	rig.Host->Send(1, packet, Delivery::Unreliable);
	CHECK(rig.HostLogs.Errors == 0);
	for (int i = 0; i < 5; i++)
	{
		rig.Host->Send(1, packet, i % 2 == 0 ? Delivery::Unreliable : Delivery::UnreliableSequenced);
	}
	CHECK(rig.HostLogs.Errors == 1);

	rig.Settle();
	Polled host;
	host.From(*rig.Host);
	CHECK(host.Events.empty() && hostSockets.Connections().size() == 1);
	Polled client;
	client.From(*rig.Client);
	CHECK(client.Events.empty() && client.Packets.size() == 1);
	hostSockets.SetSendBuffer(OnlyConnection(hostSockets), 10);
	rig.Host->Send(1, packet, Delivery::Unreliable);
	rig.Host->Send(1, packet, Delivery::UnreliableSequenced);
	CHECK(rig.HostLogs.Errors == 1);
	CHECK(hostSockets.Connections().size() == 1);
}

TEST(SteamSocketsAOneMegabyteReliableBurstWithinTheDefaultBufferArrivesWhole)
{
	Rig rig;
	rig.Open();
	const Bytes chunk(64 * 1024, 9);
	for (int i = 0; i < 16; i++)
	{
		rig.Host->Send(1, chunk, Delivery::Reliable);
	}
	CHECK(rig.HostLogs.Errors == 0);
	Polled client;
	size_t total = 0;
	size_t count = 0;
	client.From(*rig.Client);
	for (const Packet& packet : client.Packets)
	{
		total += packet.Data.size();
		count++;
	}
	CHECK(count == 16 && total == 16 * chunk.size() && client.Events.empty());
}

TEST(SteamSocketsDisconnectWithAQueuedClosedByPeerClosesNothingTwice)
{
	Rig rig;
	rig.Open();
	rig.Net.Sockets(ANN).CloseConnection(OnlyConnection(rig.Net.Sockets(ANN)), 0, nullptr, false);
	rig.Host->Disconnect(1);
	rig.Settle();
	CHECK(rig.Net.Sockets(HOST).WastedCloses == 0);
	CHECK(rig.Net.Sockets(HOST).Connections().empty());
	rig.Client->Close();
}

TEST(SteamSocketsPassesTheSendBufferOptionToSteam)
{
	Rig rig;
	rig.Open();
	CHECK(rig.Net.Sockets(HOST).LastListenSendBuffer == 4 * 1024 * 1024);
	CHECK(rig.Net.Sockets(ANN).LastConnectSendBuffer == 4 * 1024 * 1024);

	Rig custom;
	SteamSocketsParams params = custom.Params(custom.HostLogs);
	params.SendBufferBytes = 123456;
	custom.Host = custom.MakeHost(HOST, [](uint64_t) { return true; }, params);
	custom.Client = custom.MakeClient(ANN, HOST, params);
	CHECK(custom.Net.Sockets(HOST).LastListenSendBuffer == 123456 && custom.Net.Sockets(ANN).LastConnectSendBuffer == 123456);

	Rig none;
	params.SendBufferBytes = 0;
	none.Host = none.MakeHost(HOST, [](uint64_t) { return true; }, params);
	none.Client = none.MakeClient(ANN, HOST, params);
	CHECK(none.Net.Sockets(HOST).LastListenSendBuffer == -1 && none.Net.Sockets(ANN).LastConnectSendBuffer == -1);
}

TEST(SteamSocketsAcceptedConnectionsInheritTheListenSocketsSendBuffer)
{
	Rig rig;
	SteamSocketsParams params = rig.Params(rig.HostLogs);
	params.SendBufferBytes = 1000;
	rig.Host = rig.MakeHost(HOST, [](uint64_t) { return true; }, params);
	rig.Client = rig.MakeClient(ANN, HOST, rig.Params(rig.ClientLogs));
	rig.Settle();
	Polled p;
	p.From(*rig.Host);
	p.From(*rig.Client);
	const Bytes chunk(600, 5);
	rig.Host->Send(1, chunk, Delivery::Reliable);
	CHECK(rig.HostLogs.Errors == 0);
	rig.Host->Send(1, chunk, Delivery::Reliable);
	CHECK(rig.HostLogs.Errors == 1);
}

TEST(SteamSocketsFreesAnIncomingConnectionThatEndedBeforeTheHostHandledIt)
{
	Rig rig;
	rig.Host = rig.MakeHost(HOST, [](uint64_t) { return true; }, rig.Params(rig.HostLogs));
	rig.Client = rig.MakeClient(ANN, HOST, rig.Params(rig.ClientLogs));
	CHECK(rig.Net.Sockets(HOST).Connections().size() == 1);
	rig.Client->Close();
	rig.Settle();
	Polled host;
	host.From(*rig.Host);
	CHECK(host.Events.empty());
	CHECK(rig.Net.Sockets(HOST).Connections().empty());
	CHECK(rig.Net.Sockets(HOST).WastedCloses == 0);
}

TEST(SteamSocketsAClientThatNeverConnectedReportsConnectFailed)
{
	Rig rig;
	rig.Client = rig.MakeClient(ANN, HOST, rig.Params(rig.ClientLogs));
	rig.Settle();
	Polled client;
	client.From(*rig.Client);
	CHECK(client.Events.size() == 1 && client.Events[0].Type == Kind::Disconnected);
	CHECK(client.Events[0].Reason == DisconnectReason::ConnectFailed && client.Events[0].Detail.find("STEAM") != std::string::npos);

	Rig timeout;
	timeout.Host = timeout.MakeHost(HOST, [](uint64_t) { return false; }, timeout.Params(timeout.HostLogs, std::chrono::milliseconds(100000)));
	timeout.Client = timeout.MakeClient(ANN, HOST, timeout.Params(timeout.ClientLogs));
	timeout.Settle();
	timeout.Net.AdvanceClock(FakeSteam::CONNECT_TIMEOUT);
	timeout.Net.Sockets(HOST).ExpirePending();
	timeout.Settle();
	client.From(*timeout.Client);
	CHECK(client.Events.size() == 1 && client.Events[0].Reason == DisconnectReason::ConnectFailed);
}

TEST(SteamSocketsAHostWithNoAllowedRefusesAtOnceAndWarnsOnce)
{
	Rig rig;
	rig.Host = rig.MakeHost(HOST, nullptr, rig.Params(rig.HostLogs));
	CHECK(rig.Host && rig.HostLogs.Warns == 1);
	rig.Client = rig.MakeClient(ANN, HOST, rig.Params(rig.ClientLogs));
	auto second = rig.MakeClient(BOB, HOST, rig.Params(rig.ClientLogs));
	rig.Settle();
	Polled host;
	Polled client;
	host.From(*rig.Host);
	client.From(*rig.Client);
	CHECK(host.Events.empty() && rig.HostLogs.Warns == 1);
	CHECK(client.Events.size() == 1 && client.Events[0].Reason == DisconnectReason::ConnectFailed && client.Events[0].Detail.find("not in the lobby") != std::string::npos);
	CHECK(rig.Net.Sockets(HOST).Connections().empty());
	client.From(*second);
	CHECK(client.Events.size() == 1 && client.Events[0].Reason == DisconnectReason::ConnectFailed);
}

TEST(SteamSocketsEachDeliveryTravelsOnItsOwnLane)
{
	Rig rig;
	rig.Open();
	FakeSteam::FakeSteamSockets& sockets = rig.Net.Sockets(ANN);
	sockets.Sent.clear();
	const Bytes payload = { 9, 8, 7 };
	rig.Client->Send(1, payload, Delivery::Reliable);
	rig.Client->Send(1, payload, Delivery::Unreliable);
	rig.Client->Send(1, payload, Delivery::UnreliableSequenced);
	rig.Client->Send(1, payload, Delivery::UnreliableSequenced);
	CHECK(sockets.Sent.size() == 4);
	if (sockets.Sent.size() != 4) return;
	CHECK(sockets.Sent[0].Lane == 0 && (sockets.Sent[0].Flags & k_nSteamNetworkingSend_Reliable) && sockets.Sent[0].Data == payload);
	CHECK(sockets.Sent[1].Lane == 1 && !(sockets.Sent[1].Flags & k_nSteamNetworkingSend_Reliable) && (sockets.Sent[1].Flags & k_nSteamNetworkingSend_NoNagle) && sockets.Sent[1].Data == payload);
	CHECK(sockets.Sent[2].Lane == 2 && !(sockets.Sent[2].Flags & k_nSteamNetworkingSend_Reliable) && sockets.Sent[2].Data == Bytes({ 0, 0, 9, 8, 7 }));
	CHECK(sockets.Sent[3].Data == Bytes({ 1, 0, 9, 8, 7 }));

	Polled host;
	host.From(*rig.Host);
	CHECK(host.Packets.size() == 4);
	for (const Packet& packet : host.Packets)
	{
		CHECK(packet.Data == payload);
	}
}

TEST(SteamSocketsSequencedDropsAnOlderPacketAcrossTheWrap)
{
	Rig rig;
	rig.Open();
	const uint8_t one[] = { 1 };
	for (int i = 0; i < 65535; i++)
	{
		rig.Client->Send(1, one, Delivery::UnreliableSequenced);
	}
	Polled host;
	host.From(*rig.Host);
	CHECK(host.Packets.size() == 65535);

	FakeSteam::FakeSteamSockets& sockets = rig.Net.Sockets(ANN);
	sockets.SetUnreliableFaults(2, { 0.0, 2 });
	sockets.Reseed(1);
	const uint8_t older[] = { 0xA0 };
	const uint8_t newer[] = { 0xB0 };
	rig.Client->Send(1, older, Delivery::UnreliableSequenced);
	rig.Client->Send(1, newer, Delivery::UnreliableSequenced);
	rig.Net.FlushReorderBuffers();
	host.From(*rig.Host);
	CHECK(host.Packets.size() == 1 && host.Packets[0].Data == Bytes({ 0xB0 }));
}

TEST(SteamSocketsShortSequencedPacketIsDroppedAndWarnedOnce)
{
	Rig rig;
	rig.Open();
	const HSteamNetConnection conn = OnlyConnection(rig.Net.Sockets(ANN));
	Inject(rig, ANN, conn, 1, 2);
	Inject(rig, ANN, conn, 1, 2);
	const uint8_t ok[] = { 5 };
	rig.Client->Send(1, ok, Delivery::UnreliableSequenced);
	Polled host;
	host.From(*rig.Host);
	CHECK(host.Packets.size() == 1 && host.Packets[0].Data == Bytes({ 5 }));
	CHECK(rig.HostLogs.Warns == 1);
}

TEST(SteamSocketsRefusesOversizePackets)
{
	Rig rig;
	rig.Open();
	FakeSteam::FakeSteamSockets& sockets = rig.Net.Sockets(ANN);
	sockets.Sent.clear();
	rig.Client->Send(1, Bytes(static_cast<size_t>(k_cbMaxSteamNetworkingSocketsMessageSizeSend) + 1), Delivery::Reliable);
	rig.Client->Send(1, Bytes(MAX_UNRELIABLE_BYTES + 1), Delivery::Unreliable);
	rig.Client->Send(1, Bytes(MAX_UNRELIABLE_BYTES + 1), Delivery::UnreliableSequenced);
	CHECK(sockets.Sent.empty() && rig.ClientLogs.Errors == 3 && rig.Client->BytesOut == 0);

	rig.Client->Send(1, Bytes(MAX_UNRELIABLE_BYTES), Delivery::UnreliableSequenced);
	rig.Client->Send(1, Bytes(static_cast<size_t>(k_cbMaxSteamNetworkingSocketsMessageSizeSend)), Delivery::Reliable);
	CHECK(sockets.Sent.size() == 2 && sockets.Sent[0].Data.size() == MAX_UNRELIABLE_BYTES + 2 && rig.ClientLogs.Errors == 3);
	Polled host;
	host.From(*rig.Host);
	CHECK(host.Packets.size() == 2 && host.Packets[0].Data.size() == MAX_UNRELIABLE_BYTES);
}

TEST(SteamSocketsDisconnectDeliversWhatWasQueuedAndRaisesNoLocalEvent)
{
	Rig rig;
	rig.Open();
	const Bytes parting = { 4, 2 };
	rig.Host->Send(1, parting, Delivery::Reliable);
	rig.Host->Disconnect(1);
	CHECK(rig.Host->SteamIdOf(1) == 0);
	rig.Settle();
	Polled host;
	host.From(*rig.Host);
	CHECK(host.Events.empty() && host.Packets.empty());

	Polled client;
	client.From(*rig.Client);
	CHECK(client.Packets.size() == 1 && client.Packets[0].Data == parting);
	CHECK(client.Events.size() == 1 && client.Events[0].Type == Kind::Disconnected && client.Events[0].Reason == DisconnectReason::Closed);
	CHECK(rig.Net.Sockets(HOST).Connections().empty() && rig.Net.Sockets(ANN).Connections().empty());
}

TEST(SteamSocketsLastPacketsComeBeforeDisconnectedOnClosedByPeer)
{
	Rig rig;
	rig.Open();
	for (uint8_t i = 0; i < 3; i++)
	{
		rig.Host->Send(1, Bytes{ i }, Delivery::Reliable);
	}
	rig.Host->Close();
	rig.Settle();
	Tape client;
	client.From(*rig.Client);
	CHECK(client.Count('P') == 3 && client.Count('D') == 1 && client.NoPacketAfterDisconnect());
	CHECK(rig.Net.Sockets(ANN).Connections().empty());
}

TEST(SteamSocketsKeepsTheDisconnectedBackUntilTheReadCapDrained)
{
	Rig rig;
	rig.Host = rig.MakeHost(HOST, [](uint64_t) { return true; }, rig.Params(rig.HostLogs));
	SteamSocketsParams params = rig.Params(rig.ClientLogs);
	params.MaxReadBytesPerPoll = 64;
	rig.Client = rig.MakeClient(ANN, HOST, params);
	rig.Settle();
	Polled first;
	first.From(*rig.Host);
	first.From(*rig.Client);
	for (int i = 0; i < 130; i++)
	{
		rig.Host->Send(1, Bytes{ 1 }, Delivery::Reliable);
	}
	rig.Host->Disconnect(1);
	rig.Settle();
	Tape client;
	for (int i = 0; i < 6 && client.Count('D') == 0; i++)
	{
		client.From(*rig.Client);
	}
	CHECK(client.Count('P') == 130 && client.Count('D') == 1 && client.NoPacketAfterDisconnect());
	CHECK(client.PollOf('D') == 3);
	CHECK(rig.Net.Sockets(ANN).Connections().empty());
}

TEST(SteamSocketsAllowedUserGetsInWhenThePendingCapIsFull)
{
	Rig rig;
	SteamSocketsParams params = rig.Params(rig.HostLogs, std::chrono::milliseconds(5000));
	params.MaxPendingConnects = 1;
	rig.Host = rig.MakeHost(HOST, [](uint64_t id) { return id == ANN; }, params);
	auto junk = rig.MakeClient(BOB, HOST, rig.Params(rig.ClientLogs));
	rig.Settle();
	Polled host;
	host.From(*rig.Host);
	rig.Client = rig.MakeClient(ANN, HOST, rig.Params(rig.ClientLogs));
	rig.Settle();
	Polled client;
	Polled junked;
	host.From(*rig.Host);
	client.From(*rig.Client);
	junked.From(*junk);
	CHECK(host.Events.size() == 1 && host.Events[0].Type == Kind::Connected && rig.HostLogs.Warns == 0);
	CHECK(client.Events.size() == 1 && client.Events[0].Type == Kind::Connected && junked.Events.empty());
	CHECK(rig.Host->SteamIdOf(1) == ANN);
}

TEST(SteamSocketsConnectToHostZeroReturnsNull)
{
	Rig rig;
	CHECK(!rig.MakeClient(ANN, 0, rig.Params(rig.ClientLogs)));
	CHECK(rig.Net.CallsFor(ANN) == 0);
}

TEST(SteamSocketsBrokenConnectionMapsItsEndReason)
{
	Rig rig;
	rig.Open();
	rig.Net.Sockets(ANN).BreakConnection(OnlyConnection(rig.Net.Sockets(ANN)), k_ESteamNetConnectionEnd_Misc_Timeout, "gone");
	rig.Settle();
	Polled client;
	client.From(*rig.Client);
	CHECK(client.Events.size() == 1 && client.Events[0].Type == Kind::Disconnected && client.Events[0].Reason == DisconnectReason::TimedOut);
	CHECK(client.Events[0].Detail.find("gone") != std::string::npos);
	CHECK(rig.Net.Sockets(ANN).Connections().empty());
	client.From(*rig.Client);
	CHECK(client.Events.empty());
}

TEST(SteamSocketsCloseLeavesTheTransportInert)
{
	Rig rig;
	rig.Open();
	rig.Host->Close();
	CHECK(rig.Net.Sockets(HOST).Connections().empty() && rig.Net.Sockets(HOST).ListenSocketCount() == 0 && rig.Net.Sockets(HOST).PollGroupCount() == 0);
	rig.Net.ResetCalls();
	const uint8_t data[] = { 1 };
	rig.Host->Send(1, data, Delivery::Reliable);
	rig.Host->Disconnect(1);
	rig.Host->Close();
	Polled host;
	host.From(*rig.Host);
	CHECK(host.Events.empty() && host.Packets.empty());
	CHECK(rig.Net.CallsFor(HOST) == 0);

	rig.Settle();
	Polled client;
	client.From(*rig.Client);
	CHECK(client.Events.size() == 1 && client.Events[0].Type == Kind::Disconnected);
}

TEST(SteamSocketsIsAliveFalseKeepsEveryCallOffSteam)
{
	Rig rig;
	rig.Alive = false;
	CHECK(!rig.MakeHost(HOST, [](uint64_t) { return true; }, rig.Params(rig.HostLogs)));
	CHECK(!rig.MakeClient(ANN, HOST, rig.Params(rig.ClientLogs)));
	CHECK(rig.Net.CallsFor(HOST) == 0 && rig.Net.CallsFor(ANN) == 0);
	CHECK(!SteamSocketsTransport::Listen(nullptr, &rig.Net.Utils(HOST), [](uint64_t) { return true; }));
	CHECK(!SteamSocketsTransport::Connect(&rig.Net.Sockets(ANN), nullptr, HOST));

	rig.Alive = true;
	rig.Open();
	rig.Alive = false;
	rig.Net.ResetCalls();
	const uint8_t data[] = { 1 };
	rig.Host->Send(1, data, Delivery::Reliable);
	rig.Client->Send(1, data, Delivery::Unreliable);
	Polled p;
	p.From(*rig.Host);
	p.From(*rig.Client);
	rig.Host->Disconnect(1);
	CHECK(p.Events.empty() && p.Packets.empty());
	CHECK(rig.Net.CallsFor(HOST) == 0 && rig.Net.CallsFor(ANN) == 0);
	rig.Alive = true;
}

TEST(SteamSocketsIgnoresCallbacksForAnotherTransportsConnections)
{
	Rig rig;
	rig.Open();
	auto other = rig.MakeHost(HOST2, [](uint64_t) { return true; }, rig.Params(rig.HostLogs));
	auto bystander = rig.MakeClient(CAL, HOST2, rig.Params(rig.ClientLogs));
	rig.Settle();
	Polled other2;
	Polled host;
	Polled client;
	Polled by;
	other2.From(*other);
	host.From(*rig.Host);
	client.From(*rig.Client);
	by.From(*bystander);
	CHECK(other2.Events.size() == 1 && other2.Events[0].Type == Kind::Connected && other2.Events[0].Peer == 1);
	CHECK(by.Events.size() == 1 && host.Events.empty() && client.Events.empty());
	CHECK(rig.Net.Sockets(HOST).Connections().size() == 1 && rig.Net.Sockets(HOST2).Connections().size() == 1);
	CHECK(rig.HostLogs.Warns == 0 && rig.HostLogs.Errors == 0);

	rig.Host->Disconnect(1);
	rig.Settle();
	other2.From(*other);
	by.From(*bystander);
	CHECK(other2.Events.empty() && by.Events.empty());
}

TEST(SteamSocketsAMessageBeforeItsConnectedCallbackStillComesAfterConnected)
{
	Rig rig;
	rig.Host = rig.MakeHost(HOST, [](uint64_t) { return true; }, rig.Params(rig.HostLogs));
	rig.Client = rig.MakeClient(ANN, HOST, rig.Params(rig.ClientLogs));
	rig.Net.RunCallbacks();
	const uint8_t early[] = { 7 };
	rig.Client->Send(1, early, Delivery::Reliable);
	CHECK(rig.Net.PendingCallbacks() > 0);

	Polled host;
	host.From(*rig.Host);
	CHECK(host.Events.size() == 1 && host.Events[0].Type == Kind::Connected && host.Packets.size() == 1);
	rig.Settle();
	host.From(*rig.Host);
	CHECK(host.Events.empty() && host.Packets.empty());

	const uint8_t reply[] = { 8 };
	rig.Host->Send(1, reply, Delivery::UnreliableSequenced);
	Polled client;
	client.From(*rig.Client);
	CHECK(client.Events.size() == 1 && client.Events[0].Type == Kind::Connected && client.Packets.size() == 1);
}

TEST(SteamSocketsPassesTheTransportConformanceKit)
{
	const auto factory = []
	{
		auto net = std::make_shared<FakeSteam::FakeSteamNetwork>();
		SteamSocketsParams params;
		params.VirtualPort = 7;
		auto host = SteamSocketsTransport::Listen(&net->Sockets(HOST), &net->Utils(HOST), [](uint64_t) { return true; }, params);
		auto client = SteamSocketsTransport::Connect(&net->Sockets(ANN), &net->Utils(ANN), HOST, params);
		return Testing::ConformanceRig{ std::make_unique<PumpedTransport>(net, std::move(host)), std::make_unique<PumpedTransport>(net, std::move(client)) };
	};
	const auto result = Testing::RunTransportConformance(factory);
	CHECK(TransportTest::Conforms(result));
	CHECK(result.Skipped.empty());
}
