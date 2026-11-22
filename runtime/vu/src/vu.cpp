// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_vu: the VU1 micro-mode interpreter (runtime/vu/README.md). Behaviour from the reference
// emulator ARMSX2 (tag 2.8.4), pcsx2/VUops.cpp and VU1microInterp.cpp, re-implemented, not copied; line numbers
// are cited as [V file:line] against pcsx2/.
#include "rt_vu/vu.h"

#include <cstring>

#include "rc_helpers/vu0.h"
#include "rc_helpers/vu_efu.h"

// Tier C rounds every float operation on its own (a MADD product before its add, ESADD's
// squares before their sum): never fused.
#pragma clang fp contract(off)

namespace rt::vu {
namespace {

// Field decoders [V VUops.cpp:57-74].
constexpr uint32_t ft(uint32_t c) { return (c >> 16) & 31u; }
constexpr uint32_t fs(uint32_t c) { return (c >> 11) & 31u; }
constexpr uint32_t fd(uint32_t c) { return (c >> 6) & 31u; }
constexpr uint32_t it(uint32_t c) { return (c >> 16) & 15u; }
constexpr uint32_t is(uint32_t c) { return (c >> 11) & 15u; }
constexpr uint32_t id(uint32_t c) { return (c >> 6) & 15u; }
constexpr uint32_t dest(uint32_t c) { return (c >> 21) & 15u; }
constexpr uint32_t fsf(uint32_t c) { return (c >> 21) & 3u; }
constexpr uint32_t ftf(uint32_t c) { return (c >> 23) & 3u; }
constexpr int32_t imm11(uint32_t c) { return (c & 0x400u) ? int32_t(c | 0xfffffc00u) : int32_t(c & 0x3ffu); }

// The EFU (P) is rc_helpers/vu_efu.h, shared with the translator's VU1 helpers.
constexpr uint32_t kOne = 0x3F800000u;

uint32_t lane(const rc_u128& v, unsigned l) { return rc_vu_lane(&v, l); }

// ---- the upper-word FMAC classification, shared by upper() and the decode cache ------------

struct UClass {
	uint8_t type;  // 0 other, 1 FMAC, 2 NOP
	uint8_t kind, to, bc;
};

// The FMAC forms of the upper tables [V VUops.cpp:3769-3929] as (kind, target, operand); every
// other upper op (MAX/MINI, ITOF/FTOI, ABS, CLIP, undefined) is type 0 and runs in upper().
UClass classify_upper(uint32_t c) {
	const uint32_t op = c & 0x3fu;
	const uint8_t fdv = uint8_t(fd(c));
	if (op < 0x1c) {  // bc forms: ADD SUB MADD MSUB MAX MINI MUL, lane in op & 3
		static constexpr uint8_t kinds[7] = {RC_VU_ADD, RC_VU_SUB, RC_VU_MADD, RC_VU_MSUB, 0xff, 0xff, RC_VU_MUL};
		const uint32_t grp = op >> 2;
		if (kinds[grp] == 0xff) return {0, 0, 0, 0};
		return {1, kinds[grp], fdv, uint8_t(op & 3u)};
	}
	if (op < 0x30) {
		struct F { uint8_t kind, bc; };
		static constexpr F t[20] = {
		    {RC_VU_MUL, RC_VU_BC_Q},  {0xff, 0},                  {RC_VU_MUL, RC_VU_BC_I},  {0xff, 0},
		    {RC_VU_ADD, RC_VU_BC_Q},  {RC_VU_MADD, RC_VU_BC_Q},   {RC_VU_ADD, RC_VU_BC_I},  {RC_VU_MADD, RC_VU_BC_I},
		    {RC_VU_SUB, RC_VU_BC_Q},  {RC_VU_MSUB, RC_VU_BC_Q},   {RC_VU_SUB, RC_VU_BC_I},  {RC_VU_MSUB, RC_VU_BC_I},
		    {RC_VU_ADD, RC_VU_BC_NONE}, {RC_VU_MADD, RC_VU_BC_NONE}, {RC_VU_MUL, RC_VU_BC_NONE}, {0xff, 0},
		    {RC_VU_SUB, RC_VU_BC_NONE}, {RC_VU_MSUB, RC_VU_BC_NONE}, {RC_VU_MSUB, RC_VU_BC_OP}, {0xff, 0}};
		const F f = t[op - 0x1c];
		if (f.kind == 0xff) return {0, 0, 0, 0};
		return {1, f.kind, fdv, f.bc};
	}
	if (op < 0x3c) return {0, 0, 0, 0};
	const uint32_t row = (c >> 6) & 0x1fu, col = op & 3u, sel = row * 4u + col;
	const uint8_t A = RC_VU_TO_ACC;
	if (row < 4) {
		static constexpr uint8_t kinds[4] = {RC_VU_ADD, RC_VU_SUB, RC_VU_MADD, RC_VU_MSUB};
		return {1, kinds[row], A, uint8_t(col)};
	}
	switch (sel) {
	case 24: case 25: case 26: case 27: return {1, RC_VU_MUL, A, uint8_t(col)};  // MULAbc
	case 28: return {1, RC_VU_MUL, A, RC_VU_BC_Q};                               // MULAq
	case 30: return {1, RC_VU_MUL, A, RC_VU_BC_I};                               // MULAi
	case 32: return {1, RC_VU_ADD, A, RC_VU_BC_Q};
	case 33: return {1, RC_VU_MADD, A, RC_VU_BC_Q};
	case 34: return {1, RC_VU_ADD, A, RC_VU_BC_I};
	case 35: return {1, RC_VU_MADD, A, RC_VU_BC_I};
	case 36: return {1, RC_VU_SUB, A, RC_VU_BC_Q};
	case 37: return {1, RC_VU_MSUB, A, RC_VU_BC_Q};
	case 38: return {1, RC_VU_SUB, A, RC_VU_BC_I};
	case 39: return {1, RC_VU_MSUB, A, RC_VU_BC_I};
	case 40: return {1, RC_VU_ADD, A, RC_VU_BC_NONE};   // ADDA
	case 41: return {1, RC_VU_MADD, A, RC_VU_BC_NONE};  // MADDA
	case 42: return {1, RC_VU_MUL, A, RC_VU_BC_NONE};   // MULA
	case 44: return {1, RC_VU_SUB, A, RC_VU_BC_NONE};   // SUBA
	case 45: return {1, RC_VU_MSUB, A, RC_VU_BC_NONE};  // MSUBA
	case 46: return {1, RC_VU_MUL, A, RC_VU_BC_OP};     // OPMULA
	case 47: return {2, 0, 0, 0};                       // NOP
	default: return {0, 0, 0, 0};
	}
}

// Decoded::bits
constexpr uint8_t kE = 1, kD = 2, kT = 4, kIbit = 8, kUpperNop = 16, kLowerNop = 32, kLowerBranch = 64;

// ---- Tier C arithmetic -----------------------------------------------------------------------
//
// float32x4 in the compiler's vector types (NEON on arm64, SSE on x86-64). The FMAC model's
// chop and flush are the host's round-toward-zero and flush-to-zero modes, set for the length of
// run() (FpModeGuard); an operand with exponent field 255 (an ordinary binade on the VU, Inf or
// NaN on the host) is clamped to +-FLT_MAX first, so no Inf or NaN is ever formed, and an
// overflow under round-toward-zero gives +-FLT_MAX, not Inf. MADD/MSUB round the product before
// the add (no fusing: fp contract off).
typedef uint32_t u32x4 __attribute__((vector_size(16)));
typedef float f32x4 __attribute__((vector_size(16)));
constexpr uint32_t kFltMax = 0x7F7FFFFFu;

inline u32x4 ld4(const rc_u128& v) {
	u32x4 r;
	std::memcpy(&r, &v, 16);
	return r;
}
inline void st4(rc_u128& v, u32x4 x) { std::memcpy(&v, &x, 16); }
inline u32x4 clamp4(u32x4 x) {
	const u32x4 m = (u32x4)((x & 0x7FFFFFFFu) > kFltMax);
	return (m & ((x & 0x80000000u) | kFltMax)) | (~m & x);
}
inline f32x4 asf(u32x4 x) {
	f32x4 r;
	std::memcpy(&r, &x, 16);
	return r;
}
inline u32x4 asu(f32x4 x) {
	u32x4 r;
	std::memcpy(&r, &x, 16);
	return r;
}
// The EE adder's alignment (rc_fpu_guard_mask, as rc_vu_fast_add4 applies it): the smaller
// operand keeps no bit below one guard bit under the larger one's ULP (only its sign from an
// exponent difference of 25 on). With that mask the exact sum chopped by round-toward-zero is
// the adder's word, so ADD/SUB/MADD/MSUB agree with Tier A wherever no operand or result leaves
// the normal range; without it a subtraction across exponents differs in the last bit.
inline f32x4 add_guarded(f32x4 fa, f32x4 fb, bool sub) {
	u32x4 a = asu(fa), b = asu(fb);
	const u32x4 ea = (a >> 23) & 0xFFu, eb = (b >> 23) & 0xFFu;
	typedef int32_t s32x4 __attribute__((vector_size(16)));
	const s32x4 diff = (s32x4)ea - (s32x4)eb;
	const u32x4 ones = {~0u, ~0u, ~0u, ~0u};
	const s32x4 sb = (diff - 1) & ~((diff - 1) >> 31), sa = (-diff - 1) & ~((-diff - 1) >> 31);
	const u32x4 far_b = (u32x4)(diff >= 25), far_a = (u32x4)(diff <= -25);
	const u32x4 mb = (far_b & 0x80000000u) | (~far_b & (ones << ((u32x4)sb & 31u)));
	const u32x4 ma = (far_a & 0x80000000u) | (~far_a & (ones << ((u32x4)sa & 31u)));
	a &= ma;
	b &= mb;
	return sub ? asf(a) - asf(b) : asf(a) + asf(b);
}
inline uint32_t clamp1(uint32_t x) { return (x & 0x7FFFFFFFu) > kFltMax ? (x & 0x80000000u) | kFltMax : x; }
inline float f1(uint32_t x) {
	float f;
	std::memcpy(&f, &x, 4);
	return f;
}
inline uint32_t u1(float f) {
	uint32_t x;
	std::memcpy(&x, &f, 4);
	return x;
}

// The host's floating-point control register (FPCR on arm64, MXCSR on x86-64).
inline uint64_t fp_mode_read() {
	uint64_t v = 0;
#if defined(__aarch64__)
	__asm__ __volatile__("mrs %0, fpcr" : "=r"(v) : : "memory");
#elif defined(__x86_64__)
	uint32_t m;
	__asm__ __volatile__("stmxcsr %0" : "=m"(m) : : "memory");
	v = m;
#endif
	return v;
}
inline void fp_mode_write(uint64_t v) {
#if defined(__aarch64__)
	__asm__ __volatile__("msr fpcr, %0" : : "r"(v) : "memory");
#elif defined(__x86_64__)
	uint32_t m = uint32_t(v);
	__asm__ __volatile__("ldmxcsr %0" : : "m"(m) : "memory");
#else
	(void)v;
#endif
}
// The mode Tier C runs in: round toward zero, denormals flushed (inputs and outputs).
inline uint64_t fp_mode_tier_c(uint64_t host) {
#if defined(__aarch64__)
	return host | (3ull << 22) | (1ull << 24);  // RMode = RZ, FZ
#elif defined(__x86_64__)
	return host | (3u << 13) | (1u << 15) | (1u << 6);  // RC = toward zero, FTZ, DAZ
#else
	return host;
#endif
}

}  // namespace

Vu1::Vu1(VuHost& host, uint8_t* micro, uint8_t* data, uint32_t mem_size, RcEe* regs)
    : host_(&host), micro_(micro), data_(data), mask_(mem_size - 1u), ee_(regs) {
	if (mem_size < kVu0MemSize || mem_size > kMemSize || (mem_size & mask_)) mask_ = kMemSize - 1u;
	if (!micro_) {
		own_micro_.assign(mask_ + 1u, 0);
		micro_ = own_micro_.data();
	}
	if (!data_) {
		own_data_.assign(mask_ + 1u, 0);
		data_ = own_data_.data();
	}
	if (!ee_) {
		own_ee_.resize(1);
		ee_ = own_ee_.data();
	}
	pkt_.reserve(0x400);
	dec_.resize((mask_ + 1u) / 8u);
	reset();
}

void Vu1::reset() {
	std::memset(&ee_->vu0, 0, sizeof ee_->vu0);
	rc_vu_set_lane(&ee_->vu0.vf[0], 3, kOne);  // VF0 = (0, 0, 0, 1)
	ee_->vu0.vi[vi::kR] = kOne;
	running_ = false;
	branch_ = 0;
	branchpc_ = delaypc_ = 0;
	delay_taken_ = false;
	ebit_ = 0;
	q_pending_ = q_left_ = q_status_ = 0;
	p_pending_ = p_left_ = 0;
	stop_ = Stop::Idle;
	stats_ = {};
	pend_ = {};
}

void Vu1::set_tier(Tier t) {
	flush_flags();
	tier_ = t;
}

// Tier C: MAC and STATUS from the last flag-setting FMAC (VU_MAC_UPDATE, VU_STAT_UPDATE as
// rc_vu0_fmac computes them, from the result words alone): Z and S per selected lane, O for a
// lane at +-FLT_MAX (the clamp), no U (a flushed result is an exact zero here); STATUS's cause
// nibble replaced, the sticky field ORed with it. MAC/STATUS of earlier FMACs that nobody read
// are not accumulated into the sticky field (README.md Tier C).
void Vu1::flush_flags() {
	if (!pend_.valid) return;
	pend_.valid = false;
	uint32_t mac = 0;
	for (unsigned l = 0; l < 4; ++l) {
		if (!rc_vu_dest(pend_.dest, l)) continue;
		const uint32_t w = pend_.w[l], a = w & 0x7FFFFFFFu;
		uint32_t nib = a == 0 ? 0x0001u : a == kFltMax ? 0x1000u : 0u;
		if (w & 0x80000000u) nib |= 0x0010u;
		mac |= nib << (3u - l);
	}
	const uint32_t cause = ((mac & 0x000Fu) ? 1u : 0u) | ((mac & 0x00F0u) ? 2u : 0u) | ((mac & 0xF000u) ? 8u : 0u);
	const uint32_t sticky = cause | pend_.stk[0] | pend_.stk[1] | pend_.stk[2] | pend_.stk[3];
	std::memset(pend_.stk, 0, sizeof pend_.stk);
	RcVu0& r = ee_->vu0;
	r.vi[vi::kMac] = mac;
	r.vi[vi::kStatus] = (r.vi[vi::kStatus] & 0xFF0u) | cause | (sticky << 6);
}

void Vu1::fmac_c(uint32_t kind, uint32_t dest, uint32_t to, uint32_t fsr, uint32_t ftr, uint32_t bc) {
	RcVu0& r = ee_->vu0;
	u32x4 a = ld4(r.vf[fsr]), b = ld4(r.vf[ftr]);
	if (bc == RC_VU_BC_OP) {
		a = u32x4{a[1], a[2], a[0], a[3]};
		b = u32x4{b[2], b[0], b[1], 0u};
	} else if (bc != RC_VU_BC_NONE) {
		const uint32_t v = bc == RC_VU_BC_I ? r.vi[vi::kI] : bc == RC_VU_BC_Q ? r.vi[vi::kQ] : b[bc & 3u];
		b = u32x4{v, v, v, v};
	}
	const f32x4 fa = asf(clamp4(a)), fb = asf(clamp4(b));
	f32x4 x;
	switch (kind) {
	case RC_VU_ADD: x = add_guarded(fa, fb, false); break;
	case RC_VU_SUB: x = add_guarded(fa, fb, true); break;
	case RC_VU_MUL: x = fa * fb; break;
	default: {
		const f32x4 p = fa * fb, acc = asf(clamp4(ld4(r.acc)));
		x = add_guarded(acc, p, kind == RC_VU_MSUB);
		break;
	}
	}
	const u32x4 out = asu(x);
	const u32x4 sel = (u32x4)((u32x4{dest >> 3, dest >> 2, dest >> 1, dest} & 1u) != 0u);
	if (to != 0u) {
		rc_u128& t = to == RC_VU_TO_ACC ? r.acc : r.vf[to & 31u];
		st4(t, (sel & out) | (~sel & ld4(t)));
	}
	// The cause bits of this FMAC per selected lane (Z 1, S 2, O 8), ORed into the sticky input.
	const u32x4 mag = out & 0x7FFFFFFFu;
	const u32x4 cause = ((u32x4)(mag == 0u) & 1u) | ((out >> 31) << 1) | ((u32x4)(mag == kFltMax) & 8u);
	u32x4 stk;
	std::memcpy(&stk, pend_.stk, 16);
	stk |= sel & cause;
	std::memcpy(pend_.stk, &stk, 16);
	std::memcpy(pend_.w, &out, 16);
	pend_.dest = dest;
	pend_.valid = true;
}

// Tier C DIV, SQRT, RSQRT: host divide and root under the guard's modes; the D/I flags and the
// zero-divisor result as rc_vu0_fdiv, with +-FLT_MAX in place of 0x7FFFFFFF.
void Vu1::fdiv_c(uint32_t kind, uint32_t fsr, uint32_t fsf_, uint32_t ftr, uint32_t ftf_) {
	RcVu0& r = ee_->vu0;
	const uint32_t a = clamp1(lane(r.vf[fsr], fsf_)), b = clamp1(lane(r.vf[ftr], ftf_));
	uint32_t di = 0u, q;
	if (kind != RC_VU_DIV && (b & 0x80000000u)) di = 0x10u;
	if (kind == RC_VU_SQRT) {
		q = u1(__builtin_sqrtf(f1(b & 0x7FFFFFFFu)));
	} else if ((b & 0x7F800000u) == 0u) {
		di |= (a & 0x7F800000u) == 0u ? 0x10u : 0x20u;
		q = ((kind == RC_VU_DIV ? a ^ b : a) & 0x80000000u) | kFltMax;
	} else {
		const float d = kind == RC_VU_DIV ? f1(b) : __builtin_sqrtf(f1(b & 0x7FFFFFFFu));
		q = u1(f1(a) / d);
	}
	q_pending_ = q;
	q_status_ = di;
}

void Vu1::start(uint32_t pc) {
	if (pc != kContinue) ee_->vu0.vi[vi::kTpc] = (pc * 8u) & mask_;
	running_ = true;
	stop_ = Stop::Idle;
	ebit_ = 0;
	branch_ = 0;
	delay_taken_ = false;
}

// Q and P completion [I: ARMSX2's _vuTestPipes writes VI[REG_Q] / VI[REG_P] once the FDIV / EFU
// pipeline's cycle count has passed, VUops.cpp:330-420].
void Vu1::finish_q() {
	if (!q_left_) return;
	q_left_ = 0;
	flush_flags();
	ee_->vu0.vi[vi::kQ] = q_pending_;
	ee_->vu0.vi[vi::kStatus] = (ee_->vu0.vi[vi::kStatus] & 0xFCFu) | q_status_ | (q_status_ << 6);
}
void Vu1::finish_p() {
	if (!p_left_) return;
	p_left_ = 0;
	ee_->vu0.vi[vi::kP] = p_pending_;
}
void Vu1::tick(uint32_t n) {
	stats_.cycles += n;
	if (q_left_) {
		if (q_left_ <= n) finish_q(); else q_left_ -= n;
	}
	if (p_left_) {
		if (p_left_ <= n) finish_p(); else p_left_ -= n;
	}
}

Stop Vu1::run(uint64_t max_cycles) {
	if (!running_) return Stop::Idle;
	const uint64_t end = stats_.cycles + max_cycles;
	if (tier_ == Tier::C) {
		// Tier C's mode only while VU code runs: the host's own mode is back for every call
		// out (XGKICK draws on SoftGs, whose float math needs round-to-nearest) and on return.
		fp_host_ = fp_mode_read();
		fp_on_ = true;
		fp_mode_write(fp_mode_tier_c(fp_host_));
		while (running_ && stats_.cycles < end) exec_pair();
		fp_mode_write(fp_host_);
		fp_on_ = false;
	} else {
		while (running_ && stats_.cycles < end) exec_pair();
	}
	flush_flags();  // Tier C: MAC/STATUS are current whenever run() returns
	return running_ ? Stop::Budget : stop_;
}

void Vu1::aot_xgkick(RcVu1Aot* s, uint32_t qaddr) { static_cast<Vu1*>(s->host)->xgkick(qaddr); }
uint32_t Vu1::aot_xtop(RcVu1Aot* s) { return static_cast<Vu1*>(s->host)->host_->vif_top(); }
uint32_t Vu1::aot_xitop(RcVu1Aot* s) { return static_cast<Vu1*>(s->host)->host_->vif_itop(); }

// VU AOT: the generated function takes the interpreter's pipeline state (Q, P, the deferred
// flags) and gives it back, so either can continue the other at a pair boundary.
void Vu1::aot_state(RcVu1Aot& s) {
	std::memset(&s, 0, sizeof s);
	s.ee = ee_;
	s.data = data_;
	s.host = this;
	s.xgkick = &Vu1::aot_xgkick;
	s.xtop = &Vu1::aot_xtop;
	s.xitop = &Vu1::aot_xitop;
	save_pipe(s);
}

void Vu1::save_pipe(RcVu1Aot& s) const {
	s.cycles = stats_.cycles;
	s.pairs = stats_.pairs;
	s.q_stalls = stats_.q_stalls;
	s.p_stalls = stats_.p_stalls;
	s.q_pending = q_pending_;
	s.q_left = q_left_;
	s.q_status = q_status_;
	s.p_pending = p_pending_;
	s.p_left = p_left_;
	std::memcpy(s.pend.w, pend_.w, sizeof s.pend.w);
	std::memcpy(s.pend.stk, pend_.stk, sizeof s.pend.stk);
	s.pend.dest = pend_.dest;
	s.pend.valid = pend_.valid ? 1u : 0u;
}

void Vu1::load_pipe(const RcVu1Aot& s) {
	stats_.cycles = s.cycles;
	stats_.pairs = s.pairs;
	stats_.q_stalls = s.q_stalls;
	stats_.p_stalls = s.p_stalls;
	q_pending_ = s.q_pending;
	q_left_ = s.q_left;
	q_status_ = s.q_status;
	p_pending_ = s.p_pending;
	p_left_ = s.p_left;
	std::memcpy(pend_.w, s.pend.w, sizeof s.pend.w);
	std::memcpy(pend_.stk, s.pend.stk, sizeof s.pend.stk);
	pend_.dest = s.pend.dest;
	pend_.valid = s.pend.valid != 0;
}

uint64_t Vu1::fp_mode_enter() {
	const uint64_t prev = fp_mode_read();
	fp_mode_write(fp_mode_tier_c(prev));
	return prev;
}
void Vu1::fp_mode_leave(uint64_t previous) { fp_mode_write(previous); }

Stop Vu1::run_aot(RcVu1Fn fn, uint64_t max_cycles) {
	if (!running_) return Stop::Idle;
	RcVu1Aot s;
	aot_state(s);
	const uint64_t start = stats_.cycles;
	s.budget_end = start + max_cycles;
	++stats_.aot_runs;
	fp_host_ = fp_mode_read();
	fp_on_ = true;
	fp_mode_write(fp_mode_tier_c(fp_host_));
	const int r = fn(&s);
	fp_mode_write(fp_host_);
	fp_on_ = false;
	load_pipe(s);
	branch_ = 0;
	ebit_ = 0;
	delay_taken_ = false;
	if (r == RC_VU1_END) {
		running_ = false;
		stop_ = Stop::Ebit;
		flush_flags();
		return Stop::Ebit;
	}
	++stats_.aot_exits;
	const uint64_t used = stats_.cycles - start;
	return run(max_cycles > used ? max_cycles - used : 0);
}

Stop Vu1::run_aot_on(RcVu1Fn fn, RcVu1Aot& s, uint64_t max_cycles) {
	if (!running_) return Stop::Idle;
	const uint64_t start = s.cycles;
	s.budget_end = start + max_cycles;
	++stats_.aot_runs;
	const int r = fn(&s);
	branch_ = 0;
	ebit_ = 0;
	delay_taken_ = false;
	if (r == RC_VU1_END) {
		running_ = false;
		stop_ = Stop::Ebit;
		rc_vu1_flush_flags(&s);
		return Stop::Ebit;
	}
	++stats_.aot_exits;
	const uint64_t used = s.cycles - start;
	return run_on(s, max_cycles > used ? max_cycles - used : 0);
}

Stop Vu1::run_on(RcVu1Aot& s, uint64_t max_cycles) {
	load_pipe(s);
	const Stop why = run(max_cycles);
	save_pipe(s);
	return why;
}

void Vu1::branch_to(uint32_t bpc) {  // _setBranch [V VUops.cpp:1530-1543]
	if (branch_ == 1) {
		delaypc_ = bpc;
		delay_taken_ = true;
	} else {
		branch_ = 2;
		branchpc_ = bpc;
	}
}

// The decode cache: one entry per pair, filled on first use and refilled when the pair's code
// words differ from the cached ones (an MPG upload, or the EE writing micro memory), so a pair
// is decoded once per upload and exec_pair only compares two words.
const Vu1::Decoded& Vu1::decoded(uint32_t pc) {
	uint32_t lo, hi;
	std::memcpy(&lo, micro_ + pc, 4);
	std::memcpy(&hi, micro_ + pc + 4, 4);
	Decoded& d = dec_[pc >> 3];
	if (d.valid && d.lo == lo && d.hi == hi) return d;
	++stats_.decodes;
	d = Decoded{};
	d.lo = lo;
	d.hi = hi;
	d.valid = true;
	if (hi & 0x40000000u) d.bits |= kE;
	if (hi & 0x10000000u) d.bits |= kD;
	if (hi & 0x08000000u) d.bits |= kT;
	if (hi & 0x80000000u) d.bits |= kIbit;
	// Upper NOP (FD row 0x0b, column 3; the D/T/E/M bits aside) and lower NOP (MOVE with an
	// empty dest) write nothing, so such a pair needs no merge.
	if ((hi & 0x7ffu) == 0x2ffu) d.bits |= kUpperNop;
	if ((lo & 0xfe0007ffu) == 0x8000033cu && ((lo >> 21) & 15u) == 0u) d.bits |= kLowerNop;
	const uint32_t op7 = lo >> 25;
	if (op7 >= 0x20 && op7 <= 0x2f) d.bits |= kLowerBranch;
	const UClass u = classify_upper(hi);
	d.utype = u.type;
	d.kind = u.kind;
	d.to = u.to;
	d.bc = u.bc;
	d.dest = uint8_t(dest(hi));
	d.fs = uint8_t(fs(hi));
	d.ft = uint8_t(ft(hi));
	d.wd = uint8_t(fd(hi));
	d.wt = uint8_t(ft(hi));
	return d;
}

void Vu1::upper_dec(const Decoded& d, uint32_t code) {
	if (d.utype == 1) {
		if (tier_ == Tier::C) fmac_c(d.kind, d.dest, d.to, d.fs, d.ft, d.bc);
		else rc_vu0_fmac(ee_, d.kind, d.dest, d.to, d.fs, d.ft, d.bc);
	} else if (d.utype == 0) {
		upper(code);
	}
}

// One instruction pair [V VU1microInterp.cpp:37-218, _vu1Exec].
void Vu1::exec_pair() {
	RcVu0& r = ee_->vu0;
	const uint32_t pc = r.vi[vi::kTpc] & (mask_ & ~7u);
	const Decoded& d = decoded(pc);
	const uint32_t lo = d.lo, hi = d.hi;
	r.vi[vi::kTpc] = (pc + 8u) & mask_;
	++stats_.pairs;

	bool stopbit = false;
	Stop why = Stop::Ebit;
	if (d.bits & kE) ebit_ = 2;                                       // E [V :47-50]
	if ((d.bits & kD) && de_) { stopbit = true; why = Stop::Dbit; }  // D [V :51-59]
	if ((d.bits & kT) && te_) { stopbit = true; why = Stop::Tbit; }  // T [V :60-68]
	// M (bit 29) and the upper word's remaining control bits have no effect here: M is VU0's
	// interlock with COP2 [T]; VU1 ignores it (README.md).

	bool lower_is_branch = false;
	const bool upper_nop = d.bits & kUpperNop;
	const bool lower_nop = d.bits & kLowerNop;
	if (d.bits & kIbit) {
		// I bit: the lower word is the immediate, loaded into I after the upper op ran [V :78-91].
		upper_dec(d, hi);
		r.vi[vi::kI] = lo;
	} else if (upper_nop || lower_nop) {
		if (!upper_nop) upper_dec(d, hi);
		if (!lower_nop) {
			lower_is_branch = d.bits & kLowerBranch;
			lower(lo);
		}
	} else {
		// Both halves read the registers as they were before the pair [V :92-160]: run the
		// upper op, then the lower one on the old state, and merge; where both write the same
		// register the upper result wins (ARMSX2 then drops the lower op, `discard`). An upper
		// op writes at most VF[fd] or VF[ft] (ABS, ITOF, FTOI), ACC, MAC, STATUS and CLIP
		// (rc_helpers/vu0.h), so only those are kept aside, not the whole register file. An
		// upper write to VF0 is dropped, as before. Tier C's deferred flags are kept aside the
		// same way: the lower op sees the flags from before the pair.
		const uint32_t wd = d.wd, wt = d.wt;
		const rc_u128 old_d = r.vf[wd], old_t = r.vf[wt], old_acc = r.acc;
		const uint32_t old_st = r.vi[vi::kStatus], old_mac = r.vi[vi::kMac], old_clip = r.vi[vi::kClip];
		const PendingFlags old_pend = pend_;
		pend_ = PendingFlags{};
		upper_dec(d, hi);
		const PendingFlags new_pend = pend_;
		pend_ = old_pend;
		const rc_u128 new_d = r.vf[wd], new_t = r.vf[wt], new_acc = r.acc;
		const uint32_t new_st = r.vi[vi::kStatus], new_mac = r.vi[vi::kMac], new_clip = r.vi[vi::kClip];
		r.vf[wt] = old_t;
		r.vf[wd] = old_d;
		r.acc = old_acc;
		r.vi[vi::kStatus] = old_st;
		r.vi[vi::kMac] = old_mac;
		r.vi[vi::kClip] = old_clip;
		lower_is_branch = d.bits & kLowerBranch;
		lower(lo);
		auto differs = [](const rc_u128& x, const rc_u128& y) { return x.lo != y.lo || x.hi != y.hi; };
		if (wd && differs(new_d, old_d)) r.vf[wd] = new_d;
		if (wt && differs(new_t, old_t)) r.vf[wt] = new_t;
		if (differs(new_acc, old_acc)) r.acc = new_acc;
		if (new_st != old_st) r.vi[vi::kStatus] = new_st;
		if (new_mac != old_mac) r.vi[vi::kMac] = new_mac;
		if (new_clip != old_clip) r.vi[vi::kClip] = new_clip;
		if (new_pend.valid) {  // the upper FMAC's flags win; the sticky inputs of both add up
			uint32_t stk[4];
			for (unsigned l = 0; l < 4; ++l) stk[l] = pend_.stk[l] | new_pend.stk[l];
			pend_ = new_pend;
			std::memcpy(pend_.stk, stk, sizeof stk);
		}
	}
	if (!running_) return;  // an unknown opcode stopped the program
	tick(1);

	if (stopbit) ebit_ = (ebit_ == 0 && lower_is_branch) ? 2 : 1;  // [V :178-182]
	if (branch_ > 0 && branch_-- == 1) {                                // [V :184-198]
		r.vi[vi::kTpc] = branchpc_;
		if (delay_taken_) {
			branch_ = 1;
			branchpc_ = delaypc_;
			delay_taken_ = false;
		}
	}
	if (ebit_ > 0 && ebit_-- == 1) {  // [V :200-216]: the end flushes Q and P
		finish_q();
		finish_p();
		running_ = false;
		stop_ = stopbit ? why : Stop::Ebit;
		if (stopbit) {
			if (fp_on_) fp_mode_write(fp_host_);
			host_->interrupt(why == Stop::Tbit);
			if (fp_on_) fp_mode_write(fp_mode_tier_c(fp_host_));
		}
	}
}

// The upper word [V VUops.cpp:3769-3929, _UPPER_OPCODE and _UPPER_FD_xx tables].
void Vu1::upper(uint32_t c) {
	RcEe* e = ee_;
	const uint32_t op = c & 0x3fu, d = dest(c);
	const UClass u = classify_upper(c);
	if (u.type == 1) {
		if (tier_ == Tier::C) fmac_c(u.kind, d, u.to, fs(c), ft(c), u.bc);
		else rc_vu0_fmac(e, u.kind, d, u.to, fs(c), ft(c), u.bc);
		return;
	}
	if (u.type == 2) return;  // NOP
	if (op < 0x1c) {  // MAX (group 4) and MINI (group 5) bc
		const uint32_t grp = op >> 2, bc = op & 3u;
		if (fd(c)) rc_vu0_minmax(e, grp == 4 ? 1u : 0u, d, fd(c), fs(c), ft(c), bc);
		return;
	}
	switch (op) {
	case 0x1d: if (fd(c)) rc_vu0_minmax(e, 1, d, fd(c), fs(c), ft(c), RC_VU_BC_I); return;     // MAXi
	case 0x1f: if (fd(c)) rc_vu0_minmax(e, 0, d, fd(c), fs(c), ft(c), RC_VU_BC_I); return;     // MINIi
	case 0x2b: if (fd(c)) rc_vu0_minmax(e, 1, d, fd(c), fs(c), ft(c), RC_VU_BC_NONE); return;  // MAX
	case 0x2f: if (fd(c)) rc_vu0_minmax(e, 0, d, fd(c), fs(c), ft(c), RC_VU_BC_NONE); return;  // MINI
	default: break;
	}
	if (op >= 0x3c) {
		// The FD tables: index (code >> 6) & 0x1f, column op & 3.
		const uint32_t row = (c >> 6) & 0x1fu, col = op & 3u, sel = row * 4u + col;
		switch (sel) {
		case 16: case 17: case 18: case 19:    // ITOF0/4/12/15
		case 20: case 21: case 22: case 23: {  // FTOI0/4/12/15
			static constexpr uint32_t ks[4] = {0, 4, 12, 15};
			if (ft(c)) rc_vu0_cvt(e, sel >= 20 ? 1u : 0u, ks[col], d, ft(c), fs(c));
			return;
		}
		case 29: if (ft(c)) rc_vabs(e, ft(c), fs(c), d); return;  // ABS
		case 31: rc_vclip(e, fs(c), ft(c)); return;  // CLIP
		default: break;
		}
	}
	running_ = false;
	stop_ = Stop::Unknown;
}

void Vu1::xgkick(uint32_t qaddr) {
	// The packet's extent: GIF tags from VI[is] * 16 up to the EOP tag's data, wrapping at
	// 16 KiB [V VUops.cpp:2067-2086, 1976-2065 (GetGSPacketSize)]. Bounded to the memory size
	// (VU0, which has no XGKICK on the hardware, reads its own 4 KiB with that wrap).
	std::vector<rt::gif::Qword>& pkt = pkt_;
	pkt.clear();
	const uint32_t qm = mask_ >> 4;
	uint32_t a = qaddr & qm;
	for (uint32_t guard = 0; guard <= qm;) {
		rt::gif::Qword tag;
		std::memcpy(&tag, data_ + a * 16u, 16);
		pkt.push_back(tag);
		a = (a + 1u) & qm;
		++guard;
		const uint32_t nloop = uint32_t(tag.lo & 0x7fffu);
		const bool eop = (tag.lo >> 15) & 1u;
		const uint32_t flg = uint32_t((tag.lo >> 58) & 3u);
		uint32_t nreg = uint32_t(tag.lo >> 60);
		if (nreg == 0) nreg = 16;
		uint32_t q = flg == 0 ? nloop * nreg : flg == 1 ? (nloop * nreg + 1u) / 2u : nloop;
		for (; q && guard <= qm; --q, ++guard) {
			rt::gif::Qword w;
			std::memcpy(&w, data_ + a * 16u, 16);
			pkt.push_back(w);
			a = (a + 1u) & qm;
		}
		if (eop) break;
	}
	++stats_.xgkicks;
	if (fp_on_) fp_mode_write(fp_host_);
	host_->xgkick(pkt.data(), pkt.size());
	if (fp_on_) fp_mode_write(fp_mode_tier_c(fp_host_));
}

// The lower word [V VUops.cpp:3769-3868, _LOWER_OPCODE, LowerOP and LowerOP_T3_xx tables].
void Vu1::lower(uint32_t c) {
	RcEe* e = ee_;
	RcVu0& r = ee_->vu0;
	auto viw = [&](uint32_t i, uint32_t v) {
		if (i) r.vi[i] = (r.vi[i] & 0xffff0000u) | (v & 0xffffu);
	};
	auto vi16 = [&](uint32_t i) { return r.vi[i] & 0xffffu; };
	auto vis16 = [&](uint32_t i) { return int32_t(int16_t(uint16_t(r.vi[i]))); };
	auto load = [&](uint32_t t, uint32_t byte) {
		const uint32_t* p = mem32(byte);
		for (unsigned l = 0; l < 4; ++l)
			if (rc_vu_dest(dest(c), l)) rc_vu_set_lane(&r.vf[t], l, p[l]);
	};
	auto store = [&](uint32_t s, uint32_t byte) {
		uint32_t* p = mem32(byte);
		for (unsigned l = 0; l < 4; ++l)
			if (rc_vu_dest(dest(c), l)) p[l] = lane(r.vf[s], l);
	};
	auto iwstore = [&](uint32_t byte, uint32_t v) {
		uint32_t* p = mem32(byte);
		for (unsigned l = 0; l < 4; ++l)
			if (rc_vu_dest(dest(c), l)) p[l] = v & 0xffffu;
	};
	auto unknown = [&] {
		running_ = false;
		stop_ = Stop::Unknown;
	};
	auto efu = [&](uint32_t v, uint32_t lat) {
		if (p_left_) {  // a busy EFU stalls the new op [I: _vuTestLowerStalls, VUops.cpp:440-470]
			stats_.cycles += p_left_;
			stats_.p_stalls += p_left_;
			finish_p();
		}
		p_pending_ = v;
		p_left_ = lat;
	};
	const uint32_t op7 = c >> 25;
	const uint32_t s10 = uint32_t(int32_t(int16_t(uint16_t(((c & 0x400u) ? 0xfc00u : 0u) | (c & 0x3ffu)))));
	switch (op7) {
	case 0x00: if (ft(c)) load(ft(c), uint32_t(int32_t(s10) + vis16(is(c))) * 16u); return;  // LQ  [V :1214-1227]
	case 0x01: store(fs(c), uint32_t(int32_t(s10) + vis16(it(c))) * 16u); return;            // SQ  [V :1265-1274]
	case 0x04: {  // ILW [V :1302-1311]
		if (!it(c)) return;
		const uint32_t* p = mem32(uint32_t(int32_t(s10) + vis16(is(c))) * 16u);
		viw(it(c), p[rc_vu_ilw_offset(dest(c)) / 4u]);
		return;
	}
	case 0x05: iwstore(uint32_t(int32_t(s10) + vis16(is(c))) * 16u, vi16(it(c))); return;  // ISW [V :1313-1323]
	case 0x08: case 0x09: {  // IADDIU, ISUBIU: imm15 = bits 21-24 : bits 0-10
		const uint32_t imm = ((c >> 10) & 0x7800u) | (c & 0x7ffu);
		viw(it(c), op7 == 0x08 ? vi16(is(c)) + imm : vi16(is(c)) - imm);
		return;
	}
	case 0x14: case 0x15: case 0x16: case 0x17: case 0x18: case 0x1a: case 0x1b:
		// Tier C: FSEQ/FSSET/FSAND/FSOR and FMEQ/FMAND/FMOR read STATUS or MAC (FSSET keeps
		// STATUS bits 0-5), so the deferred flags are computed first; then the second switch.
		flush_flags();
		break;
	default: break;
	}
	switch (op7) {
	case 0x10: viw(1, (r.vi[vi::kClip] & 0xffffffu) == (c & 0xffffffu) ? 1u : 0u); return;  // FCEQ [V :1494-1500]
	case 0x11: r.vi[vi::kClip] = c & 0xffffffu; return;                                      // FCSET
	case 0x12: viw(1, (r.vi[vi::kClip] & c & 0xffffffu) ? 1u : 0u); return;                  // FCAND
	case 0x13: viw(1, ((r.vi[vi::kClip] | c) & 0xffffffu) == 0xffffffu ? 1u : 0u); return;   // FCOR
	case 0x14: case 0x15: case 0x16: case 0x17: {  // FSEQ FSSET FSAND FSOR [V :1416-1458]
		const uint32_t imm = (((c >> 21) & 1u) << 11) | (c & 0x7ffu);
		const uint32_t st = r.vi[vi::kStatus] & 0xfffu;
		if (op7 == 0x15) { r.vi[vi::kStatus] = (imm & 0xfc0u) | (r.vi[vi::kStatus] & 0x3fu); return; }
		if (!it(c)) return;
		viw(it(c), op7 == 0x14 ? (st == imm ? 1u : 0u) : op7 == 0x16 ? (st & imm) : (st | imm));
		return;
	}
	case 0x18: viw(it(c), (r.vi[vi::kMac] & 0xffffu) == vi16(is(c)) ? 1u : 0u); return;  // FMEQ
	case 0x1a: viw(it(c), vi16(is(c)) & r.vi[vi::kMac]); return;                          // FMAND
	case 0x1b: viw(it(c), vi16(is(c)) | (r.vi[vi::kMac] & 0xffffu)); return;              // FMOR
	case 0x1c: viw(it(c), r.vi[vi::kClip] & 0xfffu); return;                              // FCGET
	case 0x20: branch_to((tpc() + uint32_t(imm11(c) * 8)) & mask_); return;             // B [V :1524-1528]
	case 0x21: case 0x25: {  // BAL, JALR [V :1667-1703]: the link is the pair after the delay slot
		const uint32_t bpc = op7 == 0x21 ? (tpc() + uint32_t(imm11(c) * 8)) & mask_ : (vi16(is(c)) * 8u) & mask_;
		viw(it(c), branch_ == 1 ? (branchpc_ + 8u) / 8u : (tpc() + 8u) / 8u);
		branch_to(bpc);
		return;
	}
	case 0x24: branch_to((vi16(is(c)) * 8u) & mask_); return;  // JR
	case 0x28: case 0x29: case 0x2c: case 0x2d: case 0x2e: case 0x2f: {  // IBxx [V :1545-1665]
		const int32_t a = int16_t(uint16_t(r.vi[is(c)])), b = int16_t(uint16_t(r.vi[it(c)]));
		bool take = false;
		switch (op7) {
		case 0x28: take = a == b; break;
		case 0x29: take = a != b; break;
		case 0x2c: take = a < 0; break;
		case 0x2d: take = a > 0; break;
		case 0x2e: take = a <= 0; break;
		default: take = a >= 0; break;
		}
		if (take) branch_to((tpc() + uint32_t(imm11(c) * 8)) & mask_);
		return;
	}
	case 0x40: break;
	default: unknown(); return;
	}
	// LowerOP (0x40): bits 0-5; 0x3c-0x3f select T3 by bits 6-10.
	const uint32_t sub = c & 0x3fu;
	switch (sub) {
	case 0x30: viw(id(c), vi16(is(c)) + vi16(it(c))); return;  // IADD
	case 0x31: viw(id(c), vi16(is(c)) - vi16(it(c))); return;  // ISUB
	case 0x32: {                                               // IADDI: imm5 in bits 6-10
		const uint32_t imm5 = (c >> 6) & 31u;
		viw(it(c), vi16(is(c)) + uint32_t(int32_t(imm5 & 0x10u ? imm5 | 0xffffffe0u : imm5)));
		return;
	}
	case 0x34: viw(id(c), vi16(is(c)) & vi16(it(c))); return;  // IAND
	case 0x35: viw(id(c), vi16(is(c)) | vi16(it(c))); return;  // IOR
	default: break;
	}
	if (sub < 0x3c) { unknown(); return; }
	const uint32_t t3 = (((c >> 6) & 0x1fu) << 2) | (sub & 3u);
	switch (t3) {
	case 0x30: if (ft(c)) rc_vmove(e, ft(c), fs(c), dest(c)); return;   // MOVE
	case 0x31: if (ft(c)) rc_vmr32(e, ft(c), fs(c), dest(c)); return;   // MR32
	case 0x34: case 0x35: {                                             // LQI, SQI
		if (t3 == 0x34) {
			if (ft(c)) load(ft(c), vi16(is(c)) * 16u);
			viw(is(c), vi16(is(c)) + 1u);
		} else {
			store(fs(c), vi16(it(c)) * 16u);
			viw(it(c), vi16(it(c)) + 1u);
		}
		return;
	}
	case 0x36: case 0x37: {  // LQD, SQD: the decrement addresses even through VI0 [V :1229-1288]
		if (t3 == 0x36) {
			const uint32_t a = (vi16(is(c)) - 1u) & 0xffffu;
			viw(is(c), a);
			if (ft(c)) load(ft(c), a * 16u);
		} else {
			const uint32_t a = (vi16(it(c)) - 1u) & 0xffffu;
			viw(it(c), a);
			store(fs(c), a * 16u);
		}
		return;
	}
	case 0x38: case 0x39: case 0x3a: {  // DIV SQRT RSQRT: Q after 7 / 7 / 13 cycles [V :2489-2526]
		if (q_left_) {
			stats_.cycles += q_left_;
			stats_.q_stalls += q_left_;
			finish_q();
		}
		if (tier_ == Tier::C) {
			fdiv_c(t3 - 0x38u, fs(c), fsf(c), ft(c), ftf(c));
		} else {
			const uint32_t old_q = r.vi[vi::kQ], old_st = r.vi[vi::kStatus];
			rc_vu0_fdiv(e, t3 - 0x38u, fs(c), fsf(c), ft(c), ftf(c));
			q_pending_ = r.vi[vi::kQ];
			q_status_ = r.vi[vi::kStatus] & 0x30u;
			r.vi[vi::kQ] = old_q;
			r.vi[vi::kStatus] = old_st;
		}
		q_left_ = t3 == 0x3a ? 13u : 7u;
		return;
	}
	case 0x3b:  // WAITQ
		if (q_left_) {
			stats_.cycles += q_left_;
			stats_.q_stalls += q_left_;
			finish_q();
		}
		return;
	case 0x3c: rc_vmtir(e, it(c), fs(c), fsf(c)); return;                          // MTIR
	case 0x3d: if (ft(c)) rc_vmfir(e, ft(c), is(c), dest(c)); return;             // MFIR
	case 0x3e: {                                                                  // ILWR
		if (!it(c)) return;
		const uint32_t* p = mem32(vi16(is(c)) * 16u);
		viw(it(c), p[rc_vu_ilw_offset(dest(c)) / 4u]);
		return;
	}
	case 0x3f: iwstore(vi16(is(c)) * 16u, vi16(it(c))); return;  // ISWR
	case 0x40: if (ft(c)) rc_vrnext(e, ft(c), dest(c)); return;  // RNEXT
	case 0x41: if (ft(c)) rc_vrget(e, ft(c), dest(c)); return;   // RGET
	case 0x42: rc_vrinit(e, fs(c), fsf(c)); return;              // RINIT
	case 0x43: rc_vrxor(e, fs(c), fsf(c)); return;               // RXOR
	case 0x64:                                                   // MFP [V :1705-1714]
		if (ft(c))
			for (unsigned l = 0; l < 4; ++l)
				if (rc_vu_dest(dest(c), l)) rc_vu_set_lane(&r.vf[ft(c)], l, r.vi[vi::kP]);
		return;
	case 0x68: viw(it(c), host_->vif_top()); return;    // XTOP  [V :2088-2097]
	case 0x69: viw(it(c), host_->vif_itop()); return;   // XITOP [V :1965-1974]
	case 0x6c: xgkick(vi16(is(c))); return;            // XGKICK
	default: break;
	}
	// The EFU ops (P; values and latencies from rc_helpers/vu_efu.h).
	const rc_u128& v = r.vf[fs(c)];
	const uint32_t x = lane(v, 0), y = lane(v, 1), z = lane(v, 2), w = lane(v, 3), f = lane(v, fsf(c));
	if (tier_ == Tier::C) {
		// Tier C: the sums, roots and reciprocals as host float32 (the guard's modes; a zero
		// divisor gives +-FLT_MAX); EATAN, ESIN and EEXP keep the series below.
		const float fx = f1(clamp1(x)), fy = f1(clamp1(y)), fz = f1(clamp1(z)), fw = f1(clamp1(w));
		const float ff = f1(clamp1(f));
		auto rcp = [](float d) { return d == 0.0f ? u1(__builtin_copysignf(f1(kFltMax), d)) : u1(1.0f / d); };
		const float sq = fx * fx + fy * fy + fz * fz;
		switch (t3) {
		case 0x70: efu(u1(sq), 11); return;                                   // ESADD
		case 0x71: efu(rcp(sq), 18); return;                                  // ERSADD
		case 0x72: efu(u1(__builtin_sqrtf(sq)), 18); return;                  // ELENG
		case 0x73: efu(rcp(__builtin_sqrtf(sq)), 24); return;                 // ERLENG
		case 0x76: efu(u1(((fx + fy) + fz) + fw), 12); return;                // ESUM
		case 0x78: efu(u1(__builtin_sqrtf(__builtin_fabsf(ff))), 12); return;  // ESQRT
		case 0x79: efu(rcp(__builtin_sqrtf(__builtin_fabsf(ff))), 18); return; // ERSQRT
		case 0x7a: efu(rcp(ff), 12); return;                                  // ERCPR
		default: break;
		}
	}
	if (t3 == 0x7b) {  // WAITP
		if (p_left_) {
			stats_.cycles += p_left_;
			stats_.p_stalls += p_left_;
			finish_p();
		}
		return;
	}
	const uint32_t lat = rc_vu_efu_latency(t3);
	if (lat == 0u) {
		unknown();
		return;
	}
	efu(rc_vu_efu_model(t3, x, y, z, w, f), lat);
}

}  // namespace rt::vu
