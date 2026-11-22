// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt-boot --gs-census FILE: a pass-through GsSink that tallies, per scene, the GS state every
// primitive is drawn with (path, context, PRIM bits, FRAME/ZBUF, TEST, ALPHA, TEX0 format and
// function, CLAMP, TEX1, TEXA, FBA, PABE, DTHE, COLCLAMP, SCANMSK, and whether the texture is read
// from a render target), the transfers (direction, formats, local-to-local copies) and the
// privileged display writes. A measurement for the GS/GIF removal; it reads decoded writes only, changes
// nothing downstream and is absent from the chain without the option. Register layouts: GS
// User's Manual [T], the same fields as PCSX2's GSRegs.h.
#pragma once

#include <cstdint>
#include <cstdio>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

#include "rt_gif/gif.h"

namespace rt::boot {

class GsCensus final : public rt::gif::GsSink {
public:
	explicit GsCensus(rt::gif::GsSink* next) : next_(next) {}

	// Set by the VBLANK loop: the VBLANK and the scene key (scene id, substate, movie flag).
	void set_vblank(uint64_t vb, uint32_t scene_key) {
		if (scene_key != scene_) dirty_ = true;
		scene_ = scene_key;
		vb_ = vb;
		dirty_ = true;
		auto& s = scenes_[scene_];
		sc_ = &s;
		if (s.vb_first == ~0ull) s.vb_first = vb;
		s.vb_last = vb;
		++s.vblanks;
		// Render targets drawn in the last two VBLANKs (feedback detection).
		targets_prev_ = std::move(targets_cur_);
		targets_cur_.clear();
	}

	void gs_write(const rt::gif::GsWrite& w) override {
		const uint64_t v = w.value;
		const uint8_t r = w.reg;
		++sc_->regs[r];
		switch (r) {
		case 0x00: prim_ = uint32_t(v & 0x7ffu); nv_ = 0; dirty_ = true; break;
		case 0x04: case 0x05: kick(w.path, true); break;
		case 0x0c: case 0x0d: kick(w.path, false); break;
		case 0x06: case 0x07: tex0_[r - 0x06] = v; dirty_ = true; if ((v >> 61) & 7u) ++sc_->clut_loads; break;
		case 0x08: case 0x09: clamp_[r - 0x08] = v; dirty_ = true; break;
		case 0x14: case 0x15: tex1_[r - 0x14] = v; dirty_ = true; break;
		case 0x16: case 0x17: {
			const uint64_t m = (0x3full << 20) | (~0ull << 37);
			tex0_[r - 0x16] = (tex0_[r - 0x16] & ~m) | (v & m);
			dirty_ = true;
			if ((v >> 61) & 7u) ++sc_->clut_loads;
			break;
		}
		case 0x1a: prmodecont_ = uint32_t(v & 1u); dirty_ = true; break;
		case 0x1b: prmode_ = uint32_t(v & 0x7f8u); dirty_ = true; break;
		case 0x22: scanmsk_ = uint32_t(v & 3u); dirty_ = true; break;
		case 0x3b: texa_ = v; dirty_ = true; break;
		case 0x40: case 0x41: scissor_[r - 0x40] = v; dirty_ = true; break;
		case 0x42: case 0x43: alpha_[r - 0x42] = v; dirty_ = true; break;
		case 0x45: dthe_ = uint32_t(v & 1u); dirty_ = true; break;
		case 0x46: colclamp_ = uint32_t(v & 1u); dirty_ = true; break;
		case 0x47: case 0x48: test_[r - 0x47] = v; dirty_ = true; break;
		case 0x49: pabe_ = uint32_t(v & 1u); dirty_ = true; break;
		case 0x4a: case 0x4b: fba_[r - 0x4a] = uint32_t(v & 1u); dirty_ = true; break;
		case 0x4c: case 0x4d: frame_[r - 0x4c] = v; dirty_ = true; break;
		case 0x4e: case 0x4f: zbuf_[r - 0x4e] = v; dirty_ = true; break;
		case 0x50: bitblt_ = v; break;
		case 0x52: trxreg_ = v; break;
		case 0x53: transfer(w.path, uint32_t(v & 3u)); break;
		default: break;
		}
		if (next_) next_->gs_write(w);
	}
	void gs_image(rt::gif::Path p, const rt::gif::Qword* d, size_t n) override {
		sc_->image_qwords[uint8_t(p) & 3u] += n;
		if (next_) next_->gs_image(p, d, n);
	}
	void gs_packet_end(rt::gif::Path p) override {
		++sc_->packets[uint8_t(p) & 3u];
		if (next_) next_->gs_packet_end(p);
	}
	void gs_priv_write(uint32_t offset, uint64_t value) override {
		const uint32_t o = offset & 0xfff0u;
		if (o <= 0x00e0u) {
			auto& m = sc_->priv;
			char k[64];
			std::snprintf(k, sizeof k, "%04x=%016llx", unsigned(o), (unsigned long long)value);
			auto it = m.find(k);
			if (it != m.end()) ++it->second;
			else if (m.size() < 256) m.emplace(k, 1);
		}
		if (next_) next_->gs_priv_write(offset, value);
	}

	bool write_tsv(const std::string& path) const {
		std::FILE* f = std::fopen(path.c_str(), "w");
		if (!f) return false;
		std::fprintf(f, "# rt-boot --gs-census: scene key = scene id | substate << 8 | 0x10000 while a movie plays (0x5f34c0 != 1)\n");
		for (const auto& [key, s] : scenes_) {
			std::fprintf(f, "scene\t0x%x\tvblanks\t%llu\tfirst\t%llu\tlast\t%llu\tclut_loads\t%llu\n", key,
			             (unsigned long long)s.vblanks, (unsigned long long)s.vb_first, (unsigned long long)s.vb_last,
			             (unsigned long long)s.clut_loads);
			std::fprintf(f, "textures\t0x%x\t%zu\n", key, s.textures.size());
			for (int p = 1; p <= 3; ++p)
				std::fprintf(f, "path\t0x%x\tP%d\tpackets\t%llu\timage_qwords\t%llu\n", key, p,
				             (unsigned long long)s.packets[p], (unsigned long long)s.image_qwords[p]);
			for (int r = 0; r < 256; ++r)
				if (s.regs[r]) std::fprintf(f, "reg\t0x%x\t0x%02x\t%llu\n", key, r, (unsigned long long)s.regs[r]);
			for (const auto& [k, c] : s.priv) std::fprintf(f, "priv\t0x%x\t%s\t%llu\n", key, k.c_str(), (unsigned long long)c);
			for (const auto& [k, c] : s.xfers) std::fprintf(f, "xfer\t0x%x\t%s\t%llu\n", key, k.c_str(), (unsigned long long)c);
			for (const auto& [k, d] : s.draws)
				std::fprintf(f, "draw\t0x%x\t%s\tprims\t%llu\tverts\t%llu\tfirst\t%llu\tlast\t%llu\n", key, k.c_str(),
				             (unsigned long long)d.prims, (unsigned long long)d.verts, (unsigned long long)d.first,
				             (unsigned long long)d.last);
		}
		std::fclose(f);
		return true;
	}
	size_t scenes() const { return scenes_.size(); }

private:
	struct Draw {
		uint64_t prims = 0, verts = 0, first = 0, last = 0;
	};
	struct Scene {
		uint64_t vblanks = 0, vb_first = ~0ull, vb_last = 0, clut_loads = 0;
		uint64_t regs[256] = {};
		uint64_t packets[4] = {}, image_qwords[4] = {};
		std::map<std::string, uint64_t> priv, xfers;
		std::map<std::string, Draw> draws;
		std::unordered_map<uint64_t, uint64_t> textures;  // distinct TEX0 (without TCC, TFX, CLD) drawn with
	};
	struct Range {
		uint32_t begin, end;  // blocks (256 bytes)
		bool z;
	};

	static uint32_t page_h(uint32_t psm) {
		// 32-bit formats: 64x32 pixel pages; 16-bit: 64x64; Z formats as their colour twins.
		const uint32_t p = psm & 0x0fu;
		return (p == 0x2u || p == 0xau) ? 64u : 32u;
	}
	void note_target(uint64_t fr, uint64_t sc, bool z, uint32_t fbw_override) {
		const uint32_t fbp = uint32_t(fr & 0x1ffu);
		const uint32_t fbw = z ? fbw_override : uint32_t((fr >> 16) & 0x3fu);
		const uint32_t psm = z ? uint32_t((fr >> 24) & 0xfu) : uint32_t((fr >> 24) & 0x3fu);
		const uint32_t y1 = uint32_t((sc >> 48) & 0x7ffu) + 1u;
		const uint32_t ph = page_h(psm);
		const uint32_t pages = (fbw ? fbw : 1u) * ((y1 + ph - 1) / ph);
		const Range rg{fbp * 32u, (fbp + pages) * 32u, z};
		for (auto& t : targets_cur_)
			if (t.begin == rg.begin && t.z == z) {
				if (rg.end > t.end) t.end = rg.end;
				return;
			}
		targets_cur_.push_back(rg);
	}
	const char* tex_class(uint32_t tbp, uint32_t psm) const {
		for (const auto* v : {&targets_cur_, &targets_prev_})
			for (const auto& t : *v)
				if (tbp >= t.begin && tbp < t.end) {
					if (t.z) return "z";
					return (psm == 0x1b || psm == 0x24 || psm == 0x2c) ? "fbhi" : "fb";
				}
		return "mem";
	}
	void signature(rt::gif::Path path) {
		const uint32_t attr = prmodecont_ ? prim_ : (prmode_ | (prim_ & 7u));
		const int c = (attr >> 9) & 1;
		const uint32_t type = prim_ & 7u;
		const bool tme = attr & 0x10u, fge = attr & 0x20u, abe = attr & 0x40u;
		const uint64_t fr = frame_[c], zb = zbuf_[c], te = test_[c], t0 = tex0_[c];
		note_target(fr, scissor_[c], false, 0);
		const bool zte = (te >> 16) & 1u;
		const bool zmsk = (zb >> 32) & 1u;
		if (zte && !zmsk) note_target(zb, scissor_[c], true, uint32_t((fr >> 16) & 0x3fu));
		char k[400];
		int n = std::snprintf(k, sizeof k,
		                      "P%u ctx%d prim%u iip%u fst%u aa%u | FBP 0x%x FBW %u PSM 0x%x FBMSK %08x | ZBP 0x%x ZPSM 0x%x ZMSK %u | "
		                      "ATE %u ATST %u AREF 0x%x AFAIL %u DATE %u DATM %u ZTE %u ZTST %u",
		                      unsigned(path), c, type, unsigned((attr >> 3) & 1u), unsigned((attr >> 8) & 1u),
		                      unsigned((attr >> 7) & 1u), unsigned(fr & 0x1ffu), unsigned((fr >> 16) & 0x3fu),
		                      unsigned((fr >> 24) & 0x3fu), unsigned(fr >> 32), unsigned(zb & 0x1ffu),
		                      unsigned((zb >> 24) & 0xfu), unsigned(zmsk), unsigned(te & 1u), unsigned((te >> 1) & 7u),
		                      unsigned((te >> 4) & 0xffu), unsigned((te >> 12) & 3u), unsigned((te >> 14) & 1u),
		                      unsigned((te >> 15) & 1u), unsigned(zte), unsigned((te >> 17) & 3u));
		if (abe) {
			const uint64_t a = alpha_[c];
			n += std::snprintf(k + n, sizeof k - n, " | ALPHA %u%u%u%u FIX 0x%x PABE %u", unsigned(a & 3u),
			                   unsigned((a >> 2) & 3u), unsigned((a >> 4) & 3u), unsigned((a >> 6) & 3u),
			                   unsigned((a >> 32) & 0xffu), pabe_);
		} else {
			n += std::snprintf(k + n, sizeof k - n, " | ALPHA off");
		}
		if (tme) {
			const uint32_t tbp = uint32_t(t0 & 0x3fffu), psm = uint32_t((t0 >> 20) & 0x3fu);
			const char* cls = tex_class(tbp, psm);
			++sc_->textures[t0 & ~((3ull << 34) | (7ull << 61))];
			const uint64_t cl = clamp_[c], t1 = tex1_[c];
			n += std::snprintf(k + n, sizeof k - n,
			                   " | TEX PSM 0x%x TCC %u TFX %u CPSM 0x%x CSM %u WMS %u WMT %u MMAG %u MMIN %u MXL %u LCM %u "
			                   "TEXA %u/%x/%x src %s",
			                   psm, unsigned((t0 >> 34) & 1u), unsigned((t0 >> 35) & 3u), unsigned((t0 >> 51) & 0xfu),
			                   unsigned((t0 >> 55) & 1u), unsigned(cl & 3u), unsigned((cl >> 2) & 3u),
			                   unsigned((t1 >> 5) & 1u), unsigned((t1 >> 6) & 7u), unsigned((t1 >> 2) & 7u),
			                   unsigned(t1 & 1u), unsigned((texa_ >> 15) & 1u), unsigned(texa_ & 0xffu),
			                   unsigned((texa_ >> 32) & 0xffu), cls);
			if (cls[0] != 'm') n += std::snprintf(k + n, sizeof k - n, " TBP 0x%x TBW %u", tbp, unsigned((t0 >> 14) & 0x3fu));
		} else {
			n += std::snprintf(k + n, sizeof k - n, " | TEX off");
		}
		std::snprintf(k + n, sizeof k - n, " | FGE %u FBA %u DTHE %u COLCLAMP %u SCANMSK %u", unsigned(fge), fba_[c],
		              dthe_, colclamp_, scanmsk_);
		auto& d = sc_->draws;
		auto it = d.find(k);
		if (it == d.end()) it = d.emplace(k, Draw{0, 0, vb_, vb_}).first;
		cur_ = &it->second;
		cur_path_ = path;
		dirty_ = false;
	}
	void kick(rt::gif::Path path, bool draw) {
		if (dirty_ || !cur_ || path != cur_path_) signature(path);
		Draw& d = *cur_;
		++d.verts;
		d.last = vb_;
		const uint32_t type = prim_ & 7u;
		static const uint8_t need[8] = {1, 2, 2, 3, 3, 3, 2, 0};
		++nv_;
		if (type == 7 || !draw) return;
		const bool list = type == 0 || type == 1 || type == 3 || type == 6;
		if (list ? (nv_ % need[type]) == 0 : nv_ >= need[type]) ++d.prims;
	}
	void transfer(rt::gif::Path path, uint32_t dir) {
		const uint64_t b = bitblt_;
		const uint32_t sbp = uint32_t(b & 0x3fffu), dbp = uint32_t((b >> 32) & 0x3fffu);
		const uint32_t spsm = uint32_t((b >> 24) & 0x3fu), dpsm = uint32_t((b >> 56) & 0x3fu);
		const uint32_t w = uint32_t(trxreg_ & 0xfffu), h = uint32_t((trxreg_ >> 32) & 0xfffu);
		char k[200];
		if (dir == 0) {
			std::snprintf(k, sizeof k, "P%u host->local DPSM 0x%x dst %s", unsigned(path), dpsm, tex_class(dbp, dpsm));
		} else if (dir == 1) {
			std::snprintf(k, sizeof k, "P%u local->host SBP 0x%x SPSM 0x%x %ux%u", unsigned(path), sbp, spsm, w, h);
		} else if (dir == 2) {
			std::snprintf(k, sizeof k, "P%u local->local SBP 0x%x SPSM 0x%x -> DBP 0x%x DPSM 0x%x %ux%u", unsigned(path), sbp,
			              spsm, dbp, dpsm, w, h);
		} else {
			std::snprintf(k, sizeof k, "P%u dir3", unsigned(path));
		}
		++sc_->xfers[k];
	}

	rt::gif::GsSink* next_;
	uint64_t vb_ = 0;
	uint32_t scene_ = 0;
	std::map<uint32_t, Scene> scenes_;
	Scene* sc_ = &scenes_[0];
	std::vector<Range> targets_cur_, targets_prev_;
	Draw* cur_ = nullptr;
	rt::gif::Path cur_path_ = rt::gif::Path::None;
	bool dirty_ = true;
	uint32_t prim_ = 0, prmode_ = 0, prmodecont_ = 1, nv_ = 0, scanmsk_ = 0, dthe_ = 0, colclamp_ = 0, pabe_ = 0;
	uint32_t fba_[2] = {};
	uint64_t tex0_[2] = {}, clamp_[2] = {}, tex1_[2] = {}, scissor_[2] = {}, alpha_[2] = {},
	         test_[2] = {}, frame_[2] = {}, zbuf_[2] = {};
	uint64_t texa_ = 0, bitblt_ = 0, trxreg_ = 0;
};

}  // namespace rt::boot
