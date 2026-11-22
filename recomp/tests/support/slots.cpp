// SPDX-License-Identifier: GPL-3.0-or-later
#include "support/slots.h"

namespace slots {

namespace {

bool is_class(const std::string &t, unsigned i)
{
	if (t == "tbl_Standard")
		return i == 0 || i == 1 || i == 16 || i == 17 || i == 18 || i == 28;
	if (t == "tbl_MMI")
		return i == 8 || i == 9 || i == 40 || i == 41;
	if (t == "tbl_COP0")
		return i == 8 || i == 16;
	if (t == "tbl_COP1")
		return i == 8 || i == 16 || i == 20;
	if (t == "Int_COP2PrintTable")
		return i == 8 || i >= 16;
	if (t == "Int_COP2SPECIAL1PrintTable")
		return i >= 0x3C;
	return false;
}

void table(std::vector<Slot> &v, const char *name, unsigned n, std::uint32_t mask, std::uint32_t (*word)(unsigned),
           unsigned (*eff)(unsigned) = nullptr)
{
	for (unsigned i = 0; i < n; ++i)
		v.push_back(Slot{name, i, eff ? eff(i) : i, word(i), mask, is_class(name, i)});
}

}  // namespace

std::vector<Slot> all()
{
	std::vector<Slot> v;
	table(v, "tbl_Standard", 64, 0xFC000000u, [](unsigned i) { return i << 26; });
	table(v, "tbl_Special", 64, 0xFC00003Fu, [](unsigned i) { return i; });
	table(v, "tbl_RegImm", 32, 0xFC1F0000u, [](unsigned i) { return (1u << 26) | (i << 16); });
	table(v, "tbl_MMI", 64, 0xFC00003Fu, [](unsigned i) { return (28u << 26) | i; });
	table(v, "tbl_MMI0", 32, 0xFC0007FFu, [](unsigned i) { return (28u << 26) | (i << 6) | 0x08u; });
	table(v, "tbl_MMI1", 32, 0xFC0007FFu, [](unsigned i) { return (28u << 26) | (i << 6) | 0x28u; });
	table(v, "tbl_MMI2", 32, 0xFC0007FFu, [](unsigned i) { return (28u << 26) | (i << 6) | 0x09u; });
	table(v, "tbl_MMI3", 32, 0xFC0007FFu, [](unsigned i) { return (28u << 26) | (i << 6) | 0x29u; });
	table(v, "tbl_COP0", 32, 0xFFE00000u, [](unsigned i) { return (16u << 26) | (i << 21); });
	// Class_COP0_BC0 reads only (rt & 0x03): entries 4-31 of the 32-entry table are dead.
	table(v, "tbl_COP0_BC0", 32, 0xFFE30000u, [](unsigned i) { return (16u << 26) | (8u << 21) | (i << 16); },
	      [](unsigned i) { return i & 3u; });
	table(v, "tbl_COP0_C0", 64, 0xFFE0003Fu, [](unsigned i) { return (16u << 26) | (16u << 21) | i; });
	table(v, "tbl_COP1", 32, 0xFFE00000u, [](unsigned i) { return (17u << 26) | (i << 21); });
	table(v, "tbl_COP1_BC1", 32, 0xFFFF0000u, [](unsigned i) { return (17u << 26) | (8u << 21) | (i << 16); });
	table(v, "tbl_COP1_S", 64, 0xFFE0003Fu, [](unsigned i) { return (17u << 26) | (16u << 21) | i; });
	table(v, "tbl_COP1_W", 64, 0xFFE0003Fu, [](unsigned i) { return (17u << 26) | (20u << 21) | i; });
	table(v, "Int_COP2PrintTable", 32, 0xFFE00000u, [](unsigned i) { return (18u << 26) | (i << 21); });
	table(v, "Int_COP2BC2PrintTable", 32, 0xFFFF0000u, [](unsigned i) { return (18u << 26) | (8u << 21) | (i << 16); });
	// COP2_SPECIAL: rs 16-31 (bit 25 set); bits 21-24 are the dest mask, an operand.
	table(v, "Int_COP2SPECIAL1PrintTable", 64, 0xFE00003Fu, [](unsigned i) { return (18u << 26) | (16u << 21) | i; });
	// COP2_SPECIAL2: index (code & 3) | ((code >> 4) & 0x7C) = (funct & 3) | (sa << 2), funct 0x3C-0x3F.
	table(v, "Int_COP2SPECIAL2PrintTable", 128, 0xFE0007FFu, [](unsigned i) {
		return (18u << 26) | (1u << 25) | ((i >> 2) << 6) | 0x3Cu | (i & 3u);
	});
	return v;
}

}  // namespace slots
