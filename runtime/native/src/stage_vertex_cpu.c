/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The CPU form of the stage vertex program (stage_vertex.inc; stage_gpu.h's stage_cpu_run and
 * the twin of the GPU kernels): arithmetic model A on the host's single precision in the mode
 * the caller sets (round toward zero, denormals flushed; stage_gpu.cpp fp_enter), plus the
 * operand clamp and the guard rule in integer code, the EFU arctangents from the translator's
 * hardware model (rc_helpers/vu_efu.h).
 *
 * Clean-room implementation (owner-approved two-person process, 2026-11-22), written only from
 * the functional specification of the stage vertex program (part A) and its synthetic vectors.
 * Compiled with -ffp-contract=off: every product and sum is rounded on its own.
 */
#include <stdint.h>
#include <string.h>

#include "rc_helpers/vu_efu.h"

typedef uint32_t sp_u32;

static inline float cp_f(sp_u32 u)
{
	float f;
	memcpy(&f, &u, 4);
	return f;
}
static inline sp_u32 cp_w(float f)
{
	sp_u32 u;
	memcpy(&u, &f, 4);
	return u;
}
/* Infinities and NaNs as the largest finite value of their sign. */
static inline sp_u32 cp_clamp(sp_u32 x) { return (x & 0x7FFFFFFFu) > 0x7F7FFFFFu ? (x & 0x80000000u) | 0x7F7FFFFFu : x; }
/* Denormals as zeros of their sign (the mode does it too; done here as well so that no
 * identity the compiler folds, such as x * 1, can keep one). */
static inline sp_u32 cp_ftz(sp_u32 x) { return (x & 0x7F800000u) == 0u ? (x & 0x80000000u) : x; }
static inline float cp_in(sp_u32 x) { return cp_f(cp_ftz(cp_clamp(x))); }

static inline sp_u32 sp_mul(sp_u32 a, sp_u32 b) { return cp_ftz(cp_w(cp_in(a) * cp_in(b))); }

/* The guard rule: x loses its lowest d - 1 bits (2 <= d <= 24) or everything but its sign
 * (d >= 25), d its exponent distance below the other operand. */
static inline sp_u32 cp_align(sp_u32 x, int d)
{
	if (d >= 25) return x & 0x80000000u;
	if (d >= 2) return x & (0xFFFFFFFFu << (d - 1));
	return x;
}
static inline sp_u32 cp_addsub(sp_u32 a, sp_u32 b, int sub)
{
	a = cp_clamp(a);
	b = cp_clamp(b);
	const int ea = (int)((a >> 23) & 0xFFu), eb = (int)((b >> 23) & 0xFFu);
	const float x = cp_f(cp_ftz(cp_align(a, eb - ea))), y = cp_f(cp_ftz(cp_align(b, ea - eb)));
	return cp_ftz(cp_w(sub ? x - y : x + y));
}
static inline sp_u32 sp_add(sp_u32 a, sp_u32 b) { return cp_addsub(a, b, 0); }
static inline sp_u32 sp_sub(sp_u32 a, sp_u32 b) { return cp_addsub(a, b, 1); }

static inline sp_u32 sp_div(sp_u32 a, sp_u32 b)
{
	a = cp_clamp(a);
	b = cp_clamp(b);
	if ((b & 0x7F800000u) == 0u) return ((a ^ b) & 0x80000000u) | 0x7F7FFFFFu;
	return cp_ftz(cp_w(cp_f(cp_ftz(a)) / cp_f(b)));
}

static inline sp_u32 sp_erleng(sp_u32 x, sp_u32 y, sp_u32 z)
{
	const float fx = cp_in(x), fy = cp_in(y), fz = cp_in(z);
	const float s = cp_f(cp_ftz(cp_w(cp_f(cp_ftz(cp_w(fx * fx + fy * fy))) + fz * fz)));
	const float r = cp_f(cp_ftz(cp_w(__builtin_sqrtf(s))));
	if (r == 0.0f) return 0x7F7FFFFFu;
	return cp_ftz(cp_w(1.0f / r));
}

static inline sp_u32 sp_eatan(sp_u32 sel, sp_u32 x, sp_u32 y, sp_u32 z, sp_u32 w, sp_u32 f)
{
	return rc_vu_efu_model(sel, x, y, z, w, f);
}

static inline sp_u32 cp_load(const uint8_t *mem, sp_u32 w)
{
	sp_u32 v;
	memcpy(&v, mem + 4u * w, 4);
	return v;
}
static inline void cp_store(uint8_t *mem, sp_u32 w, sp_u32 v) { memcpy(mem + 4u * w, &v, 4); }

#define SPF static inline
#define SP_ARGS const sp_u32 *sp_rg, uint8_t *sp_mem
#define SP_PASS sp_rg, sp_mem
#define SP_RG(i) sp_rg[(i)]
#define SP_LD(w) cp_load(sp_mem, (w))
#define SP_ST(w, v) cp_store(sp_mem, (w), (v))
#define SP_CLZ(x) ((sp_u32)__builtin_clz(x))

#include "stage_vertex.inc"

/* stage_gpu.cpp's entry: one record of the 16 KiB data memory `data` (the start's image at qword
 * 0, its packet from qword 262), registers *regs (RcVu0, 656 bytes), header at qword `rec`,
 * output from qword `out`; k: vertex k only, ~0: the whole record. Returns 1 when another
 * record follows in the start, else 0. */
int rt_stage_vu1_0280_record(const void *regs, uint8_t *data, uint32_t rec, uint32_t out, uint32_t k)
{
	sp_u32 rg[164];
	memcpy(rg, regs, sizeof rg);
	return (int)sp_stage_record(rg, data, rec, out, k);
}

/* The size the C++ side assumes for the register file. */
const unsigned rt_stage_vu1_regs_bytes = 656u;
