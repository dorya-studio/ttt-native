// SPDX-License-Identifier: GPL-3.0-or-later
//
// swizzle.h -- the GS local memory's pixel swizzle per storage mode (our own tables, so SoftGs
// and rt_render build without any third-party GS source). The block and
// column arrangement is the GS's (GS User's Manual, section 8 "local memory" [T]); the test
// swizzle_tables_match_pin (built when an external ARMSX2 checkout is given) checks every mode
// against that emulator's own addresses.
#pragma once

#include <cstdint>

namespace rt::gs::swz {

// The swizzle of one storage mode as plain tables, so the rasteriser can address a pixel without
// a call per pixel:
//   base = bp << (sx + sy - 5); base += ((y & ~pmy) * (bw >> (sx - 6))) << sx;
//   base &= (512 << (sx + sy)) - 1; base += col[y & pmy]; addr = (base + row[y & 7][x]) ^ xr
// for 0 <= x < 4096 (x wraps at 2048, the GS's coordinate range), in units of the mode's element
// (32-bit words for CT32/24, T8H/T4HL/T4HH and Z32/24; 16-bit halves for CT16/16S and Z16/16S;
// bytes for T8; nibbles for T4).
struct Swizzle {
	const int* col = nullptr;  // indexed by y & pmy: the offset of column 0 of that row in a page
	const int* row[8] = {};    // indexed by x (< 4096): the offset of x from column 0, for y & 7
	int pmy = 0;               // page height - 1
	int sx = 0, sy = 0;        // log2 of the page width and height
	uint32_t xr = 0;           // the final address xor (the Z modes' block arrangement)
};
// The swizzle of `psm`; false for a code that names no storage mode.
bool swizzle(uint32_t psm, Swizzle* out);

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

// Element address of pixel (x, y) in a buffer at block `bp` (256-byte blocks) with width `bw`
// (units of 64 pixels); x is taken modulo 4096. False for an unknown code.
bool pixel_address(uint32_t psm, int x, int y, uint32_t bp, uint32_t bw, uint32_t* out);

}  // namespace rt::gs::swz
