// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_host: see include/rt_host/host.h and runtime/host/README.md.
#include "rt_host/host.h"
#include "rt_host/page_ring.h"
#include "rt_os/os.h"
#include "rt_os/write_track.h"
#include "snapshot.h"


#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>


namespace rt::host {

using rt::gif::GsPrivRegs;
using rt::kernel::Kernel;

// LoadExecPS2's call number [V pcsx2/R5900OpcodeImpl.cpp:94, bios[6]].
constexpr uint32_t kLoadExecPS2 = 0x06;

// ---- the counting sink ----------------------------------------------------------------------

uint64_t CountingSink::mix(uint64_t h, uint8_t path, uint8_t reg, uint64_t value) {
	auto byte = [&h](uint8_t b) {
		h ^= b;
		h *= 0x100000001b3ull;
	};
	byte(path);
	byte(reg);
	for (int i = 0; i < 8; ++i) byte(static_cast<uint8_t>(value >> (8 * i)));
	return h;
}

void CountingSink::gs_write(const rt::gif::GsWrite& w) {
	++writes;
	++writes_by_path[static_cast<uint8_t>(w.path) & 3u];
	hash = mix(hash, static_cast<uint8_t>(w.path), w.reg, w.value);
	if (next) next->gs_write(w);
}

void CountingSink::gs_image(rt::gif::Path p, const rt::gif::Qword* data, size_t qwords) {
	image_qwords += qwords;
	if (next) next->gs_image(p, data, qwords);
}
void CountingSink::gs_packet_end(rt::gif::Path p) {
	++packets;
	if (next) next->gs_packet_end(p);
}
void CountingSink::gs_priv_write(uint32_t offset, uint64_t value) {
	++priv_writes;
	if (next) next->gs_priv_write(offset, value);
}

const char* stop_name(Stop s) {
	switch (s) {
	case Stop::None: return "none";
	case Stop::Exit: return "exit";
	case Stop::Idle: return "idle";
	case Stop::Miss: return "miss";
	case Stop::Fatal: return "fatal";
	case Stop::Limit: return "limit";
	case Stop::Smc: return "smc";
	}
	return "?";
}

// ---- the RcHostApi entries --------------------------------------------------------------------

struct Host::Api {
	// Every entry from generated code first gives the host its FP mode back (fp_leave: VU0's
	// Tier C mode may still be set from a VCALLMS, and host code such as SoftGs needs
	// round-to-nearest); only the VU0 calls themselves keep it (hv).
	static Host& h(RcEe* c) {
		Host& x = *static_cast<Host*>(c->host);
		x.fp_leave();
		return x;
	}
	static Host& hv(RcEe* c) { return *static_cast<Host*>(c->host); }
	static bool vu0_code(uint32_t a) { return rt_mem_translate(a).region == RT_MEM_VU0_CODE; }

	static uint64_t mem_read(RcEe* c, uint32_t a, uint32_t size) {
		Host& x = h(c);
		x.sync();  // timer COUNT reads see the clock up to this instruction
		if (x.before_timer_read && (a & 0x1FFFE000u) == rt::time::kTimerBase) {
			x.before_timer_read(c, a & 0x1FFFFFFFu);
			x.sync();
		}
		++x.stats_.slow_reads;
		return rt_mem_read(x.mem_, a, size);
	}
	static void mem_write(RcEe* c, uint32_t a, uint32_t size, uint64_t v) {
		Host& x = h(c);
		x.sync();
		++x.stats_.slow_writes;
		if (x.is_code_page(a) && x.is_code_addr(a, size)) {
			x.on_smc(c, a, size, v);
			return;
		}
		if (vu0_code(a)) x.vu0_code_changed();
		if (x.before_timer_write && (a & 0x1FFFE000u) == rt::time::kTimerBase) x.before_timer_write(c, a & 0x1FFFFFFFu, v);
		rt_mem_write(x.mem_, a, size, v);
		x.run_dmac();
		x.pump_iop();
		x.recap();  // a DMAC end, an INTC_MASK or a timer write may have made a line deliverable
	}
	static void mem_read128(RcEe* c, uint32_t a, rc_u128* out) {
		Host& x = h(c);
		x.sync();
		++x.stats_.slow_reads;
		uint64_t v[2];
		rt_mem_read128(x.mem_, a, v);
		out->lo = v[0];
		out->hi = v[1];
	}
	static void mem_write128(RcEe* c, uint32_t a, const rc_u128* in) {
		Host& x = h(c);
		x.sync();
		++x.stats_.slow_writes;
		if (x.is_code_page(a) && x.is_code_addr(a, 16)) {
			x.on_smc(c, a, 16, in->lo);
			return;
		}
		if (vu0_code(a)) x.vu0_code_changed();
		const uint64_t v[2] = {in->lo, in->hi};
		rt_mem_write128(x.mem_, a, v);
		x.run_dmac();
		x.recap();
	}
	static void checkpoint(RcEe* c) {
		Host& x = h(c);
		x.sync();
		++x.stats_.checkpoints;
		x.pump_vu();
		if (x.stop_ != Stop::None) {  // a stop raised inside a store (on_smc) takes effect here
			c->pc |= RC_PC_UNWIND;
			return;
		}
		x.pump_iop();
		if (x.ipu_kick_) x.run_dmac();
		x.kernel_->checkpoint(c);
		if (x.cfg_.on_checkpoint && x.cfg_.on_checkpoint()) {
			x.halt(Stop::Limit);
			return;
		}
		x.set_budget(x.cap());
	}
	static void syscall(RcEe* c, uint32_t pc) {
		Host& x = h(c);
		x.sync();
		++x.stats_.syscalls;
		if (x.stop_ != Stop::None) {
			c->pc |= RC_PC_UNWIND;
			return;
		}
		// The call number: negative numbers are negated, the low 8 bits count (kernel.h sc).
		int64_t n = static_cast<int64_t>(c->gpr[3].lo);
		if (n < 0) n = -n;
		const uint32_t num = static_cast<uint32_t>(n) & 0xFFu;
		if (num == kLoadExecPS2) {
			if (!x.load_exec(c)) c->gpr[2].lo = ~uint64_t(0);  // -1: the program cannot be run
			return;
		}
		const uint32_t args = static_cast<uint32_t>(c->gpr[7].lo);
		{
			SyscallRec& r = x.sc_ring_[x.sc_ring_n_++ % kSyscallRing];
			r.vblank = x.time_.vblank_count();
			r.num = num;
			r.pc = pc;
			r.a0 = static_cast<uint32_t>(c->gpr[4].lo);
			r.a1 = static_cast<uint32_t>(c->gpr[5].lo);
			r.a2 = static_cast<uint32_t>(c->gpr[6].lo);
			r.a3 = args;
			r.thread = x.kernel_->current_thread();
		}
		if (x.host_syscall(c, num)) {
			x.recap();
			return;
		}
		x.kernel_->syscall(c, pc);
		x.pump_iop();  // a SIF DMA kicked by the syscall (sceSifSetDma) reaches the IOP at once
		if (num == rt::kernel::sc::kSetupThread && args != 0) {
			// rt_kernel leaves argc 0; the console's SetupThread copies the boot arguments into the
			// block crt0 passes in $a3 [T Play! PS2OS.cpp SetupThread].
			uint32_t argv_ptr = 0;
			x.write_args(args, x.cfg_.argv, argv_ptr);
		}
		x.recap();  // EnableIntc, EnableDmac or SetAlarm may have armed something
	}
	static void miss(RcEe* c, uint32_t target, uint32_t from, uint32_t kind) {
		Host& x = h(c);
		if (rt::kernel::is_sentinel(target)) {
			// The kernel's own continuations (RUNTIME.md 9.5 gap 1): unwind, record nothing.
			c->pc = target | RC_PC_UNWIND;
			return;
		}
		x.on_miss(c, target, from, kind);
	}
	static void fatal(RcEe* c, uint32_t pc, uint32_t code) {
		Host& x = h(c);
		x.fatal_pc_ = pc;
		x.fatal_code_ = code;
		x.halt(Stop::Fatal);
	}
	static uint32_t cop0_read(RcEe* c, uint32_t insn) {
		Host& x = h(c);
		x.sync();
		++x.stats_.cop0_calls;
		switch ((insn >> 11) & 31u) {
		case 9: return static_cast<uint32_t>(x.time_.now());  // Count: the EE clock
		case 12: return x.kernel_->status();                  // Status: the kernel's copy
		case 15: return 0x2E20u;                              // PRId: R5900 [T]
		default: return 0;
		}
	}
	static void cop0_write(RcEe* c, uint32_t insn, uint32_t value) {
		Host& x = h(c);
		x.sync();
		++x.stats_.cop0_calls;
		if (((insn >> 11) & 31u) == 12u) {
			// Status: only EIE is honoured (EI/DI by MTC0, as crt0 code does); the rest of the
			// register is the kernel's (RUNTIME.md 10.2).
			++x.stats_.status_writes;
			if (value & rt::kernel::kStatusEIE) x.kernel_->ei();
			else x.kernel_->di();
			x.recap();
		}
	}
	static void cop0_op(RcEe* c, uint32_t insn, uint32_t pc) {
		Host& x = h(c);
		x.sync();
		++x.stats_.cop0_calls;
		if (x.kernel_->cop0_op(c, insn)) {
			x.recap();  // EI with a line pending: the next checkpoint delivers it
			return;
		}
		x.fatal_pc_ = pc;
		x.fatal_code_ = 0x100u | (insn & 63u);  // ERET and the TLB ops: not served headless yet
		x.halt(Stop::Fatal);
	}
	static int cpcond0(RcEe* c) {
		// CPCOND0 = (D_STAT.CIS & D_PCR.CPC) == D_PCR.CPC [T]
		Host& x = h(c);
		const uint32_t stat = static_cast<uint32_t>(rt_mem_read(x.mem_, RT_DMAC_D_STAT, 4));
		const uint32_t pcr = static_cast<uint32_t>(rt_mem_read(x.mem_, RT_DMAC_D_PCR, 4)) & 0x3FFu;
		return (stat & pcr) == pcr;
	}
	static uint32_t cop2_read(RcEe* c, uint32_t insn) { return c->vu0.vi[(insn >> 11) & 31u]; }
	// The direct call's continuation (RcVu0Direct::resume): the translated function left early
	// (RC_VU1_EXIT, TPC set); the interpreter finishes the program as vu0_run would.
	static void vu0_resume(RcEe* c, uint32_t) {
		Host& x = hv(c);
		x.vu0_resume(c);
	}
	static void cop2_op(RcEe* c, uint32_t insn, uint32_t pc) {
		// CTC2 to FBRST and CMSAR1 (TRANSLATOR.md 4.6: the value is rt's low word; c->pc = pc + 4).
		// FBRST keeps & 0x0C0C; bit 1 resets VU0 (VPU_STAT low byte), bit 9 VU1 (high byte and
		// rt_vu) [V pcsx2/VU0.cpp:234-250]. CMSAR1 keeps & 0xFFFF and starts VU1
		// there, as VIF1 MSCAL does [V VU0.cpp:255-259]. VCALLMS/VCALLMSR run VU0 micro mode
		// (vu0_call: the VU0 module's function or rt_vu).
		Host& x = hv(c);
		// VCALLMS (special1 funct 0x38, start = imm15) and VCALLMSR (0x39, start = CMSAR0).
		if ((insn >> 26) == 0x12u && (insn & (1u << 25)) && ((insn & 0x3Fu) == 0x38u || (insn & 0x3Fu) == 0x39u)) {
			const uint32_t start = (insn & 0x3Fu) == 0x38u ? (insn >> 6) & 0x7FFFu : c->vu0.vi[27] & 0xFFFFu;
			c->pc = pc + 4;
			x.vu0_call(c, start);
			return;
		}
		x.fp_leave();
		if ((insn >> 26) == 0x12u && ((insn >> 21) & 31u) == 6u) {
			const uint32_t is = (insn >> 11) & 31u;
			const uint32_t v = static_cast<uint32_t>(c->gpr[(insn >> 16) & 31u].lo);
			if (is == 28u) {
				++x.stats_.vu_fbrst;
				c->vu0.vi[28] = v & 0x0C0Cu;
				if (v & 0x2u) c->vu0.vi[29] &= ~0xFFu;
				if (v & 0x200u) {
					c->vu0.vi[29] &= ~0xFF00u;
					x.vu1_->reset();
				}
				c->pc = pc + 4;
				return;
			}
			if (is == 31u) {
				c->vu0.vi[31] = v & 0xFFFFu;
				c->pc = pc + 4;
				x.vu_start(1, rt::vif::Start::Mscal, v & 0xFFFFu);
				return;
			}
		}
		x.fatal_pc_ = pc;
		x.fatal_code_ = 0x400u | ((insn >> 21) & 31u);
		x.halt(Stop::Fatal);
	}
	static int cpcond2(RcEe* c) { return static_cast<int>((c->vu0.vi[29] >> 8) & 1u); }
	static void trace_block(RcEe*, uint32_t) {}
};

// ---- VU1 (rt_vu, temporary) ------------------------------------------------------------------

struct Host::VuBridge : rt::vu::VuHost {
	explicit VuBridge(Host& h) : h_(&h) {}
	// One complete PATH1 packet; rt_gif arbitrates it against PATH2/PATH3 and drains it.
	void xgkick(const rt::gif::Qword* q, size_t n) override {
		++h_->stats_.vu1_xgkicks;
		if (h_->on_xgkick) h_->on_xgkick(q, n);
		if (h_->cap_) {
			const uint32_t k = static_cast<uint32_t>(n);
			const auto* b = reinterpret_cast<const uint8_t*>(q);
			const auto* kb = reinterpret_cast<const uint8_t*>(&k);
			h_->cap_kicks_.insert(h_->cap_kicks_.end(), kb, kb + 4);
			h_->cap_kicks_.insert(h_->cap_kicks_.end(), b, b + n * sizeof(rt::gif::Qword));
			++h_->cap_nkicks_;
		}
		if (!h_->prof_on_) {
			h_->gif_->push(rt::gif::Path::P1, q, n);
			h_->gif_->run();
			return;
		}
		const auto t0 = std::chrono::steady_clock::now();
		h_->gif_->push(rt::gif::Path::P1, q, n);
		h_->gif_->run();
		h_->prof_kick_ns_ += static_cast<uint64_t>(
		    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
		h_->prof_kick_qw_ += n;
		++h_->prof_kicks_;
	}
	uint32_t vif_top() override { return h_->vif1_->read32(rt::vif::reg::kTop); }
	uint32_t vif_itop() override { return h_->vif1_->read32(rt::vif::reg::kItop); }
	Host* h_;
};

// MSCAL/MSCALF/MSCNT from VIF1: TOP and ITOP are already latched by rt_vif (exec_micro), so
// XTOP/XITOP read them during the run. The program runs here, inside the VIF command, until
// its E bit (or the slice ends; then vu_busy keeps VIF1 waiting until pump_vu finishes it).
void Host::vu_start(int unit, rt::vif::Start kind, uint32_t pc) {
	(void)kind;
	if (unit != 1) {  // VU0 micro mode is not here (rt_vu is VU1 only)
		++stats_.vu0_starts_ignored;
		return;
	}
	++stats_.vu1_starts;
	vu1_->start(pc);
	const uint32_t bpc = vu1_->tpc() & 0x3ff8u;
	if (before_vu1_start) before_vu1_start(bpc);
	if (!cfg_.vu1_dump_dir.empty()) vu1_dump_start(bpc);
	if (!prof_on_ && !cap_) {
		vu_start_run(bpc);
		return;
	}
	Vu1CaptureHeader hdr;
	if (cap_) {
		if (!cap_micro_written_) {
			if (std::FILE* f = std::fopen((cap_dir_ + "/micro.bin").c_str(), "wb")) {
				std::fwrite(vu1_->micro(), 1, rt::vu::kMemSize, f);
				std::fclose(f);
			}
			cap_micro_written_ = true;
		}
		hdr.start_pc = bpc;
		hdr.top = vif1_->read32(rt::vif::reg::kTop);
		hdr.itop = vif1_->read32(rt::vif::reg::kItop);
		hdr.regs_bytes = sizeof(RcVu0);
		hdr.data_bytes = rt::vu::kMemSize;
		cap_kicks_.clear();
		cap_nkicks_ = 0;
		cap_before_.assign(sizeof(RcVu0) + rt::vu::kMemSize, 0);
		std::memcpy(cap_before_.data(), &vu1_->regs(), sizeof(RcVu0));
		std::memcpy(cap_before_.data() + sizeof(RcVu0), vu1_->data(), rt::vu::kMemSize);
	}
	const uint64_t kick_ns0 = prof_kick_ns_, kick_qw0 = prof_kick_qw_, kicks0 = prof_kicks_;
	const uint64_t cyc0 = vu1_->stats().cycles;
	const auto t0 = std::chrono::steady_clock::now();
	vu_start_run(bpc);
	if (prof_on_) {
		Vu1Prof& p = prof_[bpc];
		++p.calls;
		p.ns += static_cast<uint64_t>(
		    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
		p.kick_ns += prof_kick_ns_ - kick_ns0;
		p.kick_qw += prof_kick_qw_ - kick_qw0;
		p.kicks += prof_kicks_ - kicks0;
		p.cycles += vu1_->stats().cycles - cyc0;
		p.unpacks += prof_pending_unpacks_;
		for (int i = 0; i < 32; ++i) p.unpack_qw[i] += prof_pending_unpack_qw_[i];
		prof_pending_unpacks_ = 0;
		std::memset(prof_pending_unpack_qw_, 0, sizeof prof_pending_unpack_qw_);
	}
	if (cap_) {
		hdr.nkicks = cap_nkicks_;
		hdr.kick_bytes = static_cast<uint32_t>(cap_kicks_.size());
		hdr.index = cap_index_++;
		std::fwrite(&hdr, sizeof hdr, 1, cap_);
		std::fwrite(cap_before_.data(), 1, cap_before_.size(), cap_);
		std::fwrite(&vu1_->regs(), sizeof(RcVu0), 1, cap_);
		std::fwrite(vu1_->data(), 1, rt::vu::kMemSize, cap_);
		if (!cap_kicks_.empty()) std::fwrite(cap_kicks_.data(), 1, cap_kicks_.size(), cap_);
	}
}

void Host::vu1_profile_begin() {
	prof_.clear();
	prof0_.clear();
	prof_on_ = true;
	direct_.ctx = nullptr;  // every VU0 call through vu0_call while profiling
	// The UNPACK hook only while profiling (one std::function call per UNPACK otherwise).
	vif_host_->on_unpack = [this](int unit, uint8_t cmd, uint32_t, uint32_t num) {
		if (unit != 1) return;
		++prof_pending_unpacks_;
		prof_pending_unpack_qw_[cmd & 0x1fu] += num;
	};
	prof_pending_unpacks_ = 0;
	std::memset(prof_pending_unpack_qw_, 0, sizeof prof_pending_unpack_qw_);
}

std::string Host::vu1_profile_report() {
	prof_on_ = false;
	vif_host_->on_unpack = nullptr;
	static const char* const kVn[4] = {"S", "V2", "V3", "V4"};
	static const char* const kVl[4] = {"32", "16", "8", "5"};
	std::string out;
	char buf[256];
	uint64_t ns = 0, kns = 0, calls = 0;
	for (const auto& [pc, p] : prof_) {
		ns += p.ns;
		kns += p.kick_ns;
		calls += p.calls;
	}
	std::snprintf(buf, sizeof buf, "vu1-profile: starts %llu wall_ms %.3f (xgkick %.3f, vu1 own %.3f)\n",
	              (unsigned long long)calls, double(ns) / 1e6, double(kns) / 1e6, double(ns - kns) / 1e6);
	out += buf;
	for (const auto& [pc, p] : prof_) {
		std::snprintf(buf, sizeof buf,
		              "vu1-profile: pc 0x%04x calls %llu own_ms %.3f kick_ms %.3f cycles %llu kicks %llu kick_qw %llu "
		              "unpacks %llu",
		              pc, (unsigned long long)p.calls, double(p.ns - p.kick_ns) / 1e6, double(p.kick_ns) / 1e6,
		              (unsigned long long)p.cycles, (unsigned long long)p.kicks, (unsigned long long)p.kick_qw,
		              (unsigned long long)p.unpacks);
		out += buf;
		for (int i = 0; i < 32; ++i) {
			if (!p.unpack_qw[i]) continue;
			std::snprintf(buf, sizeof buf, " %s-%s%s:%llu", kVn[(i >> 2) & 3], kVl[i & 3], (i & 0x10) ? "m" : "",
			              (unsigned long long)p.unpack_qw[i]);
			out += buf;
		}
		out += "\n";
	}
	// VU0 micro mode by (start PC, the EE's last transfer before the VCALLMS), largest first.
	std::vector<std::pair<uint64_t, Vu0Prof>> v0(prof0_.begin(), prof0_.end());
	std::sort(v0.begin(), v0.end(), [](const auto& a, const auto& b) { return a.second.ns > b.second.ns; });
	uint64_t ns0 = 0, calls0 = 0;
	for (const auto& [k, p] : v0) {
		ns0 += p.ns;
		calls0 += p.calls;
	}
	std::snprintf(buf, sizeof buf, "vu0-profile: calls %llu wall_ms %.3f sites %zu\n", (unsigned long long)calls0,
	              double(ns0) / 1e6, v0.size());
	out += buf;
	for (size_t i = 0; i < v0.size() && i < 16; ++i) {
		const auto& [k, p] = v0[i];
		std::snprintf(buf, sizeof buf, "vu0-profile: pc 0x%04x near 0x%08x calls %llu ms %.3f cycles %llu\n",
		              uint32_t(k >> 32), uint32_t(k), (unsigned long long)p.calls, double(p.ns) / 1e6,
		              (unsigned long long)p.cycles);
		out += buf;
	}
	return out;
}

bool Host::vu1_capture_begin(const std::string& dir) {
	vu1_capture_end();
	cap_dir_ = dir;
	cap_ = std::fopen((dir + "/calls.bin").c_str(), "wb");
	cap_micro_written_ = false;
	cap_index_ = 0;
	return cap_ != nullptr;
}

void Host::vu1_capture_end() {
	if (cap_) std::fclose(cap_);
	cap_ = nullptr;
}

bool Host::vu0_capture_begin(const std::string& dir) {
	vu0_capture_end();
	cap0_ = std::fopen((dir + "/calls.bin").c_str(), "wb");
	cap0_data_ = std::fopen((dir + "/data.bin").c_str(), "wb");
	cap0_micro_ = std::fopen((dir + "/micro.bin").c_str(), "wb");
	cap0_last_data_.clear();
	cap0_last_micro_.clear();
	cap0_data_id_ = cap0_micro_id_ = 0;
	cap0_index_ = 0;
	direct_.ctx = nullptr;  // every VU0 call through vu0_call while capturing
	if (!cap0_ || !cap0_data_ || !cap0_micro_) {
		vu0_capture_end();
		return false;
	}
	return true;
}

void Host::vu0_capture_end() {
	for (std::FILE** f : {&cap0_, &cap0_data_, &cap0_micro_}) {
		if (*f) std::fclose(*f);
		*f = nullptr;
	}
}

// One captured VU0 call: the memories when they changed since the previous call, the header,
// the registers before, the run, the registers after.
void Host::vu0_capture_call(RcEe* c, uint32_t bpc) {
	auto keep = [](std::FILE* f, std::vector<uint8_t>& last, uint32_t& id, const uint8_t* now) {
		if (last.size() == rt::vu::kVu0MemSize && std::memcmp(last.data(), now, rt::vu::kVu0MemSize) == 0) return;
		if (!last.empty()) ++id;
		last.assign(now, now + rt::vu::kVu0MemSize);
		std::fwrite(now, 1, rt::vu::kVu0MemSize, f);
	};
	keep(cap0_data_, cap0_last_data_, cap0_data_id_, vu0_->data());
	keep(cap0_micro_, cap0_last_micro_, cap0_micro_id_, vu0_->micro());
	Vu0CaptureHeader hdr;
	hdr.start_pc = bpc;
	hdr.regs_bytes = sizeof(RcVu0);
	hdr.data_id = cap0_data_id_;
	hdr.micro_id = cap0_micro_id_;
	hdr.from = c->xfer_from;
	hdr.index = cap0_index_++;
	hdr.vu1_starts = stats_.vu1_starts;
	hdr.spr_from_madr = read32(0x1000D010u);
	hdr.vif1_madr = read32(0x10009010u);
	const RcVu0 before = c->vu0;
	vu0_run(bpc);
	std::fwrite(&hdr, sizeof hdr, 1, cap0_);
	std::fwrite(&before, sizeof before, 1, cap0_);
	std::fwrite(&c->vu0, sizeof(RcVu0), 1, cap0_);
}

void Host::vu_start_run(uint32_t bpc) {
	if (cfg_.vu1_aot_count && vu1_->aot_usable()) {
		if (RcVu1Fn fn = vu1_aot_lookup(bpc)) {
			++stats_.vu1_aot_runs;
			++stats_.vu1_slices;
			const uint64_t exits = vu1_->stats().aot_exits;
			switch (vu1_->run_aot(fn, cfg_.vu_slice)) {
			case rt::vu::Stop::Ebit: ++stats_.vu1_ends; break;
			case rt::vu::Stop::Unknown: ++stats_.vu1_unknown; break;
			default: break;
			}
			stats_.vu1_aot_exits += vu1_->stats().aot_exits - exits;
			return;
		}
		++stats_.vu1_aot_fallbacks;
	}
	vu_slice();
}

// The translated function for a start pair: an entry of the module whose code hash matches the
// micro memory now. Verified once per MPG generation and pair.
RcVu1Fn Host::vu1_aot_lookup(uint32_t bpc) {
	AotSlot& slot = aot_slots_[bpc >> 3];
	if (slot.gen == vu1_gen_) return slot.fn;
	slot.gen = vu1_gen_;
	slot.fn = nullptr;
	const uint8_t* micro = vu1_->micro();
	auto [lo, hi] = aot_by_pc_.equal_range(bpc);
	for (auto it = lo; it != hi; ++it) {
		++stats_.vu1_aot_verifies;
		const RcVu1Entry* e = it->second;
		if (rc_vu1_code_hash(micro, e->pcs, e->npcs) == e->hash) {
			slot.fn = e->fn;
			break;
		}
	}
	return slot.fn;
}

namespace {
uint64_t fnv64(const uint8_t* p, size_t n) {
	uint64_t h = 0xcbf29ce484222325ull;
	for (size_t i = 0; i < n; ++i) {
		h ^= p[i];
		h *= 0x100000001b3ull;
	}
	return h;
}
}  // namespace

void Host::vu1_dump_start(uint32_t bpc) {
	if (dump_gen_ != vu1_gen_) {
		dump_gen_ = vu1_gen_;
		const uint8_t* micro = vu1_->micro();
		dump_img_ = fnv64(micro, rt::vu::kMemSize);
		if (!dump_images_.count(dump_img_)) dump_images_[dump_img_].assign(micro, micro + rt::vu::kMemSize);
	}
	dump_starts_[dump_img_].insert(bpc);
}

void Host::vu1_dump_mpg(uint32_t addr, uint32_t bytes) {
	std::vector<uint8_t> b(bytes);
	const uint8_t* micro = vu1_->micro();
	for (uint32_t i = 0; i < bytes; ++i) b[i] = micro[(addr + i) & (rt::vu::kMemSize - 1u)];
	++dump_mpg_[{addr, bytes, fnv64(b.data(), b.size())}];
}

std::string Host::write_vu1_dump() {
	if (cfg_.vu1_dump_dir.empty()) return {};
	std::string man, out;
	char buf[160];
	size_t starts = 0;
	for (const auto& [h, img] : dump_images_) {
		auto st = dump_starts_.find(h);
		if (st == dump_starts_.end()) continue;
		std::snprintf(buf, sizeof buf, "micro_%016llx.bin", static_cast<unsigned long long>(h));
		const std::string path = cfg_.vu1_dump_dir + "/" + buf;
		if (FILE* f = std::fopen(path.c_str(), "wb")) {
			std::fwrite(img.data(), 1, img.size(), f);
			std::fclose(f);
		}
		man += buf;
		for (uint32_t pc : st->second) {
			std::snprintf(buf, sizeof buf, " 0x%04x", pc);
			man += buf;
			++starts;
		}
		man += "\n";
	}
	if (FILE* f = std::fopen((cfg_.vu1_dump_dir + "/manifest.txt").c_str(), "w")) {
		std::fputs(man.c_str(), f);
		std::fclose(f);
	}
	std::snprintf(buf, sizeof buf, "vu1-dump: mpg kinds %zu images %zu starts %zu\n", dump_mpg_.size(), dump_images_.size(), starts);
	out = buf;
	for (const auto& [k, n] : dump_mpg_) {
		std::snprintf(buf, sizeof buf, "vu1-mpg: addr 0x%04x bytes %u fnv %016llx count %llu\n", std::get<0>(k), std::get<1>(k),
		              static_cast<unsigned long long>(std::get<2>(k)), static_cast<unsigned long long>(n));
		out += buf;
	}
	return out;
}

void Host::vu_slice() {
	++stats_.vu1_slices;
	switch (vu1_->run(cfg_.vu_slice)) {
	case rt::vu::Stop::Ebit: ++stats_.vu1_ends; break;
	case rt::vu::Stop::Unknown: ++stats_.vu1_unknown; break;
	default: break;  // Budget: still running; D/T bits: stopped (FBRST.DE/TE are off here)
	}
}

void Host::pump_vu() {
	if (!vu1_->running()) return;
	vu_slice();
	if (vu1_->running()) return;
	vif1_->run();  // the VEW stall ends
	rt_dmac_run(dmac_);
}

// VU0 micro mode: a translated function of the VU0 module when one matches (VU0 AOT, N6), else
// (TEMPORARY) rt_vu's interpreter. Both run in
// place on VU0's 4 KiB code and data memories (rt_mem's RT_MEM_VU0_CODE / RT_MEM_VU0_DATA, with
// VU0's 4 KiB wrap) and on the EE's VU0 register file (RcEe::vu0), which macro mode shares, as
// the hardware maps them [T]: nothing is copied per call. The program runs to its E bit inside
// the call, as VU1 runs inside MSCAL. CMSAR0, FBRST, VPU_STAT and CMSAR1 (VI27-31) are not
// micro-mode registers and no micro op writes them; VF0 and VI0 are put back afterwards (the
// VF0 contract, TRANSLATOR.md 4.2). VU0's window onto VU1's registers (0x4000-0x43FF) is not
// modelled.
void Host::vu0_call(RcEe* c, uint32_t pc_index) {
	++stats_.vu0_calls;
	if (!vu0_ || vu0_ctx_ != c) {
		uint32_t code_size = 0, data_size = 0;
		uint8_t* code = rt_mem_region(mem_, RT_MEM_VU0_CODE, &code_size);
		uint8_t* data = rt_mem_region(mem_, RT_MEM_VU0_DATA, &data_size);
		if (!code || !data || code_size < rt::vu::kVu0MemSize || data_size < rt::vu::kVu0MemSize) return;
		const RcVu0 keep = c->vu0;  // the constructor resets the register file it is given
		vu0_ = std::make_unique<rt::vu::Vu1>(vu0_host_, code, data, rt::vu::kVu0MemSize, c);
		vu0_->set_tier(cfg_.vu_tier);
		c->vu0 = keep;
		vu0_ctx_ = c;
		vu0_->aot_state(vu0s_);
		direct_.ctx = nullptr;
	}
	vu0_->start(pc_index);
	const uint32_t bpc = vu0_->tpc() & (rt::vu::kVu0MemSize - 8u);
	if (!cfg_.vu0_dump_dir.empty()) vu0_dump_start(bpc);
	if (cap0_) {
		vu0_capture_call(c, bpc);
	} else if (prof_on_) {
		const uint64_t cyc0 = vu0s_.cycles;
		const auto t0 = std::chrono::steady_clock::now();
		vu0_run(bpc);
		Vu0Prof& p = prof0_[(uint64_t(bpc) << 32) | c->xfer_from];
		++p.calls;
		p.ns += static_cast<uint64_t>(
		    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
		p.cycles += vu0s_.cycles - cyc0;
	} else {
		vu0_run(bpc);
	}
	c->vu0.vf[0].lo = 0;  // the VF0 contract (TRANSLATOR.md 4.2)
	c->vu0.vf[0].hi = uint64_t(0x3F800000u) << 32;
	c->vu0.vi[0] = 0;
}

// The AOT path keeps Tier C's FP mode set when it returns (fp_enter; the next host entry from
// generated code or the end of the dispatch gives it back), so back-to-back VCALLMS switch it
// once; the EE module's own code does not depend on it (TRANSLATOR.md 5.1, 5.3). After a run
// that ended at the E bit the start pair is armed for direct calls from the EE module
// (RcVu0Direct), unless a dump or the profile watches every call.
void Host::vu0_run(uint32_t bpc) {
	rt::vu::Stop why;
	RcVu1Fn fn = nullptr;
	if (cfg_.vu0_aot_count && vu0_->aot_usable() && (fn = vu0_aot_lookup(bpc)) != nullptr) {
		// VU0 AOT: the function works on c->vu0 (in place), VU0's memories and vu0s_;
		// run_aot_on flushes Tier C's deferred MAC/STATUS on return, so CFC2 and the VI
		// registers read current values.
		++stats_.vu0_aot_runs;
		fp_enter();
		const uint64_t exits = vu0_->stats().aot_exits;
		why = vu0_->run_aot_on(fn, vu0s_, cfg_.vu_slice);
		stats_.vu0_aot_exits += vu0_->stats().aot_exits - exits;
		if (why == rt::vu::Stop::Ebit && !prof_on_ && !cap0_ && cfg_.vu0_dump_dir.empty()) {
			direct_.fn[bpc >> 3] = fn;
			direct_.ctx = vu0_ctx_;
		}
	} else {
		if (cfg_.vu0_aot_count) ++stats_.vu0_aot_fallbacks;
		why = vu0_->run_on(vu0s_, cfg_.vu_slice);
	}
	if (why != rt::vu::Stop::Ebit) ++stats_.vu0_unfinished;
}

// RcVu0Direct::resume: a direct call's function returned RC_VU1_EXIT with TPC at the next pair;
// the interpreter runs the rest of the slice, as run_aot_on does after an early exit.
void Host::vu0_resume(RcEe* c) {
	++stats_.vu0_calls;
	++stats_.vu0_aot_runs;
	++stats_.vu0_aot_exits;
	const uint64_t used = vu0s_.cycles - (vu0s_.budget_end - cfg_.vu_slice);
	vu0_->start(rt::vu::kContinue);
	const rt::vu::Stop why = vu0_->run_on(vu0s_, cfg_.vu_slice > used ? cfg_.vu_slice - used : 0);
	if (why != rt::vu::Stop::Ebit) ++stats_.vu0_unfinished;
	c->vu0.vf[0].lo = 0;
	c->vu0.vf[0].hi = uint64_t(0x3F800000u) << 32;
	c->vu0.vi[0] = 0;
}

// VU0 micro memory may have changed: every lookup is made again, and no direct call runs a
// function verified for the old code.
void Host::vu0_code_changed() {
	++vu0_gen_;
	++stats_.vu0_code_changes;
	std::memset(direct_.fn, 0, sizeof direct_.fn);
}

// The VU0 function for a start pair, verified (rc_vu1_code_hash over its pairs) once per
// generation of VU0 micro memory: vu0_gen_ moves on every VIF0 MPG and every EE store into it,
// so between changes a call costs one compare. A failed lookup is retried at the next change.
RcVu1Fn Host::vu0_aot_lookup(uint32_t bpc) {
	Aot0Slot& slot = aot0_slots_[bpc >> 3];
	if (slot.gen == vu0_gen_) return slot.fn;
	slot.gen = vu0_gen_;
	slot.fn = nullptr;
	const uint8_t* micro = vu0_->micro();
	auto [lo, hi] = aot0_by_pc_.equal_range(bpc);
	for (auto it = lo; it != hi; ++it) {
		++stats_.vu0_aot_verifies;
		const RcVu1Entry* e = it->second;
		if (!e->npcs || rc_vu1_code_hash(micro, e->pcs, e->npcs) != e->hash) continue;
		slot.fn = e->fn;
		break;
	}
	return slot.fn;
}

// --vu0-dump: the micro image at each call (compared with the previous call's, so EE stores are
// seen as well as VIF0 MPG uploads), and the calls per start pair.
void Host::vu0_dump_start(uint32_t bpc) {
	const uint8_t* micro = vu0_->micro();
	if (dump0_last_.size() != rt::vu::kVu0MemSize || std::memcmp(dump0_last_.data(), micro, rt::vu::kVu0MemSize) != 0) {
		if (!dump0_last_.empty() && dump0_gen_ == vu0_gen_) ++dump0_unexplained_;
		dump0_last_.assign(micro, micro + rt::vu::kVu0MemSize);
		dump0_img_ = fnv64(micro, rt::vu::kVu0MemSize);
		if (!dump0_images_.count(dump0_img_)) dump0_images_[dump0_img_] = dump0_last_;
	}
	dump0_gen_ = vu0_gen_;
	++dump0_starts_[dump0_img_][bpc];
}

std::string Host::write_vu0_dump() {
	if (cfg_.vu0_dump_dir.empty()) return {};
	std::string man, out, calls;
	char buf[200];
	size_t starts = 0;
	for (const auto& [h, img] : dump0_images_) {
		auto st = dump0_starts_.find(h);
		if (st == dump0_starts_.end()) continue;
		std::snprintf(buf, sizeof buf, "vu0_micro_%016llx.bin", static_cast<unsigned long long>(h));
		const std::string name = buf;
		if (FILE* f = std::fopen((cfg_.vu0_dump_dir + "/" + name).c_str(), "wb")) {
			std::fwrite(img.data(), 1, img.size(), f);
			std::fclose(f);
		}
		man += name;
		for (const auto& [pc, n] : st->second) {
			std::snprintf(buf, sizeof buf, " 0x%04x", pc);
			man += buf;
			std::snprintf(buf, sizeof buf, "vu0-start: image %016llx pc 0x%04x calls %llu\n", static_cast<unsigned long long>(h), pc,
			              static_cast<unsigned long long>(n));
			calls += buf;
			++starts;
		}
		man += "\n";
	}
	if (FILE* f = std::fopen((cfg_.vu0_dump_dir + "/manifest.txt").c_str(), "w")) {
		std::fputs(man.c_str(), f);
		std::fclose(f);
	}
	std::snprintf(buf, sizeof buf, "vu0-dump: mpg kinds %zu mpgs %llu images %zu starts %zu unexplained_changes %llu\n",
	              dump0_mpg_.size(), static_cast<unsigned long long>(stats_.vu0_mpgs), dump0_images_.size(), starts,
	              static_cast<unsigned long long>(dump0_unexplained_));
	out = buf;
	for (const auto& [k, n] : dump0_mpg_) {
		std::snprintf(buf, sizeof buf, "vu0-mpg: addr 0x%04x bytes %u fnv %016llx count %llu\n", std::get<0>(k), std::get<1>(k),
		              static_cast<unsigned long long>(std::get<2>(k)), static_cast<unsigned long long>(n));
		out += buf;
	}
	return out + calls;
}

// ---- setup --------------------------------------------------------------------------------------

namespace {

uint64_t io_gif_read(void* u, uint32_t paddr, uint32_t size) {
	const uint32_t v = static_cast<rt::gif::GifUnit*>(u)->read32(paddr & ~3u);
	const uint32_t sh = (paddr & 3u) * 8u;
	return size >= 4 ? v : (v >> sh) & (size == 1 ? 0xFFu : 0xFFFFu);
}
void io_gif_write(void* u, uint32_t paddr, uint32_t size, uint64_t value) {
	if (size < 4 && (paddr & 3u) != 0) return;  // registers are written as words
	static_cast<rt::gif::GifUnit*>(u)->write32(paddr & ~3u, static_cast<uint32_t>(value));
}
uint64_t io_gs_read(void* u, uint32_t paddr, uint32_t size) {
	const auto* g = static_cast<GsPrivRegs*>(u);
	if (size == 8) return g->read64(paddr);
	const uint64_t v = g->read64(paddr & ~7u) >> ((paddr & 7u) * 8u);
	return size >= 4 ? (v & 0xFFFFFFFFu) : v & (size == 1 ? 0xFFu : 0xFFFFu);
}
void io_gs_write(void* u, uint32_t paddr, uint32_t size, uint64_t value) {
	auto* g = static_cast<GsPrivRegs*>(u);
	if (size == 8) g->write64(paddr, value);
	else if (size == 4) g->write32(paddr, static_cast<uint32_t>(value));
}
uint64_t io_timer_read(void* u, uint32_t paddr, uint32_t size) {
	const uint32_t v = static_cast<rt::time::TimeModel*>(u)->read32(paddr & ~3u);
	return size >= 4 ? v : (v >> ((paddr & 3u) * 8u)) & (size == 1 ? 0xFFu : 0xFFFFu);
}
void io_timer_write(void* u, uint32_t paddr, uint32_t size, uint64_t value) {
	if (size < 4 && (paddr & 3u) != 0) return;
	static_cast<rt::time::TimeModel*>(u)->write32(paddr & ~3u, static_cast<uint32_t>(value));
}

uint32_t gif_accept(void* user, int ch, const uint8_t* data, uint32_t qwc, uint32_t flags) {
	if (ch != RT_DMAC_GIF || (flags & RT_DMAC_XFER_TAG)) return qwc;
	auto* g = static_cast<rt::gif::GifUnit*>(user);
	static thread_local std::vector<rt::gif::Qword> q;  // reused: no allocation per transfer
	q.resize(qwc);
	std::memcpy(q.data(), data, size_t(qwc) * 16u);
	g->push(rt::gif::Path::P3, q.data(), q.size());
	g->run();
	return qwc;
}

// As gif_accept, for HostConfig::on_gif_dma: the span's address is reported first.
struct GifObserved {
	rt::gif::GifUnit* gif;
	RtMem* mem;
	const std::function<void(uint32_t, uint32_t)>* fn;
};
uint32_t gif_accept_observed(void* user, int ch, const uint8_t* data, uint32_t qwc, uint32_t flags) {
	if (ch != RT_DMAC_GIF || (flags & RT_DMAC_XFER_TAG)) return qwc;
	auto* o = static_cast<GifObserved*>(user);
	uint32_t ram_size = 0, spr_size = 0;
	const uint8_t* ram = rt_mem_region(o->mem, RT_MEM_RAM, &ram_size);
	const uint8_t* spr = rt_mem_region(o->mem, RT_MEM_SPR, &spr_size);
	uint32_t addr = 0xffffffffu;
	if (ram && data >= ram && data < ram + ram_size) addr = uint32_t(data - ram);
	else if (spr && data >= spr && data < spr + spr_size) addr = 0x80000000u | uint32_t(data - spr);
	(*o->fn)(addr, qwc);
	return gif_accept(o->gif, ch, data, qwc, flags);
}

uint32_t rd32le(const uint8_t* p) {
	return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

// SHA-256 (FIPS 180-4), for the module/ELF pairing check; written from the standard.
void sha256(const uint8_t* data, size_t n, uint8_t out[32]) {
	static const uint32_t k[64] = {
	    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
	    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
	    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
	    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
	    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
	    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
	    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
	    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
	uint32_t hs[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
	auto ror = [](uint32_t x, int r) { return (x >> r) | (x << (32 - r)); };
	std::vector<uint8_t> m(data, data + n);
	m.push_back(0x80);
	while (m.size() % 64 != 56) m.push_back(0);
	const uint64_t bits = uint64_t(n) * 8u;
	for (int i = 7; i >= 0; --i) m.push_back(static_cast<uint8_t>(bits >> (8 * i)));
	for (size_t blk = 0; blk < m.size(); blk += 64) {
		uint32_t w[64];
		for (size_t i = 0; i < 16; ++i)
			w[i] = (uint32_t(m[blk + 4 * i]) << 24) | (uint32_t(m[blk + 4 * i + 1]) << 16) |
			       (uint32_t(m[blk + 4 * i + 2]) << 8) | uint32_t(m[blk + 4 * i + 3]);
		for (size_t i = 16; i < 64; ++i) {
			const uint32_t s0 = ror(w[i - 15], 7) ^ ror(w[i - 15], 18) ^ (w[i - 15] >> 3);
			const uint32_t s1 = ror(w[i - 2], 17) ^ ror(w[i - 2], 19) ^ (w[i - 2] >> 10);
			w[i] = w[i - 16] + s0 + w[i - 7] + s1;
		}
		uint32_t v[8];
		std::memcpy(v, hs, sizeof v);
		for (size_t i = 0; i < 64; ++i) {
			const uint32_t t1 = v[7] + (ror(v[4], 6) ^ ror(v[4], 11) ^ ror(v[4], 25)) + ((v[4] & v[5]) ^ (~v[4] & v[6])) + k[i] + w[i];
			const uint32_t t2 = (ror(v[0], 2) ^ ror(v[0], 13) ^ ror(v[0], 22)) + ((v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]));
			for (int j = 7; j > 0; --j) v[j] = v[j - 1];
			v[4] += t1;
			v[0] = t1 + t2;
		}
		for (int j = 0; j < 8; ++j) hs[j] += v[j];
	}
	for (int i = 0; i < 8; ++i)
		for (int j = 0; j < 4; ++j) out[4 * i + j] = static_cast<uint8_t>(hs[i] >> (24 - 8 * j));
}

// INTC_STAT/INTC_MASK, decoded as Kernel::attach_intc decodes them; user = &Host::kernel_.
uint64_t io_intc_read(void* u, uint32_t paddr, uint32_t size) {
	const uint32_t v = (*static_cast<std::unique_ptr<Kernel>*>(u))->intc_read32(paddr);
	return size >= 4 ? v : (v >> ((paddr & 3u) * 8u)) & (size == 1 ? 0xFFu : 0xFFFFu);
}
void io_intc_write(void* u, uint32_t paddr, uint32_t size, uint64_t value) {
	// A narrow store acts as a word store shifted into place [V HwWrite.cpp:330-335, 361-366].
	const uint32_t v = size >= 4 ? static_cast<uint32_t>(value) : static_cast<uint32_t>(value << ((paddr & 3u) * 8u));
	if ((paddr & 0xFu) < 4u || size < 4) (*static_cast<std::unique_ptr<Kernel>*>(u))->intc_write32(paddr & ~3u, v);
}

const char* via_name(uint32_t kind) {
	switch (kind) {
	case RC_XFER_JUMP: return "jr";
	case RC_XFER_CALL: return "jalr";
	default: return "other";
	}
}

}  // namespace

Host::Host(HostConfig cfg) : cfg_(cfg), time_(cfg.video) {
	sink_.next = cfg_.gs_sink;
	if (cfg_.track_ram) {
		ram_track_ = std::make_unique<rt::os::WriteTrack>(RT_MEM_RAM_SIZE);
		if (ram_track_->ok()) mem_ = rt_mem_create_on(ram_track_->data());
		else ram_track_.reset();
	}
	if (!mem_) mem_ = rt_mem_create();
	dmac_ = rt_dmac_create(mem_);
	gs_ = std::make_unique<GsPrivRegs>(&sink_);
	gif_ = std::make_unique<rt::gif::GifUnit>(sink_, *gs_);
	gif_->set_output(cfg_.gs_raw_sink, cfg_.gs_decode || !cfg_.gs_raw_sink);
	vif_host_ = std::make_unique<rt::vif::BasicHost>(mem_, gif_.get());
	vif0_ = std::make_unique<rt::vif::Vif>(0, *vif_host_);
	vif1_ = std::make_unique<rt::vif::Vif>(1, *vif_host_);
	vu_host_ = std::make_unique<VuBridge>(*this);
	{
		uint32_t code_size = 0, data_size = 0;
		uint8_t* code = rt_mem_region(mem_, RT_MEM_VU1_CODE, &code_size);
		uint8_t* data = rt_mem_region(mem_, RT_MEM_VU1_DATA, &data_size);
		if (code_size < rt::vu::kMemSize) code = nullptr;
		if (data_size < rt::vu::kMemSize) data = nullptr;
		vu1_ = std::make_unique<rt::vu::Vu1>(*vu_host_, code, data);
		vu1_->set_tier(cfg_.vu_tier);
	}
	// VIF1 sees VU1: MPG writes rt_mem's VU1 code region (BasicHost::vu_memory), which vu1_
	// executes directly; vu_busy is rt_vu's running state.
	vif_host_->on_vu_busy = [this](int unit) { return unit == 1 && vu1_->running(); };
	vif_host_->on_vu_start = [this](int unit, rt::vif::Start kind, uint32_t pc) { vu_start(unit, kind, pc); };
	vif_host_->on_mpg = [this](int unit, uint32_t addr, uint32_t bytes) {
		if (unit == 0) {
			++stats_.vu0_mpgs;
			stats_.vu0_mpg_bytes += bytes;
			vu0_code_changed();
			if (!cfg_.vu0_dump_dir.empty()) {
				uint32_t size = 0;
				const uint8_t* micro = rt_mem_region(mem_, RT_MEM_VU0_CODE, &size);
				if (micro && size >= rt::vu::kVu0MemSize) {
					std::vector<uint8_t> b(bytes);
					for (uint32_t i = 0; i < bytes; ++i) b[i] = micro[(addr + i) & (rt::vu::kVu0MemSize - 1u)];
					++dump0_mpg_[{addr, bytes, fnv64(b.data(), b.size())}];
				}
			}
			return;
		}
		if (unit != 1) return;
		stats_.vu1_mpg_bytes += bytes;
		++vu1_gen_;
		if (!cfg_.vu1_dump_dir.empty()) vu1_dump_mpg(addr, bytes);
	};
	aot_slots_.resize(rt::vu::kMemSize / 8u);
	for (uint32_t i = 0; i < cfg_.vu1_aot_count; ++i)
		if (cfg_.vu1_aot[i].fn) aot_by_pc_.emplace(cfg_.vu1_aot[i].entry_pc & 0x3ff8u, &cfg_.vu1_aot[i]);
	aot0_slots_.resize(rt::vu::kVu0MemSize / 8u);
	for (uint32_t i = 0; i < cfg_.vu0_aot_count; ++i)
		if (cfg_.vu0_aot[i].fn && cfg_.vu0_aot[i].entry_pc < rt::vu::kVu0MemSize)
			aot0_by_pc_.emplace(cfg_.vu0_aot[i].entry_pc & 0xff8u, &cfg_.vu0_aot[i]);
	make_kernel();

	int bad = rt_dmac_attach(dmac_);
	// INTC_STAT/INTC_MASK through the host's kernel pointer, so LoadExecPS2 can replace the
	// kernel object while rt_mem keeps its one registration (rt_mem has no unmap).
	static const RtMmioOps intc_ops = {io_intc_read, io_intc_write, nullptr, nullptr};
	bad |= rt_mem_map_io(mem_, rt::kernel::kIntcStat, 0x20, &intc_ops, &kernel_);
	bad |= rt::vif::attach_mmio(mem_, *vif0_);
	bad |= rt::vif::attach_mmio(mem_, *vif1_);
	static const RtMmioOps gif_ops = {io_gif_read, io_gif_write, nullptr, nullptr};
	static const RtMmioOps gs_ops = {io_gs_read, io_gs_write, nullptr, nullptr};
	static const RtMmioOps timer_ops = {io_timer_read, io_timer_write, nullptr, nullptr};
	bad |= rt_mem_map_io(mem_, rt::gif::GifUnit::kCtrl, 0x100u, &gif_ops, gif_.get());
	bad |= rt_mem_map_io(mem_, GsPrivRegs::kBase, RT_MEM_GSPRIV_SIZE, &gs_ops, gs_.get());
	for (uint32_t t = 0; t < 4; ++t)
		bad |= rt_mem_map_io(mem_, rt::time::kTimerBase + t * rt::time::kTimerStride, 0x40u, &timer_ops, &time_);
	if (bad) err_ = "an MMIO range is taken twice";

	port_.vif[0] = vif0_.get();
	port_.vif[1] = vif1_.get();
	vif_dev_ = rt::vif::make_dmac_device(port_);
	rt_dmac_set_device(dmac_, RT_DMAC_VIF0, &vif_dev_);
	rt_dmac_set_device(dmac_, RT_DMAC_VIF1, &vif_dev_);
	if (cfg_.on_gif_dma) {
		auto* o = new GifObserved{gif_.get(), mem_, &cfg_.on_gif_dma};
		gif_observed_ = std::shared_ptr<void>(o, [](void* q) { delete static_cast<GifObserved*>(q); });
		const RtDmacDevice gif_dev = {&gif_accept_observed, nullptr, o};
		rt_dmac_set_device(dmac_, RT_DMAC_GIF, &gif_dev);
	} else {
		const RtDmacDevice gif_dev = {&gif_accept, nullptr, gif_.get()};
		rt_dmac_set_device(dmac_, RT_DMAC_GIF, &gif_dev);
	}
	// The IPU (movies): registers, FIFO windows and DMAC channels 3/4; its interrupt is INTC
	// line 8 [V pcsx2/Dmac.h:205-214].
	ipu_ = rt_ipu_create();
	if (rt_ipu_attach(ipu_, mem_, dmac_) != 0) err_ = "the IPU windows or DMAC channels 3/4 are taken";
	{
		RtIpuHooks ih{};
		ih.irq = [](void* u) { static_cast<Host*>(u)->kernel_->raise_intc(8); };
		ih.output_ready = [](void* u) { static_cast<Host*>(u)->ipu_kick_ = true; };
		ih.user = this;
		rt_ipu_set_hooks(ipu_, &ih);
	}
	// The fake IOP behind rt_sif (runtime/iop/README.md), booted at construction.
	sif_ = std::make_unique<rt::sif::Transport>(mem_, dmac_);
	if (sif_->attach() != 0) err_ = "the SIF window or DMAC channels 5/6 are taken";
	iop_ = std::make_unique<rt::sif::IopSifCmd>(*sif_);
	cd_ = std::make_unique<rt::cdvd::Drive>([this](uint32_t a, std::span<const uint8_t> b) {
		for (size_t i = 0; i < b.size(); ++i) rt_mem_write(mem_, a + uint32_t(i), 1, b[i]);
		return true;
	});
	hle_ = std::make_unique<rt::iop::IopHle>(*sif_, *iop_, mem_, cd_.get(), &pad_, &mc_);
	hle_->boot();

	const RtDmacHooks dh = {nullptr,
	                        [](void* u, int ch) {
		                        Host* h = static_cast<Host*>(u);
		                        h->kernel_->on_dmac_channel_end(ch);
		                        h->sif_->dmac_channel_end(ch);
	                        },
	                        this};
	rt_dmac_set_hooks(dmac_, &dh);
	code_page_.assign(RT_MEM_RAM_SIZE / RT_MEM_PAGE_SIZE, false);

	api_.abi = RC_ABI_VERSION;
	api_.size = sizeof(RcHostApi);
	api_.mem_read = &Api::mem_read;
	api_.mem_write = &Api::mem_write;
	api_.mem_read128 = &Api::mem_read128;
	api_.mem_write128 = &Api::mem_write128;
	api_.checkpoint = &Api::checkpoint;
	api_.syscall = &Api::syscall;
	api_.miss = &Api::miss;
	api_.fatal = &Api::fatal;
	api_.cop0_read = &Api::cop0_read;
	api_.cop0_write = &Api::cop0_write;
	api_.cop0_op = &Api::cop0_op;
	api_.cpcond0 = &Api::cpcond0;
	api_.cop2_read = &Api::cop2_read;
	api_.cop2_op = &Api::cop2_op;
	api_.cpcond2 = &Api::cpcond2;
	api_.trace_block = &Api::trace_block;
	direct_.state = &vu0s_;
	direct_.slice = cfg_.vu_slice;
	direct_.resume = &Api::vu0_resume;
	api_.vu0_direct = cfg_.vu0_direct ? &direct_ : nullptr;

	build_vtab();
	reset_ctx();
}

// ---- the SIF and kernel-patch syscalls (served here: the host owns the SIF transport) ------
//
// Numbers from PCSX2's bios[] table [V pcsx2/R5900OpcodeImpl.cpp:117-139]:
// 0x5A kCopy, 0x5B GetEntryAddress (RFU090/RFU091), 0x74 SetSyscall (RFU116), 0x76
// sceSifDmaStat, 0x77 sceSifSetDma, 0x78 sceSifSetDChain, 0x79 sceSifSetReg, 0x7A sceSifGetReg,
// 0x6B sceSifStopDma, 0x75 print, 0x7C Deci2Call.
// The game's libsif calls exactly these [V the decompiled code: 0x406038 sceSifInitCmd, 0x406378
// _sceSifSendCmd]; their semantics are the console kernel's as commonly described [T].
bool Host::host_syscall(RcEe* c, uint32_t num) {
	auto arg = [c](int i) { return static_cast<uint32_t>(c->gpr[4 + i].lo); };
	auto ret = [c](int64_t v) { c->gpr[2].lo = static_cast<uint64_t>(v); };
	switch (num) {
	case 0x5A:  // kCopy(dst, src, size): kernel-memory patching (InitAlarm, InitThread); the
	case 0x74:  // SetSyscall(n, fn): the same. rt_kernel serves those services itself, so
		ret(0);  // both are accepted and ignored [I].
		++stats_.kernel_patches;
		return true;
	case 0x5B:  // GetEntryAddress(n): no patchable kernel table here.
		ret(0);
		++stats_.kernel_patches;
		return true;
	case 0x7C:  // Deci2Call(op, args): no DECI2 manager on a retail console; every call fails,
		ret(-1);  // so sceDeci2Open fails and sceTtyWrite returns at once instead of polling
		++stats_.deci2_calls;  // sceDeci2Poll forever [V the decompiled code: 0x405368, 0x405588; I].
		return true;
	case 0x75:  // print(fmt, ...): kernel debug print, dropped.
		ret(0);
		return true;
	case 0x6B:  // sceSifStopDma: nothing is ever in flight here.
		ret(0);
		return true;
	case 0x76:  // sceSifDmaStat(id): every transfer finished at once (< 0) [T].
		ret(-1);
		return true;
	case 0x77: {  // sceSifSetDma(SifDmaTransfer list, count) [T: {src, dest, size, attr}]
		const uint32_t list = arg(0), n = arg(1);
		std::vector<uint8_t> buf;
		for (uint32_t i = 0; i < n && i < 32; ++i) {
			const uint32_t e = list + 16u * i;
			const uint32_t src = static_cast<uint32_t>(rt_mem_read(mem_, e, 4)) & 0x1FFFFFFFu;
			const uint32_t dest = static_cast<uint32_t>(rt_mem_read(mem_, e + 4, 4)) & rt::sif::kIopTagAddrMask;
			const uint32_t size = (static_cast<uint32_t>(rt_mem_read(mem_, e + 8, 4)) + 15u) & ~15u;
			const uint32_t attr = static_cast<uint32_t>(rt_mem_read(mem_, e + 12, 4));
			buf.resize(size);
			for (uint32_t k = 0; k < size; ++k) buf[k] = static_cast<uint8_t>(rt_mem_read(mem_, src + k, 1));
			iop_->sif1_data(dest, buf.data(), size);
			iop_->sif1_block_end(dest, attr);
			++stats_.sif_dma;
		}
		pump_iop();
		ret(n ? int64_t(++sif_dma_id_ & 0x7FFFFFFFu) | 1 : 0);
		return true;
	}
	case 0x78: {  // sceSifSetDChain: re-arm SIF0 (channel 5) as a destination chain with TIE [T]
		rt_dmac_write32(dmac_, RT_DMAC_CH_SIF0 + RT_DMAC_QWC, 0);
		rt_dmac_write32(dmac_, RT_DMAC_CH_SIF0 + RT_DMAC_CHCR,
		                (RT_DMAC_MODE_CHAIN << RT_DMAC_CHCR_MOD_SHIFT) | RT_DMAC_CHCR_TIE | RT_DMAC_CHCR_STR);
		rt_dmac_run(dmac_);
		sif_->deliver();
		ret(0);
		return true;
	}
	case 0x79:  // sceSifSetReg(reg, value)
	case 0x7A: {  // sceSifGetReg(reg)
		const uint32_t reg = arg(0);
		static constexpr uint32_t kRegAddr[5] = {0, rt::sif::kMscom, rt::sif::kSmcom, rt::sif::kMsflg, rt::sif::kSmflg};
		if (num == 0x79) {
			if (reg >= 1 && reg <= 4) sif_->ee_write(kRegAddr[reg], arg(1));
			else sif_sreg_[reg] = arg(1);
			ret(0);
		} else {
			if (reg == 4) {
				// SMFLG. sceSifRebootIop clears SIFINIT and CMDINIT after sending RESET, then
				// polls BOOTEND and, in sceSifInitCmd, CMDINIT [T; V the decompiled code: 0x406038 polls
				// bit 0x20000]. The HLE IOP reboots inside the RESET packet, before those clears,
				// so its SIFCMD start (SMCOM, SIFINIT|CMDINIT) is redone here, once BOOTEND is up
				// and CMDINIT is down: the rebooted IOP's init finishing after the EE's clears.
				uint32_t v = sif_->ee_read(rt::sif::kSmflg);
				if ((v & rt::iop::kStatBootEnd) && !(v & rt::sif::kStatCmdInit)) {
					iop_->init();
					++stats_.iop_reinits;
					v = sif_->ee_read(rt::sif::kSmflg);
				}
				ret(v);
			} else if (reg >= 1 && reg <= 3) ret(sif_->ee_read(kRegAddr[reg]));
			else {
				const auto it = sif_sreg_.find(reg);
				ret(it == sif_sreg_.end() ? 0 : it->second);
			}
		}
		return true;
	}
	default: return false;
	}
}

void Host::run_dmac() {
	rt_dmac_run(dmac_);
	for (int i = 0; ipu_kick_ && i < 64; ++i) {
		ipu_kick_ = false;
		rt_dmac_run(dmac_);
	}
}

// The fake IOP has no thread of its own: whatever the EE's SIF DMA delivered is processed at
// the next host call (a store, a syscall, a checkpoint), which is when an EE polling loop next
// looks at the answer. The replies go out by SIF0 DMA and end in the kernel's DMAC handler.
void Host::pump_iop() {
	if (!iop_ || iop_->queued() == 0) return;
	stats_.iop_packets += static_cast<uint64_t>(iop_->run());
	rt_dmac_run(dmac_);
}

void Host::reset_ctx() {
	c_ = RcEe{};
	c_.vu0.vf[0].hi = uint64_t(0x3F800000u) << 32;  // VF0 = (0, 0, 0, 1.0)
	c_.vtab_r = vtab_r_.data();
	c_.vtab_w = vtab_w_.data();
	c_.api = &api_;
	c_.host = this;
}

void Host::make_kernel() {
	kernel_ = std::make_unique<Kernel>(mem_, &time_, dmac_, gs_.get());
	rt::kernel::KernelHooks kh;
	kh.call_guest = [this](RcEe*) { dispatch_loop(true); };
	kh.flush_cache = [this](uint32_t) { ++stats_.flush_cache; };
	kh.unknown_syscall = [this](uint32_t num, uint32_t pc) {
		++stats_.unknown_syscalls;
		UnknownSyscall& u = unknown_sc_[num];
		if (u.calls++ == 0) u.first_pc = pc;
	};
	kh.exit = [this](int32_t code) {
		exit_code_ = code;
		halt(Stop::Exit);
	};
	kh.resumable = [this](uint32_t pc) { return resumable(pc); };
	kernel_->set_hooks(std::move(kh));
}

Host::~Host() {
	vu1_capture_end();
	vu0_capture_end();
	if (dmac_) rt_dmac_set_hooks(dmac_, nullptr);
	hle_.reset();
	iop_.reset();
	sif_.reset();
	if (ipu_) rt_ipu_destroy(ipu_);
	kernel_.reset();
	if (dmac_) rt_dmac_destroy(dmac_);
	if (mem_) rt_mem_destroy(mem_);
	rt::os::dl_close(dl_);
}

// One host pointer per 4 KiB page: RAM (every mirror rt_mem translates) and the scratchpad.
// vtab_w then drops every mirror of a code page (protect_code), so guest stores into translated
// code take the slow path, where they are the self-modifying-code event.
void Host::build_vtab() {
	vtab_r_.assign(size_t(1) << 20, nullptr);
	for (uint32_t p = 0; p < (1u << 20); ++p) vtab_r_[p] = rt_mem_page(mem_, p << 12);
	vtab_w_ = vtab_r_;
	protect_code();
}

void Host::protect_code() {
	stats_.code_pages = 0;
	for (bool b : code_page_) stats_.code_pages += b ? 1u : 0u;
	for (uint32_t p = 0; p < (1u << 20); ++p) {
		vtab_w_[p] = vtab_r_[p];
		if (vtab_r_[p] && is_code_page(p << 12)) vtab_w_[p] = nullptr;
	}
}

// A store on a code page that misses every executable segment's bytes is data sharing the
// page (TTT: the data segment starts 0x14 bytes after the code ends, on the same 4 KiB page):
// it is performed on the slow path, not taken as self-modifying code.
bool Host::is_code_addr(uint32_t va, uint32_t size) const {
	const RtMemTarget t = rt_mem_translate(va);
	if (t.region != RT_MEM_RAM) return false;
	for (const Seg& sg : segs_) {
		if (!(sg.flags & 1u)) continue;
		const RtMemTarget st = rt_mem_translate(sg.vaddr);
		if (st.region != RT_MEM_RAM) continue;
		if (uint64_t(t.offset) + size > st.offset && t.offset < uint64_t(st.offset) + sg.memsz) return true;
	}
	return false;
}

bool Host::is_code_page(uint32_t va) const {
	const RtMemTarget t = rt_mem_translate(va);
	if (t.region != RT_MEM_RAM) return false;
	const size_t pg = t.offset / RT_MEM_PAGE_SIZE;
	return pg < code_page_.size() && code_page_[pg];
}

bool Host::load_module(const std::string& path) {
	dl_ = rt::os::dl_open(path);
	if (!dl_) {
		err_ = std::string("dlopen: ") + rt::os::dl_error();
		return false;
	}
	void* sym = rt::os::dl_sym(dl_, RC_MODULE_INIT_SYMBOL);
	RcModuleInit init = nullptr;
	std::memcpy(&init, &sym, sizeof init);
	if (!init) {
		err_ = path + " has no " RC_MODULE_INIT_SYMBOL;
		return false;
	}
	mod_ = init(&api_);
	if (!mod_ || mod_->abi != RC_ABI_VERSION) {
		mod_ = nullptr;
		err_ = path + ": ABI mismatch";
		return false;
	}
	bind_overrides();
	return true;
}

// ---- function overrides (TRANSLATOR.md 4.11) -----------------------------------------------------

int Host::override_entry(RcEe* c, uint32_t depth, void* user) {
	Override& o = *static_cast<Override*>(user);
	o.host->fp_leave();  // a host entry: VU0's Tier C FP mode may still be set
	++o.calls;
	return o.fn(c, depth);
}

void Host::bind_overrides() {
	for (auto& [pc, o] : overrides_) {
		o->slot = rc_override_find(mod_, pc);
		if (o->slot) {
			o->slot->fn = &Host::override_entry;
			o->slot->user = o.get();
		}
	}
}

bool Host::set_override(uint32_t pc, OverrideFn fn) {
	auto it = overrides_.find(pc);
	if (!fn) {
		if (it != overrides_.end()) {
			if (it->second->slot) {
				it->second->slot->fn = nullptr;
				it->second->slot->user = nullptr;
			}
			overrides_.erase(it);
		}
		return rc_override_find(mod_, pc) != nullptr;
	}
	if (it == overrides_.end()) it = overrides_.emplace(pc, std::make_unique<Override>()).first;
	Override& o = *it->second;
	o.host = this;
	o.pc = pc;
	o.fn = std::move(fn);
	bind_overrides();
	return o.slot != nullptr;
}

bool Host::override_bound(uint32_t pc) const {
	auto it = overrides_.find(pc);
	return it != overrides_.end() && it->second->slot != nullptr;
}

uint64_t Host::override_calls(uint32_t pc) const {
	auto it = overrides_.find(pc);
	return it == overrides_.end() ? 0 : it->second->calls;
}

bool Host::call_translated(RcEe* c, uint32_t pc, uint32_t depth) {
	const uint32_t ret = static_cast<uint32_t>(c->gpr[31].lo);
	RcOverride* slot = rc_override_find(mod_, pc);
	RcOverrideFn keep = slot ? slot->fn : nullptr;
	if (slot) slot->fn = nullptr;
	c->pc = pc;
	c->xfer_from = pc;
	if (depth + 1u >= RC_MAX_DEPTH) {
		c->pc = pc | RC_PC_UNWIND;  // as RC_CALL_DISPATCH: the dispatcher continues at pc
	} else {
		mod_->dispatch(c, static_cast<uint16_t>(RC_XFER_CALL), depth + 1u);
		fp_leave();
	}
	if (slot) slot->fn = keep;
	return c->pc == ret;
}

bool Host::load_elf(const std::string& path) {
	std::ifstream in(path, std::ios::binary);
	if (!in) {
		err_ = "cannot open " + path;
		return false;
	}
	std::vector<uint8_t> b((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
	return load_elf_bytes(b);
}

// ELF32 LE (EM_MIPS, as rc-codegen's loader takes it): each PT_LOAD copies filesz bytes and
// zeroes the rest up to memsz (the bss) [T System V ABI; the console's loader does the same,
// V Play! PS2OS.cpp LoadELF reads the same program headers]. Segments with PF_X (bit 0) are
// the code: their pages become write-protected.
bool Host::load_elf_bytes(const std::vector<uint8_t>& b) {
	if (b.size() < 52 || std::memcmp(b.data(), "\x7f" "ELF", 4) != 0 || b[4] != 1 || b[5] != 1) {
		err_ = "not an ELF32 LE file";
		return false;
	}
	entry_ = rd32le(&b[24]);
	const uint32_t phoff = rd32le(&b[28]);
	const unsigned phentsize = b[42] | (b[43] << 8), phnum = b[44] | (b[45] << 8);
	segs_.clear();
	code_page_.assign(RT_MEM_RAM_SIZE / RT_MEM_PAGE_SIZE, false);
	for (unsigned i = 0; i < phnum; ++i) {
		const size_t at = size_t(phoff) + size_t(i) * phentsize;
		if (at + 32 > b.size() || rd32le(&b[at]) != 1u) continue;
		const uint32_t off = rd32le(&b[at + 4]), vaddr = rd32le(&b[at + 8]);
		const uint32_t filesz = rd32le(&b[at + 16]), memsz = rd32le(&b[at + 20]), flags = rd32le(&b[at + 24]);
		if (uint64_t(off) + filesz > b.size() || filesz > memsz || uint64_t(vaddr) + memsz > 0x100000000ull) {
			err_ = "bad segment";
			return false;
		}
		for (uint32_t k = 0; k < memsz; ++k) {
			const RtMemTarget t = rt_mem_translate(vaddr + k);
			uint8_t* page = t.region == RT_MEM_RAM ? rt_mem_page(mem_, vaddr + k) : nullptr;
			if (!page) {
				err_ = "segment outside RAM";
				return false;
			}
			page[(vaddr + k) & 0xFFFu] = k < filesz ? b[off + k] : 0;
			if (flags & 1u) code_page_[t.offset / RT_MEM_PAGE_SIZE] = true;
		}
		segs_.push_back({vaddr, memsz, flags});
	}
	sha256(b.data(), b.size(), elf_sha_);
	elf_loaded_ = true;
	if (!vtab_r_.empty()) protect_code();
	return true;
}

bool Host::check_pair() {
	if (!mod_ || !elf_loaded_) {
		err_ = "module and ELF must both be loaded";
		return false;
	}
	if (std::memcmp(mod_->elf_sha256, elf_sha_, 32) != 0) {
		err_ = "the module was not translated from this ELF (elf_sha256 differs)";
		return false;
	}
	auto in_code = [this](uint32_t pc) {
		for (const Seg& s : segs_)
			if ((s.flags & 1u) && pc >= s.vaddr && uint64_t(pc) + 4 <= uint64_t(s.vaddr) + s.memsz) return true;
		return false;
	};
	for (uint32_t i = 0; i < mod_->n_entries; ++i) {
		if (!in_code(mod_->entries[i].pc)) {
			char buf[96];
			std::snprintf(buf, sizeof buf, "entry 0x%08x lies outside the ELF's code", mod_->entries[i].pc);
			err_ = buf;
			return false;
		}
	}
	if (!resumable(entry_)) {
		err_ = "the ELF entry point is no entry of the module";
		return false;
	}
	return true;
}

// The argument block, as the console's SetupThread fills crt0's: argc, then argv[0..argc-1]
// and a NULL, then the strings [T Play! PS2OS.cpp SetupThread; ps2sdk crt0's _args layout,
// read for the layout only, nothing copied]. At most 16 arguments and 256 string bytes, as
// that block holds [T].
void Host::write_args(uint32_t at, const std::vector<std::string>& argv, uint32_t& argv_ptr) {
	constexpr size_t kMaxArgs = 16, kPayload = 256;
	const size_t n = std::min(argv.size(), kMaxArgs);
	uint32_t str = at + 4u + uint32_t(kMaxArgs) * 4u;
	const uint32_t str_end = str + uint32_t(kPayload);
	uint32_t argc = 0;
	for (size_t i = 0; i < n; ++i) {
		const std::string& s = argv[i];
		if (str + s.size() + 1 > str_end) break;
		rt_mem_write(mem_, at + 4u + argc * 4u, 4, str);
		for (char ch : s) rt_mem_write(mem_, str++, 1, static_cast<uint8_t>(ch));
		rt_mem_write(mem_, str++, 1, 0);
		++argc;
	}
	rt_mem_write(mem_, at + 4u + argc * 4u, 4, 0);  // argv[argc] = NULL
	rt_mem_write(mem_, at, 4, argc);
	argv_ptr = at + 4u;
	args_argc_ = argc;
}

void Host::on_miss(RcEe* c, uint32_t target, uint32_t from, uint32_t kind) {
	++stats_.misses;
	LearnedEntry& e = learned_[target];
	if (e.hits == 0) {
		e.address = target;
		e.kind = kind;
		e.from = from;
	}
	if (e.hits < 65535u) ++e.hits;
	if (cfg_.miss_policy == MissPolicy::Stop || kernel_->in_handler() || kernel_->current_thread() <= 0) {
		miss_target_ = target;
		miss_from_ = from;
		halt(Stop::Miss);
		return;
	}
	// The thread cannot go on without code at target: it ends as if it had returned from its
	// entry function (kThreadExitPc: ExitThread), and the others keep running.
	++stats_.threads_ended;
	ended_thread_ = kernel_->current_thread();
	c->pc = rt::kernel::kThreadExitPc | RC_PC_UNWIND;
}

void Host::on_smc(RcEe* c, uint32_t a, uint32_t size, uint64_t v) {
	// DESIGN-v3 5.3: a store into translated code is recorded and stops the run (the FlushCache
	// audit and the J/JAL retarget rule are planned, N4). The store is not performed.
	if (stop_ == Stop::None) smc_ = SmcEvent{a, size, v, c->xfer_from};
	halt(Stop::Smc);
	set_budget(0);  // generated code does not look at c->pc after a store: the next checkpoint stops
}

std::vector<LearnedEntry> Host::learned() const {
	std::vector<LearnedEntry> v;
	for (const auto& [a, e] : learned_) v.push_back(e);
	return v;
}

// [[learned]] tables of the facts format: address (code), via (jr, jalr, eret, other), hits
// (1-65,535), sorted by address and unique. The file's header and marker lines are rc-analyze's
// (planned), which merges these tables into facts.toml on the player's machine.
std::string Host::learned_facts() const {
	std::string s;
	for (const auto& [a, e] : learned_) {
		char buf[96];
		std::snprintf(buf, sizeof buf, "[[learned]]\naddress = 0x%08X\nvia = \"%s\"\nhits = %u\n\n", e.address,
		              via_name(e.kind), e.hits);
		s += buf;
	}
	return s;
}

// LoadExecPS2(filename, argc, argv) [V R5900OpcodeImpl.cpp:94 number 6; arguments T]. The
// syscall itself only reads the arguments and resolves the program; the replacement happens at
// depth 0 (do_exec), after every native frame of the old module has returned.
bool Host::load_exec(RcEe* c) {
	if (!cfg_.exec || kernel_->in_handler()) return false;
	auto rd_str = [this](uint32_t a) {
		std::string s;
		for (uint32_t i = 0; i < 255; ++i) {
			const char ch = static_cast<char>(rt_mem_read(mem_, a + i, 1));
			if (!ch) break;
			s += ch;
		}
		return s;
	};
	const uint32_t name = static_cast<uint32_t>(c->gpr[4].lo);
	const int32_t argc = static_cast<int32_t>(c->gpr[5].lo);
	const uint32_t argv = static_cast<uint32_t>(c->gpr[6].lo);
	std::vector<std::string> args{rd_str(name)};
	for (int32_t i = 0; i < argc && i < 15; ++i)
		args.push_back(rd_str(static_cast<uint32_t>(rt_mem_read(mem_, argv + 4u * uint32_t(i), 4))));
	ExecImage img;
	if (!cfg_.exec(args[0], img)) return false;
	exec_img_ = std::move(img);
	exec_argv_ = std::move(args);
	exec_pending_ = true;
	c->pc |= RC_PC_UNWIND;
	return true;
}

// "Replace the module": the old module is closed, main RAM is cleared, the new ELF is loaded and
// paired with the new module, the kernel starts afresh (threads, semaphores, handlers; rt_time,
// the DMAC and the devices keep their state), and thread 1 boots at the new entry with argv =
// {filename, args...} [T: the console's LoadExecPS2 resets the kernel and runs the new ELF].
bool Host::do_exec() {
	exec_pending_ = false;
	++stats_.execs;
	mod_ = nullptr;
	rt::os::dl_close(dl_);
	dl_ = nullptr;
	uint32_t ram_size = 0;
	uint8_t* ram = rt_mem_region(mem_, RT_MEM_RAM, &ram_size);
	if (ram) std::memset(ram, 0, ram_size);
	if (!load_module(exec_img_.module_path) || !load_elf_bytes(exec_img_.elf)) return false;
	make_kernel();
	reset_ctx();
	if (!check_pair()) return false;
	boot(exec_argv_);
	return true;
}

void Host::boot(const std::vector<std::string>& argv) {
	kernel_->boot(&c_, entry_, cfg_.main_sp, 0);
	uint32_t argv_ptr = 0;
	write_args(cfg_.args_base, argv, argv_ptr);
	c_.gpr[4].lo = args_argc_;  // $a0 = argc, $a1 = argv, as ExecPS2 starts a program [T]
	c_.gpr[5].lo = argv_ptr;
	set_budget(cap());
}

// ---- budget and time ------------------------------------------------------------------------------

void Host::sync() {
	const int64_t used = last_budget_ - c_.budget;
	if (used > 0) time_.charge_units(static_cast<uint64_t>(used));
	last_budget_ = c_.budget;
}

void Host::set_budget(int64_t b) {
	c_.budget = b;
	last_budget_ = b;
}

int64_t Host::cap() const {
	if (kernel_->deliverable()) return 0;
	return std::min<int64_t>(cfg_.quantum, time_.budget_to_deadline());
}

void Host::recap() {
	const int64_t b = cap();
	if (b < c_.budget) {
		++stats_.budget_caps;
		set_budget(b);
	}
}

void Host::halt(Stop why) {
	if (stop_ == Stop::None) stop_ = why;
	c_.pc |= RC_PC_UNWIND;
}

bool Host::resumable(uint32_t pc) const {
	if (!mod_) return false;
	const RcEntry* e = mod_->entries;
	const RcEntry* end = e + mod_->n_entries;
	const RcEntry* it = std::lower_bound(e, end, pc, [](const RcEntry& x, uint32_t v) { return x.pc < v; });
	return it != end && it->pc == pc;
}

// ---- the dispatcher loops ---------------------------------------------------------------------

// The outer loop (nested = false) runs threads until a stop; the nested one (a handler, from
// KernelHooks::call_guest inside checkpoint) runs until the guest returns to kHandlerReturnPc.
void Host::dispatch_loop(bool nested) {
	RcEe* c = &c_;
	while (stop_ == Stop::None) {
		if (!nested && exec_pending_) {
			if (!do_exec()) {
				fatal_code_ = 0x600u;  // LoadExecPS2's program could not be loaded or paired
				halt(Stop::Fatal);
				return;
			}
			continue;
		}
		const uint32_t pc = c->pc & ~RC_PC_UNWIND;
		c->pc = pc;
		if (nested && pc == rt::kernel::kHandlerReturnPc) return;
		if (!nested && rt::kernel::is_sentinel(pc)) {
			sync();
			++stats_.sentinel_steps;
			if (!kernel_->sentinel(c)) {
				if (stop_ == Stop::None) halt(Stop::Idle);
				return;
			}
			if (cfg_.on_checkpoint && cfg_.on_checkpoint()) {  // limits hold while every thread waits
				halt(Stop::Limit);
				return;
			}
			set_budget(cap());
			continue;
		}
		if (stats_.dispatches + stats_.nested_dispatches >= cfg_.max_dispatches) {
			halt(Stop::Limit);
			return;
		}
		++(nested ? stats_.nested_dispatches : stats_.dispatches);
		c->xfer_from = pc;
		mod_->dispatch(c, static_cast<uint16_t>(RC_XFER_RESUME), 0);
		fp_leave();  // the host's FP mode back after the last VCALLMS of this dispatch
		if (c->pc & RC_PC_UNWIND) ++stats_.unwinds;
	}
}

Stop Host::run() {
	if (!err_.empty()) return Stop::Fatal;
	if (!check_pair()) return Stop::Fatal;
	stop_ = Stop::None;
	// The DMAC is enabled by the console's boot code before a game runs [T].
	rt_mem_write(mem_, RT_DMAC_D_CTRL, 4, RT_DMAC_CTRL_DMAE);
	boot(cfg_.argv);
	dispatch_loop(false);
	sync();
	return stop_;
}

}  // namespace rt::host

namespace rt::host {

namespace {
const char* thread_state_name(rt::kernel::ThreadState st) {
	using S = rt::kernel::ThreadState;
	switch (st) {
	case S::Free: return "free";
	case S::Dormant: return "dormant";
	case S::Ready: return "ready";
	case S::Waiting: return "wait_sema";
	case S::Sleeping: return "sleep";
	case S::Suspended: return "suspended";
	case S::SuspendedWaiting: return "suspended_wait_sema";
	case S::SuspendedSleeping: return "suspended_sleep";
	}
	return "?";
}

uint32_t mmio32(RtMem* m, uint32_t va) { return static_cast<uint32_t>(rt_mem_read(m, va, 4)); }
}  // namespace

std::string Host::state_dump() {
	std::string o;
	char b[256];
	auto line = [&](const char* fmt, auto... a) {
		std::snprintf(b, sizeof b, fmt, a...);
		o += b;
	};
	using ull = unsigned long long;
	const rt::kernel::Kernel& k = *kernel_;
	line("dump vblank %llu ee_cycles %llu dispatches %llu checkpoints %llu syscalls %llu\n", ull(time_.vblank_count()),
	     ull(time_.now()), ull(stats_.dispatches), ull(stats_.checkpoints), ull(stats_.syscalls));
	line("dump misses %llu threads_ended %llu last_ended_thread %d unknown_syscalls %llu stop %s\n",
	     ull(stats_.misses), ull(stats_.threads_ended), ended_thread_, ull(stats_.unknown_syscalls), stop_name(stop_));
	for (const auto& [a, e] : learned_)
		line("dump miss target 0x%08x from 0x%08x hits %u\n", a, e.from, e.hits);
	const int cur = k.current_thread();
	line("dump kernel current %d in_handler %d status 0x%08x intc_stat 0x%04x intc_mask 0x%04x alarms %d "
	     "intc_handlers %zu dmac_handlers %zu switches %llu idle_steps %llu\n",
	     cur, k.in_handler() ? 1 : 0, k.status(), k.intc_stat(), k.intc_mask(), k.alarms_armed(), k.intc_handlers(),
	     k.dmac_handlers(), ull(k.stats().switches), ull(k.stats().idle_steps));
	std::string rq;
	for (int id : k.ready_queue()) rq += " " + std::to_string(id);
	o += "dump ready_queue" + (rq.empty() ? std::string(" -") : rq) + "\n";
	for (int id = 1; id < rt::kernel::kMaxThreads; ++id) {
		const rt::kernel::ThreadInfo& t = k.thread(id);
		if (t.state == rt::kernel::ThreadState::Free) continue;
		const bool run = id == cur;
		const uint32_t pc = run ? (c_.pc & ~uint32_t(RC_PC_UNWIND)) : k.thread_pc(id);
		const uint32_t ra = run ? static_cast<uint32_t>(c_.gpr[31].lo) : k.thread_ra(id);
		line("dump thread %d %s%s prio %d init_prio %d wait_sema %d wakeups %u pc 0x%08x ra 0x%08x entry 0x%08x\n", id,
		     thread_state_name(t.state), run ? " (running)" : "", t.priority, t.init_priority, t.wait_sema,
		     t.wakeup_count, pc, ra, t.entry);
	}
	for (int id = 0; id < rt::kernel::kMaxSemas; ++id) {
		const rt::kernel::SemaInfo& s = k.sema(id);
		if (!s.valid) continue;
		std::string w;
		for (int t : s.waiters) w += " " + std::to_string(t);
		line("dump sema %d count %d max %d init %d waiters", id, s.count, s.max_count, s.init_count);
		o += (w.empty() ? std::string(" -") : w) + "\n";
	}
	static const struct {
		const char* name;
		uint32_t base;
	} chs[] = {{"vif0", RT_DMAC_CH_VIF0},       {"vif1", RT_DMAC_CH_VIF1},     {"gif", RT_DMAC_CH_GIF},
	           {"ipu_from", RT_DMAC_CH_FROM_IPU}, {"ipu_to", RT_DMAC_CH_TO_IPU}, {"sif0", RT_DMAC_CH_SIF0},
	           {"sif1", RT_DMAC_CH_SIF1},       {"sif2", RT_DMAC_CH_SIF2},     {"spr_from", RT_DMAC_CH_FROM_SPR},
	           {"spr_to", RT_DMAC_CH_TO_SPR}};
	line("dump dmac d_ctrl 0x%08x d_stat 0x%08x d_pcr 0x%08x d_rbsr 0x%08x d_rbor 0x%08x dmac_ends %llu\n",
	     rt_dmac_read32(dmac_, RT_DMAC_D_CTRL), rt_dmac_read32(dmac_, RT_DMAC_D_STAT),
	     rt_dmac_read32(dmac_, RT_DMAC_D_PCR), rt_dmac_read32(dmac_, RT_DMAC_D_RBSR),
	     rt_dmac_read32(dmac_, RT_DMAC_D_RBOR), ull(k.dmac_ends()));
	for (const auto& ch : chs)
		line("dump dmac %s chcr 0x%08x madr 0x%08x qwc 0x%x tadr 0x%08x\n", ch.name,
		     rt_dmac_read32(dmac_, ch.base + RT_DMAC_CHCR), rt_dmac_read32(dmac_, ch.base + RT_DMAC_MADR),
		     rt_dmac_read32(dmac_, ch.base + RT_DMAC_QWC), rt_dmac_read32(dmac_, ch.base + RT_DMAC_TADR));
	// Status registers only (VIF0_STAT, VIF1_STAT, GIF_STAT, GS CSR): no read side effect. The GS
	// IMR is write-only (GsGetIMR's shadow is the kernel's).
	line("dump vif0_stat 0x%08x vif1_stat 0x%08x gif_stat 0x%08x gs_csr 0x%08x\n", mmio32(mem_, 0x10003800u),
	     mmio32(mem_, 0x10003C00u), mmio32(mem_, 0x10003020u), mmio32(mem_, 0x12001000u));
	line("dump vu1 starts %llu ends %llu xgkicks %llu vu0_calls %llu vu0_unfinished %llu\n", ull(stats_.vu1_starts),
	     ull(stats_.vu1_ends), ull(stats_.vu1_xgkicks), ull(stats_.vu0_calls), ull(stats_.vu0_unfinished));
	line("dump sif iop_queued %zu sif0_pending_qwords %zu iop_packets %llu sif_dma %llu iop_resets %u\n", iop_->queued(),
	     sif_->sif0_pending_qwords(), ull(stats_.iop_packets), ull(stats_.sif_dma), iop_->resets());
	for (const auto& [key, n] : iop_->rpc_calls())
		line("dump rpc server 0x%08x fn 0x%x calls %llu\n", uint32_t(key >> 32), uint32_t(key), ull(n));
	const uint64_t n = std::min<uint64_t>(sc_ring_n_, kSyscallRing);
	for (uint64_t i = sc_ring_n_ - n; i < sc_ring_n_; ++i) {
		const SyscallRec& r = sc_ring_[i % kSyscallRing];
		line("dump syscall vblank %llu thread %d num 0x%02x pc 0x%08x a0 0x%08x a1 0x%08x a2 0x%08x a3 0x%08x\n",
		     ull(r.vblank), r.thread, r.num, r.pc, r.a0, r.a1, r.a2, r.a3);
	}
	return o;
}

}  // namespace rt::host

// ---- the in-process machine snapshot (O3d) ----------------------------------------------------------

namespace rt::host {


std::shared_ptr<const Host::Snapshot> Host::save_state() {
	if (!mem_ || !dmac_ || !ipu_ || kernel_->in_handler() || exec_pending_ || stop_ != Stop::None) return nullptr;
	// No sync(): the budget used since the last host call is the caller's to charge or drop (a
	// checkpoint refills the budget after on_checkpoint); the copy keeps it as it is.
	auto s = std::make_shared<Snapshot>();
	s->owner = this;
	s->mem.reset(rt_mem_clone(mem_));
	s->dmac.reset(rt_dmac_clone(dmac_));
	s->ipu.reset(rt_ipu_clone(ipu_));
	if (!s->mem || !s->dmac || !s->ipu) return nullptr;
	s->time = time_;
	s->sink = sink_;
	if (gs_) s->gs = SnapAccess::copy(*gs_);
	if (gif_) s->gif = SnapAccess::copy(*gif_);
	if (vif0_) s->vif0 = SnapAccess::copy(*vif0_);
	if (vif1_) s->vif1 = SnapAccess::copy(*vif1_);
	if (vu1_) s->vu1 = SnapAccess::copy(*vu1_);
	if (vu0_) s->vu0 = SnapAccess::copy(*vu0_);
	s->vu0s = vu0s_;
	if (kernel_) s->kernel = SnapAccess::copy(*kernel_);
	if (sif_) s->sif = SnapAccess::copy(*sif_);
	if (iop_) s->iop = SnapAccess::copy(*iop_);
	if (cd_) s->cd = SnapAccess::copy(*cd_);
	s->pad = SnapAccess::copy(pad_);
	s->mc = SnapAccess::copy(mc_);
	s->mc->ForgetFiles();  // the open card files stay the live object's (no card in online play)
	if (hle_) s->hle = SnapAccess::copy(*hle_);
	s->c = c_;
	s->sif_sreg = sif_sreg_;
	s->sif_dma_id = sif_dma_id_;
	s->ipu_kick = ipu_kick_;
	s->last_budget = last_budget_;
	s->ended_thread = ended_thread_;
	return s;
}

namespace {
// Into an existing copy when there is one (no allocation), else a new copy.
template <class T>
void snap_keep(std::unique_ptr<T>& dst, const T& src) {
	if (dst) SnapAccess::assign(*dst, src);
	else dst = SnapAccess::copy(src);
}
}  // namespace

std::shared_ptr<const Host::Snapshot> Host::save_state(std::shared_ptr<const Snapshot> reuse) {
	if (!reuse || reuse.use_count() != 1 || reuse->owner != this || !reuse->mem || !reuse->dmac || !reuse->ipu ||
	    reuse->ring_id)
		return save_state();
	if (!mem_ || !dmac_ || !ipu_ || kernel_->in_handler() || exec_pending_ || stop_ != Stop::None) return nullptr;
	auto s = std::const_pointer_cast<Snapshot>(reuse);
	rt_mem_assign(s->mem.get(), mem_);
	save_objects(*s, true);
	return s;
}

// Everything but rt_mem, into s (its old copies assigned in place when reuse).
bool Host::save_objects(Snapshot& sn, bool reuse) {
	Snapshot* s = &sn;
	if (reuse) {
		rt_dmac_assign(s->dmac.get(), dmac_);
		rt_ipu_assign(s->ipu.get(), ipu_);
	} else {
		s->dmac.reset(rt_dmac_clone(dmac_));
		s->ipu.reset(rt_ipu_clone(ipu_));
		if (!s->dmac || !s->ipu) return false;
	}
	s->time = time_;
	s->sink = sink_;
	if (gs_) snap_keep(s->gs, *gs_);
	if (gif_) snap_keep(s->gif, *gif_);
	if (vif0_) snap_keep(s->vif0, *vif0_);
	if (vif1_) snap_keep(s->vif1, *vif1_);
	if (vu1_) snap_keep(s->vu1, *vu1_);
	if (vu0_) snap_keep(s->vu0, *vu0_);
	s->vu0s = vu0s_;
	if (kernel_) snap_keep(s->kernel, *kernel_);
	if (sif_) snap_keep(s->sif, *sif_);
	if (iop_) snap_keep(s->iop, *iop_);
	if (cd_) snap_keep(s->cd, *cd_);
	snap_keep(s->pad, pad_);
	snap_keep(s->mc, mc_);
	s->mc->ForgetFiles();
	if (hle_) snap_keep(s->hle, *hle_);
	s->c = c_;
	s->sif_sreg = sif_sreg_;
	s->sif_dma_id = sif_dma_id_;
	s->ipu_kick = ipu_kick_;
	s->last_budget = last_budget_;
	s->ended_thread = ended_thread_;
	return true;
}

std::shared_ptr<const Host::Snapshot> Host::save_state_ring(std::shared_ptr<const Snapshot> reuse, size_t slots) {
	if (!ram_track_) return nullptr;
	if (!mem_ || !dmac_ || !ipu_ || kernel_->in_handler() || exec_pending_ || stop_ != Stop::None) return nullptr;
	if (!ring_) ring_ = std::make_unique<PageRing>(*ram_track_, slots);
	std::shared_ptr<Snapshot> s;
	const bool reuse_ok = reuse && reuse.use_count() == 1 && reuse->owner == this && reuse->mem && reuse->dmac &&
	                      reuse->ipu && reuse->ring_id;
	if (reuse_ok) {
		s = std::const_pointer_cast<Snapshot>(reuse);
		rt_mem_assign_except_ram(s->mem.get(), mem_);
	} else {
		s = std::make_shared<Snapshot>();
		s->owner = this;
		s->mem.reset(rt_mem_clone_except_ram(mem_));
		if (!s->mem) return nullptr;
	}
	if (!save_objects(*s, reuse_ok)) return nullptr;
	s->ring_id = ring_->save();
	return s;
}

bool Host::ring_holds(const Snapshot& s) const { return s.ring_id && ring_ && ring_->has(s.ring_id); }

void Host::ring_reset() {
	if (ring_) ring_->reset();
}

bool Host::load_state(const Snapshot& s) {
	if (s.owner != this || kernel_->in_handler() || exec_pending_ || stop_ != Stop::None) return false;
	if (s.ring_id && !ring_holds(s)) return false;
	fp_leave();
	if (s.ring_id) {
		ring_->restore(s.ring_id);  // main RAM by pages
		rt_mem_assign_except_ram(mem_, s.mem.get());
	} else {
		if (ring_) ring_->reset();  // RAM written whole: the ring starts again
		rt_mem_assign(mem_, s.mem.get());
	}
	rt_dmac_assign(dmac_, s.dmac.get());
	rt_ipu_assign(ipu_, s.ipu.get());
	time_ = s.time;
	sink_ = s.sink;
	if (gs_ && s.gs) SnapAccess::assign(*gs_, *s.gs);
	if (gif_ && s.gif) SnapAccess::assign(*gif_, *s.gif);
	if (vif0_ && s.vif0) SnapAccess::assign(*vif0_, *s.vif0);
	if (vif1_ && s.vif1) SnapAccess::assign(*vif1_, *s.vif1);
	if (vu1_ && s.vu1) SnapAccess::assign(*vu1_, *s.vu1);
	if (vu0_ && s.vu0) SnapAccess::assign(*vu0_, *s.vu0);
	vu0s_ = s.vu0s;
	if (kernel_ && s.kernel) SnapAccess::assign(*kernel_, *s.kernel);
	if (sif_ && s.sif) SnapAccess::assign(*sif_, *s.sif);
	if (iop_ && s.iop) SnapAccess::assign(*iop_, *s.iop);
	if (cd_ && s.cd) SnapAccess::assign(*cd_, *s.cd);
	SnapAccess::assign(pad_, *s.pad);
	mc_.CloseFiles();
	SnapAccess::assign(mc_, *s.mc);
	if (hle_ && s.hle) SnapAccess::assign(*hle_, *s.hle);
	c_ = s.c;
	sif_sreg_ = s.sif_sreg;
	sif_dma_id_ = s.sif_dma_id;
	ipu_kick_ = s.ipu_kick;
	last_budget_ = s.last_budget;
	ended_thread_ = s.ended_thread;
	// The micro memories changed under the translated-code caches: look the functions up again.
	++vu1_gen_;
	vu0_code_changed();
	// The guest code on the host stack now belongs to the state left: it unwinds, and the
	// dispatcher resumes the restored thread at its PC.
	c_.pc |= RC_PC_UNWIND;
	return true;
}

}  // namespace rt::host
