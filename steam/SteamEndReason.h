#pragma once

#include <DingoNet/Transport.h>

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4996)
#endif
#include <steam/steamnetworkingtypes.h>
#ifdef _MSC_VER
#pragma warning(pop)
#endif

namespace Dingo::Net::Internal
{

	inline DisconnectReason MapEndReason(int reason)
	{
		switch (reason)
		{
		case k_ESteamNetConnectionEnd_Remote_Timeout:
		case k_ESteamNetConnectionEnd_Misc_Timeout:
			return DisconnectReason::TimedOut;
		case k_ESteamNetConnectionEnd_Misc_PeerSentNoConnection:
			return DisconnectReason::Reset;
		case k_ESteamNetConnectionEnd_Misc_InternalError:
			return DisconnectReason::Error;
		case k_ESteamNetConnectionEnd_Misc_SteamConnectivity:
		case k_ESteamNetConnectionEnd_Misc_NoRelaySessionsToClient:
		case k_ESteamNetConnectionEnd_Misc_P2P_Rendezvous:
		case k_ESteamNetConnectionEnd_Misc_P2P_NAT_Firewall:
			return DisconnectReason::ConnectFailed;
		default:
			break;
		}
		if (reason >= k_ESteamNetConnectionEnd_App_Min && reason <= k_ESteamNetConnectionEnd_App_Max)
			return DisconnectReason::Closed;
		if ((reason >= k_ESteamNetConnectionEnd_Local_Min && reason <= k_ESteamNetConnectionEnd_Local_Max)
		 || (reason >= k_ESteamNetConnectionEnd_Remote_Min && reason <= k_ESteamNetConnectionEnd_Remote_Max))
			return DisconnectReason::ConnectFailed;
		return DisconnectReason::Reset;
	}

}
