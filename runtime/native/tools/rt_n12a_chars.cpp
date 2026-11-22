// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt-n12a-chars CAPTURE OUT [--scale N]: TTT's two fighters drawn natively from one captured
// VBLANK (rt-boot --gs soft --n12a-capture CAPTURE@V), compared with the emulation path
// (an offline check of the native character path).
//
//   1. native skinning: the models and bones read from ee_begin.bin, the record chains walked
//      and every vertex skinned by rt_native's skinning programs; the pass constants
//      (VU0 data 0x000-0x0bf, 0xfc0-0xfff, VF8-VF11) from the capture's first VU0 call of each
//      pass (calls.bin, data.bin);
//   2. vertex check: the native GS writes against the emulation's (gs.bin), vertex by vertex;
//   3. pictures, characters only, on cleared frame and Z buffers: the emulation's writes and the
//      native writes through rt_gs SoftGs (the reference rasteriser), the native writes through
//      rt_native_metal (Apple); and full-frame replays (stage + native characters) through SoftGs;
//   4. per-pixel comparisons (masks, diff images, numbers) into OUT.
//
// Prints numbers only; every file it writes is game-derived (keep OUT in the work folder).
#include <algorithm>
#include <chrono>
#include <clocale>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <tuple>
#include <string>
#include <vector>

#include "rt_gif/gif.h"
#include "rt_gs/gs.h"
#include "rt_native/chars.h"
#if RT_NATIVE_METAL
#include "rt_native/chars_metal.h"
#endif

namespace {

using namespace rt::native;

bool read_file(const std::string& path, std::vector<uint8_t>* out) {
	std::FILE* f = std::fopen(path.c_str(), "rb");
	if (!f) return false;
	std::fseek(f, 0, SEEK_END);
	const long n = std::ftell(f);
	std::fseek(f, 0, SEEK_SET);
	out->resize(size_t(std::max(n, 0L)));
	const bool ok = n >= 0 && std::fread(out->data(), 1, out->size(), f) == out->size();
	std::fclose(f);
	return ok;
}

// ---- PNG (stored deflate) --------------------------------------------------------------
uint32_t crc32(const uint8_t* p, size_t n) {
	uint32_t c = 0xffffffffu;
	for (size_t i = 0; i < n; ++i) {
		c ^= p[i];
		for (int k = 0; k < 8; ++k) c = (c >> 1) ^ (0xedb88320u & (0u - (c & 1u)));
	}
	return ~c;
}
void be32(std::vector<uint8_t>& o, uint32_t v) {
	for (int i = 3; i >= 0; --i) o.push_back(uint8_t(v >> (8 * i)));
}
void chunk(std::vector<uint8_t>& o, const char* type, const std::vector<uint8_t>& data) {
	be32(o, uint32_t(data.size()));
	std::vector<uint8_t> t(type, type + 4);
	t.insert(t.end(), data.begin(), data.end());
	o.insert(o.end(), t.begin(), t.end());
	be32(o, crc32(t.data(), t.size()));
}
bool write_png(const std::string& path, const std::vector<uint32_t>& rgba, uint32_t w, uint32_t h) {
	std::vector<uint8_t> raw;
	raw.reserve(size_t(h) * (w * 3 + 1));
	for (uint32_t y = 0; y < h; ++y) {
		raw.push_back(0);
		for (uint32_t x = 0; x < w; ++x) {
			const uint32_t p = rgba[size_t(y) * w + x];
			raw.push_back(uint8_t(p));
			raw.push_back(uint8_t(p >> 8));
			raw.push_back(uint8_t(p >> 16));
		}
	}
	std::vector<uint8_t> z{0x78, 0x01};
	uint32_t a = 1, b = 0;
	for (uint8_t v : raw) {
		a = (a + v) % 65521u;
		b = (b + a) % 65521u;
	}
	for (size_t at = 0;;) {
		const size_t n = std::min<size_t>(65535, raw.size() - at);
		const bool last = at + n >= raw.size();
		z.push_back(last ? 1 : 0);
		z.push_back(uint8_t(n));
		z.push_back(uint8_t(n >> 8));
		z.push_back(uint8_t(~n));
		z.push_back(uint8_t(~n >> 8));
		z.insert(z.end(), raw.begin() + long(at), raw.begin() + long(at + n));
		at += n;
		if (last) break;
	}
	be32(z, (b << 16) | a);
	std::vector<uint8_t> o{0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a};
	std::vector<uint8_t> ihdr;
	be32(ihdr, w);
	be32(ihdr, h);
	ihdr.insert(ihdr.end(), {8, 2, 0, 0, 0});
	chunk(o, "IHDR", ihdr);
	chunk(o, "IDAT", z);
	chunk(o, "IEND", {});
	std::FILE* f = std::fopen(path.c_str(), "wb");
	if (!f) return false;
	const bool ok = std::fwrite(o.data(), 1, o.size(), f) == o.size();
	return std::fclose(f) == 0 && ok;
}

// ---- the capture ------------------------------------------------------------------------
struct Rec {  // n12a_capture.h GsLogRec
	uint8_t kind, reg, path, flags;
	uint32_t n;
	uint64_t value;
	size_t data = 0;  // kImage: offset of the qwords in the file
};
enum : uint8_t { kWrite = 0, kImage = 1, kPacketEnd = 2, kPriv = 3, kState = 4 };

constexpr size_t kVu0Regs = 656, kVu0Hdr = 48, kVu0Rec = kVu0Hdr + 2 * kVu0Regs;

struct Capture {
	std::vector<uint8_t> ee, gs, calls, data, vram_begin, vram_end, micro;
	std::vector<Rec> recs;
	bool load(const std::string& dir, std::string* err) {
		struct F {
			const char* name;
			std::vector<uint8_t>* v;
		} files[] = {{"ee_begin.bin", &ee}, {"gs.bin", &gs}, {"calls.bin", &calls}, {"data.bin", &data},
		             {"vram_begin.bin", &vram_begin}, {"vram_end.bin", &vram_end}, {"micro.bin", &micro}};
		for (const F& f : files)
			if (!read_file(dir + "/" + f.name, f.v)) {
				*err = std::string("cannot read ") + f.name;
				return false;
			}
		if (vram_begin.size() != rt::gs::SoftGs::kVramBytes || vram_end.size() != rt::gs::SoftGs::kVramBytes) {
			*err = "vram images are not 4 MiB (capture with --gs soft)";
			return false;
		}
		for (size_t i = 0; i + 16 <= gs.size();) {
			Rec r;
			std::memcpy(&r, gs.data() + i, 16);
			i += 16;
			if (r.kind == kImage) {
				r.data = i;
				i += 16 * size_t(r.n);
			}
			recs.push_back(r);
		}
		return true;
	}
	size_t ncalls() const { return calls.size() / kVu0Rec; }
	const uint8_t* call(size_t i) const { return calls.data() + i * kVu0Rec; }
	uint32_t call_data_id(size_t i) const {
		uint32_t v;
		std::memcpy(&v, call(i) + 12, 4);
		return v;
	}
	const uint8_t* data_image(uint32_t id) const { return data.data() + size_t(id) * 4096; }
	const uint8_t* regs_before(size_t i) const { return call(i) + kVu0Hdr; }
};

bool is_kick(uint8_t reg) { return reg == 0x04 || reg == 0x05 || reg == 0x0c || reg == 0x0d; }
bool is_char_reg(uint8_t reg) {
	return reg == 0x43 || reg == 0x09 || reg == 0x07 || reg == 0x00 || reg == 0x02 || reg == 0x01 || reg == 0x04 ||
	       reg == 0x0c;
}

// The passes of render_player_pass in the capture: a new pass where the VU0 constants (data
// 0x000-0x0bf, 0xfc0-0xfff) or VF8-VF11 change from one call to the next.
struct PassConst {
	size_t call = 0;
	Vu0Mem mem;
	SkinRegs regs;
};
std::vector<PassConst> find_passes(const Capture& c) {
	std::vector<PassConst> out;
	std::vector<uint8_t> prev;
	for (size_t i = 0; i < c.ncalls(); ++i) {
		const uint8_t* d = c.data_image(c.call_data_id(i));
		const uint8_t* r = c.regs_before(i);
		std::vector<uint8_t> key(d, d + 0xc0);
		key.insert(key.end(), d + 0xfc0, d + 0x1000);
		key.insert(key.end(), r + 16 * 8, r + 16 * 12);
		if (key == prev) continue;
		prev = key;
		PassConst p;
		p.call = i;
		std::memcpy(p.mem.w, d, 4096);
		std::memcpy(p.regs.vf8, r + 16 * 8, 16);
		std::memcpy(p.regs.vf9, r + 16 * 9, 16);
		std::memcpy(p.regs.vf10, r + 16 * 10, 16);
		std::memcpy(p.regs.vf11, r + 16 * 11, 16);
		// VU0's micro image of the capture (the first; the overlay does not change within a pass).
		p.regs.spec_is_diffuse = c.micro.size() >= 4096 && spec_is_diffuse_overlay(c.micro.data());
		std::memcpy(&p.regs.clip, r + 528 + 4 * 18, 4);
		p.regs.clip &= 0x3ffffu;
		out.push_back(p);
	}
	return out;
}

// ---- SoftGs replays ---------------------------------------------------------------------
struct Image {
	std::vector<uint32_t> rgba;
	uint32_t w = 0, h = 0;
};

// Textures decoded for the draw list's states at the moment each state is first drawn: TTT uploads
// each fighter's texture page and CLUTs to the same GS addresses before its pass, so local memory
// at the end of the VBLANK holds only the last pass's textures.
struct TexCache {
	std::map<std::tuple<uint64_t, uint64_t, uint64_t>, DecodedTexture> cache;  // TEX0 key, TEXA, uploads << 32 | CLUT loads
	std::vector<const DecodedTexture*> by_state;
	double ms = 0;
};
// The GS CLUT buffer (512 16-bit halves as SoftGs keeps it): loaded at a TEX0/TEX2 write that
// rt_gif flagged kClutLoad, by the GS's CLD rule; a draw with CLD 0 uses whatever is in it.
struct ClutBuffer {
	uint16_t h[512] = {};
	uint32_t gen = 0;
	void load(const rt::gs::SoftGs& gs, uint64_t t0, uint64_t texclut);
};
DecodedTexture decode_texture(const rt::gs::SoftGs& gs, uint64_t tex0, uint64_t texa, const ClutBuffer& cb);

struct Replay {
	TexCache* tex = nullptr;
	const Capture* cap = nullptr;
	const std::vector<int32_t>* subst = nullptr;  // per record: index into `native`, or -1
	const std::vector<GsW>* native = nullptr;
	bool chars_only = false;
	const std::vector<bool>* is_char_kick = nullptr;  // emulation: the records that are character kicks
};

// Replays the capture into a fresh SoftGs (local memory and registers as at the VBLANK's start),
// optionally with the character writes replaced by native ones and every other kick dropped.
// Returns the frame (FRAME_2) and the DrawCollector of context 2 over the same stream.
void replay(const Replay& rp, rt::gs::SoftGs& gs, DrawCollector& dc) {
	const Capture& c = *rp.cap;
	uint32_t uploads = 0;  // IMAGE records so far (the texture generation)
	ClutBuffer clut;
	uint64_t cur_prim = 0;
	const bool skip_abe = std::getenv("RT_N12A_SKIP_ABE") != nullptr;
	uint64_t tex0[2] = {0, 0}, texclut = 0;
	gs.load_vram(c.vram_begin.data());
	uint64_t frame2 = 0, zbuf2 = 0, scissor2 = 0;
	for (const Rec& r : c.recs) {
		if (r.kind == kState) {
			if (r.reg == 0x4d) frame2 = r.value;
			if (r.reg == 0x4f) zbuf2 = r.value;
			if (r.reg == 0x41) scissor2 = r.value;
			dc.write(GsW{r.reg, r.value});
			if (is_kick(r.reg) || r.reg == 0x53) continue;  // no vertex, no transfer start
			gs.gs_write(rt::gif::GsWrite{r.reg, r.value, rt::gif::Path::P3, 0});
		} else if (r.kind == kPriv) {
			gs.gs_priv_write(r.n, r.value);
		}
	}
	if (rp.chars_only) {  // cleared frame and Z buffer under the characters
		const uint32_t fbp = uint32_t(frame2 & 0x1ffu) * 32u, fbw = uint32_t((frame2 >> 16) & 0x3fu);
		const uint32_t fpsm = uint32_t((frame2 >> 24) & 0x3fu);
		const uint32_t zbp = uint32_t(zbuf2 & 0x1ffu) * 32u, zpsm = 0x30u | uint32_t((zbuf2 >> 24) & 0xfu);
		const int w = int((scissor2 >> 16) & 0x7ffu) + 1, h = int((scissor2 >> 48) & 0x7ffu) + 1;
		for (int y = 0; y < h; ++y)
			for (int x = 0; x < w; ++x) {
				gs.write_pixel(fpsm, fbp, fbw, x, y, 0);
				gs.write_pixel(zpsm, zbp, fbw, x, y, 0);
			}
	}
	for (size_t i = 0; i < c.recs.size(); ++i) {
		const Rec& r = c.recs[i];
		switch (r.kind) {
		case kWrite: {
			GsW w{r.reg, r.value};
			const int32_t s = rp.subst ? (*rp.subst)[i] : -1;
			if (s >= 0) w = (*rp.native)[size_t(s)];
			else if (rp.chars_only && is_kick(r.reg) && !(rp.is_char_kick && (*rp.is_char_kick)[i]) ) break;
			else if (rp.chars_only && rp.subst && is_kick(r.reg)) break;
			if (w.reg == 0x00) cur_prim = w.value;
			if (skip_abe && is_kick(w.reg) && (cur_prim & 0x40u)) break;  // debugging: RT_N12A_SKIP_ABE
			dc.write(w);
			gs.gs_write(rt::gif::GsWrite{w.reg, w.value, rt::gif::Path(r.path), r.flags});
			if (w.reg == 0x1c) texclut = w.value;
			if (w.reg == 0x06 || w.reg == 0x07) tex0[w.reg & 1u] = w.value;
			if (w.reg == 0x16 || w.reg == 0x17) {  // TEX2: PSM and CBP..CLD of TEX0
				const uint64_t m = (uint64_t(0x3f) << 20) | (~uint64_t(0) << 37);
				tex0[w.reg & 1u] = (tex0[w.reg & 1u] & ~m) | (w.value & m);
			}
			if (rp.tex && (r.flags & rt::gif::kClutLoad) && (w.reg == 0x06 || w.reg == 0x07 || w.reg == 0x16 || w.reg == 0x17))
				clut.load(gs, tex0[w.reg & 1u], texclut);
			while (rp.tex && rp.tex->by_state.size() < dc.list().states.size()) {
				const DrawState& ds = dc.list().states[rp.tex->by_state.size()];
				const DecodedTexture* t = nullptr;
				if ((ds.prim >> 4) & 1u) {
					const auto t0 = std::chrono::steady_clock::now();
					const auto key = std::make_tuple(ds.tex0 & ~((uint64_t(7) << 61) | (uint64_t(7) << 34)), ds.texa,
					                                 uint64_t(uploads) << 32 | clut.gen);
					auto it = rp.tex->cache.find(key);
					if (it == rp.tex->cache.end()) it = rp.tex->cache.emplace(key, decode_texture(gs, ds.tex0, ds.texa, clut)).first;
					t = &it->second;
					rp.tex->ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
				}
				rp.tex->by_state.push_back(t);
			}
			break;
		}
		case kImage: {
			++uploads;
			std::vector<rt::gif::Qword> q(r.n);
			std::memcpy(q.data(), c.gs.data() + r.data, 16 * size_t(r.n));
			gs.gs_image(rt::gif::Path(r.path), q.data(), q.size());
			break;
		}
		case kPacketEnd: gs.gs_packet_end(rt::gif::Path(r.path)); break;
		case kPriv: gs.gs_priv_write(r.n, r.value); break;
		default: break;
		}
	}
}

Image read_frame2(const rt::gs::SoftGs& gs, const uint64_t* regs) {
	const uint64_t frame2 = regs[0x4d], scissor2 = regs[0x41];
	Image im;
	im.w = uint32_t((scissor2 >> 16) & 0x7ffu) + 1;
	im.h = uint32_t((scissor2 >> 48) & 0x7ffu) + 1;
	const uint32_t fbp = uint32_t(frame2 & 0x1ffu) * 32u, fbw = uint32_t((frame2 >> 16) & 0x3fu);
	const uint32_t fpsm = uint32_t((frame2 >> 24) & 0x3fu);
	im.rgba.resize(size_t(im.w) * im.h);
	for (uint32_t y = 0; y < im.h; ++y)
		for (uint32_t x = 0; x < im.w; ++x)
			im.rgba[size_t(y) * im.w + x] = gs.read_pixel(fpsm, fbp, fbw, int(x), int(y)) & 0xffffffu;
	return im;
}

Image frame_from_vram(const std::vector<uint8_t>& vram, const uint64_t* regs) {
	rt::gs::SoftGs gs;
	gs.load_vram(vram.data());
	return read_frame2(gs, regs);
}

// ---- texture decode (for the Metal renderer) --------------------------------------------
void ClutBuffer::load(const rt::gs::SoftGs& gs, uint64_t t0, uint64_t texclut) {
	const uint32_t p = uint32_t((t0 >> 20) & 0x3fu), cbp = uint32_t((t0 >> 37) & 0x3fffu);
	const uint32_t cpsm = uint32_t((t0 >> 51) & 15u), csm = uint32_t((t0 >> 55) & 1u), csa = uint32_t((t0 >> 56) & 31u);
	const bool t8 = p == 0x13 || p == 0x1b, t4 = p == 0x14 || p == 0x24 || p == 0x2c;
	if (!t8 && !t4) return;
	const uint32_t n = t8 ? 256 : 16;
	const bool c32 = cpsm == 0 || cpsm == 1;
	const uint32_t cp = c32 ? 0x00u : (cpsm == 0x0a ? 0x0au : 0x02u);
	for (uint32_t i = 0; i < n; ++i) {
		int x, y;
		uint32_t bw = 1;
		if (csm == 0) {  // CSM1 (SoftGs csm1_pos)
			if (n == 16) {
				x = int(i & 7u);
				y = int(i >> 3);
			} else {
				x = int((i & 7u) | ((i & 0x10u) ? 8u : 0u));
				y = int(((i >> 5) << 1) | ((i >> 3) & 1u));
			}
		} else {  // CSM2: one row at (COU * 16, COV) of a CBW-wide buffer
			x = int(((texclut >> 6) & 0x3fu) * 16u + i);
			y = int((texclut >> 12) & 0x3ffu);
			bw = uint32_t(texclut & 0x3fu);
		}
		const uint32_t c = gs.read_pixel(cp, cbp, bw, x, y);
		if (c32) {
			const uint32_t o = n == 256 ? i : ((csa & 15u) * 16u + i);
			h[o] = uint16_t(c);
			h[o + 256] = uint16_t(c >> 16);
		} else {
			h[(n == 256 ? i : (csa * 16u + i)) & 511u] = uint16_t(c);
		}
	}
	++gen;
}

DecodedTexture decode_texture(const rt::gs::SoftGs& gs, uint64_t tex0, uint64_t texa, const ClutBuffer& cb) {
	DecodedTexture t;
	const uint32_t tbp = uint32_t(tex0 & 0x3fffu), tbw = uint32_t((tex0 >> 14) & 0x3fu);
	const uint32_t psm = uint32_t((tex0 >> 20) & 0x3fu);
	t.width = 1u << std::min(uint32_t((tex0 >> 26) & 15u), 10u);
	t.height = 1u << std::min(uint32_t((tex0 >> 30) & 15u), 10u);
	const uint32_t cbp = uint32_t((tex0 >> 37) & 0x3fffu), cpsm = uint32_t((tex0 >> 51) & 15u);
	const uint32_t csa = uint32_t((tex0 >> 56) & 31u);
	const uint32_t ta0 = uint32_t(texa & 0xffu), ta1 = uint32_t((texa >> 32) & 0xffu);
	const bool aem = (texa >> 15) & 1u;
	auto c16 = [&](uint32_t v) {
		const uint32_t r = (v & 31u) << 3, g = ((v >> 5) & 31u) << 3, b = ((v >> 10) & 31u) << 3;
		const uint32_t a = (v & 0x8000u) ? ta1 : (aem && (v & 0x7fffu) == 0) ? 0u : ta0;
		return r | g << 8 | b << 16 | a << 24;
	};
	// Indexed texels look up the CLUT buffer as loaded (not local memory at CBP: the strips
	// draw with CLD 0 and rely on an earlier load).
	(void)cbp;
	auto clut = [&](uint32_t i) {
		const bool c32 = cpsm == 0 || cpsm == 1;
		const bool t8 = psm == 0x13 || psm == 0x1b;
		if (c32) {
			const uint32_t o = t8 ? i : ((csa & 15u) * 16u + i);
			return uint32_t(cb.h[o & 255u]) | uint32_t(cb.h[(o & 255u) + 256u]) << 16;
		}
		return c16(cb.h[(t8 ? i : csa * 16u + i) & 511u]);
	};
	t.rgba.resize(size_t(t.width) * t.height);
	for (uint32_t y = 0; y < t.height; ++y)
		for (uint32_t x = 0; x < t.width; ++x) {
			uint32_t v;
			switch (psm) {
			case 0x13: case 0x14: case 0x1b: case 0x24: case 0x2c:
				v = clut(gs.read_pixel(psm, tbp, tbw, int(x), int(y)));
				break;
			case 0x00: v = gs.read_pixel(psm, tbp, tbw, int(x), int(y)); break;
			case 0x01: {
				const uint32_t p = gs.read_pixel(psm, tbp, tbw, int(x), int(y)) & 0xffffffu;
				v = p | ((aem && p == 0) ? 0u : ta0) << 24;
				break;
			}
			default: v = c16(gs.read_pixel(psm, tbp, tbw, int(x), int(y))); break;
			}
			t.rgba[size_t(y) * t.width + x] = v;
		}
	return t;
}

// ---- comparisons ------------------------------------------------------------------------
struct PixelDiff {
	uint64_t a_only = 0, b_only = 0, both = 0, exact = 0, within8 = 0, within24 = 0;
	double mean_abs = 0;
};
PixelDiff compare_images(const Image& a, const Image& b, Image* mask, Image* diff) {
	PixelDiff d;
	const uint32_t w = std::min(a.w, b.w), h = std::min(a.h, b.h);
	mask->w = diff->w = w;
	mask->h = diff->h = h;
	mask->rgba.assign(size_t(w) * h, 0);
	diff->rgba.assign(size_t(w) * h, 0);
	double sum = 0;
	for (uint32_t y = 0; y < h; ++y)
		for (uint32_t x = 0; x < w; ++x) {
			const uint32_t p = a.rgba[size_t(y) * a.w + x] & 0xffffffu, q = b.rgba[size_t(y) * b.w + x] & 0xffffffu;
			const bool ca = p != 0, cb = q != 0;
			uint32_t m = 0;
			if (ca && cb) {
				++d.both;
				int md = 0;
				uint32_t dd = 0;
				for (int k = 0; k < 3; ++k) {
					const int e = std::abs(int((p >> (8 * k)) & 0xffu) - int((q >> (8 * k)) & 0xffu));
					md = std::max(md, e);
					sum += e / 3.0;
					dd |= uint32_t(std::min(255, e * 4)) << (8 * k);
				}
				d.exact += md == 0;
				d.within8 += md <= 8;
				d.within24 += md <= 24;
				m = md <= 8 ? 0xffffffu : md <= 24 ? 0x00ffffu : 0x0000ffu;  // white ok, yellow near, red far
				diff->rgba[size_t(y) * w + x] = dd;
			} else if (ca) {
				++d.a_only;
				m = 0xff0000u;  // blue: only the emulation
			} else if (cb) {
				++d.b_only;
				m = 0x00ff00u;  // green: only native
			}
			mask->rgba[size_t(y) * w + x] = m;
		}
	d.mean_abs = d.both ? sum / double(d.both) : 0;
	return d;
}

void print_pixel_diff(const char* name, const PixelDiff& d) {
	const double n = double(std::max<uint64_t>(d.both, 1));
	std::printf("%s: covered both %llu, only emulation %llu, only native %llu; of both: exact %.1f%%, "
	            "within 8 %.2f%%, within 24 %.2f%%, mean |diff| %.2f\n",
	            name, (unsigned long long)d.both, (unsigned long long)d.a_only, (unsigned long long)d.b_only,
	            100.0 * double(d.exact) / n, 100.0 * double(d.within8) / n, 100.0 * double(d.within24) / n, d.mean_abs);
}

double ms_since(std::chrono::steady_clock::time_point t0) {
	return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

}  // namespace

int main(int argc, char** argv) {
	std::setlocale(LC_ALL, "C");
	if (argc < 3) {
		std::fprintf(stderr, "usage: rt-n12a-chars CAPTURE_DIR OUT_DIR [--scale N]\n");
		return 2;
	}
	const std::string capdir = argv[1], outdir = argv[2];
	uint32_t scale = 1;  // used by the Metal render below
#if !RT_NATIVE_METAL
	(void)scale;
#endif
	for (int i = 3; i + 1 < argc; ++i)
		if (std::strcmp(argv[i], "--scale") == 0) scale = uint32_t(std::max(1, std::atoi(argv[++i])));
	Capture cap;
	std::string err;
	if (!cap.load(capdir, &err)) {
		std::fprintf(stderr, "rt-n12a-chars: %s\n", err.c_str());
		return 1;
	}
	const EeImage ee(cap.ee.data(), cap.ee.size());

	// 1. The emulation's character kicks: context 2 triangle strips on PATH3.
	std::vector<bool> char_kick(cap.recs.size(), false);
	size_t first_kick = SIZE_MAX;
	{
		uint64_t prim = 0;
		for (size_t i = 0; i < cap.recs.size(); ++i) {
			const Rec& r = cap.recs[i];
			if (r.kind != kWrite && r.kind != kState) continue;
			if (r.reg == 0x00) prim = r.value;
			if (r.kind == kWrite && is_kick(r.reg) && r.path == 3 && ((prim >> 9) & 1u) && (prim & 7u) == 4) {
				char_kick[i] = true;
				first_kick = std::min(first_kick, i);
			}
		}
	}
	DrawCollector emu_all(1);
	for (const Rec& r : cap.recs)
		if (r.kind == kState || r.kind == kWrite) emu_all.write(GsW{r.reg, r.value});

	// 2. Native skinning, pass by pass.
	const std::vector<PassConst> passes = find_passes(cap);
	const int32_t nplayers = int32_t(ee.u32(ttt::kPlayerCount));
	std::printf("capture: %zu GS records, %zu VU0 calls, %zu passes in the VU0 constants; players %d\n",
	            cap.recs.size(), cap.ncalls(), passes.size(), nplayers);
	std::vector<Qw> packet;
	WalkStats st;
	size_t pass = 0;
	const auto t_skin = std::chrono::steady_clock::now();
	double skin_ms = 0;
	for (uint32_t lod = 0; lod < 2; ++lod)
		for (int32_t p = 0; p < nplayers && p < 4; ++p) {
			const uint32_t player = ttt::kPlayers + uint32_t(p) * ttt::kPlayerStride;
			if (ee.u8(player + ttt::kOffActive) == 0) continue;
			const std::vector<uint32_t> lists = player_mesh_lists(ee, player, lod);
			if (lists.empty()) continue;
			if (pass >= passes.size()) {
				std::printf("native pass %zu (player %d lod %u) has no captured constants\n", pass, p, lod);
				break;
			}
			PassConst pc = passes[pass];
			const size_t before = packet.size();
			const auto t0 = std::chrono::steady_clock::now();
			for (uint32_t list : lists)
				if (!skin_mesh_list(ee, list, player + ttt::kOffBones, pc.mem, pc.regs, packet, st)) {
					std::printf("walk error: %s (list %#x)\n", st.error.c_str(), list);
					break;
				}
			skin_ms += ms_since(t0);
			std::printf("pass %zu: player %d model %u lod %u lists %zu, from VU0 call %zu, %zu packet qwords\n", pass, p,
			            unsigned(ee.u16(player + ttt::kOffModelId)), lod, lists.size(), pc.call, packet.size() - before);
			++pass;
		}
	(void)t_skin;
	std::printf("native walk: %u lists, %u entries, %u bone lists, %u groups, %u strips, %u vertices "
	            "(0x0000 %u, 0x0250 %u, 0x0750 %u, 0x0c30 %u); CPU %.2f ms\n",
	            st.lists, st.entries, st.bone_lists, st.groups, st.strips, st.vertices, st.by_program[0],
	            st.by_program[1], st.by_program[2], st.by_program[3], skin_ms);
	const std::vector<GsW> native = decode_gif(packet);

	// 3. Align the native writes with the emulation's character writes (from the group header
	// that precedes the first character kick), register by register.
	std::vector<int32_t> subst(cap.recs.size(), -1);
	size_t start = first_kick;
	while (start != SIZE_MAX && start > 0) {
		const Rec& r = cap.recs[start - 1];
		if (r.kind != kWrite || r.path != 3 || !is_char_reg(r.reg)) break;
		--start;
	}
	// Only PATH3 packets that hold character kicks take part (a chunk's record chain ends with
	// the GIF EOP, so a packet is one chunk of group and strip records; other packets, such as the
	// HUD's sprites in context 2 between the two passes, are left alone).
	std::vector<uint32_t> packet_of(cap.recs.size(), 0);
	std::vector<bool> char_packet(1, false);
	for (size_t i = 0; i < cap.recs.size(); ++i) {
		packet_of[i] = uint32_t(char_packet.size() - 1);
		if (char_kick[i]) char_packet.back() = true;
		if (cap.recs[i].kind == kPacketEnd && cap.recs[i].path == 3) char_packet.push_back(false);
	}
	size_t j = 0, matched_kicks = 0, emu_kicks = 0;
	for (size_t i = 0; i < cap.recs.size(); ++i) emu_kicks += char_kick[i];
	for (size_t i = start; i < cap.recs.size() && j < native.size() && start != SIZE_MAX; ++i) {
		const Rec& r = cap.recs[i];
		if (r.kind != kWrite || r.path != 3 || !is_char_reg(r.reg) || !char_packet[packet_of[i]]) continue;
		if (native[j].reg != r.reg) continue;
		subst[i] = int32_t(j++);
		matched_kicks += char_kick[i];
	}
	std::printf("alignment: %zu of %zu native writes matched, %zu of %zu emulation character kicks\n", j,
	            native.size(), matched_kicks, emu_kicks);
	size_t state_diffs = 0;
	for (size_t i = 0; i < subst.size(); ++i)
		if (subst[i] >= 0 && !is_kick(cap.recs[i].reg) && cap.recs[i].reg != 0x01 && cap.recs[i].reg != 0x02 &&
		    native[size_t(subst[i])].value != cap.recs[i].value) {
			if (state_diffs++ < 4)
				std::printf("  differs: record %zu register %#x native %016llx emulation %016llx\n", i, unsigned(cap.recs[i].reg),
				            (unsigned long long)native[size_t(subst[i])].value, (unsigned long long)cap.recs[i].value);
		}
	std::printf("state writes (ALPHA_2, CLAMP_2, TEX0_2, PRIM) that differ: %zu\n", state_diffs);

	// 4. Vertex check: the kicked vertices of the substituted stream against the emulation's.
	DrawCollector emu_dc(1), nat_dc(1);
	for (const Rec& r : cap.recs)
		if (r.kind == kState) {
			emu_dc.write(GsW{r.reg, r.value});
			nat_dc.write(GsW{r.reg, r.value});
		}
	for (size_t i = 0; i < cap.recs.size(); ++i) {
		const Rec& r = cap.recs[i];
		if (r.kind != kWrite) continue;
		if (!is_kick(r.reg) || char_kick[i]) emu_dc.write(GsW{r.reg, r.value});
		if (subst[i] >= 0) nat_dc.write(native[size_t(subst[i])]);
		else if (!is_kick(r.reg)) nat_dc.write(GsW{r.reg, r.value});
	}
	const VertexDiff vd = compare_vertices(nat_dc.list().kicked, emu_dc.list().kicked);
	const double n = double(std::max<uint64_t>(vd.compared, 1));
	std::printf("vertices: native %zu, emulation %zu, compared %llu\n", nat_dc.list().kicked.size(),
	            emu_dc.list().kicked.size(), (unsigned long long)vd.compared);
	std::printf("  XY exact %.2f%% (within 1/16 px %.2f%%, max %u/16 px); Z exact %.2f%% (within 16 %.2f%%, max %u); "
	            "RGBA exact %.2f%% (within 2 %.2f%%, max %u); STQ within 1e-5 relative %.2f%% (max %.2e)\n",
	            100.0 * double(vd.xy_exact) / n, 100.0 * double(vd.xy_within_1) / n, vd.max_xy, 100.0 * double(vd.z_exact) / n,
	            100.0 * double(vd.z_within_16) / n, vd.max_z, 100.0 * double(vd.rgba_exact) / n,
	            100.0 * double(vd.rgba_within_2) / n, vd.max_rgba, 100.0 * double(vd.stq_rel_1e5) / n, vd.max_stq_rel);
	// By VU0 program (the calls are in vertex order): vertices whose colour differs by more than 2.
	{
		const auto& a = nat_dc.list().kicked;
		const auto& b = emu_dc.list().kicked;
		std::map<uint32_t, std::pair<uint32_t, uint32_t>> by;  // pc -> (vertices, colour off by > 2)
		uint32_t shown = 0;
		for (size_t i = 0; i < std::min({a.size(), b.size(), cap.ncalls()}); ++i) {
			uint32_t pc;
			std::memcpy(&pc, cap.call(i) + 4, 4);
			int dc = 0;
			for (int k = 0; k < 4; ++k)
				dc = std::max(dc, std::abs(int((a[i].rgba >> (8 * k)) & 0xffu) - int((b[i].rgba >> (8 * k)) & 0xffu)));
			auto& e = by[pc];
			++e.first;
			if (dc > 2) {
				++e.second;
				if (shown++ < 6)
					std::printf("  colour differs: vertex %zu program %#x native %08x emulation %08x\n", i, pc, a[i].rgba, b[i].rgba);
			}
		}
		for (const auto& [pc, e] : by)
			std::printf("  program %#06x: %u vertices, %u with colour off by more than 2\n", pc, e.first, e.second);
	}

	// 5. Pictures.
	const uint64_t* regs = emu_all.regs();
	Replay rp;
	rp.cap = &cap;
	rp.is_char_kick = &char_kick;
	rp.chars_only = true;
	auto t0 = std::chrono::steady_clock::now();
	rt::gs::SoftGs gs_emu, gs_nat, gs_full_emu, gs_full_nat;
	DrawCollector d1(1), d2(1), d3(1), d4(1);
	replay(rp, gs_emu, d1);
	const Image emu_chars = read_frame2(gs_emu, regs);
	const double soft_emu_ms = ms_since(t0);
	Replay rn = rp;
	rn.subst = &subst;
	rn.native = &native;
	TexCache tc;
	rn.tex = &tc;
	replay(rn, gs_nat, d2);
	const Image nat_soft = read_frame2(gs_nat, regs);
	Replay rf = rp;
	rf.chars_only = false;
	replay(rf, gs_full_emu, d3);
	const Image full_emu = read_frame2(gs_full_emu, regs);
	{  // the replay itself: local memory after the full replay against the capture's end
		size_t differ = 0;
		const uint8_t* v = gs_full_emu.vram();
		for (size_t k = 0; k < cap.vram_end.size(); ++k) differ += v[k] != cap.vram_end[k];
		std::printf("replay check: full replay of the emulation's writes, local memory differs from the capture's end in %zu bytes\n", differ);
	}
	Replay rfn = rf;
	rfn.subst = &subst;
	rfn.native = &native;
	replay(rfn, gs_full_nat, d4);
	const Image full_nat = read_frame2(gs_full_nat, regs);
	const Image captured = frame_from_vram(cap.vram_end, regs);
	write_png(outdir + "/emu_chars_soft.png", emu_chars.rgba, emu_chars.w, emu_chars.h);
	write_png(outdir + "/native_chars_soft.png", nat_soft.rgba, nat_soft.w, nat_soft.h);
	write_png(outdir + "/full_emu_replay.png", full_emu.rgba, full_emu.w, full_emu.h);
	write_png(outdir + "/full_native_soft.png", full_nat.rgba, full_nat.w, full_nat.h);
	write_png(outdir + "/captured_frame.png", captured.rgba, captured.w, captured.h);
	Image mask, diff;
	print_pixel_diff("replay check (full emulation replay vs captured frame)", compare_images(captured, full_emu, &mask, &diff));
	print_pixel_diff("skinning (native vs emulation writes, both SoftGs, characters only)",
	                 compare_images(emu_chars, nat_soft, &mask, &diff));
	write_png(outdir + "/mask_skin.png", mask.rgba, mask.w, mask.h);
	write_png(outdir + "/diff_skin.png", diff.rgba, diff.w, diff.h);
	print_pixel_diff("full frame (stage + native characters vs captured, SoftGs)", compare_images(captured, full_nat, &mask, &diff));
	write_png(outdir + "/diff_full.png", diff.rgba, diff.w, diff.h);
	std::printf("SoftGs characters-only replay: %.1f ms\n", soft_emu_ms);

#if RT_NATIVE_METAL
	// The native draw list (the characters only, from the substituted stream) and its textures,
	// decoded from local memory after the replay (every CLUT of the VBLANK uploaded).
	DrawList& list = d2.list();
	const std::vector<const DecodedTexture*>& texs = tc.by_state;
	const auto& cache = tc.cache;
	const double tex_ms = tc.ms;
	if (std::getenv("RT_N12A_DUMP_TEX")) {
		int k = 0;
		for (const auto& [key, t] : cache) {
			if (k >= 6) break;
			std::printf("  texture %d: TEX0 %016llx TEXA %llx generation %llx %ux%u\n", k, (unsigned long long)std::get<0>(key),
			            (unsigned long long)std::get<1>(key), (unsigned long long)std::get<2>(key), t.width, t.height);
			write_png(outdir + "/tex" + std::to_string(k++) + ".png", t.rgba, t.width, t.height);
		}
	}
	MetalRenderOptions mo;
	mo.width = nat_soft.w;
	mo.height = nat_soft.h;
	mo.scale = 1;
	MetalRenderResult mr;
	if (!render_metal(list, texs, mo, &mr, &err)) {
		std::fprintf(stderr, "rt-n12a-chars: metal: %s\n", err.c_str());
		return 1;
	}
	Image metal{mr.rgba, mr.width, mr.height};
	if (const char* probe = std::getenv("RT_N12A_PROBE")) {  // debugging: the last triangle over pixel x,y
		const int px = std::atoi(probe), py = std::atoi(std::strchr(probe, ',') ? std::strchr(probe, ',') + 1 : "0");
		for (const DrawRun& run : list.runs) {
			const DrawState& s = list.states[run.state];
			const float ox = float(s.xyoffset & 0xffffu) / 16.0f, oy = float((s.xyoffset >> 32) & 0xffffu) / 16.0f;
			for (uint32_t i = run.first; i + 2 < run.first + run.count; i += 3) {
				const DrawVertex* v = &list.verts[i];
				float X[3], Y[3];
				for (int k = 0; k < 3; ++k) {
					X[k] = float(v[k].x) / 16.0f - ox;
					Y[k] = float(v[k].y) / 16.0f - oy;
				}
				const float d = (Y[1] - Y[2]) * (X[0] - X[2]) + (X[2] - X[1]) * (Y[0] - Y[2]);
				if (d == 0) continue;
				const float a = ((Y[1] - Y[2]) * (float(px) - X[2]) + (X[2] - X[1]) * (float(py) - Y[2])) / d;
				const float b = ((Y[2] - Y[0]) * (float(px) - X[2]) + (X[0] - X[2]) * (float(py) - Y[2])) / d;
				const float c = 1 - a - b;
				if (a < 0 || b < 0 || c < 0) continue;
				const float S = a * v[0].s + b * v[1].s + c * v[2].s, T = a * v[0].t + b * v[1].t + c * v[2].t;
				const float Q = a * v[0].q + b * v[1].q + c * v[2].q;
				const DecodedTexture* t = texs[run.state];
				uint32_t texel = 0;
				if (t) {
					const int u = int(std::floor(S / Q * float(t->width))), w = int(std::floor(T / Q * float(t->height)));
					texel = t->rgba[size_t(std::clamp(w, 0, int(t->height) - 1)) * t->width + size_t(std::clamp(u, 0, int(t->width) - 1))];
					std::printf("probe run %u tri %u: TEX0 %016llx CLAMP %llx TEX1 %llx ALPHA %llx TEST %llx PRIM %llx uv %d,%d "
					            "texel %08x vcol %08x z %u %u %u -> %.1f\n", run.state, (i - run.first) / 3, (unsigned long long)s.tex0,
					            (unsigned long long)s.clamp, (unsigned long long)s.tex1, (unsigned long long)s.alpha,
					            (unsigned long long)s.test, (unsigned long long)s.prim, u, w, texel, v[0].rgba, v[0].z, v[1].z, v[2].z,
					            double(a * float(v[0].z) + b * float(v[1].z) + c * float(v[2].z)));
				}
			}
		}
		std::printf("probe pixel: SoftGs emulation %06x, SoftGs native %06x, Metal %06x\n",
		            emu_chars.rgba[size_t(py) * emu_chars.w + size_t(px)], nat_soft.rgba[size_t(py) * nat_soft.w + size_t(px)],
		            metal.rgba[size_t(py) * metal.w + size_t(px)] & 0xffffffu);
	}
	write_png(outdir + "/native_chars_metal.png", metal.rgba, metal.w, metal.h);
	std::printf("metal: %zu states, %zu triangles, %u draws, %zu textures decoded in %.1f ms; GPU %.2f ms, render call %.1f ms\n",
	            list.states.size(), list.verts.size() / 3, mr.draws, cache.size(), tex_ms, mr.gpu_ms, mr.cpu_ms);
	print_pixel_diff("native (Metal) vs emulation (SoftGs), characters only", compare_images(emu_chars, metal, &mask, &diff));
	write_png(outdir + "/mask_metal.png", mask.rgba, mask.w, mask.h);
	write_png(outdir + "/diff_metal.png", diff.rgba, diff.w, diff.h);
	print_pixel_diff("rasteriser only (Metal vs SoftGs, both native writes)", compare_images(nat_soft, metal, &mask, &diff));
	if (scale > 1) {
		mo.scale = scale;
		MetalRenderResult up;
		if (render_metal(list, texs, mo, &up, &err)) {
			write_png(outdir + "/native_chars_metal_x" + std::to_string(scale) + ".png", up.rgba, up.width, up.height);
			std::printf("metal x%u: GPU %.2f ms\n", scale, up.gpu_ms);
		}
	}
#endif
	return 0;
}
