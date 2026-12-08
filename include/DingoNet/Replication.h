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
	inline constexpr uint16_t k_ReplicationProtocol = 2;

	struct ReplicationParams
	{
		// Eight consecutive game-range ids on the game's router; the Replicator uses the first seven, the eighth is reserved.
		// At most 0xE8, or the eighth would reach the session's range.
		uint8_t FirstMessageId = 0xE0;
		// A despawned id is not handed out again for this long, so a late track never lands on a new object.
		double ReuseDelay = 5.0;
		// A client owner keeps an object at least this long before another peer may take it.
		double MinHold = 0.2;
		// Host: may `slot` take `id` from `currentOwner`? When set it replaces the MinHold rule; null: yes once MinHold has passed.
		// An object the host owns is always granted.
		std::function<bool(int slot, NetId id, int currentOwner)> AllowTransfer;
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
				Reclaimed
			};

			Kind Type = Kind::Spawned;
			NetId Id = NO_NET_ID;
			uint16_t ObjectKind = 0;
			int Owner = HOST_SLOT;
			std::vector<uint8_t> Initial;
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
			MsgCount
		};

		struct Object
		{
			uint16_t Kind = 0;
			int Owner = HOST_SLOT;
			uint8_t Gen = 0;
			double LastChange = 0.0;
			bool Releasing = false;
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

		uint8_t IdOf(Msg message) const { return static_cast<uint8_t>(m_Params.FirstMessageId + message); }
		bool HasRemotePeers() const;
		void SendTo(int slot, const std::vector<uint8_t>& bytes, Msg message);
		void SendAll(const std::vector<uint8_t>& bytes, Msg message, Delivery delivery, int exceptSlot = -1);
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
		bool m_LoggedOutgoingOverflow = false;
		bool m_HasHostMs = false;
		int64_t m_HostMs = 0;
	};

}
