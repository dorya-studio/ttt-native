// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_vu tests: hand-assembled synthetic VU1 microprograms (generated data only).
#include "rt_vu/vu.h"

#include <algorithm>
#include <clocale>
#include <cmath>
#include <cstring>
#include <vector>

#include "rc_helpers/vu_efu.h"
#include "rt_test.h"

using namespace rt::vu;
using rt::gif::Qword;

#define CHECK RT_CHECK
#define CHECK_EQ RT_CHECK_EQ

namespace {

// ---- a tiny assembler -------------------------------------------------------------------
constexpr uint32_t XYZW = 0xf, X = 8, Y = 4;
constexpr uint32_t kE = 1u << 30, kD = 1u << 28, kT = 1u << 27, kI = 1u << 31;

constexpr uint32_t up(uint32_t op, uint32_t dest, uint32_t ft, uint32_t fs, uint32_t fd) {
	return (dest << 21) | (ft << 16) | (fs << 11) | (fd << 6) | op;
}
// An FD-table upper op: row (bits 6-10) and column (bits 0-1).
constexpr uint32_t upfd(uint32_t row, uint32_t col, uint32_t dest, uint32_t ft, uint32_t fs) {
	return (dest << 21) | (ft << 16) | (fs << 11) | (row << 6) | 0x3c | col;
}
constexpr uint32_t UNOP = upfd(0x0b, 3, 0, 0, 0);
constexpr uint32_t LNOP = 0x8000033cu;  // MOVE with an empty dest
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
constexpr uint32_t iaddi(uint32_t it, uint32_t is, int32_t imm5) {
	return 0x80000000u | (it << 16) | (is << 11) | ((uint32_t(imm5) & 31) << 6) | 0x32;
}

struct Host : VuHost {
	std::vector<std::vector<Qword>> kicks;
	uint32_t top = 0, itop = 0;
	int irqs = 0;
	bool last_t = false;
	void xgkick(const Qword* q, size_t n) override { kicks.emplace_back(q, q + n); }
	uint32_t vif_top() override { return top; }
	uint32_t vif_itop() override { return itop; }
	void interrupt(bool tbit) override {
		++irqs;
		last_t = tbit;
	}
};

struct Rig {
	Host host;
	Vu1 vu{host};
	uint32_t n = 0;
	void pair(uint32_t upper, uint32_t lower) {
		std::memcpy(vu.micro() + n * 8, &lower, 4);
		std::memcpy(vu.micro() + n * 8 + 4, &upper, 4);
		++n;
	}
	void vf(unsigned r, uint32_t x, uint32_t y, uint32_t z, uint32_t w) {
		rc_u128& v = vu.regs().vf[r];
		v.lo = uint64_t(x) | uint64_t(y) << 32;
		v.hi = uint64_t(z) | uint64_t(w) << 32;
	}
	uint32_t lane(unsigned r, unsigned l) const {
		const rc_u128& v = vu.regs().vf[r];
		const uint64_t h = l < 2 ? v.lo : v.hi;
		return uint32_t(h >> (32 * (l & 1)));
	}
	uint32_t vi(unsigned i) const { return vu.regs().vi[i]; }
	void mem(uint32_t qaddr, uint64_t lo, uint64_t hi) {
		std::memcpy(vu.data() + qaddr * 16, &lo, 8);
		std::memcpy(vu.data() + qaddr * 16 + 8, &hi, 8);
	}
	void end() {  // E bit pair plus its delay slot
		pair(UNOP | kE, LNOP);
		pair(UNOP, LNOP);
	}
	Stop go(uint64_t cycles = 10000) {
		vu.start(0);
		return vu.run(cycles);
	}
};

constexpr uint32_t f1 = 0x3f800000, f2 = 0x40000000, f3 = 0x40400000, f4 = 0x40800000;

}  // namespace

RT_TEST(vector_transform) {
	Rig r;
	// v' = M v with M's columns in VF1-VF4 (the usual MULA/MADDA/MADD chain).
	r.vf(1, f2, 0, 0, 0);
	r.vf(2, 0, f3, 0, 0);
	r.vf(3, 0, 0, f4, 0);
	r.vf(4, 0x41200000 /*10*/, 0x41a00000 /*20*/, 0x41f00000 /*30*/, f1);
	r.mem(0, uint64_t(f1) | uint64_t(f2) << 32, uint64_t(f3) | uint64_t(f1) << 32);
	r.pair(UNOP, lo7(0x00, XYZW, 5, 0, 0));                // LQ VF5, 0(VI0)
	r.pair(upfd(6, 0, XYZW, 5, 1), LNOP);                  // MULAx ACC, VF1, VF5x
	r.pair(upfd(2, 1, XYZW, 5, 2), LNOP);                  // MADDAy ACC, VF2, VF5y
	r.pair(upfd(2, 2, XYZW, 5, 3), LNOP);                  // MADDAz ACC, VF3, VF5z
	r.pair(up(0x0b, XYZW, 5, 4, 6), LNOP);                 // MADDw VF6, VF4, VF5w
	r.pair(UNOP | kE, lo7(0x01, XYZW, 0, 6, 1));           // SQ VF6, 1(VI0)
	r.pair(UNOP, LNOP);
	CHECK(r.go() == Stop::Ebit);
	uint32_t out[4];
	std::memcpy(out, r.vu.data() + 16, 16);
	CHECK_EQ(out[0], 0x41400000u);  // 12
	CHECK_EQ(out[1], 0x41d00000u);  // 26
	CHECK_EQ(out[2], 0x42280000u);  // 42
	CHECK_EQ(out[3], f1);
	CHECK_EQ(r.vu.stats().pairs, 7u);
}

RT_TEST(loop_branches) {
	Rig r;
	r.pair(UNOP, iaddiu(1, 0, 5));            // 0: VI1 = 5
	r.pair(UNOP, iaddi(2, 2, 1));             // 1: loop: VI2 += 1
	r.pair(UNOP, isubiu(1, 1, 1));            // 2: VI1 -= 1
	r.pair(UNOP, lo7(0x29, 0, 0, 1, -3));     // 3: IBNE VI0, VI1, loop
	r.pair(UNOP, iaddi(3, 3, 2));             // 4: delay slot: VI3 += 2
	r.end();
	CHECK(r.go() == Stop::Ebit);
	CHECK_EQ(r.vi(1), 0u);
	CHECK_EQ(r.vi(2), 5u);
	CHECK_EQ(r.vi(3), 10u);
	CHECK_EQ(r.vu.stats().pairs, 23u);
}

RT_TEST(flags_mac_status) {
	Rig r;
	r.vf(2, f1, 0xbf800000, f2, f3);
	r.vu.regs().vi[4] = 0xffff;
	r.pair(up(0x2c, XYZW, 2, 2, 1), LNOP);                       // SUB VF1, VF2, VF2 -> zeros
	r.pair(UNOP, lo7(0x1a, 0, 1, 4, 0));                          // FMAND VI1, VI4
	r.pair(UNOP, (0x16u << 25) | (1u << 21) | (3u << 16) | 0x7ff); // FSAND VI3, 0xfff
	r.pair(up(0x2a, X | Y, 2, 2, 5), LNOP);                      // MUL.xy VF5 = (1, 1): clears Z for x,y
	r.pair(UNOP, lo7(0x1a, 0, 6, 4, 0));                          // FMAND VI6, VI4
	r.end();
	CHECK(r.go() == Stop::Ebit);
	CHECK_EQ(r.vi(1), 0x000fu);  // Z for x, y, z, w
	CHECK_EQ(r.vi(3), 0x041u);   // Z and sticky Z
	CHECK_EQ(r.vi(6), 0x0000u);  // MUL.xy: nonzero positive, z and w unselected
	CHECK_EQ(r.vi(16) & 0xfffu, 0x040u);  // cause cleared, sticky kept
	CHECK_EQ(r.lane(5, 0), f1);
}

RT_TEST(clip_fcand) {
	Rig r;
	r.vf(1, f2, 0xc0000000, 0x3f000000, f1);
	r.vf(2, 0, 0, 0, f1);
	r.pair(upfd(7, 3, 0xe, 2, 1), LNOP);              // CLIP VF1xyz, VF2w
	r.pair(UNOP, (0x12u << 25) | 0x000001);           // FCAND VI1, +x
	r.pair(UNOP, lo7(0x1c, 0, 2, 0, 0));              // FCGET VI2
	r.pair(UNOP, (0x10u << 25) | 0x000009);           // FCEQ: VI1 = clip == 9
	r.end();
	CHECK(r.go() == Stop::Ebit);
	CHECK_EQ(r.vi(18), 0x09u);  // +x, -y
	CHECK_EQ(r.vi(2), 0x09u);
	CHECK_EQ(r.vi(1), 1u);
}

RT_TEST(xgkick_packet) {
	Rig r;
	// Tag 1: PACKED, NLOOP 1, NREG 1 (A+D), no EOP; tag 2: REGLIST NLOOP 1 NREG 3, EOP.
	r.mem(0x10, 1ull | (1ull << 60), 0xe);
	r.mem(0x11, 0x1234, 0x06);
	r.mem(0x12, 1ull | (1ull << 15) | (1ull << 58) | (3ull << 60), 0x000);
	r.mem(0x13, 0xa, 0xb);
	r.mem(0x14, 0xc, 0xdead);
	r.mem(0x15, 0xffff, 0xffff);  // past the packet
	r.pair(UNOP, iaddiu(1, 0, 0x10));
	r.pair(UNOP, t3(0x6c, 0, 0, 1));  // XGKICK VI1
	r.end();
	CHECK(r.go() == Stop::Ebit);
	CHECK_EQ(r.host.kicks.size(), 1u);
	if (r.host.kicks.size() == 1) {
		CHECK_EQ(r.host.kicks[0].size(), 5u);
		CHECK_EQ(r.host.kicks[0][1].lo, 0x1234u);
		CHECK_EQ(r.host.kicks[0][4].hi, 0xdeadu);
	}
	// Wrap at 16 KiB: a one-qword packet tag at the last quadword, data at 0.
	Rig w;
	w.mem(0x3ff, 1ull | (1ull << 15) | (1ull << 60), 0xe);
	w.mem(0, 0x77, 0x06);
	w.pair(UNOP, iaddiu(1, 0, 0x3ff));
	w.pair(UNOP, t3(0x6c, 0, 0, 1));
	w.end();
	w.go();
	CHECK_EQ(w.host.kicks.size(), 1u);
	if (w.host.kicks.size() == 1) {
		CHECK_EQ(w.host.kicks[0].size(), 2u);
		CHECK_EQ(w.host.kicks[0][1].lo, 0x77u);
	}
}

namespace {
struct GsRec : rt::gif::GsSink {
	std::vector<rt::gif::GsWrite> w;
	int ends = 0;
	void gs_write(const rt::gif::GsWrite& x) override { w.push_back(x); }
	void gs_image(rt::gif::Path, const Qword*, size_t) override {}
	void gs_packet_end(rt::gif::Path) override { ++ends; }
	void gs_priv_write(uint32_t, uint64_t) override {}
};
struct GifHost : VuHost {
	rt::gif::GifUnit* gif = nullptr;
	void xgkick(const Qword* q, size_t n) override {
		gif->push(rt::gif::Path::P1, q, n);
		gif->run();
	}
};
}  // namespace

RT_TEST(xgkick_rt_gif) {
	GsRec sink;
	rt::gif::GsPrivRegs priv{&sink};
	rt::gif::GifUnit gif{sink, priv};
	GifHost host;
	host.gif = &gif;
	Vu1 vu{host};
	const uint64_t q[4] = {1ull | (1ull << 15) | (1ull << 60), 0xe, 0x0000000000000006ull, 0x00};  // PRIM = 6 via A+D
	std::memcpy(vu.data(), q, sizeof q);
	const uint32_t prog[] = {t3(0x6c, 0, 0, 0), UNOP | kE, LNOP, UNOP};
	std::memcpy(vu.micro(), prog, sizeof prog);
	vu.start(0);
	CHECK(vu.run(100) == Stop::Ebit);
	CHECK_EQ(sink.w.size(), 1u);
	if (!sink.w.empty()) {
		CHECK_EQ(sink.w[0].reg, 0x00u);
		CHECK_EQ(sink.w[0].value, 6u);
		CHECK(sink.w[0].path == rt::gif::Path::P1);
	}
	CHECK_EQ(sink.ends, 1);
}

RT_TEST(ebit_delay_slot) {
	Rig r;
	r.pair(UNOP | kE, iaddiu(1, 0, 1));
	r.pair(UNOP, iaddiu(2, 0, 2));  // the E bit's delay slot runs
	r.pair(UNOP, iaddiu(3, 0, 3));  // never
	CHECK(r.go() == Stop::Ebit);
	CHECK_EQ(r.vi(1), 1u);
	CHECK_EQ(r.vi(2), 2u);
	CHECK_EQ(r.vi(3), 0u);
	CHECK_EQ(r.vu.tpc(), 16u);
	CHECK(!r.vu.running());
	CHECK(r.vu.run(10) == Stop::Idle);
	// MSCNT-style continue runs from TPC.
	r.vu.start(kContinue);
	r.pair(UNOP, LNOP);
	r.vu.run(1);
	CHECK_EQ(r.vi(3), 3u);
}

RT_TEST(q_latency) {
	Rig r;
	r.vf(1, f4, 0, 0, 0);
	r.vf(2, f2, 0, 0, 0);
	r.pair(UNOP, t3(0x38, 0, 2, 1));                 // DIV Q, VF1x, VF2x
	r.pair(UNOP, LNOP);
	r.pair(UNOP, t3(0x3b, 0, 0, 0));                 // WAITQ
	r.pair(up(0x1c, X, 0, 1, 3) | kE, LNOP);         // MULq.x VF3, VF1, Q
	r.pair(UNOP, LNOP);
	r.vu.start(0);
	CHECK(r.vu.run(2) == Stop::Budget);
	CHECK_EQ(r.vi(22), 0u);  // not there yet
	CHECK(r.vu.run(100) == Stop::Ebit);
	CHECK_EQ(r.vi(22), f2);
	CHECK_EQ(r.lane(3, 0), 0x41000000u);  // 8
	CHECK_EQ(r.vu.stats().q_stalls, 5u);
	// Divide by zero: D in STATUS (cause bit 5, sticky bit 11) once Q lands.
	Rig z;
	z.vf(1, f1, 0, 0, 0);
	z.pair(UNOP, t3(0x38, 0, 2, 1));
	z.pair(UNOP, t3(0x3b, 0, 0, 0));
	z.end();
	z.go();
	CHECK_EQ(z.vi(22), 0x7fffffffu);
	CHECK_EQ(z.vi(16) & 0x820u, 0x820u);
}

RT_TEST(efu_p) {
	Rig r;
	r.vf(1, f1, f2, f3, f4);
	r.vf(4, f2, 0, 0, 0);
	r.pair(UNOP, t3(0x76, 0, 0, 1));                 // ESUM P, VF1
	r.pair(UNOP, t3(0x7b, 0, 0, 0));                 // WAITP
	r.pair(UNOP, t3(0x64, X, 2, 0));                 // MFP.x VF2
	r.pair(UNOP, t3(0x7a, 0, 0, 4));                 // ERCPR P, VF4x
	r.pair(UNOP, t3(0x7b, 0, 0, 0));
	r.pair(UNOP, t3(0x64, Y, 2, 0));                 // MFP.y VF2
	r.pair(UNOP, t3(0x70, 0, 0, 1));                 // ESADD 1 + 4 + 9 = 14
	r.end();
	CHECK(r.go() == Stop::Ebit);
	CHECK_EQ(r.lane(2, 0), 0x41200000u);  // 10
	CHECK_EQ(r.lane(2, 1), 0x3f000000u);  // 0.5
	CHECK_EQ(r.vi(23), 0x41600000u);      // the end flushes P: 14
	CHECK_EQ(r.vu.stats().p_stalls, 11u + 11u);
}

// The EFU's series (rc_helpers/vu_efu.h) against the functions they approximate: a wrong
// coefficient shows up as an error far above these bounds (measured: atan 4.3e-7, sin 1.8e-7,
// e^-x 1.2e-6 relative). The documented domains: EATAN x >= 0, EATANxy an angle in [0, pi/2],
// ESIN [-pi/2, pi/2]; EEXP on [0, 1].
RT_TEST(efu_series) {
	auto w = [](float v) { uint32_t u; std::memcpy(&u, &v, 4); return u; };
	auto fl = [](uint32_t u) { float v; std::memcpy(&v, &u, 4); return double(v); };
	double ea = 0, e2 = 0, es = 0, ee = 0;
	for (int i = 0; i <= 20000; ++i) {
		const float x = float(i * 0.005);  // 0 .. 100
		ea = std::max(ea, std::fabs(fl(rc_vu_efu_atan(w(x))) - std::atan(double(x))));
		const double ang = 1.5707963267948966 * i / 20000.0;
		const float cx = float(3.0 * std::cos(ang)), cy = float(3.0 * std::sin(ang));
		e2 = std::max(e2, std::fabs(fl(rc_vu_efu_model(0x74u, w(cx), w(cy), 0, 0, 0)) - std::atan2(double(cy), double(cx))));
		const float s = float(-1.5707963267948966 + 3.141592653589793 * i / 20000.0);
		es = std::max(es, std::fabs(fl(rc_vu_efu_model(0x7cu, 0, 0, 0, 0, w(s))) - std::sin(double(s))));
		const float xe = float(i / 20000.0);
		ee = std::max(ee, std::fabs(fl(rc_vu_efu_model(0x7eu, 0, 0, 0, 0, w(xe))) / std::exp(-double(xe)) - 1.0));
	}
	CHECK(ea < 6e-7);
	CHECK(e2 < 6e-7);
	CHECK(es < 3e-7);
	CHECK(ee < 2e-6);
	CHECK_EQ(rc_vu_efu_atan(0x3F800000u), 0x3F490FDAu);  // EATAN(1): t = 0 leaves pi/4 alone
	CHECK_EQ(rc_vu_efu_model(0x7au, 0, 0, 0, 0, 0u), 0x7FFFFFFFu);           // ERCPR 0: +max
	CHECK_EQ(rc_vu_efu_model(0x7au, 0, 0, 0, 0, 0x80000000u), 0xFFFFFFFFu);  // ERCPR -0: -max
	CHECK_EQ(rc_vu_efu_latency(0x7bu), 0u);  // WAITP is not an EFU operation
}

RT_TEST(ibit_immediate) {
	Rig r;
	r.vf(1, f2, 0, 0, 0);
	r.pair(UNOP | kI, f3);                   // LOI 3.0
	r.pair(up(0x1e, X, 0, 1, 2), LNOP);      // MULi.x VF2, VF1, I
	r.end();
	CHECK(r.go() == Stop::Ebit);
	CHECK_EQ(r.vi(21), f3);
	CHECK_EQ(r.lane(2, 0), 0x40c00000u);  // 6
}

RT_TEST(pair_read_old) {
	Rig r;
	r.vf(1, 0x40a00000, 0, 0, 0);  // 5
	r.vf(2, f3, 0, 0, 0);
	r.mem(0, f4, 0);
	r.pair(up(0x03, X, 0, 0, 1), lo7(0x01, X, 0, 1, 1));   // ADDw.x VF1 = 1 | SQ.x VF1 (old), 1(VI0)
	r.pair(up(0x28, X, 0, 2, 3), lo7(0x00, X, 2, 0, 0));   // ADD.x VF3 = VF2 (old) | LQ.x VF2
	r.end();
	CHECK(r.go() == Stop::Ebit);
	uint32_t m;
	std::memcpy(&m, r.vu.data() + 16, 4);
	CHECK_EQ(m, 0x40a00000u);
	CHECK_EQ(r.lane(1, 0), f1);
	CHECK_EQ(r.lane(3, 0), f3);
	CHECK_EQ(r.lane(2, 0), f4);
}

// The pair merge keeps only the upper op's targets aside: where both halves write one register
// and the upper value changed it, the upper result wins (whole register); an upper write of an
// unchanged value lets the lower write stand; an upper FTOI target (ft) is merged as fd is.
RT_TEST(pair_merge_targets) {
	Rig r;
	r.vf(2, f3, f3, 0, 0);
	r.vf(5, f2, f4, 0, 0);
	r.vf(6, 0, 0, 0, 0);
	r.vf(7, f1, 0, 0, 0);
	r.mem(0, uint64_t(f4) << 32, 0);
	r.pair(up(0x03, X, 0, 0, 1), t3(0x30, X, 1, 2));        // ADDw.x VF1 = 1 | MOVE.x VF1 = VF2 (3)
	r.pair(upfd(5, 0, X, 4, 5), lo7(0x00, Y, 4, 0, 0));     // FTOI0.x VF4 = VF5 | LQ.y VF4
	r.pair(up(0x28, X, 0, 7, 8), t3(0x30, X, 8, 2));        // ADD.x VF8 = VF7 + VF0 (1) | MOVE.x VF8 = 3
	r.pair(up(0x28, X, 0, 6, 9), t3(0x30, X, 9, 2));        // ADD.x VF9 = 0 (unchanged) | MOVE.x VF9 = 3
	r.end();
	CHECK(r.go() == Stop::Ebit);
	CHECK_EQ(r.lane(1, 0), f1);   // upper wins
	CHECK_EQ(r.lane(4, 0), 2u);   // FTOI0 of 2.0
	CHECK_EQ(r.lane(4, 1), 0u);   // the lower LQ.y into the same register is dropped
	CHECK_EQ(r.lane(8, 0), f1);
	CHECK_EQ(r.lane(9, 0), f3);   // the upper wrote the old value: the lower write stands
	CHECK_EQ(r.lane(0, 3), f1);   // VF0 untouched
}

// VU0 micro mode in place: 4 KiB memories with VU0's wrap (code at the last pair runs on at
// pair 0; data address 0x1010 is 0x0010), the register file of an attached EE context used in
// place, and reset() touching only RcEe::vu0.
RT_TEST(vu0_in_place) {
	Host host;
	std::vector<uint8_t> code(kVu0MemSize, 0), data(kVu0MemSize, 0);
	RcEe ee{};
	ee.pc = 0x1234u;
	ee.vu0.vi[28] = 0x55u;  // FBRST: not a micro-mode register
	Vu1 vu(host, code.data(), data.data(), kVu0MemSize, &ee);
	CHECK_EQ(vu.mem_size(), kVu0MemSize);
	CHECK(&vu.regs() == &ee.vu0);
	CHECK_EQ(ee.pc, 0x1234u);
	ee.vu0.vi[28] = 0x55u;
	auto put = [&](uint32_t idx, uint32_t upper, uint32_t lower) {
		std::memcpy(code.data() + idx * 8, &lower, 4);
		std::memcpy(code.data() + idx * 8 + 4, &upper, 4);
	};
	const uint32_t last = kVu0MemSize / 8 - 1;
	const uint64_t lo = uint64_t(f1) | uint64_t(f2) << 32, hi = uint64_t(f3) | uint64_t(f4) << 32;
	std::memcpy(data.data() + 0x10, &lo, 8);
	std::memcpy(data.data() + 0x18, &hi, 8);
	put(last, UNOP, lo7(0x00, XYZW, 1, 0, 0x101));      // LQ VF1, 0x101(VI0): byte 0x1010 -> 0x0010
	put(0, UNOP, lo7(0x01, XYZW, 0, 1, 0x102));         // SQ VF1, 0x102(VI0): byte 0x1020 -> 0x0020
	put(1, up(0x28, XYZW, 3, 1, 2) | kE, LNOP);         // ADD VF2 = VF1 + VF3 (in place)
	put(2, UNOP, LNOP);
	ee.vu0.vf[3].lo = f1;
	vu.start(last);
	CHECK(vu.run(100) == Stop::Ebit);
	uint32_t out[4];
	std::memcpy(out, data.data() + 0x20, 16);
	CHECK_EQ(out[0], f1);
	CHECK_EQ(out[3], f4);
	CHECK_EQ(uint32_t(ee.vu0.vf[2].lo), f2);  // 1 + 1
	CHECK_EQ(uint32_t(ee.vu0.vf[2].lo >> 32), f2);
	CHECK_EQ(ee.vu0.vi[vi::kTpc], 3u * 8u);
	CHECK_EQ(ee.vu0.vi[28], 0x55u);
	CHECK_EQ(ee.pc, 0x1234u);
	vu.reset();
	CHECK_EQ(ee.pc, 0x1234u);
	CHECK_EQ(uint32_t(ee.vu0.vf[2].lo), 0u);
}

RT_TEST(xtop_itop) {
	Rig r;
	r.host.top = 0x123;
	r.host.itop = 0x45;
	r.pair(UNOP, t3(0x68, 0, 1, 0));  // XTOP VI1
	r.pair(UNOP, t3(0x69, 0, 2, 0));  // XITOP VI2
	r.end();
	CHECK(r.go() == Stop::Ebit);
	CHECK_EQ(r.vi(1), 0x123u);
	CHECK_EQ(r.vi(2), 0x45u);
}

RT_TEST(dbit_tbit) {
	Rig r;
	r.pair(UNOP | kT, iaddiu(1, 0, 1));
	r.pair(UNOP, iaddiu(2, 0, 2));
	r.end();
	CHECK(r.go() == Stop::Ebit);  // TE clear: the T bit does nothing
	CHECK_EQ(r.vi(2), 2u);
	Rig t;
	t.pair(UNOP | kT, iaddiu(1, 0, 1));
	t.pair(UNOP, iaddiu(2, 0, 2));
	t.end();
	t.vu.set_debug_enables(false, true);
	CHECK(t.go() == Stop::Tbit);
	CHECK_EQ(t.vi(1), 1u);
	CHECK_EQ(t.vi(2), 0u);
	CHECK_EQ(t.host.irqs, 1);
	CHECK(t.host.last_t);
	Rig d;
	d.pair(UNOP | kD, LNOP);
	d.end();
	d.vu.set_debug_enables(true, false);
	CHECK(d.go() == Stop::Dbit);
	CHECK(!d.host.last_t);
}

RT_TEST(unknown_opcode) {
	Rig r;
	r.pair(UNOP, 0x7fu << 25);
	r.end();
	CHECK(r.go() == Stop::Unknown);
	CHECK(!r.vu.running());
}

RT_TEST(bal_jr) {
	Rig r;
	r.pair(UNOP, lo7(0x21, 0, 15, 0, 3));   // 0: BAL VI15, pair 4
	r.pair(UNOP, iaddiu(1, 0, 1));          // 1: delay slot
	r.pair(UNOP | kE, iaddiu(2, 0, 2));     // 2: return point, ends
	r.pair(UNOP, LNOP);                     // 3
	r.pair(UNOP, lo7(0x24, 0, 0, 15, 0));   // 4: JR VI15
	r.pair(UNOP, iaddiu(3, 0, 3));          // 5: delay slot
	CHECK(r.go() == Stop::Ebit);
	CHECK_EQ(r.vi(15), 2u);
	CHECK_EQ(r.vi(1), 1u);
	CHECK_EQ(r.vi(2), 2u);
	CHECK_EQ(r.vi(3), 3u);
	CHECK_EQ(r.vu.tpc(), 32u);
}

// ---- Tier C and the decode cache ------------------------------------------------------------

namespace {
uint32_t qword_lane(Rig& r, uint32_t qaddr, unsigned l) {
	uint32_t v;
	std::memcpy(&v, r.vu.data() + qaddr * 16 + l * 4, 4);
	return v;
}
}  // namespace

RT_TEST(tier_c_fmac) {
	// The MULA/MADDA/MADD chain of vector_transform: small integers, exact in both tiers.
	Rig r;
	r.vu.set_tier(Tier::C);
	CHECK(r.vu.tier() == Tier::C);
	r.vf(1, f2, 0, 0, 0);
	r.vf(2, 0, f3, 0, 0);
	r.vf(3, 0, 0, f4, 0);
	r.vf(4, 0x41200000, 0x41a00000, 0x41f00000, f1);
	r.mem(0, uint64_t(f1) | uint64_t(f2) << 32, uint64_t(f3) | uint64_t(f1) << 32);
	r.pair(UNOP, lo7(0x00, XYZW, 5, 0, 0));       // LQ VF5, 0(VI0)
	r.pair(upfd(6, 0, XYZW, 5, 1), LNOP);         // MULAx
	r.pair(upfd(2, 1, XYZW, 5, 2), LNOP);         // MADDAy
	r.pair(upfd(2, 2, XYZW, 5, 3), LNOP);         // MADDAz
	r.pair(up(0x0b, XYZW, 5, 4, 6), LNOP);        // MADDw VF6, VF4, VF5w
	r.pair(UNOP | kE, lo7(0x01, XYZW, 0, 6, 1));  // SQ VF6, 1(VI0)
	r.pair(UNOP, LNOP);
	CHECK(r.go() == Stop::Ebit);
	CHECK_EQ(qword_lane(r, 1, 0), 0x41400000u);
	CHECK_EQ(qword_lane(r, 1, 1), 0x41d00000u);
	CHECK_EQ(qword_lane(r, 1, 2), 0x42280000u);
	CHECK_EQ(qword_lane(r, 1, 3), f1);

	// The clamp rules: exponent 255 operands are +-FLT_MAX, an overflow stays FLT_MAX (round
	// toward zero), a denormal operand is zero, and the chop: (1 + 2^-23)^2 rounds down.
	Rig c;
	c.vu.set_tier(Tier::C);
	c.vf(1, 0x7fffffffu, 0xff800000u, 0x00000001u, 0x3f800001u);
	c.vf(2, f1, f2, f2, 0x3f800001u);
	c.pair(up(0x2a, XYZW, 2, 1, 3), LNOP);  // MUL VF3, VF1, VF2
	c.end();
	CHECK(c.go() == Stop::Ebit);
	CHECK_EQ(c.lane(3, 0), 0x7f7fffffu);
	CHECK_EQ(c.lane(3, 1), 0xff7fffffu);
	CHECK_EQ(c.lane(3, 2), 0u);
	CHECK_EQ(c.lane(3, 3), 0x3f800002u);  // 1 + 2^-22 + 2^-46, chopped
	CHECK_EQ(c.vi(17), 0xc042u);           // MAC: O x, O y, S y, Z z
	// The host's rounding mode is back to nearest after run().
	volatile float one = 1.0f, three = 3.0f;
	const float third = one / three;
	uint32_t tb;
	std::memcpy(&tb, &third, 4);
	CHECK_EQ(tb, 0x3eaaaaabu);
}

RT_TEST(tier_c_host_mode_in_xgkick) {
	// XGKICK's host callback (SoftGs drawing) runs in the host's own rounding mode, not Tier C's.
	struct ModeHost : Host {
		uint32_t third = 0;
		void xgkick(const Qword* q, size_t n) override {
			volatile float one = 1.0f, three = 3.0f;
			const float t = one / three;
			std::memcpy(&third, &t, 4);
			Host::xgkick(q, n);
		}
	};
	ModeHost host;
	Vu1 vu{host};
	vu.set_tier(Tier::C);
	const uint64_t tag = 0x8000ull;  // EOP, NLOOP 0
	std::memcpy(vu.data(), &tag, 8);
	auto put = [&](uint32_t i, uint32_t upper, uint32_t lower) {
		std::memcpy(vu.micro() + i * 8, &lower, 4);
		std::memcpy(vu.micro() + i * 8 + 4, &upper, 4);
	};
	put(0, UNOP, t3(0x6c, 0, 0, 0));  // XGKICK VI0
	put(1, UNOP | kE, LNOP);
	put(2, UNOP, LNOP);
	vu.start(0);
	CHECK(vu.run(100) == Stop::Ebit);
	CHECK_EQ(host.kicks.size(), size_t(1));
	CHECK_EQ(host.third, 0x3eaaaaabu);  // round to nearest (RZ would give 0x3eaaaaaa)
}

RT_TEST(tier_c_add_matches_a) {
	// ADD and SUB of normal operands (exponents 100-154, results in range): Tier C's guard mask
	// plus round-toward-zero gives Tier A's words exactly.
	uint32_t seed = 12345u;
	auto rnd = [&] {
		seed = seed * 1664525u + 1013904223u;
		return seed;
	};
	int mismatches = 0;
	for (int it = 0; it < 500; ++it) {
		uint32_t a[4], b[4];
		for (unsigned l = 0; l < 4; ++l) {
			a[l] = (rnd() & 0x807FFFFFu) | ((100u + rnd() % 55u) << 23);
			b[l] = (rnd() & 0x807FFFFFu) | ((100u + rnd() % 55u) << 23);
		}
		uint32_t out[2][2][4];
		for (int tier = 0; tier < 2; ++tier)
			for (int op = 0; op < 2; ++op) {
				Rig r;
				r.vu.set_tier(tier ? Tier::C : Tier::A);
				r.vf(1, a[0], a[1], a[2], a[3]);
				r.vf(2, b[0], b[1], b[2], b[3]);
				r.pair(up(op ? 0x2c : 0x28, XYZW, 2, 1, 3), LNOP);  // ADD / SUB VF3, VF1, VF2
				r.end();
				r.go();
				for (unsigned l = 0; l < 4; ++l) out[tier][op][l] = r.lane(3, l);
			}
		for (int op = 0; op < 2; ++op)
			for (unsigned l = 0; l < 4; ++l)
				if (out[0][op][l] != out[1][op][l]) ++mismatches;
	}
	CHECK_EQ(mismatches, 0);
}

RT_TEST(tier_c_lazy_flags) {
	// flags_mac_status under Tier C: the same MAC and STATUS where they are read.
	Rig r;
	r.vu.set_tier(Tier::C);
	r.vf(2, f1, 0xbf800000, f2, f3);
	r.vu.regs().vi[4] = 0xffff;
	r.pair(up(0x2c, XYZW, 2, 2, 1), LNOP);                        // SUB VF1, VF2, VF2 -> zeros
	r.pair(UNOP, lo7(0x1a, 0, 1, 4, 0));                           // FMAND VI1, VI4
	r.pair(UNOP, (0x16u << 25) | (1u << 21) | (3u << 16) | 0x7ff);  // FSAND VI3, 0xfff
	r.pair(up(0x2a, X | Y, 2, 2, 5), LNOP);                       // MUL.xy VF5
	// One pair: SUB.y (negative y) with FMAND in the lower slot, which sees MUL.xy's flags,
	// then FMAND VI6 in the next pair, which sees SUB.y's.
	r.vf(7, 0, f1, 0, 0);
	r.pair(up(0x2c, Y, 7, 0, 8), lo7(0x1a, 0, 9, 4, 0));          // SUB.y VF8, VF0, VF7 | FMAND VI9
	r.pair(UNOP, lo7(0x1a, 0, 6, 4, 0));                           // FMAND VI6, VI4
	r.end();
	CHECK(r.go() == Stop::Ebit);
	CHECK_EQ(r.vi(1), 0x000fu);
	CHECK_EQ(r.vi(3), 0x041u);
	CHECK_EQ(r.vi(9), 0x0000u);           // MUL.xy: nonzero positive
	CHECK_EQ(r.vi(6), 0x0040u);           // SUB.y: S for y
	CHECK_EQ(r.vi(17), 0x0040u);
	CHECK_EQ(r.vi(16) & 0xfffu, 0x0c2u);  // S cause; sticky Z and S
	// The sticky field gains the flags of FMACs nobody read: SUB (zeros), then MUL (nonzero),
	// then FSAND sees sticky Z without a Z cause, as in Tier A.
	for (Tier t : {Tier::A, Tier::C}) {
		Rig s;
		s.vu.set_tier(t);
		s.vf(2, f1, f2, f3, f4);
		s.pair(up(0x2c, XYZW, 2, 2, 1), LNOP);                        // SUB VF1, VF2, VF2
		s.pair(up(0x2a, XYZW, 2, 2, 5), LNOP);                        // MUL VF5, VF2, VF2
		s.pair(UNOP, (0x16u << 25) | (1u << 21) | (3u << 16) | 0x7ff);  // FSAND VI3, 0xfff
		s.end();
		CHECK(s.go() == Stop::Ebit);
		CHECK_EQ(s.vi(3), 0x040u);
	}
	CHECK_EQ(r.lane(8, 1), 0xbf800000u);
}

RT_TEST(tier_c_div) {
	Rig r;
	r.vu.set_tier(Tier::C);
	r.vf(1, f4, 0, 0, 0);
	r.vf(2, f2, 0, 0, 0);
	r.pair(UNOP, t3(0x38, 0, 2, 1));          // DIV Q, VF1x, VF2x
	r.pair(UNOP, t3(0x3b, 0, 0, 0));          // WAITQ
	r.pair(up(0x1c, X, 0, 1, 3), LNOP);       // MULq.x VF3, VF1, Q
	r.pair(UNOP, t3(0x3a, 0, 1, 2));          // RSQRT Q, VF2x / sqrt(VF1x) = 2 / 2
	r.pair(UNOP, t3(0x3b, 0, 0, 0));
	r.pair(up(0x1c, Y, 0, 1, 3), LNOP);       // MULq.y VF3, VF1, Q
	r.end();
	CHECK(r.go() == Stop::Ebit);
	CHECK_EQ(r.lane(3, 0), 0x41000000u);  // 4 * 2
	CHECK_EQ(r.lane(3, 1), 0u);           // VF1y = 0
	CHECK_EQ(r.vi(22), f1);
	Rig z;
	z.vu.set_tier(Tier::C);
	z.vf(1, f1, 0, 0, 0);
	z.pair(UNOP, t3(0x38, 0, 2, 1));  // DIV by zero
	z.pair(UNOP, t3(0x3b, 0, 0, 0));
	z.end();
	z.go();
	CHECK_EQ(z.vi(22), 0x7f7fffffu);  // +FLT_MAX in Tier C
	CHECK_EQ(z.vi(16) & 0x820u, 0x820u);
	// ESQRT and ERCPR on the host.
	Rig e;
	e.vu.set_tier(Tier::C);
	e.vf(1, f4, 0, 0, 0);
	e.pair(UNOP, t3(0x78, 0, 0, 1));  // ESQRT P, VF1x
	e.pair(UNOP, t3(0x7b, 0, 0, 0));  // WAITP
	e.pair(UNOP, t3(0x64, X, 2, 0));  // MFP.x VF2
	e.pair(UNOP, t3(0x7a, 0, 0, 1));  // ERCPR P, VF1x
	e.pair(UNOP, t3(0x7b, 0, 0, 0));
	e.pair(UNOP, t3(0x64, Y, 2, 0));  // MFP.y VF2
	e.end();
	CHECK(e.go() == Stop::Ebit);
	CHECK_EQ(e.lane(2, 0), f2);
	CHECK_EQ(e.lane(2, 1), 0x3e800000u);  // 0.25
}

RT_TEST(decode_cache) {
	// A pair is decoded once and re-decoded when its code words change (a new MPG upload).
	for (Tier t : {Tier::A, Tier::C}) {
		Rig r;
		r.vu.set_tier(t);
		r.vf(1, f1, f1, f1, f1);
		r.vf(2, f2, f2, f2, f2);
		r.pair(up(0x28, XYZW, 2, 1, 3), LNOP);  // ADD VF3, VF1, VF2
		r.end();
		CHECK(r.go() == Stop::Ebit);
		CHECK_EQ(r.lane(3, 0), f3);
		const uint64_t d0 = r.vu.stats().decodes;
		CHECK_EQ(d0, 3u);
		CHECK(r.go() == Stop::Ebit);
		CHECK_EQ(r.vu.stats().decodes, d0);  // all hits
		r.n = 0;
		r.pair(up(0x2a, XYZW, 2, 2, 3), LNOP);  // MUL VF3, VF2, VF2 (the upload replaced pair 0)
		CHECK(r.go() == Stop::Ebit);
		CHECK_EQ(r.lane(3, 0), f4);
		CHECK_EQ(r.vu.stats().decodes, d0 + 1u);
	}
}

int main(int argc, char** argv) {
	std::setlocale(LC_ALL, "C");
	return rt_test::run_all(argc, argv);
}
