// SPDX-License-Identifier: GPL-3.0-or-later
#include "lobby.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

#include "rt_net/proto.h"

namespace rt::boot::lobby {

namespace {

constexpr int kMaxAddr = 64;
constexpr double kConnectWait = 8.0;   // seconds without WELCOME: the broker does not answer
constexpr double kListEvery = 2.0;     // the rooms screen asks for the list this often
constexpr double kResumeWait = 25.0;   // a resumed guest looks for its room this long

// The on-screen keyboard (pads): Latin letters, digits and what addresses use.
const char* const kOskRows[4] = {"1234567890", "qwertyuiop", "asdfghjkl.", "zxcvbnm-_:"};
constexpr int kOskSpecial = 3;  // the last row: delete, space, done

std::string error_text(uint8_t code, const std::string& text) {
	switch (code) {
	case rt::net::kErrNoRoom: return "That room no longer exists";
	case rt::net::kErrRoomFull: return "The room is full";
	case rt::net::kErrProfile: return "Different game version or settings";
	case rt::net::kErrLimit: return "The broker is at its limit: try again later";
	case rt::net::kErrProtocol: return "Different program version: update to play online";
	default: return "Broker error: " + text;
	}
}

// The match length as shown: "Best of 5" for 3 rounds to win (0: not known).
std::string rounds_text(int wins) {
	if (wins <= 0) return "Set by the host";
	return "Best of " + std::to_string(2 * wins - 1);
}
std::string rounds_hint(int wins) {
	if (wins <= 0) return "The host's match length";
	return "First to " + std::to_string(wins) + (wins == 1 ? " round win" : " round wins");
}

std::string fmt(const char* f, double a) {
	char b[64];
	std::snprintf(b, sizeof b, f, a);
	return b;
}

}  // namespace

int auto_delay(double rtt_ms, int adjust) {
	int d = 2;
	if (rtt_ms >= 0) d = std::max(1, int(std::ceil((rtt_ms / 2 + 8.0) / 16.68)));
	return std::clamp(d + adjust, 1, 8);
}

Lobby::Lobby(OnlineIni* ini, LobbyEnv env) : ini_(ini), env_(std::move(env)) {
	addr_ = ini_->get("broker", "");
	nick_ = utf8_cut(ini_->get("nick", ""), rt::net::kMaxNick);
	// O5a: delay_mode=auto (the default, also for an online.ini of an older build, which has
	// delay= only) with delay_adjust=-1|0|1, or delay_mode=fixed with delay=1-8.
	if (ini_->get("delay_mode", "auto") == "fixed") dk_ = std::clamp(ini_->get_int("delay", 2), 1, 8) + 2;
	else dk_ = std::clamp(ini_->get_int("delay_adjust", 0), -1, 1) + 1;
	side_ = ini_->get("side", "left") == "right" ? 1 : 0;
	fullscreen_ = ini_->get_int("fullscreen", 1) != 0;
	rk_ = rollback_setting(ini_->get("rollback", "auto"));
	rounds_ = ini_->get_int("rounds", 3) == 2 ? 2 : 3;  // best of 3 or best of 5 (the default)
	if (addr_.empty()) {
		const auto r = ini_->recent();
		if (!r.empty()) addr_ = r.front();
	}
}

Lobby::~Lobby() {
	if (cl_ && cl_->phase() != rt::net::Phase::Started) drop_client();
}

void Lobby::save_ini() {
	ini_->set("broker", addr_);
	ini_->set("nick", nick_);
	ini_->set("delay_mode", delay_auto() ? "auto" : "fixed");
	if (delay_auto()) ini_->set_int("delay_adjust", delay_adjust());
	else ini_->set_int("delay", delay_fixed());
	ini_->set("side", side_ ? "right" : "left");
	ini_->set_int("fullscreen", fullscreen_ ? 1 : 0);
	ini_->set("rollback", rk_ == 0 ? "off" : rk_ == 1 ? "auto" : std::to_string(rk_ - 1));
	ini_->set_int("rounds", rounds_);
	ini_->save();
}

void Lobby::set_status(const std::string& s, uint32_t col, double now) {
	status_ = s;
	status_col_ = col;
	status_at_ = now;
	if (!s.empty()) std::fprintf(stderr, "rt-boot: lobby: %s\n", s.c_str());
}

void Lobby::go(Screen s, int sel) {
	screen_ = s;
	sel_ = sel;
	osk_ = false;
	editing_.clear();
	if (s == Screen::Side) side_sel_ = side_;
}

bool Lobby::text_field() const { return screen_ == Screen::Connect && field_ < 2 && !osk_; }

std::string* Lobby::field_text() { return field_ == 0 ? &addr_ : field_ == 1 ? &nick_ : nullptr; }

void Lobby::drop_client() {
	if (cl_) {
		cl_->bye();
		cl_.reset();
	}
	sock_.reset();
	connecting_ = false;
}

void Lobby::begin_connect(double now) {
	drop_client();
	std::string err;
	if (addr_.empty()) {
		set_status("Enter the broker's address", kRed, now);
		return;
	}
	if (nick_.empty()) {
		set_status("Enter a nickname", kRed, now);
		return;
	}
	if (!rt::net::resolve(addr_, rt::net::kDefaultBrokerPort, &broker_ep_, &err)) {
		set_status("Address not found: " + err, kRed, now);
		return;
	}
	sock_ = std::make_unique<rt::net::UdpSocket>();
	if (!sock_->open(0, &err)) {
		set_status("Network error: " + err, kRed, now);
		sock_.reset();
		return;
	}
	rt::net::ClientConfig cc;
	cc.broker = broker_ep_;
	cc.nick = nick_;
	cc.profile_id = env_.profile_id;
	cc.version = env_.version;
	cc.force_relay = env_.force_relay;
	if (const uint32_t lip = rt::net::local_ip_toward(broker_ep_)) cc.candidates.push_back(rt::net::Endpoint{lip, sock_->port()});
	rt::net::UdpSocket* s = sock_.get();
	cl_ = std::make_unique<rt::net::LobbyClient>(cc, [s](const rt::net::Endpoint& to, const uint8_t* p, size_t n) { s->send(to, p, n); });
	seen_err_ = cl_->error_seq();
	seen_rooms_ = cl_->rooms_seq();
	connecting_ = true;
	connect_at_ = now;
	set_status("Connecting… waiting for the broker", kAmber, now);
	std::fprintf(stderr, "rt-boot: lobby: broker %s (profile 0x%016llx)\n", broker_ep_.str().c_str(),
	             (unsigned long long)env_.profile_id);
}

void Lobby::connect_now(const std::string& broker, const std::string& nick, double now) {
	addr_ = broker;
	nick_ = utf8_cut(nick, rt::net::kMaxNick);
	go(Screen::Connect);
	field_ = 2;
	begin_connect(now);
}

bool Lobby::resume(double now) {
	const std::string room = ini_->get("resume_room"), broker = ini_->get("resume_broker");
	const bool host = ini_->get_int("resume_host", 0) != 0;
	ini_->erase("resume_room");
	ini_->erase("resume_broker");
	ini_->erase("resume_host");
	ini_->save();
	if (room.empty() || broker.empty()) return false;
	resume_room_ = room;
	resume_host_ = host;
	resuming_ = true;
	resume_until_ = now + kResumeWait;
	addr_ = broker;
	go(Screen::Connect);
	field_ = 2;
	begin_connect(now);
	return true;
}

void Lobby::step_net(double now) {
	if (!cl_) return;
	rt::net::pump(*cl_, *sock_, 0, now);
	if (cl_->error_seq() != seen_err_) {
		seen_err_ = cl_->error_seq();
		set_status(error_text(cl_->error_code(), cl_->error()), kRed, now);
	}
	if (connecting_) {
		if (cl_->connected()) {
			connecting_ = false;
			ini_->add_recent(addr_);
			save_ini();
			set_status("", 0, now);
			go(Screen::Rooms);
			cl_->list();
			last_list_ = now;
			if (resuming_ && resume_host_) {
				room_name_ = resume_room_;
				host_ = true;
				cl_->create(room_name_, create_delay(), rounds_);
				resuming_ = false;
			}
		} else if (now - connect_at_ > kConnectWait) {
			drop_client();
			resuming_ = false;
			set_status("No answer from the broker at " + broker_ep_.str() +
			               ".\nCheck the address, that ttt-broker is running there, and that its UDP port 47700 is open.",
			           kRed, now);
		}
		return;
	}
	if (cl_->broker_lost() && cl_->phase() != rt::net::Phase::Started) {
		drop_client();
		resuming_ = false;
		go(Screen::Connect);
		field_ = 2;
		set_status("Lost the connection to the broker", kRed, now);
		return;
	}
	// A resumed guest: join the room of the last match once its creator has made it again.
	if (resuming_ && !resume_host_ && cl_->phase() == rt::net::Phase::Lobby) {
		if (cl_->rooms_seq() != seen_rooms_) {
			seen_rooms_ = cl_->rooms_seq();
			for (const rt::net::RoomInfo& ri : cl_->rooms())
				if (ri.name == resume_room_ && ri.state == rt::net::kRoomOpen && ri.members == 1 && ri.compatible) {
					room_name_ = ri.name;
					host_ = false;
					cl_->join(ri.id);
					resuming_ = false;
					break;
				}
		}
		if (resuming_ && now - last_list_ > 1.0) {
			cl_->list();
			last_list_ = now;
		}
		if (resuming_ && now > resume_until_) {
			resuming_ = false;
			set_status("Your last room is gone", kAmber, now);
		}
	}
}

void Lobby::set_auto(const std::string& room, const std::string& broker, const std::string& nick, double now) {
	auto_room_ = utf8_cut(room, rt::net::kMaxRoomName);
	if (!broker.empty()) addr_ = broker;
	if (!nick.empty()) nick_ = utf8_cut(nick, rt::net::kMaxNick);
	auto_connect_at_ = auto_create_at_ = auto_ready_at_ = now;
}

void Lobby::step_auto(double now) {
	if (!cl_) {  // not connected (or the broker was lost, or did not answer): again every 10 s
		if (now < auto_connect_at_) return;
		auto_connect_at_ = now + 10;
		connect_now(addr_, nick_, now);
		return;
	}
	if (connecting_ || !cl_->connected()) return;
	const rt::net::Phase ph = cl_->phase();
	if (ph == rt::net::Phase::Lobby) {  // out of a room: make it (again)
		if (now < auto_create_at_) return;
		auto_create_at_ = now + 3;
		room_name_ = auto_room_;
		host_ = true;
		cl_->create(room_name_, create_delay(), rounds_);
		std::fprintf(stderr, "rt-boot: lobby: auto: creating room '%s' (rounds to win %d)\n", room_name_.c_str(), rounds_);
		return;
	}
	if (ph != rt::net::Phase::Room) return;
	const rt::net::RoomMsg& rm = cl_->room();
	bool ready = false;
	for (const rt::net::Member& m : rm.members)
		if (m.slot == rm.your_slot) ready = m.ready != 0;
	if (rm.members.size() < 2 || ready || now < auto_ready_at_) return;
	auto_ready_at_ = now + 2;
	if (screen_ == Screen::Side) go(Screen::Room);
	cl_->ready(true);
	std::fprintf(stderr, "rt-boot: lobby: auto: ready (side %s)\n", side_ ? "right" : "left");
}

Lobby::Result Lobby::step(const UiInput& in, double now) {
	step_net(now);
	Result r = Result::None;
	if (cl_ && cl_->phase() == rt::net::Phase::Started) return Result::Started;
	if (!auto_room_.empty()) {
		step_auto(now);
		if (cl_ && cl_->phase() == rt::net::Phase::Started) return Result::Started;
	}
	if (cl_ && !connecting_ && (screen_ == Screen::Rooms || screen_ == Screen::Connect) && cl_->phase() == rt::net::Phase::Room)
		go(Screen::Room);
	switch (screen_) {
	case Screen::Launcher: step_launcher(in, &r); break;
	case Screen::Settings: step_settings(in); break;
	case Screen::Connect: step_connect(in, now); break;
	case Screen::Rooms: step_rooms(in, now); break;
	case Screen::Room: step_room(in, now); break;
	case Screen::Side: step_side(in, now); break;
	case Screen::Controls: step_controls(in); break;
	}
	if (cl_ && cl_->phase() == rt::net::Phase::Started) return Result::Started;
	return r;
}

void Lobby::step_launcher(const UiInput& in, Result* r) {
	if (in.up) sel_ = (sel_ + 4) % 5;
	if (in.down) sel_ = (sel_ + 1) % 5;
	if (in.back) *r = Result::Quit;
	if (in.help) {
		go(Screen::Controls);
		return;
	}
	if (!in.ok) return;
	switch (sel_) {
	case 0:
		if (cl_ && cl_->connected()) {
			go(Screen::Rooms);
		} else {
			go(Screen::Connect);
			field_ = addr_.empty() ? 0 : nick_.empty() ? 1 : 2;
		}
		break;
	case 1: *r = Result::Original; break;
	case 2: go(Screen::Settings); break;
	case 3: go(Screen::Controls); break;
	default: *r = Result::Quit; break;
	}
}

void Lobby::step_controls(const UiInput& in) {
	if (in.back || in.ok || in.help) go(Screen::Launcher, 3);
}

void Lobby::set_fullscreen(bool on) {
	if (on == fullscreen_) return;
	fullscreen_ = on;
	save_ini();
}

void Lobby::step_settings(const UiInput& in) {
	if (in.up) sel_ = (sel_ + 3) % 4;
	if (in.down) sel_ = (sel_ + 1) % 4;
	const int d = (in.right ? 1 : 0) - (in.left ? 1 : 0);
	if (sel_ == 0 && (d || in.ok)) {
		dk_ = d < 0 ? std::max(0, dk_ - 1) : d > 0 ? std::min(10, dk_ + 1) : (dk_ + 1) % 11;
		save_ini();
	}
	if (sel_ == 1 && (d || in.ok)) {  // O5d: rollback off, auto, 1-7
		rk_ = d < 0 ? std::max(0, rk_ - 1) : d > 0 ? std::min(8, rk_ + 1) : (rk_ + 1) % 9;
		save_ini();
	}
	if (sel_ == 2 && (d || in.ok)) {
		fullscreen_ = !fullscreen_;
		fs_changed_ = true;
		save_ini();
	}
	if (in.back || (sel_ == 3 && in.ok)) go(Screen::Launcher, 2);
}

void Lobby::osk_step(const UiInput& in) {
	if (in.up) osk_r_ = (osk_r_ + 4) % 5;
	if (in.down) osk_r_ = (osk_r_ + 1) % 5;
	const int cols = osk_r_ == 4 ? kOskSpecial : 10;
	osk_c_ = std::min(osk_c_, cols - 1);
	if (in.left) osk_c_ = (osk_c_ + cols - 1) % cols;
	if (in.right) osk_c_ = (osk_c_ + 1) % cols;
	std::string* t = field_text();
	if (in.back) {
		osk_ = false;
		return;
	}
	if (!t || !in.ok) return;
	if (osk_r_ < 4) {
		const char ch = kOskRows[osk_r_][osk_c_];
		if (field_ == 0 ? t->size() < size_t(kMaxAddr) : t->size() < rt::net::kMaxNick) t->push_back(ch);
	} else if (osk_c_ == 0) {
		utf8_pop(t);
	} else if (osk_c_ == 1) {
		if (field_ == 1 && t->size() < rt::net::kMaxNick) t->push_back(' ');
	} else {
		osk_ = false;
	}
}

void Lobby::step_connect(const UiInput& in, double now) {
	editing_ = in.editing;
	if (osk_) {
		osk_step(in);
		return;
	}
	if (in.back) {
		drop_client();
		resuming_ = false;
		set_status("", 0, now);
		go(Screen::Launcher, 0);
		return;
	}
	if (in.tab || in.down) field_ = (field_ + 1) % 3;
	if (in.up) field_ = (field_ + 2) % 3;
	if (field_ < 2) {
		std::string* t = field_text();
		if (!in.text.empty()) {
			for (uint32_t cp : utf8_decode(in.text)) {
				if (field_ == 0) {
					if (cp > 0x20 && cp < 0x7f && t->size() < size_t(kMaxAddr)) t->push_back(char(cp));
				} else if (cp >= 0x20 && cp != 0x7f) {
					std::string n = *t;
					utf8_append(&n, cp);
					if (n.size() <= rt::net::kMaxNick) *t = n;
				}
			}
		}
		if (in.backspace && editing_.empty()) utf8_pop(t);
		// The address field: left and right go through the recent addresses.
		if (field_ == 0 && (in.left || in.right)) {
			const auto rec = ini_->recent();
			if (!rec.empty()) {
				const int n = int(rec.size());
				recent_i_ = recent_i_ < 0 ? (in.right ? 0 : n - 1) : (recent_i_ + (in.right ? 1 : n - 1)) % n;
				addr_ = rec[size_t(recent_i_)];
			}
		}
		if (in.ok && in.pad) {
			osk_ = true;
			osk_r_ = 1;
			osk_c_ = 0;
		} else if (in.ok) {
			field_ += 1;
		}
		return;
	}
	if (in.ok && !connecting_) begin_connect(now);
}

void Lobby::step_rooms(const UiInput& in, double now) {
	if (!cl_) {
		go(Screen::Connect);
		return;
	}
	const auto& rooms = cl_->rooms();
	const int n = int(rooms.size());
	if (in.back) {
		drop_client();
		go(Screen::Connect);
		field_ = 2;
		return;
	}
	if (n > 0) {
		if (in.up) sel_ = (sel_ + n - 1) % n;
		if (in.down) sel_ = (sel_ + 1) % n;
	}
	sel_ = n ? std::min(sel_, n - 1) : 0;
	if (in.refresh || now - last_list_ > kListEvery) {
		cl_->list();
		last_list_ = now;
	}
	if (in.create) {
		room_name_ = utf8_cut(nick_ + "'s room", rt::net::kMaxRoomName);
		host_ = true;
		cl_->create(room_name_, create_delay(), rounds_);
		set_status("", 0, now);
	} else if (in.ok && n > 0) {
		const rt::net::RoomInfo& ri = rooms[size_t(sel_)];
		if (!ri.compatible) {
			set_status("Different game version or settings", kRed, now);
		} else if (ri.members >= 2 || ri.state != rt::net::kRoomOpen) {
			set_status("The room is full", kAmber, now);
		} else {
			room_name_ = ri.name;
			host_ = false;
			cl_->join(ri.id);
			set_status("", 0, now);
		}
	}
}

void Lobby::back_to_room(const std::string& msg, uint32_t col, double now) {
	if (cl_ && cl_->phase() == rt::net::Phase::Started) {
		cl_->resume_after_match(now);
		cl_->match_end();
	}
	go(Screen::Room);
	side_then_ready_ = false;
	set_status(msg, col, now);
}

void Lobby::step_room(const UiInput& in, double now) {
	if (!cl_) {
		go(Screen::Connect);
		return;
	}
	if (cl_->phase() == rt::net::Phase::Lobby && recreate_) {  // made again with the new delay or match length
		recreate_ = false;
		cl_->create(room_name_, create_delay(), rounds_);
		return;
	}
	if (cl_->phase() == rt::net::Phase::Lobby) {  // left, or the room is gone
		go(Screen::Rooms);
		cl_->list();
		last_list_ = now;
		return;
	}
	const rt::net::RoomMsg& rm = cl_->room();
	host_ = rm.your_slot == 0;
	room_name_ = rm.name;
	const bool alone = rm.members.size() < 2;
	bool ready = false;
	for (const rt::net::Member& m : rm.members)
		if (m.slot == rm.your_slot) ready = m.ready != 0;
	if (in.left) sel_ = (sel_ + kRoomItems - 1) % kRoomItems;
	if (in.right) sel_ = (sel_ + 1) % kRoomItems;
	if (in.back) {
		cl_->leave();
		return;
	}
	if (sel_ == 3 && host_ && alone && (in.up || in.down || in.ok)) {  // the match length: best of 3 or 5
		rounds_ = (rounds_changed_at_ > 0 ? rounds_ : session_rounds()) == 3 ? 2 : 3;
		rounds_changed_at_ = now;
		save_ini();
	}
	if (sel_ == 2 && host_ && alone && (in.up || in.down || in.ok)) {
		dk_ = in.down ? std::max(0, dk_ - 1) : in.up ? std::min(10, dk_ + 1) : (dk_ + 1) % 11;
		delay_changed_at_ = now;
		save_ini();
	}
	// The creator alone changed the delay: the room is made again with it (the broker's rooms hold
	// it; a CREATE of the room one is alone in only repeats it): LEAVE, then CREATE once out.
	// The same for the match length, when the broker holds it (an older broker gives 0: the session's
	// HELLO_ACK carries the host's value, nothing to make again).
	const bool rounds_due = rounds_changed_at_ > 0 && now - rounds_changed_at_ > 0.7;
	if ((delay_changed_at_ > 0 && now - delay_changed_at_ > 0.7) || rounds_due) {
		delay_changed_at_ = -1;
		if (rounds_due) rounds_changed_at_ = -1;
		if (host_ && alone && (rm.delay != create_delay() || (rm.rounds && rm.rounds != rounds_))) {
			recreate_ = true;
			cl_->leave();
		}
	}
	if (!in.ok) return;
	switch (sel_) {
	case 0:
		if (ready) {
			cl_->ready(false);
		} else {
			go(Screen::Side);
			side_then_ready_ = true;
		}
		break;
	case 1:
		go(Screen::Side);
		side_then_ready_ = false;
		break;
	case 4: cl_->leave(); break;
	default: break;
	}
}

void Lobby::step_side(const UiInput& in, double now) {
	(void)now;
	if (in.left || in.right) side_sel_ ^= 1;
	if (in.back) {
		go(Screen::Room);
		sel_ = side_then_ready_ ? 0 : 1;
		return;
	}
	if (!in.ok) return;
	side_ = side_sel_;
	save_ini();
	const bool r = side_then_ready_;
	go(Screen::Room);
	sel_ = r ? 0 : 1;
	if (r && cl_ && cl_->phase() == rt::net::Phase::Room) cl_->ready(true);
}

int Lobby::session_delay() const {
	if (cl_ && host_ && delay_auto()) {
		const double r = link_rtt_ms();
		if (r >= 0) return auto_delay(r, delay_adjust());
	}
	if (cl_ && cl_->phase() == rt::net::Phase::Started) return cl_->start().delay;
	if (cl_ && cl_->phase() == rt::net::Phase::Room) return cl_->room().delay;
	return create_delay();
}

int Lobby::session_rounds() const {
	// The room's value when the broker holds it (also for a joiner who became the host when the creator
	// left); else the creator's own setting, or 0 for a joiner (the host's HELLO_ACK gives it).
	int r = 0;
	if (cl_ && cl_->phase() == rt::net::Phase::Started) r = cl_->start().rounds;
	else if (cl_ && cl_->phase() == rt::net::Phase::Room) r = cl_->room().rounds;
	if (r) return r;
	return host_ || !cl_ ? rounds_ : 0;
}

double Lobby::link_rtt_ms() const {
	if (!cl_) return -1;
	double r = cl_->peer_rtt_ms();
	for (const rt::net::Member& m : cl_->room().members)
		if (m.peer_rtt_ms) r = std::max(r, double(m.peer_rtt_ms));
	return r;
}

std::string Lobby::rollback_text() const {
	if (rk_ == 0) return "off";
	if (rk_ == 1) return "auto";
	return std::to_string(rk_ - 1) + (rk_ == 2 ? " frame" : " frames");
}

int rollback_setting(const std::string& v) {
	if (v == "off") return 0;
	if (v == "auto" || v.empty()) return 1;
	char* e = nullptr;
	const long n = std::strtol(v.c_str(), &e, 10);
	if (!e || *e || n < 0) return 1;
	return n == 0 ? 0 : int(std::min(n, 7L)) + 1;
}

std::string Lobby::delay_text() const {
	if (!delay_auto()) return std::to_string(delay_fixed());
	static const char* const adj[3] = {" -1", "", " +1"};
	return std::string("auto") + adj[dk_];
}

// ---- drawing ----

void Lobby::draw(Canvas& c, double now) const {
	c.background();
	switch (screen_) {
	case Screen::Launcher: draw_launcher(c); break;
	case Screen::Settings: draw_settings(c); break;
	case Screen::Connect: draw_connect(c, now); break;
	case Screen::Rooms: draw_rooms(c); break;
	case Screen::Room: draw_room(c); break;
	case Screen::Side: draw_side(c); break;
	case Screen::Controls: draw_controls(c); break;
	}
}

void Lobby::draw_status(Canvas& c, float y) const {
	// A status of two lines (a '\n'): the second below the first.
	size_t at = 0;
	for (float ly = y; at < status_.size(); ly += 36) {
		size_t nl = status_.find('\n', at);
		if (nl == std::string::npos) nl = status_.size();
		if (nl > at) c.text(Canvas::kW / 2, ly, status_.substr(at, nl - at), TextStyle::plain(28, status_col_), H::M, V::M);
		at = nl + 1;
	}
}

void Lobby::draw_launcher(Canvas& c) const {
	const float W = Canvas::kW;
	TextStyle big = TextStyle::menu(120, true);
	big.outline = 5;
	c.text(W / 2, 200, "TTT-Native", big, H::M, V::M);
	c.text(W / 2, 292, "Your own disc, played natively  ·  " + env_.platform, TextStyle::plain(30, kDim), H::M, V::M);
	static const char* const item[5] = {"Online Versus", "Original Game", "Settings", "Controls", "Quit"};
	static const char* const hint[5] = {"Fight another player over the internet or a LAN", "Play the game on this computer",
	                                    "Online input delay, rollback and the display", "Keyboard and gamepad buttons",
	                                    "Close the program"};
	float y = 420;
	for (int i = 0; i < 5; ++i) {
		if (i == sel_) {
			c.bar(W / 2 - 520, y - 46, W / 2 + 520, y + 46);
			c.text(W / 2, y - 4, item[i], TextStyle::menu(58, true), H::M, V::M);
		} else {
			c.text(W / 2, y - 4, item[i], TextStyle::menu(50, false, 1), H::M, V::M);
		}
		y += 100;
	}
	// The selected item's hint, once, between the items and the footer (never over an item).
	if (sel_ >= 0 && sel_ < 5) c.text(W / 2, 924, hint[sel_], TextStyle::plain(28, kSilver), H::M, V::M);
	c.footer({{"Enter / ×", "Select"}, {"↑ ↓", "Move"}, {"F1", "Controls"}, {"Esc / ○", "Quit"}});
}

void Lobby::draw_settings(Canvas& c) const {
	const float W = Canvas::kW;
	c.title("Settings", "Online play and display");
	c.panel(360, 280, W - 360, 900);
	const std::string item[4] = {"Input Delay  ◀ " + delay_text() + " ▶", "Rollback  ◀ " + rollback_text() + " ▶",
	                             fullscreen_ ? "Display  ◀ Full Screen ▶" : "Display  ◀ Window ▶", "Back"};
	static const char* const adj[3] = {" (one frame less)", "", " (one frame more)"};
	const std::string hint[4] = {
	    delay_auto() ? "How long your presses wait online: chosen from the connection" + std::string(adj[dk_])
	                 : "Your presses wait " + std::to_string(delay_fixed()) + (delay_fixed() == 1 ? " frame" : " frames") +
	                       fmt(" (%.0f ms) online: lower feels quicker, higher is steadier", delay_fixed() * 16.68),
	    rk_ == 0   ? "Off: the game waits for the other player's presses every frame"
	    : rk_ == 1 ? "Hides lag by correcting the picture, as much as this computer can"
	               : "Hides up to " + std::to_string(rk_ - 1) + (rk_ == 2 ? " frame" : " frames") + " of lag by correcting the picture",
	    std::string(fullscreen_ ? "The game fills the screen" : "The game runs in a window") + "  ·  F11 switches any time",
	    "Back to the menu"};
	float y = 370;
	for (int i = 0; i < 4; ++i) {
		if (i == sel_) {
			c.bar(W / 2 - 520, y - 46, W / 2 + 520, y + 46, i == 3);
			c.text(W / 2, y - 4, item[i], TextStyle::menu(50, true), H::M, V::M);
		} else {
			c.text(W / 2, y - 4, item[i], TextStyle::menu(44, false, 1), H::M, V::M);
		}
		// Below the item's bar, never over its text.
		c.text(W / 2, y + 64, hint[i], TextStyle::plain(24, i == sel_ ? kSilver : kDim), H::M, V::M);
		y += 140;
	}
	c.footer({{"← →", "Change"}, {"↑ ↓", "Move"}, {"Esc / ○", "Back"}});
}

void Lobby::draw_connect(Canvas& c, double now) const {
	const float W = Canvas::kW;
	c.title("Online Versus", "Connect to a broker");
	c.panel(360, 300, W - 360, 860);
	const TextStyle fl = TextStyle::plain(36, kSilver, 1), fs = TextStyle::plain(24, kDim), fv = TextStyle::plain(44, kWhite);
	const char* const label[2] = {"Broker", "Nickname"};
	const char* const hint[2] = {"Address (port 47700 if none)", "Your name in the rooms"};
	float y = 360;
	for (int i = 0; i < 2; ++i) {
		c.text(430, y, label[i], fl);
		c.text(430, y + 50, hint[i], fs);
		const float bx0 = 760, by0 = y - 6, bx1 = W - 430, by1 = y + 76;
		if (i == field_ && !connecting_) c.bar(bx0, by0, bx1, by1, false);
		else c.box(bx0, by0, bx1, by1, rgba(8, 9, 16), rgba(8, 9, 16), 10, 2, rgba(90, 86, 140));
		const std::string& val = i == 0 ? addr_ : nick_;
		float tw = c.text(bx0 + 26, y + 34, val, fv, H::L, V::M);
		if (i == 0 && !val.empty() && val.find(':') == std::string::npos)
			c.text(bx0 + 26 + tw, y + 34, ":47700", TextStyle::plain(44, kDim), H::L, V::M);
		if (i == field_ && !osk_) {
			if (!editing_.empty()) {
				const float ew = c.text(bx0 + 26 + tw, y + 34, editing_, TextStyle::plain(44, kAmber), H::L, V::M);
				c.line(bx0 + 26 + tw, y + 62, bx0 + 26 + tw + ew, kAmber, 2);
				tw += ew;
			}
			if (int(now * 2) % 2 == 0) c.box(bx0 + 30 + tw, y + 10, bx0 + 34 + tw, y + 58, rgba(255, 220, 120), rgba(255, 220, 120));
		}
		y += 150;
	}
	const auto rec = ini_->recent();
	if (!rec.empty()) {
		std::string r = "Recent: ";
		for (size_t i = 0; i < rec.size() && i < 3; ++i) r += (i ? " · " : "") + rec[i];
		c.text(760, y - 40, r, TextStyle::plain(24, kDim));
		c.text(760, y - 4, "← → in the address field picks a recent one", TextStyle::plain(22, kDim));
	}
	const float by = 740;
	if (field_ == 2) {
		c.bar(W / 2 - 260, by - 40, W / 2 + 260, by + 40);
		c.text(W / 2, by - 4, "Connect", TextStyle::menu(46, true), H::M, V::M);
	} else {
		c.text(W / 2, by - 4, "Connect", TextStyle::menu(42, false, 1), H::M, V::M);
	}
	if (connecting_) {
		const std::string s = "Connecting… waiting for the broker (" + fmt("%.0f", now - connect_at_) + " s)";
		c.text(W / 2, 905, s, TextStyle::plain(28, kAmber), H::M, V::M);
	} else if (!status_.empty()) {
		draw_status(c, 900);
	} else if (addr_.empty()) {
		c.text(W / 2, 900, "No broker yet? One player runs ttt-broker: see \"Playing online\" in README-en.txt",
		       TextStyle::plain(26, kDim), H::M, V::M);
	}
	c.footer({{"Enter / ×", "Connect"}, {"Tab / ↑↓", "Field"}, {"Keyboard", "Type"}, {"Esc / ○", "Back"}});
	if (osk_) draw_osk(c);
}

void Lobby::draw_osk(Canvas& c) const {
	const float W = Canvas::kW, cw = 92, ch = 84, x0 = W / 2 - 5 * cw, y0 = 380;
	c.box(x0 - 40, y0 - 90, x0 + 10 * cw + 40, y0 + 5 * ch + 40, rgba(10, 10, 20, 240), rgba(10, 10, 20, 240), 18, 2, kEdge);
	c.text(W / 2, y0 - 50, field_ == 0 ? "Broker address" : "Nickname", TextStyle::plain(30, kSilver, 1), H::M, V::M);
	for (int r = 0; r < 4; ++r)
		for (int k = 0; k < 10; ++k) {
			const float x = x0 + float(k) * cw, y = y0 + float(r) * ch;
			const bool on = osk_r_ == r && osk_c_ == k;
			c.box(x + 4, y + 4, x + cw - 4, y + ch - 4, on ? rgba(196, 190, 240, 200) : rgba(40, 40, 64), on ? rgba(104, 98, 170, 200) : rgba(40, 40, 64), 8);
			c.text(x + cw / 2, y + ch / 2, std::string(1, kOskRows[r][k]), TextStyle::plain(38, on ? kWhite : kSilver, 1), H::M, V::M);
		}
	static const char* const sp[kOskSpecial] = {"Delete  ⌫", "Space", "Done"};
	for (int k = 0; k < kOskSpecial; ++k) {
		const float w = 10 * cw / kOskSpecial, x = x0 + float(k) * w, y = y0 + 4 * ch;
		const bool on = osk_r_ == 4 && osk_c_ == k;
		c.box(x + 4, y + 4, x + w - 4, y + ch - 4, on ? rgba(196, 190, 240, 200) : rgba(40, 40, 64), on ? rgba(104, 98, 170, 200) : rgba(40, 40, 64), 8);
		c.text(x + w / 2, y + ch / 2, sp[k], TextStyle::plain(30, on ? kWhite : kSilver, 1), H::M, V::M);
	}
}

void Lobby::draw_rooms(Canvas& c) const {
	const float W = Canvas::kW;
	c.title("Rooms", "Broker " + addr_);
	int players = 0;
	const std::vector<rt::net::RoomInfo> empty;
	const auto& rooms = cl_ ? cl_->rooms() : empty;
	for (const auto& r : rooms) players += r.members;
	const double brtt = cl_ ? cl_->broker_rtt_ms() : -1;
	c.status_corner({{nick_ + "  ·  broker ping " + (brtt >= 0 ? fmt("%.0f ms", brtt) : std::string("-")), kSilver},
	                 {std::to_string(rooms.size()) + (rooms.size() == 1 ? " room · " : " rooms · ") + std::to_string(players) +
	                      (players == 1 ? " player" : " players"),
	                  kDim}});
	c.panel(110, 260, W - 110, 910);
	const std::pair<float, const char*> cols[6] = {{170, "Room"},  {700, "Host"},   {1040, "Ping"},
	                                               {1270, "State"}, {1450, "Delay"}, {1620, "Rounds"}};
	for (const auto& [x, s] : cols) c.text(x, 290, s, TextStyle::plain(26, kDim, 1));
	c.line(150, 336, W - 150, rgba(80, 76, 130), 2);
	if (rooms.empty()) {
		c.text(W / 2, 520, "No Rooms Yet", TextStyle::menu(50, false, 1), H::M, V::M);
		c.text(W / 2, 590, "Create one with □ or C", TextStyle::plain(28, kDim), H::M, V::M);
	}
	const int first = std::max(0, std::min(sel_ - 2, int(rooms.size()) - 5));
	float y = 380;
	for (int i = first; i < int(rooms.size()) && i < first + 5; ++i) {
		const rt::net::RoomInfo& r = rooms[size_t(i)];
		const bool ok = r.compatible != 0;
		const uint32_t tc = ok ? kSilver : kDim;
		if (i == sel_) {
			c.bar(130, y - 30, W - 112, y + 50);
			c.text(170, y - 14, r.name, TextStyle::menu(38, true));
		} else {
			c.text(170, y - 14, r.name, TextStyle::plain(36, tc, 1));
		}
		c.text(700, y - 12, r.host_nick, TextStyle::plain(32, tc));
		const double ms = (brtt >= 0 ? brtt : 0) + double(r.host_rtt_ms);
		c.ping_bars(1040, y + 18, ms);
		c.text(1095, y - 8, fmt("~%.0f ms", ms), TextStyle::plain(30, tc));
		const char* st = !ok ? "Other version" : r.state == rt::net::kRoomPlaying ? "Playing" : r.members >= 2 ? "Full" : "Open";
		const uint32_t sc = !ok ? kRed : r.state == rt::net::kRoomPlaying ? kDim : r.members >= 2 ? kAmber : kGreen;
		c.text(1270, y - 8, st, TextStyle::plain(30, sc, 1));
		c.text(1450, y - 8, std::to_string(int(r.delay)) + (r.delay == 1 ? " frame" : " frames"), TextStyle::plain(30, tc));
		// The match length (a room of an older client, or an older broker: not known, "-").
		c.text(1620, y - 8, r.rounds ? rounds_text(r.rounds) : std::string("-"), TextStyle::plain(30, tc));
		y += 100;
	}
	if (!status_.empty()) draw_status(c, 852);
	else
		c.text(170, 852, "~ping is an estimate: the room shows the real one", TextStyle::plain(22, kDim));
	c.footer({{"Enter / ×", "Join"}, {"□ / C", "Create Room"}, {"△ / R", "Refresh"}, {"Esc / ○", "Back"}});
}

void Lobby::draw_room(Canvas& c) const {
	const float W = Canvas::kW;
	if (!cl_) return;
	const rt::net::RoomMsg& rm = cl_->room();
	const bool alone = rm.members.size() < 2;
	c.title(rm.name, "Room  ·  " + std::to_string(rm.members.size()) + (alone ? " player" : " players") + "  ·  the room's creator is P1");
	const double prtt = cl_->peer_rtt_ms();
	if (alone) {
		c.status_corner({{"Waiting for an opponent", kDim}});
	} else {
		const bool relay = rm.mode == rt::net::kLinkRelay, direct = rm.mode == rt::net::kLinkDirect;
		c.status_corner({{direct ? "Direct link" : relay ? "Relayed by the broker" : "Linking…",
		                  direct ? kGreen : relay ? kAmber : kDim},
		                 {"Opponent ping " + (prtt >= 0 ? fmt("%.0f ms", prtt) : std::string("-")), kSilver}});
	}
	for (int slot = 0; slot < 2; ++slot) {
		const float x0 = slot == 0 ? 110 : W - 760, x1 = slot == 0 ? 760 : W - 110, y0 = 270, y1 = 720, cx = (x0 + x1) / 2;
		c.panel(x0, y0, x1, y1);
		c.text(cx, y0 + 50, slot == 0 ? "1P  ·  left" : "2P  ·  right", TextStyle::plain(30, kDim, 1), H::M, V::M);
		const rt::net::Member* m = nullptr;
		for (const auto& mm : rm.members)
			if (mm.slot == slot) m = &mm;
		if (!m) {
			c.text(cx, y0 + 150, "…", TextStyle::menu(72, false), H::M, V::M);
			c.text(cx, y0 + 225, "Waiting", TextStyle::plain(26, kDim), H::M, V::M);
			continue;
		}
		const bool me = slot == rm.your_slot;
		c.text(cx, y0 + 150, m->nick, TextStyle::menu(72, me), H::M, V::M);
		c.text(cx, y0 + 225, me ? "You" : "Opponent", TextStyle::plain(26, kDim), H::M, V::M);
		if (m->ready) {
			c.box(cx - 170, y1 - 120, cx + 170, y1 - 50, rgba(30, 90, 50), rgba(30, 90, 50), 14, 3, kGreen);
			c.text(cx, y1 - 85, "READY", TextStyle::plain(32, rgba(220, 255, 220), 2), H::M, V::M);
		} else {
			c.box(cx - 170, y1 - 120, cx + 170, y1 - 50, rgba(40, 40, 58), rgba(40, 40, 58), 14, 2, rgba(110, 110, 140));
			c.text(cx, y1 - 85, "Not ready", TextStyle::plain(30, kDim, 1), H::M, V::M);
		}
	}
	TextStyle vs = TextStyle::menu(140, true);
	vs.outline = 5;
	c.text(W / 2, 420, "VS", vs, H::M, V::M);
	if (!alone) {
		c.ping_bars(W / 2 - 70, 560, prtt);
		c.text(W / 2 - 14, 548, prtt >= 0 ? fmt("%.0f ms", prtt) : std::string("- ms"), TextStyle::plain(36, kSilver, 1), H::L, V::M);
	}
	// O5a: the creator's auto delay follows the measured ping; the joiner sees the room's value.
	const bool shown_auto = host_ && delay_auto();
	const int sd = shown_auto && alone ? -1 : session_delay();
	const std::string dv = sd < 0 ? std::string("auto")
	                              : std::to_string(sd) + (sd == 1 ? " frame (" : " frames (") + fmt("%.0f ms)", sd * 16.68);
	c.text(W / 2, 612, "Input delay: " + dv, TextStyle::plain(28, kSilver), H::M, V::M);
	c.text(W / 2, 648, sd < 0 || shown_auto ? "Set from the ping" : "Set by the host", TextStyle::plain(22, kDim), H::M, V::M);
	// (the creator alone: his choice at once; the room is made again with it a moment later)
	const int sr = host_ && alone && rounds_changed_at_ > 0 ? rounds_ : session_rounds();
	c.text(W / 2, 690, sr ? rounds_text(sr) + "  ·  first to " + std::to_string(sr) : std::string("Rounds: set by the host"),
	       TextStyle::plain(26, kSilver), H::M, V::M);
	c.panel(110, 750, W - 110, 960);
	bool ready = false;
	for (const auto& m : rm.members)
		if (m.slot == rm.your_slot) ready = m.ready != 0;
	const bool setter = host_ && alone;
	const std::string item[kRoomItems] = {ready ? "Cancel Ready" : "Ready", side_ ? "Side: Right" : "Side: Left",
	                                      setter ? "Delay  " + delay_text() : "Delay  " + std::to_string(std::max(1, sd)),
	                                      sr ? rounds_text(sr) : std::string("Rounds  -"), "Leave Room"};
	const std::string hint[kRoomItems] = {"Starts when both are ready", "Your side of the screen",
	                                      setter ? "Input delay: ↑ ↓ changes it" : "Input delay (the host sets it)",
	                                      setter ? rounds_hint(sr) + ": ↑ ↓"
	                                      : sr   ? rounds_hint(sr) + " (the host's)"
	                                             : std::string("Set by the host"),
	                                      "Back to the rooms"};
	float x = 130;
	for (int i = 0; i < kRoomItems; ++i) {
		const float w = 336, cx = x + (w - 40) / 2;
		if (i == sel_) {
			c.bar(x - 10, 790, x + w - 30, 870, false);
			c.text(cx, 822, item[i], TextStyle::menu(40, true), H::M, V::M);
		} else {
			c.text(cx, 822, item[i], TextStyle::plain(34, kSilver, 1), H::M, V::M);
		}
		c.text(cx, 895, hint[i], TextStyle::plain(22, kDim), H::M, V::M);
		x += w;
	}
	if (!status_.empty()) draw_status(c, 246);  // between the title rule and the panels (O3d: the footer took 990)
	if (host_ && alone) c.footer({{"Enter / ×", "Select"}, {"← →", "Move"}, {"↑ ↓", "Change"}, {"Esc / ○", "Leave"}});
	else c.footer({{"Enter / ×", "Select"}, {"← →", "Move"}, {"Esc / ○", "Leave"}});
}

void Lobby::draw_side(Canvas& c) const {
	const float W = Canvas::kW;
	TextStyle t = TextStyle::menu(90, true);
	t.outline = 5;
	c.text(W / 2, 150, "Side Select", t, H::M, V::M);
	c.text(W / 2, 228, "Choose your side of the screen", TextStyle::plain(30, kDim), H::M, V::M);
	const char* const item[2] = {"Left", "Right"};
	const char* const hint[2] = {"You play on the left of your screen", "You play on the right of your screen"};
	for (int i = 0; i < 2; ++i) {
		const float x = W / 2 + (i ? 420.0f : -420.0f);
		c.panel(x - 330, 330, x + 330, 670);
		c.text(x, 390, hint[i], TextStyle::plain(28, kDim), H::M, V::M);
		if (i == side_sel_) {
			c.bar(x - 310, 450, x + 310, 550);
			c.text(x, 492, item[i], TextStyle::menu(64, true), H::M, V::M);
		} else {
			c.text(x, 492, item[i], TextStyle::menu(60, false, 1), H::M, V::M);
		}
	}
	c.footer({{"← →", "Choose"}, {"Enter / ×", "Confirm"}, {"Esc / ○", "Back"}});
}

const std::vector<ControlRow>& control_rows() {
	static const std::vector<ControlRow> rows = {
	    {"Directions", "W A S D  or  arrow keys", "D-pad  or  left stick"},
	    {"□  left punch", "J", "X  (□)"},
	    {"△  right punch", "I", "Y  (△)"},
	    {"×  left kick", "K", "A  (×)"},
	    {"○  right kick", "L", "B  (○)"},
	    {"L1  /  R1", "U  /  O", "LB  /  RB"},
	    {"L2  /  R2", "H  /  ;", "LT  /  RT"},
	    {"Start", "Enter", "Start"},
	    {"Select", "Backspace", "Back / View"},
	    {"Pause menu", "Esc", "Guide"},
	};
	return rows;
}

void Lobby::draw_controls(Canvas& c) const {
	const float W = Canvas::kW;
	c.title("Controls", "Pad 1: the keyboard and any gamepad together");
	c.panel(160, 250, W - 160, 930);
	const float x0 = 230, x1 = 820, x2 = 1330;
	const TextStyle head = TextStyle::plain(26, kDim, 1), cell = TextStyle::plain(32, kSilver), ps2 = TextStyle::plain(32, kWhite, 1);
	c.text(x0, 280, "PS2 button", head);
	c.text(x1, 280, "Keyboard", head);
	c.text(x2, 280, "Gamepad", head);
	c.line(200, 322, W - 200, rgba(80, 76, 130), 2);
	float y = 360;
	for (const ControlRow& r : control_rows()) {
		c.text(x0, y, r.ps2, ps2, H::L, V::M);
		c.text(x1, y, r.key, cell, H::L, V::M);
		c.text(x2, y, r.pad, cell, H::L, V::M);
		y += 50;
	}
	const std::string fs = env_.platform == "Mac" ? "Full screen on or off: F11 or Cmd+Ctrl+F" : "Full screen on or off: F11 or Alt+Enter";
	c.text(x0, y + 14, fs + "   ·   The game's own Options menu can change what each button does.", TextStyle::plain(24, kDim),
	       H::L, V::M);
	c.footer({{"Esc / ○", "Back"}});
}

// ---- during the match ----

void draw_boot_cover(Canvas& c, const std::string& me, const std::string& peer, bool me_p1, double rtt_ms, int delay,
                     double seconds, int rollback) {
	const float W = Canvas::kW;
	c.background();
	TextStyle vs = TextStyle::menu(140, true);
	vs.outline = 5;
	const std::string& left = me_p1 ? me : peer;
	const std::string& right = me_p1 ? peer : me;
	c.text(W / 2 - 480, 420, left, TextStyle::menu(80, me_p1), H::M, V::M);
	c.text(W / 2 + 480, 420, right, TextStyle::menu(80, !me_p1), H::M, V::M);
	c.text(W / 2 - 480, 500, "1P", TextStyle::plain(30, kDim, 1), H::M, V::M);
	c.text(W / 2 + 480, 500, "2P", TextStyle::plain(30, kDim, 1), H::M, V::M);
	c.text(W / 2, 420, "VS", vs, H::M, V::M);
	c.ping_bars(W / 2 - 70, 590, rtt_ms);
	c.text(W / 2 - 14, 578, rtt_ms >= 0 ? fmt("%.0f ms", rtt_ms) : std::string("- ms"), TextStyle::plain(36, kSilver, 1), H::L, V::M);
	const std::string rb = rollback > 0 ? "  ·  rollback " + std::to_string(rollback) : "";
	c.text(W / 2, 650, "Input delay " + std::to_string(delay) + (delay == 1 ? " frame" : " frames") + rb,
	       TextStyle::plain(26, kDim), H::M, V::M);
	const int dots = int(seconds * 2) % 4;
	c.text(W / 2, 800, std::string("Getting Ready") + std::string(size_t(dots), '.'), TextStyle::menu(50, false, 1), H::M, V::M);
	c.text(W / 2, 860, "Character select follows", TextStyle::plain(26, kDim), H::M, V::M);
}

void draw_fight_corner(Canvas& c, double rtt_ms, int delay, const std::string& peer, int rollback) {
	const float W = Canvas::kW, Hh = Canvas::kH;
	const std::string s = (rtt_ms >= 0 ? fmt("%.0f ms", rtt_ms) : std::string("-")) + " · delay " + std::to_string(delay) +
	                      (rollback > 0 ? " · rollback " + std::to_string(rollback) : std::string()) + " · vs " + peer;
	const TextStyle st = TextStyle::plain(26, kSilver, 1);
	const float w = std::max(396.0f, c.measure(s, st) + 85);
	c.box(W - 24 - w, Hh - 86, W - 24, Hh - 24, rgba(0, 0, 0, 150), rgba(0, 0, 0, 150), 12);
	c.ping_bars(W - 4 - w, Hh - 40, rtt_ms);
	c.text(W + 51 - w, Hh - 55, s, st, H::L, V::M);
}

void draw_leave_prompt(Canvas& c, int sel) {
	const float W = Canvas::kW;
	c.fill(rgba(0, 0, 0, 150));
	c.panel(W / 2 - 520, 330, W / 2 + 520, 760);
	c.text(W / 2, 410, "Leave the Match?", TextStyle::menu(72, true), H::M, V::M);
	c.text(W / 2, 480, "Both players go back to the room", TextStyle::plain(26, kDim), H::M, V::M);
	const char* const item[2] = {"Stay", "Leave"};
	const char* const hint[2] = {"Keep fighting", "End the match"};
	for (int i = 0; i < 2; ++i) {
		const float x = W / 2 + (i ? 250.0f : -250.0f), y = 620;
		if (i == sel) {
			c.bar(x - 220, y - 46, x + 220, y + 46);
			c.text(x, y - 6, item[i], TextStyle::menu(50, true), H::M, V::M);
		} else {
			c.text(x, y - 6, item[i], TextStyle::menu(44, false, 1), H::M, V::M);
		}
		c.text(x, y + 34, hint[i], TextStyle::plain(24, kDim), H::M, V::M);
	}
}

void draw_pause_menu(Canvas& c, int sel, bool launcher) {
	const float W = Canvas::kW;
	c.fill(rgba(0, 0, 0, 150));
	const int n = launcher ? 3 : 2;
	const float top = 280, bottom = top + 190 + float(n) * 100 + 60;
	c.panel(W / 2 - 560, top, W / 2 + 560, bottom);
	c.text(W / 2, top + 80, "Paused", TextStyle::menu(72, true), H::M, V::M);
	const char* const item[3] = {"Resume", launcher ? "Return to Launcher" : "Quit", "Quit"};
	float y = top + 200;
	for (int i = 0; i < n; ++i) {
		if (i == sel) {
			c.bar(W / 2 - 440, y - 44, W / 2 + 440, y + 44);
			c.text(W / 2, y - 4, item[i], TextStyle::menu(50, true), H::M, V::M);
		} else {
			c.text(W / 2, y - 4, item[i], TextStyle::menu(44, false, 1), H::M, V::M);
		}
		y += 100;
	}
	c.text(W / 2, bottom - 44, "Keys: J I K L = □ △ × ○  ·  Enter = Start  ·  F11 = full screen", TextStyle::plain(24, kDim), H::M,
	       V::M);
	c.footer({{"Enter / ×", "Choose"}, {"↑ ↓", "Move"}, {"Esc / ○", "Resume"}});
}

void draw_end_message(Canvas& c, const std::string& msg, uint32_t col) {
	const float W = Canvas::kW;
	c.fill(rgba(0, 0, 0, 170));
	c.panel(W / 2 - 700, 400, W / 2 + 700, 680);
	c.text(W / 2, 500, msg, TextStyle::plain(40, col, 1), H::M, V::M);
	c.text(W / 2, 590, "Back to the room", TextStyle::plain(28, kDim), H::M, V::M);
}

}  // namespace rt::boot::lobby
