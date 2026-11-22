// SPDX-License-Identifier: GPL-3.0-or-later
//
// pin_swizzle.cpp -- test only (pin_swizzle.h): calls the external ARMSX2 checkout's swizzle (GSSwizzleInfo over GSTables.cpp's block and
// column tables) through GSLocalMemory's static address functions. Only header-inline static
// members are used: GSLocalMemory's constructor and its function tables live in
// GSLocalMemory.cpp, which pulls in GS.h, the configuration and the host layer.
#include "pin_swizzle.h"

#include "GS/GSLocalMemory.h"

namespace rt::gs::pin {

namespace {
// PSM codes [V GS/GSRegs.h, enum GS_PSM].
template <bool Block>
bool lookup(uint32_t psm, int x, int y, uint32_t bp, uint32_t bw, uint32_t* out) {
	using M = GSLocalMemory;
	switch (psm) {
	case PSMCT32: case PSMCT24: case PSMT8H: case PSMT4HL: case PSMT4HH:
		*out = Block ? M::BlockNumber32(x, y, bp, bw) : M::PixelAddress32(x, y, bp, bw); return true;
	case PSMCT16:
		*out = Block ? M::BlockNumber16(x, y, bp, bw) : M::PixelAddress16(x, y, bp, bw); return true;
	case PSMCT16S:
		*out = Block ? M::BlockNumber16S(x, y, bp, bw) : M::PixelAddress16S(x, y, bp, bw); return true;
	case PSMT8:
		*out = Block ? M::BlockNumber8(x, y, bp, bw) : M::PixelAddress8(x, y, bp, bw); return true;
	case PSMT4:
		*out = Block ? M::BlockNumber4(x, y, bp, bw) : M::PixelAddress4(x, y, bp, bw); return true;
	case PSMZ32: case PSMZ24:
		*out = Block ? M::BlockNumber32Z(x, y, bp, bw) : M::PixelAddress32Z(x, y, bp, bw); return true;
	case PSMZ16:
		*out = Block ? M::BlockNumber16Z(x, y, bp, bw) : M::PixelAddress16Z(x, y, bp, bw); return true;
	case PSMZ16S:
		*out = Block ? M::BlockNumber16SZ(x, y, bp, bw) : M::PixelAddress16SZ(x, y, bp, bw); return true;
	default:
		return false;
	}
}
}  // namespace

namespace {
template <typename List>
Swizzle make(const List& l, const GSSwizzleInfo& info, uint32_t (*pa)(int, int, u32, u32), int ph) {
	Swizzle s;
	s.col = l.col.value;
	for (int i = 0; i < 8; ++i) s.row[i] = l.row.rows[i]->value;
	s.pmy = ph - 1;
	s.sx = info.pageShiftX();
	s.sy = info.pageShiftY();
	// The xor is what the pin's address of (0, 0) at bp 0 adds to the table sum.
	s.xr = pa(0, 0, 0, 1) ^ uint32_t(s.col[0] + s.row[0][0]);
	return s;
}
}  // namespace

bool swizzle(uint32_t psm, Swizzle* out) {
	using M = GSLocalMemory;
	switch (psm) {
	case PSMCT32: case PSMCT24: case PSMT8H: case PSMT4HL: case PSMT4HH:
		*out = make(swizzleTables32, M::swizzle32, M::PixelAddress32, 32); return true;
	case PSMCT16: *out = make(swizzleTables16, M::swizzle16, M::PixelAddress16, 64); return true;
	case PSMCT16S: *out = make(swizzleTables16S, M::swizzle16S, M::PixelAddress16S, 64); return true;
	case PSMT8: *out = make(swizzleTables8, M::swizzle8, M::PixelAddress8, 64); return true;
	case PSMT4: *out = make(swizzleTables4, M::swizzle4, M::PixelAddress4, 128); return true;
	case PSMZ32: case PSMZ24: *out = make(swizzleTables32, M::swizzle32Z, M::PixelAddress32Z, 32); return true;
	case PSMZ16: *out = make(swizzleTables16, M::swizzle16Z, M::PixelAddress16Z, 64); return true;
	case PSMZ16S: *out = make(swizzleTables16S, M::swizzle16SZ, M::PixelAddress16SZ, 64); return true;
	default: return false;
	}
}

bool pixel_address(uint32_t psm, int x, int y, uint32_t bp, uint32_t bw, uint32_t* out) {
	return lookup<false>(psm, x, y, bp, bw, out);
}

bool block_number(uint32_t psm, int x, int y, uint32_t bp, uint32_t bw, uint32_t* out) {
	return lookup<true>(psm, x, y, bp, bw, out);
}

}  // namespace rt::gs::pin
