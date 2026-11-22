// SPDX-License-Identifier: GPL-3.0-or-later
//
// rc_cross: the module flags and the ABI on both Linux triples,
// compile only. The ABI layout probe (abi_layout_probe.c: rc_abi.h with rc_abi_layout.h's
// asserts), then every unit of every module that rc_e2e wrote (its list RC_TEST_WORK/e2e.modules),
// each for x86_64-linux-gnu and aarch64-linux-gnu with recomp/module_flags.txt's "module" and
// "module-<arch>" lines (so the x86-64 product set with -msse4.1, which rc_e2e leaves out), the
// tests' warnings and the module's own extra flags, -c. Freestanding: -nostdlibinc keeps only
// clang's own headers, so a helper that includes a libc header fails here as it would without
// an SDK; no sysroot, no linker, no new dependency. ctest runs rc_e2e first (FIXTURES_REQUIRED).
// The macOS and Windows triples are not compiled here.
#include <spawn.h>
#include <sys/wait.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "support/pipeline.h"
#include "support/test.h"

extern char **environ;

namespace fs = std::filesystem;

namespace {

// The modules rc_e2e writes: one per work folder of its manifest (a folder rebuilt under the
// same name counts once). A fixed number, so a change of the e2e set shows up here and is
// updated on purpose: 61 at first, then 74 (e2e.events one, e2e.events_deadline three,
// e2e.events_rules nine), 101 (the 27 of the e2e.cop2_* tests: one each for moves, ctc2_cfc2,
// cfc2_r, vi_ops, vu_mem, r and bc2, 13 for window, 7 for host), 102 (e2e.cop2_fmac), 106
// (e2e.cop2_div_cvt_clip one, e2e.unimplemented_writer three), 107 before translator 0.5.0 and
// 114 since (the overrides:
// e2e.override_every_path two, override_null_decline_original three, override_codegen two).
// e2e.link_branch_old_ra writes its module only where e2e_branch_rows.inc (third-party test data,
// not in the public source snapshot) is present.
#if __has_include("e2e_branch_rows.inc")
constexpr std::size_t kE2eModules = 114;
#else
constexpr std::size_t kE2eModules = 113;
#endif

const char *const kTriples[] = {"x86_64-linux-gnu", "aarch64-linux-gnu"};

std::string quote(const std::string &s) { return "'" + s + "'"; }

std::string cc_for(const std::string &triple)
{
	const std::string arch = triple.substr(0, triple.find('-'));
	const std::string extra = arch == "x86_64" ? RC_MF_MODULE_X86_64 : RC_MF_MODULE_AARCH64;
	return quote(RC_MODULE_CC) + " --target=" + triple + " -nostdlibinc " + RC_MF_MODULE + " " + extra + " " +
	       RC_MF_TEST_WARNINGS + " -I" + quote(std::string(RC_SOURCE_DIR) + "/include");
}

struct Job {
	std::string what, cmd, log;
	int status = -1;
};

// Runs every job's command through /bin/sh, at most `parallel` at a time (posix_spawn, no
// threads); status is the exit status, 128 for a signal, -1 when it could not start.
void run_all(std::vector<Job> &jobs, unsigned parallel)
{
	std::map<pid_t, std::size_t> running;
	std::size_t next = 0;
	while (next < jobs.size() || !running.empty()) {
		while (next < jobs.size() && running.size() < parallel) {
			const std::string full = jobs[next].cmd + " > " + quote(jobs[next].log) + " 2>&1";
			char sh[] = "/bin/sh", dash_c[] = "-c";
			std::vector<char> line(full.begin(), full.end());
			line.push_back('\0');
			char *argv[] = {sh, dash_c, line.data(), nullptr};
			pid_t pid = 0;
			if (posix_spawn(&pid, "/bin/sh", nullptr, nullptr, argv, environ) != 0) {
				jobs[next++].status = -1;
				continue;
			}
			running[pid] = next++;
		}
		if (running.empty())
			continue;
		int st = 0;
		const pid_t pid = waitpid(-1, &st, 0);
		if (pid < 0)
			break;
		const auto it = running.find(pid);
		if (it == running.end())
			continue;
		jobs[it->second].status = WIFEXITED(st) ? WEXITSTATUS(st) : 128;
		running.erase(it);
	}
}

}  // namespace

RC_TEST(cross, linux_triples)
{
	if (std::string(RC_MODULE_CC).find("clang") == std::string::npos)
		t::skip("the module compiler is not clang (needs --target)");
	const auto t0 = std::chrono::steady_clock::now();
	const std::string dir = rcpipe::work_dir("cross");
	std::vector<Job> jobs;
	for (const char *triple : kTriples) {
		const std::string obj = dir + "/abi_layout_probe-" + triple + ".o";
		jobs.push_back(Job{std::string("the ABI layout probe for ") + triple,
		                   cc_for(triple) + " -c -o " + quote(obj) + " " +
		                       quote(std::string(RC_SOURCE_DIR) + "/tests/cross/abi_layout_probe.c"),
		                   obj + ".log"});
	}
	const std::size_t probes = jobs.size();

	std::ifstream in(rcpipe::manifest_path("e2e"));
	if (!in) {
		CHECK_MSG(false, rcpipe::manifest_path("e2e")
		                     << " is missing: run rc_tests e2e first (ctest runs rc_e2e before rc_cross)");
		return;
	}
	std::size_t modules = 0, files = 0;
	std::string line;
	while (std::getline(in, line)) {
		if (line.empty())
			continue;
		const std::size_t tab = line.find('\t');
		const std::string name = line.substr(0, tab), extra = tab == std::string::npos ? "" : line.substr(tab + 1);
		const fs::path gen = fs::path(RC_TEST_WORK) / name / "gen";
		std::vector<std::string> units;
		std::error_code ec;
		for (const auto &e : fs::directory_iterator(gen, ec))
			if (e.path().extension() == ".c")
				units.push_back(e.path().filename().string());
		std::sort(units.begin(), units.end());
		CHECK_MSG(!ec && !units.empty(), gen.string() << " holds no generated C");
		++modules;
		files += units.size();
		for (const char *triple : kTriples) {
			fs::create_directories(fs::path(dir) / triple / name, ec);
			for (const std::string &u : units) {
				const std::string obj = dir + "/" + triple + "/" + name + "/" + u + ".o";
				jobs.push_back(Job{std::string(triple) + ": " + name + "/" + u,
				                   cc_for(triple) + " " + extra + " -I" + quote(gen.string()) + " -c -o " + quote(obj) +
				                       " " + quote((gen / u).string()),
				                   obj + ".log"});
			}
		}
	}
	const unsigned hw = std::thread::hardware_concurrency();
	run_all(jobs, std::max(1u, std::min(4u, hw)));

	int errors = 0;
	for (const Job &j : jobs) {
		if (j.status == 0)
			continue;
		if (errors++ < 5)
			t::fail(__FILE__, __LINE__, j.what + " (status " + std::to_string(j.status) + "): " + j.cmd + "\n" +
			                                rcpipe::read_text(j.log).substr(0, 3000));
	}
	const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
	std::printf("  rc_cross: probe %zu triples; %zu modules, %zu files x %zu triples, %d errors (%.1f s)\n", probes,
	            modules, files, std::size(kTriples), errors, secs);
	CHECK_EQ(modules, kE2eModules);
	CHECK_EQ(errors, 0);
}
