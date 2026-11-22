// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_native's CPU half (include/rt_native/chars.h): the model walk, a minimal GIF decoder and the
// draw collector. The per-vertex skinning (skin_vertex) is skin_programs.cpp's.
#include "rt_native/chars.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace rt::native {

namespace {

float f32(uint32_t u) {
	float f;
	std::memcpy(&f, &u, 4);
	return f;
}
uint32_t u32of(float f) {
	uint32_t u;
	std::memcpy(&u, &f, 4);
	return u;
}

}  // namespace

bool spec_is_diffuse_overlay(const uint8_t* micro) {
	return micro && std::memcmp(micro + 0x250, micro, 8) == 0;
}

uint32_t EeImage::u32(uint32_t addr) const {
	if (!ok(addr, 4)) return 0;
	uint32_t v;
	std::memcpy(&v, ram_ + (addr & 0x01ffffffu), 4);
	return v;
}
uint16_t EeImage::u16(uint32_t addr) const {
	if (!ok(addr, 2)) return 0;
	uint16_t v;
	std::memcpy(&v, ram_ + (addr & 0x01ffffffu), 2);
	return v;
}
uint8_t EeImage::u8(uint32_t addr) const { return ok(addr, 1) ? ram_[addr & 0x01ffffffu] : 0; }
Qw EeImage::qw(uint32_t addr) const {
	Qw q;
	if (ok(addr, 16)) std::memcpy(q.w, ram_ + (addr & 0x01ffffffu), 16);
	return q;
}

uint32_t read_vertex(const EeImage& ee, uint32_t addr, SkinIn* in) {
	if (!ee.ok(addr, 32)) return 0;
	const Qw q0 = ee.qw(addr), q1 = ee.qw(addr + 16);
	for (int i = 0; i < 4; ++i) {
		in->stq[i] = f32(q0.w[i]);
		in->vi[i] = q1.w[i];
	}
	in->nb = q0.w[3] & 7u;
	if (in->nb == 0 || in->nb > 4 || !ee.ok(addr, 32u + 32u * in->nb)) return 0;
	for (uint32_t k = 0; k < in->nb; ++k) {
		const Qw n = ee.qw(addr + 32 + 32 * k), p = ee.qw(addr + 48 + 32 * k);
		for (int i = 0; i < 4; ++i) {
			in->n[k][i] = f32(n.w[i]);
			in->p[k][i] = f32(p.w[i]);
		}
	}
	return 2 + 2 * in->nb;
}

bool skin_mesh_entry(const EeImage& ee, uint32_t ent, uint32_t bones, Vu0Mem& m, SkinRegs& r, WalkState& ws,
                     std::vector<Qw>& packet, WalkStats& st) {
	uint32_t& s7 = ws.env;
	uint64_t& s4 = ws.spec;
	{
		const uint32_t addr = ee.u32(ent), qwc = ee.u32(ent + 4);
		const uint32_t end = addr + 16 * qwc;
		if (!ee.ok(addr, 16u * qwc)) {
			st.error = "mesh entry outside memory";
			return false;
		}
		++st.entries;
		uint32_t rec = addr;
		for (bool stop = false; !stop;) {
			if (rec + 16 > end) {
				st.error = "record chain runs past its chunk";
				return false;
			}
			const uint32_t kind = ee.u32(rec + 12);
			if (kind == 1) {  // group header: GIF tag + two registers; picks the vertex loop
				for (int i = 0; i < 3; ++i) packet.push_back(ee.qw(rec + 16 * uint32_t(i)));
				s7 = ee.u32(rec + 0x1c);
				s4 = uint64_t(ee.u32(rec + 0x28)) | uint64_t(ee.u32(rec + 0x2c)) << 32;
				rec += 48;
				++st.groups;
			} else if (kind == 0) {  // bone list: the palette for the strips after it
				const uint32_t nbones = ee.u32(rec);
				for (uint32_t k = 0; k < nbones && k < 20; ++k) {
					const uint32_t id = ee.u32(rec + 16 + 8 * k);
					const uint32_t b = bones + id * 0xc0u;
					uint32_t* pal = m.qu(12 + 12 * k);
					for (uint32_t q = 0; q < 11; ++q) {
						const uint32_t src = q < 4 ? q + 4 : q < 8 ? q - 4 : q;  // q0-3 <- q4-7, q4-7 <- q0-3
						const Qw v = ee.qw(b + 16 * src);
						std::memcpy(pal + 4 * q, v.w, 16);
					}
				}
				++st.bone_lists;
				stop = true;
			} else if (kind == 2) {  // strip: TEX0_2 tag, TEX0, the strip's GIF tag, vertices
				for (int i = 0; i < 3; ++i) packet.push_back(ee.qw(rec + 16 * uint32_t(i)));
				const uint32_t tag = ee.u32(rec + 32);
				stop = (tag & 0x8000u) != 0;
				const uint32_t nloop = tag & 0x7fffu;
				SkinProgram prog;
				if (s7 != 0) prog = SkinProgram::kEnvMap;
				else if (s4 == 0) prog = SkinProgram::kDiffuse;
				else if (uint32_t(s4) == 0) prog = SkinProgram::kUnused0750;
				else prog = r.spec_is_diffuse ? SkinProgram::kDiffuse : SkinProgram::kSpecular;
				if (prog == SkinProgram::kSpecular || prog == SkinProgram::kUnused0750) {
					const uint32_t a3 = prog == SkinProgram::kSpecular ? uint32_t(s4) : uint32_t(s4 >> 32);
					r.vf6[0] = f32(a3);
					r.vi6 = a3 & 0xffffu;
				}
				const uint32_t pi = prog == SkinProgram::kDiffuse ? 0 : prog == SkinProgram::kSpecular ? 1 : prog == SkinProgram::kUnused0750 ? 2 : 3;
				rec += 48;
				for (uint32_t v = 0; v < nloop; ++v) {
					SkinIn in;
					const uint32_t size = read_vertex(ee, rec, &in);
					if (size == 0 || rec + 16 * size > end) {
						st.error = "vertex record outside its chunk";
						return false;
					}
					SkinOut o;
					skin_vertex(prog, m, r, in, &o);
					packet.push_back(o.stq);
					packet.push_back(o.rgba);
					packet.push_back(o.xyz);
					rec += 16 * size;
					++st.vertices;
					++st.by_program[pi];
				}
				++st.strips;
			} else {
				st.error = "unknown record kind";
				return false;
			}
		}
	}
	return true;
}

bool skin_mesh_list(const EeImage& ee, uint32_t list, uint32_t bones, Vu0Mem& m, SkinRegs& r,
                    std::vector<Qw>& packet, WalkStats& st) {
	++st.lists;
	const uint32_t count = ee.u32(list);
	const uint32_t table = list + ee.u32(list + 4);
	WalkState ws;
	for (uint32_t e = 0; e < count; ++e)
		if (!skin_mesh_entry(ee, table + 12 * e, bones, m, r, ws, packet, st)) return false;
	return true;
}

std::vector<uint32_t> player_mesh_lists(const EeImage& ee, uint32_t player, uint32_t lod) {
	std::vector<uint32_t> out;
	const uint32_t model = ee.u32(ttt::kModelTable + 4u * ee.u16(player + ttt::kOffModelId));
	const uint32_t header = ee.u32(model + 8);
	if (!ee.ok(header, 0x7c)) return out;
	const bool skip1 = int32_t(ee.u32(ttt::kSkipGroup1)) == 1;
	for (uint32_t g = 0; g < 2; ++g) {
		if (skip1 && g == 1) continue;
		for (uint32_t j = 0; j < 5; ++j) {
			const uint32_t list = ee.u32(header + 0x2c + 4 * (lod * 10 + g * 5 + j));
			if (list != 0) out.push_back(list);
		}
	}
	return out;
}

std::vector<GsW> decode_gif(const std::vector<Qw>& pk) {
	std::vector<GsW> out;
	size_t i = 0;
	float q = 1.0f;
	while (i < pk.size()) {
		const Qw& t = pk[i++];
		const uint64_t lo = uint64_t(t.w[0]) | uint64_t(t.w[1]) << 32;
		const uint64_t regs = uint64_t(t.w[2]) | uint64_t(t.w[3]) << 32;
		const uint32_t nloop = uint32_t(lo & 0x7fffu);
		const bool pre = (lo >> 46) & 1u;
		const uint32_t flg = uint32_t(lo >> 58) & 3u;
		uint32_t nreg = uint32_t(lo >> 60) & 15u;
		if (nreg == 0) nreg = 16;
		if (pre && flg != 2) out.push_back(GsW{0x00, (lo >> 47) & 0x7ffu});
		if (flg == 2) {  // IMAGE: skip the data
			i += nloop;
			continue;
		}
		for (uint32_t l = 0; l < nloop; ++l) {
			for (uint32_t r = 0; r < nreg; ++r) {
				const uint32_t d = uint32_t(regs >> (4 * r)) & 15u;
				if (flg == 1) continue;  // REGLIST: not used by the character packets
				if (i >= pk.size()) return out;
				const Qw& v = pk[i++];
				const uint64_t vlo = uint64_t(v.w[0]) | uint64_t(v.w[1]) << 32;
				switch (d) {
				case 0x0: out.push_back(GsW{0x00, vlo & 0x7ffu}); break;
				case 0x1:  // RGBAQ: Q from the last ST
					out.push_back(GsW{0x01, uint64_t(v.w[0] & 0xffu) | uint64_t(v.w[1] & 0xffu) << 8 |
					                            uint64_t(v.w[2] & 0xffu) << 16 | uint64_t(v.w[3] & 0xffu) << 24 |
					                            uint64_t(u32of(q)) << 32});
					break;
				case 0x2:
					q = f32(v.w[2]);
					out.push_back(GsW{0x02, uint64_t(v.w[0]) | uint64_t(v.w[1]) << 32});
					break;
				case 0x4: {  // XYZF2, ADC -> XYZF3
					const bool adc = (v.w[3] >> 15) & 1u;
					const uint64_t x = v.w[0] & 0xffffu, y = v.w[1] & 0xffffu, z = (v.w[2] >> 4) & 0xffffffu,
					               fog = (v.w[3] >> 4) & 0xffu;
					out.push_back(GsW{uint8_t(adc ? 0x0c : 0x04), x | y << 16 | z << 32 | fog << 56});
					break;
				}
				case 0x5: {
					const bool adc = (v.w[3] >> 15) & 1u;
					out.push_back(GsW{uint8_t(adc ? 0x0d : 0x05), uint64_t(v.w[0] & 0xffffu) |
					                                                    uint64_t(v.w[1] & 0xffffu) << 16 |
					                                                    uint64_t(v.w[2]) << 32});
					break;
				}
				case 0xe: out.push_back(GsW{uint8_t(v.w[2] & 0xffu), vlo}); break;
				case 0xf: break;
				default: out.push_back(GsW{uint8_t(d), vlo}); break;  // TEX0_1/2, CLAMP_1/2, FOG(PACKED)...
				}
			}
		}
	}
	return out;
}

bool DrawState::operator==(const DrawState& o) const {
	return prim == o.prim && tex0 == o.tex0 && tex1 == o.tex1 && clamp == o.clamp && test == o.test &&
	       alpha == o.alpha && frame == o.frame && zbuf == o.zbuf && xyoffset == o.xyoffset &&
	       scissor == o.scissor && texa == o.texa && fba == o.fba && pabe == o.pabe && colclamp == o.colclamp &&
	       dthe == o.dthe && fogcol == o.fogcol;
}

void DrawCollector::write(const GsW& w) {
	regs_[w.reg] = w.value;
	switch (w.reg) {
	case 0x00: nq_ = 0; break;
	case 0x01:
		rgba_ = uint32_t(w.value);
		qq_ = f32(uint32_t(w.value >> 32));
		break;
	case 0x02:
		s_ = f32(uint32_t(w.value));
		t_ = f32(uint32_t(w.value >> 32));
		break;
	case 0x04: case 0x05: case 0x0c: case 0x0d: {
		DrawVertex v;
		v.s = s_;
		v.t = t_;
		v.q = qq_;
		v.rgba = rgba_;
		v.x = uint32_t(w.value & 0xffffu);
		v.y = uint32_t((w.value >> 16) & 0xffffu);
		const bool f = w.reg == 0x04 || w.reg == 0x0c;
		v.z = f ? uint32_t((w.value >> 32) & 0xffffffu) : uint32_t(w.value >> 32);
		v.fog = f ? uint32_t(w.value >> 56) : 0u;
		kick(v, w.reg == 0x04 || w.reg == 0x05);
		break;
	}
	case 0x06: case 0x07:  // TEX0 restarts nothing but changes the state (CLUT loads in the GS)
	default: break;
	}
}

void DrawCollector::kick(const DrawVertex& v, bool draw) {
	const uint64_t prim = regs_[0x1a] & 1u ? regs_[0x00] : regs_[0x1b];  // PRMODECONT: PRIM or PRMODE
	const uint32_t type = uint32_t(regs_[0x00] & 7u);
	const uint32_t ctx = uint32_t((prim >> 9) & 1u);
	if (ctx != ctx_ || (type != 3 && type != 4 && type != 5)) return;
	++list_.kicks;
	list_.kicked.push_back(v);
	// The queue: strips keep the last two, fans the first and the last, lists restart.
	if (type == 3) {
		q_[nq_++] = v;
	} else if (type == 4) {
		if (nq_ == 3) {
			q_[0] = q_[1];
			q_[1] = q_[2];
			nq_ = 2;
		}
		q_[nq_++] = v;
	} else {
		if (nq_ == 3) {
			q_[1] = q_[2];
			nq_ = 2;
		}
		q_[nq_++] = v;
	}
	if (nq_ < 3) return;
	if (type == 3) nq_ = 0;
	if (!draw) return;
	DrawState s;
	const uint32_t c = ctx_;
	s.prim = (regs_[0x00] & 7u) | (prim & 0x7f8u);
	s.tex0 = regs_[0x06 + c];
	s.clamp = regs_[0x08 + c];
	s.tex1 = regs_[0x14 + c];
	s.xyoffset = regs_[0x18 + c];
	s.scissor = regs_[0x40 + c];
	s.alpha = regs_[0x42 + c];
	s.test = regs_[0x47 + c];
	s.fba = regs_[0x4a + c];
	s.frame = regs_[0x4c + c];
	s.zbuf = regs_[0x4e + c];
	s.texa = regs_[0x3b];
	s.pabe = regs_[0x49];
	s.colclamp = regs_[0x46];
	s.dthe = regs_[0x45];
	s.fogcol = regs_[0x3d];
	if (!have_state_ || !(s == cur_)) {
		cur_ = s;
		have_state_ = true;
		list_.states.push_back(s);
		list_.runs.push_back(DrawRun{uint32_t(list_.states.size() - 1), uint32_t(list_.verts.size()), 0});
	}
	const DrawVertex* tri = q_;
	list_.verts.insert(list_.verts.end(), tri, tri + 3);
	list_.runs.back().count += 3;
}

VertexDiff compare_vertices(const std::vector<DrawVertex>& a, const std::vector<DrawVertex>& b) {
	VertexDiff d;
	const size_t n = std::min(a.size(), b.size());
	for (size_t i = 0; i < n; ++i) {
		const DrawVertex &u = a[i], &v = b[i];
		++d.compared;
		const uint32_t dxy = std::max(uint32_t(std::abs(int32_t(u.x) - int32_t(v.x))), uint32_t(std::abs(int32_t(u.y) - int32_t(v.y))));
		const uint32_t dz = uint32_t(std::abs(int64_t(u.z) - int64_t(v.z)));
		uint32_t dc = 0;
		for (int k = 0; k < 4; ++k)
			dc = std::max(dc, uint32_t(std::abs(int32_t((u.rgba >> (8 * k)) & 0xffu) - int32_t((v.rgba >> (8 * k)) & 0xffu))));
		double rel = 0;
		const float us[3] = {u.s, u.t, u.q}, vs[3] = {v.s, v.t, v.q};
		for (int k = 0; k < 3; ++k) {
			const double den = std::max(1e-30, std::fabs(double(vs[k])));
			rel = std::max(rel, std::fabs(double(us[k]) - double(vs[k])) / den);
		}
		d.xy_exact += dxy == 0;
		d.xy_within_1 += dxy <= 1;
		d.z_exact += dz == 0;
		d.z_within_16 += dz <= 16;
		d.rgba_exact += dc == 0;
		d.rgba_within_2 += dc <= 2;
		d.stq_rel_1e5 += rel <= 1e-5;
		d.max_xy = std::max(d.max_xy, dxy);
		d.max_z = std::max(d.max_z, dz);
		d.max_rgba = std::max(d.max_rgba, dc);
		d.max_stq_rel = std::max(d.max_stq_rel, rel);
	}
	return d;
}

}  // namespace rt::native
