// SPDX-License-Identifier: GPL-3.0-or-later
//
// rc-vucodegen: VU1 micro programs to C (N6). The semantics are
// rt_vu's (runtime/vu/src/vu.cpp, Tier C): the decode tables of VUops.cpp:3769-3929 at the
// ARMSX2, the pair rule (both halves read the registers from before the pair, the upper
// result wins), the I bit, the E bit and its delay slot, one delay slot per branch, Q and P with
// latency. What moves to translation time: the decode, the dispatch, the pair merge (an order of
// the two halves where the registers allow one, rt_vu's copy-and-compare merge where not) and
// the liveness of Tier C's deferred flag record.
#include "vucodegen.h"

#include <algorithm>
#include <cinttypes>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>

namespace rc::vu1 {
namespace {

// The unit's code address wrap: VU1 16 KiB, VU0 4 KiB (set per gen_function call).
thread_local uint32_t kMask = 0x3fffu;
// GenStyle::legacy_vi_compare for the function being generated (gen_function sets it).
thread_local bool kLegacyViCompare = false;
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

// rc_helpers/vu0.h constants (kept equal; the generated C uses the macros).
enum : uint8_t { kAdd = 0, kSub = 1, kMul = 2, kMadd = 3, kMsub = 4 };
enum : uint8_t { kBcI = 4, kBcQ = 5, kBcNone = 6, kBcOp = 7 };
constexpr uint8_t kToAcc = 32;

// Resources for the pair-order decision.
constexpr uint64_t kAcc = 1ull << 32, kClip = 1ull << 33, kQ = 1ull << 34, kI = 1ull << 35, kStat = 1ull << 36,
                   kMac = 1ull << 37, kPend = 1ull << 38;
constexpr uint64_t vf(uint32_t i) { return 1ull << (i & 31u); }

struct UClass {
	uint8_t type;  // 0 other, 1 FMAC, 2 NOP
	uint8_t kind, to, bc;
};

// vu.cpp classify_upper.
UClass classify_upper(uint32_t c) {
	const uint32_t op = c & 0x3fu;
	const uint8_t fdv = uint8_t(fd(c));
	if (op < 0x1c) {
		static constexpr uint8_t kinds[7] = {kAdd, kSub, kMadd, kMsub, 0xff, 0xff, kMul};
		const uint32_t grp = op >> 2;
		if (kinds[grp] == 0xff) return {0, 0, 0, 0};
		return {1, kinds[grp], fdv, uint8_t(op & 3u)};
	}
	if (op < 0x30) {
		struct F { uint8_t kind, bc; };
		static constexpr F t[20] = {
		    {kMul, kBcQ},  {0xff, 0},      {kMul, kBcI},  {0xff, 0},     {kAdd, kBcQ},    {kMadd, kBcQ},
		    {kAdd, kBcI},  {kMadd, kBcI},  {kSub, kBcQ},  {kMsub, kBcQ}, {kSub, kBcI},    {kMsub, kBcI},
		    {kAdd, kBcNone}, {kMadd, kBcNone}, {kMul, kBcNone}, {0xff, 0}, {kSub, kBcNone}, {kMsub, kBcNone},
		    {kMsub, kBcOp}, {0xff, 0}};
		const F f = t[op - 0x1c];
		if (f.kind == 0xff) return {0, 0, 0, 0};
		return {1, f.kind, fdv, f.bc};
	}
	if (op < 0x3c) return {0, 0, 0, 0};
	const uint32_t row = (c >> 6) & 0x1fu, col = op & 3u, sel = row * 4u + col;
	if (row < 4) {
		static constexpr uint8_t kinds[4] = {kAdd, kSub, kMadd, kMsub};
		return {1, kinds[row], kToAcc, uint8_t(col)};
	}
	switch (sel) {
	case 24: case 25: case 26: case 27: return {1, kMul, kToAcc, uint8_t(col)};
	case 28: return {1, kMul, kToAcc, kBcQ};
	case 30: return {1, kMul, kToAcc, kBcI};
	case 32: return {1, kAdd, kToAcc, kBcQ};
	case 33: return {1, kMadd, kToAcc, kBcQ};
	case 34: return {1, kAdd, kToAcc, kBcI};
	case 35: return {1, kMadd, kToAcc, kBcI};
	case 36: return {1, kSub, kToAcc, kBcQ};
	case 37: return {1, kMsub, kToAcc, kBcQ};
	case 38: return {1, kSub, kToAcc, kBcI};
	case 39: return {1, kMsub, kToAcc, kBcI};
	case 40: return {1, kAdd, kToAcc, kBcNone};
	case 41: return {1, kMadd, kToAcc, kBcNone};
	case 42: return {1, kMul, kToAcc, kBcNone};
	case 44: return {1, kSub, kToAcc, kBcNone};
	case 45: return {1, kMsub, kToAcc, kBcNone};
	case 46: return {1, kMul, kToAcc, kBcOp};
	case 47: return {2, 0, 0, 0};
	default: return {0, 0, 0, 0};
	}
}

std::string fmt(const char *f, ...) __attribute__((format(printf, 1, 2)));
std::string fmt(const char *f, ...) {
	char buf[512];
	va_list ap;
	va_start(ap, f);
	std::vsnprintf(buf, sizeof buf, f, ap);
	va_end(ap);
	return buf;
}

// One upper op: C text, reads and writes. ok = false for an undefined op.
struct Op {
	bool ok = true;
	bool fmac = false;
	std::string code;  // for an FMAC: "%s" stands where the liveness flag goes
	uint64_t rd = 0, wr = 0;
};

Op upper_op(uint32_t c) {
	Op o;
	const UClass u = classify_upper(c);
	const uint32_t op = c & 0x3fu, d = dest(c);
	if (u.type == 2) return o;
	if (u.type == 1) {
		o.fmac = true;
		o.rd = vf(fs(c)) | vf(ft(c));
		if (u.kind == kMadd || u.kind == kMsub) o.rd |= kAcc;
		if (u.bc == kBcI) o.rd |= kI;
		if (u.bc == kBcQ) o.rd |= kQ;
		if (u.to == kToAcc) o.wr |= kAcc;
		else if (u.to) o.wr |= vf(u.to);
		o.wr |= kPend;
		o.code = fmt("rc_vu1_fmac(s, %uu, %uu, %uu, %uu, %uu, %uu, ", u.kind, d, u.to, fs(c), ft(c), u.bc) + "%s);";
		return o;
	}
	auto minmax = [&](uint32_t ismax, uint32_t bc) {
		if (!fd(c)) return;
		o.rd = vf(fs(c)) | vf(ft(c)) | (bc == kBcI ? kI : 0);
		o.wr = vf(fd(c));
		o.code = fmt("rc_vu0_minmax(s->ee, %uu, %uu, %uu, %uu, %uu, %uu);", ismax, d, fd(c), fs(c), ft(c), bc);
	};
	if (op < 0x1c) {
		minmax((op >> 2) == 4 ? 1u : 0u, op & 3u);
		return o;
	}
	switch (op) {
	case 0x1d: minmax(1, kBcI); return o;
	case 0x1f: minmax(0, kBcI); return o;
	case 0x2b: minmax(1, kBcNone); return o;
	case 0x2f: minmax(0, kBcNone); return o;
	default: break;
	}
	if (op >= 0x3c) {
		const uint32_t row = (c >> 6) & 0x1fu, col = op & 3u, sel = row * 4u + col;
		static constexpr uint32_t ks[4] = {0, 4, 12, 15};
		if (sel >= 16 && sel <= 23) {
			if (ft(c)) {
				o.rd = vf(fs(c));
				o.wr = vf(ft(c));
				o.code = fmt("rc_vu0_cvt(s->ee, %uu, %uu, %uu, %uu, %uu);", sel >= 20 ? 1u : 0u, ks[col], d, ft(c), fs(c));
			}
			return o;
		}
		if (sel == 29) {
			if (ft(c)) {
				o.rd = vf(fs(c));
				o.wr = vf(ft(c));
				o.code = fmt("rc_vabs(s->ee, %uu, %uu, %uu);", ft(c), fs(c), d);
			}
			return o;
		}
		if (sel == 31) {
			o.rd = vf(fs(c)) | vf(ft(c)) | kClip;
			o.wr = kClip;
			o.code = fmt("rc_vclip(s->ee, %uu, %uu);", fs(c), ft(c));
			return o;
		}
	}
	o.ok = false;
	return o;
}

// One lower op. Branches leave their decision in the function's locals bt (taken) and jt (a
// register target).
enum class Br : uint8_t { None, Static, Cond, Reg };
struct LOp {
	bool ok = true;
	std::string code;
	uint64_t rd = 0, wr = 0;
	Br br = Br::None;
	bool link = false;     // BAL / JALR: pc + 16 is a return label
	uint32_t target = 0;   // Static / Cond
	bool reads_flags = false;  // FS* / FM*
	int div = -1;          // DIV 0, SQRT 1, RSQRT 2; 3 = WAITQ
};

LOp lower_op(uint32_t c, uint32_t pc, uint32_t qbusy) {
	LOp o;
	const uint32_t op7 = c >> 25, d = dest(c);
	const int32_t s10 = int32_t(int16_t(uint16_t(((c & 0x400u) ? 0xfc00u : 0u) | (c & 0x3ffu))));
	const uint32_t tpc = (pc + 8u) & kMask;
	auto addr = [&](uint32_t reg) { return fmt("((uint32_t)(%d + rc_vu1_vis16(s, %uu)) * 16u)", s10, reg); };
	auto flushing = [&] {
		o.reads_flags = true;
		o.rd |= kPend | kStat | kMac;
		o.wr |= kPend | kStat | kMac;
		o.code = "rc_vu1_flush_flags(s); ";
	};
	switch (op7) {
	case 0x00:
		if (ft(c)) {
			o.wr = vf(ft(c));
			o.code = fmt("rc_vu1_load(s, %uu, %uu, %s);", d, ft(c), addr(is(c)).c_str());
		}
		return o;
	case 0x01:
		o.rd = vf(fs(c));
		o.code = fmt("rc_vu1_store(s, %uu, %uu, %s);", d, fs(c), addr(it(c)).c_str());
		return o;
	case 0x04:
		if (it(c)) {
			o.code = fmt("rc_vu1_viw(s, %uu, rc_vu1_ilw(s, %s, %uu));", it(c), addr(is(c)).c_str(), d);
		}
		return o;
	case 0x05:
		o.code = fmt("rc_vu1_iwstore(s, %uu, %s, rc_vu1_vi16(s, %uu));", d, addr(is(c)).c_str(), it(c));
		return o;
	case 0x08: case 0x09: {
		const uint32_t imm = ((c >> 10) & 0x7800u) | (c & 0x7ffu);
		o.code = fmt("rc_vu1_viw(s, %uu, rc_vu1_vi16(s, %uu) %c %uu);", it(c), is(c), op7 == 0x08 ? '+' : '-', imm);
		return o;
	}
	case 0x10:
		o.rd = kClip;
		o.code = fmt("rc_vu1_viw(s, 1u, (s->ee->vu0.vi[RC_VU1_CLIP] & 0xffffffu) == %uu ? 1u : 0u);", c & 0xffffffu);
		return o;
	case 0x11:
		o.wr = kClip;
		o.code = fmt("s->ee->vu0.vi[RC_VU1_CLIP] = %uu;", c & 0xffffffu);
		return o;
	case 0x12:
		o.rd = kClip;
		o.code = fmt("rc_vu1_viw(s, 1u, (s->ee->vu0.vi[RC_VU1_CLIP] & %uu) ? 1u : 0u);", c & 0xffffffu);
		return o;
	case 0x13:
		o.rd = kClip;
		o.code = fmt("rc_vu1_viw(s, 1u, ((s->ee->vu0.vi[RC_VU1_CLIP] | %uu) & 0xffffffu) == 0xffffffu ? 1u : 0u);", c);
		return o;
	case 0x14: case 0x15: case 0x16: case 0x17: {
		flushing();
		const uint32_t imm = (((c >> 21) & 1u) << 11) | (c & 0x7ffu);
		if (op7 == 0x15) {
			o.code += fmt("s->ee->vu0.vi[RC_VU1_STATUS] = %uu | (s->ee->vu0.vi[RC_VU1_STATUS] & 0x3fu);", imm & 0xfc0u);
		} else if (it(c)) {
			const char *e = op7 == 0x14 ? "== %uu ? 1u : 0u" : op7 == 0x16 ? "& %uu" : "| %uu";
			o.code += fmt("rc_vu1_viw(s, %uu, (s->ee->vu0.vi[RC_VU1_STATUS] & 0xfffu) ", it(c)) + fmt(e, imm) + ");";
		}
		return o;
	}
	case 0x18:
		flushing();
		o.code += fmt("rc_vu1_viw(s, %uu, (s->ee->vu0.vi[RC_VU1_MAC] & 0xffffu) == rc_vu1_vi16(s, %uu) ? 1u : 0u);", it(c), is(c));
		return o;
	case 0x1a:
		flushing();
		o.code += fmt("rc_vu1_viw(s, %uu, rc_vu1_vi16(s, %uu) & s->ee->vu0.vi[RC_VU1_MAC]);", it(c), is(c));
		return o;
	case 0x1b:
		flushing();
		o.code += fmt("rc_vu1_viw(s, %uu, rc_vu1_vi16(s, %uu) | (s->ee->vu0.vi[RC_VU1_MAC] & 0xffffu));", it(c), is(c));
		return o;
	case 0x1c:
		o.rd = kClip;
		o.code = fmt("rc_vu1_viw(s, %uu, s->ee->vu0.vi[RC_VU1_CLIP] & 0xfffu);", it(c));
		return o;
	case 0x20:
		o.br = Br::Static;
		o.target = (tpc + uint32_t(imm11(c) * 8)) & kMask;
		return o;
	case 0x21:
		o.br = Br::Static;
		o.link = true;
		o.target = (tpc + uint32_t(imm11(c) * 8)) & kMask;
		o.code = fmt("rc_vu1_viw(s, %uu, %uu);", it(c), (tpc + 8u) / 8u);
		return o;
	case 0x24:
		o.br = Br::Reg;
		o.code = fmt("jt = (rc_vu1_vi16(s, %uu) * 8u) & %uu;", is(c), kMask);
		return o;
	case 0x25:
		o.br = Br::Reg;
		o.link = true;
		o.code = fmt("jt = (rc_vu1_vi16(s, %uu) * 8u) & %uu; rc_vu1_viw(s, %uu, %uu);", is(c), kMask, it(c), (tpc + 8u) / 8u);
		return o;
	case 0x28: case 0x29: case 0x2c: case 0x2d: case 0x2e: case 0x2f: {
		o.br = Br::Cond;
		o.target = (tpc + uint32_t(imm11(c) * 8)) & kMask;
		// The pre-N12b spelling (GenStyle::legacy_vi_compare) is the same operation.
		const char *vis = kLegacyViCompare ? "(int32_t)(int16_t)(uint16_t)s->ee->vu0.vi[%uu]" : "rc_vu1_vis16(s, %uu)";
		const std::string a = fmt(vis, is(c));
		const std::string b = fmt(vis, it(c));
		std::string e;
		switch (op7) {
		case 0x28: e = a + " == " + b; break;
		case 0x29: e = a + " != " + b; break;
		case 0x2c: e = a + " < 0"; break;
		case 0x2d: e = a + " > 0"; break;
		case 0x2e: e = a + " <= 0"; break;
		default: e = a + " >= 0"; break;
		}
		o.code = "bt = " + e + ";";
		return o;
	}
	case 0x40: break;
	default: o.ok = false; return o;
	}
	const uint32_t sub = c & 0x3fu;
	switch (sub) {
	case 0x30: o.code = fmt("rc_vu1_viw(s, %uu, rc_vu1_vi16(s, %uu) + rc_vu1_vi16(s, %uu));", id(c), is(c), it(c)); return o;
	case 0x31: o.code = fmt("rc_vu1_viw(s, %uu, rc_vu1_vi16(s, %uu) - rc_vu1_vi16(s, %uu));", id(c), is(c), it(c)); return o;
	case 0x32: {
		const uint32_t imm5 = (c >> 6) & 31u;
		const uint32_t ext = uint32_t(int32_t(imm5 & 0x10u ? imm5 | 0xffffffe0u : imm5));
		o.code = fmt("rc_vu1_viw(s, %uu, rc_vu1_vi16(s, %uu) + %uu);", it(c), is(c), ext);
		return o;
	}
	case 0x34: o.code = fmt("rc_vu1_viw(s, %uu, rc_vu1_vi16(s, %uu) & rc_vu1_vi16(s, %uu));", id(c), is(c), it(c)); return o;
	case 0x35: o.code = fmt("rc_vu1_viw(s, %uu, rc_vu1_vi16(s, %uu) | rc_vu1_vi16(s, %uu));", id(c), is(c), it(c)); return o;
	default: break;
	}
	if (sub < 0x3c) { o.ok = false; return o; }
	const uint32_t t3 = (((c >> 6) & 0x1fu) << 2) | (sub & 3u);
	switch (t3) {
	case 0x30: case 0x31:
		if (ft(c)) {
			o.rd = vf(fs(c));
			o.wr = vf(ft(c));
			o.code = fmt("%s(s->ee, %uu, %uu, %uu);", t3 == 0x30 ? "rc_vmove" : "rc_vmr32", ft(c), fs(c), d);
		}
		return o;
	case 0x34:
		if (ft(c)) {
			o.wr = vf(ft(c));
			o.code = fmt("rc_vu1_load(s, %uu, %uu, rc_vu1_vi16(s, %uu) * 16u); ", d, ft(c), is(c));
		}
		o.code += fmt("rc_vu1_viw(s, %uu, rc_vu1_vi16(s, %uu) + 1u);", is(c), is(c));
		return o;
	case 0x35:
		o.rd = vf(fs(c));
		o.code = fmt("rc_vu1_store(s, %uu, %uu, rc_vu1_vi16(s, %uu) * 16u); rc_vu1_viw(s, %uu, rc_vu1_vi16(s, %uu) + 1u);", d,
		             fs(c), it(c), it(c), it(c));
		return o;
	case 0x36:
		if (ft(c)) o.wr = vf(ft(c));
		o.code = fmt("{ const uint32_t a = (rc_vu1_vi16(s, %uu) - 1u) & 0xffffu; rc_vu1_viw(s, %uu, a);", is(c), is(c));
		if (ft(c)) o.code += fmt(" rc_vu1_load(s, %uu, %uu, a * 16u);", d, ft(c));
		o.code += " }";
		return o;
	case 0x37:
		o.rd = vf(fs(c));
		o.code = fmt("{ const uint32_t a = (rc_vu1_vi16(s, %uu) - 1u) & 0xffffu; rc_vu1_viw(s, %uu, a); rc_vu1_store(s, %uu, %uu, a * 16u); }",
		             it(c), it(c), d, fs(c));
		return o;
	case 0x38: case 0x39: case 0x3a: case 0x3b:
		o.div = int(t3 - 0x38u);
		if (t3 != 0x3b) o.rd = vf(fs(c)) | vf(ft(c));
		if (qbusy) {  // a divide may still be in flight: its completion writes Q, STATUS, flags
			o.rd |= kPend;
			o.wr |= kQ | kStat | kMac | kPend;
		}
		o.code = t3 == 0x3b ? std::string("rc_vu1_waitq(s);")
		                    : fmt("rc_vu1_fdiv(s, %uu, %uu, %uu, %uu, %uu);", t3 - 0x38u, fs(c), fsf(c), ft(c), ftf(c));
		return o;
	case 0x3c:
		o.rd = vf(fs(c));
		o.code = fmt("rc_vmtir(s->ee, %uu, %uu, %uu);", it(c), fs(c), fsf(c));
		return o;
	case 0x3d:
		if (ft(c)) {
			o.wr = vf(ft(c));
			o.code = fmt("rc_vmfir(s->ee, %uu, %uu, %uu);", ft(c), is(c), d);
		}
		return o;
	case 0x3e:
		if (it(c)) o.code = fmt("rc_vu1_viw(s, %uu, rc_vu1_ilw(s, rc_vu1_vi16(s, %uu) * 16u, %uu));", it(c), is(c), d);
		return o;
	case 0x3f:
		o.code = fmt("rc_vu1_iwstore(s, %uu, rc_vu1_vi16(s, %uu) * 16u, rc_vu1_vi16(s, %uu));", d, is(c), it(c));
		return o;
	case 0x40: case 0x41:
		if (ft(c)) {
			o.wr = vf(ft(c));
			o.code = fmt("%s(s->ee, %uu, %uu);", t3 == 0x40 ? "rc_vrnext" : "rc_vrget", ft(c), d);
		}
		return o;
	case 0x42: case 0x43:
		o.rd = vf(fs(c));
		o.code = fmt("%s(s->ee, %uu, %uu);", t3 == 0x42 ? "rc_vrinit" : "rc_vrxor", fs(c), fsf(c));
		return o;
	case 0x64:
		if (ft(c)) {
			o.wr = vf(ft(c));
			o.code = fmt("rc_vu1_mfp(s, %uu, %uu);", ft(c), d);
		}
		return o;
	case 0x68: o.code = fmt("rc_vu1_viw(s, %uu, s->xtop(s));", it(c)); return o;
	case 0x69: o.code = fmt("rc_vu1_viw(s, %uu, s->xitop(s));", it(c)); return o;
	case 0x6c: o.code = fmt("s->xgkick(s, rc_vu1_vi16(s, %uu));", is(c)); return o;
	case 0x7b: o.code = "rc_vu1_waitp(s);"; return o;
	case 0x70: case 0x71: case 0x72: case 0x73: case 0x74: case 0x75: case 0x76:
	case 0x78: case 0x79: case 0x7a: case 0x7c: case 0x7d: case 0x7e:
		o.rd = vf(fs(c));
		o.code = fmt("rc_vu1_efu(s, %uu, %uu, %uu);", t3, fs(c), fsf(c));
		return o;
	default: o.ok = false; return o;
	}
}

uint32_t word(const uint8_t *m, uint32_t a) {
	uint32_t w;
	std::memcpy(&w, m + (a & kMask), 4);
	return w;
}

bool is_branch_word(uint32_t hi, uint32_t lo) {
	if (hi & 0x80000000u) return false;  // I bit: the lower word is data
	const uint32_t op7 = lo >> 25;
	return op7 >= 0x20 && op7 <= 0x2f;
}

}  // namespace

uint64_t code_hash(const uint8_t *micro, const std::vector<uint16_t> &pcs) {
	uint64_t h = 0xcbf29ce484222325ull;
	for (uint16_t pc : pcs) {
		uint8_t b[10];
		b[0] = uint8_t(pc);
		b[1] = uint8_t(pc >> 8);
		std::memcpy(b + 2, micro + (pc & 0x3ff8u), 8);
		for (uint8_t x : b) {
			h ^= x;
			h *= 0x100000001b3ull;
		}
	}
	return h;
}

// The GPU form's spelling of an op's code (include/rc_vu1_gpu.h): the state is a value `s` (a
// reference in MSL, inout in HLSL) whose register file is s.r; the host callbacks are helpers.
static std::string gpu_spell(std::string c) {
	auto rep = [&c](const std::string &a, const std::string &b) {
		for (size_t at = c.find(a); at != std::string::npos; at = c.find(a, at + b.size())) c.replace(at, a.size(), b);
	};
	rep("s->ee->vu0.", "s.r.");
	rep("s->xgkick(s, ", "rc_vu1_xgkick(s, ");
	rep("s->xtop(s)", "rc_vu1_xtop(s)");
	rep("s->xitop(s)", "rc_vu1_xitop(s)");
	rep("s->ee", "s");
	rep("s->", "s.");
	return c;
}

GenFunction gen_function(const uint8_t *micro, uint32_t entry, int unit) { return gen_function(micro, entry, unit, false); }

GenFunction gen_function(const uint8_t *micro, uint32_t entry, int unit, bool gpu) {
	return gen_function(micro, entry, unit, gpu, GenStyle{});
}

GenFunction gen_function(const uint8_t *micro, uint32_t entry, int unit, bool gpu, const GenStyle &style) {
	GenFunction g;
	kMask = unit == 0 ? 0x0fffu : 0x3fffu;
	kLegacyViCompare = style.legacy_vi_compare && !gpu;
	entry &= kMask & ~7u;
	g.entry_pc = entry;
	auto fail = [&](uint32_t pc, const char *why) {
		g.ok = false;
		g.reason = fmt("pair 0x%04x: %s", pc, why);
		return g;
	};

	// Pass 1: reachability. kind per pair: 0 normal, 1 branch, 2 E bit; the pair after a branch
	// or E pair is its delay slot, emitted inline there.
	struct P {
		uint32_t hi, lo;
		int kind = 0;
		std::vector<uint32_t> succ;  // control successors after the pair (and its delay slot)
		bool emitted = false;        // reached as a block start (not only as a delay slot)
	};
	std::map<uint32_t, P> pairs;
	std::set<uint32_t> labels;  // goto targets other than straight fall-through
	std::map<uint32_t, int> preds;
	std::vector<uint32_t> work{entry};
	std::set<uint32_t> seen;
	labels.insert(entry);
	auto add_pair = [&](uint32_t pc) -> P & {
		P &p = pairs[pc];
		p.lo = word(micro, pc);
		p.hi = word(micro, pc + 4u);
		return p;
	};
	while (!work.empty()) {
		const uint32_t pc = work.back();
		work.pop_back();
		if (!seen.insert(pc).second) continue;
		P &p = add_pair(pc);
		p.emitted = true;
		const bool br = is_branch_word(p.hi, p.lo);
		const bool e = p.hi & 0x40000000u;
		// A branch in the E pair: the delay slot runs, the program ends, TPC = the branch's
		// target (taken) for a later MSCNT (vu.cpp exec_pair: branch_ and ebit_ count down
		// together).
		if (br || e) {
			const uint32_t ds = (pc + 8u) & kMask;
			P &dp = add_pair(ds);
			if (is_branch_word(dp.hi, dp.lo)) return fail(ds, "branch in a delay slot");
			if (dp.hi & 0x40000000u) return fail(ds, "E bit in a delay slot");
			p.kind = e ? 2 : 1;
		}
		if (p.kind == 2) continue;
		if (p.kind == 0) {
			p.succ.push_back((pc + 8u) & kMask);
		} else {
			const LOp l = lower_op(p.lo, pc, 0);
			const uint32_t after = (pc + 16u) & kMask;
			if (l.br == Br::Static || l.br == Br::Cond) {
				p.succ.push_back(l.target);
				labels.insert(l.target);
			}
			if (l.br == Br::Cond || l.link) {
				p.succ.push_back(after);
				labels.insert(after);
			}
		}
		for (uint32_t s : p.succ) {
			++preds[s];
			work.push_back(s);
		}
	}
	for (auto &kv : pairs) g.pcs.push_back(uint16_t(kv.first));
	g.hash = code_hash(micro, g.pcs);
	g.name = fmt("%s_%016" PRIx64 "_%04x", unit == 0 ? "rc_vu0m" : "rc_vu1", g.hash, entry);

	// Pass 2: an upper bound of Q's remaining latency at each block start, for the divide's
	// side effects and the flag liveness (13 = unknown, after a join).
	std::map<uint32_t, uint32_t> qin;
	auto qafter_ops = [&](uint32_t hi, uint32_t lo, uint32_t q) {
		if (hi & 0x80000000u) return q;
		const LOp l = lower_op(lo, 0, q);
		if (l.div == 3) return 0u;
		if (l.div >= 0) return l.div == 2 ? 13u : 7u;
		return q;
	};
	auto tickq = [](uint32_t q) { return q ? q - 1u : 0u; };
	for (auto &kv : pairs) {
		const uint32_t pc = kv.first;
		P &p = kv.second;
		if (!p.emitted) continue;
		uint32_t q = 13;
		if (pc == entry && preds[pc] == 0) q = 0;
		else if (preds[pc] == 1 && !labels.count(pc)) {
			const uint32_t prev = (pc - 8u) & kMask;
			auto it2 = pairs.find(prev);
			if (it2 != pairs.end() && it2->second.emitted && it2->second.kind == 0 && qin.count(prev))
				q = tickq(qafter_ops(it2->second.hi, it2->second.lo, qin[prev]));
		}
		qin[pc] = q;
	}

	// The pair's C: upper and lower in an order the registers allow, or rt_vu's merge.
	// live: the FMAC's flag record is read before a later FMAC replaces it.
	auto pair_code = [&](uint32_t pc, uint32_t hi, uint32_t lo, uint32_t qbusy, bool live, std::string &out,
	                     bool &generic) -> bool {
		generic = false;
		const Op u = upper_op(hi);
		if (!u.ok) return false;
		const std::string ucode = u.fmac ? fmt(u.code.c_str(), live ? "1" : "0") : u.code;
		if (hi & 0x80000000u) {
			out += ucode + fmt(" s->ee->vu0.vi[RC_VU1_I] = %uu;", lo);
			return true;
		}
		const bool unop = (hi & 0x7ffu) == 0x2ffu;
		const bool lnop = (lo & 0xfe0007ffu) == 0x8000033cu && ((lo >> 21) & 15u) == 0u;
		const LOp l = lower_op(lo, pc, qbusy);
		if (!l.ok && !lnop) return false;
		if (unop || lnop) {
			if (!unop) out += ucode;
			if (!lnop) out += (out.empty() ? "" : " ") + l.code;
			return true;
		}
		const uint64_t wboth = (u.wr & l.wr) & ~kPend;
		if ((l.wr & u.rd) == 0 && wboth == 0) {
			out += l.code + (l.code.empty() ? "" : " ") + ucode;
		} else if ((u.wr & l.rd) == 0 && wboth == 0) {
			out += ucode + (ucode.empty() ? "" : " ") + l.code;
		} else {
			generic = true;
			out += fmt("{ RcVu1Merge m; rc_vu1_merge_begin(s, &m, %uu, %uu); ", fd(hi), ft(hi)) + ucode +
			       " rc_vu1_merge_mid(s, &m); " + l.code + " rc_vu1_merge_end(s, &m); }";
		}
		return true;
	};

	// Liveness of an FMAC's flag record at a block-start pair (not a delay slot): dead when the
	// straight line after it reaches another FMAC before any flag read, any tick that may
	// complete a divide (finish_q computes the flags), a branch, an end or a merge.
	auto fmac_live = [&](uint32_t pc0) -> bool {
		const P &p0 = pairs[pc0];
		if (p0.kind != 0) return true;
		uint32_t q = qafter_ops(p0.hi, p0.lo, qin[pc0]);
		uint32_t pc = pc0;
		for (int n = 0; n < 64; ++n) {
			if (q) return true;  // the tick after this pair may complete the divide
			q = tickq(q);
			pc = (pc + 8u) & kMask;
			auto itp = pairs.find(pc);
			if (itp == pairs.end() || itp->second.kind != 0) return true;
			const uint32_t hi = itp->second.hi, lo = itp->second.lo;
			const Op u = upper_op(hi);
			const bool ibit = hi & 0x80000000u;
			const bool unop = (hi & 0x7ffu) == 0x2ffu;
			const bool lnop = ibit || ((lo & 0xfe0007ffu) == 0x8000033cu && ((lo >> 21) & 15u) == 0u);
			if (!lnop) {
				const LOp l = lower_op(lo, pc, q);
				if (l.reads_flags) return true;
				if (l.div >= 0 && q) return true;
				if (!unop && u.fmac && ((u.wr & l.wr) & ~kPend)) return true;  // merge
				if (!unop && u.fmac && (l.wr & u.rd) && (u.wr & l.rd)) return true;
			}
			if (u.fmac && !unop) return false;
			q = qafter_ops(hi, lo, q);
		}
		return true;
	};

	std::string body;
	auto ret = [](uint32_t tpc) { return fmt("s->ee->vu0.vi[RC_VU1_TPC] = %uu; ", tpc & kMask); };
	for (auto &kv : pairs) {
		const uint32_t pc = kv.first;
		P &p = kv.second;
		if (!p.emitted) continue;
		++g.pairs;
		std::string line;
		bool generic = false;
		const bool live = fmac_live(pc);
		if (!live && upper_op(p.hi).fmac) ++g.dead_flag_records;
		if (!pair_code(pc, p.hi, p.lo, qin[pc], live, line, generic)) return fail(pc, "undefined opcode");
		if (generic) ++g.generic_merges;
		if (generic && gpu) return fail(pc, "the GPU form has no pair merge");
		if (gpu) line = gpu_spell(line);
		body += (gpu ? fmt("\tcase %uu: ", pc) : fmt("L_%04x: ", pc)) + line + " rc_vu1_tick(s);\n";
		if (p.kind == 0) {
			const uint32_t nx = (pc + 8u) & kMask;
			if (!gpu) {
				body += fmt("\tgoto L_%04x;\n", nx);
			} else {
				// Fall through into the next case when it is the next pair; otherwise jump.
				auto it2 = pairs.upper_bound(pc);
				while (it2 != pairs.end() && !it2->second.emitted) ++it2;
				if (it2 == pairs.end() || it2->first != nx) body += fmt("\t{ pc = %uu; continue; }\n", nx);
			}
			continue;
		}
		const uint32_t ds = (pc + 8u) & kMask;
		const P &dp = pairs[ds];
		const uint32_t qd = tickq(qafter_ops(p.hi, p.lo, qin[pc]));
		std::string dline;
		if (!pair_code(ds, dp.hi, dp.lo, qd, true, dline, generic)) return fail(ds, "undefined opcode");
		if (generic) ++g.generic_merges;
		if (generic && gpu) return fail(ds, "the GPU form has no pair merge");
		if (gpu) dline = gpu_spell(dline);
		body += "\t" + dline + " rc_vu1_tick(s);\n";
		const LOp l = lower_op(p.lo, pc, 0);
		if (p.kind == 2) {
			std::string tpc = ret(pc + 16u);
			if (is_branch_word(p.hi, p.lo)) {
				if (l.br == Br::Static) tpc = ret(l.target);
				else if (l.br == Br::Cond)
					tpc = fmt("s->ee->vu0.vi[RC_VU1_TPC] = bt ? %uu : %uu; ", l.target, (pc + 16u) & kMask);
				else tpc = "s->ee->vu0.vi[RC_VU1_TPC] = jt; ";
			}
			body += "\trc_vu1_finish_q(s); rc_vu1_finish_p(s); " + (gpu ? gpu_spell(tpc) : tpc) + "return RC_VU1_END;\n";
			continue;
		}
		auto jump = [&](uint32_t t) {
			std::string s;
			if (t <= pc) s += "if (s->cycles >= s->budget_end) { " + ret(t) + "return RC_VU1_EXIT; } ";
			if (gpu) return gpu_spell(s) + fmt("{ pc = %uu; continue; }", t);
			return s + fmt("goto L_%04x;", t);
		};
		if (l.br == Br::Static) {
			body += "\t" + jump(l.target) + "\n";
		} else if (l.br == Br::Cond) {
			body += "\tif (bt) { " + jump(l.target) + " }\n";
			body += gpu ? fmt("\t{ pc = %uu; continue; }\n", (pc + 16u) & kMask) : fmt("\tgoto L_%04x;\n", (pc + 16u) & kMask);
		} else {
			body += gpu ? "\t{ pc = 0xffffu; continue; }\n" : "\tgoto dispatch;\n";
		}
	}
	if (gpu) {
		// for (;;) switch (pc): every emitted pair is a case; a JR/JALR goes through case
		// 0xffff, which accepts only the labels the C form's dispatch knows.
		std::string fn = "RC_GPU_FN int " + g.name + "(RC_GPU_STATE s)\n{\n\tint bt = 0;\n\tuint32_t jt = 0;\n";
		fn += fmt("\tuint32_t pc = %uu;\n\tfor (;;) {\n\tswitch (pc) {\n", entry);
		fn += body;
		fn += "\tcase 0xffffu:\n\t\tif (s.cycles >= s.budget_end) { s.r.vi[RC_VU1_TPC] = jt; return RC_VU1_EXIT; }\n\t\tswitch (jt) {\n";
		for (uint32_t lb : labels) fn += fmt("\t\tcase %uu:\n", lb);
		if (!labels.empty()) fn += "\t\t\tpc = jt; continue;\n";
		fn += "\t\tdefault: s.r.vi[RC_VU1_TPC] = jt; return RC_VU1_EXIT;\n\t\t}\n";
		fn += "\tdefault: s.r.vi[RC_VU1_TPC] = pc; return RC_VU1_EXIT;\n\t}\n\t}\n}\n";
		g.code = fn;
		g.ok = true;
		return g;
	}
	std::string fn = "static int " + g.name + "(RcVu1Aot *s)\n{\n\tint bt = 0;\n\tuint32_t jt = 0;\n";
	fn += "\t(void)bt; (void)jt;\n";
	fn += fmt("\tgoto L_%04x;\n", entry);
	fn += body;
	fn += "dispatch:\n\tif (s->cycles >= s->budget_end) { s->ee->vu0.vi[RC_VU1_TPC] = jt; return RC_VU1_EXIT; }\n\tswitch (jt) {\n";
	for (uint32_t lb : labels) fn += fmt("\tcase %uu: goto L_%04x;\n", lb, lb);
	fn += "\tdefault: s->ee->vu0.vi[RC_VU1_TPC] = jt; return RC_VU1_EXIT;\n\t}\n}\n";
	g.code = fn;
	g.ok = true;
	return g;
}

std::string gen_module(const std::vector<GenFunction> &fns, int unit) {
	const char *tab = unit == 0 ? "rc_vu0" : "rc_vu1";
	std::string out = "/* Generated by rc-vucodegen (game-derived: never leaves the player's machine). */\n";
	if (unit == 0) out += "#define RC_VU1_DMASK 0xff0u /* VU0: 4 KiB data memory */\n";
	out += "#include \"rc_vu1_aot.h\"\n\n"
	       "#pragma clang diagnostic ignored \"-Wunused-label\"\n\n";
	std::set<std::pair<uint64_t, uint32_t>> done;
	std::string table;
	uint32_t n = 0;
	for (const GenFunction &g : fns) {
		if (!g.ok || !done.insert({g.hash, g.entry_pc}).second) continue;
		out += g.code + "\n";
		out += fmt("static const uint16_t %s_pcs[%zu] = {", g.name.c_str(), g.pcs.size());
		for (size_t i = 0; i < g.pcs.size(); ++i) out += fmt("%s%u", i ? "," : "", g.pcs[i]);
		out += "};\n\n";
		table += fmt("\t{0x%016" PRIx64 "ull, %uu, %zuu, %s_pcs, %s},\n", g.hash, g.entry_pc, g.pcs.size(), g.name.c_str(),
		             g.name.c_str());
		++n;
	}
	if (!n) table = "\t{0, 0, 0, 0, 0},\n";
	out += fmt("RC_VU1_EXPORT const RcVu1Entry %s_table[] = {\n", tab) + table + "};\n";
	out += fmt("RC_VU1_EXPORT const uint32_t %s_table_count = %uu;\n", tab, n);
	out += fmt("RC_VU1_EXPORT const uint32_t %s_abi = RC_VU1_ABI;\n", tab);
	return out;
}

std::string gen_gpu_module(const std::vector<GenFunction> &fns, int unit) {
	std::string out = "/* Generated by rc-vucodegen --gpu (game-derived: never leaves the player's machine).\n"
	                  " * Backend-neutral: compiled after include/rc_vu1_gpu.h and its backend prelude. */\n\n";
	if (unit == 0)
		out += "/* VU0 micro mode: 4 KiB data memory (the host defines RC_VU1_DMASK 0xff0u before the header). */\n"
		       "#if RC_VU1_DMASK != 0xff0u\n#error \"a VU0 GPU module needs RC_VU1_DMASK 0xff0u\"\n#endif\n\n";
	std::set<std::pair<uint64_t, uint32_t>> done;
	std::string disp;
	for (const GenFunction &g : fns) {
		if (!g.ok || !done.insert({g.hash, g.entry_pc}).second) continue;
		out += g.code + "\n";
		disp += fmt("\tif (entry_pc == %uu && hash_lo == 0x%08xu && hash_hi == 0x%08xu) return %s(s);\n", g.entry_pc,
		            uint32_t(g.hash), uint32_t(g.hash >> 32), g.name.c_str());
	}
	out += "/* The function for (start byte PC, rc_vu1_code_hash); RC_VU1_GPU_NONE when the module has none. */\n";
	out += fmt("RC_GPU_FN int %s_gpu_call(RC_GPU_STATE s, uint32_t entry_pc, uint32_t hash_lo, uint32_t hash_hi)\n{\n",
	           unit == 0 ? "rc_vu0" : "rc_vu1");
	out += disp + "\treturn RC_VU1_GPU_NONE;\n}\n";
	return out;
}

}  // namespace rc::vu1
