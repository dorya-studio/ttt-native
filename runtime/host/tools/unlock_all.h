// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt-boot --unlock-all (TTT SCPS-56002 only): everything the game unlocks by play is
// unlocked. The unlock state is the save block 0x442700: the unlock level
// u32 0x442718 (0-14) and the ending-seen mask u64 0x442710; `unlock_apply` 0x3c3bc0 rebuilds
// the character sets (0x444408 selectable, 0x444430 pending, 0x444458, 0x444480) and the
// TEKKEN BOWL (0x442722) / GALLERY (0x442723) / 0x442736 flags from the level. Two override
// slots (rc-codegen --override 0x3c3bc0 --override 0x35f240):
//   unlock_apply 0x3c3bc0: before the translated function runs, the level is raised to 14
//     (all 14 hidden characters selectable, bowl and gallery on) and the ending mask gets all
//     38 ending bits of table 0x517e78 (THEATER with every ending; the costume gate 0x3c3ea8);
//   save_unpack_verify 0x35f240: after a memory-card load that verified, the same and then
//     unlock_apply, so a loaded save cannot take the unlocks back.
// The values stay in the save block, so a save the game writes keeps them.
#pragma once

#include <cstdint>

#include "rt_host/host.h"
#include "rt_mem.h"

namespace rt::boot {

class UnlockAll {
public:
	static constexpr uint32_t kUnlockApply = 0x003c3bc0;     // unlock_apply
	static constexpr uint32_t kUnpackVerify = 0x0035f240;    // save_unpack_verify
	static constexpr uint32_t kEndingMask = 0x00442710;      // u64, bit n = ending n seen
	static constexpr uint32_t kLevel = 0x00442718;           // u32 unlock level
	static constexpr uint32_t kMaxLevel = 14;                // the last row of table 0x4492b8
	static constexpr uint64_t kAllEndings = (uint64_t(1) << 38) - 1;  // bits 0-37 (table 0x517e78)

	explicit UnlockAll(rt::host::Host& h) : h_(h) {}
	bool install() {
		return h_.set_override(kUnlockApply, [this](RcEe* c, uint32_t d) { return apply(c, d); }) &&
		       h_.set_override(kUnpackVerify, [this](RcEe* c, uint32_t d) { return unpack(c, d); });
	}
	uint64_t forced() const { return forced_; }  // times the state had to be raised

private:
	void force() {
		RtMem* m = h_.mem();
		bool changed = false;
		if (uint32_t(rt_mem_read(m, kLevel, 4)) < kMaxLevel) {
			rt_mem_write(m, kLevel, 4, kMaxLevel);
			changed = true;
		}
		const uint64_t mask = rt_mem_read(m, kEndingMask, 8);
		if ((mask & kAllEndings) != kAllEndings) {
			rt_mem_write(m, kEndingMask, 8, mask | kAllEndings);
			changed = true;
		}
		forced_ += changed;
	}
	int apply(RcEe* c, uint32_t depth) {
		force();
		h_.call_translated(c, kUnlockApply, depth);
		return 0;
	}
	int unpack(RcEe* c, uint32_t depth) {
		if (!h_.call_translated(c, kUnpackVerify, depth)) return 0;  // unwound: pass it on
		if (uint32_t(c->gpr[2].lo) == 0) return 0;                   // checksum failed: nothing loaded
		const rc_u128 v0 = c->gpr[2], v1 = c->gpr[3];
		force();
		const uint32_t ret = c->pc;
		const bool back = h_.call_translated(c, kUnlockApply, depth);
		if (!back) return 0;
		c->pc = ret;
		c->gpr[2] = v0;
		c->gpr[3] = v1;
		return 0;
	}
	rt::host::Host& h_;
	uint64_t forced_ = 0;
};

}  // namespace rt::boot
