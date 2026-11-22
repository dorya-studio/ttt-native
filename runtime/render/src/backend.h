// SPDX-License-Identifier: GPL-3.0-or-later
//
// The backend boundary of rt_render: textures, ordered uploads and copies,
// draws with one uniform block, present, readback. Metal (backend_metal.mm) and, R7, D3D11
// (backend_d3d11.cpp); the null backend (backend_null.cpp) only counts.
//
// Every call is made on the renderer's thread, in stream order; work is executed by the GPU in
// that order. Texture ids are small integers owned by the caller (0 is never a texture).
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "rt_render/render.h"

namespace rt::render {

// RGBA8: normalized and sampled with the hardware's filter (replacement images, R2).
enum class TexFmt : uint8_t { R8U, R32U, RGBA8U, RGBA8 };

struct Rect {
	int32_t x = 0, y = 0, w = 0, h = 0;
};

// One vertex as the vertex stage reads it: its position in target pixels (framebuffer
// coordinates: the GS position + 0.5, times the scale). Everything else comes from the
// triangle's record.
struct GpuVertex {
	float x = 0, y = 0;
};
static_assert(sizeof(GpuVertex) == 8, "GpuVertex layout");

// One triangle as the fragment stage reads it ([[primitive_id]]; the MSL struct TriRec, scalars
// only). A GS triangle: its vertices sorted by (y, x) as SoftGs interpolates them; the fragment
// computes SoftGs's barycentric numerators in 64-bit integers from the pixel's GS position, so
// colour, Z, fog and UV are exact (S, T, Q in float). A sprite's two triangles carry the sprite
// (a, b; colour, Z and fog of b) and the texture coordinate is SoftGs's per-pixel expression.
struct TriRec {
	// kGlyph (R4): a HUD text glyph drawn from the font source of DrawU::font (rt-boot --hud-font).
	enum Misc : uint32_t { kSprite = 1, kColFlat = 2, kZConst = 4, kFogConst = 8, kZFloat = 16, kGlyph = 32 };
	int32_t ax = 0, ay = 0, bx = 0, by = 0, cx = 0, cy = 0;  // 12.4 window coordinates (+ the target offset)
	uint32_t za = 0, zb = 0, zc = 0;
	uint32_t ca = 0, cb = 0, cc = 0;  // RGBA
	uint32_t fog = 0;                 // a | b << 8 | c << 16
	int32_t ua = 0, va = 0, ub = 0, vb = 0, uc = 0, vc = 0;  // UV in 12.4
	float sa = 0, ta = 0, qa = 1, sb = 0, tb = 0, qb = 1, sc = 0, tc = 0, qc = 1;  // sprites: S/Q, T/Q, 1
	uint32_t misc = 0;
	uint32_t flat_rgba = 0;
	uint32_t rep = 0;  // the replacement slot the primitive samples (1-based; 0: the native texture)
	uint32_t pad1 = 0;
};
static_assert(sizeof(TriRec) == 128, "TriRec layout");

// R4: above scale 1 a vertex carries its attributes for the hardware's interpolation (the MSL
// struct FastVtx): position in target pixels, Z, fog, S/T/Q (FST draws: U/16, V/16, 1; a sprite's
// corners: S/Q, T/Q, 1), RGBA, and the primitive's TriRec::kGlyph flag | replacement slot << 8.
// An FST sprite's texel rectangle (clamp_u, clamp_v: the smaller | the larger << 16, in the GS's
// 1/16 texels; clamp_on 1): the fragment never samples before it (expand_prim).
struct FastVtx {
	float x = 0, y = 0, z = 0, fog = 0;
	float s = 0, t = 0, q = 1;
	uint32_t rgba = 0;
	uint32_t misc = 0, clamp_u = 0, clamp_v = 0, clamp_on = 0;
};
static_assert(sizeof(FastVtx) == 48, "FastVtx layout");

// The pixel pipeline's state of one draw (the MSL struct DrawU; 4-byte scalars only).
struct DrawU {
	enum Flag : uint32_t {
		kTme = 1u << 0, kFst = 1u << 1, kFge = 1u << 2, kAbe = 1u << 3, kPabe = 1u << 4, kColclamp = 1u << 5,
		kFba = 1u << 6, kAte = 1u << 8, kZte = 1u << 9, kZmsk = 1u << 10, kBilinear = 1u << 11, kTcc = 1u << 12,
		// R4, above scale 1: an indexed texture sampled from its colours under the draw's palette
		// (DrawCall::rgba, filtered by the hardware) instead of the indices and the palette.
		kRgba = 1u << 13,
		// R4: the draw has HUD glyphs from the font source (font != 0) / primitives with a
		// replacement image (set by the renderer when it submits); without them the shader variant
		// leaves those paths out (their code, inlined, cost every pixel registers and time).
		kFont = 1u << 14, kRep = 1u << 15,
	};
	// tex_kind: what the texture slot holds.
	enum Kind : uint32_t { kNone = 0, kIndex = 1, kRaw32 = 2, kRaw24 = 3, kRaw16 = 4, kTarget32 = 5, kTarget24 = 6, kTarget16 = 7 };
	uint32_t flags = 0;
	uint32_t fpsm = 0;  // 0 CT32, 1 CT24, 2 CT16/16S
	uint32_t fbmsk = 0, zmax = 0;
	uint32_t atst = 0, aref = 0, afail = 0, ztst = 0;
	uint32_t ba = 0, bb = 0, bc = 0, bd = 0;
	uint32_t bfix = 0, fogcol = 0, tfx = 0, tex_kind = 0;
	uint32_t ta0 = 0, ta1 = 0, aem = 0, tw = 1;
	uint32_t th = 1, wms = 0, wmt = 0, minu = 0;
	uint32_t maxu = 0, minv = 0, maxv = 0, rx = 0;  // rx, ry: the decoded rectangle's origin (texels), or the target offset
	uint32_t ry = 0, rw = 1, rh = 1, rep = 0;  // rep: a skinned draw's replacement slot (TriRec::rep)
	float scale_x = 1, scale_y = 1, tsx = 1, tsy = 1;  // the draw target's scale; the source target's
	// R4: the HUD font (rt-boot --hud-font, Backend::set_font) for the draw's glyphs (TriRec::kGlyph):
	// 0 the texture, 1 bitmap, 2 sdf of the sheet's shapes, 3 sdf of other shapes (a TTF); font_own:
	// the CLUT is the sheet's own (the bitmap's colours); font_mapped: font_map.png recolours.
	uint32_t font = 0, font_own = 0, font_mapped = 0;
	float font_spread = 0;
};
static_assert(sizeof(DrawU) == 160, "DrawU layout");

// A replacement image's place (R2): the rectangle of the draw's texture
// window (native texels, x1 and y1 exclusive) its image covers. Texels outside it are the native
// texture's.
struct RepRect {
	float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
};
static_assert(sizeof(RepRect) == 16, "RepRect layout");
constexpr int kMaxReps = 8;

// A skinned draw (N12a fighters, rt_native/chars_gpu.h): the triangles are made on the GPU from
// a list's static arrays, the batch's bones and the pass constants (the vertex stage of
// native_draw_metal.mm's vs_gpu, with the GS's 12.4 positions and SoftGs's triangle records).
struct SkinDraw {
	const void* model = nullptr;  // the list's identity (its buffers are kept by the backend)
	uint64_t model_key = 0;
	const void* verts = nullptr;  // GpuVertex[] (160 bytes each)
	size_t verts_bytes = 0;
	const void* tris = nullptr;   // GpuTri[] (16 bytes each)
	size_t tris_bytes = 0;
	const void* strips = nullptr; // GpuStrip[] (16 bytes each)
	size_t strips_bytes = 0;
	const void* batch = nullptr;  // the batch's identity (its bones are uploaded once per frame)
	const float* bones = nullptr;
	size_t bone_floats = 0;
	const float* pass = nullptr;  // GpuPass (56 floats)
	uint32_t first_tri = 0, tris_n = 0;
	uint32_t adc = 0;       // drop triangles with a vertex outside the guard band
	uint32_t quantize = 1;  // positions in 1/16 steps (1x); else the float positions draw the edges
	uint32_t iip = 1;
	int32_t ofx = 0, ofy = 0, yoff16 = 0;  // XYOFFSET (12.4) and the target row offset (12.4)
};

// R7b: above scale 1, a primitive as the GS gave it (its vertices with XYOFFSET applied), made into
// FastVtx by DrawCall::expand where the backend draws it (the queue's render thread) instead of
// on the GS thread. The same arithmetic either way (core.cpp expand_prims).
struct RawVtx {
	int32_t x = 0, y = 0;  // 12.4 window coordinates (XYOFFSET applied)
	uint32_t z = 0, rgba = 0, fog = 0;
	float s = 0, t = 0, q = 1;
	int32_t u = 0, v = 0;
};
struct RawPrim {
	RawVtx v[3];  // a sprite uses two
	int32_t yoff16 = 0;
	uint32_t misc = 0;  // FastVtx::misc
	uint8_t sprite = 0, fst = 0, iip = 0, pad = 0;
};
using ExpandFn = void (*)(const RawPrim* p, size_t n, float scale_x, float scale_y, std::vector<FastVtx>& out);

struct DrawCall {
	int color = 0, depth = 0;  // target textures (RGBA8U, R32U)
	int src = 0;               // texture (0: none)
	int rep_tex[kMaxReps] = {};       // replacement images (RGBA8) by slot
	RepRect rep_rect[kMaxReps] = {};
	const SkinDraw* skin = nullptr;   // a skinned draw (v and tris unused)
	Rect scissor;              // target pixels
	DrawU u;
	const uint32_t* palette = nullptr;  // 256 entries when u.tex_kind == kIndex
	const GpuVertex* v = nullptr;
	uint32_t nv = 0;  // triangle list: 3 * the records
	const TriRec* tris = nullptr;
	const FastVtx* fv = nullptr;  // R4: above scale 1, the vertices with their attributes (v, tris unused)
	int rgba = 0;                 // R4: DrawU::kRgba's texture (RGBA8)
	// R7b: with Backend::takes_raw, above scale 1 the primitives (nraw; nv is the vertices they
	// make) and the function that makes their FastVtx at scale raw_sx, raw_sy (fv unused).
	const RawPrim* raw = nullptr;
	uint32_t nraw = 0;
	ExpandFn expand = nullptr;
	float raw_sx = 1, raw_sy = 1;
};

// The presenter's request: a rectangle of a target shown as the 4:3 picture.
struct PresentDesc {
	int src = 0;
	Rect rect;               // target pixels
	bool line_double = false;  // field mode: each source line twice
	bool show = true;          // false: submit the frame, show nothing (an overlay layer hides)
	uint64_t frame_id = 0;     // passed to the GPU-done hook (0: no hook call)
	bool packed32 = false;     // src is R32U holding CT32 texels (a movie frame, movie.h), not RGBA8U
	// O3 phase B: the overlay drawn over the picture (or over black when src is 0) and its atlas
	// (an RGBA8 image from make_image/adopt_image; 0: none).
	std::shared_ptr<const UiList> ui;
	int ui_atlas = 0;
	bool screen = false;  // read_picture: as the window shows it (the 4:3 picture centred, the overlay)
};

class Backend {
public:
	virtual ~Backend() = default;
	// `layer`: the CAMetalLayer to present into, or with `overlay` a parent layer to add one to.
	virtual bool open(void* layer, bool vsync, bool overlay, std::string* err) = 0;
	virtual const char* name() const = 0;
	// A new texture with `data` (row_bytes per row; null: zeros) as its contents; render targets
	// (RGBA8U colour, R32U depth) may be drawn into.
	virtual int create_texture(uint32_t w, uint32_t h, TexFmt f, bool target, const void* data, size_t row_bytes) = 0;
	virtual void release_texture(int id) = 0;
	// A depth attachment for draws without Z: its contents are never kept (Metal: memoryless).
	virtual int create_scratch_depth(uint32_t w, uint32_t h) { return create_texture(w, h, TexFmt::R32U, true, nullptr, 0); }
	// Ordered after everything submitted before: contents of a rectangle, a copy between textures
	// of one format (src rectangle to dst at dx, dy), a whole-texture stretch (nearest).
	virtual void update_texture(int id, Rect r, const void* data, size_t row_bytes) = 0;
	virtual void copy_texture(int dst, int src, Rect r, int dx, int dy) = 0;
	virtual void stretch_texture(int dst, int src) = 0;
	virtual void draw(const DrawCall& d) = 0;
	// R7b: a draw whose vertices (d.fv) are `fv`'s; the backend may take the vector's contents
	// (the queue swaps it with an empty one it recycles) instead of copying them. The caller clears
	// `fv` after.
	virtual void draw_fv(DrawCall& d, std::vector<FastVtx>& fv) {
		d.fv = fv.data();
		d.nv = uint32_t(fv.size());
		draw(d);
	}
	// R7b: whether draws may come as raw primitives (draw_raw; the queue: expanded on its render
	// thread). The caller clears `prims` after.
	virtual bool takes_raw() const { return false; }
	virtual void draw_raw(DrawCall& d, std::vector<RawPrim>& prims) {
		std::vector<FastVtx> fv;
		d.expand(prims.data(), prims.size(), d.raw_sx, d.raw_sy, fv);
		d.raw = nullptr;
		d.fv = fv.data();
		d.nv = uint32_t(fv.size());
		draw(d);
	}
	// The caller's raw-primitive vector is full (size == capacity) and about to grow: a backend may
	// give it a larger vector holding the same primitives (the queue: one it kept from an executed big
	// draw), so a big batch does not grow by doubling from a small one again.
	virtual void grow_raw(std::vector<RawPrim>& prims) { (void)prims; }
	// The frame's end: shows `p` on the layer (if any) and submits the work.
	virtual void present(const PresentDesc& p) = 0;
	virtual void set_drawable_size(uint32_t w, uint32_t h) = 0;
	// Waits for everything submitted, then copies a rectangle out (bytes per texel of its format).
	virtual bool read_texture(int id, Rect r, std::vector<uint8_t>* out) = 0;
	// R2: a replacement image's texture (RGBA8) made on any thread (the pack's decoding workers),
	// then taken into the texture table on the renderer's thread.
	virtual std::shared_ptr<void> make_image(uint32_t w, uint32_t h, const void* rgba) = 0;
	virtual int adopt_image(const std::shared_ptr<void>& img) = 0;
	// R2: called (any thread) when a frame presented with PresentDesc::frame_id has finished on the
	// GPU, with its end in steady_clock seconds.
	virtual void set_gpu_done(std::function<void(uint64_t, double)> fn) { (void)fn; }
	// PI4: called (any thread) at a frame's present steps (PresentStep; PresentDesc::frame_id),
	// steady_clock seconds (0: unknown). Backends that cannot tell (Metal's drawables are followed
	// by rt_gs_hw's hooks instead) never call it.
	virtual void set_present_step(std::function<void(uint64_t, int, double)> fn) { (void)fn; }
	// PI4 fix: show each presented frame for `n` refreshes (DXGI sync interval; 0: the newest frame at
	// the next refresh, as before). Only a paced window's presenter uses it (D3D11).
	virtual void set_sync_interval(int n) { (void)n; }
	// PI4 fix: the next present submits its work but does not show (a frame left out so one queued
	// for the display leaves; rt-boot's display pacer asks for it).
	virtual void skip_next_present() {}
	// Whether it does (set at open; read from the renderer's thread).
	virtual bool reports_present_steps() const { return false; }
	// Where a frame's time goes (cumulative since open; any thread may read; BackendTimes in
	// rt_render/render.h). Backends fill what they can tell; the rest stays 0.
	virtual void times(BackendTimes* t) const { (void)t; }
	// The picture `p` as the presenter draws it, scaled to w x h (RGBA8), read back after the GPU
	// finished; false where the backend cannot (the null backend).
	virtual bool read_picture(const PresentDesc& p, uint32_t w, uint32_t h, std::vector<uint8_t>* out) {
		(void)p, (void)w, (void)h, (void)out;
		return false;
	}
	// R4: an image file (PNG) decoded to RGBA8 (non-premultiplied); false where the backend has no
	// decoder (the null backend).
	virtual bool decode_image(const std::string& path, uint32_t* w, uint32_t* h, std::vector<uint8_t>* rgba) {
		(void)path, (void)w, (void)h, (void)rgba;
		return false;
	}
	// R4: the HUD font's textures (RGBA8 images from make_image/adopt_image; 0: none): the source
	// (font.png or the SDF atlas), the class map (hudfont_class.png), the recolouring map
	// (font_map.png). Bound to every draw; read where a glyph is drawn with DrawU::font.
	virtual void set_font(int src, int cls, int map) { (void)src, (void)cls, (void)map; }
	// R6b: the pipelines above scale 1 from a shader library compiled with fast math (true)
	// or from the exact one scale 1 uses (false: R6's path).
	virtual void set_fast_scaled(bool on) { (void)on; }
};

std::unique_ptr<Backend> make_null_backend();
std::unique_ptr<Backend> make_metal_backend();  // nullptr in a build without Metal
std::unique_ptr<Backend> make_d3d11_backend();  // R7: nullptr in a build without D3D11 (backend_d3d11.cpp)
// R7b: `in`'s calls recorded and executed on a render thread of their own (backend_queue.cpp).
std::unique_ptr<Backend> make_queued_backend(std::unique_ptr<Backend> in);

}  // namespace rt::render
