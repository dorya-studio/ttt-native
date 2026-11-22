// SPDX-License-Identifier: GPL-3.0-or-later
//
// rc-vucodegen [--vu0] [--gpu] [--legacy-vi-compare] MANIFEST OUT
//   MANIFEST: one line per micro memory image, "IMAGE PC [PC...]": IMAGE a 16 KiB file of VU1
//   micro memory (rt-boot --vu1-dump writes them with the manifest), or with --vu0 a 4 KiB file
//   of VU0 micro memory (rt-boot --vu0-dump; the module exports rc_vu0_table), each PC a byte address
//   (hex with 0x, or decimal) at which a program started. Relative IMAGE paths are read from
//   the manifest's folder. OUT.c is the module's C (game-derived: keep it on the player's
//   machine, outside every git work tree). Prints a numbers-only summary. --gpu (N12b) writes the
//   GPU form instead (include/rc_vu1_gpu.h); with --vu0 (N12b-2) for
//   VU0 micro mode, with the dispatcher rc_vu0_gpu_call. --legacy-vi-compare: the pre-N12b spelling
//   of a conditional branch's VI operands (vucodegen.h GenStyle; the same code, other text).
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "vucodegen.h"

int main(int argc, char **argv) {
	int unit = 1;
	bool gpu = false;
	rc::vu1::GenStyle style;
	while (argc >= 2 && (std::string(argv[1]) == "--vu0" || std::string(argv[1]) == "--gpu" ||
	                     std::string(argv[1]) == "--legacy-vi-compare")) {
		if (std::string(argv[1]) == "--vu0") unit = 0;
		else if (std::string(argv[1]) == "--gpu") gpu = true;
		else style.legacy_vi_compare = true;
		++argv;
		--argc;
	}
	if (argc != 3) {
		std::fprintf(stderr, "usage: rc-vucodegen [--vu0] [--gpu] [--legacy-vi-compare] MANIFEST OUT\n");
		return 2;
	}
	const uint32_t size = unit == 0 ? 0x1000u : 0x4000u;
	const std::string man = argv[1];
	// The manifest's folder (either separator on Windows).
	const std::filesystem::path dir = std::filesystem::path(man).has_parent_path() ? std::filesystem::path(man).parent_path()
	                                                                                 : std::filesystem::path(".");
	std::ifstream in(man);
	if (!in) {
		std::fprintf(stderr, "rc-vucodegen: cannot read %s\n", man.c_str());
		return 1;
	}
	std::vector<rc::vu1::GenFunction> fns;
	std::string line;
	unsigned images = 0, failed = 0, pairs = 0, merges = 0, dead = 0;
	while (std::getline(in, line)) {
		if (line.empty() || line[0] == '#') continue;
		std::istringstream ls(line);
		std::string img;
		ls >> img;
		const std::string path = std::filesystem::path(img).is_absolute() ? img : (dir / img).string();
		std::ifstream f(path, std::ios::binary);
		std::vector<uint8_t> micro(0x4000, 0);  // VU0: the 4 KiB image, the rest unused (pcs < 4 KiB)
		if (!f.read(reinterpret_cast<char *>(micro.data()), size)) {
			std::fprintf(stderr, "rc-vucodegen: %s: want %u bytes\n", path.c_str(), size);
			return 1;
		}
		++images;
		std::string pc;
		while (ls >> pc) {
			rc::vu1::GenFunction g = rc::vu1::gen_function(micro.data(), uint32_t(std::strtoul(pc.c_str(), nullptr, 0)), unit, gpu, style);
			if (!g.ok) {
				++failed;
				std::fprintf(stderr, "rc-vucodegen: entry %s not translated: %s\n", pc.c_str(), g.reason.c_str());
			}
			pairs += g.pairs;
			merges += g.generic_merges;
			dead += g.dead_flag_records;
			fns.push_back(std::move(g));
		}
	}
	std::ofstream out(argv[2], std::ios::binary);  // LF on every system: the same bytes as on macOS and Linux
	out << (gpu ? rc::vu1::gen_gpu_module(fns, unit) : rc::vu1::gen_module(fns, unit));
	if (!out) {
		std::fprintf(stderr, "rc-vucodegen: cannot write %s\n", argv[2]);
		return 1;
	}
	std::printf("rc-vucodegen: unit %d images %u entries %zu failed %u pairs %u generic_merges %u dead_flag_records %u\n", unit, images,
	            fns.size(), failed, pairs, merges, dead);
	return 0;
}
