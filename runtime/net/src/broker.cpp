// SPDX-License-Identifier: GPL-3.0-or-later
//
// The broker's state machine: broker.h (runtime/net/PROTOCOL.md).
#include "rt_net/broker.h"

#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <cstdio>

namespace rt::net {

bool Broker::Bucket::take(double now, double rate, double burst, double n) {
	if (at < 0) {
		tokens = burst;
		at = now;
	}
	tokens = std::min(burst, tokens + (now - at) * rate);
	at = now;
	if (tokens < n) return false;
	tokens -= n;
	return true;
}

Broker::Broker(const BrokerConfig& cfg, SendFn send) : cfg_(cfg), send_(std::move(send)) {
	rng_ = cfg.seed ? cfg.seed
	                : uint32_t(std::chrono::steady_clock::now().time_since_epoch().count()) ^ 0x9e3779b9u;
	if (!rng_) rng_ = 1;
}

uint32_t Broker::rnd() {
	// xorshift32: ids and keys only need to be unguessable enough for a private broker [I].
	uint32_t x;
	do {
		rng_ ^= rng_ << 13;
		rng_ ^= rng_ >> 17;
		rng_ ^= rng_ << 5;
		x = rng_;
	} while (x == 0);
	return x;
}

void Broker::log(const char* fmt, ...) {
	if (!cfg_.log) return;
	std::va_list ap;
	va_start(ap, fmt);
	std::fputs("broker: ", stderr);
	std::vfprintf(stderr, fmt, ap);
	std::fputc('\n', stderr);
	va_end(ap);
}

void Broker::send(const Endpoint& to, const Writer& w) {
	++st_.sent;
	send_(to, w.b.data(), w.b.size());
}

void Broker::error(const Endpoint& to, uint32_t cid, uint8_t code) {
	Writer w = begin(kError, cid, 0);
	w.u8(code);
	w.str(error_text(code), 120);
	send(to, w);
}

Broker::Client* Broker::find(uint32_t cid) {
	const auto it = clients_.find(cid);
	return it == clients_.end() ? nullptr : &it->second;
}

Broker::Room* Broker::room_of(const Client& c) {
	if (!c.room) return nullptr;
	const auto it = rooms_.find(c.room);
	return it == rooms_.end() ? nullptr : &it->second;
}

Broker::Client* Broker::other(const Room& rm, const Client& c) {
	for (const uint32_t m : rm.members)
		if (m && m != c.cid) return find(m);
	return nullptr;
}

void Broker::on_packet(const Endpoint& from, const uint8_t* p, size_t n, double now) {
	++st_.received;
	Reader r(p, n);
	Header h;
	if (!read_header(r, &h)) {
		++st_.bad;
		return;
	}
	// Relayed datagrams have their own (per client) budget; everything else shares the source
	// address's.
	if (h.type == kRelay) {
		Client* c = find(h.cid);
		if (!c || c->token != h.token || c->ep != from) {
			++st_.bad;
			return;
		}
		c->last_seen = now;
		Room* rm = room_of(*c);
		Client* o = rm ? other(*rm, *c) : nullptr;
		if (!o || rm->mode != kLinkRelay) {
			++st_.bad;
			return;
		}
		const size_t len = n - kHeaderSize;
		if (!c->relay.take(now, cfg_.relay_rate, cfg_.relay_burst) ||
		    !c->relay_bytes.take(now, cfg_.relay_bytes_rate, cfg_.relay_bytes_rate * 2, double(len))) {
			++st_.rate_dropped;
			return;
		}
		++st_.relayed;
		st_.relayed_bytes += len;
		++st_.sent;
		send_(o->ep, p + kHeaderSize, len);
		return;
	}
	if (!ctrl_[from.ip].take(now, cfg_.ctrl_rate, cfg_.ctrl_burst)) {
		++st_.rate_dropped;
		return;
	}
	if (h.version != kProtoVersion) {
		error(from, 0, kErrProtocol);
		return;
	}
	if (h.type == kRegister) {
		handle_register(from, r, now);
		return;
	}
	Client* c = find(h.cid);
	if (!c || c->token != h.token || c->ep != from) {
		// Peer-to-peer packets sent to the broker by mistake, or a client the broker dropped.
		if (h.type < kPunch) error(from, h.cid, kErrUnknownClient);
		else ++st_.bad;
		return;
	}
	c->last_seen = now;
	switch (h.type) {
	case kPing: {
		const uint32_t t = r.u32();
		const uint16_t rtt = r.u16(), prtt = r.u16();
		if (r.ok) {
			c->rtt_ms = rtt;
			c->peer_rtt_ms = prtt;
		}
		Writer w = begin(kPong, c->cid, 0);
		w.u32(t);
		send(from, w);
		return;
	}
	case kList: {
		const uint16_t off = r.u16();
		list(*c, r.ok ? off : 0);
		return;
	}
	case kCreate: {
		const std::string name = clean_name(r.str(kMaxRoomName), kMaxRoomName);
		const uint8_t delay = uint8_t(std::clamp<int>(r.u8(), 1, 8));
		if (!r.ok) {
			error(from, c->cid, kErrBadRequest);
			return;
		}
		// The match length (an optional trailing byte: an older client sends none, 0).
		const uint8_t rounds = r.left() >= 1 ? clean_rounds(r.u8()) : 0;
		if (Room* cur = room_of(*c)) {
			if (cur->name == name && cur->rounds == rounds && cur->members[0] == c->cid && !cur->members[1]) {
				send_room(*c, cur);  // a repeated CREATE
				return;
			}
			leave(*c, now);
		}
		if (rooms_.size() >= cfg_.max_rooms) {
			error(from, c->cid, kErrLimit);
			return;
		}
		uint32_t id;
		do id = rnd() & 0x7fffffffu;
		while (!id || rooms_.count(id));
		Room& rm = rooms_[id];
		rm.id = id;
		rm.name = name.empty() ? c->nick : name;
		rm.profile = c->profile;
		rm.delay = delay;
		rm.rounds = rounds;
		rm.members[0] = c->cid;
		c->room = id;
		c->slot = 0;
		c->ready = false;
		++st_.rooms_created;
		log("room %08x '%s' created by %s (delay %u, rounds %u)", id, rm.name.c_str(), c->nick.c_str(), unsigned(delay),
		    unsigned(rounds));
		push_room(rm, now);
		return;
	}
	case kJoin: {
		const uint32_t id = r.u32();
		if (!r.ok) {
			error(from, c->cid, kErrBadRequest);
			return;
		}
		if (c->room == id) {
			if (Room* cur = room_of(*c)) send_room(*c, cur);  // a repeated JOIN
			return;
		}
		const auto it = rooms_.find(id);
		if (it == rooms_.end()) {
			error(from, c->cid, kErrNoRoom);
			return;
		}
		Room& rm = it->second;
		if (rm.members[0] && rm.members[1]) {
			error(from, c->cid, kErrRoomFull);
			return;
		}
		if (rm.profile != c->profile) {
			error(from, c->cid, kErrProfile);
			return;
		}
		if (c->room) leave(*c, now);
		const int slot = rm.members[0] ? 1 : 0;
		rm.members[slot] = c->cid;
		c->room = id;
		c->slot = uint8_t(slot);
		c->ready = false;
		log("%s joins room %08x '%s'", c->nick.c_str(), id, rm.name.c_str());
		if (rm.members[0] && rm.members[1]) start_link(rm, now);
		push_room(rm, now);
		return;
	}
	case kLeave: {
		leave(*c, now);
		send_room(*c, nullptr);
		return;
	}
	case kReady: {
		const uint8_t v = r.u8();
		Room* rm = room_of(*c);
		if (!r.ok || !rm) {
			send_room(*c, nullptr);
			return;
		}
		if (rm->state != kRoomPlaying) c->ready = v != 0;
		maybe_start(*rm, now);
		push_room(*rm, now);
		return;
	}
	case kLinkReport: {
		LinkReportMsg m;
		Room* rm = room_of(*c);
		if (!m.read(r) || !rm || m.key != rm->key) return;
		c->link = int8_t(m.ok ? 1 : 0);
		c->link_path = m.path;
		if (m.rtt_ms) c->peer_rtt_ms = m.rtt_ms;
		if (rm->mode == kLinkPunching) {
			Client* o = other(*rm, *c);
			if (c->link == 0 || (o && o->link == 0)) rm->mode = kLinkRelay;
			else if (o && c->link == 1 && o->link == 1) rm->mode = kLinkDirect;
			if (rm->mode != kLinkPunching) {
				++(rm->mode == kLinkDirect ? st_.links_direct : st_.links_relay);
				log("room %08x: link %s", rm->id, link_mode_name(rm->mode));
				maybe_start(*rm, now);
				push_room(*rm, now);
			}
		}
		return;
	}
	case kStartAck: {
		const uint32_t key = r.u32();
		Room* rm = room_of(*c);
		if (r.ok && rm && rm->key == key) c->start_acked = true;
		return;
	}
	case kMatchEnd: {
		Room* rm = room_of(*c);
		if (rm && rm->state == kRoomPlaying) {
			rm->state = (rm->members[0] && rm->members[1]) ? kRoomFull : kRoomOpen;
			for (const uint32_t m : rm->members)
				if (Client* mc = find(m)) mc->ready = false;
			log("room %08x: match over (%s)", rm->id, c->nick.c_str());
			push_room(*rm, now);
		} else if (rm) {
			send_room(*c, rm);
		}
		return;
	}
	case kBye: {
		log("%s says bye", c->nick.c_str());
		drop(c->cid, now);
		return;
	}
	default: ++st_.bad; return;
	}
}

void Broker::handle_register(const Endpoint& from, Reader& r, double now) {
	RegisterMsg m;
	if (!m.read(r)) {
		++st_.bad;
		return;
	}
	const auto have = by_ep_.find(from);
	if (have != by_ep_.end()) {
		Client* c = find(have->second);
		if (c && c->nonce == m.nonce) {  // a repeated REGISTER: the same answer
			c->last_seen = now;
			WelcomeMsg wm;
			wm.nonce = c->nonce;
			wm.cid = c->cid;
			wm.token = c->token;
			wm.observed = c->ep;
			wm.keepalive_ms = uint16_t(cfg_.keepalive_s * 1000);
			wm.timeout_ms = uint16_t(std::min(cfg_.client_timeout_s * 1000, 65000.0));
			Writer w = begin(kWelcome, c->cid, 0);
			wm.write(w);
			send(from, w);
			return;
		}
		drop(have->second, now);  // the same socket registers anew: the old client goes
	}
	if (clients_.size() >= cfg_.max_clients) {
		error(from, 0, kErrLimit);
		return;
	}
	size_t same_ip = 0;
	for (const auto& kv : clients_) same_ip += kv.second.ep.ip == from.ip;
	if (same_ip >= cfg_.max_per_ip) {
		error(from, 0, kErrLimit);
		return;
	}
	uint32_t cid;
	do cid = rnd();
	while (clients_.count(cid));
	Client& c = clients_[cid];
	c.cid = cid;
	c.token = rnd();
	c.nonce = m.nonce;
	c.ep = from;
	c.nick = clean_name(m.nick, kMaxNick);
	if (c.nick.empty()) c.nick = "player";
	c.version = clean_name(m.version, 64);
	c.profile = m.profile_id;
	for (const Endpoint& e : m.candidates)
		if (e.valid() && e != from) c.candidates.push_back(e);
	c.last_seen = now;
	by_ep_[from] = cid;
	++st_.registered;
	log("%s registers from %s (profile %016llx, %s)", c.nick.c_str(), from.str().c_str(), (unsigned long long)c.profile,
	    c.version.c_str());
	WelcomeMsg wm;
	wm.nonce = c.nonce;
	wm.cid = cid;
	wm.token = c.token;
	wm.observed = from;
	wm.keepalive_ms = uint16_t(cfg_.keepalive_s * 1000);
	wm.timeout_ms = uint16_t(std::min(cfg_.client_timeout_s * 1000, 65000.0));
	Writer w = begin(kWelcome, cid, 0);
	wm.write(w);
	send(from, w);
}

void Broker::list(const Client& c, uint16_t offset) {
	RoomsMsg m;
	m.offset = offset;
	m.total = uint16_t(std::min<size_t>(rooms_.size(), 65535));
	size_t i = 0;
	for (const auto& kv : rooms_) {
		if (i++ < offset) continue;
		if (m.rooms.size() >= kRoomsPerPage) break;
		const Room& rm = kv.second;
		RoomInfo ri;
		ri.id = rm.id;
		ri.name = rm.name;
		ri.state = rm.state;
		ri.delay = rm.delay;
		ri.rounds = rm.rounds;
		ri.compatible = rm.profile == c.profile ? 1 : 0;
		for (const uint32_t mid : rm.members) {
			const auto it = clients_.find(mid);
			if (!mid || it == clients_.end()) continue;
			++ri.members;
			if (it->second.slot == 0) {
				ri.host_nick = it->second.nick;
				ri.host_rtt_ms = it->second.rtt_ms;
			}
		}
		m.rooms.push_back(ri);
	}
	Writer w = begin(kRooms, c.cid, 0);
	m.write(w);
	send(c.ep, w);
}

void Broker::send_room(const Client& c, const Room* rm) {
	RoomMsg m;
	if (rm) {
		m.id = rm->id;
		m.name = rm->name;
		m.state = rm->state;
		m.delay = rm->delay;
		m.rounds = rm->rounds;
		m.mode = rm->mode;
		m.your_slot = c.slot;
		m.key = rm->key;
		for (const uint32_t mid : rm->members) {
			const auto it = clients_.find(mid);
			if (!mid || it == clients_.end()) continue;
			Member mm;
			mm.slot = it->second.slot;
			mm.cid = mid;
			mm.nick = it->second.nick;
			mm.ready = it->second.ready ? 1 : 0;
			mm.broker_rtt_ms = it->second.rtt_ms;
			mm.peer_rtt_ms = it->second.peer_rtt_ms;
			m.members.push_back(mm);
		}
	}
	Writer w = begin(kRoom, c.cid, 0);
	m.write(w);
	send(c.ep, w);
}

void Broker::push_room(Room& rm, double now) {
	rm.pushed_at = now;
	for (const uint32_t mid : rm.members)
		if (const Client* mc = mid ? find(mid) : nullptr) send_room(*mc, &rm);
}

void Broker::start_link(Room& rm, double now) {
	rm.key = rnd();
	rm.mode = kLinkPunching;
	rm.state = kRoomFull;
	rm.punch_at = now;
	for (const uint32_t mid : rm.members)
		if (Client* mc = find(mid)) {
			mc->link = -1;
			mc->ready = false;
			mc->peer_rtt_ms = 0;
		}
	send_peer(rm, now);
}

void Broker::send_peer(Room& rm, double now) {
	rm.peer_sent_at = now;
	Client* a = find(rm.members[0]);
	Client* b = find(rm.members[1]);
	if (!a || !b) return;
	for (int i = 0; i < 2; ++i) {
		Client* me = i ? b : a;
		Client* them = i ? a : b;
		if (me->link >= 0) continue;  // reported already
		PeerMsg m;
		m.room = rm.id;
		m.key = rm.key;
		m.peer_cid = them->cid;
		m.your_slot = me->slot;
		m.punch_ms = uint16_t(cfg_.punch_s * 1000);
		m.candidates.push_back(them->ep);
		for (const Endpoint& e : them->candidates)
			if (m.candidates.size() <= kMaxCandidates) m.candidates.push_back(e);
		Writer w = begin(kPeer, me->cid, 0);
		m.write(w);
		send(me->ep, w);
	}
}

void Broker::maybe_start(Room& rm, double now) {
	if (rm.state != kRoomFull || (rm.mode != kLinkDirect && rm.mode != kLinkRelay)) return;
	Client* a = find(rm.members[0]);
	Client* b = find(rm.members[1]);
	if (!a || !b || !a->ready || !b->ready) return;
	rm.state = kRoomPlaying;
	rm.session = rnd();
	rm.start_at = now;
	a->start_acked = b->start_acked = false;
	++st_.matches_started;
	log("room %08x: START %s vs %s (%s)", rm.id, a->nick.c_str(), b->nick.c_str(), link_mode_name(rm.mode));
	send_start(rm, *a);
	send_start(rm, *b);
	rm.start_sent_at = now;
}

void Broker::send_start(Room& rm, Client& c) {
	Client* o = other(rm, c);
	if (!o) return;
	StartMsg m;
	m.room = rm.id;
	m.key = rm.key;
	m.session = rm.session;
	m.your_slot = c.slot;
	m.delay = rm.delay;
	m.rounds = rm.rounds;
	m.mode = rm.mode;
	m.peer = rm.mode == kLinkDirect ? c.link_path : Endpoint{};
	m.peer_nick = o->nick;
	Writer w = begin(kStart, c.cid, 0);
	m.write(w);
	send(c.ep, w);
}

void Broker::leave(Client& c, double now) {
	Room* rm = room_of(c);
	c.room = 0;
	c.ready = false;
	c.link = -1;
	if (!rm) return;
	for (uint32_t& m : rm->members)
		if (m == c.cid) m = 0;
	if (!rm->members[0] && !rm->members[1]) {
		log("room %08x closed", rm->id);
		rooms_.erase(rm->id);
		return;
	}
	// The one left becomes P1 (slot 0); the room opens again.
	if (!rm->members[0]) std::swap(rm->members[0], rm->members[1]);
	if (Client* o = find(rm->members[0])) {
		o->slot = 0;
		o->ready = false;
		o->link = -1;
		o->peer_rtt_ms = 0;
	}
	rm->state = kRoomOpen;
	rm->mode = kLinkNone;
	rm->key = 0;
	push_room(*rm, now);
}

void Broker::drop(uint32_t cid, double now) {
	Client* c = find(cid);
	if (!c) return;
	leave(*c, now);
	by_ep_.erase(c->ep);
	clients_.erase(cid);
}

void Broker::tick(double now) {
	std::vector<uint32_t> gone;
	for (const auto& kv : clients_)
		if (now - kv.second.last_seen > cfg_.client_timeout_s) gone.push_back(kv.first);
	for (const uint32_t cid : gone) {
		log("%s timed out", clients_[cid].nick.c_str());
		++st_.timed_out;
		drop(cid, now);
	}
	for (auto& kv : rooms_) {
		Room& rm = kv.second;
		if (rm.mode == kLinkPunching) {
			if (now - rm.punch_at > cfg_.link_deadline_s) {
				rm.mode = kLinkRelay;
				++st_.links_relay;
				log("room %08x: no link report in time: relay", rm.id);
				maybe_start(rm, now);
				push_room(rm, now);
			} else if (now - rm.peer_sent_at >= 0.5) {
				send_peer(rm, now);  // a lost PEER
			}
		}
		if (rm.state == kRoomPlaying && now - rm.start_at < 5.0 && now - rm.start_sent_at >= 0.25) {
			rm.start_sent_at = now;
			for (const uint32_t mid : rm.members)
				if (Client* mc = find(mid); mc && !mc->start_acked) send_start(rm, *mc);
		}
		if (now - rm.pushed_at >= cfg_.room_push_s) push_room(rm, now);
	}
	if (now - last_gc_ > 30) {  // forget idle rate-limit buckets
		last_gc_ = now;
		for (auto it = ctrl_.begin(); it != ctrl_.end();)
			it = now - it->second.at > 30 ? ctrl_.erase(it) : std::next(it);
	}
}

}  // namespace rt::net
