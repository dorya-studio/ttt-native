// SPDX-License-Identifier: GPL-3.0-or-later
//
// rc_tests vu0_vectors (CTest rc_vu0_vectors): the VU0 rows of ARMSX2's first-party console
// capture autocases_fpuovf.h (lines 151-158: 2 VADD, 5 VMUL, 1 VSUB with every lane's result,
// MAC, STATUS and CLIP; already fetched and reviewed for COP1), read through RC_ARMSX2_DIR
// as the file stands (with tests/fpu/shim for its one engine header), run two ways:
//   - through rc_helpers/vu0.h's rc_vu0_fmac directly, from STATUS 0;
//   - through generated code: one program of ours that runs every row (LQC2 the operands, CTC2
//     $zero to STATUS for a clean sticky field, the op with dest xyzw, SQC2 the result and
//     CFC2 of MAC, STATUS and CLIP), translated, compiled and run in the tiny runner.
// The capture's zero STATUS rows (lines 153, 157) show that it started each row with STATUS
// cleared. Each row's line is checked to hold its description. Skipped without RC_ARMSX2_DIR.
//
// rc_tests vu0_vectors conversions: fixed vectors for ITOF0/4/12/15 and FTOI0/4/12/15,
// through rc_vu0_cvt and through generated code, needing no input: ITOF chops as ARMSX2 under
// the EE FPCR (2^24 + 1 is 2^24 under any rounding; 2^24 + 3, -(2^24 + 3), 2^25 + 3, INT32_MAX
// and -INT32_MAX are where the chop and round-to-nearest part, which the test shows on the host);
// FTOI truncates and saturates by the sign at 2^31 for each k. No console row decides ITOF of
// |x| >= 2^24 (the capture list).
#include <cfenv>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#include "rc_helpers/vu0.h"
#include "support/mips_asm.h"
#include "support/pipeline.h"
#include "support/test.h"

#if defined(RC_VU0_HAVE_FPUOVF) && RC_VU0_HAVE_FPUOVF
#include "autocases_fpuovf.h"  // ARMSX2's console capture, from RC_ARMSX2_DIR
#endif

namespace {

#if defined(RC_VU0_HAVE_FPUOVF) && RC_VU0_HAVE_FPUOVF
constexpr int kFirstLine = 151;  // kVuCases[0]

std::uint32_t kind_of(int op)
{
	switch (op) {
	case console_fpuovf::VO_VADD: return RC_VU_ADD;
	case console_fpuovf::VO_VSUB: return RC_VU_SUB;
	default: return RC_VU_MUL;
	}
}

std::uint32_t le32(const std::vector<std::uint8_t> &b, std::size_t at)
{
	return std::uint32_t(b[at]) | (std::uint32_t(b[at + 1]) << 8) | (std::uint32_t(b[at + 2]) << 16) | (std::uint32_t(b[at + 3]) << 24);
}
#endif

}  // namespace

RC_TEST(vu0_vectors, autocases_fpuovf)
{
#if !(defined(RC_VU0_HAVE_FPUOVF) && RC_VU0_HAVE_FPUOVF)
	t::skip("RC_ARMSX2_DIR is not set (autocases_fpuovf.h)");
#else
	using namespace console_fpuovf;
	using namespace mipsasm;
	REQUIRE(kVuCaseCount == 8);
	// The citation: line 151 + i holds row i's description.
	std::ifstream f(std::string(RC_ARMSX2_DIR) + "/tests/ctest/core/recompilers/autocases_fpuovf.h");
	std::vector<std::string> lines;
	for (std::string l; std::getline(f, l);)
		lines.push_back(l);
	int cited = 0;
	for (int i = 0; i < kVuCaseCount; ++i)
		cited += kFirstLine + i <= static_cast<int>(lines.size()) && lines[kFirstLine + i - 1].find(kVuCases[i].what) != std::string::npos;
	CHECK_EQ(cited, kVuCaseCount);

	// 1. The helper.
	int helper_pass = 0;
	for (int i = 0; i < kVuCaseCount; ++i) {
		const VuOvfCase &v = kVuCases[i];
		RcEe c{};
		for (unsigned l = 0; l < 4; ++l) {
			rc_vu_set_lane(&c.vu0.vf[1], l, v.fs[l]);
			rc_vu_set_lane(&c.vu0.vf[2], l, v.ft[l]);
		}
		rc_vu0_fmac(&c, kind_of(v.op), 15u, 3, 1, 2, RC_VU_BC_NONE);
		bool ok = c.vu0.vi[17] == v.mac && c.vu0.vi[16] == v.status && c.vu0.vi[18] == v.clip;
		for (unsigned l = 0; l < 4; ++l)
			ok = ok && rc_vu_lane(&c.vu0.vf[3], l) == v.result[l];
		CHECK_MSG(ok, "helper, autocases_fpuovf.h:" << kFirstLine + i << " (" << v.what << "): mac " << t::hex(c.vu0.vi[17])
		                                            << " status " << t::hex(c.vu0.vi[16]));
		helper_pass += ok;
	}

	// 2. Generated code: the operands at kData + 32 * i, the results at kOut + 32 * i (x, y, z, w,
	// MAC, STATUS, CLIP).
	constexpr std::uint32_t kText = 0x00100000u, kData = 0x00200000u, kOut = 0x00201000u;
	std::vector<std::uint32_t> data;
	for (int i = 0; i < kVuCaseCount; ++i) {
		for (unsigned l = 0; l < 4; ++l)
			data.push_back(kVuCases[i].fs[l]);
		for (unsigned l = 0; l < 4; ++l)
			data.push_back(kVuCases[i].ft[l]);
	}
	Asm a(kText);
	a.li(a0, kData);
	a.li(a1, kOut);
	for (int i = 0; i < kVuCaseCount; ++i) {
		const Asm::Fam fam = kVuCases[i].op == VO_VADD ? Asm::kFAdd : kVuCases[i].op == VO_VSUB ? Asm::kFSub : Asm::kFMul;
		a.lqc2(1, 32 * i, a0);
		a.lqc2(2, 32 * i + 16, a0);
		a.ctc2(zero, 16);  // STATUS's sticky field cleared
		a.vfm(fam, Asm::kXYZW, 3, 1, 2);
		a.sqc2(3, 32 * i, a1);
		a.cfc2(t0, 17);
		a.sw(t0, 32 * i + 16, a1);
		a.cfc2(t0, 16);
		a.sw(t0, 32 * i + 20, a1);
		a.cfc2(t0, 18);
		a.sw(t0, 32 * i + 24, a1);
	}
	a.jr(ra);
	a.nop();
	const std::vector<ElfSeg> segs{ElfSeg{kText, to_bytes(a.finish()), 0, 5}, ElfSeg{kData, to_bytes(data), 0x2000, 6}};
	rcpipe::Build b;
	REQUIRE(rcpipe::build("vu0_vectors", make_elf(kText, segs), rc::TranslateOptions{}, b));
	CHECK_EQ(b.tr->emit.unimplemented, 0u);
	rcpipe::Run r;
	REQUIRE(rcpipe::run(b, RcRunConfig{}, r, kOut, 32 * kVuCaseCount));
	CHECK_EQ(r.res.reason, RC_RUN_RETURN);
	int code_pass = 0;
	for (int i = 0; i < kVuCaseCount; ++i) {
		const VuOvfCase &v = kVuCases[i];
		const std::size_t at = 32u * static_cast<std::size_t>(i);
		bool ok = le32(r.ram, at + 16) == v.mac && le32(r.ram, at + 20) == v.status && le32(r.ram, at + 24) == v.clip;
		for (unsigned l = 0; l < 4; ++l)
			ok = ok && le32(r.ram, at + 4 * l) == v.result[l];
		CHECK_MSG(ok, "generated code, autocases_fpuovf.h:" << kFirstLine + i << " (" << v.what << "): mac "
		                                                    << t::hex(le32(r.ram, at + 16)) << " status "
		                                                    << t::hex(le32(r.ram, at + 20)));
		code_pass += ok;
	}
	std::printf("  autocases_fpuovf.h:151-158: %d of %d VU0 rows pass through the helper, %d of %d through generated code (%d citations verified)\n",
	            helper_pass, kVuCaseCount, code_pass, kVuCaseCount, cited);
#endif
}

namespace {

struct CvtRow {
	unsigned toint, k;
	std::uint32_t in[4], want[4];
};

// Worked by hand: ITOFk is the chop of (float)(s32) with the exponent field lowered by k; FTOIk
// saturates where the exponent field + k >= 158 and truncates the word scaled by 2^k otherwise.
const CvtRow kCvtRows[] = {
	{0, 0, {0x01000001u, 0x01000003u, 0xFEFFFFFDu, 0x02000003u}, {0x4B800000u, 0x4B800001u, 0xCB800001u, 0x4C000000u}},
	{0, 0, {0x7FFFFFFFu, 0x80000000u, 0x00FFFFFFu, 0u}, {0x4EFFFFFFu, 0xCF000000u, 0x4B7FFFFFu, 0u}},
	{0, 4, {0x01000003u, 16u, 0xFFFFFFF0u, 1u}, {0x49800001u, 0x3F800000u, 0xBF800000u, 0x3D800000u}},
	{0, 12, {0x7FFFFFFFu, 0x1000u, 0x01000003u, 0xFFFFF000u}, {0x48FFFFFFu, 0x3F800000u, 0x45800001u, 0xBF800000u}},
	{0, 15, {1u, 0u, 0x80000001u, 0x8000u}, {0x38000000u, 0u, 0xC77FFFFFu, 0x3F800000u}},
	{1, 0, {0x4EFFFFFFu, 0x4F000000u, 0xCF000000u, 0x7F800001u}, {0x7FFFFF80u, 0x7FFFFFFFu, 0x80000000u, 0x7FFFFFFFu}},
	{1, 0, {0xFFFFFFFFu, 0x3F7FFFFFu, 0x80000001u, 0xBFFFFFFFu}, {0x80000000u, 0u, 0u, 0xFFFFFFFFu}},
	{1, 4, {0x4E7FFFFFu, 0x4D7FFFFFu, 0x4CFFFFFFu, 0x3D800000u}, {0x7FFFFFFFu, 0x7FFFFFFFu, 0x7FFFFF80u, 1u}},
	{1, 12, {0x467FFFFFu, 0x3F000000u, 0xC67FFFFFu, 0x4E000000u}, {0x03FFFFFCu, 0x800u, 0xFC000004u, 0x7FFFFFFFu}},
	{1, 15, {0x46FFFFFFu, 0x47000000u, 0x47800000u, 0x38000000u}, {0x3FFFFFC0u, 0x40000000u, 0x7FFFFFFFu, 1u}},
};

std::uint32_t rd32(const std::vector<std::uint8_t> &b, std::size_t at)
{
	return std::uint32_t(b[at]) | (std::uint32_t(b[at + 1]) << 8) | (std::uint32_t(b[at + 2]) << 16) | (std::uint32_t(b[at + 3]) << 24);
}

// (float)(s32) w * 2^-k in the host's floating point under its current rounding mode.
std::uint32_t host_itof(std::uint32_t w, unsigned k)
{
	volatile float f = static_cast<float>(static_cast<std::int32_t>(w));
	f = f / static_cast<float>(1u << k);
	std::uint32_t u;
	std::memcpy(&u, const_cast<const float *>(&f), sizeof u);
	return u;
}

}  // namespace

RC_TEST(vu0_vectors, conversions)
{
	using namespace mipsasm;
	const int n = static_cast<int>(sizeof kCvtRows / sizeof kCvtRows[0]);
	// 1. The helper; 2. generated code: the operands at kData + 16 * i, the results at kOut + 16 * i.
	int helper_pass = 0, nearest_differs = 0, itof_lanes = 0;
	for (const CvtRow &v : kCvtRows) {
		RcEe c{};
		for (unsigned l = 0; l < 4; ++l)
			rc_vu_set_lane(&c.vu0.vf[1], l, v.in[l]);
		rc_vu0_cvt(&c, v.toint, v.k, 15u, 2, 1);
		bool ok = true;
		for (unsigned l = 0; l < 4; ++l) {
			ok = ok && rc_vu_lane(&c.vu0.vf[2], l) == v.want[l];
			if (!v.toint) {
				++itof_lanes;
				nearest_differs += host_itof(v.in[l], v.k) != v.want[l];  // the default rounding mode
			}
		}
		CHECK_MSG(ok, "helper, " << (v.toint ? "FTOI" : "ITOF") << v.k << " of " << t::hex(v.in[0]) << "...: "
		                         << t::hex(rc_vu_lane(&c.vu0.vf[2], 0)) << " " << t::hex(rc_vu_lane(&c.vu0.vf[2], 1)) << " "
		                         << t::hex(rc_vu_lane(&c.vu0.vf[2], 2)) << " " << t::hex(rc_vu_lane(&c.vu0.vf[2], 3)));
		helper_pass += ok;
	}
	// The vectors tell the chop from round-to-nearest (the host's default) on 8 lanes: 2^24 + 3
	// three times (k = 0, 4, 12), -(2^24 + 3), 2^25 + 3, INT32_MAX twice, -INT32_MAX; 2^24 + 1
	// rounds to 2^24 either way.
	CHECK_EQ(std::fegetround(), FE_TONEAREST);
	CHECK_EQ(nearest_differs, 8);

	constexpr std::uint32_t kText = 0x00100000u, kData = 0x00200000u, kOut = 0x00201000u;
	std::vector<std::uint32_t> data;
	for (const CvtRow &v : kCvtRows)
		for (unsigned l = 0; l < 4; ++l)
			data.push_back(v.in[l]);
	Asm a(kText);
	a.li(a0, kData);
	a.li(a1, kOut);
	for (int i = 0; i < n; ++i) {
		const CvtRow &v = kCvtRows[i];
		a.lqc2(1, 16 * i, a0);
		if (v.toint)
			a.vftoi(v.k, Asm::kXYZW, 2, 1);
		else
			a.vitof(v.k, Asm::kXYZW, 2, 1);
		a.sqc2(2, 16 * i, a1);
	}
	a.jr(ra);
	a.nop();
	const std::vector<ElfSeg> segs{ElfSeg{kText, to_bytes(a.finish()), 0, 5}, ElfSeg{kData, to_bytes(data), 0x2000, 6}};
	rcpipe::Build b;
	REQUIRE(rcpipe::build("vu0_conversions", make_elf(kText, segs), rc::TranslateOptions{}, b));
	CHECK_EQ(b.tr->emit.unimplemented, 0u);
	rcpipe::Run r;
	REQUIRE(rcpipe::run(b, RcRunConfig{}, r, kOut, 16u * static_cast<std::uint32_t>(n)));
	CHECK_EQ(r.res.reason, RC_RUN_RETURN);
	int code_pass = 0;
	for (int i = 0; i < n; ++i) {
		bool ok = true;
		for (unsigned l = 0; l < 4; ++l)
			ok = ok && rd32(r.ram, 16u * static_cast<std::size_t>(i) + 4u * l) == kCvtRows[i].want[l];
		CHECK_MSG(ok, "generated code, row " << i << ": " << t::hex(rd32(r.ram, 16u * static_cast<std::size_t>(i))));
		code_pass += ok;
	}
	std::printf("  conversions: %d of %d fixed vectors (4 lanes each) pass through the helper, %d of %d through generated code; "
	            "%d of %d ITOF lanes differ under round-to-nearest\n",
	            helper_pass, n, code_pass, n, nearest_differs, itof_lanes);
}
