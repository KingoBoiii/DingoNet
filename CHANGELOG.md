# Changelog

## v0.6.0

- `Replicator::SetState` (#28): mutable per-object state that replaces the `Spawn` bytes in a joiner's snapshot; only the owner sets it, and a client owner's change goes through the host. `ReplicationParams::BroadcastState` forwards every change to every client; `StateChanged` event.
- `Replicator::SendOrdered`/`BroadcastOrdered` (#29): reliable game messages that wait in a joiner's outbox behind its snapshot and arrive on the client as `Ordered` events, in order with `Synced`, `Spawned` and `StateChanged`; the game dispatches them while it walks the events.
- World settings larger than a frame (#30): sent as `WorldState` `Settings` pieces after `Begin`, capped by `ReplicationParams::MaxWorldSettingsBytes` (1 MiB); the snapshot CRC covers them.
- Replication is protocol 4 (`Begin` carries `SettingsBytes` instead of the settings; new parts `Settings`, `State` and `Ordered`). The Opus pre-tag review (`.claude/reviews/2026-12-09-v0.6-review.md`, F1-F3 and nits) is fixed. `k_SessionProtocol` stays 2, so v0.6 and v0.5 sessions still meet, but their replication hashes differ and the handshake turns them away.
- 300 tests on Windows and Linux in Debug, Release and Distribution.
- Released `v0.6.0`, build 106, 2026-12-09.

## v0.5.0

- Phase 1 fakes: a fake Steam networking sockets (`tests/steam/FakeSteamSockets.{h,cpp}`: listen sockets, the connection state machine, poll groups, lanes, queued status callbacks, unreliable reorder and drop knobs) and a shared callback stub.
- Phase 2 `SteamSocketsTransport` (#5, `steam/` source drop): a connection-oriented `Transport` over `ISteamNetworkingSockets`, with a lane per delivery (`UnreliableSequenced` is really sequenced, `SequencedIsOrdered` true). A rejoin is a new connection, so #3's ignore window and hold are not needed. `SteamSocketsParams` includes `Clock` (null = `steady_clock`) and `SendBufferBytes` (default 4 MB). Details: `docs/steam.md`.
- Phase 3 sessions over the transport: rejoin, and loss/latency runs (reordering, 10 % unreliable loss, `Conditioner`) on a fake clock.
- Phase 4 `OnlineTransport` (`HostOnline`/`JoinOnline`): a `SteamSocketsTransport` while Steam is up, else a `UdpTransport` (also when Steam is up but `Listen`/`Connect` returns null). `SteamTransport` stays unchanged.
- The Opus pre-tag review (`.claude/reviews/2026-12-08-v0.5-review.md`, F1 High, F2-F4 Low, N1-N5) is fixed; the Sonnet review of the fixes (a double `CloseConnection`, the remote reading `Closed` instead of `Error`, weak tests) is fixed too.
- Source drop only: the core library and its API are unchanged. The session wire is unchanged (`k_SessionProtocol` stays 2, `k_ReplicationProtocol` stays 3); both ends must take the same transport. 290 core tests and 61 Steam tests (`--steam-sdk`, on a fake Steam) on Windows and Linux in Debug, Release and Distribution, plus the default build.
- Released `v0.5.0`, build 102, 2026-12-08.

## v0.4.0

- Phase 1 extension points: `TransportDecorator`, `Transport::Capabilities()`, `Transport::SetSessionStartTest`, the transport contract (`docs/transports.md`) and a shipped conformance kit, `<DingoNet/Testing/TransportConformance.h>`, run against every built-in transport. `SteamTransport` is `final`; a game wraps a transport instead of inheriting one.
- Phase 2 replication (#6): `Replicator` (`Replication.h`) over a `Session` and its router: host-assigned `NetId`s, owner-authoritative ownership (`OwnerGen`, `MinHold`, `AllowTransfer`), a track relay restamped into host time and coalesced per recipient, reclaim on leave, clearing on epochs. It takes eight message ids from `ReplicationParams::FirstMessageId` and folds `k_ReplicationProtocol` into the `ContentHash` (`WithReplication`). Details: `docs/replication.md`.
- Phase 3 poses (#7): `Pose<Bones>` (`Pose.h`, `Math.h`) with `Coord24`/`Quat32`/`Quat24` encodings (49 bytes for 12 bones), slerp `Interpolate`, hip-only `Extrapolate`. Details: `docs/pose.md`.
- Phase 4 late join (#8): a joiner gets the world as a chunked `WorldState` (Begin/Chunk/End/Done) from a per-joiner outbox, with `SyncState` and `Synced`/`SyncFailed` events on both sides.
- The Opus review (`.claude/reviews/2026-12-08-v0.4-review.md`, F1–F5) and the review of its fixes (R1–R3) are fixed. Behaviour changes for a game that sets `AllowTransfer`: it is now asked for host-owned objects too (unset, a client can still take any host-owned object at once). New: `ReplicationParams::RelayBytesPerSource` (8 KB of relayed tracks per client per host `Update`, excess dropped and counted by `RelayOverflowed()`), `Session::TransportLimits()`, chunk/spawn/settings sizes clamped to the transport's `MaxReliableBytes`, and a host-side sync timeout (`SyncFailed` on the host; a late `Done` still completes the sync).
- Known limits: the late-join budget doesn't see the transport's send queue (a slow link can grow TCP's or UDP's queue toward its 4 MB cap, which drops the peer); the `Replicator` must be registered before the session starts; the host must call `Replicator::Update` on its send tick for relays to coalesce, and `RelayBytesPerSource` is per `Update`.
- The session wire is unchanged (`k_SessionProtocol` stays 2); replication is protocol 3. 290 tests on Windows and Linux in Debug, Release and Distribution; `NetCheck` gained `--rep-host=`/`--rep-client=` (replication over UDP), checked Windows↔Linux.
- Released `v0.4.0`, build 92, 2026-12-08.

## v0.3.1

- Fixes issue #3: a player who left a Steam game could not rejoin the same lobby ("could not reach host"; on the host, "no Hello within 5 s"). Both sides leave the Steam session open after a `Bye`, so the rejoin's `Hello` came over that open session before the host's copy of the lobby listed the player again. `allowed` said no, so the host's `SteamTransport` dropped the `Hello`. The player's next ping then got through, which seated it as a connection that would never say `Hello`.
- A host's `SteamTransport` now holds a not-yet-listed user's messages from its `Hello` on (32 messages and 64 KB per user, 16 users) and its session request (64 users, a cap of their own) for up to 3 s, asks `allowed` again on each `Poll`, and passes them on in order once it says yes. Details: `docs/steam.md`.
- A source fix in `steam/` only: the library, the API and the session wire are unchanged (`k_SessionProtocol` stays 2). The fix works when the host runs it, whichever version the client runs.
- Released `v0.3.1`, build 74, 2026-12-08.

## v0.3.0

- Phase 1 bundles ENet 1.3.18 (commit `2662c0de`, MIT) into `DingoNet.lib`; its license ships as `THIRD_PARTY.txt`.
- Phase 2 `UdpTransport` on ENet with `Delivery::UnreliableSequenced` (a new enum value: a game's exhaustive `switch` over `Delivery` needs a case or a `default`). Details: `docs/transports.md`.
- Phase 3 LAN discovery, `LanHost` and `LanBrowser` (query/response over raw UDP, queries also sent to each interface's directed broadcast). Details: `docs/discovery.md`.
- The Opus review (`.claude/reviews/2026-10-27-v0.3-review.md`, F1–F8) is fixed (`.claude/reviews/2026-10-27-v0.3-review-fixes.md`).
- The session wire is unchanged (`k_SessionProtocol` stays 2). 191 tests on Windows and Linux; checked Windows↔Linux over UDP and by LAN broadcast in both directions.
- Released `v0.3.0`, build 67, 2026-10-29.

## v0.2.0

- Released `v0.2.0`, build 40, 2026-10-22.
- Phase 1 message registry (`Messages.h`), phase 2 session epoch (`k_SessionProtocol` 2: not wire-compatible with v0.1 sessions, which a v0.2 host rejects as `ProtocolMismatch`), phase 3 `Mirror.h` interpolation.
- The Opus review (`.claude/reviews/2026-10-22-v0.2-review.md`, F1–F7) and the review of its fixes (R1–R2) are fixed.

## v0.1.1

- Released 2026-10-22 as build 29.
- The Opus review of the whole v0.1 diff (`.claude/reviews/2026-10-22-v0.1-review.md`, 1 High, 2 Medium, 7 Low) and the 5 Low findings of the review of those fixes (R1–R5, same file) are fixed on `master`.
- Wire-compatible with v0.1.0, API additions only: `Session::Event::LastMessages` and `FromBye`.
- Headstone fetches it since PR #133 (2026-10-22).

## v0.1.0

- Released `v0.1.0`, build 11, 2026-10-14.
- Phases 1–5 in this repo; phase 6 merged into Headstone as PR #97 (2026-10-21), behind its premake `--dingonet` option (`HEADSTONE_DINGONET`; the default build keeps Headstone's own net layer in `src/Net/Legacy/`).
- Both of Headstone's gates for making DingoNet its default (its `dingonet-flag-plan.md` Phase 4) passed on 2026-10-21: the owner (Windows) and a friend (Linux build) played a Steam lobby on their own accounts, the first run of the Steam transport and of Windows↔Linux co-op.
- Headstone then deletes the old layer (Phase 5) after one Playtest upload with no net reports.
