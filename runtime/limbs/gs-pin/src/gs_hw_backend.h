// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_gs_hw's backend seam (internal): what differs between the pin's Metal device
// (gs_hw_metal.mm, macOS) and its D3D11 device (gs_hw_d3d11.cpp, Windows). gs_hw.cpp holds the
// rest of the pin's part; gs_hw_present.h what the GS-thread host needs without the pin.
#pragma once

#include "Config.h"
#include "common/WindowInfo.h"

#include "gs_hw_present.h"

#include <cstdint>
#include <string>

namespace rt::gs::backend {

// The pin's renderer this backend opens, and its name for messages ("Metal", "D3D11").
GSRendererType renderer();
const char* name();

// Before GSopen, on the caller's thread: shader sources and resource folders
// (EmuFolders::Resources), and the WindowInfo for `native` (an NSView* on macOS, an HWND on
// Windows; nullptr: surfaceless). False with *error set.
bool prepare(void* native, uint32_t width, uint32_t height, const std::string& shader_source, WindowInfo* wi,
             std::string* error);

// The flattened shader text from the build (Metal); empty where the device reads its shaders
// from EmuFolders::Resources itself (D3D11).
std::string default_shader_source();

// After each VBLANK on the GS thread. Without a window (surfaceless) nothing presents, so nothing
// ends the device's command buffer or waits for the GPU: the Metal backend submits the frame's
// work here and keeps at most two frames in flight (a long unpaced --gs-offscreen run otherwise
// grows one command buffer until the driver cannot allocate its memory).
void vsync_done(bool surfaceless);

}  // namespace rt::gs::backend
