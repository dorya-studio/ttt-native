// SPDX-License-Identifier: GPL-3.0-or-later
//
// R5900 (EE) instruction decoder: every instruction of the EE Core, including MMI, COP0, COP1
// and COP2 macro mode, from the EE Core Instruction Set Manual and the
// VU User's Manual (r5900_ops.inl names the sections).
#pragma once

#include <cstdint>
#include <string>

namespace rc {

enum class Unit : std::uint8_t { NONE, EE, COP0, FPU, MMI, VU0 };

enum class Fmt : std::uint8_t {
	NONE, CODE, CACHE, JMP, RS, RD, JALR, B2, B1, B0, RSI, RSRT, R3, IMM, IMMU, LUI, SH, SHV,
	MEM, FMEM, VMEM, RDRS, RDRT, PMFHL, C0MOV, F_RT_FS, F3, F2, FST, FSQRT, C2MOV, V3, V2, VA,
	VI3, VIADDI, VCALLMS
};

enum OpFlag : std::uint32_t {
	F_BRANCH = 1u << 0,   // PC-relative conditional branch (has a delay slot)
	F_LIKELY = 1u << 1,   // branch-likely: the delay slot runs only when taken
	F_LINK = 1u << 2,     // writes a return address ($ra, or rd for JALR)
	F_JUMP = 1u << 3,     // J/JAL: absolute target in the 256 MiB region (has a delay slot)
	F_JREG = 1u << 4,     // JR/JALR: target from a register (has a delay slot)
	F_CALL = 1u << 5,     // a call: its pc+8 is a return point
	F_STOP = 1u << 6,     // no fall-through
	F_SYSCALL = 1u << 7,
	F_LOAD = 1u << 8,
	F_STORE = 1u << 9,
	F_RESERVED = 1u << 10,
};

enum class Op : std::uint16_t {
#define X(name, unit, cycles, flags, fmt) name,
#include "r5900_ops.inl"
#undef X
	Count
};

struct OpInfo {
	const char *name;     // the manual's mnemonic, '.' written as '_' (r5900_ops.inl)
	Unit unit;
	std::uint16_t cost;   // 1/8-cycle units: 8 x the issue cycles of r5900_ops.inl
	std::uint32_t flags;  // OpFlag
	Fmt fmt;
};

const OpInfo &info(Op op);
inline const char *name(Op op) { return info(op).name; }
constexpr std::size_t kOpCount = static_cast<std::size_t>(Op::Count);

// Decodes one instruction word by the manuals' encoding tables (r5900.cpp lists the few places
// where a reserved encoding decodes as a neighbouring instruction).
Op decode(std::uint32_t word);

struct Insn {
	std::uint32_t pc = 0;
	std::uint32_t word = 0;
	Op op = Op::Unknown;

	Insn() = default;
	Insn(std::uint32_t pc_, std::uint32_t word_) : pc(pc_), word(word_), op(decode(word_)) {}

	const OpInfo &inf() const { return info(op); }
	std::uint32_t flags() const { return inf().flags; }
	bool has(std::uint32_t f) const { return (flags() & f) != 0; }
	bool has_delay_slot() const { return has(F_BRANCH | F_JUMP | F_JREG); }

	unsigned rs() const { return (word >> 21) & 31u; }
	unsigned rt() const { return (word >> 16) & 31u; }
	unsigned rd() const { return (word >> 11) & 31u; }
	unsigned sa() const { return (word >> 6) & 31u; }
	unsigned funct() const { return word & 63u; }
	std::uint32_t uimm() const { return word & 0xFFFFu; }
	std::int32_t simm() const { return static_cast<std::int16_t>(word & 0xFFFFu); }
	// A branch targets the delay slot's address plus offset * 4; J/JAL keep the top 4 bits of
	// the delay slot's address (EE Core Instruction Set Manual, BEQ and J).
	std::uint32_t branch_target() const { return pc + 4u + (static_cast<std::uint32_t>(simm()) << 2); }
	std::uint32_t jump_target() const { return ((pc + 4u) & 0xF0000000u) | ((word & 0x03FFFFFFu) << 2); }
	// The direct target of a branch or J/JAL; undefined for other instructions.
	std::uint32_t target() const { return has(F_JUMP) ? jump_target() : branch_target(); }
};

// One line of disassembly, for comments in generated code and for diagnostics
// ("addiu sp, sp, -32"). Names are the ops' names lower-cased, '_' printed as '.'.
std::string disasm(const Insn &insn);

// ABI register names ($zero ... $ra) without the dollar sign.
const char *gpr_name(unsigned r);

}  // namespace rc
