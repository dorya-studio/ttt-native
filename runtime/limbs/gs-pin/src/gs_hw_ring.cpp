// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_gs_hw's GS-thread host (split from gs_hw.cpp so it builds without the pin): the ring the
// guest thread fills and the GS thread drains (the PCSX2 MTGS model), the input seams (raw GIF
// packets per PATH, or decoded writes re-packed as A+D packets), the display-buffer remap, the
// frame records and the dispatch of each command to the tap (rt_render) and to the core: the pin
// (gs_hw.cpp) or nothing (gs_hw_nopin.cpp). On macOS compiled as Objective-C++ (autorelease
// pools around the GS thread's work).
#include "rt_gs_hw/gs_hw.h"

#include "gs_hw_present.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>

#if defined(__OBJC__)
#define RT_GS_HW_POOL @autoreleasepool
#else
#define RT_GS_HW_POOL
#endif

namespace rt::gs {

namespace {
// The guest thread wakes a sleeping GS thread once this much is queued (or at a VBLANK, a sync,
// a full ring): one wake-up per kick would cost a system call each.
constexpr uint64_t kWakeBytes = 64 * 1024;
// Raw spans are queued in pieces of at most this many qwords (GSState::Transfer resumes a
// packet across calls on every path index used here).
constexpr size_t kMaxXferQwords = 64 * 1024;
constexpr uint64_t kFnvBasis = 0xcbf29ce484222325ull;
inline uint64_t mix(uint64_t h, uint64_t v) { return (h ^ v) * 0x100000001b3ull; }
}  // namespace

// ---- frame records (HwOptions::frame_timing) ------------------------------------------------
// One record per vsync(), in order (consecutive numbers), marked by the guest thread (submit),
// the GS thread (GSvsync's start and end) and the backend's callbacks (any thread).
namespace {
struct FrameLog {
	std::mutex m;
	std::deque<FrameTiming> q;
	std::deque<bool> shown_cb;  // the presented callback came (presented 0: never shown)
	std::atomic<uint64_t> current{0};
	FrameTiming* find(uint64_t v) {  // under m
		if (q.empty() || v < q.front().vsync || v - q.front().vsync >= q.size()) return nullptr;
		return &q[size_t(v - q.front().vsync)];
	}
};
FrameLog g_ft;
}  // namespace

namespace backend::ft {
double steady_now() {
	return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
uint64_t current() { return g_ft.current.load(std::memory_order_acquire); }
void mark(uint64_t vsync, Step step, double t) {
	std::lock_guard<std::mutex> l(g_ft.m);
	FrameTiming* f = g_ft.find(vsync);
	if (!f) return;
	switch (step) {
		case kDrawableBegin: f->drawable_begin = t; break;
		case kDrawableEnd:
			f->drawable_end = t;
			f->presenting = true;
			break;
		case kGpuDone: f->gpu_done = t; break;
		case kPresenting: f->presenting = true; break;
		case kPresented:
		case kNeverShown:
			f->presented = t;
			g_ft.shown_cb[size_t(vsync - g_ft.q.front().vsync)] = true;
			break;
	}
}
}  // namespace backend::ft

uint64_t PinGsHw::presenting_frame() { return backend::ft::current(); }
void PinGsHw::mark_gpu_done(uint64_t frame, double steady_s) {
	if (frame) backend::ft::mark(frame, backend::ft::kGpuDone, steady_s);
}
void PinGsHw::mark_present_step(uint64_t frame, int step, double steady_s) {
	if (!frame) return;
	switch (step) {
		case 0: backend::ft::mark(frame, backend::ft::kPresenting, steady_s); break;
		case 1: backend::ft::mark(frame, backend::ft::kDrawableBegin, steady_s); break;
		case 2: backend::ft::mark(frame, backend::ft::kDrawableEnd, steady_s); break;
		case 3: backend::ft::mark(frame, backend::ft::kPresented, steady_s); break;
		case 4: backend::ft::mark(frame, backend::ft::kNeverShown, 0); break;
		default: break;
	}
}

uint32_t PinGsHw::frames_in_flight() const {
	if (!open_) return 0;
	const uint64_t done = vsyncs_done_.load(std::memory_order_acquire);
	return uint32_t((stats_.vsyncs > done ? stats_.vsyncs - done : 0) + backend::presents_pending());
}

std::vector<FrameTiming> PinGsHw::take_frame_timings() {
	std::vector<FrameTiming> out;
	const double now = backend::ft::steady_now();
	std::lock_guard<std::mutex> l(g_ft.m);
	while (!g_ft.q.empty()) {
		const FrameTiming& f = g_ft.q.front();
		const bool done = g_ft.shown_cb.front() || (f.gs_end > 0 && (!f.presenting || now - f.gs_end > 0.25));
		if (!done) break;
		out.push_back(f);
		g_ft.q.pop_front();
		g_ft.shown_cb.pop_front();
	}
	return out;
}

PinGsHw::PinGsHw() = default;
PinGsHw::~PinGsHw() { close(); }

namespace {
// The ring: 64-byte aligned (aligned_alloc is not in the Windows C library).
uint8_t* ring_alloc(size_t bytes) {
#if defined(_WIN32)
	return static_cast<uint8_t*>(_aligned_malloc(bytes, 64));
#else
	return static_cast<uint8_t*>(std::aligned_alloc(64, bytes));
#endif
}
void ring_free(uint8_t* p) {
#if defined(_WIN32)
	_aligned_free(p);
#else
	std::free(p);
#endif
}
}  // namespace

bool PinGsHw::open(void* native_window, uint32_t width, uint32_t height, const std::string& shader_source,
                   const HwOptions& hw) {
	if (open_) return true;
	error_.clear();
	if (!core_prepare(native_window, width, height, shader_source, hw)) return false;
	if (native_window || hw.present_hooks)  // (frames_in_flight counts the presents)
		backend::present_hooks_start(!hw.present_log.empty(), hw.frame_timing, hw.max_drawables, !native_window);
	if (hw.frame_timing) {
		std::lock_guard<std::mutex> l(g_ft.m);
		g_ft.q.clear();
		g_ft.shown_cb.clear();
	}
	if (!core_start(native_window, hw)) return false;
	opt_ = hw;
	hash_ = kFnvBasis;
	open_ = true;
	if (opt_.threaded) {
		size_t n = size_t(1) << 20;
		while (n < opt_.ring_bytes) n <<= 1;
		ring_size_ = n;
		ring_ = ring_alloc(ring_size_);
		write_.store(0);
		read_.store(0);
		vsyncs_done_.store(0);
		unwoken_ = 0;
		thread_ = std::thread([this] { run_thread(); });
	}
	return true;
}

void PinGsHw::close() {
	if (!open_) return;
	flush();
	if (thread_.joinable()) {
		submit(kExit, 0, 0);
		thread_.join();
		ring_free(ring_);
		ring_ = nullptr;
	}
	core_close();
	if (!opt_.present_log.empty()) backend::present_log_write(opt_.present_log);
	open_ = false;
}

// ---- the ring (guest thread side) ---------------------------------------------------------

void PinGsHw::wake_consumer(bool force) {
	if (!force && unwoken_ < kWakeBytes) return;
	unwoken_ = 0;
	if (consumer_sleeping_.load(std::memory_order_seq_cst)) {
		std::lock_guard<std::mutex> l(m_);
		cv_consumer_.notify_one();
	}
}

template <class Pred>
void PinGsHw::wait_producer(Pred pred, uint64_t* counter) {
	if (pred()) return;
	if (counter) ++*counter;
	wake_consumer(true);
	for (int i = 0; i < 64; ++i) {
		std::this_thread::yield();
		if (pred()) return;
	}
	std::unique_lock<std::mutex> l(m_);
	producer_waiting_.store(true, std::memory_order_seq_cst);
	cv_producer_.wait(l, pred);
	producer_waiting_.store(false, std::memory_order_seq_cst);
}

void PinGsHw::submit(uint32_t cmd, uint32_t a, uint64_t b, const void* payload, size_t bytes) {
	++stats_.commands;
	const Hdr h{cmd, a, b};
	if (!thread_.joinable()) {
		execute(h, static_cast<const uint8_t*>(payload));
		return;
	}
	const size_t need = sizeof(Hdr) + ((bytes + 15) & ~size_t(15));
	uint64_t w = write_.load(std::memory_order_relaxed);
	size_t off = size_t(w & (ring_size_ - 1));
	const bool wrap = off + need > ring_size_;
	const uint64_t total = wrap ? (ring_size_ - off) + need : need;
	wait_producer([&] { return w + total - read_.load(std::memory_order_seq_cst) <= ring_size_; }, &stats_.full_waits);
	if (wrap) {
		const Hdr wr{kWrap, 0, 0};
		std::memcpy(ring_ + off, &wr, sizeof wr);
		w += ring_size_ - off;
		off = 0;
	}
	std::memcpy(ring_ + off, &h, sizeof h);
	if (bytes) std::memcpy(ring_ + off + sizeof h, payload, bytes);
	write_.store(w + need, std::memory_order_seq_cst);
	unwoken_ += total;
	wake_consumer(cmd == kVsync || cmd == kCall || cmd == kExit);
}

void PinGsHw::sync() {
	if (!open_) return;
	flush();
	if (!thread_.joinable()) return;
	++stats_.syncs;
	const uint64_t w = write_.load(std::memory_order_relaxed);
	wake_consumer(true);
	wait_producer([&] { return read_.load(std::memory_order_seq_cst) == w; }, nullptr);
}

// ---- the GS thread --------------------------------------------------------------------------

void PinGsHw::run_thread() {
	backend::gs_thread_started();
	uint64_t r = read_.load();
	for (;;) {
		const uint64_t w = write_.load(std::memory_order_acquire);
		if (w == r) {
			bool more = false;
			for (int i = 0; i < 200 && !more; ++i) {
				std::this_thread::yield();
				more = write_.load(std::memory_order_acquire) != r;
			}
			if (!more) {
				std::unique_lock<std::mutex> l(m_);
				consumer_sleeping_.store(true, std::memory_order_seq_cst);
				cv_consumer_.wait(l, [&] { return write_.load(std::memory_order_seq_cst) != r; });
				consumer_sleeping_.store(false, std::memory_order_seq_cst);
			}
			continue;
		}
		const auto busy0 = std::chrono::steady_clock::now();
		batch0_ns_ = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(busy0.time_since_epoch()).count());
		RT_GS_HW_POOL {
			while (r != w) {
				const size_t off = size_t(r & (ring_size_ - 1));
				Hdr h;
				std::memcpy(&h, ring_ + off, sizeof h);
				if (h.cmd == kWrap) {
					r += ring_size_ - off;
					continue;
				}
				if (h.cmd == kExit) {
					read_.store(r + sizeof h, std::memory_order_seq_cst);
					return;
				}
				execute(h, ring_ + off + sizeof h);
				r += sizeof h + (h.cmd == kXfer ? size_t(h.b) * 16 : h.cmd == kAsset ? (size_t(h.a) + 15) & ~size_t(15) : 0);
				read_.store(r, std::memory_order_seq_cst);
				if (producer_waiting_.load(std::memory_order_seq_cst)) {
					std::lock_guard<std::mutex> l(m_);
					cv_producer_.notify_one();
				}
			}
		}
		busy_ns_.fetch_add(uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
		                                std::chrono::steady_clock::now() - busy0)
		                                .count()),
		                   std::memory_order_relaxed);
	}
}

void PinGsHw::execute(const Hdr& h, const uint8_t* payload) {
	switch (h.cmd) {
		case kXfer: {
			const uint32_t n = uint32_t(h.b);
			if (opt_.hash_input) {
				hash_ = mix(mix(hash_, h.a), h.b);
				const uint64_t* q = reinterpret_cast<const uint64_t*>(payload);
				for (size_t i = 0; i < size_t(n) * 2; ++i) hash_ = mix(hash_, q[i]);
			}
			// One GIF path state per PATH: PATH2 and PATH3 as the pin's MTGS hands them over
			// (GSgifTransfer2/3); PATH1 on the generic index, which (unlike index 0, made for
			// VU1 memory) resumes a packet split by a SIGNAL stall [V GSState.cpp:5313-5335].
			core_xfer(h.a, payload, n);
			if (tap_) tap_->tap_packets(int(h.a), reinterpret_cast<const rt::gif::Qword*>(payload), n);
			break;
		}
		case kPriv:
			if (opt_.hash_input) hash_ = mix(mix(hash_, 0x100000000ull | h.a), h.b);
			std::memcpy(regs_ + h.a, &h.b, 8);
			if (tap_) tap_->tap_priv(h.a, h.b);
			break;
		case kCsr:
			if (opt_.hash_input) hash_ = mix(mix(hash_, 0x200000000ull), h.b);
			core_csr(h.b);
			break;
		case kVsync:
			if (opt_.hash_input) hash_ = mix(mix(hash_, 0x300000000ull | h.a), h.b);
		{
			const uint64_t fid = opt_.frame_timing ? vsyncs_done_.load(std::memory_order_relaxed) + 1 : 0;
			if (fid) {
				std::lock_guard<std::mutex> l(g_ft.m);
				if (FrameTiming* f = g_ft.find(fid)) f->gs_begin = backend::ft::steady_now();
				g_ft.current.store(fid, std::memory_order_release);
			}
			const auto v0 = std::chrono::steady_clock::now();
			core_vsync(h.a, h.b);
			if (tap_) tap_->tap_vsync(h.a);
			if (prof_) profile_vsync(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - v0).count());
			if (fid) {
				g_ft.current.store(0, std::memory_order_release);
				std::lock_guard<std::mutex> l(g_ft.m);
				if (FrameTiming* f = g_ft.find(fid)) f->gs_end = backend::ft::steady_now();
			}
			vsyncs_done_.fetch_add(1, std::memory_order_seq_cst);
		}
			break;
		case kAsset: {
			AssetNote n;
			std::memcpy(&n, payload, sizeof n);
			core_asset(n);
			if (tap_) tap_->tap_asset(n);
			break;
		}
		case kCall: {
			auto* fn = reinterpret_cast<std::function<void()>*>(h.b);
			(*fn)();
			delete fn;
			break;
		}
		default: break;
	}
}

// ---- input ----------------------------------------------------------------------------------

void PinGsHw::xfer(int index, const uint64_t* qwords, size_t n) {
	while (n > 0) {
		const size_t k = std::min(n, kMaxXferQwords);
		++stats_.transfers;
		submit(kXfer, uint32_t(index), k, qwords, k * 16);
		qwords += 2 * k;
		n -= k;
	}
}

void PinGsHw::flush() {
	if (ad_.empty() || !open_) {
		ad_.clear();
		return;
	}
	const size_t n = ad_.size() / 2;
	// GIFtag: NLOOP n, EOP, PACKED, NREG 1, REGS = A+D (0xE) [V Gif_Unit.h:28-105].
	size_t done = 0;
	while (done < n) {
		const size_t k = std::min<size_t>(n - done, 0x7fff);
		pkt_.clear();
		pkt_.push_back(uint64_t(k) | (1ull << 15) | (1ull << 60));
		pkt_.push_back(0xE);
		pkt_.insert(pkt_.end(), ad_.begin() + 2 * done, ad_.begin() + 2 * (done + k));
		xfer(3, pkt_.data(), pkt_.size() / 2);
		done += k;
	}
	stats_.ad_qwords += n;
	ad_.clear();
}

void PinGsHw::gs_raw(rt::gif::Path p, const rt::gif::Qword* data, size_t qwords) {
	if (!raw_ || !open_ || qwords == 0) return;
	stats_.raw_qwords += qwords;
	++stats_.raw_spans;
	written_ = true;
	xfer(p == rt::gif::Path::P2 ? 1 : p == rt::gif::Path::P3 ? 2 : 3, &data[0].lo, qwords);
}

void PinGsHw::gs_write(const rt::gif::GsWrite& w) {
	if (raw_) return;
	ad_.push_back(w.value);
	ad_.push_back(w.reg);
	written_ = true;
}

void PinGsHw::gs_image(rt::gif::Path, const rt::gif::Qword* data, size_t qwords) {
	if (raw_) return;
	flush();
	if (!open_ || qwords == 0) return;
	size_t done = 0;
	while (done < qwords) {
		const size_t k = std::min<size_t>(qwords - done, 0x7fff);
		pkt_.assign(2, 0);
		pkt_[0] = uint64_t(k) | (1ull << 15) | (2ull << 58);  // IMAGE, EOP
		for (size_t i = 0; i < k; i++) {
			pkt_.push_back(data[done + i].lo);
			pkt_.push_back(data[done + i].hi);
		}
		xfer(3, pkt_.data(), pkt_.size() / 2);
		done += k;
	}
	stats_.image_qwords += qwords;
	written_ = true;
}

void PinGsHw::gs_packet_end(rt::gif::Path) {
	if (!raw_) flush();
}

void PinGsHw::gs_priv_write(uint32_t offset, uint64_t value) {
	flush();
	if (opt_.display_fbp >= 0 && opt_.display_fbp_from >= 0 &&
	    (offset == 0x0000 || offset == 0x0020 || offset == 0x0070 || offset == 0x0090)) {
		// PMODE, SMODE2, DISPFB1/2: keep the game's values, then write all four as shown.
		const int slot = offset == 0x0000 ? 0 : offset == 0x0020 ? 1 : offset == 0x0070 ? 2 : 3;
		game_display_[slot] = value;
		game_display_seen_ |= 1u << slot;
		const uint64_t pm = game_display_[0];
		bool remap = false;
		uint64_t fb[2] = {game_display_[2], game_display_[3]};
		for (int i = 0; i < 2; ++i) {
			if (!((pm >> i) & 1) || (fb[i] & 0x1ff) != uint64_t(opt_.display_fbp_from & 0x1ff)) continue;
			fb[i] = (fb[i] & ~uint64_t(0x1ff)) | uint64_t(opt_.display_fbp & 0x1ff);
			remap = true;
		}
		const uint64_t sm = remap ? (game_display_[1] & ~uint64_t(2)) : game_display_[1];
		const std::pair<uint32_t, uint64_t> out[4] = {{0x0000, pm}, {0x0020, sm}, {0x0070, fb[0]}, {0x0090, fb[1]}};
		for (int k = 0; k < 4; ++k) {
			if (!((game_display_seen_ >> k) & 1)) continue;
			const auto& [o, v] = out[k];
			stats_.priv_writes++;
			if (open_) submit(kPriv, o, v);
			else std::memcpy(regs_ + o, &v, 8);
		}
		written_ = true;
		return;
	}
	stats_.priv_writes++;
	if (offset == 0x1000) {  // CSR
		if (open_) submit(kCsr, 0, value);
		return;
	}
	if (offset + 8 > sizeof regs_) return;
	if (open_) submit(kPriv, offset, value);
	else std::memcpy(regs_ + offset, &value, 8);
	written_ = true;
}

void PinGsHw::vsync(uint32_t field) {
	flush();
	if (!open_) return;
	const uint64_t n = ++stats_.vsyncs;
	if (opt_.frame_timing) {
		std::lock_guard<std::mutex> l(g_ft.m);
		while (g_ft.q.size() >= 4096) {  // nobody takes them: keep the newest
			g_ft.q.pop_front();
			g_ft.shown_cb.pop_front();
		}
		FrameTiming f;
		f.vsync = n;
		f.submit = backend::ft::steady_now();
		if (!g_ft.q.empty() && g_ft.q.back().vsync + 1 != n) {  // reopened: start over
			g_ft.q.clear();
			g_ft.shown_cb.clear();
		}
		g_ft.q.push_back(f);
		g_ft.shown_cb.push_back(false);
	}
	if (prof_) {
		const auto now = std::chrono::steady_clock::now();
		if (guest_last_.time_since_epoch().count() != 0)
			guest_ms_[n & 1023].store(std::chrono::duration<double, std::milli>(now - guest_last_).count(), std::memory_order_relaxed);
		guest_last_ = now;
	}
	submit(kVsync, field, written_ ? 1 : 0);
	written_ = false;
	if (thread_.joinable()) {
		const uint64_t lead = opt_.max_vsyncs_ahead;
		const auto w0 = std::chrono::steady_clock::now();
		wait_producer([&] { return vsyncs_done_.load(std::memory_order_seq_cst) + lead >= n; }, &stats_.vsync_waits);
		// (Read by the GS thread lead VBLANKs later; a late store shows as 0.)
		if (prof_)
			guest_wait_ms_[n & 1023].store(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - w0).count(),
			                               std::memory_order_relaxed);
	}
}

void PinGsHw::call(std::function<void()> fn) {
	if (!open_ || !thread_.joinable()) {
		fn();
		return;
	}
	submit(kCall, 0, reinterpret_cast<uint64_t>(new std::function<void()>(std::move(fn))));
}

void PinGsHw::asset_note(const AssetNote& n) {
	if ((!asset_ && !tap_) || !open_) return;
	submit(kAsset, uint32_t(sizeof n), 0, &n, sizeof n);
}

float PinGsHw::output_scale(uint32_t height, uint32_t lines, float max_scale) {
	if (!lines) return 1.0f;
	float s = float(height) / float(lines);
	if (!(s >= 1.0f)) return 1.0f;
	if (s > max_scale) return max_scale;
	// The merge target is int(lines * scale) rows high (GSRenderer::Merge): one row short would
	// make the present resample the whole picture by 1/height.
	while (uint32_t(float(lines) * s) < height) s = std::nextafter(s, max_scale + 1.0f);
	return s;
}

uint64_t PinGsHw::input_hash() {
	sync();
	return hash_;
}

}  // namespace rt::gs
