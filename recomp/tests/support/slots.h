// SPDX-License-Identifier: GPL-3.0-or-later
//
// Every slot of ARMSX2's R5900 dispatch tables, described independently of our decoder: for
// each table, the instruction word that selects slot i through ARMSX2's index function
// (pcsx2/R5900OpcodeTables.cpp:674-690 Class_*, R5900OpcodeImpl.cpp:264 and VU0.cpp:53-57 for COP2) and the mask of the
// bits that index function reads.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace slots {

struct Slot {
	const char *table;      // the array's name in ARMSX2
	unsigned index;         // the slot in that array
	unsigned effective;     // the slot ARMSX2 actually reads for this word (index & 3 for BC0)
	std::uint32_t word;
	std::uint32_t mask;     // selector bits; the others are operands
	bool is_class;          // the slot selects a sub-table (its operand bits are not free)
};

std::vector<Slot> all();

}  // namespace slots
