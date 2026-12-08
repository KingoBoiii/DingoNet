# Steam transport (source)

`SteamTransport` implements `Dingo::Net::Transport` over `ISteamNetworkingMessages` (channel 0).
It ships as source: the game compiles it against its own Steamworks SDK. DingoNet's default build
and CI never touch this folder; generating with `--steam-sdk=<SDK root>` adds
`DingoNet-SteamTests`, which runs it against a fake `ISteamNetworkingMessages` (no Steam needed).

- Add `SteamTransport.cpp` to the game's project, behind a define such as `DN_STEAM`, with the
  SDK's `public/` on the include path and `<DingoNet/...>` from the package.
- Call `SteamAPI_Init()` first, then
  `SteamTransport::Create(SteamNetworkingMessages(), hostSteamId, allowed, log)`:
  `hostSteamId` is the lobby owner for a client and 0 for a host; `allowed(steamId)` says whether
  a user is in the lobby; `log` is optional (route it to your own log).
- Destroy the transport before `SteamAPI_Shutdown()`, or pass `isAlive` (fifth argument, false
  once Steam is down): while it is false no call reaches Steam, so a `Session` that outlives
  the shutdown can still `Stop()` (its `Bye` goes nowhere). The transport's Steam callbacks
  still unregister in its destructor. After `Close` the transport is inert: `Send`, `Poll`
  and `Disconnect` do nothing.
- Lobby code stays in the game. Peers are SteamIDs. Needs C++20. Pump `Poll` once a frame, from
  the thread that runs `SteamAPI_RunCallbacks()`.
- After `Disconnect` a peer's messages are dropped for 1 s, so packets still in flight don't
  bring it back as a new connection; a session `Hello` (first byte `0xF0`) ends that early, so a
  client that rejoins the moment it is kicked or timed out gets in.
- A host holds a `Hello` (and what follows it) or a session request from a user `allowed`
  doesn't yet say yes to for up to 3 s, and asks
  again each `Poll`: a rejoin over a Steam session still open from the last game can arrive
  before the host's lobby lists the user again.

# Steam sockets transport (source)

`SteamSocketsTransport` implements `Transport` over `ISteamNetworkingSockets` (one connection per peer),
and `OnlineTransport` picks it or `UdpTransport` at run time. Both ship as source, next to
`SteamTransport`. The two Steam transports do not talk to each other: host and clients pick the same one.

- Add `SteamSocketsTransport.cpp` (and `OnlineTransport.cpp`, which also needs `UdpTransport` from the
  package) to the game's project with the SDK's `public/` on the include path.
- After `SteamAPI_Init()`: `SteamSocketsTransport::Listen(SteamNetworkingSockets(), SteamNetworkingUtils(), allowed, params)`
  on the host and `Connect(sockets, utils, hostSteamId, params)` on a client, both with the Steam
  API accessors. `params.VirtualPort` must match on both ends.
- `HostOnline(sockets, utils, allowed, udpPort, steamParams, udpParams, udpAddress)` and
  `JoinOnline(sockets, utils, hostSteamId, OnlineAddress{ address, port }, ...)` return a
  `SteamSocketsTransport` while Steam is up and a `UdpTransport` otherwise. The join address is optional,
  but without Steam and without an address `JoinOnline` returns null.
- Use `SteamNetworkingSockets()` (the client interfaces) only, not the game-server ones. A null `allowed` refuses
  every connection. Both ends must take the same path (Steam or UDP).
- Pump `SteamAPI_RunCallbacks()` and the transport's `Poll` once a frame, from one thread. Destroy
  the transport before `SteamAPI_Shutdown()`, or pass `IsAlive`.
- The source is built against the interface versions `SteamNetworkingSockets012` and
  `SteamNetworkingUtils004` and fails to compile against any other (a `static_assert`). It is tested
  with the Steamworks SDK that ships those versions (binaries dated March 2026); any SDK release with
  the same two interfaces works.
- DingoNet redistributes no Steamworks file. The game takes the SDK from Valve under the Steamworks
  SDK Access Agreement.
