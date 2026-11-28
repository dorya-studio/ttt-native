// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_os WriteTrack (include/rt_os/write_track.h): the write watch on Windows, page protection with
// a fault handler on POSIX.
#include "rt_os/write_track.h"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <csignal>
#include <mutex>
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace rt::os {

#if defined(_WIN32)

struct WriteTrack::Impl {
	std::vector<void*> addrs;
};

WriteTrack::WriteTrack(size_t bytes) {
	SYSTEM_INFO si{};
	GetSystemInfo(&si);
	page_ = si.dwPageSize ? si.dwPageSize : 4096;
	size_ = (bytes + page_ - 1) / page_ * page_;
	if (!size_) return;
	void* p = VirtualAlloc(nullptr, size_, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE);
	if (!p) {
		size_ = 0;
		return;
	}
	base_ = static_cast<uint8_t*>(p);
	// Every page touched now: the first read of a demand-zero page can show in the write watch
	// (seen on Windows 10: a page only read was reported).
	std::memset(base_, 0, size_);
	impl_ = new Impl;
	impl_->addrs.resize(pages());
}

WriteTrack::~WriteTrack() {
	if (base_) VirtualFree(base_, 0, MEM_RELEASE);
	delete impl_;
}

bool WriteTrack::arm() {
	if (!base_) return false;
	ResetWriteWatch(base_, size_);
	armed_ = true;
	return true;
}

void WriteTrack::disarm() { armed_ = false; }

void WriteTrack::collect(std::vector<uint32_t>* out) {
	out->clear();
	if (!base_ || !armed_) return;
	ULONG_PTR n = impl_->addrs.size();
	DWORD gran = 0;
	if (GetWriteWatch(WRITE_WATCH_FLAG_RESET, base_, size_, impl_->addrs.data(), &n, &gran) != 0) {
		// Cannot tell: every page (a whole save; never seen).
		for (size_t i = 0; i < pages(); ++i) out->push_back(uint32_t(i));
		return;
	}
	out->reserve(n);
	for (ULONG_PTR i = 0; i < n; ++i)
		out->push_back(uint32_t((static_cast<uint8_t*>(impl_->addrs[i]) - base_) / page_));
}

uint64_t WriteTrack::faults() const { return 0; }

const char* WriteTrack::method() { return "write-watch"; }

#else  // POSIX

struct WriteTrack::Impl {
	uint8_t* base = nullptr;
	size_t size = 0, page = 0;
	std::unique_ptr<std::atomic<uint8_t>[]> dirty;
	std::atomic<bool> armed{false};
	std::atomic<uint64_t> faults{0};
	// Hot pages: a page written in kHotAfter collects in a row stays writable and counts as written in
	// every collect (no fault, no protection change: about 6 us less per page and collect on Apple
	// silicon), until every kHotRecheck collects the hot pages are tracked again and earn it anew.
	// A collect may so report a page that was not written: the snapshot ring copies it unchanged.
	// RT_DBG_TRACK_HOT=0: none (every page tracked by its fault).
	static constexpr uint8_t kHotAfter = 3;
	static constexpr uint32_t kHotRecheck = 240;
	bool hot_on = true;
	std::vector<uint8_t> streak, hot, prot;
	uint32_t collects = 0;
	size_t hot_count = 0;
	// Applies mode to the runs of pages whose flag in v is set.
	void protect_runs(const std::vector<uint8_t>& v, int mode) {
		const size_t n = v.size();
		for (size_t i = 0; i < n;) {
			if (!v[i]) {
				++i;
				continue;
			}
			size_t j = i;
			while (j < n && v[j]) ++j;
			mprotect(base + i * page, (j - i) * page, mode);
			i = j;
		}
	}
};

namespace {

constexpr int kMaxTracks = 16;
std::atomic<WriteTrack::Impl*> g_tracks[kMaxTracks];
struct sigaction g_old_segv, g_old_bus;
std::once_flag g_installed;

void chain(int sig, siginfo_t* si, void* uc) {
	struct sigaction* o = sig == SIGBUS ? &g_old_bus : &g_old_segv;
	if (o->sa_flags & SA_SIGINFO) {
		if (o->sa_sigaction) {
			o->sa_sigaction(sig, si, uc);
			return;
		}
	} else if (o->sa_handler != SIG_DFL && o->sa_handler != SIG_IGN) {
		o->sa_handler(sig);
		return;
	}
	// The default action: back to it, and the access faults again on return.
	struct sigaction d {};
	d.sa_handler = SIG_DFL;
	sigemptyset(&d.sa_mask);
	sigaction(sig, &d, nullptr);
}

void on_fault(int sig, siginfo_t* si, void* uc) {
	auto* a = static_cast<uint8_t*>(si->si_addr);
	for (auto& slot : g_tracks) {
		WriteTrack::Impl* t = slot.load(std::memory_order_acquire);
		if (!t || a < t->base || a >= t->base + t->size) continue;
		if (!t->armed.load(std::memory_order_acquire)) break;
		const size_t i = size_t(a - t->base) / t->page;
		t->dirty[i].store(1, std::memory_order_relaxed);
		t->faults.fetch_add(1, std::memory_order_relaxed);
		mprotect(t->base + i * t->page, t->page, PROT_READ | PROT_WRITE);
		return;
	}
	chain(sig, si, uc);
}

void install() {
	struct sigaction sa {};
	sa.sa_sigaction = on_fault;
	sa.sa_flags = SA_SIGINFO | SA_RESTART;
	sigemptyset(&sa.sa_mask);
	sigaction(SIGSEGV, &sa, &g_old_segv);
	sigaction(SIGBUS, &sa, &g_old_bus);
}

}  // namespace

WriteTrack::WriteTrack(size_t bytes) {
	const long ps = sysconf(_SC_PAGESIZE);
	page_ = ps > 0 ? size_t(ps) : 4096;
	size_ = (bytes + page_ - 1) / page_ * page_;
	if (!size_) return;
	void* p = mmap(nullptr, size_, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
	if (p == MAP_FAILED) {
		size_ = 0;
		return;
	}
	base_ = static_cast<uint8_t*>(p);
	impl_ = new Impl;
	impl_->base = base_;
	impl_->size = size_;
	impl_->page = page_;
	impl_->dirty.reset(new std::atomic<uint8_t>[pages()]);
	for (size_t i = 0; i < pages(); ++i) impl_->dirty[i].store(0, std::memory_order_relaxed);
	impl_->streak.assign(pages(), 0);
	impl_->hot.assign(pages(), 0);
	if (const char* e = std::getenv("RT_DBG_TRACK_HOT")) impl_->hot_on = *e != '0';
	bool placed = false;
	for (auto& slot : g_tracks) {
		Impl* none = nullptr;
		if (slot.compare_exchange_strong(none, impl_)) {
			placed = true;
			break;
		}
	}
	if (!placed) {  // too many at once
		munmap(base_, size_);
		base_ = nullptr;
		size_ = 0;
		delete impl_;
		impl_ = nullptr;
	}
}

WriteTrack::~WriteTrack() {
	if (!impl_) return;
	disarm();
	for (auto& slot : g_tracks) {
		Impl* me = impl_;
		if (slot.compare_exchange_strong(me, nullptr)) break;
	}
	munmap(base_, size_);
	delete impl_;
}

bool WriteTrack::arm() {
	if (!base_) return false;
	std::call_once(g_installed, install);
	// Armed before the protection: a fault in between is ours.
	impl_->armed.store(true, std::memory_order_release);
	if (mprotect(base_, size_, PROT_READ) != 0) {
		impl_->armed.store(false, std::memory_order_release);
		return false;
	}
	for (size_t i = 0; i < pages(); ++i) impl_->dirty[i].store(0, std::memory_order_relaxed);
	// The hot pages stay writable (collect reports them whatever happens to them).
	if (impl_->hot_count) impl_->protect_runs(impl_->hot, PROT_READ | PROT_WRITE);
	armed_ = true;
	return true;
}

void WriteTrack::disarm() {
	if (!base_ || !armed_) return;
	mprotect(base_, size_, PROT_READ | PROT_WRITE);
	impl_->armed.store(false, std::memory_order_release);
	for (size_t i = 0; i < pages(); ++i) impl_->dirty[i].store(0, std::memory_order_relaxed);
	armed_ = false;
}

void WriteTrack::collect(std::vector<uint32_t>* out) {
	out->clear();
	if (!base_ || !armed_) return;
	const size_t n = pages();
	Impl& t = *impl_;
	// Every kHotRecheck collects the hot pages are tracked again (reported this once more: they may
	// have been written since the last collect).
	const bool recheck = t.hot_count && ++t.collects % Impl::kHotRecheck == 0;
	t.prot.assign(n, 0);
	for (size_t i = 0; i < n; ++i) {
		if (!t.dirty[i].load(std::memory_order_relaxed) && !t.hot[i]) {
			t.streak[i] = 0;
			continue;
		}
		out->push_back(uint32_t(i));
		if (t.hot[i]) {
			if (recheck) {  // tracked again
				t.hot[i] = 0;
				--t.hot_count;
				t.streak[i] = 0;
				t.prot[i] = 1;
			}
		} else if (t.hot_on && ++t.streak[i] >= Impl::kHotAfter) {
			t.hot[i] = 1;  // left writable from now on
			++t.hot_count;
		} else {
			t.prot[i] = 1;
		}
	}
	// Read-only first, then clean (the memory is quiet: no write between the two).
	t.protect_runs(t.prot, PROT_READ);
	for (uint32_t p : *out) t.dirty[p].store(0, std::memory_order_relaxed);
}

uint64_t WriteTrack::faults() const { return impl_ ? impl_->faults.load(std::memory_order_relaxed) : 0; }

const char* WriteTrack::method() { return "protect"; }

#endif

}  // namespace rt::os
