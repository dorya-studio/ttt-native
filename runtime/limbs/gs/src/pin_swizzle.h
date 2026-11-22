// SPDX-License-Identifier: GPL-3.0-or-later
//
// pin_swizzle.h -- test only: the one seam between our GS tests and the GS sources of an
// external ARMSX2 checkout ("the pin", RT_GS_PIN_DIR; not part of this repository, never shipped;
// README.md). pin_swizzle.cpp is the only translation unit that includes one of its headers
// (GS/GSLocalMemory.h); it is built only when that checkout is given, and no file of it is
// copied into our tree.
#pragma once

#include <cstdint>

namespace rt::gs::pin {

// Element address of pixel (x, y) in a buffer at block `bp` (256-byte blocks) with width
// `bw` (units of 64 pixels) in storage mode `psm`, in units of that mode's element: 32-bit
// words for PSMCT32/24, PSMT8H/4HL/4HH and PSMZ32/24, 16-bit halves for PSMCT16/16S and
// PSMZ16/16S, bytes for PSMT8, nibbles for PSMT4 [V GS/GSLocalMemory.h:742-784]. Returns
// false for a code that names no storage mode.
bool pixel_address(uint32_t psm, int x, int y, uint32_t bp, uint32_t bw, uint32_t* out);

// The pin's pixel swizzle of one storage mode as plain tables, so the rasteriser can address a
// pixel without a call per pixel (GSOffset::pa / PAHelper, GS/GSLocalMemory.h:226-264 [V]):
//   base = bp << (sx + sy - 5); base += ((y & ~pmy) * (bw >> (sx - 6))) << sx;
//   base &= (512 << (sx + sy)) - 1; base += col[y & pmy]; addr = (base + row[y & 7][x]) ^ xr
// for 0 <= x < 4096. The tables are the pin's own (GSTables.cpp, compiled in place).
struct Swizzle {
	const int* col = nullptr;      // GSPixelColOffsetTable::value, indexed by y & pmy
	const int* row[8] = {};        // GSPixelRowOffsetTableList::rows[i]->value, indexed by x
	int pmy = 0;                   // page height - 1
	int sx = 0, sy = 0;            // log2 of the page width and height
	uint32_t xr = 0;               // the final address xor (Z modes)
};
// The swizzle of `psm` (the same mode groups as pixel_address); false for an unknown code.
bool swizzle(uint32_t psm, Swizzle* out);

// pixel_address by the tables, with the pin's int arithmetic (GSOffset::pixelAddressZeroXRaw
// and PAHelper::value); only for 0 <= x < 4096. rt_gs_tests checks it against pixel_address.
// The part of table_address that depends on y only: table_address(z, x, y, bp, bw) ==
// uint32_t(table_row_base(z, y, bp, bw) + z.row[y & 7][x]) ^ z.xr.
inline int table_row_base(const Swizzle& z, int y, uint32_t bp, uint32_t bw) {
	int base = int(bp) << (z.sx + z.sy - 5);
	base += ((y & ~z.pmy) * int(bw >> (z.sx - 6))) << z.sx;
	base &= (512 << (z.sx + z.sy)) - 1;
	return base + z.col[y & z.pmy];
}
inline uint32_t table_address(const Swizzle& z, int x, int y, uint32_t bp, uint32_t bw) {
	return uint32_t(table_row_base(z, y, bp, bw) + z.row[y & 7][x]) ^ z.xr;
}

// Block number of pixel (x, y) (the pin's BlockNumber*, GS/GSLocalMemory.h:653-695 [V]).
bool block_number(uint32_t psm, int x, int y, uint32_t bp, uint32_t bw, uint32_t* out);

}  // namespace rt::gs::pin
