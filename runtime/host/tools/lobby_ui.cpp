// SPDX-License-Identifier: GPL-3.0-or-later
#include "lobby_ui.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <sstream>

namespace rt::boot::lobby {

uint32_t mix(uint32_t a, uint32_t b, float t) {
	t = std::clamp(t, 0.0f, 1.0f);
	uint32_t o = 0;
	for (int i = 0; i < 4; ++i) {
		const float x = float((a >> (8 * i)) & 255u), y = float((b >> (8 * i)) & 255u);
		o |= uint32_t(std::lround(x + (y - x) * t)) << (8 * i);
	}
	return o;
}
uint32_t with_alpha(uint32_t c, uint32_t a) { return (c & 0x00ffffffu) | (std::min(a, 255u) << 24); }

std::vector<uint32_t> utf8_decode(const std::string& s) {
	std::vector<uint32_t> out;
	for (size_t i = 0; i < s.size();) {
		const uint8_t c = uint8_t(s[i]);
		int n = c < 0x80 ? 0 : (c >> 5) == 6 ? 1 : (c >> 4) == 14 ? 2 : (c >> 3) == 30 ? 3 : -1;
		if (n < 0 || i + size_t(n) >= s.size()) {  // a stray continuation byte, or cut short
			out.push_back(0xfffd);
			++i;
			continue;
		}
		uint32_t cp = n == 0 ? c : n == 1 ? (c & 0x1fu) : n == 2 ? (c & 0x0fu) : (c & 0x07u);
		bool ok = true;
		for (int k = 1; k <= n; ++k) {
			const uint8_t d = uint8_t(s[i + size_t(k)]);
			if ((d >> 6) != 2) {
				ok = false;
				break;
			}
			cp = (cp << 6) | (d & 0x3fu);
		}
		if (!ok) {
			out.push_back(0xfffd);
			++i;
			continue;
		}
		out.push_back(cp);
		i += size_t(n) + 1;
	}
	return out;
}

void utf8_append(std::string* s, uint32_t cp) {
	if (cp < 0x80) {
		s->push_back(char(cp));
	} else if (cp < 0x800) {
		s->push_back(char(0xc0 | (cp >> 6)));
		s->push_back(char(0x80 | (cp & 0x3f)));
	} else if (cp < 0x10000) {
		s->push_back(char(0xe0 | (cp >> 12)));
		s->push_back(char(0x80 | ((cp >> 6) & 0x3f)));
		s->push_back(char(0x80 | (cp & 0x3f)));
	} else {
		s->push_back(char(0xf0 | (cp >> 18)));
		s->push_back(char(0x80 | ((cp >> 12) & 0x3f)));
		s->push_back(char(0x80 | ((cp >> 6) & 0x3f)));
		s->push_back(char(0x80 | (cp & 0x3f)));
	}
}

std::string utf8_cut(const std::string& s, size_t bytes) {
	if (s.size() <= bytes) return s;
	size_t n = bytes;
	while (n > 0 && (uint8_t(s[n]) >> 6) == 2) --n;  // s[n] is a continuation byte: cut before its lead
	return s.substr(0, n);
}

void utf8_pop(std::string* s) {
	if (s->empty()) return;
	size_t n = s->size() - 1;
	while (n > 0 && (uint8_t((*s)[n]) >> 6) == 2) --n;
	s->resize(n);
}

bool UiFont::load(const std::string& path, std::string* err) {
	std::ifstream in(path);
	if (!in) {
		if (err) *err = "cannot read " + path;
		return false;
	}
	std::string line;
	g_.clear();
	while (std::getline(in, line)) {
		if (line.empty() || line[0] == '#') continue;
		std::istringstream ls(line);
		std::string k;
		ls >> k;
		if (k == "atlas") {
			std::string key;
			ls >> aw_ >> ah_;
			while (ls >> key) {
				if (key == "em") ls >> em_;
				else if (key == "spread") ls >> spread_;
				else if (key == "ascent") ls >> ascent_;
				else if (key == "descent") ls >> descent_;
				else ls >> key;  // (a value we do not use)
			}
		} else if (k == "g") {
			uint32_t cp = 0;
			Glyph g;
			ls >> cp >> g.plane >> g.x >> g.y >> g.w >> g.h >> g.xo >> g.yo >> g.adv;
			if (ls) g_[cp] = g;
		}
	}
	if (em_ <= 0 || aw_ <= 0 || ah_ <= 0 || g_.empty()) {
		if (err) *err = path + ": not a uifont metrics file (tools/ui_font_atlas.py)";
		em_ = 0;
		return false;
	}
	return true;
}

Canvas::Canvas(const UiFont* font, float dw, float dh) : f_(font), dw_(dw), dh_(dh) {
	s_ = std::min(dw / kW, dh / kH);
	ox_ = (dw - kW * s_) * 0.5f;
	oy_ = (dh - kH * s_) * 0.5f;
	v_.reserve(4096);
}

void Canvas::quad(float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1, const float p[4],
                  uint32_t ctop, uint32_t cbot, uint32_t c2, uint32_t mode, float skew_top, float skew_bot) {
	rt::render::UiVertex a[4];
	const float xs[4] = {x0 + skew_top, x1 + skew_top, x0 + skew_bot, x1 + skew_bot};
	const float ys[4] = {y0, y0, y1, y1};
	const float us[4] = {u0, u1, u0, u1};
	const float vs[4] = {v0, v0, v1, v1};
	for (int i = 0; i < 4; ++i) {
		a[i].x = xs[i];
		a[i].y = ys[i];
		a[i].u = us[i];
		a[i].v = vs[i];
		for (int k = 0; k < 4; ++k) a[i].p[k] = p[k];
		a[i].rgba = i < 2 ? ctop : cbot;
		a[i].rgba2 = c2;
		a[i].mode = mode;
	}
	v_.push_back(a[0]);
	v_.push_back(a[1]);
	v_.push_back(a[2]);
	v_.push_back(a[1]);
	v_.push_back(a[3]);
	v_.push_back(a[2]);
}

void Canvas::fill(uint32_t c) {
	const float p[4] = {0, 0, 0, 0};
	quad(0, 0, dw_, dh_, 0, 0, 0, 0, p, c, c, 0, 3);
}

void Canvas::background() {
	fill(rgba(0, 0, 0));
	// mock.py: a dark violet glow (23, 15, 46 at the centre) in an ellipse 1.25 x 0.8 of 900 around
	// (W/2, 0.42 H), falling off to black: two rings approximate its (1 - r)^1.6.
	const float cx = X(kW / 2), cy = Y(kH * 0.42f), rx = 1125 * s_, ry = 720 * s_;
	const float p[4] = {0, 0, 0, 0};
	quad(cx - rx, cy - ry, cx + rx, cy + ry, -1, -1, 1, 1, p, rgba(14, 9, 28), rgba(14, 9, 28), rgba(0, 0, 0, 0), 2);
	quad(cx - rx * 0.55f, cy - ry * 0.55f, cx + rx * 0.55f, cy + ry * 0.55f, -1, -1, 1, 1, p, rgba(23, 15, 46, 150),
	     rgba(23, 15, 46, 150), rgba(23, 15, 46, 0), 2);
}

void Canvas::box(float x0, float y0, float x1, float y1, uint32_t top, uint32_t bot, float radius, float border,
                 uint32_t border_col) {
	const float sx0 = X(x0), sy0 = Y(y0), sx1 = X(x1), sy1 = Y(y1);
	const float hw = (sx1 - sx0) * 0.5f, hh = (sy1 - sy0) * 0.5f;
	if (hw <= 0 || hh <= 0) return;
	const float r = std::min({radius * s_, hw, hh}), e = 1.0f;
	const float p[4] = {hw, hh, r, border * s_};
	quad(sx0 - e, sy0 - e, sx1 + e, sy1 + e, -hw - e, -hh - e, hw + e, hh + e, p, top, bot, border_col, 0);
}

void Canvas::panel(float x0, float y0, float x1, float y1, float radius) {
	box(x0, y0, x1, y1, kPanel, kPanel, radius, 2, kEdge);
}

void Canvas::bar(float x0, float y0, float x1, float y1, bool arrows) {
	// mock.py: LAV_A + (LAV_B - LAV_A) * |t - 0.35| * 1.4 over the height, alpha 150.
	const uint32_t a = rgba(196, 190, 240, 150), b = rgba(104, 98, 170, 150);
	const float ym = y0 + (y1 - y0) * 0.35f;
	box(x0, y0, x1, ym, mix(a, b, 0.49f), a);
	box(x0, ym, x1, y1, a, mix(a, b, 0.91f));
	line(x0, y0 + 1, x1, rgba(240, 236, 255, 220), 2);
	line(x0, y1 - 1, x1, rgba(60, 54, 120, 220), 2);
	if (arrows) {
		const float cy = (y0 + y1) * 0.5f;
		for (int k = 0; k < 2; ++k) {
			const float ax = k ? x1 - 34 : x0 + 34, d = k ? 1.0f : -1.0f;
			tri(ax + 17 * d, cy, ax - 12 * d, cy - 17, ax - 12 * d, cy + 17, rgba(90, 30, 0));
			tri(ax + 14 * d, cy, ax - 10 * d, cy - 14, ax - 10 * d, cy + 14, rgba(250, 150, 30));
		}
	}
}

void Canvas::line(float x0, float y, float x1, uint32_t c, float width) {
	box(x0, y - width * 0.5f, x1, y + width * 0.5f, c, c);
}

void Canvas::tri(float x0, float y0, float x1, float y1, float x2, float y2, uint32_t c) {
	rt::render::UiVertex a;
	a.rgba = c;
	a.mode = 3;
	const float xs[3] = {x0, x1, x2}, ys[3] = {y0, y1, y2};
	for (int i = 0; i < 3; ++i) {
		a.x = X(xs[i]);
		a.y = Y(ys[i]);
		v_.push_back(a);
	}
}

void Canvas::ping_bars(float x, float y, double ms) {
	const int n = ms < 0 ? 0 : ms < 30 ? 4 : ms < 60 ? 3 : ms < 110 ? 2 : 1;
	const uint32_t col = n >= 3 ? kGreen : n == 2 ? kAmber : kRed;
	for (int i = 0; i < 4; ++i) {
		const float h = 10 + float(i) * 7;
		const uint32_t c = i < n ? col : rgba(60, 62, 80);
		box(x + float(i) * 11, y - h, x + float(i) * 11 + 8, y + 1, c, c);
	}
}

float Canvas::measure(const std::string& s, const TextStyle& st) const {
	if (!f_ || !f_->loaded()) return 0;
	const float k = st.size / f_->em();
	const float bold = st.weight == 2 ? 0.04f * st.size : st.weight == 1 ? 0.022f * st.size : 0.0f;
	float w = 0;
	for (uint32_t cp : utf8_decode(s)) {
		const Glyph* g = f_->find(cp);
		w += (g ? g->adv : f_->em() * 0.6f) * k + bold;
	}
	return w;
}

float Canvas::text(float x, float y, const std::string& s, const TextStyle& st, H h, V v) {
	if (!f_ || !f_->loaded() || s.empty()) return 0;
	const float k = st.size / f_->em();  // virtual pixels per atlas texel
	const float asc = f_->ascent() * k, desc = f_->descent() * k;
	const float base = v == V::A ? y + asc : v == V::M ? y + (asc - desc) * 0.5f : y;
	const float w = measure(s, st);
	float pen = h == H::L ? x : h == H::M ? x - w * 0.5f : x - w;
	const float bold = st.weight == 2 ? 0.04f * st.size : st.weight == 1 ? 0.022f * st.size : 0.0f;
	const float margin = f_->spread() * k;  // how far the field reaches outside the outline
	const float outline = std::min(st.outline, std::max(0.0f, margin - bold - 0.5f));
	const float skew = st.italic ? 0.18f : 0.0f;
	// The gradient from the ink's top to just under the baseline (mock.py's middle half of the box).
	const float gy0 = base - 0.85f * st.size, gy1 = base + 0.1f * st.size;
	const float aw = float(f_->atlas_w()), ah = float(f_->atlas_h());
	const float sk = k * s_;  // screen pixels per texel
	for (uint32_t cp : utf8_decode(s)) {
		const Glyph* g = f_->find(cp);
		if (!g) {
			// Outside the atlas (a name in another script): a box.
			const float bw = f_->em() * 0.6f * k;
			box(pen + bw * 0.12f, base - st.size * 0.72f, pen + bw * 0.88f, base, 0, 0, 0, std::max(1.5f, st.size / 18),
			    st.top);
			pen += bw + bold;
			continue;
		}
		if (g->w > 0) {
			const float gx0 = pen + g->xo * k, gy0q = base + g->yo * k;
			const float gx1 = gx0 + float(g->w) * k, gy1q = gy0q + float(g->h) * k;
			const float p[4] = {2.0f * f_->spread() * sk, bold * s_, outline * s_, 0};
			const uint32_t ct = mix(st.top, st.bot, (gy0q - gy0) / (gy1 - gy0));
			const uint32_t cb = mix(st.top, st.bot, (gy1q - gy0) / (gy1 - gy0));
			quad(X(gx0), Y(gy0q), X(gx1), Y(gy1q), float(g->x) / aw, float(g->y) / ah, float(g->x + g->w) / aw,
			     float(g->y + g->h) / ah, p, ct, cb, st.outline_col, 1u | (uint32_t(g->plane) << 8),
			     skew * (base - gy0q) * s_, skew * (base - gy1q) * s_);
		}
		pen += g->adv * k + bold;
	}
	return w;
}

void Canvas::title(const std::string& main, const std::string& sub) {
	text(110, 70, main, TextStyle::menu(76, true));
	text(118, 172, sub, TextStyle::plain(30, kDim));
	line(110, 222, kW - 110, rgba(110, 100, 190), 2);
}

void Canvas::footer(const std::vector<std::pair<std::string, std::string>>& items) {
	float x = 110;
	const TextStyle fk = TextStyle::plain(26, rgba(240, 236, 255), 1), fl = TextStyle::plain(28, kSilver);
	for (const auto& [key, label] : items) {
		const float w = measure(key, fk) + 26;
		box(x, kH - 92, x + w, kH - 52, rgba(44, 42, 70), rgba(44, 42, 70), 10, 1.5f, rgba(150, 140, 220));
		text(x + w / 2, kH - 72, key, fk, H::M, V::M);
		x += w + 12;
		x += text(x, kH - 72, label, fl, H::L, V::M) + 44;
	}
}

void Canvas::status_corner(const std::vector<std::pair<std::string, uint32_t>>& lines) {
	float y = 80;
	for (const auto& [s, c] : lines) {
		text(kW - 110, y, s, TextStyle::plain(26, c), H::R, V::A);
		y += 38;
	}
}

}  // namespace rt::boot::lobby
