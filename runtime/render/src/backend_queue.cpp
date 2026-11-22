// SPDX-License-Identifier: GPL-3.0-or-later
//
// A backend that records the renderer's calls and has another backend execute them on a thread of
// its own (R7b of the GS/GIF removal): the GS thread then spends no time in the graphics driver.
// On D3D11 the driver's share of a fight VBLANK (the context's state calls, maps and draws) was
// about a sixth of the GS thread's time on an RX 580 PC.
//
// The calls are recorded in stream order into a batch (the draws' data copied into the batch's
// bytes) and the batch is handed over at each present; the render thread executes the batches in
// order on the inner backend. At most kMaxQueued batches wait, so the GS thread runs at most that
// many frames ahead. Texture ids are the queue's (it hands them out at once, the inner backend's
// are mapped on the render thread). A read (read_texture, read_picture) waits until the render
// thread has executed everything, then reads on the caller's thread. make_image and decode_image
// (any thread, no context) go straight to the inner backend.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <cstdint>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <pthread.h>
#endif

#include "backend.h"

namespace rt::render {

namespace {

class QueuedBackend final : public Backend {
public:
	explicit QueuedBackend(std::unique_ptr<Backend> in) : in_(std::move(in)) {}
	~QueuedBackend() override {
		if (thread_.joinable()) {
			hand_over();
			{
				std::lock_guard<std::mutex> l(m_);
				stop_ = true;
			}
			cv_.notify_all();
			thread_.join();
		}
		in_.reset();
	}

	bool open(void* layer, bool vsync, bool overlay, std::string* err) override {
		if (!in_->open(layer, vsync, overlay, err)) return false;
		rec_ = take_batch();
		thread_ = std::thread([this] { run(); });
		return true;
	}
	const char* name() const override { return in_->name(); }

	int create_texture(uint32_t w, uint32_t h, TexFmt f, bool target, const void* data, size_t row_bytes) override {
		Cmd& c = push(Cmd::kCreate);
		c.id = ++next_;
		c.w = w;
		c.h = h;
		c.fmt = f;
		c.target = target;
		c.row_bytes = row_bytes;
		c.off = data ? put(data, size_t(std::max(1u, h)) * row_bytes) : kNone;
		return c.id;
	}
	int create_scratch_depth(uint32_t w, uint32_t h) override {
		Cmd& c = push(Cmd::kScratch);
		c.id = ++next_;
		c.w = w;
		c.h = h;
		return c.id;
	}
	void release_texture(int id) override {
		Cmd& c = push(Cmd::kRelease);
		c.id = id;
	}
	void update_texture(int id, Rect r, const void* data, size_t row_bytes) override {
		if (r.w <= 0 || r.h <= 0) return;
		Cmd& c = push(Cmd::kUpdate);
		c.id = id;
		c.r = r;
		c.row_bytes = row_bytes;
		c.off = put(data, size_t(r.h) * row_bytes);
		big_check();
	}
	void copy_texture(int dst, int src, Rect r, int dx, int dy) override {
		Cmd& c = push(Cmd::kCopy);
		c.id = dst;
		c.id2 = src;
		c.r = r;
		c.dx = dx;
		c.dy = dy;
	}
	void stretch_texture(int dst, int src) override {
		Cmd& c = push(Cmd::kStretch);
		c.id = dst;
		c.id2 = src;
	}
	void draw(const DrawCall& d) override { record_draw(d, nullptr); }
	// The vertices change hands: the command's vector (emptied when it was executed, its capacity
	// kept) for the caller's.
	void draw_fv(DrawCall& d, std::vector<FastVtx>& fv) override {
		d.fv = fv.data();
		d.nv = uint32_t(fv.size());
		record_draw(d, &fv);
	}
	// Raw primitives (above scale 1): taken from the caller as the vertices are, made into vertices
	// on the render thread (DrawCall::expand).
	bool takes_raw() const override { return true; }
	void draw_raw(DrawCall& d, std::vector<RawPrim>& prims) override {
		Cmd& c = push(Cmd::kDraw);
		c.d = d;
		c.pal = d.palette ? put_palette(d.palette) : kNone;
		// A plain swap: the caller gets this slot's (emptied) vector. No reserve to the caller's
		// capacity: that made every command slot of every batch keep the largest capacity seen
		// (committed, mostly untouched memory: 18 GB of commit and std::bad_alloc on the GS thread
		// after a minute of play on Windows).
		c.rawv.swap(prims);
		c.own_raw = true;
	}
	// (GS thread load: the caller's vector is the slot's emptied one after each draw, sized
	// for whatever that slot drew before, so a batch larger than that grew again by doubling: 9% of the
	// snow stage's GS thread.) When the caller's vector is full, its primitives move into a larger
	// vector, if there is one: first the largest of the next kLookSlots unused slots of the batch being
	// recorded (a frame's commands come in about the same order every frame, so the slot this draw is
	// about to take held a draw of about its size), then for a big batch the largest of the pool of big
	// vectors executed draws left (trim). The caller's old vector goes in the other's place, so the
	// slots' storage stays bounded as before; the pool holds at most kRawPool vectors and
	// kRawPoolBytes.
	void grow_raw(std::vector<RawPrim>& prims) override {
		const int cls = prims.capacity() * sizeof(RawPrim) < kKeepBytes ? 0 : 1;
		if (prof_) ++grow_n_[cls][0];
		std::vector<RawPrim>* best = nullptr;
		for (size_t j = rec_->n; j < rec_->cmds.size() && j < rec_->n + kLookSlots; ++j) {
			std::vector<RawPrim>& v = rec_->cmds[j].rawv;
			if (v.capacity() > prims.capacity() && (!best || v.capacity() > best->capacity())) best = &v;
		}
		if (best) {
			best->clear();
			best->insert(best->end(), prims.begin(), prims.end());
			prims.swap(*best);
			best->clear();
			if (prof_) ++grow_n_[cls][1];
			return;
		}
		if (prims.capacity() * sizeof(RawPrim) < kKeepBytes) return;
		std::vector<RawPrim> v;
		{
			std::lock_guard<std::mutex> l(pool_m_);
			size_t b = raw_pool_.size();
			for (size_t i = 0; i < raw_pool_.size(); ++i)
				if (raw_pool_[i].capacity() > prims.capacity() &&
				    (b == raw_pool_.size() || raw_pool_[i].capacity() > raw_pool_[b].capacity()))
					b = i;
			if (prof_) pool_seen_ += raw_pool_.size();
			if (b == raw_pool_.size()) return;
			if (prof_) ++grow_n_[cls][2];
			raw_pool_bytes_ -= raw_pool_[b].capacity() * sizeof(RawPrim);
			v.swap(raw_pool_[b]);
			raw_pool_[b].swap(raw_pool_.back());
			raw_pool_.pop_back();
		}
		v.insert(v.end(), prims.begin(), prims.end());
		prims.swap(v);
		v.clear();
		pool_put(std::move(v));  // (the caller's old vector, when it is big enough to keep)
	}
	void record_draw(const DrawCall& d, std::vector<FastVtx>* fv) {
		Cmd& c = push(Cmd::kDraw);
		c.d = d;
		c.pal = d.palette ? put_palette(d.palette) : kNone;
		if (d.skin) {
			const SkinDraw& k = *d.skin;
			c.skin = put(&k, sizeof k);
			c.bones = put_bones(k);
			c.pass = k.pass ? put(k.pass, 56 * sizeof(float)) : kNone;
			c.model = model(k);
		} else if (d.fv && fv) {
			c.fvv.swap(*fv);  // (a plain swap, as draw_raw)
			c.own_fv = true;
		} else if (d.fv) {
			c.v = put(d.fv, size_t(d.nv) * sizeof(FastVtx));
		} else {
			c.v = d.v ? put(d.v, size_t(d.nv) * sizeof(GpuVertex)) : kNone;
			c.tris = d.tris ? put(d.tris, size_t(d.nv / 3) * sizeof(TriRec)) : kNone;
		}
		big_check();
	}
	void present(const PresentDesc& p) override {
		Cmd& c = push(Cmd::kPresent);
		c.p = p;
		++frames_;
		hand_over();
	}
	void set_drawable_size(uint32_t w, uint32_t h) override {
		call([this, w, h] { in_->set_drawable_size(w, h); });
	}
	bool read_texture(int id, Rect r, std::vector<uint8_t>* out) override {
		drain();
		return in_->read_texture(inner(id), r, out);
	}
	std::shared_ptr<void> make_image(uint32_t w, uint32_t h, const void* rgba) override { return in_->make_image(w, h, rgba); }
	int adopt_image(const std::shared_ptr<void>& img) override {
		if (!img) return 0;
		const int id = ++next_;
		std::shared_ptr<void> keep = img;
		call([this, id, keep] {
			const int t = in_->adopt_image(keep);
			if (t) ids_[id] = t;
		});
		return id;
	}
	void set_gpu_done(std::function<void(uint64_t, double)> fn) override {
		call([this, fn] { in_->set_gpu_done(fn); });
	}
	void set_present_step(std::function<void(uint64_t, int, double)> fn) override {
		call([this, fn] { in_->set_present_step(fn); });
	}
	bool reports_present_steps() const override { return in_->reports_present_steps(); }
	// The inner backend's GPU and present times, this queue's waits and the render thread's work
	// (its present calls taken out of the execution time).
	void times(BackendTimes* t) const override {
		in_->times(t);
		t->submit_wait_ns = submit_wait_ns_.load(std::memory_order_relaxed);
		t->idle_ns = idle_ns_.load(std::memory_order_relaxed);
		const uint64_t ex = exec_ns_.load(std::memory_order_relaxed);
		t->exec_ns = ex > t->present_ns ? ex - t->present_ns : 0;
	}
	void set_sync_interval(int n) override {
		call([this, n] { in_->set_sync_interval(n); });
	}
	void skip_next_present() override {
		call([this] { in_->skip_next_present(); });
	}
	bool read_picture(const PresentDesc& p, uint32_t w, uint32_t h, std::vector<uint8_t>* out) override {
		drain();
		PresentDesc q = p;
		q.src = inner(p.src);
		q.ui_atlas = inner(p.ui_atlas);
		return in_->read_picture(q, w, h, out);
	}
	bool decode_image(const std::string& path, uint32_t* w, uint32_t* h, std::vector<uint8_t>* rgba) override {
		return in_->decode_image(path, w, h, rgba);
	}
	void set_font(int src, int cls, int map) override {
		call([this, src, cls, map] { in_->set_font(inner(src), inner(cls), inner(map)); });
	}
	void set_fast_scaled(bool on) override {
		call([this, on] { in_->set_fast_scaled(on); });
	}

private:
	static constexpr size_t kNone = ~size_t(0);
	// A command slot keeps its vectors' storage for the next use up to these sizes (bytes); a larger
	// one (a rare big draw) is freed after its draw, so the slots' storage stays bounded.
	static constexpr size_t kKeepBytes = size_t(64) << 10;
	// Big raw-primitive vectors kept for the caller (trim, grow_raw): at most this many and bytes (the
	// snow stage: about 6 draws past kKeepBytes a frame, a few frames in flight).
	static constexpr size_t kRawPool = 64;
	static constexpr size_t kLookSlots = 16;  // unused slots grow_raw looks at
	static constexpr size_t kRawPoolBytes = size_t(64) << 20;
	static constexpr size_t kMaxQueued = 2;            // batches waiting (frames the GS thread may run ahead)
	static constexpr size_t kBigBatch = size_t(96) << 20;  // bytes: a batch this large is handed over early

	// A fighter list's static arrays as the queue copied them (a list may be rebuilt at the same
	// address after the call returns).
	struct ModelCopy {
		uint64_t key = 0;
		size_t vbytes = 0, tbytes = 0, sbytes = 0;
		std::vector<uint8_t> verts, tris, strips;
		uint64_t used = 0;
	};
	struct Cmd {
		enum Kind : uint8_t { kCreate, kScratch, kRelease, kUpdate, kCopy, kStretch, kDraw, kPresent, kCall } kind = kDraw;
		int id = 0, id2 = 0, dx = 0, dy = 0;
		uint32_t w = 0, h = 0;
		TexFmt fmt = TexFmt::RGBA8U;
		bool target = false;
		Rect r;
		size_t row_bytes = 0, off = kNone;
		DrawCall d;
		size_t pal = kNone, v = kNone, tris = kNone, skin = kNone, bones = kNone, pass = kNone;
		std::shared_ptr<const ModelCopy> model;
		std::vector<FastVtx> fvv;  // a draw's vertices taken from the caller (draw_fv), or made from rawv
		std::vector<RawPrim> rawv;  // a draw's raw primitives (draw_raw)
		bool own_fv = false, own_raw = false;
		PresentDesc p;
		std::function<void()> fn;
	};
	// Bytes that grow without being zeroed first (the copies fill them).
	struct Bytes {
		std::unique_ptr<uint8_t[]> p;
		size_t size = 0, cap = 0;
		uint8_t* data() { return p.get(); }
		void clear() { size = 0; }
		void grow(size_t need) {
			if (need <= cap) return;
			const size_t c = std::max(need, std::max(cap * 2, size_t(1) << 20));
			std::unique_ptr<uint8_t[]> q(new uint8_t[c]);
			if (size) std::memcpy(q.get(), p.get(), size);
			p = std::move(q);
			cap = c;
		}
	};
	struct Batch {
		std::vector<Cmd> cmds;
		size_t n = 0;  // commands in use (the vector keeps its elements for reuse)
		Bytes data;
		// Within the batch: the bones last copied for a fighter batch, the last palette.
		std::unordered_map<const void*, std::pair<const float*, size_t>> bones;
		size_t pal = kNone;
	};

	Cmd& push(Cmd::Kind k) {
		if (rec_->n == rec_->cmds.size()) rec_->cmds.emplace_back();
		Cmd& c = rec_->cmds[rec_->n++];
		c.kind = k;
		c.off = c.pal = c.v = c.tris = c.skin = c.bones = c.pass = kNone;
		c.own_fv = c.own_raw = false;
		return c;
	}
	size_t put(const void* p, size_t n) {
		Bytes& d = rec_->data;
		const size_t off = (d.size + 15) & ~size_t(15);
		d.grow(off + n);
		if (n) std::memcpy(d.data() + off, p, n);
		d.size = off + n;
		return off;
	}
	// The draw's palette: the batch's last one again when the same.
	size_t put_palette(const uint32_t* pal) {
		Batch& b = *rec_;
		if (b.pal != kNone && std::memcmp(b.data.data() + b.pal, pal, 1024) == 0) return b.pal;
		b.pal = put(pal, 1024);
		return b.pal;
	}
	// A fighter batch's bones: copied once per batch of commands (the inner backend uploads them once
	// per batch and frame too).
	size_t put_bones(const SkinDraw& k) {
		if (!k.bones || !k.bone_floats) return kNone;
		auto it = rec_->bones.find(k.batch);
		if (it != rec_->bones.end() && it->second.first == k.bones &&
		    std::memcmp(rec_->data.data() + it->second.second, k.bones, k.bone_floats * sizeof(float)) == 0)
			return it->second.second;
		const size_t off = put(k.bones, k.bone_floats * sizeof(float));
		rec_->bones[k.batch] = {k.bones, off};
		return off;
	}
	void call(std::function<void()> fn) {
		Cmd& c = push(Cmd::kCall);
		c.fn = std::move(fn);
	}
	void big_check() {
		if (rec_->data.size > kBigBatch) hand_over();
	}
	std::shared_ptr<const ModelCopy> model(const SkinDraw& k) {
		std::shared_ptr<ModelCopy>& slot = models_[k.model];
		if (!slot || slot->key != k.model_key || slot->vbytes != k.verts_bytes || slot->tbytes != k.tris_bytes ||
		    slot->sbytes != k.strips_bytes) {
			auto m = std::make_shared<ModelCopy>();
			m->key = k.model_key;
			m->vbytes = k.verts_bytes;
			m->tbytes = k.tris_bytes;
			m->sbytes = k.strips_bytes;
			auto cp = [](const void* p, size_t n, std::vector<uint8_t>& o) {
				if (p && n) o.assign(static_cast<const uint8_t*>(p), static_cast<const uint8_t*>(p) + n);
			};
			cp(k.verts, k.verts_bytes, m->verts);
			cp(k.tris, k.tris_bytes, m->tris);
			cp(k.strips, k.strips_bytes, m->strips);
			m->used = frames_;
			slot = m;
			if (models_.size() > 256) {  // (lists not drawn for a long time; in-flight batches hold their own)
				for (auto it = models_.begin(); it != models_.end();) {
					if (frames_ - it->second->used > 1200) it = models_.erase(it);
					else ++it;
				}
			}
			std::shared_ptr<ModelCopy>& again = models_[k.model];
			again = m;
			return m;
		}
		slot->used = frames_;
		return slot;
	}

	// (render thread) A slot's vectors above kKeepBytes freed; a big raw vector goes to raw_pool_ for
	// the caller's next big batch (grow_raw) while the pool has room.
	void trim(Cmd& c) {
		if (c.fvv.capacity() * sizeof(FastVtx) > kKeepBytes) std::vector<FastVtx>().swap(c.fvv);
		if (c.rawv.capacity() * sizeof(RawPrim) > kKeepBytes) {
			c.rawv.clear();
			std::vector<RawPrim> v;
			v.swap(c.rawv);
			pool_put(std::move(v));
		}
	}
	// An emptied raw-primitive vector above kKeepBytes into raw_pool_: while it has room, else in place
	// of smaller ones (the pool keeps the largest; it filled with vectors just past kKeepBytes, none
	// larger than the caller's, in the snow stage's first build).
	void pool_put(std::vector<RawPrim>&& v) {
		const size_t bytes = v.capacity() * sizeof(RawPrim);
		if (bytes <= kKeepBytes || bytes > kRawPoolBytes) return;
		std::vector<RawPrim> drop;  // (freed after the lock)
		std::lock_guard<std::mutex> l(pool_m_);
		while (!raw_pool_.empty() && (raw_pool_.size() >= kRawPool || raw_pool_bytes_ + bytes > kRawPoolBytes)) {
			size_t lo = 0;
			for (size_t i = 1; i < raw_pool_.size(); ++i)
				if (raw_pool_[i].capacity() < raw_pool_[lo].capacity()) lo = i;
			if (raw_pool_[lo].capacity() >= v.capacity()) return;
			raw_pool_bytes_ -= raw_pool_[lo].capacity() * sizeof(RawPrim);
			drop.clear();
			drop.shrink_to_fit();
			drop.swap(raw_pool_[lo]);
			raw_pool_[lo].swap(raw_pool_.back());
			raw_pool_.pop_back();
		}
		raw_pool_.push_back(std::move(v));
		raw_pool_bytes_ += bytes;
	}

	std::unique_ptr<Batch> take_batch() {
		std::lock_guard<std::mutex> l(m_);
		if (free_.empty()) return std::make_unique<Batch>();
		std::unique_ptr<Batch> b = std::move(free_.back());
		free_.pop_back();
		return b;
	}
	void hand_over() {
		if (!rec_ || rec_->n == 0) return;
		{
			std::unique_lock<std::mutex> l(m_);
			if (queue_.size() >= kMaxQueued) {
				const auto w0 = std::chrono::steady_clock::now();
				done_cv_.wait(l, [&] { return queue_.size() < kMaxQueued; });
				submit_wait_ns_.fetch_add(ns_since(w0), std::memory_order_relaxed);
			}
			queue_.push_back(std::move(rec_));
		}
		cv_.notify_one();
		rec_ = take_batch();
	}
	// Everything recorded is executed and the render thread waits: the inner backend may be used here.
	void drain() {
		hand_over();
		std::unique_lock<std::mutex> l(m_);
		done_cv_.wait(l, [&] { return queue_.empty() && !busy_; });
	}

	int inner(int id) const {
		if (id <= 0) return id;
		auto it = ids_.find(id);
		return it == ids_.end() ? 0 : it->second;
	}

	void run() {
#if defined(_WIN32)
		SetThreadDescription(GetCurrentThread(), L"rt-render");
#elif defined(__APPLE__)
		pthread_setname_np("rt-render");
#endif
		for (;;) {
			std::unique_ptr<Batch> b;
			{
				std::unique_lock<std::mutex> l(m_);
				if (!stop_ && queue_.empty()) {
					const auto w0 = std::chrono::steady_clock::now();
					cv_.wait(l, [&] { return stop_ || !queue_.empty(); });
					idle_ns_.fetch_add(ns_since(w0), std::memory_order_relaxed);
				}
				if (queue_.empty()) return;  // (stop_)
				b = std::move(queue_.front());
				queue_.pop_front();
				busy_ = true;
			}
			const auto x0 = std::chrono::steady_clock::now();
			execute(*b);
			exec_ns_.fetch_add(ns_since(x0), std::memory_order_relaxed);
			b->n = 0;
			b->data.clear();
			b->bones.clear();
			b->pal = kNone;
			{
				std::lock_guard<std::mutex> l(m_);
				busy_ = false;
				free_.push_back(std::move(b));
			}
			done_cv_.notify_all();
		}
	}

	// ---- merging (the D3D11 draw cost) ----
	// Draws of raw primitives (above scale 1) with the same state are drawn as one where that leaves
	// every pixel's sequence of writes as it was: a later draw joins an earlier one's group only when
	// it meets none of the draws in between (and is not after any other command, nor a draw of another
	// target), so whatever it covers sees the same draws before it; with an alpha test (two passes in
	// the backend) it must also meet none of its group, since the passes then go over the whole group.
	// Stage 6 (the temple hall) draws each object three times (texture, light map, a third pass), so
	// consecutive draws never share a state there; across objects about half do. RT_RENDER_NO_MERGE=1:
	// each draw by itself. (Bisecting: RT_RENDER_MERGE_LIMIT=N merges a batch at most, RT_RENDER_MERGE_AT=B
	// prints batch B's merges.)
	static constexpr uint32_t kEnd = ~uint32_t(0);
	static constexpr int kLook = 32;          // groups looked back at
	static constexpr uint32_t kAteTris = 256;  // an alpha-tested group's triangles at most (the backend's order runs)
	struct MGroup {
		uint32_t first = 0, last = 0, tris = 0;
		int32_t box[4] = {};
		bool ok = false;
	};
	std::vector<uint32_t> mnext_;  // per command: the next member of its group (kEnd: none)
	std::vector<uint8_t> mskip_;   // per command: drawn with an earlier member
	std::vector<MGroup> mgroups_;
	std::vector<RawPrim> mraw_;
	std::vector<FastVtx> mfv_;
	const bool merge_ = std::getenv("RT_RENDER_NO_MERGE") == nullptr;
	uint64_t merged_ = 0, mbatch_ = 0;

	static bool mergeable(const Cmd& c) {
		if (c.kind != Cmd::kDraw || !c.own_raw || c.skin != kNone || c.rawv.empty()) return false;
		const DrawU& u = c.d.u;
		// (no draw that may sample its own target, nor one the backend may make a clear of, nor the
		// "over" blends whose target copies are per draw)
		if (c.d.src && c.d.src == c.d.color) return false;
		if ((u.flags & (DrawU::kTme | DrawU::kAbe | DrawU::kFge)) == 0 && u.fbmsk == 0) return false;
		const bool abe = (u.flags & DrawU::kAbe) != 0;
		if (abe && u.ba == 0 && u.bb == 1 && u.bd == 1 && (u.bc == 0 || u.bc == 2)) return false;
		return true;
	}
	static bool same_state(const Batch& b, const Cmd& a, const Cmd& c) {
		const DrawCall &x = a.d, &y = c.d;
		if (x.color != y.color || x.depth != y.depth || x.src != y.src || x.rgba != y.rgba || x.raw_sx != y.raw_sx ||
		    x.raw_sy != y.raw_sy || x.expand != y.expand || x.scissor.x != y.scissor.x || x.scissor.y != y.scissor.y ||
		    x.scissor.w != y.scissor.w || x.scissor.h != y.scissor.h)
			return false;
		if (std::memcmp(&x.u, &y.u, sizeof x.u) != 0 || std::memcmp(x.rep_tex, y.rep_tex, sizeof x.rep_tex) != 0 ||
		    std::memcmp(x.rep_rect, y.rep_rect, sizeof x.rep_rect) != 0)
			return false;
		if ((a.pal == kNone) != (c.pal == kNone)) return false;
		return a.pal == c.pal || a.pal == kNone || std::memcmp(b.data.p.get() + a.pal, b.data.p.get() + c.pal, 1024) == 0;
	}
	// The box of a draw's vertices in GS 12.4 units (rows with the target offset), one GS pixel wider
	// each way.
	static void raw_box(const Cmd& c, int32_t* box) {
		int32_t x0 = INT32_MAX, y0 = INT32_MAX, x1 = INT32_MIN, y1 = INT32_MIN;
		for (const RawPrim& p : c.rawv) {
			for (int k = 0; k < (p.sprite ? 2 : 3); ++k) {
				const int32_t x = p.v[k].x, y = p.v[k].y + p.yoff16;
				x0 = std::min(x0, x);
				x1 = std::max(x1, x);
				y0 = std::min(y0, y);
				y1 = std::max(y1, y);
			}
		}
		box[0] = x0 - 16;
		box[1] = y0 - 16;
		box[2] = x1 + 16;
		box[3] = y1 + 16;
	}
	static bool boxes_meet(const int32_t* a, const int32_t* b) { return a[0] <= b[2] && b[0] <= a[2] && a[1] <= b[3] && b[1] <= a[3]; }
	void plan_merges(Batch& b) {
		++mbatch_;
		static const long limit = std::getenv("RT_RENDER_MERGE_LIMIT") ? std::atol(std::getenv("RT_RENDER_MERGE_LIMIT")) : -1;
		static const long log_at = std::getenv("RT_RENDER_MERGE_AT") ? std::atol(std::getenv("RT_RENDER_MERGE_AT")) : -1;
		long nm = 0;
		mnext_.assign(b.n, kEnd);
		mskip_.assign(b.n, 0);
		mgroups_.clear();
		for (size_t i = 0; i < b.n; ++i) {
			const Cmd& c = b.cmds[i];
			if (c.kind != Cmd::kDraw) {
				mgroups_.clear();  // (nothing moves across another command)
				continue;
			}
			MGroup m;
			m.first = m.last = uint32_t(i);
			m.ok = mergeable(c);
			m.tris = c.d.nv / 3;
			if (m.ok) raw_box(c, m.box);
			const bool ate = (c.d.u.flags & DrawU::kAte) != 0 && c.d.u.atst != 1;
			bool joined = false;
			if (m.ok) {
				for (int g = int(mgroups_.size()) - 1, steps = 0; g >= 0 && steps < kLook; --g, ++steps) {
					MGroup& G = mgroups_[size_t(g)];
					const Cmd& f = b.cmds[G.first];
					const bool meets = !G.ok || f.d.color != c.d.color || f.d.depth != c.d.depth || boxes_meet(G.box, m.box);
					if (meets) break;
					if (same_state(b, f, c) && (!ate || G.tris + m.tris <= kAteTris) && (limit < 0 || nm < limit)) {
						++nm;
						if (long(mbatch_) == log_at) {
							const DrawU& u = c.d.u;
							std::fprintf(stderr,
							             "merge %ld: cmd %u into %u (groups back %d) color %d src %d flags 0x%x blend %u%u%u%u atst %u afail %u ztst %u fpsm %u kind %u "
							             "nv %u box %d,%d-%d,%d group %d,%d-%d,%d\n",
							             nm, unsigned(i), G.first, steps, c.d.color, c.d.src, u.flags, u.ba, u.bb, u.bc, u.bd, u.atst, u.afail, u.ztst,
							             u.fpsm, u.tex_kind, c.d.nv, m.box[0], m.box[1], m.box[2], m.box[3], G.box[0], G.box[1], G.box[2], G.box[3]);
						}
						mnext_[G.last] = uint32_t(i);
						mskip_[i] = 1;
						G.last = uint32_t(i);
						G.tris += m.tris;
						G.box[0] = std::min(G.box[0], m.box[0]);
						G.box[1] = std::min(G.box[1], m.box[1]);
						G.box[2] = std::max(G.box[2], m.box[2]);
						G.box[3] = std::max(G.box[3], m.box[3]);
						joined = true;
						++merged_;
						break;
					}
				}
			}
			if (!joined) mgroups_.push_back(m);
		}
	}

	void execute(Batch& b) {
		const uint8_t* base = b.data.data();
		auto at = [&](size_t off) -> const void* { return off == kNone ? nullptr : base + off; };
		if (merge_) plan_merges(b);
		for (size_t i = 0; i < b.n; ++i) {
			Cmd& c = b.cmds[i];
			if (merge_ && mskip_[i]) continue;  // (drawn with its group)
			const auto k0 = prof_ ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point();
			struct KindTime {
				QueuedBackend* q;
				Cmd::Kind k;
				std::chrono::steady_clock::time_point t0;
				~KindTime() {
					if (q->prof_) {
						q->prof_kind_[k] += ns_since(t0);
						++q->prof_kind_n_[k];
					}
				}
			} kt{this, c.kind, k0};
			switch (c.kind) {
			case Cmd::kCreate: {
				const int t = in_->create_texture(c.w, c.h, c.fmt, c.target, at(c.off), c.row_bytes);
				if (t) ids_[c.id] = t;
				break;
			}
			case Cmd::kScratch: {
				const int t = in_->create_scratch_depth(c.w, c.h);
				if (t) ids_[c.id] = t;
				break;
			}
			case Cmd::kRelease: {
				auto it = ids_.find(c.id);
				if (it != ids_.end()) {
					in_->release_texture(it->second);
					ids_.erase(it);
				}
				break;
			}
			case Cmd::kUpdate: in_->update_texture(inner(c.id), c.r, at(c.off), c.row_bytes); break;
			case Cmd::kCopy: in_->copy_texture(inner(c.id), inner(c.id2), c.r, c.dx, c.dy); break;
			case Cmd::kStretch: in_->stretch_texture(inner(c.id), inner(c.id2)); break;
			case Cmd::kDraw: {
				DrawCall d = c.d;
				d.color = inner(d.color);
				d.depth = inner(d.depth);
				d.src = inner(d.src);
				d.rgba = inner(d.rgba);
				for (int k = 0; k < kMaxReps; ++k) d.rep_tex[k] = inner(d.rep_tex[k]);
				d.palette = static_cast<const uint32_t*>(at(c.pal));
				SkinDraw sk;
				if (c.skin != kNone) {
					std::memcpy(&sk, at(c.skin), sizeof sk);
					sk.bones = static_cast<const float*>(at(c.bones));
					sk.pass = static_cast<const float*>(at(c.pass));
					if (c.model) {
						sk.verts = c.model->verts.empty() ? nullptr : c.model->verts.data();
						sk.tris = c.model->tris.empty() ? nullptr : c.model->tris.data();
						sk.strips = c.model->strips.empty() ? nullptr : c.model->strips.data();
					}
					d.skin = &sk;
				} else if (c.own_raw && merge_ && mnext_[i] != kEnd) {
					// A group: its members' primitives in order, as one draw.
					mraw_.clear();
					for (uint32_t k = uint32_t(i); k != kEnd; k = mnext_[k]) {
						Cmd& m = b.cmds[k];
						mraw_.insert(mraw_.end(), m.rawv.begin(), m.rawv.end());
						if (k != i) {
							m.rawv.clear();
							trim(m);
						}
					}
					mfv_.clear();
					const auto e0 = prof_ ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point();
					d.expand(mraw_.data(), mraw_.size(), d.raw_sx, d.raw_sy, mfv_);
					if (prof_) prof_expand_ += ns_since(e0);
					d.raw = nullptr;
					d.fv = mfv_.data();
					d.nv = uint32_t(mfv_.size());
					c.rawv.clear();
				} else if (c.own_raw) {
					c.fvv.clear();
					c.fvv.reserve(d.nv);  // (the vertices the primitives make)
					const auto e0 = prof_ ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point();
					d.expand(c.rawv.data(), c.rawv.size(), d.raw_sx, d.raw_sy, c.fvv);
					if (prof_) prof_expand_ += ns_since(e0);
					d.raw = nullptr;
					d.fv = c.fvv.data();
					d.nv = uint32_t(c.fvv.size());
					c.rawv.clear();
				} else if (c.own_fv) {
					d.fv = c.fvv.data();
				} else if (d.fv) {
					d.fv = static_cast<const FastVtx*>(at(c.v));
				} else {
					d.v = static_cast<const GpuVertex*>(at(c.v));
					d.tris = static_cast<const TriRec*>(at(c.tris));
				}
				const auto d0 = prof_ ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point();
				in_->draw(d);
				if (prof_) {
					prof_draw_ += ns_since(d0);
					++prof_draws_;
				}
				c.model.reset();
				c.fvv.clear();
				trim(c);
				break;
			}
			case Cmd::kPresent: {
				if (prof_ && ++prof_frames_ % 100 == 0) {
					std::fprintf(stderr, "render queue per frame: draws %.1f merged %.1f expand_ms %.3f draw_ms %.3f\n", double(prof_draws_) / 100.0,
					             double(merged_) / 100.0, double(prof_expand_) / 1e8, double(prof_draw_) / 1e8);
					merged_ = 0;
					std::fprintf(stderr, "render queue per frame by kind (ms, count):");
					for (int k = 0; k < 9; ++k) std::fprintf(stderr, " %d: %.3f %.1f", k, double(prof_kind_[k]) / 1e8, double(prof_kind_n_[k]) / 100.0);
					std::fprintf(stderr, "\n");
					// (GS thread load: grow_raw per frame, small / big caller vectors: calls, from a slot, from the pool)
					std::fprintf(stderr, "render queue grow_raw per frame: small %.1f slot %.1f, big %.1f slot %.1f pool %.1f (pool seen %.1f)\n",
					             double(grow_n_[0][0]) / 100.0, double(grow_n_[0][1]) / 100.0, double(grow_n_[1][0]) / 100.0,
					             double(grow_n_[1][1]) / 100.0, double(grow_n_[1][2]) / 100.0, double(pool_seen_) / 100.0);
					for (auto& g : grow_n_) g[0] = g[1] = g[2] = 0;
					pool_seen_ = 0;
					prof_draws_ = prof_expand_ = prof_draw_ = 0;
					for (int k = 0; k < 9; ++k) prof_kind_[k] = prof_kind_n_[k] = 0;
				}
				PresentDesc p = c.p;
				p.src = inner(p.src);
				p.ui_atlas = inner(p.ui_atlas);
				in_->present(p);
				c.p = PresentDesc{};  // (the overlay's list released)
				break;
			}
			case Cmd::kCall:
				c.fn();
				c.fn = nullptr;
				break;
			}
		}
	}

	static uint64_t ns_since(std::chrono::steady_clock::time_point t0) {
		return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
	}

	std::unique_ptr<Backend> in_;
	std::atomic<uint64_t> submit_wait_ns_{0}, idle_ns_{0}, exec_ns_{0};
	// RT_RENDER_PASSLOG: the render thread's time in DrawCall::expand and in the inner backend's draw
	const bool prof_ = std::getenv("RT_RENDER_PASSLOG") != nullptr;
	uint64_t prof_expand_ = 0, prof_draw_ = 0, prof_draws_ = 0, prof_frames_ = 0;
	uint64_t prof_kind_[9] = {}, prof_kind_n_[9] = {};
	std::atomic<uint64_t> grow_n_[2][3] = {}, pool_seen_{0};  // (RT_RENDER_PASSLOG: grow_raw, the GS thread's)
	std::thread thread_;
	std::mutex m_;
	std::mutex pool_m_;
	std::vector<std::vector<RawPrim>> raw_pool_;  // (pool_m_) emptied big vectors of executed raw draws
	size_t raw_pool_bytes_ = 0;                   // (pool_m_) their capacity
	std::condition_variable cv_, done_cv_;
	std::deque<std::unique_ptr<Batch>> queue_;
	std::vector<std::unique_ptr<Batch>> free_;
	bool stop_ = false, busy_ = false;
	// The recording side (the renderer's thread).
	std::unique_ptr<Batch> rec_;
	int next_ = 0;
	uint64_t frames_ = 0;
	std::unordered_map<const void*, std::shared_ptr<ModelCopy>> models_;
	// The render thread's: queue ids -> the inner backend's.
	std::unordered_map<int, int> ids_;
};

}  // namespace

std::unique_ptr<Backend> make_queued_backend(std::unique_ptr<Backend> in) {
	if (!in) return in;
	return std::make_unique<QueuedBackend>(std::move(in));
}

}  // namespace rt::render
