// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_kernel: the first EE kernel HLE subset of the native runtime.
//
// The kernel is a host-side object behind three entries of rc_abi.h: `syscall` (SYSCALL, number
// in $v1), `checkpoint` (events are delivered only there) and the EI/DI
// cases of `cop0_op`. It never runs guest code itself: interrupt handlers, DMAC handlers and alarm
// callbacks are guest code that the host runs through KernelHooks::call_guest, a nested
// host-to-guest entry that returns when the guest jumps to kHandlerReturnPc.
//
// Guest threads and the translator's execution model ("Blocking"):
//   - Generated code runs on the host stack. A thread switch never keeps native frames: the
//     kernel saves the running thread's registers from RcEe, loads the next thread's, and sets
//     c->pc = next_pc | RC_PC_UNWIND, so every native frame returns to the host's dispatcher
//     loop, which clears the bit and dispatches the new thread's PC from depth 0.
//   - A blocking syscall (WaitSema with count 0, SleepThread without a pending wakeup, ...) parks
//     the thread with its continuation (the syscall's pc + 4, always an entry)
//     and the value its $v0 will hold when it is released.
//   - When no thread is ready the kernel "runs" the idle thread: c->pc = kIdlePc | RC_PC_UNWIND.
//     The host loop calls Kernel::sentinel() for kIdlePc and kThreadExitPc (a thread's entry
//     function returned) instead of dispatching them; idle moves the clock to the next event.
//   - Interrupt handlers stay nested host calls: inside `checkpoint` the kernel saves the running
//     context, runs the handlers one by one through call_guest, restores the context, and only
//     then reschedules (the reschedule flag honoured at handler exit).
//
// Thread rule RT3: one guest thread owns the kernel; nothing here locks.
#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <vector>

#include "rc_abi.h"
#include "rt_dmac.h"
#include "rt_gif/gif.h"
#include "rt_mem.h"
#include "rt_time/time.h"

namespace rt::host {
struct SnapAccess;
}

namespace rt::kernel {

// Syscall numbers: the index into ARMSX2's name table R5900::bios[]
// [V pcsx2/R5900OpcodeImpl.cpp:90-139]; Play! uses the same numbers
// (Source/ee/PS2OS.cpp:3596-3660, m_sysCall[]) [V]. Negative numbers in $v1 are negated, and only
// the low 8 bits count [V R5900OpcodeImpl.cpp:921-924].
namespace sc {
enum : uint8_t {
	kSetGsCrt = 0x02, kExit = 0x04,
	kAddIntcHandler = 0x10, kRemoveIntcHandler = 0x11, kAddDmacHandler = 0x12, kRemoveDmacHandler = 0x13,
	kEnableIntc = 0x14, kDisableIntc = 0x15, kEnableDmac = 0x16, kDisableDmac = 0x17,
	kSetAlarm = 0x18, kReleaseAlarm = 0x19,
	kIEnableIntc = 0x1A, kIDisableIntc = 0x1B, kIEnableDmac = 0x1C, kIDisableDmac = 0x1D,
	kISetAlarm = 0x1E, kIReleaseAlarm = 0x1F,
	kCreateThread = 0x20, kDeleteThread = 0x21, kStartThread = 0x22, kExitThread = 0x23,
	kExitDeleteThread = 0x24, kTerminateThread = 0x25, kITerminateThread = 0x26,
	kChangeThreadPriority = 0x29, kIChangeThreadPriority = 0x2A,
	kRotateThreadReadyQueue = 0x2B, kIRotateThreadReadyQueue = 0x2C,
	kReleaseWaitThread = 0x2D, kIReleaseWaitThread = 0x2E, kGetThreadId = 0x2F,
	kReferThreadStatus = 0x30, kIReferThreadStatus = 0x31, kSleepThread = 0x32,
	kWakeupThread = 0x33, kIWakeupThread = 0x34, kCancelWakeupThread = 0x35,
	kICancelWakeupThread = 0x36, kSuspendThread = 0x37, kISuspendThread = 0x38,
	kResumeThread = 0x39, kIResumeThread = 0x3A,
	kSetupThread = 0x3C, kSetupHeap = 0x3D, kEndOfHeap = 0x3E,
	kCreateSema = 0x40, kDeleteSema = 0x41, kSignalSema = 0x42, kISignalSema = 0x43,
	kWaitSema = 0x44, kPollSema = 0x45, kIPollSema = 0x46, kReferSemaStatus = 0x47,
	kIReferSemaStatus = 0x48,
	kFlushCache = 0x64, kIFlushCache = 0x68,
	kGsGetIMR = 0x70, kGsPutIMR = 0x71, kSetVSyncFlag = 0x73, kGetMemorySize = 0x7F,
};
}  // namespace sc

// Sentinel PCs in the BIOS window: never translated code and never mapped (the product reads no
// BIOS), so a dispatch there can only mean the kernel's own continuation.
inline constexpr uint32_t kIdlePc = 0x1FC00200u;           // the idle thread
inline constexpr uint32_t kHandlerReturnPc = 0x1FC00300u;  // $ra of a handler or alarm callback
inline constexpr uint32_t kThreadExitPc = 0x1FC00400u;     // $ra of a thread's entry function
bool is_sentinel(uint32_t pc);

// INTC registers [V pcsx2/Hw.h:304-305]: STAT is cleared by writing 1s, MASK is
// toggled by writing 1s, 16 bits [V HwWrite.cpp:136-144].
inline constexpr uint32_t kIntcStat = 0x1000F000u;
inline constexpr uint32_t kIntcMask = 0x1000F010u;
inline constexpr int kIntcLines = 15;  // GS ... VU0WD [V Dmac.h:204-220]

// COP0 Status bits the kernel keeps (EE User's Manual; [V R5900.cpp:363-368, COP0.cpp:666-686]).
inline constexpr uint32_t kStatusIE = 1u << 0, kStatusEXL = 1u << 1, kStatusERL = 1u << 2,
                          kStatusIM2 = 1u << 10, kStatusIM3 = 1u << 11, kStatusEIE = 1u << 16;

// Thread status bits of ReferThreadStatus [V Play! Source/ee/PS2OS.h:320-324].
inline constexpr uint32_t kThsRun = 0x01, kThsReady = 0x02, kThsWait = 0x04, kThsSuspend = 0x08,
                          kThsDormant = 0x10;

inline constexpr int kMaxThreads = 256;     // ids 1..255 [V Play! PS2OS.h:298]
inline constexpr int kMaxSemas = 256;       // ids 0..255, the first id is 0 [V Play! PS2OS.cpp:52-57]
inline constexpr int kMaxHandlers = 128;    // per INTC and DMAC list [V Play! PS2OS.h:300-301]
inline constexpr int kMaxAlarms = 64;       // [T] (Play! keeps 4, PS2OS.h:303)
inline constexpr int kLowestPriority = 127; // 0 is the highest

// rt_time user-event tag the kernel owns (alarms); other tags go to KernelHooks::user_event.
inline constexpr uint8_t kAlarmEventTag = 0xA1;

// A guest thread's saved registers (what the EE kernel's thread context holds [T]: GPRs, HI/LO
// of both pipes, SA, the FPU registers, FCR31 and ACC; VU0 is not part of it).
struct Context {
	rc_u128 gpr[32]{};
	rc_u128 hi{}, lo{};
	uint32_t sa = 0;
	uint32_t fpr[32]{};
	uint32_t fcr31 = 0;
	uint32_t facc = 0;
	uint32_t pc = 0;
};

enum class ThreadState : uint8_t {
	Free,              // no thread with this id
	Dormant,           // created or exited, not started (THS_DORMANT)
	Ready,             // in the ready queue; the current thread is Ready too (THS_RUN)
	Waiting,           // WaitSema
	Sleeping,          // SleepThread
	Suspended,
	SuspendedWaiting,
	SuspendedSleeping,
};

struct ThreadInfo {
	ThreadState state = ThreadState::Free;
	uint32_t entry = 0, stack = 0, stack_size = 0, gp = 0, attr = 0, option = 0;
	int init_priority = 0, priority = 0;
	uint32_t wakeup_count = 0;
	int wait_sema = -1;
};

struct SemaInfo {
	bool valid = false;
	int32_t count = 0, max_count = 0, init_count = 0;
	uint32_t attr = 0, option = 0;
	std::vector<int> waiters;  // FIFO
};

struct KernelConfig {
	uint32_t ram_size = RT_MEM_RAM_SIZE;
	// The interrupt handlers' stack (the kernel's own RAM below the game, [I]).
	uint32_t handler_stack_top = 0x00080000u;
	// Passes of the delivery loop per checkpoint: a handler that raises its own line again (a
	// DMAC end handler that kicks the next chain, which the instant DMAC finishes at once) is
	// served again in the same checkpoint, as the console takes the interrupt again after ERET
	// [I]; the bound stops a handler storm.
	unsigned max_passes = 64;
};

struct KernelHooks {
	// Required for handlers: run guest code from c->pc until c->pc == kHandlerReturnPc (a nested
	// host-to-guest entry: a second nesting level of the native stack). The kernel
	// has set $a0-$a2, $gp, $sp and $ra = kHandlerReturnPc and restores every register after.
	std::function<void(RcEe*)> call_guest;
	std::function<void(uint32_t mode)> flush_cache;                       // FlushCache, iFlushCache
	std::function<void(bool interlaced, uint32_t mode, bool ffmd)> gs_crt; // SetGsCrt (the limb)
	std::function<void(const rt::time::Event&)> user_event;               // other rt_time user events
	std::function<void(uint32_t number, uint32_t pc)> unknown_syscall;
	std::function<void(int32_t code)> exit;                               // Exit (syscall 4)
	// Optional: true when a dispatch can resume at pc (the module's entry table, RcModule.entries).
	// A switch after handlers at a checkpoint whose continuation is no entry (the target of a JR
	// through a jump table) waits for the next checkpoint or syscall that has
	// one, instead of unwinding into the miss trap. Unset: every continuation is resumable.
	std::function<bool(uint32_t pc)> resumable;
};

struct KernelStats {
	uint64_t syscalls = 0, unknown_syscalls = 0, switches = 0, intc_dispatches = 0,
	         dmac_dispatches = 0, handler_calls = 0, alarms_fired = 0, idle_steps = 0,
	         refused_in_handler = 0, deferred_switches = 0;
};

class Kernel {
public:
	Kernel(RtMem* mem, rt::time::TimeModel* time, RtDmac* dmac = nullptr, rt::gif::GsPrivRegs* gs = nullptr,
	       KernelConfig cfg = {});
private:
	// The in-process machine snapshot (rt::host::Host::save_state) copies and assigns it;
	// nothing else may.
	friend struct rt::host::SnapAccess;
	Kernel(const Kernel&) = default;
	Kernel& operator=(const Kernel&) = default;

public:

	void set_hooks(KernelHooks h) { hooks_ = std::move(h); }
	// Registers INTC_STAT and INTC_MASK with mem. Returns 0, or -1 if the range is taken.
	int attach_intc();

	// --- the rc_abi.h entries -------------------------------------------------------------
	void syscall(RcEe* c, uint32_t pc);  // c->pc = pc + 4 on entry
	void checkpoint(RcEe* c);            // c->pc = the continuation on entry
	// EI and DI (the cop0_op instruction words 0x42000038, 0x42000039). Both take effect when
	// Status.EDI, EXL or ERL is set or KSU is 0 (kernel mode) [V COP0.cpp:666-686]; games run in
	// kernel mode, so the kernel keeps KSU 0 and the check always passes [T]. Returns true when
	// insn was EI or DI. After EI a pending interrupt is delivered at the next checkpoint; the
	// host makes that checkpoint call it (deliverable() caps the budget, as ARMSX2 schedules an
	// event test 4 cycles later, COP0.cpp:682-683).
	bool cop0_op(RcEe* c, uint32_t insn);
	void ei() { status_ |= kStatusEIE; }
	void di() { status_ &= ~kStatusEIE; }
	uint32_t status() const { return status_; }
	// A line is up and the CPU would take it now [V R5900.cpp:363-368].
	bool deliverable() const;

	// The host's dispatcher loop calls this when (c->pc & ~RC_PC_UNWIND) is kIdlePc or
	// kThreadExitPc. Returns false when nothing can run any more (Exit, or idle with no thread
	// ready and no event ever due).
	bool sentinel(RcEe* c);

	// Boot: make thread 1 (priority 0) the running thread at `entry`, as SetupThread does for
	// crt0 [V Play! PS2OS.cpp:2567-2643]. Returns the thread id.
	int boot(RcEe* c, uint32_t entry, uint32_t sp, uint32_t gp);

	// --- interrupt sources ----------------------------------------------------------------
	void raise_intc(int line);
	// From the host's RtDmacHooks.channel_end (rt_dmac reports it synchronously inside the
	// register write that finished the transfer). Delivery waits for the next checkpoint; the
	// DMAC line itself is read from D_STAT (CIS & CIM) there.
	void on_dmac_channel_end(int ch);
	uint32_t intc_stat() const { return intc_stat_; }
	uint32_t intc_mask() const { return intc_mask_; }
	uint32_t intc_read32(uint32_t paddr) const;
	void intc_write32(uint32_t paddr, uint32_t value);

	// --- introspection ---------------------------------------------------------------------
	int current_thread() const { return cur_; }  // 0 = idle
	const ThreadInfo& thread(int id) const;
	const SemaInfo& sema(int id) const;
	// The saved PC and $ra of a thread that is not running (the state dump: where it waits);
	// 0 for a free id. The running thread's live registers are the caller's RcEe.
	uint32_t thread_pc(int id) const;
	uint32_t thread_ra(int id) const;
	// Armed alarms and installed handlers (the state dump).
	int alarms_armed() const;
	size_t intc_handlers() const { return intc_handlers_.size(); }
	size_t dmac_handlers() const { return dmac_handlers_.size(); }
	std::vector<int> ready_queue() const { return std::vector<int>(ready_.begin(), ready_.end()); }
	bool in_handler() const { return in_handler_; }
	bool stopped() const { return stopped_; }
	const KernelStats& stats() const { return stats_; }
	uint64_t dmac_ends() const { return dmac_ends_; }

private:
	struct Thread {
		ThreadInfo info;
		Context ctx;
	};
	struct Handler {
		int id;
		int cause;  // INTC line or DMAC channel
		uint32_t pc, arg, gp;
	};
	struct Alarm {
		bool valid = false;
		bool due = false;
		uint32_t gen = 0;
		uint32_t delay = 0, pc = 0, arg = 0, gp = 0;
	};

	// registers and memory
	static uint32_t arg(const RcEe* c, int i) { return static_cast<uint32_t>(c->gpr[4 + i].lo); }
	static void ret(RcEe* c, int64_t v) { c->gpr[2].lo = static_cast<uint64_t>(v); }
	uint32_t rd32(uint32_t va) const;
	void wr32(uint32_t va, uint32_t v);
	static void save(const RcEe* c, Context& x);
	static void load(RcEe* c, const Context& x);

	// scheduler
	bool valid_thread(int id) const;
	void link(int id);
	void unlink(int id);
	void reset_thread(int id);
	void switch_to(RcEe* c, int next);
	void reschedule(RcEe* c);    // the head of the ready queue runs (a blocking path: always)
	void preempt(RcEe* c, bool interrupt_variant);  // Play!'s ThreadShakeAndBake rules
	bool can_switch() const;
	void block_current(RcEe* c, ThreadState st);
	void exit_current(RcEe* c, bool del);
	void set_saved_v0(int id, int64_t v);
	void release_waiter(int sema, int id, int64_t v0);

	// interrupts
	void pump();
	bool intc_pending() const { return (intc_stat_ & intc_mask_) != 0; }
	bool dmac_pending() const;
	bool can_interrupt() const;
	void deliver(RcEe* c, bool idle);
	void run_intc(RcEe* c);
	void run_dmac(RcEe* c);
	void run_alarms(RcEe* c);
	int32_t call_handler(RcEe* c, uint32_t pc, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t gp);
	int add_handler(std::vector<Handler>& list, int& next_id, int cause, uint32_t pc, int32_t next,
	                uint32_t a, uint32_t gp);
	int remove_handler(std::vector<Handler>& list, int cause, int id);

	// syscalls by group
	void sys_thread(RcEe* c, uint32_t n);
	void sys_sema(RcEe* c, uint32_t n);
	void sys_intr(RcEe* c, uint32_t n);
	void sys_misc(RcEe* c, uint32_t n, uint32_t pc);
	int32_t refer_thread(RcEe* c, int id, uint32_t ptr);
	int32_t set_alarm(RcEe* c, uint32_t delay, uint32_t pc, uint32_t a);
	int32_t release_alarm(int id);

	RtMem* mem_;
	rt::time::TimeModel* time_;
	RtDmac* dmac_;
	rt::gif::GsPrivRegs* gs_;
	KernelConfig cfg_;
	KernelHooks hooks_;
	KernelStats stats_;

	std::vector<Thread> threads_;  // index = id; 0 unused
	std::deque<int> ready_;        // priority order, FIFO inside a priority
	int cur_ = 0;
	std::vector<SemaInfo> semas_;
	std::vector<Handler> intc_handlers_, dmac_handlers_;  // dispatch order
	int next_intc_id_ = 1, next_dmac_id_ = 1;
	std::vector<Alarm> alarms_;
	uint32_t intc_stat_ = 0, intc_mask_ = 0;
	uint32_t status_ = kStatusIE | kStatusIM2 | kStatusIM3 | kStatusEIE;
	bool in_handler_ = false;
	bool resched_pending_ = false;
	bool stopped_ = false;
	uint32_t vsync_flag_ptr_ = 0, vsync_csr_ptr_ = 0;
	uint32_t heap_end_ = 0;
	uint32_t imr_shadow_ = rt::gif::GsPrivRegs::kImrReset & 0x7F00u;
	uint64_t dmac_ends_ = 0;
};

}  // namespace rt::kernel
