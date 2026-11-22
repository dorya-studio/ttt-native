/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * rc_vu1_aot.h -- VU1 micro mode ahead of time (N6): the state and
 * helpers that the C from rc-vucodegen calls, and the table a VU1 module exports.
 *
 * The semantics are rt_vu's Tier C (runtime/vu/README.md "Tier C"), op for op: the same
 * float32x4 FMAC with the operand clamp, the adder's guard mask and the host's round-toward-zero
 * and flush-to-zero modes (set by rt_vu's Vu1::run_aot around the call); the same deferred
 * MAC/STATUS record (pend); the same Q and P latency counters; the Tier A helpers of
 * rc_helpers/vu0.h for MAX/MINI, ITOF/FTOI, ABS, CLIP, the moves and the R ops. Only the decode,
 * the dispatch and the pair merge move to translation time.
 *
 * A module is a shared library that exports
 *     const RcVu1Entry rc_vu1_table[];  const uint32_t rc_vu1_table_count;
 * (a VU0 module, rc-vucodegen --vu0, exports the same layout as rc_vu0_table, rc_vu0_table_count
 * and rc_vu0_abi; its code runs on VU0's 4 KiB memories and on the EE context's VU0 registers
 * in place, which is what macro mode reads afterwards).
 * One entry per (code hash, entry PC): hash is rc_vu1_code_hash over the pairs at pcs[0..npcs)
 * (byte addresses) as micro memory holds them when the function was generated; the runtime calls
 * fn only while micro memory still holds those words.
 */
#ifndef RC_VU1_AOT_H
#define RC_VU1_AOT_H

#include <stdint.h>

/* No <string.h>: a VU module is freestanding (compiled on the player's machine with only
 * the bundled clang), so copies and clears use __builtin_memcpy and __builtin_memset (fixed sizes, inlined). */
#include "rc_abi.h"
#include "rc_helpers/vu0.h"
#include "rc_helpers/vu_efu.h"

#pragma clang fp contract(off)

#define RC_VU1_ABI 1u

/* The module's exported table symbols: a DLL exports only what is marked (Windows). */
#if defined(_WIN32)
#define RC_VU1_EXPORT __declspec(dllexport)
#else
#define RC_VU1_EXPORT __attribute__((visibility("default")))
#endif

#define RC_VU1_STATUS 16u
#define RC_VU1_MAC 17u
#define RC_VU1_CLIP 18u
#define RC_VU1_I 21u
#define RC_VU1_Q 22u
#define RC_VU1_P 23u
#define RC_VU1_TPC 26u
#define RC_VU1_FLTMAX 0x7F7FFFFFu
/* The data memory's address mask (qword aligned): VU1's 16 KiB by default; a VU0 module
 * (rc-vucodegen --vu0) defines it as 0xff0u (4 KiB) before including this header. */
#ifndef RC_VU1_DMASK
#define RC_VU1_DMASK 0x3ff0u
#endif

/* The state of a call (RcVu1Aot, with RcVu1Pend, rt_vu's deferred MAC/STATUS), the function
 * type RcVu1Fn and its results RC_VU1_END / RC_VU1_EXIT are in rc_abi.h since translator 0.4.3:
 * an EE module's direct VU0 calls (RcVu0Direct) pass the same state. */
typedef struct RcVu1Entry {
	uint64_t hash;
	uint32_t entry_pc; /* byte address */
	uint32_t npcs;
	const uint16_t *pcs;
	RcVu1Fn fn;
} RcVu1Entry;

/* FNV-1a 64 over (pc, lower word, upper word) of each listed pair, little-endian. */
static inline uint64_t rc_vu1_code_hash(const uint8_t *micro, const uint16_t *pcs, uint32_t n)
{
	uint64_t h = 0xcbf29ce484222325ull;
	for (uint32_t i = 0; i < n; ++i) {
		uint8_t b[10];
		b[0] = (uint8_t)pcs[i];
		b[1] = (uint8_t)(pcs[i] >> 8);
		__builtin_memcpy(b + 2, micro + (pcs[i] & 0x3ff8u), 8);
		for (int k = 0; k < 10; ++k) {
			h ^= b[k];
			h *= 0x100000001b3ull;
		}
	}
	return h;
}

#define RC_VU1_INLINE static inline __attribute__((always_inline))
#define RC_VU1_OUTLINE static __attribute__((noinline, unused))

/* ---- Tier C arithmetic (vu.cpp's clamp4, add_guarded, fmac_c, fdiv_c, flush_flags) ---------- */

RC_VU1_INLINE rc_vu_u32x4 rc_vu1_ld(const rc_u128 *v)
{
	rc_vu_u32x4 r;
	__builtin_memcpy(&r, v, 16);
	return r;
}
RC_VU1_INLINE void rc_vu1_st(rc_u128 *v, rc_vu_u32x4 x) { __builtin_memcpy(v, &x, 16); }
RC_VU1_INLINE rc_vu_u32x4 rc_vu1_clamp4(rc_vu_u32x4 x)
{
	const rc_vu_u32x4 m = (rc_vu_u32x4)((x & 0x7FFFFFFFu) > RC_VU1_FLTMAX);
	return (m & ((x & 0x80000000u) | RC_VU1_FLTMAX)) | (~m & x);
}
RC_VU1_INLINE rc_vu_f32x4 rc_vu1_asf(rc_vu_u32x4 x)
{
	rc_vu_f32x4 r;
	__builtin_memcpy(&r, &x, 16);
	return r;
}
RC_VU1_INLINE rc_vu_u32x4 rc_vu1_asu(rc_vu_f32x4 x)
{
	rc_vu_u32x4 r;
	__builtin_memcpy(&r, &x, 16);
	return r;
}
RC_VU1_INLINE rc_vu_f32x4 rc_vu1_add_guarded(rc_vu_f32x4 fa, rc_vu_f32x4 fb, int sub)
{
	rc_vu_u32x4 a = rc_vu1_asu(fa), b = rc_vu1_asu(fb);
	const rc_vu_u32x4 ea = (a >> 23) & 0xFFu, eb = (b >> 23) & 0xFFu;
	const rc_vu_s32x4 diff = (rc_vu_s32x4)ea - (rc_vu_s32x4)eb;
	const rc_vu_u32x4 ones = {~0u, ~0u, ~0u, ~0u};
	const rc_vu_s32x4 sb = (diff - 1) & ~((diff - 1) >> 31), sa = (-diff - 1) & ~((-diff - 1) >> 31);
	const rc_vu_u32x4 far_b = (rc_vu_u32x4)(diff >= 25), far_a = (rc_vu_u32x4)(diff <= -25);
	const rc_vu_u32x4 mb = (far_b & 0x80000000u) | (~far_b & (ones << ((rc_vu_u32x4)sb & 31u)));
	const rc_vu_u32x4 ma = (far_a & 0x80000000u) | (~far_a & (ones << ((rc_vu_u32x4)sa & 31u)));
	a &= ma;
	b &= mb;
	return sub ? rc_vu1_asf(a) - rc_vu1_asf(b) : rc_vu1_asf(a) + rc_vu1_asf(b);
}
RC_VU1_INLINE uint32_t rc_vu1_clamp1(uint32_t x) { return (x & 0x7FFFFFFFu) > RC_VU1_FLTMAX ? (x & 0x80000000u) | RC_VU1_FLTMAX : x; }
RC_VU1_INLINE float rc_vu1_f1(uint32_t x)
{
	float f;
	__builtin_memcpy(&f, &x, 4);
	return f;
}
RC_VU1_INLINE uint32_t rc_vu1_u1(float f)
{
	uint32_t x;
	__builtin_memcpy(&x, &f, 4);
	return x;
}

/* The FMAC (fmac_c). live = 0: a later FMAC replaces the result record before anything reads
 * it (rc-vucodegen's liveness), so only the sticky input is kept. */
RC_VU1_INLINE void rc_vu1_fmac(RcVu1Aot *s, uint32_t kind, uint32_t dest, uint32_t to, uint32_t fsr, uint32_t ftr,
                               uint32_t bc, int live)
{
	RcVu0 *r = &s->ee->vu0;
	rc_vu_u32x4 a = rc_vu1_ld(&r->vf[fsr]), b = rc_vu1_ld(&r->vf[ftr]);
	rc_vu_f32x4 fa, fb, x;
	rc_vu_u32x4 out, sel, mag, cause, stk;
	if (bc == RC_VU_BC_OP) {
		a = __builtin_shufflevector(a, a, 1, 2, 0, 3);
		b = __builtin_shufflevector(b, (rc_vu_u32x4){0u, 0u, 0u, 0u}, 2, 0, 1, 4);
	} else if (bc != RC_VU_BC_NONE) {
		const uint32_t v = bc == RC_VU_BC_I ? r->vi[RC_VU1_I] : bc == RC_VU_BC_Q ? r->vi[RC_VU1_Q] : b[bc & 3u];
		b = (rc_vu_u32x4){v, v, v, v};
	}
	fa = rc_vu1_asf(rc_vu1_clamp4(a));
	fb = rc_vu1_asf(rc_vu1_clamp4(b));
	switch (kind) {
	case RC_VU_ADD: x = rc_vu1_add_guarded(fa, fb, 0); break;
	case RC_VU_SUB: x = rc_vu1_add_guarded(fa, fb, 1); break;
	case RC_VU_MUL: x = fa * fb; break;
	default: {
		const rc_vu_f32x4 p = fa * fb, acc = rc_vu1_asf(rc_vu1_clamp4(rc_vu1_ld(&r->acc)));
		x = rc_vu1_add_guarded(acc, p, kind == RC_VU_MSUB);
		break;
	}
	}
	out = rc_vu1_asu(x);
	sel = (rc_vu_u32x4)(((rc_vu_u32x4){dest >> 3, dest >> 2, dest >> 1, dest} & 1u) != 0u);
	if (to != 0u) {
		rc_u128 *t = to == RC_VU_TO_ACC ? &r->acc : &r->vf[to & 31u];
		rc_vu1_st(t, (sel & out) | (~sel & rc_vu1_ld(t)));
	}
	mag = out & 0x7FFFFFFFu;
	cause = ((rc_vu_u32x4)(mag == 0u) & 1u) | ((out >> 31) << 1) | ((rc_vu_u32x4)(mag == RC_VU1_FLTMAX) & 8u);
	__builtin_memcpy(&stk, s->pend.stk, 16);
	stk |= sel & cause;
	__builtin_memcpy(s->pend.stk, &stk, 16);
	if (live) {
		__builtin_memcpy(s->pend.w, &out, 16);
		s->pend.dest = dest;
	}
	s->pend.valid = 1u;
}

RC_VU1_INLINE void rc_vu1_flush_flags(RcVu1Aot *s)
{
	uint32_t mac = 0, cause, sticky;
	RcVu0 *r;
	if (!s->pend.valid) return;
	s->pend.valid = 0;
	for (unsigned l = 0; l < 4; ++l) {
		uint32_t w, a, nib;
		if (!rc_vu_dest(s->pend.dest, l)) continue;
		w = s->pend.w[l];
		a = w & 0x7FFFFFFFu;
		nib = a == 0 ? 0x0001u : a == RC_VU1_FLTMAX ? 0x1000u : 0u;
		if (w & 0x80000000u) nib |= 0x0010u;
		mac |= nib << (3u - l);
	}
	cause = ((mac & 0x000Fu) ? 1u : 0u) | ((mac & 0x00F0u) ? 2u : 0u) | ((mac & 0xF000u) ? 8u : 0u);
	sticky = cause | s->pend.stk[0] | s->pend.stk[1] | s->pend.stk[2] | s->pend.stk[3];
	__builtin_memset(s->pend.stk, 0, sizeof s->pend.stk);
	r = &s->ee->vu0;
	r->vi[RC_VU1_MAC] = mac;
	r->vi[RC_VU1_STATUS] = (r->vi[RC_VU1_STATUS] & 0xFF0u) | cause | (sticky << 6);
}

RC_VU1_INLINE void rc_vu1_finish_q(RcVu1Aot *s)
{
	RcVu0 *r = &s->ee->vu0;
	if (!s->q_left) return;
	s->q_left = 0;
	rc_vu1_flush_flags(s);
	r->vi[RC_VU1_Q] = s->q_pending;
	r->vi[RC_VU1_STATUS] = (r->vi[RC_VU1_STATUS] & 0xFCFu) | s->q_status | (s->q_status << 6);
}
RC_VU1_INLINE void rc_vu1_finish_p(RcVu1Aot *s)
{
	if (!s->p_left) return;
	s->p_left = 0;
	s->ee->vu0.vi[RC_VU1_P] = s->p_pending;
}
/* One pair's cycle (Vu1::tick(1)). */
RC_VU1_INLINE void rc_vu1_tick(RcVu1Aot *s)
{
	++s->cycles;
	++s->pairs;
	if (s->q_left) {
		if (s->q_left <= 1u) rc_vu1_finish_q(s); else --s->q_left;
	}
	if (s->p_left) {
		if (s->p_left <= 1u) rc_vu1_finish_p(s); else --s->p_left;
	}
}
RC_VU1_INLINE void rc_vu1_waitq(RcVu1Aot *s)
{
	if (s->q_left) {
		s->cycles += s->q_left;
		s->q_stalls += s->q_left;
		rc_vu1_finish_q(s);
	}
}
RC_VU1_INLINE void rc_vu1_waitp(RcVu1Aot *s)
{
	if (s->p_left) {
		s->cycles += s->p_left;
		s->p_stalls += s->p_left;
		rc_vu1_finish_p(s);
	}
}
/* DIV (0), SQRT (1), RSQRT (2): fdiv_c, then Q after 7 / 7 / 13 cycles. */
RC_VU1_INLINE void rc_vu1_fdiv(RcVu1Aot *s, uint32_t kind, uint32_t fsr, uint32_t fsf, uint32_t ftr, uint32_t ftf)
{
	RcVu0 *r;
	uint32_t a, b, di = 0u, q;
	rc_vu1_waitq(s);
	r = &s->ee->vu0;
	a = rc_vu1_clamp1(rc_vu_lane(&r->vf[fsr], fsf));
	b = rc_vu1_clamp1(rc_vu_lane(&r->vf[ftr], ftf));
	if (kind != RC_VU_DIV && (b & 0x80000000u)) di = 0x10u;
	if (kind == RC_VU_SQRT) {
		q = rc_vu1_u1(__builtin_sqrtf(rc_vu1_f1(b & 0x7FFFFFFFu)));
	} else if ((b & 0x7F800000u) == 0u) {
		di |= (a & 0x7F800000u) == 0u ? 0x10u : 0x20u;
		q = ((kind == RC_VU_DIV ? a ^ b : a) & 0x80000000u) | RC_VU1_FLTMAX;
	} else {
		const float d = kind == RC_VU_DIV ? rc_vu1_f1(b) : __builtin_sqrtf(rc_vu1_f1(b & 0x7FFFFFFFu));
		q = rc_vu1_u1(rc_vu1_f1(a) / d);
	}
	s->q_pending = q;
	s->q_status = di;
	s->q_left = kind == 2u ? 13u : 7u;
}

/* ---- the EFU (vu.cpp's efu(): Tier C forms, the series from rc_helpers/vu_efu.h) ------------ */

RC_VU1_INLINE void rc_vu1_efu_set(RcVu1Aot *s, uint32_t v, uint32_t lat)
{
	rc_vu1_waitp(s);
	s->p_pending = v;
	s->p_left = lat;
}
RC_VU1_INLINE uint32_t rc_vu1_rcp(float d)
{
	return d == 0.0f ? rc_vu1_u1(__builtin_copysignf(rc_vu1_f1(RC_VU1_FLTMAX), d)) : rc_vu1_u1(1.0f / d);
}
/* t3 = the lower T3 selector 0x70-0x7e (vu.cpp lower(), Tier C branch first). */
RC_VU1_INLINE void rc_vu1_efu(RcVu1Aot *s, uint32_t t3, uint32_t fsr, uint32_t fsf)
{
	const rc_u128 *v = &s->ee->vu0.vf[fsr];
	const uint32_t x = rc_vu_lane(v, 0), y = rc_vu_lane(v, 1), z = rc_vu_lane(v, 2), w = rc_vu_lane(v, 3);
	const uint32_t f = rc_vu_lane(v, fsf);
	const float fx = rc_vu1_f1(rc_vu1_clamp1(x)), fy = rc_vu1_f1(rc_vu1_clamp1(y)), fz = rc_vu1_f1(rc_vu1_clamp1(z));
	const float fw = rc_vu1_f1(rc_vu1_clamp1(w)), ff = rc_vu1_f1(rc_vu1_clamp1(f));
	const float sq = fx * fx + fy * fy + fz * fz;
	switch (t3) {
	case 0x70: rc_vu1_efu_set(s, rc_vu1_u1(sq), 11); return;
	case 0x71: rc_vu1_efu_set(s, rc_vu1_rcp(sq), 18); return;
	case 0x72: rc_vu1_efu_set(s, rc_vu1_u1(__builtin_sqrtf(sq)), 18); return;
	case 0x73: rc_vu1_efu_set(s, rc_vu1_rcp(__builtin_sqrtf(sq)), 24); return;
	case 0x76: rc_vu1_efu_set(s, rc_vu1_u1(((fx + fy) + fz) + fw), 12); return;
	case 0x78: rc_vu1_efu_set(s, rc_vu1_u1(__builtin_sqrtf(__builtin_fabsf(ff))), 12); return;
	case 0x79: rc_vu1_efu_set(s, rc_vu1_rcp(__builtin_sqrtf(__builtin_fabsf(ff))), 18); return;
	case 0x7a: rc_vu1_efu_set(s, rc_vu1_rcp(ff), 12); return;
	case 0x74: case 0x75: case 0x7c: case 0x7d: case 0x7e:  /* EATANxy/xz, ESIN, EATAN, EEXP */
		rc_vu1_efu_set(s, rc_vu_efu_model(t3, x, y, z, w, f), rc_vu_efu_latency(t3));
		return;
	default: return;
	}
}

/* ---- lower-op helpers ---------------------------------------------------------------------- */

RC_VU1_INLINE void rc_vu1_viw(RcVu1Aot *s, uint32_t i, uint32_t v)
{
	if (i) s->ee->vu0.vi[i] = (s->ee->vu0.vi[i] & 0xffff0000u) | (v & 0xffffu);
}
RC_VU1_INLINE uint32_t rc_vu1_vi16(RcVu1Aot *s, uint32_t i) { return s->ee->vu0.vi[i] & 0xffffu; }
RC_VU1_INLINE int32_t rc_vu1_vis16(RcVu1Aot *s, uint32_t i) { return (int32_t)(int16_t)(uint16_t)s->ee->vu0.vi[i]; }
RC_VU1_INLINE uint32_t *rc_vu1_mem(RcVu1Aot *s, uint32_t byte) { return (uint32_t *)(s->data + (byte & RC_VU1_DMASK)); }
/* ILW/ILWR: the word of lane `dest` (one lane bit) at byte address `byte`. */
RC_VU1_INLINE uint32_t rc_vu1_ilw(RcVu1Aot *s, uint32_t byte, uint32_t dest) { return rc_vu1_mem(s, byte)[rc_vu_ilw_offset(dest) / 4u]; }
RC_VU1_INLINE void rc_vu1_load(RcVu1Aot *s, uint32_t dest, uint32_t t, uint32_t byte)
{
	const uint32_t *p = rc_vu1_mem(s, byte);
	if (dest == 15u) {
		__builtin_memcpy(&s->ee->vu0.vf[t], p, 16);
		return;
	}
	for (unsigned l = 0; l < 4; ++l)
		if (rc_vu_dest(dest, l)) rc_vu_set_lane(&s->ee->vu0.vf[t], l, p[l]);
}
RC_VU1_INLINE void rc_vu1_store(RcVu1Aot *s, uint32_t dest, uint32_t fsr, uint32_t byte)
{
	uint32_t *p = rc_vu1_mem(s, byte);
	if (dest == 15u) {
		__builtin_memcpy(p, &s->ee->vu0.vf[fsr], 16);
		return;
	}
	for (unsigned l = 0; l < 4; ++l)
		if (rc_vu_dest(dest, l)) p[l] = rc_vu_lane(&s->ee->vu0.vf[fsr], l);
}
RC_VU1_INLINE void rc_vu1_iwstore(RcVu1Aot *s, uint32_t dest, uint32_t byte, uint32_t v)
{
	uint32_t *p = rc_vu1_mem(s, byte);
	for (unsigned l = 0; l < 4; ++l)
		if (rc_vu_dest(dest, l)) p[l] = v & 0xffffu;
}
RC_VU1_INLINE void rc_vu1_mfp(RcVu1Aot *s, uint32_t ft, uint32_t dest)
{
	for (unsigned l = 0; l < 4; ++l)
		if (rc_vu_dest(dest, l)) rc_vu_set_lane(&s->ee->vu0.vf[ft], l, s->ee->vu0.vi[RC_VU1_P]);
}

/* ---- the pair merge where both halves touch the same registers (vu.cpp exec_pair) ----------- */

typedef struct RcVu1Merge {
	rc_u128 od, ot, oa, nd, nt, na;
	uint32_t ost, omac, oclip, nst, nmac, nclip, wd, wt;
	RcVu1Pend op, np;
} RcVu1Merge;
RC_VU1_INLINE void rc_vu1_merge_begin(RcVu1Aot *s, RcVu1Merge *m, uint32_t wd, uint32_t wt)
{
	RcVu0 *r = &s->ee->vu0;
	m->wd = wd;
	m->wt = wt;
	m->od = r->vf[wd];
	m->ot = r->vf[wt];
	m->oa = r->acc;
	m->ost = r->vi[RC_VU1_STATUS];
	m->omac = r->vi[RC_VU1_MAC];
	m->oclip = r->vi[RC_VU1_CLIP];
	m->op = s->pend;
	__builtin_memset(&s->pend, 0, sizeof s->pend);
}
RC_VU1_INLINE void rc_vu1_merge_mid(RcVu1Aot *s, RcVu1Merge *m)
{
	RcVu0 *r = &s->ee->vu0;
	m->np = s->pend;
	s->pend = m->op;
	m->nd = r->vf[m->wd];
	m->nt = r->vf[m->wt];
	m->na = r->acc;
	m->nst = r->vi[RC_VU1_STATUS];
	m->nmac = r->vi[RC_VU1_MAC];
	m->nclip = r->vi[RC_VU1_CLIP];
	r->vf[m->wt] = m->ot;
	r->vf[m->wd] = m->od;
	r->acc = m->oa;
	r->vi[RC_VU1_STATUS] = m->ost;
	r->vi[RC_VU1_MAC] = m->omac;
	r->vi[RC_VU1_CLIP] = m->oclip;
}
RC_VU1_INLINE int rc_vu1_differs(const rc_u128 *x, const rc_u128 *y) { return x->lo != y->lo || x->hi != y->hi; }
RC_VU1_INLINE void rc_vu1_merge_end(RcVu1Aot *s, RcVu1Merge *m)
{
	RcVu0 *r = &s->ee->vu0;
	if (m->wd && rc_vu1_differs(&m->nd, &m->od)) r->vf[m->wd] = m->nd;
	if (m->wt && rc_vu1_differs(&m->nt, &m->ot)) r->vf[m->wt] = m->nt;
	if (rc_vu1_differs(&m->na, &m->oa)) r->acc = m->na;
	if (m->nst != m->ost) r->vi[RC_VU1_STATUS] = m->nst;
	if (m->nmac != m->omac) r->vi[RC_VU1_MAC] = m->nmac;
	if (m->nclip != m->oclip) r->vi[RC_VU1_CLIP] = m->nclip;
	if (m->np.valid) {
		uint32_t stk[4];
		for (unsigned l = 0; l < 4; ++l) stk[l] = s->pend.stk[l] | m->np.stk[l];
		s->pend = m->np;
		__builtin_memcpy(s->pend.stk, stk, sizeof stk);
	}
}

#endif
