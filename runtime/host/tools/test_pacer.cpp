// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt-boot's pacing arithmetic (pacer.h) on a synthetic clock: no sleeping, no window (H2).
#include "pacer.h"

#include <algorithm>
#include <cmath>
#include <vector>

#include "rt_test.h"

using rt::boot::HostPacer;
using rt::boot::RateMeter;

namespace {
bool near(double a, double b, double eps = 1e-9) { return std::fabs(a - b) < eps; }
}  // namespace

// A guest twice as fast as real time: every VBLANK after the first waits so that VBLANK n
// is released at n / 59.94 s; the simulated release times stay on the NTSC timeline.
RT_TEST(host_ahead_waits_to_ntsc) {
	HostPacer p;
	const double period = 1001.0 / 60000.0;
	double t = 10.0;
	RT_CHECK(p.on_vblank(t) == 0);
	for (int n = 1; n <= 600; ++n) {
		t += period / 2;  // the guest's own work for one VBLANK
		const double w = p.on_vblank(t);
		RT_CHECK(near(w, period / 2, 1e-6));
		t += w;
		RT_CHECK(near(t, 10.0 + n * period, 1e-6));
	}
	RT_CHECK_EQ(p.waits(), 600);
	RT_CHECK_EQ(p.resyncs(), 0);
	// 600 VBLANKs of NTSC = 10.01 s.
	RT_CHECK(near(t - 10.0, 10.01, 1e-6));
}

// A guest slower than real time never waits and does not bank time: after the slow stretch a
// fast guest is paced from the point it caught up, not allowed to burst.
RT_TEST(host_behind_never_waits_then_resyncs) {
	HostPacer p;
	const double period = 1001.0 / 60000.0;
	double t = 0;
	p.on_vblank(t);
	for (int n = 0; n < 100; ++n) {
		t += period * 5;  // 12 VBLANK/s, as the fight on VU1
		RT_CHECK(p.on_vblank(t) == 0);
	}
	RT_CHECK(p.resyncs() > 40);  // each restart once 0.1 s behind: about every other VBLANK
	RT_CHECK_EQ(p.waits(), 0);
	// Fast again: the very next VBLANK already waits about one period.
	t += period * 0.1;
	const double w = p.on_vblank(t);
	RT_CHECK(w > period * 0.8 && w <= period);
}

// Small jitter behind the timeline (under max_behind) is absorbed without a restart.
RT_TEST(host_jitter_catches_up) {
	HostPacer p(rt::boot::kNtscVblankHz, 0.1);
	const double period = 1001.0 / 60000.0;
	double t = 0;
	p.on_vblank(t);
	t += period + 0.03;  // one hitch of 30 ms
	RT_CHECK(p.on_vblank(t) == 0);
	t += period * 0.2;  // the next one is still behind: no wait
	RT_CHECK(p.on_vblank(t) == 0);
	for (int n = 3; n <= 10; ++n) {
		t += period * 0.2;
		t += p.on_vblank(t);
	}
	RT_CHECK_EQ(p.resyncs(), 0);
	RT_CHECK(near(t, 10 * period, 1e-6));  // back on the original timeline
}

RT_TEST(audio_wait_by_queue) {
	RT_CHECK(rt::boot::audio_wait(0, 2400, 48000) == 0);
	RT_CHECK(rt::boot::audio_wait(2400, 2400, 48000) == 0);
	RT_CHECK(near(rt::boot::audio_wait(4800, 2400, 48000), 0.05));
	// The audio-paced loop: each VBLANK queues 800.8 frames on average, the device plays 48000/s.
	// Simulate a guest 3x faster than real time: the queue settles at the target and the
	// release rate equals 48000 / 800.8 = 59.94 VBLANK/s.
	double t = 0, q = 0;
	uint64_t frames = 0;
	const int n = 3000;
	for (int vb = 1; vb <= n; ++vb) {
		const uint64_t due = uint64_t(vb) * 48000u * 1001u / 60000u;
		q += double(due - frames);
		frames = due;
		const double work = (1001.0 / 60000.0) / 3;
		t += work;
		q = std::max(0.0, q - work * 48000);
		const double w = rt::boot::audio_wait(uint64_t(q), 2400, 48000);
		t += w;
		q = std::max(0.0, q - w * 48000);
	}
	RT_CHECK(std::fabs(double(n) / t - rt::boot::kNtscVblankHz) < 0.1);
}

// The audio clock alone: a device taking 1024-frame buffers makes the VBLANK releases bursty
// (gaps far from the period); the locked pacer keeps them even and still follows the device,
// here 0.2 % slower than the host clock, with the queue held near its target.
namespace {
struct Device {
	double rate, t_next = 0, queued = 0;
	void run_to(double t) {  // the device's callback takes 1024 frames every 1024 / rate s
		while (t_next <= t) {
			queued = std::max(0.0, queued - 1024);
			t_next += 1024 / rate;
		}
	}
};
}  // namespace

RT_TEST(audio_buffers_burst_locked_is_even) {
	const double period = 1001.0 / 60000.0, per_vb = 48000.0 * 1001.0 / 60000.0, target = 4 * per_vb;
	for (int mode = 0; mode < 2; ++mode) {
		Device dev{48000.0 * 0.998};
		rt::boot::AudioLockedPacer lp;
		double t = 0, last = 0, worst = 0;
		const int n = 6000;
		for (int vb = 1; vb <= n; ++vb) {
			t += period / 3;  // the guest's own work
			dev.run_to(t);
			dev.queued += per_vb;
			double w = mode == 0 ? rt::boot::audio_wait(uint64_t(dev.queued), uint64_t(target), 48000)
			                     : lp.on_vblank(t, (dev.queued - target) / 48000.0);
			t += w;
			dev.run_to(t);
			if (vb > 600) worst = std::max(worst, std::fabs((t - last) - period));
			last = t;
		}
		if (mode == 0) {
			RT_CHECK(worst > 0.008);  // bursts: some VBLANKs half a period or more off
		} else {
			RT_CHECK(worst < 0.0005);  // even: every interval within 0.5 ms of the period
			RT_CHECK_EQ(lp.resyncs(), 0);
			RT_CHECK(std::fabs(dev.queued - target) < 2048);  // the lead stays near its target
			RT_CHECK(std::fabs(double(n - 600) / (t - 600 * period) - rt::boot::kNtscVblankHz * 0.998) < 0.05);
		}
	}
}

// The display pacer against a model of a display-synced window as measured on the iMac: a frame
// whose vsync() comes up to `deadline` after a refresh is on the glass two refreshes after that
// refresh (L = 2T - phase), one after the deadline a refresh later; one frame per refresh. The
// guest's vsync() comes `work` (+-1 ms) after each release; the records reach the pacer 3
// VBLANKs late. From a phase far off, the pacer brings the vsync()s to just before the deadline.
RT_TEST(display_locks_and_adapts) {
	const double T = 1.0 / 60.0, grid = 0.00123, work = 0.003, deadline = 0.010;
	const double shortest = 2 * T - deadline;  // a vsync() right at the deadline
	rt::boot::DisplayPacer p(0.002, 60.0, true);
	p.on_refresh(T);
	double last_shown = 0, release = 1.0;
	uint32_t rng = 1;
	std::vector<std::pair<double, double>> pending;
	int late = 0, n_lat = 0, uneven = 0;
	double sum_lat = 0;
	for (int n = 0; n < 6000; ++n) {
		rng = rng * 1664525u + 1013904223u;
		const double submit = release + work + (double(rng >> 8) / 16777216.0 - 0.5) * 0.002;
		double v = grid + std::ceil((submit + 2 * T - deadline - grid) / T) * T;
		if (v <= last_shown + 1e-9) v = last_shown + T;
		last_shown = v;
		const double lat = v - submit;
		pending.emplace_back(submit, v);
		if (pending.size() > 3) {
			p.on_frame(pending.front().first, pending.front().second);
			pending.erase(pending.begin());
		}
		if (n >= 3000) {
			sum_lat += lat;
			++n_lat;
			if (lat > shortest + 0.5 * T) ++late;
		}
		const double next = submit + p.on_vblank(submit);
		if (n >= 3000 && std::fabs(next - release - T) > 0.002) ++uneven;
		release = next;
	}
	const double mean = sum_lat / n_lat;
	RT_CHECK(near(p.period(), T, 1e-12));
	RT_CHECK(mean < shortest + 0.005);
	RT_CHECK(mean > shortest - 0.0011);
	RT_CHECK(late <= 40);   // 50 s: a deadline crossing every 15 s or so, a few late frames each
	RT_CHECK(uneven <= 6);  // and one held VBLANK
}

// PI4: displays at whole multiples of 59.94 Hz lock (each VBLANK shown for that many refreshes),
// others do not; at 120 Hz the VBLANKs come every two refreshes.
RT_TEST(display_multiples) {
	using P = rt::boot::DisplayPacer;
	RT_CHECK(P::lockable_hz(60.0) && P::lockable_hz(59.94) && P::lockable_hz(120.0) && P::lockable_hz(119.88));
	RT_CHECK(P::lockable_hz(240.0));
	RT_CHECK(!P::lockable_hz(144.0) && !P::lockable_hz(75.0) && !P::lockable_hz(165.0) && !P::lockable_hz(100.0));
	RT_CHECK(!P::lockable_hz(0.0));
	RT_CHECK(P::refreshes_per_vblank(1.0 / 60.0) == 1 && P::refreshes_per_vblank(1.0 / 120.0) == 2);
	P p(0.002, 120.0, false);
	p.on_refresh(1.0 / 120.0);
	RT_CHECK(near(p.vblank_period(), 2.0 / 120.0, 1e-12));
	double t = 1.0;
	p.on_vblank(t);
	for (int n = 0; n < 100; ++n) {
		t += 0.004;  // a fast guest: each VBLANK waits to the next two refreshes
		const double w = p.on_vblank(t);
		RT_CHECK(near(w, 2.0 / 120.0 - 0.004, 1e-9));
		t += w;
	}
}

// PI4: a display that shows a frame at the refresh that latched it (an independent flip: L = T -
// phase) makes the expected count 1, and the pacer then holds the vsync()s before the deadline.
// As DXGI's flip model with sync interval 0, a newer frame latched at the same refresh replaces
// the older (never shown) instead of queueing behind it.
// Fix for a 120 Hz exclusive mode (measured: 54-57 VBLANK/s, 114 back-offs in 36 s):
// two refreshes per VBLANK, a frame's work after vsync() spread over 3-12 ms (more than a
// refresh), DXGI's flip model (a newer frame replaces one not yet shown; nothing queues). The
// latch count then varies by a refresh from frame to frame; that is no queue, so no VBLANK may be
// held for it: the VBLANKs keep the display's cadence (two refreshes each).
RT_TEST(display_two_refreshes_no_lost_vblanks) {
	const double T = 1.0 / 120.0, grid = 0.0021;
	rt::boot::DisplayPacer p(0.006, 120.0, true);
	p.set_queueing(false);
	p.on_refresh(T);
	double release = 1.0;
	uint32_t rng = 7;
	std::vector<std::pair<double, double>> pending;
	double first = 0, last = 0;
	for (int n = 0; n < 6000; ++n) {
		rng = rng * 1664525u + 1013904223u;
		const double submit = release + 0.0005;
		const double ready = submit + 0.003 + 0.009 * double(rng >> 8) / 16777216.0;
		const double v = grid + std::ceil((ready - grid) / T) * T;
		if (!pending.empty() && pending.back().second >= v - 1e-9) pending.back().second = 0;
		pending.emplace_back(submit, v);
		if (pending.size() > 3) {
			p.on_frame(pending.front().first, pending.front().second);
			pending.erase(pending.begin());
		}
		if (n == 3000) first = release;
		const double next = submit + p.on_vblank(submit);
		release = next;
		last = release;
	}
	const double mean = (last - first) / 3000.0;
	RT_CHECK(near(mean, 2 * T, 2 * T * 0.001));  // 59.94-60 VBLANK/s, not 57
	RT_CHECK(p.backoffs() == 0);
}

// Fix for a 60 Hz exclusive mode (measured: about 100 ms from vsync() to the display):
// the compositor's clock says 60.000 Hz, the display scans out at 59.952 and frames queue (FIFO).
// With set_trust_presents the presented times' period takes over and no queue grows: the late
// frames stay as few as on a true clock.
RT_TEST(display_wrong_clock_no_queue) {
	const double T = 1.0 / 59.952, Tclock = 1.0 / 60.0, grid = 0.00123, work = 0.003, deadline = 0.010;
	rt::boot::DisplayPacer p(0.002, 60.0, true);
	p.set_trust_presents(true);
	double last_shown = 0, release = 1.0;
	std::vector<std::pair<double, double>> pending;
	double sum_lat = 0;
	int n_lat = 0;
	for (int n = 0; n < 12000; ++n) {
		p.on_refresh(Tclock);
		const double submit = release + work;
		double v = grid + std::ceil((submit + 2 * T - deadline - grid) / T) * T;
		if (v <= last_shown + 1e-9) v = last_shown + T;  // FIFO: behind the frame before
		last_shown = v;
		pending.emplace_back(submit, v);
		if (pending.size() > 3) {
			p.on_frame(pending.front().first, pending.front().second);
			pending.erase(pending.begin());
		}
		if (n >= 9000) {
			sum_lat += v - submit;
			++n_lat;
		}
		release = submit + p.on_vblank(submit);
	}
	RT_CHECK(p.measured());
	RT_CHECK(near(p.period(), T, 1e-7));
	RT_CHECK(sum_lat / n_lat < 2 * T + 0.002);  // latched at the next refresh, shown at the one after
}

// PI4 fix: a FIFO display (an exclusive mode) and a frame now and then late by a refresh (the snow
// stage's GS thread at its limit): each late frame leaves a frame queued. Holding a VBLANK to drain
// it cost the game a frame each time (54-58 VBLANK/s); with set_drop_frames the presenter leaves one
// frame out instead: the VBLANKs keep 59.94-60 and the queue still drains.
RT_TEST(display_drop_not_hold) {
	const double T = 1.0 / 60.0, grid = 0.00123, deadline = 0.010;
	rt::boot::DisplayPacer p(0.002, 60.0, true);
	p.set_drop_frames(true);
	p.on_refresh(T);
	double last_shown = 0, release = 1.0, first = 0;
	bool skip = false;
	std::vector<std::pair<double, double>> pending;
	double sum_lat = 0;
	int n_lat = 0;
	for (int n = 0; n < 6000; ++n) {
		const double work = (n % 97 == 0) ? 0.016 : 0.003;  // a late frame every 1.6 s
		const double submit = release + work;
		double v = 0;
		if (!skip) {
			v = grid + std::ceil((submit + 2 * T - deadline - grid) / T) * T;
			if (v <= last_shown + 1e-9) v = last_shown + T;
			last_shown = v;
		}
		skip = false;
		pending.emplace_back(submit, v);
		if (pending.size() > 3) {
			p.on_frame(pending.front().first, pending.front().second);
			pending.erase(pending.begin());
		}
		if (n >= 3000 && v > 0) {
			sum_lat += v - submit;
			++n_lat;
		}
		if (n == 3000) first = release;
		release = submit - work + 0.003 + p.on_vblank(submit - work + 0.003);
		skip = p.take_drop();
	}
	const double mean_iv = (release - first) / 2999.0;
	RT_CHECK(mean_iv < T * 1.002);                   // no held VBLANKs
	RT_CHECK(sum_lat / n_lat < 2 * T + 0.004);        // no queue left standing
}

RT_TEST(display_flip_learns_short) {
	const double T = 1.0 / 60.0, grid = 0.0042, work = 0.003, deadline = 0.012;
	rt::boot::DisplayPacer p(0.002, 60.0, true);
	p.on_refresh(T);
	double release = 1.0;
	std::vector<std::pair<double, double>> pending;
	int late = 0;
	for (int n = 0; n < 6000; ++n) {
		const double submit = release + work;
		const double v = grid + std::ceil((submit + T - deadline - grid) / T) * T;
		if (!pending.empty() && std::fabs(pending.back().second - v) < 1e-9) pending.back().second = 0;
		pending.emplace_back(submit, v);
		if (pending.size() > 3) {
			p.on_frame(pending.front().first, pending.front().second);
			pending.erase(pending.begin());
		}
		if (n >= 3000 && v - submit > T - deadline + 0.5 * T) ++late;
		release = submit + p.on_vblank(submit);
	}
	RT_CHECK(p.expected_refreshes() == 1);
	RT_CHECK(late <= 60);
}

// A guest slower than the display never waits and never bursts: the timeline restarts at now.
RT_TEST(display_slow_guest_no_burst) {
	rt::boot::DisplayPacer p(0.002, 60.0, false);
	p.on_refresh(1.0 / 60.0);
	double t = 1.0;
	p.on_vblank(t);
	for (int n = 0; n < 50; ++n) {
		t += 0.025;  // 40 VBLANK/s
		RT_CHECK(p.on_vblank(t) == 0);
	}
	t += 0.001;  // fast again: the next VBLANK waits about a period, not zero (no burst)
	const double w = p.on_vblank(t);
	RT_CHECK(w > 0.010 && w < 0.024);
}

RT_TEST(rate_meter_windows) {
	RateMeter m(0.5);
	const double period = 1001.0 / 60000.0;
	double t = 0;
	m.on_vblank(t, false);
	bool closed = false;
	for (int n = 1; n <= 40 && !closed; ++n) {
		t += period;
		closed = m.on_vblank(t, (n & 1) == 0);  // a new frame every other VBLANK
	}
	RT_CHECK(closed);
	RT_CHECK(std::fabs(m.vblank_rate() - rt::boot::kNtscVblankHz) < 0.01);
	RT_CHECK(std::fabs(m.frame_rate() - rt::boot::kNtscVblankHz / 2) < 2.0);
}

// O3d (online): a few ms late restarts the timeline instead of a catch-up burst.
RT_TEST(host_max_behind_online) {
	const double period = 1001.0 / 60000.0;
	HostPacer p;
	p.set_max_behind(0.002);
	double t = 0;
	p.on_vblank(t);
	t += period + 0.005;  // a wait for the peer made this VBLANK 5 ms late
	RT_CHECK_EQ(p.on_vblank(t), 0.0);
	RT_CHECK_EQ(p.resyncs(), 1);
	const double w = p.on_vblank(t + 0.001);  // the next one is due a period after the late one
	RT_CHECK(w > period - 0.002 && w < period);
}

RT_TEST_MAIN()
