<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# The broker protocol (version 1)

The online versus broker (`ttt-broker`, `runtime/net/README.md`) and its clients (`rt-boot
--net-broker`, `ttt-broker --client`) speak this over UDP. The code is the reference:
`include/rt_net/proto.h` (encoding), `src/broker.cpp`, `src/rendezvous.cpp`. The broker
only introduces peers; play is peer to peer, relayed by the broker only when the two cannot
reach each other.

## 1. Datagrams

Little endian. Every datagram starts with a 16-byte header:

| Bytes | Field |
|---|---|
| 0-3 | magic `T` `T` `B` `1` |
| 4 | version (1) |
| 5 | type |
| 6-7 | flags (0) |
| 8-11 | client id (0 before WELCOME; the sender's id on peer packets) |
| 12-15 | token (the client's secret from WELCOME; the room's session key on peer packets) |

Strings are a u8 byte count and UTF-8 bytes (nicknames at most 24 bytes, room names 32; the
broker drops control characters, trims spaces and cuts at a character boundary). An endpoint is
a u32 IPv4 address and a u16 port. Datagrams stay under 1,400 bytes.

The lockstep packets (`TTN1`, `runtime/host/tools/net_session.h`) use the same socket after START;
each side ignores the other magic. Their session protocol 3 negotiates rollback in HELLO's
extension block; the broker does not see it.

## 2. Messages

Client to broker (every one after REGISTER must carry the client id and token from WELCOME and
come from the address the broker saw at REGISTER, else ERROR 1):

| Type | Name | Body | Answer |
|---|---|---|---|
| 1 | REGISTER | nonce u32, profile id u64, nickname, version (str, 64), candidate count u8 (up to 4), candidates | WELCOME (repeated REGISTERs with the same nonce get the same WELCOME) |
| 3 | PING | send time u32 (µs, wrapping), this client's broker round trip u16 ms, its peer round trip u16 ms | PONG |
| 5 | LIST | offset u16 | ROOMS |
| 7 | CREATE | name, input delay u8 (1-8), [rounds u8] | ROOM (a client in a room leaves it first) |
| 8 | JOIN | room id u32 | ROOM, or ERROR 2, 3, 4 |
| 9 | LEAVE | - | ROOM with id 0 |
| 10 | READY | 0 or 1 | ROOM |
| 13 | LINK | session key u32, ok u8, path endpoint, round trip u16 ms | (ROOM when the broker decides) |
| 16 | START_ACK | session key u32 | - |
| 17 | RELAY | a whole datagram for the room's peer | (forwarded) |
| 19 | MATCH_END | - | ROOM (the room is full and not ready again: rematch or leave) |
| 24 | BYE | - | - (the client is forgotten and leaves its room) |

Broker to client:

| Type | Name | Body |
|---|---|---|
| 2 | WELCOME | nonce u32, client id u32, token u32, the client's address as seen (endpoint), keepalive u16 ms, timeout u16 ms |
| 4 | PONG | the PING's send time u32 |
| 6 | ROOMS | offset u16, total u16, count u8 (up to 12), per room: id u32, name, P1's nickname, state u8, members u8, delay u8, compatible u8 (the room's profile id equals the asker's), P1's broker round trip u16 ms; [the rounds block: `R` u8, count u8 (the same count), per room rounds u8] |
| 11 | ROOM | id u32 (0: not in a room), name, state u8, delay u8, link mode u8, your slot u8, session key u32, member count u8, per member: slot u8, client id u32, nickname, ready u8, broker round trip u16, peer round trip u16; [rounds u8] |
| 12 | PEER | room id u32, session key u32, the peer's client id u32, your slot u8, punch time u16 ms, candidate count u8, candidates (the peer's address as the broker sees it first, then its own) |
| 15 | START | room id u32, session key u32, session id u32, your slot u8, delay u8, link mode u8, the peer's path (direct; zero when relayed), the peer's nickname; [rounds u8] |
| 18 | ERROR | code u8, text |

Peer to peer (client id = the sender's, token = the session key; directly, or inside RELAY):

| Type | Name | Body |
|---|---|---|
| 20 | PUNCH | send time u32 |
| 21 | PUNCH_ACK | the PUNCH's send time |
| 22 | PEER_PING | send time u32 |
| 23 | PEER_PONG | the PEER_PING's send time |

[Brackets] mark an optional trailing field: a reader takes it when the datagram has the bytes and stops
before it otherwise, so a client or broker without it still reads the rest (no new protocol version). The
one so far is the room's match length, **rounds** to win (1-5; 0 or absent: not given, the game's own
setting): the creator's CREATE gives it (rt-boot's lobby: 3, best of 5, by default, or 2), the broker keeps
it with the room (a repeated CREATE of the room one is alone in is a repeat only with the same name and
rounds) and returns it in ROOM, START and ROOMS' rounds block. The game itself takes it from the host in
the session's HELLO_ACK (`runtime/host/tools/net_session.h`, extension block 6), so a match is the same on
both sides whatever the broker carries.

Room states: 0 open (one member), 1 full, 2 playing. Link modes: 0 none, 1 punching, 2 direct,
3 relay. Error codes: 1 unknown client (register again), 2 no such room, 3 room full, 4 the
room's simulation profile differs, 5 limits, 6 bad request, 7 protocol version, 8 (reserved:
nickname taken).

## 3. A match

1. Each client opens one UDP socket and keeps it for the whole session (the NAT mapping the
   broker sees is the one the peer punches to). REGISTER is repeated every 0.5 s until WELCOME;
   PING every keepalive (2 s); a client silent for the timeout (20 s) is dropped.
2. LIST, then CREATE or JOIN. The room's creator is slot 0 (P1, pad port 0); a joiner must have
   the same profile id (the simulation profile, `runtime/host/tools/sim_profile.h`).
3. **Hole punch.** When the second member joins, the broker draws a session key and sends PEER
   to both (repeated every 0.5 s until each has sent LINK). Each client sends PUNCH to every
   candidate of the peer every 50 ms and answers every PUNCH with a PUNCH_ACK to its source; a
   PUNCH from an address not in the list adds it (peer-reflexive, as in ICE). The first
   PUNCH_ACK fixes the path: the peer answered a datagram this side sent, so both directions
   work. The client reports LINK ok with the path. A client without a PUNCH_ACK after the punch
   time (3 s) reports LINK failed.
4. The broker decides: both ok gives **direct**; either failed, or no report from both within
   the link deadline (punch time + 2 s), gives **relay**. ROOM carries the mode. While the room
   waits, the peers measure their round trip with PEER_PING over the chosen link and report it in
   PING, so ROOM shows it.
5. READY from both, with the link decided, gives START (repeated every 0.25 s for up to 5 s until
   START_ACK). The room is then playing.
6. The lockstep session runs on the same socket: to the peer's path, or (relay) to the broker
   with every datagram inside a RELAY header (client id and token); the broker forwards the
   inner datagram unchanged to the peer's address, so the peer sees it from the broker's address.
   During the match the session sends PING to the broker every 3 s.
7. After the match, MATCH_END returns the room to full and not ready (the link and the session
   key stay); LEAVE or BYE end it. When a member leaves, the other becomes P1 and the room opens
   again.

## 4. Limits

| What | Default | Where |
|---|---|---|
| clients, rooms, clients per IP address | 512, 256, 16 | `BrokerConfig` |
| control datagrams per source IP | 40/s, burst 80 | token bucket; excess dropped silently |
| relayed datagrams per client | 400/s, burst 800, and 96 KiB/s | a lockstep side sends 60-200 a second |
| relay only in a room in relay mode, from the registered address with the token | - | `Broker::on_packet` |

No accounts, no storage, no logs beyond `--log` lines on stderr. The token is a 32-bit random
number: it stops spoofed requests from other addresses, not an attacker who sees the traffic
[I: enough for a broker shared by people who know each other].
