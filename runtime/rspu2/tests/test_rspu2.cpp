// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_rspu2 tests: synthetic ISO images (a root directory with one generated data file) and
// synthetic command sequences only. No game data: the data file's bytes are a counter
// pattern and the "rows" are made up here.

#include "rt_rspu2/rspu2.h"
#include "rt_sif.hpp"
#include "rt_test.h"

#include <algorithm>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <string>
#include <vector>

using namespace rt::rspu2;
using rt::cdvd::kSector;

namespace {

using Bytes = std::vector<uint8_t>;

void put32(uint8_t *p, uint32_t v) {
	for (int i = 0; i < 4; ++i) p[i] = static_cast<uint8_t>(v >> (8 * i));
}
void put32be(uint8_t *p, uint32_t v) {
	for (int i = 0; i < 4; ++i) p[3 - i] = static_cast<uint8_t>(v >> (8 * i));
}
void put16both(uint8_t *p, uint16_t v) {
	p[0] = static_cast<uint8_t>(v);
	p[1] = static_cast<uint8_t>(v >> 8);
	p[2] = static_cast<uint8_t>(v >> 8);
	p[3] = static_cast<uint8_t>(v);
}
void rec(uint8_t *p, uint32_t lsn, uint32_t size, bool dir, const std::string &name) {
	const uint32_t l = static_cast<uint32_t>(33 + name.size() + (name.size() % 2 == 0 ? 1 : 0));
	p[0] = static_cast<uint8_t>(l);
	put32(p + 2, lsn);
	put32be(p + 6, lsn);
	put32(p + 10, size);
	put32be(p + 14, size);
	p[25] = dir ? 0x02 : 0x00;
	put16both(p + 28, 1);
	p[32] = static_cast<uint8_t>(name.size());
	std::memcpy(p + 33, name.data(), name.size());
}

Bytes pattern(size_t n) {
	Bytes b(n);
	for (size_t i = 0; i < n; ++i) b[i] = static_cast<uint8_t>((i * 7 + (i >> 11)) & 0xFF);
	return b;
}

constexpr uint32_t kRootLsn = 18;
constexpr uint32_t kFileLsn = 20; // a gap sector so the data file does not start at the root
constexpr uint32_t kFileSectors = 400;

// A 2048-byte ISO whose root holds `name` (kFileSectors sectors of pattern()).
Bytes make_iso(const std::string &name = "TEKKEN.BIN;1") {
	const uint32_t total = kFileLsn + kFileSectors;
	Bytes img(size_t(total) * kSector, 0);
	uint8_t *pvd = img.data() + 16 * kSector;
	pvd[0] = 1;
	std::memcpy(pvd + 1, "CD001", 5);
	pvd[6] = 1;
	put32(pvd + 80, total);
	put32be(pvd + 84, total);
	put16both(pvd + 128, 2048);
	rec(pvd + 156, kRootLsn, kSector, true, std::string(1, '\0'));
	uint8_t *term = img.data() + 17 * kSector;
	term[0] = 0xFF;
	std::memcpy(term + 1, "CD001", 5);
	term[6] = 1;
	uint8_t *root = img.data() + kRootLsn * kSector;
	rec(root, kRootLsn, kSector, true, std::string(1, '\0'));
	rec(root + 34, kRootLsn, kSector, true, std::string(1, '\1'));
	rec(root + 68, kFileLsn, kFileSectors * kSector, false, name);
	const Bytes data = pattern(size_t(kFileSectors) * kSector);
	std::memcpy(img.data() + size_t(kFileLsn) * kSector, data.data(), data.size());
	return img;
}

struct Ee {
	Bytes ram = Bytes(4u << 20, 0xEE);
	EeSink sink() {
		return [this](uint32_t a, std::span<const uint8_t> b) {
			if (a > ram.size() || b.size() > ram.size() - a) return false;
			std::memcpy(ram.data() + a, b.data(), b.size());
			return true;
		};
	}
};

struct Env {
	Ee ee;
	rt::cdvd::Image img;
	Driver d{ee.sink()};
	explicit Env(bool init = true, const std::string &name = "TEKKEN.BIN;1") : Env(make_iso(name), init) {}
	explicit Env(Bytes iso, bool init = true) {
		RT_CHECK(img.open_memory(std::make_shared<const Bytes>(std::move(iso))) == rt::cdvd::OpenError::None);
		d.insert(&img);
		if (init) RT_CHECK_EQ(d.call(cmd::DriverInit, {kInitMagic, 0x20001000u, 0x446Eu}), 0u);
	}
};

// One 16-byte SPU2 ADPCM block: filter 0, shift code 4 (each nibble n plays as n << 8), the
// flag byte, and 28 samples alternating between +nib and -nib (a square wave at 1/2 rate).
void adpcm_block(uint8_t *p, uint8_t nib, uint8_t flags) {
	p[0] = 0x04;
	p[1] = flags;
	const uint8_t neg = static_cast<uint8_t>((16 - nib) & 0xF);
	for (int i = 0; i < 14; ++i) p[2 + i] = static_cast<uint8_t>(nib | (neg << 4));
}

// make_iso() plus a \IRX\RSPU2DRV.IRX;1 holding a tiny IOP-module ELF whose segment carries a
// movie table at kMovieTableAddr ({volume, stream bytes, audio bytes} rows, then a zero row),
// and the data file's sectors [first, first + n) overwritten by `fill`.
constexpr uint32_t kIrxDirLsn = 19;             // make_iso's gap sector
constexpr uint32_t kIrxLsn = kFileLsn + kFileSectors;
constexpr uint32_t kIrxSeg = 0x60;              // the segment's file offset
Bytes make_iso_irx(const std::vector<std::array<uint32_t, 3>> &movies, uint32_t first = 0, const Bytes &fill = {}) {
	Bytes img = make_iso();
	const uint32_t irx_bytes = kIrxSeg + kMovieTableAddr + 12u * (static_cast<uint32_t>(movies.size()) + 1u);
	const uint32_t irx_sectors = (irx_bytes + kSector - 1) / kSector;
	const uint32_t total = kIrxLsn + irx_sectors;
	img.resize(size_t(total) * kSector, 0);
	uint8_t *pvd = img.data() + 16 * kSector;
	put32(pvd + 80, total);
	put32be(pvd + 84, total);
	uint8_t *root = img.data() + kRootLsn * kSector;
	rec(root + 68 + 46, kIrxDirLsn, kSector, true, "IRX"); // after TEKKEN.BIN;1's 46-byte record
	uint8_t *dir = img.data() + kIrxDirLsn * kSector;
	rec(dir, kIrxDirLsn, kSector, true, std::string(1, '\0'));
	rec(dir + 34, kRootLsn, kSector, true, std::string(1, '\1'));
	rec(dir + 68, kIrxLsn, irx_bytes, false, "RSPU2DRV.IRX;1");
	uint8_t *e = img.data() + size_t(kIrxLsn) * kSector;
	std::memcpy(e, "\x7f" "ELF\x01\x01\x01", 7);
	put32(e + 0x1C, 0x34);           // e_phoff
	e[0x2A] = 32;                    // e_phentsize
	e[0x2C] = 1;                     // e_phnum
	put32(e + 0x34, 1);              // PT_LOAD
	put32(e + 0x38, kIrxSeg);        // p_offset
	put32(e + 0x3C, 0);              // p_vaddr
	put32(e + 0x44, irx_bytes - kIrxSeg); // p_filesz
	for (size_t i = 0; i < movies.size(); ++i)
		for (size_t k = 0; k < 3; ++k) put32(e + kIrxSeg + kMovieTableAddr + 12 * i + 4 * k, movies[i][k]);
	if (!fill.empty()) std::memcpy(img.data() + size_t(kFileLsn + first) * kSector, fill.data(), fill.size());
	return img;
}

// Row fields as the EE sends them: sector + bias, size + bias.
uint32_t sec_field(uint32_t sector) { return sector + kSectorBias; }
uint32_t size_field(uint32_t bytes) { return bytes + kSizeBias; }

} // namespace

RT_TEST(init_magic_and_lookup) {
	Env e(false);
	RT_CHECK_EQ(e.d.call(cmd::DriverInit, {0x1234u}), -1);
	RT_CHECK(!e.d.initialised());
	// A read before init is refused.
	RT_CHECK_EQ(e.d.call(cmd::ReadEe, {sec_field(0), 0x100000u, size_field(16)}), -1);
	RT_CHECK_EQ(e.d.call(cmd::DriverInit, {kInitMagic, 0x20001000u, 0x446Eu}), 0u);
	RT_CHECK(e.d.initialised());
	RT_CHECK_EQ(e.d.data_lsn(), kFileLsn);
	RT_CHECK_EQ(e.d.call(cmd::Status), kStStreamIdle);

	Env other(false, "OTHER.BIN;1");
	RT_CHECK_EQ(other.d.call(cmd::DriverInit, {kInitMagic}), -1);
	Driver nodisc{Ee{}.sink()};
	RT_CHECK_EQ(nodisc.call(cmd::DriverInit, {kInitMagic}), -1);
}

RT_TEST(ee_read_in_chunks) {
	Env e;
	e.d.set_auto_tick(false);
	std::vector<uint32_t> chunks;
	e.d.set_chunk_fn([&](uint32_t, uint32_t n) { chunks.push_back(n); });
	const uint32_t sector = 5, bytes = 0x80 * kSector + 3000; // two chunks, a partial sector
	// The uncached bit is masked off the destination.
	RT_CHECK_EQ(e.d.call(cmd::ReadEe, {sec_field(sector), 0x20100000u, size_field(bytes), 0}), 0u);
	RT_CHECK(e.d.read_active());
	RT_CHECK_EQ(e.d.call(cmd::ReadEe, {sec_field(0), 0x200000u, size_field(16), 0}), -1); // busy
	RT_CHECK_EQ(e.d.call(cmd::Status), kStReadActive | kStStreamIdle);
	e.d.tick();
	RT_CHECK(e.d.read_active());
	e.d.tick();
	RT_CHECK(!e.d.read_active());
	RT_CHECK_EQ(e.d.call(cmd::Status), kStStreamIdle);
	RT_CHECK_EQ(chunks.size(), 2u);
	if (chunks.size() == 2) {
		RT_CHECK_EQ(chunks[0], 0x80 * kSector);
		RT_CHECK_EQ(chunks[1], 3000u);
	}
	const Bytes data = pattern(size_t(kFileSectors) * kSector);
	RT_CHECK(std::memcmp(e.ee.ram.data() + 0x100000, data.data() + sector * kSector, bytes) == 0);
	RT_CHECK_EQ(e.ee.ram[0x100000 + bytes], 0xEEu); // nothing past the size
	RT_CHECK_EQ(e.d.stats().bytes_ee, uint64_t(bytes));
}

RT_TEST(status_poll_drives_reads) {
	// The EE's io_task: status, then start the head request; later frames wait for bit 0.
	Env e;
	RT_CHECK_EQ(e.d.call(cmd::Status) & kStReadActive, 0u);
	RT_CHECK_EQ(e.d.call(cmd::ReadEe, {sec_field(1), 0x200000u, size_field(3 * 0x80 * kSector)}), 0u);
	int frames = 0;
	while ((e.d.call(cmd::Status) & kStReadActive) && frames < 100) ++frames;
	RT_CHECK_EQ(frames, 3); // bit 0 seen set three times, then clear
	const Bytes data = pattern(size_t(kFileSectors) * kSector);
	RT_CHECK(std::memcmp(e.ee.ram.data() + 0x200000, data.data() + kSector, 3 * 0x80 * kSector) == 0);
}

RT_TEST(spu_read_rounds_to_64) {
	Env e;
	e.d.set_auto_tick(false);
	// size 100 -> (100 + 0x350a - 0x34cb) & ~0x3f = 128 bytes into SPU2 RAM.
	RT_CHECK_EQ(e.d.call(cmd::ReadSpu, {sec_field(2), 0x5010u, size_field(100), 0}), 0u);
	e.d.tick();
	RT_CHECK(!e.d.read_active());
	RT_CHECK_EQ(e.d.stats().bytes_spu, 128u);
	const Bytes data = pattern(size_t(kFileSectors) * kSector);
	RT_CHECK(std::memcmp(e.d.spu_ram().data() + 0x5010, data.data() + 2 * kSector, 128) == 0);
	RT_CHECK_EQ(e.d.spu_ram()[0x5010 + 128], 0u);
	// An empty row (size field 0x3509) starts and ends at once.
	RT_CHECK_EQ(e.d.call(cmd::ReadEe, {sec_field(3), 0x100000u, kSizeBias - 1}), 0u);
	RT_CHECK(!e.d.read_active());
	// A destination past SPU2 RAM is clipped and counted.
	RT_CHECK_EQ(e.d.call(cmd::ReadSpu, {sec_field(0), kSpuRamBytes - 64, size_field(4096)}), 0u);
	e.d.tick();
	RT_CHECK_EQ(e.d.stats().clipped, 1u);
}

RT_TEST(abort_after_current_chunk) {
	Env e;
	e.d.set_auto_tick(false);
	RT_CHECK_EQ(e.d.call(cmd::ReadEe, {sec_field(0), 0x100000u, size_field(3 * 0x80 * kSector)}), 0u);
	e.d.tick();
	RT_CHECK_EQ(e.d.call(cmd::Abort), 0u);
	RT_CHECK(e.d.read_active());
	e.d.tick();
	RT_CHECK(!e.d.read_active());
	RT_CHECK_EQ(e.d.stats().chunks, 1u);
	RT_CHECK_EQ(e.ee.ram[0x100000 + 0x80 * kSector], 0xEEu);
}

RT_TEST(read_past_image_retries_then_ends) {
	Env e;
	e.d.set_auto_tick(false);
	RT_CHECK_EQ(e.d.call(cmd::ReadEe, {sec_field(kFileSectors + 50), 0x100000u, size_field(16)}), 0u);
	for (int i = 0; i < 20 && e.d.read_active(); ++i) e.d.tick();
	RT_CHECK(!e.d.read_active());
	RT_CHECK(e.d.stats().read_errors > 0);
	RT_CHECK_EQ(e.d.stats().chunks, 0u);
}

RT_TEST(sound_commands_accepted) {
	Env e;
	RT_CHECK_EQ(e.d.call(cmd::SpuInit), 0u);
	RT_CHECK_EQ(e.d.call(cmd::SetCore, {1}), 0u);
	RT_CHECK_EQ(e.d.call(cmd::SetCore, {1}), 1u); // the previous core
	RT_CHECK_EQ(e.d.call(cmd::SetKey, {0, 0xFFFFFFu}), 0u);
	// 0x6418 without a limb: the 64-byte reply says every voice is idle.
	RT_CHECK_EQ(e.d.call(cmd::VoiceStatus, {0x1000u}), 0u);
	bool zero = true;
	for (uint8_t b : e.d.reply()) zero = zero && b == 0;
	RT_CHECK(zero);
	uint8_t block[kPacketBytes] = {};
	block[0] = 0x11;
	RT_CHECK_EQ(e.d.rpc(cmd::VoiceAttr, block, kPacketBytes), 0u);
	RT_CHECK_EQ(e.d.log().back().a[0], 0x11u);
	RT_CHECK_EQ(e.d.count(cmd::VoiceAttr), 1u);
	RT_CHECK_EQ(e.d.count(cmd::SetCore), 2u);
}

RT_TEST(bgm_ready_status) {
	// Bit 4 of 0x2030 (the IRX's BGM state 3: a cued track waiting): only with the option, with or
	// without the audio limb; '@' of the track without bit 7, 'C' and ']' clear it.
	for (const bool on : {false, true}) {
		Env e;
		e.d.set_bgm_ready_status(on);
		uint8_t bc[kPacketBytes];
		auto send = [&](std::initializer_list<uint8_t> prog) {
			std::memset(bc, 0xFF, sizeof bc);
			std::copy(prog.begin(), prog.end(), bc);
			RT_CHECK_EQ(e.d.rpc(cmd::ByteCode, bc, kPacketBytes), 0u);
		};
		const uint32_t want = on ? kStBgmReady : 0u;
		RT_CHECK_EQ(e.d.call(cmd::Status) & kStBgmReady, 0u);
		send({0x40, 0x86});  // '@' track 6, cued
		RT_CHECK_EQ(e.d.call(cmd::Status) & kStBgmReady, want);
		send({0x40, 0x06});  // started
		RT_CHECK_EQ(e.d.call(cmd::Status) & kStBgmReady, 0u);
		send({0x40, 0x87});
		RT_CHECK_EQ(e.d.call(cmd::Status) & kStBgmReady, want);
		send({0x43});  // 'C'
		RT_CHECK_EQ(e.d.call(cmd::Status) & kStBgmReady, 0u);
		send({0x40, 0x81});
		send({0x5D});  // ']'
		RT_CHECK_EQ(e.d.call(cmd::Status) & kStBgmReady, 0u);
	}
}

RT_TEST(bytecode_and_stream) {
	Env e;
	// '@' 0x83 (track 3), 'D' 0x40 0x02, 'P', 'Q', 'P', '\\' 1, ']', end.
	uint8_t bc[kPacketBytes];
	std::memset(bc, 0xFF, sizeof bc);
	const uint8_t prog[] = {0x40, 0x83, 0x44, 0x40, 0x02, 0x50, 0x51, 0x50, 0x5C, 0x01, 0x5D, 0xFF, 0x43};
	std::memcpy(bc, prog, sizeof prog);
	RT_CHECK_EQ(e.d.rpc(cmd::ByteCode, bc, kPacketBytes), 0u);
	RT_CHECK_EQ(e.d.bytecode().size(), 7u);
	RT_CHECK_EQ(e.d.track(), 3);
	RT_CHECK_EQ(e.d.stream_volume(), 0x40u);
	RT_CHECK(e.d.stereo());
	// A bad byte stops the parse and is counted.
	const uint8_t bad[] = {0x43, 0x99, 0x40, 0x01, 0xFF};
	std::memcpy(bc, bad, sizeof bad);
	RT_CHECK_EQ(e.d.rpc(cmd::ByteCode, bc, kPacketBytes), 0u);
	RT_CHECK_EQ(e.d.track(), -1);
	RT_CHECK_EQ(e.d.stats().bad_bytecode, 1u);

	// Stream table rows, start, feed and stop.
	RT_CHECK_EQ(e.d.call(cmd::StreamTable, {4, 0x0102u, 0x00030004u, sec_field(9), size_field(5000), 7}), 0u);
	RT_CHECK(e.d.stream_row(4).set);
	RT_CHECK_EQ(e.d.stream_row(4).sector, sec_field(9));
	RT_CHECK_EQ(e.d.stream_row(4).a5, 7u);
	RT_CHECK(!e.d.stream_row(5).set);
	RT_CHECK_EQ(e.d.call(cmd::StreamStart, {sec_field(9), 4, 7, 0x80}), 0u);
	RT_CHECK(e.d.stream_active());
	RT_CHECK_EQ(e.d.call(cmd::Status) & kStStreamIdle, 0u);
	RT_CHECK_EQ(e.d.call(cmd::StreamFeed, {0x300000u, 0x20}), 0u);
	RT_CHECK_EQ(e.d.call(cmd::StreamStart, {sec_field(9), 4, 7, 0x80}), -1); // already streaming
	RT_CHECK_EQ(e.d.call(cmd::StreamStop, {0}), 0u);                         // request only
	RT_CHECK(e.d.stream_active());
	RT_CHECK_EQ(e.d.call(cmd::StreamStop, {1}), 1u);
	RT_CHECK_EQ(e.d.call(cmd::Status), kStStreamIdle);
	// A stream cannot start while a file read is active.
	e.d.set_auto_tick(false);
	RT_CHECK_EQ(e.d.call(cmd::ReadEe, {sec_field(0), 0x100000u, size_field(16)}), 0u);
	RT_CHECK_EQ(e.d.call(cmd::StreamStart, {sec_field(9), 4, 7, 0x80}), -1);
}

// The movie stream as movie_init / movie_stream_loop drive it: 0x2058 from a row's sector
// field with blocks of 7 head sectors (audio) and 0x80 body sectors (video), then 0x2059 feeds
// of 0x20 sectors into a 64 KiB-aligned EE ring, each followed by 0x2030 polls for bit 0x20;
// 0x205a(0) then 0x205a(1) until 1. The file is the counter pattern, so each delivered sector
// names the file sector it came from.
namespace {
constexpr uint32_t kHead = 7, kBody = 0x80, kStart = 10;
uint32_t body_sector(uint32_t i) { return kStart + (i / kBody) * (kHead + kBody) + kHead + i % kBody; }
bool body_matches(const Bytes &ram, uint32_t dst, uint32_t first, uint32_t count, const Bytes &data) {
	for (uint32_t i = 0; i < count; ++i)
		if (std::memcmp(ram.data() + dst + size_t(i) * kSector, data.data() + size_t(body_sector(first + i)) * kSector,
		                kSector) != 0)
			return false;
	return true;
}
} // namespace

RT_TEST(stream_feeds_ring) {
	Env e;
	const Bytes data = pattern(size_t(kFileSectors) * kSector);
	RT_CHECK_EQ(e.d.call(cmd::StreamFeed, {0x200000u, 0x20}), -1); // no stream yet
	RT_CHECK_EQ(e.d.stats().stream_refused, 1u);
	RT_CHECK_EQ(e.d.call(cmd::StreamStart, {sec_field(kStart), 0, kHead, kBody}), 0u);
	RT_CHECK_EQ(e.d.stream_lsn(), kFileLsn + kStart);
	// No feed yet: bit 0x20 is clear (the EE waits for it after each feed).
	RT_CHECK_EQ(e.d.call(cmd::Status) & kStFeedDone, 0u);
	const uint32_t ring = 0x200000u; // two 64 KiB slots, the uncached bit as the EE may pass it
	for (uint32_t k = 0; k < 3; ++k) {
		const uint32_t dst = ring + (k % 2) * 0x10000u;
		RT_CHECK_EQ(e.d.call(cmd::StreamFeed, {dst | 0x20000000u, 0x20}), 0u);
		const uint32_t st = static_cast<uint32_t>(e.d.call(cmd::Status));
		RT_CHECK_EQ(st & kStFeedDone, kStFeedDone);
		RT_CHECK_EQ(st & kStStreamIdle, 0u);
		RT_CHECK(body_matches(e.ee.ram, dst, 0x20 * k, 0x20, data));
	}
	RT_CHECK_EQ(e.d.stats().stream_feeds, 3u);
	RT_CHECK_EQ(e.d.stats().stream_sectors, 0x60u);
	RT_CHECK_EQ(e.d.stats().stream_bytes, 0x30000u);
	RT_CHECK_EQ(e.d.stats().stream_skipped, kHead);
	// A feed across a block edge skips the next block's head and lands contiguously.
	RT_CHECK_EQ(e.d.call(cmd::StreamFeed, {0x100000u, 0xA0}), 0u);
	RT_CHECK(body_matches(e.ee.ram, 0x100000u, 0x60, 0xA0, data));
	RT_CHECK_EQ(e.d.stats().stream_skipped, 2 * kHead);
	RT_CHECK_EQ(e.d.stream_lsn(), kFileLsn + kStart + 2 * (kHead + kBody));
	// Past the image's end the feed ends short, is counted and still reports done.
	RT_CHECK_EQ(e.d.call(cmd::StreamFeed, {0x100000u, 0x200}), 0u);
	RT_CHECK_EQ(e.d.stats().stream_errors, 1u);
	RT_CHECK_EQ(e.d.call(cmd::Status) & kStFeedDone, kStFeedDone);
	// A stop request makes the next feed end at once with nothing moved.
	RT_CHECK_EQ(e.d.call(cmd::StreamStop, {0}), 0u);
	const uint64_t before = e.d.stats().stream_sectors;
	RT_CHECK_EQ(e.d.call(cmd::StreamFeed, {0x100000u, 0x20}), 0u);
	RT_CHECK_EQ(e.d.stats().stream_sectors, before);
	RT_CHECK_EQ(e.d.call(cmd::Status) & kStFeedDone, kStFeedDone);
	RT_CHECK_EQ(e.d.call(cmd::StreamStop, {1}), 1u);
	RT_CHECK_EQ(e.d.call(cmd::Status), kStStreamIdle);
	// Without a body count the stream is contiguous.
	RT_CHECK_EQ(e.d.call(cmd::StreamStart, {sec_field(3), 0, 0, 0}), 0u);
	RT_CHECK_EQ(e.d.call(cmd::StreamFeed, {0x300000u, 0x90}), 0u);
	RT_CHECK(std::memcmp(e.ee.ram.data() + 0x300000u, data.data() + 3 * kSector, 0x90u * kSector) == 0);
	RT_CHECK_EQ(e.d.call(cmd::StreamStop, {1}), 1u);
	// A stream cannot start before 0x2000.
	Env cold(false);
	RT_CHECK_EQ(cold.d.call(cmd::StreamStart, {sec_field(kStart), 0, kHead, kBody}), -1);
}

RT_TEST(unknown_returns_old_result) {
	Env e;
	RT_CHECK_EQ(e.d.call(cmd::SetCore, {1}), 0u);
	RT_CHECK_EQ(e.d.call(cmd::SetCore, {1}), 1u);
	RT_CHECK_EQ(e.d.call(cmd::CallbackThread), 1u);
	RT_CHECK_EQ(e.d.stats().unknown, 1u);
	RT_CHECK_EQ(e.d.call(cmd::Barrier), 0u);
}

// End to end through rt_sif: the EE binds kSid and calls the server over DMAC channels 5/6.
namespace {
constexpr uint32_t kWork = 0x00100000u, kRecv = 0x00101000u, kPkt = 0x00102000u, kDst = 0x00180000u;
struct SifEnv {
	RtMem *mem = rt_mem_create();
	RtDmac *dmac = rt_dmac_create(mem);
	rt::sif::Transport t{mem, dmac};
	rt::sif::IopSifCmd iop{t};
	rt::sif::EeSifCmd ee{t, mem, dmac, kWork, kRecv};
	static void end(void *u, int ch) { static_cast<SifEnv *>(u)->t.dmac_channel_end(ch); }
	SifEnv() {
		RT_CHECK(rt_dmac_attach(dmac) == 0);
		RT_CHECK(t.attach() == 0);
		const RtDmacHooks hooks = {nullptr, &SifEnv::end, this};
		rt_dmac_set_hooks(dmac, &hooks);
		rt_dmac_write32(dmac, RT_DMAC_D_CTRL, RT_DMAC_CTRL_DMAE);
		ee.set_wait_hook([this] { iop.run(); });
		iop.init();
		RT_CHECK(ee.init_rpc() == 0);
		iop.run();
	}
	~SifEnv() {
		rt_dmac_set_hooks(dmac, nullptr);
		rt_dmac_destroy(dmac);
		rt_mem_destroy(mem);
	}
	SifEnv(const SifEnv &) = delete;
	SifEnv &operator=(const SifEnv &) = delete;
	// sceSpu2Remote's "all others" class: 0x40 bytes out, 0x10 back into the same buffer.
	uint32_t remote(rt::sif::RpcClient &c, uint32_t fno, std::array<uint32_t, 6> a = {}) {
		rt_mem_write(mem, kPkt, 4, kPkt);
		for (uint32_t i = 0; i < 6; ++i) rt_mem_write(mem, kPkt + 4 * (i + 1), 4, a[i]);
		RT_CHECK(ee.call_rpc(c, fno, 0, kPkt, kPacketBytes, kPkt, kReplyBytes) == 0);
		return static_cast<uint32_t>(rt_mem_read(mem, kPkt, 4));
	}
};
} // namespace

RT_TEST(sif_end_to_end) {
	SifEnv s;
	rt::cdvd::Image img;
	RT_CHECK(img.open_memory(std::make_shared<const Bytes>(make_iso())) == rt::cdvd::OpenError::None);
	Driver d{[&](uint32_t a, std::span<const uint8_t> b) {
		for (size_t i = 0; i < b.size(); ++i) rt_mem_write(s.mem, a + uint32_t(i), 1, b[i]);
		return true;
	}};
	d.insert(&img);
	d.register_with(s.iop);
	rt::sif::RpcClient c;
	RT_CHECK(s.ee.bind_rpc(c, kSid, 0) == 0);
	RT_CHECK_EQ(c.server, kSid);
	RT_CHECK_EQ(s.remote(c, cmd::DriverInit, {kInitMagic, 0x20001000u, 0x446Eu}), 0u);
	RT_CHECK_EQ(s.remote(c, cmd::ReadEe, {sec_field(7), 0x20000000u | kDst, size_field(5000)}), 0u);
	int frames = 0;
	while ((s.remote(c, cmd::Status) & kStReadActive) && frames < 10) ++frames;
	RT_CHECK_EQ(frames, 1);
	const Bytes data = pattern(size_t(kFileSectors) * kSector);
	bool same = true;
	for (uint32_t i = 0; i < 5000; ++i)
		same = same && rt_mem_read(s.mem, kDst + i, 1) == data[7 * kSector + i];
	RT_CHECK(same);
	RT_CHECK_EQ(s.remote(c, cmd::StreamStop, {1}), 1u);
}

// With the SPU2 limb attached: uploads reach its RAM, 0x7440 keys a voice on (core 1), 0x0005
// keys it off, a 0x205e row plus '@' starts the BGM stream that audio_tick() refills, 'C'
// stops it, and the movie stream hands its head sectors to the limb.
RT_TEST(sound_drives_limb) {
	Env e;
	rt::spu2::Spu2 s;
	e.d.attach_spu2(&s);
	e.d.set_auto_tick(false);
	const Bytes data = pattern(size_t(kFileSectors) * kSector);
	RT_CHECK_EQ(e.d.call(cmd::ReadSpu, {sec_field(2), 0x5000u, size_field(0x1000) - (kSizeBias - kSpuSizeBias)}), 0u);
	while (e.d.read_active()) e.d.tick();
	RT_CHECK(std::memcmp(s.ram() + 0x5000, data.data() + 2 * kSector, 0x1000) == 0);

	uint8_t blk[kPacketBytes] = {};
	put32(blk + 0, 1u << 5);                 // voice 5
	put32(blk + 4, 0x0001u | 0x0010u | 0x0080u); // vol L, pitch, start address
	blk[8] = 0xFF;
	blk[9] = 0x3F;
	blk[20] = 0x00;
	blk[21] = 0x10;                          // pitch 0x1000
	put32(blk + 28, 0x5000u);
	e.d.rpc(cmd::VoiceAttr, blk, kPacketBytes);
	RT_CHECK_EQ(s.active_mask(1), 1u << 5);
	RT_CHECK_EQ(s.voice(1, 5).ssa, 0x5000u);
	const uint8_t loop_blk[16] = {0x00, 0x07, 0x11, 0x11}; // one block that loops on itself
	s.write_ram(0x5000, loop_blk);
	// 0x6418 answers the limb's key status of core 1: voice 5 keyed and sounding (1) from its
	// key-on (the attack before the first sample counts), the others off. With set_voices_idle every voice answers 0 (the old reply).
	e.d.call(cmd::VoiceStatus, {0x1000u});
	RT_CHECK_EQ(e.d.reply()[5], 1);
	std::vector<int16_t> pcm(2 * 64);
	s.render(pcm.data(), 64);
	e.d.call(cmd::VoiceStatus, {0x1000u});
	RT_CHECK_EQ(e.d.reply()[5], 1);
	RT_CHECK_EQ(e.d.reply()[4], 0);
	RT_CHECK_EQ(e.d.reply()[24], 0);
	e.d.set_voices_idle(true);
	e.d.call(cmd::VoiceStatus, {0x1000u});
	RT_CHECK_EQ(e.d.reply()[5], 0);
	e.d.set_voices_idle(false);
	RT_CHECK_EQ(e.d.stats().voice_polls, 3u);
	RT_CHECK_EQ(e.d.call(cmd::SetCore, {1}), 0u);
	// 0x7240 (snd_param_set 0x3771d0: a stage loop's volume every frame): SpuSetVoiceAttr on the
	// current core without a key-on; the voice keeps playing at the new volume.
	const uint64_t kons = s.stats().key_ons;
	uint8_t vb[kPacketBytes] = {};
	put32(vb + 0, 1u << 5);
	put32(vb + 4, 3u); // vol L and R
	vb[8] = 0x00;
	vb[9] = 0x08;      // L 0x0800
	vb[10] = 0x00;
	vb[11] = 0x04;     // R 0x0400
	e.d.rpc(cmd::SetVoiceAttr, vb, kPacketBytes);
	RT_CHECK_EQ(s.voice(1, 5).vol_l, 0x0800);
	RT_CHECK_EQ(s.voice(1, 5).vol_r, 0x0400);
	RT_CHECK_EQ(s.voice(1, 5).ssa, 0x5000u);
	RT_CHECK_EQ(s.stats().key_ons, kons);
	RT_CHECK_EQ(s.active_mask(1), 1u << 5);
	RT_CHECK_EQ(e.d.stats().voice_attrs, 1u);
	// On core 0 the bank's defaults (every voice) leave the BGM player's voices 22/23 alone.
	e.d.call(cmd::SetCore, {0});
	put32(vb + 0, 0xFFFFFFu);
	e.d.rpc(cmd::SetVoiceAttr, vb, kPacketBytes);
	RT_CHECK_EQ(s.voice(0, 0).vol_l, 0x0800);
	RT_CHECK_EQ(s.voice(0, 22).vol_l, 0);
	RT_CHECK_EQ(s.voice(0, 23).vol_r, 0);
	e.d.call(cmd::SetCore, {1});
	e.d.call(cmd::SetKey, {0, 1u << 5});
	RT_CHECK_EQ(s.voice(1, 5).env.phase, uint8_t(rt::spu2::Adsr::Release));

	// Row 2: type 1, loop flag (byte 1 negative), volume 0x2000, 8 sectors from file sector 30.
	RT_CHECK_EQ(e.d.call(cmd::StreamTable, {2, 0x8001u, 0x2000u, sec_field(30), size_field(8 * kSector), 2}), 0u);
	uint8_t bc[kPacketBytes];
	std::memset(bc, 0xFF, sizeof bc);
	bc[0] = 0x40;
	bc[1] = 0x02;
	e.d.rpc(cmd::ByteCode, bc, kPacketBytes);
	RT_CHECK_EQ(e.d.bgm_track(), 2);
	RT_CHECK_EQ(e.d.stats().bgm_starts, 1u);
	e.d.audio_tick();
	RT_CHECK(e.d.stats().bgm_sectors >= 8u);  // the track, then its loop from sector 2 on
	RT_CHECK(e.d.stats().bgm_loops >= 1u);
	RT_CHECK(s.stream_queued() > 0u);
	bc[0] = 0x43;
	bc[1] = 0xFF;
	e.d.rpc(cmd::ByteCode, bc, kPacketBytes);
	RT_CHECK_EQ(e.d.bgm_track(), -1);
	RT_CHECK_EQ(s.stream_queued(), 0u);
	// A row of an unknown type is counted, not played; so is type 3 without a way to the EE.
	RT_CHECK_EQ(e.d.call(cmd::StreamTable, {3, 0x0005u, 0x2000u, sec_field(30), size_field(kSector), 0}), 0u);
	RT_CHECK_EQ(e.d.call(cmd::StreamTable, {4, 0x0003u, 0x2000u, sec_field(30), size_field(kSector), 0}), 0u);
	bc[0] = 0x40;
	bc[1] = 0x04;
	e.d.rpc(cmd::ByteCode, bc, kPacketBytes);
	RT_CHECK_EQ(e.d.stats().bgm_unplayed, 1u);
	bc[0] = 0x40;
	bc[1] = 0x03;
	e.d.rpc(cmd::ByteCode, bc, kPacketBytes);
	RT_CHECK_EQ(e.d.stats().bgm_unplayed, 2u);

	// The movie stream: the head sectors are taken for the limb (held until '\'), the body goes
	// to the EE as before. The counter pattern is not ADPCM, so none of it is played.
	const uint64_t bytes0 = s.stats().stream_bytes;
	RT_CHECK_EQ(e.d.call(cmd::StreamStart, {sec_field(kStart), 0, kHead, kBody}), 0u);
	RT_CHECK_EQ(e.d.call(cmd::StreamFeed, {0x200000u, 0x20}), 0u);
	RT_CHECK_EQ(e.d.stats().audio_sectors, kHead);
	RT_CHECK_EQ(e.d.stats().stream_skipped, 0u);
	RT_CHECK_EQ(s.stats().stream_bytes - bytes0, 0u);
	RT_CHECK(body_matches(e.ee.ram, 0x200000u, 0, 0x20, data));
	bc[0] = 0x5C;
	bc[1] = 0x00;
	e.d.rpc(cmd::ByteCode, bc, kPacketBytes);
	RT_CHECK_EQ(s.stats().stream_bytes - bytes0, 0u);
	RT_CHECK_EQ(e.d.stats().movie_audio_cut, uint64_t(kHead) * kSector);
}

// Type 2 (resident): the EE uploaded the track to SPU2 RAM; '@' keys voices 22/23 of core 0 on
// at the fixed left/right addresses, 44.1 kHz, with the IRX's ADSR; the data's own loop flags
// keep it going. Stereo puts voice 22 left and 23 right, mono ('Q') both at 65 %; 'D' changes
// the voices' volume; '@' of the same track does not restart it; 'C' keys both off. Bit 7 cues.
RT_TEST(bgm_resident_type2) {
	Env e;
	rt::spu2::Spu2 s;
	e.d.attach_spu2(&s);
	// 64 blocks a side: loop start on the first, loop end + repeat on the last.
	Bytes side(64 * 16);
	for (uint32_t b = 0; b < 64; ++b)
		adpcm_block(side.data() + 16 * b, b < 32 ? 3 : 5, b == 0 ? 0x04 : (b == 63 ? 0x03 : 0x00));
	s.write_ram(kResidentLeft, side);
	s.write_ram(kResidentRight, side);
	// Row 0: type 2, loop byte -93 (0xa3), volume 0x2666; the sector and size are not used.
	RT_CHECK_EQ(e.d.call(cmd::StreamTable, {0, 0xA302u, 0xFC002666u, sec_field(0), size_field(804000), 0xDB82u}), 0u);
	uint8_t bc[kPacketBytes];
	auto send = [&](std::initializer_list<uint8_t> ops) {
		std::memset(bc, 0xFF, sizeof bc);
		size_t i = 0;
		for (uint8_t o : ops) bc[i++] = o;
		e.d.rpc(cmd::ByteCode, bc, kPacketBytes);
	};
	send({0x40, 0x00});
	RT_CHECK_EQ(e.d.bgm_track(), 0);
	RT_CHECK_EQ(e.d.bgm_type(), 2);
	RT_CHECK_EQ(e.d.stats().bgm_resident, 1u);
	RT_CHECK_EQ(s.active_mask(0), kBgmVoices);
	RT_CHECK_EQ(s.voice(0, 22).ssa, kResidentLeft);
	RT_CHECK_EQ(s.voice(0, 23).ssa, kResidentRight & ~0xFu);
	RT_CHECK_EQ(s.voice(0, 22).pitch, rt::spu2::kPitch441);
	RT_CHECK(e.d.stereo());
	RT_CHECK_EQ(s.voice(0, 22).vol_l, 0x2666u);
	RT_CHECK_EQ(s.voice(0, 22).vol_r, 0u);
	RT_CHECK_EQ(s.voice(0, 23).vol_l, 0u);
	RT_CHECK_EQ(s.voice(0, 23).vol_r, 0x2666u);
	RT_CHECK_EQ(s.voice(0, 22).env.r1 & 0xF, 0xFu); // sustain level 0xf
	RT_CHECK_EQ(s.voice(0, 22).env.r2 & 0x1F, 3u);  // release rate 3
	// Two seconds: still on (it loops), sound on both sides, nothing taken from the stream.
	std::vector<int16_t> out(2 * 96000);
	s.render(out.data(), 96000);
	RT_CHECK_EQ(s.active_mask(0), kBgmVoices);
	RT_CHECK(s.rms(0) > 200.0);
	RT_CHECK(s.rms(1) > 200.0);
	RT_CHECK_EQ(s.stats().stream_frames, 0u);
	// Mono: both voices on both sides at 65 %; 'D' to half at once halves them.
	send({0x51});
	RT_CHECK(!e.d.stereo());
	RT_CHECK_EQ(s.voice(0, 22).vol_l, 0x2666u * 0x41u / 100u);
	RT_CHECK_EQ(s.voice(0, 23).vol_l, s.voice(0, 23).vol_r);
	send({0x44, 0x40, 0x00});
	RT_CHECK_EQ(s.voice(0, 22).vol_l, int32_t((0x80 * 0x2666 * 0x40) >> 14) * 0x41 / 100);
	send({0x50});
	// The same track again: no restart (no new key-on).
	const uint64_t keyons = s.stats().key_ons;
	send({0x40, 0x00});
	RT_CHECK_EQ(s.stats().key_ons, keyons);
	RT_CHECK_EQ(e.d.stats().bgm_starts, 1u);
	// 'C': both voices released.
	send({0x43});
	RT_CHECK_EQ(e.d.bgm_track(), -1);
	RT_CHECK_EQ(s.voice(0, 22).env.phase, uint8_t(rt::spu2::Adsr::Release));
	RT_CHECK_EQ(s.voice(0, 23).env.phase, uint8_t(rt::spu2::Adsr::Release));
	// Cued with bit 7: nothing keyed until '@' of the track without it.
	s.render(out.data(), 4800);
	RT_CHECK_EQ(s.active_mask(0), 0u);
	send({0x40, 0x80});
	RT_CHECK_EQ(e.d.bgm_track(), 0);
	RT_CHECK_EQ(s.active_mask(0), 0u);
	send({0x40, 0x00});
	RT_CHECK_EQ(s.active_mask(0), kBgmVoices);
	RT_CHECK_EQ(e.d.stats().bgm_starts, 2u);
	// A movie stream stops it (FUN_00002600 sets 0x63e) and '@' is ignored while it runs.
	RT_CHECK_EQ(e.d.call(cmd::StreamStart, {sec_field(kStart), 0, kHead, kBody}), 0u);
	RT_CHECK_EQ(s.voice(0, 22).env.phase, uint8_t(rt::spu2::Adsr::Release));
	send({0x40, 0x00});
	RT_CHECK_EQ(e.d.bgm_track(), -1);
}

// Type 3 (EE-resident) end to end through rt_sif: '@' starts the track; audio_tick() writes the
// request {sector, IOP address, sectors, 0} to the notify area and sends SIF command 1 to the
// EE; the EE answers with sceSifSendCmd(0, pkt, 0x10, its copy + sector * 0x800, IOP address,
// sectors << 11), as io_send_pending_sifcmd does; the chunk reaches the limb's stream. One
// request at a time, 0x40 sectors at most; the loop goes back to sector 0.
namespace {
constexpr uint32_t kSifWork = 0x00100000u, kSifRecv = 0x00101000u;
constexpr uint32_t kNotify = 0x00190000u, kEeCopy = 0x00200000u, kAnswerPkt = 0x00103000u;
} // namespace

RT_TEST(bgm_ee_type3) {
	RtMem *mem = rt_mem_create();
	RtDmac *dmac = rt_dmac_create(mem);
	rt::sif::Transport t{mem, dmac};
	rt::sif::IopSifCmd iop{t};
	rt::sif::EeSifCmd ee{t, mem, dmac, kSifWork, kSifRecv};
	struct End {
		static void fn(void *u, int ch) { static_cast<rt::sif::Transport *>(u)->dmac_channel_end(ch); }
	};
	RT_CHECK(rt_dmac_attach(dmac) == 0);
	RT_CHECK(t.attach() == 0);
	const RtDmacHooks hooks = {nullptr, &End::fn, &t};
	rt_dmac_set_hooks(dmac, &hooks);
	rt_dmac_write32(dmac, RT_DMAC_D_CTRL, RT_DMAC_CTRL_DMAE);
	ee.set_wait_hook([&] { iop.run(); });
	iop.init();
	RT_CHECK(ee.init_rpc() == 0);
	iop.run();
	uint32_t requests_seen = 0;
	ee.add_cmd_handler(kEeCmdRequest, [&](const uint8_t *, uint32_t) { ++requests_seen; });

	rt::cdvd::Image img;
	RT_CHECK(img.open_memory(std::make_shared<const Bytes>(make_iso())) == rt::cdvd::OpenError::None);
	Driver d{[&](uint32_t a, std::span<const uint8_t> b) {
		for (size_t i = 0; i < b.size(); ++i) rt_mem_write(mem, a + uint32_t(i), 1, b[i]);
		return true;
	}};
	d.insert(&img);
	d.register_with(iop);
	rt::spu2::Spu2 s;
	d.attach_spu2(&s);
	RT_CHECK_EQ(d.call(cmd::DriverInit, {kInitMagic, 0x20000000u | kNotify, 0x446Eu}), 0u);
	// The EE's copy: 0x50 sectors of ADPCM (left/right in 0x400-byte halves), so two requests
	// (0x40, then 0x10) per pass.
	constexpr uint32_t kTrackSectors = 0x50;
	Bytes track(size_t(kTrackSectors) * kSector);
	for (size_t b = 0; b < track.size(); b += 16) adpcm_block(track.data() + b, 2, 0);
	for (size_t i = 0; i < track.size(); ++i) rt_mem_write(mem, kEeCopy + uint32_t(i), 1, track[i]);
	// Row 3: type 3, loop byte -56, volume 0x2333, the size of the copy; sector field unused.
	RT_CHECK_EQ(d.call(cmd::StreamTable, {3, 0xC803u, 0xFC002333u, sec_field(0), size_field(kTrackSectors * kSector),
	                                      0xFFFFAC50u}),
	            0u);
	uint8_t bc[kPacketBytes];
	std::memset(bc, 0xFF, sizeof bc);
	bc[0] = 0x40;
	bc[1] = 0x03;
	d.rpc(cmd::ByteCode, bc, kPacketBytes);
	RT_CHECK_EQ(d.bgm_track(), 3);
	RT_CHECK_EQ(d.bgm_type(), 3);
	RT_CHECK_EQ(d.stats().bgm_ee, 1u);
	// The EE side of io_send_pending_sifcmd: read the request, DMA the chunk, send command 0.
	auto answer = [&]() {
		uint32_t w[4];
		for (uint32_t i = 0; i < 4; ++i) w[i] = static_cast<uint32_t>(rt_mem_read(mem, kNotify + 4 * i, 4));
		RT_CHECK(ee.send_cmd(kEeCmdAnswer, kAnswerPkt, 0x10, kEeCopy + w[0] * kSector, w[1], w[2] * kSector) != 0);
		iop.run();
		return std::array<uint32_t, 4>{w[0], w[1], w[2], w[3]};
	};
	d.audio_tick();
	RT_CHECK(d.ee_request_pending());
	RT_CHECK_EQ(requests_seen, 1u);
	d.audio_tick(); // one request at a time
	RT_CHECK_EQ(d.stats().ee_requests, 1u);
	std::array<uint32_t, 4> w = answer();
	RT_CHECK_EQ(w[0], 0u);
	RT_CHECK_EQ(w[1], kEeBgmIopBuf);
	RT_CHECK_EQ(w[2], kEeChunkSectors);
	RT_CHECK_EQ(w[3], 0u);
	RT_CHECK(!d.ee_request_pending());
	RT_CHECK_EQ(d.stats().ee_answers, 1u);
	RT_CHECK_EQ(d.stats().bgm_sectors, kEeChunkSectors);
	// 0x40 sectors = 0x40 L/R pairs of 0x400 bytes a side, 64 blocks of 28 samples each.
	RT_CHECK_EQ(s.stream_queued(), size_t(kEeChunkSectors) * 64u * 28u);
	// Drain below a second and the next request asks for the rest from sector 0x40.
	std::vector<int16_t> out(2 * 48000);
	s.render(out.data(), 48000);
	s.render(out.data(), 48000);
	RT_CHECK(s.rms(0) > 50.0);
	d.audio_tick();
	w = answer();
	RT_CHECK_EQ(w[0], kEeChunkSectors);
	RT_CHECK_EQ(w[2], kTrackSectors - kEeChunkSectors);
	RT_CHECK_EQ(d.stats().bgm_sectors, kTrackSectors);
	// The end: it loops (the loop byte is negative) back to sector 0.
	s.render(out.data(), 48000);
	d.audio_tick();
	w = answer();
	RT_CHECK_EQ(w[0], 0u);
	RT_CHECK_EQ(d.stats().bgm_loops, 1u);
	// An answer without a request is counted and ignored; one for a stopped track is dropped.
	RT_CHECK(ee.send_cmd(kEeCmdAnswer, kAnswerPkt, 0x10, kEeCopy, kEeBgmIopBuf, kSector) != 0);
	iop.run();
	RT_CHECK_EQ(d.stats().ee_stray, 1u);
	s.render(out.data(), 48000);
	s.render(out.data(), 48000);
	d.audio_tick();
	RT_CHECK(d.ee_request_pending());
	std::memset(bc, 0xFF, sizeof bc);
	bc[0] = 0x43;
	d.rpc(cmd::ByteCode, bc, kPacketBytes);
	RT_CHECK_EQ(s.stream_queued(), 0u);
	answer();
	RT_CHECK_EQ(s.stream_queued(), 0u);
	RT_CHECK(!d.ee_request_pending());
	rt_dmac_set_hooks(dmac, nullptr);
	rt_dmac_destroy(dmac);
	rt_mem_destroy(mem);
}

// The movie's audio: the head sectors (one per block here) wait until '\' id, then play at
// 44.1 kHz (0x400 bytes a side per 0x800: 1792 frames), bounded by the driver's own table (read
// from \IRX\RSPU2DRV.IRX on the disc: audio bytes rounded up to 0x800); a stream stop drops what
// is still queued. Without a table, the first non-ADPCM block ends the audio.
RT_TEST(movie_audio_bounded) {
	constexpr uint32_t kMHead = 1, kMBody = 4, kBlocks = 6, kMStart = 40;
	Bytes heads(size_t(kBlocks) * (kMHead + kMBody) * kSector, 0x77);
	for (uint32_t b = 0; b < kBlocks; ++b)
		for (uint32_t o = 0; o < kMHead * kSector; o += 16)
			adpcm_block(heads.data() + size_t(b) * (kMHead + kMBody) * kSector + o, 4, 0);
	const uint32_t audio = 3 * kMovieAudioStep + 0x100; // plays as 4 steps
	Env e(make_iso_irx({{0x00012000u, 0x01000000u, audio}, {0x00663333u, 0x00100000u, 0x2000u}}, kMStart, heads));
	RT_CHECK_EQ(e.d.stats().movie_rows, 2u);
	RT_CHECK_EQ(e.d.movie_audio_len(0), audio);
	RT_CHECK_EQ(e.d.movie_audio_len(1), 0x2000u);
	rt::spu2::Spu2 s;
	e.d.attach_spu2(&s);
	RT_CHECK_EQ(e.d.call(cmd::StreamStart, {sec_field(kMStart), 0, kMHead, kMBody}), 0u);
	RT_CHECK_EQ(e.d.call(cmd::StreamFeed, {0x200000u, 2 * kMBody}), 0u);
	RT_CHECK_EQ(e.d.stats().audio_sectors, 2 * kMHead);
	RT_CHECK_EQ(s.stats().stream_bytes, 0u); // not before '\'
	uint8_t bc[kPacketBytes];
	std::memset(bc, 0xFF, sizeof bc);
	bc[0] = 0x45;
	bc[1] = 0x80;
	bc[2] = 0x5C;
	bc[3] = 0x00;
	e.d.rpc(cmd::ByteCode, bc, kPacketBytes);
	RT_CHECK_EQ(s.stats().stream_bytes, 2u * kSector);
	RT_CHECK_EQ(s.stream_queued(), 2u * 1792u);
	// The rate: one second at 48 kHz takes 44100 stream frames.
	std::vector<int16_t> out(2 * 48000);
	s.render(out.data(), 1000);
	const uint64_t used0 = s.stats().stream_frames;
	RT_CHECK(used0 >= 915 && used0 <= 922);
	// The rest of the stream: only 4 steps in all are played; the others are held back.
	RT_CHECK_EQ(e.d.call(cmd::StreamFeed, {0x200000u, 4 * kMBody}), 0u);
	RT_CHECK_EQ(e.d.stats().movie_audio_bytes, 4u * kMovieAudioStep);
	RT_CHECK_EQ(e.d.stats().movie_audio_cut, 2u * kSector);
	// The table's volume for the stream's id (0x2058 a1): 0x2000, stereo.
	s.render(out.data(), 1000);
	RT_CHECK(s.rms(0) > 100.0);
	// A stop drops the queue.
	RT_CHECK(s.stream_queued() > 0u);
	RT_CHECK_EQ(e.d.call(cmd::StreamStop, {0}), 0u);
	RT_CHECK_EQ(s.stream_queued(), 0u);
	RT_CHECK_EQ(e.d.stats().movie_audio_stops, 1u);
	RT_CHECK(!e.d.movie_audio());
	RT_CHECK_EQ(e.d.call(cmd::StreamStop, {1}), 1u);

	// No table on this disc: the audio ends at the first block that is not ADPCM (the head
	// data after the movie's audio), rounded down to a step.
	Bytes heads2 = heads;
	heads2[size_t(2) * (kMHead + kMBody) * kSector + 0x420] = 0x9C; // block 2: filter 9
	Env n(make_iso_irx({}, kMStart, heads2));
	RT_CHECK_EQ(n.d.stats().movie_rows, 0u);
	rt::spu2::Spu2 s2;
	n.d.attach_spu2(&s2);
	RT_CHECK_EQ(n.d.call(cmd::StreamStart, {sec_field(kMStart), 0, kMHead, kMBody}), 0u);
	n.d.rpc(cmd::ByteCode, bc, kPacketBytes);
	RT_CHECK_EQ(n.d.call(cmd::StreamFeed, {0x200000u, kBlocks * kMBody}), 0u);
	RT_CHECK_EQ(n.d.stats().movie_audio_bytes, 2u * kSector);
	RT_CHECK_EQ(n.d.stats().movie_audio_cut, 4u * kSector);
}

RT_TEST_MAIN()
