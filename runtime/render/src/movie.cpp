// SPDX-License-Identifier: GPL-3.0-or-later
//
// movie.cpp -- MovieFields (movie.h): TTT's movie field sprites and their progressive frames.
#include "movie.h"

namespace rt::render {

MovieFields::~MovieFields() {
	for (Half& h : halves_)
		if (h.tex) b_.release_texture(h.tex);
}

bool MovieFields::sprite(const Sprite& s) {
	if (!s.plain || !s.src || !s.target) return false;
	// Whole rows and whole columns across the target, texel centres (12.4: .5 is 8), one texel per
	// pixel across and two per pixel down.
	if (s.x0 != 0 || s.x1 != int32_t(s.target_w) * 16 || s.y1 <= s.y0 || ((s.y0 | s.y1) & 15) != 0) return false;
	if ((s.u0 & 15) != 8 || (s.v0 & 15) != 8 || s.u1 - s.u0 != s.x1 - s.x0 || s.v1 - s.v0 != 2 * (s.y1 - s.y0))
		return false;
	const int32_t row0 = s.y0 >> 4, rows = (s.y1 - s.y0) >> 4;
	if (rows < 16) return false;
	// The frame: 2 * rows texel rows from the even line (the field of odd lines starts one row
	// lower); the frame's top row is taken as even.
	const int32_t parity = (s.v0 >> 4) & 1;
	const int32_t ftop = (s.v0 >> 4) - parity, fleft = s.u0 >> 4;
	const uint32_t w = s.target_w, h = uint32_t(2 * rows);
	if (fleft < int32_t(s.rx) || ftop < int32_t(s.ry) || uint32_t(fleft) + w > s.rx + s.rw || uint32_t(ftop) + h > s.ry + s.rh)
		return false;
	++sprites_;
	Half* half = nullptr;
	for (Half& o : halves_) {
		if (o.target != s.target) continue;
		if (o.row0 == row0 && o.rows == rows) half = &o;
		else if (o.row0 < row0 + rows && row0 < o.row0 + o.rows) o.valid = false;
	}
	if (!half) {
		halves_.push_back(Half{});
		half = &halves_.back();
		half->target = s.target;
		half->row0 = row0;
		half->rows = rows;
	}
	if (!half->tex || half->w != w || half->h != h) {
		if (half->tex) b_.release_texture(half->tex);
		half->tex = b_.create_texture(w, h, TexFmt::R32U, false, nullptr, 0);
		half->w = w;
		half->h = h;
	}
	b_.copy_texture(half->tex, s.src, Rect{fleft - int32_t(s.rx), ftop - int32_t(s.ry), int32_t(w), int32_t(h)}, 0, 0);
	half->valid = true;
	return true;
}

void MovieFields::touch(int target, int32_t row0, int32_t row1) {
	for (Half& h : halves_)
		if (h.valid && h.target == target && h.row0 < row1 && row0 < h.row0 + h.rows) h.valid = false;
}

void MovieFields::forget(int target) {
	for (size_t i = halves_.size(); i-- > 0;)
		if (halves_[i].target == target) {
			if (halves_[i].tex) b_.release_texture(halves_[i].tex);
			halves_.erase(halves_.begin() + long(i));
		}
}

bool MovieFields::frame(int target, uint32_t row0, uint32_t h, int* tex, Rect* rect) const {
	for (const Half& o : halves_)
		if (o.valid && o.target == target && o.row0 == int32_t(row0) && o.rows == int32_t(h)) {
			*tex = o.tex;
			*rect = Rect{0, 0, int32_t(o.w), int32_t(o.h)};
			return true;
		}
	return false;
}

}  // namespace rt::render
