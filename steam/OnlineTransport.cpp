#include "OnlineTransport.h"

#include <format>
#include <utility>

namespace Dingo::Net
{

	namespace
	{

		bool SteamUp(ISteamNetworkingSockets* sockets, ISteamNetworkingUtils* utils, const SteamSocketsParams& params)
		{
			return sockets && utils && (!params.IsAlive || params.IsAlive());
		}

		void Say(const SteamSocketsParams& params, LogLevel level, const std::string& message)
		{
			if (params.Log) params.Log(level, message);
		}

	}

	std::unique_ptr<Transport> HostOnline(ISteamNetworkingSockets* sockets, ISteamNetworkingUtils* utils, SteamSocketsTransport::Allowed allowed, uint16_t udpPort, SteamSocketsParams steam, UdpParams udp, std::string udpAddress)
	{
		if (SteamUp(sockets, utils, steam))
		{
			if (std::unique_ptr<SteamSocketsTransport> transport = SteamSocketsTransport::Listen(sockets, utils, std::move(allowed), steam))
			{
				return transport;
			}
			Say(steam, LogLevel::Warn, "Steam host failed to start; hosting over UDP");
		}
		std::string error;
		std::unique_ptr<UdpTransport> transport = UdpTransport::Listen(udpAddress, udpPort, error, udp);
		if (!transport) Say(steam, LogLevel::Error, std::format("UDP host on {}:{} failed: {}", udpAddress, udpPort, error));
		return transport;
	}

	std::unique_ptr<Transport> JoinOnline(ISteamNetworkingSockets* sockets, ISteamNetworkingUtils* utils, uint64_t hostSteamId, std::optional<OnlineAddress> address, SteamSocketsParams steam, UdpParams udp)
	{
		if (SteamUp(sockets, utils, steam))
		{
			if (std::unique_ptr<SteamSocketsTransport> transport = SteamSocketsTransport::Connect(sockets, utils, hostSteamId, steam))
			{
				return transport;
			}
			Say(steam, LogLevel::Warn, "Steam connect failed to start; trying UDP");
		}
		if (!address)
		{
			Say(steam, LogLevel::Error, "no way to reach the host: Steam is down and no UDP address was given");
			return nullptr;
		}
		std::string error;
		std::unique_ptr<UdpTransport> transport = UdpTransport::Connect(address->Address, address->Port, error, udp);
		if (!transport) Say(steam, LogLevel::Error, std::format("UDP connect to {}:{} failed: {}", address->Address, address->Port, error));
		return transport;
	}

}
