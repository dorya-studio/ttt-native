// SPDX-License-Identifier: GPL-3.0-or-later
//
// The COP2 (VU0 macro mode) part of the C emitter: the 33
// non-arithmetic instructions of translator 0.4.0, the 85 FMAC instructions of 0.4.1 and the
// divide unit, the conversions and CLIP of 0.4.2, written against include/rc_helpers/vu0.h.
// vu0_statement() gives one C statement for each instruction that neither calls the host,
// accesses memory, faults nor transfers control: the moves, the VI integer ops, the R ops, VNOP,
// VWAITQ, CFC2/CTC2 of the registers generated code keeps, the FMAC ops (one call of an
// out-of-line helper each, vu0_fmac_form() naming its constant arguments), VDIV, VSQRT, VRSQRT,
// ITOF/FTOI and CLIP (one helper call each). emit_c.cpp emits the rest
// with the other memory accesses, host calls and branches: LQC2/SQC2, CFC2 and CTC2 of the
// host-owned registers (VI26, 28, 29, 31), VCALLMS, VCALLMSR, the VU memory ops (VLQI, VSQI,
// VLQD, VSQD, VILWR, VISWR: the VU1-window stop) and BC2F/BC2T(L).
//
// Fields (VUops.cpp:57-67, VU0.cpp:21-26): ft/it = bits 16-20 (Insn::rt), fs/is = bits 11-15
// (Insn::rd), fd/id = bits 6-10 (Insn::sa); a VI index is the field's low 4 bits; dest =
// bits 21-24; fsf = bits 21-22, ftf = bits 23-24 (VUops.cpp:71-72). For QMFC2/QMTC2/CFC2/CTC2, rt is the GPR and fs = bits 11-15
// the VF or VI register (5 bits).
#pragma once

#include <cstdint>
#include <cstdio>
#include <string>

#include "../analyze/r5900.h"

namespace rc {

// The FMAC instructions (translator 0.4.1) as the arguments of their helper call:
//   kind    RC_VU_ADD, _SUB, _MUL, _MADD, _MSUB (rc_vu0_fmac); for MAX and MINI 1 and 0
//           (rc_vu0_minmax); for ABS unused (rc_vabs)
//   to      fd (0 = the flags only for the FMACs, nothing for MAX/MINI), RC_VU_TO_ACC for the A
//           forms and OPMULA; for ABS ft
//   bc      RC_VU_BC_X..W (bc forms), _I, _Q, _NONE (lane by lane), _OP (OPMULA, OPMSUB)
// fn is the helper's name. The values are vu0.h's macros; a separate differential test (not in the public source) calls
// the helpers with this function's output, so the mapping is tested against ARMSX2 as well.
struct Vu0Fmac {
	const char *fn;
	unsigned kind, to, bc;
};

inline bool vu0_fmac_form(const Insn &i, Vu0Fmac &f)
{
	enum : unsigned { ADD = 0, SUB = 1, MUL = 2, MADD = 3, MSUB = 4, ACC = 32, I = 4, Q = 5, NONE = 6, OP = 7 };
	const unsigned fd = i.sa(), ft = i.rt();
	const char *const fmac = "rc_vu0_fmac", *const mm = "rc_vu0_minmax";
	auto F = [&](unsigned kind, bool acc, unsigned bc) { f = Vu0Fmac{fmac, kind, acc ? unsigned(ACC) : fd, bc}; return true; };
	auto M = [&](unsigned ismax, unsigned bc) { f = Vu0Fmac{mm, ismax, fd, bc}; return true; };
	switch (i.op) {
#define RC_VU0_FAMILY(N, K) \
	case Op::V##N: return F(K, false, NONE); case Op::V##N##i: return F(K, false, I); \
	case Op::V##N##q: return F(K, false, Q); case Op::V##N##x: return F(K, false, 0); \
	case Op::V##N##y: return F(K, false, 1); case Op::V##N##z: return F(K, false, 2); \
	case Op::V##N##w: return F(K, false, 3); case Op::V##N##A: return F(K, true, NONE); \
	case Op::V##N##Ai: return F(K, true, I); case Op::V##N##Aq: return F(K, true, Q); \
	case Op::V##N##Ax: return F(K, true, 0); case Op::V##N##Ay: return F(K, true, 1); \
	case Op::V##N##Az: return F(K, true, 2); case Op::V##N##Aw: return F(K, true, 3);
	RC_VU0_FAMILY(ADD, ADD)
	RC_VU0_FAMILY(SUB, SUB)
	RC_VU0_FAMILY(MUL, MUL)
	RC_VU0_FAMILY(MADD, MADD)
	RC_VU0_FAMILY(MSUB, MSUB)
#undef RC_VU0_FAMILY
#define RC_VU0_MINMAX(N, K) \
	case Op::V##N: return M(K, NONE); case Op::V##N##i: return M(K, I); case Op::V##N##x: return M(K, 0); \
	case Op::V##N##y: return M(K, 1); case Op::V##N##z: return M(K, 2); case Op::V##N##w: return M(K, 3);
	RC_VU0_MINMAX(MAX, 1)
	RC_VU0_MINMAX(MINI, 0)
#undef RC_VU0_MINMAX
	case Op::VOPMULA: f = Vu0Fmac{fmac, MUL, ACC, OP}; return true;
	case Op::VOPMSUB: f = Vu0Fmac{fmac, MSUB, fd, OP}; return true;
	case Op::VABS: f = Vu0Fmac{"rc_vabs", 0, ft, NONE}; return true;
	default:
		return false;
	}
}

// The divide unit, the conversions and CLIP (translator 0.4.2): the helper of each and its
// constant: the RC_VU_DIV/SQRT/RSQRT kind for rc_vu0_fdiv, k (0, 4, 12, 15) for rc_vu0_cvt.
struct Vu0Misc {
	const char *fn;
	unsigned arg;
};

inline bool vu0_misc_form(Op op, Vu0Misc &m)
{
	switch (op) {
	case Op::VDIV: m = Vu0Misc{"rc_vu0_fdiv", 0}; return true;
	case Op::VSQRT: m = Vu0Misc{"rc_vu0_fdiv", 1}; return true;
	case Op::VRSQRT: m = Vu0Misc{"rc_vu0_fdiv", 2}; return true;
	case Op::VITOF0: m = Vu0Misc{"itof", 0}; return true;
	case Op::VITOF4: m = Vu0Misc{"itof", 4}; return true;
	case Op::VITOF12: m = Vu0Misc{"itof", 12}; return true;
	case Op::VITOF15: m = Vu0Misc{"itof", 15}; return true;
	case Op::VFTOI0: m = Vu0Misc{"ftoi", 0}; return true;
	case Op::VFTOI4: m = Vu0Misc{"ftoi", 4}; return true;
	case Op::VFTOI12: m = Vu0Misc{"ftoi", 12}; return true;
	case Op::VFTOI15: m = Vu0Misc{"ftoi", 15}; return true;
	case Op::VCLIPw: m = Vu0Misc{"rc_vclip", 0}; return true;
	default:
		return false;
	}
}

// The COP2 instructions this translator emits natively (translator 0.4.2): all 130
// VU0-unit ops (the 128 COP2-class ops and LQC2/SQC2): the 33 non-arithmetic ones, the 85 FMAC
// ones and the 12 of the divide unit, the conversions and CLIP. Only the reserved COP2 slots
// (COP2_Unknown, another unit) trap.
inline bool vu0_emitted(Op op)
{
	Insn probe;
	probe.op = op;
	Vu0Fmac f;
	Vu0Misc m;
	if (vu0_fmac_form(probe, f) || vu0_misc_form(op, m))
		return true;
	switch (op) {
	case Op::LQC2: case Op::SQC2: case Op::QMFC2: case Op::QMTC2: case Op::CFC2: case Op::CTC2:
	case Op::BC2F: case Op::BC2T: case Op::BC2FL: case Op::BC2TL:
	case Op::VIADD: case Op::VISUB: case Op::VIADDI: case Op::VIAND: case Op::VIOR:
	case Op::VMTIR: case Op::VMFIR: case Op::VILWR: case Op::VISWR:
	case Op::VLQI: case Op::VLQD: case Op::VSQI: case Op::VSQD:
	case Op::VRINIT: case Op::VRGET: case Op::VRNEXT: case Op::VRXOR:
	case Op::VMOVE: case Op::VMR32: case Op::VNOP: case Op::VWAITQ: case Op::VCALLMS: case Op::VCALLMSR:
		return true;
	default:
		return false;
	}
}

// The VI registers of the host (rc_abi.h RcVu0): TPC, FBRST, VPU_STAT, CMSAR1. CFC2 reads them
// through cop2_read; CTC2 writes FBRST and CMSAR1 through cop2_op.
inline bool vu0_host_vi(unsigned i) { return i == 26u || i == 28u || i == 29u || i == 31u; }

namespace vu0_detail {

inline std::string f(const char *fmt, unsigned a = 0, unsigned b = 0, unsigned c = 0, unsigned d = 0)
{
	char buf[200];
	std::snprintf(buf, sizeof buf, fmt, a, b, c, d);
	return buf;
}

}  // namespace vu0_detail

// The statement for a COP2 instruction of the list above that emit_c.cpp does not handle, or
// an empty string (then emit_c.cpp does). The interlock bit (.I/.NI) of QMFC2, QMTC2, CFC2
// and CTC2 waits for a running VU0 micro program, which never runs past its VCALLMS here:
// no code.
inline std::string vu0_statement(const Insn &i)
{
	using vu0_detail::f;
	const unsigned rt = i.rt(), fs = i.rd(), ft = i.rt(), fd = i.sa();
	const unsigned it = ft & 15u, is = fs & 15u, id = fd & 15u;
	const unsigned dest = (i.word >> 21) & 15u, fsf = (i.word >> 21) & 3u, ftf = (i.word >> 23) & 3u;
	const std::string gpr32 = rt ? f("(uint32_t)c->gpr[%u].lo", rt) : std::string("0u");
	switch (i.op) {
	// ---- transfers between the EE and VU0 (VU0.cpp:152-291) -----------------------------------
	case Op::QMFC2:  // :152-171; rt = 0: no write
		return rt ? f("c->gpr[%u] = c->vu0.vf[%u];", rt, fs) : std::string("/* qmfc2 to $zero */");
	case Op::QMTC2:  // :173-183; VF0 is read-only
		return fs ? f("c->vu0.vf[%u] = c->gpr[%u];", fs, rt) : std::string("/* qmtc2 to vf0: dropped */");
	case Op::CFC2:   // :185-215; the host-owned registers go through cop2_read (emit_c.cpp)
		if (rt == 0)
			return "/* cfc2 to $zero */";
		if (vu0_host_vi(fs))
			return std::string();
		if (fs == 20u)  // R: UL[0] only, bits 32-63 of rt keep their value (:203-204)
			return f("c->gpr[%u].lo = (c->gpr[%u].lo & 0xFFFFFFFF00000000ull) | (c->vu0.vi[20] & 0x7FFFFFu);", rt, rt);
		return f("c->gpr[%u].lo = rc_sx32(c->vu0.vi[%u]);", rt, fs);  // UL[0], UL[1] the sign (:207-212)
	case Op::CTC2:   // :217-291; FBRST and CMSAR1 go through cop2_op (emit_c.cpp)
		switch (fs) {
		case 0u: return "/* ctc2 to vi0: dropped */";
		case 17u: case 26u: case 29u: return f("/* ctc2 to vi%u: read-only */", fs);
		case 28u: case 31u: return std::string();
		case 20u: return "c->vu0.vi[20] = (" + gpr32 + " & 0x7FFFFFu) | 0x3F800000u;";
		case 27u: return "c->vu0.vi[27] = " + gpr32 + " & 0xFFFFu;";
		case 16u: return "c->vu0.vi[16] = (c->vu0.vi[16] & 0x3Fu) | (" + gpr32 + " & 0xFC0u);";
		case 18u: return "c->vu0.vi[18] = " + gpr32 + " & 0xFFFFFFu;";
		default:
			if (fs < 16u)
				return f("rc_vi_set16(c, %u, ", fs) + gpr32 + ");";
			return f("c->vu0.vi[%u] = ", fs) + gpr32 + ";";
		}
	// ---- VI integer ops: 4-bit fields, 16-bit results, VI0 never written (VUops.cpp:1083-1153) --
	case Op::VIADD: return id ? f("rc_vi_set16(c, %u, rc_vi16(c, %u) + rc_vi16(c, %u));", id, is, it) : "/* viadd to vi0 */";
	case Op::VISUB: return id ? f("rc_vi_set16(c, %u, rc_vi16(c, %u) - rc_vi16(c, %u));", id, is, it) : "/* visub to vi0 */";
	case Op::VIAND: return id ? f("rc_vi_set16(c, %u, rc_vi16(c, %u) & rc_vi16(c, %u));", id, is, it) : "/* viand to vi0 */";
	case Op::VIOR: return id ? f("rc_vi_set16(c, %u, rc_vi16(c, %u) | rc_vi16(c, %u));", id, is, it) : "/* vior to vi0 */";
	case Op::VIADDI: {  // imm5 = bits 6-10, sign-extended (:1083-1093)
		if (!it)
			return "/* viaddi to vi0 */";
		const std::uint32_t imm = (fd & 0x10u) ? (fd | 0xFFFFFFE0u) : fd;
		return f("rc_vi_set16(c, %u, rc_vi16(c, %u) + 0x%08Xu);", it, is, imm);
	}
	// ---- moves between VF and VI (VUops.cpp:1155-1198) ------------------------------------------
	case Op::VMOVE: return ft && dest ? f("rc_vmove(c, %u, %u, %uu);", ft, fs, dest) : "/* vmove: no effect */";
	case Op::VMR32: return ft && dest ? f("rc_vmr32(c, %u, %u, %uu);", ft, fs, dest) : "/* vmr32: no effect */";
	case Op::VMFIR: return ft && dest ? f("rc_vmfir(c, %u, %u, %uu);", ft, is, dest) : "/* vmfir: no effect */";
	case Op::VMTIR: return it ? f("rc_vmtir(c, %u, %u, %u);", it, fs, fsf) : "/* vmtir to vi0 */";
	// ---- R (VUops.cpp:1369-1410) ------------------------------------------------------------
	case Op::VRINIT: return f("rc_vrinit(c, %u, %u);", fs, fsf);
	case Op::VRXOR: return f("rc_vrxor(c, %u, %u);", fs, fsf);
	case Op::VRGET: return ft ? f("rc_vrget(c, %u, %uu);", ft, dest) : "/* vrget to vf0 */";
	case Op::VRNEXT: return ft ? f("rc_vrnext(c, %u, %uu);", ft, dest) : "/* vrnext to vf0: R not advanced */";
	// ---- no effect (VUops.cpp:931-933, 1412-1414) -------------------------------------------
	case Op::VNOP: return "/* vnop */";
	case Op::VWAITQ: return "/* vwaitq: the divide unit finishes inside its instruction */";
	// ---- the divide unit, the conversions, CLIP (translator 0.4.2; vu0.h) -----------------
	case Op::VDIV: return f("rc_vu0_fdiv(c, RC_VU_DIV, %u, %u, %u, %u);", fs, fsf, ft, ftf);
	case Op::VRSQRT: return f("rc_vu0_fdiv(c, RC_VU_RSQRT, %u, %u, %u, %u);", fs, fsf, ft, ftf);
	case Op::VSQRT: return f("rc_vu0_fdiv(c, RC_VU_SQRT, 0, 0, %u, %u);", ft, ftf);  // fs, fsf unread
	case Op::VCLIPw: return f("rc_vclip(c, %u, %u);", fs, ft);  // dest unread; never dropped
	default:
		break;
	}
	Vu0Misc mc;
	if (vu0_misc_form(i.op, mc)) {  // ITOF/FTOI: ft = 0 or no lane does nothing (VUops.cpp:544-545)
		const bool toint = mc.fn[0] == 'f';
		if (!ft || !dest)
			return toint ? "/* vftoi: no effect */" : "/* vitof: no effect */";
		return f("rc_vu0_cvt(c, %uu, %uu, %uu, ", toint ? 1u : 0u, mc.arg, dest) + f("%u, %u);", ft, fs);
	}
	// ---- FMAC (translator 0.4.1; vu0.h): one helper call, constant arguments -------------
	Vu0Fmac fm;
	if (!vu0_fmac_form(i, fm))
		return std::string();
	static const char *const kind[] = {"RC_VU_ADD", "RC_VU_SUB", "RC_VU_MUL", "RC_VU_MADD", "RC_VU_MSUB"};
	static const char *const bcs[] = {"RC_VU_BC_X", "RC_VU_BC_Y", "RC_VU_BC_Z", "RC_VU_BC_W",
	                                  "RC_VU_BC_I", "RC_VU_BC_Q", "RC_VU_BC_NONE", "RC_VU_BC_OP"};
	const std::string fn = fm.fn;
	if (fn == "rc_vabs")  // VUops.cpp:542-563: ft = 0 or no lane does nothing
		return ft && dest ? f("rc_vabs(c, %u, %u, %uu);", ft, fs, dest) : "/* vabs: no effect */";
	const std::string rest = f(", %u, %u, ", fs, ft) + bcs[fm.bc] + ");";
	if (fn == "rc_vu0_minmax")  // fd = 0 returns at once (VUops.cpp:846-847, 858-859)
		return fd && dest ? f("rc_vu0_minmax(c, %uu, %uu, %u", fm.kind, dest, fm.to) + rest : "/* vmax/vmini: no effect */";
	// rc_vu0_fmac: fd = 0 (to 0) and an empty dest still set MAC and STATUS
	const std::string to = fm.to == 32u ? std::string("RC_VU_TO_ACC") : f("%u", fm.to);
	return std::string("rc_vu0_fmac(c, ") + kind[fm.kind] + f(", %uu, ", dest) + to + rest;
}

}  // namespace rc
