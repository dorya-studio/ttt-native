// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_ipu: the EE's image processing unit as a temporary device (runtime/ipu/README.md).
//
// Written for this project from:
//   - ISO/IEC 13818-2 (MPEG-2 video): the VLC tables of Annex B (src/vlc.h), the intra DC
//     differential and its predictors (7.2.1), run/level decoding and escapes (7.2.2, with the
//     ISO/IEC 11172-2 MPEG-1 escape), the zig-zag and alternate scans (7.3), inverse quantisation
//     with the linear and non-linear quantiser scales, saturation (7.4) and the 8x8 inverse DCT
//     (Annex A; src/idct.h);
//   - the public description of the PS2 IPU: the registers IPU_CMD, IPU_CTRL, IPU_BP and IPU_TOP,
//     the input and output FIFOs on DMA channels 4 and 3, the commands BCLR, IDEC, BDEC, VDEC,
//     FDEC, SETIQ, SETVQ, CSC, PACK and SETTH with their option fields, the ITU-R BT.601 colour
//     conversion, the 4x4 dither, the alpha thresholds and the vector quantisation to a 16-entry
//     CLUT;
//   - this runtime's own header, README and tests (runtime/ipu/tests/test_ipu.cpp), and the
//     outputs of the previous device used as a black box.
// No emulator or decoder source was consulted.
#include "rt_ipu.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <deque>
#include <vector>

#include "idct.h"
#include "rt_snap.hpp"
#include "vlc.h"

namespace {

using rt::ipu::vlc::Code;

// ---- VLC lookup -------------------------------------------------------------------------------

struct Entry {
	int16_t a = 0, b = 0;
	uint8_t len = 0;  // 0 = no code with this prefix
};

template <size_t N>
struct Table {
	unsigned bits = 0;
	std::vector<Entry> e;
	Table(const Code (&codes)[N], unsigned max_bits) : bits(max_bits), e(size_t(1) << max_bits) {
		for (const Code &c : codes) {
			unsigned len = 0, v = 0;
			for (const char *p = c.bits; *p; ++p) {
				if (*p != '0' && *p != '1') continue;
				v = (v << 1) | unsigned(*p - '0');
				++len;
			}
			const unsigned free_bits = max_bits - len;
			for (unsigned k = 0; k < (1u << free_bits); ++k) {
				Entry &x = e[(v << free_bits) | k];
				x.a = c.a;
				x.b = c.b;
				x.len = static_cast<uint8_t>(len);
			}
		}
	}
	const Entry &at(uint32_t peeked) const { return e[peeked]; }
};

const Table<std::size(rt::ipu::vlc::kMba)> &t_mba() {
	static const Table<std::size(rt::ipu::vlc::kMba)> t(rt::ipu::vlc::kMba, 11);
	return t;
}
const Table<std::size(rt::ipu::vlc::kMbI)> &t_mbi() {
	static const Table<std::size(rt::ipu::vlc::kMbI)> t(rt::ipu::vlc::kMbI, 6);
	return t;
}
const Table<std::size(rt::ipu::vlc::kMbP)> &t_mbp() {
	static const Table<std::size(rt::ipu::vlc::kMbP)> t(rt::ipu::vlc::kMbP, 6);
	return t;
}
const Table<std::size(rt::ipu::vlc::kMbB)> &t_mbb() {
	static const Table<std::size(rt::ipu::vlc::kMbB)> t(rt::ipu::vlc::kMbB, 6);
	return t;
}
const Table<std::size(rt::ipu::vlc::kCbp)> &t_cbp() {
	static const Table<std::size(rt::ipu::vlc::kCbp)> t(rt::ipu::vlc::kCbp, 9);
	return t;
}
const Table<std::size(rt::ipu::vlc::kMotion)> &t_motion() {
	static const Table<std::size(rt::ipu::vlc::kMotion)> t(rt::ipu::vlc::kMotion, 10);
	return t;
}
const Table<std::size(rt::ipu::vlc::kDmv)> &t_dmv() {
	static const Table<std::size(rt::ipu::vlc::kDmv)> t(rt::ipu::vlc::kDmv, 2);
	return t;
}
const Table<std::size(rt::ipu::vlc::kDcLuma)> &t_dcl() {
	static const Table<std::size(rt::ipu::vlc::kDcLuma)> t(rt::ipu::vlc::kDcLuma, 9);
	return t;
}
const Table<std::size(rt::ipu::vlc::kDcChroma)> &t_dcc() {
	static const Table<std::size(rt::ipu::vlc::kDcChroma)> t(rt::ipu::vlc::kDcChroma, 10);
	return t;
}
const Table<std::size(rt::ipu::vlc::kDctZero)> &t_dct0() {
	static const Table<std::size(rt::ipu::vlc::kDctZero)> t(rt::ipu::vlc::kDctZero, 16);
	return t;
}
const Table<std::size(rt::ipu::vlc::kDctOne)> &t_dct1() {
	static const Table<std::size(rt::ipu::vlc::kDctOne)> t(rt::ipu::vlc::kDctOne, 16);
	return t;
}

// ---- scans, quantiser scale, IDCT, colour ---------------------------------------------------

// Raster position of each scan index (ISO/IEC 13818-2 figure 7-2 and 7-3).
constexpr uint8_t kZigzag[64] = {
	0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,  12, 19, 26, 33, 40, 48,
	41, 34, 27, 20, 13, 6,  7,  14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23,
	30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};
constexpr uint8_t kAlternate[64] = {
	0,  8,  16, 24, 1,  9,  2,  10, 17, 25, 32, 40, 48, 56, 57, 49, 41, 33, 26, 18, 3,  11,
	4,  12, 19, 27, 34, 42, 50, 58, 35, 43, 51, 59, 20, 28, 5,  13, 6,  14, 21, 29, 36, 44,
	52, 60, 37, 45, 53, 61, 22, 30, 7,  15, 23, 31, 38, 46, 54, 62, 39, 47, 55, 63};
// Table 7-6, quantiser_scale for q_scale_type 1.
constexpr uint8_t kNonLinear[32] = {0,  1,  2,  3,  4,  5,  6,  7,  8,  10, 12, 14, 16, 18, 20,  22,
                                    24, 28, 32, 36, 40, 44, 48, 52, 56, 64, 72, 80, 88, 96, 104, 112};

// The 4x4 ordered dither added before RGB16's 5-bit truncation.
constexpr int kDither[4][4] = {{-4, 0, -3, 1}, {2, -2, 3, -1}, {-3, 1, -4, 0}, {3, -1, 2, -2}};

inline int clamp255(int v) { return v < 0 ? 0 : (v > 255 ? 255 : v); }

struct Qw {
	uint8_t b[16];
};

} // namespace

// ---- the device ---------------------------------------------------------------------------------

struct RtIpu {
	// registers
	uint32_t ctrl = 0;      // IDP, AS, IVF, QST, MP1, PCT as written; CBP, ECD and SCD as set
	uint32_t data = 0;      // IPU_CMD's DATA after VDEC/FDEC
	uint32_t code = 0, opt = 0;  // the command in progress
	bool busy = false;
	bool data_is_result = false;  // VDEC/FDEC: CMD reads DATA, else the next 32 stream bits

	// streams
	std::deque<Qw> in;
	uint32_t bp = 0;       // bits consumed of in.front()
	uint32_t limit = RT_IPU_IN_DEPTH;
	std::deque<Qw> out;

	// tables and decoder state
	uint8_t iq[64] = {}, niq[64] = {};  // in scan order, as SETIQ sends them
	uint16_t clut[16] = {};
	uint32_t th0 = 0, th1 = 0;
	int32_t dc[3] = {128, 128, 128};
	uint32_t qsc = 0;
	uint32_t mbs_left = 0;  // CSC/PACK macroblocks
	bool first_unit = true, first_mb = true;
	bool mba_done = false;  // IDEC: the next macroblock's address increment is consumed
	uint32_t top = 0;       // IPU_TOP's word, latched when a command ends (see peek_rules below)
	bool top_busy = false;  // IPU_TOP bit 63: the latched word is not valid

	RtIpuHooks hooks{};
	RtIpuStats stats{};
	bool in_dma = false;
};

namespace {

// A reader over the input for one unit; nothing is consumed until commit().
struct Reader {
	const RtIpu &u;
	uint64_t pos;  // bit position from the start of u.in.front()
	bool starved = false;
	explicit Reader(const RtIpu &ipu) : u(ipu), pos(ipu.bp) {}
	uint64_t avail() const {
		const uint64_t total = uint64_t(u.in.size()) * 128;
		return pos < total ? total - pos : 0;
	}
	uint32_t bit_at(uint64_t p) const {
		const Qw &q = u.in[size_t(p >> 7)];
		const uint32_t i = uint32_t(p & 127);
		return (q.b[i >> 3] >> (7 - (i & 7))) & 1u;
	}
	uint32_t peek(unsigned n) {
		if (n == 0) return 0;
		if (avail() < n) {
			starved = true;
			uint32_t v = 0;
			const uint64_t have = avail();
			for (unsigned i = 0; i < n; ++i) v = (v << 1) | (i < have ? bit_at(pos + i) : 0u);
			return v;
		}
		uint32_t v = 0;
		uint64_t p = pos;
		unsigned left = n;
		while (left) {
			const uint32_t i = uint32_t(p & 127);
			if ((i & 7) == 0 && left >= 8) {
				v = (v << 8) | u.in[size_t(p >> 7)].b[i >> 3];
				p += 8;
				left -= 8;
			} else {
				v = (v << 1) | bit_at(p);
				++p;
				--left;
			}
		}
		return v;
	}
	void skip(unsigned n) { pos += n; }
	uint32_t get(unsigned n) {
		const uint32_t v = peek(n);
		skip(n);
		return v;
	}
	bool need(unsigned n) {
		if (avail() < n) starved = true;
		return !starved;
	}
	void align() { pos = (pos + 7) & ~uint64_t(7); }
	template <class T>
	const Entry &vlc(const T &t) {
		const Entry &e = t.at(peek(t.bits));
		if (e.len) skip(e.len);
		return e;
	}
	void bytes(uint8_t *dst, size_t n) {
		if (avail() < uint64_t(n) * 8) {
			starved = true;
			return;
		}
		if ((pos & 7) == 0) {
			for (size_t i = 0; i < n; ++i) {
				const uint64_t p = pos + uint64_t(i) * 8;
				dst[i] = u.in[size_t(p >> 7)].b[(p & 127) >> 3];
			}
			pos += uint64_t(n) * 8;
		} else {
			for (size_t i = 0; i < n; ++i) dst[i] = static_cast<uint8_t>(get(8));
		}
	}
};

void hash_out(RtIpu *u, const Qw &q) {
	uint64_t h = u->stats.out_hash ? u->stats.out_hash : 0xcbf29ce484222325ull;
	for (uint8_t b : q.b) {
		h ^= b;
		h *= 0x100000001b3ull;
	}
	u->stats.out_hash = h;
}

void irq(RtIpu *u) {
	if (u->hooks.irq) u->hooks.irq(u->hooks.user);
}

uint32_t ctrl_field(const RtIpu *u, uint32_t shift, uint32_t mask) { return (u->ctrl >> shift) & mask; }

// ---- macroblock decoding -------------------------------------------------------------------

struct Mb {
	int16_t y[256], cb[64], cr[64];  // BDEC's 16-bit values, raster order per plane
};

// One block's coefficients into raster order (dequantised), then the IDCT. Returns false on a
// stream error (bad code, run past the block).
bool decode_block(RtIpu *u, Reader &r, bool intra, int comp, int32_t blk[64], bool &err) {
	std::memset(blk, 0, 64 * sizeof(int32_t));
	const bool mpeg1 = ctrl_field(u, 23, 1);
	const bool alt = ctrl_field(u, 20, 1);
	const bool ivf = ctrl_field(u, 21, 1) && !mpeg1;  // MPEG-1 has only table zero
	const uint8_t *scan = alt ? kAlternate : kZigzag;
	const uint32_t qs = ctrl_field(u, 22, 1) ? kNonLinear[u->qsc & 31] : (u->qsc & 31) * 2;
	const uint8_t *w = intra ? u->iq : u->niq;
	int i = 0;
	if (intra) {
		const Entry &e = comp == 0 ? r.vlc(t_dcl()) : r.vlc(t_dcc());
		if (!e.len) {
			err = true;
			return false;
		}
		int diff = 0;
		if (e.a) {
			const uint32_t bits = r.get(unsigned(e.a));
			diff = bits < (1u << (e.a - 1)) ? int(bits) - int((1u << e.a) - 1) : int(bits);
		}
		u->dc[comp] += diff;
		const uint32_t idp = ctrl_field(u, 16, 3);
		blk[0] = u->dc[comp] << (3 - idp);
		i = 1;
	}
	const auto &tab = (intra && ivf) ? t_dct1() : t_dct0();
	bool first = !intra;
	for (;;) {
		if (r.starved) return false;
		int run, level;
		bool neg;
		if (first && r.peek(1)) {  // non-intra first coefficient: "1s" is run 0, level 1
			r.skip(1);
			run = 0;
			level = 1;
			neg = r.get(1);
		} else {
			const Entry &e = r.vlc(tab);
			if (!e.len) {
				err = true;
				return false;
			}
			if (e.a == rt::ipu::vlc::kEob) break;
			if (e.a == rt::ipu::vlc::kEscape) {
				run = int(r.get(6));
				if (mpeg1) {
					int l = int(r.get(8));
					if (l == 0) l = int(r.get(8));
					else if (l == 128) l = int(r.get(8)) - 256;
					else if (l > 128) l -= 256;
					level = l;
				} else {
					int l = int(r.get(12));
					level = l >= 2048 ? l - 4096 : l;
				}
				neg = level < 0;
				level = neg ? -level : level;
			} else {
				run = e.a;
				level = e.b;
				neg = r.get(1);
			}
		}
		first = false;
		i += run;
		if (i > 63) {
			err = true;
			return false;
		}
		const int pos = scan[i];
		const uint32_t wi = w[i];
		// Dequantise the signed value (an arithmetic shift: negative values round down).
		const int32_t sl = neg ? -int32_t(level) : int32_t(level);
		int32_t v = intra ? (sl * int32_t(qs) * int32_t(wi)) >> 4 : ((2 * sl + (neg ? -1 : 1)) * int32_t(qs) * int32_t(wi)) >> 5;
		if (mpeg1 && v) v = (v - 1) | 1;
		blk[pos] = std::clamp<int32_t>(v, -2048, 2047);
		++i;
	}
	rt::ipu::idct8x8(blk);
	return true;
}

// Places an 8x8 block of a luma quadrant (frame or field DCT) or a chroma plane.
void put_block(int16_t *plane, int stride, int bx, int by, bool field, const int32_t blk[64], bool clamp) {
	for (int y = 0; y < 8; ++y) {
		const int row = field ? (by / 8) + 2 * y : by + y;
		for (int x = 0; x < 8; ++x) {
			int32_t v = blk[8 * y + x];
			if (clamp) v = clamp255(v);
			plane[row * stride + bx + x] = static_cast<int16_t>(v);
		}
	}
}

// Decodes one macroblock's blocks. cbp: bit 5 = Y0 ... bit 0 = Cr.
bool decode_mb(RtIpu *u, Reader &r, bool intra, uint32_t cbp, bool field_dct, Mb &mb, bool &err) {
	std::memset(&mb, 0, sizeof mb);
	int32_t blk[64];
	for (int b = 0; b < 6; ++b) {
		if (!(cbp & (0x20u >> b))) continue;
		const int comp = b < 4 ? 0 : b - 3;
		if (!decode_block(u, r, intra, comp, blk, err)) return false;
		if (b < 4) put_block(mb.y, 16, (b & 1) * 8, field_dct ? (b >> 1) * 8 : (b >> 1) * 8, field_dct, blk, intra);
		else put_block(b == 4 ? mb.cb : mb.cr, 8, 0, 0, false, blk, intra);
	}
	return true;
}

// ---- colour conversion ------------------------------------------------------------------------

struct Rgba {
	int r, g, b, a;
};

Rgba ycc(int y, int cb, int cr) {
	const int lum = (0x95 * std::max(y - 16, 0)) >> 6;  // luma below black (16) is black
	const int rcr = (0xCC * (cr - 128)) >> 6;
	const int gcr = (-0x68 * (cr - 128)) >> 6;
	const int gcb = (-0x32 * (cb - 128)) >> 6;
	const int bcb = (0x102 * (cb - 128)) >> 6;
	return {clamp255((lum + rcr + 1) >> 1), clamp255((lum + gcr + gcb + 1) >> 1), clamp255((lum + bcb + 1) >> 1), 0x80};
}

void threshold(const RtIpu *u, Rgba &p) {
	if (p.r < int(u->th0) && p.g < int(u->th0) && p.b < int(u->th0)) {
		p = {0, 0, 0, 0};
	} else if (p.r < int(u->th1) && p.g < int(u->th1) && p.b < int(u->th1)) {
		p.a = 0x40;
	}
}

uint16_t to16(const Rgba &p, int x, int y, bool dither) {
	const int d = dither ? kDither[y & 3][x & 3] : 0;
	const int r = clamp255(p.r + d) >> 3, g = clamp255(p.g + d) >> 3, b = clamp255(p.b + d) >> 3;
	return static_cast<uint16_t>(r | (g << 5) | (b << 10) | (p.a == 0x40 ? 0x8000 : 0));  // A = 1 only for the half-transparent 0x40
}

// 256 pixels from planes of 8-bit YCbCr into RGB32 (1024 bytes) or RGB16 (512 bytes).
void convert(const RtIpu *u, const uint8_t *y, const uint8_t *cb, const uint8_t *cr, bool rgb16, bool dither,
             bool sgn, std::vector<uint8_t> &dst) {
	dst.resize(rgb16 ? 512 : 1024);
	for (int py = 0; py < 16; ++py)
		for (int px = 0; px < 16; ++px) {
			const int c = (py >> 1) * 8 + (px >> 1);
			Rgba p = ycc(y[py * 16 + px], cb[c], cr[c]);
			threshold(u, p);
			const int i = py * 16 + px;
			if (rgb16) {
				const uint16_t v = to16(p, px, py, dither);
				dst[2 * i] = static_cast<uint8_t>(v);
				dst[2 * i + 1] = static_cast<uint8_t>(v >> 8);
			} else {
				const uint8_t bias = sgn ? 0x80 : 0;
				dst[4 * i] = static_cast<uint8_t>(p.r ^ bias);
				dst[4 * i + 1] = static_cast<uint8_t>(p.g ^ bias);
				dst[4 * i + 2] = static_cast<uint8_t>(p.b ^ bias);
				dst[4 * i + 3] = static_cast<uint8_t>(p.a);
			}
		}
}

// ---- units ----------------------------------------------------------------------------------

enum class Unit { More, Done, Starved };

void emit(RtIpu *u, const uint8_t *p, size_t n, std::vector<uint8_t> &pending) {
	(void)u;
	pending.insert(pending.end(), p, p + n);
}

// The end-of-slice scan: byte-align, then skip zero bytes until a start code (SCD) or a non-zero
// word that is not one (ECD).
bool scan_start_code(RtIpu *u, Reader &r) {
	r.align();
	for (;;) {
		if (!r.need(32)) return false;
		const uint32_t w = r.peek(32);
		if ((w >> 8) == 1) {
			u->ctrl |= RT_IPU_CTRL_SCD;
			return true;
		}
		if ((w >> 8) != 0) {
			u->ctrl |= RT_IPU_CTRL_ECD;
			return true;
		}
		r.skip(8);
	}
}

bool fb_skip(RtIpu *u, Reader &r) {
	if (!u->first_unit || u->code == RT_IPU_CSC || u->code == RT_IPU_PACK) return true;
	const unsigned fb = u->opt & 0x3F;
	if (!r.need(fb)) return false;
	r.skip(fb);
	return true;
}

Unit unit_bdec(RtIpu *u, Reader &r, std::vector<uint8_t> &pending, int32_t dc_save[3]) {
	(void)dc_save;
	if (!u->first_mb) {
		// After the macroblock's output has been drained: the slice ends when no macroblock
		// follows, and then the start code is looked for. The test looks at 8 zero bits, not the
		// standard's 23 (equal on valid streams; the previous device's rule, black box); the
		// 23-bit wait is kept.
		if (!r.need(23)) return Unit::Starved;
		if (r.peek(8) == 0 && !scan_start_code(u, r)) return Unit::Starved;
		return Unit::Done;
	}
	if (!fb_skip(u, r)) return Unit::Starved;
	const bool mbi = (u->opt >> 27) & 1, dcr = (u->opt >> 26) & 1, dt = (u->opt >> 25) & 1;
	if (u->first_unit) {
		u->qsc = (u->opt >> 16) & 31;
		if (dcr) {
			const int32_t reset = 128 << ctrl_field(u, 16, 3);
			u->dc[0] = u->dc[1] = u->dc[2] = reset;
		}
	}
	uint32_t cbp = 0x3F;
	bool err = false;
	if (!mbi) {
		const Entry &e = r.vlc(t_cbp());
		if (r.starved) return Unit::Starved;
		if (!e.len) err = true;
		cbp = uint32_t(e.a) & 0x3F;
	}
	Mb mb;
	if (!err && !decode_mb(u, r, mbi, cbp, dt, mb, err) && !err) return Unit::Starved;
	if (r.starved) return Unit::Starved;
	u->ctrl = (u->ctrl & ~(0x3Fu << 8)) | (cbp << 8);
	if (err) u->ctrl |= RT_IPU_CTRL_ECD;
	uint8_t buf[768];
	std::memcpy(buf, mb.y, 512);
	std::memcpy(buf + 512, mb.cb, 128);
	std::memcpy(buf + 640, mb.cr, 128);
	emit(u, buf, sizeof buf, pending);
	++u->stats.macroblocks;
	if (!mbi) ++u->stats.non_intra;
	u->first_mb = false;
	return Unit::More;
}

Unit unit_idec(RtIpu *u, Reader &r, std::vector<uint8_t> &pending) {
	if (!fb_skip(u, r)) return Unit::Starved;
	if (u->first_unit) {
		u->qsc = (u->opt >> 16) & 31;
		const int32_t reset = 128 << ctrl_field(u, 16, 3);
		u->dc[0] = u->dc[1] = u->dc[2] = reset;
	}
	if (!u->first_mb && !u->mba_done) {
		// The end of the slice, or the next macroblock's address increment (escapes add 33,
		// stuffing is skipped), committed as a step of its own. Intra slices code every
		// macroblock; a larger increment resets the DC predictors as a skipped macroblock would.
		// A leading 1 is an increment of 1 (no slice end can start with it): it needs only the
		// decoder's 17-bit window, not the 23 bits of the end test (which, as in BDEC, looks
		// at 8 zero bits).
		if (!r.need(17)) return Unit::Starved;
		if (r.peek(1) == 1) {
			r.skip(1);
			u->mba_done = true;
			return Unit::More;
		}
		if (!r.need(23)) return Unit::Starved;
		if (r.peek(8) == 0) {
			if (!scan_start_code(u, r)) return Unit::Starved;
			u->ctrl |= 0x3Fu << 8;  // the slice's end: CBP reads all blocks coded
			return Unit::Done;
		}
		uint32_t inc = 0;
		for (;;) {
			if (!r.need(17)) return Unit::Starved;  // each lookup needs the 17-bit window
			const Entry &e = r.vlc(t_mba());
			if (r.starved) return Unit::Starved;
			if (!e.len) {
				u->ctrl |= RT_IPU_CTRL_ECD;
				return Unit::Done;
			}
			if (e.a == rt::ipu::vlc::kMbaStuffing) continue;
			if (e.a == rt::ipu::vlc::kMbaEscape) {
				inc += 33;
				continue;
			}
			inc += uint32_t(e.a);
			break;
		}
		if (inc > 1) {
			const int32_t reset = 128 << ctrl_field(u, 16, 3);
			u->dc[0] = u->dc[1] = u->dc[2] = reset;
		}
		u->mba_done = true;
		return Unit::More;
	}
	const Entry &t = r.vlc(t_mbi());
	if (r.starved) return Unit::Starved;
	if (!t.len) {
		u->ctrl |= RT_IPU_CTRL_ECD;
		return Unit::Done;
	}
	bool field = false;
	if ((u->opt >> 24) & 1) field = r.get(1);
	if (t.a & rt::ipu::vlc::kQuant) u->qsc = r.get(5);
	Mb mb;
	bool err = false;
	if (!decode_mb(u, r, true, 0x3F, field, mb, err)) {
		if (r.starved) return Unit::Starved;
		u->ctrl |= RT_IPU_CTRL_ECD;
		return Unit::Done;
	}
	if (r.starved) return Unit::Starved;
	uint8_t y[256], cb[64], cr[64];
	for (int i = 0; i < 256; ++i) y[i] = static_cast<uint8_t>(mb.y[i]);
	for (int i = 0; i < 64; ++i) {
		cb[i] = static_cast<uint8_t>(mb.cb[i]);
		cr[i] = static_cast<uint8_t>(mb.cr[i]);
	}
	std::vector<uint8_t> px;
	convert(u, y, cb, cr, (u->opt >> 27) & 1, (u->opt >> 26) & 1, (u->opt >> 25) & 1, px);
	emit(u, px.data(), px.size(), pending);
	++u->stats.macroblocks;
	u->ctrl = (u->ctrl & ~(7u << 24)) | (1u << 24);  // I pictures: PCT reads 1
	u->first_mb = false;
	u->mba_done = false;
	return Unit::More;
}

Unit unit_csc(RtIpu *u, Reader &r, std::vector<uint8_t> &pending) {
	if (!fb_skip(u, r)) return Unit::Starved;
	if (u->mbs_left == 0) return Unit::Done;
	uint8_t raw[384];
	r.bytes(raw, sizeof raw);
	if (r.starved) return Unit::Starved;
	std::vector<uint8_t> px;
	convert(u, raw, raw + 256, raw + 320, (u->opt >> 27) & 1, (u->opt >> 26) & 1, false, px);
	emit(u, px.data(), px.size(), pending);
	return --u->mbs_left ? Unit::More : Unit::Done;
}

Unit unit_pack(RtIpu *u, Reader &r, std::vector<uint8_t> &pending) {
	if (!fb_skip(u, r)) return Unit::Starved;
	if (u->mbs_left == 0) return Unit::Done;
	uint8_t raw[1024];
	r.bytes(raw, sizeof raw);
	if (r.starved) return Unit::Starved;
	const bool rgb16 = (u->opt >> 27) & 1, dither = (u->opt >> 26) & 1;
	uint8_t outb[512];
	size_t n = 0;
	for (int i = 0; i < 256; ++i) {
		const Rgba p{raw[4 * i], raw[4 * i + 1], raw[4 * i + 2], raw[4 * i + 3]};
		const uint16_t v = to16(p, i & 15, i >> 4, dither);
		if (rgb16) {
			outb[n++] = static_cast<uint8_t>(v);
			outb[n++] = static_cast<uint8_t>(v >> 8);
			continue;
		}
		// INDX4: the CLUT entry nearest in RGB (5 bits each), first of equals; even pixel in the
		// low nibble.
		int best = 0, best_d = 1 << 30;
		for (int k = 0; k < 16; ++k) {
			const int dr = int(v & 31) - int(u->clut[k] & 31);
			const int dg = int((v >> 5) & 31) - int((u->clut[k] >> 5) & 31);
			const int db = int((v >> 10) & 31) - int((u->clut[k] >> 10) & 31);
			const int d = dr * dr + dg * dg + db * db;
			if (d < best_d) {
				best_d = d;
				best = k;
			}
		}
		if (i & 1) outb[n++] |= static_cast<uint8_t>(best << 4);
		else outb[n] = static_cast<uint8_t>(best);
	}
	emit(u, outb, n, pending);
	return --u->mbs_left ? Unit::More : Unit::Done;
}

Unit unit_vdec(RtIpu *u, Reader &r) {
	if (!fb_skip(u, r)) return Unit::Starved;
	const uint32_t tbl = (u->opt >> 26) & 3;
	// DATA: (code length << 16) | value; a negative value fills all 32 bits. Macroblock types of I
	// and P pictures carry no length; B types and D pictures do. A code that is not in the table
	// sets ECD and consumes nothing (D pictures: one bit).
	uint32_t len = 0;
	int32_t value = 0;
	bool ok = true, with_len = true;
	unsigned consume = 0;
	if (!r.need(16)) return Unit::Starved;
	switch (tbl) {
	case 0: {
		const Entry &e = t_mba().at(r.peek(t_mba().bits));
		// Stuffing exists only in MPEG-1 streams.
		ok = e.len != 0 && (e.a != rt::ipu::vlc::kMbaStuffing || ctrl_field(u, 23, 1));
		value = e.a == rt::ipu::vlc::kMbaEscape ? 0x23 : e.a == rt::ipu::vlc::kMbaStuffing ? 0x22 : e.a;
		len = consume = e.len;
		break;
	}
	case 1: {
		const uint32_t pct = ctrl_field(u, 24, 7);
		if (pct == 4) {
			ok = r.peek(1) == 1;
			value = 1;
			len = 1;
			consume = 1;
			break;
		}
		const Entry *e = nullptr;
		if (pct <= 1) e = &t_mbi().at(r.peek(6));
		else if (pct == 2) e = &t_mbp().at(r.peek(6));
		else if (pct == 3) e = &t_mbb().at(r.peek(6));
		if (!e || !e->len) {
			ok = false;
			break;
		}
		value = e->a;
		len = consume = e->len;
		with_len = pct == 3;
		if (pct == 3 || (pct == 2 && (e->a & rt::ipu::vlc::kForward))) value |= 0x80;  // frame motion
		break;
	}
	case 2: {
		const Entry &e = t_motion().at(r.peek(t_motion().bits));
		if (!e.len) {  // no code: read as a 10-bit code of magnitude 1 and its sign
			len = 10;
			value = r.peek(11) & 1 ? -1 : 1;
			consume = 11;
			break;
		}
		len = e.len;
		value = e.a;
		consume = e.len;
		if (e.a) {
			if ((r.peek(e.len + 1u) & 1) != 0) value = -value;
			++consume;
		}
		break;
	}
	default: {
		const Entry &e = t_dmv().at(r.peek(2));
		value = e.a;
		len = consume = e.len;
		break;
	}
	}
	if (!ok) {
		r.skip(consume == 1 && tbl == 1 ? 1 : 0);
		if (!r.need(32)) return Unit::Starved;
		u->data = 0;
		u->ctrl |= RT_IPU_CTRL_ECD;
		return Unit::Done;
	}
	r.skip(consume);
	if (!r.need(32)) return Unit::Starved;  // ends only with 32 bits behind the code (black box)
	u->data = ((with_len ? len : 0) << 16) | uint32_t(value);
	return Unit::Done;
}

Unit unit_fdec(RtIpu *u, Reader &r) {
	if (!fb_skip(u, r)) return Unit::Starved;
	if (!r.need(32)) return Unit::Starved;
	u->data = r.peek(32);
	return Unit::Done;
}

Unit unit_setiq(RtIpu *u, Reader &r) {
	if (!fb_skip(u, r)) return Unit::Starved;
	uint8_t m[64];
	r.bytes(m, 64);
	if (r.starved) return Unit::Starved;
	uint8_t *dst = ((u->opt >> 27) & 1) ? u->niq : u->iq;
	std::memcpy(dst, m, 64);  // in transmission (scan) order: weight i goes with scan position i
	return Unit::Done;
}

Unit unit_setvq(RtIpu *u, Reader &r) {
	if (!fb_skip(u, r)) return Unit::Starved;
	uint8_t m[32];
	r.bytes(m, 32);
	if (r.starved) return Unit::Starved;
	for (int i = 0; i < 16; ++i) u->clut[i] = static_cast<uint16_t>(m[2 * i] | (m[2 * i + 1] << 8));
	return Unit::Done;
}

void commit(RtIpu *u, const Reader &r) {
	uint64_t pos = r.pos;
	while (pos >= 128 && !u->in.empty()) {
		u->in.pop_front();
		pos -= 128;
	}
	u->bp = uint32_t(std::min<uint64_t>(pos, 127));
}

void latch_top(RtIpu *u) {
	Reader r(*u);
	u->top = r.peek(32);  // missing bits read as zero
	u->top_busy = false;
}

void finish(RtIpu *u) {
	u->busy = false;
	latch_top(u);
	u->limit = RT_IPU_IN_DEPTH;
	irq(u);
}

// Runs units until the command ends, input runs out or output waits to be drained.
void run(RtIpu *u) {
	bool produced = false;
	while (u->busy) {
		if (!u->out.empty()) break;
		Reader r(*u);
		std::vector<uint8_t> pending;
		const uint32_t ctrl_before = u->ctrl, qsc_before = u->qsc, mbs_before = u->mbs_left;
		const int32_t dc_before[3] = {u->dc[0], u->dc[1], u->dc[2]};
		const bool first_mb_before = u->first_mb, mba_before = u->mba_done;
		const uint64_t mbs = u->stats.macroblocks, ni = u->stats.non_intra;
		int32_t dc_save[3];
		Unit res = Unit::Done;
		switch (u->code) {
		case RT_IPU_IDEC: res = unit_idec(u, r, pending); break;
		case RT_IPU_BDEC: res = unit_bdec(u, r, pending, dc_save); break;
		case RT_IPU_VDEC: res = unit_vdec(u, r); break;
		case RT_IPU_FDEC: res = unit_fdec(u, r); break;
		case RT_IPU_SETIQ: res = unit_setiq(u, r); break;
		case RT_IPU_SETVQ: res = unit_setvq(u, r); break;
		case RT_IPU_CSC: res = unit_csc(u, r, pending); break;
		case RT_IPU_PACK: res = unit_pack(u, r, pending); break;
		default: break;
		}
		if (res == Unit::Starved || r.starved) {
			// Undo the unit and wait for input; a full buffer grows for this unit (README).
			u->ctrl = ctrl_before;
			u->qsc = qsc_before;
			u->mbs_left = mbs_before;
			std::memcpy(u->dc, dc_before, sizeof dc_before);
			u->first_mb = first_mb_before;
			u->mba_done = mba_before;
			u->stats.macroblocks = mbs;
			u->stats.non_intra = ni;
			++u->stats.starved;
			if (u->in.size() >= u->limit) {
				u->limit = uint32_t(u->in.size()) + 8;
				++u->stats.grown;
			}
			break;
		}
		commit(u, r);
		u->first_unit = false;
		u->limit = RT_IPU_IN_DEPTH;
		for (size_t i = 0; i < pending.size(); i += 16) {
			Qw q{};
			std::memcpy(q.b, pending.data() + i, std::min<size_t>(16, pending.size() - i));
			u->out.push_back(q);
			hash_out(u, q);
			produced = true;
		}
		if (res == Unit::Done) {
			finish(u);
		} else {
			u->top = 0;  // a command between units shows an empty TOP (black box)
			u->top_busy = true;
		}
	}
	if (u->busy) u->top_busy = true;
	if (produced && u->in_dma && u->hooks.output_ready) u->hooks.output_ready(u->hooks.user);
}

void start(RtIpu *u, uint32_t v) {
	++u->stats.commands;
	u->code = v >> 28;
	u->opt = v & 0x0FFFFFFFu;
	u->data_is_result = u->code == RT_IPU_VDEC || u->code == RT_IPU_FDEC;
	u->first_unit = true;
	u->first_mb = true;
	u->mba_done = false;
	u->ctrl &= ~(RT_IPU_CTRL_ECD | RT_IPU_CTRL_SCD);
	switch (u->code) {
	case RT_IPU_BCLR:
		u->in.clear();
		u->bp = v & 0x7F;
		u->busy = false;
		irq(u);
		return;
	case RT_IPU_SETTH:
		u->th0 = v & 0x1FF;
		u->th1 = (v >> 16) & 0x1FF;
		u->busy = false;
		irq(u);
		return;
	case RT_IPU_CSC:
	case RT_IPU_PACK:
		u->mbs_left = v & 0x7FF;
		break;
	default:
		break;
	}
	if (u->code > RT_IPU_SETTH) {
		u->busy = false;
		irq(u);
		return;
	}
	u->busy = true;
	run(u);
}

uint32_t read_ctrl(const RtIpu *u) {
	const uint32_t n = uint32_t(u->in.size());
	const uint32_t fp = std::min<uint32_t>(n, 2);
	const uint32_t ifc = std::min<uint32_t>(n - fp, 15);
	const uint32_t ofc = std::min<uint32_t>(uint32_t(u->out.size()), 15);
	return (u->ctrl & ~0x80000FFFu & ~RT_IPU_CTRL_RST) | ifc | (ofc << 4) | (u->ctrl & (0x3Fu << 8)) |
	       (u->busy ? RT_IPU_CTRL_BUSY : 0);
}

uint32_t read_bp(const RtIpu *u) {
	const uint32_t n = uint32_t(u->in.size());
	const uint32_t fp = std::min<uint32_t>(n, 2);
	const uint32_t ifc = std::min<uint32_t>(n - fp, 15);
	return (u->bp & 0x7F) | (ifc << 8) | (fp << 16);
}

uint32_t take(RtIpu *u, const uint8_t *data, uint32_t qwc) {
	uint32_t taken = 0;
	while (taken < qwc) {
		bool moved = false;
		while (taken < qwc && u->in.size() < u->limit) {
			Qw q;
			std::memcpy(q.b, data + 16 * size_t(taken), 16);
			u->in.push_back(q);
			++taken;
			moved = true;
		}
		const size_t before = u->in.size();
		const uint32_t lim = u->limit;
		run(u);
		if (!moved && u->in.size() == before && u->limit == lim) break;
		if (u->in.size() >= u->limit && u->in.size() == before && u->limit == lim) break;
	}
	return taken;
}

uint32_t give(RtIpu *u, uint8_t *dst, uint32_t qwc) {
	uint32_t n = 0;
	while (n < qwc) {
		if (u->out.empty()) {
			run(u);
			if (u->out.empty()) break;
		}
		std::memcpy(dst + 16 * size_t(n), u->out.front().b, 16);
		u->out.pop_front();
		++n;
	}
	if (u->out.empty()) run(u);
	return n;
}

uint32_t dma_accept(void *user, int ch, const uint8_t *data, uint32_t qwc, uint32_t flags) {
	(void)ch;
	(void)flags;
	auto *u = static_cast<RtIpu *>(user);
	u->in_dma = true;
	const uint32_t n = take(u, data, qwc);
	u->in_dma = false;
	return n;
}

uint32_t dma_produce(void *user, int ch, uint8_t *out, uint32_t qwc) {
	(void)ch;
	auto *u = static_cast<RtIpu *>(user);
	u->in_dma = true;
	const uint32_t n = give(u, out, qwc);
	u->in_dma = false;
	return n;
}

uint64_t mmio_read(void *user, uint32_t paddr, uint32_t size) {
	auto *u = static_cast<RtIpu *>(user);
	if (paddr >= RT_IPU_OUT_FIFO) return 0;  // the FIFO windows are 128-bit only
	const uint64_t v = rt_ipu_read64(u, paddr & ~7u);
	return size >= 8 ? v : (v >> (8 * (paddr & 7))) & ((uint64_t(1) << (8 * size)) - 1);
}

void mmio_write(void *user, uint32_t paddr, uint32_t size, uint64_t value) {
	auto *u = static_cast<RtIpu *>(user);
	if (paddr >= RT_IPU_OUT_FIFO) return;
	if (size >= 8) rt_ipu_write64(u, paddr, value);
	else rt_ipu_write32(u, paddr & ~3u, static_cast<uint32_t>(value));
}

void mmio_read128(void *user, uint32_t paddr, uint64_t out[2]) {
	auto *u = static_cast<RtIpu *>(user);
	out[0] = out[1] = 0;
	if (paddr == RT_IPU_OUT_FIFO) {
		uint8_t q[16];
		if (rt_ipu_fifo_pop(u, q)) std::memcpy(out, q, 16);
		return;
	}
	if (paddr < RT_IPU_OUT_FIFO) out[0] = rt_ipu_read64(u, paddr);
}

void mmio_write128(void *user, uint32_t paddr, const uint64_t value[2]) {
	auto *u = static_cast<RtIpu *>(user);
	if (paddr == RT_IPU_IN_FIFO) {
		uint8_t q[16];
		std::memcpy(q, value, 16);
		rt_ipu_fifo_push(u, q);
		return;
	}
	if (paddr < RT_IPU_OUT_FIFO) rt_ipu_write64(u, paddr, value[0]);
}

} // namespace

// ---- C API ---------------------------------------------------------------------------------------

extern "C" {

RtIpu *rt_ipu_create(void) { return new RtIpu(); }
void rt_ipu_destroy(RtIpu *ipu) { delete ipu; }
RtIpu *rt_ipu_clone(const RtIpu *ipu) { return new RtIpu(*ipu); }
void rt_ipu_assign(RtIpu *to, const RtIpu *from) { *to = *from; }

void rt_ipu_reset(RtIpu *ipu) {
	const RtIpuHooks h = ipu->hooks;
	*ipu = RtIpu();
	ipu->hooks = h;
}

void rt_ipu_set_hooks(RtIpu *ipu, const RtIpuHooks *hooks) { ipu->hooks = hooks ? *hooks : RtIpuHooks{}; }

uint32_t rt_ipu_read32(RtIpu *ipu, uint32_t paddr) { return static_cast<uint32_t>(rt_ipu_read64(ipu, paddr)); }

uint64_t rt_ipu_read64(RtIpu *ipu, uint32_t paddr) {
	switch (paddr & 0xF0) {
	case 0x00: {
		// BUSY here means DATA is not valid yet: only VDEC and FDEC produce DATA.
		if (!ipu->data_is_result) {
			Reader r(*ipu);
			if (r.avail() >= 32) ipu->data = r.peek(32);
		}
		return ipu->data | (uint64_t(ipu->busy && ipu->data_is_result) << 63);
	}
	case 0x10: return read_ctrl(ipu);
	case 0x20: return read_bp(ipu);
	case 0x30: return ipu->top | (uint64_t(ipu->top_busy) << 63);
	default: return 0;
	}
}

void rt_ipu_write32(RtIpu *ipu, uint32_t paddr, uint32_t value) {
	switch (paddr & 0xF0) {
	case 0x00: start(ipu, value); break;
	case 0x10:
		if (value & RT_IPU_CTRL_RST) {
			const RtIpuHooks h = ipu->hooks;
			const RtIpuStats st = ipu->stats;
			const uint32_t keep = 0;
			uint8_t iq[64], niq[64];
			std::memcpy(iq, ipu->iq, 64);
			std::memcpy(niq, ipu->niq, 64);
			*ipu = RtIpu();
			ipu->hooks = h;
			ipu->stats = st;
			ipu->ctrl = keep;
			std::memcpy(ipu->iq, iq, 64);
			std::memcpy(ipu->niq, niq, 64);
			irq(ipu);
			break;
		}
		ipu->ctrl = (ipu->ctrl & ~0x47f30000u) | (value & 0x07f30000u);
		if (((ipu->ctrl >> 16) & 3) == 3) ipu->ctrl = (ipu->ctrl & ~(3u << 16)) | (1u << 16);
		break;
	default: break;
	}
}

void rt_ipu_write64(RtIpu *ipu, uint32_t paddr, uint64_t value) { rt_ipu_write32(ipu, paddr, static_cast<uint32_t>(value)); }

int rt_ipu_fifo_push(RtIpu *ipu, const uint8_t qw[16]) { return take(ipu, qw, 1) == 1; }

int rt_ipu_fifo_pop(RtIpu *ipu, uint8_t qw[16]) { return give(ipu, qw, 1) == 1; }

void rt_ipu_dmac_devices(RtIpu *ipu, RtDmacDevice *to_ipu, RtDmacDevice *from_ipu) {
	if (to_ipu) *to_ipu = RtDmacDevice{&dma_accept, nullptr, ipu};
	if (from_ipu) *from_ipu = RtDmacDevice{nullptr, &dma_produce, ipu};
}

int rt_ipu_attach(RtIpu *ipu, RtMem *mem, RtDmac *dmac) {
	static const RtMmioOps ops = {&mmio_read, &mmio_write, &mmio_read128, &mmio_write128};
	if (rt_mem_map_io(mem, RT_IPU_CMD, 0x1000, &ops, ipu) != 0) return -1;
	if (rt_mem_map_io(mem, RT_IPU_OUT_FIFO, 0x20, &ops, ipu) != 0) return -1;
	if (dmac) {
		RtDmacDevice to{}, from{};
		rt_ipu_dmac_devices(ipu, &to, &from);
		rt_dmac_set_device(dmac, RT_DMAC_TO_IPU, &to);
		rt_dmac_set_device(dmac, RT_DMAC_FROM_IPU, &from);
	}
	return 0;
}

void rt_ipu_stats(const RtIpu *ipu, RtIpuStats *out) { *out = ipu->stats; }

} // extern "C"

void rt_ipu_snap(RtIpu *u, rt::snap::Archive &a) {
	a.tag("IPU3");
	rt::snap::io(a, u->ctrl);
	rt::snap::io(a, u->data);
	rt::snap::io(a, u->code);
	rt::snap::io(a, u->opt);
	rt::snap::io(a, u->busy);
	rt::snap::io(a, u->data_is_result);
	rt::snap::io(a, u->top);
	rt::snap::io(a, u->top_busy);
	size_t n = a.count(u->in.size(), 4096);
	if (a.reading()) u->in.resize(n);
	for (Qw &q : u->in) a.raw(q.b, 16);
	rt::snap::io(a, u->bp);
	rt::snap::io(a, u->limit);
	n = a.count(u->out.size(), 4096);
	if (a.reading()) u->out.resize(n);
	for (Qw &q : u->out) a.raw(q.b, 16);
	a.raw(u->iq, 64);
	a.raw(u->niq, 64);
	a.raw(u->clut, sizeof u->clut);
	rt::snap::io(a, u->th0);
	rt::snap::io(a, u->th1);
	a.raw(u->dc, sizeof u->dc);
	rt::snap::io(a, u->qsc);
	rt::snap::io(a, u->mbs_left);
	rt::snap::io(a, u->first_unit);
	rt::snap::io(a, u->first_mb);
	rt::snap::io(a, u->stats);
}
