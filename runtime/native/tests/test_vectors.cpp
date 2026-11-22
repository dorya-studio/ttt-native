// SPDX-License-Identifier: GPL-3.0-or-later
//
// test_vectors.cpp -- the clean-room specification's test material (synthetic values only;
// vectors/convert.py made vectors/stage.txt and vectors/chars.txt from its examples/ folder):
//
//   stage_vectors   every word of the stage vertex program's output and its answer for the 20
//                   worked examples and 800 random records (round toward zero, denormals
//                   flushed), the other register words arbitrary; and every vertex computed alone
//                   (the per-vertex form) equal to the whole record;
//   skin_vectors    every word of the character programs' three qwords and the clip history for
//                   the 12 worked examples and 3,000 random vertices in both floating-point modes
//                   (the specular vectors also as the second specular form), and the GPU form's
//                   C++ twin (skin_gpu_vertex) on the same vertices with the rows as bones.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "rt_native/chars.h"
#include "rt_native/chars_gpu.h"
#include "rt_test.h"

extern "C" int rt_stage_vu1_0280_record(const void* regs, uint8_t* data, uint32_t rec, uint32_t out, uint32_t k);

using namespace rt::native;

namespace {

// Round toward zero with denormals flushed (Tier C), or the default IEEE mode.
struct FpMode {
	uint64_t saved = 0;
	explicit FpMode(bool tier_c) {
#if defined(__aarch64__)
		__asm__ __volatile__("mrs %0, fpcr" : "=r"(saved) : : "memory");
		const uint64_t t = tier_c ? (saved | (3ull << 22) | (1ull << 24)) : (saved & ~((3ull << 22) | (1ull << 24)));
		__asm__ __volatile__("msr fpcr, %0" : : "r"(t) : "memory");
#elif defined(__x86_64__)
		uint32_t m;
		__asm__ __volatile__("stmxcsr %0" : "=m"(m) : : "memory");
		saved = m;
		const uint32_t f = (3u << 13) | (1u << 15) | (1u << 6);
		const uint32_t t = tier_c ? (m | f) : (m & ~f);
		__asm__ __volatile__("ldmxcsr %0" : : "m"(t) : "memory");
#else
		(void)tier_c;
#endif
	}
	~FpMode() {
#if defined(__aarch64__)
		__asm__ __volatile__("msr fpcr, %0" : : "r"(saved) : "memory");
#elif defined(__x86_64__)
		const uint32_t m = uint32_t(saved);
		__asm__ __volatile__("ldmxcsr %0" : : "m"(m) : "memory");
#endif
	}
};

std::vector<std::string> lines_of(const char* name) {
	std::vector<std::string> out;
	std::ifstream f(std::string(RT_NATIVE_VECTORS_DIR) + "/" + name);
	std::string l;
	while (std::getline(f, l))
		if (!l.empty() && l[0] != '#') out.push_back(l);
	return out;
}

struct Words {
	std::istringstream in;
	explicit Words(const std::string& l) : in(l) {}
	uint32_t hex() {
		std::string t;
		in >> t;
		return uint32_t(std::strtoul(t.c_str(), nullptr, 16));
	}
	uint32_t dec() {
		std::string t;
		in >> t;
		return uint32_t(std::strtoul(t.c_str(), nullptr, 10));
	}
	std::string tok() {
		std::string t;
		in >> t;
		return t;
	}
};

uint32_t lcg(uint32_t& s) {
	s = s * 1664525u + 1013904223u;
	return s;
}

float f32(uint32_t u) {
	float f;
	std::memcpy(&f, &u, 4);
	return f;
}

}  // namespace

RT_TEST(stage_vectors) {
	const std::vector<std::string> cases = lines_of("stage.txt");
	if (cases.empty()) {
		std::printf("skip stage_vectors: no %s/stage.txt\n", RT_NATIVE_VECTORS_DIR);
		return;
	}
	RT_CHECK_EQ(cases.size(), size_t(820));
	const uint32_t regs_of[18] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 21, 28, 29, 30, 31};
	uint32_t seed = 12345, bad_words = 0, bad_returns = 0, bad_vertex = 0, words = 0;
	FpMode fp(true);
	for (size_t c = 0; c < cases.size(); ++c) {
		Words w(cases[c]);
		RT_CHECK(w.tok() == "s");
		const uint32_t ret = w.dec();
		uint32_t rg[164];
		for (uint32_t& x : rg) x = lcg(seed);  // the registers the program does not read: arbitrary
		rg[153] = w.hex();
		rg[144] = w.hex();
		rg[145] = w.hex();
		for (uint32_t r : regs_of)
			for (uint32_t l = 0; l < 4; ++l) rg[4 * r + l] = w.hex();
		std::vector<uint8_t> data(16384, 0);
		const uint32_t nrec = w.dec();
		for (uint32_t i = 0; i < 4 * nrec; ++i) {
			const uint32_t v = w.hex();
			std::memcpy(&data[4 * i], &v, 4);
		}
		const uint32_t nout = w.dec();
		std::vector<uint32_t> want(4 * nout);
		for (uint32_t& v : want) v = w.hex();
		const std::vector<uint8_t> image = data;
		const int r = rt_stage_vu1_0280_record(rg, data.data(), 0, 262, ~0u);
		bad_returns += uint32_t(r) != ret;
		for (uint32_t i = 0; i < 4 * nout; ++i) {
			uint32_t got;
			std::memcpy(&got, &data[16 * 262 + 4 * i], 4);
			++words;
			if (got != want[i]) {
				if (bad_words < 8) std::printf("stage case %zu word %u: got %08x want %08x\n", c, i, got, want[i]);
				++bad_words;
			}
		}
		// Each vertex alone (the GPU kernels' form): the same three qwords, the header with vertex 0.
		const uint32_t n = nout >= 5 ? (nout - 5) / 3 : 0;
		for (uint32_t k = 0; k < (n ? n : 1u); ++k) {
			std::vector<uint8_t> one = image;
			const int rk = rt_stage_vu1_0280_record(rg, one.data(), 0, 262, k);
			bad_returns += uint32_t(rk) != ret;
			if (k == 0 && std::memcmp(&one[16 * 262], &data[16 * 262], 16 * 5) != 0) ++bad_vertex;
			if (n && std::memcmp(&one[16 * (267 + 3 * k)], &data[16 * (267 + 3 * k)], 48) != 0) {
				if (bad_vertex < 8) std::printf("stage case %zu vertex %u alone differs\n", c, k);
				++bad_vertex;
			}
		}
	}
	std::printf("stage_vectors: %zu records, %u words, %u differ, %u answers differ, %u lone vertices differ\n", cases.size(),
	            words, bad_words, bad_returns, bad_vertex);
	RT_CHECK_EQ(bad_words, 0u);
	RT_CHECK_EQ(bad_returns, 0u);
	RT_CHECK_EQ(bad_vertex, 0u);
}

RT_TEST(skin_vectors) {
	const std::vector<std::string> cases = lines_of("chars.txt");
	if (cases.empty()) {
		std::printf("skip skin_vectors: no %s/chars.txt\n", RT_NATIVE_VECTORS_DIR);
		return;
	}
	RT_CHECK_EQ(cases.size(), size_t(3012));
	uint32_t seed = 777, bad = 0, bad_gpu = 0, runs = 0;
	for (size_t c = 0; c < cases.size(); ++c) {
		Words w(cases[c]);
		RT_CHECK(w.tok() == "c");
		const uint32_t prog = w.dec();
		SkinRegs r0;
		r0.vi6 = w.hex();
		r0.clip = w.hex();
		float* regs[5] = {r0.vf8, r0.vf9, r0.vf10, r0.vf11, r0.vf6};
		for (float* v : regs)
			for (int l = 0; l < 4; ++l) v[l] = f32(w.hex());
		Vu0Mem m;
		for (uint32_t& x : m.w) x = lcg(seed);  // the qwords the program does not read: arbitrary
		const uint32_t nd = w.dec();
		for (uint32_t i = 0; i < nd; ++i) {
			const uint32_t q = w.hex();
			for (int l = 0; l < 4; ++l) m.qu(q)[l] = w.hex();
		}
		const uint32_t nrec = w.dec();
		std::vector<uint32_t> rec(4 * nrec);
		for (uint32_t& v : rec) v = w.hex();
		uint32_t want[2][13];
		for (auto& o : want)
			for (uint32_t& v : o) v = w.hex();
		SkinIn in;
		for (int l = 0; l < 4; ++l) in.stq[l] = f32(rec[l]);
		for (int l = 0; l < 4; ++l) in.vi[l] = rec[4 + l];
		in.nb = (nrec - 2) / 2;
		for (uint32_t k = 0; k < in.nb && k < 4; ++k)
			for (int l = 0; l < 4; ++l) {
				in.n[k][l] = f32(rec[4 * (2 + 2 * k) + l]);
				in.p[k][l] = f32(rec[4 * (3 + 2 * k) + l]);
			}
		const SkinProgram progs[4] = {SkinProgram::kDiffuse, SkinProgram::kSpecular, SkinProgram::kEnvMap, SkinProgram::kUnused0750};
		for (int mode = 0; mode < 2; ++mode) {
			FpMode fp(mode == 0);
			for (int form = 0; form < (prog == 1 ? 2 : 1); ++form) {
				SkinRegs r = r0;
				SkinOut o;
				skin_vertex(form ? SkinProgram::kUnused0750 : progs[prog], m, r, in, &o);
				uint32_t got[13];
				std::memcpy(got, o.stq.w, 16);
				std::memcpy(got + 4, o.rgba.w, 16);
				std::memcpy(got + 8, o.xyz.w, 16);
				got[12] = r.clip;
				++runs;
				if (std::memcmp(got, want[mode], sizeof got) != 0) {
					if (bad < 8) {
						std::printf("skin case %zu (program %u, %s):", c, prog, mode ? "IEEE" : "Tier C");
						for (int i = 0; i < 13; ++i) std::printf(" %08x/%08x", got[i], want[mode][i]);
						std::printf("\n");
					}
					++bad;
				}
			}
			// The GPU form's C++ twin: influence k's rows as bone k, the history as `before`.
			GpuList g;
			GpuStrip st;
			st.prog = prog == 2 ? 3u : prog == 0 ? 0u : 1u;
			st.spec = r0.vf6[0];
			st.power = r0.vi6 & 0xffu;
			g.strips.push_back(st);
			GpuVertex v{};
			std::memcpy(v.stq, in.stq, 16);
			std::memcpy(v.n, in.n, sizeof v.n);
			std::memcpy(v.p, in.p, sizeof v.p);
			std::vector<float> bones(4 * 48, 0.0f);
			for (uint32_t k = 0; k < 4; ++k) {
				v.bone[k] = (k == 0 || (in.vi[k] & 0xffffu) != 0) ? k : kNoBone;
				for (uint32_t row = 0; row < 11; ++row) {
					const uint32_t q = row < 4 ? row + 4 : row < 8 ? row - 4 : row;
					std::memcpy(&bones[(k * 12 + q) * 4], m.q((in.vi[k] & 0xffffu) + row), 16);
				}
			}
			for (uint32_t k = 1; k < 4; ++k)
				if (v.bone[k - 1] == kNoBone) v.bone[k] = kNoBone;
			g.verts.push_back(v);
			SkinRegs rp = r0;
			const GpuPass pass = gpu_pass_from(m, rp);
			SkinOut o;
			uint32_t judge = 0;
			skin_gpu_vertex(g, 0, 0, bones.data(), pass, r0.clip & 0xfffu, &o, &judge);
			if (std::memcmp(o.stq.w, want[mode], 16) != 0 || std::memcmp(o.rgba.w, want[mode] + 4, 16) != 0 ||
			    std::memcmp(o.xyz.w, want[mode] + 8, 12) != 0 || judge != (want[mode][12] & 63u)) {
				if (bad_gpu < 8) std::printf("skin case %zu (program %u): the GPU form differs\n", c, prog);
				++bad_gpu;
			}
		}
	}
	std::printf("skin_vectors: %zu vertices, %u runs, %u differ, GPU form %u differ\n", cases.size(), runs, bad, bad_gpu);
	RT_CHECK_EQ(bad, 0u);
	RT_CHECK_EQ(bad_gpu, 0u);
}
