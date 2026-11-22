/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * vu_efu.h -- the VU's elementary function unit (EFU): the thirteen lower instructions that
 * write P, on the EE FPU model (fpu_model.h). One implementation for the runtime's VU1
 * interpreter (runtime/vu/src/vu.cpp) and the translator's VU1 helpers (rc_vu1_aot.h); the GPU
 * form (rc_vu1_gpu.h) evaluates the same series in the same order with its own arithmetic.
 *
 * Written from:
 *   - Sony Computer Entertainment, "VU User's Manual": the EFU instructions of the lower
 *     instruction set (ESADD, ERSADD, ELENG, ERLENG, EATAN, EATANxy, EATANxz, ESUM, ESQRT,
 *     ERSQRT, ERCPR, ESIN, EEXP), their definitions, the series that EATAN*, ESIN and EEXP
 *     compute with their coefficients (printed there as decimals), and the latency table [T];
 *   - IEEE 754 binary32 for the coefficients' encoding: each printed decimal is the exact value
 *     of one float, and its nearest float is the word below (tests/ check the conversion);
 *   - the VU's arithmetic, which rounds toward zero: pi/4, an irrational constant, is the float
 *     next below pi/4 (0x3F490FDA, not the nearest 0x3F490FDB).
 *
 * The manual gives the functions as polynomials; the order of evaluation here is ours: the
 * powers by repeated multiplication, each term as coefficient x power, the terms summed in
 * ascending order of their power, a constant term (EATAN's pi/4, EEXP's 1) added last, where
 * the partial sum is largest. Every product and sum is one rounded FMAC operation (rc_fpu_mul,
 * rc_fpu_addsub), so the results depend on that order in the last bits; the hardware's own
 * order is not documented.
 */
#ifndef RC_HELPERS_VU_EFU_H
#define RC_HELPERS_VU_EFU_H

#include <stdint.h>

#include "fpu_model.h"

#define RC_VU_EFU_ONE 0x3F800000u
#define RC_VU_EFU_PI_4 0x3F490FDAu

/* The divide unit for ERCPR, ERSADD, ERLENG, ERSQRT, EEXP and EATAN's argument: a divisor whose
 * exponent field is zero (zero or denormal, both read as zero) gives the largest magnitude with
 * the quotient's sign; otherwise the FDIV recurrence (rc_fpu_divide). */
RC_INLINE uint32_t rc_vu_efu_div(uint32_t a, uint32_t b)
{
	if ((b & 0x7F800000u) == 0u) return ((a ^ b) & RC_FPU_SIGN) | RC_FPU_EEMAX;
	return rc_fpu_divide(a, b);
}
RC_INLINE uint32_t rc_vu_efu_mul(uint32_t a, uint32_t b) { return rc_fpu_mul(a, b).bits; }
RC_INLINE uint32_t rc_vu_efu_add(uint32_t a, uint32_t b) { return rc_fpu_addsub(a, b, 0).bits; }
RC_INLINE uint32_t rc_vu_efu_sub(uint32_t a, uint32_t b) { return rc_fpu_addsub(a, b, 1).bits; }

/* x^2 + y^2 + z^2 (ESADD; ERSADD, ELENG, ERLENG build on it). */
RC_INLINE uint32_t rc_vu_efu_sqsum(uint32_t x, uint32_t y, uint32_t z)
{
	const uint32_t xx = rc_vu_efu_mul(x, x), yy = rc_vu_efu_mul(y, y), zz = rc_vu_efu_mul(z, z);
	return rc_vu_efu_add(rc_vu_efu_add(xx, yy), zz);
}

/* arctan(x) for t = (x - 1) / (x + 1), |t| <= 1:
 *   pi/4 + T1 t + T2 t^3 + T3 t^5 + T4 t^7 + T5 t^9 + T6 t^11 + T7 t^13 + T8 t^15. */
RC_FPU_OUTLINE uint32_t rc_vu_efu_atan_series(uint32_t t)
{
	static const uint32_t T[8] = {
		0x3F7FFFF5u, /* T1  0.999999344348907 */
		0xBEAAA61Cu, /* T2 -0.333298563957214 */
		0x3E4C40A6u, /* T3  0.199465364217758 */
		0xBE0E6C63u, /* T4 -0.139085337519646 */
		0x3DC577DFu, /* T5  0.096420042216778 */
		0xBD6501C4u, /* T6 -0.055909886956215 */
		0x3CB31652u, /* T7  0.021861229091883 */
		0xBB84D7E7u, /* T8 -0.004054057877511 */
	};
	const uint32_t t2 = rc_vu_efu_mul(t, t);
	uint32_t power = t, sum = rc_vu_efu_mul(T[0], t);
	for (unsigned k = 1; k < 8; ++k) {
		power = rc_vu_efu_mul(power, t2);
		sum = rc_vu_efu_add(sum, rc_vu_efu_mul(T[k], power));
	}
	return rc_vu_efu_add(sum, RC_VU_EFU_PI_4);
}

/* EATAN: arctan(x) through t = (x - 1) / (x + 1). EATANxy / EATANxz: arctan(y / x) (or z / x)
 * through t = (y - x) / (x + y). */
RC_INLINE uint32_t rc_vu_efu_atan(uint32_t x)
{
	return rc_vu_efu_atan_series(rc_vu_efu_div(rc_vu_efu_sub(x, RC_VU_EFU_ONE), rc_vu_efu_add(x, RC_VU_EFU_ONE)));
}
RC_INLINE uint32_t rc_vu_efu_atan2(uint32_t x, uint32_t y)
{
	return rc_vu_efu_atan_series(rc_vu_efu_div(rc_vu_efu_sub(y, x), rc_vu_efu_add(x, y)));
}

/* ESIN, for -pi/2 <= x <= pi/2: x + S1 x^3 + S2 x^5 + S3 x^7 + S4 x^9. */
RC_FPU_OUTLINE uint32_t rc_vu_efu_sin(uint32_t x)
{
	static const uint32_t S[4] = {
		0xBE2AAAA4u, /* S1 -0.166666567325592 */
		0x3C08873Eu, /* S2  0.008333025500178 */
		0xB94FB21Fu, /* S3 -0.000198074136279 */
		0x362E9C14u, /* S4  0.000002601886990 */
	};
	const uint32_t x2 = rc_vu_efu_mul(x, x);
	uint32_t power = x, sum = x;
	for (unsigned k = 0; k < 4; ++k) {
		power = rc_vu_efu_mul(power, x2);
		sum = rc_vu_efu_add(sum, rc_vu_efu_mul(S[k], power));
	}
	return sum;
}

/* EEXP: e^-x = 1 / (1 + E1 x + E2 x^2 + E3 x^3 + E4 x^4 + E5 x^5 + E6 x^6)^4. */
RC_FPU_OUTLINE uint32_t rc_vu_efu_exp(uint32_t x)
{
	static const uint32_t E[6] = {
		0x3E7FFFA8u, /* E1 0.249998688697815 */
		0x3D0007F4u, /* E2 0.031257584691048 */
		0x3B29D3FFu, /* E3 0.002591371303424 */
		0x3933E553u, /* E4 0.000171562001924 */
		0x36B63510u, /* E5 0.000005430199963 */
		0x353961ACu, /* E6 0.000000690600018 */
	};
	uint32_t power = x, sum = rc_vu_efu_mul(E[0], x);
	for (unsigned k = 1; k < 6; ++k) {
		power = rc_vu_efu_mul(power, x);
		sum = rc_vu_efu_add(sum, rc_vu_efu_mul(E[k], power));
	}
	sum = rc_vu_efu_add(sum, RC_VU_EFU_ONE);
	const uint32_t sq = rc_vu_efu_mul(sum, sum);
	return rc_vu_efu_div(RC_VU_EFU_ONE, rc_vu_efu_mul(sq, sq));
}

/* The lower instruction's T3 selector (bits 6-10 with the low two bits: 0x70-0x7e). */
#define RC_VU_EFU_ESADD 0x70u
#define RC_VU_EFU_ERSADD 0x71u
#define RC_VU_EFU_ELENG 0x72u
#define RC_VU_EFU_ERLENG 0x73u
#define RC_VU_EFU_EATANXY 0x74u
#define RC_VU_EFU_EATANXZ 0x75u
#define RC_VU_EFU_ESUM 0x76u
#define RC_VU_EFU_ESQRT 0x78u
#define RC_VU_EFU_ERSQRT 0x79u
#define RC_VU_EFU_ERCPR 0x7Au
#define RC_VU_EFU_ESIN 0x7Cu
#define RC_VU_EFU_EATAN 0x7Du
#define RC_VU_EFU_EEXP 0x7Eu

/* The latency in cycles until P holds the result (the manual's table); 0 for a selector that is
 * not an EFU operation (WAITP 0x7b and the gaps). */
RC_INLINE uint32_t rc_vu_efu_latency(uint32_t t3)
{
	switch (t3) {
	case RC_VU_EFU_ESADD: return 11u;
	case RC_VU_EFU_ERSADD: return 18u;
	case RC_VU_EFU_ELENG: return 18u;
	case RC_VU_EFU_ERLENG: return 24u;
	case RC_VU_EFU_EATANXY: case RC_VU_EFU_EATANXZ: case RC_VU_EFU_EATAN: return 54u;
	case RC_VU_EFU_ESUM: return 12u;
	case RC_VU_EFU_ESQRT: return 12u;
	case RC_VU_EFU_ERSQRT: return 18u;
	case RC_VU_EFU_ERCPR: return 12u;
	case RC_VU_EFU_ESIN: return 29u;
	case RC_VU_EFU_EEXP: return 44u;
	default: return 0u;
	}
}

/* P for an EFU operation on VF[fs] = (x, y, z, w) with f the lane fsf selects (ESQRT, ERSQRT,
 * ERCPR, ESIN, EATAN, EEXP). The square roots take |f|. 0 for a selector that is not one. */
RC_FPU_OUTLINE uint32_t rc_vu_efu_model(uint32_t t3, uint32_t x, uint32_t y, uint32_t z, uint32_t w, uint32_t f)
{
	switch (t3) {
	case RC_VU_EFU_ESADD: return rc_vu_efu_sqsum(x, y, z);
	case RC_VU_EFU_ERSADD: return rc_vu_efu_div(RC_VU_EFU_ONE, rc_vu_efu_sqsum(x, y, z));
	case RC_VU_EFU_ELENG: return rc_fpu_sqrt_bits(rc_vu_efu_sqsum(x, y, z));
	case RC_VU_EFU_ERLENG: return rc_vu_efu_div(RC_VU_EFU_ONE, rc_fpu_sqrt_bits(rc_vu_efu_sqsum(x, y, z)));
	case RC_VU_EFU_EATANXY: return rc_vu_efu_atan2(x, y);
	case RC_VU_EFU_EATANXZ: return rc_vu_efu_atan2(x, z);
	case RC_VU_EFU_ESUM: return rc_vu_efu_add(rc_vu_efu_add(rc_vu_efu_add(x, y), z), w);
	case RC_VU_EFU_ESQRT: return rc_fpu_sqrt_bits(f & 0x7FFFFFFFu);
	case RC_VU_EFU_ERSQRT: return rc_vu_efu_div(RC_VU_EFU_ONE, rc_fpu_sqrt_bits(f & 0x7FFFFFFFu));
	case RC_VU_EFU_ERCPR: return rc_vu_efu_div(RC_VU_EFU_ONE, f);
	case RC_VU_EFU_ESIN: return rc_vu_efu_sin(f);
	case RC_VU_EFU_EATAN: return rc_vu_efu_atan(f);
	case RC_VU_EFU_EEXP: return rc_vu_efu_exp(f);
	default: return 0u;
	}
}

#endif /* RC_HELPERS_VU_EFU_H */
