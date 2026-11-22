// SPDX-License-Identifier: GPL-3.0-or-later
//
// Local translation (src/build/): the ISO 9660 reader on a disc image we write here (2048-
// and 2352-byte sectors), SYSTEM.CNF, the disc checks and their messages, the recipe format and
// games/ttt/module's recipe, the source identity (tools/module_id.py's), and build_module end to
// end on a program of our own assembler with one VU1 micro image in an MPG packet: translated,
// compiled with clang, linked without the C runtime, each module beside its .id.
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "analyze/sha256.h"
#include "build/iso9660.h"
#include "build/modbuild.h"
#include "build/proc.h"
#include "support/mips_asm.h"
#include "support/pipeline.h"
#include "support/test.h"

namespace fs = std::filesystem;
using namespace mipsasm;

namespace {

void put32(std::vector<uint8_t> &b, size_t at, uint32_t v) {
	for (int i = 0; i < 4; ++i) b[at + size_t(i)] = uint8_t(v >> (8 * i));
}
// Both-endian 32-bit field of ISO 9660.
void put_both(std::vector<uint8_t> &b, size_t at, uint32_t v) {
	put32(b, at, v);
	for (int i = 0; i < 4; ++i) b[at + 4 + size_t(i)] = uint8_t(v >> (24 - 8 * i));
}
size_t dir_rec(std::vector<uint8_t> &b, size_t at, const std::string &name, uint32_t lsn, uint32_t size, bool dir) {
	const size_t len = (33 + name.size() + 1) & ~size_t(1);
	b[at] = uint8_t(len);
	put_both(b, at + 2, lsn);
	put_both(b, at + 10, size);
	b[at + 25] = dir ? 2 : 0;
	b[at + 32] = uint8_t(name.size());
	std::memcpy(b.data() + at + 33, name.data(), name.size());
	return at + len;
}

// A 2048-byte-sector image: the PVD at 16, the root at 18, SYSTEM.CNF at 19, the ELF from 20.
std::vector<uint8_t> make_iso(const std::string &cnf, const std::string &elf_name, const std::vector<uint8_t> &elf) {
	const uint32_t elf_secs = uint32_t((elf.size() + 2047) / 2048);
	std::vector<uint8_t> img(size_t(20 + elf_secs) * 2048, 0);
	uint8_t *pvd = img.data() + 16 * 2048;
	pvd[0] = 1;
	std::memcpy(pvd + 1, "CD001", 5);
	std::vector<uint8_t> root(34, 0);
	dir_rec(root, 0, std::string(1, '\0'), 18, 2048, true);
	std::memcpy(pvd + 156, root.data(), 34);
	std::vector<uint8_t> sec(2048, 0);
	size_t at = dir_rec(sec, 0, std::string(1, '\0'), 18, 2048, true);
	at = dir_rec(sec, at, std::string(1, '\1'), 18, 2048, true);
	at = dir_rec(sec, at, elf_name, 20, uint32_t(elf.size()), false);
	dir_rec(sec, at, "SYSTEM.CNF;1", 19, uint32_t(cnf.size()), false);
	std::memcpy(img.data() + 18 * 2048, sec.data(), 2048);
	std::memcpy(img.data() + 19 * 2048, cnf.data(), cnf.size());
	std::memcpy(img.data() + 20 * 2048, elf.data(), elf.size());
	return img;
}

// The same image as raw 2352-byte Mode 2 Form 1 sectors (24 bytes before the user data).
std::vector<uint8_t> to_raw2352(const std::vector<uint8_t> &iso) {
	std::vector<uint8_t> raw(iso.size() / 2048 * 2352, 0);
	for (size_t s = 0; s < iso.size() / 2048; ++s) std::memcpy(raw.data() + s * 2352 + 24, iso.data() + s * 2048, 2048);
	return raw;
}

// Our program, and a data segment with one VIF MPG packet: two VU1 pairs at micro address 0
// (NOP with the E bit, then the delay slot's NOP).
std::vector<uint8_t> program(uint32_t *mpg_off) {
	Asm a;
	a.addiu(s0, zero, 1);
	a.jr(ra);
	a.nop();
	std::vector<uint32_t> data = {0x4a020000u, 0x8000033cu, 0x400002ffu, 0x8000033cu, 0x000002ffu};
	std::vector<uint8_t> db;
	for (uint32_t w : data)
		for (int i = 0; i < 4; ++i) db.push_back(uint8_t(w >> (8 * i)));
	std::vector<uint8_t> elf = make_elf(0x00100000u, {ElfSeg{0x00100000u, to_bytes(a.finish())}, ElfSeg{0x00200000u, db}});
	for (size_t i = 0; i + 20 <= elf.size(); i += 4)
		if (std::memcmp(elf.data() + i, db.data(), db.size()) == 0) *mpg_off = uint32_t(i);
	return elf;
}

std::string write_file(const fs::path &p, const std::string &t) {
	fs::create_directories(p.parent_path());
	rc::build::write_whole(p.string(), t.data(), t.size());
	return p.string();
}

}  // namespace

RC_TEST(build, iso_and_disc_checks) {
	uint32_t mpg = 0;
	const std::vector<uint8_t> elf = program(&mpg);
	const auto h = rc::sha256(elf.data(), elf.size());
	const fs::path w = fs::path(RC_TEST_WORK) / "build-iso";
	fs::remove_all(w);
	write_file(w / "recipe" / "recipe.txt",
	           "recipe 1\nname tst\ndisc SCPS-56002 1.01 Korea\nelf SCPS_560.02;1 " + rc::hex(h.data(), h.size()) + "\n");
	rc::build::Recipe r;
	std::string err;
	CHECK_MSG(rc::build::load_recipe((w / "recipe").string(), r, err), err);
	const std::string cnf = "BOOT2 = cdrom0:\\SCPS_560.02;1\r\nVER = 1.01\r\nVMODE = NTSC\r\n";
	const std::vector<uint8_t> iso = make_iso(cnf, "SCPS_560.02;1", elf);
	const std::string ok = (w / "ok.iso").string();
	rc::build::write_whole(ok, iso.data(), iso.size());
	const std::vector<uint8_t> raw = to_raw2352(iso);
	const std::string okraw = (w / "ok.bin").string();
	rc::build::write_whole(okraw, raw.data(), raw.size());
	for (const std::string &p : {ok, okraw}) {
		std::vector<uint8_t> got;
		CHECK_MSG(rc::build::read_disc_elf(p, r, got, err), err);
		CHECK(got == elf);
		rc::build::IsoImage im;
		CHECK(im.open(p, err));
		CHECK_EQ(im.sector_size(), p == ok ? 2048u : 2352u);
		std::vector<uint8_t> c;
		CHECK(im.read_file("\\system.cnf", c, err));  // any case, no version
		CHECK(!im.read_file("NOPE.TXT", c, err));
	}
	// Another disc, another version, a modified ELF, not an image at all.
	const std::vector<uint8_t> us = make_iso("BOOT2 = cdrom0:\\SLUS_200.01;1\nVER = 2.00\n", "SLUS_200.01;1", elf);
	rc::build::write_whole((w / "us.iso").string(), us.data(), us.size());
	std::vector<uint8_t> got;
	CHECK(!rc::build::read_disc_elf((w / "us.iso").string(), r, got, err));
	CHECK_MSG(err.find("SLUS-20001 version 2.00") != std::string::npos && err.find("SCPS-56002 1.01 (Korea)") != std::string::npos, err);
	const std::vector<uint8_t> v100 = make_iso("BOOT2 = cdrom0:\\SCPS_560.02;1\nVER = 1.00\n", "SCPS_560.02;1", elf);
	rc::build::write_whole((w / "v100.iso").string(), v100.data(), v100.size());
	CHECK(!rc::build::read_disc_elf((w / "v100.iso").string(), r, got, err));
	CHECK_MSG(err.find("version 1.00") != std::string::npos, err);
	std::vector<uint8_t> elf2 = elf;
	elf2.back() ^= 1;
	const std::vector<uint8_t> mod = make_iso(cnf, "SCPS_560.02;1", elf2);
	rc::build::write_whole((w / "mod.iso").string(), mod.data(), mod.size());
	CHECK(!rc::build::read_disc_elf((w / "mod.iso").string(), r, got, err));
	CHECK_MSG(err.find("modified") != std::string::npos, err);
	write_file(w / "text.iso", "not a disc");
	CHECK(!rc::build::read_disc_elf((w / "text.iso").string(), r, got, err));
	CHECK_MSG(err.find("not a PS2 disc image") != std::string::npos, err);

	std::string boot, ver;
	CHECK(rc::build::parse_system_cnf(std::vector<uint8_t>(cnf.begin(), cnf.end()), boot, ver));
	CHECK_EQ(boot, std::string("SCPS_560.02;1"));
	CHECK_EQ(ver, std::string("1.01"));
	CHECK_EQ(rc::build::serial_of("SCPS_560.02;1"), std::string("SCPS-56002"));
	CHECK_EQ(rc::build::serial_of("cdrom0:\\SLUS_200.01;1"), std::string("SLUS-20001"));
}

RC_TEST(build, identity_and_ttt_recipe) {
	const std::string x = "xx", y = "yy";
	// python3 tools/module_id.py over a.c = "xx", b.c = "yy"
	CHECK_EQ(rc::build::source_identity({{"b.c", &y}, {"a.c", &x}}), std::string("07663d9e0e77661d"));
	rc::build::Recipe r;
	std::string err;
	const std::string dir = (fs::path(RC_SOURCE_DIR).parent_path() / "games" / "ttt" / "module").string();
	CHECK_MSG(rc::build::load_recipe(dir, r, err), err);
	CHECK_EQ(r.serial, std::string("SCPS-56002"));
	CHECK_EQ(r.version, std::string("1.01"));
	CHECK_EQ(r.entries.size(), size_t(4784));
	CHECK_EQ(r.overrides.size(), size_t(41));
	CHECK_EQ(r.vu1.size(), size_t(1));
	CHECK_EQ(r.vu1[0].mpg.size(), size_t(16));
	CHECK_EQ(r.vu1[0].pcs.size(), size_t(10));
	CHECK_EQ(r.vu0.size(), size_t(2));
	CHECK(r.vu0_legacy_vi_compare && !r.vu1_legacy_vi_compare);
	CHECK_EQ(r.expect.size(), size_t(3));
	CHECK_EQ(r.expect["module"], std::string("9b55b314d816f7e6"));
}

RC_TEST(build, module_end_to_end) {
	uint32_t mpg = 0;
	const std::vector<uint8_t> elf = program(&mpg);
	CHECK(mpg != 0);
	const auto h = rc::sha256(elf.data(), elf.size());
	const fs::path w = fs::path(RC_TEST_WORK) / "build-e2e";
	fs::remove_all(w);
	char line[160];
	std::snprintf(line, sizeof line, "vu1-image a 0x%x\nvu1-entries a 0x0\n", mpg);
	write_file(w / "recipe" / "recipe.txt", "recipe 1\nname tst\ndisc SCPS-56002 1.01\nelf SCPS_560.02;1 " +
	                                           rc::hex(h.data(), h.size()) + "\n" + line);
	const std::vector<uint8_t> iso = make_iso("BOOT2 = cdrom0:\\SCPS_560.02;1\nVER = 1.01\n", "SCPS_560.02;1", elf);
	rc::build::write_whole((w / "disc.iso").string(), iso.data(), iso.size());
	rc::build::Options o;
	o.iso = (w / "disc.iso").string();
	o.recipe_dir = (w / "recipe").string();
	o.out_dir = (w / "out").string();
	o.cc = RC_MODULE_CC;
	o.jobs = 2;
	o.fixture_output = true;
	o.keep_work = true;
	rc::build::Result res;
	std::string err;
	double last = -1;
	bool monotonic = true;
	const bool ok = rc::build::build_module(
	    o,
	    [&](double f, const std::string &) {
		    if (f < last) monotonic = false;
		    last = f;
	    },
	    res, err);
	CHECK_MSG(ok, err);
	CHECK(monotonic && last == 1.0);
	CHECK(fs::is_regular_file(res.module) && fs::is_regular_file(res.vu1) && res.vu0.empty());
	// Each .id is the identity of the C it was compiled from (tools/module_id.py).
	std::vector<std::string> texts;
	std::vector<std::pair<std::string, const std::string *>> src;
	for (const auto &e : fs::directory_iterator(w / "out" / "build-tmp" / "gen"))
		if (e.path().extension() == ".c") texts.push_back(rcpipe::read_text(e.path().string()));
	size_t i = 0;
	for (const auto &e : fs::directory_iterator(w / "out" / "build-tmp" / "gen"))
		if (e.path().extension() == ".c") src.push_back({e.path().filename().string(), &texts[i++]});
	CHECK_EQ(rcpipe::read_text(res.module + ".id"), rc::build::source_identity(src) + "\n");
	CHECK_EQ(rcpipe::read_text(res.vu1 + ".id"), res.vu1_id + "\n");
	const std::string vu1c = rcpipe::read_text((w / "out" / "build-tmp" / "vu1.c").string());
	CHECK(vu1c.find("rc_vu1_table") != std::string::npos);
	CHECK_EQ(rc::build::source_identity({{"vu1.c", &vu1c}}), res.vu1_id);
	// helpers.id names the headers and flags the modules were compiled with, as the setup
	// computes it from the program's own headers.
	CHECK(!res.helpers_id.empty());
	CHECK_EQ(res.helpers_id, rc::build::helpers_identity(rc::build::find_headers()));
	CHECK_EQ(rcpipe::read_text((w / "out" / "helpers.id").string()), res.helpers_id + "\n");
	CHECK(rc::build::helpers_identity((w / "out").string()).empty());  // no rc_abi.h there
	// A recipe whose identity differs is refused before anything is compiled.
	write_file(w / "recipe" / "recipe.txt", rcpipe::read_text((w / "recipe" / "recipe.txt").string()) +
	                                            "expect-id module 0000000000000000\n");
	CHECK(!rc::build::build_module(o, nullptr, res, err));
	CHECK_MSG(err.find("differs") != std::string::npos, err);
	// Outside the fixture exception, the work tree is refused (H1b).
	o.fixture_output = false;
	o.check_ids = false;
	CHECK(!rc::build::build_module(o, nullptr, res, err));
	CHECK_MSG(err.find("work tree") != std::string::npos, err);
}
