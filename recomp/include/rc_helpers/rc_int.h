/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * rc_int.h -- integer semantics of the EE for generated code.
 *
 * The specification is the ARMSX2 interpreter (tag 2.8.4, 25e7084fdefc):
 * pcsx2/R5900OpcodeImpl.cpp (ALU, shifts, MULT/DIV, traps, SA) and pcsx2/MMI.cpp:19-128
 * (MADD, the pipe-1 HI1/LO1 instructions). Results of 32-bit operations are sign-extended to
 * 64 bits; 64-bit operations leave bits 64-127 of the GPR alone (the emitter writes .lo only).
 */
#ifndef RC_INT_H
#define RC_INT_H

#include "rc_base.h"

/* ---- add/subtract with the overflow exception ------------------------------------------- */

/* ADD, ADDI, SUB (_add32_Overflow, R5900OpcodeImpl.cpp:50-66): the low 32 bits of both
 * operands as signed values, summed in 64 bits; overflow when bit 31 != bit 32. SUB passes
 * the low 32 bits of -rt, as ARMSX2 does (so rt = 0x80000000 does not overflow there). */
RC_INLINE int rc_add32_ov(uint32_t a, uint32_t b, uint64_t *out)
{
	const uint64_t s = rc_sx32(a) + rc_sx32(b);
	if (((s >> 31) & 1u) != ((s >> 32) & 1u))
		return 1;
	*out = s;
	return 0;
}

/* DADD, DADDI, DSUB (_add64_Overflow, :28-45). */
RC_INLINE int rc_add64_ov(uint64_t a, uint64_t b, uint64_t *out)
{
	const uint64_t s = a + b;
	if (((~(a ^ b)) & (a ^ s)) >> 63)
		return 1;
	*out = s;
	return 0;
}

/* ---- shifts (:480-499) ----------------------------------------------------------------- */

RC_INLINE uint64_t rc_sll(uint64_t rt, uint32_t s) { return rc_sx32((uint32_t)rt << (s & 31u)); }
RC_INLINE uint64_t rc_srl(uint64_t rt, uint32_t s) { return rc_sx32((uint32_t)rt >> (s & 31u)); }
RC_INLINE uint64_t rc_sra(uint64_t rt, uint32_t s)
{
	return rc_sx32((uint32_t)((int32_t)(uint32_t)rt >> (s & 31u)));
}
RC_INLINE uint64_t rc_dsll(uint64_t rt, uint32_t s) { return rt << (s & 63u); }
RC_INLINE uint64_t rc_dsrl(uint64_t rt, uint32_t s) { return rt >> (s & 63u); }
RC_INLINE uint64_t rc_dsra(uint64_t rt, uint32_t s) { return (uint64_t)((int64_t)rt >> (s & 63u)); }

/* ---- comparisons ------------------------------------------------------------------------ */

RC_INLINE uint64_t rc_slt(uint64_t a, uint64_t b) { return (int64_t)a < (int64_t)b ? 1u : 0u; }
RC_INLINE uint64_t rc_sltu(uint64_t a, uint64_t b) { return a < b ? 1u : 0u; }

/* ---- HI/LO: MULT, MULTU, DIV, DIVU, MADD, MADDU and the pipe-1 forms ------------------- */

/* Pipe 0 is HI/LO (hi.lo, lo.lo), pipe 1 is HI1/LO1 (hi.hi, lo.hi). Both halves of a result
 * are sign-extended from 32 bits, also for the unsigned forms (:429-450, MMI.cpp:77-128). */
RC_INLINE void rc_set_hilo(RcEe *c, int pipe, uint32_t lo, uint32_t hi)
{
	if (pipe) {
		c->lo.hi = rc_sx32(lo);
		c->hi.hi = rc_sx32(hi);
	} else {
		c->lo.lo = rc_sx32(lo);
		c->hi.lo = rc_sx32(hi);
	}
}

/* MULT/MULT1 (and the rd write the EE adds: rd = LO). Returns the new LO value. */
RC_INLINE uint64_t rc_mult(RcEe *c, int pipe, uint64_t rs, uint64_t rt)
{
	const uint64_t p = (uint64_t)((int64_t)(int32_t)(uint32_t)rs * (int64_t)(int32_t)(uint32_t)rt);
	rc_set_hilo(c, pipe, (uint32_t)p, (uint32_t)(p >> 32));
	return rc_sx32((uint32_t)p);
}

RC_INLINE uint64_t rc_multu(RcEe *c, int pipe, uint64_t rs, uint64_t rt)
{
	const uint64_t p = (uint64_t)(uint32_t)rs * (uint64_t)(uint32_t)rt;
	rc_set_hilo(c, pipe, (uint32_t)p, (uint32_t)(p >> 32));
	return rc_sx32((uint32_t)p);
}

/* MADD/MADD1 (MMI.cpp:19-46): {HI, LO} low words as one 64-bit accumulator, plus rs * rt. */
RC_INLINE uint64_t rc_madd(RcEe *c, int pipe, uint64_t rs, uint64_t rt, int is_unsigned)
{
	const uint64_t acc = pipe ? ((uint64_t)(uint32_t)c->lo.hi | ((uint64_t)(uint32_t)c->hi.hi << 32))
	                          : ((uint64_t)(uint32_t)c->lo.lo | ((uint64_t)(uint32_t)c->hi.lo << 32));
	const uint64_t p = is_unsigned
		? (uint64_t)(uint32_t)rs * (uint64_t)(uint32_t)rt
		: (uint64_t)((int64_t)(int32_t)(uint32_t)rs * (int64_t)(int32_t)(uint32_t)rt);
	const uint64_t s = acc + p;
	rc_set_hilo(c, pipe, (uint32_t)s, (uint32_t)(s >> 32));
	return rc_sx32((uint32_t)s);
}

/* DIV/DIV1 (:392-410, MMI.cpp:97-113): 0x80000000 / -1 gives LO = 0x80000000, HI = 0;
 * a zero divisor gives LO = (rs < 0 ? 1 : -1), HI = rs. */
RC_INLINE void rc_div(RcEe *c, int pipe, uint64_t rs, uint64_t rt)
{
	const uint32_t a = (uint32_t)rs, b = (uint32_t)rt;
	uint32_t q, r;
	if (a == 0x80000000u && b == 0xFFFFFFFFu) {
		q = 0x80000000u;
		r = 0u;
	} else if (b != 0u) {
		q = (uint32_t)((int32_t)a / (int32_t)b);
		r = (uint32_t)((int32_t)a % (int32_t)b);
	} else {
		q = (int32_t)a < 0 ? 1u : 0xFFFFFFFFu;
		r = a;
	}
	rc_set_hilo(c, pipe, q, r);
}

/* DIVU/DIVU1 (:412-426, MMI.cpp:115-128): a zero divisor gives LO = -1, HI = rs. */
RC_INLINE void rc_divu(RcEe *c, int pipe, uint64_t rs, uint64_t rt)
{
	const uint32_t a = (uint32_t)rs, b = (uint32_t)rt;
	if (b != 0u)
		rc_set_hilo(c, pipe, a / b, a % b);
	else
		rc_set_hilo(c, pipe, 0xFFFFFFFFu, a);
}

/* ---- SA (:1276-1283, :1334-1340) ------------------------------------------------------- */

RC_INLINE uint32_t rc_mtsab(uint64_t rs, uint32_t imm) { return ((uint32_t)rs & 0xFu) ^ (imm & 0xFu); }
RC_INLINE uint32_t rc_mtsah(uint64_t rs, uint32_t imm) { return (((uint32_t)rs & 0x7u) ^ (imm & 0x7u)) << 1; }

#endif /* RC_INT_H */
