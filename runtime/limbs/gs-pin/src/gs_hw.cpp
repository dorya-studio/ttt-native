// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_gs_hw: rt_gif's GIF packets (raw, per PATH) or its decoded GS writes (re-packed as A+D
// packets) handed to the pin's GSState::Transfer, drawn by GSRendererHW on the backend's device
// (GSDeviceMTL on macOS, GSDevice11 on Windows: gs_hw_backend.h) and presented in the caller's
// window; the pin runs on a GS thread fed by a ring (or synchronously). README.md describes the
// seam and its limits. Reference build only (an external ARMSX2 checkout, never shipped). On macOS
// this file is compiled as Objective-C++ (the autorelease pools).
#include "PrecompiledHeader.h"

#include "Config.h"
#include "GS/GS.h"
#include "GS/GSShaderCompileIndicator.h"
#include "GS/GSState.h"
#include "GS/Renderers/Common/GSDevice.h"
#include "GS/Renderers/Common/GSRenderer.h"
#include "GS/Renderers/HW/GSTextureReplacements.h"
#include "common/Console.h"

#include "rt_gs_hw/gs_hw.h"

#include "gs_hw_backend.h"
#include "native_draw.h"
#include "native_hud.h"
#include "asset_map.h"

#include "rt_native/chars_gpu.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <utility>
#include <fstream>
#include <functional>
#include <sstream>

// The pin's Metal calls want an autorelease pool around them (the GS thread has none of its
// own); elsewhere the pool is a plain block.
#if defined(__OBJC__)
#define RT_GS_HW_POOL @autoreleasepool
#else
#define RT_GS_HW_POOL
#endif

extern std::optional<WindowInfo> g_rt_gs_hw_window;
void rt_gs_hw_init_emu_config(const Pcsx2Config::GSOptions& gs);
extern std::atomic<double> g_rt_gs_hw_gpu_ms;
extern std::string g_rt_gs_hw_serial;

namespace {

// The settings: the pin's defaults (native resolution, no dumps, no OSD, no shader disk cache)
// unless HwOptions asks for upscaling, replacement textures, the dump mode or a hardware fix
// (README.md section 2.3). HwOptions{} gives the settings of the native renderer.
Pcsx2Config::GSOptions make_options(const rt::gs::HwOptions& hw) {
	Pcsx2Config::GSOptions o;
	o.Renderer = rt::gs::backend::renderer();
	o.UpscaleMultiplier = hw.upscale > 0.0f ? hw.upscale : 1.0f;
	o.DisableShaderCache = true;
	o.SkipDuplicateFrames = false;
	o.OsdShowIndicators = false;
	o.InterlaceMode = GSInterlaceMode::Automatic;  // the pin's default: blend (FFMD) or adaptive, by the registers
	// The game database's fix for the disc, as GameDatabase.cpp applyGSHardwareFixes sets it
	// (TTT: alignSprite 1; it acts only on upscaled targets).
	o.UserHacks_AlignSpriteX = hw.align_sprite;
	if (hw.half_pixel_offset >= 0 && hw.half_pixel_offset < int(GSHalfPixelOffset::MaxCount))
		o.UserHacks_HalfPixelOffset = GSHalfPixelOffset(hw.half_pixel_offset);
	if (hw.round_sprite >= 0 && hw.round_sprite <= 2) o.UserHacks_RoundSprite = s8(hw.round_sprite);
	if (hw.native_scaling >= 0 && hw.native_scaling < int(GSNativeScaling::MaxCount))
		o.UserHacks_NativeScaling = GSNativeScaling(hw.native_scaling);
	if (hw.texture_filtering >= 0 && hw.texture_filtering <= int(BiFiltering::Forced_But_Sprite))
		o.TextureFiltering = BiFiltering(hw.texture_filtering);
	// Replacement textures: decoded on the pin's worker thread when first drawn (async, no
	// precache: a 4x pack is gigabytes) and swapped in at a later draw, or with textures_sync
	// decoded at that first draw; the pin's LRU caps memory.
	o.LoadTextureReplacements = !hw.textures_dir.empty();
	o.LoadTextureReplacementsAsync = !hw.textures_sync;
	o.PrecacheTextureReplacements = false;
	// The dump mode: base levels of direct and paletted textures (not while a movie plays).
	o.DumpReplaceableTextures = !hw.dump_dir.empty();
	o.DumpReplaceableMipmaps = false;
	o.DumpDirectTextures = true;
	o.DumpPaletteTextures = true;
	o.UserHacks_EstimateTextureRegion =
		hw.estimate_region >= 0 ? hw.estimate_region != 0
		                        : (o.LoadTextureReplacements || o.DumpReplaceableTextures || !hw.asset_textures_dir.empty());
	return o;
}

}  // namespace

namespace rt::gs {

struct PinGsHw::Profile {
	FILE* f = nullptr;
	uint64_t vsync = 0;
	uint64_t busy_ns = 0, t_ns = 0;
	double asset_gs_ms = 0, inject_ms = 0, chars_ms = 0, hud_ms = 0, stage_wait_ms = 0, stage_xfer_ms = 0;
	uint64_t injected = 0, inject_bytes = 0, queued = 0, composed_now = 0;
	GSTextureReplacements::LoadTimes lt{};
	uint32_t pipe_n = 0;
	uint64_t pipe_ns = 0;
};

std::string PinGsHw::default_shader_source() { return backend::default_shader_source(); }
const char* PinGsHw::backend_name() { return backend::name(); }
bool PinGsHw::has_pin() { return true; }

bool PinGsHw::core_prepare(void* native_window, uint32_t width, uint32_t height, const std::string& shader_source,
                           const HwOptions& hw) {
	if (std::getenv("RT_GS_HW_LOG")) Log::SetConsoleOutputLevel(LOGLEVEL_DEV);
	WindowInfo wi;
	if (!backend::prepare(native_window, width, height, shader_source, &wi, &error_)) return false;
	EmuFolders::Cache.clear();
	g_rt_gs_hw_window = wi;
	// Replacement and dump folders: EmuFolders::Textures/<serial>/{replacements,dumps}. The
	// serial is reported only while one is in use, so the native run sees what it always saw.
	if (!hw.textures_dir.empty() && !hw.dump_dir.empty() && hw.textures_dir != hw.dump_dir) {
		error_ = "replacement textures and the dump mode need the same folder";
		return false;
	}
	EmuFolders::Textures = !hw.textures_dir.empty() ? hw.textures_dir : hw.dump_dir;
	if (!hw.dump_dir.empty()) {
		// The pin creates <serial>/dumps one level at a time (GetDumpFilename), not the folder above.
		std::error_code ec;
		std::filesystem::create_directories(hw.dump_dir, ec);
	}
	g_rt_gs_hw_serial = EmuFolders::Textures.empty() ? std::string() : hw.serial;
	rt_gs_hw_init_emu_config(make_options(hw));
	std::memset(regs_, 0, sizeof regs_);
	// SMODE1 as the console's SetGsCrt leaves it for NTSC (CMOD 2): the pin's GSState takes the
	// video mode from SMODE1.CMOD (GSState.cpp GetVideoMode), and rt_kernel's SetGsCrt HLE does
	// not write the GS (the BIOS does on a console) [T value 0x740834504].
	const uint64_t smode1 = 0x740834504ull;
	std::memcpy(regs_ + 0x0010, &smode1, 8);
	// SYNCV likewise (NTSC interlaced, VFP 1) [T value 0xC7800601A01801]: the pin treats the
	// output as interlaced, and only then deinterlaces, when SYNCV.VFP is odd and SMODE1.CMOD is
	// set (GSState.cpp isReallyInterlaced). Without it each field was presented as it came and
	// a still picture shook by a line at 59.94 Hz.
	{
		const uint64_t syncv = 0xC7800601A01801ull;
		std::memcpy(regs_ + 0x0060, &syncv, 8);
	}
	// The marker register's external draw (local ARMSX2 patch 0005), set before the renderer
	// exists (GSState installs its register handlers when it is created).
	if (hw.native_chars || (hw.native_stage && hw.native_stage_gpu)) native_ = native_draw_create();
	if (hw.native_hud) hud_ = native_hud_create(hw);
	if (!hw.asset_textures_dir.empty()) {
		asset_ = asset_map_create(hw, &error_);
		if (!asset_) {
			native_draw_destroy(native_);
			native_ = nullptr;
			native_hud_destroy(hud_);
			hud_ = nullptr;
			return false;
		}
	}
	stage_on_ = hw.native_stage;
	stage_gpu_ = hw.native_stage && hw.native_stage_gpu && native_ != nullptr;
	if (native_ || stage_on_ || hud_) GSState::SetExternalDraw(rt::native::kMarkerReg, &PinGsHw::marker, this);
	chars_on_ = native_ != nullptr;
	hud_on_ = hud_ != nullptr;
	return true;
}

bool PinGsHw::core_start(void* native_window, const HwOptions& hw) {
	const Pcsx2Config::GSOptions opt = make_options(hw);
	// On the caller's thread: GSDeviceMTL attaches its layer on the main thread and waits for
	// it (dispatch_sync), so opening from the GS thread while the main thread waits would hang.
	// (GSDevice11 binds its swap chain to the HWND, which any thread may do.)
	bool ok = false;
	RT_GS_HW_POOL {
		ok = GSopen(opt, backend::renderer(), regs_, hw.vsync && native_window ? GSVSyncMode::FIFO : GSVSyncMode::Disabled, false);
	}
	if (!ok) {
		GSState::SetExternalDraw(0, nullptr, nullptr);
		native_draw_destroy(native_);
		native_ = nullptr;
		native_hud_destroy(hud_);
		hud_ = nullptr;
		asset_map_destroy(asset_);
		asset_ = nullptr;
		stage_on_ = stage_gpu_ = false;
		error_ = std::string("GSopen(") + backend::name() + ") failed";
		return false;
	}
	GSTextureReplacements::SetSyncLoadBudget(hw.textures_sync ? hw.textures_sync_ms : 0);
	if (!hw.profile_path.empty()) {
		if (FILE* f = std::fopen(hw.profile_path.c_str(), "w")) {
			std::fprintf(f, "# vsync wall_ms busy_ms gsvsync_ms asset_lookup_ms inject_ms injected inject_mb queued composed_now "
			                "pack_loads pack_load_ms uploads upload_ms upload_mb pipelines pipeline_ms chars_ms hud_ms stage_wait_ms "
			                "stage_xfer_ms guest_ms guest_wait_ms\n");
			prof_ = new Profile;
			prof_->f = f;
			guest_last_ = {};
		}
	}
	if (stage_gpu_) native_draw_stage_prepare(native_);  // the stage kernels compile while the game boots
	return true;
}

void PinGsHw::core_close() {
	// The dump mode writes its PNGs on the pin's worker thread, and GSclose cancels what is still
	// queued (GSTextureReplacements::Shutdown): let the queue drain first, or most dumps of a
	// run (behind a movie's frames) are lost.
	if (!opt_.dump_dir.empty()) GSTextureReplacements::SyncWorkerThread();
	RT_GS_HW_POOL {
		GSclose();
	}
	if (prof_) {
		std::fclose(prof_->f);
		delete prof_;
		prof_ = nullptr;
	}
	if (asset_) {
		asset_map_destroy(asset_);
		asset_ = nullptr;
	}
	if (native_ || stage_on_ || hud_) GSState::SetExternalDraw(0, nullptr, nullptr);
	if (native_) {
		native_draw_destroy(native_);
		native_ = nullptr;
	}
	if (hud_) {
		native_hud_destroy(hud_);
		hud_ = nullptr;
	}
	stage_on_ = stage_gpu_ = false;
	{
		std::lock_guard<std::mutex> l(stage_m_);
		stage_q_.clear();
	}
	chars_on_ = hud_on_ = false;
}

// The ring's commands for the pin (gs_hw_ring.cpp execute), on the GS thread.
void PinGsHw::core_xfer(uint32_t index, const uint8_t* payload, uint32_t n) {
	// One GIF path state per PATH: PATH2 and PATH3 as the pin's MTGS hands them over
	// (GSgifTransfer2/3); PATH1 on the generic index, which (unlike index 0, made for
	// VU1 memory) resumes a packet split by a SIGNAL stall [V GSState.cpp:5313-5335].
	if (opt_.pin_off) return;
	if (index == 1) g_gs_renderer->Transfer<1>(payload, n);
	else if (index == 2) g_gs_renderer->Transfer<2>(payload, n);
	else g_gs_renderer->Transfer<3>(payload, n);
}

void PinGsHw::core_csr(uint64_t value) {
	if (!opt_.pin_off) GSwriteCSR(u32(value));
}

void PinGsHw::core_vsync(uint32_t field, uint64_t written) {
	if (opt_.pin_off) return;
	if (asset_) asset_map_vsync(asset_);
	RT_GS_HW_POOL {
		GSvsync(field, written != 0);
		backend::vsync_done(g_rt_gs_hw_window && g_rt_gs_hw_window->type == WindowInfo::Type::Surfaceless);
	}
}

void PinGsHw::core_asset(const AssetNote& n) {
	if (asset_ && !opt_.pin_off) asset_map_note(asset_, g_gs_renderer.get(), n);
}

bool PinGsHw::native_push(std::unique_ptr<NativeBatch> b) {
	if (!native_) return false;
	if (tap_) {
		// The tap draws it too (or alone: HwOptions::pin_off).
		if (opt_.pin_off) {
			tap_->tap_native(std::shared_ptr<const NativeBatch>(std::move(b)));
			return true;
		}
		tap_->tap_native(std::make_shared<const NativeBatch>(*b));
	}
	native_draw_push(native_, std::move(b));
	return true;
}

// The marker register (local ARMSX2 patch 0005), on the GS thread: the characters' runs (magic 0xa5), a
// stage stream (0xa6) or a HUD sprite (0xa7).
void PinGsHw::marker(void* user, GSState* gs, uint64_t value) {
	auto* self = static_cast<PinGsHw*>(user);
	if (self->native_) native_draw_set_skip(self->native_, self->native_skip_);
	if ((value >> 56) == (kStageMarkerMagic >> 56)) {
		self->stage_marker(gs, value);
		return;
	}
	if ((value >> 56) == (kHudMarkerMagic >> 56)) {
		if (self->hud_ && !self->native_skip_) native_hud_marker(self->hud_, gs, value);
		return;
	}
	if (self->native_) native_draw_marker(self->native_, gs, value);
}

bool PinGsHw::stage_push(std::shared_ptr<NativeStream> s) {
	if (!stage_on_ || !s) return false;
	if (tap_) tap_->tap_stage(s);
	if (opt_.pin_off) return true;
	std::lock_guard<std::mutex> l(stage_m_);
	stage_q_.push_back(std::move(s));
	return true;
}

void PinGsHw::stage_marker(GSState* gs, uint64_t value) {
	++stage_st_.markers;
	const uint32_t seq = uint32_t(value);
	std::shared_ptr<NativeStream> s;
	{
		std::lock_guard<std::mutex> l(stage_m_);
		// Streams before this one whose markers never came (none expected) are dropped.
		while (!stage_q_.empty() && int32_t(stage_q_.front()->seq - seq) < 0) {
			stage_q_.pop_front();
			++stage_st_.missing;
		}
		if (!stage_q_.empty() && stage_q_.front()->seq == seq) {
			s = std::move(stage_q_.front());
			stage_q_.pop_front();
		}
	}
	if (stage_gpu_) native_draw_stage_prepare(native_);  // (once: the kernels compile on their own thread)
	if (!s) {
		++stage_st_.missing;
		return;
	}
	if (s->gpu) {
		const auto g0 = std::chrono::steady_clock::now();
		// This batch and every one queued after it run their records in one compute pass (once).
		{
			std::vector<std::pair<uint32_t, std::shared_ptr<const StageGpuBatch>>> todo;
			todo.emplace_back(s->seq, s->gpu);
			std::lock_guard<std::mutex> l(stage_m_);
			for (const auto& q : stage_q_)
				if (q->gpu && todo.size() < 256) todo.emplace_back(q->seq, q->gpu);
			stage_compute_ = std::move(todo);
		}
		native_draw_stage_compute(native_, stage_compute_, &stage_st_);
		stage_compute_.clear();
		native_draw_stage(native_, gs, s->seq, s->gpu, &stage_st_);
		++stage_st_.streams;
		++stage_st_.gpu_streams;
		stage_st_.gpu_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - g0).count();
		return;
	}
	const auto t0 = std::chrono::steady_clock::now();
	{
		std::unique_lock<std::mutex> l(s->m);
		if (s->left) {
			++stage_st_.waits;
			s->cv.wait(l, [&] { return s->left == 0; });
		}
	}
	const auto t1 = std::chrono::steady_clock::now();
	for (const std::vector<rt::gif::Qword>& p : s->parts) {
		if (p.empty()) continue;
		// PATH1 on the generic index (as execute() hands PATH1 over); the PATH2 packet that
		// carried the marker resumes on its own path state afterwards.
		gs->Transfer<3>(reinterpret_cast<const u8*>(p.data()), u32(p.size()));
		stage_st_.qwords += p.size();
	}
	const auto t2 = std::chrono::steady_clock::now();
	++stage_st_.streams;
	stage_st_.wait_ms += std::chrono::duration<double, std::milli>(t1 - t0).count();
	stage_st_.transfer_ms += std::chrono::duration<double, std::milli>(t2 - t1).count();
}

bool PinGsHw::hud_push(const HudSprite& s) {
	if (!hud_) return false;
	if (tap_) tap_->tap_hud(s);
	if (!opt_.pin_off) native_hud_push(hud_, s);
	return true;
}

HudStats PinGsHw::hud_stats() {
	if (!hud_) return {};
	sync();
	return native_hud_stats(hud_);
}

bool PinGsHw::stage_gpu_ready() const { return stage_gpu_ && native_draw_stage_ready(native_); }

StageStats PinGsHw::stage_stats() {
	if (!stage_on_) return {};
	sync();
	return stage_st_;
}

NativeStats PinGsHw::native_stats() {
	if (!native_) return {};
	sync();
	return native_draw_stats(native_);
}

// ---- the per-VBLANK profile (HwOptions::profile_path) ----------------------------------------

void PinGsHw::profile_vsync(double gsvsync_ms) {
	Profile& p = *prof_;
	const uint64_t now_ns =
	    uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
	const uint64_t busy = busy_ns_.load(std::memory_order_relaxed) + (now_ns - batch0_ns_);
	const uint64_t n = ++p.vsync;
	AssetStats a{};
	if (asset_) a = asset_map_stats(asset_);
	const NativeStats ns = native_ ? native_draw_stats(native_) : NativeStats{};
	const HudStats hs = hud_ ? native_hud_stats(hud_) : HudStats{};
	const GSTextureReplacements::LoadTimes lt = GSTextureReplacements::s_load_times;
	// The compile indicator restarts its sums after 1.5 s without a compile.
	const uint32_t pn = GSShaderCompileIndicator::s_count.load(std::memory_order_relaxed);
	const uint64_t pt = GSShaderCompileIndicator::s_time_ns.load(std::memory_order_relaxed);
	const bool restarted = pn < p.pipe_n || pt < p.pipe_ns;
	const uint32_t dpn = restarted ? pn : pn - p.pipe_n;
	const uint64_t dpt = restarted ? pt : pt - p.pipe_ns;
	if (p.t_ns) {
		std::fprintf(p.f,
		             "%llu %.2f %.2f %.2f %.2f %.2f %llu %.1f %llu %llu %llu %.2f %llu %.2f %.1f %u %.2f %.2f %.2f %.2f %.2f %.2f "
		             "%.2f\n",
		             (unsigned long long)n, double(now_ns - p.t_ns) * 1e-6, double(busy - p.busy_ns) * 1e-6, gsvsync_ms,
		             a.gs_ms - a.inject_ms - p.asset_gs_ms, a.inject_ms - p.inject_ms, (unsigned long long)(a.injected - p.injected),
		             double(a.inject_bytes - p.inject_bytes) / 1048576.0, (unsigned long long)(a.queued - p.queued),
		             (unsigned long long)(a.composed_now - p.composed_now), (unsigned long long)(lt.loads - p.lt.loads),
		             double(lt.load_ns - p.lt.load_ns) * 1e-6, (unsigned long long)(lt.uploads - p.lt.uploads),
		             double(lt.upload_ns - p.lt.upload_ns) * 1e-6, double(lt.upload_bytes - p.lt.upload_bytes) / 1048576.0, dpn,
		             double(dpt) * 1e-6, ns.encode_ms - p.chars_ms, hs.encode_ms - p.hud_ms, stage_st_.wait_ms - p.stage_wait_ms,
		             stage_st_.transfer_ms - p.stage_xfer_ms, guest_ms_[n & 1023].load(std::memory_order_relaxed),
		             guest_wait_ms_[n & 1023].load(std::memory_order_relaxed));
	}
	p.t_ns = now_ns;
	p.busy_ns = busy;
	p.asset_gs_ms = a.gs_ms - a.inject_ms;
	p.inject_ms = a.inject_ms;
	p.injected = a.injected;
	p.inject_bytes = a.inject_bytes;
	p.queued = a.queued;
	p.composed_now = a.composed_now;
	p.lt = lt;
	p.pipe_n = pn;
	p.pipe_ns = pt;
	p.chars_ms = ns.encode_ms;
	p.hud_ms = hs.encode_ms;
	p.stage_wait_ms = stage_st_.wait_ms;
	p.stage_xfer_ms = stage_st_.transfer_ms;
}

void PinGsHw::set_gpu_timing(bool on) {
	if (!open_) return;
	auto fn = [on] {
		if (g_gs_device) g_gs_device->SetGPUTimingEnabled(on);
	};
	if (thread_.joinable()) submit(kCall, 0, reinterpret_cast<uint64_t>(new std::function<void()>(fn)));
	else fn();
}

double PinGsHw::gpu_ms() {
	// GSRenderer::VSync takes the device's time at every present and hands it to
	// PerformanceMetrics::OnGPUPresent (pin_stubs.cpp, on the GS thread), which sums it here.
	return g_rt_gs_hw_gpu_ms.exchange(0.0);
}

TextureStats PinGsHw::texture_stats() {
	TextureStats t;
	if (!open_) return t;
	sync();
	t.indexed = GSTextureReplacements::HasAnyReplacementTextures();
	t.loaded = GSTextureReplacements::GetLoadedTextureCount();
	t.dumped = GSTextureReplacements::GetDumpedTextureCount();
	return t;
}

AssetStats PinGsHw::asset_stats() {
	if (!asset_) return {};
	sync();
	return asset_map_stats(asset_);
}

void PinGsHw::set_output(uint32_t width, uint32_t height, float upscale) {
	if (!open_) return;
	const bool rescale = upscale > 0.0f && upscale != opt_.upscale;
	if (upscale > 0.0f) opt_.upscale = upscale;
	auto fn = [width, height, rescale, upscale] {
		if (!g_gs_renderer || !g_gs_device) return;
		RT_GS_HW_POOL {
			// The surface: GSDeviceMTL sets the layer's drawable size (any thread), GSDevice11
			// resizes its swap chain; a surfaceless device has none.
			if (width && height && g_gs_device->HasSurface() &&
			    (u32(g_gs_device->GetWindowWidth()) != width || u32(g_gs_device->GetWindowHeight()) != height))
				GSResizeDisplayWindow(width, height, g_gs_device->GetWindowScale());
			if (rescale) {
				// As the pin's own upscale hotkey does: the new settings through GSUpdateConfig
				// (render fixes and cull grid re-derived; targets stretched to the new scale by
				// GSTextureCache::LookupTarget when next drawn or displayed).
				Pcsx2Config::GSOptions o = GSConfig;
				o.UpscaleMultiplier = upscale;
				GSUpdateConfig(o);
			}
		}
	};
	if (thread_.joinable()) submit(kCall, 0, reinterpret_cast<uint64_t>(new std::function<void()>(fn)));
	else fn();
}

bool PinGsHw::read_frame(uint32_t* width, uint32_t* height, std::vector<uint8_t>* rgba) {
	*width = *height = 0;
	rgba->clear();
	if (!open_) return false;
	// After the drain the GS thread waits for the next command and touches nothing of the
	// pin, so the snapshot runs here (its release/acquire pair on the ring orders the two).
	sync();
	u32 w = 0, h = 0;
	std::vector<u32> px;
	bool ok = false;
	RT_GS_HW_POOL {
		// Window size 0: the current (merged, deinterlaced) texture at its own size, no aspect
		// correction, no borders [V GS/Renderers/Common/GSRenderer.cpp SaveSnapshotToMemory].
		ok = GSSaveSnapshotToMemory(0, 0, false, true, &w, &h, &px);
	}
	if (!ok || !w || !h || px.size() < size_t(w) * h) return false;
	rgba->resize(size_t(w) * h * 4);
	std::memcpy(rgba->data(), px.data(), rgba->size());  // GSTexture::Format::Color: RGBA8
	for (size_t i = 3; i < rgba->size(); i += 4) (*rgba)[i] = 0xFF;
	*width = w;
	*height = h;
	return true;
}

}  // namespace rt::gs
