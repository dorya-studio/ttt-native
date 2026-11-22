// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_gs_hw: the GS thread's host behind rt_gif's GsSink and GsRawSink (runtime/limbs/gs-pin/
// README.md): a ring drained by a GS thread that hands every command to rt_render (the RingTap)
// and, in the reference build with the pin (RT_GS_PIN_METAL / RT_GS_PIN_D3D11 and an external
// ARMSX2 checkout, never shipped), to that emulator's GS core with its hardware renderer (Metal on
// macOS, D3D11 on Windows). Without the pin (RT_GS_HW_PIN 0, the default and release build) the
// same class runs the ring for the tap alone (HwOptions::pin_off is required). No pin header is
// visible here.
#pragma once

#include "rt_gif/gif.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace rt::native {
struct GpuList;
struct GpuPass;
struct StageGpuMesh;
}  // namespace rt::native

class GSState;

namespace rt::gs {

// ---- TTT's fighters drawn into the pin's targets (native_chars.h of rt-boot) ----------
//
// The guest thread queues one batch per skin_mesh_draw call (native_push) and sends the call's
// marker stream through the GIF in place of its packets; on the GS thread each marker write
// (rt::native::kMarkerReg, local ARMSX2 patch 0005's external draw) draws one run of the batch with the
// GS state the stream left: the frame and Z targets of FRAME/ZBUF from the pin's texture cache,
// the texture through its LookupSource (so replacement and upscaled textures apply), the pass
// encoded on the pin's Metal device and command buffer, the targets marked as drawn.

// A pre-skinned vertex (the CPU check, RT_NATIVE_CHARS_CPU=1): one per triangle corner.
struct NativeCpuVertex {
	float x = 0, y = 0;  // XYZF2 X and Y (12.4 window coordinates, as float)
	uint32_t z = 0;      // Z (integer)
	uint32_t rgba = 0;   // R | G << 8 | B << 16 | A << 24
	float s = 0, t = 0, q = 1;
	uint32_t drop = 0;   // 1: the triangle is not drawn (ADC)
};

struct NativeBatch {
	uint32_t seq = 0;                                 // the markers' sequence number
	std::shared_ptr<const rt::native::GpuList> list;  // the static form of the mesh list
	std::vector<float> pass;                          // rt::native::GpuPass as floats (56)
	std::vector<float> bones;                         // the player's bones, 48 floats per bone id
	std::vector<NativeCpuVertex> cpu;                 // non-empty: pre-skinned (3 per triangle)
};

struct NativeStats {
	uint64_t batches = 0, markers = 0, runs = 0, draws = 0, triangles = 0;
	uint64_t missing_batch = 0, bad_run = 0, no_target = 0, no_depth = 0, no_source = 0, palette_source = 0,
	         sampled = 0, models = 0, looked_up = 0, passes_begun = 0;
	double encode_ms = 0;  // GS thread time in the marker handler
};

// ---- The stage: VU1 output made off the guest thread (native_stage.h of rt-boot) ----------
//
// The guest thread queues one stream per replaced VU1 mesh (stage_push, in sequence order) and
// sends a marker write (rt::native::kMarkerReg with value stage_marker_value(seq)) in place of
// the mesh; workers fill the stream's parts with the PATH1 packets the mesh's VU1 programs kick
// (part_done for each). The GS thread, at the marker, waits until every part is done and hands
// the packets to the pin's PATH1 GIF parser there, part after part, so they land where the
// emulated XGKICKs would have.
// The stage on the GPU (HwOptions::native_stage_gpu): a mesh drawn from its static form instead
// (rt_native/stage_gpu.h). At the marker the GS thread hands the output VU1 held from before the
// mesh to the pin's PATH1 parser, runs the mesh's records with the call's VU1 registers in a
// compute pass (VU1 0x0280 transliterated, bit-exact Tier C) and draws the strips from its output
// in runs of equal GS state, each run's state writes handed to the pin first.
struct StageGpuBatch {
	std::shared_ptr<const rt::native::StageGpuMesh> mesh;
	uint32_t regs[164] = {};                 // VU1's registers at the call (rc_abi.h RcVu0, 656 bytes)
	std::vector<rt::gif::Qword> first_kick;  // what 0x0280's first XGKICK sends (another start's output)
	bool alpha_ranges = false;               // the mesh's runs' vertex alpha ranges hold (VF8 as in its reference run)
	std::vector<rt::gif::Qword> last_regs;   // A+D ST and RGBAQ (with Q) of the mesh's last vertex, after the runs
};

// The stage workers' packet buffers, handed back by the GS thread once drawn and taken by the
// next jobs (the GS thread freed each stream's buffers and the workers grew new ones: about 8% of
// the GS thread's time in replay 184306's sword stretch on the RX 580's PC).
struct QwordPool {
	std::mutex m;
	std::vector<std::vector<rt::gif::Qword>> free;
	std::vector<rt::gif::Qword> take() {
		std::lock_guard<std::mutex> l(m);
		if (free.empty()) return {};
		std::vector<rt::gif::Qword> v = std::move(free.back());
		free.pop_back();
		v.clear();
		return v;
	}
	void give(std::vector<rt::gif::Qword>&& v) {
		if (v.capacity() == 0) return;
		std::lock_guard<std::mutex> l(m);
		if (free.size() < 256) free.push_back(std::move(v));
	}
};
inline QwordPool& qword_pool() {
	static QwordPool p;
	return p;
}

struct NativeStream {
	explicit NativeStream(uint32_t s, size_t nparts) : seq(s), parts(nparts), left(uint32_t(nparts)) {}
	const uint32_t seq;
	std::shared_ptr<const StageGpuBatch> gpu;        // set: drawn from the static form (no parts)
	std::vector<std::vector<rt::gif::Qword>> parts;  // complete PATH1 packets, in kick order
	std::mutex m;
	std::condition_variable cv;
	uint32_t left;  // parts not done yet (under m); a part is final once counted
	void part_done(size_t k, std::vector<rt::gif::Qword>&& packets) {
		parts[k] = std::move(packets);
		bool last;
		{
			std::lock_guard<std::mutex> l(m);
			last = --left == 0;
		}
		if (last) cv.notify_all();
	}
	void wait() {
		std::unique_lock<std::mutex> l(m);
		cv.wait(l, [this] { return left == 0; });
	}
	bool done() {
		std::lock_guard<std::mutex> l(m);
		return left == 0;
	}
};
// The marker value of a stream: magic 0xa6 in bits 56-63 (the characters' markers use 0xa5),
// the sequence in bits 0-31.
constexpr uint64_t kStageMarkerMagic = 0xa6ull << 56;
inline uint64_t stage_marker_value(uint32_t seq) { return kStageMarkerMagic | seq; }

struct StageStats {
	uint64_t streams = 0, markers = 0, qwords = 0, missing = 0, waits = 0;
	double wait_ms = 0, transfer_ms = 0;  // GS thread: waiting for workers, in the pin's parser
	// HwOptions::native_stage_gpu: meshes drawn from their static form, their compute passes and
	// records, runs, draws and triangles, meshes uploaded, output ring waits and overflows (a
	// buffer of its own), runs without a target or texture, batches not drawn; GS thread time in
	// them.
	uint64_t gpu_streams = 0, gpu_passes = 0, gpu_records = 0, gpu_runs = 0, gpu_draws = 0, gpu_tris = 0, gpu_models = 0,
	         gpu_ring_waits = 0, gpu_ring_overflows = 0, gpu_no_target = 0, gpu_no_source = 0, gpu_failed = 0,
	         gpu_passes_begun = 0;  // render passes our draws began (a target change, a late texture upload)
	double gpu_ms = 0;
	double gpu_compute_ms = 0;  // the compute passes' GPU time (their command buffers' GPU start to end)
};

// ---- The HUD drawn natively (native_hud.h of rt-boot) ------------------------
//
// rt-boot's override of the game's sprite emitter rewrites each HUD sprite's GIF packet into its
// state writes (PRIM, TEX0_2: the CLUT load happens as before) and one marker write (magic 0xa7,
// the sprite's sequence and how many sprites follow it in the same draw); the guest thread queues
// the sprites (hud_push) before the packet is flushed. At the marker the GS thread draws the sprite into the pin's targets with the GS state
// the stream left, at float positions (after the element's anchor, for 16:9 later) and, for the
// font glyphs, from a font source of our own instead of the UI page (HwOptions::hud_font).
struct HudSprite {
	uint32_t seq = 0;
	int32_t x0 = 0, y0 = 0, x1 = 0, y1 = 0;  // XYZ2 X and Y of both corners (12.4, window coordinates)
	int32_t u0 = 0, v0 = 0, u1 = 0, v1 = 0;  // UV of both corners (12.4 texels)
	uint32_t z = 0;
	uint32_t rgba = 0;    // RGBAQ: R | G << 8 | B << 16 | A << 24
	uint16_t element = 0;  // HudElement of rt-boot's native_hud.h (statistics, debugging)
	uint8_t anchor = 0;    // kHudAnchor*
	uint8_t flags = 0;     // kHudGlyph: a glyph of text_draw
};
enum : uint8_t { kHudAnchorNone = 0, kHudAnchorLeft = 1, kHudAnchorRight = 2, kHudAnchorCentre = 3 };
enum : uint8_t { kHudGlyph = 1 };
// The marker of `count` sprites queued with consecutive sequences from `seq` (sprites of equal
// PRIM and TEX0 that follow each other in a 2D list are drawn as one draw, as the GS would batch
// them): magic 0xa7 in bits 56-63, the count in bits 32-47, the first sequence in bits 0-31.
constexpr uint64_t kHudMarkerMagic = 0xa7ull << 56;
inline uint64_t hud_marker_value(uint32_t seq, uint32_t count = 1) {
	return kHudMarkerMagic | uint64_t(count & 0xffffu) << 32 | seq;
}

struct HudStats {
	uint64_t pushed = 0, markers = 0, drawn = 0, draws = 0, missing = 0, glyphs = 0, font_draws = 0, no_target = 0,
	         no_source = 0, repeats = 0;
	// Sprites drawn from a replacement texture; draws looked up with the emulated renderer's
	// estimated region, and of those the ones moved to a region of the replacement pack.
	uint64_t replaced = 0, estimated = 0, refit = 0;
	double encode_ms = 0;
	std::string font;  // the font source in use ("game", "bitmap", "sdf"), and why not when it failed to load
};

// ---- Asset-keyed replacement textures (HwOptions::asset_textures_dir) ----------------------
//
// The guest side knows where an upload's data came from (rt-boot's asset_track.h: a file of the
// disc and an offset in it) and tells the GS thread, in stream order, once the upload's data are
// in local memory (asset_note). When the texture cache needs a texture its hash cache does not
// hold, the GS thread looks for assets inside the texture's rectangle (same format and buffer
// width, a whole number of pages from TBP0, texels unchanged since the upload, checked per
// 16x16 cell) and for the palette's asset at CBP, and composes the texture from their images:
// <dir>/f<file>-<offset hex>-c<clut file>-<clut offset hex>.png for paletted formats,
// <dir>/f<file>-<offset hex>.png otherwise (any size: the image's scale over the upload is the
// texture's), on the native texels scaled up where no image is (local ARMSX2 patch 0006). Without such an
// image the lookup goes on as before (the hash-named pack, HwOptions::textures_dir).
struct AssetNote {
	uint32_t dbp = 0, dbw = 0, dpsm = 0, dsax = 0, dsay = 0, w = 0, h = 0;
	int32_t file = -1;    // the file the data came from
	uint32_t offset = 0;  // the asset's offset in it (the pack's name)
};

struct AssetStats {
	// no_palette: lookups whose CLUT has no asset at CBP; by_colours: assets drawn with the image of
	// another of their palettes with the same colours (palettes.tsv).
	uint64_t notes = 0, entries = 0, lookups = 0, composed = 0, assets_pasted = 0, no_asset = 0, no_palette = 0,
	         by_colours = 0, no_image = 0, stale_cells = 0, images_loaded = 0, load_failed = 0;
	double compose_ms = 0;
	// GS-thread time spent in replacement work (lookups, composing, decoding on the GS thread,
	// uploading finished textures), in all and the most in one VBLANK (and which VBLANK);
	// decode_ms: image decoding wherever it ran.
	double gs_ms = 0, frame_max_ms = 0, decode_ms = 0;
	uint64_t frame_max_vsync = 0, frames_over_8ms = 0;
	// Off the GS thread (HwOptions::asset_sync off): jobs queued, results swapped in, lookups
	// answered "pending" for a texture already queued, and the VBLANKs a job waited from its
	// lookup to its swap (the native texels were drawn meanwhile), in all and at most.
	// composed_now: composed at the lookup all the same, its images being decoded already (and the
	// result small); prefetched: images queued for decoding when their upload was noted.
	uint64_t queued = 0, injected = 0, inject_failed = 0, pending_hits = 0, wait_vsyncs = 0, wait_vsyncs_max = 0,
	         composed_now = 0, prefetched = 0;
	double inject_ms = 0, wait_ms = 0;  // wait_ms: lookups waiting for a prefetch's decode
	uint64_t inject_bytes = 0;          // texel bytes uploaded for the swaps
	// Finished results dropped because their hash cache entry was gone, lookups given no job
	// because their texture changes every VBLANK (volatile_skipped) and the last of such a run
	// queued once the texture stayed (volatile_queued).
	uint64_t inject_dropped = 0, volatile_skipped = 0, volatile_queued = 0;
};

struct HwStats {
	uint64_t ad_qwords = 0;     // A+D qwords re-packed from decoded writes (--gs-repack)
	uint64_t image_qwords = 0;  // IMAGE qwords re-packed from decoded image chunks (--gs-repack)
	uint64_t raw_qwords = 0;    // GIF packet qwords handed over as they came (raw input)
	uint64_t raw_spans = 0;
	uint64_t transfers = 0;     // GSState::Transfer calls queued
	uint64_t vsyncs = 0;
	uint64_t priv_writes = 0;
	// The GS thread (threaded mode): commands queued, waits of the guest thread for ring space,
	// for the VBLANK lead (HwOptions::max_vsyncs_ahead) and for a full drain (sync()).
	uint64_t commands = 0, full_waits = 0, vsync_waits = 0, syncs = 0;
};

struct HwOptions {
	// Run the pin on a GS thread fed by a single-producer ring (the PCSX2 MTGS model); false
	// calls the pin on the caller's thread (debugging, determinism checks).
	bool threaded = true;
	size_t ring_bytes = size_t(32) << 20;  // power of two
	// How many VBLANKs the guest may run ahead of the GS thread's presentation.
	uint32_t max_vsyncs_ahead = 2;
	// Hash (on the GS thread) everything handed to the pin: Transfer index and qwords,
	// privileged and CSR writes, VBLANKs. Equal hashes mean the pin saw the same input.
	bool hash_input = false;

	// Picture quality (README.md section 2.3). The defaults are the pin's native settings, the
	// ones every frame before this option was compared against.
	// Internal resolution as a multiple of the GS's (the pin's UpscaleMultiplier; 1 = native).
	float upscale = 1.0f;
	// Show another frame buffer progressively (-1: off): while an enabled read circuit's DISPFB
	// (PMODE.EN1/EN2) has FBP display_fbp_from, it reads FBP display_fbp instead and SMODE2.FFMD
	// is cleared, so the whole buffer is read each field. Other displays pass through as the game
	// wrote them. TTT draws each frame 640x448 into FBP 0 and copies it, filtered down to 224
	// lines, into the displayed buffer 0x8c at the start of the next frame (0x8c -> 0 keeps all
	// 448 lines and the copy's VBLANK); its movies show FBP 0 / 0x46 by field and are left alone.
	int display_fbp = -1;
	int display_fbp_from = -1;
	// Replacement textures: `textures_dir` is EmuFolders::Textures; the pin loads
	// <textures_dir>/<serial>/replacements/**.png (asynchronously, on demand). Empty: off.
	std::string textures_dir;
	// Load each replacement on the GS thread when first drawn instead (a stall of one PNG decode).
	// Async loading swaps a replacement in at a later draw; a picture drawn once and then kept (the
	// VS screen's portraits, composed once into the frame) keeps the native texels.
	bool textures_sync = false;
	// With textures_sync: at most this many milliseconds of such loads per VBLANK; a texture first
	// drawn after that loads asynchronously and is swapped in later (a fight's start drew 60 new
	// pack textures in one VBLANK: 176 ms). 0: no limit.
	double textures_sync_ms = 8;
	// The pin's dump mode: every replaceable texture is written once as
	// <dump_dir>/<serial>/dumps/<name>.png (the names the pin looks replacements up by). Empty: off.
	std::string dump_dir;
	// Asset-keyed replacement textures (AssetNote above): the folder of f<file>-<offset>... images.
	// Empty: off (no external replacement is installed; the pin runs as without it).
	std::string asset_textures_dir;
	// How the asset textures are made. Off (default): a lookup that finds images hands the work
	// (decoding them, composing) to worker threads and the native texels are drawn until it is
	// done; the GS thread swaps the result in at a VBLANK (local ARMSX2 patch 0007). On: decoded and
	// composed on the GS thread at the first draw (a stall; every draw sees the replacement).
	bool asset_sync = false;
	int asset_workers = 0;  // worker threads; 0: 3 (at most the cores less 2, at least 1)
	// Off: an upload's images are decoded on the workers as soon as it (or its palette) is noted,
	// and a lookup whose images are being decoded so waits for them, at most this long per VBLANK
	// in all; then a small result is composed at once (a picture drawn once, like the VS screen's
	// portraits, gets its replacement). 0: never wait.
	double asset_wait_ms = 100.0;
	// The disc serial the replacement folder is named after (VMManager::GetDiscSerial); only
	// reported to the pin while textures_dir or dump_dir is set.
	std::string serial = "SCPS-56002";
	// The pin's hardware fixes; -1 keeps the pin's default. half_pixel_offset: GSHalfPixelOffset
	// (0 off, 1 normal, 2 special, 3 special aggressive, 4 native, 5 native with texture offset);
	// round_sprite: 0 off, 1 half, 2 full; native_scaling: GSNativeScaling (0 off, 1 normal,
	// 2 aggressive); texture_filtering: BiFiltering (0 nearest, 1 forced, 2 PS2, 3 forced except
	// sprites).
	int half_pixel_offset = -1, round_sprite = -1, native_scaling = -1, texture_filtering = -1;
	// The game database's fix for TTT (GameIndex.yaml SCPS-56002 gsHWFixes alignSprite: 1). It
	// acts only on upscaled targets (GSRendererHW::CorrectSpriteCoverageForUpscale).
	bool align_sprite = true;
	// The pin's EstimateTextureRegion: a clamped draw from a texture of 512x512 or more (TTT's 2D
	// sprites use TW = TH = 1024) hashes only the rectangle its UVs reach, from (0, 0), instead
	// of all of local memory the TEX0 window covers, so the replacement names are stable and
	// the replacement images small. -1: on while textures_dir or dump_dir is set, else off.
	int estimate_region = -1;
	// Install the external draw (marker register) for native_push batches.
	bool native_chars = false;
	// The stage: the same register for stage_push streams.
	bool native_stage = false;
	// The stage on the GPU: streams may carry a StageGpuBatch (with native_stage; Metal only).
	bool native_stage_gpu = false;
	// The HUD: the same register for hud_push sprites.
	bool native_hud = false;
	// The glyphs' source: "game" (the UI page through the texture cache, as emulated), "bitmap"
	// (hud_font_dir/font.png: an upscaled copy of the 1024x240 font sheet, any factor) or "sdf"
	// (hud_font_dir/hudfont_sdf.png from tools/ttt_tex/hudfont.py: the traced or TTF outlines as
	// distances). hud_font_dir also holds hudfont_class.png and hudfont_palette.txt (the same tool).
	std::string hud_font = "game";
	std::string hud_font_dir;
	// The HUD squeezed for an anamorphic 16:9 picture (1 = off; 0.75 = 4:3 content in 16:9): every
	// element moves toward its anchor (left, right or the centre) and narrows by this factor.
	float hud_squeeze = 1.0f;
	// Present on the display's refresh (the pin's GSVSyncMode::FIFO: CAMetalLayer
	// displaySyncEnabled), as PCSX2 does with VSync on: each frame shows for whole refreshes. Off,
	// a frame is shown as soon as it is drawn and the compositor takes the latest at each refresh,
	// so frames finished unevenly are shown twice or never (judder at an average of 60 fps).
	// rt-boot sets it for a paced window. A window only; ignored without one.
	bool vsync = false;
	// Write the time each presented frame reached the display (CAMetalDrawable presentedTime,
	// seconds; 0 for a frame never shown) to this file at close (Metal; rt-boot --present-log).
	std::string present_log;
	// Record each VBLANK's way from vsync() to the display (FrameTiming; rt-boot --latency-*).
	bool frame_timing = false;
	// CAMetalLayer maximumDrawableCount (2 or 3; 0 keeps the layer's 3): with display sync a
	// finished frame waits behind every drawable already queued for the display (Metal; a
	// window only).
	uint32_t max_drawables = 0;
	// With rt-boot --render native: the pin takes nothing from the ring; the
	// tap (RingTap) is the only consumer and the native producers' batches, sprites and streams go
	// to it alone. The pin stays open (surfaceless) so --render can be compared with the same build.
	bool pin_off = false;
	// The present hooks (frame records, --present-log, the drawable count, frames_in_flight)
	// installed although the pin has no window: the tap presents in one (rt-boot --render native).
	bool present_hooks = false;
	// One line per VBLANK on the GS thread, written to this file (rt-boot --gs-profile): its busy
	// time and what it went to (the asset textures' lookups and swaps, the pack's synchronous
	// loads, replacement uploads, pipeline compiles, the native drawers, stage waits, GSvsync), and
	// the guest thread's time for the VBLANK and its wait for the GS thread. Columns: README.md section 2.9.
	std::string profile_path;
};

// One VBLANK's way through the GS thread to the display (HwOptions::frame_timing), seconds on
// std::chrono::steady_clock (time_since_epoch); 0 where the step did not happen.
struct FrameTiming {
	uint64_t vsync = 0;         // vsync()'s number, 1-based (HwStats::vsyncs after the call)
	double submit = 0;          // vsync() called (guest thread)
	double gs_begin = 0;        // the GS thread starts the VBLANK (GSvsync: merge, present)
	double drawable_begin = 0;  // nextDrawable called (the wait for a free drawable)
	double drawable_end = 0;    // nextDrawable returned
	double gs_end = 0;          // GSvsync returned: the present's command buffer committed
	double gpu_done = 0;        // that command buffer finished on the GPU (Metal GPUEndTime)
	double presented = 0;       // CAMetalDrawable presentedTime (0: never shown)
	bool presenting = false;    // the VBLANK presented a drawable
};

// The pin's replacement-texture counters (GSTextureReplacements): whether the replacement folder
// held any usable name, replacement textures in its cache, textures named by the dump mode.
struct TextureStats {
	bool indexed = false;
	uint32_t loaded = 0, dumped = 0;
};

// A second consumer of the GS thread's ring (rt_render; in the reference build beside the pin).
// Called on the GS thread, in ring order, after the pin took each command: the GIF packets
// (`index` as Transfer's: 1 PATH2, 2 PATH3, 3 PATH1 or re-packed writes), the privileged writes
// as the pin got them (after HwOptions::display_fbp), each VBLANK (after the pin's GSvsync) and
// asset note.
class RingTap {
public:
	virtual ~RingTap() = default;
	virtual void tap_packets(int index, const rt::gif::Qword* data, size_t qwords) = 0;
	virtual void tap_priv(uint32_t offset, uint64_t value) = 0;
	virtual void tap_vsync(uint32_t field) = 0;
	virtual void tap_asset(const AssetNote& n) { (void)n; }
	// The native producers' input, on the guest thread, as it is queued for the pin (also with
	// HwOptions::pin_off, when only the tap takes it). The tap draws them at their markers, which
	// reach it inside tap_packets.
	virtual void tap_native(std::shared_ptr<const NativeBatch> b) { (void)b; }
	virtual void tap_hud(const HudSprite& s) { (void)s; }
	virtual void tap_stage(std::shared_ptr<NativeStream> s) { (void)s; }
};

class NativeDraw;  // the GS-thread drawer (native_draw.h, internal)
class NativeHud;   // the GS-thread HUD drawer (native_hud.h, internal)
class AssetMap;    // the GS-thread asset map (asset_map.h, internal)

class PinGsHw final : public rt::gif::GsSink, public rt::gif::GsRawSink {
public:
	PinGsHw();
	~PinGsHw() override;
	PinGsHw(const PinGsHw&) = delete;
	PinGsHw& operator=(const PinGsHw&) = delete;

	// The build's device: "Metal" or "D3D11" ("none" without the pin).
	static const char* backend_name();
	// Whether this build has the pin's GS core (else only HwOptions::pin_off opens).
	static bool has_pin();

	// `native_window`: on macOS an NSView* (e.g. SDL_Metal_CreateView's) the device puts its
	// CAMetalLayer on; on Windows the HWND the D3D11 swap chain presents into; nullptr opens the
	// device surfaceless (tests). `shader_source`: Metal only, the flattened source
	// (default_shader_source(), RT_GS_HW_SHADERS at build time); D3D11 reads its HLSL from the
	// pin's resources folder. Opens on the caller's thread (the Metal device attaches its layer
	// on the main thread), then starts the GS thread. Returns false and sets error().
	bool open(void* native_window, uint32_t width, uint32_t height, const std::string& shader_source,
	          const HwOptions& opt = HwOptions{});
	void close();
	const std::string& error() const { return error_; }

	// Input. Raw mode (set_raw(true), rt_gif's GsRawSink output): GIF packets go to the pin's
	// own GIF parser (GSState::Transfer, one GIF path state per PATH) and decoded writes and
	// image chunks are ignored. Otherwise (the original seam, --gs-repack) decoded writes are
	// re-packed as A+D packets and image chunks as IMAGE packets. Privileged writes either way.
	void set_raw(bool on) { raw_ = on; }
	bool raw() const { return raw_; }
	void gs_raw(rt::gif::Path p, const rt::gif::Qword* data, size_t qwords) override;
	void gs_write(const rt::gif::GsWrite& w) override;
	void gs_image(rt::gif::Path p, const rt::gif::Qword* data, size_t qwords) override;
	void gs_packet_end(rt::gif::Path p) override;
	void gs_priv_write(uint32_t offset, uint64_t value) override;

	// One VBLANK: flushes pending writes, then GSvsync (the renderer draws and presents). In
	// threaded mode it is queued; the caller waits only when it is max_vsyncs_ahead ahead.
	void vsync(uint32_t field);
	// Waits until the GS thread has executed everything queued (no-op when synchronous).
	void sync();

	// The last presented picture (after the merge circuit and the deinterlacer) read back from
	// the GPU at the renderer's native size: R G B A bytes, row-major. False when nothing has
	// been presented yet. Slow (a sync and a download texture each call): --frames, --png.
	bool read_frame(uint32_t* width, uint32_t* height, std::vector<uint8_t>* rgba);
	// The device's GPU time (its own accounting: command buffer GPUStartTime..GPUEndTime on
	// Metal, timestamp queries on D3D11): gpu_ms() returns the milliseconds since the previous
	// call and resets them.
	void set_gpu_timing(bool on);
	double gpu_ms();
	// The GS thread's busy time (from the first command it finds until its ring is empty again,
	// waiting for stage workers included; not its spinning or sleeping), milliseconds since the
	// previous call (--trace-speed).
	double busy_ms() {
		const uint64_t n = busy_ns_.load(std::memory_order_relaxed);
		const double d = double(n - busy_last_ns_) * 1e-6;
		busy_last_ns_ = n;
		return d;
	}

	const HwStats& stats() const { return stats_; }
	// The GS thread's time executing commands (not waiting for them), seconds since open: its
	// load. Includes waits inside commands (a stage marker waiting for its workers).
	double busy_seconds() const { return double(busy_ns_.load(std::memory_order_relaxed)) * 1e-9; }

	// The fighters (HwOptions::native_chars): queue a batch for the markers of sequence `b->seq` (guest
	// thread, before the markers are sent). Returns false when the build has no native drawer.
	bool native_push(std::unique_ptr<NativeBatch> b);
	bool native_enabled() const { return chars_on_; }
	// The stage (HwOptions::native_stage): queue a stream for the marker of sequence `s->seq`
	// (guest thread, before the marker is sent). False when the option is off.
	bool stage_push(std::shared_ptr<NativeStream> s);
	bool stage_enabled() const { return stage_on_; }
	// HwOptions::native_stage_gpu: the drawer's compute kernels are compiled (on a thread of their
	// own after open; until then rt-boot keeps sending the workers' packets).
	bool stage_gpu_ready() const;
	StageStats stage_stats();  // syncs first
	// The HUD (HwOptions::native_hud): queue a sprite for the marker of sequence `s.seq`
	// (guest thread, before its packet is flushed). False when the option is off.
	bool hud_push(const HudSprite& s);
	bool hud_enabled() const { return hud_on_; }
	HudStats hud_stats();  // syncs first
	// Syncs first.
	NativeStats native_stats();
	// Syncs first (the counters belong to the GS thread).
	TextureStats texture_stats();
	// HwOptions::asset_textures_dir: an upload's data are from this asset (guest thread, after the
	// upload's last qword was handed over, before anything after it). No-op when off.
	void asset_note(const AssetNote& n);
	bool asset_enabled() const { return asset_ != nullptr; }
	AssetStats asset_stats();  // syncs first
	// HwOptions::hash_input: the hash so far (syncs first).
	uint64_t input_hash();

	// Output-resolution rendering (rt-boot --gs-scale auto): the presentation surface becomes
	// width x height device pixels (the window's drawable; 0 x 0 keeps it) and, when upscale > 0,
	// the internal resolution becomes upscale times the GS's (the pin's UpscaleMultiplier, changed
	// as its own settings change does: GSUpdateConfig; render targets are stretched to the new
	// scale at their next use, replacement textures and the hash cache are kept). Queued on the
	// GS thread in stream order, so it lands between two GS writes (guest thread).
	void set_output(uint32_t width, uint32_t height, float upscale);
	// The internal scale set last (open or set_output; guest thread).
	float upscale() const { return opt_.upscale; }
	// The internal scale that renders a picture of `lines` GS lines at `height` device pixels:
	// height / lines (fractional), at least 1, at most `max_scale`, and nudged up so that
	// int(lines * scale) == height (the pin truncates its merge size).
	static float output_scale(uint32_t height, uint32_t lines = 448, float max_scale = 16.0f);
	// HwOptions::frame_timing: the VBLANKs whose record is final (shown, never shown, or 0.25 s
	// past the GS thread with no presented callback yet), in order; each is returned once.
	std::vector<FrameTiming> take_frame_timings();
	// The VBLANKs on their way to the display (guest thread): vsync()s the GS thread has not run
	// yet plus presents not yet shown (or dropped) by the display; a window only (else the first).
	uint32_t frames_in_flight() const;

	// The flattened shader text from the build (empty when not configured).
	static std::string default_shader_source();

	// A second consumer of the ring (RingTap; set before open, or nullptr). The tap's own
	// calls on the GS thread, in stream order with the GS commands (guest thread; runs at once
	// when there is no GS thread).
	void set_tap(RingTap* t) { tap_ = t; }
	void call(std::function<void()> fn);
	// (GS thread, from the tap): while on, the pin's own native drawers (fighters, HUD) consume
	// their markers without drawing (the tap presents the frame; --render auto).
	void set_native_skip(bool on) { native_skip_ = on; }
	// The frame records (HwOptions::frame_timing) for a presenter outside the pin. On the GS
	// thread inside the tap's tap_vsync: the VBLANK being presented (0: none); from any thread: its
	// command buffer's GPU end (steady_clock seconds).
	static uint64_t presenting_frame();
	static void mark_gpu_done(uint64_t frame, double steady_s);
	// PI4: a presenter that follows its frames to the display itself (rt_render's D3D11 swap chain):
	// `step` 0 handed to it (the record then waits for the display), 1 Present called, 2 Present
	// returned (drawable_begin, drawable_end), 3 shown (presented), 4 never shown (rt::render::PresentStep).
	static void mark_present_step(uint64_t frame, int step, double steady_s);

private:
	enum Cmd : uint32_t { kXfer = 1, kPriv, kCsr, kVsync, kCall, kWrap, kExit, kAsset };
	struct Hdr {
		uint32_t cmd;
		uint32_t a;
		uint64_t b;
	};
	static_assert(sizeof(Hdr) == 16, "ring commands are qword aligned");

	// The core behind the ring (gs_hw.cpp: the pin; gs_hw_nopin.cpp: nothing, the tap alone).
	// open(): core_prepare before the present hooks, core_start after them; then the ring.
	bool core_prepare(void* native_window, uint32_t width, uint32_t height, const std::string& shader_source,
	                  const HwOptions& hw);
	bool core_start(void* native_window, const HwOptions& hw);
	void core_close();
	// The ring's commands (GS thread).
	void core_xfer(uint32_t index, const uint8_t* payload, uint32_t n);
	void core_csr(uint64_t value);
	void core_vsync(uint32_t field, uint64_t written);
	void core_asset(const AssetNote& n);

	void flush();
	void xfer(int index, const uint64_t* qwords, size_t n);  // n qwords (two words each)
	void submit(uint32_t cmd, uint32_t a, uint64_t b, const void* payload = nullptr, size_t bytes = 0);
	void execute(const Hdr& h, const uint8_t* payload);
	void run_thread();
	void wake_consumer(bool force);
	template <class Pred> void wait_producer(Pred pred, uint64_t* counter);

	std::vector<uint64_t> ad_;  // pending A+D pairs (value, address), after a tag slot
	std::vector<uint64_t> pkt_;
	alignas(64) uint8_t regs_[0x2000] = {};
	// The game's own PMODE, SMODE2, DISPFB1, DISPFB2 (HwOptions::display_fbp rewrites them).
	uint64_t game_display_[4] = {};
	unsigned game_display_seen_ = 0;  // bit per game_display_ entry the game has written
	bool open_ = false;
	bool raw_ = false;
	bool written_ = false;
	std::string error_;
	HwStats stats_;
	HwOptions opt_;
	uint64_t hash_ = 0;  // GS thread (or caller when synchronous)

	// The ring: positions grow monotonically; offset = position & (size - 1).
	uint8_t* ring_ = nullptr;
	size_t ring_size_ = 0;
	std::thread thread_;
	std::atomic<uint64_t> write_{0};  // published by the guest thread
	std::atomic<uint64_t> read_{0};   // executed by the GS thread
	std::atomic<uint64_t> vsyncs_done_{0};
	std::atomic<uint64_t> busy_ns_{0};  // cumulative (GS thread)
	uint64_t batch0_ns_ = 0;             // the current busy stretch's start (GS thread)
	// HwOptions::profile_path (GS thread; the guest's times per VBLANK in slots of 1024).
	struct Profile;
	Profile* prof_ = nullptr;
	void profile_vsync(double gsvsync_ms);
	std::atomic<double> guest_ms_[1024] = {};
	std::atomic<double> guest_wait_ms_[1024] = {};
	std::chrono::steady_clock::time_point guest_last_{};
	uint64_t busy_last_ns_ = 0;          // busy_ms()'s previous reading (one caller thread)
	std::atomic<bool> consumer_sleeping_{false};
	std::atomic<bool> producer_waiting_{false};
	uint64_t unwoken_ = 0;  // bytes published since the last wake (guest thread)
	std::mutex m_;
	std::condition_variable cv_consumer_, cv_producer_;
	RingTap* tap_ = nullptr;
	bool chars_on_ = false, hud_on_ = false;  // native_enabled(), hud_enabled()
	bool native_skip_ = false;  // (GS thread)
	NativeDraw* native_ = nullptr;
	NativeHud* hud_ = nullptr;  // the HUD
	AssetMap* asset_ = nullptr;  // HwOptions::asset_textures_dir
	// The stage: streams in sequence order (guest thread pushes, GS thread pops).
	static void marker(void* user, GSState* gs, uint64_t value);
	void stage_marker(GSState* gs, uint64_t value);
	bool stage_on_ = false;
	bool stage_gpu_ = false;  // HwOptions::native_stage_gpu with a drawer
	std::vector<std::pair<uint32_t, std::shared_ptr<const StageGpuBatch>>> stage_compute_;  // (GS thread)
	std::mutex stage_m_;
	std::deque<std::shared_ptr<NativeStream>> stage_q_;
	StageStats stage_st_;  // GS thread
};

// The name the Metal-only first version had (rt-boot, the tests).
using PinGsMetal = PinGsHw;

}  // namespace rt::gs
