// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt-boot --fight-input-early (also --input-delay-off; TTT SCPS-56002 only): a fight takes each pad
// read one VBLANK sooner.
//
// How the game does it [V the decompiled code; the names in brackets are adanft/TekkenTagDecomp's, US build]:
//   main 0x357e08, once per VBLANK: the render phase, then pad_task 0x399858 (scePadRead -> the port
//     records 0x8b9490) and 0x358bc8 (the buttons mapped to the game's actions -> the per-side words
//     0x5f2440 / 0x5f2448), then the scene; a fight calls Battle_UpdateFrame 0x36ead8
//     [Battle_UpdateFrame 0x36d860] once per VBLANK;
//   its simulation branch steps the moves first (0x373f38 [Battle_StepMoves]), samples the
//     skeletons (0x372f70), resolves hits and damage, and only at its end takes this VBLANK's input
//     (call it Y): 0x36d690 [Fighter_UpdateInput 0x36c4c0] for both fighters (0x36d850 reads
//     0x5f2440, or the CPU 0x3829c8; pushes the 60-entry history +0x438), then 0x373ec8
//     [func_00372A10] chooses each fighter's next move from it (cancel_walk 0x36a1e0). The move so
//     chosen is stepped by the next VBLANK's Battle_StepMoves. So a move's first frame is in the
//     logic of VBLANK read + 1, one VBLANK later than a menu's response, and shows at read + 4
//     (the main menu: read + 3). There is no input queue: no input[n - k] is read anywhere.
//
// The option moves Y from the end of Battle_UpdateFrame at VBLANK n to the start of its call at
// VBLANK n + 1, after that VBLANK's pad read: Y consumes pad n + 1 instead of pad n, and the move it
// chooses is stepped in the same call. With X the rest of the call, the game's sequence of steps on
// the fighters stays ... X, Y, X, Y ...; only Y's pad is one VBLANK newer: the same game with the
// fighters' input stream one VBLANK sooner. Guest state changes (sim_profile key
// "fight_input_early"); what else moves:
//   - the rest of the main loop between the two places (the tail 0x3dfbd8 / 0x374390 of
//     Battle_UpdateFrame, the sound flush, the render phase, the next pad task) runs before Y
//     instead of after it;
//   - the CPU fighter's input (0x3829c8, in Y) is computed after the next VBLANK's RNG reseed: the
//     CPU's random choices differ (the same rules);
//   - a Y pending at a VBLANK that does not call Battle_UpdateFrame (the fight's last frame before
//     a scene change) is dropped (counted).
// The inline +0xc6 = +0xc4 between the two calls stays in place (+0xc4 does not change in between).
// Calls of 0x36d690 / 0x373ec8 from elsewhere (0x3b90d0) run as before. The pending step is host
// state (not in a machine snapshot): offline only.
#pragma once

#include <cstdint>
#include <cstdio>

#include "rt_host/host.h"
#include "rt_mem.h"

namespace rt::boot {

class FightInputEarly {
public:
	static constexpr uint32_t kUpdateFrame = 0x0036ead8;  // Battle_UpdateFrame (1408 bytes)
	static constexpr uint32_t kUpdateFrameEnd = kUpdateFrame + 1408;
	static constexpr uint32_t kUpdateInput = 0x0036d690;  // Fighter_UpdateInput(fighter)
	static constexpr uint32_t kStartNext = 0x00373ec8;    // both fighters' next moves (f0, f1)
	static constexpr uint32_t kFrameCounter = 0x005f2418; // the main loop's frame counter

	explicit FightInputEarly(rt::host::Host& h) : h_(h) {}

	bool install() {
		const bool a = h_.set_override(kUpdateFrame, [this](RcEe* c, uint32_t d) { return frame(c, d); });
		const bool b = h_.set_override(kUpdateInput, [this](RcEe* c, uint32_t d) { return defer(c, d, kUpdateInput); });
		const bool s = h_.set_override(kStartNext, [this](RcEe* c, uint32_t d) { return defer(c, d, kStartNext); });
		if (a && b && s) return true;
		h_.set_override(kUpdateFrame, {});
		h_.set_override(kUpdateInput, {});
		h_.set_override(kStartNext, {});
		return false;
	}

	uint64_t moved() const { return moved_; }      // Battle_UpdateFrame calls that ran the last one's Y first
	uint64_t dropped() const { return dropped_; }  // pending Ys dropped (no call at the next VBLANK)

private:
	struct Call {
		uint32_t pc, a0, a1;
	};
	uint32_t counter() { return uint32_t(rt_mem_read(h_.mem(), kFrameCounter, 4)); }
	void note_drop(uint32_t now) {
		++dropped_;
		std::fprintf(stderr, "fight_input_early: dropped the pending input step of game frame %u at game frame %u (scene 0x%08x)\n",
		             frame_, now, uint32_t(rt_mem_read(h_.mem(), 0x005f2420u, 4)));
	}
	static uint64_t reg(uint32_t v) { return uint64_t(int64_t(int32_t(v))); }

	// 0x36d690 / 0x373ec8 called from Battle_UpdateFrame's body: noted, not run (yet). Both are void.
	int defer(RcEe* c, uint32_t, uint32_t pc) {
		if (running_) return 1;
		const uint32_t ra = uint32_t(c->gpr[31].lo);
		if (ra < kUpdateFrame || ra >= kUpdateFrameEnd) return 1;
		const uint32_t now = counter();
		if (n_ && frame_ != now) {
			note_drop(now);
			n_ = 0;
		}
		if (n_ >= 3) return 1;  // not the game's shape: run it in place
		frame_ = now;
		calls_[n_++] = {pc, uint32_t(c->gpr[4].lo), uint32_t(c->gpr[5].lo)};
		return 0;  // c->pc is the continuation
	}

	// Battle_UpdateFrame: the last VBLANK's Y first (with this VBLANK's pad words), then the function.
	int frame(RcEe* c, uint32_t depth) {
		if (depth + 1u >= RC_MAX_DEPTH) return 1;  // call_translated would unwind
		if (n_) {
			const int n = n_;
			n_ = 0;
			if (counter() == frame_ + 1u) {
				// At this function's entry $a0-$a3 and the temporaries are free; the callees keep
				// $s0-$s8, $sp, $gp and $ra (call_translated returns at $ra).
				running_ = true;
				for (int i = 0; i < n; ++i) {
					c->gpr[4].lo = reg(calls_[i].a0);
					c->gpr[5].lo = reg(calls_[i].a1);
					if (!h_.call_translated(c, calls_[i].pc, depth)) {
						running_ = false;
						return 0;  // unwound: c->pc carries it on
					}
				}
				running_ = false;
				++moved_;
			} else {
				note_drop(counter());
			}
		}
		h_.call_translated(c, kUpdateFrame, depth);
		return 0;  // $v0 is its result; c->pc the continuation (or the unwind)
	}

	rt::host::Host& h_;
	Call calls_[3] = {};
	int n_ = 0;
	uint32_t frame_ = 0;
	bool running_ = false;
	uint64_t moved_ = 0, dropped_ = 0;
};

}  // namespace rt::boot
