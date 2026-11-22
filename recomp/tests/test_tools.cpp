// SPDX-License-Identifier: GPL-3.0-or-later
//
// rc-codegen as a tool: the output-path policy (H1b), the markers,
// the numbers-only report, determinism, the ELF loader, the 16 KiB unit cap, the ABI
// conformance asserts and their host copy (rc_abi_layout.h), the one source of the module
// flags (recomp/module_flags.txt, --print-cflags), and the list of natively emitted ops that the
// O1 coverage gate reads (--print-native-ops).
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <regex>
#include <set>
#include <string>
#include <vector>

#include <sys/wait.h>

#include "analyze/elf.h"
#include "analyze/sha256.h"
#include "codegen/driver.h"
#include "codegen/emit_c.h"
#include "codegen/output.h"
#include "support/mips_asm.h"
#include "support/pipeline.h"
#include "support/test.h"

namespace fs = std::filesystem;
using namespace mipsasm;

namespace {

std::vector<std::uint8_t> small_elf()
{
	Asm a;
	a.addiu(s0, zero, 1);
	a.jal("f");
	a.nop();
	a.jr(ra);
	a.nop();
	a.label("f");
	a.addiu(s1, zero, 2);
	a.jr(ra);
	a.nop();
	return make_elf(0x00100000u, {ElfSeg{0x00100000u, to_bytes(a.finish())}});
}

// Runs a shell command; returns its exit status and its stdout. Creates the test work folder,
// so that a test that only runs commands also works alone in a fresh build folder.
int sh(const std::string &cmd, std::string &out)
{
	std::error_code ec;
	fs::create_directories(RC_TEST_WORK, ec);
	const std::string path = std::string(RC_TEST_WORK) + "/sh.out";
	const int rc = std::system((cmd + " > '" + path + "' 2>&1").c_str());
	out = rcpipe::read_text(path);
	return WIFEXITED(rc) ? WEXITSTATUS(rc) : -1;
}

std::string first_line(const std::string &s) { return s.substr(0, s.find('\n')); }

}  // namespace

RC_TEST(tools, cli_and_markers)
{
	const std::string dir = rcpipe::work_dir("cli");
	const std::string elf = dir + "/program.elf";
	REQUIRE(rcpipe::write_file(elf, small_elf()));
	const std::string gen = dir + "/gen";
	std::string out;
	CHECK_EQ(sh(std::string("'") + RC_CODEGEN_EXE + "' --elf '" + elf + "' --out '" + gen + "' --fixture-output", out), 0);
	// Numbers only: no addresses, names or code in the report.
	const std::regex report("^rc-codegen [0-9.]+: units=[0-9]+ entries=[0-9]+ insns=[0-9]+ slot_only=[0-9]+ "
	                        "reserved=[0-9]+ bad_slots=[0-9]+ slot_transfers=[0-9]+ outside_targets=[0-9]+ seeds_rejected=[0-9]+ "
	                        "unimplemented=[0-9]+ \\(fpu=[0-9]+ mmi=[0-9]+ vu0=[0-9]+\\) overrides=[0-9]+ c_bytes=[0-9]+\n$");
	CHECK_MSG(std::regex_match(out, report), out);
	const std::string marker = std::string("/* PS2RC-") + "GENERATED: game-derived, never commit */";
	CHECK_EQ(rc::marker_line(), marker);
	int files = 0;
	for (const auto &e : fs::directory_iterator(gen)) {
		CHECK_EQ(first_line(rcpipe::read_text(e.path().string())), marker);
		++files;
	}
	CHECK_EQ(files, 3);  // rc_module.h, rc_module.c, one unit
	REQUIRE(rcpipe::write_file(dir + "/learned.txt", {'#', ' ', 'm', '\n', '0', 'x', '1', '0', '0', '0', '1', '0', '\n'}));
	CHECK_EQ(sh(std::string("'") + RC_CODEGEN_EXE + "' --elf '" + elf + "' --out '" + gen +
	            "' --fixture-output --entries-file '" + dir + "/learned.txt' --entry 100014 --no-symbols", out), 0);
	REQUIRE(rcpipe::write_file(dir + "/bad.txt", {'x', 'y', 'z', '\n'}));
	CHECK_EQ(sh(std::string("'") + RC_CODEGEN_EXE + "' --elf '" + elf + "' --out '" + gen +
	            "' --fixture-output --entries-file '" + dir + "/bad.txt'", out), 2);
	CHECK_EQ(sh(std::string("'") + RC_CODEGEN_EXE + "' --help", out), 0);
	CHECK_EQ(sh(std::string("'") + RC_CODEGEN_EXE + "' --elf", out), 2);

	// The compiled module carries the module marker bytes; the tools never do.
	rcpipe::Build b;
	REQUIRE(rcpipe::build("cli_module", small_elf(), rc::TranslateOptions{}, b));
	// Built at run time: the literal "RCMODULE1" with its terminating NUL, placed next to "PS2RC"
	// in .rodata, would itself be the marker, so the '1' comes from a volatile.
	volatile char one = '1';
	const std::string needle = std::string("RCMODULE") + static_cast<char>(one) + std::string(1, '\0') + "PS2RC";
	CHECK(rcpipe::read_text(b.module_path).find(needle) != std::string::npos);
	CHECK(rcpipe::read_text(RC_CODEGEN_EXE).find(needle) == std::string::npos);
	// The printable text after the marker bytes (M-RC-MODULE-TEXT): in the module and in every
	// generated .c, never in rc-codegen. Built at run time here too.
	volatile char colon = ':';
	const std::string text = std::string("PS2RC game module") + static_cast<char>(colon) + " game-derived, never distribute";
	CHECK(rcpipe::read_text(b.module_path).find(text) != std::string::npos);
	CHECK(rcpipe::read_text(b.gen_dir + "/rc_module.c").find(text) != std::string::npos);
	CHECK(rcpipe::read_text(RC_CODEGEN_EXE).find(text) == std::string::npos);

	// The marker line repeats: every 32 consecutive lines of a generated file hold one.
	for (const auto &e : fs::directory_iterator(b.gen_dir)) {
		const std::string body = rcpipe::read_text(e.path().string());
		int since = 0, worst = 0;
		std::size_t pos = 0;
		while (pos < body.size()) {
			const std::size_t nl = body.find('\n', pos);
			const std::string ln = body.substr(pos, (nl == std::string::npos ? body.size() : nl) - pos);
			pos = nl == std::string::npos ? body.size() : nl + 1;
			since = ln == marker ? 0 : since + 1;
			worst = since > worst ? since : worst;
		}
		CHECK_MSG(worst < 32, e.path().string());
	}
}

// The repeated marker line goes only where a comment line may stand: never inside a block
// comment (it would close the comment early) and never after a backslash-continued line (it
// would end the macro). A "/*" inside a string opens no comment.
RC_TEST(tools, marker_placement)
{
	const std::string marker = rc::marker_line();
	std::vector<std::string> in;
	in.push_back(marker);
	for (int i = 0; i < 25; ++i)
		in.push_back("int a" + std::to_string(i) + ";");
	in.push_back("/* COMMENT open");
	for (int i = 0; i < 12; ++i)
		in.push_back("   COMMENT mid " + std::to_string(i));
	in.push_back("   COMMENT close */");
	in.push_back("static const char *s = \"/* no comment\";");
	for (int i = 0; i < 30; ++i)
		in.push_back("int b" + std::to_string(i) + ";");
	in.push_back("#define M(x) \\");
	for (int i = 0; i < 12; ++i)
		in.push_back("\t(x + " + std::to_string(i) + ") + \\");
	in.push_back("\t0");
	for (int i = 0; i < 70; ++i)
		in.push_back("int c" + std::to_string(i) + ";");
	std::string text;
	for (const auto &l : in)
		text += l + "\n";

	const std::string got = rc::with_repeated_markers(text);
	std::vector<std::string> out;
	for (std::size_t pos = 0; pos < got.size();) {
		const std::size_t nl = got.find('\n', pos);
		out.push_back(got.substr(pos, nl - pos));
		pos = nl + 1;
	}
	// Taking the added marker lines out gives the input back.
	std::vector<std::string> back;
	std::size_t added = 0;
	for (std::size_t i = 0; i < out.size(); ++i) {
		if (out[i] == marker && i != 0) {
			++added;
			continue;
		}
		back.push_back(out[i]);
	}
	CHECK(back == in);
	CHECK(added >= 4);
	int since = 0, worst = 0;
	for (std::size_t i = 0; i < out.size(); ++i) {
		since = out[i] == marker ? 0 : since + 1;
		worst = since > worst ? since : worst;
		if (out[i] != marker || i == 0)
			continue;
		const std::string &next = out[i + 1];
		const std::string &prev = out[i - 1];
		CHECK_MSG(next.find("COMMENT mid") == std::string::npos && next.find("COMMENT close") == std::string::npos, next);
		CHECK_MSG(prev.empty() || prev.back() != '\\', prev);
	}
	CHECK(worst < 32);
}

// H1b: never inside a git work tree, except our fixture output under its build/ or test-out/.
RC_TEST(tools, output_policy)
{
	const std::string top = rc::git_toplevel_of(RC_SOURCE_DIR);
	if (top.empty())
		t::skip("the source tree is not a git work tree");
	std::string err;
	CHECK(!rc::check_output_dir(top + "/recomp/gen-out", false, err));
	CHECK(!rc::check_output_dir(top + "/recomp/gen-out", true, err));
	CHECK(!rc::check_output_dir(top + "/work/x", true, err));
	CHECK(!rc::check_output_dir(top + "/build/x", false, err));
	CHECK(rc::check_output_dir(top + "/build/x", true, err));
	CHECK(rc::check_output_dir(top + "/test-out/x", true, err));
	CHECK(!rc::check_output_dir(top + "/build", true, err));
	CHECK(!rc::check_output_dir(top + "/build/../recomp/x", true, err));
	// The exception also needs the input under the same build/ or test-out/: a game ELF is
	// never inside a work tree, so it can never use the exception.
	CHECK(rc::check_paths(top + "/build/f/program.elf", top + "/build/x", true, err));
	CHECK(rc::check_paths(top + "/test-out/f/program.elf", top + "/build/x", true, err));
	CHECK(!rc::check_paths(top + "/recomp/program.elf", top + "/build/x", true, err));
	CHECK(!rc::check_paths(top + "/build/../work/program.elf", top + "/build/x", true, err));
	CHECK(!rc::check_paths("/nonexistent-rc-test/program.elf", top + "/build/x", true, err));
	CHECK(!rc::check_paths(top + "/build/f/program.elf", top + "/recomp/x", true, err));

	// The CLI refuses before writing anything.
	const std::string dir = rcpipe::work_dir("cli_policy");
	const std::string elf = dir + "/program.elf";
	REQUIRE(rcpipe::write_file(elf, small_elf()));
	const std::string inside = top + "/recomp/rc-refusal-test-output";
	std::string out;
	CHECK_EQ(sh(std::string("'") + RC_CODEGEN_EXE + "' --elf '" + elf + "' --out '" + inside + "' --fixture-output", out), 2);
	CHECK(!fs::exists(inside));
	CHECK_EQ(sh(std::string("'") + RC_CODEGEN_EXE + "' --elf '" + elf + "' --out '" + dir + "/gen'", out), 2);
	CHECK(!fs::exists(dir + "/gen"));

	// An input outside the work tree with --fixture-output and an output under build/: refused.
	std::error_code ec;
	const fs::path outside = fs::temp_directory_path(ec) / "rc-fixture-input-test";
	if (!ec && rc::git_toplevel_of(outside.string()).empty()) {
		fs::create_directories(outside, ec);
		const std::string elf2 = (outside / "program.elf").string();
		REQUIRE(rcpipe::write_file(elf2, small_elf()));
		const std::string gen2 = top + "/build/rc-refusal-fixture-input";
		fs::remove_all(gen2, ec);
		CHECK_EQ(sh(std::string("'") + RC_CODEGEN_EXE + "' --elf '" + elf2 + "' --out '" + gen2 + "' --fixture-output", out), 2);
		CHECK_MSG(out.find("not under the build/ or test-out/ folder") != std::string::npos, out);
		CHECK(!fs::exists(gen2));
		fs::remove_all(outside, ec);
	}
}

RC_TEST(tools, determinism_and_identity)
{
	const std::vector<std::uint8_t> bytes = small_elf();
	rc::ElfImage elf;
	std::string err;
	REQUIRE(rc::load_elf(bytes, elf, err));
	rc::TranslateResult r1, r2, r3;
	rc::TranslateOptions opt;
	REQUIRE(rc::translate(elf, opt, r1, err));
	REQUIRE(rc::translate(elf, opt, r2, err));
	REQUIRE(r1.files.size() == r2.files.size());
	for (std::size_t k = 0; k < r1.files.size(); ++k)
		CHECK(r1.files[k].text == r2.files[k].text);
	CHECK(r1.elf_sha256 == rc::sha256(bytes.data(), bytes.size()));
	opt.analyze.extra_entries.push_back(0x00100010u);
	REQUIRE(rc::translate(elf, opt, r3, err));
	CHECK(r3.config_sha256 != r1.config_sha256);
	CHECK(r3.elf_sha256 == r1.elf_sha256);
}

RC_TEST(tools, sha256_vectors)
{
	const auto e = rc::sha256("", 0);
	CHECK_EQ(rc::hex(e.data(), 32), std::string("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
	const auto a = rc::sha256("abc", 3);
	CHECK_EQ(rc::hex(a.data(), 32), std::string("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
	std::string m(1000000, 'a');
	const auto mil = rc::sha256(m.data(), m.size());
	CHECK_EQ(rc::hex(mil.data(), 32), std::string("cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"));
}

RC_TEST(tools, elf_loader)
{
	rc::ElfImage elf;
	std::string err;
	std::vector<std::uint8_t> b = small_elf();
	REQUIRE(rc::load_elf(b, elf, err));
	CHECK_EQ(elf.entry, 0x00100000u);
	CHECK_EQ(elf.segments.size(), 1u);
	std::uint32_t w = 0;
	CHECK(elf.read32(0x00100000u, w));
	CHECK_EQ(w, 0x24100001u);  // addiu s0, zero, 1
	CHECK(!elf.read32(0x00200000u, w));
	CHECK(elf.is_text(0x00100000u));

	std::vector<std::uint8_t> bad = b;
	bad[18] = 3;  // EM_386
	CHECK(!rc::load_elf(bad, elf, err));
	bad = b;
	bad[16] = 0x80;  // e_type 0xFF80: an IRX
	bad[17] = 0xFF;
	CHECK(!rc::load_elf(bad, elf, err));
	bad = b;
	bad[4] = 2;  // ELFCLASS64
	CHECK(!rc::load_elf(bad, elf, err));
	CHECK(!rc::load_elf(std::vector<std::uint8_t>(10, 0), elf, err));

	// .bss: memsz past filesz reads as zero.
	const auto words = to_bytes({0x03E00008u, 0u});
	const auto bss = make_elf(0x00100000u, {ElfSeg{0x00100000u, words, 64, 7}});
	REQUIRE(rc::load_elf(bss, elf, err));
	CHECK(elf.read32(0x00100030u, w));
	CHECK_EQ(w, 0u);
}

// One unit never holds more than one aligned 16 KiB window; a program longer than that spans
// units and still runs.
RC_TEST(tools, unit_cap)
{
	Asm a;
	for (int k = 0; k < 4500; ++k)
		a.addiu(s0, s0, 1);
	a.jr(ra);
	a.nop();
	rcpipe::Build b;
	REQUIRE(rcpipe::build("unit_cap", make_elf(0x00100000u, {ElfSeg{0x00100000u, to_bytes(a.finish())}}),
	                    rc::TranslateOptions{}, b));
	CHECK_EQ(b.tr->prog.units().size(), 2u);
	for (const auto &u : b.tr->prog.units()) {
		CHECK(u.second.size() <= rc::kUnitBytes / 4);
		CHECK_EQ(rc::unit_window(u.second.front()), rc::unit_window(u.second.back()));
	}
	rcpipe::Run r;
	REQUIRE(rcpipe::run(b, RcRunConfig{}, r));
	CHECK_EQ(r.res.reason, RC_RUN_RETURN);
	CHECK_EQ(r.ctx.gpr[s0].lo, 4500u);
	CHECK_EQ(r.res.cycles8, 4500u * 8u + 16u);
}

// rc-codegen bakes its view of rc_abi.h into _Static_asserts: a module compiled against a
// different layout does not build ("Conformance").
RC_TEST(tools, abi_conformance)
{
	rcpipe::Build b;
	REQUIRE(rcpipe::build("abi_ok", small_elf(), rc::TranslateOptions{}, b));
	const std::string hdr = rcpipe::read_text(b.gen_dir + "/rc_module.h");
	std::size_t asserts = 0;
	for (std::size_t p = hdr.find("_Static_assert"); p != std::string::npos; p = hdr.find("_Static_assert", p + 1))
		++asserts;
	CHECK(asserts >= 45);

	// The same generated C against a copy of the headers with one field added.
	const std::string dir = rcpipe::work_dir("abi_drift");
	fs::copy(std::string(RC_SOURCE_DIR) + "/include", dir + "/include", fs::copy_options::recursive);
	std::string abi = rcpipe::read_text(dir + "/include/rc_abi.h");
	const std::string anchor = "\tuint32_t sa;";
	const std::size_t at = abi.find(anchor);
	REQUIRE(at != std::string::npos);
	abi.insert(at, "\tuint32_t drift;\n");
	REQUIRE(rcpipe::write_file(dir + "/include/rc_abi.h", std::vector<std::uint8_t>(abi.begin(), abi.end())));
	std::string out;
	const std::string cmd = std::string("'") + RC_MODULE_CC + "' " + rcpipe::kModuleFlags + " -I'" + dir +
	                        "/include' -I'" + b.gen_dir + "' -o '" + dir + "/module.so' '" + b.gen_dir + "/rc_module.c'";
	CHECK(sh(cmd, out) != 0);
	CHECK_MSG(out.find("rc_abi.h differs from rc-codegen") != std::string::npos, out);
}

namespace {

std::vector<std::string> assert_lines(const std::string &text)
{
	std::vector<std::string> v;
	std::size_t pos = 0;
	while (pos < text.size()) {
		const std::size_t nl = text.find('\n', pos);
		const std::string ln = text.substr(pos, (nl == std::string::npos ? text.size() : nl) - pos);
		pos = nl == std::string::npos ? text.size() : nl + 1;
		if (ln.compare(0, 15, "_Static_assert(") == 0)
			v.push_back(ln);
	}
	return v;
}

// The value of a "key: flags" line of recomp/module_flags.txt, read here at run time.
std::string flag_line(const std::string &key)
{
	const std::string text = rcpipe::read_text(std::string(RC_SOURCE_DIR) + "/module_flags.txt");
	const std::string want = "\n" + key + ":";
	const std::size_t at = text.find(want);
	if (at == std::string::npos)
		return "";
	std::size_t b = at + want.size();
	while (b < text.size() && text[b] == ' ')
		++b;
	return text.substr(b, text.find('\n', b) - b);
}

}  // namespace

// The hosts compile the module's ABI asserts too: recomp/include/rc_abi_layout.h is exactly what
// rc-codegen --print-abi-asserts prints (the same lines as every rc_module.h, from one function),
// and every host includes it (4.10 item 4): each source of kHosts compiles
// against the real headers and stops at an assert of rc_abi_layout.h against a copy of them with
// one field added to rc_abi.h. A new host (the runtime, N3) joins kHosts.
RC_TEST(tools, abi_layout_current)
{
	const std::string checked_in = std::string(RC_SOURCE_DIR) + "/include/rc_abi_layout.h";
	std::string out;
	REQUIRE(sh(std::string("'") + RC_CODEGEN_EXE + "' --print-abi-asserts", out) == 0);
	CHECK_MSG(out == rcpipe::read_text(checked_in),
	          checked_in << " differs from rc-codegen --print-abi-asserts; regenerate it with\n"
	                     << "  build/recomp/rc-codegen --print-abi-asserts > recomp/include/rc_abi_layout.h");
	CHECK(out.find(rc::marker_line()) == std::string::npos);
	CHECK(out.find("SPDX-License-Identifier: GPL-3.0-or-later") != std::string::npos);

	rcpipe::Build b;
	REQUIRE(rcpipe::build("abi_layout", small_elf(), rc::TranslateOptions{}, b));
	const std::vector<std::string> module = assert_lines(rcpipe::read_text(b.gen_dir + "/rc_module.h"));
	const std::vector<std::string> host = assert_lines(out);
	CHECK_EQ(module.size(), 61u);  // ABI v1: 60 offsets and sizes (translator 0.5.0), and the version
	CHECK(module == host);

	struct Host {
		const char *src;                      // under the repository root
		std::vector<const char *> includes;   // its own include folders besides recomp/include
	};
	const std::vector<Host> kHosts = {
		{"recomp/tests/runner/rc_run.c", {"recomp/tests/runner"}},
		{"tests/oracle/rc_trace_run.c", {"tests/oracle", "recomp/tests/runner"}},
	};
	const std::string root = fs::path(RC_SOURCE_DIR).parent_path().string();
	const std::string drift = rcpipe::work_dir("abi_layout_hosts");
	fs::copy(std::string(RC_SOURCE_DIR) + "/include", drift + "/include", fs::copy_options::recursive);
	std::string abi = rcpipe::read_text(drift + "/include/rc_abi.h");
	const std::size_t at = abi.find("\tuint32_t sa;");
	REQUIRE(at != std::string::npos);
	abi.insert(at, "\tuint32_t drift;\n");
	REQUIRE(rcpipe::write_file(drift + "/include/rc_abi.h", std::vector<std::uint8_t>(abi.begin(), abi.end())));
	std::size_t hosts = 0;
	for (const Host &h : kHosts) {
		if (!fs::exists(root + "/" + h.src))
			continue;  // tests/oracle is not in the public source snapshot
		++hosts;
		auto compile = [&](const std::string &include, std::string &log) {
			std::string cmd = std::string("'") + RC_MODULE_CC + "' -std=c11 -fsyntax-only -I'" + include + "'";
			for (const char *inc : h.includes)
				cmd += " -I'" + root + "/" + inc + "'";
			return sh(cmd + " '" + root + "/" + h.src + "'", log);
		};
		std::string log;
		CHECK_MSG(compile(std::string(RC_SOURCE_DIR) + "/include", log) == 0, h.src << ":\n" << log);
		CHECK_MSG(compile(drift + "/include", log) != 0 && log.find("rc_abi_layout.h:") != std::string::npos &&
		              log.find("rc_abi.h differs from rc-codegen") != std::string::npos,
		          h.src << " compiles against a changed rc_abi.h without stopping at rc_abi_layout.h:\n" << log);
	}
	std::printf("  %zu asserts in rc_module.h and rc_abi_layout.h; %zu hosts stop at them on a changed rc_abi.h\n",
	            host.size(), hosts);
	CHECK(hosts >= 1);
}

// --print-cflags prints module_flags.txt's "module" line, plus "module-x86_64" for x86_64, and
// the translator's design notes (where the tree has them) show both lines as they are.
RC_TEST(tools, print_cflags)
{
	const std::string module = flag_line("module"), x86 = flag_line("module-x86_64");
	REQUIRE(!module.empty() && !x86.empty());
	CHECK_EQ(module, std::string(RC_MF_MODULE));
	std::string generic, x86_64, aarch64, out;
	CHECK_EQ(sh(std::string("'") + RC_CODEGEN_EXE + "' --print-cflags generic", generic), 0);
	CHECK_EQ(sh(std::string("'") + RC_CODEGEN_EXE + "' --print-cflags x86_64", x86_64), 0);
	CHECK_EQ(sh(std::string("'") + RC_CODEGEN_EXE + "' --print-cflags aarch64", aarch64), 0);
	CHECK_EQ(generic, module + "\n");
	CHECK_EQ(x86_64, module + " " + x86 + "\n");
	const std::string a64 = flag_line("module-aarch64");
	CHECK_EQ(aarch64, module + (a64.empty() ? "" : " " + a64) + "\n");
	CHECK_EQ(sh(std::string("'") + RC_CODEGEN_EXE + "' --print-cflags mips", out), 2);
	CHECK_EQ(sh(std::string("'") + RC_CODEGEN_EXE + "' --print-cflags", out), 2);
	const std::string doc = rcpipe::read_text(std::string(RC_SOURCE_DIR) + "/../docs/dev/TRANSLATOR.md");
	if (!doc.empty()) {  // the public source snapshot has no design notes
		CHECK_MSG(doc.find("\n" + generic) != std::string::npos, "TRANSLATOR.md 4.7 lacks the line " << generic);
		CHECK_MSG(doc.find("\n" + x86_64) != std::string::npos, "TRANSLATOR.md 4.7 lacks the line " << x86_64);
	}
}

// recomp/module_flags.txt is the only copy of the module flags: their core sequence appears in no
// other file under recomp/, scripts/ or tests/ (host flags such as the oracle's lone
// -ffp-contract=off do not hold it). The pattern is built from two parts, so this source does not
// hold it either.
RC_TEST(tools, flags_single_source)
{
	const std::string needle = std::string("-fno-builtin") + " -fno-strict-aliasing";
	const fs::path root = fs::path(RC_SOURCE_DIR).parent_path();
	std::set<std::string> found;
	std::size_t files = 0;
	for (const char *top : {"recomp", "scripts", "tests"}) {
		std::error_code ec;
		if (!fs::exists(root / top) && std::string(top) == "tests")
			continue;  // not in the public source snapshot
		for (fs::recursive_directory_iterator it(root / top, fs::directory_options::skip_permission_denied, ec), end;
		     it != end; it.increment(ec)) {
			if (ec)
				break;
			if (!it->is_regular_file(ec) || it->is_symlink(ec))
				continue;
			++files;
			if (rcpipe::read_text(it->path().string()).find(needle) != std::string::npos)
				found.insert(fs::relative(it->path(), root).generic_string());
		}
		CHECK_MSG(!ec, top << ": " << ec.message());
	}
	CHECK(files > 50);  // the walk found the trees (about 100 files in the public snapshot)
	CHECK_MSG(found == std::set<std::string>{"recomp/module_flags.txt"}, [&] {
		std::string all;
		for (const std::string &f : found)
			all += " " + f;
		return "the module flags appear in:" + all + " (keep them in recomp/module_flags.txt only)";
	}());
	std::printf("  %zu files under recomp/, scripts/, tests/; the module flags only in recomp/module_flags.txt\n", files);
}

// --print-native-ops prints the decoder's ops that emitted_natively() accepts (decoder.emitted_set),
// by name, once each, in the decoder's order: the list a coverage gate compares with the ops a
// test run executed.
RC_TEST(tools, print_native_ops)
{
	std::string out, want;
	std::size_t n = 0;
	for (std::size_t k = 0; k < rc::kOpCount; ++k)
		if (rc::emitted_natively(static_cast<rc::Op>(k))) {
			want += std::string(rc::name(static_cast<rc::Op>(k))) + "\n";
			++n;
		}
	REQUIRE(sh(std::string("'") + RC_CODEGEN_EXE + "' --print-native-ops", out) == 0);
	CHECK_EQ(out, want);
	std::set<std::string> names;
	std::size_t lines = 0;
	for (std::size_t p = 0, q; (q = out.find('\n', p)) != std::string::npos; p = q + 1) {
		names.insert(out.substr(p, q - p));
		++lines;
	}
	CHECK_EQ(lines, n);
	CHECK_EQ(names.size(), n);  // each name once
	CHECK_EQ(n, static_cast<std::size_t>(387));  // EE 123, COP0 13, FPU 34, MMI 87, VU0 130
	CHECK(names.count("ADDIU") == 1 && names.count("TLBP") == 1 && names.count("ADD_S") == 1);
	CHECK(names.count("PMFHL") == 1 && names.count("SYNC") == 1);
	CHECK(names.count("LQC2") == 1 && names.count("VCALLMSR") == 1 && names.count("VRXOR") == 1);
	CHECK(names.count("VADD") == 1 && names.count("VOPMSUB") == 1 && names.count("VABS") == 1);
	CHECK(names.count("VDIV") == 1 && names.count("VCLIPw") == 1 && names.count("VFTOI15") == 1);
	CHECK(names.count("Unknown") == 0 && names.count("COP2_Unknown") == 0);
	std::printf("  %zu natively emitted ops listed\n", n);
}
