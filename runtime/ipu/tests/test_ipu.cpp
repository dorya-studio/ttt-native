// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_ipu tests (runtime/ipu/README.md). Every bitstream is built here from the MPEG-2 code
// tables (ISO/IEC 13818-2 tables B-1, B-2, B-12, B-13, B-14) [T]; no movie data.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "idct.h"
#include "rt_dmac.h"
#include "rt_ipu.h"
#include "rt_mem.h"
#include "rt_test.h"

namespace {

struct Bits {
	std::vector<uint8_t> b;
	unsigned n = 0;
	Bits &put(uint32_t v, unsigned len) {
		for (unsigned i = len; i-- > 0;) {
			if ((n & 7) == 0) b.push_back(0);
			if ((v >> i) & 1) b.back() = static_cast<uint8_t>(b.back() | (0x80u >> (n & 7)));
			++n;
		}
		return *this;
	}
	Bits &str(const char *s) {
		for (; *s; ++s) put(*s == '1' ? 1u : 0u, 1);
		return *this;
	}
	Bits &align() {
		while (n & 7) put(0, 1);
		return *this;
	}
	// Pads to whole quadwords (plus extra zero quadwords).
	std::vector<uint8_t> qws(unsigned extra = 0) const {
		std::vector<uint8_t> v = b;
		while (v.size() % 16) v.push_back(0);
		v.resize(v.size() + extra * 16u, 0);
		return v;
	}
};

struct Env {
	RtIpu *ipu = rt_ipu_create();
	int irqs = 0;
	static void on_irq(void *u) { ++static_cast<Env *>(u)->irqs; }
	Env() {
		const RtIpuHooks h = {&Env::on_irq, nullptr, this};
		rt_ipu_set_hooks(ipu, &h);
	}
	~Env() { rt_ipu_destroy(ipu); }
	Env(const Env &) = delete;
	Env &operator=(const Env &) = delete;
	void push(const std::vector<uint8_t> &v) {
		for (size_t i = 0; i + 16 <= v.size(); i += 16) RT_CHECK(rt_ipu_fifo_push(ipu, v.data() + i) == 1);
	}
	std::vector<uint8_t> pop_all() {
		std::vector<uint8_t> out;
		uint8_t q[16];
		while (rt_ipu_fifo_pop(ipu, q)) out.insert(out.end(), q, q + 16);
		return out;
	}
	void cmd(uint32_t v) { rt_ipu_write32(ipu, RT_IPU_CMD, v); }
	uint32_t ctrl() { return rt_ipu_read32(ipu, RT_IPU_CTRL); }
	bool busy() { return (ctrl() & RT_IPU_CTRL_BUSY) != 0; }
	void setiq(uint8_t value) {
		std::vector<uint8_t> m(64, value);
		push(m);
		cmd(RT_IPU_SETIQ << 28);
		RT_CHECK(!busy());
	}
};

uint32_t op(uint32_t code) { return code << 28; }

// One intra block: luma or chroma DC difference, then the listed (sign, level-1 run-0) AC
// coefficients ("11s" in table B-14), then EOB ("10").
void block(Bits &b, bool luma, int dc_diff, const std::vector<int> &ac_signs = {}) {
	if (dc_diff == 0) {
		b.str(luma ? "100" : "00");
	} else {
		// Size 3 differences only (3..7 or -7..-3), enough for these tests.
		b.str(luma ? "101" : "110");
		b.put(static_cast<uint32_t>(dc_diff > 0 ? dc_diff : dc_diff + 7), 3);
	}
	for (int s : ac_signs) b.str("11").put(s < 0 ? 1u : 0u, 1);
	b.str("10");
}

void mb_all_dc(Bits &b, int ydc, int cdc = 0) {
	for (int i = 0; i < 4; i++) block(b, true, i == 0 ? ydc : 0);
	block(b, false, cdc);
	block(b, false, 0);
}

int16_t s16_at(const std::vector<uint8_t> &v, size_t i) {
	int16_t x;
	std::memcpy(&x, v.data() + 2 * i, 2);
	return x;
}

} // namespace

RT_TEST(registers) {
	Env e;
	rt_ipu_write32(e.ipu, RT_IPU_CTRL, 0xFFFFFFFFu & ~RT_IPU_CTRL_RST);
	// Writable bits 0x47f30000; IDP 3 becomes 1.
	RT_CHECK_EQ(e.ctrl(), (0x47f30000u & ~RT_IPU_CTRL_RST & ~(3u << 16)) | (1u << 16));
	rt_ipu_write32(e.ipu, RT_IPU_CTRL, RT_IPU_CTRL_RST);
	RT_CHECK_EQ(e.ctrl() & RT_IPU_CTRL_BUSY, 0u);
	RT_CHECK(e.irqs >= 1);
	RT_CHECK_EQ(rt_ipu_read64(e.ipu, RT_IPU_TOP) >> 63, 0u);
	RT_CHECK_EQ(rt_ipu_read32(e.ipu, RT_IPU_BP), 0u);
}

RT_TEST(bclr_bp) {
	Env e;
	e.push(std::vector<uint8_t>(48, 0xAA));
	RT_CHECK_EQ(rt_ipu_read32(e.ipu, RT_IPU_BP), (1u << 8) | (2u << 16));
	RT_CHECK_EQ(e.ctrl() & 0xF, 1u);
	e.cmd(op(RT_IPU_BCLR) | 0x25);
	RT_CHECK_EQ(rt_ipu_read32(e.ipu, RT_IPU_BP), 0x25u);
	RT_CHECK(!e.busy());
}

RT_TEST(fdec) {
	Env e;
	std::vector<uint8_t> q(16, 0);
	q[0] = 0x12; q[1] = 0x34; q[2] = 0x56; q[3] = 0x78; q[4] = 0x9A;
	e.cmd(op(RT_IPU_FDEC) | 4); // skip 4 bits
	RT_CHECK(e.busy());
	RT_CHECK_EQ(rt_ipu_read64(e.ipu, RT_IPU_CMD) >> 63, 1u);
	e.push(q);
	RT_CHECK(!e.busy());
	RT_CHECK_EQ(rt_ipu_read32(e.ipu, RT_IPU_CMD), 0x23456789u);
	RT_CHECK_EQ(rt_ipu_read32(e.ipu, RT_IPU_TOP), 0x23456789u);
	RT_CHECK_EQ(rt_ipu_read32(e.ipu, RT_IPU_BP) & 0x7F, 4u); // FDEC does not consume
}

RT_TEST(vdec_mbai) {
	struct Case { const char *code; uint32_t want; };
	// Table B-1: "1" = 1, "011" = 2, "0011" = 4, "0000 0011 000" = 33; escape = 0xb0023.
	const Case cases[] = {{"1", 0x10001}, {"011", 0x30002}, {"0011", 0x40004},
	                      {"00000011000", 0xB0021}, {"00000001000", 0xB0023}, {"00000000000", 0}};
	for (const Case &c : cases) {
		Env e;
		Bits b;
		b.str(c.code);
		e.push(b.qws(1));
		e.cmd(op(RT_IPU_VDEC) | (0u << 26));
		RT_CHECK(!e.busy());
		RT_CHECK_EQ(rt_ipu_read32(e.ipu, RT_IPU_CMD), c.want);
		RT_CHECK_EQ((e.ctrl() & RT_IPU_CTRL_ECD) != 0, c.want == 0);
	}
}

RT_TEST(vdec_mbtype) {
	// I pictures (table B-2): "1" intra, "01" intra+quant; P pictures (B-3): "1" = MC+coded.
	Env e;
	Bits b;
	b.str("1").str("01");
	e.push(b.qws(1));
	rt_ipu_write32(e.ipu, RT_IPU_CTRL, 1u << RT_IPU_CTRL_PCT_SHIFT);
	e.cmd(op(RT_IPU_VDEC) | (1u << 26));
	RT_CHECK_EQ(rt_ipu_read32(e.ipu, RT_IPU_CMD), 1u);
	e.cmd(op(RT_IPU_VDEC) | (1u << 26));
	RT_CHECK_EQ(rt_ipu_read32(e.ipu, RT_IPU_CMD), 17u);
	Env p;
	Bits pb;
	pb.str("1");
	p.push(pb.qws(1));
	rt_ipu_write32(p.ipu, RT_IPU_CTRL, 2u << RT_IPU_CTRL_PCT_SHIFT);
	p.cmd(op(RT_IPU_VDEC) | (1u << 26));
	RT_CHECK_EQ(rt_ipu_read32(p.ipu, RT_IPU_CMD), static_cast<uint32_t>(8 | 2 | 128)); // FWD|PATTERN|MC_FRAME
}

RT_TEST(setiq_cmd_peek) {
	Env e;
	std::vector<uint8_t> m(80, 0);
	for (int i = 0; i < 64; i++) m[static_cast<size_t>(i)] = static_cast<uint8_t>(i);
	m[64] = 0xDE; m[65] = 0xAD; m[66] = 0xBE; m[67] = 0xEF;
	e.push(m);
	e.cmd(op(RT_IPU_SETIQ));
	RT_CHECK(!e.busy());
	RT_CHECK(e.irqs >= 1);
	// After SETIQ, IPU_CMD shows the next 32 bits of the stream.
	RT_CHECK_EQ(rt_ipu_read32(e.ipu, RT_IPU_CMD), 0xDEADBEEFu);
}

// IPU_TOP is latched at a command's end and IPU_CMD keeps its last word when fewer than 32 bits
// are buffered; VDEC waits for 32 bits behind its code (README, deviations).
RT_TEST(top_latched_cmd_stale) {
	Env e;
	std::vector<uint8_t> q(16, 0);
	q[0] = 0x12; q[1] = 0x34; q[2] = 0x56; q[3] = 0x78;
	q[4] = 0x9A; q[5] = 0xBC; q[6] = 0xDE; q[7] = 0xF0;
	e.push(q);
	e.cmd(op(RT_IPU_FDEC));
	RT_CHECK(!e.busy());
	RT_CHECK_EQ(rt_ipu_read64(e.ipu, RT_IPU_TOP), uint64_t(0x12345678u));
	// A FIFO write does not move TOP, though IPU_CMD (DATA of FDEC) stays.
	std::vector<uint8_t> q2(16, 0xFF);
	e.push(q2);
	RT_CHECK_EQ(rt_ipu_read64(e.ipu, RT_IPU_TOP), uint64_t(0x12345678u));
	// BCLR to bit 112 of an empty FIFO: CMD keeps its last word, TOP is untouched.
	e.cmd(op(RT_IPU_BCLR) | 112u);
	RT_CHECK_EQ(rt_ipu_read32(e.ipu, RT_IPU_CMD), 0x12345678u);
	RT_CHECK_EQ(rt_ipu_read64(e.ipu, RT_IPU_TOP), uint64_t(0x12345678u));
	// One quadword at bit 112 leaves 16 bits: VDEC (address increment "1") waits, TOP shows bit 63.
	std::vector<uint8_t> q3(16, 0);
	q3[14] = 0x80;
	e.push(q3);
	e.cmd(op(RT_IPU_VDEC));
	RT_CHECK(e.busy());
	RT_CHECK_EQ(rt_ipu_read64(e.ipu, RT_IPU_TOP), (uint64_t(1) << 63) | 0x12345678u);
	// 32 more bits behind the code: VDEC ends (increment 1, length 1) and TOP is latched again.
	std::vector<uint8_t> q4(16, 0);
	q4[0] = 0xCA; q4[1] = 0xFE;
	e.push(q4);
	RT_CHECK(!e.busy());
	RT_CHECK_EQ(rt_ipu_read32(e.ipu, RT_IPU_CMD), 0x00010001u);
	RT_CHECK_EQ(rt_ipu_read64(e.ipu, RT_IPU_TOP), uint64_t(0xCAFEu << 1));  // 15 zero bits, then CAFE
}

RT_TEST(bdec_dc_only) {
	Env e;
	e.setiq(16);
	Bits b;
	mb_all_dc(b, 5);
	b.align().put(0, 8).put(0, 8).put(1, 8).put(0xB3, 8);
	e.push(b.qws(1));
	e.cmd(op(RT_IPU_BDEC) | (1u << 27) | (1u << 26) | (8u << 16)); // MBI, DCR, QSC 8
	const auto out = e.pop_all();
	RT_CHECK_EQ(out.size(), 768u);
	RT_CHECK(!e.busy());
	// Block 0 DC = (128 + 5) << 3, so the IDCT gives 133; the others stay at 133 by prediction.
	RT_CHECK_EQ(s16_at(out, 0), 133);
	RT_CHECK_EQ(s16_at(out, 15 * 16 + 15), 133);
	RT_CHECK_EQ(s16_at(out, 256), 128); // Cb
	RT_CHECK_EQ(s16_at(out, 320), 128); // Cr
	RT_CHECK((e.ctrl() & RT_IPU_CTRL_SCD) != 0);
	RT_CHECK_EQ(rt_ipu_read32(e.ipu, RT_IPU_TOP), 0x000001B3u);
	RT_CHECK_EQ((e.ctrl() >> 8) & 0x3F, 0x3Fu);
}

RT_TEST(bdec_ac_vs_reference) {
	Env e;
	e.setiq(16);
	Bits b;
	block(b, true, 5, {+1}); // DC and one AC at zigzag position 1 (u=1, v=0)
	for (int i = 0; i < 3; i++) block(b, true, 0);
	block(b, false, 0);
	block(b, false, 0);
	b.align().put(0x000001B3u, 32);
	e.push(b.qws(1));
	e.cmd(op(RT_IPU_BDEC) | (1u << 27) | (1u << 26) | (8u << 16)); // quantizer_scale 16
	const auto out = e.pop_all();
	RT_CHECK_EQ(out.size(), 768u);
	// AC value (1 * 16 * 16) >> 4 = 16. Reference: the separable 2-D IDCT.
	const double pi = 3.14159265358979323846;
	int worst = 0;
	for (int y = 0; y < 8; y++)
		for (int x = 0; x < 8; x++) {
			const double f = 1064.0 / 8.0 + 0.25 * (1.0 / std::sqrt(2.0)) * 16.0 * std::cos((2 * x + 1) * pi / 16.0);
			const int d = std::abs(s16_at(out, static_cast<size_t>(y * 16 + x)) - static_cast<int>(std::lround(f)));
			if (d > worst) worst = d;
		}
	RT_CHECK(worst <= 1);
	RT_CHECK(s16_at(out, 0) > s16_at(out, 7)); // the cosine falls left to right
}

// IEEE Std 1180-1990's accuracy test of the inverse DCT (src/idct.h), as the standard describes
// it [T]: its random generator, blocks of integers in [-L, H] for (L, H) = (256, 255), (5, 5) and
// (300, 300), each also negated, 10,000 blocks per run; the forward DCT in double precision,
// rounded and clipped to [-2048, 2047]; the reference inverse DCT in double precision and the
// tested one, both rounded and clipped to [-256, 255]. Limits: peak error 1 at every position,
// mean square error at most 0.06 per position and 0.02 over all, mean error at most 0.015 per
// position and 0.0015 over all, and all-zero input gives all-zero output.
RT_TEST(idct_ieee1180) {
	const double pi = 3.14159265358979323846;
	double cs[8][8];  // cs[u][x] = (C(u) / 2) cos((2x + 1) u pi / 16)
	for (int u = 0; u < 8; ++u)
		for (int x = 0; x < 8; ++x) cs[u][x] = (u == 0 ? std::sqrt(0.5) : 1.0) / 2.0 * std::cos((2 * x + 1) * u * pi / 16.0);
	struct Run {
		int L, H, sign;
	};
	const Run runs[] = {{256, 255, 1}, {5, 5, 1}, {300, 300, 1}, {256, 255, -1}, {5, 5, -1}, {300, 300, -1}};
	for (const Run &run : runs) {
		uint32_t randx = 1;
		auto rnd = [&](int L, int H) {
			randx = randx * 1103515245u + 12345u;
			const double x = double(randx & 0x7ffffffeu) / double(0x7fffffff) * double(L + H + 1);
			return int(x) - L;
		};
		long long err_sum[64] = {}, err_sq[64] = {};
		int peak = 0;
		for (int n = 0; n < 10000; ++n) {
			double f[64], t[64];
			for (int i = 0; i < 64; ++i) f[i] = run.sign * rnd(run.L, run.H);
			// Forward DCT: F(u, v) = sum_x sum_y cs[u][x] cs[v][y] f(x, y), rounded and clipped.
			for (int y = 0; y < 8; ++y)
				for (int u = 0; u < 8; ++u) {
					double a = 0;
					for (int x = 0; x < 8; ++x) a += cs[u][x] * f[8 * y + x];
					t[8 * y + u] = a;
				}
			int32_t coef[64];
			for (int v = 0; v < 8; ++v)
				for (int u = 0; u < 8; ++u) {
					double a = 0;
					for (int y = 0; y < 8; ++y) a += cs[v][y] * t[8 * y + u];
					coef[8 * v + u] = std::clamp(static_cast<int32_t>(std::floor(a + 0.5)), -2048, 2047);
				}
			// Reference inverse DCT in double precision.
			for (int v = 0; v < 8; ++v)
				for (int x = 0; x < 8; ++x) {
					double a = 0;
					for (int u = 0; u < 8; ++u) a += cs[u][x] * coef[8 * v + u];
					t[8 * v + x] = a;
				}
			int ref[64];
			for (int y = 0; y < 8; ++y)
				for (int x = 0; x < 8; ++x) {
					double a = 0;
					for (int v = 0; v < 8; ++v) a += cs[v][y] * t[8 * v + x];
					ref[8 * y + x] = std::clamp(static_cast<int>(std::floor(a + 0.5)), -256, 255);
				}
			rt::ipu::idct8x8(coef);
			for (int i = 0; i < 64; ++i) {
				const int e = std::clamp<int>(coef[i], -256, 255) - ref[i];
				err_sum[i] += e;
				err_sq[i] += e * e;
				peak = std::max(peak, std::abs(e));
			}
		}
		double omse = 0, ome = 0, pmse = 0, pme = 0;
		for (int i = 0; i < 64; ++i) {
			pmse = std::max(pmse, double(err_sq[i]) / 10000.0);
			pme = std::max(pme, std::abs(double(err_sum[i])) / 10000.0);
			omse += double(err_sq[i]);
			ome += double(err_sum[i]);
		}
		omse /= 640000.0;
		ome = std::abs(ome) / 640000.0;
		std::printf("ieee1180 L=%d H=%d sign=%+d: peak %d, pmse %.4f, omse %.5f, pme %.4f, ome %.5f\n", run.L, run.H,
		            run.sign, peak, pmse, omse, pme, ome);
		RT_CHECK(peak <= 1);
		RT_CHECK(pmse <= 0.06);
		RT_CHECK(omse <= 0.02);
		RT_CHECK(pme <= 0.015);
		RT_CHECK(ome <= 0.0015);
	}
	int32_t zero[64] = {};
	rt::ipu::idct8x8(zero);
	for (int i = 0; i < 64; ++i) RT_CHECK_EQ(zero[i], 0);
}

RT_TEST(bdec_starve_resume) {
	Env e;
	e.setiq(16);
	Bits b;
	std::vector<int> signs;
	for (int i = 0; i < 60; i++) signs.push_back((i & 1) ? -1 : 1); // 180 bits of AC codes
	block(b, true, -5, signs);
	for (int i = 0; i < 3; i++) block(b, true, 0);
	block(b, false, 0);
	block(b, false, 0);
	b.align().put(0x000001B3u, 32);
	const auto data = b.qws(1);
	RT_CHECK(data.size() >= 48u);
	e.cmd(op(RT_IPU_BDEC) | (1u << 27) | (1u << 26) | (8u << 16));
	RT_CHECK(e.busy());
	RT_CHECK_EQ(rt_ipu_read64(e.ipu, RT_IPU_TOP) >> 63, 1u);
	std::vector<uint8_t> out;
	size_t first_out = 0;
	for (size_t i = 0; i < data.size(); i += 16) {
		if (out.empty()) RT_CHECK(e.busy());
		e.push(std::vector<uint8_t>(data.begin() + static_cast<ptrdiff_t>(i), data.begin() + static_cast<ptrdiff_t>(i + 16)));
		const auto got = e.pop_all();
		if (out.empty() && !got.empty()) first_out = i + 16;
		out.insert(out.end(), got.begin(), got.end());
	}
	RT_CHECK(first_out >= 32u); // the macroblock spans two quadwords: nothing after the first
	RT_CHECK_EQ(out.size(), 768u);
	if (out.size() != 768u) return;
	RT_CHECK_EQ(s16_at(out, 8 * 16 + 8), 123); // block 3: DC only, prediction 128 - 5
	RT_CHECK(!e.busy());
	RtIpuStats st;
	rt_ipu_stats(e.ipu, &st);
	RT_CHECK(st.starved >= 2);
}

// Two non-intra BDEC macroblocks (MBI clear: MACROBLOCK_PATTERN) with the non-intra matrix:
// coded block pattern 0x20 ("1010", Y0 only) with one first-table coefficient "1s" of +1,
// then pattern 0x01 ("01011", Cr only) with -1. Value ((2 * 1 + 1) * 16 * 16) >> 5 = 24
// so the IDCT gives a flat 3 (or -3, not clamped: a residual).
RT_TEST(bdec_non_intra_residual) {
	Env e;
	std::vector<uint8_t> m(64, 16);
	e.push(m);
	e.cmd((RT_IPU_SETIQ << 28) | (1u << 27)); // the non-intra matrix
	RT_CHECK(!e.busy());
	Bits b;
	b.str("1010").str("1").put(0, 1).str("10");
	b.str("01011").str("1").put(1, 1).str("10");
	b.align().put(0x000001B3u, 32);
	e.push(b.qws(1));
	e.cmd(op(RT_IPU_BDEC) | (8u << 16)); // non-intra, QSC 8 (quantizer_scale 16)
	auto out = e.pop_all();
	RT_CHECK_EQ(out.size(), 768u);
	if (out.size() != 768u) return;
	RT_CHECK_EQ((e.ctrl() >> 8) & 0x3F, 0x20u);
	RT_CHECK_EQ(s16_at(out, 0), 3);
	RT_CHECK_EQ(s16_at(out, 7 * 16 + 7), 3);
	RT_CHECK_EQ(s16_at(out, 8), 0);       // Y1 not coded
	RT_CHECK_EQ(s16_at(out, 8 * 16), 0);  // Y2 not coded
	RT_CHECK_EQ(s16_at(out, 256), 0);     // Cb
	RT_CHECK_EQ(s16_at(out, 320), 0);     // Cr
	e.cmd(op(RT_IPU_BDEC) | (8u << 16));
	out = e.pop_all();
	RT_CHECK_EQ(out.size(), 768u);
	if (out.size() != 768u) return;
	RT_CHECK_EQ((e.ctrl() >> 8) & 0x3F, 0x01u);
	RT_CHECK_EQ(s16_at(out, 0), 0);
	RT_CHECK_EQ(s16_at(out, 256), 0);
	RT_CHECK_EQ(s16_at(out, 320), -3);
	RT_CHECK_EQ(s16_at(out, 383), -3);
	RT_CHECK(!e.busy());
	RtIpuStats st;
	rt_ipu_stats(e.ipu, &st);
	RT_CHECK_EQ(st.non_intra, 2u);
	RT_CHECK_EQ(st.unsupported, 0u);
	RT_CHECK_EQ(st.macroblocks, 2u);
}

RT_TEST(idec_two_mbs_rgb32) {
	Env e;
	e.setiq(16);
	Bits b;
	b.str("1"); // macroblock_type: intra
	mb_all_dc(b, 0);
	b.str("1"); // address increment 1
	b.str("1");
	mb_all_dc(b, 0);
	b.put(0, 11); // end of slice
	b.align().put(0x00000101u, 32);
	e.push(b.qws(2));
	e.cmd(op(RT_IPU_IDEC) | (8u << 16));
	const auto out = e.pop_all();
	RT_CHECK_EQ(out.size(), 2u * 1024u);
	// Y = Cb = Cr = 128: lum = (0x95 * 112) >> 6 = 260, so R = G = B = 130.
	RT_CHECK_EQ(out[0], 130); RT_CHECK_EQ(out[1], 130); RT_CHECK_EQ(out[2], 130); RT_CHECK_EQ(out[3], 0x80);
	RT_CHECK_EQ(out[2047], 0x80);
	RT_CHECK(!e.busy());
	RT_CHECK((e.ctrl() & RT_IPU_CTRL_SCD) != 0);
	RT_CHECK_EQ(rt_ipu_read32(e.ipu, RT_IPU_TOP), 0x00000101u);
	RtIpuStats st;
	rt_ipu_stats(e.ipu, &st);
	RT_CHECK_EQ(st.macroblocks, 2u);
}

RT_TEST(idec_rgb16_dither) {
	Env e;
	e.setiq(16);
	Bits b;
	b.str("1");
	mb_all_dc(b, 0);
	b.put(0, 11);
	b.align().put(0x000001B3u, 32);
	e.push(b.qws(1));
	e.cmd(op(RT_IPU_IDEC) | (1u << 27) | (1u << 26) | (8u << 16)); // OFM rgb16, DTE
	const auto out = e.pop_all();
	RT_CHECK_EQ(out.size(), 512u);
	// 130 + dither[0][0] (-4) = 126 >> 3 = 15; 130 + dither[0][1] (0) >> 3 = 16.
	const uint16_t p0 = static_cast<uint16_t>(out[0] | (out[1] << 8)), p1 = static_cast<uint16_t>(out[2] | (out[3] << 8));
	RT_CHECK_EQ(p0, 15u | (15u << 5) | (15u << 10));
	RT_CHECK_EQ(p1, 16u | (16u << 5) | (16u << 10));
}

RT_TEST(csc_known) {
	Env e;
	std::vector<uint8_t> mb(384, 128);
	for (int i = 0; i < 256; i++) mb[static_cast<size_t>(i)] = (i < 128) ? 235 : 16;
	mb[256] = 255; // Cb of the top-left 2x2 pixels
	e.cmd(op(RT_IPU_CSC) | 1);
	e.push(mb); // 24 quadwords: the buffer grows past the FIFO depth (README)
	const auto out = e.pop_all();
	RT_CHECK_EQ(out.size(), 1024u);
	// Y 235: lum = (0x95 * 219) >> 6 = 509; B with Cb 255: bcb = (0x102 * 127) >> 6 = 511.
	RT_CHECK_EQ(out[0], 255); RT_CHECK_EQ(out[2], 255);
	// gcb = (-0x32 * 127) >> 6 = -100: G = (509 - 100 + 1) >> 1 = 205.
	RT_CHECK_EQ(out[1], 205);
	RT_CHECK_EQ(out[4 * 2 + 1], 255); // pixel 2 uses Cb[0][1] = 128
	RT_CHECK_EQ(out[4 * 200], 0); // Y 16 -> 0
	RT_CHECK(!e.busy());
}

// CSC of two macroblocks fed one quadword at a time from bit offsets 0, 3 and 13 (BCLR's BP):
// every unit starves several times before its 24 quadwords are in, the byte-aligned read is a
// block copy and the others go bit by bit; the output, its hash and the counts must not depend
// on either.
RT_TEST(csc_starve_offsets) {
	std::vector<uint8_t> mbs(2 * 384);
	for (size_t i = 0; i < mbs.size(); i++) mbs[i] = static_cast<uint8_t>((i * 167u + 13u) ^ (i >> 3));
	std::vector<uint8_t> first;
	uint64_t first_hash = 0;
	for (unsigned off : {0u, 3u, 13u}) {
		Env e;
		Bits b;
		b.put(0, off);
		for (uint8_t v : mbs) b.put(v, 8);
		const auto data = b.qws();
		e.cmd(op(RT_IPU_BCLR) | off);
		e.cmd(op(RT_IPU_CSC) | 2);
		std::vector<uint8_t> out;
		for (size_t i = 0; i < data.size(); i += 16) {
			RT_CHECK(e.busy());
			e.push(std::vector<uint8_t>(data.begin() + static_cast<ptrdiff_t>(i), data.begin() + static_cast<ptrdiff_t>(i + 16)));
			const auto got = e.pop_all();
			out.insert(out.end(), got.begin(), got.end());
		}
		RT_CHECK(!e.busy());
		RT_CHECK_EQ(out.size(), 2048u);
		RtIpuStats st;
		rt_ipu_stats(e.ipu, &st);
		RT_CHECK(st.starved >= 40u);
		RT_CHECK(st.out_hash != 0);
		if (off == 0) {
			first = out;
			first_hash = st.out_hash;
		} else {
			RT_CHECK(out == first);
			RT_CHECK_EQ(st.out_hash, first_hash);
		}
	}
}

// The end-of-slice scan over a long run of zero bytes (stuffing), fed one quadword at a time
// so that it starves inside the run: a start code sets SCD, any other non-zero word ECD, and
// TOP shows the 32 bits at the code either way.
RT_TEST(slice_end_zero_run) {
	for (uint32_t code : {0x000001B3u, 0x00000207u}) {
		for (unsigned zeros : {0u, 1u, 2u, 5u, 77u}) {
			Env e;
			e.setiq(16);
			Bits b;
			mb_all_dc(b, 3);
			b.put(0, 8).align();
			for (unsigned k = 0; k < zeros; k++) b.put(0, 8);
			b.put(code, 32);
			const auto data = b.qws(1);
			e.cmd(op(RT_IPU_BDEC) | (1u << 27) | (1u << 26) | (8u << 16));
			std::vector<uint8_t> out;
			for (size_t i = 0; i < data.size(); i += 16) {
				e.push(std::vector<uint8_t>(data.begin() + static_cast<ptrdiff_t>(i), data.begin() + static_cast<ptrdiff_t>(i + 16)));
				const auto got = e.pop_all();
				out.insert(out.end(), got.begin(), got.end());
			}
			RT_CHECK_EQ(out.size(), 768u);
			RT_CHECK(!e.busy());
			const uint32_t ctrl = e.ctrl();
			RT_CHECK_EQ((ctrl & RT_IPU_CTRL_SCD) != 0, code == 0x000001B3u);
			RT_CHECK_EQ((ctrl & RT_IPU_CTRL_ECD) != 0, code != 0x000001B3u);
			RT_CHECK_EQ(static_cast<uint32_t>(rt_ipu_read64(e.ipu, RT_IPU_TOP)), code);
		}
	}
}

RT_TEST(setth_alpha) {
	Env e;
	e.cmd(op(RT_IPU_SETTH) | (1u << 16) | 0); // th0 = 0, th1 = 1
	std::vector<uint8_t> mb(384, 128);
	for (int i = 0; i < 256; i++) mb[static_cast<size_t>(i)] = 16;
	e.cmd(op(RT_IPU_CSC) | 1);
	e.push(mb);
	auto out = e.pop_all();
	RT_CHECK_EQ(out[3], 0x40); // black below th1 gets alpha 0x40
	e.cmd(op(RT_IPU_SETTH) | (1u << 16) | 1); // th0 = 1: black becomes transparent zero
	e.cmd(op(RT_IPU_CSC) | 1);
	e.push(mb);
	out = e.pop_all();
	RT_CHECK_EQ(out[3], 0);
}

RT_TEST(pack_rgb16) {
	Env e;
	std::vector<uint8_t> rgb(1024, 0);
	for (int i = 0; i < 256; i++) {
		rgb[static_cast<size_t>(4 * i)] = 0xF8;
		rgb[static_cast<size_t>(4 * i + 1)] = 0x10;
		rgb[static_cast<size_t>(4 * i + 2)] = 0x08;
		rgb[static_cast<size_t>(4 * i + 3)] = (i == 0) ? 0x40 : 0x80;
	}
	e.cmd(op(RT_IPU_PACK) | (1u << 27) | 1);
	e.push(rgb); // OFM rgb16, no dither
	const auto out = e.pop_all();
	RT_CHECK_EQ(out.size(), 512u);
	const uint16_t p0 = static_cast<uint16_t>(out[0] | (out[1] << 8)), p1 = static_cast<uint16_t>(out[2] | (out[3] << 8));
	RT_CHECK_EQ(p0, 31u | (2u << 5) | (1u << 10) | 0x8000u);
	RT_CHECK_EQ(p1, 31u | (2u << 5) | (1u << 10));
}

RT_TEST(setvq_pack_indx4) {
	Env e;
	std::vector<uint8_t> clut(32, 0);
	// entry 3 = pure red (31,0,0), entry 9 = pure blue (0,0,31); the rest black.
	clut[6] = 31; clut[7] = 0;
	clut[18] = 0; clut[19] = static_cast<uint8_t>(31 << 2);
	e.push(clut);
	e.cmd(op(RT_IPU_SETVQ));
	RT_CHECK(!e.busy());
	std::vector<uint8_t> rgb(1024, 0);
	for (int i = 0; i < 256; i++) {
		const bool red = (i & 1) == 0;
		rgb[static_cast<size_t>(4 * i)] = red ? 0xFF : 0;
		rgb[static_cast<size_t>(4 * i + 2)] = red ? 0 : 0xFF;
		rgb[static_cast<size_t>(4 * i + 3)] = 0x80;
	}
	e.cmd(op(RT_IPU_PACK) | 1);
	e.push(rgb); // OFM 0: INDX4
	const auto out = e.pop_all();
	RT_CHECK_EQ(out.size(), 128u);
	RT_CHECK_EQ(out[0], (9u << 4) | 3u); // even pixel low nibble
	RT_CHECK_EQ(out[127], (9u << 4) | 3u);
}

RT_TEST(dmac_channels) {
	RtMem *mem = rt_mem_create();
	RtDmac *d = rt_dmac_create(mem);
	Env e;
	RT_CHECK(rt_dmac_attach(d) == 0);
	RT_CHECK(rt_ipu_attach(e.ipu, mem, d) == 0);
	// One user pointer serves both hooks, so it must point at something both can use.
	struct K {
		Env *env;
		bool kick;
		static void irq(void *u) { ++static_cast<K *>(u)->env->irqs; }
		static void ready(void *u) { static_cast<K *>(u)->kick = true; }
	} k{&e, false};
	const RtIpuHooks h = {&K::irq, &K::ready, &k};
	rt_ipu_set_hooks(e.ipu, &h);
	rt_mem_write(mem, RT_DMAC_D_CTRL, 4, RT_DMAC_CTRL_DMAE);
	// Stream: SETIQ matrix then a BDEC macroblock, at 0x100000.
	std::vector<uint8_t> stream(64, 16);
	Bits b;
	mb_all_dc(b, 7);
	b.align().put(0x000001B3u, 32);
	const auto mbq = b.qws(1);
	stream.insert(stream.end(), mbq.begin(), mbq.end());
	for (size_t i = 0; i < stream.size(); i += 16) {
		uint64_t q[2];
		std::memcpy(q, stream.data() + i, 16);
		rt_mem_write128(mem, static_cast<uint32_t>(0x100000 + i), q);
	}
	// fromIPU: 48 quadwords to 0x200000.
	rt_mem_write(mem, RT_DMAC_CH_FROM_IPU + RT_DMAC_MADR, 4, 0x200000);
	rt_mem_write(mem, RT_DMAC_CH_FROM_IPU + RT_DMAC_QWC, 4, 48);
	rt_mem_write(mem, RT_DMAC_CH_FROM_IPU + RT_DMAC_CHCR, 4, RT_DMAC_CHCR_STR);
	rt_mem_write(mem, RT_IPU_CMD, 4, op(RT_IPU_SETIQ));
	rt_mem_write(mem, RT_DMAC_CH_TO_IPU + RT_DMAC_MADR, 4, 0x100000);
	rt_mem_write(mem, RT_DMAC_CH_TO_IPU + RT_DMAC_QWC, 4, static_cast<uint32_t>(stream.size() / 16));
	rt_mem_write(mem, RT_DMAC_CH_TO_IPU + RT_DMAC_CHCR, 4, RT_DMAC_CHCR_DIR | RT_DMAC_CHCR_STR);
	for (int i = 0; i < 8 && (rt_ipu_read32(e.ipu, RT_IPU_CTRL) & RT_IPU_CTRL_BUSY); i++) rt_dmac_run(d);
	rt_mem_write(mem, RT_IPU_CMD, 4, op(RT_IPU_BDEC) | (1u << 27) | (1u << 26) | (8u << 16));
	for (int i = 0; i < 8; i++) rt_dmac_run(d);
	RT_CHECK_EQ(rt_mem_read(mem, RT_DMAC_CH_FROM_IPU + RT_DMAC_CHCR, 4) & RT_DMAC_CHCR_STR, 0u);
	RT_CHECK_EQ(rt_mem_read(mem, RT_DMAC_CH_TO_IPU + RT_DMAC_CHCR, 4) & RT_DMAC_CHCR_STR, 0u);
	RT_CHECK_EQ(rt_mem_read(mem, 0x200000, 2), 135u);
	RT_CHECK_EQ(rt_mem_read(mem, 0x200000 + 2 * 256, 2), 128u);
	RT_CHECK_EQ(rt_mem_read(mem, RT_IPU_TOP, 4), 0x000001B3u);
	rt_dmac_destroy(d);
	rt_mem_destroy(mem);
}

// A macroblock longer than the input FIFO (four luma blocks of 63 escape-coded coefficients,
// about 50 quadwords) fed by channel 4 with more stream behind it. The device may hold extra
// input while the unit runs (README "Scheduling"), but once it is done the stream position the
// EE can compute from channel 4 and IPU_BP ((MADR - start) * 8 - (IFC + FP) * 128 + BP) must
// be the macroblock's end: a buffer left grown past IFC's 15 made that position wrong.
RT_TEST(bdec_long_mb_bp_position) {
	RtMem *mem = rt_mem_create();
	RtDmac *d = rt_dmac_create(mem);
	Env e;
	RT_CHECK(rt_dmac_attach(d) == 0);
	RT_CHECK(rt_ipu_attach(e.ipu, mem, d) == 0);
	rt_mem_write(mem, RT_DMAC_D_CTRL, 4, RT_DMAC_CTRL_DMAE);
	std::vector<uint8_t> stream(64, 16); // SETIQ matrix
	Bits b;
	for (int k = 0; k < 4; k++) {
		b.str("100"); // luma DC difference 0
		for (int i = 0; i < 63; i++) b.str("000001").put(0, 6).put(1, 12); // escape, run 0, level 1
		b.str("10");
	}
	block(b, false, 0);
	block(b, false, 0);
	const unsigned mb_bits = b.n;
	while (b.b.size() % 16 != 0 || (b.n & 7) != 0) b.put(1, 1); // no start-code scan after it
	for (int i = 0; i < 24 * 16; i++) b.put(0xA5, 8);
	stream.insert(stream.end(), b.b.begin(), b.b.end());
	const uint32_t start = 0x100000;
	for (size_t i = 0; i < stream.size(); i += 16) {
		uint64_t q[2];
		std::memcpy(q, stream.data() + i, 16);
		rt_mem_write128(mem, static_cast<uint32_t>(start + i), q);
	}
	rt_mem_write(mem, RT_IPU_CMD, 4, op(RT_IPU_SETIQ));
	rt_mem_write(mem, RT_DMAC_CH_TO_IPU + RT_DMAC_MADR, 4, start);
	rt_mem_write(mem, RT_DMAC_CH_TO_IPU + RT_DMAC_QWC, 4, static_cast<uint32_t>(stream.size() / 16));
	rt_mem_write(mem, RT_DMAC_CH_TO_IPU + RT_DMAC_CHCR, 4, RT_DMAC_CHCR_DIR | RT_DMAC_CHCR_STR);
	for (int i = 0; i < 8 && (rt_ipu_read32(e.ipu, RT_IPU_CTRL) & RT_IPU_CTRL_BUSY); i++) rt_dmac_run(d);
	rt_mem_write(mem, RT_DMAC_CH_FROM_IPU + RT_DMAC_MADR, 4, 0x200000);
	rt_mem_write(mem, RT_DMAC_CH_FROM_IPU + RT_DMAC_QWC, 4, 48);
	rt_mem_write(mem, RT_DMAC_CH_FROM_IPU + RT_DMAC_CHCR, 4, RT_DMAC_CHCR_STR);
	rt_mem_write(mem, RT_IPU_CMD, 4, op(RT_IPU_BDEC) | (1u << 27) | (1u << 26) | (8u << 16));
	for (int i = 0; i < 64 && (rt_ipu_read32(e.ipu, RT_IPU_CTRL) & RT_IPU_CTRL_BUSY); i++) rt_dmac_run(d);
	for (int i = 0; i < 4; i++) rt_dmac_run(d);
	RT_CHECK_EQ(rt_ipu_read32(e.ipu, RT_IPU_CTRL) & RT_IPU_CTRL_BUSY, 0u);
	RT_CHECK_EQ(rt_mem_read(mem, RT_DMAC_CH_FROM_IPU + RT_DMAC_CHCR, 4) & RT_DMAC_CHCR_STR, 0u);
	const uint32_t bp = rt_ipu_read32(e.ipu, RT_IPU_BP);
	const uint32_t ifc = (bp >> 8) & 0xF, fp = (bp >> 16) & 3;
	RT_CHECK(ifc + fp <= RT_IPU_IN_DEPTH);
	const uint64_t moved = rt_mem_read(mem, RT_DMAC_CH_TO_IPU + RT_DMAC_MADR, 4) - start - 64;
	const int64_t pos = static_cast<int64_t>(moved * 8) - static_cast<int64_t>((ifc + fp) * 128) + (bp & 0x7F);
	RT_CHECK_EQ(pos, static_cast<int64_t>(mb_bits));
	RT_CHECK_EQ(rt_mem_read(mem, 0x200000 + 2 * 256, 2), 128u); // Cb: DC only, prediction 128
	RtIpuStats st;
	rt_ipu_stats(e.ipu, &st);
	RT_CHECK(st.grown >= 1);
	rt_dmac_destroy(d);
	rt_mem_destroy(mem);
}

RT_TEST(mmio_fifo) {
	RtMem *mem = rt_mem_create();
	Env e;
	RT_CHECK(rt_ipu_attach(e.ipu, mem, nullptr) == 0);
	rt_mem_write(mem, RT_IPU_CMD, 4, op(RT_IPU_CSC) | 1);
	std::vector<uint8_t> mb(384, 128);
	for (size_t i = 0; i < mb.size(); i += 16) {
		uint64_t q[2];
		std::memcpy(q, mb.data() + i, 16);
		rt_mem_write128(mem, RT_IPU_IN_FIFO, q);
	}
	RT_CHECK_EQ((rt_mem_read(mem, RT_IPU_CTRL, 4) >> 4) & 0xF, 15u); // OFC saturates at 15
	uint64_t q[2] = {0, 0};
	rt_mem_read128(mem, RT_IPU_OUT_FIFO, q);
	RT_CHECK_EQ(q[0] & 0xFFFFFFFFu, 0x80828282u); // R = G = B = 130, A = 0x80
	rt_mem_destroy(mem);
}

RT_TEST_MAIN()
