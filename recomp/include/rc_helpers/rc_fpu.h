/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * rc_fpu.h -- COP1: the compares (C.F/EQ/LT/LE.S) and the condition bit that BC1F/BC1T/BC1FL/
 * BC1TL test. Moves (MFC1, MTC1, LWC1, SWC1, MOV.S) are emitted inline. The arithmetic, FCR31
 * and the accumulator (Tier A, the exact EE model) are in fpu_model.h and fpu_cop1.h.
 *
 * Specification: ARMSX2 compares in doubles that hold every EE value exactly
 * (pcsx2/FPU.cpp:125-137 eeToDouble, :281-307 C_cond_S): exponent 0 reads as a signed zero
 * (denormals flush), exponent 255 is an ordinary binade (0x7FFFFFFF is the largest number,
 * not a NaN), and +0 == -0. The integer key below orders bit patterns the same way.
 */
#ifndef RC_FPU_H
#define RC_FPU_H

#include "rc_base.h"
#include "fpu_cop1.h"

#define RC_FCR31_C 0x00800000u

RC_INLINE int64_t rc_fkey(uint32_t f)
{
	const int64_t mag = (int64_t)(f & 0x7FFFFFFFu);
	if ((f & 0x7F800000u) == 0u)
		return 0;
	return (f & 0x80000000u) ? -mag : mag;
}

RC_INLINE uint32_t rc_fcond(uint32_t fcr31, int cond)
{
	return cond ? (fcr31 | RC_FCR31_C) : (fcr31 & ~RC_FCR31_C);
}

RC_INLINE uint32_t rc_c_eq(uint32_t fcr31, uint32_t fs, uint32_t ft) { return rc_fcond(fcr31, rc_fkey(fs) == rc_fkey(ft)); }
RC_INLINE uint32_t rc_c_lt(uint32_t fcr31, uint32_t fs, uint32_t ft) { return rc_fcond(fcr31, rc_fkey(fs) < rc_fkey(ft)); }
RC_INLINE uint32_t rc_c_le(uint32_t fcr31, uint32_t fs, uint32_t ft) { return rc_fcond(fcr31, rc_fkey(fs) <= rc_fkey(ft)); }

#endif /* RC_FPU_H */
