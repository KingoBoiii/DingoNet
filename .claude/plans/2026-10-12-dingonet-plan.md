# DingoNet — a netcode library for DingoEngine games

The roadmap's **Networking & multiplayer** module (`ROADMAP.md:419-426`) starts life as a standalone
library, **DingoNet**, that games link. It is extracted from *Headstone*'s co-op, which already has a
working, soak-tested net layer (`src/Net/`, ~3k lines) wired into one game. It becomes an engine
module later (v1.0 of the library), once the API has survived a second game.

Anchors were read on Headstone `master` @ `69d53f9` and DingoEngine `master` @ `5ae1bae` (v0.9.0).
This file moves to the DingoNet repo (`.claude/plans/`) in phase 1 and is removed from the engine.

## Decisions (2026-10-12)

- **Name**: DingoNet, namespace `Dingo::Net`, headers as `<DingoNet/...>`.
- **Consumption**: a **prebuilt package**, laid out like the engine package Headstone vendors
  (`Headstone/scripts/fetch-engine.ps1`): release zips per configuration, unpacked to
  `vendor/DingoNet/{include, lib/<Config>, VERSION.txt}`.
- **Engine-free, always** (revised 2026-12-08): the `DingoNet` library includes no DingoEngine header
  and no glm, and it logs through a handler the game installs. There is no `DingoNet-Engine` library:
  the engine integration (a `NetLayer`, UUID ↔ `NetId` mapping) lives in the DingoEngine repo as an
  optional module that vendors the prebuilt package, the same way a game does. Everything that does
  not need `Scene`, `Entity`, glm or engine logging stays here, so a game without the engine gets it
  too.
- **Extension by composition** (2026-12-08): games and the engine plug in their own `Transport`
  implementations. The built-in transports stay `final`; a transport is extended by wrapping it in a
  `TransportDecorator` (as `Conditioner` wraps one), and a setting a game needs becomes a field of its
  `*Params` struct, never a virtual hook into its internals.
- **Cross-platform from v0.1** (2026-10-13, a hard requirement): Windows (MSVC, v145) and Linux
  (GCC ≥ 13, x86-64), the engine's two platforms. Every phase builds and passes its tests on both
  (Linux locally through WSL2); there is a package and a CI job for each. Rules:
  - Platform headers (`winsock2.h`, `sys/socket.h`, `unistd.h`) only under `src/Platform/`; public
    headers are plain C++20.
  - Time from `std::chrono::steady_clock`, never `QueryPerformanceCounter` or `clock_gettime` directly.
  - Socket errors map to one `SocketError` enum (`WSAEWOULDBLOCK` and `EAGAIN`/`EWOULDBLOCK` are both
    `WouldBlock`). Linux sends use `MSG_NOSIGNAL`: a send to a closed peer otherwise raises `SIGPIPE`
    and kills the game.
  - The engine's GCC rule applies: a member named after its type spells the type qualified.
  - macOS is not a target (the engine doesn't build there), but nothing may rule it out.
- **Its own repository** (2026-10-13): `KingoBoiii/DingoNet`, cloned beside the engine at
  `D:\Git\Github\KingoBoiii\DingoNet`. Its own code, issues, `CLAUDE.md`, `.claude/plans/` and
  `.claude/reviews/`; the engine repo never builds it, and from its networking module on it vendors
  the prebuilt package.
- **Its own versions**, independent of the engine's:
  - `VERSION` holds `major.minor`; CI appends the commit count as the build number and writes
    `include/DingoNet/BuildInfo.h` (`DN_VERSION_*`, `Dingo::Net::GetVersion()`), as the engine does.
  - Tags `vX.Y.Z` on release branches, a GitHub release per tag with the package zips.
  - The library version is not the wire version: the session layer's own handshake carries
    `k_SessionProtocol` (bumped only when DingoNet's session messages change), beside the game's
    protocol number and content hash. A patch release never changes the wire.
  - Engine compatibility: none on this side. The engine pins the DingoNet version it vendors, as
    Headstone does; DingoNet never pins an engine version.
- **Repo created** 2026-10-13 (public), phase 1 built and verified on Windows and Linux, not yet committed.

## What Headstone has today

**Liftable almost unchanged** (no game includes):
- `Net/Transport.h:29-44`: abstract `Transport` (`Send`/`Poll`/`Disconnect`/`Close`/`Describe`,
  byte counters), pumped once a frame, no threads. `PeerId` is `uint64_t`, `Delivery` is
  `Reliable | Unreliable`.
- `Net/TcpTransport.{h,cpp}`: non-blocking Winsock2, `TCP_NODELAY`, IPv4, a 4-byte LE length prefix,
  a 64 KB frame cap, a 4 MB send-queue cap, 16 connections. Read-before-send works around Windows
  dropping unread data (incl. the parting `Bye`) on reset (`TcpTransport.cpp:228-231`). Windows only.
- `Net/Conditioner.h`: wraps a transport with lag, loss and jitter for tests, on its own RNG stream.
- `Net/Session.{h,cpp}`: handshake (`Hello` → `Welcome | Reject`), seats (slot 0 = host), 1 Hz
  ping/pong with smoothed RTT, 5 s silence timeout, 5 s handshake timeout, `Bye`, `SetAccepting`,
  and `Joined/Left/Welcomed/Rejected/Lost` events. Game messages pass through tagged with a slot.
- In `Net/Protocol.{h,cpp}`: `ByteWriter`/`ByteReader` (`:70-125`; LE, bounds-checked with a sticky
  fail flag checked once via `Ok()`), the quantizers `Coord`/`Angle16`/`Angle8`/`Unit8`, `PeekType`,
  `CleanName`, and the session messages' encode/decode.
- `Net/SteamTransport.{h,cpp}` + `Platform/SteamLobby.{h,cpp}`: `ISteamNetworkingMessages` on
  channel 0, lobby-member allow-list, stale-queue drain on create (`SteamTransport.cpp:66-76`).

**Headstone-specific in `Session`** (what v0.1 parameterizes): `MAX_SLOTS = 4` (`Session.h:19`),
`PROTOCOL_VERSION` as a global (`Protocol.h:35`), literal English reason strings, `CleanName`'s
HUD-font charset, `__DATE__ __TIME__` as the build string, session message ids `>= 64`
(`Protocol.h:68`).

**Stays in the game**: the game messages in `Protocol.{h,cpp}`, `Game/Replication.*`,
`Game/HeadstoneNet.cpp` (1368 lines: dispatch `switch`, host shot validation, lobby flow, snapshot
build), `Net/Mirror.*` until v0.2 makes it generic.

**Lessons the library builds in**
1. Unreliable packets outlive state transitions (late snapshots after `RunStart` or on Game Over,
   `HeadstoneNet.cpp:583-593`; the `Life` counter; the dead-ID set). → a session **epoch** (v0.2).
2. Players read the transport's English error text. → **reason codes**, the game owns the strings (v0.1).
3. Steam drops a whole fragmented unreliable message. → `MAX_UNRELIABLE_BYTES = 1100` is a library
   constant and `Send` asserts on it (v0.1).
4. `PROTOCOL_VERSION` is bumped by hand for map layouts too (19 bumps; one merge left it stale,
   `Protocol.h:26`). → `Hello` carries a game-supplied **content hash** next to the version (v0.1).
5. Flags bytes are full and new fields append order-dependently. → not solved in v0.1; revisit with
   the message registry (v0.2).

## Versions

| Version | Scope | Done when |
|---|---|---|
| **v0.1 Extract** | Bytes, Transport, TCP (Winsock + POSIX), Loopback, Conditioner, Session (configurable), Steam as a source drop, Windows and Linux packages + CI | Headstone runs on the package with no gameplay change; its net tests and a 2-instance soak pass; DingoNet-Tests pass on both OSes, a Windows host and a Linux client included |
| v0.2 Structure | Message registry (replaces the dispatch `switch`), session epoch, generic `Mirror<T>` interpolation | Headstone dispatches through the registry, has no hand-written stale-packet guards, and builds its mirror on the toolkit |
| v0.3 UDP | `UdpTransport` on ENet, LAN discovery (`LanHost`, `LanBrowser`) | A Windows host and a Linux client find each other on a LAN and play over UDP without Steam |
| v0.4 Generic core | Extension points (`TransportDecorator`, `Capabilities`, a written transport contract, a shipped conformance kit), engine-free replication (#6), poses (#7), late join (#8) | A transport written outside the library passes the conformance kit; four clients replicate owner-authoritative objects and late-join over UDP at 10 % loss in the tests; Windows and Linux |
| v0.5 Steam sockets | `SteamSocketsTransport` over `ISteamNetworkingSockets` (#5): lanes, a sequenced `UnreliableSequenced`, admission by connection, a UDP fallback; plan: `2026-12-08-steam-sockets-plan.md` | #5's acceptance list passes; a Windows host and a Linux client play through Steam's relay |
| v0.6 Late-join state | What the engine module's late join (P6) needs: `Replicator::SetState` (#28), reliable game messages ordered after a joiner's snapshot (#29), world settings larger than 64 KB (#30); replication protocol 4 | A joiner sees state changed after spawn, game messages after its snapshot, and 200 KB of settings, in the tests on Windows and Linux |
| v1.0 Module | The engine's networking module, in the DingoEngine repo: vendors the package, adds a `NetLayer` and maps `IDComponent` UUIDs (`Scene::GetEntityByUUID`, `Scene.h:208`) to `NetId`s; 2–4 player co-op retrofitted onto a second example (the roadmap showcase) | Listed under the engine roadmap's Modules; the API has survived two games |

## v0.1 — Extract

One phase per run, one commit per phase. Phases 1–5 land in the new DingoNet repo, phase 6 in
Headstone.

### Phase 1 — repo skeleton
- `premake5.lua`: workspace `DingoNet`, configs `Debug`, `Release`, `Distribution` (the configs the
  engine package ships), x86_64, C++20, `staticruntime "Off"`, `toolset "v145"` on Windows (matches
  `Headstone/premake5.lua:24,88` so the game links both packages with one CRT); `premake5 gmake`
  with GCC ≥ 13 on Linux, outputs under `build/bin/<Config>-linux-x86_64/` like the engine's.
- `scripts/windows/{Generate,Build,Test}.bat` and `scripts/linux/{Generate,Build,Test}.sh` (2026-10-13: every script lives under `scripts/<platform>/`).
- Projects: `DingoNet` (StaticLib, `include/DingoNet/`, `src/`) and `DingoNet-Tests` (ConsoleApp).
- `.editorconfig` and a `CLAUDE.md` copied from DingoEngine's conventions (`CLAUDE.md:65-98`):
  `m_`/`s_` prefixes, UPPER_SNAKE constants, tabs, braces on new lines, load-bearing comments only.
- `include/DingoNet/Log.h`: `enum class LogLevel { Trace, Info, Warn, Error }`,
  `using LogHandler = void(*)(LogLevel, std::string_view)`, `SetLogHandler`. Default writes to stderr.
  The game routes it to `DE_INFO_TAG` etc.
- `VERSION` file (`0.1`) and a checked-in placeholder `include/DingoNet/BuildInfo.h` (`0.1.0`) that CI
  overwrites; `Dingo::Net::GetVersion()` reads it.

### Phase 2 — bytes
- `include/DingoNet/Bytes.h`: `ByteWriter`/`ByteReader` from `Protocol.h:70-125` and the quantizers,
  unchanged in encoding. No glm: callers pass floats.
- `PeekType` becomes `PeekU8`; message-type enums stay the game's.
- Tests: round-trip every primitive and quantizer at their edges; a truncated read sets the fail
  flag and returns zeros.

**As built (2026-10-13)**: `Bytes.h`/`Bytes.cpp`, 10 tests in `tests/BytesTests.cpp`, Opus-reviewed
(no code findings; its test and lifetime suggestions applied). Byte-identical to Headstone for every
input where Headstone's output was defined, pinned by a golden-bytes test of the rounding and wrap
boundaries. Deliberate differences:
- NaN encodes as 0 in `Coord`/`Unit8`, NaN and ±inf as 0 in the angles; ±inf `Coord`/`Unit8` clamp.
- `Coord` clamps before rounding: the same bytes for every value Headstone could round, and the
  clamped value (not `lround` overflow, unspecified, `LONG_MIN` on MSVC past ±21,474,836 m) beyond.
- `U32`/`U64` check every byte first, so a truncated read returns 0 (Headstone returned the low half).
- The reader holds a `std::span`; constructing one from a temporary vector (const or not) is deleted.
  A span or pointer to a temporary still dangles, as in Headstone.
- `PeekU8(std::span)` returns 0 for an empty packet; `ByteWriter::Clear()` added.

### Phase 3 — transports
- `Transport.h` as today, plus:
  - `PeerEvent::Reason` becomes `DisconnectReason` (`Closed`, `TimedOut`, `Refused`, `Reset`,
    `ConnectFailed`, `Error`) and `std::string Detail` for logs only.
  - `inline constexpr size_t MAX_UNRELIABLE_BYTES = 1100;`; `Send` logs an error and drops an
    oversize unreliable packet.
- `TcpTransport` moved, its socket calls behind `src/Platform/Socket.h` with two implementations:
  `WinSocket.cpp` (Winsock2, `WSAStartup` refcounted, `FIONBIO`) and `PosixSocket.cpp` (BSD sockets,
  `fcntl(O_NONBLOCK)`, `MSG_NOSIGNAL`). Premake picks one per system. The read-before-send order
  (`TcpTransport.cpp:228-231`) stays on both. Caps become `TcpParams` fields with today's values as
  defaults.
- `LoopbackTransport` (new): `CreateLoopbackPair(host, client)`, in-process queues, for tests and for
  playing through the whole pipeline solo (Headstone's `--net-loopback`).
- `Conditioner` moved as-is, wrapping any `Transport`.
- Tests, on Windows and on Linux: TCP host/client on `127.0.0.1` exchanging framed packets; a peer
  closing mid-send (no `SIGPIPE`, a `Disconnected` event); Loopback + Conditioner at 200 ms / 5 % loss
  delivering every reliable packet in order. Once by hand: a Windows host and a WSL2 client.

**As built (2026-10-13)**: `Transport.h`, `TcpTransport.h`, `LoopbackTransport.h`, `Conditioner.h`; sockets behind
`src/Platform/Socket.h` (`WinSocket.cpp` / `PosixSocket.cpp`, one per system, `Socket.cpp` shared); 22 tests in
`tests/TcpTests.cpp` and `tests/TransportTests.cpp`, passing on Windows and Linux, Debug and Release (about 2.4 s on
Windows, where a refused connect takes Windows' SYN retries; under 0.1 s on Linux). An Opus review's 12 findings
are fixed. The frame format, the caps and the read-before-send order are Headstone's; built without `MSG_NOSIGNAL`,
the Linux run dies of `SIGPIPE` (exit 141) in `TcpSocketSendsAfterAResetFailWithoutSigpipe`, the SIGPIPE coverage
(the transport reads first, so its own reads meet a reset before a send can).
Cross-OS: a WSL2 (NAT) host and a Windows client exchanged 200 echoed packets (`--tcp-host`/`--tcp-client` on
`DingoNet-Tests`); a Windows host was not tried, since the host firewall has no inbound rule for the WSL interface
and would block it (and prompt). Deliberate differences:
- `Send` takes `std::span<const uint8_t>` (a `std::vector` converts). `PeerEvent` carries a `DisconnectReason` and
  a `Detail` for logs instead of English text: `Refused` (RST on connect), `ConnectFailed` (anything else before
  connecting, the 5 s timeout included), `Closed` (FIN), `Reset` (reset or abort), `TimedOut` (`ETIMEDOUT` on a live
  socket), `Error` (bad frame, full send queue, other socket errors).
- `TcpTransport` has no `SetConditions` and no built-in conditioner: `Conditioner` is a `Transport` that owns the
  transport it wraps and conditions what is sent through it, so it works over Loopback (and Steam) too. It adds
  jitter (a reliable packet's release time never precedes the previous reliable one's), a `Seed`, a `Clock` hook
  (Headstone's `--net-loopback` drives its queue with the game's net clock) and a pass-through while inactive.
  Its `Disconnect`/`Close` release what it holds first, as Headstone's `HangUp` popped the link.
- The caps are `TcpParams` (same defaults); `DEFAULT_PORT` stays in the game; port 0 binds any free port and
  `GetPort()` reports it.
- A reliable packet over the frame cap is logged and dropped by the sender (Headstone sent it and the receiver
  dropped the connection as a bad frame); an unreliable one over `MAX_UNRELIABLE_BYTES` is logged and dropped by
  every transport. A bad incoming frame, a full send queue, a connection past `MaxConnections` and a failed
  `accept` now log a warning (Headstone was silent).
- A connect that fails at once returns a transport that reports `Refused`/`ConnectFailed` at its first `Poll`
  (Headstone returned null with an error); a bad address or a socket that can't be made still returns null.
- Linux listeners set `SO_REUSEADDR`; Windows keeps `SO_EXCLUSIVEADDRUSE`. Sent bytes leave the queue once per
  `Poll` instead of after every `send` call (the same bytes, no quadratic erase).
- `LoopbackTransport` is new: `Listen()`, `Connect(host)` (many clients), `CreateLoopbackPair()`; it has no frame
  cap, so a reliable packet over 64 KB passes there and is dropped over TCP.
- `Disconnect` flushes the whole queue over later `Poll`s and shuts our side only once it is empty (Headstone sent
  once without waiting and cleared the rest, cutting a big parting frame); `Close` flushes for at most 0.25 s.
- Reads are capped at `MaxReadBytesPerPoll` (256 KB) per connection per `Poll` (Headstone read until `WouldBlock`, so
  a flooding peer could stall a frame); the queue cap is checked after the flush, not before; `MaxConnections`
  counts live connections only, so a kicked player can reconnect while the old socket lingers.
- Sockets are close-on-exec / not inheritable; durations are clamped (NaN 0, at most 1e6 s) before the chrono cast.
- `Conditioner` drops what it holds for a peer the inner transport reports lost, and orders a reliable packet after
  the previous one only while that one is still held (a clock that jumps back doesn't stall it).

### Phase 4 — session
- `SessionParams`:
  - `int MaxSlots = 4` (1–32; seats become a `std::vector`)
  - `uint16_t Protocol`, `uint32_t ContentHash` (game-computed, e.g. over map layouts)
  - `std::string Build` (informational, logged on mismatch)
  - `double Timeout = 5.0`, `PingInterval = 1.0`, `HandshakeTimeout = 5.0`
  - `std::function<std::string(std::string_view)> NameFilter` (default: printable ASCII, 16 chars)
- Reasons become codes: `RejectReason { ProtocolMismatch, ContentMismatch, NotAccepting, Full }`,
  `LeaveReason { Bye, TimedOut, Kicked, TransportLost }`. `Event` carries the code plus the
  transport's `Detail`.
- Session message ids move to `0xF0–0xFF`; games own `0x00–0xEF`. `Hello` gains `ContentHash`.
  This is a wire change: Headstone bumps to protocol 20 in phase 6.
- The session messages' encode/decode move here from Headstone's `Protocol.cpp`.
- Tests: handshake, full (MaxSlots + 1 clients), protocol and content mismatch, `SetAccepting(false)`,
  timeout via a frozen Conditioner, `Bye`, churn (join/leave 100×) — all over Loopback.

**As built (2026-10-13)**: `Session.h`, `src/Session.cpp`, the wire in `src/SessionMessages.{h,cpp}`; 27 tests in
`tests/SessionTests.cpp` (62 in all), passing on Windows and Linux, Debug and Release, adding about 0.2 s (time comes
from `SessionParams::Clock`; one handshake, two game messages and a `Bye` go over TCP on 127.0.0.1). Wire, all
little-endian: `Hello` F0 `u16 k_SessionProtocol, u16 Protocol, u32 ContentHash, str name, str build`; `Welcome` F1
`u8 slot, u8 maxSlots, str hostName, u8 n, n × (u8 slot, str name)`; `Reject` F2 `u8 RejectReason, u16 session, u16
protocol, u32 content, str build` (the host's); `Ping`/`Pong` F3/F4 `u32 ms`; `Bye` F5 `u8 LeaveReason` (`Bye` or
`Kicked`); `SeatJoined` F6 `u8 slot, str name`; `SeatLeft` F7 `u8 slot, u8 LeaveReason`. Golden bytes pin `Hello`,
`Welcome` and `Reject`. Deliberate differences from Headstone:
- `Update()` takes no time: `steady_clock`, or the `Clock` hook (Headstone passed `WallSeconds()`). `HandshakeTimeout`
  is its own setting; a client's runs from `StartClient` and restarts at the transport's `Connected` (Headstone's
  started only at `Connected`, so a transport that never reported it relied on its own connect timeout).
- Clients learn the roster: `Welcome` lists the other seated clients and the host sends `SeatJoined`/`SeatLeft`, so a
  client gets `Joined`/`Left` for the other clients and `SlotTaken`/`NameOf`/`SeatedCount` are right on every machine
  (Headstone's clients knew only seat 0 and their own, and learnt the rest from its `LobbyState`). Phase 6: Headstone's
  `Joined`/`Left` handler takes them on clients too (its `HostBroadcastLobby` is host-only already; `m_Players.Join`
  on a client is new).
- `Kick(slot)` is new (sends `Bye(Kicked)`; `Left(Kicked)` on the host and the other clients, `Lost(Kicked)` on the
  kicked one). `Bye` carries a reason byte; Headstone's was the bare id.
- `Reject` carries a code and the host's versions and build instead of English text; `Detail` holds both sides'
  versions for the log. A `Hello` whose session protocol differs is turned away (`ProtocolMismatch`) without
  decoding the rest. `Lost` with `Slot` -1 is Headstone's "could not reach the host".
- `NameFilter` runs on the session's own name and on every name a client receives (the host's, the roster), not only
  on a `Hello`; Headstone sent its own name raw. `Welcome` carries the host's `MaxSlots`: a client adopts a smaller
  count and turns a larger one away (`Rejected(ProtocolMismatch)`, then a `Bye`), so no slot past its own arrays.
  Roster joins carry `Event::Existing`; `Event::Transport` holds the transport's `DisconnectReason` on `TransportLost`.
- Decoding is strict (trailing bytes fail too) and every malformed, wrong-side or unknown session packet is logged as
  a warning and dropped (Headstone dropped silently, and an unknown id ≥ 64 reached the game as a game message).
  A slot outside the seats, a duplicate roster slot or a `Welcome` for slot 0 is malformed. A pong timestamp from the
  future is ignored; the smoothed RTT starts from its first sample even when that is 0 ms.
- A game `Send`/`Broadcast` whose first byte is in `0xF0–0xFF` logs an error and is dropped.
- `SetParams` is refused while active (`SetProtocol` still works at any time, for `--net-proto`); the destructor
  calls `Stop()`; `PeerCount()`, `MaxSlots()`, `IsAccepting()` and `GetParams()` are new.
- After an Opus review (11 findings, all fixed): the transport's events run in order per id (a disconnect followed
  by a connect of the same id, a SteamID back, drops the old peer before the new one's packets; a plain disconnect
  still waits for the packets), and a packet from an untracked peer makes the host `Disconnect` it; a slot's queued
  game messages are dropped with its `Left`, so none reaches the next occupant; bad session packets warn once per
  peer, problem and id, and a host hangs up (`Bye(Kicked)`) after 32; a peer's build is cut to 64 printable ASCII
  before it reaches `Detail`; `PingInterval` is clamped to `Timeout / 2`; `Describe` lists only measured round
  trips; `SessionParams::UnseatedPacket` lets a host answer a game-range packet from an unseated connection (an
  older wire's Hello) with a raw reply before hanging up, where otherwise that client only times out. A `Bye` from an
  unseated peer is ignored (the handshake timeout or the transport's disconnect clears it).
- The timeout tests freeze one side with the clock hook instead of a frozen `Conditioner`: a `Conditioner` releases
  what it holds when its owner hangs up, so the side that times out second always reads that as `TransportLost`.

### Phase 5 — package and CI
- `scripts/windows/Package.bat`: builds each config, merges nothing (no vendor libs), zips
  `DingoNet-<ver>.<build>-<Config>-windows-x86_64.zip` with `DingoNet.lib`, `.pdb`, `include/`,
  `steam/`, `VERSION.txt`; `scripts/linux/Package.sh` does the same on Linux into
  `DingoNet-<ver>.<build>-<Config>-linux-x86_64.zip` with `libDingoNet.a`.
- **Steam ships as source** in `steam/SteamTransport.{h,cpp}`: the game compiles it against its own
  Steamworks SDK. The package and its CI need no Steam SDK, and a non-Steam game ignores the folder.
  `SteamManager` is replaced by an `ISteamNetworkingMessages*` passed in; lobby code stays in the game.
- `.github/workflows/release.yml` on a `v*` tag, mirroring the engine's `build-release.yml`, with a
  Windows and an Ubuntu job.
- `DingoNet-Tests` runs in CI on every push, on `windows-latest` and `ubuntu-latest`.

**As built (2026-10-13)**: pushed as `257f93e`, Opus-reviewed (1 High, 2 Medium, 8 Low, all fixed);
the first CI run passed all six jobs. Differences from the spec above:
- Zips are `DingoNet-<MAJOR.MINOR.PATCH>.<build>-<Config>-<os>-x86_64.zip` (the engine's `<tag>.<commits>`
  naming, so `fetch-dingonet.ps1` can mirror `fetch-engine.ps1`); no `.pdb` (`/Z7` embeds symbols).
- `release.yml` runs when a release is published (changed from a `v*` tag push on 2026-10-14), and by hand (`workflow_dispatch`, `tag` input), creating the release when it is
  missing, since the owner creates engine releases by hand after tagging.
- CI's Windows jobs build with v143 (`WINDOWS_TOOLSET`), like the engine's; built and warning-free
  locally with VS 2022 in all three configs.
- `SteamTransport::Create` takes a `log` callback and an `isAlive` hook (Headstone checked
  `SteamManager::IsAvailable()`); close reasons map to `ConnectFailed` rather than `Refused`; send
  results are checked; a peer we disconnected is ignored for 1 s instead of reappearing (3 s at first; the phase 6 review showed it swallowed a quick rejoin).

### Phase 6 — Headstone on DingoNet (Headstone repo)
- `scripts/fetch-dingonet.ps1`, modelled on `fetch-engine.ps1`, with a `-Source <path>` switch that
  builds a local DingoNet checkout instead (the inner loop while both change).
- `premake5.lua`: include `vendor/DingoNet/include`, link `DingoNet`, add
  `vendor/DingoNet/steam/*.cpp` under `HEADSTONE_STEAM`.
- Delete `Net/Transport.h`, `TcpTransport.*`, `Conditioner.h`, `Session.*`, `SteamTransport.*`; strip
  `ByteWriter`/`ByteReader`/`CleanName`/session messages from `Protocol.*`.
- Install the log handler, pass `SessionParams { MaxSlots = 4, Protocol = 20, ContentHash = <map hash>,
  NameFilter = CleanName }`, map `RejectReason`/`LeaveReason` to the existing translated strings.
- `PROTOCOL_VERSION = 20` (session ids moved, content hash added). From here map layouts change the
  content hash, not the protocol version.
- **Verify** (Headstone's own tools): `--net-selftest`; `--net-loopback=100,5`; two instances via
  `capture.ps1` with join, leave, `kill` and `freeze`; `--net-churn`; the 20-minute soak at 200 ms /
  5 % loss from `coop-plan.md`; one Steam lobby session between two accounts (manual).
- Headstone itself stays Windows-only for now (it links `Bcrypt` and builds only with MSVC); DingoNet's
  Linux side is proven by its own tests in phases 3–5, not by Headstone.

**As built (2026-10-13)**: Headstone `feat/dingonet` @ `4da5842` (worktree
`Headstone/.claude/worktrees/dingonet`), committed, not pushed (Headstone pushes only when asked).
Opus-reviewed (1 High, 1 Medium, 6 Low; all fixed or noted). No DingoNet API change was needed; the
review led to two DingoNet fixes (`23c2c2c` scripts no longer pause when called with arguments,
`1c99543` the Steam ignore window is 1 s).
- `ContentHash` = `World::LayoutHash`, over the map builders' exact inputs (prop fields, mesh bounds,
  AddBox/AddCircle/AddRiseSpot arguments, map constants, `Tuning::ENEMY_RADIUS`), computed once behind
  the loading screen (58–92 ms). Map code uses `Layout::Sin/Cos/Atan2/...` (`MapKit.h`, `+ - * /` and
  `sqrt` in double) because the x64 CRT's trig takes an FMA path on some CPUs, which could give two
  players on one build different hashes.
- `UnseatedPacket` answers a protocol-19 Hello (id 0x40) with the old Reject bytes, so an old client
  sees "VERSION MISMATCH". The reverse (a new client, an old host, over TCP) still times out; Steam
  lobbies catch it first through their `proto` data.
- Clients now get join/leave toasts for other clients (`Existing` roster entries toast nothing); the
  mirror re-seats only slots the session lists, which ended a 2 s "PLAYER N" flicker after a leave.
- Verified hidden: `--net-selftest`, `--loc-selftest`, `--net-loopback=100,5`, 2- and 3-player TCP
  co-op with a kill, `--net-churn`, a `--net-proto=19` client. Open: the 20-minute soak, the
  two-account Steam session, and Headstone's CI, which 404s until a DingoNet `v0.1.0` release exists
  (`fetch-dingonet.ps1` pins the version and build in two lines).

**Released (2026-10-14 to 10-21)**: `v0.1.0` published 2026-10-14 from `b815b9e` (build 11; the release
workflow built and uploaded all six zips). Headstone merged phase 6 as PR #97 on 2026-10-21, but behind a
premake option, `--dingonet` (`HEADSTONE_DINGONET`): the default build keeps Headstone's own net layer in
`src/Net/Legacy/` until the DingoNet build passes a two-account Steam session and Windows↔Linux co-op
(Headstone's `dingonet-flag-plan.md`, Phases 4–5). Both builds share protocol 20, the content hash and
`Layout::` trig; Headstone's Linux build fetches the Linux zip (`fetch-dingonet.sh`). The owner (Windows) played the
`--dingonet` build with a friend on the Linux build on 2026-10-21, through a Steam lobby on their own accounts,
and it worked as expected: the first run of the Steam transport, on both OSes, and of Windows↔Linux co-op.
That passes both of Headstone's Phase 4 gates.

**v0.1.1 (2026-10-22)**: the Opus review of the whole v0.1 diff (`.claude/reviews/2026-10-22-v0.1-review.md`:
1 High, 2 Medium, 7 Low) fixed on `master`, one commit per finding, not yet tagged. Wire-compatible with
v0.1.0 (`k_SessionProtocol` stays 1, golden bytes unchanged); the one API addition is
`Session::Event::LastMessages`. Session: a host sends `Bye(TimedOut)` before every timeout drop and Pongs
only seated peers (a Steam client it timed out no longer stays "connected" forever); a `Hello` from a seated
peer frees the seat and joins fresh (a Steam rejoin under the same SteamID); a leaver's queued messages move
onto its `Left`; a host keeps at most 16 connections waiting for a `Hello`. TCP's `MaxConnections` defaults
to 64. `SteamTransport` makes no Steam call while `isAlive` is false and is inert after `Close`, tested by
`DingoNet-SteamTests` (`--steam-sdk`, a fake `ISteamNetworkingMessages`). The Linux library is `-fPIC`; the
`.bat` files pause only under Explorer. Tests: 62 → 71 on both OSes, plus 5 Steam tests.

A second review of those fixes (same file, R1–R5, 5 Low) is fixed too: a timeout `Bye` only to seated peers,
joiners kept through a connection flood with lingering sockets capped, a session `Hello` ending Steam's 1 s
ignore window, `Session::Event::FromBye` (the second API addition) and two TCP tests that skip rather than
flake. Tests: 75 on both OSes, plus 6 Steam tests.

**Estimate**: phases 1–5 about a day and a half of agent time, Linux included; phase 6 about half a
day plus the manual two-machine Steam check.

**Who does it** (per the global delegation rules): Opus for phases 3, 4 and 6 (transport, session,
wire change — high-risk netcode); Sonnet for phases 1, 2 and 5; an Opus review of the v0.1 diff
before the first tag.

## v0.2 — Structure (planned 2026-10-22)

Three engine-free pieces, each from a pattern Headstone hand-rolls today. All are opt-in, so a game on
v0.1's API keeps compiling; only the epoch changes the wire.

**What Headstone does today** (`main` @ `b81e3f6`)
- **Dispatch**: `HeadstoneLayer::OnNetMessage` (`HeadstoneNet.cpp:424-760`) is one `switch` over 15
  `MsgType`s. Every case repeats the same three things: decode, check the direction (`if (!host ...)`),
  check the screen. A second `switch` (`:1354`) does the loopback path. Encoding is per-message free
  functions in `Protocol.cpp` (1098 lines).
- **Stale packets**: unreliable messages outlive run changes. Headstone guards by hand in four places:
  - Snapshots dropped on menus and the Game Over card (`:576-588`).
  - The host sends none from Game Over (`:791`).
  - Clients send no `PlayerState` from Game Over (`:1211`).
  - A per-player `Life` counter catches respawns (`:435`).
  Each guard was added after a bug (Instant Restart D3, 2026-10-01).
- **Mirror**: `Net/Mirror.{h,cpp}` (352 lines) is already half generic. It has per-id tracks of host-time
  samples, a render clock `DELAY` (0.1 s) behind, at most `MAX_EXTRAPOLATE` (0.15 s) of extrapolation,
  a `STALE` (2 s) forget and a `HISTORY` (1 s) trim. On top sit the game-specific parts: deaths that
  fall due at render time, a stepped header/pickups timeline, and `Settle()` for Game Over.

### Phase 1 — message registry (~3 h, Sonnet)

`include/DingoNet/Messages.h`, header-only templates over `Bytes.h`:
- A message type declares its id, direction and delivery, and how to write and read itself:
  ```cpp
  struct PlayerState
  {
      static constexpr uint8_t Id = 3;
      static constexpr Direction Dir = Direction::ToHost;     // ToHost, ToClients, Both
      static constexpr Delivery Send = Delivery::Unreliable;
      void Write(ByteWriter& w) const;
      bool Read(ByteReader& r);
      ...fields
  };
  ```
- `Encode(msg)` writes the id and the body. An unreliable message over `MAX_UNRELIABLE_BYTES` fails
  there, at the sender, with the message's name in the log.
- `MessageRouter`:
  - `router.On<PlayerState>([](int slot, const PlayerState& m) { ... })` registers a handler.
  - `router.Dispatch(slot, data, isHost)` peeks the id, drops a message arriving at the wrong side,
    decodes, and calls the handler.
  - It counts per id: received, sent, bytes, dropped for direction, dropped as malformed. That is the
    data for a net-debug HUD.
  - An id registered twice, or one in `0xF0-0xFF`, is an error at registration.
- `Session::Send(slot, msg)` / `Broadcast(msg)` overloads take a message and use its declared delivery.
- The wire is whatever `Write` writes, so Headstone's existing encodings move over byte for byte.
  Its golden-bytes tests keep passing.
- Tests:
  - round trip;
  - wrong-direction drop;
  - truncated and trailing-byte drops;
  - the oversize unreliable message;
  - duplicate and reserved ids;
  - counters.

**As built (2026-10-22)**: `Messages.h`, `src/Messages.cpp`; 93 tests in all, 18 of them new in `tests/MessageTests.cpp`. No wire change (`k_SessionProtocol` stays 1).
- A `NetMessage` concept (default-constructible; `Id` an integer or enum 0-255, static_asserted; `Dir`, `Send`, `Write`, `Read`; optional `Name`, else the hex id in logs). `Encode(msg)` returns `std::optional<std::vector<uint8_t>>`: `nullopt` plus an error naming the message for an oversize unreliable one or a reserved id.
- `MessageRouter`: `On<T>(handler)` (false plus an error for a duplicate or reserved id), `Dispatch(slot, data, isHost)` (true if a handler ran; unknown id, empty data, wrong side, short read or trailing bytes are dropped), `NoteSent<T>(bytes)`, `Stats(id)`, `Registered`, `KnownIds` (handler or sent), `NameOf`, `DroppedUnknown`, `ResetStats`. The 256-entry table is on the heap, allocated once, so a handler may call `On` and `Dispatch`; the router is not copyable or movable.
- `Session::SetRouter(MessageRouter*)` (not owned, null = none), typed `Send(slot, msg)` / `Broadcast(msg, exceptSlot)` in the message's delivery. A host sending a `ToHost` message or a client a `ToClients` one logs an error and drops it. The span `Send` now returns `bool` and `Broadcast` an `int` (seats reached); callers ignoring them compile as before.
- Counters: `Received`/`BytesIn` only when a handler ran; bytes include the id byte; `Sent`/`BytesOut` only for a packet handed to the transport, one send per `Broadcast` that reached a seat; direction and malformed drops per id; there is no router `Encode`.
- Beyond the plan: `SetRouter` (counters need the router in the send path); the reserved-id refusal is a runtime error, not a `static_assert`, so it stays testable; `FIRST_SESSION_MESSAGE`/`IsSessionMessage` moved from `Session.h` to `Messages.h`; handlers must be copyable (stored in a `std::function`).

### Phase 2 — session epoch (~3 h, Opus; wire change)

- The host calls `Session::BeginEpoch()` at every state change where old packets must die: run start,
  Game Over, back to the lobby.
- The epoch is a `u8` the host bumps and sends reliably as a new session message `Epoch` (`0xF8`).
  Clients raise `Event::EpochChanged`.
- With `SessionParams::Epochs = true`, every game message travels as `Stamped` (`0xF9`): `[0xF9][epoch][game bytes]`.
  - The receiver drops any stamp that isn't its current epoch, both older and not yet announced.
  - The game sees the same bytes as today; the session strips the stamp.
  - Reliable messages are stamped too: a client's reliable sent before it saw the new epoch is just
    as stale.
  - Queued messages from the old epoch are dropped at `BeginEpoch` (host) or `Epoch` (client).
- **Cost:**
  - 2 bytes per game message.
  - The game's unreliable limit becomes `Session::MaxUnreliablePayload()` = 1098. Headstone's
    snapshot parts reach about 1092 bytes, so its room formula shrinks by 2.
- `k_SessionProtocol` goes 1 → 2. Hello's leading session protocol already lets a v0.1 and a v0.2 peer
  turn each other away with `ProtocolMismatch`, as v0.1 designed for.
- The same bump also fixes v0.1 review F4: `SeatLeft` carries the leaver's `DisconnectReason`, so
  `Event::Transport` is right on clients too.
- Epochs replace Headstone's four run-change guards. They do not replace `Life`: a respawn is
  per-player and not a session-wide change.
- Tests over a `Conditioner` with jitter, so unreliable messages overtake reliable ones:
  - a straggler from the old epoch is dropped on both sides;
  - a new-epoch packet that beats its `Epoch` message is dropped;
  - queued messages are cleared;
  - the `u8` wraps;
  - with `Epochs = false` the game-message bytes on the wire are exactly v0.1's (`Welcome` and `SeatLeft` changed under protocol 2, and `Send` now refuses an oversize unreliable packet and returns whether it was sent);
  - a v0.1 peer gets `ProtocolMismatch`.

**As built (2026-10-22)**: `Session.h`, `Session.cpp`, `SessionMessages.{h,cpp}`; 17 new tests (`tests/EpochTests.cpp` 13, `SessionTests.cpp` 4), 110 in all, Debug and Release on Linux.
- Wire, `k_SessionProtocol` 2 (Hello and Reject layouts unchanged):
  - `Welcome` = `F1 slot maxSlots epochsOn(0|1) epoch hostName n (slot name)*`
  - `SeatLeft` = `F7 slot LeaveReason DisconnectReason`; the transport byte must be `Closed` unless the leave is `TransportLost`, else malformed (the host sends it that way)
  - `Epoch` = `F8 epoch`; `Stamped` = `F9 epoch game...` (game bytes non-empty)
- The host's `Epochs` rules: a client adopts the flag and epoch from the `Welcome`; its own param is only a hint for `MaxUnreliablePayload()` until then. A client never stamps or accepts a stamp before it is welcomed.
- `BeginEpoch()`: host with `Epochs` only, else a warning and nothing; bumps the `u8` (wraps), sends `Epoch` reliably to every seat, drops the `TakeMessages` queue and the `LastMessages` of `Left` events not yet taken. A client's `Epoch` does the same and raises `EpochChanged` (`Event::Epoch`). `GetEpoch()`, `EpochsOn()`, `StaleDropped()` (debug counter).
- Stale stamps (older or not yet announced) are dropped silently, counted in `StaleDropped()`, never toward the 32-bad hang-up. An unstamped game packet from a seated peer with epochs on, a `Stamped` shorter than 3 bytes or carrying a session id, and a `Stamped`/`Epoch` where epochs are off are malformed/unexpected (warned once per peer and id as `0xF9`/`0xF8`). A `Stamped` from an unseated host peer is unexpected (older wires never stamp); its raw packets still reach `UnseatedPacket`.
- `MaxUnreliablePayload()` = 1098 with epochs on, else 1100. The session now checks the unreliable limit itself in both modes: an oversize span `Send` returns false (the transport used to drop it silently); typed sends name the message and count nothing. An empty packet is refused (error) with epochs on; with epochs off the wire is v0.1's, byte for byte.
- Compatibility tests: a v0.1 Hello (protocol 1) at a v0.2 host gets `Reject(ProtocolMismatch)` and a hang-up (no `Bye`, as in v0.1); a v0.2 client given a hand-written v0.1 `Reject` raises `Rejected(ProtocolMismatch)` at once. A v0.1 host compares Hello's leading session protocol first and rejects a protocol-2 Hello the same way.
- Source compatibility, the one note: `Event::Kind::EpochChanged` is new, so a v0.1 game's exhaustive `switch` over `Event::Kind` fails under `-Wswitch` with `-Werror` (GCC, clang; MSVC's C4061/C4062 are off by default) until it adds a case or a `default`.
- Contract (v0.2 review F1, F2, F3): `BeginEpoch()` first, then the new state's messages (a message sent before it may be dropped); events before messages each frame (`TakeEvents`, then `TakeMessages`); `MaxUnreliablePayload()` follows `Params.Epochs` before the session starts.
- Beyond the plan: the stale counter, `EpochsOn()`, the 0xF9/0xF8 warning ids, the strict `SeatLeft` combination, the empty-packet refusal. Whether a same-SteamID rejoiner's old traffic dies is the game's call (`BeginEpoch`).

### Phase 3 — the mirror toolkit (~3 h, Opus)

`include/DingoNet/Mirror.h`, header-only, no glm. The game supplies `Interpolate(const T& a, const T& b,
double t)` (found by ADL) and, for extrapolation, `Extrapolate(const T& a, const T& b, double t)`, `t` > 1.

| Piece | What it does | Headstone today |
|---|---|---|
| `RenderClock` | Host-time estimate from snapshot stamps (`HostNow`), render time `Delay` behind it, `Settle()` (hold at the host's last word) | `m_LatestHostTime`, `m_RenderTime`, `Settle` |
| `Tracks<Key, T>` | Per-key sample history; `Sample(key, renderTime)` interpolates, extrapolates up to `MaxExtrapolate`, then holds; forgets keys unseen for `Stale`, trims samples older than `History` | `Track<State>`, `Push`, `Sample`, `Trim` |
| `Timeline<T>` | Stepped values (switch when the render clock reaches them) and timed events (`TakeDue()`) | header/pickups deque, `DueDeath` |

- `Tracks` handles split snapshots: each key keeps its own history, so a lost part only costs that
  part's keys a little extrapolation (Headstone's design).
- Defaults are Headstone's numbers: 0.1 / 0.15 / 2.0 / 1.0 s.
- Tests: interpolation between samples, the extrapolation cap, stale forget, trim, out-of-order
  samples, `Settle`, due events, and a jittered 20 Hz feed whose rendered path never steps more than
  a set bound. That last one is the same check as Headstone's `ProbeMirrorSmoothness`.

**As built** (2026-10-22): `include/DingoNet/Mirror.h`, `tests/MirrorTests.cpp` (30 tests after the review fixes; suite 144).
- `Timeline<T>` holds the stepped values only; timed events are `EventQueue<E>` (`Schedule`, `TakeDue`).
- `RenderClockParams`: `Delay` 0.1, `MaxSlew` 0.1, `CatchUp` 0.25, `SnapError` 0.5, `MaxDt` 0.25. `TracksParams`: `MaxExtrapolate` 0.15, `Stale` 2.0, `History` 1.0, `MinExtrapolateGap` 0.001.
- `RenderClock`: `OnSnapshot`, `Advance(dt)` (dt clamped), `HostNow`, `RenderTime`, `LatestStamp`, `HasTime`, `Settle`, `Reset`, `Restarts`. `HostNow` is an estimate that jumps up to a newer stamp and eases down at most `MaxSlew`; render time slews at `1 ± MaxSlew`, snaps forward past `SnapError`, and holds (rate 0) when ahead of its target by more than the slew band, `MaxSlew * CatchUp` (0.025 s). It goes back only on a rewind (ahead of its target by more than `RewindError`) and on a restart (stamp more than `RestartError` behind the latest); `HostNow` still resyncs down to a newer stamp more than `SnapError` behind it, so while held (or after a resync) render time can be ahead of `HostNow`. `Settle` holds `HostNow` at the latest stamp, and render moves forward to it or holds, never back, until a newer stamp. No gap-length threshold: the clock runs through gaps.
- `Tracks<Key, T, Hash>` and `Timeline` trim explicitly (`Trim(renderTime)`); `Keys()` plus `ForEach`; `Extrapolates` constant; `Interpolate`/`Extrapolate` by ADL with `double` overloads; no `Extrapolate` or no earlier sample `MinExtrapolateGap` back means hold.
- Review fixes (v0.2 review F4, F5): `RenderClockParams` gains `RewindError` 2.0 and `RestartError` 2.0. Render time goes back only on a restart (stamp more than `RestartError` behind the latest) or when ahead of its target by more than `RewindError`; a smaller overshoot holds it (rate 0) until the target catches up, and `OnSnapshot` no longer moves it. `Settle()` never moves it back.
- Eras are the game's job: clear Tracks, Timeline and EventQueue and `Reset()` the clock at an epoch change or run start.

### Phase 4 — release v0.2.0 (~1 h)

- An Opus review of the whole v0.2 diff before the tag, with its findings fixed.
- Docs: `CLAUDE.md` (the three APIs, the session messages `0xF8`/`0xF9`, protocol 2), the README, and
  an As-built note here.
- The owner publishes the `v0.2.0` release; `release.yml` builds the six zips.

### Phase 5 — Headstone on v0.2 (Headstone repo, ~half a day, Opus; after its legacy layer is gone)

- **Timing:** Headstone's default build still runs its own net layer. Its `dingonet-flag-plan.md`
  Phase 4 flips the default after 11-01, and Phase 5 deletes the old layer after one clean Playtest.
  Epochs need DingoNet's session, and the registry and the mirror live in the DingoNet package, which
  the default build doesn't link. Using them while both layers exist would mean writing everything
  twice. So this phase waits for Headstone's Phase 5.
- **Work:**
  - Each `MsgType` becomes a message type.
  - `OnNetMessage`'s `switch` becomes `router.On<…>` handlers; the loopback path uses the same router.
  - `BeginEpoch()` at `RunStart`, `RunOver` and back to the lobby; the four hand guards go.
  - `Net::Mirror` is rebuilt on `RenderClock` + `Tracks` + `Timeline`, keeping only its
    death/pickup/header glue.
  - Snapshot room: −2 bytes.
  - `PROTOCOL_VERSION` 20 → 21.
- **Done when:**
  - `--net-selftest` passes, and its golden bytes are unchanged for every message.
  - The loopback autoplay keeps the mirror's max-step at 0.010 m.
  - A 2-player TCP capture with an instant RISE AGAIN shows no last-run enemies.
  - A Steam session works.
  - Lines: the dispatch `switch` and the stale guards are gone, and `Mirror.cpp` shrinks to the game's
    glue. Expect `HeadstoneNet.cpp` to lose about a quarter, not half: most of each case's body is
    game logic that stays.

**Estimate**: phases 1–4 about a day and a half of agent time; phase 5 about half a day, after
Headstone's own Phase 5.

## v0.3 — UDP (planned 2026-10-22)

**Why UDP when TCP already plays without Steam.** Players already get UDP through Steam: HOST CO-OP
opens a Steam lobby whenever Steam is running (`HeadstoneLayer::HostCoopFromMenu`,
`HeadstoneNet.cpp:316`). Without Steam, or with `--lan`, it and `--host`/`--join` fall back to
`TcpTransport` on port 27960 (`HeadstoneNetDingo.cpp:61-62`), listening on `127.0.0.1` (two windows on
one PC) unless `--lan`. That fallback is where v0.3 helps: TCP delivers every "unreliable" snapshot
reliably and in order, so one lost segment stalls every packet behind it until the retransmit, a lag
spike on a lossy Wi-Fi link exactly when snapshots should simply be skipped. UDP gives real unreliable
delivery, and a LAN list means nobody types an IP. It is also the road to a non-Steam release (another
store, a DRM-free build).

**Library: ENet** (open question 1, decided). One small C library (MIT, about 6k lines), Windows and
Linux, reliable ordered channels plus unreliable packets, connection handling and timeouts. GNS
would pull in protobuf and OpenSSL/libsodium; a hand-written reliability layer is the riskiest code a
netcode library can own. TCP stays: tests, firewalls that block UDP, and as the fallback.

### Phase 1 — vendor ENet (~1.5 h, Sonnet)

- `vendor/enet/`: the latest 1.3.x release (1.3.18 when planned; check the tag), source and `LICENSE`
  only, never modified.
- Premake compiles ENet's `.c` files into the `DingoNet` static lib, so a game still links one
  library. Vendor files build without our warning flags (a per-file filter, not an edit); Linux gets
  ENet's feature defines (`HAS_POLL`, `HAS_FCNTL`, `HAS_SOCKLEN_T`, `HAS_MSGHDR_FLAGS`,
  `HAS_GETADDRINFO`, `HAS_GETNAMEINFO`, `HAS_INET_PTON`, `HAS_INET_NTOP`) so it doesn't fall back to
  `gethostbyname` and `select`.
- Windows: ENet needs `winmm` (`timeGetTime`) beside `ws2_32`; a `#pragma comment(lib, "winmm.lib")`
  keeps "a game names nothing extra" true.
- The package gains ENet's license (`steam/` precedent: shipped beside `LICENSE.txt` as
  `THIRD_PARTY.txt`). `CLAUDE.md`'s vendor table lists ENet.
- **Done when:** CI green on both OSes with ENet compiled in and no API yet.

**As built (2026-10-27)**: `4345c09`, PR #12. ENet 1.3.18 = commit `2662c0de`. The `ws2_32` and `winmm`
pragmas live in `src/Platform/EnetLink.h`, force-included into ENet's files on Windows: a pragma in
`WinSocket.cpp` is not linked for a consumer that references only ENet (a static-lib member is pulled in
only when something references it; checked with a scratch exe). ENet gets a per-file `warnings "Off"`;
the Linux `HAS_*` defines are redundant with ENet's own `unix.c` but explicit. `THIRD_PARTY.txt` ships in
both packages.

### Phase 2 — `UdpTransport` (~4 h, Sonnet)

`include/DingoNet/UdpTransport.h` (plain C++20, no ENet type in it), implementation in
`src/Platform/UdpTransport.cpp`: `enet.h` pulls in `winsock2.h`/`windows.h`, so it lives where
platform headers may (`NOMINMAX` and `WIN32_LEAN_AND_MEAN` before it).

- `UdpTransport::Listen/Connect(address, port, error, UdpParams)`, `GetPort()`, the same shape as TCP
  (IPv4; port 0 picks one).
- **Init**: `enet_initialize`/`enet_deinitialize` refcounted under a mutex, like `WSAStartup`. On
  Windows ENet's init calls `timeBeginPeriod(1)` for the process: note it in the header.
- **Channels**: 2. Reliable → channel 0, `ENET_PACKET_FLAG_RELIABLE` (ordered). Unreliable → channel
  1, `ENET_PACKET_FLAG_UNSEQUENCED`: may be lost or reordered, the same contract as Steam, so no
  message type silently drops another's older packet.
- **Caps** (`UdpParams`, TCP's numbers): 64 KB reliable packet (`maximumPacketSize`; larger is logged
  and dropped at the sender), 64 peers (`MaxConnections`), the 1100-byte unreliable cap below ENet's
  1392 MTU so no unreliable packet fragments, a per-`Poll` budget of received bytes so a flooding peer
  can't stall a frame (TCP's 256 KB), 5 s connect, ENet's peer timeout set so the session's 5 s
  `Timeout` fires first.
- **Ids**: a fresh `PeerId` per connection kept in `peer->data`; never the `ENetPeer*`, whose slots ENet
  reuses.
- **Events → `DisconnectReason`**: a connect that never completes → `ConnectFailed` (ENet has no
  explicit deny, so nothing is `Refused`, as with Steam); a peer timeout → `TimedOut`; a peer's
  disconnect → `Closed`.
- **Our side**: `Disconnect` = `enet_peer_disconnect_later` (what we queued still goes) and raises no
  event, also when ENet later confirms it; `Close` disconnects everyone, services for at most 0.25 s,
  then destroys the host; after it the transport is inert.
- **Poll**: `enet_host_flush`, then `enet_host_service(…, 0)` until empty or out of budget.
- **Sockets**: ENet owns its socket, the one exception to "every socket call goes through
  `Socket.h`"; right after `enet_host_create` the socket is made non-inheritable through `Socket.h`.
  ENet has no encryption: LAN play, as with TCP.
- **Tests** (`tests/UdpTests.cpp`, `127.0.0.1` port 0, time-capped loops): connect, both deliveries,
  ordering of reliable, the 64 KB and 1100-byte caps, `Disconnect` delivers what was queued and raises
  no event, `Close`, a connect to a dead port → `ConnectFailed`, peer cap, a silent peer → `TimedOut`.
  Loss: an internal test hook on ENet's `intercept` callback drops a share of incoming datagrams
  (seeded), and 1000 reliable packets still arrive complete and in order. Sessions: a handshake and a
  full 32-seat session over UDP, and one over 10 % loss.
- `NetCheck`: `--udp-host`/`--udp-client`, the cross-OS check, Windows ↔ WSL2.

**As built (2026-10-27)**: `f8cebe2`, PR #14 (165 tests in all, 21 of them new in `tests/UdpTests.cpp`).
Changes from the design above:

- **Three channels, not two.** `Delivery::UnreliableSequenced` is new (channel 2, ENet flags 0): never
  delivered after a newer packet from the same peer. Only `UdpTransport` enforces it; TCP, loopback and
  Steam treat it as `Unreliable`; `Conditioner` drops one that jitter would release late. It is a new enum
  value, so a game's exhaustive `switch` over `Delivery` needs a case or a `default`.
- **An over-cap incoming reliable packet drops the peer** (`Error`, the remote sees `Closed`) and is
  logged; ENet's own incoming cap is set above the limit, since a datagram it refuses goes unacked and the
  sender would only time out.
- **Hang-up keeps its slot** until the other end acks or 2 s pass, so a dead peer cannot hold a slot for
  the full `PeerTimeout`.
- **A socket failure inside `enet_host_service`** raises `Error` for every peer (`ConnectFailed` for one
  not yet connected), then closes the transport. No test: the failure cannot be induced.
- `Close` needs the peer to keep polling, or the hang-up goes out unsequenced and a parting `Bye` can be
  lost (`Left(TransportLost)` instead of `Left(Bye)`).
- The loss hook is `src/Internal/UdpTestAccess.h` (`DropIncomingDatagrams`, ENet's `intercept` callback).
- **Linux timing.** ENet reads `gettimeofday` on Linux; the WSL2 wall clock jumps (one run saw "silent for
  8.0 s" after 0.97 s). The timing tests have wide pump limits, and two retry; `ubuntu-latest` CI was green.
- A Sonnet diff review: findings 1, 3 and 4 fixed; 2, 5 and 6 (Low) left open.
- Still to do in phase 4: the cross-OS `--udp-host`/`--udp-client` run (from WSL2 in NAT mode the client
  must use the WSL2 address, since localhost forwarding carries TCP only).

### Phase 3 — LAN discovery (~3 h, Sonnet)

`include/DingoNet/LanDiscovery.h`; raw UDP gets added to `src/Platform/Socket.h` (`OpenUdp`, `SendTo`,
`RecvFrom`, `SetBroadcast`), so both OSes share one code path.

- **Query/response**, not a beacon. A `LanBrowser` broadcasts a query to `255.255.255.255:<port>` once
  a second while open; a `LanHost` bound to that port answers by unicast. Nothing broadcasts while no
  one browses, and several browsers on one machine each use their own ephemeral port.
- **Query**: magic `DNLAN`, a discovery version, the game's `Protocol`, padded so a reply is never
  larger than the query (a spoofed source gets no amplification). **Reply**: the version, `Protocol`,
  `ContentHash`, game port, host name (`NameFilter`), seats taken/max, accepting, and up to 256 game
  bytes (a map name, a mode).
- `LanBrowser::Hosts()` lists address, port, the reply's fields, and whether `Protocol` and
  `ContentHash` match ours, so a game can grey out an incompatible host. A host silent for 3 s drops off.
- Pumped once a frame like everything else; a host answers at most 32 queries per pump; strict decode,
  malformed datagrams dropped and counted.
- **Tests**: loopback-addressed query/reply (CI runners can't be relied on for broadcast), filtering,
  the amplification bound, expiry. A real-LAN broadcast check runs by hand (WSL2 in NAT mode doesn't
  pass broadcasts; mirrored networking or two machines).

**As built (2026-10-27)**: `5f65770`, PR #16 (`tests/LanDiscoveryTests.cpp`; protocol and limits in
`docs/discovery.md`). Changes from the design above:

- **Directed broadcast.** A query to `255.255.255.255` also goes to each up IPv4 interface's directed
  broadcast (`subnet | ~mask`), because a limited broadcast leaves one adapter only and a VPN or a virtual
  switch (Hyper-V, WSL) can be the one the OS picks (`73deb98`). Tests still address the host directly.
- **Real-LAN checks** (`--lan-host`/`--lan-browse` in `tests/NetCheck.cpp`): single machine, and Windows↔Linux
  both ways under WSL2 mirrored networking. NAT mode does not pass broadcasts.
- Windows turns off `SIO_UDP_CONNRESET` on the discovery socket.

**Review (2026-10-27)**: the Opus review of the whole v0.3 diff
(`.claude/reviews/2026-10-27-v0.3-review.md`, 1 High, 3 Medium, 4 Low) is fixed: F1-F6 in `UdpTransport` on
`fix/v0.3-udp-review`, F7 (`DecodeQuery` strict) and F8 (`LanBrowserParams` timings clamped) on the discovery
branch; the report stays unedited, the fixes are in `2026-10-27-v0.3-review-fixes.md`. F1 now closes the
transport only after a full second of failed socket calls, F2 trims half-open connects, F3 caps a peer's queue,
F4 charges each event against the read budget. 191 tests in all; PR #17.

**Still open**: Low findings 2, 5 and 6 of the phase 2 diff review, left on purpose.

### Phase 4 — release v0.3.0 (~1.5 h)
**As built (2026-10-29)**: `docs/v0.3-release`: `VERSION` 0.3, README, `CLAUDE.md` Roadmap and test timing
(about 34 s on Windows Debug, 23-34 s on Linux, mostly UDP), `CHANGELOG.md`, these notes. Cross-OS checks done
before: UDP Windows↔Linux (200/200) and LAN broadcast both ways. The owner publishes `v0.3.0`.

- The cross-OS UDP `NetCheck`, and one broadcast discovery run on a real LAN.
- An Opus review of the whole v0.3 diff before the tag, with its findings fixed.
- Docs: `CLAUDE.md` (UDP transport, discovery, the ENet exception), the README, As-built notes here.
- `VERSION` 0.3. The wire of the session is unchanged (`k_SessionProtocol` stays 2): v0.3 adds a
  transport, so a v0.2 game on TCP or Steam keeps playing with v0.3 builds on the same transport.
- The owner publishes `v0.3.0`; `release.yml` builds the six zips.

### Phase 5 — Headstone on UDP (Headstone repo, ~half a day, Sonnet)

- **Timing:** after Headstone's default build runs on DingoNet (its Phase 4) and after its v0.2 move,
  so its net code changes once per step.
- The non-Steam path (`--lan`, no Steam, `--host`/`--join`) switches to `UdpTransport` on 27960; `--tcp`
  keeps the old path for a release as the fallback. HOST CO-OP with Steam running stays a Steam lobby.
- A "LAN games" list on the join screen from `LanBrowser`, incompatible hosts greyed with the reason;
  a non-Steam HOST CO-OP runs a `LanHost`.
- **Done when:** a Windows host and a Linux client find each other in the LAN list and play a run over
  UDP; a capture with 5 % loss shows snapshots skipped, not stalled; the Steam path is untouched.

**Estimate:** phases 1–4 about a day and a half of agent time; phase 5 about half a day, after
Headstone's v0.2 move.

## Owner-authoritative co-op: header conflicts (2026-10-27)

A physics co-op game (1–4 players) has each client simulate its own character, the host own the
world, and a shared object owned by whoever touched it last: owner-authoritative, no prediction,
rollback or determinism; singleplayer is a loopback host that owns everything. Issues #4–#9
(label `physics-coop`) carry the work. Five things in today's headers don't fit that model:

1. **`RenderClock` assumes one clock, the host's** (`Mirror.h`: `OnSnapshot(hostStamp)`, `HostNow`).
   Client-owned objects are stamped by clients, and a client never learns the host's clock: a `Ping`
   carries the sender's own ms since start and the `Pong` echoes it back. **Fix (#6):** the host
   restamps relayed track entries into host time with a per-slot offset (the minimum of host receive
   time minus sender time over a sliding window, reset on `Left`), so every client's `RenderClock`
   still sees one host timeline. `Mirror.h` doesn't change.
2. **The session is a star** (`Session.h`: a client talks only to slot 0). A client-owned object
   reaches the other clients in two hops, owner → host → viewer. **Fix (#6):** the host relays with
   `Broadcast(…, exceptSlot)`, batched with its own objects; games size `RenderClockParams::Delay`
   (0.1 s by default) for two hops, not one.
3. **Size checks compare `== Delivery::Unreliable`** (`Encode` in `Messages.h`,
   `Session::FitsUnreliable`, `Session::UnreliableFits`). A new `Delivery::UnreliableSequenced` would
   skip the 1100-byte cap and fragment, which Steam drops whole. **Fix (#4):** `IsUnreliable(Delivery)`
   in `Transport.h`, used by every check; `Conditioner` loss covers both unreliable kinds. A game's
   exhaustive `switch` over `Delivery` needs the new case (`-Wswitch` under `-Werror`).
4. **v0.3 makes unreliable unsequenced on purpose** (phase 2: `ENET_PACKET_FLAG_UNSEQUENCED`, so no
   message type drops another's older packet). `UnreliableSequenced` brings that back, per peer across
   every message on it. **Fix (#4):** ENet channel 2 without flags; documented for one bundled stream
   per peer (the pose batch), while independent message types stay `Unreliable` and let `Tracks` order
   samples by time. TCP and loopback deliver in order already; the Steam sockets transport (#5) adds a
   2-byte transport-private sequence; `Conditioner` jitter never releases one after a newer one.
5. **`Coord` covers only ±327 m** (`Bytes.h`: centimetres in an `int16`), too small for a large level.
   **Fix (#7):** a new `Coord24` (±83 km) for hip positions, beside `Quat32` / `Quat24` smallest-three
   rotations. Existing encodings and their golden bytes don't change, so the wire doesn't either.

None of the fixes touches the session wire: `k_SessionProtocol` stays 2, and replication uses
game-range ids (#6) with a `k_ReplicationProtocol` the game folds into `ContentHash`.

## v0.4 — Generic core (planned 2026-12-08)

**Why the plan changed.** v0.4 was a `DingoNet-Engine` library that linked the engine. Instead, the
engine vendors the prebuilt package and owns its integration (see Decisions), so this repo never
builds against an engine. That makes the library's own extension points the contract the engine is
built on: a custom transport, a wrapper around a built-in one, and an engine-free replication core
keyed by plain `NetId`s, which the engine maps to scene UUIDs on its side. Issues #6–#8 (label
`physics-coop`) hold the replication designs; their text still says "v0.4's `DingoNet-Engine` maps
them to scene UUIDs", which now means the engine module. #4 is done by v0.3 (`UdpTransport`,
`UnreliableSequenced`, `IsUnreliable`): close it in phase 1 after checking its acceptance list.

**Serialization stays where it is.** A transport moves opaque bytes. Game messages serialize with
`Write(ByteWriter&)` / `Read(ByteReader&)`, `Encode` prepends the id byte, the session prepends the
epoch stamp, and only then does a transport add its own framing (TCP's length prefix, ENet packets,
Steam messages). A custom transport or a decorator never parses game messages.

### Phase 1 — extension points (~5 h, Sonnet)

- **`TransportDecorator`** (`Transport.h`): a `Transport` that owns an inner one
  (`std::unique_ptr<Transport>`), forwards all five calls, and exposes `Inner()`. A wrapper overrides
  only what it changes (compression, encryption, metrics, capture). `BytesIn`/`BytesOut` of a
  decorator count what crosses its own boundary; the inner transport keeps its own. `Describe()`
  defaults to the inner one's. `Conditioner` moves onto it with no behaviour change.
- **`final` everywhere**: `SteamTransport` gets the `final` that TCP, UDP, loopback and `Conditioner`
  already have.
- **`Capabilities()`**: a virtual on `Transport` with a default, returning `TransportCapabilities`
  (`MaxReliableBytes`, `MaxUnreliableBytes`, and whether unreliable packets are really unreliable or
  carried reliably, as on TCP). The session logs a warning at start when a transport's
  `MaxUnreliableBytes` is under `MAX_UNRELIABLE_BYTES`. API addition only.
- **The written contract**, a "Writing a transport" section in `docs/transports.md`: `PeerId`
  allocation (fresh per connection, never reused while live), event order (`Connected` before that
  peer's packets, nothing after `Disconnected` or our own `Disconnect`), what each `Delivery` must
  guarantee and how to degrade (`UnreliableSequenced` → `Unreliable` where ordering is free), the size
  caps, `Poll` never blocks and starts no thread, `Close` is final, and byte counting. A worked
  example: a decorator of about 80 lines.
- **Conformance kit**: `include/DingoNet/Testing/TransportConformance.h`, header-only and shipped in
  the package. The game gives it factories for a connected host and client and a pump; it runs the
  contract checks with time-capped poll loops and returns failures as data (no test framework). The
  checks come out of `tests/TransportTests.cpp`, which then runs the kit against TCP, UDP, loopback,
  `Conditioner` and the example decorator; `DingoNet-SteamTests` runs it against the fake Steam.
- **Done when**: all built-in transports and the example pass the kit on both OSes; test time grows by
  under a second; `docs/transports.md` and `CLAUDE.md` updated; #4 closed.

**As built (2026-12-08)**: `e86e568`, PR #21 (200 tests; 12 Steam tests). Changes from the design above:

- **A session-start hook replaces Steam's `0xF0` peek.** `SetSessionStartTest(SessionStartTest)` is a
  `Transport` virtual (no-op by default) taking `std::function<bool(std::span<const uint8_t>)>`;
  `Session::Start` installs `Session::StartsSession` (first byte is `Hello`), and `SteamTransport::Create`
  installs it too. `TransportDecorator` forwards it; a decorator that transforms bytes must wrap it so the
  test sees what the session sent. An empty test means no packet starts a session.
- **`TransportCapabilities`** has four fields: `MaxReliableBytes` (64 KiB default), `MaxUnreliableBytes`
  (`MAX_UNRELIABLE_BYTES`), `UnreliableMayDrop` (false on TCP and loopback) and `SequencedIsOrdered`
  (false on Steam, where `UnreliableSequenced` goes out as plain `Unreliable`). `TransportDecorator`
  reports its inner one's.
- **The kit** (`Dingo::Net::Testing`): `RunTransportConformance(factory, options)` takes a factory of
  `ConformanceRig { Host, Client }` and returns `ConformanceResult { Failures, Skipped }` with
  `Passed()`; a check that doesn't apply (sequenced order when `SequencedIsOrdered` is false) is a skip,
  not a pass. `ConformanceOptions`: `TimeCap` (2 s per poll loop), `HostConnectsOnFirstPacket` (Steam:
  the host learns of a client from its first packet, so the kit sends a probe) and
  `DisconnectNotifiesPeer` (false on Steam: the kit doesn't wait for the other end's `Disconnected`).
  The kit runs beside the existing `tests/TransportTests.cpp` cases rather than replacing them.
- The worked example is `tests/ExampleDecorator.h` (a metrics decorator, about 60 lines).
- A Sonnet diff review: 9 findings, all fixed. No wire change (`k_SessionProtocol` stays 2).
- **Not met**: test time grew about 1.6 s (29.2 → 30.8 s), mostly the stricter `Close` and unreliable
  kit checks. #4 is verified as covered by v0.3 but left open on the owner's call.
- On Steam, `UnreliableSequenced` is still not sequenced; the 2-byte sequence belongs to #5's
  `SteamSocketsTransport`.

### Phase 2 — replication core, issue #6 (~6 h, Opus: wire design)

- `Replication.h` / `Replicator` as #6 specifies: host-assigned `NetId`s, ownership with `OwnerGen`,
  arbitration, relay with per-slot restamping into host time, reclaim on `Left`, clearing on epochs,
  singleplayer over loopback with nothing sent.
- Game-range message ids only; `k_ReplicationProtocol` folds into `ContentHash`. The session wire and
  `k_SessionProtocol` stay 2.
- **Done when**: #6's acceptance list passes, and `docs/replication.md` exists.

**Design decisions (2026-12-08)**, where #6 doesn't fit the API as it is:

1. **Runtime ids**: `FirstMessageId` is a runtime value, so `MessageRouter` gains
   `OnRaw(id, dir, name, handler(slot, body))` and `NoteSent(id, bytes)` beside the typed ones.
2. **No event forwarding**: the `Replicator` polls the session on every call: `GetEpoch()` (a change
   clears ids and ownership), a new `Session::SeatSerial(slot)` (bumped at every join, so a leave and a
   rejoin in one frame still reclaim), and `Connected()` (a client clears on `Lost`/`Stop`).
3. **One clock**: a public `Session::Now()` (seconds since `Start`, `SessionParams::Clock` honoured);
   `SendTracks(time, …)` takes a time on that clock, and the host measures receive time with it.
4. **`TrackEntry`** = `{ NetId Id; int Owner; double Time; std::vector<uint8_t> Data; }`, `Time` in host
   time (as received on a client, restamped on the host).
5. **One `TrackBatch` per source**: a batch's single `Time` can't hold several senders' stamps, so the
   host relays one batch per source slot (beside its own) in the same `Update`.
6. **Slewed restamp**: the applied per-slot offset moves toward the windowed minimum by at most 2 ms
   per batch, and a slot's restamped time never goes back, so stamps stay monotonic with spacing close
   to the sender's while the estimate settles.
7. **Events everywhere**: `Spawned`, `Despawned`, `OwnerChanged` fire on the peer that caused them too,
   the host included, so one game path handles them (singleplayer included).
8. **Host requests** go through the same arbitration (`MinHold`, `AllowTransfer`), decided at once.
   `WithReplication(contentHash, params)` folds `k_ReplicationProtocol` and `FirstMessageId` into the hash.

Known limit until #8: a client that joins after a `Spawn` never sees it; a track entry for an unknown
id (its `Spawn` still in flight on another channel) is dropped and counted.

**As built (2026-12-08)**: branch `feat/v0.4-replication` (233 tests, 33 new, on a fake clock). Beyond the
decisions above:

- **Router**: `OnRaw` handlers return `bool` (false counts `DroppedMalformed`), and `Remove(id)` lets
  `~Replicator` drop its seven handlers, so the router must outlive the `Replicator`. Ids are
  `FirstMessageId + 0..6` in #6's table order; `+7` stays free for #8, so `Register` refuses a
  `FirstMessageId` above `0xE8` and registers all seven or none.
- **Session**: `Now()` is 0 before the first `Start` and keeps its last value after `Stop` (flushed at
  shutdown, so it never goes back); `SeatSerial` is never reset and bumps at every seat taken, slot 0 at
  `StartHost` included.
- **Arbitration**: `AllowTransfer`, when set, replaces the `MinHold` rule; the asker's seen `OwnerGen` is
  ignored (always judged against the current state); the current owner's own request gets a unicast
  `OwnerChanged`. A client's `ReleaseOwnership` makes `Owns`/`ShouldApply` false at once until the host's
  `OwnerChanged`. `OwnerOf`/`Owns`/`ShouldApply` are read-only: they show the state as of the last
  non-const call.
- **Tracks**: `TrackBatch` goes `Unreliable`, not `UnreliableSequenced` (sequencing is per peer and the
  relay mixes sources). A stale `OwnerGen` is checked before not-owner. The host restamp caps at receive
  time + 1 s, drops a batch more than 5 s off the slot's offset (`DroppedTimestamps`, the clock restarts
  after 32 in a row) and one older than the slot's last (`DroppedReordered`); a client unwraps the u32 ms
  stamp. The track queue is capped at 4096 (`TracksOverflowed`). Counters: `DroppedNotOwner`,
  `DroppedStaleOwner`, `DroppedUnknown`, `SkippedEntries` (not owned, over 255 bytes, or too big for a packet).
- **Clearing** (epoch change, own seat change, client loss) raises no events and restarts ids at 1. A
  vacated seat is reclaimed even with no rejoin: `OwnerChanged` then `Reclaimed` per object on the host.
- A Sonnet diff review: 12 findings (5 Medium, 7 Low), all fixed. No session wire change
  (`k_SessionProtocol` stays 2; `k_ReplicationProtocol` = 1).
- `TcpConnectGivesUpAfterTheConnectTimeout` (unchanged here) fails now and then in WSL2 Distribution runs
  (real clock); CI is the check.

### Phase 3 — poses, issue #7 (~3 h, Sonnet)

- `Coord24`, `Quat32`, `Quat24` in `Bytes.h` and header-only `Pose.h` as #7 specifies; the existing
  golden bytes don't change.
- **Done when**: #7's acceptance list passes, the bandwidth test included.

**Design decision (2026-12-08)**: #7's budget assumed one packet per tick per client, but phase 2's
relay (decision 5) sent one `TrackBatch` per source plus the host's own: 3 packets per tick for a
4-player client, 3 × (61 + ~40 header) × 20 Hz ≈ 6.06 KB/s, over the 6 KB/s budget. The owner chose to
coalesce: a `TrackBatch` body is now `GroupCount u8` + groups (`Time u32, Count u8`, entries), one
group per source and time; `SendTracks` queues and `Replicator::Update` flushes one packet per
recipient (the host's own groups first, then every relay group not from that recipient).
`k_ReplicationProtocol` 1 → 2; the session wire and `k_SessionProtocol` stay 2. This supersedes
phase 2's decision 5 (the "one batch per source" still holds as one group per source).

**As built (2026-12-08)**: branch `feat/v0.4-poses` (257 tests, 24 new, fake clock only; the run grew
about 0.3 s).

- **Encodings** (`Bytes.h`, wire): `Coord24` signed 24-bit centimetres (computed in double, clamped,
  NaN → 0). `Quat32`/`Quat24` smallest three with `H = 2^(n-1) - 1` (511/63) so zero is exact: index in
  the top 2 bits, then the three others in X, Y, Z, W order; `Quat24`'s bit 0 is spare. Non-finite or
  zero input → identity; the largest component is made positive, so `q` and `-q` match. The encoder
  tries the nearest code and its neighbour toward the value per component (8 candidates) and keeps the
  one that decodes closest; without it the worst case was 0.228° / 1.875° (the rebuilt largest
  component amplifies rounding), with it 0.1452° / 1.1992° over 100k quaternions, so #7's 0.15° / 1.2°
  bounds hold, `Quat24`'s with 0.0008° to spare (portable Box-Muller draws, the same on both OSes).
- **`Math.h`** holds `Vec3` and `Quat`, so `Bytes.h` can take them; `Pose.h` adds `Pose<Bones>`,
  `POSE_BYTES<Bones>` (`Pose<12>` = 49), `Interpolate`, `Extrapolate`, `WritePose`, `ReadPose`.
- **Budget**: 4 players, 20 Hz, epochs on: 178 B in one packet per client per tick, 20 × (178 + 40) =
  4360 B/s down; 62 B, 2040 B/s up; both payloads pinned. One packet only if the host calls `Update` on
  its send tick (relays queued since the last `Update` coalesce); called every render frame it sends a
  relay as it arrives (documented). A batch of four `Pose<12>` is one 221 B packet.
- **Ragdoll feed** (lag 100 ms, jitter 30 ms, 10 % loss, 40 s): hip ≤ 1.7 cm (bound 2.6), joint error
  ≤ 1.16° while render time is inside the received data (bound 1.75), but up to 20.7° overall (bound 31):
  rotations hold during extrapolation (#7's choice), at 246°/s that is about 100 ms of hold.
- **Relay hardening** from the review: decode reserves bounded by the bytes left; the restamp slew and
  the reject streak count once per packet, not per group; the outgoing queue is capped at 64 groups
  (`OutgoingOverflowed()`); `Stats(TrackBatch).Sent` counts per recipient packet.
- A Sonnet diff review: 10 findings (2 Medium, 8 Low), all fixed; single-element `std::vector<uint8_t>{ x }`
  rewritten as `(1, x)` repo-wide for GCC 15.

### Phase 4 — late join, issue #8 (~5 h, Opus: wire design)

- `WorldStateBegin`/`Chunk`/`End`, `SyncState`, `Synced`/`SyncFailed` in the `Replicator`, as #8
  specifies, inside the per-`Update` byte budget.
- **Done when**: #8's acceptance list passes.

**Design decisions (2026-12-08)**, where #8 doesn't fit the wire as it is now:

1. **One id, a part byte.** Only `FirstMessageId + 7` is free, so #8's three messages are one
   `WorldState` (`Both`, `Reliable`) whose body starts with `Part u8`. `Register` claims +0..+7 (the
   0xE8 limit stays). `k_ReplicationProtocol` 2 → 3.

   | Part | Dir | Body after the part byte |
   |---|---|---|
   | 0 `Begin` | host → joiner | Epoch u8, HostTime u32 ms, ObjectCount u16, ChunkCount u16, TotalBytes u32, settings bytes (the rest) |
   | 1 `Chunk` | host → joiner | Index u16, entries to the end: NetId u16, Kind u16, Owner u8, OwnerGen u8, InitialLength u16, initial, TrackLength u8, track |
   | 2 `End` | host → joiner | ChunkCount u16, Crc32 u32 (IEEE, over the chunks' entry bytes in order) |
   | 3 `Done` | joiner → host | empty |

   `TotalBytes` is the sum of the chunks' entry bytes.
2. **No Tick or Seed in `Begin`.** The core has neither; a game puts them in its `WriteWorldSettings`
   bytes.
3. **`Done` acknowledgement** (not in #8). A client drops its queued messages on `Epoch`, so an `End`
   that lands in the same `Session::Update` as a `BeginEpoch` is lost and the host can't tell. The
   joiner answers `End` with `Done`; the host counts a slot synced only then and raises `Synced`
   (`Owner` = that slot) on its side too.
4. **Ordering by a per-joiner outbox.** At the first `Poll` that sees a new seat (or, at the host's first
   `Poll`, every seated client) the host snapshots the whole world into its chunks at once. While a
   slot's outbox holds anything, every reliable replication message for it (`Spawn`, `Despawn`,
   `OwnerChanged`, `OwnershipDenied`) is appended behind it, so the joiner gets them after `End` in
   order. `Update` drains each outbox up to `WorldStateBytesPerUpdate` (per slot, at least one message).
   Tracks go to a syncing slot as usual; the joiner drops and counts them (`DroppedSyncing()`).
5. **Client applies at `End`, atomically.** Chunks are decoded and buffered; at `End` (chunk count,
   object count, byte count and CRC all match) the world is replaced and the events come in one batch:
   `Synced` first (`Initial` = the settings bytes, so the game loads them before the objects), then one
   `Spawned` per object, and a `TrackEntry` (time = `HostTime`) per object with track bytes. A mismatch
   is `SyncFailed` with nothing applied.
6. **`SyncFailed` carries a reason** (`Event::Failure`: `Checksum`, `MissingChunk`, `Malformed`,
   `Timeout`); the state goes back to `Idle`. `SyncTimeout` counts from entering `Syncing` and restarts
   at each `WorldState` part (no progress for that long), so a big world on a slow link isn't cut off.
7. **Epochs.** The host drops every outbox and restarts the sync of each seated slot whose `Done` it
   hasn't had (a snapshot of the new, usually empty world). A client drops its partial snapshot; `Syncing`
   stays `Syncing`, `Ready` stays `Ready`, and a `Begin` while `Ready` or `Idle` starts a new sync (a
   second `Synced` after an epoch race is expected).
8. **Host state**: `SlotSyncState(slot)` (`Idle` empty seat, `Syncing` until `Done`, `Ready`) and
   `QueuedBytes(slot)` (its outbox). A leave frees both; a leave and rejoin in one frame starts over.
   The host keeps each object's initial bytes for snapshots; `Spawn` refuses initial bytes over 65535.
9. **Known limit**: the budget does not see the transport's queue, so a link slower than
   `WorldStateBytesPerUpdate` × the update rate grows it (TCP drops the peer at 4 MB). The `Replicator`
   must be registered before the session starts, or the joiner's `Begin` finds no handler and times out.

**As built (2026-12-08)**: branch `feat/v0.4-late-join` (283 tests, 26 new in `tests/LateJoinTests.cpp`, fake
clock except the TCP large-world test; the run stays about 33 s). Beyond the decisions above:

- **65000-byte cap** instead of 65535: `Spawn` refuses larger initial bytes, `ChunkBytes` is clamped to
  1..65000 where used, and `WriteWorldSettings` output over it is logged and sent empty, so every
  `WorldState` part fits TCP's 64 KiB frame with its headers and the epoch stamp.
- **Seats with no sync yet**: a reliable message for a seated slot the host hasn't snapshotted is not
  sent (its snapshot, taken later in the same `Poll`, already holds the change). With the two-pass
  `Poll` (every reclaim first, then the new seats' snapshots), a leave and a join in one frame never
  send the joiner an `OwnerChanged` ahead of its `Begin`.
- **Send failure**: a failed `Session::Send` while draining keeps the outbox and retries at the next
  `Update` (one warning per sync).
- **Client details**: a `Begin` that fails to decode is `DroppedMalformed` and leaves the sync alone; a
  `Begin` also clears queued tracks and pending requests (the host-ms unwrap is kept). The host accepts `Done`
  only from a `Syncing` slot whose `End` has gone out (a duplicate or early one is ignored).
- **Stats**: `Sent` counts a reliable message queued behind a snapshot when it is queued, and the
  `WorldState` parts when they are sent.
- A Sonnet diff review: 7 Low findings, plus 2 test gaps (tiny `ChunkBytes`/budget, stale `Done`), all
  fixed. `k_ReplicationProtocol` = 3; the session wire and `k_SessionProtocol` stay 2.

### Phase 5 — release v0.4.0 (~2 h)

- A cross-OS `NetCheck` run with replication over UDP (Windows host, Linux client).
- An Opus review of the whole v0.4 diff before the tag, with its findings fixed.
- `VERSION` 0.4, README, `CLAUDE.md`, `CHANGELOG.md`, As-built notes here; the owner publishes `v0.4.0`.

**As built (2026-12-08):**
- The Opus review (`.claude/reviews/2026-12-08-v0.4-review.md`): 2 Medium, 3 Low, all fixed. F1: `AllowTransfer`
  is asked for host-owned objects too (unset keeps "granted at once"). F2: `RelayBytesPerSource` (8 KB per client
  slot per host `Update`, counted before the gen/owner checks; excess dropped, `RelayOverflowed()`). F3: `ToMs`
  wraps at 2^32. F4: `Session::TransportLimits()`; `ChunkBytes`, settings and spawn bytes clamped to
  `MaxReliableBytes`; a host-side sync deadline. F5: docs.
- A Sonnet review of the fixes: R1 (Medium) the host deadline fired after a long gap between `Update`s and a late
  `Done` was dropped; now a gap over `SyncTimeout` resets the progress stamps, the host raises `SyncFailed` once and
  keeps the slot `Syncing`, so a late `Done` still makes it `Ready` (resending the snapshot was rejected: it
  restarts the client's own timeout). R2, R3: docs.
- `NetCheck` gained `--rep-host=`/`--rep-client=`: 40 objects synced at join (one ~20 KB, so chunked), live
  spawns/despawns, a client-owned object and an ownership request, 5 s of 20 Hz `Pose<12>` tracks both ways
  (≥ 90 % must arrive, checked within the encodings' error), and reclaim on leave. A client can't `Spawn`, so the
  host spawns the client's object with the client as owner.
- No wire change from the fixes: `k_SessionProtocol` 2, `k_ReplicationProtocol` 3. 290 tests on 3 configs × 2 OSes.
- Cross-OS over UDP (Debug, WSL2 in bridged mode, no firewall rule): `--rep-*` passes with a Linux host and a
  Windows client and the reverse (40 objects synced, 600 of 600 track entries valid, reclaim on leave);
  `--udp-*` with a Windows host and a Linux client, 200/200 echoed.

**Estimate:** about three days of agent time, one phase per session.

### The engine module (DingoEngine repo, planned there)

Not part of this repo; listed so the split is visible. It vendors `vendor/DingoNet/` behind a premake
option, so an engine build without networking links neither ENet nor sockets; adds a `NetLayer` that
pumps the session once a frame and routes `SetLogHandler` to `DE_*_TAG`; maps `IDComponent` UUIDs to
`NetId`s; and tests that mapping with doctest. Its plan is written against the engine roadmap's
Modules entry once v0.4.0 is out.

## Open questions
1. **ENet vs. GameNetworkingSockets for v0.3.** Decided 2026-10-22: ENet (see v0.3). ENet: one small
   C library, trivial in premake, no encryption. GNS: same API family as the Steam transport (one code
   path online and offline), but pulls in protobuf and OpenSSL/libsodium.
2. **macOS**: the engine doesn't build there yet, but the POSIX socket code would cover it.
   Proposed: keep the code portable, with no macOS package or CI until the engine has one.
3. **Engine roadmap**: update `ROADMAP.md:419-426` to name DingoNet and link its repo once it exists.
4. **v0.2 epoch stamp on every game message** (2 bytes each, unreliable limit 1098). The other way is
   stamping only unreliable messages (reliable ones stay in order), but a client's reliable message
   sent just before it sees a new epoch would then get through stale. Proposed: stamp all, behind
   `SessionParams::Epochs` (off = v0.1 behaviour).
5. **Optional trailing fields** (lesson 5: flags bytes are full, and new fields append in a fixed
   order). A reader could treat missing trailing fields as defaults, but the Hello's protocol and
   content checks already stop mismatched builds from playing. Proposed: not in v0.2.
6. **Headstone's v0.2 adoption waits for its legacy layer to go** (its Phase 5). Proposed: yes;
   DingoNet's phases 1–4 go ahead now.
7. **ENet inside `DingoNet.lib` or beside it.** Inside: a game links one library and names nothing
   extra, but a game that links its own ENet gets duplicate symbols and must drop its copy. Beside
   (`lib/<Config>/enet.lib`): one more library to name. Proposed: inside, with the bundled ENet
   version in the README.
8. **Discovery by query/response or by a host beacon.** A beacon is simpler but broadcasts all game
   long and needs the port shared between browsers on one machine. Proposed: query/response.
9. **Keep TCP after UDP lands.** Proposed: yes; it is the fallback where UDP is blocked, and the
   tests and `NetCheck` lean on it.
