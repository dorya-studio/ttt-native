// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_gs_mem: the GS local memory shared by SoftGs (rt_gs) and the renderer (rt_render): the
// 4 MiB in the GS's swizzled layout, host->local and local->local transfers, the CLUT buffer
// load and texel decoding (README.md section 1). Every address comes from the swizzle tables
// (swizzle.h; ours).
//
// Write generations: every transfer stamps the 8 KiB pages it may write with a new number from
// a counter, so a reader that decoded texels earlier can tell whether any page it read has
// changed since (rt_render's texture cache) without hashing memory. Pixels written through
// write_pixel or data() by a rasteriser (SoftGs) are not stamped.
//
// Threads: one owner; nothing here locks.
#pragma once

#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

#include "rt_gif/gif.h"

namespace rt::gs {

namespace swz {
struct Swizzle;
}

// Storage modes (GS User's Manual; [V pcsx2/GS/GSRegs.h, enum GS_PSM]).
namespace psm {
inline constexpr uint32_t kCt32 = 0x00, kCt24 = 0x01, kCt16 = 0x02, kCt16s = 0x0a, kT8 = 0x13,
                          kT4 = 0x14, kT8h = 0x1b, kT4hl = 0x24, kT4hh = 0x2c, kZ32 = 0x30, kZ24 = 0x31,
                          kZ16 = 0x32, kZ16s = 0x3a;
}

namespace mem {

constexpr uint32_t bits(uint64_t v, unsigned lo, unsigned n) {
	return uint32_t((v >> lo) & ((uint64_t(1) << n) - 1));
}
// Bits per element of a storage mode (the H modes are 8 or 4 bits of a 32-bit word); 0 unknown.
uint32_t bpp_of(uint32_t psm);
inline bool colour_psm(uint32_t p) {
	return p == psm::kCt32 || p == psm::kCt24 || p == psm::kCt16 || p == psm::kCt16s;
}
inline bool indexed(uint32_t p) {
	return p == psm::kT8 || p == psm::kT4 || p == psm::kT8h || p == psm::kT4hl || p == psm::kT4hh;
}
// RGBA8 (R in bits 7:0) to A1B5G5R5 and back [T GS User's Manual, PSMCT16].
inline uint32_t to16(uint32_t c) {
	const uint32_t r = (c >> 3) & 31, g = (c >> 11) & 31, b = (c >> 19) & 31, a = (c >> 31) & 1;
	return r | (g << 5) | (b << 10) | (a << 15);
}
inline uint32_t from16(uint32_t c) {
	auto x = [](uint32_t v) { return (v << 3) | (v >> 2); };
	return x(c & 31) | (x((c >> 5) & 31) << 8) | (x((c >> 10) & 31) << 16) | ((c & 0x8000) ? 0x80000000u : 0);
}
// TEXA expansion of a 16-bit texel or CLUT entry [V GSLocalMemory.h ReadTexel16 / Expand16;
// GSDrawScanline.cpp TEXA]: A = TA1 when the A bit is set, else TA0, except 0 when AEM and
// RGB are all zero.
inline uint32_t expand16(uint32_t c, uint64_t texa) {
	const uint32_t rgb = from16(c & 0x7fff) & 0xffffff;
	uint32_t a;
	if (c & 0x8000) a = bits(texa, 32, 8);
	else a = (bits(texa, 15, 1) && (c & 0x7fff) == 0) ? 0 : bits(texa, 0, 8);
	return rgb | (a << 24);
}
inline uint32_t expand24(uint32_t c, uint64_t texa) {
	const uint32_t rgb = c & 0xffffff;
	const uint32_t a = (bits(texa, 15, 1) && rgb == 0) ? 0 : bits(texa, 0, 8);
	return rgb | (a << 24);
}
// The swizzle of a storage mode (null for a code without one) and the pixel address by
// the tables (false when `psm` names no storage mode).
const swz::Swizzle* swizzle_of(uint32_t psm);
bool address(const swz::Swizzle* z, uint32_t psm, int x, int y, uint32_t bp, uint32_t bw, uint32_t* out);
// Page geometry (pixels) of a storage mode [T GS User's Manual, page layout].
void page_dims(uint32_t psm, uint32_t& pw, uint32_t& ph);

}  // namespace mem

// A byte range of local memory, [lo, hi).
struct MemRange {
	uint32_t lo = 0, hi = 0;
};

class LocalMemory {
public:
	static constexpr size_t kBytes = 4u << 20;
	static constexpr uint32_t kPageBytes = 8192, kPages = uint32_t(kBytes / kPageBytes);
	static constexpr uint32_t kBlockBytes = 256, kBlocks = uint32_t(kBytes / kBlockBytes);

	LocalMemory();
	void reset();

	uint8_t* data() { return vram_.data(); }
	const uint8_t* data() const { return vram_.data(); }
	// Replaces all 4 MiB (e.g. a captured image); every page is stamped.
	void load(const uint8_t* bytes);

	// One element at a swizzled address (the units of bpp_of: words, halves, bytes, nibbles).
	uint32_t load_elem(uint32_t bpp, uint32_t addr) const;
	void store_elem(uint32_t bpp, uint32_t addr, uint32_t v);
	// By storage mode; out-of-range or unknown modes read 0 and write nothing. The H modes read
	// and write only the top byte or nibble of a 32-bit word.
	uint32_t read_pixel(uint32_t psm, uint32_t bp, uint32_t bw, int x, int y) const;
	void write_pixel(uint32_t psm, uint32_t bp, uint32_t bw, int x, int y, uint32_t v);

	// ---- transfers (BITBLTBUF, TRXPOS, TRXREG, TRXDIR) ----
	void set_bitbltbuf(uint64_t v) { bitbltbuf_ = v; }
	void set_trxpos(uint64_t v) { trxpos_ = v; }
	void set_trxreg(uint64_t v) { trxreg_ = v; }
	uint64_t bitbltbuf() const { return bitbltbuf_; }
	uint64_t trxpos() const { return trxpos_; }
	uint64_t trxreg() const { return trxreg_; }
	// TRXDIR 0: starts the host->local transfer the registers describe and stamps the pages it may
	// write; returns them (all 4 MiB when it wraps).
	MemRange start_transfer();
	bool transfer_active() const { return xfer_; }
	// IMAGE data of the active transfer (continues across calls); ends it after RRW x RRH pixels.
	void image(const rt::gif::Qword* data, size_t qwords);
	// TRXDIR 2: local->local through a temporary (overlapping rectangles read the old contents);
	// returns false (nothing copied) for a mode without a pixel path.
	bool local_copy();
	// TRXDIR 1/3: no transfer runs.
	void stop_transfer() { xfer_ = false; }
	// The pages the last start_transfer or local_copy may have written.
	MemRange last_write() const { return last_write_; }
	// The bytes (whole pages) a rectangle of a buffer can occupy; all 4 MiB when it wraps.
	static MemRange rect_range(uint32_t bp, uint32_t bw, uint32_t psm, uint32_t x0, uint32_t y0, uint32_t w, uint32_t h);

	// ---- CLUT ----
	// The CLUT buffer load of a TEX0/TEX2 write whose CLD asks for it (rt_gif's kClutLoad)
	// [V GSClut.cpp:147-185, 212]: `clut` in halves (32-bit entries low at i, high at i + 256).
	// Returns false (nothing loaded) for a TEX0 without an indexed PSM.
	bool load_clut(uint64_t tex0, uint64_t texclut, uint16_t clut[512]) const;
	// The bytes a CLUT load of `tex0` reads (for a caller that must order it after its writes).
	static MemRange clut_range(uint64_t tex0, uint64_t texclut);

	// ---- write generations ----
	uint64_t stamp() const { return stamp_; }
	uint64_t page_stamp(uint32_t page) const { return page_stamp_[page % kPages]; }
	void stamp_range(MemRange r);

	// Raw texels of a rectangle (x0, y0, w, h) of a texture at (tbp, tbw, psm): the index of an
	// indexed mode (the top byte or nibble for the H modes), the 32-, 24- or 16-bit value of a
	// colour mode. Coordinates wrap at 2048 as the GS's do. `pages` (kPages bits, may be null)
	// gets the 8 KiB pages read, `blocks` (kBlocks bits, may be null) the 256-byte blocks. Unknown
	// modes give zeros.
	void decode(uint32_t psm, uint32_t tbp, uint32_t tbw, int x0, int y0, int w, int h, uint32_t* out,
	            uint64_t* pages, uint64_t* blocks = nullptr) const;

	// R6b: a host->local transfer whose pieces carry the data the same transfer (BITBLTBUF, TRXPOS,
	// TRXREG) carried last time, with none of its pages stamped since, is not stored again (the
	// memory holds it): its position advances and its stamps stay. Only for a caller whose every
	// write to memory is stamped (rt_render's shadow memory; not SoftGs, which renders into it).
	void set_skip_same(bool on) { skip_same_ = on; }

	struct Stats {
		uint64_t transfers = 0, image_qwords = 0, local_copies = 0, unsupported_psm = 0;
		uint64_t unchanged = 0;  // R4: transfers that wrote only the bytes memory held (stamps kept)
		uint64_t skipped_qwords = 0;  // R6b: qwords of pieces not stored again (set_skip_same)
	};
	const Stats& stats() const { return stats_; }

private:
	void image_body(const rt::gif::Qword* data, size_t qwords, bool& changed);
	std::vector<uint8_t> vram_;
	uint64_t bitbltbuf_ = 0, trxpos_ = 0, trxreg_ = 0;
	bool xfer_ = false;
	uint32_t xfer_x_ = 0, xfer_y_ = 0, xfer_left_ = 0;
	uint64_t xfer_bits_ = 0;  // pending bits of a partial pixel (CT24)
	uint32_t xfer_nbits_ = 0;
	MemRange last_write_;
	std::vector<uint64_t> page_stamp_;
	uint64_t stamp_ = 0;
	// R4: a host->local transfer that writes the bytes memory already holds leaves its pages'
	// stamps as they were (TTT uploads each fighter's textures again for every pass): the stamps
	// before it, whether a piece of its data changed a byte, its own stamp.
	std::vector<std::pair<uint32_t, uint64_t>> xfer_prev_;
	bool xfer_changed_ = false;
	uint64_t xfer_stamp_ = 0;
	// R6b (set_skip_same): per transfer, its pieces (the pixels left before each, a hash of its
	// data) and the stamps of its pages after it ended.
	struct Memo {
		std::vector<std::pair<uint32_t, uint64_t>> pieces;
		std::vector<std::pair<uint32_t, uint64_t>> stamps;
	};
	bool skip_same_ = false, memo_ok_ = false;
	size_t memo_piece_ = 0;
	Memo* memo_ = nullptr;  // the running transfer's record (seen_), null when not kept
	Memo cur_;
	std::unordered_map<uint64_t, Memo> seen_;
	bool skip_piece(const rt::gif::Qword* data, size_t qwords);
	Stats stats_;
};

}  // namespace rt::gs
