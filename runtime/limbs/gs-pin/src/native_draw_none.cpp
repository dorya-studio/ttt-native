// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_gs_hw without a native drawer (the D3D11 backend): native_draw.h answered with nothing, so
// HwOptions::native_chars installs no external draw and rt-boot keeps the GIF packets.
#include "native_draw.h"

namespace rt::gs {

NativeDraw* native_draw_create() { return nullptr; }
void native_draw_destroy(NativeDraw*) {}
void native_draw_push(NativeDraw*, std::unique_ptr<NativeBatch>) {}
void native_draw_marker(void*, GSState*, uint64_t) {}
NativeStats native_draw_stats(NativeDraw*) { return {}; }
void native_draw_set_skip(NativeDraw*, bool) {}
void native_draw_stage_prepare(NativeDraw*) {}
bool native_draw_stage_ready(NativeDraw*) { return false; }
void native_draw_stage_compute(NativeDraw*, const std::vector<std::pair<uint32_t, std::shared_ptr<const StageGpuBatch>>>&,
                               StageStats*) {}
void native_draw_stage(NativeDraw*, GSState*, uint32_t, const std::shared_ptr<const StageGpuBatch>&, StageStats* st) {
	++st->gpu_failed;
}

}  // namespace rt::gs
