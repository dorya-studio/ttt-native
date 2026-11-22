// SPDX-License-Identifier: GPL-3.0-or-later
//
// rc_tests vu0 (CTest rc_vu0): the COP2 slice's rules below the e2e programs. The e2e.cop2_*
// tests run the ops through rc-codegen, clang and the tiny runner; these check what a whole
// program cannot isolate:
//   emitted_set  all 130 VU0-unit ops are native: the 33 non-arithmetic ones, the 85 FMAC ops
//                and the 12 of the divide unit, the conversions and CLIP
//   fields       the emitter takes VI indices from the low 4 bits of every 5-bit field (ARMSX2's
//                _It_, _Is_, _Id_, VUops.cpp:60-62) and drops every write to VI0 and VF0, for
//                all 32 values of each field
//   helpers      rc_helpers/vu0.h compiled here: a VI write keeps the upper half (which guest
//                code cannot set), VuIlwLaneOffset for all 16 dest values (VU.h:200-215), the R
//                LFSR against hand-worked steps (VUops.cpp:1369-1377), VMR32 in place
//   fmac_forms   every FMAC op's statement: the helper, the kind, ACC or fd (the flags still set
//                for fd = 0 and an empty dest; MAX, MINI and ABS dropped there), the broadcast
//                lane, I, Q or the OP rotation, from a 5-bit fd field
//   fmac_helpers the FMAC helpers against hand-worked lanes (VUflags.cpp, VUops.cpp): MAC per
//                lane, the STATUS merge keeping D/I and the sticky field, the product stage's
//                stickies, VU MADD accumulating a product between 0x7FFFFFFF and 2^129 where
//                COP1's MADD.S ends, OPMULA's rotation and +0 lane, operands read before writes
//   misc_forms   the statement of VDIV, VSQRT, VRSQRT (fsf, ftf), ITOF/FTOI (k; dropped for ft =
//                0 or an empty dest) and CLIPw (never dropped, dest unread), for every field value
//   misc_helpers the divide unit (D or I, never both from the zero test; RSQRT's sign test before
//                it; SYNCFDIV's cause pair replaced and stickies kept), ITOF's chop (2^24 + 1 and
//                + 3, INT32_MAX, INT32_MIN), FTOI's saturation at 2^31 for each k and its
//                truncation, CLIP's history and bound, on hand-worked lanes
//   fmac_fast    the four-lane fast path of rc_vu0_fmac against the lane-by-lane model alone
//                (rc_vu0_fmac_model), bit for bit in every VF, ACC, MAC and STATUS, for every
//                kind, form and dest on 2^20 generated operand sets that mix random words, short
//                significands (the array's corner), zeros, denormals and exponent fields near
//                0, 1, 2, 127, 253, 254 and 255; and the multiplier array exact whenever the
//                recoded significand's low 16 bits are zero (rc_fpu_mul_one_ulp_low's shortcut)
//   fp_mode_independent  the FMAC, the divide unit, the conversions and COP1's arithmetic give
//                the same bits under VU0 Tier C's host FP mode (round toward zero, flush to zero)
//                as under the default one (translator 0.4.3: rt_host keeps that mode across EE
//                code between VCALLMS), and the mode does change a host division here
#include <cstdio>
#include <cstring>
#include <set>
#include <string>
#include <vector>

#include <map>

#include "analyze/r5900.h"
#include "codegen/emit_c.h"
#include "codegen/emit_vu0.h"
#include "rc_helpers/fpu_cop1.h"
#include "rc_helpers/vu0.h"
#include "support/test.h"

using rc::Op;

namespace {

std::uint32_t special1(unsigned dest, unsigned ft, unsigned fs, unsigned fd, unsigned funct)
{
	return (0x12u << 26) | (1u << 25) | (dest << 21) | (ft << 16) | (fs << 11) | (fd << 6) | funct;
}

std::uint32_t special2(unsigned dest, unsigned ft, unsigned fs, unsigned idx)
{
	return (0x12u << 26) | (1u << 25) | (dest << 21) | (ft << 16) | (fs << 11) | ((idx >> 2) << 6) | 0x3Cu | (idx & 3u);
}

std::string stmt(std::uint32_t word) { return rc::vu0_statement(rc::Insn(0x00100000u, word)); }

// The 85 FMAC ops of translator 0.4.1.
const std::set<std::string> &fmac_names()
{
	static const std::set<std::string> m = [] {
		std::set<std::string> r;
		for (const char *n : {"ADD", "SUB", "MUL", "MADD", "MSUB"})
			for (const char *sfx : {"", "i", "q", "x", "y", "z", "w", "A", "Ai", "Aq", "Ax", "Ay", "Az", "Aw"})
				r.insert(std::string("V") + n + sfx);
		for (const char *n : {"MAX", "MINI"})
			for (const char *sfx : {"", "i", "x", "y", "z", "w"})
				r.insert(std::string("V") + n + sfx);
		r.insert({"VOPMULA", "VOPMSUB", "VABS"});
		return r;
	}();
	return m;
}

// Every VU0-unit op of the two SPECIAL tables, by name, with its fields zero.
const std::map<std::string, std::uint32_t> &special_words()
{
	static const std::map<std::string, std::uint32_t> m = [] {
		std::map<std::string, std::uint32_t> r;
		for (unsigned fn = 0; fn < 0x3C; ++fn)
			r.emplace(rc::name(rc::decode(special1(0, 0, 0, 0, fn))), special1(0, 0, 0, 0, fn));
		for (unsigned idx = 0; idx < 128; ++idx)
			r.emplace(rc::name(rc::decode(special2(0, 0, 0, idx))), special2(0, 0, 0, idx));
		return r;
	}();
	return m;
}

std::uint32_t op_word(const std::string &name, unsigned dest, unsigned ft, unsigned fs, unsigned fd)
{
	const auto it = special_words().find(name);
	if (it == special_words().end()) {
		t::fail(__FILE__, __LINE__, "no word decodes to " + name);
		return 0;
	}
	// SPECIAL2 ops (the A forms, OPMULA, ABS) have no fd field: bits 6-10 are their opcode.
	const bool s2 = (it->second & 0x3Cu) == 0x3Cu;
	return it->second | (dest << 21) | (ft << 16) | (fs << 11) | (s2 ? 0u : fd << 6);
}

std::uint32_t lane_of(const RcEe &c, unsigned vf, unsigned l) { return rc_vu_lane(&c.vu0.vf[vf], l); }

void set_vf(RcEe &c, unsigned vf, std::uint32_t x, std::uint32_t y, std::uint32_t z, std::uint32_t w)
{
	c.vu0.vf[vf].lo = x | (std::uint64_t(y) << 32);
	c.vu0.vf[vf].hi = z | (std::uint64_t(w) << 32);
}

}  // namespace

RC_TEST(vu0, emitted_set)
{
	std::set<std::string> want = {
		"LQC2", "SQC2", "QMFC2", "QMTC2", "CFC2", "CTC2", "BC2F", "BC2T", "BC2FL", "BC2TL",
		"VIADD", "VISUB", "VIADDI", "VIAND", "VIOR", "VMTIR", "VMFIR", "VILWR", "VISWR",
		"VLQI", "VLQD", "VSQI", "VSQD", "VRINIT", "VRGET", "VRNEXT", "VRXOR",
		"VMOVE", "VMR32", "VNOP", "VWAITQ", "VCALLMS", "VCALLMSR"};
	CHECK_EQ(want.size(), std::size_t{33});
	// The 85 FMAC ops of translator 0.4.1: ADD, SUB, MUL, MADD and MSUB with their bc, i,
	// q and A forms (70), MAX and MINI with bc and i (12), OPMULA, OPMSUB, ABS.
	const std::set<std::string> &fmac = fmac_names();
	CHECK_EQ(fmac.size(), std::size_t{85});
	want.insert(fmac.begin(), fmac.end());
	CHECK_EQ(want.size(), std::size_t{118});
	// The divide unit, the conversions and CLIP of translator 0.4.2.
	for (const char *n : {"VDIV", "VSQRT", "VRSQRT", "VITOF0", "VITOF4", "VITOF12", "VITOF15", "VFTOI0", "VFTOI4",
	                      "VFTOI12", "VFTOI15", "VCLIPw"})
		want.insert(n);
	CHECK_EQ(want.size(), std::size_t{130});
	std::set<std::string> got;
	unsigned vu0_ops = 0;
	for (std::size_t k = 0; k < rc::kOpCount; ++k) {
		const Op op = static_cast<Op>(k);
		if (rc::info(op).unit != rc::Unit::VU0)
			continue;
		++vu0_ops;
		if (rc::emitted_natively(op))
			got.insert(rc::name(op));
	}
	CHECK(got == want);
	CHECK_EQ(vu0_ops, 130u);  // the 128 COP2-class ops and LQC2/SQC2
	std::printf("  %zu of %u VU0-unit ops emitted natively\n", got.size(), vu0_ops);
}

// Every field value 0-31: the statement names VI[field & 15], and a destination of VI0 (a field
// of 0 or 16) gives no write at all.
RC_TEST(vu0, fields)
{
	struct Vi3 {
		unsigned funct;
		const char *opch;
	};
	const Vi3 ops[] = {{0x30, "+"}, {0x31, "-"}, {0x34, "&"}, {0x35, "|"}};  // VIADD VISUB VIAND VIOR
	for (const Vi3 &o : ops) {
		for (unsigned f = 0; f < 32; ++f) {
			// id = f, is = 2, it = 3
			const std::string d = stmt(special1(0, 3, 2, f, o.funct));
			if ((f & 15u) == 0)
				CHECK_MSG(d.find("rc_vi_set16") == std::string::npos, "id " << f << ": " << d);
			else
				CHECK_MSG(d == "rc_vi_set16(c, " + std::to_string(f & 15u) + ", rc_vi16(c, 2) " + o.opch + " rc_vi16(c, 3));",
				          "id " << f << ": " << d);
			// id = 1, is = f, it = f ^ 16 (the same 4-bit register)
			const std::string s = stmt(special1(0, f ^ 16u, f, 1, o.funct));
			const std::string r = "rc_vi16(c, " + std::to_string(f & 15u) + ")";
			CHECK_MSG(s == "rc_vi_set16(c, 1, " + r + " " + o.opch + " " + r + ");", "is/it " << f << ": " << s);
		}
	}
	for (unsigned f = 0; f < 32; ++f) {
		// VIADDI it = f, is = f ^ 16, imm5 = f (sign-extended)
		const std::string v = stmt(special1(0, f, f ^ 16u, f, 0x32));
		const std::uint32_t imm = (f & 16u) ? (f | 0xFFFFFFE0u) : f;
		char want[96];
		std::snprintf(want, sizeof want, "rc_vi_set16(c, %u, rc_vi16(c, %u) + 0x%08Xu);", f & 15u, f & 15u, imm);
		if ((f & 15u) == 0)
			CHECK_MSG(v.find("rc_vi_set16") == std::string::npos, "viaddi it " << f << ": " << v);
		else
			CHECK_MSG(v == want, "viaddi " << f << ": " << v << ", want " << want);
		// VMTIR it = f from VF[f] lane y; VMFIR into VF[f] (a 5-bit VF field) from VI[f & 15]
		const std::string m = stmt(special2(1, f, f, 0x3C));
		if ((f & 15u) == 0)
			CHECK_MSG(m.find("rc_vmtir") == std::string::npos, "vmtir " << f << ": " << m);
		else
			CHECK_MSG(m == "rc_vmtir(c, " + std::to_string(f & 15u) + ", " + std::to_string(f) + ", 1);", "vmtir " << f << ": " << m);
		const std::string fi = stmt(special2(15, f, f, 0x3D));
		if (f == 0)
			CHECK_MSG(fi.find("rc_vmfir") == std::string::npos, "vmfir to vf0: " << fi);
		else
			CHECK_MSG(fi == "rc_vmfir(c, " + std::to_string(f) + ", " + std::to_string(f & 15u) + ", 15u);", "vmfir " << f << ": " << fi);
	}
	// QMTC2 and CTC2 to register 0 are dropped; CFC2 of the host's registers is emit_c.cpp's.
	CHECK(stmt(0x48A80000u).find("vf[0]") == std::string::npos);  // qmtc2 $8, $vf0
	CHECK(stmt(0x48C80000u).find("vi[0]") == std::string::npos);  // ctc2 $8, $vi0
	for (unsigned n : {26u, 28u, 29u, 31u})
		CHECK_MSG(stmt(0x48480000u | (n << 11)).empty(), "cfc2 of vi" << n << " is a host call");
	for (unsigned n : {28u, 31u})
		CHECK_MSG(stmt(0x48C80000u | (n << 11)).empty(), "ctc2 to vi" << n << " is a host call");
	for (unsigned n : {17u, 26u, 29u})
		CHECK_MSG(stmt(0x48C80000u | (n << 11)).find("c->vu0.vi") == std::string::npos, "ctc2 to read-only vi" << n);
}

RC_TEST(vu0, helpers)
{
	static std::uint8_t page[4096];
	std::vector<std::uint8_t *> vtab(1u << 20, nullptr);
	for (unsigned m = 0; m < 4; ++m)
		vtab[(RC_VU0_DATA_BASE >> 12) + m] = page;
	RcEe c;
	std::memset(&c, 0, sizeof c);
	c.vtab_r = vtab.data();
	c.vtab_w = vtab.data();

	// A VI1-15 write keeps the upper half (only a host could put bits there; ARMSX2 writes US[0]).
	c.vu0.vi[5] = 0xABCD0000u;
	rc_vi_set16(&c, 5, 0x12345u);
	CHECK_EQ(c.vu0.vi[5], 0xABCD2345u);
	CHECK_EQ(rc_vi16(&c, 5), 0x2345u);

	// VuIlwLaneOffset for every dest: any of x, y, z selects (z << 3) | (y << 2); else w (12).
	const std::uint32_t lane_off[16] = {12, 12, 8, 8, 4, 4, 12, 12, 0, 0, 8, 8, 4, 4, 12, 12};
	for (std::uint32_t d = 0; d < 16; ++d)
		CHECK_MSG(rc_vu_ilw_offset(d) == lane_off[d], "dest " << d);

	// The LFSR: the steps worked out by hand in e2e.cop2_r, then three more.
	c.vu0.vi[RC_VU0_VI_R] = 0x3FB45678u;
	const std::uint32_t steps[5] = {0x3FE8ACF1u, 0x3FD159E2u, 0x3FA2B3C5u, 0x3FC5678Au, 0x3F8ACF15u};
	for (std::uint32_t s : steps) {
		rc_vu0_r_advance(&c);
		CHECK_EQ(c.vu0.vi[RC_VU0_VI_R], s);
	}

	// VMR32 in place, w alone: w = the old x.
	c.vu0.vf[7].lo = 0x2222222211111111ull;
	c.vu0.vf[7].hi = 0x4444444433333333ull;
	rc_vmr32(&c, 7, 7, 1u);
	CHECK_EQ(c.vu0.vf[7].hi, 0x1111111133333333ull);
	rc_vmr32(&c, 7, 7, 15u);  // x = y, y = z, z = w (now 0x11111111), w = the old x
	CHECK_EQ(c.vu0.vf[7].lo, 0x3333333322222222ull);
	CHECK_EQ(c.vu0.vf[7].hi, 0x1111111111111111ull);

	// VU memory wraps at 0xFFF; VISWR zero-extends; VILWR reads its lane.
	CHECK_EQ(rc_vu0_mem(0x1010u), RC_VU0_DATA_BASE + 0x10u);
	c.vu0.vi[2] = 0xBEEFu;
	std::memset(page, 0xFF, sizeof page);
	rc_viswr(&c, 2, 8u | 1u, 0x1020u, 0);  // x and w at 0x020
	CHECK(page[0x20] == 0xEF && page[0x21] == 0xBE && page[0x22] == 0 && page[0x23] == 0);
	CHECK(page[0x24] == 0xFF && page[0x2C] == 0xEF && page[0x2F] == 0);
	rc_vilwr(&c, 3, 2u, 0x20u, 0);          // z: offset 8, still 0xFFFF
	CHECK_EQ(c.vu0.vi[3], 0xFFFFu);
	rc_vilwr(&c, 3, 1u, 0x20u, 0);          // w: offset 12
	CHECK_EQ(c.vu0.vi[3], 0xBEEFu);
}

// The statement of each of the 85 FMAC ops, from its name: ADD/SUB/MUL/MADD/MSUB[A][i|q|x|y|z|w]
// call rc_vu0_fmac with the kind, ACC or fd and the broadcast; MAX/MINI[i|x|y|z|w] rc_vu0_minmax;
// OPMULA and OPMSUB the OP rotation (to ACC and to fd); ABS rc_vabs into ft.
RC_TEST(vu0, fmac_forms)
{
	unsigned n = 0;
	for (const std::string &name : fmac_names()) {
		const std::string got = stmt(op_word(name, 15, 3, 2, 17));
		std::string want;
		std::string base = name.substr(1), sfx;
		const char *kinds[] = {"MADD", "MSUB", "ADD", "SUB", "MUL"};
		const char *kname[] = {"RC_VU_MADD", "RC_VU_MSUB", "RC_VU_ADD", "RC_VU_SUB", "RC_VU_MUL"};
		const auto bc_of = [](const std::string &x) -> std::string {
			if (x.empty()) return "RC_VU_BC_NONE";
			switch (x[0]) {
			case 'i': return "RC_VU_BC_I";
			case 'q': return "RC_VU_BC_Q";
			case 'x': return "RC_VU_BC_X";
			case 'y': return "RC_VU_BC_Y";
			case 'z': return "RC_VU_BC_Z";
			default: return "RC_VU_BC_W";
			}
		};
		if (name == "VOPMULA")
			want = "rc_vu0_fmac(c, RC_VU_MUL, 15u, RC_VU_TO_ACC, 2, 3, RC_VU_BC_OP);";
		else if (name == "VOPMSUB")
			want = "rc_vu0_fmac(c, RC_VU_MSUB, 15u, 17, 2, 3, RC_VU_BC_OP);";
		else if (name == "VABS")
			want = "rc_vabs(c, 3, 2, 15u);";
		else if (base.rfind("MAX", 0) == 0 || base.rfind("MINI", 0) == 0) {
			const bool mx = base.rfind("MAX", 0) == 0;
			want = std::string("rc_vu0_minmax(c, ") + (mx ? "1u" : "0u") + ", 15u, 17, 2, 3, " + bc_of(base.substr(mx ? 3 : 4)) + ");";
		} else {
			for (int k = 0; k < 5; ++k) {
				const std::string kn = kinds[k];
				if (base.rfind(kn, 0) != 0)
					continue;
				sfx = base.substr(kn.size());
				const bool acc = !sfx.empty() && sfx[0] == 'A';
				if (acc)
					sfx = sfx.substr(1);
				want = std::string("rc_vu0_fmac(c, ") + kname[k] + ", 15u, " + (acc ? "RC_VU_TO_ACC" : "17") + ", 2, 3, " + bc_of(sfx) + ");";
				break;
			}
		}
		CHECK_MSG(got == want, name << ": " << got << ", want " << want);
		++n;
		// Where nothing changes: MAX/MINI with fd = 0 or no lane, ABS with ft = 0 or no lane. An
		// FMAC with fd = 0 or no lane still sets MAC and STATUS.
		const std::string fd0 = stmt(op_word(name, 15, 3, 2, 0)), d0 = stmt(op_word(name, 0, 3, 2, 17));
		if (name == "VABS") {
			CHECK_MSG(stmt(op_word(name, 15, 0, 2, 0)).find("rc_vabs") == std::string::npos, "vabs to vf0");
			CHECK_MSG(d0.find("rc_vabs") == std::string::npos, "vabs, no lane");
		} else if (want.rfind("rc_vu0_minmax", 0) == 0) {
			CHECK_MSG(fd0.find("rc_vu0_minmax") == std::string::npos, name << " to vf0: " << fd0);
			CHECK_MSG(d0.find("rc_vu0_minmax") == std::string::npos, name << ", no lane: " << d0);
		} else {
			CHECK_MSG(fd0.rfind("rc_vu0_fmac(c, ", 0) == 0, name << " to vf0: " << fd0);
			if (want.find("RC_VU_TO_ACC") == std::string::npos)
				CHECK_MSG(fd0.find(", 15u, 0, 2, 3, ") != std::string::npos, name << " to vf0: " << fd0);
			CHECK_MSG(d0.rfind("rc_vu0_fmac(c, ", 0) == 0 && d0.find(", 0u, ") != std::string::npos, name << ", no lane: " << d0);
		}
	}
	std::printf("  %u FMAC statements checked\n", n);
	CHECK_EQ(n, 85u);
}

RC_TEST(vu0, fmac_helpers)
{
	RcEe c;
	std::memset(&c, 0, sizeof c);
	const std::uint32_t one = 0x3F800000u, two = 0x40000000u, m_one = 0xBF800000u;

	// VADD.xw: x = 1 + 1, w = 1 + -1 = +0 (Z on w); y and z keep their words, their MAC bits
	// clear. STATUS: Z replaces the cause nibble (0xF before), the sticky field gains Z (0x40),
	// D/I (0x30) and the other stickies stay; bits above 0xFFF go.
	set_vf(c, 1, one, one, one, one);
	set_vf(c, 2, one, two, two, m_one);
	set_vf(c, 3, 7, 7, 7, 7);
	c.vu0.vi[17] = 0xFFFFu;
	c.vu0.vi[16] = 0x1F3Fu & ~0x40u;
	rc_vu0_fmac(&c, RC_VU_ADD, 9u, 3, 1, 2, RC_VU_BC_NONE);
	CHECK(lane_of(c, 3, 0) == two && lane_of(c, 3, 1) == 7 && lane_of(c, 3, 2) == 7 && lane_of(c, 3, 3) == 0);
	CHECK_EQ(c.vu0.vi[17], 0x0001u);
	CHECK_EQ(c.vu0.vi[16], 0x0F71u);

	// MUL: 2^128 * 2 overflows (O, word sign | 0x7FFFFFFF); -2^128 * 2 too, with S; 2^-126 * 0.5
	// underflows (U and Z, a signed zero); 1.0 * 1.0 nothing. MAC 0x8C00 | 0x4000 | ... per lane.
	set_vf(c, 4, 0x7F800000u, 0xFF800000u, 0x00800000u, one);
	set_vf(c, 5, two, two, 0x3F000000u, one);
	c.vu0.vi[16] = 0;
	rc_vu0_fmac(&c, RC_VU_MUL, 15u, 6, 4, 5, RC_VU_BC_NONE);
	CHECK(lane_of(c, 6, 0) == 0x7FFFFFFFu && lane_of(c, 6, 1) == 0xFFFFFFFFu && lane_of(c, 6, 2) == 0 && lane_of(c, 6, 3) == one);
	CHECK_EQ(c.vu0.vi[17], 0xC000u | 0x0040u | 0x0200u | 0x0002u);
	CHECK_EQ(c.vu0.vi[16], 0x0Fu | (0x0Fu << 6));

	// SUB below 2^-126: 1.75 * 2^-126 - 2^-126 keeps the mantissa bits (0x00400000) and sets U
	// and Z although the word is not zero (VUflags.cpp:47-51).
	set_vf(c, 7, 0x00E00000u, 0, 0, 0);
	set_vf(c, 8, 0x00800000u, 0, 0, 0);
	c.vu0.vi[16] = 0;
	rc_vu0_fmac(&c, RC_VU_SUB, 8u, 9, 7, 8, RC_VU_BC_NONE);
	CHECK_EQ(lane_of(c, 9, 0), 0x00400000u);
	CHECK_EQ(c.vu0.vi[17], 0x0808u);
	CHECK_EQ(c.vu0.vi[16], 0x05u | (0x05u << 6));

	// MADD's product stage: ACC = 1.0 plus an underflowing product (2^-126 * 0.5) is 1.0 with no
	// cause, but sticky U and Z (0x140); ACC = 4.0 plus (-2 * 1) is 2.0, sticky S (0x80) only.
	set_vf(c, 10, 0x00800000u, 0xC0000000u, 0, 0);
	set_vf(c, 11, 0x3F000000u, one, 0, 0);
	c.vu0.acc.lo = one | (std::uint64_t(0x40800000u) << 32);
	c.vu0.acc.hi = 0;
	c.vu0.vi[16] = 0;
	rc_vu0_fmac(&c, RC_VU_MADD, 8u, 12, 10, 11, RC_VU_BC_NONE);
	CHECK_EQ(lane_of(c, 12, 0), one);
	CHECK_EQ(c.vu0.vi[17], 0u);
	CHECK_EQ(c.vu0.vi[16], 0x140u);
	c.vu0.vi[16] = 0;
	rc_vu0_fmac(&c, RC_VU_MADD, 4u, 12, 10, 11, RC_VU_BC_NONE);
	CHECK_EQ(lane_of(c, 12, 1), two);
	CHECK_EQ(c.vu0.vi[16], 0x080u);

	// A product between 0x7FFFFFFF and 2^129 chops onto 0x7FFFFFFF without O and is accumulated
	// (EeFpuModel::MulAccumulate): (2 - 2^-22) * 2^127 * (1 + 2^-23) * 2 = (2 - 2^-45) * 2^128,
	// plus -FLT_MAX, is FLT_MAX. COP1's MADD.S ends the instruction there instead (rc_madd_s):
	// 0x7FFFFFFF.
	set_vf(c, 13, 0x7F7FFFFEu, 0x7F800000u, 0x7F800000u, 0);
	set_vf(c, 14, 0x40000001u, two, two, 0);
	c.vu0.acc.lo = 0xFF7FFFFFu | (std::uint64_t(0xFF7FFFFFu) << 32);
	c.vu0.acc.hi = 0xFF7FFFFFu;
	c.vu0.vi[16] = 0;
	rc_vu0_fmac(&c, RC_VU_MADD, 8u, 15, 13, 14, RC_VU_BC_NONE);
	CHECK_EQ(lane_of(c, 15, 0), 0x7F7FFFFFu);
	CHECK_EQ(c.vu0.vi[17], 0u);
	CHECK_EQ(c.vu0.vi[16], 0u);
	RcEe e;
	std::memset(&e, 0, sizeof e);
	CHECK_EQ(rc_madd_s(&e, 0xFF7FFFFFu, 0x7F7FFFFEu, 0x40000001u, 0), 0x7FFFFFFFu);
	// 2^128 * 2 = 2^129 ends it: MADD gives +EEMAX with O, MSUB -EEMAX with O and S; the product's
	// O (and no S) goes to the sticky field.
	c.vu0.vi[16] = 0;
	rc_vu0_fmac(&c, RC_VU_MADD, 4u, 15, 13, 14, RC_VU_BC_NONE);
	CHECK_EQ(lane_of(c, 15, 1), 0x7FFFFFFFu);
	CHECK_EQ(c.vu0.vi[17], 0x4000u);
	CHECK_EQ(c.vu0.vi[16], 0x08u | (0x08u << 6));
	c.vu0.vi[16] = 0;
	rc_vu0_fmac(&c, RC_VU_MSUB, 2u, 15, 13, 14, RC_VU_BC_NONE);
	CHECK_EQ(lane_of(c, 15, 2), 0xFFFFFFFFu);
	CHECK_EQ(c.vu0.vi[17], 0x2000u | 0x0020u);
	CHECK_EQ(c.vu0.vi[16], 0x0Au | (0x0Au << 6));

	// OPMULA: ACC = (fs.y * ft.z, fs.z * ft.x, fs.x * ft.y, fs.w * +0): (2*7, 3*5, 1*6, -0) with
	// fs.w = -4; the w lane is a zero with S and Z. Then OPMSUB.xyz: fd = ACC - the same products.
	set_vf(c, 16, one, two, 0x40400000u, 0xC0800000u);              // (1, 2, 3, -4)
	set_vf(c, 17, 0x40A00000u, 0x40C00000u, 0x40E00000u, 0xC1000000u);  // (5, 6, 7, -8)
	rc_vu0_fmac(&c, RC_VU_MUL, 15u, RC_VU_TO_ACC, 16, 17, RC_VU_BC_OP);
	CHECK_EQ(c.vu0.acc.lo, 0x41600000u | (std::uint64_t(0x41700000u) << 32));  // 14, 15
	CHECK_EQ(c.vu0.acc.hi, 0x40C00000u | (std::uint64_t(0x80000000u) << 32));  // 6, -0
	CHECK_EQ(c.vu0.vi[17], 0x0011u);
	rc_vu0_fmac(&c, RC_VU_MSUB, 14u, 18, 16, 17, RC_VU_BC_OP);
	CHECK(lane_of(c, 18, 0) == 0 && lane_of(c, 18, 1) == 0 && lane_of(c, 18, 2) == 0);
	CHECK_EQ(c.vu0.vi[17], 0x000Eu);

	// Operands before writes: VADDx.xyzw vf19 = vf20 + vf19.x keeps the old x for every lane;
	// MULi and MULq read VI21 and VI22; fd = 0 writes nothing but the flags.
	set_vf(c, 19, one, 0x40400000u, 0x40400000u, 0x40400000u);
	set_vf(c, 20, one, one, one, one);
	rc_vu0_fmac(&c, RC_VU_ADD, 15u, 19, 20, 19, RC_VU_BC_X);
	CHECK(lane_of(c, 19, 0) == two && lane_of(c, 19, 1) == two && lane_of(c, 19, 2) == two && lane_of(c, 19, 3) == two);
	c.vu0.vi[21] = 0x40400000u;
	c.vu0.vi[22] = 0x40800000u;
	rc_vu0_fmac(&c, RC_VU_MUL, 8u, 21, 20, 0, RC_VU_BC_I);
	rc_vu0_fmac(&c, RC_VU_MUL, 4u, 21, 20, 0, RC_VU_BC_Q);
	CHECK(lane_of(c, 21, 0) == 0x40400000u && lane_of(c, 21, 1) == 0x40800000u);
	set_vf(c, 0, 0, 0, 0, one);
	rc_vu0_fmac(&c, RC_VU_SUB, 15u, 0, 20, 20, RC_VU_BC_NONE);
	CHECK(c.vu0.vf[0].lo == 0 && c.vu0.vf[0].hi == (std::uint64_t(one) << 32));
	CHECK_EQ(c.vu0.vi[17], 0x000Fu);

	// MAX and MINI on raw words (negative pairs reversed), the broadcast and I forms; no flags.
	// ABS clears the sign.
	c.vu0.vi[16] = 0x123u;
	c.vu0.vi[17] = 0x456u;
	set_vf(c, 22, m_one, 0xC0000000u, one, 0x80000000u);
	set_vf(c, 23, 0xC0000000u, m_one, 0, 0);
	rc_vu0_minmax(&c, 1u, 15u, 24, 22, 23, RC_VU_BC_NONE);
	CHECK(lane_of(c, 24, 0) == m_one && lane_of(c, 24, 1) == m_one && lane_of(c, 24, 2) == one && lane_of(c, 24, 3) == 0);
	rc_vu0_minmax(&c, 0u, 15u, 24, 22, 23, RC_VU_BC_NONE);
	CHECK(lane_of(c, 24, 0) == 0xC0000000u && lane_of(c, 24, 1) == 0xC0000000u && lane_of(c, 24, 2) == 0 && lane_of(c, 24, 3) == 0x80000000u);
	c.vu0.vi[21] = 0x3F000000u;
	rc_vu0_minmax(&c, 1u, 2u, 24, 22, 23, RC_VU_BC_I);
	CHECK_EQ(lane_of(c, 24, 2), one);
	rc_vu0_minmax(&c, 0u, 1u, 24, 22, 23, RC_VU_BC_Y);
	CHECK_EQ(lane_of(c, 24, 3), m_one);
	rc_vabs(&c, 25, 22, 15u);
	CHECK(lane_of(c, 25, 0) == one && lane_of(c, 25, 1) == two && lane_of(c, 25, 2) == one && lane_of(c, 25, 3) == 0);
	CHECK_EQ(c.vu0.vi[16], 0x123u);
	CHECK_EQ(c.vu0.vi[17], 0x456u);
}

// The statements of the divide unit, the conversions and CLIP, for every value of each
// 5-bit VF field: VDIV and VRSQRT name fs, fsf, ft and ftf (bits 21-22 and 23-24), VSQRT ft and
// ftf only; ITOFk/FTOIk name k, dest, ft and fs and are dropped for ft = 0 or an empty dest
// (applyUnaryFunction returns at once, VUops.cpp:544-545); CLIPw names fs and ft whatever its
// dest, also for ft = 0 (VF0's w is 1.0).
RC_TEST(vu0, misc_forms)
{
	unsigned n = 0;
	for (unsigned f = 0; f < 32; ++f) {
		const unsigned g = 31u - f;
		for (unsigned fsf = 0; fsf < 4; ++fsf) {
			const unsigned ftf = 3u - fsf;
			const unsigned dest = fsf | (ftf << 2);
			char w[96];
			std::snprintf(w, sizeof w, "rc_vu0_fdiv(c, RC_VU_DIV, %u, %u, %u, %u);", f, fsf, g, ftf);
			CHECK_EQ(stmt(op_word("VDIV", dest, g, f, 0)), std::string(w));
			std::snprintf(w, sizeof w, "rc_vu0_fdiv(c, RC_VU_RSQRT, %u, %u, %u, %u);", f, fsf, g, ftf);
			CHECK_EQ(stmt(op_word("VRSQRT", dest, g, f, 0)), std::string(w));
			std::snprintf(w, sizeof w, "rc_vu0_fdiv(c, RC_VU_SQRT, 0, 0, %u, %u);", g, ftf);
			CHECK_EQ(stmt(op_word("VSQRT", dest, g, f, 0)), std::string(w));
			n += 3;
		}
		for (unsigned dest = 0; dest < 16; ++dest) {
			char w[96];
			std::snprintf(w, sizeof w, "rc_vclip(c, %u, %u);", f, g);
			CHECK_EQ(stmt(op_word("VCLIPw", dest, g, f, 0)), std::string(w));
			const unsigned ks[4] = {0, 4, 12, 15};
			for (unsigned k : ks) {
				for (int toint = 0; toint < 2; ++toint) {
					const std::string name = std::string(toint ? "VFTOI" : "VITOF") + std::to_string(k);
					const std::string got = stmt(op_word(name, dest, f, g, 0));  // ft = f, fs = g
					if (f == 0 || dest == 0) {
						CHECK_MSG(got.find("rc_vu0_cvt") == std::string::npos, name << " ft " << f << " dest " << dest << ": " << got);
					} else {
						std::snprintf(w, sizeof w, "rc_vu0_cvt(c, %uu, %uu, %uu, %u, %u);", toint, k, dest, f, g);
						CHECK_MSG(got == w, name << ": " << got << ", want " << w);
					}
					++n;
				}
			}
			++n;
		}
	}
	std::printf("  %u statements of the divide unit, the conversions and CLIP checked\n", n);
}

RC_TEST(vu0, misc_helpers)
{
	RcEe c;
	std::memset(&c, 0, sizeof c);
	const std::uint32_t one = 0x3F800000u, two = 0x40000000u, four = 0x40800000u, half = 0x3F000000u;
	const auto div = [&](std::uint32_t kind, std::uint32_t a, std::uint32_t b, std::uint32_t vi16) {
		// a in lane z of VF1 (fsf 2), b in lane y of VF2 (ftf 1); the other lanes poison
		set_vf(c, 1, 0x7F7FFFFFu, 0x7F7FFFFFu, a, 0x7F7FFFFFu);
		set_vf(c, 2, 0x00000001u, b, 0x00000001u, 0x00000001u);
		c.vu0.vi[16] = vi16;
		c.vu0.vi[22] = 0xDEADBEEFu;
		rc_vu0_fdiv(&c, kind, 1, 2, 2, 1);
	};
	// DIV: 1 / 2; the D/I cause pair of an earlier op (0x30) is replaced, the stickies and the
	// ZSUO fields stay.
	div(RC_VU_DIV, one, two, 0xF3Fu);
	CHECK_EQ(c.vu0.vi[22], half);
	CHECK_EQ(c.vu0.vi[16], 0xF0Fu);
	// A zero divisor (exponent field 0, a denormal too): D for x / 0 with the xor sign, I for
	// 0 / 0, never both; a clean divide after them keeps the sticky D and I.
	div(RC_VU_DIV, one, 0x80000000u, 0);
	CHECK_EQ(c.vu0.vi[22], 0xFFFFFFFFu);
	CHECK_EQ(c.vu0.vi[16], 0x820u);
	div(RC_VU_DIV, 0xC0000000u, 0x00000005u, 0x400u);
	CHECK_EQ(c.vu0.vi[22], 0xFFFFFFFFu);
	CHECK_EQ(c.vu0.vi[16], 0xC20u);
	div(RC_VU_DIV, 0x00000003u, 0x80000000u, 0);
	CHECK_EQ(c.vu0.vi[22], 0xFFFFFFFFu);
	CHECK_EQ(c.vu0.vi[16], 0x410u);
	div(RC_VU_DIV, four, two, 0xC30u);
	CHECK_EQ(c.vu0.vi[22], two);
	CHECK_EQ(c.vu0.vi[16], 0xC00u);
	// SQRT: of |ft|, I on the sign bit alone (-4, -0 and a negative denormal), never D.
	div(RC_VU_SQRT, 0, four, 0);
	CHECK_EQ(c.vu0.vi[22], two);
	CHECK_EQ(c.vu0.vi[16], 0u);
	div(RC_VU_SQRT, 0, 0xC0800000u, 0);
	CHECK_EQ(c.vu0.vi[22], two);
	CHECK_EQ(c.vu0.vi[16], 0x410u);
	div(RC_VU_SQRT, 0, 0x80000000u, 0x20u);
	CHECK_EQ(c.vu0.vi[22], 0u);
	CHECK_EQ(c.vu0.vi[16], 0x410u);
	div(RC_VU_SQRT, 0, 0x80000001u, 0);
	CHECK_EQ(c.vu0.vi[22], 0u);
	CHECK_EQ(c.vu0.vi[16], 0x410u);
	// RSQRT: 1 / sqrt(4); ft's sign raises I before the zero test and independently of it, so
	// 1 / sqrt(-0) raises I and D, with fs's sign alone; 0 / sqrt(0) I; -1 / sqrt(0) D, negative;
	// 2 / sqrt(-4) is 1 with I.
	div(RC_VU_RSQRT, one, four, 0);
	CHECK_EQ(c.vu0.vi[22], half);
	CHECK_EQ(c.vu0.vi[16], 0u);
	div(RC_VU_RSQRT, one, 0x80000000u, 0);
	CHECK_EQ(c.vu0.vi[22], 0x7FFFFFFFu);
	CHECK_EQ(c.vu0.vi[16], 0xC30u);
	div(RC_VU_RSQRT, 0, 0, 0);
	CHECK_EQ(c.vu0.vi[22], 0x7FFFFFFFu);
	CHECK_EQ(c.vu0.vi[16], 0x410u);
	div(RC_VU_RSQRT, 0xBF800000u, 0, 0);
	CHECK_EQ(c.vu0.vi[22], 0xFFFFFFFFu);
	CHECK_EQ(c.vu0.vi[16], 0x820u);
	div(RC_VU_RSQRT, two, 0xC0800000u, 0);
	CHECK_EQ(c.vu0.vi[22], one);
	CHECK_EQ(c.vu0.vi[16], 0x410u);
	// The divide unit is COP1's: the same words as DIV.S, SQRT.S and RSQRT.S on a few operands.
	{
		RcEe e;
		std::memset(&e, 0, sizeof e);
		const std::uint32_t xs[] = {0x3F800001u, 0x7F7FFFFFu, 0x00800000u, 0x4049FDB0u, 0x7FFFFFFFu, 0x3EAAAAABu};
		for (std::uint32_t a : xs)
			for (std::uint32_t b : xs) {
				div(RC_VU_DIV, a, b, 0);
				CHECK_EQ(c.vu0.vi[22], rc_div_s(&e, a, b));
				div(RC_VU_SQRT, 0, b, 0);
				CHECK_EQ(c.vu0.vi[22], rc_sqrt_s(&e, b));
				div(RC_VU_RSQRT, a, b, 0);
				CHECK_EQ(c.vu0.vi[22], rc_rsqrt_s(&e, a, b));
			}
	}

	// ITOFk: the chop (2^24 + 1 is 2^24 under any rounding, 2^24 + 3 is 2^24 + 2 here and 2^24 + 4
	// under round-to-nearest; INT32_MAX 0x4EFFFFFF here, 2^31 under round-to-nearest), INT32_MIN,
	// zero; k lowers the exponent field (ITOF15 of 1 is 2^-15).
	set_vf(c, 3, 0x01000001u, 0x01000003u, 0x7FFFFFFFu, 0x80000000u);
	rc_vu0_cvt(&c, 0u, 0u, 15u, 4, 3);
	CHECK(lane_of(c, 4, 0) == 0x4B800000u && lane_of(c, 4, 1) == 0x4B800001u && lane_of(c, 4, 2) == 0x4EFFFFFFu &&
	      lane_of(c, 4, 3) == 0xCF000000u);
	set_vf(c, 3, 1u, 0xFFFFFFFFu, 0u, 0x7FFFFFFFu);
	rc_vu0_cvt(&c, 0u, 15u, 15u, 4, 3);
	CHECK(lane_of(c, 4, 0) == 0x38000000u && lane_of(c, 4, 1) == 0xB8000000u && lane_of(c, 4, 2) == 0u &&
	      lane_of(c, 4, 3) == 0x477FFFFFu);
	set_vf(c, 3, 16u, 0x1000u, 0x8000u, 0xFFFFFFF0u);
	rc_vu0_cvt(&c, 0u, 4u, 9u, 4, 3);    // x and w
	rc_vu0_cvt(&c, 0u, 12u, 4u, 4, 3);   // y
	rc_vu0_cvt(&c, 0u, 15u, 2u, 4, 3);   // z
	CHECK(lane_of(c, 4, 0) == one && lane_of(c, 4, 1) == one && lane_of(c, 4, 2) == one && lane_of(c, 4, 3) == 0xBF800000u);
	// FTOIk: truncation toward zero; saturation by the sign alone at 2^31 (exponent field + k >=
	// 158), exponent field 255 included; a denormal or anything below 1 is 0.
	set_vf(c, 5, 0x3FC00000u, 0xBFC00000u, 0x4F000000u, 0xCF000000u);
	rc_vu0_cvt(&c, 1u, 0u, 15u, 6, 5);
	CHECK(lane_of(c, 6, 0) == 1u && lane_of(c, 6, 1) == 0xFFFFFFFFu && lane_of(c, 6, 2) == 0x7FFFFFFFu &&
	      lane_of(c, 6, 3) == 0x80000000u);
	set_vf(c, 5, 0x4EFFFFFFu, 0x00000001u, 0x7F800000u, 0xFFFFFFFFu);
	rc_vu0_cvt(&c, 1u, 0u, 15u, 6, 5);
	CHECK(lane_of(c, 6, 0) == 0x7FFFFF80u && lane_of(c, 6, 1) == 0u && lane_of(c, 6, 2) == 0x7FFFFFFFu &&
	      lane_of(c, 6, 3) == 0x80000000u);
	set_vf(c, 5, one, 0x4C800000u, 0x4E800000u, 0xCC800000u);  // 1, 2^26, 2^30, -2^26
	rc_vu0_cvt(&c, 1u, 4u, 15u, 6, 5);
	CHECK(lane_of(c, 6, 0) == 16u && lane_of(c, 6, 1) == 0x40000000u && lane_of(c, 6, 2) == 0x7FFFFFFFu &&
	      lane_of(c, 6, 3) == 0xC0000000u);
	set_vf(c, 5, half, 0x47000000u, 0x47800000u, 0xC7800000u);  // 0.5, 2^15, 2^16, -2^16
	rc_vu0_cvt(&c, 1u, 12u, 8u, 6, 5);
	rc_vu0_cvt(&c, 1u, 15u, 7u, 6, 5);
	CHECK(lane_of(c, 6, 0) == 0x800u && lane_of(c, 6, 1) == 0x40000000u && lane_of(c, 6, 2) == 0x7FFFFFFFu &&
	      lane_of(c, 6, 3) == 0x80000000u);
	// In place: ft = fs, lane by lane; unselected lanes keep their words; no flag changes.
	c.vu0.vi[16] = 0x123u;
	c.vu0.vi[17] = 0x456u;
	set_vf(c, 7, 3u, 5u, 7u, 9u);
	rc_vu0_cvt(&c, 0u, 0u, 10u, 7, 7);  // x and z
	CHECK(lane_of(c, 7, 0) == 0x40400000u && lane_of(c, 7, 1) == 5u && lane_of(c, 7, 2) == 0x40E00000u && lane_of(c, 7, 3) == 9u);
	rc_vu0_cvt(&c, 1u, 0u, 10u, 7, 7);
	CHECK(lane_of(c, 7, 0) == 3u && lane_of(c, 7, 2) == 7u);
	CHECK_EQ(c.vu0.vi[16], 0x123u);
	CHECK_EQ(c.vu0.vi[17], 0x456u);

	// CLIP: six bits shifted into the 24-bit history (0x123456 << 6, masked); +x and -y beyond
	// |w| = 1 (w negative: its magnitude), z inside.
	c.vu0.vi[18] = 0x123456u;
	set_vf(c, 8, two, 0xC0000000u, half, 0);
	set_vf(c, 9, 0, 0, 0, 0xBF800000u);
	rc_vclip(&c, 8, 9);
	CHECK_EQ(c.vu0.vi[18], 0x8D1589u);
	// A denormal or zero w bounds by 0x007FFFFF: the smallest normals compare higher, no denormal
	// does; equal is not beyond.
	c.vu0.vi[18] = 0;
	set_vf(c, 8, 0x00800000u, 0x007FFFFFu, 0x80800000u, 0);
	set_vf(c, 9, 0, 0, 0, 0x00000005u);
	rc_vclip(&c, 8, 9);
	CHECK_EQ(c.vu0.vi[18], 0x21u);
	set_vf(c, 9, 0, 0, 0, 0x80000000u);
	rc_vclip(&c, 8, 9);
	CHECK_EQ(c.vu0.vi[18], (0x21u << 6) | 0x21u);
	set_vf(c, 8, one, 0xBF800000u, 0x3F800001u, 0);
	set_vf(c, 9, 0, 0, 0, one);
	c.vu0.vi[18] = 0xFFFFFFu;
	rc_vclip(&c, 8, 9);
	CHECK_EQ(c.vu0.vi[18], 0xFFFFD0u);
}

namespace {

struct FastRng {
	std::uint64_t s;
	std::uint32_t next()
	{
		s ^= s << 13;
		s ^= s >> 7;
		s ^= s << 17;
		return std::uint32_t(s >> 11);
	}
};

// A word for the fast-path comparison: random bits, or a chosen sign, exponent field and
// significand (short ones run into the multiplier array's ULP decrement).
std::uint32_t fast_word(FastRng &r)
{
	static const std::uint32_t exps[] = {0, 1, 2, 3, 63, 64, 100, 126, 127, 128, 150, 190, 191, 192, 253, 254, 255};
	const std::uint32_t pick = r.next();
	std::uint32_t mant = r.next() & 0x007FFFFFu;
	std::uint32_t e;
	if ((pick & 7u) == 0u)
		return r.next();
	switch ((pick >> 3) & 3u) {
	case 0: mant &= 0x007F0000u; break;            // low 16 bits zero
	case 1: mant &= 0x007FFF00u; break;            // a short tail
	case 2: mant = (pick & 0x100u) ? 0u : 0x007FFFFFu; break;
	default: break;
	}
	e = ((pick >> 5) & 1u) ? exps[(pick >> 6) % (sizeof exps / sizeof exps[0])] : 100u + ((pick >> 6) & 63u);
	return ((pick >> 31) << 31) | (e << 23) | mant;
}

bool same_state(const RcEe &a, const RcEe &b)
{
	for (unsigned i = 0; i < 32; ++i)
		if (a.vu0.vf[i].lo != b.vu0.vf[i].lo || a.vu0.vf[i].hi != b.vu0.vf[i].hi)
			return false;
	return a.vu0.acc.lo == b.vu0.acc.lo && a.vu0.acc.hi == b.vu0.acc.hi && a.vu0.vi[16] == b.vu0.vi[16] &&
	       a.vu0.vi[17] == b.vu0.vi[17];
}

}  // namespace

RC_TEST(vu0, fmac_fast)
{
	FastRng r{0x9E3779B97F4A7C15ull};
	static RcEe c, m;
	unsigned long mismatches = 0, fast_taken = 0;
	for (unsigned iter = 0; iter < (1u << 20); ++iter) {
		const std::uint32_t kind = iter % 5u;
		const std::uint32_t bc = (iter / 5u) % 8u;
		const std::uint32_t dest = (iter / 40u) % 16u;
		const std::uint32_t to = (iter & 0x80000u) ? RC_VU_TO_ACC : 1u + (iter >> 7) % 3u;
		std::memset(&c, 0, sizeof c);
		for (unsigned v = 1; v < 4; ++v)
			set_vf(c, v, fast_word(r), fast_word(r), fast_word(r), fast_word(r));
		c.vu0.acc.lo = fast_word(r) | (std::uint64_t(fast_word(r)) << 32);
		c.vu0.acc.hi = fast_word(r) | (std::uint64_t(fast_word(r)) << 32);
		c.vu0.vi[RC_VU0_VI_I] = fast_word(r);
		c.vu0.vi[RC_VU0_VI_Q] = fast_word(r);
		c.vu0.vi[16] = r.next() & 0xFFFu;
		c.vu0.vi[17] = r.next() & 0xFFFFu;
		m = c;
		rc_vu0_fmac(&c, kind, dest, to, 1u + iter % 3u, 1u + (iter >> 3) % 3u, bc);
		rc_vu0_fmac_model(&m, kind, dest, to, 1u + iter % 3u, 1u + (iter >> 3) % 3u, bc);
		if (!same_state(c, m)) {
			if (mismatches++ < 5)
				std::printf("fmac_fast: mismatch at iter %u kind %u bc %u dest %u\n", iter, kind, bc, dest);
		}
	}
	CHECK_EQ(mismatches, 0ul);
	// The fast path is taken for ordinary operands (so the comparison above is not vacuous).
	for (unsigned iter = 0; iter < 1000u; ++iter) {
		std::memset(&c, 0, sizeof c);
		const std::uint32_t w = 0x3F800000u | (r.next() & 0x007FFFFFu);
		set_vf(c, 1, w, w, w, w);
		set_vf(c, 2, 0x3FC00000u, 0x3FC00000u, 0x3FC00000u, 0x3FC00000u);
		const RcEe before = c;
		rc_vu0_fmac_impl(&c, RC_VU_MUL, 15u, 3u, 1u, 2u, RC_VU_BC_NONE, 1);
		RcEe probe = before;
		std::uint32_t a[4], b[4], acc[4];
		for (unsigned l = 0; l < 4; ++l) {
			a[l] = w;
			b[l] = 0x3FC00000u;
			acc[l] = 0u;
		}
		fast_taken += unsigned(rc_vu0_fmac_fast(&probe, RC_VU_MUL, 15u, 3u, a, b, acc));
	}
	CHECK_EQ(fast_taken, 1000ul);
	// The array shortcut: ft's significand with its low 16 bits zero.
	for (unsigned iter = 0; iter < (1u << 20); ++iter) {
		const std::uint32_t a = 0x00800000u | (r.next() & 0x007FFFFFu);
		const std::uint32_t b = 0x00800000u | (r.next() & 0x007F0000u);
		if (rc_fpu_mul_array(a, b) != std::uint64_t(a) * b) {
			CHECK_EQ(rc_fpu_mul_array(a, b), std::uint64_t(a) * b);
			break;
		}
	}
}


// The host FP mode does not reach the EE module's arithmetic (translator 0.4.3: rt_host keeps
// VU0 Tier C's mode, round toward zero with flush to zero, set across EE code between VCALLMS).
// The FMAC (fast path and model), the divide unit, the conversions and
// COP1's add, multiply, divide and square root give the same bits under that mode as under the
// default one, on the operand mix of fmac_fast. Skipped where the mode cannot be set here.
namespace {
#if defined(__aarch64__)
std::uint64_t fpcr_read()
{
	std::uint64_t v;
	__asm__ __volatile__("mrs %0, fpcr" : "=r"(v) : : "memory");
	return v;
}
void fpcr_write(std::uint64_t v) { __asm__ __volatile__("msr fpcr, %0" : : "r"(v) : "memory"); }
std::uint64_t fpcr_tier_c(std::uint64_t v) { return v | (3ull << 22) | (1ull << 24); }
#elif defined(__x86_64__)
std::uint64_t fpcr_read()
{
	std::uint32_t m;
	__asm__ __volatile__("stmxcsr %0" : "=m"(m) : : "memory");
	return m;
}
void fpcr_write(std::uint64_t v)
{
	std::uint32_t m = std::uint32_t(v);
	__asm__ __volatile__("ldmxcsr %0" : : "m"(m) : "memory");
}
std::uint64_t fpcr_tier_c(std::uint64_t v) { return v | (3u << 13) | (1u << 15) | (1u << 6); }
#endif

// One step of every mode-sensitive helper on c (the same operands for both runs).
void fp_mode_step(RcEe &c, unsigned iter)
{
	const std::uint32_t kind = iter % 5u, bc = (iter / 5u) % 8u, dest = (iter / 40u) % 16u;
	rc_vu0_fmac(&c, kind, dest, 1u + (iter >> 7) % 3u, 1u + iter % 3u, 1u + (iter >> 3) % 3u, bc);
	rc_vu0_fdiv(&c, iter % 3u, 1u + iter % 3u, iter % 4u, 1u + (iter >> 2) % 3u, (iter >> 4) % 4u);
	rc_vu0_cvt(&c, iter & 1u, (iter >> 1) % 4u == 0 ? 0u : (iter >> 1) % 4u == 1 ? 4u : (iter >> 1) % 4u == 2 ? 12u : 15u,
	           dest, 4u, 1u + iter % 3u);
	c.fpr[3] = rc_add_s(&c, c.fpr[1], c.fpr[2]);
	c.fpr[4] = rc_mul_s(&c, c.fpr[1], c.fpr[2]);
	c.fpr[5] = rc_div_s(&c, c.fpr[1], c.fpr[2]);
	c.fpr[6] = rc_sqrt_s(&c, c.fpr[2]);
}
}  // namespace

RC_TEST(vu0, fp_mode_independent)
{
#if defined(__aarch64__) || defined(__x86_64__)
	FastRng r{0x243F6A8885A308D3ull};
	static RcEe a, b;
	unsigned long mismatches = 0;
	const std::uint64_t host = fpcr_read();
	for (unsigned iter = 0; iter < (1u << 18); ++iter) {
		std::memset(&a, 0, sizeof a);
		for (unsigned v = 1; v < 4; ++v)
			set_vf(a, v, fast_word(r), fast_word(r), fast_word(r), fast_word(r));
		a.vu0.acc.lo = fast_word(r) | (std::uint64_t(fast_word(r)) << 32);
		a.vu0.acc.hi = fast_word(r) | (std::uint64_t(fast_word(r)) << 32);
		a.vu0.vi[RC_VU0_VI_I] = fast_word(r);
		a.vu0.vi[RC_VU0_VI_Q] = fast_word(r);
		a.fpr[1] = fast_word(r);
		a.fpr[2] = fast_word(r);
		b = a;
		fp_mode_step(a, iter);
		fpcr_write(fpcr_tier_c(host));
		fp_mode_step(b, iter);
		fpcr_write(host);
		if (!same_state(a, b) || std::memcmp(a.fpr, b.fpr, sizeof a.fpr) != 0 || a.fcr31 != b.fcr31) {
			if (mismatches++ < 5)
				std::printf("fp_mode_independent: mismatch at iter %u\n", iter);
		}
	}
	CHECK_EQ(mismatches, 0ul);
	CHECK_EQ(fpcr_read(), host);
	// The mode does take effect here: 1/3 rounds down under it, up under round-to-nearest.
	volatile float one = 1.0f, three = 3.0f;
	volatile float near_q = one / three;  // volatile stores: the divisions stay on their side
	fpcr_write(fpcr_tier_c(host));
	volatile float chop_q = one / three;
	fpcr_write(host);
	const float nq = near_q, cq = chop_q;
	std::uint32_t nb, cb;
	std::memcpy(&nb, &nq, 4);
	std::memcpy(&cb, &cq, 4);
	CHECK_EQ(nb, 0x3EAAAAABu);
	CHECK_EQ(cb, 0x3EAAAAAAu);
#else
	t::skip("no FP mode access on this host");
#endif
}
