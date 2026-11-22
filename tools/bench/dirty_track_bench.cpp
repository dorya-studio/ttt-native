// SPDX-License-Identifier: GPL-3.0-or-later
//
// The rollback study's save-state microbenchmark:
// what one frame's snapshot of a 38 MiB machine costs with four ways of saving, given how many
// pages a frame writes. Standalone (no runtime library):
//
//   c++ -O2 -std=c++17 tools/bench/dirty_track_bench.cpp -o build/dirty_track_bench
//   build/dirty_track_bench [DIRTY_4K_PAGES_PER_FRAME [FRAMES [ROLLBACK_DEPTH]]]
//
//   full     one memcpy of everything into a preallocated ring slot
//   compare  compare every 4 KiB page with the last copy, copy the changed ones (state_probe.h's way)
//   undo     write tracking by page protection: after each save the region is read-only; the first
//            write to a page faults, the handler copies the page's old contents into the frame's undo
//            log and makes it writable. A rollback of k frames copies the undo logs back, newest
//            first. (POSIX mprotect + SIGSEGV/SIGBUS; Windows VirtualProtect + a vectored handler.)
//   watch    (Windows only) GetWriteWatch/ResetWriteWatch: the kernel's dirty bits, then the dirty
//            pages copied (a redo copy per frame).
//
// The writes are synthetic: each frame writes one word in DIRTY random 4 KiB pages of a fixed
// "hot" set (four times DIRTY pages, as a game rewrites the same blocks every frame).
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <vector>

#if defined(_WIN32)
#define NOMINMAX
#include <windows.h>
#else
#include <signal.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace {

constexpr size_t kBytes = 37806080;  // the state probe's memory blocks
size_t g_page = 4096;                // the OS page (16 KiB on Apple silicon)
uint8_t* g_mem = nullptr;
size_t g_mem_size = 0;

struct UndoLog {
	std::vector<size_t> pages;
	std::vector<uint8_t> bytes;  // the old contents, page after page
};
UndoLog* g_log = nullptr;
uint64_t g_faults = 0;

bool on_write_fault(void* addr) {
	uint8_t* a = static_cast<uint8_t*>(addr);
	if (!g_mem || a < g_mem || a >= g_mem + g_mem_size) return false;
	const size_t pg = size_t(a - g_mem) / g_page;
	uint8_t* p = g_mem + pg * g_page;
	g_log->pages.push_back(pg);
	const size_t o = g_log->bytes.size();
	g_log->bytes.resize(o + g_page);
	std::memcpy(g_log->bytes.data() + o, p, g_page);
	++g_faults;
#if defined(_WIN32)
	DWORD old;
	VirtualProtect(p, g_page, PAGE_READWRITE, &old);
#else
	mprotect(p, g_page, PROT_READ | PROT_WRITE);
#endif
	return true;
}

#if defined(_WIN32)
LONG CALLBACK veh(EXCEPTION_POINTERS* e) {
	if (e->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION &&
	    on_write_fault(reinterpret_cast<void*>(e->ExceptionRecord->ExceptionInformation[1])))
		return EXCEPTION_CONTINUE_EXECUTION;
	return EXCEPTION_CONTINUE_SEARCH;
}
void protect_all(bool ro) {
	DWORD old;
	VirtualProtect(g_mem, g_mem_size, ro ? PAGE_READONLY : PAGE_READWRITE, &old);
}
uint8_t* alloc(size_t n, bool watch) {
	return static_cast<uint8_t*>(
	    VirtualAlloc(nullptr, n, MEM_RESERVE | MEM_COMMIT | (watch ? MEM_WRITE_WATCH : 0), PAGE_READWRITE));
}
#else
void handler(int, siginfo_t* si, void*) {
	if (!on_write_fault(si->si_addr)) std::abort();
}
void protect_all(bool ro) { mprotect(g_mem, g_mem_size, ro ? PROT_READ : PROT_READ | PROT_WRITE); }
uint8_t* alloc(size_t n, bool) {
	void* p = mmap(nullptr, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
	return p == MAP_FAILED ? nullptr : static_cast<uint8_t*>(p);
}
#endif

double ms(std::chrono::steady_clock::time_point a, std::chrono::steady_clock::time_point b) {
	return std::chrono::duration<double, std::milli>(b - a).count();
}

struct Stat {
	std::vector<double> v;
	void add(double x) { v.push_back(x); }
	void print(const char* name) {
		std::sort(v.begin(), v.end());
		double s = 0;
		for (double x : v) s += x;
		std::printf("%-28s mean %.3f median %.3f p90 %.3f ms\n", name, s / double(v.size()), v[v.size() / 2],
		            v[std::min(v.size() - 1, v.size() * 9 / 10)]);
	}
};

}  // namespace

int main(int argc, char** argv) {
	const int dirty = argc > 1 ? std::atoi(argv[1]) : 100;
	const int frames = argc > 2 ? std::atoi(argv[2]) : 300;
	const int depth = argc > 3 ? std::atoi(argv[3]) : 8;
#if defined(_WIN32)
	SYSTEM_INFO si;
	GetSystemInfo(&si);
	g_page = si.dwPageSize;
#else
	g_page = size_t(sysconf(_SC_PAGESIZE));
#endif
	g_mem_size = (kBytes + g_page - 1) / g_page * g_page;
	std::printf("dirty_track_bench: %zu bytes, OS page %zu, %d dirty 4 KiB pages per frame, %d frames, depth %d\n",
	            g_mem_size, g_page, dirty, frames, depth);
	std::mt19937 rng(1);
	const size_t pages4k = g_mem_size / 4096;
	std::vector<size_t> hot(size_t(dirty) * 4);
	for (size_t& h : hot) h = rng() % pages4k;
	auto write_frame = [&](uint8_t* m, int f) {
		for (int i = 0; i < dirty; ++i) {
			const size_t pg = hot[rng() % hot.size()];
			reinterpret_cast<uint32_t*>(m + pg * 4096)[(rng() % 1024)] = uint32_t(f * 7919 + i);
		}
	};

	// full and compare
	{
		uint8_t* m = alloc(g_mem_size, false);
		std::memset(m, 1, g_mem_size);
		std::vector<std::vector<uint8_t>> ring(size_t(depth + 1), std::vector<uint8_t>(g_mem_size));
		std::vector<uint8_t> last(m, m + g_mem_size);
		Stat full, cmp, restore;
		for (int f = 0; f < frames; ++f) {
			write_frame(m, f);
			auto t0 = std::chrono::steady_clock::now();
			std::memcpy(ring[size_t(f % (depth + 1))].data(), m, g_mem_size);
			auto t1 = std::chrono::steady_clock::now();
			for (size_t o = 0; o < g_mem_size; o += 4096)
				if (std::memcmp(last.data() + o, m + o, 4096) != 0) {
					std::memcpy(last.data() + o, m + o, 4096);
				}
			auto t2 = std::chrono::steady_clock::now();
			full.add(ms(t0, t1));
			cmp.add(ms(t1, t2));
			if (f % 16 == 15) {
				auto r0 = std::chrono::steady_clock::now();
				std::memcpy(m, ring[size_t((f - depth) % (depth + 1))].data(), g_mem_size);
				restore.add(ms(r0, std::chrono::steady_clock::now()));
			}
		}
		full.print("full save (memcpy)");
		cmp.print("compare save");
		restore.print("full restore (memcpy)");
	}

	// undo: page protection
	{
		g_mem = alloc(g_mem_size, false);
		std::memset(g_mem, 1, g_mem_size);
#if defined(_WIN32)
		AddVectoredExceptionHandler(1, veh);
#else
		struct sigaction sa{};
		sa.sa_sigaction = handler;
		sa.sa_flags = SA_SIGINFO;
		sigemptyset(&sa.sa_mask);
		sigaction(SIGSEGV, &sa, nullptr);
		sigaction(SIGBUS, &sa, nullptr);
#endif
		std::vector<UndoLog> logs(size_t(depth + 1));
		Stat protect, fault, rest;
		uint64_t faults_total = 0;
		for (int f = 0; f < frames; ++f) {
			UndoLog& lg = logs[size_t(f % (depth + 1))];
			lg.pages.clear();
			lg.bytes.clear();
			g_log = &lg;
			auto t0 = std::chrono::steady_clock::now();
			protect_all(true);  // the save: everything read-only again
			auto t1 = std::chrono::steady_clock::now();
			const uint64_t f0 = g_faults;
			write_frame(g_mem, f);  // the frame's writes, with their faults
			auto t2 = std::chrono::steady_clock::now();
			faults_total += g_faults - f0;
			protect.add(ms(t0, t1));
			fault.add(ms(t1, t2));
			if (f % 16 == 15 && f >= depth) {
				// Back to the state before frame f - depth + 1's writes: the newest logs first.
				auto r0 = std::chrono::steady_clock::now();
				protect_all(false);
				for (int k = 0; k < depth; ++k) {
					UndoLog& l = logs[size_t((f - k) % (depth + 1))];
					for (size_t i = l.pages.size(); i-- > 0;)
						std::memcpy(g_mem + l.pages[i] * g_page, l.bytes.data() + i * g_page, g_page);
				}
				rest.add(ms(r0, std::chrono::steady_clock::now()));
			}
		}
		protect_all(false);
		std::printf("undo: %.1f faults (OS pages) per frame\n", double(faults_total) / frames);
		protect.print("undo: re-protect per frame");
		fault.print("undo: the frame's faults");
		rest.print("undo: restore of depth");
		g_mem = nullptr;
	}

#if defined(_WIN32)
	// watch: the kernel's write watch
	{
		uint8_t* m = alloc(g_mem_size, true);
		std::memset(m, 1, g_mem_size);
		ResetWriteWatch(m, g_mem_size);
		std::vector<void*> addrs(g_mem_size / g_page);
		std::vector<uint8_t> delta;
		Stat get;
		for (int f = 0; f < frames; ++f) {
			write_frame(m, f);
			auto t0 = std::chrono::steady_clock::now();
			ULONG_PTR n = addrs.size();
			DWORD gran = 0;
			GetWriteWatch(WRITE_WATCH_FLAG_RESET, m, g_mem_size, addrs.data(), &n, &gran);
			delta.resize(size_t(n) * g_page);
			for (ULONG_PTR i = 0; i < n; ++i) std::memcpy(delta.data() + i * g_page, addrs[i], g_page);
			get.add(ms(t0, std::chrono::steady_clock::now()));
		}
		get.print("watch: get+reset+copy");
	}
#endif
	return 0;
}
