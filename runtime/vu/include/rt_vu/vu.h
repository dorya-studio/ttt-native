// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_vu: a VU1 micro-mode interpreter, a TEMPORARY device until VU AOT. See
// runtime/vu/README.md for the behaviour, its evidence and the simplifications.
//
// The register file is rc_abi.h's RcVu0 layout (VF0-31, ACC, VI0-15 then the control registers
// in PCSX2's REG_* order), so the FMAC, FDIV, conversion and CLIP arithmetic is the translator's
// Tier A code in recomp/include/rc_helpers/vu0.h, shared with VU0 macro mode.
#ifndef RT_VU_VU_H
#define RT_VU_VU_H

#include <cstddef>
#include <cstdint>
#include <vector>

#include "rc_abi.h"
#include "rc_vu1_aot.h"
#include "rt_gif/gif.h"

namespace rt::host {
struct SnapAccess;
}

namespace rt::vu {

inline constexpr uint32_t kMemSize = 0x4000;     // VU1 micro and data memory, 16 KiB each
inline constexpr uint32_t kVu0MemSize = 0x1000;  // VU0 micro and data memory, 4 KiB each
inline constexpr uint32_t kContinue = 0xffffffffu;

// Control register indices in RcVu0::vi (PCSX2 VU.h REG_*).
namespace vi {
inline constexpr unsigned kStatus = 16, kMac = 17, kClip = 18, kR = 20, kI = 21, kQ = 22, kP = 23,
                          kTpc = 26;
}

// The seam to the rest of the runtime.
class VuHost {
public:
	virtual ~VuHost() = default;
	// XGKICK: one complete GIF packet (every tag up to and including the EOP tag's data), read
	// from VU1 data memory with the 16 KiB wrap. rt_gif takes it with GifUnit::push(Path::P1, ...).
	virtual void xgkick(const rt::gif::Qword* q, size_t n) { (void)q; (void)n; }
	// XTOP / XITOP: VIF1's TOP and ITOP registers (rt_vif).
	virtual uint32_t vif_top() { return 0; }
	virtual uint32_t vif_itop() { return 0; }
	// A D or T bit stopped the program with FBRST.DE / FBRST.TE set (INTC_VU1).
	virtual void interrupt(bool tbit) { (void)tbit; }
};

// Why run() returned.
enum class Stop : uint8_t {
	Idle = 0,   // not running (never started or already ended)
	Ebit,       // the E bit's delay slot finished
	Dbit,       // a D bit with FBRST.DE set
	Tbit,       // a T bit with FBRST.TE set
	Budget,     // max_cycles used up; still running
	Unknown,    // an undefined opcode: the program is stopped
};

// The arithmetic tier (README.md "Tier C").
//   A: the translator's Tier A helpers, bit-exact to the reference emulator's (ARMSX2's) model
//      (the default; tests).
//   C: host float32x4 FMAC, DIV/SQRT/RSQRT and the simple EFU ops under round-toward-zero with
//      denormals flushed, operands of exponent 255 clamped to +-FLT_MAX, MAC/STATUS computed
//      only when an instruction (or the end of run()) reads them. Faster, not bit-exact.
enum class Tier : uint8_t { A = 0, C };

struct VuStats {
	uint64_t cycles = 0, pairs = 0, xgkicks = 0, q_stalls = 0, p_stalls = 0;
	uint64_t decodes = 0;  // pairs decoded into the cache (a miss: new or changed micro code)
	uint64_t aot_runs = 0, aot_exits = 0;  // run_aot calls; those that left to the interpreter
};

class Vu1 {
public:
	// micro and data: mem_size bytes each (rt_mem's RT_MEM_VU1_CODE / RT_MEM_VU1_DATA, 16 KiB;
	// VU0's RT_MEM_VU0_CODE / RT_MEM_VU0_DATA, 4 KiB, with mem_size kVu0MemSize), addressed in
	// place with the unit's own wrap; nullptr uses storage owned by this object. mem_size is a
	// power of two from kVu0MemSize to kMemSize (anything else means kMemSize).
	// regs: the RcEe whose vu0 is this unit's register file, used in place (VU0 micro mode on
	// the EE context, which macro mode shares, as the hardware does); nullptr owns one.
	Vu1(VuHost& host, uint8_t* micro = nullptr, uint8_t* data = nullptr, uint32_t mem_size = kMemSize,
	    RcEe* regs = nullptr);
private:
	// The in-process machine snapshot (rt::host::Host::save_state) copies and assigns it;
	// nothing else may.
	friend struct rt::host::SnapAccess;
	Vu1(const Vu1&) = default;
	Vu1& operator=(const Vu1&) = default;

public:

	// Registers zeroed, VF0 = (0, 0, 0, 1), stopped. Only RcEe::vu0 is touched (an attached
	// EE context keeps its other state).
	void reset();
	// Start at instruction index pc (byte address pc * 8), as VIF MSCAL/MSCALF/MSCNT do;
	// kContinue resumes at TPC.
	void start(uint32_t pc);
	bool running() const { return running_; }
	// Execute pairs until a stop or max_cycles cycles (one pair = one cycle plus Q/P stalls).
	Stop run(uint64_t max_cycles);

	// VU AOT (runtime/vu/README.md "AOT"): after start(), run a function of a VU1 module
	// (rc-vucodegen, recomp/include/rc_vu1_aot.h) on this unit's registers, memories and Q/P/flag
	// state, under Tier C's FP mode. A function that ends at the E bit returns Ebit; one that
	// leaves early (cycle budget, an unknown JR target) leaves TPC at the next pair and the
	// interpreter goes on for the rest of max_cycles. Only valid with aot_usable(), and fn must
	// come from a module for this unit's memory size (VU1: rc_vu1_table; VU0, 4 KiB:
	// rc-vucodegen --vu0's rc_vu0_table).
	Stop run_aot(RcVu1Fn fn, uint64_t max_cycles);
	bool aot_usable() const { return tier_ == Tier::C && !de_ && !te_; }
	// The same with the state kept by the caller between calls (VU0 micro mode: rt_host's
	// RcVu0Direct state, which the EE module's direct calls pass too). s comes from
	// aot_state() and is the home of Q, P, the deferred flags and the cycle count while the
	// unit is idle: the interpreter takes them from s (load_pipe) only when the function leaves
	// early and gives them back (save_pipe) before returning. The caller holds Tier C's FP mode
	// (fp_mode_enter); nothing is copied and the mode is not switched per call.
	Stop run_aot_on(RcVu1Fn fn, RcVu1Aot& s, uint64_t max_cycles);
	// The interpreter on a caller-kept state: load_pipe(s), run(max_cycles), save_pipe(s).
	Stop run_on(RcVu1Aot& s, uint64_t max_cycles);
	void aot_state(RcVu1Aot& s);           // a state for this unit, with the current pipeline
	void load_pipe(const RcVu1Aot& s);     // Q, P, flags, cycles, pairs and stalls from s
	void save_pipe(RcVu1Aot& s) const;     // ... into s
	// Tier C's FP mode on the calling thread (round toward zero, flush to zero); returns the
	// previous mode for fp_mode_leave.
	static uint64_t fp_mode_enter();
	static void fp_mode_leave(uint64_t previous);

	// FBRST.DE (bit 10) and FBRST.TE (bit 11): whether D and T bits stop the program.
	void set_debug_enables(bool de, bool te) { de_ = de; te_ = te; }
	// The arithmetic tier (Tier::A after construction). Takes effect at the next pair.
	void set_tier(Tier t);
	Tier tier() const { return tier_; }

	RcVu0& regs() { return ee_->vu0; }
	const RcVu0& regs() const { return ee_->vu0; }
	uint32_t tpc() const { return ee_->vu0.vi[vi::kTpc]; }  // byte address
	uint8_t* micro() { return micro_; }
	uint8_t* data() { return data_; }
	uint32_t mem_size() const { return mask_ + 1u; }
	const VuStats& stats() const { return stats_; }

	// One decoded instruction pair of the decode cache (vu.cpp). Public for the helper code in
	// vu.cpp only.
	struct Decoded {
		uint32_t lo = 0, hi = 0;
		bool valid = false;
		uint8_t bits = 0;   // kE, kD, kT, kIbit, kUpperNop, kLowerNop, kLowerBranch
		uint8_t utype = 0;  // 0 other (upper()), 1 FMAC, 2 NOP
		uint8_t kind = 0, to = 0, bc = 0, dest = 0, fs = 0, ft = 0, wd = 0, wt = 0;
	};
	// Tier C's deferred MAC/STATUS: the last flag-setting FMAC's result words and dest, and per
	// lane the ZSUO cause bits of every FMAC since the flags were last computed (the sticky
	// field's input).
	struct PendingFlags {
		uint32_t w[4] = {0, 0, 0, 0};
		uint32_t stk[4] = {0, 0, 0, 0};
		uint32_t dest = 0;
		bool valid = false;
	};

private:
	static void aot_xgkick(RcVu1Aot* s, uint32_t qaddr);
	static uint32_t aot_xtop(RcVu1Aot* s);
	static uint32_t aot_xitop(RcVu1Aot* s);
	void exec_pair();
	const Decoded& decoded(uint32_t pc);
	void upper_dec(const Decoded& d, uint32_t code);
	void fmac_c(uint32_t kind, uint32_t dest, uint32_t to, uint32_t fs, uint32_t ft, uint32_t bc);
	void fdiv_c(uint32_t kind, uint32_t fs, uint32_t fsf, uint32_t ft, uint32_t ftf);
	void flush_flags();
	void upper(uint32_t code);
	void lower(uint32_t code);
	void branch_to(uint32_t bpc);
	void xgkick(uint32_t qaddr);
	void tick(uint32_t n);
	void finish_q();
	void finish_p();
	uint32_t* mem32(uint32_t byte_addr) { return reinterpret_cast<uint32_t*>(data_ + (byte_addr & mask_ & ~15u)); }

	VuHost* host_;  // (a pointer: the snapshot assigns a Vu1)
	std::vector<uint8_t> own_micro_, own_data_;
	uint8_t* micro_;
	uint8_t* data_;
	uint32_t mask_;  // mem_size - 1: the code, data and branch address wrap
	std::vector<RcEe> own_ee_;
	RcEe* ee_;  // only ee_->vu0 is used: the shared helpers take an RcEe*
	std::vector<rt::gif::Qword> pkt_;  // the XGKICK packet, reused (no allocation per XGKICK)
	bool running_ = false;
	bool de_ = false, te_ = false;
	// Branch state (VUops.cpp _setBranch; VU1microInterp.cpp _vu1Exec): 2 = taken this pair,
	// 1 = the delay slot runs, then TPC = branchpc.
	int branch_ = 0;
	uint32_t branchpc_ = 0, delaypc_ = 0;
	bool delay_taken_ = false;
	int ebit_ = 0;  // 2 = E bit seen this pair, 1 = delay slot runs, then stop
	// Q and P with latency: the result reaches VI22 / VI23 after *_left_ cycles.
	uint32_t q_pending_ = 0, q_left_ = 0, q_status_ = 0;
	uint32_t p_pending_ = 0, p_left_ = 0;
	Stop stop_ = Stop::Idle;
	VuStats stats_;
	Tier tier_ = Tier::A;
	PendingFlags pend_;
	uint64_t fp_host_ = 0;  // the host's FP mode while Tier C's is set (run())
	bool fp_on_ = false;
	std::vector<Decoded> dec_;  // one per pair (mem_size / 8), checked against the code words
};

}  // namespace rt::vu

#endif
