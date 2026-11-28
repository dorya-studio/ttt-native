// SPDX-License-Identifier: GPL-3.0-or-later
//
// The online lobby: rt-boot
// --lobby's screens before the game boots, drawn with lobby_ui.h over black, driven by the
// keyboard or a pad (UiInput, from SDL's events in rt_boot.cpp), and the broker's client
// (runtime/net rendezvous.h) on its own UDP socket:
//
//   launcher (online / original game / settings / controls / quit) -> connect (broker address, nickname)
//   -> rooms (join, create, refresh) -> room (ready, side, input delay, leave) -> side select
//   (left or right: only this player's view) -> READY; both ready -> START: step() returns
//   Started and rt-boot hands the socket to the lockstep session and boots the game.
//
// The room's creator is P1 (the left side in the game), the other P2, always: a player's
// side choice turns only his own view (online_play.h view_turned). The input delay is the
// creator's: changed while he is alone in the room, the room is made again with the new value
// (the broker's rooms carry it), and it is fixed once the opponent is in. O5a: by default it is
// "auto": the creator's rt-boot picks it at START from the round trip measured to the opponent
// (auto_delay: 1 on a LAN), with a -1/0/+1 adjustment; the session's HELLO_ACK carries the host's
// value to the other side (net_session.h), so the broker and the joiner need nothing new. The room
// then carries 2 (+ the adjustment), shown in the room list as before.
//
// The match length (rounds to win, 3 = best of 5 by default, or 2 = best of 3; online.ini rounds=) is the
// creator's too, changed like the delay (alone in the room: the room is made again) and fixed once the
// opponent is in. The broker's rooms carry it (CREATE's optional field; the room list and the room show
// it); the session's HELLO_ACK carries the host's value to the other side (net_session.h extension block
// 6), and both games write it (online_play.h RoundRule). With an older broker the joiner learns it only
// there; with an older peer neither side writes it (the game's own setting: first to 2 online, where there
// is no memory card).
//
// After a match (O3d) rt-boot stays: the match pauses where both games are equal and the room
// screen runs over the game's last picture (back_to_room); the next START continues the game in
// place (the same opponent) or from the VS character select both machines saved in this process
// (rt::host::Host::save_state). The resume keys (online.ini) are still written: started again with
// them (--lobby-resume, the fallback), the lobby connects, the creator makes the room again under
// its name and the other joins it. Rematches inside one session need none of this: the game
// returns to character select by itself.
//
// No sockets are touched by draw(); step() is the only place that sends or receives. A test
// drives step() against a broker on 127.0.0.1 (test_lobby.cpp).
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "lobby_ini.h"
#include "lobby_ui.h"
#include "rt_net/rendezvous.h"
#include "rt_net/udp.h"

namespace rt::boot::lobby {

// One frame's input: edges (pressed this frame) from the keyboard or a pad.
struct UiInput {
	bool up = false, down = false, left = false, right = false;
	bool ok = false, back = false, tab = false;
	bool create = false, refresh = false;  // a pad's Square and Triangle (C and R / F5 outside text fields)
	bool backspace = false;
	bool pad = false;   // the last edge came from a pad (a text field then opens the on-screen keyboard)
	bool shot = false;  // F12: a screenshot (rt-boot --lobby-shots)
	bool menu = false;  // Esc or a pad's Back/Guide: during the match, the leave prompt
	bool help = false;  // F1: the controls page (launcher)
	std::string text;     // committed text (SDL_TEXTINPUT)
	std::string editing;  // the IME's composition (SDL_TEXTEDITING; empty: none)
	bool any() const { return up || down || left || right || ok || back || tab || create || refresh || backspace || !text.empty(); }
};

struct LobbyEnv {
	uint64_t profile_id = 0;
	std::string version;  // rt-boot's build ("rt-boot <build id>")
	bool force_relay = false;
	std::string platform = "Mac";  // shown on the launcher
};

// O5a: the input delay for a round trip of rtt_ms to the opponent (lockstep: the input of frame f
// goes out at f - delay and must arrive one way before f; 8 ms of margin for jitter and the two
// machines' phase), plus `adjust` (-1, 0, +1), in 1-8. An unknown round trip (rtt_ms < 0): 2 (the
// old default), plus `adjust`. RTT 0-17 ms: 1; 18-50: 2; 51-83: 3; 84-117: 4. O5g: the round trip is the
// room's estimate (rendezvous.h robust_rtt_ms: the smallest of the last 30 s of peer pings, which read in
// whole UI frames), and between O5g builds the session corrects it from its own round trip (net_session.h).
int auto_delay(double rtt_ms, int adjust);
// O5d: online.ini's rollback= value as the settings item's index: 0 off ("off", "0"), 1 auto ("auto",
// empty, anything else), 2-8 a window of 1-7 frames ("1".."7"; larger: 7).
int rollback_setting(const std::string& v);

// The room screen's items: Ready, Side, Delay, Rounds, Leave Room.
constexpr int kRoomItems = 5;

class Lobby {
public:
	enum class Screen { Launcher, Settings, Connect, Rooms, Room, Side, Controls };
	enum class Result { None, Quit, Original, Started };

	Lobby(OnlineIni* ini, LobbyEnv env);
	~Lobby();

	// Goes straight to the room named in the resume keys (after a match); false when there are none.
	bool resume(double now);
	// Opens the connect screen and connects at once (tests; rt-boot --lobby-connect).
	void connect_now(const std::string& broker, const std::string& nick, double now);
	// O3d: a match paused (a player left, the link was lost): back in the room without a new process.
	// The client sends MATCH_END (the room is full and not ready again, or open when the opponent has
	// gone); the room screen shows `msg` in its status line. The socket is still the lobby's (the
	// session borrowed it, Config::borrow_fd).
	void back_to_room(const std::string& msg, uint32_t col, double now);

	// O3e (rt-boot --lobby-auto, the unattended CPU player): connect to `broker` as `nick` (retried
	// while the broker does not answer or is lost), create the room `room` (again whenever this
	// client is out of a room), and get ready with the side in online.ini whenever an opponent is in
	// the room: at the first match and after every return to the room.
	void set_auto(const std::string& room, const std::string& broker, const std::string& nick, double now);
	bool automatic() const { return !auto_room_.empty(); }

	Result step(const UiInput& in, double now);
	void draw(Canvas& c, double now) const;

	Screen screen() const { return screen_; }
	bool text_field() const;  // a text field has the focus (rt-boot starts SDL's text input)
	bool fullscreen() const { return fullscreen_; }
	// O5d: the rollback setting (online.ini rollback=off|auto|1-7): -1 auto, 0 off, 1-7 the window.
	int rollback() const { return rk_ == 1 ? -1 : rk_ == 0 ? 0 : rk_ - 1; }
	// The window's full screen switched by its hotkey (F11 ...): the setting follows (online.ini).
	void set_fullscreen(bool on);
	bool fullscreen_changed() {
		const bool c = fs_changed_;
		fs_changed_ = false;
		return c;
	}

	// After Started.
	rt::net::LobbyClient* client() { return cl_.get(); }
	rt::net::UdpSocket* socket() { return sock_.get(); }
	const rt::net::Endpoint& broker() const { return broker_ep_; }
	bool wants_left() const { return side_ == 0; }
	// The session's input delay: the creator's auto delay from the measured round trip, else the
	// room's (START's) value.
	int session_delay() const;
	bool delay_auto() const { return dk_ < 3; }
	int delay_adjust() const { return dk_ - 1; }  // (auto: -1, 0, +1)
	// The session's rounds to win: the creator's own setting; the joiner's the room's (START's, ROOM's) value,
	// 0 when the broker did not carry it (the host's HELLO_ACK then gives it).
	int session_rounds() const;
	// The round trip used for the auto delay: the larger of this side's and the members' reports
	// (-1: not measured yet).
	double link_rtt_ms() const;
	const std::string& room_name() const { return room_name_; }
	bool is_host() const { return host_; }
	const std::string& nick() const { return nick_; }
	const std::string& broker_text() const { return addr_; }

	// For tests and logs: the last status line.
	const std::string& status() const { return status_; }
	// Scripted presses (rt-boot --lobby-script, the checks): "VB:key,..." is turned into input by the caller.

private:
	void set_status(const std::string& msg, uint32_t col, double now);
	void go(Screen s, int sel = 0);
	void begin_connect(double now);
	void drop_client();
	void step_net(double now);
	void step_launcher(const UiInput& in, Result* r);
	void step_settings(const UiInput& in);
	void step_connect(const UiInput& in, double now);
	void step_rooms(const UiInput& in, double now);
	void step_room(const UiInput& in, double now);
	void step_side(const UiInput& in, double now);
	void step_controls(const UiInput& in);
	void step_auto(double now);
	void osk_step(const UiInput& in);
	void draw_launcher(Canvas& c) const;
	void draw_settings(Canvas& c) const;
	void draw_connect(Canvas& c, double now) const;
	void draw_rooms(Canvas& c) const;
	void draw_room(Canvas& c) const;
	void draw_side(Canvas& c) const;
	void draw_controls(Canvas& c) const;
	void draw_osk(Canvas& c) const;
	void draw_status(Canvas& c, float y) const;
	std::string* field_text();
	void save_ini();

	OnlineIni* ini_;
	LobbyEnv env_;
	Screen screen_ = Screen::Launcher;
	int sel_ = 1;          // the launcher's (Original Game at first), settings', rooms' and room's selected item
	std::string status_;   // the status line
	uint32_t status_col_ = 0;
	double status_at_ = -1;

	// Settings (online.ini).
	std::string addr_, nick_;
	// The input delay setting (O5a): dk_ 0-2 auto with adjustment dk_ - 1, 3-10 fixed at dk_ - 2.
	int dk_ = 1;
	int delay_fixed() const { return dk_ - 2; }
	int create_delay() const { return delay_auto() ? auto_delay(-1, delay_adjust()) : delay_fixed(); }
	std::string delay_text() const;  // "auto" (+-1) or the frames
	// The match length setting: rounds to win (2 best of 3, 3 best of 5; online.ini rounds=, default 3).
	int rounds_ = 3;
	double rounds_changed_at_ = -1;
	int side_ = 0;  // 0 left, 1 right
	bool fullscreen_ = true, fs_changed_ = false;
	// O5d: the rollback setting: rk_ 0 off, 1 auto, 2-8 a window of rk_ - 1 frames.
	int rk_ = 1;
	std::string rollback_text() const;

	// The connect screen.
	int field_ = 0;          // 0 the address, 1 the nickname, 2 the connect button
	std::string editing_;    // the IME's composition
	int recent_i_ = -1;
	bool osk_ = false;       // the on-screen keyboard (pads)
	int osk_r_ = 0, osk_c_ = 0;

	// The broker.
	std::unique_ptr<rt::net::UdpSocket> sock_;
	std::unique_ptr<rt::net::LobbyClient> cl_;
	rt::net::Endpoint broker_ep_;
	bool connecting_ = false;
	double connect_at_ = 0;
	uint32_t seen_err_ = 0, seen_rooms_ = 0;
	double last_list_ = -1;

	// The room.
	std::string room_name_;
	bool host_ = false, recreate_ = false;
	double delay_changed_at_ = -1;
	int side_sel_ = 0;
	bool side_then_ready_ = false;

	// O3e: --lobby-auto.
	std::string auto_room_;
	double auto_connect_at_ = 0, auto_create_at_ = 0, auto_ready_at_ = 0;

	// Resume (after a match).
	std::string resume_room_;
	bool resume_host_ = false;
	double resume_until_ = -1;
	bool resuming_ = false;
};

// During the match (rt-boot draws these over the game's picture every VBLANK):
// the cover while the game boots and the autopilot walks to VS select (opaque);
// rollback: the session's rollback window (O5c; 0: lockstep, not shown)
void draw_boot_cover(Canvas& c, const std::string& me, const std::string& peer, bool me_p1, double rtt_ms, int delay,
                     double seconds, int rollback = 0);
// the corner of mockup 5 (ping, delay, rollback, the opponent), outside the 4:3 picture on a wide window;
void draw_fight_corner(Canvas& c, double rtt_ms, int delay, const std::string& peer, int rollback = 0);
// the leave prompt (Esc, a pad's Back/Select): 0 stay, 1 leave;
void draw_leave_prompt(Canvas& c, int sel);
// single play's pause menu (Esc): "Resume", ["Return to Launcher",] "Quit"; `sel` the selected one.
void draw_pause_menu(Canvas& c, int sel, bool launcher);
// The controls table (the launcher's Controls page and the pause menu's reminder): PS2 button,
// keyboard key, gamepad button.
struct ControlRow {
	const char *ps2, *key, *pad;
};
const std::vector<ControlRow>& control_rows();
// a message after the match ended (the opponent left, the link was lost, a desync).
void draw_end_message(Canvas& c, const std::string& msg, uint32_t col);

}  // namespace rt::boot::lobby
