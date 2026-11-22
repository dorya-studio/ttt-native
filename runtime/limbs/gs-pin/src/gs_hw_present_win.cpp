// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_gs_hw's presentation seam (gs_hw_present.h) on Windows without the pin: the GS thread's
// name and priority. rt_render's D3D11 backend presents through its own DXGI swap chain and
// reports its frames' GPU end itself (PinGsHw::mark_gpu_done), so there are no drawable hooks: the
// frame records keep the GS thread's steps only, as with the pin's D3D11 device (gs_hw_d3d11.cpp).
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include "gs_hw_present.h"

namespace rt::gs::backend {

void gs_thread_started() {
	SetThreadDescription(GetCurrentThread(), L"rt-gs");
	SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
}
void present_hooks_start(bool, bool, uint32_t, bool) {}
uint64_t presents_pending() { return 0; }
void present_log_write(const std::string&) {}

}  // namespace rt::gs::backend
