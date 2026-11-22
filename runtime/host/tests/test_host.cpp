// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_host end to end: a program of ours, written with recomp/tests'
// assembler (H2: generated data only), is translated in process by rc-codegen's core, compiled
// with clang and recomp/module_flags.txt's flags into a module under test-work/, and run on
// rt_host: rt_mem, rt_kernel, rt_time, rt_dmac, rt_vif (channel 1) and rt_gif (channel 2).
//
// The program:
//   main (thread 1, priority 0) creates two semaphores, adds a VBLANK-start INTC handler and a
//   DMAC handler for channels 1 and 2, creates and starts a worker thread (priority 1), then
//   waits three times on the VBLANK semaphore (the worker, which logs once and then spins, runs
//   meanwhile and is preempted at its loop's checkpoint each time the handler signals). Then it
//   kicks a VIF1 chain (a DIRECT packet: PATH2) and a GIF chain (A+D and PACKED primitives:
//   PATH3), waits twice on the DMAC semaphore, which the end handlers signal, and exits.
// Checked: the log of thread and handler steps, the VBLANK count (guest-side and rt_time's),
// the GS writes' count, per-path counts and hash against the expected decoded writes.
//
// vif_mpg_mscal_xgkick: VIF1 and VU1 (rt_vu) end to end. The program kicks one VIF1 chain:
// STCYCL 1,1, ITOP 0x20, MPG (an 8-pair microprogram at 0), UNPACK V4-32 of a GIF tag and two
// float vertices to 0x20, MSCAL 0. The microprogram reads ITOP (XITOP), converts both vertices
// to 12.4 fixed point in place (LQ, FTOI4, SQ) and XGKICKs the packet; the program polls
// CHCR.STR and exits. Checked: the PATH1 GS writes' count and hash.
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "codegen/driver.h"
#include "codegen/output.h"
#include "rt_host/host.h"
#include "rt_host/page_ring.h"
#include "rt_host/sim_version.h"
#include "rt_os/os.h"
#include "rt_test.h"
#include "support/mips_asm.h"

using namespace mipsasm;
namespace fs = std::filesystem;

namespace {

constexpr uint32_t kText = 0x00100000u;
constexpr uint32_t kData = 0x00200000u;
// kData layout
constexpr int kThreadParam = 0x000, kSemaParam = 0x040, kLogN = 0x080, kVcount = 0x084, kSpins = 0x088,
              kSemaV = 0x090, kSemaD = 0x094, kLog = 0x100, kGifChain = 0x400, kVifChain = 0x600;
constexpr uint32_t kDataSize = 0x800;

void put64(std::vector<uint8_t>& d, size_t at, uint64_t v) {
	for (int i = 0; i < 8; ++i) d[at + size_t(i)] = uint8_t(v >> (8 * i));
}
void put_qw(std::vector<uint8_t>& d, size_t at, uint64_t lo, uint64_t hi) {
	put64(d, at, lo);
	put64(d, at + 8, hi);
}

uint64_t giftag_lo(uint32_t nloop, bool eop, bool pre, uint32_t prim, uint32_t flg, uint32_t nreg) {
	return uint64_t(nloop & 0x7FFF) | (uint64_t(eop) << 15) | (uint64_t(pre) << 46) | (uint64_t(prim & 0x7FF) << 47) |
	       (uint64_t(flg & 3) << 58) | (uint64_t(nreg & 15) << 60);
}

struct Want {
	uint8_t path, reg;
	uint64_t value;
};

constexpr uint64_t kQ1 = uint64_t(0x3F800000u) << 32;  // Q = 1.0 (the latch at every tag)
uint64_t rgbaq(uint32_t r, uint32_t g, uint32_t b, uint32_t a) { return r | (g << 8) | (b << 16) | (uint64_t(a) << 24) | kQ1; }
uint64_t xyz(uint32_t x, uint32_t y, uint32_t z) { return x | (uint64_t(y) << 16) | (uint64_t(z) << 32); }

// The data segment: parameters, the log, and the two DMA chains. `want` gets the GS writes the
// chains must produce, in order (PATH2 first: the VIF1 chain is kicked first).
std::vector<uint8_t> make_data(std::vector<Want>& want) {
	std::vector<uint8_t> d(kDataSize, 0);
	// VIF1 chain: CNT (5 qwords follow), END.
	put_qw(d, kVifChain + 0x00, rt_dmac_tag(1, 5, 0, 0), 0);
	put_qw(d, kVifChain + 0x10, 0, uint64_t((0x50u << 24) | 4u) << 32);  // NOP, NOP, NOP, DIRECT 4
	put_qw(d, kVifChain + 0x20, giftag_lo(1, true, true, 3, 0, 3), 0x551);  // RGBAQ, XYZ2, XYZ2
	put_qw(d, kVifChain + 0x30, 0x11 | (uint64_t(0x22) << 32), 0x33 | (uint64_t(0x44) << 32));
	put_qw(d, kVifChain + 0x40, 0x0100 | (uint64_t(0x0200) << 32), 7);
	put_qw(d, kVifChain + 0x50, 0x0300 | (uint64_t(0x0400) << 32), 8);
	put_qw(d, kVifChain + 0x60, rt_dmac_tag(7, 0, 0, 0), 0);
	want.push_back({2, 0x00, 3});
	want.push_back({2, 0x01, rgbaq(0x11, 0x22, 0x33, 0x44)});
	want.push_back({2, 0x05, xyz(0x0100, 0x0200, 7)});
	want.push_back({2, 0x05, xyz(0x0300, 0x0400, 8)});

	// GIF chain: CNT (10 qwords follow), END.
	put_qw(d, kGifChain + 0x00, rt_dmac_tag(1, 10, 0, 0), 0);
	put_qw(d, kGifChain + 0x10, giftag_lo(2, false, false, 0, 0, 1), 0xE);  // A+D x 2
	put_qw(d, kGifChain + 0x20, 0x0000000000140000ull, 0x4C);              // FRAME_1
	put_qw(d, kGifChain + 0x30, 0x01BF0000027F0000ull, 0x40);              // SCISSOR_1
	put_qw(d, kGifChain + 0x40, giftag_lo(2, true, true, 6, 0, 3), 0x551);  // sprites
	put_qw(d, kGifChain + 0x50, 0x10 | (uint64_t(0x20) << 32), 0x30 | (uint64_t(0x80) << 32));
	put_qw(d, kGifChain + 0x60, 0x1000 | (uint64_t(0x2000) << 32), 5);
	put_qw(d, kGifChain + 0x70, 0x1100 | (uint64_t(0x2100) << 32), 5);
	put_qw(d, kGifChain + 0x80, 0x40 | (uint64_t(0x50) << 32), 0x60 | (uint64_t(0x70) << 32));
	put_qw(d, kGifChain + 0x90, 0x3000 | (uint64_t(0x4000) << 32), 6);
	put_qw(d, kGifChain + 0xA0, 0x3100 | (uint64_t(0x4100) << 32), 6);
	put_qw(d, kGifChain + 0xB0, rt_dmac_tag(7, 0, 0, 0), 0);
	want.push_back({3, 0x4C, 0x0000000000140000ull});
	want.push_back({3, 0x40, 0x01BF0000027F0000ull});
	want.push_back({3, 0x00, 6});
	want.push_back({3, 0x01, rgbaq(0x10, 0x20, 0x30, 0x80)});
	want.push_back({3, 0x05, xyz(0x1000, 0x2000, 5)});
	want.push_back({3, 0x05, xyz(0x1100, 0x2100, 5)});
	want.push_back({3, 0x01, rgbaq(0x40, 0x50, 0x60, 0x70)});
	want.push_back({3, 0x05, xyz(0x3000, 0x4000, 6)});
	want.push_back({3, 0x05, xyz(0x3100, 0x4100, 6)});
	return d;
}

void sys(Asm& a, uint32_t n) {
	a.addiu(v1, zero, static_cast<int>(n));
	a.syscall();
}

void program(Asm& a) {
	namespace sc = rt::kernel::sc;
	// ---- main ----
	a.label("main");
	a.li(s7, kData);
	a.addiu(t0, zero, 2);
	a.sw(t0, kSemaParam + 4, s7);  // max_count
	a.sw(zero, kSemaParam + 8, s7);  // init_count
	a.addiu(a0, s7, kSemaParam);
	sys(a, sc::kCreateSema);
	a.move(s0, v0);
	a.sw(s0, kSemaV, s7);
	a.addiu(a0, s7, kSemaParam);
	sys(a, sc::kCreateSema);
	a.move(s1, v0);
	a.sw(s1, kSemaD, s7);
	// AddIntcHandler(VBLANK start, vblank, 0, 0); EnableIntc
	a.addiu(a0, zero, 2);
	a.la(a1, "vblank");
	a.move(a2, zero);
	a.move(a3, zero);
	sys(a, sc::kAddIntcHandler);
	a.addiu(a0, zero, 2);
	sys(a, sc::kEnableIntc);
	// AddDmacHandler(1 and 2, dmac, 0, 0); EnableDmac
	for (int ch : {1, 2}) {
		a.addiu(a0, zero, ch);
		a.la(a1, "dmac");
		a.move(a2, zero);
		a.move(a3, zero);
		sys(a, sc::kAddDmacHandler);
		a.addiu(a0, zero, ch);
		sys(a, sc::kEnableDmac);
	}
	// CreateThread(worker, stack 0x01000000, 16 KiB, gp 0, priority 1); StartThread(id, 0x77)
	a.la(t0, "worker");
	a.sw(t0, kThreadParam + 4, s7);
	a.li(t0, 0x01000000u);
	a.sw(t0, kThreadParam + 8, s7);
	a.addiu(t0, zero, 0x4000);
	a.sw(t0, kThreadParam + 12, s7);
	a.sw(zero, kThreadParam + 16, s7);
	a.addiu(t0, zero, 1);
	a.sw(t0, kThreadParam + 20, s7);
	a.addiu(a0, s7, kThreadParam);
	sys(a, sc::kCreateThread);
	a.move(s2, v0);
	a.move(a0, s2);
	a.addiu(a1, zero, 0x77);
	sys(a, sc::kStartThread);
	// three VBLANK waits
	a.move(s3, zero);
	a.label("wloop");
	a.move(a0, s0);
	sys(a, sc::kWaitSema);
	a.addiu(a0, s3, 0x100);
	a.jal("logw");
	a.nop();
	a.addiu(s3, s3, 1);
	a.slti(t0, s3, 3);
	a.bne(t0, zero, "wloop");
	a.nop();
	// kick VIF1 (channel 1), then GIF (channel 2): TADR, QWC 0, CHCR = DIR | chain | STR
	for (uint32_t base : {RT_DMAC_CH_VIF1, RT_DMAC_CH_GIF}) {
		a.li(t0, base);
		a.li(t1, kData + (base == RT_DMAC_CH_VIF1 ? kVifChain : kGifChain));
		a.sw(t1, RT_DMAC_TADR, t0);
		a.sw(zero, RT_DMAC_QWC, t0);
		a.addiu(t1, zero, RT_DMAC_CHCR_DIR | (RT_DMAC_MODE_CHAIN << RT_DMAC_CHCR_MOD_SHIFT) | RT_DMAC_CHCR_STR);
		a.sw(t1, RT_DMAC_CHCR, t0);
	}
	a.move(a0, s1);
	sys(a, sc::kWaitSema);
	a.addiu(a0, zero, 0x103);
	a.jal("logw");
	a.nop();
	a.move(a0, s1);
	sys(a, sc::kWaitSema);
	a.addiu(a0, zero, 0x104);
	a.jal("logw");
	a.nop();
	a.move(a0, zero);
	sys(a, sc::kExit);
	a.label("hang");
	a.b("hang");
	a.nop();

	// ---- worker (thread 2): log 0x200, then spin (each turn a backward branch: a checkpoint) ----
	a.label("worker");
	a.addiu(a0, zero, 0x200);
	a.jal("logw");
	a.nop();
	a.li(t1, kData);
	a.label("spin");
	a.lw(t0, kSpins, t1);
	a.addiu(t0, t0, 1);
	a.sw(t0, kSpins, t1);
	a.b("spin");
	a.nop();

	// ---- VBLANK-start handler: count, iSignalSema(the VBLANK semaphore), return 0 ----
	a.label("vblank");
	a.li(t1, kData);
	a.lw(t0, kVcount, t1);
	a.addiu(t0, t0, 1);
	a.sw(t0, kVcount, t1);
	a.lw(a0, kSemaV, t1);
	sys(a, sc::kISignalSema);
	a.move(v0, zero);
	a.jr(ra);
	a.nop();

	// ---- DMAC end handler ($a0 = channel): log 0x300 + channel, iSignalSema, return 0 ----
	a.label("dmac");
	a.addiu(sp, sp, -16);
	a.sd(ra, 0, sp);
	a.addiu(a0, a0, 0x300);
	a.jal("logw");
	a.nop();
	a.li(t1, kData);
	a.lw(a0, kSemaD, t1);
	sys(a, sc::kISignalSema);
	a.ld(ra, 0, sp);
	a.addiu(sp, sp, 16);
	a.move(v0, zero);
	a.jr(ra);
	a.nop();

	// ---- logw(a0): log[n++] = a0 ----
	a.label("logw");
	a.li(t2, kData);
	a.lw(t0, kLogN, t2);
	a.sll(t1, t0, 2);
	a.addu(t1, t1, t2);
	a.sw(a0, kLog, t1);
	a.addiu(t0, t0, 1);
	a.sw(t0, kLogN, t2);
	a.jr(ra);
	a.nop();
}

// ---- vif_mpg_mscal_xgkick ------------------------------------------------------------------

constexpr int kVuChain = 0x000;
constexpr uint32_t kVuDataSize = 0x200;

// VU1 micro instructions (field layout as runtime/vu/tests' assembler; PCSX2 VUops.cpp tables).
constexpr uint32_t kVuXyzw = 0xf, kVuE = 1u << 30;
constexpr uint32_t vu_upfd(uint32_t row, uint32_t col, uint32_t dest, uint32_t ft, uint32_t fs) {
	return (dest << 21) | (ft << 16) | (fs << 11) | (row << 6) | 0x3c | col;
}
constexpr uint32_t kVuUnop = vu_upfd(0x0b, 3, 0, 0, 0);
constexpr uint32_t kVuLnop = 0x8000033cu;
constexpr uint32_t vu_lo7(uint32_t op7, uint32_t dest, uint32_t it, uint32_t is, int32_t imm11) {
	return (op7 << 25) | (dest << 21) | (it << 16) | (is << 11) | (uint32_t(imm11) & 0x7ff);
}
constexpr uint32_t vu_t3(uint32_t idx, uint32_t dest, uint32_t ft, uint32_t fs) {
	return 0x80000000u | (dest << 21) | (ft << 16) | (fs << 11) | ((idx >> 2) << 6) | 0x3c | (idx & 3);
}
constexpr uint32_t vu_ftoi4(uint32_t ft, uint32_t fs) { return vu_upfd(5, 1, kVuXyzw, ft, fs); }
constexpr uint32_t vu_lq(uint32_t ft, uint32_t is, int32_t imm) { return vu_lo7(0x00, kVuXyzw, ft, is, imm); }
constexpr uint32_t vu_sq(uint32_t fs, uint32_t it, int32_t imm) { return vu_lo7(0x01, kVuXyzw, it, fs, imm); }
constexpr uint32_t vu_xitop(uint32_t it) { return vu_t3(0x69, 0, it, 0); }
constexpr uint32_t vu_xgkick(uint32_t is) { return vu_t3(0x6c, 0, 0, is); }

uint32_t fbits(float f) {
	uint32_t u;
	std::memcpy(&u, &f, 4);
	return u;
}

std::vector<uint8_t> make_vu_data(std::vector<Want>& want) {
	namespace vc = rt::vif::cmd;
	std::vector<uint32_t> w;
	w.push_back(rt::vif::code(vc::kStcycl, 0, 1u | (1u << 8)));
	w.push_back(rt::vif::code(vc::kItop, 0, 0x20));
	w.push_back(rt::vif::code(vc::kNop));
	// The microprogram: (upper, lower) pairs, stored lower word first.
	const uint32_t prog[][2] = {
	    {kVuUnop, vu_xitop(1)},            // VI1 = ITOP (0x20)
	    {kVuUnop, vu_lq(1, 1, 1)},         // VF1 = vertex 0
	    {vu_ftoi4(1, 1), vu_lq(2, 1, 2)},  // VF1 = 12.4 of VF1; VF2 = vertex 1
	    {vu_ftoi4(2, 2), vu_sq(1, 1, 1)},  // VF2 = 12.4 of VF2; store vertex 0
	    {kVuUnop, vu_sq(2, 1, 2)},         // store vertex 1
	    {kVuUnop | kVuE, vu_xgkick(1)},    // the packet at ITOP; end
	    {kVuUnop, kVuLnop},                // the E bit's delay slot
	    {kVuUnop, kVuLnop},
	};
	const uint32_t npairs = sizeof prog / sizeof prog[0];
	w.push_back(rt::vif::code(vc::kMpg, npairs, 0));
	for (const auto& p : prog) {
		w.push_back(p[1]);
		w.push_back(p[0]);
	}
	// UNPACK V4-32 of 3 qwords to 0x20: the GIF tag (PACKED, PRE PRIM = sprite, 2 x XYZ2) and
	// two vertices as floats (W = 0: no ADC).
	w.push_back(rt::vif::unpack(3, 0, 3, 0x20));
	const uint64_t tag = giftag_lo(2, true, true, 6, 0, 1);
	for (uint32_t x : {uint32_t(tag), uint32_t(tag >> 32), 0x5u, 0u}) w.push_back(x);
	const float v[2][3] = {{10.0f, 20.0f, 3.0f}, {30.5f, 40.25f, 4.0f}};
	for (const auto& p : v)
		for (float f : {p[0], p[1], p[2], 0.0f}) w.push_back(fbits(f));
	w.push_back(rt::vif::code(vc::kMscal, 0, 0));
	w.push_back(rt::vif::code(vc::kFlushe));  // waits for VU1's end (VEW)
	while (w.size() % 4) w.push_back(rt::vif::code(vc::kNop));
	want.push_back({1, 0x00, 6});
	for (const auto& p : v)
		want.push_back({1, 0x05, xyz(uint32_t(p[0] * 16), uint32_t(p[1] * 16), uint32_t(p[2] * 16))});

	std::vector<uint8_t> d(kVuDataSize, 0);
	const uint32_t qwc = uint32_t(w.size() / 4);
	put_qw(d, kVuChain, rt_dmac_tag(1, qwc, 0, 0), 0);  // CNT
	for (size_t i = 0; i < w.size(); ++i)
		for (int b = 0; b < 4; ++b) d[kVuChain + 16 + i * 4 + size_t(b)] = uint8_t(w[i] >> (8 * b));
	put_qw(d, kVuChain + 16 + qwc * 16, rt_dmac_tag(7, 0, 0, 0), 0);  // END
	return d;
}

void vu_program(Asm& a) {
	a.label("main");
	a.li(t0, RT_DMAC_CH_VIF1);
	a.li(t1, kData + kVuChain);
	a.sw(t1, RT_DMAC_TADR, t0);
	a.sw(zero, RT_DMAC_QWC, t0);
	a.addiu(t1, zero, RT_DMAC_CHCR_DIR | (RT_DMAC_MODE_CHAIN << RT_DMAC_CHCR_MOD_SHIFT) | RT_DMAC_CHCR_STR);
	a.sw(t1, RT_DMAC_CHCR, t0);
	a.label("poll");
	a.lw(t1, RT_DMAC_CHCR, t0);
	a.andi(t1, t1, RT_DMAC_CHCR_STR);
	a.bne(t1, zero, "poll");
	a.nop();
	a.move(a0, zero);
	a.addiu(v1, zero, static_cast<int>(rt::kernel::sc::kExit));
	a.syscall();
	a.label("hang");
	a.b("hang");
	a.nop();
}

std::string read_text(const std::string& p) {
	std::ifstream in(p);
	std::ostringstream s;
	s << in.rdbuf();
	return s.str();
}

// Translate, write the generated C, compile the module (recomp/tests/support/pipeline.cpp's
// steps). Returns the module path, or "" with `err`.
std::string build_module(const std::string& name, const std::vector<uint8_t>& elf_bytes,
                         const std::vector<uint32_t>& extra, std::string& err,
                         const std::vector<uint32_t>& overrides = {}) {
	const fs::path dir = fs::path(RT_HOST_TEST_WORK) / name;
	std::error_code ec;
	fs::remove_all(dir, ec);
	fs::create_directories(dir, ec);
	const std::string elf_path = (dir / "program.elf").string();
	{
		std::ofstream o(elf_path, std::ios::binary | std::ios::trunc);
		o.write(reinterpret_cast<const char*>(elf_bytes.data()), std::streamsize(elf_bytes.size()));
		if (!o) {
			err = "cannot write " + elf_path;
			return "";
		}
	}
	rc::ElfImage elf;
	if (!rc::load_elf_file(elf_path, elf, err)) return "";
	rc::TranslateOptions opt;
	opt.analyze.extra_entries = extra;
	opt.overrides = overrides;
	rc::TranslateResult tr;
	if (!rc::translate(elf, opt, tr, err)) return "";
	const std::string gen = (dir / "gen").string();
	if (!rc::check_paths(elf_path, gen, true, err) || !rc::write_files(gen, tr.files, err)) return "";
	const std::string so = (dir / (std::string("module") + rt::os::shared_lib_suffix())).string(), log = (dir / "cc.log").string();
	using rt::os::shell_quote;
	std::string cmd = shell_quote(RT_HOST_MODULE_CC) + " " + RT_HOST_MODULE_FLAGS + " -I" + shell_quote(RT_HOST_RECOMP_INCLUDE) +
	                  " -I" + shell_quote(gen) + " -o " + shell_quote(so);
	for (const rc::GeneratedFile& f : tr.files)
		if (f.name.size() > 2 && f.name.compare(f.name.size() - 2, 2, ".c") == 0) cmd += " " + shell_quote(gen + "/" + f.name);
	cmd += " > " + shell_quote(log) + " 2>&1";
	if (rt::os::run_shell(cmd) != 0) {
		err = "module compile failed: " + cmd + "\n" + read_text(log);
		return "";
	}
	return so;
}

}  // namespace

RT_TEST(threads_vblank_gif_dma) {
	Asm a(kText);
	program(a);
	std::vector<Want> want;
	const std::vector<uint8_t> data = make_data(want);
	const std::vector<uint8_t> elf =
	    make_elf(kText, {ElfSeg{kText, to_bytes(a.finish()), 0, 5}, ElfSeg{kData, data, 0, 6}});
	// Handler and thread entries are taken by address (la), so no static reference reaches them.
	const std::vector<uint32_t> extra = {a.addr("vblank"), a.addr("dmac"), a.addr("worker")};
	std::string err;
	const std::string so = build_module("threads_vblank_gif_dma", elf, extra, err);
	RT_CHECK(!so.empty());
	if (so.empty()) {
		std::fprintf(stderr, "%s\n", err.c_str());
		return;
	}

	rt::host::Host h;
	RT_CHECK(h.load_module(so));
	RT_CHECK(h.load_elf_bytes(elf));
	if (!h.error().empty()) {
		std::fprintf(stderr, "host: %s\n", h.error().c_str());
		return;
	}
	const rt::host::Stop why = h.run();
	const auto& st = h.stats();
	const auto& ks = h.kernel().stats();
	std::fprintf(stderr,
	             "stop %s exit %d miss 0x%08x from 0x%08x fatal 0x%08x code 0x%x\n"
	             "dispatches %llu nested %llu unwinds %llu checkpoints %llu syscalls %llu caps %llu sentinel %llu\n"
	             "kernel: switches %llu intc %llu dmac %llu handlers %llu deferred %llu idle %llu\n"
	             "time: cycle %llu vblanks %llu; spins %u; GS writes %llu (P2 %llu, P3 %llu) packets %llu hash 0x%016llx\n",
	             rt::host::stop_name(why), h.exit_code(), h.miss_target(), h.miss_from(), h.fatal_pc(), h.fatal_code(),
	             (unsigned long long)st.dispatches, (unsigned long long)st.nested_dispatches,
	             (unsigned long long)st.unwinds, (unsigned long long)st.checkpoints, (unsigned long long)st.syscalls,
	             (unsigned long long)st.budget_caps, (unsigned long long)st.sentinel_steps,
	             (unsigned long long)ks.switches, (unsigned long long)ks.intc_dispatches,
	             (unsigned long long)ks.dmac_dispatches, (unsigned long long)ks.handler_calls,
	             (unsigned long long)ks.deferred_switches, (unsigned long long)ks.idle_steps,
	             (unsigned long long)h.time().now(), (unsigned long long)h.time().vblank_count(),
	             h.read32(kData + kSpins), (unsigned long long)h.sink().writes,
	             (unsigned long long)h.sink().writes_by_path[2], (unsigned long long)h.sink().writes_by_path[3],
	             (unsigned long long)h.sink().packets, (unsigned long long)h.sink().hash);

	RT_CHECK(why == rt::host::Stop::Exit);
	RT_CHECK_EQ(h.exit_code(), 0);
	// The thread and semaphore sequence: the worker starts when main first blocks; main wakes
	// after each of three VBLANKs; the DMAC handlers run channel 2 before 1 (14 down to 0) in one
	// checkpoint; main then takes both signals.
	const std::vector<uint32_t> want_log = {0x200, 0x100, 0x101, 0x102, 0x302, 0x301, 0x103, 0x104};
	const uint32_t n = h.read32(kData + kLogN);
	RT_CHECK_EQ(n, want_log.size());
	for (uint32_t i = 0; i < n && i < want_log.size(); ++i) {
		const uint32_t got = h.read32(kData + kLog + 4 * i);
		if (got != want_log[i]) std::fprintf(stderr, "log[%u] = 0x%x, want 0x%x\n", i, got, want_log[i]);
		RT_CHECK_EQ(got, want_log[i]);
	}
	// Three VBLANK starts, each one handled once (guest count = rt_time's count).
	RT_CHECK_EQ(h.read32(kData + kVcount), 3);
	RT_CHECK_EQ(h.time().vblank_count(), 3);
	RT_CHECK(h.read32(kData + kSpins) > 0);  // the worker ran between the VBLANKs
	RT_CHECK_EQ(ks.dmac_dispatches >= 1, true);
	RT_CHECK_EQ(h.kernel().dmac_ends(), 2);
	// The GS writes: count, per path, and the hash of (path, register, value) in order.
	uint64_t hash = rt::host::CountingSink::kFnvBasis;
	for (const Want& w : want) hash = rt::host::CountingSink::mix(hash, w.path, w.reg, w.value);
	RT_CHECK_EQ(h.sink().writes, want.size());
	RT_CHECK_EQ(h.sink().writes_by_path[2], 4);
	RT_CHECK_EQ(h.sink().writes_by_path[3], 9);
	RT_CHECK_EQ(h.sink().packets, 2);
	RT_CHECK_EQ(h.sink().hash, hash);
}

namespace {

void run_vu_case(uint64_t slice) {
	Asm a(kText);
	vu_program(a);
	std::vector<Want> want;
	const std::vector<uint8_t> data = make_vu_data(want);
	const std::vector<uint8_t> elf =
	    make_elf(kText, {ElfSeg{kText, to_bytes(a.finish()), 0, 5}, ElfSeg{kData, data, 0, 6}});
	std::string err;
	// One work folder per case: ctest -j runs both cases at once, and a module rebuilt under a
	// process that is loading it fails macOS's code-signature check.
	const std::string so = build_module(slice == 2 ? "vif_vu_sliced" : "vif_mpg_mscal_xgkick", elf, {}, err);
	RT_CHECK(!so.empty());
	if (so.empty()) {
		std::fprintf(stderr, "%s\n", err.c_str());
		return;
	}
	rt::host::HostConfig cfg;
	cfg.vu_slice = slice;
	rt::host::Host h(cfg);
	RT_CHECK(h.load_module(so));
	RT_CHECK(h.load_elf_bytes(elf));
	if (!h.error().empty()) {
		std::fprintf(stderr, "host: %s\n", h.error().c_str());
		return;
	}
	const rt::host::Stop why = h.run();
	const auto& st = h.stats();
	std::fprintf(stderr,
	             "slice %llu: stop %s exit %d fatal 0x%08x code 0x%x; vu1 starts %llu ends %llu slices %llu unknown %llu "
	             "xgkicks %llu mpg %llu; vif1 stall %d codes %llu; GS writes %llu (P1 %llu) packets %llu hash 0x%016llx\n",
	             (unsigned long long)slice, rt::host::stop_name(why), h.exit_code(), h.fatal_pc(), h.fatal_code(),
	             (unsigned long long)st.vu1_starts, (unsigned long long)st.vu1_ends, (unsigned long long)st.vu1_slices,
	             (unsigned long long)st.vu1_unknown, (unsigned long long)st.vu1_xgkicks,
	             (unsigned long long)st.vu1_mpg_bytes, int(h.vif1().stall()),
	             (unsigned long long)h.vif1().stats().codes, (unsigned long long)h.sink().writes,
	             (unsigned long long)h.sink().writes_by_path[1], (unsigned long long)h.sink().packets,
	             (unsigned long long)h.sink().hash);
	RT_CHECK(why == rt::host::Stop::Exit);
	RT_CHECK_EQ(st.vu1_starts, 1);
	RT_CHECK_EQ(st.vu1_ends, 1);
	RT_CHECK_EQ(st.vu1_unknown, 0);
	RT_CHECK_EQ(st.vu1_xgkicks, 1);
	RT_CHECK_EQ(st.vu1_mpg_bytes, 64);
	RT_CHECK(!h.vu1().running());
	RT_CHECK(!h.vif1().stalled());
	RT_CHECK_EQ(h.vu1().regs().vi[1], 0x20u);  // XITOP saw VIF1's ITOP
	uint64_t hash = rt::host::CountingSink::kFnvBasis;
	for (const Want& w : want) hash = rt::host::CountingSink::mix(hash, w.path, w.reg, w.value);
	RT_CHECK_EQ(h.sink().writes, want.size());
	RT_CHECK_EQ(h.sink().writes_by_path[1], 3);
	RT_CHECK_EQ(h.sink().packets, 1);
	RT_CHECK_EQ(h.sink().hash, hash);
	// The vertices stayed converted in VU1 data memory (SQ in place).
	uint32_t vx = 0;
	std::memcpy(&vx, h.vu1().data() + 0x21 * 16, 4);
	RT_CHECK_EQ(vx, 160u);
	if (slice < 8) RT_CHECK(st.vu1_slices > 1);  // continued at checkpoints while FLUSHE waited
}

}  // namespace

// ---- the loader (RUNTIME.md 10.5): our own small ELFs, each translated and compiled --------------

namespace {

constexpr uint32_t kText2 = 0x00180000u;  // the second program of the LoadExecPS2 test
constexpr uint32_t kData2 = 0x00280000u;

// Translate and compile; a host config may be given. Returns false with a message.
bool prepare(const std::string& name, const std::vector<uint8_t>& elf, const std::vector<uint32_t>& extra,
             std::string& so, const std::vector<uint32_t>& overrides = {}) {
	std::string err;
	so = build_module(name, elf, extra, err, overrides);
	if (so.empty()) std::fprintf(stderr, "%s\n", err.c_str());
	return !so.empty();
}

void report(rt::host::Host& h, rt::host::Stop why) {
	std::fprintf(stderr, "stop %s exit %d err '%s' miss 0x%08x fatal 0x%08x/0x%x misses %llu ended %llu smc 0x%08x\n",
	             rt::host::stop_name(why), h.exit_code(), h.error().c_str(), h.miss_target(), h.fatal_pc(),
	             h.fatal_code(), (unsigned long long)h.stats().misses, (unsigned long long)h.stats().threads_ended,
	             h.smc().address);
}

}  // namespace

// The whole program inside one VIF command (the default slice).
RT_TEST(vif_mpg_mscal_xgkick) { run_vu_case(rt::host::HostConfig{}.vu_slice); }
// A 2-cycle slice: VU1 is still running after MSCAL, FLUSHE stalls VIF1 (and with it the DMA),
// the EE's poll loop checkpoints continue VU1, and the chain finishes after its E bit.
RT_TEST(vif_vu_sliced) { run_vu_case(2); }

// The host's fake IOP: an EE stand-in through rt_sif's EE API on the host's own memory and
// DMAC binds loadfile and padman, loads a module, opens a pad, reboots the IOP and syncs.
RT_TEST(iop_hle_wired) {
	rt::host::Host h;
	RT_CHECK(h.error().empty());
	constexpr uint32_t kWork = 0x01E00000u, kRecv = 0x01E01000u, kSend = 0x01E02000u, kAns = 0x01E03000u,
	                   kPkt = 0x01E04000u, kPadBuf = 0x01E05000u;
	rt_dmac_write32(h.dmac(), RT_DMAC_D_CTRL, RT_DMAC_CTRL_DMAE);
	rt::sif::EeSifCmd ee(h.sif(), h.mem(), h.dmac(), kWork, kRecv);
	ee.set_wait_hook([&] { h.iop().run(); });
	RT_CHECK(rt::iop::ee_sync_iop(h.sif()));
	RT_CHECK_EQ(ee.init_rpc(), 0);
	h.iop().run();
	rt::sif::RpcClient lf, pad;
	RT_CHECK_EQ(ee.bind_rpc(lf, rt::iop::kSidLoadFile, 0), 0);
	RT_CHECK_EQ(lf.server, rt::iop::kSidLoadFile);
	RT_CHECK_EQ(ee.bind_rpc(pad, rt::iop::kSidPad, 0), 0);
	RT_CHECK_EQ(pad.server, rt::iop::kSidPad);
	const std::string name = "rom0:XPADMAN";
	for (uint32_t i = 0; i < 0x200; ++i)
		rt_mem_write(h.mem(), kSend + i, 1, i >= 8 && i - 8 < name.size() ? uint8_t(name[i - 8]) : 0u);
	RT_CHECK_EQ(ee.call_rpc(lf, rt::iop::lffn::kLoadModule, 0, kSend, 0x200, kAns, 16), 0);
	RT_CHECK_EQ(h.read32(kAns), 1u);
	RT_CHECK_EQ(h.iop_hle().loaded_modules().size(), 1u);
	RT_CHECK_EQ(ee.call_rpc(pad, rt::iop::padfn::kInit, 0, kSend, 16, kAns, 16), 0); // scePadInit first
	RT_CHECK_EQ(h.read32(kAns + 12), 1u);
	const uint32_t open[8] = {rt::iop::padfn::kOpen, 0, 0, 0, kPadBuf, 0, 0, 0};
	for (uint32_t i = 0; i < 8; ++i) rt_mem_write(h.mem(), kSend + 4 * i, 4, open[i]);
	RT_CHECK_EQ(ee.call_rpc(pad, rt::iop::padfn::kOpen, 0, kSend, 32, kAns, 16), 0);
	RT_CHECK_EQ(h.read32(kAns + 12), 1u);
	h.pad().Vsync();
	RT_CHECK_EQ(rt_mem_read(h.mem(), kPadBuf + rt::pad::dma::kState, 1), uint32_t(rt::pad::kStateStable));
	RT_CHECK(rt::iop::ee_reboot_iop(ee, h.sif(), h.mem(), kPkt, "cdrom0:\\IOPRP.IMG;1"));
	RT_CHECK(!rt::iop::ee_sync_iop(h.sif()));
	h.iop().run();
	RT_CHECK(rt::iop::ee_sync_iop(h.sif()));
	RT_CHECK_EQ(h.iop_hle().reboot_images().size(), 1u);
	// The SIF channels' ends reached the kernel too (the hook forwards to both).
	RT_CHECK(h.kernel().dmac_ends() > 0);
}

// PT_LOAD with a bss (filesz < memsz over dirty RAM), $a0/$a1 at entry, SetupThread's argument
// block (argc, argv[], strings) and its return value.
RT_TEST(elf_bss_argv) {
	namespace sc = rt::kernel::sc;
	Asm a(kText);
	a.label("main");
	a.move(s0, a0);
	a.move(s1, a1);
	a.li(s7, kData);
	a.sw(s0, 0x20, s7);
	a.sw(s1, 0x24, s7);
	a.move(a0, zero);
	a.li(a1, 0x01E00000u);
	a.li(a2, 0x10000u);
	a.addiu(a3, s7, 0x100);
	sys(a, sc::kSetupThread);
	a.sw(v0, 0x28, s7);
	a.lw(t0, 0x100, s7);  // argc
	a.sw(t0, 0x2C, s7);
	a.lw(t1, 0x108, s7);  // argv[1]
	a.lbu(t2, 0, t1);
	a.sw(t2, 0x30, s7);
	a.lw(t3, 0x10C, s7);  // argv[2] = NULL
	a.sw(t3, 0x34, s7);
	a.move(a0, zero);
	sys(a, sc::kExit);
	a.nop();
	std::vector<uint8_t> data(0x10, 0x5A);
	const std::vector<uint8_t> elf =
	    make_elf(kText, {ElfSeg{kText, to_bytes(a.finish()), 0, 5}, ElfSeg{kData, data, 0x1000, 6}});
	std::string so;
	if (!prepare("elf_bss_argv", elf, {}, so)) {
		RT_CHECK(false);
		return;
	}
	rt::host::HostConfig cfg;
	cfg.argv = {"cdrom0:\\TEST.ELF;1", "-x"};
	rt::host::Host h(cfg);
	for (uint32_t k = 0; k < 0x1000; k += 4) rt_mem_write(h.mem(), kData + k, 4, 0xAAAAAAAAu);  // dirty RAM
	RT_CHECK(h.load_module(so));
	RT_CHECK(h.load_elf_bytes(elf));
	const rt::host::Stop why = h.run();
	report(h, why);
	RT_CHECK(why == rt::host::Stop::Exit);
	RT_CHECK_EQ(h.read32(kData + 0x0C), 0x5A5A5A5Au);   // filesz bytes copied
	RT_CHECK_EQ(h.read32(kData + 0x10), 0);             // bss zeroed
	RT_CHECK_EQ(h.read32(kData + 0xFFC), 0);
	RT_CHECK_EQ(h.read32(kData + 0x20), 2);             // $a0 = argc at entry
	RT_CHECK_EQ(h.read32(kData + 0x24), cfg.args_base + 4);  // $a1 = argv
	RT_CHECK_EQ(h.read32(kData + 0x28), 0x01E10000u - 0x2A0u);  // SetupThread: top less the context
	RT_CHECK_EQ(h.read32(kData + 0x2C), 2);             // argc in the block
	RT_CHECK_EQ(h.read32(kData + 0x30), uint32_t('-'));  // argv[1][0]
	RT_CHECK_EQ(h.read32(kData + 0x34), 0);             // argv[argc] = NULL
}

// A JALR to an address with no entry: recorded as a learned entry (facts format), the worker
// thread ends, main keeps running and exits.
RT_TEST(miss_learned) {
	namespace sc = rt::kernel::sc;
	Asm a(kText);
	a.label("main");
	a.li(s7, kData);
	a.la(t0, "worker");
	a.sw(t0, 4, s7);
	a.li(t0, 0x01E00000u);
	a.sw(t0, 8, s7);
	a.li(t0, 0x1000u);
	a.sw(t0, 12, s7);
	a.sw(zero, 16, s7);
	a.addiu(t0, zero, 1);
	a.sw(t0, 20, s7);
	a.move(a0, s7);
	sys(a, sc::kCreateThread);
	a.move(a0, v0);
	a.move(a1, zero);
	sys(a, sc::kStartThread);  // priority 1: does not preempt main (0)
	sys(a, sc::kGetThreadId);
	a.move(a0, v0);
	a.addiu(a1, zero, 2);
	sys(a, sc::kChangeThreadPriority);  // main drops below the worker, which runs now
	a.addiu(t0, zero, 0x55);
	a.sw(t0, 0x40, s7);
	a.move(a0, zero);
	sys(a, sc::kExit);
	a.nop();
	a.label("worker");
	a.li(s7, kData);
	a.addiu(t0, zero, 0x77);
	a.sw(t0, 0x44, s7);
	a.la(t9, "hole");
	a.lw(t1, 0x80, s7);  // 0 at run time; the analyzer cannot know it
	a.addu(t9, t9, t1);
	a.jalr(ra, t9);
	a.nop();
	a.label("after");
	a.b("after");
	a.nop();
	a.label("hole");  // translated (it follows the loop) but no entry: nothing branches here
	a.sw(t0, 0x48, s7);
	a.jr(ra);
	a.nop();
	std::vector<uint8_t> data(0x100, 0);
	const std::vector<uint8_t> elf =
	    make_elf(kText, {ElfSeg{kText, to_bytes(a.finish()), 0, 5}, ElfSeg{kData, data, 0, 6}});
	std::string so;
	if (!prepare("miss_learned", elf, {a.addr("worker")}, so)) {
		RT_CHECK(false);
		return;
	}
	rt::host::Host h;
	RT_CHECK(h.load_module(so));
	RT_CHECK(h.load_elf_bytes(elf));
	const rt::host::Stop why = h.run();
	report(h, why);
	RT_CHECK(why == rt::host::Stop::Exit);
	RT_CHECK_EQ(h.read32(kData + 0x44), 0x77);  // the worker ran up to the miss
	RT_CHECK_EQ(h.read32(kData + 0x48), 0);     // nothing ran at the missing target
	RT_CHECK_EQ(h.read32(kData + 0x40), 0x55);  // main went on after the worker ended
	RT_CHECK_EQ(h.stats().threads_ended, 1);
	const auto learned = h.learned();
	RT_CHECK_EQ(learned.size(), 1);
	if (learned.size() == 1) {
		RT_CHECK_EQ(learned[0].address, a.addr("hole"));
		RT_CHECK_EQ(learned[0].kind, RC_XFER_CALL);
		RT_CHECK_EQ(learned[0].hits, 1);
	}
	char want[96];
	std::snprintf(want, sizeof want, "[[learned]]\naddress = 0x%08X\nvia = \"jalr\"\nhits = 1\n\n", a.addr("hole"));
	RT_CHECK(h.learned_facts() == want);
	if (h.learned_facts() != want) std::fprintf(stderr, "learned:\n%s", h.learned_facts().c_str());
}

// The SIF syscalls the game's libsif uses (sceSifGetReg/SetReg, sceSifSetDChain, sceSifSetDma,
// sceSifDmaStat) and CTC2 to FBRST, on the host's IOP: INIT_CMD (opt 0) names the EE receive
// buffer, an RPC_BIND in the console's layout comes back as RPC_END with client, cid and server
// at +0x1c/+0x20/+0x24; INIT_CMD with opt 1 comes back as SET_SREG (index 0, value 1).
RT_TEST(sif_syscalls_fbrst) {
	constexpr uint32_t kRecv = kData + 0x400, kPktA = kData + 0x100, kPktB = kData + 0x180, kList = kData + 0x200;
	Asm a(kText);
	a.label("main");
	a.li(s7, kData);
	a.addiu(a0, zero, 2);
	sys(a, 0x7A);  // sceSifGetReg(SMCOM): the IOP's command buffer
	a.sw(v0, 0x40, s7);
	a.move(s6, v0);
	a.li(a0, 0x80000005u);
	a.addiu(a1, zero, 0x1234);
	sys(a, 0x79);  // sceSifSetReg(software register 5)
	a.li(a0, 0x80000005u);
	sys(a, 0x7A);
	a.sw(v0, 0x44, s7);
	sys(a, 0x78);  // sceSifSetDChain: SIF0 armed
	// Two transfers to the IOP's command buffer: INIT_CMD (opt 0, receive buffer) and RPC_BIND.
	auto xfer = [&](int i, uint32_t pkt, uint32_t size) {
		a.li(t0, pkt);
		a.sw(t0, 0x200 + 16 * i, s7);
		a.sw(s6, 0x204 + 16 * i, s7);
		a.addiu(t0, zero, static_cast<int>(size));
		a.sw(t0, 0x208 + 16 * i, s7);
		a.addiu(t0, zero, 0x44);
		a.sw(t0, 0x20C + 16 * i, s7);
	};
	xfer(0, kPktA, 0x20);
	a.li(a0, kList);
	a.addiu(a1, zero, 1);
	sys(a, 0x77);
	a.sw(v0, 0x48, s7);
	xfer(0, kPktB, 0x40);
	a.li(a0, kList);
	a.addiu(a1, zero, 1);
	sys(a, 0x77);
	a.move(a0, v0);
	sys(a, 0x76);  // sceSifDmaStat: finished
	a.sw(v0, 0x4C, s7);
	// CTC2 FBRST with both reset bits and the 0x0C0C bits: 0x0C0C stays.
	a.li(t0, 0x0E0Eu);
	a.ctc2(t0, 28);
	a.cfc2(t1, 28);
	a.sw(t1, 0x50, s7);
	a.move(a0, zero);
	sys(a, 0x04);
	a.nop();
	std::vector<uint8_t> data(0x800, 0);
	auto put32 = [&](uint32_t at, uint32_t v) {
		for (int i = 0; i < 4; ++i) data[at - kData + uint32_t(i)] = uint8_t(v >> (8 * i));
	};
	put32(kPktA + 0, 0x20);          // psize
	put32(kPktA + 8, 0x80000002u);   // INIT_CMD
	put32(kPktA + 12, 0);            // opt 0
	put32(kPktA + 16, kRecv);        // the EE receive buffer
	put32(kPktB + 0, 0x40);
	put32(kPktB + 8, 0x80000009u);   // RPC_BIND
	put32(kPktB + 0x14, kPktB);      // pkt_addr
	put32(kPktB + 0x1C, 0x00200600u);  // client
	put32(kPktB + 0x20, rt::iop::kSidLoadFile);
	const std::vector<uint8_t> elf =
	    make_elf(kText, {ElfSeg{kText, to_bytes(a.finish()), 0, 5}, ElfSeg{kData, data, 0, 6}});
	std::string so;
	if (!prepare("sif_syscalls_fbrst", elf, {}, so)) {
		RT_CHECK(false);
		return;
	}
	rt::host::Host h;
	RT_CHECK(h.load_module(so));
	RT_CHECK(h.load_elf_bytes(elf));
	const rt::host::Stop why = h.run();
	report(h, why);
	RT_CHECK(why == rt::host::Stop::Exit);
	RT_CHECK_EQ(h.read32(kData + 0x40), rt::sif::IopSifCmd::kCmdBuf);
	RT_CHECK_EQ(h.read32(kData + 0x44), 0x1234u);
	RT_CHECK(h.read32(kData + 0x48) != 0u);           // a DMA id
	RT_CHECK_EQ(h.read32(kData + 0x4C), 0xFFFFFFFFu);  // finished
	RT_CHECK_EQ(h.read32(kData + 0x50), 0x0C0Cu);
	RT_CHECK_EQ(h.stats().sif_dma, 2u);
	RT_CHECK_EQ(h.stats().vu_fbrst, 1u);
	// RPC_END in the receive buffer.
	RT_CHECK_EQ(h.read32(kRecv + 8), 0x80000008u);
	RT_CHECK_EQ(h.read32(kRecv + 0x14), kPktB);
	RT_CHECK_EQ(h.read32(kRecv + 0x1C), 0x00200600u);
	RT_CHECK_EQ(h.read32(kRecv + 0x20), 0x80000009u);
	RT_CHECK_EQ(h.read32(kRecv + 0x24), rt::iop::kSidLoadFile);
	RT_CHECK_EQ(h.iop().binds().size(), 1u);
}

// A store into translated code through the KSEG0 mirror: the self-modifying-code event stops the
// run at the next checkpoint; the code word is unchanged; data stores stay on the fast path.
RT_TEST(smc_store) {
	Asm a(kText);
	a.label("main");
	a.li(s7, kData);
	a.addiu(t2, zero, 1);
	a.sw(t2, 0x40, s7);   // data: fast path
	a.la(t0, "main");
	a.lui(t1, 0x8000);
	a.or_(t0, t0, t1);
	a.sw(zero, 0x40, t0);  // into the code page (KSEG0 mirror of kText + 0x40)
	a.label("spin");
	a.b("spin");
	a.nop();
	for (int i = 0; i < 16; ++i) a.nop();
	a.jr(ra);
	a.nop();
	const std::vector<uint32_t> words = a.finish();
	const std::vector<uint8_t> elf =
	    make_elf(kText, {ElfSeg{kText, to_bytes(words), 0, 5}, ElfSeg{kData, std::vector<uint8_t>(0x100, 0), 0, 6}});
	std::string so;
	if (!prepare("smc_store", elf, {}, so)) {
		RT_CHECK(false);
		return;
	}
	rt::host::Host h;
	RT_CHECK(h.load_module(so));
	RT_CHECK(h.load_elf_bytes(elf));
	const rt::host::Stop why = h.run();
	report(h, why);
	RT_CHECK(why == rt::host::Stop::Smc);
	RT_CHECK_EQ(h.smc().address, 0x80000000u | (kText + 0x40));
	RT_CHECK_EQ(h.smc().size, 4);
	RT_CHECK_EQ(h.smc().value, 0);
	RT_CHECK_EQ(h.read32(kText + 0x40), words[0x10]);  // the store was not performed
	RT_CHECK_EQ(h.read32(kData + 0x40), 1);
	RT_CHECK_EQ(h.stats().slow_writes, 1);  // only the code store took the slow path
	RT_CHECK_EQ(h.stats().code_pages, 1);
	RT_CHECK(h.is_code_page(0xA0000000u | kText));
	RT_CHECK(!h.is_code_page(kData));
}

// VU0 micro mode: the EE writes a two-pair microprogram into VU0 micro memory (FTOI4 VF1, VF2
// with the E bit, then NOPs), loads VF2 with LQC2, calls VCALLMS 0 and stores VF1 with SQC2:
// the 12.4 fixed-point values of the input come back in the EE's VU0 registers.
RT_TEST(vu0_vcallms) {
	Asm a(kText);
	a.label("main");
	a.li(s7, kData);
	a.li(s6, 0x11000000u);  // VU0 micro memory
	const uint32_t prog[4] = {kVuLnop, vu_ftoi4(1, 2) | kVuE, kVuLnop, kVuUnop};  // lower word first
	for (int i = 0; i < 4; ++i) {
		a.li(t0, prog[i]);
		a.sw(t0, 4 * i, s6);
	}
	a.lqc2(2, 0x100, s7);
	a.vcallms(0);
	a.sqc2(1, 0x110, s7);
	a.move(a0, zero);
	sys(a, 0x04);
	a.nop();
	std::vector<uint8_t> data(0x200, 0);
	const float in[4] = {1.0f, 2.5f, -3.0f, 100.0f};
	std::memcpy(&data[0x100], in, sizeof in);
	const std::vector<uint8_t> elf =
	    make_elf(kText, {ElfSeg{kText, to_bytes(a.finish()), 0, 5}, ElfSeg{kData, data, 0, 6}});
	std::string so;
	if (!prepare("vu0_vcallms", elf, {}, so)) {
		RT_CHECK(false);
		return;
	}
	rt::host::Host h;
	RT_CHECK(h.load_module(so));
	RT_CHECK(h.load_elf_bytes(elf));
	const rt::host::Stop why = h.run();
	report(h, why);
	RT_CHECK(why == rt::host::Stop::Exit);
	RT_CHECK_EQ(h.stats().vu0_calls, 1u);
	RT_CHECK_EQ(h.stats().vu0_unfinished, 0u);
	RT_CHECK_EQ(h.read32(kData + 0x110), 16u);           // 1.0 * 16
	RT_CHECK_EQ(h.read32(kData + 0x114), 40u);           // 2.5 * 16
	RT_CHECK_EQ(h.read32(kData + 0x118), uint32_t(-48)); // -3.0 * 16
	RT_CHECK_EQ(h.read32(kData + 0x11C), 1600u);         // 100 * 16
}

// VU0 micro mode in place: the microprogram stores its result into VU0 data memory, which the
// EE reads back at 0x11004000 with no copy in between; two calls see one register file (the
// second adds the first's result again).
RT_TEST(vcallms_vu0_in_place) {
	Asm a(kText);
	a.label("main");
	a.li(s7, kData);
	a.li(s6, 0x11000000u);  // VU0 micro memory; data memory at 0x11004000
	const uint32_t vu_add = (kVuXyzw << 21) | (1u << 16) | (1u << 11) | (1u << 6) | 0x28u;  // ADD VF1 = VF1 + VF1
	const uint32_t prog[6] = {kVuLnop, vu_add, vu_sq(1, 0, 1), kVuUnop | kVuE, kVuLnop, kVuUnop};
	for (int i = 0; i < 6; ++i) {
		a.li(t0, prog[i]);
		a.sw(t0, 4 * i, s6);
	}
	a.lqc2(1, 0x100, s7);
	a.vcallms(0);
	a.vcallms(0);
	a.li(s6, 0x11004000u);
	a.lw(t0, 0x10, s6);
	a.sw(t0, 0x120, s7);
	a.lw(t0, 0x1C, s6);
	a.sw(t0, 0x124, s7);
	a.move(a0, zero);
	sys(a, 0x04);
	a.nop();
	std::vector<uint8_t> data(0x200, 0);
	const float in[4] = {1.0f, 2.5f, -3.0f, 100.0f};
	std::memcpy(&data[0x100], in, sizeof in);
	const std::vector<uint8_t> elf =
	    make_elf(kText, {ElfSeg{kText, to_bytes(a.finish()), 0, 5}, ElfSeg{kData, data, 0, 6}});
	std::string so;
	if (!prepare("vcallms_vu0_in_place", elf, {}, so)) {
		RT_CHECK(false);
		return;
	}
	rt::host::Host h;
	RT_CHECK(h.load_module(so));
	RT_CHECK(h.load_elf_bytes(elf));
	const rt::host::Stop why = h.run();
	report(h, why);
	RT_CHECK(why == rt::host::Stop::Exit);
	RT_CHECK_EQ(h.stats().vu0_calls, 2u);
	RT_CHECK_EQ(h.stats().vu0_unfinished, 0u);
	RT_CHECK_EQ(h.read32(kData + 0x120), fbits(4.0f));    // 1.0 * 2 * 2
	RT_CHECK_EQ(h.read32(kData + 0x124), fbits(400.0f));  // 100 * 2 * 2
}

// VU0 AOT lookup (HostConfig::vu0_aot): a table entry whose code hash matches VU0 micro memory
// runs its function (here a stub that hands the whole program to rt_vu with RC_VU1_EXIT, so the
// results stay the interpreter's); after an EE store changes the code under it, the next call
// verifies again (a new generation of micro memory), the hash fails and rt_vu runs it.
static int g_vu0_stub_calls = 0;
static int vu0_stub(RcVu1Aot* s) {
	++g_vu0_stub_calls;
	s->ee->vu0.vi[26] = 0;  // TPC: the entry pair
	return RC_VU1_EXIT;
}

RT_TEST(vcallms_vu0_aot) {
	Asm a(kText);
	a.label("main");
	a.li(s7, kData);
	a.li(s6, 0x11000000u);
	const uint32_t vu_add = (kVuXyzw << 21) | (1u << 16) | (1u << 11) | (1u << 6) | 0x28u;  // ADD VF1 = VF1 + VF1
	const uint32_t vu_mul = (vu_add & ~0x3Fu) | 0x2Au;                                       // MUL VF1 = VF1 * VF1
	const uint32_t prog[6] = {kVuLnop, vu_add, vu_sq(1, 0, 1), kVuUnop | kVuE, kVuLnop, kVuUnop};
	for (int i = 0; i < 6; ++i) {
		a.li(t0, prog[i]);
		a.sw(t0, 4 * i, s6);
	}
	a.lqc2(1, 0x100, s7);
	a.vcallms(0);
	a.vcallms(0);
	a.li(t0, vu_mul);  // an EE store into micro memory: no VIF0 MPG
	a.sw(t0, 4, s6);
	a.vcallms(0);
	a.li(s6, 0x11004000u);
	a.lw(t0, 0x10, s6);
	a.sw(t0, 0x120, s7);
	a.lw(t0, 0x1C, s6);
	a.sw(t0, 0x124, s7);
	a.move(a0, zero);
	sys(a, 0x04);
	a.nop();
	std::vector<uint8_t> data(0x200, 0);
	const float in[4] = {1.0f, 2.5f, -3.0f, 100.0f};
	std::memcpy(&data[0x100], in, sizeof in);
	const std::vector<uint8_t> elf =
	    make_elf(kText, {ElfSeg{kText, to_bytes(a.finish()), 0, 5}, ElfSeg{kData, data, 0, 6}});
	std::string so;
	if (!prepare("vcallms_vu0_aot", elf, {}, so)) {
		RT_CHECK(false);
		return;
	}
	std::vector<uint8_t> micro(0x1000, 0);
	std::memcpy(micro.data(), prog, sizeof prog);
	static const uint16_t pcs[3] = {0, 8, 16};
	const RcVu1Entry tab[1] = {{rc_vu1_code_hash(micro.data(), pcs, 3), 0, 3, pcs, &vu0_stub}};
	rt::host::HostConfig cfg;
	cfg.vu_tier = rt::vu::Tier::C;
	cfg.vu0_aot = tab;
	cfg.vu0_aot_count = 1;
	g_vu0_stub_calls = 0;
	rt::host::Host h(cfg);
	RT_CHECK(h.load_module(so));
	RT_CHECK(h.load_elf_bytes(elf));
	const rt::host::Stop why = h.run();
	report(h, why);
	RT_CHECK(why == rt::host::Stop::Exit);
	RT_CHECK_EQ(h.stats().vu0_calls, 3u);
	RT_CHECK_EQ(h.stats().vu0_aot_runs, 2u);
	RT_CHECK_EQ(h.stats().vu0_aot_exits, 2u);
	RT_CHECK_EQ(h.stats().vu0_aot_fallbacks, 1u);
	RT_CHECK_EQ(h.stats().vu0_aot_verifies, 2u);
	RT_CHECK_EQ(h.stats().vu0_unfinished, 0u);
	RT_CHECK_EQ(g_vu0_stub_calls, 2);
	RT_CHECK_EQ(h.read32(kData + 0x120), fbits(16.0f));      // (1 * 2 * 2)^2
	RT_CHECK_EQ(h.read32(kData + 0x124), fbits(160000.0f));  // (100 * 2 * 2)^2
}

// Direct VU0 calls (RcHostApi::vu0_direct, translator 0.4.3) and their invalidation. The stub
// stands for a translated function that ends at the E bit: it counts in VI1, leaves a deferred
// MAC record and scribbles on VF0, so the direct path's flag flush and VF0 contract show. The
// first VCALLMS goes through the host (verify, run, arm); the next ones are direct calls from
// the EE module. Every change of VU0 micro memory sends the next call through the host again
// and re-verifies: an EE store (of the same word), a VIF0 MPG of the same code, then a VIF0 MPG
// of other code, after which the hash no longer matches and rt_vu runs the program.
static int g_vu0_end_calls = 0;
static int vu0_end_stub(RcVu1Aot* s) {
	++g_vu0_end_calls;
	RcVu0& r = s->ee->vu0;
	r.vi[1] = (r.vi[1] + 1u) & 0xFFFFu;
	r.vf[0].lo = 0x1234u;
	s->pend.valid = 1u;
	s->pend.dest = 0xFu;
	s->pend.w[0] = 0u;           // x: Z
	s->pend.w[1] = 0x3F800000u;  // y: nothing
	s->pend.w[2] = 0xBF800000u;  // z: S
	s->pend.w[3] = 0x7F7FFFFFu;  // w: O (the clamp's FLT_MAX)
	s->cycles += 7;
	r.vi[26] = 0x20u;            // TPC past the E pair's delay slot
	return RC_VU1_END;
}

RT_TEST(vcallms_vu0_direct) {
	namespace vc = rt::vif::cmd;
	const uint32_t vu_add = (kVuXyzw << 21) | (1u << 16) | (1u << 11) | (1u << 6) | 0x28u;  // ADD VF1 = VF1 + VF1
	const uint32_t vu_mul = (vu_add & ~0x3Fu) | 0x2Au;                                       // MUL VF1 = VF1 * VF1
	const uint32_t prog[6] = {kVuLnop, vu_add, vu_sq(1, 0, 1), kVuUnop | kVuE, kVuLnop, kVuUnop};
	constexpr uint32_t kChain0 = 0x400, kChain1 = 0x500;  // VIF0 chains: MPG of prog; MPG with MUL
	Asm a(kText);
	a.label("main");
	a.li(s7, kData);
	a.li(s6, 0x11000000u);
	for (int i = 0; i < 6; ++i) {  // six EE stores into micro memory
		a.li(t0, prog[i]);
		a.sw(t0, 4 * i, s6);
	}
	a.lqc2(1, 0x100, s7);
	a.vcallms(0);            // 1: through the host; verified, armed
	a.vcallms(0);            // 2, 3: direct
	a.vcallms(0);
	a.cfc2(t0, 17);          // MAC after a direct call
	a.sw(t0, 0x130, s7);
	a.sqc2(0, 0x140, s7);    // VF0 after a direct call
	a.li(t0, prog[0]);
	a.sw(t0, 0, s6);         // the same word again: a change all the same
	a.vcallms(0);            // 4: host, verified again
	a.vcallms(0);            // 5: direct
	for (uint32_t ch : {kChain0, kChain1}) {
		const std::string poll = ch == kChain0 ? "poll0" : "poll1";
		a.li(t0, RT_DMAC_CH_VIF0);
		a.li(t1, kData + ch);
		a.sw(t1, RT_DMAC_TADR, t0);
		a.sw(zero, RT_DMAC_QWC, t0);
		a.addiu(t1, zero, RT_DMAC_CHCR_DIR | (RT_DMAC_MODE_CHAIN << RT_DMAC_CHCR_MOD_SHIFT) | RT_DMAC_CHCR_STR);
		a.sw(t1, RT_DMAC_CHCR, t0);
		a.label(poll);
		a.lw(t1, RT_DMAC_CHCR, t0);
		a.andi(t1, t1, RT_DMAC_CHCR_STR);
		a.bne(t1, zero, poll);
		a.nop();
		a.vcallms(0);        // 6 / 8: host (verified; the second time the hash fails: rt_vu)
		a.vcallms(0);        // 7: direct / 9: rt_vu again, no new verify
	}
	a.li(s6, 0x11004000u);
	a.lw(t0, 0x1C, s6);      // VF1.w as rt_vu's SQ left it (the stub leaves VF1 alone)
	a.sw(t0, 0x124, s7);
	a.move(a0, zero);
	sys(a, 0x04);
	a.nop();
	std::vector<uint8_t> data(0x600, 0);
	const float in[4] = {1.0f, 2.5f, -3.0f, 100.0f};
	std::memcpy(&data[0x100], in, sizeof in);
	for (uint32_t ch : {kChain0, kChain1}) {
		std::vector<uint32_t> w;
		w.push_back(rt::vif::code(vc::kMpg, 3, 0));
		for (int i = 0; i < 6; ++i) w.push_back(ch == kChain1 && i == 1 ? vu_mul : prog[i]);
		while (w.size() % 4) w.push_back(rt::vif::code(vc::kNop));
		const uint32_t qwc = uint32_t(w.size() / 4);
		put_qw(data, ch, rt_dmac_tag(1, qwc, 0, 0), 0);  // CNT
		for (size_t i = 0; i < w.size(); ++i)
			for (int b = 0; b < 4; ++b) data[ch + 16 + i * 4 + size_t(b)] = uint8_t(w[i] >> (8 * b));
		put_qw(data, ch + 16 + qwc * 16, rt_dmac_tag(7, 0, 0, 0), 0);  // END
	}
	const std::vector<uint8_t> elf =
	    make_elf(kText, {ElfSeg{kText, to_bytes(a.finish()), 0, 5}, ElfSeg{kData, data, 0, 6}});
	std::string so;
	if (!prepare("vcallms_vu0_direct", elf, {}, so)) {
		RT_CHECK(false);
		return;
	}
	std::vector<uint8_t> micro(0x1000, 0);
	std::memcpy(micro.data(), prog, sizeof prog);
	static const uint16_t pcs[3] = {0, 8, 16};
	const RcVu1Entry tab[1] = {{rc_vu1_code_hash(micro.data(), pcs, 3), 0, 3, pcs, &vu0_end_stub}};
	rt::host::HostConfig cfg;
	cfg.vu_tier = rt::vu::Tier::C;
	cfg.vu0_aot = tab;
	cfg.vu0_aot_count = 1;
	g_vu0_end_calls = 0;
	rt::host::Host h(cfg);
	RT_CHECK(h.load_module(so));
	RT_CHECK(h.load_elf_bytes(elf));
	const uint64_t fp_before = rt::vu::Vu1::fp_mode_enter();
	rt::vu::Vu1::fp_mode_leave(fp_before);
	const rt::host::Stop why = h.run();
	const uint64_t fp_after = rt::vu::Vu1::fp_mode_enter();
	rt::vu::Vu1::fp_mode_leave(fp_after);
	report(h, why);
	RT_CHECK(why == rt::host::Stop::Exit);
	RT_CHECK_EQ(fp_after, fp_before);  // the host's FP mode is back after the run
	const auto& st = h.stats();
	RT_CHECK_EQ(st.vu0_calls, 9u);
	RT_CHECK_EQ(st.vu0_direct_calls, 4u);  // calls 2, 3, 5, 7
	RT_CHECK_EQ(st.vu0_aot_runs, 7u);
	RT_CHECK_EQ(st.vu0_aot_fallbacks, 2u);
	RT_CHECK_EQ(st.vu0_aot_verifies, 4u);  // calls 1, 4, 6, 8
	RT_CHECK_EQ(st.vu0_code_changes, 9u);  // 7 EE stores, 2 MPGs
	RT_CHECK_EQ(st.vu0_mpgs, 2u);
	RT_CHECK_EQ(st.vu0_unfinished, 0u);
	RT_CHECK_EQ(g_vu0_end_calls, 7);
	RT_CHECK_EQ(h.ctx().vu0.vi[1] & 0xFFFFu, 7u);
	RT_CHECK_EQ(h.read32(kData + 0x130), 0x1028u);  // MAC: Z on x, S on z, O on w
	RT_CHECK_EQ(h.read32(kData + 0x140), 0u);       // VF0 = (0, 0, 0, 1)
	RT_CHECK_EQ(h.read32(kData + 0x14C), fbits(1.0f));
	RT_CHECK_EQ(h.read32(kData + 0x124), fbits(100000000.0f));  // calls 8, 9 on rt_vu: (100^2)^2
}

// Data sharing the last code page (a data segment that starts right after the code, as in many
// game ELFs): stores there take the slow path and are performed; they are not code stores.
RT_TEST(code_page_data_store) {
	Asm a(kText);
	a.label("main");
	a.la(s7, "tail");
	a.addiu(t0, zero, 0x5A);
	a.sw(t0, 0, s7);
	a.lw(t1, 0, s7);
	a.move(a0, t1);
	sys(a, 0x04);  // Exit(0x5A)
	a.nop();
	a.label("tail");
	const std::vector<uint32_t> words = a.finish();
	const uint32_t tail = kText + uint32_t(words.size()) * 4u;
	const std::vector<uint8_t> elf =
	    make_elf(kText, {ElfSeg{kText, to_bytes(words), 0, 5}, ElfSeg{tail, std::vector<uint8_t>(0x40, 0), 0, 6}});
	std::string so;
	if (!prepare("code_page_data_store", elf, {}, so)) {
		RT_CHECK(false);
		return;
	}
	rt::host::Host h;
	RT_CHECK(h.load_module(so));
	RT_CHECK(h.load_elf_bytes(elf));
	const rt::host::Stop why = h.run();
	report(h, why);
	RT_CHECK(why == rt::host::Stop::Exit);
	RT_CHECK_EQ(h.exit_code(), 0x5A);
	RT_CHECK_EQ(h.read32(tail), 0x5Au);
	RT_CHECK(h.is_code_page(tail));
	RT_CHECK(!h.is_code_addr(tail, 4));
	RT_CHECK(h.is_code_addr(kText, 4));
}

// LoadExecPS2 replaces the module: program A calls it with one argument; program B (another
// module, another ELF) boots with argv = {name, arg}, A's RAM is gone, B exits with 7. A module
// paired with the wrong ELF is refused.
RT_TEST(load_exec) {
	namespace sc = rt::kernel::sc;
	Asm a(kText);
	a.label("main");
	a.li(s7, kData);
	a.move(a0, s7);             // "B.ELF"
	a.addiu(a1, zero, 1);
	a.addiu(a2, s7, 0x20);      // argv = {"hi"}
	sys(a, 6);                  // LoadExecPS2
	a.sw(v0, 0x40, s7);         // only when it failed
	a.addiu(a0, zero, 9);
	sys(a, sc::kExit);
	a.nop();
	std::vector<uint8_t> da(0x100, 0);
	std::memcpy(da.data(), "B.ELF", 6);
	std::memcpy(da.data() + 0x10, "hi", 3);
	da[0x20] = uint8_t(kData + 0x10);
	da[0x21] = uint8_t((kData + 0x10) >> 8);
	da[0x22] = uint8_t((kData + 0x10) >> 16);
	const std::vector<uint8_t> elf_a =
	    make_elf(kText, {ElfSeg{kText, to_bytes(a.finish()), 0, 5}, ElfSeg{kData, da, 0, 6}});

	Asm b(kText2);
	b.label("main");
	b.li(s7, kData2);
	b.sw(a0, 0, s7);
	b.lw(t0, 4, a1);   // argv[1]
	b.lbu(t1, 0, t0);
	b.sw(t1, 4, s7);
	b.lw(t0, 0, a1);   // argv[0]
	b.lbu(t1, 0, t0);
	b.sw(t1, 8, s7);
	b.addiu(a0, zero, 7);
	sys(b, sc::kExit);
	b.nop();
	const std::vector<uint8_t> elf_b =
	    make_elf(kText2, {ElfSeg{kText2, to_bytes(b.finish()), 0, 5}, ElfSeg{kData2, {}, 0x100, 6}});

	std::string so_a, so_b;
	if (!prepare("load_exec_a", elf_a, {}, so_a) || !prepare("load_exec_b", elf_b, {}, so_b)) {
		RT_CHECK(false);
		return;
	}
	{
		rt::host::Host bad;
		RT_CHECK(bad.load_module(so_a));
		RT_CHECK(bad.load_elf_bytes(elf_b));
		RT_CHECK(bad.run() == rt::host::Stop::Fatal);
		RT_CHECK(bad.error().find("elf_sha256") != std::string::npos);
	}
	rt::host::HostConfig cfg;
	std::string asked;
	cfg.exec = [&](const std::string& name, rt::host::ExecImage& out) {
		asked = name;
		if (name != "B.ELF") return false;
		out.module_path = so_b;
		out.elf = elf_b;
		return true;
	};
	rt::host::Host h(cfg);
	RT_CHECK(h.load_module(so_a));
	RT_CHECK(h.load_elf_bytes(elf_a));
	const rt::host::Stop why = h.run();
	report(h, why);
	RT_CHECK(why == rt::host::Stop::Exit);
	RT_CHECK_EQ(h.exit_code(), 7);
	RT_CHECK(asked == "B.ELF");
	RT_CHECK_EQ(h.stats().execs, 1);
	RT_CHECK_EQ(h.read32(kData2 + 0), 2);              // argc = {name, "hi"}
	RT_CHECK_EQ(h.read32(kData2 + 4), uint32_t('h'));
	RT_CHECK_EQ(h.read32(kData2 + 8), uint32_t('B'));
	RT_CHECK_EQ(h.read32(kData), 0);                   // A's data is gone
	RT_CHECK(!h.is_code_page(kText));                  // A's code pages are no longer protected
	RT_CHECK(h.is_code_page(kText2));
}

// Function overrides (translator 0.5.0, TRANSLATOR.md 4.11): Host::set_override binds a host
// function to the module's slot; it replaces f on a JAL and a JALR, runs with the host's FP mode,
// and Host::call_translated runs the translated f from inside it.
RT_TEST(function_override) {
	namespace sc = rt::kernel::sc;
	Asm a(kText);
	a.label("main");
	a.li(s7, kData);
	a.addiu(a0, zero, 3);
	a.jal("f");
	a.nop();
	a.sw(v0, 0x00, s7);
	a.addiu(a0, zero, 4);
	a.la(t9, "f");
	a.jalr(ra, t9);
	a.nop();
	a.sw(v0, 0x04, s7);
	a.move(a0, zero);
	sys(a, sc::kExit);
	a.nop();
	a.label("f");  // f(a0) = a0 + 100
	a.jr(ra);
	a.addiu(v0, a0, 100);
	const std::vector<uint8_t> elf =
	    make_elf(kText, {ElfSeg{kText, to_bytes(a.finish()), 0, 5}, ElfSeg{kData, std::vector<uint8_t>(16, 0), 0x100, 6}});
	const uint32_t f = a.addr("f");
	std::string so;
	if (!prepare("function_override", elf, {f}, so, {f})) {
		RT_CHECK(false);
		return;
	}
	for (int mode = 0; mode < 3; ++mode) {  // 0: replaced, 1: declined, 2: the translated f inside
		rt::host::Host h;
		RT_CHECK(!h.set_override(f, [](RcEe*, uint32_t) { return 1; }));  // no module yet: no slot
		RT_CHECK(h.load_module(so));
		RT_CHECK(h.override_bound(f));
		RT_CHECK(!h.set_override(f + 4, [](RcEe*, uint32_t) { return 0; }));
		RT_CHECK(h.set_override(f + 4, nullptr) == false);
		RT_CHECK(h.set_override(f, [&h, mode, f](RcEe* c, uint32_t depth) {
			if (mode == 1) return 1;
			if (mode == 2) {
				if (!h.call_translated(c, f, depth)) return 0;
				c->gpr[2].lo += 1000u;
				return 0;
			}
			c->gpr[2].lo = 7u * c->gpr[4].lo;
			return 0;
		}));
		RT_CHECK(h.load_elf_bytes(elf));
		const rt::host::Stop why = h.run();
		report(h, why);
		RT_CHECK(why == rt::host::Stop::Exit);
		RT_CHECK_EQ(h.override_calls(f), 2u);
		const uint32_t want0[3] = {21u, 103u, 1103u}, want1[3] = {28u, 104u, 1104u};
		RT_CHECK_EQ(h.read32(kData + 0x00), want0[mode]);
		RT_CHECK_EQ(h.read32(kData + 0x04), want1[mode]);
	}
}

// O5b, the incremental snapshot ring: a loop stores its counter on one of 1,024 pages chosen by the
// counter (4 MiB), at a small quantum (tens of stores between checkpoints). Every checkpoint saves
// into an 8-slot ring of save_state_ring snapshots and notes the RAM's hash at that guest time;
// loads of 7, 1, 3 and 5 snapshots back and one whole snapshot (which empties the ring) follow.
// Right after each load and at every checkpoint of the re-run, RAM equals the first pass's at the
// same guest time.
RT_TEST(snapshot_ring) {
	Asm a(kText);
	a.label("main");
	a.li(s7, kData);
	a.li(s6, 0x00400000u);
	a.label("loop");
	a.lw(t0, 0, s7);
	a.addiu(t0, t0, 1);
	a.sw(t0, 0, s7);
	a.sll(t1, t0, 5);
	a.addu(t1, t1, t0);  // counter * 33
	a.andi(t1, t1, 0x3ff);
	a.sll(t1, t1, 12);
	a.addu(t1, t1, s6);
	a.sw(t0, 0x10, t1);
	a.b("loop");
	a.nop();
	const std::vector<uint8_t> elf =
	    make_elf(kText, {ElfSeg{kText, to_bytes(a.finish()), 0, 5}, ElfSeg{kData, std::vector<uint8_t>(16, 0), 0x100, 6}});
	std::string so;
	if (!prepare("snapshot_ring", elf, {}, so)) {
		RT_CHECK(false);
		return;
	}
	rt::host::HostConfig cfg;
	cfg.track_ram = true;
	cfg.quantum = 1 << 12;
	rt::host::Host* hp = nullptr;
	using Snap = std::shared_ptr<const rt::host::Host::Snapshot>;
	std::vector<Snap> ring(8);
	Snap whole;
	std::map<uint64_t, uint64_t> hash_at;  // guest time -> RAM hash, first pass
	auto ram_hash = [&hp] {
		uint32_t n = 0;
		const uint8_t* r = rt_mem_region(hp->mem(), RT_MEM_RAM, &n);
		uint64_t x = 1469598103934665603ull;
		for (uint32_t i = 0; i < n; i += 8) {
			uint64_t w;
			std::memcpy(&w, r + i, 8);
			x = (x ^ w) * 1099511628211ull;
		}
		return x;
	};
	int calls = 0, saves = 0, loads = 0, compared = 0, differ = 0;
	uint64_t k = 0;  // ring saves made
	struct Step {
		int at;
		int back;  // snapshots back; -1: the whole snapshot
	};
	const Step steps[] = {{40, 7}, {60, 1}, {80, 3}, {100, -1}, {130, 5}};
	cfg.on_checkpoint = [&]() -> bool {
		rt::host::Host& h = *hp;
		if (h.kernel().in_handler()) return false;
		++calls;
		const uint64_t now = h.time().now();
		const uint64_t hx = ram_hash();
		auto it = hash_at.find(now);
		if (it == hash_at.end()) hash_at[now] = hx;
		else {
			++compared;
			differ += it->second != hx ? 1 : 0;
		}
		for (const Step& st : steps) {
			if (calls != st.at) continue;
			const rt::host::Host::Snapshot* to = nullptr;
			if (st.back < 0) to = whole.get();
			else {
				const size_t slot = size_t((k - 1 - uint64_t(st.back)) % ring.size());
				to = ring[slot].get();
				RT_CHECK(to && h.ring_holds(*to));
			}
			if (!to) return true;
			RT_CHECK(h.load_state(*to));
			++loads;
			// Back at the snapshot's point: RAM as it was there.
			const auto w = hash_at.find(h.time().now());
			RT_CHECK(w != hash_at.end() && w->second == ram_hash());
			if (st.back >= 0) k -= uint64_t(st.back);  // the later ring snapshots are gone
			else k = 0;
			return false;  // the guest code unwinds; the next checkpoint follows the snapshot's
		}
		if (calls == 90) whole = h.save_state();
		Snap& slot = ring[k % ring.size()];
		slot = h.save_state_ring(std::move(slot));
		RT_CHECK(slot != nullptr);
		++k;
		++saves;
		return calls >= 160;
	};
	rt::host::Host h(cfg);
	hp = &h;
	RT_CHECK(h.tracks_ram());
	RT_CHECK(h.load_module(so));
	RT_CHECK(h.load_elf_bytes(elf));
	const rt::host::Stop why = h.run();
	report(h, why);
	RT_CHECK(why == rt::host::Stop::Limit);
	RT_CHECK_EQ(loads, 5);
	RT_CHECK(compared >= 7 + 1 + 3 + 5);
	RT_CHECK_EQ(differ, 0);
	RT_CHECK(h.ring() != nullptr);
	if (h.ring()) {
		RT_CHECK_EQ(h.ring()->stats().full_saves, 2u);  // the first and the one after the whole load
		RT_CHECK(h.ring()->stats().pages_saved > 0);
		RT_CHECK(h.ring()->stats().pages_saved < uint64_t(saves) * 100u);  // pages, not all of RAM
	}
	// Not without track_ram.
	rt::host::Host plain;
	RT_CHECK(!plain.tracks_ram());
}


// ---- sim_golden: the simulation's CI canary, without the disc ------------------------------------
//
// Three programs of ours run to their end: the thread, VBLANK and DMA program above, the VIF1/VU1
// program above and a float program (below: the COP1 operations with the ACC over a table of
// edge values, then VU0 macro mode's FMAC, divide unit and conversions), each translated and
// compiled with the translator's headers and module_flags.txt as a game module is. The machine's
// guest state at the end (EE RAM, scratchpad, VU0/VU1 code and data, the GS privileged block, the
// EE registers without pc and the host's transfer note, the guest clock, the GS writes' hash) is
// hashed per program and compared with runtime/host/tests/sim_golden.txt, which names the version
// table (rt_host/sim_version.h) the hashes were recorded under:
//   same table, another hash   the simulation changed while the table did not: an accidental
//                              change (or raise a component's version: a deliberate one)
//   another table              recorded again: RT_SIM_GOLDEN_WRITE=1 rt_host_tests sim_golden
// The hashes are integer arithmetic over little-endian words: equal on every host (the cross-play
// premise; a Linux/x86_64 CI run that differs from the Mac's recording is a cross-platform bug).

namespace {

constexpr uint32_t kGoldenPrograms = 1;  // raise when the programs below change (then record again)

constexpr int kFValues = 0x000, kFVectors = 0x080, kFOut = 0x100;
constexpr int kFN = 12;  // table entries
constexpr uint32_t kFDataSize = 0x2000;

// The float program's data: kFN single-precision bit patterns (normals, the largest finite value,
// a denormal, negative zero, a PS2 "infinity" pattern, odd mantissas) and three VU0 vectors.
std::vector<uint8_t> float_data() {
	std::vector<uint8_t> d(kFDataSize, 0);
	const uint32_t v[kFN] = {0x3f800000u, 0xbfc00000u, 0x40490fdbu, 0x7f7fffffu, 0x00400000u, 0x80000000u,
	                         0x7f800000u, 0x3eaaaaabu, 0xc2f6e979u, 0x00800000u, 0x4b7fffffu, 0x3f7fffffu};
	for (int i = 0; i < kFN; ++i)
		for (int b = 0; b < 4; ++b) d[size_t(kFValues + 4 * i + b)] = uint8_t(v[i] >> (8 * b));
	const uint32_t vec[3][4] = {{0x3f800000u, 0x40000000u, 0xc0400000u, 0x3e800000u},
	                            {0x40490fdbu, 0x3f000000u, 0x7f7fffffu, 0xbf800000u},
	                            {0x41200000u, 0x00400000u, 0x40800000u, 0x3eaaaaabu}};
	for (int r = 0; r < 3; ++r)
		for (int i = 0; i < 4; ++i)
			for (int b = 0; b < 4; ++b) d[size_t(kFVectors + 16 * r + 4 * i + b)] = uint8_t(vec[r][i] >> (8 * b));
	return d;
}

void float_program(Asm& a) {
	auto fop = [&a](unsigned funct, unsigned fd, unsigned fs, unsigned ft) { a.w(R(0x11, 0x10, ft, fs, fd, funct)); };
	a.label("main");
	a.li(s7, kData);
	a.li(s5, kData + kFOut);
	a.move(s0, zero);
	a.label("iloop");
	a.addu(t0, s7, s0);
	a.lwc1(1, kFValues, t0);
	a.move(s1, zero);
	a.label("jloop");
	a.addu(t1, s7, s1);
	a.lwc1(2, kFValues, t1);
	fop(0x00, 3, 1, 2);  // add.s
	a.swc1(3, 0, s5);
	fop(0x01, 3, 1, 2);  // sub.s
	a.swc1(3, 4, s5);
	fop(0x02, 3, 1, 2);  // mul.s
	a.swc1(3, 8, s5);
	fop(0x03, 3, 1, 2);  // div.s
	a.swc1(3, 12, s5);
	fop(0x18, 0, 1, 2);  // adda.s: ACC = f1 + f2
	fop(0x1c, 3, 1, 2);  // madd.s: f3 = ACC + f1 * f2
	a.swc1(3, 16, s5);
	fop(0x1d, 3, 2, 1);  // msub.s: f3 = ACC - f2 * f1
	a.swc1(3, 20, s5);
	fop(0x28, 3, 1, 2);  // max.s
	a.swc1(3, 24, s5);
	fop(0x16, 3, 1, 2);  // rsqrt.s: f1 / sqrt(f2)
	a.swc1(3, 28, s5);
	a.c_lt_s(1, 2);  // the condition bit, kept in FCR31 (and the flags of the operations above)
	a.addiu(s5, s5, 32);
	a.addiu(s1, s1, 4);
	a.slti(t2, s1, kFN * 4);
	a.bne(t2, zero, "jloop");
	a.nop();
	fop(0x04, 3, 0, 1);  // sqrt.s f3 = sqrt(f1)
	a.swc1(3, 0, s5);
	fop(0x24, 4, 1, 0);  // cvt.w.s
	a.swc1(4, 4, s5);
	fop(0x07, 3, 1, 0);  // neg.s
	a.swc1(3, 8, s5);
	fop(0x29, 3, 1, 4);  // min.s against the converted word's bits
	a.swc1(3, 12, s5);
	a.addiu(s5, s5, 16);
	a.addiu(s0, s0, 4);
	a.slti(t2, s0, kFN * 4);
	a.bne(t2, zero, "iloop");
	a.nop();
	// VU0 macro mode.
	a.li(t0, kData + kFVectors);
	a.lqc2(1, 0, t0);
	a.lqc2(2, 16, t0);
	a.lqc2(3, 32, t0);
	constexpr unsigned X = Asm::kXYZW;
	a.vfm(Asm::kFMul, X, 4, 1, 2);   // vf4 = vf1 * vf2
	a.vfm(Asm::kFAdd, X, 5, 4, 3);   // vf5 = vf4 + vf3
	a.vfma(Asm::kFMul, X, 1, 2);     // ACC = vf1 * vf2
	a.vfm(Asm::kFMadd, X, 6, 3, 2);  // vf6 = ACC + vf3 * vf2
	a.vdiv(1, 0, 2, 1);              // Q = vf1.x / vf2.y
	a.vwaitq();
	a.vfm_q(Asm::kFMul, X, 7, 1);    // vf7 = vf1 * Q
	a.vsqrt(3, 2);                   // Q = sqrt(vf3.z)
	a.vwaitq();
	a.vfm_q(Asm::kFAdd, X, 8, 2);    // vf8 = vf2 + Q
	a.vrsqrt(1, 3, 2, 0);            // Q = vf1.w / sqrt(vf2.x)
	a.vwaitq();
	a.vfm_q(Asm::kFMul, X, 9, 3);    // vf9 = vf3 * Q
	a.vftoi(4, X, 10, 5);            // vf10 = FTOI4(vf5)
	a.vopmula(Asm::kX | Asm::kY | Asm::kZ, 1, 2);
	a.vopmsub(Asm::kX | Asm::kY | Asm::kZ, 11, 2, 1);  // vf11 = the outer product's second half
	for (unsigned r = 4; r <= 11; ++r) a.sqc2(r, int(16 * (r - 4)), s5);
	a.move(a0, zero);
	a.addiu(v1, zero, static_cast<int>(rt::kernel::sc::kExit));
	a.syscall();
	a.label("hang");
	a.b("hang");
	a.nop();
}

// The guest state at the end of a run (see above).
uint64_t golden_hash(rt::host::Host& h) {
	uint64_t x = 0xcbf29ce484222325ull;
	auto mix = [&x](const void* p, size_t n) {
		const auto* b = static_cast<const uint8_t*>(p);
		size_t i = 0;
		for (; i + 8 <= n; i += 8) {
			uint64_t w;
			std::memcpy(&w, b + i, 8);
			x = (x ^ w) * 0x100000001b3ull;
		}
		for (; i < n; ++i) x = (x ^ b[i]) * 0x100000001b3ull;
	};
	for (const RtMemRegion r : {RT_MEM_RAM, RT_MEM_SPR, RT_MEM_VU0_CODE, RT_MEM_VU0_DATA, RT_MEM_VU1_CODE, RT_MEM_VU1_DATA,
	                            RT_MEM_GSPRIV}) {
		uint32_t n = 0;
		const uint8_t* p = rt_mem_region(h.mem(), r, &n);
		if (p) mix(p, n);
		mix(&n, sizeof n);
	}
	RcEe c;
	std::memcpy(&c, &h.ctx(), sizeof c);
	c.pc = 0;
	c.xfer_from = 0;
	mix(&c, offsetof(RcEe, vtab_r));
	const uint64_t tail[3] = {h.time().now(), h.sink().writes, h.sink().hash};
	mix(tail, sizeof tail);
	return x;
}

// Runs one program to its exit; 0 when it cannot.
uint64_t golden_run(const std::string& name, const std::vector<uint8_t>& elf, const std::vector<uint32_t>& extra) {
	std::string so;
	if (!prepare(name, elf, extra, so)) return 0;
	rt::host::Host h;
	if (!h.load_module(so) || !h.load_elf_bytes(elf)) {
		std::fprintf(stderr, "%s: host: %s\n", name.c_str(), h.error().c_str());
		return 0;
	}
	const rt::host::Stop why = h.run();
	if (why != rt::host::Stop::Exit || h.exit_code() != 0) {
		report(h, why);
		return 0;
	}
	return golden_hash(h);
}

}  // namespace

RT_TEST(sim_golden) {
	std::map<std::string, uint64_t> got;
	{
		Asm a(kText);
		program(a);
		std::vector<Want> want;
		const std::vector<uint8_t> data = make_data(want);
		const std::vector<uint8_t> elf =
		    make_elf(kText, {ElfSeg{kText, to_bytes(a.finish()), 0, 5}, ElfSeg{kData, data, 0, 6}});
		got["threads"] = golden_run("golden_threads", elf, {a.addr("vblank"), a.addr("dmac"), a.addr("worker")});
	}
	{
		Asm a(kText);
		vu_program(a);
		std::vector<Want> want;
		const std::vector<uint8_t> data = make_vu_data(want);
		got["vu"] = golden_run("golden_vu", make_elf(kText, {ElfSeg{kText, to_bytes(a.finish()), 0, 5}, ElfSeg{kData, data, 0, 6}}), {});
	}
	{
		Asm a(kText);
		float_program(a);
		got["float"] =
		    golden_run("golden_float", make_elf(kText, {ElfSeg{kText, to_bytes(a.finish()), 0, 5}, ElfSeg{kData, float_data(), 0, 6}}), {});
	}
	for (const auto& [k, v] : got) RT_CHECK(v != 0);

	const uint64_t table = rt::host::sim::table_fingerprint();
	char line[96];
	std::string text = "# SPDX-License-Identifier: GPL-3.0-or-later\n"
	                   "# rt_host.sim_golden's state hashes (the simulation's CI canary): numbers only. Written by\n"
	                   "# RT_SIM_GOLDEN_WRITE=1 build/runtime/host/rt_host_tests sim_golden; tools/sim_lock.py checks\n"
	                   "# that `table` is the version table's of runtime/host/include/rt_host/sim_version.h.\n";
	std::snprintf(line, sizeof line, "table 0x%016llx\nprograms %u\n", (unsigned long long)table, kGoldenPrograms);
	text += line;
	for (const auto& [k, v] : got) {
		std::snprintf(line, sizeof line, "%s 0x%016llx\n", k.c_str(), (unsigned long long)v);
		text += line;
	}
	const char* w = std::getenv("RT_SIM_GOLDEN_WRITE");
	if (w && std::string(w) == "1") {
		std::ofstream o(RT_HOST_SIM_GOLDEN, std::ios::binary | std::ios::trunc);
		o << text;
		RT_CHECK(bool(o));
		std::fprintf(stderr, "sim_golden: written %s\n%s", RT_HOST_SIM_GOLDEN, text.c_str());
		return;
	}
	// The recorded file.
	std::map<std::string, uint64_t> rec;
	{
		std::ifstream in(RT_HOST_SIM_GOLDEN);
		std::string l;
		while (std::getline(in, l)) {
			if (l.empty() || l[0] == '#') continue;
			const size_t sp = l.find(' ');
			if (sp != std::string::npos) rec[l.substr(0, sp)] = std::strtoull(l.c_str() + sp + 1, nullptr, 0);
		}
	}
	const bool same_table = rec.count("table") && rec["table"] == table && rec.count("programs") &&
	                        rec["programs"] == kGoldenPrograms;
	if (!same_table) {
		std::fprintf(stderr,
		             "sim_golden: %s was recorded under another version table or other programs (table 0x%016llx "
		             "programs %u now: %s); record it again with RT_SIM_GOLDEN_WRITE=1 rt_host_tests sim_golden:\n%s",
		             RT_HOST_SIM_GOLDEN, (unsigned long long)table, kGoldenPrograms,
		             rt::host::sim::table_text().c_str(), text.c_str());
		RT_CHECK(same_table);
		return;
	}
	for (const auto& [k, v] : got) {
		const bool ok = rec.count(k) && rec[k] == v;
		if (!ok)
			std::fprintf(stderr,
			             "sim_golden: %s: the state hash 0x%016llx differs from the recorded 0x%016llx under the same "
			             "version table: the simulation changed by accident, or deliberately without raising a "
			             "component's version in rt_host/sim_version.h\n",
			             k.c_str(), (unsigned long long)v, (unsigned long long)(rec.count(k) ? rec[k] : 0));
		RT_CHECK(ok);
	}
}

RT_TEST_MAIN()
