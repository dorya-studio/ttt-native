// SPDX-License-Identifier: GPL-3.0-or-later
//
// Test pipeline: ELF bytes -> rc-codegen (in process) -> generated C -> clang with the module
// flags of recomp/module_flags.txt -> shared object -> rc_run. Everything happens under
// RC_TEST_WORK (inside the ignored build folder) and is rebuilt by every test run (H2; never
// committed or uploaded).
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "codegen/driver.h"
#include "rc_run.h"

namespace rcpipe {

// The module flags of recomp/module_flags.txt without -msse4.1, so the e2e
// tests run simd128.h's scalar reference, plus the tests' warnings and what a shared object for
// the tiny runner needs. With the harness option --ubsan, build() adds kUbsanFlags and work
// folders get the suffix _ubsan; before the first module of a process it builds a control (a
// shift by the full width) with the same command and fails every build unless calling it traps.
extern const char kModuleFlags[];
extern const char kUbsanFlags[];

struct Build {
	std::string dir;          // the test's work folder
	std::string elf_path;
	std::string gen_dir;
	std::string module_path;
	std::unique_ptr<rc::ElfImage> elf;
	std::unique_ptr<rc::TranslateResult> tr;
	std::string log;          // compiler output on failure
};

std::string work_dir(const std::string &name);   // empty, freshly created (suffix _ubsan under --ubsan)
// The list of modules a whole-group run built (rc_tests e2e writes e2e.modules): one line per
// work folder name, a tab, and the extra compile flags it was built with.
std::string manifest_path(const std::string &group);
bool write_file(const std::string &path, const std::vector<std::uint8_t> &bytes);
std::string read_text(const std::string &path);

// Translates elf_bytes (written to dir/program.elf) and compiles the module. On failure
// returns false and leaves a message in b.log.
bool build(const std::string &name, const std::vector<std::uint8_t> &elf_bytes, const rc::TranslateOptions &opt,
           Build &b, const std::string &extra_cflags = "");
bool build_from_file(const std::string &name, const std::string &elf_path, const rc::TranslateOptions &opt,
                     Build &b, const std::string &extra_cflags = "");

struct Run {
	RcRunResult res{};
	RcEe ctx{};
	std::string error;
	std::vector<std::uint8_t> ram;  // a copy of the requested window, when asked
};

// Loads the module and the ELF into a fresh runner and runs to a stop reason.
bool run(const Build &b, const RcRunConfig &cfg, Run &out, std::uint32_t peek_addr = 0, std::uint32_t peek_len = 0);

}  // namespace rcpipe
