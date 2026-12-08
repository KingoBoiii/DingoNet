#pragma once

#include "SteamSocketsTransport.h"

#include <DingoNet/UdpTransport.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>

namespace Dingo::Net
{

	struct OnlineAddress
	{
		std::string Address;
		uint16_t Port = 0;
	};

	// A SteamSocketsTransport while Steam is up (both interfaces non-null and `IsAlive`, if set, says yes), else a
	// UdpTransport on `udpAddress`:`udpPort` (0 lets the system choose; UdpTransport::GetPort reports it). A Steam
	// transport that fails to start also falls back, with a warning through `steam.Log`. Null if the UDP host fails too.
	// `allowed` applies only to the Steam path: a UDP host admits anyone, a Steam host with a null `allowed` refuses everyone.
	// Host and client must take the same path: a client with Steam up never tries the UDP address.
	std::unique_ptr<Transport> HostOnline(ISteamNetworkingSockets* sockets, ISteamNetworkingUtils* utils, SteamSocketsTransport::Allowed allowed, uint16_t udpPort, SteamSocketsParams steam = {}, UdpParams udp = {}, std::string udpAddress = "0.0.0.0");

	// A SteamSocketsTransport to `hostSteamId` while Steam is up, else (or when it fails to start) a UdpTransport to
	// `address`. Null, with an error through `steam.Log`, when neither path is available: a SteamID alone cannot fall back.
	std::unique_ptr<Transport> JoinOnline(ISteamNetworkingSockets* sockets, ISteamNetworkingUtils* utils, uint64_t hostSteamId, std::optional<OnlineAddress> address, SteamSocketsParams steam = {}, UdpParams udp = {});

}
