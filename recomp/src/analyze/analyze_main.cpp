// SPDX-License-Identifier: GPL-3.0-or-later
//
// rc-analyze (N4, first slice): ELF loader, entry discovery L0-L2 and the facts writer.
//
//   rc-analyze ELF [--facts FILE] [--level 1|2] [--no-symbols] [--entry ADDR]...
//              [--entries-file FILE] [--print-starts] [--fixture-output]
//
// Prints a numbers-only report (coverage per level, counts) on standard output. --facts writes
// the canonical facts file; as for rc-codegen, its folder must lie outside
// every git work tree, or with --fixture-output under the work tree's build/ or test-out/ for
// an input that lies there too (our fixtures and test programs). --print-starts lists the
// function starts one per line ("0x%08x"), the form rc-codegen's --entries-file reads; like the
// facts, it is game-derived for a game's ELF and stays on that machine.
#include <clocale>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>

#include "analyze/discover.h"
#include "analyze/elf.h"
#include "analyze/facts_writer.h"
#include "codegen/output.h"

namespace {

int usage()
{
	std::fprintf(stderr,
	             "usage: rc-analyze ELF [--facts FILE] [--level 1|2] [--no-symbols] [--entry ADDR]...\n"
	             "                  [--entries-file FILE] [--print-starts] [--fixture-output]\n");
	return 2;
}

}  // namespace

int main(int argc, char **argv)
{
	std::setlocale(LC_ALL, "C");
	std::string elf_path, facts_path;
	rc::DiscoverOptions opt;
	bool print_starts = false, fixture_output = false;
	for (int i = 1; i < argc; ++i) {
		const std::string a = argv[i];
		auto next = [&](std::string &out) {
			if (i + 1 >= argc)
				return false;
			out = argv[++i];
			return true;
		};
		std::string v;
		if (a == "--facts") {
			if (!next(facts_path))
				return usage();
		} else if (a == "--level") {
			if (!next(v) || (v != "1" && v != "2"))
				return usage();
			opt.level = v[0] - '0';
		} else if (a == "--no-symbols") {
			opt.use_symbols = false;
		} else if (a == "--entry") {
			std::uint32_t e = 0;
			if (!next(v) || !rc::parse_address(v, e))
				return usage();
			opt.extra_entries.push_back(e);
		} else if (a == "--entries-file") {
			std::string err;
			if (!next(v) || !rc::read_entries_file(v, opt.extra_entries, err)) {
				std::fprintf(stderr, "rc-analyze: %s\n", err.c_str());
				return 2;
			}
		} else if (a == "--print-starts") {
			print_starts = true;
		} else if (a == "--fixture-output") {
			fixture_output = true;
		} else if (!a.empty() && a[0] != '-' && elf_path.empty()) {
			elf_path = a;
		} else {
			return usage();
		}
	}
	if (elf_path.empty())
		return usage();

	std::string err;
	rc::ElfImage elf;
	if (!rc::load_elf_file(elf_path, elf, err)) {
		std::fprintf(stderr, "rc-analyze: %s\n", err.c_str());
		return 2;
	}
	rc::Discovery d;
	if (!d.run(elf, opt, err)) {
		std::fprintf(stderr, "rc-analyze: %s\n", err.c_str());
		return 2;
	}

	static const char *const kLevelNames[] = {"entry", "symbols", "heuristic"};
	std::printf("rc-analyze %s\n", rc::kAnalyzeVersion);
	for (std::size_t k = 0; k < d.levels().size(); ++k) {
		const rc::LevelCoverage &c = d.levels()[k];
		std::printf("level %-9s seeds %u functions %u covered %u of %u bytes coverage %.4f nonzero %.4f\n",
		            kLevelNames[k], c.seeds, c.functions, c.covered_bytes, c.text_bytes, c.coverage(),
		            c.coverage_nonzero());
	}
	const rc::HeuristicStats &h = d.heuristics();
	std::printf("heuristic rounds %u candidates %u rejected %u pointer %u data_word %u prologue %u\n", h.rounds,
	            h.candidates, h.rejected, h.accepted_pointer, h.accepted_data_word, h.accepted_prologue);
	std::printf("unresolved jr %u jalr %u invalid %u syscall_numbers %zu\n", d.unresolved_jr(),
	            d.unresolved_jalr(), d.invalid_hits(), d.syscalls().size());
	std::size_t jt_entries = 0;
	for (const rc::JumpTable &j : d.jump_tables())
		jt_entries += j.count;
	std::printf("jump_tables %zu entries %zu internal_entries %zu\n", d.jump_tables().size(), jt_entries,
	            d.internal_entries().size());
	if (print_starts)
		for (const rc::Function &f : d.functions())
			std::printf("0x%08x\n", f.address);

	if (!facts_path.empty()) {
		std::filesystem::path p(facts_path);
		std::string dir = p.has_parent_path() ? p.parent_path().string() : std::string(".");
		const bool ok = fixture_output ? rc::check_paths(elf_path, dir, true, err) : rc::check_output_dir(dir, false, err);
		if (!ok) {
			std::fprintf(stderr, "rc-analyze: %s\n", err.c_str());
			return 3;
		}
		std::error_code ec;
		std::filesystem::create_directories(dir, ec);
		std::ofstream f(facts_path, std::ios::binary | std::ios::trunc);
		const std::string text = rc::facts_text(elf, d);
		f.write(text.data(), static_cast<std::streamsize>(text.size()));
		if (!f) {
			std::fprintf(stderr, "rc-analyze: cannot write %s\n", facts_path.c_str());
			return 3;
		}
	}
	return 0;
}
