// SPDX-License-Identifier: GPL-3.0-or-later
//
// test_gs.cpp -- rt_gs on synthetic GIF streams only (H2): every packet is built here, fed
// through a real rt::gif::GifUnit and GsPrivRegs into SoftGs, and the frame is read back.
// Expected frames come from an independent painter in this file (plain rectangles in linear
// RGBA), so the hashes compare two computations, not a recorded value; scene_golden alone
// pins a recorded hash to catch drift in the parts the painter cannot express (triangles).
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <utility>
#include <vector>

#include "swizzle.h"
#if RT_GS_TEST_PIN
#include "pin_swizzle.h"
#endif
#include "rt_gif/gif.h"
#include "rt_gs/gs.h"
#include "rt_test.h"

using rt::gif::GifTag;
using rt::gif::Path;
using rt::gif::Qword;
namespace desc = rt::gif::desc;
namespace psm = rt::gs::psm;

namespace {

constexpr uint8_t kPrim = 0x00, kRgbaq = 0x01, kXyz2 = 0x05, kXyz3 = 0x0d, kXyoffset1 = 0x18,
                  kPrmodecont = 0x1a, kScissor1 = 0x40, kFrame1 = 0x4c, kBitbltbuf = 0x50,
                  kTrxpos = 0x51, kTrxreg = 0x52, kTrxdir = 0x53;
constexpr uint32_t kPrivBase = 0x12000000u;

struct Rig {
	rt::gs::SoftGs gs;
	rt::gif::GsPrivRegs priv{&gs};
	rt::gif::GifUnit gif{gs, priv};
	std::vector<Qword> ad;  // pending A+D writes

	void w(uint8_t reg, uint64_t v) { ad.push_back(Qword{v, reg}); }
	void flush() {
		if (ad.empty()) return;
		std::vector<Qword> pk;
		pk.push_back(GifTag::make(uint32_t(ad.size()), true, GifTag::kPacked, 1, desc::kAd));
		pk.insert(pk.end(), ad.begin(), ad.end());
		gif.push(Path::P3, pk.data(), pk.size());
		gif.run();
		ad.clear();
	}
	void image(const std::vector<Qword>& data) {
		std::vector<Qword> pk;
		pk.push_back(GifTag::make(uint32_t(data.size()), true, GifTag::kImage, 0, 0));
		pk.insert(pk.end(), data.begin(), data.end());
		gif.push(Path::P2, pk.data(), pk.size());
		gif.run();
	}
	void priv64(uint32_t off, uint64_t v) { priv.write64(kPrivBase + off, v); }

	// A 64 x h frame at block `fbp32 * 32` in `p`, scissor covering it, sprites, no offset.
	void setup(uint32_t fbp32, uint32_t fbw, uint32_t p, uint32_t w_px, uint32_t h_px, uint32_t fbmsk = 0) {
		w(kFrame1, uint64_t(fbp32) | uint64_t(fbw) << 16 | uint64_t(p) << 24 | uint64_t(fbmsk) << 32);
		w(kScissor1, uint64_t(w_px - 1) << 16 | uint64_t(h_px - 1) << 48);
		w(kXyoffset1, 0);
		w(kPrmodecont, 1);
		flush();
	}
	void display(uint32_t fbp32, uint32_t fbw, uint32_t p, uint32_t w_px, uint32_t h_px) {
		priv64(0x0000, 1);  // PMODE.EN1
		priv64(0x0070, uint64_t(fbp32) | uint64_t(fbw) << 9 | uint64_t(p) << 15);
		priv64(0x0080, uint64_t(w_px - 1) << 32 | uint64_t(h_px - 1) << 44);
	}
	void sprite(int x0, int y0, int x1, int y1, uint32_t rgba) {
		w(kPrim, 6);
		w(kRgbaq, rgba);
		w(kXyz2, uint64_t(uint32_t(x0 * 16)) | uint64_t(uint32_t(y0 * 16)) << 16);
		w(kXyz2, uint64_t(uint32_t(x1 * 16)) | uint64_t(uint32_t(y1 * 16)) << 16);
		flush();
	}
};

// The independent painter: an RGBA8 frame (alpha forced to 0xff like the CRTC output).
struct Ref {
	uint32_t w, h;
	std::vector<uint8_t> px;
	Ref(uint32_t w_, uint32_t h_) : w(w_), h(h_), px(size_t(w_) * h_ * 4, 0) {
		for (size_t i = 3; i < px.size(); i += 4) px[i] = 0xff;
	}
	void set(uint32_t x, uint32_t y, uint32_t rgba) {
		if (x >= w || y >= h) return;
		uint8_t* o = &px[(size_t(y) * w + x) * 4];
		o[0] = uint8_t(rgba);
		o[1] = uint8_t(rgba >> 8);
		o[2] = uint8_t(rgba >> 16);
		o[3] = 0xff;
	}
	void rect(int x0, int y0, int x1, int y1, uint32_t rgba) {  // [x0, x1) x [y0, y1)
		for (int y = y0; y < y1; ++y)
			for (int x = x0; x < x1; ++x) set(uint32_t(x), uint32_t(y), rgba);
	}
	uint64_t hash() const {
		rt::gs::Frame f;
		f.width = w;
		f.height = h;
		f.rgba = px;
		return f.hash();
	}
};

uint32_t at(const rt::gs::Frame& f, uint32_t x, uint32_t y) {
	const uint8_t* o = &f.rgba[(size_t(y) * f.width + x) * 4];
	return uint32_t(o[0]) | uint32_t(o[1]) << 8 | uint32_t(o[2]) << 16 | uint32_t(o[3]) << 24;
}

constexpr uint32_t kRed = 0x800000ffu, kGreen = 0x8000ff00u, kBlue = 0x80ff0000u, kWhite = 0x80ffffffu;

}  // namespace

// The swizzle against the GS User's Manual's page layouts [T], as the reference emulator's tables
// write them [V pcsx2/GS/GSTables.cpp:21-35]: CT32 blocks of 8x8 pixels ordered
// 0 1 4 5 / 2 3 6 7 ..., CT16 blocks of 16x8 ordered 0 2 8 10 / 1 3 9 11 ...
RT_TEST(swizzle_layout) {
	rt::gs::SoftGs g, g16;
	g.write_pixel(psm::kCt32, 0, 1, 8, 0, 0x11223344u);
	RT_CHECK_EQ(g.vram()[64 * 4], 0x44);  // (8, 0) is the first word of block 1
	g.write_pixel(psm::kCt32, 0, 1, 0, 8, 0xaabbccddu);
	RT_CHECK_EQ(g.vram()[2 * 256], 0xdd);  // (0, 8) is block 2
	g.write_pixel(psm::kCt32, 0, 1, 16, 0, 0x01020304u);
	RT_CHECK_EQ(g.vram()[4 * 256], 0x04);  // (16, 0) is block 4
	g.write_pixel(psm::kCt32, 0, 1, 0, 1, 0x55u);
	RT_CHECK_EQ(g.vram()[2 * 4], 0x55);  // (0, 1) is word 2 of block 0
	g.write_pixel(psm::kCt32, 0, 2, 64, 0, 0x66u);
	RT_CHECK_EQ(g.vram()[32 * 256], 0x66);  // the second page of a 128-pixel-wide buffer
	g16.write_pixel(psm::kCt16, 0, 1, 16, 0, 0x7788u);
	RT_CHECK_EQ(g16.vram()[2 * 256], 0x88);  // CT16: (16, 0) is block 2 (blocks 0 2 8 10 / 1 3 9 11)
	g16.write_pixel(psm::kCt16, 0, 1, 0, 8, 0x99aau);
	RT_CHECK_EQ(g16.vram()[256], 0xaa);  // CT16: (0, 8) is block 1
	for (int y = 0; y < 32; y += 3)
		for (int x = 0; x < 64; x += 5) {
			g.write_pixel(psm::kCt32, 64, 1, x, y, uint32_t(x * 131 + y));
			RT_CHECK_EQ(g.read_pixel(psm::kCt32, 64, 1, x, y), uint32_t(x * 131 + y));
		}
}

RT_TEST(clear_and_sprites) {
	Rig r;
	r.setup(0, 1, psm::kCt32, 64, 32);
	r.display(0, 1, psm::kCt32, 64, 32);
	r.sprite(0, 0, 64, 32, kRed);
	r.sprite(8, 8, 16, 12, kGreen);
	r.sprite(60, 30, 70, 40, kBlue);  // clipped by the scissor
	Ref ref(64, 32);
	ref.rect(0, 0, 64, 32, kRed);
	ref.rect(8, 8, 16, 12, kGreen);
	ref.rect(60, 30, 64, 32, kBlue);
	const rt::gs::Frame f = r.gs.read_frame();
	RT_CHECK_EQ(f.width, 64u);
	RT_CHECK_EQ(f.height, 32u);
	RT_CHECK_EQ(at(f, 8, 8), 0xff00ff00u);
	RT_CHECK_EQ(at(f, 16, 12), 0xff0000ffu);
	RT_CHECK_EQ(f.hash(), ref.hash());
	RT_CHECK_EQ(r.gs.pixels_written(), uint64_t(64 * 32 + 32 + 8));
	RT_CHECK_EQ(r.gs.priv(0x0000) & 3, 1u);  // PMODE reached the sink through GsPrivRegs
}

RT_TEST(triangle_fill) {
	Rig r;
	r.setup(0, 1, psm::kCt32, 64, 32);
	r.display(0, 1, psm::kCt32, 64, 32);
	r.sprite(0, 0, 64, 32, 0x80000000u);
	// A right triangle (8,4) (24,4) (8,20) and a strip quad (32..48, 4..20) in two halves.
	r.w(kPrim, 3);
	r.w(kRgbaq, kBlue);
	r.w(kXyz2, uint64_t(8 * 16) | uint64_t(4 * 16) << 16);
	r.w(kXyz2, uint64_t(24 * 16) | uint64_t(4 * 16) << 16);
	r.w(kXyz2, uint64_t(8 * 16) | uint64_t(20 * 16) << 16);
	r.w(kPrim, 4);
	r.w(kRgbaq, kWhite);
	r.w(kXyz3, uint64_t(32 * 16) | uint64_t(4 * 16) << 16);  // XYZ3: queued, no kick
	r.w(kXyz2, uint64_t(48 * 16) | uint64_t(4 * 16) << 16);
	r.w(kXyz2, uint64_t(32 * 16) | uint64_t(20 * 16) << 16);
	r.w(kXyz2, uint64_t(48 * 16) | uint64_t(20 * 16) << 16);
	r.flush();
	const rt::gs::Frame f = r.gs.read_frame();
	RT_CHECK_EQ(at(f, 8, 4), 0xffff0000u);    // top-left corner is inside
	RT_CHECK_EQ(at(f, 23, 4), 0xffff0000u);
	RT_CHECK_EQ(at(f, 24, 4), 0xff000000u);   // right edge excluded
	RT_CHECK_EQ(at(f, 8, 19), 0xffff0000u);
	RT_CHECK_EQ(at(f, 8, 20), 0xff000000u);   // bottom vertex row excluded
	RT_CHECK_EQ(at(f, 20, 12), 0xff000000u);  // beyond the hypotenuse
	// The strip covers the 16x16 square exactly once: no gaps, no double edge.
	Ref ref(64, 32);
	uint64_t white = 0;
	for (uint32_t y = 0; y < 32; ++y)
		for (uint32_t x = 0; x < 64; ++x) white += at(f, x, y) == 0xffffffffu;
	RT_CHECK_EQ(white, 256u);
	RT_CHECK_EQ(at(f, 32, 4), 0xffffffffu);
	RT_CHECK_EQ(at(f, 47, 19), 0xffffffffu);
	// Pixels: 64*32 clear + 136 (the triangle: 16+15+...+1) + 256 for the quad.
	RT_CHECK_EQ(r.gs.pixels_written(), uint64_t(64 * 32 + 136 + 256));
	RT_CHECK_EQ(r.gs.stats().gouraud, 0u);
}

RT_TEST(image_upload_ct32) {
	Rig r;
	r.setup(0, 1, psm::kCt32, 64, 32);
	r.display(0, 1, psm::kCt32, 64, 32);
	r.sprite(0, 0, 64, 32, kRed);
	// 8x4 CT32 image at (40, 16): two pixels per 64-bit half, 16 qwords.
	r.w(kBitbltbuf, uint64_t(0) << 32 | uint64_t(1) << 48 | uint64_t(psm::kCt32) << 56);
	r.w(kTrxpos, uint64_t(40) << 32 | uint64_t(16) << 48);
	r.w(kTrxreg, uint64_t(8) | uint64_t(4) << 32);
	r.w(kTrxdir, 0);
	r.flush();
	std::vector<Qword> img;
	Ref ref(64, 32);
	ref.rect(0, 0, 64, 32, kRed);
	uint32_t n = 0;
	for (int q = 0; q < 8; ++q) {
		uint32_t c[4];
		for (uint32_t& v : c) {
			v = 0x80000000u | (n * 0x070503u & 0xffffff);
			ref.set(40 + n % 8, 16 + n / 8, v);
			++n;
		}
		img.push_back(Qword{uint64_t(c[0]) | uint64_t(c[1]) << 32, uint64_t(c[2]) | uint64_t(c[3]) << 32});
	}
	// Split over two IMAGE tags: the transfer continues across them.
	r.image(std::vector<Qword>(img.begin(), img.begin() + 3));
	r.image(std::vector<Qword>(img.begin() + 3, img.end()));
	const rt::gs::Frame f = r.gs.read_frame();
	RT_CHECK_EQ(f.hash(), ref.hash());
	RT_CHECK_EQ(r.gs.read_pixel(psm::kCt32, 0, 1, 41, 16), 0x80070503u);
}

RT_TEST(image_upload_small_modes) {
	Rig r;
	// CT24: 3 bytes per pixel, pixels straddle 32-bit words; the top byte is kept.
	r.gs.write_pixel(psm::kCt32, 100, 1, 0, 0, 0xaa000000u);
	r.w(kBitbltbuf, uint64_t(100) << 32 | uint64_t(1) << 48 | uint64_t(psm::kCt24) << 56);
	r.w(kTrxpos, 0);
	r.w(kTrxreg, uint64_t(16) | uint64_t(1) << 32);  // 16 pixels = 48 bytes = 3 qwords
	r.w(kTrxdir, 0);
	r.flush();
	std::vector<uint8_t> bytes(48);
	for (size_t i = 0; i < bytes.size(); ++i) bytes[i] = uint8_t(i * 7 + 1);
	std::vector<Qword> img(3);
	for (size_t q = 0; q < 3; ++q)
		for (size_t b = 0; b < 16; ++b)
			(b < 8 ? img[q].lo : img[q].hi) |= uint64_t(bytes[q * 16 + b]) << (8 * (b & 7));
	r.image(img);
	for (int x = 0; x < 16; ++x) {
		const uint32_t want = uint32_t(bytes[size_t(x) * 3]) | uint32_t(bytes[size_t(x) * 3 + 1]) << 8 |
		                      uint32_t(bytes[size_t(x) * 3 + 2]) << 16;
		RT_CHECK_EQ(r.gs.read_pixel(psm::kCt24, 100, 1, x, 0), want);
	}
	RT_CHECK_EQ(r.gs.read_pixel(psm::kCt32, 100, 1, 0, 0) >> 24, 0xaau);
	// PSMT4: 32 pixels per qword, low nibble first; 128-pixel-wide buffer (BW 2).
	r.w(kBitbltbuf, uint64_t(200) << 32 | uint64_t(2) << 48 | uint64_t(psm::kT4) << 56);
	r.w(kTrxpos, uint64_t(32) << 32 | uint64_t(3) << 48);
	r.w(kTrxreg, uint64_t(32) | uint64_t(2) << 32);
	r.w(kTrxdir, 0);
	r.flush();
	r.image({Qword{0xfedcba9876543210ull, 0x0123456789abcdefull}, Qword{0x1111111111111111ull, 0x2222222222222222ull}});
	RT_CHECK_EQ(r.gs.read_pixel(psm::kT4, 200, 2, 32, 3), 0x0u);
	RT_CHECK_EQ(r.gs.read_pixel(psm::kT4, 200, 2, 33, 3), 0x1u);
	RT_CHECK_EQ(r.gs.read_pixel(psm::kT4, 200, 2, 47, 3), 0xfu);
	RT_CHECK_EQ(r.gs.read_pixel(psm::kT4, 200, 2, 48, 3), 0xfu);
	RT_CHECK_EQ(r.gs.read_pixel(psm::kT4, 200, 2, 32, 4), 0x1u);
	RT_CHECK_EQ(r.gs.read_pixel(psm::kT4, 200, 2, 63, 4), 0x2u);
	// PSMT8 one row.
	r.w(kBitbltbuf, uint64_t(300) << 32 | uint64_t(2) << 48 | uint64_t(psm::kT8) << 56);
	r.w(kTrxpos, 0);
	r.w(kTrxreg, uint64_t(16) | uint64_t(1) << 32);
	r.w(kTrxdir, 0);
	r.flush();
	r.image({Qword{0x0706050403020100ull, 0x0f0e0d0c0b0a0908ull}});
	for (int x = 0; x < 16; ++x) RT_CHECK_EQ(r.gs.read_pixel(psm::kT8, 300, 2, x, 0), uint32_t(x));
	RT_CHECK_EQ(r.gs.unsupported().transfer_psm, 0u);
	// Local->host is not implemented and says so.
	r.w(kTrxdir, 1);
	r.flush();
	RT_CHECK_EQ(r.gs.unsupported().transfer_dir, 1u);
}

RT_TEST(frame_ct16) {
	Rig r;
	r.setup(4, 1, psm::kCt16, 64, 16);
	r.display(4, 1, psm::kCt16, 64, 16);
	r.sprite(0, 0, 64, 16, 0x80f8f8f8u);
	r.sprite(4, 4, 12, 8, 0x80000000u | 0x0000f8u);
	const rt::gs::Frame f = r.gs.read_frame();
	Ref ref(64, 16);
	ref.rect(0, 0, 64, 16, 0xffffffu);  // 0xf8 expands to 0xff
	ref.rect(4, 4, 12, 8, 0x0000ffu);
	RT_CHECK_EQ(f.hash(), ref.hash());
	// The A bit (alpha 0x80) is stored.
	RT_CHECK_EQ(r.gs.read_pixel(psm::kCt16, 4 * 32, 1, 0, 0), 0xffffu);
}

RT_TEST(frame_mask_and_scissor) {
	Rig r;
	r.setup(0, 1, psm::kCt32, 32, 8);
	r.display(0, 1, psm::kCt32, 32, 8);
	r.sprite(0, 0, 32, 8, kRed);
	// FBMSK keeps red: a white sprite then only writes green and blue.
	r.w(kFrame1, uint64_t(0) | uint64_t(1) << 16 | uint64_t(0x000000ffu) << 32);
	r.w(kScissor1, uint64_t(8) | uint64_t(15) << 16 | uint64_t(2) << 32 | uint64_t(5) << 48);
	r.flush();
	r.sprite(0, 0, 32, 8, 0x80102030u);
	Ref ref(32, 8);
	ref.rect(0, 0, 32, 8, kRed);
	ref.rect(8, 2, 16, 6, 0x001020ffu);
	const rt::gs::Frame f = r.gs.read_frame();
	RT_CHECK_EQ(f.hash(), ref.hash());
	// XYOFFSET moves window coordinates: (2048, 2048) offset puts primitive (2050, 2050) at (2, 2).
	r.w(kScissor1, uint64_t(31) << 16 | uint64_t(7) << 48);
	r.w(kFrame1, uint64_t(0) | uint64_t(1) << 16);
	r.w(kXyoffset1, uint64_t(2048 * 16) | uint64_t(2048 * 16) << 32);
	r.flush();
	r.sprite(2050, 2050, 2051, 2051, kBlue);
	RT_CHECK_EQ(at(r.gs.read_frame(), 2, 2), 0xffff0000u);
}

// One mixed scene with a recorded hash (triangles and strips are outside the painter).
RT_TEST(scene_golden) {
	Rig r;
	r.setup(0, 2, psm::kCt32, 128, 64);
	r.display(0, 2, psm::kCt32, 128, 64);
	r.sprite(0, 0, 128, 64, 0x80202020u);
	r.w(kPrim, 5);  // fan
	r.w(kRgbaq, kGreen);
	r.w(kXyz2, uint64_t(64 * 16) | uint64_t(32 * 16) << 16);
	r.w(kXyz2, uint64_t(100 * 16) | uint64_t(10 * 16) << 16);
	r.w(kRgbaq, kBlue);
	r.w(kXyz2, uint64_t(110 * 16 + 5) | uint64_t(50 * 16 + 9) << 16);
	r.w(kRgbaq, kWhite);
	r.w(kXyz2, uint64_t(70 * 16 + 3) | uint64_t(60 * 16) << 16);
	r.flush();
	r.sprite(5, 5, 40, 30, kRed);
	const rt::gs::Frame f = r.gs.read_frame();
	const uint64_t h = f.hash();
	std::printf("scene_golden hash 0x%016llx\n", static_cast<unsigned long long>(h));
	RT_CHECK_EQ(h, 0xca073d47c8a449cbull);
}

// ---- textures, CLUT, blending, tests (all synthetic; expected values from the GS rules) ----

namespace {
constexpr uint8_t kUv = 0x03, kTex0_1 = 0x06, kClamp1 = 0x08, kTex1_1 = 0x14, kTexa = 0x3b, kAlpha1 = 0x42,
                  kTest1 = 0x47, kPabe = 0x49, kFba1 = 0x4a, kZbuf1 = 0x4e, kXyzf2 = 0x04, kFogcol = 0x3d;
uint64_t tex0(uint32_t tbp, uint32_t tbw, uint32_t p, uint32_t tw, uint32_t th, uint32_t tcc, uint32_t tfx,
              uint32_t cbp = 0, uint32_t cpsm = 0, uint32_t csm = 0, uint32_t csa = 0, uint32_t cld = 0) {
	return uint64_t(tbp) | uint64_t(tbw) << 14 | uint64_t(p) << 20 | uint64_t(tw) << 26 | uint64_t(th) << 30 |
	       uint64_t(tcc) << 34 | uint64_t(tfx) << 35 | uint64_t(cbp) << 37 | uint64_t(cpsm) << 51 |
	       uint64_t(csm) << 55 | uint64_t(csa) << 56 | uint64_t(cld) << 61;
}
// A textured sprite with UV (FST = 1) from (u0, v0) texels at 1:1 over [x0, x1) x [y0, y1).
void tsprite(Rig& r, int x0, int y0, int x1, int y1, int u0, int v0, uint32_t rgba = 0x80808080u, uint32_t abe = 0) {
	r.w(kPrim, 6 | 1u << 4 | abe << 6 | 1u << 8);
	r.w(kRgbaq, rgba);
	r.w(kUv, uint64_t(u0 * 16) | uint64_t(v0 * 16) << 16);
	r.w(kXyz2, uint64_t(uint32_t(x0 * 16)) | uint64_t(uint32_t(y0 * 16)) << 16);
	r.w(kUv, uint64_t((u0 + x1 - x0) * 16) | uint64_t((v0 + y1 - y0) * 16) << 16);
	r.w(kXyz2, uint64_t(uint32_t(x1 * 16)) | uint64_t(uint32_t(y1 * 16)) << 16);
	r.flush();
}
void upload(Rig& r, uint32_t dbp, uint32_t dbw, uint32_t p, uint32_t w, uint32_t h, const std::vector<uint32_t>& words) {
	r.w(kBitbltbuf, uint64_t(dbp) << 32 | uint64_t(dbw) << 48 | uint64_t(p) << 56);
	r.w(kTrxpos, 0);
	r.w(kTrxreg, uint64_t(w) | uint64_t(h) << 32);
	r.w(kTrxdir, 0);
	r.flush();
	std::vector<Qword> q;
	for (size_t i = 0; i < words.size(); i += 4) {
		auto g = [&](size_t k) { return k < words.size() ? uint64_t(words[k]) : 0; };
		q.push_back(Qword{g(i) | g(i + 1) << 32, g(i + 2) | g(i + 3) << 32});
	}
	r.image(q);
}
void bsprite(Rig& r, int x0, int y0, int x1, int y1, uint32_t c) {
	r.w(kPrim, 6 | 1u << 6);
	r.w(kRgbaq, c);
	r.w(kXyz2, uint64_t(uint32_t(x0 * 16)) | uint64_t(uint32_t(y0 * 16)) << 16);
	r.w(kXyz2, uint64_t(uint32_t(x1 * 16)) | uint64_t(uint32_t(y1 * 16)) << 16);
	r.flush();
}
}  // namespace

// DECAL with a CT32 texture copies texels 1:1; MODULATE with 0x80 is the identity and with
// 0x40 halves; the frame keeps the texel alpha (TCC = 1).
RT_TEST(texture_ct32_tfx) {
	Rig r;
	r.setup(0, 1, psm::kCt32, 64, 16);
	r.display(0, 1, psm::kCt32, 64, 16);
	std::vector<uint32_t> tex(16 * 16);
	for (uint32_t y = 0; y < 16; ++y)
		for (uint32_t x = 0; x < 16; ++x) tex[y * 16 + x] = (x * 16) | (y * 16) << 8 | 0x40u << 16 | 0x80000000u;
	upload(r, 1000, 1, psm::kCt32, 16, 16, tex);
	r.w(kTex0_1, tex0(1000, 1, psm::kCt32, 4, 4, 1, 1));
	tsprite(r, 0, 0, 16, 16, 0, 0);
	r.w(kTex0_1, tex0(1000, 1, psm::kCt32, 4, 4, 1, 0));
	tsprite(r, 16, 0, 32, 16, 0, 0, 0x80808080u);
	tsprite(r, 32, 0, 48, 16, 0, 0, 0x80404040u);
	const rt::gs::Frame f = r.gs.read_frame();
	RT_CHECK_EQ(at(f, 5, 7), 0xff000000u | 0x40u << 16 | 0x70u << 8 | 0x50u);
	RT_CHECK_EQ(at(f, 16 + 5, 7), at(f, 5, 7));
	RT_CHECK_EQ(at(f, 32 + 15, 15), 0xff000000u | 0x20u << 16 | 0x78u << 8 | 0x78u);
	RT_CHECK_EQ(r.gs.read_pixel(psm::kCt32, 0, 1, 3, 3) >> 24, 0x80u);
	RT_CHECK_EQ(r.gs.stats().textured, 3u);
	RT_CHECK_EQ(r.gs.unsupported().tex_psm, 0u);
}

// CLUT8 (CSM1, CT32: bits 3 and 4 of the index swapped in the 16x16 layout), CLUT4 with CSA,
// a CT16 CLUT expanded by TEXA (with AEM), and REPEAT wrapping.
RT_TEST(texture_clut) {
	Rig r;
	r.setup(0, 1, psm::kCt32, 64, 16);
	r.display(0, 1, psm::kCt32, 64, 16);
	// The CLUT8 at block 2000 as a 16x16 CT32 picture: pixel (x, y) holds entry
	// (y >> 1) * 32 + (y & 1) * 8 + (x >> 3) * 16 + (x & 7), coloured by its index.
	std::vector<uint32_t> clut(256);
	for (uint32_t y = 0; y < 16; ++y)
		for (uint32_t x = 0; x < 16; ++x) {
			const uint32_t e = (y >> 1) * 32 + (y & 1) * 8 + (x >> 3) * 16 + (x & 7);
			clut[y * 16 + x] = e | (255 - e) << 8 | 0x11u << 16 | 0x80000000u;
		}
	upload(r, 2000, 1, psm::kCt32, 16, 16, clut);
	std::vector<uint32_t> t8(64);  // a T8 texture 16x16 with index = y * 16 + x
	for (uint32_t i = 0; i < 256; ++i) t8[i / 4] |= i << (8 * (i % 4));
	upload(r, 2100, 1, psm::kT8, 16, 16, t8);
	r.w(kTex0_1, tex0(2100, 1, psm::kT8, 4, 4, 1, 1, 2000, psm::kCt32, 0, 0, 1));
	tsprite(r, 0, 0, 16, 16, 0, 0);
	rt::gs::Frame f = r.gs.read_frame();
	for (uint32_t e : {0u, 7u, 8u, 15u, 16u, 24u, 100u, 255u})
		RT_CHECK_EQ(at(f, e % 16, e / 16), 0xff000000u | 0x11u << 16 | (255 - e) << 8 | e);
	// A CT32 CLUT4 (8x2) loaded at CSA 1 and drawn with CSA 1; T4 index = x.
	std::vector<uint32_t> c4(16);
	for (uint32_t i = 0; i < 16; ++i) c4[i] = 0x80000000u | (i * 16) << 16;
	upload(r, 2200, 1, psm::kCt32, 8, 2, c4);
	std::vector<uint32_t> t4(32);
	for (uint32_t i = 0; i < 256; ++i) t4[i / 8] |= (i % 16) << (4 * (i % 8));
	upload(r, 2300, 1, psm::kT4, 16, 16, t4);
	r.w(kTex0_1, tex0(2300, 1, psm::kT4, 4, 4, 1, 1, 2200, psm::kCt32, 0, 1, 1));
	tsprite(r, 16, 0, 32, 16, 0, 0);
	f = r.gs.read_frame();
	RT_CHECK_EQ(at(f, 16 + 3, 9), 0xff000000u | 0x30u << 16);
	RT_CHECK_EQ(at(f, 16 + 15, 0), 0xff000000u | 0xf0u << 16);
	// A CT16 CLUT4 expanded by TEXA: the A bit selects TA1, clear selects TA0, AEM makes black
	// transparent. Blended over white with (Cs - Cd) * As + Cd to see the alpha.
	auto pk = [](uint32_t lo, uint32_t hi) { return lo | hi << 16; };
	std::vector<uint32_t> c16(8, 0);
	c16[0] = pk(0x001f | 0x8000, 0x03e0);  // entry 0 red with A, entry 1 green without
	c16[1] = pk(0x0000, 0x7c00);           // entry 2 black (AEM: alpha 0), entry 3 blue
	upload(r, 2400, 1, psm::kCt16, 8, 2, c16);
	r.w(kTexa, 0x80u | 1u << 15 | uint64_t(0x40) << 32);  // TA0 0x80, AEM, TA1 0x40
	r.w(kTex0_1, tex0(2300, 1, psm::kT4, 4, 4, 1, 1, 2400, psm::kCt16, 0, 0, 1));
	r.w(kAlpha1, 0u | 1u << 2 | 0u << 4 | 1u << 6);
	r.flush();
	r.sprite(32, 0, 64, 16, 0x80ffffffu);
	tsprite(r, 32, 0, 48, 16, 0, 0, 0x80808080u, 1);
	f = r.gs.read_frame();
	RT_CHECK_EQ(at(f, 32, 0), 0xff7f7fffu);  // red at As 0x40: half way from white
	RT_CHECK_EQ(at(f, 33, 0), 0xff00ff00u);  // green at TA0 0x80: opaque
	RT_CHECK_EQ(at(f, 34, 0), 0xffffffffu);  // black with AEM: transparent
	RT_CHECK_EQ(at(f, 35, 0), 0xffff0000u);
	// REPEAT: u 16..31 wraps to 0..15 on a 16-wide texture.
	tsprite(r, 48, 0, 64, 16, 16, 0, 0x80808080u, 0);
	RT_CHECK_EQ(at(r.gs.read_frame(), 48 + 1, 0), 0xff00ff00u);
	RT_CHECK_EQ(r.gs.stats().clut_loads, 3u);
}

// Z test (GEQUAL, GREATER), ZMSK, alpha test with AFAIL, DATE, FBA, PABE, Gouraud shading,
// fog, and the local->local copy.
RT_TEST(pipeline_tests) {
	Rig r;
	r.setup(0, 1, psm::kCt32, 64, 32);
	r.display(0, 1, psm::kCt32, 64, 32);
	r.w(kZbuf1, uint64_t(64));        // Z32 at block 64 * 32
	r.w(kTest1, 1u << 16 | 1u << 17);  // ZTE, ALWAYS
	r.flush();
	auto zs = [&](int x0, int x1, uint32_t z, uint32_t rgba) {
		r.w(kPrim, 6);
		r.w(kRgbaq, rgba);
		r.w(kXyz2, uint64_t(uint32_t(x0 * 16)) | uint64_t(z) << 32);
		r.w(kXyz2, uint64_t(uint32_t(x1 * 16)) | uint64_t(16 * 16) << 16 | uint64_t(z) << 32);
		r.flush();
	};
	zs(0, 32, 100, kRed);
	r.w(kTest1, 1u << 16 | 2u << 17);  // GEQUAL
	r.flush();
	zs(0, 8, 99, kGreen);
	zs(8, 16, 100, kGreen);
	r.w(kTest1, 1u << 16 | 3u << 17);  // GREATER
	r.flush();
	zs(16, 24, 100, kBlue);
	zs(24, 32, 101, kBlue);
	rt::gs::Frame f = r.gs.read_frame();
	RT_CHECK_EQ(at(f, 4, 4), 0xff0000ffu);
	RT_CHECK_EQ(at(f, 12, 4), 0xff00ff00u);
	RT_CHECK_EQ(at(f, 20, 4), 0xff0000ffu);
	RT_CHECK_EQ(at(f, 28, 4), 0xffff0000u);
	RT_CHECK_EQ(r.gs.read_pixel(psm::kZ32, 64 * 32, 1, 28, 4), 101u);
	r.w(kZbuf1, uint64_t(64) | uint64_t(1) << 32);  // ZMSK: tested, not written
	r.flush();
	zs(24, 32, 200, kWhite);
	RT_CHECK_EQ(r.gs.read_pixel(psm::kZ32, 64 * 32, 1, 28, 4), 101u);
	RT_CHECK_EQ(at(r.gs.read_frame(), 28, 4), 0xffffffffu);
	// Alpha test GEQUAL 0x40: KEEP drops alpha 0x20 and draws 0x60; FB_ONLY draws.
	r.w(kTest1, 1u | 5u << 1 | 0x40u << 4);
	r.flush();
	r.sprite(32, 0, 40, 8, 0x200000ffu);
	r.sprite(40, 0, 48, 8, 0x6000ff00u);
	r.w(kTest1, 1u | 5u << 1 | 0x40u << 4 | 1u << 12);
	r.flush();
	r.sprite(48, 0, 56, 8, 0x20ff0000u);
	f = r.gs.read_frame();
	RT_CHECK_EQ(at(f, 33, 1), 0xff000000u);
	RT_CHECK_EQ(at(f, 41, 1), 0xff00ff00u);
	RT_CHECK_EQ(at(f, 49, 1), 0xffff0000u);
	// FBA sets alpha bit 7 on write; DATE with DATM 1 then passes only there.
	r.w(kTest1, 0);
	r.w(kFba1, 1);
	r.flush();
	r.sprite(32, 8, 40, 16, 0x10101010u);
	r.w(kFba1, 0);
	r.w(kTest1, 1u << 14 | 1u << 15);
	r.flush();
	r.sprite(32, 8, 48, 16, 0x80ffffffu);
	f = r.gs.read_frame();
	RT_CHECK_EQ(at(f, 33, 9), 0xffffffffu);
	RT_CHECK_EQ(at(f, 41, 9), 0xff000000u);
	// PABE: blending to zero ((0 - 0) * As + 0) skips pixels with As < 0x80.
	r.w(kTest1, 0);
	r.w(kAlpha1, 2u | 2u << 2 | 0u << 4 | 2u << 6);
	r.w(kPabe, 1);
	r.flush();
	bsprite(r, 48, 8, 56, 16, 0x7f00ff00u);
	bsprite(r, 56, 8, 64, 16, 0x80ff0000u);
	f = r.gs.read_frame();
	RT_CHECK_EQ(at(f, 49, 9), 0xff00ff00u);
	RT_CHECK_EQ(at(f, 57, 9), 0xff000000u);
	r.w(kPabe, 0);
	// Gouraud: a ramp from black to red across a 16-pixel quad (a strip of two triangles).
	r.w(kPrim, 4 | 1u << 3);
	r.w(kRgbaq, 0x80000000u);
	r.w(kXyz2, uint64_t(16 * 16) << 16);
	r.w(kRgbaq, 0x800000ffu);
	r.w(kXyz2, uint64_t(16 * 16) | uint64_t(16 * 16) << 16);
	r.w(kRgbaq, 0x80000000u);
	r.w(kXyz2, uint64_t(32 * 16) << 16);
	r.w(kRgbaq, 0x800000ffu);
	r.w(kXyz2, uint64_t(16 * 16) | uint64_t(32 * 16) << 16);
	r.flush();
	f = r.gs.read_frame();
	RT_CHECK_EQ(at(f, 0, 20) & 0xff, 0u);
	RT_CHECK((at(f, 8, 20) & 0xff) >= 0x78 && (at(f, 8, 20) & 0xff) <= 0x80);
	RT_CHECK((at(f, 15, 20) & 0xff) >= 0xee);
	RT_CHECK_EQ(r.gs.stats().gouraud, 2u);
	// Fog: F = 0 gives the fog colour; F = 255 gives (255 * C + FOGCOL) >> 8.
	r.w(kFogcol, 0x00ff00u);
	r.w(kPrim, 6 | 1u << 5);
	r.w(kRgbaq, 0x800000ffu);
	r.w(kXyzf2, uint64_t(16 * 16) | uint64_t(16 * 16) << 16);
	r.w(kXyzf2, uint64_t(24 * 16) | uint64_t(24 * 16) << 16);
	r.w(kXyzf2, uint64_t(24 * 16) | uint64_t(16 * 16) << 16);
	r.w(kXyzf2, uint64_t(32 * 16) | uint64_t(24 * 16) << 16 | uint64_t(255) << 56);
	r.flush();
	f = r.gs.read_frame();
	RT_CHECK_EQ(at(f, 17, 17), 0xff00ff00u);
	RT_CHECK_EQ(at(f, 25, 17), 0xff0000feu);
	// Local->local: copy the 8x8 corner at (0, 0) to (40, 20).
	r.w(kBitbltbuf, uint64_t(1) << 16 | uint64_t(1) << 48);
	r.w(kTrxpos, uint64_t(40) << 32 | uint64_t(20) << 48);
	r.w(kTrxreg, uint64_t(8) | uint64_t(8) << 32);
	r.w(kTrxdir, 2);
	r.flush();
	f = r.gs.read_frame();
	RT_CHECK_EQ(at(f, 44, 24), at(f, 4, 4));
	RT_CHECK_EQ(r.gs.stats().local_copies, 1u);
	RT_CHECK_EQ(r.gs.unsupported().transfer_dir, 0u);
}

// Bilinear (TEX1.MMAG): texel centres are exact, halfway between two texels averages them.
RT_TEST(texture_bilinear) {
	Rig r;
	r.setup(0, 1, psm::kCt32, 32, 8);
	r.display(0, 1, psm::kCt32, 32, 8);
	upload(r, 1000, 1, psm::kCt32, 2, 1, {0x80000000u, 0x800000feu});
	r.w(kTex0_1, tex0(1000, 1, psm::kCt32, 1, 0, 1, 1));
	r.w(kClamp1, 1u | 1u << 2);
	r.w(kTex1_1, 1u << 5);
	r.w(kPrim, 6 | 1u << 4 | 1u << 8);
	r.w(kUv, uint64_t(8) | uint64_t(8) << 16);  // texel centre 0.5
	r.w(kXyz2, 0);
	r.w(kUv, uint64_t(8 + 16) | uint64_t(8) << 16);  // one texel over 16 pixels
	r.w(kXyz2, uint64_t(16 * 16) | uint64_t(1 * 16) << 16);
	r.flush();
	const rt::gs::Frame f = r.gs.read_frame();
	RT_CHECK_EQ(at(f, 0, 0), 0xff000000u);
	RT_CHECK_EQ(at(f, 8, 0), 0xff00007fu);
}

// The PCRTC: two circuits merged by ALP (and over BGCOLOR with SLBG), and field mode read at
// half height, line-doubled on request.
RT_TEST(crtc_merge_field) {
	Rig r;
	r.setup(0, 1, psm::kCt32, 64, 32);
	r.sprite(0, 0, 64, 16, 0x800000ffu);
	r.sprite(0, 16, 64, 32, 0x80ff0000u);
	r.priv64(0x0000, 3 | 1u << 5 | uint64_t(0x80) << 8);  // EN1, EN2, MMOD = ALP, ALP 0x80
	r.priv64(0x0070, uint64_t(1) << 9);
	r.priv64(0x0090, uint64_t(1) << 9 | uint64_t(16) << 43);  // circuit 2 from DBY 16
	const uint64_t disp = uint64_t(63) << 32 | uint64_t(15) << 44;
	r.priv64(0x0080, disp);
	r.priv64(0x00a0, disp);
	rt::gs::Frame f = r.gs.read_frame();
	RT_CHECK_EQ(f.width, 64u);
	RT_CHECK_EQ(f.height, 16u);
	RT_CHECK_EQ(at(f, 3, 3), 0xff7f0080u);
	r.priv64(0x0000, 3 | 1u << 5 | 1u << 7 | uint64_t(0xff) << 8);
	r.priv64(0x00e0, 0x00ff00u);
	RT_CHECK_EQ(at(r.gs.read_frame(), 3, 3), 0xff0000ffu);
	r.priv64(0x0000, 1);
	r.priv64(0x0020, 3);  // SMODE2 INT | FFMD
	r.priv64(0x0080, uint64_t(63) << 32 | uint64_t(31) << 44);
	f = r.gs.read_frame();
	RT_CHECK_EQ(f.height, 16u);
	f = r.gs.read_frame(true);
	RT_CHECK_EQ(f.height, 32u);
	RT_CHECK_EQ(at(f, 0, 31), 0xff0000ffu);
}

// Multipass: a Gouraud, Z-interpolated triangle drawn again in another vertex order with
// ZTST GEQUAL must pass on every pixel it covered (interpolation independent of kick order).
RT_TEST(multipass_z_equal) {
	Rig r;
	r.setup(0, 2, psm::kCt32, 128, 64);
	r.display(0, 2, psm::kCt32, 128, 64);
	r.w(kZbuf1, uint64_t(100));
	r.w(kTest1, 1u << 16 | 1u << 17);
	r.flush();
	const uint32_t vx[3][2] = {{3 * 16 + 5, 2 * 16 + 1}, {120 * 16 + 9, 17 * 16 + 3}, {40 * 16 + 2, 61 * 16 + 14}};
	const uint32_t vz[3] = {0x123457u, 0x9abcdeu, 0x456789u};
	auto tri = [&](const int* ord, uint32_t rgba) {
		r.w(kPrim, 3 | 1u << 3);
		for (int k = 0; k < 3; ++k) {
			const int i = ord[k];
			r.w(kRgbaq, rgba);
			r.w(kXyz2, uint64_t(vx[i][0]) | uint64_t(vx[i][1]) << 16 | uint64_t(vz[i]) << 32);
		}
		r.flush();
	};
	const int first[3] = {0, 1, 2}, second[3] = {2, 0, 1};
	tri(first, kRed);
	const uint64_t n1 = r.gs.pixels_written();
	r.w(kTest1, 1u << 16 | 2u << 17);
	r.flush();
	tri(second, kGreen);
	RT_CHECK(n1 > 1000);
	RT_CHECK_EQ(r.gs.pixels_written() - n1, n1);
	uint64_t red = 0;
	const rt::gs::Frame f = r.gs.read_frame();
	for (uint32_t y = 0; y < 64; ++y)
		for (uint32_t x = 0; x < 128; ++x) red += at(f, x, y) == 0xff0000ffu;
	RT_CHECK_EQ(red, 0u);
}

// SoftGs and rt_render address pixels by our own swizzle tables (swz::table_address); they must
// give the reference emulator's (ARMSX2's) GSLocalMemory::PixelAddress* for every mode (with an
// external checkout under RT_GS_PIN_DIR; otherwise the test only prints skip).
RT_TEST(swizzle_tables_match_pin) {
#if RT_GS_TEST_PIN
	const uint32_t modes[] = {0x00, 0x01, 0x02, 0x0a, 0x13, 0x14, 0x1b, 0x24, 0x2c, 0x30, 0x31, 0x32, 0x3a};
	uint64_t seed = 0x9e3779b97f4a7c15ull;
	auto next = [&seed](uint32_t n) {
		seed = seed * 6364136223846793005ull + 1442695040888963407ull;
		return uint32_t(seed >> 33) % n;
	};
	for (uint32_t m : modes) {
		rt::gs::swz::Swizzle z;
		RT_CHECK(rt::gs::swz::swizzle(m, &z));
		uint64_t bad = 0;
		for (int y = 0; y < 160; ++y)  // every pixel of a corner across page boundaries
			for (int x = 0; x < 288; ++x) {
				uint32_t want = 0;
				RT_CHECK(rt::gs::pin::pixel_address(m, x, y, 37, 5, &want));
				bad += rt::gs::swz::table_address(z, x, y, 37, 5) != want;
			}
		for (int i = 0; i < 200000; ++i) {  // random bases, widths and positions (x < 4096)
			const int x = int(next(4096)), y = int(next(2048));
			const uint32_t bp = next(16384), bw = next(64);
			uint32_t want = 0;
			rt::gs::pin::pixel_address(m, x, y, bp, bw, &want);
			bad += rt::gs::swz::table_address(z, x, y, bp, bw) != want;
		}
		if (bad) std::fprintf(stderr, "swizzle 0x%02x: %llu addresses differ from the pin's\n", m, (unsigned long long)bad);
		RT_CHECK_EQ(bad, 0u);
	}
#else
	std::printf("skip: no pin GS sources (RT_GS_PIN_DIR)\n");
#endif
	rt::gs::swz::Swizzle z;
	RT_CHECK(!rt::gs::swz::swizzle(0x33, &z));
}

// A few addresses of the GS's layout by hand [T GS User's Manual 8.3]: CT32's block 1 is
// right of block 0 (word 64), block 2 below it; the next page follows the first page's 32
// blocks; Z32 flips block bits 3 and 4; T4's second column of nibbles in a block.
RT_TEST(swizzle_known_addresses) {
	uint32_t a = 0;
	RT_CHECK(rt::gs::swz::pixel_address(0x00, 8, 0, 0, 1, &a));
	RT_CHECK_EQ(a, 64u);
	RT_CHECK(rt::gs::swz::pixel_address(0x00, 0, 8, 0, 1, &a));
	RT_CHECK_EQ(a, 128u);
	RT_CHECK(rt::gs::swz::pixel_address(0x00, 1, 1, 0, 1, &a));
	RT_CHECK_EQ(a, 3u);
	RT_CHECK(rt::gs::swz::pixel_address(0x00, 64, 0, 0, 2, &a));
	RT_CHECK_EQ(a, 2048u);
	RT_CHECK(rt::gs::swz::pixel_address(0x00, 0, 32, 0, 2, &a));
	RT_CHECK_EQ(a, 4096u);
	RT_CHECK(rt::gs::swz::pixel_address(0x30, 0, 0, 0, 1, &a));
	RT_CHECK_EQ(a, 24u * 64u);
	RT_CHECK(rt::gs::swz::pixel_address(0x00, 0, 0, 3, 1, &a));
	RT_CHECK_EQ(a, 3u * 64u);
	RT_CHECK(rt::gs::swz::pixel_address(0x02, 0, 1, 0, 1, &a));
	RT_CHECK_EQ(a, 4u);
	RT_CHECK(rt::gs::swz::pixel_address(0x14, 1, 0, 0, 1, &a));
	RT_CHECK_EQ(a, 8u);
}

// The span solver against a direct evaluation of the edge functions: random sub-pixel
// triangles (both windings, thin and wide, partly outside the scissor) must cover exactly the
// pixels where all three edge functions pass with the top-left rule.
RT_TEST(triangle_span_matches_edges) {
	uint64_t seed = 12345;
	auto next = [&seed](uint32_t n) {
		seed = seed * 6364136223846793005ull + 1442695040888963407ull;
		return uint32_t(seed >> 33) % n;
	};
	const int W = 96, H = 64, sx1 = 80, sy1 = 50;  // scissor [0, 80] x [0, 50]
	for (int t = 0; t < 60; ++t) {
		Rig r;
		r.setup(0, 2, psm::kCt32, W, H);
		r.display(0, 2, psm::kCt32, W, H);
		r.sprite(0, 0, W, H, 0x80000000u);
		r.w(kScissor1, uint64_t(sx1) << 16 | uint64_t(sy1) << 48);
		int32_t vx[3], vy[3];
		const bool thin = t % 3 == 0;
		for (int k = 0; k < 3; ++k) {
			vx[k] = int32_t(next(W * 16 + 32));
			vy[k] = thin && k == 2 ? vy[1] + int32_t(next(40)) : int32_t(next(H * 16 + 32));
		}
		r.w(kPrim, 3);
		r.w(kRgbaq, kWhite);
		for (int k = 0; k < 3; ++k) r.w(kXyz2, uint64_t(uint32_t(vx[k])) | uint64_t(uint32_t(vy[k])) << 16);
		const uint64_t n0 = r.gs.pixels_written() + 0;
		r.flush();
		const uint64_t drawn = r.gs.pixels_written() - n0;
		// The reference: edge functions at every pixel of the frame.
		int ix[3] = {0, 1, 2};
		const int64_t area = int64_t(vx[1] - vx[0]) * (vy[2] - vy[0]) - int64_t(vy[1] - vy[0]) * (vx[2] - vx[0]);
		if (area < 0) std::swap(ix[1], ix[2]);
		const rt::gs::Frame f = r.gs.read_frame();
		uint64_t want = 0, bad = 0;
		for (int py = 0; py < H; ++py)
			for (int px = 0; px < W; ++px) {
				bool in = area != 0 && px <= sx1 && py <= sy1;
				for (int e = 0; e < 3 && in; ++e) {
					const int a = ix[e], b = ix[(e + 1) % 3];
					const int64_t dx = vx[b] - vx[a], dy = vy[b] - vy[a];
					const int64_t w = dx * (py * 16 - vy[a]) - dy * (px * 16 - vx[a]);
					in = w > 0 || (w == 0 && (dy < 0 || (dy == 0 && dx > 0)));
				}
				// The bounding box of the vertices bounds the coverage too.
				in = in && px * 16 >= std::min({vx[0], vx[1], vx[2]}) && px * 16 <= std::max({vx[0], vx[1], vx[2]}) &&
				     py * 16 >= std::min({vy[0], vy[1], vy[2]}) && py * 16 <= std::max({vy[0], vy[1], vy[2]});
				want += in;
				bad += in != (at(f, uint32_t(px), uint32_t(py)) == 0xffffffffu);
			}
		RT_CHECK_EQ(bad, 0u);
		RT_CHECK_EQ(drawn, want);
	}
}

// T8H/T4HL/T4HH live in the top byte (nibbles) of a CT32 word: writing them keeps the colour
// below, and image transfers in these modes are accepted (fonts are uploaded this way).
// load_vram replaces local memory as a whole (offline replays of a captured image).
RT_TEST(load_vram) {
	rt::gs::SoftGs a, b;
	a.write_pixel(0x00 /* CT32 */, 0x100, 2, 70, 9, 0xdeadbeefu);
	a.write_pixel(0x13 /* T8 */, 0x2000, 4, 3, 200, 0x5au);
	std::vector<uint8_t> image(a.vram(), a.vram() + rt::gs::SoftGs::kVramBytes);
	b.write_pixel(0x00, 0, 1, 0, 0, 0x12345678u);
	b.load_vram(image.data());
	RT_CHECK_EQ(b.read_pixel(0x00, 0x100, 2, 70, 9), 0xdeadbeefu);
	RT_CHECK_EQ(b.read_pixel(0x13, 0x2000, 4, 3, 200), 0x5au);
	RT_CHECK_EQ(b.read_pixel(0x00, 0, 1, 0, 0), 0u);
	RT_CHECK(std::memcmp(b.vram(), image.data(), image.size()) == 0);
}

RT_TEST(high_bit_index_formats) {
	rt::gs::SoftGs g;
	g.write_pixel(0x00 /* CT32 */, 0, 1, 5, 7, 0x00112233u);
	g.write_pixel(0x2c /* T4HH */, 0, 1, 5, 7, 0xAu);
	g.write_pixel(0x24 /* T4HL */, 0, 1, 5, 7, 0x5u);
	RT_CHECK_EQ(g.read_pixel(0x00, 0, 1, 5, 7), 0xA5112233u);
	RT_CHECK_EQ(g.read_pixel(0x1b /* T8H */, 0, 1, 5, 7), 0xA5u);
	RT_CHECK_EQ(g.read_pixel(0x2c, 0, 1, 5, 7), 0xAu);
	RT_CHECK_EQ(g.read_pixel(0x24, 0, 1, 5, 7), 0x5u);
	g.write_pixel(0x1b, 0, 1, 5, 7, 0x3Cu);
	RT_CHECK_EQ(g.read_pixel(0x00, 0, 1, 5, 7), 0x3C112233u);
}

// gs_image's 32-bit fast path (CT32, Z32) against swz::pixel_address: an odd-sized
// rectangle at an offset (including one that wraps at x = 2048), fed in uneven chunks with
// words past its end, must land on exactly those words and leave every other byte alone.
RT_TEST(image_ct32_fast_path) {
	struct Case { uint32_t p, dbp, dbw, sx, sy, w, h; };
	const Case cases[] = {{psm::kCt32, 96, 3, 37, 5, 13, 9}, {psm::kZ32, 1024, 2, 3, 70, 21, 4},
	                      {psm::kCt32, 0, 32, 2040, 2045, 13, 6}};
	for (const Case& c : cases) {
		Rig r;
		r.w(kBitbltbuf, uint64_t(c.dbp) << 32 | uint64_t(c.dbw) << 48 | uint64_t(c.p) << 56);
		r.w(kTrxpos, uint64_t(c.sx) << 32 | uint64_t(c.sy) << 48);
		r.w(kTrxreg, uint64_t(c.w) | uint64_t(c.h) << 32);
		r.w(kTrxdir, 0);
		r.flush();
		const size_t n = size_t(c.w) * c.h, nq = (n + 3) / 4 + 2;  // two quadwords past the end
		std::vector<Qword> q(nq);
		auto word = [](size_t i) { return uint32_t(0x9e3779b9u * uint32_t(i + 1)); };
		for (size_t i = 0; i < nq; ++i)
			q[i] = Qword{uint64_t(word(4 * i)) | uint64_t(word(4 * i + 1)) << 32,
			             uint64_t(word(4 * i + 2)) | uint64_t(word(4 * i + 3)) << 32};
		for (size_t at = 0, k = 1; at < nq; at += k, k = k % 3 + 1)  // chunks of 1, 2, 3 quadwords
			r.gs.gs_image(Path::P2, q.data() + at, std::min(k, nq - at));
		std::vector<uint8_t> want(rt::gs::SoftGs::kVramBytes, 0);
		for (size_t i = 0; i < n; ++i) {
			const int x = int((c.sx + i % c.w) & 2047), y = int((c.sy + i / c.w) & 2047);
			uint32_t a = 0;
			RT_CHECK(rt::gs::swz::pixel_address(c.p, x, y, c.dbp, c.dbw, &a));
			const uint32_t v = word(i);
			std::memcpy(&want[(size_t(a) * 4) % want.size()], &v, 4);
		}
		RT_CHECK(std::memcmp(want.data(), r.gs.vram(), want.size()) == 0);
	}
}

// R4: the 16-, 8- and 4-bit uploads stored through the swizzle tables (local_memory.cpp image),
// against pixel_address and the element layout of store_elem.
RT_TEST(image_small_fast_path) {
	struct Case { uint32_t p, dbp, dbw, sx, sy, w, h; };
	const Case cases[] = {{psm::kCt16, 96, 3, 37, 5, 13, 9},  {psm::kCt16s, 640, 4, 3, 70, 21, 4},
	                      {psm::kT8, 0x3000, 2, 5, 3, 27, 11}, {psm::kT8, 0, 32, 2040, 2045, 16, 6},
	                      {psm::kT4, 0x2800, 4, 9, 1, 31, 7},  {psm::kZ16s, 0xd2 * 32, 10, 0, 0, 64, 3}};
	for (const Case& c : cases) {
		Rig r;
		r.w(kBitbltbuf, uint64_t(c.dbp) << 32 | uint64_t(c.dbw) << 48 | uint64_t(c.p) << 56);
		r.w(kTrxpos, uint64_t(c.sx) << 32 | uint64_t(c.sy) << 48);
		r.w(kTrxreg, uint64_t(c.w) | uint64_t(c.h) << 32);
		r.w(kTrxdir, 0);
		r.flush();
		const uint32_t bpp = rt::gs::mem::bpp_of(c.p);
		const size_t n = size_t(c.w) * c.h, per = 128 / bpp, nq = (n + per - 1) / per + 2;
		std::vector<Qword> q(nq);
		auto word = [](size_t i) { return uint64_t(0x9e3779b97f4a7c15ull * uint64_t(i + 1)); };
		for (size_t i = 0; i < nq; ++i) q[i] = Qword{word(2 * i), word(2 * i + 1)};
		for (size_t at = 0, k = 1; at < nq; at += k, k = k % 3 + 1)
			r.gs.gs_image(Path::P2, q.data() + at, std::min(k, nq - at));
		std::vector<uint8_t> want(rt::gs::SoftGs::kVramBytes, 0);
		for (size_t i = 0; i < n; ++i) {
			const int x = int((c.sx + i % c.w) & 2047), y = int((c.sy + i / c.w) & 2047);
			uint32_t a = 0;
			RT_CHECK(rt::gs::swz::pixel_address(c.p, x, y, c.dbp, c.dbw, &a));
			const size_t bit = i * bpp;
			const uint64_t src = (bit / 64) % 2 == 0 ? q[bit / 128].lo : q[bit / 128].hi;
			const uint32_t v = uint32_t((src >> (bit % 64)) & ((uint64_t(1) << bpp) - 1));
			if (bpp == 16) {
				want[(size_t(a) * 2) % want.size()] = uint8_t(v);
				want[(size_t(a) * 2 + 1) % want.size()] = uint8_t(v >> 8);
			} else if (bpp == 8) {
				want[size_t(a) % want.size()] = uint8_t(v);
			} else {
				uint8_t& b = want[(size_t(a) >> 1) % want.size()];
				b = (a & 1) ? uint8_t((b & 0x0f) | (v << 4)) : uint8_t((b & 0xf0) | v);
			}
		}
		RT_CHECK(std::memcmp(want.data(), r.gs.vram(), want.size()) == 0);
	}
}

// R6b: with set_skip_same, a transfer that carries the same data as the same transfer last time,
// its pages not stamped since, is not stored again; a write to its pages in between, other data, or
// other pieces store it. The memory after each step is what storing every piece gives.
RT_TEST(image_skip_same) {
	struct Case { uint32_t p, dbp, dbw, sx, sy, w, h; };
	const Case cases[] = {{psm::kT8, 0x3000, 2, 5, 3, 27, 11}, {psm::kT4, 0x2800, 4, 9, 1, 31, 7},
	                      {psm::kCt32, 96, 3, 37, 5, 13, 9}, {psm::kCt16, 640, 4, 3, 70, 21, 4}};
	for (const Case& c : cases) {
		rt::gs::LocalMemory m, ref;
		m.set_skip_same(true);
		const uint32_t bpp = rt::gs::mem::bpp_of(c.p);
		const size_t n = size_t(c.w) * c.h, per = 128 / bpp, nq = (n + per - 1) / per;
		auto data = [&](uint64_t seed) {
			std::vector<Qword> q(nq);
			for (size_t i = 0; i < nq; ++i)
				q[i] = Qword{0x9e3779b97f4a7c15ull * (2 * i + seed), 0xbf58476d1ce4e5b9ull * (2 * i + 1 + seed)};
			return q;
		};
		auto send = [&](rt::gs::LocalMemory& mm, const std::vector<Qword>& q, size_t chunk) {
			mm.set_bitbltbuf(uint64_t(c.dbp) << 32 | uint64_t(c.dbw) << 48 | uint64_t(c.p) << 56);
			mm.set_trxpos(uint64_t(c.sx) << 32 | uint64_t(c.sy) << 48);
			mm.set_trxreg(uint64_t(c.w) | uint64_t(c.h) << 32);
			mm.start_transfer();
			for (size_t at = 0; at < q.size(); at += chunk) mm.image(q.data() + at, std::min(chunk, q.size() - at));
			RT_CHECK(!mm.transfer_active());
		};
		auto same = [&] { return std::memcmp(m.data(), ref.data(), rt::gs::LocalMemory::kBytes) == 0; };
		const std::vector<Qword> a = data(1), b = data(7);
		send(m, a, 3), send(ref, a, 3);
		RT_CHECK(same());
		const uint64_t s0 = m.stats().skipped_qwords;
		send(m, a, 3), send(ref, a, 3);  // the same again: skipped
		RT_CHECK(same());
		RT_CHECK_EQ(m.stats().skipped_qwords - s0, uint64_t(nq));
		// A write to the pages in between (another transfer over the first texel): stored again.
		auto poke = [&](rt::gs::LocalMemory& mm) {
			const Qword z[1] = {Qword{0x0123456789abcdefull, 0xfedcba9876543210ull}};
			mm.set_bitbltbuf(uint64_t(c.dbp) << 32 | uint64_t(c.dbw) << 48 | uint64_t(psm::kCt32) << 56);
			mm.set_trxpos(0);
			mm.set_trxreg(uint64_t(4) | uint64_t(1) << 32);
			mm.start_transfer();
			mm.image(z, 1);
		};
		poke(m), poke(ref);
		const uint64_t s1 = m.stats().skipped_qwords;
		send(m, a, 3), send(ref, a, 3);
		RT_CHECK(same());
		RT_CHECK_EQ(m.stats().skipped_qwords, s1);
		send(m, b, 3), send(ref, b, 3);  // other data
		RT_CHECK(same());
		RT_CHECK_EQ(m.stats().skipped_qwords, s1);
		send(m, b, 2), send(ref, b, 2);  // the same data in other pieces
		RT_CHECK(same());
		RT_CHECK_EQ(m.stats().skipped_qwords, s1);
		send(m, b, 2), send(ref, b, 2);
		RT_CHECK(same());
		RT_CHECK_EQ(m.stats().skipped_qwords - s1, uint64_t(nq));
	}
}

namespace {

// A random scene written straight into a SoftGs: CT32 and CT16 frames, a Z buffer, T8 and CT32
// textures (some inside a frame being drawn: render to texture), CLUT loads between primitives,
// IMAGE uploads, scissors past the buffer width, and every pipeline switch the threads see.
struct SceneGen {
	uint64_t s;
	explicit SceneGen(uint64_t seed) : s(seed * 0x9E3779B97F4A7C15ull + 1) {}
	uint32_t next() {
		s ^= s << 13;
		s ^= s >> 7;
		s ^= s << 17;
		return uint32_t(s >> 11);
	}
	uint32_t below(uint32_t n) { return next() % n; }
};

void wr(rt::gs::SoftGs& g, uint8_t reg, uint64_t v, uint32_t flags = 0) {
	rt::gif::GsWrite w;
	w.reg = reg;
	w.value = v;
	w.flags = flags;
	g.gs_write(w);
}

void scene(rt::gs::SoftGs& g, uint64_t seed) {
	namespace r = rt::gif::reg;
	SceneGen R(seed);
	auto upload = [&](uint32_t dbp, uint32_t dbw, uint32_t p, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
		wr(g, r::kBitbltbuf, uint64_t(dbp) << 32 | uint64_t(dbw) << 48 | uint64_t(p) << 56);
		wr(g, r::kTrxpos, uint64_t(x) << 32 | uint64_t(y) << 48);
		wr(g, r::kTrxreg, uint64_t(w) | uint64_t(h) << 32);
		wr(g, r::kTrxdir, 0);
		const uint32_t bpp = p == psm::kT8 ? 8 : 32;
		std::vector<Qword> q((size_t(w) * h * bpp + 127) / 128);
		for (Qword& e : q) e = Qword{uint64_t(R.next()) << 32 | R.next(), uint64_t(R.next()) << 32 | R.next()};
		g.gs_image(Path::P2, q.data(), q.size());
	};
	upload(0x3000, 2, psm::kT8, 0, 0, 128, 64);    // an index texture
	upload(0x3400, 1, psm::kCt32, 0, 0, 16, 16);   // its CLUT (CSM1)
	upload(0x3800, 1, psm::kCt32, 0, 0, 64, 64);   // a colour texture
	wr(g, kPrmodecont, 1);
	wr(g, kXyoffset1, 0);
	wr(g, 0x3b /* TEXA */, 0x80ull << 32 | 0x40);
	wr(g, 0x4e /* ZBUF_1 */, uint64_t(0x100) | uint64_t(R.below(3)) << 24);
	for (int i = 0; i < 1500; ++i) {
		const uint32_t ev = R.below(100);
		if (ev < 6) {  // a frame: CT32 at page 0, CT16 at page 0x40, or CT32 at the colour texture
			const uint32_t k = R.below(3);
			const uint64_t fbp = k == 0 ? 0 : k == 1 ? 0x40 : 0x3800 / 32;
			const uint64_t fbw = k == 2 ? 1 : 4, p = k == 1 ? psm::kCt16 : psm::kCt32;
			wr(g, 0x4c /* FRAME_1 */, fbp | fbw << 16 | p << 24 | uint64_t(R.below(4) == 0 ? 0xff00ff00u : 0) << 32);
			// The scissor reaches past the buffer width now and then (rows alias further down).
			const uint64_t sx1 = R.below(5) == 0 ? 400 : fbw * 64 - 1;
			wr(g, 0x40 /* SCISSOR_1 */, uint64_t(R.below(8)) | sx1 << 16 | uint64_t(R.below(8)) << 32 | uint64_t(200) << 48);
			continue;
		}
		if (ev < 10) {  // TEST, ALPHA
			wr(g, 0x47 /* TEST_1 */, uint64_t(R.below(2)) | uint64_t(R.below(8)) << 1 | uint64_t(R.below(256)) << 4 |
			                             uint64_t(R.below(4)) << 12 | uint64_t(R.below(2)) << 14 | uint64_t(R.below(2)) << 15 |
			                             uint64_t(R.below(2)) << 16 | uint64_t(R.below(4)) << 17);
			wr(g, 0x42 /* ALPHA_1 */, uint64_t(R.below(3)) | uint64_t(R.below(3)) << 2 | uint64_t(R.below(3)) << 4 |
			                              uint64_t(R.below(3)) << 6 | uint64_t(R.below(256)) << 32);
			continue;
		}
		if (ev < 16) {  // a texture, with a CLUT load for T8; sometimes the frame at page 0 itself
			const uint32_t k = R.below(3);
			const uint64_t tbp = k == 0 ? 0x3000 : k == 1 ? 0x3800 : 0, tbw = k == 0 ? 2 : k == 1 ? 1 : 4;
			const uint64_t p = k == 0 ? psm::kT8 : psm::kCt32;
			const uint64_t t0 = tbp | tbw << 14 | p << 20 | uint64_t(6) << 26 | uint64_t(6) << 30 | uint64_t(R.below(2)) << 34 |
			                    uint64_t(R.below(4)) << 35 | uint64_t(0x3400) << 37 | uint64_t(1) << 61;
			wr(g, r::kTex0_1, t0, k == 0 ? rt::gif::kClutLoad : 0);
			wr(g, 0x14 /* TEX1_1 */, uint64_t(R.below(2)) << 5);
			wr(g, r::kClamp1, R.below(2));
			continue;
		}
		if (ev < 18) {  // overwrite the CLUT's source (a later CLUT load must see the new colours)
			upload(0x3400, 1, psm::kCt32, R.below(8), R.below(8), 8, 8);
			continue;
		}
		const uint32_t type = R.below(10) < 6 ? 3 : R.below(4) == 0 ? 0 : 6;  // triangle, point, sprite
		const uint64_t prim = type | uint64_t(R.below(2)) << 3 | uint64_t(R.below(3) != 0) << 4 | uint64_t(R.below(4) == 0) << 5 |
		                      uint64_t(R.below(2)) << 6 | uint64_t(R.below(2)) << 8;
		wr(g, r::kPrim, prim);
		const int nv = type == 3 ? 3 : type == 6 ? 2 : 1;
		const int cx = int(R.below(260)), cy = int(R.below(200));
		for (int v = 0; v < nv; ++v) {
			const uint64_t x = uint64_t(std::max(0, cx * 16 + int(R.below(1200)) - 600)) & 0xffff;
			const uint64_t y = uint64_t(std::max(0, cy * 16 + int(R.below(1200)) - 600)) & 0xffff;
			float q = 1.0f + float(R.below(100)) / 100.f;
			uint32_t qb;
			std::memcpy(&qb, &q, 4);
			wr(g, r::kRgbaq, uint64_t(R.next()) | uint64_t(qb) << 32);
			float st[2] = {float(R.below(1000)) / 1000.f, float(R.below(1000)) / 1000.f};
			uint64_t sb;
			std::memcpy(&sb, st, 8);
			wr(g, r::kSt, sb);
			wr(g, r::kUv, uint64_t(R.below(1024)) | uint64_t(R.below(1024)) << 16);
			wr(g, r::kFog, uint64_t(R.below(256)) << 56);
			wr(g, r::kXyz2, x | y << 16 | uint64_t(R.next() & 0xffffff) << 32);
		}
	}
}

}  // namespace

// Drawing on band threads gives the same local memory and counts as drawing every primitive at
// its kick, over random scenes that hit every batch rule (render to texture, CLUT loads and
// uploads between primitives, frame and Z layouts sharing pages, rows past the buffer width).
RT_TEST(threads_identical) {
	for (uint64_t seed = 1; seed <= 12; ++seed) {
		rt::gs::SoftGs one, many, three;
		one.set_threads(1);
		many.set_threads(8);
		three.set_threads(3);
		scene(one, seed);
		scene(many, seed);
		scene(three, seed);
		RT_CHECK(std::memcmp(one.vram(), many.vram(), rt::gs::SoftGs::kVramBytes) == 0);
		RT_CHECK(std::memcmp(one.vram(), three.vram(), rt::gs::SoftGs::kVramBytes) == 0);
		RT_CHECK_EQ(one.pixels_written(), many.pixels_written());
		RT_CHECK_EQ(one.stats().prims, many.stats().prims);
		RT_CHECK(one.pixels_written() > 0);
		RT_CHECK(many.batches() > 0);
		RT_CHECK_EQ(one.batches(), 0u);
		if (seed == 1) RT_CHECK(many.serial_prims() > 0);  // the self-reading and aliasing primitives
	}
}

RT_TEST_MAIN()
