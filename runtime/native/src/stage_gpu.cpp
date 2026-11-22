// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_native: the static form of TTT's VU1 stage meshes (stage_gpu.h).
#include "rt_native/stage_gpu.h"

#include <cstdio>
#include <cstring>
#include <map>

extern "C" int rt_stage_vu1_0280_record(const void* regs, uint8_t* data, uint32_t vi5, uint32_t vi6, uint32_t k);
extern "C" const unsigned rt_stage_vu1_regs_bytes;

namespace rt::native {

namespace {

uint64_t lo64(const Qw& q) { return uint64_t(q.w[0]) | uint64_t(q.w[1]) << 32; }
uint64_t hi64(const Qw& q) { return uint64_t(q.w[2]) | uint64_t(q.w[3]) << 32; }
bool same(const Qw& a, const Qw& b) { return std::memcmp(a.w, b.w, 16) == 0; }

}  // namespace

uint32_t stage_loop_of(uint32_t f) {
	// 0x0328-0x0448: flag 8, 2, 1, 16, 4, 1024, 32, 64, 256, else 0x0458.
	if (f & 8) return 4;      // 0x0940
	if (f & 2) return 6;      // 0x0ca8
	if (f & 1) return 5;      // 0x0b70
	if (f & 16) return 1;     // 0x05b0
	if (f & 4) return 7;      // 0x0de0
	if (f & 1024) return 7;   // 0x0de0
	if (f & 32) return 2;     // 0x06e0
	if (f & 64) return 0;     // 0x0458
	if (f & 256) return 3;    // 0x0810
	return 0;
}

bool build_stage_gpu(const std::vector<StageStartCapture>& starts, const std::vector<Qw>& packets,
                     const std::vector<uint32_t>& kicks, uint32_t vi12, StageGpuMesh* m, std::string* why) {
	char b[160];
	auto fail = [&](const char* fmt, uint32_t x = 0, uint32_t y = 0) {
		std::snprintf(b, sizeof b, fmt, x, y);
		if (why) *why = b;
		return false;
	};
	*m = StageGpuMesh{};
	if (starts.empty()) return fail("no starts");
	if (kicks.size() != starts.size()) return fail("kicks %u for %u starts", uint32_t(kicks.size()), uint32_t(starts.size()));
	std::vector<uint32_t> kick_at(kicks.size() + 1, 0);
	for (size_t k = 0; k < kicks.size(); ++k) kick_at[k + 1] = kick_at[k] + kicks[k];
	if (kick_at.back() != packets.size()) return fail("packet qwords %u, kicks %u", uint32_t(packets.size()), kick_at.back());

	// The GS state the strips leave, to write only what changes (unknown before the first strip).
	std::map<uint32_t, uint64_t> cur;
	std::vector<Qw> pending;
	bool open_run = false;
	auto write = [&](uint32_t reg, uint64_t v) {
		auto it = cur.find(reg);
		if (it != cur.end() && it->second == v) return;
		cur[reg] = v;
		Qw q;
		q.w[0] = uint32_t(v);
		q.w[1] = uint32_t(v >> 32);
		q.w[2] = reg;
		pending.push_back(q);
	};
	// A run with the pending writes as one GIF packet (a PACKED A+D tag with EOP, then the writes).
	auto new_run = [&] {
		StageRun run;
		run.ad_first = uint32_t(m->ad.size());
		run.first_tri = uint32_t(m->tris.size());
		if (!pending.empty()) {
			Qw tag;
			tag.w[0] = uint32_t(pending.size()) | 0x8000u;  // NLOOP, EOP
			tag.w[1] = 1u << 28;                            // NREG 1, PACKED
			tag.w[2] = 0xeu;                                // A+D
			m->ad.push_back(tag);
			m->ad.insert(m->ad.end(), pending.begin(), pending.end());
			run.ad_n = uint32_t(pending.size()) + 1;
			pending.clear();
		}
		m->runs.push_back(run);
	};

	// Every start but the last (whose output stays pending in VU1 memory: rt-boot's apply_after).
	const uint32_t drawn = uint32_t(starts.size()) - 1;
	for (uint32_t si = 0; si < drawn; ++si) {
		const StageStartCapture& st = starts[si];
		if (st.pc != 0x0280u) return fail("start %u at pc 0x%04x", si, st.pc);
		if (st.img.size() != kStageImage) return fail("start %u image of %u qwords", si, uint32_t(st.img.size()));
		const Qw* pk = packets.data() + kick_at[si + 1];
		const uint32_t pn = kicks[si + 1];
		const uint32_t in_q = uint32_t(m->in.size());
		m->in.insert(m->in.end(), st.img.begin(), st.img.end());
		const uint32_t out_base = m->out_qwords;
		uint32_t q = 0, off = 0;
		for (;;) {
			if (q + 6 > kStageImage) return fail("start %u: record at %u past the image", si, q);
			const uint32_t flags = st.img[q].w[0] & 0xffffu;
			const uint32_t vi9 = st.img[q + 5].w[0] & 0xffffu;
			const uint32_t n = vi9 & vi12 & 0xffffu;
			if (n && q + 6 + 4 * n > kStageImage) return fail("start %u: record at %u past the image", si, q);
			const uint32_t on = 5 + 3 * n;
			if (off + on > pn) return fail("start %u: packet of %u qwords too short", si, pn);
			for (uint32_t j = 0; j < 5; ++j)
				if (!same(pk[off + j], st.img[q + 1 + j])) return fail("start %u: header qword %u differs", si, j);
			const Qw& ad = st.img[q + 1];
			const Qw& tag = st.img[q + 5];
			const uint64_t al = lo64(ad), th = lo64(tag);
			// Three PACKED state writes: NLOOP 3 of one register, or NLOOP 1 of three (the game's
			// A+D, CLAMP_1, TEX0_1). Each descriptor is A+D (the register in the qword) or a TEX0 or
			// CLAMP of either context (the low 64 bits written to it, as the A+D form would).
			const uint64_t anl = al & 0x7fff, anr = al >> 60;
			uint32_t dreg[3] = {0, 0, 0};
			bool ad3 = (anl == 3 && anr == 1) || (anl == 1 && anr == 3);
			for (uint32_t j = 0; j < 3 && ad3; ++j) {
				const uint32_t d = uint32_t(hi64(ad) >> (4 * (anr == 1 ? 0 : j))) & 0xfu;
				if (d == 0xe) dreg[j] = st.img[q + 2 + j].w[2] & 0xffu;
				else if (d >= 0x6 && d <= 0x9) dreg[j] = d;
				else ad3 = false;
			}
			if (!ad3 || ((al >> 15) & 1) || ((al >> 58) & 3))
				return fail("not a PACKED tag of three state writes: lo %08x hi %08x", uint32_t(al >> 32), uint32_t(hi64(ad)));
			if ((th & 0x7fff) != n || ((th >> 58) & 3) || (th >> 60) != 3 || hi64(tag) != 0x412)
				return fail("start %u: record at %u: not an ST RGBAQ XYZF2 strip tag", si, q);
			const uint32_t prim = uint32_t(th >> 47) & 0x7ffu;
			const bool more = n != 0 && !(vi9 & 0x8000u);
			if (n && (!((th >> 46) & 1) || (prim & 7) != 4 || (prim & 0x100)))
				return fail("start %u: strip PRIM 0x%x", si, prim);
			if (((th >> 15) & 1) != (more ? 0u : 1u)) return fail("start %u: EOP at record %u", si, q);

			StageRec r;
			r.in_w = 4 * in_q;
			r.out_w = 4 * out_base;
			r.vi5 = q;
			r.vi6 = kStageImage + off;
			const uint32_t loop = stage_loop_of(flags);
			m->recs[loop].push_back(r);
			++m->loop_records[loop];
			for (uint32_t k = 0; k < (n ? n : 1u); ++k) {
				StageItem it;
				it.in_w = r.in_w;
				it.out_w = r.out_w;
				it.vi56 = r.vi5 | r.vi6 << 16;
				it.k = k;
				m->items[loop].push_back(it);
				if (n && k == n - 1) {
					m->has_last = true;
					m->last = it;
				}
			}
			StageGpuMesh::Order o;
			o.rec = r;
			o.loop = loop;
			o.more = more ? 1u : 0u;
			o.out_q = out_base + off;
			o.out_n = on;
			m->order.push_back(o);
			++m->records;

			// The strip's state, then its triangles.
			for (uint32_t j = 0; j < 3; ++j) write(dreg[j], lo64(st.img[q + 2 + j]));
			if (n) {
				write(0x00u, uint64_t(prim));
				++m->strips;
				m->verts += n;
				if (n > m->max_verts) m->max_verts = n;
			}
			if (n >= 3) {
				if (!pending.empty() || !open_run) {
					new_run();
					open_run = true;
				}
				const uint32_t base = out_base + off + 5;
				for (uint32_t k = 2; k < n; ++k) {
					StageTri t;
					t.q[0] = base + 3 * (k - 2);
					t.q[1] = base + 3 * (k - 1);
					t.q[2] = base + 3 * k;
					t.strip = m->strips - 1;
					m->tris.push_back(t);
					++m->runs.back().tris;
				}
			}
			off += on;
			if (!more) break;
			q += 6 + 4 * n;
		}
		if (off != pn) return fail("start %u: the records leave %u packet qwords", si, pn - off);
		m->out_qwords += pn;
		++m->starts;
	}
	if (!pending.empty()) new_run();
	// Each run's vertex alpha range (RGBAQ A of the reference run's packets: the mesh's output
	// starts at kick 1).
	for (StageRun& r : m->runs) {
		uint32_t lo = 255, hi = 0;
		for (uint32_t t = r.first_tri; t < r.first_tri + r.tris; ++t)
			for (uint32_t c = 0; c < 3; ++c) {
				const uint32_t a = packets[kick_at[1] + m->tris[t].q[c] + 1].w[3] & 0xffu;
				lo = a < lo ? a : lo;
				hi = a > hi ? a : hi;
			}
		if (r.tris) {
			r.va_min = lo;
			r.va_max = hi;
		}
	}
	m->in.resize(m->in.size() + kStageImage);  // slack: a load past the last image stays in the buffer
	return true;
}

namespace {
// Tier C's floating-point mode (rt_vu's fp_mode_tier_c): round toward zero, denormals flushed.
uint64_t fp_enter() {
	uint64_t v = 0;
#if defined(__aarch64__)
	__asm__ __volatile__("mrs %0, fpcr" : "=r"(v) : : "memory");
	const uint64_t t = v | (3ull << 22) | (1ull << 24);
	__asm__ __volatile__("msr fpcr, %0" : : "r"(t) : "memory");
#elif defined(__x86_64__)
	uint32_t m;
	__asm__ __volatile__("stmxcsr %0" : "=m"(m) : : "memory");
	v = m;
	const uint32_t t = m | (3u << 13) | (1u << 15) | (1u << 6);
	__asm__ __volatile__("ldmxcsr %0" : : "m"(t) : "memory");
#endif
	return v;
}
void fp_leave(uint64_t v) {
#if defined(__aarch64__)
	__asm__ __volatile__("msr fpcr, %0" : : "r"(v) : "memory");
#elif defined(__x86_64__)
	const uint32_t m = uint32_t(v);
	__asm__ __volatile__("ldmxcsr %0" : : "m"(m) : "memory");
#else
	(void)v;
#endif
}
}  // namespace

uint32_t stage_cpu_run(const StageGpuMesh& m, const void* regs, std::vector<Qw>* out, bool per_vertex) {
	const uint64_t fp = fp_enter();
	const uint32_t r = stage_cpu_run_in_mode(m, regs, out, per_vertex);
	fp_leave(fp);
	return r;
}

bool stage_last_vertex(const StageGpuMesh& m, const void* regs, Qw* st, Qw* rgbaq) {
	if (!m.has_last) return false;
	thread_local std::vector<uint8_t> data(16384);
	std::memset(data.data() + 16 * kStageImage, 0, data.size() - 16 * kStageImage);
	std::memcpy(data.data(), m.in.data() + m.last.in_w / 4, 16 * kStageImage);
	const uint32_t vi5 = m.last.vi56 & 0xffffu, vi6 = m.last.vi56 >> 16;
	const uint64_t fp = fp_enter();
	rt_stage_vu1_0280_record(regs, data.data(), vi5, vi6, m.last.k);
	fp_leave(fp);
	const uint32_t vq = vi6 + 5 + 3 * m.last.k;
	std::memcpy(st, data.data() + 16 * vq, 16);
	std::memcpy(rgbaq, data.data() + 16 * (vq + 1), 16);
	return true;
}

uint32_t stage_cpu_run_in_mode(const StageGpuMesh& m, const void* regs, std::vector<Qw>* out, bool per_vertex) {
	out->assign(m.out_qwords, Qw{});
	static_assert(sizeof(Qw) == 16, "qwords");
	if (rt_stage_vu1_regs_bytes != kStageRegsBytes) return uint32_t(m.order.size());
	std::vector<uint8_t> data(16384);
	uint32_t bad = 0, cur_in = ~0u;
	auto image = [&](uint32_t in_w) {
		if (in_w == cur_in) return;
		cur_in = in_w;
		std::memset(data.data(), 0, data.size());
		std::memcpy(data.data(), m.in.data() + in_w / 4, 16 * kStageImage);
	};
	if (!per_vertex) {
		for (const StageGpuMesh::Order& o : m.order) {
			image(o.rec.in_w);
			const int r = rt_stage_vu1_0280_record(regs, data.data(), o.rec.vi5, o.rec.vi6, ~0u);
			if (uint32_t(r) != o.more) ++bad;
			std::memcpy(out->data() + o.out_q, data.data() + 16 * o.rec.vi6, 16 * o.out_n);
		}
		return bad;
	}
	// As the kernels: every item alone, only its own qwords kept (the header with vertex 0).
	for (uint32_t l = 0; l < kStageLoops; ++l)
		for (const StageItem& it : m.items[l]) {
			image(it.in_w);
			const uint32_t vi5 = it.vi56 & 0xffffu, vi6 = it.vi56 >> 16;
			rt_stage_vu1_0280_record(regs, data.data(), vi5, vi6, it.k);
			// Virtual qword v (>= kStageImage) of the start lies at out[out_w / 4 + v - kStageImage].
			const uint32_t base = it.out_w / 4;
			if (it.k == 0) std::memcpy(out->data() + base + vi6 - kStageImage, data.data() + 16 * vi6, 16 * 5);
			const uint32_t vq = vi6 + 5 + 3 * it.k;
			if (base + vq - kStageImage + 3 <= out->size())
				std::memcpy(out->data() + base + vq - kStageImage, data.data() + 16 * vq, 16 * 3);
		}
	return bad;
}

}  // namespace rt::native
