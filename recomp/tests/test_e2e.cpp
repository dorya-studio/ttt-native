// SPDX-License-Identifier: GPL-3.0-or-later
//
// End-to-end tests: small programs written with our own assembler (support/mips_asm.h) are
// translated, compiled with the fixed module flags, loaded into the tiny runner and checked
// register by register. Expected values follow the ARMSX2 interpreter (cited per
// test); every one is computed by hand in the comments. `rc_tests e2e --ubsan` (ctest
// rc_e2e_ubsan) builds every module again with module_flags.txt's "ubsan" line, in folders
// suffixed _ubsan; a UBSan trap is a SIGILL (SIGTRAP on aarch64) in the test process, so the run
// fails there. rc_cross compiles the modules this group wrote (its list e2e.modules) for both
// Linux triples (tests/cross/test_cross.cpp).
#include <cstdio>
#include <cstring>
#include <vector>

#include "support/mips_asm.h"
#include "support/pipeline.h"
#include "support/test.h"

using namespace mipsasm;

namespace {

constexpr std::uint32_t kText = 0x00100000u;
constexpr std::uint32_t kData = 0x00200000u;

struct Prog {
	Asm a{kText};
	std::vector<std::uint8_t> data;   // loaded RW at kData
	std::uint32_t data_memsz = 0;
	std::vector<std::uint8_t> elf() const
	{
		std::vector<ElfSeg> segs{ElfSeg{kText, to_bytes(a.finish()), 0, 5}};
		if (!data.empty() || data_memsz)
			segs.push_back(ElfSeg{kData, data, data_memsz, 6});
		return make_elf(kText, segs);
	}
};

// Build and run; a failure to build or load is reported and returns false.
bool go(const char *name, const Prog &p, rcpipe::Run &r, RcRunConfig cfg = RcRunConfig{},
        rc::TranslateOptions opt = rc::TranslateOptions{}, rcpipe::Build *keep = nullptr, std::uint32_t peek = 0,
        std::uint32_t peek_len = 0, const std::string &cflags = "")
{
	rcpipe::Build local;
	rcpipe::Build &b = keep ? *keep : local;
	if (!rcpipe::build(name, p.elf(), opt, b, cflags)) {
		t::fail(__FILE__, __LINE__, std::string(name) + ": " + b.log);
		return false;
	}
	if (!rcpipe::run(b, cfg, r, peek, peek_len)) {
		t::fail(__FILE__, __LINE__, std::string(name) + ": " + r.error);
		return false;
	}
	return true;
}

// The learn-and-rebuild loop: rebuild with each missed target as an extra
// entry until a run ends without a miss. Returns the number of rebuilds, or -1 on failure.
int go_learn(const char *name, const Prog &p, rcpipe::Run &r, RcRunConfig cfg = RcRunConfig{})
{
	rc::TranslateOptions opt;
	for (int rounds = 0; rounds <= 8; ++rounds) {
		if (!go(name, p, r, cfg, opt))
			return -1;
		if (r.res.reason != RC_RUN_MISS)
			return rounds;
		opt.analyze.extra_entries.push_back(r.res.miss_target);
	}
	return -1;
}

std::uint64_t reg(const rcpipe::Run &r, unsigned n) { return r.ctx.gpr[n].lo; }

// Saves $ra in s7 so the program can end with "move ra, s7; jr ra; nop".
void prologue(Asm &a) { a.move(s7, ra); }
void epilogue(Asm &a)
{
	a.move(ra, s7);
	a.jr(ra);
	a.nop();
}

}  // namespace

// ALU, 32-bit results sign-extended (R5900OpcodeImpl.cpp:288-379, 456-459).
RC_TEST(e2e, alu32)
{
	Prog p;
	Asm &a = p.a;
	a.li(t0, 0x7FFFFFFFu);
	a.addiu(t1, t0, 1);          // 0x80000000 -> FFFFFFFF80000000
	a.addu(t2, t0, t0);          // 0xFFFFFFFE -> FFFFFFFFFFFFFFFE
	a.subu(t3, zero, t0);        // 0x80000001 -> FFFFFFFF80000001
	a.li(t4, 0xF0F0F0F0u);       // lui sign-extends: FFFFFFFFF0F0F0F0
	a.andi(t5, t4, 0xFFFF);      // F0F0 (zero-extended immediate)
	a.ori(t6, zero, 0x8000);     // 8000
	a.xori(t7, t4, 0xFFFF);      // FFFFFFFFF0F00F0F
	a.nor(s0, t4, zero);         // 000000000F0F0F0F
	a.slt(s1, t4, zero);         // negative < 0 -> 1
	a.sltu(s2, t4, zero);        // 0
	a.slti(s3, t0, -1);          // 0x7FFFFFFF < -1 -> 0
	a.sltiu(s4, zero, -1);       // 0 < FFFF...FFFF (unsigned) -> 1
	a.lui(s5, 0x8000);           // FFFFFFFF80000000
	a.and_(s6, t4, t0);          // 70F0F0F0
	a.or_(t8, t1, t6);           // FFFFFFFF80008000
	a.xor_(t9, t1, t1);          // 0
	a.jr(ra);
	a.nop();
	rcpipe::Run r;
	REQUIRE(go("alu32", p, r));
	CHECK_EQ(r.res.reason, RC_RUN_RETURN);
	CHECK_EQ(reg(r, t1), 0xFFFFFFFF80000000ull);
	CHECK_EQ(reg(r, t2), 0xFFFFFFFFFFFFFFFEull);
	CHECK_EQ(reg(r, t3), 0xFFFFFFFF80000001ull);
	CHECK_EQ(reg(r, t4), 0xFFFFFFFFF0F0F0F0ull);
	CHECK_EQ(reg(r, t5), 0xF0F0ull);
	CHECK_EQ(reg(r, t6), 0x8000ull);
	CHECK_EQ(reg(r, t7), 0xFFFFFFFFF0F00F0Full);
	CHECK_EQ(reg(r, s0), 0x000000000F0F0F0Full);
	CHECK_EQ(reg(r, s1), 1u);
	CHECK_EQ(reg(r, s2), 0u);
	CHECK_EQ(reg(r, s3), 0u);
	CHECK_EQ(reg(r, s4), 1u);
	CHECK_EQ(reg(r, s5), 0xFFFFFFFF80000000ull);
	CHECK_EQ(reg(r, s6), 0x70F0F0F0ull);
	CHECK_EQ(reg(r, t8), 0xFFFFFFFF80008000ull);
	CHECK_EQ(reg(r, t9), 0u);
}

// 64-bit ALU, shifts and conditional moves; 64-bit ops keep bits 64-127 of the GPR.
RC_TEST(e2e, alu64)
{
	Prog p;
	Asm &a = p.a;
	p.data = {0x22, 0x22, 0x22, 0x22, 0x11, 0x11, 0x11, 0x11, 0x44, 0x44, 0x44, 0x44, 0x33, 0x33, 0x33, 0x33};
	p.data_memsz = 64;
	a.li(a0, kData);
	a.lq(t0, 0, a0);             // t0 = 3333333344444444:1111111122222222
	a.daddiu(t0, t0, 1);         // lo + 1; hi untouched
	a.lui(t1, 0x8000);           // FFFFFFFF80000000
	a.dsll32(t2, t1, 0);         // 8000000000000000
	a.dsra(t3, t2, 4);           // F800000000000000
	a.dsrl(t4, t2, 4);           // 0800000000000000
	a.dsra32(t5, t2, 31);        // FFFFFFFFFFFFFFFF
	a.dsrl32(t6, t2, 31);        // 1
	a.addiu(t7, zero, 70);
	a.addiu(s1, zero, 1);
	a.dsllv(s0, s1, t7);         // 1 << (70 & 63) = 0x40
	a.daddu(s2, t2, t2);         // wraps to 0
	a.dsubu(s3, zero, s1);       // FFFFFFFFFFFFFFFF
	a.movz(s4, s1, zero);        // zero == 0 -> s4 = 1
	a.movn(s5, s1, zero);        // not moved -> 0
	a.movn(s6, s1, s1);          // moved -> 1
	a.sq(t0, 16, a0);            // store all 128 bits
	a.ld(t8, 24, a0);            // the upper half: 3333333344444444
	a.dsra(t9, t1, 0);           // FFFFFFFF80000000 (sa = 0)
	a.jr(ra);
	a.nop();
	rcpipe::Run r;
	REQUIRE(go("alu64", p, r));
	CHECK_EQ(r.res.reason, RC_RUN_RETURN);
	CHECK_EQ(r.ctx.gpr[t0].lo, 0x1111111122222223ull);
	CHECK_EQ(r.ctx.gpr[t0].hi, 0x3333333344444444ull);
	CHECK_EQ(reg(r, t2), 0x8000000000000000ull);
	CHECK_EQ(reg(r, t3), 0xF800000000000000ull);
	CHECK_EQ(reg(r, t4), 0x0800000000000000ull);
	CHECK_EQ(reg(r, t5), 0xFFFFFFFFFFFFFFFFull);
	CHECK_EQ(reg(r, t6), 1u);
	CHECK_EQ(reg(r, s0), 0x40u);
	CHECK_EQ(reg(r, s2), 0u);
	CHECK_EQ(reg(r, s3), 0xFFFFFFFFFFFFFFFFull);
	CHECK_EQ(reg(r, s4), 1u);
	CHECK_EQ(reg(r, s5), 0u);
	CHECK_EQ(reg(r, s6), 1u);
	CHECK_EQ(reg(r, t8), 0x3333333344444444ull);
	CHECK_EQ(reg(r, t9), 0xFFFFFFFF80000000ull);
}

// 32-bit shifts sign-extend their result, SRL included; variable shifts mask to 5 bits
// (R5900OpcodeImpl.cpp:480-499). A write to $zero is dropped.
RC_TEST(e2e, shifts32)
{
	Prog p;
	Asm &a = p.a;
	a.li(t0, 0x80000001u);
	a.sll(t1, t0, 1);            // 2
	a.srl(t2, t0, 0);            // FFFFFFFF80000001
	a.srl(t3, t0, 1);            // 40000000
	a.sra(t4, t0, 1);            // FFFFFFFFC0000000
	a.addiu(t5, zero, 33);
	a.sllv(t6, t0, t5);          // shift 1 -> 2
	a.srav(t7, t0, t5);          // FFFFFFFFC0000000
	a.srlv(s0, t0, t5);          // 40000000
	a.sll(zero, t0, 3);          // dropped
	a.lui(t8, 0x4000);
	a.sll(t8, t8, 1);            // 0x80000000 -> FFFFFFFF80000000
	a.jr(ra);
	a.nop();
	rcpipe::Run r;
	REQUIRE(go("shifts32", p, r));
	CHECK_EQ(reg(r, t1), 2u);
	CHECK_EQ(reg(r, t2), 0xFFFFFFFF80000001ull);
	CHECK_EQ(reg(r, t3), 0x40000000ull);
	CHECK_EQ(reg(r, t4), 0xFFFFFFFFC0000000ull);
	CHECK_EQ(reg(r, t6), 2u);
	CHECK_EQ(reg(r, t7), 0xFFFFFFFFC0000000ull);
	CHECK_EQ(reg(r, s0), 0x40000000ull);
	CHECK_EQ(reg(r, zero), 0u);
	CHECK_EQ(reg(r, t8), 0xFFFFFFFF80000000ull);
}

// MULT/DIV with HI/LO, the EE's rd write, the divide edge cases, MADD and pipe 1
// (R5900OpcodeImpl.cpp:386-450, MMI.cpp:18-128).
RC_TEST(e2e, multdiv)
{
	Prog p;
	Asm &a = p.a;
	a.li(t0, 0x7FFFFFFFu);
	a.addiu(t1, zero, 2);
	a.mult(t2, t0, t1);          // 0xFFFFFFFE: LO = -2 (sign-extended), HI = 0, t2 = LO
	a.mfhi(t3);
	a.mflo(t4);
	a.addiu(t5, zero, -3);
	a.multu(zero, t5, t1);       // 0x1FFFFFFFA: LO = sx(0xFFFFFFFA), HI = 1
	a.mfhi(t6);
	a.mflo(t7);
	a.lui(s0, 0x8000);
	a.addiu(s1, zero, -1);
	a.div(s0, s1);               // 0x80000000 / -1: LO = 0x80000000, HI = 0
	a.mflo(s2);
	a.mfhi(s3);
	a.div(t1, zero);             // 2 / 0: LO = -1, HI = 2
	a.mflo(s4);
	a.mfhi(s5);
	a.div(t5, zero);             // -3 / 0: LO = 1, HI = -3
	a.mflo(s6);
	a.mfhi(fp);
	a.divu(t5, t1);              // 0xFFFFFFFD / 2 = 0x7FFFFFFE rem 1
	a.mflo(t8);
	a.mfhi(t9);
	a.addiu(a0, zero, 10);
	a.addiu(a1, zero, -7);
	a.div1(a0, a1);              // pipe 1: 10 / -7 = -1 rem 3
	a.mflo1(v0);
	a.mfhi1(v1);
	a.mult1(a2, a0, a1);         // -70: LO1 = -70, HI1 = -1, a2 = -70
	a.mtlo(zero);
	a.mthi(zero);
	a.madd(a3, a0, a1);          // acc 0 + -70
	a.madd(a3, a0, a0);          // -70 + 100 = 30: LO = 30, HI = 0
	a.jr(ra);
	a.nop();
	rcpipe::Run r;
	REQUIRE(go("multdiv", p, r));
	CHECK_EQ(reg(r, t2), 0xFFFFFFFFFFFFFFFEull);
	CHECK_EQ(reg(r, t3), 0u);
	CHECK_EQ(reg(r, t4), 0xFFFFFFFFFFFFFFFEull);
	CHECK_EQ(reg(r, t6), 1u);
	CHECK_EQ(reg(r, t7), 0xFFFFFFFFFFFFFFFAull);
	CHECK_EQ(reg(r, s2), 0xFFFFFFFF80000000ull);
	CHECK_EQ(reg(r, s3), 0u);
	CHECK_EQ(reg(r, s4), 0xFFFFFFFFFFFFFFFFull);
	CHECK_EQ(reg(r, s5), 2u);
	CHECK_EQ(reg(r, s6), 1u);
	CHECK_EQ(reg(r, fp), 0xFFFFFFFFFFFFFFFDull);
	CHECK_EQ(reg(r, t8), 0x7FFFFFFEull);
	CHECK_EQ(reg(r, t9), 1u);
	CHECK_EQ(reg(r, v0), 0xFFFFFFFFFFFFFFFFull);
	CHECK_EQ(reg(r, v1), 3u);
	CHECK_EQ(reg(r, a2), 0xFFFFFFFFFFFFFFBAull);
	CHECK_EQ(r.ctx.lo.hi, 0xFFFFFFFFFFFFFFBAull);
	CHECK_EQ(r.ctx.hi.hi, 0xFFFFFFFFFFFFFFFFull);
	CHECK_EQ(reg(r, a3), 30u);
	CHECK_EQ(r.ctx.lo.lo, 30u);
	CHECK_EQ(r.ctx.hi.lo, 0u);
}

// Loads and stores, the unaligned pairs and LQ/SQ alignment (R5900OpcodeImpl.cpp:526-888).
RC_TEST(e2e, memory)
{
	Prog p;
	Asm &a = p.a;
	for (int i = 0; i < 32; ++i)
		p.data.push_back(static_cast<std::uint8_t>(0x80 + i));
	p.data_memsz = 96;
	a.li(a0, kData);
	a.lb(t0, 0, a0);             // FFFFFFFFFFFFFF80
	a.lbu(t1, 1, a0);            // 81
	a.lh(t2, 2, a0);             // FFFFFFFFFFFF8382
	a.lhu(t3, 2, a0);            // 8382
	a.lw(t4, 4, a0);             // FFFFFFFF87868584
	a.lwu(t5, 4, a0);            // 87868584
	a.ld(t6, 8, a0);             // 8F8E8D8C8B8A8988
	a.move(t7, zero);
	a.lwr(t7, 1, a0);            // unaligned word at +1, little-endian pair
	a.lwl(t7, 4, a0);            // -> FFFFFFFF84838281
	a.move(s0, zero);
	a.ldr(s0, 3, a0);            // unaligned doubleword at +3
	a.ldl(s0, 10, a0);           // -> 8A89888786858483
	a.li(s1, 0x11223344u);
	a.sb(s1, 32, a0);
	a.sh(s1, 34, a0);
	a.sw(s1, 36, a0);
	a.sd(t6, 40, a0);
	a.swr(s1, 49, a0);           // unaligned word at +49
	a.swl(s1, 52, a0);
	a.sdr(t6, 57, a0);           // unaligned doubleword at +57
	a.sdl(t6, 64, a0);
	a.lq(s2, 7, a0);             // aligned down to +0
	a.sq(s2, 83, a0);            // aligned down to +80
	a.lw(zero, 0, a0);           // the access happens, $zero stays 0
	a.jr(ra);
	a.nop();
	rcpipe::Run r;
	REQUIRE(go("memory", p, r, RcRunConfig{}, rc::TranslateOptions{}, nullptr, kData, 96));
	CHECK_EQ(reg(r, t0), 0xFFFFFFFFFFFFFF80ull);
	CHECK_EQ(reg(r, t1), 0x81u);
	CHECK_EQ(reg(r, t2), 0xFFFFFFFFFFFF8382ull);
	CHECK_EQ(reg(r, t3), 0x8382u);
	CHECK_EQ(reg(r, t4), 0xFFFFFFFF87868584ull);
	CHECK_EQ(reg(r, t5), 0x87868584ull);
	CHECK_EQ(reg(r, t6), 0x8F8E8D8C8B8A8988ull);
	CHECK_EQ(reg(r, t7), 0xFFFFFFFF84838281ull);
	CHECK_EQ(reg(r, s0), 0x8A89888786858483ull);
	CHECK_EQ(r.ctx.gpr[s2].lo, 0x8786858483828180ull);
	CHECK_EQ(r.ctx.gpr[s2].hi, 0x8F8E8D8C8B8A8988ull);
	CHECK_EQ(reg(r, zero), 0u);
	const std::uint8_t *m = r.ram.data();
	const std::uint8_t want32[] = {0x44, 0x00, 0x44, 0x33, 0x44, 0x33, 0x22, 0x11,
	                               0x88, 0x89, 0x8A, 0x8B, 0x8C, 0x8D, 0x8E, 0x8F};
	CHECK(std::memcmp(m + 32, want32, sizeof want32) == 0);
	const std::uint8_t want49[] = {0x44, 0x33, 0x22, 0x11};
	CHECK(std::memcmp(m + 49, want49, 4) == 0);
	CHECK_EQ(m[48], 0u);
	CHECK_EQ(m[53], 0u);
	const std::uint8_t want57[] = {0x88, 0x89, 0x8A, 0x8B, 0x8C, 0x8D, 0x8E, 0x8F};
	CHECK(std::memcmp(m + 57, want57, 8) == 0);
	CHECK_EQ(m[56], 0u);
	CHECK(std::memcmp(m + 80, m + 0, 16) == 0);
}

// Delay slots and likely branches (Interpreter.cpp:358-466): the condition is read before the
// slot, a likely branch skips its slot when not taken, BxxAL links even when not taken, and
// comparisons are 64-bit.
RC_TEST(e2e, branches)
{
	Prog p;
	Asm &a = p.a;
	prologue(a);
	a.addiu(t0, zero, 1);
	a.beq(t0, zero, "l1");       // not taken: t0 is 1 when the branch reads it
	a.addiu(t0, zero, 0);        // slot runs anyway
	a.addiu(t1, zero, 5);
	a.label("l1");
	a.b("l2");
	a.addiu(t2, zero, 7);        // slot of a taken branch runs
	a.addiu(t2, zero, 99);       // skipped
	a.label("l2");
	a.addiu(t4, zero, 1);
	a.beql(t4, zero, "l3");      // likely, not taken: slot skipped
	a.addiu(t3, zero, 9);
	a.label("l3");
	a.bnel(t4, zero, "l4");      // likely, taken: slot runs
	a.addiu(t3, t3, 4);
	a.addiu(t3, t3, 100);        // skipped
	a.label("l4");
	a.addiu(t5, zero, 5);
	a.label("bltzal_at");
	a.bltzal(t5, "never");       // not taken, links anyway
	a.nop();
	a.move(s0, ra);
	a.bgezal(t5, "func");        // taken: a call
	a.nop();
	a.addiu(t6, zero, 1);
	a.dsll32(t6, t6, 0);         // 0x0000000100000000: low word 0
	a.bgtz(t6, "l5");            // 64-bit compare: taken
	a.nop();
	a.addiu(s2, zero, 1);        // skipped
	a.label("l5");
	a.dsubu(t7, zero, t6);       // 0xFFFFFFFF00000000: negative
	a.blez(t7, "l6");
	a.nop();
	a.addiu(s3, zero, 1);        // skipped
	a.label("l6");
	a.addiu(s4, zero, 0);        // a counted loop
	a.addiu(s5, zero, 10);
	a.label("loop");
	a.addiu(s4, s4, 3);
	a.addiu(s5, s5, -1);
	a.bne(s5, zero, "loop");
	a.nop();
	a.addiu(s6, zero, 0);        // the old-compiler shape: the body's first step in a BNEL slot
	a.addiu(t8, zero, 4);
	a.label("loop2");
	a.bnel(t8, zero, "loop2");
	a.addiu(t8, t8, -1);
	epilogue(a);
	a.label("func");
	a.addiu(s1, zero, 0x55);
	a.jr(ra);
	a.nop();
	a.label("never");
	a.brk();
	rcpipe::Run r;
	REQUIRE(go("branches", p, r));
	CHECK_EQ(r.res.reason, RC_RUN_RETURN);
	CHECK_EQ(reg(r, t0), 0u);
	CHECK_EQ(reg(r, t1), 5u);
	CHECK_EQ(reg(r, t2), 7u);
	CHECK_EQ(reg(r, t3), 4u);
	CHECK_EQ(reg(r, s0), p.a.addr("bltzal_at") + 8);
	CHECK_EQ(reg(r, s1), 0x55u);
	CHECK_EQ(reg(r, s2), 0u);
	CHECK_EQ(reg(r, s3), 0u);
	CHECK_EQ(reg(r, s4), 30u);
	CHECK_EQ(reg(r, t8), 0u);
}

// BLTZAL/BGEZAL(L) with rs = $ra test the old $ra and link even when not taken: 24 console rows
// of ARMSX2's first-party capture, kept in e2e_branch_rows.inc (third-party test data, see its
// header; the public snapshot leaves it out and the test then skips). ARMSX2's interpreter
// links first and tests the link, so it differs on 12 of these rows.
RC_TEST(e2e, link_branch_old_ra)
{
	struct Row {
		int op;  // 0 bltzal, 1 bgezal, 2 bltzall, 3 bgezall
		std::uint64_t ra;
		bool taken, delay_ran;
	};
#if __has_include("e2e_branch_rows.inc")
	const Row rows[] = {
#include "e2e_branch_rows.inc"
	};
#else
	std::printf("e2e.link_branch_old_ra: skipped (e2e_branch_rows.inc is not in this tree)\n");
	const Row rows[] = {{0, 0, false, false}};
	return;
#endif
	const unsigned n = sizeof rows / sizeof rows[0];
	Prog p;
	Asm &a = p.a;
	p.data_memsz = 16 * n;
	prologue(a);
	a.li(t9, kData);
	for (unsigned k = 0; k < n; ++k) {
		const std::string at = "at_" + std::to_string(k), tk = "tk_" + std::to_string(k),
		                  rec = "rec_" + std::to_string(k);
		const std::uint64_t v = rows[k].ra;
		a.lui(ra, static_cast<std::uint32_t>(v >> 48));  // $ra = v, 16 bits at a time
		a.ori(ra, ra, static_cast<std::uint32_t>(v >> 32) & 0xFFFFu);
		a.dsll(ra, ra, 16);
		a.ori(ra, ra, static_cast<std::uint32_t>(v >> 16) & 0xFFFFu);
		a.dsll(ra, ra, 16);
		a.ori(ra, ra, static_cast<std::uint32_t>(v) & 0xFFFFu);
		a.move(s1, zero);
		a.move(s2, zero);
		a.label(at);
		switch (rows[k].op) {
		case 0: a.bltzal(ra, tk); break;
		case 1: a.bgezal(ra, tk); break;
		case 2: a.bltzall(ra, tk); break;
		default: a.bgezall(ra, tk); break;
		}
		a.addiu(s1, zero, 1);    // the delay slot
		a.b(rec);                // not taken
		a.nop();
		a.label(tk);             // taken: a call that never returns; the next rows run inside it
		a.addiu(s2, zero, 1);
		a.label(rec);
		a.sw(s1, static_cast<int>(16 * k), t9);
		a.sw(s2, static_cast<int>(16 * k + 4), t9);
		a.sd(ra, static_cast<int>(16 * k + 8), t9);
	}
	epilogue(a);
	rcpipe::Run r;
	REQUIRE(go("link_branch_old_ra", p, r, RcRunConfig{}, rc::TranslateOptions{}, nullptr, kData, 16 * n));
	CHECK_EQ(r.res.reason, RC_RUN_RETURN);
	REQUIRE(r.ram.size() == 16u * n);
	for (unsigned k = 0; k < n; ++k) {
		std::uint32_t ran, taken;
		std::uint64_t link;
		std::memcpy(&ran, &r.ram[16 * k], 4);
		std::memcpy(&taken, &r.ram[16 * k + 4], 4);
		std::memcpy(&link, &r.ram[16 * k + 8], 8);
		const std::string row = "row " + std::to_string(k);
		CHECK_MSG(taken == (rows[k].taken ? 1u : 0u), row + " taken");
		CHECK_MSG(ran == (rows[k].delay_ran ? 1u : 0u), row + " delay slot");
		CHECK_MSG(link == p.a.addr("at_" + std::to_string(k)) + 8, row + " link");
	}
}

// Calls: deep recursion past RC_MAX_DEPTH (the depth limit unwinds and resumes), JALR with
// $ra and with another link register, the target read before the delay slot changes it.
RC_TEST(e2e, calls)
{
	Prog p;
	Asm &a = p.a;
	prologue(a);
	a.addiu(a0, zero, 300);
	a.jal("sum");
	a.nop();
	a.move(s0, v0);
	a.la(t9, "f1");
	a.jalr(ra, t9);
	a.addiu(t9, zero, 0);        // the slot clobbers t9; the call still goes to f1
	a.la(t9, "f2");
	a.jalr(t8, t9);              // link in t8; f2 returns with jr t8
	a.nop();
	epilogue(a);
	// sum(n) = n + sum(n - 1), sum(0) = 0, with a real stack frame
	a.label("sum");
	a.addiu(sp, sp, -16);
	a.sd(ra, 0, sp);
	a.sd(a0, 8, sp);
	a.beq(a0, zero, "sum_base");
	a.move(v0, zero);
	a.addiu(a0, a0, -1);
	a.jal("sum");
	a.nop();
	a.ld(a0, 8, sp);
	a.addu(v0, v0, a0);
	a.label("sum_base");
	a.ld(ra, 0, sp);
	a.jr(ra);
	a.addiu(sp, sp, 16);
	a.label("f1");
	a.addiu(s1, s1, 1);
	a.jr(ra);
	a.nop();
	a.label("f2");
	a.addiu(s2, zero, 0x22);
	a.jr(t8);
	a.nop();
	rcpipe::Run r;
	// f1 and f2 are reached only through JALR (address constants are layer L2, N4): two
	// rounds of learn-and-rebuild find them.
	CHECK_EQ(go_learn("calls", p, r), 2);
	CHECK_EQ(r.res.reason, RC_RUN_RETURN);
	CHECK_EQ(reg(r, s0), 45150u);  // 300 * 301 / 2
	CHECK_EQ(reg(r, s1), 1u);
	CHECK_EQ(reg(r, s2), 0x22u);
	CHECK_EQ(reg(r, sp), 0x01FF0000u);
	CHECK(r.res.dispatches > 1);   // the depth limit returned to the dispatcher at least once
}

// Code across three 16 KiB units: a branch in a window's last word (its delay slot is in the
// next unit), fall-through into the next unit, a backward cross-unit branch and a call.
RC_TEST(e2e, cross_unit)
{
	Prog p;
	Asm &a = p.a;
	prologue(a);
	a.jal("fb");                 // window 1
	a.nop();
	a.j("fall");                 // window 0, near its end
	a.nop();
	while (a.pc() < 0x00100100u)
		a.nop();
	a.label("back");             // reached by a backward branch from window 1
	a.addiu(s3, zero, 0x33);
	a.j("w1end");
	a.nop();
	a.label("done");
	epilogue(a);
	while (a.pc() < 0x00103FF0u)
		a.nop();
	a.label("fall");
	a.addiu(s0, s0, 1);
	a.addiu(s0, s0, 2);
	a.addiu(s0, s0, 4);
	a.b("next");                 // at 0x00103FFC: the slot is the first word of window 1
	a.addiu(s0, s0, 8);
	a.addiu(s0, s0, 0x100);      // skipped
	a.label("next");
	a.addiu(s1, zero, 1);
	a.bne(s1, zero, "back");     // backward, into window 0
	a.nop();
	while (a.pc() < 0x00104100u)
		a.nop();
	a.label("fb");
	a.addiu(s2, zero, 0x77);
	a.jr(ra);
	a.nop();
	while (a.pc() < 0x00107FF8u)
		a.nop();
	a.label("w1end");
	a.addiu(s4, s4, 1);
	a.addiu(s4, s4, 1);          // falls through into window 2
	a.addiu(s4, s4, 1);
	a.j("done");
	a.nop();
	rcpipe::Run r;
	rcpipe::Build b;
	REQUIRE(go("cross_unit", p, r, RcRunConfig{}, rc::TranslateOptions{}, &b));
	CHECK_EQ(r.res.reason, RC_RUN_RETURN);
	CHECK_EQ(reg(r, s0), 15u);
	CHECK_EQ(reg(r, s1), 1u);
	CHECK_EQ(reg(r, s2), 0x77u);
	CHECK_EQ(reg(r, s3), 0x33u);
	CHECK_EQ(reg(r, s4), 3u);
	CHECK_EQ(b.tr->prog.units().size(), 3u);
	for (const auto &u : b.tr->prog.units())
		for (std::uint32_t addr : u.second)
			CHECK_EQ(rc::unit_window(addr), u.first);
	CHECK(b.tr->prog.is_entry(0x00104008u));  // "next": entered from window 0
	CHECK(b.tr->prog.is_entry(0x00108000u));  // fall-through into window 2
}

// The miss trap and its feedback round: an indirect jump to code the analysis did not find
// stops with {target, from, kind}; with the target as an extra entry the rebuild runs through.
RC_TEST(e2e, miss_feedback)
{
	Prog p;
	Asm &a = p.a;
	prologue(a);
	a.la(t0, "hidden");
	a.label("jr_at");
	a.jr(t0);
	a.nop();
	a.label("hidden");
	a.addiu(s0, zero, 0x42);
	a.la(t9, "hidden_fn");
	a.label("jalr_at");
	a.jalr(ra, t9);
	a.nop();
	epilogue(a);
	a.label("hidden_fn");
	a.addiu(s1, zero, 0x43);
	a.jr(ra);
	a.nop();

	rc::TranslateOptions opt;
	std::vector<std::uint32_t> learned;
	int rounds = 0;
	rcpipe::Run r;
	for (;;) {
		opt.analyze.extra_entries = learned;
		REQUIRE(go("miss_feedback", p, r, RcRunConfig{}, opt));
		if (r.res.reason != RC_RUN_MISS)
			break;
		if (rounds == 0) {
			CHECK_EQ(r.res.miss_target, p.a.addr("hidden"));
			CHECK_EQ(r.res.miss_from, p.a.addr("jr_at"));
			CHECK_EQ(r.res.miss_kind, RC_XFER_JUMP);
		} else if (rounds == 1) {
			CHECK_EQ(r.res.miss_target, p.a.addr("hidden_fn"));
			CHECK_EQ(r.res.miss_from, p.a.addr("jalr_at"));
			CHECK_EQ(r.res.miss_kind, RC_XFER_CALL);
		}
		learned.push_back(r.res.miss_target);
		REQUIRE(++rounds <= 5);
	}
	CHECK_EQ(rounds, 2);
	CHECK_EQ(r.res.reason, RC_RUN_RETURN);
	CHECK_EQ(reg(r, s0), 0x42u);
	CHECK_EQ(reg(r, s1), 0x43u);
}

// The entry rule at run time: one address "g" is a return point (of
// "jal f"), a call target and an extra entry, and a jump-table word in data names it, so the
// dispatcher reaches it through JR as well. Every way in runs g's own code: s0 counts 3 visits,
// and the entry table holds g once. The continuations are learned misses (extra entries).
RC_TEST(e2e, entry_function_start_shared)
{
	Prog p;
	Asm &a = p.a;
	prologue(a);
	a.la(s6, "after1");
	a.jal("f");                  // returns to g
	a.nop();
	a.label("g");
	a.addiu(s0, s0, 1);
	a.jr(s6);
	a.nop();
	a.label("after1");
	a.la(s6, "after2");
	a.jal("g");                  // g as a called function
	a.nop();
	a.label("after2");
	a.la(s6, "after3");
	a.li(t0, kData);
	a.lw(t1, 0, t0);             // the jump table's only word: g
	a.jr(t1);
	a.nop();
	a.label("after3");
	epilogue(a);
	a.label("f");
	a.addiu(s1, s1, 1);
	a.jr(ra);
	a.nop();
	p.data = to_bytes({a.addr("g")});
	rc::TranslateOptions opt;
	opt.analyze.extra_entries = {a.addr("g"), a.addr("after1"), a.addr("after3")};
	rcpipe::Run r;
	rcpipe::Build b;
	REQUIRE(go("entry_function_start_shared", p, r, RcRunConfig{}, opt, &b));
	CHECK_EQ(r.res.reason, RC_RUN_RETURN);
	CHECK_EQ(reg(r, s0), 3u);
	CHECK_EQ(reg(r, s1), 1u);
	const std::uint32_t g = a.addr("g");
	CHECK_EQ(b.tr->prog.entry_why(g), static_cast<std::uint16_t>(rc::kWhyExtra | rc::kWhyCall | rc::kWhyReturn | rc::kWhyBackward));  // "jal g" lies after g
	std::size_t rows = 0;
	for (const rc::EntryRow &row : b.tr->prog.entry_table())
		rows += row.pc == g;
	CHECK_EQ(rows, 1u);
}

// SYSCALL: the call number in $v1, execution resumes at pc + 4 (GetMemorySize), Exit stops.
RC_TEST(e2e, syscalls)
{
	Prog p;
	Asm &a = p.a;
	a.addiu(v1, zero, 0x7F);     // GetMemorySize
	a.syscall();
	a.move(s0, v0);
	a.addiu(t0, zero, 7);
	a.exit_with(t0);
	a.addiu(s1, zero, 1);        // never reached
	a.jr(ra);
	a.nop();
	rcpipe::Run r;
	REQUIRE(go("syscalls", p, r));
	CHECK_EQ(r.res.reason, RC_RUN_EXIT);
	CHECK_EQ(r.res.exit_code, 7u);
	CHECK_EQ(reg(r, s0), RC_RUN_RAM_SIZE);
	CHECK_EQ(reg(r, s1), 0u);
	CHECK_EQ(r.res.syscalls, 2u);
}

// ADD/ADDI/SUB/DADDI overflow is a fatal diagnostic and leaves rt unwritten
// (R5900OpcodeImpl.cpp:28-64, 288-293); SUB of 0x80000000 follows ARMSX2 (no overflow).
RC_TEST(e2e, overflow)
{
	{
		Prog p;
		Asm &a = p.a;
		a.li(t0, 0x7FFFFFFFu);
		a.addi(t1, t0, -1);          // fine: 0x7FFFFFFE
		a.lui(t2, 0x8000);
		a.sub(t3, zero, t2);         // ARMSX2: no overflow, FFFFFFFF80000000
		a.addiu(t4, zero, 9);
		a.label("ovf_at");
		a.addi(t4, t0, 1);           // overflow: fatal, t4 keeps 9
		a.jr(ra);
		a.nop();
		rcpipe::Run r;
		REQUIRE(go("overflow32", p, r));
		CHECK_EQ(r.res.reason, RC_RUN_FATAL);
		CHECK_EQ(r.res.fatal_code, RC_FATAL_OVERFLOW);
		CHECK_EQ(r.res.fatal_pc, p.a.addr("ovf_at"));
		CHECK_EQ(reg(r, t1), 0x7FFFFFFEu);
		CHECK_EQ(reg(r, t3), 0xFFFFFFFF80000000ull);
		CHECK_EQ(reg(r, t4), 9u);
		// Every executed instruction is charged before the fatal call, the faulting one too:
		// li 16, addi 8, lui 8, sub 8, addiu 8, addi 8.
		CHECK_EQ(r.res.cycles8, 56u);
	}
	{
		Prog p;
		Asm &a = p.a;
		a.daddiu(t0, zero, -1);
		a.dsrl(t0, t0, 1);           // 0x7FFFFFFFFFFFFFFF
		a.label("ovf_at");
		a.daddi(t1, t0, 1);
		a.jr(ra);
		a.nop();
		rcpipe::Run r;
		REQUIRE(go("overflow64", p, r));
		CHECK_EQ(r.res.reason, RC_RUN_FATAL);
		CHECK_EQ(r.res.fatal_code, RC_FATAL_OVERFLOW);
		CHECK_EQ(r.res.fatal_pc, p.a.addr("ovf_at"));
	}
}

// A reserved opcode, also an unassigned MMI, COP1 or COP2 slot, is a "reserved" trap. Since
// translator 0.4.2 every other op is emitted natively (all of COP1, MMI and the 130 VU0-unit
// ops), so no word reaches the "unimplemented" trap any more (its last
// case here, a VDIV, became native in N2b S8); the trap stays for the units still to come.
RC_TEST(e2e, unimplemented_traps)
{
	struct Case {
		const char *name;
		std::uint32_t word;
		std::uint32_t code;
		rc::Unit unit;
	};
	const Case cases[] = {
		{"trap_mmi_reserved", R(0x1C, t1, t2, t0, 0x00, 0x0C), RC_FATAL_RESERVED, rc::Unit::NONE},  // MMI slot 12
		{"trap_cop1_reserved", R(0x11, 0x10, 2, 1, 0, 0x08), RC_FATAL_RESERVED, rc::Unit::NONE},  // COP1.S funct 8
		{"trap_cop2_reserved", 0x4A020BB3u, RC_FATAL_RESERVED, rc::Unit::NONE},                    // COP2 SPECIAL1 funct 0x33
		{"trap_reserved", 0x4C000000u, RC_FATAL_RESERVED, rc::Unit::NONE},                        // op 19
	};
	for (const Case &c : cases) {
		Prog p;
		Asm &a = p.a;
		a.addiu(s0, zero, 1);
		a.w(c.word);
		a.addiu(s1, zero, 1);
		a.jr(ra);
		a.nop();
		rcpipe::Run r;
		rcpipe::Build b;
		REQUIRE(go(c.name, p, r, RcRunConfig{}, rc::TranslateOptions{}, &b));
		CHECK_EQ(r.res.reason, RC_RUN_FATAL);
		CHECK_EQ(r.res.fatal_code, c.code);
		CHECK_EQ(r.res.fatal_pc, kText + 4);
		CHECK_EQ(reg(r, s0), 1u);
		CHECK_EQ(reg(r, s1), 0u);
		CHECK_EQ(r.res.cycles8, 8u + rc::info(rc::decode(c.word)).cost);
		if (c.unit != rc::Unit::NONE)
			CHECK_EQ(b.tr->emit.unimplemented_by_unit[static_cast<int>(c.unit)], 1u);
		else
			CHECK_EQ(b.tr->prog.stats().reserved, 1u);
	}
}

// The RC_FATAL_UNIMPLEMENTED trap writer (O1's frontier), which
// no op reaches since translator 0.4.2, kept live by rc::set_not_emitted_for_test: one op
// at a time is taken as not emitted, once at each of the writer's three call sites: a VADD in
// straight-line code, a BEQ (its delay slot never runs) and a BNE in the delay slot of a BEQ
// (A is charged with its slot, then B traps before its own slot). Each stops at the op's
// address, every executed instruction charged, this one included, and counts one trap of the
// op's unit; the C compiles as any module (rc_cross).
RC_TEST(e2e, unimplemented_writer)
{
	struct Reset {
		~Reset() { rc::set_not_emitted_for_test(rc::Op::Unknown); }
	} reset;
	const std::uint32_t addiu = rc::info(rc::Op::ADDIU).cost, beq = rc::info(rc::Op::BEQ).cost;
	struct Case {
		const char *name;
		rc::Op op;
		std::uint32_t at;      // the trap's offset from kText
		std::uint32_t cycles8;
		rc::Unit unit;
	};
	const Case cases[] = {
		{"unimpl_straight", rc::Op::VADD, 4, addiu + rc::info(rc::Op::VADD).cost, rc::Unit::VU0},
		{"unimpl_branch", rc::Op::BEQ, 4, addiu + beq, rc::Unit::EE},
		{"unimpl_slot_branch", rc::Op::BNE, 8, addiu + beq + rc::info(rc::Op::BNE).cost, rc::Unit::EE},
	};
	for (const Case &c : cases) {
		rc::set_not_emitted_for_test(c.op);
		Prog p;
		Asm &a = p.a;
		a.addiu(s0, zero, 1);
		if (c.op == rc::Op::VADD) {
			a.vfm(Asm::kFAdd, Asm::kXYZW, 3, 1, 2);  // vadd.xyzw vf3, vf1, vf2
			a.addiu(s1, zero, 1);
		} else if (c.op == rc::Op::BEQ) {
			a.beq(zero, zero, "out");
			a.addiu(s1, zero, 1);  // the slot: never runs
		} else {
			a.beq(zero, zero, "out");
			a.bne(s0, zero, "out");  // B, A's slot
			a.addiu(s1, zero, 1);
		}
		a.addiu(s2, zero, 1);
		a.label("out");
		a.jr(ra);
		a.nop();
		rcpipe::Run r;
		rcpipe::Build b;
		REQUIRE(go(c.name, p, r, RcRunConfig{}, rc::TranslateOptions{}, &b));
		CHECK_EQ(r.res.reason, RC_RUN_FATAL);
		CHECK_EQ(r.res.fatal_code, RC_FATAL_UNIMPLEMENTED);
		CHECK_EQ(r.res.fatal_pc, kText + c.at);
		CHECK_EQ(reg(r, s0), 1u);
		CHECK_EQ(reg(r, s1), 0u);
		CHECK_EQ(reg(r, s2), 0u);
		CHECK_EQ(r.res.cycles8, c.cycles8);
		CHECK_EQ(b.tr->emit.unimplemented, 1u);
		CHECK_EQ(b.tr->emit.unimplemented_by_unit[static_cast<int>(c.unit)], 1u);
	}
	rc::set_not_emitted_for_test(rc::Op::Unknown);
	CHECK(rc::emitted_natively(rc::Op::VADD) && rc::emitted_natively(rc::Op::BEQ) && rc::emitted_natively(rc::Op::BNE));
}

// The timing model: the budget falls by exactly the sum of the executed
// instructions' costs (a likely branch's slot only when taken), and checkpoints at backward
// edges, also with unwinding at every checkpoint, do not change any result.
RC_TEST(e2e, timing)
{
	Prog p;
	Asm &a = p.a;
	a.li(t0, 10);                // lui + ori: 8 + 8
	a.label("loop");             // 10 x (addiu 8 + bne 8 + nop 8) = 240
	a.addiu(t0, t0, -1);
	a.bne(t0, zero, "loop");
	a.nop();
	a.li(t1, 3);                 // 16
	a.label("loop2");            // bnel 4 x 8, slot 3 x 8 = 56
	a.bnel(t1, zero, "loop2");
	a.addiu(t1, t1, -1);
	a.jr(ra);                    // 8 + 8
	a.nop();
	const std::uint64_t expect = 16 + 240 + 16 + 56 + 16;
	rcpipe::Build b;
	rcpipe::Run r1, r2, r3;
	REQUIRE(go("timing", p, r1, RcRunConfig{}, rc::TranslateOptions{}, &b));
	CHECK_EQ(r1.res.reason, RC_RUN_RETURN);
	CHECK_EQ(r1.res.cycles8, expect);
	CHECK_EQ(r1.res.checkpoints, 0u);

	RcRunConfig small{};
	small.quantum = 40;
	REQUIRE(rcpipe::run(b, small, r2));
	CHECK_EQ(r2.res.reason, RC_RUN_RETURN);
	CHECK_EQ(r2.res.cycles8, expect);
	CHECK(r2.res.checkpoints >= 5);
	CHECK_EQ(r2.ctx.gpr[t0].lo, 0u);
	CHECK_EQ(r2.ctx.gpr[t1].lo, 0u);

	RcRunConfig unwind = small;
	unwind.unwind_every_checkpoint = 1;
	REQUIRE(rcpipe::run(b, unwind, r3));
	CHECK_EQ(r3.res.reason, RC_RUN_RETURN);
	CHECK_EQ(r3.res.cycles8, expect);
	CHECK_EQ(r3.res.checkpoints, r2.res.checkpoints);
	// Every checkpoint unwinds and the dispatcher re-enters, except the last one: it sits at the
	// final jr $ra (every JR checkpoints), whose target ends the run.
	CHECK_EQ(r3.res.dispatches, r3.res.checkpoints);
}

// A loop closed through jr $ra (the target is fed back as an entry, as a learned miss would
// be): every JR checkpoints, so the host still gets control and can stop the guest.
RC_TEST(e2e, jr_ra_loop)
{
	Prog p;
	Asm &a = p.a;
	a.la(ra, "loop");
	a.label("loop");
	a.addiu(t1, t1, 1);
	a.jr(ra);
	a.nop();
	rc::TranslateOptions opt;
	opt.analyze.extra_entries.push_back(p.a.addr("loop"));
	RcRunConfig cfg{};
	cfg.quantum = 100;
	cfg.max_checkpoints = 10;
	rcpipe::Run r;
	REQUIRE(go("jr_ra_loop", p, r, cfg, opt));
	CHECK_EQ(r.res.reason, RC_RUN_LIMIT);
	CHECK_EQ(r.res.checkpoints, 10u);
	CHECK(reg(r, t1) > 10u);
}

// What a memory slow path sees of the budget is exact, whatever the labels: the emitter passes
// the uncharged cost to the slow path. An extra entry in the middle
// of the run moves the charge points but not the time an MMIO read observes.
RC_TEST(e2e, mmio_time)
{
	Prog p;
	Asm &a = p.a;
	a.lui(t0, RC_RUN_MMIO_BASE >> 16);  // 8
	a.ori(t0, t0, RC_RUN_MMIO_BASE & 0xFFFFu);  // 8
	a.addiu(t1, zero, 1);        // 8
	a.label("mid");
	a.addiu(t2, zero, 2);        // 8
	a.addiu(t3, zero, 3);        // 8
	a.lw(t5, 0, t0);             // 8: the MMIO read sees 48
	a.addiu(t4, zero, 4);        // 8
	a.jr(ra);                    // 8 + 8
	a.nop();
	rcpipe::Run plain, split;
	REQUIRE(go("mmio_time", p, plain));
	rc::TranslateOptions opt;
	opt.analyze.extra_entries.push_back(p.a.addr("mid"));
	REQUIRE(go("mmio_time_split", p, split, RcRunConfig{}, opt));
	CHECK_EQ(plain.res.reason, RC_RUN_RETURN);
	CHECK_EQ(plain.res.mmio_reads, 1u);
	CHECK_EQ(plain.res.slow_cycles8, 48u);
	CHECK_EQ(split.res.slow_cycles8, 48u);
	CHECK_EQ(plain.res.cycles8, 48u + 24u);
	CHECK_EQ(split.res.cycles8, 48u + 24u);
}

// The tiny runner's VU0 state and memory, which rc-oracle repeats:
// VF0 = (0, 0, 0, 1.0) and everything else of RcEe.vu0 zero (ARMSX2's VUmicroMem.cpp:29-55);
// VU0 micro memory at 0x11000000 and data memory at 0x11004000, 4 KiB each, mirrored four times
// (Memory.cpp:562-577, 991-1097), page-table entries for reads and writes (generated code's
// fast path), and nothing at 0x11008000 (VU1's memory is not mapped). No module: the map is the
// runner's alone.
RC_TEST(e2e, runner_vu0)
{
	RcRun *r = rc_run_create();
	REQUIRE(r != nullptr);
	const RcEe *c = rc_run_ctx(r);
	CHECK_EQ(c->vu0.vf[0].lo, 0u);
	CHECK_EQ(c->vu0.vf[0].hi, 0x3F80000000000000ull);
	bool rest_zero = c->vu0.acc.lo == 0 && c->vu0.acc.hi == 0;
	for (int i = 0; i < 32; ++i)
		rest_zero = rest_zero && c->vu0.vi[i] == 0 && (i == 0 || (c->vu0.vf[i].lo == 0 && c->vu0.vf[i].hi == 0));
	CHECK(rest_zero);
	for (std::uint32_t base : {RC_RUN_VU0_MICRO_BASE, RC_RUN_VU0_DATA_BASE}) {
		const std::uint32_t v = base == RC_RUN_VU0_DATA_BASE ? 0x11223344u : 0x55667788u;
		CHECK_EQ(rc_run_write(r, base + 0x10u, &v, 4), 0);
		for (std::uint32_t m = 0; m < 4; ++m) {
			std::uint32_t got = 0;
			CHECK_EQ(rc_run_read(r, base + m * 0x1000u + 0x10u, &got, 4), 0);
			CHECK_EQ(got, v);
			CHECK(c->vtab_r[(base >> 12) + m] != nullptr);
			CHECK(c->vtab_w[(base >> 12) + m] == c->vtab_r[(base >> 12) + m]);
		}
	}
	std::uint32_t micro = 0, data = 0, none = 0;
	CHECK_EQ(rc_run_read(r, RC_RUN_VU0_MICRO_BASE + 0x10u, &micro, 4), 0);
	CHECK_EQ(rc_run_read(r, RC_RUN_VU0_DATA_BASE + 0x10u, &data, 4), 0);
	CHECK(micro != data);
	CHECK(rc_run_read(r, 0x11008000u, &none, 4) != 0);
	CHECK(rc_run_read(r, 0x10FFF000u, &none, 4) != 0);
	rc_run_destroy(r);
}

// Slow paths: the MMIO page, the last word of a page, and a store into a text page when the
// host protects text (the self-modifying-code hook). Aligned accesses never cross a page.
RC_TEST(e2e, slow_paths)
{
	Prog p;
	Asm &a = p.a;
	p.data_memsz = 0x2000;
	a.li(t0, RC_RUN_MMIO_BASE);
	a.li(t1, 0xCAFEBABEu);
	a.sw(t1, 0x10, t0);
	a.lw(t2, 0x10, t0);          // FFFFFFFFCAFEBABE
	a.lbu(t3, 0x11, t0);         // BA
	a.li(a0, kData + 0xFFCu);
	a.sw(t1, 0, a0);             // the last word of the page
	a.lw(t4, 0, a0);
	a.li(a1, kText);
	a.label("text_store");
	a.sw(zero, 0x400, a1);       // a store into the text page (not code: nothing breaks)
	a.jr(ra);
	a.nop();
	RcRunConfig cfg{};
	cfg.protect_text = 1;
	rcpipe::Run r;
	REQUIRE(go("slow_paths", p, r, cfg));
	CHECK_EQ(r.res.reason, RC_RUN_RETURN);
	CHECK_EQ(reg(r, t2), 0xFFFFFFFFCAFEBABEull);
	CHECK_EQ(reg(r, t3), 0xBAu);
	CHECK_EQ(reg(r, t4), 0xFFFFFFFFCAFEBABEull);
	CHECK_EQ(r.res.mmio_writes, 1u);
	CHECK_EQ(r.res.mmio_reads, 2u);
	CHECK_EQ(r.res.text_stores, 1u);
	CHECK_EQ(r.res.slow_reads, 2u);
	CHECK_EQ(r.res.slow_writes, 2u);
}

// Misaligned LH/LHU/LW/LWU/LD/SH/SW/SD/LWC1/SWC1 raise an address error on the console; the
// translation stops with RC_FATAL_ADDRESS before the access, and the
// budget includes the faulting instruction. LWL/LWR and LQ/SQ never fault.
RC_TEST(e2e, address_errors)
{
	struct Case {
		const char *name;
		int off;
		void (Asm::*op)(unsigned, int, unsigned);
	};
	const Case cases[] = {
		{"ae_lh", 1, &Asm::lh},   {"ae_lhu", 3, &Asm::lhu}, {"ae_lw", 2, &Asm::lw},   {"ae_lwu", 1, &Asm::lwu},
		{"ae_ld", 4, &Asm::ld},   {"ae_sh", 1, &Asm::sh},   {"ae_sw", 0xFFE, &Asm::sw}, {"ae_sd", 2, &Asm::sd},
		{"ae_lwc1", 2, &Asm::lwc1}, {"ae_swc1", 1, &Asm::swc1},
	};
	for (const Case &k : cases) {
		Prog p;
		Asm &a = p.a;
		p.data_memsz = 0x2000;
		a.li(a0, kData);             // 16
		a.addiu(t0, zero, 7);        // 8
		a.label("at");
		(a.*k.op)(t0, k.off, a0);    // faults: t0 keeps 7, memory unchanged
		a.addiu(s0, zero, 1);
		a.jr(ra);
		a.nop();
		rcpipe::Run r;
		REQUIRE(go(k.name, p, r, RcRunConfig{}, rc::TranslateOptions{}, nullptr, kData, 0x2000));
		CHECK_EQ(r.res.reason, RC_RUN_FATAL);
		CHECK_EQ(r.res.fatal_code, RC_FATAL_ADDRESS);
		CHECK_EQ(r.res.fatal_pc, p.a.addr("at"));
		CHECK_EQ(reg(r, t0), 7u);
		CHECK_EQ(reg(r, s0), 0u);
		Asm one;
		(one.*k.op)(t0, k.off, a0);
		CHECK_EQ(r.res.cycles8, 16u + 8u + rc::info(rc::decode(one.finish().at(0))).cost);
		bool untouched = true;
		for (std::uint8_t byte : r.ram)
			untouched = untouched && byte == 0;
		CHECK(untouched);
	}
	// The same words aligned work, and the left/right pairs never fault.
	Prog p;
	Asm &a = p.a;
	p.data_memsz = 64;
	a.li(a0, kData);
	a.li(t0, 0x11223344u);
	a.sw(t0, 4, a0);
	a.lwl(t1, 7, a0);
	a.lwr(t1, 5, a0);
	a.lh(t2, 6, a0);
	a.jr(ra);
	a.nop();
	rcpipe::Run r;
	REQUIRE(go("ae_aligned", p, r));
	CHECK_EQ(r.res.reason, RC_RUN_RETURN);
	CHECK_EQ(reg(r, t2), 0x1122u);
}

// COP0 through the host: MTC0/MFC0, EI/DI, BC0T/BC0F on the host's CPCOND0, ERET.
RC_TEST(e2e, cop0)
{
	Prog p;
	Asm &a = p.a;
	prologue(a);
	a.li(t0, 0x80001234u);
	a.mtc0(t0, 14);              // EPC
	a.mfc0(t1, 14);              // sign-extended: FFFFFFFF80001234
	a.ei();
	a.mfc0(t2, 12);              // Status.EIE set by the runner
	a.di();
	a.mfc0(t3, 12);
	a.bc0t("c0_taken");          // the runner answers CPCOND0 = 1
	a.nop();
	a.addiu(s0, zero, 1);        // skipped
	a.label("c0_taken");
	a.bc0f("c0_never");
	a.nop();
	a.la(t4, "after_eret");
	a.mtc0(t4, 14);
	a.w(0x42000018u);            // eret: continue at EPC
	a.addiu(s1, zero, 1);        // skipped
	a.label("after_eret");
	a.addiu(s2, zero, 2);
	epilogue(a);
	a.label("c0_never");
	a.brk();
	RcRunConfig cfg{};
	cfg.cpcond0 = 1;
	rc::TranslateOptions opt;
	opt.analyze.extra_entries.push_back(p.a.addr("after_eret"));  // an ERET target is learned at run time
	rcpipe::Run r;
	REQUIRE(go("cop0", p, r, cfg, opt));
	CHECK_EQ(r.res.reason, RC_RUN_RETURN);
	CHECK_EQ(reg(r, t1), 0xFFFFFFFF80001234ull);
	CHECK_EQ(reg(r, t2), 0x10000u);
	CHECK_EQ(reg(r, t3), 0u);
	CHECK_EQ(reg(r, s0), 0u);
	CHECK_EQ(reg(r, s1), 0u);
	CHECK_EQ(reg(r, s2), 2u);
}

// A host that stops inside a COP0 call (the tiny runner stops at TLBWI) stops the generated code
// right there, also in a delay slot: c->pc holds pc + 4 during the call and is compared after it.
// Found by a differential test against a reference interpreter.
RC_TEST(e2e, cop0_stop)
{
	const std::uint32_t tlbwi = 0x42000002u;
	const std::uint32_t cost = rc::info(rc::decode(tlbwi)).cost;
	for (int in_slot = 0; in_slot < 2; ++in_slot) {
		Prog p;
		Asm &a = p.a;
		a.addiu(s0, zero, 1);
		if (in_slot)
			a.b("after");
		a.label("tlb_at");
		a.w(tlbwi);                  // the runner stops: fatal code 0x100 | funct
		a.addiu(s1, zero, 1);        // must not run
		a.label("after");
		a.addiu(s2, zero, 1);        // must not run
		a.jr(ra);
		a.nop();
		rcpipe::Run r;
		REQUIRE(go(in_slot ? "cop0_stop_slot" : "cop0_stop", p, r));
		CHECK_EQ(r.res.reason, RC_RUN_FATAL);
		CHECK_EQ(r.res.fatal_pc, p.a.addr("tlb_at"));
		CHECK_EQ(r.res.fatal_code, 0x102u);
		CHECK_EQ(reg(r, s0), 1u);
		CHECK_EQ(reg(r, s1), 0u);
		CHECK_EQ(reg(r, s2), 0u);
		CHECK_EQ(r.res.cycles8, 8u + (in_slot ? 8u : 0u) + cost);
	}
}

// A host that stops inside cop0_read (the tiny runner's test switch cop0_read_stop): MFC0 must
// leave rt as it was, the state before the instruction, also in a delay
// slot; without the switch the same program reads EPC (0 in the runner) into rt.
RC_TEST(e2e, cop0_read_stop)
{
	for (int in_slot = 0; in_slot < 2; ++in_slot) {
		Prog p;
		Asm &a = p.a;
		a.li(t1, 0x1234u);
		a.addiu(s0, zero, 1);
		if (in_slot)
			a.b("after");
		a.label("mfc0_at");
		a.mfc0(t1, 14);              // EPC; with the switch the runner stops: fatal 0x200 | 14
		a.addiu(s1, zero, 1);        // must not run with the switch
		a.label("after");
		a.addiu(s2, zero, 1);
		a.jr(ra);
		a.nop();
		for (int stop = 1; stop >= 0; --stop) {
			RcRunConfig cfg{};
			cfg.cop0_read_stop = stop ? 1u << 14 : 0u;
			rcpipe::Run r;
			const std::string name = std::string("cop0_read_") + (stop ? "stop" : "plain") + (in_slot ? "_slot" : "");
			REQUIRE(go(name.c_str(), p, r, cfg));
			const std::string what = name + ": ";
			if (stop) {
				CHECK_MSG(r.res.reason == RC_RUN_FATAL, what + "reason");
				CHECK_MSG(r.res.fatal_pc == p.a.addr("mfc0_at"), what + "fatal pc");
				CHECK_MSG(r.res.fatal_code == 0x20Eu, what + "fatal code");
				CHECK_MSG(reg(r, t1) == 0x1234u, what + "rt changed by a stopped MFC0");
				CHECK_MSG(reg(r, s2) == 0u, what + "ran past the stop");
			} else {
				CHECK_MSG(r.res.reason == RC_RUN_RETURN, what + "reason");
				CHECK_MSG(reg(r, t1) == 0u, what + "EPC");
				CHECK_MSG(reg(r, s2) == 1u, what + "end");
			}
			CHECK_MSG(reg(r, s0) == 1u, what + "s0");
			CHECK_MSG(reg(r, s1) == (!stop && !in_slot ? 1u : 0u), what + "s1");
		}
	}
}

// ---- O1b-lite: events at checkpoints (rc_events.h) -----------

namespace {

constexpr std::uint32_t kEv = 0x10003F00u;  // TIME; HANDLER +4, PERIOD +8, ONESHOT +0xC, DELIVERED +0x10

// The budget (1/8 cycles) that the words at [from, to) cost, from the decoder's table: the
// single cost of the timing model.
std::uint64_t cost_between(const Asm &a, std::uint32_t from, std::uint32_t to)
{
	const std::vector<std::uint32_t> w = a.finish();
	std::uint64_t sum = 0;
	for (std::uint32_t at = from; at < to; at += 4)
		sum += rc::info(rc::decode(w.at((at - kText) / 4))).cost;
	return sum;
}

std::uint32_t log_word(const rcpipe::Run &r, std::uint32_t off)
{
	std::uint32_t v = 0;
	std::memcpy(&v, r.ram.data() + off, 4);
	return v;
}

// The common start: $s0 the test registers, $s6 the handler's log, HANDLER, Status.IE, EI.
void events_start(Asm &a)
{
	prologue(a);
	a.li(s0, kEv);
	a.la(t0, "handler");
	a.sw(t0, 4, s0);             // HANDLER
	a.li(s6, kData);
	a.addiu(t0, zero, 1);
	a.mtc0(t0, 12);              // Status.IE
	a.ei();                      // Status.EIE
}

// A counted loop whose backward edge is the only checkpoint site: kRound eighth-cycles a round
// (addiu, bne, nop: 24 with the translator's instruction costs).
const std::uint64_t kRound = rc::info(rc::Op::ADDIU).cost + rc::info(rc::Op::BNE).cost + rc::info(rc::Op::SLL).cost;

void edge_loop(Asm &a, const char *label, int rounds)
{
	a.addiu(t1, zero, rounds);
	a.label(label);
	a.addiu(t1, t1, -1);
	a.bne(t1, zero, label);
	a.nop();
}

}  // namespace

// Delivery at a backward edge: EPC is the continuation (the loop's head), Status.EXL is set and
// Cause.ExcCode is 0 inside the handler, ERET returns to EPC and clears EXL. A one-shot that
// falls due while DI has cleared Status.EIE, or while Status.EXL is set, is held: the masked
// edges deliver nothing, and the first edge after unmasking delivers it. The first event comes
// at the first site at or after its due time, 100 cycles after the ONESHOT write.
RC_TEST(e2e, events)
{
	Prog p;
	Asm &a = p.a;
	p.data_memsz = 0x100;
	events_start(a);
	a.addiu(t0, zero, 100);
	a.label("arm");
	a.sw(t0, 0xC, s0);           // ONESHOT: due 100 cycles after this store
	edge_loop(a, "loop1", 200);
	a.di();                      // window 1: Status.EIE clear
	a.addiu(t0, zero, 10);
	a.sw(t0, 0xC, s0);
	edge_loop(a, "loop2", 50);   // about 150 cycles of masked edges
	a.lw(s3, 0x10, s0);          // DELIVERED: still 1
	a.ei();
	edge_loop(a, "loop3", 3);    // its first edge delivers
	a.mfc0(t2, 12);              // window 2: Status.EXL set
	a.ori(t2, t2, 2);
	a.mtc0(t2, 12);
	a.addiu(t0, zero, 10);
	a.sw(t0, 0xC, s0);
	edge_loop(a, "loop4", 50);
	a.lw(s4, 0x10, s0);          // still 2
	a.mfc0(t2, 12);
	a.addiu(t3, zero, -3);
	a.and_(t2, t2, t3);
	a.mtc0(t2, 12);
	edge_loop(a, "loop5", 3);    // its first edge delivers
	a.mfc0(s5, 12);              // Status after the last ERET
	a.lw(s2, 0x10, s0);          // DELIVERED: 3
	epilogue(a);
	a.label("handler");          // log[count] = {EPC, Status, Cause, $t1}
	a.sll(k0, s1, 4);
	a.addu(k0, k0, s6);
	a.mfc0(k1, 14);
	a.sw(k1, 0, k0);
	a.mfc0(k1, 12);
	a.sw(k1, 4, k0);
	a.mfc0(k1, 13);
	a.sw(k1, 8, k0);
	a.sw(t1, 12, k0);
	a.addiu(s1, s1, 1);
	a.w(0x42000018u);            // eret
	rc::TranslateOptions opt;
	opt.analyze.extra_entries.push_back(p.a.addr("handler"));  // the HANDLER value: no static reference
	rcpipe::Run r;
	REQUIRE(go("events", p, r, RcRunConfig{}, opt, nullptr, kData, 0x100));
	CHECK_EQ(r.res.reason, RC_RUN_RETURN);
	CHECK_EQ(r.res.events, 3u);
	CHECK_EQ(reg(r, s1), 3u);
	CHECK_EQ(reg(r, s2), 3u);
	CHECK_EQ(reg(r, s3), 1u);    // nothing while DI
	CHECK_EQ(reg(r, s4), 2u);    // nothing while EXL
	CHECK_EQ(reg(r, s5) & 0x10003u, 0x10001u);  // IE and EIE set, EXL cleared by ERET
	CHECK_EQ(r.res.unwinds, 6u); // each delivery and each ERET goes through the dispatcher
	const char *heads[3] = {"loop1", "loop3", "loop5"};
	for (unsigned k = 0; k < 3; ++k) {
		CHECK_EQ(log_word(r, 16 * k), p.a.addr(heads[k]));               // EPC: the continuation
		CHECK_EQ(log_word(r, 16 * k + 4) & 0x10003u, 0x10003u);           // EXL set, IE, EIE
		CHECK_EQ(log_word(r, 16 * k + 8) & 0x7Cu, 0u);                     // ExcCode 0
	}
	CHECK_EQ(log_word(r, 16 + 12), 2u);  // loop3's and loop5's first edge
	CHECK_EQ(log_word(r, 32 + 12), 2u);
	// The first event: due 800 eighth-cycles after the budget consumed through the ONESHOT store;
	// the loop's edge k comes when C + kRound k have been consumed (C up to loop1), so the first
	// k with C + kRound k at or past the due time delivers, with $t1 = 200 - k.
	const std::uint64_t due = cost_between(p.a, kText, p.a.addr("arm") + 4) + 800;
	const std::uint64_t c = cost_between(p.a, kText, p.a.addr("loop1"));
	const std::uint64_t k = (due - c + kRound - 1) / kRound;
	CHECK_EQ(log_word(r, 12), 200u - static_cast<std::uint32_t>(k));
	std::printf("  the first event at loop1's edge %llu (due %llu, the loop from %llu); 3 events, unwinds %u\n",
	            static_cast<unsigned long long>(k), static_cast<unsigned long long>(due),
	            static_cast<unsigned long long>(c), r.res.unwinds);
}

// The deadline rule (rc_events.h): with a source armed, the refill is capped so that the first
// site at or after each due time calls the host, so a periodic source delivers at the same edges
// and the run consumes the same budget at quantum 1, 7, 64 (also unwinding at every checkpoint)
// and 1 << 20; the edges are those of a step-by-step model of the rule. Periods missed while
// masked (DI) give one event at the first edge after EI, then the source goes on from its first
// due time after that edge. Without a source the refill is the runner's (the quantum added
// until the budget is not negative), so an earlier program keeps its checkpoint stream.
RC_TEST(e2e, events_deadline)
{
	const std::uint32_t period = 37;  // cycles: 296 eighth-cycles, about 12 rounds of the loop
	enum { kArmed, kMasked, kOff };
	for (int variant : {kArmed, kMasked, kOff}) {
		const int rounds = variant == kMasked ? 180 : 300, masked_rounds = 120;
		Prog p;
		Asm &a = p.a;
		p.data_memsz = 0x200;
		events_start(a);
		a.addiu(t0, zero, variant == kOff ? 0 : static_cast<int>(period));
		a.label("arm");
		a.sw(t0, 8, s0);         // PERIOD (0: no source)
		if (variant == kMasked) {
			a.di();
			edge_loop(a, "masked", masked_rounds);  // about 12 periods pass while masked
			a.ei();
		}
		edge_loop(a, "loop", rounds);
		a.sw(zero, 8, s0);       // PERIOD off
		epilogue(a);
		a.label("handler");      // log[count] = $t1
		a.sll(k0, s1, 2);
		a.addu(k0, k0, s6);
		a.sw(t1, 0, k0);
		a.addiu(s1, s1, 1);
		a.label("eret");
		a.w(0x42000018u);
		rc::TranslateOptions opt;
		opt.analyze.extra_entries.push_back(p.a.addr("handler"));
		const char *names[] = {"events_deadline", "events_deadline_masked", "events_deadline_off"};
		rcpipe::Build b;
		rcpipe::Run first;
		REQUIRE(go(names[variant], p, first, RcRunConfig{}, opt, &b, kData, 0x200));

		// The model: edge k of "loop" at budget consumed C + kRound k (C up to the loop; the masked
		// loop's kRound a round included), plus the handler's cost H for every event before it; an
		// event at the first edge at or past the due time, the next due time then the first
		// period boundary after that edge. The last round's BNE is not taken: no site, and the
		// next one, the final JR, comes after PERIOD is off.
		std::uint64_t c0 = cost_between(p.a, kText, p.a.addr("loop"));
		if (variant == kMasked)
			c0 = cost_between(p.a, kText, p.a.addr("masked")) + kRound * masked_rounds +
			     cost_between(p.a, p.a.addr("masked") + 12, p.a.addr("loop"));
		const std::uint64_t h = cost_between(p.a, p.a.addr("handler"), p.a.addr("eret") + 4);
		std::uint64_t due = cost_between(p.a, kText, p.a.addr("arm") + 4) + 8u * period, c = c0;
		std::vector<std::uint32_t> expect;
		for (int t1 = rounds - 1; t1 >= 0; --t1) {
			c += kRound;
			if (variant != kOff && t1 > 0 && c >= due) {
				expect.push_back(static_cast<std::uint32_t>(t1));
				while (due <= c)
					due += 8u * period;
				c += h;
			}
		}
		const std::uint64_t total = c + cost_between(p.a, p.a.addr("loop") + 12, p.a.addr("handler"));
		if (variant != kOff)
			CHECK(expect.size() > 15u);
		if (variant == kMasked)
			CHECK_EQ(expect.at(0), static_cast<std::uint32_t>(rounds - 1));  // the first edge after EI

		const struct {
			std::int64_t quantum;
			int unwind;
		} modes[] = {{1, 0}, {7, 0}, {64, 0}, {64, 1}, {1 << 20, 0}};
		for (const auto &m : modes) {
			RcRunConfig cfg{};
			cfg.quantum = m.quantum;
			cfg.unwind_every_checkpoint = m.unwind;
			rcpipe::Run r;
			REQUIRE(rcpipe::run(b, cfg, r, kData, 0x200));
			const std::string what = std::string(names[variant]) + " at quantum " + std::to_string(m.quantum) +
			                         (m.unwind ? " with unwind" : "") + ": ";
			CHECK_MSG(r.res.reason == RC_RUN_RETURN, what + "reason");
			CHECK_MSG(r.res.events == expect.size(), what + "events " + std::to_string(r.res.events) + ", model " +
			                                             std::to_string(expect.size()));
			CHECK_MSG(reg(r, s1) == expect.size(), what + "handler count");
			CHECK_MSG(r.res.cycles8 == total, what + "cycles8 " + std::to_string(r.res.cycles8) + ", model " +
			                                      std::to_string(total));
			bool same = true;
			for (std::size_t k = 0; k < expect.size() && k < 0x200 / 4; ++k)
				same = same && log_word(r, static_cast<std::uint32_t>(4 * k)) == expect[k];
			CHECK_MSG(same, what + "an event at another edge than the model's");
			if (variant == kOff && !m.unwind) {
				// No source: the runner's refill, checkpoint by checkpoint, at every quantum. Sites:
				// the 299 taken edges and the final jr $ra; the last round's BNE is not taken, so
				// it is no site, but its kRound are consumed.
				std::int64_t budget = m.quantum;
				std::uint32_t n = 0;
				std::uint64_t at = 0;
				for (int edge = 0; edge <= rounds; ++edge) {
					const std::uint64_t next = edge < rounds ? c0 + kRound * (edge + 1) : total;
					budget -= static_cast<std::int64_t>(next - at);
					at = next;
					if (edge == rounds - 1)
						continue;
					if (budget < 0) {
						++n;
						while (budget < 0)
							budget += m.quantum;
					}
				}
				CHECK_MSG(r.res.checkpoints == n, what + "checkpoints " + std::to_string(r.res.checkpoints) +
				                                      ", the old refill " + std::to_string(n));
			}
		}
		std::printf("  %s: %zu events at the model's edges in 5 modes, cycles8 %llu\n", names[variant], expect.size(),
		            static_cast<unsigned long long>(total));
	}
}

// The rules of rc_events.h that e2e.events and e2e.events_deadline leave open, each in its own
// program with a control that shows the check can fail:
//  - TIME reads the budget consumed / 8 (whole cycles), the same as MFC0 Count, at the exact
//    budget of the host call: a read's own cost counts;
//  - ONESHOT 0 cancels an armed one-shot (control: without the cancel, one event);
//  - HANDLER 0 delivers nothing, also with a periodic source due at every site, and the run
//    ends (control: with the handler set, events);
//  - on a tie the one-shot goes first: a PERIOD and a ONESHOT due at the same budget, a handler
//    that turns PERIOD off, so one event when the one-shot went first and two when the periodic
//    did (control: the one-shot one cycle later, so the periodic goes first: two events);
//  - another size than 32 bits reads 0 and writes nothing: LB, LH and LD of the registers, SB,
//    SH and SD onto ONESHOT and PERIOD (control: the LW of the same registers). A misaligned
//    32-bit access never reaches the model: generated code stops with RC_FATAL_ADDRESS before
//    any access, and LWL/SWL use the aligned word (rc_mem.h).
RC_TEST(e2e, events_rules)
{
	// The handler of every program here: $s1 counts, log[$s1] = $t1, and it writes PERIOD 0.
	const auto handler = [](Asm &a) {
		a.label("handler");
		a.sll(k0, s1, 2);
		a.addu(k0, k0, s6);
		a.sw(t1, 0, k0);
		a.addiu(s1, s1, 1);
		a.sw(zero, 8, s0);       // PERIOD off (the tie case)
		a.w(0x42000018u);        // eret
	};
	const auto build_and_run = [](const std::string &name, const Prog &p, rcpipe::Run &r) {
		rc::TranslateOptions opt;
		opt.analyze.extra_entries.push_back(p.a.addr("handler"));
		return go(name.c_str(), p, r, RcRunConfig{}, opt, nullptr, kData, 0x100);
	};

	{  // TIME and Count
		Prog p;
		Asm &a = p.a;
		p.data_memsz = 0x100;
		events_start(a);
		a.label("time1");
		a.lw(s2, 0, s0);         // TIME
		a.label("count1");
		a.mfc0(s3, 9);           // Count
		edge_loop(a, "loop", 100);
		a.label("time2");
		a.lw(s4, 0, s0);
		a.label("count2");
		a.mfc0(s5, 9);
		epilogue(a);
		handler(a);
		rcpipe::Run r;
		REQUIRE(build_and_run("events_time", p, r));
		CHECK_EQ(r.res.reason, RC_RUN_RETURN);
		const std::uint64_t loop = cost_between(p.a, kText, p.a.addr("loop")) + kRound * 100;
		const std::uint64_t t1 = cost_between(p.a, kText, p.a.addr("time1") + 4);
		const std::uint64_t c1 = cost_between(p.a, kText, p.a.addr("count1") + 4);
		const std::uint64_t t2 = loop + cost_between(p.a, p.a.addr("loop") + 12, p.a.addr("time2") + 4);
		const std::uint64_t c2 = loop + cost_between(p.a, p.a.addr("loop") + 12, p.a.addr("count2") + 4);
		CHECK_EQ(reg(r, s2), t1 / 8);
		CHECK_EQ(reg(r, s3), c1 / 8);
		CHECK_EQ(reg(r, s4), t2 / 8);
		CHECK_EQ(reg(r, s5), c2 / 8);
		CHECK(reg(r, s4) > 300u);  // the loop's 2400 eighth-cycles are in it
		std::printf("  TIME %llu and %llu, Count %llu and %llu cycles\n", static_cast<unsigned long long>(reg(r, s2)),
		            static_cast<unsigned long long>(reg(r, s4)), static_cast<unsigned long long>(reg(r, s3)),
		            static_cast<unsigned long long>(reg(r, s5)));
	}

	for (int cancel = 1; cancel >= 0; --cancel) {  // ONESHOT 0 cancels
		Prog p;
		Asm &a = p.a;
		p.data_memsz = 0x100;
		events_start(a);
		a.addiu(t0, zero, 50);
		a.sw(t0, 0xC, s0);       // ONESHOT: due 50 cycles from here
		if (cancel)
			a.sw(zero, 0xC, s0); // ONESHOT 0: cancelled
		a.lw(s3, 0xC, s0);       // reads back the last value written
		edge_loop(a, "loop", 100);  // 300 cycles: well past the due time
		a.lw(s2, 0x10, s0);      // DELIVERED
		epilogue(a);
		handler(a);
		rcpipe::Run r;
		const std::string name = cancel ? "events_cancel" : "events_cancel_control";
		REQUIRE(build_and_run(name, p, r));
		const std::string what = name + ": ";
		const std::uint32_t want = cancel ? 0u : 1u;
		CHECK_MSG(r.res.reason == RC_RUN_RETURN, what + "reason");
		CHECK_MSG(r.res.events == want, what + "events " + std::to_string(r.res.events));
		CHECK_MSG(reg(r, s1) == want && reg(r, s2) == want, what + "handler count or DELIVERED");
		CHECK_MSG(reg(r, s3) == (cancel ? 0u : 50u), what + "ONESHOT read back");
	}

	for (int off = 1; off >= 0; --off) {  // HANDLER 0 delivers nothing
		Prog p;
		Asm &a = p.a;
		p.data_memsz = 0x100;
		events_start(a);
		if (off)
			a.sw(zero, 4, s0);   // HANDLER 0
		a.lw(s3, 4, s0);
		a.addiu(t0, zero, 37);
		a.sw(t0, 8, s0);         // PERIOD 37: due at every site after the first 37 cycles
		edge_loop(a, "loop", 100);
		a.sw(zero, 8, s0);
		a.lw(s2, 0x10, s0);
		epilogue(a);
		a.label("handler");      // as handler(a), without the PERIOD write
		a.addiu(s1, s1, 1);
		a.w(0x42000018u);
		rcpipe::Run r;
		const std::string name = off ? "events_handler0" : "events_handler0_control";
		REQUIRE(build_and_run(name, p, r));
		const std::string what = name + ": ";
		CHECK_MSG(r.res.reason == RC_RUN_RETURN, what + "reason");
		CHECK_MSG(reg(r, s3) == (off ? 0u : p.a.addr("handler")), what + "HANDLER read back");
		if (off) {
			CHECK_MSG(r.res.events == 0u && reg(r, s1) == 0u && reg(r, s2) == 0u, what + "events " +
			                                                                     std::to_string(r.res.events));
			CHECK_MSG(r.res.checkpoints > 80u, what + "checkpoints " + std::to_string(r.res.checkpoints) +
			                                       ": a due source calls the host at every site");
		} else {
			CHECK_MSG(r.res.events > 5u && reg(r, s1) == r.res.events && reg(r, s2) == r.res.events,
			          what + "events " + std::to_string(r.res.events));
		}
	}

	// The tie: PERIOD written first, ONESHOT pad words later, so that both fall due at the same
	// budget consumed (pad NOPs make the gap between the two stores a whole number of cycles).
	const std::uint32_t sw_cost = [] {
		Asm s{kText};
		s.sw(t2, 0xC, s0);
		return static_cast<std::uint32_t>(rc::info(rc::decode(s.finish().at(0))).cost);
	}();
	const std::uint32_t nop_cost = static_cast<std::uint32_t>(rc::info(rc::decode(0)).cost);
	unsigned pad = 0;
	while ((sw_cost + nop_cost * pad) % 8 != 0 && pad < 8)
		++pad;
	REQUIRE((sw_cost + nop_cost * pad) % 8 == 0);
	const std::uint32_t period = 37, gap = (sw_cost + nop_cost * pad) / 8;
	for (int tie = 1; tie >= 0; --tie) {
		Prog p;
		Asm &a = p.a;
		p.data_memsz = 0x100;
		events_start(a);
		a.addiu(t0, zero, static_cast<int>(period));
		a.addiu(t2, zero, static_cast<int>(period - gap + (tie ? 0 : 1)));
		a.label("period");
		a.sw(t0, 8, s0);         // PERIOD: due at P + 8 * period
		for (unsigned k = 0; k < pad; ++k)
			a.nop();
		a.label("oneshot");
		a.sw(t2, 0xC, s0);       // ONESHOT: due at O + 8 * (period - gap) = the same budget
		edge_loop(a, "loop", 100);
		a.sw(zero, 8, s0);
		epilogue(a);
		handler(a);
		const std::uint64_t due_p = cost_between(a, kText, a.addr("period") + 4) + 8u * period;
		const std::uint64_t due_o = cost_between(a, kText, a.addr("oneshot") + 4) + 8u * (period - gap + (tie ? 0 : 1));
		CHECK_EQ(due_o, due_p + (tie ? 0u : 8u));
		rcpipe::Run r;
		const std::string name = tie ? "events_tie" : "events_tie_control";
		REQUIRE(build_and_run(name, p, r));
		const std::string what = name + ": ";
		// One-shot first: it is spent, the handler turns PERIOD off, one event. Periodic first:
		// PERIOD off, but the one-shot is still due, so the next edge delivers it too.
		const std::uint32_t want = tie ? 1u : 2u;
		CHECK_MSG(r.res.reason == RC_RUN_RETURN, what + "reason");
		CHECK_MSG(r.res.events == want, what + "events " + std::to_string(r.res.events) + ", want " +
		                                    std::to_string(want));
		// The first event at the first edge at or past the due time (as in e2e.events).
		const std::uint64_t c = cost_between(a, kText, a.addr("loop"));
		const std::uint64_t k = (due_p - c + kRound - 1) / kRound;
		CHECK_MSG(log_word(r, 0) == 100u - static_cast<std::uint32_t>(k), what + "the first event's edge");
		if (!tie)
			CHECK_MSG(log_word(r, 4) == 99u - static_cast<std::uint32_t>(k), what + "the second event's edge");
	}

	for (int wide = 1; wide >= 0; --wide) {  // only aligned 32-bit accesses reach the registers
		Prog p;
		Asm &a = p.a;
		p.data_memsz = 0x100;
		events_start(a);
		a.li(t0, 0x00F0F0F0u);
		a.sw(t0, 0xC, s0);       // ONESHOT: about 15.8 million cycles away, never due here
		a.addiu(t2, zero, 10);
		if (wide) {
			a.lb(s2, 0xC, s0);   // ONESHOT's low byte: 0
			a.lh(s3, 0xC, s0);   // its low half: 0
			a.ld(s4, 0, s0);     // TIME and HANDLER: 0
			a.sb(t2, 0xC, s0);   // ONESHOT 10: nothing written
			a.sh(t2, 0xC, s0);
			a.sd(t2, 8, s0);     // PERIOD 10: nothing written
		} else {
			a.lw(s2, 0xC, s0);   // the control: the aligned word reads the register
			a.lw(s3, 0xC, s0);
			a.lw(s4, 0, s0);
		}
		a.lw(s5, 0xC, s0);       // still 0x00F0F0F0
		a.lw(t3, 8, s0);         // still 0
		edge_loop(a, "loop", 100);
		a.lw(t4, 0x10, s0);      // DELIVERED: 0
		a.sw(zero, 0xC, s0);
		epilogue(a);
		handler(a);
		rcpipe::Run r;
		const std::string name = wide ? "events_sizes" : "events_sizes_control";
		REQUIRE(build_and_run(name, p, r));
		const std::string what = name + ": ";
		CHECK_MSG(r.res.reason == RC_RUN_RETURN, what + "reason");
		if (wide) {
			CHECK_MSG(reg(r, s2) == 0u && reg(r, s3) == 0u && reg(r, s4) == 0u, what + "a narrow or wide read was not 0");
		} else {
			CHECK_MSG(reg(r, s2) == 0x00F0F0F0u && reg(r, s3) == 0x00F0F0F0u && reg(r, s4) != 0u, what + "LW");
		}
		CHECK_MSG(reg(r, s5) == 0x00F0F0F0u && reg(r, t3) == 0u, what + "a narrow or wide write reached a register");
		CHECK_MSG(r.res.events == 0u && reg(r, t4) == 0u && reg(r, s1) == 0u,
		          what + "events " + std::to_string(r.res.events));
	}
}

// The COP1 subset without arithmetic: moves, LWC1/SWC1, and compares in the EE's number
// domain (FPU.cpp:125-137, 281-307): denormals equal zero, -0 == +0, and exponent 255 is an
// ordinary binade (0x7FFFFFFF > 0x7F800000).
RC_TEST(e2e, cop1_compare)
{
	Prog p;
	Asm &a = p.a;
	p.data = {0x78, 0x56, 0x34, 0x12};
	p.data_memsz = 16;
	int bit = 0;
	auto record = [&](const char *cond) {  // s0 |= 1 << bit when the condition bit C is set
		const std::string skip = std::string("skip_") + cond + std::to_string(bit);
		a.bc1f(skip);
		a.nop();
		a.ori(s0, s0, 1u << bit);
		a.label(skip);
		++bit;
	};
	auto set = [&](unsigned f, std::uint32_t bits) {
		a.li(t0, bits);
		a.mtc1(t0, f);
	};
	set(1, 0x3F800000u);  // 1.0
	set(2, 0x40000000u);  // 2.0
	a.c_lt_s(1, 2);
	record("lt");         // bit 0: 1 < 2
	a.c_lt_s(2, 1);
	record("lt");         // bit 1: no
	set(3, 0x00000001u);  // a denormal
	set(4, 0x00000000u);
	a.c_eq_s(3, 4);
	record("eq");         // bit 2: denormal == 0
	set(5, 0x7FFFFFFFu);
	set(6, 0x7F800000u);
	a.c_lt_s(6, 5);
	record("lt");         // bit 3: 0x7F800000 < 0x7FFFFFFF
	a.c_eq_s(6, 5);
	record("eq");         // bit 4: no
	set(7, 0x80000000u);
	a.c_eq_s(7, 4);
	record("eq");         // bit 5: -0 == +0
	a.c_le_s(2, 2);
	record("le");         // bit 6: 2 <= 2
	a.c_f_s(1, 2);
	record("f");          // bit 7: never
	set(8, 0xBF800000u);  // -1.0
	a.c_lt_s(8, 7);
	record("lt");         // bit 8: -1 < -0
	a.mfc1(s1, 2);        // 0x40000000
	a.mfc1(s2, 8);        // sign-extended BF800000
	a.li(a0, kData);
	a.lwc1(9, 0, a0);
	a.swc1(9, 4, a0);
	a.lw(s3, 4, a0);
	a.c_lt_s(1, 2);
	a.bc1tl("lt_taken");
	a.addiu(s4, zero, 1); // likely slot: runs only when taken
	a.label("lt_taken");
	a.jr(ra);
	a.nop();
	rcpipe::Run r;
	REQUIRE(go("cop1_compare", p, r));
	CHECK_EQ(r.res.reason, RC_RUN_RETURN);
	CHECK_EQ(reg(r, s0), 0x16Du);  // bits 0, 2, 3, 5, 6, 8
	CHECK_EQ(reg(r, s1), 0x40000000u);
	CHECK_EQ(reg(r, s2), 0xFFFFFFFFBF800000ull);
	CHECK_EQ(reg(r, s3), 0x12345678u);
	CHECK_EQ(reg(r, s4), 1u);
}

// BC1T/BC1F(L) read C before their delay slot runs: ARMSX2's BC1/BC1L macros test FCR31.C and
// only then run the slot, through intDoBranch when taken, or as the next instruction (FPU.cpp:
// 309-318, 835-849). A C.cond in the slot that flips C changes neither the decision nor, in a
// likely branch not taken (its slot is skipped), C. Every branch, both decisions; s1 records
// "taken", s2 the C bit after the branch. A review plant that read C after the slot passed every
// other e2e test (only 2 of 8 O1 FPU programs caught it).
RC_TEST(e2e, bc1_slot_compare)
{
	Prog p;
	Asm &a = p.a;
	p.data_memsz = 8 * 8;
	prologue(a);
	a.li(t9, kData);
	a.li(t0, 0x3F800000u);  // f1 = 1.0
	a.mtc1(t0, 1);
	a.li(t0, 0x40000000u);  // f2 = 2.0
	a.mtc1(t0, 2);
	for (unsigned k = 0; k < 8; ++k) {
		const unsigned op = k / 2;  // 0 bc1t, 1 bc1f, 2 bc1tl, 3 bc1fl
		const bool c0 = (k & 1u) != 0;
		const std::string n = std::to_string(k), tk = "tk_" + n, rec = "rec_" + n, cz = "cz_" + n;
		if (c0)
			a.c_lt_s(1, 2);  // C = 1 (1 < 2)
		else
			a.c_lt_s(2, 1);  // C = 0
		a.move(s1, zero);
		switch (op) {
		case 0: a.bc1t(tk); break;
		case 1: a.bc1f(tk); break;
		case 2: a.bc1tl(tk); break;
		default: a.bc1fl(tk); break;
		}
		if (c0)                  // the delay slot flips C
			a.c_eq_s(1, 2);      // C = 0
		else
			a.c_lt_s(1, 2);      // C = 1
		a.b(rec);                // not taken
		a.nop();
		a.label(tk);
		a.addiu(s1, zero, 1);
		a.label(rec);
		a.move(s2, zero);
		a.bc1f(cz);
		a.nop();
		a.addiu(s2, zero, 1);
		a.label(cz);
		a.sw(s1, static_cast<int>(8 * k), t9);
		a.sw(s2, static_cast<int>(8 * k + 4), t9);
	}
	epilogue(a);
	rcpipe::Run r;
	REQUIRE(go("bc1_slot_compare", p, r, RcRunConfig{}, rc::TranslateOptions{}, nullptr, kData, 8 * 8));
	CHECK_EQ(r.res.reason, RC_RUN_RETURN);
	REQUIRE(r.ram.size() == 8u * 8u);
	static const char *const names[] = {"bc1t", "bc1f", "bc1tl", "bc1fl"};
	for (unsigned k = 0; k < 8; ++k) {
		const unsigned op = k / 2;
		const bool c0 = (k & 1u) != 0;
		const bool taken = (op == 0 || op == 2) ? c0 : !c0;
		const bool slot_ran = op < 2 || taken;
		const bool c_after = slot_ran ? !c0 : c0;
		std::uint32_t got_taken, got_c;
		std::memcpy(&got_taken, &r.ram[8 * k], 4);
		std::memcpy(&got_c, &r.ram[8 * k + 4], 4);
		const std::string row = std::string(names[op]) + " with C=" + (c0 ? "1" : "0");
		CHECK_MSG(got_taken == (taken ? 1u : 0u), row + ": taken");
		CHECK_MSG(got_c == (c_after ? 1u : 0u), row + ": C after the branch");
	}
}

// A branch target inside another branch's delay slot: the slot runs as an ordinary instruction
// when entered directly (R2 4.7), and as the slot when its branch runs.
RC_TEST(e2e, slot_label)
{
	Prog p;
	Asm &a = p.a;
	prologue(a);
	a.jal("ds_branch");          // via the branch: the slot runs once, then the target
	a.nop();
	a.jal("ds_slot");            // straight into the slot: it runs, then the next instruction
	a.nop();
	epilogue(a);
	a.label("ds_branch");
	a.b("ds_ret");
	a.label("ds_slot");
	a.addiu(s0, s0, 1);
	a.addiu(s0, s0, 100);
	a.label("ds_ret");
	a.jr(ra);
	a.nop();
	rcpipe::Run r;
	REQUIRE(go("slot_label", p, r));
	CHECK_EQ(r.res.reason, RC_RUN_RETURN);
	CHECK_EQ(reg(r, s0), 102u);
}

// A branch in a delay slot, the shape of ps2autotests cpu/ee/branchdelay "beq: delay branch",
// whose hardware result is 2: A's target runs as B's delay slot, then B's target follows.
// ARMSX2's interpreter would end at target1 (1).
RC_TEST(e2e, slot_branch_hw)
{
	Prog p;
	Asm &a = p.a;
	a.addiu(t0, zero, 0);        // 8
	a.beq(t0, t0, "target1");    // 8, with its slot (B) 8
	a.beq(t0, t0, "target2");
	a.beq(t0, t0, "target3");
	a.beq(t0, t0, "target4");
	a.nop();
	a.label("target1");
	a.addiu(s0, zero, 1);        // 8: B's delay slot
	a.j("skip");
	a.nop();
	a.label("target2");
	a.addiu(s0, zero, 2);        // 8
	a.j("skip");                 // 8 + 8
	a.nop();
	a.label("target3");
	a.addiu(s0, zero, 3);
	a.j("skip");
	a.nop();
	a.label("target4");
	a.addiu(s0, zero, 4);
	a.j("skip");
	a.nop();
	a.label("skip");
	a.jr(ra);                    // 8 + 8
	a.nop();
	rcpipe::Run r;
	rcpipe::Build b;
	REQUIRE(go("slot_branch_hw", p, r, RcRunConfig{}, rc::TranslateOptions{}, &b));
	CHECK_EQ(r.res.reason, RC_RUN_RETURN);
	CHECK_EQ(reg(r, s0), 2u);
	CHECK_EQ(r.res.cycles8, 8u + 16u + 8u + 8u + 16u + 16u);
	CHECK_EQ(b.tr->prog.stats().bad_slots, 0u);
	CHECK(b.tr->prog.stats().slot_transfers >= 1u);
}

// The other combinations of a branch B in the slot of a branch A. Only the
// both-taken case has a hardware reading; the rest follow the same rule (B's slot is the next
// instruction on A's path) [T].
RC_TEST(e2e, slot_branch_cases)
{
	struct Case {
		const char *name;
		void (*body)(Asm &);
		std::uint64_t s0, s1, s2;
	};
	const Case cases[] = {
		{"sb_taken_nottaken", [](Asm &a) { a.beq(zero, zero, "ta"); a.bne(zero, zero, "tb"); }, 11, 0, 0},
		{"sb_nottaken_taken", [](Asm &a) { a.bne(zero, zero, "ta"); a.beq(zero, zero, "tb"); }, 100, 7, 0},
		{"sb_nottaken_nottaken", [](Asm &a) { a.bne(zero, zero, "ta"); a.bne(zero, zero, "tb"); }, 0, 7, 1},
		{"sb_likely_nottaken", [](Asm &a) { a.bnel(zero, zero, "ta"); a.beq(zero, zero, "tb"); }, 0, 7, 1},
		{"sb_b_likely_nottaken", [](Asm &a) { a.beq(zero, zero, "ta"); a.bnel(zero, zero, "tb"); }, 10, 0, 0},
		{"sb_b_jump", [](Asm &a) { a.beq(zero, zero, "ta"); a.j("tb"); }, 101, 0, 0},
	};
	for (const Case &k : cases) {
		Prog p;
		Asm &a = p.a;
		k.body(a);                   // A, then B in its slot
		a.addiu(s1, zero, 7);        // a + 8
		a.addiu(s2, zero, 1);        // a + 12
		a.jr(ra);
		a.nop();
		a.label("ta");
		a.addiu(s0, s0, 1);          // A's target
		a.addiu(s0, s0, 10);         // A's target + 4
		a.jr(ra);
		a.nop();
		a.label("tb");
		a.addiu(s0, s0, 100);
		a.jr(ra);
		a.nop();
		rcpipe::Run r;
		REQUIRE(go(k.name, p, r));
		CHECK_EQ(r.res.reason, RC_RUN_RETURN);
		CHECK_MSG(reg(r, s0) == k.s0 && reg(r, s1) == k.s1 && reg(r, s2) == k.s2, k.name);
	}

	// A call in the slot links its own return address (B + 8) and returns there.
	Prog p;
	Asm &a = p.a;
	prologue(a);
	a.beq(zero, zero, "ta");
	a.jal("f");
	a.addiu(s1, zero, 7);        // a + 8: not run
	a.addiu(s2, s2, 1);          // a + 12: B's return point
	epilogue(a);
	a.label("ta");
	a.addiu(s0, s0, 1);          // B's slot
	a.addiu(s0, s0, 1000);       // never
	a.label("f");
	a.addiu(s3, zero, 5);
	a.jr(ra);
	a.nop();
	rcpipe::Run r;
	REQUIRE(go("sb_call", p, r));
	CHECK_EQ(r.res.reason, RC_RUN_RETURN);
	CHECK_EQ(reg(r, s0), 1u);
	CHECK_EQ(reg(r, s1), 0u);
	CHECK_EQ(reg(r, s2), 1u);
	CHECK_EQ(reg(r, s3), 5u);
}

// What stays a fatal BAD_SLOT: SYSCALL in a slot, and a transfer in the slot of a JR/JALR
// (its slot's slot would be at a register target).
RC_TEST(e2e, bad_slot)
{
	{
		Prog p;
		Asm &a = p.a;
		a.b("x");
		a.label("slot");
		a.syscall();
		a.label("x");
		a.jr(ra);
		a.nop();
		rcpipe::Run r;
		rcpipe::Build b;
		REQUIRE(go("bad_slot_syscall", p, r, RcRunConfig{}, rc::TranslateOptions{}, &b));
		CHECK_EQ(r.res.reason, RC_RUN_FATAL);
		CHECK_EQ(r.res.fatal_code, RC_FATAL_BAD_SLOT);
		CHECK_EQ(r.res.fatal_pc, p.a.addr("slot"));
		CHECK_EQ(b.tr->prog.stats().bad_slots, 1u);
	}
	{
		Prog p;
		Asm &a = p.a;
		a.la(t0, "x");
		a.jr(t0);
		a.label("slot");
		a.b("x");
		a.label("x");
		a.jr(ra);
		a.nop();
		rcpipe::Run r;
		rcpipe::Build b;
		REQUIRE(go("bad_slot_jr", p, r, RcRunConfig{}, rc::TranslateOptions{}, &b));
		CHECK_EQ(r.res.reason, RC_RUN_FATAL);
		CHECK_EQ(r.res.fatal_code, RC_FATAL_BAD_SLOT);
		CHECK_EQ(r.res.fatal_pc, p.a.addr("slot"));
		CHECK_EQ(b.tr->prog.stats().bad_slots, 1u);
	}
}

// A JR or JALR to an address with bit 0 or 1 set stops with RC_FATAL_ADDRESS after the delay
// slot, so c->pc never carries a misaligned value (bit 0 is RC_PC_UNWIND).
RC_TEST(e2e, odd_jump_target)
{
	for (int jalr = 0; jalr < 2; ++jalr) {
		Prog p;
		Asm &a = p.a;
		a.la(t0, "x");
		a.addiu(t0, t0, 1);
		a.label("at");
		if (jalr)
			a.jalr(ra, t0);
		else
			a.jr(t0);
		a.addiu(s0, zero, 5);        // the slot runs
		a.label("x");
		a.jr(ra);
		a.nop();
		rcpipe::Run r;
		REQUIRE(go(jalr ? "odd_jalr" : "odd_jr", p, r));
		CHECK_EQ(r.res.reason, RC_RUN_FATAL);
		CHECK_EQ(r.res.fatal_code, RC_FATAL_ADDRESS);
		CHECK_EQ(r.res.fatal_pc, p.a.addr("at"));
		CHECK_EQ(reg(r, s0), 5u);
	}
}

// SA (R5900OpcodeImpl.cpp:1276-1283, 1330-1339): a byte count of 4 bits; MFSA writes the
// whole low doubleword.
RC_TEST(e2e, sa_register)
{
	Prog p;
	Asm &a = p.a;
	a.li(t0, 0x1234567Fu);
	a.mtsa(t0);
	a.mfsa(t1);                  // 0xF
	a.mtsab(t0, 3);              // 0xF ^ 3 = 0xC
	a.mfsa(t2);
	a.mtsah(t0, 1);              // ((0x7F & 7) ^ 1) << 1 = 12
	a.daddiu(t3, zero, -1);
	a.mfsa(t3);                  // 12, upper bits cleared
	a.jr(ra);
	a.nop();
	rcpipe::Run r;
	REQUIRE(go("sa_register", p, r));
	CHECK_EQ(reg(r, t1), 0xFu);
	CHECK_EQ(reg(r, t2), 0xCu);
	CHECK_EQ(reg(r, t3), 12u);
	CHECK_EQ(r.ctx.sa, 12u);
}

// Conditional traps (R5900OpcodeImpl.cpp:1300-1327), writes to $zero, a jump to an address
// outside the text and a fall-through off its end (the miss trap, kinds DIRECT and FALL).
RC_TEST(e2e, traps_and_zero)
{
	{
		Prog p;
		Asm &a = p.a;
		a.addiu(t0, zero, 1);
		a.addiu(t1, zero, 2);
		a.teq(t0, t1);               // not equal: no trap
		a.addiu(zero, zero, 5);      // dropped
		a.lui(zero, 1);              // dropped
		a.li(a0, kData);
		a.lq(zero, 0, a0);           // dropped, both halves
		a.label("trap_at");
		a.tne(t0, t1);               // traps
		a.jr(ra);
		a.nop();
		p.data_memsz = 16;
		rcpipe::Run r;
		REQUIRE(go("traps", p, r));
		CHECK_EQ(r.res.reason, RC_RUN_FATAL);
		CHECK_EQ(r.res.fatal_code, RC_FATAL_TRAP);
		CHECK_EQ(r.res.fatal_pc, p.a.addr("trap_at"));
		CHECK_EQ(r.res.cycles8, 8u + 8u + 8u + 8u + 8u + 16u + 8u + 8u);
		CHECK_EQ(r.ctx.gpr[0].lo, 0u);
		CHECK_EQ(r.ctx.gpr[0].hi, 0u);
	}
	{
		Prog p;
		Asm &a = p.a;
		a.label("j_at");
		a.j_abs(0x00300000u);        // not in any segment
		a.nop();
		rcpipe::Run r;
		rcpipe::Build b;
		REQUIRE(go("jump_outside", p, r, RcRunConfig{}, rc::TranslateOptions{}, &b));
		CHECK_EQ(r.res.reason, RC_RUN_MISS);
		CHECK_EQ(r.res.miss_target, 0x00300000u);
		CHECK_EQ(r.res.miss_from, p.a.addr("j_at"));
		CHECK_EQ(r.res.miss_kind, RC_XFER_DIRECT);
		CHECK_EQ(b.tr->prog.stats().outside_targets, 1u);
	}
	{
		Prog p;
		Asm &a = p.a;
		a.addiu(s0, zero, 1);        // the text ends here: execution falls off it
		rcpipe::Run r;
		REQUIRE(go("fall_off", p, r));
		CHECK_EQ(r.res.reason, RC_RUN_MISS);
		CHECK_EQ(r.res.miss_target, kText + 4);
		CHECK_EQ(r.res.miss_from, kText);
		CHECK_EQ(r.res.miss_kind, RC_XFER_FALL);
		CHECK_EQ(reg(r, s0), 1u);
	}
}

// A module built with -DRC_TRACE=1 calls trace_block at block starts and says so in its flags.
RC_TEST(e2e, trace_build)
{
	Prog p;
	Asm &a = p.a;
	a.addiu(t0, zero, 3);
	a.label("loop");
	a.addiu(t0, t0, -1);
	a.bne(t0, zero, "loop");
	a.nop();
	a.jr(ra);
	a.nop();
	rcpipe::Run r;
	rcpipe::Build b;
	REQUIRE(go("trace_build", p, r, RcRunConfig{}, rc::TranslateOptions{}, &b, 0, 0, "-DRC_TRACE=1"));
	CHECK_EQ(r.res.reason, RC_RUN_RETURN);
	CHECK_EQ(r.res.trace_blocks, 4u);  // the entry block once, the loop head three times
	rcpipe::Run plain;
	rcpipe::Build b2;
	REQUIRE(go("trace_off", p, plain, RcRunConfig{}, rc::TranslateOptions{}, &b2));
	CHECK_EQ(plain.res.trace_blocks, 0u);
}

// ---- COP2, VU0 macro mode: the 33 non-arithmetic ops ----------------
// Expected values follow ARMSX2's VU0.cpp, COP2.cpp and VUops.cpp (cited per test), worked
// out by hand in the comments. Lanes: x = bits 0-31 of lo, y = 32-63, z = 0-31 of hi, w = 32-63.

namespace {

std::vector<std::uint8_t> le_words(std::initializer_list<std::uint32_t> ws)
{
	std::vector<std::uint8_t> b;
	for (std::uint32_t w : ws)
		for (int k = 0; k < 4; ++k)
			b.push_back(static_cast<std::uint8_t>(w >> (8 * k)));
	return b;
}

std::uint32_t lane(const rcpipe::Run &r, unsigned vf, unsigned l)
{
	const std::uint64_t h = l < 2 ? r.ctx.vu0.vf[vf].lo : r.ctx.vu0.vf[vf].hi;
	return static_cast<std::uint32_t>(h >> (32 * (l & 1u)));
}

std::uint32_t mem32(const rcpipe::Run &r, std::uint32_t off)
{
	const std::uint8_t *p = r.ram.data() + off;
	return std::uint32_t(p[0]) | (std::uint32_t(p[1]) << 8) | (std::uint32_t(p[2]) << 16) | (std::uint32_t(p[3]) << 24);
}

// VI n = v through CTC2 (t9 as the scratch GPR): 3 instructions, 27 eighth-cycles.
void set_vi(Asm &a, unsigned n, std::uint32_t v)
{
	a.li(t9, v);
	a.ctc2(t9, n);
}

}  // namespace

// Moves (VU0.cpp:130-183, VUops.cpp:1155-1198, 931, 1412): LQC2/SQC2 masked to 16 bytes like
// LQ/SQ, LQC2 to VF0 still reads and changes nothing, QMFC2/QMTC2 copy 128 bits (rt = 0 and
// fs = 0 dropped), VMOVE and VMR32 by lane (VMR32 in place reads lanes not yet written), VMFIR
// sign-extends 16 bits, VMTIR takes the low 16 bits of lane fsf; VNOP and VWAITQ do nothing.
RC_TEST(e2e, cop2_moves)
{
	Prog p;
	Asm &a = p.a;
	p.data = le_words({0x3F800000u, 0x40000000u, 0x40400000u, 0x40800000u,   // 0: (1, 2, 3, 4)
	                   0x11112222u, 0x33334444u, 0x55556666u, 0x77778888u,   // 16
	                   0xAAAAAAAAu, 0xBBBBBBBBu, 0xCCCCCCCCu, 0xDDDDDDDDu}); // 32
	p.data_memsz = 128;
	a.li(a0, kData);
	a.lqc2(1, 0, a0);            // vf1 = (1.0, 2.0, 3.0, 4.0)
	a.lqc2(2, 20, a0);           // address +20 masked to +16
	a.lqc2(0, 32, a0);           // read, dropped
	a.sqc2(1, 51, a0);           // masked to +48
	a.sqc2(0, 64, a0);           // VF0 = (0, 0, 0, 1.0)
	a.qmfc2(t0, 2);              // t0 = vf2, 128 bits
	a.qmfc2(zero, 2);
	a.lq(t1, 32, a0);
	a.qmtc2(t1, 3);              // vf3 = 0xDD..:0xAA..
	a.qmtc2(t1, 0);              // dropped
	a.qmtc2(t1, 4);
	a.qmtc2(zero, 4);            // vf4 = 0 again
	a.vmove(Asm::kX | Asm::kZ, 5, 1);   // vf5 = (1, 0, 3, 0)
	a.vmove(Asm::kXYZW, 0, 1);          // dropped
	a.vmr32(Asm::kXYZW, 6, 1);          // vf6 = (2, 3, 4, 1)
	a.vmove(Asm::kXYZW, 7, 1);
	a.vmr32(Asm::kY | Asm::kW, 7, 7);   // in place: y = z (3), w = old x (1): (1, 3, 3, 1)
	a.vmove(Asm::kXYZW, 8, 1);
	a.vmr32(Asm::kXYZW, 8, 8);          // in place, lane by lane: (2, 3, 4, 1)
	set_vi(a, 2, 0xFFFF8001u);          // VI2 = 0x8001 (the low 16 bits)
	a.vmfir(Asm::kX | Asm::kW, 9, 2);   // vf9 = (0xFFFF8001, 0, 0, 0xFFFF8001)
	a.vmtir(3, 2, 3);                   // VI3 = low 16 of vf2.w (0x77778888) = 0x8888
	a.vmtir(4, 2, 2);                   // VI4 = 0x6666
	a.vmtir(0, 2, 0);                   // dropped
	a.vmtir(21, 2, 1);                  // the 4-bit it field: VI5 = 0x4444
	a.vnop();
	a.vwaitq();
	a.jr(ra);
	a.nop();
	rcpipe::Run r;
	REQUIRE(go("cop2_moves", p, r, RcRunConfig{}, rc::TranslateOptions{}, nullptr, kData, 128));
	CHECK_EQ(r.res.reason, RC_RUN_RETURN);
	CHECK_EQ(r.ctx.vu0.vf[1].lo, 0x400000003F800000ull);
	CHECK_EQ(r.ctx.vu0.vf[1].hi, 0x4080000040400000ull);
	CHECK_EQ(r.ctx.vu0.vf[2].lo, 0x3333444411112222ull);
	CHECK_EQ(r.ctx.vu0.vf[2].hi, 0x7777888855556666ull);
	CHECK_EQ(r.ctx.vu0.vf[0].lo, 0u);
	CHECK_EQ(r.ctx.vu0.vf[0].hi, 0x3F80000000000000ull);
	CHECK_EQ(mem32(r, 48), 0x3F800000u);
	CHECK_EQ(mem32(r, 60), 0x40800000u);
	CHECK_EQ(mem32(r, 64), 0u);
	CHECK_EQ(mem32(r, 76), 0x3F800000u);
	CHECK_EQ(r.ctx.gpr[t0].lo, 0x3333444411112222ull);
	CHECK_EQ(r.ctx.gpr[t0].hi, 0x7777888855556666ull);
	CHECK_EQ(r.ctx.vu0.vf[3].lo, 0xBBBBBBBBAAAAAAAAull);
	CHECK_EQ(r.ctx.vu0.vf[3].hi, 0xDDDDDDDDCCCCCCCCull);
	CHECK_EQ(r.ctx.vu0.vf[4].lo, 0u);
	CHECK_EQ(r.ctx.vu0.vf[4].hi, 0u);
	const std::uint32_t one = 0x3F800000u, two = 0x40000000u, three = 0x40400000u, four = 0x40800000u;
	CHECK(lane(r, 5, 0) == one && lane(r, 5, 1) == 0 && lane(r, 5, 2) == three && lane(r, 5, 3) == 0);
	CHECK(lane(r, 6, 0) == two && lane(r, 6, 1) == three && lane(r, 6, 2) == four && lane(r, 6, 3) == one);
	CHECK(lane(r, 7, 0) == one && lane(r, 7, 1) == three && lane(r, 7, 2) == three && lane(r, 7, 3) == one);
	CHECK(lane(r, 8, 0) == two && lane(r, 8, 1) == three && lane(r, 8, 2) == four && lane(r, 8, 3) == one);
	CHECK(lane(r, 9, 0) == 0xFFFF8001u && lane(r, 9, 1) == 0 && lane(r, 9, 2) == 0 && lane(r, 9, 3) == 0xFFFF8001u);
	CHECK_EQ(r.ctx.vu0.vi[2], 0x8001u);
	CHECK_EQ(r.ctx.vu0.vi[3], 0x8888u);
	CHECK_EQ(r.ctx.vu0.vi[4], 0x6666u);
	CHECK_EQ(r.ctx.vu0.vi[5], 0x4444u);
	CHECK_EQ(r.ctx.vu0.vi[0], 0u);
	CHECK_EQ(r.ctx.vu0.vi[21], 0u);
}

// CTC2 then CFC2 of all 32 VI registers with rt = -1 (VU0.cpp:185-291): VI0 dropped, VI1-15 the
// low 16 bits, STATUS only the sticky field 0xFC0, MAC, TPC and VPU_STAT read-only, CLIP 24
// bits, R the mantissa under 1.0's exponent, CMSAR0 16 bits, FBRST 0x0C0C and then both resets
// clear it, CMSAR1 16 bits (the kick a recorded no-op here, vu1_kick_noop), the rest 32 bits.
// CFC2 writes the low word sign-extended and keeps bits 64-127; for R it writes the low word
// & 0x7FFFFF only, so bits 32-63 keep the old value. VI19, VI23, VI24 and VI25 read back as
// ARMSX2 stores them (the console's transfer.expected differs; on the capture list).
RC_TEST(e2e, cop2_ctc2_cfc2)
{
	Prog p;
	Asm &a = p.a;
	p.data = le_words({0x55667788u, 0x11223344u, 0xDDEEFF00u, 0x99AABBCCu});
	p.data_memsz = 16 + 32 * 16;
	a.li(a0, kData);
	a.daddiu(t0, zero, -1);
	for (unsigned n = 0; n < 32; ++n) {
		a.ctc2(t0, n);
		a.lq(t1, 0, a0);
		a.cfc2(t1, n);
		a.sq(t1, static_cast<int>(16 + 16 * n), a0);
	}
	a.lq(t2, 0, a0);
	a.cfc2(zero, 1);             // to $zero: nothing
	a.jr(ra);
	a.nop();
	RcRunConfig cfg{};
	cfg.vu1_kick_noop = 1;
	rcpipe::Run r;
	REQUIRE(go("cop2_ctc2_cfc2", p, r, cfg, rc::TranslateOptions{}, nullptr, kData, 16 + 32 * 16));
	CHECK_EQ(r.res.reason, RC_RUN_RETURN);
	const std::uint64_t ones = ~0ull;
	const std::uint64_t want[32] = {
		0, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF,
		0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF,
		0xFC0, 0, 0xFFFFFF, ones, 0x11223344007FFFFFull, ones, ones, ones,
		ones, ones, 0, 0xFFFF, 0, 0, ones, 0xFFFF};
	for (unsigned n = 0; n < 32; ++n) {
		const std::uint64_t lo = std::uint64_t(mem32(r, 16 + 16 * n)) | (std::uint64_t(mem32(r, 20 + 16 * n)) << 32);
		const std::uint64_t hi = std::uint64_t(mem32(r, 24 + 16 * n)) | (std::uint64_t(mem32(r, 28 + 16 * n)) << 32);
		CHECK_MSG(lo == want[n], "cfc2 vi" << n << ": " << t::hex(lo) << ", want " << t::hex(want[n]));
		CHECK_MSG(hi == 0x99AABBCCDDEEFF00ull, "cfc2 vi" << n << " changed bits 64-127");
	}
	CHECK_EQ(r.ctx.vu0.vi[20], 0x3FFFFFFFu);
	CHECK_EQ(r.ctx.vu0.vi[31], 0xFFFFu);
	CHECK_EQ(r.res.vu1_kicks, 1u);
	CHECK_EQ(r.res.vu1_kick_addr, 0xFFFFu);
	CHECK_EQ(reg(r, zero), 0u);
}

// CFC2 of VI20 (R) writes only the low word, R & 0x7FFFFF (VU0.cpp:203-204): bits 32-63 of rt
// keep their value, whatever it is, where every other register sign-fills them. A zero-fill or
// a sign-fill fails here.
RC_TEST(e2e, cop2_cfc2_r)
{
	Prog p;
	Asm &a = p.a;
	p.data = le_words({0x00000000u, 0xFFFFFFFFu, 0x12345678u, 0x9ABCDEF0u,
	                   0x00000000u, 0x00000001u, 0x0BADF00Du, 0x0DDBA11Eu});
	p.data_memsz = 32;
	a.li(a0, kData);
	a.li(t0, 0x00ABCDEFu);
	a.ctc2(t0, 20);              // R = 0x3FABCDEF
	a.lq(t1, 0, a0);
	a.cfc2(t1, 20);              // low word 0x2BCDEF; bits 32-63 stay 0xFFFFFFFF
	a.lq(t2, 16, a0);
	a.cfc2(t2, 20);              // bits 32-63 stay 0x00000001
	a.lq(t3, 0, a0);
	a.cfc2(t3, 21);              // I = 0: sign-filled to 0
	a.jr(ra);
	a.nop();
	rcpipe::Run r;
	REQUIRE(go("cop2_cfc2_r", p, r));
	CHECK_EQ(r.ctx.vu0.vi[20], 0x3FABCDEFu);
	CHECK_EQ(r.ctx.gpr[t1].lo, 0xFFFFFFFF002BCDEFull);
	CHECK_EQ(r.ctx.gpr[t1].hi, 0x9ABCDEF012345678ull);
	CHECK_EQ(r.ctx.gpr[t2].lo, 0x00000001002BCDEFull);
	CHECK_EQ(r.ctx.gpr[t3].lo, 0u);
	CHECK_EQ(r.ctx.gpr[t3].hi, 0x9ABCDEF012345678ull);
}

// The VI integer ops (VUops.cpp:1083-1153): 16-bit results, the 4-bit is/it/id fields (a 5-bit
// field of 17 names VI1, :57-62), VIADDI's imm5 sign-extended, every write to VI0 dropped (also
// through a field of 16).
RC_TEST(e2e, cop2_vi_ops)
{
	Prog p;
	Asm &a = p.a;
	set_vi(a, 1, 0x7FFF);
	set_vi(a, 2, 0x0001);
	set_vi(a, 3, 0x8000);
	set_vi(a, 4, 0xFFFF);
	a.viadd(5, 1, 2);            // 0x8000
	a.visub(6, 3, 2);            // 0x7FFF
	a.viand(7, 4, 1);            // 0x7FFF
	a.vior(8, 3, 2);             // 0x8001
	a.viaddi(9, 2, -16);         // 0xFFF1
	a.viaddi(10, 4, 15);         // 0x000E
	a.visub(11, 2, 4);           // 1 - 0xFFFF = 0x0002
	a.viadd(0, 1, 2);            // dropped
	a.viaddi(16, 1, 1);          // it 16 = VI0: dropped
	a.vior(16, 3, 4);            // id 16 = VI0: dropped
	a.viadd(28, 18, 19);         // id 28 = VI12 = VI2 + VI3 = 0x8001
	a.viand(13, 20, 17);         // VI13 = VI4 & VI1 = 0x7FFF
	a.viaddi(30, 31, 3);         // VI14 = VI15 (0) + 3
	a.jr(ra);
	a.nop();
	rcpipe::Run r;
	REQUIRE(go("cop2_vi_ops", p, r));
	const std::uint32_t want[16] = {0, 0x7FFF, 0x0001, 0x8000, 0xFFFF, 0x8000, 0x7FFF, 0x7FFF,
	                                0x8001, 0xFFF1, 0x000E, 0x0002, 0x8001, 0x7FFF, 0x0003, 0};
	for (unsigned n = 0; n < 16; ++n)
		CHECK_MSG(r.ctx.vu0.vi[n] == want[n], "vi" << n << ": " << t::hex(r.ctx.vu0.vi[n]) << ", want " << t::hex(want[n]));
	for (unsigned n = 16; n < 32; ++n)
		CHECK_MSG(r.ctx.vu0.vi[n] == 0u, "vi" << n << " written");
}

// VU0 FMAC (translator 0.4.1; rc_helpers/vu0.h, VUops.cpp, VUflags.cpp): a broadcast lane
// read before any write (fd = ft), I and Q from VI21 and VI22, OPMULA then OPMSUB as a cross
// product, an FMAC to VF0 that sets only the flags, a MADD product between 0x7FFFFFFF and 2^129
// accumulated (COP1's MADD.S would end there) beside one at 2^129 that ends it with O, the A
// forms with q, MAX, MINI and ABS (no flag change; to VF0 dropped), and MAC and STATUS read by
// CFC2 after each step: the cause nibble replaced, the sticky field ORed (the product stage's
// overflow included), CTC2 clearing the sticky field. Every value is worked out in the comments.
RC_TEST(e2e, cop2_fmac)
{
	Prog p;
	Asm &a = p.a;
	p.data = le_words({0x3F800000u, 0x40000000u, 0x40400000u, 0x40800000u,   // 0: vf1 (1, 2, 3, 4)
	                   0x40A00000u, 0x40C00000u, 0x40E00000u, 0xC1000000u,   // 16: vf2 (5, 6, 7, -8)
	                   0x3F000000u, 0x41100000u, 0x41100000u, 0x41100000u,   // 32: vf5 (0.5, 9, 9, 9)
	                   0x7F7FFFFEu, 0x7F800000u, 0u, 0u,                     // 48: vf9
	                   0x40000001u, 0x40000000u, 0u, 0u,                     // 64: vf10
	                   0xFF7FFFFFu, 0u, 0u, 0u});                            // 80: vf11
	p.data_memsz = 128;
	a.li(a0, kData);
	a.lqc2(1, 0, a0);
	a.lqc2(2, 16, a0);
	a.lqc2(5, 32, a0);
	a.lqc2(9, 48, a0);
	a.lqc2(10, 64, a0);
	a.lqc2(11, 80, a0);
	a.vfm_bc(Asm::kFAdd, 0, Asm::kXYZW, 5, 1, 5);   // vf5 = vf1 + 0.5: (1.5, 2.5, 3.5, 4.5)
	set_vi(a, 21, 0x40000000u);                      // I = 2.0
	set_vi(a, 22, 0xBF000000u);                      // Q = -0.5
	a.vfm_i(Asm::kFMul, Asm::kX | Asm::kZ, 6, 1);    // vf6 = (2, 0, 6, 0)
	a.vfm_q(Asm::kFMul, Asm::kW, 6, 1);              // vf6.w = -2: MAC S on w, STATUS 0x82
	a.cfc2(s0, 17);
	a.cfc2(s1, 16);
	a.vopmula(Asm::kX | Asm::kY | Asm::kZ, 1, 2);    // ACC = (2*7, 3*5, 1*6) = (14, 15, 6), STATUS 0x80
	a.vopmsub(Asm::kX | Asm::kY | Asm::kZ, 8, 2, 1); // vf8 = ACC - (6*3, 7*1, 5*2) = (-4, 8, -4)
	a.cfc2(s2, 17);                                  // S on x and z: 0x00A0
	a.ctc2(zero, 16);                                // sticky field cleared: STATUS 0x02
	a.vfm(Asm::kFSub, Asm::kXYZW, 0, 1, 1);          // to VF0: Z on all lanes, STATUS 0x41
	a.cfc2(s3, 16);
	a.vfma(Asm::kFAdd, Asm::kX, 11, 0);              // ACC.x = -FLT_MAX + 0: S, STATUS 0xC2
	a.vfm(Asm::kFMadd, Asm::kX | Asm::kY, 13, 9, 10);  // x: FLT_MAX; y: 2^129, O
	a.cfc2(s4, 16);                                  // 0xC0 | O | sticky O: 0x2C8
	a.cfc2(s5, 17);                                  // O on y: 0x4000
	a.vfma_q(Asm::kFMul, Asm::kXYZW, 1);             // ACC = vf1 * -0.5: S on all lanes
	a.vfm_bc(Asm::kFMsub, 2, Asm::kXYZW, 18, 1, 2);  // vf18 = ACC - vf1 * 7: (-7.5, -15, -22.5, -30)
	a.vfm(Asm::kFMax, Asm::kXYZW, 14, 2, 1);         // (5, 6, 7, 4)
	a.vfm_bc(Asm::kFMini, 3, Asm::kXYZW, 15, 2, 1);  // min(vf2, 4): (4, 4, 4, -8)
	a.vfm_i(Asm::kFMax, Asm::kX, 16, 1);             // vf16.x = max(1, 2) = 2
	a.vabs(Asm::kXYZW, 17, 2);                       // (5, 6, 7, 8)
	a.vabs(Asm::kXYZW, 0, 2);                        // dropped
	a.vfm(Asm::kFMax, Asm::kXYZW, 0, 2, 1);          // dropped
	a.jr(ra);
	a.nop();
	rcpipe::Run r;
	REQUIRE(go("cop2_fmac", p, r));
	CHECK_EQ(r.res.reason, RC_RUN_RETURN);
	auto vec = [&](unsigned vf, std::uint32_t x, std::uint32_t y, std::uint32_t z, std::uint32_t w) {
		CHECK_MSG(lane(r, vf, 0) == x && lane(r, vf, 1) == y && lane(r, vf, 2) == z && lane(r, vf, 3) == w,
		          "vf" << vf << ": " << t::hex(lane(r, vf, 0)) << " " << t::hex(lane(r, vf, 1)) << " " << t::hex(lane(r, vf, 2))
		               << " " << t::hex(lane(r, vf, 3)));
	};
	vec(5, 0x3FC00000u, 0x40200000u, 0x40600000u, 0x40900000u);
	vec(6, 0x40000000u, 0u, 0x40C00000u, 0xC0000000u);
	vec(8, 0xC0800000u, 0x41000000u, 0xC0800000u, 0u);
	vec(0, 0u, 0u, 0u, 0x3F800000u);
	vec(13, 0x7F7FFFFFu, 0x7FFFFFFFu, 0u, 0u);
	vec(18, 0xC0F00000u, 0xC1700000u, 0xC1B40000u, 0xC1F00000u);
	vec(14, 0x40A00000u, 0x40C00000u, 0x40E00000u, 0x40800000u);
	vec(15, 0x40800000u, 0x40800000u, 0x40800000u, 0xC1000000u);
	vec(16, 0x40000000u, 0u, 0u, 0u);
	vec(17, 0x40A00000u, 0x40C00000u, 0x40E00000u, 0x41000000u);
	CHECK_EQ(r.ctx.vu0.acc.lo, 0xBF800000BF000000ull);
	CHECK_EQ(r.ctx.vu0.acc.hi, 0xC0000000BFC00000ull);
	CHECK_EQ(r.ctx.gpr[s0].lo, 0x10u);
	CHECK_EQ(r.ctx.gpr[s1].lo, 0x82u);
	CHECK_EQ(r.ctx.gpr[s2].lo, 0xA0u);
	CHECK_EQ(r.ctx.gpr[s3].lo, 0x41u);
	CHECK_EQ(r.ctx.gpr[s4].lo, 0x2C8u);
	CHECK_EQ(r.ctx.gpr[s5].lo, 0x4000u);
	CHECK_EQ(r.ctx.vu0.vi[17], 0x00F0u);  // the MSUBz: S on every lane; MAX, MINI, ABS keep it
	CHECK_EQ(r.ctx.vu0.vi[16], 0x2C2u);
}

// The divide unit, the conversions and CLIP (translator 0.4.2; rc_helpers/vu0.h,
// VUops.cpp:935-1081, SYNCFDIV and SYNCCLIPFLAG :4065-4084): Q is the quotient at once and an
// FMAC's q form reads it; a zero divisor raises D (x / 0), SQRT replaces the cause pair and keeps
// the sticky D, RSQRT of -0 raises I and D, a clean RSQRT clears the cause; ITOF0 chops (2^24 + 3,
// INT32_MAX), ITOF4, FTOI0 truncates and saturates at 2^31, FTOI15, FTOI4 in place on one lane,
// both dropped to VF0 or with no lane; CLIP shifts six bits per instruction into the 24-bit
// history after CTC2 clears it, with |w| as the bound (VF1.w = -0: 0x007FFFFF; VF4.w = -1; VF0.w
// = 1). Every value is worked out in the comments.
RC_TEST(e2e, cop2_div_cvt_clip)
{
	Prog p;
	Asm &a = p.a;
	p.data = le_words({0x3F800000u, 0x40800000u, 0u, 0x80000000u,                 // 0: vf1 (1, 4, 0, -0)
	                   0x01000003u, 0x7FFFFFFFu, 0x80000000u, 16u,                 // 16: vf2 (integers)
	                   0x3FC00000u, 0xBFC00000u, 0x4F000000u, 0x47000000u,         // 32: vf3 (1.5, -1.5, 2^31, 2^15)
	                   0x40000000u, 0xC0000000u, 0x3F000000u, 0xBF800000u});       // 48: vf4 (2, -2, 0.5, -1)
	p.data_memsz = 64;
	a.li(a0, kData);
	a.lqc2(1, 0, a0);
	a.lqc2(2, 16, a0);
	a.lqc2(3, 32, a0);
	a.lqc2(4, 48, a0);
	a.vdiv(1, 0, 1, 1);                              // Q = 1 / 4 = 0.25
	a.vfm_q(Asm::kFMul, Asm::kX, 5, 1);              // vf5.x = 1 * Q = 0.25
	a.cfc2(s0, 22);                                  // 0x3E800000
	a.vdiv(1, 0, 1, 2);                              // 1 / 0: D, Q = 0x7FFFFFFF
	a.cfc2(s1, 16);                                  // 0x820
	a.cfc2(s2, 22);                                  // 0x7FFFFFFF
	a.vsqrt(1, 1);                                   // sqrt(4) = 2: the cause pair cleared, sticky D kept
	a.cfc2(s3, 16);                                  // 0x800
	a.vrsqrt(1, 0, 1, 3);                            // 1 / sqrt(-0): I and D, Q = 0x7FFFFFFF
	a.cfc2(s4, 16);                                  // 0xC30
	a.vrsqrt(1, 0, 1, 1);                            // 1 / sqrt(4) = 0.5, STATUS 0xC00
	a.cfc2(s5, 22);                                  // 0x3F000000
	a.vitof(0, Asm::kXYZW, 6, 2);                    // (2^24 + 2, 0x4EFFFFFF, -2^31, 16.0)
	a.vitof(4, Asm::kW, 7, 2);                       // vf7.w = 16 / 16 = 1.0
	a.vftoi(0, Asm::kXYZW, 8, 3);                    // (1, -1, INT32_MAX, 0x8000)
	a.vftoi(15, Asm::kXYZW, 9, 3);                   // (0xC000, -0xC000, INT32_MAX, 2^30)
	a.vftoi(4, Asm::kY, 3, 3);                       // vf3.y = -24, the other lanes kept
	a.vitof(0, Asm::kXYZW, 0, 2);                    // to VF0: dropped
	a.vftoi(12, 0, 4, 3);                            // no lane: dropped
	a.ctc2(zero, 18);                                // the history cleared
	a.vclipw(4, 1);                                  // bound 0x007FFFFF: +x, -y, +z: 0x19
	a.cfc2(s6, 18);
	a.vclipw(4, 4);                                  // bound 1: +x, -y: (0x19 << 6) | 9 = 0x649
	a.cfc2(s7, 18);
	a.vclipw(4, 0);                                  // VF0.w = 1: 0x19249
	a.vclipw(4, 0);                                  // 0x649249
	a.vclipw(4, 0);                                  // 24 bits: 0x249249
	a.jr(ra);
	a.nop();
	rcpipe::Run r;
	REQUIRE(go("cop2_div_cvt_clip", p, r));
	CHECK_EQ(r.res.reason, RC_RUN_RETURN);
	auto vec = [&](unsigned vf, std::uint32_t x, std::uint32_t y, std::uint32_t z, std::uint32_t w) {
		CHECK_MSG(lane(r, vf, 0) == x && lane(r, vf, 1) == y && lane(r, vf, 2) == z && lane(r, vf, 3) == w,
		          "vf" << vf << ": " << t::hex(lane(r, vf, 0)) << " " << t::hex(lane(r, vf, 1)) << " " << t::hex(lane(r, vf, 2))
		               << " " << t::hex(lane(r, vf, 3)));
	};
	vec(5, 0x3E800000u, 0u, 0u, 0u);
	vec(6, 0x4B800001u, 0x4EFFFFFFu, 0xCF000000u, 0x41800000u);
	vec(7, 0u, 0u, 0u, 0x3F800000u);
	vec(8, 1u, 0xFFFFFFFFu, 0x7FFFFFFFu, 0x8000u);
	vec(9, 0xC000u, 0xFFFF4000u, 0x7FFFFFFFu, 0x40000000u);
	vec(3, 0x3FC00000u, 0xFFFFFFE8u, 0x4F000000u, 0x47000000u);
	vec(0, 0u, 0u, 0u, 0x3F800000u);
	CHECK_EQ(r.ctx.gpr[s0].lo, 0x3E800000u);
	CHECK_EQ(r.ctx.gpr[s1].lo, 0x820u);
	CHECK_EQ(r.ctx.gpr[s2].lo, 0x7FFFFFFFu);
	CHECK_EQ(r.ctx.gpr[s3].lo, 0x800u);
	CHECK_EQ(r.ctx.gpr[s4].lo, 0xC30u);
	CHECK_EQ(r.ctx.gpr[s5].lo, 0x3F000000u);
	CHECK_EQ(r.ctx.gpr[s6].lo, 0x19u);
	CHECK_EQ(r.ctx.gpr[s7].lo, 0x649u);
	CHECK_EQ(r.ctx.vu0.vi[16], 0xC00u);
	CHECK_EQ(r.ctx.vu0.vi[17], 0u);
	CHECK_EQ(r.ctx.vu0.vi[18], 0x249249u);
	CHECK_EQ(r.ctx.vu0.vi[22], 0x3F000000u);
}

// The VU memory ops (VUops.cpp:1204-1345): VU address VI x 16 into VU0 data memory at
// 0x11004000, & 0xFFF (VI 0x101 reaches byte 0x010); LQD/SQD decrement first, LQI/SQI
// increment after, by the 4-bit field, and never VI0 (a 5-bit field of 16 is the documented
// difference: generated code keeps VI0 zero); by lane; ft = 0 skips the
// load but not the step (VLQI and VLQD); the VF field is all 5 bits (VSQI from VF17, VLQI to
// VF18); VISWR writes the halfword zero-extended; VILWR reads the lane VuIlwLaneOffset picks
// (VU.h:200-215).
RC_TEST(e2e, cop2_vu_mem)
{
	Prog p;
	Asm &a = p.a;
	p.data = le_words({0x11111111u, 0x22222222u, 0x33333333u, 0x44444444u,
	                   0xA1A2A3A4u, 0xB1B2B3B4u, 0xC1C2C3C4u, 0xD1D2D3D4u});
	p.data_memsz = 32;
	a.li(a0, kData);
	a.lqc2(1, 0, a0);
	a.lqc2(2, 16, a0);
	set_vi(a, 1, 0x10);
	a.vsqi(Asm::kXYZW, 1, 1);            // [0x100] = vf1, VI1 = 0x11
	a.vsqi(Asm::kX | Asm::kZ, 1, 1);     // [0x110] x, [0x118] z; VI1 = 0x12
	set_vi(a, 2, 0x101);
	a.vsqi(Asm::kW, 1, 2);               // 0x1010 & 0xFFF = 0x010: [0x01C] = w; VI2 = 0x102
	a.vlqd(Asm::kXYZW, 3, 1);            // VI1 = 0x11: vf3 = (0x11111111, 0, 0x33333333, 0)
	set_vi(a, 3, 0x10);
	a.vlqi(Asm::kY | Asm::kW, 4, 3);     // vf4 = (0, 0x22222222, 0, 0x44444444), VI3 = 0x11
	set_vi(a, 4, 0x21);
	a.vsqd(Asm::kY, 1, 4);               // VI4 = 0x20: [0x204] = 0x22222222
	set_vi(a, 6, 0x30);
	set_vi(a, 7, 0x30);
	a.vsqi(Asm::kXYZW, 2, 7);            // [0x300] = vf2; VI7 = 0x31
	set_vi(a, 5, 0x1BEEF);
	a.viswr(Asm::kX, 5, 6);              // [0x300] = 0x0000BEEF (the high halfword 0)
	a.vilwr(Asm::kY, 8, 6);              // lane y: 0xB3B4
	a.vilwr(Asm::kW, 9, 6);              // lane w: 0xD3D4
	a.vilwr(Asm::kXYZW, 10, 6);          // x, y, z: lane (z << 1) | y = w: 0xD3D4
	a.vilwr(Asm::kX | Asm::kZ, 11, 6);   // lane z: 0xC3C4
	a.vilwr(Asm::kX, 12, 6);             // lane x: 0xBEEF
	a.vilwr(0, 13, 6);                   // no lane: w, 0xD3D4
	a.vilwr(Asm::kX, 0, 6);              // to VI0: dropped
	set_vi(a, 14, 0x5);
	a.vlqi(Asm::kXYZW, 0, 14);           // ft = 0: no load, VI14 = 6
	a.vlqi(Asm::kXYZW, 5, 16);           // is field 16: VI0 x 16 = 0, vf5 = [0x000]; VI0 stays 0
	set_vi(a, 15, 0x40);
	a.vsqi(Asm::kXYZW, 1, 31);           // it field 31 = VI15: [0x400 & 0xFFF] ... VI15 = 0x41
	a.vmr32(Asm::kXYZW, 17, 2);          // vf17 = (0xB1.., 0xC1.., 0xD1.., 0xA1..): neither vf1 nor vf2
	a.vsqi(Asm::kXYZW, 17, 14);          // fs 17: [0x060] = vf17 (not vf1); VI14 = 7
	a.vlqd(Asm::kXYZW, 0, 14);           // ft = 0: no load, VI14 = 6 all the same
	a.vlqi(Asm::kXYZW, 18, 14);          // ft 18: vf18 = [0x060] (vf2 untouched); VI14 = 7
	a.jr(ra);
	a.nop();
	rcpipe::Run r;
	REQUIRE(go("cop2_vu_mem", p, r, RcRunConfig{}, rc::TranslateOptions{}, nullptr, RC_RUN_VU0_DATA_BASE, 4096));
	CHECK_EQ(r.res.reason, RC_RUN_RETURN);
	CHECK(mem32(r, 0x100) == 0x11111111u && mem32(r, 0x104) == 0x22222222u && mem32(r, 0x108) == 0x33333333u &&
	      mem32(r, 0x10C) == 0x44444444u);
	CHECK(mem32(r, 0x110) == 0x11111111u && mem32(r, 0x114) == 0u && mem32(r, 0x118) == 0x33333333u &&
	      mem32(r, 0x11C) == 0u);
	CHECK(mem32(r, 0x010) == 0u && mem32(r, 0x01C) == 0x44444444u);
	CHECK(lane(r, 3, 0) == 0x11111111u && lane(r, 3, 1) == 0u && lane(r, 3, 2) == 0x33333333u && lane(r, 3, 3) == 0u);
	CHECK(lane(r, 4, 0) == 0u && lane(r, 4, 1) == 0x22222222u && lane(r, 4, 2) == 0u && lane(r, 4, 3) == 0x44444444u);
	CHECK(mem32(r, 0x200) == 0u && mem32(r, 0x204) == 0x22222222u && mem32(r, 0x208) == 0u);
	CHECK(mem32(r, 0x300) == 0x0000BEEFu && mem32(r, 0x304) == 0xB1B2B3B4u && mem32(r, 0x30C) == 0xD1D2D3D4u);
	CHECK(mem32(r, 0x400) == 0x11111111u && mem32(r, 0x40C) == 0x44444444u);
	CHECK(lane(r, 5, 0) == 0u && lane(r, 5, 3) == 0u);  // [0x000] is zero
	CHECK(mem32(r, 0x060) == 0xB1B2B3B4u && mem32(r, 0x064) == 0xC1C2C3C4u && mem32(r, 0x068) == 0xD1D2D3D4u &&
	      mem32(r, 0x06C) == 0xA1A2A3A4u);
	const std::uint32_t vf2[4] = {0xA1A2A3A4u, 0xB1B2B3B4u, 0xC1C2C3C4u, 0xD1D2D3D4u};
	for (unsigned l = 0; l < 4; ++l)
		CHECK_MSG(lane(r, 18, l) == vf2[(l + 1) & 3] && lane(r, 2, l) == vf2[l],
		          "vf18/vf2 lane " << l << ": " << t::hex(lane(r, 18, l)) << ", " << t::hex(lane(r, 2, l)));
	const std::uint32_t want[16] = {0, 0x11, 0x102, 0x11, 0x20, 0xBEEF, 0x30, 0x31,
	                                0xB3B4, 0xD3D4, 0xD3D4, 0xC3C4, 0xBEEF, 0xD3D4, 0x7, 0x41};
	for (unsigned n = 0; n < 16; ++n)
		CHECK_MSG(r.ctx.vu0.vi[n] == want[n], "vi" << n << ": " << t::hex(r.ctx.vu0.vi[n]) << ", want " << t::hex(want[n]));
}

// VU1's register window (VUops.cpp:1204-1212): a VU memory op whose address has bit 0x4000
// set stops with RC_FATAL_VU1_WINDOW before any effect (no access, no VI step), the budget
// charged up to and with it, as rc-oracle stops; the runner reports the address. A VI of
// 0x3FF, or a D form from 0x400, stays in VU0 memory. The D forms step from VI0 to 0xFFFF.
RC_TEST(e2e, cop2_window)
{
	struct Case {
		const char *name;
		void (*op)(Asm &);
		std::uint32_t vi1;        // VI1, the base register of every case
		std::uint32_t addr;       // the VU address; bit 0x4000 set: the stop
	};
	const Case cases[] = {
		{"cop2_window_lqi", [](Asm &a) { a.vlqi(Asm::kXYZW, 2, 1); }, 0x400, 0x4000},
		{"cop2_window_sqi", [](Asm &a) { a.vsqi(Asm::kXYZW, 2, 1); }, 0x7FF, 0x7FF0},
		{"cop2_window_lqd", [](Asm &a) { a.vlqd(Asm::kXYZW, 2, 1); }, 0x401, 0x4000},
		{"cop2_window_sqd", [](Asm &a) { a.vsqd(Asm::kX, 2, 1); }, 0x800, 0x7FF0},
		{"cop2_window_ilwr", [](Asm &a) { a.vilwr(Asm::kX, 3, 1); }, 0xFFFF, 0xFFFF0},
		{"cop2_window_iswr", [](Asm &a) { a.viswr(Asm::kX, 3, 1); }, 0x400, 0x4000},
		{"cop2_window_ilwr_vi0", [](Asm &a) { a.vilwr(Asm::kX, 0, 1); }, 0x400, 0x4000},
		{"cop2_window_lqd_vi0", [](Asm &a) { a.vlqd(Asm::kXYZW, 2, 0); }, 0, 0xFFFF0},
		{"cop2_window_lqi_3ff", [](Asm &a) { a.vlqi(Asm::kXYZW, 2, 1); }, 0x3FF, 0x3FF0},
		{"cop2_window_sqd_400", [](Asm &a) { a.vsqd(Asm::kXYZW, 2, 1); }, 0x400, 0x3FF0},
	};
	for (int in_slot = 0; in_slot < 2; ++in_slot) {
		for (const Case &k : cases) {
			// In a delay slot: one load, one store, and one that stays in VU0 memory.
			if (in_slot && std::strcmp(k.name, "cop2_window_lqd") != 0 && std::strcmp(k.name, "cop2_window_iswr") != 0 &&
			    std::strcmp(k.name, "cop2_window_lqi_3ff") != 0)
				continue;
			Prog p;
			Asm &a = p.a;
			set_vi(a, 1, k.vi1);
			a.addiu(s0, zero, 1);
			if (in_slot)
				a.b("after");
			a.label("op_at");
			k.op(a);
			a.addiu(s1, zero, 1);
			a.label("after");
			a.jr(ra);
			a.nop();
			rcpipe::Run r;
			const std::string name = std::string(k.name) + (in_slot ? "_slot" : "");
			REQUIRE(go(name.c_str(), p, r));
			const std::string what = name + ": ";
			const bool stops = (k.addr & 0x4000u) != 0;
			if (stops) {
				CHECK_MSG(r.res.reason == RC_RUN_FATAL && r.res.fatal_code == RC_FATAL_VU1_WINDOW, what << "no VU1-window stop");
				CHECK_MSG(r.res.fatal_pc == p.a.addr("op_at"), what << "fatal pc");
				CHECK_MSG(r.res.fatal_aux == k.addr, what << "fatal aux " << t::hex(r.res.fatal_aux));
				CHECK_MSG(r.ctx.vu0.vi[1] == (k.vi1 & 0xFFFFu), what << "VI1 stepped");
				CHECK_MSG(r.ctx.vu0.vi[3] == 0u && r.ctx.vu0.vf[2].lo == 0u, what << "an effect before the stop");
				CHECK_MSG(reg(r, s1) == 0u, what << "ran past the stop");
				CHECK_MSG(r.res.cycles8 == 24u + 8u + (in_slot ? 8u : 0u) + 8u, what << "budget " << r.res.cycles8);
			} else {
				CHECK_MSG(r.res.reason == RC_RUN_RETURN, what << "stopped at " << t::hex(r.res.fatal_pc));
			}
			CHECK_MSG(reg(r, s0) == 1u, what << "s0");
		}
	}
}

// R (VUops.cpp:1369-1410): VRINIT and VRXOR keep 1.0's exponent over 23 bits of a lane, VRGET
// copies R, VRNEXT steps the LFSR (bits 4 and 22 into bit 0) and copies; with ft = 0 ARMSX2
// returns before the step, so R stays (the capture list).
RC_TEST(e2e, cop2_r)
{
	Prog p;
	Asm &a = p.a;
	p.data = le_words({0x12345678u, 0x0u, 0x0u, 0xC1C2C3C4u});
	p.data_memsz = 16;
	a.li(a0, kData);
	a.lqc2(1, 0, a0);
	a.vrinit(1, 0);                      // R = 0x3F800000 | (0x12345678 & 0x7FFFFF) = 0x3FB45678
	a.vrget(Asm::kXYZW, 2);              // vf2 = R in every lane
	a.vrnext(Asm::kX, 3);                // R = 0x3FE8ACF1 (bit 4 set, bit 22 clear)
	a.vrnext(Asm::kX, 0);                // ft = 0: R stays
	a.vrnext(Asm::kY | Asm::kW, 3);      // R = 0x3FD159E2
	a.vrxor(1, 3);                       // R = 0x3F800000 | ((R ^ 0xC1C2C3C4) & 0x7FFFFF) = 0x3F939A26
	a.vrget(Asm::kZ, 4);
	a.vrget(Asm::kXYZW, 0);              // dropped
	a.jr(ra);
	a.nop();
	rcpipe::Run r;
	REQUIRE(go("cop2_r", p, r));
	CHECK(lane(r, 2, 0) == 0x3FB45678u && lane(r, 2, 3) == 0x3FB45678u);
	CHECK_EQ(lane(r, 3, 0), 0x3FE8ACF1u);
	CHECK_EQ(lane(r, 3, 1), 0x3FD159E2u);
	CHECK_EQ(lane(r, 3, 2), 0u);
	CHECK_EQ(lane(r, 3, 3), 0x3FD159E2u);
	CHECK_EQ(lane(r, 4, 2), 0x3F939A26u);
	CHECK_EQ(r.ctx.vu0.vi[20], 0x3F939A26u);
	CHECK_EQ(r.ctx.vu0.vf[0].hi, 0x3F80000000000000ull);
}

// BC2F, BC2T, BC2FL and BC2TL (COP2.cpp:29-69) with CPCOND2 (VPU_STAT bit 8) 0 and 1, from the
// host (cpcond2): taken when the condition holds, the slot runs unless a likely form is not
// taken. The host may stop inside cpcond2 (c->pc = pc + 4, compared after): then not even the
// slot runs. One module, run three times.
RC_TEST(e2e, cop2_bc2)
{
	Prog p;
	Asm &a = p.a;
	const unsigned slot_reg[4] = {t0, t1, t2, t3}, fall_reg[4] = {t4, t5, t6, t7}, target_reg[4] = {s0, s1, s2, s3};
	for (int form = 0; form < 4; ++form) {
		const std::string target = "target" + std::to_string(form);
		a.label("br" + std::to_string(form));
		switch (form) {
		case 0: a.bc2f(target); break;
		case 1: a.bc2t(target); break;
		case 2: a.bc2fl(target); break;
		default: a.bc2tl(target); break;
		}
		a.addiu(slot_reg[form], zero, 1);    // the slot
		a.addiu(fall_reg[form], zero, 1);    // not taken
		a.label(target);
		a.addiu(target_reg[form], zero, 1);
	}
	a.jr(ra);
	a.nop();
	rcpipe::Build b;
	for (int cond = 0; cond < 3; ++cond) {  // 2: the host stops inside cpcond2
		RcRunConfig cfg{};
		cfg.vpu_stat = cond == 1 ? 0x100u : 0u;
		cfg.cop2_stop = cond == 2 ? 1u : 0u;
		rcpipe::Run r;
		if (cond == 0) {
			REQUIRE(go("cop2_bc2", p, r, cfg, rc::TranslateOptions{}, &b));
		} else {
			REQUIRE(rcpipe::run(b, cfg, r));
		}
		const std::string what = "cpcond2 " + std::to_string(cond) + ": ";
		if (cond == 2) {
			CHECK_MSG(r.res.reason == RC_RUN_FATAL && r.res.fatal_code == 0x300u, what << "no stop in cpcond2");
			CHECK_MSG(r.res.fatal_pc == p.a.addr("br0"), what << "fatal pc");
			CHECK_MSG(reg(r, t0) == 0u && reg(r, s0) == 0u && reg(r, t4) == 0u, what << "ran past the stop");
			continue;
		}
		CHECK_MSG(r.res.reason == RC_RUN_RETURN, what << "reason");
		CHECK_MSG(r.res.cop2_calls == 4u, what << "cpcond2 calls " << r.res.cop2_calls);
		const char *const names[4] = {"bc2f", "bc2t", "bc2fl", "bc2tl"};
		for (int form = 0; form < 4; ++form) {
			const bool taken = (form == 0 || form == 2) ? cond == 0 : cond == 1;
			const bool likely = form >= 2;
			CHECK_MSG(reg(r, slot_reg[form]) == ((taken || !likely) ? 1u : 0u), what << names[form] << " slot");
			CHECK_MSG(reg(r, fall_reg[form]) == (taken ? 0u : 1u), what << names[form] << " fall-through");
			CHECK_MSG(reg(r, target_reg[form]) == 1u, what << names[form] << " target");
		}
	}
}

// The host's COP2 calls (rc_abi.h): VCALLMS and VCALLMSR (start address
// (insn >> 6) & 0x7FFF, CMSAR0) and the VU1 kick of CTC2 to CMSAR1 stop the tiny runner with
// fatal 0x200 and 0x201, with c->pc = pc + 4 during the call and a compare after, also in
// a delay slot (where pc + 4 is the slot's successor: the host may only stop); CMSAR1 holds the
// value at the stop. FBRST's resets clear VPU_STAT's bytes; CFC2 of the host's registers reads
// through cop2_read and leaves rt alone when the host stops there.
RC_TEST(e2e, cop2_host)
{
	struct Case {
		const char *name;
		void (*op)(Asm &);
		std::uint32_t code, aux;
	};
	const Case cases[] = {
		{"cop2_vcallms", [](Asm &a) { a.vcallms(0x1234); }, RC_RUN_FATAL_VU0_MICRO, 0x1234},
		{"cop2_vcallmsr", [](Asm &a) { a.vcallmsr(); }, RC_RUN_FATAL_VU0_MICRO, 0x5678},
		{"cop2_kick", [](Asm &a) { a.ctc2(t0, 31); }, RC_RUN_FATAL_VU1_MICRO, 0xABCD},
	};
	for (int in_slot = 0; in_slot < 2; ++in_slot) {
		for (const Case &k : cases) {
			Prog p;
			Asm &a = p.a;
			a.li(t0, 0x0001ABCDu);
			set_vi(a, 27, 0x12345678u);  // CMSAR0 = 0x5678
			a.addiu(s0, zero, 1);
			if (in_slot)
				a.b("after");
			a.label("op_at");
			k.op(a);
			a.addiu(s1, zero, 1);
			a.label("after");
			a.addiu(s2, zero, 1);
			a.jr(ra);
			a.nop();
			rcpipe::Run r;
			const std::string name = std::string(k.name) + (in_slot ? "_slot" : "");
			REQUIRE(go(name.c_str(), p, r));
			const std::string what = name + ": ";
			CHECK_MSG(r.res.reason == RC_RUN_FATAL && r.res.fatal_code == k.code, what << "stop " << t::hex(r.res.fatal_code));
			CHECK_MSG(r.res.fatal_pc == p.a.addr("op_at"), what << "fatal pc");
			CHECK_MSG(r.res.fatal_aux == k.aux, what << "aux " << t::hex(r.res.fatal_aux));
			CHECK_MSG(reg(r, s0) == 1u && reg(r, s1) == 0u && reg(r, s2) == 0u, what << "ran past the stop");
			CHECK_MSG(r.ctx.vu0.vi[31] == (k.code == RC_RUN_FATAL_VU1_MICRO ? 0xABCDu : 0u), what << "CMSAR1");
			CHECK_MSG(r.res.cycles8 == 16u + 24u + 8u + (in_slot ? 8u : 0u) + 8u, what << "budget " << r.res.cycles8);
		}
	}
	{
		Prog p;
		Asm &a = p.a;
		set_vi(a, 28, 0x0C0Eu);      // FBRST 0x0C0C, then the VU0 reset (bit 1): 0x0C00
		a.cfc2(t1, 28);
		a.cfc2(t2, 29);              // VPU_STAT 0x0F0F without its VU0 byte: 0x0F00
		a.bc2t("taken");             // CPCOND2 = VPU_STAT bit 8: taken
		a.nop();
		a.addiu(t3, zero, 1);        // not reached
		a.label("taken");
		a.li(t4, 0x1234u);
		a.label("stop_at");
		a.cfc2(t4, 26);              // TPC; the host stops here (cop2_stop): t4 unchanged
		a.addiu(s1, zero, 1);
		a.jr(ra);
		a.nop();
		RcRunConfig cfg{};
		cfg.vpu_stat = 0x0F0Fu;
		cfg.cop2_stop = 1u << 26;
		rcpipe::Run r;
		REQUIRE(go("cop2_fbrst", p, r, cfg));
		CHECK_EQ(reg(r, t1), 0x0C00u);
		CHECK_EQ(reg(r, t2), 0x0F00u);
		CHECK_EQ(reg(r, t3), 0u);
		CHECK_EQ(r.res.reason, RC_RUN_FATAL);
		CHECK_EQ(r.res.fatal_code, 0x31Au);
		CHECK_EQ(r.res.fatal_pc, p.a.addr("stop_at"));
		CHECK_EQ(reg(r, t4), 0x1234u);
		CHECK_EQ(reg(r, s1), 0u);
	}
}

// ---- Function overrides (translator 0.5.0) ------------------------------

namespace {

// f(a0) = a0 + 100, reached five ways: a direct JAL from another unit, JALR through the
// dispatcher, J from g (a tail call), fall-through from h, and a JAL from k in f's own unit.
// s0-s4 hold the five results.
Prog override_prog()
{
	Prog p;
	Asm &a = p.a;
	prologue(a);
	a.addiu(a0, zero, 5);
	a.jal("f");
	a.nop();
	a.move(s0, v0);
	a.la(t9, "f");
	a.jalr(ra, t9);
	a.nop();
	a.move(s1, v0);
	a.jal("g");
	a.nop();
	a.move(s2, v0);
	a.jal("h");
	a.nop();
	a.move(s3, v0);
	a.addiu(a0, zero, 11);
	a.jal("k");
	a.nop();
	a.move(s4, v0);
	epilogue(a);
	while (a.pc() < 0x00104000u)  // g, h, f and k in the next unit
		a.nop();
	a.label("g");
	a.addiu(a0, zero, 7);
	a.j("f");
	a.nop();
	a.label("h");
	a.addiu(a0, zero, 9);         // falls through into f
	a.label("f");
	a.jr(ra);
	a.addiu(v0, a0, 100);
	a.label("k");
	a.move(t7, ra);
	a.jal("f");
	a.nop();
	a.addiu(v0, v0, 1);
	a.jr(t7);
	a.nop();
	return p;
}

struct OvrState {
	int mode = 0;          // 0: v0 = 2 a0; 1: decline (the translated f runs); 2: the original, then + 1000
	int calls = 0;
	std::uint32_t pc_seen = 0;   // c->pc at the last call (the continuation, $ra)
	std::uint32_t ra_seen = 0;
	const RcModule *mod = nullptr;
	RcOverride *slot = nullptr;
};

int ovr_fn(RcEe *c, std::uint32_t depth, void *user)
{
	OvrState &s = *static_cast<OvrState *>(user);
	++s.calls;
	s.pc_seen = c->pc;
	s.ra_seen = static_cast<std::uint32_t>(c->gpr[31].lo);
	if (s.mode == 1)
		return 1;
	if (s.mode == 2) {  // the translated f through the dispatcher, the slot cleared meanwhile
		const std::uint32_t ret = c->pc;
		const RcOverrideFn keep = s.slot->fn;
		s.slot->fn = nullptr;
		c->pc = s.slot->pc;
		c->xfer_from = s.slot->pc;
		s.mod->dispatch(c, static_cast<std::uint16_t>(RC_XFER_CALL), depth + 1u);
		s.slot->fn = keep;
		if (c->pc != ret)
			return 0;  // the guest unwound: pass it on
		c->gpr[2].lo += 1000u;
		return 0;
	}
	c->gpr[2].lo = 2u * c->gpr[4].lo;
	c->budget -= 8;
	return 0;
}

// Build with f overridden, then run with the slot set as `mode` says (-1: left NULL).
bool run_override(const char *name, int mode, OvrState &s, rcpipe::Run &out)
{
	const Prog p = override_prog();
	rc::TranslateOptions opt;
	opt.analyze.extra_entries.push_back(p.a.addr("f"));  // f is reached through JALR (layer L2)
	opt.overrides.push_back(p.a.addr("f"));
	rcpipe::Build b;
	if (!rcpipe::build(name, p.elf(), opt, b)) {
		t::fail(__FILE__, __LINE__, std::string(name) + ": " + b.log);
		return false;
	}
	RcRun *r = rc_run_create();
	bool ok = r && rc_run_load_module(r, b.module_path.c_str()) == 0 && rc_run_load_elf(r, b.elf_path.c_str()) == 0;
	if (ok) {
		s.mod = rc_run_module(r);
		s.slot = rc_override_find(s.mod, p.a.addr("f"));
		ok = s.slot != nullptr && s.mod->n_ovr == 1u && rc_override_find(s.mod, p.a.addr("g")) == nullptr;
		if (ok && mode >= 0) {
			s.mode = mode;
			s.slot->fn = ovr_fn;
			s.slot->user = &s;
		}
		RcRunConfig cfg{};
		ok = ok && rc_run_go(r, &cfg, 0, &out.res) == 0;
		if (ok)
			out.ctx = *rc_run_ctx(r);
	}
	if (!ok)
		t::fail(__FILE__, __LINE__, std::string(name) + ": " + (r ? rc_run_error(r) : "rc_run_create"));
	rc_run_destroy(r);
	return ok;
}

}  // namespace

// The override replaces f on every path into it; c->pc is the continuation ($ra) at the call,
// and the budget it charges is counted.
RC_TEST(e2e, override_every_path)
{
	OvrState s, n;
	rcpipe::Run r, rn;
	REQUIRE(run_override("override_every_path", 0, s, r));
	CHECK_EQ(r.res.reason, RC_RUN_RETURN);
	CHECK_EQ(s.calls, 5);
	CHECK_EQ(s.pc_seen, s.ra_seen);
	CHECK_EQ(reg(r, s0), 10u);   // JAL from another unit
	CHECK_EQ(reg(r, s1), 10u);   // JALR through the dispatcher
	CHECK_EQ(reg(r, s2), 14u);   // J from g
	CHECK_EQ(reg(r, s3), 18u);   // fall-through from h
	CHECK_EQ(reg(r, s4), 23u);   // JAL from f's own unit, then k adds 1
	CHECK_EQ(reg(r, sp), 0x01FF0000u);
	REQUIRE(run_override("override_every_path_null", -1, n, rn));
	// f's two instructions (jr, addiu) are not run; the override charges 8 units instead
	const std::uint64_t f_cost = rc::info(rc::Op::JR).cost + rc::info(rc::Op::ADDIU).cost;
	CHECK_EQ(rn.res.cycles8 - r.res.cycles8, 5u * (f_cost - 8u));
}

// A NULL slot and a declining override both run the translated f; an override may run the
// translated f itself through the dispatcher.
RC_TEST(e2e, override_null_decline_original)
{
	{
		OvrState s;
		rcpipe::Run r;
		REQUIRE(run_override("override_null", -1, s, r));
		CHECK_EQ(r.res.reason, RC_RUN_RETURN);
		CHECK_EQ(s.calls, 0);
		CHECK_EQ(reg(r, s0), 105u);
		CHECK_EQ(reg(r, s1), 105u);
		CHECK_EQ(reg(r, s2), 107u);
		CHECK_EQ(reg(r, s3), 109u);
		CHECK_EQ(reg(r, s4), 112u);
	}
	{
		OvrState s;
		rcpipe::Run r;
		REQUIRE(run_override("override_decline", 1, s, r));
		CHECK_EQ(r.res.reason, RC_RUN_RETURN);
		CHECK_EQ(s.calls, 5);
		CHECK_EQ(reg(r, s0), 105u);
		CHECK_EQ(reg(r, s2), 107u);
		CHECK_EQ(reg(r, s3), 109u);
		CHECK_EQ(reg(r, s4), 112u);
	}
	{
		OvrState s;
		rcpipe::Run r;
		REQUIRE(run_override("override_original", 2, s, r));
		CHECK_EQ(r.res.reason, RC_RUN_RETURN);
		CHECK_EQ(s.calls, 5);
		CHECK_EQ(reg(r, s0), 1105u);
		CHECK_EQ(reg(r, s1), 1105u);
		CHECK_EQ(reg(r, s2), 1107u);
		CHECK_EQ(reg(r, s3), 1109u);
		CHECK_EQ(reg(r, s4), 1112u);
	}
}

// What rc-codegen writes: the slot table only with --override, one check at the overridden
// address, no new entry, the option in the configuration key; a non-code address is refused.
RC_TEST(e2e, override_codegen)
{
	const Prog p = override_prog();
	const std::uint32_t f = p.a.addr("f");
	rc::TranslateOptions plain;
	plain.analyze.extra_entries.push_back(f);
	rc::TranslateOptions ovr = plain;
	ovr.overrides.push_back(f);
	ovr.overrides.push_back(f);  // duplicates collapse
	rcpipe::Build a, b;
	REQUIRE(rcpipe::build("override_codegen_plain", p.elf(), plain, a));
	REQUIRE(rcpipe::build("override_codegen", p.elf(), ovr, b));
	const std::string ma = rcpipe::read_text(a.gen_dir + "/rc_module.c");
	const std::string mb = rcpipe::read_text(b.gen_dir + "/rc_module.c");
	CHECK(ma.find("rc_ovr") == std::string::npos);
	CHECK(mb.find("RcOverride rc_ovr[1] = {") != std::string::npos);
	CHECK(mb.find("\t0, 0, 0, rc_ovr,\n\t0u, 0u, 0u, 1u,\n") != std::string::npos);
	CHECK_EQ(b.tr->emit.overrides, 1u);
	CHECK(a.tr->config_sha256 != b.tr->config_sha256);
	CHECK_EQ(a.tr->prog.entry_table().size(), b.tr->prog.entry_table().size());
	std::size_t checks = 0;
	for (const auto &u : b.tr->prog.units()) {
		char file[32];
		std::snprintf(file, sizeof file, "/rc_unit_%05X.c", u.first);
		const std::string text = rcpipe::read_text(b.gen_dir + file);
		for (std::size_t at = text.find("rc_ovr[0].fn != 0"); at != std::string::npos; at = text.find("rc_ovr[0].fn != 0", at + 1))
			++checks;
	}
	CHECK_EQ(checks, 1u);

	// An override needs translated code at its address (here: the data segment).
	Prog q = override_prog();
	q.data = std::vector<std::uint8_t>(16, 0);
	rc::TranslateOptions bad;
	bad.overrides.push_back(kData);
	rcpipe::Build c;
	CHECK(!rcpipe::build("override_codegen_bad", q.elf(), bad, c));
	CHECK(c.log.find("--override") != std::string::npos);
}
