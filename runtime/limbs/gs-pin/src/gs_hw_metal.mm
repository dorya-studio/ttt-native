// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_gs_hw's Metal backend (reference build only; gs_hw_backend.h): GSDeviceMTL presents on a CAMetalLayer it puts on
// the caller's NSView; its shaders are the flattened Metal source of the build, compiled at run
// time (README.md section 2). The present hooks are gs_hw_present_metal.mm's (built without
// the pin too).
#include "PrecompiledHeader.h"

#include "gs_hw_backend.h"

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#include <objc/runtime.h>

#include <atomic>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <sstream>
#include <vector>

namespace {

// The pin's GSMTLDevice loads its shaders with -[MTLDevice newLibraryWithFile:] from
// EmuFolders::Resources/Metal23.metallib (GSMTLDeviceInfo.mm loadMainLibrary). Without the
// Metal toolchain no metallib can be built, so that one path is answered from source: the
// device class's method is replaced (once) by one that compiles the flattened source for a
// path under the marker folder and forwards every other path.
constexpr const char* kMarkerDir = "/rt-gs-hw-shaders";
std::string g_shader_source;
IMP g_orig_new_library = nullptr;

// A "new" method: the caller (the pin, manual retain/release) owns the result, so ARC must
// hand it over at +1.
__attribute__((ns_returns_retained)) id rt_new_library_with_file(id self, SEL sel, NSString* path, NSError* __autoreleasing* err) {
	if (path && [path hasPrefix:@(kMarkerDir)]) {
		if (![path hasSuffix:@"Metal23.metallib"]) return nil;  // only the 2.3 library
		MTLCompileOptions* opt = [[MTLCompileOptions alloc] init];
		opt.languageVersion = MTLLanguageVersion2_3;
		opt.fastMathEnabled = YES;
		NSString* src = [[NSString alloc] initWithBytes:g_shader_source.data()
		                                         length:g_shader_source.size()
		                                       encoding:NSUTF8StringEncoding];
		NSError* e = nil;
		id lib = [(id<MTLDevice>)self newLibraryWithSource:src options:opt error:&e];
		if (!lib)
			std::fprintf(stderr, "rt_gs_hw: shader compile failed: %s\n",
			             e ? [[e localizedDescription] UTF8String] : "?");
		if (err) *err = e;
		return lib;
	}
	using Fn = __attribute__((ns_returns_retained)) id (*)(id, SEL, NSString*, NSError* __autoreleasing*);
	return reinterpret_cast<Fn>(g_orig_new_library)(self, sel, path, err);
}

void hook_device_class() {
	if (g_orig_new_library) return;
	id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
	if (!dev) return;
	Class cls = [(id)dev class];
	SEL sel = @selector(newLibraryWithFile:error:);
	Method m = class_getInstanceMethod(cls, sel);
	if (!m) return;
	g_orig_new_library = method_getImplementation(m);
	class_replaceMethod(cls, sel, reinterpret_cast<IMP>(rt_new_library_with_file), method_getTypeEncoding(m));
}

}  // namespace

namespace rt::gs::backend {

GSRendererType renderer() { return GSRendererType::Metal; }
const char* name() { return "Metal"; }

// The shader text: rt_gs_hw.metal next to the executable first (an installed copy of rt-boot keeps
// working after its build folder is gone), then the build's own file.
std::string default_shader_source() {
	auto read = [](const std::string& path) {
		std::ifstream f(path, std::ios::binary);
		if (!f) return std::string();
		std::stringstream ss;
		ss << f.rdbuf();
		return ss.str();
	};
	@autoreleasepool {
		NSString* exe = [[NSBundle mainBundle] executablePath];
		if (exe) {
			std::string beside = std::string([[exe stringByDeletingLastPathComponent] UTF8String]) + "/rt_gs_hw.metal";
			std::string s = read(beside);
			if (!s.empty()) return s;
		}
	}
#ifdef RT_GS_HW_SHADERS
	return read(RT_GS_HW_SHADERS);
#else
	return {};
#endif
}

bool prepare(void* ns_view, uint32_t width, uint32_t height, const std::string& shader_source, WindowInfo* wi,
             std::string* error) {
	if (shader_source.empty()) {
		*error = "no Metal shader source (RT_GS_HW_SHADERS)";
		return false;
	}
	g_shader_source = shader_source;
	hook_device_class();
	EmuFolders::Resources = kMarkerDir;
	*wi = WindowInfo();
	if (ns_view) {
		wi->type = WindowInfo::Type::MacOS;
		wi->window_handle = ns_view;
		wi->surface_width = width;
		wi->surface_height = height;
		wi->surface_scale = 1.0f;
	}
	return true;
}

// vsync_done: native_draw_metal.mm (the pin's device class needs manual reference counting).


}  // namespace rt::gs::backend
