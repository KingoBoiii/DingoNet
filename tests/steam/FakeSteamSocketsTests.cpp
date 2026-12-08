#include "TestFramework.h"

#include "FakeSteamSockets.h"

#include <cstring>
#include <vector>

using namespace FakeSteam;

namespace
{

	constexpr uint64_t HOST = 76561190000000001ull;
	constexpr uint64_t ANN = 76561190000000002ull;
	constexpr uint64_t BOB = 76561190000000003ull;
	constexpr int VIRTUAL_PORT = 3;
	constexpr int REFUSED = k_ESteamNetConnectionEnd_App_Min + 1;

	SteamNetworkingIdentity Identity(uint64_t steamId)
	{
		SteamNetworkingIdentity identity;
		identity.Clear();
		identity.SetSteamID64(steamId);
		return identity;
	}

	struct StatusEvent
	{
		HSteamNetConnection Conn = 0;
		ESteamNetworkingConnectionState Old = k_ESteamNetworkingConnectionState_None;
		ESteamNetworkingConnectionState State = k_ESteamNetworkingConnectionState_None;
		int EndReason = 0;
		HSteamListenSocket Listen = 0;
		uint64_t Remote = 0;
	};

	struct StatusRecorder
	{
		STEAM_CALLBACK(StatusRecorder, OnStatus, SteamNetConnectionStatusChangedCallback_t);

		std::vector<StatusEvent> Events;
	};

	void StatusRecorder::OnStatus(SteamNetConnectionStatusChangedCallback_t* callback)
	{
		StatusEvent event;
		event.Conn = callback->m_hConn;
		event.Old = callback->m_eOldState;
		event.State = callback->m_info.m_eState;
		event.EndReason = callback->m_info.m_eEndReason;
		event.Listen = callback->m_info.m_hListenSocket;
		event.Remote = callback->m_info.m_identityRemote.GetSteamID64();
		Events.push_back(event);
	}

	struct Received
	{
		Bytes Data;
		uint16 Lane = 0;
		int Flags = 0;
		int64 UserData = 0;
		HSteamNetConnection Conn = 0;
	};

	std::vector<Received> Drain(FakeSteamSockets& sockets, HSteamNetConnection conn)
	{
		std::vector<Received> received;
		SteamNetworkingMessage_t* messages[16];
		int count = 0;
		while ((count = sockets.ReceiveMessagesOnConnection(conn, messages, 16)) > 0)
		{
			for (int i = 0; i < count; i++)
			{
				const auto* bytes = static_cast<const uint8_t*>(messages[i]->m_pData);
				received.push_back({ Bytes(bytes, bytes + messages[i]->m_cbSize), messages[i]->m_idxLane, messages[i]->m_nFlags, messages[i]->m_nConnUserData, messages[i]->m_conn });
				messages[i]->Release();
			}
		}
		return received;
	}

	int64 Send(FakeSteamSockets& sockets, FakeSteamUtils& utils, HSteamNetConnection conn, const Bytes& data, int flags, uint16 lane)
	{
		SteamNetworkingMessage_t* message = utils.AllocateMessage(static_cast<int>(data.size()));
		std::memcpy(message->m_pData, data.data(), data.size());
		message->m_conn = conn;
		message->m_nFlags = flags;
		message->m_idxLane = lane;
		int64 result = 0;
		sockets.SendMessages(1, &message, &result);
		return result;
	}

	struct Pair
	{
		HSteamNetConnection Client = 0;
		HSteamNetConnection Host = 0;
	};

	Pair Connect(FakeSteamNetwork& network, uint64_t client, uint64_t host)
	{
		Pair pair;
		pair.Client = network.Sockets(client).ConnectP2P(Identity(host), VIRTUAL_PORT, 0, nullptr);
		pair.Host = network.Sockets(host).Connections().back();
		network.Sockets(host).AcceptConnection(pair.Host);
		network.RunCallbacks();
		return pair;
	}

	Bytes B(uint8_t value)
	{
		return Bytes(1, value);
	}

}

TEST(FakeSteamConnectsAcceptsAndReportsConnectedOnBothEnds)
{
	FakeSteamNetwork network;
	StatusRecorder recorder;
	FakeSteamSockets& host = network.Sockets(HOST);
	FakeSteamSockets& client = network.Sockets(ANN);
	const HSteamListenSocket listen = host.CreateListenSocketP2P(VIRTUAL_PORT, 0, nullptr);
	CHECK(listen != 0);
	CHECK(host.CreateListenSocketP2P(VIRTUAL_PORT, 0, nullptr) == 0);

	const HSteamNetConnection clientConn = client.ConnectP2P(Identity(HOST), VIRTUAL_PORT, 0, nullptr);
	CHECK(clientConn != 0 && recorder.Events.empty() && network.PendingCallbacks() == 2);
	network.RunCallbacks();
	CHECK(recorder.Events.size() == 2);
	if (recorder.Events.size() != 2)
	{
		return;
	}
	const HSteamNetConnection hostConn = recorder.Events[1].Conn;
	CHECK(recorder.Events[0].Conn == clientConn && recorder.Events[0].State == k_ESteamNetworkingConnectionState_Connecting && recorder.Events[0].Old == k_ESteamNetworkingConnectionState_None);
	CHECK(host.Exists(hostConn) && recorder.Events[1].State == k_ESteamNetworkingConnectionState_Connecting && recorder.Events[1].Listen == listen && recorder.Events[1].Remote == ANN);

	SteamNetConnectionInfo_t info;
	CHECK(host.GetConnectionInfo(hostConn, &info) && info.m_identityRemote.GetSteamID64() == ANN && info.m_hListenSocket == listen);
	CHECK(client.GetConnectionInfo(clientConn, &info) && info.m_identityRemote.GetSteamID64() == HOST && info.m_hListenSocket == 0);
	CHECK(client.AcceptConnection(clientConn) == k_EResultInvalidState);

	recorder.Events.clear();
	CHECK(host.AcceptConnection(hostConn) == k_EResultOK);
	CHECK(host.AcceptConnection(hostConn) == k_EResultInvalidState);
	CHECK(host.StateOf(hostConn) == k_ESteamNetworkingConnectionState_Connected && client.StateOf(clientConn) == k_ESteamNetworkingConnectionState_Connected);
	network.RunCallbacks();
	CHECK(recorder.Events.size() == 2);
	for (const StatusEvent& event : recorder.Events)
	{
		CHECK(event.State == k_ESteamNetworkingConnectionState_Connected && event.Old == k_ESteamNetworkingConnectionState_Connecting);
	}

	SteamNetworkingIdentity self;
	CHECK(client.GetIdentity(&self) && self.GetSteamID64() == ANN);
	const HSteamNetConnection nobody = client.ConnectP2P(Identity(HOST), VIRTUAL_PORT + 1, 0, nullptr);
	CHECK(client.StateOf(nobody) == k_ESteamNetworkingConnectionState_ProblemDetectedLocally);
	network.CloseAll();
}

TEST(FakeSteamRefusedBeforeAcceptGivesTheClientClosedByPeerWithTheReason)
{
	FakeSteamNetwork network;
	StatusRecorder recorder;
	FakeSteamSockets& host = network.Sockets(HOST);
	FakeSteamSockets& client = network.Sockets(ANN);
	host.CreateListenSocketP2P(VIRTUAL_PORT, 0, nullptr);
	const HSteamNetConnection clientConn = client.ConnectP2P(Identity(HOST), VIRTUAL_PORT, 0, nullptr);
	const HSteamNetConnection hostConn = host.Connections().back();
	network.RunCallbacks();
	recorder.Events.clear();

	CHECK(host.CloseConnection(hostConn, REFUSED, "not in the lobby", true));
	CHECK(!host.Exists(hostConn) && host.AcceptConnection(hostConn) == k_EResultInvalidParam && !host.CloseConnection(hostConn, 0, "", false));
	network.RunCallbacks();
	CHECK(recorder.Events.size() == 2);
	if (recorder.Events.size() != 2)
	{
		return;
	}
	const bool hostFirst = recorder.Events[0].Conn == hostConn;
	const StatusEvent& closer = recorder.Events[hostFirst ? 0 : 1];
	const StatusEvent& refused = recorder.Events[hostFirst ? 1 : 0];
	CHECK(closer.Conn == hostConn && closer.State == k_ESteamNetworkingConnectionState_None);
	CHECK(refused.Conn == clientConn && refused.State == k_ESteamNetworkingConnectionState_ClosedByPeer && refused.EndReason == REFUSED);

	SteamNetConnectionInfo_t info;
	CHECK(client.GetConnectionInfo(clientConn, &info) && info.m_eEndReason == REFUSED && std::strcmp(info.m_szEndDebug, "not in the lobby") == 0);
	CHECK(client.CloseConnection(clientConn, 0, "", false));
	CHECK(!client.Exists(clientConn) && !client.GetConnectionInfo(clientConn, &info) && client.GetConnectionUserData(clientConn) == -1);
	network.CloseAll();
}

TEST(FakeSteamCloseWithLingerDeliversQueuedReliablesAndWithoutDropsThem)
{
	FakeSteamNetwork network;
	FakeSteamSockets& host = network.Sockets(HOST);
	FakeSteamUtils& utils = network.Utils(HOST);
	FakeSteamSockets& client = network.Sockets(ANN);
	host.CreateListenSocketP2P(VIRTUAL_PORT, 0, nullptr);
	const Pair first = Connect(network, ANN, HOST);
	const Pair second = Connect(network, BOB, HOST);
	FakeSteamSockets& bob = network.Sockets(BOB);

	Send(host, utils, first.Host, B(1), k_nSteamNetworkingSend_Reliable, 0);
	Send(host, utils, first.Host, B(2), k_nSteamNetworkingSend_Unreliable, 0);
	Send(host, utils, first.Host, B(3), k_nSteamNetworkingSend_Reliable, 0);
	Send(host, utils, second.Host, B(1), k_nSteamNetworkingSend_Reliable, 0);
	host.CloseConnection(first.Host, 0, "", true);
	host.CloseConnection(second.Host, 0, "", false);
	network.RunCallbacks();

	CHECK(client.StateOf(first.Client) == k_ESteamNetworkingConnectionState_ClosedByPeer);
	SteamNetConnectionInfo_t info;
	CHECK(client.GetConnectionInfo(first.Client, &info) && info.m_eEndReason == k_ESteamNetConnectionEnd_App_Generic);
	const std::vector<Received> received = Drain(client, first.Client);
	CHECK(received.size() == 2 && received[0].Data == B(1) && received[1].Data == B(3) && (received[0].Flags & k_nSteamNetworkingSend_Reliable) != 0);
	CHECK(bob.StateOf(second.Client) == k_ESteamNetworkingConnectionState_ClosedByPeer && Drain(bob, second.Client).empty());
	CHECK(LiveMessageCount() == 0);
	network.CloseAll();
}

TEST(FakeSteamBreakConnectionForcesProblemDetectedLocallyWithAnEndReason)
{
	FakeSteamNetwork network;
	StatusRecorder recorder;
	FakeSteamSockets& host = network.Sockets(HOST);
	FakeSteamSockets& client = network.Sockets(ANN);
	host.CreateListenSocketP2P(VIRTUAL_PORT, 0, nullptr);
	const Pair pair = Connect(network, ANN, HOST);
	recorder.Events.clear();

	client.BreakConnection(pair.Client, k_ESteamNetConnectionEnd_Misc_Timeout, "timed out");
	network.RunCallbacks();
	CHECK(recorder.Events.size() == 1);
	if (recorder.Events.size() != 1)
	{
		return;
	}
	CHECK(recorder.Events[0].Conn == pair.Client && recorder.Events[0].State == k_ESteamNetworkingConnectionState_ProblemDetectedLocally
		&& recorder.Events[0].Old == k_ESteamNetworkingConnectionState_Connected && recorder.Events[0].EndReason == k_ESteamNetConnectionEnd_Misc_Timeout);
	CHECK(host.StateOf(pair.Host) == k_ESteamNetworkingConnectionState_Connected);
	CHECK(client.CloseConnection(pair.Client, 0, "", false));
	network.RunCallbacks();
	CHECK(host.StateOf(pair.Host) == k_ESteamNetworkingConnectionState_Connected);

	const Pair vanished = Connect(network, ANN, HOST);
	client.BreakConnection(vanished.Client, k_ESteamNetConnectionEnd_Misc_Timeout, "gone", true);
	CHECK(host.StateOf(vanished.Host) == k_ESteamNetworkingConnectionState_ProblemDetectedLocally);
	SteamNetConnectionInfo_t info;
	CHECK(host.GetConnectionInfo(vanished.Host, &info) && info.m_eEndReason == k_ESteamNetConnectionEnd_Misc_Timeout);
	network.CloseAll();
	network.CloseAll();
}

TEST(FakeSteamPollGroupMapsMessagesBackThroughConnectionUserData)
{
	FakeSteamNetwork network;
	FakeSteamSockets& host = network.Sockets(HOST);
	FakeSteamSockets& ann = network.Sockets(ANN);
	FakeSteamSockets& bob = network.Sockets(BOB);
	host.CreateListenSocketP2P(VIRTUAL_PORT, 0, nullptr);
	const Pair a = Connect(network, ANN, HOST);
	const Pair b = Connect(network, BOB, HOST);

	const HSteamNetPollGroup group = host.CreatePollGroup();
	CHECK(group != 0);
	CHECK(host.SetConnectionUserData(a.Host, 11) && host.SetConnectionUserData(b.Host, 22) && host.GetConnectionUserData(a.Host) == 11);
	CHECK(host.SetConnectionPollGroup(a.Host, group) && host.SetConnectionPollGroup(b.Host, group));
	CHECK(!host.SetConnectionPollGroup(a.Host, group + 1000));

	Send(bob, network.Utils(BOB), b.Client, B(2), k_nSteamNetworkingSend_Reliable, 0);
	Send(ann, network.Utils(ANN), a.Client, B(1), k_nSteamNetworkingSend_Reliable, 0);
	Send(bob, network.Utils(BOB), b.Client, B(3), k_nSteamNetworkingSend_Reliable, 0);

	SteamNetworkingMessage_t* messages[8];
	const int count = host.ReceiveMessagesOnPollGroup(group, messages, 8);
	CHECK(count == 3);
	if (count == 3)
	{
		CHECK(messages[0]->m_nConnUserData == 22 && messages[0]->m_conn == b.Host && *static_cast<uint8_t*>(messages[0]->m_pData) == 2);
		CHECK(messages[1]->m_nConnUserData == 11 && messages[1]->m_conn == a.Host && messages[1]->m_identityPeer.GetSteamID64() == ANN);
		CHECK(messages[2]->m_nConnUserData == 22);
	}
	for (int i = 0; i < count; i++)
	{
		messages[i]->Release();
	}
	CHECK(LiveMessageCount() == 0);

	CHECK(host.DestroyPollGroup(group) && !host.DestroyPollGroup(group) && host.ReceiveMessagesOnPollGroup(group, messages, 8) == -1);
	network.CloseAll();
}

TEST(FakeSteamRecordsTheLaneAndFlagsOfEveryMessage)
{
	FakeSteamNetwork network;
	FakeSteamSockets& host = network.Sockets(HOST);
	FakeSteamSockets& client = network.Sockets(ANN);
	FakeSteamUtils& utils = network.Utils(ANN);
	host.CreateListenSocketP2P(VIRTUAL_PORT, 0, nullptr);
	const Pair pair = Connect(network, ANN, HOST);

	CHECK(client.ConfigureConnectionLanes(pair.Client, 3, nullptr, nullptr) == k_EResultOK);
	CHECK(client.ConfigureConnectionLanes(pair.Client + 1000, 3, nullptr, nullptr) == k_EResultNoConnection);
	CHECK(Send(client, utils, pair.Client, B(1), k_nSteamNetworkingSend_Reliable, 0) > 0);
	CHECK(Send(client, utils, pair.Client, B(2), k_nSteamNetworkingSend_UnreliableNoNagle, 1) > 0);
	CHECK(Send(client, utils, pair.Client, B(3), k_nSteamNetworkingSend_UnreliableNoNagle, 2) > 0);
	CHECK(Send(client, utils, pair.Client, B(4), k_nSteamNetworkingSend_Reliable, 3) == -static_cast<int64>(k_EResultInvalidParam));
	CHECK(client.SendMessageToConnection(pair.Client, "x", 1, k_nSteamNetworkingSend_Reliable, nullptr) == k_EResultOK);
	CHECK(client.Sent.size() == 4 && client.Sent[2].Lane == 2 && client.Sent[1].Flags == k_nSteamNetworkingSend_UnreliableNoNagle);
	const std::vector<Received> received = Drain(host, pair.Host);
	CHECK(received.size() == 4);
	if (received.size() == 4)
	{
		CHECK(received[0].Lane == 0 && received[0].Flags == k_nSteamNetworkingSend_Reliable);
		CHECK(received[1].Lane == 1 && received[1].Flags == 0);
		CHECK(received[2].Lane == 2 && received[2].Data == B(3));
		CHECK(received[3].Lane == 0 && received[3].Data == B('x'));
	}

	const Bytes biggest(static_cast<size_t>(k_cbMaxSteamNetworkingSocketsMessageSizeSend), 0);
	CHECK(Send(client, utils, pair.Client, biggest, k_nSteamNetworkingSend_Reliable, 0) > 0);
	CHECK(Send(client, utils, pair.Client, Bytes(biggest.size() + 1, 0), k_nSteamNetworkingSend_Reliable, 0) == -static_cast<int64>(k_EResultInvalidParam));
	Drain(host, pair.Host);
	CHECK(client.GetConnectionUserData(pair.Client) == -1);
	CHECK(LiveMessageCount() == 0);
	network.CloseAll();
}

TEST(FakeSteamUnreliableFaultsNeverTouchTheReliableLane)
{
	FakeSteamNetwork network;
	FakeSteamSockets& host = network.Sockets(HOST);
	FakeSteamSockets& client = network.Sockets(ANN);
	FakeSteamUtils& utils = network.Utils(ANN);
	host.CreateListenSocketP2P(VIRTUAL_PORT, 0, nullptr);
	const Pair pair = Connect(network, ANN, HOST);
	client.ConfigureConnectionLanes(pair.Client, 3, nullptr, nullptr);

	client.SetUnreliableFaults(2, { 0.0, 3 });
	for (uint8_t i = 1; i <= 5; i++)
	{
		Send(client, utils, pair.Client, B(i), k_nSteamNetworkingSend_UnreliableNoNagle, 2);
		Send(client, utils, pair.Client, B(static_cast<uint8_t>(100 + i)), k_nSteamNetworkingSend_Reliable, 2);
	}
	std::vector<Received> received = Drain(host, pair.Host);
	Bytes unreliable;
	Bytes reliable;
	for (const Received& message : received)
	{
		((message.Flags & k_nSteamNetworkingSend_Reliable) ? reliable : unreliable).push_back(message.Data[0]);
	}
	CHECK(reliable == Bytes({ 101, 102, 103, 104, 105 }));
	CHECK(unreliable == Bytes({ 3, 2, 1 }));
	client.FlushReorderBuffers();
	received = Drain(host, pair.Host);
	CHECK(received.size() == 2 && received[0].Data == B(5) && received[1].Data == B(4));

	client.SetUnreliableFaults(1, { 1.0, 0 });
	for (uint8_t i = 1; i <= 20; i++)
	{
		Send(client, utils, pair.Client, B(i), k_nSteamNetworkingSend_UnreliableNoNagle, 1);
	}
	CHECK(Send(client, utils, pair.Client, B(9), k_nSteamNetworkingSend_Reliable, 1) > 0);
	received = Drain(host, pair.Host);
	CHECK(received.size() == 1 && received[0].Lane == 1 && received[0].Data == B(9));

	client.SetUnreliableFaults(1, { 0.5, 0 });
	client.Reseed(7);
	for (int i = 0; i < 400; i++)
	{
		Send(client, utils, pair.Client, B(1), k_nSteamNetworkingSend_UnreliableNoNagle, 1);
	}
	received = Drain(host, pair.Host);
	CHECK(received.size() > 120 && received.size() < 280);
	CHECK(LiveMessageCount() == 0);
	network.CloseAll();
}

TEST(FakeSteamMessagesAreReceivableBeforeTheConnectedCallbackRuns)
{
	FakeSteamNetwork network;
	StatusRecorder recorder;
	FakeSteamSockets& host = network.Sockets(HOST);
	FakeSteamSockets& client = network.Sockets(ANN);
	host.CreateListenSocketP2P(VIRTUAL_PORT, 0, nullptr);
	const HSteamNetConnection clientConn = client.ConnectP2P(Identity(HOST), VIRTUAL_PORT, 0, nullptr);
	const HSteamNetConnection hostConn = host.Connections().back();
	CHECK(client.SendMessageToConnection(clientConn, "a", 1, k_nSteamNetworkingSend_Reliable, nullptr) == k_EResultOK);
	CHECK(host.SendMessageToConnection(hostConn, "x", 1, k_nSteamNetworkingSend_Reliable, nullptr) == k_EResultInvalidState);
	CHECK(Drain(host, hostConn).empty());

	host.AcceptConnection(hostConn);
	CHECK(client.SendMessageToConnection(clientConn, "b", 1, k_nSteamNetworkingSend_Reliable, nullptr) == k_EResultOK);
	CHECK(recorder.Events.empty() && network.PendingCallbacks() > 0);
	const std::vector<Received> received = Drain(host, hostConn);
	CHECK(received.size() == 2 && received[0].Data == B('a') && received[1].Data == B('b'));
	CHECK(recorder.Events.empty());
	network.RunCallbacks();
	CHECK(!recorder.Events.empty() && network.PendingCallbacks() == 0);
	network.CloseAll();
}

TEST(FakeSteamCountsEveryCallIntoAnEnd)
{
	FakeSteamNetwork network;
	FakeSteamSockets& host = network.Sockets(HOST);
	FakeSteamUtils& utils = network.Utils(HOST);
	CHECK(network.CallsFor(HOST) == 0);
	host.InitAuthentication();
	utils.InitRelayNetworkAccess();
	CHECK(network.CallsFor(HOST) == 2 && network.CallsFor(ANN) == 0);
	network.ResetCalls();
	CHECK(network.CallsFor(HOST) == 0);
	network.CloseAll();
}

TEST(FakeSteamTimesOutAnIncomingConnectionNobodyAccepts)
{
	FakeSteamNetwork network;
	StatusRecorder recorder;
	FakeSteamSockets& host = network.Sockets(HOST);
	FakeSteamSockets& client = network.Sockets(ANN);
	host.CreateListenSocketP2P(VIRTUAL_PORT, 0, nullptr);
	const HSteamNetConnection clientConn = client.ConnectP2P(Identity(HOST), VIRTUAL_PORT, 0, nullptr);
	const HSteamNetConnection hostConn = host.Connections().back();
	network.RunCallbacks();
	recorder.Events.clear();

	network.AdvanceClock(CONNECT_TIMEOUT - 1000);
	CHECK(host.StateOf(hostConn) == k_ESteamNetworkingConnectionState_Connecting && client.StateOf(clientConn) == k_ESteamNetworkingConnectionState_Connecting);
	network.AdvanceClock(2000);
	CHECK(network.Utils(HOST).GetLocalTimestamp() == network.Now());
	CHECK(host.StateOf(hostConn) == k_ESteamNetworkingConnectionState_ProblemDetectedLocally && client.StateOf(clientConn) == k_ESteamNetworkingConnectionState_ProblemDetectedLocally);
	CHECK(host.AcceptConnection(hostConn) == k_EResultInvalidState);
	network.RunCallbacks();
	CHECK(recorder.Events.size() == 2);
	for (const StatusEvent& event : recorder.Events)
	{
		CHECK(event.State == k_ESteamNetworkingConnectionState_ProblemDetectedLocally && event.EndReason == k_ESteamNetConnectionEnd_Misc_Timeout);
	}

	const Pair accepted = Connect(network, BOB, HOST);
	network.AdvanceClock(CONNECT_TIMEOUT * 2);
	CHECK(host.StateOf(accepted.Host) == k_ESteamNetworkingConnectionState_Connected);
	network.CloseAll();
}
