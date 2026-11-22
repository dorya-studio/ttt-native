// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt-boot --native-vu1x: the VU1 programs left on the guest VU1 by --native-stage, off the main thread the way the
// stage's are (native_stage.h):
//
//   - the player shadows: FUN_003426f8 (and FUN_00342c78 on stage 0xe) builds a scratchpad DMA
//     chain for VIF1: the bone matrices (template 0x4f77f0: UNPACK V4-32 of 19 x 7 qwords, MSCAL
//     0x55a, VU1 0x2ad0) and REFs to the character's shadow mesh (leaf 8; MSCALF 0x320, VU1
//     0x1900, patched in at load by FUN_003dc548), then sends it with spr_to_mfifo_send 0x3433b8;
//   - the weather particles (the snow): FUN_003ec500 sends one REF to a static packet built at
//     stage load by FUN_003ec020 (UNPACKs, MSCAL 0x708 = VU1 0x3840, then MSCNTs: 0x3b98);
//   - the stage objects
//     drawn by VU1 0x2b20 (on most stages; stage 7: about 330 starts a VBLANK, 3-4 ms of
//     the Ryzen 5 3600's guest thread): FUN_003de5d0 builds their chains in the scratchpad (VU0
//     macro code per object) and sends each with spr_to_mfifo_send from 0x3deebc (its sibling
//     FUN_003def48 from 0x3df744). There is no module slot for either, so these sends are told by
//     their return addresses (0x3deec4, 0x3df74c).
//
// Each of the first two is overridden by a wrapper that runs the translated function with a
// capture flag set; the override of spr_to_mfifo_send, while the flag is set, walks the chain
// (CNT, REF, REFS, REFE, END tags; the tags' upper words are VIF codes), hands the flattened
// VIF1 stream to NativeStage::run_stream and replaces the chain in the scratchpad with the
// stage's marker packet (or, without workers, a NOP tag: the reference ran the stream and kicked
// its packets already), then lets the translated spr_to_mfifo_send send that: the guest's ring
// bookkeeping and time are the game's own; only the guest VU1 no longer runs these programs.
// RT_NATIVE_VU1X_CHECK=1 (reference path): the stream also goes to the guest VU1 as before and
// the second unit's kicks are compared with the guest's.
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "rt_host/host.h"

namespace rt::boot {

class NativeStage;

class NativeVu1x {
public:
	NativeVu1x(rt::host::Host& h, NativeStage& stage) : h_(h), stage_(stage) {}
	bool install();
	std::string report() const;
	static constexpr uint32_t kSprToMfifo = 0x003433b8u;
	// The return addresses of the spr_to_mfifo_send calls of FUN_003de5d0 and its sibling
	// FUN_003def48 (the VU1 0x2b20 objects; the same template, stage 1 uses the second).
	static constexpr uint32_t kObjectsRa[2] = {0x003deec4u, 0x003df74cu};
	static std::vector<uint32_t> addrs();
	// Another user of the spr_to_mfifo_send slot (O3h: ViewFlip's sword trail): called for the
	// sends that are not this class's, with the slot's contract (0 done, nonzero: run the
	// translated function).
	void set_other_send(std::function<int(RcEe*, uint32_t)> fn) { other_send_ = std::move(fn); }

private:
	int wrap(RcEe* c, uint32_t depth, uint32_t pc, int kind);
	int send(RcEe* c, uint32_t depth);
	bool flatten(uint32_t spr_off, uint32_t qwc, std::vector<uint8_t>* out, std::string* why);

	rt::host::Host& h_;
	NativeStage& stage_;
	std::function<int(RcEe*, uint32_t)> other_send_;
	int capture_ = -1;  // the kind being captured (0 shadow, 1 weather, 2 the 0x2b20 objects), -1 none
	bool objects_ = true;  // RT_NATIVE_VU1X_NO_OBJECTS=1: the 0x2b20 objects stay on the guest VU1
	struct Stats {
		uint64_t calls[3] = {}, native[3] = {}, refused = 0, qwords = 0, checked = 0, check_bad = 0, unwinds = 0;
		std::string first_refusal;
	} st_;
};

}  // namespace rt::boot
