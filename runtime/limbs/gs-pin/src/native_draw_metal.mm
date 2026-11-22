// SPDX-License-Identifier: GPL-3.0-or-later
//
// Reference build only: TTT's fighters drawn into the pin's Metal targets on the GS thread
// (native_draw.h). Every marker write of the stream (rt::native::kMarkerReg, local ARMSX2 patch
// 0005 GSState::SetExternalDraw) draws one run of a queued batch with the pin's current GS state:
//
//   1. the pin has drawn what was pending (the patch flushes before calling us);
//   2. frame and Z targets: the pin's texture cache targets at FRAME/ZBUF of the run's context
//      (GetExactTarget: the stage drew into both just before);
//   3. the texture: GSTextureCache::LookupSource with the run's TEX0, TEXA and CLAMP, after the
//      stream's own TEX0 writes loaded the CLUT, so replacement and upscaled textures apply;
//   4. the pass: BeginRenderPass on the pin's device (the pin's current render encoder when the
//      targets are the same), our pipeline, the skinning vertex shader (or pre-skinned vertices),
//      the GS pixel pipeline in the fragment shader with programmable blending (the destination
//      read as [[color(0)]]); depth in the pin's encoding (Z * 2^-32 in Depth32Float, written
//      from the fragment as the pin does on Apple GPUs);
//   5. the pin's cached encoder state forgotten (its next draw binds everything again), the
//      targets marked as drawn and the overlapping sources invalidated, as GSRendererHW::Draw does.
//
// Positions follow GSRendererHW::DetermineVSConfig: GS 12.4 coordinates, XYOFFSET and the
// half-pixel offset in the vertex scale and offset; at a target scale above 1 the X and Y the
// skinning computes are kept as floats instead of FTOI4's 1/16 steps. Manual reference counting
// (the pin's MRCOwned), like the pin's own Metal files.
//
// The stage on the GPU (native_draw_stage, gs_hw.h StageGpuBatch): a VU1 mesh's
// static form (rt_native/stage_gpu.h) is uploaded once; at the mesh's marker the output VU1 held
// from before goes to the pin's PATH1 parser, one compute pass runs every record with the call's
// VU1 registers (rt_native's stage_vertex.inc on rc_vu1_gpu.h: one kernel per mode index, one thread
// per vertex) into an output ring, and each run of the mesh hands its state writes to the pin and
// is drawn with the steps above from the packet qwords the kernel wrote (vs_stage: ST with Q,
// RGBAQ, XYZF2 with its ADC bit deciding the triangle, as the GS's vertex kick does).
#include "PrecompiledHeader.h"

#include "GS/GS.h"
#include "GS/GSState.h"
#include "GS/Renderers/HW/GSRendererHW.h"
#include "GS/Renderers/HW/GSTextureCache.h"
#include "GS/Renderers/Metal/GSDeviceMTL.h"
#include "GS/Renderers/Metal/GSTextureMTL.h"

#include "rt_native/chars_gpu.h"
#include "rt_native/stage_gpu.h"
#include "rt_native/skin_msl.h"

#include "native_draw.h"
#include "stage_kernel_src.h"  // (generated: rc_vu1_gpu.h and stage_vertex.inc as text)
#include "gs_hw_backend.h"

#import <Metal/Metal.h>

#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

namespace {

const char* kShader = R"MSL(
#include <metal_stdlib>
using namespace metal;

struct CpuVertex { float2 xy; uint z; uint rgba; float s; float t; float q; uint drop; };
struct VU {
	float2 scale;   // NDC per 12.4 unit
	float2 offset;  // XYOFFSET and the half-pixel offset, in NDC
	uint quantize;  // FTOI4: X and Y in 1/16 steps
	uint max_depth;
	uint adc;       // ADC word with bit 15: drop triangles with a vertex outside the guard band
	uint iip;       // PRIM.IIP (vs_stage: 0 takes the colour of the triangle's last vertex)
};
struct VOut {
	float4 pos [[position]];
	float4 stq [[center_no_perspective]];
	float4 col [[center_no_perspective]];
	float fog [[center_no_perspective]];  // XYZF2's F (255: no fog)
};

static float4 place(float X, float Y, uint zi, constant VU& u) {
	float4 o;
	o.xy = (float2(X, Y) - float2(0.05f)) * float2(u.scale.x, -u.scale.y) - float2(u.offset.x, -u.offset.y);
	o.z = float(min(zi, u.max_depth)) * 0x1p-32;
	if ((u.quantize & 2u) != 0u) o.z += 0x1p-32;  // the pin's BROKEN_SHADER_DEPTH bias (the stage)
	o.w = 1.0f;
	return o;
}

// A fighter's triangle corner skinned here (rt_native/skin_msl.h, prepended to this source): the
// triangle is dropped when the ADC word has bit 15 and a vertex of it lies outside the guard band
// (the GS's ADC from the last three judgements); X and Y in 1/16 steps (FTOI4) at scale 1, as
// floats above it; Z as XYZF2 holds it; no fog.
vertex VOut vs_gpu(uint vid [[vertex_id]], const device NcVertex* V [[buffer(0)]], const device uint4* T [[buffer(1)]],
                   const device NcStrip* S [[buffer(2)]], const device float4* B [[buffer(3)]],
                   constant NcPass& c [[buffer(4)]], constant VU& u [[buffer(5)]]) {
	const uint4 t = T[vid / 3u];
	const uint k = vid % 3u;
	VOut o;
	o.fog = 255.0f;
	if (u.adc != 0u && (nc_judge(V[t.x], B, c) | nc_judge(V[t.y], B, c) | nc_judge(V[t.z], B, c)) != 0u) {
		o.pos = float4(-4.0f, -4.0f, 0.0f, 1.0f);
		o.stq = float4(0.0f);
		o.col = float4(0.0f);
		return o;
	}
	const NcSkin w = nc_skin(V, k == 0u ? t.x : k == 1u ? t.y : t.z, S[t.w], B, c);
	const bool q16 = (u.quantize & 1u) != 0u;
	o.pos = place(q16 ? float(w.xi & 0xffffu) : w.x, q16 ? float(w.yi & 0xffffu) : w.y, (w.zi >> 4) & 0xffffffu, u);
	o.stq = float4(w.s, w.t, w.q, 0.0f);
	o.col = float4(float(w.rgba & 255u), float((w.rgba >> 8) & 255u), float((w.rgba >> 16) & 255u), float(w.rgba >> 24));
	return o;
}

vertex VOut vs_cpu(uint vid [[vertex_id]], const device CpuVertex* C [[buffer(0)]], constant VU& u [[buffer(5)]]) {
	const CpuVertex v = C[vid];
	VOut o;
	o.fog = 255.0f;
	if (v.drop != 0u) {
		o.pos = float4(-4.0f, -4.0f, 0.0f, 1.0f);
		o.stq = float4(0.0f);
		o.col = float4(0.0f);
		return o;
	}
	o.pos = place(v.xy.x, v.xy.y, v.z, u);
	o.stq = float4(v.s, v.t, v.q, 0.0f);
	o.col = float4(float(v.rgba & 255u), float((v.rgba >> 8) & 255u), float((v.rgba >> 16) & 255u), float(v.rgba >> 24));
	return o;
}

// The stage (the stage on the GPU): the packet qwords stage_k wrote, read as the GS reads PACKED ST,
// RGBAQ and XYZF2: S, T, Q as floats; R, G, B, A the low bytes; X, Y 12.4 in the low halves, Z bits
// 4-27 of word 2, F bits 4-11 and ADC bit 15 of word 3. A triangle is drawn when its last
// vertex's ADC is clear (the GS's vertex kick); IIP 0 takes the last vertex's colour.
vertex VOut vs_stage(uint vid [[vertex_id]], const device uint4* O [[buffer(0)]], const device uint4* T [[buffer(1)]],
                     constant VU& u [[buffer(5)]]) {
	const uint4 t = T[vid / 3u];
	const uint c = vid % 3u;
	const uint q = c == 0u ? t.x : c == 1u ? t.y : t.z;
	VOut o;
	o.fog = 255.0f;
	if (((O[t.z + 2u].w >> 15) & 1u) != 0u) {
		o.pos = float4(-4.0f, -4.0f, 0.0f, 1.0f);
		o.stq = float4(0.0f);
		o.col = float4(0.0f);
		return o;
	}
	const uint4 st = O[q], xyz = O[q + 2u];
	const uint4 cl = u.iip != 0u ? O[q + 1u] : O[t.z + 1u];
	o.pos = place(float(xyz.x & 0xffffu), float(xyz.y & 0xffffu), (xyz.z >> 4) & 0xffffffu, u);
	o.stq = float4(as_type<float>(st.x), as_type<float>(st.y), as_type<float>(st.z), 0.0f);
	o.col = float4(float(cl.x & 255u), float(cl.y & 255u), float(cl.z & 255u), float(cl.w & 255u));
	o.fog = float((xyz.w >> 4) & 0xffu);
	return o;
}

struct FU {
	uint tw, th, wms, wmt, minu, maxu, minv, maxv;
	int rx, ry;
	uint rw, rh;  // the source texture covers GS texels [rx, rx + rw) x [ry, ry + rh)
	uint tme, tfx, tcc, bilinear, exact;
	uint abe, ate, atst, aref, amode, a, b, c, d, fix, fbmsk, colclamp, fba, ct24;
	uint fge, fogcol, pad;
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
	default: return x;  // REGION_REPEAT with a resized texture: approximated
	}
}
static int4 texel(texture2d<float> t, constant FU& u, int x, int y) {
	const int xx = wrapi(x, u.wms, u.minu, u.maxu, u.tw) - u.rx, yy = wrapi(y, u.wmt, u.minv, u.maxv, u.th) - u.ry;
	const uint2 p = uint2(clamp(xx, 0, int(u.rw) - 1), clamp(yy, 0, int(u.rh) - 1));
	return int4(round(t.read(p) * 255.0f));
}

static FOut shade(VOut in, float4 dst, constant FU& u, texture2d<float> tex, sampler smp) {
	FOut out;
	// The stage (pad bit 0) stores depth as the pin's own draws do on Apple GPUs: the vertex
	// shader's bias taken off again (bit 1), floored only where the pin quantizes (bit 2).
	if ((u.pad & 1u) != 0u) {
		float z = in.pos.z;
		if ((u.pad & 2u) != 0u) z -= 0x1p-32;
		if ((u.pad & 4u) != 0u) z = floor(z * 0x1p32) * 0x1p-32;
		out.depth = z;
	} else {
		out.depth = floor(in.pos.z * 0x1p32) * 0x1p-32;
	}
	int4 f = int4(floor(in.col));
	int4 c = f;
	if (u.tme != 0u) {
		const float q = in.stq.z;
		float uu = in.stq.x / q * float(u.tw), vv = in.stq.y / q * float(u.th);
		int4 t;
		if (u.exact == 0u) {
			const float2 g = float2(wrapf(uu, u.wms, u.minu, u.maxu, u.tw), wrapf(vv, u.wmt, u.minv, u.maxv, u.th));
			t = int4(round(tex.sample(smp, (g - float2(u.rx, u.ry)) / float2(u.rw, u.rh)) * 255.0f));
		} else if ((u.pad & 32u) != 0u) {
			// The stage with a whole texture and REPEAT or CLAMP: the hardware's bilinear filter
			// (one sample instead of four reads), truncated as the pin's sample_color does.
			t = int4(floor(tex.sample(smp, (float2(uu, vv) - float2(u.rx, u.ry)) / float2(u.rw, u.rh)) * 255.0f + 0.05f));
		} else if (u.bilinear != 0u) {
			uu -= 0.5f;
			vv -= 0.5f;
			const int x0 = int(floor(uu)), y0 = int(floor(vv));
			const float fx = uu - float(x0), fy = vv - float(y0);
			const float4 a = float4(texel(tex, u, x0, y0)), b = float4(texel(tex, u, x0 + 1, y0));
			const float4 cc = float4(texel(tex, u, x0, y0 + 1)), d = float4(texel(tex, u, x0 + 1, y0 + 1));
			// The stage (pad bit 4) truncates as the pin's sample_color does (trunc(t + 0.05)).
			t = int4(floor(mix(mix(a, b, fx), mix(cc, d, fx), fy) + ((u.pad & 16u) != 0u ? 0.05f : 0.5f)));
		} else {
			t = texel(tex, u, int(floor(uu)), int(floor(vv)));
		}
		// The pin's tfx(): the interpolated colour unrounded, trunc(C * T / 128) (tfx.metal), so the
		// native pixels round as the emulated path's on this renderer.
		const float4 fc = in.col;
		const int4 ft = int4(min(trunc(fc * float4(t) / 128.0f), float4(255.0f)));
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
	if (u.fge != 0u) {
		// The pin's fog() (tfx.metal): trunc(mix(FOGCOL, C, F / 256)).
		const float3 fc = float3(float(u.fogcol & 255u), float((u.fogcol >> 8) & 255u), float((u.fogcol >> 16) & 255u));
		c.rgb = int3(trunc(mix(fc, float3(c.rgb), in.fog / 256.0f)));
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
	if ((u.pad & 64u) != 0u) {
		// The stage's (Cs - Cd) * As + Cd into a CT24 frame as the pin draws it: the hardware
		// blend with As / 128 (at most 1) as the source factor; the alpha channel is not written.
		out.c = float4(float3(clamp(c.rgb, 0, 255)) / 255.0f, float(min(c.a, 128)) / 128.0f);
		return out;
	}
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

fragment FOut fs(VOut in [[stage_in]], float4 dst [[color(0)]], constant FU& u [[buffer(0)]],
                 texture2d<float> tex [[texture(0)]], sampler smp [[sampler(0)]]) {
	return shade(in, dst, u, tex, smp);
}
// Without a Z target (TEST.ZTE 0): no depth output.
fragment float4 fs_nz(VOut in [[stage_in]], float4 dst [[color(0)]], constant FU& u [[buffer(0)]],
                      texture2d<float> tex [[texture(0)]], sampler smp [[sampler(0)]]) {
	return shade(in, dst, u, tex, smp).c;
}
// The stage: its depth is never above the interpolated one (the bias taken off), so it promises
// [[depth(less)]] as the pin's shaders do and keeps early depth rejection; without blending or
// FBMSK it does not read the destination either (fs_stage_nd), so hidden fragments are removed.
struct FOutL {
	float4 c [[color(0)]];
	float depth [[depth(less)]];
};
fragment FOutL fs_stage(VOut in [[stage_in]], float4 dst [[color(0)]], constant FU& u [[buffer(0)]],
                        texture2d<float> tex [[texture(0)]], sampler smp [[sampler(0)]]) {
	const FOut o = shade(in, dst, u, tex, smp);
	FOutL r;
	r.c = o.c;
	r.depth = o.depth;
	return r;
}
fragment FOutL fs_stage_nd(VOut in [[stage_in]], constant FU& u [[buffer(0)]], texture2d<float> tex [[texture(0)]],
                           sampler smp [[sampler(0)]]) {
	const FOut o = shade(in, float4(0.0f), u, tex, smp);
	FOutL r;
	r.c = o.c;
	r.depth = o.depth;
	return r;
}
fragment float4 fs_stage_nz_nd(VOut in [[stage_in]], constant FU& u [[buffer(0)]], texture2d<float> tex [[texture(0)]],
                               sampler smp [[sampler(0)]]) {
	return shade(in, float4(0.0f), u, tex, smp).c;
}

// The stage's common states, specialised as the pin specialises its own shaders (function
// constants instead of run-time branches, so the shader stays small): no destination read (no
// blending, or the standard equation as a hardware blend into a CT24 frame), no FBMSK. The same
// arithmetic as shade().
constant uint FC_TFX [[function_constant(0)]];
constant bool FC_TCC [[function_constant(1)]];
constant bool FC_FGE [[function_constant(2)]];
constant bool FC_ATE [[function_constant(3)]];
constant bool FC_BLEND [[function_constant(4)]];
constant uint FC_FILTER [[function_constant(5)]];  // 0 hardware bilinear, 1 bilinear by texels, 2 nearest, 3 a resized source
constant bool FC_TME [[function_constant(6)]];
constant bool FC_DEPTH [[function_constant(7)]];
constant bool FC_DST [[function_constant(8)]];  // fs_stage_fast_dst: the GS blend, FBMSK, COLCLAMP on the destination
struct FOutS {
	float4 c [[color(0)]];
	float depth [[depth(less), function_constant(FC_DEPTH)]];
};
static FOutS stage_body(VOut in, float4 dst, constant FU& u, texture2d<float> tex, sampler smp) {
	FOutS out;
	if (FC_DEPTH) out.depth = (u.pad & 2u) != 0u ? in.pos.z - 0x1p-32 : in.pos.z;
	const int4 f = int4(floor(in.col));
	int4 c = f;
	if (FC_TME) {
		const float q = in.stq.z;
		float uu = in.stq.x / q * float(u.tw), vv = in.stq.y / q * float(u.th);
		int4 t;
		if (FC_FILTER == 0u) {
			t = int4(floor(tex.sample(smp, (float2(uu, vv) - float2(u.rx, u.ry)) / float2(u.rw, u.rh)) * 255.0f + 0.05f));
		} else if (FC_FILTER == 1u) {
			uu -= 0.5f;
			vv -= 0.5f;
			const int x0 = int(floor(uu)), y0 = int(floor(vv));
			const float fx = uu - float(x0), fy = vv - float(y0);
			const float4 a = float4(texel(tex, u, x0, y0)), b = float4(texel(tex, u, x0 + 1, y0));
			const float4 cc = float4(texel(tex, u, x0, y0 + 1)), d = float4(texel(tex, u, x0 + 1, y0 + 1));
			t = int4(floor(mix(mix(a, b, fx), mix(cc, d, fx), fy) + 0.05f));
		} else if (FC_FILTER == 2u) {
			t = texel(tex, u, int(floor(uu)), int(floor(vv)));
		} else {
			const float2 g = float2(wrapf(uu, u.wms, u.minu, u.maxu, u.tw), wrapf(vv, u.wmt, u.minv, u.maxv, u.th));
			t = int4(round(tex.sample(smp, (g - float2(u.rx, u.ry)) / float2(u.rw, u.rh)) * 255.0f));
		}
		const int4 ft = int4(min(trunc(in.col * float4(t) / 128.0f), float4(255.0f)));
		if (FC_TFX == 0u) {
			c.rgb = ft.rgb;
			c.a = FC_TCC ? ft.a : f.a;
		} else if (FC_TFX == 1u) {
			c.rgb = t.rgb;
			c.a = FC_TCC ? t.a : f.a;
		} else if (FC_TFX == 2u) {
			c.rgb = min(ft.rgb + f.a, int3(255));
			c.a = FC_TCC ? min(t.a + f.a, 255) : f.a;
		} else {
			c.rgb = min(ft.rgb + f.a, int3(255));
			c.a = FC_TCC ? t.a : f.a;
		}
	}
	if (FC_FGE) {
		const float3 fc = float3(float(u.fogcol & 255u), float((u.fogcol >> 8) & 255u), float((u.fogcol >> 16) & 255u));
		c.rgb = int3(trunc(mix(fc, float3(c.rgb), in.fog / 256.0f)));
	}
	if (FC_ATE) {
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
	if (FC_DST) {
		// As shade(): the GS's blend (floored), COLCLAMP, FBA, FBMSK.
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
	const float3 rgb = float3(clamp(c.rgb, 0, 255)) / 255.0f;
	out.c = FC_BLEND ? float4(rgb, float(min(c.a, 128)) / 128.0f) : float4(rgb, float((c.a | (u.fba != 0u ? 0x80 : 0)) & 255) / 255.0f);
	return out;
}
fragment FOutS fs_stage_fast(VOut in [[stage_in]], constant FU& u [[buffer(0)]], texture2d<float> tex [[texture(0)]],
                             sampler smp [[sampler(0)]]) {
	return stage_body(in, float4(0.0f), u, tex, smp);
}
fragment FOutS fs_stage_fast_dst(VOut in [[stage_in]], float4 dst [[color(0)]], constant FU& u [[buffer(0)]],
                                 texture2d<float> tex [[texture(0)]], sampler smp [[sampler(0)]]) {
	return stage_body(in, dst, u, tex, smp);
}
)MSL";

struct VU {
	float scale[2];
	float offset[2];
	uint32_t quantize, max_depth, adc, iip;
};
static_assert(sizeof(VU) == 32, "the shader's VU");

struct FU {
	uint32_t tw, th, wms, wmt, minu, maxu, minv, maxv;
	int32_t rx, ry;
	uint32_t rw, rh;
	uint32_t tme, tfx, tcc, bilinear, exact;
	uint32_t abe, ate, atst, aref, amode, a, b, c, d, fix, fbmsk, colclamp, fba, ct24;
	uint32_t fge, fogcol, pad;
};

// The stage kernels (one MTLLibrary per mode index: SP_ONLY_MODE selects the mode the kernel
// computes; rt_native/src/stage_vertex.inc). A record reads its start's image (words 0-1047,
// qwords 0-261) from IN and writes its output (from word 1048, qword 262: TOP + 262) into its
// start's packet in OUT. Arithmetic: rc_vu1_gpu.h's Tier C forms (RC_GPU_FAST: rounded to
// nearest by the GPU).
const char* kStageKernelHead = R"MSL(
typedef uint sp_u32;
#define SPF static inline
#define SP_ARGS constant uint* sp_rg, const device uint* sp_in, device uint* sp_out
#define SP_PASS sp_rg, sp_in, sp_out
#define SP_RG(i) sp_rg[(i)]
#define SP_LD(w) ((w) < 1048u ? sp_in[(w)] : 0u)
#define SP_ST(w, v) do { if ((w) >= 1048u) sp_out[(w) - 1048u] = (v); } while (0)
#define SP_CLZ(x) clz(x)
SPF uint sp_mul(uint a, uint b) { return rc_g_mul(rc_g_clamp1(a), rc_g_clamp1(b)); }
SPF uint sp_add(uint a, uint b) { return rc_g_add_guarded(rc_g_clamp1(a), rc_g_clamp1(b), 0u); }
SPF uint sp_sub(uint a, uint b) { return rc_g_add_guarded(rc_g_clamp1(a), rc_g_clamp1(b), 1u); }
SPF uint sp_div(uint a, uint b)
{
	a = rc_g_clamp1(a);
	b = rc_g_clamp1(b);
	if ((b & 0x7F800000u) == 0u) return ((a ^ b) & 0x80000000u) | 0x7F7FFFFFu;
	return rc_g_div(a, b);
}
SPF uint sp_erleng(uint x, uint y, uint z)
{
	const uint cx = rc_g_clamp1(x), cy = rc_g_clamp1(y), cz = rc_g_clamp1(z);
	return rc_g_rcp(rc_g_sqrt(rc_g_add(rc_g_add(rc_g_mul(cx, cx), rc_g_mul(cy, cy)), rc_g_mul(cz, cz))));
}
SPF uint sp_eatan(uint sel, uint x, uint y, uint z, uint w, uint f)
{
	const uint b = sel == 0x74u ? y : z;
	return rc_g_efu_atan(rc_g_efu_div(rc_g_add(b, x ^ 0x80000000u), rc_g_add(x, b)));
}
)MSL";
const char* kStageKernelMain = R"MSL(
struct StageItem { uint in_w, out_w, vi56, k; };
// One thread per vertex (rt_native/stage_gpu.h StageItem): the call's registers, the record's
// image; only vertex k's three qwords (and for vertex 0 the record's header) are stored, into
// the start's packet in OUT. err[0] counts threads whose record has another mode than this
// kernel's.
kernel void stage_k(const device uint* IN [[buffer(0)]], device uint* OUT [[buffer(1)]], const device StageItem* R [[buffer(2)]],
                    constant uint* regs [[buffer(3)]], constant uint& n [[buffer(4)]],
                    device atomic_uint* err [[buffer(5)]], uint id [[thread_position_in_grid]]) {
	if (id >= n) return;
	const StageItem r = R[id];
	const uint res = sp_stage_record(regs, IN + r.in_w, OUT + r.out_w, r.vi56 & 0xffffu, r.vi56 >> 16, r.k);
	if (res == 2u) atomic_fetch_add_explicit(err, 1u, memory_order_relaxed);
}
)MSL";

double ms_since(std::chrono::steady_clock::time_point t0) {
	return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

}  // namespace

namespace rt::gs {

class NativeDraw {
public:
	~NativeDraw() {
		if (stage_compiler_.joinable()) stage_compiler_.join();
	}
	void push(std::unique_ptr<NativeBatch> b) {
		std::lock_guard<std::mutex> l(m_);
		q_.push_back(std::move(b));
	}
	NativeStats stats() {
		std::lock_guard<std::mutex> l(m_);
		return st_;
	}
	void marker(GSState* gs, u64 value);
	void set_skip(bool on) { skip_ = on; }
	// The stage on the GPU.
	void stage_prepare();
	bool stage_ready() const { return stage_ready_.load(std::memory_order_acquire); }
	void stage_compute(const std::vector<std::pair<u32, std::shared_ptr<const StageGpuBatch>>>& batches, StageStats* st);
	void stage(GSState* gs, u32 seq, const std::shared_ptr<const StageGpuBatch>& b, StageStats* st);

private:
	struct Model {
		std::shared_ptr<const rt::native::GpuList> keep;
		MRCOwned<id<MTLBuffer>> verts, tris, strips;
		u64 last_use = 0;
	};
	// What a draw reads (draw()): the vertex function, its buffers 0-3 (and bytes at index 4), the
	// vertices, the ADC switch of vs_gpu.
	enum Kind : u32 { kCharsGpu = 0, kCharsCpu = 1, kStage = 2 };
	struct DrawSrc {
		Kind kind = kCharsGpu;
		id<MTLBuffer> buf[4] = {nil, nil, nil, nil};
		NSUInteger off[4] = {0, 0, 0, 0};
		const void* bytes4 = nullptr;
		size_t bytes4_len = 0;
		u32 first = 0, count = 0;  // vertices (3 per triangle)
		u32 adc = 0;
		u32 seq = 0, run = 0;      // (debugging output)
		bool va_valid = false;     // The stage: the run's vertex alpha lies in [va_min, va_max]
		u32 va_min = 0, va_max = 255;
		const std::vector<u32>* strips = nullptr;  // The stage: the first vertex of each strip of the run
	};
	// One run drawn with the GS state the stream left (steps 2-5 of the file's comment): false
	// when nothing could be drawn (no target or pipeline), counted in d.
	bool draw(GSState* gs, GSDeviceMTL* dev, const DrawSrc& src, NativeStats& d);
	void after_draw(GSState* gs, GSTextureCache::Target* rt, GSTextureCache::Target* ds, const GSVector4i& drawn,
	                const GIFRegFRAME& FRAME, const GIFRegZBUF& ZBUF);
	void flush_deferred(GSState* gs);
	// The stage defers the targets' bookkeeping to the end of the mesh (or a change of targets).
	bool defer_ = false;
	struct {
		bool on = false, zds = false;
		u64 frame = 0, zbuf = 0;
		GSVector4i rect;
	} deferred_;
	bool setup(GSDeviceMTL* dev);
	Model* model(GSDeviceMTL* dev, const std::shared_ptr<const rt::native::GpuList>& list);
	// nd: the stage without a destination read (no blending, no FBMSK).
	id<MTLRenderPipelineState> pipeline(GSDeviceMTL* dev, Kind kind, MTLPixelFormat color, bool depth, MTLColorWriteMask mask,
	                                    bool nd = false, bool hwblend = false);
	id<MTLDepthStencilState> depth_state(GSDeviceMTL* dev, u32 ztst, bool write);
	// fs_stage_fast specialised for one state (cached).
	id<MTLRenderPipelineState> stage_pipeline(GSDeviceMTL* dev, MTLPixelFormat color, bool depth, MTLColorWriteMask mask, bool tme,
	                                          u32 tfx, bool tcc, bool fge, bool ate, bool blend, u32 filter, bool dst);

	// The stage on the GPU: the meshes' static buffers, the kernels, the output ring.
	struct StageModel {
		std::shared_ptr<const rt::native::StageGpuMesh> keep;
		MRCOwned<id<MTLBuffer>> in, recs, tris;
		u32 rec_first[rt::native::kStageLoops] = {};
		u64 last_use = 0;
	};
	StageModel* stage_model(GSDeviceMTL* dev, const std::shared_ptr<const rt::native::StageGpuMesh>& m, StageStats* st);
	// `bytes` of the output ring for a batch drawn in the pin's draw `draw` (false: none; a buffer
	// of its own then, kept until that draw is done).
	struct RingUse;
	RingUse* ring_alloc(GSDeviceMTL* dev, size_t bytes, id<MTLBuffer>* buf, size_t* off, StageStats* st);
	// Batches whose records ran (stage_compute) and are not drawn yet.
	struct Computed {
		std::shared_ptr<const StageGpuBatch> keep;
		u32 seq = 0;
		id<MTLBuffer> buf = nil;
		size_t off = 0;
		RingUse* use = nullptr;
	};
	std::unordered_map<const StageGpuBatch*, Computed> computed_;
	std::atomic<u64> compute_gpu_us_{0};  // the compute passes' GPU time (their command buffers)
	std::vector<u32> strip_starts_;      // (stage(): the current run's strips)
	std::atomic<bool> stage_ready_{false};
	std::atomic<bool> stage_started_{false};
	std::thread stage_compiler_;
	MRCOwned<id<MTLComputePipelineState>> stage_pso_[rt::native::kStageLoops];
	std::unordered_map<const rt::native::StageGpuMesh*, StageModel> stage_models_;
	MRCOwned<id<MTLBuffer>> ring_, err_;
	size_t ring_size_ = 0, ring_head_ = 0;
	struct RingUse {
		size_t start = ~size_t(0);  // in the ring (~0: a buffer of its own)
		u64 draw = ~u64(0);         // the pin's draw (command buffer) that reads it (~0: not drawn yet)
		MRCOwned<id<MTLBuffer>> own;
	};
	std::deque<RingUse> ring_uses_;
	u64 stage_uses_ = 0;

	std::mutex m_;
	std::deque<std::unique_ptr<NativeBatch>> q_;
	NativeStats st_;  // under m_ when read; written on the GS thread

	// GS thread only.
	std::unique_ptr<NativeBatch> cur_;
	id<MTLBuffer> cur_buf_ = nil;  // the batch's bones or vertices in the pin's upload ring
	MRCOwned<id<MTLBuffer>> cur_own_;  // the same without unified memory (a buffer of its own)
	size_t cur_off_ = 0;
	u64 cur_draw_ = 0;             // GSDeviceMTL::m_current_draw when cur_buf_ was allocated
	id<MTLDevice> mdev_ = nil;
	MRCOwned<id<MTLLibrary>> lib_;
	MRCOwned<id<MTLFunction>> vs_gpu_, vs_cpu_, vs_stage_, fs_, fs_nz_, fs_stage_, fs_stage_nd_, fs_stage_nz_nd_;
	std::map<u64, MRCOwned<id<MTLRenderPipelineState>>> pso_;
	MRCOwned<id<MTLDepthStencilState>> dss_[8];
	MRCOwned<id<MTLSamplerState>> smp_[2], smp_wrap_[4];
	std::unordered_map<const rt::native::GpuList*, Model> models_;
	u64 uses_ = 0;
	bool failed_ = false;
	bool skip_ = false;  // (GS thread) set_skip
};

bool NativeDraw::setup(GSDeviceMTL* dev) {
	if (lib_) return true;
	if (failed_) return false;
	mdev_ = dev->m_dev.dev;
	MTLCompileOptions* opt = [[[MTLCompileOptions alloc] init] autorelease];
	opt.fastMathEnabled = NO;  // IEEE division and square root, as the CPU ports
	NSError* err = nil;
	id<MTLLibrary> lib = [mdev_ newLibraryWithSource:[NSString stringWithUTF8String:(std::string(rt::native::kSkinMsl) + kShader).c_str()] options:opt error:&err];
	if (!lib) {
		std::fprintf(stderr, "rt_gs_hw: native shader: %s\n", err ? [[err localizedDescription] UTF8String] : "?");
		failed_ = true;
		return false;
	}
	lib_ = MRCTransfer(lib);
	vs_gpu_ = MRCTransfer([lib newFunctionWithName:@"vs_gpu"]);
	vs_cpu_ = MRCTransfer([lib newFunctionWithName:@"vs_cpu"]);
	vs_stage_ = MRCTransfer([lib newFunctionWithName:@"vs_stage"]);
	fs_ = MRCTransfer([lib newFunctionWithName:@"fs"]);
	fs_nz_ = MRCTransfer([lib newFunctionWithName:@"fs_nz"]);
	fs_stage_ = MRCTransfer([lib newFunctionWithName:@"fs_stage"]);
	fs_stage_nd_ = MRCTransfer([lib newFunctionWithName:@"fs_stage_nd"]);
	fs_stage_nz_nd_ = MRCTransfer([lib newFunctionWithName:@"fs_stage_nz_nd"]);
	for (int i = 0; i < 2; ++i) {
		MTLSamplerDescriptor* sd = [[MTLSamplerDescriptor new] autorelease];
		sd.minFilter = sd.magFilter = i ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
		sd.sAddressMode = sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
		smp_[i] = MRCTransfer([mdev_ newSamplerStateWithDescriptor:sd]);
	}
	// The stage's hardware-filtered sampling: S and T each REPEAT (0) or CLAMP (1).
	for (int i = 0; i < 4; ++i) {
		MTLSamplerDescriptor* sd = [[MTLSamplerDescriptor new] autorelease];
		sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterLinear;
		sd.sAddressMode = (i & 1) ? MTLSamplerAddressModeClampToEdge : MTLSamplerAddressModeRepeat;
		sd.tAddressMode = (i & 2) ? MTLSamplerAddressModeClampToEdge : MTLSamplerAddressModeRepeat;
		smp_wrap_[i] = MRCTransfer([mdev_ newSamplerStateWithDescriptor:sd]);
	}
	return true;
}

id<MTLRenderPipelineState> NativeDraw::pipeline(GSDeviceMTL* dev, Kind kind, MTLPixelFormat color, bool depth,
                                                MTLColorWriteMask mask, bool nd, bool hwblend) {
	const u64 key = u64(kind) | u64(depth) << 2 | u64(mask) << 3 | u64(nd) << 7 | u64(hwblend) << 30 | u64(color) << 8;
	auto it = pso_.find(key);
	if (it != pso_.end()) return it->second;
	MTLRenderPipelineDescriptor* pd = [[MTLRenderPipelineDescriptor new] autorelease];
	pd.vertexFunction = kind == kCharsGpu ? vs_gpu_ : kind == kCharsCpu ? vs_cpu_ : vs_stage_;
	pd.fragmentFunction = kind != kStage ? (depth ? fs_ : fs_nz_)
	                      : (std::getenv("RT_NATIVE_STAGE_SHADER_DEPTH") ? (nd ? (depth ? fs_stage_nd_ : fs_stage_nz_nd_) : (depth ? fs_stage_ : fs_nz_))
	                                                                  : (nd ? fs_stage_nz_nd_ : fs_nz_));
	pd.colorAttachments[0].pixelFormat = color;
	pd.colorAttachments[0].writeMask = mask;
	if (hwblend) {
		pd.colorAttachments[0].blendingEnabled = YES;
		pd.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
		pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
		pd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
	}
	pd.depthAttachmentPixelFormat = depth ? MTLPixelFormatDepth32Float_Stencil8 : MTLPixelFormatInvalid;
	NSError* err = nil;
	id<MTLRenderPipelineState> p = [dev->m_dev.dev newRenderPipelineStateWithDescriptor:pd error:&err];
	if (!p) {
		std::fprintf(stderr, "rt_gs_hw: native pipeline: %s\n", err ? [[err localizedDescription] UTF8String] : "?");
		return nil;
	}
	pso_[key] = MRCTransfer(p);
	return p;
}

id<MTLRenderPipelineState> NativeDraw::stage_pipeline(GSDeviceMTL* dev, MTLPixelFormat color, bool depth,
                                                      MTLColorWriteMask mask, bool tme, u32 tfx, bool tcc, bool fge, bool ate,
                                                      bool blend, u32 filter, bool dst) {
	const u64 key = (u64(1) << 63) | u64(depth) | u64(mask) << 1 | u64(tme) << 5 | u64(tfx & 3) << 6 | u64(tcc) << 8 |
	                u64(fge) << 9 | u64(ate) << 10 | u64(blend) << 11 | u64(filter & 3) << 12 | u64(dst) << 14 | u64(color) << 16;
	auto it = pso_.find(key);
	if (it != pso_.end()) return it->second;
	MTLFunctionConstantValues* cv = [[MTLFunctionConstantValues new] autorelease];
	const uint32_t ctfx = tfx, cfilter = filter;
	// The stage leaves depth to the hardware as the pin's own shaders do when they need no Z clamp,
	// floor or software depth: the interpolated Z with the vertex shader's 2^-32 bias stays in the
	// buffer, so equal-depth layers of the pin's draws and ours compare as among the pin's own
	// (RT_NATIVE_STAGE_SHADER_DEPTH: depth from the fragment shader, the bias taken off).
	static const bool shader_depth = std::getenv("RT_NATIVE_STAGE_SHADER_DEPTH") != nullptr;
	const bool ctcc = tcc, cfge = fge, cate = ate, cblend = blend, ctme = tme, cdepth = depth && shader_depth;
	[cv setConstantValue:&ctfx type:MTLDataTypeUInt atIndex:0];
	[cv setConstantValue:&ctcc type:MTLDataTypeBool atIndex:1];
	[cv setConstantValue:&cfge type:MTLDataTypeBool atIndex:2];
	[cv setConstantValue:&cate type:MTLDataTypeBool atIndex:3];
	[cv setConstantValue:&cblend type:MTLDataTypeBool atIndex:4];
	[cv setConstantValue:&cfilter type:MTLDataTypeUInt atIndex:5];
	[cv setConstantValue:&ctme type:MTLDataTypeBool atIndex:6];
	[cv setConstantValue:&cdepth type:MTLDataTypeBool atIndex:7];
	const bool cdst = dst;
	[cv setConstantValue:&cdst type:MTLDataTypeBool atIndex:8];
	NSError* err = nil;
	id<MTLFunction> fn = [lib_ newFunctionWithName:(dst ? @"fs_stage_fast_dst" : @"fs_stage_fast") constantValues:cv error:&err];
	if (!fn) {
		std::fprintf(stderr, "rt_gs_hw: fs_stage_fast: %s\n", err ? [[err localizedDescription] UTF8String] : "?");
		return nil;
	}
	MTLRenderPipelineDescriptor* pd = [[MTLRenderPipelineDescriptor new] autorelease];
	pd.vertexFunction = vs_stage_;
	pd.fragmentFunction = fn;
	pd.colorAttachments[0].pixelFormat = color;
	pd.colorAttachments[0].writeMask = mask;
	if (blend) {
		pd.colorAttachments[0].blendingEnabled = YES;
		pd.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
		pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
		pd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
	}
	pd.depthAttachmentPixelFormat = depth ? MTLPixelFormatDepth32Float_Stencil8 : MTLPixelFormatInvalid;
	id<MTLRenderPipelineState> p = [dev->m_dev.dev newRenderPipelineStateWithDescriptor:pd error:&err];
	[fn release];
	if (!p) {
		std::fprintf(stderr, "rt_gs_hw: stage pipeline: %s\n", err ? [[err localizedDescription] UTF8String] : "?");
		return nil;
	}
	pso_[key] = MRCTransfer(p);
	return p;
}

id<MTLDepthStencilState> NativeDraw::depth_state(GSDeviceMTL* dev, u32 ztst, bool write) {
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

NativeDraw::Model* NativeDraw::model(GSDeviceMTL* dev, const std::shared_ptr<const rt::native::GpuList>& list) {
	auto it = models_.find(list.get());
	if (it != models_.end()) {
		it->second.last_use = uses_;
		return &it->second;
	}
	// Evict what has not been drawn for a while (a character change replaces the lists).
	if (models_.size() > 96) {
		for (auto i = models_.begin(); i != models_.end();) {
			if (uses_ - i->second.last_use > 20000) i = models_.erase(i);
			else ++i;
		}
	}
	Model m;
	m.keep = list;
	m.last_use = uses_;
	auto buf = [&](const void* p, size_t n) {
		return MRCTransfer([dev->m_dev.dev newBufferWithBytes:p length:std::max<size_t>(n, 16)
		                                              options:MTLResourceStorageModeShared]);
	};
	m.verts = buf(list->verts.data(), list->verts.size() * sizeof(rt::native::GpuVertex));
	m.tris = buf(list->tris.data(), list->tris.size() * sizeof(rt::native::GpuTri));
	m.strips = buf(list->strips.data(), list->strips.size() * sizeof(rt::native::GpuStrip));
	{
		std::lock_guard<std::mutex> l(m_);
		++st_.models;
	}
	return &models_.emplace(list.get(), std::move(m)).first->second;
}

void NativeDraw::marker(GSState* gs, u64 value) { @autoreleasepool {
	const auto t0 = std::chrono::steady_clock::now();
	NativeStats d{};
	auto finish = [&] {
		std::lock_guard<std::mutex> l(m_);
		st_.markers += 1;
		st_.batches += d.batches;
		st_.runs += d.runs;
		st_.draws += d.draws;
		st_.triangles += d.triangles;
		st_.missing_batch += d.missing_batch;
		st_.bad_run += d.bad_run;
		st_.no_target += d.no_target;
		st_.no_depth += d.no_depth;
		st_.no_source += d.no_source;
		st_.palette_source += d.palette_source;
		st_.sampled += d.sampled;
		st_.looked_up += d.looked_up;
		st_.encode_ms += ms_since(t0);
	};
	u32 seq = 0, run = 0;
	if (!rt::native::marker_parse(value, &seq, &run)) {
		++d.bad_run;
		finish();
		return;
	}
	if (!cur_ || cur_->seq != seq) {
		cur_.reset();
		cur_buf_ = nil;
		std::lock_guard<std::mutex> l(m_);
		while (!q_.empty()) {
			std::unique_ptr<NativeBatch> b = std::move(q_.front());
			q_.pop_front();
			if (b->seq == seq) {
				cur_ = std::move(b);
				break;
			}
			++st_.missing_batch;  // a batch whose markers never came
		}
	}
	if (!cur_) {
		++d.missing_batch;
		finish();
		return;
	}
	const rt::native::GpuList& L = *cur_->list;
	if (run >= L.runs.size()) {
		++d.bad_run;
		finish();
		return;
	}
	const rt::native::GpuRun& R = L.runs[run];
	++d.runs;
	if (R.tris == 0 || skip_) {
		finish();
		return;
	}
	GSDeviceMTL* dev = static_cast<GSDeviceMTL*>(g_gs_device.get());
	if (!dev || !g_texture_cache || !setup(dev)) {
		++d.no_target;
		finish();
		return;
	}
	if (run == 0 || !cur_buf_) d.batches += run == 0;

	const bool gpu = cur_->cpu.empty();
	Model* mdl = gpu ? model(dev, cur_->list) : nullptr;
	++uses_;

	// The batch's per-frame data in the pin's upload ring (again when the pin has moved on to
	// another command buffer since).
	if (!cur_buf_ || cur_draw_ != dev->m_current_draw) {
		const void* p = gpu ? static_cast<const void*>(cur_->bones.data()) : static_cast<const void*>(cur_->cpu.data());
		const size_t n = gpu ? cur_->bones.size() * sizeof(float) : cur_->cpu.size() * sizeof(NativeCpuVertex);
		if (dev->m_dev.features.unified_memory) {
			GSDeviceMTL::Map map = dev->Allocate(dev->m_vertex_upload_buf, std::max<size_t>(n, 16));
			std::memcpy(map.cpu_buffer, p, n);
			cur_buf_ = map.gpu_buffer;
			cur_off_ = map.gpu_offset;
		} else {
			cur_own_ = MRCTransfer([dev->m_dev.dev newBufferWithBytes:p length:std::max<size_t>(n, 16)
			                                                  options:MTLResourceStorageModeShared]);
			cur_buf_ = cur_own_;
			cur_off_ = 0;
		}
		cur_draw_ = dev->m_current_draw;
	}

	DrawSrc src;
	src.seq = seq;
	src.run = run;
	src.first = 3 * R.first_tri;
	src.count = 3 * R.tris;
	if (gpu) {
		src.kind = kCharsGpu;
		src.buf[0] = mdl->verts;
		src.buf[1] = mdl->tris;
		src.buf[2] = mdl->strips;
		src.buf[3] = cur_buf_;
		src.off[3] = cur_off_;
		src.bytes4 = cur_->pass.data();
		src.bytes4_len = cur_->pass.size() * sizeof(float);
		u32 adcw = 0;
		std::memcpy(&adcw, &cur_->pass[7], 4);  // GpuPass::q1.w
		src.adc = (adcw & 0x8000u) ? 1u : 0u;
	} else {
		src.kind = kCharsCpu;
		src.buf[0] = cur_buf_;
		src.off[0] = cur_off_;
	}
	draw(gs, dev, src, d);
	finish();
}}

bool NativeDraw::draw(GSState* gs, GSDeviceMTL* dev, const DrawSrc& src, NativeStats& d) {
	const u32 seq = src.seq, run = src.run;
	// The run's GS state: the registers the stream's writes left.
	// PRIM's attributes come from PRMODE when PRMODECONT.AC is 0 (GSState::ApplyPRIM).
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

	// The targets: the cache's exact ones (the stage drew into both just before), else looked up
	// (or created) as GSRendererHW::Draw does.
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
		++d.looked_up;
	}
	if (!rt || !rt->m_texture) {
		if (static int dbg = std::getenv("RT_NATIVE_DEBUG") ? 20 : 0; dbg > 0) {
			--dbg;
			std::fprintf(stderr, "native no target: seq %u run %u frame 0x%llx zbuf 0x%llx ctxt %u\n", seq, run,
			             (unsigned long long)FRAME.U64, (unsigned long long)ZBUF.U64, PRIM.CTXT);
		}
		++d.no_target;
		return false;
	}
	const bool zte = TEST.ZTE != 0;
	GSTextureCache::Target* ds = nullptr;
	if (zte) {
		ds = g_texture_cache->GetExactTarget(ZBUF.Block(), FRAME.FBW, GSTextureCache::DepthStencil, ZBUF.Block());
		if (!ds) {
			GIFRegTEX0 T{};
			T.TBP0 = ZBUF.Block();
			T.TBW = FRAME.FBW;
			T.PSM = ZBUF.PSM;
			ds = g_texture_cache->LookupDrawTarget(T, GSVector2i(scissor_rc.z, scissor_rc.w), rt ? rt->GetScale() : tscale,
			                                       GSTextureCache::DepthStencil, true, 0, GSConfig.PreloadFrameWithGSData,
			                                       true, true, scissor_rc);
			if (!ds)
				ds = g_texture_cache->CreateTarget(T, GSVector2i(scissor_rc.z, scissor_rc.w),
				                                   GSVector2i(scissor_rc.z, scissor_rc.w), rt ? rt->GetScale() : tscale,
				                                   GSTextureCache::DepthStencil, true, 0, false, GSConfig.PreloadFrameWithGSData,
				                                   true, scissor_rc);
			++d.looked_up;
		}
		if (!ds || !ds->m_texture) ++d.no_depth;
	}

	// The texture, through the pin's cache (after the stream's TEX0 loaded the CLUT).
	GSTextureCache::Source* src_tex = nullptr;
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
	if (PRIM.TME) {
		GSVector4i r(0, 0, int(fu.tw), int(fu.th));
		if (CLAMP.WMS == CLAMP_REGION_CLAMP) {
			r.x = int(CLAMP.MINU);
			r.z = int(CLAMP.MAXU) + 1;
		}
		if (CLAMP.WMT == CLAMP_REGION_CLAMP) {
			r.y = int(CLAMP.MINV);
			r.w = int(CLAMP.MAXV) + 1;
		}
		r = r.rintersect(GSVector4i(0, 0, int(fu.tw), int(fu.th)));
		// The palette expanded for this TEX0 and TEXA, as GSRendererHW::Draw does before its lookup.
		if (GSLocalMemory::m_psm[TEX0.PSM].pal > 0) gs->m_mem.m_clut.Read32(TEX0, gs->m_env.TEXA);
		src_tex = g_texture_cache->LookupSource(true, TEX0, gs->m_env.TEXA, CLAMP, r, nullptr, false, fu.bilinear != 0, FRAME,
		                                        true, true);
		if (!src_tex || !src_tex->m_texture) {
			++d.no_source;
			fu.tme = 0;
		} else {
			if (src_tex->m_palette) ++d.palette_source;  // GPU palette conversion: not read here (off by default)
			const GSVector2i us = src_tex->m_unscaled_size;
			fu.rx = src_tex->m_region.HasX() ? src_tex->m_region.GetMinX() : 0;
			fu.ry = src_tex->m_region.HasY() ? src_tex->m_region.GetMinY() : 0;
			fu.rw = u32(std::max(us.x, 1));
			fu.rh = u32(std::max(us.y, 1));
			const GSVector2i ts = src_tex->m_texture->GetSize();
			fu.exact = (ts.x == us.x && ts.y == us.y && !src_tex->m_texture->IsCompressedFormat() && !src_tex->m_from_target) ? 1u : 0u;
			d.sampled += fu.exact == 0;
		}
	}
	if (static int dbg = std::getenv("RT_NATIVE_DEBUG") ? std::atoi(std::getenv("RT_NATIVE_DEBUG")) : 0; dbg > 0) {
		--dbg;
		std::fprintf(stderr,
		             "native seq %u run %u ac %u prim 0x%x tex0 0x%016llx clamp 0x%llx test 0x%llx frame 0x%llx zbuf 0x%llx "
		             "src %p tex %dx%d unscaled %dx%d region %d,%d target %d exact %u\n",
		             seq, run, gs->m_env.PRMODECONT.AC, PRIM.U32[0], (unsigned long long)TEX0.U64,
		             (unsigned long long)CLAMP.U64, (unsigned long long)TEST.U64, (unsigned long long)FRAME.U64,
		             (unsigned long long)ZBUF.U64, (void*)src_tex, src_tex && src_tex->m_texture ? src_tex->m_texture->GetWidth() : 0,
		             src_tex && src_tex->m_texture ? src_tex->m_texture->GetHeight() : 0, int(fu.rw), int(fu.rh), fu.rx, fu.ry,
		             src_tex && src_tex->m_from_target ? 1 : 0, fu.exact);
	}
	if (static const bool states = std::getenv("RT_NATIVE_STATES") != nullptr; states) {
		// Every distinct GS state a run draws with, once (a debugging aid for the pixel side).
		static std::map<std::vector<u64>, u32> seen;
		const std::vector<u64> key = {u64(PRIM.U32[0]), TEX0.U64, C.TEX1.U64, CLAMP.U64, ALPHA.U64, TEST.U64,
		                              FRAME.U64, ZBUF.U64, C.FBA.U64, gs->m_env.PABE.U64, gs->m_env.DTHE.U64,
		                              gs->m_env.TEXA.U64, gs->m_env.FOGCOL.U64, gs->m_env.COLCLAMP.U64};
		if (seen.emplace(key, seq).second)
			std::fprintf(stderr,
			             "native_state kind %u seq %u run %u prim 0x%llx tex0 0x%016llx tex1 0x%016llx clamp 0x%llx alpha 0x%llx "
			             "test 0x%llx frame 0x%llx zbuf 0x%llx fba %llu pabe %llu dthe %llu texa 0x%llx fogcol 0x%llx "
			             "colclamp %llu exact %u verts %u\n",
			             u32(src.kind), seq, run, (unsigned long long)key[0], (unsigned long long)key[1], (unsigned long long)key[2],
			             (unsigned long long)key[3], (unsigned long long)key[4], (unsigned long long)key[5],
			             (unsigned long long)key[6], (unsigned long long)key[7], (unsigned long long)key[8],
			             (unsigned long long)key[9], (unsigned long long)key[10], (unsigned long long)key[11],
			             (unsigned long long)key[12], (unsigned long long)key[13], fu.exact, src.count);
	}
	if (static u32 save_seq = std::getenv("RT_NATIVE_SAVE") ? u32(std::atoi(std::getenv("RT_NATIVE_SAVE"))) : 0;
	    src.kind != kStage && save_seq == seq && src_tex && src_tex->m_texture) {
		char fn[256];
		std::snprintf(fn, sizeof fn, "%s/src_%u_%u.png", std::getenv("RT_NATIVE_SAVE_DIR") ? std::getenv("RT_NATIVE_SAVE_DIR") : "/tmp", seq, run);
		src_tex->m_texture->Save(fn);
	}
	if (static const char* ss = std::getenv("RT_NATIVE_SAVE_STAGE"); ss && src.kind == kStage && src_tex && src_tex->m_texture &&
	    u32(std::atoi(ss)) == run) {
		static u32 n = 0;
		char fn[256];
		std::snprintf(fn, sizeof fn, "%s/stage_%u_%u.png", std::getenv("RT_NATIVE_SAVE_DIR") ? std::getenv("RT_NATIVE_SAVE_DIR") : "/tmp", run, n++);
		src_tex->m_texture->Save(fn);
		std::fprintf(stderr, "saved %s tex0 0x%llx texa 0x%llx exact %u rx %d ry %d rw %u rh %u\n", fn, (unsigned long long)TEX0.U64,
		             (unsigned long long)gs->m_env.TEXA.U64, fu.exact, fu.rx, fu.ry, fu.rw, fu.rh);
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
	fu.fge = PRIM.FGE;
	fu.fogcol = u32(gs->m_env.FOGCOL.U64 & 0xffffffu);

	// Positions: GSRendererHW::DetermineVSConfig.
	const float scale = rt->GetScale();
	const GSVector2i rsize = rt->m_texture->GetSize();
	const GSVector2i usize = rt->GetUnscaledSize();
	VU vu{};
	{
		const float ox = float(int(C.XYOFFSET.OFX)), oy = float(int(C.XYOFFSET.OFY));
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
			if (GSConfig.UserHacks_HalfPixelOffset == GSHalfPixelOffset::NativeWTexOffset) {
				ox2 = -1.0f / (float(usize.x) * scale);
				oy2 = -1.0f / (float(usize.y) * scale);
			} else {
				ox2 = -1.0f / float(usize.x);
				oy2 = -1.0f / float(usize.y);
			}
		}
		vu.scale[0] = sx;
		vu.scale[1] = sy;
		vu.offset[0] = ox * sx + ox2 + 1.0f;
		vu.offset[1] = oy * sy + oy2 + 1.0f;
		vu.quantize = scale > 1.0f ? 0u : 1u;
		if (std::getenv("RT_NATIVE_CHARS_QUANTIZE")) vu.quantize = 1u;
		const u32 zpsm = ZBUF.PSM & 0xfu;
		vu.max_depth = zpsm == 0 ? 0xffffffffu : zpsm == 1 ? 0xffffffu : 0xffffu;
		vu.adc = src.adc;
		vu.iip = PRIM.IIP;
		if (src.kind == kStage) {
			const bool bias = dev->m_dev.features.broken_shader_depth;
			if (bias) vu.quantize |= 2u;
			fu.pad = 1u | (bias ? 2u : 0u) | (g_gs_device->Features().no_ps2_z_quantization ? 0u : 4u) | 16u;
		}
	}

	// The pass: the pin's render encoder when it already draws into these targets.
	GSTexture* depth_tex = ds ? ds->m_texture : nullptr;
	id<MTLRenderCommandEncoder> enc_before = dev->m_current_render.encoder;
	dev->BeginRenderPass(@"rt-native", rt->m_texture, MTLLoadActionLoad, depth_tex, MTLLoadActionLoad);
	id<MTLRenderCommandEncoder> enc = dev->m_current_render.encoder;
	if (enc != enc_before) ++d.passes_begun;
	GSTextureMTL* rtm = static_cast<GSTextureMTL*>(rt->m_texture);
	MTLColorWriteMask mask = MTLColorWriteMaskRed | MTLColorWriteMaskGreen | MTLColorWriteMaskBlue;
	if (!fu.ct24) mask |= MTLColorWriteMaskAlpha;
	// The stage without a destination read: no blending, or the standard equation into a CT24 frame
	// as a hardware blend (RT_NATIVE_STAGE_SW_BLEND keeps it programmable); no FBMSK, no alpha-fail
	// mode that masks channels.
	// The GS's own (floored) blend through the destination read matches the pin's frames far better
	// than a hardware blend (rounded): RT_NATIVE_STAGE_HW_BLEND selects the latter (faster).
	static const bool hw_blend_on = std::getenv("RT_NATIVE_STAGE_HW_BLEND") != nullptr;
	const bool plain = src.kind == kStage && fu.fbmsk == 0 && !(TEST.ATE && TEST.AFAIL >= 2);
	const bool hwblend = plain && hw_blend_on && fu.abe && fu.ct24 && fu.colclamp && fu.a == 0 && fu.b == 1 && fu.c == 0 && fu.d == 1;
	const bool nd = plain && (!fu.abe || hwblend);
	if (hwblend) fu.pad |= 64u;
	// The texture filter: the hardware's on a whole REPEAT/CLAMP texture (the stage), else as shade().
	static const bool manual = std::getenv("RT_NATIVE_STAGE_MANUAL_FILTER") != nullptr;
	// Per axis: REPEAT or CLAMP over a source of the whole texture, or REGION_CLAMP over a source of
	// exactly the clamp rectangle (the pin's region source), which ClampToEdge reproduces.
	auto axis_ok = [](u32 wm, int r0, u32 rsz, u32 size, u32 mn, u32 mx) {
		if (wm < 2) return r0 == 0 && rsz == size;
		return wm == 2 && u32(r0) == mn && rsz == mx + 1 - mn;
	};
	const bool hw_filter = src.kind == kStage && !manual && fu.tme && fu.exact && fu.bilinear &&
	                       axis_ok(fu.wms, fu.rx, fu.rw, fu.tw, fu.minu, fu.maxu) &&
	                       axis_ok(fu.wmt, fu.ry, fu.rh, fu.th, fu.minv, fu.maxv);
	const u32 smp_mode = (fu.wms != 0 ? 1u : 0u) | (fu.wmt != 0 ? 2u : 0u);  // ClampToEdge for CLAMP and REGION_CLAMP
	if (hw_filter) fu.pad |= 32u;
	static const bool slow = std::getenv("RT_NATIVE_STAGE_GENERAL_SHADER") != nullptr;
	// An alpha test whose answer the draw's alpha range decides, as the pin's CalcAlphaMinMax and
	// EmulateAtst do: the vertex alpha range of the run (the stage), the texture's from the CLUT or
	// the source, through TFX. Always passing: no test (one pass, early depth); always failing with
	// FB_ONLY: one pass that writes colour only.
	bool no_zwrite = false;
	if (src.va_valid && fu.ate && fu.atst != 1) {
		int amin = int(src.va_min), amax = int(src.va_max);
		if (fu.tme && fu.tcc) {
			int tmin = 0, tmax = 255;
			if (GSLocalMemory::m_psm[TEX0.PSM].pal > 0) {
				gs->m_mem.m_clut.GetAlphaMinMax32(tmin, tmax);
			} else if (src_tex) {
				tmin = src_tex->GetAlphaMinMax().first;
				tmax = src_tex->GetAlphaMinMax().second;
			}
			switch (fu.tfx) {
			case 0: amin = (amin * tmin) >> 7; amax = std::min((amax * tmax) >> 7, 255); break;
			case 2: amin = std::min(tmin + amin, 255); amax = std::min(tmax + amax, 255); break;
			default: amin = tmin; amax = tmax; break;
			}
		}
		const int r = int(fu.aref);
		bool pass_all = false, fail_all = false;
		switch (fu.atst) {
		case 0: fail_all = true; break;
		case 2: pass_all = amax < r; fail_all = amin >= r; break;
		case 3: pass_all = amax <= r; fail_all = amin > r; break;
		case 4: pass_all = amin == r && amax == r; fail_all = r < amin || r > amax; break;
		case 5: pass_all = amin >= r; fail_all = amax < r; break;
		case 6: pass_all = amin > r; fail_all = amax <= r; break;
		default: pass_all = r < amin || r > amax; fail_all = amin == r && amax == r; break;
		}
		if (pass_all) {
			fu.ate = 0;
		} else if (fail_all && TEST.AFAIL == 1) {
			fu.ate = 0;
			no_zwrite = true;
		}
	}
	const bool atest_on = fu.ate && fu.atst != 1;
	const u32 filter = !fu.tme ? 0u : !fu.exact ? 3u : hw_filter ? 0u : fu.bilinear ? 1u : 2u;
	id<MTLRenderPipelineState> pso =
		src.kind == kStage && !slow
			? stage_pipeline(dev, rtm->GetTexture().pixelFormat, depth_tex != nullptr, mask, fu.tme != 0, fu.tfx, fu.tcc != 0,
			                 fu.fge != 0, atest_on, hwblend, filter, !nd)
			: pipeline(dev, src.kind, rtm->GetTexture().pixelFormat, depth_tex != nullptr, mask, nd, hwblend);
	if (!pso) {
		++d.no_target;
		return false;
	}
	[enc setRenderPipelineState:pso];
	for (int i = 0; i < 4; ++i)
		if (src.buf[i]) [enc setVertexBuffer:src.buf[i] offset:src.off[i] atIndex:NSUInteger(i)];
	if (src.bytes4) [enc setVertexBytes:src.bytes4 length:src.bytes4_len atIndex:4];
	[enc setVertexBytes:&vu length:sizeof vu atIndex:5];
	if (fu.tme && src_tex) {
		GSTextureMTL* tm = static_cast<GSTextureMTL*>(src_tex->m_texture);
		[enc setFragmentTexture:tm->GetTexture() atIndex:0];
		tm->m_last_read = dev->m_current_draw;
	} else {
		[enc setFragmentTexture:rtm->GetTexture() atIndex:0];  // unread (TME 0); a texture must be bound
	}
	if (hw_filter) {
		[enc setFragmentSamplerState:smp_wrap_[smp_mode] atIndex:0];
	} else {
		[enc setFragmentSamplerState:smp_[fu.bilinear ? 1 : 0] atIndex:0];
	}

	// Scissor (SCISSOR is in pixels from the window origin) and the drawn rectangle.
	const GSVector4i drawn = scissor_rc.rintersect(GSVector4i(0, 0, usize.x, usize.y));
	if (drawn.rempty()) return true;
	MTLScissorRect sr;
	sr.x = NSUInteger(std::floor(float(drawn.x) * scale));
	sr.y = NSUInteger(std::floor(float(drawn.y) * scale));
	sr.width = std::min<NSUInteger>(NSUInteger(std::ceil(float(drawn.z) * scale)), NSUInteger(rsize.x)) - sr.x;
	sr.height = std::min<NSUInteger>(NSUInteger(std::ceil(float(drawn.w) * scale)), NSUInteger(rsize.y)) - sr.y;
	[enc setScissorRect:sr];

	// The alpha test's fail action as a second draw (chars_metal.mm): KEEP none, FB_ONLY colour,
	// ZB_ONLY depth, RGB_ONLY colour without alpha.
	const u32 ztst = zte ? u32(TEST.ZTST) : 1u;
	const bool zmsk = ZBUF.ZMSK != 0;
	const bool atest = fu.ate && fu.atst != 1;
	fu.amode = atest ? 1u : 0u;
	static const bool per_run = std::getenv("RT_NATIVE_STAGE_FAIL_PER_RUN") != nullptr;
	if (atest && TEST.AFAIL != 0 && src.kind == kStage && src.strips && src.strips->size() > 1 && !per_run) {
		// The stage: both passes strip by strip, so overlapping strips of the run meet their passing
		// and failing fragments in the order the GS draws them (the pin resolves the fail action in
		// one pass, in primitive order).
		FU f = fu;
		f.amode = 2;
		if (TEST.AFAIL == 2) f.fbmsk = 0xffffffffu;
		if (TEST.AFAIL == 3) f.fbmsk |= 0xff000000u;
		id<MTLDepthStencilState> ds_pass = depth_tex ? depth_state(dev, ztst, !zmsk && !no_zwrite) : nil;
		id<MTLDepthStencilState> ds_fail = depth_tex ? depth_state(dev, ztst, TEST.AFAIL == 2 && !zmsk) : nil;
		const std::vector<u32>& s = *src.strips;
		for (size_t i = 0; i < s.size(); ++i) {
			const u32 a = s[i], b = i + 1 < s.size() ? s[i + 1] : src.first + src.count;
			if (depth_tex) [enc setDepthStencilState:ds_pass];
			[enc setFragmentBytes:&fu length:sizeof fu atIndex:0];
			[enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:a vertexCount:b - a];
			if (depth_tex) [enc setDepthStencilState:ds_fail];
			[enc setFragmentBytes:&f length:sizeof f atIndex:0];
			[enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:a vertexCount:b - a];
			d.draws += 2;
		}
		d.triangles += src.count / 3;
		goto drawn_done;
	}
	if (depth_tex) [enc setDepthStencilState:depth_state(dev, ztst, !zmsk && !no_zwrite)];
	[enc setFragmentBytes:&fu length:sizeof fu atIndex:0];
	[enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:src.first vertexCount:src.count];
	++d.draws;
	if (atest && TEST.AFAIL != 0) {
		FU f = fu;
		f.amode = 2;
		if (TEST.AFAIL == 2) f.fbmsk = 0xffffffffu;
		if (TEST.AFAIL == 3) f.fbmsk |= 0xff000000u;
		if (depth_tex) [enc setDepthStencilState:depth_state(dev, ztst, TEST.AFAIL == 2 && !zmsk)];
		[enc setFragmentBytes:&f length:sizeof f atIndex:0];
		[enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:src.first vertexCount:src.count];
		++d.draws;
	}
	d.triangles += src.count / 3;
drawn_done:

	// The pin's cached encoder state no longer holds: its next draw sets everything again.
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
	// What GSRendererHW::Draw does after drawing into the targets (the stage: once per mesh and
	// pair of targets, for the union of its runs' rectangles; deferred_ below).
	if (defer_) {
		const bool same_targets = deferred_.on && deferred_.frame == FRAME.U64 && deferred_.zbuf == ZBUF.U64 &&
		                          deferred_.zds == (ds && ds->m_texture && !zmsk);
		if (!same_targets) {
			flush_deferred(gs);
			deferred_.on = true;
			deferred_.frame = FRAME.U64;
			deferred_.zbuf = ZBUF.U64;
			deferred_.zds = ds && ds->m_texture && !zmsk;
			deferred_.rect = drawn;
		} else {
			deferred_.rect = deferred_.rect.runion(drawn);
		}
		return true;
	}
	after_draw(gs, rt, ds && ds->m_texture && !zmsk ? ds : nullptr, drawn, FRAME, ZBUF);
	return true;
}

void NativeDraw::after_draw(GSState* gs, GSTextureCache::Target* rt, GSTextureCache::Target* ds, const GSVector4i& drawn,
                            const GIFRegFRAME& FRAME, const GIFRegZBUF& ZBUF) {
	rt->UpdateValidity(drawn, false);
	rt->UpdateDrawn(drawn, false);
	rt->m_last_draw = gs->s_n;
	g_texture_cache->InvalidateVideoMem(gs->m_mem.GetOffset(FRAME.Block(), FRAME.FBW, FRAME.PSM), drawn, false);
	if (ds) {
		ds->UpdateValidity(drawn, false);
		ds->UpdateDrawn(drawn, false);
		ds->m_last_draw = gs->s_n;
		g_texture_cache->InvalidateVideoMem(gs->m_mem.GetOffset(ZBUF.Block(), FRAME.FBW, ZBUF.PSM), drawn, false);
	}
	g_texture_cache->InvalidateTemporarySource();
}

void NativeDraw::flush_deferred(GSState* gs) {
	if (!deferred_.on) return;
	deferred_.on = false;
	GIFRegFRAME FRAME;
	GIFRegZBUF ZBUF;
	FRAME.U64 = deferred_.frame;
	ZBUF.U64 = deferred_.zbuf;
	// The targets again (the texture cache may have replaced them since the draws).
	GSTextureCache::Target* rt =
		g_texture_cache->GetExactTarget(FRAME.Block(), FRAME.FBW, GSTextureCache::RenderTarget, FRAME.Block());
	GSTextureCache::Target* ds = deferred_.zds
		? g_texture_cache->GetExactTarget(ZBUF.Block(), FRAME.FBW, GSTextureCache::DepthStencil, ZBUF.Block())
		: nullptr;
	if (!rt) return;
	after_draw(gs, rt, ds && ds->m_texture ? ds : nullptr, deferred_.rect, FRAME, ZBUF);
}

// ---- The stage on the GPU ----------------------------------------------------------------------------

void NativeDraw::stage_prepare() {
	if (stage_started_.exchange(true)) return;
	GSDeviceMTL* dev = static_cast<GSDeviceMTL*>(g_gs_device.get());
	if (!dev) {
		stage_started_ = false;
		return;
	}
	id<MTLDevice> mdev = dev->m_dev.dev;
	// The kernels compile on a thread of their own (one library per vertex loop); rt-boot keeps
	// the workers' packets until they are ready.
	stage_compiler_ = std::thread([this, mdev] { @autoreleasepool {
		const auto t0 = std::chrono::steady_clock::now();
		std::string body = std::string(kStageVu1GpuH) + kStageKernelHead + kStageVertexInc + kStageKernelMain;
		NSString* src = [NSString stringWithUTF8String:body.c_str()];
		bool ok = true;
		for (u32 l = 0; l < rt::native::kStageLoops && ok; ++l) {
			MTLCompileOptions* opt = [[[MTLCompileOptions alloc] init] autorelease];
			opt.fastMathEnabled = NO;  // rc_vu1_gpu.h: no reassociation, no contraction outside its fma calls
			char v[16];
			std::snprintf(v, sizeof v, "%uu", l);
			// RC_GPU_FAST unless RT_NATIVE_STAGE_GPU_EXACT: the GPU rounds to nearest (the last bit
			// of a product or sum may differ from Tier C) at a fraction of the exact form's cost.
			opt.preprocessorMacros = std::getenv("RT_NATIVE_STAGE_GPU_EXACT")
			                             ? @{@"SP_ONLY_MODE" : [NSString stringWithUTF8String:v]}
			                             : @{@"SP_ONLY_MODE" : [NSString stringWithUTF8String:v], @"RC_GPU_FAST" : @"1"};
			NSError* err = nil;
			id<MTLLibrary> lib = [mdev newLibraryWithSource:src options:opt error:&err];
			id<MTLFunction> fn = lib ? [lib newFunctionWithName:@"stage_k"] : nil;
			id<MTLComputePipelineState> pso = fn ? [mdev newComputePipelineStateWithFunction:fn error:&err] : nil;
			if (!pso) {
				std::fprintf(stderr, "rt_gs_hw: stage kernel 0x%04x: %s\n", rt::native::kStageLoopPc[l],
				             err ? [[err localizedDescription] UTF8String] : "?");
				ok = false;
			} else {
				stage_pso_[l] = MRCTransfer(pso);
			}
			[fn release];
			[lib release];
		}
		if (ok) {
			ring_size_ = size_t(64) << 20;
			ring_ = MRCTransfer([mdev newBufferWithLength:ring_size_ options:MTLResourceStorageModeShared]);
			err_ = MRCTransfer([mdev newBufferWithLength:16 options:MTLResourceStorageModeShared]);
			std::memset([err_ contents], 0, 16);
		}
		if (std::getenv("RT_NATIVE_STAGE_GPU_LOG"))
			std::fprintf(stderr, "rt_gs_hw: stage kernels %s in %.0f ms\n", ok ? "ready" : "failed", ms_since(t0));
		if (ok) stage_ready_.store(true, std::memory_order_release);
	}});
}

NativeDraw::StageModel* NativeDraw::stage_model(GSDeviceMTL* dev, const std::shared_ptr<const rt::native::StageGpuMesh>& m,
                                                StageStats* st) {
	auto it = stage_models_.find(m.get());
	if (it != stage_models_.end()) {
		it->second.last_use = stage_uses_;
		return &it->second;
	}
	if (stage_models_.size() > 256) {
		for (auto i = stage_models_.begin(); i != stage_models_.end();) {
			if (stage_uses_ - i->second.last_use > 20000) i = stage_models_.erase(i);
			else ++i;
		}
	}
	StageModel s;
	s.keep = m;
	s.last_use = stage_uses_;
	auto buf = [&](const void* p, size_t n) {
		// (an empty array has no data: a zeroed buffer of the minimum size then)
		if (n == 0) return MRCTransfer([dev->m_dev.dev newBufferWithLength:16 options:MTLResourceStorageModeShared]);
		return MRCTransfer([dev->m_dev.dev newBufferWithBytes:p length:n options:MTLResourceStorageModeShared]);
	};
	std::vector<rt::native::StageItem> recs;
	for (u32 l = 0; l < rt::native::kStageLoops; ++l) {
		s.rec_first[l] = u32(recs.size());
		recs.insert(recs.end(), m->items[l].begin(), m->items[l].end());
	}
	s.in = buf(m->in.data(), m->in.size() * sizeof(rt::native::Qw));
	s.recs = buf(recs.data(), recs.size() * sizeof(rt::native::StageItem));
	s.tris = buf(m->tris.data(), m->tris.size() * sizeof(rt::native::StageTri));
	++st->gpu_models;
	return &stage_models_.emplace(m.get(), std::move(s)).first->second;
}

NativeDraw::RingUse* NativeDraw::ring_alloc(GSDeviceMTL* dev, size_t bytes, id<MTLBuffer>* buf, size_t* off,
                                            StageStats* st) {
	bytes = (bytes + 255) & ~size_t(255);
	auto retire = [&] {
		const u64 done = dev->m_last_finished_draw.load(std::memory_order_acquire);
		while (!ring_uses_.empty() && ring_uses_.front().draw <= done) ring_uses_.pop_front();
	};
	// Where an allocation of `bytes` fits after the live ones (FIFO from the oldest's start to the
	// head), or ~0.
	auto place = [&]() -> size_t {
		size_t s0 = ~size_t(0);
		for (const RingUse& u : ring_uses_)
			if (u.start != ~size_t(0)) {
				s0 = u.start;
				break;
			}
		if (s0 == ~size_t(0)) return ring_head_ + bytes <= ring_size_ ? ring_head_ : 0;
		if (s0 <= ring_head_) {
			if (ring_head_ + bytes <= ring_size_) return ring_head_;
			return bytes <= s0 ? 0 : ~size_t(0);
		}
		return ring_head_ + bytes <= s0 ? ring_head_ : ~size_t(0);
	};
	retire();
	if (bytes <= ring_size_ / 4) {
		for (int tries = 0; tries < 20000; ++tries) {
			const size_t at = place();
			if (at != ~size_t(0)) {
				*buf = ring_;
				*off = at;
				ring_head_ = at + bytes;
				RingUse u;
				u.start = at;
				ring_uses_.push_back(std::move(u));
				return &ring_uses_.back();
			}
			if (tries == 0) ++st->gpu_ring_waits;
			std::this_thread::sleep_for(std::chrono::microseconds(50));
			retire();
		}
	}
	// A buffer of its own (larger than a quarter of the ring, or the ring stayed full for a second).
	++st->gpu_ring_overflows;
	RingUse u;
	u.own = MRCTransfer([dev->m_dev.dev newBufferWithLength:std::max<size_t>(bytes, 16) options:MTLResourceStorageModeShared]);
	*buf = u.own;
	*off = 0;
	ring_uses_.push_back(std::move(u));
	return &ring_uses_.back();
}

// The records of every batch in `batches` not computed yet, one thread each, in one command
// buffer committed now: the pin's draw command buffers that read the outputs are committed after
// it (a command buffer per mesh would exhaust the queue's while the GPU runs frames behind).
void NativeDraw::stage_compute(const std::vector<std::pair<u32, std::shared_ptr<const StageGpuBatch>>>& batches,
                               StageStats* st) { @autoreleasepool {
	GSDeviceMTL* dev = static_cast<GSDeviceMTL*>(g_gs_device.get());
	if (!dev || !stage_ready() || !setup(dev)) return;
	id<MTLCommandBuffer> cb = nil;
	id<MTLComputeCommandEncoder> ce = nil;
	std::vector<const StageGpuBatch*> done;
	for (const auto& [seq, bp] : batches) {
		const StageGpuBatch& b = *bp;
		if (!b.mesh || computed_.count(&b)) continue;
		const rt::native::StageGpuMesh& M = *b.mesh;
		++stage_uses_;
		StageModel* mdl = stage_model(dev, b.mesh, st);
		Computed c;
		c.keep = bp;
		c.seq = seq;
		c.use = ring_alloc(dev, size_t(M.out_qwords) * 16, &c.buf, &c.off, st);
		if (!cb) {
			cb = [dev->m_queue commandBuffer];
			ce = [cb computeCommandEncoder];
		}
		for (u32 l = 0; l < rt::native::kStageLoops; ++l) {
			const u32 n = u32(M.items[l].size());
			if (!n) continue;
			id<MTLComputePipelineState> pso = stage_pso_[l];
			[ce setComputePipelineState:pso];
			[ce setBuffer:mdl->in offset:0 atIndex:0];
			[ce setBuffer:c.buf offset:c.off atIndex:1];
			[ce setBuffer:mdl->recs offset:NSUInteger(mdl->rec_first[l]) * sizeof(rt::native::StageItem) atIndex:2];
			[ce setBytes:b.regs length:sizeof b.regs atIndex:3];
			[ce setBytes:&n length:sizeof n atIndex:4];
			[ce setBuffer:err_ offset:0 atIndex:5];
			const NSUInteger tg = std::min<NSUInteger>(64, pso.maxTotalThreadsPerThreadgroup);
			[ce dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(tg, 1, 1)];
		}
		st->gpu_records += M.records;
		computed_.emplace(&b, std::move(c));
		done.push_back(&b);
	}
	if (!cb) return;
	[ce endEncoding];
	[cb addCompletedHandler:^(id<MTLCommandBuffer> done_cb) {
		const double us = (done_cb.GPUEndTime - done_cb.GPUStartTime) * 1e6;
		compute_gpu_us_.fetch_add(u64(us), std::memory_order_relaxed);
	}];
	[cb commit];
	++st->gpu_passes;
	// RT_NATIVE_STAGE_GPU_READBACK=N: every Nth batch waits for its pass and compares the output
	// with the kernel's CPU twin (a debugging aid: it stalls the GS thread).
	static const u32 rb = std::getenv("RT_NATIVE_STAGE_GPU_READBACK") ? u32(std::atoi(std::getenv("RT_NATIVE_STAGE_GPU_READBACK"))) : 0u;
	static u32 rb_n = 0, rb_bad = 0;
	for (const StageGpuBatch* bp : done) {
		if (!rb || ++rb_n % rb != 0) continue;
		[cb waitUntilCompleted];
		const Computed& c = computed_.at(bp);
		const rt::native::StageGpuMesh& M = *bp->mesh;
		std::vector<rt::native::Qw> cpu;
		rt::native::stage_cpu_run(M, bp->regs, &cpu);
		const auto* gpu = reinterpret_cast<const rt::native::Qw*>(static_cast<const u8*>([c.buf contents]) + c.off);
		u32 diff = 0, first = ~0u;
		for (u32 q = 0; q < M.out_qwords; ++q)
			if (std::memcmp(cpu[q].w, gpu[q].w, 16) != 0) {
				if (first == ~0u) first = q;
				++diff;
			}
		if (diff) ++rb_bad;
		std::fprintf(stderr, "stage_gpu readback batch %u qwords %u differ %u first %d err %u bad_batches %u\n", rb_n,
		             M.out_qwords, diff, int(first), *static_cast<const u32*>([err_ contents]), rb_bad);
	}
}}

void NativeDraw::stage(GSState* gs, u32 seq, const std::shared_ptr<const StageGpuBatch>& bp, StageStats* st) { @autoreleasepool {
	GSDeviceMTL* dev = static_cast<GSDeviceMTL*>(g_gs_device.get());
	const StageGpuBatch& b = *bp;
	if (!b.mesh || !dev || !g_texture_cache || !stage_ready() || !setup(dev)) {
		++st->gpu_failed;
		return;
	}
	const rt::native::StageGpuMesh& M = *b.mesh;
	// What 0x0280's first XGKICK sends: the output VU1 holds from before the mesh.
	if (!b.first_kick.empty())
		gs->Transfer<3>(reinterpret_cast<const u8*>(b.first_kick.data()), u32(b.first_kick.size()));
	if (!computed_.count(&b)) stage_compute({{seq, bp}}, st);
	auto it = computed_.find(&b);
	if (it == computed_.end()) {
		++st->gpu_failed;
		return;
	}
	Computed c = std::move(it->second);
	computed_.erase(it);
	// Batches computed before this one and never drawn (their markers never came): released.
	for (auto i = computed_.begin(); i != computed_.end();) {
		if (int32_t(i->second.seq - seq) < 0) {
			i->second.use->draw = dev->m_current_draw;
			i = computed_.erase(i);
		} else {
			++i;
		}
	}
	c.use->draw = dev->m_current_draw;  // read by the pin's current draw command buffer
	StageModel* mdl = stage_model(dev, b.mesh, st);
	id<MTLBuffer> obuf = c.buf;
	const size_t ooff = c.off;

	// RT_NATIVE_STAGE_PROBE=X,Y (a debugging aid): the CPU twin's triangles over pixel X,Y of the
	// meshes of more than 50,000 output qwords (the stage), with their run's state.
	static const char* probe = std::getenv("RT_NATIVE_STAGE_PROBE");
	static u32 probe_batch = 0;
	std::vector<rt::native::Qw> probe_out;
	if (probe && M.out_qwords > 50000) {
		++probe_batch;
		rt::native::stage_cpu_run(M, b.regs, &probe_out);
	}

	// The runs: each one's state writes to the pin (its CLUT loads happen there), then its draw.
	NativeStats d{};
	defer_ = true;
	for (const rt::native::StageRun& r : M.runs) {
		if (r.ad_n) gs->Transfer<3>(reinterpret_cast<const u8*>(M.ad.data() + r.ad_first), r.ad_n);
		++st->gpu_runs;
		if (!r.tris) continue;
		if (!probe_out.empty()) {
			float px = 0, py = 0;
			std::sscanf(probe, "%f,%f", &px, &py);
			const GSDrawingContext& C = gs->m_env.CTXT[gs->m_env.PRIM.CTXT];
			const float ox = float(C.XYOFFSET.OFX) / 16.0f, oy = float(C.XYOFFSET.OFY) / 16.0f;
			for (u32 t = r.first_tri; t < r.first_tri + r.tris; ++t) {
				const rt::native::StageTri& T = M.tris[t];
				float x[3], y[3];
				u32 z[3];
				for (int k = 0; k < 3; ++k) {
					const rt::native::Qw& v = probe_out[T.q[k] + 2];
					x[k] = float(v.w[0] & 0xffff) / 16.0f - ox;
					y[k] = float(v.w[1] & 0xffff) / 16.0f - oy;
					z[k] = (v.w[2] >> 4) & 0xffffff;
				}
				const bool adc = (probe_out[T.q[2] + 2].w[3] >> 15) & 1;
				auto e = [&](int a, int bb) { return (x[bb] - x[a]) * (py + 0.5f - y[a]) - (y[bb] - y[a]) * (px + 0.5f - x[a]); };
				const float e0 = e(0, 1), e1 = e(1, 2), e2 = e(2, 0);
				if (!((e0 >= 0 && e1 >= 0 && e2 >= 0) || (e0 <= 0 && e1 <= 0 && e2 <= 0))) continue;
				std::fprintf(stderr,
				             "probe batch %u run %u tri %u strip %u adc %d xy (%.1f,%.1f) (%.1f,%.1f) (%.1f,%.1f) z %u %u %u prim 0x%x "
				             "tex0 0x%llx test 0x%llx zbuf 0x%llx\n",
				             probe_batch, u32(&r - M.runs.data()), t, T.strip, int(adc), x[0], y[0], x[1], y[1], x[2], y[2],
				             z[0], z[1], z[2], gs->m_env.PRIM.U32[0], (unsigned long long)C.TEX0.U64,
				             (unsigned long long)C.TEST.U64, (unsigned long long)C.ZBUF.U64);
			}
		}
		if (static const char* skip = std::getenv("RT_NATIVE_STAGE_SKIP"); skip && M.out_qwords > 50000) {
			u32 a = 0, z = 0;  // (a debugging aid: the stage's runs a-z are not drawn)
			std::sscanf(skip, "%u-%u", &a, &z);
			const u32 ri = u32(&r - M.runs.data());
			if (ri >= a && ri <= z) continue;
		}
		DrawSrc src;
		src.kind = kStage;
		src.buf[0] = obuf;
		src.off[0] = ooff;
		src.buf[1] = mdl->tris;
		src.first = 3 * r.first_tri;
		static const bool no_ranges = std::getenv("RT_NATIVE_STAGE_NO_ALPHA_RANGES") != nullptr;
		src.va_valid = b.alpha_ranges && !no_ranges;
		src.va_min = r.va_min;
		src.va_max = r.va_max;
		strip_starts_.clear();
		for (u32 t = r.first_tri; t < r.first_tri + r.tris; ++t)
			if (t == r.first_tri || M.tris[t].strip != M.tris[t - 1].strip) strip_starts_.push_back(3 * t);
		src.strips = &strip_starts_;
		src.count = 3 * r.tris;
		src.seq = 0xa6000000u;
		src.run = u32(&r - M.runs.data());
		draw(gs, dev, src, d);
	}
	defer_ = false;
	flush_deferred(gs);
	// The GS's ST, Q and RGBAQ as the mesh's last vertex left them (later packets may read them).
	if (!b.last_regs.empty()) gs->Transfer<3>(reinterpret_cast<const u8*>(b.last_regs.data()), u32(b.last_regs.size()));
	st->gpu_draws += d.draws;
	st->gpu_tris += d.triangles;
	st->gpu_no_target += d.no_target;
	st->gpu_no_source += d.no_source;
	st->gpu_passes_begun += d.passes_begun;
	st->gpu_compute_ms = double(compute_gpu_us_.load(std::memory_order_relaxed)) * 1e-3;
}}

NativeDraw* native_draw_create() { return new NativeDraw(); }
void native_draw_destroy(NativeDraw* d) { delete d; }
void native_draw_push(NativeDraw* d, std::unique_ptr<NativeBatch> b) { d->push(std::move(b)); }
void native_draw_marker(void* user, GSState* gs, uint64_t value) { static_cast<NativeDraw*>(user)->marker(gs, value); }
NativeStats native_draw_stats(NativeDraw* d) { return d->stats(); }
void native_draw_set_skip(NativeDraw* d, bool on) {
	if (d) d->set_skip(on);
}
void native_draw_stage_prepare(NativeDraw* d) {
	if (d) d->stage_prepare();
}
bool native_draw_stage_ready(NativeDraw* d) { return d && d->stage_ready(); }
void native_draw_stage_compute(NativeDraw* d,
                               const std::vector<std::pair<uint32_t, std::shared_ptr<const StageGpuBatch>>>& batches,
                               StageStats* st) {
	if (d) d->stage_compute(batches, st);
}
void native_draw_stage(NativeDraw* d, GSState* gs, uint32_t seq, const std::shared_ptr<const StageGpuBatch>& b,
                       StageStats* st) {
	if (d) d->stage(gs, seq, b, st);
	else ++st->gpu_failed;
}

}  // namespace rt::gs

extern std::atomic<double> g_rt_gs_hw_gpu_ms;  // pin_stubs.cpp

namespace rt::gs::backend {
void* render_cmdbuf() {
	GSDeviceMTL* dev = static_cast<GSDeviceMTL*>(g_gs_device.get());
	return dev ? (void*)dev->GetRenderCmdBuf() : nullptr;
}

void vsync_done(bool surfaceless) {
	if (!surfaceless) return;
	GSDeviceMTL* dev = static_cast<GSDeviceMTL*>(g_gs_device.get());
	if (!dev) return;
	@autoreleasepool {
		dev->FlushEncoders();
	}
	// The frame's GPU time (the pin accumulates it when timing is on; a window reports it per
	// present, PerformanceMetrics::OnGPUPresent): --trace-speed's gpu_ms without a window too.
	{
		const double ms = dev->GetAndResetAccumulatedGPUTime();
		double cur = g_rt_gs_hw_gpu_ms.load();
		while (!g_rt_gs_hw_gpu_ms.compare_exchange_weak(cur, cur + ms)) {}
	}
	// The draw id of the frame just submitted (FlushEncoders moves m_current_draw past it); wait
	// for the one two frames back (at most a second: a lost completion must not hang the run).
	static std::deque<u64> submitted;
	submitted.push_back(dev->m_current_draw - 1);
	while (submitted.size() > 2) {
		const u64 want = submitted.front();
		submitted.pop_front();
		const auto t0 = std::chrono::steady_clock::now();
		while (dev->m_last_finished_draw.load(std::memory_order_acquire) < want &&
		       std::chrono::steady_clock::now() - t0 < std::chrono::seconds(1))
			std::this_thread::sleep_for(std::chrono::microseconds(50));
	}
}
}  // namespace rt::gs::backend
