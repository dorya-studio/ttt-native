// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_native_metal (Apple only): draws a DrawList (chars.h) offscreen with Metal, the GS pixel
// pipeline in a hand-written shader: STQ texturing from decoded textures with the GS wrap modes
// and bilinear filter, the texture functions, alpha test, depth test, the ALPHA blend equation
// and FBMSK through programmable blending (the destination is read in the fragment shader), so
// every GS blend mode is exact without fixed-function blend states.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "rt_native/chars.h"

namespace rt::native {

struct MetalRenderOptions {
	uint32_t width = 640, height = 448;  // the target, in GS pixels
	uint32_t scale = 1;                  // internal resolution multiplier (upscaling)
};

struct MetalRenderResult {
	std::vector<uint32_t> rgba;  // width * scale by height * scale
	uint32_t width = 0, height = 0;
	double gpu_ms = 0, cpu_ms = 0;
	uint32_t draws = 0, pipelines = 0;
};

// `textures[i]` belongs to `list.states[i]` (empty when the state is untextured). Returns false
// with `error` set (no Metal device, shader compile errors).
bool render_metal(const DrawList& list, const std::vector<const DecodedTexture*>& textures,
                  const MetalRenderOptions& opt, MetalRenderResult* out, std::string* error);

}  // namespace rt::native
