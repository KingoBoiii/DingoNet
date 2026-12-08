# Tests

How the `DingoNet-Tests` cases are built and which file covers which area.

## Rigs

- Network tests run over the loopback transport (a `Conditioner` with a fake clock for lag), or over real sockets on `127.0.0.1` port 0, each poll loop capped by time (`TransportTestUtils.h`: `PumpUntil`, `LogCapture`) (on Windows a refused connect waits out SYN retries).
- `tests/MessageTests.cpp` (the registry), `tests/EpochTests.cpp` (epochs over a lagged loopback rig) and `tests/MirrorTests.cpp` (`RenderClock`, `Tracks`, `Timeline`, `EventQueue`, a simulated 20 Hz feed) cover v0.2.
- `tests/ReplicationTests.cpp` covers `Replicator` over a loopback rig (a host, up to three clients, every link behind a `Conditioner` on a fake clock; lag 100 ms, jitter 30 ms and 10 % loss for the stale-owner and relay-timing tests): spawn order and reuse, grants, denials, `MinHold`, `AllowTransfer`, track filtering and counters, reclaim on `Bye`/`Kick`/timeout, epochs, singleplayer (0 bytes out), batch splitting with epochs on and off (a `Tap` decorator records packet sizes), `Register` clashes, and `OnRaw`/`Now`/`SeatSerial`. Time is only the fake clock, so the file adds well under a second.
- `tests/UdpTests.cpp` covers `UdpTransport` (every delivery, caps, timeouts, a 10 % datagram-loss hook, sessions over UDP, a lagged `Conditioner` stream) and the v0.3 review fixes: failed receives carried through and a broken socket closed after 1 s, half-open connects trimmed to 16 and timed out, the per-address cap, the per-peer queue cap (stalled and draining), the read budget over empty packets, and peers with too few channels. Loops that only send and poll do not sleep: a 1 ms sleep can last 15 ms on Windows. The timing tests have wide limits or a retry because WSL2's wall clock jumps and ENet reads it.
- `tests/LanDiscoveryTests.cpp` covers `LanHost` and `LanBrowser` over real UDP sockets on `127.0.0.1` (a host addressed directly, raw datagrams for the malformed, size-bound and rate-limit cases, a fake clock for query and expiry timing).
- `tests/TransportTests.cpp` runs the shipped conformance kit (`include/DingoNet/Testing/TransportConformance.h`) against TCP, UDP, loopback, `Conditioner` and `Example::MetricsTransport` (one test each, plus one that a broken transport is reported); `DingoNet-SteamTests` runs it against the fake Steam (two linked fakes). The suite is 233 tests, the Steam suite 12.
- Session tests (`tests/SessionTests.cpp`) drive time through `SessionParams::Clock` and pump a fixed number of rounds, with a few runs over TCP (a handshake, a full 32-seat session, 70 idle sockets) and a `FakeSteam` transport for Steam's semantics (silent `Disconnect`, a 1 s ignore window, a returning SteamID as a new connection).

## Cross-OS check

- A cross-OS check closes each transport phase: `DingoNet-Tests --tcp-host=<ip>:<port>` on one machine, `--tcp-client=<ip>:<port>` on the other (`--udp-host=` and `--udp-client=` for `UdpTransport`) (`tests/NetCheck.cpp`, 200 echoed packets).
- From WSL2 in NAT mode a Windows host needs an inbound firewall rule on the `vEthernet (WSL (Hyper-V firewall))` interface (or mirrored networking); the reverse, a WSL2 host on `0.0.0.0` and a Windows client on `127.0.0.1`, needs nothing for TCP; for UDP the client must use the WSL2 address (`wsl hostname -I`), since localhost forwarding carries TCP only.
