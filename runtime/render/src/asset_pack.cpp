// SPDX-License-Identifier: GPL-3.0-or-later
//
// asset_pack.cpp -- rt_render's replacement pack (asset_pack.h). The index and the .zst reader
// follow the reference build's asset map (runtime/limbs/gs-pin/src/asset_map.cpp AssetMap::index,
// load_zst).
#include "asset_pack.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>

#if RT_RENDER_ZSTD
#include <zstd.h>
#endif

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <pthread.h>
#include <pthread/qos.h>
#endif

namespace rt::render {

namespace {

constexpr size_t kCacheBytes = size_t(3) << 30;  // decoded images kept (the reference build's asset map: the same)
constexpr size_t kPrefetchVariants = 4;          // an asset with more palettes is left to its draws

#if RT_RENDER_ZSTD
bool load_zst(const std::string& path, PackImage* img) {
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
	std::unique_ptr<ZSTD_DCtx, size_t (*)(ZSTD_DCtx*)> dctx(ZSTD_createDCtx(), ZSTD_freeDCtx);
	if (!dctx) return false;
	ZSTD_inBuffer in{c.data(), c.size(), 0};
	auto fill = [&](ZSTD_outBuffer* out) {
		while (out->pos < out->size) {
			const size_t before = in.pos, got = out->pos;
			const size_t r = ZSTD_decompressStream(dctx.get(), out, &in);
			if (ZSTD_isError(r) || (r == 0 && out->pos < out->size)) return false;
			if (in.pos == before && out->pos == got) return false;
		}
		return true;
	};
	uint8_t head[16];
	ZSTD_outBuffer ho{head, sizeof head, 0};
	if (!fill(&ho) || std::memcmp(head, "RTA1", 4) != 0) return false;
	uint32_t w = 0, h = 0;
	std::memcpy(&w, head + 4, 4);
	std::memcpy(&h, head + 8, 4);
	if (w == 0 || h == 0 || w > 16384 || h > 16384) return false;
	img->rgba.resize(size_t(w) * h * 4);
	ZSTD_outBuffer o{img->rgba.data(), img->rgba.size(), 0};
	if (!fill(&o)) return false;
	img->w = w;
	img->h = h;
	return true;
}
#endif

// prefetch_2d's decodes run below the game's threads (the emulation, the GS thread, the render
// thread and the sound feed win the cores while the boot, the title movie or the lobby runs);
// a decode a draw or an upload asked for runs at the normal priority. (Elsewhere: unchanged.)
void background_priority(bool low) {
#if defined(_WIN32)
	SetThreadPriority(GetCurrentThread(), low ? THREAD_PRIORITY_BELOW_NORMAL : THREAD_PRIORITY_NORMAL);
#elif defined(__APPLE__)
	// (back to the class the thread had: the first call, a lowering, notes it)
	static thread_local qos_class_t normal = QOS_CLASS_UNSPECIFIED;
	if (low && normal == QOS_CLASS_UNSPECIFIED) {
		int rel = 0;
		if (pthread_get_qos_class_np(pthread_self(), &normal, &rel) != 0 || normal == QOS_CLASS_UNSPECIFIED)
			normal = QOS_CLASS_DEFAULT;
	}
	pthread_set_qos_class_self_np(low ? QOS_CLASS_UTILITY : normal, 0);
#else
	(void)low;
#endif
}

}  // namespace

std::string AssetPack::base_name(int32_t file, uint32_t offset) {
	char b[48];
	std::snprintf(b, sizeof b, "f%d-%x", file, offset);
	return b;
}

AssetPack::~AssetPack() {
	{
		std::lock_guard<std::mutex> l(m_);
		stop_ = true;
	}
	cv_.notify_all();
	for (std::thread& t : workers_) t.join();
}

bool AssetPack::open(const std::string& dir, int workers, std::string* err,
                     std::function<std::shared_ptr<void>(const PackImage&)> gpu) {
#if !RT_RENDER_ZSTD
	(void)dir;
	(void)workers;
	(void)gpu;
	if (err) *err = "rt_render: this build reads no asset pack (no zstd at build time)";
	return false;
#else
	dir_ = dir;
	gpu_ = std::move(gpu);
	std::unordered_set<std::string> zst, png;
	std::error_code ec;
	for (auto it = std::filesystem::directory_iterator(dir, ec); !ec && it != std::filesystem::directory_iterator();
	     it.increment(ec)) {
		const std::filesystem::path& p = it->path();
		const std::string ext = p.extension().string();
		if (ext == ".zst") zst.insert(p.stem().string());
		else if (ext == ".png") png.insert(p.stem().string());
	}
	for (const std::string& s : png)
		if (!zst.count(s)) ++st_.png_only;
	if (zst.empty()) {
		if (err) *err = "rt_render: no f<file>-<offset>*.zst image in " + dir;
		return false;
	}
	// Whole images first, then the parts of the stems without one.
	std::vector<std::pair<std::string, PackPiece>> parts;
	for (const std::string& stem : zst) {
		const std::string& file = *files_.insert(stem + ".zst").first;
		PackPiece pc;
		const size_t r = stem.rfind("-r");
		if (r != std::string::npos && std::sscanf(stem.c_str() + r, "-r%d-%d-%d-%d", &pc.x0, &pc.y0, &pc.x1, &pc.y1) == 4 &&
		    pc.x1 > pc.x0 && pc.y1 > pc.y0) {
			pc.file = &file;
			parts.emplace_back(stem.substr(0, r), pc);
			continue;
		}
		pc.file = &file;
		pieces_[stem] = {pc};
		++st_.names;
		const size_t c = stem.find("-c");
		variants_[stem.substr(0, c)].push_back(stem);
		int tf = 0, cf = 0;
		unsigned to = 0, co = 0;
		if (c != std::string::npos && std::sscanf(stem.c_str(), "f%d-%x-c%d-%x", &tf, &to, &cf, &co) == 4)
			palettes_.insert(uint64_t(uint32_t(cf)) << 32 | co);
	}
	for (auto& [stem, pc] : parts) {
		auto it = pieces_.find(stem);
		if (it != pieces_.end() && !it->second.empty() && it->second.front().x1 == 0) continue;  // a whole image wins
		if (it == pieces_.end()) {
			const size_t c = stem.find("-c");
			variants_[stem.substr(0, c)].push_back(stem);
			int tf = 0, cf = 0;
			unsigned to = 0, co = 0;
			if (c != std::string::npos && std::sscanf(stem.c_str(), "f%d-%x-c%d-%x", &tf, &to, &cf, &co) == 4)
				palettes_.insert(uint64_t(uint32_t(cf)) << 32 | co);
		}
		pieces_[stem].push_back(pc);
		++st_.names;
	}
	if (FILE* f = std::fopen((dir + "/kinds.tsv").c_str(), "r")) {
		char a[96], k[16], c[32];
		while (std::fscanf(f, "%95s %15s %31s", a, k, c) == 3)
			if (std::strcmp(k, "2d") == 0) two_d_.insert(a);
		std::fclose(f);
	}
	int n = workers;
	if (n <= 0) n = std::clamp(int(std::thread::hardware_concurrency()) - 2, 1, 3);
	bg_max_ = std::max(1, n - 1);
	for (int i = 0; i < n; ++i) workers_.emplace_back([this] { work(); });
	return true;
#endif
}

bool AssetPack::has_asset(int32_t file, uint32_t offset) const { return variants_.count(base_name(file, offset)) != 0; }

bool AssetPack::has_palette(int32_t file, uint32_t offset) const {
	return palettes_.count(uint64_t(uint32_t(file)) << 32 | offset) != 0;
}

const std::vector<PackPiece>* AssetPack::pieces(const std::string& stem) const {
	auto it = pieces_.find(stem);
	return it == pieces_.end() ? nullptr : &it->second;
}

std::shared_ptr<const PackImage> AssetPack::get(const std::string& file, bool urgent) {
	std::lock_guard<std::mutex> l(m_);
	auto it = slots_.find(file);
	if (it != slots_.end()) {
		if (it->second.img) lru_.splice(lru_.begin(), lru_, it->second.lru);
		if (urgent && it->second.loading) {
			auto q = std::find(queue_.begin(), queue_.end(), file);
			if (q != queue_.end()) {
				queue_.erase(q);
				urgent_.push_back(file);
			}
		}
		return it->second.img;
	}
	Slot& s = slots_[file];
	s.loading = true;
	lru_.push_front(file);
	s.lru = lru_.begin();
	(urgent ? urgent_ : queue_).push_back(file);
	cv_.notify_one();
	return nullptr;
}

std::shared_ptr<const PackImage> AssetPack::get_wait(const std::string& file, double ms) {
	if (std::shared_ptr<const PackImage> img = get(file, true)) return img;
	const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(int64_t(std::max(0.0, ms) * 1000.0));
	std::unique_lock<std::mutex> l(m_);
	for (;;) {
		auto it = slots_.find(file);
		if (it == slots_.end() || !it->second.loading) return it == slots_.end() ? nullptr : it->second.img;
		if (cv_done_.wait_until(l, until) == std::cv_status::timeout) {
			it = slots_.find(file);
			return it == slots_.end() || it->second.loading ? nullptr : it->second.img;
		}
	}
}

bool AssetPack::failed(const std::string& file) {
	std::lock_guard<std::mutex> l(m_);
	auto it = slots_.find(file);
	return it != slots_.end() && it->second.failed;
}

void AssetPack::drop(const std::string& file) {
	std::lock_guard<std::mutex> l(m_);
	auto it = slots_.find(file);
	if (it == slots_.end() || it->second.loading) return;
	if (it->second.img) st_.bytes -= size_t(it->second.img->w) * it->second.img->h * 4;
	lru_.erase(it->second.lru);
	slots_.erase(it);
}

void AssetPack::prefetch_asset(int32_t file, uint32_t offset) {
	auto it = variants_.find(base_name(file, offset));
	if (it == variants_.end() || it->second.size() > kPrefetchVariants) return;
	for (const std::string& stem : it->second)
		if (const std::vector<PackPiece>* p = pieces(stem))
			for (const PackPiece& pc : *p) get(*pc.file);
}

void AssetPack::prefetch_2d(size_t budget) {
	if (budget == 0 || two_d_.empty()) return;
	// By file, then offset: the order the game first draws them in (TTT: the title's and the
	// menus' pictures in file 3 first, the VS screen's portraits in files 143-181 later).
	auto key = [](const std::string& stem) {
		int f = 0;
		unsigned o = 0;
		std::sscanf(stem.c_str(), "f%d-%x", &f, &o);
		return std::make_pair(f, o);
	};
	std::vector<std::string> stems(two_d_.begin(), two_d_.end());
	std::sort(stems.begin(), stems.end(), [&](const std::string& a, const std::string& b) {
		const auto ka = key(a), kb = key(b);
		return ka != kb ? ka < kb : a < b;
	});
	std::lock_guard<std::mutex> l(m_);
	pf_budget_ = budget;
	pf_t0_ = std::chrono::steady_clock::now();
	for (const std::string& stem : stems)
		if (const std::vector<PackPiece>* p = pieces(stem))
			for (const PackPiece& pc : *p) {
				background_.push_back(*pc.file);
				++st_.pf_files;
			}
	cv_.notify_all();
}

void AssetPack::pf_finish() {
	st_.pf_done_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - pf_t0_).count();
}

AssetPack::Stats AssetPack::stats() {
	std::lock_guard<std::mutex> l(m_);
	return st_;
}

void AssetPack::work() {
	bool low = false;  // this thread's priority lowered (background_priority)
	for (;;) {
		std::string file;
		bool bg = false;
		{
			std::unique_lock<std::mutex> l(m_);
			for (;;) {
				cv_.wait(l, [&] {
					return stop_ || !urgent_.empty() || !queue_.empty() || (!background_.empty() && bg_active_ < bg_max_);
				});
				if (stop_) return;
				if (!urgent_.empty() || !queue_.empty()) {
					std::deque<std::string>& q = urgent_.empty() ? queue_ : urgent_;
					file = std::move(q.front());
					q.pop_front();
					break;
				}
				// prefetch_2d's next file: not one a draw or an upload already asked for, and none
				// past the budget.
				file = std::move(background_.front());
				background_.pop_front();
				if (st_.pf_bytes >= pf_budget_) background_.clear();
				if (st_.pf_bytes >= pf_budget_ || slots_.count(file)) {
					if (background_.empty() && bg_active_ == 0) pf_finish();
					continue;
				}
				Slot& s = slots_[file];
				s.loading = true;
				lru_.push_front(file);
				s.lru = lru_.begin();
				bg = true;
				++bg_active_;
				break;
			}
		}
		if (bg != low) background_priority(low = bg);
		const auto t0 = std::chrono::steady_clock::now();
		auto img = std::make_shared<PackImage>();
		bool ok = false;
#if RT_RENDER_ZSTD
		ok = load_zst(dir_ + "/" + file, img.get());
#endif
		if (ok && gpu_) {
			img->gpu = gpu_(*img);
			if (img->gpu) std::vector<uint8_t>().swap(img->rgba);
		}
		const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
		std::lock_guard<std::mutex> l(m_);
		st_.decode_ms += ms;
		if (bg) {
			--bg_active_;
			++st_.pf_done;
			if (ok) st_.pf_bytes += size_t(img->w) * img->h * 4;
			if (background_.empty() && bg_active_ == 0)
				pf_finish();
			else
				cv_.notify_one();  // (the next background file, when no other job woke a worker)
		}
		auto it = slots_.find(file);
		if (it == slots_.end()) continue;
		it->second.loading = false;
		if (ok) {
			++st_.decoded;
			st_.bytes += size_t(img->w) * img->h * 4;
			it->second.img = std::move(img);
		} else {
			++st_.failed;
			it->second.failed = true;
		}
		cv_done_.notify_all();
		// The least recently used decoded images go past the budget (a later draw decodes again).
		while (st_.bytes > kCacheBytes && lru_.size() > 1) {
			auto old = slots_.find(lru_.back());
			if (old == slots_.end() || old->second.loading) break;
			if (old->second.img) st_.bytes -= size_t(old->second.img->w) * old->second.img->h * 4;
			++st_.evicted;
			slots_.erase(old);
			lru_.pop_back();
		}
	}
}

}  // namespace rt::render
