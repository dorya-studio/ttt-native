// SPDX-License-Identifier: GPL-3.0-or-later
//
// rc-build-module: local translation from the command line (modbuild.h). rt-boot's setup
// screen and `rt-boot --setup ISO` run the same code in process.
//
//   rc-build-module --iso IMAGE --out DIR [--recipe DIR] [--cc CLANG] [--jobs N] [--keep-work]
//                   [--work DIR] [--no-id-check] [--elf FILE instead of --iso]
//   rc-build-module --check-disc IMAGE [--recipe DIR]   (only read and check the disc)
#include <clocale>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "modbuild.h"
#include "proc.h"

namespace {

void usage(std::FILE *f) {
	std::fputs(
	    "usage: rc-build-module --iso IMAGE --out DIR [options]\n"
	    "       rc-build-module --check-disc IMAGE [--recipe DIR]\n"
	    "Translates the game on the player's own disc image into the game module and the VU modules\n"
	    "(local translation) and writes them with their source identities (NAME.id) to DIR.\n"
	    "  --iso IMAGE     the disc image (.iso, or a raw .bin)\n"
	    "  --elf FILE      the boot ELF instead of an image (development; the same SHA-256 check)\n"
	    "  --out DIR       where the modules go (outside every git work tree)\n"
	    "  --recipe DIR    the game's recipe folder (default: recipe/ttt or games/ttt/module found\n"
	    "                  beside the program)\n"
	    "  --cc CLANG      the compiler (default: the release's toolchain/bin/clang, else the system's)\n"
	    "  --jobs N        parallel compiles (default: the number of CPUs)\n"
	    "  --work DIR      generated C and objects (default DIR/build-tmp; removed after)\n"
	    "  --keep-work     keep the work folder\n"
	    "  --no-id-check   build even when an identity differs from the recipe's (development)\n",
	    f);
}

}  // namespace

extern "C" const char rc_provenance[];  // "TTT-PROVENANCE <commit> <clean|dirty>" (recomp/cmake/provenance.cmake)

int main(int argc, char **argv) {
	std::setlocale(LC_ALL, "C");
	if (argc == 2 && std::string(argv[1]) == "--version") {
		std::printf("rc-build-module %s\n", rc_provenance + sizeof("TTT-PROVENANCE ") - 1);
		return 0;
	}
	rc::build::Options o;
	std::string check_disc;
	for (int i = 1; i < argc; ++i) {
		const std::string a = argv[i];
		auto value = [&]() -> std::string {
			if (i + 1 >= argc) {
				std::fprintf(stderr, "rc-build-module: %s needs a value\n", a.c_str());
				std::exit(2);
			}
			return argv[++i];
		};
		if (a == "--iso") o.iso = value();
		else if (a == "--elf") o.elf = value();
		else if (a == "--out") o.out_dir = value();
		else if (a == "--recipe") o.recipe_dir = value();
		else if (a == "--cc") o.cc = value();
		else if (a == "--jobs") o.jobs = std::atoi(value().c_str());
		else if (a == "--work") o.work_dir = value();
		else if (a == "--keep-work") o.keep_work = true;
		else if (a == "--no-id-check") o.check_ids = false;
		else if (a == "--check-disc") check_disc = value();
		else if (a == "--help" || a == "-h") {
			usage(stdout);
			return 0;
		} else {
			std::fprintf(stderr, "rc-build-module: unknown argument %s\n", a.c_str());
			usage(stderr);
			return 2;
		}
	}
	if (o.recipe_dir.empty()) o.recipe_dir = rc::build::find_recipe("ttt");
	if (o.recipe_dir.empty()) {
		std::fprintf(stderr, "rc-build-module: no recipe found (--recipe DIR)\n");
		return 2;
	}
	std::string err;
	if (!check_disc.empty()) {
		rc::build::Recipe r;
		std::vector<uint8_t> elf;
		if (!rc::build::load_recipe(o.recipe_dir, r, err) || !rc::build::read_disc_elf(check_disc, r, elf, err)) {
			std::fprintf(stderr, "rc-build-module: %s\n", err.c_str());
			return 1;
		}
		std::printf("disc ok: %s %s\n", r.serial.c_str(), r.version.c_str());
		return 0;
	}
	if ((o.iso.empty() == o.elf.empty()) || o.out_dir.empty()) {
		usage(stderr);
		return 2;
	}
	int last = -1;
	rc::build::Result res;
	const bool ok = rc::build::build_module(
	    o,
	    [&](double f, const std::string &what) {
		    const int pct = int(f * 100);
		    if (pct != last) {
			    last = pct;
			    std::printf("progress %3d%% %s\n", pct, what.c_str());
			    std::fflush(stdout);
		    }
	    },
	    res, err);
	if (!ok) {
		std::fprintf(stderr, "rc-build-module: %s\n", err.c_str());
		return 1;
	}
	std::printf("module %s id %s\nvu1 %s id %s\nvu0 %s id %s\n", res.module.c_str(), res.module_id.c_str(), res.vu1.c_str(),
	            res.vu1_id.c_str(), res.vu0.c_str(), res.vu0_id.c_str());
	std::printf("timing read %.2f s translate %.2f s compile %.2f s (%u files) link %.2f s total %.2f s (%s)\n", res.sec_read,
	            res.sec_translate, res.sec_compile, res.units, res.sec_link, res.sec_total, res.cc.c_str());
	return 0;
}
