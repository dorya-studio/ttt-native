// SPDX-License-Identifier: GPL-3.0-or-later
//
// The broker's client: rendezvous.h (runtime/net/PROTOCOL.md).
#include "rt_net/rendezvous.h"

#include <algorithm>
#include <chrono>
#include <cstdio>

namespace rt::net {

const char* phase_name(Phase p) {
	switch (p) {
	case Phase::Registering: return "registering";
	case Phase::Lobby: return "lobby";
	case Phase::Room: return "room";
	case Phase::Started: return "started";
	}
	return "?";
}

double steady_now() {
	return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

LobbyClient::LobbyClient(const ClientConfig& cfg, SendFn send) : cfg_(cfg), send_(std::move(send)) {
	rng_ = cfg.seed ? cfg.seed : uint32_t(std::chrono::steady_clock::now().time_since_epoch().count()) ^ 0x2545f491u;
	if (!rng_) rng_ = 1;
	rng_ ^= rng_ << 13;
	rng_ ^= rng_ >> 17;
	rng_ ^= rng_ << 5;
	nonce_ = rng_ | 1u;
	cfg_.nick = clean_name(cfg_.nick, kMaxNick);
	if (cfg_.nick.empty()) cfg_.nick = "player";
}

void LobbyClient::send(const Endpoint& to, const std::vector<uint8_t>& b) { send_(to, b.data(), b.size()); }

void LobbyClient::send_register(double now) {
	last_reg_ = now;
	RegisterMsg m;
	m.nonce = nonce_;
	m.profile_id = cfg_.profile_id;
	m.nick = cfg_.nick;
	m.version = cfg_.version;
	m.candidates = cfg_.candidates;
	Writer w = begin(kRegister, 0, 0);
	m.write(w);
	send(cfg_.broker, w.b);
}

void LobbyClient::request(uint8_t type, Writer&& w, uint8_t answer) {
	// One outstanding request per type: a newer one replaces it.
	pending_.erase(std::remove_if(pending_.begin(), pending_.end(), [&](const Pending& p) { return p.bytes[5] == type; }),
	               pending_.end());
	Pending p;
	p.bytes = std::move(w.b);
	p.answer = answer;
	if (phase_ != Phase::Registering) {
		send(cfg_.broker, p.bytes);
		p.at = now_;
		p.tries = 1;
	}
	pending_.push_back(std::move(p));
}

void LobbyClient::list(uint16_t offset) {
	Writer w = begin(kList, cid_, token_);
	w.u16(offset);
	request(kList, std::move(w), kRooms);
}

void LobbyClient::create(const std::string& name, int delay, int rounds) {
	Writer w = begin(kCreate, cid_, token_);
	w.str(clean_name(name, kMaxRoomName), kMaxRoomName);
	w.u8(uint8_t(std::clamp(delay, 1, 8)));
	if (clean_rounds(rounds)) w.u8(clean_rounds(rounds));  // optional (an older broker ignores it)
	request(kCreate, std::move(w), kRoom);
}

void LobbyClient::join(uint32_t room) {
	Writer w = begin(kJoin, cid_, token_);
	w.u32(room);
	request(kJoin, std::move(w), kRoom);
}

void LobbyClient::leave() {
	if (phase_ == Phase::Started) phase_ = Phase::Room;
	request(kLeave, begin(kLeave, cid_, token_), kRoom);
}

void LobbyClient::ready(bool on) {
	Writer w = begin(kReady, cid_, token_);
	w.u8(on ? 1 : 0);
	request(kReady, std::move(w), kRoom);
}

void LobbyClient::match_end() {
	if (phase_ == Phase::Started) phase_ = Phase::Room;
	start_ = StartMsg{};
	request(kMatchEnd, begin(kMatchEnd, cid_, token_), kRoom);
}

void LobbyClient::bye() {
	if (!cid_) return;
	const std::vector<uint8_t> b = bye_packet();
	for (int i = 0; i < 3; ++i) send(cfg_.broker, b);
}

std::vector<uint8_t> LobbyClient::relay_prefix() const {
	if (start_.mode != kLinkRelay) return {};
	return begin(kRelay, cid_, token_).b;
}

std::vector<uint8_t> LobbyClient::keepalive_packet() const {
	Writer w = begin(kPing, cid_, token_);
	w.u32(0);
	w.u16(uint16_t(std::clamp(broker_rtt_ms_, 0.0, 65535.0)));
	w.u16(uint16_t(std::clamp(peer_rtt_ms_, 0.0, 65535.0)));
	return w.b;
}

// A link packet to the peer: directly to `to`, or through the broker when the room is relayed.
void LobbyClient::to_peer(uint8_t type, uint32_t value, const Endpoint* to) {
	Writer inner = begin(type, cid_, key_);
	inner.u32(value);
	if (to) {
		send(*to, inner.b);
		return;
	}
	Writer w = begin(kRelay, cid_, token_);
	w.bytes(inner.b.data(), inner.b.size());
	send(cfg_.broker, w.b);
}

void LobbyClient::report_link(double now) {
	last_report_ = now;
	LinkReportMsg m;
	m.key = key_;
	m.ok = established_ ? 1 : 0;
	m.path = path_;
	m.rtt_ms = link_rtt_ms_;
	Writer w = begin(kLinkReport, cid_, token_);
	m.write(w);
	send(cfg_.broker, w.b);
}

void LobbyClient::tick(double now) {
	now_ = now;
	if (phase_ == Phase::Registering) {
		if (last_reg_ < 0 || now - last_reg_ >= 0.5) send_register(now);
		return;
	}
	if (now - last_rx_ > cfg_.broker_timeout_s) lost_ = true;
	if (phase_ != Phase::Started && (last_ping_ < 0 || now - last_ping_ >= keepalive_s_)) {
		last_ping_ = now;
		Writer w = begin(kPing, cid_, token_);
		w.u32(now_us(now));
		w.u16(uint16_t(std::clamp(broker_rtt_ms_, 0.0, 65535.0)));
		w.u16(uint16_t(std::clamp(peer_rtt_ms_, 0.0, 65535.0)));
		send(cfg_.broker, w.b);
	}
	for (Pending& p : pending_)
		if (p.at < 0 || now - p.at >= 0.5) {
			send(cfg_.broker, p.bytes);
			p.at = now;
			++p.tries;
		}
	const size_t before = pending_.size();
	pending_.erase(std::remove_if(pending_.begin(), pending_.end(), [](const Pending& p) { return p.tries > 8; }),
	               pending_.end());
	if (pending_.size() != before) {
		err_code_ = 0;
		err_ = "the broker did not answer";
		++err_seq_;
	}
	if (!key_ || phase_ == Phase::Started) return;
	// Punching: every 50 ms to each of the peer's addresses until a PUNCH_ACK comes back.
	if (!established_ && !punch_failed_) {
		if (now - punch_at_ > punch_s_) {
			punch_failed_ = true;
			report_link(now);
		} else if (last_punch_ < 0 || now - last_punch_ >= 0.05) {
			last_punch_ = now;
			for (const Endpoint& e : peer_cands_) to_peer(kPunch, now_us(now), &e);
			punch_sent_ += uint32_t(peer_cands_.size());
		}
	}
	// Reports are repeated until the room's mode says the broker decided.
	if ((established_ || punch_failed_) && room_.mode == kLinkPunching && now - last_report_ >= 0.5) report_link(now);
	// The peer's round trip, over the link the room uses.
	const bool direct = room_.mode == kLinkDirect && established_, relayed = room_.mode == kLinkRelay;
	if ((direct || relayed) && (last_peer_ping_ < 0 || now - last_peer_ping_ >= kPeerPingS)) {
		last_peer_ping_ = now;
		to_peer(kPeerPing, now_us(now), direct ? &path_ : nullptr);
	}
}

bool LobbyClient::on_packet(const Endpoint& from, const uint8_t* p, size_t n, double now) {
	now_ = now;
	Reader r(p, n);
	Header h;
	if (!read_header(r, &h) || h.version != kProtoVersion) return false;
	if (h.type >= kPunch) {
		// Directly from the peer, or relayed by the broker (the same packet, from its address).
		on_peer_packet(from, h, r, now, from == cfg_.broker);
		return true;
	}
	if (from != cfg_.broker) return true;
	last_rx_ = now;
	lost_ = false;
	auto answered = [&](uint8_t type) {
		pending_.erase(std::remove_if(pending_.begin(), pending_.end(), [&](const Pending& q) { return q.answer == type; }),
		               pending_.end());
	};
	switch (h.type) {
	case kWelcome: {
		WelcomeMsg m;
		if (!m.read(r) || m.nonce != nonce_ || phase_ != Phase::Registering) return true;
		cid_ = m.cid;
		token_ = m.token;
		observed_ = m.observed;
		keepalive_s_ = std::max(0.5, m.keepalive_ms / 1000.0);
		phase_ = Phase::Lobby;
		// Requests made before the welcome carry no id: rewrite their headers.
		for (Pending& q : pending_) {
			Writer hw = begin(q.bytes[5], cid_, token_);
			std::copy(hw.b.begin(), hw.b.end(), q.bytes.begin());
			q.at = -1;
		}
		return true;
	}
	case kPong: {
		const uint32_t t = r.u32();
		if (r.ok && t) {
			const double ms = double(now_us(now) - t) * 1e-3;
			if (ms >= 0 && ms < 10000) broker_rtt_ms_ = broker_rtt_ms_ < 0 ? ms : broker_rtt_ms_ * 0.7 + ms * 0.3;
		}
		return true;
	}
	case kRooms: {
		RoomsMsg m;
		if (!m.read(r)) return true;
		rooms_ = std::move(m);
		++rooms_seq_;
		answered(kRooms);
		return true;
	}
	case kRoom: {
		RoomMsg m;
		if (!m.read(r)) return true;
		answered(kRoom);
		if (m.id == 0 || m.key != key_ || m.members.size() < 2) {
			// Left the room, or the peer left (a new key comes with the next PEER).
			if (m.key != key_ || m.members.size() < 2) {
				key_ = 0;
				established_ = punch_failed_ = heard_ = false;
				path_ = Endpoint{};
				peer_rtt_ms_ = -1;
				rtt_samples_.clear();
			}
		}
		room_ = std::move(m);
		++room_seq_;
		if (phase_ != Phase::Started) phase_ = room_.id ? Phase::Room : Phase::Lobby;
		return true;
	}
	case kPeer: {
		PeerMsg m;
		if (!m.read(r) || m.key == key_ || phase_ == Phase::Started) return true;
		key_ = m.key;
		peer_cid_ = m.peer_cid;
		peer_cands_ = m.candidates;
		punch_at_ = now;
		punch_s_ = std::max(0.5, m.punch_ms / 1000.0);
		last_punch_ = last_report_ = last_peer_ping_ = -1;
		established_ = heard_ = false;
		punch_sent_ = punch_heard_ = ack_heard_ = 0;
		punch_failed_ = cfg_.force_relay;
		path_ = Endpoint{};
		link_rtt_ms_ = 0;
		peer_rtt_ms_ = -1;
		rtt_samples_.clear();
		room_.key = key_;
		room_.mode = kLinkPunching;
		if (punch_failed_) report_link(now);
		return true;
	}
	case kStart: {
		StartMsg m;
		if (!m.read(r)) return true;
		Writer w = begin(kStartAck, cid_, token_);
		w.u32(m.key);
		send(cfg_.broker, w.b);
		if (phase_ == Phase::Started) return true;
		start_ = m;
		if (start_.mode == kLinkDirect && !start_.peer.valid()) start_.peer = path_;
		phase_ = Phase::Started;
		pending_.clear();
		return true;
	}
	case kError: {
		const uint8_t code = r.u8();
		std::string text = r.str(255);
		err_code_ = code;
		err_ = text.empty() ? error_text(code) : text;
		++err_seq_;
		pending_.erase(std::remove_if(pending_.begin(), pending_.end(), [](const Pending& q) { return q.bytes[5] != kList; }),
		               pending_.end());
		if (code == kErrUnknownClient && phase_ != Phase::Registering) {
			// The broker forgot this client (restart, timeout): register anew.
			phase_ = Phase::Registering;
			cid_ = token_ = 0;
			nonce_ = (nonce_ * 1664525u + 1013904223u) | 1u;
			room_ = RoomMsg{};
			key_ = 0;
			last_reg_ = -1;
			pending_.clear();
		}
		return true;
	}
	default: return true;
	}
}

void LobbyClient::on_peer_packet(const Endpoint& from, const Header& h, Reader& r, double now, bool relayed) {
	if (!key_ || h.token != key_ || h.cid != peer_cid_) return;
	const uint32_t v = r.u32();
	if (!r.ok) return;
	switch (h.type) {
	case kPunch:
		heard_ = true;
		++punch_heard_;
		// A peer-reflexive address (ICE's term): the peer reached us from an address it did not
		// list (another interface, a VPN); punch back there too.
		if (!relayed && std::find(peer_cands_.begin(), peer_cands_.end(), from) == peer_cands_.end() &&
		    peer_cands_.size() < 8)
			peer_cands_.push_back(from);
		to_peer(kPunchAck, v, relayed ? nullptr : &from);
		return;
	case kPunchAck:
		++ack_heard_;
		if (relayed || established_ || punch_failed_) return;
		established_ = true;
		path_ = from;
		link_rtt_ms_ = uint16_t(std::min<uint32_t>((now_us(now) - v) / 1000u, 65535));
		rtt_samples_.clear();
		rtt_sample(now, double(now_us(now) - v) * 1e-3);
		report_link(now);
		return;
	case kPeerPing: to_peer(kPeerPong, v, relayed ? nullptr : &from); return;
	case kPeerPong: {
		const double ms = double(now_us(now) - v) * 1e-3;
		if (ms >= 0 && ms < 10000) rtt_sample(now, ms);
		return;
	}
	default: return;
	}
}

double robust_rtt_ms(const std::deque<std::pair<double, double>>& samples) {
	if (samples.empty()) return -1;
	double m = samples.front().second;
	for (const auto& s : samples) m = std::min(m, s.second);
	return m;
}

void LobbyClient::rtt_sample(double now, double ms) {
	rtt_samples_.emplace_back(now, ms);
	while (!rtt_samples_.empty() && (now - rtt_samples_.front().first > kRttWindowS || rtt_samples_.size() > 128))
		rtt_samples_.pop_front();
	peer_rtt_ms_ = robust_rtt_ms(rtt_samples_);
}

std::string LobbyClient::punch_info() const {
	char b[96];
	std::snprintf(b, sizeof b, "punch sent %u heard %u acked %u candidates", punch_sent_, punch_heard_, ack_heard_);
	std::string s = b;
	for (const Endpoint& e : peer_cands_) s += " " + e.str();
	return s;
}

void pump(LobbyClient& c, UdpSocket& s, int wait_ms, double now,
          const std::function<void(const Endpoint&, const uint8_t*, size_t)>& other) {
	if (wait_ms > 0) s.wait(wait_ms);
	uint8_t buf[2048];
	for (;;) {
		Endpoint from;
		const long n = s.recv(&from, buf, sizeof buf);
		if (n < 0) break;
		if (!c.on_packet(from, buf, size_t(n), steady_now()) && other) other(from, buf, size_t(n));
	}
	c.tick(wait_ms > 0 ? steady_now() : now);
}

std::string AutoMatch::step(LobbyClient& c, double now) {
	char b[512];
	b[0] = 0;
	if (c.error_seq() != seen_err_) {
		seen_err_ = c.error_seq();
		std::snprintf(b, sizeof b, "broker: %s", c.error().c_str());
		if (s_ == S::Joining) {
			s_ = S::Listing;
			listed_at_ = now;
			seen_rooms_ = c.rooms_seq();
			c.list();
		}
		return b;
	}
	switch (s_) {
	case S::Init:
		if (!c.connected()) break;
		seen_rooms_ = c.rooms_seq();
		c.list();
		listed_at_ = now;
		s_ = S::Listing;
		std::snprintf(b, sizeof b, "broker: registered as %s (seen as %s)", nick_.c_str(), c.observed().str().c_str());
		break;
	case S::Listing: {
		if (c.rooms_seq() == seen_rooms_) break;
		seen_rooms_ = c.rooms_seq();
		const RoomInfo* pick = nullptr;
		for (const RoomInfo& ri : c.rooms())
			if (ri.state == kRoomOpen && ri.members == 1 && ri.compatible && (room_.empty() || ri.name == room_)) {
				pick = &ri;
				break;
			}
		if (pick) {
			joining_ = pick->id;
			c.join(pick->id);
			s_ = S::Joining;
			std::snprintf(b, sizeof b, "broker: joining room '%s' of %s", pick->name.c_str(), pick->host_nick.c_str());
		} else {
			c.create(room_.empty() ? nick_ : room_, delay_, rounds_);
			s_ = S::Joining;
			joining_ = 0;
			std::snprintf(b, sizeof b, "broker: creating room '%s' (delay %d)", (room_.empty() ? nick_ : room_).c_str(), delay_);
		}
		break;
	}
	case S::Joining:
		if (c.phase() == Phase::Room) {
			s_ = S::Waiting;
			listed_at_ = now;
			seen_rooms_ = c.rooms_seq();
			last_members_ = 0;
			last_mode_ = 255;
		}
		break;
	case S::Waiting: {
		if (c.phase() == Phase::Lobby) {
			s_ = S::Init;
			break;
		}
		if (c.phase() != Phase::Room) break;
		const RoomMsg& rm = c.room();
		if (rm.members.size() != last_members_) {
			last_members_ = uint8_t(rm.members.size());
			if (rm.members.size() == 1)
				std::snprintf(b, sizeof b, "broker: in room '%s', waiting for an opponent", rm.name.c_str());
			else
				for (const Member& m : rm.members)
					if (m.slot != rm.your_slot)
						std::snprintf(b, sizeof b, "broker: in a room with %s; connecting (you are P%d)", m.nick.c_str(),
						              rm.your_slot + 1);
			break;
		}
		if (rm.mode != last_mode_) {
			last_mode_ = rm.mode;
			if (rm.mode == kLinkDirect || rm.mode == kLinkRelay) {
				c.ready(true);
				std::snprintf(b, sizeof b, "broker: link %s%s; ready (%s)", link_mode_name(rm.mode),
				              rm.mode == kLinkDirect ? (" via " + c.peer_path().str()).c_str() : " through the broker",
				              c.punch_info().c_str());
			}
			break;
		}
		// Alone in a room: two players who started at once may each have created one; the room
		// with the lower id wins and the other's creator moves there.
		if (rm.members.size() == 1) {
			if (c.rooms_seq() != seen_rooms_) {
				seen_rooms_ = c.rooms_seq();
				for (const RoomInfo& ri : c.rooms())
					if (ri.id < rm.id && ri.state == kRoomOpen && ri.members == 1 && ri.compatible &&
					    (room_.empty() ? true : ri.name == room_)) {
						c.join(ri.id);
						s_ = S::Joining;
						std::snprintf(b, sizeof b, "broker: moving to room '%s' of %s", ri.name.c_str(), ri.host_nick.c_str());
						break;
					}
			} else if (now - listed_at_ > 2.0) {
				listed_at_ = now;
				c.list();
			}
		}
		break;
	}
	}
	(void)joining_;
	return b;
}

}  // namespace rt::net
