#pragma once

#include <DingoNet/Log.h>
#include <DingoNet/Transport.h>

#include <chrono>
#include <functional>
#include <memory>
#include <string_view>

class ISteamNetworkingSockets;
class ISteamNetworkingUtils;

namespace Dingo::Net
{

	struct SteamSocketsParams
	{
		int VirtualPort = 0;
		std::function<void(LogLevel level, std::string_view message)> Log;
		std::function<bool()> IsAlive;
		// How long a host keeps an incoming connection from a user `Allowed` refuses, asking again each Poll
		// (the lobby may list a rejoiner late), before closing it.
		std::chrono::milliseconds AdmitWait{ 3000 };
		size_t MaxPendingConnects = 64;
		size_t MaxReadBytesPerPoll = 256 * 1024;
		// Steam's send buffer per connection (k_ESteamNetworkingConfig_SendBufferSize); 0 keeps Steam's own default (512 KB).
		// A reliable send Steam refuses, a full buffer included, ends the connection with Error.
		size_t SendBufferBytes = 4 * 1024 * 1024;
		// Null reads std::chrono::steady_clock; a test or a game's own net clock can drive it instead.
		std::function<std::chrono::steady_clock::time_point()> Clock;
	};

	// Connection-oriented peer-to-peer over Steam (ISteamNetworkingSockets): one connection per peer, with
	// reliable, unreliable and sequenced lanes. Peers are counters from 1 (SteamIdOf maps back). Both ends pick
	// the same transport: it does not talk to SteamTransport. Compiled by the game against its own Steamworks
	// SDK, after SteamAPI_Init(); the game pumps SteamAPI_RunCallbacks.
	class SteamSocketsTransport final : public Transport
	{
	public:
		using Allowed = std::function<bool(uint64_t steamId)>;
		using Log = std::function<void(LogLevel level, std::string_view message)>;

		// Only ISteamNetworkingSockets from SteamNetworkingSockets() (the client interfaces) is supported: a game server's
		// interface delivers its status callbacks through SteamGameServer_RunCallbacks, which this class does not hear.
		// A host with a null `allowed` refuses every connection at once, as SteamTransport does (one warning at Listen).
		// Both return null when an interface is null or `IsAlive` says no. Destroy (or Close) the transport
		// before SteamAPI_Shutdown(), or pass `IsAlive`: while it returns false, no call reaches Steam. Close
		// lets Steam flush reliable data on its own thread, so SteamAPI_Shutdown right after it can cut it short.
		static std::unique_ptr<SteamSocketsTransport> Listen(ISteamNetworkingSockets* sockets, ISteamNetworkingUtils* utils, Allowed allowed, SteamSocketsParams params = {});
		static std::unique_ptr<SteamSocketsTransport> Connect(ISteamNetworkingSockets* sockets, ISteamNetworkingUtils* utils, uint64_t hostSteamId, SteamSocketsParams params = {});
		~SteamSocketsTransport() override;

		uint64_t SteamIdOf(PeerId peer) const;

		void Send(PeerId to, std::span<const uint8_t> data, Delivery delivery) override;
		void Poll(std::vector<Packet>& packets, std::vector<PeerEvent>& events) override;
		void Disconnect(PeerId peer) override;
		// A host's Close ends its connections ungracefully (Steam's CloseListenSocket): the unflushed reliable tail may be lost. For a graceful shutdown Disconnect the peers and keep SteamAPI_RunCallbacks running for about a second first.
		void Close() override;
		std::string Describe() const override;
		TransportCapabilities Capabilities() const override;
		void SetSessionStartTest(SessionStartTest test) override;

	private:
		SteamSocketsTransport() = default;
		struct Impl;
		std::unique_ptr<Impl> m_Impl;
	};

}
