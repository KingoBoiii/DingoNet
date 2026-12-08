#include "TestFramework.h"

#include "FakeSteamSockets.h"
#include "SteamSocketsTransport.h"

#include <DingoNet/Conditioner.h>
#include <DingoNet/Session.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace Dingo::Net;

namespace
{

	using Kind = Session::Event::Kind;

	constexpr uint64_t HOST = 76561190000000001ull;
	constexpr uint64_t ANN = 76561190000000002ull;
	constexpr uint64_t BOB = 76561190000000003ull;
	constexpr uint64_t CAL = 76561190000000004ull;
	constexpr uint8_t GAME_ID = 0x10;
	constexpr auto STEP = std::chrono::milliseconds(25);

	class PumpedTransport final : public TransportDecorator
	{
	public:
		PumpedTransport(FakeSteam::FakeSteamNetwork& network, std::unique_ptr<Transport> inner) : TransportDecorator(std::move(inner)), m_Network(network) {}

		~PumpedTransport() override
		{
			m_Inner.reset();
		}

		void Poll(std::vector<Packet>& packets, std::vector<PeerEvent>& events) override
		{
			m_Network.RunCallbacks();
			TransportDecorator::Poll(packets, events);
		}

	private:
		FakeSteam::FakeSteamNetwork& m_Network;
	};

	struct Node
	{
		explicit Node(SessionParams params) : S(std::move(params)) {}

		Session S;
		std::vector<Session::Event> Events;
		std::vector<Session::Message> Messages;

		void Update()
		{
			S.Update();
			for (Session::Event& e : S.TakeEvents())
			{
				Events.push_back(std::move(e));
			}
			for (Session::Message& m : S.TakeMessages())
			{
				Messages.push_back(std::move(m));
			}
		}

		int Count(Kind kind) const
		{
			return static_cast<int>(std::count_if(Events.begin(), Events.end(), [kind](const Session::Event& e) { return e.Type == kind; }));
		}

		const Session::Event* Find(Kind kind) const
		{
			for (const Session::Event& e : Events)
			{
				if (e.Type == kind) return &e;
			}
			return nullptr;
		}
	};

	struct World
	{
		FakeSteam::FakeSteamNetwork Net;
		std::chrono::steady_clock::time_point Now{};
		bool Weather = false;
		uint32_t Seeds = 0;
		std::vector<std::unique_ptr<Node>> Nodes;

		SessionParams SessionConfig()
		{
			SessionParams params;
			params.MaxSlots = 4;
			params.Protocol = 20;
			params.ContentHash = 0x11223344;
			params.Build = "test";
			params.Timeout = 20.0;
			params.Clock = [this] { return Now; };
			return params;
		}

		std::unique_ptr<Transport> Wrap(std::unique_ptr<SteamSocketsTransport> steam)
		{
			std::unique_ptr<Transport> transport = std::make_unique<PumpedTransport>(Net, std::move(steam));
			if (!Weather) return transport;
			ConditionerParams conditioner;
			conditioner.LagSeconds = 0.1;
			conditioner.JitterSeconds = 0.03;
			conditioner.Seed = 1000 + ++Seeds;
			conditioner.Clock = [this] { return Now; };
			return std::make_unique<Conditioner>(std::move(transport), conditioner);
		}

		SteamSocketsParams TransportConfig()
		{
			SteamSocketsParams params;
			params.VirtualPort = 7;
			params.Clock = [this] { return Now; };
			return params;
		}

		void Fault(uint64_t self)
		{
			if (!Weather) return;
			FakeSteam::FakeSteamSockets& sockets = Net.Sockets(self);
			sockets.SetUnreliableFaults(1, { 0.1, 2 });
			sockets.SetUnreliableFaults(2, { 0.1, 2 });
			sockets.Reseed(static_cast<uint32_t>(self & 0xFFFF));
		}

		Node& StartHost(SteamSocketsTransport::Allowed allowed)
		{
			Fault(HOST);
			Nodes.push_back(std::make_unique<Node>(SessionConfig()));
			Nodes.back()->S.StartHost(Wrap(SteamSocketsTransport::Listen(&Net.Sockets(HOST), &Net.Utils(HOST), std::move(allowed), TransportConfig())), "Host");
			return *Nodes.back();
		}

		Node& AddClient(uint64_t self, const std::string& name)
		{
			Nodes.push_back(std::make_unique<Node>(SessionConfig()));
			Fault(self);
			Join(*Nodes.back(), self, name);
			return *Nodes.back();
		}

		void Join(Node& node, uint64_t self, const std::string& name)
		{
			node.S.StartClient(Wrap(SteamSocketsTransport::Connect(&Net.Sockets(self), &Net.Utils(self), HOST, TransportConfig())), name);
		}

		void Step()
		{
			Now += STEP;
			for (std::unique_ptr<Node>& node : Nodes)
			{
				node->Update();
			}
		}

		template<typename Done>
		bool StepUntil(Done done, int maxSteps)
		{
			for (int i = 0; i < maxSteps; i++)
			{
				if (done()) return true;
				Step();
			}
			return done();
		}
	};

	void SendCounter(Session& session, int slot, uint32_t counter)
	{
		uint8_t data[5] = { GAME_ID };
		std::memcpy(data + 1, &counter, 4);
		session.Send(slot, data, Delivery::UnreliableSequenced);
	}

}

TEST(SteamSocketsSessionRejoinAtOnceGetsANewConnectionAndASeat)
{
	World world;
	Node& host = world.StartHost([](uint64_t id) { return id == ANN; });
	Node& client = world.AddClient(ANN, "Ann");
	CHECK(world.StepUntil([&] { return client.S.Connected(); }, 40));
	CHECK(host.S.SeatedCount() == 2);

	client.S.Stop();
	world.Join(client, ANN, "Ann");
	CHECK(world.StepUntil([&] { return client.Count(Kind::Welcomed) == 2; }, 40));
	CHECK(client.S.Connected() && client.S.LocalSlot() == 1);
	CHECK(host.Count(Kind::Joined) == 2 && host.Count(Kind::Left) == 1 && host.S.SeatedCount() == 2);
	CHECK(host.Find(Kind::Rejected) == nullptr);
}

TEST(SteamSocketsSessionRejoinWaitsForTheLobbyToListTheUser)
{
	auto listedAt = std::chrono::steady_clock::time_point{};
	World world;
	Node& host = world.StartHost([&world, &listedAt](uint64_t id) { return id == ANN && world.Now >= listedAt; });
	Node& client = world.AddClient(ANN, "Ann");
	CHECK(world.StepUntil([&] { return client.S.Connected(); }, 40));

	client.S.Stop();
	listedAt = world.Now + std::chrono::seconds(1);
	const auto leftAt = world.Now;
	world.Join(client, ANN, "Ann");
	for (int i = 0; i < 20; i++)
	{
		world.Step();
	}
	CHECK(!client.S.Connected() && host.S.SeatedCount() == 1);

	CHECK(world.StepUntil([&] { return client.Count(Kind::Welcomed) == 2; }, 80));
	CHECK(world.Now - leftAt >= std::chrono::seconds(1) && world.Now - leftAt < std::chrono::seconds(3));
	CHECK(client.S.Connected() && host.S.SeatedCount() == 2 && host.Count(Kind::Joined) == 2);
}

TEST(SteamSocketsSessionHandshakeCompletesWithLossAndLatency)
{
	World world;
	world.Weather = true;
	Node& host = world.StartHost([](uint64_t) { return true; });
	Node& client = world.AddClient(ANN, "Ann");
	CHECK(world.StepUntil([&] { return client.S.Connected() && host.S.SeatedCount() == 2; }, 120));
	CHECK(client.S.LocalSlot() == 1 && client.S.NameOf(0) == "Host" && host.S.NameOf(1) == "Ann");
	CHECK(host.Count(Kind::Rejected) == 0 && client.Count(Kind::Lost) == 0);
}

TEST(SteamSocketsSessionFourSeatsSurviveAKickAndARejoinWithLossAndLatency)
{
	World world;
	world.Weather = true;
	Node& host = world.StartHost([](uint64_t) { return true; });
	Node& ann = world.AddClient(ANN, "Ann");
	Node& bob = world.AddClient(BOB, "Bob");
	Node& cal = world.AddClient(CAL, "Cal");
	CHECK(world.StepUntil([&] { return host.S.SeatedCount() == 4 && ann.S.Connected() && bob.S.Connected() && cal.S.Connected(); }, 200));

	const int bobSlot = bob.S.LocalSlot();
	host.S.Kick(bobSlot);
	CHECK(world.StepUntil([&] { return bob.Count(Kind::Lost) == 1 && host.S.SeatedCount() == 3; }, 120));
	CHECK(bob.Find(Kind::Lost) && bob.Find(Kind::Lost)->Leave == LeaveReason::Kicked);
	CHECK(host.Find(Kind::Left) && host.Find(Kind::Left)->Leave == LeaveReason::Kicked);

	world.Join(bob, BOB, "Bob");
	CHECK(world.StepUntil([&] { return bob.Count(Kind::Welcomed) == 2 && host.S.SeatedCount() == 4; }, 160));
	CHECK(bob.S.Connected() && ann.S.Connected() && cal.S.Connected());
	CHECK(ann.S.SeatedCount() == 4 && cal.S.SeatedCount() == 4);
}

TEST(SteamSocketsSessionSequencedStreamNeverGoesBackwardsOverReorderingAndLoss)
{
	World world;
	world.Weather = true;
	Node& host = world.StartHost([](uint64_t) { return true; });
	Node& client = world.AddClient(ANN, "Ann");
	CHECK(world.StepUntil([&] { return client.S.Connected() && host.S.SeatedCount() == 2; }, 120));
	client.Messages.clear();

	constexpr uint32_t SENT = 80;
	for (uint32_t counter = 1; counter <= SENT; counter++)
	{
		SendCounter(host.S, 1, counter);
		world.Step();
		world.Step();
	}
	for (int i = 0; i < 40; i++)
	{
		world.Step();
	}

	uint32_t last = 0;
	bool backwards = false;
	size_t received = 0;
	for (const Session::Message& message : client.Messages)
	{
		if (message.Data.size() != 5 || message.Data[0] != GAME_ID) continue;
		uint32_t counter = 0;
		std::memcpy(&counter, message.Data.data() + 1, 4);
		backwards = backwards || counter <= last;
		last = counter;
		received++;
	}
	CHECK(!backwards);
	CHECK(received >= SENT * 3 / 10);
	CHECK(received <= SENT * 3 / 4);
}
