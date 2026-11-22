// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt-boot --native-hud: native_hud.h. The packet layout follows the decompiled sprite2d_emit
// (FUN_003d1b38) and the 2D list cursors of 0x39bc20/0x39bc80
// (TTT SCPS-560.02).
#include "native_hud.h"
#include "view_flip.h"

#include <algorithm>
#include <cstdlib>

#include <cstring>

#if RT_BOOT_GS_HW
#include "rt_gs_hw/gs_hw.h"
#include "rt_native/chars_gpu.h"
#endif

namespace rt::boot {

namespace {

// The 2D lists' write cursors (0x8b9b10 + 0x40 list A, + 0x48 list B: FUN_0039bc20/0039bc80).
constexpr uint32_t kCursorA = 0x008b9b50u, kCursorB = 0x008b9b58u;
// sprite2d_emit's GIF tag (REGLIST, NREG 7, NLOOP 1, EOP) and register list.
constexpr uint64_t kTag = 0x7400000000008001ull, kRegs = 0x5353170ull;

uint64_t rd64(const uint8_t* p) {
	uint64_t v;
	std::memcpy(&v, p, 8);
	return v;
}
[[maybe_unused]] void wr64(uint8_t* p, uint64_t v) { std::memcpy(p, &v, 8); }

struct Wrapped {
	uint32_t pc;
	NativeHud::Element e;
	// The argument register (4 a0, 5 a1) holding the side; -1 by position; -2 centre; kSidedText
	// centre-anchored, but its texts beside the centre are one side's (turned view: they trade sides,
	// a text across the centre and the pictures stay).
	int side_arg;
};
constexpr int kSidedText = -3;
// The HUD's element functions (native_hud.h). Sided texts of the announcements: 0x370470
// writes WINNERS / LOSERS over each side's bar (x 0xe4 - width and 0x19c) beside the centred
// YOU WIN; 0x3bf978 one text per side (x 0x1e, 0x21c); 0x3bfe10 the VS win streak "WINS n" at the
// streak holder's side (0x51b5b8.. tables by 0x5f24be).
const Wrapped kWrapped[] = {
	{0x003c6470u, NativeHud::kLifebar, 4},    {0x003c5f68u, NativeHud::kRoundMarks, -1},
	{0x003ca808u, NativeHud::kTimer, -2},     {0x003bffe8u, NativeHud::kTopText, 5},
	{0x003700c0u, NativeHud::kAnnounce, -2},  {0x003702b0u, NativeHud::kAnnounce, -2},
	{0x00370470u, NativeHud::kAnnounce, kSidedText},  {0x003bf978u, NativeHud::kAnnounce, kSidedText},
	{0x003bfe10u, NativeHud::kAnnounce, kSidedText},  {0x003c6df8u, NativeHud::kLifePct, -1},
	{0x003c6fd8u, NativeHud::kHudOther, -1},
};

}  // namespace

const char* NativeHud::element_name(uint16_t e) {
	static const char* const n[] = {"none", "lifebar", "round_marks", "timer", "top_text", "announce", "life_pct", "hud_other"};
	return e < kElements ? n[e] : "?";
}

std::vector<uint32_t> NativeHud::addrs() {
	std::vector<uint32_t> v{kSpriteEmit, kTextDraw};
	for (const Wrapped& w : kWrapped) v.push_back(w.pc);
	return v;
}

NativeHud::~NativeHud() {
	if (dump_) std::fclose(dump_);
}

bool NativeHud::install() {
	if (const char* d = std::getenv("RT_NATIVE_HUD_DUMP")) {
		std::string s = d;
		const size_t at = s.rfind('@');
		if (at != std::string::npos) {
			dump_at_ = std::strtoull(s.c_str() + at + 1, nullptr, 0);
			dump_ = std::fopen(s.substr(0, at).c_str(), "w");
		}
	}
	if (!h_.set_override(kSpriteEmit, [this](RcEe* c, uint32_t depth) { return emit(c, depth); })) return false;
	h_.set_override(kTextDraw, [this](RcEe* c, uint32_t depth) {
		++text_depth_;
		const bool ok = h_.call_translated(c, kTextDraw, depth);
		--text_depth_;
		if (!ok) ++st_.unwinds;
		return 0;
	});
	for (const Wrapped& w : kWrapped)
		h_.set_override(w.pc, [this, w](RcEe* c, uint32_t depth) { return wrap(c, depth, w.pc, w.e, w.side_arg); });
	return true;
}

void NativeHud::flush_flipped() {
#if RT_BOOT_GS_HW
	// X 0x6c00 is pixel 0, 0x9400 pixel 640: mirrored, x becomes 0x10000 - x.
	constexpr int32_t kMirror = 0x10000;
	for (size_t i = 0; i < pending_.size();) {
		rt::gs::HudSprite& s = pending_[i].s;
		if (pending_[i].centre) {  // a centre element: as it is
			++i;
			continue;
		}
		if (pending_[i].text) {
			// A run of glyphs on one line of one element (or the name picture): moved as a block. A
			// glyph more than kGap away from the run starts another run (0x3bf978 writes one text per
			// side on the same line: each moves to the other side on its own).
			constexpr int32_t kGap = 16 * 96;  // YOU and WIN! of 0x370470: 39 pixels apart; its WINNERS and LOSERS 178
			size_t j = i + 1;
			int32_t bx0 = std::min(s.x0, s.x1), bx1 = std::max(s.x0, s.x1);
			while (j < pending_.size() && !pending_[j].centre && pending_[j].text && pending_[j].s.element == s.element &&
			       std::abs(pending_[j].s.y0 - s.y0) < 16 * 12 &&
			       std::min(pending_[j].s.x0, pending_[j].s.x1) < bx1 + kGap &&
			       std::max(pending_[j].s.x0, pending_[j].s.x1) > bx0 - kGap) {
				bx0 = std::min(bx0, std::min(pending_[j].s.x0, pending_[j].s.x1));
				bx1 = std::max(bx1, std::max(pending_[j].s.x0, pending_[j].s.x1));
				++j;
			}
			// A sided element's text across the centre (YOU WIN of 0x370470) is centred: it stays.
			const bool across = pending_[i].sided_text && bx0 < kMirror / 2 && bx1 > kMirror / 2;
			const int32_t dx = across ? 0 : (kMirror - bx1) - bx0;
			for (size_t k = i; k < j; ++k) {
				pending_[k].s.x0 += dx;
				pending_[k].s.x1 += dx;
			}
			i = j;
			continue;
		}
		// A picture (bars, frames, marks): mirrored, its corners trading places (the game draws
		// both sides' frames from the same images, their ends mirror each other).
		const int32_t x0 = s.x0, x1 = s.x1, u0 = s.u0, u1 = s.u1;
		s.x0 = kMirror - x1;
		s.u0 = u1;
		s.x1 = kMirror - x0;
		s.u1 = u0;
		++i;
	}
	for (auto& p : pending_) {
		rt::gs::HudSprite& s = p.s;
		if (!p.centre && s.anchor == rt::gs::kHudAnchorLeft) s.anchor = rt::gs::kHudAnchorRight;
		else if (!p.centre && s.anchor == rt::gs::kHudAnchorRight) s.anchor = rt::gs::kHudAnchorLeft;
		if (!gpu_->hud_push(s)) ++st_.odd;
	}
	pending_.clear();
#endif
}

int NativeHud::wrap(RcEe* c, uint32_t depth, uint32_t pc, Element e, int side_arg) {
	Ctx x;
	x.e = e;
	if (side_arg >= 0) x.side = int(c->gpr[side_arg].lo & 1u);
	x.centre = side_arg == -2;
	x.sided_text = side_arg == kSidedText;
	if (stack_.empty()) flip_now_ = flip_ && flip_->hud_turned();
	stack_.push_back(x);
	const bool ok = h_.call_translated(c, pc, depth);
	stack_.pop_back();
#if RT_BOOT_GS_HW
	if (stack_.empty() && !pending_.empty()) flush_flipped();
#endif
	if (!ok) ++st_.unwinds;
	return 0;
}

int NativeHud::emit(RcEe* c, uint32_t depth) {
	++st_.emits;
	const bool active = !stack_.empty() && gpu_ != nullptr;
	uint32_t ram_size = 0;
	uint8_t* ram = rt_mem_region(h_.mem(), RT_MEM_RAM, &ram_size);
	const uint32_t list = uint32_t(c->gpr[4].lo);
	const uint32_t cur_addr = list == 0 ? kCursorA : kCursorB;
	const uint32_t before = ram ? uint32_t(rd64(ram + cur_addr)) & 0x1ffffffu : 0;
	if (!h_.call_translated(c, kSpriteEmit, depth)) {
		++st_.unwinds;
		return 0;
	}
	if (!active || !ram) return 0;
	const uint32_t after = uint32_t(rd64(ram + cur_addr)) & 0x1ffffffu;
	if (after != before + 0x50u || before + 0x50u > ram_size) {
		++st_.odd;
		return 0;
	}
	uint8_t* p = ram + before;
	if (rd64(p) != kTag || rd64(p + 8) != kRegs) {
		++st_.odd;
		return 0;
	}
	const uint64_t prim = rd64(p + 16), tex0 = rd64(p + 24), rgbaq = rd64(p + 32), uv0 = rd64(p + 40), xyz0 = rd64(p + 48),
	               uv1 = rd64(p + 56), xyz1 = rd64(p + 64);
#if RT_BOOT_GS_HW
	const Ctx& x = stack_.back();
	rt::gs::HudSprite s;
	s.seq = ++seq_;
	if (s.seq == 0) s.seq = ++seq_;
	s.x0 = int32_t(xyz0 & 0xffff);
	s.y0 = int32_t((xyz0 >> 16) & 0xffff);
	s.x1 = int32_t(xyz1 & 0xffff);
	s.y1 = int32_t((xyz1 >> 16) & 0xffff);
	s.u0 = int32_t(uv0 & 0x3fff);
	s.v0 = int32_t((uv0 >> 16) & 0x3fff);
	s.u1 = int32_t(uv1 & 0x3fff);
	s.v1 = int32_t((uv1 >> 16) & 0x3fff);
	s.z = uint32_t(xyz0 >> 32);
	s.rgba = uint32_t(rgbaq);
	s.element = x.e;
	if (x.centre || x.sided_text) {
		s.anchor = rt::gs::kHudAnchorCentre;
	} else if (x.side >= 0) {
		s.anchor = x.side ? rt::gs::kHudAnchorRight : rt::gs::kHudAnchorLeft;
	} else {
		// By the sprite's centre: X 0x8000 is pixel 320.
		s.anchor = (s.x0 + s.x1) / 2 < 0x8000 ? rt::gs::kHudAnchorLeft : rt::gs::kHudAnchorRight;
	}
	s.flags = text_depth_ > 0 ? rt::gs::kHudGlyph : 0;
	if (flip_now_) {
		// The name plate: the name as a picture (a strip of at most 16 lines and at least 100 pixels:
		// texture rows 185/200), and its backing (rows from 320, 34 lines): moved, not mirrored.
		const int32_t w = std::abs(s.x1 - s.x0), hgt = std::abs(s.y1 - s.y0);
		const bool name = x.e == kLifebar && ((hgt <= 16 * 16 && w >= 16 * 100) || ((s.v0 >> 4) >= 300 && hgt >= 16 * 24));
		const bool glyph = (s.flags & rt::gs::kHudGlyph) != 0;
		pending_.push_back(Held{s, x.centre || (x.sided_text && !glyph), glyph || name, x.sided_text && glyph});
	} else if (!gpu_->hud_push(s)) {
		return 0;
	}
	++st_.native;
	const bool join = last_.valid && last_.list == list && last_.end == before && last_.prim == prim &&
	                  last_.tex0 == tex0 && last_.flags == s.flags && last_.first + last_.count == s.seq &&
	                  last_.count < 256;
	st_.glyphs += text_depth_ > 0;
	++st_.per_element[x.e];
	if (dump_ && vblank.load() == dump_at_) {
		static const char* const an[] = {"none", "left", "right", "centre"};
		std::fprintf(dump_,
		             "%llu %s anchor %s glyph %d x %.1f..%.1f y %.1f..%.1f uv %d,%d..%d,%d tex0 %016llx rgba %08x z %u\n",
		             (unsigned long long)vblank.load(), element_name(x.e), an[s.anchor & 3], s.flags & 1,
		             (s.x0 - 0x6c00) / 16.0, (s.x1 - 0x6c00) / 16.0, (s.y0 - 0x7200) / 16.0, (s.y1 - 0x7200) / 16.0,
		             s.u0 >> 4, s.v0 >> 4, s.u1 >> 4, s.v1 >> 4, (unsigned long long)tex0, s.rgba, s.z);
	}
	// The packet in place: PACKED A+D, NLOOP 4, EOP: PRIM, TEX0_2, RGBAQ, the marker (or, joining
	// the previous draw, a NOP write; that draw's marker counts one sprite more).
	wr64(p, 4ull | (1ull << 15) | (1ull << 60));
	wr64(p + 8, 0xeull);
	wr64(p + 16, prim);
	wr64(p + 24, 0x00);
	wr64(p + 32, tex0);
	wr64(p + 40, 0x07);
	wr64(p + 48, rgbaq);
	wr64(p + 56, 0x01);
	if (join) {
		++last_.count;
		wr64(ram + last_.marker_at, rt::gs::hud_marker_value(last_.first, last_.count));
		wr64(p + 64, 0);
		wr64(p + 72, 0x7f);  // NOP
	} else {
		++st_.markers;
		wr64(p + 64, rt::gs::hud_marker_value(s.seq));
		wr64(p + 72, rt::native::kMarkerReg);
		last_.valid = true;
		last_.list = list;
		last_.marker_at = before + 64;
		last_.first = s.seq;
		last_.count = 1;
		last_.prim = prim;
		last_.tex0 = tex0;
		last_.flags = s.flags;
	}
	last_.end = before + 0x50u;
#else
	(void)prim;
	(void)tex0;
	(void)rgbaq;
	(void)uv0;
	(void)xyz0;
	(void)uv1;
	(void)xyz1;
#endif
	return 0;
}

std::string NativeHud::report() const {
	char b[600];
	int n = std::snprintf(b, sizeof b,
	                      "native_hud bound %d emits %llu native %llu markers %llu glyphs %llu odd %llu unwinds %llu",
	                      h_.override_bound(kSpriteEmit) ? 1 : 0, (unsigned long long)st_.emits,
	                      (unsigned long long)st_.native, (unsigned long long)st_.markers,
	                      (unsigned long long)st_.glyphs, (unsigned long long)st_.odd, (unsigned long long)st_.unwinds);
	for (uint16_t e = 1; e < kElements && n > 0 && size_t(n) < sizeof b; ++e)
		n += std::snprintf(b + n, sizeof b - size_t(n), " %s %llu", element_name(e), (unsigned long long)st_.per_element[e]);
	return std::string(b) + "\n";
}

}  // namespace rt::boot
