// SPDX-License-Identifier: GPL-3.0-or-later
//
// Tests of the MMI slice, group "mmi". Everything runs on our
// own instruction words and on ARMSX2's console tables; no game file is involved (H1, H2).
//
// Two layers:
// - Statements. The test lists MMI instruction words (all 87 MMI instructions, register
//   aliasing variants, every sa of the shifts and of PMFHL/PMTHL), asks emit_mmi.h for each
//   one's C statement and compiles them into an "exec" library (one switch case per word) with
//   the fixed module flags, once per backend: -DRC_SIMD=0 (the scalar reference), -msse4.1 (on
//   an x86-64 host with SSE4.1) and the compiler's default. The console rows, a model of the
//   HI/LO moves and pseudo-random states then run through every library in process (dlopen).
// - Programs. The console rows as programs of our assembler (LQ the operands, preset HI/LO with
//   MTHI/MTLO/MTHI1/MTLO1, the MMI instruction, SQ and SD the results), translated by
//   rc-codegen and run in rc_run once per backend: the emitter's code around each statement
//   (costs, LQ/SQ, the loop) is checked as well.
//
// ARMSX2's tables (RC_ARMSX2_DIR, an ARMSX2 checkout with its tests/), read as text:
//   tests/ctest/core/recompilers/autocases.h     kAutoCases (1743 rd rows), kAutoHlCases (422
//       HI/LO rows) and the HI/LO presets; generated from the ps2autotests .expected captures
//       made on a real PS2
//   tests/ctest/core/recompilers/autocases_sa.h  kSaCases (148 rows: MTSA/MTSAB/MTSAH, MFSA,
//       QFSRV), a first-party capture on a real PS2
// They are applied as ARMSX2's ee_mmi_console_conformance_tests.cpp and
// ee_sa_perf_console_conformance_tests.cpp apply them: rd = op(rs, rt) with rd preset, sa & 0x1F
// for the shift forms, HI/LO preset for the HI/LO rows, rd compared only for the three-register
// HI/LO forms.
//
// The raw captures (mmi.ps2autotests; RC_PS2AUTOTESTS_DIR in the environment, a checkout of
// ps2autotests): every row of autocases.h must appear verbatim in
// tests/cpu/ee_simd/*.expected, and the HI/LO move rows there (PMFHI, PMFLO, PMTHI, PMTLO, PMFHL.*,
// PMTHL.LW), which autocases.h leaves out, run through every backend. Only the .expected text
// files are read; the test programs (ELF) are not opened.
//
// NEON (mmi.neon): the same statements compiled for aarch64 (clang --target=aarch64-linux-gnu),
// linked with mmi_qemu_main.c and run under qemu-aarch64 when it is installed.
#include <dlfcn.h>
#include <unistd.h>

#include <cctype>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "codegen/emit_c.h"
#include "codegen/emit_mmi.h"
#include "support/mips_asm.h"
#include "support/pipeline.h"
#include "support/test.h"

using rc::Insn;
using rc::Op;
using rc::Unit;

namespace {

std::string fmt(const char *f, ...) __attribute__((format(printf, 1, 2)));
std::string fmt(const char *f, ...)
{
	char buf[512];
	va_list ap;
	va_start(ap, f);
	std::vsnprintf(buf, sizeof buf, f, ap);
	va_end(ap);
	return buf;
}

std::string quote(const std::string &s) { return "'" + s + "'"; }

std::string lower(std::string s)
{
	for (char &ch : s)
		ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
	return s;
}

rc_u128 u128(std::uint64_t lo, std::uint64_t hi)
{
	rc_u128 v{};
	v.lo = lo;
	v.hi = hi;
	return v;
}

rc_u128 words(const std::uint32_t w[4])
{
	return u128(w[0] | (std::uint64_t{w[1]} << 32), w[2] | (std::uint64_t{w[3]} << 32));
}

bool eq(const rc_u128 &a, const rc_u128 &b) { return a.lo == b.lo && a.hi == b.hi; }

std::string show(const rc_u128 &v) { return fmt("%016llX:%016llX", (unsigned long long)v.hi, (unsigned long long)v.lo); }

// ---- encodings ------------------------------------------------------------------------------

// Every MMI instruction and the word that encodes it with zero register fields. sa_field: the
// instruction is in the MMI table itself (funct), so bits 6-10 are its sa; in MMI0-MMI3 they
// select the instruction.
struct Enc {
	std::uint32_t base;
	bool sa_field;
};

const std::map<Op, Enc> &encodings()
{
	static const std::map<Op, Enc> m = [] {
		std::map<Op, Enc> out;
		for (unsigned f = 0; f < 64; ++f) {
			const bool sub = f == 8 || f == 9 || f == 40 || f == 41;
			for (unsigned s = 0; s < (sub ? 32u : 1u); ++s) {
				const std::uint32_t w = (28u << 26) | (s << 6) | f;
				const Op op = rc::decode(w);
				if (rc::info(op).unit == Unit::MMI && !out.count(op))
					out[op] = Enc{w, !sub};
			}
		}
		return out;
	}();
	return m;
}

std::uint32_t encode(Op op, unsigned rd, unsigned rs, unsigned rt, unsigned sa)
{
	const Enc &e = encodings().at(op);
	return e.base | ((rs & 31u) << 21) | ((rt & 31u) << 16) | ((rd & 31u) << 11) | (e.sa_field ? (sa & 31u) << 6 : 0u);
}

bool uses_sa(Op op)
{
	return op == Op::PSLLH || op == Op::PSRLH || op == Op::PSRAH || op == Op::PSLLW || op == Op::PSRLW ||
	       op == Op::PSRAW || op == Op::PMFHL || op == Op::PMTHL;
}

Op op_by_name(const std::string &name)
{
	for (const auto &e : encodings())
		if (lower(rc::info(e.first).name) == name)
			return e.first;
	return Op::Unknown;
}

// ---- the exec list: one statement per word ---------------------------------------------------

struct Item {
	Op op;
	unsigned rd, rs, rt, sa;
	std::uint32_t word;
};

// Register variants (rd, rs, rt): distinct, rd = rs, rd = rt, all equal, $zero sources, rd =
// $zero, swapped sources.
const unsigned kVariants[][3] = {{3, 1, 2}, {1, 1, 2}, {2, 1, 2}, {1, 1, 1}, {3, 0, 2}, {3, 1, 0}, {0, 1, 2}, {3, 2, 1}};

const std::vector<Item> &items()
{
	static const std::vector<Item> v = [] {
		std::vector<Item> out;
		for (const auto &e : encodings()) {
			const Op op = e.first;
			for (const auto &r : kVariants) {
				const bool canon = r[0] == 3 && r[1] == 1 && r[2] == 2;
				for (unsigned sa = 0; sa < (uses_sa(op) ? 32u : 1u); ++sa)
					if (canon || sa == 0 || sa == 1 || sa == 4 || sa == 5 || sa == 15 || sa == 16 || sa == 31)
						out.push_back(Item{op, r[0], r[1], r[2], sa, encode(op, r[0], r[1], r[2], sa)});
			}
		}
		return out;
	}();
	return v;
}

int find_item(Op op, unsigned rd, unsigned rs, unsigned rt, unsigned sa)
{
	const std::vector<Item> &v = items();
	for (std::size_t k = 0; k < v.size(); ++k)
		if (v[k].op == op && v[k].rd == rd && v[k].rs == rs && v[k].rt == rt && v[k].sa == sa)
			return static_cast<int>(k);
	return -1;
}

std::string exec_source()
{
	const std::vector<Item> &v = items();
	std::string s = "/* MMI statements of recomp/tests/mmi/test_mmi.cpp: our own instruction words. */\n";
	s += "#include \"rc_helpers/rc_helpers.h\"\n#include \"rc_helpers/mmi.h\"\n\n";
	s += "#if defined(RC_MMI_EXPECT_SIMD) && RC_SIMD != RC_MMI_EXPECT_SIMD\n#error \"unexpected RC_SIMD backend\"\n#endif\n";
	s += "#ifndef RC_MMI_EXEC_NAME\n#define RC_MMI_EXEC_NAME rc_mmi_exec\n#endif\n";
	s += "#define RC_MMI_EXPORT __attribute__((visibility(\"default\")))\n\n";
	s += "RC_MMI_EXPORT void RC_MMI_EXEC_NAME(RcEe *c, unsigned k);\n";
	s += "RC_MMI_EXPORT void RC_MMI_EXEC_NAME(RcEe *c, unsigned k)\n{\n\tswitch (k) {\n";
	for (std::size_t k = 0; k < v.size(); ++k)
		s += fmt("\tcase %zuu: /* %s */ %s break;\n", k, rc::disasm(Insn(0, v[k].word)).c_str(),
		         rc::mmi_statement(Insn(0, v[k].word)).c_str());
	s += "\tdefault: break;\n\t}\n}\n\n";
	s += "#ifdef RC_MMI_HOST\n#include \"mmi_selftest.h\"\n";
	s += "RC_MMI_EXPORT int rc_mmi_backend(void);\nRC_MMI_EXPORT int rc_mmi_backend(void) { return RC_SIMD; }\n";
	s += "RC_MMI_EXPORT unsigned rc_mmi_count(void);\n";
	s += fmt("RC_MMI_EXPORT unsigned rc_mmi_count(void) { return %zuu; }\n", v.size());
	s += "static RcEe rc_st_a, rc_st_b, rc_st_base;\n";
	s += "RC_MMI_EXPORT uint64_t rc_mmi_digest(unsigned iters, uint64_t seed);\n";
	s += "RC_MMI_EXPORT uint64_t rc_mmi_digest(unsigned iters, uint64_t seed)\n{\n\tunsigned m, f;\n";
	s += fmt("\treturn rc_mmi_selftest(RC_MMI_EXEC_NAME, 0, %zuu, iters, seed, &rc_st_a, &rc_st_b, &rc_st_base, &m, &f);\n}\n",
	         v.size());
	s += "#endif\n";
	return s;
}

bool write_text(const std::string &path, const std::string &text)
{
	std::ofstream o(path, std::ios::binary | std::ios::trunc);
	o << text;
	return static_cast<bool>(o);
}

std::string include_flags()
{
	return " -I" + quote(std::string(RC_SOURCE_DIR) + "/include") + " -I" + quote(std::string(RC_SOURCE_DIR) + "/tests/mmi");
}

// ---- exec libraries, one per backend -----------------------------------------------------------

using ExecFn = void (*)(RcEe *, unsigned);

struct Lib {
	std::string name, cflags, error;
	int want_backend = -1;
	void *handle = nullptr;
	ExecFn exec = nullptr;
	int (*backend)() = nullptr;
	unsigned (*count)() = nullptr;
	std::uint64_t (*digest)(unsigned, std::uint64_t) = nullptr;
};

bool host_has_sse41()
{
#if defined(__x86_64__)
	return __builtin_cpu_supports("sse4.1");
#else
	return false;
#endif
}

int host_default_backend()
{
#if defined(__aarch64__)
	return 2;
#else
	return 0;  // x86-64 without -msse4.1: the scalar reference (simd128.h)
#endif
}

void build_lib(Lib &lib)
{
	const std::string dir = rcpipe::work_dir("mmi_exec_" + lib.name);
	const std::string src = dir + "/exec.c", so = dir + "/exec.so", log = dir + "/cc.log";
	if (!write_text(src, exec_source())) {
		lib.error = "cannot write " + src;
		return;
	}
	const std::string cmd = quote(RC_MODULE_CC) + " " + rcpipe::kModuleFlags + " -DRC_MMI_HOST " + lib.cflags +
	                        include_flags() + " -o " + quote(so) + " " + quote(src) + " > " + quote(log) + " 2>&1";
	if (std::system(cmd.c_str()) != 0) {
		lib.error = "exec compile failed: " + cmd + "\n" + rcpipe::read_text(log).substr(0, 4000);
		return;
	}
	lib.handle = dlopen(so.c_str(), RTLD_NOW | RTLD_LOCAL);
	if (lib.handle == nullptr) {
		lib.error = std::string("dlopen: ") + dlerror();
		return;
	}
	lib.exec = reinterpret_cast<ExecFn>(dlsym(lib.handle, "rc_mmi_exec"));
	lib.backend = reinterpret_cast<int (*)()>(dlsym(lib.handle, "rc_mmi_backend"));
	lib.count = reinterpret_cast<unsigned (*)()>(dlsym(lib.handle, "rc_mmi_count"));
	lib.digest = reinterpret_cast<std::uint64_t (*)(unsigned, std::uint64_t)>(dlsym(lib.handle, "rc_mmi_digest"));
	if (!lib.exec || !lib.backend || !lib.count || !lib.digest)
		lib.error = "exec library lacks a symbol";
}

// libs()[0] is always the scalar reference.
std::vector<Lib> &libs()
{
	static std::vector<Lib> v = [] {
		std::vector<Lib> out;
		out.push_back(Lib{"scalar", "-DRC_SIMD=0", "", 0});
		if (host_has_sse41())
			out.push_back(Lib{"sse41", "-msse4.1", "", 1});
		out.push_back(Lib{"default", "", "", host_default_backend()});
		for (Lib &l : out)
			build_lib(l);
		return out;
	}();
	return v;
}

bool libs_ok()
{
	bool ok = true;
	for (const Lib &l : libs())
		if (!l.error.empty()) {
			t::fail(__FILE__, __LINE__, l.name + ": " + l.error);
			ok = false;
		}
	return ok;
}

// A state with the registers the statements touch; everything else zero.
struct State {
	rc_u128 g[4];
	rc_u128 hi, lo;
	std::uint32_t sa;
};

State run(const Lib &lib, int k, const State &in)
{
	RcEe c{};
	for (unsigned r = 0; r < 4; ++r)
		c.gpr[r] = in.g[r];
	c.hi = in.hi;
	c.lo = in.lo;
	c.sa = in.sa;
	lib.exec(&c, static_cast<unsigned>(k));
	State out{};
	for (unsigned r = 0; r < 4; ++r)
		out.g[r] = c.gpr[r];
	out.hi = c.hi;
	out.lo = c.lo;
	out.sa = c.sa;
	return out;
}

bool same(const State &a, const State &b)
{
	for (unsigned r = 0; r < 4; ++r)
		if (!eq(a.g[r], b.g[r]))
			return false;
	return eq(a.hi, b.hi) && eq(a.lo, b.lo) && a.sa == b.sa;
}

std::string show(const State &s)
{
	return "r1=" + show(s.g[1]) + " r2=" + show(s.g[2]) + " r3=" + show(s.g[3]) + " hi=" + show(s.hi) +
	       " lo=" + show(s.lo) + fmt(" sa=%u", s.sa);
}

// Pseudo-random states that favour edge values (as mmi_selftest.h does).
struct Rng {
	std::uint64_t s;
	std::uint64_t next()
	{
		s ^= s >> 12;
		s ^= s << 25;
		s ^= s >> 27;
		return s * 0x2545F4914F6CDD1Dull;
	}
	std::uint32_t word()
	{
		static const std::uint32_t edge[] = {0u, 1u, 0xFFFFFFFFu, 0x7FFFFFFFu, 0x80000000u, 0x00007FFFu, 0x00008000u,
		                                     0xFFFF8000u, 0x0000FFFFu, 0x7F7F7F7Fu, 0x80808080u, 0x00FF00FFu,
		                                     0x80008000u, 0x7FFF7FFFu, 0x0000001Fu, 0x00000020u};
		const std::uint64_t r = next();
		return (r & 1u) ? edge[(r >> 1) % (sizeof edge / sizeof edge[0])] : static_cast<std::uint32_t>(r >> 32);
	}
	rc_u128 reg()
	{
		std::uint32_t w[4] = {word(), word(), word(), word()};
		return words(w);
	}
	State state()
	{
		State s{};
		for (unsigned r = 1; r < 4; ++r)
			s.g[r] = reg();
		s.hi = reg();
		s.lo = reg();
		s.sa = static_cast<std::uint32_t>(next() & 15u);
		return s;
	}
};

// ---- ARMSX2's console tables --------------------------------------------------------------------

struct Tok {
	char kind;  // 's' string, 'n' number, 'i' identifier
	std::string text;
	std::uint64_t num;
};

std::vector<Tok> tokenize(const std::string &ln)
{
	std::vector<Tok> out;
	std::size_t i = 0;
	while (i < ln.size()) {
		const char ch = ln[i];
		const char nx = i + 1 < ln.size() ? ln[i + 1] : '\0';
		if (ch == '/' && nx == '/')
			break;
		if (ch == '"') {
			std::string s;
			for (++i; i < ln.size() && ln[i] != '"'; ++i) {
				if (ln[i] == '\\' && i + 1 < ln.size())
					++i;
				s += ln[i];
			}
			++i;
			out.push_back(Tok{'s', s, 0});
		} else if (std::isdigit(static_cast<unsigned char>(ch))) {
			char *end = nullptr;
			const std::uint64_t v = std::strtoull(ln.c_str() + i, &end, 0);
			i = static_cast<std::size_t>(end - ln.c_str());
			while (i < ln.size() && std::strchr("uUlL", ln[i]) != nullptr)
				++i;
			out.push_back(Tok{'n', "", v});
		} else if (std::isalpha(static_cast<unsigned char>(ch)) || ch == '_') {
			std::size_t j = i;
			while (j < ln.size() && (std::isalnum(static_cast<unsigned char>(ln[j])) || ln[j] == '_'))
				++j;
			out.push_back(Tok{'i', ln.substr(i, j - i), 0});
			i = j;
		} else {
			++i;
		}
	}
	return out;
}

struct RdRow {
	std::string op, label;
	int form = 0;
	std::uint32_t pre[4], rs[4], rt[4], sa = 0, rd[4];
};

struct HlRow {
	std::string op, label;
	int form = 0;
	std::uint32_t pre[4], rs[4], rt[4], rd[4];
	std::uint64_t hi = 0, hi1 = 0, lo = 0, lo1 = 0;
};

struct SaRow {
	std::string label, kind;
	std::uint32_t imm = 0;
	std::uint64_t rs = 0, mfsa = 0, q_lo = 0, q_hi = 0;
};

struct Tables {
	std::string error;  // empty: loaded
	std::vector<RdRow> rd;
	std::vector<HlRow> hl;
	std::vector<SaRow> sa;
	std::map<std::string, std::uint64_t> consts;
	std::uint64_t c(const char *name) const
	{
		auto it = consts.find(name);
		return it == consts.end() ? ~0ull : it->second;
	}
};

constexpr int kFormRRR = 0, kFormRR = 1, kFormShiftImm = 2, kFormShiftVar = 3, kFormRRRHL = 10, kFormRRHL = 11;

bool parse_table_file(const std::string &path, Tables &tab)
{
	std::ifstream in(path);
	if (!in) {
		tab.error = "cannot read " + path;
		return false;
	}
	std::string ln, array;
	while (std::getline(in, ln)) {
		if (ln.find("kAutoCases[] = {") != std::string::npos) {
			array = "rd";
			continue;
		}
		if (ln.find("kAutoHlCases[] = {") != std::string::npos) {
			array = "hl";
			continue;
		}
		if (ln.find("kSaCases[] = {") != std::string::npos) {
			array = "sa";
			continue;
		}
		if (ln.rfind("};", 0) == 0) {
			array.clear();
			continue;
		}
		const std::vector<Tok> tk = tokenize(ln);
		if (array.empty()) {
			// inline constexpr <type> <name> = <number>;
			if (tk.size() == 5 && tk[0].text == "inline" && tk[1].text == "constexpr" && tk[3].kind == 'i' &&
			    tk[4].kind == 'n')
				tab.consts[tk[3].text] = tk[4].num;
			continue;
		}
		if (tk.empty())
			continue;
		std::vector<std::string> str;
		std::vector<std::uint64_t> num;
		std::vector<std::string> ids;
		for (const Tok &x : tk)
			(x.kind == 's' ? str.push_back(x.text) : x.kind == 'n' ? num.push_back(x.num) : ids.push_back(x.text));
		auto take4 = [&](std::size_t at, std::uint32_t *w) {
			for (int j = 0; j < 4; ++j)
				w[j] = static_cast<std::uint32_t>(num[at + static_cast<std::size_t>(j)]);
		};
		if (array == "rd" && str.size() == 2 && num.size() == 18) {
			RdRow r;
			r.op = str[0];
			r.label = str[1];
			r.form = static_cast<int>(num[0]);
			take4(1, r.pre);
			take4(5, r.rs);
			take4(9, r.rt);
			r.sa = static_cast<std::uint32_t>(num[13]);
			take4(14, r.rd);
			tab.rd.push_back(r);
		} else if (array == "hl" && str.size() == 2 && num.size() == 21) {
			HlRow r;
			r.op = str[0];
			r.label = str[1];
			r.form = static_cast<int>(num[0]);
			take4(1, r.pre);
			take4(5, r.rs);
			take4(9, r.rt);
			take4(13, r.rd);
			r.hi = num[17];
			r.hi1 = num[18];
			r.lo = num[19];
			r.lo1 = num[20];
			tab.hl.push_back(r);
		} else if (array == "sa" && str.size() == 1 && ids.size() == 1 && num.size() == 5) {
			SaRow r;
			r.label = str[0];
			r.kind = ids[0];
			r.imm = static_cast<std::uint32_t>(num[0]);
			r.rs = num[1];
			r.mfsa = num[2];
			r.q_lo = num[3];
			r.q_hi = num[4];
			tab.sa.push_back(r);
		} else {
			tab.error = path + ": cannot parse row: " + ln.substr(0, 120);
			return false;
		}
	}
	return true;
}

const Tables &tables()
{
	static const Tables t = [] {
		Tables x;
		const std::string dir = RC_ARMSX2_DIR;
		if (dir.empty()) {
			x.error = "RC_ARMSX2_DIR is not set (ARMSX2's console tables)";
			return x;
		}
		const std::string rec = dir + "/tests/ctest/core/recompilers/";
		if (!parse_table_file(rec + "autocases.h", x) || !parse_table_file(rec + "autocases_sa.h", x))
			return x;
		if (x.rd.size() != x.c("kAutoCaseCount") || x.hl.size() != x.c("kAutoHlCaseCount") ||
		    x.sa.size() != x.c("kSaCaseCount"))
			x.error = fmt("row counts %zu/%zu/%zu differ from the tables' own counts", x.rd.size(), x.hl.size(),
			              x.sa.size());
		return x;
	}();
	return t;
}

const Tables &need_tables()
{
	const Tables &tab = tables();
	if (!tab.error.empty())
		t::skip(tab.error);
	return tab;
}

// The exec item of a console row: rd = $3, rs = $1 (the row's rs), rt = $2 (the row's rt).
// ARMSX2 encodes every two-register row as FN(kRd, kRt), so PLZCW, whose operand field is rs, reads
// the register that holds the row's rt (MipsEncode.h: PLZCW(rd, rs)): rs = $2 there.
int rd_item(const RdRow &r)
{
	const Op op = op_by_name(r.op);
	if (op == Op::PLZCW)
		return find_item(op, 3, 2, 1, 0);
	return op == Op::Unknown ? -1 : find_item(op, 3, 1, 2, r.form == kFormShiftImm ? (r.sa & 0x1Fu) : 0u);
}

State rd_state(const RdRow &r)
{
	State s{};
	s.g[1] = words(r.rs);
	s.g[2] = words(r.rt);
	s.g[3] = words(r.pre);
	s.hi = u128(0x1111111111111111ull, 0x2222222222222222ull);  // must not change
	s.lo = u128(0x3333333333333333ull, 0x4444444444444444ull);
	return s;
}

State hl_state(const Tables &tab, const HlRow &r)
{
	State s{};
	s.g[1] = words(r.rs);
	s.g[2] = words(r.rt);
	s.g[3] = words(r.pre);
	s.hi = u128(tab.c("kHiPre"), tab.c("kHi1Pre"));
	s.lo = u128(tab.c("kLoPre"), tab.c("kLo1Pre"));
	return s;
}

// Checks a HI/LO row's result; returns an empty string when it matches.
std::string hl_diff(const HlRow &r, const State &in, const State &out)
{
	std::string d;
	if (out.hi.lo != r.hi || out.hi.hi != r.hi1 || out.lo.lo != r.lo || out.lo.hi != r.lo1)
		d += " hi/lo " + show(out.hi) + " " + show(out.lo) +
		     fmt(" want %016llX:%016llX %016llX:%016llX", (unsigned long long)r.hi1, (unsigned long long)r.hi,
		         (unsigned long long)r.lo1, (unsigned long long)r.lo);
	const rc_u128 want = r.form == kFormRRRHL ? words(r.rd) : in.g[3];
	if (!eq(out.g[3], want))
		d += " rd " + show(out.g[3]) + " want " + show(want);
	return d;
}

std::uint32_t mtsa_rule(const SaRow &r)
{
	if (r.kind == "SA_MTSA")
		return static_cast<std::uint32_t>(r.rs) & 0xFu;
	if (r.kind == "SA_MTSAB")
		return (static_cast<std::uint32_t>(r.rs) ^ r.imm) & 0xFu;
	return ((static_cast<std::uint32_t>(r.rs) ^ r.imm) & 7u) << 1;
}

// ---- a model of the HI/LO moves, written from the EE Core Instruction Set Manual ----------------
// PMFHI, PMFLO, PMTHI, PMTLO, PMFHL (sa = fmt) and PMTHL (sa = fmt): the instructions without
// console rows. The manual gives each one as bit ranges of the 128-bit HI, LO, rs and rd; the
// helpers below name those ranges as 32-bit words (w0 = bits 31..0 ... w3 = bits 127..96). The
// scalar moves (MFHI/MFLO/MTHI/MTLO and the pipe-1 MFHI1/MFLO1/MTHI1/MTLO1) are not MMI-unit
// statements; the program layer uses MTHI/MTLO/MTHI1/MTLO1 to preset HI and LO.
//
// The manual defines PMFHL for fmt 0-4 (LW, UW, SLW, LH, SH) and PMTHL for fmt 0 (LW) only; for
// the other fmt values the translator leaves every register unchanged, and so does the model.

std::uint32_t word_of(const rc_u128 &v, unsigned i)
{
	const std::uint64_t d = i < 2 ? v.lo : v.hi;
	return static_cast<std::uint32_t>(d >> (32 * (i & 1u)));
}

rc_u128 from_words(std::uint32_t w0, std::uint32_t w1, std::uint32_t w2, std::uint32_t w3)
{
	return u128(std::uint64_t{w0} | (std::uint64_t{w1} << 32), std::uint64_t{w2} | (std::uint64_t{w3} << 32));
}

// Halfword k (bits 16k+15..16k) from eight 16-bit values.
rc_u128 from_halves(const std::uint16_t (&h)[8])
{
	std::uint64_t d[2] = {0, 0};
	for (unsigned k = 0; k < 8; ++k)
		d[k / 4] |= std::uint64_t{h[k]} << (16 * (k % 4));
	return u128(d[0], d[1]);
}

// PMFHL.SH: a 32-bit word as a signed value, saturated to the signed halfword range.
std::uint16_t sat_half(std::uint32_t w)
{
	const std::int32_t v = static_cast<std::int32_t>(w);
	if (v > 32767)
		return 0x7FFFu;
	if (v < -32768)
		return 0x8000u;
	return static_cast<std::uint16_t>(w);
}

// PMFHL.SLW: one doubleword lane, HI word || LO word as a signed 64-bit value, saturated to the
// signed word range and sign-extended to 64 bits.
std::uint64_t sat_word_lane(std::uint32_t hi_word, std::uint32_t lo_word)
{
	const std::int64_t v = static_cast<std::int64_t>((std::uint64_t{hi_word} << 32) | lo_word);
	if (v > 0x7FFFFFFFLL)
		return 0x000000007FFFFFFFull;
	if (v < -0x80000000LL)
		return 0xFFFFFFFF80000000ull;
	return static_cast<std::uint64_t>(static_cast<std::int64_t>(static_cast<std::int32_t>(lo_word)));
}

State model_move(Op op, unsigned sa, const State &in)
{
	State s = in;
	const rc_u128 &hi = in.hi, &lo = in.lo, &rs = in.g[1];
	rc_u128 &rd = s.g[3];
	switch (op) {
	case Op::PMFHI: rd = hi; break;  // rd <- HI
	case Op::PMFLO: rd = lo; break;  // rd <- LO
	case Op::PMTHI: s.hi = rs; break;  // HI <- rs
	case Op::PMTLO: s.lo = rs; break;  // LO <- rs
	case Op::PMTHL:
		// LW: LO.w0 <- rs.w0, HI.w0 <- rs.w1, LO.w2 <- rs.w2, HI.w2 <- rs.w3; w1 and w3 keep.
		if (sa == 0) {
			s.lo = from_words(word_of(rs, 0), word_of(lo, 1), word_of(rs, 2), word_of(lo, 3));
			s.hi = from_words(word_of(rs, 1), word_of(hi, 1), word_of(rs, 3), word_of(hi, 3));
		}
		break;
	case Op::PMFHL:
		if (sa == 0) {  // LW: the even words, LO then HI
			rd = from_words(word_of(lo, 0), word_of(hi, 0), word_of(lo, 2), word_of(hi, 2));
		} else if (sa == 1) {  // UW: the odd words, LO then HI
			rd = from_words(word_of(lo, 1), word_of(hi, 1), word_of(lo, 3), word_of(hi, 3));
		} else if (sa == 2) {  // SLW
			rd = u128(sat_word_lane(word_of(hi, 0), word_of(lo, 0)), sat_word_lane(word_of(hi, 2), word_of(lo, 2)));
		} else if (sa == 3) {  // LH: the low halfword of every word, LO.w0 LO.w1 HI.w0 HI.w1 LO.w2 ...
			const unsigned src[8] = {0, 1, 0, 1, 2, 3, 2, 3};
			std::uint16_t h[8];
			for (unsigned k = 0; k < 8; ++k)
				h[k] = static_cast<std::uint16_t>(word_of((k / 2) % 2 ? hi : lo, src[k]));
			rd = from_halves(h);
		} else if (sa == 4) {  // SH: the same words, each saturated to a halfword
			const unsigned src[8] = {0, 1, 0, 1, 2, 3, 2, 3};
			std::uint16_t h[8];
			for (unsigned k = 0; k < 8; ++k)
				h[k] = sat_half(word_of((k / 2) % 2 ? hi : lo, src[k]));
			rd = from_halves(h);
		}
		break;
	default:
		break;
	}
	return s;
}

// ---- the program layer ----------------------------------------------------------------------------

using namespace mipsasm;

constexpr std::uint32_t kText = 0x00100000u;
constexpr std::uint32_t kData = 0x00200000u;

void put64(std::vector<std::uint8_t> &d, std::size_t at, std::uint64_t v)
{
	if (d.size() < at + 8)
		d.resize(at + 8);
	for (int i = 0; i < 8; ++i)
		d[at + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(v >> (8 * i));
}

std::uint64_t get64(const std::vector<std::uint8_t> &d, std::size_t at)
{
	std::uint64_t v = 0;
	for (int i = 0; i < 8; ++i)
		v |= std::uint64_t{d[at + static_cast<std::size_t>(i)]} << (8 * i);
	return v;
}

void put128(std::vector<std::uint8_t> &d, std::size_t at, const rc_u128 &v)
{
	put64(d, at, v.lo);
	put64(d, at + 8, v.hi);
}

rc_u128 get128(const std::vector<std::uint8_t> &d, std::size_t at) { return u128(get64(d, at), get64(d, at + 8)); }

// One loop over the rows of one instruction word: rows of 48 input bytes (rs, rt, rd preset) and
// 48 output bytes (rd, HI, HI1, LO, LO1). rd = $9 (t1), rs = $10 (t2), rt = $11 (t3); s0 points at
// the HI/LO presets.
struct Group {
	std::uint32_t word = 0;
	std::vector<std::size_t> rd_rows, hl_rows;
	std::uint32_t in = 0, out = 0;
};

void emit_group(Asm &a, const Group &g, std::size_t n, const std::string &name)
{
	a.li(a0, kData + g.in);
	a.li(a1, kData + g.out);
	a.li(a2, static_cast<std::uint32_t>(n));
	a.label(name);
	a.lq(t2, 0, a0);
	a.lq(t3, 16, a0);
	a.lq(t1, 32, a0);
	a.ld(t4, 0, s0);
	a.mthi(t4);
	a.ld(t4, 8, s0);
	a.mthi1(t4);
	a.ld(t4, 16, s0);
	a.mtlo(t4);
	a.ld(t4, 24, s0);
	a.mtlo1(t4);
	a.w(g.word);
	a.sq(t1, 0, a1);
	a.mfhi(t4);
	a.sd(t4, 16, a1);
	a.mfhi1(t4);
	a.sd(t4, 24, a1);
	a.mflo(t4);
	a.sd(t4, 32, a1);
	a.mflo1(t4);
	a.sd(t4, 40, a1);
	a.addiu(a0, a0, 48);
	a.addiu(a2, a2, -1);
	a.bne(a2, zero, name);
	a.addiu(a1, a1, 48);  // delay slot
}

struct Program {
	Asm a{kText};
	std::vector<std::uint8_t> data;
	std::vector<Group> groups;
	std::uint32_t sa_in = 0, sa_out = 0, end = 0;
};

// Data: 0x00 HI, HI1, LO, LO1 presets; 0x20 QFSRV rt; 0x30 QFSRV rs; then the groups, then the
// SA rows (8 bytes of rs in, 32 bytes out: MFSA at +0, QFSRV at +16).
void build_program(const Tables &tab, Program &p)
{
	put64(p.data, 0x00, tab.c("kHiPre"));
	put64(p.data, 0x08, tab.c("kHi1Pre"));
	put64(p.data, 0x10, tab.c("kLoPre"));
	put64(p.data, 0x18, tab.c("kLo1Pre"));
	put128(p.data, 0x20, u128(tab.c("kQfsrvRtLo"), tab.c("kQfsrvRtHi")));
	put128(p.data, 0x30, u128(tab.c("kQfsrvRsLo"), tab.c("kQfsrvRsHi")));
	std::map<std::uint32_t, std::size_t> by_word;
	auto group_of = [&](Op op, unsigned sa) -> Group & {
		const std::uint32_t w = op == Op::PLZCW ? encode(op, t1, t3, t2, 0) : encode(op, t1, t2, t3, sa);  // see rd_item
		auto it = by_word.find(w);
		if (it == by_word.end()) {
			it = by_word.emplace(w, p.groups.size()).first;
			p.groups.push_back(Group{});
			p.groups.back().word = w;
		}
		return p.groups[it->second];
	};
	for (std::size_t i = 0; i < tab.rd.size(); ++i)
		group_of(op_by_name(tab.rd[i].op), tab.rd[i].form == kFormShiftImm ? (tab.rd[i].sa & 0x1Fu) : 0u).rd_rows.push_back(i);
	for (std::size_t i = 0; i < tab.hl.size(); ++i)
		group_of(op_by_name(tab.hl[i].op), 0).hl_rows.push_back(i);

	std::uint32_t at = 0x40;
	for (Group &g : p.groups) {
		const std::size_t n = g.rd_rows.size() + g.hl_rows.size();
		g.in = at;
		std::size_t row = 0;
		for (std::size_t i : g.rd_rows) {
			put128(p.data, at + 48 * row + 0, words(tab.rd[i].rs));
			put128(p.data, at + 48 * row + 16, words(tab.rd[i].rt));
			put128(p.data, at + 48 * row + 32, words(tab.rd[i].pre));
			++row;
		}
		for (std::size_t i : g.hl_rows) {
			put128(p.data, at + 48 * row + 0, words(tab.hl[i].rs));
			put128(p.data, at + 48 * row + 16, words(tab.hl[i].rt));
			put128(p.data, at + 48 * row + 32, words(tab.hl[i].pre));
			++row;
		}
		at += static_cast<std::uint32_t>(48 * n);
		g.out = at;
		at += static_cast<std::uint32_t>(48 * n);
	}
	p.sa_in = at;
	for (std::size_t i = 0; i < tab.sa.size(); ++i)
		put64(p.data, p.sa_in + 8 * i, tab.sa[i].rs);
	p.sa_out = (p.sa_in + static_cast<std::uint32_t>(8 * tab.sa.size()) + 15u) & ~15u;
	p.end = p.sa_out + static_cast<std::uint32_t>(32 * tab.sa.size());
	p.data.resize(p.end, 0);

	Asm &a = p.a;
	a.li(s0, kData);
	for (std::size_t gi = 0; gi < p.groups.size(); ++gi)
		emit_group(a, p.groups[gi], p.groups[gi].rd_rows.size() + p.groups[gi].hl_rows.size(), fmt("g%zu", gi));
	// SA rows, straight-line: MTSA/MTSAB/MTSAH from rs, MFSA, QFSRV.
	a.lq(t3, 0x20, s0);
	a.lq(t2, 0x30, s0);
	a.li(a0, kData + p.sa_in);
	a.li(a1, kData + p.sa_out);
	for (std::size_t i = 0; i < tab.sa.size(); ++i) {
		const SaRow &r = tab.sa[i];
		a.ld(t5, static_cast<int>(8 * i), a0);
		if (r.kind == "SA_MTSA")
			a.mtsa(t5);
		else if (r.kind == "SA_MTSAB")
			a.mtsab(t5, static_cast<int>(static_cast<std::int16_t>(r.imm)));
		else
			a.mtsah(t5, static_cast<int>(static_cast<std::int16_t>(r.imm)));
		a.mfsa(t6);
		a.sd(t6, static_cast<int>(32 * i), a1);
		a.w(encode(Op::QFSRV, t1, t2, t3, 0));
		a.sq(t1, static_cast<int>(32 * i + 16), a1);
	}
	a.jr(ra);
	a.nop();
}

// ---- the raw ps2autotests captures ------------------------------------------------------------------

std::string ps2autotests_dir()
{
	const char *d = std::getenv("RC_PS2AUTOTESTS_DIR");
	return d ? std::string(d) : std::string();
}

std::vector<std::string> read_lines(const std::string &path)
{
	std::vector<std::string> v;
	std::ifstream in(path);
	std::string ln;
	while (std::getline(in, ln))
		v.push_back(ln);
	return v;
}

// A row of the HI/LO move sections of ee_simd/muldiv.expected:
//   "  <op> <operand label> (<HI/LO label>): w3 w2 w1 w0 H: HI.UD[0] HI.UD[1] L: LO.UD[0] LO.UD[1]"
// The four words are rd (PMFHI, PMFLO, PMFHL.*) or rs (PMTHI, PMTLO, PMTHL.LW); HI and LO are the
// values after the instruction.
struct MoveRow {
	std::string section, text, hilo;
	std::uint32_t w[4] = {};
	std::uint64_t h0 = 0, h1 = 0, l0 = 0, l1 = 0;
};

bool parse_move_row(const std::string &section, const std::string &ln, MoveRow &r)
{
	const std::size_t colon = ln.find(": ");
	const std::size_t open = ln.rfind('(', colon), close = ln.rfind(')', colon);
	if (colon == std::string::npos || open == std::string::npos || close == std::string::npos || close < open)
		return false;
	r.section = section;
	r.text = ln;
	r.hilo = ln.substr(open + 1, close - open - 1);
	std::istringstream in(ln.substr(colon + 2));
	std::string h, l;
	in >> std::hex >> r.w[3] >> r.w[2] >> r.w[1] >> r.w[0] >> h >> r.h0 >> r.h1 >> l >> r.l0 >> r.l1;
	return static_cast<bool>(in) && h == "H:" && l == "L:";
}

std::string target_flags() { return "--target=aarch64-linux-gnu"; }

std::string find_in_path(const char *name)
{
	const char *path = std::getenv("PATH");
	if (path == nullptr)
		return std::string();
	std::stringstream ss(path);
	std::string dir;
	while (std::getline(ss, dir, ':')) {
		const std::string p = (dir.empty() ? std::string(".") : dir) + "/" + name;
		if (access(p.c_str(), X_OK) == 0)
			return p;
	}
	return std::string();
}

}  // namespace

// Every MMI instruction of the decoder is emitted natively and has a statement; the forms whose
// only effect is rd = $zero emit a comment, and the HI/LO forms still update HI/LO then.
RC_TEST(mmi, emitter_covers_all)
{
	unsigned mmi = 0;
	for (std::size_t k = 0; k < rc::kOpCount; ++k) {
		const Op op = static_cast<Op>(k);
		if (rc::info(op).unit != Unit::MMI) {
			CHECK_MSG(!rc::mmi_emitted(op), rc::name(op));
			continue;
		}
		++mmi;
		CHECK_MSG(rc::mmi_emitted(op) && rc::emitted_natively(op), rc::name(op) << " is not emitted natively");
		CHECK_MSG(encodings().count(op) == 1, rc::name(op) << " has no encoding");
		const std::string st = rc::mmi_statement(Insn(0, encode(op, 3, 1, 2, 0)));
		CHECK_MSG(!st.empty() && st.find("rc_") != std::string::npos, rc::name(op) << ": '" << st << "'");
	}
	CHECK_EQ(mmi, 87u);
	CHECK_EQ(encodings().size(), 87u);
	CHECK(rc::mmi_statement(Insn(0, mipsasm::R(0x1C, 1, 2, 3, 0, 0x00))).empty());  // madd: the integer core
	CHECK(rc::mmi_statement(Insn(0, 0x00000000u)).empty());                          // sll (nop)
	CHECK_EQ(rc::mmi_statement(Insn(0, encode(Op::PADDW, 0, 1, 2, 0))).rfind("/*", 0), 0u);
	CHECK(rc::mmi_statement(Insn(0, encode(Op::PMADDW, 0, 1, 2, 0))).find("(rc_u128 *)0") != std::string::npos);
	CHECK_EQ(rc::mmi_statement(Insn(0, encode(Op::PMFHL, 3, 0, 0, 5))).rfind("/*", 0), 0u);
	CHECK_EQ(rc::mmi_statement(Insn(0, encode(Op::PMTHL, 0, 1, 0, 1))).rfind("/*", 0), 0u);
	CHECK_EQ(rc::mmi_statement(Insn(0, encode(Op::QFSRV, 3, 1, 2, 0))),
	         std::string("rc_qfsrv(&c->gpr[3], &c->gpr[1], &c->gpr[2], c->sa);"));
	std::printf("  87 MMI instructions, %zu exec statements\n", items().size());
}

// The exec libraries build with the fixed module flags (freestanding, -Werror, no libc) for every
// backend, and each one selected the backend it was built for.
RC_TEST(mmi, backends)
{
	REQUIRE(libs_ok());
	for (const Lib &l : libs()) {
		CHECK_MSG(l.backend() == l.want_backend, l.name << ": RC_SIMD = " << l.backend());
		CHECK_EQ(l.count(), static_cast<unsigned>(items().size()));
		std::printf("  %s: RC_SIMD = %d\n", l.name.c_str(), l.backend());
	}
	CHECK(libs().size() >= 2 || !host_has_sse41());
}

// autocases.h kAutoCases: every rd row on every backend; HI/LO, rs and rt must not change.
RC_TEST(mmi, console_rd)
{
	const Tables &tab = need_tables();
	REQUIRE(libs_ok());
	CHECK(tab.rd.size() > 1700);
	std::set<std::string> ops;
	for (const Lib &l : libs()) {
		unsigned fails = 0;
		for (const RdRow &r : tab.rd) {
			const int k = rd_item(r);
			CHECK_MSG(r.form == kFormRRR || r.form == kFormRR || r.form == kFormShiftImm || r.form == kFormShiftVar,
			          r.op << " form " << r.form);
			if (k < 0) {
				CHECK_MSG(false, "no instruction for " << r.op);
				continue;
			}
			ops.insert(r.op);
			const State in = rd_state(r), out = run(l, k, in);
			State want = in;
			want.g[3] = words(r.rd);
			if (!same(out, want) && fails++ < 10)
				CHECK_MSG(false, l.name << " " << r.op << " " << r.label << ": " << show(out) << " want " << show(want));
		}
		CHECK_EQ(fails, 0u);
		std::printf("  %s: %zu rd rows, %u failed\n", l.name.c_str(), tab.rd.size(), fails);
	}
	CHECK_EQ(ops.size(), 67u);
}

// autocases.h kAutoHlCases: the multiply/divide family with HI/LO preset to the tables' values.
RC_TEST(mmi, console_hilo)
{
	const Tables &tab = need_tables();
	REQUIRE(libs_ok());
	std::set<std::string> ops;
	for (const Lib &l : libs()) {
		unsigned fails = 0;
		for (const HlRow &r : tab.hl) {
			const Op op = op_by_name(r.op);
			const int k = op == Op::Unknown ? -1 : find_item(op, 3, 1, 2, 0);
			if (k < 0 || (r.form != kFormRRRHL && r.form != kFormRRHL)) {
				CHECK_MSG(false, "no instruction for " << r.op);
				continue;
			}
			ops.insert(r.op);
			const State in = hl_state(tab, r), out = run(l, k, in);
			const std::string d = hl_diff(r, in, out);
			if (!d.empty() && fails++ < 10)
				CHECK_MSG(false, l.name << " " << r.op << " " << r.label << ":" << d);
			if (!eq(out.g[1], in.g[1]) || !eq(out.g[2], in.g[2]))
				CHECK_MSG(false, l.name << " " << r.op << " " << r.label << ": a source changed");
		}
		CHECK_EQ(fails, 0u);
		std::printf("  %s: %zu HI/LO rows, %u failed\n", l.name.c_str(), tab.hl.size(), fails);
	}
	CHECK_EQ(ops.size(), 13u);
	// Every MMI instruction has console rows except the HI/LO moves (mmi.hilo_moves) and QFSRV
	// (autocases_sa.h, mmi.console_qfsrv).
	std::set<std::string> all;
	for (const RdRow &r : tab.rd)
		all.insert(r.op);
	for (const HlRow &r : tab.hl)
		all.insert(r.op);
	std::string missing;
	for (const auto &e : encodings())
		if (!all.count(lower(rc::info(e.first).name)))
			missing += " " + lower(rc::info(e.first).name);
	CHECK_EQ(missing, std::string(" pmfhl pmthl qfsrv pmfhi pmflo pmthi pmtlo"));
}

// autocases_sa.h kSaCases: QFSRV with SA as the console read it back (MFSA), on the byte-index
// operands; and the MTSA/MTSAB/MTSAH rules of rc_int.h reproduce every captured SA.
RC_TEST(mmi, console_qfsrv)
{
	const Tables &tab = need_tables();
	REQUIRE(libs_ok());
	const int k = find_item(Op::QFSRV, 3, 1, 2, 0);
	REQUIRE(k >= 0);
	for (const SaRow &r : tab.sa)
		CHECK_MSG(mtsa_rule(r) == r.mfsa, r.label);
	for (const Lib &l : libs()) {
		unsigned fails = 0;
		for (const SaRow &r : tab.sa) {
			State in{};
			in.g[1] = u128(tab.c("kQfsrvRsLo"), tab.c("kQfsrvRsHi"));
			in.g[2] = u128(tab.c("kQfsrvRtLo"), tab.c("kQfsrvRtHi"));
			in.sa = static_cast<std::uint32_t>(r.mfsa);
			const State out = run(l, k, in);
			if (!eq(out.g[3], u128(r.q_lo, r.q_hi)) && fails++ < 10)
				CHECK_MSG(false, l.name << " " << r.label << ": " << show(out.g[3]));
		}
		CHECK_EQ(fails, 0u);
		std::printf("  %s: %zu QFSRV rows, %u failed\n", l.name.c_str(), tab.sa.size(), fails);
	}
}

// The instructions without console rows: PMFHI, PMFLO, PMTHI, PMTLO, PMFHL (every sa) and PMTHL
// (every sa), against the model above on random states, plus hand-checked values.
RC_TEST(mmi, hilo_moves)
{
	REQUIRE(libs_ok());
	const Op ops[] = {Op::PMFHI, Op::PMFLO, Op::PMTHI, Op::PMTLO, Op::PMFHL, Op::PMTHL};
	Rng rng{0x9E3779B97F4A7C15ull};
	unsigned checked = 0;
	for (int it = 0; it < 400; ++it) {
		const State in = rng.state();
		for (const Op op : ops)
			for (unsigned sa = 0; sa < (uses_sa(op) ? 32u : 1u); ++sa) {
				const int k = find_item(op, 3, 1, 2, sa);
				REQUIRE(k >= 0);
				const State want = model_move(op, sa, in);
				for (const Lib &l : libs()) {
					const State out = run(l, k, in);
					++checked;
					if (!same(out, want)) {
						CHECK_MSG(false, l.name << " " << rc::disasm(Insn(0, items()[k].word)) << ": " << show(out)
						                        << " want " << show(want));
						return;
					}
				}
			}
	}
	// Hand-checked (the manual's PMFHL.SLW and PMFHL.SH): SLW saturates {HI, LO} as one signed value; SH clamps words.
	State in{};
	in.lo = u128(0x0000000080000000ull, 0x000000007FFFFFFFull);
	in.hi = u128(0x0000000000000000ull, 0x00000000FFFFFFFFull);
	State out = run(libs()[0], find_item(Op::PMFHL, 3, 1, 2, 2), in);
	CHECK_EQ(out.g[3].lo, 0x000000007FFFFFFFull);   // 0x0000000080000000 >= 0x7FFFFFFF
	CHECK_EQ(out.g[3].hi, 0xFFFFFFFF80000000ull);   // 0xFFFFFFFF7FFFFFFF <= -0x80000000
	in.lo = u128(0xFFFF800000012345ull, 0x0000000000000005ull);
	in.hi = u128(0x00001234FFFF7FFFull, 0xFFFFFFFFFFFFFFFBull);
	out = run(libs()[0], find_item(Op::PMFHL, 3, 1, 2, 4), in);
	CHECK_EQ(out.g[3].lo, 0x1234800080007FFFull);   // 0x12345 -> 7FFF, -32768 -> 8000, -32769 -> 8000, 0x1234
	CHECK_EQ(out.g[3].hi, 0xFFFFFFFB00000005ull);   // 5, 0, -5, -1 (0xFFFFFFFB is -5: FFFB; FFFFFFFF: FFFF)
	std::printf("  %u checks\n", checked);
}

// rd = $zero: the rd-only forms change nothing; the HI/LO forms leave the GPRs alone and update
// HI/LO exactly as with a real rd.
RC_TEST(mmi, zero_rd)
{
	REQUIRE(libs_ok());
	Rng rng{0xD1B54A32D192ED03ull};
	for (int it = 0; it < 50; ++it) {
		const State in = rng.state();
		for (const auto &e : encodings()) {
			const Op op = e.first;
			for (unsigned sa = 0; sa < (uses_sa(op) ? 32u : 1u); ++sa) {
				const int kz = find_item(op, 0, 1, 2, sa), kr = find_item(op, 3, 1, 2, sa);
				if (kz < 0 || kr < 0)
					continue;
				for (const Lib &l : libs()) {
					const State z = run(l, kz, in), r = run(l, kr, in);
					State want = r;
					want.g[3] = in.g[3];
					CHECK_MSG(same(z, want), l.name << " " << rc::name(op) << " sa " << sa << ": " << show(z));
				}
			}
		}
	}
}

// The backends against the scalar reference on pseudo-random states for every statement (all
// aliasing variants and sa values), and the digest of mmi_selftest.h equal in every library.
RC_TEST(mmi, cross_backend)
{
	REQUIRE(libs_ok());
	const Lib &ref = libs()[0];
	Rng rng{0x123456789ABCDEF1ull};
	unsigned compared = 0, bad = 0;
	const int n = static_cast<int>(items().size());
	for (int it = 0; it < 300; ++it) {
		const State in = rng.state();
		for (int k = 0; k < n; ++k) {
			const State want = run(ref, k, in);
			if (!eq(want.g[0], u128(0, 0)) && bad++ < 5)
				CHECK_MSG(false, "$zero written by " << rc::disasm(Insn(0, items()[k].word)));
			for (std::size_t b = 1; b < libs().size(); ++b) {
				const State out = run(libs()[b], k, in);
				++compared;
				if (!same(out, want) && bad++ < 10)
					CHECK_MSG(false, libs()[b].name << " " << rc::disasm(Insn(0, items()[k].word)) << " on "
					                                << show(in) << ": " << show(out) << " want " << show(want));
			}
		}
	}
	CHECK_EQ(bad, 0u);
	const std::uint64_t d = ref.digest(16, 0x5EEDull);
	for (const Lib &l : libs())
		CHECK_MSG(l.digest(16, 0x5EEDull) == d, l.name << " digest differs");
	std::printf("  %u comparisons against the scalar reference; digest %016llx\n", compared, (unsigned long long)d);
}

// The console rows as translated programs (rc-codegen, the fixed module flags, rc_run), once per
// backend: rd, HI, HI1, LO, LO1 after every row, and MFSA and QFSRV after every SA row.
RC_TEST(mmi, programs)
{
	const Tables &tab = need_tables();
	Program p;
	build_program(tab, p);
	std::vector<std::uint8_t> elf = make_elf(kText, {ElfSeg{kText, to_bytes(p.a.finish()), 0, 5},
	                                                  ElfSeg{kData, p.data, 0, 6}});
	// On x86-64 the default flags select the scalar reference, which "scalar" already runs.
	std::vector<std::pair<std::string, std::string>> backends = {{"scalar", "-DRC_SIMD=0"}};
	if (host_default_backend() != 0)
		backends.push_back({"default", ""});
	if (host_has_sse41())
		backends.push_back({"sse41", "-msse4.1"});
	for (const auto &bk : backends) {
		rcpipe::Build b;
		if (!rcpipe::build("mmi_programs_" + bk.first, elf, rc::TranslateOptions{}, b, bk.second)) {
			CHECK_MSG(false, bk.first << ": " << b.log.substr(0, 4000));
			continue;
		}
		rcpipe::Run r;
		if (!rcpipe::run(b, RcRunConfig{}, r, kData, p.end)) {
			CHECK_MSG(false, bk.first << ": " << r.error);
			continue;
		}
		CHECK_EQ(r.res.reason, RC_RUN_RETURN);
		CHECK_EQ(b.tr->emit.unimplemented, 0u);
		unsigned fails = 0, rows = 0;
		const rc_u128 hi_pre = u128(tab.c("kHiPre"), tab.c("kHi1Pre")), lo_pre = u128(tab.c("kLoPre"), tab.c("kLo1Pre"));
		for (const Group &g : p.groups) {
			std::size_t row = 0;
			for (std::size_t i : g.rd_rows) {
				const std::size_t o = g.out + 48 * row++;
				const RdRow &w = tab.rd[i];
				++rows;
				if ((!eq(get128(r.ram, o), words(w.rd)) || !eq(get128(r.ram, o + 16), hi_pre) ||
				     !eq(u128(get64(r.ram, o + 32), get64(r.ram, o + 40)), lo_pre)) &&
				    fails++ < 10)
					CHECK_MSG(false, bk.first << " " << w.op << " " << w.label << ": rd " << show(get128(r.ram, o)));
			}
			for (std::size_t i : g.hl_rows) {
				const std::size_t o = g.out + 48 * row++;
				const HlRow &w = tab.hl[i];
				++rows;
				State in{}, out{};
				in.g[3] = words(w.pre);
				out.g[3] = get128(r.ram, o);
				out.hi = u128(get64(r.ram, o + 16), get64(r.ram, o + 24));
				out.lo = u128(get64(r.ram, o + 32), get64(r.ram, o + 40));
				const std::string d = hl_diff(w, in, out);
				if (!d.empty() && fails++ < 10)
					CHECK_MSG(false, bk.first << " " << w.op << " " << w.label << ":" << d);
			}
		}
		for (std::size_t i = 0; i < tab.sa.size(); ++i) {
			const SaRow &w = tab.sa[i];
			const std::size_t o = p.sa_out + 32 * i;
			++rows;
			if ((get64(r.ram, o) != w.mfsa || !eq(get128(r.ram, o + 16), u128(w.q_lo, w.q_hi))) && fails++ < 10)
				CHECK_MSG(false, bk.first << " " << w.label << ": mfsa " << get64(r.ram, o) << " q "
				                          << show(get128(r.ram, o + 16)));
		}
		CHECK_EQ(fails, 0u);
		std::printf("  %s: %zu loops, %u rows, %u failed; %s\n", bk.first.c_str(), p.groups.size(), rows, fails,
		            rc::stats_line(*b.tr).c_str());
	}
}

// The timing model: MMI instructions cost their ARMSX2 class (MMI 14,
// MMI_Mult 24, MMI_Div 176), also in a delay slot.
RC_TEST(mmi, timing)
{
	Asm a{kText};
	std::vector<std::uint32_t> run_words;
	auto put = [&](std::uint32_t w) {
		a.w(w);
		run_words.push_back(w);
	};
	put(encode(Op::PADDW, t1, t2, t3, 0));
	put(encode(Op::PMADDW, t1, t2, t3, 0));
	put(encode(Op::PDIVW, 0, t2, t3, 0));
	put(encode(Op::PMFHL, t1, 0, 0, 3));
	put(encode(Op::PDIVBW, 0, t2, t3, 0));
	a.jr(ra);
	run_words.push_back(mipsasm::R(0, ra, 0, 0, 0, 0x08));
	put(encode(Op::PMULTH, t4, t2, t3, 0));  // delay slot of jr ra
	std::uint64_t want = 0;
	for (std::uint32_t w : run_words)
		want += rc::info(rc::decode(w)).cost;
	// The MMI cost classes (EE Core User's Manual 2.12 throughput): one cycle, the
	// "Multimedia Multiply" 2 cycles and the "Multimedia Divide" 37, in 1/8 cycles.
	CHECK_EQ(rc::info(Op::PADDW).cost, 8u);
	CHECK_EQ(rc::info(Op::PMFHL).cost, 8u);
	CHECK_EQ(rc::info(Op::PMADDW).cost, 16u);
	CHECK_EQ(rc::info(Op::PMULTH).cost, 16u);
	CHECK_EQ(rc::info(Op::PDIVW).cost, 296u);
	CHECK_EQ(rc::info(Op::PDIVBW).cost, 296u);
	rcpipe::Build b;
	REQUIRE(rcpipe::build("mmi_timing", make_elf(kText, {ElfSeg{kText, to_bytes(a.finish()), 0, 5}}),
	                      rc::TranslateOptions{}, b));
	rcpipe::Run r;
	REQUIRE(rcpipe::run(b, RcRunConfig{}, r));
	CHECK_EQ(r.res.reason, RC_RUN_RETURN);
	CHECK_EQ(r.res.cycles8, want);
}

// The ps2autotests captures themselves (tests/cpu/ee_simd/*.expected, real-PS2 output): every
// row of ARMSX2's autocases.h is one of their lines, value for value; and their HI/LO move rows
// (no autocases.h rows) on every backend. For PMFHI, PMFLO and PMFHL.* HI and LO do not change,
// so the printed HI/LO are the inputs; for PMTHI, PMTLO and PMTHL.LW the inputs are the presets
// named in parentheses, read from the PMFHI rows with the same name.
RC_TEST(mmi, ps2autotests)
{
	const std::string dir = ps2autotests_dir();
	if (dir.empty())
		t::skip("RC_PS2AUTOTESTS_DIR is not set (a ps2autotests checkout)");
	const std::string simd = dir + "/tests/cpu/ee_simd/";
	std::map<std::string, int> lines;
	std::vector<MoveRow> moves;
	for (const char *f : {"arithmetic", "compare", "funnel", "logic", "muldiv", "shuffle"}) {
		const std::vector<std::string> v = read_lines(simd + f + ".expected");
		CHECK_MSG(!v.empty(), "cannot read " << simd << f << ".expected");
		std::string section;
		for (const std::string &ln : v) {
			if (!ln.empty() && ln[0] != ' ' && ln.back() == ':') {
				section = ln.substr(0, ln.size() - 1);
				continue;
			}
			++lines[ln];
			const bool move = section == "pmfhi" || section == "pmflo" || section == "pmthi" || section == "pmtlo" ||
			                  section.rfind("pmfhl.", 0) == 0 || section == "pmthl.lw";
			if (move && ln.rfind("  ", 0) == 0 && ln.find(" -> $0:") == std::string::npos) {
				MoveRow r;
				CHECK_MSG(parse_move_row(section, ln, r), "cannot parse: " << ln);
				moves.push_back(r);
			}
		}
	}

	// Provenance: ARMSX2's rows against the captured lines (a multiset: some rows repeat).
	const Tables &tab = tables();
	if (tab.error.empty()) {
		unsigned missing = 0;
		auto take = [&](const std::string &ln) {
			auto it = lines.find(ln);
			if (it == lines.end() || it->second == 0) {
				if (missing++ < 5)
					CHECK_MSG(false, "not in the captures: '" << ln << "'");
				return;
			}
			--it->second;
		};
		for (const RdRow &r : tab.rd)
			take(fmt("  %s %s: %08x %08x %08x %08x", r.op.c_str(), r.label.c_str(), r.rd[3], r.rd[2], r.rd[1], r.rd[0]));
		for (const HlRow &r : tab.hl) {
			const std::string hl = fmt("H: %016llx %016llx L: %016llx %016llx", (unsigned long long)r.hi,
			                           (unsigned long long)r.hi1, (unsigned long long)r.lo, (unsigned long long)r.lo1);
			if (r.form == kFormRRRHL)
				take(fmt("  %s %s: %08x %08x %08x %08x ", r.op.c_str(), r.label.c_str(), r.rd[3], r.rd[2], r.rd[1], r.rd[0]) + hl);
			else
				take(fmt("  %s %s: ", r.op.c_str(), r.label.c_str()) + hl);
		}
		CHECK_EQ(missing, 0u);
		std::printf("  provenance: %zu + %zu autocases.h rows found in the captures\n", tab.rd.size(), tab.hl.size());
	} else {
		std::printf("  provenance not checked: %s\n", tab.error.c_str());
	}

	// The HI/LO move rows.
	REQUIRE(libs_ok());
	std::map<std::string, State> preset;
	for (const MoveRow &r : moves)
		if (r.section == "pmfhi") {
			State s{};
			s.hi = u128(r.h0, r.h1);
			s.lo = u128(r.l0, r.l1);
			if (preset.count(r.hilo))
				CHECK_MSG(same(preset[r.hilo], s), "the HI/LO preset " << r.hilo << " varies");
			preset[r.hilo] = s;
		}
	CHECK_EQ(preset.size(), 3u);
	std::map<std::string, unsigned> per;
	unsigned fails = 0;
	for (const MoveRow &r : moves) {
		static const std::map<std::string, std::pair<Op, unsigned>> ops = {
			{"pmfhi", {Op::PMFHI, 0}}, {"pmflo", {Op::PMFLO, 0}}, {"pmthi", {Op::PMTHI, 0}},
			{"pmtlo", {Op::PMTLO, 0}}, {"pmthl.lw", {Op::PMTHL, 0}}, {"pmfhl.lw", {Op::PMFHL, 0}},
			{"pmfhl.uw", {Op::PMFHL, 1}}, {"pmfhl.slw", {Op::PMFHL, 2}}, {"pmfhl.lh", {Op::PMFHL, 3}},
			{"pmfhl.sh", {Op::PMFHL, 4}}};
		const auto it = ops.find(r.section);
		if (it == ops.end() || !preset.count(r.hilo)) {
			CHECK_MSG(false, "unknown row: " << r.text);
			continue;
		}
		const int k = find_item(it->second.first, 3, 1, 2, it->second.second);
		REQUIRE(k >= 0);
		const bool to_hilo = r.section == "pmthi" || r.section == "pmtlo" || r.section == "pmthl.lw";
		State in{}, want{};
		if (to_hilo) {
			in = preset[r.hilo];
			in.g[1] = words(r.w);
			want = in;
			want.hi = u128(r.h0, r.h1);
			want.lo = u128(r.l0, r.l1);
		} else {
			in.hi = u128(r.h0, r.h1);
			in.lo = u128(r.l0, r.l1);
			in.g[3] = u128(0xDEADBEEFDEADBEEFull, 0xDEADBEEFDEADBEEFull);
			want = in;
			want.g[3] = words(r.w);
		}
		++per[r.section];
		for (const Lib &l : libs()) {
			const State out = run(l, k, in);
			if (!same(out, want) && fails++ < 10)
				CHECK_MSG(false, l.name << ": " << r.text << "\n    got " << show(out));
		}
	}
	CHECK_EQ(fails, 0u);
	CHECK_EQ(per.size(), 10u);
	std::string counts;
	for (const auto &e : per)
		counts += fmt(" %s=%u", e.first.c_str(), e.second);
	std::printf("  HI/LO move rows on %zu backends:%s\n", libs().size(), counts.c_str());
}

// Our F0 fixture isa_probe (GCC 15 output of tests/fixtures/src/isa_probe/, RC_FIXTURES_DIR): its
// MMI and SA rows (PADDW, PCPYLD, MTSAB/MTSA + MFSA + QFSRV, each citing a console row) run
// first and must pass; the run ends at the first instruction of a slice that is not emitted yet
// (or exits when every slice is).
RC_TEST(mmi, fixture_isa_probe)
{
	const std::string dir = RC_FIXTURES_DIR;
	if (dir.empty())
		t::skip("RC_FIXTURES_DIR is not set");
	const std::string elf = dir + "/f0/isa_probe.elf";
	if (access(elf.c_str(), R_OK) != 0)
		t::skip(elf + " not found (RC_FIXTURES_DIR: the F0 fixtures, built separately)");
	rcpipe::Build b;
	if (!rcpipe::build_from_file("mmi_fixture_isa_probe", elf, rc::TranslateOptions{}, b)) {
		CHECK_MSG(false, b.log.substr(0, 4000));
		return;
	}
	CHECK_EQ(b.tr->emit.unimplemented_by_unit[static_cast<int>(Unit::MMI)], 0u);
	const rc::Symbol *table = b.elf->find_symbol("fx_results");
	REQUIRE(table != nullptr);
	rcpipe::Run r;
	REQUIRE(rcpipe::run(b, RcRunConfig{}, r, table->value, 16 + 64 * 64));
	auto le32 = [&](std::size_t at) {
		return std::uint32_t{r.ram[at]} | (std::uint32_t{r.ram[at + 1]} << 8) | (std::uint32_t{r.ram[at + 2]} << 16) |
		       (std::uint32_t{r.ram[at + 3]} << 24);
	};
	CHECK_EQ(le32(0), 0x31525846u);  // "FXR1"
	const std::uint32_t rows = le32(8);
	CHECK(rows >= 5u);
	for (std::uint32_t i = 0; i < 5u && i < rows; ++i)
		CHECK_MSG(le32(16 + 64 * i + 8) == 1u, "isa_probe row " << i << " (MMI/SA) failed");
	if (r.res.reason == RC_RUN_FATAL) {
		const Insn at = b.tr->prog.insn(r.res.fatal_pc);
		CHECK_EQ(r.res.fatal_code, RC_FATAL_UNIMPLEMENTED);
		CHECK_MSG(at.inf().unit != Unit::MMI, "stopped at " << rc::disasm(at));
		std::printf("  isa_probe: %u rows written, MMI/SA rows 0-4 pass; stopped at %s\n", rows, rc::disasm(at).c_str());
	} else {
		CHECK_EQ(r.res.reason, RC_RUN_EXIT);
		std::printf("  isa_probe: exited with %u failed rows of %u\n", r.res.exit_code, rows);
	}
}

// NEON: the statements compile for aarch64 with the default backend selection (NEON) and with the
// scalar reference; with qemu-aarch64 installed, a static AArch64 program runs every console row
// through both and compares them on the states of mmi_selftest.h, whose digest must equal the
// host's.
RC_TEST(mmi, neon)
{
	const std::string dir = rcpipe::work_dir("mmi_neon");
	const std::string src = dir + "/exec.c";
	REQUIRE(write_text(src, exec_source()));
	// module_flags.txt's "module" line (no -msse4.1 on this target), position-dependent objects
	// for the static qemu program, and the tests' warnings.
	const std::string cc = quote(RC_MODULE_CC) + " " + target_flags() + " " + RC_MF_MODULE + " -fno-pic " +
	                       RC_MF_TEST_WARNINGS + include_flags();
	auto compile = [&](const std::string &flags, const std::string &obj) {
		const std::string log = obj + ".log";
		const std::string cmd = cc + " " + flags + " -c -o " + quote(obj) + " " + quote(src) + " > " + quote(log) + " 2>&1";
		if (std::system(cmd.c_str()) != 0) {
			const std::string text = rcpipe::read_text(log);
			if (text.find("unknown target") != std::string::npos || text.find("unrecognized") != std::string::npos)
				t::skip("the module compiler cannot target aarch64: " + text.substr(0, 200));
			CHECK_MSG(false, cmd << "\n" << text.substr(0, 4000));
			return false;
		}
		return true;
	};
	const std::string neon_o = dir + "/exec_neon.o", ref_o = dir + "/exec_ref.o";
	REQUIRE(compile("-DRC_MMI_EXPECT_SIMD=2 -DRC_MMI_EXEC_NAME=rc_mmi_exec_alt", neon_o));
	REQUIRE(compile("-DRC_SIMD=0 -DRC_MMI_EXEC_NAME=rc_mmi_exec_ref", ref_o));
	std::printf("  aarch64: NEON and scalar statements compiled (%zu statements)\n", items().size());

	std::string qemu = find_in_path("qemu-aarch64");
	if (qemu.empty())
		qemu = find_in_path("qemu-aarch64-static");
	const Tables &tab = tables();
	if (qemu.empty() || !tab.error.empty()) {
		std::printf("  not run: %s\n", qemu.empty() ? "qemu-aarch64 is not installed" : tab.error.c_str());
		return;
	}
	REQUIRE(libs_ok());
	// mmi_rows.h: the console rows as exec indices and values (mmi_qemu_main.c reads them).
	const unsigned iters = 16;
	const std::uint64_t seed = 0x5EEDull;
	std::string rows = "/* Console rows of ARMSX2's autocases.h and autocases_sa.h for mmi_qemu_main.c. */\n";
	rows += fmt("#define RC_MMI_COUNT %zuu\n#define RC_MMI_ITERS %uu\n#define RC_MMI_SEED 0x%llxull\n", items().size(),
	            iters, (unsigned long long)seed);
	rows += "typedef struct { unsigned k; uint64_t rs[2], rt[2], pre[2], want[2]; } rc_row_rd_t;\n";
	rows += "typedef struct { unsigned k, check_rd; uint64_t rs[2], rt[2], pre[2], want[2]; uint64_t hi, hi1, lo, lo1; } rc_row_hl_t;\n";
	rows += "typedef struct { unsigned k; uint32_t sa; uint64_t want[2]; } rc_row_sa_t;\n";
	auto pair = [](const rc_u128 &v) { return fmt("{0x%llxull, 0x%llxull}", (unsigned long long)v.lo, (unsigned long long)v.hi); };
	rows += "static const uint64_t rc_zero2[2] = {0u, 0u};\n";
	rows += "static const uint64_t rc_mark[4] = {0x1111111111111111ull, 0x2222222222222222ull, 0x3333333333333333ull, 0x4444444444444444ull};\n";
	rows += fmt("static const uint64_t rc_hl_pre[4] = {0x%llxull, 0x%llxull, 0x%llxull, 0x%llxull};\n",
	            (unsigned long long)tab.c("kHiPre"), (unsigned long long)tab.c("kHi1Pre"), (unsigned long long)tab.c("kLoPre"),
	            (unsigned long long)tab.c("kLo1Pre"));
	rows += "static const uint64_t rc_q_rs[2] = " + pair(u128(tab.c("kQfsrvRsLo"), tab.c("kQfsrvRsHi"))) + ";\n";
	rows += "static const uint64_t rc_q_rt[2] = " + pair(u128(tab.c("kQfsrvRtLo"), tab.c("kQfsrvRtHi"))) + ";\n";
	rows += fmt("#define RC_ROWS_RD %zuu\nstatic const rc_row_rd_t rc_rows_rd[] = {\n", tab.rd.size());
	for (const RdRow &r : tab.rd)
		rows += fmt("\t{%du, ", rd_item(r)) + pair(words(r.rs)) + ", " + pair(words(r.rt)) + ", " + pair(words(r.pre)) +
		        ", " + pair(words(r.rd)) + "},\n";
	rows += fmt("};\n#define RC_ROWS_HL %zuu\nstatic const rc_row_hl_t rc_rows_hl[] = {\n", tab.hl.size());
	for (const HlRow &r : tab.hl)
		rows += fmt("\t{%du, %du, ", find_item(op_by_name(r.op), 3, 1, 2, 0), r.form == kFormRRRHL ? 1 : 0) +
		        pair(words(r.rs)) + ", " + pair(words(r.rt)) + ", " + pair(words(r.pre)) + ", " + pair(words(r.rd)) +
		        fmt(", 0x%llxull, 0x%llxull, 0x%llxull, 0x%llxull},\n", (unsigned long long)r.hi, (unsigned long long)r.hi1,
		            (unsigned long long)r.lo, (unsigned long long)r.lo1);
	rows += fmt("};\n#define RC_ROWS_SA %zuu\nstatic const rc_row_sa_t rc_rows_sa[] = {\n", tab.sa.size());
	for (const SaRow &r : tab.sa)
		rows += fmt("\t{%du, %uu, ", find_item(Op::QFSRV, 3, 1, 2, 0), static_cast<unsigned>(r.mfsa)) +
		        pair(u128(r.q_lo, r.q_hi)) + "},\n";
	rows += "};\n";
	REQUIRE(write_text(dir + "/mmi_rows.h", rows));

	const std::string exe = dir + "/mmi_qemu", log = dir + "/link.log";
	const std::string link = cc + " -static -nostdlib -fuse-ld=lld -I" + quote(dir) + " -o " + quote(exe) + " " +
	                         quote(std::string(RC_SOURCE_DIR) + "/tests/mmi/mmi_qemu_main.c") + " " + quote(ref_o) + " " +
	                         quote(neon_o) + " > " + quote(log) + " 2>&1";
	if (std::system(link.c_str()) != 0) {
		const std::string text = rcpipe::read_text(log);
		if (text.find("lld") != std::string::npos && text.find("not found") != std::string::npos) {
			std::printf("  not run: ld.lld is not installed\n");
			return;
		}
		CHECK_MSG(false, link << "\n" << text.substr(0, 4000));
		return;
	}
	const std::string out = dir + "/qemu.txt";
	const int rc = std::system((quote(qemu) + " " + quote(exe) + " > " + quote(out) + " 2>&1").c_str());
	const std::string text = rcpipe::read_text(out);
	std::printf("  %s: %s", qemu.c_str(), text.c_str());
	CHECK_MSG(rc == 0, "qemu run failed: " << text);
	const std::uint64_t host = libs()[0].digest(iters, seed);
	CHECK_MSG(text.find(fmt("digest=%016llx", (unsigned long long)host)) != std::string::npos,
	          "the AArch64 scalar digest differs from the host's " << fmt("%016llx", (unsigned long long)host));
	CHECK(text.find(fmt("rd=%zu hl=%zu sa=%zu fail_ref=0 fail_alt=0 mismatch=0", tab.rd.size(), tab.hl.size(), tab.sa.size())) !=
	      std::string::npos);
}
