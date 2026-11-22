// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_gs_hw tests: the pin's GS core on a surfaceless device (Metal or D3D11), fed synthetic writes (H2).
#include "rt_gs_hw/gs_hw.h"
#include "rt_native/chars_gpu.h"
#include "rt_native/stage_gpu.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <string>
#include <thread>
#include <vector>

using rt::gif::GsWrite;
using rt::gif::Qword;

namespace {

int fails = 0;
#define CHECK(c)                                                              \
	do {                                                                      \
		if (!(c)) {                                                           \
			std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); \
			fails++;                                                          \
		}                                                                     \
	} while (0)

void w(rt::gs::PinGsMetal& gs, uint8_t reg, uint64_t v) {
	GsWrite x;
	x.reg = reg;
	x.value = v;
	x.path = rt::gif::Path::P3;
	x.flags = rt::gif::kFromAd;
	gs.gs_write(x);
}

bool open(rt::gs::PinGsMetal& gs) {
	if (!gs.open(nullptr, 640, 448, rt::gs::PinGsMetal::default_shader_source())) {
		std::fprintf(stderr, "open: %s\n", gs.error().c_str());
		return false;
	}
	return true;
}

// A 640x448 CT32 display of FBP 0 (PMODE EN1, DISPFB1, DISPLAY1, SMODE2 interlaced frame).
void display(rt::gs::PinGsMetal& gs) {
	gs.gs_priv_write(0x0000, 0x0001 | (1u << 5) | (0xffull << 8));  // PMODE: EN1, ALP 0xff
	gs.gs_priv_write(0x0020, 0x3);                                  // SMODE2: INT, FFMD
	gs.gs_priv_write(0x0070, uint64_t(10) << 9);                    // DISPFB1: FBW 10
	gs.gs_priv_write(0x0080, uint64_t(636) | (uint64_t(50) << 12) | (uint64_t(3) << 23) | (uint64_t(2559) << 32) |
	                             (uint64_t(447) << 44));            // DISPLAY1: MAGH 3 (640 wide)
}

int open_surfaceless() {
	rt::gs::PinGsMetal gs;
	if (!open(gs)) return 1;
	display(gs);
	gs.vsync(0);
	gs.vsync(1);
	CHECK(gs.stats().vsyncs == 2);
	CHECK(gs.stats().priv_writes == 4);
	gs.close();
	return fails;
}

int sprite_and_image() {
	rt::gs::PinGsMetal gs;
	if (!open(gs)) return 1;
	display(gs);
	w(gs, 0x4c, uint64_t(10) << 16);                           // FRAME_1: FBP 0, FBW 10, CT32
	w(gs, 0x4e, uint64_t(1) << 32);                            // ZBUF_1: ZMSK
	w(gs, 0x40, uint64_t(639) << 16 | uint64_t(447) << 48);    // SCISSOR_1
	w(gs, 0x47, 0);                                            // TEST_1
	w(gs, 0x18, 0);                                            // XYOFFSET_1
	w(gs, 0x00, 6);                                            // PRIM: sprite
	w(gs, 0x01, 0x80ff0000ull);                                // RGBAQ
	w(gs, 0x05, 0);                                            // XYZ2 (0, 0)
	w(gs, 0x05, uint64_t(640 * 16) | uint64_t(448 * 16) << 16);  // XYZ2 (640, 448): kick
	gs.gs_packet_end(rt::gif::Path::P3);
	// A 16x16 CT32 upload to FBP 0x40.
	w(gs, 0x50, uint64_t(0x40) << 32 | uint64_t(1) << 48);     // BITBLTBUF: DBP, DBW 1
	w(gs, 0x51, 0);                                            // TRXPOS
	w(gs, 0x52, 16 | uint64_t(16) << 32);                      // TRXREG
	w(gs, 0x53, 0);                                            // TRXDIR host->local
	std::vector<Qword> img(16 * 16 / 4);
	for (size_t i = 0; i < img.size(); i++) img[i] = {0x1122334455667788ull + i, i};
	gs.gs_image(rt::gif::Path::P3, img.data(), img.size());
	gs.vsync(0);
	CHECK(gs.stats().ad_qwords == 13);
	CHECK(gs.stats().image_qwords == 64);
	CHECK(gs.stats().transfers >= 3);
	CHECK(gs.stats().vsyncs == 1);
	gs.close();
	return fails;
}

// A still picture (a clear and a sprite drawn every field, half a line lower on odd fields,
// interlaced FFMD) read back from the GPU after the merge and the deinterlacer: blue in the
// middle, and identical from one VBLANK to the next once the deinterlacer's history is filled.
// (This scene is steady with or without the preset SYNCV; the game's menu, which was not, is
// checked in the game, README.md section 4.)
int readback_still() {
	rt::gs::PinGsMetal gs;
	if (!open(gs)) return 1;
	uint32_t fw = 0, fh = 0;
	std::vector<uint8_t> px, prev;
	CHECK(!gs.read_frame(&fw, &fh, &px) || fw > 0);  // nothing presented yet: false or a picture
	display(gs);
	int same = 0;
	for (int i = 0; i < 8; i++) {
		w(gs, 0x4c, uint64_t(10) << 16);                             // FRAME_1: FBP 0, FBW 10, CT32
		w(gs, 0x4e, uint64_t(1) << 32);                              // ZBUF_1: ZMSK
		w(gs, 0x40, uint64_t(639) << 16 | uint64_t(447) << 48);      // SCISSOR_1
		w(gs, 0x47, (1u << 16) | (1u << 17));                        // TEST_1: ZTE, ZTST always
		w(gs, 0x18, uint64_t(i & 1) << 35);                          // XYOFFSET_1: OFY half a line on odd fields
		w(gs, 0x00, 6);                                              // PRIM: sprite
		w(gs, 0x01, 0x80000000ull);                                  // RGBAQ: black (clear)
		w(gs, 0x05, 0);                                              // XYZ2 (0, 0)
		w(gs, 0x05, uint64_t(640 * 16) | uint64_t(449 * 16) << 16);  // XYZ2 (640, 449): kick
		w(gs, 0x01, 0x80ff0000ull);                                  // RGBAQ: blue
		w(gs, 0x05, uint64_t(100 * 16) << 16);                       // XYZ2 (0, 100)
		w(gs, 0x05, uint64_t(640 * 16) | uint64_t(301 * 16) << 16);  // XYZ2 (640, 301): kick
		gs.gs_packet_end(rt::gif::Path::P3);
		gs.vsync(uint32_t(i & 1));
		CHECK(gs.read_frame(&fw, &fh, &px));
		CHECK(fw >= 320 && fh >= 200);
		CHECK(px.size() == size_t(fw) * fh * 4);
		if (px.size() >= size_t(fw) * fh * 4 && fw && fh) {
			const uint8_t* c = &px[(size_t(fh / 2) * fw + fw / 2) * 4];
			CHECK(c[2] > 0xe0 && c[0] < 0x20 && c[1] < 0x20);
		}
		if (i >= 3 && px == prev) same++;
		prev = px;
	}
	CHECK(same == 5);  // VBLANKs 3..7 equal their predecessors
	gs.close();
	return fails;
}

// The same GIF traffic three ways: decoded by rt_gif and re-packed as A+D on the caller's
// thread (the old seam), raw on the caller's thread, raw on the GS thread. The pictures must be
// equal, and the two raw runs must hand the pin the same input (hash over what the pin got).
// The scene: per VBLANK a PACKED A+D set-up tag, a PACKED {RGBAQ, XYZ2} sprite tag with PRE, a
// REGLIST Gouraud triangle, a 16x16 IMAGE upload on PATH3 and a textured sprite on PATH2.
int raw_and_threaded() {
	using rt::gif::GifTag;
	using rt::gif::Path;
	auto scene = [](int field, std::vector<Qword>* p1, std::vector<Qword>* p2, std::vector<Qword>* p3) {
		auto ad = [](std::vector<Qword>* v, uint8_t reg, uint64_t val) { v->push_back({val, reg}); };
		p1->push_back(GifTag::make(6, false, GifTag::kPacked, 1, 0xE));
		ad(p1, 0x4c, uint64_t(10) << 16);                           // FRAME_1
		ad(p1, 0x4e, uint64_t(1) << 32);                            // ZBUF_1: ZMSK
		ad(p1, 0x40, uint64_t(639) << 16 | uint64_t(447) << 48);    // SCISSOR_1
		ad(p1, 0x47, (1u << 16) | (1u << 17));                      // TEST_1
		ad(p1, 0x18, uint64_t(field & 1) << 35);                    // XYOFFSET_1
		ad(p1, 0x08, 0);                                            // CLAMP_1
		// Sprite, PRE: PRIM 6; regs RGBAQ (1), XYZ2 (5); NLOOP 2.
		p1->push_back(GifTag::make(2, false, GifTag::kPacked, 2, 0x51, true, 6));
		p1->push_back({0x00, uint64_t(0x80) << 32});                // RGBA: black, A 0x80
		p1->push_back({0, 0});                                      // XYZ2 (0, 0)
		p1->push_back({0x00, uint64_t(0x80) << 32});
		p1->push_back({uint64_t(640 * 16) | uint64_t(449 * 16) << 32, 0});  // XYZ2 (640, 449)
		// REGLIST: PRIM (Gouraud triangle), then three (RGBAQ, XYZ2) pairs: 7 words, 4 qwords.
		p1->push_back(GifTag::make(1, true, GifTag::kReglist, 7, 0x5151510));
		p1->push_back({0x0b, 0x80ff0000ull});                       // PRIM 3 | IIP, RGBAQ blue
		p1->push_back({uint64_t(100 * 16) << 16, 0x8000ff00ull});   // XYZ2 (0,100), RGBAQ green
		p1->push_back({uint64_t(600 * 16) | uint64_t(120 * 16) << 16, 0x800000ffull});
		p1->push_back({uint64_t(300 * 16) | uint64_t(400 * 16) << 16, 0});
		// PATH3: a 16x16 CT32 upload to block 0x2000 (A+D set-up, then IMAGE).
		p3->push_back(GifTag::make(4, false, GifTag::kPacked, 1, 0xE));
		ad(p3, 0x50, uint64_t(0x2000) << 32 | uint64_t(1) << 48);   // BITBLTBUF: DBP, DBW 1
		ad(p3, 0x51, 0);
		ad(p3, 0x52, 16 | uint64_t(16) << 32);
		ad(p3, 0x53, 0);
		p3->push_back(GifTag::make(64, true, GifTag::kImage, 0, 0));
		for (uint32_t i = 0; i < 64; i++) {
			const uint64_t c = 0x80000000ull | (uint64_t(i * 4 + uint32_t(field)) & 0xff);
			p3->push_back({c | (c << 32), c | (c << 32)});
		}
		// PATH2: a textured sprite (TEX0 = that block, decal), UV, PACKED with A+D.
		p2->push_back(GifTag::make(2, false, GifTag::kPacked, 1, 0xE));
		ad(p2, 0x06, uint64_t(0x2000) | uint64_t(1) << 14 | uint64_t(4) << 26 | uint64_t(4) << 30 |
		                 uint64_t(1) << 34);                        // TEX0_1: TBW 1, 16x16, TFX decal
		ad(p2, 0x3f, 0);                                            // TEXFLUSH
		p2->push_back(GifTag::make(2, true, GifTag::kPacked, 2, 0x53, true, 6 | (1 << 4) | (1 << 8)));
		p2->push_back({0, 0});                                      // UV (0, 0)
		p2->push_back({uint64_t(200 * 16) | uint64_t(200 * 16) << 32, 0});
		p2->push_back({uint64_t(16 * 16) | uint64_t(16 * 16) << 32, 0});
		p2->push_back({uint64_t(264 * 16) | uint64_t(264 * 16) << 32, 0});
	};
	struct Out {
		std::vector<std::vector<uint8_t>> frames;
		uint64_t hash = 0;
	};
	auto run = [&](bool raw, bool threaded) {
		Out o;
		rt::gs::PinGsMetal gs;
		rt::gs::HwOptions hw;
		hw.threaded = threaded;
		hw.hash_input = true;
		if (!gs.open(nullptr, 640, 448, rt::gs::PinGsMetal::default_shader_source(), hw)) {
			std::fprintf(stderr, "open: %s\n", gs.error().c_str());
			fails++;
			return o;
		}
		gs.set_raw(raw);
		rt::gif::GsPrivRegs priv(&gs);
		rt::gif::GifUnit gif(gs, priv);
		gif.set_output(raw ? &gs : nullptr, !raw);
		display(gs);
		for (int i = 0; i < 6; i++) {
			std::vector<Qword> p1, p2, p3;
			scene(i, &p1, &p2, &p3);
			gif.push(Path::P3, p3.data(), p3.size());
			gif.push(Path::P1, p1.data(), p1.size());
			gif.push(Path::P2, p2.data(), p2.size());
			gif.run();
			gs.vsync(uint32_t(i & 1));
			uint32_t fw = 0, fh = 0;
			std::vector<uint8_t> px;
			CHECK(gs.read_frame(&fw, &fh, &px));
			o.frames.push_back(px);
		}
		CHECK(gif.idle());
		if (raw) {
			CHECK(gs.stats().raw_qwords > 0);
			CHECK(gs.stats().ad_qwords == 0);
		} else {
			CHECK(gs.stats().raw_qwords == 0);
			CHECK(gs.stats().ad_qwords > 0);
		}
		o.hash = gs.input_hash();
		gs.close();
		return o;
	};
	const Out repack = run(false, false), raw_sync = run(true, false), raw_thread = run(true, true);
	CHECK(raw_sync.hash == raw_thread.hash);
	CHECK(raw_sync.hash != repack.hash);
	CHECK(repack.frames.size() == 6 && raw_sync.frames.size() == 6 && raw_thread.frames.size() == 6);
	for (size_t i = 0; i < repack.frames.size() && i < raw_sync.frames.size() && i < raw_thread.frames.size(); i++) {
		CHECK(!repack.frames[i].empty());
		CHECK(repack.frames[i] == raw_sync.frames[i]);
		CHECK(raw_sync.frames[i] == raw_thread.frames[i]);
	}
	// The picture is not empty: the triangle's middle is neither black nor the clear colour.
	if (!raw_thread.frames.empty() && raw_thread.frames.back().size() >= 640 * 448 * 4) {
		const std::vector<uint8_t>& f = raw_thread.frames.back();
		size_t lit = 0;
		for (size_t i = 0; i < f.size(); i += 4)
			if (f[i] | f[i + 1] | f[i + 2]) lit++;
		CHECK(lit > 10000);
	}
	return fails;
}

// The GS thread under load: many small raw packets through a small ring (wrap-around, full
// waits) with VBLANKs in between; the input hash must equal the synchronous run's.
int ring_stress() {
	auto run = [](bool threaded, rt::gs::HwStats* st) {
		rt::gs::PinGsMetal gs;
		rt::gs::HwOptions hw;
		hw.threaded = threaded;
		hw.hash_input = true;
		hw.ring_bytes = size_t(1) << 20;
		if (!gs.open(nullptr, 640, 448, rt::gs::PinGsMetal::default_shader_source(), hw)) return uint64_t(0);
		gs.set_raw(true);
		display(gs);
		std::vector<Qword> pk;
		uint32_t seed = 1;
		for (int v = 0; v < 8; v++) {
			for (int k = 0; k < 3000; k++) {
				seed = seed * 1103515245u + 12345u;
				const uint32_t n = 1 + (seed >> 16) % 40;
				pk.assign(1, rt::gif::GifTag::make(n, true, rt::gif::GifTag::kPacked, 2, 0x51, true, 6));
				for (uint32_t i = 0; i < n; i++) {
					pk.push_back({uint64_t(seed & 0xff), uint64_t(0x80) << 32});
					pk.push_back({uint64_t((i * 37 + seed) % 10240) | uint64_t((i * 53) % 7168) << 32, 0});
				}
				gs.gs_raw(k % 3 == 0 ? rt::gif::Path::P3 : rt::gif::Path::P1, pk.data(), pk.size());
			}
			gs.vsync(uint32_t(v & 1));
		}
		const uint64_t h = gs.input_hash();
		*st = gs.stats();
		gs.close();
		return h;
	};
	rt::gs::HwStats a, b;
	const uint64_t hs = run(false, &a), ht = run(true, &b);
	CHECK(hs != 0);
	CHECK(hs == ht);
	CHECK(a.raw_qwords == b.raw_qwords && b.raw_qwords > (uint64_t(1) << 20) / 16);  // more than one ring
	return fails;
}

// A 64x64 CT32 texture uploaded and drawn as a textured sprite over the whole screen.
void textured_scene(rt::gs::PinGsMetal& gs, const std::function<void()>& after_upload = {}) {
	w(gs, 0x50, uint64_t(0x2800) << 32 | uint64_t(1) << 48);  // BITBLTBUF: DBP 0x2800, DBW 1, CT32
	w(gs, 0x51, 0);                                           // TRXPOS
	w(gs, 0x52, 64 | uint64_t(64) << 32);                     // TRXREG 64x64
	w(gs, 0x53, 0);                                           // TRXDIR host->local
	std::vector<Qword> img(64 * 64 / 4);
	for (size_t i = 0; i < img.size(); i++) img[i] = {0x80204060'80102030ull + i * 0x0101, 0x80405060'80302010ull};
	gs.gs_image(rt::gif::Path::P3, img.data(), img.size());
	if (after_upload) after_upload();
	w(gs, 0x4c, uint64_t(10) << 16);                           // FRAME_1
	w(gs, 0x4e, uint64_t(1) << 32);                            // ZBUF_1: ZMSK
	w(gs, 0x40, uint64_t(639) << 16 | uint64_t(447) << 48);    // SCISSOR_1
	w(gs, 0x47, (1u << 16) | (1u << 17));                      // TEST_1: ZTE, ZTST always
	w(gs, 0x18, 0);                                            // XYOFFSET_1
	w(gs, 0x00, 6);                                            // PRIM: sprite (a clear)
	w(gs, 0x01, 0x80000000ull);                                // RGBAQ: black
	w(gs, 0x05, 0);                                            // XYZ2 (0, 0)
	w(gs, 0x05, uint64_t(640 * 16) | uint64_t(449 * 16) << 16);  // XYZ2 (640, 449): kick
	w(gs, 0x1a, 1);                                            // PRMODECONT: AC (attributes from PRIM)
	// TEX0_1: TBP0 0x2800, TBW 1, CT32, TW = TH = 6, TCC, decal.
	w(gs, 0x06, 0x2800 | uint64_t(1) << 14 | uint64_t(6) << 26 | uint64_t(6) << 30 | uint64_t(1) << 34 | uint64_t(1) << 35);
	w(gs, 0x00, 6 | (1u << 4) | (1u << 8));                   // PRIM: sprite, TME, FST
	w(gs, 0x03, 0);                                            // UV (0, 0)
	w(gs, 0x05, 0);                                            // XYZ2 (0, 0)
	w(gs, 0x03, uint64_t(64 * 16) | uint64_t(64 * 16) << 16);  // UV (64, 64)
	w(gs, 0x05, uint64_t(320 * 16) | uint64_t(224 * 16) << 16);  // XYZ2 (320, 224): kick
	gs.gs_packet_end(rt::gif::Path::P3);
}

// Upscaling, the dump mode and replacement textures: at scale 2 the read-back picture is twice
// the native size; the dump mode names the drawn texture (CT32 64x64: <hash>-00001980.png);
// that file, put in the replacement folder, is indexed and loaded on the next run.
int upscale_dump_replace() {
	namespace fs = std::filesystem;
	const fs::path dir =
	    fs::temp_directory_path() / ("rt_gs_hw_tex_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
	fs::remove_all(dir);
	rt::gs::HwOptions hw;
	hw.upscale = 2.0f;
	hw.dump_dir = dir.string();
	uint32_t fw = 0, fh = 0;
	std::vector<uint8_t> px;
	{
		rt::gs::PinGsMetal gs;
		if (!gs.open(nullptr, 640, 448, rt::gs::PinGsMetal::default_shader_source(), hw)) return 1;
		display(gs);
		for (int i = 0; i < 3; i++) {
			textured_scene(gs);
			gs.vsync(uint32_t(i & 1));
		}
		CHECK(gs.read_frame(&fw, &fh, &px));
		CHECK(fw >= 1200 && fh >= 800);  // 2x of 640x448 (field mode may halve before the merge)
		const rt::gs::TextureStats t = gs.texture_stats();
		CHECK(t.dumped >= 1);
		if (px.size() == size_t(fw) * fh * 4 && fw > 200 && fh > 200) {
			const uint8_t* c = &px[(size_t(100) * fw + 100) * 4];  // inside the textured sprite
			CHECK(c[0] > 0 || c[1] > 0 || c[2] > 0);
		}
		gs.close();  // drains the dump queue
	}
	const fs::path dumps = dir / hw.serial / "dumps", repl = dir / hw.serial / "replacements";
	std::string name;
	for (const auto& e : fs::directory_iterator(dumps))
		if (e.path().filename().string().find("-00001980.png") != std::string::npos) name = e.path().filename().string();
	CHECK(!name.empty());
	if (name.empty()) return fails;
	fs::create_directories(repl);
	fs::rename(dumps / name, repl / name);
	hw.dump_dir.clear();
	hw.textures_dir = dir.string();
	{
		rt::gs::PinGsMetal gs;
		if (!gs.open(nullptr, 640, 448, rt::gs::PinGsMetal::default_shader_source(), hw)) return 1;
		display(gs);
		for (int i = 0; i < 12; i++) {
			textured_scene(gs);
			gs.vsync(uint32_t(i & 1));
			if (i > 2) std::this_thread::sleep_for(std::chrono::milliseconds(20));  // the async load
		}
		const rt::gs::TextureStats t = gs.texture_stats();
		CHECK(t.indexed);
		CHECK(t.loaded >= 1);
		gs.close();
	}
	fs::remove_all(dir);
	return fails;
}

// Output-resolution rendering: output_scale's arithmetic, and the internal scale changed while
// open (set_output): the read-back picture follows the new scale and still shows the scene.
int rescale() {
	using rt::gs::PinGsHw;
	CHECK(PinGsHw::output_scale(2520) == 5.625f);
	CHECK(PinGsHw::output_scale(896) == 2.0f);
	CHECK(PinGsHw::output_scale(100) == 1.0f);
	CHECK(PinGsHw::output_scale(20000) == 16.0f);
	for (uint32_t h = 448; h < 4000; ++h) {
		const float s = PinGsHw::output_scale(h);
		if (uint32_t(448.0f * s) != h) {
			std::fprintf(stderr, "output_scale(%u) = %.9g gives %u rows\n", h, double(s), uint32_t(448.0f * s));
			CHECK(false);
			break;
		}
	}
	rt::gs::HwOptions hw;
	hw.upscale = 2.0f;
	PinGsHw gs;
	if (!gs.open(nullptr, 640, 448, PinGsHw::default_shader_source(), hw)) return 1;
	display(gs);
	const float scales[] = {2.0f, PinGsHw::output_scale(1117), 5.625f, 1.0f, 3.0f};
	for (float s : scales) {
		gs.set_output(0, 0, s);
		CHECK(gs.upscale() == s);
		for (int i = 0; i < 4; i++) {
			textured_scene(gs);
			gs.vsync(uint32_t(i & 1));
		}
		uint32_t fw = 0, fh = 0;
		std::vector<uint8_t> px;
		CHECK(gs.read_frame(&fw, &fh, &px));
		CHECK(fw == uint32_t(640.0f * s));
		CHECK(fh == uint32_t(448.0f * s));
		if (px.size() == size_t(fw) * fh * 4 && fw > 200 && fh > 200) {
			const uint8_t* c = &px[(size_t(fh / 4) * fw + fw / 4) * 4];  // inside the textured sprite
			CHECK(c[0] > 0 || c[1] > 0 || c[2] > 0);
			const uint8_t* k = &px[(size_t(fh * 3 / 4) * fw + fw * 3 / 4) * 4];  // the black clear
			CHECK(k[0] < 8 && k[1] < 8 && k[2] < 8);
		}
	}
	gs.close();
	return fails;
}

// A w x h RGBA PNG with stored (uncompressed) deflate blocks: enough for the pin's PNG loader.
uint32_t crc32(const uint8_t* d, size_t n, uint32_t c = 0) {
	c = ~c;
	for (size_t i = 0; i < n; ++i) {
		c ^= d[i];
		for (int k = 0; k < 8; ++k) c = (c >> 1) ^ (0xedb88320u & (0u - (c & 1u)));
	}
	return ~c;
}
bool write_png(const std::string& path, uint32_t w, uint32_t h, uint32_t rgba) {
	std::vector<uint8_t> raw;
	for (uint32_t y = 0; y < h; ++y) {
		raw.push_back(0);
		for (uint32_t x = 0; x < w; ++x)
			for (int k = 0; k < 4; ++k) raw.push_back(uint8_t(rgba >> (8 * k)));
	}
	std::vector<uint8_t> z = {0x78, 0x01};
	uint32_t a = 1, b = 0;
	for (uint8_t v : raw) {
		a = (a + v) % 65521;
		b = (b + a) % 65521;
	}
	for (size_t off = 0; off < raw.size(); off += 65535) {
		const size_t n = std::min<size_t>(65535, raw.size() - off);
		z.push_back(off + n == raw.size() ? 1 : 0);
		z.push_back(uint8_t(n));
		z.push_back(uint8_t(n >> 8));
		z.push_back(uint8_t(~n));
		z.push_back(uint8_t(~n >> 8));
		z.insert(z.end(), raw.begin() + std::ptrdiff_t(off), raw.begin() + std::ptrdiff_t(off + n));
	}
	const uint32_t ad = b << 16 | a;
	for (int k = 3; k >= 0; --k) z.push_back(uint8_t(ad >> (8 * k)));
	std::vector<uint8_t> out = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
	auto be32 = [&](uint32_t v) {
		for (int k = 3; k >= 0; --k) out.push_back(uint8_t(v >> (8 * k)));
	};
	auto chunk = [&](const char* t, const std::vector<uint8_t>& body) {
		be32(uint32_t(body.size()));
		const size_t at = out.size();
		out.insert(out.end(), t, t + 4);
		out.insert(out.end(), body.begin(), body.end());
		be32(crc32(out.data() + at, body.size() + 4));
	};
	std::vector<uint8_t> ihdr;
	for (uint32_t v : {w, h})
		for (int k = 3; k >= 0; --k) ihdr.push_back(uint8_t(v >> (8 * k)));
	ihdr.insert(ihdr.end(), {8, 6, 0, 0, 0});
	chunk("IHDR", ihdr);
	chunk("IDAT", z);
	chunk("IEND", {});
	FILE* f = std::fopen(path.c_str(), "wb");
	if (!f) return false;
	const bool ok = std::fwrite(out.data(), 1, out.size(), f) == out.size();
	return std::fclose(f) == 0 && ok;
}

// The pack's .zst form (asset_map.cpp): one zstd frame of a 16-byte header and the RGBA8 rows,
// written here with raw (stored) blocks, which any zstd decoder reads.
bool write_zst(const std::string& path, uint32_t w, uint32_t h, uint32_t rgba) {
	std::vector<uint8_t> raw = {'R', 'T', 'A', '1'};
	for (uint32_t v : {w, h, 0u})
		for (int k = 0; k < 4; ++k) raw.push_back(uint8_t(v >> (8 * k)));
	for (uint32_t i = 0; i < w * h; ++i)
		for (int k = 0; k < 4; ++k) raw.push_back(uint8_t(rgba >> (8 * k)));
	std::vector<uint8_t> out = {0x28, 0xb5, 0x2f, 0xfd, 0xe0};  // magic; single segment, 8-byte size
	for (int k = 0; k < 8; ++k) out.push_back(uint8_t(uint64_t(raw.size()) >> (8 * k)));
	for (size_t off = 0; off < raw.size(); off += 65536) {
		const size_t n = std::min<size_t>(65536, raw.size() - off);
		const uint32_t bh = uint32_t(n) << 3 | (off + n == raw.size() ? 1u : 0u);  // raw block
		for (int k = 0; k < 3; ++k) out.push_back(uint8_t(bh >> (8 * k)));
		out.insert(out.end(), raw.begin() + std::ptrdiff_t(off), raw.begin() + std::ptrdiff_t(off + n));
	}
	FILE* f = std::fopen(path.c_str(), "wb");
	if (!f) return false;
	const bool ok = std::fwrite(out.data(), 1, out.size(), f) == out.size();
	return std::fclose(f) == 0 && ok;
}

// Asset-keyed replacement textures (pin patches 0006, 0007): textured_scene's 64x64 CT32 upload
// told to be asset f7-100 is drawn from the pack's image instead of its own texels; the same upload
// not told, and the option off, keep the texels. Modes: 0 off; 1 told, composed on the GS thread
// (asset_sync) from f7-100.png (green), drawn so at the first frame; 2 on, not told; 3 told, on the
// workers (a result over 4M pixels), from a pack holding f7-100.png (green) and f7-100.zst (blue,
// 2080x2080): the native texels first,
// then the .zst image swapped in at a VBLANK.
int asset_replace() {
	namespace fs = std::filesystem;
	const fs::path dir =
	    fs::temp_directory_path() / ("rt_gs_hw_asset_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
	fs::create_directories(dir);
	CHECK(write_png((dir / "f7-100.png").string(), 128, 128, 0x8000ff00u));
	const fs::path dir_zst = dir / "zst";
	fs::create_directories(dir_zst);
	CHECK(write_png((dir_zst / "f7-100.png").string(), 128, 128, 0x8000ff00u));
	CHECK(write_zst((dir_zst / "f7-100.zst").string(), 2080, 2080, 0x80ff0000u));  // big: to the workers
	auto green = [](const uint8_t* t) { return t[1] > 0xc0 && t[0] < 0x40 && t[2] < 0x40; };
	auto blue = [](const uint8_t* t) { return t[2] > 0xc0 && t[0] < 0x40 && t[1] < 0x40; };
	for (int mode = 0; mode < 4; ++mode) {
		rt::gs::HwOptions hw;
		hw.upscale = 2.0f;
		if (mode) hw.asset_textures_dir = (mode == 3 ? dir_zst : dir).string();
		hw.asset_sync = mode == 1;
		rt::gs::PinGsMetal gs;
		if (!gs.open(nullptr, 640, 448, rt::gs::PinGsMetal::default_shader_source(), hw)) {
			std::fprintf(stderr, "open: %s\n", gs.error().c_str());
			return 1;
		}
		CHECK(gs.asset_enabled() == (mode != 0));
		display(gs);
		auto frame = [&](int i) {
			textured_scene(gs, [&] {
				if (mode != 1 && mode != 3) return;
				rt::gs::AssetNote n;
				n.dbp = 0x2800;
				n.dbw = 1;
				n.w = n.h = 64;
				n.file = 7;
				n.offset = 0x100;
				gs.asset_note(n);
			});
			gs.vsync(uint32_t(i & 1));
		};
		auto sample = [&](std::vector<uint8_t>* px) -> const uint8_t* {
			uint32_t fw = 0, fh = 0;
			CHECK(gs.read_frame(&fw, &fh, px));
			if (!(fw > 100 && fh > 100 && px->size() >= size_t(fw) * fh * 4)) return nullptr;
			return &(*px)[(size_t(fh / 4) * fw + fw / 4) * 4];  // inside the textured sprite
		};
		std::vector<uint8_t> px;
		int i = 0;
		frame(i++);
		if (const uint8_t* t = sample(&px)) {
			if (mode == 1) CHECK(green(t));  // at the first draw
			if (mode == 3) CHECK(!green(t) && !blue(t));  // the native texels until the swap
		}
		if (mode == 3) {  // the workers' result comes at a later VBLANK
			for (int tries = 0; tries < 400 && gs.asset_stats().injected == 0; ++tries) {
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
				frame(i++);
			}
		}
		for (int k = 0; k < 2; ++k) frame(i++);
		if (const uint8_t* t = sample(&px)) {
			if (mode == 1) CHECK(green(t));
			else if (mode == 3) CHECK(blue(t));  // .zst over .png
			else CHECK(!green(t) && !blue(t));
		}
		const rt::gs::AssetStats st = gs.asset_stats();
		if (mode == 1) CHECK(st.notes == uint64_t(i) && st.composed >= 1 && st.queued == 0);
		if (mode == 3) CHECK(st.queued == 1 && st.injected == 1 && st.composed == 1 && st.images_loaded == 1);
		if ((mode == 1 || mode == 3) && fails)
			std::fprintf(stderr, "mode %d asset notes %llu lookups %llu composed %llu queued %llu injected %llu no_asset %llu\n", mode,
			             (unsigned long long)st.notes, (unsigned long long)st.lookups, (unsigned long long)st.composed,
			             (unsigned long long)st.queued, (unsigned long long)st.injected, (unsigned long long)st.no_asset);
		if (mode == 2) CHECK(st.notes == 0 && st.composed == 0);
		gs.close();
	}
	fs::remove_all(dir);
	return fails;
}

// The external draw (local ARMSX2 patch 0005): a marker write (register 0x7e) in the stream draws one
// run of a queued batch into the pin's frame target with the context-2 state the writes before it
// set. Each field: a black clear (context 1), then the context-2 state and a marker whose batch
// holds one pre-skinned red triangle over the upper-left half; a batch whose markers never come
// is skipped. Without the external draw (native_chars off) the frame stays black.
int external_draw() {
	for (int on = 1; on >= 0; --on) {
		rt::gs::PinGsMetal gs;
		rt::gs::HwOptions hw;
		hw.native_chars = on != 0;
		if (!gs.open(nullptr, 640, 448, rt::gs::PinGsMetal::default_shader_source(), hw)) {
			std::fprintf(stderr, "open: %s\n", gs.error().c_str());
			return 1;
		}
		CHECK(gs.native_enabled() == (on != 0));
		display(gs);
		auto list = std::make_shared<rt::native::GpuList>();
		list->strips.resize(1);
		list->tris.push_back(rt::native::GpuTri{{0, 1, 2}, 0});
		list->runs.push_back(rt::native::GpuRun{0, 1, 0, 1});
		uint32_t fw = 0, fh = 0;
		std::vector<uint8_t> px;
		uint32_t seq = 0;
		for (int i = 0; i < 4; i++) {
			w(gs, 0x4c, uint64_t(10) << 16);                             // FRAME_1: FBP 0, FBW 10, CT32
			w(gs, 0x4e, uint64_t(1) << 32);                              // ZBUF_1: ZMSK
			w(gs, 0x40, uint64_t(639) << 16 | uint64_t(447) << 48);      // SCISSOR_1
			w(gs, 0x47, 0);                                              // TEST_1
			w(gs, 0x18, 0);                                              // XYOFFSET_1
			w(gs, 0x00, 6);                                              // PRIM: sprite
			w(gs, 0x01, 0x80000000ull);                                  // RGBAQ: black
			w(gs, 0x05, 0);
			w(gs, 0x05, uint64_t(640 * 16) | uint64_t(449 * 16) << 16);  // kick
			// A batch whose markers never come, then the one drawn.
			for (int k = 0; k < 2; ++k) {
				auto b = std::make_unique<rt::gs::NativeBatch>();
				b->seq = ++seq;
				b->list = list;
				b->pass.assign(52, 0.0f);
				b->cpu.resize(3);
				const float xy[3][2] = {{0, 0}, {640 * 16, 0}, {0, 448 * 16}};
				for (int v = 0; v < 3; ++v) {
					b->cpu[size_t(v)].x = xy[v][0];
					b->cpu[size_t(v)].y = xy[v][1];
					b->cpu[size_t(v)].rgba = 0x800000ffu;  // red, alpha 0x80
				}
				CHECK(gs.native_push(std::move(b)) == (on != 0));
			}
			w(gs, 0x4d, uint64_t(10) << 16);                             // FRAME_2: FBP 0, FBW 10, CT32
			w(gs, 0x4f, uint64_t(1) << 32);                              // ZBUF_2: ZMSK
			w(gs, 0x41, uint64_t(639) << 16 | uint64_t(447) << 48);      // SCISSOR_2
			w(gs, 0x48, 0);                                              // TEST_2
			w(gs, 0x19, 0);                                              // XYOFFSET_2
			w(gs, 0x00, 0x20b);                                          // PRIM: triangle, Gouraud, context 2
			w(gs, uint8_t(rt::native::kMarkerReg), rt::native::marker_value(seq, 0));
			gs.gs_packet_end(rt::gif::Path::P3);
			gs.vsync(uint32_t(i & 1));
		}
		CHECK(gs.read_frame(&fw, &fh, &px));
		if (fw && fh && px.size() >= size_t(fw) * fh * 4) {
			const uint8_t* in = &px[(size_t(fh / 4) * fw + fw / 4) * 4];
			const uint8_t* out = &px[(size_t(fh * 3 / 4) * fw + fw * 3 / 4) * 4];
			if (on) CHECK(in[0] > 0xe0 && in[1] < 0x20 && in[2] < 0x20);
			else CHECK(in[0] < 0x20);
			CHECK(out[0] < 0x20 && out[1] < 0x20 && out[2] < 0x20);
		}
		const rt::gs::NativeStats n = gs.native_stats();
		if (on) {
			CHECK(n.markers == 4);
			CHECK(n.draws == 4);
			CHECK(n.triangles == 4);
			CHECK(n.missing_batch == 4);  // the four batches without markers
			CHECK(n.no_target == 0);
		} else {
			CHECK(n.markers == 0);
		}
		gs.close();
	}
	return fails;
}

// The stage: PATH1 packets made elsewhere (stage_push), handed to the pin at their marker on
// the GS thread, after the worker that fills them is done; a stream whose marker never comes is
// dropped when a later marker arrives.
int stage_stream() {
	rt::gs::PinGsMetal gs;
	rt::gs::HwOptions hw;
	hw.native_stage = true;
	if (!gs.open(nullptr, 640, 448, rt::gs::PinGsMetal::default_shader_source(), hw)) {
		std::fprintf(stderr, "open: %s\n", gs.error().c_str());
		return 1;
	}
	CHECK(gs.stage_enabled());
	CHECK(!gs.native_enabled());
	display(gs);
	// A PATH1 packet: one A+D tag (EOP) with a red sprite over the left half.
	auto ad = [](std::vector<rt::gif::Qword>& p, uint8_t reg, uint64_t v) { p.push_back({v, reg}); };
	std::vector<rt::gif::Qword> pk;
	pk.push_back({uint64_t(4) | 1ull << 15 | 1ull << 60, 0xe});
	ad(pk, 0x00, 6);                                             // PRIM: sprite, context 1
	ad(pk, 0x01, 0x800000ffull);                                 // RGBAQ: red
	ad(pk, 0x05, 0);                                             // XYZ2
	ad(pk, 0x05, uint64_t(320 * 16) | uint64_t(449 * 16) << 16);  // XYZ2: kick
	uint32_t fw = 0, fh = 0;
	std::vector<uint8_t> px;
	uint32_t seq = 0;
	std::vector<std::thread> workers;
	for (int i = 0; i < 4; i++) {
		w(gs, 0x4c, uint64_t(10) << 16);                             // FRAME_1: FBP 0, FBW 10, CT32
		w(gs, 0x4e, uint64_t(1) << 32);                              // ZBUF_1: ZMSK
		w(gs, 0x40, uint64_t(639) << 16 | uint64_t(447) << 48);      // SCISSOR_1
		w(gs, 0x47, 0);                                              // TEST_1
		w(gs, 0x18, 0);                                              // XYOFFSET_1
		w(gs, 0x00, 6);                                              // PRIM: sprite
		w(gs, 0x01, 0x80000000ull);                                  // RGBAQ: black
		w(gs, 0x05, 0);
		w(gs, 0x05, uint64_t(640 * 16) | uint64_t(449 * 16) << 16);  // kick
		// A stream whose marker never comes, then one in two parts filled late by a worker.
		auto lost = std::make_shared<rt::gs::NativeStream>(++seq, 1);
		CHECK(gs.stage_push(lost));
		lost->part_done(0, std::vector<rt::gif::Qword>(pk));
		auto s = std::make_shared<rt::gs::NativeStream>(++seq, 2);
		CHECK(gs.stage_push(s));
		workers.emplace_back([s, pk] {
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
			s->part_done(1, {});
			s->part_done(0, std::vector<rt::gif::Qword>(pk));
		});
		w(gs, uint8_t(rt::native::kMarkerReg), rt::gs::stage_marker_value(seq));
		gs.gs_packet_end(rt::gif::Path::P3);
		gs.vsync(uint32_t(i & 1));
	}
	CHECK(gs.read_frame(&fw, &fh, &px));
	if (fw && fh && px.size() >= size_t(fw) * fh * 4) {
		const uint8_t* in = &px[(size_t(fh / 2) * fw + fw / 4) * 4];
		const uint8_t* out = &px[(size_t(fh / 2) * fw + fw * 3 / 4) * 4];
		CHECK(in[0] > 0xe0 && in[1] < 0x20 && in[2] < 0x20);
		CHECK(out[0] < 0x20 && out[1] < 0x20 && out[2] < 0x20);
	}
	const rt::gs::StageStats st = gs.stage_stats();
	CHECK(st.markers == 4);
	CHECK(st.streams == 4);
	CHECK(st.missing == 4);
	CHECK(st.qwords == 4 * pk.size());
	for (std::thread& t : workers) t.join();
	gs.close();
	return fails;
}

// The stage on the GPU: batches drawn from a static form (rt_native/stage_gpu.h) at their markers once
// the stage kernels are compiled: the output VU1 held before the mesh (here a red sprite over the
// left half) reaches the pin first, the records run in a compute pass (one record without vertices:
// its header only), the runs' state writes reach the pin; a batch whose marker never comes is
// released by the next one.
int stage_gpu() {
	rt::gs::PinGsMetal gs;
	rt::gs::HwOptions hw;
	hw.native_stage = true;
	hw.native_stage_gpu = true;
	if (!gs.open(nullptr, 640, 448, rt::gs::PinGsMetal::default_shader_source(), hw)) {
		std::fprintf(stderr, "open: %s\n", gs.error().c_str());
		return 1;
	}
	for (int i = 0; i < 1200 && !gs.stage_gpu_ready(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(50));
	CHECK(gs.stage_gpu_ready());
	display(gs);
	// The static form: two starts of 0x0280 (the last one's output stays pending), the first holding
	// one record of no vertices (an A+D tag of ALPHA_1, CLAMP_1, TEX0_1 and an empty strip tag).
	rt::native::StageStartCapture s0;
	s0.pc = 0x0280;
	auto q = [](uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
		rt::native::Qw x;
		x.w[0] = a;
		x.w[1] = b;
		x.w[2] = c;
		x.w[3] = d;
		return x;
	};
	s0.img = {q(0, 0, 0, 0), q(3 | 0u, 1u << 28, 0xe, 0), q(0x44, 0, 0x42, 0), q(0, 0, 0x08, 0), q(0, 0, 0x06, 0),
	          q(0x8000, 3u << 28, 0x412, 0)};
	s0.img.resize(rt::native::kStageImage);
	std::vector<rt::native::Qw> packets = {q(0x8000, 0, 0, 0)};
	for (int j = 1; j <= 5; ++j) packets.push_back(s0.img[j]);
	auto mesh = std::make_shared<rt::native::StageGpuMesh>();
	std::string why;
	CHECK(rt::native::build_stage_gpu({s0, s0}, packets, {1, 5}, 0x7fff, mesh.get(), &why));
	// The red sprite as the output pending before the mesh.
	auto ad = [](std::vector<rt::gif::Qword>& p, uint8_t reg, uint64_t v) { p.push_back({v, reg}); };
	std::vector<rt::gif::Qword> pk;
	pk.push_back({uint64_t(4) | 1ull << 15 | 1ull << 60, 0xe});
	ad(pk, 0x00, 6);
	ad(pk, 0x01, 0x800000ffull);
	ad(pk, 0x05, 0);
	ad(pk, 0x05, uint64_t(320 * 16) | uint64_t(449 * 16) << 16);
	uint32_t seq = 0;
	for (int i = 0; i < 4; i++) {
		w(gs, 0x4c, uint64_t(10) << 16);
		w(gs, 0x4e, uint64_t(1) << 32);
		w(gs, 0x40, uint64_t(639) << 16 | uint64_t(447) << 48);
		w(gs, 0x47, 0);
		w(gs, 0x18, 0);
		w(gs, 0x00, 6);
		w(gs, 0x01, 0x80000000ull);
		w(gs, 0x05, 0);
		w(gs, 0x05, uint64_t(640 * 16) | uint64_t(449 * 16) << 16);
		auto b = std::make_shared<rt::gs::StageGpuBatch>();
		b->mesh = mesh;
		b->regs[(16 * 33) / 4 + 12] = 0x7fff;
		b->first_kick = pk;
		auto lost = std::make_shared<rt::gs::NativeStream>(++seq, 0);
		lost->gpu = b;
		CHECK(gs.stage_push(lost));
		auto s = std::make_shared<rt::gs::NativeStream>(++seq, 0);
		s->gpu = b;
		CHECK(gs.stage_push(s));
		w(gs, uint8_t(rt::native::kMarkerReg), rt::gs::stage_marker_value(seq));
		gs.gs_packet_end(rt::gif::Path::P3);
		gs.vsync(uint32_t(i & 1));
	}
	uint32_t fw = 0, fh = 0;
	std::vector<uint8_t> px;
	CHECK(gs.read_frame(&fw, &fh, &px));
	if (fw && fh && px.size() >= size_t(fw) * fh * 4) {
		const uint8_t* in = &px[(size_t(fh / 2) * fw + fw / 4) * 4];
		const uint8_t* out = &px[(size_t(fh / 2) * fw + fw * 3 / 4) * 4];
		CHECK(in[0] > 0xe0 && in[1] < 0x20 && in[2] < 0x20);
		CHECK(out[0] < 0x20 && out[1] < 0x20 && out[2] < 0x20);
	}
	const rt::gs::StageStats st = gs.stage_stats();
	CHECK(st.markers == 4);
	CHECK(st.gpu_streams == 4);
	CHECK(st.missing == 4);
	CHECK(st.gpu_failed == 0);
	CHECK(st.gpu_passes >= 1);
	CHECK(st.gpu_runs == 4);
	gs.close();
	return fails;
}

// The HUD: a HUD sprite queued (hud_push) and drawn at its marker with the context-2 state
// before it: an untextured red sprite over the left half; with hud_squeeze 0.5 and a left anchor
// it covers the left quarter only. A sprite whose marker never comes is skipped.
int hud_sprite() {
	for (int squeeze = 0; squeeze < 2; ++squeeze) {
		rt::gs::PinGsMetal gs;
		rt::gs::HwOptions hw;
		hw.native_hud = true;
		hw.hud_squeeze = squeeze ? 0.5f : 1.0f;
		if (!gs.open(nullptr, 640, 448, rt::gs::PinGsMetal::default_shader_source(), hw)) {
			std::fprintf(stderr, "open: %s\n", gs.error().c_str());
			return 1;
		}
		CHECK(gs.hud_enabled());
		display(gs);
		uint32_t seq = 0;
		for (int i = 0; i < 4; i++) {
			w(gs, 0x4c, uint64_t(10) << 16);                             // FRAME_1: FBP 0, FBW 10, CT32
			w(gs, 0x4e, uint64_t(1) << 32);                              // ZBUF_1: ZMSK
			w(gs, 0x40, uint64_t(639) << 16 | uint64_t(447) << 48);      // SCISSOR_1
			w(gs, 0x47, 0);                                              // TEST_1
			w(gs, 0x18, 0);                                              // XYOFFSET_1
			w(gs, 0x00, 6);                                              // PRIM: sprite
			w(gs, 0x01, 0x80000000ull);                                  // RGBAQ: black
			w(gs, 0x05, 0);
			w(gs, 0x05, uint64_t(640 * 16) | uint64_t(449 * 16) << 16);  // kick
			for (int k = 0; k < 2; ++k) {
				rt::gs::HudSprite s;
				s.seq = ++seq;
				s.x0 = 0;
				s.y0 = 0;
				s.x1 = 320 * 16;
				s.y1 = 449 * 16;
				s.rgba = 0x800000ffu;
				s.anchor = rt::gs::kHudAnchorLeft;
				CHECK(gs.hud_push(s));
			}
			w(gs, 0x4d, uint64_t(10) << 16);                             // FRAME_2
			w(gs, 0x4f, uint64_t(1) << 32);                              // ZBUF_2: ZMSK
			w(gs, 0x41, uint64_t(639) << 16 | uint64_t(447) << 48);      // SCISSOR_2
			w(gs, 0x48, 0);                                              // TEST_2
			w(gs, 0x19, 0);                                              // XYOFFSET_2
			w(gs, 0x00, 0x206);                                          // PRIM: sprite, context 2
			w(gs, uint8_t(rt::native::kMarkerReg), rt::gs::hud_marker_value(seq));
			gs.gs_packet_end(rt::gif::Path::P3);
			gs.vsync(uint32_t(i & 1));
		}
		uint32_t fw = 0, fh = 0;
		std::vector<uint8_t> px;
		CHECK(gs.read_frame(&fw, &fh, &px));
		if (fw && fh && px.size() >= size_t(fw) * fh * 4) {
			auto at = [&](uint32_t x) { return &px[(size_t(fh / 2) * fw + x * fw / 640) * 4]; };
			CHECK(at(100)[0] > 0xe0 && at(100)[1] < 0x20);
			CHECK((at(240)[0] > 0xe0) == (squeeze == 0));
			CHECK(at(480)[0] < 0x20);
		}
		const rt::gs::HudStats st = gs.hud_stats();
		CHECK(st.pushed == 8);
		CHECK(st.markers == 4);
		CHECK(st.drawn == 4);
		CHECK(st.missing == 0);
		gs.close();
	}
	return fails;
}

}  // namespace

int main(int argc, char** argv) {
	const std::string t = argc > 1 ? argv[1] : "";
	if (t == "upscale_dump_replace") return upscale_dump_replace();
	if (t == "rescale") return rescale();
	if (t == "open_surfaceless") return open_surfaceless();
	if (t == "sprite_and_image") return sprite_and_image();
	if (t == "readback_still") return readback_still();
	if (t == "raw_and_threaded") return raw_and_threaded();
	if (t == "ring_stress") return ring_stress();
	if (t == "external_draw") return external_draw();
	if (t == "stage_stream") return stage_stream();
	if (t == "stage_gpu") return stage_gpu();
	if (t == "hud_sprite") return hud_sprite();
	if (t == "asset_replace") return asset_replace();
	std::fprintf(stderr, "unknown test %s\n", t.c_str());
	return 2;
}
