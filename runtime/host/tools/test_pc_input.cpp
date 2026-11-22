// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt-boot's PC input collection (pc_input.h) on synthetic events: the stick's sectors and dead
// zone, a tap inside one frame reaching the game's read, directions taken at the read.
#include "pc_input.h"

#include "rt_test.h"

#include <vector>

using rt::boot::pcin::Collector;
using rt::boot::pcin::stick_dirs;
namespace pc = rt::boot::pcin;

namespace {
constexpr uint16_t kCross = 0x4000, kTriangle = 0x1000, kSquare = 0x8000;
}  // namespace

// The left stick: a radial dead zone of half the travel, 45-degree sectors centred on the 8 directions.
RT_TEST(stick_sectors) {
	RT_CHECK_EQ(stick_dirs(0, 0), 0);
	RT_CHECK_EQ(stick_dirs(16000, 0), 0);          // 0.49 of the travel: inside
	RT_CHECK_EQ(stick_dirs(11000, -11000), 0);     // a diagonal at 0.47: inside (radial, not per axis)
	RT_CHECK_EQ(stick_dirs(17000, 0), pc::kRight); // 0.52
	RT_CHECK_EQ(stick_dirs(32767, 0), pc::kRight);
	RT_CHECK_EQ(stick_dirs(-32768, 0), pc::kLeft);
	RT_CHECK_EQ(stick_dirs(0, -32768), pc::kUp);   // SDL: y grows downwards
	RT_CHECK_EQ(stick_dirs(0, 32767), pc::kDown);
	RT_CHECK_EQ(stick_dirs(23170, 23170), pc::kDown | pc::kRight);  // 45 degrees: a clean diagonal
	RT_CHECK_EQ(stick_dirs(-23170, -23170), pc::kUp | pc::kLeft);
	RT_CHECK_EQ(stick_dirs(30000, 11000), pc::kRight);              // 20 degrees below: still right
	RT_CHECK_EQ(stick_dirs(30000, 13500), pc::kDown | pc::kRight);  // 24 degrees: the diagonal
	RT_CHECK_EQ(stick_dirs(13500, 30000), pc::kDown | pc::kRight);  // 66 degrees: the diagonal
	RT_CHECK_EQ(stick_dirs(11000, 30000), pc::kDown);               // 70 degrees: down
	// A stick's gate is round or octagonal: a full-travel diagonal reads as both directions, never
	// as one axis only.
	RT_CHECK_EQ(stick_dirs(-20000, 20000), pc::kDown | pc::kLeft);
}

// A press and release of a button between two reads: the next read gets it, the one after does not.
RT_TEST(tap_inside_frame_reaches_read) {
	Collector c;
	RT_CHECK_EQ(c.at_vblank(0, 100, true), 0);
	RT_CHECK_EQ(c.at_read(0, 100), 0);
	c.on_state(1000, kTriangle);  // pressed 3 ms after the read ...
	c.on_state(1008, 0);          // ... and released 8 ms later, before the next VBLANK
	c.resync(0);
	RT_CHECK_EQ(c.at_vblank(0, 101, true), kTriangle);  // the VBLANK's poll hands it to the guest
	RT_CHECK_EQ(c.at_read(0, 101), kTriangle);          // the read gets it
	RT_CHECK_EQ(c.at_vblank(0, 102, true), 0);
	RT_CHECK_EQ(c.at_read(0, 102), 0);
	// Between a VBLANK's poll and its read.
	c.on_state(1040, kCross);
	c.on_state(1044, 0);
	RT_CHECK_EQ(c.at_read(0, 102), kCross);
	RT_CHECK_EQ(c.at_vblank(0, 103, true), 0);
}

// Directions are not held: a direction pressed and released between reads is not seen (the
// game's history takes the state at the read); a held button is unchanged.
RT_TEST(directions_at_read_only) {
	Collector c;
	c.on_state(10, pc::kDown);
	c.on_state(14, uint16_t(pc::kDown | pc::kRight));
	c.on_state(20, pc::kRight);
	c.resync(pc::kRight);
	RT_CHECK_EQ(c.at_read(pc::kRight, 1), pc::kRight);
	c.on_state(30, uint16_t(pc::kRight | kSquare));
	c.resync(uint16_t(pc::kRight | kSquare));
	RT_CHECK_EQ(c.at_read(uint16_t(pc::kRight | kSquare), 2), pc::kRight | kSquare);
	RT_CHECK_EQ(c.at_read(uint16_t(pc::kRight | kSquare), 3), pc::kRight | kSquare);  // held: as is
	c.on_state(60, pc::kRight);
	RT_CHECK_EQ(c.at_read(pc::kRight, 4), pc::kRight);  // released: gone at once
}

// The same physical states at the reads give the same delivered states (no tap: no change).
RT_TEST(no_tap_no_change) {
	Collector c;
	const uint16_t states[] = {0, kCross, kCross, 0, pc::kDown, uint16_t(pc::kDown | kTriangle), 0};
	uint32_t ms = 0;
	uint64_t vb = 10;
	for (uint16_t s : states) {
		c.on_state(ms += 16, s);
		c.resync(s);
		RT_CHECK_EQ(c.at_vblank(s, vb, true), s);
		RT_CHECK_EQ(c.at_read(s, vb), s);
		++vb;
	}
}

// Without the read hook (online: the pads are read at the VBLANK) the VBLANK's poll is the read.
RT_TEST(no_read_hook_vblank_commits) {
	Collector c;
	c.on_state(5, kSquare);
	c.on_state(9, 0);
	RT_CHECK_EQ(c.at_vblank(0, 1, false), kSquare);
	RT_CHECK_EQ(c.at_vblank(0, 2, false), 0);
}

// With the hook but a slow frame (no read at one VBLANK) the tap waits for the read; a scene that
// does not read (loading) lets it go after kStaleVblanks.
RT_TEST(slow_frame_and_stale) {
	Collector c;
	RT_CHECK_EQ(c.at_read(0, 50), 0);
	c.on_state(100, kCross);
	c.on_state(104, 0);
	RT_CHECK_EQ(c.at_vblank(0, 51, true), kCross);  // no read at 51 (a two-VBLANK frame)
	RT_CHECK_EQ(c.at_vblank(0, 52, true), kCross);
	RT_CHECK_EQ(c.at_read(0, 52), kCross);
	c.on_state(200, kCross);
	c.on_state(204, 0);
	RT_CHECK_EQ(c.at_vblank(0, 53, true), kCross);
	RT_CHECK_EQ(c.at_vblank(0, 54, true), kCross);
	RT_CHECK_EQ(c.at_vblank(0, 55, true), kCross);  // 3 VBLANKs without a read: let go
	RT_CHECK_EQ(c.at_vblank(0, 56, true), 0);
}

// The transition log and drop_taps.
RT_TEST(log_and_drop) {
	Collector c;
	c.log = true;
	c.on_state(1, kCross);
	c.on_state(2, kCross);  // no change: not logged
	c.on_state(3, 0);
	const auto t = c.take_transitions();
	RT_CHECK_EQ(t.size(), 2u);
	RT_CHECK_EQ(t[1].first, 3u);
	RT_CHECK(c.take_transitions().empty());
	c.drop_taps();
	RT_CHECK_EQ(c.at_read(0, 1), 0);
}

// ---- the chord window (chord_ms) ----

namespace {
constexpr uint16_t kD = pc::kDown, kDF = uint16_t(pc::kDown | pc::kRight), kDB = uint16_t(pc::kDown | pc::kLeft);
constexpr uint16_t kF = pc::kRight, kU = pc::kUp, kR1 = 0x0800, kL1 = 0x0400;
constexpr uint32_t kFrame = 16;  // ms between reads in these tests (60 Hz: 16.7)

// Events (ms, state) and reads at 1000 + k * kFrame for k = 0..reads-1: the delivered states.
struct Ev {
	uint32_t ms;
	uint16_t s;
};
std::vector<uint16_t> run(uint32_t chord, const std::vector<Ev>& evs, int reads, Collector* out = nullptr) {
	Collector c;
	c.chord_ms = chord;
	std::vector<uint16_t> got;
	auto e = evs.begin();
	for (int k = 0; k < reads; ++k) {
		const uint32_t t = 1000 + uint32_t(k) * kFrame;
		for (; e != evs.end() && e->ms <= t; ++e) c.on_state(e->ms, e->s);
		got.push_back(c.at_read(c.state(), uint64_t(k), t));
	}
	if (out) *out = c;
	return got;
}
}  // namespace

// f,n,d,df+2 with 2 pressed 6 ms after df and a read between them: without the window the read has
// df without 2 (2 comes one frame late: a plain WGF); with it df waits a read and meets 2.
RT_TEST(chord_late_button) {
	const auto evs = {Ev{1001, kF}, Ev{1030, 0}, Ev{1050, kD}, Ev{1078, kDF}, Ev{1084, uint16_t(kDF | kTriangle)}};
	const auto off = run(0, evs, 8);
	RT_CHECK_EQ(off[4], kD);   // 1064
	RT_CHECK_EQ(off[5], kDF);  // 1080: df, no 2
	RT_CHECK_EQ(off[6], kDF | kTriangle);
	Collector c;
	const auto on = run(17, evs, 8, &c);
	RT_CHECK_EQ(on[4], kD);
	RT_CHECK_EQ(on[5], kD);                  // df waits one read (down once more: never skipped)
	RT_CHECK_EQ(on[6], kDF | kTriangle);     // df and 2 together: the first df read has 2
	RT_CHECK_EQ(on[7], kDF | kTriangle);
	RT_CHECK_EQ(c.chord_dirs, 1u);
	// Back-facing (down-back) the same.
	const auto back = run(17, {Ev{1050, kD}, Ev{1078, kDB}, Ev{1084, uint16_t(kDB | kTriangle)}}, 8);
	RT_CHECK_EQ(back[5], kD);
	RT_CHECK_EQ(back[6], kDB | kTriangle);
}

// 2 pressed 5 ms before df with a read between them: without the window the read has d+2 (another
// move); with it 2 waits a read and meets df.
RT_TEST(chord_early_button) {
	const auto evs = {Ev{1050, kD}, Ev{1075, uint16_t(kD | kTriangle)}, Ev{1082, uint16_t(kDF | kTriangle)}};
	const auto off = run(0, evs, 8);
	RT_CHECK_EQ(off[5], kD | kTriangle);
	RT_CHECK_EQ(off[6], kDF | kTriangle);
	Collector c;
	const auto on = run(17, evs, 8, &c);
	RT_CHECK_EQ(on[4], kD);
	RT_CHECK_EQ(on[5], kD);  // 2 waits
	RT_CHECK_EQ(on[6], kDF | kTriangle);
	RT_CHECK_EQ(c.chord_buttons, 1u);
	// A tap that is released before the next read is still delivered there (one read late).
	const auto tap = run(17, {Ev{1050, kD}, Ev{1075, uint16_t(kD | kTriangle)}, Ev{1078, kD}}, 8);
	RT_CHECK_EQ(tap[5], kD);
	RT_CHECK_EQ(tap[6], kD | kTriangle);
	RT_CHECK_EQ(tap[7], kD);
	// Down held long before the button (more than kChordFresh): the button does not wait.
	const auto old = run(17, {Ev{1000, kD}, Ev{1075, uint16_t(kD | kTriangle)}}, 8);
	RT_CHECK_EQ(old[5], kD | kTriangle);
}

// Inputs that already meet are left alone, and nothing is held longer than one read.
RT_TEST(chord_meeting_and_bounds) {
	// 2 just before df inside one frame (a measured 216233/216238 case): both at the read.
	const auto both = run(17, {Ev{1050, kD}, Ev{1073, uint16_t(kD | kTriangle)}, Ev{1078, uint16_t(kDF | kTriangle)}}, 7);
	RT_CHECK_EQ(both[5], kDF | kTriangle);
	// df and 2 in one frame, 2 after df.
	const auto after = run(17, {Ev{1050, kD}, Ev{1070, kDF}, Ev{1075, uint16_t(kDF | kTriangle)}}, 7);
	RT_CHECK_EQ(after[5], kDF | kTriangle);
	// df with no button: one read late, then as it is.
	const auto plain = run(17, {Ev{1050, kD}, Ev{1078, kDF}}, 8);
	RT_CHECK_EQ(plain[5], kD);
	RT_CHECK_EQ(plain[6], kDF);
	RT_CHECK_EQ(plain[7], kDF);
	// A df released before the next read: still delivered there, then the new direction.
	const auto gone = run(17, {Ev{1050, kD}, Ev{1078, kDF}, Ev{1088, kF}}, 9);
	RT_CHECK_EQ(gone[5], kD);
	RT_CHECK_EQ(gone[6], kDF);
	RT_CHECK_EQ(gone[7], kF);
	// d and df inside one frame (d never read): no waiting, as without the window.
	const auto fast = run(17, {Ev{1066, kD}, Ev{1074, kDF}}, 7);
	RT_CHECK_EQ(fast[5], kDF);
	// A diagonal entered longer ago than the window is not held.
	const auto slow = run(8, {Ev{1050, kD}, Ev{1066, kDF}}, 7);  // 14 ms before the read at 1080
	RT_CHECK_EQ(slow[5], kDF);
}

// Everything that is not a down-to-diagonal change or a press on a fresh down is delivered at the
// same reads as without the window: dashes, sidesteps, throws, tag, a button on any other
// direction, up to up-forward.
RT_TEST(chord_leaves_other_inputs) {
	const std::vector<std::vector<Ev>> seqs = {
	    {Ev{1001, kF}, Ev{1020, 0}, Ev{1036, kF}, Ev{1090, 0}},                                    // f,f dash
	    {Ev{1001, kD}, Ev{1020, 0}, Ev{1040, kU}, Ev{1060, 0}},                                    // sidesteps
	    {Ev{1010, kSquare}, Ev{1013, uint16_t(kSquare | kCross)}, Ev{1060, 0}},                    // 1+3 throw
	    {Ev{1010, kTriangle}, Ev{1012, uint16_t(kTriangle | 0x2000)}, Ev{1060, 0}},                 // 2+4 throw
	    {Ev{1010, kR1}, Ev{1030, 0}, Ev{1040, kL1}, Ev{1050, 0}},                                  // tag (5)
	    {Ev{1001, kF}, Ev{1077, uint16_t(kF | kTriangle)}, Ev{1090, kF}},                          // f+2
	    {Ev{1001, kU}, Ev{1075, uint16_t(kU | kF)}, Ev{1078, uint16_t(kU | kF | kCross)}},  // u, uf+3
	    {Ev{1001, kF}, Ev{1070, kDF}, Ev{1077, kD}},                                               // f -> df -> d
	    {Ev{1001, kDF}, Ev{1075, uint16_t(kDF | kSquare)}},                                        // df held, then 1
	};
	for (const auto& s : seqs) {
		const auto off = run(0, s, 10), on = run(17, s, 10);
		for (size_t k = 0; k < off.size(); ++k) RT_CHECK_EQ(on[k], off[k]);
	}
}

RT_TEST_MAIN()
