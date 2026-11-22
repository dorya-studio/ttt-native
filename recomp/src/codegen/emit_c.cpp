// SPDX-License-Identifier: GPL-3.0-or-later
//
// C11 emitter. The shape (units with an entry switch, delay slots emitted inline after the
// condition is captured, return-PC checks after native calls, unwind to the dispatcher)
// follows ps2-web-recomp's recomp/codegen.cpp (MIT, c628ae8); the code here is our own.
// Semantics: as ARMSX2 2.8.4 behaves (rc_helpers/*.h).
#include "emit_c.h"

#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <map>
#include <set>

#include "../../include/rc_abi.h"
#include "../analyze/sha256.h"
#include "emit_cop1.h"
#include "emit_mmi.h"  // MMI
#include "emit_vu0.h"  // COP2, VU0 macro mode

namespace rc {

const char kRecompVersion[] = "0.5.0";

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

std::string h32(std::uint32_t v) { return fmt("0x%08Xu", v); }
std::string h64(std::uint64_t v) { return fmt("0x%016llXull", static_cast<unsigned long long>(v)); }
std::string label(std::uint32_t a) { return fmt("L_%08X", a); }
std::string unit_fn(std::uint32_t window) { return fmt("rc_u_%05X", window); }

// The module marker as a C string literal: "RCMODULE1" NUL "PS2RC" and its printable text.
// The escape stays two characters here, so this program never
// holds the marker bytes, and one character of the text is set at run time, so neither this
// source nor rc-codegen holds the text that M-RC-MODULE-TEXT matches; the compiled module, its
// assembly, IR and preprocessed source all do.
std::string module_marker_c()
{
	std::string s = "\"RCMODULE1\\0PS2RC game module; game-derived, never distribute\"";
	volatile char colon = ':';
	s[s.find(';')] = colon;
	return s;
}

std::string generated_header(const EmitOptions &opt, const char *what)
{
	std::string s = marker_line() + "\n";
	s += fmt("/* rc-codegen %s: %s. Translated from the ELF with SHA-256\n", kRecompVersion, what);
	s += "   " + hex(opt.elf_sha256.data(), 32) + ".\n";
	s += "   A translation of the game's code: it stays on the player's machine and is never distributed. */\n";
	return s;
}

struct Layout {
	std::map<std::uint32_t, std::uint16_t> unit_index;           // window -> index in rc_units
	std::map<std::uint32_t, std::uint16_t> entry_id;             // entry pc -> unit-local id
	std::map<std::uint32_t, std::vector<std::uint32_t>> unit_entries;  // window -> entries
	std::map<std::uint32_t, std::uint32_t> override_slot;        // overridden pc -> rc_ovr index
};

class UnitEmitter {
public:
	UnitEmitter(const Program &p, const Layout &l, const EmitOptions &o, EmitStats &st, std::uint32_t window)
		: p_(p), l_(l), o_(o), st_(st), window_(window)
	{
	}

	std::string run();

private:
	struct Line {
		std::string text;
		std::uint32_t label = 0;
		bool is_label = false;
	};

	void out(const std::string &s)
	{
		if (cap_ != nullptr)
			cap_->push_back(s);
		else
			lines_.push_back(Line{std::string(indent_, '\t') + s});
	}
	void flush()
	{
		// Inside a delay slot the cost was charged with the branch.
		if (pending_ != 0 && !in_slot_)
			out(fmt("c->budget -= %u;", pending_));
		pending_ = 0;
	}
	// The cost not yet charged, the current instruction included (0 inside a delay slot).
	std::uint32_t due() const { return in_slot_ ? 0u : pending_; }
	std::string due_arg() const { return fmt("%uu", due()); }
	// A conditional fatal exit: charges what is due, so the host sees an exact budget, without
	// charging it on the path that continues.
	std::string fatal_stmt(std::uint32_t pc, const char *code) const
	{
		if (due() != 0)
			return fmt("{ c->budget -= %u; rc_fatal(c, %s, %s); return; }", due(), h32(pc).c_str(), code);
		return fmt("{ rc_fatal(c, %s, %s); return; }", h32(pc).c_str(), code);
	}
	bool here(std::uint32_t a) const { return p_.is_insn(a) && unit_window(a) == window_; }

	std::string R(unsigned r) const { return r ? fmt("c->gpr[%u].lo", r) : std::string("0ull"); }
	std::string R32(unsigned r) const { return r ? fmt("(uint32_t)c->gpr[%u].lo", r) : std::string("0u"); }
	void W(unsigned r, const std::string &v)
	{
		if (r)
			out(fmt("c->gpr[%u].lo = %s;", r, v.c_str()));
	}
	std::string ea(const Insn &i) const
	{
		const std::uint32_t off = static_cast<std::uint32_t>(i.simm());
		if (i.rs() == 0)
			return h32(off);
		if (off == 0)
			return R32(i.rs());
		return R32(i.rs()) + " + " + h32(off);
	}

	// The parts of a branch or jump the emitter needs.
	struct Xfer {
		std::string cond;      // empty: always taken
		bool likely = false;
		bool reg = false;      // JR/JALR: the target is in register rs
		std::uint32_t target = 0;
		unsigned link = 0;     // the register it links (0: none)
		bool host = false;     // cond calls the host (BC2x: cpcond2) with c->pc = pc + 4, which
		                       // the emitter compares after it
	};
	Xfer xfer_of(const Insn &i) const;

	void exit_to(std::uint32_t t, std::uint32_t from, const char *kind);
	void jump_to(std::uint32_t t, std::uint32_t from);
	void call_to(std::uint32_t t, std::uint32_t ret, std::uint32_t from);
	void reg_target_check(std::uint32_t pc, const char *var);
	std::vector<std::string> slot_code(const Insn &slot);
	void emit_block(const std::vector<std::string> &code);
	void control(const Insn &i);
	void slot_transfer(const Insn &a, const Insn &b);
	bool simple(const Insn &i);
	void unimplemented(const Insn &i);

	const Program &p_;
	const Layout &l_;
	const EmitOptions &o_;
	EmitStats &st_;
	std::uint32_t window_;
	std::vector<Line> lines_;
	std::vector<std::string> *cap_ = nullptr;
	std::set<std::uint32_t> referenced_;
	std::set<std::uint32_t> skip_targets_;
	std::uint32_t pending_ = 0;
	int indent_ = 1;
	bool falls_ = false;
	bool in_slot_ = false;
};

// Continue at t without a checkpoint: a label in this unit, a tail call into another unit, or
// the dispatcher (which reports a miss when t is not translated code).
void UnitEmitter::exit_to(std::uint32_t t, std::uint32_t from, const char *kind)
{
	if (here(t)) {
		out("goto " + label(t) + ";");
		referenced_.insert(t);
	} else if (p_.is_insn(t)) {
		out(fmt("RC_TAILCALL(%s, c, %u, depth);", unit_fn(unit_window(t)).c_str(), l_.entry_id.at(t)));
	} else {
		out(fmt("c->pc = %s; c->xfer_from = %s;", h32(t).c_str(), h32(from).c_str()));
		out(fmt("RC_TAILCALL(rc_dispatch, c, %s, depth);", kind));
	}
}

void UnitEmitter::jump_to(std::uint32_t t, std::uint32_t from)
{
	if (t <= from)  // a backward edge: checkpoint
		out(fmt("RC_CHECKPOINT(c, %s);", h32(t).c_str()));
	exit_to(t, from, "RC_XFER_DIRECT");
}

void UnitEmitter::call_to(std::uint32_t t, std::uint32_t ret, std::uint32_t from)
{
	out(fmt("RC_CHECKPOINT(c, %s);", h32(t).c_str()));
	if (p_.is_insn(t))
		out(fmt("RC_CALL(c, %s, %u, %s, %s, depth);", unit_fn(unit_window(t)).c_str(), l_.entry_id.at(t),
		        h32(t).c_str(), h32(ret).c_str()));
	else
		out(fmt("RC_CALL_DISPATCH(c, rc_dispatch, %s, %s, %s, depth);", h32(t).c_str(), h32(from).c_str(),
		        h32(ret).c_str()));
}

// A JR/JALR target with bit 0 or 1 set: the console raises an address error when it fetches
// there, after the delay slot. Stop before the transfer, so c->pc never holds a misaligned
// address (its bit 0 is RC_PC_UNWIND).
void UnitEmitter::reg_target_check(std::uint32_t pc, const char *var)
{
	out(fmt("if (RC_UNLIKELY(%s & 3u)) { rc_fatal(c, %s, RC_FATAL_ADDRESS); return; }", var, h32(pc).c_str()));
}

std::vector<std::string> UnitEmitter::slot_code(const Insn &s)
{
	std::vector<std::string> code;
	cap_ = &code;
	if (o_.comments)
		out(fmt("/* %08X: %s (delay slot) */", s.pc, disasm(s).c_str()));
	if (!p_.has_word(s.pc) || s.has_delay_slot() || s.has(F_SYSCALL) || s.op == Op::ERET) {
		out(fmt("rc_fatal(c, %s, RC_FATAL_BAD_SLOT); return;", h32(s.pc).c_str()));
	} else {
		const std::uint32_t saved = pending_;
		pending_ = 0;
		in_slot_ = true;
		simple(s);
		in_slot_ = false;
		pending_ = saved;  // the slot's cost is charged with its branch
	}
	cap_ = nullptr;
	return code;
}

void UnitEmitter::emit_block(const std::vector<std::string> &code)
{
	for (const std::string &s : code)
		out(s);
}

void UnitEmitter::unimplemented(const Insn &i)
{
	++st_.unimplemented;
	++st_.unimplemented_by_unit[static_cast<int>(i.inf().unit)];
	flush();  // the host sees every executed instruction charged, this one included
	out(fmt("rc_fatal(c, %s, RC_FATAL_UNIMPLEMENTED); return;", h32(i.pc).c_str()));
}

UnitEmitter::Xfer UnitEmitter::xfer_of(const Insn &i) const
{
	Xfer x;
	switch (i.op) {
	case Op::BEQ: case Op::BEQL: x.cond = R(i.rs()) + " == " + R(i.rt()); break;
	case Op::BNE: case Op::BNEL: x.cond = R(i.rs()) + " != " + R(i.rt()); break;
	case Op::BLEZ: case Op::BLEZL: x.cond = "(int64_t)" + R(i.rs()) + " <= 0"; break;
	case Op::BGTZ: case Op::BGTZL: x.cond = "(int64_t)" + R(i.rs()) + " > 0"; break;
	case Op::BLTZ: case Op::BLTZL: case Op::BLTZAL: case Op::BLTZALL: x.cond = "(int64_t)" + R(i.rs()) + " < 0"; break;
	case Op::BGEZ: case Op::BGEZL: case Op::BGEZAL: case Op::BGEZALL: x.cond = "(int64_t)" + R(i.rs()) + " >= 0"; break;
	case Op::BC0F: case Op::BC0FL: x.cond = "c->api->cpcond0(c) == 0"; break;
	case Op::BC0T: case Op::BC0TL: x.cond = "c->api->cpcond0(c) != 0"; break;
	case Op::BC1F: case Op::BC1FL: x.cond = "(c->fcr31 & RC_FCR31_C) == 0"; break;
	case Op::BC1T: case Op::BC1TL: x.cond = "(c->fcr31 & RC_FCR31_C) != 0"; break;
	case Op::BC2F: case Op::BC2FL: x.cond = "rc_cpcond2(c, " + h32(i.pc + 4) + ") == 0"; x.host = true; break;
	case Op::BC2T: case Op::BC2TL: x.cond = "rc_cpcond2(c, " + h32(i.pc + 4) + ") != 0"; x.host = true; break;
	default: break;
	}
	x.likely = i.has(F_LIKELY);
	x.reg = i.has(F_JREG);
	if (i.has(F_BRANCH) || i.has(F_JUMP))
		x.target = i.target();
	if (i.has(F_LINK))
		x.link = i.op == Op::JALR ? i.rd() : 31u;
	return x;
}

// A branch or jump and its delay slot. The condition or target register is read before the
// slot runs (Interpreter.cpp:358-583), and before the link is written: JALR as in ARMSX2
// (:572-583), BxxAL(L) as on the console, where ARMSX2 links first (:404-448, 534-560).
void UnitEmitter::control(const Insn &i)
{
	const std::uint32_t a = i.pc, ret = a + 8;
	const Insn s = p_.insn(a + 4);
	falls_ = false;
	if (!emitted_natively(i.op)) {
		pending_ += i.inf().cost;
		unimplemented(i);
		return;
	}
	if (slot_kind(i, s, p_.has_word(a + 4)) == SlotKind::Transfer) {
		slot_transfer(i, s);
		return;
	}
	const bool likely = i.has(F_LIKELY);
	const std::uint32_t slot_cost = s.inf().cost;

	pending_ += i.inf().cost + (likely ? 0u : slot_cost);
	flush();
	falls_ = !i.has(F_STOP);
	const std::vector<std::string> slot = slot_code(s);
	const Xfer xi = xfer_of(i);
	const std::string &cond = xi.cond;

	if (i.has(F_BRANCH)) {
		const std::uint32_t t = i.target();
		const bool call = i.has(F_CALL);
		out("{");
		++indent_;
		out("const int t_ = " + cond + ";");
		if (xi.host)  // the host may stop inside cpcond2: before the delay slot runs
			out(fmt("if (c->pc != %s) return;", h32(a + 4).c_str()));
		// BLTZAL/BGEZAL(L) link even when not taken, after the condition is read: with rs = $ra
		// the console tests the old $ra (ARMSX2's autocases_sa.h kBranchCases).
		if (call)
			W(31, h64(ret));
		if (likely) {
			out("if (t_) {");
			++indent_;
			out(fmt("c->budget -= %u;", slot_cost));
			emit_block(slot);
		} else {
			emit_block(slot);
			out("if (t_) {");
			++indent_;
		}
		if (call)
			call_to(t, ret, a);
		else
			jump_to(t, a);
		--indent_;
		out("}");
		--indent_;
		out("}");
		return;
	}

	switch (i.op) {
	case Op::J:
		emit_block(slot);
		jump_to(i.target(), a);
		break;
	case Op::JAL:
		W(31, h64(ret));
		emit_block(slot);
		call_to(i.target(), ret, a);
		break;
	case Op::JR:
		// Every JR checkpoints, $ra included: a loop can close through jr $ra, so every cycle
		// of the guest's control flow passes a checkpoint.
		out("{");
		++indent_;
		out("const uint32_t t_ = " + R32(i.rs()) + ";");
		emit_block(slot);
		reg_target_check(a, "t_");
		out("RC_CHECKPOINT(c, t_);");
		if (i.rs() == 31) {
			out("c->pc = t_;");
			out("return;");
		} else {
			out(fmt("c->pc = t_; c->xfer_from = %s;", h32(a).c_str()));
			out("RC_TAILCALL(rc_dispatch, c, RC_XFER_JUMP, depth);");
		}
		--indent_;
		out("}");
		break;
	case Op::JALR:
		out("{");
		++indent_;
		out("const uint32_t t_ = " + R32(i.rs()) + ";");
		W(i.rd(), h64(ret));
		emit_block(slot);
		reg_target_check(a, "t_");
		out("RC_CHECKPOINT(c, t_);");
		out(fmt("RC_CALL_DISPATCH(c, rc_dispatch, t_, %s, %s, depth);", h32(a).c_str(), h32(ret).c_str()));
		--indent_;
		out("}");
		break;
	default:
		break;
	}
}

// A branch or jump B in the delay slot of a branch or jump A with a static target (SlotKind::
// Transfer). The EE runs B as A's slot; B's own delay slot is then A's
// target when A is taken (the hardware reading of ps2autotests cpu/ee/branchdelay), or a + 8
// when A is not taken; after that B's transfer applies, or execution goes on after B's slot.
// A call in such a pair links as usual but transfers as a jump (no native frame), and every
// path ends with a checkpoint before its transfer; analysis makes all these targets entries.
void UnitEmitter::slot_transfer(const Insn &A, const Insn &B)
{
	const std::uint32_t a = A.pc, b = B.pc;
	const Xfer xa = xfer_of(A), xb = xfer_of(B);
	pending_ += A.inf().cost + (xa.likely ? 0u : B.inf().cost);
	flush();
	out("{");
	++indent_;
	// A: condition, then link (its target is static; the order of control()).
	const bool a_cond = !xa.cond.empty();
	if (a_cond)
		out("const int ka_ = " + xa.cond + ";");
	if (xa.host)
		out(fmt("if (c->pc != %s) return;", h32(a + 4).c_str()));
	if (xa.link)
		W(xa.link, h64(a + 8));
	if (xa.likely) {  // A not taken: its slot B is nullified
		out("if (!ka_) {");
		++indent_;
		exit_to(a + 8, a, "RC_XFER_FALL");
		--indent_;
		out("}");
		out(fmt("c->budget -= %u;", B.inf().cost));
	}
	// B, as A's slot: target register, condition, link.
	if (!emitted_natively(B.op)) {
		if (a_cond && !xa.likely)
			out("(void)ka_;");  // read only by the paths after B (e2e.unimplemented_writer)
		unimplemented(B);
		--indent_;
		out("}");
		return;
	}
	if (xb.reg)
		out("const uint32_t tb_ = " + R32(B.rs()) + ";");
	const bool b_cond = !xb.cond.empty();
	if (b_cond)
		out("const int kb_ = " + xb.cond + ";");
	if (xb.host)
		out(fmt("if (c->pc != %s) return;", h32(b + 4).c_str()));
	if (xb.link)
		W(xb.link, h64(b + 8));

	auto go = [&](std::uint32_t t, std::uint32_t from) {
		out(fmt("RC_CHECKPOINT(c, %s);", h32(t).c_str()));
		exit_to(t, from, "RC_XFER_DIRECT");
	};
	// B's slot is the instruction at x; then B's transfer, or x + 4.
	auto path = [&](std::uint32_t x) {
		if (xb.likely) {  // B not taken: its slot is nullified
			out("if (!kb_) {");
			++indent_;
			go(x + 4, b);
			--indent_;
			out("}");
		}
		const Insn sl = p_.insn(x);
		out(fmt("c->budget -= %u;", sl.inf().cost));
		emit_block(slot_code(sl));
		if (b_cond && !xb.likely) {
			out("if (!kb_) {");
			++indent_;
			go(x + 4, b);
			--indent_;
			out("}");
		}
		if (xb.reg) {
			reg_target_check(b, "tb_");
			out("RC_CHECKPOINT(c, tb_);");
			if (B.op == Op::JR && B.rs() == 31) {
				out("c->pc = tb_;");
				out("return;");
			} else {
				out(fmt("c->pc = tb_; c->xfer_from = %s;", h32(b).c_str()));
				out("RC_TAILCALL(rc_dispatch, c, RC_XFER_JUMP, depth);");
			}
		} else {
			go(xb.target, b);
		}
	};
	if (a_cond) {
		out("if (ka_) {");
		++indent_;
	}
	path(xa.target);
	if (a_cond) {
		--indent_;
		out("}");
		if (!xa.likely)
			path(a + 8);  // A not taken: B ran as A's slot, and a + 8 is B's slot
	}
	--indent_;
	out("}");
}

// One instruction without a delay slot. Returns false when it never falls through.
bool UnitEmitter::simple(const Insn &i)
{
	const unsigned rs = i.rs(), rt = i.rt(), rd = i.rd(), sa = i.sa();
	const std::uint32_t pc = i.pc;
	const std::uint32_t imm32 = static_cast<std::uint32_t>(i.simm());
	const std::uint64_t imm64 = static_cast<std::uint64_t>(static_cast<std::int64_t>(i.simm()));
	pending_ += i.inf().cost;
	// Fatal exits charge every executed instruction, this one included.
	const std::string ovf = fatal_stmt(pc, "RC_FATAL_OVERFLOW");
	const std::string trap = fatal_stmt(pc, "RC_FATAL_TRAP");
	const std::string pend = due_arg();
	// Loads and stores of 2, 4 or 8 bytes check their alignment first (RC_FATAL_ADDRESS); the
	// access then uses a_ and never crosses a page.
	auto aligned = [&](unsigned mask) {
		out("{");
		++indent_;
		out("const uint32_t a_ = " + ea(i) + ";");
		out(fmt("if (RC_UNLIKELY(a_ & %uu)) %s", mask, fatal_stmt(pc, "RC_FATAL_ADDRESS").c_str()));
	};
	auto close = [&]() {
		--indent_;
		out("}");
	};

	if (!emitted_natively(i.op)) {
		if (i.has(F_RESERVED)) {
			flush();
			out(fmt("rc_fatal(c, %s, RC_FATAL_RESERVED); return;", h32(pc).c_str()));
		} else {
			unimplemented(i);
		}
		return false;
	}

	// ==== MMI: one statement from emit_mmi.h (helpers: rc_helpers/mmi.h) =====
	if (i.inf().unit == Unit::MMI) {
		out(mmi_statement(i));
		return true;
	}
	// ==== end of MMI ===========================================================================

	// ==== COP2 (VU0 macro mode): one statement from emit_vu0.h (helpers:
	// rc_helpers/vu0.h) for the register-only ops; the memory ops and host calls below ========
	if (i.inf().unit == Unit::VU0) {
		const std::string st = vu0_statement(i);
		if (!st.empty()) {
			out(st);
			return true;
		}
	}

	switch (i.op) {
	// ---- shifts -----------------------------------------------------------------------
	case Op::SLL:
		if (i.word == 0)
			out("/* nop */");
		else
			W(rd, fmt("rc_sll(%s, %u)", R(rt).c_str(), sa));
		break;
	case Op::SRL: W(rd, fmt("rc_srl(%s, %u)", R(rt).c_str(), sa)); break;
	case Op::SRA: W(rd, fmt("rc_sra(%s, %u)", R(rt).c_str(), sa)); break;
	case Op::SLLV: W(rd, fmt("rc_sll(%s, %s)", R(rt).c_str(), R32(rs).c_str())); break;
	case Op::SRLV: W(rd, fmt("rc_srl(%s, %s)", R(rt).c_str(), R32(rs).c_str())); break;
	case Op::SRAV: W(rd, fmt("rc_sra(%s, %s)", R(rt).c_str(), R32(rs).c_str())); break;
	case Op::DSLL: W(rd, fmt("rc_dsll(%s, %u)", R(rt).c_str(), sa)); break;
	case Op::DSRL: W(rd, fmt("rc_dsrl(%s, %u)", R(rt).c_str(), sa)); break;
	case Op::DSRA: W(rd, fmt("rc_dsra(%s, %u)", R(rt).c_str(), sa)); break;
	case Op::DSLL32: W(rd, fmt("rc_dsll(%s, %u)", R(rt).c_str(), sa + 32)); break;
	case Op::DSRL32: W(rd, fmt("rc_dsrl(%s, %u)", R(rt).c_str(), sa + 32)); break;
	case Op::DSRA32: W(rd, fmt("rc_dsra(%s, %u)", R(rt).c_str(), sa + 32)); break;
	case Op::DSLLV: W(rd, fmt("rc_dsll(%s, %s)", R(rt).c_str(), R32(rs).c_str())); break;
	case Op::DSRLV: W(rd, fmt("rc_dsrl(%s, %s)", R(rt).c_str(), R32(rs).c_str())); break;
	case Op::DSRAV: W(rd, fmt("rc_dsra(%s, %s)", R(rt).c_str(), R32(rs).c_str())); break;

	// ---- ALU --------------------------------------------------------------------------
	case Op::ADD:
		out(fmt("{ uint64_t v_; if (rc_add32_ov(%s, %s, &v_)) %s", R32(rs).c_str(), R32(rt).c_str(), ovf.c_str()));
		W(rd, "v_");
		out("}");
		break;
	case Op::SUB:
		out(fmt("{ uint64_t v_; if (rc_add32_ov(%s, 0u - %s, &v_)) %s", R32(rs).c_str(), R32(rt).c_str(), ovf.c_str()));
		W(rd, "v_");
		out("}");
		break;
	case Op::ADDI:
		out(fmt("{ uint64_t v_; if (rc_add32_ov(%s, %s, &v_)) %s", R32(rs).c_str(), h32(imm32).c_str(), ovf.c_str()));
		W(rt, "v_");
		out("}");
		break;
	case Op::DADD:
		out(fmt("{ uint64_t v_; if (rc_add64_ov(%s, %s, &v_)) %s", R(rs).c_str(), R(rt).c_str(), ovf.c_str()));
		W(rd, "v_");
		out("}");
		break;
	case Op::DSUB:
		out(fmt("{ uint64_t v_; if (rc_add64_ov(%s, 0ull - %s, &v_)) %s", R(rs).c_str(), R(rt).c_str(), ovf.c_str()));
		W(rd, "v_");
		out("}");
		break;
	case Op::DADDI:
		out(fmt("{ uint64_t v_; if (rc_add64_ov(%s, %s, &v_)) %s", R(rs).c_str(), h64(imm64).c_str(), ovf.c_str()));
		W(rt, "v_");
		out("}");
		break;
	case Op::ADDU: W(rd, fmt("rc_sx32(%s + %s)", R32(rs).c_str(), R32(rt).c_str())); break;
	case Op::SUBU: W(rd, fmt("rc_sx32(%s - %s)", R32(rs).c_str(), R32(rt).c_str())); break;
	case Op::ADDIU: W(rt, fmt("rc_sx32(%s + %s)", R32(rs).c_str(), h32(imm32).c_str())); break;
	case Op::DADDU: W(rd, R(rs) + " + " + R(rt)); break;
	case Op::DSUBU: W(rd, R(rs) + " - " + R(rt)); break;
	case Op::DADDIU: W(rt, R(rs) + " + " + h64(imm64)); break;
	case Op::AND: W(rd, R(rs) + " & " + R(rt)); break;
	case Op::OR: W(rd, R(rs) + " | " + R(rt)); break;
	case Op::XOR: W(rd, R(rs) + " ^ " + R(rt)); break;
	case Op::NOR: W(rd, "~(" + R(rs) + " | " + R(rt) + ")"); break;
	case Op::ANDI: W(rt, R(rs) + " & " + h64(i.uimm())); break;
	case Op::ORI: W(rt, R(rs) + " | " + h64(i.uimm())); break;
	case Op::XORI: W(rt, R(rs) + " ^ " + h64(i.uimm())); break;
	case Op::SLT: W(rd, fmt("rc_slt(%s, %s)", R(rs).c_str(), R(rt).c_str())); break;
	case Op::SLTU: W(rd, fmt("rc_sltu(%s, %s)", R(rs).c_str(), R(rt).c_str())); break;
	case Op::SLTI: W(rt, fmt("rc_slt(%s, %s)", R(rs).c_str(), h64(imm64).c_str())); break;
	case Op::SLTIU: W(rt, fmt("rc_sltu(%s, %s)", R(rs).c_str(), h64(imm64).c_str())); break;
	case Op::LUI:
		W(rt, h64(static_cast<std::uint64_t>(static_cast<std::int64_t>(static_cast<std::int32_t>(i.uimm() << 16)))));
		break;
	case Op::MOVZ:
		if (rd)
			out(fmt("if (%s == 0) c->gpr[%u].lo = %s;", R(rt).c_str(), rd, R(rs).c_str()));
		break;
	case Op::MOVN:
		if (rd)
			out(fmt("if (%s != 0) c->gpr[%u].lo = %s;", R(rt).c_str(), rd, R(rs).c_str()));
		break;

	// ---- HI/LO, pipe 1, SA ------------------------------------------------------------
	case Op::MFHI: W(rd, "c->hi.lo"); break;
	case Op::MFLO: W(rd, "c->lo.lo"); break;
	case Op::MTHI: out("c->hi.lo = " + R(rs) + ";"); break;
	case Op::MTLO: out("c->lo.lo = " + R(rs) + ";"); break;
	case Op::MFHI1: W(rd, "c->hi.hi"); break;
	case Op::MFLO1: W(rd, "c->lo.hi"); break;
	case Op::MTHI1: out("c->hi.hi = " + R(rs) + ";"); break;
	case Op::MTLO1: out("c->lo.hi = " + R(rs) + ";"); break;
	case Op::MULT: case Op::MULTU: case Op::MULT1: case Op::MULTU1:
	case Op::MADD: case Op::MADDU: case Op::MADD1: case Op::MADDU1: {
		const bool p1 = i.op == Op::MULT1 || i.op == Op::MULTU1 || i.op == Op::MADD1 || i.op == Op::MADDU1;
		std::string call;
		if (i.op == Op::MULT || i.op == Op::MULT1)
			call = fmt("rc_mult(c, %d, %s, %s)", p1, R(rs).c_str(), R(rt).c_str());
		else if (i.op == Op::MULTU || i.op == Op::MULTU1)
			call = fmt("rc_multu(c, %d, %s, %s)", p1, R(rs).c_str(), R(rt).c_str());
		else
			call = fmt("rc_madd(c, %d, %s, %s, %d)", p1, R(rs).c_str(), R(rt).c_str(),
			           i.op == Op::MADDU || i.op == Op::MADDU1);
		if (rd)
			W(rd, call);
		else
			out("(void)" + call + ";");
		break;
	}
	case Op::DIV: out(fmt("rc_div(c, 0, %s, %s);", R(rs).c_str(), R(rt).c_str())); break;
	case Op::DIVU: out(fmt("rc_divu(c, 0, %s, %s);", R(rs).c_str(), R(rt).c_str())); break;
	case Op::DIV1: out(fmt("rc_div(c, 1, %s, %s);", R(rs).c_str(), R(rt).c_str())); break;
	case Op::DIVU1: out(fmt("rc_divu(c, 1, %s, %s);", R(rs).c_str(), R(rt).c_str())); break;
	case Op::MFSA: W(rd, "(uint64_t)c->sa"); break;
	case Op::MTSA: out("c->sa = " + R32(rs) + " & 0xFu;"); break;
	case Op::MTSAB: out(fmt("c->sa = rc_mtsab(%s, %s);", R(rs).c_str(), h32(imm32).c_str())); break;
	case Op::MTSAH: out(fmt("c->sa = rc_mtsah(%s, %s);", R(rs).c_str(), h32(imm32).c_str())); break;

	// ---- loads and stores (the access happens even for $zero: MMIO side effects) -------
	case Op::LB: case Op::LBU: {
		const std::string call = fmt("%s(c, %s, %s)", i.op == Op::LB ? "rc_lb" : "rc_lbu", ea(i).c_str(), pend.c_str());
		if (rt)
			W(rt, call);
		else
			out("(void)" + call + ";");
		break;
	}
	case Op::LH: case Op::LHU: case Op::LW: case Op::LWU: case Op::LD: {
		const char *fn = i.op == Op::LH ? "rc_lh" : i.op == Op::LHU ? "rc_lhu" : i.op == Op::LW ? "rc_lw"
		               : i.op == Op::LWU ? "rc_lwu" : "rc_ld";
		aligned(i.op == Op::LD ? 7u : (i.op == Op::LH || i.op == Op::LHU) ? 1u : 3u);
		const std::string call = fmt("%s(c, a_, %s)", fn, pend.c_str());
		if (rt)
			W(rt, call);
		else
			out("(void)" + call + ";");
		close();
		break;
	}
	case Op::LWL: case Op::LWR: case Op::LDL: case Op::LDR: {
		const char *fn = i.op == Op::LWL ? "rc_lwl" : i.op == Op::LWR ? "rc_lwr" : i.op == Op::LDL ? "rc_ldl" : "rc_ldr";
		const bool w = i.op == Op::LWL || i.op == Op::LWR;
		if (rt)
			W(rt, fmt("%s(c, %s, %s, %s)", fn, ea(i).c_str(), R(rt).c_str(), pend.c_str()));
		else
			out(fmt("(void)%s(c, (%s) & ~%s, %s);", w ? "rc_read32" : "rc_read64", ea(i).c_str(), w ? "3u" : "7u",
			        pend.c_str()));
		break;
	}
	case Op::LQ:
		if (rt)
			out(fmt("rc_lq(c, %s, &c->gpr[%u], %s);", ea(i).c_str(), rt, pend.c_str()));
		else
			out(fmt("{ rc_u128 q_; rc_lq(c, %s, &q_, %s); }", ea(i).c_str(), pend.c_str()));
		break;
	case Op::SB: out(fmt("rc_sb(c, %s, %s, %s);", ea(i).c_str(), R(rt).c_str(), pend.c_str())); break;
	case Op::SH: case Op::SW: case Op::SD:
		aligned(i.op == Op::SD ? 7u : i.op == Op::SH ? 1u : 3u);
		out(fmt("%s(c, a_, %s, %s);", i.op == Op::SD ? "rc_sd" : i.op == Op::SH ? "rc_sh" : "rc_sw", R(rt).c_str(),
		        pend.c_str()));
		close();
		break;
	case Op::SWL: out(fmt("rc_swl(c, %s, %s, %s);", ea(i).c_str(), R(rt).c_str(), pend.c_str())); break;
	case Op::SWR: out(fmt("rc_swr(c, %s, %s, %s);", ea(i).c_str(), R(rt).c_str(), pend.c_str())); break;
	case Op::SDL: out(fmt("rc_sdl(c, %s, %s, %s);", ea(i).c_str(), R(rt).c_str(), pend.c_str())); break;
	case Op::SDR: out(fmt("rc_sdr(c, %s, %s, %s);", ea(i).c_str(), R(rt).c_str(), pend.c_str())); break;
	case Op::SQ: out(fmt("rc_sq(c, %s, &c->gpr[%u], %s);", ea(i).c_str(), rt, pend.c_str())); break;

	// ---- system --------------------------------------------------------------------------
	case Op::SYSCALL:
		flush();
		out(fmt("c->pc = %s;", h32(pc + 4).c_str()));
		out(fmt("c->api->syscall(c, %s);", h32(pc).c_str()));
		out(fmt("if (c->pc != %s) return;", h32(pc + 4).c_str()));
		break;
	case Op::BREAK:
		flush();
		out(fmt("rc_fatal(c, %s, RC_FATAL_BREAK); return;", h32(pc).c_str()));
		return false;
	case Op::SYNC: out("/* sync: no-op */"); break;
	case Op::PREF: out("/* pref: no-op */"); break;
	case Op::CACHE: out("/* cache: no-op (EnableEECache is off at the pin) */"); break;
	case Op::TGE: out(fmt("if ((int64_t)%s >= (int64_t)%s) %s", R(rs).c_str(), R(rt).c_str(), trap.c_str())); break;
	case Op::TGEU: out(fmt("if (%s >= %s) %s", R(rs).c_str(), R(rt).c_str(), trap.c_str())); break;
	case Op::TLT: out(fmt("if ((int64_t)%s < (int64_t)%s) %s", R(rs).c_str(), R(rt).c_str(), trap.c_str())); break;
	case Op::TLTU: out(fmt("if (%s < %s) %s", R(rs).c_str(), R(rt).c_str(), trap.c_str())); break;
	case Op::TEQ: out(fmt("if (%s == %s) %s", R(rs).c_str(), R(rt).c_str(), trap.c_str())); break;
	case Op::TNE: out(fmt("if (%s != %s) %s", R(rs).c_str(), R(rt).c_str(), trap.c_str())); break;
	case Op::TGEI: out(fmt("if ((int64_t)%s >= (int64_t)%s) %s", R(rs).c_str(), h64(imm64).c_str(), trap.c_str())); break;
	case Op::TGEIU: out(fmt("if (%s >= %s) %s", R(rs).c_str(), h64(imm64).c_str(), trap.c_str())); break;
	case Op::TLTI: out(fmt("if ((int64_t)%s < (int64_t)%s) %s", R(rs).c_str(), h64(imm64).c_str(), trap.c_str())); break;
	case Op::TLTIU: out(fmt("if (%s < %s) %s", R(rs).c_str(), h64(imm64).c_str(), trap.c_str())); break;
	case Op::TEQI: out(fmt("if (%s == %s) %s", R(rs).c_str(), h64(imm64).c_str(), trap.c_str())); break;
	case Op::TNEI: out(fmt("if (%s != %s) %s", R(rs).c_str(), h64(imm64).c_str(), trap.c_str())); break;

	// ---- COP0 through the host -------------------------------------------------------------
	// Like SYSCALL: c->pc holds pc + 4 during the call, and generated code returns when the host
	// changed it, e.g. to stop. In a delay slot pc + 4 is the address
	// after the slot, so there the host may only stop. MFC0 writes rt only after the compare: a
	// host that stops inside cop0_read leaves the state before the instruction (4.5, 4.9).
	case Op::MFC0:
		flush();
		out(fmt("c->pc = %s;", h32(pc + 4).c_str()));
		if (rt) {
			out(fmt("{ const uint32_t v_ = c->api->cop0_read(c, %s);", h32(i.word).c_str()));
			out(fmt("if (c->pc != %s) return;", h32(pc + 4).c_str()));
			W(rt, "rc_sx32(v_)");
			out("}");
		} else {
			out(fmt("(void)c->api->cop0_read(c, %s);", h32(i.word).c_str()));
			out(fmt("if (c->pc != %s) return;", h32(pc + 4).c_str()));
		}
		break;
	case Op::MTC0:
		flush();
		out(fmt("c->pc = %s;", h32(pc + 4).c_str()));
		out(fmt("c->api->cop0_write(c, %s, %s);", h32(i.word).c_str(), R32(rt).c_str()));
		out(fmt("if (c->pc != %s) return;", h32(pc + 4).c_str()));
		break;
	case Op::EI: case Op::DI: case Op::TLBR: case Op::TLBWI: case Op::TLBWR: case Op::TLBP:
		flush();
		out(fmt("c->pc = %s;", h32(pc + 4).c_str()));
		out(fmt("c->api->cop0_op(c, %s, %s);", h32(i.word).c_str(), h32(pc).c_str()));
		out(fmt("if (c->pc != %s) return;", h32(pc + 4).c_str()));
		break;
	case Op::ERET:
		flush();
		out(fmt("c->api->cop0_op(c, %s, %s);", h32(i.word).c_str(), h32(pc).c_str()));
		out("return;");
		return false;

	// ==== COP1 (EE FPU, Tier A) ==========================================
	// LWC1/SWC1 here with the other memory accesses (BC1x are branches, xfer_of); every other
	// COP1 instruction is one statement from emit_cop1.h (helpers: rc_helpers/fpu_cop1.h).
	case Op::LWC1:  // misaligned: FPU.cpp:1275 skips the access too
		aligned(3u);
		out(fmt("c->fpr[%u] = rc_read32(c, a_, %s);", rt, pend.c_str()));
		close();
		break;
	case Op::SWC1:
		aligned(3u);
		out(fmt("rc_write32(c, a_, c->fpr[%u], %s);", rt, pend.c_str()));
		close();
		break;
	case Op::MFC1: case Op::CFC1: case Op::MTC1: case Op::CTC1: case Op::MOV_S:
	case Op::ADD_S: case Op::ADDA_S: case Op::SUB_S: case Op::SUBA_S:
	case Op::MUL_S: case Op::MULA_S: case Op::MADD_S: case Op::MSUB_S: case Op::MADDA_S: case Op::MSUBA_S:
	case Op::DIV_S: case Op::SQRT_S: case Op::RSQRT_S:
	case Op::ABS_S: case Op::NEG_S: case Op::MAX_S: case Op::MIN_S: case Op::CVT_S: case Op::CVT_W:
	case Op::C_F: case Op::C_EQ: case Op::C_LT: case Op::C_LE:
		out(cop1_statement(i));
		break;
	// ==== end of COP1 =======================================================================

	// ==== COP2 (VU0 macro mode) ============================================
	// LQC2/SQC2 align down to 16 bytes like LQ/SQ (rc_mem.h); ARMSX2 accesses an unaligned
	// address unmasked (VU0.cpp:130-148), a documented difference (4.9). A load into VF0 still
	// reads (MMIO side effects) into a temporary.
	case Op::LQC2:
		if (rt)
			out(fmt("rc_lq(c, %s, &c->vu0.vf[%u], %s);", ea(i).c_str(), rt, pend.c_str()));
		else
			out(fmt("{ rc_u128 q_; rc_lq(c, %s, &q_, %s); }", ea(i).c_str(), pend.c_str()));
		break;
	case Op::SQC2: out(fmt("rc_sq(c, %s, &c->vu0.vf[%u], %s);", ea(i).c_str(), rt, pend.c_str())); break;
	// CFC2 of a host-owned register, CTC2 to FBRST or CMSAR1, VCALLMS and VCALLMSR: through the
	// host, with c->pc = pc + 4 and a compare after, as for COP0 (4.6). CFC2 writes rt only when
	// the host did not stop. The host writes CMSAR1 before it kicks VU1, so a stop there leaves
	// the written value.
	case Op::CFC2:
		flush();
		out(fmt("c->pc = %s;", h32(pc + 4).c_str()));
		out(fmt("{ const uint32_t v_ = c->api->cop2_read(c, %s);", h32(i.word).c_str()));
		out(fmt("if (c->pc != %s) return;", h32(pc + 4).c_str()));
		W(rt, "rc_sx32(v_)");
		out("}");
		break;
	case Op::CTC2:
		flush();
		out(fmt("c->pc = %s;", h32(pc + 4).c_str()));
		out(fmt("c->api->cop2_op(c, %s, %s);", h32(i.word).c_str(), h32(pc).c_str()));
		out(fmt("if (c->pc != %s) return;", h32(pc + 4).c_str()));
		break;
	// VCALLMS / VCALLMSR (translator 0.4.3): rc_vu0_callms calls the translated VU0 function of
	// the host's RcVu0Direct table for the start pair itself, else cop2_op as above (4.6).
	case Op::VCALLMS: case Op::VCALLMSR:
		flush();
		out(fmt("c->pc = %s;", h32(pc + 4).c_str()));
		if (i.op == Op::VCALLMS)
			out(fmt("rc_vu0_callms(c, %uu, %s, %s);", (i.word >> 6) & 0x1FFu, h32(i.word).c_str(), h32(pc).c_str()));
		else
			out(fmt("rc_vu0_callms(c, c->vu0.vi[27] & 0x1FFu, %s, %s);", h32(i.word).c_str(), h32(pc).c_str()));
		out(fmt("if (c->pc != %s) return;", h32(pc + 4).c_str()));
		break;
	// The VU memory ops (VUops.cpp:1204-1345): the address is VI x 16, pre-decremented to 16
	// bits for the D forms. Bit 0x4000 set reaches VU1's VF and VI registers (GET_VU_MEM), which
	// the host maps only from N3: RC_FATAL_VU1_WINDOW before any effect, also where the
	// reference would skip the access. The write-backs follow ARMSX2's tests: LQD by the 4-bit is,
	// LQI by the 5-bit fs, SQI and SQD by the 5-bit ft; a write-back to VI0 (a field of 16) is
	// dropped, where ARMSX2 writes VI0 (a documented difference, 4.9).
	case Op::VLQI: case Op::VLQD: case Op::VSQI: case Op::VSQD: case Op::VILWR: case Op::VISWR: {
		const unsigned f5s = i.rd(), f5t = i.rt(), is = f5s & 15u, it = f5t & 15u;
		const unsigned dest = (i.word >> 21) & 15u;
		const bool dec = i.op == Op::VLQD || i.op == Op::VSQD;
		const unsigned base = (i.op == Op::VSQI || i.op == Op::VSQD) ? it : is;
		out("{");
		++indent_;
		if (dec)
			out(fmt("const uint32_t s_ = (rc_vi16(c, %u) - 1u) & 0xFFFFu;", base));
		out(dec ? std::string("const uint32_t va_ = s_ * 16u;") : fmt("const uint32_t va_ = rc_vi16(c, %u) * 16u;", base));
		out("if (RC_UNLIKELY(va_ & 0x4000u)) " + fatal_stmt(pc, "RC_FATAL_VU1_WINDOW"));
		switch (i.op) {
		case Op::VLQI:
			if (f5t)
				out(fmt("rc_vu0_load(c, %u, %uu, va_, %s);", f5t, dest, pend.c_str()));
			if (f5s && is)
				out(fmt("rc_vi_set16(c, %u, rc_vi16(c, %u) + 1u);", is, is));
			break;
		case Op::VLQD:
			if (is)
				out(fmt("rc_vi_set16(c, %u, s_);", is));
			if (f5t)
				out(fmt("rc_vu0_load(c, %u, %uu, va_, %s);", f5t, dest, pend.c_str()));
			break;
		case Op::VSQI:
			out(fmt("rc_vu0_store(c, %u, %uu, va_, %s);", f5s, dest, pend.c_str()));
			if (f5t && it)
				out(fmt("rc_vi_set16(c, %u, rc_vi16(c, %u) + 1u);", it, it));
			break;
		case Op::VSQD:
			if (f5t && it)
				out(fmt("rc_vi_set16(c, %u, s_);", it));
			out(fmt("rc_vu0_store(c, %u, %uu, va_, %s);", f5s, dest, pend.c_str()));
			break;
		case Op::VILWR:
			if (it)
				out(fmt("rc_vilwr(c, %u, %uu, va_, %s);", it, dest, pend.c_str()));
			break;
		default:  // VISWR
			out(fmt("rc_viswr(c, %u, %uu, va_, %s);", it, dest, pend.c_str()));
			break;
		}
		close();
		break;
	}
	// ==== end of COP2 =======================================================================

	default:
		// emitted_natively() and this switch disagree: a translator bug, caught by the tests.
		out(fmt("#error \"rc-codegen: no emitter for %s\"", name(i.op)));
		break;
	}
	return true;
}

std::string UnitEmitter::run()
{
	const std::vector<std::uint32_t> &addrs = p_.units().at(window_);

	// Block starts: labels and entries, plus the fall-through address after a branch whose
	// delay slot is also entered directly (the slot's own copy is emitted at its address, and
	// the branch's fall-through jumps over it).
	for (std::uint32_t a : addrs) {
		const Insn i = p_.insn(a);
		if (i.has_delay_slot() && !i.has(F_RESERVED) && !i.has(F_STOP) && p_.is_insn(a + 4) && here(a + 8))
			skip_targets_.insert(a + 8);
	}

	std::uint32_t expect = 0, last = 0;
	falls_ = false;
	for (std::uint32_t a : addrs) {
		if (falls_ && a != expect) {
			flush();
			exit_to(expect, last, "RC_XFER_FALL");
			falls_ = false;
		}
		last = a;
		if (p_.is_label(a) || skip_targets_.count(a)) {
			flush();
			lines_.push_back(Line{label(a) + ":", a, true});
			out(fmt("RC_TRACE_BLOCK(c, %s);", h32(a).c_str()));
		}
		// A function override: every way into a passes its label.
		auto ov = l_.override_slot.find(a);
		if (ov != l_.override_slot.end()) {
			const std::uint32_t k = ov->second;
			out(fmt("if (RC_UNLIKELY(rc_ovr[%u].fn != 0)) {", k));
			out("\tc->pc = (uint32_t)c->gpr[31].lo;");
			out(fmt("\tif (rc_ovr[%u].fn(c, depth, rc_ovr[%u].user) == 0)", k, k));
			out("\t\treturn;");
			out("}");
		}
		const Insn i = p_.insn(a);
		if (o_.comments)
			out(fmt("/* %08X: %s */", a, disasm(i).c_str()));
		if (i.has_delay_slot() && !i.has(F_RESERVED)) {
			control(i);
			expect = a + 8;
			if (falls_ && p_.is_insn(a + 4)) {
				exit_to(a + 8, a, "RC_XFER_FALL");
				falls_ = false;
			}
		} else {
			falls_ = simple(i);
			expect = a + 4;
		}
	}
	if (falls_) {
		flush();
		exit_to(expect, last, "RC_XFER_FALL");
	}

	// Assemble: prototype, entry switch, body with the referenced labels only.
	std::string s;
	const std::string fn = unit_fn(window_);
	const std::uint32_t base = window_ << kUnitShift;
	s += fmt("/* Unit %s: guest addresses %08X-%08X */\n", fn.c_str(), base, base + kUnitBytes - 1);
	s += "void " + fn + "(RcEe *c, uint16_t entry, uint32_t depth)\n{\n";
	s += "\t(void)depth;\n\tswitch (entry) {\n";
	auto ue = l_.unit_entries.find(window_);
	if (ue != l_.unit_entries.end()) {
		for (std::uint32_t a : ue->second) {
			s += fmt("\tcase %u: goto %s;\n", l_.entry_id.at(a), label(a).c_str());
			referenced_.insert(a);
		}
	}
	s += fmt("\tdefault: rc_fatal(c, %s, RC_FATAL_BAD_ENTRY); return;\n\t}\n", h32(base).c_str());
	for (const Line &ln : lines_) {
		if (ln.is_label) {
			if (referenced_.count(ln.label))
				s += ln.text + "\n";
		} else {
			s += ln.text + "\n";
		}
	}
	s += "}\n";
	return s;
}

void layout_module(const Program &p, Layout &l)
{
	std::uint16_t index = 0;
	for (const auto &u : p.units())
		l.unit_index[u.first] = index++;
	// The rows come from assemble_entry_table: one per pc, each in its own window's unit,
	// local numbers 1..n in pc order. Nothing here may pick a unit or a number on its own.
	for (const EntryRow &row : p.entry_table()) {
		std::vector<std::uint32_t> &v = l.unit_entries[row.unit];
		v.push_back(row.pc);
		l.entry_id[row.pc] = row.local;
	}
}

void layout_overrides(const EmitOptions &o, Layout &l)
{
	for (std::size_t k = 0; k < o.overrides.size(); ++k)
		l.override_slot[o.overrides[k]] = static_cast<std::uint32_t>(k);
}

}  // namespace

// The one list of ABI asserts: rc_module.h holds it, and rc-codegen --print-abi-asserts prints
// it as recomp/include/rc_abi_layout.h, which the hosts compile.
std::string abi_assert_lines()
{
	std::string s;
#define RC_OFF(T, f) s += fmt("_Static_assert(offsetof(%s, %s) == %zu, \"rc_abi.h differs from rc-codegen's\");\n", #T, #f, offsetof(T, f))
#define RC_SIZE(T) s += fmt("_Static_assert(sizeof(%s) == %zu, \"rc_abi.h differs from rc-codegen's\");\n", #T, sizeof(T))
	RC_SIZE(rc_u128);
	RC_SIZE(RcVu0);
	RC_OFF(RcVu0, acc);
	RC_OFF(RcVu0, vi);
	RC_SIZE(RcEe);
	RC_OFF(RcEe, gpr);
	RC_OFF(RcEe, hi);
	RC_OFF(RcEe, lo);
	RC_OFF(RcEe, sa);
	RC_OFF(RcEe, pc);
	RC_OFF(RcEe, budget);
	RC_OFF(RcEe, fpr);
	RC_OFF(RcEe, fcr31);
	RC_OFF(RcEe, facc);
	RC_OFF(RcEe, xfer_from);
	RC_OFF(RcEe, vu0);
	RC_OFF(RcEe, vtab_r);
	RC_OFF(RcEe, vtab_w);
	RC_OFF(RcEe, api);
	RC_OFF(RcEe, host);
	RC_SIZE(RcEntry);
	RC_OFF(RcEntry, unit);
	RC_OFF(RcEntry, entry);
	RC_SIZE(RcModule);
	RC_OFF(RcModule, units);
	RC_OFF(RcModule, entries);
	RC_OFF(RcModule, dispatch);
	RC_OFF(RcModule, marker);
	RC_OFF(RcModule, n_ovr);
	RC_SIZE(RcOverride);
	RC_OFF(RcOverride, fn);
	RC_OFF(RcOverride, user);
	RC_SIZE(RcHostApi);
	RC_OFF(RcHostApi, mem_read);
	RC_OFF(RcHostApi, mem_write);
	RC_OFF(RcHostApi, mem_read128);
	RC_OFF(RcHostApi, mem_write128);
	RC_OFF(RcHostApi, checkpoint);
	RC_OFF(RcHostApi, syscall);
	RC_OFF(RcHostApi, miss);
	RC_OFF(RcHostApi, fatal);
	RC_OFF(RcHostApi, cop0_read);
	RC_OFF(RcHostApi, cop0_write);
	RC_OFF(RcHostApi, cop0_op);
	RC_OFF(RcHostApi, cpcond0);
	RC_OFF(RcHostApi, cop2_read);
	RC_OFF(RcHostApi, cop2_op);
	RC_OFF(RcHostApi, cpcond2);
	RC_OFF(RcHostApi, trace_block);
	RC_OFF(RcHostApi, vu0_direct);
	RC_SIZE(RcVu1Aot);
	RC_OFF(RcVu1Aot, cycles);
	RC_OFF(RcVu1Aot, budget_end);
	RC_OFF(RcVu1Aot, pend);
	RC_SIZE(RcVu0Direct);
	RC_OFF(RcVu0Direct, ctx);
	RC_OFF(RcVu0Direct, state);
	RC_OFF(RcVu0Direct, slice);
	RC_OFF(RcVu0Direct, resume);
	RC_OFF(RcVu0Direct, fn);
#undef RC_OFF
#undef RC_SIZE
	s += "_Static_assert(RC_ABI_VERSION == " + std::to_string(RC_ABI_VERSION) + "u, \"ABI version\");\n";
	return s;
}

std::string abi_layout_header()
{
	std::string s =
		"/* SPDX-License-Identifier: GPL-3.0-or-later */\n"
		"/*\n"
		" * rc_abi_layout.h -- the layout of rc_abi.h as rc-codegen was built with it: the same\n"
		" * _Static_asserts that rc-codegen writes into every module's rc_module.h.\n"
		" * Hosts include it in a C11 file (the tiny runner's rc_run.c, for one), so a\n"
		" * host built against another layout does not compile either.\n"
		" *\n"
		" * Written by `rc-codegen --print-abi-asserts`; do not edit. After a change to rc_abi.h:\n"
		" *   build/recomp/rc-codegen --print-abi-asserts > recomp/include/rc_abi_layout.h\n"
		" * The test tools.abi_layout_current fails while this file differs from that output.\n"
		" */\n"
		"#ifndef RC_ABI_LAYOUT_H\n"
		"#define RC_ABI_LAYOUT_H\n"
		"\n"
		"#include \"rc_abi.h\"\n"
		"\n";
	s += abi_assert_lines();
	s += "\n#endif\n";
	return s;
}

std::string marker_line()
{
	std::string s = "/* PS2RC-";
	s += "GENERATED: game-derived, never commit */";
	return s;
}

namespace {

// The marker line again at least every kMarkerEvery lines, so an excerpt or a diff hunk of
// that many lines still holds one complete marker line (M-RC-GENERATED).
constexpr int kMarkerEvery = 32;

// Where a C lexer stands at the end of a line: inside a block comment, or in a line that
// continues with a backslash (a macro or a string). A marker line may go only before a line
// that starts outside both.
struct LexState {
	bool in_comment = false;
	bool continued = false;
};

void lex_line(LexState &st, const std::string &ln)
{
	char quote = 0;
	const std::size_t n = ln.size() - (ln.empty() || ln.back() != '\n' ? 0 : 1);
	for (std::size_t i = 0; i < n; ++i) {
		const char ch = ln[i];
		const char next = i + 1 < n ? ln[i + 1] : '\0';
		if (st.in_comment) {
			if (ch == '*' && next == '/') {
				st.in_comment = false;
				++i;
			}
		} else if (quote) {
			if (ch == '\\')
				++i;
			else if (ch == quote)
				quote = 0;
		} else if (ch == '"' || ch == '\'') {
			quote = ch;
		} else if (ch == '/' && next == '*') {
			st.in_comment = true;
			++i;
		} else if (ch == '/' && next == '/') {
			break;
		}
	}
	std::size_t e = n;
	while (e > 0 && (ln[e - 1] == '\r' || ln[e - 1] == ' ' || ln[e - 1] == '\t'))
		--e;
	st.continued = e > 0 && ln[e - 1] == '\\';
}

}  // namespace

std::string with_repeated_markers(const std::string &text)
{
	const std::string m = marker_line();
	std::vector<std::string> out;
	std::size_t last = 0;           // index in out of the newest marker line (or the start)
	bool have_last = false;
	std::size_t safe = 0;           // the latest index in out where a marker line may go
	bool have_safe = false;
	LexState st;
	std::size_t pos = 0;
	while (pos < text.size()) {
		std::size_t nl = text.find('\n', pos);
		if (nl == std::string::npos)
			nl = text.size() - 1;
		std::string ln = text.substr(pos, nl - pos + 1);
		pos = nl + 1;
		const bool may_insert = !st.in_comment && !st.continued;
		if (may_insert && ln.compare(0, m.size(), m) == 0) {
			out.push_back(std::move(ln));
			last = out.size() - 1;
			have_last = true;
			have_safe = false;
			continue;
		}
		if (may_insert) {
			safe = out.size();
			have_safe = true;
		}
		lex_line(st, ln);
		out.push_back(std::move(ln));
		// Lines since the newest marker (all lines when there is none yet): at most
		// kMarkerEvery - 1, so every kMarkerEvery consecutive lines hold a marker line. The
		// marker goes at the latest safe point; a block comment or a continued line longer
		// than that has none (rc-codegen writes no such thing; the test of every generated
		// file would show it).
		const std::size_t gap = have_last ? out.size() - 1 - last : out.size();
		if (gap >= static_cast<std::size_t>(kMarkerEvery) && have_safe) {
			out.insert(out.begin() + static_cast<std::ptrdiff_t>(safe), m + "\n");
			last = safe;
			have_last = true;
			// The lines after the marker hold no safe point: safe was the latest one.
			have_safe = false;
		}
	}
	std::string s;
	for (const auto &ln : out)
		s += ln;
	return s;
}

namespace {
Op g_not_emitted_for_test = Op::Unknown;  // set_not_emitted_for_test (emit_c.h)
}  // namespace

void set_not_emitted_for_test(Op op) { g_not_emitted_for_test = op; }

bool emitted_natively(Op op)
{
	if (op == g_not_emitted_for_test)
		return false;  // a test's frontier (emit_c.h); Op::Unknown is never native anyway
	const OpInfo &inf = info(op);
	switch (inf.unit) {
	case Unit::EE:
	case Unit::COP0:
		return true;
	case Unit::FPU:
		return cop1_emitted(op);  // COP1: all of it (emit_cop1.h)
	case Unit::MMI:
		return mmi_emitted(op);  // MMI: all 87 (emit_mmi.h)
	case Unit::VU0:
		return vu0_emitted(op);  // COP2: all 130 (emit_vu0.h)
	default:
		return false;  // reserved slots
	}
}

std::vector<GeneratedFile> generate_module(const Program &prog, const EmitOptions &opt, EmitStats &st)
{
	st = EmitStats{};
	Layout l;
	layout_module(prog, l);
	layout_overrides(opt, l);
	const std::size_t n_ovr = opt.overrides.size();
	std::vector<GeneratedFile> files;

	// rc_module.h: prototypes and the ABI conformance asserts.
	{
		std::string s = generated_header(opt, "unit prototypes and ABI conformance");
		s += "#ifndef RC_MODULE_H\n#define RC_MODULE_H\n\n#include \"rc_helpers/rc_helpers.h\"\n\n";
		s += abi_assert_lines();
		s += "\nvoid rc_dispatch(RcEe *c, uint16_t kind, uint32_t depth);\n";
		if (n_ovr != 0)
			s += fmt("extern RcOverride rc_ovr[%zu];\n", n_ovr);
		for (const auto &u : prog.units())
			s += "void " + unit_fn(u.first) + "(RcEe *c, uint16_t entry, uint32_t depth);\n";
		s += "\n#endif\n";
		files.push_back(GeneratedFile{"rc_module.h", s});
	}

	// One file per unit.
	for (const auto &u : prog.units()) {
		UnitEmitter e(prog, l, opt, st, u.first);
		std::string s = generated_header(opt, "one unit");
		s += "#include \"rc_module.h\"\n\n";
		s += "static const char rc_unit_marker[] __attribute__((used)) = ";
		s += module_marker_c();
		s += ";\n\n";
		s += e.run();
		files.push_back(GeneratedFile{fmt("rc_unit_%05X.c", u.first), s});
	}

	// rc_module.c: unit table, entry table, dispatcher, descriptor and the export.
	{
		std::string s = generated_header(opt, "module tables and descriptor");
		s += "#include \"rc_module.h\"\n\n";
		s += "static const char rc_module_marker[] __attribute__((used)) = ";
		s += module_marker_c();
		s += ";\n\n";
		s += fmt("static const RcUnit rc_units[%zu] = {\n", prog.units().size());
		for (const auto &u : prog.units())
			s += "\t" + unit_fn(u.first) + ",\n";
		s += "};\n\n";
		s += fmt("static const RcEntry rc_entries[%zu] = {\n", prog.entry_table().size());
		for (const EntryRow &row : prog.entry_table())
			s += fmt("\t{0x%08Xu, %uu, %uu},\n", row.pc, l.unit_index.at(row.unit), row.local);
		s += "};\n\n";
		s += fmt("#define RC_N_ENTRIES %zuu\n\n", prog.entry_table().size());
		s += "/* Continue at c->pc: binary search of the entry table, then a tail call into the unit.\n"
		     "   No entry: the miss trap (the host records the target for the next build). */\n"
		     "void rc_dispatch(RcEe *c, uint16_t kind, uint32_t depth)\n{\n"
		     "\tconst uint32_t pc = c->pc;\n"
		     "\tuint32_t lo = 0, hi = RC_N_ENTRIES;\n"
		     "\twhile (lo < hi) {\n"
		     "\t\tconst uint32_t mid = (lo + hi) >> 1;\n"
		     "\t\tif (rc_entries[mid].pc < pc)\n\t\t\tlo = mid + 1u;\n\t\telse\n\t\t\thi = mid;\n"
		     "\t}\n"
		     "\tif (lo < RC_N_ENTRIES && rc_entries[lo].pc == pc) {\n"
		     "\t\tconst RcEntry *e = &rc_entries[lo];\n"
		     "\t\tRC_TAILCALL(rc_units[e->unit], c, e->entry, depth);\n"
		     "\t}\n"
		     "\tc->api->miss(c, pc, c->xfer_from, kind);\n"
		     "}\n\n";
		if (n_ovr != 0) {
			s += "/* Function overrides: the host fills fn and user. */\n";
			s += fmt("RcOverride rc_ovr[%zu] = {\n", n_ovr);
			for (std::uint32_t a : opt.overrides)
				s += fmt("\t{0x%08Xu, 0u, 0, 0},\n", a);
			s += "};\n\n";
		}
		s += "static const RcModule rc_module_desc = {\n";
		s += "\tRC_ABI_VERSION,\n";
		s += "#if defined(RC_TRACE) && RC_TRACE\n\tRC_MF_TRACE,\n#else\n\t0u,\n#endif\n";
		auto bytes = [&](const std::uint8_t *b, std::size_t n) {
			std::string t = "\t{";
			for (std::size_t k = 0; k < n; ++k)
				t += fmt("%s0x%02X", k ? ", " : "", b[k]);
			return t + "},\n";
		};
		s += bytes(opt.elf_sha256.data(), 32);
		s += bytes(opt.config_sha256.data(), 32);
		s += fmt("\t\"%s\",\n", kRecompVersion);
		s += fmt("\trc_units,\n\t%zuu,\n\tRC_N_ENTRIES,\n\trc_entries,\n", prog.units().size());
		s += "\trc_dispatch,\n\trc_module_marker,\n\t0, 0, 0, ";
		s += n_ovr != 0 ? "rc_ovr" : "0";
		s += fmt(",\n\t0u, 0u, 0u, %zuu,\n};\n\n", n_ovr);
		s += "#if defined(_WIN32)\n#define RC_EXPORT __declspec(dllexport)\n#else\n"
		     "#define RC_EXPORT __attribute__((visibility(\"default\")))\n#endif\n\n";
		s += "RC_EXPORT const RcModule *rc_module_init(const RcHostApi *api);\n";
		s += "RC_EXPORT const RcModule *rc_module_init(const RcHostApi *api)\n{\n"
		     "\tif (api == 0 || api->abi != RC_ABI_VERSION || api->size < sizeof(RcHostApi))\n"
		     "\t\treturn 0;\n"
		     "\treturn &rc_module_desc;\n}\n";
		files.push_back(GeneratedFile{"rc_module.c", s});
	}

	st.units = static_cast<std::uint32_t>(prog.units().size());
	st.entries = static_cast<std::uint32_t>(prog.entry_table().size());
	st.overrides = static_cast<std::uint32_t>(n_ovr);
	for (GeneratedFile &f : files) {
		f.text = with_repeated_markers(f.text);
		st.c_bytes += f.text.size();
	}
	return files;
}

}  // namespace rc
