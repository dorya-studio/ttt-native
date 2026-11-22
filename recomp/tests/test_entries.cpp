// SPDX-License-Identifier: GPL-3.0-or-later
//
// The entry rule: a function start is never taken over by an
// internal entry of another unit, two units never claim one entry address, and a conflict is a
// build error. These tests run the analyzer and the table assembly on our own synthetic programs
// (support/mips_asm.h, H2) and on hand-built claims and hand-built RcEntry tables; none compiles
// a module (e2e.entry_function_start_shared runs one). Background: a third-party static
// recompiler registered one function's start as an internal fallback entry of another function,
// and the later registration won.
#include <algorithm>
#include <string>
#include <vector>

#include "codegen/driver.h"
#include "rc_run.h"
#include "support/mips_asm.h"
#include "support/test.h"

using namespace mipsasm;

namespace {

constexpr std::uint32_t kText = 0x00100000u;  // window 0x40
constexpr std::uint32_t kW0 = kText >> 14;
constexpr std::uint32_t kW1 = kW0 + 1u;
constexpr std::uint32_t kW1Base = kText + 0x4000u;

// Three units' worth of code: main in window 0 calls "g" (whose start is also main's return
// point), calls "h" at the first word of window 1, branches backward into window 0 from window
// 1, and ends window 0 with a branch whose delay slot is the first word of window 1.
struct Sample {
	Asm a{kText};
	std::vector<std::uint8_t> elf;
	Sample()
	{
		a.move(s7, ra);
		a.jal("f");        // return point = "g"
		a.nop();
		a.label("g");      // a function start (called below) and an internal entry (return point)
		a.addiu(s0, s0, 1);
		a.jal("g2");
		a.nop();
		a.jal("h");        // h: the start of window 1
		a.nop();
		a.jal("edge");     // window 0's last branch, whose delay slot is h
		a.nop();
		a.jal("loop");     // window 1's backward branch into window 0
		a.nop();
		a.label("back");   // reached by a backward branch from window 1; a return point
		a.move(ra, s7);
		a.jr(ra);
		a.nop();
		a.label("f");
		a.jr(ra);
		a.nop();
		a.label("g2");
		a.j("g_tail");
		a.nop();
		a.label("g_tail");
		a.jr(ra);
		a.nop();
		while (a.pc() < kW1Base - 8u)
			a.nop();
		a.label("edge");
		a.nop();
		a.b("after_slot");  // at kW1Base - 4: its delay slot is kW1Base, a copy in window 0's unit
		a.label("h");       // == kW1Base: a call target (function start) and the slot above
		a.addiu(s1, s1, 1);
		a.label("after_slot");
		a.jr(ra);
		a.nop();
		a.label("loop");
		a.bne(zero, zero, "back");  // backward and cross-unit
		a.nop();
		a.j("loop");
		a.nop();
		elf = make_elf(kText, {ElfSeg{kText, to_bytes(a.finish()), 0, 5}});
	}
};

bool analyze(const std::vector<std::uint8_t> &bytes, rc::ElfImage &elf, rc::Program &p,
             const rc::AnalyzeOptions &opt, std::string &err)
{
	if (!rc::load_elf(bytes, elf, err))
		return false;
	return p.analyze(elf, opt, err);
}

bool contains(const std::string &s, const std::string &part) { return s.find(part) != std::string::npos; }

const rc::EntryRow *row_at(const rc::Program &p, std::uint32_t pc)
{
	for (const rc::EntryRow &r : p.entry_table())
		if (r.pc == pc)
			return &r;
	return nullptr;
}

// The invariants every assembled table keeps.
void check_table(const rc::Program &p)
{
	const std::vector<rc::EntryRow> &t = p.entry_table();
	CHECK_EQ(t.size(), p.entries().size());
	for (std::size_t k = 0; k < t.size(); ++k) {
		CHECK(p.is_insn(t[k].pc));
		CHECK(p.is_entry(t[k].pc));
		CHECK_EQ(t[k].unit, rc::unit_window(t[k].pc));
		CHECK(t[k].why != 0);
		if (k == 0 || t[k - 1].unit != t[k].unit) {
			CHECK_EQ(t[k].local, 1u);
		} else {
			CHECK(t[k - 1].pc < t[k].pc);
			CHECK_EQ(t[k].local, t[k - 1].local + 1u);
		}
		if (k > 0)
			CHECK(t[k - 1].pc < t[k].pc);
	}
}

}  // namespace

// The analyzer's own table: one row per pc, each in its own window's unit, and a function start
// that is also an internal entry (a return point, a slot copy's address) is one row whose
// reasons hold both. This is why the third-party failure cannot happen here: an entry is an
// address, its unit is the address's window, and every label of a unit runs the code at its
// own address.
RC_TEST(entries, table_invariants)
{
	Sample s;
	rc::ElfImage elf;
	rc::Program p;
	std::string err;
	REQUIRE(analyze(s.elf, elf, p, rc::AnalyzeOptions{}, err));
	check_table(p);
	CHECK_EQ(p.units().size(), 2u);

	const rc::EntryRow *g = row_at(p, s.a.addr("g"));
	REQUIRE(g != nullptr);
	CHECK_EQ(g->unit, kW0);
	CHECK((g->why & rc::kWhyReturn) != 0);  // the return point of "jal f"
	CHECK((g->why & rc::kWhyFunctionStart) == 0);  // nothing calls g directly in this sample

	const rc::EntryRow *h = row_at(p, kW1Base);
	REQUIRE(h != nullptr);
	CHECK_EQ(h->unit, kW1);  // window 0's unit holds a copy of it as a delay slot, never an entry
	CHECK((h->why & rc::kWhyCall) != 0);
	CHECK((h->why & rc::kWhyCrossUnit) != 0);

	const rc::EntryRow *back = row_at(p, s.a.addr("back"));
	REQUIRE(back != nullptr);
	CHECK_EQ(back->unit, kW0);
	CHECK((back->why & rc::kWhyBackward) != 0);
	CHECK((back->why & rc::kWhyReturn) != 0);  // also the return point of "jal loop"

	CHECK_EQ(p.entry_why(s.a.addr("f")), static_cast<std::uint16_t>(rc::kWhyCall));
	CHECK_EQ(p.entry_why(kText), static_cast<std::uint16_t>(rc::kWhyElfEntry));
	CHECK_EQ(p.entry_why(s.a.addr("edge") + 4u), 0u);  // the branch with the slot copy
	CHECK(contains(rc::why_names(h->why), "call target"));
}

// An internal label of one unit (a backward-branch target, as a later layer or a function-shaped
// unit might claim it) at another unit's function start: a build error naming both, the function
// start first. rc::translate fails and writes no file.
RC_TEST(entries, internal_label_at_function_start)
{
	Sample s;
	rc::ElfImage elf;
	rc::Program p;
	std::string err;
	rc::AnalyzeOptions opt;
	opt.test_claims.push_back(rc::EntryClaim{kW1Base, kW0, rc::kWhyBackward});
	CHECK(!analyze(s.elf, elf, p, opt, err));
	CHECK_MSG(contains(err, "entry conflict at 0x00104000: claimed by unit 00041 (call target, cross-unit target; "
	                        "a function start) and by unit 00040 (backward branch target; an internal entry)"),
	          err);
	CHECK_MSG(contains(err, "two units never share an entry address"), err);

	// The same through the driver: no generated file.
	rc::TranslateOptions to;
	to.analyze = opt;
	rc::TranslateResult r;
	std::string err2;
	CHECK(!rc::translate(elf, to, r, err2));
	CHECK_EQ(err2, err);
	CHECK(r.files.empty());

	// Order of the claims does not matter: the analyzer's claim is not "first registered wins".
	std::vector<rc::EntryClaim> c{{kW1Base, kW0, rc::kWhyBackward}, {kW1Base, kW1, rc::kWhyCall}};
	std::vector<rc::EntryRow> rows;
	rc::Program ok;
	REQUIRE(ok.analyze(elf, rc::AnalyzeOptions{}, err));
	std::string e1, e2;
	CHECK(!rc::assemble_entry_table(ok, c, rows, e1));
	std::reverse(c.begin(), c.end());
	CHECK(!rc::assemble_entry_table(ok, c, rows, e2));
	CHECK_EQ(e1, e2);
	CHECK(rows.empty());
}

// Overlapping units: two units claiming one internal address, and a unit claiming an address of
// another window when no other claim exists (window 0's unit holds a copy of window 1's first
// word as its last branch's delay slot: that copy is never an entry).
RC_TEST(entries, overlapping_units)
{
	Sample s;
	rc::ElfImage elf;
	rc::Program base;
	std::string err;
	REQUIRE(analyze(s.elf, elf, base, rc::AnalyzeOptions{}, err));

	const std::uint32_t after = s.a.addr("after_slot");  // window 1, an internal entry
	REQUIRE(base.is_entry(after));
	{
		rc::Program p;
		rc::AnalyzeOptions opt;
		opt.test_claims.push_back(rc::EntryClaim{after, kW0, rc::kWhySlotPair});
		CHECK(!p.analyze(elf, opt, err));
		CHECK_MSG(contains(err, "claimed by unit 00041 (") && contains(err, "and by unit 00040 (branch-in-slot target; "
		                                                                     "an internal entry)"),
		          err);
	}
	{
		// The slot copy: window 1's first word claimed by window 0's unit alone (hand-built, no
		// analyzer claim).
		std::vector<rc::EntryRow> rows;
		CHECK(!rc::assemble_entry_table(base, {{kW1Base, kW0, rc::kWhySlotPair}}, rows, err));
		CHECK_MSG(contains(err, "but the address belongs to unit 00041 (its own 16 KiB window)"), err);
	}
	{
		// A claim of a window-0 address by window 1's unit through the analyzer.
		rc::Program p;
		rc::AnalyzeOptions opt;
		opt.test_claims.push_back(rc::EntryClaim{s.a.addr("f"), kW1, rc::kWhyCrossUnit});
		CHECK(!p.analyze(elf, opt, err));
		CHECK_MSG(contains(err, "claimed by unit 00040 (") && contains(err, "and by unit 00041 (cross-unit target"),
		          err);
	}
}

// A jump-table target (layer L2-L5, N4: no producer yet, so the claim is hand-made) at a function
// start: claimed by the function's own unit it merges into the one row; claimed by another unit
// it is an error.
RC_TEST(entries, jump_table_target_at_function_start)
{
	Sample s;
	rc::ElfImage elf;
	std::string err;
	{
		rc::Program p;
		rc::AnalyzeOptions opt;
		opt.test_claims.push_back(rc::EntryClaim{s.a.addr("f"), kW0, rc::kWhyJumpTable});
		opt.test_claims.push_back(rc::EntryClaim{s.a.addr("g_tail"), kW0, rc::kWhyJumpTable});  // a new entry
		REQUIRE(analyze(s.elf, elf, p, opt, err));
		check_table(p);
		CHECK_EQ(p.entry_why(s.a.addr("f")), static_cast<std::uint16_t>(rc::kWhyCall | rc::kWhyJumpTable));
		CHECK_EQ(p.entry_why(s.a.addr("g_tail")), static_cast<std::uint16_t>(rc::kWhyJumpTable));
		CHECK(p.is_label(s.a.addr("g_tail")));
	}
	{
		rc::Program p;
		rc::AnalyzeOptions opt;
		opt.test_claims.push_back(rc::EntryClaim{kW1Base, kW0, rc::kWhyJumpTable});
		CHECK(!p.analyze(elf, opt, err));
		CHECK_MSG(contains(err, "unit 00041 (call target, cross-unit target; a function start) and by unit 00040 "
		                        "(jump-table target; an internal entry)"),
		          err);
	}
}

// Duplicate declared entries (the ELF entry point, a function symbol given twice, an extra entry
// given twice, one equal to a call target) name one address of one unit: one row, the reasons
// merged, and the generated table has one line for it. Two units declaring one start is an
// error naming both as function starts.
RC_TEST(entries, duplicate_declared)
{
	Sample s;
	rc::ElfImage elf;
	std::string err;
	REQUIRE(rc::load_elf(s.elf, elf, err));
	const std::uint32_t g = s.a.addr("g"), f = s.a.addr("f");
	elf.symbols.push_back(rc::Symbol{"g", g, 0, true});
	elf.symbols.push_back(rc::Symbol{"g_alias", g, 0, true});
	elf.symbols.push_back(rc::Symbol{"start", kText, 0, true});
	rc::TranslateOptions to;
	to.analyze.extra_entries = {f, f, g, kText};
	rc::TranslateResult r;
	REQUIRE(rc::translate(elf, to, r, err));
	check_table(r.prog);
	CHECK_EQ(r.prog.entry_why(g), static_cast<std::uint16_t>(rc::kWhySymbol | rc::kWhyExtra | rc::kWhyReturn));
	CHECK_EQ(r.prog.entry_why(f), static_cast<std::uint16_t>(rc::kWhyExtra | rc::kWhyCall));
	CHECK_EQ(r.prog.entry_why(kText), static_cast<std::uint16_t>(rc::kWhyElfEntry | rc::kWhySymbol | rc::kWhyExtra));
	const rc::GeneratedFile *mod = nullptr;
	for (const rc::GeneratedFile &file : r.files)
		if (file.name == "rc_module.c")
			mod = &file;
	REQUIRE(mod != nullptr);
	auto count = [&](const std::string &needle) {
		std::size_t n = 0;
		for (std::size_t at = mod->text.find(needle); at != std::string::npos; at = mod->text.find(needle, at + 1))
			++n;
		return n;
	};
	CHECK_EQ(count("{0x00100000u, "), 1u);
	CHECK_EQ(count("{0x0010000Cu, "), 1u);  // g
	CHECK_EQ(count("#define RC_N_ENTRIES " + std::to_string(r.prog.entry_table().size()) + "u"), 1u);

	std::vector<rc::EntryRow> rows;
	CHECK(!rc::assemble_entry_table(r.prog, {{g, kW0, rc::kWhySymbol}, {g, kW1, rc::kWhyExtra}}, rows, err));
	CHECK_MSG(contains(err, "claimed by unit 00040 (function symbol; a function start) and by unit 00041 "
	                        "(extra entry; a function start)"),
	          err);
}

// A claim must be an aligned instruction start of the analyzed code: not a delay slot that is
// never entered, not a word outside the code, not a misaligned address.
RC_TEST(entries, not_an_instruction)
{
	Sample s;
	rc::ElfImage elf;
	rc::Program p;
	std::string err;
	REQUIRE(analyze(s.elf, elf, p, rc::AnalyzeOptions{}, err));
	const std::uint32_t slot = s.a.addr("f") + 4u;  // jr ra's delay slot
	REQUIRE(!p.is_insn(slot));
	for (std::uint32_t pc : {slot, kText + 0x10000u, s.a.addr("g") + 2u}) {
		std::vector<rc::EntryRow> rows;
		CHECK(!rc::assemble_entry_table(p, {{pc, rc::unit_window(pc), rc::kWhyJumpTable}}, rows, err));
		CHECK_MSG(contains(err, "not an instruction start of the analyzed code"), err);
	}
}

// The table assembly itself: independent of claim order, local numbers 1..n per unit in pc order,
// and the empty claim list gives the empty table.
RC_TEST(entries, assemble_order_and_numbers)
{
	Sample s;
	rc::ElfImage elf;
	rc::Program p;
	std::string err;
	REQUIRE(analyze(s.elf, elf, p, rc::AnalyzeOptions{}, err));
	std::vector<rc::EntryClaim> claims;
	for (const rc::EntryRow &row : p.entry_table())
		claims.push_back(rc::EntryClaim{row.pc, row.unit, row.why});
	std::reverse(claims.begin(), claims.end());
	claims.push_back(claims.front());  // a repeated claim merges
	std::vector<rc::EntryRow> rows;
	REQUIRE(rc::assemble_entry_table(p, claims, rows, err));
	REQUIRE(rows.size() == p.entry_table().size());
	for (std::size_t k = 0; k < rows.size(); ++k) {
		CHECK_EQ(rows[k].pc, p.entry_table()[k].pc);
		CHECK_EQ(rows[k].unit, p.entry_table()[k].unit);
		CHECK_EQ(rows[k].local, p.entry_table()[k].local);
		CHECK_EQ(rows[k].why, p.entry_table()[k].why);
	}
	CHECK(rc::assemble_entry_table(p, {}, rows, err));
	CHECK(rows.empty());
}

// The host's side (rc_run_check_entries, which both loads apply): a hand-built RcEntry table is
// accepted only when it keeps the rule.
RC_TEST(entries, host_table_check)
{
	static const RcUnit units[2] = {nullptr, nullptr};
	auto check = [](std::vector<RcEntry> e) {
		RcModule m{};
		m.units = units;
		m.n_units = 2;
		m.n_entries = static_cast<std::uint32_t>(e.size());
		m.entries = e.data();
		return rc_run_check_entries(&m);
	};
	const std::vector<RcEntry> good{{0x00100000u, 0, 1}, {0x00100010u, 0, 2}, {0x00104000u, 1, 1}, {0x00104008u, 1, 2}};
	CHECK_EQ(check(good), 0);
	CHECK_EQ(check({}), 0);
	// The same pc twice (the later row would shadow the earlier one in a "last wins" table).
	CHECK_EQ(check({{0x00100000u, 0, 1}, {0x00104000u, 1, 1}, {0x00104000u, 0, 2}}), -1);
	CHECK_EQ(check({{0x00100000u, 0, 1}, {0x00104000u, 1, 1}, {0x00104000u, 1, 2}}), -1);
	// A pc of window 1 dispatched into window 0's unit.
	CHECK_EQ(check({{0x00100000u, 0, 1}, {0x00104000u, 0, 2}}), -1);
	// One window split over two units.
	CHECK_EQ(check({{0x00100000u, 0, 1}, {0x00100004u, 1, 1}}), -1);
	// Unsorted, a bad unit index, a repeated or skipped local number, a misaligned pc.
	CHECK_EQ(check({{0x00104000u, 1, 1}, {0x00100000u, 0, 1}}), -1);
	CHECK_EQ(check({{0x00100000u, 2, 1}}), -1);
	CHECK_EQ(check({{0x00100000u, 0, 1}, {0x00100004u, 0, 1}}), -1);
	CHECK_EQ(check({{0x00100000u, 0, 2}}), -1);
	CHECK_EQ(check({{0x00100002u, 0, 1}}), -1);
}
