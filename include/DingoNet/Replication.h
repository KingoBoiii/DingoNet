#pragma once

#include "DingoNet/Messages.h"
#include "DingoNet/Session.h"

#include <array>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <utility>
#include <vector>

namespace Dingo::Net
{

	using NetId = uint16_t;
	inline constexpr NetId NO_NET_ID = 0;
	inline constexpr int HOST_SLOT = 0;

	// Folded into the game's ContentHash by WithReplication; bumped when the replication messages change.
	inline constexpr uint16_t k_ReplicationProtocol = 4;

	struct ReplicationParams
	{
		// Eight consecutive game-range ids on the game's router; the Replicator uses all eight.
		// At most 0xE8, or the eighth would reach the session's range.
		uint8_t FirstMessageId = 0xE0;
		// A despawned id is not handed out again for this long, so a late track never lands on a new object.
		double ReuseDelay = 5.0;
		// A client owner keeps an object at least this long before another peer may take it.
		double MinHold = 0.2;
		// Host: may `slot` take `id` from `currentOwner`? When set it replaces the MinHold rule; null: yes once MinHold has passed.
		// A host-owned object (currentOwner = HOST_SLOT) is asked too; with no AllowTransfer it is always granted.
		std::function<bool(int slot, NetId id, int currentOwner)> AllowTransfer;
		// Host: a joiner's snapshot is cut into chunks of at most this many entry bytes (an entry larger than that gets a chunk of its own).
		size_t ChunkBytes = 16 * 1024;
		// Host: at most this much of a joiner's queued snapshot (and the messages behind it) goes out per Update, per slot (at least one message).
		// Keeps a large world under TCP's 64 KB frame and 4 MB send-queue caps, which drop the peer.
		size_t WorldStateBytesPerUpdate = 64 * 1024;
		// Client: a sync that sees no WorldState message for this long fails with SyncFailure::Timeout.
		// Host: a slot that is Syncing with nothing sent and no Done for this long (counted in time the host spends calling Update,
		// so a long gap between Updates does not count) raises SyncFailed (Owner = the slot) once. The slot stays Syncing and keeps its queue.
		double SyncTimeout = 15.0;
		// Host: the game's settings for the joiner (seed, tick, ...), and an object's current track value (nothing written: no track).
		std::function<void(ByteWriter&)> WriteWorldSettings;
		std::function<void(NetId, ByteWriter&)> WriteCurrentTrack;
		// Host: settings over this many bytes log an error and go out empty. Client: a snapshot announcing more fails as Malformed.
		size_t MaxWorldSettingsBytes = 1024 * 1024;
		// Host: forward every SetState to every client. Off: only clients still syncing (whose snapshot is already taken) get them.
		bool BroadcastState = false;
		// Host: at most this many TrackBatch wire bytes (group and entry headers included) are relayed per client slot per Update;
		// a group that would pass it is dropped whole. 0: unlimited. 8 KB is about 100 poses of 12 bones a frame, far over a co-op avatar.
		size_t RelayBytesPerSource = 8 * 1024;
	};

	enum class SyncState : uint8_t
	{
		Idle,
		Syncing,
		Ready
	};

	enum class SyncFailure : uint8_t
	{
		None,
		Checksum,
		MissingChunk,
		Malformed,
		Timeout
	};

	// Mix the replication protocol and the message id range into the game's content hash so mismatched builds are turned away.
	uint32_t WithReplication(uint32_t contentHash, const ReplicationParams& params = {});

	struct TrackEntry
	{
		NetId Id = NO_NET_ID;
		int Owner = HOST_SLOT;
		// Host time in seconds on Session::Now()'s timeline (restamped by the host for client-owned objects).
		double Time = 0.0;
		std::vector<uint8_t> Data;
	};

	// Host-assigned ids and owner-authoritative ownership over a Session. Every call polls the session (epoch, seats,
	// connection) first, so nothing is forwarded: pump Session::Update, the router's Dispatch, then Update() each frame.
	class Replicator
	{
	public:
		struct Event
		{
			enum class Kind : uint8_t
			{
				Spawned,
				Despawned,
				OwnerChanged,
				OwnershipDenied,
				// Host: a leaving slot's object came back to us; resume simulating it from its last applied value.
				Reclaimed,
				// Client: the world is complete (Owner = the local slot, Initial = the game's settings bytes), then one Spawned per
				// object and a TrackEntry per object that had a current track. Host: a joiner finished loading (Owner = its slot).
				Synced,
				// The sync failed (Failure); the state is Idle and the game decides whether to Stop. Host: raised for a joiner that
				// never finished (Owner = its slot, Failure = Timeout); the slot stays Syncing, so a late Done still completes it: kick the slot if you will not wait.
				SyncFailed,
				// Another peer's SetState reached us (Initial = the new state). Not raised on the peer that called SetState.
				StateChanged,
				// Client: a SendOrdered/BroadcastOrdered message (Initial = its bytes, id byte first), in order with the other events:
				// pass it to the router with Dispatch(HOST_SLOT, Initial, false) while handling the events.
				Ordered
			};

			Kind Type = Kind::Spawned;
			NetId Id = NO_NET_ID;
			uint16_t ObjectKind = 0;
			int Owner = HOST_SLOT;
			std::vector<uint8_t> Initial;
			SyncFailure Failure = SyncFailure::None;
		};

		explicit Replicator(Session& session, ReplicationParams params = {});
		~Replicator();
		Replicator(const Replicator&) = delete;
		Replicator& operator=(const Replicator&) = delete;

		// False, with an error logged, if one of its ids is already registered or FirstMessageId leaves no room.
		// The handlers call back into this Replicator: the router must outlive it, and the destructor removes them again.
		bool Register(MessageRouter& router);

		// Host only (a client gets NO_NET_ID and an error). Fires Spawned here too.
		NetId Spawn(uint16_t kind, int owner = HOST_SLOT, std::span<const uint8_t> initial = {});
		void Despawn(NetId id);
		// A client asks the host; the answer is an OwnerChanged or an OwnershipDenied event. The host decides at once
		// under the same rules. A request is arbitrated against the current owner, whatever generation the asker saw.
		void RequestOwnership(NetId id);
		void ReleaseOwnership(NetId id);

		// The host, or the client that owns `id`: replaces the object's state, the bytes a joiner's snapshot carries in place
		// of the Spawn's initial bytes. A client's change goes to the host; see ReplicationParams::BroadcastState for the rest.
		bool SetState(NetId id, std::span<const uint8_t> state);

		// Host: a reliable game message (id byte first) that the client receives as an Ordered event, after its snapshot and
		// in order with the Replicator's own events. False for an empty seat, a session or Replicator id, or one over the
		// transport's reliable limit. An epoch drops whatever is still queued.
		bool SendOrdered(int slot, std::span<const uint8_t> message);
		// Host: SendOrdered to every seated client but exceptSlot; how many it reached.
		int BroadcastOrdered(std::span<const uint8_t> message, int exceptSlot = -1);

		template<NetMessage T>
		bool SendOrdered(int slot, const T& message)
		{
			static_assert(static_cast<Delivery>(T::Send) == Delivery::Reliable && static_cast<Direction>(T::Dir) != Direction::ToHost,
				"SendOrdered takes a reliable message the host may send");
			const std::optional<std::vector<uint8_t>> bytes = Encode(message);
			return bytes && SendOrdered(slot, *bytes);
		}

		template<NetMessage T>
		int BroadcastOrdered(const T& message, int exceptSlot = -1)
		{
			static_assert(static_cast<Delivery>(T::Send) == Delivery::Reliable && static_cast<Direction>(T::Dir) != Direction::ToHost,
				"BroadcastOrdered takes a reliable message the host may send");
			const std::optional<std::vector<uint8_t>> bytes = Encode(message);
			return bytes ? BroadcastOrdered(*bytes, exceptSlot) : 0;
		}

		// The three getters only read: they show the state as of the last Update or other call, which is where the session
		// is polled (a seat change or an epoch the session has seen since is not in them yet).
		// -1 for an unknown id.
		int OwnerOf(NetId id) const;
		// The local slot owns it: simulate it and send its track.
		bool Owns(NetId id) const;
		// Someone else owns it: apply its incoming track.
		bool ShouldApply(NetId id) const;

		// Owned entries only, time on Session::Now(). Queues one group and sends nothing: Update() sends everything queued,
		// at most one packet per recipient (more only past Session::MaxUnreliablePayload()). A host with no clients queues nothing.
		void SendTracks(double time, std::span<const std::pair<NetId, std::span<const uint8_t>>> entries);
		// After Session::Update, the router's Dispatch and the game's SendTracks: flushes the queued tracks and, on the host,
		// relays the clients' groups, one packet per seated client.
		void Update();
		std::vector<Event> TakeEvents();
		std::vector<TrackEntry> TakeTracks();

		// Host: Ready while connected, Idle otherwise. Client: Syncing from the welcome until the snapshot is applied (a late-join client
		// sends no tracks and drops incoming ones until then), Ready after, Idle after a failure or without a session.
		SyncState GetSyncState() const;
		// Host: Idle for an empty seat, Syncing until the joiner's Done, then Ready.
		SyncState SlotSyncState(int slot) const;
		// Host: bytes still queued for that slot (its snapshot and the messages behind it).
		size_t QueuedBytes(int slot) const;

		uint64_t DroppedNotOwner() const { return m_DroppedNotOwner; }
		uint64_t DroppedStaleOwner() const { return m_DroppedStaleOwner; }
		uint64_t DroppedUnknown() const { return m_DroppedUnknown; }
		uint64_t SkippedEntries() const { return m_SkippedEntries; }
		// Host: batches older than the last one taken from that slot (jitter reordered them).
		uint64_t DroppedReordered() const { return m_DroppedReordered; }
		// Host: batches whose timestamp jumped more than a few seconds from the slot's clock offset.
		uint64_t DroppedTimestamps() const { return m_DroppedTimestamps; }
		// Tracks dropped, oldest first, because TakeTracks was not called often enough.
		uint64_t TracksOverflowed() const { return m_TracksOverflowed; }
		// SendTracks groups dropped, oldest first, because more than 64 were queued without an Update (logged once).
		uint64_t OutgoingOverflowed() const { return m_OutgoingOverflowed; }
		// Host: client TrackBatch groups not relayed because their slot passed RelayBytesPerSource in one Update.
		uint64_t RelayOverflowed() const { return m_RelayOverflowed; }
		// Client: track entries received before Ready and dropped.
		uint64_t DroppedSyncing() const { return m_DroppedSyncing; }
		// Client: Ordered messages received while not Ready (only after an epoch or sync failure) and dropped.
		uint64_t DroppedOrdered() const { return m_DroppedOrdered; }

	private:
		enum Msg : uint8_t
		{
			MsgSpawn,
			MsgDespawn,
			MsgRequestOwnership,
			MsgOwnerChanged,
			MsgOwnershipDenied,
			MsgReleaseOwnership,
			MsgTrackBatch,
			MsgWorldState,
			MsgCount
		};

		struct Object
		{
			uint16_t Kind = 0;
			int Owner = HOST_SLOT;
			uint8_t Gen = 0;
			double LastChange = 0.0;
			bool Releasing = false;
			std::vector<uint8_t> Initial;
		};

		struct OutboxMessage
		{
			std::vector<uint8_t> Bytes;
			Msg Type = MsgWorldState;
			bool CountWhenSent = false;
			bool IsEnd = false;
			NetId StateOf = NO_NET_ID;
		};

		struct SnapshotEntry
		{
			uint16_t Kind = 0;
			uint8_t Owner = 0;
			uint8_t Gen = 0;
			std::vector<uint8_t> Initial;
			std::vector<uint8_t> Track;
		};

		struct Partial
		{
			bool Active = false;
			uint32_t HostMs = 0;
			uint16_t ObjectCount = 0;
			uint16_t ChunkCount = 0;
			uint32_t TotalBytes = 0;
			uint32_t SettingsBytes = 0;
			uint16_t SettingsReceived = 0;
			std::vector<uint8_t> Settings;
			uint16_t ChunksReceived = 0;
			uint32_t BytesReceived = 0;
			uint32_t Crc = 0;
			std::map<NetId, SnapshotEntry> Entries;
		};

		struct WireEntry
		{
			NetId Id = NO_NET_ID;
			uint8_t Gen = 0;
			std::vector<uint8_t> Data;
		};

		struct Group
		{
			int Source = 0;
			int64_t TimeMs = 0;
			std::vector<WireEntry> Entries;
		};

		struct SlotClock
		{
			bool HasApplied = false;
			int64_t Applied = 0;
			bool HasLast = false;
			int64_t Last = 0;
			std::deque<std::pair<int64_t, int64_t>> Buckets;
			bool HasLastSender = false;
			uint32_t LastSender = 0;
			int RejectStreak = 0;
		};

		void Poll();
		void ClearAll();
		void Reclaim(int slot);
		void StartSync(int slot);
		void FreeSlot(int slot);
		void ResetSync();
		bool SendSlot(int slot, const std::vector<uint8_t>& bytes);
		void DrainOutbox(int slot);
		void BeginClientSync();
		void FailSync(SyncFailure failure);
		void PushSyncEvent(Event::Kind type, int owner, SyncFailure failure = SyncFailure::None, std::vector<uint8_t> initial = {});

		uint8_t IdOf(Msg message) const { return static_cast<uint8_t>(m_Params.FirstMessageId + message); }
		bool HasRemotePeers() const;
		void SendTo(int slot, const std::vector<uint8_t>& bytes, Msg message);
		void SendAll(const std::vector<uint8_t>& bytes, Msg message, int exceptSlot = -1);
		std::vector<uint8_t> OwnerBody(Msg message, NetId id, const Object& object) const;
		std::vector<uint8_t> Header(Msg message) const;
		void PushEvent(Event::Kind type, NetId id, const Object& object, std::vector<uint8_t> initial = {});

		void Decide(int slot, NetId id);
		void SetOwner(NetId id, Object& object, int owner, int exceptSlot = -1);
		
		bool OnSpawn(std::span<const uint8_t> body);
		bool OnDespawn(std::span<const uint8_t> body);
		bool OnRequest(int slot, std::span<const uint8_t> body);
		bool OnOwnerChanged(std::span<const uint8_t> body);
		bool OnDenied(std::span<const uint8_t> body);
		bool OnRelease(int slot, std::span<const uint8_t> body);
		bool OnTrackBatch(int slot, std::span<const uint8_t> body);
		bool OnWorldState(int slot, std::span<const uint8_t> body);
		bool OnWorldBegin(std::span<const uint8_t> body);
		bool OnWorldChunk(std::span<const uint8_t> body);
		bool OnWorldEnd(std::span<const uint8_t> body);
		bool OnWorldDone(int slot, std::span<const uint8_t> body);
		bool OnWorldSettings(std::span<const uint8_t> body);
		bool OnState(int slot, std::span<const uint8_t> body);
		bool SettingsComplete();
		void ForwardState(NetId id, const Object& object, int exceptSlot);
		size_t StateLimit() const;
		bool OrderedAllowed(std::span<const uint8_t> message) const;
		size_t OrderedLimit() const;
		std::vector<uint8_t> WrapOrdered(std::span<const uint8_t> message) const;
		bool OnOrdered(std::span<const uint8_t> body);

		struct RestampPacket
		{
			bool Rejected = false;
			bool Slewed = false;
		};

		std::optional<int64_t> Restamp(int slot, uint32_t senderMs, int64_t recvMs, RestampPacket& packet);
		int64_t UnwrapHostMs(uint32_t ms);
		std::vector<std::vector<uint8_t>> PackGroups(const std::vector<const Group*>& groups);
		void SendPackets(int slot, const std::vector<std::vector<uint8_t>>& packets);
		void QueueTrack(NetId id, int owner, int64_t timeMs, const std::vector<uint8_t>& data);

	private:
		Session& m_Session;
		ReplicationParams m_Params;
		MessageRouter* m_Router = nullptr;

		bool m_Seen = false;
		uint8_t m_Epoch = 0;
		uint32_t m_LocalSerial = 0;
		std::array<uint32_t, MAX_SESSION_SLOTS> m_SlotSerial{};
		std::array<bool, MAX_SESSION_SLOTS> m_SlotTaken{};
		std::array<SlotClock, MAX_SESSION_SLOTS> m_Clocks{};

		std::map<NetId, Object> m_Objects;
		std::deque<std::pair<NetId, double>> m_Free;
		uint32_t m_NextId = 1;
		std::set<NetId> m_Pending;
		std::set<uint32_t> m_LoggedSkips;

		SyncState m_SyncState = SyncState::Idle;
		double m_SyncProgress = 0.0;
		Partial m_Partial;
		std::array<SyncState, MAX_SESSION_SLOTS> m_SlotSync{};
		std::array<std::deque<OutboxMessage>, MAX_SESSION_SLOTS> m_Outbox{};
		std::array<size_t, MAX_SESSION_SLOTS> m_OutboxBytes{};
		std::array<bool, MAX_SESSION_SLOTS> m_EndPending{};
		std::array<bool, MAX_SESSION_SLOTS> m_WarnedSend{};
		std::array<double, MAX_SESSION_SLOTS> m_SlotProgress{};
		double m_LastUpdate = 0.0;
		std::array<bool, MAX_SESSION_SLOTS> m_SyncTimedOut{};
		std::array<size_t, MAX_SESSION_SLOTS> m_RelayBytes{};
		std::array<bool, MAX_SESSION_SLOTS> m_WarnedRelay{};

		std::vector<Event> m_Events;
		std::vector<TrackEntry> m_Tracks;
		std::vector<Group> m_Outgoing;
		std::vector<Group> m_Relay;

		uint64_t m_DroppedNotOwner = 0;
		uint64_t m_DroppedStaleOwner = 0;
		uint64_t m_DroppedUnknown = 0;
		uint64_t m_SkippedEntries = 0;
		uint64_t m_DroppedReordered = 0;
		uint64_t m_DroppedTimestamps = 0;
		uint64_t m_TracksOverflowed = 0;
		uint64_t m_OutgoingOverflowed = 0;
		uint64_t m_DroppedSyncing = 0;
		uint64_t m_RelayOverflowed = 0;
		uint64_t m_DroppedOrdered = 0;
		bool m_LoggedOutgoingOverflow = false;
		bool m_HasHostMs = false;
		int64_t m_HostMs = 0;
	};

}
