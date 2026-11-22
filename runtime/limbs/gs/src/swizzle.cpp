// SPDX-License-Identifier: GPL-3.0-or-later
//
// swizzle.cpp -- the GS local memory's swizzle (swizzle.h): a page is a grid of 32 blocks, a
// block a grid of columns; the arrangement per pixel size is the GS's. Documents used: the GS
// User's Manual (Sony Computer Entertainment), chapter 8 "Details of GS Local Memory" [T]. The
// block and column arrangement is computed from the manual's bit rules below, and the row and
// column offset tables are built once from it.
#include "swizzle.h"

#include <array>
#include <cstddef>

namespace rt::gs::swz {

namespace {

// The layout is generated from the GS User's Manual's description of local memory (chapter 8,
// "Details of GS Local Memory" [T]: the page/block/column structure and the per-PSM block and
// column figures), not transcribed from any table. The manual's facts used here:
//   - Local memory is a sequence of pages of 8 KiB; a page is 32 blocks of 256 bytes; a block is
//     4 columns of 64 bytes, stacked vertically.
//   - Block arrangement in a page: the block number interleaves the bits of the block's grid
//     position (a Z-order curve). PSMCT32/24, PSMT8 (and PSMZ32/24): an 8x4 grid of blocks with
//     the number's bits, low to high, from x0 y0 x1 y1 x2. PSMCT16 and PSMT4 (and PSMZ16): a 4x8
//     grid, bits y0 x0 y1 x1 y2. PSMCT16S (and PSMZ16S): a 4x8 grid, bits y0 x0 y2 y1 x1.
//   - The Z formats' figures show the same blocks with block-number bits 3 and 4 inverted.
//   - Column word order (the PSMCT32 column figure, 8x2 pixels = 16 words): word bits, low to
//     high, are x0 y0 x1 x2.
//   - PSMCT16/16S: a column is 16x2 pixels; pixels x and x+8 share a word (low and high half), the
//     word being the PSMCT32 word of (x mod 8, y).
//   - PSMT8: a column is 16x4 pixels in the same 16 words; byte 2*(x div 8) + (y div 2) of the
//     word of (x', y mod 2), where x' is x mod 8 shifted by 4 (mod 8) on rows 2-3 of an even
//     column and on rows 0-1 of an odd column (the figure's "rotated" half-rows).
//   - PSMT4: a column is 32x4 pixels; nibble 2*(x div 8) + (y div 2) of the same word, with the
//     same shift.

// Block number of block (bx, by) of a page.
constexpr int bit(int v, int n) { return (v >> n) & 1; }
constexpr int block32(int bx, int by) {
	return bit(bx, 0) | bit(by, 0) << 1 | bit(bx, 1) << 2 | bit(by, 1) << 3 | bit(bx, 2) << 4;
}
constexpr int block16(int bx, int by) {
	return bit(by, 0) | bit(bx, 0) << 1 | bit(by, 1) << 2 | bit(bx, 1) << 3 | bit(by, 2) << 4;
}
constexpr int block16s(int bx, int by) {
	return bit(by, 0) | bit(bx, 0) << 1 | bit(by, 2) << 2 | bit(by, 1) << 3 | bit(bx, 1) << 4;
}
// The Z modes' blocks are the colour modes' with block bits 3 and 4 inverted (32Z, 16Z, 16SZ).
constexpr int kZBlockXor = 24;

// Word of pixel (x, y), 0 <= x < 8, 0 <= y < 2, inside a 16-word column.
constexpr int column_word(int x, int y) { return bit(x, 0) | bit(y, 0) << 1 | (x >> 1) << 2; }

// Element index inside a block, (x, y) in block pixels: 32-bit words (8x8), 16-bit halves
// (16x8), bytes (16x16), nibbles (32x16).
constexpr int col32(int x, int y) { return (y >> 1) * 16 + column_word(x, y & 1); }
constexpr int col16(int x, int y) { return (y >> 1) * 32 + 2 * column_word(x & 7, y & 1) + (x >> 3); }
// The 8- and 4-bit columns: 4 rows each; `per` elements per word.
constexpr int col_packed(int x, int y, int per) {
	const int c = y >> 2, r = y & 3;
	const int shift = bit(r, 1) ^ bit(c, 0);
	const int xs = ((x & 7) + 4 * shift) & 7;
	return c * 16 * per + per * column_word(xs, r & 1) + 2 * (x >> 3) + (r >> 1);
}
constexpr int col8(int x, int y) { return col_packed(x, y, 4); }
constexpr int col4(int x, int y) { return col_packed(x, y, 8); }

// Spot checks against the manual's figures [T].
static_assert(block32(4, 0) == 16 && block32(1, 1) == 3 && block32(7, 3) == 31);
static_assert(block16(1, 0) == 2 && block16(0, 4) == 16 && block16(3, 7) == 31);
static_assert(block16s(2, 0) == 16 && block16s(0, 2) == 8 && block16s(0, 4) == 4);
static_assert(col32(2, 0) == 4 && col32(0, 1) == 2 && col32(7, 7) == 63);
static_assert(col16(8, 0) == 1 && col16(2, 0) == 8 && col16(15, 7) == 127);
static_assert(col8(0, 2) == 33 && col8(0, 4) == 96 && col8(15, 15) == 255);
static_assert(col4(0, 2) == 65 && col4(8, 2) == 67 && col4(31, 15) == 511);

// One storage layout: the page and block sizes in pixels, the block grid and the column grid.
struct Layout {
	int pw, ph;    // page (pixels)
	int bw, bh;    // block (pixels)
	int (*block)(int bx, int by);
	int (*column)(int x, int y);  // inside a block
};
constexpr Layout kL32{64, 32, 8, 8, block32, col32};
constexpr Layout kL16{64, 64, 16, 8, block16, col16};
constexpr Layout kL16S{64, 64, 16, 8, block16s, col16};
constexpr Layout kL8{128, 64, 16, 16, block32, col8};
constexpr Layout kL4{128, 128, 32, 16, block16, col4};

// The offset of pixel (x, y) inside its page, in elements.
int within(const Layout& L, int x, int y) {
	const int per_block = L.bw * L.bh;
	return L.block(x / L.bw, y / L.bh) * per_block + L.column(x % L.bw, y % L.bh);
}

struct Tables {
	std::array<int, 128> col{};
	std::array<std::array<int, 4096>, 8> row{};
	int sx = 0, sy = 0;
	explicit Tables(const Layout& L) {
		while ((1 << sx) < L.pw) ++sx;
		while ((1 << sy) < L.ph) ++sy;
		for (int y = 0; y < L.ph; ++y) col[std::size_t(y)] = within(L, 0, y);
		for (int r = 0; r < 8; ++r)
			for (int x = 0; x < 4096; ++x)
				row[std::size_t(r)][std::size_t(x)] = (((x & 2047) >> sx) << (sx + sy)) + within(L, x & (L.pw - 1), r) - within(L, 0, r);
	}
};

const Tables& tables(int k) {
	static const Tables t32(kL32), t16(kL16), t16s(kL16S), t8(kL8), t4(kL4);
	switch (k) {
	case 0: return t32;
	case 1: return t16;
	case 2: return t16s;
	case 3: return t8;
	default: return t4;
	}
}

Swizzle make(int k, bool z) {
	const Tables& t = tables(k);
	Swizzle s;
	s.col = t.col.data();
	for (int i = 0; i < 8; ++i) s.row[i] = t.row[std::size_t(i)].data();
	s.sx = t.sx;
	s.sy = t.sy;
	s.pmy = (1 << t.sy) - 1;
	// A block holds 256 bytes: 64 words, 128 halves (16-bit modes).
	s.xr = z ? uint32_t(kZBlockXor * (k == 0 ? 64 : 128)) : 0u;
	return s;
}

}  // namespace

bool swizzle(uint32_t psm, Swizzle* out) {
	switch (psm) {
	case 0x00: case 0x01: case 0x1b: case 0x24: case 0x2c: *out = make(0, false); return true;  // CT32 CT24 T8H T4HL T4HH
	case 0x02: *out = make(1, false); return true;                                             // CT16
	case 0x0a: *out = make(2, false); return true;                                             // CT16S
	case 0x13: *out = make(3, false); return true;                                             // T8
	case 0x14: *out = make(4, false); return true;                                             // T4
	case 0x30: case 0x31: *out = make(0, true); return true;                                   // Z32 Z24
	case 0x32: *out = make(1, true); return true;                                              // Z16
	case 0x3a: *out = make(2, true); return true;                                              // Z16S
	default: return false;
	}
}

bool pixel_address(uint32_t psm, int x, int y, uint32_t bp, uint32_t bw, uint32_t* out) {
	Swizzle z;
	if (!swizzle(psm, &z)) return false;
	*out = table_address(z, x & 4095, y, bp, bw);
	return true;
}

}  // namespace rt::gs::swz
