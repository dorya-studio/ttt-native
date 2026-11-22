// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_time tests: video timing tables, VBLANK cadence over many frames, field alternation,
// HBLANK, the four EE timers (compare, overflow, zero return, gates, HBLANK clock), the budget
// deadline and the event queue. Synthetic inputs only.
//
//   rt_time_tests            run every test
//   rt_time_tests <name>     run one (ctest registers each name, runtime/time/CMakeLists.txt)
#include "rt_time/time.h"

#include <chrono>
#include <clocale>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

using namespace rt::time;

namespace {

int g_fail = 0;

#define CHECK(c)                                                                     \
	do {                                                                             \
		if (!(c)) {                                                                  \
			std::printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);               \
			++g_fail;                                                                \
		}                                                                            \
	} while (0)
#define CHECK_EQ(a, b)                                                               \
	do {                                                                             \
		const auto va_ = (a);                                                        \
		const auto vb_ = (b);                                                        \
		if (!(va_ == vb_)) {                                                         \
			std::printf("  FAIL %s:%d: %s == %s (%llu vs %llu)\n", __FILE__, __LINE__, #a, #b, \
			            (unsigned long long)va_, (unsigned long long)vb_);           \
			++g_fail;                                                                \
		}                                                                            \
	} while (0)

std::vector<Event> drain(TimeModel& tm) {
	std::vector<Event> v;
	Event e;
	while (tm.poll(e))
		v.push_back(e);
	return v;
}

std::vector<Event> only(const std::vector<Event>& v, EventKind k) {
	std::vector<Event> r;
	for (const Event& e : v)
		if (e.kind == k)
			r.push_back(e);
	return r;
}

const VideoMode kModes[] = {
	{VideoStandard::Ntsc, true},
	{VideoStandard::Ntsc, false},
	{VideoStandard::Pal, true},
	{VideoStandard::Pal, false},
};

// --- video -------------------------------------------------------------------------------

void test_timing_table() {
	struct Row {
		VideoMode m;
		double hz;
		uint32_t lines;
		double blank_lines, gs_lines;
	};
	// Rates, scanlines and VBLANK lengths from ARMSX2 pcsx2/Counters.cpp:218-223,
	// 286-322 and Counters.h:85-98.
	const Row rows[] = {
		{{VideoStandard::Ntsc, true}, 59.94, 525, 22.5, 3.5},
		{{VideoStandard::Ntsc, false}, 59.83, 526, 23.0, 4.0},  // 59.94f - 0.11f [V Counters.cpp:321]
		{{VideoStandard::Pal, true}, 50.00, 625, 24.5, 3.0},
		{{VideoStandard::Pal, false}, 49.76, 628, 26.0, 4.5},
	};
	for (const Row& r : rows) {
		const VideoTiming t = compute_timing(r.m);
		CHECK_EQ(t.scanlines_per_frame, r.lines);
		CHECK(std::fabs(t.field_cycles() - double(kEeClockHz) / r.hz) < 1e-3);
		CHECK(std::fabs(t.scanline_cycles() - 2.0 * double(kEeClockHz) / r.hz / r.lines) < 1e-3);
		CHECK_EQ(t.render + t.blank, t.field);
		CHECK(std::fabs(double(t.blank) / double(t.scanline) - r.blank_lines) < 1e-9);
		CHECK(std::fabs(double(t.gs_vsync) / double(t.scanline) - r.gs_lines) < 1e-9);
		CHECK_EQ(t.scanline * t.scanlines_per_frame, 2 * t.field);  // a frame is whole scanlines
		CHECK(std::fabs(double(t.hrender) / double(t.scanline) - 15796.0 / 18876.0) < 1e-12);
	}
	// The NTSC interlaced field in EE cycles: 294912000 / 59.94 = 4920120.12...
	CHECK_EQ(uint64_t(compute_timing(kModes[0]).field_cycles()), 4920120u);
}

void test_vblank_cadence() {
	const int kFields = 3000;  // 50 s of NTSC, 60 s of PAL
	for (const VideoMode& m : kModes) {
		// Two runs: one big step and many uneven small steps; the events must be identical.
		TimeModel a(m), b(m);
		const VideoTiming t = a.timing();
		const uint64_t end = uint64_t(t.field_cycles() * (kFields + 0.5));
		a.advance_to(end);
		uint64_t c = 0, step = 1;
		while (c < end) {
			step = (step * 7919 + 13) % 40000 + 1;
			c = std::min(end, c + step);
			b.advance_to(c);
		}
		const auto ea = drain(a), eb = drain(b);
		CHECK_EQ(ea.size(), eb.size());
		for (size_t i = 0; i < ea.size() && i < eb.size(); ++i) {
			CHECK_EQ(ea[i].cycle, eb[i].cycle);
			CHECK(ea[i].kind == eb[i].kind);
		}
		const auto vs = only(ea, EventKind::VblankStart), gs = only(ea, EventKind::GsVsync),
		           ve = only(ea, EventKind::VblankEnd);
		CHECK_EQ(vs.size(), size_t(kFields));
		CHECK_EQ(gs.size(), size_t(kFields));
		CHECK_EQ(ve.size(), size_t(kFields));
		CHECK_EQ(a.vblank_count(), uint64_t(kFields));
		for (size_t n = 0; n < vs.size(); ++n) {
			// Exact position: floor((n * field + render) / U), no accumulated drift.
			const uint64_t U = t.units_per_cycle;
			const unsigned __int128 u = (unsigned __int128)n * t.field + t.render;
			CHECK_EQ(vs[n].cycle, uint64_t(u / U));
			CHECK_EQ(vs[n].intc, uint8_t(kIntcVblankStart));
			CHECK(vs[n].cycle < gs[n].cycle && gs[n].cycle < ve[n].cycle);
			const double d_gs = double(gs[n].cycle - vs[n].cycle) - double(t.gs_vsync) / double(U);
			CHECK(std::fabs(d_gs) <= 1.0);
			if (n > 0) {
				const double d = double(vs[n].cycle - vs[n - 1].cycle) - t.field_cycles();
				CHECK(std::fabs(d) <= 1.0);
			}
		}
	}
}

void test_field_alternation() {
	// Interlaced: FIELD alternates at every GS vsync (as measured in the game: a runtime that never
	// alternated the field left a game spinning in its sync loop).
	TimeModel tm({VideoStandard::Ntsc, true});
	uint8_t prev = tm.field();
	CHECK_EQ(prev, 0);
	int toggles = 0;
	for (int n = 0; n < 1000; ++n) {
		tm.advance_to(uint64_t(tm.timing().field_cycles() * (n + 1)));
		const auto gs = only(drain(tm), EventKind::GsVsync);
		CHECK_EQ(gs.size(), size_t(1));
		if (gs.size() != 1)
			break;
		CHECK_EQ(gs[0].index, uint8_t(prev ^ 1));
		CHECK_EQ(tm.field(), gs[0].index);
		toggles += gs[0].index != prev;
		prev = gs[0].index;
	}
	CHECK_EQ(toggles, 1000);

	// Progressive: FIELD is 1 after every vsync.
	TimeModel p({VideoStandard::Pal, false});
	p.advance_to(uint64_t(p.timing().field_cycles() * 200));
	for (const Event& e : only(drain(p), EventKind::GsVsync))
		CHECK_EQ(e.index, 1);
	CHECK_EQ(p.field(), 1);

	// A change of mode sets FIELD to 1; the new mode starts a frame at now().
	TimeModel c({VideoStandard::Ntsc, true});
	c.advance_to(uint64_t(c.timing().field_cycles() * 2));  // two toggles: back to 0
	CHECK_EQ(c.field(), 0);
	const uint64_t t0 = c.now();
	c.set_video_mode({VideoStandard::Pal, true});
	CHECK_EQ(c.field(), 1);
	drain(c);
	c.advance_to(t0 + uint64_t(c.timing().field_cycles()) + 1);
	const auto vs = only(drain(c), EventKind::VblankStart);
	CHECK_EQ(vs.size(), size_t(1));
	if (!vs.empty())
		CHECK_EQ(vs[0].cycle, t0 + c.timing().render / c.timing().units_per_cycle);
	CHECK_EQ(c.field(), 0);
}

void test_hblank() {
	for (const VideoMode& m : kModes) {
		TimeModel tm(m);
		tm.set_hblank_events(true);
		const VideoTiming t = tm.timing();
		tm.advance_to(uint64_t(t.field_cycles() * 20));  // ten frames
		const auto ev = drain(tm);
		const auto hs = only(ev, EventKind::HblankStart), he = only(ev, EventKind::HblankEnd);
		CHECK_EQ(hs.size(), size_t(t.scanlines_per_frame) * 10);
		CHECK(he.size() + 1 >= hs.size());
		for (size_t k = 1; k < hs.size(); ++k) {
			const double d = double(hs[k].cycle - hs[k - 1].cycle) - t.scanline_cycles();
			CHECK(std::fabs(d) <= 1.0);
		}
		for (size_t k = 0; k < he.size() && k < hs.size(); ++k) {
			// HBLANK start precedes the end of the same scanline by scanline - hrender.
			const double d = double(he[k].cycle - hs[k].cycle) -
			                 double(t.scanline - t.hrender) / double(t.units_per_cycle);
			CHECK(std::fabs(d) <= 1.0);
		}
		// Without hblank events nothing of that kind is queued.
		TimeModel q(m);
		q.advance_to(uint64_t(t.field_cycles() * 2));
		CHECK(only(drain(q), EventKind::HblankStart).empty());
	}
}

// --- timers ------------------------------------------------------------------------------

constexpr uint32_t T(int i, int reg) { return kTimerBase + uint32_t(i) * kTimerStride + uint32_t(reg) * 0x10; }
using namespace mode_bits;

void test_timer_overflow() {
	TimeModel tm;
	tm.write32(T(0, 1), kCue | kOvfe);  // BUSCLK
	tm.advance_to(3 * 0x20000 + 10);
	auto ov = only(drain(tm), EventKind::TimerOverflow);
	// The flag stays set: one interrupt until software clears OVFF.
	CHECK_EQ(ov.size(), size_t(1));
	if (!ov.empty()) {
		CHECK_EQ(ov[0].cycle, uint64_t(0x20000));
		CHECK_EQ(ov[0].intc, uint8_t(kIntcTimer0));
		CHECK_EQ(ov[0].index, 0);
	}
	CHECK(tm.read32(T(0, 1)) & kOvff);
	CHECK_EQ(tm.read32(T(0, 0)), uint32_t(5));  // (3*0x20000 + 10) / 2 mod 0x10000
	// Writing MODE with OVFF=1 clears it; the next overflow interrupts again.
	tm.write32(T(0, 1), kCue | kOvfe | kOvff);
	CHECK(!(tm.read32(T(0, 1)) & kOvff));
	tm.advance_to(4 * 0x20000 + 10);
	ov = only(drain(tm), EventKind::TimerOverflow);
	CHECK_EQ(ov.size(), size_t(1));
	if (!ov.empty())
		CHECK_EQ(ov[0].cycle, uint64_t(4 * 0x20000));
}

void test_timer_compare_table() {
	struct Row {
		int timer;
		uint32_t clks;
		uint32_t comp;
		bool zret;
		uint64_t until;
		std::vector<uint64_t> expect;  // cycles of compare interrupts (EQUF cleared after each)
	};
	const uint64_t P = 0x10000;  // ticks per overflow period
	const Row rows[] = {
		// ZRET: every COMP ticks.
		{1, 0, 1000, true, 2000 * 3 + 1, {2000, 4000, 6000}},
		{2, 1, 100, true, 3200 * 2, {3200, 6400}},
		{3, 2, 10, true, 5120 * 2, {5120, 10240}},
		// No ZRET: once per overflow period.
		{0, 0, 1000, false, 2 * (2 * P + 1000), {2000, 2 * (P + 1000), 2 * (2 * P + 1000)}},
		// COMP 0 without ZRET matches as the counter wraps to 0.
		{1, 0, 0, false, 2 * (2 * P), {2 * P, 4 * P}},
	};
	for (const Row& r : rows) {
		TimeModel tm;
		tm.write32(T(r.timer, 2), r.comp);
		tm.write32(T(r.timer, 1), kCue | kCmpe | r.clks | (r.zret ? kZret : 0));
		std::vector<uint64_t> got;
		while (tm.now() < r.until) {
			const uint64_t d = std::min(r.until, tm.next_deadline());
			tm.advance_to(d);
			for (const Event& e : drain(tm)) {
				if (e.kind != EventKind::TimerCompare)
					continue;
				CHECK_EQ(e.index, uint8_t(r.timer));
				CHECK_EQ(e.intc, uint8_t(kIntcTimer0 + r.timer));
				got.push_back(e.cycle);
				tm.write32(T(r.timer, 1), tm.read32(T(r.timer, 1)) | kEquf);  // clear EQUF
			}
		}
		CHECK_EQ(got.size(), r.expect.size());
		for (size_t k = 0; k < got.size() && k < r.expect.size(); ++k)
			CHECK_EQ(got[k], r.expect[k]);
	}
}

void test_timer_comp_behind_count() {
	// COMP at or behind COUNT waits for an overflow first.
	TimeModel tm;
	tm.write32(T(0, 0), 100);
	tm.write32(T(0, 2), 50);
	tm.write32(T(0, 1), kCue | kCmpe);
	tm.advance_to(2 * (0x10000 - 100) + 2 * 50 + 4);
	const auto c = only(drain(tm), EventKind::TimerCompare);
	CHECK_EQ(c.size(), size_t(1));
	if (!c.empty())
		CHECK_EQ(c[0].cycle, uint64_t(2 * (0x10000 - 100 + 50)));
	// Writing COUNT re-arms against the current COMP.
	TimeModel w;
	w.write32(T(1, 2), 20);
	w.write32(T(1, 1), kCue | kCmpe);
	w.advance_to(100);  // count 50: compare at 40 already happened
	CHECK_EQ(only(drain(w), EventKind::TimerCompare).size(), size_t(1));
	w.write32(T(1, 1), kCue | kCmpe | kEquf);
	w.write32(T(1, 0), 0);
	w.advance_to(100 + 40);
	CHECK_EQ(only(drain(w), EventKind::TimerCompare).size(), size_t(1));
}

void test_timer_hblank_clock() {
	TimeModel tm({VideoStandard::Ntsc, true});
	tm.write32(T(2, 1), kCue | 3);  // CLKS = HBLANK
	tm.advance_to(uint64_t(tm.timing().field_cycles() * 2));  // one frame
	CHECK_EQ(tm.read32(T(2, 0)), uint32_t(525));
	// HBLANK gate on an HBLANK clock turns the timer off.
	TimeModel off;
	off.write32(T(2, 1), kCue | 3 | kGate);
	off.advance_to(uint64_t(off.timing().field_cycles() * 2));
	CHECK_EQ(off.read32(T(2, 0)), uint32_t(0));
}

void test_timer_gates() {
	const VideoMode m{VideoStandard::Ntsc, true};
	const VideoTiming t = compute_timing(m);
	const uint64_t U = t.units_per_cycle;
	const uint64_t vstart = t.render / U, vend = t.field / U;
	// GATM 0 on VBLANK: counts during render only (BUSCLK/256 to stay below the wrap).
	{
		TimeModel tm(m);
		tm.write32(T(0, 1), kCue | 2 | kGate | kGats);
		tm.advance_to(vstart);
		const uint32_t at_start = tm.read32(T(0, 0));
		CHECK_EQ(at_start, uint32_t(vstart / 512));
		tm.advance_to(vend);
		CHECK_EQ(tm.read32(T(0, 0)), at_start);  // held through VBLANK
		tm.advance_to(vend + 512 * 10);
		CHECK(tm.read32(T(0, 0)) >= at_start + 9);
	}
	// GATM 1: reset at VBLANK start; GATM 2: reset at VBLANK end; GATM 3: both.
	struct Row { uint32_t gatm; uint64_t at; bool zero; };
	const Row rows[] = {
		{1, vstart + 1, true}, {1, vend + 1, false},
		{2, vstart + 1, false}, {2, vend + 1, true},
		{3, vstart + 1, true}, {3, vend + 1, true},
	};
	for (const Row& r : rows) {
		TimeModel tm(m);
		tm.write32(T(1, 1), kCue | 2 | kGate | kGats | (r.gatm << 4));
		tm.advance_to(r.at);
		const uint32_t c = tm.read32(T(1, 0));
		CHECK_EQ(c < 2, r.zero);
	}
	// GATM 0 on HBLANK: about hrender/scanline of the ticks over many scanlines.
	{
		TimeModel tm(m);
		tm.write32(T(3, 1), kCue | 1 | kGate);  // BUSCLK/16, HBLANK gate, count while low
		const uint64_t span = 100 * (t.scanline / U);
		tm.advance_to(span);
		const double expect = double(span) / 32.0 * double(t.hrender) / double(t.scanline);
		CHECK(std::fabs(double(tm.read32(T(3, 0))) - expect) < 100.0);
	}
}

void test_timer_registers() {
	TimeModel tm;
	tm.write32(T(0, 3), 0x12345);
	CHECK_EQ(tm.read32(T(0, 3)), uint32_t(0x2345));
	tm.write32(T(2, 3), 7);  // T2 has no HOLD
	CHECK_EQ(tm.read32(T(2, 3)), uint32_t(0));
	tm.write32(T(1, 2), 0xABCDE);
	CHECK_EQ(tm.read32(T(1, 2)), uint32_t(0xBCDE));
	CHECK_EQ(tm.read32(0x10000004), uint32_t(0));  // not a register
	tm.write32(T(1, 1), 0xFFF);  // EQUF/OVFF written 1 on clear flags: stay clear
	CHECK_EQ(tm.read32(T(1, 1)), uint32_t(0x3FF));
	tm.write32(T(0, 1), kCue);
	tm.advance_to(200);
	tm.latch_hold();
	CHECK_EQ(tm.read32(T(0, 3)), uint32_t(100));
	// Stopping the counter freezes it.
	tm.write32(T(0, 1), 0);
	tm.advance_to(1000);
	CHECK_EQ(tm.read32(T(0, 0)), uint32_t(100));
}

// --- clock, deadline, queue --------------------------------------------------------------

void test_budget_and_deadline() {
	TimeModel tm;
	tm.charge_units(7);
	CHECK_EQ(tm.now(), uint64_t(0));
	tm.charge_units(1);
	CHECK_EQ(tm.now(), uint64_t(1));
	tm.charge_units(3);
	// The deadline is the first VBLANK start; charging exactly that budget makes it due.
	const uint64_t vstart = tm.timing().render / tm.timing().units_per_cycle;
	CHECK_EQ(tm.next_deadline(), vstart);
	const int64_t b = tm.budget_to_deadline();
	CHECK_EQ(uint64_t(b), (vstart - 1) * 8 - 3);
	tm.charge_units(uint64_t(b) - 1);
	Event e;
	CHECK(!tm.poll(e));
	tm.charge_units(1);
	CHECK(tm.poll(e));
	CHECK(e.kind == EventKind::VblankStart);
	CHECK_EQ(e.cycle, vstart);
	// Timer deadlines: an armed compare comes first.
	TimeModel t2;
	t2.write32(T(0, 2), 500);
	t2.write32(T(0, 1), kCue | kCmpe);
	CHECK_EQ(t2.next_deadline(), uint64_t(1000));
	// HBLANK edges count only when reported.
	TimeModel h;
	h.set_hblank_events(true);
	CHECK_EQ(h.next_deadline(), h.timing().hrender / h.timing().units_per_cycle);
}

// next_deadline() without HBLANK interest jumps over the HBLANK edges (the per-edge index):
// stepping from deadline to deadline must meet exactly the VBLANK-side events a model with
// HBLANK events on reports, over several frames and across the wrap into the next frame.
void test_deadline_skips_hblank() {
	TimeModel a, b;
	b.set_hblank_events(true);
	std::vector<uint64_t> got;
	while (got.size() < 6 * 3) {
		const uint64_t d = a.next_deadline();
		CHECK(d > a.now() || got.empty());
		a.advance_to(d);
		Event e;
		while (a.poll(e)) {
			CHECK(e.kind == EventKind::VblankStart || e.kind == EventKind::GsVsync || e.kind == EventKind::VblankEnd);
			CHECK_EQ(e.cycle, d);
			got.push_back(e.cycle);
		}
	}
	b.advance_to(got.back());
	std::vector<uint64_t> want;
	for (const Event& e : drain(b))
		if (e.kind == EventKind::VblankStart || e.kind == EventKind::GsVsync || e.kind == EventKind::VblankEnd)
			want.push_back(e.cycle);
	CHECK(got == want);
}

void test_event_queue() {
	TimeModel tm;
	tm.schedule(500, 1, 0xAA);
	tm.schedule(300, 2, 0xBB);
	tm.schedule(300, 3, 0xCC);  // same cycle: insertion order
	CHECK_EQ(tm.next_deadline(), uint64_t(300));
	tm.advance_to(299);
	Event e;
	CHECK(!tm.poll(e));
	tm.advance_to(1000);
	std::vector<Event> v = drain(tm);
	CHECK_EQ(v.size(), size_t(3));
	if (v.size() == 3) {
		CHECK_EQ(v[0].index, 2);
		CHECK_EQ(v[1].index, 3);
		CHECK_EQ(v[2].index, 1);
		CHECK_EQ(v[2].payload, uint64_t(0xAA));
	}
	// Past events are due at once; the clock never goes backwards.
	tm.schedule(10, 4, 0);
	tm.advance_to(5);
	CHECK_EQ(tm.now(), uint64_t(1000));
	CHECK(tm.poll(e) && e.index == 4);
	// Events from different sources come out in cycle order.
	TimeModel m;
	m.write32(T(0, 1), kCue | kOvfe);
	m.schedule(0x20000 - 1, 9, 0);
	m.schedule(0x20000 + 1, 8, 0);
	m.advance_to(0x20000 + 5);
	v = drain(m);
	CHECK_EQ(v.size(), size_t(3));
	for (size_t k = 1; k < v.size(); ++k)
		CHECK(v[k - 1].cycle <= v[k].cycle);
}

struct Test {
	const char* name;
	void (*fn)();
};
// Review probe R2: ZRET with COMP = 0 keeps the compare condition true on
// every tick; ARMSX2 subtracts 0 and the counter free-runs [V Counters.cpp:707-726]. The
// model must not walk that tick by tick.
void test_review_zret_comp_zero() {
	TimeModel tm;
	tm.write32(T(0, 1), kCue | kCmpe | kZret);  // BUSCLK
	tm.write32(T(0, 2), 0);
	const auto t0 = std::chrono::steady_clock::now();
	const uint64_t end = (1ull << 32) + 2 * 0x1234;  // about 14.6 s of EE time
	tm.advance_to(end);
	const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
	CHECK(secs < 0.5);
	CHECK_EQ(tm.read32(T(0, 0)), uint32_t(0x1234));  // free-running: ticks mod 0x10000
	auto cmp = only(drain(tm), EventKind::TimerCompare);
	CHECK_EQ(cmp.size(), size_t(1));  // EQUF latched after the first overflow's compare
	if (!cmp.empty())
		CHECK_EQ(cmp[0].cycle, uint64_t(0x20000));
	// Clearing EQUF lets the always-true compare fire again on the next tick.
	tm.write32(T(0, 1), kCue | kCmpe | kZret | kEquf);
	tm.advance_to(end + 4);
	cmp = only(drain(tm), EventKind::TimerCompare);
	CHECK_EQ(cmp.size(), size_t(1));
}

const Test kTests[] = {
	{"timing_table", test_timing_table},
	{"vblank_cadence", test_vblank_cadence},
	{"field_alternation", test_field_alternation},
	{"hblank", test_hblank},
	{"timer_overflow", test_timer_overflow},
	{"timer_compare_table", test_timer_compare_table},
	{"timer_comp_behind_count", test_timer_comp_behind_count},
	{"timer_hblank_clock", test_timer_hblank_clock},
	{"timer_gates", test_timer_gates},
	{"timer_registers", test_timer_registers},
	{"budget_and_deadline", test_budget_and_deadline},
	{"event_queue", test_event_queue},
	{"deadline_skips_hblank", test_deadline_skips_hblank},
	{"review_zret_comp_zero", test_review_zret_comp_zero},
};

}  // namespace

int main(int argc, char** argv) {
	std::setlocale(LC_ALL, "C");
	int ran = 0;
	for (const Test& t : kTests) {
		if (argc > 1 && std::strcmp(argv[1], t.name) != 0)
			continue;
		const int before = g_fail;
		t.fn();
		std::printf("%s %s\n", g_fail == before ? "ok  " : "FAIL", t.name);
		++ran;
	}
	if (ran == 0) {
		std::printf("no test named %s\n", argc > 1 ? argv[1] : "");
		return 2;
	}
	return g_fail ? 1 : 0;
}
