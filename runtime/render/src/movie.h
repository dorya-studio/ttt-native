// SPDX-License-Identifier: GPL-3.0-or-later
//
// movie.h -- R3: TTT's movies
// shown progressive, one picture per movie frame, scaled once.
//
// What the game does [V capture of a replay, VBLANK 300/301]: movie_frame_upload 0x3a0000
// uploads the whole decoded frame (640x448, CT32, 1120 macroblocks of 16x16) to TBP 0x2300 every
// other VBLANK, then draws one DECAL sprite per VBLANK that takes every other texel row (UV step 2
// vertically) into one half of FB0: the even lines (V from 0.5) into rows 0-223, the odd lines (V
// from 1.5) into rows 224-447 (FBP 0x46). The display (PMODE 0x66, SMODE2 FFMD) reads the other
// half by field. Line-doubling those halves bobs the picture by a line every VBLANK (the jitter
// of --render native in R1); the reference emulator's deinterlacer at fractional scales shimmers.
//
// MovieFields recognises such a field sprite, keeps a copy of the progressive frame it was taken
// from (the CT32 texture, already decoded once by the texture cache) for the half it filled, and
// tells the presenter to show that copy whenever the display reads that half: both fields of one
// movie frame show the same progressive picture. Any other draw into the half, an upload over it
// or the target's end drops the record (the presenter then shows the field as before).
#pragma once

#include <cstdint>
#include <vector>

#include "backend.h"

namespace rt::render {

class MovieFields {
public:
	explicit MovieFields(Backend& b) : b_(b) {}
	~MovieFields();
	MovieFields(const MovieFields&) = delete;
	MovieFields& operator=(const MovieFields&) = delete;

	// A sprite as draw_prim sees it: window coordinates and UV in 12.4 (the target's row offset
	// added to y), the target (texture id and width in GS pixels), the texture (a raw CT32 texture
	// from the shadow memory: id, and the decoded rectangle's origin and size in texels).
	struct Sprite {
		int target = 0;
		uint32_t target_w = 0;
		int32_t x0 = 0, y0 = 0, x1 = 0, y1 = 0;
		int32_t u0 = 0, v0 = 0, u1 = 0, v1 = 0;
		int src = 0;
		uint32_t rx = 0, ry = 0, rw = 0, rh = 0;
		bool plain = false;  // TME, DECAL, CT32 from memory, no blend, fog, alpha or depth test
	};
	// True when `s` is a movie field sprite (recorded; the caller still draws it).
	bool sprite(const Sprite& s);
	// Another draw into rows [row0, row1) of `target` (GS pixels): records over them end.
	void touch(int target, int32_t row0, int32_t row1);
	// The target is gone or re-made: its records end.
	void forget(int target);
	// The progressive frame for a field shown from rows [row0, row0 + h) of `target`.
	bool frame(int target, uint32_t row0, uint32_t h, int* tex, Rect* rect) const;

	uint64_t sprites() const { return sprites_; }

private:
	struct Half {
		int target = 0;
		int32_t row0 = 0, rows = 0;  // the field's rows in the target (GS pixels)
		int tex = 0;                 // the frame's copy (R32U, CT32 texels)
		uint32_t w = 0, h = 0;
		bool valid = false;
	};
	Backend& b_;
	std::vector<Half> halves_;
	uint64_t sprites_ = 0;
};

}  // namespace rt::render
