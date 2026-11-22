// SPDX-License-Identifier: GPL-3.0-or-later
//
// Local translation: the player's own disc image in, the game module and the VU AOT
// modules out, on the player's machine. A recipe (games/<id>/module/recipe.txt, our analysis:
// addresses and lists, no game bytes) says which disc it is for (the boot ELF's SHA-256), which
// extra entries and override slots rc-codegen gets, where the VU micro programs lie in the ELF
// (the VIF MPG packets each micro image is built from) and the source identities (MODULE.id)
// the result must have. build_module() reads the ELF from the image (nothing is extracted),
// translates it in process (rc-codegen's and rc-vucodegen's code), compiles the C with clang
// (the release's bundled LLVM, or one on the system), links, and writes PATH.id beside each
// module (tools/module_id.py's identity), so a module built on any machine joins the same
// online profile. Everything it writes is game-derived and stays on the player's machine.
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace rc::build {

struct VuImageRecipe {
	std::string key;
	std::vector<uint32_t> mpg;  // ELF file offsets of VIF MPG codes, applied in order to a zeroed image
	std::vector<uint32_t> pcs;  // start PCs (byte addresses) translated from it
};

struct Recipe {
	std::string dir;  // the recipe's folder (lists are read relative to it)
	std::string name = "ttt";
	std::string serial, version, region;  // the supported disc (SYSTEM.CNF's boot name and VER)
	std::string elf_path;                 // the boot ELF on the disc ("SCPS_560.02;1")
	std::string elf_sha256;               // lower-case hex
	std::vector<uint32_t> entries, overrides;
	std::vector<VuImageRecipe> vu1, vu0;
	bool vu1_legacy_vi_compare = false, vu0_legacy_vi_compare = false;
	std::map<std::string, std::string> expect;  // "module", "vu1", "vu0" -> MODULE.id
};

bool load_recipe(const std::string &dir, Recipe &out, std::string &err);
// The recipe folder of game `id` near the program: recipe/<id> (a release) or games/<id>/module
// (a build tree inside the repository); "" when neither is there.
std::string find_recipe(const std::string &id);

// The disc's serial as SYSTEM.CNF's boot file names it ("SCPS_560.02;1" -> "SCPS-56002").
std::string serial_of(const std::string &boot_path);

// Reads and checks the disc: SYSTEM.CNF, the boot ELF, its SHA-256 against the recipe. err is a
// sentence for the player (wrong disc, other version, modified or unreadable image).
bool read_disc_elf(const std::string &iso, const Recipe &r, std::vector<uint8_t> &elf, std::string &err);

struct Toolchain {
	std::string cc;       // clang (full path)
	bool lld = false;     // link with lld (the bundled LLVM: no Xcode, SDK or MSVC needed)
	std::string arch;     // "aarch64" or "x86_64" (the host's)
	std::string version;  // what the toolchain was found as (for logs)
};
// The compiler: `cc` when given; else the release's bundled LLVM (toolchain/bin beside the
// program or one folder up); else RC_CC; else a system clang (macOS only with the Command Line
// Tools present: /usr/bin/clang would otherwise open Apple's install dialog). false with a
// sentence for the player.
bool find_toolchain(const std::string &cc, Toolchain &out, std::string &err);

struct Options {
	std::string iso;         // the disc image (or elf, for development)
	std::string elf;         // an ELF file instead of the image (the same SHA-256 check)
	std::string recipe_dir;  // games/ttt/module (or the release's data/module)
	std::string out_dir;     // the modules and their .id files go here
	std::string work_dir;    // generated C and objects ("" = out_dir/build-tmp); removed after
	std::string cc;          // see find_toolchain
	int jobs = 0;            // parallel compiles (0: the number of CPUs)
	bool keep_work = false;  // keep work_dir (the generated C) for inspection
	bool check_ids = true;   // fail when an identity differs from the recipe's
	bool fixture_output = false;  // tests only: out_dir may lie under a work tree's build/
	const std::atomic<bool> *cancel = nullptr;
};

struct Result {
	std::string module, vu1, vu0;           // paths
	std::string module_id, vu1_id, vu0_id;  // MODULE.id of each
	std::string helpers_id;                 // helpers_identity() of the headers compiled in (OUT/helpers.id)
	std::string cc;
	unsigned units = 0;                     // C files compiled
	double sec_read = 0, sec_translate = 0, sec_compile = 0, sec_link = 0, sec_total = 0;
};

// progress(fraction 0..1, what is happening): called from the calling thread.
using Progress = std::function<void(double, const std::string &)>;
bool build_module(const Options &o, const Progress &progress, Result &res, std::string &err);

// The module file names for this host ("ttt.dylib", "ttt.dll", "ttt.so"; vu1.*, vu0.*).
std::string module_file_name(const std::string &stem);

// The source identity of compiled C (tools/module_id.py): the first 16 hex digits of SHA-256
// over "NAME SHA256\n" per file, sorted by NAME. files: (name, contents).
std::string source_identity(std::vector<std::pair<std::string, const std::string *>> files);

// The identity of what a module is compiled with besides its own C: the
// translator's headers under inc_dir (rc_abi.h, rc_helpers/, every *.h by its path relative to
// inc_dir) and the module flags (module_flags.txt's module and vu-module lines), as
// source_identity() computes it. build_module writes it to OUT/helpers.id; rt-boot's setup builds
// the modules again when the program's own headers give another (a release with changed helpers).
// "" when inc_dir holds no rc_abi.h.
std::string helpers_identity(const std::string &inc_dir);
// The headers' folder near the program (a release's include/, a build tree's recomp/include); "".
std::string find_headers();

}  // namespace rc::build
