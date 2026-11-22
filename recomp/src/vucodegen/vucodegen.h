// SPDX-License-Identifier: GPL-3.0-or-later
//
// rc-vucodegen: VU1 and VU0 micro programs to C (N6). One C function per
// entry PC over the pairs reachable from it, calling the helpers of include/rc_vu1_aot.h.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace rc::vu1 {

struct GenFunction {
	bool ok = false;
	std::string reason;          // why not, when !ok
	std::string name;            // the C function's name
	std::string code;            // its definition
	std::vector<uint16_t> pcs;   // the reachable pairs (byte addresses), ascending
	uint64_t hash = 0;           // rc_vu1_code_hash over pcs
	uint32_t entry_pc = 0;       // byte address
	uint32_t pairs = 0, generic_merges = 0, dead_flag_records = 0;
};

// micro: the unit's micro memory (unit 1: VU1, 16 KiB; unit 0: VU0, 4 KiB, with VU0's code
// wrap); entry_pc: a byte address (MSCAL's or VCALLMS's index * 8).
GenFunction gen_function(const uint8_t *micro, uint32_t entry_pc, int unit = 1);
// gpu: the same semantics in the GPU form (include/rc_vu1_gpu.h, N12b): structured control flow
// (for (;;) switch (pc), no goto, which MSL and HLSL lack), the state as a value `s`, the host
// callbacks (XGKICK, XTOP, XITOP) as helpers. Refused where a pair needs rt_vu's merge.
GenFunction gen_function(const uint8_t *micro, uint32_t entry_pc, int unit, bool gpu);

// Spellings of the C form that change its text but not what it computes. legacy_vi_compare: a
// conditional branch reads its VI operands inline, "(int32_t)(int16_t)(uint16_t)s->ee->vu0.vi[N]",
// as rc-vucodegen wrote them before N12b (42c26e4) instead of rc_vu1_vis16(s, N). The released
// TTT VU0 module was generated then; its recipe (games/ttt/module/recipe.txt) asks for this
// spelling so a module built today has the same source identity (MODULE.id, cross-play).
struct GenStyle {
	bool legacy_vi_compare = false;
};
GenFunction gen_function(const uint8_t *micro, uint32_t entry_pc, int unit, bool gpu, const GenStyle &style);

// A whole module: the include, every ok function (duplicates by (hash, entry) dropped) and
// the table: rc_vu1_table for unit 1; rc_vu0_table (with RC_VU1_DMASK 0xff0) for unit 0.
std::string gen_module(const std::vector<GenFunction> &fns, int unit = 1);

// The GPU module (rc-vucodegen --gpu): every ok GPU-form function and rc_vu1_gpu_call, which
// picks one by start PC and code hash. Unit 0 (--vu0 --gpu, N12b-2): VU0 micro mode, the
// dispatcher is rc_vu0_gpu_call and the module requires RC_VU1_DMASK 0xff0 (4 KiB data memory).
std::string gen_gpu_module(const std::vector<GenFunction> &fns, int unit = 1);

uint64_t code_hash(const uint8_t *micro, const std::vector<uint16_t> &pcs);

}  // namespace rc::vu1
