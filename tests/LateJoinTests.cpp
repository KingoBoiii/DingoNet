#include "TestFramework.h"
#include "TransportTestUtils.h"

#include <DingoNet/Bytes.h>
#include <DingoNet/Conditioner.h>
#include <DingoNet/LoopbackTransport.h>
#include <DingoNet/Replication.h>
#include <DingoNet/Session.h>
#include <DingoNet/TcpTransport.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <functional>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <thread>
#include <vector>

using namespace Dingo::Net;
using TransportTest::LogCapture;

namespace
{

	using Bytes = std::vector<uint8_t>;
	using EK = Replicator::Event::Kind;
	using Entries = std::vector<std::pair<NetId, std::span<const uint8_t>>>;

	constexpr uint16_t PROTOCOL = 31;
	constexpr uint32_t CONTENT = 0xABCD0123;
	constexpr uint8_t WORLD_ID = 0xE7;
	constexpr uint8_t TRACK_ID = 0xE6;
	constexpr uint64_t SEED = 0x1122334455667788ull;
	constexpr uint32_t TICK = 99;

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
			if (IsUnreliable(delivery) && !data.empty() && data[0] == TRACK_ID)
			{
				Packets++;
			}
			TransportDecorator::Send(to, data, delivery);
		}

		int Packets = 0;
	};

	class Interceptor final : public TransportDecorator
	{
	public:
		using TransportDecorator::TransportDecorator;

		void Poll(std::vector<Packet>& packets, std::vector<PeerEvent>& events) override
		{
			const size_t first = packets.size();
			TransportDecorator::Poll(packets, events);
			if (!Filter)
			{
				return;
			}
			size_t out = first;
			for (size_t i = first; i < packets.size(); i++)
			{
				if (Filter(packets[i].Data))
				{
					if (out != i)
					{
						packets[out] = std::move(packets[i]);
					}
					out++;
				}
			}
			packets.resize(out);
		}

		std::function<bool(Bytes&)> Filter;
	};

	Bytes InitialFor(size_t index)
	{
		return Bytes((index * 37) % 700, static_cast<uint8_t>(index + 1));
	}

	Bytes TrackOf(NetId id)
	{
		ByteWriter w;
		w.U32(static_cast<uint32_t>(id) * 7u + 3u);
		return w.Data();
	}

	bool HasTrack(NetId id)
	{
		return id % 3 != 0;
	}

	Bytes Settings()
	{
		ByteWriter w;
		w.U64(SEED);
		w.U32(TICK);
		return w.Data();
	}

	ReplicationParams MakeParams(size_t chunkBytes = 256, size_t budget = 64 * 1024)
	{
		ReplicationParams rp;
		rp.ChunkBytes = chunkBytes;
		rp.WorldStateBytesPerUpdate = budget;
		rp.MinHold = 0.05;
		rp.WriteWorldSettings = [](ByteWriter& w)
		{
			w.U64(SEED);
			w.U32(TICK);
		};
		rp.WriteCurrentTrack = [](NetId id, ByteWriter& w)
		{
			if (HasTrack(id))
			{
				w.U32(static_cast<uint32_t>(id) * 7u + 3u);
			}
		};
		return rp;
	}

	struct Node
	{
		Node(SessionParams params, const ReplicationParams& rp) : S(std::move(params)), Rep(S, rp)
		{
			S.SetRouter(&Router);
			Rep.Register(Router);
		}

		void Update()
		{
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

		int Count(EK kind, int owner = -1) const
		{
			return static_cast<int>(std::count_if(Events.begin(), Events.end(), [&](const Replicator::Event& e) { return e.Type == kind && (owner < 0 || e.Owner == owner); }));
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
		Tap* TapPtr = nullptr;
		Interceptor* Icpt = nullptr;
		std::vector<Replicator::Event> Events;
		std::vector<TrackEntry> Tracks;
	};

	struct Rig
	{
		explicit Rig(bool epochs = false, ReplicationParams rp = MakeParams(), double lag = 0.0, double jitter = 0.0, float loss = 0.0f)
			: Epochs(epochs), Rp(std::move(rp)), Lag(lag), Jitter(jitter), Loss(loss)
		{
			Host = std::make_unique<Node>(Params(), Rp);
			std::unique_ptr<LoopbackTransport> listen = LoopbackTransport::Listen();
			Link = listen.get();
			Host->S.StartHost(Wrap(std::move(listen)), "Host");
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
			cp.Seed = 200 + m_Seed++;
			cp.Clock = [this] { return Time.Now; };
			return std::make_unique<Conditioner>(std::move(inner), cp);
		}

		Node& Join(const std::string& name, std::function<bool(Bytes&)> filter = {}, bool tap = false)
		{
			Clients.push_back(std::make_unique<Node>(Params(), Rp));
			Node& node = *Clients.back();
			std::unique_ptr<Transport> transport = Wrap(LoopbackTransport::Connect(*Link));
			if (filter)
			{
				auto icpt = std::make_unique<Interceptor>(std::move(transport));
				icpt->Filter = std::move(filter);
				node.Icpt = icpt.get();
				transport = std::move(icpt);
			}
			if (tap)
			{
				auto t = std::make_unique<Tap>(std::move(transport));
				node.TapPtr = t.get();
				transport = std::move(t);
			}
			node.S.StartClient(std::move(transport), name);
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

		void Run(int ms)
		{
			for (int t = 0; t < ms; t += 10)
			{
				Step();
			}
		}

		bool RunUntil(const std::function<bool()>& done, int maxMs = 10000)
		{
			for (int t = 0; t < maxMs && !done(); t += 10)
			{
				Step();
			}
			return done();
		}

		Node& Client(size_t i) { return *Clients[i]; }

		FakeClock Time;
		bool Epochs;
		ReplicationParams Rp;
		double Lag;
		double Jitter;
		float Loss;
		std::unique_ptr<Node> Host;
		LoopbackTransport* Link = nullptr;
		std::vector<std::unique_ptr<Node>> Clients;

	private:
		uint32_t m_Seed = 0;
	};

	bool Ready(const Node& node)
	{
		return node.Rep.GetSyncState() == SyncState::Ready;
	}

	std::vector<NetId> SpawnMany(Rig& rig, size_t count, int owner = HOST_SLOT)
	{
		std::vector<NetId> ids;
		for (size_t i = 0; i < count; i++)
		{
			const Bytes initial = InitialFor(i);
			ids.push_back(rig.Host->Rep.Spawn(static_cast<uint16_t>(10 + i % 4), owner, initial));
		}
		return ids;
	}

	uint32_t Crc32(const Bytes& data)
	{
		uint32_t crc = 0xFFFFFFFFu;
		for (const uint8_t byte : data)
		{
			crc ^= byte;
			for (int bit = 0; bit < 8; bit++)
			{
				crc = (crc & 1u) ? (0xEDB88320u ^ (crc >> 1)) : (crc >> 1);
			}
		}
		return crc ^ 0xFFFFFFFFu;
	}

	Bytes Entry(NetId id, uint16_t kind, uint8_t owner, uint8_t gen, const Bytes& initial, const Bytes& track)
	{
		ByteWriter w;
		w.U16(id);
		w.U16(kind);
		w.U8(owner);
		w.U8(gen);
		w.U16(static_cast<uint16_t>(initial.size()));
		for (const uint8_t b : initial)
		{
			w.U8(b);
		}
		w.U8(static_cast<uint8_t>(track.size()));
		for (const uint8_t b : track)
		{
			w.U8(b);
		}
		return w.Data();
	}

	Bytes Begin(uint8_t epoch, uint32_t hostMs, uint16_t objects, uint16_t chunks, uint32_t total, uint32_t settingsBytes = 0)
	{
		ByteWriter w;
		w.U8(0);
		w.U8(epoch);
		w.U32(hostMs);
		w.U16(objects);
		w.U16(chunks);
		w.U32(total);
		w.U32(settingsBytes);
		return w.Data();
	}

	Bytes SettingsPart(uint16_t index, const Bytes& bytes)
	{
		ByteWriter w;
		w.U8(4);
		w.U16(index);
		for (const uint8_t b : bytes)
		{
			w.U8(b);
		}
		return w.Data();
	}

	Bytes Chunk(uint16_t index, const Bytes& entries)
	{
		ByteWriter w;
		w.U8(1);
		w.U16(index);
		for (const uint8_t b : entries)
		{
			w.U8(b);
		}
		return w.Data();
	}

	Bytes End(uint16_t chunks, uint32_t crc)
	{
		ByteWriter w;
		w.U8(2);
		w.U16(chunks);
		w.U32(crc);
		return w.Data();
	}

	Bytes WithWorldId(const Bytes& body)
	{
		Bytes message(body.size() + 1, WORLD_ID);
		std::copy(body.begin(), body.end(), message.begin() + 1);
		return message;
	}

	bool DispatchTo(Node& node, int slot, const Bytes& body)
	{
		return node.Router.Dispatch(slot, WithWorldId(body), node.S.IsHost());
	}

	void Inject(Node& node, const Bytes& body)
	{
		node.Router.Dispatch(HOST_SLOT, WithWorldId(body), false);
		node.Drain();
	}

}

TEST(LateJoinEmptyWorldSyncsWithSettingsOnly)
{
	LogCapture log;
	Rig rig;
	Node& joiner = rig.Join("A");
	CHECK(rig.RunUntil([&] { return Ready(joiner); }));
	CHECK(joiner.Events.size() == 1 && joiner.Events[0].Type == EK::Synced);
	CHECK(joiner.Events[0].Owner == joiner.S.LocalSlot() && joiner.Events[0].Initial == Settings());
	CHECK(rig.Host->Rep.GetSyncState() == SyncState::Ready);
	CHECK(rig.RunUntil([&] { return rig.Host->Rep.SlotSyncState(1) == SyncState::Ready; }));
	CHECK(rig.Host->Count(EK::Synced, 1) == 1);
	CHECK(rig.Host->Rep.QueuedBytes(1) == 0);
	CHECK(rig.Host->Rep.SlotSyncState(0) == SyncState::Idle && rig.Host->Rep.SlotSyncState(2) == SyncState::Idle);
	CHECK(log.Errors() == 0);
}

TEST(LateJoinIdleWorldArrivesWithKindsOwnersGensAndTracks)
{
	LogCapture log;
	Rig rig;
	Node& first = rig.Join("A");
	rig.Run(300);
	std::vector<NetId> ids = SpawnMany(rig, 30);
	for (size_t i = 0; i < ids.size(); i += 3)
	{
		rig.Host->Rep.Despawn(ids[i]);
	}
	std::vector<NetId> live;
	for (size_t i = 0; i < ids.size(); i++)
	{
		if (i % 3 != 0)
		{
			live.push_back(ids[i]);
		}
	}
	const Bytes none;
	const NetId extra = rig.Host->Rep.Spawn(50, 1, none);
	live.push_back(extra);
	rig.Run(100);
	first.Rep.RequestOwnership(live[0]);
	first.Rep.RequestOwnership(live[1]);
	rig.Run(100);
	first.Rep.ReleaseOwnership(live[0]);
	rig.Run(100);
	first.Rep.RequestOwnership(live[0]);
	rig.Run(100);
	std::sort(live.begin(), live.end());

	Node& joiner = rig.Join("B");
	CHECK(rig.RunUntil([&] { return Ready(joiner) && rig.Host->Rep.SlotSyncState(2) == SyncState::Ready; }));
	CHECK(rig.Host->Rep.QueuedBytes(2) == 0);
	CHECK(rig.Host->Count(EK::Synced, 2) == 1);

	CHECK(!joiner.Events.empty() && joiner.Events[0].Type == EK::Synced);
	CHECK(joiner.Events[0].Owner == joiner.S.LocalSlot() && joiner.Events[0].Initial == Settings());
	CHECK(joiner.Count(EK::Synced) == 1);
	CHECK(joiner.Ids(EK::Spawned) == live);
	size_t withTrack = 0;
	for (const NetId id : live)
	{
		const Replicator::Event* spawned = joiner.Find(EK::Spawned, id);
		CHECK(spawned != nullptr);
		if (!spawned)
		{
			continue;
		}
		CHECK(spawned->ObjectKind == rig.Host->Find(EK::Spawned, id)->ObjectKind);
		CHECK(spawned->Initial == rig.Host->Find(EK::Spawned, id)->Initial);
		CHECK(spawned->Owner == rig.Host->Rep.OwnerOf(id) && joiner.Rep.OwnerOf(id) == rig.Host->Rep.OwnerOf(id));
		if (HasTrack(id))
		{
			withTrack++;
		}
	}
	CHECK(joiner.Tracks.size() == withTrack);
	for (const TrackEntry& track : joiner.Tracks)
	{
		CHECK(track.Data == TrackOf(track.Id) && track.Owner == rig.Host->Rep.OwnerOf(track.Id));
		CHECK(std::abs(track.Time - rig.Host->S.Now()) < 1.0);
	}
	for (const NetId id : ids)
	{
		if (std::find(live.begin(), live.end(), id) == live.end())
		{
			CHECK(joiner.Rep.OwnerOf(id) == -1);
		}
	}

	std::vector<Bytes> storage;
	Entries mine;
	Entries theirs;
	for (const NetId id : live)
	{
		storage.push_back(TrackOf(id));
	}
	for (size_t i = 0; i < live.size(); i++)
	{
		(rig.Host->Rep.OwnerOf(live[i]) == 1 ? mine : theirs).emplace_back(live[i], std::span<const uint8_t>(storage[i]));
	}
	CHECK(!mine.empty() && !theirs.empty());
	joiner.Clear();
	first.Rep.SendTracks(first.S.Now(), mine);
	rig.Host->Rep.SendTracks(rig.Host->S.Now(), theirs);
	rig.Run(100);
	CHECK(joiner.Tracks.size() == live.size());
	CHECK(joiner.Rep.DroppedStaleOwner() == 0 && joiner.Rep.DroppedUnknown() == 0 && joiner.Rep.DroppedNotOwner() == 0);
	CHECK(rig.Host->Rep.DroppedStaleOwner() == 0);
	CHECK(log.Errors() == 0);
}

TEST(LateJoinChunkBoundariesAndOversizedEntries)
{
	LogCapture log;
	Rig rig(false, MakeParams(100));
	const Bytes big(300, 0x5A);
	const NetId a = rig.Host->Rep.Spawn(1, HOST_SLOT, std::vector<uint8_t>(10, 1));
	const NetId b = rig.Host->Rep.Spawn(2, HOST_SLOT, big);
	const NetId c = rig.Host->Rep.Spawn(3);
	const NetId d = rig.Host->Rep.Spawn(4, HOST_SLOT, std::vector<uint8_t>(20, 4));
	Node& joiner = rig.Join("A");
	CHECK(rig.RunUntil([&] { return Ready(joiner); }));
	CHECK((joiner.Ids(EK::Spawned) == std::vector<NetId>{ a, b, c, d }));
	CHECK(joiner.Find(EK::Spawned, b)->Initial == big);
	CHECK(joiner.Find(EK::Spawned, a)->Initial == Bytes(10, 1) && joiner.Find(EK::Spawned, d)->Initial == Bytes(20, 4));
	CHECK(log.Errors() == 0);
}

TEST(LateJoinDuringChurnOverAConditionerEndsWithTheSameWorld)
{
	LogCapture log;
	Rig rig(false, MakeParams(512, 1500), 0.150, 0.030, 0.10f);
	Node& a = rig.Join("A");
	rig.Run(1500);
	CHECK(Ready(a));
	std::set<NetId> live;
	for (const NetId id : SpawnMany(rig, 300))
	{
		live.insert(id);
	}
	rig.Run(1500);

	std::mt19937 rng(1234);
	const auto pick = [&]
	{
		auto it = live.begin();
		std::advance(it, static_cast<std::ptrdiff_t>(rng() % live.size()));
		return *it;
	};
	NetId maxId = *live.rbegin();
	const auto churn = [&](int step)
	{
		if (step % 2 == 0)
		{
			if (live.empty() || rng() % 2 == 0)
			{
				const NetId id = rig.Host->Rep.Spawn(static_cast<uint16_t>(20 + step % 5), HOST_SLOT, InitialFor(static_cast<size_t>(step)));
				if (id != NO_NET_ID)
				{
					live.insert(id);
					maxId = (std::max)(maxId, id);
				}
			}
			else
			{
				const NetId id = pick();
				rig.Host->Rep.Despawn(id);
				live.erase(id);
			}
		}
		if (step % 10 == 0 && !live.empty())
		{
			const NetId id = pick();
			const int owner = rig.Host->Rep.OwnerOf(id);
			if (owner == HOST_SLOT && a.Rep.OwnerOf(id) != -1)
			{
				a.Rep.RequestOwnership(id);
			}
			else if (owner == 1)
			{
				rig.Host->Rep.RequestOwnership(id);
			}
		}
	};

	Node& joiner = rig.Join("B");
	size_t maxQueued = 0;
	int step = 0;
	int readyAt = -1;
	while (step < 1500 && (readyAt < 0 || step < readyAt + 300))
	{
		churn(step);
		rig.Step();
		maxQueued = (std::max)(maxQueued, rig.Host->Rep.QueuedBytes(2));
		if (readyAt < 0 && Ready(joiner))
		{
			readyAt = step;
		}
		step++;
	}
	CHECK(readyAt > 5);
	CHECK(maxQueued > 1500);
	rig.Run(3000);

	CHECK(Ready(joiner) && Ready(a));
	CHECK(rig.Host->Rep.SlotSyncState(2) == SyncState::Ready && rig.Host->Rep.QueuedBytes(2) == 0);
	for (NetId id = 1; id <= maxId; id++)
	{
		CHECK(joiner.Rep.OwnerOf(id) == rig.Host->Rep.OwnerOf(id));
		CHECK(a.Rep.OwnerOf(id) == rig.Host->Rep.OwnerOf(id));
	}
	for (const NetId id : live)
	{
		CHECK(joiner.Rep.OwnerOf(id) != -1);
	}

	std::set<NetId> seen;
	bool first = true;
	for (const Replicator::Event& e : joiner.Events)
	{
		if (first)
		{
			CHECK(e.Type == EK::Synced);
			first = false;
			continue;
		}
		switch (e.Type)
		{
		case EK::Spawned:
			seen.insert(e.Id);
			break;
		case EK::Despawned:
			CHECK(seen.erase(e.Id) == 1);
			break;
		case EK::OwnerChanged:
		case EK::OwnershipDenied:
			CHECK(seen.contains(e.Id));
			break;
		default:
			CHECK(e.Type == EK::Reclaimed);
			break;
		}
	}
	CHECK(seen == live);
	CHECK(joiner.Count(EK::Synced) == 1 && joiner.Count(EK::SyncFailed) == 0);
	CHECK(log.Errors() == 0);
}

TEST(LateJoinLargeWorldOverTcpStaysWithinTheBudget)
{
	LogCapture log;
	std::string error;
	std::unique_ptr<TcpTransport> listen = TcpTransport::Listen("127.0.0.1", 0, error);
	CHECK(listen != nullptr);
	if (!listen)
	{
		return;
	}
	const uint16_t port = listen->GetPort();
	ReplicationParams rp;
	rp.WriteCurrentTrack = [](NetId id, ByteWriter& w) { w.U32(id); };
	SessionParams sp;
	sp.MaxSlots = 4;
	sp.Protocol = PROTOCOL;
	sp.ContentHash = WithReplication(CONTENT, rp);
	Node host(sp, rp);
	host.S.StartHost(std::move(listen), "Host");

	constexpr size_t OBJECTS = 2000;
	constexpr size_t INITIAL = 600;
	for (size_t i = 0; i < OBJECTS; i++)
	{
		const Bytes initial(INITIAL, static_cast<uint8_t>(i + 1));
		CHECK(host.Rep.Spawn(7, HOST_SLOT, initial) != NO_NET_ID);
	}

	Node client(sp, rp);
	client.S.StartClient(TcpTransport::Connect("127.0.0.1", port, error), "Ann");

	size_t updates = 0;
	size_t worst = 0;
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(15000);
	while (!(Ready(client) && host.Rep.SlotSyncState(1) == SyncState::Ready) && std::chrono::steady_clock::now() < deadline)
	{
		const size_t before = host.Rep.QueuedBytes(1);
		host.Update();
		const size_t after = host.Rep.QueuedBytes(1);
		if (before > after)
		{
			updates++;
			worst = (std::max)(worst, before - after);
		}
		client.Update();
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	CHECK(Ready(client));
	CHECK(host.Rep.SlotSyncState(1) == SyncState::Ready);
	CHECK(worst <= rp.WorldStateBytesPerUpdate);
	CHECK(updates >= 18);
	CHECK(host.S.SeatedCount() == 2 && client.S.Connected());
	CHECK(client.Count(EK::SyncFailed) == 0 && client.Count(EK::Synced) == 1);
	CHECK(client.Ids(EK::Spawned).size() == OBJECTS);
	bool intact = true;
	for (const Replicator::Event& e : client.Events)
	{
		if (e.Type == EK::Spawned)
		{
			intact = intact && e.Initial == Bytes(INITIAL, static_cast<uint8_t>(e.Id)) && e.ObjectKind == 7;
		}
	}
	CHECK(intact);
	CHECK(client.Tracks.size() == OBJECTS);
	CHECK(log.Errors() == 0);
}

TEST(LateJoinBeginEpochDuringASyncRestartsItInTheNewEpoch)
{
	LogCapture log;
	Rig rig(true, MakeParams(200, 300));
	Node& a = rig.Join("A");
	rig.Run(300);
	SpawnMany(rig, 40);
	rig.Run(200);
	CHECK(a.Ids(EK::Spawned).size() == 40);

	Node& joiner = rig.Join("B");
	CHECK(rig.RunUntil([&] { return rig.Host->Rep.QueuedBytes(2) > 0; }, 1000));
	rig.Run(30);
	CHECK(joiner.Rep.GetSyncState() == SyncState::Syncing);
	CHECK(rig.Host->Rep.QueuedBytes(2) > 0);

	joiner.Clear();
	a.Clear();
	rig.Host->Clear();
	rig.Host->S.BeginEpoch();
	std::vector<NetId> fresh;
	for (size_t i = 0; i < 5; i++)
	{
		fresh.push_back(rig.Host->Rep.Spawn(99, HOST_SLOT, InitialFor(i + 3)));
	}
	CHECK((fresh == std::vector<NetId>{ 1, 2, 3, 4, 5 }));
	CHECK(rig.RunUntil([&] { return Ready(joiner) && rig.Host->Rep.SlotSyncState(2) == SyncState::Ready && joiner.Ids(EK::Spawned).size() >= 5; }));
	rig.Run(300);

	CHECK(joiner.S.GetEpoch() == rig.Host->S.GetEpoch() && rig.Host->S.GetEpoch() == 1);
	CHECK(joiner.Count(EK::Synced) == 1 && joiner.Count(EK::SyncFailed) == 0);
	CHECK(joiner.Ids(EK::Spawned) == fresh);
	for (size_t i = 0; i < 5; i++)
	{
		CHECK(joiner.Find(EK::Spawned, fresh[i])->ObjectKind == 99 && joiner.Find(EK::Spawned, fresh[i])->Initial == InitialFor(i + 3));
	}
	for (NetId id = 6; id <= 40; id++)
	{
		CHECK(joiner.Rep.OwnerOf(id) == -1);
	}
	CHECK(a.Ids(EK::Spawned) == fresh && a.Count(EK::Despawned) == 0);
	CHECK(a.Rep.GetSyncState() == SyncState::Ready);
	CHECK(rig.Host->Count(EK::Synced, 2) == 1);
	CHECK(rig.Host->Rep.QueuedBytes(2) == 0);
}

TEST(LateJoinEndAndEpochInTheSameClientUpdateRestartsTheSync)
{
	LogCapture log;
	Rig rig(true);
	SpawnMany(rig, 3);
	Node& joiner = rig.Join("A");
	for (int i = 0; i < 100 && !rig.Host->S.SlotTaken(1); i++)
	{
		rig.Time.Now += std::chrono::milliseconds(10);
		rig.Host->Update();
		if (!rig.Host->S.SlotTaken(1))
		{
			joiner.Update();
		}
	}
	CHECK(rig.Host->S.SlotTaken(1));
	CHECK(!Ready(joiner));
	rig.Host->S.BeginEpoch();
	rig.Time.Now += std::chrono::milliseconds(10);
	rig.Host->Update();
	CHECK(rig.Host->Rep.SlotSyncState(1) == SyncState::Syncing);
	CHECK(rig.RunUntil([&] { return Ready(joiner) && rig.Host->Rep.SlotSyncState(1) == SyncState::Ready; }));
	CHECK(joiner.S.GetEpoch() == 1);
	CHECK(joiner.Count(EK::Synced) == 1 && joiner.Count(EK::Spawned) == 0);
	CHECK(rig.Host->Count(EK::Synced, 1) == 1);
}

TEST(LateJoinDoneLostToAnEpochMakesTheJoinerSyncAgain)
{
	LogCapture log;
	Rig rig(true);
	SpawnMany(rig, 3);
	Node& joiner = rig.Join("A");
	for (int i = 0; i < 100 && !rig.Host->S.SlotTaken(1); i++)
	{
		rig.Time.Now += std::chrono::milliseconds(10);
		rig.Host->Update();
		if (!rig.Host->S.SlotTaken(1))
		{
			joiner.Update();
		}
	}
	joiner.Update();
	CHECK(Ready(joiner) && joiner.Count(EK::Synced) == 1 && joiner.Count(EK::Spawned) == 3);
	CHECK(rig.Host->Rep.SlotSyncState(1) == SyncState::Syncing);

	rig.Host->S.BeginEpoch();
	rig.Time.Now += std::chrono::milliseconds(10);
	rig.Host->Update();
	CHECK(rig.Host->S.StaleDropped() >= 1);
	CHECK(rig.Host->Rep.SlotSyncState(1) == SyncState::Syncing);
	const NetId one = rig.Host->Rep.Spawn(77);
	const NetId two = rig.Host->Rep.Spawn(78);
	CHECK(rig.RunUntil([&] { return joiner.Count(EK::Synced) == 2 && rig.Host->Rep.SlotSyncState(1) == SyncState::Ready; }));
	rig.Run(100);
	CHECK(Ready(joiner) && joiner.Count(EK::Synced) == 2);
	CHECK(rig.Host->Count(EK::Synced, 1) == 1);
	CHECK(joiner.Rep.OwnerOf(one) == HOST_SLOT && joiner.Rep.OwnerOf(two) == HOST_SLOT && joiner.Rep.OwnerOf(3) == -1);
	CHECK(joiner.Count(EK::Spawned) == 5);
	CHECK(joiner.Events.back().Type == EK::Spawned && joiner.Events.back().Id == two && joiner.Events.back().ObjectKind == 78);
}

TEST(LateJoinTracksBeforeReadyAreDroppedAndCountedAndTheJoinerSendsNone)
{
	LogCapture log;
	Rig rig(false, MakeParams(64, 1));
	Node& a = rig.Join("A");
	rig.Run(300);
	std::vector<NetId> ids = SpawnMany(rig, 30);
	rig.Run(1000);
	CHECK(Ready(a) && a.Ids(EK::Spawned).size() == 30);

	Node& joiner = rig.Join("B", {}, true);
	std::vector<Bytes> storage;
	for (const NetId id : ids)
	{
		storage.push_back(TrackOf(id));
	}
	Entries all;
	for (size_t i = 0; i < ids.size(); i++)
	{
		all.emplace_back(ids[i], std::span<const uint8_t>(storage[i]));
	}
	int syncingSteps = 0;
	for (int i = 0; i < 1000 && !Ready(joiner); i++)
	{
		if (rig.Host->Rep.QueuedBytes(2) > 2000)
		{
			rig.Host->Rep.SendTracks(rig.Host->S.Now(), all);
		}
		joiner.Rep.SendTracks(joiner.S.Now(), all);
		rig.Step();
		if (!Ready(joiner) && joiner.Rep.GetSyncState() == SyncState::Syncing)
		{
			syncingSteps++;
		}
	}
	CHECK(Ready(joiner));
	CHECK(syncingSteps >= 20);
	CHECK(joiner.TapPtr->Packets == 0);
	CHECK(joiner.Rep.SkippedEntries() == 0);
	CHECK(joiner.Rep.DroppedSyncing() > 0);
	size_t snapshotTracks = 0;
	for (const NetId id : ids)
	{
		if (HasTrack(id))
		{
			snapshotTracks++;
		}
	}
	CHECK(joiner.Tracks.size() == snapshotTracks);
	CHECK(joiner.Rep.DroppedUnknown() == 0);

	joiner.Clear();
	rig.Host->Rep.SendTracks(rig.Host->S.Now(), all);
	rig.Run(100);
	CHECK(joiner.Tracks.size() == ids.size());
	CHECK(log.Errors() == 0);
}

TEST(LateJoinACorruptedChunkFailsWithAChecksumError)
{
	LogCapture log;
	Rig rig;
	SpawnMany(rig, 3);
	Node& joiner = rig.Join("A", [](Bytes& data)
	{
		if (data.size() > 8 && data[0] == WORLD_ID && data[1] == 1)
		{
			data[6] ^= 0x01;
		}
		return true;
	});
	CHECK(rig.RunUntil([&] { return joiner.Count(EK::SyncFailed) > 0; }, 2000));
	rig.Run(500);
	CHECK(joiner.Count(EK::SyncFailed) == 1 && joiner.Count(EK::Synced) == 0 && joiner.Count(EK::Spawned) == 0);
	CHECK(joiner.Events[0].Failure == SyncFailure::Checksum && joiner.Events[0].Owner == joiner.S.LocalSlot());
	CHECK(joiner.Rep.GetSyncState() == SyncState::Idle);
	CHECK(joiner.Rep.OwnerOf(1) == -1);
	CHECK(rig.Host->Rep.SlotSyncState(1) == SyncState::Syncing && rig.Host->Count(EK::Synced) == 0);
}

TEST(LateJoinAMissingChunkFailsOnceAndIgnoresTheRest)
{
	LogCapture log;
	Rig rig(false, MakeParams(60));
	SpawnMany(rig, 6);
	Node& joiner = rig.Join("A", [](Bytes& data)
	{
		return !(data.size() > 4 && data[0] == WORLD_ID && data[1] == 1 && data[2] == 1 && data[3] == 0);
	});
	CHECK(rig.RunUntil([&] { return joiner.Count(EK::SyncFailed) > 0; }, 2000));
	rig.Run(500);
	CHECK(joiner.Count(EK::SyncFailed) == 1 && joiner.Count(EK::Synced) == 0 && joiner.Count(EK::Spawned) == 0);
	CHECK(joiner.Events[0].Failure == SyncFailure::MissingChunk);
	CHECK(joiner.Rep.GetSyncState() == SyncState::Idle);
}

TEST(LateJoinAMalformedChunkFailsAndIsCountedAsMalformed)
{
	LogCapture log;
	Rig rig;
	SpawnMany(rig, 3);
	Node& joiner = rig.Join("A", [](Bytes& data)
	{
		if (data.size() > 8 && data[0] == WORLD_ID && data[1] == 1)
		{
			data.pop_back();
		}
		return true;
	});
	CHECK(rig.RunUntil([&] { return joiner.Count(EK::SyncFailed) > 0; }, 2000));
	rig.Run(300);
	CHECK(joiner.Count(EK::SyncFailed) == 1 && joiner.Events[0].Failure == SyncFailure::Malformed);
	CHECK(joiner.Rep.GetSyncState() == SyncState::Idle);
	CHECK(joiner.Router.Stats(WORLD_ID).DroppedMalformed >= 1);
}

TEST(LateJoinAStalledSyncTimesOut)
{
	LogCapture log;
	ReplicationParams rp = MakeParams(60);
	rp.SyncTimeout = 2.0;
	Rig rig(false, rp);
	SpawnMany(rig, 6);
	Node& joiner = rig.Join("A", [](Bytes& data) { return !(data.size() > 2 && data[0] == WORLD_ID && data[1] != 0); });
	rig.Run(1500);
	CHECK(joiner.Rep.GetSyncState() == SyncState::Syncing && joiner.Count(EK::SyncFailed) == 0);
	rig.Run(1500);
	CHECK(joiner.Count(EK::SyncFailed) == 1 && joiner.Events[0].Failure == SyncFailure::Timeout);
	CHECK(joiner.Rep.GetSyncState() == SyncState::Idle);
	rig.Run(3000);
	CHECK(joiner.Count(EK::SyncFailed) == 1);
}

TEST(LateJoinEveryWorldStateMessageRestartsTheTimeout)
{
	LogCapture log;
	ReplicationParams rp = MakeParams(64, 1);
	rp.SyncTimeout = 1.0;
	Rig rig(false, rp);
	SpawnMany(rig, 20);
	Node& joiner = rig.Join("A");
	for (int i = 0; i < 2000 && !Ready(joiner); i++)
	{
		rig.Time.Now += std::chrono::milliseconds(10);
		if (i % 40 == 0)
		{
			rig.Host->Update();
		}
		joiner.Update();
	}
	CHECK(Ready(joiner));
	CHECK(joiner.Count(EK::SyncFailed) == 0 && joiner.Count(EK::Spawned) == 20);
}

TEST(LateJoinTwoJoinersAtOnceEachGetTheirOwnSnapshot)
{
	LogCapture log;
	Rig rig(false, MakeParams(200, 600));
	std::vector<NetId> ids = SpawnMany(rig, 40);
	Node& a = rig.Join("A");
	Node& b = rig.Join("B");
	CHECK(rig.RunUntil([&] { return rig.Host->Rep.QueuedBytes(1) > 0 && rig.Host->Rep.QueuedBytes(2) > 0; }, 1000));
	CHECK(rig.Host->Rep.SlotSyncState(1) == SyncState::Syncing && rig.Host->Rep.SlotSyncState(2) == SyncState::Syncing);
	CHECK(rig.RunUntil([&] { return Ready(a) && Ready(b) && rig.Host->Rep.SlotSyncState(1) == SyncState::Ready && rig.Host->Rep.SlotSyncState(2) == SyncState::Ready; }));
	CHECK(a.Ids(EK::Spawned) == ids && b.Ids(EK::Spawned) == ids);
	CHECK(a.Count(EK::Synced) == 1 && b.Count(EK::Synced) == 1);
	CHECK(rig.Host->Count(EK::Synced, 1) == 1 && rig.Host->Count(EK::Synced, 2) == 1);
	CHECK(rig.Host->Rep.QueuedBytes(1) == 0 && rig.Host->Rep.QueuedBytes(2) == 0);
	for (const NetId id : ids)
	{
		CHECK(a.Rep.OwnerOf(id) == HOST_SLOT && b.Rep.OwnerOf(id) == HOST_SLOT);
	}
}

TEST(LateJoinAJoinerThatLeavesMidSyncFreesTheHostsState)
{
	LogCapture log;
	Rig rig(false, MakeParams(200, 300));
	SpawnMany(rig, 40);
	Node& a = rig.Join("A");
	CHECK(rig.RunUntil([&] { return rig.Host->Rep.QueuedBytes(1) > 0; }, 1000));
	rig.Run(30);
	CHECK(rig.Host->Rep.QueuedBytes(1) > 0 && rig.Host->Rep.SlotSyncState(1) == SyncState::Syncing);
	a.S.Stop();
	rig.Run(100);
	CHECK(!rig.Host->S.SlotTaken(1));
	CHECK(rig.Host->Rep.QueuedBytes(1) == 0 && rig.Host->Rep.SlotSyncState(1) == SyncState::Idle);
	CHECK(rig.Host->Count(EK::Synced) == 0);

	Node& b = rig.Join("B");
	CHECK(rig.RunUntil([&] { return Ready(b) && rig.Host->Rep.SlotSyncState(1) == SyncState::Ready; }));
	CHECK(b.S.LocalSlot() == 1 && b.Ids(EK::Spawned).size() == 40);
	CHECK(rig.Host->Count(EK::Synced, 1) == 1);
}

TEST(LateJoinAJoinerKeepsItsSpawnsBehindTheSnapshotInOrder)
{
	LogCapture log;
	Rig rig(false, MakeParams(200, 300));
	std::vector<NetId> ids = SpawnMany(rig, 40);
	Node& joiner = rig.Join("A");
	CHECK(rig.RunUntil([&] { return rig.Host->Rep.QueuedBytes(1) > 0; }, 1000));
	const size_t before = rig.Host->Rep.QueuedBytes(1);
	const NetId late = rig.Host->Rep.Spawn(88);
	rig.Host->Rep.Despawn(ids[3]);
	CHECK(rig.Host->Rep.QueuedBytes(1) > before);
	CHECK(rig.RunUntil([&] { return Ready(joiner) && rig.Host->Rep.QueuedBytes(1) == 0 && joiner.Rep.OwnerOf(late) != -1; }));
	rig.Run(100);
	CHECK(joiner.Rep.OwnerOf(ids[3]) == -1);
	CHECK(joiner.Count(EK::Despawned) == 1 && joiner.Events.back().Type == EK::Despawned && joiner.Events.back().Id == ids[3]);
	CHECK(joiner.Events[0].Type == EK::Synced);
	CHECK(joiner.Ids(EK::Spawned).size() == 41 && joiner.Events[41].Type == EK::Spawned && joiner.Events[41].Id == late);
}

TEST(LateJoinSnapshotFollowsTheWireSpec)
{
	LogCapture log;
	Rig rig;
	Node& joiner = rig.Join("A");
	CHECK(rig.RunUntil([&] { return Ready(joiner); }));
	joiner.Clear();

	const Bytes check{ '1', '2', '3', '4', '5', '6', '7', '8', '9' };
	CHECK(Crc32(check) == 0xCBF43926u);

	const Bytes one = Entry(5, 3, 0, 2, Bytes{ 1, 2 }, Bytes(1, 9));
	const Bytes two = Entry(6, 4, 1, 0, Bytes{}, Bytes{});
	Bytes all = one;
	all.insert(all.end(), two.begin(), two.end());
	const Bytes settings{ 0xAA, 0xBB };

	Bytes signedBytes = settings;
	signedBytes.insert(signedBytes.end(), all.begin(), all.end());

	Inject(joiner, Begin(0, 1500, 2, 1, static_cast<uint32_t>(all.size()), static_cast<uint32_t>(settings.size())));
	CHECK(joiner.Rep.GetSyncState() == SyncState::Syncing);
	Inject(joiner, SettingsPart(0, Bytes(1, 0xAA)));
	Inject(joiner, SettingsPart(1, Bytes(1, 0xBB)));
	Inject(joiner, Chunk(0, all));
	Inject(joiner, End(1, Crc32(signedBytes)));
	CHECK(Ready(joiner));
	CHECK(joiner.Events.size() == 3 && joiner.Events[0].Type == EK::Synced && joiner.Events[0].Initial == settings);
	CHECK(joiner.Events[1].Type == EK::Spawned && joiner.Events[1].Id == 5 && joiner.Events[1].ObjectKind == 3 && joiner.Events[1].Owner == 0 && joiner.Events[1].Initial == Bytes({ 1, 2 }));
	CHECK(joiner.Events[2].Id == 6 && joiner.Events[2].Owner == 1);
	CHECK(joiner.Tracks.size() == 1 && joiner.Tracks[0].Id == 5 && joiner.Tracks[0].Data == Bytes(1, 9) && std::abs(joiner.Tracks[0].Time - 1.5) < 1e-9);
	CHECK(joiner.Rep.OwnerOf(5) == 0 && joiner.Rep.OwnerOf(6) == 1);

	joiner.Clear();
	Inject(joiner, Begin(5, 0, 0, 0, 0));
	CHECK(Ready(joiner));
	Inject(joiner, Chunk(0, all));
	CHECK(joiner.Events.empty());

	Inject(joiner, Begin(0, 0, 2, 2, static_cast<uint32_t>(all.size())));
	Inject(joiner, Chunk(1, all));
	CHECK(joiner.Count(EK::SyncFailed) == 1 && joiner.Events[0].Failure == SyncFailure::MissingChunk);
	CHECK(joiner.Rep.GetSyncState() == SyncState::Idle);
	joiner.Clear();

	Inject(joiner, Begin(0, 0, 2, 1, static_cast<uint32_t>(all.size())));
	Inject(joiner, Chunk(0, all));
	Inject(joiner, End(1, Crc32(all) ^ 1u));
	CHECK(joiner.Count(EK::SyncFailed) == 1 && joiner.Events[0].Failure == SyncFailure::Checksum);
	joiner.Clear();

	Inject(joiner, Begin(0, 0, 2, 1, static_cast<uint32_t>(all.size()) - 1));
	Inject(joiner, Chunk(0, all));
	CHECK(joiner.Count(EK::SyncFailed) == 1 && joiner.Events[0].Failure == SyncFailure::Malformed);
	joiner.Clear();

	Inject(joiner, Begin(0, 0, 1, 1, static_cast<uint32_t>(one.size() * 2)));
	Bytes twice = one;
	twice.insert(twice.end(), one.begin(), one.end());
	Inject(joiner, Chunk(0, twice));
	CHECK(joiner.Count(EK::SyncFailed) == 1 && joiner.Events[0].Failure == SyncFailure::Malformed);
	joiner.Clear();

	Inject(joiner, Begin(0, 0, 2, 1, static_cast<uint32_t>(all.size())));
	Inject(joiner, Chunk(0, all));
	Inject(joiner, End(1, Crc32(all)));
	CHECK(Ready(joiner) && joiner.Count(EK::Synced) == 1);
}

TEST(LateJoinHostRejectsWorldStateFromClientsAndClientsRejectDone)
{
	LogCapture log;
	Rig rig;
	Node& joiner = rig.Join("A");
	CHECK(rig.RunUntil([&] { return Ready(joiner) && rig.Host->Rep.SlotSyncState(1) == SyncState::Ready; }));
	const auto dispatch = [](Node& node, int slot, const Bytes& body) { return DispatchTo(node, slot, body); };
	const uint64_t before = rig.Host->Router.Stats(WORLD_ID).DroppedMalformed;
	dispatch(*rig.Host, 1, Begin(0, 0, 0, 0, 0));
	dispatch(*rig.Host, 1, Chunk(0, Entry(1, 1, 0, 0, {}, {})));
	dispatch(*rig.Host, 1, End(0, 0));
	dispatch(*rig.Host, 1, Bytes(1, 9));
	dispatch(*rig.Host, 1, Bytes{ 3, 0 });
	CHECK(rig.Host->Router.Stats(WORLD_ID).DroppedMalformed == before + 5);
	const uint64_t clientBefore = joiner.Router.Stats(WORLD_ID).DroppedMalformed;
	dispatch(joiner, 0, Bytes(1, 3));
	CHECK(joiner.Router.Stats(WORLD_ID).DroppedMalformed == clientBefore + 1);
	dispatch(*rig.Host, 1, Bytes(1, 3));
	rig.Host->Drain();
	CHECK(rig.Host->Rep.SlotSyncState(1) == SyncState::Ready);
	CHECK(rig.Host->Count(EK::Synced) == 1);
}

TEST(LateJoinSpawnRefusesInitialBytesPastTheEntryLimit)
{
	LogCapture log;
	Rig rig;
	CHECK(rig.Host->Rep.Spawn(1, HOST_SLOT, Bytes(65001, 1)) == NO_NET_ID);
	CHECK(log.Errors() == 1);
	CHECK(rig.Host->Rep.Spawn(1, HOST_SLOT, Bytes(65000, 1)) == 1);
	CHECK(log.Errors() == 1);
}

TEST(LateJoinATrackOverTheEntryLimitIsLeftOutAndLoggedOncePerId)
{
	LogCapture log;
	ReplicationParams rp = MakeParams();
	rp.WriteCurrentTrack = [](NetId id, ByteWriter& w)
	{
		for (size_t i = 0; i < (id == 1 ? 300u : 4u); i++)
		{
			w.U8(7);
		}
	};
	Rig rig(false, rp);
	rig.Host->Rep.Spawn(1);
	rig.Host->Rep.Spawn(2);
	Node& a = rig.Join("A");
	CHECK(rig.RunUntil([&] { return Ready(a); }));
	Node& b = rig.Join("B");
	CHECK(rig.RunUntil([&] { return Ready(b); }));
	CHECK(a.Ids(EK::Spawned).size() == 2 && b.Ids(EK::Spawned).size() == 2);
	CHECK(a.Tracks.size() == 1 && a.Tracks[0].Id == 2 && b.Tracks.size() == 1 && b.Tracks[0].Id == 2);
	CHECK(log.Errors() == 1);
}

TEST(LateJoinRegisterClaimsEightIdsAndTheProtocolChangesTheHash)
{
	MessageRouter router;
	Session session;
	Replicator rep(session);
	CHECK(rep.Register(router));
	for (uint8_t id = 0xE0; id <= 0xE7; id++)
	{
		CHECK(router.Registered(id));
	}
	CHECK(!router.Registered(0xE8));
	CHECK(router.NameOf(0xE7) == "WorldState");
	static_assert(k_ReplicationProtocol == 4);
	CHECK(WithReplication(CONTENT) == 0x1AA7F6ABu);
	CHECK(WithReplication(CONTENT) != 0x55297722u);
}

TEST(LateJoinALeaveAndAJoinInOneFrameNeverSendsTheJoinerAReclaim)
{
	LogCapture log;
	Rig rig;
	Node& leaver = rig.Join("X");
	Node& other = rig.Join("Y");
	CHECK(rig.RunUntil([&] { return Ready(leaver) && Ready(other); }));
	other.S.Stop();
	rig.Run(100);
	CHECK(rig.Host->S.SlotTaken(1) && !rig.Host->S.SlotTaken(2));
	const NetId id = rig.Host->Rep.Spawn(5, 1, Bytes{ 4, 2 });
	rig.Run(100);
	CHECK(rig.Host->Rep.OwnerOf(id) == 1);

	Node& joiner = rig.Join("Z");
	joiner.Update();
	rig.Host->S.Update();
	joiner.Update();
	joiner.Update();
	leaver.S.Stop();
	rig.Time.Now += std::chrono::milliseconds(10);
	rig.Host->Update();
	CHECK(!rig.Host->S.SlotTaken(1) && rig.Host->S.SlotTaken(2));
	CHECK(rig.RunUntil([&] { return Ready(joiner) && rig.Host->Rep.SlotSyncState(2) == SyncState::Ready; }));
	rig.Run(200);
	CHECK(joiner.Count(EK::OwnerChanged) == 0 && joiner.Count(EK::Reclaimed) == 0);
	CHECK(joiner.Events[0].Type == EK::Synced);
	CHECK(joiner.Find(EK::Spawned, id) != nullptr && joiner.Find(EK::Spawned, id)->Owner == HOST_SLOT);
	CHECK(joiner.Rep.OwnerOf(id) == HOST_SLOT && rig.Host->Rep.OwnerOf(id) == HOST_SLOT);
	CHECK(log.Warnings() == 0 && log.Errors() == 0);
}

TEST(LateJoinOneEntryPerChunkAndOneMessagePerUpdateStillSyncs)
{
	LogCapture log;
	Rig rig(false, MakeParams(1, 1));
	const std::vector<NetId> ids = SpawnMany(rig, 12);
	Node& joiner = rig.Join("A");
	CHECK(rig.RunUntil([&] { return Ready(joiner) && rig.Host->Rep.SlotSyncState(1) == SyncState::Ready; }));
	CHECK(joiner.Ids(EK::Spawned) == ids);
	for (size_t i = 0; i < ids.size(); i++)
	{
		CHECK(joiner.Find(EK::Spawned, ids[i])->Initial == InitialFor(i));
	}
	CHECK(rig.Host->Rep.QueuedBytes(1) == 0);
	CHECK(log.Errors() == 0);
}

TEST(LateJoinADuplicateDoneAndADoneBeforeEndAreIgnored)
{
	LogCapture log;
	Rig rig(false, MakeParams(200, 300));
	SpawnMany(rig, 40);
	Node& joiner = rig.Join("A");
	CHECK(rig.RunUntil([&] { return rig.Host->Rep.QueuedBytes(1) > 0; }, 1000));
	CHECK(DispatchTo(*rig.Host, 1, Bytes(1, 3)));
	rig.Host->Drain();
	CHECK(rig.Host->Rep.SlotSyncState(1) == SyncState::Syncing && rig.Host->Count(EK::Synced) == 0);
	CHECK(rig.RunUntil([&] { return Ready(joiner) && rig.Host->Rep.SlotSyncState(1) == SyncState::Ready; }));
	CHECK(DispatchTo(*rig.Host, 1, Bytes(1, 3)));
	CHECK(DispatchTo(*rig.Host, 1, Bytes(1, 3)));
	rig.Run(100);
	CHECK(rig.Host->Rep.SlotSyncState(1) == SyncState::Ready);
	CHECK(rig.Host->Count(EK::Synced) == 1);
}

TEST(LateJoinWorldSettingsOverMaxWorldSettingsBytesGoOutEmpty)
{
	LogCapture log;
	ReplicationParams rp = MakeParams();
	rp.MaxWorldSettingsBytes = 1000;
	rp.WriteWorldSettings = [](ByteWriter& w)
	{
		for (int i = 0; i < 1001; i++)
		{
			w.U8(1);
		}
	};
	Rig rig(false, rp);
	Node& joiner = rig.Join("A");
	CHECK(rig.RunUntil([&] { return Ready(joiner); }));
	CHECK(joiner.Events[0].Type == EK::Synced && joiner.Events[0].Initial.empty());
	CHECK(log.Errors() == 1);
}

namespace
{

	Bytes BigSettings(size_t size)
	{
		Bytes bytes(size);
		for (size_t i = 0; i < size; i++)
		{
			bytes[i] = static_cast<uint8_t>((i * 31) % 251);
		}
		return bytes;
	}

	constexpr uint8_t GAME_ID = 0x10;

}

TEST(LateJoinWorldSettingsLargerThanAFrameArriveInPieces)
{
	LogCapture log;
	ReplicationParams rp = MakeParams(16 * 1024);
	rp.WriteWorldSettings = [](ByteWriter& w)
	{
		for (const uint8_t b : BigSettings(200000))
		{
			w.U8(b);
		}
	};
	Rig rig(false, rp);
	const std::vector<NetId> ids = SpawnMany(rig, 20);
	Node& joiner = rig.Join("A");
	CHECK(rig.RunUntil([&] { return Ready(joiner) && rig.Host->Rep.SlotSyncState(1) == SyncState::Ready; }));
	CHECK(joiner.Events[0].Type == EK::Synced && joiner.Events[0].Initial == BigSettings(200000));
	CHECK(joiner.Ids(EK::Spawned) == ids);
	CHECK(log.Errors() == 0 && log.Warnings() == 0);
}

TEST(LateJoinSettingsPiecesAreCheckedOnTheWire)
{
	LogCapture log;
	Rig rig;
	Node& joiner = rig.Join("A");
	CHECK(rig.RunUntil([&] { return Ready(joiner); }));
	joiner.Clear();
	const Bytes one = Entry(5, 3, 0, 0, Bytes(1, 1), Bytes{});

	Inject(joiner, Begin(0, 0, 1, 1, static_cast<uint32_t>(one.size()), 4));
	Inject(joiner, SettingsPart(0, Bytes{ 1, 2 }));
	Inject(joiner, Chunk(0, one));
	CHECK(joiner.Count(EK::SyncFailed) == 1 && joiner.Events[0].Failure == SyncFailure::MissingChunk);
	joiner.Clear();

	Inject(joiner, Begin(0, 0, 0, 0, 0, 2));
	Inject(joiner, SettingsPart(1, Bytes{ 1, 2 }));
	CHECK(joiner.Count(EK::SyncFailed) == 1 && joiner.Events[0].Failure == SyncFailure::MissingChunk);
	joiner.Clear();

	Inject(joiner, Begin(0, 0, 0, 0, 0, 2));
	Inject(joiner, SettingsPart(0, Bytes{ 1, 2, 3 }));
	CHECK(joiner.Count(EK::SyncFailed) == 1 && joiner.Events[0].Failure == SyncFailure::Malformed);
	joiner.Clear();

	Inject(joiner, Begin(0, 0, 0, 0, 0, 2));
	Inject(joiner, End(0, Crc32(Bytes{})));
	CHECK(joiner.Count(EK::SyncFailed) == 1 && joiner.Events[0].Failure == SyncFailure::MissingChunk);
	joiner.Clear();

	Inject(joiner, Begin(0, 0, 1, 1, static_cast<uint32_t>(one.size()), 2));
	Inject(joiner, SettingsPart(0, Bytes{ 1, 2 }));
	Inject(joiner, Chunk(0, one));
	Inject(joiner, SettingsPart(1, Bytes(1, 3)));
	CHECK(joiner.Count(EK::SyncFailed) == 1 && joiner.Events[0].Failure == SyncFailure::Malformed);
	joiner.Clear();

	const uint64_t malformed = joiner.Router.Stats(WORLD_ID).DroppedMalformed;
	Inject(joiner, Begin(0, 0, 0, 0, 0, static_cast<uint32_t>(rig.Rp.MaxWorldSettingsBytes + 1)));
	CHECK(joiner.Count(EK::SyncFailed) == 1 && joiner.Events[0].Failure == SyncFailure::Malformed);
	CHECK(joiner.Router.Stats(WORLD_ID).DroppedMalformed == malformed + 1);
	joiner.Clear();

	CHECK(!DispatchTo(*rig.Host, 1, SettingsPart(0, Bytes{ 1, 2 })));

	Inject(joiner, Begin(0, 0, 0, 0, 0, 2));
	Inject(joiner, SettingsPart(0, Bytes{ 7, 8 }));
	Inject(joiner, End(0, Crc32(Bytes{ 7, 8 })));
	CHECK(Ready(joiner) && joiner.Count(EK::Synced) == 1 && joiner.Events[0].Initial == Bytes({ 7, 8 }));
}

TEST(LateJoinSetStateReplacesTheSnapshotBytes)
{
	LogCapture log;
	Rig rig;
	Node& early = rig.Join("A");
	CHECK(rig.RunUntil([&] { return Ready(early); }));
	const NetId id = rig.Host->Rep.Spawn(7, HOST_SLOT, Bytes(1, 1));
	rig.Run(50);
	early.Clear();
	CHECK(rig.Host->Rep.SetState(id, Bytes{ 2, 2 }));
	rig.Run(50);
	CHECK(early.Count(EK::StateChanged) == 0);

	Node& late = rig.Join("B");
	CHECK(rig.RunUntil([&] { return Ready(late); }));
	CHECK(late.Find(EK::Spawned, id) != nullptr && late.Find(EK::Spawned, id)->Initial == Bytes({ 2, 2 }));
	CHECK(rig.Host->Count(EK::StateChanged) == 0);
	CHECK(log.Errors() == 0 && log.Warnings() == 0);
}

TEST(LateJoinSetStateDuringASnapshotReachesTheJoinerAfterIt)
{
	LogCapture log;
	Rig rig(false, MakeParams(200, 300));
	const std::vector<NetId> ids = SpawnMany(rig, 40);
	Node& joiner = rig.Join("A");
	CHECK(rig.RunUntil([&] { return rig.Host->Rep.QueuedBytes(1) > 0; }, 1000));
	CHECK(rig.Host->Rep.SetState(ids[39], Bytes{ 8, 8 }));
	const size_t queued = rig.Host->Rep.QueuedBytes(1);
	CHECK(rig.Host->Rep.SetState(ids[39], Bytes{ 9, 9, 9 }));
	CHECK(rig.Host->Rep.QueuedBytes(1) == queued + 1);
	CHECK(rig.RunUntil([&] { return Ready(joiner) && joiner.Count(EK::StateChanged) == 1; }));
	CHECK(joiner.Find(EK::Spawned, ids[39])->Initial == InitialFor(39));
	const Replicator::Event* change = joiner.Find(EK::StateChanged, ids[39]);
	CHECK(change != nullptr && change->Initial == Bytes({ 9, 9, 9 }) && change->ObjectKind == 10 + 39 % 4);
	CHECK(joiner.Events.back().Type == EK::StateChanged);
}

TEST(LateJoinAClientOwnerSetsStateThroughTheHost)
{
	LogCapture log;
	ReplicationParams rp = MakeParams();
	rp.BroadcastState = true;
	Rig rig(false, rp);
	Node& owner = rig.Join("A");
	Node& other = rig.Join("B");
	CHECK(rig.RunUntil([&] { return Ready(owner) && Ready(other); }));
	const NetId mine = rig.Host->Rep.Spawn(3, 1, Bytes(1, 1));
	const NetId hosts = rig.Host->Rep.Spawn(4, HOST_SLOT, Bytes(1, 1));
	CHECK(rig.RunUntil([&] { return owner.Rep.Owns(mine) && other.Rep.OwnerOf(mine) == 1; }));

	CHECK(owner.Rep.SetState(mine, Bytes{ 5, 6 }));
	CHECK(!owner.Rep.SetState(hosts, Bytes{ 5, 6 }));
	CHECK(!other.Rep.SetState(mine, Bytes(1, 7)));
	CHECK(rig.RunUntil([&] { return other.Count(EK::StateChanged) == 1; }));
	rig.Run(50);
	CHECK(rig.Host->Count(EK::StateChanged) == 1 && rig.Host->Find(EK::StateChanged, mine)->Initial == Bytes({ 5, 6 }));
	CHECK(rig.Host->Find(EK::StateChanged, mine)->Owner == 1);
	CHECK(other.Find(EK::StateChanged, mine)->Initial == Bytes({ 5, 6 }));
	CHECK(owner.Count(EK::StateChanged) == 0);

	CHECK(rig.Host->Rep.SetState(hosts, Bytes(1, 8)));
	CHECK(rig.RunUntil([&] { return owner.Count(EK::StateChanged) == 1 && other.Count(EK::StateChanged) == 2; }));

	Node& late = rig.Join("C");
	CHECK(rig.RunUntil([&] { return Ready(late); }));
	CHECK(late.Find(EK::Spawned, mine)->Initial == Bytes({ 5, 6 }) && late.Find(EK::Spawned, hosts)->Initial == Bytes(1, 8));
	CHECK(log.Errors() == 0 && log.Warnings() == 2);
}

TEST(LateJoinAStaleOrForeignStateIsDroppedOnTheHost)
{
	LogCapture log;
	Rig rig;
	Node& a = rig.Join("A");
	CHECK(rig.RunUntil([&] { return Ready(a); }));
	const NetId id = rig.Host->Rep.Spawn(3, 1, Bytes(1, 1));
	rig.Run(50);
	const auto state = [&](NetId target, uint8_t gen)
	{
		ByteWriter w;
		w.U8(5);
		w.U16(target);
		w.U8(gen);
		w.U8(42);
		return w.Data();
	};
	CHECK(DispatchTo(*rig.Host, 1, state(id, 1)));
	CHECK(DispatchTo(*rig.Host, 2, state(id, 0)));
	CHECK(DispatchTo(*rig.Host, 1, state(999, 0)));
	CHECK(rig.Host->Rep.DroppedStaleOwner() == 1 && rig.Host->Rep.DroppedNotOwner() == 1 && rig.Host->Rep.DroppedUnknown() == 1);
	const uint64_t before = rig.Host->Router.Stats(WORLD_ID).DroppedMalformed;
	CHECK(!DispatchTo(*rig.Host, 1, Bytes{ 5, 0 }));
	CHECK(!DispatchTo(*rig.Host, 1, state(0, 0)));
	CHECK(rig.Host->Router.Stats(WORLD_ID).DroppedMalformed == before + 2);
	rig.Host->Drain();
	CHECK(rig.Host->Count(EK::StateChanged) == 0);
	CHECK(DispatchTo(*rig.Host, 1, state(id, 0)));
	rig.Host->Drain();
	CHECK(rig.Host->Count(EK::StateChanged) == 1);
}

namespace
{

	struct Delta
	{
		static constexpr uint8_t Id = GAME_ID;
		static constexpr Direction Dir = Direction::ToClients;
		static constexpr Delivery Send = Delivery::Reliable;

		NetId Target = NO_NET_ID;

		void Write(ByteWriter& w) const { w.U16(Target); }

		bool Read(ByteReader& r)
		{
			Target = r.U16();
			return r.Ok();
		}
	};

	struct Game
	{
		explicit Game(Node& node) : Self(node)
		{
			node.Router.On<Delta>([this](int, const Delta& delta) { Deltas.emplace_back(delta.Target, Entities.contains(delta.Target)); });
		}

		void Replay()
		{
			for (const Replicator::Event& e : Self.Events)
			{
				if (e.Type == EK::Spawned)
				{
					Entities.insert(e.Id);
				}
				else if (e.Type == EK::Ordered)
				{
					CHECK(e.Owner == HOST_SLOT);
					Self.Router.Dispatch(HOST_SLOT, e.Initial, false);
				}
			}
		}

		Node& Self;
		std::set<NetId> Entities;
		std::vector<std::pair<NetId, bool>> Deltas;
	};

}

TEST(LateJoinOrderedMessagesReachTheGameAfterTheSnapshotEvents)
{
	LogCapture log;
	Rig rig(false, MakeParams(200, 300));
	const std::vector<NetId> ids = SpawnMany(rig, 40);
	Node& ready = rig.Join("A");
	CHECK(rig.RunUntil([&] { return Ready(ready) && rig.Host->Rep.SlotSyncState(1) == SyncState::Ready; }));
	ready.Clear();
	Node& joiner = rig.Join("B");
	CHECK(rig.RunUntil([&] { return rig.Host->Rep.QueuedBytes(2) > 0; }, 1000));
	const NetId late = rig.Host->Rep.Spawn(99);
	CHECK(rig.Host->Rep.BroadcastOrdered(Delta{ late }) == 2);
	CHECK(rig.Host->Rep.SendOrdered(2, Delta{ ids[0] }));
	CHECK(rig.Host->Router.Stats(GAME_ID).Sent == 2);
	CHECK(rig.RunUntil([&] { return Ready(joiner) && joiner.Count(EK::Ordered) == 2 && ready.Count(EK::Ordered) == 1; }));

	Game a(ready);
	Game b(joiner);
	a.Replay();
	b.Replay();
	CHECK(a.Deltas == (std::vector<std::pair<NetId, bool>>{ { late, true } }));
	CHECK(b.Deltas == (std::vector<std::pair<NetId, bool>>{ { late, true }, { ids[0], true } }));
	CHECK(joiner.Events[0].Type == EK::Synced && joiner.Events.back().Type == EK::Ordered);
	CHECK(log.Errors() == 0 && log.Warnings() == 0);
}

TEST(LateJoinOrderedMessagesAreCheckedOnBothSides)
{
	LogCapture log;
	Rig rig;
	Node& joiner = rig.Join("A");
	CHECK(rig.RunUntil([&] { return Ready(joiner) && rig.Host->Rep.SlotSyncState(1) == SyncState::Ready; }));
	joiner.Clear();

	CHECK(!rig.Host->Rep.SendOrdered(1, Bytes{ 0xE7, 1 }));
	CHECK(!rig.Host->Rep.SendOrdered(1, Bytes{ 0xF5, 1 }));
	CHECK(!rig.Host->Rep.SendOrdered(1, Bytes{}));
	CHECK(!joiner.Rep.SendOrdered(0, Bytes{ GAME_ID, 1 }));
	CHECK(!rig.Host->Rep.SendOrdered(3, Bytes{ GAME_ID, 1 }));
	CHECK(log.Errors() == 4);
	CHECK(rig.Host->Rep.SendOrdered(1, Bytes{ 0xE8, 1 }));
	CHECK(rig.Host->Rep.SendOrdered(1, Bytes{ 0xDF, 1 }));
	CHECK(rig.Host->Rep.BroadcastOrdered(Bytes{ GAME_ID, 1 }, 1) == 0);
	rig.Run(50);
	CHECK(joiner.Count(EK::Ordered) == 2 && joiner.Events[0].Initial == Bytes({ 0xE8, 1 }) && joiner.Events[1].Initial == Bytes({ 0xDF, 1 }));

	const uint64_t malformed = joiner.Router.Stats(WORLD_ID).DroppedMalformed;
	CHECK(!DispatchTo(joiner, 0, Bytes(1, 6)));
	CHECK(!DispatchTo(joiner, 0, Bytes{ 6, 0xE2 }));
	CHECK(!DispatchTo(joiner, 0, Bytes{ 6, 0xF0 }));
	CHECK(!DispatchTo(*rig.Host, 1, Bytes{ 6, GAME_ID }));
	CHECK(joiner.Router.Stats(WORLD_ID).DroppedMalformed == malformed + 3);

	joiner.Clear();
	Inject(joiner, Begin(0, 0, 0, 0, 0, 2));
	Inject(joiner, End(0, 0));
	CHECK(joiner.Rep.GetSyncState() == SyncState::Idle);
	Inject(joiner, Bytes{ 6, GAME_ID, 1 });
	CHECK(joiner.Count(EK::Ordered) == 0 && joiner.Rep.DroppedOrdered() == 1);
	Inject(joiner, Bytes{ 5, 0, 1, 0, 7 });
	CHECK(joiner.Count(EK::StateChanged) == 0);
}

TEST(LateJoinAHostCannotSetTheStateOfAClientOwnedObject)
{
	LogCapture log;
	ReplicationParams rp = MakeParams();
	rp.BroadcastState = true;
	Rig rig(false, rp);
	Node& owner = rig.Join("A");
	CHECK(rig.RunUntil([&] { return Ready(owner); }));
	const NetId id = rig.Host->Rep.Spawn(3, HOST_SLOT, Bytes(1, 1));
	CHECK(rig.Host->Rep.SetState(id, Bytes(1, 2)));
	rig.Run(50);
	owner.Rep.RequestOwnership(id);
	CHECK(rig.RunUntil([&] { return owner.Rep.Owns(id); }));
	CHECK(owner.Count(EK::StateChanged) == 1);
	CHECK(!rig.Host->Rep.SetState(id, Bytes(1, 3)));
	CHECK(log.Warnings() == 1);
	CHECK(owner.Rep.SetState(id, Bytes(1, 4)));
	rig.Run(50);
	const Replicator::Event* change = rig.Host->Find(EK::StateChanged, id);
	CHECK(change != nullptr && change->Initial == Bytes(1, 4) && owner.Count(EK::StateChanged) == 1);
}

TEST(LateJoinSettingsNeedingMoreThan65535PiecesUseLargerPieces)
{
	LogCapture log;
	ReplicationParams rp = MakeParams(1);
	rp.WriteWorldSettings = [](ByteWriter& w)
	{
		for (const uint8_t b : BigSettings(70000))
		{
			w.U8(b);
		}
	};
	Rig rig(false, rp);
	Node& joiner = rig.Join("A");
	CHECK(rig.RunUntil([&] { return Ready(joiner); }));
	CHECK(!joiner.Events.empty() && joiner.Events[0].Type == EK::Synced && joiner.Events[0].Initial == BigSettings(70000));
	CHECK(log.Errors() == 0);
}
