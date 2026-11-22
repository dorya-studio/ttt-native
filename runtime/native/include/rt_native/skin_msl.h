// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_native: the fighters' skinning as Metal Shading Language text, for the vertex shaders that
// skin a mesh list's static arrays (chars_gpu.h) on the GPU: rt_gs_hw's vs_gpu
// (runtime/limbs/gs-pin/src/native_draw_metal.mm) and rt_render's vs_skin and vs_skin_fast
// (runtime/render/src/backend_metal.mm) prepend kSkinMsl to their shader source. The steps are
// those of skin_programs.cpp (skin_gpu_vertex, the C++ form): the influence sums, the projection
// and guard-band judgement, and the diffuse, specular and environment programs, with fma where
// the specification puts one. The GPU rounds to nearest; the shader is compiled without fast math
// (rt_render's scaled pipelines aside).
//
// Clean-room implementation (owner-approved two-person process, 2026-11-22): written only from
// the functional specification of the character skinning programs (part B) and the interfaces
// of the callers; the implementer did not read the code this replaces or the game's microcode.
#pragma once

namespace rt::native {

inline constexpr char kSkinMsl[] = R"MSL(
#include <metal_stdlib>
using namespace metal;

// The layouts of chars_gpu.h: GpuVertex, GpuStrip, GpuPass.
struct NcVertex { float4 stq; float4 n[4]; float4 p[4]; uint4 bone; };
struct NcStrip { uint prog; float spec; uint power; uint first; };
struct NcPass { float4 q0; float4 q1; float4 l[4]; float4 env[3]; float4 vf[4]; uint4 mode; };

// One skinned vertex: X and Y times 16 before FTOI4 (x, y), the XYZF2 words X, Y, Z (12.4), the
// colour (R | G << 8 | B << 16 | A << 24 of the RGBAQ words' low bytes), S, T, Q and the
// vertex's guard-band judgement.
struct NcSkin {
	float x, y;
	uint xi, yi, zi, rgba;
	float s, t, q;
	uint judge;
};

// Palette row r (0-10) of a bone: rows 0-3 are its qwords 4-7, rows 4-7 its qwords 0-3, rows 8-10
// its qwords 8-10 (12 qwords per bone id in B).
static float4 nc_row(const device float4* B, uint bone, uint r) {
	const uint q = r < 4u ? r + 4u : (r < 8u ? r - 4u : r);
	return B[bone * 12u + q];
}
static uint nc_count(const device NcVertex& v) {
	uint n = 1u;
	while (n < 4u && v.bone[n] != 0xffffffffu) ++n;
	return n;
}
static float4 nc_position(const device NcVertex& v, const device float4* B) {
	float4 P = float4(0.0f);
	const uint n = nc_count(v);
	for (uint k = 0u; k < n; ++k) {
		const uint b = v.bone[k];
		const float4 pk = (((nc_row(B, b, 0u) * v.p[k].x) + (nc_row(B, b, 1u) * v.p[k].y)) + (nc_row(B, b, 2u) * v.p[k].z)) +
		                  (nc_row(B, b, 3u) * v.p[k].w);
		P = k == 0u ? pk : P + pk;
	}
	return P;
}
static float4 nc_normal(const device NcVertex& v, const device float4* B, uint base) {
	float4 N = float4(0.0f);
	const uint n = nc_count(v);
	for (uint k = 0u; k < n; ++k) {
		const uint b = v.bone[k];
		const float4 nk = ((nc_row(B, b, base) * v.n[k].x) + (nc_row(B, b, base + 1u) * v.n[k].y)) + (nc_row(B, b, base + 2u) * v.n[k].z);
		N = k == 0u ? nk : N + nk;
	}
	return N;
}
// v * 2^k (scale 1 or 16) truncated toward zero, saturated; NaN gives 0.
static uint nc_toint(float v, float scale) {
	const float d = v * scale;
	if (isnan(d)) return 0u;
	if (d >= 2147483648.0f) return 0x7fffffffu;
	if (d <= -2147483648.0f) return 0x80000000u;
	return uint(int(trunc(d)));
}
static uint nc_judge_of(float x, float y, float zw, constant NcPass& c) {
	const float gx = fma(x, c.q0.x, -1.0f), gy = fma(y, c.q0.y, -1.0f), gz = fma(zw, c.q0.z, -1.0f);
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
static uint nc_judge(const device NcVertex& v, const device float4* B, constant NcPass& c) {
	const float4 P = nc_position(v, B);
	const float q1 = 1.0f / P.w;
	return nc_judge_of(P.x * q1, P.y * q1, P.z * q1, c);
}
// A computed float output: any NaN as 0x7fc00000 (as the CPU form writes it on every architecture).
static float nc_out(float v) { return isnan(v) ? as_type<float>(0x7fc00000u) : v; }
static float nc_max0(float v) { return v < 0.0f ? 0.0f : v; }
static float3 nc_light(constant NcPass& c, float3 m) {
	return float3((((c.vf[0].x * m.x) + (c.vf[1].x * m.y)) + (c.vf[2].x * m.z)) + c.vf[3].x,
	              (((c.vf[0].y * m.x) + (c.vf[1].y * m.y)) + (c.vf[2].y * m.z)) + c.vf[3].y,
	              (((c.vf[0].z * m.x) + (c.vf[1].z * m.y)) + (c.vf[2].z * m.z)) + c.vf[3].z);
}
static uint nc_colour(constant NcPass& c, float3 col) {
	const float l = c.q0.w;
	const uint r = nc_toint(l < col.x ? l : col.x, 1.0f), g = nc_toint(l < col.y ? l : col.y, 1.0f), b = nc_toint(l < col.z ? l : col.z, 1.0f);
	return (r & 255u) | ((g & 255u) << 8) | ((b & 255u) << 16) | (128u << 24);
}

// Vertex vi of V in strip st (the judgements of vertices vi - 1 and vi - 2 of V, when the
// specular program needs them, are computed here).
static NcSkin nc_skin(const device NcVertex* V, uint vi, NcStrip st, const device float4* B, constant NcPass& c) {
	const device NcVertex& v = V[vi];
	const uint prog = st.prog == 3u ? 2u : (st.prog == 1u && (c.mode.x & 1u) == 0u) ? 1u : 0u;
	const float4 N = nc_normal(v, B, prog == 0u ? 8u : 4u);
	const float4 P = nc_position(v, B);
	const float q1 = 1.0f / P.w;
	const float q2 = 1.0f / (P.w - v.stq.w);
	const float x = P.x * q1, y = P.y * q1, z = P.z * q2, zw = P.z * q1;
	NcSkin o;
	o.judge = nc_judge_of(x, y, zw, c);
	o.x = x * 16.0f;
	o.y = y * 16.0f;
	o.xi = nc_toint(x, 16.0f);
	o.yi = nc_toint(y, 16.0f);
	o.zi = nc_toint(z, 16.0f);
	o.s = v.stq.x;
	o.t = v.stq.y;
	o.q = v.stq.z;
	if (prog == 2u) {
		const float len2 = fma(N.z, N.z, fma(N.x, N.x, N.y * N.y));
		const float rinv = 1.0f / sqrt(len2);
		const float4 e = c.l[3];
		const float hx = fma(N.x, rinv, e.x), hy = fma(N.y, rinv, e.y), hz = fma(N.z, rinv, e.z);
		const float sc = c.q1.z * q1;
		const float u = fma(c.env[2].x, hz, fma(c.env[1].x, hy, fma(c.env[0].x, hx, 1.0f)));
		const float w = fma(c.env[2].y, hz, fma(c.env[1].y, hy, fma(c.env[0].y, hx, 1.0f)));
		o.s = nc_out(u * sc);
		o.t = nc_out(w * sc);
		o.q = nc_out(q1);
		o.rgba = 0x80808080u;
		return o;
	}
	if (prog == 0u) {
		o.rgba = nc_colour(c, nc_light(c, float3(nc_max0(N.x), nc_max0(N.y), nc_max0(N.z))));
		return o;
	}
	const float4 D8 = c.l[0], D9 = c.l[1], D10 = c.l[2];
	const float3 nl = float3(nc_max0(((D8.x * N.x) + (D9.x * N.y)) + (D10.x * N.z)), nc_max0(((D8.y * N.x) + (D9.y * N.y)) + (D10.y * N.z)),
	                         nc_max0(((D8.z * N.x) + (D9.z * N.y)) + (D10.z * N.z)));
	o.rgba = nc_colour(c, nc_light(c, nl));
	const float xy = fma(N.x, N.x, N.y * N.y);
	const float len2 = fma(N.z, N.z, xy);
	uint h = o.judge;
	if (h == 0u && vi >= 1u) h |= nc_judge(V[vi - 1u], B, c);
	if (h == 0u && vi >= 2u) h |= nc_judge(V[vi - 2u], B, c);
	if (!(xy >= 0.0f) || h != 0u) return o;
	const float rinv = 1.0f / sqrt(len2);
	const float3 nn = float3(N.x * rinv, N.y * rinv, N.z * rinv);
	const float4 e = c.l[3];
	const float ne = fma(nn.z, e.z, fma(nn.x, e.x, nn.y * e.y));
	const float3 r = float3(fma(nn.x + nn.x, ne, 0.0f - e.x), fma(nn.y + nn.y, ne, 0.0f - e.y), fma(nn.z + nn.z, ne, 0.0f - e.z));
	const float rl = fma(D10.x, r.z, fma(D8.x, r.x, D9.x * r.y));
	if (fma(D8.x, nn.x, D9.x * nn.y) < 0.0f) return o;
	float s = rl * rl;
	const uint more = ((st.power & 255u) - 1u) & 65535u;
	for (uint i = 0u; i < more; ++i) s = s * s;
	float3 m = float3(nc_max0(((D8.x * nn.x) + (D9.x * nn.y)) + (D10.x * nn.z)), nc_max0(((D8.y * nn.x) + (D9.y * nn.y)) + (D10.y * nn.z)),
	                  nc_max0(((D8.z * nn.x) + (D9.z * nn.y)) + (D10.z * nn.z)));
	m.x = fma(s, st.spec, 0.0f + m.x);
	o.rgba = nc_colour(c, nc_light(c, m));
	return o;
}
)MSL";

}  // namespace rt::native
