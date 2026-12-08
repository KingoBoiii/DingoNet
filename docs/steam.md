# Steam

The Steam transport source drop (`steam/`) and the other third-party links.

## Linking

- The core links only the OS: Winsock (`ws2_32`, pulled in by `#pragma comment` in `WinSocket.cpp`) on Windows, libc on Linux.
- Steam ships as source (`steam/`) that the game compiles against its own Steamworks SDK.

## SteamTransport

- `SteamTransport::Create(ISteamNetworkingMessages*, host, allowed, log, isAlive)` on channel 0, with the stale-queue drain on create.
- `log` is a callback because the package exposes no log function, and `isAlive` (or destroying it before `SteamAPI_Shutdown()`) keeps every call off a dead interface (`Create` returns null, `Send`/`Poll` do nothing, `Close` closes no session; its callbacks still unregister in the destructor).
- `SteamTransport` is `final`. `Capabilities()`: reliable up to 512 KB, unreliable `MAX_UNRELIABLE_BYTES`, `SequencedIsOrdered` false.
- `Create` installs `Session::StartsSession` as the session-start test, so a transport used without a `Session` keeps the rejoin behaviour; the session installs the same one when it starts. `SetSessionStartTest` overrides it, and an empty function means none: no `Hello` ends the ignore window and nothing is held for a user outside the lobby.
- After `Close` the transport is inert, like TCP's: `Send`, `Poll`, `Disconnect` and the session-request callback do nothing.

## Failures and rejoin

- Remote, local and connectivity failures are `ConnectFailed` (Steam has no explicit deny, so nothing is `Refused`).
- A disconnected peer's messages are dropped for 1 s (long enough for in-flight packets) unless one starts a session (the transport asks the test the session installs, `Session::StartsSession`: a `Hello`, first byte `0xF0`, only ever a new session's), which ends the window so an instant rejoin after a kick or `Bye(TimedOut)` gets in.
- `Disconnect` leaves the Steam session open (closing it could drop a parting `Bye`), and so does a client's `Stop`, so a player who leaves and rejoins within Steam's idle timeout (3 minutes after the last send) reuses that session. No new session handshake happens, so the rejoin's `Hello` gets to the host at once, often before the host's copy of the lobby lists the player again (issue #3).
- So a host holds, rather than drops, what comes from users `allowed` doesn't yet say yes to, for 3 s, and asks `allowed` again on each `Poll`:
  - Messages from a `Hello` on (before a `Hello` they are a departed session's tail and are dropped as before): up to 32 messages and 64 KB per user, for up to 16 users. Only a user whose session was once accepted can send any. On a yes they come first, in order, with the `Connected` (logged at Info); after 3 s they are dropped (logged at Info). A `Hello` that finds all 16 slots taken is dropped with a warning.
  - Session requests, up to 64 users, kept apart from the messages, because anyone on Steam can send one. On a yes the session is accepted; after 3 s, or with no room, it is refused with a warning.
  - A failed session (`SessionFailed`) drops whatever it had held, and so does `Disconnect`.
  - A host with no `allowed` holds nothing: nothing could ever say yes.
- A v0.3.0 host still drops that `Hello`, whichever version the client runs.
- Failed sends are logged.

## SteamSocketsTransport

- `SteamSocketsTransport::Listen(sockets, utils, allowed, SteamSocketsParams)` and `Connect(sockets, utils, hostSteamId, params)` (`steam/SteamSocketsTransport.h`), over `ISteamNetworkingSockets` P2P with `params.VirtualPort`. Both return null for a null interface, a host id of 0 or `IsAlive` saying no. It is `final` and does not talk to `SteamTransport`.
- Peers are counters from 1 (`SteamIdOf(peer)` maps back, 0 once gone). `Connected` is raised when the connection is up; a message that beats its `Connected` callback raises `Connected` first (on the first message), so `Connected` always comes before a peer's packets. A peer's last packets come before its `Disconnected`.
- Lanes: 0 reliable, 1 unreliable (`NoNagle`), 2 sequenced. Lane 2 carries a 2-byte wrapping sequence in front of the payload and the receiver drops anything not newer (`UnreliableSequenced` is enforced here, `SequencedIsOrdered` true). Lane 2 therefore sends up to `MAX_UNRELIABLE_BYTES + 2` bytes (1102), under the 1200 bytes Steam's UDP side recommends; the SDK has no compile-time data MTU, so the real value is known only at run time. A short lane 2 message is dropped and warned once.
- Admission: the host asks `allowed(steamId)` when a connection arrives and again each `Poll`. A user it refuses is held for `AdmitWait` (3 s), since the lobby may list a rejoiner late, then closed; the client sees `Disconnected` with `ConnectFailed` and the detail "not in the lobby". At most `MaxPendingConnects` (64) wait; the overflow is refused at once with a warning, and the client sees `ConnectFailed` with the detail "the host is busy" (not "not in the lobby"). An allowed user is still admitted when the cap is full. A host with no `allowed` (null) behaves like `SteamTransport`'s: it refuses every connection at once, with no hold, and warns once at `Listen`; to admit everyone, pass an `allowed` that returns true (the session handshake is then the only gate). An incoming connection that ends before the host handles it is still closed, so nothing leaks.
- `params.Clock` (null reads `steady_clock`) drives `AdmitWait`, so a test needs no real wait. `MaxReadBytesPerPoll` (256 KB) caps a `Poll`; a `Disconnected` stays back until the rest is read. `Log` gets warnings and errors; there is no other output.
- A client that never reached `Connected` reports `ConnectFailed` whatever Steam's end reason (the Steam code and text stay in the detail); `TimedOut` and the like are for live connections.
- Send buffer: `params.SendBufferBytes` (default 4 MB, 0 keeps Steam's 512 KB) is passed as `k_ESteamNetworkingConfig_SendBufferSize` to the listen socket (accepted connections inherit it) and to `ConnectP2P`. A reliable send Steam refuses (a full buffer) closes that connection and raises `Disconnected` with `Error`, as TCP and UDP do past their queue caps, so the reliable stream never has a hole. A refused unreliable send only logs, once per connection.
- Only the client interfaces are supported: pass `SteamNetworkingSockets()`, not `SteamGameServerNetworkingSockets()`, whose status callbacks arrive through `SteamGameServer_RunCallbacks`, which the transport does not hear (a host would never see a connection).
- Oversize sends (reliable above `k_cbMaxSteamNetworkingSocketsMessageSizeSend`, unreliable above `MAX_UNRELIABLE_BYTES`) are logged as errors and dropped.
- `Disconnect(peer)` closes with linger so queued reliable data arrives, and raises no local event. A broken connection maps Steam's end reason to a `DisconnectReason` (a timeout is `TimedOut`).
- `Close` on a client lingers the same way. On a host it calls `CloseListenSocket`, which closes the accepted connections ungracefully, so the unflushed reliable tail may be lost. To shut down gracefully, `Disconnect` every peer, keep the game running `SteamAPI_RunCallbacks()` for a few frames (about a second) so Steam flushes, then `Close`. `SteamAPI_Shutdown()` right after `Close` can cut the linger short. After `Close` the transport is inert.
- `Capabilities()`: reliable up to `k_cbMaxSteamNetworkingSocketsMessageSizeSend` (512 KB), unreliable `MAX_UNRELIABLE_BYTES`, `UnreliableMayDrop` true, `SequencedIsOrdered` true.
- Tests (`tests/steam/`): `FakeSteamSockets` models the SDK in process (status callbacks only on `RunCallbacks`, per-lane drop and reorder, a clock); the suites are listed in `docs/tests.md`.

## OnlineTransport

- `HostOnline(sockets, utils, allowed, udpPort, steam, udp, udpAddress)` returns a `SteamSocketsTransport` when both interfaces are non-null and `IsAlive` (if set) says yes, otherwise a `UdpTransport` on `udpAddress`:`udpPort` (`0.0.0.0` by default; port 0 picks one, and `dynamic_cast<UdpTransport*>` gives `GetPort()`).
- `JoinOnline(sockets, utils, hostSteamId, std::optional<OnlineAddress>, steam, udp)` returns the Steam transport, else a `UdpTransport` to the address, else null with an error through `steam.Log`: a SteamID alone cannot fall back.
- A Steam transport that returns null while Steam is up (a bad id, no listen socket) falls back the same way, with a warning through `steam.Log`.
- `allowed` applies only to the Steam path: a UDP fallback host admits anyone, and the session handshake is the only gate. A null `allowed` on the Steam path refuses everyone (see SteamSocketsTransport), so pass one that returns true to admit all.
- Both ends must take the same path: a client whose Steam is up always takes the Steam path and never tries the UDP address, so it cannot reach a host that fell back to UDP (the lobby normally guarantees both are the same).
