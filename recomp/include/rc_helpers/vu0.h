/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * vu0.h -- VU0 in macro mode (COP2) for generated code: the 33
 * non-arithmetic instructions of translator 0.4.0, the 85 FMAC instructions of 0.4.1 (ADD,
 * SUB, MUL, MADD, MSUB with their bc, i, q and A forms, MAX, MINI, OPMULA, OPMSUB, ABS) and the
 * 12 of 0.4.2: the divide unit (DIV, SQRT, RSQRT), the conversions (ITOF0/4/12/15,
 * FTOI0/4/12/15) and CLIP.
 *
 * Specification: the ARMSX2 interpreter (tag 2.8.4, 25e7084fdefc), pcsx2/VU0.cpp,
 * COP2.cpp, VUops.cpp and VUflags.cpp, and for the FMAC arithmetic EeFpuModel (FPU.cpp,
 * EeFpuModel.h) through fpu_model.h, cited by line below (GPL-3.0-or-later; re-implemented, not
 * copied). Integers only, as fpu_model.h: no host floating point.
 *
 * Conventions (rc_abi.h RcVu0):
 * - A VF register is an rc_u128 of four 32-bit lanes, x = bits 0-31 of lo, y = bits 32-63,
 *   z = bits 0-31 of hi, w = bits 32-63. dest is the instruction's dest field, bits 21-24 of
 *   the word: x = 8, y = 4, z = 2, w = 1 (VUops.cpp:64-67 _X, _Y, _Z, _W).
 * - Register fields: ft or it = bits 16-20, fs or is = bits 11-15, fd or id = bits 6-10. A VF
 *   field is 5 bits; a VI field is the low 4 bits (VUops.cpp:57-62 _It_, _Is_, _Id_), so the
 *   emitter passes VI indices already masked.
 * - VI1-VI15 are 16-bit registers in the low half of vi[i] (ARMSX2 writes US[0] or SS[0]); a
 *   write keeps the upper half. VI0 and VF0 are never written: the emitter drops every write to
 *   them, as ARMSX2 does.
 * - The flags are VI16 (STATUS), VI17 (MAC) and VI18 (CLIP) alone, and Q is VI22: ARMSX2's
 *   interpreter-only copies (statusflag, macflag, clipflag, q) are their view in macro mode,
 *   so an FMAC computes MAC from its lanes and merges STATUS as SYNCMSFLAGS does
 *   (VUops.cpp:4059-4063), a divide writes VI22 and STATUS's D/I as SYNCFDIV does (:4080-4084)
 *   and CLIP shifts VI18 as SYNCCLIPFLAG copies it (:4065-4068).
 * - VU0 data memory is guest memory at 0x11004000 (4 KiB, mirrored four times; ARMSX2's
 *   Memory.cpp:562-577 maps VU0.Mem there): the memory instructions go through rc_mem.h with the
 *   VU address & 0xFFF (VUops.cpp:1204-1212, GET_VU_MEM). An address with bit 0x4000 set reaches
 *   VU1's VF and VI registers instead; the emitter stops there with RC_FATAL_VU1_WINDOW before
 *   these helpers run.
 * - pend is the cost not yet charged to c->budget (rc_mem.h).
 */
#ifndef RC_VU0_H
#define RC_VU0_H

#include "fpu_model.h"
#include "rc_mem.h"

#define RC_VU0_DATA_BASE 0x11004000u  /* VU0 data memory as the EE sees it */
#define RC_VU0_VI_STATUS 16u            /* REG_STATUS_FLAG (VU.h:9) */
#define RC_VU0_VI_MAC 17u               /* REG_MAC_FLAG (VU.h:10) */
#define RC_VU0_VI_R 20u                 /* REG_R, the random-number register (VU.h:13) */
#define RC_VU0_VI_I 21u                 /* REG_I (VU.h:14) */
#define RC_VU0_VI_Q 22u                 /* REG_Q (VU.h:15) */

/* ---- lanes and VI ------------------------------------------------------------------------ */

RC_INLINE uint32_t rc_vu_lane(const rc_u128 *v, unsigned lane)
{
	const uint64_t h = lane < 2u ? v->lo : v->hi;
	return (uint32_t)(h >> (32u * (lane & 1u)));
}

RC_INLINE void rc_vu_set_lane(rc_u128 *v, unsigned lane, uint32_t x)
{
	uint64_t *h = lane < 2u ? &v->lo : &v->hi;
	const unsigned sh = 32u * (lane & 1u);
	*h = (*h & ~((uint64_t)0xFFFFFFFFu << sh)) | ((uint64_t)x << sh);
}

/* Whether dest selects lane 0 (x) to 3 (w). */
RC_INLINE int rc_vu_dest(uint32_t dest, unsigned lane) { return (int)((dest >> (3u - lane)) & 1u); }

RC_INLINE uint32_t rc_vi16(const RcEe *c, unsigned i) { return c->vu0.vi[i] & 0xFFFFu; }

/* A VI1-VI15 write: the low 16 bits, the upper half kept (US[0] or SS[0] in ARMSX2). */
RC_INLINE void rc_vi_set16(RcEe *c, unsigned i, uint32_t v)
{
	c->vu0.vi[i] = (c->vu0.vi[i] & 0xFFFF0000u) | (v & 0xFFFFu);
}

/* ---- moves (VUops.cpp:1155-1198) ------------------------------------------------------------ */

/* VMOVE: lane by lane (:1155-1164). The emitter drops ft = 0. */
RC_INLINE void rc_vmove(RcEe *c, unsigned ft, unsigned fs, uint32_t dest)
{
	for (unsigned l = 0; l < 4u; ++l)
		if (rc_vu_dest(dest, l))
			rc_vu_set_lane(&c->vu0.vf[ft], l, rc_vu_lane(&c->vu0.vf[fs], l));
}

/* VMR32: x <- y, y <- z, z <- w, w <- the old x, in that order, so ft may be fs (:1187-1198). */
RC_INLINE void rc_vmr32(RcEe *c, unsigned ft, unsigned fs, uint32_t dest)
{
	const uint32_t tx = rc_vu_lane(&c->vu0.vf[fs], 0);
	if (rc_vu_dest(dest, 0))
		rc_vu_set_lane(&c->vu0.vf[ft], 0, rc_vu_lane(&c->vu0.vf[fs], 1));
	if (rc_vu_dest(dest, 1))
		rc_vu_set_lane(&c->vu0.vf[ft], 1, rc_vu_lane(&c->vu0.vf[fs], 2));
	if (rc_vu_dest(dest, 2))
		rc_vu_set_lane(&c->vu0.vf[ft], 2, rc_vu_lane(&c->vu0.vf[fs], 3));
	if (rc_vu_dest(dest, 3))
		rc_vu_set_lane(&c->vu0.vf[ft], 3, tx);
}

/* VMFIR: VI[is] sign-extended from 16 bits into each selected lane (:1166-1175). */
RC_INLINE void rc_vmfir(RcEe *c, unsigned ft, unsigned is, uint32_t dest)
{
	const uint32_t v = (uint32_t)(int32_t)(int16_t)(uint16_t)rc_vi16(c, is);
	for (unsigned l = 0; l < 4u; ++l)
		if (rc_vu_dest(dest, l))
			rc_vu_set_lane(&c->vu0.vf[ft], l, v);
}

/* VMTIR: the low 16 bits of lane fsf of VF[fs] into VI[it] (:1177-1185). */
RC_INLINE void rc_vmtir(RcEe *c, unsigned it, unsigned fs, unsigned fsf)
{
	rc_vi_set16(c, it, rc_vu_lane(&c->vu0.vf[fs], fsf));
}

/* ---- FMAC: ADD, SUB, MUL, MADD, MSUB, their bc/i/q/A forms, OPMULA, OPMSUB (translator 0.4.1) */

/* What an FMAC computes per lane, its target and its second operand. rc_vu0_fmac() takes them
 * as constants from the emitter (src/codegen/emit_vu0.h vu0_fmac_form), one call per
 * instruction. */
#define RC_VU_ADD 0u       /* EeFpuModel::AddSub(fs, ft, false)       VUops.cpp:600-603 */
#define RC_VU_SUB 1u       /* EeFpuModel::AddSub(fs, ft, true)        :647-650 */
#define RC_VU_MUL 2u       /* EeFpuModel::Mul(fs, ft)                 :686-689 */
#define RC_VU_MADD 3u      /* EeFpuModel::MulAccumulate(acc, fs, ft, false)  :750-754 */
#define RC_VU_MSUB 4u      /* EeFpuModel::MulAccumulate(acc, fs, ft, true)   :790-794 */
#define RC_VU_TO_ACC 32u   /* the target ACC (the A forms, OPMULA); 0-31 a VF, 0 the flags only */
#define RC_VU_BC_X 0u      /* the second operand: lane x of VF[ft] in every lane (bc forms) */
#define RC_VU_BC_Y 1u
#define RC_VU_BC_Z 2u
#define RC_VU_BC_W 3u
#define RC_VU_BC_I 4u      /* VI21, I */
#define RC_VU_BC_Q 5u      /* VI22, Q */
#define RC_VU_BC_NONE 6u   /* VF[ft] lane by lane */
#define RC_VU_BC_OP 7u     /* OPMULA, OPMSUB: (fs.y, fs.z, fs.x, fs.w) by (ft.z, ft.x, ft.y, +0) */

/* One lane: the word, O and U (which the word cannot show: exponent 255 is an ordinary binade
 * and a flushed result is the same signed zero as an exact one, VUflags.h:6-8) and, for a
 * multiply-accumulate, the product's own flags, which reach STATUS's sticky field: the four
 * flags of the VU User's Manual's STATUS description in its ZSUO order (Z 1, S 2, U 4, O 8),
 * judged on the rounded product: Z for a zero product (an underflow flushes to zero, so U always
 * comes with Z), S from its sign bit, U and O from the multiplier. */
typedef struct RcVuLane {
	uint32_t bits, o, u, extra;
} RcVuLane;

RC_INLINE RcVuLane rc_vu_fmac_lane(uint32_t kind, uint32_t acc, uint32_t fs, uint32_t ft)
{
	RcVuLane r;
	RcFpuRes x;
	r.extra = 0u;
	if (kind == RC_VU_ADD || kind == RC_VU_SUB) {
		x = rc_fpu_addsub(fs, ft, kind == RC_VU_SUB);
	} else if (kind == RC_VU_MUL) {
		x = rc_fpu_mul(fs, ft);
	} else {
		/* EeFpuModel::MulAccumulate (FPU.cpp:1318-1328): the product rounded to an EE single
		 * (multiplier deficit included), then ACC +/- product by the adder. A product past
		 * 0x7FFFFFFF once rounded, that is at or above 2^129 under the chop, ends the operation:
		 * the result is the saturated product, negated for MSUB. Unlike COP1's MADD.S
		 * (rc_madd_s, fpu_cop1.h), a product between 0x7FFFFFFF and 2^129 chops back onto
		 * 0x7FFFFFFF without O and is accumulated. */
		const RcFpuRes p = rc_fpu_mul(fs, ft);
		const uint32_t issub = kind == RC_VU_MSUB ? 1u : 0u;
		const uint32_t pu = (p.flags & RC_FCR31_U) ? 1u : 0u, po = (p.flags & RC_FCR31_O) ? 1u : 0u;
		const uint32_t pz = ((p.bits & 0x7FFFFFFFu) == 0u || pu) ? 1u : 0u, ps = p.bits >> 31;
		r.extra = pz | (ps << 1) | (pu << 2) | (po << 3);
		if (p.flags & RC_FCR31_O) {
			x.bits = p.bits ^ (issub ? RC_FPU_SIGN : 0u);
			x.flags = p.flags;
		} else {
			x = rc_fpu_addsub(acc, p.bits, (int)issub);
		}
	}
	r.bits = x.bits;
	r.o = (x.flags & RC_FCR31_O) ? 1u : 0u;
	r.u = (x.flags & RC_FCR31_U) ? 1u : 0u;
	return r;
}

/* ---- the FMAC fast path: four lanes at once, bit-identical to rc_vu_fmac_lane ----------------
 *
 * The common case of an FMAC lane needs none of the model's corners: no operand with exponent
 * field 255, no product the multiplier array decrements, no result that overflows or
 * underflows. There the model's word is the plain truncation of an exact value, which four
 * lanes compute together in GCC/Clang vector types (NEON on arm64, SSE4.1 on x86-64, scalar
 * elsewhere), and a lane outside the case sends the whole instruction to rc_vu_fmac_lane.
 *
 * Multiply (rc_fpu_mul_x): the 48-bit integer product of the significands, chopped; exact. A
 * lane is in the case when an operand has exponent field 0 (the result is the signed zero, no
 * flags) or the result's exponent field is 2..254 (no O, no U, not the 0x00800000 corner and
 * not above_max) and the array cannot take one ULP off (the dropped tail is at least 2^15, or
 * ft's significand has its low 16 bits zero: rc_fpu_mul_one_ulp_low).
 *
 * Add (rc_fpu_sum_exact, then rc_fpu_round): the guard mask as rc_fpu_guard_mask, operands of
 * exponent field 0 flushed to their sign, then one host double addition. After the mask the
 * smaller operand has no bit below half the larger one's ULP, so the sum has at most 26
 * significant bits and the double holds it exactly: the host rounding mode, FTZ and DAZ never
 * matter (every double here is a normal number or zero) and nothing can be fused (the
 * operands come from integer words). IEEE gives the model's zero signs: +0 for an exact
 * cancellation, -0 only for (-0) + (-0). Truncating the double's significand to 23 bits is the
 * EE's chop. A lane is in the case when no operand has exponent field 255 and the result is
 * zero or of exponent field 1..255. */
typedef uint32_t rc_vu_u32x4 __attribute__((vector_size(16)));
typedef int32_t rc_vu_s32x4 __attribute__((vector_size(16)));
typedef float rc_vu_f32x4 __attribute__((vector_size(16)));
typedef uint64_t rc_vu_u64x4 __attribute__((vector_size(32)));
typedef int64_t rc_vu_s64x4 __attribute__((vector_size(32)));
typedef double rc_vu_f64x4 __attribute__((vector_size(32)));

/* (m & x) | (~m & y), m all-ones or zero per lane */
RC_INLINE rc_vu_u32x4 rc_vu_sel4(rc_vu_u32x4 m, rc_vu_u32x4 x, rc_vu_u32x4 y) { return (m & x) | (~m & y); }

/* The product words of four lanes; *ok gets all-ones where the lane is in the fast case. */
RC_INLINE rc_vu_u32x4 rc_vu_fast_mul4(rc_vu_u32x4 a, rc_vu_u32x4 b, rc_vu_u32x4 *ok)
{
	const rc_vu_u32x4 sign = (a ^ b) & 0x80000000u;
	const rc_vu_s32x4 ea = (rc_vu_s32x4)((a >> 23) & 0xFFu), eb = (rc_vu_s32x4)((b >> 23) & 0xFFu);
	const rc_vu_u32x4 zero = (rc_vu_u32x4)((ea == 0) | (eb == 0));
	const rc_vu_u32x4 ma = (a & 0x007FFFFFu) | 0x00800000u, mb = (b & 0x007FFFFFu) | 0x00800000u;
	const rc_vu_u64x4 p = __builtin_convertvector(ma, rc_vu_u64x4) * __builtin_convertvector(mb, rc_vu_u64x4);
	const rc_vu_u64x4 hi = p >> 47;
	const rc_vu_u64x4 k = hi + 23u;
	const rc_vu_u64x4 sig = p >> k;
	const rc_vu_u64x4 tail = p - (sig << k);
	const rc_vu_u32x4 short_tail = __builtin_convertvector((rc_vu_u64x4)(tail < 0x8000u), rc_vu_u32x4);
	const rc_vu_u32x4 array = short_tail & (rc_vu_u32x4)((mb & 0xFFFFu) != 0u);
	const rc_vu_s32x4 e = ea + eb - 127 + (rc_vu_s32x4)__builtin_convertvector(hi, rc_vu_u32x4);
	const rc_vu_u32x4 inrange = (rc_vu_u32x4)((e >= 2) & (e <= 254));
	const rc_vu_u32x4 r = sign | ((rc_vu_u32x4)e << 23) | (__builtin_convertvector(sig, rc_vu_u32x4) & 0x007FFFFFu);
	*ok = zero | (inrange & ~array);
	return rc_vu_sel4(zero, sign, r);
}

/* The words of a + b (b's sign flipped first when issub) in four lanes; *ok as above. */
RC_INLINE rc_vu_u32x4 rc_vu_fast_add4(rc_vu_u32x4 a, rc_vu_u32x4 b, uint32_t issub, rc_vu_u32x4 *ok)
{
	const rc_vu_s32x4 ea = (rc_vu_s32x4)((a >> 23) & 0xFFu), eb = (rc_vu_s32x4)((b >> 23) & 0xFFu);
	const rc_vu_s32x4 diff = ea - eb;
	const rc_vu_u32x4 far_b = (rc_vu_u32x4)(diff >= 25), far_a = (rc_vu_u32x4)(diff <= -25);
	const rc_vu_s32x4 sb = (diff - 1) & ~((diff - 1) >> 31), sa = (-diff - 1) & ~((-diff - 1) >> 31);
	const rc_vu_u32x4 ones = {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
	/* rc_fpu_guard_mask: all-ones << (|diff| - 1), the sign alone from 25 on */
	const rc_vu_u32x4 mb = rc_vu_sel4(far_b, (rc_vu_u32x4)(ones << 31), ones << ((rc_vu_u32x4)sb & 31u));
	const rc_vu_u32x4 ma = rc_vu_sel4(far_a, (rc_vu_u32x4)(ones << 31), ones << ((rc_vu_u32x4)sa & 31u));
	const rc_vu_u32x4 za = (rc_vu_u32x4)(ea == 0), zb = (rc_vu_u32x4)(eb == 0);
	const rc_vu_u32x4 x = (a & ma) & (~za | 0x80000000u);
	const rc_vu_u32x4 y = ((b & mb) & (~zb | 0x80000000u)) ^ (issub ? 0x80000000u : 0u);
	rc_vu_f32x4 fx, fy;
	rc_vu_f64x4 s;
	rc_vu_u64x4 bits, E;
	rc_vu_s64x4 e;
	rc_vu_u32x4 r, zero, inrange;
	__builtin_memcpy(&fx, &x, sizeof fx);
	__builtin_memcpy(&fy, &y, sizeof fy);
	s = __builtin_convertvector(fx, rc_vu_f64x4) + __builtin_convertvector(fy, rc_vu_f64x4);
	__builtin_memcpy(&bits, &s, sizeof bits);
	E = (bits >> 52) & 0x7FFu;
	e = (rc_vu_s64x4)E - 896;
	zero = __builtin_convertvector((rc_vu_u64x4)(E == 0u), rc_vu_u32x4);
	inrange = __builtin_convertvector((rc_vu_u64x4)((e >= 1) & (e <= 255)), rc_vu_u32x4);
	r = __builtin_convertvector(((bits >> 32) & 0x80000000u) | ((rc_vu_u64x4)e << 23) | ((bits >> 29) & 0x007FFFFFu), rc_vu_u32x4);
	*ok = (rc_vu_u32x4)((ea != 255) & (eb != 255)) & (zero | inrange);
	return rc_vu_sel4(zero, __builtin_convertvector((bits >> 32) & 0x80000000u, rc_vu_u32x4), r);
}

/* Lanes as a vector, x first (rc_vu_lane order). */
RC_INLINE rc_vu_u32x4 rc_vu_vec4(const uint32_t v[4])
{
	rc_vu_u32x4 r;
	__builtin_memcpy(&r, v, sizeof r);
	return r;
}

/* The fast path of rc_vu0_fmac for ADD, SUB, MUL, MADD and MSUB: returns 0 (nothing written)
 * when a selected lane is outside the fast case. In the case no lane has O or U, so a lane's
 * MAC nibble is Z for a zero word and S for its sign, and a multiply-accumulate's product
 * nibble is S from the product's sign and Z for a zero product (rc_vu_fmac_lane's extra). */
RC_INLINE int rc_vu0_fmac_fast(RcEe *c, uint32_t kind, uint32_t dest, uint32_t to, const uint32_t a[4],
                               const uint32_t b[4], const uint32_t acc[4])
{
	const rc_vu_u32x4 va = rc_vu_vec4(a), vb = rc_vu_vec4(b);
	const rc_vu_u32x4 dbits = {dest >> 3, dest >> 2, dest >> 1, dest};
	const rc_vu_u32x4 sel = (rc_vu_u32x4)((dbits & 1u) != 0u);
	rc_vu_u32x4 r, ok, ok2, p = {0u, 0u, 0u, 0u};
	uint32_t out[4], mac = 0u, extra = 0u, cause;
	unsigned l;
	if (kind == RC_VU_ADD || kind == RC_VU_SUB) {
		r = rc_vu_fast_add4(va, vb, kind == RC_VU_SUB, &ok);
	} else if (kind == RC_VU_MUL) {
		r = rc_vu_fast_mul4(va, vb, &ok);
	} else {
		p = rc_vu_fast_mul4(va, vb, &ok);
		r = rc_vu_fast_add4(rc_vu_vec4(acc), p, kind == RC_VU_MSUB, &ok2);
		ok &= ok2;
	}
	ok |= ~sel;
	if ((ok[0] & ok[1] & ok[2] & ok[3]) == 0u)
		return 0;
	__builtin_memcpy(out, &r, sizeof out);
	for (l = 0; l < 4u; ++l) {
		if (!sel[l])
			continue;
		mac |= ((((r[l] & 0x7FFFFFFFu) == 0u) ? 0x0001u : 0u) | ((r[l] >> 27) & 0x0010u)) << (3u - l);
		extra |= ((p[l] >> 30) & 2u) | ((p[l] & 0x7FFFFFFFu) == 0u ? 1u : 0u);
	}
	if (kind != RC_VU_MADD && kind != RC_VU_MSUB)
		extra = 0u;
	if (to != 0u) {
		rc_u128 *t = to == RC_VU_TO_ACC ? &c->vu0.acc : &c->vu0.vf[to & 31u];
		for (l = 0; l < 4u; ++l)
			if (sel[l])
				rc_vu_set_lane(t, l, out[l]);
	}
	cause = ((mac & 0x000Fu) ? 1u : 0u) | ((mac & 0x00F0u) ? 2u : 0u);
	c->vu0.vi[RC_VU0_VI_MAC] = mac;
	c->vu0.vi[RC_VU0_VI_STATUS] = (c->vu0.vi[RC_VU0_VI_STATUS] & 0xFF0u) | cause | ((cause | extra) << 6);
	return 1;
}

/* rc_vu0_fmac_fast on the register file directly (translator 0.4.3): the operands are loaded as
 * vectors (rc_u128's lanes are x, y, z, w in memory order), the broadcast and OP forms are
 * shuffles, and MAC, the product stickies and the masked write are vector operations, so the
 * common case has no per-lane loop. The same case test and the same words as rc_vu0_fmac_fast
 * (rc_vu_fast_mul4, rc_vu_fast_add4); 0 when a selected lane is outside the case, and then
 * nothing has been written. */
RC_INLINE rc_vu_u32x4 rc_vu_ld4(const rc_u128 *v)
{
	rc_vu_u32x4 r;
	__builtin_memcpy(&r, v, sizeof r);
	return r;
}

RC_INLINE int rc_vu0_fmac_vec(RcEe *c, uint32_t kind, uint32_t dest, uint32_t to, uint32_t fs, uint32_t ft, uint32_t bc)
{
	rc_vu_u32x4 va = rc_vu_ld4(&c->vu0.vf[fs]), vb = rc_vu_ld4(&c->vu0.vf[ft]);
	const rc_vu_u32x4 dbits = {dest >> 3, dest >> 2, dest >> 1, dest};
	const rc_vu_u32x4 sel = (rc_vu_u32x4)((dbits & 1u) != 0u);
	const rc_vu_u32x4 lane_shift = {3u, 2u, 1u, 0u};
	rc_vu_u32x4 r, ok, ok2, p = {0u, 0u, 0u, 0u}, nib;
	uint32_t mac, extra = 0u, cause;
	if (bc == RC_VU_BC_OP) {
		va = __builtin_shufflevector(va, va, 1, 2, 0, 3);
		vb = __builtin_shufflevector(vb, vb, 2, 0, 1, 3);
		vb[3] = 0u;
	} else if (bc != RC_VU_BC_NONE) {
		const uint32_t v = bc == RC_VU_BC_I ? c->vu0.vi[RC_VU0_VI_I] : bc == RC_VU_BC_Q ? c->vu0.vi[RC_VU0_VI_Q] : vb[bc & 3u];
		const rc_vu_u32x4 vv = {v, v, v, v};
		vb = vv;
	}
	if (kind == RC_VU_ADD || kind == RC_VU_SUB) {
		r = rc_vu_fast_add4(va, vb, kind == RC_VU_SUB, &ok);
	} else if (kind == RC_VU_MUL) {
		r = rc_vu_fast_mul4(va, vb, &ok);
	} else {
		p = rc_vu_fast_mul4(va, vb, &ok);
		r = rc_vu_fast_add4(rc_vu_ld4(&c->vu0.acc), p, kind == RC_VU_MSUB, &ok2);
		ok &= ok2;
	}
	ok |= ~sel;
	if ((ok[0] & ok[1] & ok[2] & ok[3]) == 0u)
		return 0;
	nib = (((rc_vu_u32x4)((r & 0x7FFFFFFFu) == 0u) & 0x0001u) | ((r >> 27) & 0x0010u)) & sel;
	nib <<= lane_shift;
	mac = nib[0] | nib[1] | nib[2] | nib[3];
	if (kind == RC_VU_MADD || kind == RC_VU_MSUB) {
		const rc_vu_u32x4 e = (((p >> 30) & 2u) | ((rc_vu_u32x4)((p & 0x7FFFFFFFu) == 0u) & 1u)) & sel;
		extra = e[0] | e[1] | e[2] | e[3];
	}
	if (to != 0u) {
		rc_u128 *t = to == RC_VU_TO_ACC ? &c->vu0.acc : &c->vu0.vf[to & 31u];
		const rc_vu_u32x4 w = rc_vu_sel4(sel, r, rc_vu_ld4(t));
		__builtin_memcpy(t, &w, sizeof w);
	}
	cause = ((mac & 0x000Fu) ? 1u : 0u) | ((mac & 0x00F0u) ? 2u : 0u);
	c->vu0.vi[RC_VU0_VI_MAC] = mac;
	c->vu0.vi[RC_VU0_VI_STATUS] = (c->vu0.vi[RC_VU0_VI_STATUS] & 0xFF0u) | cause | ((cause | extra) << 6);
	return 1;
}

/* One FMAC instruction (applyBinaryMACOp, applyBinaryMACOpBroadcast, applyTernaryMACOp and
 * applyTernaryMACOpBroadcast, VUops.cpp:576-598, 726-748; _vuOpRotate, _vuOPMULA, _vuOPMSUB
 * :893-929), then
 * SYNCMSFLAGS (:4059-4063). Every operand is read before any lane is written, so the target may
 * be fs or ft, and a broadcast lane, I and Q are read once (ARMSX2 passes bc by value). Per
 * selected lane (VU_MAC_UPDATE, VUflags.cpp:27-56): S from the word's sign; O replaces the word
 * by sign | 0x7FFFFFFF; U sets U and Z and keeps the word (add/sub keeps the mantissa bits
 * below 2^-126); a zero word sets Z. An unselected lane clears its four MAC bits and keeps its
 * word (VU_MACx_CLEAR, :78-96). A target of 0 (fd = VF0) still sets the flags (ARMSX2 writes
 * a dummy, _getDst VUops.cpp:565-574). STATUS (VU_STAT_UPDATE :98-121, then SYNCMSFLAGS): the ZSUO
 * cause nibble from MAC replaces bits 0-3, the sticky field 6-9 gains it and the product
 * stage's nibbles, D/I (4-5, 10-11) are kept. rc_vu0_fmac tries rc_vu0_fmac_fast first;
 * rc_vu0_fmac_model (fast = 0) is the lane-by-lane model alone, which the tests hold it to. */
RC_INLINE void rc_vu0_fmac_impl(RcEe *c, uint32_t kind, uint32_t dest, uint32_t to, uint32_t fs, uint32_t ft, uint32_t bc,
                                int fast)
{
	uint32_t a[4], b[4], acc[4], out[4];
	uint32_t mac = 0u, extra = 0u, cause = 0u;
	unsigned l;
	for (l = 0; l < 4u; ++l) {
		a[l] = rc_vu_lane(&c->vu0.vf[fs], l);
		b[l] = rc_vu_lane(&c->vu0.vf[ft], l);
		acc[l] = rc_vu_lane(&c->vu0.acc, l);
		out[l] = 0u;
	}
	if (bc == RC_VU_BC_OP) {
		const uint32_t ax = a[0], bx = b[0], by = b[1];
		a[0] = a[1];
		a[1] = a[2];
		a[2] = ax;
		b[0] = b[2];
		b[1] = bx;
		b[2] = by;
		b[3] = 0u;
	} else if (bc != RC_VU_BC_NONE) {
		const uint32_t v = bc == RC_VU_BC_I ? c->vu0.vi[RC_VU0_VI_I] : bc == RC_VU_BC_Q ? c->vu0.vi[RC_VU0_VI_Q] : b[bc & 3u];
		b[0] = b[1] = b[2] = b[3] = v;
	}
	if (fast && rc_vu0_fmac_fast(c, kind, dest, to, a, b, acc))
		return;
	for (l = 0; l < 4u; ++l) {
		const uint32_t shift = 3u - l;
		RcVuLane r;
		uint32_t nib;
		if (!rc_vu_dest(dest, l))
			continue;
		r = rc_vu_fmac_lane(kind, acc[l], a[l], b[l]);
		if (r.o) {
			r.bits = (r.bits & RC_FPU_SIGN) | RC_FPU_EEMAX;
			nib = 0x1000u;
		} else if (r.u) {
			nib = 0x0101u;
		} else {
			nib = (r.bits & 0x7FFFFFFFu) == 0u ? 0x0001u : 0u;
		}
		if (r.bits & RC_FPU_SIGN)
			nib |= 0x0010u;
		mac |= nib << shift;
		extra |= r.extra;
		out[l] = r.bits;
	}
	if (to != 0u) {
		rc_u128 *t = to == RC_VU_TO_ACC ? &c->vu0.acc : &c->vu0.vf[to & 31u];
		for (l = 0; l < 4u; ++l)
			if (rc_vu_dest(dest, l))
				rc_vu_set_lane(t, l, out[l]);
	}
	cause = ((mac & 0x000Fu) ? 1u : 0u) | ((mac & 0x00F0u) ? 2u : 0u) | ((mac & 0x0F00u) ? 4u : 0u) | ((mac & 0xF000u) ? 8u : 0u);
	c->vu0.vi[RC_VU0_VI_MAC] = mac;
	c->vu0.vi[RC_VU0_VI_STATUS] = (c->vu0.vi[RC_VU0_VI_STATUS] & 0xFF0u) | cause | ((cause | extra) << 6);
}

RC_FPU_OUTLINE void rc_vu0_fmac(RcEe *c, uint32_t kind, uint32_t dest, uint32_t to, uint32_t fs, uint32_t ft, uint32_t bc)
{
	if (rc_vu0_fmac_vec(c, kind, dest, to, fs, ft, bc))
		return;
	rc_vu0_fmac_impl(c, kind, dest, to, fs, ft, bc, 0);
}

RC_FPU_OUTLINE void rc_vu0_fmac_model(RcEe *c, uint32_t kind, uint32_t dest, uint32_t to, uint32_t fs, uint32_t ft, uint32_t bc)
{
	rc_vu0_fmac_impl(c, kind, dest, to, fs, ft, bc, 0);
}

/* MAX, MINI and their bc and i forms (fp_max, fp_min, applyMinMax, applyMinMaxBroadcast, VUops.cpp:833-887):
 * fp_max/fp_min (rc_fpu_max, rc_fpu_min) on the raw words, lane by lane; no flag changes (the
 * macro wrappers do not sync, :4157-4168). fd = 0 does nothing (the emitter drops it). bc is
 * RC_VU_BC_X-W, RC_VU_BC_I or RC_VU_BC_NONE. */
RC_FPU_OUTLINE void rc_vu0_minmax(RcEe *c, uint32_t ismax, uint32_t dest, uint32_t fd, uint32_t fs, uint32_t ft, uint32_t bc)
{
	uint32_t a[4], b[4];
	unsigned l;
	for (l = 0; l < 4u; ++l) {
		a[l] = rc_vu_lane(&c->vu0.vf[fs], l);
		b[l] = rc_vu_lane(&c->vu0.vf[ft], l);
	}
	if (bc != RC_VU_BC_NONE) {
		const uint32_t v = bc == RC_VU_BC_I ? c->vu0.vi[RC_VU0_VI_I] : b[bc & 3u];
		b[0] = b[1] = b[2] = b[3] = v;
	}
	for (l = 0; l < 4u; ++l)
		if (rc_vu_dest(dest, l))
			rc_vu_set_lane(&c->vu0.vf[fd], l, ismax ? rc_fpu_max(a[l], b[l]) : rc_fpu_min(a[l], b[l]));
}

/* ABS: VF[ft] = |VF[fs]| lane by lane, no flag change (applyUnaryFunction, vuOpABS,
 * VUops.cpp:542-563; the emitter drops ft = 0). */
RC_INLINE void rc_vabs(RcEe *c, unsigned ft, unsigned fs, uint32_t dest)
{
	for (unsigned l = 0; l < 4u; ++l)
		if (rc_vu_dest(dest, l))
			rc_vu_set_lane(&c->vu0.vf[ft], l, rc_vu_lane(&c->vu0.vf[fs], l) & 0x7FFFFFFFu);
}

/* ---- the divide unit: DIV, SQRT, RSQRT (translator 0.4.2) --------------------------------- */

/* The divide unit is the EE FPU's (EeFpuModel::Divide, SqrtBits and RecipSqrt, FPU.cpp:1330-1343):
 * rc_fpu_divide and rc_fpu_sqrt_bits, digit recurrences with no rounding step, as COP1's DIV.S,
 * SQRT.S and RSQRT.S (fpu_cop1.h). Only the zero divisor and the flags differ from COP1. */
#define RC_VU_DIV 0u    /* _vuDIV    VUops.cpp:1015-1034 */
#define RC_VU_SQRT 1u   /* _vuSQRT   :1036-1050 */
#define RC_VU_RSQRT 2u  /* _vuRSQRT  :1052-1081 */

/* VDIV, VSQRT, VRSQRT (the macro wrappers, VUops.cpp:4182-4184), then SYNCFDIV (:4080-4084): Q
 * (VI22) is the result at once (macro mode has no divide latency, so VWAITQ is a no-op), and
 * STATUS's D/I cause pair (bits 4-5) is replaced by this op's while the sticky pair (10-11) only
 * grows (VU_STICKY_DI, :1002-1005): VI16 = (VI16 & 0xFCF) | DI | DI << 6. The operands are lane fsf
 * of VF[fs] and lane ftf of VF[ft] (_Fsf_, _Ftf_: bits 21-22 and 23-24). A divisor with exponent
 * field 0 raises I when the dividend's is 0 too, else D, never both, and gives 0x7FFFFFFF with
 * the sign of fs ^ ft (DIV) or of fs alone (RSQRT: the divisor is a root). SQRT raises I on ft's
 * sign bit alone (-0 and negative denormals too) and roots |ft|; RSQRT raises I on ft's sign bit
 * first and independently, so -0 / x raises I from the root and D or I from the zero test. */
RC_FPU_OUTLINE void rc_vu0_fdiv(RcEe *c, uint32_t kind, uint32_t fs, uint32_t fsf, uint32_t ft, uint32_t ftf)
{
	const uint32_t a = rc_vu_lane(&c->vu0.vf[fs], fsf), b = rc_vu_lane(&c->vu0.vf[ft], ftf);
	uint32_t di = 0u, q;
	if (kind != RC_VU_DIV && (b & RC_FPU_SIGN))
		di = 0x10u;
	if (kind == RC_VU_SQRT) {
		q = rc_fpu_sqrt_bits(b);
	} else if ((b & 0x7F800000u) == 0u) {
		di |= (a & 0x7F800000u) == 0u ? 0x10u : 0x20u;
		q = ((kind == RC_VU_DIV ? a ^ b : a) & RC_FPU_SIGN) | RC_FPU_EEMAX;
	} else {
		q = rc_fpu_divide(a, kind == RC_VU_DIV ? b : rc_fpu_sqrt_bits(b));
	}
	c->vu0.vi[RC_VU0_VI_Q] = q;
	c->vu0.vi[RC_VU0_VI_STATUS] = (c->vu0.vi[RC_VU0_VI_STATUS] & 0xFCFu) | di | (di << 6);
}

/* ---- the conversions: ITOF0/4/12/15, FTOI0/4/12/15 (translator 0.4.2) --------------------- */

/* intToFloat<k> (VUops.cpp:954-961): (float)(s32) w, then times 2^-k, in host floating point under
 * the EE thread's FPCR (chop, DAZ, FTZ: Pcsx2Config.cpp:34-44), which O1 and rc-vu0-diff set as
 * ARMSX2 does. The conversion is the chop rc_fpu_cvt_s computes (a magnitude of 2^24 or more
 * truncated to 24 significant bits: 2^24 + 3 gives 2^24 + 2, where round-to-nearest would give
 * 2^24 + 4); the scaling is exact, as a nonzero result is at least 2^-15, so it only lowers the
 * exponent field by k. The console's rounding for |w| >= 2^24 is not captured (TRANSLATOR.md
 * 9). */
RC_INLINE uint32_t rc_vu_itof(uint32_t w, uint32_t k)
{
	const uint32_t f = rc_fpu_cvt_s(w);
	return f ? f - (k << 23) : 0u;
}

/* floatToInt<k> (VUops.cpp:935-947): the word times 2^k under the same FPCR, then saturation by
 * the sign alone at an exponent field of 158 (2^31) or more, otherwise truncation toward zero.
 * Independent of the FPCR: a denormal (DAZ) and anything below 1.0 give 0, the scaling is exact
 * below exponent field 255 and saturates at or above it (round toward zero overflows to FLT_MAX,
 * still of exponent field 254 >= 158), and exponent field 255 (an infinity or NaN to the host,
 * whose sign the multiply keeps; the EE FPCR leaves the default-NaN mode off) saturates by its
 * sign. So: an exponent field e with e + k >= 158 saturates, the rest is rc_fpu_cvt_w (CVT.W.S)
 * of the word with its exponent raised by k. */
RC_INLINE uint32_t rc_vu_ftoi(uint32_t f, uint32_t k)
{
	if (((f >> 23) & 0xFFu) + k >= 158u)
		return (f & RC_FPU_SIGN) ? 0x80000000u : 0x7FFFFFFFu;
	return rc_fpu_cvt_w(f + (k << 23));
}

/* VITOFk, VFTOIk (applyUnaryFunction, VUops.cpp:542-552): each selected lane of VF[ft] from the
 * same lane of VF[fs], so ft may be fs; no flag changes (the wrappers do not sync, :4172-4179).
 * The emitter drops ft = 0 and an empty dest, as ARMSX2 returns at once. k is 0, 4, 12 or 15. */
RC_FPU_OUTLINE void rc_vu0_cvt(RcEe *c, uint32_t toint, uint32_t k, uint32_t dest, uint32_t ft, uint32_t fs)
{
	for (unsigned l = 0; l < 4u; ++l) {
		uint32_t v;
		if (!rc_vu_dest(dest, l))
			continue;
		v = rc_vu_lane(&c->vu0.vf[fs], l);
		rc_vu_set_lane(&c->vu0.vf[ft], l, toint ? rc_vu_ftoi(v, k) : rc_vu_itof(v, k));
	}
}

/* ---- CLIP (translator 0.4.2) --------------------------------------------------------------- */

/* VCLIPw (_vuCLIP, VUops.cpp:968-984, then SYNCCLIPFLAG, :4180): the judgement of x, y, z of VF[fs]
 * against |VF[ft].w| shifted into the 24-bit history in VI18 (six bits per instruction: +x 1,
 * -x 2, +y 4, -y 8, +z 16, -z 32). The comparison is on raw words as signed integers (a word
 * with its sign flipped for the minus side), the bound |w| or, for a w with exponent field 0,
 * 0x007FFFFF, so that no denormal compares higher. The dest field (.xyz) is not read. */
RC_FPU_OUTLINE void rc_vclip(RcEe *c, uint32_t fs, uint32_t ft)
{
	const uint32_t w = rc_vu_lane(&c->vu0.vf[ft], 3);
	const int32_t bound = (int32_t)((w & 0x7F800000u) ? (w & 0x7FFFFFFFu) : 0x007FFFFFu);
	uint32_t flag = c->vu0.vi[18] << 6;
	for (unsigned l = 0; l < 3u; ++l) {
		const uint32_t v = rc_vu_lane(&c->vu0.vf[fs], l);
		if ((int32_t)v > bound)
			flag |= 1u << (2u * l);
		if ((int32_t)(v ^ RC_FPU_SIGN) > bound)
			flag |= 2u << (2u * l);
	}
	c->vu0.vi[18] = flag & 0xFFFFFFu;
}

/* ---- the random-number register R, VI20 (VUops.cpp:1369-1410) ---------------------------- */

/* The R register's M-sequence step (VU User's Manual, RNEXT): the 23-bit
 * mantissa shifts left by one and its new bit 0 is old bit 4 XOR old bit 22; the exponent stays
 * that of 1.0. */
RC_INLINE void rc_vu0_r_advance(RcEe *c)
{
	const uint32_t r = c->vu0.vi[RC_VU0_VI_R];
	const uint32_t feedback = ((r >> 4) ^ (r >> 22)) & 1u;
	c->vu0.vi[RC_VU0_VI_R] = 0x3F800000u | (((r << 1) | feedback) & 0x007FFFFFu);
}

/* VRINIT (:1379-1382) and VRXOR (:1407-1410): R from lane fsf of VF[fs]. */
RC_INLINE void rc_vrinit(RcEe *c, unsigned fs, unsigned fsf)
{
	c->vu0.vi[RC_VU0_VI_R] = 0x3F800000u | (rc_vu_lane(&c->vu0.vf[fs], fsf) & 0x007FFFFFu);
}

RC_INLINE void rc_vrxor(RcEe *c, unsigned fs, unsigned fsf)
{
	c->vu0.vi[RC_VU0_VI_R] =
		0x3F800000u | ((c->vu0.vi[RC_VU0_VI_R] ^ rc_vu_lane(&c->vu0.vf[fs], fsf)) & 0x007FFFFFu);
}

/* VRGET (:1384-1393) and VRNEXT (:1395-1405): R into each selected lane; VRNEXT advances R
 * first. ARMSX2 returns before either when ft = 0, so VRNEXT with ft = 0 does not advance R:
 * the emitter drops both then. */
RC_INLINE void rc_vrget(RcEe *c, unsigned ft, uint32_t dest)
{
	for (unsigned l = 0; l < 4u; ++l)
		if (rc_vu_dest(dest, l))
			rc_vu_set_lane(&c->vu0.vf[ft], l, c->vu0.vi[RC_VU0_VI_R]);
}

RC_INLINE void rc_vrnext(RcEe *c, unsigned ft, uint32_t dest)
{
	rc_vu0_r_advance(c);
	rc_vrget(c, ft, dest);
}

/* ---- VU0 data memory (VUops.cpp:1204-1345) -------------------------------------------------- */

/* The guest address of VU address va (bit 0x4000 clear, checked by the emitter). */
RC_INLINE uint32_t rc_vu0_mem(uint32_t va) { return RC_VU0_DATA_BASE + (va & 0xFFFu); }

/* VLQI, VLQD: the selected lanes of VF[ft] from the quadword at va (the emitter drops ft = 0,
 * where ARMSX2 skips the access). */
RC_INLINE void rc_vu0_load(RcEe *c, unsigned ft, uint32_t dest, uint32_t va, uint32_t pend)
{
	const uint32_t a = rc_vu0_mem(va);
	for (unsigned l = 0; l < 4u; ++l)
		if (rc_vu_dest(dest, l))
			rc_vu_set_lane(&c->vu0.vf[ft], l, rc_read32(c, a + 4u * l, pend));
}

/* VSQI, VSQD: the selected lanes of VF[fs] to the quadword at va; the others stay. */
RC_INLINE void rc_vu0_store(RcEe *c, unsigned fs, uint32_t dest, uint32_t va, uint32_t pend)
{
	const uint32_t a = rc_vu0_mem(va);
	for (unsigned l = 0; l < 4u; ++l)
		if (rc_vu_dest(dest, l))
			rc_write32(c, a + 4u * l, rc_vu_lane(&c->vu0.vf[fs], l), pend);
}

/* VILWR: one halfword into VI[it], at the lane VuIlwLaneOffset picks (VU.h:200-215): any of x,
 * y, z in dest reads lane (z << 1) | y, while w alone (or nothing) reads lane w (:1325-1334). */
RC_INLINE uint32_t rc_vu_ilw_offset(uint32_t dest)
{
	const uint32_t x = (dest >> 3) & 1u, y = (dest >> 2) & 1u, z = (dest >> 1) & 1u;
	return (x | y | z) ? ((z << 3) | (y << 2)) : 12u;
}

RC_INLINE void rc_vilwr(RcEe *c, unsigned it, uint32_t dest, uint32_t va, uint32_t pend)
{
	rc_vi_set16(c, it, rc_read16(c, rc_vu0_mem(va) + rc_vu_ilw_offset(dest), pend));
}

/* VISWR: VI[it] zero-extended into each selected lane (:1336-1345: the low halfword the value,
 * the high halfword 0). */
RC_INLINE void rc_viswr(RcEe *c, unsigned it, uint32_t dest, uint32_t va, uint32_t pend)
{
	const uint32_t a = rc_vu0_mem(va), v = rc_vi16(c, it);
	for (unsigned l = 0; l < 4u; ++l)
		if (rc_vu_dest(dest, l))
			rc_write32(c, a + 4u * l, v, pend);
}

/* ---- the host's part ---------------------------------------------------------------------- */

/* BC2F/BC2T(L): CPCOND2 (COP2.cpp:11, 29-69) from the host, with c->pc = next (the branch's
 * pc + 4) during the call; the emitter compares c->pc with next after it. */
RC_INLINE int rc_cpcond2(RcEe *c, uint32_t next)
{
	c->pc = next;
	return c->api->cpcond2(c) != 0;
}

/* VCALLMS / VCALLMSR (translator 0.4.3; rc_abi.h RcVu0Direct): with
 * c->pc = the instruction's pc + 4 already set, as for cop2_op. pair is the start address & 0x1FF
 * (VU0's 4 KiB micro memory in pairs). The direct call does what the host's Vu1::run_aot_on does
 * after the call: Tier C's deferred MAC/STATUS are computed (rc_vu1_flush_flags) and VF0/VI0 are
 * put back (the VF0 contract, 4.2). */
RC_FPU_OUTLINE void rc_vu0_direct_flush(RcVu1Aot *s)
{
	uint32_t mac = 0u, cause, sticky;
	RcVu0 *r = &s->ee->vu0;
	for (unsigned l = 0; l < 4u; ++l) {
		uint32_t w, a, nib;
		if (!rc_vu_dest(s->pend.dest, l))
			continue;
		w = s->pend.w[l];
		a = w & 0x7FFFFFFFu;
		nib = a == 0u ? 0x0001u : a == 0x7F7FFFFFu ? 0x1000u : 0u;
		if (w & 0x80000000u)
			nib |= 0x0010u;
		mac |= nib << (3u - l);
	}
	cause = ((mac & 0x000Fu) ? 1u : 0u) | ((mac & 0x00F0u) ? 2u : 0u) | ((mac & 0xF000u) ? 8u : 0u);
	sticky = cause | s->pend.stk[0] | s->pend.stk[1] | s->pend.stk[2] | s->pend.stk[3];
	s->pend.valid = 0u;
	s->pend.stk[0] = s->pend.stk[1] = s->pend.stk[2] = s->pend.stk[3] = 0u;
	r->vi[RC_VU0_VI_MAC] = mac;
	r->vi[RC_VU0_VI_STATUS] = (r->vi[RC_VU0_VI_STATUS] & 0xFF0u) | cause | (sticky << 6);
}

RC_INLINE void rc_vu0_callms(RcEe *c, uint32_t pair, uint32_t insn, uint32_t pc)
{
	RcVu0Direct *d = c->api->vu0_direct;
	RcVu1Fn f;
	if (RC_LIKELY(d != 0 && d->ctx == c && (f = d->fn[pair & 0x1FFu]) != 0)) {
		RcVu1Aot *s = d->state;
		s->budget_end = s->cycles + d->slice;
		if (RC_LIKELY(f(s) == RC_VU1_END)) {
			if (s->pend.valid)
				rc_vu0_direct_flush(s);
			c->vu0.vf[0].lo = 0u;
			c->vu0.vf[0].hi = (uint64_t)0x3F800000u << 32;
			c->vu0.vi[0] = 0u;
			++d->calls;
			return;
		}
		d->resume(c, pc);
		return;
	}
	c->api->cop2_op(c, insn, pc);
}

#endif /* RC_VU0_H */
