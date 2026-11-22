// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt-boot --native-stage: native_stage.h. The scratchpad and DMA steps follow the decompiled game
// code (FUN_00341f18 and its helpers 0x35daa0, 0x343368, 0x3433b8;
// TTT SCPS-560.02).
#include "native_stage.h"
#include "view_flip.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>

#if RT_BOOT_GS_HW
#include "rt_gs_hw/gs_hw.h"
#include "rt_native/chars_gpu.h"
#endif

namespace rt::boot {

namespace {

constexpr uint32_t kSpr = 0x70000000u;
constexpr uint32_t kSprCur = 0x00, kSprNext = 0x04, kSprThird = 0x08, kSprSize = 0x0c, kSprMode = 0x0e;
constexpr uint32_t kHeaderAt = 0x100u;  // FUN_0035daa0(1, 0x70) returns 0x70000100: the header copy
constexpr uint32_t kPacketAt = 0x170u;  // ... and its one buffer starts after the 0x70 reserved bytes
// Guest cost of the translated vu1_mesh_send (--native-stage-measure, every call to VBLANK 3600 of
// the scripted run: 345 cycles with one REF chunk, 431 with two), in budget units (1/8 cycle).
constexpr uint64_t kUnitsPerCall = 259 * 8, kUnitsPerChunk = 86 * 8;

uint32_t rd32(const uint8_t* p) {
	uint32_t v;
	std::memcpy(&v, p, 4);
	return v;
}
[[maybe_unused]] void wr32(uint8_t* p, uint32_t v) { std::memcpy(p, &v, 4); }

uint64_t now_ns() {
	return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
	                    std::chrono::steady_clock::now().time_since_epoch())
	                    .count());
}

// The length in qwords of the GIF packet at qword address `at` of VU1 data memory (every tag up
// to and including the EOP tag's data, with the 16 KiB wrap), as XGKICK reads it; 0 when it runs
// past the memory.
uint32_t gif_packet_qwords(const uint8_t* d, uint32_t at) {
	uint32_t n = 0;
	for (;;) {
		uint64_t lo;
		std::memcpy(&lo, d + 16 * ((at + n) & 0x3ffu), 8);
		const uint32_t nloop = uint32_t(lo & 0x7fff), flg = uint32_t(lo >> 58) & 3;
		uint32_t nreg = uint32_t(lo >> 60) & 15;
		if (nreg == 0) nreg = 16;
		n += 1 + (flg == 0 ? nloop * nreg : flg == 1 ? (nloop * nreg + 1) / 2 : nloop);
		if ((lo >> 15) & 1) return n;
		if (n > 0x400u) return 0;
	}
}

}  // namespace

// The VIFcodes of a mesh stream, without running it: every code the second unit can run as the
// guest's VIF1 would (no MPG, DIRECT, MARK, MSKPATH3, MSCNT or interrupt bit), the byte pcs of its
// starts, the stream's end on a code boundary, what the guest units hold after it and where it can
// be cut (Mesh).
bool NativeStage::scan(const uint8_t* s, uint32_t qwc, Mesh* m) {
	const uint32_t n = 4 * qwc;
	uint32_t i = 0, cl = 1, wl = 1;
	m->starts = 0;
	char b[96];
	// The UNPACKs since the last start: {cmd, addr field, num, data word offset}.
	struct Up {
		uint32_t cmd, imm, num, at;
	};
	std::vector<Up> seg, last;
	uint32_t last_pc = ~0u;
	bool cuttable = true, offset_seen = false, dbf = false;
	while (i < n) {
		const uint32_t c = rd32(s + 4 * i);
		const uint32_t cmd = (c >> 24) & 0x7f, imm = c & 0xffff, num = (c >> 16) & 0xff;
		if (c & 0x80000000u) {
			std::snprintf(b, sizeof b, "interrupt bit at word %u", i);
			m->why = b;
			return false;
		}
		uint32_t adv = 1;
		Mesh::VifOp op;
		op.cmd = uint8_t(cmd);
		bool keep = false;
		if (cmd >= 0x60) {
			const uint32_t vn = (cmd >> 2) & 3, vl = cmd & 3, nm = num ? num : 256;
			const uint32_t elems = cl >= wl ? nm : (nm / wl) * cl + std::min(nm % wl, cl);
			const uint32_t bits = vl == 3 ? 16 : (32u >> vl) * (vn + 1);
			adv = 1 + (elems * bits + 31) / 32;
			seg.push_back({cmd, imm, nm, i + 1});
			if (!(imm & 0x8000u)) {
				// Absolute: kept for the guest VU1 when it is a plain V4-32 (no mask, cl >= wl).
				if ((cmd & 0x1f) != 0x0c || cl < wl) {
					std::snprintf(b, sizeof b, "absolute UNPACK 0x%02x at word %u", cmd, i);
					m->why = b;
					return false;
				}
				m->abs.push_back({4 * (i + 1), imm & 0x3ffu, nm});
			}
		} else {
			switch (cmd) {
			case 0x00: case 0x10: case 0x11: case 0x13: break;
			case 0x01:
				cl = imm & 0xff;
				wl = (imm >> 8) & 0xff;
				m->has_cycle = true;
				m->cl = cl;
				m->wl = wl;
				break;
			case 0x02:
				op.v[0] = imm;
				keep = true;
				offset_seen = true;
				dbf = false;
				m->ofst = imm & 0x3ff;
				break;
			case 0x03:
				op.v[0] = imm;
				keep = true;
				m->base = imm & 0x3ff;
				break;
			case 0x04: case 0x05: op.v[0] = imm; keep = true; cuttable = false; break;
			case 0x14: case 0x15: {
				const uint32_t pc = (imm & 0x7ff) * 8;
				bool seen = false;
				for (uint32_t p : m->pcs) seen |= p == pc;
				if (!seen) m->pcs.push_back(pc);
				++m->starts;
				last = std::move(seg);
				seg.clear();
				last_pc = pc;
				if (!m->ops.empty() && m->ops.back().cmd == 0x14) {
					++m->ops.back().v[0];
				} else {
					op.cmd = 0x14;
					op.v[0] = 1;
					keep = true;
				}
				if (!offset_seen) cuttable = false;
				dbf = !dbf;
				Mesh::Cut cut;
				cut.word = i + 1;
				cut.cl = uint8_t(cl);
				cut.wl = uint8_t(wl);
				cut.dbf = dbf;
				m->cuts.push_back(cut);
				Mesh::StartAt sa;
				sa.word = i + 1;
				sa.cl = uint8_t(cl);
				sa.wl = uint8_t(wl);
				sa.cycle_known = m->has_cycle;
				m->starts_at.push_back(sa);
				break;
			}
			case 0x17:
				// MSCNT (N12a step 4: the weather particles): a start where the last one ended;
				// its program is found at run time (the interpreter if not translated).
				++m->starts;
				last = std::move(seg);
				seg.clear();
				last_pc = ~0u;
				cuttable = false;
				dbf = !dbf;
				if (!m->ops.empty() && m->ops.back().cmd == 0x14) {
					++m->ops.back().v[0];
				} else {
					op.cmd = 0x14;
					op.v[0] = 1;
					keep = true;
				}
				break;
			case 0x20: adv = 2; op.v[0] = i + 1 < n ? rd32(s + 4 * (i + 1)) : 0; keep = true; cuttable = false; break;
			case 0x30: case 0x31:
				adv = 5;
				for (uint32_t k = 0; k < 4; ++k) op.v[k] = i + 1 + k < n ? rd32(s + 4 * (i + 1 + k)) : 0;
				keep = true;
				cuttable = false;
				break;
			default:
				std::snprintf(b, sizeof b, "VIFcode 0x%02x at word %u", cmd, i);
				m->why = b;
				return false;
			}
		}
		if (keep) m->ops.push_back(op);
		i += adv;
	}
	if (i != n) {
		m->why = "the last VIFcode runs past the stream";
		return false;
	}
	if (!cuttable) m->cuts.clear();
	// The end record: S-32 0 at TOP, five V4-32 qwords at TOP + 1, nothing after the start.
	m->tail = seg.empty() && last_pc == 0x280u && last.size() == 2 && last[0].cmd == 0x60 && last[0].num == 1 &&
	          (last[0].imm & 0x83ffu) == 0x8000u && rd32(s + 4 * last[0].at) == 0 && last[1].cmd == 0x6c &&
	          last[1].num == 5 && (last[1].imm & 0x83ffu) == 0x8001u;
	if (m->tail) m->tail_off = 4 * last[1].at;
	return true;
}

// ---- the second VIF1 and VU1 ---------------------------------------------------------------

StageUnit::StageUnit() : vu_(*this), vif_(1, *this) {
	vu_.set_tier(rt::vu::Tier::C);
	vu_.reset();
}

uint8_t* StageUnit::vu_memory(int unit, rt::vif::VuMem m, uint32_t& size) {
	size = 0;
	if (unit != 1) return nullptr;
	size = rt::vu::kMemSize;
	return m == rt::vif::VuMem::Code ? vu_.micro() : vu_.data();
}

void StageUnit::vu_start(int unit, rt::vif::Start kind, uint32_t pc) {
	(void)kind;
	if (unit != 1 || !job_) return;
	++job_->starts;
	vu_.start(pc);
	const uint32_t bpc = vu_.tpc() & 0x3ff8u;
	if (capture) {
		rt::native::StageStartCapture c;
		c.pc = bpc;
		c.img.resize(rt::native::kStageImage);
		const uint32_t top = vif_.read32(rt::vif::reg::kTop) & 0x3ffu;
		for (uint32_t q = 0; q < rt::native::kStageImage; ++q)
			std::memcpy(&c.img[q], vu_.data() + 16 * ((top + q) & 0x3ffu), 16);
		capture->push_back(std::move(c));
	}
	RcVu1Fn fn = nullptr;
	for (const auto& [p, f] : job_->snap->fns)
		if (p == bpc) fn = f;
	rt::vu::Stop stop = rt::vu::Stop::Idle;
	constexpr uint64_t kBudget = uint64_t(1) << 40;
	if (fn) stop = vu_.run_aot(fn, kBudget);
	if (vu_.running()) stop = vu_.run(kBudget);  // left the translated code (none expected)
	if (stop != rt::vu::Stop::Ebit) ++job_->errors;
}

size_t StageUnit::gif_path2(const rt::gif::Qword*, size_t n, bool) {
	if (job_) ++job_->errors;  // the scan refuses DIRECT
	return n;
}

void StageUnit::xgkick(const rt::gif::Qword* q, size_t n) {
	if (!job_) return;
	if (first_kick_) {
		first_kick_ = false;
		if (job_->drop_first_kick) return;
	}
	job_->packets.insert(job_->packets.end(), q, q + n);
	job_->kicks.push_back(uint32_t(n));
}

void StageUnit::run(StageJob& j) {
	job_ = &j;
	const StageSnap& sn = *j.snap;
	vu_.regs() = sn.regs;
	std::memcpy(vu_.data(), sn.data, rt::vu::kMemSize);
	if (sn.micro && sn.micro.get() != micro_) {
		std::memcpy(vu_.micro(), sn.micro->data(), rt::vu::kMemSize);
		micro_ = sn.micro.get();
	}
	rt::vif::Vif::Regs r = j.vif;
	r.skip = j.begin & 3u;
	vif_.set_regs(r);
	first_kick_ = true;
	// Whole qwords, then the qword the part ends in with the words after its end as NOPs.
	const uint32_t q0 = j.begin / 4, q1 = j.end / 4;
	if (q1 > q0 && vif_.accept(j.stream + 16 * q0, q1 - q0) != q1 - q0) ++j.errors;
	if (j.end & 3u) {
		uint8_t last[16] = {};
		std::memcpy(last, j.stream + 16 * q1, 4 * (j.end & 3u));
		if (vif_.accept(last, 1) != 1) ++j.errors;  // (skip still applies when q1 == q0)
	}
	if (vif_.stalled() || vif_.busy()) ++j.errors;
	if (j.want_vf) j.vf_regs = vu_.regs();
	if (j.kick_last) {
		// What the next start's XGKICK VI7 would send.
		const uint32_t at = vu_.regs().vi[7] & 0x3ffu;
		const uint32_t nq = gif_packet_qwords(vu_.data(), at);
		if (nq == 0) {
			++j.errors;
		} else {
			const size_t o = j.packets.size();
			j.packets.resize(o + nq);
			for (uint32_t q = 0; q < nq; ++q)
				std::memcpy(&j.packets[o + q], vu_.data() + 16 * ((at + q) & 0x3ffu), 16);
			j.kicks.push_back(nq);
		}
	}
	job_ = nullptr;
}

// ---- the override --------------------------------------------------------------------------

NativeStage::~NativeStage() {
	h_.before_vu1_start = nullptr;
	{
		std::lock_guard<std::mutex> l(m_);
		stop_ = true;
	}
	cv_.notify_all();
	for (std::thread& t : threads_) t.join();
}

bool NativeStage::install() {
#if RT_BOOT_GS_HW
	if (mode_ == Mode::kNative && gpu_ && gpu_->stage_enabled() && !std::getenv("RT_NATIVE_STAGE_SYNC")) {
		int n = 3;
		if (const char* e = std::getenv("RT_NATIVE_STAGE_WORKERS")) n = std::max(1, std::atoi(e));
		if (const char* e = std::getenv("RT_NATIVE_STAGE_PART")) starts_per_part_ = uint32_t(std::max(0, std::atoi(e)));
		for (int k = 0; k < n; ++k) threads_.emplace_back([this, k] { worker(k); });
	}
#endif
	if (!threads_.empty())
		h_.before_vu1_start = [this](uint32_t pc) {
			// The programs that may read VF16 or VF18 before writing them (a scan of the translated
			// programs: 0x0020, 0x0190, 0x0280, 0x2ad0, 0x3840 and 0x3b98 write them first or never
			// touch them).
			if (pc != 0x0020u && pc != 0x0190u && pc != 0x0280u && pc != 0x2ad0u && pc != 0x3840u && pc != 0x3b98u)
				settle();
		};
	return h_.set_override(kMeshSend, [this](RcEe* c, uint32_t depth) {
		if (mode_ == Mode::kMeasure) return measure(c, depth);
		return call(c, depth);
	});
}

void NativeStage::worker(int index) {
	(void)index;
	StageUnit u;
	for (;;) {
		std::unique_ptr<StageJob> j;
		{
			std::unique_lock<std::mutex> l(m_);
			cv_.wait(l, [this] { return stop_ || !q_.empty(); });
			if (q_.empty()) return;
			j = std::move(q_.front());
			q_.pop_front();
		}
		const uint64_t t0 = now_ns();
		u.run(*j);
		worker_ns_ += now_ns() - t0;
		++worker_jobs_;
		if (j->errors) worker_errors_ += j->errors;
		if (j->done) j->done(*j);
	}
}

const NativeStage::Mesh* NativeStage::mesh_for(uint32_t addr, const uint8_t* ram, uint32_t ram_size) {
	if (addr + 0x70u > ram_size) return nullptr;
	Mesh& m = meshes_[addr];
	// Every 64th qword of the stream and its last (--native-stage-gpu: the static form must be
	// rebuilt when the model data changes under the same header).
	auto sample = [&](const Mesh& x) {
		uint64_t h = 0xcbf29ce484222325ull;
		if (!x.ok || x.qwc == 0 || x.data + 16ull * x.qwc > ram_size) return h;
		auto mix = [&](uint32_t q) {
			uint64_t v[2];
			std::memcpy(v, ram + x.data + 16ull * q, 16);
			h = (h ^ v[0] ^ (v[1] * 31)) * 0x100000001b3ull;
		};
		for (uint32_t q = 0; q < x.qwc; q += 64) mix(q);
		mix(x.qwc - 1);
		return h;
	};
	if (m.qwc && std::memcmp(m.header, ram + addr, 0x70) == 0) {
		if (!stage_gpu_ || !m.gpu_tried || sample(m) == m.sample) return &m;
	}
	// New, or a model loaded at the same address: check its stream once.
	m = Mesh{};
	std::memcpy(m.header, ram + addr, 0x70);
	m.chunks = rd32(ram + addr + 0x10);
	if (m.chunks == 0 || m.chunks > 11) {
		m.why = "chunk count";
		m.qwc = 1;
		return &m;
	}
	for (uint32_t i = 0; i < m.chunks; ++i) m.qwc += rd32(ram + addr + 0x14 + 8 * i) & 0xffffu;
	m.data = (addr + 0x7fu) & ~0xfu;
	if (m.qwc == 0 || m.data + 16ull * m.qwc > ram_size) {
		m.why = "stream outside memory";
		m.qwc = m.qwc ? m.qwc : 1;
		return &m;
	}
	m.ok = scan(ram + m.data, m.qwc, &m);
	for (uint32_t pc : m.pcs)
		if (m.ok && !h_.vu1_aot_fn(pc)) {
			m.ok = false;
			char b[64];
			std::snprintf(b, sizeof b, "no translated VU1 program at 0x%04x", pc);
			m.why = b;
		}
	if (stage_gpu_) m.sample = sample(m);
	return &m;
}

// ---- --native-stage-gpu --------------------------------------------------------------------

// VU1 micro memory holds the 0x0280 whose records rt_native's stage_vertex.inc computes (FNV-1a 64 of its pairs,
// 0x0280-0x1227, in the micro image of the play-through's --vu1-dump).
bool NativeStage::micro_is_0280() {
	const uint64_t mpg = h_.stats().vu1_mpg_bytes;
	if (mpg == micro_checked_) return micro_ok_;
	micro_checked_ = mpg;
	uint64_t h = 0xcbf29ce484222325ull;
	const uint8_t* mic = h_.vu1().micro();
	for (uint32_t i = 0x0280; i < 0x1228; ++i) h = (h ^ mic[i]) * 0x100000001b3ull;
	micro_ok_ = h == 0xb0325527a39c2e95ull;
	return micro_ok_;
}

// The reference run of the stream on gpu_unit_ (the snapshot, VIF1's registers), its start
// captures and kicks; then the GPU form's CPU twin on the same registers against those packets.
bool NativeStage::gpu_compare(const Mesh& m, const rt::native::StageGpuMesh& g, const uint8_t* stream,
                              const StageSnap& snap, const rt::vif::Vif::Regs& vif,
                              std::vector<rt::native::StageStartCapture>* caps, std::vector<rt::gif::Qword>* packets,
                              std::vector<uint32_t>* kicks) {
	if (!packets->empty() || !kicks->empty()) {
		// (the caller's reference run)
	} else {
		StageJob j;
		j.snap = std::shared_ptr<const StageSnap>(&snap, [](const StageSnap*) {});
		j.stream = stream;
		j.vif = vif;
		j.end = 4 * m.qwc;
		gpu_unit_.capture = caps;
		gpu_unit_.run(j);
		gpu_unit_.capture = nullptr;
		st_.errors += j.errors;
		*packets = std::move(j.packets);
		*kicks = std::move(j.kicks);
	}
	std::vector<rt::native::Qw> out;
	const uint32_t bad_records = rt::native::stage_cpu_run(g, &snap.regs, &out);
	if (bad_records) return false;
	if (kicks->empty()) return false;
	const size_t from = (*kicks)[0];
	if (packets->size() - from < out.size()) return false;
	return std::memcmp(out.data(), packets->data() + from, 16 * out.size()) == 0;
}

const rt::native::StageGpuMesh* NativeStage::gpu_mesh(const Mesh& m, const uint8_t* stream, const StageSnap& snap,
                                                      const rt::vif::Vif::Regs& vif) {
	if (m.gpu_tried) return m.gpu.get();
	m.gpu_tried = true;
	const uint64_t t0 = now_ns();
	auto refuse = [&](const std::string& why) -> const rt::native::StageGpuMesh* {
		m.gpu_why = why;
		++st_.gpu_refused;
		if (st_.first_gpu_refusal.empty()) st_.first_gpu_refusal = why;
		static const bool log = std::getenv("RT_NATIVE_STAGE_LOG_REFUSALS") != nullptr;
		if (log) std::fprintf(stderr, "native_stage_gpu refused a mesh of %u qwords: %s\n", m.qwc, why.c_str());
		st_.gpu_build_ns += now_ns() - t0;
		return nullptr;
	};
	for (uint32_t pc : m.pcs)
		if (pc != 0x0280u) return refuse("a start of another program");
	if (!m.tail) return refuse("no end record");
	std::vector<rt::native::StageStartCapture> caps;
	std::vector<rt::gif::Qword> packets;
	std::vector<uint32_t> kicks;
	{
		StageJob j;
		j.snap = std::shared_ptr<const StageSnap>(&snap, [](const StageSnap*) {});
		j.stream = stream;
		j.vif = vif;
		j.end = 4 * m.qwc;
		gpu_unit_.capture = &caps;
		gpu_unit_.run(j);
		gpu_unit_.capture = nullptr;
		if (j.errors) return refuse("the reference run had errors");
		packets = std::move(j.packets);
		kicks = std::move(j.kicks);
	}
	std::vector<rt::native::Qw> pk(packets.size());
	std::memcpy(pk.data(), packets.data(), 16 * packets.size());
	auto g = std::make_shared<rt::native::StageGpuMesh>();
	std::string why;
	if (!rt::native::build_stage_gpu(caps, pk, kicks, snap.regs.vi[12] & 0xffffu, g.get(), &why)) return refuse(why);
	if (!gpu_compare(m, *g, stream, snap, vif, &caps, &packets, &kicks))
		return refuse("the CPU form of the kernel differs from the reference run");
	std::memcpy(g->ref_vf8, &snap.regs.vf[8], 16);
	m.gpu = std::move(g);
	++st_.gpu_built;
	st_.gpu_build_ns += now_ns() - t0;
	static const bool log = std::getenv("RT_NATIVE_STAGE_GPU_LOG") != nullptr;
	if (log) {
		const rt::native::StageGpuMesh& G = *m.gpu;
		std::fprintf(stderr,
		             "native_stage_gpu mesh qwc %u starts %u records %u strips %u verts %u max %u runs %zu ad %zu tris %zu "
		             "loops %u %u %u %u %u %u %u %u\n",
		             m.qwc, G.starts, G.records, G.strips, G.verts, G.max_verts, G.runs.size(), G.ad.size(), G.tris.size(),
		             G.loop_records[0], G.loop_records[1], G.loop_records[2], G.loop_records[3], G.loop_records[4],
		             G.loop_records[5], G.loop_records[6], G.loop_records[7]);
	}
	return m.gpu.get();
}

// The guest VIF1 and VU1 as the mesh leaves them, as far as the programs after it can see: VIF1's
// registers, VU1's absolute UNPACKs and the last start's pending output with VI7 (Mesh).
void NativeStage::apply_after(const Mesh& m, const uint8_t* stream) {
	rt::vif::Vif& vif = h_.vif1();
	if (vif.busy() || vif.stalled()) {
		++st_.after_skipped;
		return;
	}
	rt::vif::Vif::Regs r = vif.regs();
	replay_ops(m, r, ~0u);
	if (m.has_cycle) {
		r.cl = m.cl;
		r.wl = m.wl;
	}
	vif.set_regs(r);
	uint8_t* d = h_.vu1().data();
	auto put = [&](uint32_t qaddr, const uint8_t* src, uint32_t nq) {
		for (uint32_t q = 0; q < nq; ++q) std::memcpy(d + 16 * ((qaddr + q) & 0x3ffu), src + 16 * q, 16);
	};
	for (const Mesh::AbsUnpack& u : m.abs) put(u.addr, stream + u.off, u.n);
	if (m.tail) {
		const uint32_t out = (r.top + 262u) & 0x3ffu;
		put(out, stream + m.tail_off, 5);
		h_.vu1().regs().vi[7] = out;
		++st_.after_tail;
	}
}

void NativeStage::replay_ops(const Mesh& m, rt::vif::Vif::Regs& r, uint32_t max_starts) {
	uint32_t started = 0;
	for (const Mesh::VifOp& op : m.ops) {
		if (started >= max_starts) break;
		switch (op.cmd) {
		case 0x02: r.stat &= ~rt::vif::stat::kDbf; r.ofst = op.v[0] & 0x3ff; r.tops = r.base; break;
		case 0x03: r.base = op.v[0] & 0x3ff; break;
		case 0x04: r.itops = op.v[0] & 0x3ff; break;
		case 0x05: r.mode = op.v[0] & 3; break;
		case 0x14:
			for (uint32_t k = 0; k < op.v[0] && started < max_starts; ++k, ++started) {
				r.itop = r.itops & 0x3ff;
				r.top = r.tops & 0x3ff;
				if (r.stat & rt::vif::stat::kDbf) {
					r.tops = r.base;
					r.stat &= ~rt::vif::stat::kDbf;
				} else {
					r.tops = r.base + r.ofst;
					r.stat |= rt::vif::stat::kDbf;
				}
			}
			break;
		case 0x20: r.mask = op.v[0]; break;
		case 0x30: for (int k = 0; k < 4; ++k) r.row[k] = op.v[k]; break;
		case 0x31: for (int k = 0; k < 4; ++k) r.col[k] = op.v[k]; break;
		default: break;
		}
	}
}

// VF16 and VF18 as the stream leaves them, which a later guest program reads before writing them
// (they reach GS input bits, so the --gs count hash): VF16 a temporary of 0x0280's last vertices,
// VF18 what the end record's start loads from TOP + 8 of its buffer, which holds the record the
// start three before it unpacked there (double buffering). The last three starts run again here
// on a unit of their own (a few dozen vertices), from the same snapshot as the parts, so the
// guest VU1 holds what the whole stream would have left in them (RT_NATIVE_STAGE_VFCHECK=1 on the
// reference path compares with the whole stream's). VIF1 enters at the cut with the snapshot's
// registers after the stream's own writes and starts before it, so any stream can be cut here;
// one of fewer than four starts runs whole.
StageJob NativeStage::leftovers_job(const Mesh& m, const std::shared_ptr<const StageSnap>& snap, const uint8_t* stream,
                                   const rt::vif::Vif::Regs& vif) {
	StageJob j;
	j.snap = snap;
	j.stream = stream;
	j.vif = vif;
	j.end = 4 * m.qwc;
	j.want_vf = true;
	if (m.starts >= 4 && m.starts_at.size() == m.starts) {
		// VIF1 at the cut: the snapshot's registers after the stream's writes and starts up to it.
		const Mesh::StartAt& at = m.starts_at[m.starts - 4];
		j.begin = at.word;
		replay_ops(m, j.vif, m.starts - 3);
		if (at.cycle_known) {
			j.vif.cl = at.cl;
			j.vif.wl = at.wl;
		}
	} else {
		++st_.vf_whole;
	}
	++st_.vf_runs;
	return j;
}

void NativeStage::leftovers(const Mesh& m, const std::shared_ptr<const StageSnap>& snap, const uint8_t* stream,
                            const rt::vif::Vif::Regs& vif, RcVu0* out) {
	StageJob j = leftovers_job(m, snap, stream, vif);
	vf_unit_.run(j);
	st_.errors += j.errors;
	out->vf[16] = j.vf_regs.vf[16];
	out->vf[18] = j.vf_regs.vf[18];
}

// The pending mesh's VF16 and VF18 into the guest VU1 (waiting for its job when no worker has
// finished it yet).
void NativeStage::settle() {
	if (!pending_) return;
	if (!pending_->ready.load(std::memory_order_acquire)) {
		const uint64_t t0 = now_ns();
		while (!pending_->ready.load(std::memory_order_acquire)) std::this_thread::yield();
		st_.vf_wait_ns += now_ns() - t0;
		++st_.vf_waits;
	}
	RcVu0& g = h_.vu1().regs();
	g.vf[16] = pending_->regs.vf[16];
	g.vf[18] = pending_->regs.vf[18];
	if (pending_->checking) {
		++st_.vf_checked;
		if (std::memcmp(&pending_->check.vf[16], &g.vf[16], 16) != 0 ||
		    std::memcmp(&pending_->check.vf[18], &g.vf[18], 16) != 0)
			++st_.vf_bad;
	}
	pending_.reset();
}

// FUN_003433b8 (as native_chars.cpp's kick_from_spr): wait for fromSPR, keep the game's count of
// free ring qwords (calling its own wait when the ring is full), send the marker packet from the
// scratchpad. False when the guest unwound inside the wait.
bool NativeStage::send_marker(RcEe* c, uint32_t depth, uint32_t seq) {
#if RT_BOOT_GS_HW
	constexpr uint32_t kSprRingLog = 0x0f, kSprFree = 0x10, kSprDrain = 0x14;
	constexpr uint32_t kRingWait = 0x0035e7b0u;
	constexpr uint32_t kFromSprChcr = 0x1000d000u, kFromSprMadr = 0x1000d010u, kFromSprQwc = 0x1000d020u,
	                   kFromSprSadr = 0x1000d080u;
	const RcHostApi* api = c->api;
	uint32_t n = 0;
	uint8_t* spr = rt_mem_region(h_.mem(), RT_MEM_SPR, &n);
	if (!spr || n < 0x4000u) return true;
	// CNT DMAtag (its upper half NOPs for the VIF), [NOP NOP NOP DIRECT 2], a GIF tag (A+D,
	// NLOOP 1, EOP), the marker write.
	const uint32_t qwc = 3;
	const uint64_t lo = 1ull | (1ull << 15) | (1ull << 60);
	const uint64_t mv = rt::gs::stage_marker_value(seq);
	const uint32_t pk[16] = {qwc | 0x10000000u, 0, 0, 0, 0, 0, 0, 0x50000002u, uint32_t(lo), uint32_t(lo >> 32), 0xeu, 0,
	                         uint32_t(mv), uint32_t(mv >> 32), rt::native::kMarkerReg, 0};
	std::memcpy(spr + kPacketAt, pk, sizeof pk);
	const uint32_t send = qwc + 1;
	const uint32_t madr = uint32_t(api->mem_read(c, kFromSprMadr, 4));
	for (int guard = 0; rd32(spr + kSprFree) <= send; ++guard) {
		const uint32_t tadr = uint32_t(api->mem_read(c, rd32(spr + kSprDrain) + 0x30u, 4));
		const uint32_t d = tadr <= madr ? tadr + (1u << (spr[kSprRingLog] & 31u)) - madr : tadr - madr;
		wr32(spr + kSprFree, d >> 4);
		if (rd32(spr + kSprFree) > send) break;
		++st_.ring_waits;
		if (guard > 100000) {
			++st_.errors;
			return true;
		}
		if (!h_.call_translated(c, kRingWait, depth)) return false;
	}
	wr32(spr + kSprFree, rd32(spr + kSprFree) - send);
	api->mem_write(c, kFromSprSadr, 4, kPacketAt);
	api->mem_write(c, kFromSprQwc, 4, send);
	api->mem_write(c, kFromSprChcr, 4, 0x101u);
	return true;
#else
	(void)c;
	(void)depth;
	(void)seq;
	return true;
#endif
}

int NativeStage::call(RcEe* c, uint32_t depth) {
	const uint64_t t0 = now_ns();
	uint32_t ram_size = 0, spr_size = 0;
	uint8_t* ram = rt_mem_region(h_.mem(), RT_MEM_RAM, &ram_size);
	uint8_t* spr = rt_mem_region(h_.mem(), RT_MEM_SPR, &spr_size);
	++st_.calls;
	if (!ram || !spr || spr_size < 0x4000u) return 1;
	const uint32_t addr = uint32_t(c->gpr[4].lo) & 0x1ffffffu;
	const Mesh* m = mesh_for(addr, ram, ram_size);
	if (!m || !m->ok) {
		++st_.refused;
		if (st_.first_refusal.empty()) {
			char b[160];
			std::snprintf(b, sizeof b, "mesh 0x%08x: %s", addr, m ? m->why.c_str() : "header outside memory");
			st_.first_refusal = b;
		}
		static const bool log_refusals = std::getenv("RT_NATIVE_STAGE_LOG_REFUSALS") != nullptr;
		if (log_refusals) {
			std::string& why = refusals_[addr];
			if (why.empty()) {
				why = m ? m->why : "header outside memory";
				std::fprintf(stderr, "native_stage refused mesh 0x%08x: %s\n", addr, why.c_str());
			}
		}
		return 1;  // the translated function sends it
	}
	++st_.native;
	st_.qwords += m->qwc;
	st_.chunks += m->chunks;
	st_.starts += m->starts;
	const uint8_t* stream = ram + m->data;

	// The guest VU1 and VIF1 as they are now, then as the mesh leaves them. (With the workers the
	// previous mesh's VF16 and VF18 may still be on their way: they reach the guest VU1 before a
	// guest program that reads them, not this snapshot; 0x1d10 of the stage objects reads VF18 in
	// its CLIP of the first vertices, so their ADC bits may differ from the emulation's there.)
	auto snap = std::make_shared<StageSnap>();
	snap->regs = h_.vu1().regs();
	std::memcpy(snap->data, h_.vu1().data(), rt::vu::kMemSize);
	const uint64_t mpg = h_.stats().vu1_mpg_bytes;
	if (!micro_ || mpg != last_mpg_) {
		last_mpg_ = mpg;
		micro_ = std::make_shared<const std::vector<uint8_t>>(h_.vu1().micro(), h_.vu1().micro() + rt::vu::kMemSize);
	}
	snap->micro = micro_;
	for (uint32_t pc : m->pcs) snap->fns.emplace_back(pc, h_.vu1_aot_fn(pc));
	const rt::vif::Vif::Regs vif = h_.vif1().regs();
	apply_after(*m, stream);

	// FUN_0035daa0(1, 0x70): one scratchpad buffer after a 0x70-byte reserve; FUN_00343368: the
	// mesh header copied there.
	wr32(spr + kSprCur, kSpr + kPacketAt);
	wr32(spr + kSprNext, 0);
	wr32(spr + kSprThird, 0);
	const uint16_t size = uint16_t((0x4000u - kPacketAt) & 0x3ff0u);
	std::memcpy(spr + kSprSize, &size, 2);
	spr[kSprMode] = 1;
	std::memcpy(spr + kHeaderAt, ram + addr, 0x70);

	bool sent = false;
#if RT_BOOT_GS_HW
	if (!threads_.empty()) {
		const uint32_t seq = ++seq_;
		// --native-stage-gpu: the mesh from its GPU form when it has one (built at the first call
		// after the kernels are ready, from this call's snapshot), else the workers' parts.
		const rt::native::StageGpuMesh* g = nullptr;
		if (stage_gpu_) {
			if (!gpu_->stage_gpu_ready()) ++st_.gpu_not_ready;
			else if (micro_is_0280()) g = gpu_mesh(*m, stream, *snap, vif);
		}
		std::vector<std::unique_ptr<StageJob>> jobs;
		std::shared_ptr<rt::gs::NativeStream> s;
		// --view-flip: what is drawn uses a copy whose VF10-VF13 (VU1 0x0280's local-to-screen
		// columns) are turned; the leftovers (VF16 and VF18 for the guest VU1) use the game's.
		std::shared_ptr<StageSnap> dsnap = snap;
		std::vector<ViewFlip::Ghost> ghosts;
		uint32_t draw_alt = 0;  // a grid cell drawn at the turned camera's level of detail
		if (flip_) {
			float cols[16];
			std::memcpy(cols, &snap->regs.vf[10], 64);
			// The grid cells the game culled that the turned camera sees (at the frame's first
			// grid cell): drawn with this call's registers, after it, in the same marker.
			flip_->grid_ghosts(addr, cols, &ghosts);
			draw_alt = flip_->grid_lod_swap(addr, cols);
			if (flip_->apply(cols, false)) {
				dsnap = std::make_shared<StageSnap>(*snap);
				std::memcpy(&dsnap->regs.vf[10], cols, 64);
			}
		}
		if (g) {
			auto b = std::make_shared<rt::gs::StageGpuBatch>();
			b->mesh = m->gpu;
			static_assert(sizeof(b->regs) == sizeof(RcVu0), "the kernel's register file");
			std::memcpy(b->regs, &dsnap->regs, sizeof b->regs);
			b->alpha_ranges = std::memcmp(m->gpu->ref_vf8, &snap->regs.vf[8], 16) == 0;
			// The GS's ST, Q and RGBAQ after the mesh: its last vertex (the CPU twin, one vertex).
			rt::native::Qw st, rgbaq;
			if (rt::native::stage_last_vertex(*g, &dsnap->regs, &st, &rgbaq)) {
				const uint64_t stv = uint64_t(st.w[0]) | uint64_t(st.w[1]) << 32;
				const uint64_t cv = uint64_t(rgbaq.w[0] & 0xffu) | uint64_t(rgbaq.w[1] & 0xffu) << 8 |
				                    uint64_t(rgbaq.w[2] & 0xffu) << 16 | uint64_t(rgbaq.w[3] & 0xffu) << 24 |
				                    uint64_t(st.w[2]) << 32;
				b->last_regs.resize(3);
				b->last_regs[0].lo = 2u | (1u << 15) | (1ull << 60);  // NLOOP 2, EOP, PACKED, NREG 1
				b->last_regs[0].hi = 0xe;                            // A+D
				b->last_regs[1].lo = stv;
				b->last_regs[1].hi = 0x02;  // ST
				b->last_regs[2].lo = cv;
				b->last_regs[2].hi = 0x01;  // RGBAQ
			}
			// What the first start's XGKICK VI7 sends.
			const uint32_t at = snap->regs.vi[7] & 0x3ffu;
			const uint32_t nq = gif_packet_qwords(snap->data, at);
			b->first_kick.resize(nq);
			for (uint32_t q = 0; q < nq; ++q) std::memcpy(&b->first_kick[q], snap->data + 16 * ((at + q) & 0x3ffu), 16);
			s = std::make_shared<rt::gs::NativeStream>(seq, 0);
			s->gpu = std::move(b);
			++st_.gpu_calls;
			static const uint32_t check_every = std::getenv("RT_NATIVE_STAGE_GPU_CHECK")
			                                        ? uint32_t(std::max(1, std::atoi(std::getenv("RT_NATIVE_STAGE_GPU_CHECK"))))
			                                        : 0u;
			if (check_every && st_.gpu_calls % check_every == 0) {
				// The kernel's CPU twin on this call's registers against a reference run.
				std::vector<rt::native::StageStartCapture> caps;
				std::vector<rt::gif::Qword> packets;
				std::vector<uint32_t> kicks;
				++st_.gpu_checked;
				if (!gpu_compare(*m, *g, stream, *snap, vif, &caps, &packets, &kicks)) ++st_.gpu_check_bad;
			}
		} else {
			const Mesh* am = draw_alt ? mesh_for(draw_alt, ram, ram_size) : nullptr;
			if (am && am->ok) {
				// The other level's stream for the picture; the guest units were left as the game's
				// mesh leaves them (apply_after above, the leftovers below).
				jobs = make_parts(*am, dsnap, ram + am->data, vif, 0);
				if (!jobs.empty()) jobs.back()->kick_last = false;
			} else {
				jobs = make_parts(*m, dsnap, stream, vif, starts_per_part_);
			}
			for (const ViewFlip::Ghost& gh : ghosts) {
				const Mesh* gm = mesh_for(gh.mesh, ram, ram_size);
				if (!gm || !gm->ok) continue;
				auto gs = std::make_shared<StageSnap>(*snap);
				std::memcpy(&gs->regs.vf[10], gh.cols, 64);
				auto gj = make_parts(*gm, gs, ram + gm->data, vif, 0);
				if (gj.empty()) continue;
				gj.front()->drop_first_kick = true;  // (the pending output is this call's, sent already)
				gj.back()->kick_last = true;         // its own last start's output
				for (auto& j : gj) jobs.push_back(std::move(j));
			}
			s = std::make_shared<rt::gs::NativeStream>(seq, jobs.size());
			for (size_t k = 0; k < jobs.size(); ++k)
				jobs[k]->done = [s, k](StageJob& job) { s->part_done(k, std::move(job.packets)); };
			st_.parts += jobs.size();
		}
		gpu_->stage_push(s);
		// VF16 and VF18: the last three starts again, at the front of the queue.
		auto pend = std::make_shared<Pending>();
		auto tail = std::make_unique<StageJob>(leftovers_job(*m, snap, stream, vif));
		tail->done = [pend](StageJob& job) {
			pend->regs.vf[16] = job.vf_regs.vf[16];
			pend->regs.vf[18] = job.vf_regs.vf[18];
			pend->ready.store(true, std::memory_order_release);
		};
		static const bool vfcheck = std::getenv("RT_NATIVE_STAGE_VFCHECK") != nullptr;
		if (vfcheck) {
			leftovers(*m, snap, stream, vif, &pend->check);
			pend->checking = true;
		}
		pending_ = pend;
		{
			std::lock_guard<std::mutex> l(m_);
			q_.push_front(std::move(tail));
			for (auto& j : jobs) q_.push_back(std::move(j));
		}
		cv_.notify_all();
		if (!send_marker(c, depth, s->seq)) {
			++st_.unwinds;
			return 0;
		}
		sent = true;
	}
#endif
	if (!sent) {
		// The reference: the whole stream here, its kicks into rt_gif's PATH1 as VU1's XGKICKs
		// would be.
		StageJob j;
		j.snap = snap;
		j.stream = stream;
		j.vif = vif;
		j.begin = 0;
		j.end = 4 * m->qwc;
		const uint64_t j0 = now_ns();
		inline_unit_.run(j);
		st_.job_ns += now_ns() - j0;
		st_.errors += j.errors;
		++st_.parts;
		// VF16 and VF18 as the stream leaves them (a later guest program reads them before writing).
		{
			RcVu0& g = h_.vu1().regs();
			const RcVu0& u = inline_unit_.vu().regs();
			g.vf[16] = u.vf[16];
			g.vf[18] = u.vf[18];
			static const bool vfcheck = std::getenv("RT_NATIVE_STAGE_VFCHECK") != nullptr;
			if (vfcheck) {
				// The workers' way (the last three starts again) against the whole stream's.
				RcVu0 t{};
				leftovers(*m, snap, stream, vif, &t);
				++st_.vf_checked;
				if (std::memcmp(&t.vf[16], &u.vf[16], 16) != 0 || std::memcmp(&t.vf[18], &u.vf[18], 16) != 0)
					++st_.vf_bad;
			}
		}
		static const char* sc = std::getenv("RT_NATIVE_STAGE_SPLITCHECK");
		if (sc) {
			// The parts of --gs metal (RT_NATIVE_STAGE_SPLITCHECK = starts per part) run here one
			// after the other, their packets compared with the whole stream's.
			std::vector<rt::gif::Qword> cat;
			for (auto& p : make_parts(*m, snap, stream, vif, uint32_t(std::atoi(sc)))) {
				StageUnit& u = split_unit_;
				u.run(*p);
				st_.errors += p->errors;
				cat.insert(cat.end(), p->packets.begin(), p->packets.end());
			}
			++st_.checked;
			if (cat.size() != j.packets.size()) {
				++st_.check_bad;
			} else {
				for (size_t i = 0; i < cat.size(); ++i) {
					if (cat[i].lo == j.packets[i].lo && cat[i].hi == j.packets[i].hi) continue;
					if (cat[i].lo == j.packets[i].lo && (cat[i].hi ^ j.packets[i].hi) == (1ull << 47)) ++st_.check_adc;
					else ++st_.check_bad;
				}
			}
		}
		static const bool do_check = std::getenv("RT_NATIVE_STAGE_CHECK") != nullptr;
		if (do_check) {
			const int r = check(c, depth, addr, j);
			st_.ns += now_ns() - t0;
			return r;
		}
		static const char* wb_env = std::getenv("RT_NATIVE_STAGE_WRITEBACK");
		static const uint32_t writeback = wb_env ? uint32_t(std::strtoul(wb_env, nullptr, 0)) : 0;
		if (writeback) {
			// The guest VU1 and VIF1 as the emulated path leaves them (a check of what later
			// programs read from them): 1 VF and ACC (RT_NATIVE_STAGE_VFMASK: which VF, bit 32
			// ACC), 2 VI0-15, 4 the control registers, 8 data memory, 16 VIF1's registers.
			RcVu0& g = h_.vu1().regs();
			const RcVu0& u = inline_unit_.vu().regs();
			if (writeback & 1) {
				static const char* vm = std::getenv("RT_NATIVE_STAGE_VFMASK");
				static const uint64_t vfmask = vm ? std::strtoull(vm, nullptr, 0) : ~0ull;
				for (int k = 0; k < 32; ++k)
					if (vfmask >> k & 1) g.vf[k] = u.vf[k];
				if (vfmask >> 32 & 1) g.acc = u.acc;
			}
			if (writeback & 2) std::memcpy(g.vi, u.vi, 16 * 4);
			if (writeback & 4) std::memcpy(g.vi + 16, u.vi + 16, 16 * 4);
			if (writeback & 8) std::memcpy(h_.vu1().data(), inline_unit_.vu().data(), rt::vu::kMemSize);
			if (writeback & 16) h_.vif1().set_regs(inline_unit_.vif().regs());
		}
		size_t at = 0;
		rt::gif::GifUnit& gif = h_.gif();
		for (uint32_t k : j.kicks) {
			gif.push(rt::gif::Path::P1, j.packets.data() + at, k);
			gif.run();
			at += k;
		}
		st_.kicks += j.kicks.size();
		st_.kick_qwords += j.packets.size();
	}
	c->budget -= int64_t(kUnitsPerCall + kUnitsPerChunk * m->chunks);
	c->pc = uint32_t(c->gpr[31].lo);  // jr $ra
	st_.ns += now_ns() - t0;
	return 0;
}

// Parts of about `per_part` starts each (0: one), cut where the scan allows: each part a second
// unit runs from the same snapshot; a part after the first enters VIF1 with the CYCLE and double
// buffer of its cut and drops its first kick, a part before the last kicks its last start's
// output at its end.
std::vector<std::unique_ptr<StageJob>> NativeStage::make_parts(const Mesh& m, const std::shared_ptr<const StageSnap>& snap,
                                                             const uint8_t* stream, const rt::vif::Vif::Regs& vif,
                                                             uint32_t per_part) {
	const uint32_t nparts = per_part && !m.cuts.empty() ? std::max(1u, (m.starts + per_part / 2) / per_part) : 1u;
	std::vector<uint32_t> ends;  // indices into m.cuts after which a part ends
	for (uint32_t k = 1; k < nparts; ++k) ends.push_back(uint32_t(uint64_t(m.starts) * k / nparts) - 1);
	std::vector<std::unique_ptr<StageJob>> jobs;
	for (size_t k = 0; k <= ends.size(); ++k) {
		auto j = std::make_unique<StageJob>();
#if RT_BOOT_GS_HW
		j->packets = rt::gs::qword_pool().take();  // (R7b: a buffer the GS thread handed back)
#endif
		j->snap = snap;
		j->stream = stream;
		j->vif = vif;
		j->begin = k == 0 ? 0 : m.cuts[ends[k - 1]].word;
		j->end = k == ends.size() ? 4 * m.qwc : m.cuts[ends[k]].word;
		if (k > 0) {
			const Mesh::Cut& cut = m.cuts[ends[k - 1]];
			j->vif.cl = cut.cl;
			j->vif.wl = cut.wl;
			j->vif.base = m.base;
			j->vif.ofst = m.ofst;
			j->vif.stat = cut.dbf ? (j->vif.stat | rt::vif::stat::kDbf) : (j->vif.stat & ~rt::vif::stat::kDbf);
			j->vif.tops = cut.dbf ? m.base + m.ofst : m.base;
			j->drop_first_kick = true;
		}
		j->kick_last = k < ends.size();
		jobs.push_back(std::move(j));
	}
	return jobs;
}

// RT_NATIVE_STAGE_CHECK=1 (reference path): the translated function runs too (the guest VU1 as
// without the override), and its kicks are compared with the job's (which are not sent).
int NativeStage::check(RcEe* c, uint32_t depth, uint32_t addr, StageJob& j) {
	std::vector<rt::gif::Qword> real;
	std::vector<uint32_t> real_kicks;
	h_.on_xgkick = [&](const rt::gif::Qword* q, size_t n) {
		real.insert(real.end(), q, q + n);
		real_kicks.push_back(uint32_t(n));
	};
	const bool returned = h_.call_translated(c, kMeshSend, depth);
	h_.on_xgkick = nullptr;
	if (!returned) return 0;
	size_t diff = 0, first = ~size_t(0);
	const size_t nq = std::min(real.size(), j.packets.size());
	for (size_t i = 0; i < nq; ++i)
		if (real[i].lo != j.packets[i].lo || real[i].hi != j.packets[i].hi) {
			if (first == ~size_t(0)) first = i;
			++diff;
		}
	++st_.checked;
	if (diff || real.size() != j.packets.size() || real_kicks != j.kicks) {
		++st_.check_bad;
		if (st_.check_bad <= 20) {
			std::fprintf(stderr, "native_stage_check mesh %08x kicks %zu/%zu qwords %zu/%zu differ %zu first %lld", addr,
			             real_kicks.size(), j.kicks.size(), real.size(), j.packets.size(), diff,
			             first == ~size_t(0) ? -1ll : (long long)first);
			if (first != ~size_t(0))
				std::fprintf(stderr, " real %016llx %016llx native %016llx %016llx",
				             (unsigned long long)real[first].hi, (unsigned long long)real[first].lo,
				             (unsigned long long)j.packets[first].hi, (unsigned long long)j.packets[first].lo);
			std::fprintf(stderr, "\n");
		}
	}
	return 0;
}

int NativeStage::measure(RcEe* c, uint32_t depth) {
	uint32_t ram_size = 0;
	uint8_t* ram = rt_mem_region(h_.mem(), RT_MEM_RAM, &ram_size);
	const uint32_t mesh = uint32_t(c->gpr[4].lo) & 0x1ffffffu;
	++st_.calls;
	uint32_t qwc = 0, n = 0;
	if (ram && mesh + 0x70 <= ram_size) {
		n = rd32(ram + mesh + 0x10);
		for (uint32_t i = 0; i < n && i < 11; ++i) qwc += rd32(ram + mesh + 0x14 + 8 * i) & 0xffffu;
	}
	static const char* dump = std::getenv("RT_NATIVE_STAGE_DUMP");
	if (dump && ram && !meshes_.count(mesh)) {
		meshes_[mesh];
		const uint32_t data = (mesh + 0x7fu) & ~0xfu;
		if (data + 16u * qwc <= ram_size) {
			char path[512];
			std::snprintf(path, sizeof path, "%s/mesh_%08x.bin", dump, mesh);
			if (std::FILE* f = std::fopen(path, "wb")) {
				std::fwrite(ram + mesh, 1, 0x70, f);
				std::fwrite(ram + data, 1, 16u * qwc, f);
				std::fclose(f);
			}
		}
	}
	const uint64_t s0 = h_.stats().vu1_starts, k0 = h_.stats().vu1_xgkicks;
	const uint64_t c0 = h_.clock_cycles();
	const bool returned = h_.call_translated(c, kMeshSend, depth);
	const uint64_t c1 = h_.clock_cycles();
	if (!returned) {
		++st_.unwinds;
		return 0;
	}
	const uint64_t ds = h_.stats().vu1_starts - s0, dk = h_.stats().vu1_xgkicks - k0;
	++st_.measured_calls;
	st_.measured_cycles += c1 - c0;
	st_.qwords += qwc;
	st_.chunks += n;
	st_.starts += ds;
	st_.kicks += dk;
	static const bool log = std::getenv("RT_NATIVE_STAGE_LOG") != nullptr;
	if (log)
		std::fprintf(stderr, "native_stage_call %08x ra %08x chunks %u qwc %u cycles %llu starts %llu kicks %llu\n", mesh,
		             uint32_t(c->gpr[31].lo), n, qwc, (unsigned long long)(c1 - c0), (unsigned long long)ds,
		             (unsigned long long)dk);
	return 0;
}

std::shared_ptr<StageSnap> NativeStage::snapshot(const Mesh& m) {
	auto snap = std::make_shared<StageSnap>();
	snap->regs = h_.vu1().regs();
	std::memcpy(snap->data, h_.vu1().data(), rt::vu::kMemSize);
	const uint64_t mpg = h_.stats().vu1_mpg_bytes;
	if (!micro_ || mpg != last_mpg_) {
		last_mpg_ = mpg;
		micro_ = std::make_shared<const std::vector<uint8_t>>(h_.vu1().micro(), h_.vu1().micro() + rt::vu::kMemSize);
	}
	snap->micro = micro_;
	for (uint32_t pc : m.pcs) snap->fns.emplace_back(pc, h_.vu1_aot_fn(pc));
	return snap;
}

bool NativeStage::run_stream(const std::shared_ptr<const std::vector<uint8_t>>& flat,
                             const std::function<bool(uint64_t)>& send, std::string* why, bool vf_exact) {
	const uint64_t t0 = now_ns();
	Mesh m;
	const uint32_t qwc = uint32_t(flat->size() / 16);
	m.qwc = qwc;  // (make_parts ends the last part there)
	if (!scan(flat->data(), qwc, &m)) {
		if (why) *why = m.why;
		return false;
	}
	m.cuts.clear();  // one part
	++st_.streams_extra;
	st_.qwords += qwc;
	st_.starts += m.starts;
	// vf_exact: the stream's programs see VF16 and VF18 as the guest VU1 would have them (the last
	// mesh's, settled first), and leave them in the guest VU1 as they would (the leftovers below).
	if (vf_exact) settle();
	auto snap = snapshot(m);
	const rt::vif::Vif::Regs vif = h_.vif1().regs();
	const uint8_t* stream = flat->data();
	apply_after(m, stream);
#if RT_BOOT_GS_HW
	if (!threads_.empty()) {
		const uint32_t seq = ++seq_;
		// --view-flip: the workers run a copy whose matrices (the V4-32 UNPACKs' local-to-screen
		// matrices: the shadows' bones, the snow's camera, the 0x2b20 objects' bones) are turned; the
		// guest VU1 got the game's above (apply_after). vf_exact is PI5b's objects: those behind the
		// turned camera are hidden (view_flip.h flip_stream).
		std::shared_ptr<const std::vector<uint8_t>> dflat = flat;
		if (flip_) {
			auto c = std::make_shared<std::vector<uint8_t>>(*flat);
			if (flip_->flip_stream(c.get(), vf_exact)) dflat = std::move(c);
		}
		std::vector<std::unique_ptr<StageJob>> jobs = make_parts(m, snap, dflat->data(), vif, 0);
		auto s = std::make_shared<rt::gs::NativeStream>(seq, jobs.size());
		for (size_t k = 0; k < jobs.size(); ++k)
			jobs[k]->done = [s, k, dflat](StageJob& job) { s->part_done(k, std::move(job.packets)); };
		st_.parts += jobs.size();
		gpu_->stage_push(s);
		std::unique_ptr<StageJob> tail;
		if (vf_exact) {
			auto pend = std::make_shared<Pending>();
			tail = std::make_unique<StageJob>(leftovers_job(m, snap, stream, vif));
			tail->done = [pend, flat](StageJob& job) {
				pend->regs.vf[16] = job.vf_regs.vf[16];
				pend->regs.vf[18] = job.vf_regs.vf[18];
				pend->ready.store(true, std::memory_order_release);
			};
			pending_ = pend;
		}
		{
			std::lock_guard<std::mutex> l(m_);
			if (tail) q_.push_front(std::move(tail));
			for (auto& j : jobs) q_.push_back(std::move(j));
		}
		if (vf_exact) cv_.notify_all();
		else cv_.notify_one();
		const bool r = send(rt::gs::stage_marker_value(seq));
		st_.ns += now_ns() - t0;
		return r;
	}
#endif
	StageJob j;
	j.snap = snap;
	j.stream = stream;
	j.vif = vif;
	j.begin = 0;
	j.end = 4 * qwc;
	inline_unit_.run(j);
	st_.errors += j.errors;
	++st_.parts;
	if (vf_exact) {
		RcVu0& g = h_.vu1().regs();
		g.vf[16] = inline_unit_.vu().regs().vf[16];
		g.vf[18] = inline_unit_.vu().regs().vf[18];
	}
	size_t at = 0;
	rt::gif::GifUnit& gif = h_.gif();
	for (uint32_t k : j.kicks) {
		gif.push(rt::gif::Path::P1, j.packets.data() + at, k);
		gif.run();
		at += k;
	}
	st_.kicks += j.kicks.size();
	st_.kick_qwords += j.packets.size();
	const bool r = send(0);
	st_.ns += now_ns() - t0;
	return r;
}

bool NativeStage::run_check(const std::vector<uint8_t>& flat, std::vector<rt::gif::Qword>* packets,
                            std::vector<uint32_t>* kicks, uint32_t* starts, RcVu0* end_regs) {
	Mesh m;
	const uint32_t qwc = uint32_t(flat.size() / 16);
	if (!scan(flat.data(), qwc, &m)) return false;
	StageJob j;
	j.snap = snapshot(m);
	j.stream = flat.data();
	j.vif = h_.vif1().regs();
	j.begin = 0;
	j.end = 4 * qwc;
	split_unit_.run(j);
	st_.errors += j.errors;
	if (starts) *starts = j.starts;
	if (end_regs) *end_regs = split_unit_.vu().regs();
	*packets = std::move(j.packets);
	*kicks = std::move(j.kicks);
	return true;
}

std::string NativeStage::report() const {
	char b[1100];
	std::snprintf(b, sizeof b,
	              "native_stage mode %s bound %d calls %llu native %llu refused %llu other_streams %llu parts %llu chunks %llu qwords %llu "
	              "starts %llu kicks %llu kick_qwords %llu errors %llu ring_waits %llu unwinds %llu cpu_ms %.1f "
	              "inline_job_ms %.1f workers %zu worker_jobs %llu worker_ms %.1f worker_errors %llu checked %llu "
	              "check_bad %llu check_adc %llu after_tail %llu after_skipped %llu vf_runs %llu vf_whole %llu "
	              "vf_checked %llu vf_bad %llu vf_waits %llu vf_wait_ms %.1f%s%s\n"
	              "native_stage measured calls %llu guest_cycles %llu\n",
	              mode_ == Mode::kMeasure ? "measure" : "native", h_.override_bound(kMeshSend) ? 1 : 0,
	              (unsigned long long)st_.calls, (unsigned long long)st_.native, (unsigned long long)st_.refused,
	              (unsigned long long)st_.streams_extra, (unsigned long long)st_.parts, (unsigned long long)st_.chunks, (unsigned long long)st_.qwords,
	              (unsigned long long)st_.starts, (unsigned long long)st_.kicks, (unsigned long long)st_.kick_qwords,
	              (unsigned long long)st_.errors, (unsigned long long)st_.ring_waits, (unsigned long long)st_.unwinds,
	              double(st_.ns) * 1e-6, double(st_.job_ns) * 1e-6, threads_.size(),
	              (unsigned long long)worker_jobs_.load(), double(worker_ns_.load()) * 1e-6,
	              (unsigned long long)worker_errors_.load(), (unsigned long long)st_.checked,
	              (unsigned long long)st_.check_bad, (unsigned long long)st_.check_adc, (unsigned long long)st_.after_tail,
	              (unsigned long long)st_.after_skipped, (unsigned long long)st_.vf_runs,
	              (unsigned long long)st_.vf_whole, (unsigned long long)st_.vf_checked, (unsigned long long)st_.vf_bad,
	              (unsigned long long)st_.vf_waits, double(st_.vf_wait_ns) * 1e-6, st_.first_refusal.empty() ? "" : " first_refusal ",
	              st_.first_refusal.c_str(), (unsigned long long)st_.measured_calls,
	              (unsigned long long)st_.measured_cycles);
	std::string r = b;
	if (stage_gpu_) {
		char g[600];
		std::snprintf(g, sizeof g,
		              "native_stage gpu calls %llu built %llu refused %llu build_ms %.1f not_ready %llu checked %llu check_bad %llu%s%s\n",
		              (unsigned long long)st_.gpu_calls, (unsigned long long)st_.gpu_built,
		              (unsigned long long)st_.gpu_refused, double(st_.gpu_build_ns) * 1e-6,
		              (unsigned long long)st_.gpu_not_ready, (unsigned long long)st_.gpu_checked,
		              (unsigned long long)st_.gpu_check_bad, st_.first_gpu_refusal.empty() ? "" : " first_refusal ",
		              st_.first_gpu_refusal.c_str());
		r += g;
	}
	return r;
}

}  // namespace rt::boot
