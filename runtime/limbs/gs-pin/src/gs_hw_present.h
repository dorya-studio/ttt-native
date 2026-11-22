// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_gs_hw's presentation seam without the pin (internal): what the GS-thread host
// (gs_hw_ring.cpp) needs of the platform whether the pin is built or not: the GS thread's name and
// priority, the present hooks on the window's drawables (Metal: gs_hw_present_metal.mm; D3D11:
// gs_hw_d3d11.cpp) and the frame records' clock. gs_hw_backend.h adds the pin's device.
#pragma once

#include <cstdint>
#include <string>

namespace rt::gs::backend {

// At the start of the GS thread: its name and priority.
void gs_thread_started();

// With a window: the present hooks (Metal: -[CAMetalLayer nextDrawable] replaced once).
// `log`: record when each presented frame reaches the display (CAMetalDrawable's presented
// handler); present_log_write writes the times, one per line (s). `timing`: fill the frame
// records (ft::mark) with nextDrawable's wait, the GPU's end and the presented time.
// `max_drawables` (2 or 3; 0 = the layer's own): CAMetalLayer maximumDrawableCount. `external`:
// the drawables are another presenter's (HwOptions::present_hooks: rt_render), which reports its
// GPU end itself (PinGsHw::mark_gpu_done), not the pin's command buffer.
void present_hooks_start(bool log, bool timing, uint32_t max_drawables, bool external = false);
void present_log_write(const std::string& path);
// The presents handed to the display and not yet shown or dropped (Metal: drawables handed out by
// the hooked nextDrawable whose presented handler has not run; D3D11: 0).
uint64_t presents_pending();
// Metal: the pin device's current render command buffer (an id<MTLCommandBuffer> not retained
// for the caller; native_draw_metal.mm), nullptr in a build without the pin.
void* render_cmdbuf();

// HwOptions::frame_timing: gs_hw_ring.cpp keeps one record per VBLANK; the GS thread and the
// backend's callbacks (any thread) mark its steps in steady_clock seconds.
namespace ft {
// kPresenting (PI4): the frame went to a presenter that reports its steps (PinGsHw::mark_present_step).
enum Step { kDrawableBegin, kDrawableEnd, kGpuDone, kPresented, kNeverShown, kPresenting };
uint64_t current();  // the VBLANK the GS thread is presenting (0: none)
void mark(uint64_t vsync, Step step, double steady_s);
double steady_now();
}  // namespace ft

}  // namespace rt::gs::backend
