// SPDX-License-Identifier: GPL-3.0-or-later
//
// rc-codegen: translate one EE ELF into a game module's C sources.
// Prints only numbers on success; never prints code, addresses or data.
#include <clocale>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "driver.h"
#include "emit_c.h"
#include "output.h"

// The module flags (recomp/module_flags.txt, read by CMake: rc_module_flag_definitions).
#ifndef RC_MF_MODULE
#error "build rc-codegen with recomp/CMakeLists.txt (the RC_MF_* definitions come from module_flags.txt)"
#endif

namespace {

void usage(std::FILE *f)
{
	std::fputs(
		"usage: rc-codegen --elf FILE --out DIR [options]\n"
		"       rc-codegen --print-cflags x86_64|aarch64|generic\n"
		"       rc-codegen --print-abi-asserts\n"
		"       rc-codegen --print-native-ops\n"
		"  --elf FILE           the EE executable (ELF32 MIPS)\n"
		"  --out DIR            output folder for the generated C (outside every git work tree)\n"
		"  --entry ADDR         an extra entry point (hex); repeatable\n"
		"  --entries-file FILE  extra entry points, one hex address per line (learned misses)\n"
		"  --override ADDR      a function override slot at ADDR (hex; an entry the host may\n"
		"                       replace with native code); repeatable\n"
		"  --overrides-file FILE  override addresses, one hex address per line\n"
		"  --no-symbols         do not seed discovery from function symbols\n"
		"  --no-comments        no disassembly comments in the generated C\n"
		"  --fixture-output     allow DIR under the work tree's build/ or test-out/ (our fixtures;\n"
		"                       the ELF must lie under that build/ or test-out/ too)\n"
		"  --print-cflags ARCH  print the compile flags of a module for x86_64, aarch64 or\n"
		"                       generic (any other target) from recomp/module_flags.txt\n"
		"  --print-abi-asserts  print recomp/include/rc_abi_layout.h: the ABI asserts of rc_module.h\n"
		"                       as a host header\n"
		"  --print-native-ops   print the name of every op the emitter writes natively, one per\n"
		"                       line, in the decoder's order (the coverage gate's list)\n"
		"  --help               this text\n",
		f);
}

// "module" plus "module-<arch>" of module_flags.txt.
bool print_cflags(const std::string &arch)
{
	std::string flags = RC_MF_MODULE;
	const char *extra = nullptr;
	if (arch == "x86_64")
		extra = RC_MF_MODULE_X86_64;
	else if (arch == "aarch64")
		extra = RC_MF_MODULE_AARCH64;
	else if (arch != "generic")
		return false;
	if (extra != nullptr && extra[0] != '\0')
		flags += std::string(" ") + extra;
	std::printf("%s\n", flags.c_str());
	return true;
}

// Every op of the decoder that emitted_natively() accepts, by its name in ARMSX2's tables.
void print_native_ops()
{
	for (std::size_t k = 0; k < rc::kOpCount; ++k)
		if (rc::emitted_natively(static_cast<rc::Op>(k)))
			std::printf("%s\n", rc::name(static_cast<rc::Op>(k)));
}

}  // namespace

int main(int argc, char **argv)
{
	std::setlocale(LC_ALL, "C");
	std::string elf_path, out_dir, err;
	rc::TranslateOptions opt;
	bool fixture_output = false;

	for (int i = 1; i < argc; ++i) {
		const std::string a = argv[i];
		auto value = [&](const char *what) -> std::string {
			if (i + 1 >= argc) {
				std::fprintf(stderr, "rc-codegen: %s needs a value\n", what);
				std::exit(2);
			}
			return argv[++i];
		};
		if (a == "--elf") {
			elf_path = value("--elf");
		} else if (a == "--out") {
			out_dir = value("--out");
		} else if (a == "--entry") {
			std::uint32_t addr;
			const std::string v = value("--entry");
			if (!rc::parse_address(v, addr)) {
				std::fprintf(stderr, "rc-codegen: --entry: not an address: %s\n", v.c_str());
				return 2;
			}
			opt.analyze.extra_entries.push_back(addr);
		} else if (a == "--entries-file") {
			if (!rc::read_entries_file(value("--entries-file"), opt.analyze.extra_entries, err)) {
				std::fprintf(stderr, "rc-codegen: %s\n", err.c_str());
				return 2;
			}
		} else if (a == "--override") {
			std::uint32_t addr;
			const std::string v = value("--override");
			if (!rc::parse_address(v, addr)) {
				std::fprintf(stderr, "rc-codegen: --override: not an address: %s\n", v.c_str());
				return 2;
			}
			opt.overrides.push_back(addr);
		} else if (a == "--overrides-file") {
			if (!rc::read_entries_file(value("--overrides-file"), opt.overrides, err)) {
				std::fprintf(stderr, "rc-codegen: %s\n", err.c_str());
				return 2;
			}
		} else if (a == "--no-symbols") {
			opt.analyze.use_symbols = false;
		} else if (a == "--no-comments") {
			opt.comments = false;
		} else if (a == "--fixture-output") {
			fixture_output = true;
		} else if (a == "--print-cflags") {
			const std::string arch = value("--print-cflags");
			if (!print_cflags(arch)) {
				std::fprintf(stderr, "rc-codegen: --print-cflags: x86_64, aarch64 or generic, not %s\n", arch.c_str());
				return 2;
			}
			return 0;
		} else if (a == "--print-abi-asserts") {
			std::fputs(rc::abi_layout_header().c_str(), stdout);
			return 0;
		} else if (a == "--print-native-ops") {
			print_native_ops();
			return 0;
		} else if (a == "--help" || a == "-h") {
			usage(stdout);
			return 0;
		} else {
			std::fprintf(stderr, "rc-codegen: unknown argument %s\n", a.c_str());
			usage(stderr);
			return 2;
		}
	}
	if (elf_path.empty() || out_dir.empty()) {
		usage(stderr);
		return 2;
	}
	if (!rc::check_paths(elf_path, out_dir, fixture_output, err)) {
		std::fprintf(stderr, "rc-codegen: %s\n", err.c_str());
		return 2;
	}
	rc::ElfImage elf;
	if (!rc::load_elf_file(elf_path, elf, err)) {
		std::fprintf(stderr, "rc-codegen: %s\n", err.c_str());
		return 1;
	}
	rc::TranslateResult r;
	if (!rc::translate(elf, opt, r, err) || !rc::write_files(out_dir, r.files, err)) {
		std::fprintf(stderr, "rc-codegen: %s\n", err.c_str());
		return 1;
	}
	std::printf("rc-codegen %s: %s\n", rc::kRecompVersion, rc::stats_line(r).c_str());
	return 0;
}
