#include "DingoNet/Replication.h"

#include "Internal/Log.h"

#include <algorithm>
#include <cmath>

namespace Dingo::Net
{

	namespace
	{

		constexpr double k_BucketMs = 250.0;
		constexpr int64_t k_BucketCount = 8;
		constexpr int64_t k_MaxSlewMs = 2;
		constexpr size_t k_MaxEntryBytes = 255;
		constexpr size_t k_BatchHeaderBytes = 6;
		constexpr size_t k_EntryOverheadBytes = 4;

		constexpr int64_t k_MaxJumpMs = 5000;
		constexpr int64_t k_MaxAheadMs = 1000;
		constexpr int k_ResetAfterRejects = 32;
		constexpr size_t k_MaxQueuedTracks = 4096;

		uint32_t ToMs(double seconds)
		{
			if (!std::isfinite(seconds))
			{
				return 0;
			}
			return static_cast<uint32_t>((std::clamp)(seconds * 1000.0, 0.0, 4294967295.0));
		}

		void Fnv(uint32_t& hash, uint32_t value, int bytes)
		{
			for (int i = 0; i < bytes; i++)
			{
				hash ^= (value >> (8 * i)) & 0xFFu;
				hash *= 16777619u;
			}
		}

		void PutRaw(ByteWriter& writer, std::span<const uint8_t> data)
		{
			for (const uint8_t byte : data)
			{
				writer.U8(byte);
			}
		}

	}

	uint32_t WithReplication(uint32_t contentHash, const ReplicationParams& params)
	{
		uint32_t hash = 2166136261u;
		Fnv(hash, contentHash, 4);
		Fnv(hash, k_ReplicationProtocol, 2);
		Fnv(hash, params.FirstMessageId, 1);
		return hash;
	}

	Replicator::Replicator(Session& session, ReplicationParams params) : m_Session(session), m_Params(std::move(params)) {}

	Replicator::~Replicator()
	{
		if (m_Router)
		{
			for (int i = 0; i < MsgCount; i++)
			{
				m_Router->Remove(IdOf(static_cast<Msg>(i)));
			}
		}
	}

	bool Replicator::Register(MessageRouter& router)
	{
		if (m_Params.FirstMessageId > 0xE8)
		{
			Internal::LogError("replication: FirstMessageId 0x{:02X} leaves no room for eight ids below the session's range (the limit is 0xE8)",
				m_Params.FirstMessageId);
			return false;
		}
		for (int i = 0; i < MsgCount; i++)
		{
			if (router.Registered(IdOf(static_cast<Msg>(i))))
			{
				Internal::LogError("replication: message id 0x{:02X} is already registered as {}; replication not registered", IdOf(static_cast<Msg>(i)),
					router.NameOf(IdOf(static_cast<Msg>(i))));
				return false;
			}
		}
		bool ok = true;
		ok &= router.OnRaw(IdOf(MsgSpawn), Direction::ToClients, "Spawn", [this](int, std::span<const uint8_t> body) { return OnSpawn(body); });
		ok &= router.OnRaw(IdOf(MsgDespawn), Direction::ToClients, "Despawn", [this](int, std::span<const uint8_t> body) { return OnDespawn(body); });
		ok &= router.OnRaw(IdOf(MsgRequestOwnership), Direction::ToHost, "RequestOwnership",
			[this](int slot, std::span<const uint8_t> body) { return OnRequest(slot, body); });
		ok &= router.OnRaw(IdOf(MsgOwnerChanged), Direction::ToClients, "OwnerChanged", [this](int, std::span<const uint8_t> body) { return OnOwnerChanged(body); });
		ok &= router.OnRaw(IdOf(MsgOwnershipDenied), Direction::ToClients, "OwnershipDenied", [this](int, std::span<const uint8_t> body) { return OnDenied(body); });
		ok &= router.OnRaw(IdOf(MsgReleaseOwnership), Direction::ToHost, "ReleaseOwnership",
			[this](int slot, std::span<const uint8_t> body) { return OnRelease(slot, body); });
		ok &= router.OnRaw(IdOf(MsgTrackBatch), Direction::Both, "TrackBatch",
			[this](int slot, std::span<const uint8_t> body) { return OnTrackBatch(slot, body); });
		if (ok)
		{
			m_Router = &router;
		}
		return ok;
	}

	void Replicator::Poll()
	{
		if (!m_Session.Active() || !m_Session.Connected())
		{
			if (m_Seen)
			{
				ClearAll();
				m_Seen = false;
			}
			return;
		}
		const uint32_t serial = m_Session.SeatSerial(m_Session.LocalSlot());
		const uint8_t epoch = m_Session.GetEpoch();
		if (!m_Seen || serial != m_LocalSerial || epoch != m_Epoch)
		{
			ClearAll();
			m_Seen = true;
			m_LocalSerial = serial;
			m_Epoch = epoch;
			for (int slot = 0; slot < MAX_SESSION_SLOTS; slot++)
			{
				m_SlotSerial[static_cast<size_t>(slot)] = m_Session.SeatSerial(slot);
				m_SlotTaken[static_cast<size_t>(slot)] = m_Session.SlotTaken(slot);
				m_Clocks[static_cast<size_t>(slot)] = {};
			}
			return;
		}
		if (!m_Session.IsHost())
		{
			return;
		}
		for (int slot = 1; slot < m_Session.MaxSlots(); slot++)
		{
			const size_t i = static_cast<size_t>(slot);
			const uint32_t slotSerial = m_Session.SeatSerial(slot);
			const bool taken = m_Session.SlotTaken(slot);
			const bool replaced = slotSerial != m_SlotSerial[i];
			if (replaced || (m_SlotTaken[i] && !taken))
			{
				m_SlotSerial[i] = slotSerial;
				m_SlotTaken[i] = taken;
				if (replaced)
				{
					m_Clocks[i] = {};
				}
				Reclaim(slot);
			}
		}
	}

	void Replicator::ClearAll()
	{
		m_Objects.clear();
		m_Free.clear();
		m_NextId = 1;
		m_Pending.clear();
		m_Tracks.clear();
		m_Relay.clear();
		m_HasHostMs = false;
	}

	void Replicator::Reclaim(int slot)
	{
		std::erase_if(m_Relay, [slot](const RelayBatch& batch) { return batch.Source == slot; });
		for (auto& [id, object] : m_Objects)
		{
			if (object.Owner != slot)
			{
				continue;
			}
			SetOwner(id, object, HOST_SLOT, slot);
			PushEvent(Event::Kind::Reclaimed, id, object);
		}
	}

	bool Replicator::HasRemotePeers() const
	{
		return !m_Session.IsHost() || m_Session.SeatedCount() > 1;
	}

	std::vector<uint8_t> Replicator::Header(Msg message) const
	{
		return { IdOf(message) };
	}

	void Replicator::SendTo(int slot, const std::vector<uint8_t>& bytes, Msg message)
	{
		if (m_Session.Send(slot, bytes, Delivery::Reliable) && m_Router)
		{
			m_Router->NoteSent(IdOf(message), bytes.size());
		}
	}

	void Replicator::SendAll(const std::vector<uint8_t>& bytes, Msg message, Delivery delivery, int exceptSlot)
	{
		if (!HasRemotePeers())
		{
			return;
		}
		if (m_Session.Broadcast(bytes, delivery, exceptSlot) > 0 && m_Router)
		{
			m_Router->NoteSent(IdOf(message), bytes.size());
		}
	}

	std::vector<uint8_t> Replicator::OwnerBody(Msg message, NetId id, const Object& object) const
	{
		ByteWriter writer;
		writer.U8(IdOf(message));
		writer.U16(id);
		writer.U8(static_cast<uint8_t>(object.Owner));
		writer.U8(object.Gen);
		return writer.Data();
	}

	void Replicator::PushEvent(Event::Kind type, NetId id, const Object& object, std::vector<uint8_t> initial)
	{
		Event event;
		event.Type = type;
		event.Id = id;
		event.ObjectKind = object.Kind;
		event.Owner = object.Owner;
		event.Initial = std::move(initial);
		m_Events.push_back(std::move(event));
	}

	NetId Replicator::Spawn(uint16_t kind, int owner, std::span<const uint8_t> initial)
	{
		Poll();
		if (!m_Session.Connected())
		{
			Internal::LogError("replication: Spawn with no active session");
			return NO_NET_ID;
		}
		if (!m_Session.IsHost())
		{
			Internal::LogError("replication: only the host spawns; Spawn on a client ignored");
			return NO_NET_ID;
		}
		if (owner != HOST_SLOT && !m_Session.SlotTaken(owner))
		{
			Internal::LogError("replication: Spawn for owner {}, which holds no seat", owner);
			return NO_NET_ID;
		}
		const double now = m_Session.Now();
		NetId id = NO_NET_ID;
		if (!m_Free.empty() && m_Free.front().second <= now)
		{
			id = m_Free.front().first;
			m_Free.pop_front();
		}
		else if (m_NextId <= 0xFFFFu)
		{
			id = static_cast<NetId>(m_NextId++);
		}
		else
		{
			Internal::LogError("replication: out of NetIds (every id is in use or waiting out its reuse delay)");
			return NO_NET_ID;
		}

		Object object;
		object.Kind = kind;
		object.Owner = owner;
		object.LastChange = now;
		m_Objects[id] = object;

		ByteWriter writer;
		writer.U8(IdOf(MsgSpawn));
		writer.U16(id);
		writer.U16(kind);
		writer.U8(static_cast<uint8_t>(owner));
		writer.U8(object.Gen);
		PutRaw(writer, initial);
		SendAll(writer.Data(), MsgSpawn, Delivery::Reliable);
		PushEvent(Event::Kind::Spawned, id, object, std::vector<uint8_t>(initial.begin(), initial.end()));
		return id;
	}

	void Replicator::Despawn(NetId id)
	{
		Poll();
		if (!m_Session.Connected() || !m_Session.IsHost())
		{
			Internal::LogError("replication: only the host despawns; Despawn({}) ignored", id);
			return;
		}
		const auto it = m_Objects.find(id);
		if (it == m_Objects.end())
		{
			Internal::LogWarn("replication: Despawn of unknown id {}", id);
			return;
		}
		const Object object = it->second;
		m_Objects.erase(it);
		m_Free.emplace_back(id, m_Session.Now() + m_Params.ReuseDelay);
		ByteWriter writer;
		writer.U8(IdOf(MsgDespawn));
		writer.U16(id);
		SendAll(writer.Data(), MsgDespawn, Delivery::Reliable);
		PushEvent(Event::Kind::Despawned, id, object);
	}

	void Replicator::RequestOwnership(NetId id)
	{
		Poll();
		if (!m_Session.Connected())
		{
			return;
		}
		const auto it = m_Objects.find(id);
		if (it == m_Objects.end())
		{
			Internal::LogWarn("replication: RequestOwnership of unknown id {}", id);
			return;
		}
		if (m_Session.IsHost())
		{
			Decide(HOST_SLOT, id);
			return;
		}
		if (it->second.Owner == m_Session.LocalSlot() || m_Pending.contains(id))
		{
			return;
		}
		ByteWriter writer;
		writer.U8(IdOf(MsgRequestOwnership));
		writer.U16(id);
		writer.U8(it->second.Gen);
		if (m_Session.Send(HOST_SLOT, writer.Data(), Delivery::Reliable))
		{
			m_Pending.insert(id);
			if (m_Router)
			{
				m_Router->NoteSent(IdOf(MsgRequestOwnership), writer.Size());
			}
		}
	}

	void Replicator::ReleaseOwnership(NetId id)
	{
		Poll();
		const auto it = m_Objects.find(id);
		if (!m_Session.Connected() || it == m_Objects.end())
		{
			return;
		}
		Object& object = it->second;
		if (object.Owner != m_Session.LocalSlot() || object.Owner == HOST_SLOT || object.Releasing)
		{
			return;
		}
		ByteWriter writer;
		writer.U8(IdOf(MsgReleaseOwnership));
		writer.U16(id);
		writer.U8(object.Gen);
		if (m_Session.Send(HOST_SLOT, writer.Data(), Delivery::Reliable))
		{
			object.Releasing = true;
			if (m_Router)
			{
				m_Router->NoteSent(IdOf(MsgReleaseOwnership), writer.Size());
			}
		}
	}

	void Replicator::Decide(int slot, NetId id)
	{
		const auto it = m_Objects.find(id);
		if (it == m_Objects.end())
		{
			return;
		}
		Object& object = it->second;
		if (object.Owner == slot)
		{
			if (slot != HOST_SLOT)
			{
				SendTo(slot, OwnerBody(MsgOwnerChanged, id, object), MsgOwnerChanged);
			}
			return;
		}
		bool grant = object.Owner == HOST_SLOT;
		if (!grant)
		{
			grant = m_Params.AllowTransfer ? m_Params.AllowTransfer(slot, id, object.Owner) : m_Session.Now() - object.LastChange >= m_Params.MinHold;
		}
		if (grant)
		{
			SetOwner(id, object, slot);
		}
		else if (slot == HOST_SLOT)
		{
			PushEvent(Event::Kind::OwnershipDenied, id, object);
		}
		else
		{
			SendTo(slot, OwnerBody(MsgOwnershipDenied, id, object), MsgOwnershipDenied);
		}
	}

	void Replicator::SetOwner(NetId id, Object& object, int owner, int exceptSlot)
	{
		object.Owner = owner;
		object.Gen = static_cast<uint8_t>(object.Gen + 1);
		object.LastChange = m_Session.Now();
		object.Releasing = false;
		SendAll(OwnerBody(MsgOwnerChanged, id, object), MsgOwnerChanged, Delivery::Reliable, exceptSlot);
		PushEvent(Event::Kind::OwnerChanged, id, object);
	}

	int Replicator::OwnerOf(NetId id) const
	{
		const auto it = m_Objects.find(id);
		return it == m_Objects.end() ? -1 : it->second.Owner;
	}

	bool Replicator::Owns(NetId id) const
	{
		const auto it = m_Objects.find(id);
		return it != m_Objects.end() && m_Session.Connected() && it->second.Owner == m_Session.LocalSlot() && !it->second.Releasing;
	}

	bool Replicator::ShouldApply(NetId id) const
	{
		const auto it = m_Objects.find(id);
		return it != m_Objects.end() && m_Session.Connected() && it->second.Owner != m_Session.LocalSlot();
	}

	bool Replicator::OnSpawn(std::span<const uint8_t> body)
	{
		Poll();
		ByteReader reader(body);
		const NetId id = reader.U16();
		const uint16_t kind = reader.U16();
		const uint8_t owner = reader.U8();
		const uint8_t gen = reader.U8();
		if (!reader.Ok() || id == NO_NET_ID || owner >= m_Session.MaxSlots())
		{
			return false;
		}
		const std::span<const uint8_t> initial = body.subspan(body.size() - reader.Remaining());
		if (m_Objects.contains(id))
		{
			Internal::LogWarn("replication: Spawn of id {}, which already exists; replaced", id);
		}
		Object object;
		object.Kind = kind;
		object.Owner = owner;
		object.Gen = gen;
		object.LastChange = m_Session.Now();
		m_Objects[id] = object;
		m_Pending.erase(id);
		PushEvent(Event::Kind::Spawned, id, object, std::vector<uint8_t>(initial.begin(), initial.end()));
		return true;
	}

	bool Replicator::OnDespawn(std::span<const uint8_t> body)
	{
		Poll();
		ByteReader reader(body);
		const NetId id = reader.U16();
		if (!reader.Ok() || reader.Remaining() != 0 || id == NO_NET_ID)
		{
			return false;
		}
		const auto it = m_Objects.find(id);
		if (it == m_Objects.end())
		{
			Internal::LogWarn("replication: Despawn of unknown id {}", id);
			return true;
		}
		const Object object = it->second;
		m_Objects.erase(it);
		m_Pending.erase(id);
		PushEvent(Event::Kind::Despawned, id, object);
		return true;
	}

	bool Replicator::OnRequest(int slot, std::span<const uint8_t> body)
	{
		Poll();
		ByteReader reader(body);
		const NetId id = reader.U16();
		reader.U8();
		if (!reader.Ok() || reader.Remaining() != 0 || id == NO_NET_ID)
		{
			return false;
		}
		if (slot > HOST_SLOT)
		{
			Decide(slot, id);
		}
		return true;
	}

	bool Replicator::OnOwnerChanged(std::span<const uint8_t> body)
	{
		Poll();
		ByteReader reader(body);
		const NetId id = reader.U16();
		const uint8_t owner = reader.U8();
		const uint8_t gen = reader.U8();
		if (!reader.Ok() || reader.Remaining() != 0 || id == NO_NET_ID || owner >= m_Session.MaxSlots())
		{
			return false;
		}
		const auto it = m_Objects.find(id);
		if (it == m_Objects.end())
		{
			Internal::LogWarn("replication: OwnerChanged for unknown id {}", id);
			return true;
		}
		Object& object = it->second;
		m_Pending.erase(id);
		const bool same = object.Owner == owner && object.Gen == gen;
		object.Owner = owner;
		object.Gen = gen;
		object.Releasing = false;
		if (!same)
		{
			object.LastChange = m_Session.Now();
			PushEvent(Event::Kind::OwnerChanged, id, object);
		}
		return true;
	}

	bool Replicator::OnDenied(std::span<const uint8_t> body)
	{
		Poll();
		ByteReader reader(body);
		const NetId id = reader.U16();
		const uint8_t owner = reader.U8();
		const uint8_t gen = reader.U8();
		if (!reader.Ok() || reader.Remaining() != 0 || id == NO_NET_ID || owner >= m_Session.MaxSlots())
		{
			return false;
		}
		const auto it = m_Objects.find(id);
		if (it == m_Objects.end())
		{
			return true;
		}
		Object& object = it->second;
		m_Pending.erase(id);
		object.Owner = owner;
		object.Gen = gen;
		PushEvent(Event::Kind::OwnershipDenied, id, object);
		return true;
	}

	bool Replicator::OnRelease(int slot, std::span<const uint8_t> body)
	{
		Poll();
		ByteReader reader(body);
		const NetId id = reader.U16();
		const uint8_t gen = reader.U8();
		if (!reader.Ok() || reader.Remaining() != 0 || id == NO_NET_ID)
		{
			return false;
		}
		const auto it = m_Objects.find(id);
		if (slot > HOST_SLOT && it != m_Objects.end() && it->second.Owner == slot && it->second.Gen == gen)
		{
			SetOwner(id, it->second, HOST_SLOT);
		}
		return true;
	}

	std::optional<int64_t> Replicator::Restamp(int slot, uint32_t senderMs, int64_t recvMs)
	{
		SlotClock& clock = m_Clocks[static_cast<size_t>(slot)];
		if (clock.HasLastSender && static_cast<int32_t>(senderMs - clock.LastSender) < 0)
		{
			m_DroppedReordered++;
			return std::nullopt;
		}
		const int32_t sample = static_cast<int32_t>(static_cast<uint32_t>(recvMs) - senderMs);
		if (clock.HasApplied && std::abs(static_cast<int64_t>(sample) - clock.Applied) > k_MaxJumpMs)
		{
			m_DroppedTimestamps++;
			if (++clock.RejectStreak >= k_ResetAfterRejects)
			{
				clock = {};
			}
			return std::nullopt;
		}
		clock.RejectStreak = 0;
		clock.HasLastSender = true;
		clock.LastSender = senderMs;
		const int64_t sender = recvMs - sample;
		const int64_t bucket = recvMs / static_cast<int64_t>(k_BucketMs);
		if (clock.Buckets.empty() || clock.Buckets.back().first != bucket)
		{
			clock.Buckets.emplace_back(bucket, sample);
		}
		else
		{
			clock.Buckets.back().second = (std::min<int64_t>)(clock.Buckets.back().second, sample);
		}
		while (clock.Buckets.front().first <= bucket - k_BucketCount)
		{
			clock.Buckets.pop_front();
		}
		int64_t estimate = sample;
		for (const auto& entry : clock.Buckets)
		{
			estimate = (std::min)(estimate, entry.second);
		}
		if (!clock.HasApplied)
		{
			clock.Applied = sample;
			clock.HasApplied = true;
		}
		else
		{
			clock.Applied += (std::clamp)(estimate - clock.Applied, -k_MaxSlewMs, k_MaxSlewMs);
		}
		int64_t stamped = (std::min)(sender + clock.Applied, recvMs + k_MaxAheadMs);
		if (clock.HasLast)
		{
			stamped = (std::max)(stamped, clock.Last);
		}
		clock.Last = stamped;
		clock.HasLast = true;
		return stamped;
	}

	int64_t Replicator::UnwrapHostMs(uint32_t ms)
	{
		if (!m_HasHostMs)
		{
			m_HasHostMs = true;
			m_HostMs = ms;
			return m_HostMs;
		}
		const int64_t value = m_HostMs + static_cast<int32_t>(ms - static_cast<uint32_t>(m_HostMs));
		m_HostMs = (std::max)(m_HostMs, value);
		return value;
	}

	void Replicator::QueueTrack(NetId id, int owner, int64_t timeMs, const std::vector<uint8_t>& data)
	{
		if (m_Tracks.size() >= k_MaxQueuedTracks)
		{
			const size_t drop = k_MaxQueuedTracks / 4;
			m_Tracks.erase(m_Tracks.begin(), m_Tracks.begin() + static_cast<std::ptrdiff_t>(drop));
			m_TracksOverflowed += drop;
		}
		TrackEntry entry;
		entry.Id = id;
		entry.Owner = owner;
		entry.Time = static_cast<double>(timeMs) / 1000.0;
		entry.Data = data;
		m_Tracks.push_back(std::move(entry));
	}

	bool Replicator::OnTrackBatch(int slot, std::span<const uint8_t> body)
	{
		Poll();
		ByteReader reader(body);
		const uint32_t senderMs = reader.U32();
		const uint8_t count = reader.U8();
		std::vector<WireEntry> entries;
		entries.reserve(count);
		for (uint8_t i = 0; i < count && reader.Ok(); i++)
		{
			WireEntry entry;
			entry.Id = reader.U16();
			entry.Gen = reader.U8();
			const uint8_t length = reader.U8();
			entry.Data.reserve(length);
			for (uint8_t b = 0; b < length && reader.Ok(); b++)
			{
				entry.Data.push_back(reader.U8());
			}
			entries.push_back(std::move(entry));
		}
		if (!reader.Ok() || reader.Remaining() != 0)
		{
			return false;
		}

		if (m_Session.IsHost())
		{
			if (slot <= HOST_SLOT || slot >= m_Session.MaxSlots())
			{
				return true;
			}
			const int64_t recvMs = static_cast<int64_t>(std::floor(m_Session.Now() * 1000.0));
			const std::optional<int64_t> restamped = Restamp(slot, senderMs, recvMs);
			if (!restamped)
			{
				return true;
			}
			const int64_t stamped = *restamped;
			RelayBatch relay;
			relay.Source = slot;
			relay.TimeMs = stamped;
			for (WireEntry& entry : entries)
			{
				const auto it = m_Objects.find(entry.Id);
				if (it == m_Objects.end())
				{
					m_DroppedUnknown++;
				}
				else if (it->second.Gen != entry.Gen)
				{
					m_DroppedStaleOwner++;
				}
				else if (it->second.Owner != slot)
				{
					m_DroppedNotOwner++;
				}
				else
				{
					QueueTrack(entry.Id, slot, stamped, entry.Data);
					relay.Entries.push_back(std::move(entry));
				}
			}
			if (!relay.Entries.empty())
			{
				m_Relay.push_back(std::move(relay));
			}
			return true;
		}

		const int64_t hostMs = UnwrapHostMs(senderMs);
		for (WireEntry& entry : entries)
		{
			const auto it = m_Objects.find(entry.Id);
			if (it == m_Objects.end())
			{
				m_DroppedUnknown++;
			}
			else if (it->second.Gen != entry.Gen)
			{
				m_DroppedStaleOwner++;
			}
			else if (it->second.Owner == m_Session.LocalSlot() || it->second.Releasing)
			{
				m_DroppedNotOwner++;
			}
			else
			{
				QueueTrack(entry.Id, it->second.Owner, hostMs, entry.Data);
			}
		}
		return true;
	}

	void Replicator::SendBatches(uint32_t timeMs, const std::vector<OutEntry>& entries, int exceptSlot)
	{
		const size_t limit = m_Session.MaxUnreliablePayload();
		ByteWriter body;
		size_t count = 0;
		const auto flush = [&]()
		{
			if (count == 0)
			{
				return;
			}
			ByteWriter packet;
			packet.U8(IdOf(MsgTrackBatch));
			packet.U32(timeMs);
			packet.U8(static_cast<uint8_t>(count));
			PutRaw(packet, body.Data());
			SendAll(packet.Data(), MsgTrackBatch, Delivery::Unreliable, exceptSlot);
			body.Clear();
			count = 0;
		};
		for (const OutEntry& entry : entries)
		{
			const size_t size = k_EntryOverheadBytes + entry.Data.size();
			if (k_BatchHeaderBytes + size > limit)
			{
				m_SkippedEntries++;
				if (m_LoggedSkips.insert((static_cast<uint32_t>(entry.Id) << 2) | 2u).second)
				{
					Internal::LogError("replication: track of id {} ({} bytes) does not fit a packet of {}; skipped", entry.Id, entry.Data.size(), limit);
				}
				continue;
			}
			if (k_BatchHeaderBytes + body.Size() + size > limit || count == 255)
			{
				flush();
			}
			body.U16(entry.Id);
			body.U8(entry.Gen);
			body.U8(static_cast<uint8_t>(entry.Data.size()));
			PutRaw(body, entry.Data);
			count++;
		}
		flush();
	}

	void Replicator::SendTracks(double time, std::span<const std::pair<NetId, std::span<const uint8_t>>> entries)
	{
		Poll();
		if (!m_Session.Connected() || !HasRemotePeers())
		{
			return;
		}
		std::vector<OutEntry> out;
		out.reserve(entries.size());
		for (const auto& [id, data] : entries)
		{
			const auto it = m_Objects.find(id);
			const bool owned = it != m_Objects.end() && it->second.Owner == m_Session.LocalSlot() && !it->second.Releasing;
			if (!owned || data.size() > k_MaxEntryBytes)
			{
				m_SkippedEntries++;
				if (m_LoggedSkips.insert((static_cast<uint32_t>(id) << 2) | (owned ? 1u : 0u)).second)
				{
					if (!owned)
					{
						Internal::LogError("replication: track for id {}, which this peer does not own; skipped", id);
					}
					else
					{
						Internal::LogError("replication: track of id {} is {} bytes, over the {} an entry holds; skipped", id, data.size(), k_MaxEntryBytes);
					}
				}
				continue;
			}
			out.push_back({ id, it->second.Gen, data });
		}
		SendBatches(ToMs(time), out, -1);
	}

	void Replicator::Update()
	{
		Poll();
		if (!m_Session.IsHost() || m_Relay.empty())
		{
			m_Relay.clear();
			return;
		}
		std::vector<RelayBatch> batches = std::move(m_Relay);
		m_Relay.clear();
		for (const RelayBatch& batch : batches)
		{
			std::vector<OutEntry> out;
			out.reserve(batch.Entries.size());
			for (const WireEntry& entry : batch.Entries)
			{
				out.push_back({ entry.Id, entry.Gen, entry.Data });
			}
			SendBatches(static_cast<uint32_t>((std::max<int64_t>)(batch.TimeMs, 0)), out, batch.Source);
		}
	}

	std::vector<Replicator::Event> Replicator::TakeEvents()
	{
		Poll();
		return std::exchange(m_Events, {});
	}

	std::vector<TrackEntry> Replicator::TakeTracks()
	{
		Poll();
		return std::exchange(m_Tracks, {});
	}

}
