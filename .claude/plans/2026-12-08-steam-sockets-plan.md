# v0.5 — Steam sockets transport, issue #5 (planned 2026-12-08)

`SteamSocketsTransport`: a connection-oriented `Transport` over `ISteamNetworkingSockets`, beside
the existing `SteamTransport` (`ISteamNetworkingMessages`), which stays for current users. Issue #5
holds the proposal and the acceptance list; this plan settles where the issue doesn't fit the SDK or
the v0.4 transport contract, and splits the work into phases. #9 (lobby state machine) is not part of
it.

**Why it matters.** Today, on Steam, `UnreliableSequenced` isn't sequenced (`SequencedIsOrdered`
false), reliable and unreliable share one channel, and a rejoin needs the 1 s ignore window plus the
3 s hold of messages from users the lobby doesn't list yet (#3, v0.3.1). With connections, a rejoin
is simply a new connection with its own `Connected`. Neither hold nor ignore window is needed.

**No wire change.** The 2-byte sequence number is transport framing on one lane only; the session
and replication wires stay as they are (`k_SessionProtocol` 2, `k_ReplicationProtocol` 3). A Messages
host and a Sockets client don't talk to each other: both ends pick the same transport, as with TCP
and UDP.

## SDK facts this plan rests on

Checked against the SDK at `Headstone/vendor/steam/public` (`SteamNetworkingSockets012`,
`SteamNetworkingUtils004`):

- `ISteamNetworkingSockets` has 51 pure virtuals; a fake must stub every one.
- `SendMessageToConnection` has no lane argument. A message goes on a lane only through
  `SendMessages` with `m_idxLane` set on a message from `ISteamNetworkingUtils::AllocateMessage`.
  So the transport needs `ISteamNetworkingUtils*` too.
- `InitRelayNetworkAccess()` is an inline on `ISteamNetworkingUtils` (it calls `CheckPingDataUpToDate`).
- A received message carries its lane (`m_idxLane`, "for inbound messages, what lane was the message
  received on") and the connection's user data (`m_nConnUserData`).
- Lanes only order reliable messages within one lane; nothing about unreliable order. The sequence
  number is still needed.
- `CloseConnection(conn, reason, debug, linger)`: with linger, Steam flushes reliable data on its own
  service thread. Callbacks are also posted for connections our own calls create and destroy.
- Status changes arrive either as the `SteamNetConnectionStatusChangedCallback_t` Steam callback
  (through `SteamAPI_RunCallbacks`) or as a per-socket function pointer config value with no user
  data.

## Design decisions

1. **Signature**: the issue's positional arguments become a params struct, like `UdpParams`, and the
   utils interface joins the sockets one:

   ```cpp
   struct SteamSocketsParams
   {
   	int VirtualPort = 0;
   	SteamSocketsTransport::Log Log;
   	std::function<bool()> IsAlive;
   	std::chrono::milliseconds AdmitWait{ 3000 };
   	size_t MaxPendingConnects = 64;
   	size_t MaxReadBytesPerPoll = 256 * 1024;
   };

   static std::unique_ptr<SteamSocketsTransport> Listen(ISteamNetworkingSockets*, ISteamNetworkingUtils*, Allowed, SteamSocketsParams = {});
   static std::unique_ptr<SteamSocketsTransport> Connect(ISteamNetworkingSockets*, ISteamNetworkingUtils*, uint64_t hostSteamId, SteamSocketsParams = {});
   uint64_t SteamIdOf(PeerId) const;
   ```

   Both return null when an interface is null or `IsAlive` says no.
2. **Status changes through `STEAM_CALLBACK`**, as `SteamTransport` does: the game already pumps
   `SteamAPI_RunCallbacks`, the test stub of `SteamAPI_RegisterCallback` already works, and a
   function-pointer callback would need a global registry of transports. Every instance sees every
   connection in the process, so a transport acts only on handles it owns and on `Connecting` whose
   `m_hListenSocket` is its own.
3. **Three lanes**, configured per connection at `Connected` (`ConfigureConnectionLanes(conn, 3,
   nullptr, nullptr)`): 0 `Reliable` (`k_nSteamNetworkingSend_Reliable`), 1 `Unreliable`, 2
   `UnreliableSequenced` (both `k_nSteamNetworkingSend_UnreliableNoNagle`). Sequenced gets its own
   lane so the receiver knows from `m_idxLane` which packets carry the sequence. The issue put both
   unreliable kinds on lane 1.
4. **Sequence**: a `uint16` little-endian prefix on lane 2, counted per connection from 0; the
   receiver keeps the last accepted one and drops a packet unless `int16_t(seq - last) > 0` (the
   first one is always taken). The cap stays `MAX_UNRELIABLE_BYTES` of payload, so 1102 bytes go out;
   phase 2 checks this stays unfragmented against the SDK's default MTU data size. A lane-2 packet
   under 2 bytes is dropped and warned once per connection. `SequencedIsOrdered` becomes true.
5. **Admission without held messages**: an incoming connection stays in `Connecting` (Steam's
   initial timeout is 10 s) until we accept it. On its `Connecting` callback the host asks `Allowed`;
   a no keeps the connection pending and `Poll` asks again until `AdmitWait` (3 s) runs out, which
   covers the lobby listing a rejoiner late (#3). Then `CloseConnection` with
   `k_ESteamNetConnectionEnd_App_Min + 1` ("not in the lobby"). At most `MaxPendingConnects` (64)
   wait, as anyone on Steam can connect to a listen socket; past that a connect is refused at once
   with a warning. `SetSessionStartTest` is ignored: there is no tail of a departed session to tell
   apart.
6. **ConnectFailed for a refusal** (the owner's call, 2026-12-08), as the issue says and as
   `SteamTransport` does: a client whose connection ends with our refuse code before `Connected` gets
   `ConnectFailed`, with "not in the lobby" in `Detail`. Other end reasons go through the existing
   `MapEndReason`, moved into a shared `steam/SteamEndReason.h` (internal, header-only) so both
   transports use it.
7. **Ids**: `PeerId` is a counter from 1, set as connection user data with `SetConnectionUserData`
   *before* `SetConnectionPollGroup`, so every message from the poll group maps back to it. The
   client also puts its one connection in a poll group, so both ends share one receive path.
8. **Event order**: a message can be receivable before the game's `RunCallbacks` delivers the
   `Connected` callback. `Poll` announces `Connected` for a connection the first time anything comes
   from it, and the later callback is a no-op.
9. **Disconnect and Close**: `Disconnect` calls `CloseConnection(..., linger = true)`, forgets the
   handle and raises no event; later callbacks for it are ignored, and the other end sees
   `ClosedByPeer` → `Closed`. `Close` does the same for every connection, then `CloseListenSocket` and
   `DestroyPollGroup`, and the transport is inert. There is no 0.25 s wait as the issue proposed:
   Steam lingers on its own thread, and `SteamAPI_Shutdown` right after `Close` can cut it short
   (documented). On `ClosedByPeer` / `ProblemDetectedLocally` the handle is freed with
   `CloseConnection` as the SDK requires.
   *As built:* a host's `Close` may drop the unflushed reliable tail, because the SDK's
   `CloseListenSocket` closes the connections accepted on it ungracefully. There is no drain state: for a
   graceful shutdown a game `Disconnect`s its peers and keeps polling a few frames before `Close`. A
   client's `Close` is unaffected.
10. **Start-up**: `Listen`/`Connect` call `InitAuthentication()` and `InitRelayNetworkAccess()` so
    the first connect doesn't wait on certificates and relay pings. The client checks that the
    connected identity is the host it asked for.
11. **Capabilities**: reliable 512 KB (`k_cbMaxSteamNetworkingSocketsMessageSizeSend`), unreliable
    `MAX_UNRELIABLE_BYTES`, `UnreliableMayDrop` true, `SequencedIsOrdered` true. Conformance runs
    with `HostConnectsOnFirstPacket = false` and `DisconnectNotifiesPeer = true`, the defaults.
12. **SDK pin**: `static_assert(std::string_view(STEAMNETWORKINGSOCKETS_INTERFACE_VERSION) ==
    "SteamNetworkingSockets012", "...tested with SteamNetworkingSockets012 (Steamworks SDK <x>)")`, the
    same for utils. Phase 4 records the SDK release behind these versions in `steam/README.md`.
    *As built:* the SDK folder names no release, so the owner chose to pin by interface only: the
    `static_assert` messages name the interface versions, and `steam/README.md` says any SDK with
    those two interfaces works (tested binaries dated March 2026).

## Phase 1 — the fakes (~3 h, Sonnet)

- Move the `CCallbackMgr` / `SteamAPI_RegisterCallback` stub out of
  `tests/steam/SteamTransportTests.cpp` into `tests/steam/FakeSteamCallbacks.{h,cpp}`, so two test
  files can share it.
- `tests/steam/FakeSteamSockets.h`: a `FakeSteamNetwork` that joins in-process ends, one
  `FakeSteamSockets : ISteamNetworkingSockets` and one `FakeSteamUtils : ISteamNetworkingUtils` per
  SteamID. It covers listen sockets with virtual ports, `ConnectP2P`, the state machine (`Connecting`
  → `Connected`, `ClosedByPeer`, `ProblemDetectedLocally` with an end reason), accept and close with
  linger, connection user data, poll groups, lanes (recorded per message), `AllocateMessage` +
  `SendMessages`, and status callbacks queued and run only on the test's `RunCallbacks()`, so tests
  can deliver messages before callbacks (decision 8). A knob reorders and drops unreliable messages
  per lane. The other virtuals are stubs that fail loudly when called.
- **Done when**: the existing 12 Steam tests still pass with the moved stub, and a few fake-only
  tests pin its state machine.

## Phase 2 — `SteamSocketsTransport` (~5 h, Sonnet)

- `steam/SteamSocketsTransport.{h,cpp}` and `steam/SteamEndReason.h` (decisions 1–11). Premake adds
  the new files to `DingoNet-SteamTests`. No change to the core library or its default build.
- Tests in `tests/steam/SteamSocketsTests.cpp` for #5's first acceptance item: connect; accept an
  allowed user; refuse one that isn't (`ConnectFailed`); a user allowed after 1 s of waiting gets in, and one
  never allowed is refused after `AdmitWait`; the pending cap; each delivery's flags and lane;
  sequenced drops an older packet across a wrap (65535 → 0) with the fake reordering; a short lane-2
  packet; oversize packets refused; `Disconnect` delivers what was queued and raises no event;
  `Close` leaves it inert; `IsAlive` false keeps every call off the fake (the fake counts calls);
  callbacks for another transport's connections are ignored; a message before its `Connected`
  callback still comes after `Connected`.
- `RunTransportConformance` against the fake, all checks run (none skipped).
- **Done when**: all of it passes on Windows and Linux with `--steam-sdk`; the default build and CI
  are untouched.

## Phase 3 — sessions over the transport (~2 h, Sonnet)

- Rejoin (#3's scenario): a client leaves and rejoins the same host at once and gets a new
  connection whose `Hello` arrives; the same with the lobby listing it 1 s late.
- Loss and latency: over the fake with unreliable reordering and 10 % unreliable loss, wrapped in a
  `Conditioner` (lag 100 ms, jitter 30 ms): a session handshake, a 4-seat session with a kick and a
  rejoin, and a 20 Hz `UnreliableSequenced` stream that never goes backwards. The fake does the
  reordering, because the `Conditioner` already drops sequenced packets that jitter would reorder,
  which would hide a broken sequence check.
- Use a fake clock for the waits where the transport allows it; this phase adds under 2 s to the
  Steam test run.

## Phase 4 — fallback, SDK pin, docs (~2 h, Sonnet)

- `steam/OnlineTransport.h`/`.cpp`: `HostOnline(sockets, utils, allowed, udpPort, params)` returns a
  `SteamSocketsTransport` when `sockets` is non-null and `IsAlive` says yes, else a `UdpTransport` on
  `udpPort`. `JoinOnline` takes a host SteamID *and* an optional address + port: the SteamID path when
  Steam is up, else UDP to the address, else null with a log line (a SteamID alone can't fall back).
  Tests: null sockets gives a working `UdpTransport` both ways.
- The SDK pin (decision 12). A test can't build against a wrong SDK, so check it by hand once: change
  the string and confirm the message.
- Docs: `steam/README.md` (setup, the SDK version, Valve's Steamworks SDK Access Agreement: DingoNet
  redistributes no Steamworks file), `docs/steam.md` (a `SteamSocketsTransport` section, and the
  Capabilities line), `docs/transports.md` (Steam sockets enforce `UnreliableSequenced`),
  `docs/tests.md`, and a line on Steam in the package's `THIRD_PARTY.txt`. `CLAUDE.md`'s Transports
  line names the new transport.

## Phase 5 — review and release v0.5.0 (~2 h)

- An Opus review of the whole diff (transport boundary), findings fixed, then a Sonnet review of the
  fixes.
- Manual, by the owner: two Steam accounts, a Windows host and a Linux client, through the relay
  (Headstone's app id, or Spacewar 480), with a session, a kick and a rejoin. #5's last acceptance
  item.
- `VERSION` 0.5, README, `CHANGELOG.md`, As-built notes here; close #5; the owner publishes `v0.5.0`.

**As built (2026-12-08):** phases 1-5 done.
- The Opus review (`.claude/reviews/2026-12-08-v0.5-review.md`): F1 High, F2-F4 Low, N1-N5 nits, all fixed. A Sonnet review of the fixes found a double `CloseConnection`, the remote reading `Closed` instead of `Error`, and weak tests; all fixed.
- Decisions taken without asking:
  - `SteamSocketsParams::Clock` (null = `steady_clock`) drives the waits, so tests use a fake clock.
  - `HostOnline`/`JoinOnline` fall back to UDP also when Steam is up but `Listen`/`Connect` returns null (one Warn).
  - `HostOnline` has a trailing `udpAddress = "0.0.0.0"` parameter.
  - `allowed` applies to the Steam path only; the UDP path has no admission test.
  - A null `allowed` refuses every Steam connection at once, as `SteamTransport` does.
  - Any refused reliable send ends the connection with `Error` on both ends; `SendBufferBytes` defaults to 4 MB.
  - A never-connected client always gets `ConnectFailed`.
  - A full pending queue reports "host is busy".
- 61 Steam tests (`--steam-sdk`) and 290 core tests; Debug, Release and Distribution on Windows and Linux, plus the default build. No wire change: `k_SessionProtocol` 2, `k_ReplicationProtocol` 3.
- Still manual, by the owner: two Steam accounts through the relay (#5's last acceptance item), then close #5 and publish `v0.5.0`.

**Estimate:** about two days of agent time, one phase per session (phases 3 and 4 fit one).

## Open questions

1. **`SteamTransport` deprecation.** Proposed: keep it, unchanged, through v0.5; decide at v1.0
   once Headstone runs on sockets.
2. **#9 in v0.5.** The lobby state machine sits on top of this transport. Proposed: plan it after
   phase 2, when the transport's admission API is settled.
3. **Headstone adoption** (Headstone repo, after v0.5.0): swap `SteamTransport::Create` for
   `SteamSocketsTransport::Listen/Connect`, drop nothing else. Proposed: its own short plan there.
