// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt-boot --combo-window N (TTT SCPS-56002 only): sets the game's "pressed together" window for
// two-button moves (LP+RP = square+triangle, LK+RK, ...) to N frames (the game: 2; N is a run-time
// argument, 1-255; with N = 2 rt-boot installs nothing).
//
// How the game does it (the decompiled code at 0x360000-; player structs at 0x875e40, stride 0xb8a0):
//   0x36d850 builds the player's buttons (+0x432 held, +0x436 newly pressed), 0x36db60 turns them
//     into the 1/2/4/8 masks +0x4b8 (held) and +0x4b6 (pressed);
//   0x369b68 calls `cancel_walk` 0x36a1e0(list, frame, player, other) with the current move's
//     cancel list (move +0xc; move pointer at player +0xc0, the move's frame at player +0xc4);
//   a cancel entry is 14 bytes: u16 command (button mask 1/2/4/8 for plain buttons; 0x8000 ends
//     the list, 0x8004 includes entry u16[3] of the shared table 0x479d60, 0x8005 is skipped),
//     u16 requirement, u16, u16 target move, u16 flags, u8 mask, u8 first frame, u8 last frame,
//     u8 the target move's starting frame. It is taken when first <= frame <= last.
// There is no separate simultaneous-press check: pressing LP starts the jab, and the jab's list
// holds "RP pressed in frames 1-2 -> LP+RP, starting at its frame 1" ahead of the 1,2 string's
// "RP pressed in frames 1-12 -> the second hit". So RP 0-2 VBLANKs after LP gives LP+RP and
// 3 or more gives 1,2 [V: runs with --trace-word over player 0].
//
// The override slot (rc-codegen --override 0x36a1e0) runs before the translated walker: it sets the
// last frame of every entry of that shape (plain-button command, frames 1-2, target starting at
// frame 1) in the list, and of the shared entries the list includes, to N (also below 2), then lets the walker
// run. The change stays in guest memory (the game then reads 1-N everywhere, also in 0x369b68's
// use of the taken entry); a reloaded character file is patched again on its first walk.
#pragma once

#include <cstdint>

#include "rt_host/host.h"
#include "rt_mem.h"

namespace rt::boot {

class ComboWindow {
public:
	static constexpr uint32_t kCancelWalk = 0x0036a1e0;  // cancel_walk(list, frame, player, other)
	static constexpr uint32_t kShared = 0x00479d60;      // shared cancel entries (command 0x8004)
	static constexpr uint32_t kEntry = 14;               // bytes per cancel entry
	static constexpr uint32_t kMaxEntries = 1024;        // bound on a walk (a list ends at 0x8000)
	static constexpr int kGameWindow = 2;                // the game's last frame for X+Y

	ComboWindow(rt::host::Host& h, int frames) : h_(h), frames_(frames) {}
	bool install() {
		return h_.set_override(kCancelWalk, [this](RcEe* c, uint32_t d) { return walk(c, d); });
	}
	uint64_t widened() const { return widened_; }  // entries whose window was set to N

private:
	// A "pressed together" entry: a plain button command, frames 1-2, target from its frame 1.
	static bool together(RtMem* m, uint32_t e) {
		const uint32_t cmd = uint32_t(rt_mem_read(m, e, 2));
		if (cmd & 0x8000u) return false;
		if ((cmd & 0x400fu) == 0 || (cmd & ~0x400fu) != 0) return false;
		return rt_mem_read(m, e + 11, 1) == 1 && rt_mem_read(m, e + 12, 1) == uint32_t(kGameWindow) &&
		       rt_mem_read(m, e + 13, 1) == 1;
	}
	int walk(RcEe* c, uint32_t) {
		widen(c);
		return 1;  // then the translated walker
	}

public:
	// The widening of one walk's list (also run by TurnSteps, which shares the slot).
	void widen(RcEe* c) {
		RtMem* m = h_.mem();
		const uint32_t list = uint32_t(c->gpr[4].lo);
		if (list == 0) return;
		uint32_t p = list;
		for (uint32_t n = 0; n < kMaxEntries; ++n, p += kEntry) {
			const uint32_t cmd = uint32_t(rt_mem_read(m, p, 2));
			if (cmd == 0x8000u) break;
			if (cmd == 0x8005u) continue;
			const uint32_t e = cmd == 0x8004u ? kShared + uint32_t(rt_mem_read(m, p + 6, 2)) * kEntry : p;
			if (!together(m, e)) continue;
			rt_mem_write(m, e + 12, 1, uint64_t(frames_));
			++widened_;
		}
	}

private:
	rt::host::Host& h_;
	int frames_;
	uint64_t widened_ = 0;
};

}  // namespace rt::boot
