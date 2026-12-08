#include "TestFramework.h"
#include "TransportTestUtils.h"

#include <DingoNet/Bytes.h>
#include <DingoNet/Conditioner.h>
#include <DingoNet/LoopbackTransport.h>
#include <DingoNet/Replication.h>
#include <DingoNet/Session.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <map>
#include <memory>
#include <tuple>
#include <vector>

using namespace Dingo::Net;
using TransportTest::LogCapture;

namespace
{

	using Bytes = std::vector<uint8_t>;
	using EK = Replicator::Event::Kind;
	using Entries = std::vector<std::pair<NetId, std::span<const uint8_t>>>;

	constexpr uint16_t PROTOCOL = 30;
	constexpr uint32_t CONTENT = 0xABCD0123;
	constexpr uint8_t TRACK_ID = 0xE6;

	struct FakeClock
	{
		std::chrono::steady_clock::time_point Now{};
	};

	class Tap final : public TransportDecorator
	{
	public:
		using TransportDecorator::TransportDecorator;

		void Send(PeerId to, std::span<const uint8_t> data, Delivery delivery) override
		{
			if (IsUnreliable(delivery))
			{
				Sizes.push_back(data.size());
				Packets.emplace_back(data.begin(), data.end());
			}
			TransportDecorator::Send(to, data, delivery);
		}

		std::vector<size_t> Sizes;
		std::vector<std::vector<uint8_t>> Packets;
	};

	class Capped final : public TransportDecorator
	{
	public:
		Capped(std::unique_ptr<Transport> inner, size_t advertised, size_t dropAbove) : TransportDecorator(std::move(inner)), m_Advertised(advertised), m_DropAbove(dropAbove) {}

		void Send(PeerId to, std::span<const uint8_t> data, Delivery delivery) override
		{
			if (delivery == Delivery::Reliable && data.size() > m_DropAbove)
			{
				Dropped++;
				return;
			}
			TransportDecorator::Send(to, data, delivery);
		}

		TransportCapabilities Capabilities() const override
		{
			TransportCapabilities caps = m_Inner->Capabilities();
			caps.MaxReliableBytes = m_Advertised;
			return caps;
		}

		int Dropped = 0;

	private:
		size_t m_Advertised;
		size_t m_DropAbove;
	};

	struct Node
	{
		Node(SessionParams params, const ReplicationParams& rp) : S(std::move(params)), Rep(S, rp)
		{
			S.SetRouter(&Router);
			Rep.Register(Router);
		}

		void Update()
		{
			if (Frozen)
			{
				return;
			}
			S.Update();
			S.TakeEvents();
			for (Session::Message& m : S.TakeMessages())
			{
				Router.Dispatch(m.Slot, m.Data, S.IsHost());
			}
			Rep.Update();
			Drain();
		}

		void Drain()
		{
			for (Replicator::Event& e : Rep.TakeEvents())
			{
				Events.push_back(std::move(e));
			}
			for (TrackEntry& t : Rep.TakeTracks())
			{
				Tracks.push_back(std::move(t));
			}
		}

		int Count(EK kind, NetId id = NO_NET_ID) const
		{
			return static_cast<int>(std::count_if(Events.begin(), Events.end(), [&](const Replicator::Event& e) { return e.Type == kind && (id == NO_NET_ID || e.Id == id); }));
		}

		const Replicator::Event* Find(EK kind, NetId id) const
		{
			for (const Replicator::Event& e : Events)
			{
				if (e.Type == kind && e.Id == id)
				{
					return &e;
				}
			}
			return nullptr;
		}

		std::vector<NetId> Ids(EK kind) const
		{
			std::vector<NetId> ids;
			for (const Replicator::Event& e : Events)
			{
				if (e.Type == kind)
				{
					ids.push_back(e.Id);
				}
			}
			return ids;
		}

		void Clear()
		{
			Events.clear();
			Tracks.clear();
		}

		MessageRouter Router;
		Session S;
		Replicator Rep;
		Conditioner* Cond = nullptr;
		Tap* TapPtr = nullptr;
		bool Frozen = false;
		std::vector<Replicator::Event> Events;
		std::vector<TrackEntry> Tracks;
	};

	struct Rig
	{
		explicit Rig(bool epochs = false, ReplicationParams rp = {}, double lag = 0.0, double jitter = 0.0, float loss = 0.0f, size_t reliableAdvertised = 0, size_t reliableDropAbove = 0)
			: Epochs(epochs), Rp(std::move(rp)), Lag(lag), Jitter(jitter), Loss(loss), ReliableAdvertised(reliableAdvertised), ReliableDropAbove(reliableDropAbove)
		{
			Host = std::make_unique<Node>(Params(), Rp);
			std::unique_ptr<LoopbackTransport> listen = LoopbackTransport::Listen();
			Link = listen.get();
			std::unique_ptr<Conditioner> cond = Wrap(std::move(listen));
			Host->Cond = cond.get();
			Host->S.StartHost(std::move(cond), "Host");
		}

		SessionParams Params()
		{
			SessionParams params;
			params.MaxSlots = 4;
			params.Protocol = PROTOCOL;
			params.ContentHash = WithReplication(CONTENT, Rp);
			params.Epochs = Epochs;
			params.Clock = [this] { return Time.Now; };
			return params;
		}

		std::unique_ptr<Conditioner> Wrap(std::unique_ptr<Transport> inner)
		{
			ConditionerParams cp;
			cp.LagSeconds = Lag;
			cp.JitterSeconds = Jitter;
			cp.Loss = Loss;
			cp.Seed = 100 + m_Seed++;
			cp.Clock = [this] { return Time.Now; };
			if (ReliableAdvertised > 0)
			{
				return std::make_unique<Conditioner>(std::make_unique<Capped>(std::move(inner), ReliableAdvertised, ReliableDropAbove), cp);
			}
			return std::make_unique<Conditioner>(std::move(inner), cp);
		}

		Node& Join(const std::string& name, bool tap = false)
		{
			Clients.push_back(std::make_unique<Node>(Params(), Rp));
			Node& node = *Clients.back();
			std::unique_ptr<Conditioner> cond = Wrap(LoopbackTransport::Connect(*Link));
			node.Cond = cond.get();
			if (tap)
			{
				auto t = std::make_unique<Tap>(std::move(cond));
				node.TapPtr = t.get();
				node.S.StartClient(std::move(t), name);
			}
			else
			{
				node.S.StartClient(std::move(cond), name);
			}
			return node;
		}

		void Step(int ms = 10)
		{
			Time.Now += std::chrono::milliseconds(ms);
			Host->Update();
			for (std::unique_ptr<Node>& client : Clients)
			{
				client->Update();
			}
		}

		void StepSessions()
		{
			Time.Now += std::chrono::milliseconds(10);
			Host->S.Update();
			Host->S.TakeEvents();
			Host->S.TakeMessages();
			for (std::unique_ptr<Node>& client : Clients)
			{
				client->S.Update();
				client->S.TakeEvents();
				client->S.TakeMessages();
			}
		}

		void Run(int ms)
		{
			for (int t = 0; t < ms; t += 10)
			{
				Step();
			}
		}

		Node& Client(size_t i) { return *Clients[i]; }

		FakeClock Time;
		bool Epochs;
		ReplicationParams Rp;
		double Lag;
		double Jitter;
		float Loss;
		size_t ReliableAdvertised;
		size_t ReliableDropAbove;
		std::unique_ptr<Node> Host;
		LoopbackTransport* Link = nullptr;
		std::vector<std::unique_ptr<Node>> Clients;

	private:
		uint32_t m_Seed = 0;
	};

	using TestEntry = std::tuple<NetId, uint8_t, Bytes>;

	struct TestGroup
	{
		uint32_t Ms = 0;
		std::vector<TestEntry> Entries;
	};

	Bytes TrackPacket(const std::vector<TestGroup>& groups, size_t trailing = 0)
	{
		ByteWriter w;
		w.U8(TRACK_ID);
		w.U8(static_cast<uint8_t>(groups.size()));
		for (const TestGroup& group : groups)
		{
			w.U32(group.Ms);
			w.U8(static_cast<uint8_t>(group.Entries.size()));
			for (const auto& [id, gen, data] : group.Entries)
			{
				w.U16(id);
				w.U8(gen);
				w.U8(static_cast<uint8_t>(data.size()));
				for (const uint8_t b : data)
				{
					w.U8(b);
				}
			}
		}
		for (size_t i = 0; i < trailing; i++)
		{
			w.U8(0);
		}
		return w.Data();
	}

	Bytes Batch(uint32_t ms, const std::vector<TestEntry>& entries, size_t trailing = 0)
	{
		return TrackPacket({ { ms, entries } }, trailing);
	}

	Bytes SeqData(uint32_t value)
	{
		ByteWriter w;
		w.U32(value);
		return w.Data();
	}

	uint32_t SeqOf(const TrackEntry& entry)
	{
		ByteReader r(entry.Data);
		return r.U32();
	}

	void JoinAll(Rig& rig, int clients, int settleMs = 300)
	{
		for (int i = 0; i < clients; i++)
		{
			rig.Join(std::string(1, static_cast<char>('A' + i)));
		}
		rig.Run(settleMs);
	}

}

TEST(ReplicationSpawnAndDespawnReachClientsInOrder)
{
	Rig rig;
	JoinAll(rig, 2);
	const Bytes initial{ 1, 2, 3 };
	const NetId a = rig.Host->Rep.Spawn(7, HOST_SLOT, initial);
	const NetId b = rig.Host->Rep.Spawn(8, 1);
	const NetId c = rig.Host->Rep.Spawn(9);
	CHECK(a != NO_NET_ID && b != NO_NET_ID && c != NO_NET_ID && a != b && b != c && a != c);
	rig.Run(100);
	for (size_t i = 0; i < 2; i++)
	{
		Node& client = rig.Client(i);
		CHECK((client.Ids(EK::Spawned) == std::vector<NetId>{ a, b, c }));
		CHECK(client.Find(EK::Spawned, a)->ObjectKind == 7 && client.Find(EK::Spawned, a)->Owner == HOST_SLOT && client.Find(EK::Spawned, a)->Initial == initial);
		CHECK(client.Find(EK::Spawned, b)->ObjectKind == 8 && client.Find(EK::Spawned, b)->Owner == 1);
		CHECK(client.Rep.OwnerOf(b) == 1);
	}
	CHECK((rig.Host->Ids(EK::Spawned) == std::vector<NetId>{ a, b, c }));
	rig.Host->Rep.Despawn(b);
	rig.Run(100);
	CHECK(rig.Host->Count(EK::Despawned, b) == 1);
	for (size_t i = 0; i < 2; i++)
	{
		CHECK(rig.Client(i).Count(EK::Despawned, b) == 1);
		CHECK(rig.Client(i).Find(EK::Despawned, b)->ObjectKind == 8);
		CHECK(rig.Client(i).Rep.OwnerOf(b) == -1);
		CHECK(rig.Client(i).Rep.OwnerOf(a) == HOST_SLOT);
	}
}

TEST(ReplicationSpawnOnAClientFails)
{
	LogCapture log;
	Rig rig;
	JoinAll(rig, 1);
	CHECK(rig.Client(0).Rep.Spawn(1) == NO_NET_ID);
	CHECK(log.Errors() == 1);
	rig.Client(0).Rep.Despawn(5);
	CHECK(log.Errors() == 2);
	CHECK(rig.Host->Rep.Spawn(1, 3) == NO_NET_ID);
}

TEST(ReplicationIdIsReusedOnlyAfterReuseDelay)
{
	ReplicationParams rp;
	rp.ReuseDelay = 1.0;
	Rig rig(false, rp);
	JoinAll(rig, 1);
	const NetId a = rig.Host->Rep.Spawn(1);
	rig.Host->Rep.Despawn(a);
	CHECK(rig.Host->Rep.Spawn(1) != a);
	rig.Run(500);
	CHECK(rig.Host->Rep.Spawn(1) != a);
	rig.Run(600);
	CHECK(rig.Host->Rep.Spawn(1) == a);
}

TEST(ReplicationOwnershipGrantReachesEveryone)
{
	Rig rig;
	JoinAll(rig, 2);
	const NetId id = rig.Host->Rep.Spawn(1);
	rig.Run(100);
	rig.Client(0).Rep.RequestOwnership(id);
	rig.Client(0).Rep.RequestOwnership(id);
	rig.Run(100);
	CHECK(rig.Host->Rep.OwnerOf(id) == 1);
	CHECK(rig.Client(0).Rep.OwnerOf(id) == 1);
	CHECK(rig.Client(1).Rep.OwnerOf(id) == 1);
	CHECK(rig.Host->Count(EK::OwnerChanged, id) == 1);
	CHECK(rig.Client(0).Count(EK::OwnerChanged, id) == 1);
	CHECK(rig.Client(1).Count(EK::OwnerChanged, id) == 1);
	CHECK(rig.Host->Find(EK::OwnerChanged, id)->Owner == 1);
	CHECK(rig.Client(0).Rep.Owns(id) && !rig.Client(0).Rep.ShouldApply(id));
	CHECK(!rig.Host->Rep.Owns(id) && rig.Host->Rep.ShouldApply(id));
	CHECK(!rig.Client(1).Rep.Owns(id) && rig.Client(1).Rep.ShouldApply(id));
	CHECK(rig.Host->Router.Stats(0xE3).Sent == 1);
}

TEST(ReplicationTwoClientsInOneFrameEndWithOneOwnerAndOneDenial)
{
	Rig rig;
	JoinAll(rig, 2);
	const NetId id = rig.Host->Rep.Spawn(1);
	rig.Run(100);
	rig.Client(0).Rep.RequestOwnership(id);
	rig.Client(1).Rep.RequestOwnership(id);
	rig.Run(100);
	const int winner = rig.Host->Rep.OwnerOf(id);
	CHECK(winner == 1 || winner == 2);
	CHECK(rig.Client(0).Rep.OwnerOf(id) == winner);
	CHECK(rig.Client(1).Rep.OwnerOf(id) == winner);
	Node& loser = rig.Client(winner == 1 ? 1 : 0);
	Node& won = rig.Client(winner == 1 ? 0 : 1);
	CHECK(loser.Count(EK::OwnershipDenied, id) == 1);
	CHECK(loser.Find(EK::OwnershipDenied, id)->Owner == winner);
	CHECK(won.Count(EK::OwnershipDenied) == 0);
	CHECK(rig.Host->Count(EK::OwnershipDenied) == 0);
	CHECK(rig.Host->Count(EK::OwnerChanged, id) == 1);
}

TEST(ReplicationMinHoldStopsOwnershipPingPong)
{
	Rig rig;
	JoinAll(rig, 2);
	const NetId id = rig.Host->Rep.Spawn(1);
	rig.Run(100);
	rig.Client(0).Rep.RequestOwnership(id);
	rig.Run(50);
	rig.Client(1).Rep.RequestOwnership(id);
	rig.Run(50);
	CHECK(rig.Host->Rep.OwnerOf(id) == 1);
	CHECK(rig.Client(1).Count(EK::OwnershipDenied, id) == 1);
	rig.Run(300);
	rig.Client(1).Rep.RequestOwnership(id);
	rig.Run(50);
	CHECK(rig.Host->Rep.OwnerOf(id) == 2);
	CHECK(rig.Client(0).Rep.OwnerOf(id) == 2);
	CHECK(rig.Client(0).Count(EK::OwnerChanged, id) == 2);
	CHECK(rig.Client(1).Rep.Owns(id));
}

TEST(ReplicationAllowTransferVetoDenies)
{
	int calls = 0;
	int lastSlot = -1;
	int lastOwner = -1;
	ReplicationParams rp;
	rp.AllowTransfer = [&](int slot, NetId, int current)
	{
		calls++;
		lastSlot = slot;
		lastOwner = current;
		return false;
	};
	Rig rig(false, rp);
	JoinAll(rig, 2);
	const NetId id = rig.Host->Rep.Spawn(1, 1);
	rig.Run(100);
	CHECK(rig.Host->Rep.OwnerOf(id) == 1);
	CHECK(calls == 0);
	rig.Run(1000);
	rig.Client(1).Rep.RequestOwnership(id);
	rig.Run(50);
	CHECK(calls == 1 && lastSlot == 2 && lastOwner == 1);
	CHECK(rig.Host->Rep.OwnerOf(id) == 1);
	CHECK(rig.Client(1).Count(EK::OwnershipDenied, id) == 1);
	CHECK(rig.Client(1).Rep.OwnerOf(id) == 1);
}

TEST(ReplicationAllowTransferVetoKeepsHostOwnedObjectsWithTheHost)
{
	int calls = 0;
	int lastSlot = -1;
	int lastOwner = -1;
	ReplicationParams rp;
	rp.AllowTransfer = [&](int slot, NetId, int current)
	{
		calls++;
		lastSlot = slot;
		lastOwner = current;
		return false;
	};
	Rig rig(false, rp);
	JoinAll(rig, 1);
	const NetId id = rig.Host->Rep.Spawn(1);
	rig.Run(100);
	rig.Client(0).Rep.RequestOwnership(id);
	rig.Run(50);
	CHECK(calls == 1 && lastSlot == 1 && lastOwner == HOST_SLOT);
	CHECK(rig.Host->Rep.OwnerOf(id) == HOST_SLOT && rig.Host->Rep.Owns(id));
	CHECK(rig.Client(0).Rep.OwnerOf(id) == HOST_SLOT);
	CHECK(rig.Client(0).Count(EK::OwnershipDenied, id) == 1);
}

TEST(ReplicationAllowTransferCanOverrideMinHold)
{
	ReplicationParams rp;
	rp.AllowTransfer = [](int, NetId, int) { return true; };
	Rig rig(false, rp);
	JoinAll(rig, 2);
	const NetId id = rig.Host->Rep.Spawn(1);
	rig.Run(100);
	rig.Client(0).Rep.RequestOwnership(id);
	rig.Run(30);
	rig.Client(1).Rep.RequestOwnership(id);
	rig.Run(50);
	CHECK(rig.Host->Rep.OwnerOf(id) == 2);
}

TEST(ReplicationHostRequestsUseTheSameRules)
{
	Rig rig;
	JoinAll(rig, 2);
	const NetId id = rig.Host->Rep.Spawn(1, 1);
	rig.Run(100);
	rig.Host->Rep.RequestOwnership(id);
	rig.Host->Drain();
	CHECK(rig.Host->Count(EK::OwnershipDenied, id) == 1);
	CHECK(rig.Host->Find(EK::OwnershipDenied, id)->Owner == 1);
	CHECK(rig.Host->Rep.OwnerOf(id) == 1);
	rig.Run(300);
	rig.Host->Rep.RequestOwnership(id);
	rig.Host->Drain();
	CHECK(rig.Host->Rep.OwnerOf(id) == HOST_SLOT && rig.Host->Rep.Owns(id));
	CHECK(rig.Host->Count(EK::OwnerChanged, id) == 1);
	rig.Run(50);
	CHECK(rig.Client(0).Rep.OwnerOf(id) == HOST_SLOT && !rig.Client(0).Rep.Owns(id));
	CHECK(rig.Client(1).Count(EK::OwnerChanged, id) == 1);
}

TEST(ReplicationReleaseReturnsTheObjectToTheHost)
{
	Rig rig;
	JoinAll(rig, 2);
	const NetId id = rig.Host->Rep.Spawn(1, 1);
	rig.Run(100);
	rig.Client(0).Rep.ReleaseOwnership(id);
	CHECK(!rig.Client(0).Rep.Owns(id));
	rig.Run(50);
	CHECK(rig.Host->Rep.OwnerOf(id) == HOST_SLOT);
	CHECK(rig.Client(0).Rep.OwnerOf(id) == HOST_SLOT);
	CHECK(rig.Client(1).Rep.OwnerOf(id) == HOST_SLOT);
	CHECK(rig.Client(1).Find(EK::OwnerChanged, id)->Owner == HOST_SLOT);
}

TEST(ReplicationSendsOnlyOwnedAndAppliesOnlyOthers)
{
	LogCapture log;
	Rig rig;
	JoinAll(rig, 2);
	const NetId mine = rig.Host->Rep.Spawn(1, 1);
	const NetId hosts = rig.Host->Rep.Spawn(2);
	rig.Run(100);
	const Bytes data{ 1, 2, 3 };
	Entries entries{ { mine, data }, { hosts, data } };
	rig.Client(0).Rep.SendTracks(rig.Client(0).S.Now(), entries);
	CHECK(rig.Client(0).Rep.SkippedEntries() == 1);
	rig.Run(50);
	CHECK(rig.Host->Tracks.size() == 1 && rig.Host->Tracks[0].Id == mine && rig.Host->Tracks[0].Owner == 1 && rig.Host->Tracks[0].Data == data);
	CHECK(rig.Client(1).Tracks.size() == 1 && rig.Client(1).Tracks[0].Id == mine && rig.Client(1).Tracks[0].Owner == 1);
	CHECK(rig.Client(0).Tracks.empty());
	CHECK(rig.Host->Rep.DroppedNotOwner() == 0);
	rig.Host->Clear();
	rig.Client(1).Clear();
	Entries fromHost{ { hosts, data }, { mine, data } };
	rig.Host->Rep.SendTracks(rig.Host->S.Now(), fromHost);
	rig.Run(50);
	CHECK(rig.Client(0).Tracks.size() == 1 && rig.Client(0).Tracks[0].Id == hosts && rig.Client(0).Tracks[0].Owner == HOST_SLOT);
	CHECK(rig.Client(1).Tracks.size() == 1 && rig.Client(1).Tracks[0].Id == hosts);
	CHECK(rig.Host->Rep.SkippedEntries() == 1);
	CHECK(log.Errors() == 2);
}

TEST(ReplicationHostDropsAndCountsEntriesItShouldNotApply)
{
	Rig rig;
	JoinAll(rig, 2);
	const NetId hosts = rig.Host->Rep.Spawn(2);
	rig.Run(100);
	const Bytes one(1, 9);
	const Bytes notOwner = Batch(100, { { hosts, 0, one } });
	rig.Client(0).S.Broadcast(notOwner, Delivery::Unreliable);
	rig.Run(30);
	CHECK(rig.Host->Rep.DroppedNotOwner() == 1);
	rig.Client(0).S.Broadcast(Batch(120, { { hosts, 5, one } }), Delivery::Unreliable);
	rig.Client(0).S.Broadcast(Batch(130, { { 999, 0, one } }), Delivery::Unreliable);
	rig.Run(30);
	CHECK(rig.Host->Rep.DroppedStaleOwner() == 1);
	CHECK(rig.Host->Rep.DroppedUnknown() == 1);
	CHECK(rig.Host->Tracks.empty() && rig.Client(1).Tracks.empty());
}

TEST(ReplicationMalformedTrackBatchesAreCountedByTheRouter)
{
	Rig rig;
	JoinAll(rig, 1);
	const NetId id = rig.Host->Rep.Spawn(1, 1);
	rig.Run(100);
	rig.Client(0).S.Broadcast(Batch(100, { { id, 0, Bytes(1, 1) } }, 1), Delivery::Unreliable);
	Bytes truncated = Batch(100, { { id, 0, Bytes{ 1, 2, 3 } } });
	truncated.pop_back();
	rig.Client(0).S.Broadcast(truncated, Delivery::Unreliable);
	rig.Run(30);
	CHECK(rig.Host->Router.Stats(TRACK_ID).DroppedMalformed == 2);
	CHECK(rig.Host->Tracks.empty());
}

TEST(ReplicationOldOwnersLateTracksAreDroppedAsStaleAfterATransferUnderJitter)
{
	Rig rig(false, {}, 0.1, 0.03, 0.1f);
	JoinAll(rig, 2, 1500);
	const NetId id = rig.Host->Rep.Spawn(1, 1);
	rig.Run(600);
	size_t afterChange = 0;
	bool changed = false;
	uint32_t seq = 0;
	for (int i = 0; i < 150; i++)
	{
		if (i == 50)
		{
			rig.Client(1).Rep.RequestOwnership(id);
		}
		if (rig.Client(0).Rep.Owns(id))
		{
			const Bytes data = SeqData(seq++);
			Entries entries{ { id, data } };
			rig.Client(0).Rep.SendTracks(rig.Client(0).S.Now(), entries);
		}
		rig.Step();
		if (!changed && rig.Host->Count(EK::OwnerChanged, id) > 0)
		{
			changed = true;
			afterChange = rig.Host->Tracks.size();
		}
	}
	CHECK(changed);
	CHECK(rig.Host->Rep.OwnerOf(id) == 2 && rig.Client(0).Rep.OwnerOf(id) == 2 && rig.Client(1).Rep.Owns(id));
	CHECK(rig.Host->Rep.DroppedStaleOwner() > 0);
	for (size_t i = afterChange; i < rig.Host->Tracks.size(); i++)
	{
		CHECK(rig.Host->Tracks[i].Owner != 1);
	}
	CHECK(rig.Host->Tracks.size() > 5);
}

TEST(ReplicationRelayKeepsMonotonicHostTimeWithinFiveMsOfTheSendersSpacingUnderJitter)
{
	Rig rig(false, {}, 0.1, 0.03, 0.1f);
	JoinAll(rig, 2, 1500);
	const NetId id = rig.Host->Rep.Spawn(1, 1);
	rig.Run(600);
	rig.Host->Clear();
	rig.Client(1).Clear();
	for (int i = 0; i < 200; i++)
	{
		if (i % 2 == 0)
		{
			const Bytes data = SeqData(static_cast<uint32_t>(i / 2));
			Entries entries{ { id, data } };
			rig.Client(0).Rep.SendTracks(static_cast<double>(i / 2) * 0.02, entries);
		}
		rig.Step();
	}
	rig.Run(500);

	CHECK(rig.Host->Tracks.size() > 60);
	double last = -1.0;
	bool havePrev = false;
	int64_t prevSeq = 0;
	double prevTime = 0.0;
	for (const TrackEntry& t : rig.Host->Tracks)
	{
		CHECK(t.Time >= last);
		last = t.Time;
		const int64_t seq = SeqOf(t);
		if (havePrev && seq <= prevSeq)
		{
			continue;
		}
		if (havePrev)
		{
			CHECK(std::abs((t.Time - prevTime) * 1000.0 - static_cast<double>(seq - prevSeq) * 20.0) <= 5.0);
		}
		havePrev = true;
		prevSeq = seq;
		prevTime = t.Time;
	}

	CHECK(rig.Client(1).Tracks.size() > 40);
	havePrev = false;
	for (const TrackEntry& t : rig.Client(1).Tracks)
	{
		const int64_t seq = SeqOf(t);
		if (havePrev && seq <= prevSeq)
		{
			continue;
		}
		if (havePrev)
		{
			CHECK(std::abs((t.Time - prevTime) * 1000.0 - static_cast<double>(seq - prevSeq) * 20.0) <= 5.0);
		}
		havePrev = true;
		prevSeq = seq;
		prevTime = t.Time;
	}
	std::map<uint32_t, double> bySeq;
	for (const TrackEntry& t : rig.Client(1).Tracks)
	{
		CHECK(t.Owner == 1);
		bySeq[SeqOf(t)] = t.Time;
	}
	double prevStamp = -1.0;
	for (const auto& [seq, stamp] : bySeq)
	{
		CHECK(stamp >= prevStamp);
		prevStamp = stamp;
	}
}

namespace
{

	enum class Leave
	{
		Bye,
		Kicked,
		TimedOut
	};

	void RunReclaim(Leave how)
	{
		Rig rig;
		JoinAll(rig, 2);
		const NetId a1 = rig.Host->Rep.Spawn(1, 1);
		const NetId a2 = rig.Host->Rep.Spawn(1, 1);
		const NetId b1 = rig.Host->Rep.Spawn(1, 2);
		const NetId h1 = rig.Host->Rep.Spawn(1);
		rig.Run(100);
		rig.Host->Clear();
		rig.Client(1).Clear();
		switch (how)
		{
			case Leave::Bye:
				rig.Client(0).S.Stop();
				rig.Run(100);
				break;
			case Leave::Kicked:
				rig.Host->S.Kick(1);
				rig.Run(100);
				break;
			case Leave::TimedOut:
				rig.Client(0).Frozen = true;
				rig.Run(6500);
				break;
		}
		CHECK(!rig.Host->S.SlotTaken(1));
		CHECK(rig.Host->Rep.OwnerOf(a1) == HOST_SLOT && rig.Host->Rep.OwnerOf(a2) == HOST_SLOT);
		CHECK(rig.Host->Rep.OwnerOf(b1) == 2 && rig.Host->Rep.OwnerOf(h1) == HOST_SLOT);
		CHECK(rig.Host->Count(EK::OwnerChanged) == 2 && rig.Host->Count(EK::Reclaimed) == 2);
		CHECK(rig.Host->Count(EK::Reclaimed, a1) == 1 && rig.Host->Count(EK::Reclaimed, a2) == 1);
		CHECK(rig.Host->Find(EK::Reclaimed, a1)->Owner == HOST_SLOT && rig.Host->Rep.Owns(a1));
		CHECK(rig.Client(1).Rep.OwnerOf(a1) == HOST_SLOT && rig.Client(1).Rep.OwnerOf(a2) == HOST_SLOT && rig.Client(1).Rep.OwnerOf(b1) == 2);
		CHECK(rig.Client(1).Count(EK::OwnerChanged) == 2);
		CHECK(rig.Client(1).Find(EK::OwnerChanged, a1)->Owner == HOST_SLOT);
		CHECK(rig.Client(1).Count(EK::Reclaimed) == 0);
	}

}

TEST(ReplicationReclaimsAnObjectsWhenASlotSaysBye)
{
	RunReclaim(Leave::Bye);
}

TEST(ReplicationReclaimsAnObjectsWhenASlotIsKicked)
{
	RunReclaim(Leave::Kicked);
}

TEST(ReplicationReclaimsAnObjectsWhenASlotTimesOut)
{
	RunReclaim(Leave::TimedOut);
}

TEST(ReplicationReclaimsEvenWhenTheSeatIsTakenAgainBeforeTheReplicatorLooks)
{
	Rig rig;
	JoinAll(rig, 1);
	const NetId id = rig.Host->Rep.Spawn(1, 1);
	rig.Run(100);
	CHECK(rig.Host->Rep.OwnerOf(id) == 1);
	const uint32_t before = rig.Host->S.SeatSerial(1);
	rig.Client(0).S.Stop();
	rig.StepSessions();
	CHECK(!rig.Host->S.SlotTaken(1));
	Node& joiner = rig.Join("C");
	for (int i = 0; i < 20; i++)
	{
		rig.StepSessions();
	}
	CHECK(rig.Host->S.SlotTaken(1) && joiner.S.LocalSlot() == 1);
	CHECK(rig.Host->S.SeatSerial(1) > before);
	rig.Host->Rep.Update();
	rig.Host->Drain();
	CHECK(rig.Host->Rep.OwnerOf(id) == HOST_SLOT);
	CHECK(rig.Host->Count(EK::Reclaimed, id) == 1);
	rig.Run(200);
	CHECK(joiner.Count(EK::OwnerChanged) == 0);
	CHECK(joiner.Rep.OwnerOf(id) == HOST_SLOT);
}

TEST(ReplicationBeginEpochClearsIdsAndOwnershipOnHostAndClients)
{
	Rig rig(true);
	JoinAll(rig, 2);
	const NetId a = rig.Host->Rep.Spawn(1);
	const NetId b = rig.Host->Rep.Spawn(1, 2);
	rig.Run(100);
	rig.Client(0).Rep.RequestOwnership(a);
	rig.Run(100);
	CHECK(rig.Client(0).Rep.Owns(a) && rig.Client(1).Rep.OwnerOf(b) == 2);
	rig.Host->S.BeginEpoch();
	rig.Run(100);
	CHECK(rig.Host->Rep.OwnerOf(a) == -1 && rig.Host->Rep.OwnerOf(b) == -1);
	CHECK(rig.Client(0).Rep.OwnerOf(a) == -1 && rig.Client(1).Rep.OwnerOf(b) == -1);
	CHECK(!rig.Client(0).Rep.Owns(a));
	const NetId c = rig.Host->Rep.Spawn(3);
	CHECK(c == 1);
	rig.Run(100);
	CHECK(rig.Client(0).Rep.OwnerOf(c) == HOST_SLOT && rig.Client(1).Rep.OwnerOf(c) == HOST_SLOT);
}

TEST(ReplicationSingleplayerHostOwnsEverythingAndSendsNothing)
{
	FakeClock time;
	SessionParams params;
	params.MaxSlots = 1;
	params.Clock = [&time] { return time.Now; };
	MessageRouter router;
	Session session(params);
	session.SetRouter(&router);
	Replicator rep(session);
	CHECK(rep.Register(router));
	std::unique_ptr<LoopbackTransport> listen = LoopbackTransport::Listen();
	LoopbackTransport* transport = listen.get();
	session.StartHost(std::move(listen), "Solo");

	const NetId id = rep.Spawn(4, HOST_SLOT, Bytes(1, 1));
	CHECK(id != NO_NET_ID && rep.Owns(id) && !rep.ShouldApply(id));
	rep.RequestOwnership(id);
	rep.ReleaseOwnership(id);
	const Bytes data{ 1, 2, 3 };
	Entries entries{ { id, data } };
	for (int i = 0; i < 10; i++)
	{
		time.Now += std::chrono::milliseconds(20);
		rep.SendTracks(session.Now(), entries);
		session.Update();
		rep.Update();
	}
	rep.Despawn(id);
	CHECK(rep.OwnerOf(id) == -1);
	CHECK(transport->BytesOut == 0);
	CHECK(rep.TakeEvents().size() == 2);
	CHECK(rep.TakeTracks().empty());
}

TEST(ReplicationTrackBatchesFillAPacketExactlyAndSplitOneByteOver)
{
	for (const bool epochs : { false, true })
	{
		for (const size_t extra : { size_t(0), size_t(1) })
		{
			LogCapture log;
			Rig rig(epochs);
			rig.Join("A", true);
			rig.Run(300);
			std::vector<NetId> ids;
			for (int i = 0; i < 5; i++)
			{
				ids.push_back(rig.Host->Rep.Spawn(1, 1));
			}
			rig.Run(100);
			Node& client = rig.Client(0);
			const size_t limit = client.S.MaxUnreliablePayload();
			const size_t stamp = epochs ? EPOCH_STAMP_BYTES : 0;
			CHECK(limit == MAX_UNRELIABLE_BYTES - stamp);
			const size_t lastLength = limit - 7 - 4 * 254 - 4 + extra;
			const Bytes big(250, 7);
			const Bytes last(lastLength, 8);
			Entries entries;
			for (size_t i = 0; i < 4; i++)
			{
				entries.emplace_back(ids[i], big);
			}
			entries.emplace_back(ids[4], last);
			client.TapPtr->Sizes.clear();
			client.Rep.SendTracks(client.S.Now(), entries);
			rig.Run(100);
			std::vector<size_t> packets;
			for (const size_t size : client.TapPtr->Sizes)
			{
				if (size >= 12)
				{
					packets.push_back(size);
				}
			}
			for (const size_t size : packets)
			{
				CHECK(size - stamp <= limit);
			}
			if (extra == 0)
			{
				CHECK(packets.size() == 1 && packets[0] - stamp == limit);
			}
			else
			{
				CHECK(packets.size() == 2);
			}
			CHECK(rig.Host->Tracks.size() == 5);
			CHECK(log.Errors() == 0);

			const Bytes tooBig(256, 7);
			Entries oversize{ { ids[0], tooBig } };
			client.Rep.SendTracks(client.S.Now(), oversize);
			CHECK(client.Rep.SkippedEntries() == 1 && log.Errors() == 1);
		}
	}
}

TEST(ReplicationHostRelaysEachSourceInOnePacketPerRecipientWithoutEchoingBack)
{
	Rig rig;
	JoinAll(rig, 3);
	const NetId a = rig.Host->Rep.Spawn(1, 1);
	const NetId b = rig.Host->Rep.Spawn(1, 2);
	rig.Run(100);
	const Bytes da(1, 1);
	const Bytes db(1, 2);
	Entries ea{ { a, da } };
	Entries eb{ { b, db } };
	rig.Client(0).Rep.SendTracks(rig.Client(0).S.Now(), ea);
	rig.Client(1).Rep.SendTracks(rig.Client(1).S.Now(), eb);
	rig.Run(50);
	CHECK(rig.Host->Tracks.size() == 2);
	CHECK(rig.Client(0).Tracks.size() == 1 && rig.Client(0).Tracks[0].Id == b);
	CHECK(rig.Client(1).Tracks.size() == 1 && rig.Client(1).Tracks[0].Id == a);
	CHECK(rig.Client(2).Tracks.size() == 2);
	CHECK(rig.Host->Router.Stats(TRACK_ID).Sent == 3);
}

TEST(ReplicationFourPeersExchangeOnePacketPerRecipientPerRound)
{
	Rig rig;
	JoinAll(rig, 3);
	std::vector<NetId> ids;
	ids.push_back(rig.Host->Rep.Spawn(1));
	for (int slot = 1; slot <= 3; slot++)
	{
		ids.push_back(rig.Host->Rep.Spawn(1, slot));
	}
	rig.Run(100);
	const Bytes data(1, 7);
	const auto round = [&]
	{
		rig.Host->Rep.SendTracks(rig.Host->S.Now(), Entries{ { ids[0], data } });
		for (size_t i = 0; i < 3; i++)
		{
			Node& client = rig.Client(i);
			client.Rep.SendTracks(client.S.Now(), Entries{ { ids[i + 1], data } });
		}
		rig.Step();
	};
	round();
	rig.Host->Clear();
	for (size_t i = 0; i < 3; i++)
	{
		rig.Client(i).Clear();
	}
	const uint64_t hostIn = rig.Host->Router.Stats(TRACK_ID).Received;
	const uint64_t hostOut = rig.Host->Router.Stats(TRACK_ID).Sent;
	std::vector<uint64_t> clientIn;
	std::vector<uint64_t> clientBytes;
	for (size_t i = 0; i < 3; i++)
	{
		clientIn.push_back(rig.Client(i).Router.Stats(TRACK_ID).Received);
		clientBytes.push_back(rig.Client(i).Router.Stats(TRACK_ID).BytesIn);
	}
	constexpr uint64_t rounds = 5;
	constexpr uint64_t packetBytes = 2 + 3 * (5 + 4 + 1);
	for (uint64_t r = 0; r < rounds; r++)
	{
		round();
	}
	CHECK(rig.Host->Router.Stats(TRACK_ID).Received - hostIn == 3 * rounds);
	CHECK(rig.Host->Router.Stats(TRACK_ID).Sent - hostOut == 3 * rounds);
	for (size_t i = 0; i < 3; i++)
	{
		const Node& client = rig.Client(i);
		CHECK(client.Router.Stats(TRACK_ID).Received - clientIn[i] == rounds);
		CHECK(client.Router.Stats(TRACK_ID).BytesIn - clientBytes[i] == rounds * packetBytes);
		CHECK(client.Router.Stats(TRACK_ID).DroppedMalformed == 0);
	}
	CHECK(rig.Host->Tracks.size() == 3 * rounds);
	CHECK(rig.Client(0).Tracks.size() == 3 * rounds);
}

TEST(ReplicationAGroupSplitAcrossTwoPacketsKeepsItsTimeOnBothHalves)
{
	LogCapture log;
	Rig rig;
	rig.Join("A", true);
	JoinAll(rig, 1);
	std::vector<NetId> ids;
	for (int i = 0; i < 5; i++)
	{
		ids.push_back(rig.Host->Rep.Spawn(1, 1));
	}
	rig.Run(100);
	Node& client = rig.Client(0);
	Node& watcher = rig.Client(1);
	const Bytes big(250, 7);
	Entries entries;
	for (const NetId id : ids)
	{
		entries.emplace_back(id, big);
	}
	client.TapPtr->Packets.clear();
	client.Rep.SendTracks(1.234, entries);
	rig.Run(100);

	std::vector<Bytes> packets;
	for (const Bytes& packet : client.TapPtr->Packets)
	{
		if (packet.size() >= 12)
		{
			packets.push_back(packet);
		}
	}
	CHECK(packets.size() == 2);
	if (packets.size() == 2)
	{
		for (const Bytes& packet : packets)
		{
			ByteReader r(packet);
			r.U8();
			CHECK(r.U8() == 1);
			CHECK(r.U32() == 1234);
		}
		CHECK(packets[0].size() == 2 + 5 + 4 * 254 && packets[1].size() == 2 + 5 + 254);
	}
	CHECK(rig.Host->Tracks.size() == 5 && watcher.Tracks.size() == 5);
	for (const TrackEntry& t : rig.Host->Tracks)
	{
		CHECK(t.Time == rig.Host->Tracks[0].Time);
	}
	for (const TrackEntry& t : watcher.Tracks)
	{
		CHECK(t.Time == rig.Host->Tracks[0].Time);
	}
	CHECK(log.Errors() == 0);
}

TEST(ReplicationMalformedTrackBatchBodiesApplyNothing)
{
	Rig rig;
	JoinAll(rig, 2);
	const NetId id = rig.Host->Rep.Spawn(1, 1);
	rig.Run(100);
	Node& host = *rig.Host;
	const Bytes one(1, 1);
	Bytes secondShort = TrackPacket({ { 100, { { id, 0, one } } }, { 120, { { id, 0, one } } } });
	secondShort.pop_back();
	const Bytes noGroups{ TRACK_ID, 0 };
	Bytes emptyGroup = TrackPacket({ { 100, {} } });
	Bytes missingGroup = TrackPacket({ { 100, { { id, 0, one } } } });
	missingGroup[1] = 2;
	Bytes goodThenEmpty = TrackPacket({ { 100, { { id, 0, one } } }, { 120, {} } });
	const std::vector<Bytes> bad{ noGroups, emptyGroup, Batch(100, { { id, 0, one } }, 1), secondShort, missingGroup, goodThenEmpty, Bytes(1, TRACK_ID) };
	for (const Bytes& packet : bad)
	{
		const uint64_t before = host.Router.Stats(TRACK_ID).DroppedMalformed;
		CHECK(!host.Router.Dispatch(1, packet, true));
		CHECK(host.Router.Stats(TRACK_ID).DroppedMalformed == before + 1);
	}
	host.Drain();
	CHECK(host.Tracks.empty());
	rig.Run(50);
	CHECK(host.Tracks.empty() && rig.Client(1).Tracks.empty());
	CHECK(host.Router.Stats(TRACK_ID).Sent == 0);
	CHECK(host.Rep.DroppedNotOwner() == 0 && host.Rep.DroppedStaleOwner() == 0 && host.Rep.DroppedUnknown() == 0);
	const Bytes good = Batch(100, { { id, 0, one } });
	CHECK(host.Router.Dispatch(1, good, true));
	CHECK(host.Rep.TakeTracks().size() == 1);
}

TEST(ReplicationHostRestampsEachGroupOfAPacketOnItsOwn)
{
	Rig rig;
	JoinAll(rig, 2);
	const NetId a = rig.Host->Rep.Spawn(1, 1);
	const NetId b = rig.Host->Rep.Spawn(1, 1);
	rig.Run(100);
	rig.Host->Clear();
	rig.Client(1).Clear();
	Node& client = rig.Client(0);
	const uint32_t now = static_cast<uint32_t>(client.S.Now() * 1000.0);
	const Bytes one(1, 1);
	const Bytes two(1, 2);
	const uint64_t before = rig.Client(1).Router.Stats(TRACK_ID).Received;
	client.S.Broadcast(TrackPacket({ { now, { { a, 0, one } } }, { now + 100, { { b, 0, two } } } }), Delivery::Unreliable);
	rig.Run(50);

	CHECK(rig.Host->Tracks.size() == 2);
	CHECK(rig.Client(1).Tracks.size() == 2);
	CHECK(rig.Client(1).Router.Stats(TRACK_ID).Received - before == 1);
	if (rig.Host->Tracks.size() == 2 && rig.Client(1).Tracks.size() == 2)
	{
		const double gap = (rig.Host->Tracks[1].Time - rig.Host->Tracks[0].Time) * 1000.0;
		CHECK(gap > 95.0 && gap < 105.0);
		for (size_t i = 0; i < 2; i++)
		{
			CHECK(rig.Client(1).Tracks[i].Time == rig.Host->Tracks[i].Time);
			CHECK(rig.Client(1).Tracks[i].Id == rig.Host->Tracks[i].Id);
		}
		CHECK(rig.Client(1).Tracks[0].Data == one && rig.Client(1).Tracks[1].Data == two);
	}
}

TEST(ReplicationRegisterFailsOnAnIdClashOrNoRoomForEightIds)
{
	LogCapture log;
	{
		MessageRouter router;
		Session session;
		Replicator first(session);
		Replicator second(session);
		CHECK(first.Register(router));
		for (uint8_t id = 0xE0; id <= 0xE7; id++)
		{
			CHECK(router.Registered(id));
		}
		CHECK(!router.Registered(0xE8));
		CHECK(!second.Register(router));
	}
	{
		MessageRouter router;
		CHECK(router.OnRaw(0xE3, Direction::Both, "mine", [](int, std::span<const uint8_t>) { return true; }));
		Session session;
		Replicator rep(session);
		CHECK(!rep.Register(router));
		CHECK(!router.Registered(0xE0) && !router.Registered(0xE7));
	}
	{
		ReplicationParams rp;
		rp.FirstMessageId = 0xE9;
		MessageRouter router;
		Session session;
		Replicator rep(session, rp);
		CHECK(!rep.Register(router));
		rp.FirstMessageId = 0xE8;
		MessageRouter router2;
		Replicator ok(session, rp);
		CHECK(ok.Register(router2));
		CHECK(router2.Registered(0xEF) && !router2.Registered(0xF0));
	}
	CHECK(log.Errors() == 3);
}

TEST(ReplicationMessageRouterRawHandlersAndNoteSentById)
{
	LogCapture log;
	MessageRouter router;
	int seen = 0;
	CHECK(router.OnRaw(0x10, Direction::Both, "Raw", [&](int slot, std::span<const uint8_t> body)
	{
		seen = slot;
		return body.size() == 2;
	}));
	CHECK(!router.OnRaw(0x10, Direction::Both, "Again", [](int, std::span<const uint8_t>) { return true; }));
	CHECK(!router.OnRaw(0xF0, Direction::Both, "Session", [](int, std::span<const uint8_t>) { return true; }));
	CHECK(log.Errors() == 2);
	const Bytes good{ 0x10, 1, 2 };
	const Bytes bad{ 0x10, 1 };
	CHECK(router.Dispatch(3, good, true) && seen == 3);
	CHECK(!router.Dispatch(3, bad, true));
	CHECK(router.Stats(0x10).Received == 1 && router.Stats(0x10).BytesIn == 3 && router.Stats(0x10).DroppedMalformed == 1);
	CHECK(router.NameOf(0x10) == "Raw");
	router.NoteSent(0x10, 5);
	router.NoteSent(0x10, 7);
	CHECK(router.Stats(0x10).Sent == 2 && router.Stats(0x10).BytesOut == 12);
}

TEST(ReplicationSessionNowAndSeatSerial)
{
	Rig rig;
	CHECK(rig.Host->S.Now() == 0.0);
	CHECK(rig.Host->S.SeatSerial(0) == 1);
	CHECK(rig.Host->S.SeatSerial(1) == 0);
	CHECK(rig.Host->S.SeatSerial(-1) == 0 && rig.Host->S.SeatSerial(99) == 0);
	Node& a = rig.Join("A");
	rig.Run(1000);
	CHECK(std::abs(rig.Host->S.Now() - 1.0) < 0.001);
	CHECK(std::abs(a.S.Now() - 1.0) < 0.001);
	CHECK(rig.Host->S.SeatSerial(1) == 1 && a.S.SeatSerial(1) == 1 && a.S.SeatSerial(0) == 1);
	a.S.Stop();
	rig.Run(100);
	const double stopped = a.S.Now();
	rig.Run(100);
	CHECK(a.S.Now() == stopped);
	CHECK(rig.Host->S.SeatSerial(1) == 1);
	rig.Join("B");
	rig.Run(200);
	CHECK(rig.Host->S.SeatSerial(1) == 2);
}

TEST(ReplicationWithReplicationFoldsProtocolAndFirstMessageId)
{
	ReplicationParams rp;
	const uint32_t base = WithReplication(CONTENT, rp);
	CHECK(base == WithReplication(CONTENT, rp));
	CHECK(base != CONTENT);
	CHECK(base != WithReplication(CONTENT + 1, rp));
	rp.FirstMessageId = 0xE1;
	CHECK(base != WithReplication(CONTENT, rp));
}

TEST(ReplicationSessionNowDoesNotGoBackWhenTheSessionStops)
{
	Rig rig;
	rig.Run(100);
	rig.Time.Now += std::chrono::milliseconds(500);
	const double before = rig.Host->S.Now();
	CHECK(before >= 0.59);
	rig.Host->S.Stop();
	CHECK(rig.Host->S.Now() >= before);
}

TEST(ReplicationHostIgnoresMalformedBodiesOfEveryMessage)
{
	Rig rig;
	JoinAll(rig, 1);
	const NetId id = rig.Host->Rep.Spawn(1, 1);
	rig.Run(100);
	Node& client = rig.Client(0);
	Node& host = *rig.Host;
	const uint8_t lo = static_cast<uint8_t>(id & 0xFF);
	const uint8_t hi = static_cast<uint8_t>(id >> 8);

	const auto wire = [](uint8_t n, Bytes body)
	{
		body.insert(body.begin(), static_cast<uint8_t>(0xE0 + n));
		return body;
	};
	const std::vector<Bytes> toClient{
		wire(0, { 1, 0, 2 }), wire(0, { 0, 0, 5, 0, 1, 0 }), wire(0, { lo, hi, 5, 0, 9, 0 }),
		wire(1, { lo }), wire(1, { lo, hi, 0 }), wire(1, { 0, 0 }),
		wire(3, { lo, hi, 1 }), wire(3, { lo, hi, 1, 0, 0 }), wire(3, { lo, hi, 9, 0 }), wire(3, { 0, 0, 1, 0 }),
		wire(4, { lo, hi, 1 }), wire(4, { lo, hi, 1, 0, 0 }), wire(4, { lo, hi, 9, 0 }), wire(4, { 0, 0, 1, 0 })
	};
	const std::vector<Bytes> toHost{
		wire(2, { lo }), wire(2, { lo, hi, 0, 0 }), wire(2, { 0, 0, 0 }),
		wire(5, { lo }), wire(5, { lo, hi, 0, 0 }), wire(5, { 0, 0, 0 })
	};
	client.Drain();
	host.Drain();
	const size_t clientEvents = client.Events.size();
	const size_t hostEvents = host.Events.size();
	for (const Bytes& packet : toClient)
	{
		const uint64_t before = client.Router.Stats(packet[0]).DroppedMalformed;
		CHECK(!client.Router.Dispatch(HOST_SLOT, packet, false));
		CHECK(client.Router.Stats(packet[0]).DroppedMalformed == before + 1);
	}
	for (const Bytes& packet : toHost)
	{
		const uint64_t before = host.Router.Stats(packet[0]).DroppedMalformed;
		CHECK(!host.Router.Dispatch(1, packet, true));
		CHECK(host.Router.Stats(packet[0]).DroppedMalformed == before + 1);
	}
	client.Drain();
	host.Drain();
	CHECK(client.Events.size() == clientEvents && host.Events.size() == hostEvents);
	rig.Run(100);
	CHECK(client.Rep.OwnerOf(id) == 1 && host.Rep.OwnerOf(id) == 1 && client.Rep.Owns(id));
}

TEST(ReplicationHostDropsReorderedBatchesAndWildTimestamps)
{
	Rig rig;
	JoinAll(rig, 1);
	const NetId id = rig.Host->Rep.Spawn(1, 1);
	rig.Run(100);
	Node& client = rig.Client(0);
	const uint32_t now = static_cast<uint32_t>(client.S.Now() * 1000.0);
	const Bytes one(1, 1);
	const auto send = [&](uint32_t ms)
	{
		client.S.Broadcast(Batch(ms, { { id, 0, one } }), Delivery::Unreliable);
		rig.Run(20);
	};
	send(now + 50);
	send(now + 10);
	CHECK(rig.Host->Rep.DroppedReordered() == 1 && rig.Host->Tracks.size() == 1);
	send(now + 20000);
	CHECK(rig.Host->Rep.DroppedTimestamps() == 1 && rig.Host->Tracks.size() == 1);
	send(now + 70);
	CHECK(rig.Host->Tracks.size() == 2);
	CHECK(rig.Host->Tracks[1].Time >= rig.Host->Tracks[0].Time);
	CHECK(rig.Host->Tracks[1].Time * 1000.0 < static_cast<double>(now) + 2000.0);
}

TEST(ReplicationOnePacketOfFarOffGroupsCountsOnceTowardTheClockReset)
{
	Rig rig;
	JoinAll(rig, 1);
	const NetId id = rig.Host->Rep.Spawn(1, 1);
	rig.Run(100);
	Node& client = rig.Client(0);
	const uint32_t now = static_cast<uint32_t>(client.S.Now() * 1000.0);
	const Bytes one(1, 1);
	client.S.Broadcast(Batch(now + 10, { { id, 0, one } }), Delivery::Unreliable);
	rig.Run(20);
	CHECK(rig.Host->Tracks.size() == 1);

	std::vector<TestGroup> hostile;
	for (uint32_t i = 0; i < 40; i++)
	{
		hostile.push_back({ now + 20000 + i, { { id, 0, one } } });
	}
	client.S.Broadcast(TrackPacket(hostile), Delivery::Unreliable);
	rig.Run(20);
	CHECK(rig.Host->Rep.DroppedTimestamps() == 40 && rig.Host->Tracks.size() == 1);

	client.S.Broadcast(Batch(now + 20100, { { id, 0, one } }), Delivery::Unreliable);
	rig.Run(20);
	CHECK(rig.Host->Rep.DroppedTimestamps() == 41 && rig.Host->Tracks.size() == 1);

	client.S.Broadcast(Batch(now + 70, { { id, 0, one } }), Delivery::Unreliable);
	rig.Run(20);
	CHECK(rig.Host->Tracks.size() == 2);
	CHECK(rig.Host->Tracks[1].Time >= rig.Host->Tracks[0].Time);
	CHECK(rig.Host->Tracks[1].Time * 1000.0 < static_cast<double>(now) + 2000.0);

	client.S.Broadcast(TrackPacket({ { now + 20000, { { id, 0, one } } }, { now + 90, { { id, 0, one } } }, { now + 110, { { id, 0, one } } } }), Delivery::Unreliable);
	rig.Run(20);
	CHECK(rig.Host->Tracks.size() == 4);
}

TEST(ReplicationQueuedOutgoingGroupsAreCappedAtSixtyFour)
{
	LogCapture log;
	Rig rig;
	JoinAll(rig, 1);
	const NetId id = rig.Host->Rep.Spawn(1, 1);
	rig.Run(100);
	Node& client = rig.Client(0);
	const Bytes one(1, 1);
	const Entries entries{ { id, one } };
	const double start = client.S.Now();
	for (int i = 0; i < 70; i++)
	{
		client.Rep.SendTracks(start + i * 0.001, entries);
	}
	CHECK(client.Rep.OutgoingOverflowed() == 6);
	rig.Run(100);
	CHECK(rig.Host->Tracks.size() == 64);
}

TEST(ReplicationQueuedTracksAreCappedWhenNobodyTakesThem)
{
	ReplicationParams rp;
	rp.RelayBytesPerSource = 0;
	Rig rig(false, rp);
	JoinAll(rig, 1);
	const NetId id = rig.Host->Rep.Spawn(1, 1);
	rig.Run(100);
	Node& client = rig.Client(0);
	const uint32_t now = static_cast<uint32_t>(client.S.Now() * 1000.0);
	std::vector<std::tuple<NetId, uint8_t, Bytes>> entries(200, { id, 0, Bytes(1, 1) });
	for (uint32_t i = 0; i < 25; i++)
	{
		client.S.Broadcast(Batch(now + i, entries), Delivery::Unreliable);
	}
	rig.Host->S.Update();
	for (Session::Message& m : rig.Host->S.TakeMessages())
	{
		rig.Host->Router.Dispatch(m.Slot, m.Data, true);
	}
	CHECK(rig.Host->Rep.TracksOverflowed() > 0);
	const std::vector<TrackEntry> tracks = rig.Host->Rep.TakeTracks();
	CHECK(tracks.size() <= 4096 && tracks.size() + rig.Host->Rep.TracksOverflowed() == 5000);
}

TEST(ReplicationClientTrackTimeSurvivesTheU32Wrap)
{
	Rig rig;
	JoinAll(rig, 1);
	const NetId id = rig.Host->Rep.Spawn(1);
	rig.Run(100);
	const Bytes one(1, 1);
	rig.Host->S.Broadcast(Batch(4294967200u, { { id, 0, one } }), Delivery::Unreliable);
	rig.Host->S.Broadcast(Batch(100u, { { id, 0, one } }), Delivery::Unreliable);
	rig.Run(50);
	const std::vector<TrackEntry>& tracks = rig.Client(0).Tracks;
	CHECK(tracks.size() == 2);
	CHECK(tracks[1].Time > tracks[0].Time && tracks[1].Time - tracks[0].Time < 1.0);
}

TEST(ReplicationDestructorUnregistersTheHandlers)
{
	MessageRouter router;
	Session session;
	{
		Replicator rep(session);
		CHECK(rep.Register(router) && router.Registered(0xE0));
	}
	CHECK(!router.Registered(0xE0) && !router.Registered(0xE6));
	Replicator again(session);
	CHECK(again.Register(router));
}

TEST(ReplicationRelayDropsAClientFloodAndStillRelaysAnHonestSource)
{
	Rig rig;
	JoinAll(rig, 2);
	const NetId flooded = rig.Host->Rep.Spawn(1, 1);
	const NetId honest = rig.Host->Rep.Spawn(2, 2);
	rig.Run(100);
	rig.Client(0).Clear();
	rig.Client(1).Clear();
	Node& attacker = rig.Client(0);
	const uint32_t now = static_cast<uint32_t>(attacker.S.Now() * 1000.0);
	const Bytes data(20, 7);
	uint32_t stamp = now;
	for (int packet = 0; packet < 20; packet++)
	{
		std::vector<TestGroup> groups;
		for (int g = 0; g < 30; g++)
		{
			groups.push_back({ stamp++, { { flooded, 0, data } } });
		}
		attacker.S.Broadcast(TrackPacket(groups), Delivery::Unreliable);
	}
	rig.Client(1).S.Broadcast(Batch(now, { { honest, 0, data } }), Delivery::Unreliable);
	rig.Run(50);
	const size_t perGroup = 5 + 4 + data.size();
	const size_t relayed = static_cast<size_t>(std::count_if(rig.Client(1).Tracks.begin(), rig.Client(1).Tracks.end(), [&](const TrackEntry& t) { return t.Id == flooded; }));
	CHECK(relayed > 0 && relayed <= rig.Rp.RelayBytesPerSource / perGroup);
	CHECK(rig.Host->Rep.RelayOverflowed() == 600 - relayed);
	const size_t honestRelayed = static_cast<size_t>(std::count_if(attacker.Tracks.begin(), attacker.Tracks.end(), [&](const TrackEntry& t) { return t.Id == honest; }));
	CHECK(honestRelayed == 1);
	CHECK(rig.Host->Rep.RelayOverflowed() > 0);
}

TEST(ReplicationTrackStampsWrapPastTwoToThe32Ms)
{
	Rig rig;
	rig.Time.Now += std::chrono::seconds(4294960);
	JoinAll(rig, 1);
	const NetId id = rig.Host->Rep.Spawn(1);
	rig.Run(100);
	rig.Client(0).Clear();
	const Bytes data(4, 1);
	const Entries entries{ { id, std::span<const uint8_t>(data) } };
	for (int i = 0; i < 1000; i++)
	{
		rig.Host->Rep.SendTracks(rig.Host->S.Now(), entries);
		rig.Step();
	}
	const std::vector<TrackEntry>& tracks = rig.Client(0).Tracks;
	CHECK(tracks.size() > 900);
	bool increasing = true;
	for (size_t i = 1; i < tracks.size(); i++)
	{
		increasing &= tracks[i].Time > tracks[i - 1].Time;
	}
	CHECK(increasing);
	CHECK(!tracks.empty() && tracks.back().Time > 4294967.296);
}

TEST(ReplicationSpawnAndSnapshotsRespectTheTransportsReliableCap)
{
	LogCapture log;
	Rig rig(false, {}, 0.0, 0.0, 0.0f, 2000, 2000);
	const std::vector<uint8_t> big(3000, 1);
	CHECK(rig.Host->Rep.Spawn(1, HOST_SLOT, big) == NO_NET_ID);
	CHECK(log.Errors() == 1);
	const std::vector<uint8_t> medium(1000, 2);
	for (int i = 0; i < 10; i++)
	{
		CHECK(rig.Host->Rep.Spawn(1, HOST_SLOT, medium) != NO_NET_ID);
	}
	JoinAll(rig, 1);
	rig.Run(500);
	CHECK(rig.Client(0).Rep.GetSyncState() == SyncState::Ready);
	CHECK(rig.Client(0).Count(EK::Spawned) == 10);
	CHECK(rig.Host->Rep.SlotSyncState(1) == SyncState::Ready);
	CHECK(static_cast<Capped&>(rig.Host->Cond->Inner()).Dropped == 0);
}

TEST(ReplicationHostTimesOutASlotWhoseSnapshotNeverCompletes)
{
	LogCapture log;
	ReplicationParams rp;
	rp.SyncTimeout = 2.0;
	Rig rig(false, rp, 0.0, 0.0, 0.0f, 64 * 1024, 500);
	const std::vector<uint8_t> medium(1000, 2);
	CHECK(rig.Host->Rep.Spawn(1, HOST_SLOT, medium) != NO_NET_ID);
	JoinAll(rig, 1);
	rig.Run(1000);
	CHECK(rig.Host->Rep.SlotSyncState(1) == SyncState::Syncing);
	CHECK(rig.Host->Count(EK::SyncFailed) == 0);
	rig.Run(2500);
	CHECK(rig.Host->Count(EK::SyncFailed) == 1);
	CHECK(rig.Host->Events.back().Owner == 1 && rig.Host->Events.back().Failure == SyncFailure::Timeout);
	CHECK(rig.Host->Rep.SlotSyncState(1) == SyncState::Syncing);
	rig.Run(5000);
	CHECK(rig.Host->Count(EK::SyncFailed) == 1);
}

TEST(ReplicationHostSyncDeadlineIgnoresAGapBetweenUpdates)
{
	ReplicationParams rp;
	rp.SyncTimeout = 1.0;
	Rig rig(false, rp, 0.1);
	rig.Host->Rep.Spawn(1, HOST_SLOT);
	rig.Join("A");
	for (int i = 0; i < 300 && !(rig.Host->Rep.SlotSyncState(1) == SyncState::Syncing && rig.Host->Rep.QueuedBytes(1) == 0); i++)
	{
		rig.Step();
	}
	CHECK(rig.Host->Rep.SlotSyncState(1) == SyncState::Syncing);
	rig.Host->Frozen = true;
	rig.Run(3000);
	rig.Host->Frozen = false;
	rig.Run(1000);
	CHECK(rig.Host->Count(EK::SyncFailed) == 0);
	CHECK(rig.Host->Rep.SlotSyncState(1) == SyncState::Ready);
	CHECK(rig.Client(0).Rep.GetSyncState() == SyncState::Ready);
}

TEST(ReplicationLateDoneAfterTheHostDeadlineLeavesBothSidesReady)
{
	ReplicationParams rp;
	rp.SyncTimeout = 2.0;
	Rig rig(false, rp, 1.2);
	JoinAll(rig, 1, 12000);
	CHECK(rig.Host->Count(EK::SyncFailed) >= 1);
	CHECK(rig.Host->Rep.SlotSyncState(1) == SyncState::Ready);
	CHECK(rig.Client(0).Rep.GetSyncState() == SyncState::Ready);
}
