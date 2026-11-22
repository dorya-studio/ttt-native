// SPDX-License-Identifier: GPL-3.0-or-later
#include "driver.h"

#include <algorithm>
#include <cstdio>

#include "../analyze/sha256.h"

namespace rc {

bool translate(const ElfImage &elf, const TranslateOptions &opt, TranslateResult &out, std::string &err)
{
	out.elf_sha256 = sha256(elf.file.data(), elf.file.size());

	std::vector<std::uint32_t> ovr = opt.overrides;
	std::sort(ovr.begin(), ovr.end());
	ovr.erase(std::unique(ovr.begin(), ovr.end()), ovr.end());
	std::vector<std::uint32_t> extra = opt.analyze.extra_entries;
	extra.insert(extra.end(), ovr.begin(), ovr.end());  // an override is an entry
	std::sort(extra.begin(), extra.end());
	extra.erase(std::unique(extra.begin(), extra.end()), extra.end());
	std::string config = std::string("rc-codegen ") + kRecompVersion + "\n";
	config += std::string("symbols=") + (opt.analyze.use_symbols ? "1" : "0") + "\n";
	config += std::string("comments=") + (opt.comments ? "1" : "0") + "\nentries=";
	for (std::uint32_t a : extra) {
		char buf[16];
		std::snprintf(buf, sizeof buf, "%08x,", a);
		config += buf;
	}
	config += "\n";
	if (!ovr.empty()) {  // modules without overrides keep the 0.4 key layout
		config += "overrides=";
		for (std::uint32_t a : ovr) {
			char buf[16];
			std::snprintf(buf, sizeof buf, "%08x,", a);
			config += buf;
		}
		config += "\n";
	}
	out.config_sha256 = sha256(config.data(), config.size());

	AnalyzeOptions ao = opt.analyze;
	ao.extra_entries = extra;
	if (!out.prog.analyze(elf, ao, err))
		return false;
	for (std::uint32_t a : ovr) {
		if (!out.prog.is_insn(a) || !out.prog.is_entry(a)) {
			char buf[96];
			std::snprintf(buf, sizeof buf, "--override 0x%08x: not an entry of translated code", a);
			err = buf;
			return false;
		}
	}

	EmitOptions eo;
	eo.elf_sha256 = out.elf_sha256;
	eo.config_sha256 = out.config_sha256;
	eo.comments = opt.comments;
	eo.overrides = ovr;
	out.files = generate_module(out.prog, eo, out.emit);
	return true;
}

std::string stats_line(const TranslateResult &r)
{
	const AnalyzeStats &a = r.prog.stats();
	const EmitStats &e = r.emit;
	char buf[512];
	std::snprintf(buf, sizeof buf,
	              "units=%u entries=%u insns=%u slot_only=%u reserved=%u bad_slots=%u slot_transfers=%u "
	              "outside_targets=%u seeds_rejected=%u unimplemented=%u (fpu=%u mmi=%u vu0=%u) overrides=%u c_bytes=%llu",
	              a.units, a.entries, a.insns, a.slot_only, a.reserved, a.bad_slots, a.slot_transfers,
	              a.outside_targets,
	              a.seeds_rejected, e.unimplemented, e.unimplemented_by_unit[static_cast<int>(Unit::FPU)],
	              e.unimplemented_by_unit[static_cast<int>(Unit::MMI)],
	              e.unimplemented_by_unit[static_cast<int>(Unit::VU0)], e.overrides,
	              static_cast<unsigned long long>(e.c_bytes));
	return buf;
}

}  // namespace rc
