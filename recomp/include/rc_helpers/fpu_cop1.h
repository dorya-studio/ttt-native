/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * fpu_cop1.h -- the COP1 instructions that compute (Tier A), as rc-codegen emits them:
 * the arithmetic of fpu_model.h plus what each instruction does
 * to FCR31 and to the accumulator. Operands and results are EE words (RcEe.fpr[], .facc);
 * every helper reads all its operands before the caller writes the destination, so fd may
 * alias fs or ft and the accumulator forms may read the ACC they write (FPU.cpp:819-821).
 *
 * FCR31 per instruction (FPU.cpp, cited per helper):
 *   ADD/SUB/MUL and the A-forms   clear O and U, then raise O|SO or U|SU from the exact result
 *   MADD/MSUB/MADDA/MSUBA         the same twice: on the product, then on the accumulate
 *   ABS/NEG/MAX/MIN               clear O and U
 *   DIV/SQRT/RSQRT                clear I and D, then raise I|SI or D|SD; O and U untouched
 *   MOV, CVT.S, CVT.W, MFC1/MTC1  no flag change
 * FCR31 is kept as written (CTC1 stores the whole word, FPU.cpp:879-882) and masked on read
 * (CFC1, :867-877); only C (bit 23) is read otherwise, by BC1x.
 *
 * The arithmetic helpers are out of line (RC_FPU_OUTLINE, fpu_model.h); the bit operations
 * and the control-register accesses are inlined.
 */
#ifndef RC_FPU_COP1_H
#define RC_FPU_COP1_H

#include "fpu_model.h"

/* raiseOrClearOU (FPU.cpp:209-216): both causes are cleared before either is raised. */
RC_INLINE uint32_t rc_fpu_set_ou(RcEe *c, RcFpuRes r)
{
	c->fcr31 = (c->fcr31 & ~(RC_FCR31_O | RC_FCR31_U)) | r.flags;
	return r.bits;
}

/* ADD.S, ADDA.S (FPU.cpp:823-833) and SUB.S, SUBA.S (:1252-1262). */
RC_FPU_OUTLINE uint32_t rc_add_s(RcEe *c, uint32_t fs, uint32_t ft) { return rc_fpu_set_ou(c, rc_fpu_addsub(fs, ft, 0)); }
RC_FPU_OUTLINE uint32_t rc_sub_s(RcEe *c, uint32_t fs, uint32_t ft) { return rc_fpu_set_ou(c, rc_fpu_addsub(fs, ft, 1)); }

/* MUL.S, MULA.S (FPU.cpp:1175-1185). */
RC_FPU_OUTLINE uint32_t rc_mul_s(RcEe *c, uint32_t fs, uint32_t ft) { return rc_fpu_set_ou(c, rc_fpu_mul(fs, ft)); }

/* MADD.S, MSUB.S, MADDA.S, MSUBA.S (eeMulAccumulate and its callers, FPU.cpp:1098-1161): the
 * product is rounded to an EE single (multiplier deficit included) before the accumulate sees
 * it, negated for the subtracting forms, and added to ACC by the guard-bit-less adder: two
 * roundings, never a fused multiply-add. A product above 0x7FFFFFFF ends the instruction: the
 * result is the (negated) saturated product and ACC is not read. Flags are raised twice. */
RC_FPU_OUTLINE uint32_t rc_madd_s(RcEe *c, uint32_t acc, uint32_t fs, uint32_t ft, int issub)
{
	const RcFpuExact x = rc_fpu_mul_exact(fs, ft);
	const uint32_t prod = rc_fpu_set_ou(c, rc_fpu_mul_x(fs, ft, x)) ^ (issub ? RC_FPU_SIGN : 0u);
	if (rc_fpu_above_max(x))
		return prod;
	return rc_fpu_set_ou(c, rc_fpu_addsub(acc, prod, 0));
}

/* DIV.S (FPU.cpp:894-906, checkDivideByZero :256-268): a divisor with exponent field 0 raises
 * I|SI when the dividend's is 0 too, else D|SD, and returns 0x7FFFFFFF signed by the xor. */
RC_FPU_OUTLINE uint32_t rc_div_s(RcEe *c, uint32_t fs, uint32_t ft)
{
	c->fcr31 &= ~(RC_FCR31_I | RC_FCR31_D);
	if ((ft & 0x7F800000u) == 0u) {
		c->fcr31 |= (fs & 0x7F800000u) == 0u ? (RC_FCR31_I | RC_FCR31_SI) : (RC_FCR31_D | RC_FCR31_SD);
		return ((fs ^ ft) & RC_FPU_SIGN) | RC_FPU_EEMAX;
	}
	return rc_fpu_divide(fs, ft);
}

/* SQRT.S (FPU.cpp:1235-1250): I|SI on the sign bit alone (-0 and negative denormals too);
 * the root is of |ft|. */
RC_FPU_OUTLINE uint32_t rc_sqrt_s(RcEe *c, uint32_t ft)
{
	c->fcr31 &= ~(RC_FCR31_I | RC_FCR31_D);
	if (ft & RC_FPU_SIGN)
		c->fcr31 |= RC_FCR31_I | RC_FCR31_SI;
	return rc_fpu_sqrt_bits(ft);
}

/* RSQRT.S (FPU.cpp:1192-1233): DIV.S of fs by SQRT.S of ft, with a 24-bit single in between.
 * The sign of ft raises I|SI first; a zero ft then raises I|SI (zero fs) or D|SD and returns
 * 0x7FFFFFFF with the sign of fs alone. */
RC_FPU_OUTLINE uint32_t rc_rsqrt_s(RcEe *c, uint32_t fs, uint32_t ft)
{
	c->fcr31 &= ~(RC_FCR31_D | RC_FCR31_I);
	if (ft & RC_FPU_SIGN)
		c->fcr31 |= RC_FCR31_I | RC_FCR31_SI;
	if ((ft & 0x7F800000u) == 0u) {
		c->fcr31 |= (fs & 0x7F800000u) == 0u ? (RC_FCR31_I | RC_FCR31_SI) : (RC_FCR31_D | RC_FCR31_SD);
		return (fs & RC_FPU_SIGN) | RC_FPU_EEMAX;
	}
	return rc_fpu_divide(fs, rc_fpu_sqrt_bits(ft));
}

/* ABS.S, NEG.S (FPU.cpp:814-817, 1187-1190) and MAX.S, MIN.S (:1126-1139): bit operations
 * that clear O and U. */
RC_INLINE uint32_t rc_fpu_clear_ou(RcEe *c, uint32_t v)
{
	c->fcr31 &= ~(RC_FCR31_O | RC_FCR31_U);
	return v;
}
RC_INLINE uint32_t rc_abs_s(RcEe *c, uint32_t fs) { return rc_fpu_clear_ou(c, fs & 0x7FFFFFFFu); }
RC_INLINE uint32_t rc_neg_s(RcEe *c, uint32_t fs) { return rc_fpu_clear_ou(c, fs ^ RC_FPU_SIGN); }
RC_INLINE uint32_t rc_max_s(RcEe *c, uint32_t fs, uint32_t ft) { return rc_fpu_clear_ou(c, rc_fpu_max(fs, ft)); }
RC_INLINE uint32_t rc_min_s(RcEe *c, uint32_t fs, uint32_t ft) { return rc_fpu_clear_ou(c, rc_fpu_min(fs, ft)); }

/* CVT.S.W and CVT.W.S (FPU.cpp:884-892): no flag change. */
RC_INLINE uint32_t rc_cvt_s(uint32_t fs) { return rc_fpu_cvt_s(fs); }
RC_INLINE uint32_t rc_cvt_w(uint32_t fs) { return rc_fpu_cvt_w(fs); }

/* CFC1 (FPU.cpp:867-877): only bit 4 of the register field is decoded; 16-31 read FCR31
 * through the console mask, 0-15 read FCR0. Sign-extended into the low 64 bits of rt. */
RC_INLINE uint64_t rc_cfc1(const RcEe *c, uint32_t fs)
{
	return rc_sx32(fs >= 16u ? ((c->fcr31 & RC_FCR31_READ_MASK) | RC_FCR31_READ_ONES) : RC_FCR0_VALUE);
}

/* CTC1 (FPU.cpp:879-882): only register 31 is written, with the whole low word of rt. */
RC_INLINE void rc_ctc1(RcEe *c, uint32_t fs, uint32_t v)
{
	if (fs == 31u)
		c->fcr31 = v;
}

#endif /* RC_FPU_COP1_H */
