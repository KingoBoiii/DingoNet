# Replication

The replication core (`Replication.h`, `src/Replication.cpp`; issue #6, v0.4 phase 2): host-assigned ids, owner-authoritative ownership, track relay. Engine-free; the engine maps `NetId`s to its own ids.

## API

- `Replicator(Session&, ReplicationParams)`, then `Register(MessageRouter&)` (the router the game feeds from `Session::TakeMessages`; the session's own `SetRouter` should be the same one, so `Sent` counts). Not copyable: the handlers hold `this`, so the router must outlive the `Replicator`, whose destructor takes its seven handlers off the router again (`MessageRouter::Remove`).
- Each frame: `Session::Update`, `router.Dispatch` per message, then `Replicator::Update()` (the host relays), then `TakeEvents()` / `TakeTracks()`.
- `Spawn(kind, owner = HOST_SLOT, initial)` (host only; a client gets an error and `NO_NET_ID`), `Despawn(id)` (host only; an unknown id is a warning), `RequestOwnership(id)`, `ReleaseOwnership(id)`, `OwnerOf(id)` (-1 if unknown), `Owns(id)`, `ShouldApply(id)`. The three getters only read: they show the state as of the last `Update` or other call, which is where the session is polled.
- `SendTracks(time, entries)`: `time` is on `Session::Now()`; owned entries only, packets of at most `MaxUnreliablePayload()`. A not-owned entry, one over 255 bytes or one that fits no packet is skipped, counted in `SkippedEntries()` and logged once per id and reason.
- Counters: `DroppedNotOwner()`, `DroppedStaleOwner()`, `DroppedUnknown()`, `SkippedEntries()`, `DroppedReordered()`, `DroppedTimestamps()`, `TracksOverflowed()`.
- `TakeTracks` should run every frame: the queue holds 4096 entries, and past that the oldest quarter is dropped and counted.
- `TrackEntry { Id, Owner, Time (host seconds), Data }`.
- `ReplicationParams`: `FirstMessageId` (0xE0; at most 0xE8), `ReuseDelay` (5 s), `MinHold` (0.2 s), `AllowTransfer(slot, id, currentOwner)`.
- `WithReplication(contentHash, params)` folds `k_ReplicationProtocol` (1) and `FirstMessageId` into the `ContentHash` (FNV-1a), so mismatched builds are turned away by the existing handshake check. Bump `k_ReplicationProtocol` whenever the messages below change.

## Wire

Ids `FirstMessageId + n`; `+7` is reserved for late join (#8). `Register` claims +0..+6 and fails, with an error and nothing registered, if one is taken or `FirstMessageId` is above 0xE8. Decoding is strict: a short or over-long body, a NetId 0 or an owner past `MaxSlots` is `DroppedMalformed` on the router and changes nothing.

| n | Message | Dir | Delivery | Body |
|---|---|---|---|---|
| 0 | `Spawn` | `ToClients` | `Reliable` | NetId u16, Kind u16, Owner u8, OwnerGen u8, initial bytes (the rest) |
| 1 | `Despawn` | `ToClients` | `Reliable` | NetId |
| 2 | `RequestOwnership` | `ToHost` | `Reliable` | NetId, OwnerGen the client saw |
| 3 | `OwnerChanged` | `ToClients` | `Reliable` | NetId, Owner u8, OwnerGen (a grant, a release or a reclaim) |
| 4 | `OwnershipDenied` | `ToClients` (asker only) | `Reliable` | NetId, current Owner, OwnerGen |
| 5 | `ReleaseOwnership` | `ToHost` | `Reliable` | NetId, OwnerGen |
| 6 | `TrackBatch` | `Both` | `Unreliable` | Time u32 ms, Count u8, per entry: NetId u16, OwnerGen u8, Length u8, bytes |

## Authority and ownership

- Only the host spawns, despawns and assigns owners. Ids run 1..65535; a despawned id waits `ReuseDelay` and is then reused before a fresh id is taken (so a late track never lands on a new object).
- Arbitration is in arrival order on the host: grant if the object is the host's; else `AllowTransfer` when set (it replaces the `MinHold` rule, so a game that wants both checks it itself); else grant once `MinHold` has passed since the last owner change. A grant bumps `OwnerGen` (u8, wraps) and broadcasts `OwnerChanged`; a denial goes to the asker only. A request is arbitrated against the current state whatever generation the asker saw; a request from the current owner just gets an `OwnerChanged` back.
- The host's own `RequestOwnership` uses the same arbitration and is decided at once. A client keeps one pending request per id.
- `ReleaseOwnership` (client owner): `Owns` turns false at once, the host sets the owner to itself, bumps `OwnerGen` and broadcasts. A host owner has nothing to release.
- `OwnerGen` rides in every track entry. On the host a stale generation is `DroppedStaleOwner` (a previous owner's late packet), checked before ownership; the current generation from a non-owner is `DroppedNotOwner`; an unknown id is `DroppedUnknown`. A client applies an entry only if the id is known, the generation current and `ShouldApply`.
- Events fire on the peer that caused a change too, the host included: `Spawned`, `Despawned`, `OwnerChanged` (`Owner` = the new one), `OwnershipDenied` (`Owner` = the current one), and on the host `Reclaimed` (after the `OwnerChanged`).

## Relay and time

- All on `Session::Now()`. A client's `TrackBatch` goes to the host only; the host queues the accepted entries for `TakeTracks` and in `Update` relays each received batch on its own (one batch per source, `Time` = restamped host ms) with `Broadcast(..., exceptSlot = source)`. A client's `TakeTracks` `Time` is the batch's time in seconds.
- Restamp (host, per slot): sample = receive ms minus sender ms (wrap-safe, int32); the estimate is the minimum over about 2 s (8 buckets of 250 ms); the first batch takes its sample as the offset, later ones move it toward the estimate by at most 2 ms per batch; a slot's restamped time never goes back. Before sampling, a batch whose sender stamp is older than the last one taken from that slot (wrap-safe) is dropped (`DroppedReordered`), and one whose sample is more than 5 s from the slot's offset is dropped (`DroppedTimestamps`; after 32 in a row the slot's clock starts over). A restamp is capped at receive time + 1 s, so a hostile stamp cannot freeze the slot's clock. A client unwraps the u32 stamps against the last one it saw, so `TrackEntry::Time` keeps growing past 2^32 ms. State resets when the slot's `SeatSerial` changes. `RenderClockParams::Delay` must cover two hops for client-owned objects. Jitter can still reorder packets, so a client can see stamps out of order.
- A host with no seated clients sends nothing (singleplayer: 0 bytes).

## Reclaim, epochs and polling

- The `Replicator` receives no session events; every public method and `Update` first polls: `GetEpoch()` (a change clears ids, ownership, the free list, pending requests and queued tracks, with no events and no messages: clients clear on their own epoch change, and the next `Spawn` is id 1 again), the local `SeatSerial` and `Connected()` (a lost or restarted session clears), and, on the host, each slot's `SeatSerial` and seat state.
- A slot whose seat changed hands or was vacated has every object it owned reclaimed: owner = host, `OwnerGen` + 1, `OwnerChanged` to the remaining clients (not the slot), `OwnerChanged` and `Reclaimed` events on the host. Any `LeaveReason` counts; a leave and a rejoin in one frame is caught by the serial.

## Singleplayer

`StartHost` on a `LoopbackTransport` with no client (`MaxSlots` 1 is fine): the host owns everything, events fire, nothing is sent.

## Known limit until #8

A client that joins after a `Spawn` never sees that object, and a track for an unknown id (its `Spawn` still in flight on another channel) is dropped and counted in `DroppedUnknown()`. Late join (`WorldState`, `SyncState`) is phase 4.
