// SPDX-License-Identifier: GPL-3.0-or-later
//
// The online lobby's drawing: the UI
// font (the SDF atlas of tools/ui_font_atlas.py: uifont.png and uifont.txt) and a canvas that
// turns boxes, gradients, arrows and text into rt_render's overlay triangles (UiVertex, drawn by
// Renderer::set_ui over the game's picture or alone). Layout is in a virtual 1920x1080 screen
// (the mockups' coordinates), fitted into the window and centred; text anchors follow Pillow's
// (left/middle/right x ascender/middle/baseline), so the mockups' numbers carry over.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "rt_render/ui_vertex.h"

namespace rt::boot::lobby {

// Colours: straight RGBA8 with red in the low byte (UiVertex's).
constexpr uint32_t rgba(uint32_t r, uint32_t g, uint32_t b, uint32_t a = 255) {
	return r | (g << 8) | (b << 16) | (a << 24);
}
uint32_t mix(uint32_t a, uint32_t b, float t);
uint32_t with_alpha(uint32_t c, uint32_t a);

// The mockups' palette (mock.py).
inline constexpr uint32_t kGoldTop = rgba(255, 236, 140), kGoldBot = rgba(238, 120, 24);
inline constexpr uint32_t kSilverTop = rgba(250, 250, 255), kSilverBot = rgba(150, 152, 170);
inline constexpr uint32_t kSilver = rgba(214, 216, 228), kDim = rgba(130, 134, 150), kWhite = rgba(255, 255, 255);
inline constexpr uint32_t kGreen = rgba(120, 220, 130), kRed = rgba(235, 96, 90), kAmber = rgba(250, 190, 70);
inline constexpr uint32_t kPanel = rgba(16, 18, 30, 215), kEdge = rgba(120, 112, 190, 200);

// UTF-8 to code points (an invalid byte becomes U+FFFD); the reverse; a string cut to at most
// `bytes` bytes at a character boundary; the last character removed.
std::vector<uint32_t> utf8_decode(const std::string& s);
void utf8_append(std::string* s, uint32_t cp);
std::string utf8_cut(const std::string& s, size_t bytes);
void utf8_pop(std::string* s);

struct Glyph {
	int plane = 0, x = 0, y = 0, w = 0, h = 0;  // atlas texels (w == 0: nothing drawn, a space)
	float xo = 0, yo = 0, adv = 0;              // texels at the em size, from the pen on the baseline
};

class UiFont {
public:
	// uifont.txt (the atlas's metrics); false with *err.
	bool load(const std::string& txt_path, std::string* err);
	bool loaded() const { return em_ > 0; }
	const Glyph* find(uint32_t cp) const {
		const auto it = g_.find(cp);
		return it == g_.end() ? nullptr : &it->second;
	}
	float em() const { return em_; }
	float spread() const { return spread_; }
	float ascent() const { return ascent_; }   // texels at the em size, above the baseline
	float descent() const { return descent_; } // below it
	int atlas_w() const { return aw_; }
	int atlas_h() const { return ah_; }

private:
	std::unordered_map<uint32_t, Glyph> g_;
	float em_ = 0, spread_ = 0, ascent_ = 0, descent_ = 0;
	int aw_ = 0, ah_ = 0;
};

// How text is drawn: size in virtual pixels (the em), a vertical gradient (top to bottom; equal
// for one colour), weight (0 the atlas's Medium, 1 Bold, 2 Black: emboldened), italic (the
// mockups' 0.18 shear), an outline (virtual pixels) and a soft shadow.
struct TextStyle {
	float size = 30;
	uint32_t top = kSilver, bot = kSilver;
	int weight = 0;
	bool italic = false;
	float outline = 0;
	uint32_t outline_col = rgba(20, 8, 0);
	static TextStyle plain(float size, uint32_t c, int weight = 0) {
		TextStyle t;
		t.size = size;
		t.top = t.bot = c;
		t.weight = weight;
		return t;
	}
	// The game's menu items: bold italic with a dark outline, gold (selected) or silver.
	static TextStyle menu(float size, bool gold, int weight = 2) {
		TextStyle t;
		t.size = size;
		t.top = gold ? kGoldTop : kSilverTop;
		t.bot = gold ? kGoldBot : kSilverBot;
		t.weight = weight;
		t.italic = true;
		t.outline = 4;
		return t;
	}
};

// Pillow's anchors: horizontal l/m/r, vertical a (the ascender line), m (between ascender and
// descender), s (the baseline).
enum class H { L, M, R };
enum class V { A, M, S };

class Canvas {
public:
	static constexpr float kW = 1920, kH = 1080;
	// A drawable of dw x dh pixels; the virtual screen is scaled to fit and centred.
	Canvas(const UiFont* font, float dw, float dh);
	rt::render::UiList& list() { return v_; }
	std::shared_ptr<const rt::render::UiList> take() { return std::make_shared<const rt::render::UiList>(std::move(v_)); }
	float scale() const { return s_; }

	// The whole drawable (not only the 16:9 area): a colour; the mockups' violet glow behind the
	// centre over black.
	void fill(uint32_t c);
	void background();
	// A box from (x0, y0) to (x1, y1): a vertical gradient (top, bot), rounded corners, a border.
	void box(float x0, float y0, float x1, float y1, uint32_t top, uint32_t bot, float radius = 0, float border = 0,
	         uint32_t border_col = 0);
	// mock.py's panel() and bar() (the lavender selection bar, with the game's orange arrows).
	void panel(float x0, float y0, float x1, float y1, float radius = 18);
	void bar(float x0, float y0, float x1, float y1, bool arrows = true);
	void line(float x0, float y, float x1, uint32_t c, float width = 2);
	void tri(float x0, float y0, float x1, float y1, float x2, float y2, uint32_t c);
	// mock.py's ping_bars(): four bars, as many lit as the round trip deserves (ms < 0: none).
	void ping_bars(float x, float y, double ms);
	// Text at (x, y) by the anchors; returns its width (virtual pixels).
	float text(float x, float y, const std::string& s, const TextStyle& st, H h = H::L, V v = V::A);
	float measure(const std::string& s, const TextStyle& st) const;
	// mock.py's title(), footer() and status_corner().
	void title(const std::string& main, const std::string& sub);
	void footer(const std::vector<std::pair<std::string, std::string>>& items);
	void status_corner(const std::vector<std::pair<std::string, uint32_t>>& lines);

private:
	void quad(float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1, const float p[4],
	          uint32_t ctop, uint32_t cbot, uint32_t c2, uint32_t mode, float skew_top = 0, float skew_bot = 0);
	float X(float x) const { return ox_ + x * s_; }
	float Y(float y) const { return oy_ + y * s_; }
	const UiFont* f_;
	float dw_, dh_, s_, ox_, oy_;
	rt::render::UiList v_;
};

}  // namespace rt::boot::lobby
