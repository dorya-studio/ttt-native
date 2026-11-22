// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt-boot --native-chars:
// TTT's `skin_mesh_draw` 0x343bd0 replaced by native code through a translator function
// override (rc-codegen --override 0x343bd0). The pass constants are the ones
// `render_player_pass` 0x343578 (still translated) has just written into VU0 data memory and
// VF8-VF11; the override walks the mesh list's record chains in EE memory, skins every vertex
// with rt_native's skinning programs (skin_programs.cpp) and sends each entry's GIF packet the
// way the game does (a CNT DMAtag and the packet in the scratchpad, one fromSPR transfer into
// the GIF's MFIFO ring, with the game's own ring accounting), so the GS sees the same stream
// with natively skinned vertices. Gone from the EE: the record streaming (toSPR double
// buffering), the bone-palette copies, the per-vertex loop and its 18,000 VCALLMS per VBLANK.
//
// The override charges the guest budget the translated function would have used (a linear fit
// in vertices and entries, measured with mode kMeasure), so the game's timing, and with it every
// later frame, stays the emulated path's. Modes: kNative (rt-boot --native-chars) and kMeasure
// (--native-chars-measure: the translated function runs through Host::call_translated, timed
// in guest cycles and wall time against the vertex and entry counts of a dry walk).
//
// With --gs metal the GS draws the fighters itself: the override
// sends the list's marker stream (its state writes and one marker per run of equal state,
// rt_native/chars_gpu.h) through the same fromSPR/MFIFO path instead of the packets, and queues
// a batch for rt_gs_hw's GS thread (native_push): the list's static form (read once per
// character load), the player's bones and the pass constants; the vertex shader skins every
// vertex on the GPU. RT_NATIVE_CHARS_CPU=1 sends vertices skinned here instead (the check of the
// GS-thread half alone).
#pragma once

#include <cstdint>
#include <cstdlib>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "rt_host/host.h"

namespace rt::gs {
class PinGsHw;
}
namespace rt::native {
struct GpuList;
}

namespace rt::boot {

class ViewFlip;

class NativeChars {
public:
	// The markers' sequence number: it reaches guest memory (the packet in the scratchpad), so the
	// in-process machine snapshot (O3d) saves and restores it with the machine.
	uint32_t seq() const { return seq_; }
	void set_seq(uint32_t s) { seq_ = s; }
	enum class Mode { kNative, kMeasure };
	NativeChars(rt::host::Host& h, Mode mode) : h_(h), mode_(mode) {}
	// Registers the override; false when the module has no slot for 0x343bd0 (it was not
	// translated with --override 0x343bd0).
	bool install();
	std::string report() const;  // numbers only
	// --gs metal: draw through rt_gs_hw's GS thread (before install; null keeps the packets).
	void set_gpu(rt::gs::PinGsHw* gs) { gpu_ = gs; }
	// --view-flip (O3c): the bones' screen matrices of the GPU batches turned (view_flip.h).
	void set_view_flip(ViewFlip* f) { flip_ = f; }

	static constexpr uint32_t kSkinMeshDraw = 0x00343bd0u;

private:
	int call(RcEe* c, uint32_t depth);
	int measure(RcEe* c, uint32_t depth);
	int call_gpu(RcEe* c, uint32_t depth);
	bool kick_from_spr(RcEe* c, uint32_t depth, uint32_t spr_addr, uint32_t qwc);

	rt::host::Host& h_;
	Mode mode_;
	struct Stats {
		uint64_t calls = 0, entries = 0, chunks = 0, qwords = 0, vertices = 0, qwc_mismatch = 0, ring_waits = 0,
		         unwinds = 0, errors = 0, ns = 0, skin_ns = 0;
		uint64_t measured_calls = 0, measured_cycles = 0, measured_vertices = 0, measured_entries = 0,
		         measured_ns = 0;
		uint64_t gpu_calls = 0, gpu_builds = 0, gpu_fallbacks = 0, gpu_markers = 0, gpu_runs = 0, gpu_qwords = 0,
		         gpu_bone_bytes = 0;
		std::string first_error;
	} st_;
	bool fp_tier_c_ = std::getenv("RT_NATIVE_CHARS_IEEE") == nullptr;
	[[maybe_unused]] rt::gs::PinGsHw* gpu_ = nullptr;  // (read only in the RT_BOOT_GS_HW build)
	[[maybe_unused]] bool gpu_cpu_skin_ = std::getenv("RT_NATIVE_CHARS_CPU") != nullptr;
	[[maybe_unused]] uint32_t seq_ = 0;
	[[maybe_unused]] ViewFlip* flip_ = nullptr;
	std::unordered_map<uint32_t, std::shared_ptr<const rt::native::GpuList>> lists_;  // by mesh list address
};

}  // namespace rt::boot
