#include "DingoNet/Replication.h"

#include "Internal/Log.h"

#include <algorithm>
#include <array>
#include <cmath>

namespace Dingo::Net
{

	namespace
	{

		constexpr double k_BucketMs = 250.0;
		constexpr int64_t k_BucketCount = 8;
		constexpr int64_t k_MaxSlewMs = 2;
		constexpr size_t k_MaxEntryBytes = 255;
		constexpr size_t k_PacketHeaderBytes = 2;
		constexpr size_t k_GroupHeaderBytes = 5;
		constexpr size_t k_EntryOverheadBytes = 4;

		constexpr int64_t k_MaxJumpMs = 5000;
		constexpr int64_t k_MaxAheadMs = 1000;
		constexpr int k_ResetAfterRejects = 32;
		constexpr size_t k_MaxQueuedTracks = 4096;
		constexpr size_t k_MaxQueuedGroups = 64;

		uint32_t ToMs(double seconds)
		{
			if (!std::isfinite(seconds))
			{
				return 0;
			}
			return static_cast<uint32_t>(static_cast<uint64_t>((std::clamp)(seconds * 1000.0, 0.0, 1e15)));
		}

		constexpr size_t k_ReliableOverheadBytes = 6;
		constexpr size_t k_SnapshotEntryOverheadBytes = 264;

		size_t ReliableBudget(const Session& session)
		{
			const size_t cap = session.TransportLimits().MaxReliableBytes;
			return cap > k_ReliableOverheadBytes ? cap - k_ReliableOverheadBytes : 1;
		}

		size_t SaturatingSub(size_t value, size_t amount)
		{
			return value > amount ? value - amount : 0;
		}

		void Fnv(uint32_t& hash, uint32_t value, int bytes)
		{
			for (int i = 0; i < bytes; i++)
			{
				hash ^= (value >> (8 * i)) & 0xFFu;
				hash *= 16777619u;
			}
		}

		constexpr uint8_t k_PartBegin = 0;
		constexpr uint8_t k_PartChunk = 1;
		constexpr uint8_t k_PartEnd = 2;
		constexpr uint8_t k_PartDone = 3;
		constexpr uint8_t k_PartSettings = 4;
		constexpr uint8_t k_PartState = 5;
		constexpr uint8_t k_PartOrdered = 6;
		constexpr size_t k_OrderedHeaderBytes = 2;
		constexpr size_t k_MaxPieces = 0xFFFF;
		constexpr size_t k_MaxFrameEntryBytes = 65000;
		constexpr size_t k_MaxInitialBytes = k_MaxFrameEntryBytes;
		constexpr uint32_t k_CrcInit = 0xFFFFFFFFu;

		constexpr std::array<uint32_t, 256> k_CrcTable = []
		{
			std::array<uint32_t, 256> table{};
			for (uint32_t i = 0; i < 256; i++)
			{
				uint32_t value = i;
				for (int bit = 0; bit < 8; bit++)
				{
					value = (value & 1u) ? (0xEDB88320u ^ (value >> 1)) : (value >> 1);
				}
				table[i] = value;
			}
			return table;
		}();

		uint32_t CrcUpdate(uint32_t state, std::span<const uint8_t> data)
		{
			for (const uint8_t byte : data)
			{
				state = k_CrcTable[(state ^ byte) & 0xFFu] ^ (state >> 8);
			}
			return state;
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
		ok &= router.OnRaw(IdOf(MsgWorldState), Direction::Both, "WorldState",
			[this](int slot, std::span<const uint8_t> body) { return OnWorldState(slot, body); });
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
				ResetSync();
				m_Seen = false;
			}
			return;
		}
		const uint32_t serial = m_Session.SeatSerial(m_Session.LocalSlot());
		const uint8_t epoch = m_Session.GetEpoch();
		const bool host = m_Session.IsHost();
		const auto remember = [this]
		{
			for (int slot = 0; slot < MAX_SESSION_SLOTS; slot++)
			{
				m_SlotSerial[static_cast<size_t>(slot)] = m_Session.SeatSerial(slot);
				m_SlotTaken[static_cast<size_t>(slot)] = m_Session.SlotTaken(slot);
				m_Clocks[static_cast<size_t>(slot)] = {};
			}
		};
		if (!m_Seen || serial != m_LocalSerial)
		{
			ClearAll();
			ResetSync();
			m_Seen = true;
			m_LocalSerial = serial;
			m_Epoch = epoch;
			remember();
			if (host)
			{
				for (int slot = 1; slot < m_Session.MaxSlots(); slot++)
				{
					if (m_Session.SlotTaken(slot))
					{
						StartSync(slot);
					}
				}
			}
			else
			{
				BeginClientSync();
			}
			return;
		}
		if (epoch != m_Epoch)
		{
			ClearAll();
			m_Epoch = epoch;
			if (host)
			{
				for (int slot = 1; slot < m_Session.MaxSlots(); slot++)
				{
					const size_t i = static_cast<size_t>(slot);
					if (!m_Session.SlotTaken(slot))
					{
						FreeSlot(slot);
					}
					else if (m_Session.SeatSerial(slot) != m_SlotSerial[i] || m_SlotSync[i] != SyncState::Ready)
					{
						StartSync(slot);
					}
				}
			}
			else if (m_SyncState == SyncState::Syncing)
			{
				m_SyncProgress = m_Session.Now();
			}
			remember();
			return;
		}
		if (!host)
		{
			if (m_SyncState == SyncState::Syncing && m_Session.Now() - m_SyncProgress > m_Params.SyncTimeout)
			{
				FailSync(SyncFailure::Timeout);
			}
			return;
		}
		std::vector<int> joined;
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
				FreeSlot(slot);
				Reclaim(slot);
				if (taken)
				{
					joined.push_back(slot);
				}
			}
		}
		for (const int slot : joined)
		{
			StartSync(slot);
		}
		for (int slot = 1; slot < m_Session.MaxSlots(); slot++)
		{
			const size_t i = static_cast<size_t>(slot);
			if (m_SlotSync[i] == SyncState::Syncing && !m_SyncTimedOut[i] && m_LastUpdate - m_SlotProgress[i] > m_Params.SyncTimeout)
			{
				Internal::LogWarn("replication: slot {} did not finish its world sync in {} s", slot, m_Params.SyncTimeout);
				m_SyncTimedOut[i] = true;
				PushSyncEvent(Event::Kind::SyncFailed, slot, SyncFailure::Timeout);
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
		m_Outgoing.clear();
		m_Relay.clear();
		m_HasHostMs = false;
		m_Partial = {};
		for (size_t i = 0; i < m_Outbox.size(); i++)
		{
			m_Outbox[i].clear();
			m_OutboxBytes[i] = 0;
		}
	}

	void Replicator::ResetSync()
	{
		m_SyncState = SyncState::Idle;
		m_SlotSync.fill(SyncState::Idle);
		m_EndPending.fill(false);
	}

	void Replicator::FreeSlot(int slot)
	{
		const size_t i = static_cast<size_t>(slot);
		m_Outbox[i].clear();
		m_OutboxBytes[i] = 0;
		m_SlotSync[i] = SyncState::Idle;
		m_EndPending[i] = false;
		m_WarnedSend[i] = false;
		m_WarnedRelay[i] = false;
		m_SyncTimedOut[i] = false;
	}

	void Replicator::BeginClientSync()
	{
		m_Partial = {};
		m_SyncState = SyncState::Syncing;
		m_SyncProgress = m_Session.Now();
	}

	void Replicator::FailSync(SyncFailure failure)
	{
		static constexpr const char* k_Names[] = { "none", "checksum", "missing chunk", "malformed", "timeout" };
		Internal::LogWarn("replication: world sync failed ({})", k_Names[static_cast<size_t>(failure)]);
		m_Partial = {};
		m_SyncState = SyncState::Idle;
		PushSyncEvent(Event::Kind::SyncFailed, m_Session.LocalSlot(), failure);
	}

	void Replicator::PushSyncEvent(Event::Kind type, int owner, SyncFailure failure, std::vector<uint8_t> initial)
	{
		Event event;
		event.Type = type;
		event.Owner = owner;
		event.Failure = failure;
		event.Initial = std::move(initial);
		m_Events.push_back(std::move(event));
	}

	void Replicator::StartSync(int slot)
	{
		const size_t i = static_cast<size_t>(slot);
		m_Outbox[i].clear();
		m_OutboxBytes[i] = 0;
		m_SlotSync[i] = SyncState::Syncing;
		m_EndPending[i] = true;
		m_WarnedSend[i] = false;
		m_SlotProgress[i] = m_Session.Now();
		m_SyncTimedOut[i] = false;

		const size_t budget = ReliableBudget(m_Session);
		const size_t pieceMax = (std::min)(k_MaxFrameEntryBytes, budget);
		const size_t chunkLimit = (std::clamp<size_t>)(m_Params.ChunkBytes, 1, pieceMax);

		std::vector<uint8_t> settings;
		if (m_Params.WriteWorldSettings)
		{
			ByteWriter writer;
			m_Params.WriteWorldSettings(writer);
			const size_t settingsLimit = (std::min)({ m_Params.MaxWorldSettingsBytes, size_t{ 0xFFFFFFFFu }, pieceMax * k_MaxPieces });
			if (writer.Size() > settingsLimit)
			{
				Internal::LogError("replication: the world settings are {} bytes, over the {} a snapshot holds; sent empty", writer.Size(), settingsLimit);
			}
			else
			{
				settings = writer.Data();
			}
		}
		const size_t pieceBytes = (std::max)(chunkLimit, (settings.size() + k_MaxPieces - 1) / k_MaxPieces);

		std::vector<std::vector<uint8_t>> chunks;
		ByteWriter current;
		uint32_t total = 0;
		uint32_t crc = CrcUpdate(k_CrcInit, settings);
		const auto closeChunk = [&]
		{
			if (current.Size() == 0)
			{
				return;
			}
			crc = CrcUpdate(crc, current.Data());
			total += static_cast<uint32_t>(current.Size());
			chunks.push_back(current.Data());
			current.Clear();
		};
		for (const auto& [id, object] : m_Objects)
		{
			ByteWriter entry;
			entry.U16(id);
			entry.U16(object.Kind);
			entry.U8(static_cast<uint8_t>(object.Owner));
			entry.U8(object.Gen);
			entry.U16(static_cast<uint16_t>(object.Initial.size()));
			PutRaw(entry, object.Initial);
			ByteWriter track;
			if (m_Params.WriteCurrentTrack)
			{
				m_Params.WriteCurrentTrack(id, track);
			}
			if (track.Size() > k_MaxEntryBytes)
			{
				if (m_LoggedSkips.insert((static_cast<uint32_t>(id) << 2) | 3u).second)
				{
					Internal::LogError("replication: current track of id {} is {} bytes, over the {} an entry holds; left out of the snapshot", id, track.Size(), k_MaxEntryBytes);
				}
				track.Clear();
			}
			entry.U8(static_cast<uint8_t>(track.Size()));
			PutRaw(entry, track.Data());
			if (current.Size() > 0 && current.Size() + entry.Size() > chunkLimit)
			{
				closeChunk();
			}
			PutRaw(current, entry.Data());
		}
		closeChunk();

		const auto queue = [&](std::vector<uint8_t> bytes, bool isEnd)
		{
			m_OutboxBytes[i] += bytes.size();
			m_Outbox[i].push_back({ std::move(bytes), MsgWorldState, true, isEnd });
		};
		ByteWriter begin;
		begin.U8(IdOf(MsgWorldState));
		begin.U8(k_PartBegin);
		begin.U8(m_Session.GetEpoch());
		begin.U32(ToMs(m_Session.Now()));
		begin.U16(static_cast<uint16_t>(m_Objects.size()));
		begin.U16(static_cast<uint16_t>(chunks.size()));
		begin.U32(total);
		begin.U32(static_cast<uint32_t>(settings.size()));
		queue(begin.Data(), false);
		for (size_t offset = 0, index = 0; offset < settings.size(); offset += pieceBytes, index++)
		{
			ByteWriter piece;
			piece.U8(IdOf(MsgWorldState));
			piece.U8(k_PartSettings);
			piece.U16(static_cast<uint16_t>(index));
			PutRaw(piece, std::span<const uint8_t>(settings).subspan(offset, (std::min)(pieceBytes, settings.size() - offset)));
			queue(piece.Data(), false);
		}
		for (size_t c = 0; c < chunks.size(); c++)
		{
			ByteWriter chunk;
			chunk.U8(IdOf(MsgWorldState));
			chunk.U8(k_PartChunk);
			chunk.U16(static_cast<uint16_t>(c));
			PutRaw(chunk, chunks[c]);
			queue(chunk.Data(), false);
		}
		ByteWriter end;
		end.U8(IdOf(MsgWorldState));
		end.U8(k_PartEnd);
		end.U16(static_cast<uint16_t>(chunks.size()));
		end.U32(crc ^ 0xFFFFFFFFu);
		queue(end.Data(), true);
	}

	void Replicator::DrainOutbox(int slot)
	{
		const size_t i = static_cast<size_t>(slot);
		std::deque<OutboxMessage>& box = m_Outbox[i];
		size_t sent = 0;
		while (!box.empty())
		{
			OutboxMessage& message = box.front();
			const size_t size = message.Bytes.size();
			if (sent > 0 && sent + size > m_Params.WorldStateBytesPerUpdate)
			{
				break;
			}
			if (!m_Session.Send(slot, message.Bytes, Delivery::Reliable))
			{
				if (!m_WarnedSend[i])
				{
					m_WarnedSend[i] = true;
					Internal::LogWarn("replication: send to slot {} failed; its {} queued bytes wait for the next Update", slot, m_OutboxBytes[i]);
				}
				return;
			}
			if (message.CountWhenSent && m_Router)
			{
				m_Router->NoteSent(IdOf(message.Type), size);
			}
			if (message.IsEnd)
			{
				m_EndPending[i] = false;
			}
			sent += size;
			m_OutboxBytes[i] -= size;
			box.pop_front();
		}
		if (sent > 0)
		{
			m_SlotProgress[i] = m_Session.Now();
		}
	}

	void Replicator::Reclaim(int slot)
	{
		std::erase_if(m_Relay, [slot](const Group& group) { return group.Source == slot; });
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
		return std::vector<uint8_t>(1, IdOf(message));
	}

	bool Replicator::SendSlot(int slot, const std::vector<uint8_t>& bytes)
	{
		const size_t i = static_cast<size_t>(slot);
		if (m_SlotSync[i] == SyncState::Idle)
		{
			return false;
		}
		if (!m_Outbox[i].empty())
		{
			m_OutboxBytes[i] += bytes.size();
			m_Outbox[i].push_back({ bytes, MsgWorldState, false, false });
			return true;
		}
		return m_Session.Send(slot, bytes, Delivery::Reliable);
	}

	void Replicator::SendTo(int slot, const std::vector<uint8_t>& bytes, Msg message)
	{
		if (SendSlot(slot, bytes) && m_Router)
		{
			m_Router->NoteSent(IdOf(message), bytes.size());
		}
	}

	void Replicator::SendAll(const std::vector<uint8_t>& bytes, Msg message, int exceptSlot)
	{
		if (!HasRemotePeers())
		{
			return;
		}
		bool reached = false;
		if (m_Session.IsHost())
		{
			for (int slot = 1; slot < m_Session.MaxSlots(); slot++)
			{
				if (slot != exceptSlot && m_Session.SlotTaken(slot) && SendSlot(slot, bytes))
				{
					reached = true;
				}
			}
		}
		else
		{
			reached = m_Session.Broadcast(bytes, Delivery::Reliable, exceptSlot) > 0;
		}
		if (reached && m_Router)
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
		const size_t initialLimit = StateLimit();
		if (initial.size() > initialLimit)
		{
			Internal::LogError("replication: Spawn with {} initial bytes, over the {} a snapshot entry holds", initial.size(), initialLimit);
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
		object.Initial.assign(initial.begin(), initial.end());
		m_Objects[id] = object;

		ByteWriter writer;
		writer.U8(IdOf(MsgSpawn));
		writer.U16(id);
		writer.U16(kind);
		writer.U8(static_cast<uint8_t>(owner));
		writer.U8(object.Gen);
		PutRaw(writer, initial);
		SendAll(writer.Data(), MsgSpawn);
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
		SendAll(writer.Data(), MsgDespawn);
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
		const bool grant = m_Params.AllowTransfer ? m_Params.AllowTransfer(slot, id, object.Owner) : object.Owner == HOST_SLOT || m_Session.Now() - object.LastChange >= m_Params.MinHold;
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
		SendAll(OwnerBody(MsgOwnerChanged, id, object), MsgOwnerChanged, exceptSlot);
		PushEvent(Event::Kind::OwnerChanged, id, object);
	}

	int Replicator::OwnerOf(NetId id) const
	{
		const auto it = m_Objects.find(id);
		return it == m_Objects.end() ? -1 : it->second.Owner;
	}

	size_t Replicator::StateLimit() const
	{
		return (std::min)(k_MaxInitialBytes, SaturatingSub(ReliableBudget(m_Session), k_SnapshotEntryOverheadBytes));
	}

	bool Replicator::SetState(NetId id, std::span<const uint8_t> state)
	{
		Poll();
		if (!m_Session.Connected())
		{
			Internal::LogError("replication: SetState({}) with no active session", id);
			return false;
		}
		const auto it = m_Objects.find(id);
		if (it == m_Objects.end())
		{
			Internal::LogWarn("replication: SetState of unknown id {}", id);
			return false;
		}
		if (state.size() > StateLimit())
		{
			Internal::LogError("replication: SetState({}) with {} bytes, over the {} a snapshot entry holds", id, state.size(), StateLimit());
			return false;
		}
		Object& object = it->second;
		if (!Owns(id))
		{
			Internal::LogWarn("replication: SetState({}) by a peer that does not own it; ignored", id);
			return false;
		}
		if (m_Session.IsHost())
		{
			object.Initial.assign(state.begin(), state.end());
			ForwardState(id, object, -1);
			return true;
		}
		ByteWriter writer;
		writer.U8(IdOf(MsgWorldState));
		writer.U8(k_PartState);
		writer.U16(id);
		writer.U8(object.Gen);
		PutRaw(writer, state);
		if (!m_Session.Send(HOST_SLOT, writer.Data(), Delivery::Reliable))
		{
			Internal::LogWarn("replication: SetState({}) could not be sent to the host", id);
			return false;
		}
		if (m_Router)
		{
			m_Router->NoteSent(IdOf(MsgWorldState), writer.Size());
		}
		return true;
	}

	void Replicator::ForwardState(NetId id, const Object& object, int exceptSlot)
	{
		ByteWriter writer;
		writer.U8(IdOf(MsgWorldState));
		writer.U8(k_PartState);
		writer.U16(id);
		writer.U8(object.Gen);
		PutRaw(writer, object.Initial);
		bool reached = false;
		for (int slot = 1; slot < m_Session.MaxSlots(); slot++)
		{
			if (!m_Session.SlotTaken(slot))
			{
				continue;
			}
			// A newer state supersedes a queued one: a client owner cannot grow a stalled joiner's outbox without bound, and the
			// sender itself must not get an older state after its own write.
			const size_t i = static_cast<size_t>(slot);
			std::deque<OutboxMessage>& box = m_Outbox[i];
			const auto stale = std::find_if(box.begin(), box.end(), [id](const OutboxMessage& message) { return message.StateOf == id; });
			const bool replaced = stale != box.end();
			if (replaced)
			{
				m_OutboxBytes[i] -= stale->Bytes.size();
				box.erase(stale);
			}
			if (slot == exceptSlot || (!m_Params.BroadcastState && m_SlotSync[i] != SyncState::Syncing))
			{
				continue;
			}
			if (!box.empty())
			{
				m_OutboxBytes[i] += writer.Size();
				box.push_back({ writer.Data(), MsgWorldState, false, false, id });
				reached |= !replaced;
				continue;
			}
			reached |= SendSlot(slot, writer.Data());
		}
		if (reached && m_Router)
		{
			m_Router->NoteSent(IdOf(MsgWorldState), writer.Size());
		}
	}

	bool Replicator::OrderedAllowed(std::span<const uint8_t> message) const
	{
		if (!m_Session.Connected() || !m_Session.IsHost())
		{
			Internal::LogError("replication: only a connected host sends ordered messages");
			return false;
		}
		if (message.empty())
		{
			Internal::LogError("replication: an ordered message needs an id byte");
			return false;
		}
		const uint8_t id = message[0];
		if (IsSessionMessage(id) || (id >= m_Params.FirstMessageId && id < IdOf(MsgCount)))
		{
			Internal::LogError("replication: message id 0x{:02X} belongs to the session or the Replicator; not sent", id);
			return false;
		}
		if (message.size() > OrderedLimit())
		{
			Internal::LogError("replication: ordered message 0x{:02X} is {} bytes, over the {} the transport holds; not sent", id, message.size(),
				OrderedLimit());
			return false;
		}
		return true;
	}

	size_t Replicator::OrderedLimit() const
	{
		return SaturatingSub(ReliableBudget(m_Session), k_OrderedHeaderBytes);
	}

	std::vector<uint8_t> Replicator::WrapOrdered(std::span<const uint8_t> message) const
	{
		ByteWriter writer;
		writer.U8(IdOf(MsgWorldState));
		writer.U8(k_PartOrdered);
		PutRaw(writer, message);
		return writer.Data();
	}

	bool Replicator::SendOrdered(int slot, std::span<const uint8_t> message)
	{
		Poll();
		if (!OrderedAllowed(message) || slot <= HOST_SLOT || slot >= m_Session.MaxSlots() || !m_Session.SlotTaken(slot))
		{
			return false;
		}
		if (!SendSlot(slot, WrapOrdered(message)))
		{
			return false;
		}
		if (m_Router)
		{
			m_Router->NoteSent(message[0], message.size());
		}
		return true;
	}

	int Replicator::BroadcastOrdered(std::span<const uint8_t> message, int exceptSlot)
	{
		Poll();
		if (!OrderedAllowed(message))
		{
			return 0;
		}
		const std::vector<uint8_t> bytes = WrapOrdered(message);
		int reached = 0;
		for (int slot = 1; slot < m_Session.MaxSlots(); slot++)
		{
			if (slot != exceptSlot && m_Session.SlotTaken(slot) && SendSlot(slot, bytes))
			{
				reached++;
			}
		}
		if (reached > 0 && m_Router)
		{
			m_Router->NoteSent(message[0], message.size());
		}
		return reached;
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

	std::optional<int64_t> Replicator::Restamp(int slot, uint32_t senderMs, int64_t recvMs, RestampPacket& packet)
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
			if (!packet.Rejected)
			{
				packet.Rejected = true;
				if (++clock.RejectStreak >= k_ResetAfterRejects)
				{
					clock = {};
				}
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
		else if (!packet.Slewed)
		{
			clock.Applied += (std::clamp)(estimate - clock.Applied, -k_MaxSlewMs, k_MaxSlewMs);
		}
		packet.Slewed = true;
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
		struct ParsedGroup
		{
			uint32_t SenderMs = 0;
			std::vector<WireEntry> Entries;
		};
		ByteReader reader(body);
		const uint8_t groupCount = reader.U8();
		if (!reader.Ok() || groupCount == 0)
		{
			return false;
		}
		std::vector<ParsedGroup> groups;
		groups.reserve((std::min<size_t>)(groupCount, reader.Remaining() / 5));
		for (uint8_t g = 0; g < groupCount; g++)
		{
			ParsedGroup group;
			group.SenderMs = reader.U32();
			const uint8_t count = reader.U8();
			if (!reader.Ok() || count == 0)
			{
				return false;
			}
			group.Entries.reserve((std::min<size_t>)(count, reader.Remaining() / 4));
			for (uint8_t i = 0; i < count && reader.Ok(); i++)
			{
				WireEntry entry;
				entry.Id = reader.U16();
				entry.Gen = reader.U8();
				const uint8_t length = reader.U8();
				entry.Data.reserve((std::min<size_t>)(length, reader.Remaining()));
				for (uint8_t b = 0; b < length && reader.Ok(); b++)
				{
					entry.Data.push_back(reader.U8());
				}
				group.Entries.push_back(std::move(entry));
			}
			if (!reader.Ok())
			{
				return false;
			}
			groups.push_back(std::move(group));
		}
		if (reader.Remaining() != 0)
		{
			return false;
		}

		if (m_Session.IsHost())
		{
			if (slot <= HOST_SLOT || slot >= m_Session.MaxSlots())
			{
				return true;
			}
			RestampPacket packet;
			for (ParsedGroup& parsed : groups)
			{
				const int64_t recvMs = static_cast<int64_t>(std::floor(m_Session.Now() * 1000.0));
				const std::optional<int64_t> restamped = Restamp(slot, parsed.SenderMs, recvMs, packet);
				if (!restamped)
				{
					continue;
				}
				const int64_t stamped = *restamped;
				if (m_Params.RelayBytesPerSource > 0)
				{
					size_t bytes = k_GroupHeaderBytes;
					for (const WireEntry& entry : parsed.Entries)
					{
						bytes += k_EntryOverheadBytes + entry.Data.size();
					}
					size_t& used = m_RelayBytes[static_cast<size_t>(slot)];
					if (used + bytes > m_Params.RelayBytesPerSource)
					{
						m_RelayOverflowed++;
						bool& warned = m_WarnedRelay[static_cast<size_t>(slot)];
						if (!warned)
						{
							warned = true;
							Internal::LogWarn("replication: slot {} sent more than {} track bytes in one Update; dropping the excess", slot, m_Params.RelayBytesPerSource);
						}
						continue;
					}
					used += bytes;
				}
				Group relay;
				relay.Source = slot;
				relay.TimeMs = stamped;
				for (WireEntry& entry : parsed.Entries)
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
			}
			return true;
		}

		if (m_SyncState != SyncState::Ready)
		{
			for (const ParsedGroup& parsed : groups)
			{
				m_DroppedSyncing += parsed.Entries.size();
			}
			return true;
		}
		for (ParsedGroup& parsed : groups)
		{
			const int64_t hostMs = UnwrapHostMs(parsed.SenderMs);
			for (WireEntry& entry : parsed.Entries)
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
		}
		return true;
	}

	std::vector<std::vector<uint8_t>> Replicator::PackGroups(const std::vector<const Group*>& groups)
	{
		const size_t limit = m_Session.MaxUnreliablePayload();
		std::vector<std::vector<uint8_t>> packets;
		ByteWriter body;
		size_t groupCount = 0;
		const auto flush = [&]()
		{
			if (groupCount == 0)
			{
				return;
			}
			ByteWriter packet;
			packet.U8(IdOf(MsgTrackBatch));
			packet.U8(static_cast<uint8_t>(groupCount));
			PutRaw(packet, body.Data());
			packets.push_back(packet.Data());
			body.Clear();
			groupCount = 0;
		};
		for (const Group* group : groups)
		{
			const uint32_t timeMs = static_cast<uint32_t>((std::max<int64_t>)(group->TimeMs, 0));
			size_t next = 0;
			while (next < group->Entries.size())
			{
				const auto sizeOf = [&](size_t index) { return k_EntryOverheadBytes + group->Entries[index].Data.size(); };
				if (groupCount == 255 || k_PacketHeaderBytes + body.Size() + k_GroupHeaderBytes + sizeOf(next) > limit)
				{
					flush();
				}
				size_t used = k_PacketHeaderBytes + body.Size() + k_GroupHeaderBytes;
				size_t count = 0;
				while (next + count < group->Entries.size() && count < 255 && used + sizeOf(next + count) <= limit)
				{
					used += sizeOf(next + count);
					count++;
				}
				if (count == 0)
				{
					m_SkippedEntries++;
					next++;
					continue;
				}
				body.U32(timeMs);
				body.U8(static_cast<uint8_t>(count));
				for (size_t i = next; i < next + count; i++)
				{
					const WireEntry& entry = group->Entries[i];
					body.U16(entry.Id);
					body.U8(entry.Gen);
					body.U8(static_cast<uint8_t>(entry.Data.size()));
					PutRaw(body, entry.Data);
				}
				groupCount++;
				next += count;
			}
		}
		flush();
		return packets;
	}

	void Replicator::SendPackets(int slot, const std::vector<std::vector<uint8_t>>& packets)
	{
		for (const std::vector<uint8_t>& packet : packets)
		{
			if (m_Session.Send(slot, packet, Delivery::Unreliable) && m_Router)
			{
				m_Router->NoteSent(IdOf(MsgTrackBatch), packet.size());
			}
		}
	}

	void Replicator::SendTracks(double time, std::span<const std::pair<NetId, std::span<const uint8_t>>> entries)
	{
		Poll();
		if (!m_Session.Connected() || !HasRemotePeers() || (!m_Session.IsHost() && m_SyncState != SyncState::Ready))
		{
			return;
		}
		const size_t limit = m_Session.MaxUnreliablePayload();
		Group group;
		group.Source = m_Session.LocalSlot();
		group.TimeMs = ToMs(time);
		group.Entries.reserve(entries.size());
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
			if (k_PacketHeaderBytes + k_GroupHeaderBytes + k_EntryOverheadBytes + data.size() > limit)
			{
				m_SkippedEntries++;
				if (m_LoggedSkips.insert((static_cast<uint32_t>(id) << 2) | 2u).second)
				{
					Internal::LogError("replication: track of id {} ({} bytes) does not fit a packet of {}; skipped", id, data.size(), limit);
				}
				continue;
			}
			WireEntry entry;
			entry.Id = id;
			entry.Gen = it->second.Gen;
			entry.Data.assign(data.begin(), data.end());
			group.Entries.push_back(std::move(entry));
		}
		if (!group.Entries.empty())
		{
			if (m_Outgoing.size() >= k_MaxQueuedGroups)
			{
				m_Outgoing.erase(m_Outgoing.begin());
				m_OutgoingOverflowed++;
				if (!m_LoggedOutgoingOverflow)
				{
					m_LoggedOutgoingOverflow = true;
					Internal::LogWarn("replication: more than {} track groups queued without an Update; dropping the oldest", k_MaxQueuedGroups);
				}
			}
			m_Outgoing.push_back(std::move(group));
		}
	}

	void Replicator::Update()
	{
		const double now = m_Session.Now();
		if (now - m_LastUpdate > m_Params.SyncTimeout)
		{
			for (double& progress : m_SlotProgress)
			{
				progress = now;
			}
		}
		Poll();
		m_LastUpdate = now;
		std::vector<Group> own = std::exchange(m_Outgoing, {});
		std::vector<Group> relay = std::exchange(m_Relay, {});
		m_RelayBytes.fill(0);
		if (!m_Session.Connected() || !HasRemotePeers())
		{
			return;
		}
		if (!m_Session.IsHost())
		{
			if (!own.empty())
			{
				std::vector<const Group*> groups;
				for (const Group& group : own)
				{
					groups.push_back(&group);
				}
				SendPackets(HOST_SLOT, PackGroups(groups));
			}
			return;
		}
		for (int slot = 1; slot < m_Session.MaxSlots(); slot++)
		{
			if (!m_Session.SlotTaken(slot))
			{
				continue;
			}
			DrainOutbox(slot);
			std::vector<const Group*> groups;
			for (const Group& group : own)
			{
				groups.push_back(&group);
			}
			for (const Group& group : relay)
			{
				if (group.Source != slot)
				{
					groups.push_back(&group);
				}
			}
			if (!groups.empty())
			{
				SendPackets(slot, PackGroups(groups));
			}
		}
	}

	bool Replicator::OnWorldState(int slot, std::span<const uint8_t> body)
	{
		Poll();
		if (body.empty())
		{
			return false;
		}
		const std::span<const uint8_t> rest = body.subspan(1);
		switch (body[0])
		{
		case k_PartBegin:
			return OnWorldBegin(rest);
		case k_PartChunk:
			return OnWorldChunk(rest);
		case k_PartEnd:
			return OnWorldEnd(rest);
		case k_PartDone:
			return OnWorldDone(slot, rest);
		case k_PartSettings:
			return OnWorldSettings(rest);
		case k_PartState:
			return OnState(slot, rest);
		case k_PartOrdered:
			return OnOrdered(rest);
		default:
			return false;
		}
	}

	bool Replicator::OnWorldBegin(std::span<const uint8_t> body)
	{
		if (m_Session.IsHost())
		{
			return false;
		}
		ByteReader reader(body);
		const uint8_t epoch = reader.U8();
		const uint32_t hostMs = reader.U32();
		const uint16_t objectCount = reader.U16();
		const uint16_t chunkCount = reader.U16();
		const uint32_t totalBytes = reader.U32();
		const uint32_t settingsBytes = reader.U32();
		if (!reader.Ok() || reader.Remaining() != 0 || (objectCount == 0) != (chunkCount == 0) || (chunkCount == 0) != (totalBytes == 0) ||
			chunkCount > objectCount)
		{
			return false;
		}
		if (epoch != m_Session.GetEpoch())
		{
			return true;
		}
		m_Objects.clear();
		m_Pending.clear();
		m_Tracks.clear();
		m_Partial = {};
		m_Partial.Active = true;
		m_Partial.HostMs = hostMs;
		m_Partial.ObjectCount = objectCount;
		m_Partial.ChunkCount = chunkCount;
		m_Partial.TotalBytes = totalBytes;
		m_Partial.SettingsBytes = settingsBytes;
		m_Partial.Crc = k_CrcInit;
		m_SyncState = SyncState::Syncing;
		m_SyncProgress = m_Session.Now();
		if (settingsBytes > m_Params.MaxWorldSettingsBytes)
		{
			Internal::LogError("replication: the host's world settings are {} bytes, over MaxWorldSettingsBytes ({})", settingsBytes,
				m_Params.MaxWorldSettingsBytes);
			FailSync(SyncFailure::Malformed);
			return false;
		}
		m_Partial.Settings.reserve((std::min)(static_cast<size_t>(settingsBytes), k_MaxFrameEntryBytes));
		return true;
	}

	bool Replicator::SettingsComplete()
	{
		if (m_Partial.Settings.size() == m_Partial.SettingsBytes)
		{
			return true;
		}
		FailSync(SyncFailure::MissingChunk);
		return false;
	}

	bool Replicator::OnWorldSettings(std::span<const uint8_t> body)
	{
		if (m_Session.IsHost())
		{
			return false;
		}
		if (!m_Partial.Active)
		{
			return true;
		}
		m_SyncProgress = m_Session.Now();
		ByteReader head(body);
		const uint16_t index = head.U16();
		if (!head.Ok())
		{
			FailSync(SyncFailure::Malformed);
			return false;
		}
		if (index != m_Partial.SettingsReceived)
		{
			FailSync(SyncFailure::MissingChunk);
			return true;
		}
		const std::span<const uint8_t> raw = body.subspan(body.size() - head.Remaining());
		if (raw.empty() || raw.size() > m_Partial.SettingsBytes - m_Partial.Settings.size())
		{
			FailSync(SyncFailure::Malformed);
			return false;
		}
		m_Partial.Settings.insert(m_Partial.Settings.end(), raw.begin(), raw.end());
		m_Partial.SettingsReceived++;
		m_Partial.Crc = CrcUpdate(m_Partial.Crc, raw);
		return true;
	}

	bool Replicator::OnState(int slot, std::span<const uint8_t> body)
	{
		ByteReader reader(body);
		const NetId id = reader.U16();
		const uint8_t gen = reader.U8();
		if (!reader.Ok() || id == NO_NET_ID || reader.Remaining() > StateLimit())
		{
			return false;
		}
		const std::span<const uint8_t> state = body.subspan(3);
		const auto it = m_Objects.find(id);
		if (m_Session.IsHost())
		{
			if (slot <= HOST_SLOT || slot >= m_Session.MaxSlots())
			{
				return true;
			}
			if (it == m_Objects.end())
			{
				m_DroppedUnknown++;
				return true;
			}
			Object& object = it->second;
			if (gen != object.Gen)
			{
				m_DroppedStaleOwner++;
				return true;
			}
			if (object.Owner != slot)
			{
				m_DroppedNotOwner++;
				return true;
			}
			object.Initial.assign(state.begin(), state.end());
			ForwardState(id, object, slot);
			PushEvent(Event::Kind::StateChanged, id, object, std::vector<uint8_t>(state.begin(), state.end()));
			return true;
		}
		if (m_SyncState != SyncState::Ready || it == m_Objects.end())
		{
			return true;
		}
		PushEvent(Event::Kind::StateChanged, id, it->second, std::vector<uint8_t>(state.begin(), state.end()));
		return true;
	}

	bool Replicator::OnOrdered(std::span<const uint8_t> body)
	{
		if (m_Session.IsHost() || body.empty() || IsSessionMessage(body[0]) || (body[0] >= m_Params.FirstMessageId && body[0] < IdOf(MsgCount)))
		{
			return false;
		}
		if (m_SyncState != SyncState::Ready)
		{
			m_DroppedOrdered++;
			return true;
		}
		Event event;
		event.Type = Event::Kind::Ordered;
		event.Owner = HOST_SLOT;
		event.Initial.assign(body.begin(), body.end());
		m_Events.push_back(std::move(event));
		return true;
	}

	bool Replicator::OnWorldChunk(std::span<const uint8_t> body)
	{
		if (m_Session.IsHost())
		{
			return false;
		}
		if (!m_Partial.Active)
		{
			return true;
		}
		m_SyncProgress = m_Session.Now();
		if (!SettingsComplete())
		{
			return true;
		}
		ByteReader head(body);
		const uint16_t index = head.U16();
		if (!head.Ok())
		{
			FailSync(SyncFailure::Malformed);
			return false;
		}
		if (index != m_Partial.ChunksReceived)
		{
			FailSync(SyncFailure::MissingChunk);
			return true;
		}
		const std::span<const uint8_t> raw = body.subspan(body.size() - head.Remaining());
		if (m_Partial.ChunksReceived >= m_Partial.ChunkCount || raw.empty() || raw.size() > m_Partial.TotalBytes - m_Partial.BytesReceived)
		{
			FailSync(SyncFailure::Malformed);
			return false;
		}
		ByteReader reader(raw);
		while (reader.Remaining() > 0)
		{
			const NetId id = reader.U16();
			SnapshotEntry entry;
			entry.Kind = reader.U16();
			entry.Owner = reader.U8();
			entry.Gen = reader.U8();
			const uint16_t initialLength = reader.U16();
			if (!reader.Ok() || initialLength > reader.Remaining())
			{
				FailSync(SyncFailure::Malformed);
				return false;
			}
			entry.Initial.reserve(initialLength);
			for (uint16_t b = 0; b < initialLength; b++)
			{
				entry.Initial.push_back(reader.U8());
			}
			const uint8_t trackLength = reader.U8();
			if (!reader.Ok() || trackLength > reader.Remaining())
			{
				FailSync(SyncFailure::Malformed);
				return false;
			}
			entry.Track.reserve(trackLength);
			for (uint8_t b = 0; b < trackLength; b++)
			{
				entry.Track.push_back(reader.U8());
			}
			if (id == NO_NET_ID || entry.Owner >= m_Session.MaxSlots() || m_Partial.Entries.size() >= m_Partial.ObjectCount ||
				!m_Partial.Entries.emplace(id, std::move(entry)).second)
			{
				FailSync(SyncFailure::Malformed);
				return false;
			}
		}
		m_Partial.ChunksReceived++;
		m_Partial.BytesReceived += static_cast<uint32_t>(raw.size());
		m_Partial.Crc = CrcUpdate(m_Partial.Crc, raw);
		return true;
	}

	bool Replicator::OnWorldEnd(std::span<const uint8_t> body)
	{
		if (m_Session.IsHost())
		{
			return false;
		}
		if (!m_Partial.Active)
		{
			return true;
		}
		ByteReader reader(body);
		const uint16_t chunkCount = reader.U16();
		const uint32_t crc = reader.U32();
		if (!reader.Ok() || reader.Remaining() != 0 || chunkCount != m_Partial.ChunkCount)
		{
			FailSync(SyncFailure::Malformed);
			return false;
		}
		if (!SettingsComplete())
		{
			return true;
		}
		if (m_Partial.ChunksReceived != chunkCount)
		{
			FailSync(SyncFailure::MissingChunk);
			return true;
		}
		if (m_Partial.Entries.size() != m_Partial.ObjectCount || m_Partial.BytesReceived != m_Partial.TotalBytes)
		{
			FailSync(SyncFailure::Malformed);
			return true;
		}
		if ((m_Partial.Crc ^ 0xFFFFFFFFu) != crc)
		{
			FailSync(SyncFailure::Checksum);
			return true;
		}

		Partial snapshot = std::move(m_Partial);
		m_Partial = {};
		m_Objects.clear();
		m_Pending.clear();
		m_SyncState = SyncState::Ready;
		PushSyncEvent(Event::Kind::Synced, m_Session.LocalSlot(), SyncFailure::None, std::move(snapshot.Settings));
		const double now = m_Session.Now();
		const int64_t hostMs = UnwrapHostMs(snapshot.HostMs);
		for (auto& [id, entry] : snapshot.Entries)
		{
			Object object;
			object.Kind = entry.Kind;
			object.Owner = entry.Owner;
			object.Gen = entry.Gen;
			object.LastChange = now;
			m_Objects[id] = object;
			PushEvent(Event::Kind::Spawned, id, object, std::move(entry.Initial));
			if (!entry.Track.empty())
			{
				QueueTrack(id, object.Owner, hostMs, entry.Track);
			}
		}
		ByteWriter done;
		done.U8(IdOf(MsgWorldState));
		done.U8(k_PartDone);
		if (m_Session.Send(HOST_SLOT, done.Data(), Delivery::Reliable))
		{
			if (m_Router)
			{
				m_Router->NoteSent(IdOf(MsgWorldState), done.Size());
			}
		}
		else
		{
			Internal::LogWarn("replication: the Done for the world sync could not be sent");
		}
		return true;
	}

	bool Replicator::OnWorldDone(int slot, std::span<const uint8_t> body)
	{
		if (!m_Session.IsHost() || !body.empty())
		{
			return false;
		}
		if (slot <= HOST_SLOT || slot >= m_Session.MaxSlots())
		{
			return true;
		}
		const size_t i = static_cast<size_t>(slot);
		if (m_SlotSync[i] != SyncState::Syncing || m_EndPending[i])
		{
			return true;
		}
		m_SlotSync[i] = SyncState::Ready;
		PushSyncEvent(Event::Kind::Synced, slot);
		return true;
	}

	SyncState Replicator::GetSyncState() const
	{
		if (!m_Session.Connected())
		{
			return SyncState::Idle;
		}
		return m_Session.IsHost() ? SyncState::Ready : m_SyncState;
	}

	SyncState Replicator::SlotSyncState(int slot) const
	{
		if (slot < 0 || slot >= MAX_SESSION_SLOTS || !m_Session.IsHost())
		{
			return SyncState::Idle;
		}
		return m_SlotSync[static_cast<size_t>(slot)];
	}

	size_t Replicator::QueuedBytes(int slot) const
	{
		return slot < 0 || slot >= MAX_SESSION_SLOTS ? 0 : m_OutboxBytes[static_cast<size_t>(slot)];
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
