/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * fpu_model.h -- the EE FPU's arithmetic (COP1 Tier A), in integers only: no host floating
 * point anywhere, so x86-64 and arm64 give the same bits whatever the host FP mode.
 *
 * Written for this repository in a clean room, from these sources only:
 *   - the EE FPU's documented number format: no Inf, NaN or denormals; exponent field 0 reads
 *     as a signed zero, exponent field 255 is an ordinary binade (0x7FFFFFFF is the largest
 *     magnitude, (2 - 2^-23) * 2^128); results round toward zero; a result too large clamps to
 *     the largest magnitude (O), one too small becomes zero (U);
 *   - M. D. Ercegovac and T. Lang, "Digital Arithmetic" (Morgan Kaufmann, 2004): radix-4
 *     (modified) Booth recoding, 3:2 carry-save adders, radix-2 SRT division and square root
 *     with a redundant remainder;
 *   - black-box measurements against the previous model, which was ported from an emulator's
 *     FPU code (compiled as an opaque object and compared output for output);
 *   - for DIV.S, SQRT.S and RSQRT.S, a functional specification in prose and formulas (no code)
 *     written by a separate author from the previous model and checked against it as a
 *     black box.
 * The author of this file never read the previous model's source. The result is bit-identical
 * to it: every function on 2 * 10^7 generated operand sets (specials, exponent edges, related
 * operands), the multiply and the VU0 FMAC lane (vu0.h) on 3 * 10^7 products at the binade
 * edges (exact products just above 2^47 or 2^48 - 2^24 with a short tail, exponent fields
 * near 0 and 255), CVT.S.W, CVT.W.S and SQRT.S on all 2^32 inputs, the square-root recurrence on
 * all radicands, and the FPU and VU0 suites (console rows, test-only reference models, generated code).
 *
 * Multiply. The significand product is the exact 48-bit product, or exactly 2^15 less. The
 * measurements: the deficit depends only on the low 16 bits of each significand (exhaustively
 * over all 2^32 pairs of those), i.e. on product columns 0..14 of the first eight radix-4 Booth
 * rows of ft. It is the carry out of column 14 that a carry-save tree over those columns leaves
 * to its final adder, which the datapath drops:
 *   rows R_i (i = 0..7) = columns 0..14 of the Booth partial product d_i * fs * 4^i, with the
 *     digit d_i in {-2..2} from ft's bits 2i+1, 2i, 2i-1; a negative digit as the one's
 *     complement from column 2i up, its +1 (the negation bit, column 2i) placed in row i+1,
 *     and row 7's in an extra row R_8;
 *   A = CSA(R0, CSA(R1, R2, R3)), B = CSA(R4, CSA(R5, R6, R7)),
 *   (S, C) = CSA(A.sum, CSA(A.carry, B.sum, B.carry)), then R_8 and C through a half adder;
 *   carries the tree moves out of column 14 reach column 15; the carry out of column 14 of the
 *   final S + HA.sum + HA.carry is lost.
 * The console's sweep of mul.s(1.0, x) (fpu_vectors.mul_one_sweep) agrees.
 *
 * Divide and square root. A radix-2 SRT recurrence on a carry-save remainder in 32-bit words
 * (section "the significand unit" below): the result is the truncated true value or one unit
 * more, as on the console (autocases_fpuovf.h's SQRT.S of 0x7FFFFFFF reads 0x5FB504F3, one
 * above the truncated root).
 *
 * Add and subtract. The adder aligns with a guard mask: the operand with the smaller exponent
 * field keeps no bit below one place under the larger one's ULP (all-ones << (diff - 1), only
 * the sign from a difference of 25 on); operands with exponent field 0 are zeros; the masked
 * sum is exact and is then chopped. An exact cancellation is +0; (-0) + (-0) is -0.
 *
 * Freestanding C11; every operation is on unsigned types (rc_base.h).
 */
#ifndef RC_FPU_MODEL_H
#define RC_FPU_MODEL_H

#include "rc_base.h"

/* FCR31 bits. C is also defined by rc_fpu.h. */
#ifndef RC_FCR31_C
#define RC_FCR31_C 0x00800000u
#endif
#define RC_FCR31_I 0x00020000u   /* cause: invalid */
#define RC_FCR31_D 0x00010000u   /* cause: divide by zero */
#define RC_FCR31_O 0x00008000u   /* cause: overflow */
#define RC_FCR31_U 0x00004000u   /* cause: underflow */
#define RC_FCR31_SI 0x00000040u  /* sticky: invalid */
#define RC_FCR31_SD 0x00000020u  /* sticky: divide by zero */
#define RC_FCR31_SO 0x00000010u  /* sticky: overflow */
#define RC_FCR31_SU 0x00000008u  /* sticky: underflow */

/* CFC1 reads FCR31 through this mask with bits 0 and 24 set, and FCR0 as this constant
 * (ps2autotests fcr.expected reads 00002e30; the console rows of the FPU suites). */
#define RC_FCR31_READ_MASK 0x0083C078u
#define RC_FCR31_READ_ONES 0x01000001u
#define RC_FCR0_VALUE 0x00002E30u

#define RC_FPU_SIGN 0x80000000u
#define RC_FPU_EEMAX 0x7FFFFFFFu   /* the largest magnitude, (2 - 2^-23) * 2^128 */

/* Out of line: one copy per translation unit that uses it, never one per instruction (a unit
 * with hundreds of FPU operations compiles several times faster). Not `inline`: GCC rejects
 * noinline on an inline function; `unused` keeps units that never call one quiet. */
#define RC_FPU_OUTLINE static __attribute__((noinline, unused))

/* An exact intermediate result: the value is sig * 2^(e - 150) truncated, i.e. e is the
 * exponent field the value's binade would have (it may lie below 1 or above 255), sig holds
 * the top 24 significant bits with the hidden bit at bit 23, and sticky is nonzero when lower
 * bits were dropped. sig == 0 is an exact zero, signed by sign. */
typedef struct RcFpuExact {
	uint32_t sign;
	int32_t e;
	uint32_t sig;
	uint32_t sticky;
} RcFpuExact;

/* One rounding step: the EE word, and the FCR31 bits it raises (O|SO, U|SU or none). The
 * caller clears O and U before OR-ing these in. */
typedef struct RcFpuRes {
	uint32_t bits;
	uint32_t flags;
} RcFpuRes;

RC_INLINE uint32_t rc_fpu_exp(uint32_t w) { return (w >> 23) & 0xFFu; }
RC_INLINE uint32_t rc_fpu_sig(uint32_t w) { return (w & 0x007FFFFFu) | 0x00800000u; }

RC_INLINE RcFpuExact rc_fpu_exact_zero(uint32_t sign)
{
	RcFpuExact x;
	x.sign = sign;
	x.e = 0;
	x.sig = 0u;
	x.sticky = 0u;
	return x;
}

/* Normalises the nonzero integer m, worth m * 2^(e0 - 150 - frac_bits), to 24 bits. */
RC_INLINE RcFpuExact rc_fpu_normalise(uint32_t sign, uint64_t m, int32_t e0, uint32_t frac_bits)
{
	const uint32_t top = 63u - (uint32_t)__builtin_clzll(m);   /* m != 0 */
	RcFpuExact x;
	x.sign = sign;
	x.e = e0 + (int32_t)top - 23 - (int32_t)frac_bits;
	if (top >= 23u) {
		const uint32_t sh = top - 23u;
		x.sig = (uint32_t)(m >> sh);
		x.sticky = (m & ((1ull << sh) - 1ull)) != 0u;
	} else {
		x.sig = (uint32_t)(m << (23u - top));
		x.sticky = 0u;
	}
	return x;
}

/* True when x lies above 0x7FFFFFFF in magnitude. */
RC_INLINE int rc_fpu_above_max(RcFpuExact x)
{
	if (x.sig == 0u)
		return 0;
	return x.e > 255 || (x.e == 255 && x.sig == 0x00FFFFFFu && x.sticky != 0u);
}

/* The chop to an EE word. Above the largest binade (exponent field 256 or more): the signed
 * largest magnitude, O|SO; a value in binade 255 above 0x7FFFFFFF chops onto it without O
 * (rc_fpu_above_max tells the multiply-accumulate). Exponent field 0 or
 * below: U|SU and zero, signed; the adder (addsub) keeps the significand's low 23 bits in the
 * word, the multiplier keeps the sign alone. */
RC_INLINE RcFpuRes rc_fpu_round(RcFpuExact x, int addsub)
{
	RcFpuRes r;
	if (x.sig == 0u) {
		r.bits = x.sign;
		r.flags = 0u;
	} else if (x.e > 255) {
		r.bits = x.sign | RC_FPU_EEMAX;
		r.flags = RC_FCR31_O | RC_FCR31_SO;
	} else if (x.e <= 0) {
		r.bits = x.sign | (addsub ? (x.sig & 0x007FFFFFu) : 0u);
		r.flags = RC_FCR31_U | RC_FCR31_SU;
	} else {
		r.bits = x.sign | ((uint32_t)x.e << 23) | (x.sig & 0x007FFFFFu);
		r.flags = 0u;
	}
	return r;
}

/* ---- add, subtract ---------------------------------------------------------------------- */

/* The guard mask of the adder's alignment, applied to the operand with the smaller exponent
 * field: all-ones << (diff - 1), the sign alone from a difference of 25 on. */
RC_INLINE void rc_fpu_guard_mask(uint32_t *a, uint32_t *b)
{
	const int32_t diff = (int32_t)rc_fpu_exp(*a) - (int32_t)rc_fpu_exp(*b);
	if (diff >= 25)
		*b &= RC_FPU_SIGN;
	else if (diff > 1)
		*b &= 0xFFFFFFFFu << (uint32_t)(diff - 1);
	else if (diff <= -25)
		*a &= RC_FPU_SIGN;
	else if (diff < -1)
		*a &= 0xFFFFFFFFu << (uint32_t)(-diff - 1);
}

/* The exact (after the guard mask) sum of a and b, b negated first when issub. */
RC_INLINE RcFpuExact rc_fpu_sum_exact(uint32_t a, uint32_t b, int issub)
{
	uint32_t ea, eb, sa, sb, shift;
	int64_t va, vb, sum;
	int32_t emax;
	if (issub)
		b ^= RC_FPU_SIGN;
	rc_fpu_guard_mask(&a, &b);
	ea = rc_fpu_exp(a);
	eb = rc_fpu_exp(b);
	sa = a & RC_FPU_SIGN;
	sb = b & RC_FPU_SIGN;
	if (ea == 0u && eb == 0u)
		return rc_fpu_exact_zero(sa & sb);
	if (ea == 0u)
		return rc_fpu_normalise(sb, rc_fpu_sig(b), (int32_t)eb, 0u);
	if (eb == 0u)
		return rc_fpu_normalise(sa, rc_fpu_sig(a), (int32_t)ea, 0u);
	/* Both nonzero; after the mask the smaller has no bit below 2^-1 of the larger's ULP
	 * (up to a difference of 24) or is a signed zero, so two extra bits keep the sum exact. */
	emax = (int32_t)(ea > eb ? ea : eb);
	shift = (uint32_t)(emax - (int32_t)(ea < eb ? ea : eb));
	va = (int64_t)rc_fpu_sig(a) << 2;
	vb = (int64_t)rc_fpu_sig(b) << 2;
	if (ea < eb)
		va = shift > 40u ? 0 : va >> shift;
	else
		vb = shift > 40u ? 0 : vb >> shift;
	if (sa)
		va = -va;
	if (sb)
		vb = -vb;
	sum = va + vb;
	if (sum == 0)
		return rc_fpu_exact_zero(0u);
	if (sum < 0)
		return rc_fpu_normalise(RC_FPU_SIGN, (uint64_t)(-sum), emax, 2u);
	return rc_fpu_normalise(0u, (uint64_t)sum, emax, 2u);
}

RC_INLINE RcFpuRes rc_fpu_addsub(uint32_t a, uint32_t b, int issub)
{
	return rc_fpu_round(rc_fpu_sum_exact(a, b, issub), 1);
}

/* ---- multiply ----------------------------------------------------------------------------- */

/* The exact product: a zero (exponent field 0) operand gives the signed zero. */
RC_INLINE RcFpuExact rc_fpu_mul_exact(uint32_t a, uint32_t b)
{
	const uint32_t sign = (a ^ b) & RC_FPU_SIGN;
	if (rc_fpu_exp(a) == 0u || rc_fpu_exp(b) == 0u)
		return rc_fpu_exact_zero(sign);
	return rc_fpu_normalise(sign, (uint64_t)rc_fpu_sig(a) * rc_fpu_sig(b),
	                        (int32_t)rc_fpu_exp(a) + (int32_t)rc_fpu_exp(b) - 127, 23u);
}

#define RC_FPU_MUL_LANE 0x7FFFu   /* product columns 0..14 */

/* One 3:2 carry-save adder over the lane. */
RC_INLINE void rc_fpu_mul_csa(uint32_t x, uint32_t y, uint32_t z, uint32_t *s, uint32_t *c)
{
	*s = (x ^ y ^ z) & RC_FPU_MUL_LANE;
	*c = (((x & y) | (x & z) | (y & z)) << 1) & RC_FPU_MUL_LANE;
}

/* 1 when the multiplier array loses the carry out of column 14 for significands a (fs) and b
 * (ft), each with the hidden bit at bit 23 (see the header comment). */
RC_FPU_OUTLINE uint32_t rc_fpu_mul_lost_carry(uint32_t a, uint32_t b)
{
	uint32_t r[9], neg = 0u, i, s1, c1, as, ac, bs, bc, x, y, s, c, hs, hc;
	for (i = 0u; i < 8u; ++i) {
		const uint32_t w = (i ? b >> (2u * i - 1u) : b << 1) & 7u;
		const uint32_t mag = (w == 3u || w == 4u) ? a << 1 : ((w == 0u || w == 7u) ? 0u : a);
		const uint32_t pos = 1u << (2u * i);
		uint32_t row = (mag << (2u * i)) & RC_FPU_MUL_LANE;
		const uint32_t negative = w >= 4u && w <= 6u;
		if (negative)
			row = ~row & RC_FPU_MUL_LANE & ~(pos - 1u);
		r[i] = row | neg;   /* the previous row's negation bit */
		neg = negative ? pos : 0u;
	}
	r[8] = neg;
	rc_fpu_mul_csa(r[1], r[2], r[3], &s1, &c1);
	rc_fpu_mul_csa(r[0], s1, c1, &as, &ac);
	rc_fpu_mul_csa(r[5], r[6], r[7], &s1, &c1);
	rc_fpu_mul_csa(r[4], s1, c1, &bs, &bc);
	rc_fpu_mul_csa(ac, bs, bc, &x, &y);
	rc_fpu_mul_csa(as, x, y, &s, &c);
	rc_fpu_mul_csa(r[8], c, 0u, &hs, &hc);
	return (s + hs + hc) >> 15;
}

/* The array's significand product: exact, or 2^15 less. */
RC_INLINE uint64_t rc_fpu_mul_array(uint32_t a, uint32_t b)
{
	return (uint64_t)a * b - ((uint64_t)rc_fpu_mul_lost_carry(a, b) << 15);
}

/* True when the array's deficit takes one ULP off the chopped product of fs and ft: the lost
 * carry, and a dropped tail below 2^15 (only possible when ft's significand has nonzero low
 * 16 bits). */
RC_INLINE int rc_fpu_mul_one_ulp_low(uint32_t fs, uint32_t ft)
{
	uint64_t p;
	uint32_t sh;
	if (rc_fpu_exp(fs) == 0u || rc_fpu_exp(ft) == 0u || (ft & 0xFFFFu) == 0u)
		return 0;
	p = (uint64_t)rc_fpu_sig(fs) * rc_fpu_sig(ft);
	sh = (p >> 47) ? 24u : 23u;
	if ((p & ((1ull << sh) - 1ull)) >= 0x8000u)
		return 0;
	return (int)rc_fpu_mul_lost_carry(rc_fpu_sig(fs), rc_fpu_sig(ft));
}

/* The product of fs and ft rounded, from x = rc_fpu_mul_exact(fs, ft). The array's deficit
 * takes the unit off only where the result stays in range (measured): a product above
 * 0x7FFFFFFF saturates as it is, and one at the bottom of binade 1 (exponent field 1,
 * significand 0x800000) stays there instead of underflowing. */
RC_INLINE RcFpuRes rc_fpu_mul_x(uint32_t fs, uint32_t ft, RcFpuExact x)
{
	if (x.sig != 0u && !rc_fpu_above_max(x) && !(x.e == 1 && x.sig == 0x00800000u) &&
	    rc_fpu_mul_one_ulp_low(fs, ft)) {
		if (x.sig == 0x00800000u) {
			x.sig = 0x00FFFFFFu;
			x.e -= 1;
		} else {
			x.sig -= 1u;
		}
		x.sticky = 1u;
	}
	return rc_fpu_round(x, 0);
}

RC_INLINE RcFpuRes rc_fpu_mul(uint32_t fs, uint32_t ft)
{
	return rc_fpu_mul_x(fs, ft, rc_fpu_mul_exact(fs, ft));
}

/* ---- divide, square root: the significand unit ------------------------------------------
 *
 * A radix-2 SRT digit recurrence (Ercegovac & Lang, ch. 5 and 6) on a carry-save remainder
 * held in 32-bit words, digits in {-1, 0, +1}, the first digit fixed at +1, and no remainder
 * sign correction or rounding step at the end: the result is the signed-digit sum, which is the
 * truncated true value or one unit more. */

/* One 3:2 compressor over 32-bit words: the sum word and the majority shifted left by one. */
RC_INLINE void rc_fpu_srt_csa(uint32_t a, uint32_t b, uint32_t c, uint32_t *s, uint32_t *cy)
{
	*s = a ^ b ^ c;
	*cy = ((a & b) | (a & c) | (b & c)) << 1;
}

/* The digit selection: the top bytes of the two words added (no carry from below, read as a
 * signed byte h) and the OR of their bit 23 (g): +1 when h >= 1 or (h == 0 and g), -1 when
 * h <= -2, otherwise 0. */
RC_INLINE int32_t rc_fpu_srt_digit(uint32_t s, uint32_t c)
{
	const int32_t h = (int32_t)(int8_t)(uint8_t)((s >> 24) + (c >> 24));
	const uint32_t g = ((s | c) >> 23) & 1u;
	if (h >= 1 || (h == 0 && g))
		return 1;
	return h <= -2 ? -1 : 0;
}

/* One step: subtract y (digit +1: NOT y with a carry injected into the carry word), add yneg
 * (digit -1) or nothing; the next digit is selected from the compressed pair, or from the
 * incoming pair when the digit was 0; the stored remainder is the compressed pair doubled. */
RC_INLINE int32_t rc_fpu_srt_step(uint32_t *s, uint32_t *c, int32_t q, uint32_t y, uint32_t yneg)
{
	uint32_t ns, nc;
	int32_t next;
	if (q > 0)
		rc_fpu_srt_csa(*s, *c + 1u, ~y, &ns, &nc);
	else if (q < 0)
		rc_fpu_srt_csa(*s, *c, yneg, &ns, &nc);
	else
		rc_fpu_srt_csa(*s, *c, 0u, &ns, &nc);
	next = q != 0 ? rc_fpu_srt_digit(ns, nc) : rc_fpu_srt_digit(*s, *c);
	*s = ns << 1;
	*c = nc << 1;
	return next;
}

/* The divide recurrence for significands ma (dividend) and mb (divisor), hidden bit at bit 23:
 * 25 digits with weights 2^24 .. 2^0, so floor(ma * 2^24 / mb) or one more (25 significant
 * bits when ma >= mb, else 24). */
RC_FPU_OUTLINE uint32_t rc_fpu_div_recurrence(uint32_t ma, uint32_t mb)
{
	const uint32_t d = mb << 2;
	uint32_t s = ma << 2, c = 0u, q = 0u, i;
	int32_t digit = 1;
	for (i = 0u; i < 24u; ++i) {
		q = 2u * q + (uint32_t)digit;
		digit = rc_fpu_srt_step(&s, &c, digit, d, d);
	}
	return 2u * q + (uint32_t)digit;
}

/* The divide significand: the recurrence, or a plain integer quotient where the remainder is
 * far enough from the next multiple that the recurrence cannot end one unit higher (the same
 * 24 bits the caller keeps). */
RC_INLINE uint32_t rc_fpu_div_significand(uint32_t ma, uint32_t mb)
{
	uint64_t n, t, r, k;
	if (ma < mb) {
		n = (uint64_t)ma << 24;
		k = mb > 3u * (1u << 22) ? mb - (1u << 22) : (1u << 23);
	} else {
		n = (uint64_t)ma << 23;
		k = 1u << 22;
	}
	t = n / mb;
	r = n - t * mb;
	if (mb - r > k)
		return ma < mb ? (uint32_t)t : (uint32_t)(t << 1);
	return rc_fpu_div_recurrence(ma, mb);
}

/* DIV.S's value for a divisor with a nonzero exponent field (the callers handle a zero one;
 * here it gives the signed largest magnitude). A zero dividend gives the signed zero; the
 * quotient's lowest bit is dropped when it has 25 bits; a quotient too large saturates, one too
 * small is the signed zero. No flags (DIV.S leaves O and U). */
RC_INLINE uint32_t rc_fpu_divide(uint32_t a, uint32_t b)
{
	const uint32_t sign = (a ^ b) & RC_FPU_SIGN;
	uint32_t q;
	int32_t e;
	if (rc_fpu_exp(b) == 0u)
		return sign | RC_FPU_EEMAX;
	if (rc_fpu_exp(a) == 0u)
		return sign;
	q = rc_fpu_div_significand(rc_fpu_sig(a), rc_fpu_sig(b));
	e = (int32_t)rc_fpu_exp(a) - (int32_t)rc_fpu_exp(b) + 126;
	if (q >= 0x01000000u) {
		q >>= 1;
		e += 1;
	}
	if (e > 255)
		return sign | RC_FPU_EEMAX;
	if (e < 1)
		return sign;
	return sign | ((uint32_t)e << 23) | (q & 0x007FFFFFu);
}

/* floor(sqrt(x)) for x < 2^50, digit by digit (two bits of x per root bit). */
RC_INLINE uint32_t rc_fpu_isqrt48(uint64_t x)
{
	uint64_t root = 0u, bit = 1ull << 48;
	while (bit > x)
		bit >>= 2;
	while (bit != 0u) {
		if (x >= root + bit) {
			x -= root + bit;
			root = (root >> 1) + bit;
		} else {
			root >>= 1;
		}
		bit >>= 2;
	}
	return (uint32_t)root;
}

/* The square-root recurrence for the radicand word m (2^24 <= m < 2^26): the same step as the
 * divide with the partial root P as the subtrahend (P + w for digit +1, P - w added for -1, w
 * the step's weight), 25 digits, root = P / 4: floor(sqrt(m * 2^22)) or one more. */
RC_FPU_OUTLINE uint32_t rc_fpu_sqrt_recurrence(uint32_t m)
{
	uint32_t s = m, c = 0u, p = 0u, i;
	int32_t digit = 1;
	for (i = 0u; i < 24u; ++i) {
		const uint32_t w = 1u << (24u - i);
		const int32_t q = digit;
		digit = rc_fpu_srt_step(&s, &c, q, p + w, p - w);
		if (q > 0)
			p += 2u * w;
		else if (q < 0)
			p -= 2u * w;
	}
	p += (uint32_t)(2 * digit);
	return (p >> 2) & 0x00FFFFFFu;
}

/* The root significand: the exact integer root where the radicand lies far enough below the
 * next square that the recurrence cannot end one unit higher, else the recurrence (the same
 * result for every radicand). */
RC_INLINE uint32_t rc_fpu_sqrt_significand(uint32_t m)
{
	const uint64_t x = (uint64_t)m << 22;
	const uint64_t r = rc_fpu_isqrt48(x);
	if ((2u * r + 1u) - (x - r * r) > (1u << 23))
		return (uint32_t)r;
	return rc_fpu_sqrt_recurrence(m);
}

/* SQRT.S's value: the root of |t| (exponent field 0 gives +0), the radicand's significand
 * shifted by 1 (odd exponent field) or 2 (even). */
RC_INLINE uint32_t rc_fpu_sqrt_bits(uint32_t t)
{
	const uint32_t et = rc_fpu_exp(t);
	if (et == 0u)
		return 0u;
	return ((et + 127u) >> 1 << 23) | (rc_fpu_sqrt_significand(rc_fpu_sig(t) << ((et & 1u) ? 1u : 2u)) & 0x007FFFFFu);
}

/* ---- conversions, min, max ----------------------------------------------------------------- */

/* CVT.S.W: the integer chopped to 24 significant bits. */
RC_INLINE uint32_t rc_fpu_cvt_s(uint32_t w)
{
	const uint32_t sign = w & RC_FPU_SIGN;
	const uint32_t mag = sign ? 0u - w : w;
	RcFpuExact x;
	if (mag == 0u)
		return 0u;
	x = rc_fpu_normalise(sign, mag, 150, 0u);
	return sign | ((uint32_t)x.e << 23) | (x.sig & 0x007FFFFFu);
}

/* CVT.W.S: truncation toward zero; a magnitude of 2^31 or more saturates by sign. */
RC_INLINE uint32_t rc_fpu_cvt_w(uint32_t f)
{
	const uint32_t e = rc_fpu_exp(f);
	uint32_t mag;
	if (e < 127u)
		return 0u;
	if (e >= 158u)
		return (f & RC_FPU_SIGN) ? 0x80000000u : 0x7FFFFFFFu;
	mag = e >= 150u ? rc_fpu_sig(f) << (e - 150u) : rc_fpu_sig(f) >> (150u - e);
	return (f & RC_FPU_SIGN) ? 0u - mag : mag;
}

/* MAX.S, MIN.S on the raw words as sign-magnitude numbers (zeros and denormals as they are). */
RC_INLINE int rc_fpu_less(uint32_t a, uint32_t b)
{
	const int32_t ka = (int32_t)(a & RC_FPU_SIGN ? ~(a & 0x7FFFFFFFu) : a);
	const int32_t kb = (int32_t)(b & RC_FPU_SIGN ? ~(b & 0x7FFFFFFFu) : b);
	return ka < kb;
}
RC_INLINE uint32_t rc_fpu_max(uint32_t a, uint32_t b) { return rc_fpu_less(a, b) ? b : a; }
RC_INLINE uint32_t rc_fpu_min(uint32_t a, uint32_t b) { return rc_fpu_less(a, b) ? a : b; }

#endif /* RC_FPU_MODEL_H */
