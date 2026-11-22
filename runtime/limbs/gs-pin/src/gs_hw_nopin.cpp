// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_gs_hw without the pin: the ring and the GS thread
// (gs_hw_ring.cpp) feed the tap alone (rt-boot's rt_render, render_tap.h). Everything the pin
// would do is absent: no GS core, no device, no pin replacement packs, dumps or upscaling (the
// tap draws at its own scale), no readback (the tap reads its own picture). The native producers'
// batches, HUD sprites, stage streams and asset notes go to the tap as they are queued, as with
// HwOptions::pin_off in a build with the pin.
#include "rt_gs_hw/gs_hw.h"

#include "gs_hw_present.h"

namespace rt::gs {

struct PinGsHw::Profile {};

std::string PinGsHw::default_shader_source() { return {}; }
const char* PinGsHw::backend_name() { return "none"; }
bool PinGsHw::has_pin() { return false; }

bool PinGsHw::core_prepare(void*, uint32_t, uint32_t, const std::string&, const HwOptions& hw) {
	if (!hw.pin_off) {
		error_ = "this build has no pin (RT_GS_PIN_METAL=OFF): only rt_render draws (--render native)";
		return false;
	}
	stage_on_ = hw.native_stage;
	stage_gpu_ = false;  // (the GPU stage path is the pin's drawer's: not in this build)
	chars_on_ = hw.native_chars;
	hud_on_ = hw.native_hud;
	return true;
}
bool PinGsHw::core_start(void*, const HwOptions&) { return true; }
void PinGsHw::core_close() {
	stage_on_ = stage_gpu_ = false;
	chars_on_ = hud_on_ = false;
}
void PinGsHw::core_xfer(uint32_t, const uint8_t*, uint32_t) {}
void PinGsHw::core_csr(uint64_t) {}
void PinGsHw::core_vsync(uint32_t, uint64_t) {}
void PinGsHw::core_asset(const AssetNote&) {}

bool PinGsHw::native_push(std::unique_ptr<NativeBatch> b) {
	if (!chars_on_ || !tap_) return false;
	tap_->tap_native(std::shared_ptr<const NativeBatch>(std::move(b)));
	return true;
}
bool PinGsHw::stage_push(std::shared_ptr<NativeStream> s) {
	if (!stage_on_ || !s || !tap_) return false;
	tap_->tap_stage(s);
	return true;
}
bool PinGsHw::hud_push(const HudSprite& s) {
	if (!hud_on_ || !tap_) return false;
	tap_->tap_hud(s);
	return true;
}
void PinGsHw::marker(void*, GSState*, uint64_t) {}
void PinGsHw::stage_marker(GSState*, uint64_t) {}
bool PinGsHw::stage_gpu_ready() const { return false; }
HudStats PinGsHw::hud_stats() { return {}; }
StageStats PinGsHw::stage_stats() { return {}; }
NativeStats PinGsHw::native_stats() { return {}; }
AssetStats PinGsHw::asset_stats() { return {}; }
TextureStats PinGsHw::texture_stats() { return {}; }
void PinGsHw::profile_vsync(double) {}
void PinGsHw::set_gpu_timing(bool) {}
double PinGsHw::gpu_ms() { return 0.0; }  // (rt_render reports its own GPU time)
void PinGsHw::set_output(uint32_t, uint32_t, float upscale) {
	if (upscale > 0.0f) opt_.upscale = upscale;  // (the tap follows rt-boot's own scale)
}
bool PinGsHw::read_frame(uint32_t* width, uint32_t* height, std::vector<uint8_t>* rgba) {
	*width = *height = 0;
	rgba->clear();
	return false;  // (rt-boot reads rt_render's picture)
}

namespace backend {
void* render_cmdbuf() { return nullptr; }
}  // namespace backend

}  // namespace rt::gs
