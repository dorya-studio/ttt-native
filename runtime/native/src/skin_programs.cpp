// SPDX-License-Identifier: GPL-3.0-or-later
//
// The fighters' per-vertex skinning (chars.h skin_vertex, chars_gpu.h skin_gpu_vertex): the
// diffuse, specular and environment programs on host single precision, in the floating-point
// mode the caller sets (rt-boot: round toward zero with denormals flushed, or IEEE with
// RT_NATIVE_CHARS_IEEE). Products and sums are rounded one by one (this file is compiled with
// -ffp-contract=off); the fused multiply-adds are explicit (std::fma), at the positions the
// specification defines, so every platform computes the same words.
//
// Clean-room implementation (owner-approved two-person process, 2026-11-22): written only from
// the functional specification of the character skinning programs (part B, sections 1.2 and 3)
// and its synthetic vectors; the implementer did not read the code this replaces or the game's
// microcode. The GPU shaders (rt_native/skin_msl.h, runtime/render's D3D11 HLSL) follow the
// same steps.
#include <cmath>
#include <cstring>

#include "rt_native/chars.h"
#include "rt_native/chars_gpu.h"

namespace rt::native {

namespace {

struct V3 {
	float x = 0, y = 0, z = 0, w = 0;
};

uint32_t f_word(float f) {
	uint32_t u;
	std::memcpy(&u, &f, 4);
	return u;
}
// A computed float output word: any NaN as 0x7fc00000 (the specification's vectors, AArch64's
// default NaN; x86's is 0xffc00000), so every architecture writes the same words.
uint32_t f_out(float f) {
	const uint32_t u = f_word(f);
	return (u & 0x7fffffffu) > 0x7f800000u ? 0x7fc00000u : u;
}

float max0(float v) { return v < 0.0f ? 0.0f : v; }
float lim(float v, float l) { return l < v ? l : v; }

// v * 2^k exactly, truncated toward zero, saturated; NaN gives 0.
uint32_t toint(float v, int k) {
	const double d = double(v) * (k ? 16.0 : 1.0);
	if (d != d) return 0u;
	if (d >= 2147483647.0) return 0x7fffffffu;
	if (d <= -2147483648.0) return 0x80000000u;
	return uint32_t(int32_t(d));
}

// Everything one vertex reads besides its own record and its palette rows.
struct Consts {
	const float* q0;    // data 0: guard-band scale, colour limit
	uint32_t adc;       // data 1 w (raw)
	float env_scale;    // data 1 z
	const float* d[4];  // data 8, 9, 10, 11 (lights; eye vector)
	const float* e[3];  // data 252-254
	const float* vf[4]; // VF8-VF11
	float spec;         // VF6.x
	uint32_t power;     // VI6
};

// One palette row of influence k: four floats.
template <class Rows>
void sums(const Rows& row, uint32_t count, const float (*n)[4], const float (*p)[4], uint32_t base, V3* N, V3* P) {
	for (uint32_t k = 0; k < count; ++k) {
		const float* nb0 = row(k, base);
		const float* nb1 = row(k, base + 1);
		const float* nb2 = row(k, base + 2);
		const float* r0 = row(k, 0);
		const float* r1 = row(k, 1);
		const float* r2 = row(k, 2);
		const float* r3 = row(k, 3);
		float nk[4], pk[4];
		for (int j = 0; j < 4; ++j) {
			nk[j] = ((nb0[j] * n[k][0]) + (nb1[j] * n[k][1])) + (nb2[j] * n[k][2]);
			pk[j] = (((r0[j] * p[k][0]) + (r1[j] * p[k][1])) + (r2[j] * p[k][2])) + (r3[j] * p[k][3]);
		}
		if (k == 0) {
			*N = V3{nk[0], nk[1], nk[2], nk[3]};
			*P = V3{pk[0], pk[1], pk[2], pk[3]};
		} else {
			*N = V3{N->x + nk[0], N->y + nk[1], N->z + nk[2], N->w + nk[3]};
			*P = V3{P->x + pk[0], P->y + pk[1], P->z + pk[2], P->w + pk[3]};
		}
	}
}

V3 light(const Consts& c, float mx, float my, float mz) {
	V3 o;
	float* out[3] = {&o.x, &o.y, &o.z};
	for (int j = 0; j < 3; ++j)
		*out[j] = (((c.vf[0][j] * mx) + (c.vf[1][j] * my)) + (c.vf[2][j] * mz)) + c.vf[3][j];
	return o;
}

Qw colour(const Consts& c, V3 col) {
	const float l = c.q0[3];
	return Qw{{toint(lim(col.x, l), 0), toint(lim(col.y, l), 0), toint(lim(col.z, l), 0), 128u}};
}

// Section 3.3: the screen position and the vertex's judgement.
struct Placed {
	uint32_t x, y, z, judge;
};
Placed place(const Consts& c, V3 P, float bias) {
	const float q1 = 1.0f / P.w;
	const float q2 = 1.0f / (P.w - bias);
	const float x = P.x * q1, y = P.y * q1, z = P.z * q2, zw = P.z * q1;
	const float gx = std::fma(x, c.q0[0], -1.0f), gy = std::fma(y, c.q0[1], -1.0f), gz = std::fma(zw, c.q0[2], -1.0f);
	uint32_t j = 0;
	if (gx > 1.0f) j |= 1u;
	if (gx < -1.0f) j |= 2u;
	if (gy > 1.0f) j |= 4u;
	if (gy < -1.0f) j |= 8u;
	if (gz > 1.0f) j |= 16u;
	if (gz < -1.0f) j |= 32u;
	return Placed{toint(x, 4), toint(y, 4), toint(z, 4), j};
}

enum class Prog { kDiffuse, kSpecular, kEnv };

// One vertex. `hist`: the CPU form's clip history H (updated), or, with gpu_form, the judgements
// of the two vertices before (H != 0 then means: any of the three judgements set). XYZF word 3:
// the ADC word or 16 (CPU form), 0 (GPU form).
template <class Rows>
void program(Prog prog, const Rows& row, uint32_t count, const float* stq, const float (*n)[4], const float (*p)[4],
             const Consts& c, bool gpu_form, uint32_t* hist, uint32_t* judge, SkinOut* out) {
	V3 N, P;
	sums(row, count, n, p, prog == Prog::kDiffuse ? 8u : 4u, &N, &P);
	const Placed at = place(c, P, stq[3]);
	uint32_t h;
	if (gpu_form) {
		h = *hist | at.judge;
	} else {
		h = ((*hist << 6) | at.judge) & 0x3ffffu;
		*hist = h;
	}
	if (judge) *judge = at.judge;
	out->xyz = Qw{{at.x, at.y, at.z, gpu_form ? 0u : (h != 0 ? c.adc : 16u)}};

	if (prog == Prog::kEnv) {
		const float len2 = std::fma(N.z, N.z, std::fma(N.x, N.x, N.y * N.y));
		const float q1 = 1.0f / P.w;
		const float rinv = 1.0f / std::sqrt(len2);
		const float* e = c.d[3];
		const float hx = std::fma(N.x, rinv, e[0]), hy = std::fma(N.y, rinv, e[1]), hz = std::fma(N.z, rinv, e[2]);
		const float sc = c.env_scale * q1;
		const float* E0 = c.e[0];
		const float* E1 = c.e[1];
		const float* E2 = c.e[2];
		const float u = std::fma(E2[0], hz, std::fma(E1[0], hy, std::fma(E0[0], hx, 1.0f)));
		const float v = std::fma(E2[1], hz, std::fma(E1[1], hy, std::fma(E0[1], hx, 1.0f)));
		out->stq = Qw{{f_out(u * sc), f_out(v * sc), f_out(q1), 0u}};
		out->rgba = Qw{{128u, 128u, 128u, 128u}};
		return;
	}

	out->stq = Qw{{f_word(stq[0]), f_word(stq[1]), f_word(stq[2]), f_word(stq[3])}};
	if (prog == Prog::kDiffuse) {
		out->rgba = colour(c, light(c, max0(N.x), max0(N.y), max0(N.z)));
		return;
	}

	// Specular (section 3.5).
	const float* D8 = c.d[0];
	const float* D9 = c.d[1];
	const float* D10 = c.d[2];
	float nl[3];
	for (int j = 0; j < 3; ++j) nl[j] = max0(((D8[j] * N.x) + (D9[j] * N.y)) + (D10[j] * N.z));
	out->rgba = colour(c, light(c, nl[0], nl[1], nl[2]));
	const float xy = std::fma(N.x, N.x, N.y * N.y);
	const float len2 = std::fma(N.z, N.z, xy);
	if (!(xy >= 0.0f) || h != 0) return;
	const float rinv = 1.0f / std::sqrt(len2);
	const float nn[3] = {N.x * rinv, N.y * rinv, N.z * rinv};
	const float* e = c.d[3];
	const float ne = std::fma(nn[2], e[2], std::fma(nn[0], e[0], nn[1] * e[1]));
	float r[3];
	for (int j = 0; j < 3; ++j) r[j] = std::fma(nn[j] + nn[j], ne, 0.0f - e[j]);
	const float L0 = D8[0], L1 = D9[0], L2 = D10[0];
	const float rl = std::fma(L2, r[2], std::fma(L0, r[0], L1 * r[1]));
	if (std::fma(L0, nn[0], L1 * nn[1]) < 0.0f) return;
	float s = rl * rl;
	const uint32_t more = ((c.power & 0xffu) - 1u) & 0xffffu;
	for (uint32_t i = 0; i < more; ++i) s = s * s;
	float m[3];
	for (int j = 0; j < 3; ++j) m[j] = max0(((D8[j] * nn[0]) + (D9[j] * nn[1])) + (D10[j] * nn[2]));
	m[0] = std::fma(s, c.spec, 0.0f + m[0]);
	out->rgba = colour(c, light(c, m[0], m[1], m[2]));
}

}  // namespace

void skin_vertex(SkinProgram prog, const Vu0Mem& m, SkinRegs& r, const SkinIn& in, SkinOut* out) {
	Prog p = Prog::kDiffuse;
	if (prog == SkinProgram::kEnvMap) p = Prog::kEnv;
	else if ((prog == SkinProgram::kSpecular || prog == SkinProgram::kUnused0750) && !r.spec_is_diffuse) p = Prog::kSpecular;
	Consts c;
	c.q0 = m.q(0);
	c.adc = m.w[4 + 3];
	c.env_scale = m.q(1)[2];
	for (uint32_t i = 0; i < 4; ++i) c.d[i] = m.q(8 + i);
	for (uint32_t i = 0; i < 3; ++i) c.e[i] = m.q(252 + i);
	c.vf[0] = r.vf8;
	c.vf[1] = r.vf9;
	c.vf[2] = r.vf10;
	c.vf[3] = r.vf11;
	c.spec = r.vf6[0];
	c.power = r.vi6;
	// Section 3.2: influence 0 always, then while the palette offset's low 16 bits are nonzero.
	uint32_t count = 1;
	while (count < 4 && (in.vi[count] & 0xffffu) != 0) ++count;
	auto row = [&](uint32_t k, uint32_t rr) { return m.q((in.vi[k] & 0xffffu) + rr); };
	program(p, row, count, in.stq, in.n, in.p, c, false, &r.clip, nullptr, out);
}

void skin_gpu_vertex(const GpuList& g, uint32_t s, uint32_t v, const float* bones, const GpuPass& pass, uint32_t before,
                     SkinOut* out, uint32_t* judge) {
	const GpuStrip& st = g.strips[s];
	const GpuVertex& in = g.verts[v];
	Prog p = st.prog == 3 ? Prog::kEnv : (st.prog == 1 && (pass.mode[0] & 1u) == 0) ? Prog::kSpecular : Prog::kDiffuse;
	Consts c;
	c.q0 = pass.q0;
	c.adc = f_word(pass.q1[3]);
	c.env_scale = pass.q1[2];
	for (uint32_t i = 0; i < 4; ++i) c.d[i] = pass.l[i];
	for (uint32_t i = 0; i < 3; ++i) c.e[i] = pass.env[i];
	for (uint32_t i = 0; i < 4; ++i) c.vf[i] = pass.vf[i];
	c.spec = st.spec;
	c.power = st.power;
	uint32_t count = 1;
	while (count < 4 && in.bone[count] != kNoBone) ++count;
	// A palette row of a bone: rows 0-3 are the bone's qwords 4-7, rows 4-7 its qwords 0-3, rows
	// 8-10 its qwords 8-10 (12 qwords per bone id).
	auto row = [&](uint32_t k, uint32_t rr) {
		const uint32_t q = rr < 4 ? rr + 4 : rr < 8 ? rr - 4 : rr;
		return bones + (size_t(in.bone[k]) * 12 + q) * 4;
	};
	uint32_t hist = before;
	program(p, row, count, in.stq, in.n, in.p, c, true, &hist, judge, out);
}

}  // namespace rt::native
