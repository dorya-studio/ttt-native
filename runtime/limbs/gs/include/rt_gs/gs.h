// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_gs: SoftGs, the software GS (runtime/limbs/gs/README.md). SoftGs is an rt::gif::GsSink: it takes the decoded GS register
// writes and IMAGE chunks from rt_gif, keeps the 4 MiB local memory in the GS's swizzled
// layout (addresses from src/swizzle.h, checked against the reference emulator's GSLocalMemory), draws
// points, triangles and sprites with texturing (CLUT4/8, 16/24/32-bit), Gouraud, fog, alpha and
// depth tests and blending in the order of the reference emulator's (ARMSX2's) GSDrawScanline,
// and reads back the PCRTC output (PMODE, SMODE2, DISPFB, DISPLAY, BGCOLOR) as RGBA8. It is
// headless: the reference the GPU renderer (runtime/render) is checked against.
//
// Threads: the guest thread owns the object and makes every call. Drawing runs on a pool of
// worker threads (README.md section 1, "Threads"): the guest thread decodes the registers and
// queues each primitive with its decoded state; a batch is drawn in horizontal bands (one band per
// worker, rows interleaved in groups of 8) while the guest thread queues the next one. Every call
// that reads or writes local memory outside a primitive (transfers, CLUT loads, readback, the
// accessors below) first waits for the queued primitives, so the result is the same as drawing
// each primitive at its kick; set_threads(1) draws at the kick on the guest thread.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "rt_gif/gif.h"
#include "rt_gs/local_memory.h"

namespace rt::gs {

namespace swz {
struct Swizzle;  // src/swizzle.h: the swizzle tables of one storage mode
}

struct Frame {
	uint32_t width = 0, height = 0;
	std::vector<uint8_t> rgba;  // width * height * 4, row-major, R G B A
	uint64_t hash() const;      // FNV-1a 64 over width, height and rgba
};

// What SoftGs saw but does not implement (README.md section 4); tests assert these stay 0 for
// the streams they feed.
struct Unsupported {
	uint64_t lines = 0;          // PRIM 1/2
	uint64_t frame_psm = 0;      // FRAME.PSM other than CT32/24/16/16S
	uint64_t tex_psm = 0;        // TEX0.PSM with no texel path here (drawn untextured)
	uint64_t transfer_dir = 0;   // TRXDIR 1 (local->host)
	uint64_t transfer_psm = 0;   // IMAGE into a mode with no host->local path here
	uint64_t aa1 = 0;            // PRIM.AA1 (drawn without coverage antialiasing)
};

// What SoftGs drew (counts of primitives by feature; draw_ns is the wall time spent in the
// rasteriser, steady_clock around every drawn primitive and transfer).
struct DrawStats {
	uint64_t prims = 0, textured = 0, gouraud = 0, blended = 0, ztested = 0, atested = 0, fogged = 0;
	uint64_t clut_loads = 0, local_copies = 0;
	uint64_t draw_ns = 0;
};

class SoftGs final : public rt::gif::GsSink {
public:
	static constexpr size_t kVramBytes = 4u << 20;

	SoftGs();
	~SoftGs() override;
	SoftGs(const SoftGs&) = delete;
	SoftGs& operator=(const SoftGs&) = delete;
	void reset();

	// Drawing threads: 1 draws every primitive at its kick on the calling thread; n > 1 uses n
	// band workers. The default is RT_GS_THREADS from the environment, else the hardware
	// concurrency capped at 8. The output is identical for every n.
	void set_threads(unsigned n);
	unsigned threads() const { return threads_; }
	// Waits until every queued primitive is drawn (the accessors below call it themselves).
	void sync() const;

	// rt::gif::GsSink
	void gs_write(const rt::gif::GsWrite& w) override;
	void gs_image(rt::gif::Path p, const rt::gif::Qword* data, size_t qwords) override;
	void gs_priv_write(uint32_t offset, uint64_t value) override;

	// The CRTC output (PCRTC): read circuit 1 (PMODE.EN1) and circuit 2 (EN2) from DISPFB_n and
	// DISPLAY_n; with both enabled, circuit 1 is merged over circuit 2 (or over BGCOLOR when
	// PMODE.SLBG) by ALP (MMOD = 1) or by circuit 1's pixel alpha (MMOD = 0). In interlaced
	// field mode (SMODE2.INT and FFMD) the buffer is read at half height
	// [V GSState.cpp:9572-9573] and, with `line_double`, each line is output twice so the
	// picture keeps its aspect. A DISPFB.PSM other than CT32/24/16/16S reads black.
	Frame read_frame(bool line_double = false) const;

	// Local memory access by storage mode, through the swizzle (for tests and later the
	// texture path). Out-of-range or unknown modes read 0 and write nothing.
	uint32_t read_pixel(uint32_t psm, uint32_t bp, uint32_t bw, int x, int y) const;
	void write_pixel(uint32_t psm, uint32_t bp, uint32_t bw, int x, int y, uint32_t v);

	const uint8_t* vram() const { sync(); return mem_.data(); }
	// The local memory itself (transfers, CLUT loads and decoding are shared with rt_render).
	const LocalMemory& memory() const { sync(); return mem_; }
	// Replaces the whole local memory (kVramBytes from `bytes`, e.g. a captured image for an
	// offline replay); queued primitives are drawn first. Registers and the CLUT buffer stay.
	void load_vram(const uint8_t* bytes);
	const Unsupported& unsupported() const { sync(); return unsup_; }
	const DrawStats& stats() const { sync(); return stats_; }
	uint64_t pixels_written() const { sync(); return pixels_; }
	uint64_t priv(uint32_t offset) const { return priv_[(offset >> 4) & 15]; }
	// Batches launched on the pool, and primitives drawn on the calling thread because they
	// read memory they write (a texture inside their own frame or Z buffer) or could alias rows.
	uint64_t batches() const { sync(); return batches_; }
	uint64_t serial_prims() const { sync(); return serial_prims_; }

private:
	struct Vertex {
		int32_t x = 0, y = 0;  // 12.4 fixed point, window coordinates (XYOFFSET applied)
		uint32_t z = 0;
		uint32_t rgba = 0;
		float s = 0, t = 0, q = 1;  // ST and RGBAQ.Q (FST = 0)
		int32_t u = 0, v = 0;       // UV, texels in 12.4 (FST = 1)
		uint32_t fog = 0;           // F of XYZF, or FOG.F
	};
	struct Ctx {
		uint64_t frame = 0, scissor = 0, xyoffset = 0, test = 0, tex0 = 0, tex1 = 0, clamp = 0,
		         alpha = 0, zbuf = 0, fba = 0;
	};
	// Per-pixel input to the pixel pipeline.
	struct Px {
		int r, g, b, a;  // vertex colour (0-255)
		uint32_t z;
		float s, t, q;   // FST = 0: s/q, t/q are normalised texture coordinates
		float u, v;      // FST = 1: texels
		int fog;
	};
	// The current primitive's texture state (set in kick()).
	struct Tex {
		uint32_t tbp = 0, tbw = 0, psm = 0, tw = 1, th = 1, tcc = 0, tfx = 0, cpsm = 0, csa = 0;
		uint32_t wms = 0, wmt = 0, minu = 0, maxu = 0, minv = 0, maxv = 0;
		bool bilinear = false;
		const swz::Swizzle* swz = nullptr;
	};
	// The current primitive's pixel-pipeline state, decoded once per primitive (setup_draw in
	// kick()) instead of per pixel; it travels with the queued primitive.
	struct Draw {
		int sx0 = 0, sx1 = 0, sy0 = 0, sy1 = 0;  // SCISSOR
		uint32_t fbp = 0, fbw = 0, fpsm = 0, msk = 0;
		bool fcolour = false;                    // FRAME.PSM has a pixel path here
		const swz::Swizzle* fswz = nullptr;
		uint32_t rpsm = 0, rbpp = 0, wbpp = 0;   // the read mode (CT24 reads as CT32), its bpp, the write bpp
		bool f16 = false, f24 = false;
		uint32_t m16 = 0;                        // FBMSK packed for CT16
		uint32_t zpsm = 0, zbp = 0, zbpp = 0, zmax = 0;
		const swz::Swizzle* zswz = nullptr;
		bool tex = false, fst = false, fge = false, abe = false, pabe = false, colclamp = false, fba = false;
		bool iip = false, tme = false;
		// TEST
		bool ate = false, zte = false, date = false, zmsk = false;
		uint32_t atst = 0, aref = 0, afail = 0, ztst = 0, datm = 0;
		// ALPHA
		uint32_t ba = 0, bb = 0, bc = 0, bd = 0;
		int bfix = 0;
		int fogr = 0, fogg = 0, fogb = 0;
		uint64_t texa = 0;
	};
	// A queued primitive: its vertices and everything its pixels read besides local memory and
	// the CLUT buffer (both stay unchanged while a batch is drawn).
	struct Job {
		uint8_t kind = 0;  // 0 point, 1 sprite, 2 triangle
		uint32_t clut = 0;  // the batch's CLUT snapshot an indexed texture reads
		Vertex v[3];
		Draw d;
		Tex t;
	};
	// Per-band counters (one cache line each) and the CLUT the band's current primitive reads.
	struct alignas(64) Counters {
		uint64_t pixels = 0, frame_psm = 0;
		const uint16_t* clut = nullptr;
	};
	// A byte range of local memory a batch reads or writes; `key` names the write's layout
	// (base, width, swizzle) so equal layouts may overlap (same pixel, same row, same band).
	struct Range {
		uint32_t lo = 0, hi = 0;
		uint64_t key = 0;
	};
	struct Pool;
	const Ctx& ctx() const;
	uint64_t attrs() const;  // PRIM, or PRMODE when PRMODECONT.AC = 0
	void setup_draw(uint64_t attrs);
	uint32_t load(uint32_t bpp, uint32_t addr) const;          // an element at a pin address
	void store(uint32_t bpp, uint32_t addr, uint32_t v);
	void kick(bool draw);
	void submit(const Job& j);
	void run_job(const Job& j, int band, int nbands, Counters& c);
	void flush_building();
	void queue(const Job& j);  // append to the building batch (with its CLUT snapshot)
	void wait_running();
	void drain();
	void draw_sprite(const Job& j, int band, int nbands, Counters& c);
	void draw_triangle(const Job& j, int band, int nbands, Counters& c);
	void shade(const Job& j, Counters& c, int x, int y, const Px& in);  // the pixel pipeline
	uint32_t texel(const Tex& t, uint64_t texa, const uint16_t* clut, int u, int v) const;  // one texel as RGBA8
	// Nearest or bilinear by TEX1.MMAG.
	uint32_t sample(const Tex& t, uint64_t texa, const uint16_t* clut, float u, float v) const;
	void load_clut(uint64_t tex0);
	void read_circuit(int n, uint32_t w, uint32_t h, int ox, int oy, std::vector<uint32_t>& out) const;

	LocalMemory mem_;
	uint64_t prim_ = 0, prmode_ = 0, prmodecont_ = 1, rgbaq_ = 0, st_ = 0, uv_ = 0, fogreg_ = 0;
	uint64_t texa_ = 0, texclut_ = 0, fogcol_ = 0, pabe_ = 0, colclamp_ = 1;
	Ctx ctx_[2];
	uint16_t clut_[512] = {};  // the CLUT buffer in halves: 32-bit entries low at i, high at i + 256
	Vertex vq_[3];
	uint32_t vcount_ = 0;   // vertices queued for the current primitive
	uint32_t strip_n_ = 0;  // vertices since PRIM for strips and fans
	Tex tex_;
	Draw dr_;
	// The drawing threads (submit/flush_building/wait_running in gs.cpp).
	unsigned threads_ = 1;
	std::unique_ptr<Pool> pool_;
	std::vector<Job> building_, running_;  // the batch being queued, the batch being drawn
	bool running_active_ = false;
	std::vector<Range> bw_, br_;           // the building batch's writes and texture reads
	std::vector<Range> rw_, rr_;           // the running batch's writes and texture reads
	Range xfer_range_;                     // the bytes the current host->local transfer may write
	bool overlaps_queued(const Range& r) const;  // r meets a range of the running or building batch
	Range texture_range(const Job& j, int nv) const;  // the bytes a primitive's texels can come from
	// CLUT snapshots (512 halves each) of the building and the running batch; clut_fresh_ when
	// the building batch's last snapshot equals clut_.
	std::vector<uint16_t> building_clut_, running_clut_;
	bool clut_fresh_ = false;
	uint64_t batches_ = 0, serial_prims_ = 0;
	uint64_t priv_[16] = {};
	Unsupported unsup_;
	DrawStats stats_;
	uint64_t pixels_ = 0;
};

}  // namespace rt::gs
