// SPDX-License-Identifier: GPL-3.0-or-later
//
// test_chars.cpp -- rt_native's CPU half on synthetic data only: the skinning programs against
// values computed by hand in this file, the record walk on a model built here, the GIF decode
// and the draw collector. The checks against the game are offline (rt-n12a-chars on a capture).
#include <cmath>
#include <cstring>
#include <vector>

#include "rt_native/chars.h"
#include "rt_native/chars_gpu.h"
#include "rt_test.h"

using namespace rt::native;

namespace {

void setq(Vu0Mem& m, uint32_t q, float x, float y, float z, float w) {
	const float v[4] = {x, y, z, w};
	std::memcpy(m.qu(q), v, 16);
}

// Clip scale 1/2048 (a guard band of +-2048 around the origin), colour limit 255, ADC word 0x8000.
Vu0Mem base_mem() {
	Vu0Mem m;
	setq(m, 0, 1.0f / 2048.0f, 1.0f / 2048.0f, 1.0f / 65536.0f, 255.0f);
	m.qu(1)[3] = 0x8000u;
	return m;
}

// A bone at palette qword `vi`: rows 0-3 the position matrix (scale and translation), rows 4-6 and
// 8-10 the normal matrices (identity).
void bone(Vu0Mem& m, uint32_t vi, float s, float tx, float ty, float tz) {
	setq(m, vi + 0, s, 0, 0, 0);
	setq(m, vi + 1, 0, s, 0, 0);
	setq(m, vi + 2, 0, 0, s, 0);
	setq(m, vi + 3, tx, ty, tz, 1);
	for (uint32_t base : {4u, 8u}) {
		setq(m, vi + base, 1, 0, 0, 0);
		setq(m, vi + base + 1, 0, 1, 0, 0);
		setq(m, vi + base + 2, 0, 0, 1, 0);
	}
}

SkinRegs lights() {
	SkinRegs r;
	const float l0[4] = {100, 0, 0, 0}, l1[4] = {0, 200, 0, 0}, l2[4] = {0, 0, 40, 0}, amb[4] = {10, 10, 10, 0};
	std::memcpy(r.vf8, l0, 16);
	std::memcpy(r.vf9, l1, 16);
	std::memcpy(r.vf10, l2, 16);
	std::memcpy(r.vf11, amb, 16);
	return r;
}

SkinIn vertex1(float px, float py, float pz, float nx, float ny, float nz) {
	SkinIn in;
	in.stq[0] = 0.25f;
	in.stq[1] = 0.5f;
	in.stq[2] = 1.0f;
	in.stq[3] = 0.0f;  // the depth bias word (nb in its low bits in the files; 0 here)
	in.nb = 1;
	in.vi[0] = 12;
	const float n[4] = {nx, ny, nz, 0}, p[4] = {px, py, pz, 1};
	std::memcpy(in.n[0], n, 16);
	std::memcpy(in.p[0], p, 16);
	return in;
}

}  // namespace

RT_TEST(skin_diffuse_one_bone) {
	Vu0Mem m = base_mem();
	bone(m, 12, 1.0f, 2048.0f, 2048.0f, 0.0f);
	SkinRegs r = lights();
	SkinOut o;
	skin_vertex(SkinProgram::kDiffuse, m, r, vertex1(100.0f, 50.0f, 1000.0f, 0.5f, 0.25f, -1.0f), &o);
	// Position (2148, 2098, 1000, 1): x and y in 12.4, z / (w - 0) = 1000 in 12.4, w = 16 (no ADC).
	RT_CHECK_EQ(o.xyz.w[0], 2148u * 16u);
	RT_CHECK_EQ(o.xyz.w[1], 2098u * 16u);
	RT_CHECK_EQ(o.xyz.w[2], 1000u * 16u);
	RT_CHECK_EQ(o.xyz.w[3], 16u);
	// Colour: 100 * 0.5 + 0 + 0 (n.z clamped to 0) + 10 = 60; 200 * 0.25 + 10 = 60; 10; alpha 128.
	RT_CHECK_EQ(o.rgba.w[0], 60u);
	RT_CHECK_EQ(o.rgba.w[1], 60u);
	RT_CHECK_EQ(o.rgba.w[2], 10u);
	RT_CHECK_EQ(o.rgba.w[3], 128u);
	// STQ is the record's q0.
	float s;
	std::memcpy(&s, &o.stq.w[0], 4);
	RT_CHECK(s == 0.25f);
	// Outside the guard band (x * 1/2048 - 1 > 1): ADC from the data word, for this and the next two vertices.
	skin_vertex(SkinProgram::kDiffuse, m, r, vertex1(5000.0f, 0.0f, 10.0f, 0, 0, 1), &o);
	RT_CHECK_EQ(o.xyz.w[3], 0x8000u);
	skin_vertex(SkinProgram::kDiffuse, m, r, vertex1(0.0f, 0.0f, 10.0f, 0, 0, 1), &o);
	RT_CHECK_EQ(o.xyz.w[3], 0x8000u);
	skin_vertex(SkinProgram::kDiffuse, m, r, vertex1(0.0f, 0.0f, 10.0f, 0, 0, 1), &o);
	RT_CHECK_EQ(o.xyz.w[3], 0x8000u);
	skin_vertex(SkinProgram::kDiffuse, m, r, vertex1(0.0f, 0.0f, 10.0f, 0, 0, 1), &o);
	RT_CHECK_EQ(o.xyz.w[3], 16u);
}

RT_TEST(skin_two_bones_sum) {
	Vu0Mem m = base_mem();
	bone(m, 12, 1.0f, 2000.0f, 2000.0f, 0.0f);
	bone(m, 24, 2.0f, 2100.0f, 2000.0f, 0.0f);
	SkinRegs r = lights();
	SkinIn in = vertex1(10.0f, 10.0f, 300.0f, 0, 1, 0);
	// Weights 0.25 and 0.75: positions stored pre-weighted, w = the weight.
	in.nb = 2;
	in.vi[1] = 24;
	const float p0[4] = {2.5f, 2.5f, 75.0f, 0.25f}, p1[4] = {7.5f, 7.5f, 225.0f, 0.75f};
	const float n1[4] = {0, 1, 0, 0};
	std::memcpy(in.p[0], p0, 16);
	std::memcpy(in.p[1], p1, 16);
	std::memcpy(in.n[1], n1, 16);
	SkinOut o;
	skin_vertex(SkinProgram::kDiffuse, m, r, in, &o);
	// x = 2.5 + 0.25 * 2000 + 2 * 7.5 + 0.75 * 2100 = 2092.5; y = 2.5 + 500 + 15 + 1500 = 2017.5;
	// z = 75 + 450 = 525; w = 1.
	RT_CHECK_EQ(o.xyz.w[0], uint32_t(2092.5 * 16));
	RT_CHECK_EQ(o.xyz.w[1], uint32_t(2017.5 * 16));
	RT_CHECK_EQ(o.xyz.w[2], 525u * 16u);
	// Normals summed: (0, 2, 0): green 200 * 2 + 10 = 410, clamped to the limit 255.
	RT_CHECK_EQ(o.rgba.w[1], 255u);
	RT_CHECK_EQ(o.rgba.w[0], 10u);
}

RT_TEST(skin_envmap_coordinates) {
	Vu0Mem m = base_mem();
	bone(m, 12, 1.0f, 0.0f, 0.0f, 0.0f);
	setq(m, 3 + 12, 0, 0, 0, 2);  // w = 2 for the divide
	setq(m, 11, 0, 0, 1, 0);      // eye vector
	setq(m, 252, 0.5f, 0, 0, 0);  // environment matrix rows
	setq(m, 253, 0, 0.5f, 0, 0);
	setq(m, 254, 0.25f, 0.25f, 0, 0);
	m.qu(1)[2] = 0;
	float scale = 0.5f;
	std::memcpy(&m.qu(1)[2], &scale, 4);
	SkinRegs r = lights();
	SkinOut o;
	skin_vertex(SkinProgram::kEnvMap, m, r, vertex1(100, 100, 100, 3, 0, 4), &o);
	// n / |n| = (0.6, 0, 0.8); h = e + n = (0.6, 0, 1.8); u = 1 + 0.5 * 0.6 + 0.25 * 1.8 = 1.75,
	// v = 1 + 0 + 0.25 * 1.8 = 1.45; times 0.5 / w (w = 2): 0.4375, 0.3625; q = 1 / w = 0.5.
	float s, t, q;
	std::memcpy(&s, &o.stq.w[0], 4);
	std::memcpy(&t, &o.stq.w[1], 4);
	std::memcpy(&q, &o.stq.w[2], 4);
	RT_CHECK(std::fabs(s - 0.4375f) < 1e-6f);
	RT_CHECK(std::fabs(t - 0.3625f) < 1e-6f);
	RT_CHECK(q == 0.5f);
	RT_CHECK_EQ(o.rgba.w[0], 128u);
	RT_CHECK_EQ(o.xyz.w[0], 50u * 16u);  // 100 / 2
}

RT_TEST(skin_specular_power) {
	Vu0Mem m = base_mem();
	bone(m, 12, 1.0f, 0.0f, 0.0f, 0.0f);
	setq(m, 8, 0, 0, 0, 0);  // light directions: light 0 along z (column x of rows 8-10)
	setq(m, 9, 0, 0, 0, 0);
	setq(m, 10, 1, 0, 0, 0);
	setq(m, 11, 0, 0, 1, 0);  // eye vector
	SkinRegs r = lights();
	r.vf6[0] = 2.0f;  // strength
	r.vi6 = 2;        // power 2^2
	SkinOut o;
	skin_vertex(SkinProgram::kSpecular, m, r, vertex1(10, 10, 10, 0.6f, 0, 0.8f), &o);
	// N.L0 = 0.8; r = 2 n (n.e) - e = (0.96, 0, 0.28); r.L0 = 0.28; 0.28^4 = 0.00614656;
	// red = 100 * (0.8 + 2 * 0.00614656) + 10 = 91.229 -> 91.
	RT_CHECK_EQ(o.rgba.w[0], 91u);
	RT_CHECK_EQ(o.rgba.w[1], 10u);
	// Facing away from light 0: no diffuse, but the specular term still applies (the skip tests
	// L0.x nn.x + L1.x nn.y, here 0): r = (-0.96, 0, 0.28), 0.28^4 * 2 * 100 + 10 = 11.2.
	skin_vertex(SkinProgram::kSpecular, m, r, vertex1(10, 10, 10, 0.6f, 0, -0.8f), &o);
	RT_CHECK_EQ(o.rgba.w[0], 11u);
	// L0.x nn.x + L1.x nn.y < 0 skips the specular term: N.L0 = -0.6 + 0.8 = 0.19999 in floats, red 29 (with the term it would be 72).
	setq(m, 8, 1, 0, 0, 0);
	skin_vertex(SkinProgram::kSpecular, m, r, vertex1(10, 10, 10, -0.6f, 0, 0.8f), &o);
	RT_CHECK_EQ(o.rgba.w[0], 29u);
}

namespace {
// The model of walk_strip_packet: bones at 0x8000, a mesh list at 0x1000 with a bone list and a
// group + strip entry (3 vertices).
std::vector<uint8_t> strip_model() {
	std::vector<uint8_t> ram(0x10000, 0);
	auto w32 = [&](uint32_t a, uint32_t v) { std::memcpy(&ram[a], &v, 4); };
	auto wf = [&](uint32_t a, float v) { std::memcpy(&ram[a], &v, 4); };
	// Bones at 0x8000: bone 1 = position matrix (q4-q7) identity + translation, normals identity.
	const uint32_t bones = 0x8000, b1 = bones + 0xc0;
	for (uint32_t i = 0; i < 3; ++i) {
		wf(b1 + 0x40 + 16 * i + 4 * i, 1.0f);  // q4-q6 diagonal
		wf(b1 + 16 * i + 4 * i, 1.0f);         // q0-q2 diagonal
		wf(b1 + 0x80 + 16 * i + 4 * i, 1.0f);  // q8-q10 diagonal
	}
	wf(b1 + 0x70, 1000.0f);  // q7: translation x, w = 1
	wf(b1 + 0x7c, 1.0f);
	// The mesh list at 0x1000: two entries.
	w32(0x1000, 2);
	w32(0x1004, 0x10);
	w32(0x1010, 0x2000);  // entry 0: the bone list (2 qwords)
	w32(0x1014, 2);
	w32(0x1018, 0);
	w32(0x101c, 0x3000);  // entry 1: group + strip
	w32(0x1020, 6 + 3 * 4);
	w32(0x1024, 6 + 3 * 3);
	// Bone list: one bone, id 1, into palette slot 0 (qword 12).
	w32(0x2000, 1);
	w32(0x200c, 0);
	w32(0x2010, 1);
	// Group header: tag NLOOP 1 NREG 2 REGS {A+D, CLAMP_2}; ALPHA_2 = 0x44; CLAMP_2 = 5; words 10-11 = 0 (0x0000).
	w32(0x3000, 1);
	w32(0x3004, 0x20000000);
	w32(0x3008, 0x9e);
	w32(0x300c, 1);
	w32(0x3010, 0x44);
	w32(0x3018, 0x43);
	w32(0x3020, 5);
	// Strip: tag NLOOP 1 NREG 1 REGS {TEX0_2}; TEX0; GIF tag PACKED PRE PRIM 0x21c NREG 3 {ST RGBAQ XYZF2}, 3 vertices, EOP.
	w32(0x3030, 1);
	w32(0x3034, 0x10000000);
	w32(0x3038, 7);
	w32(0x303c, 2);
	w32(0x3040, 0x1234);
	{
		const uint64_t tag = 3ull | (1ull << 15) | (1ull << 46) | (0x21cull << 47) | (3ull << 60);
		std::memcpy(&ram[0x3050], &tag, 8);
		w32(0x3058, 0x412);
	}
	for (uint32_t v = 0; v < 3; ++v) {
		const uint32_t a = 0x3060 + 64 * v;
		wf(a, 0.1f * float(v));
		wf(a + 4, 0.2f);
		wf(a + 8, 1.0f);
		w32(a + 12, 1);  // nb = 1
		w32(a + 16, 12);
		wf(a + 32 + 8, 1.0f);  // normal (0, 0, 1)
		wf(a + 48, float(v));  // position (v, 2v, 3v, 1)
		wf(a + 52, float(2 * v));
		wf(a + 56, float(3 * v) + 10.0f);
		wf(a + 60, 1.0f);
	}
	return ram;
}
}  // namespace

RT_TEST(walk_strip_packet) {
	std::vector<uint8_t> ram = strip_model();
	const uint32_t bones = 0x8000;
	const EeImage ee(ram.data(), ram.size());
	Vu0Mem m = base_mem();
	SkinRegs r = lights();
	std::vector<Qw> pk;
	WalkStats st;
	RT_CHECK(skin_mesh_list(ee, 0x1000, bones, m, r, pk, st));
	RT_CHECK(st.error.empty());
	RT_CHECK_EQ(st.strips, 1u);
	RT_CHECK_EQ(st.vertices, 3u);
	RT_CHECK_EQ(st.bone_lists, 1u);
	RT_CHECK_EQ(pk.size(), size_t(3 + 3 + 9));
	// Palette slot 0 row 3 is bone q7 (the translation).
	RT_CHECK(m.q(15)[0] == 1000.0f);
	// Vertex 2: x = 2 + 1000 = 1002 in 12.4; z = 16.
	RT_CHECK_EQ(pk[6 + 2 * 3 + 2].w[0], 1002u * 16u);
	RT_CHECK_EQ(pk[6 + 2 * 3 + 2].w[2], 16u * 16u);
	const std::vector<GsW> w = decode_gif(pk);
	// ALPHA_2, CLAMP_2, TEX0_2, PRIM, then ST RGBAQ XYZF2 x 3.
	RT_CHECK_EQ(w.size(), size_t(4 + 9));
	RT_CHECK_EQ(unsigned(w[0].reg), 0x43u);
	RT_CHECK_EQ(w[0].value, uint64_t(0x44));
	RT_CHECK_EQ(unsigned(w[1].reg), 0x09u);
	RT_CHECK_EQ(unsigned(w[2].reg), 0x07u);
	RT_CHECK_EQ(w[2].value, uint64_t(0x1234));
	RT_CHECK_EQ(unsigned(w[3].reg), 0x00u);
	RT_CHECK_EQ(w[3].value, uint64_t(0x21c));
	RT_CHECK_EQ(unsigned(w[6].reg), 0x04u);
}

// The static form of the list (chars_gpu.h) skins every vertex as the record walk does, and its
// marker stream holds the list's state writes with one marker per run. A second strip of the same
// state joins the run; a third with another TEX0 starts a new one.
RT_TEST(gpu_list_matches_walk) {
	std::vector<uint8_t> ram = strip_model();
	auto w32 = [&](uint32_t a, uint32_t v) { std::memcpy(&ram[a], &v, 4); };
	auto wf = [&](uint32_t a, float v) { std::memcpy(&ram[a], &v, 4); };
	// Entry 1 grows by two strips after the first (each 3 header qwords and 4 vertices of 4 qwords),
	// the first strip's EOP moves to the last.
	const uint32_t base = 0x3000;
	uint32_t a = base + 48 + 48 + 3 * 64;  // after the group header and the first strip
	{
		uint64_t tag = 0;
		std::memcpy(&tag, &ram[base + 0x50], 8);
		tag &= ~(1ull << 15);
		std::memcpy(&ram[base + 0x50], &tag, 8);
	}
	for (uint32_t k = 0; k < 2; ++k) {
		w32(a, 1);
		w32(a + 4, 0x10000000);
		w32(a + 8, 7);
		w32(a + 12, 2);
		w32(a + 16, k == 0 ? 0x1234 : 0x5678);  // the same TEX0, then another
		const uint64_t tag = 4ull | (k == 1 ? 1ull << 15 : 0) | (1ull << 46) | (0x21cull << 47) | (3ull << 60);
		std::memcpy(&ram[a + 32], &tag, 8);
		w32(a + 40, 0x412);
		a += 48;
		for (uint32_t v = 0; v < 4; ++v, a += 64) {
			wf(a, 0.05f * float(v));
			wf(a + 4, 0.3f);
			wf(a + 8, 1.0f);
			w32(a + 12, 1);
			w32(a + 16, 12);
			wf(a + 32, 0.6f);
			wf(a + 36, 0.8f);
			wf(a + 48, float(v) * 3.0f + float(k));
			wf(a + 52, float(v & 1) * 5.0f);
			wf(a + 56, 20.0f + float(v));
			wf(a + 60, 1.0f);
		}
	}
	const uint32_t qwc = (a - base) / 16;
	w32(0x1020, qwc);
	w32(0x1024, 6 + 3 * 3 + 2 * (3 + 3 * 4));
	const EeImage ee(ram.data(), ram.size());
	const uint32_t bones = 0x8000;

	Vu0Mem m = base_mem();
	SkinRegs r = lights();
	const GpuPass pass = gpu_pass_from(m, r);
	std::vector<Qw> pk;
	WalkStats st;
	RT_CHECK(skin_mesh_list(ee, 0x1000, bones, m, r, pk, st));
	RT_CHECK(st.error.empty());

	GpuList g;
	RT_CHECK(build_gpu_list(ee, 0x1000, &g));
	RT_CHECK(g.stats.error.empty());
	RT_CHECK_EQ(g.verts.size(), size_t(3 + 4 + 4));
	RT_CHECK_EQ(g.strips.size(), size_t(3));
	RT_CHECK_EQ(g.tris.size(), size_t(1 + 2 + 2));
	RT_CHECK_EQ(g.runs.size(), size_t(2));
	RT_CHECK_EQ(g.runs[0].strips, 2u);
	RT_CHECK_EQ(g.runs[0].tris, 3u);
	RT_CHECK_EQ(g.runs[1].first_tri, 3u);
	RT_CHECK_EQ(g.packet_qwords, uint32_t(pk.size()));
	RT_CHECK_EQ(g.max_bone, 1u);
	RT_CHECK_EQ(g.slot_bone[0], 1);
	RT_CHECK_EQ(g.verts[0].bone[0], 1u);
	RT_CHECK_EQ(g.verts[0].bone[1], kNoBone);
	RT_CHECK_EQ(g.key, gpu_list_key(ee, 0x1000));

	// Every vertex: the same three qwords as the walk's packet (ADC word aside).
	std::vector<float> bf(2 * 48);
	std::memcpy(bf.data(), &ram[bones], bf.size() * 4);
	std::vector<uint32_t> judge(g.verts.size(), 0);
	size_t same = 0, n = 0;
	for (uint32_t s = 0; s < g.strips.size(); ++s) {
		const uint32_t first = g.strips[s].first;
		const uint32_t last = s + 1 < g.strips.size() ? g.strips[s + 1].first : uint32_t(g.verts.size());
		for (uint32_t v = first; v < last; ++v) {
			SkinOut o;
			const uint32_t before = (v >= 1 ? judge[v - 1] : 0u) | (v >= 2 ? judge[v - 2] : 0u);
			skin_gpu_vertex(g, s, v, bf.data(), pass, before, &o, &judge[v]);
			const uint32_t q = g.packet_first[s] + 3 * (v - first);
			bool eq = std::memcmp(o.stq.w, pk[q].w, 16) == 0 && std::memcmp(o.rgba.w, pk[q + 1].w, 16) == 0 &&
			          std::memcmp(o.xyz.w, pk[q + 2].w, 12) == 0;
			same += eq;
			++n;
		}
	}
	RT_CHECK_EQ(same, n);

	// The marker stream: ALPHA_2, CLAMP_2, TEX0_2, PRIM, marker 0, TEX0_2, marker 1.
	RT_CHECK_EQ(g.ad.size(), size_t(7));
	RT_CHECK_EQ(g.ad[0].w[2], 0x43u);
	RT_CHECK_EQ(g.ad[1].w[2], 0x09u);
	RT_CHECK_EQ(g.ad[2].w[2], 0x07u);
	RT_CHECK_EQ(g.ad[3].w[2], 0x00u);
	RT_CHECK_EQ(g.ad[3].w[0], 0x21cu);
	uint32_t seq = 9, run = 9;
	RT_CHECK_EQ(g.ad[4].w[2], kMarkerReg);
	RT_CHECK(marker_parse(uint64_t(g.ad[4].w[0]) | uint64_t(g.ad[4].w[1]) << 32, &seq, &run));
	RT_CHECK_EQ(run, 0u);
	RT_CHECK_EQ(g.ad[5].w[2], 0x07u);
	RT_CHECK_EQ(g.ad[5].w[0], 0x5678u);
	RT_CHECK(marker_parse(uint64_t(g.ad[6].w[0]) | uint64_t(g.ad[6].w[1]) << 32, &seq, &run));
	RT_CHECK_EQ(run, 1u);
}

// The character select's VU0 overlay holds a copy of the diffuse program at 0x0250: with it in
// micro memory (spec_is_diffuse_overlay), a specular group's strips skin as diffuse ones, in the
// walk and in the GPU form.
RT_TEST(specular_group_with_diffuse_overlay) {
	std::vector<uint8_t> micro(4096, 0);
	for (uint32_t i = 0; i < 8; ++i) micro[i] = micro[0x250 + i] = uint8_t(0x10 + i);
	RT_CHECK(spec_is_diffuse_overlay(micro.data()));
	micro[0x250] ^= 1u;
	RT_CHECK(!spec_is_diffuse_overlay(micro.data()));

	std::vector<uint8_t> ram = strip_model();
	const EeImage ee(ram.data(), ram.size());
	const uint32_t bones = 0x8000;
	Vu0Mem m = base_mem();
	SkinRegs r = lights();
	std::vector<Qw> diffuse;
	WalkStats st;
	RT_CHECK(skin_mesh_list(ee, 0x1000, bones, m, r, diffuse, st));
	RT_CHECK_EQ(st.by_program[0], 3u);

	// The group now asks for 0x0250 (words 10-11: specular constant and power).
	const float spec = 0.5f;
	std::memcpy(&ram[0x3028], &spec, 4);
	const EeImage ee2(ram.data(), ram.size());
	m = base_mem();
	r = lights();
	r.spec_is_diffuse = true;
	std::vector<Qw> pk;
	WalkStats st2;
	RT_CHECK(skin_mesh_list(ee2, 0x1000, bones, m, r, pk, st2));
	RT_CHECK_EQ(st2.by_program[0], 3u);
	RT_CHECK_EQ(st2.by_program[1], 0u);
	RT_CHECK_EQ(pk.size(), diffuse.size());
	// The vertices (after the group's and the strip's three header qwords each) as the diffuse walk's.
	RT_CHECK(std::memcmp(pk.data() + 6, diffuse.data() + 6, 16 * (pk.size() - 6)) == 0);

	GpuList g;
	RT_CHECK(build_gpu_list(ee2, 0x1000, &g));
	RT_CHECK_EQ(g.strips[0].prog, 1u);
	const GpuPass pass = gpu_pass_from(base_mem(), r);
	RT_CHECK_EQ(pass.mode[0], 1u);
	std::vector<float> bf(2 * 48);
	std::memcpy(bf.data(), &ram[bones], bf.size() * 4);
	for (uint32_t v = 0; v < 3; ++v) {
		SkinOut o;
		uint32_t judge = 0;
		skin_gpu_vertex(g, 0, v, bf.data(), pass, 0, &o, &judge);
		const uint32_t q = g.packet_first[0] + 3 * v;
		RT_CHECK(std::memcmp(o.rgba.w, pk[q + 1].w, 16) == 0);
	}
}

RT_TEST(decode_packed_tags) {
	std::vector<Qw> pk;
	const uint64_t tag = 2ull | (1ull << 15) | (2ull << 60);  // NLOOP 2, EOP, PACKED, NREG 2
	pk.push_back(Qw{{uint32_t(tag), uint32_t(tag >> 32), 0x42u, 0}});  // ST, RGBAQ? no: regs nibbles 2 and 4
	pk[0].w[2] = 0x12;  // ST then RGBAQ
	float s = 0.5f, t = 0.25f, q = 2.0f;
	Qw st;
	std::memcpy(&st.w[0], &s, 4);
	std::memcpy(&st.w[1], &t, 4);
	std::memcpy(&st.w[2], &q, 4);
	pk.push_back(st);
	pk.push_back(Qw{{1, 2, 3, 4}});
	pk.push_back(st);
	pk.push_back(Qw{{0x101, 5, 6, 7}});  // high bits of a PACKED colour are dropped
	const std::vector<GsW> w = decode_gif(pk);
	RT_CHECK_EQ(w.size(), size_t(4));
	RT_CHECK_EQ(unsigned(w[1].reg), 0x01u);
	RT_CHECK_EQ(w[1].value & 0xffffffffu, uint64_t(0x04030201u));
	uint32_t qb;
	std::memcpy(&qb, &q, 4);
	RT_CHECK_EQ(uint32_t(w[1].value >> 32), qb);
	RT_CHECK_EQ(w[3].value & 0xffffffffu, uint64_t(0x07060501u));
}

namespace {
GsW xyz(bool kick, uint32_t x, uint32_t y) { return GsW{uint8_t(kick ? 0x04 : 0x0c), uint64_t(x) | uint64_t(y) << 16 | 5ull << 32}; }
}  // namespace

RT_TEST(collector_strip_triangles) {
	DrawCollector dc(1);
	dc.write(GsW{0x1a, 1});
	dc.write(GsW{0x00, 0x21c});
	for (uint32_t i = 0; i < 4; ++i) dc.write(xyz(true, i * 16, (i & 1) * 16));
	RT_CHECK_EQ(dc.list().verts.size(), size_t(6));
	RT_CHECK_EQ(dc.list().kicked.size(), size_t(4));
	RT_CHECK_EQ(dc.list().runs.size(), size_t(1));
	RT_CHECK_EQ(dc.list().verts[3].x, 16u);  // the second triangle: vertices 1, 2, 3
	// Context 1 primitives are not collected by a context 2 collector.
	dc.write(GsW{0x00, 0x01c});
	for (uint32_t i = 0; i < 3; ++i) dc.write(xyz(true, i, i));
	RT_CHECK_EQ(dc.list().verts.size(), size_t(6));
}

RT_TEST(collector_adc_skips) {
	DrawCollector dc(1);
	dc.write(GsW{0x1a, 1});
	dc.write(GsW{0x00, 0x21c});
	dc.write(xyz(true, 0, 0));
	dc.write(xyz(true, 16, 0));
	dc.write(xyz(false, 0, 16));  // ADC: queued, no triangle
	dc.write(xyz(true, 16, 16));
	RT_CHECK_EQ(dc.list().verts.size(), size_t(3));
	RT_CHECK_EQ(dc.list().verts[0].x, 16u);
}

RT_TEST_MAIN()
