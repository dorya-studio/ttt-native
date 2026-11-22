// SPDX-License-Identifier: GPL-3.0-or-later
//
// gs.cpp -- SoftGs (include/rt_gs/gs.h, README.md). Register layouts are from the GS User's
// Manual [T] and checked against the GIFReg* bitfields of the reference emulator's
// pcsx2/GS/GSRegs.h [V]; every local memory address comes from our swizzle (swizzle.h,
// rt_gs_mem). The rasterisation is our own code (README.md section 3 lists what it does not
// do); the pixel pipeline follows the order and the rules of the
// pin's GSDrawScanline (texture function, fog, alpha test with AFAIL, destination alpha test,
// depth test, blending, COLCLAMP, FBA, FBMSK/ZMSK), cited at each step ("the pin": the pinned
// ARMSX2 revision used as the behavioural reference; its paths are relative to pcsx2/GS).
#include "rt_gs/gs.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>

#include "swizzle.h"

namespace rt::gs {

namespace {

// GS general register addresses beyond rt::gif::reg [V GS/GSRegs.h:85-139].
constexpr uint8_t kTex1_1 = 0x14, kTex1_2 = 0x15, kXyoffset1 = 0x18, kXyoffset2 = 0x19,
                  kPrmodecont = 0x1a, kPrmode = 0x1b, kTexclut = 0x1c, kTexa = 0x3b, kFogcol = 0x3d,
                  kScissor1 = 0x40, kScissor2 = 0x41, kAlpha1 = 0x42, kAlpha2 = 0x43, kColclamp = 0x46,
                  kTest1 = 0x47, kTest2 = 0x48, kPabe = 0x49, kFba1 = 0x4a, kFba2 = 0x4b, kFrame1 = 0x4c,
                  kFrame2 = 0x4d, kZbuf1 = 0x4e, kZbuf2 = 0x4f;
// Privileged register offsets [V GS/GS.h:207 window decode; GSRegs.h GSPrivRegSet].
constexpr uint32_t kPmode = 0x0000, kSmode2 = 0x0020, kDispfb1 = 0x0070, kDisplay1 = 0x0080,
                   kDispfb2 = 0x0090, kDisplay2 = 0x00a0, kBgcolor = 0x00e0;
// TEX2 replaces PSM and CBP..CLD of TEX0 [V GSState.cpp ApplyTEX0 / GIFRegTEX2].
constexpr uint64_t kTex2Mask = 0xFFFFFFE003F00000ull;
// Indexed and high-bit texture modes beyond psm:: [V GSRegs.h enum GS_PSM].
constexpr uint32_t kT8h = 0x1b, kT4hl = 0x24, kT4hh = 0x2c;

int clamp255(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }

int64_t floor_div(int64_t n, int64_t d) {  // d > 0
	int64_t q = n / d;
	if ((n % d) != 0 && n < 0) --q;
	return q;
}

float f32(uint32_t v) {
	float f;
	static_assert(sizeof f == sizeof v);
	__builtin_memcpy(&f, &v, sizeof f);
	return f;
}

// A row's band: groups of 8 rows interleaved over the workers; band -1 is every row.
inline bool in_band(int y, int band, int nbands) { return band < 0 || ((y >> 3) % nbands) == band; }

unsigned default_threads() {
	if (const char* e = std::getenv("RT_GS_THREADS")) {
		const long n = std::strtol(e, nullptr, 10);
		if (n >= 1) return unsigned(std::min(n, 64L));
	}
	const unsigned hc = std::thread::hardware_concurrency();
	return hc == 0 ? 1 : std::min(hc, 8u);
}

}  // namespace

using mem::address;
using mem::bits;
using mem::bpp_of;
using mem::colour_psm;
using mem::expand16;
using mem::expand24;
using mem::from16;
using mem::indexed;
using mem::swizzle_of;
using mem::to16;

uint64_t Frame::hash() const {
	uint64_t h = 0xcbf29ce484222325ull;
	auto mix = [&h](uint8_t b) { h = (h ^ b) * 0x100000001b3ull; };
	for (int i = 0; i < 4; ++i) mix(uint8_t(width >> (8 * i)));
	for (int i = 0; i < 4; ++i) mix(uint8_t(height >> (8 * i)));
	for (uint8_t b : rgba) mix(b);
	return h;
}

SoftGs::SoftGs() : threads_(default_threads()) {}

void SoftGs::reset() {
	drain();
	mem_.reset();
	prim_ = prmode_ = rgbaq_ = st_ = uv_ = fogreg_ = 0;
	texa_ = texclut_ = fogcol_ = pabe_ = 0;
	prmodecont_ = colclamp_ = 1;
	std::fill(std::begin(clut_), std::end(clut_), uint16_t(0));
	tex_ = Tex{};
	stats_ = DrawStats{};
	ctx_[0] = ctx_[1] = Ctx{};
	vcount_ = strip_n_ = 0;
	std::fill(std::begin(priv_), std::end(priv_), uint64_t(0));
	unsup_ = Unsupported{};
	pixels_ = 0;
	batches_ = serial_prims_ = 0;
}

// ---------------------------------------------------------------------------------------
// Local memory.

uint32_t SoftGs::load(uint32_t bpp, uint32_t a) const {
	const uint8_t* vm = mem_.data();
	switch (bpp) {
	case 32: case 24: {
		const size_t o = (size_t(a) * 4) % kVramBytes;
		uint32_t v;
		std::memcpy(&v, &vm[o], 4);  // little-endian hosts only (darwin-aarch64, windows-x86_64)
		return bpp == 24 ? (v & 0xffffff) : v;
	}
	case 16: {
		const size_t o = (size_t(a) * 2) % kVramBytes;
		return uint32_t(vm[o]) | uint32_t(vm[o + 1]) << 8;
	}
	case 8: return vm[size_t(a) % kVramBytes];
	case 4: {
		const uint8_t b = vm[(size_t(a) >> 1) % kVramBytes];
		return (a & 1) ? (b >> 4) : (b & 15u);
	}
	default: return 0;
	}
}

uint32_t SoftGs::read_pixel(uint32_t p, uint32_t bp, uint32_t bw, int x, int y) const {
	sync();
	return mem_.read_pixel(p, bp, bw, x, y);
}

void SoftGs::write_pixel(uint32_t p, uint32_t bp, uint32_t bw, int x, int y, uint32_t v) {
	sync();
	mem_.write_pixel(p, bp, bw, x, y, v);
}

void SoftGs::store(uint32_t bpp, uint32_t a, uint32_t v) {
	uint8_t* vm = mem_.data();
	switch (bpp) {
	case 32: case 24: {
		const size_t o = (size_t(a) * 4) % kVramBytes;
		std::memcpy(&vm[o], &v, bpp == 24 ? 3 : 4);  // CT24/Z24 keep the top byte
		break;
	}
	case 16: {
		const size_t o = (size_t(a) * 2) % kVramBytes;
		vm[o] = uint8_t(v);
		vm[o + 1] = uint8_t(v >> 8);
		break;
	}
	case 8: vm[size_t(a) % kVramBytes] = uint8_t(v); break;
	case 4: {
		uint8_t& b = vm[(size_t(a) >> 1) % kVramBytes];
		b = (a & 1) ? uint8_t((b & 0x0f) | ((v & 15) << 4)) : uint8_t((b & 0xf0) | (v & 15));
		break;
	}
	default: break;
	}
}

// ---------------------------------------------------------------------------------------
// Registers.

const SoftGs::Ctx& SoftGs::ctx() const { return ctx_[bits(attrs(), 9, 1)]; }

uint64_t SoftGs::attrs() const {
	// PRMODECONT.AC = 0: attributes from PRMODE, type from PRIM [V GSState.cpp, GIFRegPRMODECONT].
	return (prmodecont_ & 1) ? prim_ : ((prmode_ & ~uint64_t(7)) | (prim_ & 7));
}

void SoftGs::gs_write(const rt::gif::GsWrite& w) {
	namespace r = rt::gif::reg;
	switch (w.reg) {
	case r::kPrim:
		prim_ = w.value & 0x7ff;
		vcount_ = strip_n_ = 0;
		break;
	case r::kRgbaq: rgbaq_ = w.value; break;
	case r::kSt: st_ = w.value; break;
	case r::kUv: uv_ = w.value; break;
	case r::kFog: fogreg_ = w.value; break;
	case r::kXyzf2: case r::kXyz2: case r::kXyzf3: case r::kXyz3: {
		const Ctx& c = ctx();
		const bool f = w.reg == r::kXyzf2 || w.reg == r::kXyzf3;
		Vertex v;
		v.x = int32_t(bits(w.value, 0, 16)) - int32_t(bits(c.xyoffset, 0, 16));
		v.y = int32_t(bits(w.value, 16, 16)) - int32_t(bits(c.xyoffset, 32, 16));
		v.z = f ? bits(w.value, 32, 24) : bits(w.value, 32, 32);
		v.fog = f ? bits(w.value, 56, 8) : bits(fogreg_, 56, 8);
		v.rgba = uint32_t(rgbaq_);
		v.q = f32(uint32_t(rgbaq_ >> 32));
		v.s = f32(uint32_t(st_));
		v.t = f32(uint32_t(st_ >> 32));
		v.u = int32_t(bits(uv_, 0, 14));
		v.v = int32_t(bits(uv_, 16, 14));
		if (vcount_ < 3) vq_[vcount_++] = v;
		kick(w.reg == r::kXyzf2 || w.reg == r::kXyz2);
		break;
	}
	case r::kTex0_1: case r::kTex0_2:
		ctx_[w.reg & 1].tex0 = w.value;
		if (w.flags & rt::gif::kClutLoad) load_clut(w.value);
		break;
	case r::kTex2_1: case r::kTex2_2: {
		uint64_t& t = ctx_[w.reg & 1].tex0;
		t = (t & ~kTex2Mask) | (w.value & kTex2Mask);
		if (w.flags & rt::gif::kClutLoad) load_clut(t);
		break;
	}
	case r::kClamp1: case r::kClamp2: ctx_[w.reg & 1].clamp = w.value; break;
	case kTex1_1: case kTex1_2: ctx_[w.reg & 1].tex1 = w.value; break;
	case kXyoffset1: case kXyoffset2: ctx_[w.reg & 1].xyoffset = w.value; break;
	case kPrmodecont: prmodecont_ = w.value; break;
	case kPrmode: prmode_ = w.value; break;
	case kTexclut: texclut_ = w.value; break;
	case kTexa: texa_ = w.value; break;
	case kFogcol: fogcol_ = w.value; break;
	case kScissor1: case kScissor2: ctx_[w.reg & 1].scissor = w.value; break;
	case kAlpha1: case kAlpha2: ctx_[w.reg & 1].alpha = w.value; break;
	case kColclamp: colclamp_ = w.value; break;
	case kTest1: case kTest2: ctx_[(w.reg - kTest1) & 1].test = w.value; break;
	case kPabe: pabe_ = w.value; break;
	case kFba1: case kFba2: ctx_[w.reg & 1].fba = w.value; break;
	case kFrame1: case kFrame2: ctx_[w.reg & 1].frame = w.value; break;
	case kZbuf1: case kZbuf2: ctx_[w.reg & 1].zbuf = w.value; break;
	case r::kBitbltbuf: mem_.set_bitbltbuf(w.value); break;
	case r::kTrxpos: mem_.set_trxpos(w.value); break;
	case r::kTrxreg: mem_.set_trxreg(w.value); break;
	case r::kTrxdir:
		switch (bits(w.value, 0, 2)) {
		case 0: {
			// The pages the transfer may write (the bound of submit()); the whole memory when it wraps.
			const MemRange r = mem_.start_transfer();
			xfer_range_ = Range{r.lo, r.hi, 0};
			break;
		}
		case 2: {
			// Through a temporary (LocalMemory::local_copy), after the queued primitives.
			drain();
			const auto t0 = std::chrono::steady_clock::now();
			if (mem_.local_copy()) ++stats_.local_copies;
			else ++unsup_.transfer_psm;
			stats_.draw_ns += uint64_t(
			    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
			break;
		}
		default: mem_.stop_transfer(); ++unsup_.transfer_dir; break;
		}
		break;
	default: break;
	}
}

void SoftGs::gs_priv_write(uint32_t offset, uint64_t value) { priv_[(offset >> 4) & 15] = value; }

// ---------------------------------------------------------------------------------------
// CLUT and texels.

void SoftGs::load_clut(uint64_t t0) {
	// The CLUT buffer load at a TEX0/TEX2 write whose CLD asks for it (rt_gif sets kClutLoad by
	// the pin's rule, GSState.cpp:3079-3096) [V GSClut.cpp:147-185, 212]; LocalMemory::load_clut.
	if (!indexed(bits(t0, 20, 6))) return;
	{
		// The load reads local memory: wait for the queued primitives only when one of them may
		// write the CLUT's pages (the queued ones keep their own snapshot of the CLUT buffer).
		const MemRange r = LocalMemory::clut_range(t0, texclut_);
		if (r.hi >= kVramBytes || overlaps_queued(Range{r.lo, r.hi, 0})) drain();
	}
	clut_fresh_ = false;
	mem_.load_clut(t0, texclut_, clut_);
	++stats_.clut_loads;
}

uint32_t SoftGs::texel(const Tex& t, uint64_t texa, const uint16_t* clut, int u, int v) const {
	// CLAMP: REPEAT, CLAMP, REGION_CLAMP, REGION_REPEAT [V GSRegs.h GIFRegCLAMP; GSDrawScanline.cpp Wrap].
	auto wrap = [](int c, uint32_t mode, int size, int mn, int mx) {
		switch (mode) {
		case 0: return c & (size - 1);
		case 1: return std::clamp(c, 0, size - 1);
		case 2: return std::clamp(c, mn, mx);
		default: return (c & mn) | mx;
		}
	};
	u = wrap(u, t.wms, int(t.tw), int(t.minu), int(t.maxu));
	v = wrap(v, t.wmt, int(t.th), int(t.minv), int(t.maxv));
	uint32_t idx, a = 0;
	if (!address(t.swz, t.psm, u, v, t.tbp, t.tbw, &a)) return 0;
	switch (t.psm) {
	case psm::kCt32: return load(32, a);
	case psm::kCt24: return expand24(load(24, a), texa);
	case psm::kCt16: case psm::kCt16s: return expand16(load(16, a), texa);
	case psm::kT8: idx = load(8, a); break;
	case psm::kT4: idx = load(4, a); break;
	case kT8h: case kT4hl: case kT4hh: {
		// The index sits in the top byte or nibble of a 32-bit word [V GSLocalMemory.h ReadTexel8H/4HL/4HH].
		const uint32_t word = load(32, a);
		idx = t.psm == kT8h ? (word >> 24) : t.psm == kT4hl ? ((word >> 24) & 15) : (word >> 28);
		break;
	}
	default: return 0;
	}
	const bool n256 = t.psm == psm::kT8 || t.psm == kT8h;
	if (t.cpsm == psm::kCt32 || t.cpsm == psm::kCt24) {
		const uint32_t e = n256 ? idx : ((t.csa & 15) * 16 + idx);
		return uint32_t(clut[e & 255]) | uint32_t(clut[(e & 255) + 256]) << 16;
	}
	const uint32_t e = n256 ? idx : (t.csa * 16 + idx);
	return expand16(clut[e & 511], texa);
}

uint32_t SoftGs::sample(const Tex& t, uint64_t texa, const uint16_t* clut, float u, float v) const {
	if (!t.bilinear) return texel(t, texa, clut, int(std::floor(u)), int(std::floor(v)));
	// Bilinear on texel centres [V GSDrawScanline.cpp SampleTexture, LTF: u - 0.5].
	u -= 0.5f;
	v -= 0.5f;
	const float fu = std::floor(u), fv = std::floor(v);
	const int u0 = int(fu), v0 = int(fv);
	const float a = u - fu, b = v - fv;
	const uint32_t c00 = texel(t, texa, clut, u0, v0), c10 = texel(t, texa, clut, u0 + 1, v0), c01 = texel(t, texa, clut, u0, v0 + 1),
	               c11 = texel(t, texa, clut, u0 + 1, v0 + 1);
	uint32_t out = 0;
	for (int k = 0; k < 32; k += 8) {
		const float t0 = float((c00 >> k) & 255) * (1 - a) + float((c10 >> k) & 255) * a;
		const float t1 = float((c01 >> k) & 255) * (1 - a) + float((c11 >> k) & 255) * a;
		out |= uint32_t(clamp255(int(t0 * (1 - b) + t1 * b + 0.5f))) << k;
	}
	return out;
}

// ---------------------------------------------------------------------------------------
// The pixel pipeline (the order of GSDrawScanline::DrawScanline [V Renderers/SW/GSDrawScanline.cpp]).

void SoftGs::setup_draw(uint64_t a) {
	const Ctx& c = ctx();
	Draw& d = dr_;
	d.sx0 = int(bits(c.scissor, 0, 11));
	d.sx1 = int(bits(c.scissor, 16, 11));
	d.sy0 = int(bits(c.scissor, 32, 11));
	d.sy1 = int(bits(c.scissor, 48, 11));
	d.fbp = bits(c.frame, 0, 9) * 32;
	d.fbw = bits(c.frame, 16, 6);
	d.fpsm = bits(c.frame, 24, 6);
	d.msk = bits(c.frame, 32, 32);
	d.fcolour = colour_psm(d.fpsm);
	d.rpsm = d.fpsm == psm::kCt24 ? psm::kCt32 : d.fpsm;
	d.fswz = swizzle_of(d.rpsm);
	d.rbpp = bpp_of(d.rpsm);
	d.wbpp = bpp_of(d.fpsm);
	d.f16 = d.fpsm == psm::kCt16 || d.fpsm == psm::kCt16s;
	d.f24 = d.fpsm == psm::kCt24;
	d.m16 = to16(d.msk) | (d.msk & 0x80000000u ? 0x8000 : 0);
	d.zpsm = 0x30 | bits(c.zbuf, 24, 4);
	d.zbp = bits(c.zbuf, 0, 9) * 32;
	d.zswz = swizzle_of(d.zpsm);
	d.zbpp = bpp_of(d.zpsm);
	d.zmax = d.zpsm == psm::kZ24 ? 0xffffffu : (d.zpsm == psm::kZ16 || d.zpsm == psm::kZ16s) ? 0xffffu : 0xffffffffu;
	d.tex = bits(a, 4, 1) && (indexed(tex_.psm) || colour_psm(tex_.psm));
	d.fst = bits(a, 8, 1) != 0;
	d.fge = bits(a, 5, 1) != 0;
	d.abe = bits(a, 6, 1) != 0;
	d.iip = bits(a, 3, 1) != 0;
	d.tme = bits(a, 4, 1) != 0;
	d.pabe = bits(pabe_, 0, 1) != 0;
	d.colclamp = bits(colclamp_, 0, 1) != 0;
	d.fba = bits(c.fba, 0, 1) != 0;
	const uint64_t test = c.test;
	d.ate = bits(test, 0, 1) != 0;
	d.atst = bits(test, 1, 3);
	d.aref = bits(test, 4, 8);
	d.afail = bits(test, 12, 2);
	d.date = bits(test, 14, 1) != 0;
	d.datm = bits(test, 15, 1);
	d.zte = bits(test, 16, 1) != 0;
	d.ztst = bits(test, 17, 2);
	d.zmsk = bits(c.zbuf, 32, 1) != 0;
	d.ba = bits(c.alpha, 0, 2);
	d.bb = bits(c.alpha, 2, 2);
	d.bc = bits(c.alpha, 4, 2);
	d.bd = bits(c.alpha, 6, 2);
	d.bfix = int(bits(c.alpha, 32, 8));
	d.fogr = int(bits(fogcol_, 0, 8));
	d.fogg = int(bits(fogcol_, 8, 8));
	d.fogb = int(bits(fogcol_, 16, 8));
	d.texa = texa_;
}

void SoftGs::shade(const Job& j, Counters& cnt, int x, int y, const Px& in) {
	const Draw& d = j.d;  // setup_draw() of this primitive
	if (x < d.sx0 || x > d.sx1 || y < d.sy0 || y > d.sy1) return;
	uint32_t msk = d.msk;
	if (!d.fcolour) {
		++cnt.frame_psm;
		return;
	}
	int r = in.r, g = in.g, b = in.b, al = in.a;
	// Texture function (TFX) and TCC [V GSDrawScanline.cpp AlphaTFX/ColorTFX; GS manual 3.4.4].
	if (d.tex) {
		const Tex& t = j.t;
		float tu, tv;
		if (d.fst) {
			tu = in.u;
			tv = in.v;
		} else {
			const float q = in.q != 0 ? in.q : 1e-30f;
			tu = in.s / q * float(t.tw);
			tv = in.t / q * float(t.th);
		}
		const uint32_t tc = sample(t, d.texa, cnt.clut, tu, tv);
		const int tr = int(tc & 255), tg = int((tc >> 8) & 255), tb = int((tc >> 16) & 255), ta = int(tc >> 24);
		switch (t.tfx) {
		case 0:  // MODULATE
			r = clamp255((tr * r) >> 7);
			g = clamp255((tg * g) >> 7);
			b = clamp255((tb * b) >> 7);
			if (t.tcc) al = clamp255((ta * al) >> 7);
			break;
		case 1:  // DECAL
			r = tr;
			g = tg;
			b = tb;
			if (t.tcc) al = ta;
			break;
		default:  // HIGHLIGHT (2), HIGHLIGHT2 (3)
			r = clamp255(((tr * r) >> 7) + al);
			g = clamp255(((tg * g) >> 7) + al);
			b = clamp255(((tb * b) >> 7) + al);
			if (t.tcc) al = t.tfx == 2 ? clamp255(ta + al) : ta;
			break;
		}
	}
	// Fog: (F * C + (256 - F) * FOGCOL) >> 8 [V Renderers/SW/GSDrawScanline.cpp:1806-1836].
	if (d.fge) {
		const int f = in.fog;
		r = (f * r + (256 - f) * d.fogr) >> 8;
		g = (f * g + (256 - f) * d.fogg) >> 8;
		b = (f * b + (256 - f) * d.fogb) >> 8;
	}
	// Alpha test and AFAIL [V GSDrawScanline.cpp:769-834].
	bool fb_write = true, z_write = true;
	if (d.ate) {
		const int aref = int(d.aref);
		bool pass;
		switch (d.atst) {
		case 0: pass = false; break;
		case 1: pass = true; break;
		case 2: pass = al < aref; break;
		case 3: pass = al <= aref; break;
		case 4: pass = al == aref; break;
		case 5: pass = al >= aref; break;
		case 6: pass = al > aref; break;
		default: pass = al != aref; break;
		}
		if (!pass) {
			switch (d.afail) {
			case 0: return;                                   // KEEP
			case 1: z_write = false; break;                   // FB_ONLY
			case 2: fb_write = false; break;                  // ZB_ONLY
			default: z_write = false; msk |= 0xff000000u; break;  // RGB_ONLY
			}
		}
	}
	// Depth test [V GSDrawScanline.cpp:1120-1121; GSRendererSW.cpp:978 (ZTE = 0: no Z write)].
	const uint32_t z = std::min(in.z, d.zmax);  // Z24 and Z16/16S saturate
	// One address per buffer serves its read and its write (the same mode's swizzle).
	uint32_t za = 0;
	bool zok = false;
	if (d.zte) {
		if (d.ztst == 0) return;
		zok = address(d.zswz, d.zpsm, x, y, d.zbp, d.fbw, &za);
		if (d.ztst >= 2) {
			const uint32_t zd = zok ? load(d.zbpp, za) : 0;
			if (d.ztst == 2 ? z < zd : z <= zd) return;
		}
	}
	z_write = z_write && d.zte && !d.zmsk;
	// The destination colour (and the destination alpha test, DATE/DATM).
	uint32_t fa = 0;
	const bool fok = address(d.fswz, d.rpsm, x, y, d.fbp, d.fbw, &fa);
	const uint32_t draw = fok ? load(d.rbpp, fa) : 0;
	const uint32_t dc = d.f16 ? from16(draw) : draw;
	const int dr = int(dc & 255), dg = int((dc >> 8) & 255), db = int((dc >> 16) & 255);
	const int da = d.f24 ? 0x80 : int(dc >> 24);
	if (d.date && uint32_t((da >> 7) & 1) != d.datm) return;
	// Blending: ((A - B) * C >> 7) + D, A/B/D in {Cs, Cd, 0}, C in {As, Ad, FIX}; PABE skips it
	// when As bit 7 is clear; COLCLAMP clamps or wraps [V GSDrawScanline.cpp AlphaBlend, ColClamp].
	if (d.abe && !(d.pabe && al < 0x80)) {
		const int cs[3] = {r, g, b}, cd[3] = {dr, dg, db};
		const int cc = d.bc == 0 ? al : d.bc == 1 ? da : d.bfix;
		int o[3];
		for (int k = 0; k < 3; ++k) {
			auto pick = [&](uint32_t sel) { return sel == 0 ? cs[k] : sel == 1 ? cd[k] : 0; };
			o[k] = (((pick(d.ba) - pick(d.bb)) * cc) >> 7) + pick(d.bd);
		}
		r = o[0];
		g = o[1];
		b = o[2];
	}
	if (d.colclamp) {
		r = clamp255(r);
		g = clamp255(g);
		b = clamp255(b);
	} else {
		r &= 255;
		g &= 255;
		b &= 255;
	}
	if (d.fba) al |= 0x80;
	if (z_write && zok) store(d.zbpp, za, z);
	if (!fb_write) return;
	const uint32_t rgba = uint32_t(r) | uint32_t(g) << 8 | uint32_t(b) << 16 | uint32_t(al & 255) << 24;
	if (fok) {
		if (!d.f16) {
			// CT24 writes the low three bytes only (store keeps the top byte).
			store(d.wbpp, fa, (draw & msk) | (rgba & ~msk));
		} else {
			const uint32_t m16 = msk == d.msk ? d.m16 : to16(msk) | (msk & 0x80000000u ? 0x8000 : 0);
			store(16, fa, (draw & m16) | (to16(rgba) & ~m16 & 0xffff));
		}
	}
	++cnt.pixels;
}

// ---------------------------------------------------------------------------------------
// Primitives.

void SoftGs::kick(bool draw) {
	const uint64_t a = attrs();
	const uint32_t type = bits(a, 0, 3);
	const uint32_t need = type == 0 ? 1 : (type == 1 || type == 2 || type == 6) ? 2 : type == 7 ? 1 : 3;
	if (vcount_ < need) return;
	if (draw) {
		const auto t0 = std::chrono::steady_clock::now();
		const Ctx& c = ctx();
		++stats_.prims;
		if (bits(a, 7, 1)) ++unsup_.aa1;
		if (bits(a, 6, 1)) ++stats_.blended;
		if (bits(a, 5, 1)) ++stats_.fogged;
		if (bits(c.test, 0, 1)) ++stats_.atested;
		if (bits(c.test, 16, 1) && bits(c.test, 17, 2) > 1) ++stats_.ztested;
		if (bits(a, 4, 1)) {
			++stats_.textured;
			const uint64_t t = c.tex0, cl = c.clamp;
			tex_.tbp = bits(t, 0, 14);
			tex_.tbw = bits(t, 14, 6);
			tex_.psm = bits(t, 20, 6);
			tex_.tw = 1u << std::min(bits(t, 26, 4), 10u);
			tex_.th = 1u << std::min(bits(t, 30, 4), 10u);
			tex_.tcc = bits(t, 34, 1);
			tex_.tfx = bits(t, 35, 2);
			tex_.cpsm = bits(t, 51, 4);
			tex_.csa = bits(t, 56, 5);
			tex_.wms = bits(cl, 0, 2);
			tex_.wmt = bits(cl, 2, 2);
			tex_.minu = bits(cl, 4, 10);
			tex_.maxu = bits(cl, 14, 10);
			tex_.minv = bits(cl, 24, 10);
			tex_.maxv = bits(cl, 34, 10);
			tex_.bilinear = bits(c.tex1, 5, 1) != 0;  // MMAG = LINEAR
			tex_.swz = swizzle_of(tex_.psm);
			if (!indexed(tex_.psm) && !colour_psm(tex_.psm)) ++unsup_.tex_psm;
		}
		setup_draw(a);
		Job j;
		bool queue = true;
		switch (type) {
		case 0: j.kind = 0; break;
		case 1: case 2: ++unsup_.lines; queue = false; break;
		case 3: case 4: case 5:
			if (bits(a, 3, 1)) ++stats_.gouraud;
			j.kind = 2;
			break;
		case 6: j.kind = 1; break;
		default: queue = false; break;  // 7 is reserved
		}
		if (queue) {
			j.v[0] = vq_[0];
			j.v[1] = vq_[1];
			j.v[2] = vq_[2];
			j.d = dr_;
			j.t = tex_;
			submit(j);
		}
		if (threads_ <= 1)
			stats_.draw_ns += uint64_t(
			    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
	}
	++strip_n_;
	switch (type) {
	case 2: vq_[0] = vq_[1]; vcount_ = 1; break;                   // line strip
	case 4: vq_[0] = vq_[1]; vq_[1] = vq_[2]; vcount_ = 2; break;  // triangle strip
	case 5: vq_[1] = vq_[2]; vcount_ = 2; break;                   // triangle fan
	default: vcount_ = 0; break;
	}
}

void SoftGs::run_job(const Job& j, int band, int nbands, Counters& c) {
	switch (j.kind) {
	case 0: {
		// A point: the vertex's values through the pixel pipeline at the rounded position.
		const Vertex& v = j.v[0];
		const int x = (v.x + 8) >> 4, y = (v.y + 8) >> 4;
		if (!in_band(y, band, nbands)) return;
		Px in{int(v.rgba & 255), int((v.rgba >> 8) & 255), int((v.rgba >> 16) & 255), int(v.rgba >> 24), v.z, v.s, v.t, v.q,
		      float(v.u) / 16.f, float(v.v) / 16.f, int(v.fog)};
		shade(j, c, x, y, in);
		break;
	}
	case 1: draw_sprite(j, band, nbands, c); break;
	default: draw_triangle(j, band, nbands, c); break;
	}
}

void SoftGs::draw_sprite(const Job& j, int band, int nbands, Counters& cnt) {
	// Pixel (px, py) is covered when its integer position lies in [x0, x1) x [y0, y1) in 12.4
	// fixed point [T GS User's Manual, sprite drawing]. Colour, Z and fog come from the second
	// vertex; texture coordinates are interpolated linearly from the first to the second.
	const Vertex& a = j.v[0];
	const Vertex& b = j.v[1];
	const Draw& d = j.d;
	const int32_t x0 = std::min(a.x, b.x), x1 = std::max(a.x, b.x);
	const int32_t y0 = std::min(a.y, b.y), y1 = std::max(a.y, b.y);
	const int32_t sx0 = d.sx0, sx1 = d.sx1, sy0 = d.sy0, sy1 = d.sy1;
	const bool fst = d.fst, tme = d.tme;
	const float aqs = a.q != 0 ? a.s / a.q : 0, aqt = a.q != 0 ? a.t / a.q : 0;
	const float bqs = b.q != 0 ? b.s / b.q : 0, bqt = b.q != 0 ? b.t / b.q : 0;
	const float dx = float(b.x - a.x), dy = float(b.y - a.y);
	Px in{int(b.rgba & 255), int((b.rgba >> 8) & 255), int((b.rgba >> 16) & 255), int(b.rgba >> 24), b.z, 0, 0, 1,
	      0, 0, int(b.fog)};
	// The columns' texture coordinate depends on px only: computed once per sprite (and band)
	// with the same float expression as per pixel.
	const int32_t pxs = std::max((x0 + 15) >> 4, sx0);
	int32_t pxe = pxs;  // one past the last column
	while (pxe * 16 < x1 && pxe <= sx1) ++pxe;
	if (pxe <= pxs) return;
	thread_local std::vector<float> span;
	bool span_done = false;
	for (int32_t py = std::max((y0 + 15) >> 4, sy0); py * 16 < y1 && py <= sy1; ++py) {
		if (!in_band(py, band, nbands)) continue;
		if (tme && !span_done) {
			span.resize(size_t(pxe - pxs));
			for (int32_t px = pxs; px < pxe; ++px) {
				const float tx = dx != 0 ? float(px * 16 - a.x) / dx : 0;
				span[size_t(px - pxs)] = fst ? (float(a.u) + (float(b.u) - float(a.u)) * tx) / 16.f : aqs + (bqs - aqs) * tx;
			}
			span_done = true;
		}
		const float ty = dy != 0 ? float(py * 16 - a.y) / dy : 0;
		in.v = (float(a.v) + (float(b.v) - float(a.v)) * ty) / 16.f;
		in.t = aqt + (bqt - aqt) * ty;
		for (int32_t px = pxs; px < pxe; ++px) {
			if (tme) {
				if (fst) in.u = span[size_t(px - pxs)];
				else in.s = span[size_t(px - pxs)];
			}
			shade(j, cnt, px, py, in);
		}
	}
}

void SoftGs::draw_triangle(const Job& j, int band, int nbands, Counters& cnt) {
	// Edge functions sampled at integer pixel positions with a top-left fill rule [T];
	// attributes by barycentric weights: colour flat from the kicking vertex unless IIP, Z and
	// fog linear, ST and Q linear with the divide per pixel (perspective), UV linear.
	const Vertex& a = j.v[0];
	const Vertex& b = j.v[1];
	const Vertex& c = j.v[2];
	const Vertex* v[3] = {&a, &b, &c};
	const int64_t area = int64_t(b.x - a.x) * (c.y - a.y) - int64_t(b.y - a.y) * (c.x - a.x);
	if (area == 0) return;
	if (area < 0) std::swap(v[1], v[2]);
	const Draw& d = j.d;
	const bool iip = d.iip, tme = d.tme;
	// Z and fog are read only by the depth test and the fog step.
	const bool need_z = d.zte, need_fog = d.fge;
	int32_t minx = std::min({a.x, b.x, c.x}), maxx = std::max({a.x, b.x, c.x});
	int32_t miny = std::min({a.y, b.y, c.y}), maxy = std::max({a.y, b.y, c.y});
	minx = std::max(minx, int32_t(d.sx0) * 16);
	maxx = std::min(maxx, int32_t(d.sx1) * 16);
	miny = std::max(miny, int32_t(d.sy0) * 16);
	maxy = std::min(maxy, int32_t(d.sy1) * 16);
	// Attributes are interpolated from the vertices sorted by (y, x), so the same triangle
	// gives the same values whatever its kick order: multipass drawing with ZTST GEQUAL relies
	// on equal Z (the pin's setup sorts the same way, Renderers/SW/GSRendererSW.cpp, I).
	const Vertex* o[3] = {&a, &b, &c};
	std::sort(o, o + 3, [](const Vertex* l, const Vertex* r) { return l->y != r->y ? l->y < r->y : l->x < r->x; });
	const Vertex &A = *o[0], &B = *o[1], &C = *o[2];
	const double inv = 1.0 / double(int64_t(B.x - A.x) * (C.y - A.y) - int64_t(B.y - A.y) * (C.x - A.x));
	auto ch = [](uint32_t rgba, int k) { return double((rgba >> (8 * k)) & 255); };
	Px in{int(c.rgba & 255), int((c.rgba >> 8) & 255), int((c.rgba >> 16) & 255), int(c.rgba >> 24), c.z, 0, 0, 1,
	      0, 0, int(c.fog)};
	// Edge e passes at (px, py) when w = ex * (16 py - p0.y) - ey * (16 px - p0.x) >= t, with
	// t = 0 on a top-left edge and 1 otherwise (w > 0, or w == 0 on a top-left edge). w is
	// linear in px, so each row's covered pixels are one interval, solved exactly in integers.
	struct Edge {
		int64_t ex, ey, x0, y0, t;
	} e[3];
	for (int k = 0; k < 3; ++k) {
		const Vertex& p0 = *v[k];
		const Vertex& p1 = *v[(k + 1) % 3];
		e[k].ex = p1.x - p0.x;
		e[k].ey = p1.y - p0.y;
		e[k].x0 = p0.x;
		e[k].y0 = p0.y;
		const bool top_left = (e[k].ey < 0) || (e[k].ey == 0 && e[k].ex > 0);
		e[k].t = top_left ? 0 : 1;
	}
	const int64_t cyb = C.y - A.y, cxb = C.x - A.x, bxb = B.x - A.x, byb = B.y - A.y;
	for (int32_t py = (miny + 15) >> 4; py * 16 <= maxy; ++py) {
		if (!in_band(py, band, nbands)) continue;
		int64_t lo = (minx + 15) >> 4, hi = maxx >> 4;  // px * 16 <= maxx
		for (int k = 0; k < 3 && lo <= hi; ++k) {
			// w(px) = c0 + kx * px with c0 = ex * (16 py - y0) + ey * x0, kx = -16 ey.
			const int64_t c0 = e[k].ex * (int64_t(py) * 16 - e[k].y0) + e[k].ey * e[k].x0;
			const int64_t kx = -16 * e[k].ey;
			if (kx == 0) {
				if (c0 < e[k].t) hi = lo - 1;
			} else if (kx > 0) {
				lo = std::max(lo, -floor_div(c0 - e[k].t, kx));  // px >= ceil((t - c0) / kx)
			} else {
				hi = std::min(hi, floor_div(c0 - e[k].t, -kx));  // px <= floor((c0 - t) / -kx)
			}
		}
		const int64_t qy = int64_t(py) * 16 - A.y;
		for (int64_t px = lo; px <= hi; ++px) {
			// The weights' numerators are integers below 2^53, so double(n) * inv is the same
			// value as the double expression on qx and qy.
			const int64_t qx = px * 16 - A.x;
			const double lb = double(qx * cyb - qy * cxb) * inv;
			const double lc = double(bxb * qy - byb * qx) * inv;
			// The delta form: exact where the three values are equal (va * (1 - lb - lc) + ... lost
			// the last bit there, so a constant Z of 0xffff came out as 65534 and failed a GEQUAL
			// test against the same Z written by a sprite; render R1, the main menu's band).
			auto lerp = [&](double va, double vb, double vc) { return va + (vb - va) * lb + (vc - va) * lc; };
			if (iip) {
				in.r = clamp255(int(lerp(ch(A.rgba, 0), ch(B.rgba, 0), ch(C.rgba, 0))));
				in.g = clamp255(int(lerp(ch(A.rgba, 1), ch(B.rgba, 1), ch(C.rgba, 1))));
				in.b = clamp255(int(lerp(ch(A.rgba, 2), ch(B.rgba, 2), ch(C.rgba, 2))));
				in.a = clamp255(int(lerp(ch(A.rgba, 3), ch(B.rgba, 3), ch(C.rgba, 3))));
			}
			if (need_z) {
				const double z = lerp(A.z, B.z, C.z);
				in.z = z <= 0 ? 0u : z >= 4294967295.0 ? 0xffffffffu : uint32_t(z);
			}
			if (need_fog) in.fog = clamp255(int(lerp(A.fog, B.fog, C.fog)));
			if (tme) {
				in.s = float(lerp(A.s, B.s, C.s));
				in.t = float(lerp(A.t, B.t, C.t));
				in.q = float(lerp(A.q, B.q, C.q));
				in.u = float(lerp(A.u, B.u, C.u)) / 16.f;
				in.v = float(lerp(A.v, B.v, C.v)) / 16.f;
			}
			shade(j, cnt, int(px), py, in);
		}
	}
}

// ---------------------------------------------------------------------------------------
// Drawing threads. A batch is a run of queued primitives that the band workers draw in order,
// each worker its own rows (groups of 8 rows, interleaved). The result equals drawing each
// primitive at its kick when, within the batch, no two pixels in different rows share a byte of
// local memory that one of them writes: every frame and Z write of the batch goes to a layout
// (base, width, swizzle) that either equals another write's or shares no page with it, no
// texture page the batch reads is written in it, and no written row reaches past its buffer's
// width (which would alias it with a row further down). submit() checks this per primitive by
// page ranges (conservative) and starts a new batch, or draws the primitive alone on the
// calling thread, where it does not hold.

namespace {

using mem::page_dims;
constexpr uint32_t kPage = 8192;

}  // namespace

struct SoftGs::Pool {
	explicit Pool(SoftGs* g, unsigned n) : gs(g), cnt(n) {
		for (unsigned k = 0; k < n; ++k) th.emplace_back([this, k, n] { worker(int(k), int(n)); });
	}
	~Pool() {
		{
			std::lock_guard<std::mutex> l(m);
			quit = true;
		}
		cv.notify_all();
		for (auto& t : th) t.join();
	}
	void launch(const std::vector<Job>* j, const uint16_t* cl) {
		{
			std::lock_guard<std::mutex> l(m);
			jobs = j;
			cluts = cl;
			remaining = int(th.size());
			t0 = std::chrono::steady_clock::now();
			++gen;
		}
		cv.notify_all();
	}
	void wait() {
		std::unique_lock<std::mutex> l(m);
		done.wait(l, [this] { return remaining == 0; });
	}
	void worker(int band, int nbands) {
		uint64_t seen = 0;
		for (;;) {
			const std::vector<Job>* j;
			const uint16_t* cl;
			{
				std::unique_lock<std::mutex> l(m);
				cv.wait(l, [&] { return quit || gen != seen; });
				if (quit) return;
				seen = gen;
				j = jobs;
				cl = cluts;
			}
			Counters& c = cnt[size_t(band)];
			for (const Job& job : *j) {
				c.clut = cl ? cl + size_t(job.clut) * 512 : nullptr;
				gs->run_job(job, band, nbands, c);
			}
			std::lock_guard<std::mutex> l(m);
			if (--remaining == 0) {
				ns += uint64_t(
				    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
				done.notify_all();
			}
		}
	}
	SoftGs* gs;
	std::vector<Counters> cnt;
	std::vector<std::thread> th;
	std::mutex m;
	std::condition_variable cv, done;
	const std::vector<Job>* jobs = nullptr;
	const uint16_t* cluts = nullptr;
	uint64_t gen = 0, ns = 0;
	int remaining = 0;
	bool quit = false;
	std::chrono::steady_clock::time_point t0;
};

SoftGs::~SoftGs() {
	drain();
	pool_.reset();
}

void SoftGs::set_threads(unsigned n) {
	drain();
	pool_.reset();
	threads_ = std::clamp(n, 1u, 64u);
}

void SoftGs::sync() const { const_cast<SoftGs*>(this)->drain(); }

void SoftGs::load_vram(const uint8_t* bytes) {
	drain();
	mem_.load(bytes);
}

void SoftGs::drain() {
	flush_building();
	wait_running();
}

void SoftGs::wait_running() {
	if (!running_active_) return;
	pool_->wait();
	for (Counters& c : pool_->cnt) {
		pixels_ += c.pixels;
		unsup_.frame_psm += c.frame_psm;
		c = Counters{};
	}
	stats_.draw_ns += pool_->ns;
	pool_->ns = 0;
	running_active_ = false;
	rw_.clear();
	rr_.clear();
}

void SoftGs::flush_building() {
	if (building_.empty()) {
		bw_.clear();
		br_.clear();
		return;
	}
	wait_running();
	std::swap(running_, building_);
	building_.clear();
	std::swap(running_clut_, building_clut_);
	building_clut_.clear();
	clut_fresh_ = false;
	rw_.swap(bw_);
	rr_.swap(br_);
	bw_.clear();
	br_.clear();
	if (!pool_) pool_ = std::make_unique<Pool>(this, threads_);
	running_active_ = true;
	++batches_;
	pool_->launch(&running_, running_clut_.empty() ? nullptr : running_clut_.data());
}

void SoftGs::queue(const Job& j) {
	building_.push_back(j);
	if (j.d.tex && indexed(j.t.psm)) {
		if (!clut_fresh_) {
			building_clut_.insert(building_clut_.end(), std::begin(clut_), std::end(clut_));
			clut_fresh_ = true;
		}
		building_.back().clut = uint32_t(building_clut_.size() / 512 - 1);
	}
	if (building_.size() >= 1024) flush_building();
}

void SoftGs::submit(const Job& j) {
	Counters direct;
	direct.clut = clut_;
	auto draw_here = [&] {
		run_job(j, -1, 1, direct);
		pixels_ += direct.pixels;
		unsup_.frame_psm += direct.frame_psm;
	};
	if (threads_ <= 1) {
		draw_here();
		return;
	}
	const Draw& d = j.d;
	// The rows and columns the primitive can touch (scissored bounding box).
	const int nv = j.kind == 0 ? 1 : j.kind == 1 ? 2 : 3;
	int32_t vx0 = j.v[0].x, vx1 = j.v[0].x, vy0 = j.v[0].y, vy1 = j.v[0].y;
	for (int k = 1; k < nv; ++k) {
		vx0 = std::min(vx0, j.v[k].x);
		vx1 = std::max(vx1, j.v[k].x);
		vy0 = std::min(vy0, j.v[k].y);
		vy1 = std::max(vy1, j.v[k].y);
	}
	const int64_t ylo = std::max<int64_t>(d.sy0, (vy0 >> 4) - 1), yhi = std::min<int64_t>(d.sy1, (vy1 >> 4) + 1);
	const int64_t xhi = std::min<int64_t>(d.sx1, (vx1 >> 4) + 1);
	(void)vx0;
	if (!d.fcolour || yhi < ylo) {  // touches no local memory
		queue(j);
		return;
	}
	// Local memory the primitive writes (frame, Z) and reads besides them (texture; Z when only
	// tested). A range with a layout key is touched at the pixel's own position in that layout;
	// key 0 (a texture) anywhere inside the range.
	Range w[2], rd[2];
	int nw = 0, nr = 0;
	bool unsafe = false;
	auto layout_range = [&](uint32_t bp, uint32_t bw, uint32_t p, Range& out) {
		uint32_t pw, ph;
		page_dims(p, pw, ph);
		if (bw == 0 || xhi >= int64_t(bw) * pw) {  // rows past the width alias rows further down
			unsafe = true;
			return;
		}
		const uint64_t lo = uint64_t(bp) * 256 + uint64_t(ylo / ph) * bw * kPage;
		const uint64_t hi = uint64_t(bp) * 256 + uint64_t(yhi / ph + 1) * bw * kPage;
		if (hi > kVramBytes) {  // the address wraps
			unsafe = true;
			return;
		}
		out = Range{uint32_t(lo), uint32_t(hi), (uint64_t(bp) << 32) | (uint64_t(bw) << 8) | p | (uint64_t(1) << 63)};
	};
	layout_range(d.fbp, d.fbw, d.rpsm, w[nw++]);
	if (d.zte && d.ztst != 0 && d.zbpp != 0) {
		if (!d.zmsk) layout_range(d.zbp, d.fbw, d.zpsm, w[nw++]);
		else if (d.ztst >= 2) layout_range(d.zbp, d.fbw, d.zpsm, rd[nr++]);
	}
	if (!unsafe && d.tex) rd[nr++] = texture_range(j, nv);
	auto over = [](const Range& a, const Range& b) { return a.lo < b.hi && b.lo < a.hi; };
	// A read meets a write unless both are the same layout (then it is the same pixel, drawn by
	// the same band in primitive order).
	auto clash = [&](const Range& r, const Range& wr) { return over(r, wr) && (r.key == 0 || r.key != wr.key); };
	if (!unsafe && nw == 2 && w[0].key != w[1].key && over(w[0], w[1])) unsafe = true;
	for (int k = 0; k < nw && !unsafe; ++k)
		for (int i = 0; i < nr; ++i)
			if (clash(rd[i], w[k])) unsafe = true;
	if (unsafe) {  // its own pixels depend on each other across rows: draw it here, in order
		drain();
		++serial_prims_;
		draw_here();
		return;
	}
	bool conflict = bw_.size() + br_.size() > 32;
	for (int k = 0; k < nw && !conflict; ++k) {
		for (const Range& r : bw_)
			if (r.key != w[k].key && over(r, w[k])) conflict = true;
		for (const Range& r : br_)
			if (clash(r, w[k])) conflict = true;
	}
	for (int i = 0; i < nr && !conflict; ++i)
		for (const Range& r : bw_)
			if (clash(rd[i], r)) conflict = true;
	if (conflict) flush_building();
	auto add = [](std::vector<Range>& v, const Range& n) {
		for (Range& r : v)
			if (r.key == n.key && r.lo <= n.hi && n.lo <= r.hi) {
				r.lo = std::min(r.lo, n.lo);
				r.hi = std::max(r.hi, n.hi);
				return;
			}
		v.push_back(n);
	};
	for (int k = 0; k < nw; ++k) add(bw_, w[k]);
	for (int i = 0; i < nr; ++i) add(br_, rd[i]);
	queue(j);
}

SoftGs::Range SoftGs::texture_range(const Job& j, int nv) const {
	// The texel coordinates the primitive can read: the hull of its vertices' coordinates (UV
	// and sprite ST are linear; perspective ST/Q with every Q > 0 stays inside the hull of the
	// vertices' S/Q), 2 texels of margin for rounding and the bilinear neighbour, then the wrap
	// mode; then the pages of those texels. The whole memory when it cannot be bounded.
	const Tex& t = j.t;
	const Range all{0, uint32_t(kVramBytes), 0};
	double u0 = 1e300, u1 = -1e300, v0 = 1e300, v1 = -1e300;
	for (int k = 0; k < nv; ++k) {
		const Vertex& v = j.v[k];
		double u, w;
		if (j.d.fst) {
			u = double(v.u) / 16.0;
			w = double(v.v) / 16.0;
		} else {
			if (!(v.q > 0) || !std::isfinite(v.s) || !std::isfinite(v.t) || !std::isfinite(v.q)) return all;
			u = double(v.s) / double(v.q) * double(t.tw);
			w = double(v.t) / double(v.q) * double(t.th);
		}
		u0 = std::min(u0, u);
		u1 = std::max(u1, u);
		v0 = std::min(v0, w);
		v1 = std::max(v1, w);
	}
	if (!(u1 - u0 < 1e6) || !(v1 - v0 < 1e6) || std::fabs(u0) > 1e6 || std::fabs(v0) > 1e6) return all;
	auto wrap = [](int64_t lo, int64_t hi, uint32_t mode, int64_t size, int64_t mn, int64_t mx, int64_t& olo, int64_t& ohi) {
		switch (mode) {
		case 0:
			if (hi - lo + 1 >= size || (lo & ~(size - 1)) != (hi & ~(size - 1))) {
				olo = 0;
				ohi = size - 1;
			} else {
				olo = lo & (size - 1);
				ohi = hi & (size - 1);
			}
			break;
		case 1:
			olo = std::clamp<int64_t>(lo, 0, size - 1);
			ohi = std::clamp<int64_t>(hi, 0, size - 1);
			break;
		case 2:
			if (mn > mx) {
				olo = std::min(mn, mx);
				ohi = std::max(mn, mx);
			} else {
				olo = std::clamp(lo, mn, mx);
				ohi = std::clamp(hi, mn, mx);
			}
			break;
		default:
			olo = 0;
			ohi = mn | mx;
			break;
		}
	};
	int64_t ulo, uhi, vlo, vhi;
	wrap(int64_t(std::floor(u0)) - 2, int64_t(std::floor(u1)) + 2, t.wms, t.tw, t.minu, t.maxu, ulo, uhi);
	wrap(int64_t(std::floor(v0)) - 2, int64_t(std::floor(v1)) + 2, t.wmt, t.th, t.minv, t.maxv, vlo, vhi);
	uint32_t pw, ph;
	page_dims(t.psm, pw, ph);
	const uint64_t ppr = t.tbw >> (pw == 128 ? 1 : 0);  // pages per page row [V pin_swizzle.h table_address]
	const uint64_t base = uint64_t(t.tbp) * 256;
	const uint64_t lo = base + uint64_t(vlo / ph) * ppr * kPage;
	const uint64_t hi = base + (uint64_t(vhi / ph) * ppr + uint64_t(uhi / pw) + 1) * kPage;
	if (hi > kVramBytes) return all;
	(void)ulo;
	return Range{uint32_t(lo), uint32_t(hi), 0};
}

// ---------------------------------------------------------------------------------------
// Transfers: host -> local (IMAGE) and local -> local (TRXDIR 2).

bool SoftGs::overlaps_queued(const Range& q) const {
	for (const auto* v : {&bw_, &br_, &rw_, &rr_})
		for (const Range& r : *v)
			if (r.lo < q.hi && q.lo < r.hi) return true;
	return false;
}

void SoftGs::gs_image(rt::gif::Path p, const rt::gif::Qword* data, size_t qwords) {
	(void)p;
	if (!mem_.transfer_active()) return;
	// Queued primitives that read or write the transfer's pages are drawn first; the others go
	// on drawing while the data lands in pages they do not touch.
	if (overlaps_queued(xfer_range_)) drain();
	const uint64_t before = mem_.stats().unsupported_psm;
	mem_.image(data, qwords);
	unsup_.transfer_psm += mem_.stats().unsupported_psm - before;
}

// ---------------------------------------------------------------------------------------
// CRTC readback (PCRTC: two read circuits and the merge circuit).

void SoftGs::read_circuit(int n, uint32_t w, uint32_t h, int ox, int oy, std::vector<uint32_t>& out) const {
	const uint64_t fb = priv_[(n == 0 ? kDispfb1 : kDispfb2) >> 4];
	const uint64_t disp = priv_[(n == 0 ? kDisplay1 : kDisplay2) >> 4];
	const uint32_t fbp = bits(fb, 0, 9) * 32, fbw = bits(fb, 9, 6), p = bits(fb, 15, 5), dbx = bits(fb, 32, 11),
	               dby = bits(fb, 43, 11);
	const uint32_t magh = bits(disp, 23, 4) + 1, magv = bits(disp, 27, 2) + 1;
	const uint64_t sm2 = priv_[kSmode2 >> 4];
	const bool field = bits(sm2, 0, 1) && bits(sm2, 1, 1);
	uint32_t cw = (bits(disp, 32, 12) + 1) / magh, chh = (bits(disp, 44, 11) + 1) / magv;
	if (field) chh = (chh + 1) >> 1;  // [V GSState.cpp:9572-9573]
	out.assign(size_t(w) * h, 0);
	if (!colour_psm(p)) return;
	for (uint32_t y = 0; y < h; ++y) {
		const int sy = int(y) - oy;
		if (sy < 0 || uint32_t(sy) >= chh) continue;
		for (uint32_t x = 0; x < w; ++x) {
			const int sx = int(x) - ox;
			if (sx < 0 || uint32_t(sx) >= cw) continue;
			uint32_t c = read_pixel(p, fbp, fbw, int((dbx + uint32_t(sx)) & 2047), int((dby + uint32_t(sy)) & 2047));
			if (p == psm::kCt16 || p == psm::kCt16s) c = from16(c);
			else if (p == psm::kCt24) c |= 0x80000000u;
			out[size_t(y) * w + x] = c;
		}
	}
}

Frame SoftGs::read_frame(bool line_double) const {
	sync();
	Frame f;
	const uint64_t pmode = priv_[kPmode >> 4];
	const bool en[2] = {(pmode & 1) != 0, (pmode & 2) != 0};
	if (!en[0] && !en[1]) return f;
	const uint64_t sm2 = priv_[kSmode2 >> 4];
	const bool field = bits(sm2, 0, 1) && bits(sm2, 1, 1);
	// The output rectangle is the first enabled circuit's; the other is placed by its DISPLAY
	// DX/DY offset in output pixels (the merge circuit's alignment [V GSState.cpp:9440-9520]).
	const int ref = en[0] ? 0 : 1;
	auto disp = [&](int n) { return priv_[(n == 0 ? kDisplay1 : kDisplay2) >> 4]; };
	const uint64_t rd = disp(ref);
	const uint32_t magh = bits(rd, 23, 4) + 1, magv = bits(rd, 27, 2) + 1;
	f.width = (bits(rd, 32, 12) + 1) / magh;
	f.height = (bits(rd, 44, 11) + 1) / magv;
	if (field) f.height = (f.height + 1) >> 1;
	std::vector<uint32_t> c[2];
	for (int n = 0; n < 2; ++n) {
		if (!en[n]) continue;
		const uint64_t d = disp(n);
		int ox = (int(bits(d, 0, 12)) - int(bits(rd, 0, 12))) / int(magh);
		int oy = (int(bits(d, 12, 11)) - int(bits(rd, 12, 11))) / int(magv);
		if (field) oy /= 2;
		read_circuit(n, f.width, f.height, ox, oy, c[n]);
	}
	const uint64_t bg = priv_[kBgcolor >> 4];
	const bool mmod = bits(pmode, 5, 1), slbg = bits(pmode, 7, 1);
	const uint32_t alp = bits(pmode, 8, 8);
	const uint32_t rows = line_double && field ? f.height * 2 : f.height;
	f.rgba.assign(size_t(f.width) * rows * 4, 0);
	for (uint32_t y = 0; y < f.height; ++y) {
		for (uint32_t x = 0; x < f.width; ++x) {
			const size_t i = size_t(y) * f.width + x;
			uint32_t out;
			if (en[0] && en[1]) {
				// Merge: circuit 1 over circuit 2 or BGCOLOR by ALP or circuit 1's alpha (0x80 = 1.0)
				// [V GSState.cpp PCRTC merge; Renderers/Common merge shader].
				const uint32_t top = c[0][i], bot = slbg ? uint32_t(bg & 0xffffff) : c[1][i];
				const uint32_t a = mmod ? alp : std::min(255u, (top >> 24) * 2);
				out = 0;
				for (int k = 0; k < 24; k += 8) {
					const uint32_t t = (top >> k) & 255, b = (bot >> k) & 255;
					out |= ((t * a + b * (255 - a) + 127) / 255) << k;
				}
			} else {
				out = c[ref][i];
			}
			for (uint32_t rep = 0; rep < (rows == f.height ? 1u : 2u); ++rep) {
				uint8_t* o = &f.rgba[((size_t(y) * (rows / f.height) + rep) * f.width + x) * 4];
				o[0] = uint8_t(out);
				o[1] = uint8_t(out >> 8);
				o[2] = uint8_t(out >> 16);
				o[3] = 0xff;  // the CRTC output is opaque; alpha only drives the merge circuit
			}
		}
	}
	f.height = rows;
	return f;
}

}  // namespace rt::gs
