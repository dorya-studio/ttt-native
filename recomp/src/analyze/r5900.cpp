// SPDX-License-Identifier: GPL-3.0-or-later
//
// R5900 (EE) decoder and disassembler (r5900.h). Written from Sony's manuals, no emulator source:
//   - EE Core Instruction Set Manual 6.0, chapter 7 "Appendix OpCode Encoding": the primary map
//     (7.1.1), SPECIAL (7.1.2), REGIMM (7.1.3), MMI and MMI0-MMI3 (7.2), COP0, BC0 and C0 (7.3),
//     COP1, BC1, S and W (7.4); the field layout of each instruction from its page.
//   - VU User's Manual 6.0, 6.1 "Macro Instruction Operation Code" and the "Operation Code" of
//     each macro instruction in 6.2: COP2 (opcode 010010) with bit 25 set is a macro op whose
//     OPCODE is bits 5..0, or, when bits 5..2 are 1111, bits 10..6 and 1..0 (types 2-4); with
//     bit 25 clear, bits 25..21 select QMFC2 (00001), CFC2 (00010), QMTC2 (00101), CTC2 (00110)
//     or BC2 (01000, then rt: F, T, FL, TL).
// The instruction list, units, flags and issue costs are r5900_ops.inl.
//
// Reserved encodings decode as a reserved op of their opcode space (Unknown, MMI_Unknown,
// COP0_Unknown, COP1_Unknown, COP2_Unknown), with three deliberate exceptions that keep the
// decode of the translator's earlier versions: BC0 looks at rt bits
// 17..16 only, so rt 4-31 alias BC0F-BC0TL; the dest field of a COP2 macro op takes no part in
// decoding; COP0 rs 10001-11111 (CO set, not C0) is reserved.

#include "r5900.h"

#include <cstdio>

namespace rc {

namespace {

constexpr OpInfo kInfo[] = {
#define X(name, unit, cycles, flags, fmt) {#name, Unit::unit, static_cast<std::uint16_t>(8 * (cycles)), (flags), Fmt::fmt},
#include "r5900_ops.inl"
#undef X
};
static_assert(sizeof(kInfo) / sizeof(kInfo[0]) == kOpCount, "one OpInfo per Op");

// The tables below are the manuals' 8 x 8 (or 8 x 4) maps, one row per line, reserved cells
// as the space's reserved op.
#define R(x) Op::x
constexpr Op U = Op::Unknown;
constexpr Op UM = Op::MMI_Unknown;
constexpr Op U0 = Op::COP0_Unknown;
constexpr Op U1 = Op::COP1_Unknown;
constexpr Op U2 = Op::COP2_Unknown;

// [ISA] 7.1.1, by bits 31..26. SPECIAL, REGIMM, COPz and MMI are dispatched before this table.
constexpr Op kPrimary[64] = {
	U,         U,          R(J),     R(JAL),   R(BEQ),  R(BNE),  R(BLEZ), R(BGTZ),
	R(ADDI),   R(ADDIU),   R(SLTI),  R(SLTIU), R(ANDI), R(ORI),  R(XORI), R(LUI),
	U,         U,          U,        U,        R(BEQL), R(BNEL), R(BLEZL), R(BGTZL),
	R(DADDI),  R(DADDIU),  R(LDL),   R(LDR),   U,       U,       R(LQ),   R(SQ),
	R(LB),     R(LH),      R(LWL),   R(LW),    R(LBU),  R(LHU),  R(LWR),  R(LWU),
	R(SB),     R(SH),      R(SWL),   R(SW),    R(SDL),  R(SDR),  R(SWR),  R(CACHE),
	U,         R(LWC1),    U,        R(PREF),  U,       U,       R(LQC2), R(LD),
	U,         R(SWC1),    U,        U,        U,       U,       R(SQC2), R(SD),
};

// [ISA] 7.1.2, by bits 5..0.
constexpr Op kSpecial[64] = {
	R(SLL),  U,        R(SRL),  R(SRA),   R(SLLV),    U,          R(SRLV),  R(SRAV),
	R(JR),   R(JALR),  R(MOVZ), R(MOVN),  R(SYSCALL), R(BREAK),   U,        R(SYNC),
	R(MFHI), R(MTHI),  R(MFLO), R(MTLO),  R(DSLLV),   U,          R(DSRLV), R(DSRAV),
	R(MULT), R(MULTU), R(DIV),  R(DIVU),  U,          U,          U,        U,
	R(ADD),  R(ADDU),  R(SUB),  R(SUBU),  R(AND),     R(OR),      R(XOR),   R(NOR),
	R(MFSA), R(MTSA),  R(SLT),  R(SLTU),  R(DADD),    R(DADDU),   R(DSUB),  R(DSUBU),
	R(TGE),  R(TGEU),  R(TLT),  R(TLTU),  R(TEQ),     U,          R(TNE),   U,
	R(DSLL), U,        R(DSRL), R(DSRA),  R(DSLL32),  U,          R(DSRL32), R(DSRA32),
};

// [ISA] 7.1.3, by rt (bits 20..16).
constexpr Op kRegimm[32] = {
	R(BLTZ),   R(BGEZ),   R(BLTZL),   R(BGEZL),   U, U, U, U,
	R(TGEI),   R(TGEIU),  R(TLTI),    R(TLTIU),   R(TEQI), U, R(TNEI), U,
	R(BLTZAL), R(BGEZAL), R(BLTZALL), R(BGEZALL), U, U, U, U,
	R(MTSAB),  R(MTSAH),  U,          U,          U, U, U, U,
};

// [ISA] 7.2.1, by bits 5..0; the four MMIn cells are dispatched before this table.
constexpr Op kMmi[64] = {
	R(MADD),  R(MADDU),  UM, UM, R(PLZCW), UM, UM,       UM,
	UM,       UM,        UM, UM, UM,       UM, UM,       UM,
	R(MFHI1), R(MTHI1),  R(MFLO1), R(MTLO1), UM, UM, UM, UM,
	R(MULT1), R(MULTU1), R(DIV1),  R(DIVU1), UM, UM, UM, UM,
	R(MADD1), R(MADDU1), UM, UM, UM,       UM, UM,       UM,
	UM,       UM,        UM, UM, UM,       UM, UM,       UM,
	R(PMFHL), R(PMTHL),  UM, UM, R(PSLLH), UM, R(PSRLH), R(PSRAH),
	UM,       UM,        UM, UM, R(PSLLW), UM, R(PSRLW), R(PSRAW),
};

// [ISA] 7.2.2-7.2.5, by bits 10..6 (rows: bits 10..8, columns: bits 7..6).
constexpr Op kMmi0[32] = {
	R(PADDW),  R(PSUBW),  R(PCGTW),  R(PMAXW),
	R(PADDH),  R(PSUBH),  R(PCGTH),  R(PMAXH),
	R(PADDB),  R(PSUBB),  R(PCGTB),  UM,
	UM,        UM,        UM,        UM,
	R(PADDSW), R(PSUBSW), R(PEXTLW), R(PPACW),
	R(PADDSH), R(PSUBSH), R(PEXTLH), R(PPACH),
	R(PADDSB), R(PSUBSB), R(PEXTLB), R(PPACB),
	UM,        UM,        R(PEXT5),  R(PPAC5),
};
constexpr Op kMmi1[32] = {
	UM,        R(PABSW),  R(PCEQW),  R(PMINW),
	R(PADSBH), R(PABSH),  R(PCEQH),  R(PMINH),
	UM,        UM,        R(PCEQB),  UM,
	UM,        UM,        UM,        UM,
	R(PADDUW), R(PSUBUW), R(PEXTUW), UM,
	R(PADDUH), R(PSUBUH), R(PEXTUH), UM,
	R(PADDUB), R(PSUBUB), R(PEXTUB), R(QFSRV),
	UM,        UM,        UM,        UM,
};
constexpr Op kMmi2[32] = {
	R(PMADDW), UM,        R(PSLLVW), R(PSRLVW),
	R(PMSUBW), UM,        UM,        UM,
	R(PMFHI),  R(PMFLO),  R(PINTH),  UM,
	R(PMULTW), R(PDIVW),  R(PCPYLD), UM,
	R(PMADDH), R(PHMADH), R(PAND),   R(PXOR),
	R(PMSUBH), R(PHMSBH), UM,        UM,
	UM,        UM,        R(PEXEH),  R(PREVH),
	R(PMULTH), R(PDIVBW), R(PEXEW),  R(PROT3W),
};
constexpr Op kMmi3[32] = {
	R(PMADDUW), UM,        UM,        R(PSRAVW),
	UM,         UM,        UM,        UM,
	R(PMTHI),   R(PMTLO),  R(PINTEH), UM,
	R(PMULTUW), R(PDIVUW), R(PCPYUD), UM,
	UM,         UM,        R(POR),    R(PNOR),
	UM,         UM,        UM,        UM,
	UM,         UM,        R(PEXCH),  R(PCPYH),
	UM,         UM,        R(PEXCW),  UM,
};

// [ISA] 7.3.3, by bits 5..0 when rs = C0 (10000).
constexpr Op kC0[64] = {
	U0,      R(TLBR), R(TLBWI), U0, U0, U0, R(TLBWR), U0,
	R(TLBP), U0,      U0,       U0, U0, U0, U0,       U0,
	U0,      U0,      U0,       U0, U0, U0, U0,       U0,
	R(ERET), U0,      U0,       U0, U0, U0, U0,       U0,
	U0,      U0,      U0,       U0, U0, U0, U0,       U0,
	U0,      U0,      U0,       U0, U0, U0, U0,       U0,
	U0,      U0,      U0,       U0, U0, U0, U0,       U0,
	R(EI),   R(DI),   U0,       U0, U0, U0, U0,       U0,
};

// [ISA] 7.4.3, by bits 5..0 when rs = S (10000).
constexpr Op kFpuS[64] = {
	R(ADD_S),  R(SUB_S),  R(MUL_S),  R(DIV_S), R(SQRT_S),  R(ABS_S),  R(MOV_S),    R(NEG_S),
	U1,        U1,        U1,        U1,       U1,         U1,        U1,          U1,
	U1,        U1,        U1,        U1,       U1,         U1,        R(RSQRT_S),  U1,
	R(ADDA_S), R(SUBA_S), R(MULA_S), U1,       R(MADD_S),  R(MSUB_S), R(MADDA_S),  R(MSUBA_S),
	U1,        U1,        U1,        U1,       R(CVT_W),   U1,        U1,          U1,
	R(MAX_S),  R(MIN_S),  U1,        U1,       U1,         U1,        U1,          U1,
	R(C_F),    U1,        R(C_EQ),   U1,       R(C_LT),    U1,        R(C_LE),     U1,
	U1,        U1,        U1,        U1,       U1,         U1,        U1,          U1,
};

// COP2 macro ops by their 6-bit OPCODE ([VU] 6.2), 0x3C-0x3F being the escape to kVuMacro2.
constexpr Op kVuMacro1[64] = {
	R(VADDx),  R(VADDy),  R(VADDz),  R(VADDw),  R(VSUBx),  R(VSUBy),  R(VSUBz),  R(VSUBw),
	R(VMADDx), R(VMADDy), R(VMADDz), R(VMADDw), R(VMSUBx), R(VMSUBy), R(VMSUBz), R(VMSUBw),
	R(VMAXx),  R(VMAXy),  R(VMAXz),  R(VMAXw),  R(VMINIx), R(VMINIy), R(VMINIz), R(VMINIw),
	R(VMULx),  R(VMULy),  R(VMULz),  R(VMULw),  R(VMULq),  R(VMAXi),  R(VMULi),  R(VMINIi),
	R(VADDq),  R(VMADDq), R(VADDi),  R(VMADDi), R(VSUBq),  R(VMSUBq), R(VSUBi),  R(VMSUBi),
	R(VADD),   R(VMADD),  R(VMUL),   R(VMAX),   R(VSUB),   R(VMSUB),  R(VOPMSUB), R(VMINI),
	R(VIADD),  R(VISUB),  R(VIADDI), U2,        R(VIAND),  R(VIOR),   U2,        U2,
	R(VCALLMS), R(VCALLMSR), U2,     U2,        U2,        U2,        U2,        U2,
};

// COP2 macro ops with OPCODE 1111xx ([VU] 6.1.1 types 2-4), by (bits 10..6) * 4 + bits 1..0.
constexpr Op kVuMacro2[128] = {
	R(VADDAx),  R(VADDAy),  R(VADDAz),  R(VADDAw),
	R(VSUBAx),  R(VSUBAy),  R(VSUBAz),  R(VSUBAw),
	R(VMADDAx), R(VMADDAy), R(VMADDAz), R(VMADDAw),
	R(VMSUBAx), R(VMSUBAy), R(VMSUBAz), R(VMSUBAw),
	R(VITOF0),  R(VITOF4),  R(VITOF12), R(VITOF15),
	R(VFTOI0),  R(VFTOI4),  R(VFTOI12), R(VFTOI15),
	R(VMULAx),  R(VMULAy),  R(VMULAz),  R(VMULAw),
	R(VMULAq),  R(VABS),    R(VMULAi),  R(VCLIPw),
	R(VADDAq),  R(VMADDAq), R(VADDAi),  R(VMADDAi),
	R(VSUBAq),  R(VMSUBAq), R(VSUBAi),  R(VMSUBAi),
	R(VADDA),   R(VMADDA),  R(VMULA),   U2,
	R(VSUBA),   R(VMSUBA),  R(VOPMULA), R(VNOP),
	R(VMOVE),   R(VMR32),   U2,         U2,
	R(VLQI),    R(VSQI),    R(VLQD),    R(VSQD),
	R(VDIV),    R(VSQRT),   R(VRSQRT),  R(VWAITQ),
	R(VMTIR),   R(VMFIR),   R(VILWR),   R(VISWR),
	R(VRNEXT),  R(VRGET),   R(VRINIT),  R(VRXOR),
	U2, U2, U2, U2,  U2, U2, U2, U2,  U2, U2, U2, U2,  U2, U2, U2, U2,
	U2, U2, U2, U2,  U2, U2, U2, U2,  U2, U2, U2, U2,  U2, U2, U2, U2,
	U2, U2, U2, U2,  U2, U2, U2, U2,  U2, U2, U2, U2,  U2, U2, U2, U2,
	U2, U2, U2, U2,  U2, U2, U2, U2,  U2, U2, U2, U2,
};
#undef R

constexpr unsigned bits(std::uint32_t w, unsigned lo, unsigned n) { return (w >> lo) & ((1u << n) - 1u); }

// Branch on coprocessor condition: rt selects F, T, FL, TL.
constexpr Op bc_op(unsigned z, unsigned sel)
{
	constexpr Op ops[3][4] = {
		{Op::BC0F, Op::BC0T, Op::BC0FL, Op::BC0TL},
		{Op::BC1F, Op::BC1T, Op::BC1FL, Op::BC1TL},
		{Op::BC2F, Op::BC2T, Op::BC2FL, Op::BC2TL},
	};
	return ops[z][sel];
}

Op decode_mmi(std::uint32_t w)
{
	const unsigned sub = bits(w, 6, 5);
	switch (bits(w, 0, 6)) {
	case 0x08: return kMmi0[sub];
	case 0x28: return kMmi1[sub];
	case 0x09: return kMmi2[sub];
	case 0x29: return kMmi3[sub];
	default: return kMmi[bits(w, 0, 6)];
	}
}

Op decode_cop0(std::uint32_t w)
{
	switch (bits(w, 21, 5)) {
	case 0x00: return Op::MFC0;
	case 0x04: return Op::MTC0;
	case 0x08: return bc_op(0, bits(w, 16, 2));
	case 0x10: return kC0[bits(w, 0, 6)];
	default: return U0;
	}
}

Op decode_cop1(std::uint32_t w)
{
	switch (bits(w, 21, 5)) {
	case 0x00: return Op::MFC1;
	case 0x02: return Op::CFC1;
	case 0x04: return Op::MTC1;
	case 0x06: return Op::CTC1;
	case 0x08: return bits(w, 16, 5) < 4 ? bc_op(1, bits(w, 16, 5)) : U1;
	case 0x10: return kFpuS[bits(w, 0, 6)];
	case 0x14: return bits(w, 0, 6) == 0x20 ? Op::CVT_S : U1;
	default: return U1;
	}
}

Op decode_cop2(std::uint32_t w)
{
	if (bits(w, 25, 1)) {
		const unsigned opc = bits(w, 0, 6);
		if (opc < 0x3C)
			return kVuMacro1[opc];
		return kVuMacro2[(bits(w, 6, 5) << 2) | bits(w, 0, 2)];
	}
	switch (bits(w, 21, 5)) {
	case 0x01: return Op::QMFC2;
	case 0x02: return Op::CFC2;
	case 0x05: return Op::QMTC2;
	case 0x06: return Op::CTC2;
	case 0x08: return bits(w, 16, 5) < 4 ? bc_op(2, bits(w, 16, 5)) : U2;
	default: return U2;
	}
}

const char *const kGprNames[32] = {
	"zero", "at", "v0", "v1", "a0", "a1", "a2", "a3", "t0", "t1", "t2", "t3", "t4", "t5", "t6", "t7",
	"s0",   "s1", "s2", "s3", "s4", "s5", "s6", "s7", "t8", "t9", "k0", "k1", "gp", "sp", "fp", "ra",
};

}  // namespace

const OpInfo &info(Op op) { return kInfo[static_cast<std::size_t>(op)]; }

const char *gpr_name(unsigned r) { return kGprNames[r & 31u]; }

Op decode(std::uint32_t w)
{
	switch (bits(w, 26, 6)) {
	case 0x00: return kSpecial[bits(w, 0, 6)];
	case 0x01: return kRegimm[bits(w, 16, 5)];
	case 0x10: return decode_cop0(w);
	case 0x11: return decode_cop1(w);
	case 0x12: return decode_cop2(w);
	case 0x1C: return decode_mmi(w);
	default: return kPrimary[bits(w, 26, 6)];
	}
}

std::string disasm(const Insn &i)
{
	std::string m = name(i.op);
	for (char &ch : m) {
		if (ch >= 'A' && ch <= 'Z')
			ch = static_cast<char>(ch - 'A' + 'a');
		else if (ch == '_')
			ch = '.';
	}
	const char *n = m.c_str();
	const std::uint32_t w = i.word;
	const char *rs = gpr_name(i.rs()), *rt = gpr_name(i.rt()), *rd = gpr_name(i.rd());
	const unsigned dest = bits(w, 21, 4);
	char b[96];
	switch (i.inf().fmt) {
	case Fmt::NONE: return m;
	case Fmt::CODE: std::snprintf(b, sizeof b, "%s 0x%x", n, bits(w, 6, 20)); break;
	case Fmt::CACHE: std::snprintf(b, sizeof b, "%s 0x%x, %d(%s)", n, i.rt(), i.simm(), rs); break;
	case Fmt::JMP: std::snprintf(b, sizeof b, "%s 0x%08x", n, i.jump_target()); break;
	case Fmt::RS: std::snprintf(b, sizeof b, "%s %s", n, rs); break;
	case Fmt::RD: std::snprintf(b, sizeof b, "%s %s", n, rd); break;
	case Fmt::JALR: std::snprintf(b, sizeof b, "%s %s, %s", n, rd, rs); break;
	case Fmt::B2: std::snprintf(b, sizeof b, "%s %s, %s, 0x%08x", n, rs, rt, i.branch_target()); break;
	case Fmt::B1: std::snprintf(b, sizeof b, "%s %s, 0x%08x", n, rs, i.branch_target()); break;
	case Fmt::B0: std::snprintf(b, sizeof b, "%s 0x%08x", n, i.branch_target()); break;
	case Fmt::RSI: std::snprintf(b, sizeof b, "%s %s, %d", n, rs, i.simm()); break;
	case Fmt::RSRT: std::snprintf(b, sizeof b, "%s %s, %s", n, rs, rt); break;
	case Fmt::R3: std::snprintf(b, sizeof b, "%s %s, %s, %s", n, rd, rs, rt); break;
	case Fmt::IMM: std::snprintf(b, sizeof b, "%s %s, %s, %d", n, rt, rs, i.simm()); break;
	case Fmt::IMMU: std::snprintf(b, sizeof b, "%s %s, %s, 0x%x", n, rt, rs, i.uimm()); break;
	case Fmt::LUI: std::snprintf(b, sizeof b, "%s %s, 0x%x", n, rt, i.uimm()); break;
	case Fmt::SH: std::snprintf(b, sizeof b, "%s %s, %s, %u", n, rd, rt, i.sa()); break;
	case Fmt::SHV: std::snprintf(b, sizeof b, "%s %s, %s, %s", n, rd, rt, rs); break;
	case Fmt::MEM: std::snprintf(b, sizeof b, "%s %s, %d(%s)", n, rt, i.simm(), rs); break;
	case Fmt::FMEM: std::snprintf(b, sizeof b, "%s $f%u, %d(%s)", n, i.rt(), i.simm(), rs); break;
	case Fmt::VMEM: std::snprintf(b, sizeof b, "%s vf%u, %d(%s)", n, i.rt(), i.simm(), rs); break;
	case Fmt::RDRS: std::snprintf(b, sizeof b, "%s %s, %s", n, rd, rs); break;
	case Fmt::RDRT: std::snprintf(b, sizeof b, "%s %s, %s", n, rd, rt); break;
	case Fmt::PMFHL: std::snprintf(b, sizeof b, "%s.%u %s", n, i.sa(), rd); break;
	case Fmt::C0MOV: std::snprintf(b, sizeof b, "%s %s, $%u", n, rt, i.rd()); break;
	case Fmt::F_RT_FS: std::snprintf(b, sizeof b, "%s %s, $f%u", n, rt, i.rd()); break;
	case Fmt::F3: std::snprintf(b, sizeof b, "%s $f%u, $f%u, $f%u", n, i.sa(), i.rd(), i.rt()); break;
	case Fmt::F2: std::snprintf(b, sizeof b, "%s $f%u, $f%u", n, i.sa(), i.rd()); break;
	case Fmt::FST: std::snprintf(b, sizeof b, "%s $f%u, $f%u", n, i.rd(), i.rt()); break;
	case Fmt::FSQRT: std::snprintf(b, sizeof b, "%s $f%u, $f%u", n, i.sa(), i.rt()); break;
	case Fmt::C2MOV: std::snprintf(b, sizeof b, "%s%s %s, $%u", n, (w & 1u) ? ".i" : "", rt, i.rd()); break;
	case Fmt::V3: std::snprintf(b, sizeof b, "%s.%x vf%u, vf%u, vf%u", n, dest, i.sa(), i.rd(), i.rt()); break;
	case Fmt::V2: std::snprintf(b, sizeof b, "%s.%x vf%u, vf%u", n, dest, i.sa(), i.rd()); break;
	case Fmt::VA: std::snprintf(b, sizeof b, "%s.%x vf%u, vf%u", n, dest, i.rd(), i.rt()); break;
	case Fmt::VI3: std::snprintf(b, sizeof b, "%s vi%u, vi%u, vi%u", n, i.sa() & 15u, i.rd() & 15u, i.rt() & 15u); break;
	case Fmt::VIADDI: {
		const int imm5 = static_cast<int>(i.sa() ^ 16u) - 16;
		std::snprintf(b, sizeof b, "%s vi%u, vi%u, %d", n, i.rt() & 15u, i.rd() & 15u, imm5);
		break;
	}
	case Fmt::VCALLMS: std::snprintf(b, sizeof b, "%s 0x%x", n, bits(w, 6, 15) * 8u); break;
	}
	return b;
}

}  // namespace rc
