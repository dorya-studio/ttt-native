// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt-boot's PC input collection (runtime/host/README.md "rt-boot input"): the keyboard and the
// game controllers as pad 1, from SDL's events between the game's pad reads.
//
//   - The state the game reads is the devices' state at the read (as before), plus every button
//     (not a direction) that went down since the previous read: a press and release that both
//     fall between two reads is held for that one read, so the game sees it (Tekken 6's native
//     input does the same with its 1 ms polling). Directions are taken as they are at the read.
//   - The left stick: 8-way, by angle (45-degree sectors centred on the 8 directions, so a
//     diagonal covers 22.5 degrees either side of 45), outside a radial dead zone (half the
//     stick's travel).
//   - The chord window (`Collector::chord_ms`, `--input-chord-ms`): a button and a change from
//     down to a down diagonal within the window reach the same read (f,n,d,df+2; below).
//
// Pure logic on states and times the caller passes (no SDL), so the tests drive it with synthetic
// events (test_pc_input.cpp). All of it is before the pad word: the game, the records, replays and
// online peers see pad words only.
#pragma once

#include <cmath>
#include <cstdint>
#include <utility>
#include <vector>

namespace rt::boot::pcin {

// rt::pad::Button's direction bits (kUp 0x10, kRight 0x20, kDown 0x40, kLeft 0x80).
constexpr uint16_t kDirs = 0x00f0u;
constexpr uint16_t kUp = 0x0010u, kRight = 0x0020u, kDown = 0x0040u, kLeft = 0x0080u;

// The stick's radial dead zone, as a fraction of full travel (SDL axes: -32768..32767).
constexpr double kStickDead = 0.5;

// rt-boot's chord window by default (ms; `--input-chord-ms`, RT_BOOT_INPUT_CHORD_MS): one 60 Hz
// frame. (The Collector's own default is off.)
constexpr uint32_t kChordDefaultMs = 17;

// The left stick (SDL axis values; y grows downwards) as direction bits: none inside the dead
// zone, else the one or two directions of the 45-degree sector the angle falls in.
inline uint16_t stick_dirs(int x, int y, double dead = kStickDead) {
	const double fx = double(x) / 32767.0, fy = -double(y) / 32767.0;  // fy: up is positive
	if (fx * fx + fy * fy < dead * dead) return 0;
	constexpr double kPi = 3.14159265358979323846;
	double a = std::atan2(fy, fx) * 180.0 / kPi;  // -180..180, 0 = right, 90 = up
	if (a < 0) a += 360.0;
	const int sector = int(std::floor((a + 22.5) / 45.0)) & 7;  // 0 = right, 1 = up-right, ...
	static constexpr uint16_t kSector[8] = {kRight,        uint16_t(kUp | kRight), kUp,  uint16_t(kUp | kLeft),
	                                        kLeft,         uint16_t(kDown | kLeft), kDown, uint16_t(kDown | kRight)};
	return kSector[sector];
}

// Down alone (no horizontal, not up): where a down-to-diagonal chord starts.
inline bool down_only(uint16_t s) { return (s & kDirs) == kDown; }
// From down alone to down plus one horizontal (down-forward or down-back, either facing).
inline bool down_to_diagonal(uint16_t from, uint16_t to) {
	return down_only(from) && (to & (kUp | kDown)) == kDown && ((to & kLeft) != 0) != ((to & kRight) != 0);
}

// The devices' combined state from their events (the caller computes it after each event), the
// buttons pressed since the last delivery the game read, and an optional transition log.
//
// The chord window (`chord_ms` > 0; 0 = off): a button and the change from
// down to a down diagonal (down-forward or down-back) that come within `chord_ms` of each other,
// in either order, reach the same read. TTT's EWGF wants 2 at the read where df first appears;
// with the window a df and a 2 pressed within `chord_ms` of each
// other meet even when a frame boundary falls between them.
//   - Late button: the diagonal, entered less than `chord_ms` before the read with no button
//     pressed since it nor since the previous read, waits one read (down is delivered once more, so down is never skipped); the
//     next read has the diagonal with whatever was pressed meanwhile. A deferred diagonal released
//     before the next read is still delivered there (it was there at the read it waited at).
//   - Early button: a button pressed while the direction is down alone (entered at most
//     kChordFresh ms before it), less than `chord_ms` before the read, with no direction change
//     since, waits one read; then it is delivered, held or not.
// Every other input is delivered as before: other directions and changes, buttons on any other
// direction, and everything once the window has passed. Each case delays the input it holds by one
// read at most.
class Collector {
public:
	// A VBLANK with the read hook but no read for this many VBLANKs (a loading screen): a held tap
	// is let go at the VBLANK poll instead of waiting for a read.
	static constexpr uint64_t kStaleVblanks = 3;
	// The early-button case: down was entered at most this long (ms) before the button.
	static constexpr uint32_t kChordFresh = 60;

	// The chord window in ms (0: off).
	uint32_t chord_ms = 0;

	// The devices' state after an event at `ms` (SDL's event time, ms).
	void on_state(uint32_t ms, uint16_t s) {
		if (s == ev_) return;
		const uint16_t pressed = uint16_t(s & ~ev_ & ~kDirs);
		if ((s ^ ev_) & kDirs) {
			dir_before_ = uint16_t(ev_ & kDirs);
			dir_ms_ = ms;
			dir_seen_ = true;
			pressed_since_dir_ = false;
			early_ = 0;  // a button before this change reaches this read with it anyway
		}
		if (pressed) {
			pressed_since_dir_ = true;
			if (down_only(s) && dir_seen_ && ms - dir_ms_ < kChordFresh) {
				if (!early_) early_ms_ = ms;
				early_ = uint16_t(early_ | pressed);
			}
		}
		pending_ = uint16_t(pending_ | pressed);
		ev_ = s;
		if (log) trans_.push_back({ms, s});
	}
	// After the events were pumped: the state read from the devices (SDL's own tables). Events
	// lost to a focus change (keys released elsewhere) are corrected here without a press.
	void resync(uint16_t s) {
		if ((s ^ ev_) & kDirs) dir_seen_ = false;  // a correction is not a chord's change
		ev_ = s;
	}
	uint16_t state() const { return ev_; }
	// Forget the taps not yet delivered (the window's input went elsewhere: the lobby's screens).
	void drop_taps() {
		pending_ = 0;
		early_ = 0;
		held_ = 0;
		owed_ = false;
	}
	uint16_t pending() const { return pending_; }

	// The poll at a VBLANK checkpoint: the state to hand the guest. `read_hook`: the game's pad
	// reads are hooked (at_read follows); without it, this poll is the read (commits). `now_ms`:
	// the poll's time on the events' clock (SDL_GetTicks; the chord window's only use of time).
	uint16_t at_vblank(uint16_t cur, uint64_t vb, bool read_hook, uint32_t now_ms = 0) {
		const Out o = decide(cur, now_ms);
		if (!read_hook || !read_seen_ || vb >= last_read_vb_ + kStaleVblanks) commit(o);
		return o.state;
	}
	// The poll right before the game's read: the state it reads; the held taps are delivered.
	uint16_t at_read(uint16_t cur, uint64_t vb, uint32_t now_ms = 0) {
		const Out o = decide(cur, now_ms);
		read_seen_ = true;
		last_read_vb_ = vb;
		commit(o);
		return o.state;
	}
	// The transitions (SDL ms, state) since the last call (with `log` on).
	std::vector<std::pair<uint32_t, uint16_t>> take_transitions() {
		std::vector<std::pair<uint32_t, uint16_t>> t;
		t.swap(trans_);
		return t;
	}
	bool log = false;
	// The chord window's work so far: deliveries at which a diagonal waited, at which buttons waited.
	uint64_t chord_dirs = 0, chord_buttons = 0;

private:
	struct Out {
		uint16_t state = 0, dir = 0, hold = 0, owed_dir = 0;
		bool owed = false;
	};
	Out decide(uint16_t cur, uint32_t now) const {
		Out o;
		uint16_t d = uint16_t(cur & kDirs);
		uint16_t b = uint16_t((cur | pending_ | held_) & ~kDirs);
		if (owed_) {
			d = owed_dir_;  // the diagonal that waited at the previous delivery
		} else if (chord_ms && dir_seen_ && d != out_dir_ && dir_before_ == out_dir_ && down_to_diagonal(dir_before_, d) &&
		           !pressed_since_dir_ && !pending_ && !held_ && now - dir_ms_ < chord_ms) {
			// (a button pressed since the last delivery, before the change or after it, reaches
			// this read with the diagonal: nothing waits)
			o.owed = true;
			o.owed_dir = d;
			d = dir_before_;
		}
		if (chord_ms && !o.owed && early_ && down_only(d) && (cur & kDirs) == d && now - early_ms_ < chord_ms) {
			o.hold = uint16_t(early_ & ~held_);
			b = uint16_t(b & ~o.hold);
		}
		o.dir = d;
		o.state = uint16_t(d | b);
		return o;
	}
	void commit(const Out& o) {
		pending_ = 0;
		early_ = 0;
		held_ = o.hold;
		owed_ = o.owed;
		owed_dir_ = o.owed_dir;
		out_dir_ = o.dir;
		if (o.owed) ++chord_dirs;
		if (o.hold) ++chord_buttons;
	}
	uint16_t ev_ = 0, pending_ = 0;
	bool read_seen_ = false;
	uint64_t last_read_vb_ = 0;
	// The chord window: the latest direction change (the direction before it, its time, whether a
	// button went down since), the buttons pressed on a fresh down since the last delivery (and the
	// first one's time), the buttons waiting for the next delivery, the diagonal waiting for it, and
	// the direction last delivered.
	uint16_t dir_before_ = 0, early_ = 0, held_ = 0, owed_dir_ = 0, out_dir_ = 0;
	uint32_t dir_ms_ = 0, early_ms_ = 0;
	bool dir_seen_ = false, pressed_since_dir_ = false, owed_ = false;
	std::vector<std::pair<uint32_t, uint16_t>> trans_;
};

}  // namespace rt::boot::pcin
