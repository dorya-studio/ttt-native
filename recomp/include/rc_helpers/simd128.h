/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * simd128.h -- 128-bit vector operations for the MMI helpers (mmi.h): one interface, three
 * backends chosen when a module is compiled.
 *
 *   RC_SIMD_SCALAR (0)  portable C11 on the two 64-bit halves of an rc_u128. The reference:
 *                       the tests compare the other two with it bit for bit (recomp/tests/mmi/).
 *   RC_SIMD_SSE41  (1)  x86-64 with SSE4.1, the windows-x86_64 baseline (compile with -msse4.1).
 *   RC_SIMD_NEON   (2)  AArch64 Advanced SIMD (darwin-aarch64; always present on AArch64).
 *
 * -DRC_SIMD=0|1|2 selects one. Without it: NEON on AArch64, SSE4.1 when __SSE4_1__ is defined,
 * the scalar reference otherwise (an x86-64 module built without -msse4.1 is correct, only
 * slower). Each operation is defined by its scalar version; the comments give the SSE4.1 and
 * NEON instructions. Lanes count from the least significant end, as the EE's UL[]/US[]/UC[]
 * views of a GPR do (pcsx2/R5900.h:22-33); host and EE are both little-endian, so an
 * rc_u128 in memory is the register's 16 bytes in order.
 *
 * Freestanding: rc_base.h (<stdint.h>) and the compiler's intrinsic headers, which need no
 * libc under -ffreestanding. Shift counts are already reduced by the caller (0 to width - 1).
 */
#ifndef RC_SIMD128_H
#define RC_SIMD128_H

#include "rc_base.h"

#define RC_SIMD_SCALAR 0
#define RC_SIMD_SSE41 1
#define RC_SIMD_NEON 2

#ifndef RC_SIMD
#if defined(__aarch64__) && defined(__ARM_NEON)
#define RC_SIMD RC_SIMD_NEON
#elif defined(__x86_64__) && defined(__SSE4_1__)
#define RC_SIMD RC_SIMD_SSE41
#else
#define RC_SIMD RC_SIMD_SCALAR
#endif
#endif

#if RC_SIMD == RC_SIMD_SSE41
#if !defined(__SSE4_1__)
#error "simd128.h: RC_SIMD=1 (SSE4.1) needs -msse4.1"
#endif
#include <smmintrin.h>
#elif RC_SIMD == RC_SIMD_NEON
#if !defined(__aarch64__) || !defined(__ARM_NEON)
#error "simd128.h: RC_SIMD=2 (NEON) needs an AArch64 target"
#endif
#include <arm_neon.h>
#elif RC_SIMD != RC_SIMD_SCALAR
#error "simd128.h: RC_SIMD must be 0 (scalar), 1 (SSE4.1) or 2 (NEON)"
#endif

/* ---- lanes of an rc_u128 (all backends) ---------------------------------------------------- */

/* Lane i (0 = least significant) of width bits (8, 16, 32 or 64), zero-extended. */
RC_INLINE uint64_t rc_u128_lane(rc_u128 v, unsigned bits, unsigned i)
{
	const unsigned per = 64u / bits;
	const uint64_t half = i < per ? v.lo : v.hi;
	const uint64_t mask = bits == 64u ? ~0ull : (1ull << bits) - 1u;
	return (half >> ((i % per) * bits)) & mask;
}

RC_INLINE void rc_u128_set_lane(rc_u128 *v, unsigned bits, unsigned i, uint64_t x)
{
	const unsigned per = 64u / bits;
	uint64_t *half = i < per ? &v->lo : &v->hi;
	const uint64_t mask = bits == 64u ? ~0ull : (1ull << bits) - 1u;
	const unsigned sh = (i % per) * bits;
	*half = (*half & ~(mask << sh)) | ((x & mask) << sh);
}

/* A lane value (bits < 64) read as a two's-complement number. */
RC_INLINE int64_t rc_u128_lane_sx(uint64_t x, unsigned bits)
{
	return (int64_t)(x << (64u - bits)) >> (64u - bits);
}

#if RC_SIMD == RC_SIMD_SCALAR
/* ==== scalar reference ======================================================================== */

typedef rc_u128 rc_v128;

enum {
	RC_S_ADD, RC_S_SUB, RC_S_ADDS, RC_S_SUBS, RC_S_ADDUS, RC_S_SUBUS, RC_S_CEQ, RC_S_CGT,
	RC_S_MAX, RC_S_MIN, RC_S_ABSS, RC_S_SLL, RC_S_SRL, RC_S_SRA
};

/* One lane of width bits (8, 16 or 32) of a lane-wise operation; for the shifts b is the count. */
RC_INLINE uint64_t rc_s_lane(int op, unsigned bits, uint64_t a, uint64_t b)
{
	const uint64_t m = (1ull << bits) - 1u;
	const int64_t x = rc_u128_lane_sx(a, bits), y = rc_u128_lane_sx(b, bits);
	const int64_t top = (int64_t)(m >> 1), bottom = -top - 1;
	int64_t s;
	switch (op) {
	case RC_S_ADD: return (a + b) & m;
	case RC_S_SUB: return (a - b) & m;
	case RC_S_ADDS: s = x + y; break;
	case RC_S_SUBS: s = x - y; break;
	case RC_S_ADDUS: return a + b > m ? m : a + b;
	case RC_S_SUBUS: return a > b ? a - b : 0u;
	case RC_S_CEQ: return a == b ? m : 0u;
	case RC_S_CGT: return x > y ? m : 0u;
	case RC_S_MAX: return x > y ? a : b;
	case RC_S_MIN: return x < y ? a : b;
	case RC_S_ABSS: s = x < 0 ? -x : x; break;
	case RC_S_SLL: return (a << b) & m;
	case RC_S_SRL: return a >> b;
	case RC_S_SRA: return (uint64_t)(x >> b) & m;
	default: return 0u;
	}
	return (uint64_t)(s > top ? top : s < bottom ? bottom : s) & m;
}

RC_INLINE rc_v128 rc_s_map(int op, unsigned bits, rc_v128 a, rc_v128 b)
{
	rc_v128 r = {0u, 0u};
	for (unsigned i = 0; i < 128u / bits; ++i)
		rc_u128_set_lane(&r, bits, i, rc_s_lane(op, bits, rc_u128_lane(a, bits, i), rc_u128_lane(b, bits, i)));
	return r;
}

RC_INLINE rc_v128 rc_s_shift(int op, unsigned bits, rc_v128 a, unsigned n)
{
	rc_v128 r = {0u, 0u};
	for (unsigned i = 0; i < 128u / bits; ++i)
		rc_u128_set_lane(&r, bits, i, rc_s_lane(op, bits, rc_u128_lane(a, bits, i), n));
	return r;
}

/* {a[base], b[base], a[base + 1], b[base + 1], ...} with base 0 (low) or half the lanes (high). */
RC_INLINE rc_v128 rc_s_zip(unsigned bits, int high, rc_v128 a, rc_v128 b)
{
	const unsigned n = 128u / bits, base = high ? n / 2u : 0u;
	rc_v128 r = {0u, 0u};
	for (unsigned i = 0; i < n / 2u; ++i) {
		rc_u128_set_lane(&r, bits, 2u * i, rc_u128_lane(a, bits, base + i));
		rc_u128_set_lane(&r, bits, 2u * i + 1u, rc_u128_lane(b, bits, base + i));
	}
	return r;
}

/* {a[0], a[2], ..., b[0], b[2], ...} */
RC_INLINE rc_v128 rc_s_packev(unsigned bits, rc_v128 a, rc_v128 b)
{
	const unsigned n = 128u / bits;
	rc_v128 r = {0u, 0u};
	for (unsigned i = 0; i < n / 2u; ++i) {
		rc_u128_set_lane(&r, bits, i, rc_u128_lane(a, bits, 2u * i));
		rc_u128_set_lane(&r, bits, n / 2u + i, rc_u128_lane(b, bits, 2u * i));
	}
	return r;
}

RC_INLINE rc_v128 rc_v_ld(const rc_u128 *p) { return *p; }
RC_INLINE void rc_v_st(rc_u128 *p, rc_v128 v) { *p = v; }
RC_INLINE rc_v128 rc_v_dup32(uint32_t x)
{
	rc_v128 r;
	r.lo = r.hi = (uint64_t)x * 0x0000000100000001ull;
	return r;
}

RC_INLINE rc_v128 rc_v_add8(rc_v128 a, rc_v128 b) { return rc_s_map(RC_S_ADD, 8u, a, b); }
RC_INLINE rc_v128 rc_v_add16(rc_v128 a, rc_v128 b) { return rc_s_map(RC_S_ADD, 16u, a, b); }
RC_INLINE rc_v128 rc_v_add32(rc_v128 a, rc_v128 b) { return rc_s_map(RC_S_ADD, 32u, a, b); }
RC_INLINE rc_v128 rc_v_sub8(rc_v128 a, rc_v128 b) { return rc_s_map(RC_S_SUB, 8u, a, b); }
RC_INLINE rc_v128 rc_v_sub16(rc_v128 a, rc_v128 b) { return rc_s_map(RC_S_SUB, 16u, a, b); }
RC_INLINE rc_v128 rc_v_sub32(rc_v128 a, rc_v128 b) { return rc_s_map(RC_S_SUB, 32u, a, b); }
RC_INLINE rc_v128 rc_v_adds8(rc_v128 a, rc_v128 b) { return rc_s_map(RC_S_ADDS, 8u, a, b); }
RC_INLINE rc_v128 rc_v_adds16(rc_v128 a, rc_v128 b) { return rc_s_map(RC_S_ADDS, 16u, a, b); }
RC_INLINE rc_v128 rc_v_adds32(rc_v128 a, rc_v128 b) { return rc_s_map(RC_S_ADDS, 32u, a, b); }
RC_INLINE rc_v128 rc_v_subs8(rc_v128 a, rc_v128 b) { return rc_s_map(RC_S_SUBS, 8u, a, b); }
RC_INLINE rc_v128 rc_v_subs16(rc_v128 a, rc_v128 b) { return rc_s_map(RC_S_SUBS, 16u, a, b); }
RC_INLINE rc_v128 rc_v_subs32(rc_v128 a, rc_v128 b) { return rc_s_map(RC_S_SUBS, 32u, a, b); }
RC_INLINE rc_v128 rc_v_addus8(rc_v128 a, rc_v128 b) { return rc_s_map(RC_S_ADDUS, 8u, a, b); }
RC_INLINE rc_v128 rc_v_addus16(rc_v128 a, rc_v128 b) { return rc_s_map(RC_S_ADDUS, 16u, a, b); }
RC_INLINE rc_v128 rc_v_addus32(rc_v128 a, rc_v128 b) { return rc_s_map(RC_S_ADDUS, 32u, a, b); }
RC_INLINE rc_v128 rc_v_subus8(rc_v128 a, rc_v128 b) { return rc_s_map(RC_S_SUBUS, 8u, a, b); }
RC_INLINE rc_v128 rc_v_subus16(rc_v128 a, rc_v128 b) { return rc_s_map(RC_S_SUBUS, 16u, a, b); }
RC_INLINE rc_v128 rc_v_subus32(rc_v128 a, rc_v128 b) { return rc_s_map(RC_S_SUBUS, 32u, a, b); }
RC_INLINE rc_v128 rc_v_ceq8(rc_v128 a, rc_v128 b) { return rc_s_map(RC_S_CEQ, 8u, a, b); }
RC_INLINE rc_v128 rc_v_ceq16(rc_v128 a, rc_v128 b) { return rc_s_map(RC_S_CEQ, 16u, a, b); }
RC_INLINE rc_v128 rc_v_ceq32(rc_v128 a, rc_v128 b) { return rc_s_map(RC_S_CEQ, 32u, a, b); }
RC_INLINE rc_v128 rc_v_cgt8(rc_v128 a, rc_v128 b) { return rc_s_map(RC_S_CGT, 8u, a, b); }
RC_INLINE rc_v128 rc_v_cgt16(rc_v128 a, rc_v128 b) { return rc_s_map(RC_S_CGT, 16u, a, b); }
RC_INLINE rc_v128 rc_v_cgt32(rc_v128 a, rc_v128 b) { return rc_s_map(RC_S_CGT, 32u, a, b); }
RC_INLINE rc_v128 rc_v_max16(rc_v128 a, rc_v128 b) { return rc_s_map(RC_S_MAX, 16u, a, b); }
RC_INLINE rc_v128 rc_v_max32(rc_v128 a, rc_v128 b) { return rc_s_map(RC_S_MAX, 32u, a, b); }
RC_INLINE rc_v128 rc_v_min16(rc_v128 a, rc_v128 b) { return rc_s_map(RC_S_MIN, 16u, a, b); }
RC_INLINE rc_v128 rc_v_min32(rc_v128 a, rc_v128 b) { return rc_s_map(RC_S_MIN, 32u, a, b); }
RC_INLINE rc_v128 rc_v_abss16(rc_v128 a) { return rc_s_map(RC_S_ABSS, 16u, a, a); }
RC_INLINE rc_v128 rc_v_abss32(rc_v128 a) { return rc_s_map(RC_S_ABSS, 32u, a, a); }
RC_INLINE rc_v128 rc_v_sll16(rc_v128 a, unsigned n) { return rc_s_shift(RC_S_SLL, 16u, a, n); }
RC_INLINE rc_v128 rc_v_srl16(rc_v128 a, unsigned n) { return rc_s_shift(RC_S_SRL, 16u, a, n); }
RC_INLINE rc_v128 rc_v_sra16(rc_v128 a, unsigned n) { return rc_s_shift(RC_S_SRA, 16u, a, n); }
RC_INLINE rc_v128 rc_v_sll32(rc_v128 a, unsigned n) { return rc_s_shift(RC_S_SLL, 32u, a, n); }
RC_INLINE rc_v128 rc_v_srl32(rc_v128 a, unsigned n) { return rc_s_shift(RC_S_SRL, 32u, a, n); }
RC_INLINE rc_v128 rc_v_sra32(rc_v128 a, unsigned n) { return rc_s_shift(RC_S_SRA, 32u, a, n); }

RC_INLINE rc_v128 rc_v_and(rc_v128 a, rc_v128 b)
{
	rc_v128 r;
	r.lo = a.lo & b.lo;
	r.hi = a.hi & b.hi;
	return r;
}
RC_INLINE rc_v128 rc_v_or(rc_v128 a, rc_v128 b)
{
	rc_v128 r;
	r.lo = a.lo | b.lo;
	r.hi = a.hi | b.hi;
	return r;
}
RC_INLINE rc_v128 rc_v_xor(rc_v128 a, rc_v128 b)
{
	rc_v128 r;
	r.lo = a.lo ^ b.lo;
	r.hi = a.hi ^ b.hi;
	return r;
}
RC_INLINE rc_v128 rc_v_nor(rc_v128 a, rc_v128 b)
{
	rc_v128 r;
	r.lo = ~(a.lo | b.lo);
	r.hi = ~(a.hi | b.hi);
	return r;
}

RC_INLINE rc_v128 rc_v_ziplo8(rc_v128 a, rc_v128 b) { return rc_s_zip(8u, 0, a, b); }
RC_INLINE rc_v128 rc_v_ziplo16(rc_v128 a, rc_v128 b) { return rc_s_zip(16u, 0, a, b); }
RC_INLINE rc_v128 rc_v_ziplo32(rc_v128 a, rc_v128 b) { return rc_s_zip(32u, 0, a, b); }
RC_INLINE rc_v128 rc_v_ziplo64(rc_v128 a, rc_v128 b) { return rc_s_zip(64u, 0, a, b); }
RC_INLINE rc_v128 rc_v_ziphi8(rc_v128 a, rc_v128 b) { return rc_s_zip(8u, 1, a, b); }
RC_INLINE rc_v128 rc_v_ziphi16(rc_v128 a, rc_v128 b) { return rc_s_zip(16u, 1, a, b); }
RC_INLINE rc_v128 rc_v_ziphi32(rc_v128 a, rc_v128 b) { return rc_s_zip(32u, 1, a, b); }
RC_INLINE rc_v128 rc_v_ziphi64(rc_v128 a, rc_v128 b) { return rc_s_zip(64u, 1, a, b); }
RC_INLINE rc_v128 rc_v_packev8(rc_v128 a, rc_v128 b) { return rc_s_packev(8u, a, b); }
RC_INLINE rc_v128 rc_v_packev16(rc_v128 a, rc_v128 b) { return rc_s_packev(16u, a, b); }
RC_INLINE rc_v128 rc_v_packev32(rc_v128 a, rc_v128 b) { return rc_s_packev(32u, a, b); }

/* {a[0], b[0], a[2], b[2], a[4], b[4], a[6], b[6]} of the halfwords. */
RC_INLINE rc_v128 rc_v_trnev16(rc_v128 a, rc_v128 b)
{
	rc_v128 r = {0u, 0u};
	for (unsigned i = 0; i < 8u; i += 2u) {
		rc_u128_set_lane(&r, 16u, i, rc_u128_lane(a, 16u, i));
		rc_u128_set_lane(&r, 16u, i + 1u, rc_u128_lane(b, 16u, i));
	}
	return r;
}

/* The low 64 bits of a and the high 64 bits of b. */
RC_INLINE rc_v128 rc_v_lohi(rc_v128 a, rc_v128 b)
{
	rc_v128 r;
	r.lo = a.lo;
	r.hi = b.hi;
	return r;
}

/* Byte i of the result is byte idx[i] (0-15) of v. */
RC_INLINE rc_v128 rc_v_perm8(rc_v128 v, const uint8_t idx[16])
{
	rc_v128 r = {0u, 0u};
	for (unsigned i = 0; i < 16u; ++i)
		rc_u128_set_lane(&r, 8u, i, rc_u128_lane(v, 8u, idx[i] & 15u));
	return r;
}

#elif RC_SIMD == RC_SIMD_SSE41
/* ==== SSE4.1 ================================================================================== */

typedef __m128i rc_v128;

RC_INLINE rc_v128 rc_v_ld(const rc_u128 *p) { return _mm_load_si128((const __m128i *)(const void *)p); }
RC_INLINE void rc_v_st(rc_u128 *p, rc_v128 v) { _mm_store_si128((__m128i *)(void *)p, v); }
RC_INLINE rc_v128 rc_v_dup32(uint32_t x) { return _mm_set1_epi32((int)x); }

RC_INLINE rc_v128 rc_v_add8(rc_v128 a, rc_v128 b) { return _mm_add_epi8(a, b); }
RC_INLINE rc_v128 rc_v_add16(rc_v128 a, rc_v128 b) { return _mm_add_epi16(a, b); }
RC_INLINE rc_v128 rc_v_add32(rc_v128 a, rc_v128 b) { return _mm_add_epi32(a, b); }
RC_INLINE rc_v128 rc_v_sub8(rc_v128 a, rc_v128 b) { return _mm_sub_epi8(a, b); }
RC_INLINE rc_v128 rc_v_sub16(rc_v128 a, rc_v128 b) { return _mm_sub_epi16(a, b); }
RC_INLINE rc_v128 rc_v_sub32(rc_v128 a, rc_v128 b) { return _mm_sub_epi32(a, b); }
RC_INLINE rc_v128 rc_v_adds8(rc_v128 a, rc_v128 b) { return _mm_adds_epi8(a, b); }
RC_INLINE rc_v128 rc_v_adds16(rc_v128 a, rc_v128 b) { return _mm_adds_epi16(a, b); }
RC_INLINE rc_v128 rc_v_subs8(rc_v128 a, rc_v128 b) { return _mm_subs_epi8(a, b); }
RC_INLINE rc_v128 rc_v_subs16(rc_v128 a, rc_v128 b) { return _mm_subs_epi16(a, b); }

/* SSE has no 32-bit saturating add: overflow when a and b have one sign and the sum the other;
 * the saturated value follows a's sign (0x7FFFFFFF or 0x80000000). */
RC_INLINE rc_v128 rc_v_adds32(rc_v128 a, rc_v128 b)
{
	const __m128i s = _mm_add_epi32(a, b);
	const __m128i ovf = _mm_andnot_si128(_mm_xor_si128(a, b), _mm_xor_si128(a, s));
	const __m128i sat = _mm_xor_si128(_mm_srai_epi32(a, 31), _mm_set1_epi32(0x7FFFFFFF));
	return _mm_castps_si128(_mm_blendv_ps(_mm_castsi128_ps(s), _mm_castsi128_ps(sat), _mm_castsi128_ps(ovf)));
}

/* a - b overflows when a and b differ in sign and the difference does not have a's sign. */
RC_INLINE rc_v128 rc_v_subs32(rc_v128 a, rc_v128 b)
{
	const __m128i s = _mm_sub_epi32(a, b);
	const __m128i ovf = _mm_and_si128(_mm_xor_si128(a, b), _mm_xor_si128(a, s));
	const __m128i sat = _mm_xor_si128(_mm_srai_epi32(a, 31), _mm_set1_epi32(0x7FFFFFFF));
	return _mm_castps_si128(_mm_blendv_ps(_mm_castsi128_ps(s), _mm_castsi128_ps(sat), _mm_castsi128_ps(ovf)));
}

RC_INLINE rc_v128 rc_v_addus8(rc_v128 a, rc_v128 b) { return _mm_adds_epu8(a, b); }
RC_INLINE rc_v128 rc_v_addus16(rc_v128 a, rc_v128 b) { return _mm_adds_epu16(a, b); }
/* min(a, ~b) + b: a + b when it fits, ~b + b = 0xFFFFFFFF when it does not. */
RC_INLINE rc_v128 rc_v_addus32(rc_v128 a, rc_v128 b)
{
	return _mm_add_epi32(_mm_min_epu32(a, _mm_xor_si128(b, _mm_set1_epi32(-1))), b);
}
RC_INLINE rc_v128 rc_v_subus8(rc_v128 a, rc_v128 b) { return _mm_subs_epu8(a, b); }
RC_INLINE rc_v128 rc_v_subus16(rc_v128 a, rc_v128 b) { return _mm_subs_epu16(a, b); }
/* max(a, b) - b: a - b when a > b, otherwise 0. */
RC_INLINE rc_v128 rc_v_subus32(rc_v128 a, rc_v128 b) { return _mm_sub_epi32(_mm_max_epu32(a, b), b); }

RC_INLINE rc_v128 rc_v_ceq8(rc_v128 a, rc_v128 b) { return _mm_cmpeq_epi8(a, b); }
RC_INLINE rc_v128 rc_v_ceq16(rc_v128 a, rc_v128 b) { return _mm_cmpeq_epi16(a, b); }
RC_INLINE rc_v128 rc_v_ceq32(rc_v128 a, rc_v128 b) { return _mm_cmpeq_epi32(a, b); }
RC_INLINE rc_v128 rc_v_cgt8(rc_v128 a, rc_v128 b) { return _mm_cmpgt_epi8(a, b); }
RC_INLINE rc_v128 rc_v_cgt16(rc_v128 a, rc_v128 b) { return _mm_cmpgt_epi16(a, b); }
RC_INLINE rc_v128 rc_v_cgt32(rc_v128 a, rc_v128 b) { return _mm_cmpgt_epi32(a, b); }
RC_INLINE rc_v128 rc_v_max16(rc_v128 a, rc_v128 b) { return _mm_max_epi16(a, b); }
RC_INLINE rc_v128 rc_v_max32(rc_v128 a, rc_v128 b) { return _mm_max_epi32(a, b); }
RC_INLINE rc_v128 rc_v_min16(rc_v128 a, rc_v128 b) { return _mm_min_epi16(a, b); }
RC_INLINE rc_v128 rc_v_min32(rc_v128 a, rc_v128 b) { return _mm_min_epi32(a, b); }

/* pabs gives 0x8000/0x80000000 for the most negative value; subtracting its top bit saturates
 * that one value to 0x7FFF/0x7FFFFFFF and leaves every other lane alone. */
RC_INLINE rc_v128 rc_v_abss16(rc_v128 a)
{
	const __m128i r = _mm_abs_epi16(a);
	return _mm_sub_epi16(r, _mm_srli_epi16(r, 15));
}
RC_INLINE rc_v128 rc_v_abss32(rc_v128 a)
{
	const __m128i r = _mm_abs_epi32(a);
	return _mm_sub_epi32(r, _mm_srli_epi32(r, 31));
}

RC_INLINE rc_v128 rc_v_sll16(rc_v128 a, unsigned n) { return _mm_sll_epi16(a, _mm_cvtsi32_si128((int)n)); }
RC_INLINE rc_v128 rc_v_srl16(rc_v128 a, unsigned n) { return _mm_srl_epi16(a, _mm_cvtsi32_si128((int)n)); }
RC_INLINE rc_v128 rc_v_sra16(rc_v128 a, unsigned n) { return _mm_sra_epi16(a, _mm_cvtsi32_si128((int)n)); }
RC_INLINE rc_v128 rc_v_sll32(rc_v128 a, unsigned n) { return _mm_sll_epi32(a, _mm_cvtsi32_si128((int)n)); }
RC_INLINE rc_v128 rc_v_srl32(rc_v128 a, unsigned n) { return _mm_srl_epi32(a, _mm_cvtsi32_si128((int)n)); }
RC_INLINE rc_v128 rc_v_sra32(rc_v128 a, unsigned n) { return _mm_sra_epi32(a, _mm_cvtsi32_si128((int)n)); }

RC_INLINE rc_v128 rc_v_and(rc_v128 a, rc_v128 b) { return _mm_and_si128(a, b); }
RC_INLINE rc_v128 rc_v_or(rc_v128 a, rc_v128 b) { return _mm_or_si128(a, b); }
RC_INLINE rc_v128 rc_v_xor(rc_v128 a, rc_v128 b) { return _mm_xor_si128(a, b); }
RC_INLINE rc_v128 rc_v_nor(rc_v128 a, rc_v128 b) { return _mm_xor_si128(_mm_or_si128(a, b), _mm_set1_epi32(-1)); }

RC_INLINE rc_v128 rc_v_ziplo8(rc_v128 a, rc_v128 b) { return _mm_unpacklo_epi8(a, b); }
RC_INLINE rc_v128 rc_v_ziplo16(rc_v128 a, rc_v128 b) { return _mm_unpacklo_epi16(a, b); }
RC_INLINE rc_v128 rc_v_ziplo32(rc_v128 a, rc_v128 b) { return _mm_unpacklo_epi32(a, b); }
RC_INLINE rc_v128 rc_v_ziplo64(rc_v128 a, rc_v128 b) { return _mm_unpacklo_epi64(a, b); }
RC_INLINE rc_v128 rc_v_ziphi8(rc_v128 a, rc_v128 b) { return _mm_unpackhi_epi8(a, b); }
RC_INLINE rc_v128 rc_v_ziphi16(rc_v128 a, rc_v128 b) { return _mm_unpackhi_epi16(a, b); }
RC_INLINE rc_v128 rc_v_ziphi32(rc_v128 a, rc_v128 b) { return _mm_unpackhi_epi32(a, b); }
RC_INLINE rc_v128 rc_v_ziphi64(rc_v128 a, rc_v128 b) { return _mm_unpackhi_epi64(a, b); }

/* Even lanes: mask each pair's odd half away, then an unsigned-saturating pack, which keeps
 * values that already fit (packus). For words, shufps picks a[0], a[2], b[0], b[2]. */
RC_INLINE rc_v128 rc_v_packev8(rc_v128 a, rc_v128 b)
{
	const __m128i m = _mm_set1_epi16(0x00FF);
	return _mm_packus_epi16(_mm_and_si128(a, m), _mm_and_si128(b, m));
}
RC_INLINE rc_v128 rc_v_packev16(rc_v128 a, rc_v128 b)
{
	const __m128i m = _mm_set1_epi32(0x0000FFFF);
	return _mm_packus_epi32(_mm_and_si128(a, m), _mm_and_si128(b, m));
}
RC_INLINE rc_v128 rc_v_packev32(rc_v128 a, rc_v128 b)
{
	return _mm_castps_si128(_mm_shuffle_ps(_mm_castsi128_ps(a), _mm_castsi128_ps(b), _MM_SHUFFLE(2, 0, 2, 0)));
}

RC_INLINE rc_v128 rc_v_trnev16(rc_v128 a, rc_v128 b) { return _mm_blend_epi16(a, _mm_slli_epi32(b, 16), 0xAA); }
RC_INLINE rc_v128 rc_v_lohi(rc_v128 a, rc_v128 b) { return _mm_blend_epi16(a, b, 0xF0); }
RC_INLINE rc_v128 rc_v_perm8(rc_v128 v, const uint8_t idx[16])
{
	return _mm_shuffle_epi8(v, _mm_loadu_si128((const __m128i *)(const void *)idx));
}

#else
/* ==== NEON (AArch64) ========================================================================= */

typedef uint32x4_t rc_v128;

#define RC_N_U8(v) vreinterpretq_u8_u32(v)
#define RC_N_U16(v) vreinterpretq_u16_u32(v)
#define RC_N_U64(v) vreinterpretq_u64_u32(v)
#define RC_N_S8(v) vreinterpretq_s8_u32(v)
#define RC_N_S16(v) vreinterpretq_s16_u32(v)
#define RC_N_S32(v) vreinterpretq_s32_u32(v)
#define RC_N_OF_U8(v) vreinterpretq_u32_u8(v)
#define RC_N_OF_U16(v) vreinterpretq_u32_u16(v)
#define RC_N_OF_U64(v) vreinterpretq_u32_u64(v)
#define RC_N_OF_S8(v) vreinterpretq_u32_s8(v)
#define RC_N_OF_S16(v) vreinterpretq_u32_s16(v)
#define RC_N_OF_S32(v) vreinterpretq_u32_s32(v)

RC_INLINE rc_v128 rc_v_ld(const rc_u128 *p) { return RC_N_OF_U8(vld1q_u8((const uint8_t *)(const void *)p)); }
RC_INLINE void rc_v_st(rc_u128 *p, rc_v128 v) { vst1q_u8((uint8_t *)(void *)p, RC_N_U8(v)); }
RC_INLINE rc_v128 rc_v_dup32(uint32_t x) { return vdupq_n_u32(x); }

RC_INLINE rc_v128 rc_v_add8(rc_v128 a, rc_v128 b) { return RC_N_OF_U8(vaddq_u8(RC_N_U8(a), RC_N_U8(b))); }
RC_INLINE rc_v128 rc_v_add16(rc_v128 a, rc_v128 b) { return RC_N_OF_U16(vaddq_u16(RC_N_U16(a), RC_N_U16(b))); }
RC_INLINE rc_v128 rc_v_add32(rc_v128 a, rc_v128 b) { return vaddq_u32(a, b); }
RC_INLINE rc_v128 rc_v_sub8(rc_v128 a, rc_v128 b) { return RC_N_OF_U8(vsubq_u8(RC_N_U8(a), RC_N_U8(b))); }
RC_INLINE rc_v128 rc_v_sub16(rc_v128 a, rc_v128 b) { return RC_N_OF_U16(vsubq_u16(RC_N_U16(a), RC_N_U16(b))); }
RC_INLINE rc_v128 rc_v_sub32(rc_v128 a, rc_v128 b) { return vsubq_u32(a, b); }
RC_INLINE rc_v128 rc_v_adds8(rc_v128 a, rc_v128 b) { return RC_N_OF_S8(vqaddq_s8(RC_N_S8(a), RC_N_S8(b))); }
RC_INLINE rc_v128 rc_v_adds16(rc_v128 a, rc_v128 b) { return RC_N_OF_S16(vqaddq_s16(RC_N_S16(a), RC_N_S16(b))); }
RC_INLINE rc_v128 rc_v_adds32(rc_v128 a, rc_v128 b) { return RC_N_OF_S32(vqaddq_s32(RC_N_S32(a), RC_N_S32(b))); }
RC_INLINE rc_v128 rc_v_subs8(rc_v128 a, rc_v128 b) { return RC_N_OF_S8(vqsubq_s8(RC_N_S8(a), RC_N_S8(b))); }
RC_INLINE rc_v128 rc_v_subs16(rc_v128 a, rc_v128 b) { return RC_N_OF_S16(vqsubq_s16(RC_N_S16(a), RC_N_S16(b))); }
RC_INLINE rc_v128 rc_v_subs32(rc_v128 a, rc_v128 b) { return RC_N_OF_S32(vqsubq_s32(RC_N_S32(a), RC_N_S32(b))); }
RC_INLINE rc_v128 rc_v_addus8(rc_v128 a, rc_v128 b) { return RC_N_OF_U8(vqaddq_u8(RC_N_U8(a), RC_N_U8(b))); }
RC_INLINE rc_v128 rc_v_addus16(rc_v128 a, rc_v128 b) { return RC_N_OF_U16(vqaddq_u16(RC_N_U16(a), RC_N_U16(b))); }
RC_INLINE rc_v128 rc_v_addus32(rc_v128 a, rc_v128 b) { return vqaddq_u32(a, b); }
RC_INLINE rc_v128 rc_v_subus8(rc_v128 a, rc_v128 b) { return RC_N_OF_U8(vqsubq_u8(RC_N_U8(a), RC_N_U8(b))); }
RC_INLINE rc_v128 rc_v_subus16(rc_v128 a, rc_v128 b) { return RC_N_OF_U16(vqsubq_u16(RC_N_U16(a), RC_N_U16(b))); }
RC_INLINE rc_v128 rc_v_subus32(rc_v128 a, rc_v128 b) { return vqsubq_u32(a, b); }

RC_INLINE rc_v128 rc_v_ceq8(rc_v128 a, rc_v128 b) { return RC_N_OF_U8(vceqq_u8(RC_N_U8(a), RC_N_U8(b))); }
RC_INLINE rc_v128 rc_v_ceq16(rc_v128 a, rc_v128 b) { return RC_N_OF_U16(vceqq_u16(RC_N_U16(a), RC_N_U16(b))); }
RC_INLINE rc_v128 rc_v_ceq32(rc_v128 a, rc_v128 b) { return vceqq_u32(a, b); }
RC_INLINE rc_v128 rc_v_cgt8(rc_v128 a, rc_v128 b) { return RC_N_OF_U8(vcgtq_s8(RC_N_S8(a), RC_N_S8(b))); }
RC_INLINE rc_v128 rc_v_cgt16(rc_v128 a, rc_v128 b) { return RC_N_OF_U16(vcgtq_s16(RC_N_S16(a), RC_N_S16(b))); }
RC_INLINE rc_v128 rc_v_cgt32(rc_v128 a, rc_v128 b) { return vcgtq_s32(RC_N_S32(a), RC_N_S32(b)); }
RC_INLINE rc_v128 rc_v_max16(rc_v128 a, rc_v128 b) { return RC_N_OF_S16(vmaxq_s16(RC_N_S16(a), RC_N_S16(b))); }
RC_INLINE rc_v128 rc_v_max32(rc_v128 a, rc_v128 b) { return RC_N_OF_S32(vmaxq_s32(RC_N_S32(a), RC_N_S32(b))); }
RC_INLINE rc_v128 rc_v_min16(rc_v128 a, rc_v128 b) { return RC_N_OF_S16(vminq_s16(RC_N_S16(a), RC_N_S16(b))); }
RC_INLINE rc_v128 rc_v_min32(rc_v128 a, rc_v128 b) { return RC_N_OF_S32(vminq_s32(RC_N_S32(a), RC_N_S32(b))); }
RC_INLINE rc_v128 rc_v_abss16(rc_v128 a) { return RC_N_OF_S16(vqabsq_s16(RC_N_S16(a))); }
RC_INLINE rc_v128 rc_v_abss32(rc_v128 a) { return RC_N_OF_S32(vqabsq_s32(RC_N_S32(a))); }

/* Register shifts (USHL/SSHL): a negative count shifts right. */
RC_INLINE rc_v128 rc_v_sll16(rc_v128 a, unsigned n) { return RC_N_OF_U16(vshlq_u16(RC_N_U16(a), vdupq_n_s16((int16_t)n))); }
RC_INLINE rc_v128 rc_v_srl16(rc_v128 a, unsigned n) { return RC_N_OF_U16(vshlq_u16(RC_N_U16(a), vdupq_n_s16((int16_t)-(int)n))); }
RC_INLINE rc_v128 rc_v_sra16(rc_v128 a, unsigned n) { return RC_N_OF_S16(vshlq_s16(RC_N_S16(a), vdupq_n_s16((int16_t)-(int)n))); }
RC_INLINE rc_v128 rc_v_sll32(rc_v128 a, unsigned n) { return vshlq_u32(a, vdupq_n_s32((int32_t)n)); }
RC_INLINE rc_v128 rc_v_srl32(rc_v128 a, unsigned n) { return vshlq_u32(a, vdupq_n_s32(-(int32_t)n)); }
RC_INLINE rc_v128 rc_v_sra32(rc_v128 a, unsigned n) { return RC_N_OF_S32(vshlq_s32(RC_N_S32(a), vdupq_n_s32(-(int32_t)n))); }

RC_INLINE rc_v128 rc_v_and(rc_v128 a, rc_v128 b) { return vandq_u32(a, b); }
RC_INLINE rc_v128 rc_v_or(rc_v128 a, rc_v128 b) { return vorrq_u32(a, b); }
RC_INLINE rc_v128 rc_v_xor(rc_v128 a, rc_v128 b) { return veorq_u32(a, b); }
RC_INLINE rc_v128 rc_v_nor(rc_v128 a, rc_v128 b) { return vmvnq_u32(vorrq_u32(a, b)); }

RC_INLINE rc_v128 rc_v_ziplo8(rc_v128 a, rc_v128 b) { return RC_N_OF_U8(vzip1q_u8(RC_N_U8(a), RC_N_U8(b))); }
RC_INLINE rc_v128 rc_v_ziplo16(rc_v128 a, rc_v128 b) { return RC_N_OF_U16(vzip1q_u16(RC_N_U16(a), RC_N_U16(b))); }
RC_INLINE rc_v128 rc_v_ziplo32(rc_v128 a, rc_v128 b) { return vzip1q_u32(a, b); }
RC_INLINE rc_v128 rc_v_ziplo64(rc_v128 a, rc_v128 b) { return RC_N_OF_U64(vzip1q_u64(RC_N_U64(a), RC_N_U64(b))); }
RC_INLINE rc_v128 rc_v_ziphi8(rc_v128 a, rc_v128 b) { return RC_N_OF_U8(vzip2q_u8(RC_N_U8(a), RC_N_U8(b))); }
RC_INLINE rc_v128 rc_v_ziphi16(rc_v128 a, rc_v128 b) { return RC_N_OF_U16(vzip2q_u16(RC_N_U16(a), RC_N_U16(b))); }
RC_INLINE rc_v128 rc_v_ziphi32(rc_v128 a, rc_v128 b) { return vzip2q_u32(a, b); }
RC_INLINE rc_v128 rc_v_ziphi64(rc_v128 a, rc_v128 b) { return RC_N_OF_U64(vzip2q_u64(RC_N_U64(a), RC_N_U64(b))); }
RC_INLINE rc_v128 rc_v_packev8(rc_v128 a, rc_v128 b) { return RC_N_OF_U8(vuzp1q_u8(RC_N_U8(a), RC_N_U8(b))); }
RC_INLINE rc_v128 rc_v_packev16(rc_v128 a, rc_v128 b) { return RC_N_OF_U16(vuzp1q_u16(RC_N_U16(a), RC_N_U16(b))); }
RC_INLINE rc_v128 rc_v_packev32(rc_v128 a, rc_v128 b) { return vuzp1q_u32(a, b); }
RC_INLINE rc_v128 rc_v_trnev16(rc_v128 a, rc_v128 b) { return RC_N_OF_U16(vtrn1q_u16(RC_N_U16(a), RC_N_U16(b))); }
RC_INLINE rc_v128 rc_v_lohi(rc_v128 a, rc_v128 b) { return vcombine_u32(vget_low_u32(a), vget_high_u32(b)); }
RC_INLINE rc_v128 rc_v_perm8(rc_v128 v, const uint8_t idx[16]) { return RC_N_OF_U8(vqtbl1q_u8(RC_N_U8(v), vld1q_u8(idx))); }

#endif /* RC_SIMD */

#endif /* RC_SIMD128_H */
