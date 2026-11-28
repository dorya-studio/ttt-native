// SPDX-License-Identifier: GPL-3.0-or-later
//
// The online lobby (O3 phase B; lobby.h, lobby_ui.h, lobby_ini.h, online_play.h): UTF-8 and
// online.ini; the canvas's text against a small synthetic font; the autopilot against a model of
// the main menu; the masks and the view rule; and two lobbies against a broker on the
// loopback interface: create, join, the creator's delay, the side choice, READY and START, and
// the way back to the room after a match (the resume keys).
#include "lobby.h"
#include "lobby_ini.h"
#include "lobby_ui.h"
#include "online_play.h"
#include "direct_select.h"
#include "cover_bot.h"
#include "rt_net/broker.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <functional>
#include <thread>
#include <map>
#include <vector>

#include "rt_test.h"

using namespace rt::boot::lobby;
namespace online = rt::boot::online;

namespace {

std::string tmp_path(const std::string& name) {
	const char* t = std::getenv("TMPDIR");
	if (!t || !*t) t = std::getenv("TEMP");  // (Windows)
	std::string d = t && *t ? t : "/tmp";
	if (!d.empty() && d.back() != '/' && d.back() != '\\') d += '/';
	return d + "rt_lobby_test_" + name;
}

// A broker on 127.0.0.1 in a thread (as test_net.cpp's).
struct LoopBroker {
	rt::net::UdpSocket s;
	std::unique_ptr<rt::net::Broker> b;
	std::atomic<bool> stop{false};
	std::thread t;
	bool start() {
		std::string err;
		if (!s.open(0, &err)) return false;
		b = std::make_unique<rt::net::Broker>(rt::net::BrokerConfig{}, [this](const rt::net::Endpoint& to, const uint8_t* p, size_t n) {
			s.send(to, p, n);
		});
		t = std::thread([this] {
			uint8_t buf[2048];
			while (!stop) {
				s.wait(2);
				for (;;) {
					rt::net::Endpoint f;
					const long n = s.recv(&f, buf, sizeof buf);
					if (n < 0) break;
					b->on_packet(f, buf, size_t(n), rt::net::steady_now());
				}
				b->tick(rt::net::steady_now());
			}
		});
		return true;
	}
	std::string addr() const { return "127.0.0.1:" + std::to_string(s.port()); }
	~LoopBroker() {
		stop = true;
		if (t.joinable()) t.join();
	}
};

// Steps both lobbies (no input) until `done` or `seconds` pass.
bool run_until(Lobby& a, Lobby& b, const std::function<bool()>& done, double seconds = 10) {
	const double end = rt::net::steady_now() + seconds;
	while (rt::net::steady_now() < end) {
		a.step(UiInput{}, rt::net::steady_now());
		b.step(UiInput{}, rt::net::steady_now());
		if (done()) return true;
		std::this_thread::sleep_for(std::chrono::milliseconds(3));
	}
	return false;
}

UiInput key(void (*set)(UiInput&)) {
	UiInput in;
	set(in);
	return in;
}

}  // namespace

RT_TEST(utf8) {
	const std::string s = "철권 ab";
	const auto cps = utf8_decode(s);
	RT_CHECK_EQ(cps.size(), size_t(5));
	RT_CHECK_EQ(cps[0], uint32_t(0xCCA0));
	RT_CHECK_EQ(cps[1], uint32_t(0xAD8C));
	std::string r;
	for (uint32_t c : cps) utf8_append(&r, c);
	RT_CHECK(r == s);
	RT_CHECK(utf8_cut(s, 4) == "철");  // not half of 권
	std::string p = s;
	utf8_pop(&p);
	utf8_pop(&p);
	utf8_pop(&p);
	RT_CHECK(p == "철권");
	utf8_pop(&p);
	RT_CHECK(p == "철");
	RT_CHECK_EQ(utf8_decode(std::string("\xff" "a"))[0], uint32_t(0xfffd));
	RT_CHECK_EQ(utf8_decode(std::string("\xed\x95"))[0], uint32_t(0xfffd));  // cut short
}

RT_TEST(ini_roundtrip) {
	const std::string path = tmp_path("online.ini");
	std::remove(path.c_str());
	OnlineIni a;
	RT_CHECK(!a.load(path));
	a.set_path(path);
	a.set("nick", "철권\n");
	a.set_int("delay", 3);
	a.add_recent("198.51.100.7");
	a.add_recent("203.0.113.9");
	a.add_recent("198.51.100.7");
	RT_CHECK(a.save());
	OnlineIni b;
	RT_CHECK(b.load(path));
	RT_CHECK(b.get("nick") == "철권");
	RT_CHECK_EQ(b.get_int("delay", 0), 3);
	const auto r = b.recent();
	RT_CHECK_EQ(r.size(), size_t(2));
	RT_CHECK(r[0] == "198.51.100.7");
	for (int i = 0; i < 8; ++i) b.add_recent("10.0.0." + std::to_string(i));
	RT_CHECK_EQ(b.recent().size(), size_t(5));
	std::remove(path.c_str());
}

RT_TEST(canvas_text) {
	const std::string path = tmp_path("uifont.txt");
	{
		std::ofstream f(path);
		f << "# test\natlas 256 256 em 40 spread 4 ascent 46 descent 12 weight Medium\n";
		f << "g 32 0 0 0 0 0 0 0 10\n";
		f << "g 65 0 0 0 30 40 -2 -34 26\n";     // A
		f << "g 54620 1 30 0 40 44 -3 -38 40\n"; // 한
	}
	UiFont font;
	std::string err;
	RT_CHECK(font.load(path, &err));
	Canvas c(&font, 1920, 1080);
	const TextStyle st = TextStyle::plain(40, kWhite);
	RT_CHECK(std::abs(c.measure("A 한", st) - 76.0f) < 0.01f);
	const float w = c.text(100, 100, "A 한", st);
	RT_CHECK(std::abs(w - 76.0f) < 0.01f);
	const auto& v = c.list();
	RT_CHECK_EQ(v.size(), size_t(12));  // two glyphs (the space draws nothing), six vertices each
	RT_CHECK_EQ(v[0].mode, 1u);
	RT_CHECK_EQ(v[6].mode, 1u | (1u << 8));  // 한 in the second plane
	// Anchor A: the baseline at y + ascent (46 texels at em 40 = 46 pixels); the glyph's top 34 above it.
	RT_CHECK(std::abs(v[0].y - (100 + 46 - 34)) < 0.01f);
	RT_CHECK(std::abs(v[0].x - 98) < 0.01f);
	// A character outside the atlas: a box (mode 0).
	Canvas d(&font, 1920, 1080);
	d.text(0, 0, "Z", st);
	RT_CHECK_EQ(d.list().size(), size_t(6));
	RT_CHECK_EQ(d.list()[0].mode, 0u);
	// Middle anchor at half the drawable: the virtual screen is scaled and centred.
	Canvas e(&font, 960, 1080);
	e.text(960, 0, "A", st, H::M, V::A);
	RT_CHECK(std::abs(e.scale() - 0.5f) < 1e-6f);
	RT_CHECK(std::abs(e.list()[0].x - (960 - 13 - 2) * 0.5f) < 0.01f);  // x offset 0, y offset 270
	RT_CHECK(std::abs(e.list()[0].y - (270 + (46 - 34) * 0.5f)) < 0.01f);
	std::remove(path.c_str());
}

// A model of the boot and the main menu, with the session's input delay (a press reaches the game
// `delay` VBLANKs after it is made): the title until Start, a transition, the menu's list with the
// cursor starting on a "new" item (an unlock) and a scroll animation after each move, VS on Cross;
// a Start or Cross landing on the menu's first frames would confirm another mode (the bug this
// model caught: GALLERY).
RT_TEST(autopilot_reaches_vs_select) {
	for (int delay : {1, 2, 4, 8}) {
		online::Autopilot ap(delay);
		online::GuestView g;
		g.scene = 0;
		int cursor = 10, scroll = 0, moves = 0, wrong = 0;
		uint64_t vb = 0, trans_end = 0;
		std::vector<uint16_t> sent;
		uint16_t prev = 0;
		for (; vb < 4000 && !ap.done(); ++vb) {
			if (vb == 174) g.scene = 2;  // the title
			if (g.scene == 1 && vb >= trans_end) {
				g.scene = 3;
				g.sub = 0;
			}
			g.cursor = uint8_t(cursor);
			g.scroll = uint16_t(scroll);
			sent.push_back(ap.step(vb, g));
			const uint16_t b = vb >= uint64_t(delay) ? sent[size_t(vb) - size_t(delay)] : 0;  // what the game sees now
			const uint16_t pressed = uint16_t(b & ~prev);
			prev = b;
			if (scroll > 0) --scroll;
			if (g.scene == 2 && (pressed & online::kStart)) {
				g.scene = 1;  // the transition
				trans_end = vb + 6;
			} else if (g.scene == 3 && g.sub == 0) {
				g.sub = 1;
			} else if (g.scene == 3 && g.sub == 1 && scroll == 0) {
				if (pressed & online::kUp) cursor = (cursor + 11) % 12, scroll = 7, ++moves;
				if (pressed & online::kDown) cursor = (cursor + 1) % 12, scroll = 7, ++moves;
				if (pressed & (online::kCross | online::kStart)) {
					if (cursor == 1) {
						g.scene = 4;
						g.mode = 1;
					} else {
						++wrong;
					}
				}
			}
		}
		RT_CHECK(ap.done());
		RT_CHECK(!ap.gave_up());
		RT_CHECK_EQ(wrong, 0);
		RT_CHECK_EQ(moves, 9);
		RT_CHECK(vb < 1200);
	}
}

RT_TEST(autopilot_gives_up) {
	online::Autopilot ap;
	online::GuestView g;
	g.scene = 9;  // options: nothing it knows
	for (uint64_t vb = 0; vb <= online::Autopilot::kGiveUp; ++vb) ap.step(vb, g);
	RT_CHECK(ap.done());
	RT_CHECK(ap.gave_up());
}

RT_TEST(masks_and_view) {
	online::GuestView g;
	g.scene = 5;
	RT_CHECK_EQ(online::mask(uint16_t(online::kSelect | online::kStart | online::kCross), g), uint16_t(online::kStart | online::kCross));
	g.scene = 4;
	RT_CHECK_EQ(online::mask(uint16_t(online::kSelect | online::kStart | online::kCross), g), online::kCross);
	// The view rule: the creator (port 0, the left in the game) turns only when he wants the right; the other
	// (port 1) only when he wants the left; both may want the same side.
	RT_CHECK(!online::view_turned(true, 0));
	RT_CHECK(online::view_turned(false, 0));
	RT_CHECK(online::view_turned(true, 1));
	RT_CHECK(!online::view_turned(false, 1));
}

RT_TEST(test_bot_picks_and_leaves) {
	online::TestBot bot;
	bot.leave_after = 2;
	bot.leaver = 1;
	online::GuestView g;
	bool leave = false;
	int rights = 0, crosses = 0;
	uint16_t prev = 0;
	auto run = [&](uint16_t scene, uint64_t from, uint64_t n, int port) {
		g.scene = scene;
		for (uint64_t vb = from; vb < from + n; ++vb) {
			const uint16_t b = bot.step(vb, g, port, &leave);
			const uint16_t p = uint16_t(b & ~prev);
			prev = b;
			if (p & online::kRight) ++rights;
			if (p & online::kCross) ++crosses;
		}
	};
	run(5, 0, 600, 1);  // the first select: 1 + 1 rights, Cross, 1 right, Cross, then confirms
	RT_CHECK_EQ(rights, 3);
	RT_CHECK(crosses >= 4);  // two picks, then the handicap and the round count
	run(4, 600, 100, 1);
	run(5, 700, 600, 1);  // the second: 2 + 1 rights
	RT_CHECK_EQ(rights, 3 + 4);
	RT_CHECK(!leave);
	run(4, 1300, 100, 1);
	run(5, 1400, 600, 1);  // after two matches: leave
	RT_CHECK(leave);
	RT_CHECK_EQ(bot.selects(), 3);
}

// O3e: the CPU flag's writes (only in the VS match flow's substates 1-4) and the level's form.
RT_TEST(cpu_control) {
	RT_CHECK_EQ(online::CpuControl::parse_level("1"), 0x100);
	RT_CHECK_EQ(online::CpuControl::parse_level("4:7"), 0x407);
	RT_CHECK_EQ(online::CpuControl::parse_level("5"), -1);
	RT_CHECK_EQ(online::CpuControl::parse_level("1:8"), -1);
	RT_CHECK_EQ(online::CpuControl::parse_level("x"), -1);
	std::vector<std::array<uint32_t, 3>> w;
	auto wr = [&](uint32_t a, uint32_t n, uint32_t v) { w.push_back({a, n, v}); };
	online::GuestView g;
	g.mode = 1;
	g.scene = 5;
	online::CpuControl::apply(g, 1, -1, wr);  // character select: nothing
	RT_CHECK(w.empty());
	g.scene = 4;
	g.sub = 8;
	online::CpuControl::apply(g, 1, -1, wr);  // the fight: nothing
	RT_CHECK(w.empty());
	g.sub = 3;
	online::CpuControl::apply(g, 2, 0x203, wr);
	RT_CHECK_EQ(w.size(), 3);
	RT_CHECK(w[0] == (std::array<uint32_t, 3>{0x005f24aau, 2u, 1u}));
	RT_CHECK(w[1] == (std::array<uint32_t, 3>{0x004442a5u, 1u, 2u}));
	RT_CHECK(w[2] == (std::array<uint32_t, 3>{0x004442bcu, 4u, 3u}));
	w.clear();
	g.mode = 9;  // another mode: nothing
	online::CpuControl::apply(g, 1, -1, wr);
	RT_CHECK(w.empty());
}

// The online VS rules: only in VS character select; a side at the handicap step goes to the done
// state with its bit and the stage step's bit; the stage stays RANDOM, the health 100 %.
RT_TEST(vs_rules) {
	std::map<uint32_t, uint32_t> mem;
	auto rd = [&](uint32_t a) { return mem[a]; };
	std::vector<std::array<uint32_t, 3>> w;
	auto wr = [&](uint32_t a, uint32_t n, uint32_t v) {
		w.push_back({a, n, v});
		mem[a] = v;
	};
	online::GuestView g;
	g.mode = 1;
	g.scene = 4;
	g.sub = 1;
	online::VsRules::apply(g, rd, wr);  // the match flow: nothing
	RT_CHECK(w.empty());
	g.scene = 5;
	g.mode = 2;
	online::VsRules::apply(g, rd, wr);  // another mode: nothing
	RT_CHECK(w.empty());
	g.mode = 1;
	mem[online::kSelectState] = 1;                          // P1 still picking
	mem[online::kSelectState + online::kSelectStride] = 3;  // P2 at the handicap
	online::VsRules::apply(g, rd, wr);
	RT_CHECK_EQ(mem[online::kSelectState], 1u);
	RT_CHECK_EQ(mem[online::kSelectState + online::kSelectStride], 6u);
	RT_CHECK_EQ(mem[online::VsRules::kSelectDone], 2u | 4u);
	RT_CHECK_EQ(mem[online::VsRules::kStageIndex], 0x14u);
	RT_CHECK_EQ(mem[online::VsRules::kStageShown], 0u);
	RT_CHECK_EQ(mem[online::VsRules::kHandicap], 100u);
	RT_CHECK_EQ(mem[online::VsRules::kHandicap + 6], 100u);
	RT_CHECK_EQ(mem[online::VsRules::kHandicapBox + 6], 0x180u);
	mem[online::kSelectState] = 3;  // then P1
	online::VsRules::apply(g, rd, wr);
	RT_CHECK_EQ(mem[online::kSelectState], 6u);
	RT_CHECK_EQ(mem[online::VsRules::kSelectDone], 7u);
}

// O5h, the direct way to VS select against a model of the boot's end and the main menu: the pending scene
// becomes the main menu in the boot's substates 2-5; the menu's confirm (pads 0 and 1) in its substate 1;
// done at VS select. A missing pad or another way through the scenes fails (the autopilot goes on there).
RT_TEST(direct_select) {
	using DS = online::DirectSelect;
	std::map<uint32_t, uint8_t> mem;  // bytes, little endian
	auto rd = [&](uint32_t a, uint32_t n) {
		uint32_t v = 0;
		for (uint32_t i = 0; i < n; ++i) v |= uint32_t(mem[a + i]) << (8 * i);
		return v;
	};
	auto wr = [&](uint32_t a, uint32_t n, uint32_t v) {
		for (uint32_t i = 0; i < n; ++i) mem[a + i] = uint8_t(v >> (8 * i));
	};
	auto scene = [&](uint16_t sc, uint16_t sub) { wr(DS::kScene, 4, uint32_t(sc) | (uint32_t(sub) << 16)); };
	auto pads = [&](int n) {  // ports 0 .. n-1 connected (slot = port, state 0x30)
		for (uint32_t p = 0; p < 2; ++p) {
			wr(DS::kPortSlot + 2 * p, 2, int(p) < n ? p : 0xffffu);
			wr(DS::kSlotState + p * 0x24u, 2, int(p) < n ? 0x30u : 0u);
		}
	};
	{
		mem.clear();
		pads(2);
		DS d;
		scene(0, 1);
		d.apply(1, rd, wr);
		RT_CHECK(d.step() == DS::Step::Boot);
		wr(DS::kPending, 1, 2);
		scene(0, 3);
		d.apply(2, rd, wr);
		RT_CHECK(d.step() == DS::Step::Menu);
		RT_CHECK_EQ(rd(DS::kPending, 1), 3u);
		scene(3, 0);
		d.apply(3, rd, wr);
		RT_CHECK(d.step() == DS::Step::Menu);
		scene(3, 1);
		d.apply(4, rd, wr);
		RT_CHECK(d.step() == DS::Step::Wait);
		RT_CHECK_EQ(rd(DS::kScene + 2, 2), 3u);
		RT_CHECK_EQ(rd(DS::kMenuMask, 2), 1u);
		RT_CHECK_EQ(rd(DS::kMenuMode, 2), 1u);
		RT_CHECK_EQ(rd(DS::kMenuFade, 2), 0x80u);
		RT_CHECK_EQ(rd(DS::kConfirmFlag, 2), 1u);
		RT_CHECK_EQ(rd(DS::kPadSide, 2), 0u);        // port 0: side 0, joined
		RT_CHECK_EQ(rd(DS::kPadSide + 4, 2), 1u);
		RT_CHECK_EQ(rd(DS::kPadSide + 8, 2), 0xffffu);  // port 1: no side yet (the menu's substate 4)
		RT_CHECK_EQ(rd(DS::kPadSide + 10, 2), 1u);
		RT_CHECK_EQ(rd(DS::kSideList, 2), 0u);       // side 0: port 0, one pad
		RT_CHECK_EQ(rd(DS::kSideList + 4, 2), 0u);
		RT_CHECK_EQ(rd(DS::kSideList + 6, 2), 0xffffu);  // side 1: none
		RT_CHECK_EQ(rd(DS::kSideWord, 2), 1u);
		wr(DS::kMenuMask, 2, 0);  // a menu frame over the hook: the confirm again
		scene(3, 4);
		d.apply(5, rd, wr);
		RT_CHECK_EQ(rd(DS::kMenuMask, 2), 1u);
		scene(4, 0);
		wr(DS::kMode, 1, 1);
		d.apply(6, rd, wr);
		RT_CHECK(d.step() == DS::Step::Wait);
		scene(5, 0);
		d.apply(7, rd, wr);
		RT_CHECK(d.done());
		RT_CHECK_EQ(d.select_vb(), 7u);
	}
	{
		mem.clear();
		pads(1);  // one pad: VS cannot start
		DS d;
		wr(DS::kPending, 1, 2);
		scene(0, 2);
		d.apply(1, rd, wr);
		scene(3, 1);
		d.apply(2, rd, wr);
		RT_CHECK(d.step() == DS::Step::Failed);
		RT_CHECK_EQ(rd(DS::kMenuMask, 2), 0u);
	}
	{
		mem.clear();
		pads(2);
		DS d;
		scene(2, 0);  // the title came first: failed, nothing written
		d.apply(1, rd, wr);
		RT_CHECK(d.step() == DS::Step::Failed);
		RT_CHECK_EQ(rd(DS::kPending, 1), 0u);
	}
}

// The picker: two characters (again when a pick does not take), then the handicap's confirms;
// nothing outside character select.
RT_TEST(cpu_picker) {
	online::CpuPicker pk(12345);
	online::GuestView g;
	g.mode = 1;
	g.scene = 4;
	g.sub = 8;
	for (uint64_t vb = 0; vb < 300; ++vb) RT_CHECK_EQ(pk.step(vb, g, 0), 0);
	g.scene = 5;
	g.sel_state[0] = 1;
	int crosses = 0;
	uint16_t prev = 0;
	for (uint64_t vb = 300; vb < 3000; ++vb) {
		const uint16_t b = pk.step(vb, g, 0);
		const uint16_t p = uint16_t(b & ~prev);
		prev = b;
		RT_CHECK((b & ~(online::kRight | online::kDown | online::kCross)) == 0);
		if (p & online::kCross) {
			++crosses;
			// The first Cross takes, the second does not (the same character), the third does.
			if (crosses == 1 || crosses == 3) ++g.sel_picks[0];
			if (g.sel_picks[0] == 2) g.sel_state[0] = 3;
			else if (crosses == 4) g.sel_state[0] = 6;
		}
		if (g.sel_state[0] == 3 && crosses == 4) g.sel_state[0] = 6;
	}
	RT_CHECK_EQ(g.sel_picks[0], 2);
	RT_CHECK_EQ(crosses, 4);  // two picks, one retry, the handicap
	RT_CHECK_EQ(pk.selects(), 1);
}

// Two lobbies against a broker: the first makes a room (and changes its delay while alone), the
// second joins it from the list; the first picks the right side, the second the left; both ready
// gives START with the creator as P1. Then the resume keys bring both back into one room.
RT_TEST(two_lobbies_match_and_resume) {
	LoopBroker br;
	RT_CHECK(br.start());
	const std::string pa = tmp_path("a.ini"), pb = tmp_path("b.ini");
	std::remove(pa.c_str());
	std::remove(pb.c_str());
	OnlineIni ia, ib;
	ia.set_path(pa);
	ib.set_path(pb);
	ia.set("delay_mode", "fixed");  // O5a: a fixed delay (the default is auto)
	ia.set_int("delay", 2);
	LobbyEnv env;
	env.profile_id = 0x1234;
	env.version = "test";
	std::unique_ptr<Lobby> a = std::make_unique<Lobby>(&ia, env), b = std::make_unique<Lobby>(&ib, env);
	RT_CHECK(!a->delay_auto());
	RT_CHECK(b->delay_auto());
	const double t0 = rt::net::steady_now();
	a->connect_now(br.addr(), "철권", t0);
	b->connect_now(br.addr(), "guest", t0);
	RT_CHECK(run_until(*a, *b, [&] { return a->screen() == Lobby::Screen::Rooms && b->screen() == Lobby::Screen::Rooms; }));
	RT_CHECK(ia.recent().size() == 1);
	a->step(key([](UiInput& i) { i.create = true; }), rt::net::steady_now());
	RT_CHECK(run_until(*a, *b, [&] { return a->screen() == Lobby::Screen::Room; }));
	// The creator alone: the delay item (third) up twice: the room is made again with delay 4.
	a->step(key([](UiInput& i) { i.right = true; }), rt::net::steady_now());
	a->step(key([](UiInput& i) { i.right = true; }), rt::net::steady_now());
	a->step(key([](UiInput& i) { i.up = true; }), rt::net::steady_now());
	a->step(key([](UiInput& i) { i.up = true; }), rt::net::steady_now());
	RT_CHECK(run_until(*a, *b, [&] { return a->client()->room().delay == 4; }));
	// The match length: best of 5 (first to 3) by default; the fourth item, up once: best of 3, the room
	// made again with it.
	RT_CHECK_EQ(a->client()->room().rounds, 3);
	RT_CHECK_EQ(a->session_rounds(), 3);
	a->step(key([](UiInput& i) { i.right = true; }), rt::net::steady_now());
	a->step(key([](UiInput& i) { i.up = true; }), rt::net::steady_now());
	RT_CHECK(run_until(*a, *b, [&] { return a->client()->room().rounds == 2; }));
	RT_CHECK(ia.get("rounds") == "2");
	RT_CHECK_EQ(a->client()->room().delay, 4);
	// The other finds it in the list (refreshed every 2 s) and joins.
	RT_CHECK(run_until(*a, *b, [&] {
		for (const auto& r : b->client()->rooms())
			if (r.name == "철권's room" && r.delay == 4 && r.rounds == 2) return true;
		return false;
	}));
	b->step(key([](UiInput& i) { i.ok = true; }), rt::net::steady_now());
	RT_CHECK(run_until(*a, *b, [&] { return b->screen() == Lobby::Screen::Room && a->client()->room().members.size() == 2; }));
	RT_CHECK(a->is_host());
	RT_CHECK(!b->is_host());
	RT_CHECK_EQ(b->session_delay(), 4);
	RT_CHECK_EQ(b->session_rounds(), 2);
	// The joiner cannot change it (the fourth item, up): it stays the host's.
	for (int i = 0; i < 3; ++i) b->step(key([](UiInput& in) { in.right = true; }), rt::net::steady_now());
	b->step(key([](UiInput& i) { i.up = true; }), rt::net::steady_now());
	for (int i = 0; i < 3; ++i) b->step(key([](UiInput& in) { in.left = true; }), rt::net::steady_now());
	RT_CHECK_EQ(b->session_rounds(), 2);
	RT_CHECK(ib.get("rounds") == "3");  // its own setting: the default
	// The creator: back to Ready (left three times), Ready -> the side screen, right, confirm.
	a->step(key([](UiInput& i) { i.left = true; }), rt::net::steady_now());
	a->step(key([](UiInput& i) { i.left = true; }), rt::net::steady_now());
	a->step(key([](UiInput& i) { i.left = true; }), rt::net::steady_now());
	a->step(key([](UiInput& i) { i.ok = true; }), rt::net::steady_now());
	RT_CHECK(a->screen() == Lobby::Screen::Side);
	a->step(key([](UiInput& i) { i.right = true; }), rt::net::steady_now());
	a->step(key([](UiInput& i) { i.ok = true; }), rt::net::steady_now());
	RT_CHECK(a->screen() == Lobby::Screen::Room);
	// The other: Ready, the left (as it is), confirm.
	b->step(key([](UiInput& i) { i.ok = true; }), rt::net::steady_now());
	b->step(key([](UiInput& i) { i.ok = true; }), rt::net::steady_now());
	auto started = [](Lobby& l) { return l.client() && l.client()->phase() == rt::net::Phase::Started; };
	RT_CHECK(run_until(*a, *b, [&] { return started(*a) && started(*b); }, 15));
	RT_CHECK_EQ(int(a->client()->start().your_slot), 0);
	RT_CHECK_EQ(int(b->client()->start().your_slot), 1);
	RT_CHECK(a->client()->start().peer_nick == "guest");
	RT_CHECK_EQ(a->client()->start().rounds, 2);
	RT_CHECK_EQ(b->client()->start().rounds, 2);
	RT_CHECK_EQ(a->session_rounds(), 2);
	RT_CHECK_EQ(b->session_rounds(), 2);
	RT_CHECK(!a->wants_left());
	RT_CHECK(b->wants_left());
	RT_CHECK(ia.get("side") == "right");
	// Both turned: the creator wants the right, the other the left.
	RT_CHECK(online::view_turned(a->wants_left(), 0));
	RT_CHECK(online::view_turned(b->wants_left(), 1));
	// The match ends; rt-boot writes the resume keys and both start again.
	const std::string room = a->room_name();
	ia.set("resume_room", room);
	ia.set_int("resume_host", 1);
	ia.set("resume_broker", br.addr());
	ib.set("resume_room", room);
	ib.set_int("resume_host", 0);
	ib.set("resume_broker", br.addr());
	a->client()->bye();
	b->client()->bye();
	a.reset();
	b.reset();
	a = std::make_unique<Lobby>(&ia, env);
	b = std::make_unique<Lobby>(&ib, env);
	RT_CHECK(b->resume(rt::net::steady_now()));  // the other starts first: it waits for the room
	std::this_thread::sleep_for(std::chrono::milliseconds(300));
	RT_CHECK(a->resume(rt::net::steady_now()));
	RT_CHECK(ia.get("resume_room").empty());
	RT_CHECK(run_until(*a, *b, [&] {
		return a->screen() == Lobby::Screen::Room && b->screen() == Lobby::Screen::Room && a->client()->room().members.size() == 2;
	}, 15));
	RT_CHECK(a->room_name() == room);
	RT_CHECK(a->is_host());
	RT_CHECK(b->wants_left());  // the side choice kept in online.ini
	std::remove(pa.c_str());
	std::remove(pb.c_str());
}

// O5a: the auto delay from the round trip, and a room whose creator has it: 1 on the loopback
// (both sides' measured round trips under a millisecond), 2 with the +1 adjustment; the room
// itself carries 2 (+1) for the list and the older peers.
// O5d: the settings screen's rollback item (online.ini rollback=off|auto|1-7; auto by default).
RT_TEST(rollback_setting) {
	RT_CHECK_EQ(rt::boot::lobby::rollback_setting("off"), 0);
	RT_CHECK_EQ(rt::boot::lobby::rollback_setting("0"), 0);
	RT_CHECK_EQ(rt::boot::lobby::rollback_setting("auto"), 1);
	RT_CHECK_EQ(rt::boot::lobby::rollback_setting(""), 1);
	RT_CHECK_EQ(rt::boot::lobby::rollback_setting("x"), 1);
	RT_CHECK_EQ(rt::boot::lobby::rollback_setting("2"), 3);
	RT_CHECK_EQ(rt::boot::lobby::rollback_setting("9"), 8);
	const std::string path = tmp_path("rb.ini");
	std::remove(path.c_str());
	OnlineIni ini;
	ini.set_path(path);
	LobbyEnv env;
	Lobby lob(&ini, env);
	RT_CHECK_EQ(lob.rollback(), -1);  // auto
	const double t = rt::net::steady_now();
	// The launcher starts on Original Game (the second item); Settings is the third.
	lob.step(key([](UiInput& i) { i.down = true; }), t);
	lob.step(key([](UiInput& i) { i.ok = true; }), t);
	RT_CHECK(lob.screen() == Lobby::Screen::Settings);
	lob.step(key([](UiInput& i) { i.down = true; }), t);  // the rollback item
	lob.step(key([](UiInput& i) { i.right = true; }), t);
	lob.step(key([](UiInput& i) { i.right = true; }), t);
	RT_CHECK_EQ(lob.rollback(), 2);
	OnlineIni back;
	RT_CHECK(back.load(path));
	RT_CHECK(back.get("rollback") == "2");
	for (int i = 0; i < 4; ++i) lob.step(key([](UiInput& in) { in.left = true; }), t);
	RT_CHECK_EQ(lob.rollback(), 0);
	RT_CHECK(back.load(path));
	RT_CHECK(back.get("rollback") == "off");
	lob.step(key([](UiInput& i) { i.ok = true; }), t);  // ok steps on: auto
	RT_CHECK_EQ(lob.rollback(), -1);
	std::remove(path.c_str());
}

// The launcher: Original Game is selected at first; F1 and the Controls item open the controls page.
RT_TEST(launcher_items) {
	const std::string path = tmp_path("launch.ini");
	std::remove(path.c_str());
	OnlineIni ini;
	ini.set_path(path);
	LobbyEnv env;
	const double t = rt::net::steady_now();
	{
		Lobby lob(&ini, env);
		RT_CHECK(lob.step(key([](UiInput& i) { i.ok = true; }), t) == Lobby::Result::Original);
	}
	Lobby lob(&ini, env);
	lob.step(key([](UiInput& i) { i.help = true; }), t);
	RT_CHECK(lob.screen() == Lobby::Screen::Controls);
	lob.step(key([](UiInput& i) { i.back = true; }), t);
	RT_CHECK(lob.screen() == Lobby::Screen::Launcher);
	// Back on the Controls item (the fourth); one down is Quit.
	RT_CHECK(lob.step(key([](UiInput& i) { i.ok = true; }), t) == Lobby::Result::None);
	RT_CHECK(lob.screen() == Lobby::Screen::Controls);
	lob.step(key([](UiInput& i) { i.ok = true; }), t);
	lob.step(key([](UiInput& i) { i.down = true; }), t);
	RT_CHECK(lob.step(key([](UiInput& i) { i.ok = true; }), t) == Lobby::Result::Quit);
	std::remove(path.c_str());
}

// O5d: the coverage bot's walk over a select grid (a synthetic 2 x 3 grid with an empty cell and a
// random cell; cover_bot.h's layout): every character cell is reached by its pad's presses, then confirmed.
RT_TEST(cover_bot_walk) {
	std::map<uint32_t, uint32_t> mem;  // word address -> value
	auto rd = [&](uint32_t a) { return mem[a & ~3u]; };
	auto put8 = [&](uint32_t a, uint32_t v) {
		uint32_t& w = mem[a & ~3u];
		w = (w & ~(0xffu << (8 * (a & 3u)))) | ((v & 0xffu) << (8 * (a & 3u)));
	};
	auto put16 = [&](uint32_t a, uint32_t v) {
		put8(a, v);
		put8(a + 1, v >> 8);
	};
	// Cells 0 1 2 / 3 4 5: 1 empty (0x36), 5 random (0x37); the rest characters 10, 12, 13, 14; cells 6-35 unused.
	const uint16_t ids[6] = {10, 0x36, 12, 13, 14, 0x37};
	for (int c = 0; c < 36; ++c) {
		const uint32_t base = rt::boot::cover::kGrid + uint32_t(c) * rt::boot::cover::kGridStride;
		const int r = c / 3, k = c % 3;
		const bool in = c < 6;
		put8(base + 1, in ? uint32_t(r == 0 ? 36 : c - 3) : 36);       // up
		put8(base + 2, in ? uint32_t(r == 1 ? 36 : c + 3) : 36);       // down
		put8(base + 3, in ? uint32_t(r * 3 + (k + 2) % 3) : 36);       // left (wraps)
		put8(base + 4, in ? uint32_t(r * 3 + (k + 1) % 3) : 36);       // right (wraps)
		put16(base + 6, in ? ids[c] : 0x36);
	}
	rt::boot::cover::CoverBot bot;
	RT_CHECK(bot.parse("matches=1,level=1:0,health=50"));
	online::GuestView g;
	g.scene = 5;
	g.mode = 1;
	g.sel_state[0] = g.sel_state[1] = 1;
	int cur[2] = {0, 0};
	std::vector<std::vector<int>> confirmed(2);
	uint16_t last[2] = {0, 0};
	for (uint64_t vb = 1; vb < 4000; ++vb) {
		for (int s = 0; s < 2; ++s) mem[rt::boot::cover::kCursor + uint32_t(s) * online::kSelectStride] = uint32_t(cur[s]);
		bot.track(vb, g);
		uint16_t out[2];
		bot.pads(vb, g, rd, out);
		for (int s = 0; s < 2; ++s) {
			const uint16_t edge = uint16_t(out[s] & ~last[s]);
			last[s] = out[s];
			const int r = cur[s] / 3, k = cur[s] % 3;
			int to = cur[s];
			if (edge & online::kUp) to = r == 0 ? cur[s] : cur[s] - 3;
			if (edge & online::kDown) to = r == 1 ? cur[s] : cur[s] + 3;
			if (edge & 0x0080) to = r * 3 + (k + 2) % 3;
			if (edge & online::kRight) to = r * 3 + (k + 1) % 3;
			if (to != cur[s] && ids[to] == 0x36) {  // over the empty cell, in the same direction
				const int r2 = to / 3, k2 = to % 3;
				to = (edge & 0x0080) ? r2 * 3 + (k2 + 2) % 3 : (edge & online::kRight) ? r2 * 3 + (k2 + 1) % 3 : cur[s];
			}
			if (ids[to] != 0x37) cur[s] = to;
			if ((edge & (online::kSquare | online::kCross | online::kTriangle | online::kCircle | 0x0400)) &&
			    g.sel_picks[s] < 2) {
				confirmed[s].push_back(ids[cur[s]]);
				++g.sel_picks[s];
			}
		}
	}
	RT_CHECK_EQ(bot.cells().size(), size_t(4));
	// The plan: picks 0..3 over the cells in order: side 0 takes 10 and 12, side 1 13 and 14.
	RT_CHECK(confirmed[0] == (std::vector<int>{10, 12}));
	RT_CHECK(confirmed[1] == (std::vector<int>{13, 14}));
	// Its writes: the VS rules with the stage row of match 1 (row 0) and the health.
	std::vector<std::array<uint32_t, 3>> w;
	bot.apply(g, rd, [&](uint32_t a, uint32_t n, uint32_t v) { w.push_back({a, n, v}); });
	bool stage = false, health = false;
	for (const auto& x : w) {
		if (x[0] == online::VsRules::kStageIndex && x[2] == 0) stage = true;
		if (x[0] == online::VsRules::kHandicap && x[2] == 50) health = true;
	}
	RT_CHECK(stage);
	RT_CHECK(health);
}

RT_TEST(auto_delay) {
	RT_CHECK_EQ(auto_delay(-1, 0), 2);
	RT_CHECK_EQ(auto_delay(-1, -1), 1);
	RT_CHECK_EQ(auto_delay(0, 0), 1);
	RT_CHECK_EQ(auto_delay(5, 0), 1);    // a LAN
	RT_CHECK_EQ(auto_delay(17, 0), 1);
	RT_CHECK_EQ(auto_delay(18, 0), 2);
	RT_CHECK_EQ(auto_delay(30, 0), 2);
	RT_CHECK_EQ(auto_delay(60, 0), 3);
	RT_CHECK_EQ(auto_delay(100, 0), 4);
	RT_CHECK_EQ(auto_delay(160, 0), 6);
	RT_CHECK_EQ(auto_delay(5, -1), 1);   // never below 1
	RT_CHECK_EQ(auto_delay(5, 1), 2);
	RT_CHECK_EQ(auto_delay(1000, 1), 8);  // never above 8
	for (int adj : {0, 1}) {
		LoopBroker br;
		RT_CHECK(br.start());
		const std::string pa = tmp_path("auto-a.ini"), pb = tmp_path("auto-b.ini");
		std::remove(pa.c_str());
		std::remove(pb.c_str());
		OnlineIni ia, ib;
		ia.set_path(pa);
		ib.set_path(pb);
		ia.set_int("delay_adjust", adj);
		LobbyEnv env;
		env.profile_id = 0x1234;
		env.version = "test";
		Lobby a(&ia, env), b(&ib, env);
		RT_CHECK(a.delay_auto());
		const double t0 = rt::net::steady_now();
		a.connect_now(br.addr(), "host", t0);
		b.connect_now(br.addr(), "join", t0);
		RT_CHECK(run_until(a, b, [&] { return a.screen() == Lobby::Screen::Rooms && b.screen() == Lobby::Screen::Rooms; }));
		a.step(key([](UiInput& i) { i.create = true; }), rt::net::steady_now());
		RT_CHECK(run_until(a, b, [&] { return a.screen() == Lobby::Screen::Room; }));
		RT_CHECK_EQ(int(a.client()->room().delay), 2 + adj);
		RT_CHECK(run_until(a, b, [&] {
			for (const auto& r : b.client()->rooms())
				if (r.name == "host's room") return true;
			return false;
		}));
		b.step(key([](UiInput& i) { i.ok = true; }), rt::net::steady_now());
		// Both in the room and the link measured: the creator's session delay follows the round trip.
		RT_CHECK(run_until(a, b, [&] { return a.client()->room().members.size() == 2 && a.link_rtt_ms() >= 0; }, 15));
		RT_CHECK(a.link_rtt_ms() < 17);
		RT_CHECK_EQ(a.session_delay(), 1 + adj);
		RT_CHECK_EQ(b.session_delay(), 2 + adj);  // the joiner: the room's value (HELLO_ACK brings the host's)
		std::remove(pa.c_str());
		std::remove(pb.c_str());
	}
}

RT_TEST_MAIN()
