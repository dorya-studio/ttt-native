// SPDX-License-Identifier: GPL-3.0-or-later
//
// The MMI part of the C emitter: one C statement per MMI
// instruction, written against the helpers of include/rc_helpers/mmi.h. No MMI instruction
// accesses memory, calls the host, faults or transfers control, so emit_c.cpp only charges its
// cost (r5900_ops.inl: one cycle, 2 for the multiplies, 37 for the divides) and prints the statement.
// LQ/SQ, the 128-bit loads and stores, are emitted with the other memory accesses (rc_mem.h),
// MADD/MADDU/MULT1/DIV1/MFHI1... (the pipe-1 integer ops in the MMI opcode space) with the
// integer core (rc_int.h), and MFSA/MTSA/MTSAB/MTSAH with SA.
//
// Operands are &c->gpr[n]; $zero reads as &c->gpr[0], which the ABI keeps zero. MMI.cpp
// returns early when rd is $zero, so an instruction whose only effect is rd emits a comment
// then, and one that also writes HI/LO passes a null rd and updates HI/LO only.
#pragma once

#include <cstdio>
#include <string>

#include "../analyze/r5900.h"

namespace rc {

// The MMI instructions this translator emits natively: since the MMI slice, all 87 of them.
inline bool mmi_emitted(Op op) { return info(op).unit == Unit::MMI; }

namespace mmi_detail {

inline std::string g(unsigned r)
{
	char buf[24];
	std::snprintf(buf, sizeof buf, "&c->gpr[%u]", r);
	return buf;
}

inline std::string call(const char *fn, const std::string &args) { return std::string(fn) + "(" + args + ");"; }

}  // namespace mmi_detail

// The statement for an MMI instruction, or an empty string when i is not one (then emit_c.cpp
// handles it). Field use follows R5900OpcodeTables.cpp and MMI.cpp: rd, rs, rt as named; sa is
// the shift of PSLLH...PSRAW and selects the PMFHL/PMTHL variant.
inline std::string mmi_statement(const Insn &i)
{
	using mmi_detail::call;
	using mmi_detail::g;
	const unsigned rd = i.rd(), rs = i.rs(), rt = i.rt(), sa = i.sa();
	const std::string D = g(rd), S = g(rs), T = g(rt);
	const std::string d_or_null = rd ? D : std::string("(rc_u128 *)0");
	const std::string none = "/* rd = $zero: no effect (MMI.cpp) */";
	char buf[64];
	switch (i.op) {
	// ---- rd = f(rs, rt): lane arithmetic, compares, logic, interleaves and packs --------------
#define RC_MMI_R3(OP, FN) \
	case Op::OP: return rd ? call(FN, D + ", " + S + ", " + T) : none;
	RC_MMI_R3(PADDW, "rc_paddw") RC_MMI_R3(PSUBW, "rc_psubw") RC_MMI_R3(PCGTW, "rc_pcgtw")
	RC_MMI_R3(PMAXW, "rc_pmaxw") RC_MMI_R3(PADDH, "rc_paddh") RC_MMI_R3(PSUBH, "rc_psubh")
	RC_MMI_R3(PCGTH, "rc_pcgth") RC_MMI_R3(PMAXH, "rc_pmaxh") RC_MMI_R3(PADDB, "rc_paddb")
	RC_MMI_R3(PSUBB, "rc_psubb") RC_MMI_R3(PCGTB, "rc_pcgtb") RC_MMI_R3(PADDSW, "rc_paddsw")
	RC_MMI_R3(PSUBSW, "rc_psubsw") RC_MMI_R3(PEXTLW, "rc_pextlw") RC_MMI_R3(PPACW, "rc_ppacw")
	RC_MMI_R3(PADDSH, "rc_paddsh") RC_MMI_R3(PSUBSH, "rc_psubsh") RC_MMI_R3(PEXTLH, "rc_pextlh")
	RC_MMI_R3(PPACH, "rc_ppach") RC_MMI_R3(PADDSB, "rc_paddsb") RC_MMI_R3(PSUBSB, "rc_psubsb")
	RC_MMI_R3(PEXTLB, "rc_pextlb") RC_MMI_R3(PPACB, "rc_ppacb")
	RC_MMI_R3(PCEQW, "rc_pceqw") RC_MMI_R3(PMINW, "rc_pminw") RC_MMI_R3(PADSBH, "rc_padsbh")
	RC_MMI_R3(PCEQH, "rc_pceqh") RC_MMI_R3(PMINH, "rc_pminh") RC_MMI_R3(PCEQB, "rc_pceqb")
	RC_MMI_R3(PADDUW, "rc_padduw") RC_MMI_R3(PSUBUW, "rc_psubuw") RC_MMI_R3(PEXTUW, "rc_pextuw")
	RC_MMI_R3(PADDUH, "rc_padduh") RC_MMI_R3(PSUBUH, "rc_psubuh") RC_MMI_R3(PEXTUH, "rc_pextuh")
	RC_MMI_R3(PADDUB, "rc_paddub") RC_MMI_R3(PSUBUB, "rc_psubub") RC_MMI_R3(PEXTUB, "rc_pextub")
	RC_MMI_R3(PINTH, "rc_pinth") RC_MMI_R3(PCPYLD, "rc_pcpyld") RC_MMI_R3(PAND, "rc_pand")
	RC_MMI_R3(PXOR, "rc_pxor") RC_MMI_R3(PINTEH, "rc_pinteh") RC_MMI_R3(PCPYUD, "rc_pcpyud")
	RC_MMI_R3(POR, "rc_por") RC_MMI_R3(PNOR, "rc_pnor")
	// SHV: rd = f(rt shifted by rs); the helpers take (d, s, t).
	RC_MMI_R3(PSLLVW, "rc_psllvw") RC_MMI_R3(PSRLVW, "rc_psrlvw") RC_MMI_R3(PSRAVW, "rc_psravw")
#undef RC_MMI_R3

	// ---- rd = f(rt) ------------------------------------------------------------------------
#define RC_MMI_R2(OP, FN) \
	case Op::OP: return rd ? call(FN, D + ", " + T) : none;
	RC_MMI_R2(PEXT5, "rc_pext5") RC_MMI_R2(PPAC5, "rc_ppac5") RC_MMI_R2(PABSW, "rc_pabsw")
	RC_MMI_R2(PABSH, "rc_pabsh") RC_MMI_R2(PEXEH, "rc_pexeh") RC_MMI_R2(PREVH, "rc_prevh")
	RC_MMI_R2(PEXEW, "rc_pexew") RC_MMI_R2(PROT3W, "rc_prot3w") RC_MMI_R2(PEXCH, "rc_pexch")
	RC_MMI_R2(PCPYH, "rc_pcpyh") RC_MMI_R2(PEXCW, "rc_pexcw")
#undef RC_MMI_R2

	// ---- rd = f(rt, sa) ----------------------------------------------------------------------
#define RC_MMI_SH(OP, FN) \
	case Op::OP: \
		std::snprintf(buf, sizeof buf, ", %uu", sa); \
		return rd ? call(FN, D + ", " + T + buf) : none;
	RC_MMI_SH(PSLLH, "rc_psllh") RC_MMI_SH(PSRLH, "rc_psrlh") RC_MMI_SH(PSRAH, "rc_psrah")
	RC_MMI_SH(PSLLW, "rc_psllw") RC_MMI_SH(PSRLW, "rc_psrlw") RC_MMI_SH(PSRAW, "rc_psraw")
#undef RC_MMI_SH

	// ---- one-off forms -----------------------------------------------------------------------
	case Op::PLZCW: return rd ? call("rc_plzcw", D + ", " + S) : none;
	case Op::QFSRV: return rd ? call("rc_qfsrv", D + ", " + S + ", " + T + ", c->sa") : none;

	// ---- HI/LO: written even when rd is $zero --------------------------------------------------
#define RC_MMI_HL(OP, FN) \
	case Op::OP: return call(FN, "c, " + d_or_null + ", " + S + ", " + T);
	RC_MMI_HL(PMADDW, "rc_pmaddw") RC_MMI_HL(PMSUBW, "rc_pmsubw") RC_MMI_HL(PMULTW, "rc_pmultw")
	RC_MMI_HL(PMADDUW, "rc_pmadduw") RC_MMI_HL(PMULTUW, "rc_pmultuw")
	RC_MMI_HL(PMADDH, "rc_pmaddh") RC_MMI_HL(PMSUBH, "rc_pmsubh") RC_MMI_HL(PMULTH, "rc_pmulth")
	RC_MMI_HL(PHMADH, "rc_phmadh") RC_MMI_HL(PHMSBH, "rc_phmsbh")
#undef RC_MMI_HL
	case Op::PDIVW: return call("rc_pdivw", "c, " + S + ", " + T);
	case Op::PDIVUW: return call("rc_pdivuw", "c, " + S + ", " + T);
	case Op::PDIVBW: return call("rc_pdivbw", "c, " + S + ", " + T);
	case Op::PMFHI: return rd ? call("rc_pmfhi", "c, " + D) : none;
	case Op::PMFLO: return rd ? call("rc_pmflo", "c, " + D) : none;
	case Op::PMTHI: return call("rc_pmthi", "c, " + S);
	case Op::PMTLO: return call("rc_pmtlo", "c, " + S);
	case Op::PMFHL: {
		static const char *const fn[5] = {"rc_pmfhl_lw", "rc_pmfhl_uw", "rc_pmfhl_slw", "rc_pmfhl_lh", "rc_pmfhl_sh"};
		if (sa > 4u) {
			std::snprintf(buf, sizeof buf, "/* pmfhl.%u: no effect (MMI.cpp:154-214) */", sa);
			return buf;
		}
		return rd ? call(fn[sa], "c, " + D) : none;
	}
	case Op::PMTHL:
		if (sa != 0u) {
			std::snprintf(buf, sizeof buf, "/* pmthl.%u: no effect (MMI.cpp:218) */", sa);
			return buf;
		}
		return call("rc_pmthl_lw", "c, " + S);
	default:
		return std::string();
	}
}

}  // namespace rc
