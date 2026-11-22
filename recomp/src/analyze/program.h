// SPDX-License-Identifier: GPL-3.0-or-later
//
// Entry discovery and unit layout.
//
// Seeds (layer L0 of DESIGN-v3/R2 4.4): the ELF entry point, function symbols when present,
// and extra entries (learned misses fed back by the host, or given on the command line).
// Layer L1, recursive descent: follow fall-through, branch and J targets, JAL/BxxAL targets
// (new entries) and stop at JR, ERET and reserved opcodes. Every return point (pc + 8 after a
// call), every resume point after SYSCALL (pc + 4), every target of a backward branch (a
// checkpoint may unwind there), and every address entered from another unit becomes an entry,
// so the dispatcher can always resume there. Jump tables, address constants, prologue scans
// and the tentative-decode gate (L2-L5) are later work (N4).
#pragma once

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "elf.h"
#include "r5900.h"

namespace rc {

constexpr std::uint32_t kUnitShift = 14;                 // 16 KiB windows
constexpr std::uint32_t kUnitBytes = 1u << kUnitShift;

inline std::uint32_t unit_window(std::uint32_t addr) { return addr >> kUnitShift; }

// What the delay slot of a branch or jump A holds.
enum class SlotKind : std::uint8_t {
	Plain,     // an ordinary instruction (a reserved word included: it traps as RESERVED)
	Transfer,  // a branch or jump B under an A with a static target: the EE runs B, with A's
	           // target (A taken) or A's pc + 8 (A not taken) as B's delay slot
	Bad,       // RC_FATAL_BAD_SLOT: no word, SYSCALL, ERET, or a transfer under JR/JALR
};
SlotKind slot_kind(const Insn &a, const Insn &slot, bool slot_has_word);

// Why an address is an entry. The first group are function starts,
// declared by the input or by the analyzer; the rest are internal entries of a unit.
enum EntryWhy : std::uint16_t {
	kWhyElfEntry = 1u << 0,   // the ELF entry point
	kWhySymbol = 1u << 1,     // an STT_FUNC symbol
	kWhyExtra = 1u << 2,      // an extra entry (--entry, --entries-file: learned misses)
	kWhyCall = 1u << 3,       // a JAL/BxxAL target
	kWhyReturn = 1u << 4,     // the return point pc + 8 of a call
	kWhyResume = 1u << 5,     // the resume point pc + 4 after SYSCALL
	kWhyBackward = 1u << 6,   // the target of a backward branch or jump (a checkpoint unwinds there)
	kWhySlotPair = 1u << 7,   // a target of a branch-in-slot pair (4.4)
	kWhyCrossUnit = 1u << 8,  // entered from another unit (direct target or fall-through)
	kWhyJumpTable = 1u << 9,  // a jump-table target (layer L2-L5, N4; no producer yet)
};
constexpr std::uint16_t kWhyFunctionStart = kWhyElfEntry | kWhySymbol | kWhyExtra | kWhyCall;
std::string why_names(std::uint16_t why);  // "call target, return point", for messages

// One unit's claim that a guest address is one of its entries. The analyzer makes one claim per
// entry address, by the unit of the address's own window; a later layer (jump tables, overlays,
// function-shaped units) must make its claims the same way, and assemble_entry_table refuses any
// that disagree.
struct EntryClaim {
	std::uint32_t pc = 0;
	std::uint32_t unit = 0;  // the window number of the claiming unit
	std::uint16_t why = 0;   // EntryWhy bits
};

// One row of the module's entry table (RcEntry before the unit index): sorted by pc, one row per
// pc, unit = unit_window(pc), local = the unit-local entry number 1..n in pc order.
struct EntryRow {
	std::uint32_t pc = 0;
	std::uint32_t unit = 0;
	std::uint16_t local = 0;
	std::uint16_t why = 0;
};

struct AnalyzeOptions {
	std::vector<std::uint32_t> extra_entries;  // learned misses and user seeds
	bool use_symbols = true;                   // seed from STT_FUNC symbols
	// Test only (rc-codegen never sets it): claims added to the analyzer's own before the entry
	// table is assembled, as a later discovery layer would add them (tests/test_entries.cpp).
	std::vector<EntryClaim> test_claims;
};

struct AnalyzeStats {
	std::uint32_t insns = 0;           // words walked as instructions
	std::uint32_t slot_only = 0;       // delay slots never entered directly
	std::uint32_t entries = 0;
	std::uint32_t units = 0;
	std::uint32_t reserved = 0;        // reserved opcodes reached (emitted as traps)
	std::uint32_t bad_slots = 0;       // delay slots of SlotKind::Bad (emitted as BAD_SLOT traps)
	std::uint32_t slot_transfers = 0;  // branches or jumps in a delay slot (SlotKind::Transfer)
	std::uint32_t outside_targets = 0; // direct targets outside the executable segments
	std::uint32_t seeds_rejected = 0;  // seeds outside text or misaligned
};

class Program;

// The entry rule. Builds the entry table from claims and refuses, with
// a message naming the address, both units and why each claims it:
//   - a claim at an address that is not an aligned instruction start;
//   - two claims of one address by two different units (an internal entry of one unit can
//     never take over another unit's entry, above all not a function start);
//   - a claim by a unit other than the address's own window (unit_window(pc));
//   - more than 65,535 entries in one unit.
// Claims of one address by one unit merge into one row (duplicate declared entries included;
// a function start that is also an internal entry of its own unit is one label). Returns false
// and sets err on the first conflict, in address order.
bool assemble_entry_table(const Program &prog, const std::vector<EntryClaim> &claims, std::vector<EntryRow> &rows,
                          std::string &err);

class Program {
public:
	enum : std::uint8_t {
		kInsn = 1,    // walked as an instruction (an instruction start)
		kSlot = 2,    // the delay slot of a walked branch or jump
		kLabel = 4,   // a branch target or entry: starts a block
		kEntry = 8,   // in the entry table (dispatchable)
	};

	bool analyze(const ElfImage &elf, const AnalyzeOptions &opt, std::string &err);

	const ElfImage &elf() const { return *elf_; }
	std::uint8_t flags(std::uint32_t a) const;
	bool is_insn(std::uint32_t a) const { return (flags(a) & kInsn) != 0; }
	bool is_entry(std::uint32_t a) const { return (flags(a) & kEntry) != 0; }
	bool is_label(std::uint32_t a) const { return (flags(a) & kLabel) != 0; }
	Insn insn(std::uint32_t a) const;     // the decoded word at a (zero word outside the image)
	bool has_word(std::uint32_t a) const  // a lies in some PT_LOAD segment
	{
		std::uint32_t w;
		return elf_->read32(a, w);
	}

	const std::set<std::uint32_t> &entries() const { return entries_; }
	// The assembled entry table: one row per entry, ascending pc.
	const std::vector<EntryRow> &entry_table() const { return table_; }
	std::uint16_t entry_why(std::uint32_t a) const;  // EntryWhy bits of a (0: not an entry)
	// Units in ascending window order; each holds its instruction starts, ascending.
	const std::map<std::uint32_t, std::vector<std::uint32_t>> &units() const { return units_; }
	const AnalyzeStats &stats() const { return stats_; }
	const std::vector<std::uint32_t> &outside_targets() const { return outside_; }

private:
	struct Range {
		std::uint32_t base = 0;
		std::vector<std::uint8_t> f;
		std::vector<std::uint16_t> why;  // EntryWhy bits per word
	};
	std::uint8_t *slot(std::uint32_t a);
	std::uint16_t *why_slot(std::uint32_t a);
	void add_target(std::uint32_t t, std::uint16_t why);  // why 0: a label only
	void walk(std::uint32_t a);

	const ElfImage *elf_ = nullptr;
	std::vector<Range> ranges_;
	std::vector<std::uint32_t> work_;
	std::set<std::uint32_t> entries_;
	std::vector<EntryRow> table_;
	std::map<std::uint32_t, std::vector<std::uint32_t>> units_;
	std::vector<std::uint32_t> outside_;
	AnalyzeStats stats_;
};

}  // namespace rc
