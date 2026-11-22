// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt-render-replay CAPTURE OUT [--scale S] [--backend gpu|metal|d3d11|null] [--fbp P --fbw W --h H] [--repeat N]
//
// The offline check: one captured VBLANK (rt-boot --gs soft --n12a-capture
// CAPTURE@V: the local memory at its start and every GS write of it) replayed whole through SoftGs
// (our CPU reference for exact GS arithmetic) and through rt_render, then the frame buffer TTT
// draws (FBP 0, FBW 10, 640x448) and the displayed picture compared pixel by pixel. Prints the
// share of pixels whose channels all differ by at most 8 ("within 8", the N12a measure), the
// exact share, the largest difference, rt_render's counters and refusals; writes soft.png,
// render.png and diff.png (pixels over 8 in red) into OUT. At a scale above 1 the rt_render
// picture is compared at its pixel centres (nearest) against SoftGs's 1x picture.
//
// Every file it reads or writes is game-derived: keep CAPTURE and OUT in the work folder.
#include <algorithm>
#include <chrono>
#include <clocale>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "rt_gif/gif.h"
#include "rt_gs/gs.h"
#include "rt_render/render.h"

namespace {

bool read_file(const std::string& path, std::vector<uint8_t>* out) {
	std::FILE* f = std::fopen(path.c_str(), "rb");
	if (!f) return false;
	std::fseek(f, 0, SEEK_END);
	const long n = std::ftell(f);
	std::fseek(f, 0, SEEK_SET);
	out->resize(size_t(std::max(n, 0L)));
	const bool ok = n >= 0 && std::fread(out->data(), 1, out->size(), f) == out->size();
	std::fclose(f);
	return ok;
}

// ---- PNG (stored deflate) ----
uint32_t crc32(const uint8_t* p, size_t n) {
	uint32_t c = 0xffffffffu;
	for (size_t i = 0; i < n; ++i) {
		c ^= p[i];
		for (int k = 0; k < 8; ++k) c = (c >> 1) ^ (0xedb88320u & (0u - (c & 1u)));
	}
	return ~c;
}
void be32(std::vector<uint8_t>& o, uint32_t v) {
	for (int i = 3; i >= 0; --i) o.push_back(uint8_t(v >> (8 * i)));
}
void chunk(std::vector<uint8_t>& o, const char* type, const std::vector<uint8_t>& data) {
	be32(o, uint32_t(data.size()));
	std::vector<uint8_t> t(type, type + 4);
	t.insert(t.end(), data.begin(), data.end());
	o.insert(o.end(), t.begin(), t.end());
	be32(o, crc32(t.data(), t.size()));
}
bool write_png(const std::string& path, const std::vector<uint8_t>& rgba, uint32_t w, uint32_t h) {
	std::vector<uint8_t> raw;
	raw.reserve(size_t(h) * (w * 3 + 1));
	for (uint32_t y = 0; y < h; ++y) {
		raw.push_back(0);
		for (uint32_t x = 0; x < w; ++x) {
			const uint8_t* p = &rgba[(size_t(y) * w + x) * 4];
			raw.insert(raw.end(), {p[0], p[1], p[2]});
		}
	}
	std::vector<uint8_t> z{0x78, 0x01};
	uint32_t a = 1, b = 0;
	for (uint8_t v : raw) {
		a = (a + v) % 65521u;
		b = (b + a) % 65521u;
	}
	for (size_t at = 0;;) {
		const size_t n = std::min<size_t>(65535, raw.size() - at);
		const bool last = at + n >= raw.size();
		z.push_back(last ? 1 : 0);
		z.push_back(uint8_t(n));
		z.push_back(uint8_t(n >> 8));
		z.push_back(uint8_t(~n));
		z.push_back(uint8_t(~n >> 8));
		z.insert(z.end(), raw.begin() + long(at), raw.begin() + long(at + n));
		at += n;
		if (last) break;
	}
	be32(z, (b << 16) | a);
	std::vector<uint8_t> o{0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a};
	std::vector<uint8_t> ihdr;
	be32(ihdr, w);
	be32(ihdr, h);
	ihdr.insert(ihdr.end(), {8, 2, 0, 0, 0});
	chunk(o, "IHDR", ihdr);
	chunk(o, "IDAT", z);
	chunk(o, "IEND", {});
	std::FILE* f = std::fopen(path.c_str(), "wb");
	if (!f) return false;
	const bool ok = std::fwrite(o.data(), 1, o.size(), f) == o.size();
	return std::fclose(f) == 0 && ok;
}

// ---- the capture (rt-boot n12a_capture.h GsLogRec) ----
struct Rec {
	uint8_t kind, reg, path, flags;
	uint32_t n;
	uint64_t value;
	size_t data = 0;
};
enum : uint8_t { kWrite = 0, kImage = 1, kPacketEnd = 2, kPriv = 3, kState = 4 };
bool is_kick(uint8_t r) { return r == 0x04 || r == 0x05 || r == 0x0c || r == 0x0d; }

struct Compare {
	uint64_t n = 0, within8 = 0, exact = 0;
	int max = 0;
};
// a: the reference (w x h), b: the picture under test (bw x bh, sampled at the reference's pixel centres).
Compare compare(const std::vector<uint8_t>& a, uint32_t w, uint32_t h, const std::vector<uint8_t>& b, uint32_t bw,
                uint32_t bh, std::vector<uint8_t>* diff) {
	Compare c;
	diff->assign(size_t(w) * h * 4, 0);
	for (uint32_t y = 0; y < h; ++y)
		for (uint32_t x = 0; x < w; ++x) {
			const uint32_t by = std::min(bh - 1, uint32_t((y + 0.5) * bh / h)), bx = std::min(bw - 1, uint32_t((x + 0.5) * bw / w));
			const uint8_t* p = &a[(size_t(y) * w + x) * 4];
			const uint8_t* q = &b[(size_t(by) * bw + bx) * 4];
			int m = 0;
			for (int k = 0; k < 3; ++k) m = std::max(m, std::abs(int(p[k]) - int(q[k])));
			++c.n;
			if (m <= 8) ++c.within8;
			if (m == 0) ++c.exact;
			c.max = std::max(c.max, m);
			uint8_t* d = &(*diff)[(size_t(y) * w + x) * 4];
			if (m > 8) {
				d[0] = 255;
			} else {
				d[0] = d[1] = d[2] = uint8_t((p[0] + p[1] + p[2]) / 12);
			}
			d[3] = 255;
		}
	return c;
}

}  // namespace

int main(int argc, char** argv) {
	std::setlocale(LC_ALL, "C");
	if (argc < 3) {
		std::fprintf(stderr, "usage: rt-render-replay CAPTURE OUT [--scale S] [--backend gpu|metal|d3d11|null] [--fbp P --fbw W --h H]\n");
		return 2;
	}
	const std::string cap = argv[1], out = argv[2];
	float scale = 1.0f;
	std::string backend = "gpu";
	uint32_t fbp = 0, fbw = 10, fh = 448;
	size_t upto = ~size_t(0);  // --upto N: only the first N records (bisecting a difference)
	int px = -1, py = -1;      // --pixel X,Y: print both pictures' value there
	int repeat = 0;            // --repeat N (R4): the records again N times on the warm renderer, timed
	for (int i = 3; i < argc; ++i) {
		const std::string a = argv[i];
		auto next = [&] { return i + 1 < argc ? std::string(argv[++i]) : std::string(); };
		if (a == "--scale") scale = float(std::atof(next().c_str()));
		else if (a == "--backend") backend = next();
		else if (a == "--fbp") fbp = uint32_t(std::strtoul(next().c_str(), nullptr, 0));
		else if (a == "--fbw") fbw = uint32_t(std::strtoul(next().c_str(), nullptr, 0));
		else if (a == "--h") fh = uint32_t(std::strtoul(next().c_str(), nullptr, 0));
		else if (a == "--upto") upto = size_t(std::strtoull(next().c_str(), nullptr, 0));
		else if (a == "--repeat") repeat = std::atoi(next().c_str());
		else if (a == "--pixel") {
			const std::string v = next();
			if (std::sscanf(v.c_str(), "%d,%d", &px, &py) != 2) px = py = -1;
		} else {
			std::fprintf(stderr, "rt-render-replay: unknown option %s\n", a.c_str());
			return 2;
		}
	}
	std::vector<uint8_t> gsb, vram, vram_end;
	if (!read_file(cap + "/gs.bin", &gsb) || !read_file(cap + "/vram_begin.bin", &vram) ||
	    vram.size() != rt::gs::SoftGs::kVramBytes) {
		std::fprintf(stderr, "rt-render-replay: %s: need gs.bin and vram_begin.bin (rt-boot --gs soft --n12a-capture)\n",
		             cap.c_str());
		return 2;
	}
	const bool have_end = read_file(cap + "/vram_end.bin", &vram_end) && vram_end.size() == vram.size();
	std::vector<Rec> recs;
	for (size_t i = 0; i + 16 <= gsb.size();) {
		Rec r;
		std::memcpy(&r, gsb.data() + i, 16);
		i += 16;
		if (r.kind == kImage) {
			r.data = i;
			i += 16 * size_t(r.n);
		}
		recs.push_back(r);
	}
	if (recs.size() > upto) recs.resize(upto);
	auto qw = [&](const Rec& r) { return reinterpret_cast<const rt::gif::Qword*>(gsb.data() + r.data); };

	// SoftGs.
	rt::gs::SoftGs soft;
	soft.load_vram(vram.data());
	const auto s0 = std::chrono::steady_clock::now();
	for (const Rec& r : recs) {
		switch (r.kind) {
		case kState:
			if (is_kick(r.reg) || r.reg == 0x53) break;
			soft.gs_write(rt::gif::GsWrite{r.reg, r.value, rt::gif::Path::P3, 0});
			break;
		case kWrite: soft.gs_write(rt::gif::GsWrite{r.reg, r.value, rt::gif::Path(r.path), r.flags}); break;
		case kImage: soft.gs_image(rt::gif::Path(r.path), qw(r), r.n); break;
		case kPriv: soft.gs_priv_write(r.n, r.value); break;
		default: break;
		}
	}
	soft.sync();
	const double soft_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - s0).count();

	// rt_render.
	rt::render::Renderer ren;
	rt::render::Options opt;
	opt.backend = backend;
	opt.scale_x = opt.scale_y = scale;
	std::string err;
	if (!ren.open(opt, nullptr, &err)) {
		std::fprintf(stderr, "rt-render-replay: %s\n", err.c_str());
		return 2;
	}
	ren.load_memory(vram.data());
	const auto r0 = std::chrono::steady_clock::now();
	for (const Rec& r : recs) {
		switch (r.kind) {
		case kState: ren.set_register(r.reg, r.value); break;
		case kWrite: ren.gs_write(rt::gif::GsWrite{r.reg, r.value, rt::gif::Path(r.path), r.flags}); break;
		case kImage: ren.gs_image(rt::gif::Path(r.path), qw(r), r.n); break;
		case kPriv: ren.gs_priv_write(r.n, r.value); break;
		default: break;
		}
	}
	rt::render::Frame rf;
	const bool have_target = ren.read_target(fbp, fbw, rt::gs::psm::kCt24, fbw * 64, fh, &rf);
	const double ren_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - r0).count();
	// R4: the cost of the VBLANK on a warm renderer (textures decoded, pipelines compiled): the
	// records replayed again N times over the frame they drew, each ended by a VBLANK (the work
	// submitted) and the last by a read back (the GPU done). CPU: feeding and encoding.
	if (repeat > 0) {
		double cpu_ms = 0;
		const auto t0 = std::chrono::steady_clock::now();
		for (int k = 0; k < repeat; ++k) {
			const auto c0 = std::chrono::steady_clock::now();
			for (const Rec& r : recs) {
				switch (r.kind) {
				case kWrite: ren.gs_write(rt::gif::GsWrite{r.reg, r.value, rt::gif::Path(r.path), r.flags}); break;
				case kImage: ren.gs_image(rt::gif::Path(r.path), qw(r), r.n); break;
				default: break;
				}
			}
			ren.vsync(0);
			cpu_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - c0).count();
		}
		rt::render::Frame tf;
		ren.read_target(fbp, fbw, rt::gs::psm::kCt24, 64, 8, &tf);
		const double all_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
		std::printf("repeat %d cpu_ms_per_frame %.2f wall_ms_per_frame %.2f (scale %.3f)\n", repeat, cpu_ms / repeat,
		            all_ms / repeat, double(scale));
	}

	// The frame buffer from SoftGs's memory (and the capture's own end, a check of the replay).
	const uint32_t w = fbw * 64, h = fh;
	auto fb_of = [&](auto&& px) {
		std::vector<uint8_t> v(size_t(w) * h * 4);
		for (uint32_t y = 0; y < h; ++y)
			for (uint32_t x = 0; x < w; ++x) {
				const uint32_t c = px(int(x), int(y));
				uint8_t* d = &v[(size_t(y) * w + x) * 4];
				d[0] = uint8_t(c);
				d[1] = uint8_t(c >> 8);
				d[2] = uint8_t(c >> 16);
				d[3] = 255;
			}
		return v;
	};
	const std::vector<uint8_t> sfb = fb_of([&](int x, int y) { return soft.read_pixel(rt::gs::psm::kCt32, fbp * 32, fbw, x, y); });
	write_png(out + "/soft.png", sfb, w, h);
	std::printf("replay records %zu soft_ms %.1f render_ms %.1f scale %.3f\n", recs.size(), soft_ms, ren_ms, double(scale));
	if (have_end) {
		rt::gs::LocalMemory end;
		end.load(vram_end.data());
		const std::vector<uint8_t> efb = fb_of([&](int x, int y) { return end.read_pixel(rt::gs::psm::kCt32, fbp * 32, fbw, x, y); });
		std::vector<uint8_t> d;
		const Compare c = compare(efb, w, h, sfb, w, h, &d);
		std::printf("soft_vs_capture_end within8 %.4f%% exact %.4f%% max %d\n", 100.0 * double(c.within8) / double(c.n),
		            100.0 * double(c.exact) / double(c.n), c.max);
	}
	int rc = 0;
	if (!have_target) {
		std::printf("render_vs_soft fb: no target at FBP 0x%x\n", fbp);
		rc = 1;
	} else {
		write_png(out + "/render.png", rf.rgba, rf.width, rf.height);
		std::vector<uint8_t> d;
		const Compare c = compare(sfb, w, h, rf.rgba, rf.width, rf.height, &d);
		write_png(out + "/diff.png", d, w, h);
		const double share = 100.0 * double(c.within8) / double(c.n);
		std::printf("render_vs_soft fb within8 %.4f%% exact %.4f%% max %d pixels %llu over8 %llu\n", share,
		            100.0 * double(c.exact) / double(c.n), c.max, (unsigned long long)c.n,
		            (unsigned long long)(c.n - c.within8));
		if (share < 99.9) rc = 1;
		if (px >= 0 && py >= 0 && uint32_t(px) < w && uint32_t(py) < h && uint32_t(px) < rf.width && uint32_t(py) < rf.height) {
			const uint8_t* a = &sfb[(size_t(py) * w + size_t(px)) * 4];
			const uint8_t* b = &rf.rgba[(size_t(py) * rf.width + size_t(px)) * 4];
			std::printf("pixel %d,%d soft %u %u %u render %u %u %u\n", px, py, a[0], a[1], a[2], b[0], b[1], b[2]);
		}
	}
	// The displayed pictures (the presenter against SoftGs's PCRTC; TTT's copy is not drawn by
	// rt_render, so its display shows FBP 0 where SoftGs shows the 224-line copy: informative only).
	rt::render::Frame dp;
	if (ren.read_frame(&dp)) {
		write_png(out + "/render_display.png", dp.rgba, dp.width, dp.height);
		std::printf("render display %ux%u\n", dp.width, dp.height);
	}
	ren.print_stats(stdout);
	return rc;
}
