// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_gs_hw's GS-thread drawer of the fighters' native batches (internal; gs_hw.h NativeBatch). The
// Metal one is native_draw_metal.mm; other backends have none (native_draw_create returns null).
#pragma once

#include "rt_gs_hw/gs_hw.h"

#include <cstdint>
#include <memory>

class GSState;

namespace rt::gs {

NativeDraw* native_draw_create();
void native_draw_destroy(NativeDraw* d);
// Guest thread: queue a batch (in sequence order).
void native_draw_push(NativeDraw* d, std::unique_ptr<NativeBatch> b);
// GS thread: the external draw of local ARMSX2 patch 0005 (GSState::ExternalDrawFn), `user` the
// drawer.
void native_draw_marker(void* user, GSState* gs, uint64_t value);
NativeStats native_draw_stats(NativeDraw* d);
// GS thread: while on, markers take their batch and draw nothing (PinGsHw::set_native_skip).
void native_draw_set_skip(NativeDraw* d, bool on);

// The stage on the GPU (gs_hw.h StageGpuBatch). native_draw_stage_prepare starts compiling the stage
// kernels (any thread once the pin's device exists; once); native_draw_stage_ready says whether
// they are compiled; native_draw_stage_compute (GS thread) runs the records of the queued
// batches not run yet in one compute pass; native_draw_stage (GS thread, at the batch's marker)
// hands the batch's first kick to the pin, runs its records if that has not happened and draws its
// runs, counting into *st.
void native_draw_stage_prepare(NativeDraw* d);
bool native_draw_stage_ready(NativeDraw* d);
void native_draw_stage_compute(NativeDraw* d,
                               const std::vector<std::pair<uint32_t, std::shared_ptr<const StageGpuBatch>>>& batches,
                               StageStats* st);
void native_draw_stage(NativeDraw* d, GSState* gs, uint32_t seq, const std::shared_ptr<const StageGpuBatch>& b,
                       StageStats* st);

}  // namespace rt::gs
