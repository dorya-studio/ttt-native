// SPDX-License-Identifier: GPL-3.0-or-later
//
// The in-process machine snapshot (host.cpp) as bytes, for the VS-select snapshot file
// (rt-boot's vs_snap.h). Each object's walk lists its
// state; what it leaves out is the live object's and must be: host pointers (the objects point at
// each other), callbacks (the servers, handlers and hooks the host's set-up and the IOP's boot
// register), configuration (set from the command line) and host files (the card's). Where a table
// of those must match the file's (the RPC servers, the command handlers, the DMAC's devices), the
// walk checks it.
#include <cstddef>
#include <cstring>

#include "rt_snap.hpp"
#include "snapshot.h"

namespace rt::host {

using rt::snap::Archive;
using rt::snap::fields;

namespace {
// The pad's DMA buffers are host pointers into EE RAM: written as offsets from the live RAM.
thread_local uint8_t* g_ram = nullptr;
thread_local size_t g_ram_size = 0;

// An EE context's guest part (what the generated code reads and writes: up to the host pointers).
void ee_regs(Archive& a, RcEe& c) {
	a.raw(&c, offsetof(RcEe, vtab_r));
}
}  // namespace

template <>
void SnapAccess::io<rt::kernel::Kernel>(Archive& a, rt::kernel::Kernel& k) {
	a.tag("KERN");
	fields(a, k.stats_);
	const size_t nt = a.count(k.threads_.size(), 4096);
	if (a.reading()) k.threads_.resize(nt);
	for (auto& t : k.threads_) fields(a, t.info, t.ctx);
	fields(a, k.ready_, k.cur_);
	const size_t ns = a.count(k.semas_.size(), 4096);
	if (a.reading()) k.semas_.resize(ns);
	for (auto& s : k.semas_) fields(a, s.valid, s.count, s.max_count, s.init_count, s.attr, s.option, s.waiters);
	fields(a, k.intc_handlers_, k.dmac_handlers_, k.next_intc_id_, k.next_dmac_id_, k.alarms_, k.intc_stat_, k.intc_mask_,
	       k.status_, k.in_handler_, k.resched_pending_, k.stopped_, k.vsync_flag_ptr_, k.vsync_csr_ptr_, k.heap_end_,
	       k.imr_shadow_, k.dmac_ends_);
}

template <>
void SnapAccess::io<rt::time::TimeModel>(Archive& a, rt::time::TimeModel& t) {
	a.tag("TIME");
	fields(a, t.mode_, t.timing_, t.mode_set_, t.frame_, t.next_v_, t.next_edge_, t.origin_cycle_, t.origin_frac_, t.now_,
	       t.eighths_, t.field_, t.v_blank_, t.h_blank_, t.hblank_events_, t.vblank_starts_, t.vblank_ends_, t.t_, t.heap_,
	       t.seq_);
}

template <>
void SnapAccess::io<rt::gif::GsPrivRegs>(Archive& a, rt::gif::GsPrivRegs& g) {
	a.tag("GSPR");
	fields(a, g.regs_, g.csr_, g.imr_, g.busdir_, g.siglblid_, g.sig_queued_, g.sig_data_, g.finish_pending_,
	       g.finish_fired_, g.fifo_empty_, g.irqs_);
}

template <>
void SnapAccess::io<rt::gif::GifUnit>(Archive& a, rt::gif::GifUnit& g) {
	a.tag("GIF0");
	for (auto& p : g.paths_) {
		// The FIFO through its own interface (its storage is its own): the queued qwords.
		const size_t n = a.count(p.q.size());
		if (a.reading()) {
			std::vector<rt::gif::Qword> q(n);
			if (n) a.raw(q.data(), n * sizeof(rt::gif::Qword));
			p.q.clear();
			if (n) p.q.append(q.data(), n);
		} else if (n) {
			a.raw(const_cast<rt::gif::Qword*>(p.q.data()), n * sizeof(rt::gif::Qword));
		}
		fields(a, p.st, p.tag, p.loop_left, p.reg_idx, p.values_left, p.slice, p.has_ad, p.hl, p.packets);
	}
	fields(a, g.apath_, g.ip3_, g.ctrl_, g.mode_, g.m3p_, g.dir_, g.q_latch_, g.tag_, g.tex0_, g.cbp_);
}

template <>
void SnapAccess::io<rt::vif::Vif>(Archive& a, rt::vif::Vif& v) {
	a.tag("VIF0");
	a.same(v.unit_, "a VIF's unit");
	fields(a, v.stat_, v.err_, v.mark_, v.cl_, v.wl_, v.mode_, v.num_, v.mask_, v.code_, v.itops_, v.base_, v.ofst_, v.tops_,
	       v.itop_, v.top_, v.row_, v.col_, v.state_, v.stall_, v.stop_pending_, v.cmd_, v.ibit_, v.left_, v.pos_, v.start_,
	       v.data_phase_, v.skip_, v.up_addr_, v.up_num_, v.up_elems_, v.up_buf_, v.dq_words_, v.dq_n_, v.direct_out_,
	       v.direct_sent_, v.direct_hl_, v.fifo_, v.fifo_lo_, v.scratch_, v.stats_);
}

template <>
void SnapAccess::io<rt::vu::Vu1>(Archive& a, rt::vu::Vu1& v) {
	a.tag("VU00");
	a.same(v.mask_, "a VU's memory size");
	fields(a, v.own_micro_, v.own_data_);
	a.same(uint64_t(v.own_ee_.size()), "a VU's own register file");
	for (RcEe& e : v.own_ee_) ee_regs(a, e);
	fields(a, v.pkt_, v.running_, v.de_, v.te_, v.branch_, v.branchpc_, v.delaypc_, v.delay_taken_, v.ebit_, v.q_pending_,
	       v.q_left_, v.q_status_, v.p_pending_, v.p_left_, v.stop_, v.stats_, v.tier_, v.pend_, v.dec_);
}

template <>
void SnapAccess::io<rt::sif::Transport>(Archive& a, rt::sif::Transport& t) {
	a.tag("SIFT");
	fields(a, t.mscom_, t.smcom_, t.msflg_, t.smflg_, t.ctrl_, t.bd6_, t.sif0_, t.s1_start_, t.s1_addr_, t.s1_left_,
	       t.s1_flags_, t.s1_active_, t.sif0_ends_, t.delivering_, t.stats_);
}

template <>
void SnapAccess::io<rt::sif::IopSifCmd>(Archive& a, rt::sif::IopSifCmd& s) {
	a.tag("IOPC");
	fields(a, s.ram_, s.queue_);
	// The servers and handlers are the IOP's boot's (callbacks): the same ids; a server's buffer.
	const size_t ns = a.count(s.servers_.size(), 4096);
	if (a.reading() && ns != s.servers_.size()) a.fail("the IOP's RPC servers differ");
	auto it = s.servers_.begin();
	for (size_t i = 0; i < ns && a.ok(); ++i, ++it) {
		uint32_t sid = it->first, buff = it->second.buff;
		fields(a, sid, buff);
		if (a.reading()) {
			auto f = s.servers_.find(sid);
			if (f == s.servers_.end()) a.fail("the IOP's RPC servers differ");
			else f->second.buff = buff;
		}
	}
	const size_t nh = a.count(s.handlers_.size(), 4096);
	if (a.reading() && nh != s.handlers_.size()) a.fail("the IOP's command handlers differ");
	auto ih = s.handlers_.begin();
	for (size_t i = 0; i < nh && a.ok(); ++i, ++ih) {
		uint32_t cid = ih->first;
		rt::snap::io(a, cid);
		if (a.reading() && !s.handlers_.count(cid)) a.fail("the IOP's command handlers differ");
	}
	fields(a, s.ee_recv_, s.resets_, s.rpc_calls_, s.binds_);
}

template <>
void SnapAccess::io<rt::cdvd::Drive>(Archive& a, rt::cdvd::Drive& d) {
	a.tag("CDVD");
	fields(a, d.inited_, d.tray_open_, d.tray_changed_, d.media_, d.error_, d.per_service_, d.lsn_, d.pending_, d.addr_,
	       d.unit_);
}

template <>
void SnapAccess::io<rt::pad::Pad>(Archive& a, rt::pad::Pad& p) {
	a.tag("PAD0");
	fields(a, p.inited_, p.frame_);
	for (auto& port : p.slots_)
		for (auto& s : port) {
			uint64_t off = ~uint64_t(0);
			if (!a.reading() && s.dma && g_ram && s.dma >= g_ram && s.dma < g_ram + g_ram_size) off = uint64_t(s.dma - g_ram);
			else if (!a.reading() && s.dma) a.fail("a pad's DMA buffer is outside EE RAM");
			rt::snap::io(a, off);
			if (a.reading()) {
				if (off == ~uint64_t(0)) s.dma = nullptr;
				else if (g_ram && off < g_ram_size) s.dma = g_ram + off;
				else a.fail("a pad's DMA buffer is outside EE RAM");
			}
			fields(a, s.open, s.state, s.req, s.pending, s.mode, s.want_mode, s.locked, s.align, s.small, s.large);
		}
	fields(a, p.input_, p.mtap_open_);
}

template <>
void SnapAccess::io<rt::mc::Mc>(Archive& a, rt::mc::Mc& m) {
	a.tag("MC00");
	fields(a, m.inited_);
	for (auto& c : m.cards_) fields(a, c.known, c.cwd);  // the folder (dir) is the live object's
	uint32_t open = 0;
	for (const auto& f : m.files_) open += f.fp ? 1u : 0u;
	if (!a.reading() && open) a.fail("a card file is open (online play has no card)");
	fields(a, m.pending_, m.pending_func_, m.pending_result_, m.dir_list_, m.dir_next_);
}

template <>
void SnapAccess::io<rt::iop::IopHle>(Archive& a, rt::iop::IopHle& h) {
	a.tag("IHLE");
	fields(a, h.accepted_, h.loaded_, h.reboots_, h.next_module_id_, h.lf_version_, h.mc_abi_, h.stats_);
}

namespace {
template <class T>
void walk_obj(Archive& a, const std::unique_ptr<T>& p, const char* what) {
	a.same(uint8_t(p ? 1 : 0), what);
	if (p && a.ok()) SnapAccess::io(a, *p);
}

void walk(Archive& a, Host::Snapshot& s) {
	a.tag("HOST");
	rt_mem_snap(s.mem.get(), a);
	rt_dmac_snap(s.dmac.get(), a);
	rt_ipu_snap(s.ipu.get(), a);
	SnapAccess::io(a, s.time);
	fields(a, s.sink.writes, s.sink.image_qwords, s.sink.packets, s.sink.priv_writes, s.sink.writes_by_path, s.sink.hash);
	walk_obj(a, s.gs, "the GS registers");
	walk_obj(a, s.gif, "the GIF");
	walk_obj(a, s.vif0, "VIF0");
	walk_obj(a, s.vif1, "VIF1");
	walk_obj(a, s.vu1, "VU1");
	walk_obj(a, s.vu0, "VU0");
	fields(a, s.vu0s.cycles, s.vu0s.budget_end, s.vu0s.pairs, s.vu0s.q_stalls, s.vu0s.p_stalls, s.vu0s.q_pending,
	       s.vu0s.q_left, s.vu0s.q_status, s.vu0s.p_pending, s.vu0s.p_left, s.vu0s.pend);
	walk_obj(a, s.kernel, "the kernel");
	walk_obj(a, s.sif, "the SIF");
	walk_obj(a, s.iop, "the IOP's SIFCMD");
	walk_obj(a, s.cd, "the drive");
	walk_obj(a, s.pad, "the pad");
	walk_obj(a, s.mc, "the card");
	walk_obj(a, s.hle, "the IOP's servers");
	ee_regs(a, s.c);
	fields(a, s.sif_sreg, s.sif_dma_id, s.ipu_kick, s.last_budget, s.ended_thread);
	a.tag("END0");
}
}  // namespace

void Host::write_state(const Snapshot& s, Archive& a) const {
	if (s.ring_id) {  // O5b: its main RAM is in the ring, not in the copy
		a.fail("a snapshot of the incremental ring cannot be written");
		return;
	}
	uint32_t n = 0;
	g_ram = rt_mem_region(mem_, RT_MEM_RAM, &n);
	g_ram_size = n;
	walk(a, const_cast<Snapshot&>(s));  // a writing walk only reads the objects
	g_ram = nullptr;
}

std::shared_ptr<const Host::Snapshot> Host::read_state(Archive& a, std::string* err) {
	std::shared_ptr<const Snapshot> base = save_state();
	if (!base) {
		if (err) *err = "not at a checkpoint outside an interrupt handler";
		return nullptr;
	}
	// save_state made this copy for us alone: fill it.
	std::shared_ptr<Snapshot> s = std::const_pointer_cast<Snapshot>(base);
	uint32_t n = 0;
	g_ram = rt_mem_region(mem_, RT_MEM_RAM, &n);
	g_ram_size = n;
	walk(a, *s);
	g_ram = nullptr;
	if (!a.ok()) {
		if (err) *err = a.error();
		return nullptr;
	}
	return s;
}

RtMem* Host::snapshot_mem(const Snapshot& s) { return s.mem.get(); }
const uint8_t* Host::snapshot_iop_ram(const Snapshot& s) { return s.iop ? s.iop->ram() : nullptr; }
const RcEe& Host::snapshot_ctx(const Snapshot& s) { return s.c; }
uint64_t Host::snapshot_now(const Snapshot& s) { return s.time.now(); }

}  // namespace rt::host
