// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_gif tests: synthetic GIF packets only. GIFtag parsing, every FLG mode,
// the PACKED expansions, REGLIST, IMAGE, EOP across pushes, PATH arbitration, PATH3 masking
// (GIF_MODE.M3R and VIF MSKPATH3), intermittent mode, GIF_STAT, and the GS privileged
// registers (CSR write-1-to-clear, IMR, SIGNAL/FINISH/LABEL, FIELD, RESET, read mirroring).
//
//   rt_gif_tests            run every test
//   rt_gif_tests <name>     run one (ctest registers each name, runtime/gif/CMakeLists.txt)
#include "rt_gif/gif.h"

#include <clocale>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <string>
#include <vector>

using namespace rt::gif;

namespace {

int g_fail = 0;

#define CHECK(c)                                                                     \
	do {                                                                             \
		if (!(c)) {                                                                  \
			std::printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);               \
			++g_fail;                                                                \
		}                                                                            \
	} while (0)
#define CHECK_EQ(a, b)                                                               \
	do {                                                                             \
		const auto va_ = (a);                                                        \
		const auto vb_ = (b);                                                        \
		if (!(va_ == vb_)) {                                                         \
			std::printf("  FAIL %s:%d: %s == %s (0x%llx vs 0x%llx)\n", __FILE__, __LINE__, #a, #b, \
			            (unsigned long long)va_, (unsigned long long)vb_);           \
			++g_fail;                                                                \
		}                                                                            \
	} while (0)

#define CHECK_STR(a, b)                                                              \
	do {                                                                             \
		const std::string va_ = (a), vb_ = (b);                                      \
		if (va_ != vb_) {                                                            \
			std::printf("  FAIL %s:%d: %s == %s (\"%s\" vs \"%s\")\n", __FILE__, __LINE__, #a, #b, \
			            va_.c_str(), vb_.c_str());                                   \
			++g_fail;                                                                \
		}                                                                            \
	} while (0)

// One record per sink call, in order.
struct Rec {
	char kind;  // 'w' write, 'i' image, 'e' packet end, 'p' privileged write
	Path path;
	uint32_t reg;
	uint64_t value;
	uint32_t flags;
	size_t n;
	std::vector<Qword> data;
};

struct Sink : GsSink {
	std::vector<Rec> log;
	void gs_write(const GsWrite& w) override { log.push_back({'w', w.path, w.reg, w.value, w.flags, 0, {}}); }
	void gs_image(Path p, const Qword* d, size_t n) override {
		log.push_back({'i', p, 0, 0, 0, n, std::vector<Qword>(d, d + n)});
	}
	void gs_packet_end(Path p) override { log.push_back({'e', p, 0, 0, 0, 0, {}}); }
	void gs_priv_write(uint32_t off, uint64_t v) override { log.push_back({'p', Path::None, off, v, 0, 0, {}}); }
	std::vector<Rec> writes() const {
		std::vector<Rec> r;
		for (const Rec& x : log)
			if (x.kind == 'w')
				r.push_back(x);
		return r;
	}
	std::string paths() const {  // path of every record, e.g. "33e11e"
		std::string s;
		for (const Rec& x : log)
			s += x.kind == 'e' ? 'e' : char('0' + int(x.path));
		return s;
	}
};

struct Rig {
	Sink sink;
	GsPrivRegs priv{&sink};
	GifUnit gif{sink, priv};
	int irqs = 0;
	Rig() { priv.set_irq([this] { ++irqs; }); }
	void push(Path p, const std::vector<Qword>& v, bool hl = false) { gif.push(p, v.data(), v.size(), hl); }
};

Qword Q(uint64_t lo, uint64_t hi) { return Qword{lo, hi}; }
Qword ad(uint8_t r, uint64_t v) { return Q(v, r); }
uint64_t regs(std::initializer_list<uint8_t> ds) {
	uint64_t r = 0;
	int i = 0;
	for (uint8_t d : ds)
		r |= uint64_t(d) << (4 * i++);
	return r;
}
// A PACKED A+D packet of n writes to TEST_1 (0x47) with values base..base+n-1.
std::vector<Qword> ad_packet(int n, uint64_t base, bool eop = true) {
	std::vector<Qword> v{GifTag::make(uint32_t(n), eop, GifTag::kPacked, 1, desc::kAd)};
	for (int i = 0; i < n; ++i)
		v.push_back(ad(0x47, base + uint64_t(i)));
	return v;
}
std::vector<Qword> image_packet(uint32_t n, uint8_t flg = GifTag::kImage, bool eop = true) {
	std::vector<Qword> v{GifTag::make(n, eop, flg, 0, 0)};
	for (uint32_t i = 0; i < n; ++i)
		v.push_back(Q(0x1000 + i, ~uint64_t(i)));
	return v;
}

// --- tags and modes ----------------------------------------------------------------------

void test_tag_parse() {
	struct Row {
		uint32_t nloop;
		bool eop, pre;
		uint32_t prim;
		uint8_t flg;
		uint32_t nreg_field, nreg;
		uint32_t data;
	};
	const Row rows[] = {
		{1, true, false, 0, GifTag::kPacked, 1, 1, 1},
		{3, false, true, 0x7ff, GifTag::kPacked, 0, 16, 48},
		{0x7fff, true, false, 6, GifTag::kPacked, 4, 4, 0x7fff * 4},
		{3, true, false, 0, GifTag::kReglist, 3, 3, 5},  // 9 words -> 5 qwords
		{2, false, false, 0, GifTag::kReglist, 2, 2, 2},
		{100, true, false, 0, GifTag::kImage, 0, 16, 100},
		{7, false, false, 0, GifTag::kDisabled, 5, 5, 7},
		{0, true, false, 0, GifTag::kPacked, 1, 1, 0},
	};
	for (const Row& r : rows) {
		const uint64_t rg = 0xfedcba9876543210ull;
		const GifTag t = GifTag::parse(GifTag::make(r.nloop, r.eop, r.flg, r.nreg_field, rg, r.pre, r.prim));
		CHECK_EQ(t.nloop, r.nloop);
		CHECK_EQ(t.eop, r.eop);
		CHECK_EQ(t.pre, r.pre);
		CHECK_EQ(t.prim, r.prim);
		CHECK_EQ(t.flg, r.flg);
		CHECK_EQ(t.nreg, r.nreg);
		CHECK_EQ(t.data_qwords(), r.data);
		for (uint32_t i = 0; i < 16; ++i)
			CHECK_EQ(t.reg(i), uint8_t(i));
	}
	// Field positions in the raw words: NLOOP 14:0, EOP 15, PRE 46, PRIM 57:47, FLG 59:58, NREG 63:60.
	const Qword q = GifTag::make(5, true, GifTag::kReglist, 2, 0x21, true, 0x3);
	CHECK_EQ(q.lo, (5ull) | (1ull << 15) | (1ull << 46) | (3ull << 47) | (1ull << 58) | (2ull << 60));
}

void test_packed_expansion_table() {
	struct Row {
		uint8_t d;
		Qword in;
		bool writes;
		uint8_t reg;
		uint64_t value;
	};
	const Qword big = Q(0x8877665544332211ull, 0xffeeddccbbaa9988ull);
	const Row rows[] = {
		{0x0, Q(0xffff, 0), true, reg::kPrim, 0x7ff},
		// RGBA: R=0x11, G=0x55, B=0x88, A=0xcc, Q = 1.0f (latch)
		{0x1, big, true, reg::kRgbaq, 0x3f800000cc885511ull},
		{0x2, Q(0x4000000040800000ull, 0x3f000000), true, reg::kSt, 0x4000000040800000ull},
		{0x3, Q(0x3fffull | (0x1234ull << 32), 0), true, reg::kUv, 0x3fff | (0x1234ull << 16)},
		{0x3, Q(0xffffffffffffffffull, 0), true, reg::kUv, 0x3fff | (0x3fffull << 16)},
		// XYZF2: X=0x2211, Y=0x6655, Z=bits 91:68, F=bits 107:100
		{0x4, Q(0x0000666600002222ull, 0x00000ab001234560ull), true, reg::kXyzf2,
		 0x2222 | (0x6666ull << 16) | (0x123456ull << 32) | (0xabull << 56)},
		// ADC (bit 111) turns XYZF2 into XYZF3
		{0x4, Q(0x0000000100000001ull, 1ull << 47), true, reg::kXyzf3, 0x1 | (0x1ull << 16)},
		{0xc, Q(0x0000000100000001ull, 0), true, reg::kXyzf3, 0x1 | (0x1ull << 16)},
		{0x5, Q(0x0000777700003333ull, 0x89abcdefull), true, reg::kXyz2, 0x3333 | (0x7777ull << 16) | (0x89abcdefull << 32)},
		{0x5, Q(0, (1ull << 47) | 5), true, reg::kXyz3, 5ull << 32},
		{0xd, Q(2, 0), true, reg::kXyz3, 2},
		{0x6, big, true, reg::kTex0_1, big.lo},
		{0x7, big, true, reg::kTex0_2, big.lo},
		{0x8, big, true, reg::kClamp1, big.lo},
		{0x9, big, true, reg::kClamp2, big.lo},
		{0xa, Q(0, 0x00000ab000000000ull), true, reg::kFog, 0xabull << 56},
		{0xb, big, false, 0, 0},
	};
	for (const Row& r : rows) {
		uint32_t q = 0x3f800000u;
		uint8_t out_r = 0xff;
		uint64_t out_v = 0;
		const bool w = expand_packed(r.d, r.in, q, out_r, out_v);
		CHECK_EQ(w, r.writes);
		if (w && r.writes) {
			CHECK_EQ(out_r, r.reg);
			CHECK_EQ(out_v, r.value);
		}
	}
}

void test_packed_stream() {
	Rig g;
	// PRE + PRIM, then 2 loops of (STQ, RGBA, XYZ2), then A+D and NOP.
	std::vector<Qword> pk{GifTag::make(2, false, GifTag::kPacked, 3, regs({0x2, 0x1, 0x5}), true, 0x13)};
	pk.push_back(Q(0x11, 0x40000000));         // ST, Q = 2.0f
	pk.push_back(Q(1, 0));                     // RGBA -> Q from ST
	pk.push_back(Q(0x0000000200000001ull, 9)); // XYZ2
	pk.push_back(Q(0x22, 0x40400000));         // Q = 3.0f
	pk.push_back(Q(2, 0));
	pk.push_back(Q(0, 0));
	pk.push_back(GifTag::make(2, true, GifTag::kPacked, 2, regs({desc::kAd, desc::kNop})));
	pk.push_back(ad(0x4c, 0xabc));  // FRAME_1
	pk.push_back(Q(~0ull, ~0ull));  // NOP: nothing
	pk.push_back(ad(0x1, 7));       // RGBAQ by A+D, raw
	pk.push_back(Q(~0ull, ~0ull));
	g.push(Path::P3, pk);
	CHECK_EQ(g.gif.run(), pk.size());
	const auto w = g.sink.writes();
	CHECK_EQ(w.size(), size_t(9));
	if (w.size() == 9) {
		CHECK_EQ(w[0].reg, reg::kPrim);
		CHECK_EQ(w[0].value, 0x13u);
		CHECK_EQ(w[0].flags, uint32_t(kFromPre));
		CHECK_EQ(w[1].reg, reg::kSt);
		CHECK_EQ(w[2].value, 0x40000000'00000001ull);
		CHECK_EQ(w[3].reg, reg::kXyz2);
		CHECK_EQ(w[3].value, 0x1 | (0x2ull << 16) | (9ull << 32));
		CHECK_EQ(w[5].value, 0x40400000'00000002ull);
		CHECK_EQ(w[7].reg, 0x4cu);
		CHECK_EQ(w[7].flags, uint32_t(kFromAd));
		CHECK_EQ(w[8].reg, reg::kRgbaq);
		CHECK_EQ(w[8].value, 7u);
	}
	// A new tag resets the Q latch to 1.0.
	Rig h;
	h.push(Path::P2, {GifTag::make(1, false, GifTag::kPacked, 1, 0x2), Q(0, 0x40000000),
	                  GifTag::make(1, true, GifTag::kPacked, 1, 0x1), Q(0, 0)});
	h.gif.run();
	const auto hw = h.sink.writes();
	CHECK(hw.size() == 2 && (hw[1].value >> 32) == 0x3f800000u);
	// PRE is ignored outside PACKED.
	Rig r;
	r.push(Path::P2, {GifTag::make(1, true, GifTag::kReglist, 1, 0x0, true, 0x5), Q(3, 0)});
	r.gif.run();
	CHECK_EQ(r.sink.writes().size(), size_t(1));
}

void test_reglist() {
	Rig g;
	// NREG 3, NLOOP 3 = 9 words in 5 qwords; descriptors PRIM, A+D (skipped), XYZ2.
	std::vector<Qword> pk{GifTag::make(3, true, GifTag::kReglist, 3, regs({0x0, desc::kAd, 0x5}))};
	for (int i = 0; i < 5; ++i)
		pk.push_back(Q(0x100 + uint64_t(2 * i), 0x100 + uint64_t(2 * i + 1)));
	pk.push_back(ad_packet(1, 0x55)[0]);  // the next packet's tag stays queued data
	g.push(Path::P2, pk);
	g.gif.run();
	const auto w = g.sink.writes();
	// words 0..8 -> descriptors 0,E,5,0,E,5,0,E,5; the 10th half is padding
	const uint64_t want_v[] = {0x100, 0x102, 0x103, 0x105, 0x106, 0x108};
	const uint8_t want_r[] = {0, 5, 0, 5, 0, 5};
	CHECK_EQ(w.size(), size_t(6));
	for (size_t i = 0; i < w.size() && i < 6; ++i) {
		CHECK_EQ(w[i].reg, want_r[i]);
		CHECK_EQ(w[i].value, want_v[i]);
		CHECK_EQ(w[i].flags, uint32_t(kFromReglist));
	}
	CHECK_EQ(g.gif.pending(Path::P2), size_t(0));
	CHECK(g.gif.active() == Path::P2);  // the tag just read opened a new packet
}

void test_image_and_disabled() {
	for (uint8_t flg : {uint8_t(GifTag::kImage), uint8_t(GifTag::kDisabled)}) {
		Rig g;
		std::vector<Qword> head{GifTag::make(1, false, GifTag::kPacked, 1, desc::kAd), ad(reg::kTrxdir, 0)};
		g.push(Path::P3, head);
		auto img = image_packet(20, flg);
		g.push(Path::P3, std::vector<Qword>(img.begin(), img.begin() + 7));
		g.gif.run();
		g.push(Path::P3, std::vector<Qword>(img.begin() + 7, img.end()));
		g.gif.run();
		size_t total = 0;
		uint64_t expect = 0x1000;
		for (const Rec& r : g.sink.log)
			if (r.kind == 'i')
				for (const Qword& q : r.data) {
					CHECK_EQ(q.lo, expect);
					++expect;
					++total;
				}
		CHECK_EQ(total, size_t(20));
		CHECK_EQ(g.sink.log.back().kind, 'e');
		CHECK(g.gif.idle());
	}
}

void test_nloop_zero() {
	Rig g;
	// A non-EOP NLOOP=0 tag is skipped; an EOP NLOOP=0 tag ends the packet.
	g.push(Path::P3, {GifTag::make(0, false, GifTag::kPacked, 1, 0), GifTag::make(1, false, GifTag::kPacked, 1, desc::kAd),
	                  ad(0x47, 1), GifTag::make(0, true, GifTag::kImage, 0, 0)});
	CHECK_EQ(g.gif.run(), size_t(4));
	CHECK_STR(g.sink.paths(), std::string("3e"));
	CHECK(g.gif.idle());
}

// --- packets, paths ----------------------------------------------------------------------

void test_eop_across_pushes() {
	Rig g;
	// Packet = two tags (non-EOP then EOP); delivered in four pushes on PATH3.
	auto a = ad_packet(3, 0x10, false);
	auto b = ad_packet(2, 0x20, true);
	std::vector<Qword> all = a;
	all.insert(all.end(), b.begin(), b.end());
	size_t cuts[] = {1, 3, 6, all.size()};
	size_t at = 0;
	for (size_t c : cuts) {
		g.push(Path::P3, std::vector<Qword>(all.begin() + std::ptrdiff_t(at), all.begin() + std::ptrdiff_t(c)));
		g.gif.run();
		const bool done = c == all.size();
		CHECK_EQ(g.gif.active() == Path::P3, !done);
		CHECK_EQ(bool(g.gif.stat() & GifUnit::kOph), !done);
		if (!done) {
			// Another path waits while PATH3's packet is open: P2Q.
			g.push(Path::P2, ad_packet(1, 0x99));
			g.gif.run();
			CHECK(g.gif.stat() & GifUnit::kP2q);
			CHECK_EQ((g.gif.stat() >> GifUnit::kApathShift) & 3, 3u);
		}
		at = c;
	}
	// PATH3's five writes and one end first, then the three PATH2 packets.
	CHECK_STR(g.sink.paths(), std::string("33333e2e2e2e"));
	CHECK_EQ(g.gif.packets(Path::P3), uint64_t(1));
	CHECK_EQ(g.gif.packets(Path::P2), uint64_t(3));
}

void test_priority() {
	Rig g;
	g.gif.write32(GifUnit::kCtrl, GifUnit::kPse);  // pause while all three queue
	g.push(Path::P3, ad_packet(1, 3));
	g.push(Path::P2, ad_packet(1, 2));
	g.push(Path::P1, ad_packet(1, 1));
	CHECK_EQ(g.gif.run(), size_t(0));
	const uint32_t s = g.gif.stat();
	CHECK(s & GifUnit::kPse);
	CHECK((s & (GifUnit::kP1q | GifUnit::kP2q | GifUnit::kP3q)) == (GifUnit::kP1q | GifUnit::kP2q | GifUnit::kP3q));
	g.gif.write32(GifUnit::kCtrl, 0);
	g.gif.run();
	CHECK_STR(g.sink.paths(), std::string("1e2e3e"));
	CHECK_EQ(g.gif.stat() & 0xffffffu, 0u);
	// A GS->EE bus direction (BUSDIR) stops the GIF as well.
	g.priv.write64(GsPrivRegs::kBase + GsPrivRegs::kBusdir, 1);
	g.push(Path::P2, ad_packet(1, 4));
	CHECK_EQ(g.gif.run(), size_t(0));
	CHECK(g.gif.stat() & GifUnit::kDir);
	g.priv.write64(GsPrivRegs::kBase + GsPrivRegs::kBusdir, 0);
	CHECK(g.gif.run() > 0);
}

void test_path3_masking() {
	struct Row {
		const char* how;
		bool use_mode;  // GIF_MODE.M3R, else VIF MSKPATH3 (M3P)
		uint32_t stat_bit;
	};
	const Row rows[] = {{"M3R", true, GifUnit::kM3r}, {"M3P", false, GifUnit::kM3p}};
	for (const Row& r : rows) {
		Rig g;
		auto mask = [&](bool on) {
			if (r.use_mode)
				g.gif.write32(GifUnit::kMode, on ? GifUnit::kM3r : 0);
			else
				g.gif.set_mskpath3(on);
		};
		// 1. Masked at a packet boundary: PATH3 does not start; PATH2 still runs.
		mask(true);
		CHECK(g.gif.stat() & r.stat_bit);
		g.push(Path::P3, ad_packet(2, 0x30));
		g.push(Path::P2, ad_packet(1, 0x20));
		g.gif.run();
		CHECK_STR(g.sink.paths(), std::string("2e"));
		CHECK(g.gif.stat() & GifUnit::kP3q);
		CHECK_EQ(g.gif.pending(Path::P3), size_t(3));
		// 2. Unmasked: it runs.
		mask(false);
		g.gif.run();
		CHECK_STR(g.sink.paths(), std::string("2e33e"));
		// 3. A mask set while a PATH3 packet is open lets that packet finish, then stops.
		g.sink.log.clear();
		auto p1 = ad_packet(2, 0x40), p2 = ad_packet(1, 0x50);
		g.push(Path::P3, std::vector<Qword>(p1.begin(), p1.begin() + 2));
		g.gif.run();
		mask(true);
		g.push(Path::P3, std::vector<Qword>(p1.begin() + 2, p1.end()));
		g.push(Path::P3, p2);
		g.gif.run();
		CHECK_STR(g.sink.paths(), std::string("33e"));
		CHECK_EQ(g.gif.pending(Path::P3), p2.size());
		mask(false);
		g.gif.run();
		CHECK_STR(g.sink.paths(), std::string("33e3e"));
		CHECK(!(g.gif.stat() & r.stat_bit));
		CHECK(g.gif.idle());
	}
}

void test_intermittent_mode() {
	Rig g;
	g.gif.write32(GifUnit::kMode, GifUnit::kImt);
	CHECK(g.gif.stat() & GifUnit::kImt);
	// PATH3 starts a 32-qword IMAGE; PATH1 and a DIRECTHL PATH2 arrive meanwhile.
	auto img = image_packet(32);
	g.push(Path::P3, std::vector<Qword>(img.begin(), img.begin() + 5));  // tag + 4 qwords
	g.gif.run();
	g.push(Path::P1, ad_packet(1, 0x11));
	g.push(Path::P3, std::vector<Qword>(img.begin() + 5, img.end()));
	g.gif.run();
	// After the first 8-qword slice PATH1 takes over; PATH3 then finishes.
	std::string seq;
	size_t first = 0;
	for (const Rec& r : g.sink.log) {
		if (r.kind == 'i' && seq.find('1') == std::string::npos)
			first += r.n;
		seq += r.kind == 'e' ? 'e' : char('0' + int(r.path));
	}
	CHECK_EQ(first, size_t(8));
	CHECK(seq.find("31e3") != std::string::npos);
	CHECK(g.gif.idle());
	CHECK(!(g.gif.stat() & GifUnit::kIp3));
	// While interrupted, IP3 is set: hold PATH1 open so PATH3 cannot resume.
	Rig h;
	h.gif.write32(GifUnit::kMode, GifUnit::kImt);
	auto big = image_packet(16);
	h.push(Path::P3, std::vector<Qword>(big.begin(), big.begin() + 1));
	h.gif.run();
	auto open = ad_packet(2, 0x1);
	h.push(Path::P1, std::vector<Qword>(open.begin(), open.begin() + 2));
	h.push(Path::P3, std::vector<Qword>(big.begin() + 1, big.end()));
	h.gif.run();
	CHECK(h.gif.stat() & GifUnit::kIp3);
	CHECK(h.gif.active() == Path::P1);
	h.push(Path::P1, std::vector<Qword>(open.begin() + 2, open.end()));
	h.gif.run();
	CHECK(h.gif.idle());
	// Without IMT, PATH1 waits for the whole IMAGE.
	Rig n;
	n.push(Path::P3, std::vector<Qword>(img.begin(), img.begin() + 5));
	n.gif.run();
	n.push(Path::P1, ad_packet(1, 0x11));
	n.push(Path::P3, std::vector<Qword>(img.begin() + 5, img.end()));
	n.gif.run();
	std::string s = n.sink.paths();
	CHECK_STR(s.substr(s.size() - 3), std::string("e1e"));
}

void test_gif_registers() {
	Rig g;
	auto pk = ad_packet(3, 0x1);
	g.push(Path::P3, std::vector<Qword>(pk.begin(), pk.begin() + 2));
	g.gif.run();
	CHECK_EQ(g.gif.read32(GifUnit::kTag0), uint32_t(pk[0].lo));
	CHECK_EQ(g.gif.read32(GifUnit::kTag3), uint32_t(pk[0].hi >> 32));
	CHECK_EQ(g.gif.read32(GifUnit::kCnt) & 0x7fff, 2u);  // two loops left
	CHECK_EQ(g.gif.read32(GifUnit::kP3tag) & 0xffff, uint32_t(3 | 0x8000));
	g.gif.write32(GifUnit::kCtrl, 1);  // RST
	CHECK(g.gif.idle());
	CHECK_EQ(g.gif.stat(), 0u);
}

// --- GS privileged registers -------------------------------------------------------------

constexpr uint32_t A(uint32_t off) { return GsPrivRegs::kBase + off; }

void test_csr_clear_semantics() {
	Rig g;
	GsPrivRegs& p = g.priv;
	CHECK_EQ(p.imr(), GsPrivRegs::kImrReset);
	CHECK_EQ((p.csr() >> 16) & 0xff, uint64_t(GsPrivRegs::kRev));
	CHECK_EQ((p.csr() >> 24) & 0xff, uint64_t(GsPrivRegs::kId));
	CHECK_EQ((p.csr() >> 14) & 3, 1u);  // FIFO empty
	// Masked VSINT: the bit rises, no interrupt.
	p.vsync(1);
	CHECK(p.csr() & GsPrivRegs::kVsint);
	CHECK(p.csr() & GsPrivRegs::kField);
	CHECK_EQ(g.irqs, 0);
	// Unmasking a pending interrupt raises it.
	p.write64(A(GsPrivRegs::kImr), 0x7f00 & ~(1u << 11));
	CHECK_EQ(g.irqs, 1);
	CHECK_EQ(p.imr(), 0x7700u);
	// Writing 0 changes nothing; writing 1 clears.
	p.write64(A(GsPrivRegs::kCsr), 0);
	CHECK(p.csr() & GsPrivRegs::kVsint);
	p.write32(A(GsPrivRegs::kCsr), GsPrivRegs::kVsint);
	CHECK(!(p.csr() & GsPrivRegs::kVsint));
	// One interrupt per rising edge: a second vsync without clearing raises none.
	p.vsync(0);
	CHECK_EQ(g.irqs, 2);
	CHECK(!(p.csr() & GsPrivRegs::kField));
	p.vsync(1);
	CHECK_EQ(g.irqs, 2);
	p.write64(A(GsPrivRegs::kCsr), GsPrivRegs::kVsint);
	p.vsync(0);
	CHECK_EQ(g.irqs, 3);
	// HSINT and EDWINT behave alike; FIELD is read-only through CSR.
	p.write64(A(GsPrivRegs::kImr), 0x7f00 & ~(1u << 10));
	p.hsync();
	p.hsync();
	CHECK_EQ(g.irqs, 4);
	p.edw();
	CHECK(p.csr() & GsPrivRegs::kEdwint);
	CHECK_EQ(g.irqs, 4);  // EDWMSK still set
	p.write64(A(GsPrivRegs::kCsr), GsPrivRegs::kHsint | GsPrivRegs::kEdwint | GsPrivRegs::kField);
	CHECK_EQ(p.csr() & 0x1f, GsPrivRegs::kVsint);
	// Reads: everything but SIGLBLID mirrors CSR; 32-bit reads split it.
	CHECK_EQ(p.read64(A(GsPrivRegs::kPmode)), p.csr());
	CHECK_EQ(p.read64(A(GsPrivRegs::kImr)), p.csr());
	CHECK_EQ(p.read32(A(GsPrivRegs::kCsr)), uint32_t(p.csr()));
	// RESET: registers cleared, IMR back to all masks.
	p.write64(A(GsPrivRegs::kDispfb1), 0x1234);
	p.write64(A(GsPrivRegs::kCsr), GsPrivRegs::kReset);
	CHECK_EQ(p.imr(), GsPrivRegs::kImrReset);
	CHECK_EQ(p.csr() & 0x201f, 0u);
	CHECK_EQ(p.display_reg(GsPrivRegs::kDispfb1), 0u);
}

void test_display_registers() {
	Rig g;
	struct Row { uint32_t off; uint64_t v; };
	const Row rows[] = {
		{GsPrivRegs::kPmode, 0x66}, {GsPrivRegs::kSmode1, 0x1}, {GsPrivRegs::kSmode2, 0x3},
		{GsPrivRegs::kSrfsh, 0x8}, {GsPrivRegs::kSynch1, 0x9}, {GsPrivRegs::kSynch2, 0xa},
		{GsPrivRegs::kSyncv, 0xb}, {GsPrivRegs::kDispfb1, 0xc}, {GsPrivRegs::kDisplay1, 0xd},
		{GsPrivRegs::kDispfb2, 0xe}, {GsPrivRegs::kDisplay2, 0xf}, {GsPrivRegs::kExtbuf, 0x10},
		{GsPrivRegs::kExtdata, 0x11}, {GsPrivRegs::kExtwrite, 0x12}, {GsPrivRegs::kBgcolor, 0x13},
	};
	for (const Row& r : rows) {
		g.priv.write64(A(r.off), r.v | (0xabcdull << 40));
		CHECK_EQ(g.priv.display_reg(r.off), r.v | (0xabcdull << 40));
		CHECK_EQ(g.sink.log.back().kind, 'p');
		CHECK_EQ(g.sink.log.back().reg, r.off);
	}
	// 32-bit halves.
	g.priv.write32(A(GsPrivRegs::kBgcolor), 0x11223344);
	g.priv.write32(A(GsPrivRegs::kBgcolor) + 4, 0x55);
	CHECK_EQ(g.priv.display_reg(GsPrivRegs::kBgcolor), 0x0000005511223344ull);
	CHECK_EQ(g.sink.log.size(), size_t(17));
}

void test_signal_finish_label() {
	Rig g;
	GsPrivRegs& p = g.priv;
	p.write64(A(GsPrivRegs::kImr), 0x7f00 & ~((1u << 8) | (1u << 9)));  // SIGNAL and FINISH unmasked
	// SIGNAL: SIGID = (SIGID & ~mask) | (id & mask), CSR.SIGNAL, an interrupt.
	std::vector<Qword> pk{GifTag::make(4, true, GifTag::kPacked, 1, desc::kAd)};
	pk.push_back(ad(reg::kSignal, 0x000000ff'12345678ull));        // mask 0xff, id 0x..78
	pk.push_back(ad(reg::kLabel, 0xffff0000'abcd1234ull));         // LBLID = 0xabcd0000
	pk.push_back(ad(reg::kSignal, 0x0000ff00'0000aa00ull));        // second SIGNAL: stalls
	pk.push_back(ad(reg::kFinish, 0));
	g.push(Path::P3, pk);
	g.gif.run();
	CHECK_EQ(p.siglblid() & 0xffffffff, 0x78u);
	CHECK_EQ(p.siglblid() >> 32, 0xabcd0000u);
	CHECK_EQ(g.irqs, 1);
	CHECK(p.signal_stalled());
	CHECK_EQ(g.gif.pending(Path::P3), size_t(1));  // FINISH not reached yet
	CHECK(g.gif.active() == Path::P3);
	// Clearing CSR.SIGNAL applies the queued SIGNAL and resumes; FINISH then completes.
	p.write64(A(GsPrivRegs::kCsr), GsPrivRegs::kSignal);
	CHECK(!p.signal_stalled());
	CHECK_EQ(p.siglblid() & 0xffffffff, 0xaa78u);
	CHECK(p.csr() & GsPrivRegs::kSignal);
	CHECK(p.csr() & GsPrivRegs::kFinish);
	CHECK_EQ(g.irqs, 3);  // queued SIGNAL, FINISH
	CHECK(g.gif.idle());
	// Clearing SIGNAL without a queued one just drops the bit.
	p.write64(A(GsPrivRegs::kCsr), GsPrivRegs::kSignal | GsPrivRegs::kFinish);
	CHECK_EQ(p.csr() & 3, 0u);
	// SIGLBLID reads back as written.
	p.write64(A(GsPrivRegs::kSiglblid), 0x1111222233334444ull);
	CHECK_EQ(p.read64(A(GsPrivRegs::kSiglblid)), 0x1111222233334444ull);
}

void test_clut_side_effects() {
	struct Row {
		uint8_t reg;
		uint32_t psm, cbp, cld;
		bool load;
	};
	const uint32_t T8 = 0x13, T4 = 0x14, C32 = 0x00;
	// One sequence; CBP0/CBP1 carry over between rows.
	const Row rows[] = {
		{reg::kTex0_1, T8, 10, 0, false},
		{reg::kTex0_1, T8, 10, 1, true},
		{reg::kTex0_1, C32, 10, 1, false},  // not an indexed format
		{reg::kTex0_1, T8, 20, 2, true},    // CBP0 = 20
		{reg::kTex0_2, T4, 20, 4, false},   // CBP == CBP0
		{reg::kTex0_2, T4, 21, 4, true},    // CBP0 = 21
		{reg::kTex0_1, T4, 30, 3, true},    // CBP1 = 30
		{reg::kTex0_1, T4, 30, 5, false},
		{reg::kTex0_1, T4, 31, 5, true},
		{reg::kTex0_1, T8, 31, 6, false},
		{reg::kTex0_1, T8, 31, 7, false},
		{reg::kTex2_1, T8, 40, 1, true},    // TEX2 merges the CLUT fields into TEX0
	};
	Rig g;
	std::vector<Qword> pk{GifTag::make(uint32_t(std::size(rows)), true, GifTag::kPacked, 1, desc::kAd)};
	for (const Row& r : rows) {
		const uint64_t v = (uint64_t(r.psm) << 20) | (uint64_t(r.cbp) << 37) | (uint64_t(r.cld) << 61);
		pk.push_back(ad(r.reg, v));
	}
	g.push(Path::P3, pk);
	g.gif.run();
	const auto w = g.sink.writes();
	CHECK_EQ(w.size(), std::size(rows));
	for (size_t i = 0; i < w.size() && i < std::size(rows); ++i) {
		CHECK_EQ(w[i].reg, uint32_t(rows[i].reg));
		CHECK_EQ(bool(w[i].flags & kClutLoad), rows[i].load);
	}
	// PACKED TEX0 (descriptor 6) carries the same flag.
	Rig h;
	h.push(Path::P3, {GifTag::make(1, true, GifTag::kPacked, 1, 0x6), Q((uint64_t(T8) << 20) | (1ull << 61), 0)});
	h.gif.run();
	CHECK(h.sink.writes().size() == 1 && (h.sink.writes()[0].flags & kClutLoad));
}

struct Test {
	const char* name;
	void (*fn)();
};
// Review probes R3, R4. A+D compares the whole address byte with
// SIGNAL/FINISH/LABEL [V Gif_Unit.cpp:24-91], so 0xE0-0xE2 touch no privileged state. A PATH3
// mask set between two tags of one open packet does not stop the packet [V Gif_Unit.h:937, the
// path is neither IDLE nor WAIT until EOP].
void test_review_probes() {
	{
		Rig g;
		g.priv.write64(A(GsPrivRegs::kImr), 0);
		std::vector<Qword> pk{GifTag::make(3, true, GifTag::kPacked, 1, desc::kAd)};
		pk.push_back(ad(0xE0, 0x000000ff'00000011ull));
		pk.push_back(ad(0xE1, 0));
		pk.push_back(ad(0xE2, 0xffffffff'00000022ull));
		g.push(Path::P3, pk);
		g.gif.run();
		CHECK_EQ(g.priv.siglblid(), 0ull);
		CHECK_EQ(g.priv.csr() & 3, 0u);
		CHECK_EQ(g.irqs, 0);
		CHECK_EQ(g.sink.writes().size(), size_t(3));
	}
	{
		Rig g;
		g.push(Path::P3, ad_packet(1, 0x30, false));
		g.gif.run();
		g.gif.write32(GifUnit::kMode, GifUnit::kM3r);
		g.push(Path::P3, ad_packet(1, 0x31, true));
		g.push(Path::P3, ad_packet(1, 0x32, true));
		g.gif.run();
		CHECK_STR(g.sink.paths(), std::string("33e"));
		CHECK_EQ(g.gif.pending(Path::P3), size_t(2));
	}
}

// The raw packet output: the same random traffic (every FLG mode, A+D SIGNAL/FINISH/LABEL,
// packets split across pushes, PATH3 masking and intermittent mode) through three units, one
// decoding only, one raw only and one doing both. The raw spans of each path concatenate to the
// qwords the decoding unit consumed, the order of paths matches, and every GIF and CSR side
// effect is the same.
void test_raw_passthrough() {
	struct Raw : GsRawSink {
		std::vector<Qword> by_path[3];
		std::string order;  // path of every span, runs collapsed
		void gs_raw(Path p, const Qword* d, size_t n) override {
			by_path[int(p) - 1].insert(by_path[int(p) - 1].end(), d, d + n);
			const char c = char('0' + int(p));
			if (order.empty() || order.back() != c)
				order += c;
		}
	};
	uint64_t seed = 0x9e3779b97f4a7c15ull;
	auto rnd = [&seed](uint32_t n) {
		seed ^= seed << 13;
		seed ^= seed >> 7;
		seed ^= seed << 17;
		return uint32_t(seed % n);
	};
	for (int round = 0; round < 40; ++round) {
		Rig dec, raw, both;
		Raw r_raw, r_both;
		raw.gif.set_output(&r_raw, false);
		both.gif.set_output(&r_both, true);
		Rig* rigs[3] = {&dec, &raw, &both};
		for (Rig* g : rigs)
			g->priv.write64(A(GsPrivRegs::kImr), 0x7f00 & ~((1u << 8) | (1u << 9)));
		std::vector<Qword> pushed[3];
		for (int op = 0; op < 60; ++op) {
			const uint32_t k = rnd(10);
			if (k == 0) {  // GIF_MODE.IMT / M3R
				const uint32_t m = rnd(4) ? GifUnit::kImt * rnd(2) : GifUnit::kM3r;
				for (Rig* g : rigs)
					g->gif.write32(GifUnit::kMode, m);
			} else if (k == 1) {  // MSKPATH3
				const bool on = rnd(3) == 0;
				for (Rig* g : rigs)
					g->gif.set_mskpath3(on);
			} else if (k == 2) {  // release a SIGNAL stall
				for (Rig* g : rigs)
					g->priv.write64(A(GsPrivRegs::kCsr), GsPrivRegs::kSignal);
			} else {  // a packet on a random path, in up to three pushes
				const Path p = Path(1 + rnd(3));
				std::vector<Qword> pk;
				const uint32_t tags = 1 + rnd(3);
				for (uint32_t t = 0; t < tags; ++t) {
					const bool eop = t + 1 == tags;
					const uint32_t flg = rnd(4), nloop = rnd(5), nreg = 1 + rnd(4);
					uint64_t rg = 0;
					for (uint32_t i = 0; i < nreg; ++i)
						rg |= uint64_t(rnd(4) == 0 ? desc::kAd : rnd(16)) << (4 * i);
					pk.push_back(GifTag::make(nloop, eop, uint8_t(flg), nreg, rg, rnd(2) != 0, rnd(0x800)));
					const uint32_t n = GifTag::parse(pk.back()).data_qwords();
					for (uint32_t i = 0; i < n; ++i) {
						const uint32_t pick = rnd(16);
						const uint8_t ar = pick == 0 ? reg::kSignal : pick == 1 ? reg::kFinish : pick == 2 ? reg::kLabel : 0x47;
						pk.push_back(Q(uint64_t(rnd(0xffff)) | (uint64_t(rnd(0xffff)) << 32), ar));
					}
				}
				size_t at = 0;
				while (at < pk.size()) {
					const size_t n = std::min(pk.size() - at, size_t(1 + rnd(uint32_t(pk.size()))));
					const bool hl = p == Path::P2 && rnd(2) == 0;
					for (Rig* g : rigs) {
						g->gif.push(p, pk.data() + at, n, hl);
						g->gif.run();
					}
					pushed[int(p) - 1].insert(pushed[int(p) - 1].end(), pk.begin() + std::ptrdiff_t(at),
					                          pk.begin() + std::ptrdiff_t(at + n));
					at += n;
				}
			}
			for (Rig* g : rigs)
				g->gif.run();
			CHECK_EQ(raw.gif.stat(), dec.gif.stat());
			CHECK_EQ(both.gif.stat(), dec.gif.stat());
			CHECK_EQ(raw.priv.csr(), dec.priv.csr());
			CHECK_EQ(raw.priv.siglblid(), dec.priv.siglblid());
			CHECK_EQ(raw.irqs, dec.irqs);
			CHECK_EQ(raw.gif.read32(GifUnit::kCnt), dec.gif.read32(GifUnit::kCnt));
		}
		CHECK(raw.sink.writes().empty());
		CHECK_EQ(both.sink.log.size(), dec.sink.log.size());
		std::string dec_order;  // path order of the decoded records (packet ends dropped)
		for (const Rec& x : dec.sink.log) {
			if (x.kind == 'e' || x.kind == 'p')
				continue;
			const char c = char('0' + int(x.path));
			if (dec_order.empty() || dec_order.back() != c)
				dec_order += c;
		}
		// Tags without data reach only the raw output, so the decoded order is a subsequence.
		size_t at = 0;
		for (char c : r_raw.order)
			if (at < dec_order.size() && dec_order[at] == c)
				++at;
		CHECK_EQ(at, dec_order.size());
		CHECK_STR(r_raw.order, r_both.order);
		for (int p = 0; p < 3; ++p) {
			const size_t left = raw.gif.pending(Path(p + 1));
			CHECK_EQ(left, dec.gif.pending(Path(p + 1)));
			CHECK_EQ(r_raw.by_path[p].size() + left, pushed[p].size());
			bool same = r_raw.by_path[p].size() == r_both.by_path[p].size();
			for (size_t i = 0; same && i < r_raw.by_path[p].size(); ++i)
				same = r_raw.by_path[p][i].lo == pushed[p][i].lo && r_raw.by_path[p][i].hi == pushed[p][i].hi &&
				       r_both.by_path[p][i].lo == pushed[p][i].lo;
			CHECK(same);
		}
	}
}

const Test kTests[] = {
	{"tag_parse", test_tag_parse},
	{"packed_expansion_table", test_packed_expansion_table},
	{"packed_stream", test_packed_stream},
	{"reglist", test_reglist},
	{"image_and_disabled", test_image_and_disabled},
	{"nloop_zero", test_nloop_zero},
	{"eop_across_pushes", test_eop_across_pushes},
	{"priority", test_priority},
	{"path3_masking", test_path3_masking},
	{"intermittent_mode", test_intermittent_mode},
	{"gif_registers", test_gif_registers},
	{"csr_clear_semantics", test_csr_clear_semantics},
	{"display_registers", test_display_registers},
	{"signal_finish_label", test_signal_finish_label},
	{"clut_side_effects", test_clut_side_effects},
	{"review_probes", test_review_probes},
	{"raw_passthrough", test_raw_passthrough},
};

}  // namespace

int main(int argc, char** argv) {
	std::setlocale(LC_ALL, "C");
	int ran = 0;
	for (const Test& t : kTests) {
		if (argc > 1 && std::strcmp(argv[1], t.name) != 0)
			continue;
		const int before = g_fail;
		t.fn();
		std::printf("%s %s\n", g_fail == before ? "ok  " : "FAIL", t.name);
		++ran;
	}
	if (ran == 0) {
		std::printf("no test named %s\n", argc > 1 ? argv[1] : "");
		return 2;
	}
	return g_fail ? 1 : 0;
}
