// SPDX-License-Identifier: GPL-3.0-or-later
//
// Decoder tests that need nothing but this repository (ARMSX2 cross-checks are in
// test_armsx2.cpp).
#include <cstdio>
#include <cstring>
#include <random>
#include <set>
#include <string>
#include <vector>

#include "analyze/r5900.h"
#include "codegen/emit_c.h"
#include "support/mips_asm.h"
#include "support/slots.h"
#include "support/test.h"

using rc::decode;
using rc::Op;

namespace {

struct Known {
	std::uint32_t word;
	const char *name;
};

const Known kKnown[] = {
#include "known_words.inc"
};

}  // namespace

// The binutils-assembled reference list decodes to the expected ARMSX2 names.
RC_TEST(decoder, binutils_words)
{
	int n = 0;
	for (const Known &k : kKnown) {
		const char *got = rc::name(decode(k.word));
		CHECK_MSG(std::strcmp(got, k.name) == 0, t::hex(k.word) << " decodes to " << got << ", want " << k.name);
		++n;
	}
	CHECK_EQ(n, 318);
}

// Every instruction of the op list is reachable from some table slot.
RC_TEST(decoder, slot_coverage)
{
	std::set<Op> seen;
	for (const slots::Slot &s : slots::all())
		if (!s.is_class)
			seen.insert(decode(s.word));
	for (std::size_t k = 0; k < rc::kOpCount; ++k)
		CHECK_MSG(seen.count(static_cast<Op>(k)) == 1, "unreachable op " << rc::name(static_cast<Op>(k)));
	CHECK_EQ(seen.size(), rc::kOpCount);
}

// Operand bits never change which instruction a word is (only the selector bits of the slot's
// table do); in particular BC0x reads only two bits of rt and COP2 ignores its dest mask.
RC_TEST(decoder, operand_bits_are_free)
{
	std::mt19937 rng(12345);
	int checked = 0;
	for (const slots::Slot &s : slots::all()) {
		if (s.is_class)
			continue;
		const Op want = decode(s.word);
		for (int k = 0; k < 64; ++k) {
			const std::uint32_t w = (s.word & s.mask) | (rng() & ~s.mask);
			if (decode(w) != want) {
				CHECK_MSG(false, s.table << "[" << s.index << "] " << t::hex(w) << " decodes to "
				                         << rc::name(decode(w)) << ", want " << rc::name(want));
				break;
			}
			++checked;
		}
	}
	CHECK(checked > 50000);
}

// Costs in 1/8 cycles: 8 x the issue cycles of r5900_ops.inl (the throughput columns of the EE
// Core User's Manual 2.12 and the VU User's Manual 7.4).
RC_TEST(decoder, costs)
{
	struct C {
		Op op;
		unsigned cost;
	};
	const C cases[] = {
		{Op::ADDIU, 8}, {Op::J, 8}, {Op::JR, 8}, {Op::BEQ, 8}, {Op::BGEZALL, 8}, {Op::TGE, 8}, {Op::TEQI, 8},
		{Op::MULT, 16}, {Op::MADDU1, 16}, {Op::DIV, 296}, {Op::DIVU1, 296}, {Op::LW, 8}, {Op::SQ, 8},
		{Op::LQC2, 8}, {Op::MFC0, 8}, {Op::EI, 8}, {Op::BC0F, 8}, {Op::ADD_S, 8}, {Op::MUL_S, 8},
		{Op::MADDA_S, 8}, {Op::DIV_S, 56}, {Op::SQRT_S, 56}, {Op::RSQRT_S, 104}, {Op::PADDW, 8},
		{Op::PMADDW, 16}, {Op::PMFHI, 8}, {Op::PDIVBW, 296}, {Op::VADD, 8}, {Op::BC2T, 16}, {Op::QMFC2, 8},
		{Op::VDIV, 56}, {Op::VSQRT, 56}, {Op::VRSQRT, 104}, {Op::Unknown, 8}, {Op::SYSCALL, 8},
	};
	for (const C &c : cases)
		CHECK_MSG(rc::info(c.op).cost == c.cost, rc::name(c.op) << " cost " << unsigned(rc::info(c.op).cost));
}

RC_TEST(decoder, control_flags)
{
	using namespace rc;
	CHECK(Insn(0, 0x10000000u).has(F_BRANCH));                           // beq zero, zero
	CHECK(Insn(0, 0x50000000u).has(F_LIKELY));                           // beql
	CHECK(Insn(0, 0x04110000u).has(F_CALL) && Insn(0, 0x04110000u).has(F_LINK));  // bgezal
	CHECK(Insn(0, 0x08000000u).has(F_STOP));                             // j
	CHECK(Insn(0, 0x0C000000u).has(F_CALL));                             // jal
	CHECK(Insn(0, 0x03E00008u).has(F_STOP) && Insn(0, 0x03E00008u).has(F_JREG));  // jr ra
	CHECK(!Insn(0, 0x0320F809u).has(F_STOP));                            // jalr t9
	CHECK(Insn(0, 0x42000018u).has(F_STOP));                             // eret
	CHECK(Insn(0, 0x4100FFFFu).has_delay_slot());                        // bc0f
	CHECK(Insn(0, 0x4500FFFFu).has_delay_slot());                        // bc1f
	CHECK(Insn(0, 0x4900FFFFu).has_delay_slot());                        // bc2f
	CHECK(!Insn(0, 0x0000000Cu).has_delay_slot());                       // syscall
	// Targets (R5900.h:270-271).
	CHECK_EQ(Insn(0x00100000u, 0x1000FFFFu).branch_target(), 0x00100000u);
	CHECK_EQ(Insn(0x00100000u, 0x10000001u).branch_target(), 0x00100008u);
	CHECK_EQ(Insn(0x1FFFFFFCu, 0x08000004u).jump_target(), 0x20000010u);
}

RC_TEST(decoder, disasm)
{
	using rc::Insn;
	CHECK_EQ(rc::disasm(Insn(0, 0x27BDFFE0u)), std::string("addiu sp, sp, -32"));
	CHECK_EQ(rc::disasm(Insn(0, 0x03E00008u)), std::string("jr ra"));
	CHECK_EQ(rc::disasm(Insn(0x00100000u, 0x0C040010u)), std::string("jal 0x00100040"));
	CHECK_EQ(rc::disasm(Insn(0, 0x8FA80008u)), std::string("lw t0, 8(sp)"));
	CHECK_EQ(rc::disasm(Insn(0, 0x00000000u)), std::string("sll zero, zero, 0"));
	CHECK_EQ(rc::disasm(Insn(0, 0x46020800u)), std::string("add.s $f0, $f1, $f2"));
}

// The emitter's support set: the integer core, COP0, all of
// COP1, all of MMI and all 130 VU0-unit ops (the 33 non-arithmetic COP2 ops,
// the 85 FMAC ops, the divide unit, the conversions and CLIP); only the reserved slots trap.
RC_TEST(decoder, emitted_set)
{
	using rc::emitted_natively;
	CHECK(emitted_natively(Op::ADDIU) && emitted_natively(Op::LQ) && emitted_natively(Op::MADD1));
	CHECK(emitted_natively(Op::MFC0) && emitted_natively(Op::BC0TL) && emitted_natively(Op::ERET));
	CHECK(emitted_natively(Op::MTC1) && emitted_natively(Op::C_LE) && emitted_natively(Op::BC1TL));
	CHECK(emitted_natively(Op::ADD_S) && emitted_natively(Op::CTC1) && emitted_natively(Op::CVT_W));
	CHECK(emitted_natively(Op::PADDW) && emitted_natively(Op::PLZCW) && emitted_natively(Op::QFSRV));
	CHECK(emitted_natively(Op::PMADDW) && emitted_natively(Op::PMFHL) && emitted_natively(Op::PEXCW));
	for (std::size_t k = 0; k < rc::kOpCount; ++k) {
		const rc::Unit u = rc::info(static_cast<Op>(k)).unit;
		if (u == rc::Unit::FPU || u == rc::Unit::MMI)
			CHECK_MSG(emitted_natively(static_cast<Op>(k)), rc::name(static_cast<Op>(k)));
	}
	CHECK(emitted_natively(Op::LQC2) && emitted_natively(Op::BC2TL) && emitted_natively(Op::VCALLMSR));
	CHECK(emitted_natively(Op::VISWR) && emitted_natively(Op::VRNEXT) && emitted_natively(Op::CTC2));
	CHECK(emitted_natively(Op::VADD) && emitted_natively(Op::VMULAi) && emitted_natively(Op::VOPMULA));
	CHECK(emitted_natively(Op::VMSUBAw) && emitted_natively(Op::VMINIi) && emitted_natively(Op::VABS));
	CHECK(emitted_natively(Op::VDIV) && emitted_natively(Op::VCLIPw) && emitted_natively(Op::VITOF0));
	CHECK(emitted_natively(Op::VFTOI15) && emitted_natively(Op::VRSQRT) && emitted_natively(Op::VSQRT));
	CHECK(!emitted_natively(Op::Unknown) && !emitted_natively(Op::COP2_Unknown));
	CHECK(!emitted_natively(Op::MMI_Unknown) && !emitted_natively(Op::COP1_Unknown));
	unsigned native = 0;
	for (std::size_t k = 0; k < rc::kOpCount; ++k)
		native += emitted_natively(static_cast<Op>(k));
	std::printf("  %u of %zu ops emitted natively\n", native, rc::kOpCount);
	CHECK_EQ(native, 387u);
}

// Our COP2 encoders (support/mips_asm.h) against the words the pinned GNU as
// (mips64r5900el-ps2-elf-as -march=r5900) writes for the same source line;
// each word also decodes to the intended op.
RC_TEST(decoder, cop2_encoders)
{
	using namespace mipsasm;
	struct Row {
		void (*emit)(Asm &);
		std::uint32_t gas;  // the assembler's word
		Op op;
		const char *source;
	};
	const Row rows[] = {
		{[](Asm &a) { a.viadd(1, 2, 3); }, 0x4a031070u, Op::VIADD, "viadd $vi1, $vi2, $vi3"},
		{[](Asm &a) { a.visub(1, 2, 3); }, 0x4a031071u, Op::VISUB, "visub $vi1, $vi2, $vi3"},
		{[](Asm &a) { a.viand(1, 2, 3); }, 0x4a031074u, Op::VIAND, "viand $vi1, $vi2, $vi3"},
		{[](Asm &a) { a.vior(1, 2, 3); }, 0x4a031075u, Op::VIOR, "vior $vi1, $vi2, $vi3"},
		{[](Asm &a) { a.viaddi(1, 2, -16); }, 0x4a011432u, Op::VIADDI, "viaddi $vi1, $vi2, -16"},
		{[](Asm &a) { a.viaddi(1, 2, 15); }, 0x4a0113f2u, Op::VIADDI, "viaddi $vi1, $vi2, 15"},
		{[](Asm &a) { a.vmtir(1, 2, 1); }, 0x4a2113fcu, Op::VMTIR, "vmtir $vi1, $vf2y"},
		{[](Asm &a) { a.vmfir(Asm::kX | Asm::kZ, 1, 2); }, 0x4b4113fdu, Op::VMFIR, "vmfir.xz $vf1, $vi2"},
		{[](Asm &a) { a.vilwr(Asm::kY, 1, 2); }, 0x4a8113feu, Op::VILWR, "vilwr.y $vi1, ($vi2)"},
		{[](Asm &a) { a.viswr(Asm::kW, 1, 2); }, 0x4a2113ffu, Op::VISWR, "viswr.w $vi1, ($vi2)"},
		{[](Asm &a) { a.vlqi(Asm::kXYZW, 1, 2); }, 0x4be1137cu, Op::VLQI, "vlqi.xyzw $vf1, ($vi2++)"},
		{[](Asm &a) { a.vlqd(Asm::kX | Asm::kY, 1, 2); }, 0x4b81137eu, Op::VLQD, "vlqd.xy $vf1, (--$vi2)"},
		{[](Asm &a) { a.vsqi(Asm::kZ, 1, 2); }, 0x4a420b7du, Op::VSQI, "vsqi.z $vf1, ($vi2++)"},
		{[](Asm &a) { a.vsqd(Asm::kW, 1, 2); }, 0x4a220b7fu, Op::VSQD, "vsqd.w $vf1, (--$vi2)"},
		{[](Asm &a) { a.vrinit(1, 2); }, 0x4a400c3eu, Op::VRINIT, "vrinit $R, $vf1z"},
		{[](Asm &a) { a.vrget(Asm::kXYZW, 1); }, 0x4be1043du, Op::VRGET, "vrget.xyzw $vf1, $R"},
		{[](Asm &a) { a.vrnext(Asm::kX | Asm::kW, 1); }, 0x4b21043cu, Op::VRNEXT, "vrnext.xw $vf1, $R"},
		{[](Asm &a) { a.vrxor(2, 3); }, 0x4a60143fu, Op::VRXOR, "vrxor $R, $vf2w"},
		{[](Asm &a) { a.vmove(Asm::kXYZW, 1, 2); }, 0x4be1133cu, Op::VMOVE, "vmove.xyzw $vf1, $vf2"},
		{[](Asm &a) { a.vmr32(Asm::kY | Asm::kZ, 1, 2); }, 0x4ac1133du, Op::VMR32, "vmr32.yz $vf1, $vf2"},
		{[](Asm &a) { a.vnop(); }, 0x4a0002ffu, Op::VNOP, "vnop"},
		{[](Asm &a) { a.vwaitq(); }, 0x4a0003bfu, Op::VWAITQ, "vwaitq"},
		{[](Asm &a) { a.vcallms(8); }, 0x4a000238u, Op::VCALLMS, "vcallms 0x40"},
		{[](Asm &a) { a.vcallmsr(); }, 0x4a00d839u, Op::VCALLMSR, "vcallmsr $vi27"},
		{[](Asm &a) { a.qmfc2(8, 3); }, 0x48281800u, Op::QMFC2, "qmfc2 $8, $vf3"},
		{[](Asm &a) { a.qmfc2(8, 3, true); }, 0x48281801u, Op::QMFC2, "qmfc2.i $8, $vf3"},
		{[](Asm &a) { a.qmtc2(8, 3); }, 0x48a81800u, Op::QMTC2, "qmtc2 $8, $vf3"},
		{[](Asm &a) { a.cfc2(8, 31); }, 0x4848f800u, Op::CFC2, "cfc2 $8, $vi31"},
		{[](Asm &a) { a.ctc2(8, 28); }, 0x48c8e000u, Op::CTC2, "ctc2 $8, $vi28"},
		{[](Asm &a) { a.vfm(Asm::kFAdd, 15, 3, 1, 2); }, 0x4be208e8u, Op::VADD, "vadd.xyzw $vf3, $vf1, $vf2"},
		{[](Asm &a) { a.vfm_bc(Asm::kFAdd, 0, 12, 3, 1, 2); }, 0x4b8208c0u, Op::VADDx, "vaddx.xy $vf3, $vf1, $vf2x"},
		{[](Asm &a) { a.vfm_bc(Asm::kFAdd, 3, 15, 3, 1, 2); }, 0x4be208c3u, Op::VADDw, "vaddw.xyzw $vf3, $vf1, $vf2w"},
		{[](Asm &a) { a.vfm_i(Asm::kFAdd, 14, 3, 1); }, 0x4bc008e2u, Op::VADDi, "vaddi.xyz $vf3, $vf1, $I"},
		{[](Asm &a) { a.vfm_q(Asm::kFAdd, 1, 3, 1); }, 0x4a2008e0u, Op::VADDq, "vaddq.w $vf3, $vf1, $Q"},
		{[](Asm &a) { a.vfma(Asm::kFAdd, 15, 2, 1); }, 0x4be112bcu, Op::VADDA, "vadda.xyzw $ACC, $vf1, $vf2 (GNU as puts $vf1 in ft)"},
		{[](Asm &a) { a.vfma_bc(Asm::kFAdd, 0, 15, 1, 2); }, 0x4be2083cu, Op::VADDAx, "vaddax.xyzw $ACC, $vf1, $vf2x"},
		{[](Asm &a) { a.vfma_i(Asm::kFAdd, 15, 1); }, 0x4be00a3eu, Op::VADDAi, "vaddai.xyzw $ACC, $vf1, $I"},
		{[](Asm &a) { a.vfma_q(Asm::kFAdd, 15, 1); }, 0x4be00a3cu, Op::VADDAq, "vaddaq.xyzw $ACC, $vf1, $Q"},
		{[](Asm &a) { a.vfm(Asm::kFSub, 15, 3, 1, 2); }, 0x4be208ecu, Op::VSUB, "vsub.xyzw $vf3, $vf1, $vf2"},
		{[](Asm &a) { a.vfm_bc(Asm::kFSub, 1, 10, 3, 1, 2); }, 0x4b4208c5u, Op::VSUBy, "vsuby.xz $vf3, $vf1, $vf2y"},
		{[](Asm &a) { a.vfm_i(Asm::kFSub, 4, 3, 1); }, 0x4a8008e6u, Op::VSUBi, "vsubi.y $vf3, $vf1, $I"},
		{[](Asm &a) { a.vfm_q(Asm::kFSub, 2, 3, 1); }, 0x4a4008e4u, Op::VSUBq, "vsubq.z $vf3, $vf1, $Q"},
		{[](Asm &a) { a.vfma(Asm::kFSub, 15, 1, 2); }, 0x4be20afcu, Op::VSUBA, "vsuba.xyzw $ACC, $vf1, $vf2"},
		{[](Asm &a) { a.vfma_bc(Asm::kFSub, 3, 15, 1, 2); }, 0x4be2087fu, Op::VSUBAw, "vsubaw.xyzw $ACC, $vf1, $vf2w"},
		{[](Asm &a) { a.vfma_i(Asm::kFSub, 15, 1); }, 0x4be00a7eu, Op::VSUBAi, "vsubai.xyzw $ACC, $vf1, $I"},
		{[](Asm &a) { a.vfma_q(Asm::kFSub, 15, 1); }, 0x4be00a7cu, Op::VSUBAq, "vsubaq.xyzw $ACC, $vf1, $Q"},
		{[](Asm &a) { a.vfm(Asm::kFMul, 15, 3, 1, 2); }, 0x4be208eau, Op::VMUL, "vmul.xyzw $vf3, $vf1, $vf2"},
		{[](Asm &a) { a.vfm_bc(Asm::kFMul, 0, 15, 3, 1, 2); }, 0x4be208d8u, Op::VMULx, "vmulx.xyzw $vf3, $vf1, $vf2x"},
		{[](Asm &a) { a.vfm_i(Asm::kFMul, 15, 3, 1); }, 0x4be008deu, Op::VMULi, "vmuli.xyzw $vf3, $vf1, $I"},
		{[](Asm &a) { a.vfm_q(Asm::kFMul, 8, 4, 1); }, 0x4b00091cu, Op::VMULq, "vmulq.x $vf4, $vf1, $Q"},
		{[](Asm &a) { a.vfma(Asm::kFMul, 15, 1, 2); }, 0x4be20abeu, Op::VMULA, "vmula.xyzw $ACC, $vf1, $vf2"},
		{[](Asm &a) { a.vfma_bc(Asm::kFMul, 2, 8, 1, 2); }, 0x4b0209beu, Op::VMULAz, "vmulaz.x $ACC, $vf1, $vf2z"},
		{[](Asm &a) { a.vfma_i(Asm::kFMul, 15, 1); }, 0x4be009feu, Op::VMULAi, "vmulai.xyzw $ACC, $vf1, $I"},
		{[](Asm &a) { a.vfma_q(Asm::kFMul, 15, 1); }, 0x4be009fcu, Op::VMULAq, "vmulaq.xyzw $ACC, $vf1, $Q"},
		{[](Asm &a) { a.vfm(Asm::kFMadd, 15, 3, 1, 2); }, 0x4be208e9u, Op::VMADD, "vmadd.xyzw $vf3, $vf1, $vf2"},
		{[](Asm &a) { a.vfm_bc(Asm::kFMadd, 3, 15, 3, 1, 2); }, 0x4be208cbu, Op::VMADDw, "vmaddw.xyzw $vf3, $vf1, $vf2w"},
		{[](Asm &a) { a.vfm_i(Asm::kFMadd, 15, 3, 1); }, 0x4be008e3u, Op::VMADDi, "vmaddi.xyzw $vf3, $vf1, $I"},
		{[](Asm &a) { a.vfm_q(Asm::kFMadd, 15, 3, 1); }, 0x4be008e1u, Op::VMADDq, "vmaddq.xyzw $vf3, $vf1, $Q"},
		{[](Asm &a) { a.vfma(Asm::kFMadd, 15, 1, 2); }, 0x4be20abdu, Op::VMADDA, "vmadda.xyzw $ACC, $vf1, $vf2"},
		{[](Asm &a) { a.vfma_bc(Asm::kFMadd, 2, 15, 1, 2); }, 0x4be208beu, Op::VMADDAz, "vmaddaz.xyzw $ACC, $vf1, $vf2z"},
		{[](Asm &a) { a.vfma_i(Asm::kFMadd, 15, 1); }, 0x4be00a3fu, Op::VMADDAi, "vmaddai.xyzw $ACC, $vf1, $I"},
		{[](Asm &a) { a.vfma_q(Asm::kFMadd, 15, 1); }, 0x4be00a3du, Op::VMADDAq, "vmaddaq.xyzw $ACC, $vf1, $Q"},
		{[](Asm &a) { a.vfm(Asm::kFMsub, 15, 3, 1, 2); }, 0x4be208edu, Op::VMSUB, "vmsub.xyzw $vf3, $vf1, $vf2"},
		{[](Asm &a) { a.vfm_bc(Asm::kFMsub, 0, 15, 3, 1, 2); }, 0x4be208ccu, Op::VMSUBx, "vmsubx.xyzw $vf3, $vf1, $vf2x"},
		{[](Asm &a) { a.vfm_i(Asm::kFMsub, 15, 3, 1); }, 0x4be008e7u, Op::VMSUBi, "vmsubi.xyzw $vf3, $vf1, $I"},
		{[](Asm &a) { a.vfm_q(Asm::kFMsub, 15, 3, 1); }, 0x4be008e5u, Op::VMSUBq, "vmsubq.xyzw $vf3, $vf1, $Q"},
		{[](Asm &a) { a.vfma(Asm::kFMsub, 15, 2, 1); }, 0x4be112fdu, Op::VMSUBA, "vmsuba.xyzw $ACC, $vf1, $vf2 (GNU as puts $vf1 in ft)"},
		{[](Asm &a) { a.vfma_bc(Asm::kFMsub, 1, 15, 1, 2); }, 0x4be208fdu, Op::VMSUBAy, "vmsubay.xyzw $ACC, $vf1, $vf2y"},
		{[](Asm &a) { a.vfma_i(Asm::kFMsub, 8, 1); }, 0x4b000a7fu, Op::VMSUBAi, "vmsubai.x $ACC, $vf1, $I"},
		{[](Asm &a) { a.vfma_q(Asm::kFMsub, 15, 1); }, 0x4be00a7du, Op::VMSUBAq, "vmsubaq.xyzw $ACC, $vf1, $Q"},
		{[](Asm &a) { a.vfm(Asm::kFMax, 15, 3, 1, 2); }, 0x4be208ebu, Op::VMAX, "vmax.xyzw $vf3, $vf1, $vf2"},
		{[](Asm &a) { a.vfm_bc(Asm::kFMax, 0, 15, 3, 1, 2); }, 0x4be208d0u, Op::VMAXx, "vmaxx.xyzw $vf3, $vf1, $vf2x"},
		{[](Asm &a) { a.vfm_bc(Asm::kFMax, 1, 15, 3, 1, 2); }, 0x4be208d1u, Op::VMAXy, "vmaxy.xyzw $vf3, $vf1, $vf2y"},
		{[](Asm &a) { a.vfm_bc(Asm::kFMax, 2, 15, 3, 1, 2); }, 0x4be208d2u, Op::VMAXz, "vmaxz.xyzw $vf3, $vf1, $vf2z"},
		{[](Asm &a) { a.vfm_bc(Asm::kFMax, 3, 15, 3, 1, 2); }, 0x4be208d3u, Op::VMAXw, "vmaxw.xyzw $vf3, $vf1, $vf2w"},
		{[](Asm &a) { a.vfm_i(Asm::kFMax, 15, 3, 1); }, 0x4be008ddu, Op::VMAXi, "vmaxi.xyzw $vf3, $vf1, $I"},
		{[](Asm &a) { a.vfm(Asm::kFMini, 15, 3, 1, 2); }, 0x4be208efu, Op::VMINI, "vmini.xyzw $vf3, $vf1, $vf2"},
		{[](Asm &a) { a.vfm_bc(Asm::kFMini, 0, 15, 3, 1, 2); }, 0x4be208d4u, Op::VMINIx, "vminix.xyzw $vf3, $vf1, $vf2x"},
		{[](Asm &a) { a.vfm_bc(Asm::kFMini, 1, 15, 3, 1, 2); }, 0x4be208d5u, Op::VMINIy, "vminiy.xyzw $vf3, $vf1, $vf2y"},
		{[](Asm &a) { a.vfm_bc(Asm::kFMini, 2, 15, 3, 1, 2); }, 0x4be208d6u, Op::VMINIz, "vminiz.xyzw $vf3, $vf1, $vf2z"},
		{[](Asm &a) { a.vfm_bc(Asm::kFMini, 3, 15, 3, 1, 2); }, 0x4be208d7u, Op::VMINIw, "vminiw.xyzw $vf3, $vf1, $vf2w"},
		{[](Asm &a) { a.vfm_i(Asm::kFMini, 15, 3, 1); }, 0x4be008dfu, Op::VMINIi, "vminii.xyzw $vf3, $vf1, $I"},
		{[](Asm &a) { a.vopmula(14, 1, 2); }, 0x4bc20afeu, Op::VOPMULA, "vopmula.xyz $ACC, $vf1, $vf2"},
		{[](Asm &a) { a.vopmsub(14, 3, 1, 2); }, 0x4bc208eeu, Op::VOPMSUB, "vopmsub.xyz $vf3, $vf1, $vf2"},
		{[](Asm &a) { a.vabs(15, 3, 1); }, 0x4be309fdu, Op::VABS, "vabs.xyzw $vf3, $vf1"},
		{[](Asm &a) { a.vabs(9, 3, 1); }, 0x4b2309fdu, Op::VABS, "vabs.xw $vf3, $vf1"},
		{[](Asm &a) { a.vdiv(1, 0, 2, 1); }, 0x4a820bbcu, Op::VDIV, "vdiv $Q, $vf1x, $vf2y"},
		{[](Asm &a) { a.vdiv(3, 3, 4, 2); }, 0x4b641bbcu, Op::VDIV, "vdiv $Q, $vf3w, $vf4z"},
		{[](Asm &a) { a.vsqrt(2, 1); }, 0x4aa203bdu, Op::VSQRT, "vsqrt $Q, $vf2y"},
		{[](Asm &a) { a.vsqrt(5, 3); }, 0x4ba503bdu, Op::VSQRT, "vsqrt $Q, $vf5w"},
		{[](Asm &a) { a.vrsqrt(1, 0, 2, 1); }, 0x4a820bbeu, Op::VRSQRT, "vrsqrt $Q, $vf1x, $vf2y"},
		{[](Asm &a) { a.vrsqrt(6, 2, 7, 3); }, 0x4bc733beu, Op::VRSQRT, "vrsqrt $Q, $vf6z, $vf7w"},
		{[](Asm &a) { a.vitof(0, 15, 3, 1); }, 0x4be3093cu, Op::VITOF0, "vitof0.xyzw $vf3, $vf1"},
		{[](Asm &a) { a.vitof(4, 12, 3, 1); }, 0x4b83093du, Op::VITOF4, "vitof4.xy $vf3, $vf1"},
		{[](Asm &a) { a.vitof(12, 2, 3, 1); }, 0x4a43093eu, Op::VITOF12, "vitof12.z $vf3, $vf1"},
		{[](Asm &a) { a.vitof(15, 1, 3, 1); }, 0x4a23093fu, Op::VITOF15, "vitof15.w $vf3, $vf1"},
		{[](Asm &a) { a.vftoi(0, 15, 3, 1); }, 0x4be3097cu, Op::VFTOI0, "vftoi0.xyzw $vf3, $vf1"},
		{[](Asm &a) { a.vftoi(4, 9, 3, 1); }, 0x4b23097du, Op::VFTOI4, "vftoi4.xw $vf3, $vf1"},
		{[](Asm &a) { a.vftoi(12, 6, 3, 1); }, 0x4ac3097eu, Op::VFTOI12, "vftoi12.yz $vf3, $vf1"},
		{[](Asm &a) { a.vftoi(15, 15, 3, 1); }, 0x4be3097fu, Op::VFTOI15, "vftoi15.xyzw $vf3, $vf1"},
		{[](Asm &a) { a.vclipw(1, 2); }, 0x4bc209ffu, Op::VCLIPw, "vclipw.xyz $vf1, $vf2w"},
		{[](Asm &a) { a.vclipw(31, 0); }, 0x4bc0f9ffu, Op::VCLIPw, "vclipw.xyz $vf31, $vf0w"},
		{[](Asm &a) { a.lqc2(1, 16, 8); }, 0xd9010010u, Op::LQC2, "lqc2 $vf1, 16($8)"},
		{[](Asm &a) { a.sqc2(1, -16, 8); }, 0xf901fff0u, Op::SQC2, "sqc2 $vf1, -16($8)"},
		{[](Asm &a) { a.viadd(17, 18, 31); }, 0x4a1f9470u, Op::VIADD, "viadd $vi17, $vi18, $vi31"},
	};
	for (const Row &r : rows) {
		Asm a(0x00100000u);
		r.emit(a);
		const std::vector<std::uint32_t> w = a.finish();
		REQUIRE(w.size() == 1u);
		CHECK_MSG(w[0] == r.gas, r.source << ": " << t::hex(w[0]) << ", the assembler writes " << t::hex(r.gas));
		CHECK_MSG(rc::decode(w[0]) == r.op, r.source << " decodes as " << rc::name(rc::decode(w[0])));
	}
	// The branches: the assembler wrote 0x49000007, 0x49010005, 0x49020003 and 0x49030001 for
	// bc2f, bc2t, bc2fl and bc2tl at 0x78, 0x80, 0x88 and 0x90 to 0x98; here the label follows
	// the four, so the offsets are 3 to 0.
	Asm b(0x00100000u);
	b.bc2f("t");
	b.bc2t("t");
	b.bc2fl("t");
	b.bc2tl("t");
	b.label("t");
	const std::vector<std::uint32_t> bw = b.finish();
	const std::uint32_t gas_b[4] = {0x49000003u, 0x49010002u, 0x49020001u, 0x49030000u};
	const Op ops_b[4] = {Op::BC2F, Op::BC2T, Op::BC2FL, Op::BC2TL};
	for (int k = 0; k < 4; ++k) {
		CHECK_EQ(bw[k], gas_b[k]);
		CHECK(rc::decode(bw[k]) == ops_b[k]);
	}
	// VIADDI prints its imm5 signed, as ARMSX2 computes it (VUops.cpp:1085-1086).
	CHECK_EQ(rc::disasm(rc::Insn(0, 0x4a011432u)), std::string("viaddi vi1, vi2, -16"));
	CHECK_EQ(rc::disasm(rc::Insn(0, 0x4a0113f2u)), std::string("viaddi vi1, vi2, 15"));
}

// Round trip through our test assembler: every encoder used by the e2e programs produces a word
// that decodes to the intended instruction with the intended operand fields.
RC_TEST(decoder, assembler_round_trip)
{
	using namespace mipsasm;
	std::mt19937 rng(777);
	int n = 0;
	for (int k = 0; k < 200; ++k) {
		const unsigned d = rng() & 31u, s = rng() & 31u, tt = rng() & 31u, sa = rng() & 31u;
		const int imm = static_cast<int>(static_cast<std::int16_t>(rng() & 0xFFFFu));
		Asm a(0x00100000u);
		struct Want {
			Op op;
			int rd, rs, rt, sa, imm;  // -1: not checked
		};
		std::vector<Want> want;
		auto r3 = [&](void (Asm::*f)(unsigned, unsigned, unsigned), Op op) {
			(a.*f)(d, s, tt);
			want.push_back({op, int(d), int(s), int(tt), -1, -1});
		};
		auto sh = [&](void (Asm::*f)(unsigned, unsigned, unsigned), Op op) {
			(a.*f)(d, tt, sa);
			want.push_back({op, int(d), -1, int(tt), int(sa), -1});
		};
		auto shv = [&](void (Asm::*f)(unsigned, unsigned, unsigned), Op op) {
			(a.*f)(d, tt, s);
			want.push_back({op, int(d), int(s), int(tt), -1, -1});
		};
		auto im = [&](void (Asm::*f)(unsigned, unsigned, int), Op op) {
			(a.*f)(tt, s, imm);
			want.push_back({op, -1, int(s), int(tt), -1, imm});
		};
		auto mem = [&](void (Asm::*f)(unsigned, int, unsigned), Op op) {
			(a.*f)(tt, imm, s);
			want.push_back({op, -1, int(s), int(tt), -1, imm});
		};
		r3(&Asm::addu, Op::ADDU); r3(&Asm::add, Op::ADD); r3(&Asm::subu, Op::SUBU); r3(&Asm::sub, Op::SUB);
		r3(&Asm::and_, Op::AND); r3(&Asm::or_, Op::OR); r3(&Asm::xor_, Op::XOR); r3(&Asm::nor, Op::NOR);
		r3(&Asm::slt, Op::SLT); r3(&Asm::sltu, Op::SLTU); r3(&Asm::dadd, Op::DADD); r3(&Asm::daddu, Op::DADDU);
		r3(&Asm::dsub, Op::DSUB); r3(&Asm::dsubu, Op::DSUBU); r3(&Asm::movz, Op::MOVZ); r3(&Asm::movn, Op::MOVN);
		r3(&Asm::mult, Op::MULT); r3(&Asm::multu, Op::MULTU); r3(&Asm::madd, Op::MADD); r3(&Asm::maddu, Op::MADDU);
		r3(&Asm::mult1, Op::MULT1); r3(&Asm::multu1, Op::MULTU1); r3(&Asm::madd1, Op::MADD1); r3(&Asm::maddu1, Op::MADDU1);
		sh(&Asm::sll, Op::SLL); sh(&Asm::srl, Op::SRL); sh(&Asm::sra, Op::SRA); sh(&Asm::dsll, Op::DSLL);
		sh(&Asm::dsrl, Op::DSRL); sh(&Asm::dsra, Op::DSRA); sh(&Asm::dsll32, Op::DSLL32); sh(&Asm::dsrl32, Op::DSRL32);
		sh(&Asm::dsra32, Op::DSRA32);
		shv(&Asm::sllv, Op::SLLV); shv(&Asm::srlv, Op::SRLV); shv(&Asm::srav, Op::SRAV); shv(&Asm::dsllv, Op::DSLLV);
		shv(&Asm::dsrlv, Op::DSRLV); shv(&Asm::dsrav, Op::DSRAV);
		im(&Asm::addiu, Op::ADDIU); im(&Asm::addi, Op::ADDI); im(&Asm::daddiu, Op::DADDIU); im(&Asm::daddi, Op::DADDI);
		im(&Asm::slti, Op::SLTI); im(&Asm::sltiu, Op::SLTIU);
		mem(&Asm::lb, Op::LB); mem(&Asm::lbu, Op::LBU); mem(&Asm::lh, Op::LH); mem(&Asm::lhu, Op::LHU);
		mem(&Asm::lw, Op::LW); mem(&Asm::lwu, Op::LWU); mem(&Asm::ld, Op::LD); mem(&Asm::lq, Op::LQ);
		mem(&Asm::lwl, Op::LWL); mem(&Asm::lwr, Op::LWR); mem(&Asm::ldl, Op::LDL); mem(&Asm::ldr, Op::LDR);
		mem(&Asm::sb, Op::SB); mem(&Asm::sh, Op::SH); mem(&Asm::sw, Op::SW); mem(&Asm::sd, Op::SD);
		mem(&Asm::sq, Op::SQ); mem(&Asm::swl, Op::SWL); mem(&Asm::swr, Op::SWR); mem(&Asm::sdl, Op::SDL);
		mem(&Asm::sdr, Op::SDR); mem(&Asm::lwc1, Op::LWC1); mem(&Asm::swc1, Op::SWC1);
		const std::vector<std::uint32_t> words = a.finish();
		REQUIRE(words.size() == want.size());
		for (std::size_t i = 0; i < words.size(); ++i) {
			const rc::Insn in(0x00100000u + 4u * static_cast<std::uint32_t>(i), words[i]);
			const Want &w = want[i];
			CHECK_MSG(in.op == w.op, t::hex(words[i]) << " is " << rc::name(in.op) << ", want " << rc::name(w.op));
			if (w.rd >= 0) CHECK_EQ(int(in.rd()), w.rd);
			if (w.rs >= 0) CHECK_EQ(int(in.rs()), w.rs);
			if (w.rt >= 0) CHECK_EQ(int(in.rt()), w.rt);
			if (w.sa >= 0) CHECK_EQ(int(in.sa()), w.sa);
			if (w.imm != -1) CHECK_EQ(in.simm(), w.imm);
			++n;
		}
	}
	CHECK(n > 10000);
}
