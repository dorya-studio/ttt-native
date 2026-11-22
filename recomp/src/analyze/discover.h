// SPDX-License-Identifier: GPL-3.0-or-later
//
// rc-analyze's function discovery, layers L0-L2 (N4; R2 4.4):
//   L0  seeds the input declares: the ELF entry point, STT_FUNC symbols, extra (learned) entries;
//   L1  recursive descent from every seed through fall-through, branches, J, and calls (JAL and
//       BxxAL targets become function starts), stopping at JR, ERET and reserved words;
//   L2  heuristic seeds, each passed through a tentative-decode gate before it is walked, iterated
//       to a fixpoint (at most kMaxRounds): lui/addiu (or ori) address pairs in reached code
//       (followed through delay slots and up to kLuiBranches direct branches),
//       aligned words in data segments that point into code, and stack-frame prologues right
//       after a reached "jr ra" (the method of tools/census/rccensus/analyze.py);
//   L3  jump tables: every JR other than "jr ra" is sliced backward, inside the walk that
//       reached it, for the GCC 2.95/3.x switch idiom (sltiu bound + branch to the default,
//       sll by 2, lui/addiu or lui + lw %lo table base, addu, lw, jr). A match yields the table
//       address and bound; its targets are walked as internal entries of the owning function
//       (never function starts) and the JR no longer counts as unresolved.
//
// The result is a function map: every function start is an address; two functions never share
// a start; a function start always wins over an internal label (a branch target inside another
// function's body splits that body there). This is the analyzer side of the entry rule:
// the starts are handed to rc-codegen as extra entries, which it treats as function starts.
//
// Everything this class reads stays in memory; what it reports is addresses, sizes and counts,
// never instruction words or data bytes.
#pragma once

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "elf.h"
#include "r5900.h"

namespace rc {

constexpr const char *kAnalyzeVersion = "0.2.0";

// Why an address is a function start, in priority order (the first wins when several apply).
enum class Origin : std::uint8_t { Entry, Symbol, Learned, Call, Pointer, Prologue };
const char *origin_name(Origin o);  // the facts enum member ("entry", "symbol", "learned", ...)

struct DiscoverOptions {
	int level = 2;                             // highest layer to run: 0, 1 or 2
	bool use_symbols = true;                   // L0 seeds from STT_FUNC symbols
	std::vector<std::uint32_t> extra_entries;  // L0 seeds from learned misses (origin "learned")
};

// Coverage after one layer, as the census reports it.
struct LevelCoverage {
	std::uint32_t seeds = 0;            // distinct seeds walked at this level (cumulative)
	std::uint32_t covered_bytes = 0;    // instruction and delay-slot words reached, times 4
	std::uint32_t text_bytes = 0;       // file-backed bytes of the executable segments
	std::uint32_t nonzero_bytes = 0;    // text_bytes without unreached zero words
	std::uint32_t functions = 0;
	double coverage() const { return text_bytes ? double(covered_bytes) / text_bytes : 0.0; }
	double coverage_nonzero() const { return nonzero_bytes ? double(covered_bytes) / nonzero_bytes : 0.0; }
};

struct Function {
	std::uint32_t address = 0;
	std::uint32_t size = 0;  // to the last reached word before the next start, in one segment
	Origin origin = Origin::Call;
};

// One recovered jump table (facts [[jump_table]]: site, table, count). The targets stay in
// memory only: the facts file never lists them, the builder rereads them.
struct JumpTable {
	std::uint32_t site = 0;   // the JR
	std::uint32_t table = 0;  // file-backed, 4 * count bytes in one segment
	std::uint32_t count = 0;  // the sltiu bound, 1..kMaxJumpTable
	std::vector<std::uint32_t> targets;  // count words, each inside the code
};

struct HeuristicStats {
	std::uint32_t rounds = 0;
	std::uint32_t candidates = 0;
	std::uint32_t rejected = 0;
	std::uint32_t accepted_pointer = 0;
	std::uint32_t accepted_data_word = 0;
	std::uint32_t accepted_prologue = 0;
};

class Discovery {
public:
	static constexpr int kMaxRounds = 8;
	static constexpr int kGateSteps = 64;
	static constexpr int kLuiWindow = 8;
	static constexpr int kLuiBranches = 2;             // direct branches a lui/addiu path follows
	static constexpr int kSliceWindow = 24;            // words searched back for one definition
	static constexpr std::uint32_t kMaxJumpTable = 4096;  // FACTS.md [[jump_table]] count

	bool run(const ElfImage &elf, const DiscoverOptions &opt, std::string &err);

	// Levels in order: [0] L0+L1 from the entry point only, [1] plus symbols and extra entries,
	// [2] plus L2's heuristic seeds (present only when opt.level == 2). A level-0 run (seeds
	// only, no descent) reports one row with the seeds themselves covered.
	const std::vector<LevelCoverage> &levels() const { return levels_; }
	const std::vector<Function> &functions() const { return functions_; }  // ascending address
	const HeuristicStats &heuristics() const { return heur_; }
	std::uint32_t unresolved_jr() const { return unresolved_jr_; }      // JR other than jr ra
	std::uint32_t unresolved_jalr() const { return unresolved_jalr_; }
	std::uint32_t invalid_hits() const { return invalid_hits_; }
	// L3: the jump tables found (ascending site) and their distinct targets (internal entries).
	const std::vector<JumpTable> &jump_tables() const { return jump_tables_; }
	const std::set<std::uint32_t> &internal_entries() const { return internal_; }
	// Syscall numbers loaded into v1 (addiu/ori v1, zero, n) shortly before a reached SYSCALL.
	const std::map<int, std::uint32_t> &syscalls() const { return syscalls_; }

	bool covered(std::uint32_t a) const;
	bool is_function_start(std::uint32_t a) const;
	// The function whose body holds a (nullptr if none): the unique owner of a covered word.
	const Function *owner(std::uint32_t a) const;

private:
	struct Range {
		std::uint32_t base = 0;
		std::vector<std::uint32_t> words;
		std::vector<std::uint8_t> f;  // kCovered | kStarted | kFunc
	};
	enum : std::uint8_t { kCovered = 1, kStarted = 2, kFunc = 4 };

	std::uint8_t *flag(std::uint32_t a);
	const std::uint8_t *flag(std::uint32_t a) const;
	bool word(std::uint32_t a, std::uint32_t &w) const;
	void mark_func(std::uint32_t a, Origin o);
	void cover(std::uint32_t a);
	void descend(std::vector<std::uint32_t> work);
	bool gate(std::uint32_t pc) const;
	void lui_pairs(std::uint32_t at, std::set<std::uint32_t> &out) const;
	LevelCoverage snapshot(std::uint32_t seeds) const;
	bool find_def(std::uint32_t from, unsigned reg, std::uint32_t &at) const;
	bool eval_const(std::uint32_t from, unsigned reg, int depth, std::uint32_t &out) const;
	bool file_word(std::uint32_t a, std::uint32_t &w) const;
	bool slice_jump_table(std::uint32_t site, unsigned reg, JumpTable &jt) const;
	void build_functions();

	const ElfImage *elf_ = nullptr;
	std::vector<Range> ranges_;
	std::vector<std::uint32_t> order_;          // covered words in discovery order
	std::map<std::uint32_t, Origin> starts_;    // function starts with their best origin
	std::vector<LevelCoverage> levels_;
	std::vector<Function> functions_;
	HeuristicStats heur_;
	std::uint32_t unresolved_jr_ = 0, unresolved_jalr_ = 0, invalid_hits_ = 0;
	std::uint32_t seeds_ = 0;
	std::map<int, std::uint32_t> syscalls_;
	std::vector<JumpTable> jump_tables_;
	std::set<std::uint32_t> internal_;
};

}  // namespace rc
