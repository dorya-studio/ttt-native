// SPDX-License-Identifier: GPL-3.0-or-later
//
// ELF -> analysis -> generated files, shared by rc-codegen and the tests.
#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "../analyze/elf.h"
#include "../analyze/program.h"
#include "emit_c.h"

namespace rc {

struct TranslateOptions {
	AnalyzeOptions analyze;
	bool comments = true;
	// Function overrides (--override): each becomes an entry and a slot.
	std::vector<std::uint32_t> overrides;
};

struct TranslateResult {
	Program prog;
	EmitStats emit;
	std::vector<GeneratedFile> files;
	std::array<std::uint8_t, 32> elf_sha256{};
	std::array<std::uint8_t, 32> config_sha256{};
};

// elf must outlive the result (the Program refers to it).
bool translate(const ElfImage &elf, const TranslateOptions &opt, TranslateResult &out, std::string &err);

// The numbers-only summary line rc-codegen prints (no addresses, no code).
std::string stats_line(const TranslateResult &r);

}  // namespace rc
