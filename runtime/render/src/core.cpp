// SPDX-License-Identifier: GPL-3.0-or-later
//
// core.cpp -- rt_render's CPU half (include/rt_render/render.h, README.md): the GS register
// file, the vertex queue and kick rules, the logical render targets, the texture cache over the
// shadow memory, batching into backend draws, the presenter's display logic and the refusal
// counters. The register semantics follow SoftGs (runtime/limbs/gs/src/gs.cpp), which follows the
// GSState and GSDrawScanline of the reference emulator (ARMSX2, "the pin"); its paths are relative
// to pcsx2/GS.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <fstream>
#include <memory>
#include <sstream>
#include <unordered_map>

#include "asset_pack.h"
#include "backend.h"
#include "movie.h"
#include "rt_render/frontend.h"
#include "rt_render/render.h"

namespace rt::render {

namespace {

using rt::gs::LocalMemory;
using rt::gs::MemRange;
using rt::gs::mem::bits;
namespace psm = rt::gs::psm;
namespace gm = rt::gs::mem;

// GS general register addresses beyond rt::gif::reg [V GS/GSRegs.h:85-139].
constexpr uint8_t kTex1_1 = 0x14, kTex1_2 = 0x15, kXyoffset1 = 0x18, kXyoffset2 = 0x19, kPrmodecont = 0x1a,
                  kPrmode = 0x1b, kTexclut = 0x1c, kScanmsk = 0x22, kTexa = 0x3b, kFogcol = 0x3d, kScissor1 = 0x40,
                  kScissor2 = 0x41, kAlpha1 = 0x42, kAlpha2 = 0x43, kDimx = 0x44, kDthe = 0x45, kColclamp = 0x46,
                  kTest1 = 0x47, kTest2 = 0x48, kPabe = 0x49, kFba1 = 0x4a, kFba2 = 0x4b, kFrame1 = 0x4c, kFrame2 = 0x4d,
                  kZbuf1 = 0x4e, kZbuf2 = 0x4f;
// The N12a marker register (rt_native/chars_gpu.h kMarkerReg): a native producer's draw.
constexpr uint8_t kMarkerReg = 0x7e;
constexpr uint64_t kTex2Mask = 0xFFFFFFE003F00000ull;
// Privileged register offsets.
constexpr uint32_t kPmode = 0x0000, kSmode2 = 0x0020, kDispfb1 = 0x0070, kDisplay1 = 0x0080, kDispfb2 = 0x0090,
                   kDisplay2 = 0x00a0;

float f32(uint32_t v) {
	float f;
	std::memcpy(&f, &v, sizeof f);
	return f;
}

// The layout family of a buffer: CT24 is addressed as CT32 and Z24 as Z32; the 16-bit modes keep
// their own swizzles.
uint32_t family(uint32_t p) {
	if (p == psm::kCt24) return psm::kCt32;
	if (p == psm::kZ24) return psm::kZ32;
	return p;
}
uint32_t page_rows(uint32_t fam) { return (fam == psm::kCt16 || fam == psm::kCt16s || fam == psm::kZ16 || fam == psm::kZ16s) ? 64 : 32; }
bool is_depth(uint32_t fam) { return fam >= 0x30; }

// 64-bit hash of raw memory: equal contents, equal hashes.
// R7b: four independent lanes over 32-byte steps (one multiply chain was latency-bound; the asset
// checks' hashes were a twentieth of the GS thread's time on the RX 580's PC). The values are only
// compared with others of this function in the same run.
uint64_t hash_bytes(const uint8_t* p, size_t n, uint64_t h) {
	size_t i = 0;
	if (n >= 32) {
		uint64_t l[4] = {h, h ^ 0x9e3779b97f4a7c15ull, h ^ 0xc2b2ae3d27d4eb4full, h ^ 0x165667b19e3779f9ull};
		for (; i + 32 <= n; i += 32) {
			uint64_t w[4];
			std::memcpy(w, p + i, 32);
			for (int k = 0; k < 4; ++k) {
				l[k] = (l[k] ^ w[k]) * 0x9fb21c651e98df25ull;
				l[k] ^= l[k] >> 31;
			}
		}
		h = ((l[0] * 0x9fb21c651e98df25ull) ^ (l[1] * 0xc2b2ae3d27d4eb4full) ^ (l[2] * 0x165667b19e3779f9ull) ^ l[3]);
		h ^= h >> 29;
	}
	for (; i + 8 <= n; i += 8) {
		uint64_t w;
		std::memcpy(&w, p + i, 8);
		h = (h ^ w) * 0x9fb21c651e98df25ull;
		h ^= h >> 31;
	}
	return h;
}
double ms_since(std::chrono::steady_clock::time_point t0) {
	return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}
// A palette asset as the game uploads them (CT32 8x2 for T4, 16x16 for T8; as asset_map.cpp's is_clut).
bool is_clut(const AssetNote& n) { return n.dpsm == psm::kCt32 && ((n.w == 8 && n.h == 2) || (n.w == 16 && n.h == 16)); }

// The hash of an n-entry palette (n a multiple of 8: 16 or 256) that keys its colour textures
// (rgba_for): four independent lanes of xxHash64's round and its merge and avalanche. (GS thread
// load: the FNV-1a chain of 256 dependent multiplies it replaces was 9% of stage 6's
// GS thread, the palette changing for most batches there.)
uint64_t palette_hash(const uint32_t* pal, uint32_t n) {
	constexpr uint64_t P1 = 0x9E3779B185EBCA87ull, P2 = 0xC2B2AE3D27D4EB4Full, P3 = 0x165667B19E3779F9ull,
	                   P4 = 0x85EBCA77C2B2AE63ull;
	auto rotl = [](uint64_t x, int r) { return (x << r) | (x >> (64 - r)); };
	auto round = [&](uint64_t acc, uint64_t in) { return rotl(acc + in * P2, 31) * P1; };
	uint64_t a = P1 + P2, b = P2, c = 0, d = 0 - P1;
	for (uint32_t i = 0; i + 8 <= n; i += 8) {
		uint64_t w[4];
		std::memcpy(w, pal + i, sizeof w);
		a = round(a, w[0]);
		b = round(b, w[1]);
		c = round(c, w[2]);
		d = round(d, w[3]);
	}
	uint64_t h = rotl(a, 1) + rotl(b, 7) + rotl(c, 12) + rotl(d, 18);
	for (const uint64_t v : {a, b, c, d}) h = (h ^ round(0, v)) * P1 + P4;
	h += uint64_t(n) * 4;
	h ^= h >> 33;
	h *= P2;
	h ^= h >> 29;
	h *= P3;
	h ^= h >> 32;
	return h;
}

}  // namespace

// R4: above scale 1, a primitive's vertices with their attributes for the hardware's interpolation
// (backend.h FastVtx; the fragment stage's fs_fast). R7b: a free function over the primitive as the
// GS gave it (RawPrim), so a backend may run it on its own thread (DrawCall::expand).
static void expand_prim(const RawPrim& P, float scx, float scy, std::vector<FastVtx>& fverts) {
	using Vtx = RawVtx;
	const RawVtx* vq = P.v;
	const bool sprite = P.sprite != 0, fst = P.fst != 0, iip = P.iip != 0;
	const int32_t yoff16 = P.yoff16;
	const uint32_t misc = P.misc;
	// A vertex at (x, y) with the attributes of `at` (Z, fog), colour `rgba`, coordinates s, t, q.
	// R6: GS pixel i covers [i, i + 1) of the picture, so a GS position maps to x * scale at the
	// output (at 1x the +0.5 of emit_vertices puts the GS's integer sample points on the
	// hardware's pixel centres; above 1x it moved the whole picture half a GS pixel right and
	// down, about 3 pixels at 5.625, and left the frame's first columns and rows undrawn).
	// (R7b: the vertices are made in a local array and appended at once, the same arithmetic)
	FastVtx out[6];
	int no = 0;
	auto put = [&](int32_t x, int32_t y, const Vtx& at, uint32_t rgba, float s, float t, float q) {
		FastVtx& v = out[no++];
		v.x = float(x) / 16.0f * scx;
		v.y = float(y + yoff16) / 16.0f * scy;
		v.z = float(at.z);
		v.fog = float(at.fog & 255);
		v.rgba = rgba;
		v.misc = misc;
		v.s = s;
		v.t = t;
		v.q = q;
	};
	if (sprite) {
		// Colour, Z and fog of the second vertex; each corner's texture coordinate from the
		// vertex giving its x (U, S/Q) and the one giving its y (V, T/Q), linear in between.
		const Vtx* pv[2] = {&vq[0], &vq[1]};
		const Vtx& B = vq[1];
		static const int corner[6][2] = {{0, 0}, {1, 0}, {0, 1}, {1, 0}, {1, 1}, {0, 1}};
		for (const auto& cn : corner) {
			const Vtx& X = *pv[cn[0]];
			const Vtx& Y = *pv[cn[1]];
			if (fst) put(X.x, Y.y, B, B.rgba, float(X.u) / 16.0f, float(Y.v) / 16.0f, 1.0f);
			else put(X.x, Y.y, B, B.rgba, X.q != 0 ? X.s / X.q : 0.0f, Y.q != 0 ? Y.t / Y.q : 0.0f, 1.0f);
		}
		// The texture coordinate where the GS samples: a GS pixel's sample point is its cell's
		// top-left corner, half a GS pixel before the output pixels' centres in it.
		FastVtx* f = out;
		const float dx = float(vq[1].x - vq[0].x) / 16.0f, dy = float(vq[1].y - vq[0].y) / 16.0f;
		const float ds = dx != 0.0f ? (f[1].s - f[0].s) / dx : 0.0f, dt = dy != 0.0f ? (f[2].t - f[0].t) / dy : 0.0f;
		for (int k = 0; k < 6; ++k) {
			f[k].s -= 0.5f * ds;
			f[k].t -= 0.5f * dt;
		}
		// The shift puts the output pixels in the left (top) half of the sprite's first GS column
		// (row) half a texel before its first texel: a texel the GS never samples there (at 1x the
		// sample point is the texel's edge, the texel itself). With REPEAT at U 0 that is the far
		// edge of the texture page: TTT's font glyphs in the sheet's first column (C, O, 0, !) got
		// a vertical line of the page's last column, the others a sliver of the neighbouring cell
		// An FST sprite keeps its coordinates inside its own texel rectangle.
		if (fst) {
			const auto lohi = [](uint32_t a, uint32_t b) { return std::min(a, b) | std::max(a, b) << 16; };
			for (int k = 0; k < 6; ++k) {
				f[k].clamp_u = lohi(vq[0].u & 0xffff, vq[1].u & 0xffff);
				f[k].clamp_v = lohi(vq[0].v & 0xffff, vq[1].v & 0xffff);
				f[k].clamp_on = 1;
			}
		}
		fverts.insert(fverts.end(), out, out + 6);
		return;
	}
	const int64_t area = int64_t(vq[1].x - vq[0].x) * (vq[2].y - vq[0].y) - int64_t(vq[1].y - vq[0].y) * (vq[2].x - vq[0].x);
	if (area == 0) return;
	const uint32_t flat = vq[2].rgba;
	for (int k = 0; k < 3; ++k) {
		const Vtx& p = vq[k];
		if (fst) put(p.x, p.y, p, iip ? p.rgba : flat, float(p.u) / 16.0f, float(p.v) / 16.0f, 1.0f);
		else put(p.x, p.y, p, iip ? p.rgba : flat, p.s, p.t, p.q);
	}
	// As for sprites: Z, fog and S/T/Q (linear in the picture) where the GS samples, half a GS
	// pixel up and left of the output pixels' centres (the colour keeps its vertex values).
	FastVtx* f = out;
	const double x1 = double(vq[1].x - vq[0].x) / 16.0, y1 = double(vq[1].y - vq[0].y) / 16.0;
	const double x2 = double(vq[2].x - vq[0].x) / 16.0, y2 = double(vq[2].y - vq[0].y) / 16.0;
	// The step of an attribute over half a GS pixel right and down: 0.5 (dA/dx + dA/dy), with
	// dA/dx = (a1 y2 - a2 y1) / det and dA/dy = (x1 a2 - x2 a1) / det (R6b: the two factors once
	// per triangle; the GS thread's time).
	const double det = x1 * y2 - x2 * y1;
	const double k1 = 0.5 * (y2 - x2) / det, k2 = 0.5 * (x1 - y1) / det;
	auto shift = [&](float FastVtx::*m, bool floor0) {
		const double a0 = double(f[0].*m), d = (double(f[1].*m) - a0) * k1 + (double(f[2].*m) - a0) * k2;
		for (int k = 0; k < 3; ++k) {
			const double x = double(f[k].*m) - d;
			f[k].*m = float(floor0 ? std::max(0.0, x) : x);
		}
	};
	shift(&FastVtx::z, true);
	shift(&FastVtx::fog, false);
	shift(&FastVtx::s, false);
	shift(&FastVtx::t, false);
	if (!fst) shift(&FastVtx::q, false);
	fverts.insert(fverts.end(), out, out + 3);
}

static void expand_prims(const RawPrim* p, size_t n, float scx, float scy, std::vector<FastVtx>& out) {
	for (size_t i = 0; i < n; ++i) expand_prim(p[i], scx, scy, out);
}

struct Renderer::Impl {
	explicit Impl(Renderer& r) : R(r), movie(*r.backend_) {}
	Renderer& R;
	MovieFields movie;  // R3: the movies' field sprites and their progressive frames (movie.h)

	// ---- registers ----
	struct Ctx {
		uint64_t frame = 0, scissor = 0, xyoffset = 0, test = 0, tex0 = 0, tex1 = 0, clamp = 0, alpha = 0, zbuf = 0, fba = 0;
	};
	uint64_t prim = 0, prmode = 0, prmodecont = 1, rgbaq = 0, st = 0, uv = 0, fogreg = 0;
	uint64_t texa = 0, texclut = 0, fogcol = 0, pabe = 0, colclamp = 1, dthe = 0, scanmsk = 0;
	Ctx ctx[2];
	uint16_t clut[512] = {};
	uint64_t clut_gen = 1;
	// A CLUT load (TEX0/TEX2 with CLD). R4: the generation (which ends a batch of indexed draws)
	// moves only when the buffer's contents change: the fight loads the same CLUTs again about
	// 9,400 times a VBLANK, and each new generation was a new draw.
	// R4: a load already made from the same place, whose memory pages have not been written since,
	// is replayed from its copy instead of read through the swizzle again (the same entries).
	struct ClutMemo {
		uint64_t stamp = 0;
		uint32_t at[2] = {0, 0}, n = 0;  // the entries written: [at[k], at[k] + n) (k = 1: CT32's high halves)
		uint16_t v[2][256] = {};
		bool two = false;
	};
	std::unordered_map<uint64_t, ClutMemo> clut_memo;
	void load_clut(uint64_t tex0) {
		const uint32_t p = bits(tex0, 20, 6), cpsm = bits(tex0, 51, 4), csm = bits(tex0, 55, 1), csa = bits(tex0, 56, 5);
		if (!gm::indexed(p)) return;
		const uint64_t keymask = (uint64_t(0x3f) << 20) | (uint64_t(0x3fff) << 37) | (uint64_t(0xf) << 51) | (uint64_t(1) << 55) |
		                         (uint64_t(0x1f) << 56);
		const uint64_t key = (tex0 & keymask) ^ (csm ? (texclut & 0x3fffff) * 0x9e3779b97f4a7c15ull : 0);
		const MemRange rg = LocalMemory::clut_range(tex0, texclut);
		uint64_t newest = 0;
		for (uint32_t pg = rg.lo / LocalMemory::kPageBytes; pg * LocalMemory::kPageBytes < rg.hi; ++pg)
			newest = std::max(newest, R.mem_.page_stamp(pg));
		auto it = clut_memo.find(key);
		if (it != clut_memo.end() && it->second.stamp >= newest) {
			// (R7b: only the entries the load writes are compared and copied; the whole buffer was
			// copied and compared for every load)
			const ClutMemo& m = it->second;
			bool changed = false;
			for (int k = 0; k < (m.two ? 2 : 1); ++k)
				if (std::memcmp(clut + m.at[k], m.v[k], m.n * 2) != 0) {
					std::memcpy(clut + m.at[k], m.v[k], m.n * 2);
					changed = true;
				}
			++R.stats_.clut_loads;
			if (changed) ++clut_gen;
			return;
		} else {
			uint16_t before[512];
			std::memcpy(before, clut, sizeof before);
			if (!R.mem_.load_clut(tex0, texclut, clut)) return;
			// The entries load_clut wrote (LocalMemory::load_clut's layout).
			const uint32_t n = (p == psm::kT8 || p == psm::kT8h) ? 256 : 16;
			const bool c32 = cpsm == psm::kCt32 || cpsm == psm::kCt24;
			ClutMemo m;
			m.stamp = R.mem_.stamp();
			m.n = n;
			if (c32) {
				m.at[0] = n == 256 ? 0 : (csa & 15) * 16;
				m.at[1] = m.at[0] + 256;
				m.two = true;
			} else {
				m.at[0] = n == 256 ? 0 : csa * 16;
				if (m.at[0] + n > 512) m.n = 0;  // (wraps: not kept)
			}
			std::memcpy(m.v[0], clut + m.at[0], m.n * 2);
			if (m.two) std::memcpy(m.v[1], clut + m.at[1], m.n * 2);
			if (m.n) clut_memo[key] = m;
			if (clut_memo.size() > 4096) clut_memo.clear();
			++R.stats_.clut_loads;
			if (std::memcmp(before, clut, sizeof before) != 0) ++clut_gen;
		}
	}
	uint64_t priv[16] = {};

	using Vtx = RawVtx;  // (R7b: backend.h, for RawPrim)
	Vtx vq[3];
	uint32_t vcount = 0;

	// ---- targets ----
	struct Target {
		uint32_t bp = 0, bw = 0, fam = 0;
		uint32_t w = 0, h = 0;    // GS pixels
		uint32_t tw = 0, th = 0;  // texture pixels (of the h rows)
		uint32_t aw = 0, ah = 0;  // R4: the texture's allocated size (at least tw x th: a frame and its Z
		                          // buffer are attachments of one size whatever rows each has)
		int tex = 0;
		uint32_t used = 0;        // R4: the rows draws have reached (an upload past them trims the target)
		uint32_t blocks() const { return ((h + page_rows(fam) - 1) / page_rows(fam)) * bw * 32; }
	};
	std::vector<Target> targets;
	std::unordered_map<uint64_t, int> scratch_depth;  // texture size -> a depth texture for draws without Z
	int feedback_tex = 0;
	uint32_t feedback_w = 0, feedback_h = 0;
	// R4: draws made that did not sample the feedback copy (draw_gen), and the copy's source,
	// rectangle and draw_gen when it was taken.
	uint64_t draw_gen = 0, fb_gen = ~uint64_t(0), fb_vsync = ~uint64_t(0);
	int fb_src = 0;
	Rect fb_rect;

	// ---- texture cache ----
	struct TexKey {
		uint32_t tbp, tbw, psm, x0, y0, w, h;
		bool operator==(const TexKey& o) const { return std::memcmp(this, &o, sizeof *this) == 0; }
	};
	struct TexKeyHash {
		size_t operator()(const TexKey& k) const {
			uint64_t h = 0xcbf29ce484222325ull;
			const uint32_t* p = &k.tbp;
			for (int i = 0; i < 7; ++i) h = (h ^ p[i]) * 0x100000001b3ull;
			return size_t(h);
		}
	};
	struct TexEntry {
		int tex = 0;
		uint64_t pages[LocalMemory::kPages / 64] = {};
		uint64_t stamp = 0, checked = 0, used = 0;
		size_t bytes = 0;
		// The 256-byte blocks it was decoded from and their contents' hash: memory written again
		// with the same texels (TTT uploads a fighter's textures again for every pass) is not
		// decoded again.
		std::vector<uint32_t> blocks;
		uint64_t raw = 0;
		// A window whose TBP0 starts a page: per page tile its rectangle (texels of the entry) and
		// raw hash, so a write under a large window (TTT's 1024x1024 2D windows) decodes again only
		// the tiles whose bytes changed.
		struct Tile {
			uint32_t page;
			uint16_t x0, y0, x1, y1;
			uint64_t hash;
		};
		std::vector<Tile> tiles;
		uint32_t psm = 0, tbp = 0, tbw = 0, x0 = 0, y0 = 0;
		bool index = false;
		// R4, above scale 1: an indexed texture's indices (without page tiles, at most 512x512) and
		// its colours under the palettes it was drawn with (RGBA8, by the palette's hash), sampled
		// with the hardware's filter.
		std::vector<uint8_t> idx;
		uint32_t iw = 0, ih = 0;
		struct Rgba {
			int tex = 0;
			uint64_t used = 0;
			size_t bytes = 0;
		};
		std::unordered_map<uint64_t, Rgba> rgba;
	};
	std::unordered_map<TexKey, TexEntry, TexKeyHash> cache;
	size_t cache_bytes = 0;
	// An entry's textures released (its index or raw texture and its colour variants).
	void release_entry(TexEntry& e) {
		R.backend_->release_texture(e.tex);
		cache_bytes -= e.bytes;
		for (auto& [k, v] : e.rgba) {
			R.backend_->release_texture(v.tex);
			cache_bytes -= v.bytes;
		}
		e.rgba.clear();
	}
	// The colours of entry e under palette `pal` (R4, DrawU::kRgba), made on first use.
	// `u` gives the rectangle: the decoded one, or a REGION_REPEAT block in it (setup).
	int rgba_for(TexEntry& e, const uint32_t* pal, const DrawU& u) {
		const uint32_t n = (e.psm == psm::kT8 || e.psm == psm::kT8h) ? 256 : 16;
		// (Windows render speed: the palette's hash is kept while `palette` holds the same colours;
		// hashing it for every batch was a tenth of the GS thread's time on stage 6)
		uint64_t h;
		if (pal == palette && pal_hash_serial == pal_serial && pal_hash_n == n) {
			h = pal_hash;
		} else {
			h = palette_hash(pal, n);
			if (pal == palette) {
				pal_hash = h;
				pal_hash_serial = pal_serial;
				pal_hash_n = n;
			}
		}
		const uint32_t bx = u.rx - e.x0, by = u.ry - e.y0, bw = u.rw, bh = u.rh;
		if (bx + bw > e.iw || by + bh > e.ih) return 0;
		h ^= (uint64_t(bx) | uint64_t(by) << 16 | uint64_t(bw) << 32 | uint64_t(bh) << 48) * 0x9e3779b97f4a7c15ull;
		auto it = e.rgba.find(h);
		if (it != e.rgba.end()) {
			it->second.used = vsyncs;
			return it->second.tex;
		}
		if (e.rgba.size() >= 8) {  // (a palette animated every frame: the variants not drawn lately go)
			for (auto o = e.rgba.begin(); o != e.rgba.end();) {
				if (vsyncs - o->second.used > 2) {
					R.backend_->release_texture(o->second.tex);
					cache_bytes -= o->second.bytes;
					o = e.rgba.erase(o);
				} else {
					++o;
				}
			}
		}
		const auto t0 = std::chrono::steady_clock::now();
		rgba_buf.resize(size_t(bw) * bh);
		for (uint32_t y = 0; y < bh; ++y)
			for (uint32_t x = 0; x < bw; ++x) rgba_buf[size_t(y) * bw + x] = pal[e.idx[size_t(by + y) * e.iw + bx + x]];
		const int tex = R.backend_->create_texture(bw, bh, TexFmt::RGBA8, false, rgba_buf.data(), size_t(bw) * 4);
		e.rgba[h] = TexEntry::Rgba{tex, vsyncs, size_t(bw) * bh * 4};
		cache_bytes += size_t(bw) * bh * 4;
		++R.stats_.tex_rgba;
		const double dms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
		R.stats_.tex_ms += dms;
		frame_tex_ms += dms;
		return tex;
	}
	std::vector<uint32_t> rgba_buf;
	TexEntry* last_entry = nullptr;  // the entry texture() last returned (null: a target)
	int cur_rgba = 0;                // the pending batch's DrawCall::rgba
	std::vector<uint32_t> decode_buf;
	std::vector<uint8_t> upload_buf;

	// ---- the pending batch ----
	struct Header {
		int color = 0, depth = 0, src = 0;
		Rect scissor;
		DrawU u;
		uint64_t pal_gen = 0;
		TexEntry* ent = nullptr;  // R4: the indexed texture's entry when DrawU::kRgba
		bool operator==(const Header& o) const { return std::memcmp(this, &o, sizeof *this) == 0; }
	};
	Header cur;
	Header hn_scratch;  // draw_prim's set-up
	bool have_batch = false;
	std::vector<GpuVertex> verts;
	std::vector<TriRec> tris;
	std::vector<FastVtx> fverts;  // R4: above scale 1 (emit_fast)
	// R7b: above scale 1 with a backend that takes raw primitives (Backend::takes_raw): the batch's
	// primitives and the vertices they make.
	bool raw_mode = false;
	std::vector<RawPrim> rprims;
	uint32_t raw_nv = 0;
	RawPrim raw_tmp;
	uint32_t palette[256] = {};
	// What `palette` was resolved from (use_palette): the CLUT buffer's generation and the TEX0/TEXA
	// fields resolve_palette reads; pal_serial moves whenever `palette` is written, and rgba_for keeps
	// its hash of `palette` for one serial.
	bool pal_ok = false;
	uint64_t pal_gen_at = 0, pal_tx = 0;
	uint32_t pal_sel = 0;
	uint64_t pal_serial = 0, pal_hash_serial = ~uint64_t(0), pal_hash = 0;
	uint32_t pal_hash_n = 0;
	// The palette of an indexed draw into `palette`: resolve_palette, unless the CLUT buffer (clut_gen
	// moves with every change of its contents) and the fields it reads are those `palette` holds.
	void use_palette(uint64_t t0, const DrawU& u) {
		const uint32_t tpsm = bits(t0, 20, 6), cpsm = bits(t0, 51, 4), csa = bits(t0, 56, 5);
		const bool n256 = tpsm == psm::kT8 || tpsm == psm::kT8h;
		const bool c32 = cpsm == psm::kCt32 || cpsm == psm::kCt24;
		const uint32_t sel = (n256 ? 0x100u : 0u) | (c32 ? 0x200u : 0u) | (n256 ? 0u : c32 ? (csa & 15) : csa);
		const uint64_t tx = c32 ? 0 : uint64_t(u.ta0) | (uint64_t(u.aem) << 15) | (uint64_t(u.ta1) << 32);
		if (pal_ok && pal_gen_at == clut_gen && pal_sel == sel && pal_tx == tx) return;
		resolve_palette(t0, u, palette);
		++pal_serial;
		pal_ok = true;
		pal_gen_at = clut_gen;
		pal_sel = sel;
		pal_tx = tx;
	}

	// A host->local transfer whose target overlap is applied when its data are in.
	bool xfer_pending = false;
	uint32_t xfer_dbp = 0, xfer_dbw = 0, xfer_dpsm = 0, xfer_x = 0, xfer_y = 0, xfer_w = 0, xfer_h = 0;
	MemRange xfer_range;

	std::vector<AssetNote> notes;
	uint64_t vsyncs = 0;

	// ---- R2: replacements by asset ----
	std::unique_ptr<AssetPack> pack;
	// R4: the HUD font (Options::hud_font): 0 the game's texels, 1 bitmap, 2 sdf, 3 sdf of a TTF;
	// the sheet's own palette (hudfont_palette.txt, sorted), the SDF spread, whether font_map.png
	// is loaded. ext_glyph: the sprite draw_sprites is drawing is a glyph of the sheet.
	uint32_t font = 0, font_npal = 0;
	uint32_t font_pal[16] = {};
	float font_spread = 0;
	bool font_mapped = false, ext_glyph = false;

	void load_font() {
		const std::string& mode = R.opt_.hud_font;
		if (mode.empty() || mode == "game") return;
		const std::string dir = R.opt_.hud_font_dir.empty() ? std::string(".") : R.opt_.hud_font_dir;
		Backend& be = *R.backend_;
		auto image = [&](const std::string& name, uint32_t* w = nullptr, uint32_t* h = nullptr) -> int {
			uint32_t iw = 0, ih = 0;
			std::vector<uint8_t> rgba;
			if (!be.decode_image(dir + "/" + name, &iw, &ih, &rgba)) return 0;
			if (w) *w = iw;
			if (h) *h = ih;
			return be.adopt_image(be.make_image(iw, ih, rgba.data()));
		};
		auto fail = [&](const char* why) {
			font = 0;
			std::fprintf(stderr, "rt_render: HUD font %s: %s (the game's glyphs are drawn)\n", mode.c_str(), why);
		};
		const int cls = image("hudfont_class.png");
		if (!cls) return fail("no hudfont_class.png");
		int src = 0, map = 0;
		if (mode == "bitmap") {
			uint32_t sw = 0, sh = 0, mw = 0, mh = 0;
			src = image("font.png", &sw, &sh);
			if (!src) return fail("no font.png");
			font = 1;
			std::ifstream probe(dir + "/font_map.png");
			if (probe.good()) {
				map = image("font_map.png", &mw, &mh);
				if (map && (mw != sw || mh != sh)) {
					std::fprintf(stderr, "rt_render: HUD font: font_map.png is not font.png's size; ignored\n");
					map = 0;
				}
			}
			font_mapped = map != 0;
		} else if (mode == "sdf") {
			src = image("hudfont_sdf.png");
			if (!src) return fail("no hudfont_sdf.png");
			std::ifstream j(dir + "/hudfont_sdf.json");
			std::stringstream ss;
			ss << j.rdbuf();
			const std::string t = ss.str();
			const size_t q = t.find("\"spread\"");
			if (q != std::string::npos) font_spread = std::strtof(t.c_str() + t.find(':', q) + 1, nullptr);
			font = t.find("\"ttf\"") != std::string::npos ? 3 : 2;
		} else {
			return fail("unknown source");
		}
		std::ifstream pf(dir + "/hudfont_palette.txt");
		std::string w;
		while (font_npal < 16 && pf >> w) font_pal[font_npal++] = uint32_t(std::strtoul(w.c_str(), nullptr, 16));
		std::sort(font_pal, font_pal + font_npal);
		be.set_font(src, cls, map);
	}
	// Whether the 16 colours of a T4 palette are the sheet's own (as a set, within 2 per channel).
	bool font_own_palette(const uint32_t* pal) const {
		if (font_npal != 16) return false;
		uint32_t live[16];
		std::memcpy(live, pal, sizeof live);
		std::sort(live, live + 16);
		for (int i = 0; i < 16; ++i)
			for (int k = 0; k < 32; k += 8)
				if (std::abs(int((live[i] >> k) & 255) - int((font_pal[i] >> k) & 255)) > 2) return false;
		return true;
	}
	// Uploads noted from a file asset with an image in the pack (or a palette pairing one): the
	// texels' hash at the note, checked again when a page under it is written.
	// the 256-byte blocks it occupies and the transfer that wrote them: it is current while no later
	// transfer wrote any of them (block_seq).
	// A transfer over one of its blocks (an 8x2 palette shares its block with others) hashes its
	// texels first, while memory still holds them; it stays current while they are unchanged.
	struct Asset {
		AssetNote n;
		bool clut = false;
		bool hashed = false, valid = true;
		bool aligned = false;  // its rectangle is whole blocks: hashed from their bytes
		uint32_t seq = 0, checked = 0, newest = 0;
		uint64_t hash = 0, noted = 0;  // noted: the VBLANK
		uint64_t pstamp = 0;  // R4: the newest page stamp under it when it was last known valid
		std::vector<uint32_t> blocks;  // sorted
		uint32_t fp[16] = {};  // R6b: 16 of its texels when hashed (asset_fp)
	};
	std::vector<Asset> assets;
	uint64_t assets_gen = 1;
	// R7b: the texture assets' indices in `assets` by (PSM, buffer width), in their order (a
	// candidate list looks only at the assets of its window's format), made again when the list
	// changes.
	uint64_t assets_list_gen = 1, fmt_index_gen = 0;
	std::unordered_map<uint32_t, std::vector<uint32_t>> fmt_index;
	const std::vector<uint32_t>& assets_of(uint32_t psm_, uint32_t bw) {
		if (fmt_index_gen != assets_list_gen) {
			for (auto& [k, v] : fmt_index) v.clear();
			for (size_t i = 0; i < assets.size(); ++i)
				if (!assets[i].clut) fmt_index[assets[i].n.dpsm << 8 | assets[i].n.dbw].push_back(uint32_t(i));
			fmt_index_gen = assets_list_gen;
		}
		return fmt_index[psm_ << 8 | bw];
	}
	// Per block: the last host->local transfer that wrote it, and how many remembered assets
	// cover it (a transfer over one makes the candidates be looked up again).
	std::vector<uint32_t> block_seq = std::vector<uint32_t>(LocalMemory::kBlocks, 0);
	std::vector<uint16_t> block_assets = std::vector<uint16_t>(LocalMemory::kBlocks, 0);
	uint32_t xfer_seq = 0;
	std::vector<uint32_t> blk_tmp;
	// R4: the blocks the last transfer stamped and their sequences before it: a transfer that wrote
	// only the bytes memory held (LocalMemory's `unchanged`) gives them back, so the assets over it
	// are not hashed again.
	std::vector<std::pair<uint32_t, uint32_t>> blk_prev;
	uint32_t blk_prev_seq = 0;
	uint64_t blk_prev_unchanged = 0;
	// The images a texture window's assets have in the pack (texel rectangles of the window).
	struct ImgTex;
	struct Cand {
		float x0, y0, x1, y1;
		const std::string* file;
		bool two_d;
		uint64_t asset;  // its texture asset: file << 32 | offset
		// R7b: its image's GPU texture once found (valid while imgs_gen is img_gen): no map lookup
		// per primitive.
		mutable ImgTex* img = nullptr;
		mutable uint64_t img_gen = 0;
	};
	struct CandList {
		uint64_t stamp = 0, gen = 0;
		std::vector<Cand> c;
	};
	std::unordered_map<uint64_t, CandList> cands;
	// R7b: the list candidates() returned last (a strip's triangles ask for the same window).
	uint64_t cand_memo_key = ~uint64_t(0);
	CandList* cand_memo = nullptr;
	// R7b: the pack's images of an asset with a palette asset (no name made and looked up per
	// candidate list): by (texture asset, palette asset or ~0).
	struct StemKey {
		uint64_t a, p;
		bool operator==(const StemKey& o) const { return a == o.a && p == o.p; }
	};
	struct StemHash {
		size_t operator()(const StemKey& k) const { return size_t(k.a * 0x9e3779b97f4a7c15ull ^ (k.p + 0x632be59bd9b4e019ull) * 0xff51afd7ed558ccdull); }
	};
	struct StemInfo {
		const std::vector<PackPiece>* pcs = nullptr;
		bool two_d = false;
	};
	std::unordered_map<StemKey, StemInfo, StemHash> stems;
	// Images on the GPU by pack file (RGBA8, sampled by the hardware).
	struct ImgTex {
		int tex = 0;
		uint64_t used = 0;
		size_t bytes = 0;
	};
	std::unordered_map<const std::string*, ImgTex> imgs;
	uint64_t imgs_gen = 1;  // R7b: bumped when an image leaves imgs (Cand::img)
	struct ImgReq {
		const std::string* file = nullptr;  // the image last asked for (not on the GPU yet)
		uint64_t vsync = 0;
	};
	std::unordered_map<uint64_t, ImgReq> img_req;  // by texture asset
	std::unordered_set<const std::string*> seen_2d;  // the 2D images requested so far (pack file names)
	size_t img_bytes = 0;
	size_t frame_upload = 0;
	double frame_asset_ms = 0, frame_wait_ms = 0, frame_tex_ms = 0, frame_note_ms = 0;
	uint64_t frame_hashes = 0;
	// The pending batch's replacement slots.
	int rep_tex[kMaxReps] = {};
	RepRect rep_rect[kMaxReps] = {};
	uint32_t nrep = 0;

	// RT_RENDER_DRAWLOG=FILE@V (debugging): every draw of rt_render's VBLANK V (counted from 0) with
	// its targets (by FBP), state and vertex count, to compare a game run with an offline replay.
	FILE* dlog = nullptr;
	uint64_t dlog_at = ~uint64_t(0);
	bool dlog_checked = false;
	void drawlog(const DrawCall& d, int color, int depth) {
		if (!dlog_checked) {
			dlog_checked = true;
			if (const char* e = std::getenv("RT_RENDER_DRAWLOG")) {
				const std::string v = e;
				const size_t at = v.rfind('@');
				if (at != std::string::npos) {
					dlog = std::fopen(v.substr(0, at).c_str(), "w");
					dlog_at = std::strtoull(v.c_str() + at + 1, nullptr, 0);
				}
			}
		}
		if (!dlog || vsyncs != dlog_at) return;
		uint32_t cf = 0, zf = 0;
		for (const Target& t : targets) {
			if (t.tex == color) cf = t.bp / 32;
			if (t.tex == depth) zf = t.bp / 32;
		}
		const DrawU& u = d.u;
		std::fprintf(dlog,
		             "draw fbp 0x%x zbp 0x%x%s src %d kind %u flags 0x%x tfx %u fpsm %u atst %u aref 0x%x afail %u ztst %u "
		             "blend %u%u%u%u fix 0x%x fbmsk 0x%x wrap %u,%u tw %u th %u rect %u,%u %ux%u scissor %d,%d %dx%d nv %u skin %d\n",
		             cf, zf, depth == color ? "" : (zf ? "" : " (scratch)"), d.src ? 1 : 0, u.tex_kind, u.flags, u.tfx, u.fpsm, u.atst,
		             u.aref, u.afail, u.ztst, u.ba, u.bb, u.bc, u.bd, u.bfix, u.fbmsk, u.wms, u.wmt, u.tw, u.th, u.rx, u.ry, u.rw,
		             u.rh, d.scissor.x, d.scissor.y, d.scissor.w, d.scissor.h, d.nv, d.skin ? 1 : 0);
		if (std::getenv("RT_RENDER_DRAWLOG_IDS")) {
			// (draw-cost study: the texture ids, the palette's hash, the replacements and the vertices' box in target pixels)
			uint64_t ph = 0;
			if (d.palette) {
				ph = 0xcbf29ce484222325ull;
				for (int i = 0; i < 256; ++i) ph = (ph ^ d.palette[i]) * 0x100000001b3ull;
			}
			float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
			auto box = [&](float x, float y) {
				x0 = std::min(x0, x);
				y0 = std::min(y0, y);
				x1 = std::max(x1, x);
				y1 = std::max(y1, y);
			};
			if (d.raw)
				for (uint32_t i = 0; i < d.nraw; ++i)
					for (int k = 0; k < (d.raw[i].sprite ? 2 : 3); ++k)
						box(float(d.raw[i].v[k].x) / 16.0f * d.raw_sx, float(d.raw[i].v[k].y + d.raw[i].yoff16) / 16.0f * d.raw_sy);
			if (d.fv)
				for (uint32_t i = 0; i < d.nv; ++i) box(d.fv[i].x, d.fv[i].y);
			if (d.v)
				for (uint32_t i = 0; i < d.nv; ++i) box(d.v[i].x, d.v[i].y);
			int nr = 0;
			for (int i = 0; i < kMaxReps; ++i) nr += d.rep_tex[i] ? 1 : 0;
			std::fprintf(dlog, "  ids src %d rgba %d pal %016llx reps %d rep0 %d box %.1f %.1f %.1f %.1f\n", d.src, d.rgba,
			             (unsigned long long)ph, nr, d.rep_tex[0], x0, y0, x1, y1);
		}
	}

	void refuse(const char* reason, uint64_t n = 1) {
		R.refusals_[R.scene_][reason] += n;
		if (std::getenv("RT_RENDER_DEBUG"))
			std::fprintf(stderr, "render refusal %s scene 0x%05x vsync %llu\n", reason, R.scene_, (unsigned long long)vsyncs);
	}

	// ---------------------------------------------------------------------------------------
	// Batches.

	void flush() {
		if (!have_batch) return;
		have_batch = false;
		if (verts.empty() && fverts.empty() && rprims.empty()) {
			nrep = 0;
			return;
		}
		DrawCall d;
		d.color = cur.color;
		d.depth = cur.depth;
		d.src = cur.src;
		d.scissor = cur.scissor;
		d.u = cur.u;
		d.palette = cur.u.tex_kind == DrawU::kIndex ? palette : nullptr;
		d.rgba = cur_rgba;
		if (!rprims.empty()) {
			d.raw = rprims.data();
			d.nraw = uint32_t(rprims.size());
			d.nv = raw_nv;
			d.expand = &expand_prims;
			d.raw_sx = R.opt_.scale_x;
			d.raw_sy = R.opt_.scale_y;
		} else if (!fverts.empty()) {
			d.fv = fverts.data();
			d.nv = uint32_t(fverts.size());
		} else {
			d.v = verts.data();
			d.nv = uint32_t(verts.size());
			d.tris = tris.data();
		}
		for (uint32_t i = 0; i < nrep; ++i) {
			d.rep_tex[i] = rep_tex[i];
			d.rep_rect[i] = rep_rect[i];
		}
		if (nrep) d.u.flags |= DrawU::kRep;
		nrep = 0;
		drawlog(d, cur.color, cur.depth);
		const size_t nverts = verts.size() + fverts.size() + raw_nv;
		if (!rprims.empty()) R.backend_->draw_raw(d, rprims);
		else if (!fverts.empty()) R.backend_->draw_fv(d, fverts);
		else R.backend_->draw(d);
		if (d.src != feedback_tex || !feedback_tex) ++draw_gen;
		++R.stats_.draws;
		R.stats_.vertices += nverts;
		verts.clear();
		tris.clear();
		fverts.clear();
		rprims.clear();
		raw_nv = 0;
	}

	// ---------------------------------------------------------------------------------------
	// Targets.

	void target_pixels(const Target& t, uint32_t* tw, uint32_t* th) const {
		*tw = std::max(1u, uint32_t(std::lround(double(t.w) * R.opt_.scale_x)));
		*th = std::max(1u, uint32_t(std::lround(double(t.h) * R.opt_.scale_y)));
	}

	// The picture of rows [0, h) of a buffer from the shadow memory, at the target scale
	// (nearest): RGBA8 for colour, the integer Z for depth.
	void memory_image(uint32_t bp, uint32_t bw, uint32_t fam, uint32_t w, uint32_t h, uint32_t tw, uint32_t th,
	                  std::vector<uint32_t>& out) {
		decode_buf.resize(size_t(w) * h);
		const uint32_t rp = fam == psm::kCt32 ? psm::kCt32 : fam;  // CT24 targets read as CT32 (the top byte too)
		R.mem_.decode(rp, bp, bw, 0, 0, int(w), int(h), decode_buf.data(), nullptr);
		if (fam == psm::kCt16 || fam == psm::kCt16s)
			for (uint32_t& c : decode_buf) c = gm::from16(c);
		out.resize(size_t(tw) * th);
		// (GS thread load: the source column of each x once, and a row that repeats the
		// one above it copied; the same picture. A division per pixel here, for a target made every
		// VBLANK on stage 0x16, was 12% of its GS thread.)
		mi_cols.resize(tw);
		for (uint32_t x = 0; x < tw; ++x) mi_cols[x] = std::min(w - 1, uint32_t(double(x) / R.opt_.scale_x));
		uint32_t prev = ~0u;
		for (uint32_t y = 0; y < th; ++y) {
			const uint32_t sy = std::min(h - 1, uint32_t(double(y) / R.opt_.scale_y));
			uint32_t* dst = out.data() + size_t(y) * tw;
			if (sy == prev) {
				std::memcpy(dst, dst - tw, size_t(tw) * sizeof(uint32_t));
				continue;
			}
			prev = sy;
			const uint32_t* src = decode_buf.data() + size_t(sy) * w;
			for (uint32_t x = 0; x < tw; ++x) dst[x] = src[mi_cols[x]];
		}
	}
	std::vector<uint32_t> mi_cols;  // memory_image's source columns
	std::vector<uint32_t> target_img;  // get_target's picture from memory (kept: a target made every VBLANK on stage 0x16)

	void drop_target(size_t i, const char* why = "") {
		if (std::getenv("RT_RENDER_DEBUG"))
			std::fprintf(stderr, "render target drop bp 0x%x bw %u psm 0x%x h %u (%s)\n", targets[i].bp, targets[i].bw,
			             targets[i].fam, targets[i].h, why);
		flush();
		movie.forget(targets[i].tex);
		R.backend_->release_texture(targets[i].tex);
		targets.erase(targets.begin() + long(i));
		++R.stats_.targets_dropped;
	}

	// R4: target i keeps its first `h` rows (a new texture with the old one's top rows).
	void trim_target(size_t i, uint32_t h) {
		flush();
		Target& t = targets[i];
		if (std::getenv("RT_RENDER_DEBUG"))
			std::fprintf(stderr, "render target trim bp 0x%x bw %u psm 0x%x h %u -> %u (used %u)\n", t.bp, t.bw, t.fam, t.h, h, t.used);
		// (the texture stays: only the target's extent in memory shrinks)
		t.h = h;
		target_pixels(t, &t.tw, &t.th);
		t.used = std::min(t.used, h);
		++R.stats_.target_trims;
	}

	// R4: target x's texture at least aw x ah (a new texture with the old one's contents).
	void fit_alloc(Target& x, uint32_t aw, uint32_t ah) {
		if (x.aw >= aw && x.ah >= ah) return;
		flush();
		aw = std::max(aw, x.aw);
		ah = std::max(ah, x.ah);
		const int tex = R.backend_->create_texture(aw, ah, is_depth(x.fam) ? TexFmt::R32U : TexFmt::RGBA8U, true, nullptr, 0);
		R.backend_->copy_texture(tex, x.tex, Rect{0, 0, int(x.aw), int(x.ah)}, 0, 0);
		movie.forget(x.tex);
		R.backend_->release_texture(x.tex);
		x.tex = tex;
		x.aw = aw;
		x.ah = ah;
		++R.stats_.target_fits;
	}

	// Targets whose blocks meet [lo, hi), except `keep`.
	void drop_overlapping(uint32_t lo, uint32_t hi, int keep) {
		for (size_t i = targets.size(); i-- > 0;) {
			const Target& t = targets[i];
			if (t.tex == keep) continue;
			if (t.bp < hi && lo < t.bp + t.blocks()) drop_target(i, "overlap");
		}
	}

	Target* find_target(uint32_t bp, uint32_t bw, uint32_t fam, uint32_t* yoff) {
		for (Target& t : targets) {
			if (t.fam != fam || t.bw != bw || bp < t.bp || bp >= t.bp + t.blocks()) continue;
			const uint32_t row = bw * 32;
			if ((bp - t.bp) % row != 0) continue;
			*yoff = (bp - t.bp) / row * page_rows(fam);
			return &t;
		}
		return nullptr;
	}

	// The rows a target at `bp` may have before the next live target above it in memory (2048 at
	// most), so growing never runs into another buffer (TTT: FB0 ends where 0x8c begins).
	uint32_t room(uint32_t bp, uint32_t bw, uint32_t fam, int self) const {
		uint32_t lim = 0x4000;  // blocks in 4 MiB
		for (const Target& o : targets)
			if (o.tex != self && o.bp > bp && !mergeable(o, bp, bw, fam)) lim = std::min(lim, o.bp);
		const uint32_t row = bw * 32;
		return std::clamp((lim - bp) / row * page_rows(fam), page_rows(fam), 2048u);
	}

	// R4: a target further on in the same buffer (same layout and width, starting on a row of
	// pages): TTT's 224-line second buffer at FBP 0x46 is rows 224-447 of FB0. A target growing over
	// it takes its picture (absorb) instead of stopping there or dropping it.
	static bool mergeable(const Target& o, uint32_t bp, uint32_t bw, uint32_t fam) {
		return o.fam == fam && o.bw == bw && o.bp > bp && (o.bp - bp) % (bw * 32) == 0;
	}
	void absorb(const Target& n) {
		for (size_t i = targets.size(); i-- > 0;) {
			const Target& o = targets[i];
			if (o.tex == n.tex || !mergeable(o, n.bp, n.bw, n.fam) || o.bp >= n.bp + n.blocks()) continue;
			const uint32_t row = (o.bp - n.bp) / (n.bw * 32) * page_rows(n.fam);
			const int y = int(std::lround(double(row) * R.opt_.scale_y));
			const int h = std::min(int(o.th), int(n.ah) - y);
			if (h > 0) R.backend_->copy_texture(n.tex, o.tex, Rect{0, 0, int(std::min(o.tw, n.aw)), h}, 0, y);
			if (std::getenv("RT_RENDER_DEBUG"))
				std::fprintf(stderr, "render target absorbed bp 0x%x into 0x%x at row %u\n", o.bp, n.bp, row);
			drop_target(i, "absorbed");
		}
	}

	static uint32_t round_rows(uint32_t rows, uint32_t fam) {
		const uint32_t ph = page_rows(fam);
		return (rows + ph - 1) / ph * ph;
	}

	// The target of (bp, bw, fam) with at least `rows` rows below `bp` (in whole pages, as far as
	// memory allows before the next target); created from the shadow memory or grown as needed
	// (targets of another layout over its blocks are dropped).
	Target* get_target(uint32_t bp, uint32_t bw, uint32_t fam, uint32_t rows, uint32_t* yoff, bool force = false) {
		if (bw == 0) return nullptr;
		rows = std::clamp(rows, 1u, 2048u);
		if (Target* t = find_target(bp, bw, fam, yoff)) {
			if (*yoff + rows <= t->h) return t;
			const uint32_t want = std::min(round_rows(*yoff + rows, fam), force ? 2048u : room(t->bp, bw, fam, t->tex));
			if (want <= t->h) return t;  // (clamped: the draw's rows past the target are not drawn)
			// Grow: a new texture from the memory, the old picture copied over its rows.
			flush();
			Target n = *t;
			n.h = want;
			if (std::getenv("RT_RENDER_DEBUG"))
				std::fprintf(stderr, "render target grow bp 0x%x bw %u psm 0x%x h %u -> %u\n", n.bp, n.bw, n.fam, t->h, n.h);
			uint32_t tw, th;
			target_pixels(n, &tw, &th);
			std::vector<uint32_t>& img = target_img;
			memory_image(n.bp, n.bw, n.fam, n.w, n.h, tw, th, img);
			n.aw = std::max(tw, t->aw);
			n.ah = std::max(th, t->ah);
			if (n.aw == tw && n.ah == th) {
				n.tex = R.backend_->create_texture(tw, th, is_depth(fam) ? TexFmt::R32U : TexFmt::RGBA8U, true, img.data(),
				                                   size_t(tw) * 4);
			} else {
				n.tex = R.backend_->create_texture(n.aw, n.ah, is_depth(fam) ? TexFmt::R32U : TexFmt::RGBA8U, true, nullptr, 0);
				R.backend_->update_texture(n.tex, Rect{0, 0, int(tw), int(th)}, img.data(), size_t(tw) * 4);
			}
			n.tw = tw;
			n.th = th;
			R.backend_->copy_texture(n.tex, t->tex, Rect{0, 0, int(t->tw), int(std::min(t->th, th))}, 0, 0);
			const int old = t->tex;
			absorb(n);
			{
				size_t ti = 0;  // (the vector may have shifted)
				while (targets[ti].tex != old) ++ti;
				movie.forget(old);
				R.backend_->release_texture(old);
				targets[ti] = n;
			}
			drop_overlapping(n.bp, n.bp + n.blocks(), n.tex);
			t = find_target(bp, bw, fam, yoff);
			++R.stats_.target_grows;
			return t;
		}
		flush();
		Target n;
		n.bp = bp;
		n.bw = bw;
		n.fam = fam;
		n.w = bw * 64;
		*yoff = 0;
		// Another layout's target over this buffer's first page is replaced; one further on
		// limits the height.
		for (size_t i = targets.size(); i-- > 0;)
			if (targets[i].bp <= bp && bp < targets[i].bp + targets[i].blocks()) drop_target(i, "replaced");
		n.h = std::min(round_rows(rows, fam), force ? 2048u : room(bp, bw, fam, 0));
		if (std::getenv("RT_RENDER_DEBUG"))
			std::fprintf(stderr, "render target new bp 0x%x bw %u psm 0x%x h %u\n", n.bp, n.bw, n.fam, n.h);
		uint32_t tw, th;
		target_pixels(n, &tw, &th);
		std::vector<uint32_t>& img = target_img;
		memory_image(n.bp, n.bw, n.fam, n.w, n.h, tw, th, img);
		n.tex = R.backend_->create_texture(tw, th, is_depth(fam) ? TexFmt::R32U : TexFmt::RGBA8U, true, img.data(),
		                                   size_t(tw) * 4);
		n.tw = n.aw = tw;
		n.th = n.ah = th;
		absorb(n);
		targets.push_back(n);
		++R.stats_.targets;
		return &targets.back();
	}

	int scratch_depth_for(uint32_t tw, uint32_t th) {
		const uint64_t k = (uint64_t(tw) << 32) | th;
		auto it = scratch_depth.find(k);
		if (it != scratch_depth.end()) return it->second;
		const int id = R.backend_->create_scratch_depth(tw, th);
		scratch_depth[k] = id;
		return id;
	}

	// A finished host->local transfer: targets it overlaps take its pixels (same layout) or are
	// dropped (another layout); the UI page's H formats in a CT24 target's unused top byte are
	// neither (CT24 draws never read or write it).
	void apply_transfer() {
		if (!xfer_pending) return;
		xfer_pending = false;
		if (pack && blk_prev_seq == xfer_seq && R.mem_.stats().unchanged > blk_prev_unchanged) {
			for (const auto& [b, q] : blk_prev)
				if (block_seq[b] == blk_prev_seq) block_seq[b] = q;
			blk_prev.clear();
		}
		const bool hi = xfer_dpsm == psm::kT8h || xfer_dpsm == psm::kT4hl || xfer_dpsm == psm::kT4hh;
		const uint32_t lo_b = xfer_range.lo / 256, hi_b = (xfer_range.hi + 255) / 256;
		for (size_t i = targets.size(); i-- > 0;) {
			Target& t = targets[i];
			if (!(t.bp < hi_b && lo_b < t.bp + t.blocks())) continue;
			if (hi && t.fam == psm::kCt32 && !is_depth(t.fam)) continue;
			if (std::getenv("RT_RENDER_DEBUG"))
				std::fprintf(stderr, "render upload dbp 0x%x dbw %u psm 0x%x at %u,%u %ux%u range 0x%x-0x%x over target 0x%x\n",
				             xfer_dbp, xfer_dbw, xfer_dpsm, xfer_x, xfer_y, xfer_w, xfer_h, xfer_range.lo, xfer_range.hi, t.bp);
			uint32_t yoff = 0;
			if (family(xfer_dpsm) == t.fam && xfer_dbw == t.bw && xfer_dbp >= t.bp && (xfer_dbp - t.bp) % (t.bw * 32) == 0) {
				yoff = (xfer_dbp - t.bp) / (t.bw * 32) * page_rows(t.fam);
				const uint32_t x0 = std::min(xfer_x, t.w), y0 = std::min(xfer_y + yoff, t.h);
				const uint32_t x1 = std::min(xfer_x + xfer_w, t.w), y1 = std::min(xfer_y + yoff + xfer_h, t.h);
				if (x1 <= x0 || y1 <= y0) continue;
				flush();
				// The rows of the rectangle from the memory, scaled (nearest).
				const int px0 = int(std::floor(double(x0) * R.opt_.scale_x)), py0 = int(std::floor(double(y0) * R.opt_.scale_y));
				const int px1 = std::min(int(t.tw), int(std::ceil(double(x1) * R.opt_.scale_x)));
				const int py1 = std::min(int(t.th), int(std::ceil(double(y1) * R.opt_.scale_y)));
				if (px1 <= px0 || py1 <= py0) continue;
				const uint32_t rw = x1 - x0, rh = y1 - y0;
				decode_buf.resize(size_t(rw) * rh);
				const uint32_t rp = t.fam == psm::kCt32 ? psm::kCt32 : t.fam;
				R.mem_.decode(rp, t.bp, t.bw, int(x0), int(y0), int(rw), int(rh), decode_buf.data(), nullptr);
				std::vector<uint32_t> img(size_t(px1 - px0) * size_t(py1 - py0));
				for (int y = py0; y < py1; ++y) {
					const uint32_t sy = std::clamp(uint32_t(double(y) / R.opt_.scale_y), y0, y1 - 1) - y0;
					for (int x = px0; x < px1; ++x) {
						const uint32_t sx = std::clamp(uint32_t(double(x) / R.opt_.scale_x), x0, x1 - 1) - x0;
						uint32_t c = decode_buf[size_t(sy) * rw + sx];
						if (t.fam == psm::kCt16 || t.fam == psm::kCt16s) c = gm::from16(c);
						img[size_t(y - py0) * size_t(px1 - px0) + size_t(x - px0)] = c;
					}
				}
				R.backend_->update_texture(t.tex, Rect{px0, py0, px1 - px0, py1 - py0}, img.data(), size_t(px1 - px0) * 4);
				++R.stats_.target_updates;
				++draw_gen;
			} else {
				// R4: an upload in another layout past the rows draws have reached ends the target
				// there (it grew over memory the game uses for textures, as TTT's frame and its Z
				// buffer do when a scene draws more rows than the fight); one over drawn rows drops it.
				const uint32_t rowb = t.bw * 32;
				const uint32_t first = lo_b > t.bp ? (lo_b - t.bp) / rowb : 0;
				const uint32_t keep = first * page_rows(t.fam);
				if (keep > 0 && keep >= t.used && keep < t.h) trim_target(i, keep);
				else drop_target(i, "upload");
			}
		}
	}

	// ---------------------------------------------------------------------------------------
	// Textures.

	// The texture source of a draw: fills u's texture fields and returns the backend texture
	// (0 with a refusal reason in *why).
	int texture(const Ctx& c, DrawU& u, int draw_color, const char** why) {
		last_entry = nullptr;
		const uint64_t t0 = c.tex0, cl = c.clamp;
		const uint32_t tbp = bits(t0, 0, 14), tbw = bits(t0, 14, 6), tpsm = bits(t0, 20, 6);
		const uint32_t tw = 1u << std::min(bits(t0, 26, 4), 10u), th = 1u << std::min(bits(t0, 30, 4), 10u);
		u.tw = tw;
		u.th = th;
		u.tfx = bits(t0, 35, 2);
		if (bits(t0, 34, 1)) u.flags |= DrawU::kTcc;
		u.wms = bits(cl, 0, 2);
		u.wmt = bits(cl, 2, 2);
		u.minu = bits(cl, 4, 10);
		u.maxu = bits(cl, 14, 10);
		u.minv = bits(cl, 24, 10);
		u.maxv = bits(cl, 34, 10);
		if (bits(c.tex1, 5, 1)) u.flags |= DrawU::kBilinear;  // MMAG = LINEAR
		u.ta0 = bits(texa, 0, 8);
		u.ta1 = bits(texa, 32, 8);
		u.aem = bits(texa, 15, 1);
		if (!gm::indexed(tpsm) && !gm::colour_psm(tpsm)) {
			*why = "tex_psm";
			return 0;
		}
		if (bits(c.tex1, 2, 3) != 0) {
			*why = "mipmap";
			return 0;
		}
		if (R.opt_.copy_fbp >= 0 && tbp / 32 == uint32_t(R.opt_.copy_fbp)) {
			*why = "tex_copy";
			return 0;
		}
		const bool hi = tpsm == psm::kT8h || tpsm == psm::kT4hl || tpsm == psm::kT4hh;
		// A texture inside a target (frame-buffer feedback).
		if (!hi) {
			for (Target& t : targets) {
				if (is_depth(t.fam) || tbp < t.bp || tbp >= t.bp + t.blocks()) continue;
				uint32_t yoff = 0;
				if (!gm::colour_psm(tpsm) || family(tpsm) != t.fam || tbw != t.bw || (tbp - t.bp) % (t.bw * 32) != 0) {
					*why = "tex_target_layout";
					return 0;
				}
				yoff = (tbp - t.bp) / (t.bw * 32) * page_rows(t.fam);
				u.tex_kind = tpsm == psm::kCt32 ? DrawU::kTarget32 : tpsm == psm::kCt24 ? DrawU::kTarget24 : DrawU::kTarget16;
				u.rx = 0;
				u.ry = yoff;
				u.rw = t.w;
				u.rh = t.h;
				u.tsx = float(t.tw) / float(t.w);
				u.tsy = float(t.th) / float(t.h);
				++R.stats_.tex_from_target;
				if (t.tex != draw_color) return t.tex;
				// The draw writes the target it reads: sample a copy taken before it, of only the
				// texels the wrap modes let the draw reach (R4: TTT's fighter material that samples FB0
				// is region-clamped), with one texel more for the bilinear filter.
				Rect cr{0, 0, int(t.tw), int(t.th)};
				{
					const int m = (u.flags & DrawU::kBilinear) ? 1 : 0;
					int x0 = 0, x1 = int(t.w), y0 = 0, y1 = int(t.h);
					if (u.wms == 2) {
						x0 = int(std::min(u.minu, u.maxu)) - m;
						x1 = int(std::max(u.minu, u.maxu)) + 1 + m;
					}
					if (u.wmt == 2) {
						y0 = int(std::min(u.minv, u.maxv)) + int(yoff) - m;
						y1 = int(std::max(u.minv, u.maxv)) + 1 + int(yoff) + m;
					}
					x0 = std::max(0, int(std::floor(double(x0) * u.tsx)) - 1);
					y0 = std::max(0, int(std::floor(double(y0) * u.tsy)) - 1);
					x1 = std::min(int(t.tw), int(std::ceil(double(x1) * u.tsx)) + 1);
					y1 = std::min(int(t.th), int(std::ceil(double(y1) * u.tsy)) + 1);
					if (x1 > x0 && y1 > y0) cr = Rect{x0, y0, x1 - x0, y1 - y0};
				}
				static const bool fblog = std::getenv("RT_RENDER_FBLOG") != nullptr;
				if (fblog && R.stats_.feedback_copies < 4000)
					std::fprintf(stderr, "fb v %llu tex0 %llx clamp %llx tex1 %llx frame %llx scissor %llx rect %d,%d %dx%d\n",
					             (unsigned long long)vsyncs, (unsigned long long)t0, (unsigned long long)cl,
					             (unsigned long long)c.tex1, (unsigned long long)c.frame, (unsigned long long)c.scissor, cr.x, cr.y,
					             cr.w, cr.h);
				// R4: above scale 1 a copy taken in the same VBLANK is used again (at 1x each draw
				// sees the ones before it, as the GS does): each copy ends the render pass and moves
				// the whole picture, which at 5.625 costs more than the frame has (TTT's sword effect
				// samples all of FB0 in about 60 runs a VBLANK; what the copy misses is the other
				// fighter's runs drawn between them).
				const bool exact = R.opt_.scale_x == 1.0f && R.opt_.scale_y == 1.0f;
				if (!exact && feedback_tex && fb_src == t.tex && (fb_gen == draw_gen || fb_vsync == vsyncs) && cr.x >= fb_rect.x &&
				    cr.y >= fb_rect.y && cr.x + cr.w <= fb_rect.x + fb_rect.w && cr.y + cr.h <= fb_rect.y + fb_rect.h) {
					++R.stats_.feedback_reused;
					return feedback_tex;
				}
				flush();
				if (!feedback_tex || feedback_w != t.tw || feedback_h != t.th) {
					if (feedback_tex) R.backend_->release_texture(feedback_tex);
					feedback_tex = R.backend_->create_texture(t.tw, t.th, TexFmt::RGBA8U, true, nullptr, 0);
					feedback_w = t.tw;
					feedback_h = t.th;
				}
				R.backend_->copy_texture(feedback_tex, t.tex, cr, cr.x, cr.y);
				++R.stats_.feedback_copies;
				fb_src = t.tex;
				fb_gen = draw_gen;
				fb_vsync = vsyncs;
				fb_rect = cr;
				return feedback_tex;
			}
		}
		// From the shadow memory: the texels the wrap modes can reach.
		auto range = [](uint32_t mode, uint32_t size, uint32_t mn, uint32_t mx, uint32_t& lo, uint32_t& n) {
			switch (mode) {
			case 2: lo = std::min(mn, mx); n = std::max(mn, mx) - lo + 1; break;
			case 3: lo = 0; n = std::max(size, (mn | mx) + 1); break;
			default: lo = 0; n = size; break;
			}
		};
		TexKey k{};
		k.tbp = tbp;
		k.tbw = tbw;
		k.psm = tpsm;
		range(u.wms, tw, u.minu, u.maxu, k.x0, k.w);
		range(u.wmt, th, u.minv, u.maxv, k.y0, k.h);
		k.w = std::min(k.w, 2048u);
		k.h = std::min(k.h, 2048u);
		u.rx = k.x0;
		u.ry = k.y0;
		u.rw = k.w;
		u.rh = k.h;
		u.tex_kind = gm::indexed(tpsm) ? DrawU::kIndex
		             : tpsm == psm::kCt32 ? DrawU::kRaw32
		             : tpsm == psm::kCt24 ? DrawU::kRaw24
		                                  : DrawU::kRaw16;
		auto it = cache.find(k);
		if (it != cache.end()) {
			TexEntry& e = it->second;
			bool ok = true;
			if (e.checked != R.mem_.stamp()) {
				for (uint32_t w = 0; w < LocalMemory::kPages / 64 && ok; ++w) {
					uint64_t m = e.pages[w];
					while (m && ok) {
						const uint32_t b = uint32_t(__builtin_ctzll(m));
						m &= m - 1;
						if (R.mem_.page_stamp(w * 64 + b) > e.stamp) ok = false;
					}
				}
				if (!ok && !e.tiles.empty()) {
					ok = refresh_tiles(e);
				} else if (!ok && raw_hash(e.blocks) == e.raw) {
					// Written again with the same texels.
					ok = true;
					e.stamp = R.mem_.stamp();
					++R.stats_.tex_same;
				}
				e.checked = R.mem_.stamp();
			}
			if (ok) {
				e.used = vsyncs;
				++R.stats_.tex_hits;
				last_entry = &e;
				return e.tex;
			}
			flush();
			release_entry(e);
			cache.erase(it);
		}
		const auto c0 = std::chrono::steady_clock::now();
		TexEntry e;
		decode_buf.resize(size_t(k.w) * k.h);
		{
			std::vector<uint64_t> bl(LocalMemory::kBlocks / 64, 0);
			R.mem_.decode(tpsm, tbp, tbw, int(k.x0), int(k.y0), int(k.w), int(k.h), decode_buf.data(), e.pages, bl.data());
			uint32_t pw = 0, ph = 0;
			gm::page_dims(tpsm, pw, ph);
			e.psm = tpsm;
			e.tbp = tbp;
			e.tbw = tbw;
			e.x0 = k.x0;
			e.y0 = k.y0;
			e.index = u.tex_kind == DrawU::kIndex;
			if (tbp % 32 == 0 && pw && ph && tbw && k.x0 + k.w <= 2048 && k.y0 + k.h <= 2048 && size_t(k.w) * k.h >= 65536) {
				const uint32_t ppr = std::max(1u, tbw * 64 / pw);
				for (uint32_t ty = k.y0 / ph; ty * ph < k.y0 + k.h; ++ty)
					for (uint32_t tx = k.x0 / pw; tx * pw < k.x0 + k.w; ++tx) {
						TexEntry::Tile t;
						t.page = (tbp / 32 + ty * ppr + tx) % LocalMemory::kPages;
						t.x0 = uint16_t(std::max(tx * pw, k.x0) - k.x0);
						t.y0 = uint16_t(std::max(ty * ph, k.y0) - k.y0);
						t.x1 = uint16_t(std::min((tx + 1) * pw, k.x0 + k.w) - k.x0);
						t.y1 = uint16_t(std::min((ty + 1) * ph, k.y0 + k.h) - k.y0);
						t.hash = page_hash(t.page);
						e.tiles.push_back(t);
					}
			} else {
				for (uint32_t w = 0; w < LocalMemory::kBlocks / 64; ++w)
					for (uint64_t m = bl[w]; m; m &= m - 1) e.blocks.push_back(w * 64 + uint32_t(__builtin_ctzll(m)));
				e.raw = raw_hash(e.blocks);
			}
		}
		e.stamp = e.checked = R.mem_.stamp();
		e.used = vsyncs;
		if (u.tex_kind == DrawU::kIndex) {
			upload_buf.resize(decode_buf.size());
			for (size_t i = 0; i < decode_buf.size(); ++i) upload_buf[i] = uint8_t(decode_buf[i]);
			e.tex = R.backend_->create_texture(k.w, k.h, TexFmt::R8U, false, upload_buf.data(), k.w);
			e.bytes = decode_buf.size();
		} else {
			e.tex = R.backend_->create_texture(k.w, k.h, TexFmt::R32U, false, decode_buf.data(), size_t(k.w) * 4);
			e.bytes = decode_buf.size() * 4;
		}
		cache_bytes += e.bytes;
		++R.stats_.tex_decodes;
		R.stats_.tex_bytes += e.bytes;
		for (const AssetNote& n : notes)
			if (n.dbp == tbp && n.dpsm == tpsm) {
				++R.stats_.asset_textures;
				break;
			}
		const double dms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - c0).count();
		R.stats_.tex_ms += dms;
		frame_tex_ms += dms;
		// (R6: tiled windows too, up to 512K texels, their indices refreshed with the tiles: TTT's
		// stage backdrops are 400x256 and 768x384 rectangles of 512x1024 and 1024x1024 windows.)
		if (u.tex_kind == DrawU::kIndex && size_t(k.w) * k.h <= 1024 * 512 &&
		    (R.opt_.scale_x != 1.0f || R.opt_.scale_y != 1.0f)) {
			e.idx = upload_buf;
			e.iw = k.w;
			e.ih = k.h;
		}
		if (static FILE* tl = std::getenv("RT_RENDER_TEXLOG") ? std::fopen(std::getenv("RT_RENDER_TEXLOG"), "w") : nullptr; tl)
			std::fprintf(tl, "%llu decode tbp 0x%x tbw %u psm 0x%x rect %u,%u %ux%u blocks %zu ms %.3f scene 0x%x\n",
			             (unsigned long long)vsyncs, tbp, tbw, tpsm, k.x0, k.y0, k.w, k.h, e.blocks.size(), dms, R.scene_);
		const int id = e.tex;
		last_entry = &cache.emplace(k, std::move(e)).first->second;
		return id;
	}

	uint64_t page_hash(uint32_t page) const {
		return hash_bytes(R.mem_.data() + size_t(page) * LocalMemory::kPageBytes, LocalMemory::kPageBytes, page);
	}

	// A tiled entry whose pages were written: the tiles whose bytes changed are decoded again and
	// uploaded over the texture (after the draws submitted before). True: the entry is current.
	bool refresh_tiles(TexEntry& e) {
		const auto c0 = std::chrono::steady_clock::now();
		size_t changed = 0;
		for (TexEntry::Tile& t : e.tiles) {
			if (R.mem_.page_stamp(t.page) <= e.stamp) continue;
			const uint64_t h = page_hash(t.page);
			if (h == t.hash) continue;
			t.hash = h;
			if (!changed) flush();
			++changed;
			const uint32_t w = t.x1 - t.x0, hh = t.y1 - t.y0;
			decode_buf.resize(size_t(w) * hh);
			R.mem_.decode(e.psm, e.tbp, e.tbw, int(e.x0 + t.x0), int(e.y0 + t.y0), int(w), int(hh), decode_buf.data(), nullptr);
			if (e.index) {
				upload_buf.resize(decode_buf.size());
				for (size_t i = 0; i < decode_buf.size(); ++i) upload_buf[i] = uint8_t(decode_buf[i]);
				R.backend_->update_texture(e.tex, Rect{int(t.x0), int(t.y0), int(w), int(hh)}, upload_buf.data(), w);
				if (!e.idx.empty()) {  // R6: the indices kept for the colour textures (kRgba), which go
					for (uint32_t y = 0; y < hh; ++y)
						std::memcpy(&e.idx[size_t(t.y0 + y) * e.iw + t.x0], &upload_buf[size_t(y) * w], w);
					for (auto& [key, v] : e.rgba) {
						R.backend_->release_texture(v.tex);
						cache_bytes -= v.bytes;
					}
					e.rgba.clear();
				}
			} else {
				R.backend_->update_texture(e.tex, Rect{int(t.x0), int(t.y0), int(w), int(hh)}, decode_buf.data(), size_t(w) * 4);
			}
		}
		e.stamp = R.mem_.stamp();
		if (changed) {
			++R.stats_.tex_tile_updates;
			R.stats_.tex_tiles += changed;
		} else {
			++R.stats_.tex_same;
		}
		const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - c0).count();
		R.stats_.tex_ms += ms;
		frame_tex_ms += ms;
		return true;
	}

	uint64_t raw_hash(const std::vector<uint32_t>& blocks) const {
		uint64_t h = 0x84222325cbf29ce4ull;
		const uint8_t* m = R.mem_.data();
		for (uint32_t b : blocks) h = hash_bytes(m + size_t(b) * LocalMemory::kBlockBytes, LocalMemory::kBlockBytes, h ^ b);
		return h;
	}

	// The palette of an indexed draw from the CLUT buffer (as SoftGs::texel reads it).
	void resolve_palette(uint64_t t0, const DrawU& u, uint32_t* pal) const {
		const uint32_t tpsm = bits(t0, 20, 6), cpsm = bits(t0, 51, 4), csa = bits(t0, 56, 5);
		const bool n256 = tpsm == psm::kT8 || tpsm == psm::kT8h;
		const uint32_t n = n256 ? 256 : 16;
		const uint64_t tx = uint64_t(u.ta0) | (uint64_t(u.aem) << 15) | (uint64_t(u.ta1) << 32);
		for (uint32_t i = 0; i < n; ++i) {
			if (cpsm == psm::kCt32 || cpsm == psm::kCt24) {
				const uint32_t e = (n256 ? i : ((csa & 15) * 16 + i)) & 255;
				pal[i] = uint32_t(clut[e]) | uint32_t(clut[e + 256]) << 16;
			} else {
				const uint32_t e = n256 ? i : (csa * 16 + i);
				pal[i] = gm::expand16(clut[e & 511], tx);
			}
		}
		for (uint32_t i = n; i < 256; ++i) pal[i] = 0;
	}

	void evict() {
		if (cache_bytes < (size_t(512) << 20)) return;
		flush();
		for (auto it = cache.begin(); it != cache.end();) {
			if (vsyncs - it->second.used > 30) {
				release_entry(it->second);
				++R.stats_.tex_evictions;
				it = cache.erase(it);
			} else {
				++it;
			}
		}
	}

	// ---------------------------------------------------------------------------------------
	// Replacements by asset (R2): an upload noted from a file asset with an
	// image in the pack is remembered with its texels' hash; a draw samples the image of the
	// asset its UV rectangle lies in, with the palette asset at CBP, mapped into the asset's
	// rectangle of the texture window (no composing into pages). The reference build's asset map
	// (runtime/limbs/gs-pin/src/asset_map.cpp) finds assets and palettes the same way.

	// R6b: 16 texels spread over an asset's rectangle, taken with its hash: a check whose texels
	// differ from them needs no hash (TTT uploads the other fighter's textures over a fighter's
	// between passes, and each check decoded and hashed the whole rectangle to find it changed).
	void asset_fp(const Asset& a, uint32_t out[16]) const {
		const AssetNote& n = a.n;
		for (uint32_t k = 0; k < 16; ++k) {
			const uint32_t x = n.dsax + (n.w - 1) * (k & 3) / 3, y = n.dsay + (n.h - 1) * (k >> 2) / 3;
			out[k] = R.mem_.read_pixel(n.dpsm, n.dbp, n.dbw, int(x & 2047), int(y & 2047));
		}
	}
	bool asset_fp_same(const Asset& a) const {
		uint32_t now[16];
		asset_fp(a, now);
		return std::memcmp(now, a.fp, sizeof now) == 0;
	}

	uint64_t asset_hash(const Asset& a) {
		if (a.aligned) {
			uint64_t h = 0x9e3779b97f4a7c15ull;
			for (uint32_t b : a.blocks) h = hash_bytes(R.mem_.data() + size_t(b) * LocalMemory::kBlockBytes, LocalMemory::kBlockBytes, h);
			return h;
		}
		const AssetNote& n = a.n;
		decode_buf.resize(size_t(n.w) * n.h);
		R.mem_.decode(n.dpsm, n.dbp, n.dbw, int(n.dsax), int(n.dsay), int(n.w), int(n.h), decode_buf.data(), nullptr);
		return hash_bytes(reinterpret_cast<const uint8_t*>(decode_buf.data()), decode_buf.size() * 4, 0x9e3779b97f4a7c15ull);
	}

	// The 256-byte blocks a rectangle of a buffer occupies (one address per block of the page
	// layout: CT32 and the H modes 8x8, CT16 16x8, T8 16x16, T4 32x16 pixels).
	static void rect_blocks(uint32_t p, uint32_t bp, uint32_t bw, uint32_t x0, uint32_t y0, uint32_t w, uint32_t h,
	                        std::vector<uint32_t>& out) {
		out.clear();
		uint32_t pw = 0, ph = 0;
		gm::page_dims(p, pw, ph);
		const uint32_t bpp = gm::bpp_of(p);
		if (!pw || !ph || !bpp || !bw || !w || !h) return;
		const bool hi = p == psm::kT8h || p == psm::kT4hl || p == psm::kT4hh;
		const uint32_t cw = pw == 2 * ph ? pw / 8 : pw / 4, ch = pw == 2 * ph ? ph / 4 : ph / 8;
		const uint32_t shift = bpp >= 24 || hi ? 2 : bpp == 16 ? 1 : 0;
		const rt::gs::swz::Swizzle* z = gm::swizzle_of(p);
		for (uint32_t y = y0 / ch * ch; y < y0 + h; y += ch)
			for (uint32_t x = x0 / cw * cw; x < x0 + w; x += cw) {
				uint32_t a = 0;
				if (!gm::address(z, p, int(std::max(x, x0) & 2047), int(std::max(y, y0) & 2047), bp, bw, &a)) continue;
				const size_t byte = (bpp == 4 && !hi ? (size_t(a) >> 1) : (size_t(a) << shift)) % LocalMemory::kBytes;
				out.push_back(uint32_t(byte / LocalMemory::kBlockBytes));
			}
	}

	// A host->local transfer begins: its blocks are written by transfer number ++xfer_seq.
	void stamp_transfer(uint32_t dbp, uint32_t dbw, uint32_t dpsm, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
		if (!pack) return;
		const auto t0 = std::chrono::steady_clock::now();
		++xfer_seq;
		rect_blocks(dpsm, dbp, dbw, x, y, w, h, blk_tmp);
		bool hit = false;
		for (uint32_t b : blk_tmp) hit = hit || block_assets[b] != 0;
		if (hit) {
			// The assets under it not hashed yet are hashed now, before their texels change.
			std::sort(blk_tmp.begin(), blk_tmp.end());
			const uint32_t tmin = blk_tmp.front(), tmax = blk_tmp.back();
			for (Asset& a : assets) {
				if (a.hashed || a.blocks.empty() || a.blocks.back() < tmin || a.blocks.front() > tmax) continue;
				// (an upload over all of it replaces it: no hash; TTT sends a fighter's textures again
				// for every pass)
				if (a.n.dpsm == dpsm && a.n.dbp == dbp && a.n.dbw == dbw && a.n.dsax >= x && a.n.dsay >= y &&
				    a.n.dsax + a.n.w <= x + w && a.n.dsay + a.n.h <= y + h)
					continue;
				bool meets = false;
				for (uint32_t b : a.blocks)
					if (block_assets[b] && std::binary_search(blk_tmp.begin(), blk_tmp.end(), b)) {
						meets = true;
						break;
					}
				if (!meets) continue;
				a.hash = asset_hash(a);
				asset_fp(a, a.fp);
				a.hashed = true;
				++frame_hashes;
				if (static FILE* hl = std::getenv("RT_RENDER_ASSETLOG") ? std::fopen((std::string(std::getenv("RT_RENDER_ASSETLOG")) + ".hash").c_str(), "w") : nullptr; hl)
					std::fprintf(hl, "%llu hash f%d-%x %ux%u psm 0x%x dbp 0x%x by xfer dbp 0x%x psm 0x%x %u,%u %ux%u\n",
					             (unsigned long long)vsyncs, a.n.file, a.n.offset, a.n.w, a.n.h, a.n.dpsm, a.n.dbp, dbp, dpsm, x, y, w, h);
			}
			++assets_gen;
		}
		blk_prev.clear();
		for (uint32_t b : blk_tmp) {
			blk_prev.emplace_back(b, block_seq[b]);
			block_seq[b] = xfer_seq;
		}
		blk_prev_seq = xfer_seq;
		blk_prev_unchanged = R.mem_.stats().unchanged;
		frame_asset_ms += ms_since(t0);
		frame_note_ms += ms_since(t0);
		R.stats_.asset_note_ms += ms_since(t0);
	}

	void note_asset(const AssetNote& n) {
		if (!pack || n.w == 0 || n.h == 0 || n.file < 0) return;
		const auto t0 = std::chrono::steady_clock::now();
		// R4: the same asset uploaded again to the same place (TTT sends each fighter's textures and
		// palettes again for every pass): the record stays, fresh, and the candidate lists with it.
		for (size_t i = assets.size(); i-- > 0;) {
			Asset& o = assets[i];
			if (o.n.dpsm != n.dpsm || o.n.dbp != n.dbp || o.n.dbw != n.dbw || o.n.dsax != n.dsax || o.n.dsay != n.dsay ||
			    o.n.w != n.w || o.n.h != n.h)
				continue;
			if (o.n.file == n.file && o.n.offset == n.offset) {
				o.seq = xfer_seq;
				o.noted = vsyncs;
				o.checked = 0;
				o.hashed = false;
				if (!o.valid) {
					o.valid = true;
					++assets_gen;
				}
				const double ms = ms_since(t0);
				frame_asset_ms += ms;
				frame_note_ms += ms;
				R.stats_.asset_note_ms += ms;
				return;
			}
			break;  // (another asset in the same rectangle: below, as before)
		}
		// The same rectangle again, or one inside this one in the same buffer: the old one is gone.
		auto gone = [&](const Asset& o) {
			return o.n.dpsm == n.dpsm && o.n.dbp == n.dbp && o.n.dbw == n.dbw && o.n.dsax >= n.dsax && o.n.dsay >= n.dsay &&
			       o.n.dsax + o.n.w <= n.dsax + n.w && o.n.dsay + o.n.h <= n.dsay + n.h;
		};
		bool changed = false;
		for (size_t i = assets.size(); i-- > 0;)
			if (gone(assets[i])) {
				forget(i);
				changed = true;
			}
		const bool pal = is_clut(n);
		if (pal ? pack->has_palette(n.file, n.offset) : pack->has_asset(n.file, n.offset)) {
			Asset a;
			a.n = n;
			a.clut = pal;
			a.seq = xfer_seq;  // (its upload: the note follows its data)
			a.noted = vsyncs;
			{
				uint32_t pw = 0, ph = 0;
				gm::page_dims(n.dpsm, pw, ph);
				const uint32_t cw = pw == 2 * ph ? pw / 8 : pw / 4, ch = pw == 2 * ph ? ph / 4 : ph / 8;
				// (the H modes share their words with the others and the frame: hashed by their texels)
				const bool hi = n.dpsm == psm::kT8h || n.dpsm == psm::kT4hl || n.dpsm == psm::kT4hh;
				a.aligned = !hi && cw && ch && n.dsax % cw == 0 && n.dsay % ch == 0 && n.w % cw == 0 && n.h % ch == 0;
			}
			rect_blocks(n.dpsm, n.dbp, n.dbw, n.dsax, n.dsay, n.w, n.h, a.blocks);
			std::sort(a.blocks.begin(), a.blocks.end());
			a.blocks.erase(std::unique(a.blocks.begin(), a.blocks.end()), a.blocks.end());
			for (uint32_t b : a.blocks) ++block_assets[b];
			assets.push_back(std::move(a));
			++assets_list_gen;
			if (assets.size() > 4096) forget(0);
			changed = true;
			++R.stats_.assets;
			if (!pal) pack->prefetch_asset(n.file, n.offset);
		}
		if (changed) ++assets_gen;
		frame_asset_ms += ms_since(t0);
		frame_note_ms += ms_since(t0);
		R.stats_.asset_note_ms += ms_since(t0);
	}

	void forget(size_t i) {
		for (uint32_t b : assets[i].blocks) --block_assets[b];
		assets.erase(assets.begin() + long(i));
		++assets_list_gen;
	}

	// Whether an asset still holds the texels it was uploaded with: no later transfer wrote any of
	// its blocks.
	bool asset_ok(Asset& a) {
		if (a.checked == xfer_seq) return a.valid;
		a.checked = xfer_seq;
		uint32_t newest = 0;  // the last transfer over its blocks: checked again only when it changes
		for (uint32_t b : a.blocks) newest = std::max(newest, block_seq[b]);
		if (newest == a.newest) return a.valid;
		a.newest = newest;
		// R4: its pages not written since it was last known valid (an upload of the same bytes
		// leaves the stamps as they were, LocalMemory): still valid, without a hash.
		uint64_t ps = 0;
		for (uint32_t b : a.blocks) ps = std::max(ps, R.mem_.page_stamp(b / 32));
		if (a.valid && a.pstamp && ps <= a.pstamp) return true;
		const bool v = newest <= a.seq || (a.hashed && asset_fp_same(a) && asset_hash(a) == a.hash);
		if (v) a.pstamp = ps;
		if (a.valid && !v) ++R.stats_.assets_stale;
		a.valid = v;
		return v;
	}

	// Where an upload's (0, 0) sits in a texture window at TBP0/TBW of the same format: a whole
	// number of pages from TBP0 in the same buffer width (asset_map.cpp's AssetMap::origin).
	static bool origin(const AssetNote& n, uint32_t tbp, uint32_t tbw, uint32_t tpsm, int* ox, int* oy) {
		if (n.dpsm != tpsm || n.dbw != tbw || tbw == 0) return false;
		const int d = int(n.dbp) - int(tbp);
		if (d % 32) return false;
		uint32_t pw = 0, ph = 0;
		gm::page_dims(tpsm, pw, ph);
		if (!pw || !ph) return false;
		const int ppr = std::max(1, int(tbw) * 64 / int(pw));
		const int pages = d / 32;
		const int py = pages >= 0 ? pages / ppr : -((-pages + ppr - 1) / ppr);
		const int px = pages - py * ppr;
		*ox = px * int(pw) + int(n.dsax);
		*oy = py * int(ph) + int(n.dsay);
		return true;
	}

	// The pack's pieces of texture asset (file, offset) with palette asset `pk` (file << 32 |
	// offset; ~0: none), by the pack's name f<file>-<offset>[-c<file>-<offset>].
	const StemInfo& stem(int32_t file, uint32_t offset, uint64_t pk) {
		const StemKey k{uint64_t(uint32_t(file)) << 32 | offset, pk};
		auto it = stems.find(k);
		if (it != stems.end()) return it->second;
		char b[96];
		if (pk == ~uint64_t(0)) std::snprintf(b, sizeof b, "f%d-%x", file, offset);
		else std::snprintf(b, sizeof b, "f%d-%x-c%d-%x", file, offset, int32_t(uint32_t(pk >> 32)), uint32_t(pk));
		StemInfo si;
		si.pcs = pack->pieces(b);
		si.two_d = si.pcs && pack->two_d(b);
		if (stems.size() > 65536) stems.clear();
		return stems.emplace(k, si).first->second;
	}

	// The images of the assets in a texture window (TEX0's TBP0, TBW, PSM, CBP, CSA) with its
	// palette asset; cached until memory or the asset list changes.
	const CandList& candidates(uint64_t t0) {
		const uint32_t tbp = bits(t0, 0, 14), tbw = bits(t0, 14, 6), tpsm = bits(t0, 20, 6);
		const uint32_t cbp = bits(t0, 37, 14), csa = bits(t0, 56, 5);
		const bool idx = gm::indexed(tpsm);
		const uint64_t key = uint64_t(tbp) | uint64_t(tbw) << 14 | uint64_t(tpsm) << 20 |
		                     (idx ? (uint64_t(cbp) << 26 | uint64_t(csa) << 40) : 0);
		if (key == cand_memo_key && cand_memo && cand_memo->gen == assets_gen) return *cand_memo;
		if (cands.size() > 512) cands.clear();
		CandList& cl = cands[key];
		cand_memo_key = key;
		cand_memo = &cl;
		if (cl.gen == assets_gen) return cl;
		cl.gen = assets_gen;
		cl.c.clear();
		// The palette: the newest asset uploaded at CBP, still as uploaded.
		uint64_t pk = ~uint64_t(0);
		if (idx) {
			const bool t8 = tpsm == psm::kT8 || tpsm == psm::kT8h;
			if (t8 || csa == 0)
				for (auto it = assets.rbegin(); it != assets.rend(); ++it)
					if (it->clut && it->n.dbp == cbp && it->n.dsax == 0 && it->n.dsay == 0 && (it->n.w == 16) == t8) {
						if (asset_ok(*it)) pk = uint64_t(uint32_t(it->n.file)) << 32 | it->n.offset;
						break;
					}
			if (pk == ~uint64_t(0)) {
				++R.stats_.rep_no_palette;
				return cl;
			}
		}
		for (uint32_t ai : assets_of(tpsm, tbw)) {
			Asset& a = assets[ai];
			int ox, oy;
			if (!origin(a.n, tbp, tbw, tpsm, &ox, &oy) || !asset_ok(a)) continue;
			const StemInfo& si = stem(a.n.file, a.n.offset, pk);
			const std::vector<PackPiece>* pcs = si.pcs;
			if (!pcs) continue;
			const bool two_d = si.two_d;
			for (const PackPiece& pc : *pcs) {
				Cand c;
				if (pc.x1 == 0) {
					c.x0 = float(ox);
					c.y0 = float(oy);
					c.x1 = float(ox + int(a.n.w));
					c.y1 = float(oy + int(a.n.h));
				} else {
					c.x0 = float(ox + pc.x0);
					c.y0 = float(oy + pc.y0);
					c.x1 = float(ox + pc.x1);
					c.y1 = float(oy + pc.y1);
				}
				c.file = pc.file;
				c.two_d = two_d;
				c.asset = uint64_t(uint32_t(a.n.file)) << 32 | a.n.offset;
				cl.c.push_back(c);
			}
		}
		return cl;
	}

	// The GPU texture of a pack image: 0 while it is being decoded (a 2D image is waited for,
	// within the VBLANK's budget) or over the VBLANK's upload budget.
	int image_texture(const Cand& c) {
		if (c.img && c.img_gen == imgs_gen) {
			c.img->used = vsyncs;
			return c.img->tex;
		}
		auto it = imgs.find(c.file);
		if (it != imgs.end()) {
			it->second.used = vsyncs;
			c.img = &it->second;
			c.img_gen = imgs_gen;
			return it->second.tex;
		}
		const auto u0 = std::chrono::steady_clock::now();
		// A 2D picture is waited for (within the VBLANK's budget) the first time its asset is drawn:
		// one drawn once and kept (the VS screen's portraits, the menu's pictures) gets its image at
		// that draw. An asset drawn with another image in the last kVolatileVsyncs VBLANKs (a
		// palette animated every frame: the character select's lightning) is drawn native until its
		// image is ready, as everything else is.
		// Only within kSetupVsyncs of a scene change (a scene being set up): a picture first drawn
		// later is drawn again and gets its image a few frames late instead of stalling the frame.
		constexpr uint64_t kVolatileVsyncs = 30, kSetupVsyncs = 30;
		ImgReq& rq = img_req[c.asset];
		const bool waitable = c.two_d && R.stats_.vsyncs <= R.scene_since_ + kSetupVsyncs &&
		                      (!rq.file || rq.file == c.file || vsyncs > rq.vsync + kVolatileVsyncs);
		rq.file = c.file;
		rq.vsync = vsyncs;
		std::shared_ptr<const PackImage> img = pack->get(*c.file, waitable);
		// A 2D image's first request: ready (the background prefetch's, or an earlier decode) or not.
		const bool first2d = c.two_d && seen_2d.insert(c.file).second;
		if (first2d) {
			++R.stats_.rep_2d_first;
			if (img) ++R.stats_.rep_2d_ready;
		}
		double w = 0;
		if (!img && waitable && frame_wait_ms < R.opt_.asset_wait_ms && !pack->failed(*c.file)) {
			const auto w0 = std::chrono::steady_clock::now();
			img = pack->get_wait(*c.file, R.opt_.asset_wait_ms - frame_wait_ms);
			w = ms_since(w0);
			frame_wait_ms += w;
			R.stats_.rep_wait_ms += w;
			++R.stats_.rep_waits;
		}
		// RT_RENDER_2DLOG=FILE: every 2D image's first request (which ones a scene draws, whether
		// they were ready): VBLANK, scene, file, ready, waitable, the wait.
		if (static FILE* l2 = std::getenv("RT_RENDER_2DLOG") ? std::fopen(std::getenv("RT_RENDER_2DLOG"), "w") : nullptr;
		    l2 && first2d) {
			std::fprintf(l2, "%llu scene 0x%x %s ready %d waitable %d wait_ms %.2f got %d\n", (unsigned long long)R.stats_.vsyncs,
			             R.scene_, c.file->c_str(), w == 0 && img ? 1 : 0, waitable ? 1 : 0, w, img ? 1 : 0);
			std::fflush(l2);
		}
		if (!img) return 0;
		const size_t bytes = size_t(img->w) * img->h * 4;
		ImgTex t;
		if (img->gpu) {
			t.tex = R.backend_->adopt_image(img->gpu);  // (made on the decoding worker)
		} else {
			if (frame_upload > 0 && frame_upload + bytes > R.opt_.asset_upload_bytes) return 0;
			frame_upload += bytes;
			t.tex = R.backend_->create_texture(img->w, img->h, TexFmt::RGBA8, false, img->rgba.data(), size_t(img->w) * 4);
		}
		if (!t.tex) return 0;
		t.used = vsyncs;
		t.bytes = bytes;
		img_bytes += bytes;
		R.stats_.rep_mb += double(bytes) / 1048576.0;
		++R.stats_.rep_images;
		pack->drop(*c.file);
		imgs.emplace(c.file, t);
		R.stats_.asset_upload_ms += ms_since(u0);
		return t.tex;
	}

	void evict_images() {
		constexpr size_t kBudget = size_t(3) << 30;
		if (img_bytes <= kBudget) return;
		flush();
		for (auto it = imgs.begin(); it != imgs.end() && img_bytes > kBudget / 2;) {
			if (vsyncs - it->second.used > 120) {
				R.backend_->release_texture(it->second.tex);
				img_bytes -= it->second.bytes;
				it = imgs.erase(it);
				++imgs_gen;
			} else {
				++it;
			}
		}
	}

	// The candidate a primitive whose texels span [u0, u1) x [v0, v1) of the window samples: the
	// newest one holding the rectangle's centre. -1: none.
	int pick(const CandList& cl, float u0, float v0, float u1, float v1) {
		const float cu = (u0 + u1) * 0.5f, cv = (v0 + v1) * 0.5f;
		for (size_t i = cl.c.size(); i-- > 0;) {
			const Cand& c = cl.c[i];
			if (cu < c.x0 || cu >= c.x1 || cv < c.y0 || cv >= c.y1) continue;
			if (u0 < c.x0 - 0.5f || v0 < c.y0 - 0.5f || u1 > c.x1 + 0.5f || v1 > c.y1 + 0.5f) ++R.stats_.rep_spans;
			return int(i);
		}
		return -1;
	}

	// The pending batch's slot for a candidate's image (1-based), 0 when it is not ready; a full
	// slot table submits the batch first (`restart` begins it again with the same header).
	uint32_t rep_slot(const Cand& c) {
		const int tex = image_texture(c);
		if (!tex) {
			++R.stats_.rep_pending;
			return 0;
		}
		for (uint32_t i = 0; i < nrep; ++i)
			if (rep_tex[i] == tex) return i + 1;
		if (nrep == kMaxReps) {
			const Header h = cur;
			flush();
			cur = h;
			have_batch = true;
		}
		rep_tex[nrep] = tex;
		rep_rect[nrep] = RepRect{c.x0, c.y0, c.x1, c.y1};
		return ++nrep;
	}

	// ---------------------------------------------------------------------------------------
	// Kicks.

	const Ctx& cur_ctx() const { return ctx[bits(attrs(), 9, 1)]; }
	uint64_t attrs() const { return (prmodecont & 1) ? prim : ((prmode & ~uint64_t(7)) | (prim & 7)); }

	void vertex(const rt::gif::GsWrite& w) {
		namespace r = rt::gif::reg;
		const Ctx& c = cur_ctx();
		const bool f = w.reg == r::kXyzf2 || w.reg == r::kXyzf3;
		Vtx v;
		v.x = int32_t(bits(w.value, 0, 16)) - int32_t(bits(c.xyoffset, 0, 16));
		v.y = int32_t(bits(w.value, 16, 16)) - int32_t(bits(c.xyoffset, 32, 16));
		v.z = f ? bits(w.value, 32, 24) : bits(w.value, 32, 32);
		v.fog = f ? bits(w.value, 56, 8) : bits(fogreg, 56, 8);
		v.rgba = uint32_t(rgbaq);
		v.q = f32(uint32_t(rgbaq >> 32));
		v.s = f32(uint32_t(st));
		v.t = f32(uint32_t(st >> 32));
		v.u = int32_t(bits(uv, 0, 14));
		v.v = int32_t(bits(uv, 16, 14));
		if (vcount < 3) vq[vcount++] = v;
		kick(w.reg == r::kXyzf2 || w.reg == r::kXyz2);
	}

	void kick(bool draw) {
		const uint64_t a = attrs();
		const uint32_t type = bits(a, 0, 3);
		const uint32_t need = type == 0 ? 1 : (type == 1 || type == 2 || type == 6) ? 2 : type == 7 ? 1 : 3;
		if (vcount < need) return;
		if (draw) draw_prim(a, type);
		switch (type) {
		case 2: vq[0] = vq[1]; vcount = 1; break;                   // line strip
		case 4: vq[0] = vq[1]; vq[1] = vq[2]; vcount = 2; break;  // triangle strip
		case 5: vq[1] = vq[2]; vcount = 2; break;                   // triangle fan
		default: vcount = 0; break;
		}
	}

	void draw_prim(uint64_t a, uint32_t type) {
		++R.stats_.prims;
		const bool sprite = type == 6;
		const int nv = sprite ? 2 : 3;
		int32_t ymax = vq[0].y;
		for (int k = 1; k < nv; ++k) ymax = std::max(ymax, vq[k].y);
		const Ctx& c = cur_ctx();
		const int sy1 = int(bits(c.scissor, 48, 11));
		const int rows = std::min(sy1, std::max(0, (ymax + 15) >> 4)) + 1;
		Header& hn = hn_scratch;  // (setup fills it; a per-primitive Header was zeroed for every triangle)
		const Header* hp = &hn;
		uint32_t yoff = 0;
		// R4: a triangle drawn with the state the last one was set up with (no state register,
		// transfer, marker or VBLANK since; rows the targets already cover) takes that set-up
		// again: the fight's strips are thousands of triangles of a few states, and setup was most
		// of the GS thread's time.
		bool reused = false;
		if (!sprite && setup_ok && a == setup_a && rows <= setup_rows) {
			hp = &setup_h;
			yoff = setup_yoff;
			reused = true;
			++R.stats_.setup_reused;
			if (movie.sprites()) movie_touch(setup_h.color, yoff, c);
		} else {
			setup_ok = false;
			if (!setup(a, type, rows, hn, yoff)) return;
			if (!sprite && !(feedback_tex && hn.src == feedback_tex)) {
				setup_ok = true;
				setup_a = a;
				setup_rows = rows;
				setup_h = hn;
				setup_yoff = yoff;
				++setup_id;
				hp = &setup_h;
				reused = true;
			}
		}
		// R7b: the pending batch was begun with this very set-up: nothing to compare (the header's
		// copy and comparison per triangle were a few percent of the GS thread's time).
		if (!(reused && have_batch && batch_setup == setup_id)) {
			begin(*hp, c);
			batch_setup = reused ? setup_id : 0;
		}
		const Header& h = *hp;
		uint32_t slot = 0;
		if (pack && h.src && h.u.tex_kind <= DrawU::kRaw16) {
			// The primitive's texel rectangle in the window.
			float u0 = 1e30f, v0 = 1e30f, u1 = -1e30f, v1 = -1e30f;
			const bool fst = bits(a, 8, 1) != 0;
			for (int k = 0; k < nv; ++k) {
				float u, v;
				if (fst) {
					u = float(vq[k].u) / 16.0f;
					v = float(vq[k].v) / 16.0f;
				} else {
					const float q = vq[k].q != 0 ? vq[k].q : 1.0f;
					u = vq[k].s / q * float(h.u.tw);
					v = vq[k].t / q * float(h.u.th);
				}
				u0 = std::min(u0, u);
				u1 = std::max(u1, u);
				v0 = std::min(v0, v);
				v1 = std::max(v1, v);
			}
			slot = prim_rep(c.tex0, u0, v0, u1, v1);
		}
		emit_vertices(sprite, bits(a, 3, 1) != 0, int32_t(yoff) * 16, a, slot);
		if (sprite) ++R.stats_.sprites;
		else ++R.stats_.triangles;
	}

	// The replacement slot of a primitive (0: the native texture).
	uint32_t prim_rep(uint64_t tex0, float u0, float v0, float u1, float v1) {
		// (not timed: a clock read per primitive was a tenth of the GS thread's time in the fight)
		uint32_t slot = 0;
		const CandList& cl = candidates(tex0);
		if (!cl.c.empty()) {
			const int i = pick(cl, u0, v0, u1, v1);
			if (i >= 0) {
				slot = rep_slot(cl.c[size_t(i)]);
				if (slot) ++R.stats_.rep_prims;
			}
		}
		return slot;
	}

	// The pending batch continues with header h, or is submitted and a new one begun.
	void begin(const Header& h, const Ctx& c) {
		if (have_batch && h == cur) return;
		flush();
		cur = h;
		have_batch = true;
		cur_rgba = 0;
		if (h.u.tex_kind == DrawU::kIndex) {
			use_palette(c.tex0, h.u);
			if ((h.u.flags & DrawU::kRgba) && h.ent) cur_rgba = rgba_for(*h.ent, palette, h.u);
		}
	}

	// The state of a draw of primitive `type` with attributes `a` reaching `rows` rows of the
	// frame: targets, texture, pixel state and scissor in `h`, the target's row offset in `yoff`.
	// False when nothing is drawn (refused and counted, the display copy, or scissored away).
	bool setup(uint64_t a, uint32_t type, int rows, Header& out, uint32_t& yoff) {
		const Ctx& c = cur_ctx();
		const uint32_t fbp = bits(c.frame, 0, 9);
		if (R.opt_.copy_fbp >= 0 && fbp == uint32_t(R.opt_.copy_fbp)) {
			++R.stats_.dropped_copy;
			return false;
		}
		const char* why = nullptr;
		const uint32_t fbw = bits(c.frame, 16, 6), fpsm = bits(c.frame, 24, 6);
		if (type == 0) why = "prim_point";
		else if (type == 1 || type == 2) why = "prim_line";
		else if (type == 7) why = "prim_7";
		else if (!gm::colour_psm(fpsm)) why = "frame_psm";
		else if (bits(c.test, 14, 1)) why = "date";
		else if (bits(dthe, 0, 1)) why = "dither";
		else if (bits(scanmsk, 0, 2) >= 2) why = "scanmsk";
		else if (fbw == 0) why = "fbw_0";
		if (why) {
			refuse(why);
			++R.stats_.refused_prims;
			return false;
		}
		const int sx0 = int(bits(c.scissor, 0, 11)), sx1 = int(bits(c.scissor, 16, 11));
		const int sy0 = int(bits(c.scissor, 32, 11)), sy1 = int(bits(c.scissor, 48, 11));

		DrawU u;
		u.fpsm = fpsm == psm::kCt32 ? 0 : fpsm == psm::kCt24 ? 1 : 2;
		u.fbmsk = bits(c.frame, 32, 32);
		const uint32_t zpsm = 0x30 | bits(c.zbuf, 24, 4);
		u.zmax = zpsm == psm::kZ24 ? 0xffffffu : (zpsm == psm::kZ16 || zpsm == psm::kZ16s) ? 0xffffu : 0xffffffffu;
		const bool tme = bits(a, 4, 1) != 0;
		if (tme) u.flags |= DrawU::kTme;
		if (bits(a, 8, 1)) u.flags |= DrawU::kFst;
		if (bits(a, 5, 1)) u.flags |= DrawU::kFge;
		if (bits(a, 6, 1)) u.flags |= DrawU::kAbe;
		if (bits(pabe, 0, 1)) u.flags |= DrawU::kPabe;
		if (bits(colclamp, 0, 1)) u.flags |= DrawU::kColclamp;
		if (bits(c.fba, 0, 1)) u.flags |= DrawU::kFba;
		const uint64_t test = c.test;
		if (bits(test, 0, 1)) u.flags |= DrawU::kAte;
		u.atst = bits(test, 1, 3);
		u.aref = bits(test, 4, 8);
		u.afail = bits(test, 12, 2);
		const bool zte = bits(test, 16, 1) != 0;
		if (zte) u.flags |= DrawU::kZte;
		u.ztst = bits(test, 17, 2);
		const bool zmsk = bits(c.zbuf, 32, 1) != 0;
		if (zmsk) u.flags |= DrawU::kZmsk;
		u.ba = bits(c.alpha, 0, 2);
		u.bb = bits(c.alpha, 2, 2);
		u.bc = bits(c.alpha, 4, 2);
		u.bd = bits(c.alpha, 6, 2);
		u.bfix = bits(c.alpha, 32, 8);
		u.fogcol = uint32_t(fogcol & 0xffffff);
		u.scale_x = R.opt_.scale_x;
		u.scale_y = R.opt_.scale_y;

		// Targets.
		yoff = 0;
		Target* t = get_target(fbp * 32, fbw, family(fpsm), uint32_t(rows), &yoff);
		if (!t) {
			refuse("target");
			++R.stats_.refused_prims;
			return false;
		}
		t->used = std::max(t->used, std::min(t->h, yoff + uint32_t(rows)));
		int color = t->tex;
		uint32_t ttw = t->tw, tth = t->th;
		const bool zuse = zte && u.ztst != 0 && (u.ztst >= 2 || !zmsk);
		int depth = 0;
		if (zuse) {
			// The Z buffer has the frame's rows (same pixel coordinates, FBW and size); a frame
			// drawn at an offset inside a larger target with Z is not in TTT's subset.
			// R4: each covers the rows the draw reaches; their textures are made one size (a render
			// pass's attachments), so neither grows over memory the other's rows do not need (TTT's
			// Z buffer grew to its frame's 512 rows and over the textures uploaded after it).
			const uint32_t zbp = bits(c.zbuf, 0, 9) * 32;
			uint32_t zoff = 0;
			Target* zt = nullptr;
			if (yoff == 0) {
				zt = get_target(zbp, fbw, family(zpsm), uint32_t(rows), &zoff);
				t = find_target(fbp * 32, fbw, family(fpsm), &yoff);  // (the vector may have shifted)
				if (zt && t && zt != t && zoff == 0) {
					const uint32_t aw = std::max(zt->aw, t->aw), ah = std::max(zt->ah, t->ah);
					fit_alloc(*zt, aw, ah);
					fit_alloc(*t, aw, ah);
				}
				if (t) {
					color = t->tex;
					ttw = t->tw;
					tth = t->th;
				}
			}
			if (!zt || !t || zoff != 0 || zt->aw != t->aw || zt->ah != t->ah || zt->h < std::min(t->h, uint32_t(rows))) {
				if (std::getenv("RT_RENDER_DEBUG"))
					std::fprintf(stderr, "render zbuf_layout frame 0x%x fbw %u psm 0x%x yoff %u zbuf 0x%llx zt %d %ux%u frame %ux%u\n",
					             fbp, fbw, fpsm, yoff, (unsigned long long)c.zbuf, zt ? 1 : 0, zt ? zt->tw : 0, zt ? zt->th : 0,
					             ttw, tth);
				refuse("zbuf_layout");
				++R.stats_.refused_prims;
				return false;
			}
			depth = zt->tex;
			zt->used = std::max(zt->used, std::min(zt->h, uint32_t(rows)));
			t->used = std::max(t->used, std::min(t->h, yoff + uint32_t(rows)));
		} else if (have_batch && cur.color == color) {
			depth = cur.depth;  // keep the pass
		} else {
			depth = scratch_depth_for(t->aw, t->ah);
		}

		int src = 0;
		TexEntry* ent = nullptr;
		if (tme) {
			src = texture(c, u, color, &why);
			if (!src) {
				refuse(why ? why : "texture");
				++R.stats_.refused_prims;
				return false;
			}
			// R4: above scale 1 an indexed texture is sampled from its colours under the palette,
			// filtered by the hardware, where the wrap modes are the sampler's and the texels are not
			// read one by one (a HUD glyph from the font source). REGION_REPEAT with a mask of 2^k - 1
			// and a fix outside it is a repeat of the block [fix, fix + 2^k): its own texture, repeated.
			uint32_t bx = u.rx, bw = u.rw, by = u.ry, bh = u.rh;
			auto block = [](uint32_t mode, uint32_t mask, uint32_t fix, uint32_t lo, uint32_t n, uint32_t& b0, uint32_t& bn) {
				if (mode != 3) return true;
				if ((mask & (mask + 1)) != 0 || (fix & mask) != 0) return false;
				b0 = fix;
				bn = mask + 1;
				return b0 >= lo && b0 + bn <= lo + n;
			};
			if (u.tex_kind == DrawU::kIndex && last_entry && !last_entry->idx.empty() && !(ext_glyph && font != 0) &&
			    block(u.wms, u.minu, u.maxu, u.rx, u.rw, bx, bw) && block(u.wmt, u.minv, u.maxv, u.ry, u.rh, by, bh)) {
				u.flags |= DrawU::kRgba;
				u.rx = bx;
				u.rw = bw;
				u.ry = by;
				u.rh = bh;
				ent = last_entry;
			}
		}

		movie_note(type == 6, a, c, u, *t, color, yoff, zuse, src);

		Header& h = out;
		h = Header{};
		h.color = color;
		h.depth = depth;
		h.src = src;
		{
			const int x0 = int(std::floor(double(sx0) * R.opt_.scale_x));
			const int y0 = int(std::floor(double(sy0 + int(yoff)) * R.opt_.scale_y));
			const int x1 = std::min(int(ttw), int(std::floor(double(sx1 + 1) * R.opt_.scale_x)));
			const int y1 = std::min(int(tth), int(std::floor(double(sy1 + 1 + int(yoff)) * R.opt_.scale_y)));
			if (x1 <= x0 || y1 <= y0) return false;
			h.scissor = Rect{x0, y0, x1 - x0, y1 - y0};
		}
		h.u = u;
		h.pal_gen = u.tex_kind == DrawU::kIndex ? clut_gen : 0;
		h.ent = ent;
		if (ext_glyph && u.tex_kind == DrawU::kIndex) {
			// R4: a HUD glyph from the font source; the bitmap's own colours where the CLUT is the
			// sheet's own palette.
			h.u.font = font;
			h.u.font_spread = font_spread;
			if (font) h.u.flags |= DrawU::kFont;
			if (font == 1) {
				uint32_t pal[256];
				resolve_palette(c.tex0, h.u, pal);
				h.u.font_own = font_own_palette(pal) ? 1u : 0u;
				h.u.font_mapped = font_mapped ? 1u : 0u;
			}
		}
		return true;
	}

	// R4: the set-up draw_prim takes again (setup_ok until a state register, transfer, marker or
	// VBLANK).
	bool setup_ok = false;
	uint64_t setup_a = 0;
	int setup_rows = 0;
	Header setup_h;
	uint64_t setup_id = 0;     // R7b: bumped when setup_h is set
	uint64_t batch_setup = 0;  // R7b: the setup_id the pending batch was begun with (0: another header)
	uint32_t setup_yoff = 0;
	void movie_touch(int color, uint32_t yoff, const Ctx& c) {
		int32_t ymin = vq[0].y, ymax = vq[0].y;
		for (int k = 1; k < 3; ++k) {
			ymin = std::min(ymin, vq[k].y);
			ymax = std::max(ymax, vq[k].y);
		}
		const int32_t sy0 = int32_t(bits(c.scissor, 32, 11)), sy1 = int32_t(bits(c.scissor, 48, 11));
		const int32_t r0 = std::max(ymin >> 4, sy0), r1 = std::min((ymax + 15) >> 4, sy1) + 1;
		if (r1 > r0) movie.touch(color, r0 + int32_t(yoff), r1 + int32_t(yoff));
	}

	// R3 (movie.h): a movie field sprite is recorded with the frame it samples; any other draw ends
	// the records of the rows it may write.
	void movie_note(bool sprite, uint64_t a, const Ctx& c, const DrawU& u, const Target& t, int color, uint32_t yoff,
	                bool zuse, int src) {
		const int32_t y16 = int32_t(yoff) * 16;
		if (sprite) {
			const Vtx& A = vq[0];
			const Vtx& B = vq[1];
			MovieFields::Sprite s;
			s.target = color;
			s.target_w = t.w;
			s.x0 = std::min(A.x, B.x);
			s.x1 = std::max(A.x, B.x);
			s.y0 = std::min(A.y, B.y) + y16;
			s.y1 = std::max(A.y, B.y) + y16;
			const bool ax = A.x <= B.x, ay = A.y <= B.y;
			s.u0 = ax ? A.u : B.u;
			s.u1 = ax ? B.u : A.u;
			s.v0 = ay ? A.v : B.v;
			s.v1 = ay ? B.v : A.v;
			s.src = src;
			s.rx = u.rx;
			s.ry = u.ry;
			s.rw = u.rw;
			s.rh = u.rh;
			const bool ate = (u.flags & DrawU::kAte) && u.atst != 1;  // (ALWAYS passes)
			s.plain = src && u.tex_kind == DrawU::kRaw32 && u.tfx == 1 && bits(a, 8, 1) &&
			          !(u.flags & (DrawU::kAbe | DrawU::kFge)) && !ate && !zuse && u.fbmsk == 0;
			if (movie.sprite(s)) return;
		}
		// The rows the primitive may write, inside the scissor.
		int32_t ymin = vq[0].y, ymax = vq[0].y;
		for (int k = 1; k < (sprite ? 2 : 3); ++k) {
			ymin = std::min(ymin, vq[k].y);
			ymax = std::max(ymax, vq[k].y);
		}
		const int32_t sy0 = int32_t(bits(c.scissor, 32, 11)), sy1 = int32_t(bits(c.scissor, 48, 11));
		const int32_t r0 = std::max(ymin >> 4, sy0), r1 = std::min((ymax + 15) >> 4, sy1) + 1;
		if (r1 > r0) movie.touch(color, r0 + int32_t(yoff), r1 + int32_t(yoff));
	}

	// R4: above scale 1, the primitive's vertices for the hardware's interpolation (expand_prim);
	// R7b: with a backend that takes raw primitives, recorded as the GS gave them and made into
	// vertices on the backend's thread.
	void emit_fast(bool sprite, bool iip, int32_t yoff16, uint64_t a, uint32_t slot) {
		if (raw_mode && rprims.size() == rprims.capacity() && !rprims.empty()) R.backend_->grow_raw(rprims);
		RawPrim& P = raw_mode ? rprims.emplace_back() : raw_tmp;
		P.v[0] = vq[0];
		P.v[1] = vq[1];
		P.v[2] = vq[2];
		P.yoff16 = yoff16;
		P.misc = (ext_glyph ? uint32_t(TriRec::kGlyph) : 0u) | slot << 8;
		P.sprite = sprite ? 1 : 0;
		P.fst = bits(a, 8, 1) != 0 ? 1 : 0;
		P.iip = iip ? 1 : 0;
		if (!raw_mode) return expand_prim(P, R.opt_.scale_x, R.opt_.scale_y, fverts);
		if (sprite) {
			raw_nv += 6;
			return;
		}
		const int64_t area = int64_t(vq[1].x - vq[0].x) * (vq[2].y - vq[0].y) - int64_t(vq[1].y - vq[0].y) * (vq[2].x - vq[0].x);
		if (area == 0) rprims.pop_back();  // (expand_prim makes nothing of it)
		else raw_nv += 3;
	}

	void emit_vertices(bool sprite, bool iip, int32_t yoff16, uint64_t a, uint32_t slot) {
		if (R.opt_.scale_x != 1.0f || R.opt_.scale_y != 1.0f) return emit_fast(sprite, iip, yoff16, a, slot);
		const float scx = R.opt_.scale_x, scy = R.opt_.scale_y;
		auto pos = [&](GpuVertex& g, int32_t x, int32_t y) {
			g.x = (float(x) / 16.0f + 0.5f) * scx;
			g.y = (float(y + yoff16) / 16.0f + 0.5f) * scy;
		};
		if (sprite) {
			const Vtx& A = vq[0];
			const Vtx& B = vq[1];
			TriRec t;
			t.misc = TriRec::kSprite | TriRec::kColFlat | TriRec::kZConst | TriRec::kFogConst;
			if (ext_glyph) t.misc |= TriRec::kGlyph;
			t.ax = A.x;
			t.ay = A.y + yoff16;
			t.bx = B.x;
			t.by = B.y + yoff16;
			t.za = t.zb = t.zc = B.z;
			t.flat_rgba = t.ca = t.cb = t.cc = B.rgba;
			t.fog = B.fog & 255;
			t.rep = slot;
			t.ua = A.u;
			t.va = A.v;
			t.ub = B.u;
			t.vb = B.v;
			if (!bits(a, 8, 1)) {
				t.sa = A.q != 0 ? A.s / A.q : 0;
				t.ta = A.q != 0 ? A.t / A.q : 0;
				t.sb = B.q != 0 ? B.s / B.q : 0;
				t.tb = B.q != 0 ? B.t / B.q : 0;
			}
			const int32_t xs[2] = {A.x, B.x}, ys[2] = {A.y, B.y};
			static const int corner[6][2] = {{0, 0}, {1, 0}, {0, 1}, {1, 0}, {1, 1}, {0, 1}};
			for (const auto& cn : corner) {
				GpuVertex v;
				pos(v, xs[cn[0]], ys[cn[1]]);
				verts.push_back(v);
			}
			tris.push_back(t);
			tris.push_back(t);
			return;
		}
		// A triangle: the vertices sorted by (y, x) as SoftGs interpolates them (the same triangle
		// gives the same values whatever its kick order); colour flat from the kicking vertex
		// unless IIP; constant Z, colour and fog marked so (no interpolation at all).
		const Vtx* o[3] = {&vq[0], &vq[1], &vq[2]};
		const Vtx& K = vq[2];
		std::sort(o, o + 3, [](const Vtx* l, const Vtx* r) { return l->y != r->y ? l->y < r->y : l->x < r->x; });
		const int64_t area = int64_t(o[1]->x - o[0]->x) * (o[2]->y - o[0]->y) - int64_t(o[1]->y - o[0]->y) * (o[2]->x - o[0]->x);
		if (area == 0) return;
		TriRec t;
		t.rep = slot;
		t.ax = o[0]->x;
		t.ay = o[0]->y + yoff16;
		t.bx = o[1]->x;
		t.by = o[1]->y + yoff16;
		t.cx = o[2]->x;
		t.cy = o[2]->y + yoff16;
		t.za = o[0]->z;
		t.zb = o[1]->z;
		t.zc = o[2]->z;
		t.ca = o[0]->rgba;
		t.cb = o[1]->rgba;
		t.cc = o[2]->rgba;
		t.fog = (o[0]->fog & 255) | ((o[1]->fog & 255) << 8) | ((o[2]->fog & 255) << 16);
		t.ua = o[0]->u;
		t.va = o[0]->v;
		t.ub = o[1]->u;
		t.vb = o[1]->v;
		t.uc = o[2]->u;
		t.vc = o[2]->v;
		t.sa = o[0]->s;
		t.ta = o[0]->t;
		t.qa = o[0]->q;
		t.sb = o[1]->s;
		t.tb = o[1]->t;
		t.qb = o[1]->q;
		t.sc = o[2]->s;
		t.tc = o[2]->t;
		t.qc = o[2]->q;
		t.flat_rgba = K.rgba;
		if (!iip || (t.ca == t.cb && t.cb == t.cc)) t.misc |= TriRec::kColFlat;
		if (iip && t.ca == t.cb && t.cb == t.cc) t.flat_rgba = t.ca;
		if (t.za == t.zb && t.zb == t.zc) t.misc |= TriRec::kZConst;
		if (std::max({t.za, t.zb, t.zc}) > (1u << 24)) t.misc |= TriRec::kZFloat;  // (the 64-bit numerators would overflow)
		if (o[0]->fog == o[1]->fog && o[1]->fog == o[2]->fog) t.misc |= TriRec::kFogConst;
		for (const Vtx* p : o) {
			GpuVertex g;
			pos(g, p->x, p->y);
			verts.push_back(g);
		}
		tris.push_back(t);
	}

	// ---------------------------------------------------------------------------------------
	// The presenter: which target rectangle the display shows.

	bool display_source(PresentDesc* p) {
		const uint64_t pmode = priv[kPmode >> 4];
		const bool en1 = pmode & 1, en2 = (pmode >> 1) & 1;
		if (!en1 && !en2) return false;
		// Both circuits on the same buffer and rectangle (TTT: PMODE 0x7f67, DISPFB 0x948c twice)
		// merge to that picture. A circuit whose buffer has no width (DISPFB.FBW 0) or whose display
		// area is a single pixel (DISPLAY.DW and DH 0) adds nothing to the merge, so the other
		// circuit is the picture (TTT's first VBLANKs: circuit 1 all zero, circuit 2 the frame).
		// Two real, different pictures would need the merge circuit.
		auto empty = [&](uint32_t fbr, uint32_t dispr) {
			const uint64_t f = priv[fbr >> 4], d = priv[dispr >> 4];
			return bits(f, 9, 6) == 0 || (bits(d, 32, 12) == 0 && bits(d, 44, 11) == 0);
		};
		bool use1 = en1, use2 = en2;
		if (use1 && use2) {
			if (empty(kDispfb1, kDisplay1) && !empty(kDispfb2, kDisplay2)) use1 = false;
			else if (empty(kDispfb2, kDisplay2) && !empty(kDispfb1, kDisplay1)) use2 = false;
		}
		if (use1 && use2 && (priv[kDispfb1 >> 4] != priv[kDispfb2 >> 4] || priv[kDisplay1 >> 4] != priv[kDisplay2 >> 4]))
			refuse("display_merge");
		const int n = use1 ? 0 : 1;
		const uint64_t fb = priv[(n == 0 ? kDispfb1 : kDispfb2) >> 4];
		const uint64_t disp = priv[(n == 0 ? kDisplay1 : kDisplay2) >> 4];
		uint32_t fbp = bits(fb, 0, 9), fbw = bits(fb, 9, 6);
		const uint32_t dpsm = bits(fb, 15, 5), dbx = bits(fb, 32, 11), dby = bits(fb, 43, 11);
		const uint32_t magh = bits(disp, 23, 4) + 1, magv = bits(disp, 27, 2) + 1;
		const uint32_t w = (bits(disp, 32, 12) + 1) / magh;
		uint32_t h = (bits(disp, 44, 11) + 1) / magv;
		const uint64_t sm2 = priv[kSmode2 >> 4];
		bool field = bits(sm2, 0, 1) && bits(sm2, 1, 1);
		if (R.opt_.copy_fbp >= 0 && fbp == uint32_t(R.opt_.copy_fbp)) {
			// TTT's 224-line copy: show the 448-line frame it was filtered from, progressively
			// (what --gs-display-fbp 0x8c:0 does in the reference build).
			fbp = uint32_t(R.opt_.present_fbp);
			field = false;
		}
		if (field) h = (h + 1) / 2;
		if (!gm::colour_psm(dpsm) || fbw == 0 || w == 0 || h == 0) return false;
		uint32_t yoff = 0;
		Target* t = get_target(fbp * 32, fbw, family(dpsm), dby + h, &yoff);
		if (!t) return false;
		// R3: a field filled by a movie sprite shows the movie's progressive frame (movie.h).
		if (field && dbx == 0 && w == t->w && movie.frame(t->tex, dby + yoff, h, &p->src, &p->rect)) {
			p->packed32 = true;
			p->line_double = false;
			return true;
		}
		p->src = t->tex;
		const double sx = double(t->tw) / t->w, sy = double(t->th) / t->h;
		const int x0 = int(std::lround(dbx * sx)), y0 = int(std::lround((dby + yoff) * sy));
		const int x1 = std::min(int(t->tw), int(std::lround((dbx + w) * sx)));
		const int y1 = std::min(int(t->th), int(std::lround((dby + yoff + h) * sy)));
		p->rect = Rect{x0, y0, std::max(0, x1 - x0), std::max(0, y1 - y0)};
		p->line_double = field;
		return p->rect.w > 0 && p->rect.h > 0;
	}
};

// -------------------------------------------------------------------------------------------

void auto_scale(uint32_t width, uint32_t height, float* scale_x, float* scale_y, bool whole) {
	double w = width, h = double(width) * 3.0 / 4.0;
	if (h > height) {
		h = height;
		w = double(height) * 4.0 / 3.0;
	}
	double sx = w / 640.0, sy = h / 448.0;
	if (whole) sx = sy = std::floor(std::min(sx, sy));  // one whole scale: 3 on 2560x1440, 3 on 2880x1800
	*scale_x = std::max(1.0f, float(sx));
	*scale_y = std::max(1.0f, float(sy));
}

Renderer::Renderer() = default;
Renderer::~Renderer() { close(); }

bool Renderer::open(const Options& opt, void* layer, std::string* err) {
	close();
	opt_ = opt;
	// "gpu": the platform's (Metal on Apple, D3D11 on Windows; R7).
	std::unique_ptr<Backend> b = opt.backend == "null"    ? make_null_backend()
	                             : opt.backend == "metal" ? make_metal_backend()
	                             : opt.backend == "d3d11" ? make_d3d11_backend()
	                                                      : make_metal_backend();
	if (!b && opt.backend == "gpu") b = make_d3d11_backend();
	if (!b) {
		if (err) *err = "rt_render: no " + opt.backend + " backend in this build";
		return false;
	}
	if (opt.queued) b = make_queued_backend(std::move(b));
	if (!b->open(layer, opt.vsync, opt.overlay, err)) return false;
	backend_ = std::move(b);
	impl_ = std::make_unique<Impl>(*this);
	impl_->raw_mode = backend_->takes_raw() && !std::getenv("RT_RENDER_NO_RAW");  // R7b
	front_ = std::make_unique<PacketFrontEnd>(*this, std::getenv("RT_RENDER_NO_BULK") ? nullptr : this);
	impl_->load_font();
	if (!opt.asset_dir.empty()) {
		auto pk = std::make_unique<AssetPack>();
		Backend* be = backend_.get();
		if (!pk->open(opt.asset_dir, opt.asset_workers, err,
		              [be](const PackImage& im) { return be->make_image(im.w, im.h, im.rgba.data()); })) {
			close();
			return false;
		}
		// The 2D pictures decoded in the background from the start (the boot, the title movie, an
		// online match's lobby), so their first draws find them ready.
		pk->prefetch_2d(size_t(opt.asset_prefetch_mb) << 20);
		impl_->pack = std::move(pk);
	}
	if (hook_.gpu_done) backend_->set_gpu_done(hook_.gpu_done);
	if (hook_.present_step) backend_->set_present_step(hook_.present_step);
	backend_->set_fast_scaled(!opt.exact_scaled && !std::getenv("RT_RENDER_EXACT_SCALED"));
	// R6b: re-uploads of the same data are not stored again (every write to the shadow memory is a
	// stamped transfer); RT_RENDER_NO_SKIPSAME=1 stores them.
	mem_.set_skip_same(!std::getenv("RT_RENDER_NO_SKIPSAME"));
	return true;
}

void Renderer::set_present_hook(PresentHook h) {
	hook_ = std::move(h);
	if (backend_) {
		backend_->set_gpu_done(hook_.gpu_done);
		backend_->set_present_step(hook_.present_step);
	}
}

void Renderer::set_sync_interval(int n) {
	if (backend_) backend_->set_sync_interval(n);
}

void Renderer::skip_next_present() {
	if (backend_) backend_->skip_next_present();
}

void Renderer::draw_sprites(const ExtSprite* sp, size_t n) {
	if (!impl_) return;
	Impl& I = *impl_;
	I.setup_ok = false;
	const uint64_t a = I.attrs();
	const Impl::Ctx& c = I.cur_ctx();
	const int32_t ofx = int32_t(bits(c.xyoffset, 0, 16)), ofy = int32_t(bits(c.xyoffset, 32, 16));
	for (size_t i = 0; i < n; ++i) {
		const ExtSprite& s = sp[i];
		Impl::Vtx A, B;
		A.x = s.x0 - ofx;
		A.y = s.y0 - ofy;
		A.u = s.u0;
		A.v = s.v0;
		B.x = s.x1 - ofx;
		B.y = s.y1 - ofy;
		B.u = s.u1;
		B.v = s.v1;
		A.z = B.z = s.z;
		A.rgba = B.rgba = s.rgba;
		I.vq[0] = A;
		I.vq[1] = B;
		I.vcount = 0;
		// R4: a glyph of the font sheet (the top 1024x240 of the T4HL UI page at TBP 0) from the
		// font source (the rule of the reference build's drawer, native_hud_metal.mm).
		const uint64_t t0 = c.tex0;
		I.ext_glyph = I.font != 0 && s.glyph && bits(a, 4, 1) && bits(t0, 0, 14) == 0 && bits(t0, 20, 6) == psm::kT4hl &&
		              bits(t0, 26, 4) == 10 && (std::max(s.v0, s.v1) >> 4) + 1 <= 240;
		if (I.ext_glyph) ++stats_.font_glyphs;
		I.draw_prim(a, 6);
		I.ext_glyph = false;
		++stats_.ext_sprites;
	}
	I.vcount = 0;
}

void Renderer::draw_skinned(const SkinRun& r) {
	if (!impl_ || r.tris_n == 0) return;
	Impl& I = *impl_;
	I.setup_ok = false;
	const uint64_t a = I.attrs();
	const uint32_t type = bits(a, 0, 3);
	if (type != 3 && type != 4 && type != 5) {
		I.refuse("skin_prim");
		return;
	}
	++stats_.prims;
	const Impl::Ctx& c = I.cur_ctx();
	Impl::Header h;
	uint32_t yoff = 0;
	if (!I.setup(a, type, int(bits(c.scissor, 48, 11)) + 1, h, yoff)) return;
	I.flush();
	if (h.u.tex_kind == DrawU::kIndex) I.use_palette(c.tex0, h.u);
	DrawCall d;
	if ((h.u.flags & DrawU::kRgba) && h.ent) d.rgba = I.rgba_for(*h.ent, I.palette, h.u);
	d.color = h.color;
	d.depth = h.depth;
	d.src = h.src;
	d.scissor = h.scissor;
	d.u = h.u;
	d.palette = h.u.tex_kind == DrawU::kIndex ? I.palette : nullptr;
	// One replacement for the run: the image of the asset at the centre of the texture's reach
	// (a fighter's texture page is one asset).
	if (I.pack && h.src && h.u.tex_kind <= DrawU::kRaw16) {
		const float u0 = float(h.u.wms == 2 ? h.u.minu : 0), v0 = float(h.u.wmt == 2 ? h.u.minv : 0);
		const float u1 = float(h.u.wms == 2 ? h.u.maxu + 1 : h.u.tw), v1 = float(h.u.wmt == 2 ? h.u.maxv + 1 : h.u.th);
		const uint32_t slot = I.prim_rep(c.tex0, u0, v0, u1, v1);
		if (slot) {
			d.rep_tex[0] = I.rep_tex[slot - 1];
			d.rep_rect[0] = I.rep_rect[slot - 1];
			d.u.rep = 1;
			d.u.flags |= DrawU::kRep;
		}
		I.nrep = 0;
	}
	SkinDraw sk;
	sk.model = r.model;
	sk.model_key = r.model_key;
	sk.verts = r.verts;
	sk.verts_bytes = r.verts_bytes;
	sk.tris = r.tris;
	sk.tris_bytes = r.tris_bytes;
	sk.strips = r.strips;
	sk.strips_bytes = r.strips_bytes;
	sk.batch = r.batch;
	sk.bones = r.bones;
	sk.bone_floats = r.bone_floats;
	sk.pass = r.pass;
	sk.first_tri = r.first_tri;
	sk.tris_n = r.tris_n;
	sk.adc = r.adc ? 1u : 0u;
	sk.quantize = (opt_.scale_x == 1.0f && opt_.scale_y == 1.0f) ? 1u : 0u;
	sk.iip = bits(a, 3, 1);
	sk.ofx = int32_t(bits(c.xyoffset, 0, 16));
	sk.ofy = int32_t(bits(c.xyoffset, 32, 16));
	sk.yoff16 = int32_t(yoff) * 16;
	d.skin = &sk;
	d.nv = 3 * r.tris_n;
	I.drawlog(d, d.color, d.depth);
	backend_->draw(d);
	if (d.src != I.feedback_tex || !I.feedback_tex) ++I.draw_gen;
	++stats_.draws;
	++stats_.skinned_draws;
	stats_.skinned_tris += r.tris_n;
	stats_.triangles += r.tris_n;
}

void Renderer::close() {
	if (!backend_) return;
	impl_.reset();
	front_.reset();
	backend_.reset();
}

void Renderer::packets(int index, const rt::gif::Qword* data, size_t qwords) {
	if (front_) front_->push(index, data, qwords);
}

void Renderer::gs_write(const rt::gif::GsWrite& w) {
	if (!impl_) return;
	Impl& I = *impl_;
	++stats_.writes;
	namespace r = rt::gif::reg;
	if (I.xfer_pending && !mem_.transfer_active()) I.apply_transfer();
	// R4: any register but a vertex's own values may change what a draw is set up with.
	if (w.reg != r::kRgbaq && w.reg != r::kSt && w.reg != r::kUv && w.reg != r::kFog && w.reg != r::kXyzf2 &&
	    w.reg != r::kXyz2 && w.reg != r::kXyzf3 && w.reg != r::kXyz3)
		I.setup_ok = false;
	switch (w.reg) {
	case r::kPrim:
		I.prim = w.value & 0x7ff;
		I.vcount = 0;
		break;
	case r::kRgbaq: I.rgbaq = w.value; break;
	case r::kSt: I.st = w.value; break;
	case r::kUv: I.uv = w.value; break;
	case r::kFog: I.fogreg = w.value; break;
	case r::kXyzf2: case r::kXyz2: case r::kXyzf3: case r::kXyz3: I.vertex(w); break;
	case r::kTex0_1: case r::kTex0_2:
		I.ctx[w.reg & 1].tex0 = w.value;
		if (w.flags & rt::gif::kClutLoad) I.load_clut(w.value);
		break;
	case r::kTex2_1: case r::kTex2_2: {
		uint64_t& t = I.ctx[w.reg & 1].tex0;
		t = (t & ~kTex2Mask) | (w.value & kTex2Mask);
		if (w.flags & rt::gif::kClutLoad) I.load_clut(t);
		break;
	}
	case r::kClamp1: case r::kClamp2: I.ctx[w.reg & 1].clamp = w.value; break;
	case kTex1_1: case kTex1_2: I.ctx[w.reg & 1].tex1 = w.value; break;
	case kXyoffset1: case kXyoffset2: I.ctx[w.reg & 1].xyoffset = w.value; break;
	case kPrmodecont: I.prmodecont = w.value; break;
	case kPrmode: I.prmode = w.value; break;
	case kTexclut: I.texclut = w.value; break;
	case kScanmsk: I.scanmsk = w.value; break;
	case kTexa: I.texa = w.value; break;
	case kFogcol: I.fogcol = w.value; break;
	case kScissor1: case kScissor2: I.ctx[w.reg & 1].scissor = w.value; break;
	case kAlpha1: case kAlpha2: I.ctx[w.reg & 1].alpha = w.value; break;
	case kDimx: break;
	case kDthe: I.dthe = w.value; break;
	case kColclamp: I.colclamp = w.value; break;
	case kTest1: case kTest2: I.ctx[(w.reg - kTest1) & 1].test = w.value; break;
	case kPabe: I.pabe = w.value; break;
	case kFba1: case kFba2: I.ctx[w.reg & 1].fba = w.value; break;
	case kFrame1: case kFrame2: I.ctx[w.reg & 1].frame = w.value; break;
	case kZbuf1: case kZbuf2: I.ctx[w.reg & 1].zbuf = w.value; break;
	case r::kBitbltbuf: mem_.set_bitbltbuf(w.value); break;
	case r::kTrxpos: mem_.set_trxpos(w.value); break;
	case r::kTrxreg: mem_.set_trxreg(w.value); break;
	case r::kTrxdir:
		// Transfers change texture memory: the pending batch is submitted first (its textures are
		// decoded already, but a target it draws may take the upload).
		I.flush();
		switch (bits(w.value, 0, 2)) {
		case 0: {
			const MemRange rg = mem_.start_transfer();
			++stats_.transfers;
			if (mem_.transfer_active()) {
				I.xfer_pending = true;
				I.xfer_range = rg;
				const uint64_t bb = mem_.bitbltbuf(), tp = mem_.trxpos(), tr = mem_.trxreg();
				I.xfer_dbp = bits(bb, 32, 14);
				I.xfer_dbw = bits(bb, 48, 6);
				I.xfer_dpsm = bits(bb, 56, 6);
				I.xfer_x = bits(tp, 32, 11);
				I.xfer_y = bits(tp, 48, 11);
				I.xfer_w = bits(tr, 0, 12);
				I.xfer_h = bits(tr, 32, 12);
				I.stamp_transfer(I.xfer_dbp, I.xfer_dbw, I.xfer_dpsm, I.xfer_x, I.xfer_y, I.xfer_w, I.xfer_h);
			}
			break;
		}
		case 2:
			if (mem_.local_copy()) {
				++stats_.local_copies;
				++I.xfer_seq;  // (none in TTT: every remembered asset is taken as overwritten)
				std::fill(I.block_seq.begin(), I.block_seq.end(), I.xfer_seq);
				++I.assets_gen;
				// The copy's destination pages may hold a target: drop it (none seen in TTT).
				const MemRange rg = mem_.last_write();
				I.drop_overlapping(rg.lo / 256, (rg.hi + 255) / 256, 0);
			} else {
				I.refuse("local_copy_psm");
			}
			break;
		default:
			mem_.stop_transfer();
			I.refuse("readback");
			break;
		}
		break;
	case kMarkerReg:
		++stats_.markers;
		if (marker_) marker_(w.value);
		else I.refuse("native_marker");
		break;
	default: break;
	}
}

// R7b: the writes gs_write() would get for these loops, without its per-write dispatch: only
// vertex registers (none of them changes a draw's set-up), so the transfer check is made once.
void Renderer::gs_packed_vertices(const rt::gif::GifTag& tag, const rt::gif::Qword* data, uint32_t loops, uint32_t& q_latch) {
	if (!impl_) return;
	Impl& I = *impl_;
	namespace r = rt::gif::reg;
	if (I.xfer_pending && !mem_.transfer_active()) I.apply_transfer();
	const uint32_t nreg = tag.nreg;
	for (uint32_t l = 0; l < loops; ++l)
		for (uint32_t k = 0; k < nreg; ++k) {
			const rt::gif::Qword& q = *data++;
			const uint8_t dsc = tag.reg(k);
			if (dsc == rt::gif::desc::kNop) continue;
			rt::gif::GsWrite w;
			if (!rt::gif::expand_packed(dsc, q, q_latch, w.reg, w.value)) continue;
			++stats_.writes;
			switch (w.reg) {
			case r::kRgbaq: I.rgbaq = w.value; break;
			case r::kSt: I.st = w.value; break;
			case r::kUv: I.uv = w.value; break;
			case r::kFog: I.fogreg = w.value; break;
			default: I.vertex(w); break;  // XYZF2, XYZ2, XYZF3, XYZ3
			}
		}
}

void Renderer::gs_image(rt::gif::Path, const rt::gif::Qword* data, size_t qwords) {
	if (!impl_) return;
	stats_.image_qwords += qwords;
	impl_->setup_ok = false;
	mem_.image(data, qwords);
	// (R4: LocalMemory stamps the pages again with every piece of data that changes a byte, so a
	// texture decoded between TRXDIR and the data is not kept with the old texels, and an upload of
	// the bytes memory holds leaves the stamps as they were.)
	if (!mem_.transfer_active()) impl_->apply_transfer();
}

void Renderer::gs_priv_write(uint32_t offset, uint64_t value) {
	if (!impl_) return;
	if (offset < 0x100) impl_->priv[(offset >> 4) & 15] = value;
}

void Renderer::set_register(uint8_t reg, uint64_t value) {
	if (!impl_) return;
	namespace r = rt::gif::reg;
	switch (reg) {
	case r::kXyzf2: case r::kXyz2: case r::kXyzf3: case r::kXyz3: case r::kTrxdir: case kMarkerReg: return;
	default: break;
	}
	gs_write(rt::gif::GsWrite{reg, value, rt::gif::Path::None, 0});
	if (reg == r::kPrim) impl_->vcount = 0;
}

void Renderer::vsync(uint32_t field) {
	(void)field;
	if (!impl_) return;
	Impl& I = *impl_;
	I.apply_transfer();
	I.flush();
	PresentDesc p;
	if (presenting_ && I.display_source(&p)) {
		++stats_.presents;
		if (p.packed32) ++stats_.movie_frames;
	} else {
		p = PresentDesc{};
	}
	p.show = presenting_;
	if (presenting_ && hook_.frame) p.frame_id = hook_.frame();
	// PI4: the frame is on its way to the display (its record waits for the backend's steps).
	if (p.frame_id && hook_.present_step && backend_->reports_present_steps())
		hook_.present_step(p.frame_id, kPresentHanded,
		                   std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count());
	if (ui_ && !ui_->empty()) {
		p.ui = ui_;
		p.ui_atlas = ui_atlas_;
	}
	backend_->present(p);
	++stats_.vsyncs;
	++I.vsyncs;
	I.setup_ok = false;
	I.evict();
	static const bool texfresh = std::getenv("RT_RENDER_TEXFRESH") != nullptr;  // (debugging: no texture kept past a VBLANK)
	if (texfresh) {
		for (auto& [k, e] : I.cache) I.release_entry(e);
		I.cache.clear();
	}
	if (I.frame_tex_ms > stats_.tex_frame_max_ms) {
		stats_.tex_frame_max_ms = I.frame_tex_ms;
		stats_.tex_frame_max_vsync = stats_.vsyncs;
	}
	if (I.frame_tex_ms > 8.0) ++stats_.tex_frames_over_8ms;
	I.frame_tex_ms = 0;
	if (I.pack) {
		I.evict_images();
		const double ms = I.frame_asset_ms;
		stats_.asset_ms += ms;
		if (ms > stats_.asset_frame_max_ms) {
			stats_.asset_frame_max_ms = ms;
			stats_.asset_frame_max_vsync = stats_.vsyncs;
		}
		if (ms > 8.0) ++stats_.asset_frames_over_8ms;
		if (static FILE* al = std::getenv("RT_RENDER_ASSETLOG") ? std::fopen(std::getenv("RT_RENDER_ASSETLOG"), "w") : nullptr; al && ms > 2.0)
			std::fprintf(al, "%llu asset_ms %.2f wait_ms %.2f note_ms %.2f hashes %llu scene 0x%x\n", (unsigned long long)stats_.vsyncs, ms,
			             I.frame_wait_ms, I.frame_note_ms, (unsigned long long)I.frame_hashes, scene_);
		I.frame_asset_ms = I.frame_wait_ms = I.frame_note_ms = 0;
		I.frame_hashes = 0;
		I.frame_upload = 0;
	}
}

void Renderer::asset_note(const AssetNote& n) {
	if (!impl_) return;
	++stats_.asset_notes;
	impl_->note_asset(n);
	auto& v = impl_->notes;
	for (AssetNote& o : v)
		if (o.dbp == n.dbp && o.dpsm == n.dpsm) {
			o = n;
			return;
		}
	v.push_back(n);
}

void Renderer::load_memory(const uint8_t* bytes) {
	if (!impl_) return;
	Impl& I = *impl_;
	I.setup_ok = false;
	I.flush();
	while (!I.targets.empty()) I.drop_target(I.targets.size() - 1);
	mem_.load(bytes);
}

void Renderer::set_output(uint32_t width, uint32_t height, float scale_x, float scale_y) {
	if (!impl_) return;
	Impl& I = *impl_;
	I.setup_ok = false;
	if (width && height) backend_->set_drawable_size(width, height);
	if (!(scale_x > 0 && scale_y > 0) || (scale_x == opt_.scale_x && scale_y == opt_.scale_y)) return;
	I.flush();
	opt_.scale_x = scale_x;
	opt_.scale_y = scale_y;
	// Every target re-made at the new scale from its picture (stretched once).
	for (Impl::Target& t : I.targets) {
		uint32_t tw, th;
		I.target_pixels(t, &tw, &th);
		const int n = backend_->create_texture(tw, th, is_depth(t.fam) ? TexFmt::R32U : TexFmt::RGBA8U, true, nullptr, 0);
		backend_->stretch_texture(n, t.tex);
		I.movie.forget(t.tex);
		backend_->release_texture(t.tex);
		t.tex = n;
		t.tw = t.aw = tw;
		t.th = t.ah = th;
	}
	for (auto& [k, id] : I.scratch_depth) backend_->release_texture(id);
	I.scratch_depth.clear();
}

bool Renderer::set_ui_font(const std::string& png, std::string* err) {
	if (!backend_) {
		if (err) *err = "rt_render: not open";
		return false;
	}
	uint32_t w = 0, h = 0;
	std::vector<uint8_t> rgba;
	if (!backend_->decode_image(png, &w, &h, &rgba)) {
		if (err) *err = "rt_render: cannot read the UI font " + png;
		return false;
	}
	ui_atlas_ = backend_->adopt_image(backend_->make_image(w, h, rgba.data()));
	if (!ui_atlas_ && err) *err = "rt_render: the UI font's texture";
	return ui_atlas_ != 0;
}

void Renderer::present_ui(bool picture) {
	if (!impl_) return;
	Impl& I = *impl_;
	PresentDesc p;
	if (picture) {
		I.apply_transfer();
		I.flush();
	}
	if (!picture || !I.display_source(&p)) p = PresentDesc{};
	p.show = true;
	p.ui = ui_;
	p.ui_atlas = ui_atlas_;
	backend_->present(p);
}

bool Renderer::read_screen(uint32_t w, uint32_t h, bool picture, Frame* f) {
	*f = Frame{};
	if (!impl_ || !w || !h) return false;
	Impl& I = *impl_;
	PresentDesc p;
	if (picture) {
		I.apply_transfer();
		I.flush();
	}
	if (!picture || !I.display_source(&p)) p = PresentDesc{};
	p.ui = ui_;
	p.ui_atlas = ui_atlas_;
	p.screen = true;
	if (!backend_->read_picture(p, w, h, &f->rgba)) return false;
	f->width = w;
	f->height = h;
	return true;
}

const char* Renderer::backend_name() const { return backend_ ? backend_->name() : "none"; }

BackendTimes Renderer::backend_times() const {
	BackendTimes t;
	if (backend_) backend_->times(&t);
	return t;
}

bool Renderer::read_frame(Frame* f) {
	*f = Frame{};
	if (!impl_) return false;
	Impl& I = *impl_;
	I.apply_transfer();
	I.flush();
	PresentDesc p;
	if (!I.display_source(&p)) return false;
	if (p.packed32) {
		// A movie frame (R3): the picture as presented, at the size an FB0 frame has at the target
		// scale (scaled once from the frame).
		const uint32_t w = std::max(1u, uint32_t(std::lround(double(p.rect.w) * opt_.scale_x)));
		const uint32_t h = std::max(1u, uint32_t(std::lround(double(p.rect.h) * opt_.scale_y)));
		if (backend_->read_picture(p, w, h, &f->rgba)) {
			f->width = w;
			f->height = h;
			return true;
		}
	}
	std::vector<uint8_t> px;
	if (!backend_->read_texture(p.src, p.rect, &px)) return false;
	const uint32_t w = uint32_t(p.rect.w), h = uint32_t(p.rect.h), rows = p.line_double ? h * 2 : h;
	f->width = w;
	f->height = rows;
	f->rgba.resize(size_t(w) * rows * 4);
	for (uint32_t y = 0; y < rows; ++y) {
		const uint8_t* s = &px[size_t(p.line_double ? y / 2 : y) * w * 4];
		uint8_t* d = &f->rgba[size_t(y) * w * 4];
		for (uint32_t x = 0; x < w; ++x) {
			d[4 * x] = s[4 * x];
			d[4 * x + 1] = s[4 * x + 1];
			d[4 * x + 2] = s[4 * x + 2];
			d[4 * x + 3] = 0xff;
		}
	}
	return true;
}

bool Renderer::read_target(uint32_t fbp, uint32_t fbw, uint32_t p, uint32_t w, uint32_t h, Frame* f) {
	*f = Frame{};
	if (!impl_) return false;
	Impl& I = *impl_;
	I.apply_transfer();
	I.flush();
	uint32_t yoff = 0;
	Impl::Target* t = I.find_target(fbp * 32, fbw, family(p), &yoff);
	if (!t) return false;
	const double sx = double(t->tw) / t->w, sy = double(t->th) / t->h;
	const Rect r{0, int(std::lround(yoff * sy)), std::min(int(t->tw), int(std::lround(w * sx))),
	             std::min(int(t->th) - int(std::lround(yoff * sy)), int(std::lround(h * sy)))};
	if (r.w <= 0 || r.h <= 0) return false;
	std::vector<uint8_t> px;
	if (!backend_->read_texture(t->tex, r, &px)) return false;
	f->width = uint32_t(r.w);
	f->height = uint32_t(r.h);
	f->rgba = std::move(px);
	for (size_t i = 3; i < f->rgba.size(); i += 4) f->rgba[i] = 0xff;
	if (p == psm::kCt16 || p == psm::kCt16s) {
		// (stored expanded already)
	}
	return true;
}

uint64_t Renderer::refusal_total() const {
	uint64_t n = 0;
	for (const auto& [k, m] : refusals_)
		for (const auto& [r, c] : m) n += c;
	return n;
}

void Renderer::print_stats(std::FILE* f) const {
	const Stats& s = stats_;
	std::fprintf(f,
	             "render backend %s vsyncs %llu presents %llu prims %llu triangles %llu sprites %llu draws %llu vertices %llu "
	             "dropped_copy %llu refused %llu\n",
	             backend_ ? backend_->name() : "none", (unsigned long long)s.vsyncs, (unsigned long long)s.presents,
	             (unsigned long long)s.prims, (unsigned long long)s.triangles, (unsigned long long)s.sprites,
	             (unsigned long long)s.draws, (unsigned long long)s.vertices, (unsigned long long)s.dropped_copy,
	             (unsigned long long)s.refused_prims);
	std::fprintf(f,
	             "render targets %llu dropped %llu trims %llu grows %llu updates %llu feedback %llu reused %llu textures decoded %llu hits %llu "
	             "from_target %llu mb %.1f evicted %llu tex_ms %.1f clut_loads %llu transfers %llu local_copies %llu "
	             "asset_notes %llu asset_textures %llu\n",
	             (unsigned long long)s.targets, (unsigned long long)s.targets_dropped, (unsigned long long)s.target_trims,
	             (unsigned long long)s.target_grows,
	             (unsigned long long)s.target_updates, (unsigned long long)s.feedback_copies,
	             (unsigned long long)s.feedback_reused, (unsigned long long)s.tex_decodes,
	             (unsigned long long)s.tex_hits, (unsigned long long)s.tex_from_target, double(s.tex_bytes) / 1048576.0,
	             (unsigned long long)s.tex_evictions, s.tex_ms, (unsigned long long)s.clut_loads,
	             (unsigned long long)s.transfers, (unsigned long long)s.local_copies, (unsigned long long)s.asset_notes,
	             (unsigned long long)s.asset_textures);
	std::fprintf(f, "render tex_tile_updates %llu tex_tiles %llu tex_frame_max_ms %.2f at_vsync %llu tex_frames_over_8ms %llu\n",
	             (unsigned long long)s.tex_tile_updates, (unsigned long long)s.tex_tiles, s.tex_frame_max_ms,
	             (unsigned long long)s.tex_frame_max_vsync, (unsigned long long)s.tex_frames_over_8ms);
	std::fprintf(f,
	             "render tex_same %llu tex_rgba %llu setup_reused %llu markers %llu skinned_draws %llu skinned_tris %llu "
	             "ext_sprites %llu font_glyphs %llu upload_qwords %llu skipped %llu\n",
	             (unsigned long long)s.tex_same, (unsigned long long)s.tex_rgba, (unsigned long long)s.setup_reused,
	             (unsigned long long)s.markers,
	             (unsigned long long)s.skinned_draws, (unsigned long long)s.skinned_tris, (unsigned long long)s.ext_sprites,
	             (unsigned long long)s.font_glyphs, (unsigned long long)mem_.stats().image_qwords,
	             (unsigned long long)mem_.stats().skipped_qwords);
	if (impl_ && impl_->pack) {
		const AssetPack::Stats ps = impl_->pack->stats();
		std::fprintf(f,
		             "render assets %llu stale %llu rep_prims %llu pending %llu spans %llu no_palette %llu images %llu mb %.1f "
		             "waits %llu wait_ms %.1f note_ms %.1f upload_ms %.1f asset_ms %.1f frame_max_ms %.2f at_vsync %llu frames_over_8ms %llu pack_names %llu "
		             "decoded %llu failed %llu png_only %llu decode_ms %.1f prefetch_files %llu prefetch_done %llu prefetch_mb %.1f "
		             "prefetch_done_ms %.0f first_2d %llu first_2d_ready %llu\n",
		             (unsigned long long)s.assets, (unsigned long long)s.assets_stale, (unsigned long long)s.rep_prims,
		             (unsigned long long)s.rep_pending, (unsigned long long)s.rep_spans, (unsigned long long)s.rep_no_palette,
		             (unsigned long long)s.rep_images, s.rep_mb, (unsigned long long)s.rep_waits, s.rep_wait_ms, s.asset_note_ms,
		             s.asset_upload_ms, s.asset_ms,
		             s.asset_frame_max_ms, (unsigned long long)s.asset_frame_max_vsync,
		             (unsigned long long)s.asset_frames_over_8ms, (unsigned long long)ps.names, (unsigned long long)ps.decoded,
		             (unsigned long long)ps.failed, (unsigned long long)ps.png_only, ps.decode_ms, (unsigned long long)ps.pf_files,
		             (unsigned long long)ps.pf_done, double(ps.pf_bytes) / 1048576.0, ps.pf_done_ms,
		             (unsigned long long)s.rep_2d_first, (unsigned long long)s.rep_2d_ready);
	}
	if (impl_)
		std::fprintf(f, "render movie sprites %llu frames_shown %llu\n", (unsigned long long)impl_->movie.sprites(),
		             (unsigned long long)s.movie_frames);
	for (const auto& [k, m] : refusals_)
		for (const auto& [r, c] : m)
			std::fprintf(f, "render refusal scene 0x%05x %s %llu\n", k, r.c_str(), (unsigned long long)c);
	std::fprintf(f, "render refusals %llu\n", (unsigned long long)refusal_total());
}

}  // namespace rt::render
