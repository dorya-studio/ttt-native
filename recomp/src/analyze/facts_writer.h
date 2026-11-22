// SPDX-License-Identifier: GPL-3.0-or-later
//
// The facts writer of rc-analyze: the canonical facts text (schema 1),
// byte for byte what tools/facts/rcfacts/textfmt.py dumps writes for the same document. It writes
// the tables this analyzer fills so far: [elf], [[segment]], [analysis], [[function]] and
// [[syscall]]. Typed addresses, sizes, counts and hashes only; no names yet (the function name
// whitelist of tools/facts/rcfacts/names.py comes with SDK naming, N4).
#pragma once

#include <string>

#include "discover.h"
#include "elf.h"

namespace rc {

// The "# " marker comment line (joined at run time, never whole in a source).
std::string facts_marker_line();

std::string facts_text(const ElfImage &elf, const Discovery &d);

}  // namespace rc
