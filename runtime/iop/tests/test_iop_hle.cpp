// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_iop_hle tests: an EE stand-in through rt_sif's EE API (EeSifCmd bind/call over the DMAC)
// against the fake IOP. Synthetic data only: a tiny ISO 9660 image built here from made-up
// names and pattern bytes, made-up module names, a card in a fresh temporary folder.
#include "rt_iop/iop_hle.h"
#include "rt_os/os.h"
#include "rt_test.h"

#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>


using namespace rt::sif;
using namespace rt::iop;
namespace fs = std::filesystem;

namespace {

constexpr uint32_t kWork = 0x00100000u;
constexpr uint32_t kRecv = 0x00101000u;
constexpr uint32_t kSend = 0x00102000u;
constexpr uint32_t kAns = 0x00103000u;
constexpr uint32_t kPkt = 0x00104000u;
constexpr uint32_t kData = 0x00200000u; // sceCdRead destination
constexpr uint32_t kCdl = 0x00105000u;  // sceCdlFILE
constexpr uint32_t kPadBuf = 0x00106000u;
constexpr uint32_t kTable = 0x00107000u;

using Bytes = std::vector<uint8_t>;

void put32(uint8_t *p, uint32_t v) {
	for (int i = 0; i < 4; ++i) p[i] = static_cast<uint8_t>(v >> (8 * i));
}
void put32be(uint8_t *p, uint32_t v) {
	for (int i = 0; i < 4; ++i) p[3 - i] = static_cast<uint8_t>(v >> (8 * i));
}
// One ISO 9660 directory record; returns its length.
uint32_t rec(uint8_t *p, const std::string &name, uint32_t lsn, uint32_t size, bool dir) {
	const uint32_t l = static_cast<uint32_t>(33 + name.size() + (name.size() % 2 == 0 ? 1 : 0));
	p[0] = static_cast<uint8_t>(l);
	put32(p + 2, lsn);
	put32be(p + 6, lsn);
	put32(p + 10, size);
	put32be(p + 14, size);
	p[25] = dir ? 2 : 0;
	p[28] = 1;
	p[31] = 1;
	p[32] = static_cast<uint8_t>(name.size());
	std::memcpy(p + 33, name.data(), name.size());
	return l;
}
uint8_t pat(uint32_t i, uint32_t seed) { return static_cast<uint8_t>((i * 7u + seed * 13u) ^ (i >> 8)); }

// LSN 16 PVD, 18 root, 19 DATA, 20-22 README.TXT (5000 bytes), 23 DATA/FILE.BIN (100 bytes).
constexpr uint32_t kReadmeSize = 5000, kFileSize = 100;
Bytes make_iso() {
	Bytes img(24 * 2048, 0);
	uint8_t *pvd = img.data() + 16 * 2048;
	pvd[0] = 1;
	std::memcpy(pvd + 1, "CD001", 5);
	pvd[6] = 1;
	put32(pvd + 80, 24);
	put32be(pvd + 84, 24);
	pvd[128] = 0x00;
	pvd[129] = 0x08;
	pvd[130] = 0x08;
	pvd[131] = 0x00;
	rec(pvd + 156, std::string(1, '\0'), 18, 2048, true);
	uint8_t *root = img.data() + 18 * 2048;
	uint32_t o = rec(root, std::string(1, '\0'), 18, 2048, true);
	o += rec(root + o, std::string(1, '\1'), 18, 2048, true);
	o += rec(root + o, "DATA", 19, 2048, true);
	rec(root + o, "README.TXT;1", 20, kReadmeSize, false);
	uint8_t *data = img.data() + 19 * 2048;
	o = rec(data, std::string(1, '\0'), 19, 2048, true);
	o += rec(data + o, std::string(1, '\1'), 18, 2048, true);
	rec(data + o, "FILE.BIN;1", 23, kFileSize, false);
	for (uint32_t i = 0; i < kReadmeSize; ++i) img[20 * 2048 + i] = pat(i, 1);
	for (uint32_t i = 0; i < kFileSize; ++i) img[23 * 2048 + i] = pat(i, 2);
	return img;
}

struct TempCard {
	fs::path root;
	TempCard() {
		const std::string made = rt::os::make_temp_dir("rt_iop_hle_");
		if (!made.empty()) root = made;
	}
	~TempCard() {
		std::error_code ec;
		if (!root.empty()) fs::remove_all(root, ec);
	}
};

struct Env {
	RtMem *mem = rt_mem_create();
	RtDmac *dmac = rt_dmac_create(mem);
	Transport t{mem, dmac};
	IopSifCmd iop{t};
	EeSifCmd ee{t, mem, dmac, kWork, kRecv};
	rt::cdvd::Image img;
	rt::cdvd::Drive drive{[this](uint32_t a, std::span<const uint8_t> b) {
		for (size_t i = 0; i < b.size(); ++i) rt_mem_write(mem, a + uint32_t(i), 1, b[i]);
		return true;
	}};
	rt::pad::Pad pad;
	rt::mc::Mc mc;
	IopHle hle{t, iop, mem, &drive, &pad, &mc};

	static void end(void *u, int ch) { static_cast<Env *>(u)->t.dmac_channel_end(ch); }

	Env() {
		RT_CHECK(rt_dmac_attach(dmac) == 0);
		RT_CHECK(t.attach() == 0);
		const RtDmacHooks hooks = {nullptr, &Env::end, this};
		rt_dmac_set_hooks(dmac, &hooks);
		rt_dmac_write32(dmac, RT_DMAC_D_CTRL, RT_DMAC_CTRL_DMAE);
		ee.set_wait_hook([this] { iop.run(); });
		RT_CHECK(img.open_memory(std::make_shared<const Bytes>(make_iso())) == rt::cdvd::OpenError::None);
		drive.insert(&img);
		hle.boot();
		RT_CHECK(ee.init_rpc() == 0);
		iop.run();
	}
	~Env() {
		rt_dmac_set_hooks(dmac, nullptr);
		rt_dmac_destroy(dmac);
		rt_mem_destroy(mem);
	}
	Env(const Env &) = delete;
	Env &operator=(const Env &) = delete;

	uint32_t get(uint32_t a) { return static_cast<uint32_t>(rt_mem_read(mem, a, 4)); }
	void put(uint32_t a, const std::vector<uint32_t> &w) {
		for (size_t i = 0; i < w.size(); ++i) rt_mem_write(mem, a + 4 * uint32_t(i), 4, w[i]);
	}
	void put_str(uint32_t a, const std::string &s) {
		for (size_t i = 0; i <= s.size(); ++i) rt_mem_write(mem, a + uint32_t(i), 1, i < s.size() ? uint8_t(s[i]) : 0u);
	}
	void zero(uint32_t a, uint32_t n) {
		for (uint32_t i = 0; i < n; i += 4) rt_mem_write(mem, a + i, 4, 0);
	}
	RpcClient bind(uint32_t sid) {
		RpcClient c;
		RT_CHECK(ee.bind_rpc(c, sid, 0) == 0);
		RT_CHECK_EQ(c.server, sid);
		return c;
	}
	// A blocking call; returns answer word i via get(kAns + 4 * i).
	void call(RpcClient &c, uint32_t fno, uint32_t ssize, uint32_t rsize = 32) {
		zero(kAns, 64);
		RT_CHECK(ee.call_rpc(c, fno, 0, kSend, ssize, kAns, rsize) == 0);
	}
};

} // namespace

RT_TEST(module_base) {
	RT_CHECK(IopHle::module_base("rom0:SIO2MAN") == "SIO2MAN");
	RT_CHECK(IopHle::module_base("cdrom0:\\MODULES\\padman.irx;1") == "PADMAN");
	RT_CHECK(IopHle::module_base("host0:/a/b/Libsd.IRX") == "LIBSD");
}

RT_TEST(bind_every_server) {
	Env e;
	for (uint32_t sid : {kSidCdInit, kSidCdS, kSidCdN, kSidCdSearch, kSidCdDiskReady, kSidLoadFile, kSidPad, kSidPadExt,
	                     kSidMc}) {
		RpcClient c = e.bind(sid);
		RT_CHECK(c.buff != 0);
	}
	RpcClient none;
	RT_CHECK(e.ee.bind_rpc(none, 0x80001234u, 0) == 0);
	RT_CHECK_EQ(none.server, 0u); // not registered
}

RT_TEST(cdvd_read_file) {
	Env e;
	RpcClient init = e.bind(kSidCdInit), s = e.bind(kSidCdS), n = e.bind(kSidCdN), sf = e.bind(kSidCdSearch),
	          dr = e.bind(kSidCdDiskReady);
	e.put(kSend, {0}); // SCECdINIT
	e.call(init, cdfn::kInit, 16);
	RT_CHECK_EQ(e.get(kAns), 1u);
	e.put(kSend, {2}); // DVD
	e.call(s, cdfn::kMmode, 16);
	RT_CHECK_EQ(e.get(kAns), 1u);
	e.put(kSend, {0});
	e.call(dr, cdfn::kDiskReady, 16);
	RT_CHECK_EQ(e.get(kAns), uint32_t(rt::cdvd::k::Complete));
	e.call(s, cdfn::kGetDiskType, 16);
	RT_CHECK_EQ(e.get(kAns), uint32_t(rt::cdvd::k::DiskPs2Cd));

	// sceCdSearchFile, 0x128-byte layout: the sceCdlFILE's EE address at 0x20, path at 0x24.
	e.zero(kSend, 0x130);
	e.zero(kCdl, 32);
	e.put(kSend + 0x20, {kCdl});
	e.put_str(kSend + 0x24, "\\DATA\\FILE.BIN;1");
	e.call(sf, cdfn::kSearchFile, 0x128, 16);
	RT_CHECK_EQ(e.get(kAns), 1u);
	RT_CHECK_EQ(e.get(kCdl + 0), 23u);
	RT_CHECK_EQ(e.get(kCdl + 4), kFileSize);
	// The 0x124 layout: path at 0x20, no EE copy; a missing file answers 0.
	e.zero(kSend, 0x130);
	e.put_str(kSend + 0x20, "\\README.TXT;1");
	e.call(sf, cdfn::kSearchFile, 0x124, 16);
	RT_CHECK_EQ(e.get(kAns), 1u);
	e.zero(kSend, 0x130);
	e.put_str(kSend + 0x24, "\\NOPE.BIN;1");
	e.call(sf, cdfn::kSearchFile, 0x128, 16);
	RT_CHECK_EQ(e.get(kAns), 0u);

	// sceCdRead of README.TXT's three sectors, NOWAIT: busy until the IOP runs (sceCdSync(1)
	// is the EE's check of the call), then the bytes are in EE memory.
	e.put(kSend, {20, 3, kData, 0});
	bool ended = false;
	RT_CHECK(e.ee.call_rpc(n, cdfn::kRead, kRpcNowait, kSend, 16, kAns, 16, [&](uint32_t) { ended = true; }) == 0);
	RT_CHECK_EQ(e.ee.check_stat_rpc(n), 1);
	e.iop.run();
	RT_CHECK_EQ(e.ee.check_stat_rpc(n), 0);
	RT_CHECK(ended);
	RT_CHECK_EQ(e.get(kAns + 4), 1u); // the drive took the read
	bool same = true;
	for (uint32_t i = 0; i < kReadmeSize; ++i)
		if (rt_mem_read(e.mem, kData + i, 1) != pat(i, 1)) same = false;
	RT_CHECK(same);
	e.call(s, cdfn::kStatus, 16);
	RT_CHECK_EQ(e.get(kAns), uint32_t(rt::cdvd::k::StatPause));
	e.call(s, cdfn::kGetError, 16);
	RT_CHECK_EQ(e.get(kAns), 0u);
	// A bad data pattern: the drive refuses, GetError says 0x23.
	e.put(kSend, {20, 1, kData, 7u << 16});
	e.call(n, cdfn::kRead, 16);
	RT_CHECK_EQ(e.get(kAns + 4), 0u);
	e.call(s, cdfn::kGetError, 16);
	RT_CHECK_EQ(e.get(kAns), uint32_t(rt::cdvd::k::ErPrm));
}

RT_TEST(loadfile_names) {
	Env e;
	RpcClient lf = e.bind(kSidLoadFile);
	auto load = [&](const std::string &name) {
		e.zero(kSend, 0x200);
		e.put(kSend, {0});
		e.put_str(kSend + 8, name);
		e.call(lf, lffn::kLoadModule, 0x200, 16);
		return static_cast<int32_t>(e.get(kAns));
	};
	RT_CHECK_EQ(load("rom0:SIO2MAN"), 1);
	RT_CHECK_EQ(load("rom0:PADMAN"), 2);
	RT_CHECK_EQ(uint32_t(load("cdrom0:\\M\\UNKNOWN.IRX;1")), uint32_t(kErrNoFile));
	e.hle.accept_module("MYMOD");
	RT_CHECK_EQ(load("cdrom0:\\M\\MYMOD.IRX;1"), 3);
	e.put(kSend, {0x00080000u, 0});
	e.call(lf, lffn::kLoadModuleBuffer, 16, 16);
	RT_CHECK_EQ(e.get(kAns), 4u);
	RT_CHECK_EQ(e.hle.loaded_modules().size(), 4u);
	if (e.hle.loaded_modules().size() == 4) {
		RT_CHECK(e.hle.loaded_modules()[0] == "rom0:SIO2MAN");
		RT_CHECK(e.hle.loaded_modules()[2] == "cdrom0:\\M\\MYMOD.IRX;1");
		RT_CHECK(e.hle.loaded_modules()[3] == "iop:0x080000");
	}
	e.zero(kSend, 0x200);
	e.put_str(kSend + 8, "PADMAN");
	e.call(lf, lffn::kSearchModule, 0x200, 16);
	RT_CHECK_EQ(e.get(kAns), 2u);
}

RT_TEST(pad_open_dma) {
	Env e;
	RpcClient p = e.bind(kSidPad);
	e.call(p, padfn::kInit, 16);
	RT_CHECK_EQ(e.get(kAns + 12), 1u);
	e.put(kSend, {padfn::kOpen, 0, 0, 0, kPadBuf, 0, 0, 0});
	e.call(p, padfn::kOpen, 32);
	RT_CHECK_EQ(e.get(kAns + 12), 1u);
	rt::pad::HostInput in;
	in.buttons = rt::pad::kCross;
	e.pad.SetInput(0, in);
	e.pad.Vsync();
	// The game reads its DMA buffer: state STABLE, digital mode, cross pressed (active low).
	RT_CHECK_EQ(rt_mem_read(e.mem, kPadBuf + rt::pad::dma::kState, 1), uint32_t(rt::pad::kStateStable));
	RT_CHECK_EQ(rt_mem_read(e.mem, kPadBuf + 1, 1), uint32_t(rt::pad::kModeDigital));
	const uint32_t raw = uint32_t(rt_mem_read(e.mem, kPadBuf + 2, 1) | (rt_mem_read(e.mem, kPadBuf + 3, 1) << 8));
	RT_CHECK_EQ(~raw & 0xFFFFu, uint32_t(rt::pad::kCross));
	// Analog mode through SetMainMode, then close.
	e.put(kSend, {padfn::kSetMainMode, 0, 0, 1, 3});
	e.call(p, padfn::kSetMainMode, 32);
	RT_CHECK_EQ(e.get(kAns + 12), 1u);
	e.pad.Vsync();
	e.pad.Vsync();
	RT_CHECK_EQ(rt_mem_read(e.mem, kPadBuf + 1, 1), uint32_t(rt::pad::kModeAnalog));
	e.put(kSend, {padfn::kClose, 0, 0});
	e.call(p, padfn::kClose, 16);
	RT_CHECK_EQ(e.get(kAns + 12), 1u);
	// A buffer that crosses a 4 KiB page is fine (main RAM is one block); one outside RAM is not.
	e.put(kSend, {padfn::kOpen, 1, 0, 0, kPadBuf + 0xFC0u});
	e.call(p, padfn::kOpen, 32);
	RT_CHECK_EQ(e.get(kAns + 12), 1u);
	e.put(kSend, {padfn::kOpen, 0, 1, 0, 0x01FFFFC0u});
	e.call(p, padfn::kOpen, 32);
	RT_CHECK_EQ(e.get(kAns + 12), 0u);
}

RT_TEST(mc_list_directory) {
	TempCard card;
	RT_CHECK(!card.root.empty());
	fs::create_directories(card.root / "BXSAVE-1");
	fs::create_directories(card.root / "BXSAVE-2");
	{ std::ofstream(card.root / "BXSAVE-1" / "DATA.BIN") << "synthetic save bytes"; }
	Env e;
	e.mc.SetCardDir(0, card.root.string());
	e.mc.Init();
	RpcClient m = e.bind(kSidMc);
	auto cmd = [&](uint32_t fno, uint32_t flags, uint32_t maxent, uint32_t table, const std::string &name) {
		e.zero(kSend, mcfn::kCmdSize + 12);
		e.put(kSend, {0, 0, flags, maxent, table});
		e.put_str(kSend + mcfn::kNameOff, name);
		e.call(m, fno, mcfn::kCmdSize, 16);
		return static_cast<int32_t>(e.get(kAns));
	};
	RT_CHECK(cmd(rt::mc::kFuncGetInfo, 0, 0, kTable, "") == rt::mc::kResChangedCard);
	RT_CHECK_EQ(e.get(kTable), 2u); // PS2 card
	RT_CHECK_EQ(cmd(rt::mc::kFuncGetInfo, 0, 0, kTable, ""), 0u);
	e.zero(kTable, 64 * 8);
	RT_CHECK_EQ(cmd(rt::mc::kFuncGetDir, 0, 8, kTable, "/BXSAVE-*"), 2u);
	char nm[32];
	for (uint32_t i = 0; i < 32; ++i) nm[i] = char(rt_mem_read(e.mem, kTable + 32 + i, 1));
	nm[31] = 0;
	RT_CHECK(std::string(nm) == "BXSAVE-1");
	for (uint32_t i = 0; i < 32; ++i) nm[i] = char(rt_mem_read(e.mem, kTable + 64 + 32 + i, 1));
	nm[31] = 0;
	RT_CHECK(std::string(nm) == "BXSAVE-2");
	const int32_t fd = cmd(rt::mc::kFuncOpen, rt::mc::kRdOnly, 0, 0, "/BXSAVE-1/DATA.BIN");
	RT_CHECK(fd >= 0);
	e.zero(kSend, 16);
	e.put(kSend, {uint32_t(fd)});
	e.call(m, rt::mc::kFuncClose, 16, 16);
	RT_CHECK_EQ(e.get(kAns), 0u);
	RT_CHECK(cmd(rt::mc::kFuncOpen, rt::mc::kRdOnly, 0, 0, "/NOPE") == rt::mc::kResNoEntry);
}

RT_TEST(reboot_and_sync) {
	Env e;
	RT_CHECK(ee_sync_iop(e.t)); // booted
	RpcClient lf = e.bind(kSidLoadFile);
	e.zero(kSend, 0x200);
	e.put_str(kSend + 8, "rom0:SIO2MAN");
	e.call(lf, lffn::kLoadModule, 0x200, 16);
	RT_CHECK_EQ(e.hle.loaded_modules().size(), 1u);
	RT_CHECK(ee_reboot_iop(e.ee, e.t, e.mem, kPkt, "cdrom0:\\IOPRP241.IMG;1"));
	RT_CHECK(!ee_sync_iop(e.t)); // until the IOP has handled RESET
	e.iop.run();
	RT_CHECK(ee_sync_iop(e.t));
	RT_CHECK_EQ(e.iop.resets(), 1u);
	RT_CHECK_EQ(e.hle.reboot_images().size(), 1u);
	if (!e.hle.reboot_images().empty()) RT_CHECK(e.hle.reboot_images()[0] == "cdrom0:\\IOPRP241.IMG;1");
	RT_CHECK_EQ(e.hle.loaded_modules().size(), 0u);
	// loadfile now answers the image's SDK version ("IOPRP241" -> "2410").
	e.call(lf, lffn::kInitialize, 16, 16);
	RT_CHECK_EQ(e.get(kAns), 0x30313432u);
	RT_CHECK(e.hle.loadfile_version() == "2410");
	RT_CHECK_EQ(IopHle::version_from_image("cdrom0:\\IRX\\IOPRP23.IMG;1"), 0x30303332u);
	RT_CHECK_EQ(IopHle::version_from_image("rom0:UDNL"), 0u);
	// A bare reset (no image) and a name that does not fit.
	RT_CHECK(ee_reboot_iop(e.ee, e.t, e.mem, kPkt, ""));
	e.iop.run();
	RT_CHECK_EQ(e.hle.reboot_images().size(), 2u);
	if (e.hle.reboot_images().size() == 2) RT_CHECK(e.hle.reboot_images()[1].empty());
	RT_CHECK(!ee_reboot_iop(e.ee, e.t, e.mem, kPkt, std::string(90, 'X')));
	// The servers still answer after the reboot.
	e.call(lf, lffn::kInitialize, 16, 16);
	RT_CHECK_EQ(e.get(kAns), 0x30323032u);
}

// The SCE libmc layout: Init (0xFE) answers the versions the library requires; GetInfo reads
// port/slot at +4/+8 and writes type, free and format into the EE buffer named at +0x1C.
RT_TEST(mc_sce_init_getinfo) {
	TempCard card;
	RT_CHECK(!card.root.empty());
	Env e;
	e.mc.SetCardDir(0, card.root.string());
	e.mc.Init();
	e.hle.set_mc_abi(McAbi::Sce);
	RpcClient m = e.bind(kSidMc);
	e.zero(kSend, 0x30);
	e.call(m, mcfn::kInit, 0x30, 12);
	RT_CHECK_EQ(e.get(kAns), 0u);
	RT_CHECK_EQ(e.get(kAns + 4), uint32_t(mcfn::kSceMcServVersion));
	RT_CHECK_EQ(e.get(kAns + 8), uint32_t(mcfn::kSceMcManVersion));
	e.zero(kTable, 0x100);
	e.put(kSend, {0, 0, 0, 1, 1, 1, 0, kTable});
	e.call(m, rt::mc::kFuncGetInfo, 0x30, 4);
	RT_CHECK(static_cast<int32_t>(e.get(kAns)) == rt::mc::kResChangedCard);
	RT_CHECK_EQ(e.get(kTable), 2u);  // PS2 card
	RT_CHECK(e.get(kTable + 4) > 0u);  // free clusters
	e.call(m, rt::mc::kFuncGetInfo, 0x30, 4);
	RT_CHECK_EQ(e.get(kAns), 0u);
}

// libmtap's five servers (one per call, function 1, 0x80-byte buffers): PortOpen answers 1 in
// word 1, GetConnection 0 (no multitap), GetModVersion 0x0300 in word 0 (major 3, as the
// library requires).
RT_TEST(mtap_servers) {
	Env e;
	RpcClient open = e.bind(kSidMtapPortOpen), conn = e.bind(kSidMtapGetConnection), ver = e.bind(kSidMtapModVersion);
	e.bind(kSidMtapPortClose);
	e.bind(kSidMtapSlotMax);
	e.put(kSend, {0});
	e.call(open, 1, 0x80, 0x80);
	RT_CHECK_EQ(e.get(kAns + 4), 1u);
	e.call(conn, 1, 0x80, 0x80);
	RT_CHECK_EQ(e.get(kAns + 4), 0u);
	e.call(ver, 1, 0x80, 0x80);
	RT_CHECK_EQ(e.get(kAns), uint32_t(kMtapModVersion));
	RT_CHECK_EQ(e.hle.stats().unknown_fn, 0u);
}

// The SCE libmc's save sequence as TTT's mc_task issues it: Mkdir
// (Open with mode 0x40), ChDir, Open(CREAT|RDWR) by a relative name, Write with an unaligned
// head sent inline, Close; then Open/Seek/Read back through the alignment block, GetDir of the
// save directory, Delete, Format.
RT_TEST(mc_sce_save_sequence) {
	TempCard card;
	RT_CHECK(!card.root.empty());
	Env e;
	e.mc.SetCardDir(0, card.root.string());
	e.mc.Init();
	e.hle.set_mc_abi(McAbi::Sce);
	RpcClient m = e.bind(kSidMc);
	auto cmd = [&](uint32_t fno, uint32_t flags, uint32_t maxent, uint32_t table, const std::string &name) {
		e.zero(kSend, mcfn::kCmdSize + 12);
		e.put(kSend, {0, 0, flags, maxent, table});
		e.put_str(kSend + mcfn::kNameOff, name);
		e.call(m, fno, mcfn::kCmdSize, 4);
		return static_cast<int32_t>(e.get(kAns));
	};
	// FILECMD: fd, -, -, size, offset, origin, buffer, param, data[16].
	auto file = [&](uint32_t fno, std::vector<uint32_t> w) {
		e.zero(kSend, 0x30);
		e.put(kSend, w);
		e.call(m, fno, 0x30, 4);
		return static_cast<int32_t>(e.get(kAns));
	};
	const std::string dir = "/SYNTH-00000Test";
	RT_CHECK_EQ(cmd(rt::mc::kFuncOpen, rt::mc::kDir, 0, 0, dir), 0u);
	RT_CHECK(fs::is_directory(card.root / "SYNTH-00000Test"));
	RT_CHECK(cmd(rt::mc::kFuncOpen, rt::mc::kDir, 0, 0, dir) == rt::mc::kResNoEntry); // exists
	e.zero(kTable, 0x400);
	RT_CHECK_EQ(cmd(rt::mc::kFuncChDir, 0, 0, kTable, dir), 0u); // +0x10: the old directory
	RT_CHECK_EQ(rt_mem_read(e.mem, kTable, 1), uint64_t('/'));
	RT_CHECK_EQ(rt_mem_read(e.mem, kTable + 1, 1), 0u);
	RT_CHECK(cmd(rt::mc::kFuncChDir, 0, 0, 0, "/NOPE") == rt::mc::kResNoEntry);
	const int32_t fd = cmd(rt::mc::kFuncOpen, rt::mc::kCreat | rt::mc::kRdWr, 0, 0, "SAVE");
	RT_CHECK(fd >= 0);
	// 40 bytes from an EE buffer at kData + 5: 11 head bytes inline, 29 from kData + 16.
	Bytes want(40);
	for (size_t i = 0; i < want.size(); ++i) want[i] = static_cast<uint8_t>(0x30 + i);
	for (uint32_t i = 0; i < 29; ++i) rt_mem_write(e.mem, kData + 16 + i, 1, want[11 + i]);
	e.zero(kSend, 0x30);
	e.put(kSend, {uint32_t(fd), 0, 0, 29, 0, 11, kData + 16, 0});
	for (uint32_t i = 0; i < 11; ++i) rt_mem_write(e.mem, kSend + mcfn::kFileData + i, 1, want[i]);
	e.call(m, rt::mc::kFuncWrite, 0x30, 4);
	RT_CHECK_EQ(e.get(kAns), 40u);
	RT_CHECK_EQ(file(rt::mc::kFuncClose, {uint32_t(fd)}), 0u);
	{
		std::ifstream in(card.root / "SYNTH-00000Test" / "SAVE", std::ios::binary);
		Bytes got((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
		RT_CHECK(got == want);
	}
	const int32_t rd = cmd(rt::mc::kFuncOpen, rt::mc::kRdOnly, 0, 0, dir + "/SAVE");
	RT_CHECK(rd >= 0);
	RT_CHECK_EQ(file(rt::mc::kFuncSeek, {uint32_t(rd), 0, 0, 0, 4, 0}), 4u); // offset +0x10, origin +0x14
	e.zero(kData + 0x100, 64);
	e.put(kTable, {7, 9}); // a stale alignment block: the server clears size1 and size2
	RT_CHECK_EQ(file(rt::mc::kFuncRead, {uint32_t(rd), 0, 0, 36, 0, 0, kData + 0x100, kTable}), 36u);
	for (uint32_t i = 0; i < 36; ++i) RT_CHECK_EQ(rt_mem_read(e.mem, kData + 0x100 + i, 1), uint64_t(want[4 + i]));
	RT_CHECK_EQ(e.get(kTable), 0u);
	RT_CHECK_EQ(e.get(kTable + 4), 0u);
	RT_CHECK_EQ(file(rt::mc::kFuncClose, {uint32_t(rd)}), 0u);
	e.zero(kTable, 64 * 4);
	RT_CHECK_EQ(cmd(rt::mc::kFuncGetDir, 0, 4, kTable, dir + "/*"), 3u); // ".", "..", SAVE
	RT_CHECK_EQ(e.get(kTable + 128 + 16), 40u);
	RT_CHECK_EQ(cmd(rt::mc::kFuncDelete, 0, 0, 0, "SAVE"), 0u); // relative to the ChDir
	RT_CHECK(!fs::exists(card.root / "SYNTH-00000Test" / "SAVE"));
	RT_CHECK_EQ(file(rt::mc::kFuncFormat, {0, 0, 0}), 0u); // port +4, slot +8
	RT_CHECK(fs::is_empty(card.root));
	RT_CHECK_EQ(e.hle.stats().unknown_fn, 0u);
}

RT_TEST_MAIN()
