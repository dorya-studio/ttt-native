// SPDX-License-Identifier: GPL-3.0-or-later
//
// test_stage.cpp -- the stage meshes' static form (rt_native/stage_gpu.h) on a mesh built here:
// two starts (the last one's output stays pending), a strip record and an end record; the runs,
// triangles and kernel records the builder makes, and the kernel's CPU form (stage_vertex_cpu.c)
// copying the headers and answering as 0x0280 does.
#include <cstring>
#include <vector>

#include "rt_native/stage_gpu.h"
#include "rt_test.h"

using namespace rt::native;

namespace {

Qw qw(uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
	Qw q;
	q.w[0] = a;
	q.w[1] = b;
	q.w[2] = c;
	q.w[3] = d;
	return q;
}
Qw fq(float a, float b, float c, float d) {
	Qw q;
	const float v[4] = {a, b, c, d};
	std::memcpy(q.w, v, 16);
	return q;
}

// A record's six header qwords: flags, the PACKED tag {A+D, CLAMP_1, TEX0_1} (the game's), its three
// values (ALPHA_1 through A+D), and the strip tag (PRE, PRIM 0x1c, NLOOP n, ST RGBAQ XYZF2).
void header(std::vector<Qw>& img, uint32_t n, bool eop, uint64_t tex0) {
	img.push_back(qw(0, 0, 0, 0));
	img.push_back(qw(1, 3u << 28, 0x68e, 0));
	img.push_back(qw(0x44, 0, 0x42, 0));
	img.push_back(qw(0x3fc, 0, 0, 0));
	img.push_back(qw(uint32_t(tex0), uint32_t(tex0 >> 32), 0, 0));
	const uint64_t th = n | (eop ? 0x8000ull : 0) | (n ? (1ull << 46) | (0x1cull << 47) : 0) | (3ull << 60);
	img.push_back(qw(uint32_t(th), uint32_t(th >> 32), 0x412, 0));
}

struct Mesh {
	std::vector<StageStartCapture> starts;
	std::vector<Qw> packets;
	std::vector<uint32_t> kicks;
};

Mesh make_mesh() {
	Mesh m;
	StageStartCapture s0;
	s0.pc = 0x0280;
	header(s0.img, 3, false, 0x1111);
	for (int k = 0; k < 3; ++k) {
		s0.img.push_back(qw(128, 64, 32, 128));                    // colour
		s0.img.push_back(fq(0.5f, 0.25f, 1.0f, 0.0f));             // S, T
		s0.img.push_back(fq(0.0f, 0.0f, 1.0f, 0.0f));              // normal
		s0.img.push_back(fq(float(k), float(k & 1), 1.0f, 1.0f));  // position
	}
	header(s0.img, 0, true, 0x2222);
	s0.img.resize(kStageImage);
	StageStartCapture s1 = s0;  // (the last start: not drawn)
	m.starts = {s0, s1};
	// Kick 0: what VU1 held before (a null tag); kick 1: start 0's packet (the header copies,
	// vertices whose values the builder does not read).
	m.packets.push_back(qw(0x8000, 0, 0, 0));
	for (int j = 1; j <= 5; ++j) m.packets.push_back(s0.img[j]);
	for (int k = 0; k < 9; ++k) m.packets.push_back(qw(0, 0, 0, 0));
	for (int j = 1; j <= 5; ++j) m.packets.push_back(s0.img[18 + j]);
	m.kicks = {1, 19};
	return m;
}

}  // namespace

RT_TEST(stage_static_form) {
	const Mesh x = make_mesh();
	StageGpuMesh g;
	std::string why;
	RT_CHECK(build_stage_gpu(x.starts, x.packets, x.kicks, 0x7fff, &g, &why));
	RT_CHECK_EQ(g.starts, 1u);
	RT_CHECK_EQ(g.records, 2u);
	RT_CHECK_EQ(g.strips, 1u);
	RT_CHECK_EQ(g.verts, 3u);
	RT_CHECK_EQ(g.out_qwords, 19u);
	RT_CHECK_EQ(g.recs[0].size(), size_t(2));  // flags 0: the loop at 0x0458
	RT_CHECK_EQ(g.recs[0][1].vi5, 18u);
	RT_CHECK_EQ(g.recs[0][1].vi6, kStageImage + 14u);
	RT_CHECK_EQ(g.tris.size(), size_t(1));
	RT_CHECK_EQ(g.tris[0].q[0], 5u);
	RT_CHECK_EQ(g.tris[0].q[2], 11u);
	// One drawn run (a tag, ALPHA_1, CLAMP_1, TEX0_1, PRIM), then the end record's new TEX0 alone.
	RT_CHECK_EQ(g.runs.size(), size_t(2));
	RT_CHECK_EQ(g.runs[0].ad_n, 5u);
	RT_CHECK_EQ(g.runs[0].tris, 1u);
	RT_CHECK_EQ(g.runs[1].ad_n, 2u);
	RT_CHECK_EQ(g.runs[1].tris, 0u);
	RT_CHECK_EQ(g.ad[g.runs[1].ad_first + 1].w[2], 0x06u);
	RT_CHECK_EQ(g.ad[g.runs[1].ad_first + 1].w[0], 0x2222u);
	// A packet that does not match the records is refused.
	std::vector<Qw> bad = x.packets;
	bad[3].w[0] ^= 1;
	RT_CHECK(!build_stage_gpu(x.starts, bad, x.kicks, 0x7fff, &g, &why));
}

RT_TEST(stage_cpu_form) {
	const Mesh x = make_mesh();
	StageGpuMesh g;
	RT_CHECK(build_stage_gpu(x.starts, x.packets, x.kicks, 0x7fff, &g, nullptr));
	std::vector<uint32_t> regs(kStageRegsBytes / 4, 0);
	regs[(16 * 33) / 4 + 12] = 0x7fff;  // VI12 (0x0020's NLOOP mask)
	regs[(16 * 33) / 4 + 13] = 0x8000;  // VI13 (the ADC bit)
	std::vector<Qw> out;
	RT_CHECK_EQ(stage_cpu_run(g, regs.data(), &out, false), 0u);  // both records answer as their tags say
	// The kernels' per-vertex form writes the same packet.
	std::vector<Qw> pv;
	stage_cpu_run(g, regs.data(), &pv, true);
	RT_CHECK_EQ(pv.size(), out.size());
	RT_CHECK(std::memcmp(pv.data(), out.data(), 16 * out.size()) == 0);
	RT_CHECK_EQ(out.size(), size_t(19));
	for (int j = 0; j < 5; ++j) RT_CHECK(std::memcmp(out[j].w, x.packets[1 + j].w, 16) == 0);
	for (int j = 0; j < 5; ++j) RT_CHECK(std::memcmp(out[14 + j].w, x.packets[15 + j].w, 16) == 0);
}
