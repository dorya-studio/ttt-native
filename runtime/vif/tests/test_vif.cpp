// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_vif tests: synthetic VIF streams only. Every UNPACK format against an
// independent reference (sign and zero extension, masks, MODE, CL/WL skipping and filling),
// hand-computed golden rows, the double buffer, MPG then MSCAL, FLUSH-type stalls with a busy VU
// and a busy GIF, DIRECT into a fake GIF and into rt_gif, MSKPATH3, streams split across
// transfers at every word, TTE tags, the i-bit stall and its resume, the registers, FBRST, unknown
// codes, a DMAC chain through rt_dmac and the MMIO/FIFO windows through rt_mem.
//
//   rt_vif_tests            run every test
//   rt_vif_tests <name>     run those whose name contains <name> (ctest registers each)
#include "rt_vif/vif.h"

#include <algorithm>
#include <clocale>
#include <cstring>
#include <vector>

#include "rt_test.h"

using namespace rt::vif;
namespace vstat = rt::vif::stat;  // not "stat": the C library declares ::stat (Windows headers)
using rt::gif::Qword;

namespace {

struct TestHost : VifHost {
	uint8_t mem[2][2][0x4000] = {};  // [unit][code/data]
	bool busy = false;
	uint32_t gif_busy_paths = 0;   // paths reported busy
	size_t path2_room = ~size_t(0);
	std::vector<Qword> p2;
	std::vector<bool> p2_hl;
	struct StartRec { int unit; Start kind; uint32_t pc; };
	std::vector<StartRec> starts;
	struct MpgRec { int unit; uint32_t addr, bytes; };
	std::vector<MpgRec> mpgs;
	std::vector<bool> msk;
	int irqs = 0, resumes = 0;

	uint8_t* vu_memory(int unit, VuMem m, uint32_t& size) override {
		size = unit ? 0x4000u : 0x1000u;
		return mem[unit][m == VuMem::Code ? 0 : 1];
	}
	void mpg_upload(int unit, uint32_t addr, uint32_t bytes) override { mpgs.push_back({unit, addr, bytes}); }
	bool vu_busy(int) override { return busy; }
	bool busy_on_start = false;
	void vu_start(int unit, Start kind, uint32_t pc) override {
		starts.push_back({unit, kind, pc});
		if (busy_on_start) busy = true;
	}
	size_t gif_path2(const Qword* q, size_t n, bool hl) override {
		const size_t k = std::min(n, path2_room);
		for (size_t j = 0; j < k; ++j) {
			p2.push_back(q[j]);
			p2_hl.push_back(hl);
		}
		if (path2_room != ~size_t(0)) path2_room -= k;
		return k;
	}
	bool gif_busy(uint32_t paths) override { return (paths & gif_busy_paths) != 0; }
	void mskpath3(bool on) override { msk.push_back(on); }
	void irq(int) override { ++irqs; }
	void resume(int) override { ++resumes; }

	uint32_t data32(int unit, uint32_t byte) const {
		uint32_t v;
		std::memcpy(&v, &mem[unit][1][byte], 4);
		return v;
	}
	uint32_t code32(int unit, uint32_t byte) const {
		uint32_t v;
		std::memcpy(&v, &mem[unit][0][byte], 4);
		return v;
	}
};

// A word stream padded to whole quadwords.
struct Stream {
	std::vector<uint32_t> w;
	Stream& operator<<(uint32_t v) {
		w.push_back(v);
		return *this;
	}
	void pad() {
		while (w.size() % 4) w.push_back(0);  // NOP
	}
	uint32_t qwc() const { return uint32_t((w.size() + 3) / 4); }
	const uint8_t* bytes() {
		pad();
		return reinterpret_cast<const uint8_t*>(w.data());
	}
};

// Feeds a whole stream; returns qwords taken.
uint32_t feed(Vif& v, Stream& s) {
	const uint8_t* b = s.bytes();
	return v.accept(b, s.qwc());
}

// Packs bytes into words (little-endian), padding to a word.
void push_bytes(Stream& s, const std::vector<uint8_t>& b) {
	for (size_t k = 0; k < b.size(); k += 4) {
		uint32_t v = 0;
		for (size_t j = 0; j < 4 && k + j < b.size(); ++j) v |= uint32_t(b[k + j]) << (8 * j);
		s << v;
	}
}

// ---------------------------------------------------------------------------------------
// An independent reference for one UNPACK (closed-form addressing, per-slot element index).
struct RefState {
	uint32_t row[4], col[4], mask, mode, cl, wl;
};

uint32_t ref_comp(const std::vector<uint8_t>& src, size_t off, uint32_t vl, bool usn) {
	auto at = [&](size_t k) -> uint32_t { return k < src.size() ? src[k] : 0u; };
	if (vl == 0) return at(off) | (at(off + 1) << 8) | (at(off + 2) << 16) | (at(off + 3) << 24);
	if (vl == 1) {
		const uint32_t v = at(off) | (at(off + 1) << 8);
		return usn ? v : uint32_t(int32_t(int16_t(uint16_t(v))));
	}
	const uint32_t v = at(off);
	return usn ? v : uint32_t(int32_t(int8_t(uint8_t(v))));
}

// Writes into `mem` (VU1 data, 16 KiB) what UNPACK should write.
void ref_unpack(RefState& st, uint8_t* mem, uint32_t vn, uint32_t vl, uint32_t num, uint32_t addr,
                bool usn, bool masked, const std::vector<uint8_t>& src) {
	static const uint32_t gs[4][4] = {{4, 2, 1, 0}, {8, 4, 2, 0}, {12, 6, 3, 0}, {16, 8, 4, 2}};
	const uint32_t g = gs[vn][vl];
	const uint32_t wl = st.wl ? st.wl : 256;
	const bool fill = st.cl < wl;
	const uint32_t elems = fill ? st.cl * (num / wl) + std::min(num % wl, st.cl) : num;
	for (uint32_t k = 0; k < num; ++k) {
		const uint32_t blk = k / wl, slot = k % wl;
		uint32_t elem, qaddr;
		if (fill) {
			elem = std::min(blk * st.cl + std::min(slot, st.cl), elems);
			qaddr = addr + k;
		} else {
			elem = k;
			qaddr = addr + blk * st.cl + slot;
		}
		const size_t off = size_t(elem) * g;
		uint32_t v[4];
		if (vn == 3 && vl == 3) {
			const uint32_t d = ref_comp(src, off, 1, true);
			v[0] = (d & 31) << 3;
			v[1] = ((d >> 5) & 31) << 3;
			v[2] = ((d >> 10) & 31) << 3;
			v[3] = ((d >> 15) & 1) << 7;
		} else {
			const uint32_t cs = 4u >> vl;
			for (uint32_t j = 0; j < 4; ++j) {
				uint32_t idx = j;
				if (vn == 0) idx = 0;
				if (vn == 1) idx = j & 1;
				v[j] = ref_comp(src, off + idx * cs, vl, usn);
			}
		}
		const uint32_t mode = (vn == 3 && vl == 3) ? 0 : st.mode;
		const uint32_t cyc = std::min(slot, 3u);
		uint8_t* q = mem + ((qaddr * 16) & 0x3ff0);
		for (uint32_t j = 0; j < 4; ++j) {
			uint32_t d;
			std::memcpy(&d, q + 4 * j, 4);
			const uint32_t m = masked ? (st.mask >> (cyc * 8 + j * 2)) & 3 : 0;
			if (m == 0) {
				if (mode == 1) d = v[j] + st.row[j];
				else if (mode == 2) d = st.row[j] = st.row[j] + v[j];
				else if (mode == 3) d = st.row[j] = v[j];
				else d = v[j];
			} else if (m == 1) {
				d = st.row[j];
			} else if (m == 2) {
				d = st.col[cyc];
			}
			std::memcpy(q + 4 * j, &d, 4);
		}
	}
}

uint32_t lcg(uint32_t& s) {
	s = s * 1664525u + 1013904223u;
	return s >> 8;
}

}  // namespace

// Every format x USN x MODE x masked, with several CL/WL, against the reference.
RT_TEST(unpack_formats) {
	static const uint32_t clwl[][2] = {{1, 1}, {4, 4}, {4, 2}, {2, 4}, {1, 3}, {3, 1}, {0, 2}};
	uint32_t seed = 12345;
	int cases = 0;
	for (uint32_t vn = 0; vn < 4; ++vn)
		for (uint32_t vl = 0; vl < 4; ++vl) {
			if (vl == 3 && vn != 3) continue;
			for (int usn = 0; usn < 2; ++usn)
				for (uint32_t mode = 0; mode < 4; ++mode)
					for (int masked = 0; masked < 2; ++masked)
						for (const auto& cw : clwl) {
							TestHost h;
							Vif v(1, h);
							RefState st{};
							for (int j = 0; j < 4; ++j) {
								st.row[j] = lcg(seed);
								st.col[j] = lcg(seed);
							}
							st.mask = lcg(seed) | (lcg(seed) << 24);
							st.mode = mode;
							st.cl = cw[0];
							st.wl = cw[1];
							// Pre-fill VU memory so write protection is visible.
							for (uint32_t b = 0; b < 0x4000; ++b) h.mem[1][1][b] = uint8_t(b * 7 + 3);
							std::vector<uint8_t> ref(h.mem[1][1], h.mem[1][1] + 0x4000);
							const uint32_t num = 1 + lcg(seed) % 13;
							const uint32_t addr = 0x20 + lcg(seed) % 0x100;
							static const uint32_t gs[4][4] = {{4, 2, 1, 0}, {8, 4, 2, 0}, {12, 6, 3, 0}, {16, 8, 4, 2}};
							const uint32_t wl = st.wl ? st.wl : 256;
							const uint32_t elems = st.cl < wl ? st.cl * (num / wl) + std::min(num % wl, st.cl) : num;
							std::vector<uint8_t> src((elems * gs[vn][vl] + 3) / 4 * 4);
							for (auto& b : src) b = uint8_t(lcg(seed));
							Stream s;
							s << code(cmd::kStrow);
							for (int j = 0; j < 4; ++j) s << st.row[j];
							s << code(cmd::kStcol);
							for (int j = 0; j < 4; ++j) s << st.col[j];
							s << code(cmd::kStmask) << st.mask;
							s << code(cmd::kStmod, 0, mode);
							s << code(cmd::kStcycl, 0, st.cl | (st.wl << 8));
							s << unpack(vn, vl, num, addr, usn != 0, false, masked != 0);
							push_bytes(s, src);
							const uint32_t q = s.qwc();
							RT_CHECK_EQ(feed(v, s), q);
							ref_unpack(st, ref.data(), vn, vl, num, addr, usn != 0, masked != 0, src);
							const bool same = std::memcmp(ref.data(), h.mem[1][1], 0x4000) == 0;
							if (!same)
								std::fprintf(stderr, "  unpack vn=%u vl=%u usn=%d mode=%u m=%d cl=%u wl=%u num=%u\n", vn,
								             vl, usn, mode, masked, st.cl, st.wl, num);
							RT_CHECK(same);
							for (int j = 0; j < 4; ++j) RT_CHECK_EQ(v.row(j), st.row[j]);
							RT_CHECK_EQ(v.read32(reg::kNum), 0u);
							RT_CHECK(!v.busy());
							++cases;
						}
		}
	RT_CHECK_EQ(cases, 13 * 2 * 4 * 2 * 7);
}

// Hand-computed rows (no reference involved).
RT_TEST(unpack_golden) {
	TestHost h;
	Vif v(0, h);
	Stream s;
	s << code(cmd::kStcycl, 0, 0x0101);
	s << unpack(0, 2, 2, 0x10) << 0x0000ff80u;          // S-8 signed: -128, -1
	s << unpack(0, 1, 1, 0x12, true) << 0x0000ffffu;    // S-16 unsigned: 65535
	s << unpack(1, 0, 1, 0x13) << 11u << 22u;           // V2-32: x y x y
	s << unpack(2, 0, 2, 0x14) << 1u << 2u << 3u << 4u << 5u << 6u;  // V3-32: W from the next element
	s << unpack(3, 3, 1, 0x16) << 0x0000ffffu;          // V4-5 all ones
	s << unpack(3, 3, 1, 0x17) << 0x00008421u;          // V4-5: r=1 g=1 b=1 a=1
	RT_CHECK_EQ(feed(v, s), s.qwc());
	for (int j = 0; j < 4; ++j) {
		RT_CHECK_EQ(h.data32(0, 0x100 + 4 * j), 0xffffff80u);
		RT_CHECK_EQ(h.data32(0, 0x110 + 4 * j), 0xffffffffu);
		RT_CHECK_EQ(h.data32(0, 0x120 + 4 * j), 65535u);
	}
	RT_CHECK_EQ(h.data32(0, 0x130), 11u);
	RT_CHECK_EQ(h.data32(0, 0x134), 22u);
	RT_CHECK_EQ(h.data32(0, 0x138), 11u);
	RT_CHECK_EQ(h.data32(0, 0x13c), 22u);
	RT_CHECK_EQ(h.data32(0, 0x140), 1u);
	RT_CHECK_EQ(h.data32(0, 0x14c), 4u);  // the next element's x
	RT_CHECK_EQ(h.data32(0, 0x150), 4u);
	RT_CHECK_EQ(h.data32(0, 0x158), 6u);
	RT_CHECK_EQ(h.data32(0, 0x15c), 0u);  // past the data: zero
	RT_CHECK_EQ(h.data32(0, 0x160), 0xf8u);
	RT_CHECK_EQ(h.data32(0, 0x164), 0xf8u);
	RT_CHECK_EQ(h.data32(0, 0x168), 0xf8u);
	RT_CHECK_EQ(h.data32(0, 0x16c), 0x80u);
	RT_CHECK_EQ(h.data32(0, 0x170), 8u);
	RT_CHECK_EQ(h.data32(0, 0x174), 8u);
	RT_CHECK_EQ(h.data32(0, 0x178), 8u);
	RT_CHECK_EQ(h.data32(0, 0x17c), 0x80u);
	// VIF0 wraps its UNPACK address at 4 KiB.
	Stream w;
	w << unpack(0, 0, 2, 0xff) << 7u << 8u;
	RT_CHECK_EQ(feed(v, w), w.qwc());
	RT_CHECK_EQ(h.data32(0, 0xff0), 7u);
	RT_CHECK_EQ(h.data32(0, 0x000), 8u);
	RT_CHECK_EQ(v.stats().unpacks, 7u);
}

// CL/WL addressing by hand: skipping CL=4 WL=2, filling CL=1 WL=3 with COL fills.
RT_TEST(unpack_cl_wl) {
	TestHost h;
	Vif v(1, h);
	Stream s;
	s << code(cmd::kStcycl, 0, 4 | (2 << 8));
	s << unpack(0, 0, 5, 0x10) << 1u << 2u << 3u << 4u << 5u;
	RT_CHECK_EQ(feed(v, s), s.qwc());
	RT_CHECK_EQ(h.data32(1, 0x100), 1u);
	RT_CHECK_EQ(h.data32(1, 0x110), 2u);
	RT_CHECK_EQ(h.data32(1, 0x120), 0u);  // skipped
	RT_CHECK_EQ(h.data32(1, 0x140), 3u);
	RT_CHECK_EQ(h.data32(1, 0x150), 4u);
	RT_CHECK_EQ(h.data32(1, 0x180), 5u);
	// Filling: CL=1 WL=3, mask rows 1-2 take COL; 6 writes from 2 elements.
	Stream f;
	f << code(cmd::kStcol) << 0xc0u << 0xc1u << 0xc2u << 0xc3u;
	f << code(cmd::kStmask) << 0x00aaaa00u;  // cycle 0 data, cycles 1-2 COL
	f << code(cmd::kStcycl, 0, 1 | (3 << 8));
	f << unpack(0, 0, 6, 0x200, false, false, true) << 0x11u << 0x22u;
	RT_CHECK_EQ(feed(v, f), f.qwc());
	const uint32_t want[6] = {0x11, 0xc1, 0xc2, 0x22, 0xc1, 0xc2};
	for (uint32_t k = 0; k < 6; ++k) RT_CHECK_EQ(h.data32(1, 0x2000 + 16 * k), want[k]);
	// WL = 0 means 256 (filling with CL = 1: one element, then 255 fill slots); NUM = 0 is 256.
	Stream z;
	z << code(cmd::kStcycl, 0, 1);
	z << unpack(0, 0, 0, 0x000) << 0x77u;
	RT_CHECK_EQ(feed(v, z), z.qwc());
	RT_CHECK_EQ(h.data32(1, 0x0000), 0x77u);
	RT_CHECK_EQ(v.stats().qw_written, 5u + 6u + 256u);
}

// MODE 1 (offset) and 2 (difference) with ROW, and every mask kind in one write.
RT_TEST(unpack_modes_masks) {
	TestHost h;
	Vif v(1, h);
	std::memset(h.mem[1][1], 0xee, 0x4000);
	Stream s;
	s << code(cmd::kStrow) << 100u << 200u << 300u << 400u;
	s << code(cmd::kStcol) << 7u << 8u << 9u << 10u;
	s << code(cmd::kStcycl, 0, 0x0404);
	s << code(cmd::kStmod, 0, 1);
	s << unpack(3, 0, 1, 0x00) << 1u << 2u << 3u << 4u;
	s << code(cmd::kStmod, 0, 2);
	s << unpack(3, 0, 2, 0x01) << 1u << 1u << 1u << 1u << 5u << 5u << 5u << 5u;
	s << code(cmd::kStmod, 0, 0);
	s << code(cmd::kStmask) << 0xe4u;  // cycle 0: x data, y ROW, z COL, w protect
	s << unpack(3, 0, 1, 0x03, false, false, true) << 9u << 9u << 9u << 9u;
	RT_CHECK_EQ(feed(v, s), s.qwc());
	RT_CHECK_EQ(h.data32(1, 0x00), 101u);
	RT_CHECK_EQ(h.data32(1, 0x0c), 404u);
	RT_CHECK_EQ(h.data32(1, 0x10), 101u);  // difference: ROW += data
	RT_CHECK_EQ(h.data32(1, 0x20), 106u);
	RT_CHECK_EQ(v.row(0), 106u);
	RT_CHECK_EQ(v.row(3), 406u);
	RT_CHECK_EQ(h.data32(1, 0x30), 9u);
	RT_CHECK_EQ(h.data32(1, 0x34), 206u);
	RT_CHECK_EQ(h.data32(1, 0x38), 7u);
	RT_CHECK_EQ(h.data32(1, 0x3c), 0xeeeeeeeeu);
	RT_CHECK_EQ(v.read32(reg::kR1), 206u);
	RT_CHECK_EQ(v.read32(reg::kC3), 10u);
	RT_CHECK_EQ(v.read32(reg::kMode), 0u);
}

// BASE/OFFSET, MSCAL flipping DBF/TOPS, UNPACK with FLG landing at TOPS; ITOP/TOP.
RT_TEST(double_buffer_tops) {
	TestHost h;
	Vif v(1, h);
	Stream s;
	s << code(cmd::kBase, 0, 0x100) << code(cmd::kOffset, 0, 0x80) << code(cmd::kItop, 0, 0x55);
	RT_CHECK_EQ(feed(v, s), s.qwc());
	RT_CHECK_EQ(v.read32(reg::kBase), 0x100u);
	RT_CHECK_EQ(v.read32(reg::kOfst), 0x80u);
	RT_CHECK_EQ(v.read32(reg::kTops), 0x100u);
	RT_CHECK((v.stat() & vstat::kDbf) == 0);
	Stream a;
	a << code(cmd::kStcycl, 0, 0x0101) << unpack(0, 0, 1, 0x2, false, true) << 0xaau;
	a << code(cmd::kMscal, 0, 0x10);
	RT_CHECK_EQ(feed(v, a), a.qwc());
	RT_CHECK_EQ(h.data32(1, (0x100 + 2) * 16), 0xaau);
	RT_CHECK_EQ(v.read32(reg::kTop), 0x100u);
	RT_CHECK_EQ(v.read32(reg::kItop), 0x55u);
	RT_CHECK_EQ(v.read32(reg::kTops), 0x180u);
	RT_CHECK((v.stat() & vstat::kDbf) != 0);
	Stream b;
	b << unpack(0, 0, 1, 0x2, false, true) << 0xbbu << code(cmd::kMscal, 0, 0x10);
	RT_CHECK_EQ(feed(v, b), b.qwc());
	RT_CHECK_EQ(h.data32(1, (0x180 + 2) * 16), 0xbbu);
	RT_CHECK_EQ(v.read32(reg::kTop), 0x180u);
	RT_CHECK_EQ(v.read32(reg::kTops), 0x100u);
	RT_CHECK((v.stat() & vstat::kDbf) == 0);
	RT_CHECK_EQ(h.starts.size(), 2u);
	// VIF0 ignores FLG and has no double buffer.
	TestHost h0;
	Vif v0(0, h0);
	Stream c;
	c << code(cmd::kStcycl, 0, 0x0101) << unpack(0, 0, 1, 0x3, false, true) << 0xccu << code(cmd::kBase, 0, 5);
	RT_CHECK_EQ(feed(v0, c), c.qwc());
	RT_CHECK_EQ(h0.data32(0, 0x30), 0xccu);
	RT_CHECK_EQ(v0.read32(reg::kBase), 0u);
	RT_CHECK((v0.stat() & vstat::kEr1) != 0);  // BASE is unknown to VIF0
}

// MPG writes micro memory (wrapping), is reported, then MSCAL/MSCALF/MSCNT start the VU.
RT_TEST(mpg_then_mscal) {
	TestHost h;
	Vif v(1, h);
	Stream s;
	s << code(cmd::kNop) << code(cmd::kMpg, 2, 0x10);  // 2 instructions at 0x80
	s << 0x11111111u << 0x22222222u << 0x33333333u << 0x44444444u;
	s << code(cmd::kMscal, 0, 0x10) << code(cmd::kMscalf, 0, 0x12) << code(cmd::kMscnt);
	RT_CHECK_EQ(feed(v, s), s.qwc());
	RT_CHECK_EQ(h.code32(1, 0x80), 0x11111111u);
	RT_CHECK_EQ(h.code32(1, 0x8c), 0x44444444u);
	RT_CHECK_EQ(h.mpgs.size(), 1u);
	RT_CHECK_EQ(h.mpgs[0].addr, 0x80u);
	RT_CHECK_EQ(h.mpgs[0].bytes, 16u);
	RT_CHECK_EQ(h.starts.size(), 3u);
	RT_CHECK_EQ(int(h.starts[0].kind), int(Start::Mscal));
	RT_CHECK_EQ(h.starts[0].pc, 0x10u);
	RT_CHECK_EQ(int(h.starts[1].kind), int(Start::Mscalf));
	RT_CHECK_EQ(h.starts[1].pc, 0x12u);
	RT_CHECK_EQ(h.starts[2].pc, kContinue);
	// VIF0: MPG wraps at 4 KiB; MSCAL's PC is masked to 0x1ff.
	TestHost h0;
	Vif v0(0, h0);
	Stream w;
	w << code(cmd::kMpg, 2, 0x1ff) << 1u << 2u << 3u << 4u << code(cmd::kMscal, 0, 0x3ff);
	RT_CHECK_EQ(feed(v0, w), w.qwc());
	RT_CHECK_EQ(h0.code32(0, 0xff8), 1u);
	RT_CHECK_EQ(h0.code32(0, 0x000), 3u);
	RT_CHECK_EQ(h0.mpgs[0].addr, 0xff8u);
	RT_CHECK_EQ(h0.starts[0].pc, 0x1ffu);
}

// FLUSHE, MSCAL and MPG wait while the VU is busy (STAT.VEW); they go on when it is done.
RT_TEST(flush_stalls_busy_vu) {
	TestHost h;
	Vif v(1, h);
	h.busy = true;
	Stream s;
	s << code(cmd::kMark, 0, 1) << code(cmd::kFlushe) << code(cmd::kMark, 0, 2) << code(cmd::kNop);
	s << code(cmd::kMscal, 0, 4) << code(cmd::kNop) << code(cmd::kNop) << code(cmd::kNop);
	s << code(cmd::kMpg, 1, 0) << 5u << 6u << code(cmd::kNop);
	const uint8_t* b = s.bytes();
	RT_CHECK_EQ(v.accept(b, 3), 0u);  // stalled in qword 0 after FLUSHE
	RT_CHECK_EQ(v.pending_offset(), 2u);
	RT_CHECK_EQ(v.read32(reg::kMark), 1u);
	RT_CHECK(v.stall() == Stall::WaitVu);
	RT_CHECK((v.stat() & vstat::kVew) != 0);
	RT_CHECK_EQ(v.stat() & vstat::kVpsMask, 2u);
	RT_CHECK_EQ(v.accept(b, 3), 0u);  // still busy
	h.busy = false;
	h.busy_on_start = true;
	// FLUSHE passes; MSCAL starts the VU, which is then busy, so the MPG in qword 2 waits.
	RT_CHECK_EQ(v.accept(b, 3), 2u);
	RT_CHECK_EQ(v.read32(reg::kMark), 2u);
	RT_CHECK_EQ(h.starts.size(), 1u);
	RT_CHECK(v.stall() == Stall::WaitVu);
	RT_CHECK_EQ(v.pending_offset(), 1u);  // the MPG code word is decoded; its data waits
	RT_CHECK_EQ(v.read32(reg::kCode), code(cmd::kMpg, 1, 0));
	h.busy = false;
	RT_CHECK(v.run());
	RT_CHECK_EQ(v.accept(b + 32, 1), 1u);
	RT_CHECK_EQ(h.code32(1, 0), 5u);
	RT_CHECK_EQ(h.mpgs.size(), 1u);
	RT_CHECK(!v.stalled());
	RT_CHECK((v.stat() & vstat::kVew) == 0);
}

// FLUSH waits for PATH1/2, FLUSHA for every path, MSCALF for PATH1/2 (STAT.VGW).
RT_TEST(gif_waits) {
	TestHost h;
	Vif v(1, h);
	h.gif_busy_paths = kPath3;
	Stream s;
	s << code(cmd::kFlush) << code(cmd::kMscalf, 0, 1) << code(cmd::kFlusha) << code(cmd::kMark, 0, 9);
	const uint8_t* b = s.bytes();
	RT_CHECK_EQ(v.accept(b, 1), 0u);  // FLUSH and MSCALF pass, FLUSHA waits for PATH3
	RT_CHECK_EQ(h.starts.size(), 1u);
	RT_CHECK(v.stall() == Stall::WaitGif);
	RT_CHECK((v.stat() & vstat::kVgw) != 0);
	h.gif_busy_paths = 0;
	RT_CHECK_EQ(v.accept(b, 1), 1u);
	RT_CHECK_EQ(v.read32(reg::kMark), 9u);
	h.gif_busy_paths = kPath2;
	Stream t;
	t << code(cmd::kMscalf, 0, 2) << code(cmd::kMark, 0, 3);
	const uint8_t* tb = t.bytes();
	RT_CHECK_EQ(v.accept(tb, 1), 0u);
	RT_CHECK_EQ(h.starts.size(), 1u);
	h.gif_busy_paths = 0;
	RT_CHECK(v.run());
	RT_CHECK_EQ(h.starts.size(), 2u);
	RT_CHECK_EQ(v.accept(tb, 1), 1u);
	RT_CHECK_EQ(v.read32(reg::kMark), 3u);
}

// DIRECT and DIRECTHL hand whole qwords to PATH2; a short PATH2 stalls with VGW and resumes.
RT_TEST(direct_fake_gif) {
	TestHost h;
	Vif v(1, h);
	Stream s;
	s << code(cmd::kNop) << code(cmd::kNop) << code(cmd::kNop) << code(cmd::kDirect, 0, 2);
	for (uint32_t k = 0; k < 8; ++k) s << (0x100 + k);
	s << code(cmd::kNop) << code(cmd::kNop) << code(cmd::kNop) << code(cmd::kDirecthl, 0, 1);
	for (uint32_t k = 0; k < 4; ++k) s << (0x200 + k);
	RT_CHECK_EQ(feed(v, s), s.qwc());
	RT_CHECK_EQ(h.p2.size(), 3u);
	RT_CHECK_EQ(h.p2[0].lo, 0x0000010100000100ull);
	RT_CHECK_EQ(h.p2[1].hi, 0x0000010700000106ull);
	RT_CHECK(!h.p2_hl[1]);
	RT_CHECK(h.p2_hl[2]);
	RT_CHECK_EQ(h.p2[2].lo, 0x0000020100000200ull);
	// PATH2 takes one qword, then nothing: VGW; room again: the rest goes and the VIF moves on.
	h.p2.clear();
	h.path2_room = 1;
	Stream t;
	t << code(cmd::kNop) << code(cmd::kNop) << code(cmd::kNop) << code(cmd::kDirect, 0, 3);
	for (uint32_t k = 0; k < 12; ++k) t << k;
	t << code(cmd::kMark, 0, 0x42);
	const uint8_t* tb = t.bytes();
	RT_CHECK_EQ(v.accept(tb, t.qwc()), 4u);  // all data words consumed, two qwords pending
	RT_CHECK(v.stall() == Stall::WaitGif);
	RT_CHECK((v.stat() & vstat::kVgw) != 0);
	RT_CHECK_EQ(h.p2.size(), 1u);
	h.path2_room = ~size_t(0);
	RT_CHECK_EQ(v.accept(tb + 64, 1), 1u);
	RT_CHECK_EQ(h.p2.size(), 3u);
	RT_CHECK_EQ(h.p2[2].hi, (uint64_t(11) << 32) | 10u);
	RT_CHECK_EQ(v.read32(reg::kMark), 0x42u);
	RT_CHECK_EQ(v.stats().direct_qw, 6u);
	// DIRECT on VIF0 is unknown.
	TestHost h0;
	Vif v0(0, h0);
	Stream u;
	u << code(cmd::kDirect, 0, 1);
	RT_CHECK_EQ(feed(v0, u), 1u);
	RT_CHECK(h0.p2.empty());
	RT_CHECK((v0.stat() & vstat::kEr1) != 0);
}

namespace {
struct RecSink : rt::gif::GsSink {
	std::vector<rt::gif::GsWrite> w;
	void gs_write(const rt::gif::GsWrite& x) override { w.push_back(x); }
	void gs_image(rt::gif::Path, const Qword*, size_t) override {}
};
}  // namespace

// DIRECT into a real rt_gif through BasicHost: a PACKED A+D packet reaches the sink on PATH2.
RT_TEST(direct_rt_gif) {
	RecSink sink;
	rt::gif::GsPrivRegs priv(&sink);
	rt::gif::GifUnit gif(sink, priv);
	RtMem* mem = rt_mem_create();
	BasicHost host(mem, &gif);
	Vif v(1, host);
	const Qword tag = rt::gif::GifTag::make(1, true, rt::gif::GifTag::kPacked, 1, rt::gif::desc::kAd);
	Stream s;
	s << code(cmd::kNop) << code(cmd::kNop) << code(cmd::kNop) << code(cmd::kDirect, 0, 2);
	s << uint32_t(tag.lo) << uint32_t(tag.lo >> 32) << uint32_t(tag.hi) << uint32_t(tag.hi >> 32);
	s << 0x12345678u << 0u << rt::gif::reg::kRgbaq << 0u;
	s << code(cmd::kFlush);
	RT_CHECK_EQ(feed(v, s), s.qwc());
	RT_CHECK_EQ(sink.w.size(), 1u);
	if (!sink.w.empty()) {
		RT_CHECK_EQ(sink.w[0].reg, rt::gif::reg::kRgbaq);
		RT_CHECK_EQ(sink.w[0].value, 0x12345678u);
		RT_CHECK(sink.w[0].path == rt::gif::Path::P2);
	}
	RT_CHECK(!v.stalled());
	// UNPACK through BasicHost lands in rt_mem's VU1 data region.
	Stream u;
	u << code(cmd::kStcycl, 0, 0x0101) << unpack(0, 0, 1, 0x4) << 0xabcdu;
	RT_CHECK_EQ(feed(v, u), u.qwc());
	RT_CHECK_EQ(rt_mem_read(mem, 0x1100C040u, 4), 0xabcdu);
	rt_mem_destroy(mem);
}

// MSKPATH3 reaches the host with its bit 15; on rt_gif it sets GIF_STAT.M3P.
RT_TEST(mskpath3) {
	TestHost h;
	Vif v(1, h);
	Stream s;
	s << code(cmd::kMskpath3, 0, 0x8000) << code(cmd::kMskpath3, 0, 0);
	RT_CHECK_EQ(feed(v, s), s.qwc());
	RT_CHECK_EQ(h.msk.size(), 2u);
	RT_CHECK(h.msk[0]);
	RT_CHECK(!h.msk[1]);
	RecSink sink;
	rt::gif::GsPrivRegs priv(&sink);
	rt::gif::GifUnit gif(sink, priv);
	BasicHost host(nullptr, &gif);
	Vif v1(1, host);
	Stream t;
	t << code(cmd::kMskpath3, 0, 0x8000);
	RT_CHECK_EQ(feed(v1, t), 1u);
	RT_CHECK((gif.stat() & rt::gif::GifUnit::kM3p) != 0);
	Stream u;
	u << code(cmd::kMskpath3, 0, 0);
	RT_CHECK_EQ(feed(v1, u), 1u);
	RT_CHECK((gif.stat() & rt::gif::GifUnit::kM3p) == 0);
}

// One stream fed whole, qword by qword, and in random transfer sizes must give identical VU
// memory, registers and PATH2 output: VIFcodes, STROW, MPG, UNPACK and DIRECT split everywhere.
RT_TEST(split_across_transfers) {
	Stream s;
	s << code(cmd::kStcycl, 0, 0x0203) << code(cmd::kStrow) << 1u << 2u << 3u << 4u;
	s << code(cmd::kStmod, 0, 1) << unpack(2, 1, 9, 0x40);
	std::vector<uint8_t> src(9 * 6 + 2);
	for (size_t k = 0; k < src.size(); ++k) src[k] = uint8_t(k * 13);
	push_bytes(s, src);
	s << code(cmd::kStmask) << 0x1234u << unpack(3, 2, 7, 0x80, true, false, true);
	for (uint32_t k = 0; k < 7; ++k) s << (0x01020304u * (k + 1));
	s << code(cmd::kMpg, 3, 0x20);
	for (uint32_t k = 0; k < 6; ++k) s << (0xa0 + k);
	s.pad();
	s << code(cmd::kNop) << code(cmd::kNop) << code(cmd::kNop) << code(cmd::kDirect, 0, 2);
	for (uint32_t k = 0; k < 8; ++k) s << (0xd0 + k);
	s << code(cmd::kStmod, 0, 0) << unpack(0, 2, 5, 0x3f0) << 0x05040302u << 0x06u;
	s.pad();
	const uint8_t* b = s.bytes();
	const uint32_t q = s.qwc();
	TestHost whole;
	Vif vw(1, whole);
	RT_CHECK_EQ(vw.accept(b, q), q);
	for (int mode = 0; mode < 6; ++mode) {
		TestHost h;
		Vif v(1, h);
		uint32_t seed = uint32_t(mode * 77 + 1);
		uint32_t at = 0;
		while (at < q) {
			const uint32_t n = mode == 0 ? 1 : 1 + lcg(seed) % 5;
			const uint32_t k = std::min(n, q - at);
			RT_CHECK_EQ(v.accept(b + at * 16, k), k);
			at += k;
		}
		RT_CHECK(std::memcmp(h.mem, whole.mem, sizeof h.mem) == 0);
		for (int j = 0; j < 4; ++j) RT_CHECK_EQ(v.row(j), vw.row(j));
		RT_CHECK_EQ(h.p2.size(), whole.p2.size());
		RT_CHECK_EQ(h.mpgs.size(), 1u);
		RT_CHECK_EQ(v.read32(reg::kMask), 0x1234u);
	}
	// Mid-UNPACK, NUM counts down and STAT.VPS says "waiting for data".
	TestHost h;
	Vif v(1, h);
	Stream u;
	u << code(cmd::kStcycl, 0, 0x0101) << unpack(0, 0, 8, 0) << 1u << 2u << 3u << 4u << 5u << 6u << 7u << 8u;
	const uint8_t* ub = u.bytes();
	RT_CHECK_EQ(v.accept(ub, 1), 1u);
	RT_CHECK_EQ(v.read32(reg::kNum), 6u);
	RT_CHECK_EQ(v.stat() & vstat::kVpsMask, 1u);
	RT_CHECK(v.busy());
	RT_CHECK_EQ(v.accept(ub + 16, 2), 2u);
	RT_CHECK_EQ(v.read32(reg::kNum), 0u);
	RT_CHECK_EQ(h.data32(1, 0x70), 8u);
	RT_CHECK(!v.busy());
}

// TTE: the tag's upper words are VIFcodes; a code there may start data that continues in the
// following data qwords; the low 64 bits are not seen.
RT_TEST(tte_tags) {
	TestHost h;
	Vif v(1, h);
	uint32_t tag[4] = {0xdeadbeefu, 0xdeadbeefu, code(cmd::kStcycl, 0, 0x0101), unpack(0, 0, 2, 0x10)};
	RT_CHECK_EQ(v.accept(reinterpret_cast<const uint8_t*>(tag), 1, true), 1u);
	uint32_t data[4] = {0x55u, 0x66u, code(cmd::kMark, 0, 7), 0};
	RT_CHECK_EQ(v.accept(reinterpret_cast<const uint8_t*>(data), 1), 1u);
	RT_CHECK_EQ(h.data32(1, 0x100), 0x55u);
	RT_CHECK_EQ(h.data32(1, 0x110), 0x66u);
	RT_CHECK_EQ(v.read32(reg::kMark), 7u);
	RT_CHECK_EQ(v.read32(reg::kCycle), 0x0101u);
	// An i bit in the tag's first VIFcode: the tag is offered again and resumes at word 3.
	uint32_t t2[4] = {0, 0, code(cmd::kNop, 0, 0, true), code(cmd::kMark, 0, 8)};
	RT_CHECK_EQ(v.accept(reinterpret_cast<const uint8_t*>(t2), 1, true), 0u);
	RT_CHECK_EQ(v.pending_offset(), 3u);
	RT_CHECK(v.stall() == Stall::Irq);
	v.write32(reg::kFbrst, fbrst::kStc);
	RT_CHECK_EQ(v.accept(reinterpret_cast<const uint8_t*>(t2), 1, true), 1u);
	RT_CHECK_EQ(v.read32(reg::kMark), 8u);
	RT_CHECK_EQ(v.pending_offset(), 0u);
}

// The i bit: the code completes, STAT.INT and VIS rise, the interrupt fires, the VIF stalls
// mid-qword; FBRST.STC resumes at the next word. ERR.MII masks it; MARK with i does not stall.
RT_TEST(irq_stall_resume) {
	TestHost h;
	Vif v(1, h);
	Stream s;
	s << code(cmd::kMark, 0, 1) << code(cmd::kStmod, 0, 1, true) << code(cmd::kMark, 0, 2) << code(cmd::kNop);
	s << code(cmd::kMark, 0, 3) << code(cmd::kNop) << code(cmd::kNop) << code(cmd::kNop);
	const uint8_t* b = s.bytes();
	RT_CHECK_EQ(v.accept(b, 2), 0u);
	RT_CHECK_EQ(h.irqs, 1);
	RT_CHECK_EQ(v.read32(reg::kMode), 1u);
	RT_CHECK_EQ(v.read32(reg::kMark), 1u);
	RT_CHECK_EQ(v.pending_offset(), 2u);
	RT_CHECK(v.stall() == Stall::Irq);
	RT_CHECK((v.stat() & (vstat::kInt | vstat::kVis)) == (vstat::kInt | vstat::kVis));
	RT_CHECK_EQ(v.read32(reg::kCode), code(cmd::kStmod, 0, 1, true));
	RT_CHECK_EQ(v.accept(b, 2), 0u);  // still stalled
	RT_CHECK(!v.run());
	v.write32(reg::kFbrst, fbrst::kStc);
	RT_CHECK_EQ(h.resumes, 1);
	RT_CHECK((v.stat() & (vstat::kInt | vstat::kVis)) == 0);
	RT_CHECK_EQ(v.accept(b, 2), 2u);
	RT_CHECK_EQ(v.read32(reg::kMark), 3u);
	RT_CHECK_EQ(h.irqs, 1);
	// ERR.MII: no interrupt, no stall.
	v.write32(reg::kErr, err::kMii);
	Stream m;
	m << code(cmd::kNop, 0, 0, true) << code(cmd::kMark, 0, 4);
	RT_CHECK_EQ(feed(v, m), 1u);
	RT_CHECK_EQ(h.irqs, 1);
	RT_CHECK_EQ(v.read32(reg::kMark), 4u);
	// MARK with the i bit: INT and the interrupt, but no VIS stall.
	v.write32(reg::kErr, 0);
	Stream k;
	k << code(cmd::kMark, 0, 5, true) << code(cmd::kMark, 0, 6);
	RT_CHECK_EQ(feed(v, k), 1u);
	RT_CHECK_EQ(h.irqs, 2);
	RT_CHECK(!v.stalled());
	RT_CHECK((v.stat() & vstat::kInt) != 0);
	RT_CHECK((v.stat() & vstat::kVis) == 0);
	RT_CHECK_EQ(v.read32(reg::kMark), 6u);
	// An i bit on an UNPACK stalls after its last data word.
	v.write32(reg::kFbrst, fbrst::kStc);
	Stream u;
	u << code(cmd::kStcycl, 0, 0x0101) << unpack(0, 0, 2, 0, false, false, false, true) << 1u << 2u << code(cmd::kMark, 0, 9);
	const uint8_t* ub = u.bytes();
	RT_CHECK_EQ(v.accept(ub, 2), 1u);  // qword 0 consumed whole, then the stall
	RT_CHECK_EQ(v.pending_offset(), 0u);  // stalled right after qword 0: nothing of qword 1 used
	RT_CHECK_EQ(h.data32(1, 0x10), 2u);
	RT_CHECK_EQ(v.read32(reg::kMark), 6u);
	v.write32(reg::kFbrst, fbrst::kStc);
	RT_CHECK_EQ(v.accept(ub + 16, 1), 1u);
	RT_CHECK_EQ(v.read32(reg::kMark), 9u);
}

// regs()/set_regs(): a second unit given the first one's registers in the middle of a stream
// (entered in the middle of a qword with Regs::skip) writes the same memory and ends with the same
// registers as the first one running the whole stream (rt-boot --native-stage).
RT_TEST(regs_copy) {
	Stream s;
	s << code(cmd::kBase, 0, 0x40) << code(cmd::kOffset, 0, 0x100) << code(cmd::kItop, 0, 0x12);
	s << code(cmd::kStrow) << 1u << 2u << 3u << 4u << code(cmd::kStmod, 0, 1);
	s << code(cmd::kStcycl, 0, 4 | (2 << 8)) << unpack(0, 0, 2, 0x3, false, true) << 0x10u << 0x20u;
	s << code(cmd::kMscalf, 0, 0x50);
	const uint32_t cut = uint32_t(s.w.size());  // the word after the first start
	RT_CHECK(cut % 4 != 0);
	s << code(cmd::kStcycl, 0, 4 | (4 << 8)) << unpack(3, 0, 1, 0x5, false, true) << 5u << 6u << 7u << 8u;
	s << code(cmd::kMscal, 0, 0x60) << code(cmd::kStmask) << 0x55u << unpack(0, 0, 1, 0x7, false, true, true) << 9u;
	s.pad();
	TestHost ha, hb;
	Vif a(1, ha), b(1, hb);
	RT_CHECK_EQ(a.accept(s.bytes(), cut / 4), cut / 4);  // the whole qwords before the cut
	// The rest of the cut's qword: a stops after the start, b takes over from there.
	uint8_t q[16] = {};
	std::memcpy(q, s.bytes() + 16 * (cut / 4), 4 * (cut % 4));
	RT_CHECK_EQ(a.accept(q, 1), 1u);
	Vif::Regs r = a.regs();
	RT_CHECK_EQ(r.skip, 0u);
	r.skip = cut % 4;
	b.set_regs(r);
	RT_CHECK_EQ(b.read32(reg::kTops), a.read32(reg::kTops));
	RT_CHECK((b.stat() & vstat::kDbf) != 0);
	const uint32_t rest = s.qwc() - cut / 4;
	RT_CHECK_EQ(b.accept(s.bytes() + 16 * (cut / 4), rest), rest);
	// a: the same rest from its own copy of the cut qword on.
	Vif::Regs ra = a.regs();
	ra.skip = cut % 4;
	a.set_regs(ra);
	RT_CHECK_EQ(a.accept(s.bytes() + 16 * (cut / 4), rest), rest);
	// What the rest wrote (b never saw the first part): V4-32 at TOPS 0x140 + 5 with MODE 1 adding
	// ROW, then the masked S-32 at TOPS 0x40 + 7 after the second flip.
	for (uint32_t off = 0; off < 16; off += 4) {
		RT_CHECK_EQ(ha.data32(1, 16 * (0x140 + 5) + off), hb.data32(1, 16 * (0x140 + 5) + off));
		RT_CHECK_EQ(ha.data32(1, 16 * (0x40 + 7) + off), hb.data32(1, 16 * (0x40 + 7) + off));
	}
	RT_CHECK_EQ(hb.data32(1, 16 * (0x140 + 5)), 5u + 1u);
	RT_CHECK_EQ(hb.data32(1, 16 * (0x140 + 5) + 12), 8u + 4u);
	RT_CHECK_EQ(hb.data32(1, 16 * (0x40 + 3)), 0u);  // the first part's UNPACK (TOPS 0x40, MODE 1) only in a
	RT_CHECK_EQ(ha.data32(1, 16 * (0x40 + 3)), 0x10u + 1u);
	for (uint32_t k : {reg::kStat, reg::kCycle, reg::kMode, reg::kMask, reg::kItops, reg::kBase, reg::kOfst, reg::kTops,
	                   reg::kItop, reg::kTop})
		RT_CHECK_EQ(a.read32(k), b.read32(k));
	RT_CHECK_EQ(ha.starts.size(), 2u);
	RT_CHECK_EQ(hb.starts.size(), 1u);
	RT_CHECK_EQ(hb.starts[0].pc, 0x60u);
}

// Register readback and the CPU-writable registers.
RT_TEST(registers) {
	TestHost h;
	Vif v(1, h);
	Stream s;
	s << code(cmd::kStcycl, 0, 0x0804) << code(cmd::kStmod, 0, 2) << code(cmd::kItop, 0, 0x3ff);
	s << code(cmd::kMark, 0, 0xbeef) << code(cmd::kStmask) << 0xa5a5a5a5u;
	RT_CHECK_EQ(feed(v, s), s.qwc());
	RT_CHECK_EQ(v.read32(reg::kCycle), 0x0804u);
	RT_CHECK_EQ(v.read32(reg::kMode), 2u);
	RT_CHECK_EQ(v.read32(reg::kItops), 0x3ffu);
	RT_CHECK_EQ(v.read32(reg::kMark), 0xbeefu);
	RT_CHECK_EQ(v.read32(reg::kMask), 0xa5a5a5a5u);
	RT_CHECK_EQ(v.read32(reg::kCode), 0u);  // the padding NOP was the last code
	RT_CHECK((v.stat() & vstat::kMrk) != 0);
	v.write32(reg::kMark, 0x1234);
	RT_CHECK((v.stat() & vstat::kMrk) == 0);
	RT_CHECK_EQ(v.read32(reg::kMark), 0x1234u);
	v.write32(reg::kR2, 0x77);
	v.write32(reg::kC1, 0x88);
	RT_CHECK_EQ(v.row(2), 0x77u);
	RT_CHECK_EQ(v.col(1), 0x88u);
	v.write32(reg::kStat, 0xffffffffu);  // only FDR is writable
	RT_CHECK_EQ(v.stat(), vstat::kFdr);
	v.write32(reg::kStat, 0);
	RT_CHECK_EQ(v.stat(), 0u);
	RT_CHECK_EQ(v.read32(reg::kFbrst), 0u);
	v.write32(reg::kErr, 0xff);
	RT_CHECK_EQ(v.read32(reg::kErr), 7u);
	// MSCAL with ITOPS > 0xff on VIF0: ITOP keeps 8 bits.
	TestHost h0;
	Vif v0(0, h0);
	Stream t;
	t << code(cmd::kItop, 0, 0x1ab) << code(cmd::kMscal, 0, 0);
	RT_CHECK_EQ(feed(v0, t), 1u);
	RT_CHECK_EQ(v0.read32(reg::kItop), 0xabu);
	RT_CHECK_EQ(v0.read32(reg::kTops), 0u);
	RT_CHECK_EQ(v0.read32(reg::kTop), 0u);
	// FQC counts the queued FIFO qwords and the part-consumed one.
	h0.busy = true;
	Stream f;
	f << code(cmd::kFlushe) << code(cmd::kNop) << code(cmd::kNop) << code(cmd::kNop);
	RT_CHECK_EQ(feed(v0, f), 0u);
	RT_CHECK_EQ(v0.stat() >> vstat::kFqcShift, 1u);
}

// FBRST: STP stops at the next VIFcode boundary (VSS), FBK at once (VFS), STC resumes, RST
// clears the decoder, ERR and STAT but keeps ROW/COL.
RT_TEST(fbrst) {
	TestHost h;
	Vif v(1, h);
	Stream s;
	s << code(cmd::kNop) << code(cmd::kNop) << code(cmd::kStrow) << 1u;  // STROW: one word of four
	RT_CHECK_EQ(feed(v, s), 1u);
	RT_CHECK(v.busy());
	v.write32(reg::kFbrst, fbrst::kStp);
	RT_CHECK((v.stat() & vstat::kVss) != 0);
	RT_CHECK(!v.stalled());  // takes effect at the boundary
	Stream t;
	t << 2u << 3u << 4u << code(cmd::kMark, 0, 1);
	const uint8_t* tb = t.bytes();
	RT_CHECK_EQ(v.accept(tb, 1), 0u);
	RT_CHECK(v.stall() == Stall::Stop);
	RT_CHECK_EQ(v.row(3), 4u);
	RT_CHECK_EQ(v.pending_offset(), 3u);
	v.write32(reg::kFbrst, fbrst::kStc);
	RT_CHECK_EQ(h.resumes, 1);
	RT_CHECK_EQ(v.accept(tb, 1), 1u);
	RT_CHECK_EQ(v.read32(reg::kMark), 1u);
	v.write32(reg::kFbrst, fbrst::kFbk);
	RT_CHECK(v.stall() == Stall::ForceBreak);
	RT_CHECK((v.stat() & vstat::kVfs) != 0);
	RT_CHECK_EQ(v.accept(tb, 1), 0u);
	v.write32(reg::kFbrst, fbrst::kStc);
	RT_CHECK(!v.stalled());
	// RST in the middle of an UNPACK.
	Stream u;
	u << code(cmd::kStcycl, 0, 0x0101) << unpack(0, 0, 8, 0) << 1u << 2u;
	RT_CHECK_EQ(feed(v, u), 1u);
	RT_CHECK(v.busy());
	v.write32(reg::kErr, err::kMe1);
	v.write32(reg::kFbrst, fbrst::kRst);
	RT_CHECK(!v.busy());
	RT_CHECK_EQ(v.read32(reg::kErr), 0u);
	RT_CHECK_EQ(v.stat(), 0u);
	RT_CHECK_EQ(v.row(0), 1u);
	RT_CHECK_EQ(h.msk.size(), 1u);  // VIF1 reset lifts MSKPATH3
	Stream w;
	w << code(cmd::kMark, 0, 0x99);
	RT_CHECK_EQ(feed(v, w), 1u);
	RT_CHECK_EQ(v.read32(reg::kMark), 0x99u);
}

// Unknown VIFcodes set ER1 (unless ERR.ME1), act as a one-word NOP and drop their i bit.
RT_TEST(unknown_codes) {
	TestHost h;
	Vif v(1, h);
	Stream s;
	s << code(0x08) << code(cmd::kMark, 0, 1) << code(0x67, 0, 0, true) << code(cmd::kMark, 0, 2);
	RT_CHECK_EQ(feed(v, s), 1u);
	RT_CHECK((v.stat() & vstat::kEr1) != 0);
	RT_CHECK_EQ(v.read32(reg::kMark), 2u);
	RT_CHECK_EQ(h.irqs, 0);
	RT_CHECK_EQ(v.stats().errors, 2u);
	v.write32(reg::kFbrst, fbrst::kStc);
	RT_CHECK((v.stat() & vstat::kEr1) == 0);
	v.write32(reg::kErr, err::kMe1);
	Stream t;
	t << code(0x7b) << code(0x12);
	RT_CHECK_EQ(feed(v, t), 1u);
	RT_CHECK((v.stat() & vstat::kEr1) == 0);
	// 0x63 (S-5) is an UNPACK with no data that writes nothing.
	Stream u;
	u << code(0x63, 4, 0) << code(cmd::kMark, 0, 3);
	RT_CHECK_EQ(feed(v, u), 1u);
	RT_CHECK_EQ(v.read32(reg::kMark), 3u);
	RT_CHECK_EQ(v.stats().qw_written, 0u);
}

// rt_dmac source chain on VIF1 with TTE: VIFcodes in tags and data, an i-bit stall in the
// middle; STC and rt_dmac_run() finish the chain.
RT_TEST(dmac_chain) {
	RtMem* mem = rt_mem_create();
	RtDmac* d = rt_dmac_create(mem);
	RT_CHECK_EQ(rt_dmac_attach(d), 0);
	TestHost h;
	Vif v(1, h);
	DmacPort port;
	port.vif[1] = &v;
	const RtDmacDevice dev = make_dmac_device(port);
	rt_dmac_set_device(d, RT_DMAC_VIF1, &dev);
	auto put_tag = [&](uint32_t at, uint64_t lo, uint32_t c0, uint32_t c1) {
		rt_mem_write(mem, at, 8, lo);
		rt_mem_write(mem, at + 8, 4, c0);
		rt_mem_write(mem, at + 12, 4, c1);
	};
	// 0x1000: cnt 1 tag with STCYCL / UNPACK S-32 x4; data: 4 words.
	put_tag(0x1000, rt_dmac_tag(RT_DMAC_TAG_CNT, 1, 0, 0), code(cmd::kStcycl, 0, 0x0101), unpack(0, 0, 4, 0x20));
	for (uint32_t k = 0; k < 4; ++k) rt_mem_write(mem, 0x1010 + 4 * k, 4, 0x1000 + k);
	// 0x1020: cnt 1 tag with NOP(i) / MARK 5; data: MARK 6, NOPs.
	put_tag(0x1020, rt_dmac_tag(RT_DMAC_TAG_CNT, 1, 0, 0), code(cmd::kNop, 0, 0, true), code(cmd::kMark, 0, 5));
	rt_mem_write(mem, 0x1030, 4, code(cmd::kMark, 0, 6));
	// 0x1040: end 0.
	put_tag(0x1040, rt_dmac_tag(RT_DMAC_TAG_END, 0, 0, 0), 0, 0);
	rt_dmac_write32(d, RT_DMAC_D_CTRL, RT_DMAC_CTRL_DMAE);
	rt_dmac_write32(d, RT_DMAC_CH_VIF1 + RT_DMAC_TADR, 0x1000);
	rt_dmac_write32(d, RT_DMAC_CH_VIF1 + RT_DMAC_QWC, 0);
	rt_dmac_write32(d, RT_DMAC_CH_VIF1 + RT_DMAC_CHCR,
	                RT_DMAC_CHCR_DIR | (RT_DMAC_MODE_CHAIN << RT_DMAC_CHCR_MOD_SHIFT) | RT_DMAC_CHCR_TTE | RT_DMAC_CHCR_STR);
	RT_CHECK_EQ(h.irqs, 1);
	RT_CHECK(v.stall() == Stall::Irq);
	RT_CHECK_EQ(rt_dmac_channel_state(d, RT_DMAC_VIF1), uint32_t(RT_DMAC_WAIT_DEVICE));
	RT_CHECK_EQ(h.data32(1, 0x230), 0x1003u);
	RT_CHECK_EQ(v.read32(reg::kMark), 0u);
	v.write32(reg::kFbrst, fbrst::kStc);
	rt_dmac_run(d);
	RT_CHECK_EQ(v.read32(reg::kMark), 6u);
	RT_CHECK_EQ(rt_dmac_channel_state(d, RT_DMAC_VIF1), uint32_t(RT_DMAC_IDLE));
	RT_CHECK((rt_dmac_read32(d, RT_DMAC_CH_VIF1 + RT_DMAC_CHCR) & RT_DMAC_CHCR_STR) == 0);
	rt_dmac_destroy(d);
	rt_mem_destroy(mem);
}

// The register window and the FIFO through rt_mem: 32-bit and byte access, FIFO 128-bit and
// two 64-bit stores.
RT_TEST(mmio_and_fifo) {
	RtMem* mem = rt_mem_create();
	TestHost h;
	Vif v0(0, h), v1(1, h);
	RT_CHECK_EQ(attach_mmio(mem, v0), 0);
	RT_CHECK_EQ(attach_mmio(mem, v1), 0);
	RT_CHECK_EQ(attach_mmio(mem, v1), -1);
	rt_mem_write(mem, 0xB0003D00u, 4, 0x11223344u);  // VIF1_R0 (uncached segment)
	RT_CHECK_EQ(v1.row(0), 0x11223344u);
	rt_mem_write(mem, kVif1Base + reg::kR0 + 1, 1, 0xaa);
	RT_CHECK_EQ(v1.row(0), 0x1122aa44u);
	RT_CHECK_EQ(rt_mem_read(mem, kVif1Base + reg::kR0, 4), 0x1122aa44u);
	RT_CHECK_EQ(rt_mem_read(mem, kVif1Base + reg::kR0 + 2, 2), 0x1122u);
	const uint64_t q[2] = {uint64_t(code(cmd::kMark, 0, 0x31)) | (uint64_t(code(cmd::kItop, 0, 7)) << 32), 0};
	rt_mem_write128(mem, kVif0Fifo, q);
	RT_CHECK_EQ(rt_mem_read(mem, kVif0Base + reg::kMark, 4), 0x31u);
	RT_CHECK_EQ(v0.read32(reg::kItops), 7u);
	rt_mem_write(mem, kVif1Fifo, 8, code(cmd::kMark, 0, 0x41));
	RT_CHECK_EQ(v1.read32(reg::kMark), 0u);  // low half latched
	rt_mem_write(mem, kVif1Fifo + 8, 8, 0);
	RT_CHECK_EQ(v1.read32(reg::kMark), 0x41u);
	// FIFO writes while stalled queue up and drain on STC.
	rt_mem_write(mem, kVif1Base + reg::kFbrst, 4, fbrst::kFbk);
	const uint64_t q2[2] = {code(cmd::kMark, 0, 0x51), 0};
	rt_mem_write128(mem, kVif1Fifo, q2);
	RT_CHECK_EQ(v1.read32(reg::kMark), 0x41u);
	RT_CHECK_EQ(v1.stat() >> vstat::kFqcShift, 1u);
	rt_mem_write(mem, kVif1Base + reg::kFbrst, 4, fbrst::kStc);
	RT_CHECK_EQ(v1.read32(reg::kMark), 0x51u);
	RT_CHECK_EQ(v1.stat() >> vstat::kFqcShift, 0u);
	rt_mem_destroy(mem);
}

int main(int argc, char** argv) {
	std::setlocale(LC_ALL, "C");
	return rt_test::run_all(argc, argv);
}
