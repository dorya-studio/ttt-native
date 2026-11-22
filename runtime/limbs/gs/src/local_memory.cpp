// SPDX-License-Identifier: GPL-3.0-or-later
//
// local_memory.cpp -- the GS local memory shared by SoftGs and rt_render
// (include/rt_gs/local_memory.h). Moved from gs.cpp (SoftGs) unchanged in behaviour; paths of
// the reference emulator ("the pin", ARMSX2) are relative to pcsx2/GS.
#include "rt_gs/local_memory.h"

#include <algorithm>
#include <cstring>

#include "swizzle.h"

namespace rt::gs {

namespace mem {

uint32_t bpp_of(uint32_t p) {
	switch (p) {
	case psm::kCt32: case psm::kZ32: return 32;
	case psm::kCt24: case psm::kZ24: return 24;
	case psm::kCt16: case psm::kCt16s: case psm::kZ16: case psm::kZ16s: return 16;
	case psm::kT8: case psm::kT8h: return 8;
	case psm::kT4: case psm::kT4hl: case psm::kT4hh: return 4;
	default: return 0;
	}
}

namespace {
// The swizzle per storage mode, read once (swizzle.h).
struct SwizzleSet {
	swz::Swizzle s[64];
	bool ok[64] = {};
	SwizzleSet() {
		for (uint32_t p = 0; p < 64; ++p) ok[p] = swz::swizzle(p, &s[p]);
	}
};
}  // namespace

const swz::Swizzle* swizzle_of(uint32_t p) {
	static const SwizzleSet set;
	return p < 64 && set.ok[p] ? &set.s[p] : nullptr;
}

bool address(const swz::Swizzle* z, uint32_t p, int x, int y, uint32_t bp, uint32_t bw, uint32_t* out) {
	if (z && uint32_t(x) < 4096u) {
		*out = swz::table_address(*z, x, y, bp, bw);
		return true;
	}
	return swz::pixel_address(p, x, y, bp, bw, out);
}

void page_dims(uint32_t p, uint32_t& pw, uint32_t& ph) {
	if (const swz::Swizzle* z = swizzle_of(p)) {
		pw = 1u << z->sx;
		ph = 1u << z->sy;
		return;
	}
	switch (bpp_of(p)) {
	case 16: pw = 64; ph = 64; break;
	case 8: pw = p == psm::kT8h ? 64 : 128; ph = p == psm::kT8h ? 32 : 64; break;
	case 4: pw = (p == psm::kT4hl || p == psm::kT4hh) ? 64 : 128; ph = (p == psm::kT4hl || p == psm::kT4hh) ? 32 : 128; break;
	default: pw = 64; ph = 32; break;
	}
}

}  // namespace mem

using mem::bits;
using mem::bpp_of;

namespace {
// CSM1 places 256 entries in a 16x16 block with index bits 3 and 4 swapped
// [V GSClut.cpp:215-219 WriteCLUT_T32_I8_CSM1, GSClut.cpp clutTableT32I8].
void csm1_pos(uint32_t i, uint32_t n, int& x, int& y) {
	if (n == 16) {
		x = int(i & 7);
		y = int(i >> 3);
	} else {
		x = int((i & 7) | ((i & 0x10) ? 8 : 0));
		y = int(((i >> 5) << 1) | ((i >> 3) & 1));
	}
}
}  // namespace

LocalMemory::LocalMemory() : vram_(kBytes, 0), page_stamp_(kPages, 0) {}

void LocalMemory::reset() {
	std::fill(vram_.begin(), vram_.end(), uint8_t(0));
	bitbltbuf_ = trxpos_ = trxreg_ = 0;
	xfer_ = false;
	xfer_bits_ = 0;
	xfer_nbits_ = 0;
	stamp_range(MemRange{0, uint32_t(kBytes)});
	stats_ = Stats{};
}

void LocalMemory::load(const uint8_t* bytes) {
	std::copy(bytes, bytes + kBytes, vram_.begin());
	stamp_range(MemRange{0, uint32_t(kBytes)});
}

void LocalMemory::stamp_range(MemRange r) {
	++stamp_;
	const uint32_t p0 = r.lo / kPageBytes, p1 = std::min<uint32_t>((r.hi + kPageBytes - 1) / kPageBytes, kPages);
	for (uint32_t p = p0; p < p1; ++p) page_stamp_[p] = stamp_;
}

uint32_t LocalMemory::load_elem(uint32_t bpp, uint32_t a) const {
	switch (bpp) {
	case 32: case 24: {
		const size_t o = (size_t(a) * 4) % kBytes;
		uint32_t v;
		std::memcpy(&v, &vram_[o], 4);  // little-endian hosts only (darwin-aarch64, windows-x86_64)
		return bpp == 24 ? (v & 0xffffff) : v;
	}
	case 16: {
		const size_t o = (size_t(a) * 2) % kBytes;
		return uint32_t(vram_[o]) | uint32_t(vram_[o + 1]) << 8;
	}
	case 8: return vram_[size_t(a) % kBytes];
	case 4: {
		const uint8_t b = vram_[(size_t(a) >> 1) % kBytes];
		return (a & 1) ? (b >> 4) : (b & 15u);
	}
	default: return 0;
	}
}

void LocalMemory::store_elem(uint32_t bpp, uint32_t a, uint32_t v) {
	switch (bpp) {
	case 32: case 24: {
		const size_t o = (size_t(a) * 4) % kBytes;
		std::memcpy(&vram_[o], &v, bpp == 24 ? 3 : 4);  // CT24/Z24 keep the top byte
		break;
	}
	case 16: {
		const size_t o = (size_t(a) * 2) % kBytes;
		vram_[o] = uint8_t(v);
		vram_[o + 1] = uint8_t(v >> 8);
		break;
	}
	case 8: vram_[size_t(a) % kBytes] = uint8_t(v); break;
	case 4: {
		uint8_t& b = vram_[(size_t(a) >> 1) % kBytes];
		b = (a & 1) ? uint8_t((b & 0x0f) | ((v & 15) << 4)) : uint8_t((b & 0xf0) | (v & 15));
		break;
	}
	default: break;
	}
}

uint32_t LocalMemory::read_pixel(uint32_t p, uint32_t bp, uint32_t bw, int x, int y) const {
	uint32_t a = 0;
	if (!mem::address(mem::swizzle_of(p), p, x, y, bp, bw, &a)) return 0;
	if (p == psm::kT8h || p == psm::kT4hl || p == psm::kT4hh) {
		// [V GSLocalMemory.h ReadPixel8H/4HL/4HH]: the index is the top byte or nibble of a 32-bit word.
		const uint32_t word = load_elem(32, a);
		return p == psm::kT8h ? (word >> 24) : p == psm::kT4hl ? ((word >> 24) & 15) : (word >> 28);
	}
	return load_elem(bpp_of(p), a);
}

void LocalMemory::write_pixel(uint32_t p, uint32_t bp, uint32_t bw, int x, int y, uint32_t v) {
	uint32_t a = 0;
	if (!mem::address(mem::swizzle_of(p), p, x, y, bp, bw, &a)) return;
	if (p == psm::kT8h || p == psm::kT4hl || p == psm::kT4hh) {
		// [V GSLocalMemory.h WritePixel8H/4HL/4HH]: only the top byte or nibble of the 32-bit word
		// changes; the colour or Z below it stays (fonts share a frame buffer's alpha byte this way).
		uint8_t& top = vram_[(size_t(a) * 4 + 3) % kBytes];
		if (p == psm::kT8h) top = uint8_t(v);
		else if (p == psm::kT4hl) top = uint8_t((top & 0xf0) | (v & 15));
		else top = uint8_t((top & 0x0f) | ((v & 15) << 4));
		return;
	}
	store_elem(bpp_of(p), a, v);
}

// ---------------------------------------------------------------------------------------
// Transfers: host -> local (IMAGE) and local -> local (TRXDIR 2).

MemRange LocalMemory::rect_range(uint32_t bp, uint32_t bw, uint32_t p, uint32_t x0, uint32_t y0, uint32_t w, uint32_t h) {
	// Pixel (x, y) lies in page (y / ph) * ppr + x / pw after the buffer's base block, with ppr
	// the pages per page row (BW * 64 / pw; the pin's bw >> (sx - 6)) [V swizzle.h
	// table_row_base]; the bound is the end of the last page row the rectangle reaches.
	const uint64_t xm = uint64_t(x0) + w, ym = uint64_t(y0) + h;
	if (w == 0 || h == 0) return MemRange{uint32_t(bp) * 256, uint32_t(bp) * 256};
	uint32_t pw, ph;
	mem::page_dims(p, pw, ph);
	const uint64_t ppr = std::max<uint64_t>(1, (uint64_t(bw) * 64 + pw - 1) / pw);
	const uint64_t lo = uint64_t(bp) * 256;
	const uint64_t hi = lo + (((ym - 1) / ph) * ppr + (xm - 1) / pw + 1) * kPageBytes;
	if (xm > 2048 || ym > 2048 || hi > kBytes) return MemRange{0, uint32_t(kBytes)};
	return MemRange{uint32_t(lo), uint32_t(hi)};
}

MemRange LocalMemory::start_transfer() {
	xfer_x_ = bits(trxpos_, 32, 11);
	xfer_y_ = bits(trxpos_, 48, 11);
	xfer_left_ = bits(trxreg_, 0, 12) * bits(trxreg_, 32, 12);
	xfer_bits_ = 0;
	xfer_nbits_ = 0;
	xfer_ = xfer_left_ != 0;
	++stats_.transfers;
	// The pages the transfer may write; the whole memory when it wraps.
	const uint32_t dpsm = bits(bitbltbuf_, 56, 6), dbp = bits(bitbltbuf_, 32, 14), dbw = bits(bitbltbuf_, 48, 6);
	last_write_ = rect_range(dbp, dbw, dpsm, xfer_x_, xfer_y_, bits(trxreg_, 0, 12), bits(trxreg_, 32, 12));
	if (xfer_) {
		xfer_prev_.clear();
		for (uint32_t pg = last_write_.lo / kPageBytes; pg * kPageBytes < last_write_.hi && pg < kPages; ++pg)
			xfer_prev_.emplace_back(pg, page_stamp_[pg]);
		xfer_changed_ = false;
		// R6b: the record of the same transfer, valid while none of its pages was stamped since.
		memo_ = nullptr;
		memo_ok_ = false;
		memo_piece_ = 0;
		cur_.pieces.clear();
		if (skip_same_) {
			const uint64_t key = bitbltbuf_ * 0x9e3779b97f4a7c15ull ^ (trxpos_ + 0x632be59bd9b4e019ull) * 0xbf58476d1ce4e5b9ull ^
			                     trxreg_ * 0x94d049bb133111ebull;
			if (seen_.size() > 8192) seen_.clear();
			memo_ = &seen_[key];
			memo_ok_ = !memo_->pieces.empty() && memo_->stamps == xfer_prev_;
		}
		stamp_range(last_write_);
		xfer_stamp_ = stamp_;
	}
	return last_write_;
}

// R6b: true when this piece is the one the same transfer carried last time at the same place, its
// pages untouched since (memo_ok_): the position advances as if it were stored.
bool LocalMemory::skip_piece(const rt::gif::Qword* data, size_t qwords) {
	const uint32_t dpsm = bits(bitbltbuf_, 56, 6), bpp = bpp_of(dpsm);
	const bool hi = dpsm == psm::kT8h || dpsm == psm::kT4hl || dpsm == psm::kT4hh;
	if (!memo_ || xfer_nbits_ != 0 || hi || !(bpp == 32 || bpp == 16 || bpp == 8 || bpp == 4)) {
		memo_ = nullptr;
		return false;
	}
	uint64_t h = 0x84222325cbf29ce4ull ^ qwords;
	for (size_t q = 0; q < qwords; ++q) {
		h = (h ^ data[q].lo) * 0x100000001b3ull;
		h = (h ^ (h >> 29) ^ data[q].hi) * 0xbf58476d1ce4e5b9ull;
	}
	const std::pair<uint32_t, uint64_t> piece{xfer_left_, h};
	cur_.pieces.push_back(piece);
	const bool same = memo_ok_ && memo_piece_ < memo_->pieces.size() && memo_->pieces[memo_piece_] == piece;
	++memo_piece_;
	if (!same) {
		memo_ok_ = false;
		return false;
	}
	const uint32_t sx = bits(trxpos_, 32, 11), rrw = bits(trxreg_, 0, 12);
	const uint32_t n = uint32_t(std::min<uint64_t>(uint64_t(qwords) * 128 / bpp, xfer_left_));
	const uint32_t i = (xfer_x_ - sx) + n;
	xfer_y_ += i / rrw;
	xfer_x_ = sx + i % rrw;
	xfer_left_ -= n;
	if (xfer_left_ == 0) xfer_ = false;
	stats_.skipped_qwords += qwords;
	return true;
}

bool LocalMemory::local_copy() {
	// [V GSState.cpp Move (TRXDIR 2)]: SBP/SBW/SPSM, SSAX/SSAY to DBP/DBW/DPSM, DSAX/DSAY, RRW x
	// RRH; copied through a temporary so overlapping rectangles read the old contents.
	xfer_ = false;
	const uint32_t sbp = bits(bitbltbuf_, 0, 14), sbw = bits(bitbltbuf_, 16, 6), spsm = bits(bitbltbuf_, 24, 6);
	const uint32_t dbp = bits(bitbltbuf_, 32, 14), dbw = bits(bitbltbuf_, 48, 6), dpsm = bits(bitbltbuf_, 56, 6);
	const int sx = int(bits(trxpos_, 0, 11)), sy = int(bits(trxpos_, 16, 11)), dx = int(bits(trxpos_, 32, 11)),
	          dy = int(bits(trxpos_, 48, 11));
	const int w = int(bits(trxreg_, 0, 12)), h = int(bits(trxreg_, 32, 12));
	if (bpp_of(spsm) == 0 || bpp_of(dpsm) == 0) {
		++stats_.unsupported_psm;
		return false;
	}
	std::vector<uint32_t> tmp(size_t(w) * size_t(h));
	for (int y = 0; y < h; ++y)
		for (int x = 0; x < w; ++x) tmp[size_t(y) * w + x] = read_pixel(spsm, sbp, sbw, (sx + x) & 2047, (sy + y) & 2047);
	for (int y = 0; y < h; ++y)
		for (int x = 0; x < w; ++x) write_pixel(dpsm, dbp, dbw, (dx + x) & 2047, (dy + y) & 2047, tmp[size_t(y) * w + x]);
	// (Coordinates wrap at 2048: a rectangle reaching past it is bounded by all of memory.)
	last_write_ = rect_range(dbp, dbw, dpsm, uint32_t(dx), uint32_t(dy), uint32_t(w), uint32_t(h));
	stamp_range(last_write_);
	++stats_.local_copies;
	return true;
}

void LocalMemory::image(const rt::gif::Qword* data, size_t qwords) {
	if (!xfer_) return;
	bool changed = false;
	if (!skip_same_ || !skip_piece(data, qwords)) image_body(data, qwords, changed);
	// A piece that changed a byte stamps the pages again (a texture read between TRXDIR and the
	// data, as when PATH1 runs between PATH3's packets, is not kept with the old texels); a transfer
	// none of whose pieces changed a byte leaves the stamps as they were before it.
	if (changed) {
		xfer_changed_ = true;
		stamp_range(last_write_);
	}
	if (!xfer_ && !xfer_changed_ && stamp_ == xfer_stamp_) {
		for (const auto& [pg, st] : xfer_prev_) page_stamp_[pg] = st;
		++stats_.unchanged;
	}
	if (!xfer_ && memo_) {  // R6b: the transfer's record, with its pages' stamps after it
		memo_->pieces.swap(cur_.pieces);
		memo_->stamps.clear();
		for (const auto& ps : xfer_prev_) memo_->stamps.emplace_back(ps.first, page_stamp_[ps.first]);
		memo_ = nullptr;
	}
}

void LocalMemory::image_body(const rt::gif::Qword* data, size_t qwords, bool& changed) {
	stats_.image_qwords += qwords;
	const uint32_t dpsm = bits(bitbltbuf_, 56, 6), dbp = bits(bitbltbuf_, 32, 14), dbw = bits(bitbltbuf_, 48, 6),
	               bpp = bpp_of(dpsm);
	if (bpp == 0) {
		++stats_.unsupported_psm;
		xfer_ = false;
		changed = true;
		return;
	}
	const uint32_t sx = bits(trxpos_, 32, 11), rrw = bits(trxreg_, 0, 12);
	const swz::Swizzle* z = mem::swizzle_of(dpsm);
	if (bpp == 32 && xfer_nbits_ == 0 && z) {
		// 32-bit modes (CT32, Z32): every word is one pixel, so store it through the swizzle
		// tables directly, with the row's base computed once per row; the same addresses and
		// bytes as write_pixel (rt_gs test image_ct32_fast_path). Movies upload a frame this way.
		uint32_t row_y = ~0u;
		int base = 0;
		const int* row = nullptr;
		for (size_t q = 0; q < qwords && xfer_; ++q) {
			const uint32_t w[4] = {uint32_t(data[q].lo), uint32_t(data[q].lo >> 32), uint32_t(data[q].hi),
			                       uint32_t(data[q].hi >> 32)};
			for (int k = 0; k < 4 && xfer_; ++k) {
				const uint32_t y = xfer_y_ & 2047;
				if (y != row_y) {
					row_y = y;
					base = swz::table_row_base(*z, int(y), dbp, dbw);
					row = z->row[y & 7];
				}
				const uint32_t a = uint32_t(base + row[xfer_x_ & 2047]) ^ z->xr;
				uint8_t* dst = &vram_[(size_t(a) * 4) % kBytes];
				if (std::memcmp(dst, &w[k], 4) != 0) {
					std::memcpy(dst, &w[k], 4);
					changed = true;
				}
				if (++xfer_x_ == sx + rrw) {
					xfer_x_ = sx;
					++xfer_y_;
				}
				if (--xfer_left_ == 0) xfer_ = false;
			}
		}
		return;
	}
	const bool hi = dpsm == psm::kT8h || dpsm == psm::kT4hl || dpsm == psm::kT4hh;
	if ((bpp == 16 || bpp == 8 || bpp == 4) && xfer_nbits_ == 0 && z && !hi) {
		// R4: the 16-, 8- and 4-bit modes the same way: a qword holds whole pixels, each stored
		// through the swizzle tables with the row's base once per row (the same addresses and bytes
		// as write_pixel; rt_gs test image_small_fast_path). TTT's fight uploads about 1 MB a VBLANK,
		// most of it T8 and T4, and the per-pixel path was most of rt_render's CPU time.
		// R6b: whole runs of a row at a time (the row's base and table once per run, the pixels read
		// straight from the data in order), not one pixel through the loop's bookkeeping.
		const uint8_t* src = reinterpret_cast<const uint8_t*>(data);
		static_assert(sizeof(rt::gif::Qword) == 16, "Qword layout");
		const uint64_t avail = uint64_t(qwords) * 128 / bpp;
		const uint32_t total = uint32_t(std::min<uint64_t>(avail, xfer_left_));
		const int xr = z->xr;
		bool ch = false;
		for (uint32_t i = 0; i < total;) {
			const uint32_t y = xfer_y_ & 2047;
			const int base = swz::table_row_base(*z, int(y), dbp, dbw);
			const int* row = z->row[y & 7];
			const uint32_t run = std::min(total - i, sx + rrw - xfer_x_);
			const uint32_t x0 = xfer_x_;
			if (bpp == 16) {
				for (uint32_t k = 0; k < run; ++k) {
					const uint32_t a = uint32_t(base + row[(x0 + k) & 2047]) ^ uint32_t(xr);
					uint8_t* d = &vram_[(size_t(a) * 2) % kBytes];
					const uint8_t* s2 = src + size_t(i + k) * 2;
					ch |= d[0] != s2[0] || d[1] != s2[1];
					d[0] = s2[0];
					d[1] = s2[1];
				}
			} else if (bpp == 8) {
				for (uint32_t k = 0; k < run; ++k) {
					const uint32_t a = uint32_t(base + row[(x0 + k) & 2047]) ^ uint32_t(xr);
					uint8_t& b = vram_[size_t(a) % kBytes];
					const uint8_t v = src[i + k];
					ch |= b != v;
					b = v;
				}
			} else {
				for (uint32_t k = 0; k < run; ++k) {
					const uint32_t a = uint32_t(base + row[(x0 + k) & 2047]) ^ uint32_t(xr);
					const uint32_t j = i + k;
					const uint8_t v = uint8_t((src[j >> 1] >> ((j & 1) * 4)) & 15);
					uint8_t& b = vram_[(size_t(a) >> 1) % kBytes];
					const uint8_t nb = (a & 1) ? uint8_t((b & 0x0f) | (v << 4)) : uint8_t((b & 0xf0) | v);
					ch |= b != nb;
					b = nb;
				}
			}
			i += run;
			xfer_x_ += run;
			if (xfer_x_ == sx + rrw) {
				xfer_x_ = sx;
				++xfer_y_;
			}
		}
		changed |= ch;
		xfer_left_ -= total;
		if (xfer_left_ == 0) xfer_ = false;
		return;
	}
	for (size_t q = 0; q < qwords && xfer_; ++q) {
		const uint64_t halves[2] = {data[q].lo, data[q].hi};
		for (uint64_t h : halves) {
			for (int part = 0; part < 2 && xfer_; ++part) {
				xfer_bits_ |= uint64_t(uint32_t(h >> (32 * part))) << xfer_nbits_;
				xfer_nbits_ += 32;
				while (xfer_nbits_ >= bpp && xfer_) {
					const uint32_t px = uint32_t(xfer_bits_ & ((uint64_t(1) << bpp) - 1));
					xfer_bits_ >>= bpp;
					xfer_nbits_ -= bpp;
					write_pixel(dpsm, dbp, dbw, int(xfer_x_ & 2047), int(xfer_y_ & 2047), px);
					changed = true;
					if (++xfer_x_ == sx + rrw) {
						xfer_x_ = sx;
						++xfer_y_;
					}
					if (--xfer_left_ == 0) xfer_ = false;
				}
			}
		}
	}
}

// ---------------------------------------------------------------------------------------
// CLUT.

MemRange LocalMemory::clut_range(uint64_t t0, uint64_t texclut) {
	const uint32_t p = bits(t0, 20, 6), cbp = bits(t0, 37, 14), cpsm = bits(t0, 51, 4), csm = bits(t0, 55, 1);
	const uint32_t n = (p == psm::kT8 || p == psm::kT8h) ? 256 : 16;
	const bool c32 = cpsm == psm::kCt32 || cpsm == psm::kCt24;
	const uint32_t cbw = bits(texclut, 0, 6), cou = bits(texclut, 6, 6), cov = bits(texclut, 12, 10);
	const uint32_t xm = csm == 0 ? 15 : cou * 16 + n - 1, ym = csm == 0 ? 15 : cov;
	const uint32_t bw = csm == 0 ? 1 : std::max(cbw, 1u);
	const uint32_t pw = 64, ph = c32 ? 32 : 64;
	const uint64_t lo = uint64_t(cbp) * 256;
	const uint64_t hi = lo + uint64_t(ym / ph + 1) * bw * kPageBytes + uint64_t(xm / pw + 1) * kPageBytes + kPageBytes;
	return hi > kBytes ? MemRange{0, uint32_t(kBytes)} : MemRange{uint32_t(lo), uint32_t(hi)};
}

bool LocalMemory::load_clut(uint64_t t0, uint64_t texclut, uint16_t clut[512]) const {
	const uint32_t p = bits(t0, 20, 6), cbp = bits(t0, 37, 14), cpsm = bits(t0, 51, 4), csm = bits(t0, 55, 1),
	               csa = bits(t0, 56, 5);
	if (!mem::indexed(p)) return false;
	const uint32_t n = (p == psm::kT8 || p == psm::kT8h) ? 256 : 16;
	const bool c32 = cpsm == psm::kCt32 || cpsm == psm::kCt24;
	const uint32_t cp = c32 ? psm::kCt32 : (cpsm == psm::kCt16s ? psm::kCt16s : psm::kCt16);
	const uint32_t cbw = bits(texclut, 0, 6), cou = bits(texclut, 6, 6), cov = bits(texclut, 12, 10);
	for (uint32_t i = 0; i < n; ++i) {
		int x, y;
		uint32_t bw = 1;
		if (csm == 0) {
			csm1_pos(i, n, x, y);
		} else {  // CSM2: one row at (COU * 16, COV) in a CBW-wide buffer [V GSClut.cpp WriteCLUT*_CSM2]
			x = int(cou * 16 + i);
			y = int(cov);
			bw = cbw;
		}
		uint32_t c = 0, a = 0;
		if (mem::address(mem::swizzle_of(cp), cp, x, y, cbp, bw, &a)) c = load_elem(bpp_of(cp), a);
		if (c32) {
			const uint32_t o = n == 256 ? i : ((csa & 15) * 16 + i);
			clut[o] = uint16_t(c);
			clut[o + 256] = uint16_t(c >> 16);
		} else {
			const uint32_t o = n == 256 ? i : (csa * 16 + i);
			clut[o & 511] = uint16_t(c);
		}
	}
	return true;
}

// ---------------------------------------------------------------------------------------
// Texel decoding.

void LocalMemory::decode(uint32_t p, uint32_t tbp, uint32_t tbw, int x0, int y0, int w, int h, uint32_t* out,
                         uint64_t* pages, uint64_t* blocks) const {
	const swz::Swizzle* z = mem::swizzle_of(p);
	const uint32_t bpp = bpp_of(p);
	const bool hi = p == psm::kT8h || p == psm::kT4hl || p == psm::kT4hh;
	if (!z || bpp == 0) {
		std::fill(out, out + size_t(w) * size_t(h), 0u);
		return;
	}
	const uint32_t ebytes_shift = bpp >= 24 || hi ? 2 : bpp == 16 ? 1 : 0;  // element to byte (T4: >> 1 below)
	for (int y = 0; y < h; ++y) {
		const int yy = (y0 + y) & 2047;
		const int base = swz::table_row_base(*z, yy, tbp, tbw);
		const int* row = z->row[yy & 7];
		uint32_t* o = out + size_t(y) * size_t(w);
		uint32_t last_page = ~0u, last_block = ~0u;
		for (int x = 0; x < w; ++x) {
			const int xx = (x0 + x) & 2047;
			const uint32_t a = uint32_t(base + row[xx]) ^ z->xr;
			if (pages || blocks) {
				const size_t byte = (bpp == 4 && !hi ? (size_t(a) >> 1) : (size_t(a) << ebytes_shift)) % kBytes;
				const uint32_t pg = uint32_t(byte / kPageBytes), bk = uint32_t(byte / kBlockBytes);
				if (pages && pg != last_page) {
					pages[pg >> 6] |= uint64_t(1) << (pg & 63);
					last_page = pg;
				}
				if (blocks && bk != last_block) {
					blocks[bk >> 6] |= uint64_t(1) << (bk & 63);
					last_block = bk;
				}
			}
			if (hi) {
				const uint32_t word = load_elem(32, a);
				o[x] = p == psm::kT8h ? (word >> 24) : p == psm::kT4hl ? ((word >> 24) & 15) : (word >> 28);
			} else {
				o[x] = load_elem(bpp, a);
			}
		}
	}
}

}  // namespace rt::gs
