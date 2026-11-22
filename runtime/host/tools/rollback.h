// SPDX-License-Identifier: GPL-3.0-or-later
//
// The rollback session's pieces that need no game:
//
//   InputQueue  the peer's inputs by frame: confirmed ones, and the value each simulated frame used
//               (a confirmed input, or the prediction "the peer's last confirmed input"). A confirmed
//               input that differs from the value a frame used marks that frame wrong: the first wrong
//               frame is where the rollback goes back to (take_wrong()). verified(): the frames below it
//               used the right inputs (their states are final).
//   Deferred    output that only confirmed frames may write (the --state-hash, --logic-hash and --record
//               lines): kept by frame, dropped from a rollback's frame on, written once verified.
//   window_for  the rollback window a machine affords in one 16.68 ms VBLANK: live frame D (with its
//               snapshot), the load L, and k re-run frames R (each with its snapshot).
//
// Thread rule: none here (the session holds its mutex around its queue).
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace rt::boot::rb {

constexpr uint64_t kNone = ~uint64_t(0);
// The deepest window. A wrong prediction can be confirmed between a frame's exchange and its
// snapshot, so a rollback taken at frame v's snapshot goes back up to window + 1 frames: the ring
// holds the snapshots of v - window - 1 .. v.
constexpr int kMaxWindow = 7;
constexpr size_t kRingSlots = size_t(kMaxWindow) + 2;

class InputQueue {
public:
	// Frames 0..n-1 are known and idle (input 0): the session's idle frames before its first exchange.
	void reset(size_t n) {
		in_.assign(n, 0);
		have_ = n;
		used_.clear();
		wrong_ = kNone;
	}
	// The peer's input for frame f arrived (repeats are ignored). True when it is new.
	bool put(uint64_t f, uint16_t v) {
		if (in_.size() <= f) in_.resize(size_t(f) + 1, -1);
		if (in_[size_t(f)] >= 0) return false;
		in_[size_t(f)] = v;
		if (f < used_.size() && used_[size_t(f)] >= 0 && uint16_t(used_[size_t(f)]) != v && f < wrong_) wrong_ = f;
		while (have_ < in_.size() && in_[size_t(have_)] >= 0) ++have_;
		return true;
	}
	bool known(uint64_t f) const { return f < in_.size() && in_[size_t(f)] >= 0; }
	// The value a frame gets now: the confirmed input, else the prediction (the last confirmed input).
	uint16_t value(uint64_t f) const {
		if (known(f)) return uint16_t(in_[size_t(f)]);
		return uint16_t((have_ ? uint16_t(in_[size_t(have_ - 1)]) : 0) ^ xor_);
	}
	// The sync test's forced mode: every prediction differs from the last confirmed input (by these bits).
	void set_predict_xor(uint16_t x) { xor_ = x; }
	// A simulated frame takes its input: remembered, so that a later confirmation can be checked.
	uint16_t use(uint64_t f) {
		const uint16_t v = value(f);
		if (used_.size() <= f) used_.resize(size_t(f) + 1, -1);
		used_[size_t(f)] = v;
		return v;
	}
	// Frames 0..have()-1 are confirmed.
	uint64_t have() const { return have_; }
	// The first frame that used a wrong prediction (kNone: none).
	uint64_t wrong() const { return wrong_; }
	// Frames below this used the right inputs: min(have, wrong).
	uint64_t verified() const { return std::min(have_, wrong_); }
	// The rollback starts: the first wrong frame (kNone: none) is returned and forgotten, with the
	// values the frames from it on used (they run again and use() again).
	uint64_t take_wrong() {
		const uint64_t w = wrong_;
		wrong_ = kNone;
		if (w != kNone)
			for (size_t k = size_t(w); k < used_.size(); ++k) used_[k] = -1;
		return w;
	}
	size_t size() const { return in_.size(); }
	int32_t raw(uint64_t f) const { return f < in_.size() ? in_[size_t(f)] : -1; }

private:
	std::vector<int32_t> in_;    // by frame; -1 unknown
	uint64_t have_ = 0;
	std::vector<int32_t> used_;  // by frame; -1 not used since the last rollback
	uint64_t wrong_ = kNone;
	uint16_t xor_ = 0;
};

// Lines that only a confirmed frame may write. A line of a state at frame f (a hash at f's VBLANK,
// before f's inputs) depends on the inputs below f (`before` = true); a line of f's inputs on those
// up to f (`before` = false).
class Deferred {
public:
	// A frame already written is not written again (a rollback to w runs w's hash line again: the same).
	void put(uint64_t f, std::string line) {
		if (f < next_) return;
		lines_[f] = std::move(line);
	}
	// A rollback re-runs the frames from w on.
	void drop_from(uint64_t w) {
		const uint64_t first = before_ ? w + 1 : w;
		lines_.erase(lines_.lower_bound(first), lines_.end());
	}
	// Writes (out(line)) every line whose frame is final when the frames below `verified` are.
	template <class F>
	void flush(uint64_t verified, F&& out) {
		auto it = lines_.begin();
		for (; it != lines_.end() && (before_ ? it->first <= verified : it->first < verified); ++it) {
			out(it->second);
			next_ = it->first + 1;
		}
		lines_.erase(lines_.begin(), it);
	}
	template <class F>
	void flush_all(F&& out) {
		for (auto& [f, l] : lines_) {
			out(l);
			next_ = f + 1;
		}
		lines_.clear();
	}
	explicit Deferred(bool before = true) : before_(before) {}
	size_t size() const { return lines_.size(); }

private:
	bool before_;
	std::map<uint64_t, std::string> lines_;
	uint64_t next_ = 0;  // frames below this are written
};

// The deepest rollback that still fits one VBLANK (D + L + k R <= 16.68 ms,
// D the live frame with its snapshot, R a re-run frame with its snapshot), 0-kMaxWindow; `margin_ms`
// is kept free. By default none (was 1.5 ms):
// a load does not drain the GS thread, the online pacer lets a VBLANK be 2 ms late without
// restarting its timeline, rollbacks come a few times a second with slack in the frames between, and the
// match measures the window again at its real settings (rt-boot RbCtl::measured), so a machine on the
// edge plays the larger window and drops it if its rounds show less room.
inline int window_for(double live_ms, double load_ms, double rerun_ms, double margin_ms = 0.0) {
	constexpr double kFrameMs = 1001.0 / 60.0;
	if (rerun_ms <= 0) return 0;
	const double left = kFrameMs - margin_ms - live_ms - load_ms;
	if (left <= 0) return 0;
	return std::clamp(int(left / rerun_ms), 0, kMaxWindow);
}

// The input delay of a rollback session's rounds: what lockstep needs, less the window, at least 1.
inline int rollback_delay(int lockstep_delay, int window) { return std::max(1, lockstep_delay - window); }

// The frames a peer's input needs to
// arrive, for a round trip of rtt_ms: ceil((rtt / 2 + margin) / 16.68), at least 1; the margin (8 ms, as the
// lobby's auto delay, lobby.h auto_delay) covers the jitter and the two machines' phase. Lockstep needs this
// many frames of input delay; a rollback session at delay 0 waits unless its window covers it, and its
// rollbacks reach back about this many frames (1-2 when it is 1).
inline int needed_frames(double rtt_ms, double margin_ms = 8.0) {
	constexpr double kFrameMs = 1001.0 / 60.0;
	if (rtt_ms < 0) return kMaxWindow + 1;
	int n = 1;
	while (n <= kMaxWindow && double(n) * kFrameMs < rtt_ms * 0.5 + margin_ms) ++n;
	return n;
}
// O5g: the lockstep delay "auto" asks for at a round trip of rtt_ms (lobby.h auto_delay's rule, 1-8).
inline int auto_lockstep(double rtt_ms, int adjust) { return std::clamp(needed_frames(rtt_ms) + adjust, 1, 8); }
// O5g: the rounds' input delay. Delay 0 (the local input used at once, as in single play; the peer's input
// of the current frame always predicted) when: both peers allow it (`delay0_ok`: O5g on both sides), the
// session's window is at least 1, the lockstep delay agreed at START is 1 (the lobby's auto delay on a link
// under 17.4 ms of round trip with no +1 adjustment, or a fixed delay of 1), and this side's own round trip
// estimate in the session says one frame is enough (needed_frames(rtt_est_ms) <= 1: RTT <= 17.3 ms, so the
// rollbacks stay at a depth of 1-2 frames). Else O5c's max(1, lockstep - window).
inline int round_delay(int lockstep_delay, int window, double rtt_est_ms, bool delay0_ok) {
	if (delay0_ok && window >= 1 && lockstep_delay <= 1 && rtt_est_ms >= 0 && needed_frames(rtt_est_ms) <= 1) return 0;
	return rollback_delay(lockstep_delay, window);
}

// O5g: a side's affordance (the window it can play) as the session carries it: a change takes effect at an
// agreed frame (`from`, a second after the change: both sides know it long before), so both apply it at the
// same VBLANK.
struct Afford {
	int old = 0, now = 0;
	uint64_t from = 0;
	int at(uint64_t vb) const { return vb >= from ? now : old; }
	void set(int w, uint64_t f) {
		old = now;
		now = w;
		from = f;
	}
};

// O5d: the window this machine affords, measured before the first match: `rt-boot --make-vs-snapshot FILE`
// plays on from the VS-select file's point into a CPU round and rolls back there (a load and two re-run
// frames every three frames), then writes FILE.window; the lobby offers its window at the first HELLO.
// Text, "key value" lines; used only by the build and profile that wrote it.
// O5g: the file names the machine that measured it (rt::os::machine_id(): a copied file is another
// machine's and is not used) and keeps the snapshot's cost apart (save_ms, inside live_ms), so that a match
// at window 0 (no snapshots) can still tell what a window would cost (afford()).
struct WindowFile {
	uint64_t build = 0, profile = 0;
	int window = -1;
	double live_ms = 0, load_ms = 0, rerun_ms = 0;  // the live round frame, a load, a re-run frame (with snapshots)
	uint64_t frames = 0, rollbacks = 0;
	std::string machine;  // O5g
	double save_ms = 0;   // O5g: a round frame's snapshot (inside live_ms); 0: not measured
};
inline bool write_window_file(const std::string& path, const WindowFile& w) {
	std::FILE* f = std::fopen(path.c_str(), "w");
	if (!f) return false;
	std::fprintf(f,
	             "rt-boot-window 1\nbuild %016llx\nprofile %016llx\nwindow %d\nlive_ms %.3f\nload_ms %.3f\nrerun_ms %.3f\n"
	             "frames %llu\nrollbacks %llu\nsave_ms %.3f\nmachine %s\n",
	             (unsigned long long)w.build, (unsigned long long)w.profile, w.window, w.live_ms, w.load_ms, w.rerun_ms,
	             (unsigned long long)w.frames, (unsigned long long)w.rollbacks, w.save_ms,
	             w.machine.empty() ? "?" : w.machine.c_str());
	return std::fclose(f) == 0;
}
// False (and why) when the file is missing, malformed or another build's, profile's or (O5g) machine's
// (`machine` empty: not checked).
inline bool read_window_file(const std::string& path, uint64_t build, uint64_t profile, const std::string& machine,
                             WindowFile* out, std::string* why) {
	std::FILE* f = std::fopen(path.c_str(), "r");
	if (!f) {
		*why = "no file";
		return false;
	}
	WindowFile w;
	char line[160];
	bool magic = false;
	while (std::fgets(line, sizeof line, f)) {
		char key[32] = {0};
		char val[64] = {0};
		if (std::sscanf(line, "%31s %63s", key, val) != 2) continue;
		const std::string k = key;
		if (k == "rt-boot-window") magic = std::string(val) == "1";
		else if (k == "build") w.build = std::strtoull(val, nullptr, 16);
		else if (k == "profile") w.profile = std::strtoull(val, nullptr, 16);
		else if (k == "window") w.window = std::atoi(val);
		else if (k == "live_ms") w.live_ms = std::atof(val);
		else if (k == "load_ms") w.load_ms = std::atof(val);
		else if (k == "rerun_ms") w.rerun_ms = std::atof(val);
		else if (k == "frames") w.frames = std::strtoull(val, nullptr, 10);
		else if (k == "rollbacks") w.rollbacks = std::strtoull(val, nullptr, 10);
		else if (k == "save_ms") w.save_ms = std::atof(val);
		else if (k == "machine") w.machine = val;
	}
	std::fclose(f);
	if (!magic || w.window < 0 || w.window > kMaxWindow) {
		*why = "not a window file";
		return false;
	}
	if (w.build != build || w.profile != profile) {
		*why = "another build or profile";
		return false;
	}
	if (!machine.empty() && w.machine != machine) {
		*why = "measured on another machine (" + (w.machine.empty() ? std::string("unknown") : w.machine) + ", this is " +
		       machine + ")";
		return false;
	}
	*out = w;
	return true;
}

}  // namespace rt::boot::rb
