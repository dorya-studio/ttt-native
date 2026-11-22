/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * rc_abi_layout.h -- the layout of rc_abi.h as rc-codegen was built with it: the same
 * _Static_asserts that rc-codegen writes into every module's rc_module.h.
 * Hosts include it in a C11 file (the tiny runner's rc_run.c, for one), so a
 * host built against another layout does not compile either.
 *
 * Written by `rc-codegen --print-abi-asserts`; do not edit. After a change to rc_abi.h:
 *   build/recomp/rc-codegen --print-abi-asserts > recomp/include/rc_abi_layout.h
 * The test tools.abi_layout_current fails while this file differs from that output.
 */
#ifndef RC_ABI_LAYOUT_H
#define RC_ABI_LAYOUT_H

#include "rc_abi.h"

_Static_assert(sizeof(rc_u128) == 16, "rc_abi.h differs from rc-codegen's");
_Static_assert(sizeof(RcVu0) == 656, "rc_abi.h differs from rc-codegen's");
_Static_assert(offsetof(RcVu0, acc) == 512, "rc_abi.h differs from rc-codegen's");
_Static_assert(offsetof(RcVu0, vi) == 528, "rc_abi.h differs from rc-codegen's");
_Static_assert(sizeof(RcEe) == 1392, "rc_abi.h differs from rc-codegen's");
_Static_assert(offsetof(RcEe, gpr) == 0, "rc_abi.h differs from rc-codegen's");
_Static_assert(offsetof(RcEe, hi) == 512, "rc_abi.h differs from rc-codegen's");
_Static_assert(offsetof(RcEe, lo) == 528, "rc_abi.h differs from rc-codegen's");
_Static_assert(offsetof(RcEe, sa) == 544, "rc_abi.h differs from rc-codegen's");
_Static_assert(offsetof(RcEe, pc) == 548, "rc_abi.h differs from rc-codegen's");
_Static_assert(offsetof(RcEe, budget) == 552, "rc_abi.h differs from rc-codegen's");
_Static_assert(offsetof(RcEe, fpr) == 560, "rc_abi.h differs from rc-codegen's");
_Static_assert(offsetof(RcEe, fcr31) == 688, "rc_abi.h differs from rc-codegen's");
_Static_assert(offsetof(RcEe, facc) == 692, "rc_abi.h differs from rc-codegen's");
_Static_assert(offsetof(RcEe, xfer_from) == 696, "rc_abi.h differs from rc-codegen's");
_Static_assert(offsetof(RcEe, vu0) == 704, "rc_abi.h differs from rc-codegen's");
_Static_assert(offsetof(RcEe, vtab_r) == 1360, "rc_abi.h differs from rc-codegen's");
_Static_assert(offsetof(RcEe, vtab_w) == 1368, "rc_abi.h differs from rc-codegen's");
_Static_assert(offsetof(RcEe, api) == 1376, "rc_abi.h differs from rc-codegen's");
_Static_assert(offsetof(RcEe, host) == 1384, "rc_abi.h differs from rc-codegen's");
_Static_assert(sizeof(RcEntry) == 8, "rc_abi.h differs from rc-codegen's");
_Static_assert(offsetof(RcEntry, unit) == 4, "rc_abi.h differs from rc-codegen's");
_Static_assert(offsetof(RcEntry, entry) == 6, "rc_abi.h differs from rc-codegen's");
_Static_assert(sizeof(RcModule) == 176, "rc_abi.h differs from rc-codegen's");
_Static_assert(offsetof(RcModule, units) == 88, "rc_abi.h differs from rc-codegen's");
_Static_assert(offsetof(RcModule, entries) == 104, "rc_abi.h differs from rc-codegen's");
_Static_assert(offsetof(RcModule, dispatch) == 112, "rc_abi.h differs from rc-codegen's");
_Static_assert(offsetof(RcModule, marker) == 120, "rc_abi.h differs from rc-codegen's");
_Static_assert(offsetof(RcModule, n_ovr) == 172, "rc_abi.h differs from rc-codegen's");
_Static_assert(sizeof(RcOverride) == 24, "rc_abi.h differs from rc-codegen's");
_Static_assert(offsetof(RcOverride, fn) == 8, "rc_abi.h differs from rc-codegen's");
_Static_assert(offsetof(RcOverride, user) == 16, "rc_abi.h differs from rc-codegen's");
_Static_assert(sizeof(RcHostApi) == 144, "rc_abi.h differs from rc-codegen's");
_Static_assert(offsetof(RcHostApi, mem_read) == 8, "rc_abi.h differs from rc-codegen's");
_Static_assert(offsetof(RcHostApi, mem_write) == 16, "rc_abi.h differs from rc-codegen's");
_Static_assert(offsetof(RcHostApi, mem_read128) == 24, "rc_abi.h differs from rc-codegen's");
_Static_assert(offsetof(RcHostApi, mem_write128) == 32, "rc_abi.h differs from rc-codegen's");
_Static_assert(offsetof(RcHostApi, checkpoint) == 40, "rc_abi.h differs from rc-codegen's");
_Static_assert(offsetof(RcHostApi, syscall) == 48, "rc_abi.h differs from rc-codegen's");
_Static_assert(offsetof(RcHostApi, miss) == 56, "rc_abi.h differs from rc-codegen's");
_Static_assert(offsetof(RcHostApi, fatal) == 64, "rc_abi.h differs from rc-codegen's");
_Static_assert(offsetof(RcHostApi, cop0_read) == 72, "rc_abi.h differs from rc-codegen's");
_Static_assert(offsetof(RcHostApi, cop0_write) == 80, "rc_abi.h differs from rc-codegen's");
_Static_assert(offsetof(RcHostApi, cop0_op) == 88, "rc_abi.h differs from rc-codegen's");
_Static_assert(offsetof(RcHostApi, cpcond0) == 96, "rc_abi.h differs from rc-codegen's");
_Static_assert(offsetof(RcHostApi, cop2_read) == 104, "rc_abi.h differs from rc-codegen's");
_Static_assert(offsetof(RcHostApi, cop2_op) == 112, "rc_abi.h differs from rc-codegen's");
_Static_assert(offsetof(RcHostApi, cpcond2) == 120, "rc_abi.h differs from rc-codegen's");
_Static_assert(offsetof(RcHostApi, trace_block) == 128, "rc_abi.h differs from rc-codegen's");
_Static_assert(offsetof(RcHostApi, vu0_direct) == 136, "rc_abi.h differs from rc-codegen's");
_Static_assert(sizeof(RcVu1Aot) == 152, "rc_abi.h differs from rc-codegen's");
_Static_assert(offsetof(RcVu1Aot, cycles) == 16, "rc_abi.h differs from rc-codegen's");
_Static_assert(offsetof(RcVu1Aot, budget_end) == 24, "rc_abi.h differs from rc-codegen's");
_Static_assert(offsetof(RcVu1Aot, pend) == 76, "rc_abi.h differs from rc-codegen's");
_Static_assert(sizeof(RcVu0Direct) == 4136, "rc_abi.h differs from rc-codegen's");
_Static_assert(offsetof(RcVu0Direct, ctx) == 0, "rc_abi.h differs from rc-codegen's");
_Static_assert(offsetof(RcVu0Direct, state) == 8, "rc_abi.h differs from rc-codegen's");
_Static_assert(offsetof(RcVu0Direct, slice) == 16, "rc_abi.h differs from rc-codegen's");
_Static_assert(offsetof(RcVu0Direct, resume) == 32, "rc_abi.h differs from rc-codegen's");
_Static_assert(offsetof(RcVu0Direct, fn) == 40, "rc_abi.h differs from rc-codegen's");
_Static_assert(RC_ABI_VERSION == 1u, "ABI version");

#endif
