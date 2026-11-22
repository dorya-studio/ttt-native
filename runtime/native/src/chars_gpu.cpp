// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_native's static form of a mesh list for GPU skinning (include/rt_native/chars_gpu.h). The
// walk is skin_mesh_entry's (chars.cpp) without the skinning; skin_gpu_vertex, the C++ form of
// the vertex shader, is skin_programs.cpp's.
#include "rt_native/chars_gpu.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace rt::native {

namespace {

float f32(uint32_t u) {
	float f;
	std::memcpy(&f, &u, 4);
	return f;
}

uint64_t fnv(uint64_t h, uint64_t v) { return (h ^ v) * 0x100000001b3ull; }


Qw ad_qword(uint32_t reg, uint64_t value) {
	Qw q;
	q.w[0] = uint32_t(value);
	q.w[1] = uint32_t(value >> 32);
	q.w[2] = reg;
	return q;
}

}  // namespace

uint64_t gpu_list_key(const EeImage& ee, uint32_t list) {
	uint64_t h = fnv(0xcbf29ce484222325ull, list);
	const uint32_t count = ee.u32(list);
	const uint32_t table = list + ee.u32(list + 4);
	h = fnv(h, count);
	for (uint32_t e = 0; e < count && e < 4096; ++e) {
		const uint32_t ent = table + 12 * e;
		const uint32_t addr = ee.u32(ent);
		h = fnv(fnv(fnv(h, addr), ee.u32(ent + 4)), ee.u32(ent + 8));
		const Qw q = ee.qw(addr);
		h = fnv(fnv(h, uint64_t(q.w[0]) | uint64_t(q.w[1]) << 32), uint64_t(q.w[2]) | uint64_t(q.w[3]) << 32);
	}
	return h;
}

bool build_gpu_list(const EeImage& ee, uint32_t list, GpuList* g) {
	*g = GpuList{};
	g->key = gpu_list_key(ee, list);
	for (int32_t& s : g->slot_bone) s = -1;
	WalkStats& st = g->stats;
	++st.lists;
	auto fail = [&](const char* why) {
		st.error = why;
		return false;
	};
	const uint32_t count = ee.u32(list);
	const uint32_t table = list + ee.u32(list + 4);
	uint32_t s7 = 0;
	uint64_t s4 = 0;
	// The registers the marker stream has set (index: register), and whether set.
	uint64_t regs[128] = {};
	bool set[128] = {};
	std::vector<GsW> pending;  // group-header writes not emitted yet
	bool run_open = false;
	uint32_t packet = 0;
	auto close_run = [&]() {
		if (!run_open) return;
		g->ad.push_back(ad_qword(kMarkerReg, marker_value(0, uint32_t(g->runs.size() - 1))));
		run_open = false;
	};
	for (uint32_t e = 0; e < count; ++e) {
		const uint32_t ent = table + 12 * e;
		const uint32_t addr = ee.u32(ent), qwc = ee.u32(ent + 4);
		const uint32_t end = addr + 16 * qwc;
		if (!ee.ok(addr, 16u * qwc)) return fail("mesh entry outside memory");
		++st.entries;
		++g->entries;
		g->in_qwc += qwc;
		g->out_qwc += ee.u32(ent + 8);
		uint32_t rec = addr;
		for (bool stop = false; !stop;) {
			if (rec + 16 > end) return fail("record chain runs past its chunk");
			const uint32_t kind = ee.u32(rec + 12);
			if (kind == 1) {
				const std::vector<GsW> w = decode_gif({ee.qw(rec), ee.qw(rec + 16), ee.qw(rec + 32)});
				pending.insert(pending.end(), w.begin(), w.end());
				s7 = ee.u32(rec + 0x1c);
				s4 = uint64_t(ee.u32(rec + 0x28)) | uint64_t(ee.u32(rec + 0x2c)) << 32;
				rec += 48;
				packet += 3;
				++st.groups;
			} else if (kind == 0) {
				const uint32_t nbones = ee.u32(rec);
				for (uint32_t k = 0; k < nbones && k < 20; ++k) {
					const uint32_t id = ee.u32(rec + 16 + 8 * k);
					if (id > 255) return fail("bone id past 255");
					g->slot_bone[k] = int32_t(id);
					g->max_bone = std::max(g->max_bone, id);
				}
				++st.bone_lists;
				stop = true;
			} else if (kind == 2) {
				std::vector<GsW> w = pending;
				pending.clear();
				const std::vector<GsW> tex = decode_gif({ee.qw(rec), ee.qw(rec + 16)});
				w.insert(w.end(), tex.begin(), tex.end());
				const std::vector<GsW> prim = decode_gif({ee.qw(rec + 32)});
				w.insert(w.end(), prim.begin(), prim.end());
				bool change = false;
				for (const GsW& x : w)
					if (x.reg >= 128 || !set[x.reg] || regs[x.reg] != x.value) change = true;
				if (change || !run_open) {
					close_run();
					for (const GsW& x : w) {
						if (x.reg >= 128) return fail("state write past register 0x7f");
						if (set[x.reg] && regs[x.reg] == x.value) continue;
						g->ad.push_back(ad_qword(x.reg, x.value));
						regs[x.reg] = x.value;
						set[x.reg] = true;
					}
					GpuRun r;
					r.first_tri = uint32_t(g->tris.size());
					r.first_strip = uint32_t(g->strips.size());
					g->runs.push_back(r);
					run_open = true;
				}
				const uint32_t tag = ee.u32(rec + 32);
				stop = (tag & 0x8000u) != 0;
				const uint32_t nloop = tag & 0x7fffu;
				GpuStrip s;
				if (s7 != 0) s.prog = 3;
				else if (s4 == 0) s.prog = 0;
				else s.prog = 1;
				if (s.prog == 1) {
					const uint32_t a3 = uint32_t(s4) != 0 ? uint32_t(s4) : uint32_t(s4 >> 32);  // 0x0250 : 0x0750
					s.spec = f32(a3);
					s.power = a3 & 0xffu;
				}
				const uint32_t pi = s.prog == 0 ? 0 : s.prog == 3 ? 3 : uint32_t(s4) != 0 ? 1 : 2;
				s.first = uint32_t(g->verts.size());
				const uint32_t strip_index = uint32_t(g->strips.size());
				g->strips.push_back(s);
				g->packet_first.push_back(packet + 3);
				packet += 3 + 3 * nloop;
				rec += 48;
				for (uint32_t v = 0; v < nloop; ++v) {
					SkinIn in;
					const uint32_t size = read_vertex(ee, rec, &in);
					if (size == 0 || rec + 16 * size > end) return fail("vertex record outside its chunk");
					GpuVertex gv;
					std::memset(&gv, 0, sizeof gv);
					std::memcpy(gv.stq, in.stq, 16);
					for (uint32_t k = 0; k < 4; ++k) {
						const uint32_t vi = in.vi[k] & 0xffffu;
						if (k > 0 && vi == 0) {
							for (uint32_t j = k; j < 4; ++j) gv.bone[j] = kNoBone;
							break;
						}
						if (vi < 12 || (vi - 12) % 12 != 0 || (vi - 12) / 12 >= 20)
							return fail("a palette offset that is not a slot");
						const int32_t b = g->slot_bone[(vi - 12) / 12];
						if (b < 0) return fail("a palette slot no bone list of the list filled");
						gv.bone[k] = uint32_t(b);
						if (k < in.nb) {
							std::memcpy(gv.n[k], in.n[k], 16);
							std::memcpy(gv.p[k], in.p[k], 16);
						}
					}
					g->verts.push_back(gv);
					if (v >= 2) {
						const uint32_t i = uint32_t(g->verts.size()) - 1;
						g->tris.push_back(GpuTri{{i - 2, i - 1, i}, strip_index});
					}
					rec += 16 * size;
					++st.vertices;
					++st.by_program[pi];
				}
				++st.strips;
				GpuRun& r = g->runs.back();
				++r.strips;
				r.tris = uint32_t(g->tris.size()) - r.first_tri;
			} else {
				return fail("unknown record kind");
			}
		}
	}
	close_run();
	g->packet_qwords = packet;
	return true;
}

GpuPass gpu_pass_from(const Vu0Mem& m, const SkinRegs& r) {
	GpuPass p;
	std::memcpy(p.q0, m.q(0), 16);
	std::memcpy(p.q1, m.q(1), 16);
	for (uint32_t i = 0; i < 4; ++i) std::memcpy(p.l[i], m.q(8 + i), 16);
	for (uint32_t i = 0; i < 3; ++i) std::memcpy(p.env[i], m.q(252 + i), 16);
	std::memcpy(p.vf[0], r.vf8, 16);
	std::memcpy(p.vf[1], r.vf9, 16);
	std::memcpy(p.vf[2], r.vf10, 16);
	std::memcpy(p.vf[3], r.vf11, 16);
	p.mode[0] = r.spec_is_diffuse ? 1u : 0u;
	p.mode[1] = p.mode[2] = p.mode[3] = 0;
	return p;
}

}  // namespace rt::native
