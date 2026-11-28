// SPDX-License-Identifier: GPL-3.0-or-later
//
// The broker protocol (O3; runtime/net/PROTOCOL.md is the reference): UDP datagrams, little
// endian, a 16-byte header
//
//   'T' 'T' 'B' '1' | version u8 | type u8 | flags u16 | client id u32 | token u32
//
// then the type's fields. Strings are a u8 byte count and UTF-8 bytes. The same header carries
// the peer-to-peer link packets (PUNCH, PUNCH_ACK, PEER_PING, PEER_PONG: client id = the sender,
// token = the room's session key) and RELAY (client -> broker: the header, then a datagram the
// broker forwards unchanged to the sender's room peer). The lockstep packets ('TTN1',
// runtime/host/tools/net_session.h) travel on the same socket after START.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "rt_net/udp.h"

namespace rt::net {

constexpr uint8_t kProtoVersion = 1;
constexpr size_t kHeaderSize = 16;
constexpr uint16_t kDefaultBrokerPort = 47700;
constexpr size_t kMaxNick = 24;        // bytes of UTF-8
constexpr size_t kMaxRoomName = 32;    // bytes of UTF-8
constexpr size_t kMaxCandidates = 4;
constexpr size_t kRoomsPerPage = 12;
constexpr size_t kMaxDatagram = 1400;
// A room's match length: the rounds a player must win (the game's VS option, 1-5). 0: not given (a client
// or broker older than the field; the game's own setting). These travel as optional trailing fields
// (PROTOCOL.md section 2): an older reader stops before them, an older writer leaves them out.
constexpr uint8_t kMaxRounds = 5;
constexpr uint8_t kRoomsRoundsTag = 'R';  // ROOMS: the block of the rooms' round counts after the rooms
inline uint8_t clean_rounds(int v) { return v >= 1 && v <= kMaxRounds ? uint8_t(v) : 0; }

enum MsgType : uint8_t {
	// client -> broker
	kRegister = 1,
	kPing = 3,
	kList = 5,
	kCreate = 7,
	kJoin = 8,
	kLeave = 9,
	kReady = 10,
	kLinkReport = 13,
	kStartAck = 16,
	kRelay = 17,
	kMatchEnd = 19,
	kBye = 24,
	// broker -> client
	kWelcome = 2,
	kPong = 4,
	kRooms = 6,
	kRoom = 11,
	kPeer = 12,
	kStart = 15,
	kError = 18,
	// peer <-> peer (directly, or relayed by the broker)
	kPunch = 20,
	kPunchAck = 21,
	kPeerPing = 22,
	kPeerPong = 23,
};

enum ErrorCode : uint8_t {
	kErrUnknownClient = 1,  // re-register
	kErrNoRoom = 2,
	kErrRoomFull = 3,
	kErrProfile = 4,        // the room's simulation profile differs from this client's
	kErrLimit = 5,          // too many clients, rooms or clients from one address
	kErrBadRequest = 6,
	kErrProtocol = 7,       // protocol version differs
	kErrNickTaken = 8,
};
const char* error_text(uint8_t code);

enum RoomState : uint8_t { kRoomOpen = 0, kRoomFull = 1, kRoomPlaying = 2 };
const char* room_state_name(uint8_t s);
// How the two peers of a room reach each other.
enum LinkMode : uint8_t { kLinkNone = 0, kLinkPunching = 1, kLinkDirect = 2, kLinkRelay = 3 };
const char* link_mode_name(uint8_t m);

struct Writer {
	std::vector<uint8_t> b;
	void u8(uint8_t v) { b.push_back(v); }
	void u16(uint16_t v) {
		u8(uint8_t(v));
		u8(uint8_t(v >> 8));
	}
	void u32(uint32_t v) {
		u16(uint16_t(v));
		u16(uint16_t(v >> 16));
	}
	void u64(uint64_t v) {
		u32(uint32_t(v));
		u32(uint32_t(v >> 32));
	}
	void str(const std::string& s, size_t max);  // u8 count, cut at a UTF-8 boundary
	void ep(const Endpoint& e) {
		u32(e.ip);
		u16(e.port);
	}
	void bytes(const void* p, size_t n) {
		const auto* c = static_cast<const uint8_t*>(p);
		b.insert(b.end(), c, c + n);
	}
};

struct Reader {
	const uint8_t* p = nullptr;
	size_t n = 0, at = 0;
	bool ok = true;
	Reader(const uint8_t* data, size_t size) : p(data), n(size) {}
	bool need(size_t k) {
		if (at > n || n - at < k) ok = false;
		return ok;
	}
	uint8_t u8() { return need(1) ? p[at++] : 0; }
	uint16_t u16() {
		const uint16_t lo = u8();
		return uint16_t(lo | uint16_t(u8() << 8));
	}
	uint32_t u32() {
		const uint32_t lo = u16();
		return lo | (uint32_t(u16()) << 16);
	}
	uint64_t u64() {
		const uint64_t lo = u32();
		return lo | (uint64_t(u32()) << 32);
	}
	std::string str(size_t max);  // fails (ok = false) when longer than max
	Endpoint ep() {
		Endpoint e;
		e.ip = u32();
		e.port = u16();
		return e;
	}
	size_t left() const { return at <= n ? n - at : 0; }
};

struct Header {
	uint8_t version = kProtoVersion;
	uint8_t type = 0;
	uint16_t flags = 0;
	uint32_t cid = 0;
	uint32_t token = 0;
};
// Writes the header into a fresh writer.
Writer begin(uint8_t type, uint32_t cid, uint32_t token);
// True when the datagram starts with the broker magic (any version); the header is read and the
// reader left after it.
bool is_broker_packet(const uint8_t* p, size_t n);
bool read_header(Reader& r, Header* h);

// A nickname or room name as shown: control characters dropped, cut to max bytes at a UTF-8
// boundary, spaces trimmed; empty stays empty.
std::string clean_name(const std::string& s, size_t max);

// ---- the messages' bodies (after the header) ----

struct RegisterMsg {
	uint32_t nonce = 0;
	uint64_t profile_id = 0;
	std::string nick, version;
	std::vector<Endpoint> candidates;  // this client's own addresses (LAN), the socket's port
	void write(Writer& w) const;
	bool read(Reader& r);
};

struct WelcomeMsg {
	uint32_t nonce = 0;
	uint32_t cid = 0, token = 0;
	Endpoint observed;          // the client's address as the broker sees it
	uint16_t keepalive_ms = 0;  // ping at least this often
	uint16_t timeout_ms = 0;    // the broker drops a silent client after this
	void write(Writer& w) const;
	bool read(Reader& r);
};

struct RoomInfo {
	uint32_t id = 0;
	std::string name, host_nick;
	uint8_t state = kRoomOpen;
	uint8_t members = 0;
	uint8_t delay = 2;
	uint8_t compatible = 1;   // the room's profile id equals the asking client's
	uint16_t host_rtt_ms = 0; // the host's round trip to the broker
	uint8_t rounds = 0;       // rounds to win (0: not given); in ROOMS' trailing block, not in the row
	void write(Writer& w) const;
	bool read(Reader& r);
};

struct RoomsMsg {
	uint16_t offset = 0, total = 0;
	std::vector<RoomInfo> rooms;
	void write(Writer& w) const;
	bool read(Reader& r);
};

struct Member {
	uint8_t slot = 0;  // 0 = P1 (the room's creator), 1 = P2
	uint32_t cid = 0;
	std::string nick;
	uint8_t ready = 0;
	uint16_t broker_rtt_ms = 0;
	uint16_t peer_rtt_ms = 0;  // 0: not measured
	void write(Writer& w) const;
	bool read(Reader& r);
};

struct RoomMsg {
	uint32_t id = 0;
	std::string name;
	uint8_t state = kRoomOpen;
	uint8_t delay = 2;
	uint8_t mode = kLinkNone;
	uint8_t your_slot = 0;
	uint32_t key = 0;  // the session key of the current link attempt (0: none)
	std::vector<Member> members;
	uint8_t rounds = 0;  // rounds to win (optional trailing field; 0: not given)
	void write(Writer& w) const;
	bool read(Reader& r);
};

struct PeerMsg {
	uint32_t room = 0, key = 0, peer_cid = 0;
	uint8_t your_slot = 0;
	uint16_t punch_ms = 0;              // give up punching after this
	std::vector<Endpoint> candidates;   // the peer's: observed first, then its own
	void write(Writer& w) const;
	bool read(Reader& r);
};

struct LinkReportMsg {
	uint32_t key = 0;
	uint8_t ok = 0;  // 1: a direct path works both ways; 0: punching failed
	Endpoint path;
	uint16_t rtt_ms = 0;
	void write(Writer& w) const;
	bool read(Reader& r);
};

struct StartMsg {
	uint32_t room = 0, key = 0, session = 0;
	uint8_t your_slot = 0, delay = 2, mode = kLinkDirect;
	Endpoint peer;  // the peer's path (direct), or zero (relay: through the broker)
	std::string peer_nick;
	uint8_t rounds = 0;  // the room's rounds to win (optional trailing field; 0: not given)
	void write(Writer& w) const;
	bool read(Reader& r);
};

}  // namespace rt::net
