#pragma once

#include "FakeSteamCallbacks.h"

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4996)
#endif
#include <steam/isteamnetworkingsockets.h>
#include <steam/isteamnetworkingutils.h>
#ifdef _MSC_VER
#pragma warning(pop)
#endif

#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <vector>

// In-process stand-in for ISteamNetworkingSockets / ISteamNetworkingUtils.
//
// Simplifications, all deliberate:
// - Messages cross to the peer at send time and are receivable at once, before any status callback runs.
//   Status callbacks queue on the network and are delivered only by FakeSteamNetwork::RunCallbacks().
//   A callback posted while RunCallbacks() dispatches waits for the next call.
// - An incoming connection nobody accepts times out after 10 s of the fake's clock (AdvanceClock): both
//   ends get ProblemDetectedLocally / Misc_Timeout.
// - Connecting goes straight to Connected on accept (no FindingRoute). A connect to a SteamID with no
//   listener on that virtual port fails at once with ProblemDetectedLocally / Misc_Timeout.
// - A client may send while Connecting: messages are held and delivered on accept (dropped if the
//   connection ends first). A listener-side connection cannot send before it accepts.
// - CloseConnection posts a callback to the closer too (state None), as the SDK says; the peer gets
//   ClosedByPeer with the end reason (0 becomes App_Generic). Closing frees the handle for good.
//   With linger the peer keeps the reliable messages it had not read yet; without, all of them are
//   dropped. Unreliable messages are dropped either way. A ClosedByPeer connection stays readable.
// - Closing a listen socket closes every connection that came in through it.
// - Send buffers: only k_ESteamNetworkingConfig_SendBufferSize is accepted as an option; see SetSendBuffer.
// - Every call into a stub that is not modelled reports a test failure and returns a default.

namespace FakeSteam
{

	using Bytes = std::vector<uint8_t>;

	// Per lane, unreliable messages only: a message is dropped with DropRate; with a ReorderWindow of N
	// (above 1) the sender holds N messages and releases them newest first. Reliable messages never are.
	struct UnreliableFaults
	{
		double DropRate = 0.0;
		size_t ReorderWindow = 0;
	};

	struct SentMessage
	{
		HSteamNetConnection Conn = 0;
		uint16 Lane = 0;
		int Flags = 0;
		Bytes Data;
	};

	class FakeSteamNetwork;

	// Messages from AllocateMessage and the receive calls that are not yet released.
	int LiveMessageCount();

	constexpr SteamNetworkingMicroseconds CONNECT_TIMEOUT = 10000000;

	SteamNetworkingMessage_t* AllocateFakeMessage(int size);

	class FakeSteamSockets final : public ISteamNetworkingSockets
	{
	public:
		FakeSteamSockets(FakeSteamNetwork& network, uint64_t self);

		uint64_t Self() const { return m_Self; }

		void SetUnreliableFaults(uint16 lane, UnreliableFaults faults);
		void Reseed(uint32_t seed);
		void FlushReorderBuffers();
		void BreakConnection(HSteamNetConnection conn, int endReason, const char* debug = "", bool notifyPeer = false);
		void CloseAll();
		void ExpirePending();

		bool Exists(HSteamNetConnection conn) const;
		ESteamNetworkingConnectionState StateOf(HSteamNetConnection conn) const;
		std::vector<HSteamNetConnection> Connections() const;
		size_t ListenSocketCount() const { return m_Listens.size(); }
		size_t PollGroupCount() const { return m_Groups.size(); }

		int Calls = 0;
		std::vector<SentMessage> Sent;
		int WastedCloses = 0;

		// The k_ESteamNetworkingConfig_SendBufferSize last passed to CreateListenSocketP2P / ConnectP2P (-1: none).
		int LastListenSendBuffer = -1;
		int LastConnectSendBuffer = -1;
		// A send fails with LimitExceeded when the bytes the peer has not read yet plus the new message pass a
		// connection's send buffer (0: no limit; a connection takes its listen socket's or ConnectP2P's option).
		void SetSendBuffer(HSteamNetConnection conn, int bytes);
		// Every send on the connection fails with this result (k_EResultOK: none).
		void FailSends(HSteamNetConnection conn, EResult result);

		HSteamListenSocket CreateListenSocketIP(const SteamNetworkingIPAddr&, int, const SteamNetworkingConfigValue_t*) override;
		HSteamNetConnection ConnectByIPAddress(const SteamNetworkingIPAddr&, int, const SteamNetworkingConfigValue_t*) override;
		HSteamListenSocket CreateListenSocketP2P(int virtualPort, int, const SteamNetworkingConfigValue_t*) override;
		HSteamNetConnection ConnectP2P(const SteamNetworkingIdentity& remote, int virtualPort, int, const SteamNetworkingConfigValue_t*) override;
		EResult AcceptConnection(HSteamNetConnection conn) override;
		bool CloseConnection(HSteamNetConnection conn, int reason, const char* debug, bool linger) override;
		bool CloseListenSocket(HSteamListenSocket socket) override;
		bool SetConnectionUserData(HSteamNetConnection conn, int64 userData) override;
		int64 GetConnectionUserData(HSteamNetConnection conn) override;
		void SetConnectionName(HSteamNetConnection, const char*) override;
		bool GetConnectionName(HSteamNetConnection, char*, int) override;
		EResult SendMessageToConnection(HSteamNetConnection conn, const void* data, uint32 size, int flags, int64* outNumber) override;
		void SendMessages(int count, SteamNetworkingMessage_t* const* messages, int64* outNumberOrResult) override;
		EResult FlushMessagesOnConnection(HSteamNetConnection) override;
		int ReceiveMessagesOnConnection(HSteamNetConnection conn, SteamNetworkingMessage_t** out, int max) override;
		bool GetConnectionInfo(HSteamNetConnection conn, SteamNetConnectionInfo_t* info) override;
		EResult GetConnectionRealTimeStatus(HSteamNetConnection, SteamNetConnectionRealTimeStatus_t*, int, SteamNetConnectionRealTimeLaneStatus_t*) override;
		int GetDetailedConnectionStatus(HSteamNetConnection, char*, int) override;
		bool GetListenSocketAddress(HSteamListenSocket, SteamNetworkingIPAddr*) override;
		bool CreateSocketPair(HSteamNetConnection*, HSteamNetConnection*, bool, const SteamNetworkingIdentity*, const SteamNetworkingIdentity*) override;
		EResult ConfigureConnectionLanes(HSteamNetConnection conn, int lanes, const int*, const uint16*) override;
		bool GetIdentity(SteamNetworkingIdentity* identity) override;
		ESteamNetworkingAvailability InitAuthentication() override;
		ESteamNetworkingAvailability GetAuthenticationStatus(SteamNetAuthenticationStatus_t*) override;
		HSteamNetPollGroup CreatePollGroup() override;
		bool DestroyPollGroup(HSteamNetPollGroup group) override;
		bool SetConnectionPollGroup(HSteamNetConnection conn, HSteamNetPollGroup group) override;
		int ReceiveMessagesOnPollGroup(HSteamNetPollGroup group, SteamNetworkingMessage_t** out, int max) override;
		bool ReceivedRelayAuthTicket(const void*, int, SteamDatagramRelayAuthTicket*) override;
		int FindRelayAuthTicketForServer(const SteamNetworkingIdentity&, int, SteamDatagramRelayAuthTicket*) override;
		HSteamNetConnection ConnectToHostedDedicatedServer(const SteamNetworkingIdentity&, int, int, const SteamNetworkingConfigValue_t*) override;
		uint16 GetHostedDedicatedServerPort() override;
		SteamNetworkingPOPID GetHostedDedicatedServerPOPID() override;
		EResult GetHostedDedicatedServerAddress(SteamDatagramHostedAddress*) override;
		HSteamListenSocket CreateHostedDedicatedServerListenSocket(int, int, const SteamNetworkingConfigValue_t*) override;
		EResult GetGameCoordinatorServerLogin(SteamDatagramGameCoordinatorServerLogin*, int*, void*) override;
		HSteamNetConnection ConnectP2PCustomSignaling(ISteamNetworkingConnectionSignaling*, const SteamNetworkingIdentity*, int, int, const SteamNetworkingConfigValue_t*) override;
		bool ReceivedP2PCustomSignal(const void*, int, ISteamNetworkingSignalingRecvContext*) override;
		bool GetCertificateRequest(int*, void*, SteamNetworkingErrMsg&) override;
		bool SetCertificate(const void*, int, SteamNetworkingErrMsg&) override;
		void ResetIdentity(const SteamNetworkingIdentity*) override;
		void RunCallbacks() override;
		bool BeginAsyncRequestFakeIP(int) override;
		void GetFakeIP(int, SteamNetworkingFakeIPResult_t*) override;
		HSteamListenSocket CreateListenSocketP2PFakeIP(int, int, const SteamNetworkingConfigValue_t*) override;
		EResult GetRemoteFakeIPForConnection(HSteamNetConnection, SteamNetworkingIPAddr*) override;
		ISteamNetworkingFakeUDPPort* CreateFakeUDPPort(int) override;

	private:
		struct Inbound
		{
			Bytes Data;
			int Flags = 0;
			uint16 Lane = 0;
			int64 Number = 0;
			uint64_t Arrival = 0;
		};

		struct Connection
		{
			uint64_t Remote = 0;
			HSteamNetConnection Peer = 0;
			HSteamListenSocket Listen = 0;
			bool Incoming = false;
			ESteamNetworkingConnectionState State = k_ESteamNetworkingConnectionState_None;
			int EndReason = 0;
			std::string EndDebug;
			int64 UserData = -1;
			SteamNetworkingMicroseconds Created = 0;
			HSteamNetPollGroup Group = 0;
			int Lanes = 1;
			int64 NextNumber = 1;
			int SendBuffer = 0;
			EResult FailWith = k_EResultOK;
			std::deque<Inbound> Inbox;
			std::vector<Inbound> Outgoing;
			std::map<uint16, std::vector<Inbound>> Reordering;
		};

		static bool IsLive(const Connection& connection);
		Connection* Find(HSteamNetConnection conn);
		const Connection* Find(HSteamNetConnection conn) const;
		void SetState(HSteamNetConnection handle, Connection& connection, ESteamNetworkingConnectionState state);
		void Post(HSteamNetConnection handle, const Connection& connection, ESteamNetworkingConnectionState oldState);
		static int SendBufferOf(int options, const SteamNetworkingConfigValue_t* values);
		size_t UnreadBytesToPeer(const Connection& connection) const;
		HSteamNetConnection AcceptIncoming(uint64_t from, HSteamNetConnection peer, HSteamListenSocket listen);
		void PeerAccepted(HSteamNetConnection handle);
		void PeerClosed(HSteamNetConnection handle, int reason, const std::string& debug, bool linger);
		void DestroyConnection(HSteamNetConnection handle, int reason, const std::string& debug, bool linger);
		EResult Submit(HSteamNetConnection handle, const void* data, size_t size, int flags, uint16 lane, int64* outNumber);
		void Transmit(Connection& from, Inbound message);
		void Enqueue(const Connection& from, Inbound message);
		void FlushLane(Connection& from, uint16 lane);
		SteamNetworkingMessage_t* Materialize(HSteamNetConnection handle, const Connection& connection, Inbound message) const;

		FakeSteamNetwork& m_Network;
		uint64_t m_Self;
		std::map<HSteamNetConnection, Connection> m_Connections;
		std::map<HSteamListenSocket, int> m_Listens;
		std::map<HSteamListenSocket, int> m_ListenSendBuffers;
		std::map<HSteamNetPollGroup, bool> m_Groups;
		std::map<uint16, UnreliableFaults> m_Faults;
		std::mt19937 m_Rng{ 1 };
	};

	class FakeSteamUtils final : public ISteamNetworkingUtils
	{
	public:
		explicit FakeSteamUtils(FakeSteamNetwork& network);

		int Calls = 0;

		SteamNetworkingMessage_t* AllocateMessage(int size) override;
		ESteamNetworkingAvailability GetRelayNetworkStatus(SteamRelayNetworkStatus_t* details) override;
		float GetLocalPingLocation(SteamNetworkPingLocation_t&) override;
		int EstimatePingTimeBetweenTwoLocations(const SteamNetworkPingLocation_t&, const SteamNetworkPingLocation_t&) override;
		int EstimatePingTimeFromLocalHost(const SteamNetworkPingLocation_t&) override;
		void ConvertPingLocationToString(const SteamNetworkPingLocation_t&, char*, int) override;
		bool ParsePingLocationString(const char*, SteamNetworkPingLocation_t&) override;
		bool CheckPingDataUpToDate(float) override;
		int GetPingToDataCenter(SteamNetworkingPOPID, SteamNetworkingPOPID*) override;
		int GetDirectPingToPOP(SteamNetworkingPOPID) override;
		int GetPOPCount() override;
		int GetPOPList(SteamNetworkingPOPID*, int) override;
		SteamNetworkingMicroseconds GetLocalTimestamp() override;
		void SetDebugOutputFunction(ESteamNetworkingSocketsDebugOutputType, FSteamNetworkingSocketsDebugOutput) override;
		ESteamNetworkingFakeIPType GetIPv4FakeIPType(uint32) override;
		EResult GetRealIdentityForFakeIP(const SteamNetworkingIPAddr&, SteamNetworkingIdentity*) override;
		bool SetConfigValue(ESteamNetworkingConfigValue, ESteamNetworkingConfigScope, intptr_t, ESteamNetworkingConfigDataType, const void*) override;
		ESteamNetworkingGetConfigValueResult GetConfigValue(ESteamNetworkingConfigValue, ESteamNetworkingConfigScope, intptr_t, ESteamNetworkingConfigDataType*, void*, size_t*) override;
		const char* GetConfigValueInfo(ESteamNetworkingConfigValue, ESteamNetworkingConfigDataType*, ESteamNetworkingConfigScope*) override;
		ESteamNetworkingConfigValue IterateGenericEditableConfigValues(ESteamNetworkingConfigValue, bool) override;
		void SteamNetworkingIPAddr_ToString(const SteamNetworkingIPAddr&, char*, size_t, bool) override;
		bool SteamNetworkingIPAddr_ParseString(SteamNetworkingIPAddr*, const char*) override;
		ESteamNetworkingFakeIPType SteamNetworkingIPAddr_GetFakeIPType(const SteamNetworkingIPAddr&) override;
		void SteamNetworkingIdentity_ToString(const SteamNetworkingIdentity&, char*, size_t) override;
		bool SteamNetworkingIdentity_ParseString(SteamNetworkingIdentity*, const char*) override;

	private:
		FakeSteamNetwork& m_Network;
	};

	class FakeSteamNetwork
	{
	public:
		FakeSteamNetwork() = default;
		~FakeSteamNetwork();
		FakeSteamNetwork(const FakeSteamNetwork&) = delete;
		FakeSteamNetwork& operator=(const FakeSteamNetwork&) = delete;

		FakeSteamSockets& Sockets(uint64_t steamId);
		FakeSteamUtils& Utils(uint64_t steamId);

		size_t RunCallbacks();
		size_t PendingCallbacks() const { return m_Callbacks.size(); }
		void FlushReorderBuffers();
		int CallsFor(uint64_t steamId);
		void ResetCalls();
		void AdvanceClock(SteamNetworkingMicroseconds microseconds);
		void CloseAll();

		bool AllowOpenAtDestruction = false;
		SteamNetworkingMicroseconds Now() const { return m_Clock; }

	private:
		friend class FakeSteamSockets;
		friend class FakeSteamUtils;

		FakeSteamSockets* FindSockets(uint64_t steamId);
		uint32 NextHandle() { return ++m_Handle; }
		uint64_t NextArrival() { return ++m_Arrival; }

		std::map<uint64_t, std::unique_ptr<FakeSteamSockets>> m_Sockets;
		std::map<uint64_t, std::unique_ptr<FakeSteamUtils>> m_Utils;
		std::deque<SteamNetConnectionStatusChangedCallback_t> m_Callbacks;
		uint32 m_Handle = 100;
		uint64_t m_Arrival = 0;
		SteamNetworkingMicroseconds m_Clock = 1000000;
	};

}
