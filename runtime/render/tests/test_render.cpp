// SPDX-License-Identifier: GPL-3.0-or-later
//
// test_render.cpp -- rt_render on synthetic GIF streams built here (no game data): the packet
// front end against rt_gif's own decoder, the CPU half on the null backend (counters, the
// display copy, refusals per scene, targets and feedback, the texture cache's page stamps), and
// on Apple the Metal backend against SoftGs (the same packets through a real GifUnit) at 1x and
// a scaled frame (R7: on Windows the same cases on D3D11). The GPU cases pass with a "skip" line
// where no device opens. R2: markers
// and the native producers' draws, the large windows' tile updates, the skinned draw against the
// same triangles as packets.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <vector>

#include "rt_gif/gif.h"
#include "rt_gs/gs.h"
#include "rt_render/frontend.h"
#include "rt_render/render.h"
#include "rt_test.h"
#if RT_RENDER_TEST_ZSTD
#include <zstd.h>

#include <chrono>
#include <filesystem>
#include <thread>

#include "asset_pack.h"
#endif
#if RT_RENDER_TEST_NATIVE
#include "rt_native/chars_gpu.h"
#endif

using rt::gif::GifTag;
using rt::gif::Path;
using rt::gif::Qword;
namespace desc = rt::gif::desc;
namespace psm = rt::gs::psm;

namespace {

// ---- recording sink ----
struct Rec final : rt::gif::GsSink {
	struct W {
		uint8_t reg;
		uint64_t v;
		uint8_t path;
		uint32_t flags;
		bool operator==(const W& o) const { return reg == o.reg && v == o.v && path == o.path && flags == o.flags; }
	};
	std::vector<W> w;
	std::vector<Qword> img;
	int ends = 0;
	void gs_write(const rt::gif::GsWrite& x) override { w.push_back(W{x.reg, x.value, uint8_t(x.path), x.flags}); }
	void gs_image(Path, const Qword* d, size_t n) override { img.insert(img.end(), d, d + n); }
	void gs_packet_end(Path) override { ++ends; }
};

Qword ad(uint8_t reg, uint64_t v) { return Qword{v, reg}; }
uint64_t fbits(float f) {
	uint32_t u;
	std::memcpy(&u, &f, 4);
	return u;
}

std::vector<Qword> mixed_stream() {
	std::vector<Qword> s;
	// A+D: TEX0_1 with CLD 1 (T8: loads), TEX2_1 with CLD 4 (a new CBP: loads), TEXCLUT, TEST_1.
	s.push_back(GifTag::make(4, false, GifTag::kPacked, 1, desc::kAd));
	s.push_back(ad(0x06, (uint64_t(psm::kT8) << 20) | (uint64_t(0x300) << 37) | (uint64_t(1) << 61)));
	s.push_back(ad(0x16, (uint64_t(psm::kT8) << 20) | (uint64_t(0x310) << 37) | (uint64_t(4) << 61)));
	s.push_back(ad(0x1c, 0x12345));
	s.push_back(ad(0x47, 0x5a5a));
	// PACKED with PRE: RGBAQ, STQ, UV, FOG, XYZF2, XYZ2 (the second loop with ADC), NOP.
	s.push_back(GifTag::make(2, false, GifTag::kPacked, 7, 0xf54a321u, true, 0x16));
	for (int k = 0; k < 2; ++k) {
		s.push_back(Qword{uint64_t(10 + k) | (uint64_t(20) << 32), uint64_t(30) | (uint64_t(0x80) << 32)});
		s.push_back(Qword{fbits(0.25f) | (fbits(0.75f) << 32), fbits(2.0f)});
		s.push_back(Qword{uint64_t(16 * 3) | (uint64_t(16 * 5) << 32), 0});
		s.push_back(Qword{0, uint64_t(0x77) << 36});
		s.push_back(Qword{uint64_t(0x8000 + 16 * k) | (uint64_t(0x8000) << 32), (uint64_t(1234) << 4) | (uint64_t(0x40) << 36)});
		s.push_back(Qword{uint64_t(0x8100) | (uint64_t(0x8100) << 32), uint64_t(99) | (k ? (uint64_t(1) << 47) : 0)});
		s.push_back(Qword{0xdead, 0xbeef});
	}
	// REGLIST: three registers (PRIM, RGBAQ, XYZ2), nloop 1: two qwords, the last half unused.
	s.push_back(GifTag::make(1, false, GifTag::kReglist, 3, 0x510u));
	s.push_back(Qword{0x6, 0x11223344});
	s.push_back(Qword{uint64_t(0x8000) | (uint64_t(0x8000) << 16), 0xffff});
	// A tag with NLOOP 0, then IMAGE of five qwords ending the packet.
	s.push_back(GifTag::make(0, false, GifTag::kPacked, 1, desc::kAd));
	s.push_back(GifTag::make(5, true, GifTag::kImage, 0, 0));
	for (int k = 0; k < 5; ++k) s.push_back(Qword{uint64_t(k) * 0x0101010101010101ull, ~uint64_t(k)});
	return s;
}

void gif_decode(const std::vector<Qword>& s, Rec& out) {
	rt::gif::GsPrivRegs priv(&out);
	rt::gif::GifUnit gif(out, priv);
	gif.push(Path::P3, s.data(), s.size());
	gif.run();
}

RT_TEST(frontend_matches_rt_gif) {
	const std::vector<Qword> s = mixed_stream();
	Rec a, b;
	gif_decode(s, a);
	rt::render::PacketFrontEnd fe(b);
	fe.push(2, s.data(), s.size());
	RT_CHECK_EQ(b.w.size(), a.w.size());
	RT_CHECK(a.w == b.w);
	RT_CHECK_EQ(b.img.size(), size_t(5));
	RT_CHECK(a.img.size() == b.img.size() && std::memcmp(a.img.data(), b.img.data(), a.img.size() * sizeof(Qword)) == 0);
	RT_CHECK_EQ(uint64_t(b.ends), uint64_t(a.ends));
	// The CLUT-load flags came through (TEX0 CLD 1 and TEX2 CLD 4 with a new CBP).
	int loads = 0;
	for (const Rec::W& w : b.w) loads += (w.flags & rt::gif::kClutLoad) ? 1 : 0;
	RT_CHECK_EQ(uint64_t(loads), uint64_t(2));
}

RT_TEST(frontend_split_spans) {
	const std::vector<Qword> s = mixed_stream();
	Rec a;
	gif_decode(s, a);
	std::mt19937 rng(7);
	for (int round = 0; round < 20; ++round) {
		Rec b;
		rt::render::PacketFrontEnd fe(b);
		size_t at = 0;
		while (at < s.size()) {
			const size_t n = std::min(s.size() - at, size_t(1 + rng() % 4));
			fe.push(2, s.data() + at, n);
			at += n;
		}
		RT_CHECK(a.w == b.w);
		RT_CHECK(a.img.size() == b.img.size() && std::memcmp(a.img.data(), b.img.data(), a.img.size() * sizeof(Qword)) == 0);
	}
}

// ---- a scene builder (A+D packets) fed to SoftGs through a GifUnit and to rt_render through its
// front end ----
struct Scene {
	std::vector<Qword> pk;  // finished packets
	std::vector<Qword> cur;
	void w(uint8_t reg, uint64_t v) { cur.push_back(Qword{v, reg}); }
	void end() {
		if (cur.empty()) return;
		pk.push_back(GifTag::make(uint32_t(cur.size()), true, GifTag::kPacked, 1, desc::kAd));
		pk.insert(pk.end(), cur.begin(), cur.end());
		cur.clear();
	}
	void image(uint32_t dbp, uint32_t dbw, uint32_t dpsm, uint32_t x, uint32_t y, uint32_t ww, uint32_t hh,
	           const std::vector<uint8_t>& bytes) {
		w(0x50, (uint64_t(dbp) << 32) | (uint64_t(dbw) << 48) | (uint64_t(dpsm) << 56));
		w(0x51, (uint64_t(x) << 32) | (uint64_t(y) << 48));
		w(0x52, uint64_t(ww) | (uint64_t(hh) << 32));
		w(0x53, 0);
		end();
		std::vector<uint8_t> b = bytes;
		b.resize((b.size() + 15) & ~size_t(15), 0);
		pk.push_back(GifTag::make(uint32_t(b.size() / 16), true, GifTag::kImage, 0, 0));
		for (size_t i = 0; i < b.size(); i += 16) {
			Qword q;
			std::memcpy(&q.lo, &b[i], 8);
			std::memcpy(&q.hi, &b[i + 8], 8);
			pk.push_back(q);
		}
	}
	void frame(int ctx, uint32_t fbp, uint32_t fbw, uint32_t p) { w(uint8_t(0x4c + ctx), uint64_t(fbp) | (uint64_t(fbw) << 16) | (uint64_t(p) << 24)); }
	void scissor(int ctx, uint32_t x1, uint32_t y1) { w(uint8_t(0x40 + ctx), uint64_t(x1) << 16 | uint64_t(y1) << 48); }
	void xyz(uint32_t x16, uint32_t y16, uint32_t z) { w(0x05, uint64_t(x16) | (uint64_t(y16) << 16) | (uint64_t(z) << 32)); }
	void rgba(uint32_t c) { w(0x01, c | (uint64_t(0x3f800000u) << 32)); }
	void uv(uint32_t u16, uint32_t v16) { w(0x03, uint64_t(u16) | (uint64_t(v16) << 16)); }
};

constexpr uint32_t kPriv = 0x12000000u;

void display_fb0(rt::gif::GsPrivRegs& priv) {
	priv.write64(kPriv + 0x0000, 0x66 | 0x2);                                        // PMODE EN2
	priv.write64(kPriv + 0x0020, 0);                                                 // SMODE2: progressive
	priv.write64(kPriv + 0x0090, (uint64_t(10) << 9) | (uint64_t(psm::kCt24) << 15));  // DISPFB2 FBP 0 FBW 10
	priv.write64(kPriv + 0x00a0, (uint64_t(639) << 32) | (uint64_t(447) << 44));       // DISPLAY2 640x448
}

// The test scene: a cleared CT24 frame with Z16S, a T8 texture with a CT32 CLUT drawn by
// bilinear sprites with (Cs - Cd) As + Cd, Gouraud strips with a Z test and fog, an alpha test
// with FB_ONLY, a CT16S target drawn and read back as a texture with Cd (1 - As).
Scene test_scene() {
	Scene s;
	// The texture (64x64 T8 at block 0x3000) and its CLUT (CT32 CSM1 at 0x3800).
	std::vector<uint8_t> tex(64 * 64);
	for (int y = 0; y < 64; ++y)
		for (int x = 0; x < 64; ++x) tex[size_t(y) * 64 + x] = uint8_t((x * 4) ^ (y * 3));
	s.image(0x3000, 1, psm::kT8, 0, 0, 64, 64, tex);
	std::vector<uint8_t> clut(256 * 4);
	for (int i = 0; i < 256; ++i) {
		clut[size_t(i) * 4 + 0] = uint8_t(i);
		clut[size_t(i) * 4 + 1] = uint8_t(255 - i);
		clut[size_t(i) * 4 + 2] = uint8_t((i * 7) & 255);
		clut[size_t(i) * 4 + 3] = uint8_t(i < 128 ? 0x40 : 0x80);
	}
	s.image(0x3800, 1, psm::kCt32, 0, 0, 16, 16, clut);
	// Context 1: FB0 CT24 640x448, Z16S at 0xd2.
	s.frame(0, 0, 10, psm::kCt24);
	s.w(0x4e, 0xd2 | (uint64_t(psm::kZ16s & 0xf) << 24));
	s.scissor(0, 639, 447);
	s.w(0x18, 0);
	s.w(0x46, 1);  // COLCLAMP
	// Clear: an untextured sprite, Z written ALWAYS.
	s.w(0x47, (uint64_t(1) << 16) | (uint64_t(1) << 17));
	s.w(0x00, 6);
	s.rgba(0x00202830);
	s.xyz(0, 0, 0);
	s.xyz(640 * 16, 448 * 16, 0);
	// Textured bilinear sprites, blended.
	s.w(0x06, 0x3000 | (uint64_t(1) << 14) | (uint64_t(psm::kT8) << 20) | (uint64_t(6) << 26) | (uint64_t(6) << 30) |
	              (uint64_t(1) << 34) | (uint64_t(0x3800) << 37) | (uint64_t(1) << 61));
	s.w(0x14, (uint64_t(1) << 5) | (uint64_t(1) << 6));  // TEX1: bilinear
	s.w(0x08, 0);                                          // CLAMP: repeat
	s.w(0x42, 0x44 | (uint64_t(0) << 32));                 // ALPHA (Cs - Cd) As + Cd
	s.w(0x47, (uint64_t(1) << 16) | (uint64_t(1) << 17));
	s.w(0x00, 6 | (1 << 4) | (1 << 6) | (1 << 8));  // sprite, TME, ABE, FST
	for (int k = 0; k < 6; ++k) {
		const uint32_t x0 = uint32_t(20 + k * 100), y0 = uint32_t(30 + k * 11);
		s.rgba(0x80808080);
		s.uv(8 + uint32_t(k) * 3, 8);
		s.xyz(x0 * 16, y0 * 16, 0);
		s.uv(64 * 16 + 8, 64 * 16 + 8);
		s.xyz((x0 + 80 + uint32_t(k) * 7) * 16 + 8, (y0 + 90) * 16, 0);
	}
	// Gouraud strips with Z GEQUAL and fog.
	s.w(0x47, (uint64_t(1) << 16) | (uint64_t(2) << 17));
	s.w(0x3d, 0x406080);
	s.w(0x00, 4 | (1 << 3) | (1 << 5));
	for (int k = 0; k < 12; ++k) {
		s.rgba(0x80000000u | uint32_t(k * 20) | (uint32_t(255 - k * 20) << 8) | (0x40u << 16));
		s.w(0x0a, uint64_t(k * 21) << 56);
		s.w(0x04, uint64_t((40 + k * 45) * 16 + 5) | (uint64_t((200 + (k & 1) * 90) * 16 + 3) << 16) | (uint64_t(100 + k * 300) << 32) |
		               (uint64_t(k * 21) << 56));
	}
	// An alpha-tested textured strip: GEQUAL 0x80, FB_ONLY, Z GEQUAL.
	s.w(0x47, 1 | (uint64_t(5) << 1) | (uint64_t(0x80) << 4) | (uint64_t(1) << 12) | (uint64_t(1) << 16) | (uint64_t(2) << 17));
	s.w(0x14, 0);
	s.w(0x00, 4 | (1 << 4) | (1 << 8));
	for (int k = 0; k < 8; ++k) {
		s.rgba(0x80808080);
		s.uv(uint32_t(k * 8 * 16), uint32_t((k & 1) * 60 * 16));
		s.xyz(uint32_t((300 + k * 30) * 16), uint32_t((330 + (k & 1) * 100) * 16), 5000);
	}
	// A CT16S target (0x1ca, FBW 4) drawn with a sprite, then read as a texture onto FB0 with
	// Cd (1 - As) (the shadow receiver's blend).
	s.frame(0, 0x1ca, 4, psm::kCt16s);
	s.scissor(0, 255, 255);
	s.w(0x47, 0);
	s.w(0x4e, 0xd2 | (uint64_t(psm::kZ16s & 0xf) << 24) | (uint64_t(1) << 32));  // ZMSK
	s.w(0x00, 6);
	s.rgba(0x80000000);
	s.xyz(0, 0, 0);
	s.xyz(256 * 16, 256 * 16, 0);
	s.rgba(0x00ffffff);
	s.xyz(64 * 16, 64 * 16, 0);
	s.xyz(192 * 16, 160 * 16, 0);
	s.frame(0, 0, 10, psm::kCt24);
	s.scissor(0, 639, 447);
	s.w(0x4e, 0xd2 | (uint64_t(psm::kZ16s & 0xf) << 24));
	s.w(0x06, (0x1ca * 32) | (uint64_t(4) << 14) | (uint64_t(psm::kCt16s) << 20) | (uint64_t(8) << 26) | (uint64_t(8) << 30) |
	              (uint64_t(1) << 34) | (uint64_t(1) << 35));
	s.w(0x3b, 0x20 | (uint64_t(0x80) << 32));  // TEXA TA0 0x20, TA1 0x80
	s.w(0x42, 0x2 | (0x1 << 2) | (0x0 << 4) | (0x1 << 6));  // Cd (1 - As): ((0 - Cd) As >> 7) + Cd
	s.w(0x00, 6 | (1 << 4) | (1 << 6) | (1 << 8));
	s.rgba(0x80808080);
	s.uv(0, 0);
	s.xyz(380 * 16, 20 * 16, 0);
	s.uv(256 * 16, 256 * 16);
	s.xyz(636 * 16, 276 * 16, 0);
	s.end();
	return s;
}

struct Pair {
	rt::gs::SoftGs soft;
	rt::gif::GsPrivRegs priv{&soft};
	rt::gif::GifUnit gif{soft, priv};
	rt::render::Renderer ren;
	void feed(const std::vector<Qword>& pk) {
		gif.push(Path::P3, pk.data(), pk.size());
		gif.run();
		ren.packets(2, pk.data(), pk.size());
	}
	void display() {
		display_fb0(priv);
		for (uint32_t off : {0x0000u, 0x0020u, 0x0090u, 0x00a0u}) ren.gs_priv_write(off, priv.display_reg(off));
	}
	std::vector<uint8_t> soft_fb() {
		std::vector<uint8_t> v(640 * 448 * 4);
		for (int y = 0; y < 448; ++y)
			for (int x = 0; x < 640; ++x) {
				const uint32_t c = soft.read_pixel(psm::kCt32, 0, 10, x, y);
				uint8_t* d = &v[(size_t(y) * 640 + size_t(x)) * 4];
				d[0] = uint8_t(c);
				d[1] = uint8_t(c >> 8);
				d[2] = uint8_t(c >> 16);
				d[3] = 255;
			}
		return v;
	}
};

// RT_RENDER_TEST_DUMP=DIR: the two pictures as PPM files (debugging).
void dump(const char* name, const std::vector<uint8_t>& rgba, uint32_t w, uint32_t h) {
	const char* dir = std::getenv("RT_RENDER_TEST_DUMP");
	if (!dir) return;
	const std::string path = std::string(dir) + "/" + name + ".ppm";
	std::FILE* f = std::fopen(path.c_str(), "wb");
	if (!f) return;
	std::fprintf(f, "P6\n%u %u\n255\n", w, h);
	for (size_t i = 0; i < size_t(w) * h; ++i) std::fwrite(&rgba[i * 4], 1, 3, f);
	std::fclose(f);
}

double within8(const std::vector<uint8_t>& a, const rt::render::Frame& f, double* exact) {
	uint64_t n = 0, ok = 0, ex = 0;
	for (uint32_t y = 0; y < 448; ++y)
		for (uint32_t x = 0; x < 640; ++x) {
			const uint32_t fx = std::min(f.width - 1, uint32_t((x + 0.5) * f.width / 640));
			const uint32_t fy = std::min(f.height - 1, uint32_t((y + 0.5) * f.height / 448));
			const uint8_t* p = &a[(size_t(y) * 640 + x) * 4];
			const uint8_t* q = &f.rgba[(size_t(fy) * f.width + fx) * 4];
			int m = 0;
			for (int k = 0; k < 3; ++k) m = std::max(m, std::abs(int(p[k]) - int(q[k])));
			++n;
			ok += m <= 8;
			ex += m == 0;
		}
	*exact = double(ex) / double(n);
	return double(ok) / double(n);
}

rt::render::Options null_opt() {
	rt::render::Options o;
	o.backend = "null";
	return o;
}

// --gs-scale auto: a whole scale, the same in x and y; auto-exact the 4:3 picture 1:1.
RT_TEST(auto_scale_whole) {
	float sx = 0, sy = 0;
	rt::render::auto_scale(2560, 1440, &sx, &sy);
	RT_CHECK(sx == 3.0f && sy == 3.0f);  // 2560x1440: 3
	rt::render::auto_scale(2880, 1800, &sx, &sy);
	RT_CHECK(sx == 3.0f && sy == 3.0f);  // 2880x1800: 3
	rt::render::auto_scale(3840, 2160, &sx, &sy);
	RT_CHECK(sx == 4.0f && sy == 4.0f);  // 3840x2160: 4
	rt::render::auto_scale(640, 400, &sx, &sy);
	RT_CHECK(sx == 1.0f && sy == 1.0f);  // smaller than 640x448: 1
	rt::render::auto_scale(2560, 1440, &sx, &sy, false);
	RT_CHECK(sx == 3.0f && sy > 3.21f && sy < 3.22f);  // exact: 3 x 3.214
}

RT_TEST(null_counts_and_drops_copy) {
	rt::render::Renderer r;
	RT_CHECK(r.open(null_opt(), nullptr, nullptr));
	Scene s;
	s.frame(0, 0, 10, psm::kCt24);
	s.scissor(0, 639, 447);
	s.w(0x00, 6);
	s.xyz(0, 0, 0);
	s.xyz(640 * 16, 448 * 16, 0);
	s.frame(0, 0x8c, 10, psm::kCt24);  // the display copy: not drawn
	s.xyz(0, 0, 0);
	s.xyz(640 * 16, 224 * 16, 0);
	s.end();
	r.packets(2, s.pk.data(), s.pk.size());
	r.vsync(0);
	RT_CHECK_EQ(r.stats().prims, uint64_t(2));
	RT_CHECK_EQ(r.stats().sprites, uint64_t(1));
	RT_CHECK_EQ(r.stats().dropped_copy, uint64_t(1));
	RT_CHECK_EQ(r.stats().draws, uint64_t(1));
	RT_CHECK_EQ(r.stats().targets, uint64_t(1));
	RT_CHECK_EQ(r.refusal_total(), uint64_t(0));
}

RT_TEST(refusals_by_scene) {
	rt::render::Renderer r;
	RT_CHECK(r.open(null_opt(), nullptr, nullptr));
	r.set_scene(0x103);
	Scene s;
	s.frame(0, 0, 10, psm::kCt24);
	s.scissor(0, 639, 447);
	s.w(0x00, 0);  // a point
	s.xyz(16, 16, 0);
	s.w(0x47, uint64_t(1) << 14);  // DATE
	s.w(0x00, 6);
	s.xyz(0, 0, 0);
	s.xyz(32, 32, 0);
	s.w(0x7e, 0xa5);  // a native marker
	s.end();
	r.packets(2, s.pk.data(), s.pk.size());
	const auto& m = r.refusals();
	RT_CHECK(m.count(0x103) == 1);
	if (m.count(0x103)) {
		const auto& k = m.at(0x103);
		RT_CHECK(k.count("prim_point") && k.at("prim_point") == 1);
		RT_CHECK(k.count("date") && k.at("date") == 1);
		RT_CHECK(k.count("native_marker") && k.at("native_marker") == 1);
	}
	RT_CHECK_EQ(r.stats().refused_prims, uint64_t(2));
}

RT_TEST(targets_and_feedback) {
	rt::render::Renderer r;
	RT_CHECK(r.open(null_opt(), nullptr, nullptr));
	Scene s;
	s.frame(0, 0, 10, psm::kCt24);
	s.scissor(0, 639, 447);
	s.w(0x00, 6);
	s.xyz(0, 0, 0);
	s.xyz(640 * 16, 448 * 16, 0);
	// Read FB0 as CT24 while drawing into it: a copy first.
	s.w(0x06, 0 | (uint64_t(10) << 14) | (uint64_t(psm::kCt24) << 20) | (uint64_t(10) << 26) | (uint64_t(9) << 30));
	s.w(0x00, 6 | (1 << 4) | (1 << 8));
	s.uv(0, 0);
	s.xyz(0, 0, 0);
	s.uv(64 * 16, 64 * 16);
	s.xyz(64 * 16, 64 * 16, 0);
	// T8 from inside the target: another layout, refused.
	s.w(0x06, 0 | (uint64_t(10) << 14) | (uint64_t(psm::kT8) << 20) | (uint64_t(6) << 26) | (uint64_t(6) << 30));
	s.uv(0, 0);
	s.xyz(0, 0, 0);
	s.uv(16, 16);
	s.xyz(16, 16, 0);
	// An upload of CT32 pixels into the frame: the target takes them.
	s.end();
	s.image(0, 10, psm::kCt32, 8, 8, 4, 4, std::vector<uint8_t>(64, 0x55));
	r.packets(2, s.pk.data(), s.pk.size());
	r.vsync(0);
	RT_CHECK_EQ(r.stats().tex_from_target, uint64_t(1));
	RT_CHECK_EQ(r.stats().feedback_copies, uint64_t(1));
	RT_CHECK_EQ(r.stats().target_updates, uint64_t(1));
	RT_CHECK(r.refusals().count(0) && r.refusals().at(0).count("tex_target_layout"));
}

RT_TEST(texture_cache_stamps) {
	rt::render::Renderer r;
	RT_CHECK(r.open(null_opt(), nullptr, nullptr));
	auto draw = [](Scene& s) {
		s.w(0x06, 0x3000 | (uint64_t(1) << 14) | (uint64_t(psm::kT8) << 20) | (uint64_t(6) << 26) | (uint64_t(6) << 30) |
		              (uint64_t(0x3800) << 37) | (uint64_t(1) << 61));
		s.w(0x00, 6 | (1 << 4) | (1 << 8));
		s.uv(0, 0);
		s.xyz(0, 0, 0);
		s.uv(64 * 16, 64 * 16);
		s.xyz(64 * 16, 64 * 16, 0);
	};
	Scene s;
	s.frame(0, 0, 10, psm::kCt24);
	s.scissor(0, 639, 447);
	s.image(0x3000, 1, psm::kT8, 0, 0, 64, 64, std::vector<uint8_t>(4096, 3));
	draw(s);
	draw(s);
	s.end();
	s.image(0x3400, 1, psm::kT8, 0, 0, 64, 64, std::vector<uint8_t>(4096, 3));  // elsewhere: still valid
	draw(s);
	s.end();
	s.image(0x3000, 1, psm::kT8, 0, 0, 64, 64, std::vector<uint8_t>(4096, 9));  // over it: decoded again
	draw(s);
	s.end();
	r.packets(2, s.pk.data(), s.pk.size());
	r.vsync(0);
	RT_CHECK_EQ(r.stats().tex_decodes, uint64_t(2));
	RT_CHECK_EQ(r.stats().tex_hits, uint64_t(2));
	RT_CHECK_EQ(r.stats().clut_loads, uint64_t(4));
}

// R2: a marker write reaches the handler in stream order; HUD sprites drawn at it go through the
// sprite path with the state the stream left.
RT_TEST(markers_and_sprites) {
	rt::render::Renderer r;
	RT_CHECK(r.open(null_opt(), nullptr, nullptr));
	std::vector<uint64_t> seen;
	r.set_marker_handler([&](uint64_t v) {
		seen.push_back(v);
		rt::render::ExtSprite sp[2];
		for (int k = 0; k < 2; ++k) {
			sp[k].x0 = (100 + 40 * k) * 16;
			sp[k].y0 = 100 * 16;
			sp[k].x1 = (130 + 40 * k) * 16;
			sp[k].y1 = 140 * 16;
			sp[k].rgba = 0x80808080u;
		}
		r.draw_sprites(sp, 2);
	});
	Scene s;
	s.frame(0, 0, 10, psm::kCt24);
	s.scissor(0, 639, 447);
	s.w(0x00, 6);
	s.w(0x7e, 0xa7ull << 56 | 5);
	s.end();
	r.packets(2, s.pk.data(), s.pk.size());
	r.vsync(0);
	RT_CHECK_EQ(uint64_t(seen.size()), uint64_t(1));
	RT_CHECK(!seen.empty() && seen[0] == (0xa7ull << 56 | 5));
	RT_CHECK_EQ(r.stats().markers, uint64_t(1));
	RT_CHECK_EQ(r.stats().ext_sprites, uint64_t(2));
	RT_CHECK_EQ(r.stats().sprites, uint64_t(2));
	RT_CHECK_EQ(r.stats().draws, uint64_t(1));  // (one batch)
	RT_CHECK_EQ(r.refusal_total(), uint64_t(0));
}

// R2: a large texture window (TTT's 1024x1024 2D windows) is brought up to date by the page tiles
// whose bytes changed; the same bytes written again decode nothing.
RT_TEST(texture_tiles) {
	rt::render::Renderer r;
	RT_CHECK(r.open(null_opt(), nullptr, nullptr));
	auto draw = [](Scene& s) {
		// T8 1024x1024 at block 0x2000, TBW 16, CLAMP.
		s.w(0x06, 0x2000 | (uint64_t(16) << 14) | (uint64_t(psm::kT8) << 20) | (uint64_t(10) << 26) | (uint64_t(10) << 30) |
		              (uint64_t(0x3800) << 37) | (uint64_t(1) << 61));
		s.w(0x08, 1 | (1 << 2));
		s.w(0x00, 6 | (1 << 4) | (1 << 8));
		s.uv(0, 0);
		s.xyz(0, 0, 0);
		s.uv(64 * 16, 64 * 16);
		s.xyz(64 * 16, 64 * 16, 0);
	};
	Scene s;
	s.frame(0, 0, 10, psm::kCt24);
	s.scissor(0, 639, 447);
	s.image(0x2000, 16, psm::kT8, 0, 0, 64, 64, std::vector<uint8_t>(4096, 3));
	draw(s);
	s.end();
	s.image(0x2000, 16, psm::kT8, 200, 300, 16, 16, std::vector<uint8_t>(256, 7));  // inside it: one tile
	draw(s);
	s.end();
	s.image(0x2000, 16, psm::kT8, 200, 300, 16, 16, std::vector<uint8_t>(256, 7));  // the same again
	draw(s);
	s.end();
	r.packets(2, s.pk.data(), s.pk.size());
	r.vsync(0);
	RT_CHECK_EQ(r.stats().tex_decodes, uint64_t(1));
	RT_CHECK_EQ(r.stats().tex_tile_updates, uint64_t(1));
	RT_CHECK_EQ(r.stats().tex_tiles, uint64_t(1));
	// R4: the same bytes again leave the pages' stamps as they were (LocalMemory), so the texture
	// is not even checked.
	RT_CHECK_EQ(r.stats().tex_same, uint64_t(0));
	RT_CHECK_EQ(r.memory().stats().unchanged, uint64_t(1));
}

#if RT_RENDER_TEST_NATIVE
// R2: a fighter's run drawn from the list's static arrays (Renderer::draw_skinned: the vertex
// stage skins on the GPU) against the same triangles sent as GIF packets, their vertices made by
// rt_native's C++ form of that stage (skin_gpu_vertex): the two pictures are equal.
RT_TEST(metal_skinned_matches_packets) {
	namespace nat = rt::native;
	nat::GpuList L;
	L.key = 1;
	nat::GpuStrip st;
	st.prog = 0;
	st.first = 0;
	L.strips.push_back(st);
	const float pos[6][3] = {{100.25f, 60.5f, 3000}, {180.75f, 70.0f, 4000}, {110.0f, 190.25f, 5000},
	                         {200.5f, 210.0f, 2000}, {130.0f, 300.75f, 6000}, {260.25f, 280.5f, 3500}};
	const float nrm[6][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}, {0.5f, 0.5f, 0}, {0.2f, 0.3f, 0.5f}, {0.7f, 0, 0.7f}};
	for (int i = 0; i < 6; ++i) {
		nat::GpuVertex v{};
		v.stq[0] = 0.1f + 0.13f * float(i);
		v.stq[1] = 0.05f + 0.11f * float(i % 3);
		v.stq[2] = 1.0f;
		for (int k = 0; k < 3; ++k) v.n[0][k] = nrm[i][k];
		for (int k = 0; k < 3; ++k) v.p[0][k] = pos[i][k];
		v.p[0][3] = 1.0f;
		v.bone[0] = 0;
		v.bone[1] = v.bone[2] = v.bone[3] = nat::kNoBone;
		L.verts.push_back(v);
	}
	for (uint32_t i = 2; i < 6; ++i) L.tris.push_back(nat::GpuTri{{i - 2, i - 1, i}, 0});
	nat::GpuRun run;
	run.first_tri = 0;
	run.tris = uint32_t(L.tris.size());
	run.strips = 1;
	L.runs.push_back(run);
	// One bone: qwords 4-7 the screen matrix (palette rows 0-3: X, Y, Z, W), 0-3 the rotation,
	// 8-10 the normals' light rows (identity).
	std::vector<float> bones(48, 0.0f);
	auto q = [&](int qw, float a, float b, float c, float d) {
		bones[size_t(qw) * 4 + 0] = a;
		bones[size_t(qw) * 4 + 1] = b;
		bones[size_t(qw) * 4 + 2] = c;
		bones[size_t(qw) * 4 + 3] = d;
	};
	q(4, 1, 0, 0, 0);
	q(5, 0, 1, 0, 0);
	q(6, 0, 0, 1, 0);
	q(7, 2048, 2048, 0, 1);
	q(8, 1, 0, 0, 0);
	q(9, 0, 1, 0, 0);
	q(10, 0, 0, 1, 0);
	nat::GpuPass pass{};
	pass.q0[0] = pass.q0[1] = pass.q0[2] = 1.0f / 4096.0f;
	pass.q0[3] = 255.0f;
	const float vf[4][4] = {{100, 20, 0, 0}, {0, 100, 30, 0}, {40, 0, 100, 0}, {10, 10, 10, 0}};
	std::memcpy(pass.vf, vf, sizeof vf);

	// The GS state of the run: FB0 CT24 with Z16S GEQUAL, the T8 texture of test_scene, STQ, IIP.
	auto state = [](Scene& s) {
		std::vector<uint8_t> tex(64 * 64);
		for (int y = 0; y < 64; ++y)
			for (int x = 0; x < 64; ++x) tex[size_t(y) * 64 + x] = uint8_t((x * 4) ^ (y * 3));
		s.image(0x3000, 1, psm::kT8, 0, 0, 64, 64, tex);
		std::vector<uint8_t> clut(256 * 4);
		for (int i = 0; i < 256; ++i) {
			clut[size_t(i) * 4 + 0] = uint8_t(i);
			clut[size_t(i) * 4 + 1] = uint8_t(255 - i);
			clut[size_t(i) * 4 + 2] = uint8_t((i * 7) & 255);
			clut[size_t(i) * 4 + 3] = 0x80;
		}
		s.image(0x3800, 1, psm::kCt32, 0, 0, 16, 16, clut);
		s.frame(0, 0, 10, psm::kCt24);
		s.w(0x4e, 0xd2 | (uint64_t(psm::kZ16s & 0xf) << 24));
		s.scissor(0, 639, 447);
		s.w(0x18, 0x8000 | (uint64_t(0x8000) << 32));  // XYOFFSET 2048, 2048
		s.w(0x47, (uint64_t(1) << 16) | (uint64_t(2) << 17));
		s.w(0x06, 0x3000 | (uint64_t(1) << 14) | (uint64_t(psm::kT8) << 20) | (uint64_t(6) << 26) | (uint64_t(6) << 30) |
		              (uint64_t(0x3800) << 37) | (uint64_t(1) << 61));
		s.w(0x08, 0);
		s.w(0x00, 4 | (1 << 3) | (1 << 4));  // strip, IIP, TME (STQ)
		s.end();
	};
	rt::render::Renderer a, b;
	std::string err;
	if (!a.open(rt::render::Options{}, nullptr, &err) || !b.open(rt::render::Options{}, nullptr, &err)) {
		std::printf("skip metal_skinned_matches_packets: %s\n", err.c_str());
		return;
	}
	// a: the packets.
	Scene sa;
	state(sa);
	for (uint32_t i = 0; i < 6; ++i) {
		nat::SkinOut o;
		uint32_t judge = 0;
		nat::skin_gpu_vertex(L, 0, i, bones.data(), pass, 0, &o, &judge);
		sa.w(0x02, uint64_t(o.stq.w[0]) | (uint64_t(o.stq.w[1]) << 32));
		sa.w(0x01, (o.rgba.w[0] & 255) | ((o.rgba.w[1] & 255) << 8) | ((o.rgba.w[2] & 255) << 16) |
		               ((o.rgba.w[3] & 255) << 24) | (uint64_t(o.stq.w[2]) << 32));
		sa.w(0x04, uint64_t(o.xyz.w[0] & 0xffff) | (uint64_t(o.xyz.w[1] & 0xffff) << 16) |
		               (uint64_t((o.xyz.w[2] >> 4) & 0xffffff) << 32) | (uint64_t(0xff) << 56));
	}
	sa.end();
	a.packets(2, sa.pk.data(), sa.pk.size());
	// b: the same state, then the run drawn from the static arrays.
	Scene sb;
	state(sb);
	b.packets(2, sb.pk.data(), sb.pk.size());
	rt::render::SkinRun r;
	r.model = &L;
	r.model_key = L.key;
	r.verts = L.verts.data();
	r.verts_bytes = L.verts.size() * sizeof(nat::GpuVertex);
	r.tris = L.tris.data();
	r.tris_bytes = L.tris.size() * sizeof(nat::GpuTri);
	r.strips = L.strips.data();
	r.strips_bytes = L.strips.size() * sizeof(nat::GpuStrip);
	r.batch = &bones;
	r.bones = bones.data();
	r.bone_floats = bones.size();
	r.pass = reinterpret_cast<const float*>(&pass);
	r.first_tri = 0;
	r.tris_n = run.tris;
	b.draw_skinned(r);
	rt::render::Frame fa, fb;
	RT_CHECK(a.read_target(0, 10, psm::kCt24, 640, 320, &fa));  // (the targets grew to different heights)
	RT_CHECK(b.read_target(0, 10, psm::kCt24, 640, 320, &fb));
	RT_CHECK_EQ(b.stats().skinned_tris, uint64_t(4));
	RT_CHECK(fa.rgba.size() == fb.rgba.size());
	if (fa.rgba.size() != fb.rgba.size()) return;
	size_t diff = 0, drawn = 0;
	for (size_t i = 0; i < fa.rgba.size(); i += 4) {
		diff += std::memcmp(&fa.rgba[i], &fb.rgba[i], 3) != 0;
		drawn += (fa.rgba[i] | fa.rgba[i + 1] | fa.rgba[i + 2]) != 0;
	}
	std::printf("metal_skinned_matches_packets drawn %zu different %zu\n", drawn, diff);
	RT_CHECK(drawn > 10000);
	RT_CHECK_EQ(uint64_t(diff), uint64_t(0));
	RT_CHECK_EQ(a.refusal_total() + b.refusal_total(), uint64_t(0));
}
#endif

RT_TEST(metal_matches_softgs) {
	Pair p;
	p.soft.set_threads(1);
	std::string err;
	if (!p.ren.open(rt::render::Options{}, nullptr, &err)) {
		std::printf("skip metal_matches_softgs: %s\n", err.c_str());
		return;
	}
	p.display();
	p.feed(test_scene().pk);
	rt::render::Frame f;
	RT_CHECK(p.ren.read_target(0, 10, psm::kCt24, 640, 448, &f));
	RT_CHECK_EQ(uint64_t(f.width), uint64_t(640));
	RT_CHECK_EQ(uint64_t(f.height), uint64_t(448));
	if (f.width != 640 || f.height != 448) return;
	double exact = 0;
	dump("soft", p.soft_fb(), 640, 448);
	dump("render", f.rgba, f.width, f.height);
	const double w8 = within8(p.soft_fb(), f, &exact);
	std::printf("metal_matches_softgs within8 %.4f%% exact %.4f%% refusals %llu\n", 100 * w8, 100 * exact,
	            (unsigned long long)p.ren.refusal_total());
	RT_CHECK(w8 >= 0.999);
	// (100% exact on Metal when this was written; R7: D3D11's fixed-function blend rounds where the
	// GS floors, within the bar of 99.9% of pixels within 8)
	if (std::string(p.ren.backend_name()) == "metal") RT_CHECK(exact >= 0.999);
	RT_CHECK_EQ(p.ren.refusal_total(), uint64_t(0));
	// The presenter shows the same frame.
	rt::render::Frame d;
	RT_CHECK(p.ren.read_frame(&d));
	RT_CHECK(d.width == 640 && d.height == 448 && d.rgba == f.rgba);
}

RT_TEST(metal_scaled_frame) {
	Pair p;
	p.soft.set_threads(1);
	rt::render::Options o;
	o.scale_x = 2.0f;
	o.scale_y = 2.0f;
	std::string err;
	if (!p.ren.open(o, nullptr, &err)) {
		std::printf("skip metal_scaled_frame: %s\n", err.c_str());
		return;
	}
	p.display();
	p.feed(test_scene().pk);
	rt::render::Frame d;
	RT_CHECK(p.ren.read_frame(&d));
	RT_CHECK_EQ(uint64_t(d.width), uint64_t(1280));
	RT_CHECK_EQ(uint64_t(d.height), uint64_t(896));
	if (d.width != 1280) return;
	double exact = 0;
	const double w8 = within8(p.soft_fb(), d, &exact);
	// A coarse check: 2x samples lie a quarter pixel off the 1x positions (other texels under
	// bilinear filtering, other edge pixels), 92.5% within 8 when this was written.
	std::printf("metal_scaled_frame within8 %.4f%% (2x sampled at 1x centres)\n", 100 * w8);
	RT_CHECK(w8 >= 0.9);
}

// R7b: the backend's calls through the queue (backend_queue.cpp: recorded, executed on a render
// thread, ids mapped, reads after a drain) give the same pictures as direct calls, at 1x and above.
RT_TEST(metal_queued_matches_direct) {
	for (const float sc : {1.0f, 2.5f}) {
		rt::render::Frame f[2];
		bool ok = true;
		for (int q = 0; q < 2; ++q) {
			Pair p;
			p.soft.set_threads(1);
			rt::render::Options o;
			o.scale_x = o.scale_y = sc;
			o.queued = q == 1;
			std::string err;
			if (!p.ren.open(o, nullptr, &err)) {
				std::printf("skip metal_queued_matches_direct: %s\n", err.c_str());
				return;
			}
			p.display();
			p.feed(test_scene().pk);
			ok = ok && p.ren.read_target(0, 10, psm::kCt24, 640, 448, &f[q]);
		}
		RT_CHECK(ok);
		RT_CHECK(f[0].width > 0 && f[0].width == f[1].width && f[0].height == f[1].height);
		size_t diff = 0;
		for (size_t i = 0; i < f[0].rgba.size() && i < f[1].rgba.size(); ++i) diff += f[0].rgba[i] != f[1].rgba[i];
		std::printf("metal_queued_matches_direct scale %.1f %ux%u different bytes %zu\n", double(sc), f[0].width, f[0].height, diff);
		RT_CHECK_EQ(uint64_t(diff), uint64_t(0));
	}
}

// GS thread load: batches of raw primitives of changing sizes over several VBLANKs,
// small and past the queue's 64 KiB slot cap (grow_raw hands the caller vectors of other slots and
// of its pool), give the same pictures queued as direct.
RT_TEST(metal_queued_big_batches) {
	rt::render::Frame f[2];
	bool ok = true;
	for (int q = 0; q < 2; ++q) {
		Pair p;
		p.soft.set_threads(1);
		rt::render::Options o;
		o.scale_x = o.scale_y = 2.5f;
		o.queued = q == 1;
		std::string err;
		if (!p.ren.open(o, nullptr, &err)) {
			std::printf("skip metal_queued_big_batches: %s\n", err.c_str());
			return;
		}
		p.display();
		for (const int n : {40, 900, 3000, 10, 2500, 700, 4000, 600}) {
			Scene s;
			s.frame(0, 0, 10, psm::kCt24);
			s.scissor(0, 639, 447);
			s.w(0x18, 0);
			s.w(0x47, 0);
			s.w(0x00, 6);  // clear
			s.rgba(0x00102030);
			s.xyz(0, 0, 0);
			s.xyz(640 * 16, 448 * 16, 0);
			s.w(0x00, 4 | (1 << 3));  // a Gouraud strip of n triangles: one batch
			for (int k = 0; k < n + 2; ++k) {
				s.rgba(0x80000000u | uint32_t((k * 37 + n) & 255) | (uint32_t((k * 11) & 255) << 8));
				s.xyz(uint32_t((10 + (k * 613 % 620)) * 16 + (k & 15)), uint32_t((10 + (k * 389 % 428)) * 16), 0);
			}
			s.end();
			p.ren.packets(2, s.pk.data(), s.pk.size());
			p.ren.vsync(0);
		}
		ok = ok && p.ren.read_target(0, 10, psm::kCt24, 640, 448, &f[q]);
	}
	RT_CHECK(ok);
	RT_CHECK(f[0].width > 0 && f[0].width == f[1].width && f[0].height == f[1].height);
	size_t diff = 0;
	for (size_t i = 0; i < f[0].rgba.size() && i < f[1].rgba.size(); ++i) diff += f[0].rgba[i] != f[1].rgba[i];
	std::printf("metal_queued_big_batches %ux%u different bytes %zu\n", f[0].width, f[0].height, diff);
	RT_CHECK_EQ(uint64_t(diff), uint64_t(0));
}

// R6: above 1x the frame's first and last rows and columns are drawn (the clear sprite covers
// 0..640 x 0..448, so every edge pixel of the picture is its colour, as SoftGs's 1x edges are).
// R4 placed GS positions half a GS pixel right and down, leaving 3 columns and rows at 5.625
// with what memory held.
RT_TEST(metal_scaled_edges) {
	for (const float sc : {2.0f, 5.625f}) {
		Pair p;
		p.soft.set_threads(1);
		rt::render::Options o;
		o.scale_x = o.scale_y = sc;
		std::string err;
		if (!p.ren.open(o, nullptr, &err)) {
			std::printf("skip metal_scaled_edges: %s\n", err.c_str());
			return;
		}
		p.display();
		p.feed(test_scene().pk);
		rt::render::Frame d;
		RT_CHECK(p.ren.read_frame(&d));
		if (d.width < 640 || d.height < 448) return;
		const std::vector<uint8_t> s = p.soft_fb();
		uint64_t bad = 0, n = 0;
		auto at = [&](uint32_t x, uint32_t y) {
			const uint32_t sx = std::min(639u, uint32_t(x * 640 / d.width)), sy = std::min(447u, uint32_t(y * 448 / d.height));
			const uint8_t* a = &s[(size_t(sy) * 640 + sx) * 4];
			const uint8_t* b = &d.rgba[(size_t(y) * d.width + x) * 4];
			int m = 0;
			for (int k = 0; k < 3; ++k) m = std::max(m, std::abs(int(a[k]) - int(b[k])));
			bad += m > 8;
			++n;
		};
		for (uint32_t x = 0; x < d.width; ++x) {
			at(x, 0);
			at(x, 1);
			at(x, d.height - 2);
			at(x, d.height - 1);
		}
		for (uint32_t y = 0; y < d.height; ++y) {
			at(0, y);
			at(1, y);
			at(d.width - 2, y);
			at(d.width - 1, y);
		}
		std::printf("metal_scaled_edges scale %.3f: %llu of %llu edge pixels over 8\n", double(sc), (unsigned long long)bad,
		            (unsigned long long)n);
		RT_CHECK_EQ(bad, 0u);
	}
}

// ---- R4: frame-buffer feedback (TTT's fighter material that samples FB0: CT24 from TBP 0,
// REGION_CLAMP, drawn into FB0). A chain of bilinear sprites, each sampling a region of FB0 that
// the one before has just drawn into (never its own rectangle: SoftGs would see the primitive's
// own pixels as it draws them, which a copy before the draw cannot), so at 1x every one must see
// the last; then sprites sampling one region and drawing elsewhere, which above 1x share a copy.
// The copies are of the clamp's region only.
Scene feedback_scene(bool chain) {
	Scene s = test_scene();
	s.w(0x06, 0 | (uint64_t(10) << 14) | (uint64_t(psm::kCt24) << 20) | (uint64_t(10) << 26) | (uint64_t(9) << 30) |
	              (uint64_t(0) << 34));  // TEX0: FB0 CT24, 1024x512, RGB only, MODULATE
	s.w(0x3b, 0x80 | (uint64_t(0x80) << 32));  // TEXA TA0 0x80
	s.w(0x14, (uint64_t(1) << 5) | (uint64_t(1) << 6));  // bilinear
	s.w(0x47, 0);
	s.w(0x42, 0x44 | (uint64_t(0) << 32));  // (Cs - Cd) As + Cd
	s.w(0x00, 6 | (1 << 4) | (1 << 6) | (1 << 8));
	for (int k = 0; k < 4; ++k) {
		const uint32_t sx = chain ? uint32_t(20 + k * 80) : 20u, sy = 40;  // the region sampled: 60x60
		const uint32_t dx = chain ? sx + 70 : uint32_t(100 + k * 120), dy = chain ? 30u : 200u;  // the sprite: 60x70
		s.w(0x08, 2 | (uint64_t(2) << 2) | (uint64_t(sx) << 4) | (uint64_t(sx + 59) << 14) | (uint64_t(sy) << 24) |
		              (uint64_t(sy + 59) << 34));  // REGION_CLAMP
		s.rgba(0x60a0c080u);
		s.uv(sx * 16, sy * 16);
		s.xyz(dx * 16 + 8, dy * 16, 0);
		s.uv((sx + 60) * 16, (sy + 60) * 16);
		s.xyz((dx + 60) * 16, (dy + 70) * 16 + 8, 0);
	}
	s.end();
	return s;
}

RT_TEST(metal_feedback_region) {
	for (const bool chain : {true, false})
		for (const float sc : {1.0f, 3.0f}) {
			Pair p;
			p.soft.set_threads(1);
			rt::render::Options o;
			o.scale_x = o.scale_y = sc;
			std::string err;
			if (!p.ren.open(o, nullptr, &err)) {
				std::printf("skip metal_feedback_region: %s\n", err.c_str());
				return;
			}
			p.display();
			p.feed(feedback_scene(chain).pk);
			rt::render::Frame d;
			RT_CHECK(p.ren.read_frame(&d));
			double exact = 0;
			const double w8 = within8(p.soft_fb(), d, &exact);
			const rt::render::Stats& st = p.ren.stats();
			std::printf("metal_feedback_region %s scale %.0f within8 %.4f%% exact %.4f%% copies %llu reused %llu\n",
			            chain ? "chain" : "shared", double(sc), 100 * w8, 100 * exact, (unsigned long long)st.feedback_copies,
			            (unsigned long long)st.feedback_reused);
			RT_CHECK_EQ(p.ren.refusal_total(), uint64_t(0));
			if (sc == 1.0f) {
				RT_CHECK(w8 >= 0.999);
				if (std::string(p.ren.backend_name()) == "metal") RT_CHECK(exact >= 0.999);
				RT_CHECK_EQ(st.feedback_copies, uint64_t(4));
			} else {
				RT_CHECK(w8 >= 0.9);
				RT_CHECK_EQ(st.feedback_copies, uint64_t(chain ? 4 : 1));
				RT_CHECK_EQ(st.feedback_reused, uint64_t(chain ? 0 : 3));
			}
		}
}

// ---- R3: a movie in TTT's form (movie.h), small: a 128x64 CT32 frame uploaded at block 0x1000,
// its even lines drawn by a DECAL sprite with V step 2 into rows 0-31 of FB0 (FBW 2), its odd
// lines into rows 32-63 (FBP 2), the display reading one half by field (SMODE2 FFMD).
std::vector<uint8_t> movie_texels() {
	std::vector<uint8_t> t(128 * 64 * 4);
	for (int y = 0; y < 64; ++y)
		for (int x = 0; x < 128; ++x) {
			uint8_t* p = &t[(size_t(y) * 128 + size_t(x)) * 4];
			p[0] = uint8_t(x * 2);
			p[1] = uint8_t(y * 4);
			p[2] = uint8_t((x ^ y) * 3);
			p[3] = 0x80;
		}
	return t;
}

Scene movie_scene(bool odd_only = false) {
	Scene s;
	if (!odd_only) s.image(0x1000, 2, psm::kCt32, 0, 0, 128, 64, movie_texels());
	s.frame(0, 0, 2, psm::kCt24);
	s.scissor(0, 127, 63);
	s.w(0x18, 0);
	s.w(0x47, 0);
	s.w(0x06, 0x1000 | (uint64_t(2) << 14) | (uint64_t(psm::kCt32) << 20) | (uint64_t(7) << 26) | (uint64_t(6) << 30) |
	              (uint64_t(1) << 35));  // DECAL
	s.w(0x14, 0);                       // nearest
	s.w(0x08, 1 | (1 << 2));            // clamp
	s.w(0x00, 6 | (1 << 4) | (1 << 8));  // sprite, TME, FST
	for (int f = odd_only ? 1 : 0; f < 2; ++f) {
		s.uv(8, 8 + uint32_t(f) * 16);
		s.xyz(0, uint32_t(f) * 32 * 16, 0);
		s.uv(128 * 16 + 8, 64 * 16 + 8 + uint32_t(f) * 16);
		s.xyz(128 * 16, uint32_t(f + 1) * 32 * 16, 0);
	}
	s.end();
	return s;
}

void movie_display(rt::render::Renderer& r, uint32_t fbp) {
	r.gs_priv_write(0x0000, 0x66);  // PMODE EN2
	r.gs_priv_write(0x0020, 3);     // SMODE2 INT FFMD
	r.gs_priv_write(0x0090, fbp | (uint64_t(2) << 9) | (uint64_t(psm::kCt24) << 15));
	r.gs_priv_write(0x00a0, (uint64_t(127) << 32) | (uint64_t(63) << 44));  // 128 x 64 (32 per field)
}

RT_TEST(movie_fields_recorded) {
	rt::render::Renderer r;
	RT_CHECK(r.open(null_opt(), nullptr, nullptr));
	const Scene s = movie_scene();
	r.packets(2, s.pk.data(), s.pk.size());
	movie_display(r, 0);
	r.vsync(0);
	movie_display(r, 2);
	r.vsync(1);
	RT_CHECK_EQ(r.stats().movie_frames, uint64_t(2));
	// Another draw over the second half ends its record: the field is shown as before.
	Scene o;
	o.frame(0, 0, 2, psm::kCt24);
	o.w(0x00, 6);
	o.rgba(0xff);
	o.xyz(0, 40 * 16, 0);
	o.xyz(16 * 16, 48 * 16, 0);
	o.end();
	r.packets(2, o.pk.data(), o.pk.size());
	r.vsync(1);
	RT_CHECK_EQ(r.stats().movie_frames, uint64_t(2));
	movie_display(r, 0);
	r.vsync(0);
	RT_CHECK_EQ(r.stats().movie_frames, uint64_t(3));
	RT_CHECK_EQ(r.refusal_total(), uint64_t(0));
}

RT_TEST(metal_movie_frame) {
	for (float scale : {1.0f, 2.5f}) {
		Pair p;
		p.soft.set_threads(1);
		rt::render::Options o;
		o.scale_x = o.scale_y = scale;
		std::string err;
		if (!p.ren.open(o, nullptr, &err)) {
			std::printf("skip metal_movie_frame: %s\n", err.c_str());
			return;
		}
		p.feed(movie_scene().pk);
		// SoftGs: the halves hold the frame's even and odd lines (the test's premise).
		const std::vector<uint8_t> tx = movie_texels();
		bool halves = true;
		for (int y = 0; y < 64 && halves; ++y)
			for (int x = 0; x < 128; ++x) {
				const uint32_t c = p.soft.read_pixel(psm::kCt32, 0, 2, x, (y & 1) * 32 + y / 2) & 0xffffff;
				const uint8_t* q = &tx[(size_t(y) * 128 + size_t(x)) * 4];
				if (c != (uint32_t(q[0]) | uint32_t(q[1]) << 8 | uint32_t(q[2]) << 16)) {
					halves = false;
					break;
				}
			}
		RT_CHECK(halves);
		// rt_render: both fields show the progressive frame, the same picture.
		rt::render::Frame f0, f1;
		movie_display(p.ren, 0);
		RT_CHECK(p.ren.read_frame(&f0));
		movie_display(p.ren, 2);
		RT_CHECK(p.ren.read_frame(&f1));
		const uint32_t w = uint32_t(std::lround(128 * scale)), h = uint32_t(std::lround(64 * scale));
		RT_CHECK(f0.width == w && f0.height == h);
		RT_CHECK(f0.rgba == f1.rgba);
		if (f0.width != w || f0.height != h) return;
		if (scale == 1.0f) {
			bool same = true;
			for (size_t i = 0; i < size_t(128) * 64 && same; ++i)
				for (int k = 0; k < 3; ++k) same = same && f0.rgba[i * 4 + size_t(k)] == tx[i * 4 + size_t(k)];
			RT_CHECK(same);
		}
		RT_CHECK_EQ(p.ren.refusal_total(), uint64_t(0));
	}
}

}  // namespace

// AssetPack::prefetch_2d: the 2D images (kinds.tsv) decoded in the background by file and offset
// within the budget; other images are not; a draw's get() then finds them ready.
RT_TEST(asset_pack_prefetch_2d) {
#if !RT_RENDER_TEST_ZSTD
	std::printf("skip asset_pack_prefetch_2d: no zstd\n");
#else
	namespace fs = std::filesystem;
	const fs::path dir = fs::temp_directory_path() / ("rt_render_pack_" + std::to_string(std::random_device{}()));
	fs::create_directories(dir);
	auto write = [&](const std::string& stem, uint32_t w, uint32_t h) {
		std::vector<uint8_t> raw(16 + size_t(w) * h * 4, 0x40);
		std::memcpy(raw.data(), "RTA1", 4);
		std::memcpy(raw.data() + 4, &w, 4);
		std::memcpy(raw.data() + 8, &h, 4);
		std::memset(raw.data() + 12, 0, 4);
		std::vector<uint8_t> z(ZSTD_compressBound(raw.size()));
		const size_t n = ZSTD_compress(z.data(), z.size(), raw.data(), raw.size(), 1);
		RT_CHECK(!ZSTD_isError(n));
		FILE* f = std::fopen((dir / (stem + ".zst")).string().c_str(), "wb");
		RT_CHECK(f != nullptr);
		if (!f) return;
		std::fwrite(z.data(), 1, n, f);
		std::fclose(f);
	};
	write("f143-0", 8, 4);          // 2D, the second by file
	write("f3-10-c3-20", 4, 4);     // 2D, the first
	write("f500-0", 16, 16);        // a 3D texture: never prefetched
	if (FILE* f = std::fopen((dir / "kinds.tsv").string().c_str(), "w")) {
		std::fputs("f3-10-c3-20\t2d\tui\nf143-0\t2d\tportraits\nf500-0\ttex\tcharacters\n", f);
		std::fclose(f);
	}
	auto settle = [](rt::render::AssetPack& p, uint64_t files) {
		for (int i = 0; i < 500 && (p.stats().pf_done < files || p.stats().pf_done_ms == 0); ++i)
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
	};
	{
		rt::render::AssetPack p;
		std::string err;
		RT_CHECK(p.open(dir.string(), 2, &err));
		p.prefetch_2d(size_t(64) << 20);
		settle(p, 2);
		const rt::render::AssetPack::Stats st = p.stats();
		RT_CHECK_EQ(st.pf_files, uint64_t(2));
		RT_CHECK_EQ(st.pf_done, uint64_t(2));
		RT_CHECK_EQ(st.pf_bytes, size_t(8 * 4 * 4 + 4 * 4 * 4));
		auto a = p.get("f3-10-c3-20.zst"), b = p.get("f143-0.zst");
		RT_CHECK(a != nullptr && a->w == 4 && a->h == 4);
		RT_CHECK(b != nullptr && b->w == 8 && b->h == 4);
		RT_CHECK(p.get("f500-0.zst") == nullptr);  // (not prefetched: queued now)
	}
	{
		// A budget of one byte: the first by file only.
		rt::render::AssetPack p;
		std::string err;
		RT_CHECK(p.open(dir.string(), 2, &err));
		p.prefetch_2d(1);
		settle(p, 1);
		RT_CHECK_EQ(p.stats().pf_done, uint64_t(1));
		RT_CHECK(p.get("f3-10-c3-20.zst") != nullptr);
		RT_CHECK(p.get("f143-0.zst") == nullptr);
	}
	std::error_code ec;
	fs::remove_all(dir, ec);
#endif
}

RT_TEST_MAIN()

// Both read circuits on (TTT's PMODE 0x7f67) with circuit 1 all zero (its first VBLANKs): circuit 1
// adds nothing to the merge, so circuit 2 is the picture and nothing is refused; two real,
// different pictures still are.
RT_TEST(display_merge_empty_circuit) {
	rt::render::Renderer r;
	RT_CHECK(r.open(null_opt(), nullptr, nullptr));
	const Scene s = movie_scene();
	r.packets(2, s.pk.data(), s.pk.size());
	r.gs_priv_write(0x0000, 0x7f67);  // PMODE EN1 EN2, ALP 0x7f
	r.gs_priv_write(0x0020, 0);
	r.gs_priv_write(0x0070, 0);       // DISPFB1: FBW 0
	r.gs_priv_write(0x0080, 0);       // DISPLAY1: 1x1
	r.gs_priv_write(0x0090, uint64_t(2) << 9 | (uint64_t(psm::kCt24) << 15));
	r.gs_priv_write(0x00a0, (uint64_t(127) << 32) | (uint64_t(63) << 44));
	r.vsync(0);
	RT_CHECK_EQ(r.refusal_total(), uint64_t(0));
	r.gs_priv_write(0x0070, 2 | uint64_t(2) << 9 | (uint64_t(psm::kCt24) << 15));  // another buffer
	r.gs_priv_write(0x0080, (uint64_t(127) << 32) | (uint64_t(63) << 44));
	r.vsync(1);
	RT_CHECK_EQ(r.refusal_total(), uint64_t(1));
}
