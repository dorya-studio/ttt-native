// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_gs_hw's asset-keyed replacement textures (asset_map.h; gs_hw.h AssetNote).
//
// The GS thread keeps the map of uploads and answers the pin's lookups (local ARMSX2 patches
// 0006/0007). What a lookup needs from local memory (which assets are in the rectangle and still
// hold their texels, the palette's asset, the native texels themselves) is read there, into a Job. Decoding the
// images and composing the texture need nothing of the GS: by default they run on worker threads
// while the native texels are drawn, and the GS thread swaps the result in at a VBLANK
// (GSTextureCache::InjectExternalReplacement). With HwOptions::asset_sync the GS thread runs the
// job itself and the first draw already gets the replacement.
#include "PrecompiledHeader.h"

#include "GS/GSLocalMemory.h"
#include "GS/GSState.h"
#include "GS/GSXXH.h"
#include "GS/Renderers/Common/GSDevice.h"
#include "GS/Renderers/Common/GSRenderer.h"
#include "GS/Renderers/HW/GSTextureCache.h"
#include "GS/Renderers/HW/GSTextureReplacements.h"

#include "asset_map.h"

#include <zstd.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <cstring>
#include <deque>
#include <filesystem>
#include <list>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

extern bool FMVstarted;

namespace rt::gs {

namespace {

using Clock = std::chrono::steady_clock;
using Tex = GSTextureReplacements::ReplacementTexture;
using Key = GSTextureCache::HashCacheKey;
using ER = GSTextureCache::ExternalReplacement;

double ms_since(Clock::time_point t0) { return std::chrono::duration<double, std::milli>(Clock::now() - t0).count(); }

constexpr int kCell = 16;                       // texels a side of a checked cell
constexpr size_t kMaxEntries = 8192;            // assets remembered (the oldest go first)
constexpr size_t kImageCacheBytes = size_t(3) << 30;  // decoded images kept
constexpr int kMaxSide = 8192;                  // a composed texture's longest side
// Uploaded per VBLANK: finished results, in rows, until this many texel bytes (at least one row
// band). A big result (a whole 1024x1024 page composed to 5760x5760 is 127 MiB) is uploaded over
// several VBLANKs into its own texture and swapped in when complete; in one piece it cost the GS
// thread 20-75 ms and the device a new upload buffer of that size each time.
constexpr size_t kUploadBytesPerVsync = size_t(24) << 20;
// A big texture (at least kVolatileTexels) with the same TEX0, palette address and rectangle looked
// up with new texels or colours in more than this many VBLANKs in a row changes every frame: a late
// result would never be drawn, so it gets no job while it goes on, only what can be composed at the
// lookup; the last key's job is queued once the texture has stayed as it is for
// kVolatileQuietVsyncs. (Small ones keep their jobs: an animation that comes back to its keys
// shows their results the next time round.) The fight's round banner (a
// 1024x1024 T4HL page at TBP 0 without a region) did this for 32 VBLANKs at a fight's start: 32
// jobs of 127 MiB each, every result late.
constexpr uint32_t kVolatileStreak = 3;
constexpr uint64_t kVolatileQuietVsyncs = 2;
constexpr int64_t kVolatileTexels = int64_t(512) * 512;
// A lookup whose images are all decoded already is composed on the GS thread at once when the
// result has at most this many pixels (about 2 ms): a texture whose palette or texels change
// every frame (the character select's background) gets a new key each frame, and a result
// that came a VBLANK later would never be drawn. Bigger ones go to the workers.
constexpr int64_t kComposeNowPixels = int64_t(4) << 20;
// Images a prefetch decodes are waited for (HwOptions::asset_wait_ms per VBLANK in all): a
// picture drawn once and kept (the VS screen's portraits, drawn into the frame at their first
// use) needs its replacement at that draw.
// Prefetch: an upload with at most this many images in the pack (its palettes) has them decoded
// on the workers as soon as it is noted, and a palette upload the image pairing it with a texture
// asset uploaded in the last kPrefetchFreshVsyncs VBLANKs (a scene being loaded); both before
// their first draw. Only a 2D image (the pack's kinds.tsv) of the latter is waited for.
constexpr size_t kPrefetchVariants = 4;
constexpr uint64_t kPrefetchFreshVsyncs = 2;
// A 2D image is waited for only this many VBLANKs after the palette upload that prefetched it (the
// VS screen draws its portraits one VBLANK after); later its picture is not being set up any more.
// (Waiting for good once marked, a round's banner text waited the whole budget, 100 ms, at a
// fight's start for an image prefetched at boot and since dropped from the cache.)
constexpr uint64_t kWaitableVsyncs = 30;

// The pack's uncompressed format (tools/ttt_tex/asset_pack.py --format zst): one zstd frame
// holding a 16-byte header (magic, width, height, 0, little-endian) and the RGBA8 rows, pitch
// width * 4, alpha in the PS2 range (0x80 opaque) as in the PNGs. Decoding is a memcpy-speed
// decompression instead of PNG's inflate and filters.
constexpr char kZstMagic[4] = {'R', 'T', 'A', '1'};

bool is_clut(const AssetNote& n) { return n.dpsm == PSMCT32 && ((n.w == 8 && n.h == 2) || (n.w == 16 && n.h == 16)); }

uint64_t fnv(uint64_t h, uint32_t v) {
	for (int i = 0; i < 4; ++i) h = (h ^ ((v >> (8 * i)) & 0xff)) * 0x100000001b3ull;
	return h;
}

struct Entry {
	AssetNote n;
	uint32_t cw = 0, ch = 0;      // cells across and down
	std::vector<uint64_t> cells;  // the texels' hash per cell, as uploaded
	uint64_t vsync = 0;           // when it was noted
};

struct Part {
	int x0 = 0, y0 = 0, x1 = 0, y1 = 0;  // the rectangle of the asset it covers (texels)
	std::string stem;
};

bool load_zst(const std::string& path, Tex* tex) {
	FILE* f = std::fopen(path.c_str(), "rb");
	if (!f) return false;
	std::vector<char> c;
	if (std::fseek(f, 0, SEEK_END) == 0) {
		const long n = std::ftell(f);
		if (n > 0 && std::fseek(f, 0, SEEK_SET) == 0) {
			c.resize(size_t(n));
			if (std::fread(c.data(), 1, c.size(), f) != c.size()) c.clear();
		}
	}
	std::fclose(f);
	if (c.empty()) return false;
	// Streamed (a frame written from a pipe does not record its size): the header first, then the
	// rows straight into the texture's storage.
	std::unique_ptr<ZSTD_DCtx, size_t (*)(ZSTD_DCtx*)> dctx(ZSTD_createDCtx(), ZSTD_freeDCtx);
	if (!dctx) return false;
	ZSTD_inBuffer in{c.data(), c.size(), 0};
	// Fills `out` from the frame; false on an error or when the input ends first.
	bool ended = false;  // the frame is complete
	auto fill = [&](ZSTD_outBuffer* out) {
		while (out->pos < out->size) {
			const size_t before = in.pos, got = out->pos;
			const size_t r = ZSTD_decompressStream(dctx.get(), out, &in);
			if (ZSTD_isError(r) || (r == 0 && out->pos < out->size)) return false;
			ended = r == 0;
			if (in.pos == before && out->pos == got) return false;  // no progress: truncated
		}
		return true;
	};
	u8 head[16];
	ZSTD_outBuffer ho{head, sizeof head, 0};
	if (!fill(&ho) || std::memcmp(head, kZstMagic, 4) != 0) return false;
	uint32_t w = 0, h = 0;
	std::memcpy(&w, head + 4, 4);
	std::memcpy(&h, head + 8, 4);
	if (w == 0 || h == 0 || w > 16384 || h > 16384) return false;
	std::vector<u8> raw(size_t(w) * size_t(h) * 4u);
	ZSTD_outBuffer o{raw.data(), raw.size(), 0};
	if (!fill(&o)) return false;
	// The frame must end here (no more pixels than the header says).
	while (!ended) {
		u8 extra;
		ZSTD_outBuffer e{&extra, 1, 0};
		const size_t before = in.pos;
		const size_t r = ZSTD_decompressStream(dctx.get(), &e, &in);
		if (ZSTD_isError(r) || e.pos != 0) return false;
		ended = r == 0;
		if (!ended && in.pos == before) return false;
	}
	tex->width = w;
	tex->height = h;
	tex->pitch = w * 4;
	tex->format = GSTexture::Format::Color;
	tex->data = std::move(raw);
	tex->mips.clear();
	tex->alpha_minmax = {0, 255};  // not used: the composition computes its own
	return true;
}

// Decoded images, shared by the GS thread (synchronous mode) and the workers. An image another
// thread is decoding is waited for, not decoded twice.
class ImageCache {
public:
	using Ptr = std::shared_ptr<const Tex>;
	explicit ImageCache(std::string dir) : dir_(std::move(dir)) {}

	// `file` is the stem plus the extension the pack holds it with. Null: it failed to load.
	Ptr get(const std::string& file) {
		std::unique_lock<std::mutex> l(m_);
		for (;;) {
			auto it = map_.find(file);
			if (it == map_.end()) break;
			if (!it->second.loading) {
				lru_.splice(lru_.begin(), lru_, it->second.lru);
				return it->second.tex;
			}
			cv_.wait(l);
		}
		Slot& s = map_[file];
		s.loading = true;
		lru_.push_front(file);
		s.lru = lru_.begin();
		l.unlock();

		const auto t0 = Clock::now();
		auto tex = std::make_shared<Tex>();
		const std::string path = dir_ + "/" + file;
		bool ok = false;
		if (file.size() > 4 && file.compare(file.size() - 4, 4, ".zst") == 0) {
			ok = load_zst(path, tex.get());
		} else {
			const auto loader = GSTextureReplacements::GetLoader(path);
			ok = loader && loader(path, tex.get(), true) && tex->format == GSTexture::Format::Color;
		}
		if (!ok) tex.reset();
		const double ms = ms_since(t0);

		l.lock();
		decode_ms_ += ms;
		if (ok) ++loaded_;
		else ++failed_;
		Slot& d = map_[file];
		d.tex = tex;
		d.loading = false;
		d.bytes = tex ? tex->data.size() : 0;
		bytes_ += d.bytes;
		while (bytes_ > kImageCacheBytes && lru_.size() > 1) {
			auto old = map_.find(lru_.back());
			if (old->second.loading) break;  // (the oldest is being loaded: keep everything for now)
			bytes_ -= old->second.bytes;
			map_.erase(old);
			lru_.pop_back();
		}
		cv_.notify_all();
		return tex;
	}

	// Without decoding here: the image if it is decoded (`ready`, tex null when it failed to load),
	// or once it is when another thread decodes it before `until`. Not ready otherwise; `absent`
	// says nobody holds or decodes it.
	struct Peek {
		bool ready = false, absent = false;
		Ptr tex;
	};
	// `queued`: a worker will decode it (a prefetch not started yet), so it is waited for too.
	Peek peek(const std::string& file, Clock::time_point until, bool queued) {
		std::unique_lock<std::mutex> l(m_);
		for (;;) {
			auto it = map_.find(file);
			if (it == map_.end() && !queued) return Peek{false, true, nullptr};
			if (it == map_.end()) {
				if (cv_.wait_until(l, until) == std::cv_status::timeout) {
					auto again = map_.find(file);
					if (again != map_.end() && !again->second.loading) return Peek{true, false, again->second.tex};
					return Peek{false, again == map_.end(), nullptr};
				}
				continue;
			}
			if (!it->second.loading) {
				lru_.splice(lru_.begin(), lru_, it->second.lru);
				return Peek{true, false, it->second.tex};
			}
			if (cv_.wait_until(l, until) == std::cv_status::timeout) {
				auto again = map_.find(file);
				if (again != map_.end() && !again->second.loading) return Peek{true, false, again->second.tex};
				return Peek{false, false, nullptr};
			}
		}
	}
	bool known(const std::string& file) {
		std::lock_guard<std::mutex> l(m_);
		return map_.count(file) != 0;
	}

	void stats(AssetStats* s) {
		std::lock_guard<std::mutex> l(m_);
		s->decode_ms = decode_ms_;
		s->images_loaded = loaded_;
		s->load_failed = failed_;
	}

private:
	struct Slot {
		Ptr tex;
		bool loading = false;
		size_t bytes = 0;
		std::list<std::string>::iterator lru;
	};
	std::string dir_;
	std::mutex m_;
	std::condition_variable cv_;
	std::unordered_map<std::string, Slot> map_;
	std::list<std::string> lru_;
	size_t bytes_ = 0;
	double decode_ms_ = 0;
	uint64_t loaded_ = 0, failed_ = 0;
};

// Everything a texture's composition needs, read on the GS thread at the lookup.
struct Job {
	Key key;
	bool mipmap = false;
	int tw = 0, th = 0;
	GSVector4i rect;
	std::vector<u8> native;  // the native texels (RGBA8) of the block-aligned rectangle
	u32 rpitch = 0;
	int dx0 = 0, dy0 = 0;  // rect's corner inside it
	struct Piece {
		int x0, y0, x1, y1;  // the rectangle of the asset the image covers
		std::string file;    // in the pack
	};
	struct Hit {
		int ox, oy;  // the asset's (0, 0) in the texture
		uint32_t cw, ch;
		std::vector<uint8_t> ok;  // per cell: still as uploaded
		std::vector<Piece> pieces;
	};
	std::vector<Hit> hits;
	uint64_t vsync = 0;  // when it was queued
	uint64_t slot = 0;   // the texture's TEX0 fields and rectangle (AssetMap::slot_of)
	GIFRegTEX0 TEX0;     // (RT_GS_ASSET_DEBUG)
	// Results.
	Tex out;
	bool done = false;
	uint64_t pasted = 0;
};

// Composes job.out: the native texels scaled up nearest to the largest image's scale (at most
// kMaxSide a side), each image pasted over its asset's cells that still hold the upload's texels,
// in upload order. False when no image loaded.
bool compose(Job& job, ImageCache& images) {
	struct Loaded {
		const Job::Piece* p;
		ImageCache::Ptr img;
	};
	std::vector<std::vector<Loaded>> loaded(job.hits.size());
	float k = 0;
	for (size_t i = 0; i < job.hits.size(); ++i)
		for (const Job::Piece& p : job.hits[i].pieces) {
			ImageCache::Ptr img = images.get(p.file);
			if (!img) continue;
			k = std::max(k, float(img->width) / float(p.x1 - p.x0));
			loaded[i].push_back(Loaded{&p, std::move(img)});
		}
	if (k <= 0) return false;
	const int tw = job.tw, th = job.th;
	k = std::min(k, float(kMaxSide) / float(std::max(tw, th)));
	const int W = std::max(1, int(std::lround(tw * k))), H = std::max(1, int(std::lround(th * k)));
	const float kx = float(W) / float(tw), ky = float(H) / float(th);

	Tex* out = &job.out;
	out->width = u32(W);
	out->height = u32(H);
	out->format = GSTexture::Format::Color;
	out->pitch = u32(W) * 4u;
	out->data.resize(size_t(out->pitch) * size_t(H));
	out->mips.clear();
	u32* dst = reinterpret_cast<u32*>(out->data.data());
	std::vector<int> col(static_cast<size_t>(W));
	for (int X = 0; X < W; ++X) col[size_t(X)] = std::min(tw - 1, int((float(X) + 0.5f) / kx));
	for (int Y = 0; Y < H; ++Y) {
		const int v = std::min(th - 1, int((float(Y) + 0.5f) / ky));
		const u32* srow = reinterpret_cast<const u32*>(job.native.data() + size_t(job.dy0 + v) * job.rpitch) + job.dx0;
		u32* drow = dst + size_t(Y) * size_t(W);
		for (int X = 0; X < W; ++X) drow[X] = srow[col[size_t(X)]];
	}

	for (size_t i = 0; i < job.hits.size(); ++i) {
		const Job::Hit& h = job.hits[i];
		for (const Loaded& L : loaded[i]) {
			const Job::Piece& pc = *L.p;
			const Tex& im = *L.img;
			const float sx = float(im.width) / float(pc.x1 - pc.x0), sy = float(im.height) / float(pc.y1 - pc.y0);
			const u32* img = reinterpret_cast<const u32*>(im.data.data());
			const u32 ipitch = im.pitch / 4u;
			// Output pixels whose centre falls inside the piece.
			const float ax0 = float(h.ox - job.rect.x), ay0 = float(h.oy - job.rect.y);  // the asset's (0, 0)
			const int X0 = std::max(0, int(std::ceil((ax0 + pc.x0) * kx - 0.5f)));
			const int X1 = std::min(W, int(std::ceil((ax0 + pc.x1) * kx - 0.5f)));
			const int Y0 = std::max(0, int(std::ceil((ay0 + pc.y0) * ky - 0.5f)));
			const int Y1 = std::min(H, int(std::ceil((ay0 + pc.y1) * ky - 0.5f)));
			if (X0 >= X1 || Y0 >= Y1) continue;
			std::vector<int> ix(static_cast<size_t>(X1 - X0)), cx(static_cast<size_t>(X1 - X0));
			for (int X = X0; X < X1; ++X) {
				const float a = (float(X) + 0.5f) / kx - ax0;  // texels into the asset
				ix[size_t(X - X0)] = std::clamp(int((a - pc.x0) * sx), 0, int(im.width) - 1);
				cx[size_t(X - X0)] = std::clamp(int(a) / kCell, 0, int(h.cw) - 1);
			}
			for (int Y = Y0; Y < Y1; ++Y) {
				const float b = (float(Y) + 0.5f) / ky - ay0;
				const int iy = std::clamp(int((b - pc.y0) * sy), 0, int(im.height) - 1);
				const size_t crow = size_t(std::clamp(int(b) / kCell, 0, int(h.ch) - 1)) * h.cw;
				const u32* srow = img + size_t(iy) * ipitch;
				u32* drow = dst + size_t(Y) * size_t(W);
				for (int X = X0; X < X1; ++X) {
					const size_t j = size_t(X - X0);
					if (h.ok[crow + size_t(cx[j])]) drow[X] = srow[ix[j]];
				}
			}
		}
		if (!loaded[i].empty()) ++job.pasted;
	}
	u8 amin = 255, amax = 0;
	for (size_t i = 0, e = size_t(W) * size_t(H); i < e; ++i) {
		const u8 a = u8(dst[i] >> 24);
		amin = std::min(amin, a);
		amax = std::max(amax, a);
	}
	out->alpha_minmax = {amin, amax};
	return true;
}

}  // namespace

class AssetMap {
public:
	AssetMap(std::string dir, bool sync, int workers, double wait_ms)
	    : dir_(dir), images_(dir), sync_(sync), wait_ms_(std::max(0.0, wait_ms)) {
		// RT_GS_ASSET_DEBUG=FILE: one line per lookup (the texture, the outcome, the assets near it).
		if (const char* d = std::getenv("RT_GS_ASSET_DEBUG")) debug_ = std::fopen(d, "w");
		if (!sync_) {
			int n = workers;
			if (n <= 0) n = std::clamp(int(std::thread::hardware_concurrency()) - 2, 1, 3);
			for (int i = 0; i < n; ++i) workers_.emplace_back([this] { work(); });
		}
	}
	~AssetMap() {
		{
			std::lock_guard<std::mutex> l(qm_);
			stop_ = true;
		}
		qcv_.notify_all();
		for (std::thread& t : workers_) t.join();
		if (up_tex_ && g_gs_device) g_gs_device->Recycle(up_tex_);
		if (debug_) std::fclose(debug_);
	}

	bool index(std::string* error) {
		std::error_code ec;
		for (auto it = std::filesystem::directory_iterator(dir_, ec); !ec && it != std::filesystem::directory_iterator();
		     it.increment(ec)) {
			const std::filesystem::path& p = it->path();
			const std::string ext = p.extension().string();
			if (ext != ".png" && ext != ".zst") continue;
			const std::string stem = p.stem().string();
			// A pack may hold both forms of an image: the .zst one (faster to decode) is taken.
			auto [nit, fresh] = names_.emplace(stem, stem + ext);
			if (!fresh) {
				if (ext == ".zst") nit->second = stem + ext;
				continue;
			}
			// A part: <asset name>-r<x0>-<y0>-<x1>-<y1>, the image of that rectangle of the asset only.
			const size_t r = stem.rfind("-r");
			Part part;
			if (r != std::string::npos &&
			    std::sscanf(stem.c_str() + r, "-r%d-%d-%d-%d", &part.x0, &part.y0, &part.x1, &part.y1) == 4 &&
			    part.x1 > part.x0 && part.y1 > part.y0) {
				part.stem = stem;
				parts_[stem.substr(0, r)].push_back(part);
			} else {
				const size_t c = stem.find("-c");
				variants_[stem.substr(0, c)].push_back(stem);  // f<file>-<offset>: its images
				int tf = 0, cf = 0;
				unsigned to = 0, co = 0;
				if (c != std::string::npos && std::sscanf(stem.c_str(), "f%d-%x-c%d-%x", &tf, &to, &cf, &co) == 4)
					by_clut_[(uint64_t(uint32_t(cf)) << 32) | co].push_back(ClutPair{tf, to, stem});
			}
		}
		if (names_.empty()) {
			*error = "no f<file>-<offset>*.png or .zst image in the asset texture folder " + dir_;
			return false;
		}
		// kinds.tsv (asset_pack.py): name, kind (2d, 3d) and category of each image. A 2D image a
		// palette upload prefetches may be waited for (HwOptions::asset_wait_ms); without the file none is.
		if (FILE* f = std::fopen((dir_ + "/kinds.tsv").c_str(), "r")) {
			char a[96], k[16], c[32];
			while (std::fscanf(f, "%95s %15s %31s", a, k, c) == 3)
				if (std::strcmp(k, "2d") == 0) two_d_.insert(a);
			std::fclose(f);
		}
		// palettes.tsv (tools/ttt_tex/asset_pack.py): asset, palette ("-c<file>-<offset>") and the
		// palette's colours hashed as the pin hashes a CLUT, for a palette met elsewhere.
		if (FILE* f = std::fopen((dir_ + "/palettes.tsv").c_str(), "r")) {
			char a[64], c[64];
			unsigned long long h = 0;
			while (std::fscanf(f, "%63s %63s %llx", a, c, &h) == 3) palettes_[a].emplace_back(uint64_t(h), std::string(c));
			std::fclose(f);
		}
		return true;
	}

	void note(GSState* gs, const AssetNote& n) {
		++st_.notes;
		if (n.w == 0 || n.h == 0 || n.file < 0) return;
		Entry e;
		e.n = n;
		e.vsync = vsyncs_;
		e.cw = (n.w + kCell - 1) / kCell;
		e.ch = (n.h + kCell - 1) / kCell;
		e.cells.resize(size_t(e.cw) * e.ch);
		for (uint32_t cy = 0; cy < e.ch; ++cy)
			for (uint32_t cx = 0; cx < e.cw; ++cx) e.cells[size_t(cy) * e.cw + cx] = cell_hash(gs->m_mem, n, cx, cy);
		// The same rectangle uploaded again, or one inside this one in the same buffer: the old one is gone.
		entries_.erase(std::remove_if(entries_.begin(), entries_.end(),
		                              [&](const Entry& o) {
			                              return o.n.dpsm == n.dpsm && o.n.dbp == n.dbp && o.n.dbw == n.dbw &&
			                                     o.n.dsax >= n.dsax && o.n.dsay >= n.dsay && o.n.dsax + o.n.w <= n.dsax + n.w &&
			                                     o.n.dsay + o.n.h <= n.dsay + n.h;
		                              }),
		               entries_.end());
		entries_.push_back(std::move(e));
		if (entries_.size() > kMaxEntries) entries_.erase(entries_.begin(), entries_.begin() + (entries_.size() - kMaxEntries));
		st_.entries = entries_.size();
		if (!sync_) {
			if (!is_clut(n)) prefetch(n);
			else prefetch_clut(n);
		}
	}

	// A palette upload: the image that pairs it with a texture asset just uploaded.
	void prefetch_clut(const AssetNote& n) {
		auto it = by_clut_.find((uint64_t(uint32_t(n.file)) << 32) | n.offset);
		if (it == by_clut_.end()) return;
		for (const ClutPair& cp : it->second) {
			const std::string& file = names_[cp.stem];
			bool fresh = false;
			for (auto e = entries_.rbegin(); e != entries_.rend() && e->vsync + kPrefetchFreshVsyncs >= vsyncs_; ++e)
				if (e->n.file == cp.file && e->n.offset == cp.offset && !is_clut(e->n)) {
					fresh = true;
					break;
				}
			if (!fresh) continue;
			const bool two_d = two_d_.count(cp.stem) != 0;
			if (two_d) waitable_[file] = vsyncs_;
			if (images_.known(file)) continue;  // decoded or on its way: the next pair
			prefetch_file(file, two_d);
			break;
		}
	}

	// `urgent`: a draw may wait for it (decoded before any job); others after the jobs.
	// Again after the image left the cache.
	void prefetch_file(const std::string& file, bool urgent = false) {
		if (images_.known(file)) return;
		{
			std::lock_guard<std::mutex> l(qm_);
			if (!queued_files_.insert(file).second) {  // queued already: an urgent one goes first
				if (urgent) {
					auto q = std::find(prefetch_.begin(), prefetch_.end(), file);
					if (q != prefetch_.end()) {
						prefetch_.erase(q);
						urgent_.push_front(file);
					}
				}
				return;
			}
			(urgent ? urgent_ : prefetch_).push_back(file);
		}
		++st_.prefetched;
		if (debug_) std::fprintf(debug_, "prefetch\t%s\tvb %llu\n", file.c_str(), (unsigned long long)vsyncs_);
		qcv_.notify_one();
	}

	// The images of a just-noted upload, decoded on the workers before its first draw, when it has
	// few (an asset with many palettes, an animation's, is left to its lookups).
	void prefetch(const AssetNote& n) {
		char b[48];
		std::snprintf(b, sizeof b, "f%d-%x", n.file, n.offset);
		auto it = variants_.find(b);
		if (it == variants_.end() || it->second.size() > kPrefetchVariants) return;
		for (const std::string& stem : it->second) prefetch_file(names_[stem]);
	}

	// The pin's callback (GS thread), its time counted.
	ER timed_lookup(const Key& key, const GIFRegTEX0& TEX0, const GIFRegTEXA& TEXA, GSTextureCache::SourceRegion region,
	                bool mipmap, Tex* out) {
		const auto t0 = Clock::now();
		const ER r = lookup(key, TEX0, TEXA, region, mipmap, out);
		const double ms = ms_since(t0);
		st_.gs_ms += ms;
		frame_ms_ += ms;
		if (debug_) std::fprintf(debug_, "lookup_ms\t%.2f\tvb %llu\n", ms, (unsigned long long)vsyncs_);
		return r;
	}

	// GS thread, at each VBLANK: finished jobs are swapped in, then the frame's time is closed.
	void vsync() {
		++vsyncs_;
		if (!sync_) {
			queue_quiet();
			inject();
		}
		if (frame_ms_ > st_.frame_max_ms) {
			st_.frame_max_ms = frame_ms_;
			st_.frame_max_vsync = vsyncs_;
		}
		if (frame_ms_ > 8.0) ++st_.frames_over_8ms;
		frame_ms_ = 0;
		frame_wait_ms_ = 0;
	}

	// (After a sync: the GS thread is idle.)
	AssetStats stats() {
		AssetStats s = st_;
		images_.stats(&s);
		std::lock_guard<std::mutex> l(qm_);
		s.compose_ms += worker_compose_ms_;
		return s;
	}

private:
	ER lookup(const Key& key, const GIFRegTEX0& TEX0, const GIFRegTEXA& TEXA, GSTextureCache::SourceRegion region,
	          bool mipmap, Tex* out);
	void inject();
	bool upload_step(size_t* budget);
	void enqueue(std::unique_ptr<Job> job);
	void queue_quiet();
	void work();

	static uint64_t slot_of(const GIFRegTEX0& TEX0, const GSVector4i& rect) {
		uint64_t h = 0xcbf29ce484222325ull;
		for (uint32_t v : {uint32_t(TEX0.TBP0), uint32_t(TEX0.TBW), uint32_t(TEX0.PSM), uint32_t(TEX0.TW), uint32_t(TEX0.TH),
		                   uint32_t(TEX0.CBP), uint32_t(TEX0.CSA), uint32_t(rect.x), uint32_t(rect.y), uint32_t(rect.z),
		                   uint32_t(rect.w)})
			h = fnv(h, v);
		return h;
	}

	static uint64_t cell_hash(const GSLocalMemory& mem, const AssetNote& n, uint32_t cx, uint32_t cy) {
		const GSLocalMemory::psm_t& p = GSLocalMemory::m_psm[n.dpsm];
		uint64_t h = 0xcbf29ce484222325ull;
		const uint32_t x1 = std::min(n.w, (cx + 1) * kCell), y1 = std::min(n.h, (cy + 1) * kCell);
		for (uint32_t y = cy * kCell; y < y1; ++y)
			for (uint32_t x = cx * kCell; x < x1; ++x) h = fnv(h, (mem.*p.rp)(int(n.dsax + x), int(n.dsay + y), n.dbp, n.dbw));
		return h;
	}

	// Where an upload's (0, 0) sits in a texture at TBP0 / TBW of the same format: a whole number
	// of pages from TBP0 in the same buffer width. False otherwise.
	static bool origin(const Entry& e, const GIFRegTEX0& TEX0, int* ox, int* oy) {
		if (e.n.dpsm != TEX0.PSM || e.n.dbw != TEX0.TBW || TEX0.TBW == 0) return false;
		const int d = int(e.n.dbp) - int(TEX0.TBP0);
		if (d % 32) return false;
		const GSLocalMemory::psm_t& p = GSLocalMemory::m_psm[TEX0.PSM];
		const int ppr = std::max(1, int(TEX0.TBW) * 64 / p.pgs.x);
		const int pages = d / 32;
		const int py = pages >= 0 ? pages / ppr : -((-pages + ppr - 1) / ppr);
		const int px = pages - py * ppr;
		*ox = px * p.pgs.x + int(e.n.dsax);
		*oy = py * p.pgs.y + int(e.n.dsay);
		return true;
	}

	void debug(const char* what, const GIFRegTEX0& TEX0, const GSVector4i& rect) const {
		if (!debug_) return;
		std::fprintf(debug_, "%s\ttbp 0x%x tbw %u psm 0x%x tw %u th %u cbp 0x%x csa %u rect %d,%d-%d,%d\t", what,
		             unsigned(TEX0.TBP0), unsigned(TEX0.TBW), unsigned(TEX0.PSM), unsigned(TEX0.TW), unsigned(TEX0.TH),
		             unsigned(TEX0.CBP), unsigned(TEX0.CSA), rect.x, rect.y, rect.z, rect.w);
		int n = 0;
		for (auto it = entries_.rbegin(); it != entries_.rend() && n < 6; ++it) {
			const AssetNote& e = it->n;
			if (is_clut(e) || e.dbp + 0x800 < TEX0.TBP0 || e.dbp > TEX0.TBP0 + 0x800) continue;
			std::fprintf(debug_, " f%d-%x@0x%x/%u/0x%x/%u,%u/%ux%u", e.file, e.offset, e.dbp, e.dbw, e.dpsm, e.dsax, e.dsay, e.w, e.h);
			++n;
		}
		std::fprintf(debug_, "\tvb %llu\n", (unsigned long long)vsyncs_);
	}

	std::string dir_;
	std::unordered_map<std::string, std::string> names_;  // stem -> its file in the pack (.zst over .png)
	std::unordered_map<std::string, std::vector<Part>> parts_;  // asset name -> its part images
	std::unordered_map<std::string, std::vector<std::string>> variants_;  // f<file>-<offset> -> its whole images' stems
	struct ClutPair {
		int file;
		uint32_t offset;  // the texture asset
		std::string stem;
	};
	std::unordered_map<uint64_t, std::vector<ClutPair>> by_clut_;  // palette asset (file << 32 | offset) -> its images
	// 2D images a palette upload prefetched, and when (kWaitableVsyncs; GS thread).
	std::unordered_map<std::string, uint64_t> waitable_;
	std::unordered_set<std::string> two_d_;       // stems of 2D images (kinds.tsv)
	std::unordered_map<std::string, std::vector<std::pair<uint64_t, std::string>>> palettes_;  // asset -> (colours, palette)
	std::vector<Entry> entries_;  // in upload order
	ImageCache images_;
	bool sync_;
	double wait_ms_;  // HwOptions::asset_wait_ms
	AssetStats st_;  // GS thread (the workers' counters below, under qm_)
	double frame_ms_ = 0;  // GS-thread replacement time since the last VBLANK
	double frame_wait_ms_ = 0;  // of which waiting for another thread's decode
	float k_min_seen_ = 0;      // the smallest image scale met so far
	uint64_t vsyncs_ = 0;
	FILE* debug_ = nullptr;

	// Off the GS thread: jobs in order, finished jobs, keys queued and not swapped in yet.
	std::mutex qm_;
	std::condition_variable qcv_;
	std::deque<std::unique_ptr<Job>> queue_, done_;
	std::deque<std::string> urgent_, prefetch_;  // images to decode: before the jobs, after them
	std::unordered_set<std::string> queued_files_;  // the files in urgent_ and prefetch_
	std::unordered_set<Key, GSTextureCache::HashCacheKeyHash> pending_;  // GS thread only
	// GS thread: per texture slot, the last VBLANK it was queued with a new key and how many
	// VBLANKs in a row that happened (kVolatileStreak).
	struct SlotSeen {
		uint64_t vsync = 0;
		uint32_t streak = 0;
	};
	std::unordered_map<uint64_t, SlotSeen> slots_;
	std::unordered_map<uint64_t, std::unique_ptr<Job>> deferred_;  // a volatile slot's last job
	// GS thread: results being uploaded, the first one's texture made and filled up to `up_rows_`.
	std::deque<std::unique_ptr<Job>> uploads_;
	GSTexture* up_tex_ = nullptr;
	u32 up_rows_ = 0;
	// GSTextureCache::GetHashCacheAge: 0 in use, else 1 + frames unused; -1 no entry (GS thread).
	static int use_of(const Key& key) { return g_texture_cache->GetHashCacheAge(key); }
	std::vector<std::thread> workers_;
	bool stop_ = false;
	double worker_compose_ms_ = 0;  // the workers' time per job (decoding included)
};

ER AssetMap::lookup(const Key& key, const GIFRegTEX0& TEX0, const GIFRegTEXA& TEXA, GSTextureCache::SourceRegion region,
                    bool mipmap, Tex* out) {
	++st_.lookups;
	if (!sync_ && pending_.count(key)) {
		// Queued already (its native entry was dropped from the hash cache meanwhile).
		++st_.pending_hits;
		return ER::Pending;
	}
	const auto t0 = Clock::now();
	GSLocalMemory& mem = g_gs_renderer->m_mem;
	const GSLocalMemory::psm_t& psm = GSLocalMemory::m_psm[TEX0.PSM];
	const int tw = region.HasX() ? region.GetWidth() : (1 << TEX0.TW);
	const int th = region.HasY() ? region.GetHeight() : (1 << TEX0.TH);
	if (tw <= 0 || th <= 0) return ER::None;
	const GSVector4i rect(region.GetRect(tw, th));

	// The palette: the newest asset uploaded at CBP, still as uploaded. Without one (or without an
	// image for it) a palette of the same asset with the same colours (palettes.tsv) is taken: the
	// game copies some palettes, and files share them.
	std::string clut_key;
	uint64_t clut_hash = 0;
	if (psm.pal > 0) {
		const bool t8 = psm.pal == 256;
		clut_hash = GSXXH3_64bits(static_cast<const u32*>(mem.m_clut), sizeof(u32) * psm.pal);
		const Entry* c = nullptr;
		if (t8 || TEX0.CSA == 0) {
			for (auto it = entries_.rbegin(); it != entries_.rend(); ++it) {
				const AssetNote& n = it->n;
				if (is_clut(n) && n.dbp == TEX0.CBP && n.dsax == 0 && n.dsay == 0 && (n.w == 16) == t8) {
					c = &*it;
					break;
				}
			}
		}
		if (c && !c->cells.empty() && cell_hash(mem, c->n, 0, 0) == c->cells[0]) {
			char b[48];
			std::snprintf(b, sizeof b, "-c%d-%x", c->n.file, c->n.offset);
			clut_key = b;
		} else {
			++st_.no_palette;  // no palette asset at CBP: by colours only
		}
	}

	// The assets inside the rectangle with an image in the pack (the whole asset, else its parts
	// that reach into the rectangle).
	auto job = std::make_unique<Job>();
	for (const Entry& e : entries_) {
		if (is_clut(e.n) && psm.pal > 0) continue;
		int ox, oy;
		if (!origin(e, TEX0, &ox, &oy)) continue;
		if (ox >= rect.z || oy >= rect.w || ox + int(e.n.w) <= rect.x || oy + int(e.n.h) <= rect.y) continue;
		char b[48];
		std::snprintf(b, sizeof b, "f%d-%x", e.n.file, e.n.offset);
		const std::string base(b);
		const std::string stem = base + clut_key;
		Job::Hit h{ox, oy, e.cw, e.ch, {}, {}};
		// Its cells in the rectangle that still hold the upload's texels (none: something else is there now).
		h.ok.assign(e.cells.size(), 0);
		bool any = false;
		for (uint32_t cy = 0; cy < e.ch; ++cy)
			for (uint32_t cx = 0; cx < e.cw; ++cx) {
				const int x0 = ox + int(cx) * kCell, y0 = oy + int(cy) * kCell;
				if (x0 >= rect.z || y0 >= rect.w || x0 + kCell <= rect.x || y0 + kCell <= rect.y) continue;
				const size_t i = size_t(cy) * e.cw + cx;
				h.ok[i] = cell_hash(mem, e.n, cx, cy) == e.cells[i];
				if (h.ok[i]) any = true;
				else ++st_.stale_cells;
			}
		if (!any) continue;
		auto take = [&](const std::string& st) {
			if (auto nit = names_.find(st); nit != names_.end()) {
				h.pieces.push_back(Job::Piece{0, 0, int(e.n.w), int(e.n.h), nit->second});
			} else if (auto pit = parts_.find(st); pit != parts_.end()) {
				for (const Part& p : pit->second) {
					if (ox + p.x0 >= rect.z || oy + p.y0 >= rect.w || ox + p.x1 <= rect.x || oy + p.y1 <= rect.y) continue;
					h.pieces.push_back(Job::Piece{p.x0, p.y0, p.x1, p.y1, names_[p.stem]});
				}
			}
			return !h.pieces.empty();
		};
		if (psm.pal == 0 || clut_key.empty() || !take(stem)) {
			if (psm.pal == 0) {
				take(base);
			} else if (auto pal = palettes_.find(base); pal != palettes_.end()) {
				for (const auto& [ph, suffix] : pal->second)
					if (ph == clut_hash && suffix != clut_key && take(base + suffix)) {
						++st_.by_colours;
						break;
					}
			}
		}
		if (h.pieces.empty()) {
			++st_.no_image;
			if (debug_) std::fprintf(debug_, "missing\t%s\t%016llx\n", stem.c_str(), (unsigned long long)clut_hash);
			continue;
		}
		job->hits.push_back(std::move(h));
	}
	if (job->hits.empty()) {
		++st_.no_asset;
		debug(("no-asset" + clut_key).c_str(), TEX0, rect);
		return ER::None;
	}

	// The native texels (as the dump mode reads them), for the parts no image covers.
	const GSVector4i block_rect(rect.ralign<Align_Outside>(psm.bs));
	job->key = key;
	job->mipmap = mipmap;
	job->tw = tw;
	job->th = th;
	job->rect = rect;
	job->rpitch = u32(block_rect.width()) * 4u;
	job->native.resize(size_t(job->rpitch) * size_t(block_rect.height()) + 32);
	u8* native = job->native.data();
	native += (32 - (reinterpret_cast<uintptr_t>(native) & 31)) & 31;  // (rtx writes aligned rows)
	const size_t lead = size_t(native - job->native.data());
	psm.rtx(mem, mem.GetOffset(TEX0.TBP0, TEX0.TBW, TEX0.PSM), block_rect, native, int(job->rpitch), TEXA);
	if (lead) job->native.erase(job->native.begin(), job->native.begin() + lead);
	job->dx0 = rect.x - block_rect.x;
	job->dy0 = rect.y - block_rect.y;
	job->vsync = vsyncs_;
	job->TEX0 = TEX0;

	if (sync_) {
		const bool ok = compose(*job, images_);
		st_.assets_pasted += job->pasted;
		if (!ok) return ER::None;
		*out = std::move(job->out);
		++st_.composed;
		debug("composed", TEX0, rect);
		st_.compose_ms += ms_since(t0);
		return ER::Ready;
	}
	// Every image decoded already (or about to be, by a prefetch): composed now if it is small.
	// Not waited for when even the smallest scale seen so far makes it too big.
	const bool small = k_min_seen_ == 0 || int64_t(tw * k_min_seen_) * int64_t(th * k_min_seen_) <= kComposeNowPixels;
	if (small) {
		const double budget = wait_ms_ - frame_wait_ms_;
		const auto w0 = Clock::now();
		const auto until = w0 + std::chrono::microseconds(int64_t(std::max(0.0, budget) * 1000.0));
		bool ready = true;
		float k = 0;
		for (const Job::Hit& h : job->hits) {
			for (const Job::Piece& p : h.pieces) {
				// Waited for: a 2D image a palette upload prefetched (a picture being set up, maybe
				// drawn once). Others only when decoded already: a model's texture (the character
				// select's fighter, the stage at the fight's start) is drawn again next frame and
				// can show its native texels for a few.
				const auto wt = waitable_.find(p.file);
				const bool waitable = wt != waitable_.end() && wt->second + kWaitableVsyncs >= vsyncs_;
				if (waitable) {
					std::lock_guard<std::mutex> l(qm_);
					// Wanted now: to the front of the prefetch queue.
					auto q = std::find(urgent_.begin(), urgent_.end(), p.file);
					if (q != urgent_.end() && q != urgent_.begin()) {
						std::string f = std::move(*q);
						urgent_.erase(q);
						urgent_.push_front(std::move(f));
					}
				}
				const ImageCache::Peek pk = images_.peek(p.file, waitable ? until : w0, waitable);
				if (!pk.ready) {
					ready = false;
					break;
				}
				if (pk.tex) {
					const float kp = float(pk.tex->width) / float(p.x1 - p.x0);
					k = std::max(k, kp);
					if (k_min_seen_ == 0 || kp < k_min_seen_) k_min_seen_ = kp;
				}
			}
			if (!ready) break;
		}
		const double waited = ms_since(w0);
		frame_wait_ms_ += waited;
		st_.wait_ms += waited;
		if (debug_) std::fprintf(debug_, "peek\t%s ready %d k %.2f waited %.1f ms\tvb %llu\n", job->hits[0].pieces[0].file.c_str(),
		                         int(ready), double(k), waited, (unsigned long long)vsyncs_);
		k = std::min(k, float(kMaxSide) / float(std::max(tw, th)));
		if (ready && k > 0 && int64_t(std::lround(tw * k)) * int64_t(std::lround(th * k)) <= kComposeNowPixels) {
			const bool ok = compose(*job, images_);
			st_.assets_pasted += job->pasted;
			if (!ok) return ER::None;
			*out = std::move(job->out);
			++st_.composed;
			++st_.composed_now;
			debug("composed", TEX0, rect);
			st_.compose_ms += ms_since(t0);
			return ER::Ready;
		}
	}
	// A slot looked up with new texels in more than kVolatileStreak VBLANKs in a row: no job yet
	// (the native texels, cached under this key, are drawn); the newest one waits in deferred_
	// until the slot is quiet (queue_quiet).
	job->slot = slot_of(TEX0, rect);
	if (slots_.size() > 4 * kMaxEntries) slots_.clear();
	SlotSeen& seen = slots_[job->slot];
	if (seen.vsync + 1 == vsyncs_) ++seen.streak;
	else if (seen.vsync != vsyncs_) seen.streak = 1;
	seen.vsync = vsyncs_;
	if (seen.streak > kVolatileStreak && int64_t(tw) * th >= kVolatileTexels) {
		++st_.volatile_skipped;
		debug("volatile", TEX0, rect);
		deferred_[job->slot] = std::move(job);
		return ER::Pending;
	}
	debug("queued", TEX0, rect);
	enqueue(std::move(job));
	return ER::Pending;
}

// A volatile slot's last job, once the slot has had no new key for kVolatileQuietVsyncs (and its
// hash cache entry is still there).
void AssetMap::queue_quiet() {
	for (auto it = deferred_.begin(); it != deferred_.end();) {
		const auto s = slots_.find(it->first);
		if (s != slots_.end() && s->second.vsync + kVolatileQuietVsyncs > vsyncs_) {
			++it;
			continue;
		}
		if (use_of(it->second->key) >= 0) {
			++st_.volatile_queued;
			debug("queued-quiet", it->second->TEX0, it->second->rect);
			enqueue(std::move(it->second));
		}
		it = deferred_.erase(it);
	}
}

void AssetMap::enqueue(std::unique_ptr<Job> job) {
	pending_.insert(job->key);
	++st_.queued;
	{
		std::lock_guard<std::mutex> l(qm_);
		queue_.push_back(std::move(job));
	}
	qcv_.notify_one();
}

void AssetMap::work() {
	for (;;) {
		std::unique_ptr<Job> job;
		std::string file;
		{
			std::unique_lock<std::mutex> l(qm_);
			qcv_.wait(l, [&] { return stop_ || !queue_.empty() || !urgent_.empty() || !prefetch_.empty(); });
			if (stop_) return;
			// A draw may wait for an urgent prefetch; a job's draw has the native texels already;
			// other prefetches only help a later draw.
			if (!urgent_.empty()) {
				file = std::move(urgent_.front());
				urgent_.pop_front();
			} else if (!queue_.empty()) {
				job = std::move(queue_.front());
				queue_.pop_front();
			} else {
				file = std::move(prefetch_.front());
				prefetch_.pop_front();
			}
			if (!job) queued_files_.erase(file);
		}
		if (!job) {
			images_.get(file);
			continue;
		}
		const auto t0 = Clock::now();
		job->done = compose(*job, images_);
		const double ms = ms_since(t0);
		std::lock_guard<std::mutex> l(qm_);
		worker_compose_ms_ += ms;
		done_.push_back(std::move(job));
	}
}

void AssetMap::inject() {
	const auto t0 = Clock::now();
	std::deque<std::unique_ptr<Job>> ready;
	{
		std::lock_guard<std::mutex> l(qm_);
		ready.swap(done_);
	}
	for (std::unique_ptr<Job>& job : ready) {
		pending_.erase(job->key);
		st_.assets_pasted += job->pasted;
		if (!job->done) continue;  // no image loaded: the native texels stay
		// Its hash cache entry gone (not drawn for a while): nothing to swap into; a later draw
		// looks it up again. Otherwise uploaded even when not drawn just now: a picture the game
		// draws once and again much later (the VS screen's background) needs it in the entry then.
		if (use_of(job->key) < 0) {
			++st_.inject_dropped;
			debug("gone", job->TEX0, job->rect);
		} else {
			uploads_.push_back(std::move(job));
		}
	}
	size_t budget = kUploadBytesPerVsync;
	while (!uploads_.empty() && budget > 0 && upload_step(&budget)) {
	}
	const double ms = ms_since(t0);
	st_.inject_ms += ms;
	st_.gs_ms += ms;
	frame_ms_ += ms;
}

// The first upload's next rows, within *budget bytes (at least one row); swapped in when its
// texture is complete. False when the budget ran out with rows still to go.
bool AssetMap::upload_step(size_t* budget) {
	Job& job = *uploads_.front();
	const Tex& t = job.out;
	auto finish = [&](bool injected) {
		if (injected) {
			debug("injected", job.TEX0, job.rect);
			++st_.injected;
			++st_.composed;
			const uint64_t w = vsyncs_ - job.vsync;
			st_.wait_vsyncs += w;
			st_.wait_vsyncs_max = std::max(st_.wait_vsyncs_max, w);
		}
		up_tex_ = nullptr;
		up_rows_ = 0;
		uploads_.pop_front();
		return true;
	};
	if (!up_tex_) {
		if (use_of(job.key) < 0) {  // gone meanwhile
			++st_.inject_dropped;
			return finish(false);
		}
		up_tex_ = g_gs_device->CreateTexture(int(t.width), int(t.height), 1, t.format);
		if (!up_tex_) {
			++st_.inject_failed;
			return finish(false);
		}
	}
	const u32 rows = std::clamp<u32>(u32(*budget / std::max<u32>(t.pitch, 1)), 1, t.height - up_rows_);
	if (!up_tex_->Update(GSVector4i(0, int(up_rows_), int(t.width), int(up_rows_ + rows)),
	                     t.data.data() + size_t(up_rows_) * t.pitch, int(t.pitch))) {
		g_gs_device->Recycle(up_tex_);
		++st_.inject_failed;
		return finish(false);
	}
	up_rows_ += rows;
	const size_t bytes = size_t(rows) * t.pitch;
	st_.inject_bytes += bytes;
	*budget = bytes >= *budget ? 0 : *budget - bytes;
	if (up_rows_ < t.height) return false;
	if (use_of(job.key) < 0) {
		g_gs_device->Recycle(up_tex_);
		++st_.inject_dropped;
		return finish(false);
	}
	g_texture_cache->InjectHashCacheTexture(job.key, up_tex_, t.alpha_minmax, false);
	return finish(true);
}

namespace {
ER external_replacement(void* user, const Key& key, const GIFRegTEX0& TEX0, const GIFRegTEXA& TEXA,
                        GSTextureCache::SourceRegion region, bool mipmap, Tex* out) {
	return static_cast<AssetMap*>(user)->timed_lookup(key, TEX0, TEXA, region, mipmap, out);
}
}  // namespace

AssetMap* asset_map_create(const HwOptions& hw, std::string* error) {
	auto* m = new AssetMap(hw.asset_textures_dir, hw.asset_sync, hw.asset_workers, hw.asset_wait_ms);
	if (!m->index(error)) {
		delete m;
		return nullptr;
	}
	GSTextureCache::SetExternalReplacement(&external_replacement, m);
	return m;
}

void asset_map_destroy(AssetMap* m) {
	if (!m) return;
	GSTextureCache::SetExternalReplacement(nullptr, nullptr);
	delete m;
}

void asset_map_note(AssetMap* m, GSState* gs, const AssetNote& n) { m->note(gs, n); }
void asset_map_vsync(AssetMap* m) { m->vsync(); }
AssetStats asset_map_stats(AssetMap* m) { return m ? m->stats() : AssetStats{}; }

}  // namespace rt::gs
