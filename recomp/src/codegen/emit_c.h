// SPDX-License-Identifier: GPL-3.0-or-later
//
// The C11 emitter: one C function per unit (an aligned 16 KiB
// window of guest code), a module file with the entry table, the dispatcher and the
// descriptor, and a header with the unit prototypes and the ABI conformance asserts.
#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "../analyze/program.h"

namespace rc {

extern const char kRecompVersion[];

struct EmitOptions {
	std::array<std::uint8_t, 32> elf_sha256{};
	std::array<std::uint8_t, 32> config_sha256{};
	bool comments = true;  // one disassembly comment per instruction
	// Function overrides: sorted, unique entry addresses; slot k of
	// rc_ovr[] belongs to overrides[k].
	std::vector<std::uint32_t> overrides;
};

struct EmitStats {
	std::uint32_t units = 0;
	std::uint32_t entries = 0;
	std::uint32_t unimplemented = 0;  // instructions emitted as RC_FATAL_UNIMPLEMENTED traps
	std::uint32_t unimplemented_by_unit[6] = {};  // indexed by Unit
	std::uint32_t overrides = 0;      // override slots (RcModule.n_ovr)
	std::uint64_t c_bytes = 0;
};

struct GeneratedFile {
	std::string name;
	std::string text;
};

// True when this translator version emits native code for op (otherwise a trap).
bool emitted_natively(Op op);

// Test only: while op is set here, emitted_natively(op) is false, so the RC_FATAL_UNIMPLEMENTED
// trap writer, which no op of the decoder reaches since translator 0.4.2, keeps a live case
// (e2e.unimplemented_writer). Op::Unknown, the default and never native, sets none. rc-codegen
// never calls it; not thread-safe.
void set_not_emitted_for_test(Op op);

// The generated-code marker line, built at run time so this
// program never holds it as one piece.
std::string marker_line();

// text with the marker line added so that every 32 consecutive lines hold one, at line
// boundaries outside a block comment and after no backslash-continued line, so the C stays
// the same program (generate_module applies it to every file).
std::string with_repeated_markers(const std::string &text);

// The ABI conformance asserts, one _Static_assert per line (47 for ABI v1): rc_module.h holds
// them, and abi_layout_header() wraps the same lines as recomp/include/rc_abi_layout.h, the copy
// the hosts compile (rc-codegen --print-abi-asserts). No marker line: the
// text is about rc_abi.h only, never about a program.
std::string abi_assert_lines();
std::string abi_layout_header();

// Generates every file of the module in memory.
std::vector<GeneratedFile> generate_module(const Program &prog, const EmitOptions &opt, EmitStats &stats);

}  // namespace rc
