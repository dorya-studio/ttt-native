// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt-boot's frame pacing and frame-rate meter (runtime/host/README.md "rt-boot pacing"). Pure
// arithmetic on a clock the caller reads, so the tests drive it with a synthetic clock.
//
// Two clocks pace the guest's VBLANK timeline:
// - the host clock (steady_clock seconds): VBLANK n is due at base + n / rate. Ahead, the caller
//   sleeps the returned time; behind by more than `max_behind`, the timeline restarts at now
//   (no burst to catch up, never a wait); behind by less, no wait (it catches up).
// - the audio device: the SPU2 output queues one VBLANK of samples per VBLANK, and the device
//   plays them at its own rate, so the queue length is the guest's lead over real time. Above
//   `target` queued frames the caller sleeps until the queue is down to it; below, no wait.
//   The device takes its samples in whole buffers (SDL: 1024 frames, 21.3 ms), so the queue
//   length is a saw tooth and VBLANKs paced by it come in bursts: two in one display refresh,
//   none in the next (a visible judder).
// - both (AudioLockedPacer, --window's default with live audio): the host clock's even timeline,
//   moved by a tiny amount per VBLANK toward the audio queue's lead averaged over about a
//   second, so the guest follows the device's clock over seconds without the buffers' bursts.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace rt::boot {

// NTSC field rate: 60000 / 1001 Hz [T]; the SPU2 output already renders 48000 * 1001 / 60000
// sample frames per VBLANK (rt_boot.cpp audio_vblank).
constexpr double kNtscVblankHz = 60000.0 / 1001.0;

class HostPacer {
public:
	explicit HostPacer(double hz = kNtscVblankHz, double max_behind_s = 0.1) : period_(1.0 / hz), max_behind_(max_behind_s) {}

	// At each VBLANK, with the clock's time: the seconds to sleep before the guest goes on.
	double on_vblank(double now) {
		if (!started_) {
			started_ = true;
			base_ = now;
			n_ = 0;
			return 0;
		}
		++n_;
		const double due = base_ + double(n_) * period_;
		if (now < due) {
			++waits_;
			return due - now;
		}
		if (now - due > max_behind_) {  // behind: restart the timeline here
			base_ = now;
			n_ = 0;
			++resyncs_;
		}
		return 0;
	}
	uint64_t waits() const { return waits_; }
	uint64_t resyncs() const { return resyncs_; }
	// Moves the timeline: positive delays the VBLANKs still due.
	void shift(double s) { base_ += s; }
	// How late the timeline may fall before it restarts (online play, O3d: a few ms, so that a wait
	// for the peer that made this side late restarts the timeline instead of a catch-up burst).
	void set_max_behind(double s) { max_behind_ = s; }

private:
	double period_, max_behind_;
	double base_ = 0;
	uint64_t n_ = 0, waits_ = 0, resyncs_ = 0;
	bool started_ = false;
};

// The audio clock: `queued` sample frames still in the device queue, `target` the lead to keep,
// `rate` the device's sample rate. Returns the seconds to sleep (0 when at or below target).
inline double audio_wait(uint64_t queued, uint64_t target, uint32_t rate) {
	return queued > target ? double(queued - target) / double(rate) : 0.0;
}

// The host timeline locked to the audio device (see the top). `lead` is the queue's lead over
// its target in seconds (queued - target, negative when short); the timeline moves by `gain`
// times its average (an exponential mean over `1 / smooth` VBLANKs) per VBLANK, at most
// `max_step` seconds: 0.1 ms per 16.7 ms period changes the rate by 0.6 % at most, below what a
// player sees or hears, and absorbs device clocks far off the host's.
class AudioLockedPacer {
public:
	explicit AudioLockedPacer(double hz = kNtscVblankHz, double smooth = 1.0 / 64, double gain = 0.02,
	                          double max_step = 1e-4)
	    : host_(hz, 0.1), smooth_(smooth), gain_(gain), max_step_(max_step) {}
	double on_vblank(double now, double lead) {
		mean_ = primed_ ? mean_ + (lead - mean_) * smooth_ : lead;
		primed_ = true;
		double step = mean_ * gain_;
		step = step > max_step_ ? max_step_ : (step < -max_step_ ? -max_step_ : step);
		host_.shift(step);
		return host_.on_vblank(now);
	}
	uint64_t waits() const { return host_.waits(); }
	uint64_t resyncs() const { return host_.resyncs(); }
	double mean_lead() const { return mean_; }
	void shift(double s) { host_.shift(s); }
	void set_max_behind(double s) { host_.set_max_behind(s); }

private:
	HostPacer host_;
	double smooth_, gain_, max_step_;
	double mean_ = 0;
	bool primed_ = false;
};

// The display's refresh as the clock (--pace display; a window presenting on the refresh). The
// guest's VBLANKs come at the display's period (display_clock.h's refresh period, or else the
// frames' presented times), at a phase set by where each frame's vsync() falls between two
// refreshes (on_frame: its vsync() time and its presented time, a refresh). A display-synced
// present is latched at a refresh and shown later, and its way to the display (presented minus
// vsync(), L) is a saw tooth over that phase: shortest for a frame just before a latch deadline,
// a refresh longer just after it (measured on the 60 Hz iMac, 4x and native: L from 23 ms at
// 9 ms after a refresh to 40 ms just past 10 ms). The pacer holds the vsync()s at a target phase
// (moved by `gain` of the error per frame, at most `max_step` per VBLANK) that creeps later
// while L stays short and backs off by kBackoff when L jumps by half a refresh or more: the
// frames come just before the deadline, a jump only every half a minute or so.
// Behind its timeline by more than `max_behind` (a slow stretch), the timeline restarts at now:
// no catch-up burst (which would queue frames for the display). The audio then runs at the
// display's rate (rt-boot stretches it by a sample now and then).
// PI4: a display at a whole multiple of about 60 Hz (120, 240 Hz) shows each VBLANK for that many
// refreshes (`refreshes_per_vblank`); one that is not (75, 144, 165 Hz) cannot be locked to
// (lockable() false: rt-boot then paces on the locked clock). The expected refresh count from
// vsync() to the display starts at kShort (a composited window: latched, then shown a refresh
// later) and drops to 1 when 30 frames came sooner (an independent flip shows at the latch).
class DisplayPacer {
public:
	// `phase`: the target's start (s after a refresh); `hz`: the display's nominal refresh rate
	// (until the clock or the presents give the period); `adapt`: creep and back off.
	explicit DisplayPacer(double phase = 0.006, double hz = 60.0, bool adapt = true, double gain = 0.1,
	                      double max_step = 0.001, double max_behind = 0.002)
	    : period_(1.0 / hz), target_(phase), gain_(gain), max_step_(max_step), max_behind_(max_behind),
	      adapt_(adapt) {}
	// Whether frames queue for the display (Metal's display-synced drawables: true, the default) or
	// a newer one replaces one not yet shown (DXGI's flip model with sync interval 0): a late run
	// then backs the phase off without holding a VBLANK.
	void set_queueing(bool q) { queueing_ = q; }
	// PI4 fix: a presenter that can leave one frame out (D3D11): a late run then asks for that
	// (take_drop) instead of holding a VBLANK, so the queued frame leaves without slowing the game.
	void set_drop_frames(bool on) { drop_frames_ = on; }
	bool take_drop() {
		const bool d = drop_;
		drop_ = false;
		return d;
	}
	// The display's own clock: its refresh period. Once given, presented times no longer set it.
	void on_refresh(double period) {
		clock_ = true;
		if (!measured_) period_ = period;
	}
	// PI4 fix: the presented times' period wins over the clock's once measured over 600 refreshes
	// (Windows' compositor reports 60.000 Hz for an exclusive mode that scans out at 59.952: the
	// guest then ran 0.08 % ahead of the display and a queue of frames built up, about 100 ms).
	void set_trust_presents(bool on) { trust_presents_ = on; }
	bool measured() const { return measured_; }
	// The refreshes that show one VBLANK (59.94 Hz) on a display of `period` (s; at least 1).
	static int refreshes_per_vblank(double period) {
		if (!(period > 0)) return 1;
		return std::max(1, int(std::floor(kVblank / period + 0.5)));
	}
	// Whether the VBLANKs can run at a whole number of refreshes within 0.6 % of 59.94 Hz.
	static bool lockable(double period) {
		if (!(period > 0)) return false;
		const double v = period * refreshes_per_vblank(period);
		return std::fabs(v - kVblank) <= 0.006 * kVblank;
	}
	static bool lockable_hz(double hz) { return hz > 0 && lockable(1.0 / hz); }
	// The guest's VBLANK period on this display: a whole number of refreshes.
	double vblank_period() const { return period_ * refreshes_per_vblank(period_); }
	// A frame's vsync() and presented times (s; presented 0: never shown), in VBLANK order.
	void on_frame(double submit, double presented) {
		if (presented <= 0 || presented <= submit) return;
		period_from(presented);
		const double latency = presented - submit;
		// The phase of vsync() after the refresh before it (the grid is the presented times).
		double ph = std::fmod(submit - presented, period_);
		if (ph < 0) ph += period_;
		double e = ph - target_;
		e -= std::floor(e / period_ + 0.5) * period_;  // [-T/2, T/2): > 0 later than the target
		shift_ -= e * gain_;
		last_error_ = e;
		// The refreshes from the one before vsync() to the one that showed the frame: kShort when
		// it was latched at the next refresh, one more past the latch's deadline, more when it
		// waited behind other frames (a queue: then the next VBLANK is held a period, which takes a
		// frame out; holds that shorten nothing make the expected count one more).
		const int k = int(std::floor((latency + ph) / period_ + 0.5));
		last_k_ = k;
		// PI4 fix: with more than one refresh per VBLANK a frame latched a refresh later is still
		// inside its VBLANK (no queue, nothing to hold) and the phase within one refresh does not
		// choose the refresh that latches (the presenter keeps the cadence: DXGI sync interval n),
		// so the phase stays where it is.
		if (!adapt_ || refreshes_per_vblank(period_) > 1) return;
		// Sooner than expected 30 times (an independent flip): expect that count from now on.
		if (k >= 1 && k < short_ && ++soon_ >= 30) {
			short_ = k;
			soon_ = 0;
		}
		// Late: past the latch's deadline, or behind a queued frame (a miss leaves one too: each
		// frame after it waits a refresh more). Both show as one refresh more; a late run backs the
		// phase off and holds the next VBLANK a period, which takes the queued frame out. More
		// than 30 holds in 600 frames (they shorten nothing) make the expected count one more.
		const bool late = k > short_;
		late_bits_ = (late_bits_ << 1 | (late ? 1u : 0u)) & 0x3FFu;
		if (settle_ > 0) --settle_;
		if (hold_ > 0) --hold_;
		if (++window_ == 600) window_ = window_drains_ = 0;
		if (late) {
			if (__builtin_popcount(late_bits_) >= 3 && settle_ == 0) {  // 3 of the last 10
				if (++window_drains_ > 30) {
					++short_;
					window_drains_ = 0;
				}
				target_ = std::fmod(target_ - kBackoff + period_, period_);
				if (drop_frames_) drop_ = queueing_;
				else drain_ = queueing_;  // (a presenter that replaces frames has no queue to drain)
				++backoffs_;
				late_bits_ = 0;
				settle_ = 10;  // the records come a few VBLANKs late
				hold_ = kHold;
			}
			return;
		}
		if (hold_ == 0) target_ = std::fmod(target_ + kCreep, period_);
	}
	// At each VBLANK: the seconds to sleep before the guest goes on.
	double on_vblank(double now) {
		if (!started_) {
			started_ = true;
			next_ = now;
			return 0;
		}
		const double step = vblank_period();
		next_ += step;
		if (drain_) {
			drain_ = false;
			next_ += step;
		}
		const double s = std::clamp(shift_, -max_step_, max_step_);
		next_ += s;
		shift_ -= s;
		if (now < next_) {
			++waits_;
			return next_ - now;
		}
		if (now - next_ > max_behind_) {
			next_ = now;
			shift_ = 0;
			++resyncs_;
		}
		return 0;
	}
	// Moves the timeline (a wait elsewhere: positive delays the VBLANKs still due).
	void shift(double s) { next_ += s; }
	double period() const { return period_; }
	double target() const { return target_; }
	double last_error() const { return last_error_; }
	uint64_t waits() const { return waits_; }
	uint64_t resyncs() const { return resyncs_; }
	uint64_t backoffs() const { return backoffs_; }
	int refreshes() const { return last_k_; }
	int expected_refreshes() const { return short_; }
	// A display-synced present latched at the refresh after its vsync() is shown at the one after.
	static constexpr int kShort = 2;

	// The target's steps: 2 us later per frame on time (0.12 ms a second), 4 ms earlier after a
	// late run, then 300 frames (5 s) without creeping: a deadline crossing every 30 s or so.
	static constexpr double kCreep = 2e-6, kBackoff = 0.004;
	static constexpr double kVblank = 1001.0 / 60000.0;  // NTSC's VBLANK period
	static constexpr int kHold = 300;

private:
	// Without the clock: the period over a long baseline of presented times (the distance to the
	// first over the whole refreshes in it; within 0.1 % the count is right for 500 refreshes).
	// With the clock and set_trust_presents: the same over at least 600 refreshes, then it is the
	// period from there on.
	void period_from(double t) {
		if ((clock_ && !trust_presents_) || t <= last_present_) return;
		last_present_ = t;
		if (base_ <= 0) {
			base_ = t;
			if (!(est_ > 0)) est_ = period_;
			return;
		}
		const double d = t - base_;
		const double k = std::floor(d / est_ + 0.5);
		if (std::fabs(d - k * est_) >= 0.002) {
			base_ = t;
		} else if (k >= 16) {
			est_ = d / k;
			if (!clock_) period_ = est_;
			else if (k >= 600) {
				period_ = est_;
				measured_ = true;
			}
		}
	}
	double period_, target_, gain_, max_step_, max_behind_;
	bool adapt_;
	double last_present_ = 0, base_ = 0, est_ = 0, next_ = 0, shift_ = 0, last_error_ = 0;
	uint32_t late_bits_ = 0;
	int hold_ = 0, settle_ = 0, short_ = kShort, last_k_ = 0, window_ = 0, window_drains_ = 0, soon_ = 0;
	bool drain_ = false, queueing_ = true, drop_frames_ = false, drop_ = false;
	uint64_t waits_ = 0, resyncs_ = 0, backoffs_ = 0;
	bool started_ = false, clock_ = false, trust_presents_ = false, measured_ = false;
};

// The window title's meter: VBLANKs per second and guest frames per second (VBLANKs at which
// the game set a new display buffer) over windows of at least `window_s` seconds.
class RateMeter {
public:
	explicit RateMeter(double window_s = 0.5) : window_(window_s) {}
	// Returns true when a new window closed; vblank_rate()/frame_rate() then hold it.
	bool on_vblank(double now, bool new_frame) {
		if (!started_) {
			started_ = true;
			t0_ = now;
			vb_ = fr_ = 0;
			return false;
		}
		++vb_;
		if (new_frame) ++fr_;
		const double dt = now - t0_;
		if (dt < window_) return false;
		vbps_ = double(vb_) / dt;
		fps_ = double(fr_) / dt;
		t0_ = now;
		vb_ = fr_ = 0;
		return true;
	}
	double vblank_rate() const { return vbps_; }
	double frame_rate() const { return fps_; }

private:
	double window_;
	double t0_ = 0, vbps_ = 0, fps_ = 0;
	uint64_t vb_ = 0, fr_ = 0;
	bool started_ = false;
};

}  // namespace rt::boot
