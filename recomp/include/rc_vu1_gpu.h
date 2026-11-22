/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * rc_vu1_gpu.h -- the helpers that rc-vucodegen --gpu's VU1 code calls: rc_vu1_aot.h's Tier C semantics on a GPU, one
 * VU1 program run (MSCAL) per thread.
 *
 * Backend-neutral. The text is written in the subset that Metal Shading Language and HLSL
 * share (scalar and 4-vector integer and float types, structs, arrays, switch, for, no goto,
 * no pointers in the helpers) plus a few macros that a backend prelude defines; the prelude for
 * Metal is the first block below, an HLSL one (D3D12, or Vulkan through DXC's SPIR-V) is the
 * same dozen macros. A host builds one source as: this file, then the generated module, then
 * its own kernel entry (runtime/vu/gpu/).
 *
 * The arithmetic is IEEE single precision with rounding toward zero and denormals flushed, as
 * rt_vu's Tier C runs it on the CPU (FPCR RZ+FZ, MXCSR RC+FTZ+DAZ). A GPU only rounds to
 * nearest, so every rounded operation is followed by an exact correction: the rounding error of
 * a product is fma(a, b, -r) and that of a sum is Knuth's TwoSum, both exact under
 * round-to-nearest; when the error has the opposite sign to the result, the result was rounded
 * away from zero, and the next value toward zero is the integer word minus one. Division and
 * square root are corrected the same way from their exact residuals. The shader must be
 * compiled without fast math (no reassociation, no contraction outside the fma calls).
 *
 * The EFU's series functions (EATAN*, ESIN, EEXP; rc_helpers/vu_efu.h) use the EE FPU model
 * (rc_fpu_mul etc.) on the CPU; here they use the corrected IEEE operations, so their last bits
 * may differ [I]. Nothing else is approximated.
 */
#ifndef RC_VU1_GPU_H
#define RC_VU1_GPU_H

/* ---- backend prelude ------------------------------------------------------------------------ */
#if defined(__METAL_VERSION__)
#include <metal_stdlib>
using namespace metal;
#define RC_GPU_FN static inline
/* The large helpers. Inline by default (fastest code). Inlined into every call site of an
 * 800-pair program the pipeline compile takes 80 s on an M1 and the GPU time of TTT's frame is
 * 25 ms; out of line (a host defines RC_GPU_OUTLINE as __attribute__((noinline)) first) 0.7 s and
 * 69 ms. A small lifted kernel compiles in half a second either way. */
#ifndef RC_GPU_OUTLINE
#define RC_GPU_OUTLINE static inline
#endif
#define RC_GPU_STATE thread RcVu1G &
#define RC_GPU_ASF(x) as_type<float>(x)
#define RC_GPU_ASU(x) as_type<uint>(x)
#define RC_GPU_FMA(a, b, c) fma(a, b, c)
#define RC_GPU_SQRT(x) sqrt(x)
#define RC_GPU_MEM device uint *
/* A host may map data memory itself (define these first): rt_gs_hw's stage kernel reads a
 * start's input image and writes its output packet elsewhere. */
#ifndef RC_GPU_MEMLD
#define RC_GPU_MEMLD(s, w) (s).mem[(w)]
#endif
#ifndef RC_GPU_MEMST
#define RC_GPU_MEMST(s, w, v) ((s).mem[(w)] = (v))
#endif
#define RC_GPU_KICKST(s, w, v) ((s).kick[(w)] = (v))
#else
#error "rc_vu1_gpu.h: no backend prelude (Metal is the first; HLSL defines the same macros)"
#endif

#define RC_VU1_STATUS 16u
#define RC_VU1_MAC 17u
#define RC_VU1_CLIP 18u
#define RC_VU1_R 20u
#define RC_VU1_I 21u
#define RC_VU1_Q 22u
#define RC_VU1_P 23u
#define RC_VU1_TPC 26u
#define RC_VU1_FLTMAX 0x7F7FFFFFu
/* The data memory wrap: VU1's 16 KiB; a VU0 host (rc-vucodegen --vu0 --gpu) defines 0xff0u
 * (4 KiB) before including this header. */
#ifndef RC_VU1_DMASK
#define RC_VU1_DMASK 0x3ff0u
#endif
#define RC_VU1_END 0
#define RC_VU1_EXIT 1
#define RC_VU1_GPU_NONE 2
#define RC_VU_ADD 0u
#define RC_VU_SUB 1u
#define RC_VU_MUL 2u
#define RC_VU_MADD 3u
#define RC_VU_MSUB 4u
#define RC_VU_TO_ACC 32u
#define RC_VU_BC_I 4u
#define RC_VU_BC_Q 5u
#define RC_VU_BC_NONE 6u
#define RC_VU_BC_OP 7u
#define RC_VU_DIV 0u
#define RC_VU_SQRT 1u
#define RC_VU_RSQRT 2u

/* The register file: RcVu0's layout (rc_abi.h), 656 bytes: VF0-31 and ACC as x, y, z, w words,
 * then VI0-15 and the control registers. */
struct RcVu1GRegs {
	uint4 vf[32];
	uint4 acc;
	uint vi[32];
};

/* One thread's VU1: registers, pipeline state as rc_vu1_aot.h's RcVu1Aot keeps it (cycles in
 * 32 bits), its own 16 KiB data memory (4096 words at mem) and an XGKICK output area. */
struct RcVu1G {
	RcVu1GRegs r;
	uint cycles, budget_end, pairs, q_stalls, p_stalls;
	uint q_pending, q_left, q_status, p_pending, p_left;
	uint4 pend_w, pend_stk;
	uint pend_dest, pend_valid;
	uint top, itop;
	RC_GPU_MEM mem;
	RC_GPU_MEM kick;   /* kick_cap words: per XGKICK one word (qword count), then the qwords */
	uint kick_used, kick_cap, kicks, kick_overflow;
};

/* ---- Tier C arithmetic ---------------------------------------------------------------------- */

RC_GPU_FN uint rc_g_clamp1(uint x) { return (x & 0x7FFFFFFFu) > RC_VU1_FLTMAX ? (x & 0x80000000u) | RC_VU1_FLTMAX : x; }
RC_GPU_FN uint4 rc_g_clamp4(uint4 x)
{
	return uint4(rc_g_clamp1(x.x), rc_g_clamp1(x.y), rc_g_clamp1(x.z), rc_g_clamp1(x.w));
}
/* FZ on an operand or a result: exponent field 0 is a signed zero. */
RC_GPU_FN uint rc_g_ftz(uint x) { return (x & 0x7F800000u) == 0u ? (x & 0x80000000u) : x; }
/* r rounded to nearest, err = exact - r (exact): the value rounded toward zero, flushed. */
RC_GPU_FN uint rc_g_rtz_fix(float r, float err)
{
	uint u = RC_GPU_ASU(r);
	if ((u & 0x7FFFFFFFu) == 0x7F800000u) return (u & 0x80000000u) | RC_VU1_FLTMAX; /* RZ never overflows */
	if (err != 0.0f && ((RC_GPU_ASU(err) ^ u) & 0x80000000u) != 0u && (u & 0x7FFFFFFFu) != 0u) u -= 1u;
	return rc_g_ftz(u);
}
/* Near the bottom of the range the exact rounding error of a product or a sum is subnormal, and a
 * GPU may flush it (an Apple M1 does: TTT's VU0 squaring loop came out one ulp off), so
 * the correction would be lost. There the operands are scaled by 2^64 (exponent field + 64:
 * exact), the result is rounded toward zero in the scaled range, and scaled back by its exponent
 * field; a result below the normal range is then a signed zero, as FZ makes it on the CPU (with
 * rounding toward zero, tiny before and after rounding are the same). */
RC_GPU_FN uint rc_g_scale_up(uint u) { return (u & 0x7F800000u) == 0u ? u : u + (64u << 23); }
RC_GPU_FN uint rc_g_scale_down(uint u)
{
	return ((u >> 23) & 0xFFu) <= 64u ? (u & 0x80000000u) : u - (64u << 23);
}
/* RC_GPU_FAST (a host's choice, defined before this header): products and sums rounded to
 * nearest by the GPU instead of corrected toward zero -- the last bit may differ from Tier C, at
 * a fraction of the cost. Overflow still clamps and denormals still flush. */
RC_GPU_FN uint rc_g_fast(float r)
{
	const uint u = RC_GPU_ASU(r);
	if ((u & 0x7FFFFFFFu) >= 0x7F800000u) return (u & 0x80000000u) | RC_VU1_FLTMAX;
	return rc_g_ftz(u);
}
RC_GPU_FN uint rc_g_mul(uint a, uint b)
{
#ifdef RC_GPU_FAST
	return rc_g_fast(RC_GPU_ASF(rc_g_ftz(a)) * RC_GPU_ASF(rc_g_ftz(b)));
#endif
	const uint fa = rc_g_ftz(a), fb = rc_g_ftz(b);
	const uint ea = (fa >> 23) & 0xFFu, eb = (fb >> 23) & 0xFFu;
	if (ea != 0u && eb != 0u && ea + eb <= 126u) return (fa ^ fb) & 0x80000000u; /* below 2^-126: FZ */
	if (ea != 0u && eb != 0u && ea + eb <= 177u) { /* product exponent field <= 50 */
		const float x = RC_GPU_ASF(ea <= eb ? rc_g_scale_up(fa) : fa), y = RC_GPU_ASF(ea <= eb ? fb : rc_g_scale_up(fb));
		const float r = x * y;
		return rc_g_scale_down(rc_g_rtz_fix(r, RC_GPU_FMA(x, y, -r)));
	}
	const float x = RC_GPU_ASF(fa), y = RC_GPU_ASF(fb);
	const float r = x * y;
	return rc_g_rtz_fix(r, RC_GPU_FMA(x, y, -r));
}
RC_GPU_FN uint rc_g_add(uint a, uint b)
{
#ifdef RC_GPU_FAST
	return rc_g_fast(RC_GPU_ASF(rc_g_ftz(a)) + RC_GPU_ASF(rc_g_ftz(b)));
#endif
	uint fa = rc_g_ftz(a), fb = rc_g_ftz(b);
	const uint ea = (fa >> 23) & 0xFFu, eb = (fb >> 23) & 0xFFu;
	/* the error is a multiple of the smaller operand's ulp: scale when that operand is low and
	 * the larger one leaves room */
	const bool scale = min(ea == 0u ? 255u : ea, eb == 0u ? 255u : eb) <= 50u && max(ea, eb) <= 190u;
	if (scale) {
		fa = rc_g_scale_up(fa);
		fb = rc_g_scale_up(fb);
	}
	const float x = RC_GPU_ASF(fa), y = RC_GPU_ASF(fb);
	const float s = x + y;
	const float bb = s - x;
	const float err = (x - (s - bb)) + (y - bb); /* TwoSum */
	const uint u = rc_g_rtz_fix(s, err);
	return scale ? rc_g_scale_down(u) : u;
}
/* rc_vu1_add_guarded: the EE adder's alignment mask (one guard bit), then the sum. */
RC_GPU_FN uint rc_g_add_guarded(uint a, uint b, uint sub)
{
	const int ea = int((a >> 23) & 0xFFu), eb = int((b >> 23) & 0xFFu);
	const int diff = ea - eb;
	const int sb = max(diff - 1, 0), sa = max(-diff - 1, 0);
	const uint mb = diff >= 25 ? 0x80000000u : (0xFFFFFFFFu << uint(sb & 31));
	const uint ma = diff <= -25 ? 0x80000000u : (0xFFFFFFFFu << uint(sa & 31));
	a &= ma;
	b &= mb;
	return rc_g_add(a, sub != 0u ? (b ^ 0x80000000u) : b);
}
/* a / d toward zero (d normal, nonzero), from the residual a - q * d. */
RC_GPU_FN uint rc_g_div(uint ua, uint ud)
{
	const float a = RC_GPU_ASF(rc_g_ftz(ua)), d = RC_GPU_ASF(ud);
	if (a == 0.0f) return (ua ^ ud) & 0x80000000u;
	float q = a / d;
	uint u = RC_GPU_ASU(q);
	if ((u & 0x7FFFFFFFu) >= 0x7F800000u) return ((ua ^ ud) & 0x80000000u) | RC_VU1_FLTMAX;
	const uint qs = (ua ^ ud) & 0x80000000u, ds = ud & 0x80000000u;
	for (int k = 0; k < 3; ++k) { /* step toward zero while |q| > |a / d| */
		const float res = RC_GPU_FMA(-RC_GPU_ASF(u), d, a);
		if (res == 0.0f || (u & 0x7FFFFFFFu) == 0u) break;
		if (((RC_GPU_ASU(res) & 0x80000000u) ^ ds) != qs) u -= 1u; else break;
	}
	for (int k = 0; k < 3; ++k) { /* step away from zero while the next value is still not above */
		const uint n = u + 1u;
		if ((n & 0x7FFFFFFFu) > RC_VU1_FLTMAX) break;
		const float res = RC_GPU_FMA(-RC_GPU_ASF(n), d, a);
		if (res == 0.0f || ((RC_GPU_ASU(res) & 0x80000000u) ^ ds) == qs) u = n; else break;
	}
	return rc_g_ftz(u);
}
/* sqrt(b) toward zero, b >= 0 (a magnitude word). */
RC_GPU_FN uint rc_g_sqrt(uint ub)
{
	const float b = RC_GPU_ASF(rc_g_ftz(ub));
	if (b == 0.0f) return 0u;
	uint u = RC_GPU_ASU(RC_GPU_SQRT(b));
	for (int k = 0; k < 3; ++k) {
		const float v = RC_GPU_ASF(u);
		if (RC_GPU_FMA(-v, v, b) < 0.0f) u -= 1u; else break;
	}
	for (int k = 0; k < 3; ++k) {
		const float v = RC_GPU_ASF(u + 1u);
		if (RC_GPU_FMA(-v, v, b) >= 0.0f) u += 1u; else break;
	}
	return u;
}
RC_GPU_FN uint rc_g_rcp(uint d)
{
	if ((d & 0x7FFFFFFFu) == 0u || (d & 0x7F800000u) == 0u) return (d & 0x80000000u) | RC_VU1_FLTMAX;
	return rc_g_div(0x3F800000u, d);
}

/* ---- lanes, VI ----------------------------------------------------------------------------- */

RC_GPU_FN uint rc_g_dest(uint dest, uint lane) { return (dest >> (3u - lane)) & 1u; }
RC_GPU_FN uint rc_g_lane(uint4 v, uint l) { return l == 0u ? v.x : l == 1u ? v.y : l == 2u ? v.z : v.w; }
RC_GPU_FN uint4 rc_g_setlanes(uint4 old, uint4 nv, uint dest)
{
	return uint4(rc_g_dest(dest, 0u) != 0u ? nv.x : old.x, rc_g_dest(dest, 1u) != 0u ? nv.y : old.y,
	             rc_g_dest(dest, 2u) != 0u ? nv.z : old.z, rc_g_dest(dest, 3u) != 0u ? nv.w : old.w);
}
RC_GPU_FN void rc_vu1_viw(RC_GPU_STATE s, uint i, uint v)
{
	if (i != 0u) s.r.vi[i] = (s.r.vi[i] & 0xffff0000u) | (v & 0xffffu);
}
RC_GPU_FN uint rc_vu1_vi16(RC_GPU_STATE s, uint i) { return s.r.vi[i] & 0xffffu; }
RC_GPU_FN int rc_vu1_vis16(RC_GPU_STATE s, uint i)
{
	const uint v = s.r.vi[i] & 0xffffu;
	return int(v) - int((v & 0x8000u) << 1);
}

/* ---- flags and the pipelines (rc_vu1_aot.h) -------------------------------------------------- */

RC_GPU_OUTLINE void rc_vu1_fmac(RC_GPU_STATE s, uint kind, uint dest, uint to, uint fsr, uint ftr, uint bc, int live)
{
	uint4 a = s.r.vf[fsr], b = s.r.vf[ftr];
	if (bc == RC_VU_BC_OP) {
		a = uint4(a.y, a.z, a.x, a.w);
		b = uint4(b.z, b.x, b.y, 0u);
	} else if (bc != RC_VU_BC_NONE) {
		const uint v = bc == RC_VU_BC_I ? s.r.vi[RC_VU1_I] : bc == RC_VU_BC_Q ? s.r.vi[RC_VU1_Q] : rc_g_lane(b, bc & 3u);
		b = uint4(v, v, v, v);
	}
	a = rc_g_clamp4(a);
	b = rc_g_clamp4(b);
	const uint4 acc = rc_g_clamp4(s.r.acc);
	uint4 out;
	for (uint l = 0u; l < 4u; ++l) {
		const uint x = rc_g_lane(a, l), y = rc_g_lane(b, l);
		uint o;
		if (kind == RC_VU_ADD) o = rc_g_add_guarded(x, y, 0u);
		else if (kind == RC_VU_SUB) o = rc_g_add_guarded(x, y, 1u);
		else if (kind == RC_VU_MUL) o = rc_g_mul(x, y);
		else o = rc_g_add_guarded(rc_g_lane(acc, l), rc_g_mul(x, y), kind == RC_VU_MSUB ? 1u : 0u);
		out[l] = o;
	}
	if (to == RC_VU_TO_ACC) s.r.acc = rc_g_setlanes(s.r.acc, out, dest);
	else if (to != 0u) s.r.vf[to & 31u] = rc_g_setlanes(s.r.vf[to & 31u], out, dest);
	for (uint l = 0u; l < 4u; ++l) {
		if (rc_g_dest(dest, l) == 0u) continue;
		const uint o = out[l], mag = o & 0x7FFFFFFFu;
		s.pend_stk[l] |= (mag == 0u ? 1u : 0u) | ((o >> 31) << 1) | (mag == RC_VU1_FLTMAX ? 8u : 0u);
	}
	if (live != 0) {
		s.pend_w = out;
		s.pend_dest = dest;
	}
	s.pend_valid = 1u;
}
RC_GPU_OUTLINE void rc_vu1_flush_flags(RC_GPU_STATE s)
{
	if (s.pend_valid == 0u) return;
	s.pend_valid = 0u;
	uint mac = 0u;
	for (uint l = 0u; l < 4u; ++l) {
		if (rc_g_dest(s.pend_dest, l) == 0u) continue;
		const uint w = s.pend_w[l], a = w & 0x7FFFFFFFu;
		uint nib = a == 0u ? 0x0001u : a == RC_VU1_FLTMAX ? 0x1000u : 0u;
		if ((w & 0x80000000u) != 0u) nib |= 0x0010u;
		mac |= nib << (3u - l);
	}
	const uint cause = ((mac & 0x000Fu) != 0u ? 1u : 0u) | ((mac & 0x00F0u) != 0u ? 2u : 0u) | ((mac & 0xF000u) != 0u ? 8u : 0u);
	const uint sticky = cause | s.pend_stk.x | s.pend_stk.y | s.pend_stk.z | s.pend_stk.w;
	s.pend_stk = uint4(0u, 0u, 0u, 0u);
	s.r.vi[RC_VU1_MAC] = mac;
	s.r.vi[RC_VU1_STATUS] = (s.r.vi[RC_VU1_STATUS] & 0xFF0u) | cause | (sticky << 6);
}
RC_GPU_OUTLINE void rc_vu1_finish_q(RC_GPU_STATE s)
{
	if (s.q_left == 0u) return;
	s.q_left = 0u;
	rc_vu1_flush_flags(s);
	s.r.vi[RC_VU1_Q] = s.q_pending;
	s.r.vi[RC_VU1_STATUS] = (s.r.vi[RC_VU1_STATUS] & 0xFCFu) | s.q_status | (s.q_status << 6);
}
RC_GPU_FN void rc_vu1_finish_p(RC_GPU_STATE s)
{
	if (s.p_left == 0u) return;
	s.p_left = 0u;
	s.r.vi[RC_VU1_P] = s.p_pending;
}
RC_GPU_OUTLINE void rc_vu1_tick(RC_GPU_STATE s)
{
	++s.cycles;
	++s.pairs;
	if (s.q_left != 0u) {
		if (s.q_left <= 1u) rc_vu1_finish_q(s); else --s.q_left;
	}
	if (s.p_left != 0u) {
		if (s.p_left <= 1u) rc_vu1_finish_p(s); else --s.p_left;
	}
}
RC_GPU_FN void rc_vu1_waitq(RC_GPU_STATE s)
{
	if (s.q_left != 0u) {
		s.cycles += s.q_left;
		s.q_stalls += s.q_left;
		rc_vu1_finish_q(s);
	}
}
RC_GPU_FN void rc_vu1_waitp(RC_GPU_STATE s)
{
	if (s.p_left != 0u) {
		s.cycles += s.p_left;
		s.p_stalls += s.p_left;
		rc_vu1_finish_p(s);
	}
}
RC_GPU_OUTLINE void rc_vu1_fdiv(RC_GPU_STATE s, uint kind, uint fsr, uint fsf, uint ftr, uint ftf)
{
	rc_vu1_waitq(s);
	const uint a = rc_g_clamp1(rc_g_lane(s.r.vf[fsr], fsf));
	const uint b = rc_g_clamp1(rc_g_lane(s.r.vf[ftr], ftf));
	uint di = 0u, q;
	if (kind != RC_VU_DIV && (b & 0x80000000u) != 0u) di = 0x10u;
	if (kind == RC_VU_SQRT) {
		q = rc_g_sqrt(b & 0x7FFFFFFFu);
	} else if ((b & 0x7F800000u) == 0u) {
		di |= (a & 0x7F800000u) == 0u ? 0x10u : 0x20u;
		q = ((kind == RC_VU_DIV ? a ^ b : a) & 0x80000000u) | RC_VU1_FLTMAX;
	} else {
		q = rc_g_div(a, kind == RC_VU_DIV ? b : rc_g_sqrt(b & 0x7FFFFFFFu));
	}
	s.q_pending = q;
	s.q_status = di;
	s.q_left = kind == 2u ? 13u : 7u;
}

/* ---- the EFU ------------------------------------------------------------------------------- */

RC_GPU_FN void rc_g_efu_set(RC_GPU_STATE s, uint v, uint lat)
{
	rc_vu1_waitp(s);
	s.p_pending = v;
	s.p_left = lat;
}
RC_GPU_FN uint rc_g_efu_div(uint a, uint b)
{
	if ((b & 0x7F800000u) == 0u) return ((a ^ b) & 0x80000000u) | 0x7FFFFFFFu;
	return rc_g_div(rc_g_clamp1(a), rc_g_clamp1(b));
}
/* The series of rc_helpers/vu_efu.h (the VU User's Manual's EATAN, ESIN and EEXP), evaluated in
 * the same order with this file's arithmetic. A copy, not an #include: hosts compile this text at
 * run time. Keep the two in step. */
RC_GPU_FN uint rc_g_efu_atan(uint t)  /* pi/4 + T1 t + T2 t^3 + ... + T8 t^15 */
{
	const uint T[8] = {0x3F7FFFF5u, 0xBEAAA61Cu, 0x3E4C40A6u, 0xBE0E6C63u,
	                   0x3DC577DFu, 0xBD6501C4u, 0x3CB31652u, 0xBB84D7E7u};
	const uint t2 = rc_g_mul(t, t);
	uint power = t, sum = rc_g_mul(T[0], t);
	for (uint k = 1u; k < 8u; ++k) {
		power = rc_g_mul(power, t2);
		sum = rc_g_add(sum, rc_g_mul(T[k], power));
	}
	return rc_g_add(sum, 0x3F490FDAu);
}
RC_GPU_FN uint rc_g_efu_sin(uint x)  /* x + S1 x^3 + S2 x^5 + S3 x^7 + S4 x^9 */
{
	const uint S[4] = {0xBE2AAAA4u, 0x3C08873Eu, 0xB94FB21Fu, 0x362E9C14u};
	const uint x2 = rc_g_mul(x, x);
	uint power = x, sum = x;
	for (uint k = 0u; k < 4u; ++k) {
		power = rc_g_mul(power, x2);
		sum = rc_g_add(sum, rc_g_mul(S[k], power));
	}
	return sum;
}
RC_GPU_FN uint rc_g_efu_exp(uint x)  /* 1 / (1 + E1 x + ... + E6 x^6)^4 */
{
	const uint E[6] = {0x3E7FFFA8u, 0x3D0007F4u, 0x3B29D3FFu, 0x3933E553u, 0x36B63510u, 0x353961ACu};
	uint power = x, sum = rc_g_mul(E[0], x);
	for (uint k = 1u; k < 6u; ++k) {
		power = rc_g_mul(power, x);
		sum = rc_g_add(sum, rc_g_mul(E[k], power));
	}
	sum = rc_g_add(sum, 0x3F800000u);
	const uint sq = rc_g_mul(sum, sum);
	return rc_g_efu_div(0x3F800000u, rc_g_mul(sq, sq));
}
RC_GPU_OUTLINE void rc_vu1_efu(RC_GPU_STATE s, uint t3, uint fsr, uint fsf)
{
	const uint4 v = s.r.vf[fsr];
	const uint x = v.x, y = v.y, z = v.z, w = v.w, f = rc_g_lane(v, fsf);
	const uint cx = rc_g_clamp1(x), cy = rc_g_clamp1(y), cz = rc_g_clamp1(z), cw = rc_g_clamp1(w), cf = rc_g_clamp1(f);
	const uint sq = rc_g_add(rc_g_add(rc_g_mul(cx, cx), rc_g_mul(cy, cy)), rc_g_mul(cz, cz));
	switch (t3) {
	case 0x70u: rc_g_efu_set(s, sq, 11u); return;
	case 0x71u: rc_g_efu_set(s, rc_g_rcp(sq), 18u); return;
	case 0x72u: rc_g_efu_set(s, rc_g_sqrt(sq), 18u); return;
	case 0x73u: rc_g_efu_set(s, rc_g_rcp(rc_g_sqrt(sq)), 24u); return;
	case 0x76u: rc_g_efu_set(s, rc_g_add(rc_g_add(rc_g_add(cx, cy), cz), cw), 12u); return;
	case 0x78u: rc_g_efu_set(s, rc_g_sqrt(cf & 0x7FFFFFFFu), 12u); return;
	case 0x79u: rc_g_efu_set(s, rc_g_rcp(rc_g_sqrt(cf & 0x7FFFFFFFu)), 18u); return;
	case 0x7au: rc_g_efu_set(s, rc_g_rcp(cf), 12u); return;
	case 0x74u: rc_g_efu_set(s, rc_g_efu_atan(rc_g_efu_div(rc_g_add(y, x ^ 0x80000000u), rc_g_add(x, y))), 54u); return;
	case 0x75u: rc_g_efu_set(s, rc_g_efu_atan(rc_g_efu_div(rc_g_add(z, x ^ 0x80000000u), rc_g_add(x, z))), 54u); return;
	case 0x7cu: rc_g_efu_set(s, rc_g_efu_sin(f), 29u); return;
	case 0x7du: rc_g_efu_set(s, rc_g_efu_atan(rc_g_efu_div(rc_g_add(f, 0xBF800000u), rc_g_add(f, 0x3F800000u))), 54u); return;
	case 0x7eu: rc_g_efu_set(s, rc_g_efu_exp(f), 44u); return;
	default: return;
	}
}

/* ---- loads, stores, moves ------------------------------------------------------------------ */

RC_GPU_FN uint rc_g_word(uint byte) { return (byte & RC_VU1_DMASK) >> 2; }
RC_GPU_FN uint4 rc_g_ldq(RC_GPU_STATE s, uint byte)
{
	const uint w = rc_g_word(byte);
	return uint4(RC_GPU_MEMLD(s, w), RC_GPU_MEMLD(s, w + 1u), RC_GPU_MEMLD(s, w + 2u), RC_GPU_MEMLD(s, w + 3u));
}
RC_GPU_FN uint rc_vu1_ilw(RC_GPU_STATE s, uint byte, uint dest)
{
	const uint x = (dest >> 3) & 1u, y = (dest >> 2) & 1u, z = (dest >> 1) & 1u;
	const uint off = (x | y | z) != 0u ? ((z << 3) | (y << 2)) : 12u;
	return RC_GPU_MEMLD(s, rc_g_word(byte) + off / 4u);
}
RC_GPU_OUTLINE void rc_vu1_load(RC_GPU_STATE s, uint dest, uint t, uint byte)
{
	s.r.vf[t] = rc_g_setlanes(s.r.vf[t], rc_g_ldq(s, byte), dest);
}
RC_GPU_OUTLINE void rc_vu1_store(RC_GPU_STATE s, uint dest, uint fsr, uint byte)
{
	const uint w = rc_g_word(byte);
	const uint4 v = s.r.vf[fsr];
	for (uint l = 0u; l < 4u; ++l)
		if (rc_g_dest(dest, l) != 0u) RC_GPU_MEMST(s, w + l, rc_g_lane(v, l));
}
RC_GPU_FN void rc_vu1_iwstore(RC_GPU_STATE s, uint dest, uint byte, uint v)
{
	const uint w = rc_g_word(byte);
	for (uint l = 0u; l < 4u; ++l)
		if (rc_g_dest(dest, l) != 0u) RC_GPU_MEMST(s, w + l, v & 0xffffu);
}
RC_GPU_FN void rc_vu1_mfp(RC_GPU_STATE s, uint ft, uint dest)
{
	const uint p = s.r.vi[RC_VU1_P];
	s.r.vf[ft] = rc_g_setlanes(s.r.vf[ft], uint4(p, p, p, p), dest);
}
RC_GPU_FN void rc_vmove(RC_GPU_STATE s, uint ft, uint fs, uint dest) { s.r.vf[ft] = rc_g_setlanes(s.r.vf[ft], s.r.vf[fs], dest); }
RC_GPU_FN void rc_vmr32(RC_GPU_STATE s, uint ft, uint fs, uint dest)
{
	const uint4 v = s.r.vf[fs];
	s.r.vf[ft] = rc_g_setlanes(s.r.vf[ft], uint4(v.y, v.z, v.w, v.x), dest);
}
RC_GPU_FN void rc_vmfir(RC_GPU_STATE s, uint ft, uint is, uint dest)
{
	const uint v = uint(rc_vu1_vis16(s, is));
	s.r.vf[ft] = rc_g_setlanes(s.r.vf[ft], uint4(v, v, v, v), dest);
}
RC_GPU_FN void rc_vmtir(RC_GPU_STATE s, uint it, uint fs, uint fsf) { rc_vu1_viw(s, it, rc_g_lane(s.r.vf[fs], fsf)); }
RC_GPU_FN void rc_vabs(RC_GPU_STATE s, uint ft, uint fs, uint dest)
{
	s.r.vf[ft] = rc_g_setlanes(s.r.vf[ft], s.r.vf[fs] & uint4(0x7FFFFFFFu), dest);
}

/* ---- the integer-model ops of rc_helpers/vu0.h (fpu_model.h's CVT, MAX, MIN) -------------------- */

RC_GPU_FN uint rc_g_cvt_s(uint w)
{
	if (w == 0u) return 0u;
	const uint sign = w & 0x80000000u;
	const uint mag = sign != 0u ? 0u - w : w;
	const uint p = 31u - clz(mag);
	const uint sig = p > 23u ? mag >> (p - 23u) : mag << (23u - p);
	return sign | ((127u + p) << 23) | (sig & 0x007FFFFFu);
}
RC_GPU_FN uint rc_g_cvt_w(uint f)
{
	const uint e = (f >> 23) & 0xFFu;
	if ((f & 0x7F800000u) > 0x4E800000u) return (f & 0x80000000u) != 0u ? 0x80000000u : 0x7FFFFFFFu;
	if (e < 127u) return 0u;
	const uint m = 0x00800000u | (f & 0x007FFFFFu);
	const uint v = e >= 150u ? m << (e - 150u) : m >> (150u - e);
	return (f & 0x80000000u) != 0u ? 0u - v : v;
}
RC_GPU_FN uint rc_g_itof(uint w, uint k)
{
	const uint f = rc_g_cvt_s(w);
	return f != 0u ? f - (k << 23) : 0u;
}
RC_GPU_FN uint rc_g_ftoi(uint f, uint k)
{
	if (((f >> 23) & 0xFFu) + k >= 158u) return (f & 0x80000000u) != 0u ? 0x80000000u : 0x7FFFFFFFu;
	return rc_g_cvt_w(f + (k << 23));
}
RC_GPU_OUTLINE void rc_vu0_cvt(RC_GPU_STATE s, uint toint, uint k, uint dest, uint ft, uint fs)
{
	const uint4 v = s.r.vf[fs];
	uint4 o;
	for (uint l = 0u; l < 4u; ++l) o[l] = toint != 0u ? rc_g_ftoi(rc_g_lane(v, l), k) : rc_g_itof(rc_g_lane(v, l), k);
	s.r.vf[ft] = rc_g_setlanes(s.r.vf[ft], o, dest);
}
RC_GPU_FN uint rc_g_fmax(uint a, uint b)
{
	const int sa = int(a), sb = int(b);
	if (sa < 0 && sb < 0) return uint(sa < sb ? sa : sb);
	return uint(sa > sb ? sa : sb);
}
RC_GPU_FN uint rc_g_fmin(uint a, uint b)
{
	const int sa = int(a), sb = int(b);
	if (sa < 0 && sb < 0) return uint(sa > sb ? sa : sb);
	return uint(sa < sb ? sa : sb);
}
RC_GPU_OUTLINE void rc_vu0_minmax(RC_GPU_STATE s, uint ismax, uint dest, uint fd, uint fs, uint ft, uint bc)
{
	const uint4 a = s.r.vf[fs];
	uint4 b = s.r.vf[ft];
	if (bc != RC_VU_BC_NONE) {
		const uint v = bc == RC_VU_BC_I ? s.r.vi[RC_VU1_I] : rc_g_lane(b, bc & 3u);
		b = uint4(v, v, v, v);
	}
	uint4 o;
	for (uint l = 0u; l < 4u; ++l)
		o[l] = ismax != 0u ? rc_g_fmax(rc_g_lane(a, l), rc_g_lane(b, l)) : rc_g_fmin(rc_g_lane(a, l), rc_g_lane(b, l));
	s.r.vf[fd] = rc_g_setlanes(s.r.vf[fd], o, dest);
}
RC_GPU_OUTLINE void rc_vclip(RC_GPU_STATE s, uint fs, uint ft)
{
	const uint w = s.r.vf[ft].w;
	const int bound = int((w & 0x7F800000u) != 0u ? (w & 0x7FFFFFFFu) : 0x007FFFFFu);
	uint flag = s.r.vi[RC_VU1_CLIP] << 6;
	const uint4 v = s.r.vf[fs];
	for (uint l = 0u; l < 3u; ++l) {
		const uint x = rc_g_lane(v, l);
		if (int(x) > bound) flag |= 1u << (2u * l);
		if (int(x ^ 0x80000000u) > bound) flag |= 2u << (2u * l);
	}
	s.r.vi[RC_VU1_CLIP] = flag & 0xFFFFFFu;
}
/* R (VI20): VRINIT, VRXOR, VRGET, VRNEXT (vu0.h). */
RC_GPU_FN void rc_vrinit(RC_GPU_STATE s, uint fs, uint fsf) { s.r.vi[RC_VU1_R] = 0x3F800000u | (rc_g_lane(s.r.vf[fs], fsf) & 0x007FFFFFu); }
RC_GPU_FN void rc_vrxor(RC_GPU_STATE s, uint fs, uint fsf)
{
	s.r.vi[RC_VU1_R] = 0x3F800000u | ((s.r.vi[RC_VU1_R] ^ rc_g_lane(s.r.vf[fs], fsf)) & 0x007FFFFFu);
}
RC_GPU_FN void rc_vrget(RC_GPU_STATE s, uint ft, uint dest)
{
	const uint r = s.r.vi[RC_VU1_R];
	s.r.vf[ft] = rc_g_setlanes(s.r.vf[ft], uint4(r, r, r, r), dest);
}
RC_GPU_FN void rc_vrnext(RC_GPU_STATE s, uint ft, uint dest)
{
	uint r = s.r.vi[RC_VU1_R];
	const uint x = (r >> 4) & 1u, y = (r >> 22) & 1u;
	r = ((r << 1) ^ x ^ y);
	s.r.vi[RC_VU1_R] = (r & 0x7FFFFFu) | 0x3F800000u;
	rc_vrget(s, ft, dest);
}

/* ---- the host side: XTOP, XITOP, XGKICK --------------------------------------------------- */

RC_GPU_FN uint rc_vu1_xtop(RC_GPU_STATE s) { return s.top; }
RC_GPU_FN uint rc_vu1_xitop(RC_GPU_STATE s) { return s.itop; }
/* The packet from VI[is] * 16 to its EOP tag, with the 16 KiB wrap (rt_vu Vu1::xgkick), copied
 * into the thread's kick area as {qword count, qwords}. */
RC_GPU_OUTLINE void rc_vu1_xgkick(RC_GPU_STATE s, uint qaddr)
{
	const uint qm = 0x3ffu;
	uint a = qaddr & qm;
	const uint at = s.kick_used;
	uint n = 0u;
	uint o = at + 1u;
	for (uint guard = 0u; guard <= qm;) {
		const uint t0 = RC_GPU_MEMLD(s, a * 4u), t1 = RC_GPU_MEMLD(s, a * 4u + 1u);
		const uint t2 = RC_GPU_MEMLD(s, a * 4u + 2u), t3 = RC_GPU_MEMLD(s, a * 4u + 3u);
		if (o + 4u <= s.kick_cap) {
			RC_GPU_KICKST(s, o, t0); RC_GPU_KICKST(s, o + 1u, t1); RC_GPU_KICKST(s, o + 2u, t2); RC_GPU_KICKST(s, o + 3u, t3);
		}
		o += 4u;
		++n;
		a = (a + 1u) & qm;
		++guard;
		const uint nloop = t0 & 0x7fffu;
		const uint eop = (t0 >> 15) & 1u;
		const uint flg = (t1 >> 26) & 3u;
		uint nreg = t1 >> 28;
		if (nreg == 0u) nreg = 16u;
		uint q = flg == 0u ? nloop * nreg : flg == 1u ? (nloop * nreg + 1u) / 2u : nloop;
		for (; q != 0u && guard <= qm; --q, ++guard) {
			if (o + 4u <= s.kick_cap) {
				RC_GPU_KICKST(s, o, RC_GPU_MEMLD(s, a * 4u));
				RC_GPU_KICKST(s, o + 1u, RC_GPU_MEMLD(s, a * 4u + 1u));
				RC_GPU_KICKST(s, o + 2u, RC_GPU_MEMLD(s, a * 4u + 2u));
				RC_GPU_KICKST(s, o + 3u, RC_GPU_MEMLD(s, a * 4u + 3u));
			}
			o += 4u;
			++n;
			a = (a + 1u) & qm;
		}
		if (eop != 0u) break;
	}
	if (o > s.kick_cap) {
		s.kick_overflow = 1u;
		return;
	}
	RC_GPU_KICKST(s, at, n);
	s.kick_used = o;
	++s.kicks;
}

#endif /* RC_VU1_GPU_H */
