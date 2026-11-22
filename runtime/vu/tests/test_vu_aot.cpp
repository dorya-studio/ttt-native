// SPDX-License-Identifier: GPL-3.0-or-later
//
// VU AOT differential tests: synthetic VU1 and VU0 programs (generated data only) are
// translated by rc-vucodegen, compiled with clang into a module under this build folder's
// test-work/, loaded, and run against rt_vu's Tier C interpreter from the same state. Every
// register, data memory, every XGKICK packet and the cycle count must be equal.
#include <algorithm>
#include <clocale>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include "rt_os/os.h"
#include "rt_test.h"
#include "rt_vu/vu.h"
#include "vucodegen/vucodegen.h"
#if defined(RT_VU_GPU_METAL)
#include "vu0_gpu.h"
#include "vu_gpu.h"
#endif

using namespace rt::vu;
using rt::gif::Qword;

#define CHECK RT_CHECK
#define CHECK_EQ RT_CHECK_EQ

namespace {

constexpr uint32_t kE = 1u << 30, kI = 1u << 31;
constexpr uint32_t up(uint32_t op, uint32_t dest, uint32_t ft, uint32_t fs, uint32_t fd) {
	return (dest << 21) | (ft << 16) | (fs << 11) | (fd << 6) | op;
}
constexpr uint32_t upfd(uint32_t row, uint32_t col, uint32_t dest, uint32_t ft, uint32_t fs) {
	return (dest << 21) | (ft << 16) | (fs << 11) | (row << 6) | 0x3c | col;
}
constexpr uint32_t UNOP = upfd(0x0b, 3, 0, 0, 0);
constexpr uint32_t LNOP = 0x8000033cu;
constexpr uint32_t lo7(uint32_t op7, uint32_t dest, uint32_t it, uint32_t is, int32_t imm11) {
	return (op7 << 25) | (dest << 21) | (it << 16) | (is << 11) | (uint32_t(imm11) & 0x7ff);
}
constexpr uint32_t t3(uint32_t idx, uint32_t dest, uint32_t ft, uint32_t fs) {
	return 0x80000000u | (dest << 21) | (ft << 16) | (fs << 11) | ((idx >> 2) << 6) | 0x3c | (idx & 3);
}
constexpr uint32_t iaddiu(uint32_t it, uint32_t is, uint32_t imm) {
	return (0x08u << 25) | ((imm >> 11) << 21) | (it << 16) | (is << 11) | (imm & 0x7ff);
}
constexpr uint32_t isubiu(uint32_t it, uint32_t is, uint32_t imm) { return iaddiu(it, is, imm) | (1u << 25); }

struct Host : VuHost {
	std::vector<std::vector<Qword>> kicks;
	uint32_t top = 0x123, itop = 0x45;
	void xgkick(const Qword* q, size_t n) override { kicks.emplace_back(q, q + n); }
	uint32_t vif_top() override { return top; }
	uint32_t vif_itop() override { return itop; }
};

struct Prog {
	std::vector<uint32_t> words;  // lo, hi per pair
	std::vector<uint32_t> entries{0};
	void pair(uint32_t hi, uint32_t lo) {
		words.push_back(lo);
		words.push_back(hi);
	}
	uint32_t n() const { return uint32_t(words.size() / 2); }
	// The unit's micro image: the pairs from pair `base` on, with the unit's wrap (entries are
	// relative to base).
	uint32_t size = kMemSize, base = 0;
	std::vector<uint8_t> image() const {
		std::vector<uint8_t> m(size, 0);
		for (size_t i = 0; i < words.size(); ++i) std::memcpy(m.data() + ((base * 8u + i * 4u) & (size - 1u)), &words[i], 4);
		return m;
	}
	uint32_t entry_pc(uint32_t e) const { return (base * 8u + e) & (size - 1u); }
	int unit() const { return size == kMemSize ? 1 : 0; }
};

struct Module {
	void* dl = nullptr;
	const RcVu1Entry* tab = nullptr;
	uint32_t count = 0;
};

// Translate, compile and load. The files are marker-carrying test outputs under test-work/.
bool build_module(const std::vector<Prog>& progs, const std::string& name, Module& m, std::vector<rc::vu1::GenFunction>& fns) {
	const int unit = progs.empty() ? 1 : progs[0].unit();
	for (const Prog& p : progs) {
		std::vector<uint8_t> img = p.image();
		img.resize(kMemSize, 0);
		for (uint32_t e : p.entries) fns.push_back(rc::vu1::gen_function(img.data(), p.entry_pc(e), unit));
	}
	const std::string dir = RT_VU_AOT_WORK;
	std::error_code ec;
	std::filesystem::create_directories(dir, ec);
	const std::string c = dir + "/" + name + ".c", so = dir + "/" + name + rt::os::shared_lib_suffix();
	{
		std::ofstream f(c);
		f << rc::vu1::gen_module(fns, unit);
	}
#if defined(_WIN32)
	const char* pic = "";  // a DLL needs no -fPIC (clang rejects it for the MSVC targets)
#else
	const char* pic = " -fPIC";
#endif
	const std::string cmd = rt::os::shell_quote(RT_VU_AOT_CC) + " -O2" + pic +
	                        " -shared -ffp-contract=off -Wall -Werror -I" + rt::os::shell_quote(RT_VU_AOT_INCLUDE) +
	                        " -o " + rt::os::shell_quote(so) + " " + rt::os::shell_quote(c);
	if (rt::os::run_shell(cmd) != 0) {
		std::fprintf(stderr, "compile failed: %s\n", cmd.c_str());
		return false;
	}
	m.dl = rt::os::dl_open(so);
	if (!m.dl) return false;
	m.tab = static_cast<const RcVu1Entry*>(rt::os::dl_sym(m.dl, unit ? "rc_vu1_table" : "rc_vu0_table"));
	const auto* cnt = static_cast<const uint32_t*>(rt::os::dl_sym(m.dl, unit ? "rc_vu1_table_count" : "rc_vu0_table_count"));
	if (!m.tab || !cnt) return false;
	m.count = *cnt;
	return true;
}

RcVu1Fn find(const Module& m, const std::vector<uint8_t>& img, uint32_t entry) {
	for (uint32_t i = 0; i < m.count; ++i)
		if (m.tab[i].entry_pc == entry && rc_vu1_code_hash(img.data(), m.tab[i].pcs, m.tab[i].npcs) == m.tab[i].hash)
			return m.tab[i].fn;
	return nullptr;
}

// std::mt19937's result_type is unsigned long on LP64 Linux; draw 32-bit values explicitly so
// the test builds with -Wshorten-64-to-32 on both macOS and Linux.
struct Mt32 {
	std::mt19937 e;
	explicit Mt32(uint32_t s) : e(s) {}
	uint32_t operator()() { return static_cast<uint32_t>(e()); }
};

uint32_t rnd_float(Mt32& g) {
	switch (g() % 8) {
	case 0: return 0;
	case 1: return 0x80000000u;
	case 2: return (g() & 0x807FFFFFu) | 0x7F800000u;  // exponent 255
	case 3: return g() & 0x807FFFFFu;                   // denormal
	case 4: return 0x3F800000u + (g() % 0x800000u);     // [1, 2)
	default: {
		const uint32_t e = 100u + g() % 56u;            // around 1
		return (g() & 0x807FFFFFu) | (e << 23);
	}
	}
}

// VU1: owned registers and 16 KiB memories. VU0: 4 KiB memories and an EE context whose vu0
// is the register file in place (as rt_host runs VCALLMS).
struct Run {
	explicit Run(uint32_t size = kMemSize) : vu(host, nullptr, nullptr, size, size == kMemSize ? nullptr : &ee) {}
	Host host;
	RcEe ee{};
	Vu1 vu;
	uint64_t cycles = 0;
	Stop stop = Stop::Idle;
};

void seed_state(Vu1& vu, Mt32& g, const std::vector<uint8_t>& img, uint32_t seed) {
	Mt32 h(seed);
	std::memcpy(vu.micro(), img.data(), vu.mem_size());
	for (uint32_t i = 0; i < vu.mem_size(); i += 4) {
		uint32_t w = (h() % 4 == 0) ? h() : rnd_float(h);
		std::memcpy(vu.data() + i, &w, 4);
	}
	RcVu0& r = vu.regs();
	for (unsigned i = 1; i < 32; ++i)
		for (unsigned l = 0; l < 4; ++l) rc_vu_set_lane(&r.vf[i], l, rnd_float(h));
	for (unsigned l = 0; l < 4; ++l) rc_vu_set_lane(&r.acc, l, rnd_float(h));
	for (unsigned i = 1; i < 16; ++i) r.vi[i] = h() & 0xffffu;
	r.vi[16] = h() & 0xfffu;
	r.vi[17] = h() & 0xffffu;
	r.vi[18] = h() & 0xffffffu;
	r.vi[20] = 0x3F800000u | (h() & 0x7fffffu);
	r.vi[21] = rnd_float(h);
	r.vi[22] = rnd_float(h);
	r.vi[23] = rnd_float(h);
	(void)g;
}

// Run the program on rt_vu Tier C and through the module; compare everything.
// on_state: the AOT side runs as rt_host runs VU0 (Vu1::run_aot_on on a state kept outside the
// unit, under fp_mode_enter, the interpreter's continuations with run_on).
int compare(const Module& m, const Prog& p, uint32_t seed, uint64_t budget, bool quiet = false, bool on_state = false) {
	const std::vector<uint8_t> img = p.image();
	Mt32 g(seed);
	int bad = 0;
	for (uint32_t e : p.entries) {
		const uint32_t entry = p.entry_pc(e);
		RcVu1Fn fn = find(m, img, entry);
		if (!fn) {
			if (!quiet) std::fprintf(stderr, "no function for entry 0x%x\n", entry);
			return -1;
		}
		Run a(p.size), b(p.size);
		a.vu.set_tier(Tier::C);
		b.vu.set_tier(Tier::C);
		seed_state(a.vu, g, img, seed);
		seed_state(b.vu, g, img, seed);
		a.vu.start(entry / 8u);
		b.vu.start(entry / 8u);
		Stop sa = a.vu.run(budget);
		for (int k = 0; sa == Stop::Budget && k < 1000; ++k) sa = a.vu.run(budget);
		Stop sb;
		if (on_state) {
			RcVu1Aot s;
			b.vu.aot_state(s);
			const uint64_t fp = Vu1::fp_mode_enter();
			sb = b.vu.run_aot_on(fn, s, budget);
			for (int k = 0; sb == Stop::Budget && k < 1000; ++k) sb = b.vu.run_on(s, budget);
			Vu1::fp_mode_leave(fp);
			b.vu.load_pipe(s);  // the cycle and pair counts for the comparison below
		} else {
			sb = b.vu.run_aot(fn, budget);
			for (int k = 0; sb == Stop::Budget && k < 1000; ++k) sb = b.vu.run(budget);
		}
		if (sa != sb) ++bad;
		if (std::memcmp(&a.vu.regs(), &b.vu.regs(), sizeof(RcVu0)) != 0) {
			++bad;
			if (!quiet) {
				const RcVu0 &x = a.vu.regs(), &y = b.vu.regs();
				for (unsigned i = 0; i < 32; ++i)
					if (x.vf[i].lo != y.vf[i].lo || x.vf[i].hi != y.vf[i].hi) std::fprintf(stderr, "  vf%u differs\n", i);
				if (x.acc.lo != y.acc.lo || x.acc.hi != y.acc.hi) std::fprintf(stderr, "  acc differs\n");
				for (unsigned i = 0; i < 32; ++i)
					if (x.vi[i] != y.vi[i]) std::fprintf(stderr, "  vi%u %08x vs %08x\n", i, x.vi[i], y.vi[i]);
			}
		}
		if (std::memcmp(a.vu.data(), b.vu.data(), p.size) != 0) {
			++bad;
			if (!quiet) std::fprintf(stderr, "  data memory differs\n");
		}
		bool same_kicks = a.host.kicks.size() == b.host.kicks.size();
		for (size_t k = 0; same_kicks && k < a.host.kicks.size(); ++k)
			same_kicks = a.host.kicks[k].size() == b.host.kicks[k].size() &&
			             std::memcmp(a.host.kicks[k].data(), b.host.kicks[k].data(), a.host.kicks[k].size() * sizeof(Qword)) == 0;
		if (!same_kicks) {
			++bad;
			if (!quiet) std::fprintf(stderr, "  xgkicks differ (%zu vs %zu)\n", a.host.kicks.size(), b.host.kicks.size());
		}
		if (a.vu.stats().cycles != b.vu.stats().cycles || a.vu.stats().pairs != b.vu.stats().pairs) {
			++bad;
			if (!quiet)
				std::fprintf(stderr, "  cycles %llu/%llu pairs %llu/%llu\n", (unsigned long long)a.vu.stats().cycles,
				             (unsigned long long)b.vu.stats().cycles, (unsigned long long)a.vu.stats().pairs,
				             (unsigned long long)b.vu.stats().pairs);
		}
	}
	return bad;
}

// ---- random programs ---------------------------------------------------------------------------

uint32_t rnd_upper(Mt32& g) {
	const uint32_t d = g() % 16, a = g() % 32, b = g() % 32, c = g() % 32;
	switch (g() % 6) {
	case 0: case 1: {  // the 0x00-0x2f forms (bc, q, i, plain), minus the undefined
		static const uint32_t ops[] = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d,
		                               0x0e, 0x0f, 0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x1b,
		                               0x1c, 0x1d, 0x1e, 0x1f, 0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x28, 0x29,
		                               0x2a, 0x2b, 0x2c, 0x2d, 0x2e, 0x2f};
		return up(ops[g() % (sizeof ops / sizeof ops[0])], d, a, b, c);
	}
	case 2: case 3: {  // the FD table
		static const uint8_t rc[][2] = {{0, 0}, {0, 1}, {0, 2}, {0, 3}, {1, 0}, {1, 3}, {2, 0}, {2, 2}, {3, 1}, {3, 3},
		                                {4, 0}, {4, 1}, {4, 2}, {4, 3}, {5, 0}, {5, 1}, {5, 2}, {5, 3}, {6, 0}, {6, 3},
		                                {7, 0}, {7, 1}, {7, 2}, {7, 3}, {8, 0}, {8, 1}, {8, 2}, {8, 3}, {9, 0}, {9, 1},
		                                {9, 2}, {9, 3}, {10, 0}, {10, 1}, {10, 2}, {11, 0}, {11, 1}, {11, 2}, {11, 3}};
		const auto& x = rc[g() % (sizeof rc / sizeof rc[0])];
		return upfd(x[0], x[1], d, a, b);
	}
	case 4: return UNOP;
	default: return up(0x28 + g() % 3, 0xf, a, b, c);  // ADD / MADD / MUL, all lanes
	}
}

// vi1-vi13 for the random ops (vi14 links, vi15 counts loops).
uint32_t rnd_lower(Mt32& g) {
	const uint32_t d = g() % 16, f = g() % 32, f2 = g() % 32, v = 1 + g() % 13, v2 = g() % 14, v3 = 1 + g() % 13;
	switch (g() % 34) {
	case 0: return lo7(0x00, d, f, v2, int32_t(g() % 2048));         // LQ
	case 1: return lo7(0x01, d, v2, f, int32_t(g() % 2048));         // SQ
	case 2: return lo7(0x04, 1u << (g() % 4), v, v2, int32_t(g() % 2048));  // ILW
	case 3: return lo7(0x05, d, v2, v2, int32_t(g() % 2048));        // ISW
	case 4: return iaddiu(v, v2, g() % 0x8000);
	case 5: return isubiu(v, v2, g() % 0x8000);
	case 6: return (0x10u + g() % 4) << 25 | (g() & 0xffffffu);       // FCEQ FCSET FCAND FCOR
	case 7: case 8: return (0x14u + g() % 4) << 25 | (g() % 2) << 21 | (v << 16) | (g() & 0x7ff);  // FS*
	case 9: { static const uint32_t o[] = {0x18, 0x1a, 0x1b}; return lo7(o[g() % 3], 0, v, v2, 0); }  // FM*
	case 10: return lo7(0x1c, 0, v, 0, 0);                            // FCGET
	case 11: { static const uint32_t s[] = {0x30, 0x31, 0x34, 0x35}; return 0x80000000u | (v2 << 16) | (v2 << 11) | (v << 6) | s[g() % 4]; }
	case 12: return 0x80000000u | (v << 16) | (v2 << 11) | ((g() % 32) << 6) | 0x32;  // IADDI
	case 13: return t3(0x30, d, f, f2);                               // MOVE
	case 14: return t3(0x31, d, f, f2);                               // MR32
	case 15: return t3(0x34, d, f, v);                                // LQI
	case 16: return t3(0x35, d, v, f);                                // SQI
	case 17: return t3(0x36, d, f, v);                                // LQD
	case 18: return t3(0x37, d, v, f);                                // SQD
	case 19: case 20: return t3(0x38 + g() % 3, d, f, f2);            // DIV SQRT RSQRT
	case 21: return t3(0x3b, 0, 0, 0);                                // WAITQ
	case 22: return t3(0x3c, g() % 4u << 0, v, f);                    // MTIR (fsf in dest bits)
	case 23: return t3(0x3d, d, f, v2);                               // MFIR
	case 24: return t3(0x3e, 1u << (g() % 4), v, v2);                 // ILWR
	case 25: return t3(0x3f, d, v2, v2);                              // ISWR
	case 26: return t3(0x40 + g() % 4, d, f, f2);                     // RNEXT RGET RINIT RXOR
	case 27: return t3(0x64, d, f, 0);                                // MFP
	case 28: return t3(0x68 + g() % 2, 0, v3, 0);                     // XTOP XITOP
	case 29: {
		static const uint32_t e[] = {0x70, 0x71, 0x72, 0x73, 0x74, 0x75, 0x76, 0x78, 0x79, 0x7a, 0x7c, 0x7d, 0x7e};
		return t3(e[g() % 13], d, 0, f);                                // EFU
	}
	case 30: return t3(0x7b, 0, 0, 0);                                // WAITP
	case 31: return t3(0x6c, 0, 0, v2);                               // XGKICK
	default: return LNOP;
	}
}

void rnd_pair(Mt32& g, Prog& p) {
	const uint32_t r = g() % 10;
	if (r == 0) p.pair(rnd_upper(g) | kI, rnd_float(g));  // I bit
	else if (r == 1) p.pair(UNOP, rnd_lower(g));
	else if (r == 2) p.pair(rnd_upper(g), LNOP);
	else p.pair(rnd_upper(g), rnd_lower(g));
}

Prog rnd_prog(Mt32& g) {
	Prog p;
	const uint32_t body = 8 + g() % 24;
	std::vector<std::pair<uint32_t, uint32_t>> fix;  // (branch pair, target pair) to patch later
	const bool loop = g() % 2;
	uint32_t loop_head = 0;
	if (loop) {
		p.pair(UNOP, iaddiu(15, 0, 1 + g() % 4));
		loop_head = p.n();
	}
	for (uint32_t i = 0; i < body; ++i) {
		if (g() % 7 == 0) {  // a forward IBxx with a delay slot
			static const uint32_t br[] = {0x28, 0x29, 0x2c, 0x2d, 0x2e, 0x2f};
			fix.push_back({p.n(), 0});
			p.pair(rnd_upper(g), lo7(br[g() % 6], 0, g() % 14, g() % 14, 0));
			rnd_pair(g, p);
		} else {
			rnd_pair(g, p);
		}
	}
	const uint32_t body_end = p.n();  // branches stay inside the loop body (no endless loop)
	if (loop) {
		p.pair(rnd_upper(g), isubiu(15, 15, 1));
		const uint32_t at = p.n();
		p.pair(rnd_upper(g), lo7(0x29, 0, 0, 15, int32_t(loop_head) - int32_t(at + 1)));  // IBNE vi15, vi0
		rnd_pair(g, p);
	}
	const uint32_t epair = p.n();
	p.pair(rnd_upper(g) | kE, rnd_lower(g));
	p.pair(rnd_upper(g), rnd_lower(g));
	for (auto& f : fix) {
		const uint32_t last = loop ? body_end : epair;
		const uint32_t tgt = f.first + 2 + g() % (last - f.first - 1);  // up to the body's end / the E pair
		uint32_t& lo = p.words[f.first * 2];
		lo = (lo & ~0x7ffu) | (uint32_t(int32_t(tgt) - int32_t(f.first + 1)) & 0x7ffu);
	}
	return p;
}

}  // namespace

RT_TEST(random_programs) {
	Mt32 g(20261031);
	std::vector<Prog> progs;
	for (int i = 0; i < 300; ++i) progs.push_back(rnd_prog(g));
	Module m;
	std::vector<rc::vu1::GenFunction> fns;
	CHECK(build_module(progs, "random", m, fns));
	if (!m.tab) return;
	uint32_t ok = 0, failed = 0, merges = 0, dead = 0;
	for (const auto& f : fns) {
		if (!f.ok) {
			++failed;
			std::fprintf(stderr, "not translated: %s\n", f.reason.c_str());
		}
		merges += f.generic_merges;
		dead += f.dead_flag_records;
	}
	CHECK_EQ(failed, 0u);
	for (size_t i = 0; i < progs.size(); ++i) {
		const int bad = compare(m, progs[i], uint32_t(1000 + i), 1u << 20);
		if (bad) std::fprintf(stderr, "program %zu: %d differences\n", i, bad);
		CHECK_EQ(bad, 0);
		if (!bad) ++ok;
	}
	std::printf("random_programs: %u of %zu equal, generic merges %u, dead flag records %u\n", ok, progs.size(), merges, dead);
	CHECK(merges > 0);
	CHECK(dead > 0);
}

// VU0 micro mode: the same random programs on VU0's 4 KiB memories, placed anywhere in micro
// memory (some across the 4 KiB code wrap), on an EE context's VU0 registers in place. The
// data addresses wrap at 4 KiB (LQ/SQ offsets up to 32 KiB).
RT_TEST(vu0_programs) {
	Mt32 g(20261101);
	std::vector<Prog> progs;
	for (int i = 0; i < 300; ++i) {
		Prog p = rnd_prog(g);
		p.size = kVu0MemSize;
		p.base = i % 5 == 0 ? (kVu0MemSize / 8u - 1u - g() % 16u) : g() % (kVu0MemSize / 8u);
		progs.push_back(p);
	}
	Module m;
	std::vector<rc::vu1::GenFunction> fns;
	CHECK(build_module(progs, "vu0_random", m, fns));
	if (!m.tab) return;
	uint32_t ok = 0, failed = 0, wrapped = 0;
	for (const auto& f : fns) {
		if (!f.ok) {
			++failed;
			std::fprintf(stderr, "not translated: %s\n", f.reason.c_str());
		}
		for (uint16_t pc : f.pcs) CHECK(pc < kVu0MemSize);
		if (!f.pcs.empty() && f.pcs.front() < f.entry_pc) ++wrapped;
	}
	CHECK_EQ(failed, 0u);
	CHECK(wrapped > 0);
	for (size_t i = 0; i < progs.size(); ++i) {
		const int bad = compare(m, progs[i], uint32_t(5000 + i), 1u << 20);
		if (bad) std::fprintf(stderr, "vu0 program %zu: %d differences\n", i, bad);
		CHECK_EQ(bad, 0);
		// As rt_host runs VU0: on a kept state (run_aot_on), also with a small budget, so the
		// early exit and the interpreter's continuation on that state are covered.
		const int bad_on = compare(m, progs[i], uint32_t(5000 + i), 1u << 20, false, true);
		const int bad_small = compare(m, progs[i], uint32_t(5000 + i), 40, false, true);
		if (bad_on || bad_small) std::fprintf(stderr, "vu0 program %zu on a kept state: %d/%d differences\n", i, bad_on, bad_small);
		CHECK_EQ(bad_on, 0);
		CHECK_EQ(bad_small, 0);
		if (!bad && !bad_on && !bad_small) ++ok;
	}
	std::printf("vu0_programs: %u of %zu equal, %u across the code wrap\n", ok, progs.size(), wrapped);
	// The VU1 table is not in a VU0 module and the other way round.
	CHECK(rt::os::dl_sym(m.dl, "rc_vu1_table") == nullptr);
}

RT_TEST(hand_programs) {
	std::vector<Prog> progs;
	// 0: a subroutine called twice with BAL vi14 and returned from with JR vi14.
	{
		Prog p;
		p.pair(UNOP, iaddiu(1, 0, 0));
		p.pair(UNOP, lo7(0x21, 0, 14, 0, 4));             // 1: BAL vi14, +4 -> pair 6
		p.pair(UNOP, iaddiu(2, 0, 7));                    // 2: delay slot
		p.pair(UNOP, lo7(0x21, 0, 14, 0, 2));             // 3: BAL again (return label) -> pair 6
		p.pair(UNOP, LNOP);
		p.pair(UNOP | kE, iaddiu(3, 1, 0));               // 5: E (return label), copies vi1
		p.pair(UNOP, LNOP);                               // 6: delay slot of the E pair ... and the sub
		p.pair(UNOP, 0x80000000u | (1u << 16) | (1u << 11) | (1u << 6) | 0x32);  // 7: IADDI vi1, vi1, 1
		p.pair(UNOP, lo7(0x24, 0, 0, 14, 0));             // 8: JR vi14
		p.pair(up(0x28, 0xf, 2, 1, 3), LNOP);             // 9: delay slot: ADD VF3
		progs.push_back(p);
	}
	// 1: a JR to a pair that is not a label: the function exits, the interpreter finishes.
	{
		Prog p;
		p.pair(UNOP, iaddiu(5, 0, 4));
		p.pair(UNOP, lo7(0x24, 0, 0, 5, 0));  // JR vi5 -> pair 4 (no label)
		p.pair(UNOP, LNOP);
		p.pair(UNOP, LNOP);
		p.pair(UNOP | kE, iaddiu(6, 0, 9));
		p.pair(UNOP, LNOP);
		progs.push_back(p);
	}
	// 2: a long loop (vi15 = 3000 rounds) that a small budget stops at its backward branch.
	{
		Prog p;
		p.pair(UNOP, iaddiu(15, 0, 3000));
		p.pair(up(0x29, 0xf, 2, 1, 1), t3(0x38, 0, 1, 2));     // MADD VF1 + DIV
		p.pair(up(0x1c, 0xf, 0, 1, 4), isubiu(15, 15, 1));     // MULq VF4
		p.pair(UNOP, lo7(0x29, 0, 0, 15, -3));                 // IBNE vi15, vi0 -> pair 1
		p.pair(up(0x28, 0xf, 4, 1, 5), LNOP);
		p.pair(UNOP | kE, lo7(0x1a, 0, 7, 0, 0));              // FMAND vi7
		p.pair(UNOP, LNOP);
		progs.push_back(p);
	}
	// 3, 4: a branch in the E pair (taken, not taken): the delay slot runs, TPC = the target.
	for (uint32_t v : {1u, 0u}) {
		Prog p;
		p.pair(UNOP, iaddiu(1, 0, v));
		p.pair(UNOP, LNOP);
		p.pair(UNOP | kE, lo7(0x29, 0, 0, 1, 5));  // IBNE vi1, vi0, +5
		p.pair(up(0x28, 0xf, 2, 1, 3), iaddiu(2, 0, 3));
		progs.push_back(p);
	}
	Module m;
	std::vector<rc::vu1::GenFunction> fns;
	CHECK(build_module(progs, "hand", m, fns));
	if (!m.tab) return;
	for (const auto& f : fns) CHECK(f.ok);
	CHECK_EQ(compare(m, progs[0], 1, 1u << 20), 0);
	CHECK_EQ(compare(m, progs[1], 2, 1u << 20), 0);
	CHECK_EQ(compare(m, progs[2], 3, 1u << 20), 0);
	CHECK_EQ(compare(m, progs[2], 4, 100), 0);  // exits at the budget, the interpreter goes on
	CHECK_EQ(compare(m, progs[3], 5, 1u << 20), 0);
	CHECK_EQ(compare(m, progs[4], 6, 1u << 20), 0);
	// The exits are counted.
	{
		Host h;
		Vu1 vu(h);
		vu.set_tier(Tier::C);
		const std::vector<uint8_t> img = progs[1].image();
		std::memcpy(vu.micro(), img.data(), kMemSize);
		vu.start(0);
		CHECK(vu.run_aot(find(m, img, 0), 1u << 20) == Stop::Ebit);
		CHECK_EQ(vu.stats().aot_exits, 1u);
		CHECK_EQ(vu.regs().vi[6] & 0xffffu, 9u);
	}
}

RT_TEST(code_hash) {
	// The table's hash covers exactly the reachable pairs: a change there misses, a change
	// elsewhere still hits.
	Prog p;
	p.pair(up(0x28, 0xf, 2, 1, 3), LNOP);
	p.pair(UNOP | kE, LNOP);
	p.pair(UNOP, LNOP);
	std::vector<uint8_t> img = p.image();
	rc::vu1::GenFunction f = rc::vu1::gen_function(img.data(), 0);
	CHECK(f.ok);
	CHECK_EQ(f.pcs.size(), 3u);
	CHECK_EQ(rc_vu1_code_hash(img.data(), f.pcs.data(), uint32_t(f.pcs.size())), f.hash);
	img[0x100] ^= 1;
	CHECK_EQ(rc_vu1_code_hash(img.data(), f.pcs.data(), uint32_t(f.pcs.size())), f.hash);
	img[4] ^= 1;
	CHECK(rc_vu1_code_hash(img.data(), f.pcs.data(), uint32_t(f.pcs.size())) != f.hash);
	// Unsupported shapes are refused, not mistranslated.
	Prog q;
	q.pair(UNOP, lo7(0x20, 0, 0, 0, 1));  // B
	q.pair(UNOP, lo7(0x20, 0, 0, 0, 1));  // B in the delay slot
	q.pair(UNOP | kE, LNOP);
	q.pair(UNOP, LNOP);
	std::vector<uint8_t> qi = q.image();
	CHECK(!rc::vu1::gen_function(qi.data(), 0).ok);
}

// The GPU form (rc-vucodegen --gpu over recomp/include/rc_vu1_gpu.h) on the GPU: the
// random programs of random_programs, one per thread, against rt_vu Tier C from the same state.
// Registers, data memory, XGKICK packets and cycles must be equal, except in programs with an EFU
// series op (EATAN*, ESIN, EEXP), which the GPU computes with IEEE operations instead of the EE
// multiplier model (counted, not failed). The programs go in modules of 32 functions: with one
// module of all 256, some threads (in functions that are exact in a smaller module) ended a few
// pairs early with an undefined return value on an M1 [V 2026-10-31; cause unknown: the Metal
// compiler on a kernel of that size is the suspect], and the runtime's kernels are small anyway.
// Metal builds only; elsewhere it passes without running. Debugging aids: RT_VU_GPU_ONLY=i (one
// program), RT_VU_GPU_CHUNK=n, RT_VU_GPU_INLINE=1 (helpers inline), RT_VU_GPU_DUMP=FILE.
RT_TEST(gpu_programs) {
#if defined(RT_VU_GPU_METAL)
	std::unique_ptr<rt::vugpu::Backend> be = rt::vugpu::make_metal_backend();
	if (!be) {
		std::printf("gpu_programs: no Metal device, skipped\n");
		return;
	}
	Mt32 g(20261031);
	std::vector<Prog> progs;
	for (int i = 0; i < 300; ++i) progs.push_back(rnd_prog(g));
	std::vector<rc::vu1::GenFunction> fns;
	std::vector<size_t> prog_of;
	uint32_t refused = 0;
	const char* only = std::getenv("RT_VU_GPU_ONLY");
	for (size_t i = 0; i < progs.size(); ++i) {
		if (only && std::strtoul(only, nullptr, 0) != i) continue;
		std::vector<uint8_t> img = progs[i].image();
		rc::vu1::GenFunction f = rc::vu1::gen_function(img.data(), progs[i].entry_pc(0), 1, true);
		if (!f.ok) {
			++refused;  // a pair that needs rt_vu's merge
			continue;
		}
		fns.push_back(std::move(f));
		prog_of.push_back(i);
	}
	std::ifstream hf(RT_VU_GPU_HELPER);
	std::string helper((std::istreambuf_iterator<char>(hf)), std::istreambuf_iterator<char>());
	CHECK(!helper.empty());
	const std::string pre = std::getenv("RT_VU_GPU_INLINE") ? "" : "#define RC_GPU_OUTLINE __attribute__((noinline))\n";
	const size_t chunk = std::getenv("RT_VU_GPU_CHUNK") ? std::strtoul(std::getenv("RT_VU_GPU_CHUNK"), nullptr, 0) : 32;
	uint32_t equal = 0, series = 0, series_differ = 0, total = 0;
	double gpu_ms = 0;
	for (size_t lo = 0; lo < fns.size(); lo += chunk) {
		const size_t hi = std::min(fns.size(), lo + chunk);
		const std::vector<rc::vu1::GenFunction> part(fns.begin() + std::ptrdiff_t(lo), fns.begin() + std::ptrdiff_t(hi));
		const std::string module = rc::vu1::gen_gpu_module(part);
		if (const char* dump = std::getenv("RT_VU_GPU_DUMP")) std::ofstream(dump) << module;
		std::string err;
		const bool compiled = be->compile(pre + helper, module, &err);
		if (!compiled) std::fprintf(stderr, "gpu_programs: %s\n", err.c_str());
		CHECK(compiled);
		if (!compiled) return;
		std::vector<std::unique_ptr<Run>> refs;
		std::vector<std::vector<uint8_t>> data0;
		std::vector<rt::vugpu::Job> jobs;
		for (size_t k = lo; k < hi; ++k) {
			const Prog& p = progs[prog_of[k]];
			const std::vector<uint8_t> img = p.image();
			refs.push_back(std::make_unique<Run>());
			Run& a = *refs.back();
			a.vu.set_tier(Tier::C);
			seed_state(a.vu, g, img, uint32_t(1000 + prog_of[k]));
			data0.emplace_back(a.vu.data(), a.vu.data() + kMemSize);
			rt::vugpu::Job j;
			j.entry_pc = p.entry_pc(0);
			j.hash = fns[k].hash;
			j.top = a.host.top;
			j.itop = a.host.itop;
			j.regs = a.vu.regs();
			jobs.push_back(j);
		}
		for (size_t k = 0; k < jobs.size(); ++k) {
			jobs[k].data = data0[k].data();
			Run& a = *refs[k];
			a.vu.start(jobs[k].entry_pc / 8u);
			Stop st = a.vu.run(1u << 20);
			for (int n = 0; st == Stop::Budget && n < 1000; ++n) st = a.vu.run(1u << 20);
			a.stop = st;
		}
		std::vector<rt::vugpu::Result> res;
		rt::vugpu::Timing t{};
		const bool ran = be->run(jobs, 65536u, &res, &t, &err);  // up to 16 whole-memory packets
		if (!ran) std::fprintf(stderr, "gpu_programs: %s\n", err.c_str());
		CHECK(ran);
		if (!ran) return;
		gpu_ms += t.gpu_ms;
		for (size_t k = 0; k < jobs.size(); ++k) {
			Run& a = *refs[k];
			const rt::vugpu::Result& r = res[k];
			const rc::vu1::GenFunction& f = fns[lo + k];
			std::vector<uint32_t> kicks;
			for (const auto& q : a.host.kicks) {
				kicks.push_back(uint32_t(q.size()));
				const auto* w = reinterpret_cast<const uint32_t*>(q.data());
				kicks.insert(kicks.end(), w, w + 4 * q.size());
			}
			const bool regs_same = std::memcmp(&r.regs, &a.vu.regs(), sizeof(RcVu0)) == 0;
			const bool data_same = std::memcmp(r.data.data(), a.vu.data(), kMemSize) == 0;
			const bool same = r.ret == RC_VU1_END && a.stop == Stop::Ebit && regs_same && data_same && r.kicks == kicks &&
			                  r.cycles == uint32_t(a.vu.stats().cycles);
			bool has_series = false;
			for (const char* op : {"rc_vu1_efu(s, 116u", "rc_vu1_efu(s, 117u", "rc_vu1_efu(s, 124u", "rc_vu1_efu(s, 125u",
			                       "rc_vu1_efu(s, 126u"})
				has_series = has_series || f.code.find(op) != std::string::npos;
			++total;
			if (has_series) ++series;
			if (same) {
				++equal;
				continue;
			}
			if (has_series) {
				++series_differ;
				continue;
			}
			std::fprintf(stderr, "gpu_programs: program %zu (%s) differs (ret %d stop %d cycles %u/%llu regs %d data %d kicks %d%s)\n",
			             prog_of[lo + k], f.name.c_str(), r.ret, int(a.stop), r.cycles,
			             (unsigned long long)a.vu.stats().cycles, !regs_same, !data_same, r.kicks != kicks,
			             r.kick_overflow ? " overflow" : "");
			const RcVu0 &x = a.vu.regs(), &y = r.regs;
			for (unsigned i = 0; i < 32; ++i)
				if (x.vf[i].lo != y.vf[i].lo || x.vf[i].hi != y.vf[i].hi)
					std::fprintf(stderr, "  vf%u %016llx%016llx vs %016llx%016llx\n", i, (unsigned long long)x.vf[i].hi,
					             (unsigned long long)x.vf[i].lo, (unsigned long long)y.vf[i].hi, (unsigned long long)y.vf[i].lo);
			for (unsigned i = 0; i < 32; ++i)
				if (x.vi[i] != y.vi[i]) std::fprintf(stderr, "  vi%u %08x vs %08x\n", i, x.vi[i], y.vi[i]);
			CHECK(same);
		}
	}
	std::printf("gpu_programs: %u of %u equal (%u refused for a merge; %u with an EFU series op, %u of them differ); "
	            "gpu %.3f ms\n",
	            equal, total, refused, series, series_differ, gpu_ms);
	CHECK_EQ(equal + series_differ, total);
#endif
}

// VU0 micro mode on the GPU (rc-vucodegen --vu0 --gpu, runtime/vu/gpu/vu0_gpu.h): the
// random programs of vu0_programs (4 KiB memories, some across the code wrap), each call on its
// own data image, all calls of a module in one batch with whole register files, against rt_vu
// Tier C from the same state; registers, data memory and cycles must be equal (EFU series ops
// counted, not failed, as in gpu_programs). XTOP/XITOP read 0 on both sides (VU0 has no VIF1
// TOP). Metal builds only; elsewhere it passes without running.
RT_TEST(gpu_vu0_programs) {
#if defined(RT_VU_GPU_METAL)
	std::unique_ptr<rt::vugpu::Vu0Backend> be = rt::vugpu::make_metal_vu0_backend();
	if (!be) {
		std::printf("gpu_vu0_programs: no Metal device, skipped\n");
		return;
	}
	Mt32 g(20261101);
	std::vector<Prog> progs;
	for (int i = 0; i < 300; ++i) {
		Prog p = rnd_prog(g);
		p.size = kVu0MemSize;
		p.base = i % 5 == 0 ? (kVu0MemSize / 8u - 1u - g() % 16u) : g() % (kVu0MemSize / 8u);
		progs.push_back(p);
	}
	std::vector<rc::vu1::GenFunction> fns;
	std::vector<size_t> prog_of;
	uint32_t refused = 0;
	for (size_t i = 0; i < progs.size(); ++i) {
		std::vector<uint8_t> img = progs[i].image();
		img.resize(kMemSize, 0);
		rc::vu1::GenFunction f = rc::vu1::gen_function(img.data(), progs[i].entry_pc(0), 0, true);
		if (!f.ok) {
			++refused;
			continue;
		}
		fns.push_back(std::move(f));
		prog_of.push_back(i);
	}
	std::ifstream hf(RT_VU_GPU_HELPER);
	const std::string helper = "#define RC_GPU_OUTLINE __attribute__((noinline))\n" +
	                           std::string((std::istreambuf_iterator<char>(hf)), std::istreambuf_iterator<char>());
	uint32_t equal = 0, series = 0, series_differ = 0, total = 0;
	const size_t chunk = 32;
	for (size_t lo = 0; lo < fns.size(); lo += chunk) {
		const size_t hi = std::min(fns.size(), lo + chunk);
		const std::vector<rc::vu1::GenFunction> part(fns.begin() + std::ptrdiff_t(lo), fns.begin() + std::ptrdiff_t(hi));
		const std::string module = rc::vu1::gen_gpu_module(part, 0);
		CHECK(module.find("rc_vu0_gpu_call") != std::string::npos);
		std::string err;
		const bool compiled = be->compile(helper, module, &err);
		if (!compiled) std::fprintf(stderr, "gpu_vu0_programs: %s\n", err.c_str());
		CHECK(compiled);
		if (!compiled) return;
		rt::vugpu::Vu0Batch b;
		for (uint32_t k = 0; k < rt::vugpu::kRegSlots; ++k) {
			b.in_slots.push_back(uint8_t(k));
			b.out_slots.push_back(uint8_t(k));
		}
		std::vector<std::unique_ptr<Run>> refs;
		for (size_t k = lo; k < hi; ++k) {
			const Prog& p = progs[prog_of[k]];
			refs.push_back(std::make_unique<Run>(kVu0MemSize));
			Run& a = *refs.back();
			a.host.top = a.host.itop = 0;
			a.vu.set_tier(Tier::C);
			seed_state(a.vu, g, p.image(), uint32_t(5000 + prog_of[k]));
			b.images.insert(b.images.end(), a.vu.data(), a.vu.data() + kVu0MemSize);
			b.calls.push_back({p.entry_pc(0), fns[k].hash, uint32_t(k - lo)});
			const auto* w = reinterpret_cast<const uint32_t*>(&a.vu.regs());
			b.in.insert(b.in.end(), w, w + 4u * rt::vugpu::kRegSlots);
			a.vu.start(p.entry_pc(0) / 8u);
			Stop st = a.vu.run(1u << 20);
			for (int n = 0; st == Stop::Budget && n < 1000; ++n) st = a.vu.run(1u << 20);
			a.stop = st;
		}
		rt::vugpu::Vu0Results r;
		rt::vugpu::Vu0Timing t{};
		const bool ran = be->run(b, &r, &t, &err);
		if (!ran) std::fprintf(stderr, "gpu_vu0_programs: %s\n", err.c_str());
		CHECK(ran);
		if (!ran) return;
		for (size_t k = 0; k < refs.size(); ++k) {
			Run& a = *refs[k];
			const rc::vu1::GenFunction& f = fns[lo + k];
			const bool regs_same = std::memcmp(r.out.data() + k * 4u * rt::vugpu::kRegSlots, &a.vu.regs(), sizeof(RcVu0)) == 0;
			const bool data_same = std::memcmp(r.images.data() + k * kVu0MemSize, a.vu.data(), kVu0MemSize) == 0;
			const bool same = r.ret[k] == RC_VU1_END && a.stop == Stop::Ebit && regs_same && data_same &&
			                  r.cycles[k] == uint32_t(a.vu.stats().cycles);
			bool has_series = false;
			for (const char* op : {"rc_vu1_efu(s, 116u", "rc_vu1_efu(s, 117u", "rc_vu1_efu(s, 124u", "rc_vu1_efu(s, 125u",
			                       "rc_vu1_efu(s, 126u"})
				has_series = has_series || f.code.find(op) != std::string::npos;
			++total;
			if (has_series) ++series;
			if (same) {
				++equal;
				continue;
			}
			if (has_series) {
				++series_differ;
				continue;
			}
			std::fprintf(stderr, "gpu_vu0_programs: program %zu (%s) differs (ret %d stop %d cycles %u/%llu regs %d data %d)\n",
			             prog_of[lo + k], f.name.c_str(), r.ret[k], int(a.stop), r.cycles[k],
			             (unsigned long long)a.vu.stats().cycles, !regs_same, !data_same);
			CHECK(same);
		}
	}
	std::printf("gpu_vu0_programs: %u of %u equal (%u refused for a merge; %u with an EFU series op, %u of them differ)\n", equal,
	            total, refused, series, series_differ);
	CHECK_EQ(equal + series_differ, total);
	CHECK(total > 200u);
#endif
}

int main(int argc, char** argv) {
	std::setlocale(LC_ALL, "C");
	return rt_test::run_all(argc, argv);
}
