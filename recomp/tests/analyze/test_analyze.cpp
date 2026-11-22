// SPDX-License-Identifier: GPL-3.0-or-later
//
// rc-analyze's discovery (L0-L3) and facts writer on synthetic ELFs (H2), stripped and with a
// symbol table, and on our F0 fixtures when RC_FIXTURES_DIR is given. Group "analyze".
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "analyze/discover.h"
#include "analyze/elf.h"
#include "analyze/facts_writer.h"
#include "analyze/program.h"
#include "support/mips_asm.h"
#include "support/test.h"

using namespace mipsasm;
namespace fs = std::filesystem;

namespace {

constexpr std::uint32_t kText = 0x00100000u;
constexpr std::uint32_t kData = 0x00110000u;

void put32(std::vector<std::uint8_t> &b, std::size_t o, std::uint32_t v)
{
	for (int k = 0; k < 4; ++k)
		b[o + static_cast<std::size_t>(k)] = static_cast<std::uint8_t>(v >> (8 * k));
}
void put16(std::vector<std::uint8_t> &b, std::size_t o, std::uint16_t v)
{
	b[o] = static_cast<std::uint8_t>(v);
	b[o + 1] = static_cast<std::uint8_t>(v >> 8);
}
void app32(std::vector<std::uint8_t> &b, std::uint32_t v)
{
	b.resize(b.size() + 4);
	put32(b, b.size() - 4, v);
}

struct Sym {
	std::string name;
	std::uint32_t value;
};

// make_elf's file plus .symtab, .strtab and .shstrtab section headers (an unstripped ELF).
std::vector<std::uint8_t> add_symbols(std::vector<std::uint8_t> b, const std::vector<Sym> &syms)
{
	std::string strtab(1, '\0');
	std::vector<std::uint8_t> symtab(16, 0);  // the null symbol
	for (const Sym &s : syms) {
		const std::uint32_t nm = static_cast<std::uint32_t>(strtab.size());
		strtab += s.name;
		strtab.push_back('\0');
		app32(symtab, nm);
		app32(symtab, s.value);
		app32(symtab, 4);
		symtab.push_back(0x12);  // STB_GLOBAL, STT_FUNC
		symtab.push_back(0);
		symtab.push_back(1);  // st_shndx (any defined section)
		symtab.push_back(0);
	}
	const std::string shstr = std::string("\0.symtab\0.strtab\0.shstrtab\0", 27);
	while (b.size() % 4)
		b.push_back(0);
	const std::uint32_t sym_off = static_cast<std::uint32_t>(b.size());
	b.insert(b.end(), symtab.begin(), symtab.end());
	const std::uint32_t str_off = static_cast<std::uint32_t>(b.size());
	b.insert(b.end(), strtab.begin(), strtab.end());
	const std::uint32_t shs_off = static_cast<std::uint32_t>(b.size());
	b.insert(b.end(), shstr.begin(), shstr.end());
	while (b.size() % 4)
		b.push_back(0);
	const std::uint32_t shoff = static_cast<std::uint32_t>(b.size());
	auto sh = [&](std::uint32_t name, std::uint32_t type, std::uint32_t off, std::uint32_t size, std::uint32_t link,
	              std::uint32_t entsize) {
		const std::uint32_t v[10] = {name, type, 0, 0, off, size, link, 0, 4, entsize};
		for (std::uint32_t x : v)
			app32(b, x);
	};
	sh(0, 0, 0, 0, 0, 0);
	sh(1, 2, sym_off, static_cast<std::uint32_t>(symtab.size()), 2, 16);  // .symtab -> .strtab
	sh(9, 3, str_off, static_cast<std::uint32_t>(strtab.size()), 0, 0);
	sh(17, 3, shs_off, static_cast<std::uint32_t>(shstr.size()), 0, 0);
	put32(b, 32, shoff);
	put16(b, 46, 40);
	put16(b, 48, 4);
	put16(b, 50, 3);
	return b;
}

// The synthetic program. Each function is reached by exactly one layer:
//   _start   the ELF entry (L0)
//   f_a      jal from _start (L1)
//   f_b      only a symbol, or the prologue after f_a's "jr ra" (L2) when stripped
//   f_b_mid  a jal target that is also a backward-branch label inside f_b's body: the function
//            start wins and splits f_b there (the S1 lesson)
//   f_ptr    only an address built by lui/addiu in _start and called through jalr (L2 pointer)
//   f_data   only a word in the data segment (L2 data word)
//   f_dead   only a symbol: unreached when stripped
struct Synth {
	Asm a{kText};
	std::vector<std::uint32_t> words;
	std::vector<std::uint8_t> stripped, unstripped;
	std::uint32_t at(const char *l) const { return a.addr(l); }
};

Synth make_synth()
{
	Synth s;
	Asm &a = s.a;
	a.label("_start");
	a.lui(sp, 0x0020);
	a.jal("f_a");
	a.nop();
	a.jal("f_b_mid");
	a.nop();
	a.la(t9, "f_ptr");
	a.jalr(ra, t9);
	a.nop();
	a.addiu(a0, zero, 0);
	a.addiu(v1, zero, 4);  // Exit
	a.syscall();
	a.label("spin");
	a.b("spin");
	a.nop();

	a.label("f_a");
	a.addiu(sp, sp, -16);
	a.beq(a0, zero, "f_a_out");
	a.nop();
	a.addiu(a0, a0, -1);
	a.label("f_a_out");
	a.addiu(sp, sp, 16);
	a.jr(ra);
	a.nop();

	a.label("f_b");
	a.addiu(sp, sp, -32);
	a.addiu(a1, zero, 7);
	a.label("f_b_mid");
	a.addiu(a0, a0, -1);
	a.bne(a0, zero, "f_b_mid");
	a.nop();
	a.jr(ra);
	a.nop();

	a.label("f_ptr");
	a.addiu(v0, zero, 1);
	a.jr(ra);
	a.nop();

	a.label("f_data");
	a.addiu(v0, zero, 2);
	a.jr(ra);
	a.nop();

	a.label("f_dead");
	a.addiu(v0, zero, 3);
	a.jr(ra);
	a.nop();
	for (int k = 0; k < 8; ++k)  // padding: unreached zero words
		a.nop();
	s.words = a.finish();

	std::vector<std::uint32_t> data = {0x12345678u, s.at("f_data"), 0x00000003u, 0u};
	const std::vector<ElfSeg> segs = {ElfSeg{kText, to_bytes(s.words), 0, 5}, ElfSeg{kData, to_bytes(data), 64, 6}};
	s.stripped = make_elf(kText, segs);
	std::vector<Sym> syms;
	for (const char *n : {"_start", "f_a", "f_b", "f_ptr", "f_data", "f_dead"})
		syms.push_back(Sym{n, s.at(n)});
	s.unstripped = add_symbols(s.stripped, syms);
	return s;
}

rc::ElfImage load(const std::vector<std::uint8_t> &b)
{
	rc::ElfImage e;
	std::string err;
	if (!rc::load_elf(b, e, err))
		t::fail(__FILE__, __LINE__, "load_elf: " + err);
	return e;
}

std::set<std::uint32_t> starts(const rc::Discovery &d)
{
	std::set<std::uint32_t> out;
	for (const rc::Function &f : d.functions())
		out.insert(f.address);
	return out;
}

// The invariants every function map must hold: ascending unique starts, no overlap, each
// function inside one code range, every covered word owned by exactly one function, and every
// function start the owner of itself (a start is never an internal label of another function).
void check_map(const rc::Discovery &d)
{
	const auto &fs = d.functions();
	for (std::size_t k = 0; k < fs.size(); ++k) {
		CHECK(fs[k].size >= 4 && fs[k].size % 4 == 0);
		CHECK(d.covered(fs[k].address));
		if (k > 0) {
			CHECK(fs[k - 1].address < fs[k].address);
			CHECK(fs[k - 1].address + fs[k - 1].size <= fs[k].address);
		}
		const rc::Function *o = d.owner(fs[k].address);
		CHECK(o != nullptr && o->address == fs[k].address);
		for (std::uint32_t p = fs[k].address; p < fs[k].address + fs[k].size; p += 4) {
			const rc::Function *w = d.owner(p);
			CHECK(w == &fs[k]);
		}
	}
}

// The translator side of the entry rule: the analyzer's starts, given to rc-codegen's analysis as extra
// entries, are each one row of the entry table, in their own window, marked a function start.
void check_d81(const rc::ElfImage &elf, const rc::Discovery &d)
{
	rc::AnalyzeOptions opt;
	for (const rc::Function &f : d.functions())
		opt.extra_entries.push_back(f.address);
	rc::Program p;
	std::string err;
	CHECK(p.analyze(elf, opt, err));
	CHECK_EQ(err, std::string());
	std::set<std::uint32_t> rows;
	for (const rc::EntryRow &r : p.entry_table()) {
		CHECK(rows.insert(r.pc).second);  // one row per pc
		CHECK_EQ(r.unit, rc::unit_window(r.pc));
	}
	for (const rc::Function &f : d.functions()) {
		CHECK(rows.count(f.address) == 1);
		CHECK((p.entry_why(f.address) & rc::kWhyFunctionStart) != 0);
	}
}

std::string work_dir(const std::string &name)
{
	const std::string dir = std::string(RC_TEST_WORK) + "/analyze/" + name;
	fs::create_directories(dir);
	return dir;
}

void write_file(const std::string &path, const std::string &text)
{
	std::ofstream f(path, std::ios::binary | std::ios::trunc);
	f.write(text.data(), static_cast<std::streamsize>(text.size()));
}

// tools/facts' linter (and with an ELF, the export check) on a file this analyzer wrote.
void check_facts_lint(const std::string &facts, const std::string &elf)
{
	if (std::system("python3 -c 0 >/dev/null 2>&1") != 0)
		return;  // no Python on this machine: the linter runs in CI's translator job
	const std::string tool = std::string(RC_SOURCE_DIR) + "/../tools/facts/facts.py";
	if (!std::ifstream(tool).good())
		return;  // the public source snapshot has no tools/facts
	std::string cmd = "python3 -I '" + tool + "' check '" + facts + "'";
	if (!elf.empty())
		cmd += " --elf '" + elf + "'";
	CHECK_EQ(std::system((cmd + " >/dev/null 2>&1").c_str()), 0);
}

void print_levels(const char *what, const rc::Discovery &d)
{
	static const char *const names[] = {"entry", "symbols", "heuristic"};
	for (std::size_t k = 0; k < d.levels().size(); ++k) {
		const rc::LevelCoverage &c = d.levels()[k];
		std::printf("  %s %-9s functions %u coverage %.4f nonzero %.4f\n", what, names[k], c.functions, c.coverage(),
		            c.coverage_nonzero());
	}
}

}  // namespace

RC_TEST(analyze, synthetic_stripped)
{
	const Synth s = make_synth();
	const rc::ElfImage elf = load(s.stripped);
	CHECK(elf.symbols.empty());
	CHECK(elf.sections.empty());
	rc::Discovery d;
	std::string err;
	CHECK(d.run(elf, rc::DiscoverOptions{}, err));
	print_levels("stripped", d);
	CHECK_EQ(d.levels().size(), std::size_t{3});

	// L0+L1 from the entry: _start, f_a and f_b_mid (both by jal).
	const std::uint32_t text = static_cast<std::uint32_t>(s.words.size() * 4);
	const std::uint32_t pad = 8 * 4, dead = 3 * 4;
	CHECK_EQ(d.levels()[0].text_bytes, text);
	CHECK_EQ(d.levels()[0].functions, 3u);
	CHECK_EQ(d.levels()[0].covered_bytes, s.at("f_b") - kText + (s.at("f_ptr") - s.at("f_b_mid")));
	CHECK_EQ(d.levels()[1].covered_bytes, d.levels()[0].covered_bytes);  // no symbols
	// L2: f_ptr (lui/addiu), f_data (data word), f_b (prologue after f_a's jr ra).
	const rc::HeuristicStats &h = d.heuristics();
	CHECK_EQ(h.accepted_pointer, 1u);
	CHECK_EQ(h.accepted_data_word, 1u);
	CHECK_EQ(h.accepted_prologue, 1u);
	CHECK_EQ(d.levels()[2].covered_bytes, text - pad - dead);
	CHECK_EQ(d.levels()[2].nonzero_bytes, text - pad - 4);  // f_dead's slot nop is an unreached zero
	CHECK(d.levels()[2].coverage_nonzero() > 0.90);

	const std::set<std::uint32_t> want = {s.at("_start"), s.at("f_a"), s.at("f_b"), s.at("f_b_mid"), s.at("f_ptr"),
	                                      s.at("f_data")};
	CHECK(starts(d) == want);
	CHECK(!d.covered(s.at("f_dead")));
	CHECK_EQ(d.unresolved_jalr(), 1u);
	CHECK_EQ(d.unresolved_jr(), 0u);
	CHECK_EQ(d.syscalls().size(), std::size_t{1});
	CHECK_EQ(d.syscalls().count(4), std::size_t{1});
	check_map(d);
	check_d81(elf, d);

	const auto &f = d.functions();
	auto find = [&](std::uint32_t a) -> const rc::Function & {
		for (const rc::Function &x : f)
			if (x.address == a)
				return x;
		return f.front();
	};
	CHECK_EQ(std::string(rc::origin_name(find(s.at("_start")).origin)), std::string("entry"));
	CHECK_EQ(std::string(rc::origin_name(find(s.at("f_a")).origin)), std::string("call"));
	CHECK_EQ(std::string(rc::origin_name(find(s.at("f_b")).origin)), std::string("prologue"));
	CHECK_EQ(std::string(rc::origin_name(find(s.at("f_ptr")).origin)), std::string("pointer"));
	CHECK_EQ(std::string(rc::origin_name(find(s.at("f_data")).origin)), std::string("pointer"));
	// The function start wins over the internal label: f_b ends where f_b_mid starts.
	CHECK_EQ(find(s.at("f_b")).size, s.at("f_b_mid") - s.at("f_b"));
	CHECK_EQ(d.owner(s.at("f_b_mid"))->address, s.at("f_b_mid"));
	// _start's body runs through the spin loop only, not into f_a.
	CHECK_EQ(find(s.at("_start")).size, s.at("f_a") - kText);
}

RC_TEST(analyze, synthetic_unstripped)
{
	const Synth s = make_synth();
	const rc::ElfImage elf = load(s.unstripped);
	CHECK_EQ(elf.symbols.size(), std::size_t{6});
	CHECK_EQ(elf.sections.size(), std::size_t{4});
	CHECK_EQ(elf.sections[1].name, std::string(".symtab"));
	rc::Discovery d;
	std::string err;
	CHECK(d.run(elf, rc::DiscoverOptions{}, err));
	print_levels("unstripped", d);
	const std::uint32_t text = static_cast<std::uint32_t>(s.words.size() * 4);
	CHECK_EQ(d.levels()[0].functions, 3u);
	CHECK_EQ(d.levels()[1].functions, 7u);  // + f_b, f_ptr, f_data, f_dead
	CHECK_EQ(d.levels()[1].covered_bytes, text - 8 * 4);
	CHECK_EQ(d.levels()[1].coverage_nonzero(), 1.0);
	CHECK_EQ(d.levels()[2].covered_bytes, d.levels()[1].covered_bytes);
	CHECK_EQ(d.heuristics().candidates, 0u);  // everything already reached
	for (const rc::Function &f : d.functions()) {
		const char *o = rc::origin_name(f.origin);
		if (f.address == s.at("_start"))
			CHECK_EQ(std::string(o), std::string("entry"));  // entry outranks its symbol
		else if (f.address == s.at("f_b_mid"))
			CHECK_EQ(std::string(o), std::string("call"));
		else
			CHECK_EQ(std::string(o), std::string("symbol"));
	}
	check_map(d);
	check_d81(elf, d);

	// --no-symbols on the unstripped file equals the stripped run.
	rc::DiscoverOptions ns;
	ns.use_symbols = false;
	rc::Discovery d2;
	CHECK(d2.run(elf, ns, err));
	rc::Discovery d3;
	CHECK(d3.run(load(s.stripped), rc::DiscoverOptions{}, err));
	CHECK(starts(d2) == starts(d3));
	CHECK_EQ(d2.levels()[2].covered_bytes, d3.levels()[2].covered_bytes);

	// Level 1 only: no heuristic row, no heuristic starts.
	rc::DiscoverOptions l1;
	l1.level = 1;
	l1.use_symbols = false;
	rc::Discovery d4;
	CHECK(d4.run(elf, l1, err));
	CHECK_EQ(d4.levels().size(), std::size_t{2});
	CHECK_EQ(d4.functions().size(), std::size_t{3});
}

// Extra (learned) entries are function starts with origin "learned", and one at an internal
// label splits the function that held it, as a call target does.
RC_TEST(analyze, learned_entry_splits)
{
	const Synth s = make_synth();
	const rc::ElfImage elf = load(s.stripped);
	rc::DiscoverOptions opt;
	opt.extra_entries = {s.at("f_a_out"), s.at("f_dead")};
	rc::Discovery d;
	std::string err;
	CHECK(d.run(elf, opt, err));
	CHECK(d.is_function_start(s.at("f_a_out")));
	CHECK(d.covered(s.at("f_dead")));
	CHECK_EQ(d.owner(s.at("f_a_out"))->address, s.at("f_a_out"));
	CHECK_EQ(std::string(rc::origin_name(d.owner(s.at("f_a_out"))->origin)), std::string("learned"));
	CHECK_EQ(d.owner(s.at("f_a"))->size, s.at("f_a_out") - s.at("f_a"));
	check_map(d);
	check_d81(elf, d);
}

// L2's lui/addiu pairs split by a transfer, as GCC schedules them (TTT's CPU AI picks a callback
// at 0x00388bc4 and 0x00388c58 this way; the missed 0x00386910 ended the game thread in a fight):
//   lui a0, %hi(f_slot) ; b L2 ; addiu a0, a0, %lo(f_slot)            (the low half in a slot)
//   beql v0, zero, L3 ; lui a0, %hi(f_target) ... L3: addiu a0, a0, %lo(f_target)
// Neither callee is reached any other way.
RC_TEST(analyze, lui_pairs_across_transfers)
{
	auto build = [](std::uint32_t slot_addr, std::uint32_t target_addr) {
		auto hi = [](std::uint32_t v) { return (v + 0x8000u) >> 16; };
		auto lo = [](std::uint32_t v) { return static_cast<int>(static_cast<std::int16_t>(v & 0xFFFFu)); };
		Asm a{kText};
		a.label("_start");
		a.lui(sp, 0x0020);
		a.beq(a0, zero, "L1");
		a.nop();
		a.lui(a0, hi(slot_addr));
		a.b("L2");
		a.addiu(a0, a0, lo(slot_addr));
		a.label("L1");
		a.beql(v0, zero, "L3");
		a.lui(a0, hi(target_addr));
		a.b("L2b");
		a.nop();
		a.label("L3");
		a.addiu(a0, a0, lo(target_addr));
		a.label("L2");
		a.jalr(ra, a0);
		a.nop();
		a.label("L2b");
		a.addiu(v1, zero, 4);  // Exit
		a.syscall();
		a.label("spin");
		a.b("spin");
		a.nop();
		a.label("f_slot");
		a.addiu(v0, zero, 1);
		a.jr(ra);
		a.nop();
		a.label("f_target");
		a.addiu(v0, zero, 2);
		a.jr(ra);
		a.nop();
		return a;
	};
	const Asm first = build(0, 0);  // the layout does not depend on the immediates
	const Asm a = build(first.addr("f_slot"), first.addr("f_target"));
	const rc::ElfImage elf = load(make_elf(kText, {ElfSeg{kText, to_bytes(a.finish()), 0, 5}}));
	rc::Discovery d;
	std::string err;
	CHECK(d.run(elf, rc::DiscoverOptions{}, err));
	CHECK(d.is_function_start(a.addr("f_slot")));
	CHECK(d.is_function_start(a.addr("f_target")));
	CHECK_EQ(d.heuristics().accepted_pointer, 2u);
	check_map(d);
}

// The tentative-decode gate refuses a pointer into a run with a reserved word or a branch in a
// delay slot; the heuristics never make a covered address (an internal label) a function.
RC_TEST(analyze, gate_and_labels)
{
	Asm a{kText};
	a.label("_start");
	a.la(t0, "bad");     // a pointer to code with a reserved word: refused
	a.la(t1, "inner");   // a pointer to an internal label of _start: covered, never a function
	a.label("inner");
	a.addiu(t2, t2, 1);
	a.bne(t2, zero, "inner");
	a.nop();
	a.jr(ra);
	a.nop();
	a.label("bad");
	a.addiu(v0, zero, 1);
	a.nop();             // replaced below by a word the decoder calls reserved
	a.jr(ra);
	a.nop();
	const std::vector<std::uint32_t> w0 = a.finish();
	// Patch the probe word at bad + 4 to a word the decoder calls reserved.
	std::vector<std::uint32_t> words = w0;
	std::uint32_t reserved = 0;
	for (std::uint32_t op = 0; op < 64 && reserved == 0; ++op)
		if (rc::Insn(0, op << 26).has(rc::F_RESERVED))
			reserved = op << 26;
	CHECK(reserved != 0);
	words[(a.addr("bad") + 4 - kText) / 4] = reserved;
	const rc::ElfImage elf = load(make_elf(kText, {ElfSeg{kText, to_bytes(words), 0, 5}}));
	rc::Discovery d;
	std::string err;
	CHECK(d.run(elf, rc::DiscoverOptions{}, err));
	CHECK(!d.is_function_start(a.addr("bad")));
	CHECK(!d.covered(a.addr("bad")));
	CHECK(!d.is_function_start(a.addr("inner")));
	CHECK_EQ(d.heuristics().rejected, 1u);
	CHECK_EQ(d.functions().size(), std::size_t{1});
	check_map(d);
}

RC_TEST(analyze, facts_canonical_and_lint)
{
	const Synth s = make_synth();
	for (int unstripped = 0; unstripped < 2; ++unstripped) {
		const std::vector<std::uint8_t> &bytes = unstripped ? s.unstripped : s.stripped;
		const rc::ElfImage elf = load(bytes);
		rc::Discovery d;
		std::string err;
		CHECK(d.run(elf, rc::DiscoverOptions{}, err));
		const std::string text = rc::facts_text(elf, d);
		// The marker at lines 1, 33, 65, ... and nowhere else; LF only; a final LF.
		const std::string m = rc::facts_marker_line();
		std::size_t line = 1, pos = 0, markers = 0;
		while (pos < text.size()) {
			const std::size_t nl = text.find('\n', pos);
			CHECK(nl != std::string::npos);
			const std::string l = text.substr(pos, nl - pos);
			CHECK_EQ(l == m, (line - 1) % 32 == 0);
			markers += l == m;
			CHECK(l.size() <= 160);
			pos = nl + 1;
			++line;
		}
		CHECK(markers >= 2);
		CHECK(text.find("tool = \"rc-analyze\"") != std::string::npos);
		const std::string dir = work_dir(unstripped ? "unstripped" : "stripped");
		write_file(dir + "/program.elf", std::string(bytes.begin(), bytes.end()));
		write_file(dir + "/program.facts.toml", text);
		check_facts_lint(dir + "/program.facts.toml", dir + "/program.elf");
	}
}

// L3: GCC-shaped switch statements (H2: our own assembler). The tables live in a read-only data
// segment (".rodata"), one of them at an address whose %lo is negative:
//   sw_dense   cases 0-3, sltiu + beq to the default with sll in its slot, lui/addiu base
//   sw_lo      cases 0-4, bne over a branch to the default, lui base + lw %lo(T), addu b, s
//   sw_sparse  cases 10-17 (addiu -10 first), six of eight entries the default
//   not_switch the same sll/lui/addu/lw/jr shape with no bound check: stays unresolved
//   fn_ptr     jr through a loaded function pointer: stays unresolved
constexpr std::uint32_t kRodata = 0x0011F000u;
constexpr std::uint32_t kTabDense = 0x0011FFF0u;  // %lo = 0xFFF0 (negative), %hi = 0x0012
constexpr std::uint32_t kTabLo = 0x00120010u;
constexpr std::uint32_t kTabSparse = 0x00120040u;
constexpr std::uint32_t kTabFake = 0x00120080u;
std::uint32_t hi16(std::uint32_t v) { return (v + 0x8000u) >> 16; }
int lo16(std::uint32_t v) { return static_cast<std::int16_t>(v & 0xFFFFu); }

struct Switches {
	Asm a{kText};
	std::vector<std::uint32_t> words;
	std::vector<std::uint8_t> elf;
	std::uint32_t at(const char *l) const { return a.addr(l); }
};

Switches make_switches()
{
	Switches s;
	Asm &a = s.a;
	a.label("_start");
	a.lui(sp, 0x0020);
	for (const char *f : {"sw_dense", "sw_lo", "sw_sparse", "not_switch", "fn_ptr"}) {
		a.jal(f);
		a.nop();
	}
	a.label("spin");
	a.b("spin");
	a.nop();

	a.label("sw_dense");
	a.sltiu(v0, a0, 4);
	a.beq(v0, zero, "d_def");
	a.sll(v0, a0, 2);
	a.lui(v1, hi16(kTabDense));
	a.addiu(v1, v1, lo16(kTabDense));
	a.addu(v0, v0, v1);
	a.lw(v0, 0, v0);
	a.jr(v0);
	a.nop();
	for (int k = 0; k < 4; ++k) {
		a.label("d_c" + std::to_string(k));
		a.addiu(v0, zero, 10 + k);
		a.jr(ra);
		a.nop();
	}
	a.label("d_def");
	a.addiu(v0, zero, -1);
	a.jr(ra);
	a.nop();

	a.label("sw_lo");
	a.addiu(sp, sp, -16);
	a.sltiu(t0, a1, 5);
	a.bne(t0, zero, "l_go");
	a.nop();
	a.b("l_def");
	a.nop();
	a.label("l_go");
	a.sll(t1, a1, 2);
	a.lui(t2, hi16(kTabLo));
	a.addu(t1, t2, t1);  // base first
	a.lw(t3, lo16(kTabLo), t1);
	a.jr(t3);
	a.nop();
	for (int k = 0; k < 5; ++k) {
		a.label("l_c" + std::to_string(k));
		a.addiu(v0, zero, 20 + k);
		a.b("l_out");
		a.nop();
	}
	a.label("l_def");
	a.addiu(v0, zero, -2);
	a.label("l_out");
	a.addiu(sp, sp, 16);
	a.jr(ra);
	a.nop();

	a.label("sw_sparse");
	a.addiu(a0, a0, -10);
	a.sltiu(v0, a0, 8);
	a.beq(v0, zero, "s_def");
	a.nop();
	a.sll(v0, a0, 2);
	a.lui(v1, hi16(kTabSparse));
	a.addiu(v1, v1, lo16(kTabSparse));
	a.addu(v0, v0, v1);
	a.lw(v0, 0, v0);
	a.jr(v0);
	a.nop();
	a.label("s_c10");
	a.addiu(v0, zero, 30);
	a.jr(ra);
	a.nop();
	a.label("s_c17");
	a.addiu(v0, zero, 37);
	a.jr(ra);
	a.nop();
	a.label("s_def");
	a.addiu(v0, zero, -3);
	a.jr(ra);
	a.nop();

	a.label("not_switch");
	a.sll(v0, a0, 2);
	a.lui(v1, hi16(kTabFake));
	a.addiu(v1, v1, lo16(kTabFake));
	a.addu(v0, v0, v1);
	a.lw(v0, 0, v0);
	a.jr(v0);
	a.nop();
	a.label("n_c0");
	a.addiu(v0, zero, 40);
	a.jr(ra);
	a.nop();

	a.label("fn_ptr");
	a.lw(t9, 0, a0);
	a.jr(t9);
	a.nop();
	for (int k = 0; k < 4; ++k)
		a.nop();
	s.words = a.finish();

	std::vector<std::uint32_t> ro((kTabFake + 16 - kRodata) / 4, 0u);
	auto put = [&](std::uint32_t tab, std::uint32_t k, std::uint32_t v) { ro[(tab - kRodata) / 4 + k] = v; };
	for (std::uint32_t k = 0; k < 4; ++k)
		put(kTabDense, k, s.at(("d_c" + std::to_string(k)).c_str()));
	for (std::uint32_t k = 0; k < 5; ++k)
		put(kTabLo, k, s.at(("l_c" + std::to_string(k)).c_str()));
	for (std::uint32_t k = 0; k < 8; ++k)
		put(kTabSparse, k, s.at("s_def"));
	put(kTabSparse, 0, s.at("s_c10"));
	put(kTabSparse, 7, s.at("s_c17"));
	put(kTabFake, 0, s.at("n_c0"));
	s.elf = make_elf(kText, {ElfSeg{kText, to_bytes(s.words), 0, 5}, ElfSeg{kRodata, to_bytes(ro), 0, 4}});
	return s;
}

RC_TEST(analyze, jump_tables)
{
	const Switches s = make_switches();
	const rc::ElfImage elf = load(s.elf);
	rc::DiscoverOptions l1;
	l1.level = 1;
	for (int level = 1; level <= 2; ++level) {
		rc::Discovery d;
		std::string err;
		CHECK(d.run(elf, level == 1 ? l1 : rc::DiscoverOptions{}, err));
		const auto &jts = d.jump_tables();
		CHECK_EQ(jts.size(), std::size_t{3});
		if (jts.size() != 3)
			return;
		CHECK_EQ(jts[0].table, kTabDense);
		CHECK_EQ(jts[0].count, 4u);
		CHECK_EQ(jts[1].table, kTabLo);
		CHECK_EQ(jts[1].count, 5u);
		CHECK_EQ(jts[2].table, kTabSparse);
		CHECK_EQ(jts[2].count, 8u);
		CHECK(d.owner(jts[0].site)->address == s.at("sw_dense"));
		CHECK(d.owner(jts[1].site)->address == s.at("sw_lo"));
		CHECK(d.owner(jts[2].site)->address == s.at("sw_sparse"));
		// not_switch and fn_ptr stay unresolved; at L1 nothing past either JR is reached, and at L2
		// n_c0 is found only as a data word (its fake table entry), so as a function start.
		CHECK_EQ(d.unresolved_jr(), 2u);
		CHECK_EQ(d.covered(s.at("n_c0")), level == 2);
		CHECK(d.internal_entries().count(s.at("n_c0")) == 0);
		// Targets: covered, internal entries of the owning function, never function starts.
		CHECK_EQ(d.internal_entries().size(), std::size_t{4 + 5 + 3});
		const std::pair<const char *, const char *> owned[] = {
		    {"d_c0", "sw_dense"}, {"d_c3", "sw_dense"}, {"l_c0", "sw_lo"}, {"l_c4", "sw_lo"},
		    {"s_c10", "sw_sparse"}, {"s_c17", "sw_sparse"}, {"s_def", "sw_sparse"}};
		for (const auto &o : owned) {
			CHECK(d.covered(s.at(o.first)));
			CHECK(d.internal_entries().count(s.at(o.first)) == 1);
			CHECK(!d.is_function_start(s.at(o.first)));
			CHECK(d.owner(s.at(o.first))->address == s.at(o.second));
		}
		std::set<std::uint32_t> want = {s.at("_start"), s.at("sw_dense"), s.at("sw_lo"), s.at("sw_sparse"),
		                                s.at("not_switch"), s.at("fn_ptr")};
		if (level == 2)
			want.insert(s.at("n_c0"));
		CHECK(starts(d) == want);
		check_map(d);

		// The facts: three [[jump_table]] rows, sorted by site, no targets; the linter accepts them.
		const std::string text = rc::facts_text(elf, d);
		std::size_t n = 0;
		for (std::size_t p = text.find("[[jump_table]]"); p != std::string::npos; p = text.find("[[jump_table]]", p + 1))
			++n;
		CHECK_EQ(n, std::size_t{3});
		CHECK(text.find("count = 8") != std::string::npos);
		const std::string dir = work_dir(level == 1 ? "jump_tables_l1" : "jump_tables_l2");
		write_file(dir + "/program.elf", std::string(s.elf.begin(), s.elf.end()));
		write_file(dir + "/program.facts.toml", text);
		check_facts_lint(dir + "/program.facts.toml", dir + "/program.elf");
	}
}

// A table rejected for its contents: an entry outside the code, a bound over 4,096, and a table
// that runs past its segment's file-backed bytes all leave the JR unresolved.
RC_TEST(analyze, jump_table_rejects)
{
	for (int variant = 0; variant < 3; ++variant) {
		Asm a{kText};
		a.label("_start");
		a.sltiu(v0, a0, variant == 1 ? 4097 : 2);
		a.beq(v0, zero, "def");
		a.sll(v0, a0, 2);
		const std::uint32_t tab = variant == 2 ? kRodata + 12 : kRodata;
		a.lui(v1, hi16(tab));
		a.addiu(v1, v1, lo16(tab));
		a.addu(v0, v0, v1);
		a.lw(v0, 0, v0);
		a.jr(v0);
		a.nop();
		a.label("c0");
		a.jr(ra);
		a.nop();
		a.label("def");
		a.jr(ra);
		a.nop();
		const std::vector<std::uint32_t> w = a.finish();
		std::vector<std::uint32_t> ro = {a.addr("c0"), variant == 0 ? 0x00400000u : a.addr("def"), a.addr("c0"),
		                                 a.addr("c0")};
		const rc::ElfImage elf =
		    load(make_elf(kText, {ElfSeg{kText, to_bytes(w), 0, 5}, ElfSeg{kRodata, to_bytes(ro), 64, 4}}));
		rc::Discovery d;
		std::string err;
		CHECK(d.run(elf, rc::DiscoverOptions{}, err));
		CHECK(d.jump_tables().empty());
		CHECK_EQ(d.unresolved_jr(), 1u);
		CHECK(d.internal_entries().empty());
	}
}

// Our F0 fixtures, when RC_FIXTURES_DIR is given.
RC_TEST(analyze, f0_fixtures)
{
	const std::string root = RC_FIXTURES_DIR;
	if (root.empty())
		t::skip("RC_FIXTURES_DIR not set");
	for (const char *name : {"cflow", "isa_probe"}) {
		const std::string path = root + "/f0/" + name + ".elf";
		rc::ElfImage elf;
		std::string err;
		CHECK(rc::load_elf_file(path, elf, err));
		for (int with_syms = 1; with_syms >= 0; --with_syms) {
			rc::DiscoverOptions opt;
			opt.use_symbols = with_syms != 0;
			rc::Discovery d;
			CHECK(d.run(elf, opt, err));
			std::printf("  %s (%s)\n", name, with_syms ? "symbols" : "stripped");
			print_levels(name, d);
			const auto &lv = d.levels();
			CHECK(lv[0].covered_bytes <= lv[1].covered_bytes && lv[1].covered_bytes <= lv[2].covered_bytes);
			CHECK(lv[2].coverage_nonzero() > 0.5);
			check_map(d);
			check_d81(elf, d);
			const std::string dir = work_dir(std::string("f0_") + name + (with_syms ? "_sym" : "_strip"));
			write_file(dir + "/program.facts.toml", rc::facts_text(elf, d));
			check_facts_lint(dir + "/program.facts.toml", path);
		}
	}
}
