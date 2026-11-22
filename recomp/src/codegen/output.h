// SPDX-License-Identifier: GPL-3.0-or-later
//
// Where generated files may go (H1b): never inside
// a git work tree, except our own fixture output under that work tree's ignored build/ or
// test-out/ folder, and only when the caller says so (--fixture-output). That exception also
// requires the input ELF to lie under the same work tree's build/ or test-out/, where our
// fixtures and test programs are built; a game ELF is never inside a work tree (H1b).
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "emit_c.h"

namespace rc {

// The top level of the git work tree that contains path (a parent with a .git entry), or "".
std::string git_toplevel_of(const std::string &path);

bool check_output_dir(const std::string &dir, bool fixture_output, std::string &err);
// check_output_dir, plus: when dir lies inside a work tree (the --fixture-output exception),
// the input ELF must lie under that work tree's build/ or test-out/ as well.
bool check_paths(const std::string &elf, const std::string &dir, bool fixture_output, std::string &err);
bool write_files(const std::string &dir, const std::vector<GeneratedFile> &files, std::string &err);

// One address per line (hex with or without 0x; '#' starts a comment): learned misses.
bool read_entries_file(const std::string &path, std::vector<std::uint32_t> &out, std::string &err);
bool parse_address(const std::string &s, std::uint32_t &out);

}  // namespace rc
