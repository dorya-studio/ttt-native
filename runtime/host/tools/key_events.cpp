// SPDX-License-Identifier: GPL-3.0-or-later
//
// key_events.h on macOS: an NSEvent local monitor (from C++ through the Objective-C runtime and
// a block) that keeps each key event's own timestamp. SDL2 stamps its events when it pumps them
// (SDL_GetTicks at the poll), which hides the wait between the key and the poll; NSEvent's
// timestamp is the time the event happened, in seconds of the system's uptime clock
// (mach_absolute_time, CACurrentMediaTime's clock). The monitor runs inside SDL_PumpEvents on
// the main thread (NSApplication sendEvent:).
#include "key_events.h"

#if defined(__APPLE__)
#include <mach/mach_time.h>
#include <objc/message.h>
#include <objc/runtime.h>

#include <chrono>
#include <mutex>

namespace rt::boot {
namespace {

std::mutex g_m;
std::vector<double> g_times;
bool g_started = false;

double uptime_s() {
	static mach_timebase_info_data_t tb = [] {
		mach_timebase_info_data_t t;
		mach_timebase_info(&t);
		return t;
	}();
	return double(mach_absolute_time()) * double(tb.numer) / double(tb.denom) * 1e-9;
}

double steady_s() {
	return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

}  // namespace

void key_events_start() {
	if (g_started) return;
	id cls = reinterpret_cast<id>(objc_getClass("NSEvent"));
	if (!cls) return;
	g_started = true;
	// NSEventMaskKeyDown | NSEventMaskKeyUp [T AppKit NSEvent.h: NSEventTypeKeyDown 10, KeyUp 11].
	const unsigned long long mask = (1ull << 10) | (1ull << 11);
	id (^handler)(id) = ^id(id ev) {
		const double ts = reinterpret_cast<double (*)(id, SEL)>(objc_msgSend)(ev, sel_registerName("timestamp"));
		// isARepeat is defined for key-down events only (it raises on others).
		const bool repeat = reinterpret_cast<unsigned long (*)(id, SEL)>(objc_msgSend)(ev, sel_registerName("type")) == 10 &&
		                    reinterpret_cast<bool (*)(id, SEL)>(objc_msgSend)(ev, sel_registerName("isARepeat"));
		if (!repeat && ts > 0) {
			const double t = ts + (steady_s() - uptime_s());
			std::lock_guard<std::mutex> l(g_m);
			if (g_times.size() < 256) g_times.push_back(t);
		}
		return ev;
	};
	// The monitor object is kept by AppKit until removed (never: it lives as long as the process).
	reinterpret_cast<id (*)(id, SEL, unsigned long long, id (^)(id))>(objc_msgSend)(
	    cls, sel_registerName("addLocalMonitorForEventsMatchingMask:handler:"), mask, handler);
}

std::vector<double> key_events_take() {
	std::lock_guard<std::mutex> l(g_m);
	std::vector<double> v;
	v.swap(g_times);
	return v;
}

}  // namespace rt::boot
#else
namespace rt::boot {
void key_events_start() {}
std::vector<double> key_events_take() { return {}; }
}  // namespace rt::boot
#endif
