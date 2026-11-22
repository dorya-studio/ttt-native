// SPDX-License-Identifier: GPL-3.0-or-later
//
// The COP1 part of the C emitter: one C statement per COP1
// instruction that neither accesses memory nor transfers control, written against the helpers
// of include/rc_helpers/fpu_cop1.h and rc_fpu.h. LWC1/SWC1 (memory) and BC1F/BC1T/BC1FL/BC1TL
// (branches) are emitted by emit_c.cpp with the other loads, stores and branches.
//
// Register fields (R5900.h, FPU.cpp:33-35): ft = bits 16-20 (Insn::rt), fs = bits 11-15
// (Insn::rd), fd = bits 6-10 (Insn::sa); rt of MFC1/MTC1/CFC1/CTC1 is the GPR.
#pragma once

#include <cstdint>
#include <cstdio>
#include <string>

#include "../analyze/r5900.h"

namespace rc {

// The COP1 instructions this translator emits natively: since the FPU slice, all of them.
inline bool cop1_emitted(Op op)
{
	switch (op) {
	case Op::MFC1: case Op::CFC1: case Op::MTC1: case Op::CTC1:
	case Op::LWC1: case Op::SWC1:
	case Op::BC1F: case Op::BC1T: case Op::BC1FL: case Op::BC1TL:
	case Op::ADD_S: case Op::ADDA_S: case Op::SUB_S: case Op::SUBA_S:
	case Op::ABS_S: case Op::MOV_S: case Op::NEG_S: case Op::MAX_S: case Op::MIN_S:
	case Op::MUL_S: case Op::DIV_S: case Op::SQRT_S: case Op::RSQRT_S:
	case Op::MULA_S: case Op::MADD_S: case Op::MSUB_S: case Op::MADDA_S: case Op::MSUBA_S:
	case Op::C_F: case Op::C_EQ: case Op::C_LT: case Op::C_LE:
	case Op::CVT_S: case Op::CVT_W:
		return true;
	default:
		return false;
	}
}

namespace cop1_detail {

inline std::string f(const char *fmt, unsigned a = 0, unsigned b = 0, unsigned c = 0, unsigned d = 0)
{
	char buf[160];
	std::snprintf(buf, sizeof buf, fmt, a, b, c, d);
	return buf;
}

}  // namespace cop1_detail

// The statement for a COP1 instruction without a memory access or a transfer, or an empty
// string when i is not one (then emit_c.cpp handles it). A GPR destination of 0 is never
// written; a GPR source 0 reads as 0.
inline std::string cop1_statement(const Insn &i)
{
	using cop1_detail::f;
	const unsigned ft = i.rt(), fs = i.rd(), fd = i.sa(), rt = i.rt();
	const std::string gpr = rt ? f("(uint32_t)c->gpr[%u].lo", rt) : std::string("0u");
	switch (i.op) {
	// ---- moves (FPU.cpp:1131-1134, 1141-1143, 1163-1165) --------------------------------
	case Op::MFC1: return rt ? f("c->gpr[%u].lo = rc_sx32(c->fpr[%u]);", rt, fs) : std::string("/* mfc1 to $zero */");
	case Op::MTC1: return f("c->fpr[%u] = ", fs) + gpr + ";";
	case Op::MOV_S: return f("c->fpr[%u] = c->fpr[%u];", fd, fs);
	// ---- control registers (FPU.cpp:867-882) ----------------------------------------------
	case Op::CFC1: return rt ? f("c->gpr[%u].lo = rc_cfc1(c, %uu);", rt, fs) : std::string("/* cfc1 to $zero */");
	case Op::CTC1:
		if (fs != 31u)
			return f("/* ctc1 to fcr%u: ignored (FPU.cpp:879-882) */", fs);
		return "c->fcr31 = " + gpr + ";";
	// ---- arithmetic (fpu_cop1.h) --------------------------------------------------------------
	case Op::ADD_S: return f("c->fpr[%u] = rc_add_s(c, c->fpr[%u], c->fpr[%u]);", fd, fs, ft);
	case Op::SUB_S: return f("c->fpr[%u] = rc_sub_s(c, c->fpr[%u], c->fpr[%u]);", fd, fs, ft);
	case Op::MUL_S: return f("c->fpr[%u] = rc_mul_s(c, c->fpr[%u], c->fpr[%u]);", fd, fs, ft);
	case Op::DIV_S: return f("c->fpr[%u] = rc_div_s(c, c->fpr[%u], c->fpr[%u]);", fd, fs, ft);
	case Op::SQRT_S: return f("c->fpr[%u] = rc_sqrt_s(c, c->fpr[%u]);", fd, ft);
	case Op::RSQRT_S: return f("c->fpr[%u] = rc_rsqrt_s(c, c->fpr[%u], c->fpr[%u]);", fd, fs, ft);
	case Op::ADDA_S: return f("c->facc = rc_add_s(c, c->fpr[%u], c->fpr[%u]);", fs, ft);
	case Op::SUBA_S: return f("c->facc = rc_sub_s(c, c->fpr[%u], c->fpr[%u]);", fs, ft);
	case Op::MULA_S: return f("c->facc = rc_mul_s(c, c->fpr[%u], c->fpr[%u]);", fs, ft);
	case Op::MADD_S: return f("c->fpr[%u] = rc_madd_s(c, c->facc, c->fpr[%u], c->fpr[%u], 0);", fd, fs, ft);
	case Op::MSUB_S: return f("c->fpr[%u] = rc_madd_s(c, c->facc, c->fpr[%u], c->fpr[%u], 1);", fd, fs, ft);
	case Op::MADDA_S: return f("c->facc = rc_madd_s(c, c->facc, c->fpr[%u], c->fpr[%u], 0);", fs, ft);
	case Op::MSUBA_S: return f("c->facc = rc_madd_s(c, c->facc, c->fpr[%u], c->fpr[%u], 1);", fs, ft);
	case Op::ABS_S: return f("c->fpr[%u] = rc_abs_s(c, c->fpr[%u]);", fd, fs);
	case Op::NEG_S: return f("c->fpr[%u] = rc_neg_s(c, c->fpr[%u]);", fd, fs);
	case Op::MAX_S: return f("c->fpr[%u] = rc_max_s(c, c->fpr[%u], c->fpr[%u]);", fd, fs, ft);
	case Op::MIN_S: return f("c->fpr[%u] = rc_min_s(c, c->fpr[%u], c->fpr[%u]);", fd, fs, ft);
	case Op::CVT_S: return f("c->fpr[%u] = rc_cvt_s(c->fpr[%u]);", fd, fs);
	case Op::CVT_W: return f("c->fpr[%u] = rc_cvt_w(c->fpr[%u]);", fd, fs);
	// ---- compares (rc_fpu.h; FPU.cpp:281-307, 851-865) -------------------------------------
	case Op::C_F: return "c->fcr31 &= ~RC_FCR31_C;";
	case Op::C_EQ: return f("c->fcr31 = rc_c_eq(c->fcr31, c->fpr[%u], c->fpr[%u]);", fs, ft);
	case Op::C_LT: return f("c->fcr31 = rc_c_lt(c->fcr31, c->fpr[%u], c->fpr[%u]);", fs, ft);
	case Op::C_LE: return f("c->fcr31 = rc_c_le(c->fcr31, c->fpr[%u], c->fpr[%u]);", fs, ft);
	default:
		return std::string();
	}
}

}  // namespace rc
