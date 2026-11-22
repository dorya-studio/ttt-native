// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt-boot's latency bookkeeping (latency.h) on a synthetic clock (H2).
#include "latency.h"

#include <cmath>
#include <string>

#include "rt_test.h"

using rt::boot::LatencyTracker;
using rt::boot::LatFrame;

namespace {
bool has(const std::string& s, const char* part) { return s.find(part) != std::string::npos; }
}  // namespace

// One press through every step with a read hook and frame records: the line has each stage.
RT_TEST(press_all_stages) {
	LatencyTracker t;
	t.read_hook = true;
	t.frames = true;
	t.game_vb = 3;
	t.on_poll(10.008, 100, 0, 0x4000, 10.000, false);  // key at 10.000, seen 8 ms later
	t.on_pad(10.009, 100, 0x4000);
	t.on_read(10.020, 100);
	RT_CHECK(t.take_lines(103).empty());  // the frame of VBLANK 103 has no record yet
	LatFrame f;
	f.submit = 10.060;
	f.gs_end = 10.061;
	f.drawable_begin = 10.0605;
	f.drawable_end = 10.0606;
	f.gpu_done = 10.064;
	f.presented = 10.090;
	t.on_frame(102, f);  // not the response's VBLANK
	RT_CHECK(t.take_lines(103).empty());
	t.on_frame(103, f);
	const auto lines = t.take_lines(104);
	RT_CHECK_EQ(lines.size(), 1u);
	RT_CHECK(has(lines[0], "event->poll 8.0 ms"));
	RT_CHECK(has(lines[0], "pad->read 11.0 ms"));
	RT_CHECK(has(lines[0], "frame vb 103 (+3 vb assumed) 40.0 ms"));
	RT_CHECK(has(lines[0], "gpu 3.0 ms"));
	RT_CHECK(has(lines[0], "display 26.0 ms"));
	RT_CHECK(has(lines[0], "total 90.0 ms"));
	RT_CHECK(has(t.summary(), "presses 1 shown 1"));
}

// Held buttons and releases are not presses; a second button pressed while one is held is.
RT_TEST(only_new_buttons) {
	LatencyTracker t;
	t.on_poll(1.0, 10, 0, 0x0010, 0, false);
	t.on_poll(1.1, 11, 0x0010, 0x0010, 0, false);
	t.on_poll(1.2, 12, 0x0010, 0x0000, 0, false);
	t.on_poll(1.3, 13, 0x0000, 0x0010, 0, false);
	t.on_poll(1.4, 14, 0x0010, 0x8010, 0, false);
	t.on_pad(1.5, 14, 0x8010);
	const auto lines = t.take_lines(1000);
	RT_CHECK_EQ(lines.size(), 3u);
	RT_CHECK(has(lines[2], "press 0x8000"));
	RT_CHECK(has(lines[0], "event->poll 0.0 ms"));  // no event time: the poll's own
}

// Detection: a probe's response is the first differing frame after its read; without a read
// hook the read is the pad buffer's VBLANK; other presses keep the assumed VBLANKs.
RT_TEST(detected_response) {
	LatencyTracker t;
	t.detect = true;
	t.game_vb = 4;
	t.on_poll(2.0, 50, 0, 0x8000, 2.0, true);
	t.on_poll(2.0, 50, 0, 0x0001, 2.0, false);
	t.on_pad(2.001, 50, 0x8001);
	t.frame_changed(50, true);  // not after the read: ignored
	t.frame_changed(51, false);
	t.frame_changed(53, true);
	const auto lines = t.take_lines(60);
	RT_CHECK_EQ(lines.size(), 2u);
	RT_CHECK(has(lines[0], "probe"));
	RT_CHECK(has(lines[0], "frame vb 53 (+3 vb detected)"));
	RT_CHECK(has(lines[0], "pad->read n/a"));
	RT_CHECK(has(lines[1], "frame vb 54 (+4 vb assumed)"));
}

RT_TEST(frame_hash_differs) {
	uint8_t a[37] = {}, b[37] = {};
	RT_CHECK(rt::boot::frame_hash(a, sizeof a) == rt::boot::frame_hash(b, sizeof b));
	b[36] = 1;
	RT_CHECK(rt::boot::frame_hash(a, sizeof a) != rt::boot::frame_hash(b, sizeof b));
	b[36] = 0;
	b[3] = 1;
	RT_CHECK(rt::boot::frame_hash(a, sizeof a) != rt::boot::frame_hash(b, sizeof b));
}

RT_TEST_MAIN()
