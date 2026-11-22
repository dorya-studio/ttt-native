// SPDX-License-Identifier: GPL-3.0-or-later
#include "program.h"

#include <algorithm>
#include <cstdio>

namespace rc {

// A branch or jump B in the delay slot of A. MIPS leaves this UNPREDICTABLE, but the EE has a
// hardware reading: ps2autotests cpu/ee/branchdelay (beq t0,t0 with another beq t0,t0 in its
// slot) prints "beq: delay branch: 00000002", i.e. A's target ran as B's delay slot and
// execution went on at B's target. ARMSX2's interpreter differs: it
// runs A's pc + 8 as B's slot and ends at A's target (Interpreter.cpp:266-300), which reads 1.
// When A takes its target from a register (JR/JALR), B's slot is not known statically: that
// case, SYSCALL and ERET in a slot, and a slot outside the image stay RC_FATAL_BAD_SLOT.
SlotKind slot_kind(const Insn &a, const Insn &s, bool slot_has_word)
{
	if (!slot_has_word || s.has(F_SYSCALL) || s.op == Op::ERET)
		return SlotKind::Bad;
	if (!s.has_delay_slot() || s.has(F_RESERVED))
		return SlotKind::Plain;
	return a.has(F_JREG) ? SlotKind::Bad : SlotKind::Transfer;
}

std::uint8_t *Program::slot(std::uint32_t a)
{
	if (a & 3u)
		return nullptr;
	for (Range &r : ranges_) {
		const std::uint32_t off = a - r.base;
		if (a >= r.base && (off >> 2) < r.f.size())
			return &r.f[off >> 2];
	}
	return nullptr;
}

std::uint16_t *Program::why_slot(std::uint32_t a)
{
	if (a & 3u)
		return nullptr;
	for (Range &r : ranges_) {
		const std::uint32_t off = a - r.base;
		if (a >= r.base && (off >> 2) < r.why.size())
			return &r.why[off >> 2];
	}
	return nullptr;
}

std::uint16_t Program::entry_why(std::uint32_t a) const
{
	if (a & 3u)
		return 0;
	for (const Range &r : ranges_) {
		const std::uint32_t off = a - r.base;
		if (a >= r.base && (off >> 2) < r.why.size())
			return (r.f[off >> 2] & kEntry) ? r.why[off >> 2] : 0;
	}
	return 0;
}

std::uint8_t Program::flags(std::uint32_t a) const
{
	if (a & 3u)
		return 0;
	for (const Range &r : ranges_) {
		const std::uint32_t off = a - r.base;
		if (a >= r.base && (off >> 2) < r.f.size())
			return r.f[off >> 2];
	}
	return 0;
}

Insn Program::insn(std::uint32_t a) const
{
	std::uint32_t w = 0;
	elf_->read32(a, w);
	return Insn(a, w);
}

void Program::add_target(std::uint32_t t, std::uint16_t why)
{
	std::uint8_t *f = slot(t);
	if (f == nullptr) {
		outside_.push_back(t);
		return;
	}
	*f |= kLabel;
	if (why != 0) {
		*f |= kEntry;
		*why_slot(t) |= why;
	}
	if (!(*f & kInsn))
		work_.push_back(t);
}

void Program::walk(std::uint32_t a)
{
	for (;;) {
		std::uint8_t *f = slot(a);
		if (f == nullptr || (*f & kInsn))
			return;
		*f |= kInsn;
		const Insn i = insn(a);
		if (i.has(F_RESERVED))
			return;
		if (i.has_delay_slot()) {
			if (std::uint8_t *s = slot(a + 4))
				*s |= kSlot;
			const Insn s = insn(a + 4);
			const bool xfer = slot_kind(i, s, has_word(a + 4)) == SlotKind::Transfer;
			if (i.has(F_BRANCH) || i.has(F_JUMP)) {
				const std::uint32_t t = i.target();
				// Calls and backward edges need dispatchable targets: a callee is entered
				// natively from other units, and a checkpoint may unwind at a backward edge.
				// A branch in the slot ends every path with a checkpoint.
				add_target(t, static_cast<std::uint16_t>((i.has(F_CALL) ? kWhyCall : 0u) |
				                                         (t <= a ? kWhyBackward : 0u) | (xfer ? kWhySlotPair : 0u)));
				if (xfer)
					add_target(t + 4, kWhySlotPair);  // B not taken, after its slot at A's target
			}
			if (xfer) {
				if (s.has(F_BRANCH) || s.has(F_JUMP))
					add_target(s.target(), static_cast<std::uint16_t>(kWhySlotPair | (s.has(F_CALL) ? kWhyCall : 0u)));
				if (i.has(F_BRANCH)) {                // A can fall through
					add_target(a + 8, kWhySlotPair);  // A likely and not taken: B is skipped
					add_target(a + 12, kWhySlotPair); // B not taken, after its slot at a + 8
				} else if (s.has(F_CALL)) {
					add_target(a + 12, static_cast<std::uint16_t>(kWhySlotPair | kWhyReturn)); // B's return point
				}
			}
			if (i.has(F_CALL))
				add_target(a + 8, kWhyReturn);
			if (i.has(F_STOP))
				return;
			a += 8;
			continue;
		}
		if (i.has(F_SYSCALL))
			add_target(a + 4, kWhyResume);
		if (i.has(F_STOP))
			return;
		a += 4;
	}
}

bool Program::analyze(const ElfImage &elf, const AnalyzeOptions &opt, std::string &err)
{
	elf_ = &elf;
	ranges_.clear();
	work_.clear();
	entries_.clear();
	units_.clear();
	outside_.clear();
	table_.clear();
	stats_ = AnalyzeStats{};

	bool any_x = false;
	for (const Segment &s : elf.segments)
		any_x = any_x || s.exec();
	for (const Segment &s : elf.segments) {
		if (any_x && !s.exec())
			continue;
		Range r;
		r.base = (s.vaddr + 3u) & ~3u;
		r.f.assign(static_cast<std::size_t>((static_cast<std::uint64_t>(s.vaddr) + s.memsz - r.base) / 4u), 0);
		r.why.assign(r.f.size(), 0);
		ranges_.push_back(std::move(r));
	}
	if (ranges_.empty()) {
		err = "no executable segment";
		return false;
	}

	std::vector<std::pair<std::uint32_t, std::uint16_t>> seeds{{elf.entry, kWhyElfEntry}};
	if (opt.use_symbols)
		for (const Symbol &s : elf.symbols)
			if (s.func)
				seeds.emplace_back(s.value, kWhySymbol);
	for (std::uint32_t a : opt.extra_entries)
		seeds.emplace_back(a, kWhyExtra);
	for (const auto &s : seeds) {
		if (slot(s.first) == nullptr) {
			++stats_.seeds_rejected;
			continue;
		}
		add_target(s.first, s.second);
	}
	if (!is_entry(elf.entry)) {
		err = "the ELF entry point is not in an executable segment";
		return false;
	}

	// L1: recursive descent until no new targets.
	while (!work_.empty()) {
		const std::uint32_t a = work_.back();
		work_.pop_back();
		walk(a);
	}

	// Addresses entered from another unit must be entries: direct targets across units, and
	// fall-through across a unit boundary (including after a branch at a window's end).
	for (Range &r : ranges_) {
		for (std::size_t k = 0; k < r.f.size(); ++k) {
			if (!(r.f[k] & kInsn))
				continue;
			const std::uint32_t a = r.base + static_cast<std::uint32_t>(k) * 4u;
			const Insn i = insn(a);
			if (i.has(F_RESERVED))
				continue;
			if ((i.has(F_BRANCH) || i.has(F_JUMP)) && is_insn(i.target()) &&
			    unit_window(i.target()) != unit_window(a)) {
				*slot(i.target()) |= kLabel | kEntry;
				*why_slot(i.target()) |= kWhyCrossUnit;
			}
			if (i.has(F_STOP))
				continue;
			const std::uint32_t next = a + (i.has_delay_slot() ? 8u : 4u);
			if (is_insn(next) && unit_window(next) != unit_window(a)) {
				*slot(next) |= kLabel | kEntry;
				*why_slot(next) |= kWhyCrossUnit;
			}
		}
	}

	// The entry table: every entry is claimed by the unit of its own window, together with
	// the claims of any later layer, and assembled under the entry rule. A conflict fails the
	// build; it never picks a winner silently.
	std::vector<EntryClaim> claims;
	for (Range &r : ranges_)
		for (std::size_t k = 0; k < r.f.size(); ++k)
			if (r.f[k] & kEntry) {
				const std::uint32_t a = r.base + static_cast<std::uint32_t>(k) * 4u;
				claims.push_back(EntryClaim{a, unit_window(a), r.why[k]});
			}
	claims.insert(claims.end(), opt.test_claims.begin(), opt.test_claims.end());
	if (!assemble_entry_table(*this, claims, table_, err))
		return false;
	for (const EntryRow &row : table_) {
		*slot(row.pc) |= kLabel | kEntry;
		*why_slot(row.pc) = row.why;
	}

	for (Range &r : ranges_) {
		for (std::size_t k = 0; k < r.f.size(); ++k) {
			const std::uint32_t a = r.base + static_cast<std::uint32_t>(k) * 4u;
			const std::uint8_t f = r.f[k];
			if (f & kEntry)
				entries_.insert(a);
			if (f & kInsn) {
				++stats_.insns;
				units_[unit_window(a)].push_back(a);
				const Insn i = insn(a);
				if (i.has(F_RESERVED))
					++stats_.reserved;
				if (i.has_delay_slot() && !i.has(F_RESERVED)) {
					const SlotKind k = slot_kind(i, insn(a + 4), has_word(a + 4));
					if (k == SlotKind::Bad)
						++stats_.bad_slots;
					else if (k == SlotKind::Transfer)
						++stats_.slot_transfers;
				}
			} else if (f & kSlot) {
				++stats_.slot_only;
			}
		}
	}
	for (auto &u : units_)
		std::sort(u.second.begin(), u.second.end());
	std::sort(outside_.begin(), outside_.end());
	outside_.erase(std::unique(outside_.begin(), outside_.end()), outside_.end());
	stats_.entries = static_cast<std::uint32_t>(entries_.size());
	stats_.units = static_cast<std::uint32_t>(units_.size());
	stats_.outside_targets = static_cast<std::uint32_t>(outside_.size());
	return true;
}

std::string why_names(std::uint16_t why)
{
	static const char *const names[] = {"ELF entry point", "function symbol", "extra entry", "call target",
	                                    "return point",    "syscall resume point", "backward branch target",
	                                    "branch-in-slot target", "cross-unit target", "jump-table target"};
	std::string s;
	for (unsigned b = 0; b < sizeof names / sizeof names[0]; ++b)
		if (why & (1u << b))
			s += (s.empty() ? "" : ", ") + std::string(names[b]);
	return s.empty() ? std::string("no reason") : s;
}

namespace {

std::string claim_text(const EntryClaim &c)
{
	char buf[64];
	std::snprintf(buf, sizeof buf, "unit %05X (", c.unit);
	return buf + why_names(c.why) + (c.why & kWhyFunctionStart ? "; a function start)" : "; an internal entry)");
}

}  // namespace

bool assemble_entry_table(const Program &prog, const std::vector<EntryClaim> &claims, std::vector<EntryRow> &rows,
                          std::string &err)
{
	rows.clear();
	std::vector<EntryClaim> c = claims;
	std::stable_sort(c.begin(), c.end(), [](const EntryClaim &x, const EntryClaim &y) { return x.pc < y.pc; });
	char at[96];
	for (std::size_t k = 0; k < c.size();) {
		const std::uint32_t pc = c[k].pc;
		std::snprintf(at, sizeof at, "entry conflict at 0x%08X: ", pc);
		// Every claim of this pc must come from one unit.
		EntryClaim merged = c[k];
		std::size_t j = k + 1;
		for (; j < c.size() && c[j].pc == pc; ++j) {
			if (c[j].unit != merged.unit) {
				// Name the function start first, if either claim is one.
				const bool first_fs = (merged.why & kWhyFunctionStart) || !(c[j].why & kWhyFunctionStart);
				const EntryClaim &a = first_fs ? merged : c[j];
				const EntryClaim &b = first_fs ? c[j] : merged;
				err = std::string(at) + "claimed by " + claim_text(a) + " and by " + claim_text(b) +
				      "; two units never share an entry address";
				return false;
			}
			merged.why = static_cast<std::uint16_t>(merged.why | c[j].why);
		}
		if ((pc & 3u) || !prog.is_insn(pc)) {
			err = std::string(at) + "claimed by " + claim_text(merged) +
			      ", but it is not an instruction start of the analyzed code";
			return false;
		}
		if (merged.unit != unit_window(pc)) {
			char own[48];
			std::snprintf(own, sizeof own, "unit %05X", unit_window(pc));
			err = std::string(at) + "claimed by " + claim_text(merged) + ", but the address belongs to " + own +
			      " (its own 16 KiB window); an entry of one unit can never stand for another's";
			return false;
		}
		const std::uint16_t local =
			(!rows.empty() && rows.back().unit == merged.unit) ? static_cast<std::uint16_t>(rows.back().local + 1u) : 1u;
		if (local == 0) {
			err = std::string(at) + "more than 65535 entries in one unit";
			return false;
		}
		rows.push_back(EntryRow{pc, merged.unit, local, merged.why});
		k = j;
	}
	return true;
}

}  // namespace rc
