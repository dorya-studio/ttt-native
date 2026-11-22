// SPDX-License-Identifier: GPL-3.0-or-later
//
// asset_pack.h -- rt_render's replacement pack (R2):
// the folder of rt-boot --gs-asset-textures (tools/ttt_tex/asset_pack.py) indexed by asset name,
// its images decoded on worker threads. Internal to rt_render.
//
// Names, as the reference build's asset map reads them (runtime/limbs/gs-pin/src/asset_map.cpp):
//   f<file>-<offset hex>[-c<clut file>-<clut offset hex>].zst   the image of a whole asset (with
//                                                                 that palette for indexed ones)
//   <one of the above>-r<x0>-<y0>-<x1>-<y1>.zst                   the image of that rectangle of it
// The .zst form (one zstd frame: "RTA1", width, height, 0, then RGBA8 rows, alpha in the PS2
// range, 0x80 opaque) is the only one read here; a .png-only image is counted, not drawn.
#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace rt::render {

struct PackImage {
	uint32_t w = 0, h = 0;
	std::vector<uint8_t> rgba;  // w * h * 4 (empty once a GPU texture holds it)
	std::shared_ptr<void> gpu;  // the texture the workers made (AssetPack::set_gpu)
};

// One image of an asset: the asset's texel rectangle it covers (the whole asset or a part).
struct PackPiece {
	int32_t x0 = 0, y0 = 0, x1 = 0, y1 = 0;  // asset texels (x1, y1 exclusive); x1 == 0: the whole asset
	const std::string* file = nullptr;       // in the pack folder
};

class AssetPack {
public:
	AssetPack() = default;
	~AssetPack();
	AssetPack(const AssetPack&) = delete;
	AssetPack& operator=(const AssetPack&) = delete;

	// Indexes `dir` and starts `workers` decoding threads (0: 3). False with *err when the folder
	// has no image or this build cannot read the pack (no zstd). `gpu` (any thread): the decoded
	// image's GPU texture, made on the worker that decoded it (its pixels then dropped).
	bool open(const std::string& dir, int workers, std::string* err,
	          std::function<std::shared_ptr<void>(const PackImage&)> gpu = nullptr);

	// Whether any image belongs to the texture asset (file, offset), with any palette.
	bool has_asset(int32_t file, uint32_t offset) const;
	// Whether any image pairs a texture asset with the palette asset (file, offset).
	bool has_palette(int32_t file, uint32_t offset) const;
	// The pieces of the image named `stem` (f<file>-<offset>[-c...]): the whole image, else its
	// parts. Empty: none.
	const std::vector<PackPiece>* pieces(const std::string& stem) const;

	// The decoded image of a pack file, or null while it is being decoded (queued once; `urgent`
	// goes before the others) or when it failed (failed() then says so).
	std::shared_ptr<const PackImage> get(const std::string& file, bool urgent = false);
	bool failed(const std::string& file);
	// get() that waits at most `ms` for the decode (a 2D picture drawn once and kept).
	std::shared_ptr<const PackImage> get_wait(const std::string& file, double ms);
	// Whether the image named `stem` is 2D (kinds.tsv of asset_pack.py; without it, none is).
	bool two_d(const std::string& stem) const { return two_d_.count(stem) != 0; }
	// The decoded copy of a file is not needed any more (its texture is on the GPU); a later get()
	// decodes it again.
	void drop(const std::string& file);
	// Every image of the texture asset decoded ahead (an upload was just noted), when it has few.
	void prefetch_asset(int32_t file, uint32_t offset);
	// The 2D images (kinds.tsv) decoded in the background from now on, after everything a draw or an
	// upload asked for, on at most all workers but one (so a draw's image never waits behind them)
	// and below the game's threads: by file and offset (the order the game first draws them in),
	// within `budget` decoded bytes (RGBA8, held as GPU textures until drawn). Called once after
	// open(), so a 2D picture's first draw (the title, the menus, the VS screen's portraits, an
	// online match's select after the lobby) finds it ready. Render-only.
	void prefetch_2d(size_t budget);

	struct Stats {
		uint64_t names = 0, decoded = 0, failed = 0, png_only = 0, evicted = 0;
		double decode_ms = 0;
		size_t bytes = 0;
		// prefetch_2d: the files queued, their decoded bytes (the image headers' sizes), those done.
		uint64_t pf_files = 0, pf_done = 0;
		size_t pf_bytes = 0;
		double pf_done_ms = 0;  // since prefetch_2d() when the last one was done (0: not yet)
	};
	Stats stats();

private:
	void work();
	void pf_finish();  // (m_ held) the last prefetch_2d file is done
	static std::string base_name(int32_t file, uint32_t offset);

	std::string dir_;
	std::function<std::shared_ptr<void>(const PackImage&)> gpu_;
	std::unordered_map<std::string, std::vector<PackPiece>> pieces_;  // stem -> its images
	std::unordered_set<std::string> files_;                           // (the strings pieces point into)
	std::unordered_map<std::string, std::vector<std::string>> variants_;  // f<file>-<offset> -> its stems
	std::unordered_set<uint64_t> palettes_;                               // palette assets with images
	std::unordered_set<std::string> two_d_;

	std::mutex m_;
	std::condition_variable cv_, cv_done_;
	std::vector<std::thread> workers_;
	bool stop_ = false;
	std::deque<std::string> urgent_, queue_, background_;  // background_: prefetch_2d's
	int bg_max_ = 1, bg_active_ = 0;
	size_t pf_budget_ = 0;
	std::chrono::steady_clock::time_point pf_t0_;
	struct Slot {
		std::shared_ptr<const PackImage> img;
		bool loading = false, failed = false;
		std::list<std::string>::iterator lru;
	};
	std::unordered_map<std::string, Slot> slots_;
	std::list<std::string> lru_;
	Stats st_;
};

}  // namespace rt::render
