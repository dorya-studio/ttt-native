// SPDX-License-Identifier: GPL-3.0-or-later
//
// The overlay's vertex (O3 phase B), apart from render.h so that the lobby's drawing code
// (runtime/host/tools/lobby_ui.h) and its tests need nothing else of rt_render.
#pragma once

#include <cstdint>
#include <vector>

namespace rt::render {

// O3 phase B: the online lobby's overlay (runtime/host/tools/lobby_ui.h builds it). Triangles in
// drawable pixels, drawn over the presented picture (or alone on black) with premultiplied alpha
// blending, by one shader with four modes (`mode` & 0xff):
//   0 a box: (u, v) the pixel's offset from the box's centre; p = half width, half height, corner
//     radius, border width; rgba the fill, rgba2 the border (any alpha);
//   1 a glyph of the UI font's SDF atlas (Renderer::set_ui_font): (u, v) in the atlas (0..1), the
//     atlas channel in mode >> 8; p.x = pixels per unit of the field (0..1), p.y = emboldening in
//     pixels, p.z = outline width in pixels (rgba2), p.w = softness in pixels (shadows);
//   2 a radial gradient: (u, v) from -1 to 1, rgba at the centre, rgba2 at the rim (smoothstep);
//   3 a flat triangle in rgba.
// Colours are straight RGBA8, red in the low byte, interpolated across the triangle.
struct UiVertex {
	float x = 0, y = 0, u = 0, v = 0;
	float p[4] = {0, 0, 0, 0};
	uint32_t rgba = 0, rgba2 = 0, mode = 0, pad = 0;
};
using UiList = std::vector<UiVertex>;

}  // namespace rt::render
