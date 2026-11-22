// SPDX-License-Identifier: GPL-3.0-or-later
//
// Our own small R5900 assembler for test programs (H2: generated data only): instruction
// encoders, labels with branch/jump/address fix-ups, and an ELF32 writer. Encodings follow
// the MIPS III / R5900 formats; the decoder tests check them against ARMSX2's encoder
// (harness/MipsEncode.h) when ARMSX2 is available.
#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace mipsasm {

enum Reg : unsigned {
	zero, at, v0, v1, a0, a1, a2, a3, t0, t1, t2, t3, t4, t5, t6, t7,
	s0, s1, s2, s3, s4, s5, s6, s7, t8, t9, k0, k1, gp, sp, fp, ra
};

constexpr std::uint32_t R(std::uint32_t op, unsigned rs, unsigned rt, unsigned rd, unsigned sa, unsigned fn)
{
	return (op << 26) | ((rs & 31u) << 21) | ((rt & 31u) << 16) | ((rd & 31u) << 11) | ((sa & 31u) << 6) | (fn & 63u);
}
constexpr std::uint32_t I(std::uint32_t op, unsigned rs, unsigned rt, std::uint32_t imm)
{
	return (op << 26) | ((rs & 31u) << 21) | ((rt & 31u) << 16) | (imm & 0xFFFFu);
}

class Asm {
public:
	explicit Asm(std::uint32_t base = 0x00100000u) : base_(base) {}

	std::uint32_t pc() const { return base_ + static_cast<std::uint32_t>(4 * words_.size()); }
	void w(std::uint32_t word) { words_.push_back(word); }
	void label(const std::string &name);
	std::uint32_t addr(const std::string &name) const;
	std::vector<std::uint32_t> finish() const;   // resolves fix-ups; throws on unknown labels

	// ---- ALU ----
	void nop() { w(0); }
	void addiu(unsigned rt, unsigned rs, int imm) { w(I(9, rs, rt, static_cast<std::uint32_t>(imm))); }
	void addi(unsigned rt, unsigned rs, int imm) { w(I(8, rs, rt, static_cast<std::uint32_t>(imm))); }
	void daddiu(unsigned rt, unsigned rs, int imm) { w(I(25, rs, rt, static_cast<std::uint32_t>(imm))); }
	void daddi(unsigned rt, unsigned rs, int imm) { w(I(24, rs, rt, static_cast<std::uint32_t>(imm))); }
	void slti(unsigned rt, unsigned rs, int imm) { w(I(10, rs, rt, static_cast<std::uint32_t>(imm))); }
	void sltiu(unsigned rt, unsigned rs, int imm) { w(I(11, rs, rt, static_cast<std::uint32_t>(imm))); }
	void andi(unsigned rt, unsigned rs, std::uint32_t imm) { w(I(12, rs, rt, imm)); }
	void ori(unsigned rt, unsigned rs, std::uint32_t imm) { w(I(13, rs, rt, imm)); }
	void xori(unsigned rt, unsigned rs, std::uint32_t imm) { w(I(14, rs, rt, imm)); }
	void lui(unsigned rt, std::uint32_t imm) { w(I(15, 0, rt, imm)); }
	void li(unsigned rt, std::uint32_t v) { lui(rt, v >> 16); ori(rt, rt, v & 0xFFFFu); }
	void la(unsigned rt, const std::string &label);
	void spec(unsigned fn, unsigned rd, unsigned rs, unsigned rt, unsigned sa = 0) { w(R(0, rs, rt, rd, sa, fn)); }
	void addu(unsigned rd, unsigned rs, unsigned rt) { spec(0x21, rd, rs, rt); }
	void add(unsigned rd, unsigned rs, unsigned rt) { spec(0x20, rd, rs, rt); }
	void subu(unsigned rd, unsigned rs, unsigned rt) { spec(0x23, rd, rs, rt); }
	void sub(unsigned rd, unsigned rs, unsigned rt) { spec(0x22, rd, rs, rt); }
	void and_(unsigned rd, unsigned rs, unsigned rt) { spec(0x24, rd, rs, rt); }
	void or_(unsigned rd, unsigned rs, unsigned rt) { spec(0x25, rd, rs, rt); }
	void xor_(unsigned rd, unsigned rs, unsigned rt) { spec(0x26, rd, rs, rt); }
	void nor(unsigned rd, unsigned rs, unsigned rt) { spec(0x27, rd, rs, rt); }
	void slt(unsigned rd, unsigned rs, unsigned rt) { spec(0x2A, rd, rs, rt); }
	void sltu(unsigned rd, unsigned rs, unsigned rt) { spec(0x2B, rd, rs, rt); }
	void dadd(unsigned rd, unsigned rs, unsigned rt) { spec(0x2C, rd, rs, rt); }
	void daddu(unsigned rd, unsigned rs, unsigned rt) { spec(0x2D, rd, rs, rt); }
	void dsub(unsigned rd, unsigned rs, unsigned rt) { spec(0x2E, rd, rs, rt); }
	void dsubu(unsigned rd, unsigned rs, unsigned rt) { spec(0x2F, rd, rs, rt); }
	void move(unsigned rd, unsigned rs) { daddu(rd, rs, zero); }
	void sll(unsigned rd, unsigned rt, unsigned sa) { spec(0x00, rd, 0, rt, sa); }
	void srl(unsigned rd, unsigned rt, unsigned sa) { spec(0x02, rd, 0, rt, sa); }
	void sra(unsigned rd, unsigned rt, unsigned sa) { spec(0x03, rd, 0, rt, sa); }
	void sllv(unsigned rd, unsigned rt, unsigned rs) { spec(0x04, rd, rs, rt); }
	void srlv(unsigned rd, unsigned rt, unsigned rs) { spec(0x06, rd, rs, rt); }
	void srav(unsigned rd, unsigned rt, unsigned rs) { spec(0x07, rd, rs, rt); }
	void dsllv(unsigned rd, unsigned rt, unsigned rs) { spec(0x14, rd, rs, rt); }
	void dsrlv(unsigned rd, unsigned rt, unsigned rs) { spec(0x16, rd, rs, rt); }
	void dsrav(unsigned rd, unsigned rt, unsigned rs) { spec(0x17, rd, rs, rt); }
	void dsll(unsigned rd, unsigned rt, unsigned sa) { spec(0x38, rd, 0, rt, sa); }
	void dsrl(unsigned rd, unsigned rt, unsigned sa) { spec(0x3A, rd, 0, rt, sa); }
	void dsra(unsigned rd, unsigned rt, unsigned sa) { spec(0x3B, rd, 0, rt, sa); }
	void dsll32(unsigned rd, unsigned rt, unsigned sa) { spec(0x3C, rd, 0, rt, sa); }
	void dsrl32(unsigned rd, unsigned rt, unsigned sa) { spec(0x3E, rd, 0, rt, sa); }
	void dsra32(unsigned rd, unsigned rt, unsigned sa) { spec(0x3F, rd, 0, rt, sa); }
	void movz(unsigned rd, unsigned rs, unsigned rt) { spec(0x0A, rd, rs, rt); }
	void movn(unsigned rd, unsigned rs, unsigned rt) { spec(0x0B, rd, rs, rt); }

	// ---- HI/LO, pipe 1, SA ----
	void mfhi(unsigned rd) { spec(0x10, rd, 0, 0); }
	void mthi(unsigned rs) { spec(0x11, 0, rs, 0); }
	void mflo(unsigned rd) { spec(0x12, rd, 0, 0); }
	void mtlo(unsigned rs) { spec(0x13, 0, rs, 0); }
	void mult(unsigned rd, unsigned rs, unsigned rt) { spec(0x18, rd, rs, rt); }
	void multu(unsigned rd, unsigned rs, unsigned rt) { spec(0x19, rd, rs, rt); }
	void div(unsigned rs, unsigned rt) { spec(0x1A, 0, rs, rt); }
	void divu(unsigned rs, unsigned rt) { spec(0x1B, 0, rs, rt); }
	void mmi(unsigned fn, unsigned rd, unsigned rs, unsigned rt, unsigned sa = 0) { w(R(0x1C, rs, rt, rd, sa, fn)); }
	void madd(unsigned rd, unsigned rs, unsigned rt) { mmi(0x00, rd, rs, rt); }
	void maddu(unsigned rd, unsigned rs, unsigned rt) { mmi(0x01, rd, rs, rt); }
	void mfhi1(unsigned rd) { mmi(0x10, rd, 0, 0); }
	void mthi1(unsigned rs) { mmi(0x11, 0, rs, 0); }
	void mflo1(unsigned rd) { mmi(0x12, rd, 0, 0); }
	void mtlo1(unsigned rs) { mmi(0x13, 0, rs, 0); }
	void mult1(unsigned rd, unsigned rs, unsigned rt) { mmi(0x18, rd, rs, rt); }
	void multu1(unsigned rd, unsigned rs, unsigned rt) { mmi(0x19, rd, rs, rt); }
	void div1(unsigned rs, unsigned rt) { mmi(0x1A, 0, rs, rt); }
	void divu1(unsigned rs, unsigned rt) { mmi(0x1B, 0, rs, rt); }
	void madd1(unsigned rd, unsigned rs, unsigned rt) { mmi(0x20, rd, rs, rt); }
	void maddu1(unsigned rd, unsigned rs, unsigned rt) { mmi(0x21, rd, rs, rt); }
	void mfsa(unsigned rd) { spec(0x28, rd, 0, 0); }
	void mtsa(unsigned rs) { spec(0x29, 0, rs, 0); }
	void mtsab(unsigned rs, int imm) { w(I(1, rs, 0x18, static_cast<std::uint32_t>(imm))); }
	void mtsah(unsigned rs, int imm) { w(I(1, rs, 0x19, static_cast<std::uint32_t>(imm))); }

	// ---- memory ----
	void mem(std::uint32_t op, unsigned rt, int off, unsigned base) { w(I(op, base, rt, static_cast<std::uint32_t>(off))); }
	void lb(unsigned rt, int off, unsigned b) { mem(0x20, rt, off, b); }
	void lh(unsigned rt, int off, unsigned b) { mem(0x21, rt, off, b); }
	void lwl(unsigned rt, int off, unsigned b) { mem(0x22, rt, off, b); }
	void lw(unsigned rt, int off, unsigned b) { mem(0x23, rt, off, b); }
	void lbu(unsigned rt, int off, unsigned b) { mem(0x24, rt, off, b); }
	void lhu(unsigned rt, int off, unsigned b) { mem(0x25, rt, off, b); }
	void lwr(unsigned rt, int off, unsigned b) { mem(0x26, rt, off, b); }
	void lwu(unsigned rt, int off, unsigned b) { mem(0x27, rt, off, b); }
	void ldl(unsigned rt, int off, unsigned b) { mem(0x1A, rt, off, b); }
	void ldr(unsigned rt, int off, unsigned b) { mem(0x1B, rt, off, b); }
	void lq(unsigned rt, int off, unsigned b) { mem(0x1E, rt, off, b); }
	void sq(unsigned rt, int off, unsigned b) { mem(0x1F, rt, off, b); }
	void ld(unsigned rt, int off, unsigned b) { mem(0x37, rt, off, b); }
	void sb(unsigned rt, int off, unsigned b) { mem(0x28, rt, off, b); }
	void sh(unsigned rt, int off, unsigned b) { mem(0x29, rt, off, b); }
	void swl(unsigned rt, int off, unsigned b) { mem(0x2A, rt, off, b); }
	void sw(unsigned rt, int off, unsigned b) { mem(0x2B, rt, off, b); }
	void sdl(unsigned rt, int off, unsigned b) { mem(0x2C, rt, off, b); }
	void sdr(unsigned rt, int off, unsigned b) { mem(0x2D, rt, off, b); }
	void swr(unsigned rt, int off, unsigned b) { mem(0x2E, rt, off, b); }
	void sd(unsigned rt, int off, unsigned b) { mem(0x3F, rt, off, b); }
	void lwc1(unsigned ft, int off, unsigned b) { mem(0x31, ft, off, b); }
	void swc1(unsigned ft, int off, unsigned b) { mem(0x39, ft, off, b); }

	// ---- control (label targets) ----
	void branch(std::uint32_t word, const std::string &target);  // 16-bit offset fix-up
	void beq(unsigned rs, unsigned rt, const std::string &l) { branch(I(4, rs, rt, 0), l); }
	void bne(unsigned rs, unsigned rt, const std::string &l) { branch(I(5, rs, rt, 0), l); }
	void blez(unsigned rs, const std::string &l) { branch(I(6, rs, 0, 0), l); }
	void bgtz(unsigned rs, const std::string &l) { branch(I(7, rs, 0, 0), l); }
	void beql(unsigned rs, unsigned rt, const std::string &l) { branch(I(20, rs, rt, 0), l); }
	void bnel(unsigned rs, unsigned rt, const std::string &l) { branch(I(21, rs, rt, 0), l); }
	void blezl(unsigned rs, const std::string &l) { branch(I(22, rs, 0, 0), l); }
	void bgtzl(unsigned rs, const std::string &l) { branch(I(23, rs, 0, 0), l); }
	void bltz(unsigned rs, const std::string &l) { branch(I(1, rs, 0x00, 0), l); }
	void bgez(unsigned rs, const std::string &l) { branch(I(1, rs, 0x01, 0), l); }
	void bltzl(unsigned rs, const std::string &l) { branch(I(1, rs, 0x02, 0), l); }
	void bgezl(unsigned rs, const std::string &l) { branch(I(1, rs, 0x03, 0), l); }
	void bltzal(unsigned rs, const std::string &l) { branch(I(1, rs, 0x10, 0), l); }
	void bgezal(unsigned rs, const std::string &l) { branch(I(1, rs, 0x11, 0), l); }
	void bltzall(unsigned rs, const std::string &l) { branch(I(1, rs, 0x12, 0), l); }
	void bgezall(unsigned rs, const std::string &l) { branch(I(1, rs, 0x13, 0), l); }
	void bc0f(const std::string &l) { branch(I(0x10, 8, 0, 0), l); }
	void bc0t(const std::string &l) { branch(I(0x10, 8, 1, 0), l); }
	void bc1f(const std::string &l) { branch(I(0x11, 8, 0, 0), l); }
	void bc1t(const std::string &l) { branch(I(0x11, 8, 1, 0), l); }
	void bc1fl(const std::string &l) { branch(I(0x11, 8, 2, 0), l); }
	void bc1tl(const std::string &l) { branch(I(0x11, 8, 3, 0), l); }
	void b(const std::string &l) { beq(zero, zero, l); }
	void j(const std::string &l);
	void jal(const std::string &l);
	void j_abs(std::uint32_t target) { w((2u << 26) | ((target >> 2) & 0x03FFFFFFu)); }
	void jal_abs(std::uint32_t target) { w((3u << 26) | ((target >> 2) & 0x03FFFFFFu)); }
	void jr(unsigned rs) { spec(0x08, 0, rs, 0); }
	void jalr(unsigned rd, unsigned rs) { spec(0x09, rd, rs, 0); }
	void syscall() { spec(0x0C, 0, 0, 0); }
	void brk() { spec(0x0D, 0, 0, 0); }
	void sync() { spec(0x0F, 0, 0, 0); }
	void teq(unsigned rs, unsigned rt) { spec(0x34, 0, rs, rt); }
	void tne(unsigned rs, unsigned rt) { spec(0x36, 0, rs, rt); }

	// ---- COP0 / COP1 subset ----
	void mfc0(unsigned rt, unsigned rd) { w(R(0x10, 0, rt, rd, 0, 0)); }
	void mtc0(unsigned rt, unsigned rd) { w(R(0x10, 4, rt, rd, 0, 0)); }
	void ei() { w(R(0x10, 0x10, 0, 0, 0, 0x38)); }
	void di() { w(R(0x10, 0x10, 0, 0, 0, 0x39)); }
	void mfc1(unsigned rt, unsigned fs) { w(R(0x11, 0, rt, fs, 0, 0)); }
	void mtc1(unsigned rt, unsigned fs) { w(R(0x11, 4, rt, fs, 0, 0)); }
	void c_eq_s(unsigned fs, unsigned ft) { w(R(0x11, 0x10, ft, fs, 0, 0x32)); }
	void c_lt_s(unsigned fs, unsigned ft) { w(R(0x11, 0x10, ft, fs, 0, 0x34)); }
	void c_le_s(unsigned fs, unsigned ft) { w(R(0x11, 0x10, ft, fs, 0, 0x36)); }
	void c_f_s(unsigned fs, unsigned ft) { w(R(0x11, 0x10, ft, fs, 0, 0x30)); }
	void add_s(unsigned fd, unsigned fs, unsigned ft) { w(R(0x11, 0x10, ft, fs, fd, 0x00)); }

	// ---- COP2, VU0 macro mode (the field layout of VUops.cpp:57-67; the words GNU as -march=r5900
	// writes, checked by decoder.cop2_encoders) ----
	// dest: x = 8, y = 4, z = 2, w = 1 (bits 21-24); fsf (VMTIR, VRINIT, VRXOR): x 0 ... w 3.
	static constexpr unsigned kX = 8, kY = 4, kZ = 2, kW = 1, kXYZW = 15;
	void cop2s1(unsigned dest, unsigned ft, unsigned fs, unsigned fd, unsigned funct)
	{
		w((0x12u << 26) | (1u << 25) | ((dest & 15u) << 21) | ((ft & 31u) << 16) | ((fs & 31u) << 11) | ((fd & 31u) << 6) | (funct & 63u));
	}
	// COP2_SPECIAL2 slot idx (Int_COP2SPECIAL2PrintTable, (w & 3) | ((w >> 4) & 0x7C)).
	void cop2s2(unsigned dest, unsigned ft, unsigned fs, unsigned idx)
	{
		w((0x12u << 26) | (1u << 25) | ((dest & 15u) << 21) | ((ft & 31u) << 16) | ((fs & 31u) << 11) | (((idx >> 2) & 31u) << 6) |
		  0x3Cu | (idx & 3u));
	}
	void qmfc2(unsigned rt, unsigned fs, bool i = false) { w(R(0x12, 1, rt, fs, 0, 0) | (i ? 1u : 0u)); }
	void cfc2(unsigned rt, unsigned is, bool i = false) { w(R(0x12, 2, rt, is, 0, 0) | (i ? 1u : 0u)); }
	void qmtc2(unsigned rt, unsigned fs, bool i = false) { w(R(0x12, 5, rt, fs, 0, 0) | (i ? 1u : 0u)); }
	void ctc2(unsigned rt, unsigned is, bool i = false) { w(R(0x12, 6, rt, is, 0, 0) | (i ? 1u : 0u)); }
	void lqc2(unsigned ft, int off, unsigned b) { mem(0x36, ft, off, b); }
	void sqc2(unsigned ft, int off, unsigned b) { mem(0x3E, ft, off, b); }
	void bc2f(const std::string &l) { branch(I(0x12, 8, 0, 0), l); }
	void bc2t(const std::string &l) { branch(I(0x12, 8, 1, 0), l); }
	void bc2fl(const std::string &l) { branch(I(0x12, 8, 2, 0), l); }
	void bc2tl(const std::string &l) { branch(I(0x12, 8, 3, 0), l); }
	void viadd(unsigned id, unsigned is, unsigned it) { cop2s1(0, it, is, id, 0x30); }
	void visub(unsigned id, unsigned is, unsigned it) { cop2s1(0, it, is, id, 0x31); }
	void viaddi(unsigned it, unsigned is, int imm5) { cop2s1(0, it, is, static_cast<unsigned>(imm5) & 31u, 0x32); }
	void viand(unsigned id, unsigned is, unsigned it) { cop2s1(0, it, is, id, 0x34); }
	void vior(unsigned id, unsigned is, unsigned it) { cop2s1(0, it, is, id, 0x35); }
	void vcallms(unsigned imm15) { w((0x12u << 26) | (1u << 25) | ((imm15 & 0x7FFFu) << 6) | 0x38u); }
	void vcallmsr() { cop2s1(0, 0, 27, 0, 0x39); }
	void vmove(unsigned dest, unsigned ft, unsigned fs) { cop2s2(dest, ft, fs, 0x30); }
	void vmr32(unsigned dest, unsigned ft, unsigned fs) { cop2s2(dest, ft, fs, 0x31); }
	void vlqi(unsigned dest, unsigned ft, unsigned is) { cop2s2(dest, ft, is, 0x34); }
	void vsqi(unsigned dest, unsigned fs, unsigned it) { cop2s2(dest, it, fs, 0x35); }
	void vlqd(unsigned dest, unsigned ft, unsigned is) { cop2s2(dest, ft, is, 0x36); }
	void vsqd(unsigned dest, unsigned fs, unsigned it) { cop2s2(dest, it, fs, 0x37); }
	void vwaitq() { cop2s2(0, 0, 0, 0x3B); }
	void vmtir(unsigned it, unsigned fs, unsigned fsf) { cop2s2(fsf, it, fs, 0x3C); }
	void vmfir(unsigned dest, unsigned ft, unsigned is) { cop2s2(dest, ft, is, 0x3D); }
	void vilwr(unsigned dest, unsigned it, unsigned is) { cop2s2(dest, it, is, 0x3E); }
	void viswr(unsigned dest, unsigned it, unsigned is) { cop2s2(dest, it, is, 0x3F); }
	void vrnext(unsigned dest, unsigned ft) { cop2s2(dest, ft, 0, 0x40); }
	void vrget(unsigned dest, unsigned ft) { cop2s2(dest, ft, 0, 0x41); }
	void vrinit(unsigned fs, unsigned fsf) { cop2s2(fsf, 0, fs, 0x42); }
	void vrxor(unsigned fs, unsigned fsf) { cop2s2(fsf, 0, fs, 0x43); }
	void vnop() { cop2s2(0, 0, 0, 0x2F); }
	// FMAC (translator 0.4.1): families, then the plain, bc (0 = x ... 3 = w), i and q forms
	// writing fd, and the A forms writing ACC (the SPECIAL2 slots), as ARMSX2's tables place them
	// (R5900OpcodeTables.cpp:713-740). MAX and MINI have no q or A forms.
	enum Fam : unsigned { kFAdd, kFSub, kFMul, kFMadd, kFMsub, kFMax, kFMini };
	static unsigned fam_plain(Fam f) { static const unsigned v[] = {0x28, 0x2C, 0x2A, 0x29, 0x2D, 0x2B, 0x2F}; return v[f]; }
	static unsigned fam_bc(Fam f) { static const unsigned v[] = {0x00, 0x04, 0x18, 0x08, 0x0C, 0x10, 0x14}; return v[f]; }
	static unsigned fam_i(Fam f) { static const unsigned v[] = {0x22, 0x26, 0x1E, 0x23, 0x27, 0x1D, 0x1F}; return v[f]; }
	static unsigned fam_q(Fam f) { static const unsigned v[] = {0x20, 0x24, 0x1C, 0x21, 0x25}; return v[f]; }
	void vfm(Fam f, unsigned dest, unsigned fd, unsigned fs, unsigned ft) { cop2s1(dest, ft, fs, fd, fam_plain(f)); }
	void vfm_bc(Fam f, unsigned bc, unsigned dest, unsigned fd, unsigned fs, unsigned ft) { cop2s1(dest, ft, fs, fd, fam_bc(f) + (bc & 3u)); }
	void vfm_i(Fam f, unsigned dest, unsigned fd, unsigned fs) { cop2s1(dest, 0, fs, fd, fam_i(f)); }
	void vfm_q(Fam f, unsigned dest, unsigned fd, unsigned fs) { cop2s1(dest, 0, fs, fd, fam_q(f)); }
	void vfma(Fam f, unsigned dest, unsigned fs, unsigned ft) { cop2s2(dest, ft, fs, fam_plain(f)); }
	void vfma_bc(Fam f, unsigned bc, unsigned dest, unsigned fs, unsigned ft) { cop2s2(dest, ft, fs, fam_bc(f) + (bc & 3u)); }
	void vfma_i(Fam f, unsigned dest, unsigned fs) { cop2s2(dest, 0, fs, fam_i(f)); }
	void vfma_q(Fam f, unsigned dest, unsigned fs) { cop2s2(dest, 0, fs, fam_q(f)); }
	void vopmula(unsigned dest, unsigned fs, unsigned ft) { cop2s2(dest, ft, fs, 0x2E); }
	void vopmsub(unsigned dest, unsigned fd, unsigned fs, unsigned ft) { cop2s1(dest, ft, fs, fd, 0x2E); }
	void vabs(unsigned dest, unsigned ft, unsigned fs) { cop2s2(dest, ft, fs, 0x1D); }
	// The divide unit, the conversions and CLIP (translator 0.4.2; SPECIAL2 slots 0x38-0x3A,
	// 0x10-0x17, 0x1F). fsf/ftf: x 0 ... w 3, in the dest field's bits 21-22 and 23-24 (for vsqrt,
	// which reads no fs, GNU as writes fsf 1). k of ITOF/FTOI: 0, 4, 12 or 15.
	void vdiv(unsigned fs, unsigned fsf, unsigned ft, unsigned ftf) { cop2s2((fsf & 3u) | ((ftf & 3u) << 2), ft, fs, 0x38); }
	void vsqrt(unsigned ft, unsigned ftf) { cop2s2(1u | ((ftf & 3u) << 2), ft, 0, 0x39); }
	void vrsqrt(unsigned fs, unsigned fsf, unsigned ft, unsigned ftf) { cop2s2((fsf & 3u) | ((ftf & 3u) << 2), ft, fs, 0x3A); }
	static unsigned cvt_slot(unsigned k) { return k == 0 ? 0u : k == 4 ? 1u : k == 12 ? 2u : 3u; }
	void vitof(unsigned k, unsigned dest, unsigned ft, unsigned fs) { cop2s2(dest, ft, fs, 0x10 + cvt_slot(k)); }
	void vftoi(unsigned k, unsigned dest, unsigned ft, unsigned fs) { cop2s2(dest, ft, fs, 0x14 + cvt_slot(k)); }
	void vclipw(unsigned fs, unsigned ft) { cop2s2(kX | kY | kZ, ft, fs, 0x1F); }

	// Exit(code): the EE kernel's Exit syscall ($v1 = 4), as our F0 crt0 uses it.
	void exit_with(unsigned code_reg)
	{
		move(a0, code_reg);
		addiu(v1, zero, 4);
		syscall();
	}

private:
	enum class Fix { Branch, Jump, Hi, Lo };
	struct Fixup {
		std::size_t index;
		std::string label;
		Fix kind;
	};
	std::uint32_t base_;
	std::vector<std::uint32_t> words_;
	std::map<std::string, std::uint32_t> labels_;
	std::vector<Fixup> fixups_;
};

struct ElfSeg {
	std::uint32_t vaddr = 0;
	std::vector<std::uint8_t> bytes;
	std::uint32_t memsz = 0;   // 0: bytes.size()
	std::uint32_t flags = 5;   // PF_R | PF_X
};

std::vector<std::uint8_t> to_bytes(const std::vector<std::uint32_t> &words);
// An ELF32 LE EM_MIPS ET_EXEC file with one PT_LOAD per segment (no sections).
std::vector<std::uint8_t> make_elf(std::uint32_t entry, const std::vector<ElfSeg> &segs);

}  // namespace mipsasm
