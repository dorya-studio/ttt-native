// SPDX-License-Identifier: GPL-3.0-or-later
#include "support/pipeline.h"

#include <dlfcn.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>

#include "codegen/output.h"
#include "support/test.h"

namespace fs = std::filesystem;

namespace rcpipe {

// recomp/module_flags.txt, through CMake (rc_module_flag_definitions): the "module" line without
// "module-x86_64", the tests' warnings, a shared object, the host's link rule.
const char kModuleFlags[] = RC_MF_MODULE " " RC_MF_TEST_WARNINGS " " RC_MF_TEST_SHARED " " RC_MF_TEST_LINK;
const char kUbsanFlags[] = RC_MF_UBSAN;

std::string work_dir(const std::string &name)
{
	const fs::path p = fs::path(RC_TEST_WORK) / (t::ubsan() ? name + "_ubsan" : name);
	std::error_code ec;
	fs::remove_all(p, ec);
	fs::create_directories(p, ec);
	return p.string();
}

bool write_file(const std::string &path, const std::vector<std::uint8_t> &bytes)
{
	std::ofstream o(path, std::ios::binary | std::ios::trunc);
	o.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
	return static_cast<bool>(o);
}

std::string read_text(const std::string &path)
{
	std::ifstream in(path, std::ios::binary);
	std::ostringstream s;
	s << in.rdbuf();
	return s.str();
}

namespace {

std::string quote(const std::string &s) { return "'" + s + "'"; }

// The modules this run of a whole group built: RC_TEST_WORK/<group>[_ubsan].modules, one line
// per work folder (its name, a tab, the extra flags), rewritten after every build; the group is
// that of the running case, so `rc_tests all` writes e2e.modules as well. rc_cross compiles the
// e2e group's modules again for both Linux triples (tests/cross/test_cross.cpp).
void record_module(const Build &b, const std::string &extra_cflags)
{
	if (t::group().empty() || t::single_test())
		return;
	const std::string manifest = manifest_path(t::group() + (t::ubsan() ? "_ubsan" : ""));
	static std::map<std::string, std::map<std::string, std::string>> built;
	std::map<std::string, std::string> &mine = built[manifest];
	mine[fs::path(b.dir).filename().string()] = extra_cflags;
	std::ofstream o(manifest, std::ios::trunc);
	for (const auto &m : mine)
		o << m.first << '\t' << m.second << '\n';
}

// The one compile command of every test module: kModuleFlags, under --ubsan kUbsanFlags, the
// test's extra flags, the include folders, the sources. Output and errors go to log_path.
std::string module_command(const std::string &out, const std::vector<std::string> &sources,
                           const std::string &extra_cflags, const std::string &gen_dir, const std::string &log_path)
{
	std::string cmd = quote(RC_MODULE_CC) + " " + kModuleFlags + (t::ubsan() ? std::string(" ") + kUbsanFlags : "") +
	                  " " + extra_cflags + " -I" + quote(std::string(RC_SOURCE_DIR) + "/include") + " -I" +
	                  quote(gen_dir) + " -o " + quote(out);
	for (const std::string &src : sources)
		cmd += " " + quote(src);
	return cmd + " > " + quote(log_path) + " 2>&1";
}

// The positive control of --ubsan, once per process before its first module: a unit with a
// shift by the full width, compiled by module_command() into a module, must die with SIGILL
// (x86-64 ud1) or SIGTRAP (aarch64 brk) when called with 32. Without it, a lost "ubsan" line or a
// pipeline that drops it would leave rc_e2e_ubsan and rc_fpu_e2e_ubsan green and instrumenting
// nothing. Empty when the control holds, else why not.
std::string ubsan_control()
{
	const std::string flags = kUbsanFlags;
	for (const char *need : {"-fsanitize=undefined", "-fsanitize-trap=undefined"})
		if (flags.find(need) == std::string::npos)
			return std::string("module_flags.txt's ubsan line lacks ") + need + ": " + flags;
	const std::string dir = work_dir("ubsan_control");
	const std::string src = dir + "/control.c", so = dir + "/control.so", log = dir + "/cc.log";
	const std::string text = "/* The --ubsan control (recomp/tests/support/pipeline.cpp): undefined for s >= 32. */\n"
	                         "__attribute__((visibility(\"default\"))) unsigned rc_ubsan_control(unsigned s);\n"
	                         "unsigned rc_ubsan_control(unsigned s) { return 1u << s; }\n";
	if (!write_file(src, std::vector<std::uint8_t>(text.begin(), text.end())))
		return "cannot write " + src;
	const std::string cmd = module_command(so, {src}, "", dir, log);
	if (std::system(cmd.c_str()) != 0)
		return "the control does not compile: " + cmd + "\n" + read_text(log);
	void *h = dlopen(so.c_str(), RTLD_NOW | RTLD_LOCAL);
	if (h == nullptr)
		return std::string("dlopen ") + so + ": " + dlerror();
	using Fn = unsigned (*)(unsigned);
	const Fn f = reinterpret_cast<Fn>(dlsym(h, "rc_ubsan_control"));
	if (f == nullptr) {
		dlclose(h);
		return "dlsym rc_ubsan_control failed";
	}
	std::fflush(nullptr);
	const pid_t pid = fork();
	if (pid == 0) {
		volatile unsigned shift = 32;
		const unsigned r = f(shift);
		_exit(static_cast<int>(r & 1u));  // reached only when nothing trapped
	}
	int st = 0;
	const bool waited = pid > 0 && waitpid(pid, &st, 0) == pid;
	dlclose(h);
	if (!waited)
		return "fork or waitpid failed";
	if (WIFSIGNALED(st) && (WTERMSIG(st) == SIGILL || WTERMSIG(st) == SIGTRAP))
		return "";
	return "the control did not trap (" +
	       (WIFSIGNALED(st) ? "signal " + std::to_string(WTERMSIG(st)) : "exit " + std::to_string(WEXITSTATUS(st))) +
	       "): the modules are not instrumented; " + cmd;
}

bool finish_build(Build &b, const rc::TranslateOptions &opt, const std::string &extra_cflags)
{
	if (t::ubsan()) {
		static const std::string control = ubsan_control();
		if (!control.empty()) {
			b.log = "UBSan control: " + control;
			return false;
		}
	}
	b.elf = std::make_unique<rc::ElfImage>();
	std::string err;
	if (!rc::load_elf_file(b.elf_path, *b.elf, err)) {
		b.log = err;
		return false;
	}
	b.tr = std::make_unique<rc::TranslateResult>();
	if (!rc::translate(*b.elf, opt, *b.tr, err)) {
		b.log = err;
		return false;
	}
	b.gen_dir = b.dir + "/gen";
	if (!rc::check_paths(b.elf_path, b.gen_dir, true, err) || !rc::write_files(b.gen_dir, b.tr->files, err)) {
		b.log = err;
		return false;
	}
	b.module_path = b.dir + "/module.so";
	const std::string log_path = b.dir + "/cc.log";
	std::vector<std::string> sources;
	for (const rc::GeneratedFile &f : b.tr->files)
		if (f.name.size() > 2 && f.name.compare(f.name.size() - 2, 2, ".c") == 0)
			sources.push_back(b.gen_dir + "/" + f.name);
	const std::string cmd = module_command(b.module_path, sources, extra_cflags, b.gen_dir, log_path);
	if (std::system(cmd.c_str()) != 0) {
		b.log = "module compile failed: " + cmd + "\n" + read_text(log_path);
		return false;
	}
	record_module(b, extra_cflags);
	return true;
}

}  // namespace

std::string manifest_path(const std::string &group) { return std::string(RC_TEST_WORK) + "/" + group + ".modules"; }

bool build(const std::string &name, const std::vector<std::uint8_t> &elf_bytes, const rc::TranslateOptions &opt,
           Build &b, const std::string &extra_cflags)
{
	b.dir = work_dir(name);
	b.elf_path = b.dir + "/program.elf";
	if (!write_file(b.elf_path, elf_bytes)) {
		b.log = "cannot write " + b.elf_path;
		return false;
	}
	return finish_build(b, opt, extra_cflags);
}

bool build_from_file(const std::string &name, const std::string &elf_path, const rc::TranslateOptions &opt,
                     Build &b, const std::string &extra_cflags)
{
	b.dir = work_dir(name);
	b.elf_path = elf_path;
	return finish_build(b, opt, extra_cflags);
}

bool run(const Build &b, const RcRunConfig &cfg, Run &out, std::uint32_t peek_addr, std::uint32_t peek_len)
{
	RcRun *r = rc_run_create();
	if (r == nullptr) {
		out.error = "rc_run_create failed";
		return false;
	}
	bool ok = rc_run_load_module(r, b.module_path.c_str()) == 0 && rc_run_load_elf(r, b.elf_path.c_str()) == 0 &&
	          rc_run_go(r, &cfg, 0, &out.res) == 0;
	if (!ok) {
		out.error = rc_run_error(r);
	} else {
		out.ctx = *rc_run_ctx(r);
		if (peek_len) {
			out.ram.resize(peek_len);
			if (rc_run_read(r, peek_addr, out.ram.data(), peek_len) != 0) {
				out.error = "peek outside memory";
				ok = false;
			}
		}
	}
	rc_run_destroy(r);
	return ok;
}

}  // namespace rcpipe
