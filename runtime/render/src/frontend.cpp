// SPDX-License-Identifier: GPL-3.0-or-later
//
// frontend.cpp -- the packet front end (include/rt_render/frontend.h). The parsing follows
// rt_gif's GifUnit::step_body and emit (runtime/gif/src/gif.cpp) with decoding on; test
// rt_render.frontend_matches_rt_gif feeds both the same packets.
#include "rt_render/frontend.h"

#include <algorithm>

namespace rt::render {

namespace {
using rt::gif::GifTag;
using rt::gif::Path;
namespace reg = rt::gif::reg;
namespace desc = rt::gif::desc;
constexpr uint64_t kTex2Mask = 0xFFFFFFE003F00000ull;
Path path_of(int index) { return index == 1 ? Path::P2 : index == 2 ? Path::P3 : Path::P1; }
}  // namespace

void PacketFrontEnd::reset() {
	for (PathState& s : paths_) s = PathState{};
	q_latch_ = 0x3f800000u;
	tex0_[0] = tex0_[1] = 0;
	cbp_[0] = cbp_[1] = 0;
}

void PacketFrontEnd::emit(Path p, uint8_t r, uint64_t v, uint32_t flags) {
	// The TEX0/TEX2 CLUT side effect, as rt_gif's GifUnit::emit [V GS/GSClut.cpp:147-185;
	// GSState.cpp:3268-3280].
	if (r == reg::kTex0_1 || r == reg::kTex0_2 || r == reg::kTex2_1 || r == reg::kTex2_2) {
		const int ctx = (r == reg::kTex0_2 || r == reg::kTex2_2) ? 1 : 0;
		uint64_t tex0 = v;
		if (r == reg::kTex2_1 || r == reg::kTex2_2) tex0 = (tex0_[ctx] & ~kTex2Mask) | (v & kTex2Mask);
		tex0_[ctx] = tex0;
		const uint32_t psm = uint32_t((tex0 >> 20) & 0x3f), cbp = uint32_t((tex0 >> 37) & 0x3fff),
		               cld = uint32_t((tex0 >> 61) & 7);
		bool load = false;
		if ((psm & 7) >= 3) {
			switch (cld) {
			case 1: load = true; break;
			case 2: load = true; cbp_[0] = cbp; break;
			case 3: load = true; cbp_[1] = cbp; break;
			case 4: load = cbp_[0] != cbp; cbp_[0] = cbp; break;
			case 5: load = cbp_[1] != cbp; cbp_[1] = cbp; break;
			default: break;
			}
		}
		if (load) flags |= rt::gif::kClutLoad;
	}
	out_.gs_write(rt::gif::GsWrite{r, v, p, flags});
}

void PacketFrontEnd::push(int index, const rt::gif::Qword* d, size_t avail) {
	PathState& s = paths_[std::clamp(index, 0, 3)];
	const Path p = path_of(index);
	size_t i = 0;
	while (i < avail) {
		if (s.st == St::Idle) {
			s.tag = GifTag::parse(d[i++]);
			s.loop_left = s.tag.nloop;
			s.reg_idx = 0;
			if (s.tag.nloop == 0) {
				if (s.tag.eop) {
					++packets_;
					out_.gs_packet_end(p);
				}
				continue;
			}
			q_latch_ = 0x3f800000u;  // Q = 1.0 at every tag with data [V GSState.cpp:5118]
			if (s.tag.pre && s.tag.flg == GifTag::kPacked) emit(p, reg::kPrim, s.tag.prim, rt::gif::kFromPre);
			switch (s.tag.flg) {
			case GifTag::kPacked: {
				s.st = St::Packed;
				bool v = fast_ != nullptr;
				for (uint32_t k = 0; v && k < s.tag.nreg; ++k) {
					const uint8_t dsc = s.tag.reg(k);
					v = dsc == 0x01 || dsc == 0x02 || dsc == 0x03 || dsc == 0x04 || dsc == 0x05 || dsc == 0x0a || dsc == 0x0c ||
					    dsc == 0x0d || dsc == desc::kNop;
				}
				s.vertex_only = v;
				break;
			}
			case GifTag::kReglist:
				s.st = St::Reglist;
				s.values_left = uint64_t(s.tag.nloop) * s.tag.nreg;
				break;
			default: s.st = St::Image; break;
			}
			continue;
		}
		bool finished = false;
		if (s.st == St::Packed && s.vertex_only && s.reg_idx == 0 && avail - i >= s.tag.nreg) {
			// R7b: whole loops to the sink at once.
			const uint32_t loops = uint32_t(std::min<size_t>(s.loop_left, (avail - i) / s.tag.nreg));
			fast_->gs_packed_vertices(s.tag, d + i, loops, q_latch_);
			i += size_t(loops) * s.tag.nreg;
			s.loop_left -= loops;
			finished = s.loop_left == 0;
		} else if (s.st == St::Packed) {
			const rt::gif::Qword q = d[i++];
			const uint8_t dsc = s.tag.reg(s.reg_idx);
			if (dsc == desc::kAd) {
				emit(p, uint8_t(q.hi & 0xff), q.lo, rt::gif::kFromAd);
			} else if (dsc != desc::kNop) {
				uint8_t r;
				uint64_t v;
				if (rt::gif::expand_packed(dsc, q, q_latch_, r, v)) emit(p, r, v, rt::gif::kFromPacked);
			}
			if (++s.reg_idx >= s.tag.nreg) {
				s.reg_idx = 0;
				--s.loop_left;
			}
			finished = s.loop_left == 0;
		} else if (s.st == St::Reglist) {
			const rt::gif::Qword q = d[i++];
			for (int half = 0; half < 2 && s.values_left > 0; ++half) {
				const uint8_t dsc = s.tag.reg(s.reg_idx);
				const uint64_t v = half ? q.hi : q.lo;
				if (dsc != desc::kAd && dsc != desc::kNop && dsc != desc::kInvalid) emit(p, dsc, v, rt::gif::kFromReglist);
				--s.values_left;
				if (++s.reg_idx >= s.tag.nreg) s.reg_idx = 0;
			}
			finished = s.values_left == 0;
		} else {
			const size_t n = std::min<size_t>(s.loop_left, avail - i);
			out_.gs_image(p, d + i, n);
			i += n;
			s.loop_left -= uint32_t(n);
			finished = s.loop_left == 0;
		}
		if (finished) {
			s.st = St::Idle;
			if (s.tag.eop) {
				++packets_;
				out_.gs_packet_end(p);
			}
		}
	}
}

}  // namespace rt::render
