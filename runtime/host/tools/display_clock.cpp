// SPDX-License-Identifier: GPL-3.0-or-later
//
// display_clock.h on macOS: a CVDisplayLink on the main display; its callback (a CoreVideo
// thread, once a refresh) keeps the time of the refresh it reports as "now" and the refresh
// period. CVDisplayLink is deprecated since macOS 15 in favour of CADisplayLink (an Objective-C
// view API); the C API still runs and needs no Objective-C here.
#include "display_clock.h"

#if defined(__APPLE__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#include <CoreVideo/CoreVideo.h>
#include <mach/mach_time.h>

#include <atomic>
#include <chrono>
#include <thread>

namespace rt::boot {
namespace {

CVDisplayLinkRef g_link = nullptr;
std::atomic<double> g_vsync{0}, g_period{0};

double host_to_steady(uint64_t host) {
	static const mach_timebase_info_data_t tb = [] {
		mach_timebase_info_data_t t;
		mach_timebase_info(&t);
		return t;
	}();
	const double now_host = double(mach_absolute_time()) * double(tb.numer) / double(tb.denom) * 1e-9;
	const double now_steady = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
	return double(host) * double(tb.numer) / double(tb.denom) * 1e-9 + (now_steady - now_host);
}

CVReturn on_refresh(CVDisplayLinkRef, const CVTimeStamp* now, const CVTimeStamp*, CVOptionFlags, CVOptionFlags*, void*) {
	if (now && (now->flags & kCVTimeStampHostTimeValid)) {
		if (now->videoRefreshPeriod > 0 && now->videoTimeScale > 0)
			g_period.store(double(now->videoRefreshPeriod) / double(now->videoTimeScale), std::memory_order_relaxed);
		g_vsync.store(host_to_steady(now->hostTime), std::memory_order_release);
	}
	return kCVReturnSuccess;
}

}  // namespace

bool display_clock_start() {
	if (g_link) return true;
	if (CVDisplayLinkCreateWithActiveCGDisplays(&g_link) != kCVReturnSuccess || !g_link) return false;
	CVDisplayLinkSetOutputCallback(g_link, on_refresh, nullptr);
	if (CVDisplayLinkStart(g_link) != kCVReturnSuccess) {
		CVDisplayLinkRelease(g_link);
		g_link = nullptr;
		return false;
	}
	const double p = CVDisplayLinkGetActualOutputVideoRefreshPeriod(g_link);
	if (p > 0) g_period.store(p);
	return true;
}

bool display_clock_now(double* vsync, double* period) {
	const double v = g_vsync.load(std::memory_order_acquire), p = g_period.load(std::memory_order_relaxed);
	if (v <= 0 || p <= 0) return false;
	*vsync = v;
	*period = p;
	return true;
}

void display_clock_stop() {
	if (!g_link) return;
	CVDisplayLinkStop(g_link);
	CVDisplayLinkRelease(g_link);
	g_link = nullptr;
}

void precise_sleep(double s) {
	if (s > 0) std::this_thread::sleep_for(std::chrono::duration<double>(s));
}

}  // namespace rt::boot
#pragma clang diagnostic pop
#elif defined(_WIN32)
// PI4: on Windows the desktop compositor's timing (DwmGetCompositionTimingInfo): the refresh
// period and the time of the last refresh (QueryPerformanceCounter), read when asked. It still
// reports with an exclusive mode or an independent flip (the compositor's clock is the display's).
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dwmapi.h>

#include <chrono>
#include <cstdint>
#include <thread>

namespace rt::boot {
namespace {
bool g_on = false;
double qpc_to_steady(int64_t q) {
	static const double freq = [] {
		LARGE_INTEGER f;
		QueryPerformanceFrequency(&f);
		return double(f.QuadPart);
	}();
	LARGE_INTEGER now;
	QueryPerformanceCounter(&now);
	const double now_steady = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
	return now_steady - double(now.QuadPart - q) / freq;
}
}  // namespace

bool display_clock_start() {
	double v = 0, p = 0;
	g_on = true;
	g_on = display_clock_now(&v, &p);
	return g_on;
}

bool display_clock_now(double* vsync, double* period) {
	if (!g_on) return false;
	DWM_TIMING_INFO ti = {};
	ti.cbSize = sizeof ti;
	if (FAILED(DwmGetCompositionTimingInfo(nullptr, &ti)) || ti.rateRefresh.uiNumerator == 0) return false;
	*period = double(ti.rateRefresh.uiDenominator) / double(ti.rateRefresh.uiNumerator);
	*vsync = qpc_to_steady(int64_t(ti.qpcVBlank));
	return *period > 0;
}

void display_clock_stop() { g_on = false; }

void precise_sleep(double s) {
	if (!(s > 0)) return;
	using clk = std::chrono::steady_clock;
	const auto end = clk::now() + std::chrono::duration_cast<clk::duration>(std::chrono::duration<double>(s));
	// One timer per thread (the guest thread sleeps here); CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
	// (Windows 10 1803+), else an ordinary one.
	thread_local HANDLE timer = [] {
		HANDLE h = CreateWaitableTimerExW(nullptr, nullptr, 0x00000002 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */,
		                                  TIMER_ALL_ACCESS);
		return h ? h : CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
	}();
	const double coarse = s - 0.0007;
	if (timer && coarse > 0) {
		LARGE_INTEGER due;
		due.QuadPart = -LONGLONG(coarse * 1e7);  // relative, 100 ns units
		if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(timer, INFINITE);
	} else if (!timer && coarse > 0.002) {
		std::this_thread::sleep_for(std::chrono::duration<double>(coarse - 0.0015));
	}
	while (clk::now() < end) std::this_thread::yield();
}

}  // namespace rt::boot
#else
#include <chrono>
#include <thread>

namespace rt::boot {
bool display_clock_start() { return false; }
bool display_clock_now(double*, double*) { return false; }
void display_clock_stop() {}
void precise_sleep(double s) {
	if (s > 0) std::this_thread::sleep_for(std::chrono::duration<double>(s));
}
}  // namespace rt::boot
#endif
