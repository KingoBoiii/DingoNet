# Replication

The replication core (`Replication.h`, `src/Replication.cpp`; issue #6, v0.4 phase 2; late join, issue #8, phase 4): host-assigned ids, owner-authoritative ownership, track relay, and a chunked world snapshot for a joiner. Engine-free; the engine maps `NetId`s to its own ids.

## API

- `Replicator(Session&, ReplicationParams)`, then `Register(MessageRouter&)` (the router the game feeds from `Session::TakeMessages`; the session's own `SetRouter` should be the same one, so `Sent` counts). Not copyable: the handlers hold `this`, so the router must outlive the `Replicator`, whose destructor takes its eight handlers off the router again (`MessageRouter::Remove`).
- Each frame: `Session::Update`, `router.Dispatch` per message, the game's simulation, `SendTracks`, then `Replicator::Update()` (the flush: it sends what `SendTracks` queued and, on the host, the relay), then `TakeEvents()` / `TakeTracks()`.
- `Spawn(kind, owner = HOST_SLOT, initial)` (host only; a client gets an error and `NO_NET_ID`), `Despawn(id)` (host only; an unknown id is a warning), `RequestOwnership(id)`, `ReleaseOwnership(id)`, `OwnerOf(id)` (-1 if unknown), `Owns(id)`, `ShouldApply(id)`. The three getters only read: they show the state as of the last `Update` or other call, which is where the session is polled.
- `SendTracks(time, entries)`: `time` is on `Session::Now()`; owned entries only. It sends nothing: it copies the surviving entries into one queued group (time, entries with their current `OwnerGen`), and the next `Update()` sends it, so call it before `Update` in the same frame. A not-owned entry, one over 255 bytes or one that fits no packet is skipped when queued, counted in `SkippedEntries()` and logged once per id and reason. A host with no seated clients queues nothing.
- Counters: `DroppedNotOwner()`, `DroppedStaleOwner()`, `DroppedUnknown()`, `SkippedEntries()`, `DroppedReordered()`, `DroppedTimestamps()`, `TracksOverflowed()`, `OutgoingOverflowed()`. `OutgoingOverflowed()` counts `SendTracks` groups dropped, oldest first, when more than 64 are queued without an `Update` (logged once). `Stats(TrackBatch).Sent` counts one per recipient packet.
- `TakeTracks` should run every frame: the queue holds 4096 entries, and past that the oldest quarter is dropped and counted.
- `TrackEntry { Id, Owner, Time (host seconds), Data }`.
- Late join: `GetSyncState()` (`SyncState::Idle/Syncing/Ready`; a host is `Ready` while connected), host-side `SlotSyncState(slot)` and `QueuedBytes(slot)`, counter `DroppedSyncing()`, events `Synced` and `SyncFailed` (`Event::Failure`: `Checksum`, `MissingChunk`, `Malformed`, `Timeout`). See "Late join".
- `ReplicationParams`: `FirstMessageId` (0xE0; at most 0xE8), `ReuseDelay` (5 s), `MinHold` (0.2 s), `AllowTransfer(slot, id, currentOwner)`, and for late join `ChunkBytes` (16 KB), `WorldStateBytesPerUpdate` (64 KB), `SyncTimeout` (15 s), `WriteWorldSettings(ByteWriter&)` and `WriteCurrentTrack(id, ByteWriter&)` (both host-side, both optional).
- `WithReplication(contentHash, params)` folds `k_ReplicationProtocol` (3) and `FirstMessageId` into the `ContentHash` (FNV-1a), so mismatched builds are turned away by the existing handshake check. Bump `k_ReplicationProtocol` whenever the messages below change.

## Wire

Ids `FirstMessageId + n`. `Register` claims +0..+7 and fails, with an error and nothing registered, if one is taken or `FirstMessageId` is above 0xE8. Decoding is strict: a short or over-long body, a `TrackBatch` with `GroupCount` 0 or a group with `Count` 0, a NetId 0 or an owner past `MaxSlots` is `DroppedMalformed` on the router and changes nothing (no group of a malformed packet is applied).

| n | Message | Dir | Delivery | Body |
|---|---|---|---|---|
| 0 | `Spawn` | `ToClients` | `Reliable` | NetId u16, Kind u16, Owner u8, OwnerGen u8, initial bytes (the rest) |
| 1 | `Despawn` | `ToClients` | `Reliable` | NetId |
| 2 | `RequestOwnership` | `ToHost` | `Reliable` | NetId, OwnerGen the client saw |
| 3 | `OwnerChanged` | `ToClients` | `Reliable` | NetId, Owner u8, OwnerGen (a grant, a release or a reclaim) |
| 4 | `OwnershipDenied` | `ToClients` (asker only) | `Reliable` | NetId, current Owner, OwnerGen |
| 5 | `ReleaseOwnership` | `ToHost` | `Reliable` | NetId, OwnerGen |
| 6 | `TrackBatch` | `Both` | `Unreliable` | GroupCount u8, per group: Time u32 ms, Count u8, per entry: NetId u16, OwnerGen u8, Length u8, bytes |
| 7 | `WorldState` | `Both` | `Reliable` | Part u8, then the part's body (below) |

`WorldState` parts (one id, because only +7 was free; #8's Tick and Seed are not in the core, a game puts them in its settings bytes):

| Part | Dir | Body after the part byte |
|---|---|---|
| 0 `Begin` | host to joiner | Epoch u8, HostTime u32 ms, ObjectCount u16, ChunkCount u16, TotalBytes u32, settings bytes (the rest) |
| 1 `Chunk` | host to joiner | Index u16, entries to the end: NetId u16, Kind u16, Owner u8, OwnerGen u8, InitialLength u16, initial bytes, TrackLength u8, track bytes |
| 2 `End` | host to joiner | ChunkCount u16, Crc32 u32 |
| 3 `Done` | joiner to host | empty |

`TotalBytes` is the sum of the chunks' entry bytes; `Crc32` is CRC-32 IEEE (reflected, polynomial 0xEDB88320, init and final xor 0xFFFFFFFF) over all chunks' entry bytes in order. Entries are in NetId order; a chunk holds at most `ChunkBytes` entry bytes, except that an entry larger than that gets a chunk of its own (an entry is never split). An empty world is a `Begin` with zero counts and an `End`, no chunk. Internally every message is capped at 65000 bytes to stay under a 64 KB TCP frame: `Spawn` refuses initial bytes over 65000, `ChunkBytes` is clamped to 1..65000 when used, and `WriteWorldSettings` output over 65000 bytes logs an error and `Begin` goes out with empty settings. A current track over 255 bytes is left out of the snapshot (error logged once per id).

## Authority and ownership

- Only the host spawns, despawns and assigns owners. Ids run 1..65535; a despawned id waits `ReuseDelay` and is then reused before a fresh id is taken (so a late track never lands on a new object).
- Arbitration is in arrival order on the host: grant if the object is the host's; else `AllowTransfer` when set (it replaces the `MinHold` rule, so a game that wants both checks it itself); else grant once `MinHold` has passed since the last owner change. A grant bumps `OwnerGen` (u8, wraps) and broadcasts `OwnerChanged`; a denial goes to the asker only. A request is arbitrated against the current state whatever generation the asker saw; a request from the current owner just gets an `OwnerChanged` back.
- The host's own `RequestOwnership` uses the same arbitration and is decided at once. A client keeps one pending request per id.
- `ReleaseOwnership` (client owner): `Owns` turns false at once, the host sets the owner to itself, bumps `OwnerGen` and broadcasts. A host owner has nothing to release.
- `OwnerGen` rides in every track entry. On the host a stale generation is `DroppedStaleOwner` (a previous owner's late packet), checked before ownership; the current generation from a non-owner is `DroppedNotOwner`; an unknown id is `DroppedUnknown`. A client applies an entry only if the id is known, the generation current and `ShouldApply`.
- Events fire on the peer that caused a change too, the host included: `Spawned`, `Despawned`, `OwnerChanged` (`Owner` = the new one), `OwnershipDenied` (`Owner` = the current one), and on the host `Reclaimed` (after the `OwnerChanged`).

## Relay and time

- All on `Session::Now()`. A group is one source's entries at one time. Each peer sends at most one `TrackBatch` packet per recipient per `Update` (more only when the groups pass `MaxUnreliablePayload()`): a client packs all its queued own groups into one packet to the host; the host sends each seated client one packet with its own queued groups first, then every relay group (in arrival order) whose source is not that client, and skips a client with nothing to receive. The host's queues are dropped after the flush, and with no seated client nothing is sent (singleplayer: 0 bytes). Relays coalesce only within one `Update`: a host that calls `Update` every render frame sends each client's relay as it arrives, a packet apiece. To get one packet per client per tick, the host calls `Update` only on its send tick (20 Hz for poses), which delays a relay by up to one tick.
- Packing: header 2 bytes (id, `GroupCount`), group header 5, entry overhead 4. When a group's next entry does not fit, the group ends there, the packet is sent and the group continues (same `Time`) in the next one; `GroupCount` and the entries of a group each cap at 255 and split the same way. Both halves of a split group carry the same `Time`.
- Receive: groups are processed in order. The host runs each group through the restamp on its own, queues the accepted entries for `TakeTracks` and relays the group as its own group (`Time` = restamped host ms) at the next `Update`. A client's `TakeTracks` `Time` is the group's time in seconds.
- Restamp (host, per slot): sample = receive ms minus sender ms (wrap-safe, int32); the estimate is the minimum over about 2 s (8 buckets of 250 ms); the first group takes its sample as the offset, later ones move it toward the estimate by at most 2 ms per packet (every accepted group of one packet shares that update); a slot's restamped time never goes back. Before sampling, a group whose sender stamp is older than the last one taken from that slot (wrap-safe) is dropped (`DroppedReordered`), and one whose sample is more than 5 s from the slot's offset is dropped (`DroppedTimestamps`; a packet counts at most once toward the 32 in a row after which the slot's clock starts over, so one packet of 255 far-off groups cannot reset it); the other groups of the packet are still applied. A restamp is capped at receive time + 1 s, so a hostile stamp cannot freeze the slot's clock. A client unwraps the u32 stamps against the last one it saw, so `TrackEntry::Time` keeps growing past 2^32 ms. State resets when the slot's `SeatSerial` changes. `RenderClockParams::Delay` must cover two hops for client-owned objects. Jitter can still reorder packets, so a client can see stamps out of order.

## Reclaim, epochs and polling

- The `Replicator` receives no session events; every public method and `Update` first polls: `GetEpoch()` (a change clears ids, ownership, the free list, pending requests, received tracks and the queued outgoing and relay groups, with no events and no messages: clients clear on their own epoch change, and the next `Spawn` is id 1 again), the local `SeatSerial` and `Connected()` (a lost or restarted session clears), and, on the host, each slot's `SeatSerial` and seat state.
- A slot whose seat changed hands or was vacated has every object it owned reclaimed: owner = host, `OwnerGen` + 1, `OwnerChanged` to the remaining clients (not the slot), `OwnerChanged` and `Reclaimed` events on the host. Any `LeaveReason` counts; a leave and a rejoin in one frame is caught by the serial.

## Singleplayer

`StartHost` on a `LoopbackTransport` with no client (`MaxSlots` 1 is fine): the host owns everything, events fire, nothing is sent.

## Late join

- **Flow.** When the host's `Replicator` first sees a seat (a join, a rejoin or a first `Poll` with clients already seated) it snapshots the world at once into `Begin`, the `Chunk`s and `End`, and queues them in that slot's outbox. Each `Update` drains every slot's outbox up to `WorldStateBytesPerUpdate` bytes (at least one message, so a message larger than the budget still goes out), which keeps a big world under TCP's 64 KB frame and 4 MB send-queue caps. A client enters `Syncing` when it is welcomed.
- **Ordering.** While a slot's outbox holds anything, every reliable replication message for it (`Spawn`, `Despawn`, `OwnerChanged`, `OwnershipDenied`) is appended behind it, so the joiner gets them after `End` in order and its view stays exact during churn. Once the outbox is empty, sends go out directly again. `Stats(...).Sent` counts such a queued reliable message when it is queued, and `Begin`/`Chunk`/`End` of a `WorldState` when they are sent. A failed send leaves the outbox as it is and drain retries on the next `Update` (one warning per sync). Tracks are unchanged (unreliable, sent to a syncing slot too).
- **Client.** `Begin` (its epoch must equal the session's, else ignored) clears the world silently (a `Begin` only follows an epoch, when the client's world is already empty) and starts or restarts `Syncing` from any state. Chunks are decoded strictly and buffered; at `End` the chunk count, object count, byte total and CRC must all match, and then the world is applied in one batch: state `Ready`, events `Synced` (`Owner` = the local slot, `Initial` = the settings bytes, so the game loads them first), then one `Spawned` per object, and a `TrackEntry` (time = `Begin`'s HostTime) per object that had a track; then `Done` goes to the host. Until `Ready` the client's `SendTracks` queues nothing and incoming track entries are dropped and counted in `DroppedSyncing()`.
- **Host.** `SlotSyncState(slot)` is `Syncing` from the snapshot until the joiner's `Done`, then `Ready` and a host-side `Synced` event (`Owner` = the slot); `Idle` for an empty seat. `QueuedBytes(slot)` is the outbox size. A leave frees both; a leave and a rejoin in one frame starts over with a new snapshot (the seat serial differs). `Done` exists because a client drops its queued messages on `Epoch`: an `End` that lands in the same `Session::Update` as a `BeginEpoch` is lost, and only the missing `Done` tells the host.
- **Epochs.** On a change the host drops every outbox and restarts the sync of each seated slot whose `Done` it has not had (a snapshot of the new, usually empty world); a `Ready` slot stays ready. A client drops its partial snapshot; `Syncing` stays `Syncing`, `Ready` stays `Ready`, and a `Begin` while `Ready` or `Idle` starts a new sync, so a second `Synced` after an epoch race is expected.
- **Timeout.** `SyncTimeout` counts from entering `Syncing` and restarts at every `WorldState` message (and on an epoch change), so a big world on a slow link is not cut off; no message for that long is `SyncFailed(Timeout)`.
- **Failures.** `SyncFailed` carries `Event::Failure` and the state goes back to `Idle` with nothing applied: `Checksum` (CRC mismatch), `MissingChunk` (a chunk index or the chunk count does not follow), `Malformed` (a chunk or an `End` that does not decode, or a count or byte total that is off; the handler also reports it malformed to the router), `Timeout`. A chunk or `End` with no sync in progress is ignored, so one failure raises one event. The game decides whether to `Stop`. A host receiving `Begin`/`Chunk`/`End`, a client receiving `Done` or an unknown part is malformed.
- **Known limits.** The budget does not see the transport's queue, so a link slower than `WorldStateBytesPerUpdate` times the update rate grows it (TCP drops the peer at 4 MB). The `Replicator` must be registered before the session starts, or the joiner's `Begin` finds no handler and times out. A host that calls `Update` rarely drains slowly (one budget per call).
