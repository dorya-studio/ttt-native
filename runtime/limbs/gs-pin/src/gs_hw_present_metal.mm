// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_gs_hw's present hooks on Metal (gs_hw_present.h; split from gs_hw_metal.mm so the
// GS-thread host builds without the pin): the GS thread's name and priority, the hooked
// -[CAMetalLayer nextDrawable] of the window's layer (whoever presents into it: the pin's device
// or rt_render) and its records.
#include "gs_hw_present.h"

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <pthread/qos.h>

#include <atomic>
#include <cstdio>
#include <mutex>
#include <vector>

namespace {

// The present hooks: -[CAMetalLayer nextDrawable] replaced (once) by one that sets the layer's
// drawable count, times its own wait, and adds handlers to the drawable the pin gets (its
// presentedTime: --present-log, the frame record) and to the command buffer that presents it
// (GPUEndTime: the frame record). The pin calls nextDrawable on the GS thread inside GSvsync,
// after GetRenderCmdBuf, and presents from that same command buffer (GSDeviceMTL.mm
// DoBeginPresent/EndPresent).
IMP g_orig_next_drawable = nullptr;
std::mutex g_present_m;
std::vector<double> g_present_times;
bool g_present_log = false, g_timing = false, g_external = false;
uint32_t g_max_drawables = 0;
// Drawables handed out and presented-callbacks seen (presented or dropped): the presents still
// on their way to the display (presents_pending).
std::atomic<uint64_t> g_drawables_out{0}, g_drawables_done{0};

// CAMetalDrawable presentedTime and MTLCommandBuffer GPUEndTime are host times in seconds, the
// clock of CACurrentMediaTime (mach_absolute_time); the records use steady_clock.
double media_to_steady(double t) { return t + (rt::gs::backend::ft::steady_now() - CACurrentMediaTime()); }

id rt_next_drawable(id self, SEL sel) {
	if (g_max_drawables && [(CAMetalLayer*)self maximumDrawableCount] != g_max_drawables)
		[(CAMetalLayer*)self setMaximumDrawableCount:g_max_drawables];
	using rt::gs::backend::ft::mark;
	namespace ft = rt::gs::backend::ft;
	const uint64_t fid = g_timing ? ft::current() : 0;
	if (fid) mark(fid, ft::kDrawableBegin, ft::steady_now());
	id d = reinterpret_cast<id (*)(id, SEL)>(g_orig_next_drawable)(self, sel);
	if (fid) mark(fid, ft::kDrawableEnd, ft::steady_now());
	if (d) {
		g_drawables_out.fetch_add(1, std::memory_order_relaxed);
		[(id<MTLDrawable>)d addPresentedHandler:^(id<MTLDrawable> dr) {
			g_drawables_done.fetch_add(1, std::memory_order_release);
			const double t = dr.presentedTime;
			if (fid) mark(fid, t > 0 ? ft::kPresented : ft::kNeverShown, t > 0 ? media_to_steady(t) : 0.0);
			if (!g_present_log) return;
			std::lock_guard<std::mutex> l(g_present_m);
			g_present_times.push_back(t);
		}];
	}
	if (d && fid && !g_external) {
		if (void* cb = rt::gs::backend::render_cmdbuf()) {
			[(__bridge id<MTLCommandBuffer>)cb addCompletedHandler:^(id<MTLCommandBuffer> b) {
				mark(fid, ft::kGpuDone, b.GPUEndTime > 0 ? media_to_steady(b.GPUEndTime) : ft::steady_now());
			}];
		}
	}
	return d;
}

}  // namespace

namespace rt::gs::backend {

uint64_t presents_pending() {
	const uint64_t done = g_drawables_done.load(std::memory_order_acquire);
	const uint64_t out = g_drawables_out.load(std::memory_order_relaxed);
	return out > done ? out - done : 0;
}

void present_hooks_start(bool log, bool timing, uint32_t max_drawables, bool external) {
	g_present_log = g_present_log || log;
	g_external = g_external || external;
	g_timing = g_timing || timing;
	if (max_drawables) g_max_drawables = max_drawables;
	if (g_orig_next_drawable) return;
	Class cls = [CAMetalLayer class];
	SEL sel = @selector(nextDrawable);
	Method m = class_getInstanceMethod(cls, sel);
	if (!m) return;
	g_orig_next_drawable = method_getImplementation(m);
	class_replaceMethod(cls, sel, reinterpret_cast<IMP>(rt_next_drawable), method_getTypeEncoding(m));
}

void present_log_write(const std::string& path) {
	std::lock_guard<std::mutex> l(g_present_m);
	if (FILE* f = std::fopen(path.c_str(), "w")) {
		for (double t : g_present_times) std::fprintf(f, "%.6f\n", t);
		std::fclose(f);
	}
}

void gs_thread_started() {
	pthread_setname_np("rt-gs");
	pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
}

}  // namespace rt::gs::backend
