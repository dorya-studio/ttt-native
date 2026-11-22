// SPDX-License-Identifier: GPL-3.0-or-later
//
// Our F0 fixtures, built separately (MIPS cross toolchain) into
// RC_FIXTURES_DIR, through the whole pipeline. Skipped when RC_FIXTURES_DIR is not set.
//   cflow       the control-flow fixture: run with learn-and-rebuild until it exits, then read
//               its result table from guest memory by symbol
//   isa_probe   translates and compiles with no trap at all (COP1, MMI and COP2 native,
//               the VU0 FMAC ops since translator 0.4.1), runs to its Exit and writes all
//               33 rows of its result table, each passing; its MMI and SA rows are also
//               checked by rc_mmi (fixture_isa_probe)
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "support/pipeline.h"
#include "support/test.h"

namespace fs = std::filesystem;

namespace {

std::string fixture(const char *rel)
{
	const std::string dir = RC_FIXTURES_DIR;
	if (dir.empty())
		t::skip("RC_FIXTURES_DIR is not set");
	const std::string path = dir + "/" + rel;
	if (!fs::exists(path))
		t::skip(path + " not found (RC_FIXTURES_DIR: the F0 fixtures, built separately)");
	return path;
}

std::uint32_t le32(const std::uint8_t *p)
{
	return std::uint32_t(p[0]) | (std::uint32_t(p[1]) << 8) | (std::uint32_t(p[2]) << 16) | (std::uint32_t(p[3]) << 24);
}

}  // namespace

RC_TEST(fixtures, cflow)
{
	const std::string elf = fixture("f0/cflow.elf");
	rc::TranslateOptions opt;
	rcpipe::Build b;
	rcpipe::Run r;
	int rounds = 0;
	for (;; ++rounds) {
		REQUIRE(rounds <= 16);
		if (!rcpipe::build_from_file("fixture_cflow", elf, opt, b)) {
			CHECK_MSG(false, b.log);
			return;
		}
		const rc::Symbol *table = b.elf->find_symbol("fx_results");
		REQUIRE(table != nullptr);
		if (!rcpipe::run(b, RcRunConfig{}, r, table->value, 16 + 64 * 64)) {
			CHECK_MSG(false, r.error);
			return;
		}
		if (r.res.reason != RC_RUN_MISS)
			break;
		opt.analyze.extra_entries.push_back(r.res.miss_target);  // learn and rebuild
	}
	std::printf("  cflow: %d learn-and-rebuild rounds; %s\n", rounds, rc::stats_line(*b.tr).c_str());
	CHECK_EQ(r.res.reason, RC_RUN_EXIT);
	const std::uint8_t *t = r.ram.data();
	CHECK_EQ(le32(t + 0), 0x31525846u);  // "FXR1"
	CHECK_EQ(le32(t + 4), 1u);
	const std::uint32_t rows = le32(t + 8), fails = le32(t + 12);
	std::printf("  cflow: %u rows, %u failed, exit code %u\n", rows, fails, r.res.exit_code);
	CHECK_EQ(rows, 28u);
	CHECK_EQ(fails, 0u);
	CHECK_EQ(r.res.exit_code, 0u);
	for (std::uint32_t i = 0; i < rows && i < 64; ++i)
		CHECK_MSG(le32(t + 16 + 64 * i + 8) == 1u, "row " << i << " failed");
}

RC_TEST(fixtures, isa_probe)
{
	const std::string elf = fixture("f0/isa_probe.elf");
	rcpipe::Build b;
	if (!rcpipe::build_from_file("fixture_isa_probe", elf, rc::TranslateOptions{}, b)) {
		CHECK_MSG(false, b.log);
		return;
	}
	const rc::Symbol *table = b.elf->find_symbol("fx_results");
	REQUIRE(table != nullptr);
	rcpipe::Run r;
	REQUIRE(rcpipe::run(b, RcRunConfig{}, r, table->value, 16 + 64 * 64));
	std::printf("  isa_probe: %s\n", rc::stats_line(*b.tr).c_str());
	CHECK_EQ(b.tr->emit.unimplemented, 0u);
	CHECK_EQ(r.res.reason, RC_RUN_EXIT);
	const std::uint8_t *t = r.ram.data();
	CHECK_EQ(le32(t + 0), 0x31525846u);  // "FXR1"
	const std::uint32_t rows = le32(t + 8), fails = le32(t + 12);
	std::printf("  isa_probe: %u rows, %u failed, exit code %u\n", rows, fails, r.res.exit_code);
	CHECK_EQ(rows, 33u);
	CHECK_EQ(fails, 0u);
	CHECK_EQ(r.res.exit_code, 0u);
	for (std::uint32_t i = 0; i < rows && i < 64; ++i)
		CHECK_MSG(le32(t + 16 + 64 * i + 8) == 1u, "row " << i << " failed");
}
