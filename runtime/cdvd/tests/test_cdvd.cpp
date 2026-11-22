// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_cdvd tests. Every image is built here by a tiny ISO 9660 writer from made-up names and
// pattern bytes: nested directories, a directory extent over two sectors, a file
// spanning many sectors, raw 2352-byte Mode 1 and Mode 2 wraps (with and without the 150-sector
// pregap), 2336-byte Mode 2, .cue and .toc sheets, and the HLE drive's call semantics.
//
//   rt_cdvd_tests            run every test
//   rt_cdvd_tests <name>     run those whose name contains <name>
#include "rt_cdvd/cdvd.h"
#include "rt_test.h"

#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <vector>

using namespace rt::cdvd;

namespace {

using Bytes = std::vector<uint8_t>;

struct Node {
	std::string name;
	bool dir = false;
	Bytes data;
	std::vector<Node> kids;
	uint32_t lsn = 0, size = 0;
};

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

std::string rec_name(const Node &n) { return n.dir ? n.name : n.name + ";1"; }
uint32_t rec_len(size_t nlen) { return static_cast<uint32_t>(33 + nlen + ((nlen % 2 == 0) ? 1 : 0)); }

// Directory size in bytes (whole sectors; records never cross a sector).
uint32_t dir_bytes(const Node &d) {
	uint32_t sectors = 1, off = 34 * 2;
	for (const Node &k : d.kids) {
		const uint32_t l = rec_len(rec_name(k).size());
		if (off + l > kSector) {
			++sectors;
			off = 0;
		}
		off += l;
	}
	return sectors * kSector;
}

void assign_dirs(Node &d, uint32_t &next) {
	d.size = dir_bytes(d);
	d.lsn = next;
	next += d.size / kSector;
	for (Node &k : d.kids)
		if (k.dir) assign_dirs(k, next);
}
void assign_files(Node &d, uint32_t &next) {
	for (Node &k : d.kids) {
		if (k.dir) {
			assign_files(k, next);
		} else {
			k.lsn = next;
			k.size = static_cast<uint32_t>(k.data.size());
			next += (k.size + kSector - 1) / kSector;
		}
	}
}

void write_rec(uint8_t *p, const Node &n, const std::string &name, bool self_dot) {
	const uint32_t l = rec_len(name.size());
	p[0] = static_cast<uint8_t>(l);
	put32(p + 2, n.lsn);
	put32be(p + 6, n.lsn);
	put32(p + 10, n.size);
	put32be(p + 14, n.size);
	const uint8_t date[7] = {101, 2, 3, 4, 5, 6, 0};  // 2001-02-03 04:05:06
	std::memcpy(p + 18, date, 7);
	p[25] = n.dir ? 0x02 : 0x00;
	put16both(p + 28, 1);
	p[32] = static_cast<uint8_t>(name.size());
	std::memcpy(p + 33, name.data(), name.size());
	(void)self_dot;
}

void write_dir(Bytes &img, const Node &d, const Node &parent) {
	uint8_t *base = img.data() + size_t(d.lsn) * kSector;
	write_rec(base, d, std::string(1, '\0'), true);
	write_rec(base + 34, parent, std::string(1, '\1'), true);
	uint32_t sec = 0, off = 68;
	for (const Node &k : d.kids) {
		const std::string nm = rec_name(k);
		const uint32_t l = rec_len(nm.size());
		if (off + l > kSector) {
			++sec;
			off = 0;
		}
		write_rec(base + sec * kSector + off, k, nm, false);
		off += l;
	}
	for (const Node &k : d.kids) {
		if (k.dir) write_dir(img, k, d);
		else if (!k.data.empty()) // an empty file has no data pointer (UBSan: memcpy with null)
			std::memcpy(img.data() + size_t(k.lsn) * kSector, k.data.data(), k.data.size());
	}
}

Bytes make_iso(Node root) {
	root.dir = true;
	uint32_t next = 18;
	assign_dirs(root, next);
	assign_files(root, next);
	Bytes img(size_t(next) * kSector, 0);
	uint8_t *pvd = img.data() + 16 * kSector;
	pvd[0] = 1;
	std::memcpy(pvd + 1, "CD001", 5);
	pvd[6] = 1;
	std::memcpy(pvd + 40, "RTCDVD_TEST", 11);
	put32(pvd + 80, next);
	put32be(pvd + 84, next);
	put16both(pvd + 128, 2048);
	write_rec(pvd + 156, root, std::string(1, '\0'), true);
	uint8_t *term = img.data() + 17 * kSector;
	term[0] = 0xFF;
	std::memcpy(term + 1, "CD001", 5);
	term[6] = 1;
	write_dir(img, root, root);
	return img;
}

uint8_t bcd(uint32_t v) { return static_cast<uint8_t>(((v / 10) << 4) | (v % 10)); }

// Wrap into raw sectors like rccensus synth.to_raw (EDC/ECC left zero); `lead` blank sectors first.
Bytes to_raw(const Bytes &iso, int mode, uint32_t lead = 0) {
	Bytes out(size_t(lead) * kRaw, 0);
	for (uint32_t lba = 0; lba < iso.size() / kSector; ++lba) {
		const uint32_t a = lba + 150;
		const uint8_t hdr[16] = {0, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0,
		                         bcd(a / 4500), bcd((a / 75) % 60), bcd(a % 75), static_cast<uint8_t>(mode)};
		out.insert(out.end(), hdr, hdr + 16);
		if (mode == 2) {
			const uint8_t sub[8] = {0, 0, 8, 0, 0, 0, 8, 0};
			out.insert(out.end(), sub, sub + 8);
			out.insert(out.end(), iso.begin() + lba * kSector, iso.begin() + (lba + 1) * kSector);
			out.insert(out.end(), 280, 0);
		} else {
			out.insert(out.end(), iso.begin() + lba * kSector, iso.begin() + (lba + 1) * kSector);
			out.insert(out.end(), 288, 0);
		}
	}
	return out;
}

Bytes to_2336(const Bytes &iso) {
	Bytes out;
	for (uint32_t lba = 0; lba < iso.size() / kSector; ++lba) {
		const uint8_t sub[8] = {0, 0, 8, 0, 0, 0, 8, 0};
		out.insert(out.end(), sub, sub + 8);
		out.insert(out.end(), iso.begin() + lba * kSector, iso.begin() + (lba + 1) * kSector);
		out.insert(out.end(), 280, 0);
	}
	return out;
}

Bytes pattern(size_t n, uint32_t seed) {
	Bytes b(n);
	uint32_t x = seed * 2654435761u + 1;
	for (size_t i = 0; i < n; ++i) {
		x = x * 1103515245u + 12345u;
		b[i] = static_cast<uint8_t>(x >> 16);
	}
	return b;
}

Node file(const std::string &name, Bytes data) {
	Node n;
	n.name = name;
	n.data = std::move(data);
	return n;
}
Node dir(const std::string &name, std::vector<Node> kids) {
	Node n;
	n.name = name;
	n.dir = true;
	n.kids = std::move(kids);
	return n;
}

constexpr size_t kBigSize = 37 * kSector + 1234;

Node sample_tree() {
	std::vector<Node> many;
	for (int i = 0; i < 80; ++i) {
		char nm[16];
		std::snprintf(nm, sizeof nm, "F%03d.DAT", i);
		many.push_back(file(nm, pattern(10 + size_t(i), uint32_t(1000 + i))));
	}
	return dir("", {file("SYSTEM.TXT", pattern(100, 1)),
	                dir("DATA", {file("BIG.BIN", pattern(kBigSize, 2)),
	                             dir("SUB", {dir("DEEP", {file("LEAF.DAT", pattern(3000, 3))})})}),
	                dir("MANY", std::move(many)), file("EMPTY.DAT", {})});
}

std::shared_ptr<const std::vector<uint8_t>> share(Bytes b) { return std::make_shared<const Bytes>(std::move(b)); }

// An EE memory stand-in for the sink: a flat 4 MiB buffer.
struct Mem {
	Bytes ram = Bytes(4u << 20, 0);
	bool fail = false;
	MemSink sink() {
		return [this](uint32_t a, std::span<const uint8_t> b) {
			if (fail || a > ram.size() || b.size() > ram.size() - a) return false;
			if (!b.empty())
				std::memcpy(ram.data() + a, b.data(), b.size());
			return true;
		};
	}
};

bool write_file(const std::string &path, const void *data, size_t n) {
	std::FILE *f = std::fopen(path.c_str(), "wb");
	if (!f) return false;
	const bool ok = std::fwrite(data, 1, n, f) == n;
	return std::fclose(f) == 0 && ok;
}

void check_tree(const Image &img) {
	CdlFile f;
	RT_CHECK(search_file(img, "\\SYSTEM.TXT;1", f));
	RT_CHECK_EQ(f.size, 100);
	RT_CHECK(std::strcmp(f.name, "SYSTEM.TXT;1") == 0);
	RT_CHECK(search_file(img, "\\DATA\\BIG.BIN;1", f));
	RT_CHECK_EQ(f.size, kBigSize);
	const Bytes big = pattern(kBigSize, 2);
	uint8_t s[kSector];
	RT_CHECK(img.read_user(f.lsn + 37, s));
	RT_CHECK(std::memcmp(s, big.data() + 37 * kSector, 1234) == 0);
	RT_CHECK(search_file(img, "\\DATA\\SUB\\DEEP\\LEAF.DAT;1", f));
	RT_CHECK_EQ(f.size, 3000);
	const Bytes leaf = pattern(3000, 3);
	RT_CHECK(img.read_user(f.lsn + 1, s));
	RT_CHECK(std::memcmp(s, leaf.data() + kSector, 3000 - kSector) == 0);
}

} // namespace

RT_TEST(iso2048_detect_and_lookup) {
	Image img;
	RT_CHECK(img.open_memory(share(make_iso(sample_tree()))) == OpenError::None);
	RT_CHECK(img.format() == SectorFormat::Iso2048);
	RT_CHECK_EQ(img.volume_space_size(), img.sector_count());
	check_tree(img);
	CdlFile f;
	// Case, slashes and the version are ignored (README.md, "Path lookup").
	RT_CHECK(search_file(img, "/data/sub/deep/leaf.dat", f));
	RT_CHECK_EQ(f.size, 3000);
	RT_CHECK(search_file(img, "\\\\DATA\\BIG.BIN;2", f));
	// The record date becomes sceCdlFILE.date.
	RT_CHECK_EQ(f.date[1], 6);
	RT_CHECK_EQ(f.date[3], 4);
	RT_CHECK_EQ(f.date[5], 2);
	RT_CHECK_EQ(f.date[6] | (f.date[7] << 8), 2001);
	RT_CHECK(search_file(img, "\\EMPTY.DAT;1", f));
	RT_CHECK_EQ(f.size, 0);
}

RT_TEST(missing_and_wrong_kind) {
	Image img;
	RT_CHECK(img.open_memory(share(make_iso(sample_tree()))) == OpenError::None);
	CdlFile f;
	RT_CHECK(!search_file(img, "\\NOPE.BIN;1", f));
	RT_CHECK(!search_file(img, "\\DATA\\SUB\\MISSING.DAT;1", f));
	RT_CHECK(!search_file(img, "\\NODIR\\LEAF.DAT;1", f));
	RT_CHECK(!search_file(img, "\\SYSTEM.TXT\\X;1", f));  // a file used as a directory
	RT_CHECK(!search_file(img, "\\", f));
	RT_CHECK(!search_file(img, "", f));
	RT_CHECK(!search_file(img, "\\DATA\\BIG.BI;1", f));   // no prefix match
	bool is_dir = false;
	RT_CHECK(search_file(img, "\\DATA\\SUB", f, &is_dir));
	RT_CHECK(is_dir);
	Drive d(nullptr);
	d.insert(&img);
	RT_CHECK_EQ(d.sceCdSearchFile(&f, "\\DATA\\SUB"), 0);  // directories are not files
	RT_CHECK_EQ(d.sceCdSearchFile(&f, "\\NOPE.BIN;1"), 0);
	RT_CHECK_EQ(d.sceCdSearchFile(&f, "\\DATA\\BIG.BIN;1"), 1);
}

RT_TEST(directory_over_two_sectors) {
	Image img;
	RT_CHECK(img.open_memory(share(make_iso(sample_tree()))) == OpenError::None);
	CdlFile f;
	bool is_dir = false;
	RT_CHECK(search_file(img, "\\MANY", f, &is_dir));
	RT_CHECK(f.size >= 2 * kSector);
	for (int i = 0; i < 80; ++i) {
		char p[32];
		std::snprintf(p, sizeof p, "\\MANY\\F%03d.DAT;1", i);
		RT_CHECK(search_file(img, p, f));
		RT_CHECK_EQ(f.size, 10 + i);
	}
}

RT_TEST(raw_2352_mode2_mode1_pregap_2336) {
	const Bytes iso = make_iso(sample_tree());
	{
		Image img;
		RT_CHECK(img.open_memory(share(to_raw(iso, 2))) == OpenError::None);
		RT_CHECK(img.format() == SectorFormat::Raw2352Mode2);
		check_tree(img);
		uint8_t raw[2340];
		RT_CHECK(img.read_raw_tail(16, 12, raw, 2340));
		RT_CHECK_EQ(raw[3], 2);         // the mode byte
		RT_CHECK_EQ(raw[2], bcd(16));   // frame of LSN 16 + 150 = 00:02:16
		RT_CHECK(std::memcmp(raw + 12 + 1, "CD001", 5) == 0);
	}
	{
		Image img;
		RT_CHECK(img.open_memory(share(to_raw(iso, 1))) == OpenError::None);
		RT_CHECK(img.format() == SectorFormat::Raw2352Mode1);
		check_tree(img);
	}
	{
		Image img;
		RT_CHECK(img.open_memory(share(to_raw(iso, 2, kPregap))) == OpenError::None);
		RT_CHECK_EQ(img.lead(), kPregap);
		check_tree(img);
	}
	{
		Image img;
		RT_CHECK(img.open_memory(share(to_2336(iso))) == OpenError::None);
		RT_CHECK(img.format() == SectorFormat::Mode2_2336);
		check_tree(img);
	}
	{
		Image img;
		RT_CHECK(img.open_memory(share(Bytes(40 * kSector, 0))) == OpenError::NotIso9660);
		RT_CHECK(!img.is_open());
	}
}

RT_TEST(sheets_cue_toc) {
	Sheet sh;
	RT_CHECK(parse_sheet("FILE \"game data.bin\" BINARY\r\n  TRACK 01 MODE2/2352\r\n    INDEX 01 00:02:00\r\n"
	                     "  TRACK 02 AUDIO\r\n    INDEX 01 10:00:00\r\n",
	                     "dir/x.cue", sh));
	RT_CHECK(sh.data_file == "dir/game data.bin");
	RT_CHECK_EQ(sh.lead, 150);
	RT_CHECK_EQ(sh.tracks, 2);
	RT_CHECK(parse_sheet("CD_ROM_XA\n// Track 1\nTRACK MODE2_RAW\nDATAFILE \"t.bin\" 00:00:00 // length\n", "/a/t.toc", sh));
	RT_CHECK(sh.container == Container::Toc);
	RT_CHECK(sh.data_file == "/a/t.bin");
	RT_CHECK(!parse_sheet("REM nothing\n", "x.cue", sh));

	// On disk: a .bin with the pregap, named by a .cue with INDEX 01 00:02:00, and a .toc.
	const Bytes raw = to_raw(make_iso(sample_tree()), 2, kPregap);
	RT_CHECK(write_file("rt_cdvd_test.bin", raw.data(), raw.size()));
	const char cue[] = "FILE \"rt_cdvd_test.bin\" BINARY\n TRACK 01 MODE2/2352\n  INDEX 01 00:02:00\n";
	RT_CHECK(write_file("rt_cdvd_test.cue", cue, sizeof cue - 1));
	const char toc[] = "CD_ROM_XA\nTRACK MODE2_RAW\nDATAFILE \"rt_cdvd_test.bin\"\n";
	RT_CHECK(write_file("rt_cdvd_test.toc", toc, sizeof toc - 1));
	const char bad[] = "FILE \"rt_cdvd_missing.bin\" BINARY\n TRACK 01 MODE2/2352\n";
	RT_CHECK(write_file("rt_cdvd_bad.cue", bad, sizeof bad - 1));
	{
		Image img;
		RT_CHECK(img.open("rt_cdvd_test.cue") == OpenError::None);
		RT_CHECK(img.container() == Container::Cue);
		RT_CHECK_EQ(img.lead(), kPregap);
		check_tree(img);
	}
	{
		Image img;
		RT_CHECK(img.open("rt_cdvd_test.toc") == OpenError::None);  // the pregap probe finds it
		RT_CHECK(img.container() == Container::Toc);
		check_tree(img);
	}
	{
		Image img;
		RT_CHECK(img.open("rt_cdvd_test.bin") == OpenError::None);
		check_tree(img);
	}
	Image img;
	RT_CHECK(img.open("rt_cdvd_bad.cue") == OpenError::SheetFileMissing);
	RT_CHECK(img.open("rt_cdvd_nothing.iso") == OpenError::NotFound);
	std::remove("rt_cdvd_test.bin");
	std::remove("rt_cdvd_test.cue");
	std::remove("rt_cdvd_test.toc");
	std::remove("rt_cdvd_bad.cue");
}

RT_TEST(async_read_many_sectors) {
	Image img;
	RT_CHECK(img.open_memory(share(make_iso(sample_tree()))) == OpenError::None);
	Mem mem;
	Drive d(mem.sink());
	d.insert(&img);
	RT_CHECK_EQ(d.sceCdInit(k::InitInit), 1);
	RT_CHECK_EQ(d.sceCdMmode(k::MmodeCd), 1);
	RT_CHECK_EQ(d.sceCdMmode(7), 0);
	RT_CHECK_EQ(d.sceCdDiskReady(1), k::Complete);
	RT_CHECK_EQ(d.sceCdGetDiskType(), k::DiskPs2Cd);
	int calls = 0;
	d.sceCdCallback([&](int r) { calls += r == k::FuncRead; });
	CdlFile f;
	RT_CHECK_EQ(d.sceCdSearchFile(&f, "\\DATA\\BIG.BIN;1"), 1);
	const uint32_t n = (f.size + kSector - 1) / kSector;
	RT_CHECK_EQ(n, 38);
	d.set_sectors_per_service(5);
	RT_CHECK_EQ(d.sceCdRead(f.lsn, n, 0x1000, ReadMode{}), 1);
	RT_CHECK_EQ(d.sceCdStatus(), k::StatRead);
	RT_CHECK_EQ(d.sceCdRead(f.lsn, 1, 0x200000, ReadMode{}), 0);  // busy
	RT_CHECK_EQ(d.sceCdDiskReady(1), k::NotReady);
	int steps = 0;
	while (d.sceCdSync(1) == 1) {
		d.service();
		++steps;
	}
	RT_CHECK_EQ(steps, 8);  // ceil(38 / 5)
	RT_CHECK_EQ(calls, 1);
	RT_CHECK_EQ(d.sceCdGetError(), k::ErNo);
	RT_CHECK_EQ(d.sceCdStatus(), k::StatPause);
	const Bytes big = pattern(kBigSize, 2);
	RT_CHECK(std::memcmp(mem.ram.data() + 0x1000, big.data(), big.size()) == 0);

	// Blocking sync drains a second read at once; SyncS behaves the same.
	RT_CHECK_EQ(d.sceCdRead(f.lsn + 10, 4, 0x300000, ReadMode{}), 1);
	RT_CHECK_EQ(d.sceCdSync(0), 0);
	RT_CHECK(!d.busy());
	RT_CHECK(std::memcmp(mem.ram.data() + 0x300000, big.data() + 10 * kSector, 4 * kSector) == 0);
	RT_CHECK_EQ(d.sceCdRead(f.lsn, 1, 0x310000, ReadMode{}), 1);
	RT_CHECK_EQ(d.sceCdSyncS(0), 0);
	RT_CHECK_EQ(calls, 3);
	RT_CHECK_EQ(d.sceCdSyncS(1), 0);
}

RT_TEST(read_errors) {
	Image img;
	RT_CHECK(img.open_memory(share(make_iso(sample_tree()))) == OpenError::None);
	Mem mem;
	Drive d(mem.sink());
	d.insert(&img);
	d.sceCdInit(k::InitInit);
	// Past the end of the media.
	RT_CHECK_EQ(d.sceCdRead(img.sector_count() - 2, 4, 0, ReadMode{}), 1);
	d.sceCdSync(0);
	RT_CHECK_EQ(d.sceCdGetError(), k::ErEom);
	// The memory sink refuses.
	mem.fail = true;
	RT_CHECK_EQ(d.sceCdRead(16, 1, 0, ReadMode{}), 1);
	d.sceCdSync(0);
	RT_CHECK_EQ(d.sceCdGetError(), k::ErRead);
	mem.fail = false;
	// Raw patterns need a raw image; bad patterns are parameter errors.
	ReadMode m;
	m.datapattern = k::Pattern2340;
	RT_CHECK_EQ(d.sceCdRead(16, 1, 0, m), 0);
	RT_CHECK_EQ(d.sceCdGetError(), k::ErPrm);
	m.datapattern = 9;
	RT_CHECK_EQ(d.sceCdRead(16, 1, 0, m), 0);
	RT_CHECK_EQ(d.sceCdGetError(), k::ErPrm);
	// A good read clears the error.
	RT_CHECK_EQ(d.sceCdRead(16, 1, 0, ReadMode{}), 1);
	d.sceCdSync(0);
	RT_CHECK_EQ(d.sceCdGetError(), k::ErNo);
	RT_CHECK(std::memcmp(mem.ram.data() + 1, "CD001", 5) == 0);
}

RT_TEST(raw_patterns) {
	Image img;
	RT_CHECK(img.open_memory(share(to_raw(make_iso(sample_tree()), 2))) == OpenError::None);
	Mem mem;
	Drive d(mem.sink());
	d.insert(&img);
	ReadMode m;
	m.datapattern = k::Pattern2340;
	RT_CHECK_EQ(d.sceCdRead(16, 2, 0, m), 1);
	d.sceCdSync(0);
	RT_CHECK_EQ(d.sceCdGetError(), k::ErNo);
	RT_CHECK_EQ(mem.ram[3], 2);
	RT_CHECK(std::memcmp(mem.ram.data() + 12 + 1, "CD001", 5) == 0);
	RT_CHECK_EQ(mem.ram[2340 + 2], bcd(17));  // the second sector follows at +2340
	m.datapattern = k::Pattern2328;
	RT_CHECK_EQ(d.sceCdRead(16, 1, 0x10000, m), 1);
	d.sceCdSync(0);
	RT_CHECK(std::memcmp(mem.ram.data() + 0x10000 + 1, "CD001", 5) == 0);
}

RT_TEST(tray_and_no_disc) {
	Mem mem;
	Drive d(mem.sink());
	RT_CHECK_EQ(d.sceCdInit(k::InitInit), 1);
	RT_CHECK_EQ(d.sceCdStatus(), k::StatStop);
	RT_CHECK_EQ(d.sceCdDiskReady(1), k::NotReady);
	RT_CHECK_EQ(d.sceCdDiskReady(0), k::NotReady);
	RT_CHECK_EQ(d.sceCdGetDiskType(), k::DiskNoDisc);
	CdlFile f;
	RT_CHECK_EQ(d.sceCdSearchFile(&f, "\\SYSTEM.TXT;1"), 0);
	RT_CHECK_EQ(d.sceCdGetError(), k::ErNoDisc);

	Image img;
	RT_CHECK(img.open_memory(share(make_iso(sample_tree()))) == OpenError::None);
	d.insert(&img);
	uint32_t chk = 9;
	RT_CHECK_EQ(d.sceCdTrayReq(k::TrayCheck, &chk), 1);
	RT_CHECK_EQ(chk, 0);
	d.set_sectors_per_service(1);
	RT_CHECK_EQ(d.sceCdRead(18, 4, 0, ReadMode{}), 1);
	d.service();
	RT_CHECK_EQ(d.sceCdTrayReq(k::TrayOpen, nullptr), 1);  // aborts the read
	RT_CHECK(!d.busy());
	RT_CHECK_EQ(d.sceCdGetError(), k::ErTrmOpn);
	RT_CHECK_EQ(d.sceCdStatus(), k::StatShellOpen);
	RT_CHECK_EQ(d.sceCdDiskReady(1), k::NotReady);
	RT_CHECK_EQ(d.sceCdSearchFile(&f, "\\SYSTEM.TXT;1"), 0);
	RT_CHECK_EQ(d.sceCdTrayReq(k::TrayClose, nullptr), 1);
	RT_CHECK_EQ(d.sceCdTrayReq(k::TrayCheck, &chk), 1);
	RT_CHECK_EQ(chk, 1);
	RT_CHECK_EQ(d.sceCdTrayReq(k::TrayCheck, &chk), 1);
	RT_CHECK_EQ(chk, 0);
	RT_CHECK_EQ(d.sceCdTrayReq(5, nullptr), 0);
	RT_CHECK_EQ(d.sceCdDiskReady(0), k::Complete);
	RT_CHECK_EQ(d.sceCdSearchFile(&f, "\\SYSTEM.TXT;1"), 1);
	RT_CHECK_EQ(d.sceCdInit(k::InitExit), 1);
}

int main(int argc, char **argv) { return rt_test::run_all(argc, argv); }
