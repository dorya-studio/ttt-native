/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * mmi.h -- the EE's MMI instructions (the 128-bit parallel set of the R5900) for generated code.
 * One function per instruction, rc_<mnemonic>; PMFHL and PMTHL
 * have one per sa variant. The lane arithmetic, compares, logic, interleaves, packs and
 * permutations go through simd128.h (NEON, SSE4.1 or the scalar reference); the multiply and
 * divide family, QFSRV, PLZCW, the variable shifts and the HI/LO moves are plain C per lane in
 * every backend.
 *
 * Specification: the ARMSX2 interpreter (tag 2.8.4, 25e7084fdefc), pcsx2/MMI.cpp,
 * cited by line below (GPL-3.0-or-later; re-implemented, not copied). Ground truth: ARMSX2's
 * console tables tests/ctest/core/recompilers/autocases.h (1743 rd rows and 422 HI/LO rows,
 * from the ps2autotests captures on a real PS2) and autocases_sa.h (148 QFSRV rows from a
 * first-party capture), and the ps2autotests captures themselves for the HI/LO moves that
 * autocases.h leaves out (tests/cpu/ee_simd/muldiv.expected); recomp/tests/mmi/ runs all of
 * them against every backend.
 *
 * Conventions:
 * - Operands are the 128-bit registers themselves (rc_u128: lo = bits 0-63, hi = 64-127). The
 *   generated code passes &c->gpr[0] for $zero, which the ABI keeps zero.
 *   Every helper reads all of its operands before it writes, so d may be s or t.
 * - MMI.cpp returns early when rd is $zero ("if (!_Rd_) return;"). The generated code then
 *   emits nothing for an instruction whose only effect is rd, and passes d = 0 to the helpers
 *   that also write HI/LO (PMADDW and the rest), which update HI/LO only.
 * - c->hi and c->lo are HI and LO as 128-bit registers (lo = pipe 0, hi = pipe 1, the layout of
 *   cpuRegs.HI/LO, R5900.h:117-118). Word i of a register is UL[i], halfword i is US[i], byte i
 *   is UC[i], counted from bit 0.
 * - No undefined behaviour: products and sums are formed in unsigned or wide types; signed
 *   division handles 0x80000000 / -1 and zero divisors first, as MMI.cpp does.
 */
#ifndef RC_MMI_H
#define RC_MMI_H

#include "rc_int.h"
#include "simd128.h"

/* ---- helpers ------------------------------------------------------------------------------ */

RC_INLINE int64_t rc_mmi_sw(uint64_t half) { return (int64_t)(int32_t)(uint32_t)half; }
RC_INLINE int32_t rc_mmi_sh(rc_u128 v, unsigned h) { return (int32_t)(int16_t)(uint16_t)rc_u128_lane(v, 16u, h); }

/* {HI.UL[2p], LO.UL[2p]} as one 64-bit value: the accumulator of pipe p (MMI.cpp:1036-1053). */
RC_INLINE uint64_t rc_mmi_acc(const RcEe *c, int p)
{
	const uint64_t lo = p ? c->lo.hi : c->lo.lo, hi = p ? c->hi.hi : c->hi.lo;
	return (lo & 0xFFFFFFFFull) | (hi << 32);
}

/* rd = {LO.UL[0], HI.UL[0], LO.UL[2], HI.UL[2]}: what the halfword multiplies write to rd. */
RC_INLINE void rc_mmi_rd_from_hilo(const RcEe *c, rc_u128 *d)
{
	const uint64_t lo0 = c->lo.lo, hi0 = c->hi.lo, lo1 = c->lo.hi, hi1 = c->hi.hi;
	d->lo = (lo0 & 0xFFFFFFFFull) | (hi0 << 32);
	d->hi = (lo1 & 0xFFFFFFFFull) | (hi1 << 32);
}

/* ==== MMI class (MMI.cpp:135-293) ============================================================ */

/* PLZCW (:135-142): per word of the low 64 bits, the leading bits equal to the sign bit, minus
 * one (Common::CountLeadingSignBits, common/BitUtils.h:74-86). Bits 64-127 of rd stay. */
RC_INLINE uint32_t rc_mmi_clsb_m1(uint32_t x)
{
	const uint32_t f = x ^ (uint32_t)((int32_t)x >> 31);  /* leading sign bits -> leading zeros */
	return (f == 0u ? 32u : (uint32_t)__builtin_clz(f)) - 1u;
}

RC_INLINE void rc_plzcw(rc_u128 *d, const rc_u128 *s)
{
	const uint64_t v = s->lo;
	d->lo = (uint64_t)rc_mmi_clsb_m1((uint32_t)v) | ((uint64_t)rc_mmi_clsb_m1((uint32_t)(v >> 32)) << 32);
}

/* PMFHL (:151-215), by sa: 0 LW, 1 UW, 2 SLW, 3 LH, 4 SH. Other sa values do nothing (the switch
 * has no default); the generated code emits nothing for them. */
RC_INLINE void rc_pmfhl_lw(const RcEe *c, rc_u128 *d) { rc_mmi_rd_from_hilo(c, d); }

RC_INLINE void rc_pmfhl_uw(const RcEe *c, rc_u128 *d)
{
	const uint64_t lo0 = c->lo.lo, hi0 = c->hi.lo, lo1 = c->lo.hi, hi1 = c->hi.hi;
	d->lo = (lo0 >> 32) | (hi0 & 0xFFFFFFFF00000000ull);
	d->hi = (lo1 >> 32) | (hi1 & 0xFFFFFFFF00000000ull);
}

/* SLW: {HI.UL[2p], LO.UL[2p]} as a signed 64-bit value, saturated to 32 bits, sign-extended. */
RC_INLINE uint64_t rc_mmi_slw(uint64_t lo, uint64_t hi)
{
	const int64_t v = (int64_t)(((hi & 0xFFFFFFFFull) << 32) | (lo & 0xFFFFFFFFull));
	if (v >= 0x7FFFFFFFll)
		return 0x000000007FFFFFFFull;
	if (v <= -0x80000000ll)
		return 0xFFFFFFFF80000000ull;
	return rc_sx32((uint32_t)lo);
}

RC_INLINE void rc_pmfhl_slw(const RcEe *c, rc_u128 *d)
{
	const uint64_t lo0 = c->lo.lo, hi0 = c->hi.lo, lo1 = c->lo.hi, hi1 = c->hi.hi;
	d->lo = rc_mmi_slw(lo0, hi0);
	d->hi = rc_mmi_slw(lo1, hi1);
}

/* LH: {LO.US[0], LO.US[2], HI.US[0], HI.US[2], LO.US[4], LO.US[6], HI.US[4], HI.US[6]}. */
RC_INLINE uint64_t rc_mmi_lh(uint64_t lo, uint64_t hi)
{
	return (lo & 0xFFFFull) | (((lo >> 32) & 0xFFFFull) << 16) | ((hi & 0xFFFFull) << 32) |
	       (((hi >> 32) & 0xFFFFull) << 48);
}

RC_INLINE void rc_pmfhl_lh(const RcEe *c, rc_u128 *d)
{
	const uint64_t lo0 = c->lo.lo, hi0 = c->hi.lo, lo1 = c->lo.hi, hi1 = c->hi.hi;
	d->lo = rc_mmi_lh(lo0, hi0);
	d->hi = rc_mmi_lh(lo1, hi1);
}

/* SH: every word of LO and HI as a signed value clamped to 16 bits (PMFHL_CLAMP, :144-149), in
 * the order LO.UL[0], LO.UL[1], HI.UL[0], HI.UL[1], then the same of words 2 and 3. */
RC_INLINE uint64_t rc_mmi_clamp16(uint32_t w)
{
	const int32_t v = (int32_t)w;
	return v > 0x7FFF ? 0x7FFFu : v < -0x8000 ? 0x8000u : (uint64_t)(uint16_t)(uint32_t)v;
}

RC_INLINE uint64_t rc_mmi_sh4(uint64_t lo, uint64_t hi)
{
	return rc_mmi_clamp16((uint32_t)lo) | (rc_mmi_clamp16((uint32_t)(lo >> 32)) << 16) |
	       (rc_mmi_clamp16((uint32_t)hi) << 32) | (rc_mmi_clamp16((uint32_t)(hi >> 32)) << 48);
}

RC_INLINE void rc_pmfhl_sh(const RcEe *c, rc_u128 *d)
{
	const uint64_t lo0 = c->lo.lo, hi0 = c->hi.lo, lo1 = c->lo.hi, hi1 = c->hi.hi;
	d->lo = rc_mmi_sh4(lo0, hi0);
	d->hi = rc_mmi_sh4(lo1, hi1);
}

/* PMTHL (:217-224): only sa = 0 (LW) does anything: LO.UL[0], HI.UL[0], LO.UL[2], HI.UL[2] =
 * rs words 0-3; the odd words of HI and LO stay. */
RC_INLINE void rc_pmthl_lw(RcEe *c, const rc_u128 *s)
{
	const uint64_t a = s->lo, b = s->hi;
	c->lo.lo = (c->lo.lo & 0xFFFFFFFF00000000ull) | (a & 0xFFFFFFFFull);
	c->hi.lo = (c->hi.lo & 0xFFFFFFFF00000000ull) | (a >> 32);
	c->lo.hi = (c->lo.hi & 0xFFFFFFFF00000000ull) | (b & 0xFFFFFFFFull);
	c->hi.hi = (c->hi.hi & 0xFFFFFFFF00000000ull) | (b >> 32);
}

/* Shifts by the sa field (:226-293): halfwords by sa & 15, words by sa (0-31). */
RC_INLINE void rc_psllh(rc_u128 *d, const rc_u128 *t, uint32_t sa) { rc_v_st(d, rc_v_sll16(rc_v_ld(t), sa & 15u)); }
RC_INLINE void rc_psrlh(rc_u128 *d, const rc_u128 *t, uint32_t sa) { rc_v_st(d, rc_v_srl16(rc_v_ld(t), sa & 15u)); }
RC_INLINE void rc_psrah(rc_u128 *d, const rc_u128 *t, uint32_t sa) { rc_v_st(d, rc_v_sra16(rc_v_ld(t), sa & 15u)); }
RC_INLINE void rc_psllw(rc_u128 *d, const rc_u128 *t, uint32_t sa) { rc_v_st(d, rc_v_sll32(rc_v_ld(t), sa & 31u)); }
RC_INLINE void rc_psrlw(rc_u128 *d, const rc_u128 *t, uint32_t sa) { rc_v_st(d, rc_v_srl32(rc_v_ld(t), sa & 31u)); }
RC_INLINE void rc_psraw(rc_u128 *d, const rc_u128 *t, uint32_t sa) { rc_v_st(d, rc_v_sra32(rc_v_ld(t), sa & 31u)); }

/* ==== MMI0 (MMI.cpp:298-706) ================================================================= */

#define RC_MMI_VV(name, expr)                                                                \
	RC_INLINE void name(rc_u128 *d, const rc_u128 *s, const rc_u128 *t)                      \
	{                                                                                        \
		const rc_v128 a = rc_v_ld(s), b = rc_v_ld(t);                                        \
		rc_v_st(d, expr);                                                                    \
	}

RC_MMI_VV(rc_paddw, rc_v_add32(a, b))       /* :298-307 */
RC_MMI_VV(rc_psubw, rc_v_sub32(a, b))       /* :309-318 */
RC_MMI_VV(rc_pcgtw, rc_v_cgt32(a, b))       /* :320-332 */
RC_MMI_VV(rc_pmaxw, rc_v_max32(a, b))       /* :334-346: rs > rt ? rs : rt */
RC_MMI_VV(rc_paddh, rc_v_add16(a, b))       /* :348-358 */
RC_MMI_VV(rc_psubh, rc_v_sub16(a, b))       /* :360-370 */
RC_MMI_VV(rc_pcgth, rc_v_cgt16(a, b))       /* :372-385 */
RC_MMI_VV(rc_pmaxh, rc_v_max16(a, b))       /* :387-400 */
RC_MMI_VV(rc_paddb, rc_v_add8(a, b))        /* :402-413 */
RC_MMI_VV(rc_psubb, rc_v_sub8(a, b))        /* :415-426 */
RC_MMI_VV(rc_pcgtb, rc_v_cgt8(a, b))        /* :428-442 */
RC_MMI_VV(rc_paddsw, rc_v_adds32(a, b))     /* :444-461: saturate to 0x7FFFFFFF / 0x80000000 */
RC_MMI_VV(rc_psubsw, rc_v_subs32(a, b))     /* :463-484 */
RC_MMI_VV(rc_pextlw, rc_v_ziplo32(b, a))    /* :486-496: {rt0, rs0, rt1, rs1} */
RC_MMI_VV(rc_ppacw, rc_v_packev32(b, a))    /* :498-508: {rt0, rt2, rs0, rs2} */
RC_MMI_VV(rc_paddsh, rc_v_adds16(a, b))     /* :510-528 */
RC_MMI_VV(rc_psubsh, rc_v_subs16(a, b))     /* :530-548 */
RC_MMI_VV(rc_pextlh, rc_v_ziplo16(b, a))    /* :550-564 */
RC_MMI_VV(rc_ppach, rc_v_packev16(b, a))    /* :566-580 */
RC_MMI_VV(rc_paddsb, rc_v_adds8(a, b))      /* :582-601 */
RC_MMI_VV(rc_psubsb, rc_v_subs8(a, b))      /* :603-622 */
RC_MMI_VV(rc_pextlb, rc_v_ziplo8(b, a))     /* :624-649 */
RC_MMI_VV(rc_ppacb, rc_v_packev8(b, a))     /* :651-676 */

/* PEXT5 (:678-691): per word, the 1-5-5-5 colour in bits 0-15 widened to 8-8-8-8 (each field in
 * the top of its byte, the 1-bit field to bit 31). */
RC_INLINE void rc_pext5(rc_u128 *d, const rc_u128 *t)
{
	const rc_v128 x = rc_v_ld(t);
	rc_v128 r = rc_v_sll32(rc_v_and(x, rc_v_dup32(0x0000001Fu)), 3u);
	r = rc_v_or(r, rc_v_sll32(rc_v_and(x, rc_v_dup32(0x000003E0u)), 6u));
	r = rc_v_or(r, rc_v_sll32(rc_v_and(x, rc_v_dup32(0x00007C00u)), 9u));
	r = rc_v_or(r, rc_v_sll32(rc_v_and(x, rc_v_dup32(0x00008000u)), 16u));
	rc_v_st(d, r);
}

/* PPAC5 (:693-706): the inverse packing. */
RC_INLINE void rc_ppac5(rc_u128 *d, const rc_u128 *t)
{
	const rc_v128 x = rc_v_ld(t);
	rc_v128 r = rc_v_and(rc_v_srl32(x, 3u), rc_v_dup32(0x0000001Fu));
	r = rc_v_or(r, rc_v_and(rc_v_srl32(x, 6u), rc_v_dup32(0x000003E0u)));
	r = rc_v_or(r, rc_v_and(rc_v_srl32(x, 9u), rc_v_dup32(0x00007C00u)));
	r = rc_v_or(r, rc_v_and(rc_v_srl32(x, 16u), rc_v_dup32(0x00008000u)));
	rc_v_st(d, r);
}

/* ==== MMI1 (MMI.cpp:711-1030) ================================================================ */

/* PABSW, PABSH (:711-725, :762-777): |rt|, with the most negative value clamped to the largest. */
RC_INLINE void rc_pabsw(rc_u128 *d, const rc_u128 *t) { rc_v_st(d, rc_v_abss32(rc_v_ld(t))); }
RC_INLINE void rc_pabsh(rc_u128 *d, const rc_u128 *t) { rc_v_st(d, rc_v_abss16(rc_v_ld(t))); }

RC_MMI_VV(rc_pceqw, rc_v_ceq32(a, b))       /* :727-739 */
RC_MMI_VV(rc_pminw, rc_v_min32(a, b))       /* :741-753: rs < rt ? rs : rt */
RC_MMI_VV(rc_padsbh, rc_v_lohi(rc_v_sub16(a, b), rc_v_add16(a, b)))  /* :755-760: halfwords 0-3 rs - rt, 4-7 rs + rt */
RC_MMI_VV(rc_pceqh, rc_v_ceq16(a, b))       /* :779-792 */
RC_MMI_VV(rc_pminh, rc_v_min16(a, b))       /* :794-807 */
RC_MMI_VV(rc_pceqb, rc_v_ceq8(a, b))        /* :809-823 */
RC_MMI_VV(rc_padduw, rc_v_addus32(a, b))    /* :825-840: saturate to 0xFFFFFFFF */
RC_MMI_VV(rc_psubuw, rc_v_subus32(a, b))    /* :842-857: saturate to 0 */
RC_MMI_VV(rc_pextuw, rc_v_ziphi32(b, a))    /* :859-869: {rt2, rs2, rt3, rs3} */
RC_MMI_VV(rc_padduh, rc_v_addus16(a, b))    /* :871-887 */
RC_MMI_VV(rc_psubuh, rc_v_subus16(a, b))    /* :889-905 */
RC_MMI_VV(rc_pextuh, rc_v_ziphi16(b, a))    /* :907-922 */
RC_MMI_VV(rc_paddub, rc_v_addus8(a, b))     /* :924-941 */
RC_MMI_VV(rc_psubub, rc_v_subus8(a, b))     /* :943-959 */
RC_MMI_VV(rc_pextub, rc_v_ziphi8(b, a))     /* :961-983 */

/* QFSRV (:986-1030): the low 128 bits of the 256-bit value {rs:rt} shifted right by sa bytes.
 * ARMSX2 shifts by c->sa << 3 unmasked; SA holds 0-15 (MTSA masks it, and the first-party
 * capture autocases_sa.h shows SA is four bits), so the mask here changes nothing reachable and
 * keeps every shift below 64. */
RC_INLINE void rc_qfsrv(rc_u128 *d, const rc_u128 *s, const rc_u128 *t, uint32_t sa)
{
	const uint64_t w0 = t->lo, w1 = t->hi, w2 = s->lo, w3 = s->hi;
	const unsigned n = (sa & 15u) * 8u;
	uint64_t lo, hi;
	if (n == 0u) {
		lo = w0;
		hi = w1;
	} else if (n < 64u) {
		lo = (w0 >> n) | (w1 << (64u - n));
		hi = (w1 >> n) | (w2 << (64u - n));
	} else if (n == 64u) {
		lo = w1;
		hi = w2;
	} else {
		const unsigned m = n - 64u;
		lo = (w1 >> m) | (w2 << (64u - m));
		hi = (w2 >> m) | (w3 << (64u - m));
	}
	d->lo = lo;
	d->hi = hi;
}

/* ==== MMI2 (MMI.cpp:1036-1463) =============================================================== */

/* PMADDW, PMSUBW (:1036-1111): pipe p (words 2p of rs and rt) multiplies into its 64-bit
 * accumulator {HI.UL[2p], LO.UL[2p]} as one value (the packed form ARMSX2 scored 64/64 against
 * the console); LO and HI of the pipe get the halves sign-extended; rd's doubleword p gets the
 * 64-bit result. */
RC_INLINE void rc_mmi_mac_w(RcEe *c, rc_u128 *d, const rc_u128 *s, const rc_u128 *t, int sub)
{
	const uint64_t p0 = (uint64_t)(rc_mmi_sw(s->lo) * rc_mmi_sw(t->lo));
	const uint64_t p1 = (uint64_t)(rc_mmi_sw(s->hi) * rc_mmi_sw(t->hi));
	const uint64_t r0 = sub ? rc_mmi_acc(c, 0) - p0 : rc_mmi_acc(c, 0) + p0;
	const uint64_t r1 = sub ? rc_mmi_acc(c, 1) - p1 : rc_mmi_acc(c, 1) + p1;
	rc_set_hilo(c, 0, (uint32_t)r0, (uint32_t)(r0 >> 32));
	rc_set_hilo(c, 1, (uint32_t)r1, (uint32_t)(r1 >> 32));
	if (d) {
		d->lo = r0;
		d->hi = r1;
	}
}

RC_INLINE void rc_pmaddw(RcEe *c, rc_u128 *d, const rc_u128 *s, const rc_u128 *t) { rc_mmi_mac_w(c, d, s, t, 0); }
RC_INLINE void rc_pmsubw(RcEe *c, rc_u128 *d, const rc_u128 *s, const rc_u128 *t) { rc_mmi_mac_w(c, d, s, t, 1); }

/* PSLLVW, PSRLVW (:1072-1088), PSRAVW (:1485-1492): words 0 and 2 of rt shifted by the low five
 * bits of words 0 and 2 of rs, each result sign-extended into its doubleword. */
RC_INLINE void rc_psllvw(rc_u128 *d, const rc_u128 *s, const rc_u128 *t)
{
	const uint64_t a0 = s->lo, a1 = s->hi, b0 = t->lo, b1 = t->hi;
	d->lo = rc_sll(b0, (uint32_t)a0);
	d->hi = rc_sll(b1, (uint32_t)a1);
}

RC_INLINE void rc_psrlvw(rc_u128 *d, const rc_u128 *s, const rc_u128 *t)
{
	const uint64_t a0 = s->lo, a1 = s->hi, b0 = t->lo, b1 = t->hi;
	d->lo = rc_srl(b0, (uint32_t)a0);
	d->hi = rc_srl(b1, (uint32_t)a1);
}

RC_INLINE void rc_psravw(rc_u128 *d, const rc_u128 *s, const rc_u128 *t)
{
	const uint64_t a0 = s->lo, a1 = s->hi, b0 = t->lo, b1 = t->hi;
	d->lo = rc_sra(b0, (uint32_t)a0);
	d->hi = rc_sra(b1, (uint32_t)a1);
}

/* PMFHI, PMFLO (:1113-1125), PMTHI, PMTLO (:1494-1502): all 128 bits. */
RC_INLINE void rc_pmfhi(const RcEe *c, rc_u128 *d) { *d = c->hi; }
RC_INLINE void rc_pmflo(const RcEe *c, rc_u128 *d) { *d = c->lo; }
RC_INLINE void rc_pmthi(RcEe *c, const rc_u128 *s) { c->hi = *s; }
RC_INLINE void rc_pmtlo(RcEe *c, const rc_u128 *s) { c->lo = *s; }

/* PINTH (:1127-1141): {rt.US[0], rs.US[4], rt.US[1], rs.US[5], ..., rt.US[3], rs.US[7]}. */
RC_MMI_VV(rc_pinth, rc_v_ziplo16(b, rc_v_ziphi64(a, a)))

/* PMULTW, PMULTUW (:1143-1156, :1520-1534): per pipe, the 64-bit product of words 2p; LO and HI
 * get its halves sign-extended (also for the unsigned form), rd's doubleword p the product. */
RC_INLINE void rc_pmultw(RcEe *c, rc_u128 *d, const rc_u128 *s, const rc_u128 *t)
{
	const uint64_t r0 = (uint64_t)(rc_mmi_sw(s->lo) * rc_mmi_sw(t->lo));
	const uint64_t r1 = (uint64_t)(rc_mmi_sw(s->hi) * rc_mmi_sw(t->hi));
	rc_set_hilo(c, 0, (uint32_t)r0, (uint32_t)(r0 >> 32));
	rc_set_hilo(c, 1, (uint32_t)r1, (uint32_t)(r1 >> 32));
	if (d) {
		d->lo = r0;
		d->hi = r1;
	}
}

RC_INLINE void rc_pmultuw(RcEe *c, rc_u128 *d, const rc_u128 *s, const rc_u128 *t)
{
	const uint64_t r0 = (uint64_t)(uint32_t)s->lo * (uint64_t)(uint32_t)t->lo;
	const uint64_t r1 = (uint64_t)(uint32_t)s->hi * (uint64_t)(uint32_t)t->hi;
	rc_set_hilo(c, 0, (uint32_t)r0, (uint32_t)(r0 >> 32));
	rc_set_hilo(c, 1, (uint32_t)r1, (uint32_t)(r1 >> 32));
	if (d) {
		d->lo = r0;
		d->hi = r1;
	}
}

/* PMADDUW (:1469-1483): the unsigned product added to the pipe's 64-bit accumulator. */
RC_INLINE void rc_pmadduw(RcEe *c, rc_u128 *d, const rc_u128 *s, const rc_u128 *t)
{
	const uint64_t r0 = rc_mmi_acc(c, 0) + (uint64_t)(uint32_t)s->lo * (uint64_t)(uint32_t)t->lo;
	const uint64_t r1 = rc_mmi_acc(c, 1) + (uint64_t)(uint32_t)s->hi * (uint64_t)(uint32_t)t->hi;
	rc_set_hilo(c, 0, (uint32_t)r0, (uint32_t)(r0 >> 32));
	rc_set_hilo(c, 1, (uint32_t)r1, (uint32_t)(r1 >> 32));
	if (d) {
		d->lo = r0;
		d->hi = r1;
	}
}

/* PDIVW, PDIVUW (:1158-1180, :1536-1552): DIV and DIVU on words 0 and 2, into pipe 0 and pipe 1,
 * with the edge cases of DIV1/DIVU1 (rc_div, rc_divu). */
RC_INLINE void rc_pdivw(RcEe *c, const rc_u128 *s, const rc_u128 *t)
{
	const uint64_t a0 = s->lo, a1 = s->hi, b0 = t->lo, b1 = t->hi;
	rc_div(c, 0, a0, b0);
	rc_div(c, 1, a1, b1);
}

RC_INLINE void rc_pdivuw(RcEe *c, const rc_u128 *s, const rc_u128 *t)
{
	const uint64_t a0 = s->lo, a1 = s->hi, b0 = t->lo, b1 = t->hi;
	rc_divu(c, 0, a0, b0);
	rc_divu(c, 1, a1, b1);
}

/* PDIVBW (:1418-1439): each word of rs divided by halfword 0 of rt (signed); quotient i into
 * LO.UL[i], remainder into HI.UL[i] (no sign extension: all four words). 0x80000000 / -1 gives
 * 0x80000000 rem 0; a zero divisor gives (rs < 0 ? 1 : -1) rem rs. */
RC_INLINE void rc_pdivbw(RcEe *c, const rc_u128 *s, const rc_u128 *t)
{
	const rc_u128 a = *s;
	const int32_t b = (int32_t)(int16_t)(uint16_t)t->lo;
	rc_u128 q = {0u, 0u}, r = {0u, 0u};
	for (unsigned n = 0; n < 4u; ++n) {
		const uint32_t x = (uint32_t)rc_u128_lane(a, 32u, n);
		uint32_t qn, rn;
		if (x == 0x80000000u && b == -1) {
			qn = 0x80000000u;
			rn = 0u;
		} else if (b != 0) {
			qn = (uint32_t)((int32_t)x / b);
			rn = (uint32_t)((int32_t)x % b);
		} else {
			qn = (int32_t)x < 0 ? 1u : 0xFFFFFFFFu;
			rn = x;
		}
		rc_u128_set_lane(&q, 32u, n, qn);
		rc_u128_set_lane(&r, 32u, n, rn);
	}
	c->lo = q;
	c->hi = r;
}

/* PCPYLD (:1182-1189): {rt.UD[0], rs.UD[0]}; PCPYUD (:1554-1561): {rs.UD[1], rt.UD[1]}. */
RC_MMI_VV(rc_pcpyld, rc_v_ziplo64(b, a))

/* PMADDH, PMSUBH, PMULTH (:1191-1229, :1277-1314, :1379-1416): the eight halfword products
 * rs.SS[h] * rt.SS[h] go to one word each, wrapping at 32 bits: h = 0, 1 -> LO.UL[0, 1];
 * 2, 3 -> HI.UL[0, 1]; 4, 5 -> LO.UL[2, 3]; 6, 7 -> HI.UL[2, 3]. PMADDH adds to the word,
 * PMSUBH subtracts, PMULTH replaces it. rd = {LO.UL[0], HI.UL[0], LO.UL[2], HI.UL[2]}. */
RC_INLINE void rc_mmi_mac_h(RcEe *c, rc_u128 *d, const rc_u128 *s, const rc_u128 *t, int mode)
{
	const rc_u128 a = *s, b = *t;
	rc_u128 lo = c->lo, hi = c->hi;
	for (unsigned h = 0; h < 8u; ++h) {
		rc_u128 *reg = ((h >> 1) & 1u) ? &hi : &lo;
		const unsigned w = (h & 1u) | ((h >> 2) << 1);
		const uint32_t p = (uint32_t)(rc_mmi_sh(a, h) * rc_mmi_sh(b, h));
		const uint32_t old = (uint32_t)rc_u128_lane(*reg, 32u, w);
		rc_u128_set_lane(reg, 32u, w, mode == 0 ? p : mode > 0 ? old + p : old - p);
	}
	c->lo = lo;
	c->hi = hi;
	if (d)
		rc_mmi_rd_from_hilo(c, d);
}

RC_INLINE void rc_pmaddh(RcEe *c, rc_u128 *d, const rc_u128 *s, const rc_u128 *t) { rc_mmi_mac_h(c, d, s, t, 1); }
RC_INLINE void rc_pmsubh(RcEe *c, rc_u128 *d, const rc_u128 *s, const rc_u128 *t) { rc_mmi_mac_h(c, d, s, t, -1); }
RC_INLINE void rc_pmulth(RcEe *c, rc_u128 *d, const rc_u128 *s, const rc_u128 *t) { rc_mmi_mac_h(c, d, s, t, 0); }

/* PHMADH, PHMSBH (:1231-1261, :1316-1345): for each halfword pair k (halfwords 2k, 2k+1), with
 * p(h) = rs.SS[h] * rt.SS[h]: word 2(k >> 1) of LO (k even) or HI (k odd) gets
 * p(2k+1) + p(2k) (PHMADH) or p(2k+1) - p(2k) (PHMSBH), wrapping at 32 bits, and the word after
 * it gets p(2k+1) (PHMADH) or ~p(2k+1) (PHMSBH, "undocumented behaviour" at :1323, :1331).
 * rd = {LO.UL[0], HI.UL[0], LO.UL[2], HI.UL[2]}. */
RC_INLINE void rc_mmi_hmac_h(RcEe *c, rc_u128 *d, const rc_u128 *s, const rc_u128 *t, int sub)
{
	const rc_u128 a = *s, b = *t;
	rc_u128 lo = c->lo, hi = c->hi;
	for (unsigned k = 0; k < 4u; ++k) {
		rc_u128 *reg = (k & 1u) ? &hi : &lo;
		const unsigned w = (k >> 1) * 2u;
		const uint32_t p_lo = (uint32_t)(rc_mmi_sh(a, 2u * k) * rc_mmi_sh(b, 2u * k));
		const uint32_t p_hi = (uint32_t)(rc_mmi_sh(a, 2u * k + 1u) * rc_mmi_sh(b, 2u * k + 1u));
		rc_u128_set_lane(reg, 32u, w, sub ? p_hi - p_lo : p_hi + p_lo);
		rc_u128_set_lane(reg, 32u, w + 1u, sub ? ~p_hi : p_hi);
	}
	c->lo = lo;
	c->hi = hi;
	if (d)
		rc_mmi_rd_from_hilo(c, d);
}

RC_INLINE void rc_phmadh(RcEe *c, rc_u128 *d, const rc_u128 *s, const rc_u128 *t) { rc_mmi_hmac_h(c, d, s, t, 0); }
RC_INLINE void rc_phmsbh(RcEe *c, rc_u128 *d, const rc_u128 *s, const rc_u128 *t) { rc_mmi_hmac_h(c, d, s, t, 1); }

RC_MMI_VV(rc_pand, rc_v_and(a, b))          /* :1263-1268 */
RC_MMI_VV(rc_pxor, rc_v_xor(a, b))          /* :1270-1275 */

/* Permutations of rt (halfword or word lanes), as byte indices for rc_v_perm8. */
#define RC_MMI_PERM(name, ...)                                                               \
	RC_INLINE void name(rc_u128 *d, const rc_u128 *t)                                        \
	{                                                                                        \
		static const uint8_t idx[16] = {__VA_ARGS__};                                        \
		rc_v_st(d, rc_v_perm8(rc_v_ld(t), idx));                                             \
	}
/* Byte indices of halfword h and word w. */
#define RC_MMI_IX_H(h) (uint8_t)(2u * (h)), (uint8_t)(2u * (h) + 1u)
#define RC_MMI_IX_W(w) (uint8_t)(4u * (w)), (uint8_t)(4u * (w) + 1u), (uint8_t)(4u * (w) + 2u), (uint8_t)(4u * (w) + 3u)

/* PEXEH (:1347-1361): halfwords {2, 1, 0, 3, 6, 5, 4, 7} of rt. */
RC_MMI_PERM(rc_pexeh, RC_MMI_IX_H(2), RC_MMI_IX_H(1), RC_MMI_IX_H(0), RC_MMI_IX_H(3), RC_MMI_IX_H(6), RC_MMI_IX_H(5), RC_MMI_IX_H(4), RC_MMI_IX_H(7))
/* PREVH (:1363-1377): {3, 2, 1, 0, 7, 6, 5, 4}. */
RC_MMI_PERM(rc_prevh, RC_MMI_IX_H(3), RC_MMI_IX_H(2), RC_MMI_IX_H(1), RC_MMI_IX_H(0), RC_MMI_IX_H(7), RC_MMI_IX_H(6), RC_MMI_IX_H(5), RC_MMI_IX_H(4))
/* PEXEW (:1441-1451): words {2, 1, 0, 3}. */
RC_MMI_PERM(rc_pexew, RC_MMI_IX_W(2), RC_MMI_IX_W(1), RC_MMI_IX_W(0), RC_MMI_IX_W(3))
/* PROT3W (:1453-1463): words {1, 2, 0, 3}. */
RC_MMI_PERM(rc_prot3w, RC_MMI_IX_W(1), RC_MMI_IX_W(2), RC_MMI_IX_W(0), RC_MMI_IX_W(3))

/* ==== MMI3 (MMI.cpp:1469-1619) =============================================================== */

/* PINTEH (:1504-1518): {rt.US[0], rs.US[0], rt.US[2], rs.US[2], ..., rt.US[6], rs.US[6]}. */
RC_MMI_VV(rc_pinteh, rc_v_trnev16(b, a))
RC_MMI_VV(rc_pcpyud, rc_v_ziphi64(a, b))
RC_MMI_VV(rc_por, rc_v_or(a, b))            /* :1563-1568 */
RC_MMI_VV(rc_pnor, rc_v_nor(a, b))          /* :1570-1575 */

/* PEXCH (:1577-1591): halfwords {0, 2, 1, 3, 4, 6, 5, 7}. */
RC_MMI_PERM(rc_pexch, RC_MMI_IX_H(0), RC_MMI_IX_H(2), RC_MMI_IX_H(1), RC_MMI_IX_H(3), RC_MMI_IX_H(4), RC_MMI_IX_H(6), RC_MMI_IX_H(5), RC_MMI_IX_H(7))
/* PCPYH (:1593-1607): halfword 0 into halfwords 0-3, halfword 4 into 4-7. */
RC_MMI_PERM(rc_pcpyh, RC_MMI_IX_H(0), RC_MMI_IX_H(0), RC_MMI_IX_H(0), RC_MMI_IX_H(0), RC_MMI_IX_H(4), RC_MMI_IX_H(4), RC_MMI_IX_H(4), RC_MMI_IX_H(4))
/* PEXCW (:1609-1619): words {0, 2, 1, 3}. */
RC_MMI_PERM(rc_pexcw, RC_MMI_IX_W(0), RC_MMI_IX_W(2), RC_MMI_IX_W(1), RC_MMI_IX_W(3))

#undef RC_MMI_VV
#undef RC_MMI_PERM
#undef RC_MMI_IX_H
#undef RC_MMI_IX_W

#endif /* RC_MMI_H */
