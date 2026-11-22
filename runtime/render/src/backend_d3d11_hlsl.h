// SPDX-License-Identifier: GPL-3.0-or-later
//
// The HLSL of rt_render's D3D11 backend (backend_d3d11.cpp; R7): backend_metal.mm's MSL
// ported to Shader Model 5.0, compiled at run time by the OS's D3DCompiler_47. What differs from
// the Metal pipeline (D3D11 has no framebuffer fetch and SM 5.0 no 64-bit integers):
//   - the colour target is an RGBA8 UNORM render target (the same bytes as Metal's RGBA8Uint) and
//     the GS blend ((A - B) * C >> 7) + D is fixed-function: the shader outputs the source's share
//     (exact where the destination's coefficient is 0 or 1) and the factor C / 128 as the second
//     source's alpha (dual-source blending); the hardware adds the destination's share, rounded
//     where the GS floors (every blend TTT uses is of this form);
//   - Z is a D32_FLOAT depth buffer holding z * 2^-32 (exact for TTT's Z16 and any Z24), tested by
//     the hardware with the GS's GEQUAL/GREATER and written by SV_Depth;
//   - the alpha test's AFAIL modes are two passes (DrawB.d_apass: 1 the passing pixels with the
//     state's writes, 2 the failing ones with AFAIL's), as ARMSX2's GSDevice11 does, with an order
//     buffer (PRIMID, d_seq) that keeps the GS's primitive order between them;
//   - at 1x (EXACT, doubles in shaders) SoftGs's barycentric numerators exactly, as Metal's 64-bit
//     integers; above 1x the float forms of Metal's R4 "fast" path.
// Specialisation: SPEC 1 with FC_A, FC_B (the Metal function constants' packing), FAST, EXACT and
// PRIMID, as preprocessor macros; without SPEC the state comes from DrawCB at run time.
#pragma once

namespace rt::render::d3d11 {

inline const char* kHlsl = R"HLSL(
#ifndef SPEC
#define SPEC 0
#endif
#ifndef FC_A
#define FC_A 0u
#endif
#ifndef FC_B
#define FC_B 0u
#endif
#ifndef FAST
#define FAST 0
#endif
#ifndef EXACT
#define EXACT 0
#endif
#ifndef PRIMID
#define PRIMID 0
#endif
// The shaders above scale 1 compiled without IEEE strictness carry NOOP 1: a pixel that
// leaves its target as it was is discarded (backend_metal.mm's rule).
#ifndef NOOP
#define NOOP 0
#endif
// HWZ 1 (the relaxed variants above scale 1): no SV_Depth; the hardware tests and writes
// the depth the rasterizer interpolates from the vertices' Z (vs_fast, vs_skin_fast), so it can
// test before the pixel shader runs.
#ifndef HWZ
#define HWZ 0
#endif

// DrawU (backend.h), the replacement rectangles and the target's size.
cbuffer DrawCB : register(b0) {
	uint u_flags, u_fpsm, u_fbmsk, u_zmax;
	uint u_atst, u_aref, u_afail, u_ztst;
	uint u_ba, u_bb, u_bc, u_bd;
	uint u_bfix, u_fogcol, u_tfx, u_tex_kind;
	uint u_ta0, u_ta1, u_aem, u_tw;
	uint u_th, u_wms, u_wmt, u_minu;
	uint u_maxu, u_minv, u_maxv, u_rx;
	uint u_ry, u_rw, u_rh, u_rep;
	float u_scale_x, u_scale_y, u_tsx, u_tsy;
	uint u_font, u_font_own, u_font_mapped;
	float u_font_spread;
	float4 u_rr[8];
	float u_tgt_w, u_tgt_h, u_pad0, u_pad1;
};
cbuffer PalCB : register(b1) { uint4 pal4[64]; };
// The fighters' skinning (SkinU and GpuPass of backend_metal.mm).
cbuffer SkinCB : register(b2) {
	float su_sx, su_sy, su_w, su_h;
	int su_ofx, su_ofy, su_yoff16;
	uint su_first_tri, su_quantize, su_adc, su_iip, su_rep;
	float4 c_q0, c_q1;
	float4 c_l[4];
	float4 c_env[3];
	float4 c_vf[4];
	uint4 c_mode;
};
// Per pass: the triangle records' byte offset in the arena, the bones' (skinned draws), the alpha
// test's pass (0: one pass, AFAIL KEEP discards; 1: the passing pixels; 2: the failing ones), the
// first vertex's index in the arena (SV_VertexID starts at 0 whatever Draw's start), and the
// two-pass draw's number for the primitive order (d_seq; 0: off); the over blend (d_over: 1, 2 with the
// target copy dcopy).
cbuffer DrawB : register(b3) { uint d_tbase, d_bones, d_apass, d_vbase, d_seq, d_over, d_pad1, d_pad2; };

static const uint kSprite = 1u, kColFlat = 2u, kZConst = 4u, kFogConst = 8u, kZFloat = 16u, kGlyph = 32u;
static const uint kTme = 1u, kFst = 2u, kFge = 4u, kAbe = 8u, kPabe = 16u, kColclamp = 32u, kFba = 64u, kAte = 256u,
                  kZte = 512u, kZmsk = 1024u, kBilinear = 2048u, kTcc = 4096u, kRgba = 8192u, kFont = 16384u, kRep = 32768u;

#if SPEC
#define S_fast (FAST != 0)
#define S_flags ((FC_A) & 65535u)
#define S_tex_kind (((FC_A) >> 16) & 7u)
#define S_tfx (((FC_A) >> 19) & 3u)
#define S_atst (((FC_A) >> 25) & 7u)
#define S_afail (((FC_A) >> 28) & 3u)
#define S_ztst (((FC_A) >> 23) & 3u)
#define S_fpsm (((FC_A) >> 21) & 3u)
#define S_ba ((FC_B) & 3u)
#define S_bb (((FC_B) >> 2) & 3u)
#define S_bc (((FC_B) >> 4) & 3u)
#define S_bd (((FC_B) >> 6) & 3u)
#else
#define S_fast (u_scale_x != 1.0f || u_scale_y != 1.0f)
#define S_flags u_flags
#define S_tex_kind u_tex_kind
#define S_tfx u_tfx
#define S_atst u_atst
#define S_afail u_afail
#define S_ztst u_ztst
#define S_fpsm u_fpsm
#define S_ba u_ba
#define S_bb u_bb
#define S_bc u_bc
#define S_bd u_bd
#endif

Texture2D<uint4> tex : register(t0);
Texture2D<float4> rep0 : register(t1);
Texture2D<float4> rep1 : register(t2);
Texture2D<float4> rep2 : register(t3);
Texture2D<float4> rep3 : register(t4);
Texture2D<float4> rep4 : register(t5);
Texture2D<float4> rep5 : register(t6);
Texture2D<float4> rep6 : register(t7);
Texture2D<float4> rep7 : register(t8);
Texture2D<float4> fsrc : register(t9);
Texture2D<float4> fcls : register(t10);
Texture2D<float4> fmap : register(t11);
Texture2D<float4> frgba : register(t12);
ByteAddressBuffer arenaP : register(t13);
// AFAIL's order (backend_d3d11.cpp draw): the last primitive whose pixel passed the alpha test, per
// pixel, written by the first pass as d_seq << 20 | the primitive's index in the draw.
Texture2D<uint> primbuf : register(t14);
Texture2D<uint4> dcopy : register(t15);  // the target before an "over" draw (d_over 2)
SamplerState sL00 : register(s0);
SamplerState sL10 : register(s1);
SamplerState sL01 : register(s2);
SamplerState sL11 : register(s3);
SamplerState sN00 : register(s4);
SamplerState sN10 : register(s5);
SamplerState sN01 : register(s6);
SamplerState sN11 : register(s7);
SamplerState sRepL : register(s8);
SamplerState sRepN : register(s9);

uint palv(uint i) { return pal4[i >> 2][i & 3u]; }
uint to16(uint c) {
	const uint r = (c >> 3) & 31u, g = (c >> 11) & 31u, b = (c >> 19) & 31u, a = (c >> 31) & 1u;
	return r | (g << 5) | (b << 10) | (a << 15);
}
uint x5(uint v) { return (v << 3) | (v >> 2); }
uint from16(uint c) {
	return x5(c & 31u) | (x5((c >> 5) & 31u) << 8) | (x5((c >> 10) & 31u) << 16) | ((c & 0x8000u) != 0u ? 0x80000000u : 0u);
}
uint expand16(uint c) {
	const uint rgb = from16(c & 0x7fffu) & 0xffffffu;
	uint a;
	if ((c & 0x8000u) != 0u) a = u_ta1;
	else a = (u_aem != 0u && (c & 0x7fffu) == 0u) ? 0u : u_ta0;
	return rgb | (a << 24);
}
uint expand24(uint c) {
	const uint rgb = c & 0xffffffu;
	const uint a = (u_aem != 0u && rgb == 0u) ? 0u : u_ta0;
	return rgb | (a << 24);
}
int wrapc(int c, uint mode, int size, int mn, int mx) {
	if (mode == 0u) return c & (size - 1);
	if (mode == 1u) return clamp(c, 0, size - 1);
	if (mode == 2u) return min(max(c, mn), mx);
	return (c & mn) | mx;
}
uint pack4(uint4 c) { return c.r | (c.g << 8) | (c.b << 16) | (c.a << 24); }

uint target_texel(uint2 p) {
	const uint c = pack4(tex.Load(int3(p, 0)));
	if (S_tex_kind == 5u) return c;
	if (S_tex_kind == 6u) return expand24(c);
	return expand16(to16(c));
}

uint texel(int iu, int iv) {
	iu = wrapc(iu, u_wms, int(u_tw), int(u_minu), int(u_maxu));
	iv = wrapc(iv, u_wmt, int(u_th), int(u_minv), int(u_maxv));
	if (S_tex_kind <= 4u) {
		const uint x = uint(clamp(iu - int(u_rx), 0, int(u_rw) - 1)), y = uint(clamp(iv - int(u_ry), 0, int(u_rh) - 1));
		const uint raw = tex.Load(int3(x, y, 0)).r;
		if (S_tex_kind == 1u) return palv(raw & 255u);
		if (S_tex_kind == 2u) return raw;
		if (S_tex_kind == 3u) return expand24(raw);
		return expand16(raw);
	}
	// A render target: the texel's centre at the target's scale.
	uint tw, th;
	tex.GetDimensions(tw, th);
	const uint x = min(uint(max(0.0f, (float(iu + int(u_rx)) + 0.5f) * u_tsx)), tw - 1u);
	const uint y = min(uint(max(0.0f, (float(iv + int(u_ry)) + 0.5f) * u_tsy)), th - 1u);
	return target_texel(uint2(x, y));
}

uint pack_unorm(float4 t) {
	const uint4 b = uint4(clamp(round(t * 255.0f), 0.0f, 255.0f));
	return pack4(b);
}
uint sample_rgba(float fu, float fv) {
	const float2 c = float2((fu - float(u_rx)) / float(u_rw), (fv - float(u_ry)) / float(u_rh));
	const uint w = ((u_wms == 0u || u_wms == 3u) ? 1u : 0u) | ((u_wmt == 0u || u_wmt == 3u) ? 2u : 0u);
	float4 t;
	if ((S_flags & kBilinear) != 0u) {
		if (w == 0u) t = frgba.SampleLevel(sL00, c, 0);
		else if (w == 1u) t = frgba.SampleLevel(sL10, c, 0);
		else if (w == 2u) t = frgba.SampleLevel(sL01, c, 0);
		else t = frgba.SampleLevel(sL11, c, 0);
	} else {
		if (w == 0u) t = frgba.SampleLevel(sN00, c, 0);
		else if (w == 1u) t = frgba.SampleLevel(sN10, c, 0);
		else if (w == 2u) t = frgba.SampleLevel(sN01, c, 0);
		else t = frgba.SampleLevel(sN11, c, 0);
	}
	return pack_unorm(t);
}
uint sample_tex(float fu, float fv) {
	if ((S_flags & kRgba) != 0u) return sample_rgba(fu, fv);
	if (S_tex_kind >= 5u && (u_tsx != 1.0f || u_tsy != 1.0f)) {
		// A render target sampled above scale 1: the pixel under the coordinate (backend_metal.mm).
		const float iu = floor(fu), iv = floor(fv);
		const int wu = wrapc(int(iu), u_wms, int(u_tw), int(u_minu), int(u_maxu));
		const int wv = wrapc(int(iv), u_wmt, int(u_th), int(u_minv), int(u_maxv));
		uint tw, th;
		tex.GetDimensions(tw, th);
		const uint x = min(uint(max(0.0f, (float(wu + int(u_rx)) + (fu - iu)) * u_tsx)), tw - 1u);
		const uint y = min(uint(max(0.0f, (float(wv + int(u_ry)) + (fv - iv)) * u_tsy)), th - 1u);
		return target_texel(uint2(x, y));
	}
	if ((S_flags & kBilinear) == 0u) return texel(int(floor(fu)), int(floor(fv)));
	fu -= 0.5f;
	fv -= 0.5f;
	const float ffu = floor(fu), ffv = floor(fv);
	const int u0 = int(ffu), v0 = int(ffv);
	const float a = fu - ffu, b = fv - ffv;
	const uint c00 = texel(u0, v0), c10 = texel(u0 + 1, v0);
	const uint c01 = texel(u0, v0 + 1), c11 = texel(u0 + 1, v0 + 1);
	uint outv = 0u;
	[unroll] for (uint k = 0u; k < 32u; k += 8u) {
		const float t0 = float((c00 >> k) & 255u) * (1.0f - a) + float((c10 >> k) & 255u) * a;
		const float t1 = float((c01 >> k) & 255u) * (1.0f - a) + float((c11 >> k) & 255u) * a;
		outv |= uint(clamp(int(t0 * (1.0f - b) + t1 * b + 0.5f), 0, 255)) << k;
	}
	return outv;
}

float4 rep_sample_at(uint i, float2 c, bool lin) {
	if (lin) {
		if (i == 0u) return rep0.SampleLevel(sRepL, c, 0);
		if (i == 1u) return rep1.SampleLevel(sRepL, c, 0);
		if (i == 2u) return rep2.SampleLevel(sRepL, c, 0);
		if (i == 3u) return rep3.SampleLevel(sRepL, c, 0);
		if (i == 4u) return rep4.SampleLevel(sRepL, c, 0);
		if (i == 5u) return rep5.SampleLevel(sRepL, c, 0);
		if (i == 6u) return rep6.SampleLevel(sRepL, c, 0);
		return rep7.SampleLevel(sRepL, c, 0);
	}
	if (i == 0u) return rep0.SampleLevel(sRepN, c, 0);
	if (i == 1u) return rep1.SampleLevel(sRepN, c, 0);
	if (i == 2u) return rep2.SampleLevel(sRepN, c, 0);
	if (i == 3u) return rep3.SampleLevel(sRepN, c, 0);
	if (i == 4u) return rep4.SampleLevel(sRepN, c, 0);
	if (i == 5u) return rep5.SampleLevel(sRepN, c, 0);
	if (i == 6u) return rep6.SampleLevel(sRepN, c, 0);
	return rep7.SampleLevel(sRepN, c, 0);
}
// A replacement image: false outside its rectangle (the native texel is drawn).
bool rep_sample(float fu, float fv, uint i, out uint outv) {
	outv = 0u;
	float x = fu, y = fv;
	const float tw = float(u_tw), th = float(u_th);
	if (u_wms == 0u) x -= floor(x / tw) * tw;
	else if (u_wms == 1u) x = clamp(x, 0.0f, tw);
	else if (u_wms == 2u) x = clamp(x, float(u_minu), float(u_maxu) + 1.0f);
	else return false;
	if (u_wmt == 0u) y -= floor(y / th) * th;
	else if (u_wmt == 1u) y = clamp(y, 0.0f, th);
	else if (u_wmt == 2u) y = clamp(y, float(u_minv), float(u_maxv) + 1.0f);
	else return false;
	const float4 r = u_rr[i];
	if (x < r.x || x > r.z || y < r.y || y > r.w) return false;
	const float2 c = float2((x - r.x) / (r.z - r.x), (y - r.y) / (r.w - r.y));
	outv = pack_unorm(rep_sample_at(i, c, (S_flags & kBilinear) != 0u));
	return true;
}

// ---- The HUD font (backend_metal.mm's glyph(), on our texels) ----
static const float2 kSheet = float2(1024.0f, 240.0f);
static const float3 kOutline = float3(41.0f, 16.0f, 16.0f) / 255.0f;
float4 ltex(int x, int y) {
	const uint c = texel(x, y);
	return float4(float(c & 255u), float((c >> 8) & 255u), float((c >> 16) & 255u), float(c >> 24));
}
uint klass(int x, int y) {
	uint w, h;
	fcls.GetDimensions(w, h);
	const int2 p = int2(clamp(x, 0, int(w) - 1), clamp(y, 0, int(h) - 1));
	const float v = fcls.Load(int3(p, 0)).r;
	return v > 0.75f ? 2u : (v > 0.25f ? 1u : 0u);
}
float4 class_colour(float uu, float vv, uint want, bool ring, out bool ok) {
	const float x = uu - 0.5f, y = vv - 0.5f;
	const int x0 = int(floor(x)), y0 = int(floor(y));
	float4 acc = float4(0.0f, 0.0f, 0.0f, 0.0f);
	float ws = 0.0f;
	const int r0 = ring ? -1 : 0, r1 = ring ? 2 : 1;
	[loop] for (int dy = r0; dy <= r1; ++dy) {
		[loop] for (int dx = r0; dx <= r1; ++dx) {
			const int xx = x0 + dx, yy = y0 + dy;
			if (klass(xx, yy) != want) continue;
			const float wx = (dx == 0 || dx == 1) ? max(1e-3f, 1.0f - abs(x - float(xx))) : 1e-3f;
			const float wy = (dy == 0 || dy == 1) ? max(1e-3f, 1.0f - abs(y - float(yy))) : 1e-3f;
			acc += ltex(xx, yy) * (wx * wy);
			ws += wx * wy;
		}
	}
	ok = ws > 0.0f;
	return ok ? acc / ws : float4(0.0f, 0.0f, 0.0f, 0.0f);
}
float4 row_colour(float uu, float vv, uint want, out bool ok) {
	const float y = vv - 0.5f;
	const int y0 = int(floor(y)), xc = int(floor(uu));
	const float fy = y - float(y0);
	float4 acc = float4(0.0f, 0.0f, 0.0f, 0.0f);
	float ws = 0.0f;
	[loop] for (int dy = 0; dy <= 1; ++dy) {
		const float wy = dy == 0 ? 1.0f - fy : fy;
		[loop] for (int dx = -8; dx <= 8; ++dx) {
			if (klass(xc + dx, y0 + dy) != want) continue;
			const float wgt = wy / (1.0f + float(abs(dx)));
			acc += ltex(xc + dx, y0 + dy) * wgt;
			ws += wgt;
		}
	}
	ok = ws > 0.0f;
	return ok ? acc / ws : float4(0.0f, 0.0f, 0.0f, 0.0f);
}
float4 glyph_mapped(float2 uv) {
	uint mw, mh;
	fmap.GetDimensions(mw, mh);
	const float2 sz = float2(mw, mh);
	const float2 k = sz / kSheet;
	const float2 P = uv * k - 0.5f;
	const int2 q0 = int2(floor(P));
	const float2 f = P - float2(q0);
	float4 acc = float4(0.0f, 0.0f, 0.0f, 0.0f);
	float ws = 0.0f, cover = 0.0f;
	[unroll] for (int j = 0; j < 2; ++j) {
		[unroll] for (int i = 0; i < 2; ++i) {
			const int2 q = clamp(q0 + int2(i, j), int2(0, 0), int2(sz) - 1);
			const float wgt = (i ? f.x : 1.0f - f.x) * (j ? f.y : 1.0f - f.y);
			const float4 m = fmap.Load(int3(q, 0));
			cover += wgt * m.a;
			const uint c1 = uint(round(m.r * 255.0f)), c2 = uint(round(m.g * 255.0f));
			if (c1 > 24u || c2 > 24u || m.a <= 0.0f) continue;
			const int2 p = int2(floor((float2(q) + 0.5f) / k));
			const float4 l1 = ltex(p.x + int(c1 % 5u) - 2, p.y + int(c1 / 5u) - 2);
			const float4 l2 = ltex(p.x + int(c2 % 5u) - 2, p.y + int(c2 / 5u) - 2);
			const float ww = wgt * m.a;
			acc += lerp(l1, l2, m.b) * ww;
			ws += ww;
		}
	}
	if (ws <= 0.0f) return float4(0.0f, 0.0f, 0.0f, 0.0f);
	const float4 c = acc / ws;
	return float4(round(c.rgb), round(cover * 128.0f));
}
uint glyph(float2 uv, float w) {
	float cover, fillness;
	float4 c = float4(0.0f, 0.0f, 0.0f, 0.0f);
	bool done = false;
	if (u_font >= 2u) {
		const float2 d = (fsrc.SampleLevel(sRepL, uv / kSheet, 0).rg * 255.0f - 128.0f) / 127.0f * u_font_spread;
		cover = clamp(d.x / w + 0.5f, 0.0f, 1.0f);
		fillness = clamp(d.y / w + 0.5f, 0.0f, 1.0f);
	} else {
		const float4 own = fsrc.SampleLevel(sRepL, uv / kSheet, 0);
		cover = own.a;
		const float3 kk = abs(own.rgb - kOutline);
		fillness = clamp(((kk.r + kk.g + kk.b) * 255.0f - 160.0f) / 100.0f, 0.0f, 1.0f);
		if (u_font_own != 0u) {
			c = float4(round(own.rgb * 255.0f), round(own.a * 128.0f));
			done = true;
		} else if (u_font_mapped != 0u) {
			c = glyph_mapped(uv);
			done = true;
		}
	}
	if (!done) {
		bool okf, oko;
		float4 cf, co;
		if (u_font >= 2u) {
			cf = class_colour(uv.x, uv.y, 2u, false, okf);
			if (!okf) cf = row_colour(uv.x, uv.y, 2u, okf);
			co = class_colour(uv.x, uv.y, 1u, false, oko);
			if (!oko) co = row_colour(uv.x, uv.y, 1u, oko);
		} else {
			cf = class_colour(uv.x, uv.y, 2u, true, okf);
			co = class_colour(uv.x, uv.y, 1u, true, oko);
		}
		if (!okf) cf = co;
		if (!oko) co = cf;
		c = lerp(co, cf, fillness);
		c.a = max(c.a, (okf ? cf.a : 128.0f) * fillness) * cover;
		c = float4(round(c.rgb), round(c.a));
	}
	const uint4 b = uint4(clamp(c, 0.0f, 255.0f));
	return pack4(b);
}

// The output: the colour (the source's share of the blend), the blend factor C / 128 as the second
// source's alpha, the depth.
struct PSOut {
	float4 c0 : SV_Target0;
#if PRIMID
	uint c1 : SV_Target1;  // (the first of two passes: the primitive order, with blending without a second source)
#else
	float4 c1 : SV_Target1;
#endif
#if !HWZ
	float dep : SV_Depth;
#endif
};

struct PixIn {
	int r, g, b, al;
	uint z;
	int fog;
	float tu, tv;
	uint misc, rep;
};

// The GS pixel pipeline (backend_metal.mm pixel()) up to the blend's source share. The depth test
// is the hardware's (late: SV_Depth), the alpha test's AFAIL by passes (d_apass).
PSOut pixel(PixIn a, float gw, float2 ppos, uint pid) {
	PSOut o;
	int r = a.r, g = a.g, b = a.b, al = a.al;
	const uint z = min(a.z, u_zmax);
	if ((S_flags & kZte) != 0u && S_ztst == 0u) discard;
	if ((S_flags & kTme) != 0u) {
		uint tc;
		if ((S_flags & kFont) != 0u && S_tex_kind == 1u && (a.misc & kGlyph) != 0u) tc = glyph(float2(a.tu, a.tv), gw);
		else if ((S_flags & kRep) == 0u || a.rep == 0u || !rep_sample(a.tu, a.tv, a.rep - 1u, tc)) tc = sample_tex(a.tu, a.tv);
		const int tr = int(tc & 255u), tg = int((tc >> 8) & 255u), tb = int((tc >> 16) & 255u), ta = int(tc >> 24);
		const bool tcc = (S_flags & kTcc) != 0u;
		if (S_tfx == 0u) {
			r = clamp((tr * r) >> 7, 0, 255);
			g = clamp((tg * g) >> 7, 0, 255);
			b = clamp((tb * b) >> 7, 0, 255);
			if (tcc) al = clamp((ta * al) >> 7, 0, 255);
		} else if (S_tfx == 1u) {
			r = tr;
			g = tg;
			b = tb;
			if (tcc) al = ta;
		} else {
			r = clamp(((tr * r) >> 7) + al, 0, 255);
			g = clamp(((tg * g) >> 7) + al, 0, 255);
			b = clamp(((tb * b) >> 7) + al, 0, 255);
			if (tcc) al = S_tfx == 2u ? clamp(ta + al, 0, 255) : ta;
		}
	}
	if ((S_flags & kFge) != 0u) {
		const int fr = int(u_fogcol & 255u), fg = int((u_fogcol >> 8) & 255u), fb = int((u_fogcol >> 16) & 255u);
		r = (a.fog * r + (256 - a.fog) * fr) >> 8;
		g = (a.fog * g + (256 - a.fog) * fg) >> 8;
		b = (a.fog * b + (256 - a.fog) * fb) >> 8;
	}
	bool at_ok = true;
	if ((S_flags & kAte) != 0u) {
		const int aref = int(u_aref);
		const uint t = S_atst;
		if (t == 0u) at_ok = false;
		else if (t == 1u) at_ok = true;
		else if (t == 2u) at_ok = al < aref;
		else if (t == 3u) at_ok = al <= aref;
		else if (t == 4u) at_ok = al == aref;
		else if (t == 5u) at_ok = al >= aref;
		else if (t == 6u) at_ok = al > aref;
		else at_ok = al != aref;
	}
	if (d_apass == 0u) {
		if (!at_ok && S_afail == 0u) discard;
	} else if (d_apass == 1u) {
		if (!at_ok) discard;
	} else if (at_ok) {
		discard;
	}
	// The second pass (the failing pixels) of a draw whose first pass recorded its order: a pixel that
	// a later primitive of the draw passed is under that one (whose alpha replaces it) in the GS's
	// order, so it is not drawn over it here.
	if (d_apass == 2u && d_seq != 0u) {
		const uint rec = primbuf.Load(int3(int2(ppos), 0));
		if ((rec >> 20) == d_seq && (rec & 0xfffffu) > (pid & 0xfffffu)) discard;
	}
	// Above scale 1: a pixel of a CT24 target whose blend is (A - B) As + Cd with As 0
	// (the result is Cd; CT24 keeps no alpha) and that writes no Z changes nothing: not drawn.
	if (NOOP && S_fast && S_fpsm == 1u && al == 0 && (S_flags & (kAbe | kPabe)) == kAbe && S_bc == 0u && S_bd == 1u &&
	    u_fbmsk == 0u && !((S_flags & kZte) != 0u && (S_flags & kZmsk) == 0u && !(d_apass == 2u && S_afail != 2u)))
		discard;
	// The blend: out = (A - B) * C / 128 + D per channel with A, B, D of {Cs, Cd, 0}. The shader
	// gives the share of Cs; the hardware adds Cd's (backend_d3d11.cpp blend_state: ZERO, ONE,
	// C, 1 - C, or C subtracted). Where Cd's coefficient is 0 or 1 the share is the GS's floor.
	float3 outc = float3(r, g, b);
	float fac = 0.0f;
	if ((S_flags & kAbe) != 0u) {
		const int C = S_bc == 0u ? al : (S_bc == 1u ? 0x80 : int(u_bfix));
		const int sA = S_ba == 0u ? 1 : 0, sB = S_bb == 0u ? 1 : 0, sD = S_bd == 0u ? 1 : 0;
		const int dA = S_ba == 1u ? 1 : 0, dB = S_bb == 1u ? 1 : 0;
		const bool rev = sA == 0 && sB == 1 && sD == 0;  // Cs's coefficient is -C: Cd's share minus ours
		const int3 cs = int3(r, g, b);
		if (dA == dB) {
			int3 S = (cs * ((sA - sB) * C)) >> 7;
			if (sD != 0) S += cs;
			outc = float3(rev ? -S : S);
		} else {
			outc = abs(float3(cs) * (float((sA - sB) * C + sD * 128) / 128.0f));
		}
		fac = saturate(float(C) / 128.0f);
		// (Cs - Cd) C + Cd where every pixel has C of 0x80 or more (the first pass of an alpha test
		// GEQUAL 0x80): Cs C - Cd (C - 1), the hardware subtracting Cd's share (d_over).
		if (d_over != 0u) fac = saturate(float(C - 128) / 128.0f);
		// A (Cs - Cd) C + Cd draw whose C can pass 0x80, drawn a triangle at a time after a copy of
		// the target (d_over 2): the GS's blend of the copy's Cd, Cd's share in the hardware made 0
		// (the hardware cannot subtract Cd (C / 128 - 1) and add Cd (1 - C / 128) in one state, and
		// clamps Cs C / 128 above 255 before a subtraction).
		// (d_over 3, above 1x: one copy per draw; only the pixels with C above 0x80 or Cs C / 128 above
		// 255 from the copy, the others Cs C / 128 + Cd (1 - C / 128) in the hardware's mixed state)
		if (d_over == 2u || (d_over == 3u && (C > 128 || any(outc > 255.0f)))) {
			const int3 cd = int3(dcopy.Load(int3(int2(ppos), 0)).rgb);
			int3 F = (((cs - cd) * C) >> 7) + cd;
			F = (S_flags & kColclamp) != 0u ? clamp(F, 0, 255) : (F & 255);
			outc = float3(F);
			fac = 0.0f;
		} else if (d_over == 3u) {
			fac = 1.0f - float(C) / 128.0f;
		}
		if (sA == sB && sD == 0 && dA == 1 && dB == 0) {
			// Cd C (+ Cd): no share of Cs, and C up to 255/128: the hardware takes Cd as the first
			// source's factor (DEST_COLOR) times min(C, 1), plus Cd times the rest from the second.
			outc = float3(1.0f, 1.0f, 1.0f) * (min(float(C), 128.0f) * (255.0f / 128.0f));
			fac = max(float(C) - 128.0f, 0.0f) / 128.0f;
		}
	}
	outc = clamp(outc, 0.0f, 255.0f);
	int alo = al;
	if ((S_flags & kFba) != 0u) alo |= 0x80;
	alo &= 255;
	if (S_fpsm == 2u && !((S_flags & kAbe) != 0u && S_ba == 1u && S_bb == 2u)) {
		const uint3 q = uint3(round(outc));
		const uint v = from16(to16(q.x | (q.y << 8) | (q.z << 16) | (uint(alo) << 24)));
		outc = float3(v & 255u, (v >> 8) & 255u, (v >> 16) & 255u);
		alo = int(v >> 24);
	}
	o.c0 = float4(outc / 255.0f, float(alo) / 255.0f);

#if PRIMID
	o.c0.a = fac;  // (a CT24 target: its alpha is not written; the factor rides on the first source)
	o.c1 = (d_seq << 20) | (pid & 0xfffffu);
#else
	o.c1 = float4(0.0f, 0.0f, 0.0f, fac);
#endif
#if !HWZ
	o.dep = float(z) * 2.3283064365386963e-10f;
#endif
	return o;
}

// A triangle record (backend.h TriRec) from the arena.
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
TriRec load_tri(uint at) {
	const uint4 w0 = arenaP.Load4(at), w1 = arenaP.Load4(at + 16), w2 = arenaP.Load4(at + 32), w3 = arenaP.Load4(at + 48);
	const uint4 w4 = arenaP.Load4(at + 64), w5 = arenaP.Load4(at + 80), w6 = arenaP.Load4(at + 96), w7 = arenaP.Load4(at + 112);
	TriRec T;
	T.ax = int(w0.x); T.ay = int(w0.y); T.bx = int(w0.z); T.by = int(w0.w);
	T.cx = int(w1.x); T.cy = int(w1.y); T.za = w1.z; T.zb = w1.w;
	T.zc = w2.x; T.ca = w2.y; T.cb = w2.z; T.cc = w2.w;
	T.fog = w3.x; T.ua = int(w3.y); T.va = int(w3.z); T.ub = int(w3.w);
	T.vb = int(w4.x); T.uc = int(w4.y); T.vc = int(w4.z); T.sa = asfloat(w4.w);
	T.ta = asfloat(w5.x); T.qa = asfloat(w5.y); T.sb = asfloat(w5.z); T.tb = asfloat(w5.w);
	T.qb = asfloat(w6.x); T.sc = asfloat(w6.y); T.tc = asfloat(w6.z); T.qc = asfloat(w6.w);
	T.misc = w7.x; T.flat_rgba = w7.y; T.rep = w7.z; T.pad1 = w7.w;
	return T;
}

float ch(uint c, uint k) { return float((c >> (8u * k)) & 255u); }

#if EXACT
// SoftGs's barycentric numerators exactly (backend_metal.mm tri_int, tri_float), in doubles where
// Metal has 64-bit integers: every operand below 2^24 enters through a float (exact), and every
// product and sum stays below 2^53 for triangles of the screen's size. Only the double operations
// of D3D11_FEATURE_DOUBLES are used (no division: a float estimate of the quotient, corrected).
double dbl(int v) { return (double)((float)v); }
void floordiv(double n, double d, out float q, out double r) {
	float qf = floor((float)n / (float)d);
	double rr = n - (double)qf * d;
	[loop] for (int i = 0; i < 64 && rr < 0.0; ++i) { qf -= 1.0f; rr += d; }
	[loop] for (int k = 0; k < 64 && rr >= d; ++k) { qf += 1.0f; rr -= d; }
	q = qf;
	r = rr;
}
double tri_num(int a, int b, int c, double d, double nb, double nc) { return dbl(a) * d + dbl(b - a) * nb + dbl(c - a) * nc; }
float tri_int(int a, int b, int c, double d, double nb, double nc) {
	const double n = tri_num(a, b, c, d, nb, nc);
	if (n <= 0.0) return 0.0f;
	float q;
	double r;
	floordiv(n, d, q, r);
	return q;
}
float tri_float(int a, int b, int c, double d, double nb, double nc) {
	float q;
	double r;
	floordiv(tri_num(a, b, c, d, nb, nc), d, q, r);
	return q + (float)r / (float)d;
}
int chi(uint c, uint k) { return int((c >> (8u * k)) & 255u); }
// A sprite's FST coordinate (12.4) at offset q of its extent dx, in texels; `fallback` where dx is 0.
float sprite_uv(int ua, int ub, int q, int dx, float fallback) {
	if (dx == 0) return fallback;
	double n = dbl(ua) * dbl(dx) + dbl(ub - ua) * dbl(q), d = dbl(dx);
	if (dx < 0) {
		n = -n;
		d = -d;
	}
	float qf;
	double r;
	floordiv(n, d, qf, r);
	return (qf + (float)r / (float)d) / 16.0f;
}
#endif

// backend_metal.mm shade(): at 1x SoftGs's exact barycentrics (EXACT: the device has doubles),
// above 1x (and without doubles) the float barycentrics of Metal's "fast" form.
PSOut shade(float4 ppos, TriRec T, uint pid) {
	const bool sprite = (T.misc & kSprite) != 0u;
	const float gx = ppos.x / u_scale_x - 0.5f, gy = ppos.y / u_scale_y - 0.5f;
#if EXACT
	const bool exact = !sprite && !S_fast;
	double dd = 1.0, dnb = 0.0, dnc = 0.0;
#else
	const bool exact = false;
#endif
	float flb = 0.0f, flc = 0.0f;
	if (!sprite && !exact) {
		const float qx = gx * 16.0f - float(T.ax), qy = gy * 16.0f - float(T.ay);
		const int ibx = T.bx - T.ax, iby = T.by - T.ay, icx = T.cx - T.ax, icy = T.cy - T.ay;
		// The determinant in integers where it fits (no cancellation for thin triangles).
		float fd;
		if (abs(ibx) < 32768 && abs(iby) < 32768 && abs(icx) < 32768 && abs(icy) < 32768) fd = float(ibx * icy - iby * icx);
		else fd = float(ibx) * float(icy) - float(iby) * float(icx);
		if (fd == 0.0f) fd = 1.0f;
		flb = (qx * float(icy) - qy * float(icx)) / fd;
		flc = (float(ibx) * qy - float(iby) * qx) / fd;
	}
#if EXACT
	if (exact) {
		const double qx = dbl(int(round(gx * 16.0f)) - T.ax), qy = dbl(int(round(gy * 16.0f)) - T.ay);
		const double bxb = dbl(T.bx - T.ax), byb = dbl(T.by - T.ay), cxb = dbl(T.cx - T.ax), cyb = dbl(T.cy - T.ay);
		dd = bxb * cyb - byb * cxb;
		dnb = qx * cyb - qy * cxb;
		dnc = bxb * qy - byb * qx;
		if (dd < 0.0) {
			dd = -dd;
			dnb = -dnb;
			dnc = -dnc;
		}
		if (dd == 0.0) dd = 1.0;
		flb = (float)dnb / (float)dd;
		flc = (float)dnc / (float)dd;
	}
#endif
	PixIn a;
	if ((T.misc & kColFlat) != 0u) {
		a.r = int(T.flat_rgba & 255u);
		a.g = int((T.flat_rgba >> 8) & 255u);
		a.b = int((T.flat_rgba >> 16) & 255u);
		a.al = int(T.flat_rgba >> 24);
	}
#if EXACT
	else if (exact) {
		a.r = clamp(int(tri_int(chi(T.ca, 0u), chi(T.cb, 0u), chi(T.cc, 0u), dd, dnb, dnc)), 0, 255);
		a.g = clamp(int(tri_int(chi(T.ca, 1u), chi(T.cb, 1u), chi(T.cc, 1u), dd, dnb, dnc)), 0, 255);
		a.b = clamp(int(tri_int(chi(T.ca, 2u), chi(T.cb, 2u), chi(T.cc, 2u), dd, dnb, dnc)), 0, 255);
		a.al = clamp(int(tri_int(chi(T.ca, 3u), chi(T.cb, 3u), chi(T.cc, 3u), dd, dnb, dnc)), 0, 255);
	}
#endif
	else {
		a.r = clamp(int(ch(T.ca, 0u) + (ch(T.cb, 0u) - ch(T.ca, 0u)) * flb + (ch(T.cc, 0u) - ch(T.ca, 0u)) * flc + 1e-3f), 0, 255);
		a.g = clamp(int(ch(T.ca, 1u) + (ch(T.cb, 1u) - ch(T.ca, 1u)) * flb + (ch(T.cc, 1u) - ch(T.ca, 1u)) * flc + 1e-3f), 0, 255);
		a.b = clamp(int(ch(T.ca, 2u) + (ch(T.cb, 2u) - ch(T.ca, 2u)) * flb + (ch(T.cc, 2u) - ch(T.ca, 2u)) * flc + 1e-3f), 0, 255);
		a.al = clamp(int(ch(T.ca, 3u) + (ch(T.cb, 3u) - ch(T.ca, 3u)) * flb + (ch(T.cc, 3u) - ch(T.ca, 3u)) * flc + 1e-3f), 0, 255);
	}
	if ((T.misc & kZConst) != 0u) {
		a.z = T.za;
	}
#if EXACT
	else if (exact && (T.misc & kZFloat) == 0u) {
		a.z = uint(tri_int(int(T.za), int(T.zb), int(T.zc), dd, dnb, dnc));
	}
#endif
	else {
		const float zf = float(T.za) + (float(T.zb) - float(T.za)) * flb + (float(T.zc) - float(T.za)) * flc;
		a.z = zf <= 0.0f ? 0u : (zf >= 4294967040.0f ? 0xffffffffu : uint(zf + (exact ? 0.0f : 1e-3f)));
	}
	if ((T.misc & kFogConst) != 0u) {
		a.fog = int(T.fog & 255u);
	}
#if EXACT
	else if (exact) {
		a.fog = clamp(int(tri_int(chi(T.fog, 0u), chi(T.fog, 1u), chi(T.fog, 2u), dd, dnb, dnc)), 0, 255);
	}
#endif
	else {
		const float fa = ch(T.fog, 0u), fb = ch(T.fog, 1u), fc = ch(T.fog, 2u);
		a.fog = clamp(int(fa + (fb - fa) * flb + (fc - fa) * flc + 1e-3f), 0, 255);
	}
	a.tu = 0.0f;
	a.tv = 0.0f;
	if ((S_flags & kTme) != 0u) {
		const bool fst = (S_flags & kFst) != 0u;
		if (sprite) {
			const float dx = float(T.bx - T.ax), dy = float(T.by - T.ay);
			const float tx = dx != 0.0f ? (gx * 16.0f - float(T.ax)) / dx : 0.0f;
			const float ty = dy != 0.0f ? (gy * 16.0f - float(T.ay)) / dy : 0.0f;
			if (fst) {
				a.tu = (float(T.ua) + (float(T.ub) - float(T.ua)) * tx) / 16.0f;
				a.tv = (float(T.va) + (float(T.vb) - float(T.va)) * ty) / 16.0f;
#if EXACT
				// At 1x the rational value exactly (ua + (ub - ua) * q / dx, with q the pixel's integral
				// 12.4 offset): a texel boundary that falls on a pixel is not decided by rounding.
				if (!S_fast) {
					a.tu = sprite_uv(T.ua, T.ub, int(round(gx * 16.0f)) - T.ax, T.bx - T.ax, a.tu);
					a.tv = sprite_uv(T.va, T.vb, int(round(gy * 16.0f)) - T.ay, T.by - T.ay, a.tv);
				}
#endif
			} else {
				a.tu = (T.sa + (T.sb - T.sa) * tx) * float(u_tw);
				a.tv = (T.ta + (T.tb - T.ta) * ty) * float(u_th);
			}
		}
#if EXACT
		else if (fst && exact) {
			a.tu = tri_float(T.ua, T.ub, T.uc, dd, dnb, dnc) / 16.0f;
			a.tv = tri_float(T.va, T.vb, T.vc, dd, dnb, dnc) / 16.0f;
		}
#endif
		else if (fst) {
			a.tu = (float(T.ua) + float(T.ub - T.ua) * flb + float(T.uc - T.ua) * flc) / 16.0f;
			a.tv = (float(T.va) + float(T.vb - T.va) * flb + float(T.vc - T.va) * flc) / 16.0f;
		} else {
			const float s = T.sa + (T.sb - T.sa) * flb + (T.sc - T.sa) * flc;
			const float t = T.ta + (T.tb - T.ta) * flb + (T.tc - T.ta) * flc;
			float q = T.qa + (T.qb - T.qa) * flb + (T.qc - T.qa) * flc;
			if (q == 0.0f) q = 1e-30f;
			a.tu = s / q * float(u_tw);
			a.tv = t / q * float(u_th);
		}
	}
	a.misc = T.misc;
	a.rep = T.rep;
	const float gw = max(max(fwidth(a.tu), fwidth(a.tv)), 1e-4f);
	return pixel(a, gw, ppos.xy, pid);
}

// ---- The vertex stages ----
ByteAddressBuffer arenaV : register(t0);  // (vertex stage) GpuVertex, FastVtx, the bones
struct VOut {
	float4 pos : SV_Position;
};
float4 ndc(float x, float y, float w, float h) { return float4(x / w * 2.0f - 1.0f, 1.0f - y / h * 2.0f, 0.0f, 1.0f); }
VOut vs_main(uint vid : SV_VertexID) {
	const float2 g = asfloat(arenaV.Load2((vid + d_vbase) * 8u));
	VOut o;
	o.pos = ndc(g.x, g.y, u_tgt_w, u_tgt_h);
	return o;
}
PSOut ps_main(VOut i, uint pid : SV_PrimitiveID) { return shade(i.pos, load_tri(d_tbase + pid * 128u), pid); }

// Above scale 1 the attributes interpolated by the hardware (backend_metal.mm vs_fast).
struct FastOut {
	float4 pos : SV_Position;
	noperspective float4 col : COLOR0;
	noperspective float z : TEXCOORD0;
	noperspective float fog : TEXCOORD1;
	noperspective float3 stq : TEXCOORD2;
	nointerpolation uint misc : TEXCOORD3;
	nointerpolation uint3 clampuv : TEXCOORD4;  // an FST sprite's texel rectangle (FastVtx::clamp_*)
};
FastOut vs_fast(uint vid : SV_VertexID) {
	const uint at = (vid + d_vbase) * 48u;
	const uint4 w0 = arenaV.Load4(at), w1 = arenaV.Load4(at + 16u), w2 = arenaV.Load4(at + 32u);
	FastOut o;
	o.pos = ndc(asfloat(w0.x), asfloat(w0.y), u_tgt_w, u_tgt_h);
	o.pos.z = min(max(asfloat(w0.z), 0.0f), float(u_zmax)) * 2.3283064365386963e-10f;  // (HWZ)
	const uint rgba = w1.w;
	o.col = float4(float(rgba & 255u), float((rgba >> 8) & 255u), float((rgba >> 16) & 255u), float(rgba >> 24));
	o.z = asfloat(w0.z);
	o.fog = asfloat(w0.w);
	o.stq = float3(asfloat(w1.x), asfloat(w1.y), asfloat(w1.z));
	o.misc = w2.x;
	o.clampuv = w2.yzw;
	return o;
}
PixIn fast_attrs(FastOut i) {
	PixIn a;
	const int4 c = clamp(int4(i.col + 1e-3f), 0, 255);
	a.r = c.x;
	a.g = c.y;
	a.b = c.z;
	a.al = c.w;
	a.z = i.z <= 0.0f ? 0u : (i.z >= 4294967040.0f ? 0xffffffffu : uint(i.z + 1e-3f));
	a.fog = clamp(int(i.fog + 1e-3f), 0, 255);
	if ((S_flags & kFst) != 0u) {
		a.tu = i.stq.x;
		a.tv = i.stq.y;
		if (i.clampuv.z != 0u) {
			a.tu = clamp(a.tu, float(i.clampuv.x & 0xffffu) / 16.0f, float(i.clampuv.x >> 16) / 16.0f);
			a.tv = clamp(a.tv, float(i.clampuv.y & 0xffffu) / 16.0f, float(i.clampuv.y >> 16) / 16.0f);
		}
	} else {
		const float q = i.stq.z != 0.0f ? i.stq.z : 1e-30f;
		a.tu = i.stq.x / q * float(u_tw);
		a.tv = i.stq.y / q * float(u_th);
	}
	a.misc = i.misc & 255u;
	a.rep = i.misc >> 8;
	return a;
}
PSOut ps_fast(FastOut i, uint pid : SV_PrimitiveID) {
	const PixIn a = fast_attrs(i);
	const float gw = max(max(fwidth(a.tu), fwidth(a.tv)), 1e-4f);
	return pixel(a, gw, i.pos.xy, pid);
}

// ---- The fighters' skinned triangles (backend_metal.mm vs_skin, vs_skin_fast, fs_skin) ----
struct SkV { float4 stq; float4 n[4]; float4 p[4]; uint4 bone; };
struct SkStrip { uint prog; float spec; uint power; uint first; };
StructuredBuffer<SkV> skV : register(t1);
StructuredBuffer<uint4> skT : register(t2);
StructuredBuffer<SkStrip> skS : register(t3);

// rt_native's skinning (the steps of runtime/native/src/skin_programs.cpp and of
// rt_native/skin_msl.h, the Metal text; clean-room implementation from the functional
// specification of the character programs): the influence sums, the projection and guard-band
// judgement, the diffuse, specular and environment programs. mad() at the places the
// specification fuses a multiply with an add (HLSL's float fma; the device may fuse or not).
// Palette row r (0-10) of a bone: rows 0-3 are its qwords 4-7, rows 4-7 its qwords 0-3, rows
// 8-10 its qwords 8-10 (12 qwords per bone id, from byte d_bones of the arena: arenaV, the vertex
// stage's view).
float4 nc_row(uint bone, uint r) {
	const uint q = r < 4u ? r + 4u : (r < 8u ? r - 4u : r);
	return asfloat(arenaV.Load4(d_bones + (bone * 12u + q) * 16u));
}
uint nc_count(SkV v) {
	uint n = 1u;
	[unroll] for (uint k = 1u; k < 4u; ++k)
		if (n == k && v.bone[k] != 0xffffffffu) n = k + 1u;
	return n;
}
float4 nc_position(SkV v) {
	float4 P = float4(0.0f, 0.0f, 0.0f, 0.0f);
	const uint n = nc_count(v);
	[unroll] for (uint k = 0u; k < 4u; ++k) {
		if (k >= n) break;
		const uint b = v.bone[k];
		const float4 pk = (((nc_row(b, 0u) * v.p[k].x) + (nc_row(b, 1u) * v.p[k].y)) + (nc_row(b, 2u) * v.p[k].z)) + (nc_row(b, 3u) * v.p[k].w);
		P = k == 0u ? pk : P + pk;
	}
	return P;
}
float4 nc_normal(SkV v, uint base) {
	float4 N = float4(0.0f, 0.0f, 0.0f, 0.0f);
	const uint n = nc_count(v);
	[unroll] for (uint k = 0u; k < 4u; ++k) {
		if (k >= n) break;
		const uint b = v.bone[k];
		const float4 nk = ((nc_row(b, base) * v.n[k].x) + (nc_row(b, base + 1u) * v.n[k].y)) + (nc_row(b, base + 2u) * v.n[k].z);
		N = k == 0u ? nk : N + nk;
	}
	return N;
}
// v * scale (1 or 16) truncated toward zero, saturated; NaN gives 0.
uint nc_toint(float v, float scale) {
	const float d = v * scale;
	if (isnan(d)) return 0u;
	if (d >= 2147483648.0f) return 0x7fffffffu;
	if (d <= -2147483648.0f) return 0x80000000u;
	return asuint(int(trunc(d)));
}
uint nc_judge_of(float x, float y, float zw) {
	const float gx = mad(x, c_q0.x, -1.0f), gy = mad(y, c_q0.y, -1.0f), gz = mad(zw, c_q0.z, -1.0f);
	uint j = 0u;
	if (gx > 1.0f) j |= 1u;
	if (gx < -1.0f) j |= 2u;
	if (gy > 1.0f) j |= 4u;
	if (gy < -1.0f) j |= 8u;
	if (gz > 1.0f) j |= 16u;
	if (gz < -1.0f) j |= 32u;
	return j;
}
// A vertex's guard-band judgement alone (its position).
uint nc_judge(uint vi) {
	const float4 P = nc_position(skV[vi]);
	const float q1 = 1.0f / P.w;
	return nc_judge_of(P.x * q1, P.y * q1, P.z * q1);
}
// A computed float output: any NaN as 0x7fc00000 (as the CPU form writes it on every architecture).
float nc_out(float v) { return isnan(v) ? asfloat(0x7fc00000u) : v; }
float nc_max0(float v) { return v < 0.0f ? 0.0f : v; }
float3 nc_light(float3 m) {
	return float3((((c_vf[0].x * m.x) + (c_vf[1].x * m.y)) + (c_vf[2].x * m.z)) + c_vf[3].x,
	              (((c_vf[0].y * m.x) + (c_vf[1].y * m.y)) + (c_vf[2].y * m.z)) + c_vf[3].y,
	              (((c_vf[0].z * m.x) + (c_vf[1].z * m.y)) + (c_vf[2].z * m.z)) + c_vf[3].z);
}
uint nc_colour(float3 col) {
	const float l = c_q0.w;
	const uint r = nc_toint(l < col.x ? l : col.x, 1.0f), g = nc_toint(l < col.y ? l : col.y, 1.0f), b = nc_toint(l < col.z ? l : col.z, 1.0f);
	return (r & 255u) | ((g & 255u) << 8) | ((b & 255u) << 16) | (128u << 24);
}

struct SkinVtx {
	int x, y;
	float fx, fy;
	uint z, rgba;
	float s, t, q;
};

// Vertex vi in strip si as the GS takes it: X and Y of XYZF2 with XYOFFSET taken off (and as
// floats before FTOI4), Z (24 bits), the colour, S, T and Q.
SkinVtx skin_vertex(uint vi, uint si) {
	const SkV v = skV[vi];
	const SkStrip st = skS[si];
	const uint prog = st.prog == 3u ? 2u : ((st.prog == 1u && (c_mode.x & 1u) == 0u) ? 1u : 0u);
	const float4 N = nc_normal(v, prog == 0u ? 8u : 4u);
	const float4 P = nc_position(v);
	const float q1 = 1.0f / P.w;
	const float q2 = 1.0f / (P.w - v.stq.w);
	const float x = P.x * q1, y = P.y * q1, z = P.z * q2, zw = P.z * q1;
	const uint judge = nc_judge_of(x, y, zw);
	SkinVtx o;
	o.x = int(nc_toint(x, 16.0f) & 0xffffu) - su_ofx;
	o.y = int(nc_toint(y, 16.0f) & 0xffffu) - su_ofy;
	o.fx = x * 16.0f - float(su_ofx);
	o.fy = y * 16.0f - float(su_ofy);
	o.z = (nc_toint(z, 16.0f) >> 4) & 0xffffffu;
	o.s = v.stq.x;
	o.t = v.stq.y;
	o.q = v.stq.z;
	if (prog == 2u) {
		const float len2 = mad(N.z, N.z, mad(N.x, N.x, N.y * N.y));
		const float rinv = 1.0f / sqrt(len2);
		const float4 e = c_l[3];
		const float hx = mad(N.x, rinv, e.x), hy = mad(N.y, rinv, e.y), hz = mad(N.z, rinv, e.z);
		const float sc = c_q1.z * q1;
		const float u = mad(c_env[2].x, hz, mad(c_env[1].x, hy, mad(c_env[0].x, hx, 1.0f)));
		const float w = mad(c_env[2].y, hz, mad(c_env[1].y, hy, mad(c_env[0].y, hx, 1.0f)));
		o.s = nc_out(u * sc);
		o.t = nc_out(w * sc);
		o.q = nc_out(q1);
		o.rgba = 0x80808080u;
		return o;
	}
	if (prog == 0u) {
		o.rgba = nc_colour(nc_light(float3(nc_max0(N.x), nc_max0(N.y), nc_max0(N.z))));
		return o;
	}
	const float4 D8 = c_l[0], D9 = c_l[1], D10 = c_l[2];
	const float3 nl = float3(nc_max0(((D8.x * N.x) + (D9.x * N.y)) + (D10.x * N.z)), nc_max0(((D8.y * N.x) + (D9.y * N.y)) + (D10.y * N.z)),
	                         nc_max0(((D8.z * N.x) + (D9.z * N.y)) + (D10.z * N.z)));
	o.rgba = nc_colour(nc_light(nl));
	const float xy = mad(N.x, N.x, N.y * N.y);
	const float len2 = mad(N.z, N.z, xy);
	uint h = judge;
	if (h == 0u && vi >= 1u) h |= nc_judge(vi - 1u);
	if (h == 0u && vi >= 2u) h |= nc_judge(vi - 2u);
	if (!(xy >= 0.0f) || h != 0u) return o;
	const float rinv = 1.0f / sqrt(len2);
	const float3 nn = float3(N.x * rinv, N.y * rinv, N.z * rinv);
	const float4 e = c_l[3];
	const float ne = mad(nn.z, e.z, mad(nn.x, e.x, nn.y * e.y));
	const float3 r = float3(mad(nn.x + nn.x, ne, 0.0f - e.x), mad(nn.y + nn.y, ne, 0.0f - e.y), mad(nn.z + nn.z, ne, 0.0f - e.z));
	const float rl = mad(D10.x, r.z, mad(D8.x, r.x, D9.x * r.y));
	if (mad(D8.x, nn.x, D9.x * nn.y) < 0.0f) return o;
	float s = rl * rl;
	const uint more = ((st.power & 255u) - 1u) & 65535u;
	[loop] for (uint i = 0u; i < more; ++i) s = s * s;
	float3 m = float3(nc_max0(((D8.x * nn.x) + (D9.x * nn.y)) + (D10.x * nn.z)), nc_max0(((D8.y * nn.x) + (D9.y * nn.y)) + (D10.y * nn.z)),
	                  nc_max0(((D8.z * nn.x) + (D9.z * nn.y)) + (D10.z * nn.z)));
	m.x = mad(s, st.spec, 0.0f + m.x);
	o.rgba = nc_colour(nc_light(m));
	return o;
}

bool skin_less(SkinVtx a, SkinVtx b) { return a.y != b.y ? a.y < b.y : a.x < b.x; }

struct SkinOut {
	float4 pos : SV_Position;
	nointerpolation int4 p0 : TEXCOORD0;   // ax ay bx by
	nointerpolation int2 p1 : TEXCOORD1;   // cx cy
	nointerpolation uint3 zz : TEXCOORD2;
	nointerpolation uint3 cc : TEXCOORD3;
	nointerpolation float3 sa : TEXCOORD4;  // sa ta qa
	nointerpolation float3 sb : TEXCOORD5;
	nointerpolation float3 sc : TEXCOORD6;
	nointerpolation uint3 mf : TEXCOORD7;  // misc flat_rgba rep
};
SkinOut vs_skin(uint vid : SV_VertexID) {
	const uint4 t = skT[su_first_tri + vid / 3u];
	SkinOut o;
	o.p0 = int4(0, 0, 0, 0);
	o.p1 = int2(0, 0);
	o.zz = uint3(0u, 0u, 0u);
	o.cc = uint3(0u, 0u, 0u);
	o.sa = float3(0.0f, 0.0f, 1.0f);
	o.sb = float3(0.0f, 0.0f, 1.0f);
	o.sc = float3(0.0f, 0.0f, 1.0f);
	o.mf = uint3(0u, 0u, 0u);
	o.pos = float4(-4.0f, -4.0f, 0.0f, 1.0f);
	if (su_adc != 0u && (nc_judge(t.x) | nc_judge(t.y) | nc_judge(t.z)) != 0u) return o;
	const SkinVtx w0 = skin_vertex(t.x, t.w);
	const SkinVtx w1 = skin_vertex(t.y, t.w);
	const SkinVtx w2 = skin_vertex(t.z, t.w);
	SkinVtx A = w0, Bv = w1, C = w2, k;
	if (skin_less(Bv, A)) { k = A; A = Bv; Bv = k; }
	if (skin_less(C, Bv)) { k = Bv; Bv = C; C = k; }
	if (skin_less(Bv, A)) { k = A; A = Bv; Bv = k; }
	const float area = float(Bv.x - A.x) * float(C.y - A.y) - float(Bv.y - A.y) * float(C.x - A.x);
	const int ibx = Bv.x - A.x, iby = Bv.y - A.y, icx = C.x - A.x, icy = C.y - A.y;
	const bool small = abs(ibx) < 32768 && abs(iby) < 32768 && abs(icx) < 32768 && abs(icy) < 32768;
	if (small ? (ibx * icy - iby * icx) == 0 : area == 0.0f) return o;
	o.p0 = int4(A.x, A.y + su_yoff16, Bv.x, Bv.y + su_yoff16);
	o.p1 = int2(C.x, C.y + su_yoff16);
	o.zz = uint3(A.z, Bv.z, C.z);
	o.cc = uint3(A.rgba, Bv.rgba, C.rgba);
	o.sa = float3(A.s, A.t, A.q);
	o.sb = float3(Bv.s, Bv.t, Bv.q);
	o.sc = float3(C.s, C.t, C.q);
	uint flat_rgba = w2.rgba;
	uint misc = kFogConst;
	const bool same = A.rgba == Bv.rgba && Bv.rgba == C.rgba;
	if (su_iip == 0u || same) misc |= kColFlat;
	if (su_iip != 0u && same) flat_rgba = A.rgba;
	if (A.z == Bv.z && Bv.z == C.z) misc |= kZConst;
	o.mf = uint3(misc, flat_rgba, su_rep);
	const uint kk = vid % 3u;
	SkinVtx P = w2;
	if (kk == 0u) P = w0;
	else if (kk == 1u) P = w1;
	const float px = su_quantize != 0u ? float(P.x) : P.fx, py = (su_quantize != 0u ? float(P.y) : P.fy) + float(su_yoff16);
	const float gx = (px / 16.0f + 0.5f) * su_sx, gy = (py / 16.0f + 0.5f) * su_sy;
	o.pos = ndc(gx, gy, su_w, su_h);
	return o;
}
FastOut vs_skin_fast(uint vid : SV_VertexID) {
	const uint4 t = skT[su_first_tri + vid / 3u];
	FastOut o;
	o.pos = float4(-4.0f, -4.0f, 0.0f, 1.0f);
	o.col = float4(0.0f, 0.0f, 0.0f, 0.0f);
	o.z = 0.0f;
	o.fog = 255.0f;
	o.stq = float3(0.0f, 0.0f, 1.0f);
	o.misc = su_rep << 8;
	o.clampuv = uint3(0u, 0u, 0u);
	if (su_adc != 0u && (nc_judge(t.x) | nc_judge(t.y) | nc_judge(t.z)) != 0u) return o;
	const uint kk = vid % 3u;
	const SkinVtx P = skin_vertex(kk == 0u ? t.x : (kk == 1u ? t.y : t.z), t.w);
	const uint rgba = (su_iip == 0u && kk != 2u) ? skin_vertex(t.z, t.w).rgba : P.rgba;
	const float px = P.fx, py = P.fy + float(su_yoff16);
	const float gx = px / 16.0f * su_sx, gy = py / 16.0f * su_sy;
	o.pos = ndc(gx, gy, su_w, su_h);
	o.col = float4(float(rgba & 255u), float((rgba >> 8) & 255u), float((rgba >> 16) & 255u), float(rgba >> 24));
	o.z = float(P.z);
	o.pos.z = min(float(P.z), float(u_zmax)) * 2.3283064365386963e-10f;  // (HWZ)
	o.stq = float3(P.s, P.t, P.q);
	return o;
}
PSOut ps_skin(SkinOut i, uint pid : SV_PrimitiveID) {
	TriRec T;
	T.ax = i.p0.x; T.ay = i.p0.y; T.bx = i.p0.z; T.by = i.p0.w; T.cx = i.p1.x; T.cy = i.p1.y;
	T.za = i.zz.x; T.zb = i.zz.y; T.zc = i.zz.z;
	T.ca = i.cc.x; T.cb = i.cc.y; T.cc = i.cc.z;
	T.fog = 0xffffffu;
	T.ua = 0; T.va = 0; T.ub = 0; T.vb = 0; T.uc = 0; T.vc = 0;
	T.sa = i.sa.x; T.ta = i.sa.y; T.qa = i.sa.z;
	T.sb = i.sb.x; T.tb = i.sb.y; T.qb = i.sb.z;
	T.sc = i.sc.x; T.tc = i.sc.y; T.qc = i.sc.z;
	T.misc = i.mf.x;
	T.flat_rgba = i.mf.y;
	T.rep = i.mf.z;
	T.pad1 = 0u;
	return shade(i.pos, T, pid);
}
)HLSL";

// The presenter, the stretch and the depth copies (no specialisation).
inline const char* kHlslUtil = R"HLSL(
cbuffer PU : register(b0) {
	float p_sx, p_sy, p_sw, p_sh;
	float p_dx, p_dy, p_dw, p_dh;
	float p_vw, p_vh;
	uint p_ld, p_packed;
};
Texture2D<uint4> ptex : register(t0);
struct POut {
	float4 pos : SV_Position;
	float2 uv : TEXCOORD0;
};
POut vs_present(uint vid : SV_VertexID) {
	const float2 c = float2(float(vid & 1u), float((vid >> 1) & 1u));
	const float2 d = float2(p_dx, p_dy) + c * float2(p_dw, p_dh);
	POut o;
	o.pos = float4(d.x / p_vw * 2.0f - 1.0f, 1.0f - d.y / p_vh * 2.0f, 0.0f, 1.0f);
	o.uv = c;
	return o;
}
float4 ps_present(POut i) : SV_Target0 {
	// Bilinear by hand (integer textures cannot be filtered).
	const float2 s = float2(p_sx, p_sy) + i.uv * float2(p_sw, p_sh) - 0.5f;
	const float2 f = floor(s);
	const float2 w = s - f;
	const int2 lo = int2(p_sx, p_sy), hi = int2(p_sx + p_sw, p_sy + p_sh) - 1;
	float4 acc = float4(0.0f, 0.0f, 0.0f, 0.0f);
	[unroll] for (int j = 0; j < 2; ++j)
		[unroll] for (int k = 0; k < 2; ++k) {
			const int2 q = clamp(int2(f) + int2(k, j), lo, hi);
			const float kw = (k ? w.x : 1.0f - w.x) * (j ? w.y : 1.0f - w.y);
			const uint4 t = ptex.Load(int3(q, 0));
			acc += (p_packed != 0u ? float4(float(t.r & 255u), float((t.r >> 8) & 255u), float((t.r >> 16) & 255u), 255.0f)
			                       : float4(t)) * kw;
		}
	return float4(acc.rgb / 255.0f, 1.0f);
}

// Whole-target stretches and depth copies: the source texel at (pixel centre) * k + off.
cbuffer BU : register(b1) { float b_kx, b_ky, b_ox, b_oy; };
Texture2D<uint4> bsrc : register(t1);
Texture2D<float> bdepth : register(t2);
float4 vs_full(uint vid : SV_VertexID) : SV_Position {
	const float2 c = float2(float(vid & 1u), float((vid >> 1) & 1u));
	return float4(c.x * 2.0f - 1.0f, 1.0f - c.y * 2.0f, 0.0f, 1.0f);
}
uint2 bat(float4 pos) {
	uint w, h;
	bsrc.GetDimensions(w, h);
	return uint2(min(max(pos.xy * float2(b_kx, b_ky) + float2(b_ox, b_oy), 0.0f), float2(w - 1u, h - 1u)));
}
float4 ps_stretch4(float4 pos : SV_Position) : SV_Target0 { return float4(bsrc.Load(int3(bat(pos), 0))) / 255.0f; }
// A depth texture from integer Z (an upload) or from another depth texture (a copy, a stretch).
float ps_zfrom_uint(float4 pos : SV_Position) : SV_Depth { return float(bsrc.Load(int3(bat(pos), 0)).r) * 2.3283064365386963e-10f; }
float ps_zfrom_depth(float4 pos : SV_Position) : SV_Depth {
	uint w, h;
	bdepth.GetDimensions(w, h);
	const uint2 p = uint2(min(max(pos.xy * float2(b_kx, b_ky) + float2(b_ox, b_oy), 0.0f), float2(w - 1u, h - 1u)));
	return bdepth.Load(int3(p, 0));
}
)HLSL";

// The lobby's overlay (render.h UiVertex; backend_metal.mm's fs_ui), premultiplied alpha.
inline const char* kHlslUi = R"HLSL(
cbuffer UU : register(b0) { float u_vw, u_vh, u_pad0, u_pad1; };
Texture2D<float4> uatlas : register(t0);
SamplerState usmp : register(s0);
struct UiIn {
	float2 pos : POSITION;
	float2 uv : TEXCOORD0;
	float4 p : TEXCOORD1;
	float4 col : COLOR0;
	float4 col2 : COLOR1;
	uint mode : BLENDINDICES0;
};
struct UiO {
	float4 pos : SV_Position;
	float2 uv : TEXCOORD0;
	float4 col : COLOR0;
	nointerpolation float4 p : TEXCOORD1;
	nointerpolation float4 col2 : COLOR1;
	nointerpolation uint mode : BLENDINDICES0;
};
UiO vs_ui(UiIn a) {
	UiO o;
	o.pos = float4(a.pos.x / u_vw * 2.0f - 1.0f, 1.0f - a.pos.y / u_vh * 2.0f, 0.0f, 1.0f);
	o.uv = a.uv;
	o.col = a.col;
	o.col2 = a.col2;
	o.p = a.p;
	o.mode = a.mode;
	return o;
}
float4 ps_ui(UiO i) : SV_Target0 {
	const uint m = i.mode & 0xffu;
	const float4 c = i.col, c2 = i.col2;
	if (m == 0u) {
		const float2 q = abs(i.uv) - (i.p.xy - i.p.z);
		const float d = length(max(q, 0.0f)) + min(max(q.x, q.y), 0.0f) - i.p.z;
		const float fill = saturate(0.5f - d);
		float4 o = float4(c.rgb * c.a, c.a) * fill;
		if (i.p.w > 0.0f) {
			const float band = saturate(0.5f - (abs(d + i.p.w * 0.5f) - i.p.w * 0.5f)) * c2.a;
			o = o * (1.0f - band) + float4(c2.rgb, 1.0f) * band;
		}
		return o;
	}
	if (m == 1u) {
		const float4 t = uatlas.Sample(usmp, i.uv);
		const uint ch = (i.mode >> 8) & 3u;
		const float s = ch == 0u ? t.r : (ch == 1u ? t.g : t.b);
		const float d = (s - 0.5f) * i.p.x + i.p.y;
		const float soft = 1.0f + i.p.w;
		const float a = saturate(d / soft + 0.5f) * c.a;
		const float ao = i.p.z > 0.0f ? saturate((d + i.p.z) / soft + 0.5f) * c2.a : 0.0f;
		return float4(c.rgb * a + c2.rgb * ao * (1.0f - a), a + ao * (1.0f - a));
	}
	if (m == 2u) {
		const float4 k = lerp(c, c2, smoothstep(0.0f, 1.0f, saturate(length(i.uv))));
		return float4(k.rgb * k.a, k.a);
	}
	return float4(c.rgb * c.a, c.a);
}
)HLSL";

}  // namespace rt::render::d3d11
