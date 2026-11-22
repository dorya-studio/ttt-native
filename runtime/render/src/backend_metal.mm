// SPDX-License-Identifier: GPL-3.0-or-later
//
// The Metal backend of rt_render (backend.h). Colour targets are RGBA8Uint and depth targets
// R32Uint colour attachments holding the integer Z: the fragment shader reads both (programmable
// blending: Apple GPUs order attachment reads and writes per pixel in submission order) and runs
// the GS pixel pipeline in SoftGs's order (runtime/limbs/gs/src/gs.cpp SoftGs::shade, which
// follows ARMSX2's GSDrawScanline): texture (wrap, nearest or bilinear after the palette), TFX
// and TCC, fog, the alpha test with AFAIL, the depth test, the blend ((A - B) * C >> 7) + D,
// COLCLAMP, FBA, FBMSK, CT16 packing. Sprites compute their texture coordinates per pixel with
// SoftGs's float expression from the two vertices (flat attributes), so 2D draws match it texel
// for texel at 1x; triangles interpolate without perspective (S, T, Q divided per pixel).
// Compiled with fast math off; R6b: the pipelines above scale 1 come from a second copy
// compiled with fast math (set_fast_scaled). Objective-C++ with ARC.
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <ImageIO/ImageIO.h>
#import <CoreGraphics/CoreGraphics.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <string>
#include <vector>
#include <chrono>
#include <map>
#include <set>
#include <mutex>

#include "backend.h"
#include "rt_native/skin_msl.h"

namespace rt::render {

namespace {

const char* kShader = R"MSL(
#include <metal_stdlib>
using namespace metal;
// R6b: 1 in the library compiled with fast math for the pipelines above scale 1 (set_fast_scaled).
#ifndef RT_FAST_LIB
#define RT_FAST_LIB 0
#endif

struct GpuVertex {
	float x, y;
};

struct TriRec {
	int ax, ay, bx, by, cx, cy;
	uint za, zb, zc;
	uint ca, cb, cc;
	uint fog;
	int ua, va, ub, vb, uc, vc;
	float sa, ta, qa, sb, tb, qb, sc, tc, qc;
	uint misc;
	uint flat_rgba;
	uint rep, pad1;
};
constant uint kSprite = 1u, kColFlat = 2u, kZConst = 4u, kFogConst = 8u, kZFloat = 16u, kGlyph = 32u;

struct VU { float w, h; };

struct VOut {
	float4 pos [[position]];
};

vertex VOut vs_main(uint vid [[vertex_id]], const device GpuVertex* V [[buffer(0)]], constant VU& vu [[buffer(1)]]) {
	const GpuVertex g = V[vid];
	VOut o;
	o.pos = float4(g.x / vu.w * 2.0 - 1.0, 1.0 - g.y / vu.h * 2.0, 0.0, 1.0);
	return o;
}

// SoftGs::draw_triangle's attribute value at the pixel: va + (vb - va) lb + (vc - va) lc with
// lb = nb / d, lc = nc / d, as the exact rational num / d, truncated (num >= 0 inside).
static long tri_num(long a, long b, long c, long d, long nb, long nc) { return a * d + (b - a) * nb + (c - a) * nc; }
static long tri_int(long a, long b, long c, long d, long nb, long nc) {
	const long n = tri_num(a, b, c, d, nb, nc);
	return n <= 0 ? 0 : n / d;
}
// The same as a float (12.4 UV to texels: / 16 after).
static float tri_float(long a, long b, long c, long d, long nb, long nc) {
	const long n = tri_num(a, b, c, d, nb, nc);
	long q = n / d, r = n - q * d;
	if (r < 0) {
		q -= 1;
		r += d;
	}
	return float(q) + float(r) / float(d);
}

struct DrawU {
	uint flags, fpsm, fbmsk, zmax;
	uint atst, aref, afail, ztst;
	uint ba, bb, bc, bd;
	uint bfix, fogcol, tfx, tex_kind;
	uint ta0, ta1, aem, tw;
	uint th, wms, wmt, minu;
	uint maxu, minv, maxv, rx;
	uint ry, rw, rh, rep;
	float scale_x, scale_y, tsx, tsy;
	uint font, font_own, font_mapped;
	float font_spread;
};
struct RepRect { float x0, y0, x1, y1; };
constexpr sampler kRepLinear(coord::normalized, address::clamp_to_edge, filter::linear);
constexpr sampler kRepNearest(coord::normalized, address::clamp_to_edge, filter::nearest);
typedef array<texture2d<float>, 8> RepTex;

// R2: the draw state as function constants (FC_SPEC, set by the backend per pipeline variant):
// the compiler drops every path the state does not take. Without them (the generic pipeline)
// the state comes from DrawU at run time.
constant bool FC_SPEC [[function_constant(0)]];
constant uint FC_A [[function_constant(1)]];  // flags (bits 0-15), tex_kind (16-18), tfx (19-20), fpsm (21-22), ztst (23-24), atst (25-27), afail (28-29)
constant uint FC_B [[function_constant(2)]];  // ba, bb, bc, bd (2 bits each)
constant bool kSpec = is_function_constant_defined(FC_SPEC) && FC_SPEC;
// R4: above scale 1 (FC_FAST) triangles take their attributes from float barycentrics instead of
// SoftGs's 64-bit numerators (whose divisions dominate the fragment's cost); 1x stays exact.
constant bool FC_FAST [[function_constant(3)]];
constant bool kFastC = is_function_constant_defined(FC_FAST) && FC_FAST;
constant bool FC_NONOOP [[function_constant(4)]];  // (R6b: RT_RENDER_NO_NOOP=1, the no-op discard off)
constant bool no_noop = is_function_constant_defined(FC_NONOOP) && FC_NONOOP;
#define S_fast(u) (kSpec ? kFastC : ((u).scale_x != 1.0f || (u).scale_y != 1.0f))
#define S_flags(u) (kSpec ? ((FC_A >> 0u) & 65535u) : (u).flags)
#define S_tex_kind(u) (kSpec ? ((FC_A >> 16u) & 7u) : (u).tex_kind)
#define S_tfx(u) (kSpec ? ((FC_A >> 19u) & 3u) : (u).tfx)
#define S_atst(u) (kSpec ? ((FC_A >> 25u) & 7u) : (u).atst)
#define S_afail(u) (kSpec ? ((FC_A >> 28u) & 3u) : (u).afail)
#define S_ztst(u) (kSpec ? ((FC_A >> 23u) & 3u) : (u).ztst)
#define S_fpsm(u) (kSpec ? ((FC_A >> 21u) & 3u) : (u).fpsm)
#define S_ba(u) (kSpec ? ((FC_B >> 0u) & 3u) : (u).ba)
#define S_bb(u) (kSpec ? ((FC_B >> 2u) & 3u) : (u).bb)
#define S_bc(u) (kSpec ? ((FC_B >> 4u) & 3u) : (u).bc)
#define S_bd(u) (kSpec ? ((FC_B >> 6u) & 3u) : (u).bd)
constant uint kTme = 1u, kFst = 2u, kFge = 4u, kAbe = 8u, kPabe = 16u, kColclamp = 32u, kFba = 64u, kAte = 256u,
              kZte = 512u, kZmsk = 1024u, kBilinear = 2048u, kTcc = 4096u, kRgba = 8192u, kFont = 16384u, kRep = 32768u;
// R4: the samplers of an indexed texture's colours (kRgba): the filter, and per axis REPEAT (the
// whole texture) or a clamp (CLAMP: the whole texture; REGION_CLAMP: the decoded rectangle is the
// region), which is the GS's wrap of both texels of the bilinear pair.
constexpr sampler kSmpL00(coord::normalized, s_address::clamp_to_edge, t_address::clamp_to_edge, filter::linear);
constexpr sampler kSmpL10(coord::normalized, s_address::repeat, t_address::clamp_to_edge, filter::linear);
constexpr sampler kSmpL01(coord::normalized, s_address::clamp_to_edge, t_address::repeat, filter::linear);
constexpr sampler kSmpL11(coord::normalized, s_address::repeat, t_address::repeat, filter::linear);
constexpr sampler kSmpN00(coord::normalized, s_address::clamp_to_edge, t_address::clamp_to_edge, filter::nearest);
constexpr sampler kSmpN10(coord::normalized, s_address::repeat, t_address::clamp_to_edge, filter::nearest);
constexpr sampler kSmpN01(coord::normalized, s_address::clamp_to_edge, t_address::repeat, filter::nearest);
constexpr sampler kSmpN11(coord::normalized, s_address::repeat, t_address::repeat, filter::nearest);

static uint to16(uint c) {
	const uint r = (c >> 3) & 31u, g = (c >> 11) & 31u, b = (c >> 19) & 31u, a = (c >> 31) & 1u;
	return r | (g << 5) | (b << 10) | (a << 15);
}
static uint x5(uint v) { return (v << 3) | (v >> 2); }
static uint from16(uint c) {
	return x5(c & 31u) | (x5((c >> 5) & 31u) << 8) | (x5((c >> 10) & 31u) << 16) | ((c & 0x8000u) != 0u ? 0x80000000u : 0u);
}
static uint expand16(uint c, constant DrawU& u) {
	const uint rgb = from16(c & 0x7fffu) & 0xffffffu;
	uint a;
	if ((c & 0x8000u) != 0u) a = u.ta1;
	else a = (u.aem != 0u && (c & 0x7fffu) == 0u) ? 0u : u.ta0;
	return rgb | (a << 24);
}
static uint expand24(uint c, constant DrawU& u) {
	const uint rgb = c & 0xffffffu;
	const uint a = (u.aem != 0u && rgb == 0u) ? 0u : u.ta0;
	return rgb | (a << 24);
}
static int wrapc(int c, uint mode, int size, int mn, int mx) {
	switch (mode) {
	case 0u: return c & (size - 1);
	case 1u: return clamp(c, 0, size - 1);
	case 2u: return min(max(c, mn), mx);
	default: return (c & mn) | mx;
	}
}
static uint pack(uint4 c) { return c.r | (c.g << 8) | (c.b << 16) | (c.a << 24); }

static uint texel(int iu, int iv, constant DrawU& u, constant uint* pal, texture2d<uint> tex) {
	iu = wrapc(iu, u.wms, int(u.tw), int(u.minu), int(u.maxu));
	iv = wrapc(iv, u.wmt, int(u.th), int(u.minv), int(u.maxv));
	if (S_tex_kind(u) <= 4u) {
		const uint x = uint(clamp(iu - int(u.rx), 0, int(u.rw) - 1)), y = uint(clamp(iv - int(u.ry), 0, int(u.rh) - 1));
		const uint raw = tex.read(uint2(x, y)).r;
		switch (S_tex_kind(u)) {
		case 1u: return pal[raw & 255u];
		case 2u: return raw;
		case 3u: return expand24(raw, u);
		default: return expand16(raw, u);
		}
	}
	// A render target: the texel's centre at the target's scale.
	const uint tw = tex.get_width(), th = tex.get_height();
	const uint x = min(uint(max(0.0f, (float(iu + int(u.rx)) + 0.5f) * u.tsx)), tw - 1u);
	const uint y = min(uint(max(0.0f, (float(iv + int(u.ry)) + 0.5f) * u.tsy)), th - 1u);
	const uint c = pack(tex.read(uint2(x, y)));
	if (S_tex_kind(u) == 5u) return c;
	if (S_tex_kind(u) == 6u) return expand24(c, u);
	return expand16(to16(c), u);
}

static uint sample_rgba(float fu, float fv, constant DrawU& u, texture2d<float> rgba) {
	const float2 c = float2((fu - float(u.rx)) / float(u.rw), (fv - float(u.ry)) / float(u.rh));
	const uint w = ((u.wms == 0u || u.wms == 3u) ? 1u : 0u) | ((u.wmt == 0u || u.wmt == 3u) ? 2u : 0u);  // (3: a block, setup)
	float4 t;
	if ((S_flags(u) & kBilinear) != 0u) {
		switch (w) {
		case 0u: t = rgba.sample(kSmpL00, c); break;
		case 1u: t = rgba.sample(kSmpL10, c); break;
		case 2u: t = rgba.sample(kSmpL01, c); break;
		default: t = rgba.sample(kSmpL11, c); break;
		}
	} else {
		switch (w) {
		case 0u: t = rgba.sample(kSmpN00, c); break;
		case 1u: t = rgba.sample(kSmpN10, c); break;
		case 2u: t = rgba.sample(kSmpN01, c); break;
		default: t = rgba.sample(kSmpN11, c); break;
		}
	}
	const uint4 b = uint4(clamp(rint(t * 255.0f), 0.0f, 255.0f));
	return pack(b);
}
static uint sample_tex(float fu, float fv, constant DrawU& u, constant uint* pal, texture2d<uint> tex, texture2d<float> rgba) {
	if ((S_flags(u) & kRgba) != 0u) return sample_rgba(fu, fv, u, rgba);
	if (S_tex_kind(u) >= 5u && (u.tsx != 1.0f || u.tsy != 1.0f)) {
		// R4: a render target sampled above scale 1 (TTT's shadow texture 0x1ca under the floor): it
		// holds the picture at the output scale, so the pixel under the coordinate is read once
		// (the GS texel wrapped by the draw's modes, the position inside it kept) instead of the
		// four GS texels the filter would mix: sharper, and a quarter of the reads.
		const float iu = floor(fu), iv = floor(fv);
		const int wu = wrapc(int(iu), u.wms, int(u.tw), int(u.minu), int(u.maxu));
		const int wv = wrapc(int(iv), u.wmt, int(u.th), int(u.minv), int(u.maxv));
		const uint tw = tex.get_width(), th = tex.get_height();
		const uint x = min(uint(max(0.0f, (float(wu + int(u.rx)) + (fu - iu)) * u.tsx)), tw - 1u);
		const uint y = min(uint(max(0.0f, (float(wv + int(u.ry)) + (fv - iv)) * u.tsy)), th - 1u);
		const uint c = pack(tex.read(uint2(x, y)));
		if (S_tex_kind(u) == 5u) return c;
		if (S_tex_kind(u) == 6u) return expand24(c, u);
		return expand16(to16(c), u);
	}
	if ((S_flags(u) & kBilinear) == 0u) return texel(int(floor(fu)), int(floor(fv)), u, pal, tex);
	fu -= 0.5f;
	fv -= 0.5f;
	const float ffu = floor(fu), ffv = floor(fv);
	const int u0 = int(ffu), v0 = int(ffv);
	const float a = fu - ffu, b = fv - ffv;
	const uint c00 = texel(u0, v0, u, pal, tex), c10 = texel(u0 + 1, v0, u, pal, tex);
	const uint c01 = texel(u0, v0 + 1, u, pal, tex), c11 = texel(u0 + 1, v0 + 1, u, pal, tex);
	uint out = 0u;
	for (uint k = 0u; k < 32u; k += 8u) {
		const float t0 = float((c00 >> k) & 255u) * (1.0f - a) + float((c10 >> k) & 255u) * a;
		const float t1 = float((c01 >> k) & 255u) * (1.0f - a) + float((c11 >> k) & 255u) * a;
		out |= uint(clamp(int(t0 * (1.0f - b) + t1 * b + 0.5f), 0, 255)) << k;
	}
	return out;
}

// A replacement image (R2): the texel (fu, fv) of the window after the wrap mode, inside the
// image's rectangle, sampled from the image (the draw's filter: bilinear by the hardware, or the
// nearest texel of the image). False outside it (the native texel is drawn).
static bool rep_sample(float fu, float fv, constant DrawU& u, uint i, constant RepRect* rr, RepTex reps, thread uint& out) {
	float x = fu, y = fv;
	const float tw = float(u.tw), th = float(u.th);
	switch (u.wms) {
	case 0u: x -= floor(x / tw) * tw; break;
	case 1u: x = clamp(x, 0.0f, tw); break;
	case 2u: x = clamp(x, float(u.minu), float(u.maxu) + 1.0f); break;
	default: return false;
	}
	switch (u.wmt) {
	case 0u: y -= floor(y / th) * th; break;
	case 1u: y = clamp(y, 0.0f, th); break;
	case 2u: y = clamp(y, float(u.minv), float(u.maxv) + 1.0f); break;
	default: return false;
	}
	const RepRect r = rr[i];
	if (x < r.x0 || x > r.x1 || y < r.y0 || y > r.y1) return false;
	const float2 c = float2((x - r.x0) / (r.x1 - r.x0), (y - r.y0) / (r.y1 - r.y0));
	const float4 s = (S_flags(u) & kBilinear) != 0u ? reps[i].sample(kRepLinear, c) : reps[i].sample(kRepNearest, c);
	const uint4 b = uint4(clamp(rint(s * 255.0f), 0.0f, 255.0f));
	out = pack(b);
	return true;
}

// ---- R4: the HUD font (rt-boot --hud-font; the pin drawer native_hud_metal.mm's glyph(), on our
// texels): the glyph's shape from the font source, its colours from the live texture (the draw's
// CLUT), each pixel taking the colour of the nearest sheet texels of its class (fill or outline,
// hudfont_class.png). The sheet is the top 1024x240 of the T4HL UI page; the game's UVs address
// the same glyph in every source.
struct FontTex {
	texture2d<float> src;  // font.png (bitmap) or the SDF atlas
	texture2d<float> cls;  // hudfont_class.png
	texture2d<float> map;  // font_map.png (bitmap, mapped)
	texture2d<float> rgba;  // (R4: not the font: an indexed texture's colours, DrawU kRgba)
};
constant float2 kSheet = float2(1024.0f, 240.0f);
constant float3 kOutline = float3(41.0f, 16.0f, 16.0f) / 255.0f;  // the sheet's outline colour
static float4 ltex(int x, int y, constant DrawU& u, constant uint* pal, texture2d<uint> tex) {
	const uint c = texel(x, y, u, pal, tex);
	return float4(float(c & 255u), float((c >> 8) & 255u), float((c >> 16) & 255u), float(c >> 24));
}
static uint klass(texture2d<float> cls, int x, int y) {
	const uint2 p = uint2(clamp(x, 0, int(cls.get_width()) - 1), clamp(y, 0, int(cls.get_height()) - 1));
	const float v = cls.read(p).r;
	return v > 0.75f ? 2u : (v > 0.25f ? 1u : 0u);
}
static float4 class_colour(constant DrawU& u, constant uint* pal, texture2d<uint> tex, texture2d<float> cls, float uu, float vv,
                           uint want, bool ring, thread bool& ok) {
	const float x = uu - 0.5f, y = vv - 0.5f;
	const int x0 = int(floor(x)), y0 = int(floor(y));
	float4 acc = float4(0.0f);
	float ws = 0.0f;
	const int r0 = ring ? -1 : 0, r1 = ring ? 2 : 1;
	for (int dy = r0; dy <= r1; ++dy) {
		for (int dx = r0; dx <= r1; ++dx) {
			const int xx = x0 + dx, yy = y0 + dy;
			if (klass(cls, xx, yy) != want) continue;
			const float wx = (dx == 0 || dx == 1) ? max(1e-3f, 1.0f - abs(x - float(xx))) : 1e-3f;
			const float wy = (dy == 0 || dy == 1) ? max(1e-3f, 1.0f - abs(y - float(yy))) : 1e-3f;
			acc += ltex(xx, yy, u, pal, tex) * (wx * wy);
			ws += wx * wy;
		}
	}
	ok = ws > 0.0f;
	return ok ? acc / ws : float4(0.0f);
}
static float4 row_colour(constant DrawU& u, constant uint* pal, texture2d<uint> tex, texture2d<float> cls, float uu, float vv,
                         uint want, thread bool& ok) {
	const float y = vv - 0.5f;
	const int y0 = int(floor(y)), xc = int(floor(uu));
	const float fy = y - float(y0);
	float4 acc = float4(0.0f);
	float ws = 0.0f;
	for (int dy = 0; dy <= 1; ++dy) {
		const float wy = dy == 0 ? 1.0f - fy : fy;
		for (int dx = -8; dx <= 8; ++dx) {
			if (klass(cls, xc + dx, y0 + dy) != want) continue;
			const float wgt = wy / (1.0f + float(abs(dx)));
			acc += ltex(xc + dx, y0 + dy, u, pal, tex) * wgt;
			ws += wgt;
		}
	}
	ok = ws > 0.0f;
	return ok ? acc / ws : float4(0.0f);
}
static float4 glyph_mapped(constant DrawU& u, constant uint* pal, texture2d<uint> tex, texture2d<float> map, float2 uv) {
	const float2 sz = float2(map.get_width(), map.get_height());
	const float2 k = sz / kSheet;
	const float2 P = uv * k - 0.5f;
	const int2 q0 = int2(floor(P));
	const float2 f = P - float2(q0);
	float4 acc = float4(0.0f);
	float ws = 0.0f, cover = 0.0f;
	for (int j = 0; j < 2; ++j) {
		for (int i = 0; i < 2; ++i) {
			const int2 q = clamp(q0 + int2(i, j), int2(0), int2(sz) - 1);
			const float wgt = (i ? f.x : 1.0f - f.x) * (j ? f.y : 1.0f - f.y);
			const float4 m = map.read(uint2(q));
			cover += wgt * m.a;
			const uint c1 = uint(round(m.r * 255.0f)), c2 = uint(round(m.g * 255.0f));
			if (c1 > 24u || c2 > 24u || m.a <= 0.0f) continue;
			const int2 p = int2(floor((float2(q) + 0.5f) / k));
			const float4 l1 = ltex(p.x + int(c1 % 5u) - 2, p.y + int(c1 / 5u) - 2, u, pal, tex);
			const float4 l2 = ltex(p.x + int(c2 % 5u) - 2, p.y + int(c2 / 5u) - 2, u, pal, tex);
			const float ww = wgt * m.a;
			acc += mix(l1, l2, m.b) * ww;
			ws += ww;
		}
	}
	if (ws <= 0.0f) return float4(0.0f);
	const float4 c = acc / ws;
	return float4(round(c.rgb), round(cover * 128.0f));
}
// The glyph's texel at (uu, vv) of the sheet as a GS colour (alpha 0-128), packed.
static uint glyph(constant DrawU& u, constant uint* pal, texture2d<uint> tex, FontTex ft, float2 uv) {
	float cover, fillness;
	const float w = max(max(fwidth(uv.x), fwidth(uv.y)), 1e-4f);  // a pixel in sheet texels
	float4 c;
	bool done = false;
	if (u.font >= 2u) {
		const float2 d = (ft.src.sample(kRepLinear, uv / kSheet).rg * 255.0f - 128.0f) / 127.0f * u.font_spread;
		cover = clamp(d.x / w + 0.5f, 0.0f, 1.0f);
		fillness = clamp(d.y / w + 0.5f, 0.0f, 1.0f);
	} else {
		const float4 own = ft.src.sample(kRepLinear, uv / kSheet);
		cover = own.a;
		const float3 k = abs(own.rgb - kOutline);
		fillness = clamp(((k.r + k.g + k.b) * 255.0f - 160.0f) / 100.0f, 0.0f, 1.0f);
		if (u.font_own != 0u) {
			c = float4(round(own.rgb * 255.0f), round(own.a * 128.0f));
			done = true;
		} else if (u.font_mapped != 0u) {
			c = glyph_mapped(u, pal, tex, ft.map, uv);
			done = true;
		}
	}
	if (!done) {
		bool okf, oko;
		float4 cf, co;
		if (u.font >= 2u) {
			cf = class_colour(u, pal, tex, ft.cls, uv.x, uv.y, 2u, false, okf);
			if (!okf) cf = row_colour(u, pal, tex, ft.cls, uv.x, uv.y, 2u, okf);
			co = class_colour(u, pal, tex, ft.cls, uv.x, uv.y, 1u, false, oko);
			if (!oko) co = row_colour(u, pal, tex, ft.cls, uv.x, uv.y, 1u, oko);
		} else {
			cf = class_colour(u, pal, tex, ft.cls, uv.x, uv.y, 2u, true, okf);
			co = class_colour(u, pal, tex, ft.cls, uv.x, uv.y, 1u, true, oko);
		}
		if (!okf) cf = co;
		if (!oko) co = cf;
		c = mix(co, cf, fillness);
		c.a = max(c.a, (okf ? cf.a : 128.0f) * fillness) * cover;
		c = float4(round(c.rgb), round(c.a));
	}
	const uint4 b = uint4(clamp(c, 0.0f, 255.0f));
	return pack(b);
}

struct FOut {
	uint4 c [[color(0)]];
	uint z [[color(1)]];
};

// The GS pixel pipeline from the depth test on (texture, TFX, fog, the alpha test, the blend, the
// masks), for one pixel's attributes: from SoftGs's triangle record (shade, 1x and exact) or from
// the hardware's interpolation (fs_fast, above 1x; R4).
struct PixIn {
	int r, g, b, al;
	uint z;
	int fog;
	float tu, tv;
	uint misc, rep;
};
static FOut pixel(PixIn a, uint4 dc, uint dz, constant DrawU& u, constant uint* pal, texture2d<uint> tex, RepTex reps,
                  constant RepRect* rr, FontTex ft) {
	FOut o;
	o.c = dc;
	o.z = dz;
	int r = a.r, g = a.g, b = a.b, al = a.al;
	uint z = a.z;
	const int fog = a.fog;
	const float tu = a.tu, tv = a.tv;
	// The depth test (GSDrawScanline's order: a pixel failing it writes nothing, whatever the alpha
	// test does), before the texture: R4, most of the fight's overdraw fails it and costs no texels.
	z = min(z, u.zmax);
	if ((S_flags(u) & kZte) != 0u) {
		if (S_ztst(u) == 0u) { discard_fragment(); return o; }
		if (S_ztst(u) >= 2u) {
			if (S_ztst(u) == 2u ? z < dz : z <= dz) { discard_fragment(); return o; }
		}
	}
	if ((S_flags(u) & kTme) != 0u) {
		uint tc;
		if ((S_flags(u) & kFont) != 0u && S_tex_kind(u) == 1u && (a.misc & kGlyph) != 0u) tc = glyph(u, pal, tex, ft, float2(tu, tv));
		else if ((S_flags(u) & kRep) == 0u || a.rep == 0u || !rep_sample(tu, tv, u, a.rep - 1u, rr, reps, tc))
			tc = sample_tex(tu, tv, u, pal, tex, ft.rgba);
		const int tr = int(tc & 255u), tg = int((tc >> 8) & 255u), tb = int((tc >> 16) & 255u), ta = int(tc >> 24);
		const bool tcc = (S_flags(u) & kTcc) != 0u;
		switch (S_tfx(u)) {
		case 0u:
			r = clamp((tr * r) >> 7, 0, 255);
			g = clamp((tg * g) >> 7, 0, 255);
			b = clamp((tb * b) >> 7, 0, 255);
			if (tcc) al = clamp((ta * al) >> 7, 0, 255);
			break;
		case 1u:
			r = tr;
			g = tg;
			b = tb;
			if (tcc) al = ta;
			break;
		default:
			r = clamp(((tr * r) >> 7) + al, 0, 255);
			g = clamp(((tg * g) >> 7) + al, 0, 255);
			b = clamp(((tb * b) >> 7) + al, 0, 255);
			if (tcc) al = S_tfx(u) == 2u ? clamp(ta + al, 0, 255) : ta;
			break;
		}
	}
	if ((S_flags(u) & kFge) != 0u) {
		const int fr = int(u.fogcol & 255u), fg = int((u.fogcol >> 8) & 255u), fb = int((u.fogcol >> 16) & 255u);
		r = (fog * r + (256 - fog) * fr) >> 8;
		g = (fog * g + (256 - fog) * fg) >> 8;
		b = (fog * b + (256 - fog) * fb) >> 8;
	}
	bool fb_write = true, z_write = true;
	uint msk = u.fbmsk;
	if ((S_flags(u) & kAte) != 0u) {
		const int aref = int(u.aref);
		bool pass;
		switch (S_atst(u)) {
		case 0u: pass = false; break;
		case 1u: pass = true; break;
		case 2u: pass = al < aref; break;
		case 3u: pass = al <= aref; break;
		case 4u: pass = al == aref; break;
		case 5u: pass = al >= aref; break;
		case 6u: pass = al > aref; break;
		default: pass = al != aref; break;
		}
		if (!pass) {
			switch (S_afail(u)) {
			case 0u: discard_fragment(); return o;
			case 1u: z_write = false; break;
			case 2u: fb_write = false; break;
			default: z_write = false; msk |= 0xff000000u; break;
			}
		}
	}
	const bool zte = (S_flags(u) & kZte) != 0u;
	z_write = z_write && zte && (S_flags(u) & kZmsk) == 0u;
	// R6b: above scale 1, a pixel that leaves a CT24 target as it was (C = As at 0, D = Cd: the blend
	// gives Cd, the alpha byte is not the GS's) and writes no Z is not written at all.
	if (RT_FAST_LIB && kFastC && S_fpsm(u) == 1u && al == 0 && !z_write && (S_flags(u) & (kAbe | kPabe)) == kAbe && S_bc(u) == 0u &&
	    S_bd(u) == 1u && u.fbmsk == 0u && !(no_noop)) {
		discard_fragment();
		return o;
	}
	const int dr = int(dc.r), dg = int(dc.g), db = int(dc.b);
	const int da = S_fpsm(u) == 1u ? 0x80 : int(dc.a);
	if ((S_flags(u) & kAbe) != 0u && !((S_flags(u) & kPabe) != 0u && al < 0x80)) {
		const int cc = S_bc(u) == 0u ? al : S_bc(u) == 1u ? da : int(u.bfix);
		const int3 cs = int3(r, g, b), cd = int3(dr, dg, db);
		const int3 A = S_ba(u) == 0u ? cs : S_ba(u) == 1u ? cd : int3(0);
		const int3 B = S_bb(u) == 0u ? cs : S_bb(u) == 1u ? cd : int3(0);
		const int3 D = S_bd(u) == 0u ? cs : S_bd(u) == 1u ? cd : int3(0);
		const int3 res = (((A - B) * cc) >> 7) + D;
		r = res.x;
		g = res.y;
		b = res.z;
	}
	if ((S_flags(u) & kColclamp) != 0u) {
		r = clamp(r, 0, 255);
		g = clamp(g, 0, 255);
		b = clamp(b, 0, 255);
	} else {
		r &= 255;
		g &= 255;
		b &= 255;
	}
	if ((S_flags(u) & kFba) != 0u) al |= 0x80;
	if (z_write) o.z = z;
	if (fb_write) {
		const uint rgba = uint(r) | (uint(g) << 8) | (uint(b) << 16) | (uint(al & 255) << 24);
		uint outv;
		if (S_fpsm(u) != 2u) {
			outv = (pack(dc) & msk) | (rgba & ~msk);
		} else {
			const uint m16 = to16(msk) | ((msk & 0x80000000u) != 0u ? 0x8000u : 0u);
			outv = from16((to16(pack(dc)) & m16) | (to16(rgba) & ~m16 & 0xffffu));
		}
		o.c = uint4(outv & 255u, (outv >> 8) & 255u, (outv >> 16) & 255u, outv >> 24);
	}
	return o;
}


static FOut shade(float4 ppos, const TriRec T, uint4 dc, uint dz, constant DrawU& u, constant uint* pal, texture2d<uint> tex,
                  RepTex reps, constant RepRect* rr, FontTex ft) {
	const bool sprite = (T.misc & kSprite) != 0u;
	// The GS pixel position of this fragment (integral at 1x), in 12.4 relative to vertex a.
	const float gx = ppos.x / u.scale_x - 0.5f, gy = ppos.y / u.scale_y - 0.5f;
	// The barycentric numerators (64-bit: costly on the GPU) only for triangles: a sprite's
	// colour, Z and fog are flat and its texture coordinate has its own expression.
	long d = 1, nb = 0, nc = 0;
	const bool fast = !sprite && S_fast(u);
	float flb = 0.0f, flc = 0.0f;
	if (fast) {
		const float qx = gx * 16.0f - float(T.ax), qy = gy * 16.0f - float(T.ay);
		const float bxb = float(T.bx - T.ax), byb = float(T.by - T.ay), cxb = float(T.cx - T.ax), cyb = float(T.cy - T.ay);
		float fd = bxb * cyb - byb * cxb;
		if (fd == 0.0f) fd = 1.0f;
		flb = (qx * cyb - qy * cxb) / fd;
		flc = (bxb * qy - byb * qx) / fd;
	} else if (!sprite) {
		const long qx = long(rint(gx * 16.0f)) - long(T.ax), qy = long(rint(gy * 16.0f)) - long(T.ay);
		const long bxb = long(T.bx - T.ax), byb = long(T.by - T.ay), cxb = long(T.cx - T.ax), cyb = long(T.cy - T.ay);
		d = bxb * cyb - byb * cxb;
		nb = qx * cyb - qy * cxb;
		nc = bxb * qy - byb * qx;
		if (d < 0) {
			d = -d;
			nb = -nb;
			nc = -nc;
		}
		if (d == 0) d = 1;
	}
	int r, g, b, al;
	if ((T.misc & kColFlat) != 0u) {
		r = int(T.flat_rgba & 255u);
		g = int((T.flat_rgba >> 8) & 255u);
		b = int((T.flat_rgba >> 16) & 255u);
		al = int(T.flat_rgba >> 24);
	} else if (fast) {
		const float4 A = float4(unpack_unorm4x8_to_float(T.ca)), B = float4(unpack_unorm4x8_to_float(T.cb)),
		             C = float4(unpack_unorm4x8_to_float(T.cc));
		const int4 ch = clamp(int4((A + (B - A) * flb + (C - A) * flc) * 255.0f + 1e-3f), 0, 255);
		r = ch.x;
		g = ch.y;
		b = ch.z;
		al = ch.w;
	} else {
		int ch[4];
		for (uint k = 0u; k < 4u; ++k)
			ch[k] = clamp(int(tri_int(long((T.ca >> (8u * k)) & 255u), long((T.cb >> (8u * k)) & 255u),
			                          long((T.cc >> (8u * k)) & 255u), d, nb, nc)), 0, 255);
		r = ch[0];
		g = ch[1];
		b = ch[2];
		al = ch[3];
	}
	uint z;
	if ((T.misc & kZConst) != 0u) {
		z = T.za;
	} else if (fast || (T.misc & kZFloat) != 0u) {
		const float lb = fast ? flb : float(nb) / float(d), lc = fast ? flc : float(nc) / float(d);
		const float zf = float(T.za) + (float(T.zb) - float(T.za)) * lb + (float(T.zc) - float(T.za)) * lc;
		z = zf <= 0.0f ? 0u : zf >= 4294967295.0f ? 0xffffffffu : uint(zf);
	} else {
		z = uint(tri_int(long(T.za), long(T.zb), long(T.zc), d, nb, nc));
	}
	int fog;
	if ((T.misc & kFogConst) != 0u) {
		fog = int(T.fog & 255u);
	} else if (fast) {
		const float fa = float(T.fog & 255u), fb = float((T.fog >> 8) & 255u), fc = float((T.fog >> 16) & 255u);
		fog = clamp(int(fa + (fb - fa) * flb + (fc - fa) * flc + 1e-3f), 0, 255);
	} else {
		fog = clamp(int(tri_int(long(T.fog & 255u), long((T.fog >> 8) & 255u), long((T.fog >> 16) & 255u), d, nb, nc)), 0, 255);
	}
	float tu = 0.0f, tv = 0.0f;
	if ((S_flags(u) & kTme) != 0u) {
		const bool fst = (S_flags(u) & kFst) != 0u;
		if (sprite) {
			// SoftGs::draw_sprite: tx = (16 px - a.x) / dx, the coordinate linear from a to b.
			const float dx = float(T.bx - T.ax), dy = float(T.by - T.ay);
			const float tx = dx != 0.0f ? (gx * 16.0f - float(T.ax)) / dx : 0.0f;
			const float ty = dy != 0.0f ? (gy * 16.0f - float(T.ay)) / dy : 0.0f;
			if (fst) {
				tu = (float(T.ua) + (float(T.ub) - float(T.ua)) * tx) / 16.0f;
				tv = (float(T.va) + (float(T.vb) - float(T.va)) * ty) / 16.0f;
			} else {
				tu = (T.sa + (T.sb - T.sa) * tx) * float(u.tw);
				tv = (T.ta + (T.tb - T.ta) * ty) * float(u.th);
			}
		} else if (fst && fast) {
			tu = (float(T.ua) + float(T.ub - T.ua) * flb + float(T.uc - T.ua) * flc) / 16.0f;
			tv = (float(T.va) + float(T.vb - T.va) * flb + float(T.vc - T.va) * flc) / 16.0f;
		} else if (fst) {
			tu = tri_float(long(T.ua), long(T.ub), long(T.uc), d, nb, nc) / 16.0f;
			tv = tri_float(long(T.va), long(T.vb), long(T.vc), d, nb, nc) / 16.0f;
		} else {
			const float lb = fast ? flb : float(nb) / float(d), lc = fast ? flc : float(nc) / float(d);
			const float s = T.sa + (T.sb - T.sa) * lb + (T.sc - T.sa) * lc;
			const float t = T.ta + (T.tb - T.ta) * lb + (T.tc - T.ta) * lc;
			float q = T.qa + (T.qb - T.qa) * lb + (T.qc - T.qa) * lc;
			if (q == 0.0f) q = 1e-30f;
			tu = s / q * float(u.tw);
			tv = t / q * float(u.th);
		}
	}
	PixIn a;
	a.r = r;
	a.g = g;
	a.b = b;
	a.al = al;
	a.z = z;
	a.fog = fog;
	a.tu = tu;
	a.tv = tv;
	a.misc = T.misc;
	a.rep = T.rep;
	return pixel(a, dc, dz, u, pal, tex, reps, rr, ft);
}

fragment FOut fs_main(VOut in [[stage_in]], uint pid [[primitive_id]], uint4 dc [[color(0)]], uint dz [[color(1)]],
                      constant DrawU& u [[buffer(0)]], constant uint* pal [[buffer(1)]], const device TriRec* tris [[buffer(2)]],
                      constant RepRect* rr [[buffer(3)]], texture2d<uint> tex [[texture(0)]], RepTex reps [[texture(1)]],
                      texture2d<float> fsrc [[texture(9)]], texture2d<float> fcls [[texture(10)]],
                      texture2d<float> fmap [[texture(11)]], texture2d<float> frgba [[texture(12)]]) {
	FontTex ft;
	ft.src = fsrc;
	ft.cls = fcls;
	ft.map = fmap;
	ft.rgba = frgba;
	return shade(in.pos, tris[pid], dc, dz, u, pal, tex, reps, rr, ft);
}

// ---- R4: above scale 1, the attributes interpolated by the hardware ----
// A vertex of a draw (core.cpp emit_fast): its position in target pixels, Z, fog, colour, S/T/Q
// (UV / 16 with Q 1 for FST draws; a sprite's S/Q and T/Q with Q 1) and the primitive's flags
// (TriRec::kGlyph, the replacement slot << 8). The fragment takes the GS's per-pixel values from
// the interpolators instead of computing SoftGs's barycentrics from a triangle record, which
// holds most of the shader's registers and time; pixels are within a level of SoftGs's.
struct FastVtx {
	float x, y, z, fog;
	float s, t, q;
	uint rgba;
	uint misc, clamp_u, clamp_v, clamp_on;
};
struct FastOut {
	float4 pos [[position]];
	float4 col [[center_no_perspective]];
	float z [[center_no_perspective]];
	float fog [[center_no_perspective]];
	float3 stq [[center_no_perspective]];
	uint misc [[flat]];
	uint3 clampuv [[flat]];  // an FST sprite's texel rectangle (FastVtx::clamp_*)
};
vertex FastOut vs_fast(uint vid [[vertex_id]], const device FastVtx* V [[buffer(0)]], constant VU& vu [[buffer(1)]]) {
	const FastVtx g = V[vid];
	FastOut o;
	o.pos = float4(g.x / vu.w * 2.0 - 1.0, 1.0 - g.y / vu.h * 2.0, 0.0, 1.0);
	o.col = float4(float(g.rgba & 255u), float((g.rgba >> 8) & 255u), float((g.rgba >> 16) & 255u), float(g.rgba >> 24));
	o.z = g.z;
	o.fog = g.fog;
	o.stq = float3(g.s, g.t, g.q);
	o.misc = g.misc;
	o.clampuv = uint3(g.clamp_u, g.clamp_v, g.clamp_on);
	return o;
}
// The pixel's attributes from the interpolators (truncated as the GS does; the small bias keeps a
// value equal at every vertex from coming out one lower).
static PixIn fast_attrs(FastOut in, constant DrawU& u) {
	PixIn a;
	const int4 c = clamp(int4(in.col + 1e-3f), 0, 255);
	a.r = c.x;
	a.g = c.y;
	a.b = c.z;
	a.al = c.w;
	a.z = in.z <= 0.0f ? 0u : in.z >= 4294967295.0f ? 0xffffffffu : uint(in.z + 1e-3f);
	a.fog = clamp(int(in.fog + 1e-3f), 0, 255);
	if ((S_flags(u) & kFst) != 0u) {
		a.tu = in.stq.x;
		a.tv = in.stq.y;
		if (in.clampuv.z != 0u) {
			a.tu = clamp(a.tu, float(in.clampuv.x & 0xffffu) / 16.0f, float(in.clampuv.x >> 16) / 16.0f);
			a.tv = clamp(a.tv, float(in.clampuv.y & 0xffffu) / 16.0f, float(in.clampuv.y >> 16) / 16.0f);
		}
	} else {
		const float q = in.stq.z != 0.0f ? in.stq.z : 1e-30f;
		a.tu = in.stq.x / q * float(u.tw);
		a.tv = in.stq.y / q * float(u.th);
	}
	a.misc = in.misc & 255u;
	a.rep = in.misc >> 8;
	return a;
}
fragment FOut fs_fast(FastOut in [[stage_in]], uint4 dc [[color(0)]], uint dz [[color(1)]], constant DrawU& u [[buffer(0)]],
                      constant uint* pal [[buffer(1)]], constant RepRect* rr [[buffer(3)]], texture2d<uint> tex [[texture(0)]],
                      RepTex reps [[texture(1)]], texture2d<float> fsrc [[texture(9)]], texture2d<float> fcls [[texture(10)]],
                      texture2d<float> fmap [[texture(11)]], texture2d<float> frgba [[texture(12)]]) {
	FontTex ft;
	ft.src = fsrc;
	ft.cls = fcls;
	ft.map = fmap;
	ft.rgba = frgba;
	return pixel(fast_attrs(in, u), dc, dz, u, pal, tex, reps, rr, ft);
}

// R6: an opaque draw above scale 1 (no blend, no alpha test that can fail, no FBMSK, no depth
// test): nothing of the attachments is read, so the GPU need not order this fragment after the
// ones before it and hidden fragments of such draws are removed before they are shaded. The Z
// attachment is written only where the draw writes Z (the pipeline's write mask).
struct FOutOp {
	uint4 c [[color(0)]];
	uint z [[color(1)]];
};
fragment FOutOp fs_fast_op(FastOut in [[stage_in]], constant DrawU& u [[buffer(0)]], constant uint* pal [[buffer(1)]],
                           constant RepRect* rr [[buffer(3)]], texture2d<uint> tex [[texture(0)]], RepTex reps [[texture(1)]],
                           texture2d<float> fsrc [[texture(9)]], texture2d<float> fcls [[texture(10)]],
                           texture2d<float> fmap [[texture(11)]], texture2d<float> frgba [[texture(12)]]) {
	FontTex ft;
	ft.src = fsrc;
	ft.cls = fcls;
	ft.map = fmap;
	ft.rgba = frgba;
	PixIn a = fast_attrs(in, u);
	const FOut o = pixel(a, uint4(0u), 0u, u, pal, tex, reps, rr, ft);
	FOutOp r;
	r.c = o.c;
	r.z = min(a.z, u.zmax);
	return r;
}

// ---- R2: the fighters' skinned triangles (N12a, rt_native/chars_gpu.h) ----
// rt_native's skinning (rt_native/skin_msl.h, prepended to this source: the diffuse, specular and
// environment programs) run for all three vertices of the invocation's triangle, so each
// vertex knows the whole triangle: the GS's packet values (X, Y, Z of XYZF2 after FTOI4, RGBAQ,
// ST and Q) and from them SoftGs's triangle record (core.cpp emit_vertices), passed flat to the
// fragment stage, which shades it as any other triangle.
struct SkinU {
	float sx, sy, w, h;      // the target's scale and size (pixels)
	int ofx, ofy, yoff16;    // XYOFFSET, the target row offset (12.4)
	uint first_tri, quantize, adc, iip, rep;
};
struct SkinOut {
	float4 pos [[position]];
	int ax [[flat]], ay [[flat]], bx [[flat]], by [[flat]], cx [[flat]], cy [[flat]];
	uint za [[flat]], zb [[flat]], zc [[flat]];
	uint ca [[flat]], cb [[flat]], cc [[flat]];
	float sa [[flat]], ta [[flat]], qa [[flat]], sb [[flat]], tb [[flat]], qb [[flat]], sc [[flat]], tc [[flat]], qc [[flat]];
	uint misc [[flat]], flat_rgba [[flat]], rep [[flat]];
};

struct SkinVtx {
	int x, y;      // 12.4 window coordinates (XYOFFSET applied), as the GS takes XYZF2
	float fx, fy;  // the same before FTOI4
	uint z, rgba;
	float s, t, q;
};

// A vertex of the triangle as the GS takes it: rt_native's skinning (rt_native/skin_msl.h), X and
// Y of XYZF2 with XYOFFSET taken off, Z (24 bits), the colour, S, T and Q.
static SkinVtx skin_vertex(uint vi, uint si, const device NcVertex* V, const device NcStrip* S, const device float4* B,
                           constant NcPass& c, constant SkinU& su) {
	const NcSkin w = nc_skin(V, vi, S[si], B, c);
	SkinVtx o;
	o.x = int(w.xi & 0xffffu) - su.ofx;
	o.y = int(w.yi & 0xffffu) - su.ofy;
	o.fx = w.x - float(su.ofx);
	o.fy = w.y - float(su.ofy);
	o.z = (w.zi >> 4) & 0xffffffu;
	o.rgba = w.rgba;
	o.s = w.s;
	o.t = w.t;
	o.q = w.q;
	return o;
}

static bool skin_less(SkinVtx a, SkinVtx b) { return a.y != b.y ? a.y < b.y : a.x < b.x; }

vertex SkinOut vs_skin(uint vid [[vertex_id]], const device NcVertex* V [[buffer(0)]], const device uint4* T [[buffer(1)]],
                       const device NcStrip* S [[buffer(2)]], const device float4* B [[buffer(3)]],
                       constant NcPass& c [[buffer(4)]], constant SkinU& su [[buffer(5)]]) {
	const uint4 t = T[su.first_tri + vid / 3u];
	SkinOut o;
	o.ax = o.ay = o.bx = o.by = o.cx = o.cy = 0;
	o.za = o.zb = o.zc = o.ca = o.cb = o.cc = 0u;
	o.sa = o.ta = o.sb = o.tb = o.sc = o.tc = 0.0f;
	o.qa = o.qb = o.qc = 1.0f;
	o.misc = o.flat_rgba = o.rep = 0u;
	o.pos = float4(-4.0f, -4.0f, 0.0f, 1.0f);
	if (su.adc != 0u && (nc_judge(V[t.x], B, c) | nc_judge(V[t.y], B, c) | nc_judge(V[t.z], B, c)) != 0u) return o;
	const SkinVtx w0 = skin_vertex(t.x, t.w, V, S, B, c, su);
	const SkinVtx w1 = skin_vertex(t.y, t.w, V, S, B, c, su);
	const SkinVtx w2 = skin_vertex(t.z, t.w, V, S, B, c, su);
	// Sorted by (y, x) as SoftGs interpolates (core.cpp emit_vertices).
	SkinVtx A = w0, Bv = w1, C = w2;
	if (skin_less(Bv, A)) { const SkinVtx k = A; A = Bv; Bv = k; }
	if (skin_less(C, Bv)) { const SkinVtx k = Bv; Bv = C; C = k; }
	if (skin_less(Bv, A)) { const SkinVtx k = A; A = Bv; Bv = k; }
	const long area = long(Bv.x - A.x) * long(C.y - A.y) - long(Bv.y - A.y) * long(C.x - A.x);
	if (area == 0) return o;
	o.ax = A.x;
	o.ay = A.y + su.yoff16;
	o.bx = Bv.x;
	o.by = Bv.y + su.yoff16;
	o.cx = C.x;
	o.cy = C.y + su.yoff16;
	o.za = A.z;
	o.zb = Bv.z;
	o.zc = C.z;
	o.ca = A.rgba;
	o.cb = Bv.rgba;
	o.cc = C.rgba;
	o.sa = A.s;
	o.ta = A.t;
	o.qa = A.q;
	o.sb = Bv.s;
	o.tb = Bv.t;
	o.qb = Bv.q;
	o.sc = C.s;
	o.tc = C.t;
	o.qc = C.q;
	o.flat_rgba = w2.rgba;  // the kicking vertex
	uint misc = kFogConst;
	const bool same = o.ca == o.cb && o.cb == o.cc;
	if (su.iip == 0u || same) misc |= kColFlat;
	if (su.iip != 0u && same) o.flat_rgba = o.ca;
	if (o.za == o.zb && o.zb == o.zc) misc |= kZConst;
	o.misc = misc;
	o.rep = su.rep;
	const uint k = vid % 3u;
	const SkinVtx P = k == 0u ? w0 : k == 1u ? w1 : w2;
	const float px = su.quantize != 0u ? float(P.x) : P.fx, py = (su.quantize != 0u ? float(P.y) : P.fy) + float(su.yoff16);
	const float gx = (px / 16.0f + 0.5f) * su.sx, gy = (py / 16.0f + 0.5f) * su.sy;
	o.pos = float4(gx / su.w * 2.0f - 1.0f, 1.0f - gy / su.h * 2.0f, 0.0f, 1.0f);
	return o;
}

// R4: above scale 1 the skinned vertex gives the fast path's interpolated attributes (fs_fast): its
// own skinning only (the kicking vertex's colour too when the draw is flat-shaded), positions in
// floats, the guard-band test on all three as above.
vertex FastOut vs_skin_fast(uint vid [[vertex_id]], const device NcVertex* V [[buffer(0)]], const device uint4* T [[buffer(1)]],
                            const device NcStrip* S [[buffer(2)]], const device float4* B [[buffer(3)]],
                            constant NcPass& c [[buffer(4)]], constant SkinU& su [[buffer(5)]]) {
	const uint4 t = T[su.first_tri + vid / 3u];
	FastOut o;
	o.pos = float4(-4.0f, -4.0f, 0.0f, 1.0f);
	o.col = float4(0.0f);
	o.z = 0.0f;
	o.fog = 255.0f;
	o.stq = float3(0.0f, 0.0f, 1.0f);
	o.misc = su.rep << 8;
	o.clampuv = uint3(0u);
	if (su.adc != 0u && (nc_judge(V[t.x], B, c) | nc_judge(V[t.y], B, c) | nc_judge(V[t.z], B, c)) != 0u) return o;
	const uint k = vid % 3u;
	const SkinVtx P = skin_vertex(k == 0u ? t.x : k == 1u ? t.y : t.z, t.w, V, S, B, c, su);
	const uint rgba = (su.iip == 0u && k != 2u) ? skin_vertex(t.z, t.w, V, S, B, c, su).rgba : P.rgba;
	const float px = P.fx, py = P.fy + float(su.yoff16);
	const float gx = px / 16.0f * su.sx, gy = py / 16.0f * su.sy;  // (R6: no half-pixel shift above 1x, as emit_fast)
	o.pos = float4(gx / su.w * 2.0f - 1.0f, 1.0f - gy / su.h * 2.0f, 0.0f, 1.0f);
	o.col = float4(float(rgba & 255u), float((rgba >> 8) & 255u), float((rgba >> 16) & 255u), float(rgba >> 24));
	o.z = float(P.z);
	o.stq = float3(P.s, P.t, P.q);
	return o;
}

fragment FOut fs_skin(SkinOut in [[stage_in]], uint4 dc [[color(0)]], uint dz [[color(1)]], constant DrawU& u [[buffer(0)]],
                      constant uint* pal [[buffer(1)]], constant RepRect* rr [[buffer(3)]], texture2d<uint> tex [[texture(0)]],
                      RepTex reps [[texture(1)]], texture2d<float> fsrc [[texture(9)]], texture2d<float> fcls [[texture(10)]],
                      texture2d<float> fmap [[texture(11)]], texture2d<float> frgba [[texture(12)]]) {
	FontTex ft;  // (glyphs are sprites: never read here)
	ft.src = fsrc;
	ft.cls = fcls;
	ft.map = fmap;
	ft.rgba = frgba;
	TriRec T;
	T.ax = in.ax; T.ay = in.ay; T.bx = in.bx; T.by = in.by; T.cx = in.cx; T.cy = in.cy;
	T.za = in.za; T.zb = in.zb; T.zc = in.zc;
	T.ca = in.ca; T.cb = in.cb; T.cc = in.cc;
	T.fog = 0xffffffu;
	T.ua = 0; T.va = 0; T.ub = 0; T.vb = 0; T.uc = 0; T.vc = 0;
	T.sa = in.sa; T.ta = in.ta; T.qa = in.qa; T.sb = in.sb; T.tb = in.tb; T.qb = in.qb; T.sc = in.sc; T.tc = in.tc; T.qc = in.qc;
	T.misc = in.misc;
	T.flat_rgba = in.flat_rgba;
	T.rep = in.rep;
	T.pad1 = 0u;
	return shade(in.pos, T, dc, dz, u, pal, tex, reps, rr, ft);
}

// O3 phase B: the lobby's overlay (render.h UiVertex), premultiplied alpha.
struct UiV {
	float2 pos;
	float2 uv;
	float4 p;
	uint col, col2, mode, pad;
};
struct UiO {
	float4 pos [[position]];
	float2 uv;
	float4 col;
	float4 p [[flat]];
	float4 col2 [[flat]];
	uint mode [[flat]];
};
vertex UiO vs_ui(uint vid [[vertex_id]], const device UiV* v [[buffer(0)]], constant float2& vp [[buffer(1)]]) {
	const UiV a = v[vid];
	UiO o;
	o.pos = float4(a.pos.x / vp.x * 2.0 - 1.0, 1.0 - a.pos.y / vp.y * 2.0, 0.0, 1.0);
	o.uv = a.uv;
	o.col = unpack_unorm4x8_to_float(a.col);
	o.col2 = unpack_unorm4x8_to_float(a.col2);
	o.p = a.p;
	o.mode = a.mode;
	return o;
}
fragment float4 fs_ui(UiO in [[stage_in]], texture2d<float> atlas [[texture(0)]]) {
	constexpr sampler smp(filter::linear, address::clamp_to_edge);
	const uint m = in.mode & 0xffu;
	const float4 c = in.col, c2 = in.col2;
	if (m == 0u) {
		const float2 q = abs(in.uv) - (in.p.xy - in.p.z);
		const float d = length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - in.p.z;
		const float fill = clamp(0.5 - d, 0.0, 1.0);
		float4 o = float4(c.rgb * c.a, c.a) * fill;
		if (in.p.w > 0.0) {
			const float band = clamp(0.5 - (abs(d + in.p.w * 0.5) - in.p.w * 0.5), 0.0, 1.0) * c2.a;
			o = o * (1.0 - band) + float4(c2.rgb, 1.0) * band;
		}
		return o;
	}
	if (m == 1u) {
		const float4 t = atlas.sample(smp, in.uv);
		const uint ch = (in.mode >> 8) & 3u;
		const float s = ch == 0u ? t.r : (ch == 1u ? t.g : t.b);
		const float d = (s - 0.5) * in.p.x + in.p.y;
		const float soft = 1.0 + in.p.w;
		const float a = clamp(d / soft + 0.5, 0.0, 1.0) * c.a;
		const float ao = in.p.z > 0.0 ? clamp((d + in.p.z) / soft + 0.5, 0.0, 1.0) * c2.a : 0.0;
		return float4(c.rgb * a + c2.rgb * ao * (1.0 - a), a + ao * (1.0 - a));
	}
	if (m == 2u) {
		const float4 k = mix(c, c2, smoothstep(0.0, 1.0, clamp(length(in.uv), 0.0, 1.0)));
		return float4(k.rgb * k.a, k.a);
	}
	return float4(c.rgb * c.a, c.a);
}

// The presenter: a rectangle of a target (RGBA8Uint) onto the drawable.
struct PU {
	float sx, sy, sw, sh;  // the source rectangle (texels)
	float dx, dy, dw, dh;  // the destination rectangle (drawable pixels)
	float vw, vh;          // the drawable
	uint line_double, packed;  // packed: the source is R32U holding CT32 texels (a movie frame)
};
struct POut {
	float4 pos [[position]];
	float2 uv;
};
vertex POut vs_present(uint vid [[vertex_id]], constant PU& p [[buffer(0)]]) {
	const float2 c = float2(float(vid & 1u), float((vid >> 1) & 1u));
	const float2 d = float2(p.dx, p.dy) + c * float2(p.dw, p.dh);
	POut o;
	o.pos = float4(d.x / p.vw * 2.0 - 1.0, 1.0 - d.y / p.vh * 2.0, 0.0, 1.0);
	o.uv = c;
	return o;
}
fragment float4 fs_present(POut in [[stage_in]], constant PU& p [[buffer(0)]], texture2d<uint> tex [[texture(0)]]) {
	// Bilinear by hand (integer textures cannot be filtered).
	float2 s = float2(p.sx, p.sy) + in.uv * float2(p.sw, p.sh) - 0.5;
	const float2 f = floor(s);
	const float2 w = s - f;
	const int2 lo = int2(p.sx, p.sy), hi = int2(p.sx + p.sw, p.sy + p.sh) - 1;
	float4 acc = 0;
	for (int j = 0; j < 2; ++j)
		for (int i = 0; i < 2; ++i) {
			const int2 q = clamp(int2(f) + int2(i, j), lo, hi);
			const float k = (i ? w.x : 1.0 - w.x) * (j ? w.y : 1.0 - w.y);
			const uint4 t = tex.read(uint2(q));
			acc += (p.packed != 0u ? float4(float(t.r & 255u), float((t.r >> 8) & 255u), float((t.r >> 16) & 255u), 255.0)
			                       : float4(t)) * k;
		}
	return float4(acc.rgb / 255.0, 1.0);
}

// Whole-texture stretch (nearest), for re-scaled targets.
struct SOut {
	float4 pos [[position]];
};
vertex SOut vs_full(uint vid [[vertex_id]]) {
	const float2 c = float2(float(vid & 1u), float((vid >> 1) & 1u));
	SOut o;
	o.pos = float4(c.x * 2.0 - 1.0, 1.0 - c.y * 2.0, 0.0, 1.0);
	return o;
}
fragment uint4 fs_stretch4(SOut in [[stage_in]], texture2d<uint> src [[texture(0)]], constant float2& k [[buffer(0)]]) {
	return src.read(uint2(min(in.pos.xy * k, float2(src.get_width() - 1, src.get_height() - 1))));
}
fragment uint fs_stretch1(SOut in [[stage_in]], texture2d<uint> src [[texture(0)]], constant float2& k [[buffer(0)]]) {
	return src.read(uint2(min(in.pos.xy * k, float2(src.get_width() - 1, src.get_height() - 1)))).r;
}
)MSL";

// The library's source: rt_native's skinning functions, then this file's shaders.
const std::string& shader_source() {
	static const std::string src = std::string(rt::native::kSkinMsl) + kShader;
	return src;
}

class MetalBackend final : public Backend {
public:
	~MetalBackend() override {
		end_encoder();
		if (cb_) {
			[cb_ commit];
			[cb_ waitUntilCompleted];
		}
	}

	const char* name() const override { return "metal"; }

	bool open(void* layer, bool vsync, bool overlay, std::string* err) override {
		@autoreleasepool {
			dev_ = MTLCreateSystemDefaultDevice();
			if (!dev_) {
				if (err) *err = "rt_render: no Metal device";
				return false;
			}
			queue_ = [dev_ newCommandQueue];
			MTLCompileOptions* co = [MTLCompileOptions new];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
			co.fastMathEnabled = NO;
#pragma clang diagnostic pop
			NSError* e = nil;
			id<MTLLibrary> lib = [dev_ newLibraryWithSource:[NSString stringWithUTF8String:shader_source().c_str()] options:co error:&e];
			if (!lib) {
				if (err) *err = std::string("rt_render: shader: ") + (e ? [[e localizedDescription] UTF8String] : "?");
				return false;
			}
			lib_ = lib;
			libf_ = lib;  // (R6b: the fast-math copy once set_fast_scaled asks for it)
			vs_main_ = [lib newFunctionWithName:@"vs_main"];
			vs_skin_ = [lib newFunctionWithName:@"vs_skin"];
			vs_fast_ = [lib newFunctionWithName:@"vs_fast"];
			vs_skin_fast_ = [lib newFunctionWithName:@"vs_skin_fast"];
			// The generic pipelines (the draw state read from DrawU at run time).
			MTLRenderPipelineDescriptor* pd = draw_desc(false, [lib newFunctionWithName:@"fs_main" constantValues:spec_constants(false, 0, 0, false) error:&e]);
			draw_ps_ = pd.fragmentFunction ? [dev_ newRenderPipelineStateWithDescriptor:pd error:&e] : nil;
			if (!draw_ps_) {
				if (err) *err = std::string("rt_render: pipeline: ") + (e ? [[e localizedDescription] UTF8String] : "?");
				return false;
			}
			pd = draw_desc(true, [lib newFunctionWithName:@"fs_skin" constantValues:spec_constants(false, 0, 0, false) error:&e]);
			skin_ps_ = pd.fragmentFunction ? [dev_ newRenderPipelineStateWithDescriptor:pd error:&e] : nil;
			if (!skin_ps_) {
				if (err) *err = std::string("rt_render: skin pipeline: ") + (e ? [[e localizedDescription] UTF8String] : "?");
				return false;
			}
			// R4: the fast path's generic pipelines (above scale 1).
			id<MTLFunction> ff = [lib newFunctionWithName:@"fs_fast" constantValues:spec_constants(false, 0, 0, true) error:&e];
			for (int k = 0; k < 2; ++k) {
				MTLRenderPipelineDescriptor* fd = draw_desc(false, ff);
				fd.vertexFunction = k ? vs_skin_fast_ : vs_fast_;
				fast_ps_[k] = ff ? [dev_ newRenderPipelineStateWithDescriptor:fd error:&e] : nil;
				if (!fast_ps_[k]) {
					if (err) *err = std::string("rt_render: fast pipeline: ") + (e ? [[e localizedDescription] UTF8String] : "?");
					return false;
				}
			}
			{
				MTLTextureDescriptor* fd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
				                                                                              width:1
				                                                                             height:1
				                                                                          mipmapped:NO];
				dummyf_ = [dev_ newTextureWithDescriptor:fd];
			}
			MTLRenderPipelineDescriptor* pp = [MTLRenderPipelineDescriptor new];
			pp.vertexFunction = [lib newFunctionWithName:@"vs_present"];
			pp.fragmentFunction = [lib newFunctionWithName:@"fs_present"];
			pp.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
			present_ps_ = [dev_ newRenderPipelineStateWithDescriptor:pp error:&e];
			{
				MTLRenderPipelineDescriptor* up = [MTLRenderPipelineDescriptor new];
				up.vertexFunction = [lib newFunctionWithName:@"vs_ui"];
				up.fragmentFunction = [lib newFunctionWithName:@"fs_ui"];
				up.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
				up.colorAttachments[0].blendingEnabled = YES;
				up.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
				up.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
				up.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
				up.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
				ui_ps_ = [dev_ newRenderPipelineStateWithDescriptor:up error:&e];
				if (!ui_ps_) std::fprintf(stderr, "rt_render: the overlay pipeline: %s\n", e ? [[e localizedDescription] UTF8String] : "?");
			}
			for (int k = 0; k < 2; ++k) {
				MTLRenderPipelineDescriptor* sp = [MTLRenderPipelineDescriptor new];
				sp.vertexFunction = [lib newFunctionWithName:@"vs_full"];
				sp.fragmentFunction = [lib newFunctionWithName:k ? @"fs_stretch1" : @"fs_stretch4"];
				sp.colorAttachments[0].pixelFormat = k ? MTLPixelFormatR32Uint : MTLPixelFormatRGBA8Uint;
				stretch_ps_[k] = [dev_ newRenderPipelineStateWithDescriptor:sp error:&e];
			}
			if (!present_ps_ || !stretch_ps_[0] || !stretch_ps_[1]) {
				if (err) *err = "rt_render: present pipelines";
				return false;
			}
			MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Uint
			                                                                              width:1
			                                                                             height:1
			                                                                          mipmapped:NO];
			dummy_ = [dev_ newTextureWithDescriptor:td];
			if (layer && overlay) {
				// Our own layer over the parent (the reference build's), as large as it, hidden until we present.
				CALayer* parent = (__bridge CALayer*)layer;
				CAMetalLayer* l = [CAMetalLayer layer];
				[CATransaction begin];
				[CATransaction setDisableActions:YES];
				l.frame = parent.bounds;
				l.contentsScale = parent.contentsScale;
				l.autoresizingMask = kCALayerWidthSizable | kCALayerHeightSizable;
				l.hidden = YES;
				l.opaque = YES;
				[parent addSublayer:l];
				[CATransaction commit];
				overlay_ = true;
				layer = (__bridge void*)l;
			}
			if (layer) {
				layer_ = (__bridge CAMetalLayer*)layer;
				layer_.device = dev_;
				layer_.pixelFormat = MTLPixelFormatBGRA8Unorm;
				layer_.framebufferOnly = YES;
				layer_.displaySyncEnabled = vsync ? YES : NO;
			}
		}
		return true;
	}

	int create_texture(uint32_t w, uint32_t h, TexFmt f, bool target, const void* data, size_t row_bytes) override {
		MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt(f)
		                                                                              width:std::max(1u, w)
		                                                                             height:std::max(1u, h)
		                                                                          mipmapped:NO];
		td.usage = MTLTextureUsageShaderRead | (target ? MTLTextureUsageRenderTarget : 0);
		// R4: render targets in private memory (the GPU's lossless compression of attachments; at
		// 5.625 each fight pass loads and stores 3600x2520 colour and Z), filled by a blit in stream
		// order; RT_RENDER_SHARED_TARGETS=1 keeps them shared.
		static const bool shared_targets = std::getenv("RT_RENDER_SHARED_TARGETS") != nullptr;
		if (target && !shared_targets) {
			td.storageMode = MTLStorageModePrivate;
			id<MTLTexture> t = [dev_ newTextureWithDescriptor:td];
			if (!t) return 0;
			const size_t row = data ? row_bytes : size_t(std::max(1u, w)) * bpt(f);
			const size_t bytes = row * size_t(std::max(1u, h));
			id<MTLBuffer> b = data ? [dev_ newBufferWithBytes:data length:bytes options:MTLResourceStorageModeShared]
			                       : [dev_ newBufferWithLength:bytes options:MTLResourceStorageModeShared];
			if (!b) return 0;
			if (!data) std::memset([b contents], 0, bytes);
			end_encoder();
			id<MTLBlitCommandEncoder> be = [cb() blitCommandEncoder];
			[be copyFromBuffer:b
			           sourceOffset:0
			      sourceBytesPerRow:row
			    sourceBytesPerImage:bytes
			             sourceSize:MTLSizeMake(size_t(std::max(1u, w)), size_t(std::max(1u, h)), 1)
			              toTexture:t
			       destinationSlice:0
			       destinationLevel:0
			      destinationOrigin:MTLOriginMake(0, 0, 0)];
			[be endEncoding];
			tex_[++next_] = t;
			return next_;
		}
		td.storageMode = MTLStorageModeShared;
		id<MTLTexture> t = [dev_ newTextureWithDescriptor:td];
		if (data) {
			[t replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:data bytesPerRow:row_bytes];
		} else {
			std::vector<uint8_t> zero(size_t(w) * h * bpt(f), 0);
			[t replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:zero.data() bytesPerRow:size_t(w) * bpt(f)];
		}
		tex_[++next_] = t;
		return next_;
	}

	// R6b: above scale 1 the fast path's functions from a library compiled with fast math:
	// IEEE division and rounding were a third of the fight's GPU time at 5.625 (the offline stage-2
	// capture: 16.4 ms a VBLANK exact, 10.7 with fast math; the pictures within a level).
	void set_fast_scaled(bool on) override {
		if (!on || libf_ != lib_) return;
		@autoreleasepool {
			MTLCompileOptions* co = [MTLCompileOptions new];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
			co.fastMathEnabled = YES;
#pragma clang diagnostic pop
			NSError* e = nil;
			const std::string src = std::string("#define RT_FAST_LIB 1\n") + shader_source();
			id<MTLLibrary> lib = [dev_ newLibraryWithSource:[NSString stringWithUTF8String:src.c_str()] options:co error:&e];
			if (!lib) {
				std::fprintf(stderr, "rt_render: fast-math library: %s (the exact one is used)\n", e ? [[e localizedDescription] UTF8String] : "?");
				return;
			}
			id<MTLFunction> vf = [lib newFunctionWithName:@"vs_fast"], vsf = [lib newFunctionWithName:@"vs_skin_fast"];
			id<MTLFunction> ff = [lib newFunctionWithName:@"fs_fast" constantValues:spec_constants(false, 0, 0, true) error:&e];
			id<MTLRenderPipelineState> ps[2] = {nil, nil};
			for (int k = 0; k < 2 && ff; ++k) {
				MTLRenderPipelineDescriptor* fd = draw_desc(false, ff);
				fd.vertexFunction = k ? vsf : vf;
				ps[k] = [dev_ newRenderPipelineStateWithDescriptor:fd error:&e];
			}
			if (!vf || !vsf || !ps[0] || !ps[1]) {
				std::fprintf(stderr, "rt_render: fast-math pipelines: %s (the exact ones are used)\n", e ? [[e localizedDescription] UTF8String] : "?");
				return;
			}
			libf_ = lib;
			vs_fast_ = vf;
			vs_skin_fast_ = vsf;
			fast_ps_[0] = ps[0];
			fast_ps_[1] = ps[1];
		}
	}

	void release_texture(int tid) override {
		clears_.erase(tid);
		tex_.erase(tid);
		scratch_.erase(tid);
	}

	int create_scratch_depth(uint32_t w, uint32_t h) override {
		MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Uint
		                                                                              width:std::max(1u, w)
		                                                                             height:std::max(1u, h)
		                                                                          mipmapped:NO];
		td.usage = MTLTextureUsageRenderTarget;
		td.storageMode = MTLStorageModeMemoryless;
		id<MTLTexture> t = [dev_ newTextureWithDescriptor:td];
		if (!t) return create_texture(w, h, TexFmt::R32U, true, nullptr, 0);
		tex_[++next_] = t;
		scratch_.insert(next_);
		return next_;
	}

	std::shared_ptr<void> make_image(uint32_t w, uint32_t h, const void* rgba) override {
		@autoreleasepool {
			MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
			                                                                              width:std::max(1u, w)
			                                                                             height:std::max(1u, h)
			                                                                          mipmapped:NO];
			td.usage = MTLTextureUsageShaderRead;
			td.storageMode = MTLStorageModeShared;
			id<MTLTexture> t = [dev_ newTextureWithDescriptor:td];
			if (!t) return nullptr;
			[t replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:rgba bytesPerRow:size_t(w) * 4];
			return std::shared_ptr<void>((__bridge_retained void*)t, [](void* p) { (void)(__bridge_transfer id<MTLTexture>)p; });
		}
	}
	int adopt_image(const std::shared_ptr<void>& img) override {
		if (!img) return 0;
		tex_[++next_] = (__bridge id<MTLTexture>)img.get();
		return next_;
	}
	bool decode_image(const std::string& path, uint32_t* w, uint32_t* h, std::vector<uint8_t>* rgba) override {
		@autoreleasepool {
			NSURL* url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:path.c_str()]];
			CGImageSourceRef is = CGImageSourceCreateWithURL((__bridge CFURLRef)url, nullptr);
			if (!is) return false;
			CGImageRef im = CGImageSourceCreateImageAtIndex(is, 0, nullptr);
			CFRelease(is);
			if (!im) return false;
			const size_t iw = CGImageGetWidth(im), ih = CGImageGetHeight(im);
			rgba->assign(iw * ih * 4, 0);
			// Unpremultiplied RGBA8 (the PNG's own values; kCGImageAlphaLast is not drawable, so draw
			// premultiplied and divide back where the alpha is partial).
			CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
			CGContextRef cx = CGBitmapContextCreate(rgba->data(), iw, ih, 8, iw * 4, cs,
			                                        uint32_t(kCGImageAlphaPremultipliedLast) | uint32_t(kCGBitmapByteOrder32Big));
			CGColorSpaceRelease(cs);
			if (!cx) {
				CGImageRelease(im);
				return false;
			}
			CGContextSetBlendMode(cx, kCGBlendModeCopy);
			CGContextDrawImage(cx, CGRectMake(0, 0, CGFloat(iw), CGFloat(ih)), im);
			CGContextRelease(cx);
			CGImageRelease(im);
			for (size_t i = 0; i < iw * ih; ++i) {
				uint8_t* q = rgba->data() + i * 4;
				if (q[3] != 0 && q[3] != 255)
					for (int k = 0; k < 3; ++k) q[k] = uint8_t(std::min(255, (q[k] * 255 + q[3] / 2) / q[3]));
			}
			*w = uint32_t(iw);
			*h = uint32_t(ih);
			return true;
		}
	}
	void set_font(int src, int cls, int map) override {
		font_[0] = src;
		font_[1] = cls;
		font_[2] = map;
	}

	void update_texture(int tid, Rect r, const void* data, size_t row_bytes) override {
		materialize(tid);
		id<MTLTexture> t = get(tid);
		if (!t || r.w <= 0 || r.h <= 0) return;
		if (enc_) ++breaks_[1];
		end_encoder();
		id<MTLBuffer> b = [dev_ newBufferWithBytes:data length:row_bytes * size_t(r.h) options:MTLResourceStorageModeShared];
		id<MTLBlitCommandEncoder> be = [cb() blitCommandEncoder];
		[be copyFromBuffer:b
		           sourceOffset:0
		      sourceBytesPerRow:row_bytes
		    sourceBytesPerImage:row_bytes * size_t(r.h)
		             sourceSize:MTLSizeMake(size_t(r.w), size_t(r.h), 1)
		              toTexture:t
		       destinationSlice:0
		       destinationLevel:0
		      destinationOrigin:MTLOriginMake(size_t(r.x), size_t(r.y), 0)];
		[be endEncoding];
	}

	void copy_texture(int dst, int src, Rect r, int dx, int dy) override {
		materialize(src);
		materialize(dst);
		id<MTLTexture> d = get(dst), s = get(src);
		if (!d || !s || r.w <= 0 || r.h <= 0) return;
		if (enc_) ++breaks_[2];
		end_encoder();
		const int w = std::min({r.w, int(s.width) - r.x, int(d.width) - dx}), h = std::min({r.h, int(s.height) - r.y, int(d.height) - dy});
		if (w <= 0 || h <= 0) return;
		id<MTLBlitCommandEncoder> be = [cb() blitCommandEncoder];
		[be copyFromTexture:s
		         sourceSlice:0
		         sourceLevel:0
		        sourceOrigin:MTLOriginMake(size_t(r.x), size_t(r.y), 0)
		          sourceSize:MTLSizeMake(size_t(w), size_t(h), 1)
		           toTexture:d
		    destinationSlice:0
		    destinationLevel:0
		   destinationOrigin:MTLOriginMake(size_t(dx), size_t(dy), 0)];
		[be endEncoding];
	}

	void stretch_texture(int dst, int src) override {
		materialize(src);
		clears_.erase(dst);  // (overwritten whole)
		id<MTLTexture> d = get(dst), s = get(src);
		if (!d || !s) return;
		end_encoder();
		MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
		rp.colorAttachments[0].texture = d;
		rp.colorAttachments[0].loadAction = MTLLoadActionDontCare;
		rp.colorAttachments[0].storeAction = MTLStoreActionStore;
		id<MTLRenderCommandEncoder> e = [cb() renderCommandEncoderWithDescriptor:rp];
		[e setRenderPipelineState:stretch_ps_[d.pixelFormat == MTLPixelFormatR32Uint ? 1 : 0]];
		const float k[2] = {float(s.width) / float(d.width), float(s.height) / float(d.height)};
		[e setFragmentBytes:k length:sizeof k atIndex:0];
		[e setFragmentTexture:s atIndex:0];
		[e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
		[e endEncoding];
	}

	void draw(const DrawCall& d) override {
		id<MTLTexture> ct = get(d.color), zt = get(d.depth);
		if (!ct || !zt || d.nv == 0) return;
		// R6: a draw that clears the whole target (TTT's frame clear at 5.625: 3600x2520 colour and
		// Z) begins no pass of its own; the target's next pass clears it as its load action.
		if (defer_clear(d, ct, zt)) return;
		if (d.src) materialize(d.src);
		if (d.rgba) materialize(d.rgba);
		if (!enc_ || enc_color_ != d.color || enc_depth_ != d.depth) {
			if (enc_) ++breaks_[0];
			end_encoder();
			MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
			rp.colorAttachments[0].texture = ct;
			rp.colorAttachments[0].loadAction = MTLLoadActionLoad;
			rp.colorAttachments[0].storeAction = MTLStoreActionStore;
			rp.colorAttachments[1].texture = zt;
			const bool scratch = scratch_.count(d.depth) != 0;  // (memoryless: nothing loaded or kept)
			rp.colorAttachments[1].loadAction = scratch ? MTLLoadActionDontCare : MTLLoadActionLoad;
			rp.colorAttachments[1].storeAction = scratch ? MTLStoreActionDontCare : MTLStoreActionStore;
			take_clear(d.color, rp.colorAttachments[0]);
			if (!scratch) take_clear(d.depth, rp.colorAttachments[1]);
			++passes_;
			enc_ = [cb() renderCommandEncoderWithDescriptor:rp];
			enc_ps_ = nil;
			const float vu[2] = {float(ct.width), float(ct.height)};
			[enc_ setVertexBytes:vu length:sizeof vu atIndex:1];
			enc_color_ = d.color;
			enc_depth_ = d.depth;
		}
		id<MTLRenderPipelineState> ps = pipeline(d);
		if (ps != enc_ps_) {
			[enc_ setRenderPipelineState:ps];
			enc_ps_ = ps;
		}
		if (d.skin) {
			if (!skin_buffers(*d.skin, ct, d.u)) return;
			enc_skinned_ = true;
		} else {
			if (enc_skinned_) {  // (a skinned draw bound its own buffers at 1)
				const float vu[2] = {float(ct.width), float(ct.height)};
				[enc_ setVertexBytes:vu length:sizeof vu atIndex:1];
				enc_skinned_ = false;
			}
			if (d.fv) {
				const size_t vbytes = size_t(d.nv) * sizeof(FastVtx);
				const size_t off = arena_alloc(vbytes);
				std::memcpy(static_cast<uint8_t*>([arena_ contents]) + off, d.fv, vbytes);
				[enc_ setVertexBuffer:arena_ offset:off atIndex:0];
			} else {
				const size_t vbytes = size_t(d.nv) * sizeof(GpuVertex), tbytes = size_t(d.nv / 3) * sizeof(TriRec);
				size_t off = arena_alloc(vbytes);
				std::memcpy(static_cast<uint8_t*>([arena_ contents]) + off, d.v, vbytes);
				[enc_ setVertexBuffer:arena_ offset:off atIndex:0];
				off = arena_alloc(tbytes);
				std::memcpy(static_cast<uint8_t*>([arena_ contents]) + off, d.tris, tbytes);
				[enc_ setFragmentBuffer:arena_ offset:off atIndex:2];
			}
		}
		// R4: what the encoder has bound is kept (enc_bound_), and only what changed is sent again
		// (the fight makes thousands of draws a frame; most change only the triangles).
		EncBound& eb = enc_bound_;
		// The replacement images by slot (unused slots: a 1x1 texture never read).
		if (!eb.valid || std::memcmp(eb.rep_tex, d.rep_tex, sizeof eb.rep_tex) != 0) {
			id<MTLTexture> rt[kMaxReps];
			for (int i = 0; i < kMaxReps; ++i) {
				id<MTLTexture> t = d.rep_tex[i] ? get(d.rep_tex[i]) : nil;
				rt[i] = t ? t : dummyf_;
			}
			[enc_ setFragmentTextures:rt withRange:NSMakeRange(1, kMaxReps)];
			std::memcpy(eb.rep_tex, d.rep_tex, sizeof eb.rep_tex);
		}
		if (!eb.valid) {
			id<MTLTexture> ft[3];
			for (int i = 0; i < 3; ++i) {
				id<MTLTexture> t = font_[i] ? get(font_[i]) : nil;
				ft[i] = t ? t : dummyf_;
			}
			[enc_ setFragmentTextures:ft withRange:NSMakeRange(9, 3)];
		}
		if (!eb.valid || std::memcmp(eb.rep_rect, d.rep_rect, sizeof eb.rep_rect) != 0) {
			[enc_ setFragmentBytes:d.rep_rect length:sizeof d.rep_rect atIndex:3];
			std::memcpy(eb.rep_rect, d.rep_rect, sizeof eb.rep_rect);
		}
		MTLScissorRect sr;
		sr.x = size_t(std::max(0, d.scissor.x));
		sr.y = size_t(std::max(0, d.scissor.y));
		sr.width = size_t(std::max(0, std::min(d.scissor.w, int(ct.width) - int(sr.x))));
		sr.height = size_t(std::max(0, std::min(d.scissor.h, int(ct.height) - int(sr.y))));
		if (sr.width == 0 || sr.height == 0) return;
		if (!eb.valid || sr.x != eb.sr.x || sr.y != eb.sr.y || sr.width != eb.sr.width || sr.height != eb.sr.height) {
			[enc_ setScissorRect:sr];
			eb.sr = sr;
		}
		if (!eb.valid || std::memcmp(&eb.u, &d.u, sizeof d.u) != 0) {
			[enc_ setFragmentBytes:&d.u length:sizeof d.u atIndex:0];
			eb.u = d.u;
		}
		static const uint32_t kZeroPal[256] = {};
		const uint32_t* pal = d.palette ? d.palette : kZeroPal;
		if (!eb.valid || std::memcmp(eb.pal, pal, sizeof eb.pal) != 0) {
			[enc_ setFragmentBytes:pal length:sizeof kZeroPal atIndex:1];
			std::memcpy(eb.pal, pal, sizeof eb.pal);
		}
		if (!eb.valid || eb.rgba != d.rgba) {
			id<MTLTexture> rt = d.rgba ? get(d.rgba) : nil;
			[enc_ setFragmentTexture:(rt ? rt : dummyf_) atIndex:12];
			eb.rgba = d.rgba;
		}
		if (!eb.valid || eb.src != d.src) {
			id<MTLTexture> st = d.src ? get(d.src) : nil;
			[enc_ setFragmentTexture:(st ? st : dummy_) atIndex:0];
			eb.src = d.src;
		}
		static const bool cls = std::getenv("RT_RENDER_CLASS") != nullptr;
		if (cls) classify(d);
		eb.valid = true;
		[enc_ drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:d.nv];
	}

	static MTLFunctionConstantValues* spec_constants(bool spec, uint32_t a, uint32_t b, bool fast) {
		MTLFunctionConstantValues* cv = [MTLFunctionConstantValues new];
		[cv setConstantValue:&spec type:MTLDataTypeBool atIndex:0];
		[cv setConstantValue:&a type:MTLDataTypeUInt atIndex:1];
		[cv setConstantValue:&b type:MTLDataTypeUInt atIndex:2];
		[cv setConstantValue:&fast type:MTLDataTypeBool atIndex:3];
		static const bool nn = std::getenv("RT_RENDER_NO_NOOP") != nullptr;
		[cv setConstantValue:&nn type:MTLDataTypeBool atIndex:4];
		return cv;
	}
	MTLRenderPipelineDescriptor* draw_desc(bool skin, id<MTLFunction> fs) {
		MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
		pd.vertexFunction = skin ? vs_skin_ : vs_main_;
		pd.fragmentFunction = fs;
		pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Uint;
		pd.colorAttachments[1].pixelFormat = MTLPixelFormatR32Uint;
		return pd;
	}
	// The draw's pipeline: the variant specialised for its state (function constants: the shader
	// without the paths the state does not take) once it is compiled, the generic one until then
	// (variants compile on Metal's threads, so a new state never stalls the frame).
	id<MTLRenderPipelineState> pipeline(const DrawCall& d) {
		const DrawU& u = d.u;
		const uint32_t a = (u.flags & 0xffffu) | (u.tex_kind & 7u) << 16 | (u.tfx & 3u) << 19 | (u.fpsm & 3u) << 21 |
		                   (u.ztst & 3u) << 23 | (u.atst & 7u) << 25 | (u.afail & 3u) << 28;
		const uint32_t b = (u.ba & 3u) | (u.bb & 3u) << 2 | (u.bc & 3u) << 4 | (u.bd & 3u) << 6;
		const bool skin = d.skin != nullptr;
		const bool fast = u.scale_x != 1.0f || u.scale_y != 1.0f;
		// R6: an opaque draw above scale 1 (fs_fast_op): no attachment is read.
		static const bool no_opaque = std::getenv("RT_RENDER_NO_OPAQUE") != nullptr;
		const bool zte = (u.flags & DrawU::kZte) != 0;
		const bool opaque = fast && !no_opaque && (u.flags & DrawU::kAbe) == 0 &&
		                    !((u.flags & DrawU::kAte) != 0 && u.atst != 1) && u.fbmsk == 0 && (!zte || u.ztst == 1) &&
		                    (u.flags & DrawU::kFont) == 0;
		const bool zwrite = zte && (u.flags & DrawU::kZmsk) == 0;
		const uint64_t key = uint64_t(a) | uint64_t(b) << 32 | (skin ? 1ull << 40 : 0) | (fast ? 1ull << 41 : 0) |
		                     (opaque ? 1ull << 42 : 0) | (opaque && zwrite ? 1ull << 43 : 0);
		id<MTLRenderPipelineState> gen = fast ? fast_ps_[skin ? 1 : 0] : skin ? skin_ps_ : draw_ps_;
		static const bool generic = std::getenv("RT_RENDER_GENERIC") != nullptr;
		if (generic) return gen;
		{
			std::lock_guard<std::mutex> l(*var_m_);
			auto it = variants_->find(key);
			if (it != variants_->end()) return it->second ? it->second : gen;
			(*variants_)[key] = nil;  // compiling
		}
		auto vars = variants_;
		auto vm = var_m_;
		id<MTLDevice> dev = dev_;
		id<MTLFunction> vs = fast ? (skin ? vs_skin_fast_ : vs_fast_) : skin ? vs_skin_ : vs_main_;
		[(fast ? libf_ : lib_) newFunctionWithName:(opaque ? @"fs_fast_op" : fast ? @"fs_fast" : skin ? @"fs_skin" : @"fs_main")
		           constantValues:spec_constants(true, a, b, fast)
		        completionHandler:^(id<MTLFunction> fs, NSError*) {
			if (!fs) return;
			MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
			pd.vertexFunction = vs;
			pd.fragmentFunction = fs;
			pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Uint;
			pd.colorAttachments[1].pixelFormat = MTLPixelFormatR32Uint;
			if (opaque && !zwrite) pd.colorAttachments[1].writeMask = MTLColorWriteMaskNone;
			[dev newRenderPipelineStateWithDescriptor:pd
			                        completionHandler:^(id<MTLRenderPipelineState> ps, NSError*) {
				if (!ps) return;
				std::lock_guard<std::mutex> l(*vm);
				(*vars)[key] = ps;
			}];
		}];
		return gen;
	}

	// A skinned draw's buffers: the list's static arrays (uploaded once per list), the batch's
	// bones (once per batch and frame), the pass constants and the stage's uniforms.
	bool skin_buffers(const SkinDraw& k, id<MTLTexture> ct, const DrawU& du) {
		auto it = models_.find(k.model);
		if (it == models_.end() || it->second.key != k.model_key || it->second.vbytes != k.verts_bytes ||
		    it->second.tbytes != k.tris_bytes) {
			Model m;
			m.key = k.model_key;
			m.vbytes = k.verts_bytes;
			m.tbytes = k.tris_bytes;
			auto buf = [&](const void* p, size_t n) {
				return [dev_ newBufferWithBytes:p length:std::max<size_t>(n, 16) options:MTLResourceStorageModeShared];
			};
			m.verts = buf(k.verts, k.verts_bytes);
			m.tris = buf(k.tris, k.tris_bytes);
			m.strips = buf(k.strips, k.strips_bytes);
			if (models_.size() > 64) {
				for (auto o = models_.begin(); o != models_.end();) {
					if (frames_ - o->second.used > 600) o = models_.erase(o);
					else ++o;
				}
			}
			it = models_.insert_or_assign(k.model, m).first;
		}
		it->second.used = frames_;
		if (k.batch != bones_batch_ || !bones_buf_ || bones_buf_ != arena_) {
			const size_t n = k.bone_floats * sizeof(float);
			bones_off_ = arena_alloc(std::max<size_t>(n, 16));
			std::memcpy(static_cast<uint8_t*>([arena_ contents]) + bones_off_, k.bones, n);
			bones_buf_ = arena_;
			bones_batch_ = k.batch;
		}
		[enc_ setVertexBuffer:it->second.verts offset:0 atIndex:0];
		[enc_ setVertexBuffer:it->second.tris offset:0 atIndex:1];
		[enc_ setVertexBuffer:it->second.strips offset:0 atIndex:2];
		[enc_ setVertexBuffer:bones_buf_ offset:bones_off_ atIndex:3];
		[enc_ setVertexBytes:k.pass length:56 * sizeof(float) atIndex:4];
		struct {
			float sx, sy, w, h;
			int32_t ofx, ofy, yoff16;
			uint32_t first_tri, quantize, adc, iip, rep;
		} su = {du.scale_x, du.scale_y, float(ct.width), float(ct.height), k.ofx, k.ofy, k.yoff16, k.first_tri, k.quantize, k.adc, k.iip, 0};
		su.rep = du.rep;
		[enc_ setVertexBytes:&su length:sizeof su atIndex:5];
		return true;
	}

	// (diagnostic, RT_RENDER_CLASS=1) pixels drawn per class of draw state, printed every 100 frames.
	std::map<std::string, std::pair<double, uint64_t>> cls_;
	static double clip_area(float ax, float ay, float bx, float by, float cx, float cy, const Rect& r) {
		std::vector<std::pair<float, float>> P = {{ax, ay}, {bx, by}, {cx, cy}}, Q;
		auto clip = [&](int axis, float v, bool keep_ge) {
			Q.clear();
			for (size_t i = 0; i < P.size(); ++i) {
				auto A = P[i], B = P[(i + 1) % P.size()];
				const float a = axis ? A.second : A.first, b = axis ? B.second : B.first;
				const bool ia = keep_ge ? a >= v : a <= v, ib = keep_ge ? b >= v : b <= v;
				if (ia) Q.push_back(A);
				if (ia != ib) {
					const float t = (v - a) / (b - a);
					Q.push_back({A.first + (B.first - A.first) * t, A.second + (B.second - A.second) * t});
				}
			}
			P.swap(Q);
		};
		clip(0, float(r.x), true);
		clip(0, float(r.x + r.w), false);
		clip(1, float(r.y), true);
		clip(1, float(r.y + r.h), false);
		double a2 = 0;
		for (size_t i = 0; i < P.size(); ++i) {
			auto A = P[i], B = P[(i + 1) % P.size()];
			a2 += double(A.first) * B.second - double(B.first) * A.second;
		}
		return std::fabs(a2) * 0.5;
	}
	void classify(const DrawCall& d) {
		const DrawU& u = d.u;
		double area = 0;
		if (d.fv) {
			for (uint32_t i = 0; i + 2 < d.nv; i += 3)
				area += clip_area(d.fv[i].x, d.fv[i].y, d.fv[i + 1].x, d.fv[i + 1].y, d.fv[i + 2].x, d.fv[i + 2].y, d.scissor);
		} else if (d.v) {
			for (uint32_t i = 0; i + 2 < d.nv; i += 3)
				area += clip_area(d.v[i].x, d.v[i].y, d.v[i + 1].x, d.v[i + 1].y, d.v[i + 2].x, d.v[i + 2].y, d.scissor);
		}
		const bool abe = (u.flags & DrawU::kAbe) != 0;
		const bool ate = (u.flags & DrawU::kAte) != 0 && u.atst != 1;
		const bool tme = (u.flags & DrawU::kTme) != 0;
		const char* tk = !tme ? "none" : (u.flags & DrawU::kRgba) ? "rgba" : u.tex_kind == 1 ? "idx" : u.tex_kind <= 4 ? "raw" : "tgt";
		char key[160];
		// (R6b: with the blend selectors, the alpha test (ATST/AREF/AFAIL) and TFX/TCC)
		std::snprintf(key, sizeof key, "%s%s%s%s z%u%s tex=%s kind%u bil%d win %ux%u rect %ux%u wm %u%u ab %u%u%u%u at %u/%u/%u tfx%u%s",
		              abe ? "blend " : "", ate ? "atest " : "", u.fbmsk ? "fbmsk " : "", (!abe && !ate && !u.fbmsk) ? "OPAQUE" : "",
		              (u.flags & DrawU::kZte) ? u.ztst : 9u, (u.flags & DrawU::kZmsk) ? "m" : "", tk, u.tex_kind,
		              (u.flags & DrawU::kBilinear) ? 1 : 0, u.tw, u.th, u.rw, u.rh, u.wms, u.wmt, u.ba, u.bb, u.bc, u.bd, u.atst,
		              u.aref, u.afail, u.tfx, (u.flags & DrawU::kTcc) ? " tcc" : "");
		auto& e = cls_[key];
		e.first += area;
		e.second += 1;
	}
	void present(const PresentDesc& p) override {
		end_encoder();
		++frames_;
		times_->frames.fetch_add(1, std::memory_order_relaxed);
		if (!cls_.empty() && frames_ % 100 == 0) {
			std::vector<std::pair<double, std::string>> v;
			double tot = 0;
			for (auto& kv : cls_) { v.push_back({kv.second.first, kv.first}); tot += kv.second.first; }
			std::sort(v.rbegin(), v.rend());
			for (auto& x : v) std::fprintf(stderr, "class %8.2f Mpx/frame %5.1f%% draws %6.1f  %s\n", x.first / 1e6 / 100, 100 * x.first / tot, double(cls_[x.second].second) / 100, x.second.c_str());
			cls_.clear();
		}
		static const bool plog = std::getenv("RT_RENDER_PASSLOG") != nullptr;
		if (plog && frames_ % 100 == 0) {
			std::fprintf(stderr, "render passes %.1f per frame (breaks: target %.1f update %.1f copy %.1f) gpu_ms %.2f drawable_ms %.2f clears %.1f (frames %llu)\n",
			             double(passes_) / 100.0, double(breaks_[0]) / 100.0, double(breaks_[1]) / 100.0, double(breaks_[2]) / 100.0,
			             double(gpu_us_->exchange(0)) / 100000.0, drawable_ms_ / 100.0, double(clears_deferred_) / 100.0,
			             (unsigned long long)frames_);
			clears_deferred_ = 0;
			passes_ = 0;
			breaks_[0] = breaks_[1] = breaks_[2] = 0;
			drawable_ms_ = 0;
		}
		if (plog) {
			auto acc = gpu_us_;
			[cb() addCompletedHandler:^(id<MTLCommandBuffer> b) {
				if (b.GPUEndTime > b.GPUStartTime) acc->fetch_add(uint64_t((b.GPUEndTime - b.GPUStartTime) * 1e6));
			}];
		}
		if (p.frame_id && gpu_done_) {
			// The frame record's GPU end (rt-boot's latency probe), in steady_clock seconds.
			const uint64_t fid = p.frame_id;
			std::function<void(uint64_t, double)> fn = gpu_done_;
			[cb() addCompletedHandler:^(id<MTLCommandBuffer> b) {
				const double now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
				const double t = b.GPUEndTime > 0 ? b.GPUEndTime + (now - CACurrentMediaTime()) : now;
				fn(fid, t);
			}];
		}
		if (p.src) materialize(p.src);
		id<MTLTexture> s = p.src ? get(p.src) : nil;
		if (overlay_ && p.show != shown_) {
			// (on the renderer's thread, which has no run loop: an explicit transaction, flushed)
			[CATransaction begin];
			[CATransaction setDisableActions:YES];
			layer_.hidden = p.show ? NO : YES;
			[CATransaction commit];
			[CATransaction flush];
			shown_ = p.show;
		}
		if (layer_ && p.show) {
			@autoreleasepool {
				if (dw_ && dh_) layer_.drawableSize = CGSizeMake(dw_, dh_);
				const auto dw0 = std::chrono::steady_clock::now();
				id<CAMetalDrawable> drawable = [layer_ nextDrawable];
				const auto dwn = std::chrono::steady_clock::now() - dw0;
				drawable_ms_ += std::chrono::duration<double, std::milli>(dwn).count();
				times_->present_ns.fetch_add(uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(dwn).count()),
				                             std::memory_order_relaxed);
				if (drawable) {
					MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
					rp.colorAttachments[0].texture = drawable.texture;
					rp.colorAttachments[0].loadAction = MTLLoadActionClear;
					rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
					rp.colorAttachments[0].storeAction = MTLStoreActionStore;
					id<MTLRenderCommandEncoder> e = [cb() renderCommandEncoderWithDescriptor:rp];
					encode_picture(e, s, p, float(drawable.texture.width), float(drawable.texture.height), true);
					encode_ui(e, p, float(drawable.texture.width), float(drawable.texture.height));
					[e endEncoding];
					[cb() presentDrawable:drawable];
				}
			}
		}
		commit();
	}

	void set_gpu_done(std::function<void(uint64_t, double)> fn) override { gpu_done_ = std::move(fn); }
	void times(BackendTimes* t) const override {
		t->gpu_ns = times_->gpu_ns.load(std::memory_order_relaxed);
		t->gpu_frames = times_->frames.load(std::memory_order_relaxed);
		t->present_ns = times_->present_ns.load(std::memory_order_relaxed);
	}
	// The picture of `p` from `s` into the encoder's attachment of vw x vh pixels: the 4:3
	// rectangle as large as it allows, centred (fit43), or the whole attachment.
	void encode_picture(id<MTLRenderCommandEncoder> e, id<MTLTexture> s, const PresentDesc& p, float vw, float vh, bool fit43) {
		if (!s || p.rect.w <= 0 || p.rect.h <= 0) return;
		float w = vw, h = vh;
		if (fit43) {
			h = vw * 3.0f / 4.0f;
			if (h > vh) {
				h = vh;
				w = vh * 4.0f / 3.0f;
			}
		}
		struct {
			float sx, sy, sw, sh, dx, dy, dw, dh, vw, vh;
			uint32_t ld, packed;
		} pu = {float(p.rect.x), float(p.rect.y), float(p.rect.w), float(p.rect.h),
		        (vw - w) * 0.5f, (vh - h) * 0.5f, w, h, vw, vh, p.line_double ? 1u : 0u, p.packed32 ? 1u : 0u};
		[e setRenderPipelineState:present_ps_];
		[e setVertexBytes:&pu length:sizeof pu atIndex:0];
		[e setFragmentBytes:&pu length:sizeof pu atIndex:0];
		[e setFragmentTexture:s atIndex:0];
		[e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
	}

	// O3 phase B: the overlay's triangles over what the encoder drew (vw x vh pixels).
	void encode_ui(id<MTLRenderCommandEncoder> e, const PresentDesc& p, float vw, float vh) {
		if (!p.ui || p.ui->empty() || !ui_ps_) return;
		const size_t bytes = p.ui->size() * sizeof(UiVertex);
		id<MTLBuffer> vb = [dev_ newBufferWithBytes:p.ui->data() length:bytes options:MTLResourceStorageModeShared];
		if (!vb) return;
		const float vp[2] = {vw, vh};
		[e setRenderPipelineState:ui_ps_];
		[e setVertexBuffer:vb offset:0 atIndex:0];
		[e setVertexBytes:vp length:sizeof vp atIndex:1];
		id<MTLTexture> at = p.ui_atlas ? get(p.ui_atlas) : nil;
		[e setFragmentTexture:(at ? at : dummyf_) atIndex:0];
		[e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:NSUInteger(p.ui->size())];
	}

	bool read_picture(const PresentDesc& p, uint32_t w, uint32_t h, std::vector<uint8_t>* out) override {
		if (p.src) materialize(p.src);
		id<MTLTexture> s = p.src ? get(p.src) : nil;
		if ((!s && !p.screen) || w == 0 || h == 0) return false;
		end_encoder();
		@autoreleasepool {
			MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
			                                                                              width:w
			                                                                             height:h
			                                                                          mipmapped:NO];
			td.usage = MTLTextureUsageRenderTarget;
			td.storageMode = MTLStorageModePrivate;
			id<MTLTexture> t = [dev_ newTextureWithDescriptor:td];
			MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
			rp.colorAttachments[0].texture = t;
			rp.colorAttachments[0].loadAction = MTLLoadActionClear;
			rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
			rp.colorAttachments[0].storeAction = MTLStoreActionStore;
			id<MTLRenderCommandEncoder> e = [cb() renderCommandEncoderWithDescriptor:rp];
			encode_picture(e, s, p, float(w), float(h), p.screen);
			if (p.screen) encode_ui(e, p, float(w), float(h));
			[e endEncoding];
			const size_t row = size_t(w) * 4;
			id<MTLBuffer> b = [dev_ newBufferWithLength:row * h options:MTLResourceStorageModeShared];
			id<MTLBlitCommandEncoder> be = [cb() blitCommandEncoder];
			[be copyFromTexture:t
			             sourceSlice:0
			             sourceLevel:0
			            sourceOrigin:MTLOriginMake(0, 0, 0)
			              sourceSize:MTLSizeMake(w, h, 1)
			                toBuffer:b
			       destinationOffset:0
			  destinationBytesPerRow:row
			destinationBytesPerImage:row * h];
			[be endEncoding];
			id<MTLCommandBuffer> c = cb_;
			commit();
			[c waitUntilCompleted];
			out->resize(row * h);
			const uint8_t* q = static_cast<const uint8_t*>(b.contents);
			for (size_t i = 0; i < out->size(); i += 4) {  // BGRA -> RGBA
				(*out)[i] = q[i + 2];
				(*out)[i + 1] = q[i + 1];
				(*out)[i + 2] = q[i];
				(*out)[i + 3] = 0xff;
			}
		}
		return true;
	}

	void set_drawable_size(uint32_t w, uint32_t h) override {
		dw_ = w;
		dh_ = h;
	}

	bool read_texture(int tid, Rect r, std::vector<uint8_t>* out) override {
		materialize(tid);
		id<MTLTexture> t = get(tid);
		if (!t || r.w <= 0 || r.h <= 0) return false;
		end_encoder();
		const size_t bp = t.pixelFormat == MTLPixelFormatR8Uint ? 1 : 4;
		const size_t row = size_t(r.w) * bp;
		id<MTLBuffer> b = [dev_ newBufferWithLength:row * size_t(r.h) options:MTLResourceStorageModeShared];
		id<MTLBlitCommandEncoder> be = [cb() blitCommandEncoder];
		[be copyFromTexture:t
		                 sourceSlice:0
		                 sourceLevel:0
		                sourceOrigin:MTLOriginMake(size_t(r.x), size_t(r.y), 0)
		                  sourceSize:MTLSizeMake(size_t(r.w), size_t(r.h), 1)
		                    toBuffer:b
		           destinationOffset:0
		      destinationBytesPerRow:row
		    destinationBytesPerImage:row * size_t(r.h)];
		[be endEncoding];
		id<MTLCommandBuffer> c = cb_;
		commit();
		[c waitUntilCompleted];
		out->assign(static_cast<const uint8_t*>([b contents]), static_cast<const uint8_t*>([b contents]) + row * size_t(r.h));
		return true;
	}

private:
	static MTLPixelFormat fmt(TexFmt f) {
		return f == TexFmt::R8U    ? MTLPixelFormatR8Uint
		       : f == TexFmt::R32U ? MTLPixelFormatR32Uint
		       : f == TexFmt::RGBA8 ? MTLPixelFormatRGBA8Unorm
		                           : MTLPixelFormatRGBA8Uint;
	}
	// `bytes` of the frame's vertex arena (256-byte aligned), from a pool of 16 MB buffers that
	// return to it when the command buffer using them has finished.
	size_t arena_alloc(size_t bytes) {
		bytes = (bytes + 255) & ~size_t(255);
		if (!arena_ || arena_off_ + bytes > arena_size_) {
			id<MTLBuffer> b = nil;
			{
				std::lock_guard<std::mutex> l(*pool_m_);
				for (size_t i = 0; i < pool_->size(); ++i)
					if ((*pool_)[i].length >= bytes) {
						b = (*pool_)[i];
						pool_->erase(pool_->begin() + long(i));
						break;
					}
			}
			if (!b) b = [dev_ newBufferWithLength:std::max<size_t>(size_t(16) << 20, bytes) options:MTLResourceStorageModeShared];
			arena_ = b;
			arena_size_ = b.length;
			arena_off_ = 0;
			used_.push_back(b);
		}
		const size_t off = arena_off_;
		arena_off_ += bytes;
		return off;
	}
	static size_t bpt(TexFmt f) { return f == TexFmt::R8U ? 1 : 4; }
	id<MTLTexture> get(int tid) const {
		const auto it = tex_.find(tid);
		return it == tex_.end() ? nil : it->second;
	}
	id<MTLCommandBuffer> cb() {
		if (!cb_) cb_ = [queue_ commandBuffer];
		return cb_;
	}
	// ---- R6: clears as load actions ----
	// A draw that writes one value to every pixel of its colour target (and to its Z target where it
	// writes Z): above 1x, untextured, no blend, no alpha test, no fog, no FBMSK, no depth test, one
	// colour and one Z, its scissor the whole target and its triangles covering it. Recorded, not
	// drawn, unless a pass on the target is open.
	struct Clear {
		uint32_t v[4] = {};
	};
	std::map<int, Clear> clears_;
	bool defer_clear(const DrawCall& d, id<MTLTexture> ct, id<MTLTexture> zt) {
		static const bool off = std::getenv("RT_RENDER_NO_CLEAR") != nullptr;
		const DrawU& u = d.u;
		if (off || !d.fv || d.skin || d.nv < 3 || (enc_ && (enc_color_ == d.color || enc_depth_ == d.depth))) return false;
		if ((u.flags & (DrawU::kTme | DrawU::kAbe | DrawU::kFge)) != 0 || u.fbmsk != 0) return false;
		if ((u.flags & DrawU::kAte) != 0 && u.atst != 1) return false;
		const bool zte = (u.flags & DrawU::kZte) != 0;
		if (zte && u.ztst != 1) return false;
		if (d.scissor.x != 0 || d.scissor.y != 0 || d.scissor.w != int(ct.width) || d.scissor.h != int(ct.height)) return false;
		const FastVtx& f0 = d.fv[0];
		double area = 0;
		for (uint32_t i = 0; i < d.nv; ++i) {
			if (d.fv[i].rgba != f0.rgba || d.fv[i].z != f0.z) return false;
			if (i % 3 == 2) area += clip_area(d.fv[i - 2].x, d.fv[i - 2].y, d.fv[i - 1].x, d.fv[i - 1].y, d.fv[i].x, d.fv[i].y, d.scissor);
		}
		if (std::fabs(area - double(ct.width) * double(ct.height)) > 0.5) return false;
		// The shader's output for this colour (pixel(): the vertex colour, FBA, CT16 packing).
		uint32_t c = f0.rgba;
		if ((u.flags & DrawU::kFba) != 0) c |= 0x80000000u;
		if (u.fpsm == 2) {
			const uint32_t r = (c >> 3) & 31u, g = (c >> 11) & 31u, b = (c >> 19) & 31u, a = c >> 31;
			auto x5 = [](uint32_t v) { return (v << 3) | (v >> 2); };
			c = x5(r) | x5(g) << 8 | x5(b) << 16 | (a ? 0x80000000u : 0u);
		}
		Clear cc;
		for (int k = 0; k < 4; ++k) cc.v[k] = (c >> (8 * k)) & 255u;
		clears_[d.color] = cc;
		if (zte && (u.flags & DrawU::kZmsk) == 0 && !scratch_.count(d.depth) && zt) {
			Clear zc;
			const float zf = f0.z;
			zc.v[0] = std::min(zf <= 0.0f ? 0u : zf >= 4294967295.0f ? 0xffffffffu : uint32_t(zf + 1e-3f), u.zmax);
			clears_[d.depth] = zc;
		}
		++clears_deferred_;
		return true;
	}
	// A pass beginning on texture `id`: its pending clear becomes the load action.
	void take_clear(int id, MTLRenderPassColorAttachmentDescriptor* a) {
		const auto it = clears_.find(id);
		if (it == clears_.end()) return;
		a.loadAction = MTLLoadActionClear;
		a.clearColor = MTLClearColorMake(double(it->second.v[0]), double(it->second.v[1]), double(it->second.v[2]),
		                                 double(it->second.v[3]));
		clears_.erase(it);
	}
	// Any other use of texture `id` (sampled, copied, updated, read, shown): its clear is done now.
	void materialize(int id) {
		if (clears_.empty() || !clears_.count(id)) return;
		if (enc_) ++breaks_[2];
		end_encoder();
		MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
		rp.colorAttachments[0].texture = get(id);
		rp.colorAttachments[0].storeAction = MTLStoreActionStore;
		take_clear(id, rp.colorAttachments[0]);
		[[cb() renderCommandEncoderWithDescriptor:rp] endEncoding];
	}
	uint64_t clears_deferred_ = 0;

	void end_encoder() {
		if (enc_) [enc_ endEncoding];
		enc_ = nil;
		enc_bound_.valid = false;
		enc_ps_ = nil;
		enc_skinned_ = false;
		enc_color_ = enc_depth_ = 0;
	}
	void commit() {
		end_encoder();
		if (cb_) {
			if (!used_.empty()) {
				// The frame's arenas go back to the pool once the GPU is done with them.
				auto bufs = std::make_shared<std::vector<id<MTLBuffer>>>(std::move(used_));
				auto pool = pool_;
				auto pm = pool_m_;
				[cb_ addCompletedHandler:^(id<MTLCommandBuffer>) {
					std::lock_guard<std::mutex> l(*pm);
					if (pool->size() < 8)
						for (id<MTLBuffer> b : *bufs) pool->push_back(b);
				}];
			}
			// The command buffer's GPU time (BackendTimes::gpu_ns; frames counted at the presents).
			auto tm = times_;
			[cb_ addCompletedHandler:^(id<MTLCommandBuffer> b) {
				if (b.GPUEndTime > b.GPUStartTime)
					tm->gpu_ns.fetch_add(uint64_t((b.GPUEndTime - b.GPUStartTime) * 1e9), std::memory_order_relaxed);
			}];
			[cb_ commit];
		}
		used_.clear();
		cb_ = nil;
		arena_ = nil;
		arena_off_ = arena_size_ = 0;
		bones_buf_ = nil;
		bones_batch_ = nullptr;
	}

	id<MTLDevice> dev_ = nil;
	id<MTLCommandQueue> queue_ = nil;
	id<MTLRenderPipelineState> draw_ps_ = nil, skin_ps_ = nil, present_ps_ = nil, stretch_ps_[2] = {nil, nil};
	id<MTLLibrary> lib_ = nil, libf_ = nil;  // the exact library; R6b: the fast-math one above scale 1
	id<MTLFunction> vs_main_ = nil, vs_skin_ = nil, vs_fast_ = nil, vs_skin_fast_ = nil;
	id<MTLRenderPipelineState> fast_ps_[2] = {nil, nil};  // R4: the fast path's generic pipelines (draws, skinned)
	std::shared_ptr<std::map<uint64_t, id<MTLRenderPipelineState>>> variants_ =
		std::make_shared<std::map<uint64_t, id<MTLRenderPipelineState>>>();
	std::shared_ptr<std::mutex> var_m_ = std::make_shared<std::mutex>();
	id<MTLRenderPipelineState> enc_ps_ = nil;
	bool enc_skinned_ = false;
	// R4: the fragment state the open encoder has bound (draw()).
	struct EncBound {
		bool valid = false;
		int src = 0, rgba = 0;
		int rep_tex[kMaxReps] = {};
		RepRect rep_rect[kMaxReps] = {};
		DrawU u;
		uint32_t pal[256] = {};
		MTLScissorRect sr = {};
	} enc_bound_;
	id<MTLTexture> dummy_ = nil, dummyf_ = nil;
	int font_[3] = {};  // R4: the HUD font's textures (set_font)
	std::function<void(uint64_t, double)> gpu_done_;
	uint64_t frames_ = 0;
	std::shared_ptr<std::vector<id<MTLBuffer>>> pool_ = std::make_shared<std::vector<id<MTLBuffer>>>();
	std::shared_ptr<std::mutex> pool_m_ = std::make_shared<std::mutex>();
	std::vector<id<MTLBuffer>> used_;
	struct Model {
		uint64_t key = 0, used = 0;
		size_t vbytes = 0, tbytes = 0;
		id<MTLBuffer> verts = nil, tris = nil, strips = nil;
	};
	std::map<const void*, Model> models_;
	id<MTLBuffer> bones_buf_ = nil;
	const void* bones_batch_ = nullptr;
	size_t bones_off_ = 0;
	CAMetalLayer* layer_ = nil;
	bool overlay_ = false, shown_ = false;
	id<MTLRenderPipelineState> ui_ps_ = nil;  // O3 phase B: the overlay
	uint32_t dw_ = 0, dh_ = 0;
	std::map<int, id<MTLTexture>> tex_;
	std::set<int> scratch_;
	uint64_t passes_ = 0;
	uint64_t breaks_[3] = {0, 0, 0};  // render passes ended by a draw to other targets, a texture update, a copy
	double drawable_ms_ = 0;
	std::shared_ptr<std::atomic<uint64_t>> gpu_us_ = std::make_shared<std::atomic<uint64_t>>(0);
	// BackendTimes' counters (the GPU's are added by command buffers' completion handlers).
	struct Times {
		std::atomic<uint64_t> gpu_ns{0}, present_ns{0}, frames{0};
	};
	std::shared_ptr<Times> times_ = std::make_shared<Times>();
	int next_ = 0;
	id<MTLCommandBuffer> cb_ = nil;
	id<MTLRenderCommandEncoder> enc_ = nil;
	int enc_color_ = 0, enc_depth_ = 0;
	id<MTLBuffer> arena_ = nil;
	size_t arena_off_ = 0, arena_size_ = 0;
};

}  // namespace

std::unique_ptr<Backend> make_metal_backend() { return std::make_unique<MetalBackend>(); }

}  // namespace rt::render
