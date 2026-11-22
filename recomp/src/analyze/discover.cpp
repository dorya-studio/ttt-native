// SPDX-License-Identifier: GPL-3.0-or-later
#include "discover.h"

#include <algorithm>
#include <set>

namespace rc {

namespace {

// beq r,r / bgez zero / bgezal zero: a branch that is always taken (no fall-through).
bool always_taken(const Insn &i)
{
	if (i.op == Op::BEQ || i.op == Op::BEQL)
		return i.rs() == i.rt();
	if (i.op == Op::BGEZ || i.op == Op::BGEZL || i.op == Op::BGEZAL || i.op == Op::BGEZALL)
		return i.rs() == 0;
	return false;
}

constexpr std::uint32_t kJrRa = 0x03E00008u;

// The GPR an instruction writes, 0 when none (or only HI/LO, FPRs, VU registers). A writer this
// misses could only matter between a table base and its JR, where GCC puts none of these [I].
unsigned gpr_written(const Insn &i)
{
	const std::uint32_t op = i.word >> 26;
	if (i.has(F_LINK))
		return op == 0 ? i.rd() : 31u;
	if (i.has(F_STORE) || i.has_delay_slot() || i.has(F_RESERVED))
		return 0;
	if (i.has(F_LOAD))
		return (op == 0x31 || op == 0x35 || op == 0x36) ? 0u : i.rt();  // LWC1, LDC1, LQC2
	if (op == 0 || op == 0x1C)  // SPECIAL, MMI
		return i.rd();
	if ((op >= 8 && op <= 15) || op == 24 || op == 25)
		return i.rt();
	if (op >= 16 && op <= 18) {  // MFC/DMFC/CFC, QMFC2
		const unsigned f = i.rs();
		if (f == 0 || f == 1 || f == 2)
			return i.rt();
	}
	return 0;
}

}  // namespace

const char *origin_name(Origin o)
{
	switch (o) {
	case Origin::Entry: return "entry";
	case Origin::Symbol: return "symbol";
	case Origin::Learned: return "learned";
	case Origin::Call: return "call";
	case Origin::Pointer: return "pointer";
	case Origin::Prologue: return "prologue";
	}
	return "call";
}

std::uint8_t *Discovery::flag(std::uint32_t a)
{
	return const_cast<std::uint8_t *>(static_cast<const Discovery *>(this)->flag(a));
}

const std::uint8_t *Discovery::flag(std::uint32_t a) const
{
	if (a & 3u)
		return nullptr;
	for (const Range &r : ranges_) {
		const std::uint32_t off = a - r.base;
		if (a >= r.base && (off >> 2) < r.f.size())
			return &r.f[off >> 2];
	}
	return nullptr;
}

bool Discovery::word(std::uint32_t a, std::uint32_t &w) const
{
	if (a & 3u)
		return false;
	for (const Range &r : ranges_) {
		const std::uint32_t off = a - r.base;
		if (a >= r.base && (off >> 2) < r.words.size()) {
			w = r.words[off >> 2];
			return true;
		}
	}
	return false;
}

bool Discovery::covered(std::uint32_t a) const
{
	const std::uint8_t *f = flag(a);
	return f != nullptr && (*f & kCovered);
}

bool Discovery::is_function_start(std::uint32_t a) const { return starts_.count(a) != 0; }

const Function *Discovery::owner(std::uint32_t a) const
{
	auto it = std::upper_bound(functions_.begin(), functions_.end(), a,
	                           [](std::uint32_t v, const Function &f) { return v < f.address; });
	if (it == functions_.begin())
		return nullptr;
	--it;
	return a < it->address + it->size ? &*it : nullptr;
}

void Discovery::mark_func(std::uint32_t a, Origin o)
{
	std::uint8_t *f = flag(a);
	if (f == nullptr)
		return;
	*f |= kFunc;
	auto it = starts_.find(a);
	if (it == starts_.end())
		starts_.emplace(a, o);
	else if (o < it->second)
		it->second = o;
}

void Discovery::cover(std::uint32_t a)
{
	std::uint8_t *f = flag(a);
	if (f != nullptr && !(*f & kCovered)) {
		*f |= kCovered;
		order_.push_back(a);
	}
}

void Discovery::descend(std::vector<std::uint32_t> work)
{
	while (!work.empty()) {
		std::uint32_t pc = work.back();
		work.pop_back();
		for (;;) {
			std::uint8_t *f = flag(pc);
			if (f == nullptr || (*f & kStarted))
				break;
			*f |= kStarted;
			std::uint32_t w = 0;
			word(pc, w);
			const Insn i(pc, w);
			if (i.has(F_RESERVED)) {
				++invalid_hits_;
				break;
			}
			cover(pc);
			if (i.has_delay_slot()) {
				std::uint32_t sw = 0;
				if (word(pc + 4, sw)) {
					if (Insn(pc + 4, sw).has(F_RESERVED))
						++invalid_hits_;
					else
						cover(pc + 4);
				}
				bool falls = true;
				if (i.has(F_BRANCH) || i.has(F_JUMP)) {
					const std::uint32_t t = i.target();
					if (i.has(F_CALL))
						mark_func(t, Origin::Call);
					work.push_back(t);
					if (!i.has(F_CALL) && (i.has(F_STOP) || always_taken(i)))
						falls = false;
				} else {  // JR / JALR
					if (i.has(F_CALL))
						++unresolved_jalr_;
					else if (i.rs() != 31) {
						JumpTable jt;
						if (slice_jump_table(pc, i.rs(), jt)) {  // L3: internal entries, not starts
							for (std::uint32_t t : jt.targets)
								if (internal_.insert(t).second)
									work.push_back(t);
							jump_tables_.push_back(std::move(jt));
						} else {
							++unresolved_jr_;
						}
					}
					falls = i.has(F_CALL);
				}
				if (!falls)
					break;
				pc += 8;
				continue;
			}
			if (i.has(F_SYSCALL)) {
				// The stub's number: addiu/daddiu/ori v1, zero, n within the 4 words before.
				for (std::uint32_t k = 1; k <= 4 && pc >= 4 * k; ++k) {
					std::uint32_t pw = 0;
					if (!covered(pc - 4 * k) || !word(pc - 4 * k, pw))
						break;
					const Insn p(pc - 4 * k, pw);
					if (p.has_delay_slot() || p.has(F_STOP))
						break;
					const std::uint32_t op = pw >> 26;
					if ((op == 9 || op == 25 || op == 13) && p.rs() == 0 && p.rt() == 3) {
						const int n = op == 13 ? static_cast<int>(p.uimm()) : p.simm();
						if (n >= -128 && n <= 127)
							++syscalls_[n];
						break;
					}
				}
			}
			if (i.has(F_STOP))
				break;
			pc += 4;
		}
	}
}

// The last writer of reg before from, on the straight line back (crossing ordinary conditional
// branches as their fall-through path), within kSliceWindow covered words. Stops at a jump, a
// JR/JALR, a call or a likely branch, whose paths a straight line cannot describe.
bool Discovery::find_def(std::uint32_t from, unsigned reg, std::uint32_t &at) const
{
	if (reg == 0)
		return false;
	std::uint32_t a = from;
	for (int k = 0; k < kSliceWindow && a >= 4; ++k) {
		a -= 4;
		std::uint32_t w = 0;
		if (!covered(a) || !word(a, w))
			return false;
		const Insn p(a, w);
		if (p.has(F_JUMP) || p.has(F_JREG) || p.has(F_CALL) || p.has(F_LIKELY) || p.has(F_RESERVED))
			return false;
		if (gpr_written(p) == reg) {
			at = a;
			return true;
		}
	}
	return false;
}

// reg's value at from when it is a constant built by lui, addiu/daddiu, ori or a move.
bool Discovery::eval_const(std::uint32_t from, unsigned reg, int depth, std::uint32_t &out) const
{
	std::uint32_t at = 0, w = 0, v = 0;
	if (depth > 4 || !find_def(from, reg, at) || !word(at, w))
		return false;
	const Insn p(at, w);
	const std::uint32_t op = w >> 26;
	if (op == 0x0F) {
		out = p.uimm() << 16;
		return true;
	}
	if (op == 0x09 || op == 0x19) {
		if (!eval_const(at, p.rs(), depth + 1, v))
			return false;
		out = v + static_cast<std::uint32_t>(p.simm());
		return true;
	}
	if (op == 0x0D) {
		if (!eval_const(at, p.rs(), depth + 1, v))
			return false;
		out = v | p.uimm();
		return true;
	}
	if (op == 0 && (p.funct() == 0x21 || p.funct() == 0x2D || p.funct() == 0x25) && p.rt() == 0)
		return eval_const(at, p.rs(), depth + 1, out);  // move
	return false;
}

// A word of the file-backed part of a segment (a table never lives in .bss).
bool Discovery::file_word(std::uint32_t a, std::uint32_t &w) const
{
	if (a & 3u)
		return false;
	for (const Segment &s : elf_->segments) {
		const std::uint32_t off = a - s.vaddr;
		if (a >= s.vaddr && off < s.data.size() && s.data.size() - off >= 4) {
			w = static_cast<std::uint32_t>(s.data[off]) | static_cast<std::uint32_t>(s.data[off + 1]) << 8 |
			    static_cast<std::uint32_t>(s.data[off + 2]) << 16 | static_cast<std::uint32_t>(s.data[off + 3]) << 24;
			return true;
		}
	}
	return false;
}

// L3: the GCC 2.95/3.x switch idiom ending in "jr reg" at site, in both base forms:
//     sltiu t, i, N ; beq t, zero, default (or bne t, zero) ; sll s, i, 2 (often in the slot)
//     lui b, %hi(T) ; addiu b, b, %lo(T) ; addu a, s, b ; lw reg, 0(a)       ; jr reg
//     lui b, %hi(T) ;                      addu a, s, b ; lw reg, %lo(T)(a)  ; jr reg
// Accepted only with the bound check (sltiu on the index, a beq/bne of its result against zero,
// no other write of the index in between), 1 <= N <= kMaxJumpTable, the table file-backed in one
// segment, and every entry an aligned address inside the code. Anything else stays unresolved.
bool Discovery::slice_jump_table(std::uint32_t site, unsigned reg, JumpTable &jt) const
{
	std::uint32_t a_lw = 0, w = 0;
	if (!find_def(site, reg, a_lw) || !word(a_lw, w) || (w >> 26) != 0x23)
		return false;
	const Insn lw(a_lw, w);
	std::uint32_t a_add = 0;
	if (!find_def(a_lw, lw.rs(), a_add) || !word(a_add, w))
		return false;
	const Insn add(a_add, w);
	if ((w >> 26) != 0 || (add.funct() != 0x21 && add.funct() != 0x2D))
		return false;
	std::uint32_t base = 0;
	unsigned index = 0;
	for (int order = 0; order < 2 && index == 0; ++order) {
		const unsigned rb = order ? add.rt() : add.rs(), ri = order ? add.rs() : add.rt();
		std::uint32_t a_sll = 0, sw = 0;
		if (!eval_const(a_add, rb, 0, base) || !find_def(a_add, ri, a_sll) || !word(a_sll, sw))
			continue;
		const Insn sl(a_sll, sw);
		if ((sw >> 26) == 0 && (sl.funct() == 0x00 || sl.funct() == 0x38) && sl.sa() == 2 && sl.rt() != 0)
			index = sl.rt();
	}
	if (index == 0)
		return false;
	// The bound: sltiu t, index, N before the JR with no write of index after it.
	std::uint32_t bound = 0, a = site;
	unsigned tst = 0;
	for (int k = 0; k < 2 * kSliceWindow && a >= 4; ++k) {
		a -= 4;
		if (!covered(a) || !word(a, w))
			return false;
		const Insn p(a, w);
		if (p.has(F_JUMP) || p.has(F_JREG) || p.has(F_CALL) || p.has(F_LIKELY))
			return false;
		if ((w >> 26) == 0x0B && p.rs() == index) {
			bound = p.uimm();
			tst = p.rt();
			break;
		}
		if (gpr_written(p) == index)
			return false;
	}
	if (bound == 0 || bound > kMaxJumpTable || tst == 0)
		return false;
	// A branch on the bound's result against zero, before anything else writes it.
	bool branch = false;
	for (std::uint32_t b = a + 4; b < site && !branch; b += 4) {
		word(b, w);
		const Insn p(b, w);
		if ((p.op == Op::BEQ || p.op == Op::BNE) && ((p.rs() == tst && p.rt() == 0) || (p.rt() == tst && p.rs() == 0)))
			branch = true;
		else if (gpr_written(p) == tst)
			return false;
	}
	if (!branch)
		return false;
	jt.site = site;
	jt.table = base + static_cast<std::uint32_t>(lw.simm());
	jt.count = bound;
	jt.targets.clear();
	const Segment *seg = nullptr;
	for (const Segment &s : elf_->segments)
		if (jt.table >= s.vaddr && jt.table - s.vaddr < s.data.size())
			seg = &s;
	if (seg == nullptr || seg->data.size() - (jt.table - seg->vaddr) < 4ull * bound)
		return false;
	for (std::uint32_t k = 0; k < bound; ++k) {
		std::uint32_t t = 0;
		if (!file_word(jt.table + 4 * k, t) || flag(t) == nullptr)
			return false;
		jt.targets.push_back(t);
	}
	return true;
}

// The lui/addiu (daddiu, ori) pairs of the lui at `at`: the low half is searched forward along
// the paths the lui's value takes, kLuiWindow words per path and at most kLuiBranches direct
// branches deep. GCC puts either half in a delay slot, so a path checks every slot, follows a
// branch's target as well as its fall-through, and starts at the target of the branch whose slot
// holds the lui:
//     lui a0, %hi(f) ; b L       ; addiu a0, a0, %lo(f)      (the low half in the slot)
//     beql v0, zero, L ; lui a0, %hi(f) ; ... L: addiu a0, a0, %lo(f)   (the lui in the slot)
// A path ends at its first low half (a candidate when it points into code), at a lui that
// redefines the register, at a call (the register is an argument or clobbered) and at JR, J's
// end, ERET. Candidates still pass the gate.
void Discovery::lui_pairs(std::uint32_t at, std::set<std::uint32_t> &out) const
{
	std::uint32_t w = 0;
	if (!word(at, w))
		return;
	const unsigned reg = (w >> 16) & 31u;
	const std::uint32_t hi = w & 0xFFFFu;
	if (reg == 0)
		return;
	// 0: not about reg; 1: the low half (out gets the candidate); 2: reg redefined by a lui.
	auto low = [&](std::uint32_t pc) -> int {
		std::uint32_t x = 0;
		if (!word(pc, x))
			return 2;
		const std::uint32_t op = x >> 26;
		if ((op == 0x09 || op == 0x19 || op == 0x0D) && ((x >> 21) & 31u) == reg) {
			const std::uint32_t lo = x & 0xFFFFu;
			const std::uint32_t v = op == 0x0D ? (hi << 16 | lo)
			                                   : (hi << 16) + static_cast<std::uint32_t>(static_cast<std::int16_t>(lo));
			if (flag(v) != nullptr)
				out.insert(v);
			return 1;
		}
		if (op == 0x0F && ((x >> 16) & 31u) == reg)
			return 2;
		return 0;
	};
	auto walk = [&](auto &self, std::uint32_t pc, int depth) -> void {
		for (int k = 0; k < kLuiWindow; ++k, pc += 4) {
			if (low(pc) != 0)
				return;
			std::uint32_t x = 0;
			word(pc, x);
			const Insn i(pc, x);
			if (!i.has_delay_slot()) {
				if (i.has(F_STOP) || i.has(F_RESERVED))
					return;
				continue;
			}
			if (low(pc + 4) != 0 || i.has(F_CALL) || i.has(F_JREG))
				return;
			if (depth < kLuiBranches)
				self(self, i.target(), depth + 1);
			if (i.has(F_STOP) || (i.has(F_BRANCH) && always_taken(i)))
				return;
			pc += 4;  // the slot
			++k;
		}
	};
	std::uint32_t pw = 0;
	if (word(at - 4, pw)) {
		const Insn p(at - 4, pw);
		if (p.has_delay_slot()) {  // the lui runs in this transfer's slot
			if (p.has(F_CALL) || p.has(F_JREG))
				return;
			walk(walk, p.target(), 1);
			if (p.has(F_STOP) || p.has(F_LIKELY) || always_taken(p))
				return;
		}
	}
	walk(walk, at + 4, 0);
}

// A bounded walk with no reserved word, no transfer in a delay slot, direct targets inside the
// code, and at least one non-zero word (tools/census/rccensus/analyze.py Descent.gate).
bool Discovery::gate(std::uint32_t pc) const
{
	bool nonzero = false, slot = false, end_after_slot = false;
	for (int step = 0; step < kGateSteps; ++step, pc += 4) {
		std::uint32_t w = 0;
		if (!word(pc, w))
			return false;
		const Insn i(pc, w);
		if (i.has(F_RESERVED))
			return false;
		nonzero = nonzero || w != 0;
		if (slot) {
			if (i.has_delay_slot())
				return false;
			if (end_after_slot)
				return nonzero;
			slot = false;
		} else if (i.has_delay_slot()) {
			if ((i.has(F_BRANCH) || i.has(F_JUMP)) && flag(i.target()) == nullptr)
				return false;
			slot = true;
			end_after_slot = (i.has(F_STOP) && !i.has(F_CALL)) || (i.has(F_BRANCH) && always_taken(i) && !i.has(F_CALL));
		} else if (i.has(F_STOP)) {
			return nonzero;
		}
	}
	return nonzero;
}

LevelCoverage Discovery::snapshot(std::uint32_t seeds) const
{
	LevelCoverage c;
	c.seeds = seeds;
	std::uint32_t zero_unreached = 0;
	for (const Range &r : ranges_) {
		c.text_bytes += static_cast<std::uint32_t>(r.words.size() * 4);
		for (std::size_t k = 0; k < r.words.size(); ++k) {
			if (r.f[k] & kCovered)
				c.covered_bytes += 4;
			else if (r.words[k] == 0)
				++zero_unreached;
		}
	}
	c.nonzero_bytes = c.text_bytes - zero_unreached * 4;
	c.functions = static_cast<std::uint32_t>(starts_.size());
	return c;
}

void Discovery::build_functions()
{
	functions_.clear();
	for (auto it = starts_.begin(); it != starts_.end(); ++it) {
		auto next = std::next(it);
		const std::uint32_t a = it->first;
		const Range *rg = nullptr;
		for (const Range &r : ranges_)
			if (a >= r.base && ((a - r.base) >> 2) < r.f.size())
				rg = &r;
		if (rg == nullptr)
			continue;
		const std::uint32_t end_range = rg->base + static_cast<std::uint32_t>(rg->f.size() * 4);
		const std::uint32_t limit = next != starts_.end() && next->first < end_range ? next->first : end_range;
		std::uint32_t last = a;
		for (std::uint32_t p = a; p < limit; p += 4)
			if (rg->f[(p - rg->base) >> 2] & kCovered)
				last = p;
		functions_.push_back(Function{a, last + 4 - a, it->second});
	}
}

bool Discovery::run(const ElfImage &elf, const DiscoverOptions &opt, std::string &err)
{
	elf_ = &elf;
	ranges_.clear();
	order_.clear();
	starts_.clear();
	levels_.clear();
	functions_.clear();
	heur_ = HeuristicStats{};
	unresolved_jr_ = unresolved_jalr_ = invalid_hits_ = seeds_ = 0;
	syscalls_.clear();
	jump_tables_.clear();
	internal_.clear();

	bool any_x = false;
	for (const Segment &s : elf.segments)
		any_x = any_x || s.exec();
	std::vector<const Segment *> data_segs;
	for (const Segment &s : elf.segments) {
		if (any_x && !s.exec()) {
			data_segs.push_back(&s);
			continue;
		}
		if (s.vaddr & 3u) {
			err = "an executable segment that is not 4-byte aligned";
			return false;
		}
		Range r;
		r.base = s.vaddr;
		const std::size_t n = s.data.size() / 4;  // the file-backed part only (facts "code")
		r.words.resize(n);
		for (std::size_t k = 0; k < n; ++k)
			r.words[k] = static_cast<std::uint32_t>(s.data[4 * k]) | static_cast<std::uint32_t>(s.data[4 * k + 1]) << 8 |
			             static_cast<std::uint32_t>(s.data[4 * k + 2]) << 16 | static_cast<std::uint32_t>(s.data[4 * k + 3]) << 24;
		r.f.assign(n, 0);
		if (n != 0)
			ranges_.push_back(std::move(r));
	}
	std::sort(ranges_.begin(), ranges_.end(), [](const Range &x, const Range &y) { return x.base < y.base; });
	if (ranges_.empty()) {
		err = "no executable segment with content";
		return false;
	}
	if (flag(elf.entry) == nullptr) {
		err = "the ELF entry point is not in an executable segment";
		return false;
	}

	// L0 + L1: the entry point alone, then symbols and extra entries.
	std::set<std::uint32_t> seeded;
	auto seed = [&](std::uint32_t a, Origin o, std::vector<std::uint32_t> &work) {
		if (flag(a) == nullptr)
			return;
		mark_func(a, o);
		if (seeded.insert(a).second)
			++seeds_;
		work.push_back(a);
	};
	std::vector<std::uint32_t> work;
	seed(elf.entry, Origin::Entry, work);
	descend(work);
	levels_.push_back(snapshot(seeds_));

	work.clear();
	if (opt.use_symbols)
		for (const Symbol &s : elf.symbols)
			if (s.func)
				seed(s.value, Origin::Symbol, work);
	for (std::uint32_t a : opt.extra_entries)
		seed(a, Origin::Learned, work);
	descend(work);
	levels_.push_back(snapshot(seeds_));

	if (opt.level >= 2) {
		// Data words that point into code (judged in round 0 only, as the census does).
		std::set<std::uint32_t> data_cands;
		for (const Segment *s : data_segs)
			for (std::size_t k = 0; k + 4 <= s->data.size(); k += 4) {
				const std::uint32_t v = static_cast<std::uint32_t>(s->data[k]) | static_cast<std::uint32_t>(s->data[k + 1]) << 8 |
				                        static_cast<std::uint32_t>(s->data[k + 2]) << 16 |
				                        static_cast<std::uint32_t>(s->data[k + 3]) << 24;
				if (flag(v) != nullptr)
					data_cands.insert(v);
			}
		std::set<std::uint32_t> rejected;
		std::size_t scanned = 0;
		enum Kind { kPointer, kPrologue, kData };
		for (int rnd = 0; rnd < kMaxRounds; ++rnd) {
			const std::vector<std::uint32_t> fresh(order_.begin() + static_cast<std::ptrdiff_t>(scanned), order_.end());
			scanned = order_.size();
			std::map<std::uint32_t, Kind> found;
			for (std::uint32_t a : fresh) {
				std::uint32_t w = 0;
				word(a, w);
				if ((w >> 26) == 0x0F) {  // lui rX, hi ... addiu/daddiu/ori rY, rX, lo
					std::set<std::uint32_t> vs;
					lui_pairs(a, vs);
					for (std::uint32_t v : vs)
						found.emplace(v, kPointer);
				}
				if (w == kJrRa) {  // addiu/daddiu sp, sp, -N after "jr ra" and its slot (nops skipped)
					std::uint32_t p = a + 8, pw = 0;
					for (int k = 0; k < 16 && word(p, pw) && pw == 0; ++k)
						p += 4;
					if (word(p, pw) && ((pw >> 16) == 0x27BD || (pw >> 16) == 0x67BD) && (pw & 0x8000u))
						found.emplace(p, kPrologue);
				}
			}
			if (rnd == 0)
				for (std::uint32_t v : data_cands)
					found.emplace(v, kData);
			std::vector<std::uint32_t> accepted;
			for (const auto &c : found) {
				const std::uint8_t *f = flag(c.first);
				if (f == nullptr || (*f & (kCovered | kStarted)) || rejected.count(c.first))
					continue;
				++heur_.candidates;
				if (gate(c.first)) {
					accepted.push_back(c.first);
					if (c.second == kPointer)
						++heur_.accepted_pointer;
					else if (c.second == kPrologue)
						++heur_.accepted_prologue;
					else
						++heur_.accepted_data_word;
					mark_func(c.first, c.second == kPrologue ? Origin::Prologue : Origin::Pointer);
					if (seeded.insert(c.first).second)
						++seeds_;
				} else {
					rejected.insert(c.first);
					++heur_.rejected;
				}
			}
			if (accepted.empty())
				break;
			heur_.rounds = static_cast<std::uint32_t>(rnd + 1);
			std::reverse(accepted.begin(), accepted.end());
			descend(accepted);
		}
		levels_.push_back(snapshot(seeds_));
	}
	std::sort(jump_tables_.begin(), jump_tables_.end(),
	          [](const JumpTable &x, const JumpTable &y) { return x.site < y.site; });
	build_functions();
	return true;
}

}  // namespace rc
