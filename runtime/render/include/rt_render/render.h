// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_render: our own renderer for TTT's GS stream (README.md).
//
// The Renderer takes the GS stream in either form, GIF packets per PATH (the packet front end,
// frontend.h) or decoded register writes and IMAGE chunks (an rt::gif::GsSink), and draws it on
// a GPU backend (Metal; a null backend that only counts, for builds and tests without a GPU):
//   - a CPU shadow of the GS local memory (rt_gs_mem: SoftGs's memory, transfer and CLUT code)
//     takes every transfer and serves texture decoding and CLUT loads; nothing is rendered into it;
//   - logical render targets keyed by (FBP, FBW, PSM) at the output scale, depth as a colour
//     attachment holding the integer Z (the whole pixel pipeline runs in the fragment shader with
//     programmable blending, in the order of SoftGs and ARMSX2's GSDrawScanline);
//   - a texture cache of index textures (the indexed modes) and raw colour textures decoded from
//     the shadow memory, invalidated exactly by the memory's page write stamps, with the palette
//     resolved per draw; a texture inside a render target samples the target (feedback);
//   - the presenter: the display registers, TTT's 448-line frame (FBP 0) shown progressively
//     where the game displays its 224-line filtered copy (FBP 0x8c, which is not drawn), field
//     mode by SMODE2, the output size and a 4:3 picture;
//   - refusals: GS state outside the supported subset is not drawn, and counted
//     per scene key with the reason.
//
// Threads: one owner thread makes every call (rt-boot: rt_gs_hw's GS thread, which hands the ring
// to the Renderer as a second consumer; the offline tool: its main thread).
#pragma once

#include <cstdint>
#include <cstdio>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "rt_gif/gif.h"
#include "rt_gs/local_memory.h"
#include "rt_render/frontend.h"
#include "rt_render/ui_vertex.h"

namespace rt::render {

class Backend;
class PacketFrontEnd;

// Where the presenting side's time goes, cumulative nanoseconds since the renderer opened (any
// thread may read; Renderer::backend_times). rt-boot's --trace-speed prints them per 100 VBLANKs.
struct BackendTimes {
	// The GPU's time for the frames it finished (Metal: each command buffer's GPUStartTime to
	// GPUEndTime; D3D11: timestamp queries around each frame's commands, read back a few frames
	// later without waiting). While the GPU waits for commands inside a frame (a CPU-bound frame)
	// the D3D11 span includes those waits. D3D11 also: the GPU's idle time between two timed frames
	// in a row (the end of one to the start of the next; about 0 when the GPU is the limit).
	uint64_t gpu_ns = 0, gpu_frames = 0, gpu_idle_ns = 0;
	// The renderer's thread (the GS thread) blocked handing a frame to the render thread
	// (backend_queue.cpp: two frames already waiting).
	uint64_t submit_wait_ns = 0;
	// The render thread (backend_queue.cpp): executing the frames' commands (the driver's calls),
	// the present call itself (D3D11: Present; Metal: nextDrawable), waiting for work.
	uint64_t exec_ns = 0, present_ns = 0, idle_ns = 0;
};

struct Options {
	// The backend: "gpu" (the platform's: Metal on Apple, D3D11 on Windows), "metal", "d3d11" or
	// "null" (no GPU: draws are counted, frames read black).
	std::string backend = "gpu";
	// Render targets are (FBW * 64 * scale_x) x (height * scale_y) pixels.
	float scale_x = 1.0f, scale_y = 1.0f;
	// TTT's display copy: draws into this FBP are not drawn and the
	// presenter shows FBP present_fbp while the game displays it. -1: off.
	int copy_fbp = 0x8c;
	int present_fbp = 0;
	// Present on the display's refresh (CAMetalLayer displaySyncEnabled; a layer only).
	bool vsync = false;
	// The layer given to open() is a parent: the renderer adds a layer of its own on top of it,
	// shown while it presents and hidden otherwise (rt-boot --render auto over the reference build's layer).
	bool overlay = false;
	// R2: replacement images by asset (rt-boot --gs-asset-textures; asset_pack.h): the folder, its
	// decoding threads (0: 3), the bytes of images uploaded to the GPU per VBLANK (a texture over
	// the budget is drawn native for a frame), and how long a VBLANK may wait in all for a 2D image
	// being decoded (a picture drawn once and kept, like the VS screen's portraits). Empty: off.
	std::string asset_dir;
	int asset_workers = 0;
	size_t asset_upload_bytes = size_t(64) << 20;
	double asset_wait_ms = 20.0;
	// The 2D images (the pack's kinds.tsv) decoded in the background from open() on, up to this
	// many MB of decoded RGBA8 (held as GPU textures until drawn), by file and offset
	// (AssetPack::prefetch_2d). 0: none.
	uint32_t asset_prefetch_mb = 1536;
	// R4: the HUD text's glyphs from a font source of our own (rt-boot --hud-font, --hud-font-dir;
	// the reference build's drawer native_hud_metal.mm): "game" (the UI page's texels), "bitmap" (DIR/font.png,
	// an upscaled copy of the 1024x240 sheet; DIR/font_map.png recolours) or "sdf"
	// (DIR/hudfont_sdf.png and .json); DIR also holds hudfont_class.png and hudfont_palette.txt.
	std::string hud_font = "game";
	std::string hud_font_dir;
	// R6b: above scale 1 the shaders are compiled with fast math (IEEE division and rounding
	// relaxed: a third of the fight's GPU time at 5.625), so pixels may differ from R6's by a level;
	// true keeps R6's path (rt-boot --render-exact, or RT_RENDER_EXACT_SCALED=1). Scale 1 is
	// always exact (its own library without fast math).
	bool exact_scaled = false;
	// R7b: the backend's calls recorded and executed on a render thread of their own
	// (backend_queue.cpp), so the GS thread spends no time in the driver. D3D11 always does
	// (RT_RENDER_D3D11_SYNC=1: not); true queues the other backends too (tests).
	bool queued = false;
};

// The 4:3 picture's scale for an output of width x height pixels (the largest 4:3 rectangle in
// it): the targets' scale in x and y. whole (rt-boot --gs-scale auto): the smaller of the two
// rounded down to a whole number, the same in x and y; the presenter stretches the rest. A
// fractional scale costs more GPU time than the next whole one above it on D3D11 (the order
// buffer). Not whole (--gs-scale auto-exact): the
// picture 1:1 on the display.
void auto_scale(uint32_t width, uint32_t height, float* scale_x, float* scale_y, bool whole = true);

// A picture read back (RGBA8, row-major, alpha 0xff).
struct Frame {
	uint32_t width = 0, height = 0;
	std::vector<uint8_t> rgba;
};

struct Stats {
	uint64_t writes = 0, prims = 0, triangles = 0, sprites = 0, draws = 0, vertices = 0;
	uint64_t dropped_copy = 0;      // primitives into the display copy (Options::copy_fbp)
	uint64_t refused_prims = 0;     // primitives not drawn (refusals)
	uint64_t targets = 0, targets_dropped = 0, target_grows = 0, target_updates = 0, feedback_copies = 0;
	uint64_t feedback_reused = 0;
	uint64_t target_trims = 0;  // R4: targets ended before an upload past their drawn rows
	uint64_t target_fits = 0;   // R4: textures made larger to match the other attachment of a pass
	uint64_t setup_reused = 0;  // R4: triangles drawn with the last triangle's set-up  // R4: above 1x, draws that sampled the last copy again (core.cpp texture())
	uint64_t tex_decodes = 0, tex_hits = 0, tex_from_target = 0, tex_bytes = 0, tex_evictions = 0;
	uint64_t clut_loads = 0, transfers = 0, image_qwords = 0, local_copies = 0, asset_notes = 0, asset_textures = 0;
	uint64_t vsyncs = 0, presents = 0;
	uint64_t movie_frames = 0;  // VBLANKs that showed a movie's progressive frame (R3)
	double tex_ms = 0;  // CPU time decoding textures
	uint64_t tex_same = 0;  // textures whose memory was written again with the same texels (not decoded)
	uint64_t tex_rgba = 0;  // R4: indexed textures' colours made under a palette (above scale 1)
	uint64_t tex_tile_updates = 0, tex_tiles = 0;  // large windows brought up to date by their changed page tiles
	// The most texture work (decoding, tile updates) in one VBLANK, which, and the VBLANKs over 8 ms.
	double tex_frame_max_ms = 0;
	uint64_t tex_frame_max_vsync = 0, tex_frames_over_8ms = 0;
	// R2: the native producers' markers, their draws and primitives.
	uint64_t markers = 0, skinned_draws = 0, skinned_tris = 0, ext_sprites = 0;
	uint64_t font_glyphs = 0;  // R4: HUD glyphs drawn from the font source (Options::hud_font)
	// R2: replacements. Assets noted with an image in the pack, found stale (overwritten since);
	// primitives drawn with an image, drawn native while their image was on its way, sprites whose
	// UV rectangle reached past the image's piece (the rest of it native); images uploaded, MB;
	// GS-thread time in this work (all, the most in one VBLANK and which, VBLANKs over 8 ms).
	uint64_t assets = 0, assets_stale = 0, rep_prims = 0, rep_pending = 0, rep_spans = 0, rep_no_palette = 0,
	         rep_images = 0, rep_waits = 0;
	// The 2D images' first requests, and those of them ready then (AssetPack::prefetch_2d).
	uint64_t rep_2d_first = 0, rep_2d_ready = 0;
	double rep_mb = 0, asset_ms = 0, asset_frame_max_ms = 0, rep_wait_ms = 0;
	double asset_note_ms = 0, asset_upload_ms = 0;  // of asset_ms: notes and transfers' blocks, image uploads
	uint64_t asset_frame_max_vsync = 0, asset_frames_over_8ms = 0;
};

// A note that a host->local upload came from a file asset (rt-boot's asset_track.h; the same
// fields as rt::gs::AssetNote of rt_gs_hw).
struct AssetNote {
	uint32_t dbp = 0, dbw = 0, dpsm = 0, dsax = 0, dsay = 0, w = 0, h = 0;
	int32_t file = -1;
	uint32_t offset = 0;
};

// R2: native producers ("semantic producers"). A run of a fighter's skinned
// triangles (rt_native/chars_gpu.h: the list's static arrays, the batch's bones and its pass
// constants), drawn as the triangles of a strip with the GS state the stream left.
struct SkinRun {
	const void* model = nullptr;  // the list's identity (GpuList*)
	uint64_t model_key = 0;       // GpuList::key (a list rebuilt at the same address differs)
	const void* verts = nullptr;
	size_t verts_bytes = 0;
	const void* tris = nullptr;
	size_t tris_bytes = 0;
	const void* strips = nullptr;
	size_t strips_bytes = 0;
	const void* batch = nullptr;  // the batch's identity (its bones are uploaded once)
	const float* bones = nullptr;
	size_t bone_floats = 0;
	const float* pass = nullptr;  // GpuPass, 56 floats
	uint32_t first_tri = 0, tris_n = 0;
	bool adc = false;  // GpuPass::q1.w bit 15: drop triangles outside the guard band
};
// A sprite of the native HUD (rt_gs_hw's HudSprite): XYZ2 and UV of both corners (12.4), Z, RGBA.
// R4: `glyph` marks a glyph of the HUD's text (drawn from Options::hud_font when that is not "game").
struct ExtSprite {
	int32_t x0 = 0, y0 = 0, x1 = 0, y1 = 0;
	int32_t u0 = 0, v0 = 0, u1 = 0, v1 = 0;
	uint32_t z = 0, rgba = 0;
	bool glyph = false;
};
// R2: the presenter's frame records (rt-boot's latency probe and --pace display): `frame` is
// called at each VBLANK that presents (0: no record), `gpu_done` when that frame's commands have
// finished on the GPU (any thread; steady_clock seconds).
// PI4: `present_step` (optional) at a frame's steps on its way to the display (PresentStep;
// steady_clock seconds, 0: unknown): handed to the presenter (the GS thread, at once), the
// swap chain's Present called and returned, and when the display showed it or never did (D3D11:
// the swap chain's frame statistics; Metal's drawables are followed by rt_gs_hw's own hooks).
enum PresentStep : int { kPresentHanded, kPresentCall, kPresentReturned, kPresentShown, kPresentNeverShown };
struct PresentHook {
	std::function<uint64_t()> frame;
	std::function<void(uint64_t, double)> gpu_done;
	std::function<void(uint64_t, int, double)> present_step;
};

class Renderer final : public rt::gif::GsSink, public PackedVertexSink {
public:
	Renderer();
	~Renderer() override;
	Renderer(const Renderer&) = delete;
	Renderer& operator=(const Renderer&) = delete;

	// `layer`: a CAMetalLayer* the presenter draws into, or nullptr (offscreen: frames are only
	// read back). False with *err when the backend cannot open (no GPU, a build without it).
	bool open(const Options& opt, void* layer, std::string* err);
	void close();
	bool is_open() const { return backend_ != nullptr; }
	const Options& options() const { return opt_; }

	// ---- input ----
	// GIF packets of one path as the GIF moved them (`index` 1 PATH2, 2 PATH3, 3 PATH1 or any
	// other packet: the numbering of rt_gs_hw's ring), through the packet front end.
	void packets(int index, const rt::gif::Qword* data, size_t qwords);
	// Decoded writes (rt::gif::GsSink).
	void gs_write(const rt::gif::GsWrite& w) override;
	void gs_image(rt::gif::Path p, const rt::gif::Qword* data, size_t qwords) override;
	void gs_priv_write(uint32_t offset, uint64_t value) override;
	// R7b: whole PACKED loops of vertex registers from the packet front end (PackedVertexSink).
	void gs_packed_vertices(const rt::gif::GifTag& tag, const rt::gif::Qword* data, uint32_t loops, uint32_t& q_latch) override;
	// One VBLANK: the frame is finished (presented when a layer is attached and presenting).
	void vsync(uint32_t field);
	// Whether vsync() shows the picture (default true); off, the frame is drawn and submitted but
	// not shown (and an overlay layer is hidden).
	void set_presenting(bool on) { presenting_ = on; }
	bool presenting() const { return presenting_; }
	void asset_note(const AssetNote& n);
	// The scene key refusals are counted under (rt-boot: scene id | substate << 8 | movie << 16).
	void set_scene(uint32_t key) {
		if (key != scene_) scene_since_ = stats_.vsyncs;
		scene_ = key;
	}

	// ---- R2: native producers ----
	// Called at each marker write (register 0x7e) the stream carries, in stream order, with the GS
	// state it left; the handler draws through draw_skinned / draw_sprites or hands packets to
	// packets() (a stage stream). Without a handler markers are refused.
	void set_marker_handler(std::function<void(uint64_t value)> fn) { marker_ = std::move(fn); }
	void draw_skinned(const SkinRun& r);
	void draw_sprites(const ExtSprite* s, size_t n);
	void set_present_hook(PresentHook h);
	// PI4 fix: each presented frame shown for `n` refreshes (D3D11's sync interval; 0: the newest
	// at the next refresh). rt-boot's display pacing at 2+ refreshes per VBLANK.
	void set_sync_interval(int n);
	// PI4 fix: the next VBLANK's frame is drawn but not shown (a frame queued for the display leaves).
	void skip_next_present();

	// ---- O3 phase B: the lobby's overlay (UiVertex) ----
	// The UI font's atlas (tools/ui_font_atlas.py's uifont.png); false with *err when unreadable.
	bool set_ui_font(const std::string& png, std::string* err);
	// The overlay drawn over every picture presented from now on (null or empty: none).
	void set_ui(std::shared_ptr<const UiList> ui) { ui_ = std::move(ui); }
	// A frame of the overlay alone, outside the VBLANKs (the lobby before the game boots, or after
	// a match): over black, or with `picture` over the last picture the presenter showed.
	void present_ui(bool picture);
	// The window as the presenter shows it, w x h pixels, with the overlay (screenshots); false
	// where the backend cannot read back.
	bool read_screen(uint32_t w, uint32_t h, bool picture, Frame* f);

	// Offline: replace the shadow memory (a capture's vram_begin.bin); drops every target, so the
	// next draws start from the memory's contents.
	void load_memory(const uint8_t* bytes);
	// Offline: the GS register state at the start (a capture's kState records, as writes that
	// must not draw or load a CLUT).
	void set_register(uint8_t reg, uint64_t value);

	// ---- output ----
	// The output surface (drawable) size in pixels and the target scale; targets are re-created
	// at the new scale from their current pictures (stretched once).
	void set_output(uint32_t width, uint32_t height, float scale_x, float scale_y);
	// The picture the presenter shows (at the target scale), read back after the GPU finished.
	bool read_frame(Frame* f);
	// A render target's picture (offline checks): the target holding (fbp, fbw, psm), w x h GS
	// pixels from its origin, at the target scale. False when there is no such target.
	bool read_target(uint32_t fbp, uint32_t fbw, uint32_t psm, uint32_t w, uint32_t h, Frame* f);

	const Stats& stats() const { return stats_; }
	// The backend's time split (zeros before open or where the backend cannot tell).
	BackendTimes backend_times() const;
	// Refusals per scene key: reason -> primitives (or events).
	const std::map<uint32_t, std::map<std::string, uint64_t>>& refusals() const { return refusals_; }
	uint64_t refusal_total() const;
	void print_stats(std::FILE* f) const;
	// The open backend's name ("metal", "d3d11", "null"; "none" before open).
	const char* backend_name() const;
	const rt::gs::LocalMemory& memory() const { return mem_; }

	struct Impl;  // src/core.cpp (internal)

private:
	friend struct Impl;
	Options opt_;
	std::unique_ptr<Backend> backend_;
	std::unique_ptr<PacketFrontEnd> front_;
	std::unique_ptr<Impl> impl_;
	rt::gs::LocalMemory mem_;
	Stats stats_;
	std::map<uint32_t, std::map<std::string, uint64_t>> refusals_;
	uint32_t scene_ = 0;
	uint64_t scene_since_ = 0;  // the VBLANK the scene key last changed
	bool presenting_ = true;
	std::function<void(uint64_t)> marker_;
	PresentHook hook_;
	std::shared_ptr<const UiList> ui_;
	int ui_atlas_ = 0;
};

}  // namespace rt::render
