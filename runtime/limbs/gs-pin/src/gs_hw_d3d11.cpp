// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_gs_hw's D3D11 backend (reference build only; gs_hw_backend.h): GSDevice11 presents through a
// DXGI swap chain on the caller's HWND; it compiles its HLSL at run time from
// EmuFolders::Resources/shaders (the pin's bin/resources).
#include "PrecompiledHeader.h"

#include "gs_hw_backend.h"

#include "common/RedtapeWindows.h"

#include <cstdlib>
#include <filesystem>
#include <system_error>

namespace rt::gs::backend {

namespace {
namespace fs = std::filesystem;

bool has_shaders(const fs::path& dir) {
	std::error_code ec;
	return fs::exists(dir / "shaders" / "dx11" / "tfx.fx", ec);
}

// The resources folder: $RT_GS_HW_RESOURCES, else resources\ next to the executable (an
// installed copy), else the pin checkout's bin\resources the build was configured with.
std::string find_resources() {
	if (const char* env = std::getenv("RT_GS_HW_RESOURCES"); env && *env) return env;
	wchar_t exe[MAX_PATH];
	const DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
	if (n > 0 && n < MAX_PATH) {
		const fs::path p = fs::path(exe).parent_path() / "resources";
		if (has_shaders(p)) return p.string();  // the process code page: UTF-8 (rt-boot.manifest)
	}
#ifdef RT_GS_HW_RESOURCES
	return RT_GS_HW_RESOURCES;
#else
	return {};
#endif
}
}  // namespace

GSRendererType renderer() { return GSRendererType::DX11; }
const char* name() { return "D3D11"; }

std::string default_shader_source() { return {}; }

bool prepare(void* hwnd, uint32_t width, uint32_t height, const std::string&, WindowInfo* wi, std::string* error) {
	const std::string res = find_resources();
	if (res.empty() || !has_shaders(fs::path(res))) {
		*error = "no D3D11 shaders (shaders\\dx11\\tfx.fx) under '" + res +
		         "': copy the pin's bin\\resources next to rt-boot.exe as resources\\, or set RT_GS_HW_RESOURCES";
		return false;
	}
	EmuFolders::Resources = res;
	*wi = WindowInfo();
	if (hwnd) {
		wi->type = WindowInfo::Type::Win32;
		wi->window_handle = hwnd;
		wi->surface_width = width;
		wi->surface_height = height;
		wi->surface_scale = 1.0f;
	}
	return true;
}

void gs_thread_started() {
	SetThreadDescription(GetCurrentThread(), L"rt-gs");
	SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
}

void vsync_done(bool) {}  // D3D11's immediate context flushes on its own
void present_hooks_start(bool, bool, uint32_t, bool) {}  // frame records keep the GS thread's steps only
uint64_t presents_pending() { return 0; }
void present_log_write(const std::string&) {}

}  // namespace rt::gs::backend
