// SPDX-License-Identifier: GPL-3.0-or-later
//
// asset_track.h on synthetic input: a directory table in RAM, a file read into EE RAM, GIF DMA
// spans pointing into it and the raw packets the GS gets. Each test is a process (ctest).
#include "asset_track.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

int fails = 0;
#define CHECK(c)                                                                         \
	do {                                                                                 \
		if (!(c)) {                                                                      \
			std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); \
			fails++;                                                                     \
		}                                                                                \
	} while (0)

struct Sink : rt::gif::GsRawSink {
	std::vector<rt::gif::Qword> got;
	std::vector<size_t> notes_at;  // got.size() when each upload was reported
	void gs_raw(rt::gif::Path, const rt::gif::Qword* d, size_t n) override { got.insert(got.end(), d, d + n); }
};

void put32(uint8_t* p, uint32_t v) { std::memcpy(p, &v, 4); }

// Row 5 of the table: sector 100, 4096 bytes (fields with their biases). The file holds a GIF
// packet at 0x900: A+D BITBLTBUF/TRXPOS/TRXREG/TRXDIR for an 8x2 CT32 upload, then IMAGE.
struct World {
	RtMem* mem = rt_mem_create();
	uint8_t* ram = nullptr;
	std::vector<uint8_t> file = std::vector<uint8_t>(4096, 0xab);
	static constexpr uint32_t kDest = 0x00200000u, kPacket = 0x900u;
	World() {
		uint32_t size = 0;
		ram = rt_mem_region(mem, RT_MEM_RAM, &size);
		for (uint32_t r = 0; r < 748; ++r) {  // rows of 2 sectors each from sector 90, row 5 at 100
			put32(ram + 0x506640 + 16 * r, 90 + 2 * r + 0x4820);
			put32(ram + 0x506640 + 16 * r + 4, (r == 5 ? 4096 : 10) + 0x350a);
		}
		const uint64_t q[] = {
		    4 | (1ull << 60), 0xe,                             // GIFtag: NLOOP 4, PACKED, NREG 1, A+D
		    uint64_t(0x40) << 32 | uint64_t(1) << 48, 0x50,     // BITBLTBUF: DBP 0x40, DBW 1, CT32
		    0, 0x51,                                           // TRXPOS
		    8 | uint64_t(2) << 32, 0x52,                       // TRXREG 8x2
		    0, 0x53,                                           // TRXDIR host->local
		    4 | (1ull << 15) | (2ull << 58), 0,                // GIFtag: NLOOP 4, EOP, IMAGE
		};
		std::memcpy(file.data() + kPacket, q, sizeof q);
		for (uint32_t i = 0; i < 64; ++i) file[kPacket + sizeof q + i] = uint8_t(i * 7);
	}
	~World() { rt_mem_destroy(mem); }
	// The read as the RSPU2DRV HLE delivers it (two chunks). The tracker descrambles the first
	// 2 KiB of its copy as the game does; the packet lies past them.
	void load(rt::boot::AssetTracker& t) {
		t.on_read(false, 100, kDest, 4096);
		for (uint32_t off = 0; off < 4096; off += 2048) {
			std::memcpy(ram + kDest + off, file.data() + off, 2048);
			t.on_ee_chunk(kDest + off, std::span<const uint8_t>(file.data() + off, 2048));
		}
	}
	// What the GIF DMA channel sends: one span from the packet, then the GS's view of it.
	void send(rt::boot::AssetTracker& t, uint32_t split) {
		const uint32_t addr = kDest + kPacket, q = 10;
		t.on_gif_dma(addr, split);
		t.on_gif_dma(addr + split * 16, q - split);
		std::vector<rt::gif::Qword> p(q);
		std::memcpy(p.data(), ram + addr, q * 16);
		t.gs_raw(rt::gif::Path::P3, p.data(), split);
		t.gs_raw(rt::gif::Path::P3, p.data() + split, q - split);
	}
};

// The upload is found in row 5 at the packet's data (0x960), verified against the read's bytes,
// and reported after its last qword went to the GS (before anything after it).
int provenance() {
	World w;
	Sink s;
	rt::boot::AssetTracker t(&s);
	t.set_mem(w.mem);
	std::vector<rt::boot::AssetUpload> ups;
	t.on_upload = [&](const rt::boot::AssetUpload& u) {
		ups.push_back(u);
		s.notes_at.push_back(s.got.size());
	};
	w.load(t);
	w.send(t, 3);
	CHECK(ups.size() == 1);
	if (ups.size() == 1) {
		const rt::boot::AssetUpload& u = ups[0];
		CHECK(u.dir == 0 && u.path == 3);
		CHECK(u.dbp == 0x40 && u.dbw == 1 && u.dpsm == 0 && u.w == 8 && u.h == 2);
		CHECK(u.qwords == 4);
		CHECK(u.ea == World::kDest + World::kPacket + 0x60);
		CHECK(u.contiguous);
		CHECK(u.file == 5 && u.file_off == World::kPacket + 0x60);
		CHECK(u.verified);
	}
	CHECK(s.got.size() == 10);
	CHECK(s.notes_at.size() == 1 && s.notes_at[0] == 10);
	CHECK(t.stats().loads == 1 && t.stats().verified == 1 && t.stats().clut_uploads == 1);
	return fails;
}

// The same data changed in EE RAM after the load (not the file's bytes any more): found in the
// file's range but not verified; a span from outside every load has no file.
int changed_and_unloaded() {
	World w;
	Sink s;
	rt::boot::AssetTracker t(&s);
	t.set_mem(w.mem);
	std::vector<rt::boot::AssetUpload> ups;
	t.on_upload = [&](const rt::boot::AssetUpload& u) { ups.push_back(u); };
	w.load(t);
	w.ram[World::kDest + World::kPacket + 0x70] ^= 0xff;
	w.send(t, 10);
	// The packet copied elsewhere in RAM (outside the load).
	std::memcpy(w.ram + 0x00300000u, w.ram + World::kDest + World::kPacket, 10 * 16);
	t.on_gif_dma(0x00300000u, 10);
	std::vector<rt::gif::Qword> p(10);
	std::memcpy(p.data(), w.ram + 0x00300000u, 10 * 16);
	t.gs_raw(rt::gif::Path::P3, p.data(), 10);
	CHECK(ups.size() == 2);
	if (ups.size() == 2) {
		CHECK(ups[0].file == 5 && !ups[0].verified);
		CHECK(ups[1].file == -1 && !ups[1].verified && ups[1].ea == 0x00300060u);
	}
	return fails;
}

// With set_key_runtime: an upload no file holds gets its content key (the pack's f4095-<key>), the
// same bytes the same key wherever they come from; a file's upload, even unverified, gets none.
int runtime_keys() {
	World w;
	Sink s;
	rt::boot::AssetTracker t(&s);
	t.set_mem(w.mem);
	t.set_key_runtime(true);
	std::vector<rt::boot::AssetUpload> ups;
	t.on_upload = [&](const rt::boot::AssetUpload& u) { ups.push_back(u); };
	w.load(t);
	w.ram[World::kDest + World::kPacket + 0x70] ^= 0xff;
	w.send(t, 10);
	for (uint32_t at : {0x00300000u, 0x00310000u}) {  // two copies outside every load
		std::memcpy(w.ram + at, w.ram + World::kDest + World::kPacket, 10 * 16);
		t.on_gif_dma(at, 10);
		std::vector<rt::gif::Qword> p(10);
		std::memcpy(p.data(), w.ram + at, 10 * 16);
		t.gs_raw(rt::gif::Path::P3, p.data(), 10);
	}
	CHECK(ups.size() == 3);
	if (ups.size() == 3) {
		CHECK(ups[0].file == 5 && !ups[0].runtime);
		const uint32_t k = rt::boot::runtime_key(w.ram + World::kDest + World::kPacket + 0x60, 64);
		CHECK(ups[1].file == -1 && ups[1].runtime && ups[1].runtime_key == k);
		CHECK(ups[2].runtime && ups[2].runtime_key == k);
		uint8_t other[64];
		std::memcpy(other, w.ram + World::kDest + World::kPacket + 0x60, 64);
		other[63] ^= 1;
		CHECK(rt::boot::runtime_key(other, 64) != k);
	}
	// Without it (the default) no key.
	rt::boot::AssetTracker t2(&s);
	t2.set_mem(w.mem);
	std::vector<rt::boot::AssetUpload> ups2;
	t2.on_upload = [&](const rt::boot::AssetUpload& u) { ups2.push_back(u); };
	t2.on_gif_dma(0x00300000u, 10);
	std::vector<rt::gif::Qword> p(10);
	std::memcpy(p.data(), w.ram + 0x00300000u, 10 * 16);
	t2.gs_raw(rt::gif::Path::P3, p.data(), 10);
	CHECK(ups2.size() == 1 && !ups2[0].runtime);
	return fails;
}

}  // namespace

int main(int argc, char** argv) {
	const std::string t = argc > 1 ? argv[1] : "";
	if (t == "provenance") return provenance();
	if (t == "changed_and_unloaded") return changed_and_unloaded();
	if (t == "runtime_keys") return runtime_keys();
	std::fprintf(stderr, "unknown test %s\n", t.c_str());
	return 2;
}
