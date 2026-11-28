// SPDX-License-Identifier: GPL-3.0-or-later
//
// The broker protocol's encoding: proto.h (runtime/net/PROTOCOL.md).
#include "rt_net/proto.h"

namespace rt::net {

namespace {
// The longest prefix of s of at most max bytes that ends on a UTF-8 character boundary.
size_t utf8_cut(const std::string& s, size_t max) {
	if (s.size() <= max) return s.size();
	size_t n = max;
	while (n > 0 && (uint8_t(s[n]) & 0xc0) == 0x80) --n;
	return n;
}
}  // namespace

const char* error_text(uint8_t code) {
	switch (code) {
	case kErrUnknownClient: return "unknown client (register again)";
	case kErrNoRoom: return "no such room";
	case kErrRoomFull: return "the room is full";
	case kErrProfile: return "the room's game settings (simulation profile) differ from yours";
	case kErrLimit: return "the broker is full";
	case kErrBadRequest: return "bad request";
	case kErrProtocol: return "the broker speaks another protocol version";
	case kErrNickTaken: return "the nickname is taken";
	}
	return "error";
}

const char* room_state_name(uint8_t s) {
	switch (s) {
	case kRoomOpen: return "open";
	case kRoomFull: return "full";
	case kRoomPlaying: return "playing";
	}
	return "?";
}

const char* link_mode_name(uint8_t m) {
	switch (m) {
	case kLinkNone: return "none";
	case kLinkPunching: return "punching";
	case kLinkDirect: return "direct";
	case kLinkRelay: return "relay";
	}
	return "?";
}

void Writer::str(const std::string& s, size_t max) {
	const size_t n = utf8_cut(s, std::min<size_t>(max, 255));
	u8(uint8_t(n));
	b.insert(b.end(), s.begin(), s.begin() + long(n));
}

std::string Reader::str(size_t max) {
	const size_t k = u8();
	if (k > max) ok = false;
	if (!ok || !need(k)) return {};
	std::string s(reinterpret_cast<const char*>(p + at), k);
	at += k;
	return s;
}

Writer begin(uint8_t type, uint32_t cid, uint32_t token) {
	Writer w;
	w.b.reserve(64);
	w.u8('T');
	w.u8('T');
	w.u8('B');
	w.u8('1');
	w.u8(kProtoVersion);
	w.u8(type);
	w.u16(0);
	w.u32(cid);
	w.u32(token);
	return w;
}

bool is_broker_packet(const uint8_t* p, size_t n) {
	return n >= kHeaderSize && p[0] == 'T' && p[1] == 'T' && p[2] == 'B' && p[3] == '1';
}

bool read_header(Reader& r, Header* h) {
	if (!is_broker_packet(r.p, r.n)) return false;
	r.at = 4;
	h->version = r.u8();
	h->type = r.u8();
	h->flags = r.u16();
	h->cid = r.u32();
	h->token = r.u32();
	return r.ok;
}

std::string clean_name(const std::string& s, size_t max) {
	std::string o;
	o.reserve(s.size());
	for (const char c : s) {
		const auto u = uint8_t(c);
		if (u < 0x20 || u == 0x7f) continue;
		o.push_back(c);
	}
	// Trim spaces, then cut at a character boundary (an invalid UTF-8 tail is kept as bytes:
	// the drawing side shows a box for it).
	size_t a = 0, e = o.size();
	while (a < e && o[a] == ' ') ++a;
	while (e > a && o[e - 1] == ' ') --e;
	o = o.substr(a, e - a);
	o.resize(utf8_cut(o, max));
	while (!o.empty() && o.back() == ' ') o.pop_back();
	return o;
}

void RegisterMsg::write(Writer& w) const {
	w.u32(nonce);
	w.u64(profile_id);
	w.str(nick, kMaxNick);
	w.str(version, 64);
	const size_t n = std::min(candidates.size(), kMaxCandidates);
	w.u8(uint8_t(n));
	for (size_t i = 0; i < n; ++i) w.ep(candidates[i]);
}

bool RegisterMsg::read(Reader& r) {
	nonce = r.u32();
	profile_id = r.u64();
	nick = r.str(kMaxNick);
	version = r.str(64);
	const uint8_t n = r.u8();
	if (n > kMaxCandidates) return false;
	candidates.clear();
	for (uint8_t i = 0; i < n && r.ok; ++i) candidates.push_back(r.ep());
	return r.ok;
}

void WelcomeMsg::write(Writer& w) const {
	w.u32(nonce);
	w.u32(cid);
	w.u32(token);
	w.ep(observed);
	w.u16(keepalive_ms);
	w.u16(timeout_ms);
}

bool WelcomeMsg::read(Reader& r) {
	nonce = r.u32();
	cid = r.u32();
	token = r.u32();
	observed = r.ep();
	keepalive_ms = r.u16();
	timeout_ms = r.u16();
	return r.ok;
}

void RoomInfo::write(Writer& w) const {
	w.u32(id);
	w.str(name, kMaxRoomName);
	w.str(host_nick, kMaxNick);
	w.u8(state);
	w.u8(members);
	w.u8(delay);
	w.u8(compatible);
	w.u16(host_rtt_ms);
}

bool RoomInfo::read(Reader& r) {
	id = r.u32();
	name = r.str(kMaxRoomName);
	host_nick = r.str(kMaxNick);
	state = r.u8();
	members = r.u8();
	delay = r.u8();
	compatible = r.u8();
	host_rtt_ms = r.u16();
	return r.ok;
}

void RoomsMsg::write(Writer& w) const {
	w.u16(offset);
	w.u16(total);
	const size_t n = std::min(rooms.size(), kRoomsPerPage);
	w.u8(uint8_t(n));
	for (size_t i = 0; i < n; ++i) rooms[i].write(w);
	// The rooms' round counts: a trailing block (older clients stop reading before it).
	w.u8(kRoomsRoundsTag);
	w.u8(uint8_t(n));
	for (size_t i = 0; i < n; ++i) w.u8(rooms[i].rounds);
}

bool RoomsMsg::read(Reader& r) {
	offset = r.u16();
	total = r.u16();
	const uint8_t n = r.u8();
	if (n > kRoomsPerPage) return false;
	rooms.assign(n, RoomInfo{});
	for (auto& ri : rooms)
		if (!ri.read(r)) return false;
	// The optional block of round counts (an older broker sends none: 0, not given).
	if (r.left() >= 2 && r.p[r.at] == kRoomsRoundsTag && r.p[r.at + 1] == n && r.left() >= 2u + n) {
		r.at += 2;
		for (auto& ri : rooms) ri.rounds = clean_rounds(r.u8());
	}
	return r.ok;
}

void Member::write(Writer& w) const {
	w.u8(slot);
	w.u32(cid);
	w.str(nick, kMaxNick);
	w.u8(ready);
	w.u16(broker_rtt_ms);
	w.u16(peer_rtt_ms);
}

bool Member::read(Reader& r) {
	slot = r.u8();
	cid = r.u32();
	nick = r.str(kMaxNick);
	ready = r.u8();
	broker_rtt_ms = r.u16();
	peer_rtt_ms = r.u16();
	return r.ok;
}

void RoomMsg::write(Writer& w) const {
	w.u32(id);
	w.str(name, kMaxRoomName);
	w.u8(state);
	w.u8(delay);
	w.u8(mode);
	w.u8(your_slot);
	w.u32(key);
	const size_t n = std::min<size_t>(members.size(), 2);
	w.u8(uint8_t(n));
	for (size_t i = 0; i < n; ++i) members[i].write(w);
	w.u8(rounds);  // optional trailing field
}

bool RoomMsg::read(Reader& r) {
	id = r.u32();
	name = r.str(kMaxRoomName);
	state = r.u8();
	delay = r.u8();
	mode = r.u8();
	your_slot = r.u8();
	key = r.u32();
	const uint8_t n = r.u8();
	if (n > 2) return false;
	members.assign(n, Member{});
	for (auto& m : members)
		if (!m.read(r)) return false;
	rounds = r.ok && r.left() >= 1 ? clean_rounds(r.u8()) : 0;
	return r.ok;
}

void PeerMsg::write(Writer& w) const {
	w.u32(room);
	w.u32(key);
	w.u32(peer_cid);
	w.u8(your_slot);
	w.u16(punch_ms);
	const size_t n = std::min(candidates.size(), kMaxCandidates + 1);
	w.u8(uint8_t(n));
	for (size_t i = 0; i < n; ++i) w.ep(candidates[i]);
}

bool PeerMsg::read(Reader& r) {
	room = r.u32();
	key = r.u32();
	peer_cid = r.u32();
	your_slot = r.u8();
	punch_ms = r.u16();
	const uint8_t n = r.u8();
	if (n > kMaxCandidates + 1) return false;
	candidates.clear();
	for (uint8_t i = 0; i < n && r.ok; ++i) candidates.push_back(r.ep());
	return r.ok;
}

void LinkReportMsg::write(Writer& w) const {
	w.u32(key);
	w.u8(ok);
	w.ep(path);
	w.u16(rtt_ms);
}

bool LinkReportMsg::read(Reader& r) {
	key = r.u32();
	ok = r.u8();
	path = r.ep();
	rtt_ms = r.u16();
	return r.ok;
}

void StartMsg::write(Writer& w) const {
	w.u32(room);
	w.u32(key);
	w.u32(session);
	w.u8(your_slot);
	w.u8(delay);
	w.u8(mode);
	w.ep(peer);
	w.str(peer_nick, kMaxNick);
	w.u8(rounds);  // optional trailing field
}

bool StartMsg::read(Reader& r) {
	room = r.u32();
	key = r.u32();
	session = r.u32();
	your_slot = r.u8();
	delay = r.u8();
	mode = r.u8();
	peer = r.ep();
	peer_nick = r.str(kMaxNick);
	rounds = r.ok && r.left() >= 1 ? clean_rounds(r.u8()) : 0;
	return r.ok;
}

}  // namespace rt::net
