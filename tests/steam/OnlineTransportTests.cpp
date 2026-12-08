#include "TestFramework.h"
#include "TransportTestUtils.h"

#include "FakeSteamSockets.h"
#include "OnlineTransport.h"

#include <memory>
#include <string>
#include <string_view>
#include <vector>

using namespace Dingo::Net;
using TransportTest::Endpoint;
using TransportTest::PumpUntil;
using TransportTest::Text;

namespace
{

	using Kind = PeerEvent::Kind;

	constexpr uint64_t HOST = 76561190000000001ull;
	constexpr uint64_t ANN = 76561190000000002ull;

	SteamSocketsParams Params()
	{
		SteamSocketsParams params;
		params.VirtualPort = 7;
		return params;
	}

}

TEST(OnlineTransportFallsBackToUdpWithoutSteamBothWays)
{
	auto host = HostOnline(nullptr, nullptr, [](uint64_t) { return true; }, 0, Params(), {}, "127.0.0.1");
	UdpTransport* udpHost = dynamic_cast<UdpTransport*>(host.get());
	CHECK(udpHost != nullptr);
	if (!udpHost) return;
	auto client = JoinOnline(nullptr, nullptr, ANN, OnlineAddress{ "127.0.0.1", udpHost->GetPort() }, Params());
	CHECK(dynamic_cast<UdpTransport*>(client.get()) != nullptr);
	if (!client) return;

	Endpoint h(host.get());
	Endpoint c(client.get());
	CHECK(PumpUntil({ &h, &c }, [&] { return h.Has(Kind::Connected) && c.Has(Kind::Connected); }));
	const PeerId toClient = h.Find(Kind::Connected)->Peer;
	const PeerId toHost = c.Find(Kind::Connected)->Peer;
	host->Send(toClient, Text("down"), Delivery::Reliable);
	client->Send(toHost, Text("up"), Delivery::Reliable);
	CHECK(PumpUntil({ &h, &c }, [&] { return !h.Packets.empty() && !c.Packets.empty(); }));
	CHECK(h.Packets.size() == 1 && h.Packets[0].Data == Text("up"));
	CHECK(c.Packets.size() == 1 && c.Packets[0].Data == Text("down"));
}

TEST(OnlineTransportJoinWithoutSteamOrAddressReturnsNull)
{
	std::string logged;
	SteamSocketsParams params = Params();
	params.Log = [&logged](LogLevel level, std::string_view message)
	{
		if (level == LogLevel::Error) logged = std::string(message);
	};
	CHECK(!JoinOnline(nullptr, nullptr, ANN, std::nullopt, params));
	CHECK(!logged.empty());

	FakeSteam::FakeSteamNetwork net;
	params.IsAlive = [] { return false; };
	CHECK(!JoinOnline(&net.Sockets(ANN), &net.Utils(ANN), HOST, std::nullopt, params));
	CHECK(net.CallsFor(ANN) == 0);
}

TEST(OnlineTransportUsesSteamSocketsWhileSteamIsUp)
{
	FakeSteam::FakeSteamNetwork net;
	auto host = HostOnline(&net.Sockets(HOST), &net.Utils(HOST), [](uint64_t) { return true; }, 0, Params(), {}, "127.0.0.1");
	auto client = JoinOnline(&net.Sockets(ANN), &net.Utils(ANN), HOST, std::nullopt, Params());
	CHECK(dynamic_cast<SteamSocketsTransport*>(host.get()) != nullptr);
	CHECK(dynamic_cast<SteamSocketsTransport*>(client.get()) != nullptr);
}

TEST(OnlineTransportFallsBackWhenTheSteamTransportFailsToStart)
{
	FakeSteam::FakeSteamNetwork net;
	std::vector<std::string> warnings;
	SteamSocketsParams params = Params();
	params.Log = [&warnings](LogLevel level, std::string_view message)
	{
		if (level == LogLevel::Warn) warnings.emplace_back(message);
	};
	auto clientless = JoinOnline(&net.Sockets(ANN), &net.Utils(ANN), 0, OnlineAddress{ "127.0.0.1", 1 }, params);
	CHECK(dynamic_cast<UdpTransport*>(clientless.get()) != nullptr);
	CHECK(warnings.size() == 1);
}

TEST(OnlineTransportHostWithSteamDownMakesUdpAndTouchesNoSteamCall)
{
	FakeSteam::FakeSteamNetwork net;
	SteamSocketsParams params = Params();
	params.IsAlive = [] { return false; };
	auto host = HostOnline(&net.Sockets(HOST), &net.Utils(HOST), [](uint64_t) { return true; }, 0, params, {}, "127.0.0.1");
	CHECK(dynamic_cast<UdpTransport*>(host.get()) != nullptr);
	CHECK(net.CallsFor(HOST) == 0);
}

TEST(OnlineTransportHostFallsBackToUdpWhenListenFailsAndWarnsOnce)
{
	FakeSteam::FakeSteamNetwork net;
	std::vector<std::string> warnings;
	SteamSocketsParams params = Params();
	params.Log = [&warnings](LogLevel level, std::string_view message)
	{
		if (level == LogLevel::Warn) warnings.emplace_back(message);
	};
	auto first = HostOnline(&net.Sockets(HOST), &net.Utils(HOST), [](uint64_t) { return true; }, 0, params, {}, "127.0.0.1");
	CHECK(dynamic_cast<SteamSocketsTransport*>(first.get()) != nullptr && warnings.empty());
	auto second = HostOnline(&net.Sockets(HOST), &net.Utils(HOST), [](uint64_t) { return true; }, 0, params, {}, "127.0.0.1");
	CHECK(dynamic_cast<UdpTransport*>(second.get()) != nullptr);
	CHECK(warnings.size() == 1);
}
