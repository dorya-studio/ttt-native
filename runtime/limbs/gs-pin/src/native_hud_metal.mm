// SPDX-License-Identifier: GPL-3.0-or-later
//
// Reference build only: TTT's 2D HUD drawn into the pin's Metal targets on the GS thread
// (native_hud.h). rt-boot rewrites each HUD
// sprite's GIF packet (sprite2d_emit 0x3d1b38) into its state writes and a marker; at the marker
// this drawer draws the queued sprite with the GS state the stream left (PRIM, TEX0_2 with its
// CLUT load, ALPHA_2, TEST_2, TEX1_2, CLAMP_2, the targets of FRAME_2/ZBUF_2):
//
//   - positions as floats from the sprite's corners after its element's anchor (HwOptions::
//     hud_squeeze; 1 keeps the game's picture), mapped with GSRendererHW::DetermineVSConfig's
//     scale and offset (as native_draw_metal.mm), so at --gs-scale N the sprite covers exactly N
//     times its pixels with no sprite-specific rounding;
//   - texels from the pin's texture cache (LookupSource with the emulated draw's estimated region,
//     replacement_clamp, so the replacement textures apply), the GS pixel pipeline in the fragment shader (TFX, TCC, the
//     alpha test and its fail action, blending with the destination read, FBMSK, the Z test);
//   - text glyphs (text_draw's sprites on the 1024x240 font sheet at the top of the T4HL UI page)
//     from a font source of our own when HwOptions::hud_font asks: "bitmap" an upscaled copy of
//     the sheet, "sdf" the signed-distance atlas of tools/ttt_tex/hudfont.py (the traced glyphs,
//     or a TTF). The shape comes from the source; the colours from the live texture of the draw
//     (its CLUT: the purple "STAGE", the gold clock), each pixel taking the colour of the nearest
//     sheet texels of its own class (fill or outline, hudfont_class.png), so recoloured text
//     keeps its colours. With the sheet's own CLUT the bitmap source draws its own colours; with
//     another CLUT and font_map.png (tools/ttt_tex/hudfont_map.py) each pixel mixes the two live
//     texels the map names, so the upscaled shading carries over (glyph_mapped).
//
// The sheet's coordinates are the source's: a glyph's UVs address the same glyph in every source.
// Kept apart from native_draw_metal.mm (the fighters) on purpose; the target lookup and the state
// mapping are the same and are repeated here.
#include "PrecompiledHeader.h"

#include "GS/GS.h"
#include "GS/GSState.h"
#include "GS/Renderers/HW/GSRendererHW.h"
#include "GS/Renderers/HW/GSTextureCache.h"
#include "GS/Renderers/HW/GSTextureReplacements.h"
#include "GS/Renderers/Metal/GSDeviceMTL.h"
#include "GS/Renderers/Metal/GSTextureMTL.h"
#include "common/Image.h"

#include "native_hud.h"

#import <Metal/Metal.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cinttypes>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>

namespace {

const char* kShader = R"MSL(
#include <metal_stdlib>
using namespace metal;

struct VU {
	float2 scale;   // NDC per 12.4 unit
	float2 offset;  // XYOFFSET and the half-pixel offset, in NDC
	uint max_depth, pad0, pad1, pad2;
};
struct Sprite {
	float4 rect;  // the corners, 12.4 window coordinates (after the anchor)
	float4 uv;    // the texel coordinates at those corners
	uint z, rgba, pad0, pad1;
};
struct VOut {
	float4 pos [[position]];
	float2 uv [[center_no_perspective]];
	float4 col [[flat]];
};

// Six corners (two triangles) per sprite of the batch.
vertex VOut vs_hud(uint vid [[vertex_id]], constant VU& u [[buffer(0)]], constant Sprite* S [[buffer(1)]]) {
	const Sprite sp = S[vid / 6u];
	const uint c = vid % 6u;
	const float2 t = float2((c == 1u || c == 4u || c == 5u) ? 1.0f : 0.0f, (c == 2u || c == 3u || c == 5u) ? 1.0f : 0.0f);
	const float2 p = mix(sp.rect.xy, sp.rect.zw, t);
	VOut o;
	o.pos.xy = (p - float2(0.05f)) * float2(u.scale.x, -u.scale.y) - float2(u.offset.x, -u.offset.y);
	o.pos.z = float(min(sp.z, u.max_depth)) * 0x1p-32;
	o.pos.w = 1.0f;
	o.uv = mix(sp.uv.xy, sp.uv.zw, t);
	o.col = float4(float(sp.rgba & 255u), float((sp.rgba >> 8) & 255u), float((sp.rgba >> 16) & 255u), float(sp.rgba >> 24));
	return o;
}

struct FU {
	uint tw, th, wms, wmt, minu, maxu, minv, maxv;
	int rx, ry;
	uint rw, rh;
	uint tme, tfx, tcc, bilinear, exact;
	uint abe, ate, atst, aref, amode, a, b, c, d, fix, fbmsk, colclamp, fba, ct24;
	uint rgba;
	uint font;      // 0 the texture, 1 bitmap, 2 sdf (the sheet's shapes), 3 sdf of other shapes (a TTF)
	uint own;       // bitmap: the sheet's own CLUT (draw the source's colours)
	float spread;   // sdf: sheet texels per 127 steps
	uint mapped;    // bitmap: font_map.png is bound (recolour by texel pairs)
	float2 sheet;   // the sheet's size in texels (1024, 240)
	float2 pad2;
	float4 outline; // bitmap: the outline colour of the sheet (0-1)
};
struct FOut {
	float4 c [[color(0)]];
	float depth [[depth(any)]];
};

static int wrapi(int x, uint mode, uint mn, uint mx, uint size) {
	switch (mode) {
	case 0u: return x & int(size - 1u);
	case 1u: return clamp(x, 0, int(size) - 1);
	case 2u: return clamp(x, int(mn), int(mx));
	default: return (x & int(mn)) | int(mx);
	}
}
static float wrapf(float x, uint mode, uint mn, uint mx, uint size) {
	switch (mode) {
	case 0u: return x - floor(x / float(size)) * float(size);
	case 1u: return clamp(x, 0.0f, float(size));
	case 2u: return clamp(x, float(mn), float(mx) + 1.0f);
	default: return x;
	}
}
static int4 texel(texture2d<float> t, constant FU& u, int x, int y) {
	const int xx = wrapi(x, u.wms, u.minu, u.maxu, u.tw) - u.rx, yy = wrapi(y, u.wmt, u.minv, u.maxv, u.th) - u.ry;
	const uint2 p = uint2(clamp(xx, 0, int(u.rw) - 1), clamp(yy, 0, int(u.rh) - 1));
	return int4(round(t.read(p) * 255.0f));
}
// The class of sheet texel (x, y): 2 fill, 1 outline, 0 empty.
static uint klass(texture2d<float> cls, int x, int y) {
	const uint2 p = uint2(clamp(x, 0, int(cls.get_width()) - 1), clamp(y, 0, int(cls.get_height()) - 1));
	const float v = cls.read(p).r;
	return v > 0.75f ? 2u : (v > 0.25f ? 1u : 0u);
}
// The live colour at (uu, vv) from the texels of class `want` only: bilinear weights over the
// four nearest, the next ring with a small weight (so a pixel with no texel of its class next to
// it still gets one); `ok` false when none of the 16 is of the class.
static float4 class_colour(texture2d<float> tex, texture2d<float> cls, constant FU& u, float uu, float vv, uint want,
                           bool ring, thread bool& ok) {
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
			acc += float4(texel(tex, u, xx, yy)) * (wx * wy);
			ws += wx * wy;
		}
	}
	ok = ws > 0.0f;
	return ok ? acc / ws : float4(0.0f);
}
// The same for outlines that are not the sheet's texels (the traced ESRGAN shapes, a TTF's): the
// colour of the class's texels along
// the two nearest sheet rows within 8 texels, nearer ones weighing more (the HUD fonts' colours
// change with the row, the gradient, much more than along it).
static float4 row_colour(texture2d<float> tex, texture2d<float> cls, constant FU& u, float uu, float vv, uint want,
                         thread bool& ok) {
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
			acc += float4(texel(tex, u, xc + dx, y0 + dy)) * wgt;
			ws += wgt;
		}
	}
	ok = ws > 0.0f;
	return ok ? acc / ws : float4(0.0f);
}
// The bitmap source recoloured for a CLUT that is not the sheet's own (font_map.png, written by
// tools/ttt_tex/hudfont_map.py): each map texel names two sheet texels in the 5x5 around its own
// (R, G: (dy + 2) * 5 + dx + 2) and their mix (B), with the coverage in A. The same two texels of
// the live page give the colour, so the upscaled shading carries over to any palette; the four
// nearest map texels are mixed bilinearly, weighted by their coverage.
static float4 glyph_mapped(texture2d<float> tex, texture2d<float> map, constant FU& u, float2 uv) {
	const float2 sz = float2(map.get_width(), map.get_height());
	const float2 k = sz / u.sheet;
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
			const float4 l1 = float4(texel(tex, u, p.x + int(c1 % 5u) - 2, p.y + int(c1 / 5u) - 2));
			const float4 l2 = float4(texel(tex, u, p.x + int(c2 % 5u) - 2, p.y + int(c2 / 5u) - 2));
			const float ww = wgt * m.a;
			acc += mix(l1, l2, m.b) * ww;
			ws += ww;
		}
	}
	if (ws <= 0.0f) return float4(0.0f);
	const float4 c = acc / ws;
	return float4(round(c.rgb), round(cover * 128.0f));
}
static float4 glyph(texture2d<float> tex, texture2d<float> src, texture2d<float> cls, texture2d<float> map, sampler lin,
                    constant FU& u, float2 uv) {
	float cover, fillness;
	float4 own = float4(0.0f);
	const float w = max(max(fwidth(uv.x), fwidth(uv.y)), 1e-4f);  // a pixel in sheet texels
	if (u.font >= 2u) {
		const float2 d = (src.sample(lin, uv / u.sheet).rg * 255.0f - 128.0f) / 127.0f * u.spread;
		cover = clamp(d.x / w + 0.5f, 0.0f, 1.0f);
		fillness = clamp(d.y / w + 0.5f, 0.0f, 1.0f);
	} else {
		own = src.sample(lin, uv / u.sheet);
		cover = own.a;
		const float3 k = abs(own.rgb - u.outline.rgb);
		fillness = clamp(((k.r + k.g + k.b) * 255.0f - 160.0f) / 100.0f, 0.0f, 1.0f);
		if (u.own != 0u) return float4(round(own.rgb * 255.0f), round(own.a * 128.0f));
		if (u.mapped != 0u) return glyph_mapped(tex, map, u, uv);
	}
	bool okf, oko;
	float4 cf, co;
	if (u.font >= 2u) {
		// The four nearest texels of the class, else the class along the rows.
		cf = class_colour(tex, cls, u, uv.x, uv.y, 2u, false, okf);
		if (!okf) cf = row_colour(tex, cls, u, uv.x, uv.y, 2u, okf);
		co = class_colour(tex, cls, u, uv.x, uv.y, 1u, false, oko);
		if (!oko) co = row_colour(tex, cls, u, uv.x, uv.y, 1u, oko);
	} else {
		cf = class_colour(tex, cls, u, uv.x, uv.y, 2u, true, okf);
		co = class_colour(tex, cls, u, uv.x, uv.y, 1u, true, oko);
	}
	if (!okf) cf = co;
	if (!oko) co = cf;
	float4 c = mix(co, cf, fillness);
	// The fill is opaque in the sheet; the outline's alpha is its soft edge.
	c.a = max(c.a, (okf ? cf.a : 128.0f) * fillness) * cover;
	return float4(round(c.rgb), round(c.a));
}

static FOut shade(VOut in, float4 dst, constant FU& u, texture2d<float> tex, sampler smp, texture2d<float> src,
                  texture2d<float> cls, texture2d<float> map, sampler lin) {
	FOut out;
	out.depth = floor(in.pos.z * 0x1p32) * 0x1p-32;
	const float4 vc = in.col;
	const int4 f = int4(vc);
	int4 c = f;
	if (u.tme != 0u) {
		float uu = in.uv.x, vv = in.uv.y;
		int4 t;
		if (u.font != 0u) {
			t = int4(glyph(tex, src, cls, map, lin, u, float2(uu, vv)));
		} else if (u.exact == 0u) {
			const float2 g = float2(wrapf(uu, u.wms, u.minu, u.maxu, u.tw), wrapf(vv, u.wmt, u.minv, u.maxv, u.th));
			t = int4(round(tex.sample(smp, (g - float2(u.rx, u.ry)) / float2(u.rw, u.rh)) * 255.0f));
		} else if (u.bilinear != 0u) {
			uu -= 0.5f;
			vv -= 0.5f;
			const int x0 = int(floor(uu)), y0 = int(floor(vv));
			const float fx = uu - float(x0), fy = vv - float(y0);
			const float4 a = float4(texel(tex, u, x0, y0)), b = float4(texel(tex, u, x0 + 1, y0));
			const float4 cc = float4(texel(tex, u, x0, y0 + 1)), d = float4(texel(tex, u, x0 + 1, y0 + 1));
			t = int4(floor(mix(mix(a, b, fx), mix(cc, d, fx), fy) + 0.5f));
		} else {
			t = texel(tex, u, int(floor(uu)), int(floor(vv)));
		}
		const int4 ft = int4(min(trunc(vc * float4(t) / 128.0f), float4(255.0f)));
		switch (u.tfx) {
		case 0u:
			c.rgb = ft.rgb;
			c.a = u.tcc != 0u ? ft.a : f.a;
			break;
		case 1u:
			c.rgb = t.rgb;
			c.a = u.tcc != 0u ? t.a : f.a;
			break;
		case 2u:
			c.rgb = min(ft.rgb + f.a, int3(255));
			c.a = u.tcc != 0u ? min(t.a + f.a, 255) : f.a;
			break;
		default:
			c.rgb = min(ft.rgb + f.a, int3(255));
			c.a = u.tcc != 0u ? t.a : f.a;
			break;
		}
	}
	if (u.ate != 0u) {
		const int r = int(u.aref);
		bool pass;
		switch (u.atst) {
		case 0u: pass = false; break;
		case 1u: pass = true; break;
		case 2u: pass = c.a < r; break;
		case 3u: pass = c.a <= r; break;
		case 4u: pass = c.a == r; break;
		case 5u: pass = c.a >= r; break;
		case 6u: pass = c.a > r; break;
		default: pass = c.a != r; break;
		}
		if ((u.amode == 1u && !pass) || (u.amode == 2u && pass)) discard_fragment();
	}
	const int4 d = int4(round(dst * 255.0f));
	int3 rgb = c.rgb;
	if (u.abe != 0u) {
		const int3 cs = c.rgb, cd = d.rgb;
		const int ad = u.ct24 != 0u ? 128 : d.a;
		const int3 A = u.a == 0u ? cs : u.a == 1u ? cd : int3(0);
		const int3 B = u.b == 0u ? cs : u.b == 1u ? cd : int3(0);
		const int C = u.c == 0u ? c.a : u.c == 1u ? ad : int(u.fix);
		const int3 D = u.d == 0u ? cs : u.d == 1u ? cd : int3(0);
		rgb = (((A - B) * C) >> 7) + D;
	}
	rgb = u.colclamp != 0u ? clamp(rgb, 0, 255) : (rgb & 255);
	const int a = c.a | (u.fba != 0u ? 0x80 : 0);
	uint4 o = uint4(uint3(rgb), uint(a & 255));
	const uint4 m = uint4(u.fbmsk & 255u, (u.fbmsk >> 8) & 255u, (u.fbmsk >> 16) & 255u, (u.fbmsk >> 24) & 255u);
	o = (o & ~m) | (uint4(d) & m);
	out.c = float4(o) / 255.0f;
	return out;
}

fragment FOut fs_hud(VOut in [[stage_in]], float4 dst [[color(0)]], constant FU& u [[buffer(0)]],
                     texture2d<float> tex [[texture(0)]], texture2d<float> src [[texture(1)]],
                     texture2d<float> cls [[texture(2)]], texture2d<float> map [[texture(3)]], sampler smp [[sampler(0)]],
                     sampler lin [[sampler(1)]]) {
	return shade(in, dst, u, tex, smp, src, cls, map, lin);
}
fragment float4 fs_hud_nz(VOut in [[stage_in]], float4 dst [[color(0)]], constant FU& u [[buffer(0)]],
                          texture2d<float> tex [[texture(0)]], texture2d<float> src [[texture(1)]],
                          texture2d<float> cls [[texture(2)]], texture2d<float> map [[texture(3)]], sampler smp [[sampler(0)]],
                     sampler lin [[sampler(1)]]) {
	return shade(in, dst, u, tex, smp, src, cls, map, lin).c;
}
)MSL";

struct VU {
	float scale[2];
	float offset[2];
	uint32_t max_depth, pad[3];
};
static_assert(sizeof(VU) == 32, "the shader's VU");
struct SpriteGpu {
	float rect[4];
	float uv[4];
	uint32_t z, rgba, pad[2];
};
static_assert(sizeof(SpriteGpu) == 48, "the shader's Sprite");
constexpr u32 kChunk = 80;  // sprites per draw call (setVertexBytes takes 4 KB)

struct FU {
	uint32_t tw, th, wms, wmt, minu, maxu, minv, maxv;
	int32_t rx, ry;
	uint32_t rw, rh;
	uint32_t tme, tfx, tcc, bilinear, exact;
	uint32_t abe, ate, atst, aref, amode, a, b, c, d, fix, fbmsk, colclamp, fba, ct24;
	uint32_t rgba;
	uint32_t font, own;
	float spread;
	uint32_t mapped;
	float sheet[2];
	float pad2[2];
	float outline[4];
};
static_assert(sizeof(FU) == 176, "the shader's FU");

double ms_since(std::chrono::steady_clock::time_point t0) {
	return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

constexpr uint32_t kRing = 1u << 13;  // sprites kept for their markers (a frame holds about 100)
constexpr uint32_t kMaxBatch = 256;   // sprites per marker (rt-boot merges at most this many)
constexpr float kSheetW = 1024.0f, kSheetH = 240.0f;

}  // namespace

namespace rt::gs {

class NativeHud {
public:
	explicit NativeHud(const HwOptions& o) : opt_(o), ring_(kRing) {}
	void push(const HudSprite& s) {
		std::lock_guard<std::mutex> l(m_);
		ring_[s.seq & (kRing - 1)] = s;
		++st_.pushed;
	}
	HudStats stats() {
		std::lock_guard<std::mutex> l(m_);
		HudStats s = st_;
		s.font = font_name_;
		return s;
	}
	void marker(GSState* gs, u64 value);

private:
	bool setup(GSDeviceMTL* dev);
	void load_font();
	id<MTLTexture> make_texture(const RGBA8Image& img);
	id<MTLRenderPipelineState> pipeline(GSDeviceMTL* dev, MTLPixelFormat color, bool depth, MTLColorWriteMask mask);
	id<MTLDepthStencilState> depth_state(GSDeviceMTL* dev, u32 ztst, bool write);
	bool own_palette(const GSState* gs);
	void load_pack_names();
	GIFRegCLAMP replacement_clamp(GSState* gs, const GIFRegTEX0& TEX0, const GIFRegCLAMP& CLAMP, const GIFRegTEX1& TEX1, bool fst,
	                              float maxu, float maxv, HudStats& d);

	HwOptions opt_;
	std::mutex m_;
	std::vector<HudSprite> ring_;
	// GS thread: the batch of the marker being drawn.
	HudSprite batch_[kMaxBatch];
	SpriteGpu gpu_[kMaxBatch];
	HudStats st_;

	// GS thread only.
	id<MTLDevice> mdev_ = nil;
	MRCOwned<id<MTLLibrary>> lib_;
	MRCOwned<id<MTLFunction>> vs_, fs_, fs_nz_;
	std::map<u64, MRCOwned<id<MTLRenderPipelineState>>> pso_;
	MRCOwned<id<MTLDepthStencilState>> dss_[8];
	MRCOwned<id<MTLSamplerState>> smp_[2];
	MRCOwned<id<MTLTexture>> src_, cls_, map_;  // the font source, the sheet's texel classes, font_map.png
	int font_ = 0;                       // 0 game, 1 bitmap, 2 sdf, 3 sdf from a TTF
	float spread_ = 2.0f;
	float outline_[4] = {41 / 255.0f, 16 / 255.0f, 16 / 255.0f, 1.0f};
	u32 palette_[16] = {};  // the sheet's own CLUT (GS colours, A in 0-128), sorted
	int npalette_ = 0;
	std::string font_name_ = "game";
	std::map<u64, bool> own_cache_;
	// The replacement pack's names with a region (textures_dir/<serial>/replacements/**.png), by the
	// name's PSM | TW << 6 | TH << 10, smallest region first.
	struct PackName {
		u64 tex0_hash, clut_hash;
		u32 rw, rh;
	};
	std::map<u32, std::vector<PackName>> pack_;
	bool pack_loaded_ = false;
	// replacement_clamp's choice per texture and estimated region, within one frame.
	struct Refit {
		int frame;
		u32 maxu, maxv;
	};
	std::map<std::pair<u64, u64>, Refit> refit_;
	// RT_NATIVE_HUD_LOG=FILE: each texture name the HUD looks up, once (with the first sprite's UVs).
	FILE* log_ = nullptr;
	bool log_checked_ = false;
	std::set<std::string> logged_;
	bool failed_ = false;
	u32 last_seq_ = 0;
};

id<MTLTexture> NativeHud::make_texture(const RGBA8Image& img) {
	MTLTextureDescriptor* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
	                                                                             width:img.GetWidth()
	                                                                            height:img.GetHeight()
	                                                                         mipmapped:NO];
	d.usage = MTLTextureUsageShaderRead;
	d.storageMode = MTLStorageModeShared;
	id<MTLTexture> t = [mdev_ newTextureWithDescriptor:d];
	[t replaceRegion:MTLRegionMake2D(0, 0, img.GetWidth(), img.GetHeight()) mipmapLevel:0
	       withBytes:img.GetPixels() bytesPerRow:img.GetPitch()];
	return t;
}

// The font source of HwOptions::hud_font from hud_font_dir: font.png (bitmap) or hudfont_sdf.png
// with its JSON (sdf), and for both hudfont_class.png and hudfont_palette.txt.
void NativeHud::load_font() {
	const std::string& mode = opt_.hud_font;
	if (mode.empty() || mode == "game") return;
	const std::string dir = opt_.hud_font_dir.empty() ? std::string(".") : opt_.hud_font_dir;
	auto fail = [&](const std::string& why) {
		font_ = 0;
		font_name_ = "game (" + mode + ": " + why + ")";
		std::fprintf(stderr, "rt_gs_hw: native HUD font: %s\n", font_name_.c_str());
	};
	RGBA8Image cls, src;
	if (!cls.LoadFromFile((dir + "/hudfont_class.png").c_str())) return fail("no hudfont_class.png in " + dir);
	if (mode == "bitmap") {
		if (!src.LoadFromFile((dir + "/font.png").c_str())) return fail("no font.png in " + dir);
		font_ = 1;
		// Optional: the recolouring map (hudfont_map.py); without it other CLUTs take the colours
		// of the texels of each pixel's class.
		RGBA8Image map;
		if (std::filesystem::exists(dir + "/font_map.png") && map.LoadFromFile((dir + "/font_map.png").c_str())) {
			if (map.GetWidth() == src.GetWidth() && map.GetHeight() == src.GetHeight())
				map_ = MRCTransfer(make_texture(map));
			else
				std::fprintf(stderr, "rt_gs_hw: native HUD font: font_map.png is not font.png's size; ignored\n");
		}
	} else if (mode == "sdf") {
		if (!src.LoadFromFile((dir + "/hudfont_sdf.png").c_str())) return fail("no hudfont_sdf.png in " + dir);
		std::ifstream j(dir + "/hudfont_sdf.json");
		std::stringstream ss;
		ss << j.rdbuf();
		const std::string t = ss.str();
		const size_t p = t.find("\"spread\"");
		if (p != std::string::npos) spread_ = std::strtof(t.c_str() + t.find(':', p) + 1, nullptr);
		// A TTF's outlines do not follow the sheet's texels: colours by row (row_colour).
		font_ = t.find("\"ttf\"") != std::string::npos ? 3 : 2;
	} else {
		return fail("unknown source");
	}
	{
		std::ifstream pf(dir + "/hudfont_palette.txt");
		std::string w;
		while (npalette_ < 16 && pf >> w) palette_[npalette_++] = u32(std::strtoul(w.c_str(), nullptr, 16));
		std::sort(palette_, palette_ + npalette_);
	}
	src_ = MRCTransfer(make_texture(src));
	cls_ = MRCTransfer(make_texture(cls));
	font_name_ = map_ ? mode + " (mapped)" : mode;
}

bool NativeHud::setup(GSDeviceMTL* dev) {
	if (lib_) return true;
	if (failed_) return false;
	mdev_ = dev->m_dev.dev;
	MTLCompileOptions* opt = [[[MTLCompileOptions alloc] init] autorelease];
	opt.fastMathEnabled = NO;
	NSError* err = nil;
	id<MTLLibrary> lib = [mdev_ newLibraryWithSource:[NSString stringWithUTF8String:kShader] options:opt error:&err];
	if (!lib) {
		std::fprintf(stderr, "rt_gs_hw: native HUD shader: %s\n", err ? [[err localizedDescription] UTF8String] : "?");
		failed_ = true;
		return false;
	}
	lib_ = MRCTransfer(lib);
	vs_ = MRCTransfer([lib newFunctionWithName:@"vs_hud"]);
	fs_ = MRCTransfer([lib newFunctionWithName:@"fs_hud"]);
	fs_nz_ = MRCTransfer([lib newFunctionWithName:@"fs_hud_nz"]);
	for (int i = 0; i < 2; ++i) {
		MTLSamplerDescriptor* sd = [[MTLSamplerDescriptor new] autorelease];
		sd.minFilter = sd.magFilter = i ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
		sd.sAddressMode = sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
		smp_[i] = MRCTransfer([mdev_ newSamplerStateWithDescriptor:sd]);
	}
	load_font();
	return true;
}

id<MTLRenderPipelineState> NativeHud::pipeline(GSDeviceMTL* dev, MTLPixelFormat color, bool depth, MTLColorWriteMask mask) {
	const u64 key = u64(depth) | u64(mask) << 2 | u64(color) << 8;
	auto it = pso_.find(key);
	if (it != pso_.end()) return it->second;
	MTLRenderPipelineDescriptor* pd = [[MTLRenderPipelineDescriptor new] autorelease];
	pd.vertexFunction = vs_;
	pd.fragmentFunction = depth ? fs_ : fs_nz_;
	pd.colorAttachments[0].pixelFormat = color;
	pd.colorAttachments[0].writeMask = mask;
	pd.depthAttachmentPixelFormat = depth ? MTLPixelFormatDepth32Float_Stencil8 : MTLPixelFormatInvalid;
	NSError* err = nil;
	id<MTLRenderPipelineState> p = [dev->m_dev.dev newRenderPipelineStateWithDescriptor:pd error:&err];
	if (!p) {
		std::fprintf(stderr, "rt_gs_hw: native HUD pipeline: %s\n", err ? [[err localizedDescription] UTF8String] : "?");
		return nil;
	}
	pso_[key] = MRCTransfer(p);
	return p;
}

id<MTLDepthStencilState> NativeHud::depth_state(GSDeviceMTL* dev, u32 ztst, bool write) {
	const u32 k = (ztst & 3u) | (write ? 4u : 0u);
	if (!dss_[k]) {
		MTLDepthStencilDescriptor* d = [[MTLDepthStencilDescriptor new] autorelease];
		d.depthCompareFunction = ztst == 0 ? MTLCompareFunctionNever : ztst == 1 ? MTLCompareFunctionAlways
		                         : ztst == 2 ? MTLCompareFunctionGreaterEqual : MTLCompareFunctionGreater;
		d.depthWriteEnabled = write;
		dss_[k] = MRCTransfer([dev->m_dev.dev newDepthStencilStateWithDescriptor:d]);
	}
	return dss_[k];
}

// Whether the expanded CLUT (after Read32) is the font sheet's own palette (as a set: the sheet's
// PNG does not keep the indices).
bool NativeHud::own_palette(const GSState* gs) {
	if (npalette_ != 16) return false;
	const u32* p = gs->m_mem.m_clut;
	u32 live[16];
	std::memcpy(live, p, sizeof live);
	std::sort(live, live + 16);
	for (int i = 0; i < 16; ++i) {
		const u32 a = live[i], b = palette_[i];
		for (int k = 0; k < 32; k += 8)
			if (std::abs(int((a >> k) & 255) - int((b >> k) & 255)) > 2) return false;
	}
	return true;
}

// The pack's names with a region (GSTextureReplacements.cpp's formats): "<tex0>-<clut>-r<W>x<H>-<bits>"
// and "<tex0>-r<W>x<H>-<bits>".
void NativeHud::load_pack_names() {
	pack_loaded_ = true;
	if (opt_.textures_dir.empty()) return;
	namespace fs = std::filesystem;
	std::error_code ec;
	const fs::path dir = fs::path(opt_.textures_dir) / opt_.serial / "replacements";
	for (fs::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
		const std::string f = it->path().filename().string();
		PackName pn{};
		u32 bits = 0;
		char dot = 0;
		if (std::sscanf(f.c_str(), "%" SCNx64 "-%" SCNx64 "-r%ux%u-%08x%c", &pn.tex0_hash, &pn.clut_hash, &pn.rw, &pn.rh, &bits,
		                &dot) == 6 && dot == '.') {
		} else if (std::sscanf(f.c_str(), "%" SCNx64 "-r%ux%u-%08x%c", &pn.tex0_hash, &pn.rw, &pn.rh, &bits, &dot) == 5 &&
		           dot == '.') {
			pn.clut_hash = 0;
		} else {
			continue;
		}
		pack_[bits & 0x3fffu].push_back(pn);
	}
	for (auto& kv : pack_)
		std::sort(kv.second.begin(), kv.second.end(),
		          [](const PackName& a, const PackName& b) { return u64(a.rw) * a.rh < u64(b.rw) * b.rh; });
}

// The CLAMP the HUD's texture is looked up with, so it finds the replacement the emulated draw
// finds. With UserHacks_EstimateTextureRegion (on with --gs-textures) GSRendererHW::Draw turns a
// clamped draw from a texture of 512x512 or more into a region clamp from (0, 0) to the draw's
// largest UV, and a replacement's name (its hash and -rWxH) is that region's: the same rule is
// applied to the marker's sprites (the cache's own lookup does not estimate). The region follows
// the UVs (a life bar's follows the life), so a size the pack was not dumped at has no
// replacement: then the pack's regions of the same texture that cover the sprites are tried
// (smallest first, at most 8), each hashed as the cache hashes it, and the first that names a
// pack file is used.
GIFRegCLAMP NativeHud::replacement_clamp(GSState* gs, const GIFRegTEX0& TEX0, const GIFRegCLAMP& CLAMP, const GIFRegTEX1& TEX1,
                                         bool fst, float maxu, float maxv, HudStats& d) {
	GIFRegCLAMP MC = CLAMP;
	if (!GSConfig.UserHacks_EstimateTextureRegion) return MC;
	if (!(fst || (CLAMP.WMS == CLAMP_CLAMP && CLAMP.WMT == CLAMP_CLAMP)) || TEX0.TW < 9 || TEX0.TH < 9 ||
	    CLAMP.WMS >= CLAMP_REGION_CLAMP || CLAMP.WMT >= CLAMP_REGION_CLAMP || maxu >= 512.0f || maxv >= 512.0f)
		return MC;
	// GSVertexTrace's filter choice (MXL 0: the magnification filter; else by K, the LOD of a sprite).
	bool linear;
	if (TEX1.MXL == 0)
		linear = TEX1.IsMagLinear();
	else
		linear = TEX1.K <= 0 ? TEX1.IsMagLinear() : TEX1.IsMinLinear();
	if (GSConfig.TextureFiltering == BiFiltering::Nearest) linear = false;
	if (GSConfig.TextureFiltering == BiFiltering::Forced) linear = true;
	const float add = linear ? 0.5f : 0.0f;
	MC.WMS = CLAMP_REGION_CLAMP;
	MC.WMT = CLAMP_REGION_CLAMP;
	MC.MINU = 0;
	MC.MINV = 0;
	MC.MAXU = u32(int(maxu + add));
	MC.MAXV = u32(int(maxv + add));
	++d.estimated;
	if (!pack_loaded_) load_pack_names();
	if (!GSConfig.LoadTextureReplacements) return MC;
	const u32 bits = u32(TEX0.PSM) | u32(TEX0.TW) << 6 | u32(TEX0.TH) << 10;
	const auto pit = pack_.find(bits);
	if (pit == pack_.end()) return MC;
	const bool pal = GSLocalMemory::m_psm[TEX0.PSM].pal > 0;
	const u32* clut = pal ? static_cast<const u32*>(gs->m_mem.m_clut) : nullptr;
	const int frame = g_perfmon.GetFrame();
	const std::pair<u64, u64> mkey{TEX0.U64 & 0x3ffffffffull,
	                               u64(MC.MAXU) | u64(MC.MAXV) << 16 | (pal ? u64(clut[1]) << 32 : 0)};
	const auto mit = refit_.find(mkey);
	if (mit != refit_.end() && mit->second.frame == frame) {
		if (mit->second.maxu != MC.MAXU || mit->second.maxv != MC.MAXV) ++d.refit;
		MC.MAXU = mit->second.maxu;
		MC.MAXV = mit->second.maxv;
		return MC;
	}
	if (refit_.size() > 4096) refit_.clear();
	auto in_pack = [&](u32 w, u32 h) {
		GSTextureCache::SourceRegion r{};
		r.SetX(0, w);
		r.SetY(0, h);
		const GSTextureCache::HashCacheKey k = GSTextureCache::HashCacheKey::Create(TEX0, gs->m_env.TEXA, clut, nullptr, r, false);
		const u64 ch = pal ? k.CLUTHash : 0;
		for (const PackName& p : pit->second)
			if (p.rw == w && p.rh == h && p.tex0_hash == k.TEX0Hash && p.clut_hash == ch) return true;
		return false;
	};
	Refit pick{frame, MC.MAXU, MC.MAXV};
	if (!in_pack(MC.MAXU + 1, MC.MAXV + 1)) {
		u32 tried = 0, last_w = 0, last_h = 0;
		for (const PackName& p : pit->second) {
			if (p.rw < MC.MAXU + 1 || p.rh < MC.MAXV + 1 || p.rw > 512 || p.rh > 512) continue;
			if (p.rw == last_w && p.rh == last_h) continue;  // that size was hashed already
			last_w = p.rw;
			last_h = p.rh;
			if (++tried > 8) break;
			if (in_pack(p.rw, p.rh)) {
				pick.maxu = p.rw - 1;
				pick.maxv = p.rh - 1;
				++d.refit;
				break;
			}
		}
	}
	refit_[mkey] = pick;
	MC.MAXU = pick.maxu;
	MC.MAXV = pick.maxv;
	return MC;
}

void NativeHud::marker(GSState* gs, u64 value) { @autoreleasepool {
	const auto t0 = std::chrono::steady_clock::now();
	const u32 seq = u32(value);
	const u32 count = std::clamp<u32>(u32(value >> 32) & 0xffffu, 1u, kMaxBatch);
	{
		std::lock_guard<std::mutex> l(m_);
		++st_.markers;
		for (u32 k = 0; k < count; ++k) {
			batch_[k] = ring_[(seq + k) & (kRing - 1)];
			if (batch_[k].seq != seq + k || seq == 0) {
				++st_.missing;
				return;
			}
		}
		if (seq == last_seq_) ++st_.repeats;
		last_seq_ = seq;
	}
	const HudSprite& s = batch_[0];
	HudStats d{};
	auto finish = [&] {
		std::lock_guard<std::mutex> l(m_);
		st_.drawn += d.drawn;
		st_.draws += d.draws;
		st_.glyphs += d.glyphs;
		st_.font_draws += d.font_draws;
		st_.no_target += d.no_target;
		st_.no_source += d.no_source;
		st_.replaced += d.replaced;
		st_.estimated += d.estimated;
		st_.refit += d.refit;
		st_.encode_ms += ms_since(t0);
	};
	GSDeviceMTL* dev = static_cast<GSDeviceMTL*>(g_gs_device.get());
	if (!dev || !g_texture_cache || !setup(dev)) {
		++d.no_target;
		finish();
		return;
	}
	GIFRegPRIM PRIM = gs->m_env.PRIM;
	if (gs->m_env.PRMODECONT.AC == 0) {
		const u32 type = PRIM.PRIM;
		PRIM.U32[0] = gs->m_env.PRMODE.U32[0];
		PRIM.PRIM = type;
	}
	const GSDrawingContext& C = gs->m_env.CTXT[PRIM.CTXT];
	const GIFRegFRAME FRAME = C.FRAME;
	const GIFRegZBUF ZBUF = C.ZBUF;
	const GIFRegTEST TEST = C.TEST;
	const GIFRegTEX0 TEX0 = C.TEX0;
	const GIFRegCLAMP CLAMP = C.CLAMP;
	const GIFRegALPHA ALPHA = C.ALPHA;

	// The targets, as native_draw_metal.mm (and GSRendererHW::Draw) find them.
	const GSVector4i scissor_rc(int(C.SCISSOR.SCAX0), int(C.SCISSOR.SCAY0), int(C.SCISSOR.SCAX1) + 1,
	                            int(C.SCISSOR.SCAY1) + 1);
	const float tscale = GSRendererHW::GetInstance()->GetTextureScaleFactor();
	GSTextureCache::Target* rt =
		g_texture_cache->GetExactTarget(FRAME.Block(), FRAME.FBW, GSTextureCache::RenderTarget, FRAME.Block());
	if (!rt) {
		GIFRegTEX0 T{};
		T.TBP0 = FRAME.Block();
		T.TBW = FRAME.FBW;
		T.PSM = FRAME.PSM;
		rt = g_texture_cache->LookupDrawTarget(T, GSVector2i(scissor_rc.z, scissor_rc.w), tscale,
		                                       GSTextureCache::RenderTarget, true, FRAME.FBMSK, GSConfig.PreloadFrameWithGSData,
		                                       true, true, scissor_rc);
		if (!rt)
			rt = g_texture_cache->CreateTarget(T, GSVector2i(scissor_rc.z, scissor_rc.w), GSVector2i(scissor_rc.z, scissor_rc.w),
			                                   tscale, GSTextureCache::RenderTarget, true, FRAME.FBMSK, false,
			                                   GSConfig.PreloadFrameWithGSData, true, scissor_rc);
	}
	if (!rt || !rt->m_texture) {
		++d.no_target;
		finish();
		return;
	}
	const bool zte = TEST.ZTE != 0 && TEST.ZTST != 1;
	GSTextureCache::Target* ds = nullptr;
	if (zte) {
		ds = g_texture_cache->GetExactTarget(ZBUF.Block(), FRAME.FBW, GSTextureCache::DepthStencil, ZBUF.Block());
		if (!ds) {
			GIFRegTEX0 T{};
			T.TBP0 = ZBUF.Block();
			T.TBW = FRAME.FBW;
			T.PSM = ZBUF.PSM;
			ds = g_texture_cache->LookupDrawTarget(T, GSVector2i(scissor_rc.z, scissor_rc.w), rt->GetScale(),
			                                       GSTextureCache::DepthStencil, true, 0, GSConfig.PreloadFrameWithGSData,
			                                       true, true, scissor_rc);
		}
	}

	// The sprites: corners in pixels, moved toward their anchors (hud_squeeze); UV as the GS
	// interpolates it, U0 at X0 and U1 at X1 (the game's u*16+8 .. (u+w-1)*16+8), sampled where the
	// GS samples (the pixel's corner: the half-pixel offset of the positions).
	const float ofx = float(int(C.XYOFFSET.OFX)), ofy = float(int(C.XYOFFSET.OFY));
	const float k = opt_.hud_squeeze;
	float bx0 = 1e9f, bx1 = -1e9f, by0 = 1e9f, by1 = -1e9f;
	int ua = 1 << 20, ub = -1, va = 1 << 20, vb = -1;
	float fmaxu = 0.0f, fmaxv = 0.0f;  // the largest UV in texels (GSVertexTrace's m_max.t)
	for (u32 i = 0; i < count; ++i) {
		const HudSprite& q = batch_[i];
		float x0 = (float(q.x0) - ofx) / 16.0f, x1 = (float(q.x1) - ofx) / 16.0f;
		if (k != 1.0f && !(x0 <= 0.0f && x1 >= 640.0f)) {
			auto squeeze = [&](float x) {
				switch (q.anchor) {
				case kHudAnchorLeft: return x * k;
				case kHudAnchorRight: return 640.0f - (640.0f - x) * k;
				default: return 320.0f + (x - 320.0f) * k;
				}
			};
			x0 = squeeze(x0);
			x1 = squeeze(x1);
		}
		SpriteGpu& g = gpu_[i];
		g.rect[0] = x0 * 16.0f + ofx;
		g.rect[1] = float(q.y0);
		g.rect[2] = x1 * 16.0f + ofx;
		g.rect[3] = float(q.y1);
		g.uv[0] = float(q.u0) / 16.0f;
		g.uv[1] = float(q.v0) / 16.0f;
		g.uv[2] = float(q.u1) / 16.0f;
		g.uv[3] = float(q.v1) / 16.0f;
		g.z = q.z;
		g.rgba = q.rgba;
		bx0 = std::min({bx0, x0, x1});
		bx1 = std::max({bx1, x0, x1});
		by0 = std::min({by0, (float(q.y0) - ofy) / 16.0f, (float(q.y1) - ofy) / 16.0f});
		by1 = std::max({by1, (float(q.y0) - ofy) / 16.0f, (float(q.y1) - ofy) / 16.0f});
		ua = std::min({ua, q.u0 >> 4, q.u1 >> 4});
		ub = std::max({ub, (q.u0 >> 4) + 1, (q.u1 >> 4) + 1});
		va = std::min({va, q.v0 >> 4, q.v1 >> 4});
		vb = std::max({vb, (q.v0 >> 4) + 1, (q.v1 >> 4) + 1});
		fmaxu = std::max({fmaxu, float(q.u0) / 16.0f, float(q.u1) / 16.0f});
		fmaxv = std::max({fmaxv, float(q.v0) / 16.0f, float(q.v1) / 16.0f});
	}
	VU vu{};

	// The texture through the pin's cache, the sprite's texel rectangle as the region.
	FU fu{};
	fu.tw = 1u << std::min<u32>(TEX0.TW, 10u);
	fu.th = 1u << std::min<u32>(TEX0.TH, 10u);
	fu.wms = CLAMP.WMS;
	fu.wmt = CLAMP.WMT;
	fu.minu = CLAMP.MINU;
	fu.maxu = CLAMP.MAXU;
	fu.minv = CLAMP.MINV;
	fu.maxv = CLAMP.MAXV;
	fu.tme = PRIM.TME;
	fu.tfx = TEX0.TFX;
	fu.tcc = TEX0.TCC;
	fu.bilinear = C.TEX1.MMAG & 1u;
	fu.sheet[0] = kSheetW;
	fu.sheet[1] = kSheetH;
	std::memcpy(fu.outline, outline_, sizeof outline_);
	const bool glyph = (s.flags & kHudGlyph) && TEX0.TBP0 == 0 && TEX0.PSM == PSMT4HL && TEX0.TW == 10 && vb <= int(kSheetH);
	d.glyphs += glyph ? count : 0;
	GSTextureCache::Source* src = nullptr;
	if (PRIM.TME) {
		// The texels the sprite reaches (one more with the bilinear filter), as the pin's own
		// GetTextureMinMax gives them: the same region, the same cached source as the emulated draw.
		const int m = fu.bilinear ? 1 : 0;
		GSVector4i r(std::max(ua - m, 0), std::max(va - m, 0), ub + m, vb + m);
		r = r.rintersect(GSVector4i(0, 0, int(fu.tw), int(fu.th)));
		if (GSLocalMemory::m_psm[TEX0.PSM].pal > 0) gs->m_mem.m_clut.Read32(TEX0, gs->m_env.TEXA);
		if (glyph && font_ != 0) {
			fu.font = u32(font_);
			fu.spread = spread_;
			if (font_ == 1) {
				const u64 key = TEX0.CBP | u64(TEX0.CSA) << 16 | u64(gs->m_mem.m_clut[1]) << 32;
				auto it = own_cache_.find(key);
				fu.own = (it != own_cache_.end() ? it->second : (own_cache_[key] = own_palette(gs))) ? 1u : 0u;
				fu.mapped = map_ ? 1u : 0u;
			}
			d.font_draws += count;
		}
		const GIFRegCLAMP LC = replacement_clamp(gs, TEX0, CLAMP, C.TEX1, PRIM.FST != 0, fmaxu, fmaxv, d);
		src = g_texture_cache->LookupSource(true, TEX0, gs->m_env.TEXA, LC, r, nullptr, false, fu.bilinear != 0, FRAME,
		                                    true, true);
		const bool replaced = src && src->m_from_hash_cache && src->m_from_hash_cache->is_replacement;
		if (replaced) d.replaced += count;
		if (!log_checked_) {
			log_checked_ = true;
			if (const char* p = std::getenv("RT_NATIVE_HUD_LOG")) log_ = std::fopen(p, "w");
		}
		if (log_) {
			GSTextureCache::SourceRegion lr = GSTextureCache::SourceRegion::Create(TEX0, LC);
			const bool pal = GSLocalMemory::m_psm[TEX0.PSM].pal > 0;
			const GSTextureCache::HashCacheKey k = GSTextureCache::HashCacheKey::Create(
				TEX0, gs->m_env.TEXA, pal ? static_cast<const u32*>(gs->m_mem.m_clut) : nullptr, nullptr, lr, false);
			char name[160];
			const u32 bits = u32(TEX0.PSM) | u32(TEX0.TW) << 6 | u32(TEX0.TH) << 10;
			if (k.region_width || k.region_height)
				std::snprintf(name, sizeof name, "%" PRIx64 "-%" PRIx64 "-r%ux%u-%08x", k.TEX0Hash, pal ? k.CLUTHash : 0,
				              k.region_width, k.region_height, bits);
			else
				std::snprintf(name, sizeof name, "%" PRIx64 "-%" PRIx64 "-%08x", k.TEX0Hash, pal ? k.CLUTHash : 0, bits);
			if (logged_.insert(name).second) {
				std::fprintf(log_, "%d %s %s uv %d,%d..%d,%d count %u tbp %x cbp %x\n", g_perfmon.GetFrame(), name,
				             replaced ? "replaced" : "native", s.u0 >> 4, s.v0 >> 4, s.u1 >> 4, s.v1 >> 4, count,
				             u32(TEX0.TBP0), u32(TEX0.CBP));
				std::fflush(log_);
			}
		}
		if (!src || !src->m_texture) {
			++d.no_source;
			fu.tme = 0;
			fu.font = 0;
		} else {
			const GSVector2i us = src->m_unscaled_size;
			fu.rx = src->m_region.HasX() ? src->m_region.GetMinX() : 0;
			fu.ry = src->m_region.HasY() ? src->m_region.GetMinY() : 0;
			fu.rw = u32(std::max(us.x, 1));
			fu.rh = u32(std::max(us.y, 1));
			const GSVector2i ts = src->m_texture->GetSize();
			fu.exact = (ts.x == us.x && ts.y == us.y && !src->m_texture->IsCompressedFormat() && !src->m_from_target) ? 1u : 0u;
			if (!fu.exact) fu.font = 0;  // the class lookups read texels 1:1
		}
	}
	fu.abe = PRIM.ABE;
	fu.ate = TEST.ATE;
	fu.atst = TEST.ATST;
	fu.aref = TEST.AREF;
	fu.a = ALPHA.A;
	fu.b = ALPHA.B;
	fu.c = ALPHA.C;
	fu.d = ALPHA.D;
	fu.fix = ALPHA.FIX;
	fu.fbmsk = FRAME.FBMSK;
	fu.colclamp = gs->m_env.COLCLAMP.CLAMP;
	fu.fba = C.FBA.FBA;
	fu.ct24 = FRAME.PSM == PSMCT24 ? 1u : 0u;

	// Positions: GSRendererHW::DetermineVSConfig (native_draw_metal.mm).
	const float scale = rt->GetScale();
	const GSVector2i rsize = rt->m_texture->GetSize();
	const GSVector2i usize = rt->GetUnscaledSize();
	{
		float sx, sy, ox2, oy2;
		if (GSConfig.UserHacks_HalfPixelOffset < GSHalfPixelOffset::Native && scale > 1.0f) {
			sx = 2.0f * scale / float(rsize.x << 4);
			sy = 2.0f * scale / float(rsize.y << 4);
			ox2 = -1.0f / float(rsize.x);
			oy2 = -1.0f / float(rsize.y);
			if (rt->OffsetHack_modxy > 1.0f) {
				ox2 *= rt->OffsetHack_modxy;
				oy2 *= rt->OffsetHack_modxy;
			}
		} else {
			sx = 2.0f / float(usize.x << 4);
			sy = 2.0f / float(usize.y << 4);
			ox2 = -1.0f / float(usize.x);
			oy2 = -1.0f / float(usize.y);
		}
		vu.scale[0] = sx;
		vu.scale[1] = sy;
		vu.offset[0] = ofx * sx + ox2 + 1.0f;
		vu.offset[1] = ofy * sy + oy2 + 1.0f;
		const u32 zpsm = ZBUF.PSM & 0xfu;
		vu.max_depth = zpsm == 0 ? 0xffffffffu : zpsm == 1 ? 0xffffffu : 0xffffu;
	}

	GSTexture* depth_tex = ds ? ds->m_texture : nullptr;
	dev->BeginRenderPass(@"rt-native-hud", rt->m_texture, MTLLoadActionLoad, depth_tex, MTLLoadActionLoad);
	id<MTLRenderCommandEncoder> enc = dev->m_current_render.encoder;
	GSTextureMTL* rtm = static_cast<GSTextureMTL*>(rt->m_texture);
	MTLColorWriteMask mask = MTLColorWriteMaskRed | MTLColorWriteMaskGreen | MTLColorWriteMaskBlue;
	if (!fu.ct24) mask |= MTLColorWriteMaskAlpha;
	id<MTLRenderPipelineState> pso = pipeline(dev, rtm->GetTexture().pixelFormat, depth_tex != nullptr, mask);
	if (!pso) {
		++d.no_target;
		finish();
		return;
	}
	[enc setRenderPipelineState:pso];
	[enc setVertexBytes:&vu length:sizeof vu atIndex:0];
	auto draw = [&] {
		for (u32 at = 0; at < count; at += kChunk) {
			const u32 n = std::min(kChunk, count - at);
			[enc setVertexBytes:&gpu_[at] length:n * sizeof(SpriteGpu) atIndex:1];
			[enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 * n];
		}
	};
	id<MTLTexture> t0tex = rtm->GetTexture();
	if (fu.tme && src) {
		GSTextureMTL* tm = static_cast<GSTextureMTL*>(src->m_texture);
		t0tex = tm->GetTexture();
		tm->m_last_read = dev->m_current_draw;
	}
	[enc setFragmentTexture:t0tex atIndex:0];
	[enc setFragmentTexture:(src_ ? (id<MTLTexture>)src_ : t0tex) atIndex:1];
	[enc setFragmentTexture:(cls_ ? (id<MTLTexture>)cls_ : t0tex) atIndex:2];
	[enc setFragmentTexture:(map_ ? (id<MTLTexture>)map_ : t0tex) atIndex:3];
	[enc setFragmentSamplerState:smp_[fu.bilinear ? 1 : 0] atIndex:0];
	[enc setFragmentSamplerState:smp_[1] atIndex:1];

	const GSVector4i drawn = scissor_rc.rintersect(GSVector4i(0, 0, usize.x, usize.y));
	if (drawn.rempty()) {
		finish();
		return;
	}
	MTLScissorRect sr;
	sr.x = NSUInteger(std::floor(float(drawn.x) * scale));
	sr.y = NSUInteger(std::floor(float(drawn.y) * scale));
	sr.width = std::min<NSUInteger>(NSUInteger(std::ceil(float(drawn.z) * scale)), NSUInteger(rsize.x)) - sr.x;
	sr.height = std::min<NSUInteger>(NSUInteger(std::ceil(float(drawn.w) * scale)), NSUInteger(rsize.y)) - sr.y;
	[enc setScissorRect:sr];

	const u32 ztst = zte ? u32(TEST.ZTST) : 1u;
	const bool zmsk = ZBUF.ZMSK != 0;
	const bool atest = fu.ate && fu.atst != 1;
	fu.amode = atest ? 1u : 0u;
	if (depth_tex) [enc setDepthStencilState:depth_state(dev, ztst, !zmsk)];
	[enc setFragmentBytes:&fu length:sizeof fu atIndex:0];
	draw();
	if (atest && TEST.AFAIL != 0) {
		FU f = fu;
		f.amode = 2;
		if (TEST.AFAIL == 2) f.fbmsk = 0xffffffffu;
		if (TEST.AFAIL == 3) f.fbmsk |= 0xff000000u;
		if (depth_tex) [enc setDepthStencilState:depth_state(dev, ztst, TEST.AFAIL == 2 && !zmsk)];
		[enc setFragmentBytes:&f length:sizeof f atIndex:0];
		draw();
	}
	d.drawn += count;
	++d.draws;

	{
		auto& cr = dev->m_current_render;
		const bool rt1 = cr.has.rt1_depth;
		cr.has = {};
		cr.has.rt1_depth = rt1;
		cr.depth_sel.key = 0xff;
		for (GSTexture*& t : cr.tex) t = nullptr;
		cr.vertex_buffer = nil;
		cr.vs_index_buffer = nil;
	}
	// The sprites' rectangle in the target, for the cache's bookkeeping.
	const GSVector4i box = GSVector4i(int(std::floor(bx0)), int(std::floor(by0)), int(std::ceil(bx1)), int(std::ceil(by1)))
	                           .rintersect(drawn);
	if (!box.rempty()) {
		rt->UpdateValidity(box, false);
		rt->UpdateDrawn(box, false);
		rt->m_last_draw = gs->s_n;
		g_texture_cache->InvalidateVideoMem(gs->m_mem.GetOffset(FRAME.Block(), FRAME.FBW, FRAME.PSM), box, false);
		if (ds && ds->m_texture && !zmsk) {
			ds->UpdateValidity(box, false);
			ds->UpdateDrawn(box, false);
			ds->m_last_draw = gs->s_n;
			g_texture_cache->InvalidateVideoMem(gs->m_mem.GetOffset(ZBUF.Block(), FRAME.FBW, ZBUF.PSM), box, false);
		}
	}
	g_texture_cache->InvalidateTemporarySource();
	finish();
}}

NativeHud* native_hud_create(const HwOptions& opt) { return new NativeHud(opt); }
void native_hud_destroy(NativeHud* d) { delete d; }
void native_hud_push(NativeHud* d, const HudSprite& s) { d->push(s); }
void native_hud_marker(NativeHud* d, GSState* gs, uint64_t value) { d->marker(gs, value); }
HudStats native_hud_stats(NativeHud* d) { return d->stats(); }

}  // namespace rt::gs
