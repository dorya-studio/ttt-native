// SPDX-License-Identifier: GPL-3.0-or-later
#include "modbuild.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <sstream>
#include <thread>

#include "../analyze/elf.h"
#include "../analyze/sha256.h"
#include "../codegen/driver.h"
#include "../codegen/output.h"
#include "../vucodegen/vucodegen.h"
#include "iso9660.h"
#include "proc.h"

#ifndef RC_MF_MODULE
#error "build with recomp/CMakeLists.txt or runtime/host/tools (the RC_MF_* definitions come from module_flags.txt)"
#endif

namespace rc::build {

namespace fs = std::filesystem;

namespace {

double now_s() {
	return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::vector<std::string> split_flags(const std::string &s) {
	std::vector<std::string> v;
	std::istringstream in(s);
	std::string w;
	while (in >> w) v.push_back(w);
	return v;
}

bool parse_u32(const std::string &s, uint32_t &v) {
	if (s.empty()) return false;
	char *end = nullptr;
	const unsigned long x = std::strtoul(s.c_str(), &end, 0);
	if (!end || *end || x > 0xffffffffu) return false;
	v = uint32_t(x);
	return true;
}

bool read_text(const std::string &path, std::string &out) {
	std::vector<uint8_t> b;
	if (!read_whole(path, b)) return false;
	out.assign(b.begin(), b.end());
	return true;
}

bool read_list(const std::string &path, std::vector<uint32_t> &out, std::string &err) {
	std::string t;
	if (!read_text(path, t)) {
		err = "cannot read " + path;
		return false;
	}
	std::istringstream in(t);
	std::string line;
	unsigned n = 0;
	while (std::getline(in, line)) {
		++n;
		const size_t h = line.find('#');
		if (h != std::string::npos) line.resize(h);
		std::istringstream ls(line);
		std::string w;
		if (!(ls >> w)) continue;
		uint32_t v;
		if (!parse_u32(w.rfind("0x", 0) == 0 || w.rfind("0X", 0) == 0 ? w : "0x" + w, v)) {
			err = path + ":" + std::to_string(n) + ": not an address: " + w;
			return false;
		}
		out.push_back(v);
	}
	return true;
}

std::string lower(std::string s) {
	for (char &c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
	return s;
}

// The micro image a recipe names: a zeroed image (16 KiB VU1, 4 KiB VU0) with each MPG packet's
// payload copied to its address, in order, as the game's uploads leave it.
bool build_micro(const std::vector<uint8_t> &elf, const VuImageRecipe &img, uint32_t size, std::vector<uint8_t> &out,
                 std::string &err) {
	out.assign(size, 0);
	for (uint32_t off : img.mpg) {
		if (off + 4 > elf.size()) {
			err = "VU image " + img.key + ": offset beyond the ELF";
			return false;
		}
		const uint32_t w = uint32_t(elf[off]) | uint32_t(elf[off + 1]) << 8 | uint32_t(elf[off + 2]) << 16 |
		                   uint32_t(elf[off + 3]) << 24;
		if (((w >> 24) & 0x7fu) != 0x4au) {
			err = "VU image " + img.key + ": no MPG code at the recipe's offset";
			return false;
		}
		const uint32_t num = ((w >> 16) & 0xffu) ? ((w >> 16) & 0xffu) : 256u;
		const uint32_t addr = (w & 0xffffu) * 8u, bytes = num * 8u;
		if (addr + bytes > size || off + 4 + bytes > elf.size()) {
			err = "VU image " + img.key + ": an MPG packet does not fit";
			return false;
		}
		std::memcpy(out.data() + addr, elf.data() + off + 4, bytes);
	}
	return true;
}

std::string vu_module_c(const std::vector<uint8_t> &elf, const std::vector<VuImageRecipe> &imgs, int unit, bool legacy,
                        std::string &err) {
	std::vector<rc::vu1::GenFunction> fns;
	rc::vu1::GenStyle style;
	style.legacy_vi_compare = legacy;
	for (const VuImageRecipe &img : imgs) {
		std::vector<uint8_t> micro;
		if (!build_micro(elf, img, unit == 0 ? 0x1000u : 0x4000u, micro, err)) return std::string();
		micro.resize(0x4000, 0);  // gen_function reads a 16 KiB buffer for either unit
		for (uint32_t pc : img.pcs) {
			rc::vu1::GenFunction g = rc::vu1::gen_function(micro.data(), pc, unit, false, style);
			if (!g.ok) {
				err = "VU" + std::to_string(unit) + " program not translated: " + g.reason;
				return std::string();
			}
			fns.push_back(std::move(g));
		}
	}
	return rc::vu1::gen_module(fns, unit);
}

std::string exe_dir() {
	const std::string s = self_path();
	return s.empty() ? std::string() : utf8_path(fs_path(s).parent_path());
}

bool is_file(const fs::path &p) {
	std::error_code ec;
	return fs::is_regular_file(p, ec);
}

// The first of `rel` that exists under the program's folder or one of its parents (up to 5).
std::string find_near_program(const std::vector<std::string> &rel) {
	const std::string d = exe_dir();
	if (d.empty()) return std::string();
	fs::path p = fs_path(d);
	for (int up = 0; up <= 5; ++up) {
		for (const std::string &r : rel)
			if (is_file(p / fs_path(r))) return utf8_path((p / fs_path(r)).make_preferred());
		if (!p.has_parent_path() || p.parent_path() == p) break;
		p = p.parent_path();
	}
	return std::string();
}

#ifdef _WIN32
constexpr const char *kExe = ".exe";
#else
constexpr const char *kExe = "";
#endif

}  // namespace

std::string module_file_name(const std::string &stem) {
#if defined(_WIN32)
	return stem + ".dll";
#elif defined(__APPLE__)
	return stem + ".dylib";
#else
	return stem + ".so";
#endif
}

std::string serial_of(const std::string &boot_path) {
	std::string s = boot_path;
	const size_t semi = s.find(';');
	if (semi != std::string::npos) s.resize(semi);
	const size_t slash = s.find_last_of("\\/");
	if (slash != std::string::npos) s = s.substr(slash + 1);
	std::string out;
	for (char c : s) {
		if (c == '_') out += '-';
		else if (c != '.') out += char(std::toupper(static_cast<unsigned char>(c)));
	}
	return out;
}

std::string source_identity(std::vector<std::pair<std::string, const std::string *>> files) {
	std::sort(files.begin(), files.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
	std::string lines;
	for (const auto &[name, text] : files) {
		const auto h = rc::sha256(text->data(), text->size());
		lines += name + " " + rc::hex(h.data(), h.size()) + "\n";
	}
	const auto h = rc::sha256(lines.data(), lines.size());
	return rc::hex(h.data(), h.size()).substr(0, 16);
}

std::string helpers_identity(const std::string &inc_dir) {
	std::error_code ec;
	const fs::path root = fs_path(inc_dir);
	if (inc_dir.empty() || !is_file(root / "rc_abi.h")) return std::string();
	std::vector<std::pair<std::string, std::string>> texts;
	for (fs::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
		if (!it->is_regular_file(ec) || it->path().extension() != ".h") continue;
		std::string t;
		if (!read_text(utf8_path(it->path()), t)) return std::string();
		// Line ends as in the repository (a Windows checkout may have CRLF): one identity everywhere.
		std::string lf;
		lf.reserve(t.size());
		for (size_t i = 0; i < t.size(); ++i)
			if (!(t[i] == '\r' && i + 1 < t.size() && t[i + 1] == '\n')) lf += t[i];
		texts.push_back({fs::relative(it->path(), root, ec).generic_string(), std::move(lf)});
	}
	if (ec) return std::string();
	texts.push_back({":flags", std::string("module: ") + RC_MF_MODULE + "\nvu-module: " + RC_MF_VU_MODULE + "\n"});
	std::vector<std::pair<std::string, const std::string *>> files;
	for (const auto &[name, text] : texts) files.push_back({name, &text});
	return source_identity(files);
}

std::string find_headers() {
	const std::string f = find_near_program({"include/rc_abi.h", "recomp/include/rc_abi.h"});
	return f.empty() ? std::string() : utf8_path(fs_path(f).parent_path());
}

std::string find_recipe(const std::string &id) {
	const std::string f = find_near_program({"recipe/" + id + "/recipe.txt", "games/" + id + "/module/recipe.txt"});
	return f.empty() ? std::string() : utf8_path(fs_path(f).parent_path());
}

bool load_recipe(const std::string &dir, Recipe &r, std::string &err) {
	r = Recipe();
	r.dir = dir;
	const std::string path = utf8_path(fs_path(dir) / "recipe.txt");
	std::string t;
	if (!read_text(path, t)) {
		err = "cannot read " + path;
		return false;
	}
	std::istringstream in(t);
	std::string line;
	unsigned n = 0;
	auto bad = [&](const std::string &why) {
		err = path + ":" + std::to_string(n) + ": " + why;
		return false;
	};
	auto image = [&](std::vector<VuImageRecipe> &v, const std::string &key) -> VuImageRecipe & {
		for (VuImageRecipe &i : v)
			if (i.key == key) return i;
		v.push_back(VuImageRecipe{key, {}, {}});
		return v.back();
	};
	while (std::getline(in, line)) {
		++n;
		const size_t h = line.find('#');
		if (h != std::string::npos) line.resize(h);
		std::istringstream ls(line);
		std::string k;
		if (!(ls >> k)) continue;
		std::vector<std::string> a;
		std::string w;
		while (ls >> w) a.push_back(w);
		if (k == "recipe") {
			if (a.size() != 1 || a[0] != "1") return bad("recipe 1 expected (a newer recipe needs a newer program)");
		} else if (k == "name" && a.size() == 1) {
			r.name = a[0];
		} else if (k == "disc" && a.size() >= 2) {
			r.serial = a[0];
			r.version = a[1];
			if (a.size() > 2) r.region = a[2];
		} else if (k == "elf" && a.size() == 2) {
			r.elf_path = a[0];
			r.elf_sha256 = lower(a[1]);
		} else if (k == "entries-file" && a.size() == 1) {
			if (!read_list(utf8_path(fs_path(dir) / fs_path(a[0])), r.entries, err)) return false;
		} else if (k == "overrides-file" && a.size() == 1) {
			if (!read_list(utf8_path(fs_path(dir) / fs_path(a[0])), r.overrides, err)) return false;
		} else if ((k == "vu1-image" || k == "vu0-image" || k == "vu1-entries" || k == "vu0-entries") && a.size() >= 2) {
			VuImageRecipe &img = image(k[2] == '1' ? r.vu1 : r.vu0, a[0]);
			std::vector<uint32_t> &dst = k.find("image") != std::string::npos ? img.mpg : img.pcs;
			for (size_t i = 1; i < a.size(); ++i) {
				uint32_t v;
				if (!parse_u32(a[i], v)) return bad("not a number: " + a[i]);
				dst.push_back(v);
			}
		} else if ((k == "vu1-style" || k == "vu0-style") && a.size() == 1 && a[0] == "legacy-vi-compare") {
			(k[2] == '1' ? r.vu1_legacy_vi_compare : r.vu0_legacy_vi_compare) = true;
		} else if (k == "expect-id" && a.size() == 2) {
			r.expect[a[0]] = lower(a[1]);
		} else {
			return bad("unknown line '" + k + "'");
		}
	}
	if (r.elf_path.empty() || r.elf_sha256.size() != 64 || r.serial.empty())
		return bad("the recipe needs 'disc' and 'elf' lines");
	for (const auto *v : {&r.vu1, &r.vu0})
		for (const VuImageRecipe &i : *v)
			if (i.mpg.empty() || i.pcs.empty()) return bad("VU image " + i.key + " needs both its packets and its entries");
	return true;
}

bool read_disc_elf(const std::string &iso_path, const Recipe &r, std::vector<uint8_t> &elf, std::string &err) {
	IsoImage iso;
	if (!iso.open(iso_path, err)) {
		err = "This file is not a PS2 disc image (" + err + ").";
		return false;
	}
	std::vector<uint8_t> cnf;
	std::string boot, ver;
	if (!iso.read_file("SYSTEM.CNF", cnf, err) || !parse_system_cnf(cnf, boot, ver)) {
		err = "This disc image has no PS2 boot file (SYSTEM.CNF): it "
		      "is not a PS2 game disc, or the image is damaged.";
		return false;
	}
	const std::string serial = serial_of(boot);
	const std::string want = r.serial + " " + r.version + (r.region.empty() ? "" : " (" + r.region + ")");
	if (serial != r.serial) {
		err = "This disc is " + serial + (ver.empty() ? "" : " version " + ver) + ". Only " + want + " is supported for now.";
		return false;
	}
	if (!ver.empty() && ver != r.version) {
		err = "This disc is " + serial + " version " + ver + ". Only version " + r.version + " is supported for now.";
		return false;
	}
	if (!iso.read_file(boot, elf, err)) {
		err = "The disc image is damaged: " + err + ".";
		return false;
	}
	const auto h = rc::sha256(elf.data(), elf.size());
	const std::string got = rc::hex(h.data(), h.size());
	if (got != r.elf_sha256) {
		err = "This disc's program (" +
		      boot + ") is not the original " + want +
		      ": the image is modified, patched or damaged (SHA-256 " + got.substr(0, 16) + "..., expected " +
		      r.elf_sha256.substr(0, 16) + "...). Make a new image of the original disc.";
		return false;
	}
	return true;
}

bool find_toolchain(const std::string &cc, Toolchain &t, std::string &err) {
	t = Toolchain();
#if defined(__aarch64__) || defined(_M_ARM64)
	t.arch = "aarch64";
#else
	t.arch = "x86_64";
#endif
#if defined(_WIN32)
	const char *lld_name = "lld-link.exe";
#elif defined(__APPLE__)
	const char *lld_name = "ld64.lld";
#else
	const char *lld_name = "ld.lld";
#endif
	auto with_lld = [&](const std::string &c, const std::string &how) {
		t.cc = c;
		t.lld = is_file(fs_path(c).parent_path() / lld_name);
		t.version = how;
		return true;
	};
	if (!cc.empty()) {
		if (!is_file(fs_path(cc))) {
			err = "no compiler at " + cc;
			return false;
		}
		return with_lld(cc, "given");
	}
	const std::string bundled = find_near_program({std::string("toolchain/bin/clang") + kExe});
	if (!bundled.empty()) return with_lld(bundled, "bundled");
	if (const char *e = std::getenv("RC_CC"); e && *e && is_file(fs_path(e))) return with_lld(e, "RC_CC");
#if defined(_WIN32)
	for (const char *p : {"C:\\Program Files\\LLVM\\bin\\clang.exe"})
		if (is_file(fs_path(p))) return with_lld(p, "system");
	err = "The compiler is missing: the release's toolchain folder (toolchain\\bin\\clang.exe) was not found. "
	      "Extract the whole archive again.";
#elif defined(__APPLE__)
	// /usr/bin/clang is a shim that opens Apple's installer when the Command Line Tools are
	// missing: use it only when they (or Xcode) are there.
	const bool clt = is_file("/Library/Developer/CommandLineTools/usr/bin/clang") ||
	                 is_file("/Applications/Xcode.app/Contents/Developer/Toolchains/XcodeDefault.xctoolchain/usr/bin/clang");
	if (clt) return with_lld("/usr/bin/clang", "system");
	err = "The compiler is missing: the release's toolchain folder (toolchain/bin/clang) was not found. Extract the "
	      "whole archive again, or install Apple's Command Line Tools once (Terminal: xcode-select --install).";
#else
	for (const char *p : {"/usr/bin/clang", "/usr/local/bin/clang"})
		if (is_file(p)) return with_lld(p, "system");
	err = "no clang found (install clang, or pass --cc)";
#endif
	return false;
}

bool build_module(const Options &o, const Progress &progress, Result &res, std::string &err) {
	res = Result();
	const double t0 = now_s();
	auto say = [&](double f, const std::string &what) {
		if (progress) progress(f, what);
	};
	auto cancelled = [&]() { return o.cancel && o.cancel->load(); };
	Recipe r;
	if (!load_recipe(o.recipe_dir, r, err)) return false;
	Toolchain tc;
	if (!find_toolchain(o.cc, tc, err)) return false;
	res.cc = tc.cc;
	const std::string inc = find_headers();
	if (inc.empty()) {
		err = "the translator's headers (include/rc_abi.h) are missing beside the program";
		return false;
	}
	const std::string helpers_id = helpers_identity(inc);
	if (helpers_id.empty()) {
		err = "cannot read the translator's headers under " + inc;
		return false;
	}
	if (o.out_dir.empty()) {
		err = "no output folder";
		return false;
	}
	std::error_code ec;
	fs::create_directories(fs_path(o.out_dir), ec);
	if (!rc::check_output_dir(o.out_dir, o.fixture_output, err)) return false;
	const std::string work = o.work_dir.empty() ? utf8_path(fs_path(o.out_dir) / "build-tmp") : o.work_dir;
	if (!rc::check_output_dir(work, o.fixture_output, err)) return false;
	fs::remove_all(fs_path(work), ec);
	fs::create_directories(fs_path(work) / "gen", ec);
	fs::create_directories(fs_path(work) / "obj", ec);
	if (ec) {
		err = "cannot create " + work + ": " + ec.message();
		return false;
	}

	// 1. The ELF, from the image (or a file, for development), checked against the recipe.
	say(0.0, "Reading the disc");
	std::vector<uint8_t> elf_bytes;
	if (!o.iso.empty()) {
		if (!read_disc_elf(o.iso, r, elf_bytes, err)) return false;
	} else {
		if (!read_whole(o.elf, elf_bytes)) {
			err = "cannot read " + o.elf;
			return false;
		}
		const auto h = rc::sha256(elf_bytes.data(), elf_bytes.size());
		if (rc::hex(h.data(), h.size()) != r.elf_sha256) {
			err = o.elf + " is not the recipe's ELF (" + r.serial + " " + r.version + ")";
			return false;
		}
	}
	res.sec_read = now_s() - t0;

	// 2. Translate: the EE module's C and the VU modules' C.
	say(0.03, "Translating the game's code");
	const double t1 = now_s();
	rc::ElfImage elf;
	if (!rc::load_elf(elf_bytes, elf, err)) return false;
	rc::TranslateOptions topt;
	topt.analyze.extra_entries = r.entries;
	topt.overrides = r.overrides;
	rc::TranslateResult tr;
	if (!rc::translate(elf, topt, tr, err)) return false;
	struct Unit {
		std::string stem;
		std::vector<std::pair<std::string, const std::string *>> sources;
	};
	const std::string gen = utf8_path(fs_path(work) / "gen");
	if (!rc::write_files(gen, tr.files, err)) return false;
	std::string vu1_c, vu0_c;
	if (!r.vu1.empty() && (vu1_c = vu_module_c(elf_bytes, r.vu1, 1, r.vu1_legacy_vi_compare, err)).empty()) return false;
	if (!r.vu0.empty() && (vu0_c = vu_module_c(elf_bytes, r.vu0, 0, r.vu0_legacy_vi_compare, err)).empty()) return false;
	const std::string vu1_src = utf8_path(fs_path(work) / "vu1.c"), vu0_src = utf8_path(fs_path(work) / "vu0.c");
	if ((!vu1_c.empty() && !write_whole(vu1_src, vu1_c.data(), vu1_c.size())) ||
	    (!vu0_c.empty() && !write_whole(vu0_src, vu0_c.data(), vu0_c.size()))) {
		err = "cannot write the VU modules' C under " + work;
		return false;
	}
	// The identities, checked before anything is compiled.
	std::vector<std::pair<std::string, const std::string *>> ee_src;
	for (const rc::GeneratedFile &f : tr.files)
		if (f.name.size() > 2 && f.name.compare(f.name.size() - 2, 2, ".c") == 0) ee_src.push_back({f.name, &f.text});
	res.module_id = source_identity(ee_src);
	if (!vu1_c.empty()) res.vu1_id = source_identity({{"vu1.c", &vu1_c}});
	if (!vu0_c.empty()) res.vu0_id = source_identity({{"vu0.c", &vu0_c}});
	if (o.check_ids) {
		for (const auto &[k, got] : {std::pair<std::string, std::string>{"module", res.module_id}, {"vu1", res.vu1_id}, {"vu0", res.vu0_id}}) {
			const auto it = r.expect.find(k);
			if (it != r.expect.end() && it->second != got) {
				err = "the translated " + k + " differs from the release's (MODULE.id " + got + ", expected " + it->second +
				      "): this translator does not match the recipe";
				return false;
			}
		}
	}
	res.sec_translate = now_s() - t1;
	if (cancelled()) {
		err = "cancelled";
		return false;
	}

	// 3. Compile, in parallel: every EE unit, then the two VU files.
	const double t2 = now_s();
	std::vector<std::string> target;
#if defined(__APPLE__)
	target = {tc.arch == "aarch64" ? "--target=arm64-apple-macos11" : "--target=x86_64-apple-macos10.15"};
#elif defined(_WIN32)
	target = {"--target=x86_64-pc-windows-msvc"};
#endif
	const std::vector<std::string> arch_flags = split_flags(tc.arch == "aarch64" ? RC_MF_MODULE_AARCH64 : RC_MF_MODULE_X86_64);
	std::vector<std::string> common = target;
	for (const std::string &f : split_flags(RC_MF_LOCAL)) common.push_back(f);
#if !defined(_WIN32)
	common.push_back("-fPIC");
#endif
	const std::string obj = utf8_path(fs_path(work) / "obj");
#ifdef _WIN32
	const char *oext = ".obj";
#else
	const char *oext = ".o";
#endif
	std::vector<Job> jobs;
	std::vector<std::string> ee_objs, vu1_objs, vu0_objs;
	for (const auto &[name, text] : ee_src) {
		(void)text;
		Job j;
		j.argv.push_back(tc.cc);
		for (const std::string &f : split_flags(RC_MF_MODULE)) j.argv.push_back(f);
		j.argv.insert(j.argv.end(), arch_flags.begin(), arch_flags.end());
		j.argv.insert(j.argv.end(), common.begin(), common.end());
		const std::string stem = name.substr(0, name.size() - 2);
		const std::string out = utf8_path(fs_path(obj) / (stem + oext));
		for (const std::string &a : {std::string("-I"), inc, std::string("-I"), gen, std::string("-c"),
		                             utf8_path(fs_path(gen) / name), std::string("-o"), out})
			j.argv.push_back(a);
		j.log = out + ".log";
		ee_objs.push_back(out);
		jobs.push_back(std::move(j));
	}
	for (const auto &[src, objs] : {std::pair<std::string, std::vector<std::string> *>{vu1_c.empty() ? "" : vu1_src, &vu1_objs},
	                                {vu0_c.empty() ? "" : vu0_src, &vu0_objs}}) {
		if (src.empty()) continue;
		Job j;
		j.argv.push_back(tc.cc);
		for (const std::string &f : split_flags(RC_MF_VU_MODULE)) j.argv.push_back(f);
		j.argv.insert(j.argv.end(), arch_flags.begin(), arch_flags.end());
		j.argv.insert(j.argv.end(), common.begin(), common.end());
		const std::string out = utf8_path(fs_path(obj) / (fs_path(src).stem().string() + oext));
		for (const std::string &a : {std::string("-I"), inc, std::string("-c"), src, std::string("-o"), out}) j.argv.push_back(a);
		j.log = out + ".log";
		objs->push_back(out);
		jobs.push_back(std::move(j));
	}
#ifdef _WIN32
	// MSVC-target objects that use floating point reference _fltused, which the C runtime defines;
	// these DLLs have none, so a one-line object of ours does (linked into every module).
	const std::string support_c = utf8_path(fs_path(work) / "rc_win_support.c");
	const std::string support_obj = utf8_path(fs_path(obj) / "rc_win_support.obj");
	{
		const std::string t = "/* rc-build-module: what the absent C runtime would define. */\nint _fltused = 0x9875;\n";
		if (!write_whole(support_c, t.data(), t.size())) {
			err = "cannot write " + support_c;
			return false;
		}
		Job j;
		j.argv.push_back(tc.cc);
		j.argv.insert(j.argv.end(), common.begin(), common.end());
		for (const std::string &a : {std::string("-c"), support_c, std::string("-o"), support_obj}) j.argv.push_back(a);
		j.log = support_obj + ".log";
		jobs.push_back(std::move(j));
	}
#endif
	res.units = unsigned(jobs.size());
	int par = o.jobs > 0 ? o.jobs : int(std::thread::hardware_concurrency());
	if (par < 1) par = 4;
	size_t finished = 0;
	std::string failed;
	say(0.05, "Compiling (0/" + std::to_string(jobs.size()) + ")");
	if (!run_jobs(jobs, par,
	              [&](size_t i, int code) {
		              ++finished;
		              if (code != 0 && failed.empty()) {
			              std::string log;
			              read_text(jobs[i].log, log);
			              failed = "the compiler failed on " + jobs[i].argv[jobs[i].argv.size() - 3] + " (exit " +
			                       std::to_string(code) + "):\n" + log.substr(0, 4000);
		              }
		              say(0.05 + 0.85 * double(finished) / double(jobs.size()),
		                  "Compiling (" + std::to_string(finished) + "/" + std::to_string(jobs.size()) + ")");
		              return failed.empty() && !cancelled();
	              },
	              err))
		return false;
	if (!failed.empty()) {
		err = failed;
		return false;
	}
	if (cancelled()) {
		err = "cancelled";
		return false;
	}
	res.sec_compile = now_s() - t2;

	// 4. Link: shared libraries without the C runtime (nothing but the module's own code).
	const double t3 = now_s();
	say(0.91, "Linking");
	std::vector<Job> links;
	struct Out {
		std::string stem, id;
		const std::vector<std::string> *objs;
	};
	std::vector<Out> outs = {{r.name, res.module_id, &ee_objs}};
	if (!vu1_objs.empty()) outs.push_back({"vu1", res.vu1_id, &vu1_objs});
	if (!vu0_objs.empty()) outs.push_back({"vu0", res.vu0_id, &vu0_objs});
	for (const Out &x : outs) {
		Job j;
		j.argv.push_back(tc.cc);
		j.argv.insert(j.argv.end(), target.begin(), target.end());
		j.argv.push_back("-shared");
		j.argv.push_back("-nostdlib");
#if defined(_WIN32)
		// lld-link: no entry point, no default libraries (no MSVC or Windows SDK on the player's PC).
		for (const char *a : {"-fuse-ld=lld", "-Wl,/noentry", "-Wl,/nodefaultlib"}) j.argv.push_back(a);
#elif defined(__APPLE__)
		j.argv.push_back("-fPIC");
		// Apple's ld insists on libSystem for any dylib; lld does not, and the module imports
		// nothing (RC_MF_LOCAL turns the stack protector's two symbols off).
		if (tc.lld) j.argv.push_back("-fuse-ld=lld");
		else j.argv.push_back("-lSystem");
		j.argv.push_back("-Wl,-undefined,error");
		j.argv.push_back("-Wl,-install_name,@rpath/" + module_file_name(x.stem));
#else
		j.argv.push_back("-fPIC");
		if (tc.lld) j.argv.push_back("-fuse-ld=lld");
		j.argv.push_back("-Wl,-z,defs");
#endif
		j.argv.insert(j.argv.end(), x.objs->begin(), x.objs->end());
#ifdef _WIN32
		j.argv.push_back(support_obj);
#endif
		j.argv.push_back("-o");
		j.argv.push_back(utf8_path(fs_path(work) / module_file_name(x.stem)));
		j.log = utf8_path(fs_path(work) / (x.stem + ".link.log"));
		links.push_back(std::move(j));
	}
	if (!run_jobs(links, int(links.size()),
	              [&](size_t i, int code) {
		              if (code != 0 && failed.empty()) {
			              std::string log;
			              read_text(links[i].log, log);
			              failed = "linking " + outs[i].stem + " failed (exit " + std::to_string(code) + "):\n" + log.substr(0, 4000);
		              }
		              return true;
	              },
	              err))
		return false;
	if (!failed.empty()) {
		err = failed;
		return false;
	}
	res.sec_link = now_s() - t3;

	// 5. Into place, each with its identity (PATH.id), the identity file last.
	say(0.97, "Installing");
	for (const Out &x : outs) {
		const fs::path dst = fs_path(o.out_dir) / module_file_name(x.stem);
		fs::remove(fs::path(dst.native() + fs_path(".id").native()), ec);
		fs::remove(dst, ec);
		fs::rename(fs_path(work) / module_file_name(x.stem), dst, ec);
		if (ec) {
			err = "cannot write " + utf8_path(dst) + ": " + ec.message();
			return false;
		}
		const std::string idl = x.id + "\n";
		if (!write_whole(utf8_path(dst) + ".id", idl.data(), idl.size())) {
			err = "cannot write " + utf8_path(dst) + ".id";
			return false;
		}
		(x.stem == "vu1" ? res.vu1 : x.stem == "vu0" ? res.vu0 : res.module) = utf8_path(dst);
	}
	// What they were compiled with (the setup compares it with the program's headers).
	{
		const std::string hl = helpers_id + "\n";
		const std::string hp = utf8_path(fs_path(o.out_dir) / "helpers.id");
		if (!write_whole(hp, hl.data(), hl.size())) {
			err = "cannot write " + hp;
			return false;
		}
	}
	res.helpers_id = helpers_id;
	if (!o.keep_work) fs::remove_all(fs_path(work), ec);
	res.sec_total = now_s() - t0;
	say(1.0, "Done");
	return true;
}

}  // namespace rc::build
