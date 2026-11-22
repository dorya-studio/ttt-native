// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_kernel tests: synthetic only. No guest code exists here: "guest code" is a map from
// guest PCs to C++ blocks. A block does what a translated basic block would (register writes,
// MMIO through rt_mem) and ends with a transfer (it sets c.pc) or a SYSCALL (M::sys, which calls
// the kernel exactly as generated code calls RcHostApi.syscall: c.pc = pc + 4 on entry, and an
// unwinding PC afterwards means "return to the dispatcher"). The host loop M::step mirrors the
// dispatcher loop of a real host: sentinel PCs go to Kernel::sentinel, every block costs
// block_cycles, and the transfer that ends a block is a checkpoint (the budget is always spent).
// Handlers run through KernelHooks::call_guest in M::run_nested until c.pc == kHandlerReturnPc.

#include "rt_kernel/kernel.h"
#include "rt_test.h"

#include <algorithm>
#include <map>
#include <string>

using namespace rt::kernel;
namespace rtt = rt::time;

namespace {

struct M;
using Block = std::function<void(M&, uint32_t pc)>;

constexpr uint32_t kMain = 0x00100000u;
constexpr uint32_t kParam = 0x00010000u;  // scratch for ThreadParam / SemaParam
constexpr uint32_t kStatus = 0x00010100u; // scratch for ReferThreadStatus / ReferSemaStatus

struct M {
	RtMem* mem = rt_mem_create();
	RtDmac* dmac = rt_dmac_create(mem);
	rtt::TimeModel time;
	rt::gif::GsPrivRegs gs;
	Kernel k{mem, &time, dmac, &gs};
	RcEe c{};
	std::map<uint32_t, Block> code;
	std::vector<std::string> log;
	std::vector<uint64_t> sink;  // lo words of the quadwords the DMA devices accepted
	std::vector<int> sink_ch;
	uint64_t block_cycles = 2000;
	bool missing = false;
	bool in_block = false;

	static uint32_t accept(void* u, int ch, const uint8_t* data, uint32_t qwc, uint32_t flags) {
		auto* m = static_cast<M*>(u);
		for (uint32_t i = 0; i < qwc; ++i) {
			if (flags & RT_DMAC_XFER_TAG) continue;
			uint64_t lo;
			std::memcpy(&lo, data + 16 * i, 8);
			m->sink.push_back(lo);
			m->sink_ch.push_back(ch);
		}
		return qwc;
	}
	static void channel_end(void* u, int ch) { static_cast<M*>(u)->k.on_dmac_channel_end(ch); }

	M() {
		RT_CHECK(rt_dmac_attach(dmac) == 0);
		RT_CHECK(k.attach_intc() == 0);
		const RtDmacDevice dev = {&M::accept, nullptr, this};
		rt_dmac_set_device(dmac, RT_DMAC_VIF1, &dev);
		rt_dmac_set_device(dmac, RT_DMAC_GIF, &dev);
		const RtDmacHooks hooks = {nullptr, &M::channel_end, this};
		rt_dmac_set_hooks(dmac, &hooks);
		w32(RT_DMAC_D_CTRL, RT_DMAC_CTRL_DMAE);
		KernelHooks h;
		h.call_guest = [this](RcEe*) { run_nested(); };
		k.set_hooks(std::move(h));
	}
	~M() {
		rt_dmac_destroy(dmac);
		rt_mem_destroy(mem);
	}
	M(const M&) = delete;
	M& operator=(const M&) = delete;

	void w32(uint32_t a, uint32_t v) { rt_mem_write(mem, a, 4, v); }
	uint32_t r32(uint32_t a) { return static_cast<uint32_t>(rt_mem_read(mem, a, 4)); }
	void qw(uint32_t a, uint64_t lo, uint64_t hi = 0) {
		const uint64_t v[2] = {lo, hi};
		rt_mem_write128(mem, a, v);
	}

	// SYSCALL at pc, as generated code issues it.
	int32_t sys(uint32_t pc, uint32_t num, uint32_t a0 = 0, uint32_t a1 = 0, uint32_t a2 = 0, uint32_t a3 = 0) {
		c.gpr[3].lo = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(num)));
		const uint32_t a[4] = {a0, a1, a2, a3};
		for (int i = 0; i < 4; ++i) c.gpr[4 + i].lo = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(a[i])));
		const uint32_t before = c.pc;
		c.pc = pc + 4;
		k.syscall(&c, pc);
		// Outside a block (test setup acting as the running thread) the thread stays where it was
		// unless the kernel switched it away.
		if (!in_block && !(c.pc & RC_PC_UNWIND)) c.pc = before;
		return static_cast<int32_t>(c.gpr[2].lo);
	}
	// jr $ra with $v0 = v (the end of a handler or of a thread's entry function).
	void ret(int32_t v) {
		c.gpr[2].lo = static_cast<uint64_t>(static_cast<int64_t>(v));
		c.pc = static_cast<uint32_t>(c.gpr[31].lo);
	}
	void at(uint32_t pc, Block b) { code[pc] = std::move(b); }
	void say(std::string s) { log.push_back(std::move(s)); }

	bool step() {
		const uint32_t pc = c.pc & ~RC_PC_UNWIND;
		c.pc = pc;
		if (is_sentinel(pc)) return k.sentinel(&c);
		auto it = code.find(pc);
		if (it == code.end()) {
			std::fprintf(stderr, "no block at 0x%08x\n", pc);
			missing = true;
			return false;
		}
		time.charge_units(block_cycles * 8);
		in_block = true;
		it->second(*this, pc);
		in_block = false;
		if (!(c.pc & RC_PC_UNWIND)) k.checkpoint(&c);
		return true;
	}
	// Runs until pred() holds (true) or max steps pass (false).
	template <class P>
	bool until(P pred, int max = 200000) {
		for (int i = 0; i < max; ++i) {
			if (pred()) return true;
			if (!step()) return pred();
		}
		return pred();
	}
	void run_nested() {
		const bool outer = in_block;
		in_block = true;
		for (int guard = 0; (c.pc & ~RC_PC_UNWIND) != kHandlerReturnPc && guard < 10000; ++guard) {
			const uint32_t pc = c.pc & ~RC_PC_UNWIND;
			auto it = code.find(pc);
			if (it == code.end()) {
				std::fprintf(stderr, "no handler block at 0x%08x\n", pc);
				missing = true;
				return;
			}
			it->second(*this, pc);
		}
		in_block = outer;
	}

	void boot() { k.boot(&c, kMain, 0x01F00000u, 0x00180000u); }
	// CreateThread with a ThreadParam in guest memory.
	int32_t create(uint32_t pc, uint32_t entry, int prio, uint32_t gp = 0x00180000u) {
		const uint32_t stack = 0x01000000u + (entry >> 4);
		w32(kParam + 4, entry);
		w32(kParam + 8, stack);
		w32(kParam + 12, 0x4000);
		w32(kParam + 16, gp);
		w32(kParam + 20, static_cast<uint32_t>(prio));
		return sys(pc, sc::kCreateThread, kParam);
	}
	int32_t create_sema(uint32_t pc, int init, int max) {
		w32(kParam + 4, static_cast<uint32_t>(max));
		w32(kParam + 8, static_cast<uint32_t>(init));
		return sys(pc, sc::kCreateSema, kParam);
	}
	std::string joined() const {
		std::string s;
		for (const auto& x : log) s += (s.empty() ? "" : ",") + x;
		return s;
	}
};

#define RT_CHECK_LOG(m, want)                                                         \
	do {                                                                              \
		const std::string rt_got_ = (m).joined();                                     \
		if (rt_got_ != (want)) {                                                      \
			rt_test::fail(__FILE__, __LINE__, ("log: " + rt_got_ + " | want: " + (want)).c_str()); \
		}                                                                             \
	} while (0)

}  // namespace

// Lower numbers run first; a started thread of higher priority preempts the caller at once, a
// lower one waits; a thread whose entry returns exits (kThreadExitPc).
RT_TEST(priority_scheduling) {
	M m;
	m.boot();
	RT_CHECK_EQ(m.sys(0x1000, sc::kChangeThreadPriority, 0, 10), 0);  // previous priority
	const int a = m.create(0x1000, 0x200000, 20);
	const int b = m.create(0x1000, 0x300000, 5);
	RT_CHECK_EQ(a, 2);
	RT_CHECK_EQ(b, 3);
	m.at(kMain, [&](M& x, uint32_t pc) { x.say("M0"); x.sys(pc, sc::kStartThread, static_cast<uint32_t>(a), 0x11); });
	m.at(kMain + 4, [&](M& x, uint32_t pc) {
		x.say("M1");
		x.sys(pc, sc::kStartThread, static_cast<uint32_t>(b), 0x55);
		RT_CHECK((x.c.pc & RC_PC_UNWIND) != 0);  // preempted: unwind to the dispatcher
		RT_CHECK_EQ(x.c.pc & ~RC_PC_UNWIND, 0x300000u);
	});
	m.at(0x300000, [&](M& x, uint32_t) {
		x.say("B0");
		RT_CHECK_EQ(x.c.gpr[4].lo, 0x55u);
		x.ret(0);  // the entry returns
	});
	m.at(kMain + 8, [&](M& x, uint32_t pc) { x.say("M2"); x.sys(pc, sc::kSleepThread); });
	m.at(0x200000, [&](M& x, uint32_t pc) {
		x.say("A0");
		RT_CHECK_EQ(x.c.gpr[4].lo, 0x11u);
		x.sys(pc, sc::kExitDeleteThread);
	});
	RT_CHECK(m.until([&] { return m.log.size() == 5; }));
	RT_CHECK_LOG(m, "M0,M1,B0,M2,A0");
	RT_CHECK(m.k.thread(b).state == ThreadState::Dormant);
	RT_CHECK(m.k.thread(a).state == ThreadState::Free);
	RT_CHECK(m.k.thread(1).state == ThreadState::Sleeping);
	RT_CHECK_EQ(m.k.current_thread(), 0);  // idle
	RT_CHECK(!m.missing);
}

// RotateThreadReadyQueue cycles equal priorities; iRotateThreadReadyQueue from a VBLANK handler
// time-slices threads that never call the kernel.
RT_TEST(round_robin_rotation) {
	M m;
	m.boot();
	const uint32_t base[3] = {0x200000, 0x300000, 0x400000};
	int ids[3];
	for (int i = 0; i < 3; ++i) {
		ids[i] = m.create(0x1000, base[i], 30);
		const std::string name(1, static_cast<char>('A' + i));
		m.at(base[i], [name](M& x, uint32_t pc) { x.say(name); x.sys(pc, sc::kRotateThreadReadyQueue, 30); });
		m.at(base[i] + 4, [b = base[i]](M& x, uint32_t) { x.c.pc = b; });
	}
	m.at(kMain, [&](M& x, uint32_t pc) {
		for (int id : ids) x.sys(pc, sc::kStartThread, static_cast<uint32_t>(id));
		x.sys(pc, sc::kSleepThread);
	});
	RT_CHECK(m.until([&] { return m.log.size() == 9; }));
	RT_CHECK_LOG(m, "A,B,C,A,B,C,A,B,C");

	// Time slicing.
	M t;
	t.boot();
	std::string cur;
	std::vector<std::string> turns;
	for (int i = 0; i < 3; ++i) {
		ids[i] = t.create(0x1000, base[i], 30);
		const std::string name(1, static_cast<char>('A' + i));
		t.at(base[i], [name, &cur, &turns](M& x, uint32_t pc) {
			if (cur != name) turns.push_back(name);
			cur = name;
			x.c.pc = pc;  // spin: a backward branch onto itself
		});
	}
	constexpr uint32_t kH = 0x500000;
	t.at(kH, [](M& x, uint32_t pc) {
		x.sys(pc, sc::kIRotateThreadReadyQueue, 30);
		x.ret(0);
	});
	t.at(kMain, [&](M& x, uint32_t pc) {
		x.sys(pc, sc::kAddIntcHandler, rtt::kIntcVblankStart, kH, 0, 0);
		x.sys(pc, sc::kEnableIntc, rtt::kIntcVblankStart);
		for (int id : ids) x.sys(pc, sc::kStartThread, static_cast<uint32_t>(id));
		x.sys(pc, sc::kSleepThread);
	});
	RT_CHECK(t.until([&] { return turns.size() == 8; }));
	RT_CHECK_EQ(t.time.vblank_count(), 7u);  // one turn per field
	std::string s;
	for (auto& x : turns) s += x;
	RT_CHECK(s == "ABCABCAB");
	if (s != "ABCABCAB") std::fprintf(stderr, "turns: %s\n", s.c_str());
	RT_CHECK(!m.missing && !t.missing);
}

// Blocking waits in FIFO order, the released waiter's $v0, PollSema, ReferSemaStatus, and
// DeleteSema releasing waiters with -1.
RT_TEST(semaphores) {
	M m;
	m.boot();
	m.sys(0x1000, sc::kChangeThreadPriority, 0, 20);
	const int s = m.create_sema(0x1000, 0, 2);
	RT_CHECK_EQ(s, 0);  // the first id is 0
	const int w1 = m.create(0x1000, 0x200000, 10);
	const int w2 = m.create(0x1000, 0x300000, 10);
	for (auto [base, name] : {std::pair<uint32_t, const char*>{0x200000, "W1"}, {0x300000, "W2"}}) {
		const std::string n = name;
		m.at(base, [n, s](M& x, uint32_t pc) {
			x.say(n + " wait");
			x.sys(pc, sc::kWaitSema, static_cast<uint32_t>(s));
			RT_CHECK((x.c.pc & RC_PC_UNWIND) != 0);  // parked
		});
		m.at(base + 4, [n](M& x, uint32_t pc) {
			x.say(n + " got " + std::to_string(static_cast<int32_t>(x.c.gpr[2].lo)));
			x.sys(pc, sc::kExitThread);
		});
	}
	m.at(kMain, [&](M& x, uint32_t pc) { x.sys(pc, sc::kStartThread, static_cast<uint32_t>(w1)); });
	m.at(kMain + 4, [&](M& x, uint32_t pc) { x.sys(pc, sc::kStartThread, static_cast<uint32_t>(w2)); });
	m.at(kMain + 8, [&](M& x, uint32_t pc) {
		RT_CHECK_EQ(x.sys(pc - 4, sc::kReferSemaStatus, static_cast<uint32_t>(s), kStatus), s);
		RT_CHECK_EQ(x.r32(kStatus + 0), 0u);   // count
		RT_CHECK_EQ(x.r32(kStatus + 4), 2u);   // max
		RT_CHECK_EQ(x.r32(kStatus + 12), 2u);  // waiting threads
		RT_CHECK_EQ(x.sys(pc - 4, sc::kPollSema, static_cast<uint32_t>(s)), -1);
		x.say("M signal");
		x.sys(pc, sc::kSignalSema, static_cast<uint32_t>(s));  // W1 preempts
	});
	m.at(kMain + 12, [&](M& x, uint32_t pc) {
		x.say("M delete");
		x.sys(pc, sc::kDeleteSema, static_cast<uint32_t>(s));  // W2 released with -1
	});
	m.at(kMain + 16, [&](M& x, uint32_t pc) {
		RT_CHECK_EQ(x.sys(pc - 4, sc::kWaitSema, static_cast<uint32_t>(s)), -1);  // deleted
		const int s2 = x.create_sema(pc - 4, 1, 4);
		RT_CHECK_EQ(s2, 0);  // the freed id is used again
		RT_CHECK_EQ(x.sys(pc - 4, sc::kPollSema, static_cast<uint32_t>(s2)), s2);
		RT_CHECK_EQ(x.sys(pc - 4, sc::kIPollSema, static_cast<uint32_t>(s2)), -1);
		x.sys(pc - 4, sc::kSignalSema, static_cast<uint32_t>(s2));
		x.sys(pc - 4, sc::kISignalSema, static_cast<uint32_t>(s2));
		RT_CHECK_EQ(x.sys(pc - 4, sc::kWaitSema, static_cast<uint32_t>(s2)), s2);  // count 2 -> 1
		RT_CHECK_EQ(x.c.pc, pc);  // did not block: continues at pc - 4 + 4
		x.sys(pc - 4, sc::kReferSemaStatus, static_cast<uint32_t>(s2), kStatus);
		RT_CHECK_EQ(x.r32(kStatus), 1u);
		x.say("M done");
		x.sys(pc, sc::kSleepThread);
	});
	RT_CHECK(m.until([&] { return m.log.size() == 7; }));
	RT_CHECK_LOG(m, "W1 wait,W2 wait,M signal,W1 got 0,M delete,W2 got -1,M done");
	RT_CHECK(!m.missing);
}

// A VBLANK-start handler signals a semaphore with iSignalSema; the waiter runs right after the
// handler exits (the reschedule at handler exit), once per field; the idle thread advances time.
RT_TEST(sema_signal_from_interrupt) {
	M m;
	m.boot();
	const int s = m.create_sema(0x1000, 0, 1);
	constexpr uint32_t kH = 0x500000;
	std::vector<uint64_t> handler_vblank, wake_vblank;
	m.at(kH, [&](M& x, uint32_t pc) {
		handler_vblank.push_back(x.time.vblank_count());
		RT_CHECK(x.k.in_handler());
		RT_CHECK_EQ(x.c.gpr[4].lo, static_cast<uint64_t>(rtt::kIntcVblankStart));
		RT_CHECK_EQ(x.c.gpr[5].lo, 0x77u);
		RT_CHECK_EQ(x.sys(pc, sc::kWaitSema, static_cast<uint32_t>(s)), -1);  // no blocking here
		x.sys(pc, sc::kISignalSema, static_cast<uint32_t>(s));
		RT_CHECK_EQ(x.c.pc, pc + 4);  // i-variant: no switch inside the handler
		x.ret(0);
	});
	m.at(kMain, [&](M& x, uint32_t pc) {
		x.sys(pc, sc::kAddIntcHandler, rtt::kIntcVblankStart, kH, 0xFFFFFFFFu, 0x77);
		RT_CHECK_EQ(x.sys(pc, sc::kEnableIntc, rtt::kIntcVblankStart), 1);
		x.sys(pc, sc::kWaitSema, static_cast<uint32_t>(s));
	});
	m.at(kMain + 4, [&](M& x, uint32_t pc) {
		wake_vblank.push_back(x.time.vblank_count());
		x.sys(pc - 4, sc::kWaitSema, static_cast<uint32_t>(s));
	});
	RT_CHECK(m.until([&] { return wake_vblank.size() == 3; }));
	RT_CHECK(handler_vblank == (std::vector<uint64_t>{1, 2, 3}));
	RT_CHECK(wake_vblank == (std::vector<uint64_t>{1, 2, 3}));
	RT_CHECK(m.k.stats().refused_in_handler >= 1);
	RT_CHECK(m.k.stats().idle_steps >= 3);
	RT_CHECK(!m.missing);
}

// SleepThread consumes pending wakeups; WakeupThread on a ready thread counts; CancelWakeupThread
// returns the count; ReferThreadStatus reports the states.
RT_TEST(sleep_wakeup_counts) {
	M m;
	m.boot();
	m.sys(0x1000, sc::kChangeThreadPriority, 0, 10);
	const int t = m.create(0x1000, 0x200000, 30);  // lower priority: ready, does not run yet
	RT_CHECK_EQ(m.sys(0x1000, sc::kWakeupThread, static_cast<uint32_t>(t)), -1);  // dormant
	RT_CHECK_EQ(m.sys(0x1000, sc::kWakeupThread, 1), -1);                         // self
	RT_CHECK_EQ(m.sys(0x1000, sc::kWakeupThread, 0), -1);
	m.sys(0x1000, sc::kStartThread, static_cast<uint32_t>(t));
	for (int i = 0; i < 3; ++i) RT_CHECK_EQ(m.sys(0x1000, sc::kWakeupThread, static_cast<uint32_t>(t)), t);
	RT_CHECK_EQ(m.k.thread(t).wakeup_count, 3u);
	RT_CHECK_EQ(m.sys(0x1000, sc::kCancelWakeupThread, static_cast<uint32_t>(t)), 3);
	m.sys(0x1000, sc::kWakeupThread, static_cast<uint32_t>(t));
	m.sys(0x1000, sc::kIWakeupThread, static_cast<uint32_t>(t));
	RT_CHECK_EQ(m.sys(0x1000, sc::kReferThreadStatus, static_cast<uint32_t>(t), kStatus), static_cast<int32_t>(kThsReady));
	RT_CHECK_EQ(m.r32(kStatus + 44), 2u);  // wakeupCount
	RT_CHECK_EQ(m.r32(kStatus + 24), 30u); // current priority
	RT_CHECK_EQ(m.sys(0x1000, sc::kReferThreadStatus, 0, kStatus), static_cast<int32_t>(kThsRun));
	m.at(0x200000, [&](M& x, uint32_t pc) { x.say("T s1"); x.sys(pc, sc::kSleepThread); });
	m.at(0x200004, [&](M& x, uint32_t pc) { x.say("T s2"); x.sys(pc, sc::kSleepThread); });
	m.at(0x200008, [&](M& x, uint32_t pc) {
		x.say("T s3");
		x.sys(pc, sc::kSleepThread);
		RT_CHECK((x.c.pc & RC_PC_UNWIND) != 0);  // the third sleep blocks
	});
	m.at(0x20000C, [&](M& x, uint32_t pc) {
		x.say("T woke " + std::to_string(static_cast<int32_t>(x.c.gpr[2].lo)));
		x.sys(pc, sc::kSleepThread);
	});
	m.at(kMain, [&](M& x, uint32_t pc) { x.sys(pc, sc::kSleepThread); });
	m.at(kMain + 4, [&](M& x, uint32_t pc) { x.say("M woke"); x.sys(pc, sc::kSleepThread); });
	RT_CHECK(m.until([&] { return m.log.size() == 3; }));
	RT_CHECK_LOG(m, "T s1,T s2,T s3");
	RT_CHECK(m.k.thread(t).state == ThreadState::Sleeping);
	// Main is asleep too: wake T from the host side (an iWakeupThread outside any thread).
	RT_CHECK_EQ(m.sys(0x1000, sc::kReferThreadStatus, static_cast<uint32_t>(t), kStatus), static_cast<int32_t>(kThsWait));
	RT_CHECK_EQ(m.r32(kStatus + 36), 1u);  // waitType: sleep
	RT_CHECK(!m.missing);
}

// SuspendThread and ResumeThread across the ready, waiting and sleeping states.
RT_TEST(suspend_resume) {
	M m;
	m.boot();
	m.sys(0x1000, sc::kChangeThreadPriority, 0, 10);
	const int t = m.create(0x1000, 0x200000, 5);
	const int s = m.create_sema(0x1000, 0, 1);
	m.at(0x200000, [&](M& x, uint32_t pc) { x.say("T wait"); x.sys(pc, sc::kWaitSema, static_cast<uint32_t>(s)); });
	m.at(0x200004, [&](M& x, uint32_t pc) { x.say("T run"); x.sys(pc, sc::kSleepThread); });
	m.at(0x200008, [&](M& x, uint32_t pc) { x.say("T end"); x.sys(pc, sc::kExitThread); });
	m.at(kMain, [&](M& x, uint32_t pc) { x.sys(pc, sc::kStartThread, static_cast<uint32_t>(t)); });
	m.at(kMain + 4, [&](M& x, uint32_t pc) {
		RT_CHECK(x.k.thread(t).state == ThreadState::Waiting);
		RT_CHECK_EQ(x.sys(pc - 4, sc::kSuspendThread, static_cast<uint32_t>(t)), t);
		RT_CHECK_EQ(x.sys(pc - 4, sc::kSuspendThread, static_cast<uint32_t>(t)), -1);  // already
		RT_CHECK(x.k.thread(t).state == ThreadState::SuspendedWaiting);
		RT_CHECK_EQ(x.sys(pc - 4, sc::kReferThreadStatus, static_cast<uint32_t>(t), kStatus),
		            static_cast<int32_t>(kThsWait | kThsSuspend));
		x.sys(pc - 4, sc::kSignalSema, static_cast<uint32_t>(s));  // released but still suspended
		RT_CHECK(x.k.thread(t).state == ThreadState::Suspended);
		RT_CHECK_EQ(x.c.pc, pc);  // no switch
		RT_CHECK_EQ(x.sys(pc - 4, sc::kSuspendThread, 1), -1);    // self
		x.say("M resume");
		x.sys(pc, sc::kResumeThread, static_cast<uint32_t>(t));  // T preempts
	});
	m.at(kMain + 8, [&](M& x, uint32_t pc) {
		RT_CHECK(x.k.thread(t).state == ThreadState::Sleeping);
		x.sys(pc - 4, sc::kISuspendThread, static_cast<uint32_t>(t));
		RT_CHECK(x.k.thread(t).state == ThreadState::SuspendedSleeping);
		x.sys(pc - 4, sc::kWakeupThread, static_cast<uint32_t>(t));
		RT_CHECK(x.k.thread(t).state == ThreadState::Suspended);
		RT_CHECK_EQ(x.sys(pc - 4, sc::kResumeThread, 1), -1);
		x.say("M resume2");
		x.sys(pc, sc::kIResumeThread, static_cast<uint32_t>(t));  // i-variant: no switch
		RT_CHECK_EQ(x.c.pc, pc + 4);
	});
	m.at(kMain + 12, [&](M& x, uint32_t pc) { x.say("M sleep"); x.sys(pc, sc::kSleepThread); });
	RT_CHECK(m.until([&] { return m.log.size() == 6; }));
	RT_CHECK_LOG(m, "T wait,M resume,T run,M resume2,M sleep,T end");
	RT_CHECK(!m.missing);
}

// SetAlarm counts scanlines: callbacks fire at the first event cycle at or after now + delay
// lines, in due order, with ($a0 id, $a1 delay, $a2 arg); a released alarm never fires; a callback
// wakes the sleeping thread with iWakeupThread.
RT_TEST(alarms) {
	M m;
	m.boot();
	struct Fired {
		uint32_t id, delay, arg;
		uint64_t cycle;
	};
	std::vector<Fired> fired;
	uint64_t t0 = 0;
	int ida = 0, idb = 0, idc = 0;
	constexpr uint32_t kCb = 0x500000, kCbWake = 0x500100;
	auto rec = [&](M& x) {
		fired.push_back({static_cast<uint32_t>(x.c.gpr[4].lo), static_cast<uint32_t>(x.c.gpr[5].lo),
		                 static_cast<uint32_t>(x.c.gpr[6].lo), x.time.now()});
	};
	m.at(kCb, [&](M& x, uint32_t) { rec(x); x.ret(0); });
	m.at(kCbWake, [&](M& x, uint32_t pc) {
		rec(x);
		x.sys(pc, sc::kIWakeupThread, 1);
		x.ret(0);
	});
	m.at(kMain, [&](M& x, uint32_t pc) {
		t0 = x.time.now();
		ida = x.sys(pc, sc::kSetAlarm, 10, kCbWake, 0x11);
		idb = x.sys(pc, sc::kSetAlarm, 5, kCb, 0x22);
		idc = x.sys(pc, sc::kISetAlarm, 20, kCb, 0x33);
		RT_CHECK_EQ(x.sys(pc, sc::kReleaseAlarm, static_cast<uint32_t>(idc)), idc);
		RT_CHECK_EQ(x.sys(pc, sc::kReleaseAlarm, static_cast<uint32_t>(idc)), -1);
		RT_CHECK((x.k.intc_mask() & (1u << 12)) != 0);  // T3 line enabled for alarms
		x.sys(pc, sc::kSleepThread);
	});
	m.at(kMain + 4, [&](M& x, uint32_t pc) { x.say("woke"); x.sys(pc, sc::kSleepThread); });
	RT_CHECK(m.until([&] { return !m.log.empty(); }));
	RT_CHECK(m.until([&] { return m.time.now() > t0 + 40 * 18744; }, 100000));
	RT_CHECK_EQ(ida, 1);
	RT_CHECK_EQ(idb, 2);
	RT_CHECK_EQ(idc, 3);
	RT_CHECK_EQ(fired.size(), 2u);
	const rtt::VideoTiming& vt = m.time.timing();
	auto due = [&](uint64_t lines) { return t0 + (lines * vt.scanline + vt.units_per_cycle - 1) / vt.units_per_cycle; };
	if (fired.size() == 2) {
		RT_CHECK_EQ(fired[0].id, 2u);
		RT_CHECK_EQ(fired[0].delay, 5u);
		RT_CHECK_EQ(fired[0].arg, 0x22u);
		RT_CHECK(fired[0].cycle >= due(5) && fired[0].cycle < due(5) + 2 * m.block_cycles);
		RT_CHECK_EQ(fired[1].id, 1u);
		RT_CHECK_EQ(fired[1].delay, 10u);
		RT_CHECK_EQ(fired[1].arg, 0x11u);
		RT_CHECK(fired[1].cycle >= due(10) && fired[1].cycle < due(10) + 2 * m.block_cycles);
	}
	RT_CHECK_LOG(m, "woke");
	RT_CHECK_EQ(m.k.stats().alarms_fired, 2u);
	RT_CHECK(!m.missing);
}

// Handler lists: next = 0 (head), -1 (tail) or an id (before it); lines in order within one
// entry; a negative $v0 ends a line's chain; the interrupted registers come back; a line raised
// inside a handler is served after it (no nesting); DisableIntc, DI and EI hold and release.
RT_TEST(intc_handler_order) {
	M m;
	m.boot();
	auto handler = [&](uint32_t pc, std::string name, int32_t v0) {
		m.at(pc, [name, v0](M& x, uint32_t) {
			x.say(name + ":" + std::to_string(x.c.gpr[4].lo) + ":" + std::to_string(x.c.gpr[5].lo));
			x.c.gpr[16].lo = 0xDEAD;  // clobbers $s0
			x.ret(v0);
		});
	};
	int32_t h3v = 0;
	handler(0x500000, "h1", 0);
	handler(0x500100, "h2", 0);
	m.at(0x500200, [&](M& x, uint32_t) { x.say("h3:" + std::to_string(x.c.gpr[4].lo) + ":" + std::to_string(x.c.gpr[5].lo)); x.ret(h3v); });
	handler(0x500300, "h4", 0);
	m.at(0x500400, [&](M& x, uint32_t) {
		x.say("h5 begin");
		x.k.raise_intc(rtt::kIntcVblankEnd);  // served after this handler, not inside it
		x.say("h5 end");
		x.ret(0);
	});
	handler(0x500500, "h6", 0);
	const uint32_t pc = 0x1000;
	const int h1 = m.sys(pc, sc::kAddIntcHandler, 2, 0x500000, 0xFFFFFFFFu, 1);
	const int h2 = m.sys(pc, sc::kAddIntcHandler, 2, 0x500100, 0, 2);
	const int h3 = m.sys(pc, sc::kAddIntcHandler, 2, 0x500200, static_cast<uint32_t>(h1), 3);
	m.sys(pc, sc::kAddIntcHandler, 9, 0x500300, 0, 4);
	m.sys(pc, sc::kAddIntcHandler, 0, 0x500400, 0, 5);
	m.sys(pc, sc::kAddIntcHandler, 3, 0x500500, 0, 6);
	RT_CHECK(h1 > 0 && h2 > 0 && h3 > 0);
	for (uint32_t line : {0u, 2u, 3u, 9u}) RT_CHECK_EQ(m.sys(pc, sc::kEnableIntc, line), 1);
	RT_CHECK_EQ(m.sys(pc, sc::kEnableIntc, 2), 0);  // already enabled
	RT_CHECK_EQ(m.r32(kIntcMask), (1u << 0) | (1u << 2) | (1u << 3) | (1u << 9));
	m.k.raise_intc(9);
	m.k.raise_intc(2);
	m.k.raise_intc(0);
	RT_CHECK_EQ(m.r32(kIntcStat), (1u << 0) | (1u << 2) | (1u << 9));
	m.c.gpr[16].lo = 0x1234;
	m.c.pc = 0x100040;
	m.k.checkpoint(&m.c);
	RT_CHECK_LOG(m, "h5 begin,h5 end,h2:2:2,h3:2:3,h1:2:1,h4:9:4,h6:3:6");
	RT_CHECK_EQ(m.c.gpr[16].lo, 0x1234u);
	RT_CHECK_EQ(m.c.pc, 0x100040u);  // no other thread: no switch
	RT_CHECK_EQ(m.k.intc_stat(), 0u);
	RT_CHECK_EQ(m.k.stats().intc_dispatches, 2u);  // the nested raise took a second entry

	// A negative return ends the chain.
	m.log.clear();
	h3v = -1;
	m.k.raise_intc(2);
	m.k.checkpoint(&m.c);
	RT_CHECK_LOG(m, "h2:2:2,h3:2:3");
	RT_CHECK_EQ(m.sys(pc, sc::kRemoveIntcHandler, 2, static_cast<uint32_t>(h3)), 2);
	RT_CHECK_EQ(m.sys(pc, sc::kRemoveIntcHandler, 2, static_cast<uint32_t>(h3)), -1);

	// DisableIntc holds the line; STAT keeps it until it is served.
	m.log.clear();
	RT_CHECK_EQ(m.sys(pc, sc::kDisableIntc, 2), 1);
	RT_CHECK_EQ(m.sys(pc, sc::kIDisableIntc, 2), 0);
	m.k.raise_intc(2);
	m.k.checkpoint(&m.c);
	RT_CHECK(m.log.empty());
	RT_CHECK(!m.k.deliverable());
	RT_CHECK_EQ(m.sys(pc, sc::kIEnableIntc, 2), 1);
	// DI holds delivery; EI makes it deliverable at the next checkpoint.
	m.k.cop0_op(&m.c, 0x42000039u);
	RT_CHECK(!m.k.deliverable());
	m.k.checkpoint(&m.c);
	RT_CHECK(m.log.empty());
	m.k.cop0_op(&m.c, 0x42000038u);
	RT_CHECK(m.k.deliverable());
	m.k.checkpoint(&m.c);
	RT_CHECK_LOG(m, "h2:2:2,h1:2:1");
	// INTC_STAT clears with 1s through the memory map; INTC_MASK toggles.
	m.k.raise_intc(5);
	m.w32(kIntcStat, 1u << 5);
	RT_CHECK_EQ(m.k.intc_stat(), 0u);
	m.w32(kIntcMask, 1u << 2);
	RT_CHECK_EQ(m.k.intc_mask() & (1u << 2), 0u);
	RT_CHECK(!m.missing);
}

namespace {
// A normal-mode transfer of one quadword at addr (from memory).
void kick_normal(M& m, uint32_t base, uint32_t addr) {
	m.qw(addr, addr);
	m.w32(base + RT_DMAC_MADR, addr);
	m.w32(base + RT_DMAC_QWC, 1);
	m.w32(base + RT_DMAC_CHCR, RT_DMAC_CHCR_DIR | RT_DMAC_CHCR_STR);
}
// A chain of one end tag with one data quadword at tag + 16.
void kick_chain(M& m, uint32_t base, uint32_t tag) {
	m.qw(tag, rt_dmac_tag(RT_DMAC_TAG_END, 1, 0, 0));
	m.qw(tag + 16, tag + 16);
	m.w32(base + RT_DMAC_TADR, tag);
	m.w32(base + RT_DMAC_QWC, 0);
	m.w32(base + RT_DMAC_CHCR, RT_DMAC_CHCR_DIR | (RT_DMAC_MODE_CHAIN << RT_DMAC_CHCR_MOD_SHIFT) | RT_DMAC_CHCR_STR);
}
}  // namespace

// DMAC handlers: channel 14 down to 0, list order inside a channel, CIS cleared first, CIM
// through EnableDmac/DisableDmac (D_STAT toggles).
RT_TEST(dmac_handler_order) {
	M m;
	m.boot();
	auto handler = [&](uint32_t pc, std::string name) {
		m.at(pc, [name](M& x, uint32_t) {
			const uint32_t st = x.r32(RT_DMAC_D_STAT);
			const uint32_t ch = static_cast<uint32_t>(x.c.gpr[4].lo);
			x.say(name + ":" + std::to_string(ch) + ((st & (1u << ch)) ? ":cis" : ":clear"));
			x.ret(0);
		});
	};
	handler(0x500000, "a");
	handler(0x500100, "b");
	handler(0x500200, "c");
	const uint32_t pc = 0x1000;
	m.sys(pc, sc::kAddDmacHandler, 1, 0x500000, 0xFFFFFFFFu, 0);
	m.sys(pc, sc::kAddDmacHandler, 2, 0x500100, 0xFFFFFFFFu, 0);
	m.sys(pc, sc::kAddDmacHandler, 1, 0x500200, 0, 0);
	RT_CHECK_EQ(m.sys(pc, sc::kEnableDmac, 1), 1);
	RT_CHECK_EQ(m.sys(pc, sc::kEnableDmac, 2), 1);
	RT_CHECK_EQ(m.sys(pc, sc::kIEnableDmac, 2), 0);
	RT_CHECK_EQ(m.r32(RT_DMAC_D_STAT) >> 16, 0x6u);
	kick_normal(m, RT_DMAC_CH_VIF1, 0x00200000);
	kick_normal(m, RT_DMAC_CH_GIF, 0x00200100);
	RT_CHECK_EQ(m.k.dmac_ends(), 2u);
	RT_CHECK(m.log.empty());  // delivered only at a checkpoint
	m.c.pc = 0x100040;
	m.k.checkpoint(&m.c);
	RT_CHECK_LOG(m, "b:2:clear,c:1:clear,a:1:clear");
	RT_CHECK_EQ(m.r32(RT_DMAC_D_STAT) & 0x3FFu, 0u);
	m.log.clear();
	RT_CHECK_EQ(m.sys(pc, sc::kDisableDmac, 2), 1);
	RT_CHECK_EQ(m.sys(pc, sc::kIDisableDmac, 2), 0);
	kick_normal(m, RT_DMAC_CH_GIF, 0x00200200);
	m.k.checkpoint(&m.c);
	RT_CHECK(m.log.empty());
	RT_CHECK_EQ(m.r32(RT_DMAC_D_STAT) & 0x4u, 0x4u);  // CIS stays up, masked
	RT_CHECK_EQ(m.sys(pc, sc::kRemoveDmacHandler, 1, 3), 1);
	RT_CHECK(!m.missing);
}

// The game pattern: a sequence of chains kicked from the channel-1 and channel-2 end handlers
// (VIF1 end kicks the next GIF chain, GIF end kicks the next VIF1 chain). With the instant DMAC
// each kick finishes inside its handler, and the delivery loop serves the new end in the same
// checkpoint, in order.
RT_TEST(dmac_kick_chain) {
	M m;
	m.boot();
	constexpr int kChains = 8;
	auto tag_of = [](int i) { return 0x00300000u + 0x100u * static_cast<uint32_t>(i); };
	int next = 1;
	std::vector<int> ends;
	auto kick_next = [&](M& x) {
		if (next >= kChains) return;
		const int i = next++;
		kick_chain(x, (i & 1) ? RT_DMAC_CH_GIF : RT_DMAC_CH_VIF1, tag_of(i));
	};
	m.at(0x500000, [&](M& x, uint32_t) { ends.push_back(static_cast<int>(x.c.gpr[4].lo)); kick_next(x); x.ret(0); });
	m.at(0x500100, [&](M& x, uint32_t) { ends.push_back(static_cast<int>(x.c.gpr[4].lo)); kick_next(x); x.ret(0); });
	const uint32_t pc = 0x1000;
	m.sys(pc, sc::kAddDmacHandler, RT_DMAC_VIF1, 0x500000, 0, 0);
	m.sys(pc, sc::kAddDmacHandler, RT_DMAC_GIF, 0x500100, 0, 0);
	m.sys(pc, sc::kEnableDmac, RT_DMAC_VIF1);
	m.sys(pc, sc::kEnableDmac, RT_DMAC_GIF);
	kick_chain(m, RT_DMAC_CH_VIF1, tag_of(0));
	m.c.pc = 0x100040;
	m.k.checkpoint(&m.c);
	RT_CHECK(ends == (std::vector<int>{1, 2, 1, 2, 1, 2, 1, 2}));
	std::vector<uint64_t> want;
	for (int i = 0; i < kChains; ++i) want.push_back(tag_of(i) + 16);
	RT_CHECK(m.sink == want);
	std::vector<int> want_ch;
	for (int i = 0; i < kChains; ++i) want_ch.push_back((i & 1) ? RT_DMAC_GIF : RT_DMAC_VIF1);
	RT_CHECK(m.sink_ch == want_ch);
	RT_CHECK_EQ(m.k.stats().dmac_dispatches, static_cast<uint64_t>(kChains));
	RT_CHECK_EQ(m.k.dmac_ends(), static_cast<uint64_t>(kChains));
	RT_CHECK(!m.missing);
}

// The VSync wait of a game loop: SetVSyncFlag and a VBLANK-start semaphore. CSR.FIELD as the flag
// reports it alternates in interlaced mode (a game hangs otherwise) and stays 1 in progressive mode;
// GsPutIMR unmasks VSINT so the GS line (INTC 0) reaches its handler once per field.
RT_TEST(vsync_field_alternation) {
	M m;
	m.boot();
	constexpr uint32_t kFlag = 0x00020000u, kCsr = 0x00020010u, kHv = 0x500000, kHgs = 0x500100;
	const int s = m.create_sema(0x1000, 0, 1);
	std::vector<uint32_t> fields;
	int gs_irqs = 0;
	m.at(kHv, [&](M& x, uint32_t pc) { x.sys(pc, sc::kISignalSema, static_cast<uint32_t>(s)); x.ret(0); });
	m.at(kHgs, [&](M& x, uint32_t) {
		++gs_irqs;
		x.gs.write64(rt::gif::GsPrivRegs::kBase + rt::gif::GsPrivRegs::kCsr, rt::gif::GsPrivRegs::kVsint);
		x.ret(0);
	});
	m.at(kMain, [&](M& x, uint32_t pc) {
		x.sys(pc, sc::kSetGsCrt, 1, 2, 0);  // NTSC interlaced, field mode
		x.sys(pc, sc::kGsPutIMR, 0x7700);   // VSINT unmasked
		RT_CHECK_EQ(x.sys(pc, sc::kGsGetIMR), 0x7700);
		x.sys(pc, sc::kAddIntcHandler, rtt::kIntcVblankStart, kHv, 0, 0);
		x.sys(pc, sc::kAddIntcHandler, rtt::kIntcGs, kHgs, 0, 0);
		x.sys(pc, sc::kEnableIntc, rtt::kIntcVblankStart);
		x.sys(pc, sc::kEnableIntc, rtt::kIntcGs);
		x.c.pc = kMain + 8;
	});
	m.at(kMain + 8, [&](M& x, uint32_t pc) {  // the loop: arm the flag, wait for VBLANK
		x.w32(kFlag, 0);
		x.sys(pc - 4, sc::kSetVSyncFlag, kFlag, kCsr);
		x.sys(pc, sc::kWaitSema, static_cast<uint32_t>(s));
	});
	m.at(kMain + 12, [&](M& x, uint32_t) {
		RT_CHECK_EQ(x.r32(kFlag), 1u);
		fields.push_back((x.r32(kCsr) >> 13) & 1u);
		if (fields.size() == 12) {
			x.sys(kMain + 12, sc::kSetGsCrt, 0, 2, 0);  // progressive from here on
			x.c.pc = kMain + 8;
		} else {
			x.c.pc = kMain + 8;
		}
	});
	RT_CHECK(m.until([&] { return fields.size() == 24; }));
	if (fields.size() != 24) return;
	bool alternates = true;
	for (size_t i = 1; i < 12; ++i) alternates = alternates && fields[i] != fields[i - 1];
	RT_CHECK(alternates);
	bool progressive_one = true;
	for (size_t i = 13; i < 24; ++i) progressive_one = progressive_one && fields[i] == 1u;
	RT_CHECK(progressive_one);
	RT_CHECK(gs_irqs >= 22);
	RT_CHECK(!m.time.video_mode().interlaced);
	RT_CHECK(!m.missing);
}

// The thread's first registers ($sp, $fp, $gp, $ra, $a0), registers kept across switches, the
// unwind protocol at a blocking and a non-blocking syscall, DeleteThread and TerminateThread
// rules, and a restart after termination.
RT_TEST(thread_lifecycle_context) {
	M m;
	m.boot();
	m.sys(0x1000, sc::kChangeThreadPriority, 0, 10);
	const int s = m.create_sema(0x1000, 0, 4);
	const int t = m.create(0x1000, 0x200000, 5, 0x00190000u);
	const uint32_t stack = 0x01000000u + (0x200000u >> 4);
	int starts = 0;
	m.at(0x200000, [&](M& x, uint32_t pc) {
		++starts;
		RT_CHECK_EQ(x.c.gpr[29].lo, stack + 0x4000 - 0x20);
		RT_CHECK_EQ(x.c.gpr[30].lo, stack + 0x4000 - 0x20);
		RT_CHECK_EQ(x.c.gpr[28].lo, 0x00190000u);
		RT_CHECK_EQ(x.c.gpr[31].lo, kThreadExitPc);
		RT_CHECK_EQ(x.c.gpr[4].lo, 0xABCu);
		x.c.gpr[16].lo = 0xAAAA;
		x.c.fpr[3] = 0x3F800000u;
		x.sys(pc, sc::kWaitSema, static_cast<uint32_t>(s));
		RT_CHECK((x.c.pc & RC_PC_UNWIND) != 0);  // parked: main runs, T resumes at pc + 4 later
		RT_CHECK((x.c.pc & ~RC_PC_UNWIND) != 0x200004u);
	});
	m.at(0x200004, [&](M& x, uint32_t) {
		RT_CHECK_EQ(x.c.gpr[16].lo, 0xAAAAu);
		RT_CHECK_EQ(x.c.fpr[3], 0x3F800000u);
		RT_CHECK_EQ(x.c.gpr[2].lo, static_cast<uint64_t>(s));
		x.say("T back");
		x.ret(0);  // return from the entry: ExitThread
	});
	m.at(kMain, [&](M& x, uint32_t pc) {
		x.sys(pc, sc::kStartThread, static_cast<uint32_t>(t), 0xABC);
		RT_CHECK_EQ(x.c.pc, 0x200000u | RC_PC_UNWIND);  // T preempts: unwind into T's entry
	});
	m.at(kMain + 4, [&](M& x, uint32_t pc) {
		x.c.gpr[16].lo = 0xBBBB;
		x.c.fpr[3] = 0;
		RT_CHECK_EQ(x.sys(pc - 4, sc::kGetThreadId), 1);
		RT_CHECK_EQ(x.c.pc, pc);  // not blocking: pc + 4 of the syscall, no unwind bit
		x.sys(pc, sc::kSignalSema, static_cast<uint32_t>(s));
	});
	m.at(kMain + 8, [&](M& x, uint32_t pc) {
		RT_CHECK_EQ(x.c.gpr[16].lo, 0xBBBBu);
		RT_CHECK_EQ(x.c.fpr[3], 0u);
		RT_CHECK(x.k.thread(t).state == ThreadState::Dormant);
		RT_CHECK_EQ(x.sys(pc - 4, sc::kDeleteThread, 1), -1);  // self
		// Restart, then terminate while it waits.
		x.sys(pc, sc::kStartThread, static_cast<uint32_t>(t), 0xABC);
	});
	m.at(kMain + 12, [&](M& x, uint32_t pc) {
		RT_CHECK(x.k.thread(t).state == ThreadState::Waiting);
		RT_CHECK_EQ(x.k.sema(s).waiters.size(), 1u);
		RT_CHECK_EQ(x.sys(pc - 4, sc::kTerminateThread, static_cast<uint32_t>(t)), t);
		RT_CHECK_EQ(x.sys(pc - 4, sc::kTerminateThread, static_cast<uint32_t>(t)), -1);  // dormant
		RT_CHECK_EQ(x.k.sema(s).waiters.size(), 0u);
		RT_CHECK_EQ(x.sys(pc - 4, sc::kDeleteThread, static_cast<uint32_t>(t)), t);
		RT_CHECK_EQ(x.sys(pc - 4, sc::kReferThreadStatus, static_cast<uint32_t>(t), 0), 0);  // deleted
		RT_CHECK_EQ(x.sys(pc - 4, sc::kStartThread, static_cast<uint32_t>(t)), -1);
		x.say("M done");
		x.sys(pc, sc::kSleepThread);
	});
	RT_CHECK(m.until([&] { return m.log.size() == 2; }));
	RT_CHECK_LOG(m, "T back,M done");
	RT_CHECK_EQ(starts, 2);
	RT_CHECK(!m.missing);
}

// A switch that handlers ask for at a checkpoint whose continuation is no entry (here 0x100104)
// waits for the next checkpoint with an entry; without the hook it may happen at either.
RT_TEST(preempt_waits_for_entry) {
	for (int with_hook = 0; with_hook < 2; ++with_hook) {
		M m;
		if (with_hook) {
			KernelHooks h;
			h.call_guest = [&](RcEe*) { m.run_nested(); };
			h.resumable = [](uint32_t pc) { return pc != 0x100104u; };
			m.k.set_hooks(std::move(h));
		}
		m.boot();
		m.sys(0x1000, sc::kChangeThreadPriority, 0, 10);
		const int s = m.create_sema(0x1000, 0, 1);
		const int t = m.create(0x1000, 0x200000, 5);
		bool after_t = false;
		std::vector<uint32_t> resumed_at;
		constexpr uint32_t kH = 0x500000;
		m.at(kH, [&](M& x, uint32_t pc) { x.sys(pc, sc::kISignalSema, static_cast<uint32_t>(s)); x.ret(0); });
		m.at(0x200000, [&](M& x, uint32_t pc) { x.sys(pc, sc::kWaitSema, static_cast<uint32_t>(s)); });
		m.at(0x200004, [&](M& x, uint32_t) { after_t = true; x.c.pc = 0x200000; });
		m.at(kMain, [&](M& x, uint32_t pc) {
			x.sys(pc, sc::kAddIntcHandler, rtt::kIntcVblankStart, kH, 0, 0);
			x.sys(pc, sc::kEnableIntc, rtt::kIntcVblankStart);
			x.sys(pc, sc::kStartThread, static_cast<uint32_t>(t));
		});
		m.at(kMain + 4, [&](M& x, uint32_t) { x.c.pc = 0x100100; });
		for (uint32_t b : {0x100100u, 0x100104u}) {
			m.at(b, [&, b](M& x, uint32_t) {
				if (after_t) resumed_at.push_back(b);
				after_t = false;
				x.c.pc = b == 0x100100u ? 0x100104u : 0x100100u;
			});
		}
		RT_CHECK(m.until([&] { return resumed_at.size() == 12; }));
		const bool all_entry = std::all_of(resumed_at.begin(), resumed_at.end(), [](uint32_t p) { return p == 0x100100u; });
		if (with_hook) {
			RT_CHECK(all_entry);
			RT_CHECK(m.k.stats().deferred_switches >= 1);
		} else {
			RT_CHECK(!all_entry);  // the control: some switches land on the non-entry
		}
		RT_CHECK(!m.missing);
	}
}

// SetGsCrt, FlushCache, GetMemorySize, negative call numbers, unknown calls and Exit.
RT_TEST(misc_syscalls) {
	M m;
	m.boot();
	std::vector<uint32_t> flushes, unknown;
	bool crt_called = false;
	int32_t exit_code = 0;
	KernelHooks h;
	h.call_guest = [&](RcEe*) { m.run_nested(); };
	h.flush_cache = [&](uint32_t mode) { flushes.push_back(mode); };
	h.unknown_syscall = [&](uint32_t n, uint32_t) { unknown.push_back(n); };
	h.gs_crt = [&](bool il, uint32_t mode, bool ffmd) { crt_called = il && mode == 3 && ffmd; };
	h.exit = [&](int32_t code) { exit_code = code; };
	m.k.set_hooks(std::move(h));
	const uint32_t pc = 0x1000;
	m.sys(pc, sc::kSetGsCrt, 1, 3, 1);
	RT_CHECK(crt_called);
	RT_CHECK(m.time.video_mode().standard == rtt::VideoStandard::Pal);
	RT_CHECK(m.time.video_mode().interlaced);
	m.sys(pc, sc::kFlushCache, 0);
	m.sys(pc, sc::kIFlushCache, 2);
	RT_CHECK(flushes == (std::vector<uint32_t>{0, 2}));
	RT_CHECK_EQ(m.sys(pc, sc::kGetMemorySize), static_cast<int32_t>(RT_MEM_RAM_SIZE));
	RT_CHECK_EQ(m.sys(pc, static_cast<uint32_t>(-static_cast<int32_t>(sc::kGetThreadId))), 1);
	m.sys(pc, 0x7E);
	RT_CHECK(unknown == (std::vector<uint32_t>{0x7E}));
	RT_CHECK_EQ(m.k.stats().unknown_syscalls, 1u);
	RT_CHECK(is_sentinel(kIdlePc | RC_PC_UNWIND) && !is_sentinel(kMain));
	m.sys(pc, sc::kExit, 7);
	RT_CHECK_EQ(exit_code, 7);
	RT_CHECK(m.k.stopped());
	RT_CHECK(!m.k.sentinel(&m.c));
	RT_CHECK(!m.missing);
}

RT_TEST_MAIN()
