// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_kernel: the EE kernel HLE subset. The behaviour follows the
// descriptions cited in kernel.h: Play!'s PS2OS (Source/ee/PS2OS.cpp, BSD-2,
// commit 1f27232, read 2026-10-31) for the kernel's rules and ARMSX2's interpreter for the
// hardware side. No code was copied from either.
#include "rt_kernel/kernel.h"

#include <algorithm>
#include <cstring>

namespace rt::kernel {

namespace {

constexpr uint32_t kInsnEi = 0x42000038u;  // COP0 CO funct 0x38 [T EE Core Instruction Set]
constexpr uint32_t kInsnDi = 0x42000039u;
constexpr int kLineTimer3 = 12;
// ThreadParam / ThreadStatus fields [V Play! Source/ee/PS2OS.h:112-131].
constexpr uint32_t kTpStatus = 0, kTpEntry = 4, kTpStack = 8, kTpStackSize = 12, kTpGp = 16,
                   kTpInitPrio = 20, kTpCurPrio = 24, kTpAttr = 28, kTpOption = 32, kTpWaitType = 36,
                   kTpWaitId = 40, kTpWakeups = 44;
// SemaParam fields [V Play! PS2OS.h:102-110].
constexpr uint32_t kSpCount = 0, kSpMax = 4, kSpInit = 8, kSpWaiters = 12, kSpAttr = 16, kSpOption = 20;
// A thread's first $sp is 0x20 below its stack top [V Play! PS2OS.cpp:1152-1170, PS2OS.h:161-164];
// SetupThread returns the top less the context area (0x2A0) [V PS2OS.cpp:2638-2641].
constexpr uint32_t kStackFrameReserve = 0x20, kContextReserve = 0x2A0;

uint64_t sx32(uint32_t v) { return static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(v))); }

}  // namespace

bool is_sentinel(uint32_t pc) {
	pc &= ~RC_PC_UNWIND;
	return pc == kIdlePc || pc == kHandlerReturnPc || pc == kThreadExitPc;
}

Kernel::Kernel(RtMem* mem, rt::time::TimeModel* time, RtDmac* dmac, rt::gif::GsPrivRegs* gs, KernelConfig cfg)
    : mem_(mem), time_(time), dmac_(dmac), gs_(gs), cfg_(cfg) {
	threads_.resize(kMaxThreads);
	semas_.resize(kMaxSemas);
	alarms_.resize(kMaxAlarms);
	if (gs_) gs_->set_irq([this] { raise_intc(0); });
}

// --- INTC registers ------------------------------------------------------------------------

uint32_t Kernel::intc_read32(uint32_t paddr) const {
	return (paddr & ~0xFu) == kIntcMask ? intc_mask_ : (paddr & ~0xFu) == kIntcStat ? intc_stat_ : 0;
}

void Kernel::intc_write32(uint32_t paddr, uint32_t value) {
	if ((paddr & ~0xFu) == kIntcStat) intc_stat_ &= ~value;           // HwWrite.cpp:136-137
	else if ((paddr & ~0xFu) == kIntcMask) intc_mask_ ^= (value & 0xFFFFu);  // HwWrite.cpp:141-142
}

int Kernel::attach_intc() {
	static const RtMmioOps ops = {
	    [](void* u, uint32_t paddr, uint32_t size) -> uint64_t {
		    const uint32_t v = static_cast<Kernel*>(u)->intc_read32(paddr);
		    const uint32_t sh = (paddr & 3u) * 8u;
		    return size >= 4 ? v : (v >> sh) & (size == 1 ? 0xFFu : 0xFFFFu);
	    },
	    [](void* u, uint32_t paddr, uint32_t size, uint64_t value) {
		    // A narrow store acts as a word store shifted into place [V HwWrite.cpp:330-335, 361-366].
		    const uint32_t v = size >= 4 ? static_cast<uint32_t>(value)
		                                 : static_cast<uint32_t>(value << ((paddr & 3u) * 8u));
		    if ((paddr & 0xFu) < 4u || size < 4) static_cast<Kernel*>(u)->intc_write32(paddr & ~3u, v);
	    },
	    nullptr, nullptr};
	return rt_mem_map_io(mem_, kIntcStat, 0x20, &ops, this);
}

void Kernel::raise_intc(int line) {
	if (line >= 0 && line < kIntcLines) intc_stat_ |= 1u << line;
}

void Kernel::on_dmac_channel_end(int) { ++dmac_ends_; }

bool Kernel::dmac_pending() const {
	if (!dmac_) return false;
	const uint32_t s = rt_dmac_read32(dmac_, RT_DMAC_D_STAT);
	return (s & (s >> 16) & 0x7FFFu) != 0;
}

bool Kernel::can_interrupt() const {
	return !in_handler_ && (status_ & (kStatusIE | kStatusEIE)) == (kStatusIE | kStatusEIE) &&
	       (status_ & (kStatusEXL | kStatusERL)) == 0;
}

bool Kernel::deliverable() const {
	return can_interrupt() && (((status_ & kStatusIM2) && intc_pending()) || ((status_ & kStatusIM3) && dmac_pending()));
}

bool Kernel::cop0_op(RcEe*, uint32_t insn) {
	if (insn == kInsnEi) { ei(); return true; }
	if (insn == kInsnDi) { di(); return true; }
	return false;
}

// --- memory and contexts -------------------------------------------------------------------

uint32_t Kernel::rd32(uint32_t va) const { return static_cast<uint32_t>(rt_mem_read(mem_, va, 4)); }
void Kernel::wr32(uint32_t va, uint32_t v) { rt_mem_write(mem_, va, 4, v); }

void Kernel::save(const RcEe* c, Context& x) {
	std::memcpy(x.gpr, c->gpr, sizeof x.gpr);
	x.hi = c->hi;
	x.lo = c->lo;
	x.sa = c->sa;
	std::memcpy(x.fpr, c->fpr, sizeof x.fpr);
	x.fcr31 = c->fcr31;
	x.facc = c->facc;
	x.pc = c->pc & ~RC_PC_UNWIND;
}

void Kernel::load(RcEe* c, const Context& x) {
	std::memcpy(c->gpr, x.gpr, sizeof x.gpr);
	c->gpr[0] = rc_u128{};
	c->hi = x.hi;
	c->lo = x.lo;
	c->sa = x.sa;
	std::memcpy(c->fpr, x.fpr, sizeof x.fpr);
	c->fcr31 = x.fcr31;
	c->facc = x.facc;
}

const ThreadInfo& Kernel::thread(int id) const {
	static const ThreadInfo none{};
	return (id > 0 && id < kMaxThreads) ? threads_[static_cast<size_t>(id)].info : none;
}

const SemaInfo& Kernel::sema(int id) const {
	static const SemaInfo none{};
	return (id >= 0 && id < kMaxSemas) ? semas_[static_cast<size_t>(id)] : none;
}

uint32_t Kernel::thread_pc(int id) const {
	return valid_thread(id) ? threads_[static_cast<size_t>(id)].ctx.pc : 0u;
}

uint32_t Kernel::thread_ra(int id) const {
	return valid_thread(id) ? static_cast<uint32_t>(threads_[static_cast<size_t>(id)].ctx.gpr[31].lo) : 0u;
}

int Kernel::alarms_armed() const {
	int n = 0;
	for (const Alarm& a : alarms_) n += a.valid ? 1 : 0;
	return n;
}

// --- the scheduler -------------------------------------------------------------------------

bool Kernel::valid_thread(int id) const {
	return id > 0 && id < kMaxThreads && threads_[static_cast<size_t>(id)].info.state != ThreadState::Free;
}

// Before the first thread of a lower priority: FIFO inside a priority [V Play! PS2OS.cpp:982-997].
void Kernel::link(int id) {
	const int p = threads_[static_cast<size_t>(id)].info.priority;
	auto it = std::find_if(ready_.begin(), ready_.end(),
	                       [&](int t) { return threads_[static_cast<size_t>(t)].info.priority > p; });
	ready_.insert(it, id);
}

void Kernel::unlink(int id) {
	auto it = std::find(ready_.begin(), ready_.end(), id);
	if (it != ready_.end()) ready_.erase(it);
}

// [V Play! PS2OS.cpp:1152-1170]
void Kernel::reset_thread(int id) {
	Thread& t = threads_[static_cast<size_t>(id)];
	t.ctx = Context{};
	const uint32_t top = t.info.stack + t.info.stack_size;
	t.ctx.gpr[29].lo = sx32(top - kStackFrameReserve);
	t.ctx.gpr[30].lo = sx32(top - kStackFrameReserve);
	t.ctx.gpr[28].lo = sx32(t.info.gp);
	t.ctx.gpr[31].lo = sx32(kThreadExitPc);
	t.ctx.pc = t.info.entry;
	t.info.priority = t.info.init_priority;
	t.info.wait_sema = -1;
}

void Kernel::switch_to(RcEe* c, int next) {
	if (next == cur_) return;
	if (cur_ > 0) save(c, threads_[static_cast<size_t>(cur_)].ctx);
	cur_ = next;
	++stats_.switches;
	if (next > 0) {
		const Thread& t = threads_[static_cast<size_t>(next)];
		load(c, t.ctx);
		c->pc = t.ctx.pc | RC_PC_UNWIND;
	} else {
		c->pc = kIdlePc | RC_PC_UNWIND;
	}
}

void Kernel::reschedule(RcEe* c) {
	resched_pending_ = false;
	switch_to(c, ready_.empty() ? 0 : ready_.front());
}

// Play!'s ThreadShakeAndBake: no switch inside an exception (here: a handler) or while
// interrupts are disabled [V PS2OS.cpp:1004-1040]. The i-variants never switch.
bool Kernel::can_switch() const {
	return !in_handler_ && (status_ & (kStatusIE | kStatusEIE)) == (kStatusIE | kStatusEIE);
}

void Kernel::preempt(RcEe* c, bool interrupt_variant) {
	if (!interrupt_variant && can_switch()) reschedule(c);
}

// A blocked thread cannot go on, so this path switches whatever the interrupt state [I: Play!
// lets a thread that blocks with interrupts disabled run on, PS2OS.cpp:1013-1016].
void Kernel::block_current(RcEe* c, ThreadState st) {
	threads_[static_cast<size_t>(cur_)].info.state = st;
	unlink(cur_);
	reschedule(c);
}

// [V Play! PS2OS.cpp:2090-2119]
void Kernel::exit_current(RcEe* c, bool del) {
	const int id = cur_;
	if (id <= 0) return;
	threads_[static_cast<size_t>(id)].info.state = ThreadState::Dormant;
	unlink(id);
	reschedule(c);
	if (cur_ == id) {  // nothing else and the switch did not happen: go idle
		cur_ = 0;
		c->pc = kIdlePc | RC_PC_UNWIND;
	}
	if (del) threads_[static_cast<size_t>(id)] = Thread{};
	else reset_thread(id);
}

void Kernel::set_saved_v0(int id, int64_t v) { threads_[static_cast<size_t>(id)].ctx.gpr[2].lo = static_cast<uint64_t>(v); }

// [V Play! PS2OS.cpp:1247-1287]
void Kernel::release_waiter(int s, int id, int64_t v0) {
	auto& w = semas_[static_cast<size_t>(s)].waiters;
	w.erase(std::remove(w.begin(), w.end(), id), w.end());
	ThreadInfo& ti = threads_[static_cast<size_t>(id)].info;
	ti.wait_sema = -1;
	if (ti.state == ThreadState::Waiting) {
		ti.state = ThreadState::Ready;
		link(id);
	} else if (ti.state == ThreadState::SuspendedWaiting) {
		ti.state = ThreadState::Suspended;
	}
	set_saved_v0(id, v0);
}

int Kernel::boot(RcEe* c, uint32_t entry, uint32_t sp, uint32_t gp) {
	Thread& t = threads_[1];
	t = Thread{};
	t.info.state = ThreadState::Ready;
	t.info.entry = entry;
	t.info.gp = gp;
	t.info.init_priority = t.info.priority = 0;
	link(1);
	cur_ = 1;
	c->gpr[29].lo = sx32(sp);
	c->gpr[28].lo = sx32(gp);
	c->gpr[31].lo = sx32(kThreadExitPc);
	c->pc = entry;
	return 1;
}

void Kernel::checkpoint(RcEe* c) {
	if (stopped_) return;
	pump();
	deliver(c, false);
}

bool Kernel::sentinel(RcEe* c) {
	if (stopped_) return false;
	const uint32_t pc = c->pc & ~RC_PC_UNWIND;
	if (pc == kThreadExitPc) {
		exit_current(c, false);
		return true;
	}
	if (pc != kIdlePc) return false;
	++stats_.idle_steps;
	pump();
	deliver(c, true);
	if (cur_ != 0 || stopped_) return !stopped_;
	const uint64_t d = time_->next_deadline();
	if (d == UINT64_MAX) return false;  // no thread will ever be ready
	time_->advance_to(d);
	pump();
	deliver(c, true);
	return !stopped_;
}

// --- interrupts ----------------------------------------------------------------------------

void Kernel::pump() {
	using rt::time::EventKind;
	rt::time::Event e;
	while (time_->poll(e)) {
		switch (e.kind) {
		case EventKind::VblankStart:
			// SetVSyncFlag's pointers: 1 to the first, CSR to the second, then both are cleared
			// [V Play! Ee_SubSystem.cpp:351-356, PS2OS.cpp:1405-1425].
			if (vsync_flag_ptr_) wr32(vsync_flag_ptr_, 1);
			if (vsync_csr_ptr_) {
				const uint64_t csr = gs_ ? gs_->read64(rt::gif::GsPrivRegs::kBase + rt::gif::GsPrivRegs::kCsr) : 0;
				wr32(vsync_csr_ptr_, static_cast<uint32_t>(csr));
				wr32(vsync_csr_ptr_ + 4, static_cast<uint32_t>(csr >> 32));
			}
			vsync_flag_ptr_ = vsync_csr_ptr_ = 0;
			raise_intc(rt::time::kIntcVblankStart);
			break;
		case EventKind::GsVsync:
			if (gs_) gs_->vsync(e.index);
			break;
		case EventKind::VblankEnd:
			raise_intc(rt::time::kIntcVblankEnd);
			break;
		case EventKind::HblankStart:
			if (gs_) gs_->hsync();
			break;
		case EventKind::HblankEnd:
			break;
		case EventKind::TimerCompare:
		case EventKind::TimerOverflow:
			raise_intc(e.intc);
			break;
		case EventKind::User:
			if (e.index == kAlarmEventTag) {
				const size_t slot = static_cast<size_t>(e.payload & 0xFFu);
				const uint32_t gen = static_cast<uint32_t>(e.payload >> 8);
				if (slot < alarms_.size() && alarms_[slot].valid && alarms_[slot].gen == gen) {
					alarms_[slot].due = true;
					raise_intc(kLineTimer3);
				}
			} else if (hooks_.user_event) {
				hooks_.user_event(e);
			}
			break;
		}
	}
}

// Order: an INTC entry first, then the DMAC, one entry per pass, as Play! raises INT0 before
// INT1 (Ee_SubSystem.cpp:806-822) and serves one cause per exception (PS2OS.cpp:622-688) [V].
void Kernel::deliver(RcEe* c, bool idle) {
	if (in_handler_) return;
	bool ran = false;
	for (unsigned pass = 0; pass < cfg_.max_passes; ++pass) {
		// The idle thread runs with interrupts enabled [I].
		if (!idle && !can_interrupt()) break;
		if ((status_ & kStatusIM2) && intc_pending()) run_intc(c);
		else if ((status_ & kStatusIM3) && dmac_pending()) run_dmac(c);
		else break;
		ran = true;
	}
	// The reschedule at handler exit [V Play! PS2OS.cpp:1400-1403, ThreadShakeAndBake], unless
	// the continuation is no entry (KernelHooks::resumable): then at the next checkpoint.
	if ((ran || resched_pending_) && (idle || can_switch())) {
		const int next = ready_.empty() ? 0 : ready_.front();
		if (!idle && next != cur_ && hooks_.resumable && !hooks_.resumable(c->pc & ~RC_PC_UNWIND)) {
			if (!resched_pending_) ++stats_.deferred_switches;
			resched_pending_ = true;
			return;
		}
		resched_pending_ = false;
		reschedule(c);
	}
}

// One INTC entry: the lines pending at entry, in Play!'s order (GS, VBLANK start/end, VIF0,
// VIF1, VU1, IPU, T0-T3; PS2OS.cpp:667-677); the lines Play! does not serve (SBUS 1, VU0 6,
// SFIFO 13, VU0WD 14) take their numeric place [I]. Each line's STAT bit is cleared before its
// handlers run (PS2OS.cpp:825-829); handlers run in list order with $a0 = line, $a1 = arg,
// $gp = the gp at AddIntcHandler, and a negative $v0 ends the line's chain (:866). T3 then
// runs the alarms (:658-662) [V].
void Kernel::run_intc(RcEe* c) {
	++stats_.intc_dispatches;
	const uint32_t s = intc_stat_ & intc_mask_;
	static constexpr int kOrder[kIntcLines] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14};
	for (int line : kOrder) {
		const uint32_t bit = 1u << line;
		if (!(s & bit)) continue;
		intc_stat_ &= ~bit;
		const std::vector<Handler> snap = intc_handlers_;
		for (const Handler& h : snap) {
			if (h.cause != line) continue;
			const bool live = std::any_of(intc_handlers_.begin(), intc_handlers_.end(), [&](const Handler& x) { return x.id == h.id; });
			if (!live) continue;
			if (call_handler(c, h.pc, static_cast<uint32_t>(line), h.arg, c->pc & ~RC_PC_UNWIND, h.gp) < 0) break;
		}
		if (line == kLineTimer3) run_alarms(c);
	}
}

// One DMAC entry: D_STAT's CIS & CIM at entry, channel 14 down to 0 (bits 13 and 14 are SIS and
// MEIS); CIS is cleared before the channel's handlers run; $a0 = channel, $a1 = arg; a negative
// $v0 ends the chain [V Play! PS2OS.cpp:710-805].
void Kernel::run_dmac(RcEe* c) {
	++stats_.dmac_dispatches;
	const uint32_t st = rt_dmac_read32(dmac_, RT_DMAC_D_STAT);
	const uint32_t s = st & (st >> 16) & 0x7FFFu;
	for (int ch = 14; ch >= 0; --ch) {
		const uint32_t bit = 1u << ch;
		if (!(s & bit)) continue;
		rt_dmac_write32(dmac_, RT_DMAC_D_STAT, bit);
		const std::vector<Handler> snap = dmac_handlers_;
		for (const Handler& h : snap) {
			if (h.cause != ch) continue;
			const bool live = std::any_of(dmac_handlers_.begin(), dmac_handlers_.end(), [&](const Handler& x) { return x.id == h.id; });
			if (!live) continue;
			if (call_handler(c, h.pc, static_cast<uint32_t>(ch), h.arg, c->pc & ~RC_PC_UNWIND, h.gp) < 0) break;
		}
	}
}

// Due alarms in slot order: callback($a0 = id, $a1 = the delay, $a2 = arg), then released
// [V Play! PS2OS.cpp:899-975].
void Kernel::run_alarms(RcEe* c) {
	for (size_t i = 0; i < alarms_.size(); ++i) {
		Alarm& a = alarms_[i];
		if (!a.valid || !a.due) continue;
		const Alarm copy = a;
		++stats_.alarms_fired;
		call_handler(c, copy.pc, static_cast<uint32_t>(i + 1), copy.delay, copy.arg, copy.gp);
		if (alarms_[i].gen == copy.gen) alarms_[i] = Alarm{false, false, copy.gen, 0, 0, 0, 0};
	}
}

int32_t Kernel::call_handler(RcEe* c, uint32_t pc, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t gp) {
	if (!hooks_.call_guest) return 0;
	Context saved;
	save(c, saved);
	const uint32_t saved_pc = c->pc;
	c->gpr[4].lo = sx32(a0);
	c->gpr[5].lo = sx32(a1);
	c->gpr[6].lo = sx32(a2);
	c->gpr[28].lo = sx32(gp);
	c->gpr[29].lo = sx32(cfg_.handler_stack_top - kStackFrameReserve);
	c->gpr[31].lo = sx32(kHandlerReturnPc);
	c->pc = pc;
	const bool prev = in_handler_;
	in_handler_ = true;
	// IE is clear while handlers run and set again at the exit [V Play! PS2OS.cpp:618-622, 693-696].
	status_ &= ~kStatusIE;
	++stats_.handler_calls;
	hooks_.call_guest(c);
	const int32_t v0 = static_cast<int32_t>(c->gpr[2].lo);
	load(c, saved);
	c->pc = saved_pc;
	in_handler_ = prev;
	status_ |= kStatusIE;
	return v0;
}

int Kernel::add_handler(std::vector<Handler>& list, int& next_id, int cause, uint32_t pc, int32_t next,
                        uint32_t a, uint32_t gp) {
	if (list.size() >= static_cast<size_t>(kMaxHandlers)) return -1;
	const Handler h{next_id++, cause, pc, a, gp};
	// next 0: the head, -1: the tail, otherwise before handler `next` [V Play! PS2OS.cpp:1757-1771].
	if (next == 0) list.insert(list.begin(), h);
	else if (next == -1) list.push_back(h);
	else {
		auto it = std::find_if(list.begin(), list.end(), [&](const Handler& x) { return x.id == next; });
		list.insert(it, h);
	}
	return h.id;
}

// Returns the handlers left for the cause [V Play! PS2OS.cpp:1777-1803].
int Kernel::remove_handler(std::vector<Handler>& list, int cause, int id) {
	auto it = std::find_if(list.begin(), list.end(), [&](const Handler& x) { return x.id == id; });
	if (it == list.end()) return -1;
	list.erase(it);
	return static_cast<int>(std::count_if(list.begin(), list.end(), [&](const Handler& x) { return x.cause == cause; }));
}

// --- syscalls ------------------------------------------------------------------------------

void Kernel::syscall(RcEe* c, uint32_t pc) {
	++stats_.syscalls;
	const int32_t v1 = static_cast<int32_t>(c->gpr[3].lo);
	const uint32_t n = v1 < 0 ? static_cast<uint8_t>(-static_cast<int64_t>(v1)) : static_cast<uint8_t>(v1);
	if (n >= 0x20 && n <= 0x3E) sys_thread(c, n);
	else if (n >= 0x40 && n <= 0x48) sys_sema(c, n);
	else if (n >= 0x10 && n <= 0x1F) sys_intr(c, n);
	else sys_misc(c, n, pc);
}

int32_t Kernel::refer_thread(RcEe*, int id, uint32_t ptr) {
	if (id < 0 || id >= kMaxThreads) return -1;
	if (id == 0) id = cur_;
	if (!valid_thread(id)) return 0;  // a deleted thread reads 0 [V Play! PS2OS.cpp:2290-2296]
	const ThreadInfo& t = threads_[static_cast<size_t>(id)].info;
	uint32_t st = 0, wt = 0;
	switch (t.state) {
	case ThreadState::Ready: st = id == cur_ ? kThsRun : kThsReady; break;
	case ThreadState::Waiting: st = kThsWait; wt = 2; break;
	case ThreadState::Sleeping: st = kThsWait; wt = 1; break;
	case ThreadState::Suspended: st = kThsSuspend; break;
	case ThreadState::SuspendedWaiting: st = kThsWait | kThsSuspend; wt = 2; break;
	case ThreadState::SuspendedSleeping: st = kThsWait | kThsSuspend; wt = 1; break;
	case ThreadState::Dormant: st = kThsDormant; break;
	case ThreadState::Free: break;
	}
	if (ptr) {
		wr32(ptr + kTpStatus, st);
		wr32(ptr + kTpEntry, t.entry);
		wr32(ptr + kTpStack, t.stack);
		wr32(ptr + kTpStackSize, t.stack_size);
		wr32(ptr + kTpGp, t.gp);
		wr32(ptr + kTpInitPrio, static_cast<uint32_t>(t.init_priority));
		wr32(ptr + kTpCurPrio, static_cast<uint32_t>(t.priority));
		wr32(ptr + kTpAttr, t.attr);
		wr32(ptr + kTpOption, t.option);
		wr32(ptr + kTpWaitType, wt);
		wr32(ptr + kTpWaitId, t.wait_sema >= 0 ? static_cast<uint32_t>(t.wait_sema) : 0);
		wr32(ptr + kTpWakeups, t.wakeup_count);
	}
	return static_cast<int32_t>(st);
}

void Kernel::sys_thread(RcEe* c, uint32_t n) {
	const int id_arg = static_cast<int32_t>(arg(c, 0));
	auto T = [&](int id) -> ThreadInfo& { return threads_[static_cast<size_t>(id)].info; };
	switch (n) {
	case sc::kCreateThread: {  // [V Play! PS2OS.cpp:1987-2019]
		const uint32_t p = arg(c, 0);
		const int prio = static_cast<int32_t>(rd32(p + kTpInitPrio));
		int id = -1;
		for (int i = 1; i < kMaxThreads; ++i)
			if (T(i).state == ThreadState::Free) { id = i; break; }
		if (id < 0 || prio < 0 || prio > kLowestPriority) { ret(c, -1); return; }
		Thread& t = threads_[static_cast<size_t>(id)];
		t = Thread{};
		t.info.state = ThreadState::Dormant;
		t.info.entry = rd32(p + kTpEntry);
		t.info.stack = rd32(p + kTpStack);
		t.info.stack_size = rd32(p + kTpStackSize);
		t.info.gp = rd32(p + kTpGp);
		t.info.attr = rd32(p + kTpAttr);
		t.info.option = rd32(p + kTpOption);
		t.info.init_priority = prio;
		reset_thread(id);
		ret(c, id);
		return;
	}
	case sc::kDeleteThread:  // dormant threads only, never the caller [V PS2OS.cpp:2021-2062]
		if (id_arg == cur_ || !valid_thread(id_arg) || T(id_arg).state != ThreadState::Dormant) { ret(c, -1); return; }
		threads_[static_cast<size_t>(id_arg)] = Thread{};
		ret(c, id_arg);
		return;
	case sc::kStartThread: {  // [V PS2OS.cpp:2064-2088]
		if (!valid_thread(id_arg) || T(id_arg).state != ThreadState::Dormant) { ret(c, -1); return; }
		Thread& t = threads_[static_cast<size_t>(id_arg)];
		t.info.state = ThreadState::Ready;
		t.ctx.pc = t.info.entry;
		t.ctx.gpr[4].lo = sx32(arg(c, 1));
		link(id_arg);
		ret(c, id_arg);
		preempt(c, false);
		return;
	}
	case sc::kExitThread:
		exit_current(c, false);
		return;
	case sc::kExitDeleteThread:
		exit_current(c, true);
		return;
	case sc::kTerminateThread:
	case sc::kITerminateThread: {  // [V PS2OS.cpp:2121-2169]
		if (id_arg == cur_ || !valid_thread(id_arg) || T(id_arg).state == ThreadState::Dormant) { ret(c, -1); return; }
		ThreadInfo& t = T(id_arg);
		if (t.state == ThreadState::Ready) unlink(id_arg);
		if (t.wait_sema >= 0) {
			auto& w = semas_[static_cast<size_t>(t.wait_sema)].waiters;
			w.erase(std::remove(w.begin(), w.end(), id_arg), w.end());
		}
		t.state = ThreadState::Dormant;
		reset_thread(id_arg);
		ret(c, id_arg);
		return;
	}
	case sc::kChangeThreadPriority:
	case sc::kIChangeThreadPriority: {  // [V PS2OS.cpp:2171-2201]; id 0 is the caller [T]
		const int id = id_arg == 0 ? cur_ : id_arg;
		const int prio = static_cast<int32_t>(arg(c, 1));
		if (!valid_thread(id) || prio < 0 || prio > kLowestPriority) { ret(c, -1); return; }
		ThreadInfo& t = T(id);
		const int prev = t.priority;
		t.priority = prio;
		if (t.state == ThreadState::Ready) {
			unlink(id);
			link(id);
		}
		ret(c, prev);
		preempt(c, n == sc::kIChangeThreadPriority);
		return;
	}
	case sc::kRotateThreadReadyQueue:
	case sc::kIRotateThreadReadyQueue: {  // [V PS2OS.cpp:2203-2228]: both variants reschedule
		const int prio = id_arg;
		auto it = std::find_if(ready_.begin(), ready_.end(), [&](int t) { return T(t).priority == prio; });
		if (it != ready_.end()) {
			const int t = *it;
			unlink(t);
			link(t);
		}
		ret(c, prio);
		preempt(c, false);
		return;
	}
	case sc::kReleaseWaitThread:
	case sc::kIReleaseWaitThread: {  // [V PS2OS.cpp:2230-2266]; a sema waiter gets -1 [I]
		if (!valid_thread(id_arg)) { ret(c, -1); return; }
		ThreadInfo& t = T(id_arg);
		if (t.state == ThreadState::Sleeping || t.state == ThreadState::SuspendedSleeping) {
			t.wakeup_count = 0;
			if (t.state == ThreadState::Sleeping) {
				t.state = ThreadState::Ready;
				link(id_arg);
			} else {
				t.state = ThreadState::Suspended;
			}
		} else if (t.wait_sema >= 0) {
			release_waiter(t.wait_sema, id_arg, -1);
		} else {
			ret(c, -1);
			return;
		}
		ret(c, id_arg);
		preempt(c, n == sc::kIReleaseWaitThread);
		return;
	}
	case sc::kGetThreadId:
		ret(c, cur_);
		return;
	case sc::kReferThreadStatus:
	case sc::kIReferThreadStatus:
		ret(c, refer_thread(c, id_arg, arg(c, 1)));
		return;
	case sc::kSleepThread: {  // [V PS2OS.cpp:2361-2378]
		if (cur_ <= 0) { ret(c, -1); return; }
		ret(c, cur_);
		ThreadInfo& t = T(cur_);
		if (t.wakeup_count > 0) { --t.wakeup_count; return; }
		if (in_handler_) { ++stats_.refused_in_handler; ret(c, -1); return; }
		block_current(c, ThreadState::Sleeping);
		return;
	}
	case sc::kWakeupThread:
	case sc::kIWakeupThread: {  // [V PS2OS.cpp:2380-2435]
		if (id_arg == 0 || id_arg == cur_ || !valid_thread(id_arg) || T(id_arg).state == ThreadState::Dormant) { ret(c, -1); return; }
		ThreadInfo& t = T(id_arg);
		ret(c, id_arg);
		if (t.state == ThreadState::Sleeping) {
			t.state = ThreadState::Ready;
			link(id_arg);
			preempt(c, n == sc::kIWakeupThread);
		} else if (t.state == ThreadState::SuspendedSleeping) {
			t.state = ThreadState::Suspended;
		} else {
			++t.wakeup_count;
		}
		return;
	}
	case sc::kCancelWakeupThread:
	case sc::kICancelWakeupThread: {  // [V PS2OS.cpp:2437-2455]; id 0 is the caller [T]
		const int id = id_arg == 0 ? cur_ : id_arg;
		if (!valid_thread(id)) { ret(c, -1); return; }
		ret(c, T(id).wakeup_count);
		T(id).wakeup_count = 0;
		return;
	}
	case sc::kSuspendThread:
	case sc::kISuspendThread: {  // [V PS2OS.cpp:2457-2511]
		if (id_arg == cur_ || !valid_thread(id_arg)) { ret(c, -1); return; }
		ThreadInfo& t = T(id_arg);
		switch (t.state) {
		case ThreadState::Ready: t.state = ThreadState::Suspended; unlink(id_arg); break;
		case ThreadState::Waiting: t.state = ThreadState::SuspendedWaiting; break;
		case ThreadState::Sleeping: t.state = ThreadState::SuspendedSleeping; break;
		default: ret(c, -1); return;
		}
		ret(c, id_arg);
		preempt(c, n == sc::kISuspendThread);
		return;
	}
	case sc::kResumeThread:
	case sc::kIResumeThread: {  // [V PS2OS.cpp:2513-2565]
		if (id_arg == cur_ || !valid_thread(id_arg)) { ret(c, -1); return; }
		ThreadInfo& t = T(id_arg);
		switch (t.state) {
		case ThreadState::Suspended: t.state = ThreadState::Ready; link(id_arg); break;
		case ThreadState::SuspendedWaiting: t.state = ThreadState::Waiting; break;
		case ThreadState::SuspendedSleeping: t.state = ThreadState::Sleeping; break;
		default: ret(c, -1); return;
		}
		ret(c, id_arg);
		preempt(c, n == sc::kIResumeThread);
		return;
	}
	case sc::kSetupThread: {  // [V PS2OS.cpp:2567-2643]; argv is left empty [I]
		const uint32_t stack = arg(c, 1), size = arg(c, 2), args = arg(c, 3);
		const uint32_t top = stack == 0xFFFFFFFFu ? cfg_.ram_size - 4096u : stack + size;
		int id = cur_;
		if (id <= 0) id = 1;
		else unlink(id);
		Thread& t = threads_[static_cast<size_t>(id)];
		t.info.state = ThreadState::Ready;
		t.info.stack = top - size;
		t.info.stack_size = size;
		t.info.gp = arg(c, 0);
		t.info.init_priority = t.info.priority = 0;
		link(id);
		cur_ = id;
		if (args) {
			wr32(args, 0);
			wr32(args + 4, 0);
		}
		ret(c, static_cast<int32_t>(top - kContextReserve));
		return;
	}
	case sc::kSetupHeap: {  // [V PS2OS.cpp:2645-2664]
		const uint32_t base = arg(c, 0), size = arg(c, 1);
		heap_end_ = size == 0xFFFFFFFFu ? (cur_ > 0 ? T(cur_).stack : 0) : base + size;
		ret(c, static_cast<int32_t>(heap_end_));
		return;
	}
	case sc::kEndOfHeap:
		ret(c, static_cast<int32_t>(heap_end_));
		return;
	default:
		sys_misc(c, n, c->pc - 4);
		return;
	}
}

void Kernel::sys_sema(RcEe* c, uint32_t n) {
	const int id = static_cast<int32_t>(arg(c, 0));
	const bool ok = id >= 0 && id < kMaxSemas && semas_[static_cast<size_t>(id >= 0 ? id : 0)].valid;
	SemaInfo* s = ok ? &semas_[static_cast<size_t>(id)] : nullptr;
	switch (n) {
	case sc::kCreateSema: {  // [V Play! PS2OS.cpp:2675-2698]
		const uint32_t p = arg(c, 0);
		for (int i = 0; i < kMaxSemas; ++i) {
			SemaInfo& x = semas_[static_cast<size_t>(i)];
			if (x.valid) continue;
			x = SemaInfo{};
			x.valid = true;
			x.init_count = x.count = static_cast<int32_t>(rd32(p + kSpInit));
			x.max_count = static_cast<int32_t>(rd32(p + kSpMax));
			x.attr = rd32(p + kSpAttr);
			x.option = rd32(p + kSpOption);
			ret(c, i);
			return;
		}
		ret(c, -1);
		return;
	}
	case sc::kDeleteSema: {  // waiters get -1 [V PS2OS.cpp:2700-2727]
		if (!s) { ret(c, -1); return; }
		ret(c, id);
		const std::vector<int> w = s->waiters;
		for (int t : w) release_waiter(id, t, -1);
		*s = SemaInfo{};
		if (!w.empty()) preempt(c, false);
		return;
	}
	case sc::kSignalSema:
	case sc::kISignalSema:  // [V PS2OS.cpp:2729-2771]; no max_count check, as Play! (its TODO)
		if (!s) { ret(c, -1); return; }
		ret(c, id);
		if (!s->waiters.empty()) {
			release_waiter(id, s->waiters.front(), id);
			preempt(c, n == sc::kISignalSema);
		} else {
			++s->count;
		}
		return;
	case sc::kWaitSema:  // [V PS2OS.cpp:2773-2809]
		if (!s) { ret(c, -1); return; }
		ret(c, id);
		if (s->count > 0) { --s->count; return; }
		if (in_handler_ || cur_ <= 0) { ++stats_.refused_in_handler; ret(c, -1); return; }
		s->waiters.push_back(cur_);
		threads_[static_cast<size_t>(cur_)].info.wait_sema = id;
		block_current(c, ThreadState::Waiting);
		return;
	case sc::kPollSema:
	case sc::kIPollSema:  // [V PS2OS.cpp:2811-2833]
		if (!s || s->count <= 0) { ret(c, -1); return; }
		--s->count;
		ret(c, id);
		return;
	case sc::kReferSemaStatus:
	case sc::kIReferSemaStatus: {  // [V PS2OS.cpp:2835-2855]
		if (!s) { ret(c, -1); return; }
		const uint32_t p = arg(c, 1);
		wr32(p + kSpCount, static_cast<uint32_t>(s->count));
		wr32(p + kSpMax, static_cast<uint32_t>(s->max_count));
		wr32(p + kSpInit, static_cast<uint32_t>(s->init_count));
		wr32(p + kSpWaiters, static_cast<uint32_t>(s->waiters.size()));
		wr32(p + kSpAttr, s->attr);
		wr32(p + kSpOption, s->option);
		ret(c, id);
		return;
	}
	default:
		sys_misc(c, n, c->pc - 4);
		return;
	}
}

int32_t Kernel::set_alarm(RcEe* c, uint32_t delay, uint32_t pc, uint32_t a) {
	size_t slot = alarms_.size();
	for (size_t i = 0; i < alarms_.size(); ++i)
		if (!alarms_[i].valid) { slot = i; break; }
	if (slot == alarms_.size()) return -1;
	Alarm& al = alarms_[slot];
	al.valid = true;
	al.due = false;
	++al.gen;
	al.delay = delay & 0xFFFFu;
	al.pc = pc;
	al.arg = a;
	al.gp = static_cast<uint32_t>(c->gpr[28].lo);
	// The delay counts HBLANKs on T3 [V Play! PS2OS.cpp:1289-1313, MODE_CLOCK_SELECT_EXTERNAL];
	// here: delay scanlines from now on rt_time's exact clock, rounded up [I].
	const rt::time::VideoTiming& vt = time_->timing();
	const uint64_t units = static_cast<uint64_t>(al.delay) * vt.scanline;
	const uint64_t cycles = (units + vt.units_per_cycle - 1) / vt.units_per_cycle;
	time_->schedule(time_->now() + cycles, kAlarmEventTag, (static_cast<uint64_t>(al.gen) << 8) | slot);
	intc_mask_ |= 1u << kLineTimer3;  // Play! enables the T3 line for alarms (:1305-1312)
	return static_cast<int32_t>(slot + 1);
}

int32_t Kernel::release_alarm(int id) {
	if (id < 1 || id > static_cast<int>(alarms_.size()) || !alarms_[static_cast<size_t>(id - 1)].valid) return -1;
	Alarm& a = alarms_[static_cast<size_t>(id - 1)];
	a.valid = a.due = false;
	return id;
}

void Kernel::sys_intr(RcEe* c, uint32_t n) {
	const uint32_t a0 = arg(c, 0);
	switch (n) {
	case sc::kAddIntcHandler:
		ret(c, add_handler(intc_handlers_, next_intc_id_, static_cast<int32_t>(a0), arg(c, 1), static_cast<int32_t>(arg(c, 2)),
		                   arg(c, 3), static_cast<uint32_t>(c->gpr[28].lo)));
		return;
	case sc::kRemoveIntcHandler:
		ret(c, remove_handler(intc_handlers_, static_cast<int32_t>(a0), static_cast<int32_t>(arg(c, 1))));
		return;
	case sc::kAddDmacHandler:
		ret(c, add_handler(dmac_handlers_, next_dmac_id_, static_cast<int32_t>(a0), arg(c, 1), static_cast<int32_t>(arg(c, 2)),
		                   arg(c, 3), static_cast<uint32_t>(c->gpr[28].lo)));
		return;
	case sc::kRemoveDmacHandler:
		ret(c, remove_handler(dmac_handlers_, static_cast<int32_t>(a0), static_cast<int32_t>(arg(c, 1))));
		return;
	case sc::kEnableIntc:
	case sc::kIEnableIntc:
	case sc::kDisableIntc:
	case sc::kIDisableIntc: {  // 1 when the mask bit changed [V Play! PS2OS.cpp:1871-1903]
		if (a0 >= static_cast<uint32_t>(kIntcLines)) { ret(c, 0); return; }
		const uint32_t bit = 1u << a0;
		const bool enable = n == sc::kEnableIntc || n == sc::kIEnableIntc;
		const bool changed = enable != ((intc_mask_ & bit) != 0);
		if (changed) intc_mask_ ^= bit;
		ret(c, changed ? 1 : 0);
		return;
	}
	case sc::kEnableDmac:
	case sc::kIEnableDmac:
	case sc::kDisableDmac:
	case sc::kIDisableDmac: {  // D_STAT's CIM toggles on a written 1 [V Play! PS2OS.cpp:1905-1936]
		if (!dmac_ || a0 > 15u) { ret(c, 0); return; }
		const uint32_t bit = 0x10000u << a0;
		const bool enable = n == sc::kEnableDmac || n == sc::kIEnableDmac;
		const bool changed = enable != ((rt_dmac_read32(dmac_, RT_DMAC_D_STAT) & bit) != 0);
		if (changed) rt_dmac_write32(dmac_, RT_DMAC_D_STAT, bit);
		ret(c, changed ? 1 : 0);
		return;
	}
	case sc::kSetAlarm:
	case sc::kISetAlarm:
		ret(c, set_alarm(c, a0, arg(c, 1), arg(c, 2)));
		return;
	case sc::kReleaseAlarm:
	case sc::kIReleaseAlarm:
		ret(c, release_alarm(static_cast<int32_t>(a0)));
		return;
	default:
		sys_misc(c, n, c->pc - 4);
		return;
	}
}

void Kernel::sys_misc(RcEe* c, uint32_t n, uint32_t pc) {
	switch (n) {
	case sc::kSetGsCrt: {  // modes 0 and 2 NTSC, 1 and 3 PAL [V R5900OpcodeImpl.cpp:955-1013]
		const bool interlaced = (arg(c, 0) & 1u) != 0;
		const uint32_t mode = arg(c, 1) & 0xFFu;
		const bool ffmd = (arg(c, 2) & 1u) != 0;
		if (mode <= 3u) {
			rt::time::VideoMode vm;
			vm.standard = (mode & 1u) ? rt::time::VideoStandard::Pal : rt::time::VideoStandard::Ntsc;
			vm.interlaced = interlaced;
			time_->set_video_mode(vm);
		}
		if (hooks_.gs_crt) hooks_.gs_crt(interlaced, mode, ffmd);
		return;
	}
	case sc::kExit:
		stopped_ = true;
		if (hooks_.exit) hooks_.exit(static_cast<int32_t>(arg(c, 0)));
		c->pc = kIdlePc | RC_PC_UNWIND;
		return;
	case sc::kFlushCache:
	case sc::kIFlushCache:
		if (hooks_.flush_cache) hooks_.flush_cache(arg(c, 0));
		return;
	case sc::kGsGetIMR:
		// IMR cannot be read back: a read of any GS privileged register but SIGLBLID returns CSR
		// [V pcsx2/GS.cpp:293-318], so the kernel returns the value of its last
		// GsPutIMR (reset 0x7F00) [I]. Play! reads its own register file (PS2OS.cpp:2887-2898).
		ret(c, static_cast<int32_t>(imr_shadow_));
		return;
	case sc::kGsPutIMR:  // [V Play! PS2OS.cpp:2900-2910]
		imr_shadow_ = arg(c, 0);
		if (gs_) gs_->write64(rt::gif::GsPrivRegs::kBase + rt::gif::GsPrivRegs::kImr, imr_shadow_);
		return;
	case sc::kSetVSyncFlag:  // [V Play! PS2OS.cpp:2912-2922]
		vsync_flag_ptr_ = arg(c, 0);
		vsync_csr_ptr_ = arg(c, 1);
		ret(c, 0);
		return;
	case sc::kGetMemorySize:
		ret(c, static_cast<int32_t>(cfg_.ram_size));
		return;
	default:
		++stats_.unknown_syscalls;
		if (hooks_.unknown_syscall) hooks_.unknown_syscall(n, pc);
		return;
	}
}

}  // namespace rt::kernel
