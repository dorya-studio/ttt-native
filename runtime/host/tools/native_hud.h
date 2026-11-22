// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt-boot --native-hud: TTT's fight HUD drawn by the GS thread from sprite records instead of the GIF packets.
//
// Every 2D sprite of the game is one call of `sprite2d_emit` 0x3d1b38 (FUN_003d1b38 in the decompiled code): it
// appends a 5-qword REGLIST packet (PRIM, TEX0_2, RGBAQ, UV, XYZ2, UV, XYZ2) to 2D list A or B,
// which `gif_list_a_flush` 0x39c090 / list B's flush send to the GIF (PATH3) a frame later. The
// fight HUD's functions call it through the sprite wrappers and `text_draw` 0x3cad60:
//
//   element      function                          anchor (16:9 later)
//   lifebar      hud_lifebar 0x3c6470 (and its      a0: side 0 left, 1 right
//                name plate 0x3c5df8)
//   round_marks  0x3c5f68                          by the sprite's centre (< 320 left)
//   timer        0x3ca808                          centre
//   top_text     0x3bffe8 ("STAGE n", the clock,   a1: side
//                FREE PLAY / CREDIT)
//   announce     0x3700c0 (ROUND n, READY), 0x3702b0 (K.O., TIME UP), 0x370470 (DRAW),
//                0x3bf978 (banner), 0x3bfe10 (WINS)  centre
//   life_pct     0x3c6df8                          by the sprite's centre
//   hud_other    hud_draw 0x3c6fd8 (anything else in it)  by the sprite's centre
//
// Each of these functions is overridden by a wrapper that records the element (and side) and runs
// the translated function (Host::call_translated): the game runs unchanged. The override of
// sprite2d_emit runs the translated function too, then, inside an element, reads the packet it
// appended and rewrites it in place into a PACKED A+D packet of the same size: PRIM, TEX0_2 (the
// CLUT load happens as before), RGBAQ and one write to the marker register (the external-draw register, magic
// 0xa7, a sequence and a count: a sprite of equal PRIM, TEX0 and kind appended right after the
// previous one joins its draw, its own packet keeping only the state writes); the sprite (corners, UVs, colour, Z, element, anchor, whether it is a
// text_draw glyph) goes to the GS thread's queue (rt_gs_hw hud_push), which draws it at the
// marker (native_hud_metal.mm). Guest time and state: unchanged (the translated code runs; only
// the list's bytes, which the game does not read back, differ).
//
// Only with --gs metal (a GS thread with the HUD drawer); otherwise the packets stay as they are.
#pragma once

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "rt_host/host.h"
#if RT_BOOT_GS_HW
#include "rt_gs_hw/gs_hw.h"
#endif

namespace rt::gs {
class PinGsHw;
}

namespace rt::boot {

class ViewFlip;

class NativeHud {
public:
	explicit NativeHud(rt::host::Host& h) : h_(h) {}
	// The markers' sequence number: it reaches guest memory (the HUD's packet in EE RAM), so the
	// in-process machine snapshot (O3d) saves and restores it with the machine.
	uint32_t seq() const { return seq_; }
	void set_seq(uint32_t s) { seq_ = s; }
	~NativeHud();
	// Registers the overrides (needs a module with the slots of kAddrs); false when sprite2d_emit
	// has no slot.
	bool install();
	void set_gpu(rt::gs::PinGsHw* gs) { gpu_ = gs; }
	// --view-flip (O3c): while the view is turned, the sided elements trade sides: their sprites
	// are held until the outermost element returns, then the pictures (bars, frames, marks) are
	// mirrored about the centre and every run of glyphs is moved as a block (text reads as before).
	void set_view_flip(ViewFlip* f) { flip_ = f; }
	std::string report() const;
	// The VBLANK counter (for RT_NATIVE_HUD_DUMP=FILE@V: every sprite of that VBLANK, as text).
	std::atomic<uint64_t> vblank{0};

	static constexpr uint32_t kSpriteEmit = 0x003d1b38u;
	static constexpr uint32_t kTextDraw = 0x003cad60u;
	enum Element : uint16_t {
		kNone = 0,
		kLifebar,
		kRoundMarks,
		kTimer,
		kTopText,
		kAnnounce,
		kLifePct,
		kHudOther,
		kElements
	};
	static const char* element_name(uint16_t e);
	// The addresses that need override slots (rc-codegen --override), sprite2d_emit first.
	static std::vector<uint32_t> addrs();

private:
	int emit(RcEe* c, uint32_t depth);
	int wrap(RcEe* c, uint32_t depth, uint32_t pc, Element e, int side_arg);

	rt::host::Host& h_;
	rt::gs::PinGsHw* gpu_ = nullptr;
	struct Ctx {
		Element e = kNone;
		int side = -1;  // 0 left, 1 right, -1 by the sprite's position
		bool centre = false;
		bool sided_text = false;  // centre-anchored, but its texts beside the centre trade sides when turned
	};
	std::vector<Ctx> stack_;
	[[maybe_unused]] ViewFlip* flip_ = nullptr;
	[[maybe_unused]] bool flip_now_ = false;
#if RT_BOOT_GS_HW
	struct Held {
		rt::gs::HudSprite s;
		bool centre = false;  // a centre element: stays
		bool text = false;    // a glyph, or the name plate's picture: moved as a block, not mirrored
		bool sided_text = false;  // a glyph of a centre element's sided text (kSidedText): a run across the centre stays
	};
	std::vector<Held> pending_;
#endif
	void flush_flipped();
	int text_depth_ = 0;
	[[maybe_unused]] uint32_t seq_ = 0;  // (the RT_BOOT_GS_HW build)
	// The last marker written: a sprite of equal PRIM, TEX0 and glyph flag appended right after
	// it in the same list joins its draw (the marker's count grows, the new packet has no marker).
	struct Last {
		bool valid = false;
		uint32_t list = 0, end = 0, marker_at = 0, first = 0, count = 0;
		uint64_t prim = 0, tex0 = 0;
		uint8_t flags = 0;
	} last_;
	struct Stats {
		uint64_t emits = 0, native = 0, markers = 0, glyphs = 0, odd = 0, unwinds = 0, per_element[kElements] = {};
	} st_;
	std::FILE* dump_ = nullptr;
	uint64_t dump_at_ = 0;
};

}  // namespace rt::boot
