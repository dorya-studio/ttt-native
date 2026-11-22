<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# rt_net: the online versus broker and its client

A broker program players run themselves: it introduces peers and play is peer to peer behind
NATs, by UDP hole punching, with the broker's relay as the fallback. The protocol: `PROTOCOL.md`.
Evidence tags: [V] verified, [I] inference, [T] background knowledge, [?] unknown.

## 1. Targets

| Target | What |
|---|---|
| `rt_net` | `include/rt_net/udp.h` (an IPv4 endpoint and a non-blocking UDP socket on POSIX and Winsock), `proto.h` (the protocol's encoding), `broker.h` (the broker's state machine), `rendezvous.h` (the client: registration, rooms, the punch, the relay, START; `AutoMatch`, the automatic room choice of `rt-boot --net-broker`) |
| `ttt-broker` | the broker program: `ttt-broker [--port 47700] [--log] [--stats S]`; and a test client, `ttt-broker --client HOST[:PORT] --name N --room R [--relay] [--seconds S]`, that matches like rt-boot and then measures the round trip over the chosen link (no game needed) |
| `rt_net_tests` | ctest `rt_net.*`: the encoding, a fuzz pass, and the broker with clients on a simulated network with NATs (open, port-restricted cone, symmetric, two clients behind one router without hairpinning), on a simulated clock; the real sockets on 127.0.0.1 |

The broker and the client are state machines without sockets or clocks (`on_packet`, `tick`, a send
callback): the tests drive them on the simulated network, `ttt-broker` and rt-boot on real sockets.
C++17, no dependency; the lockstep session itself is `runtime/host/tools/net_session.h` (its tests
`rt_boot.net.broker_direct` and `broker_relay` run a broker, two clients and two sessions on the
loopback interface).

## 2. Build

From `runtime/` with everything else, or alone (the broker's machine needs nothing else):

```sh
cmake -S runtime/net -B build/net -DCMAKE_BUILD_TYPE=Release && cmake --build build/net
ctest --test-dir build/net --output-on-failure
build/net/ttt-broker --log          # UDP 47700; forward that UDP port on the router for play over the internet
```

On Windows `scripts/windows/build.ps1` builds `ttt-broker.exe` with rt-boot.

## 3. What the simulated network shows [V `rt_net_tests`]

| Case | Result |
|---|---|
| both public, or one behind a port-restricted NAT | direct after the punch |
| both behind port-restricted cone NATs | direct: the simultaneous punch opens both; the path is each other's public mapping |
| two clients behind one router that does not hairpin | direct over their LAN addresses (the candidates each client sends at REGISTER) |
| a symmetric NAT against a port-restricted one | no punch can work: relay after the punch time (3 s) |
| `--net-force-relay` | relay at once |
| a room's profile differs | the list marks it, JOIN is refused (ERROR 4) |
| a member leaves or falls silent | the other stays as P1 and the room opens again; the empty room closes |
| a flood from one address | dropped by the rate limit; other clients unaffected |
| two players create the same room at once | the room with the higher id is given up |
| after a match (MATCH_END) | the room keeps its link; READY from both starts the next match |

## 4. Not done here

- UPnP / NAT-PMP port mapping (a stretch item of O3): not built. Symmetric NATs fall back to the
  relay instead.
- IPv6: the broker and the sessions are IPv4 only.
- The lobby screens (O3 phase B, `runtime/host/tools/lobby.h`) drive `LobbyClient` directly
  instead of `AutoMatch`; the protocol is unchanged (a creator alone in his room who changes the
  input delay leaves it and creates it again, since a repeated CREATE only repeats the room).
