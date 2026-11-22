// SPDX-License-Identifier: GPL-3.0-or-later
//
// Reference build only (an external ARMSX2 checkout, README.md): the emulator layer the pin's GS
// core calls, answered with fixed settings (README.md section 3):
// no settings store, no OSD, no ImGui overlay, no GS dumps, no MTGS thread (rt_gs_hw calls the GS
// on the caller's thread), no VM. Every function here is a stub of a pin symbol the link needs;
// the render window is the one rt_gs_hw::set_window() hands in.
#include "PrecompiledHeader.h"

#include "BuildVersion.h"
#include "Config.h"
#include "Counters.h"
#include "GS.h"
#include "GS/GS.h"
#include "GS/GSDumpBundle.h"
#include "GS/DriverReport/GSDriverReport.h"
#include "GS/Renderers/Common/GSDevice.h"
#include "GSDumpReplayer.h"
#include "Host.h"
#include "ImGui/FullscreenUI.h"
#include "ImGui/ImGuiManager.h"
#include "MTGS.h"
#include "Memory.h"
#include "PerformanceMetrics.h"
#include "VMManager.h"
#include "common/WindowInfo.h"
#include "imgui.h"
#include "imgui_internal.h"

#include <algorithm>
#include <cstdio>
#include <functional>
#include <thread>
#include <new>

// The window rt_gs_hw presents into (rt_gs_hw.mm sets it before GSopen).
std::optional<WindowInfo> g_rt_gs_hw_window;

// EmuConfig is a whole Pcsx2Config, whose constructor lives with every other subsystem's options;
// the GS reads only EmuConfig.GS. Storage of the right size, zeroed, with GS constructed in place.
// (The symbol of `extern Pcsx2Config EmuConfig;`: plain on Mach-O, MSVC-mangled on Windows.)
#if defined(_WIN32)
alignas(Pcsx2Config) unsigned char s_emu_config[sizeof(Pcsx2Config)] asm("?EmuConfig@@3UPcsx2Config@@A");
#else
alignas(Pcsx2Config) unsigned char s_emu_config[sizeof(Pcsx2Config)] asm("_EmuConfig");
#endif
void rt_gs_hw_init_emu_config(const Pcsx2Config::GSOptions& gs) {
	auto* cfg = reinterpret_cast<Pcsx2Config*>(s_emu_config);
	new (&cfg->GS) Pcsx2Config::GSOptions(gs);
}

bool FMVstarted = false;
double GetVerticalFrequency() { return 59.94; }
const char* ReportVideoMode() { return "NTSC"; }
const char* ReportInterlaceMode() { return "Interlaced"; }

namespace BuildVersion { const char* GitHash = "rt-gs-hw"; }

namespace EmuFolders {
std::string Cache, Logs, Resources, Snapshots, Textures, DataRoot;
}

namespace Host {
std::string_view TranslateToStringView(const std::string_view, const std::string_view msg) { return msg; }
std::string TranslateToString(const std::string_view, const std::string_view msg) { return std::string(msg); }
void AddKeyedOSDMessage(std::string, std::string message, float) { std::fprintf(stderr, "gs-pin: %s\n", message.c_str()); }
void AddIconOSDMessage(std::string, const char*, const std::string_view message, float) {
	std::fprintf(stderr, "gs-pin: %.*s\n", int(message.size()), message.data());
}
void ReportErrorAsync(const std::string_view title, const std::string_view message) {
	std::fprintf(stderr, "gs-pin: %.*s: %.*s\n", int(title.size()), title.data(), int(message.size()), message.data());
}
bool GetBaseBoolSettingValue(const char*, const char*, bool default_value) { return default_value; }
std::string GetStringSettingValue(const char*, const char*, const char* default_value) { return default_value; }
std::optional<WindowInfo> AcquireRenderWindow(bool) { return g_rt_gs_hw_window; }
void ReleaseRenderWindow() {}
void BeginPresentFrame() {}
#if defined(_WIN32)
// GSDevice11 leaves exclusive fullscreen through the host (never entered here: rt-boot's window
// is windowed).
bool IsFullscreen() { return false; }
void SetFullscreen(bool) {}
void RunOnCPUThread(std::function<void()> function, bool) { function(); }
#endif
}  // namespace Host

#if defined(_WIN32)
// common/ (Windows) asks for a minidump on a fatal assertion; rt-boot writes none.
namespace CrashHandler { void WriteDumpForCaller() {} }
#endif

// The Metal device ends and renders an ImGui frame on every present, so a context exists, with
// the default font and nothing drawn into it (no OSD).
namespace ImGuiManager {
bool Initialize() {
	ImGui::CreateContext();
	ImGuiIO& io = ImGui::GetIO();
	io.IniFilename = nullptr;
	io.BackendFlags |= ImGuiBackendFlags_RendererHasVtxOffset | ImGuiBackendFlags_RendererHasTextures;
	io.DisplayFramebufferScale = ImVec2(1, 1);
	const u32 w = g_rt_gs_hw_window ? std::max<u32>(1, g_rt_gs_hw_window->surface_width) : 640;
	const u32 h = g_rt_gs_hw_window ? std::max<u32>(1, g_rt_gs_hw_window->surface_height) : 448;
	io.DisplaySize = ImVec2(float(w), float(h));
	io.Fonts->AddFontDefault();
	NewFrame();
	return true;
}
void Shutdown(bool) {
	if (ImGui::GetCurrentContext()) ImGui::DestroyContext();
}
void WindowResized() {}
void RequestScaleUpdate() {}
void ReloadFonts() {}
void NewFrame() {
	ImGui::GetIO().DeltaTime = 1.0f / 60.0f;
	ImGui::NewFrame();
}
void SkipFrame() {
	ImGui::EndFrame();
	NewFrame();
}
void RenderOSD() {}
}  // namespace ImGuiManager

namespace FullscreenUI { void Render() {} }

namespace MTGS {
bool IsOpen() { return true; }
void RunOnGSThread(AsyncCallType func) { func(); }
void ApplySettings() {}
void ToggleSoftwareRendering() {}
}  // namespace MTGS

// Written on the GS thread, read and reset by PinGsMetal::gpu_ms on the guest thread.
std::atomic<double> g_rt_gs_hw_gpu_ms{0.0};

namespace PerformanceMetrics {
void Update(bool, bool, bool) {}
// The GPU milliseconds of each presented frame (GSRenderer::VSync), summed for PinGsMetal::gpu_ms.
void OnGPUPresent(float ms, u64, u64) {
	double cur = g_rt_gs_hw_gpu_ms.load();
	while (!g_rt_gs_hw_gpu_ms.compare_exchange_weak(cur, cur + ms)) {}
}
void SetGSBackThread(Threading::ThreadHandle) {}
InternalFPSMethod GetInternalFPSMethod() { return InternalFPSMethod::None; }
}  // namespace PerformanceMetrics

// The disc serial the replacement-texture folder is named after; set by rt_gs_hw.mm before GSopen
// only while replacement textures or the dump mode are on (empty otherwise, as before).
std::string g_rt_gs_hw_serial;

namespace VMManager {
// GSTextureReplacements reads it once when the renderer is created (Initialize) and on every
// texture-replacement startup check, all on the GS thread after open.
std::string GetDiscSerial() { return g_rt_gs_hw_serial; }
std::string GetTitle(bool) { return {}; }
u32 GetDiscCRC() { return 0; }
void NotifyTextureReplacementStartupComplete() {}
namespace Internal { u64 RegisterGSBackThread(const Threading::ThreadHandle*) { return 0; } }
}  // namespace VMManager

namespace GSDumpReplayer {
bool IsReplayingDump() { return false; }
bool IsRunner() { return false; }
void RenderUI() {}
}  // namespace GSDumpReplayer

namespace GSDumpBundle {
std::string ZipPath(const std::string& dump_base) { return dump_base + ".zip"; }
bool Pack(const std::string&, const std::vector<std::string>&) { return false; }
}  // namespace GSDumpBundle

namespace GSDriverReport {
void WriteSidecarForDump(const std::string&) {}
std::string SidecarPath(const std::string& dump_base) { return dump_base + ".json"; }
}  // namespace GSDriverReport

void GSDevice::CollectDriverReport(GSDriverReport::BackendReport&) const {}

namespace SysMemory {
u8* GetCodePtr(size_t) { return nullptr; }
bool HasCodeMemory() { return false; }
}  // namespace SysMemory

namespace PageFaultHandler {
HandlerResult HandlePageFault(void*, void*, bool) { return HandlerResult::ExecuteNextHandler; }
}

namespace PerformanceMetrics {
void SetGSSWThreadCount(u32) {}
void SetGSSWThread(u32, Threading::ThreadHandle) {}
}  // namespace PerformanceMetrics

namespace VMManager::Internal {
const std::vector<u32>& GetSoftwareRendererProcessorList() {
	static const std::vector<u32> none;
	return none;
}
}  // namespace VMManager::Internal

#if defined(_M_X64) || defined(__x86_64__)
// x86-64 (the D3D11 build): MultiISA.cpp reads the ISA flags for g_cpu (the SW JIT's choice of
// instructions). The pin is compiled for one ISA (CMakeLists.txt, RT_GS_PIN_X86_ARCH), so the
// flags are that ISA's; no CPU topology (cores 0, so no slow-gather check).
#include "cpuinfo.h"
extern "C" {
struct cpuinfo_x86_isa cpuinfo_isa;
bool CPUINFO_ABI cpuinfo_initialize(void) {
#ifdef __SSE4_1__
	cpuinfo_isa.sse4_1 = true;
#endif
#ifdef __AVX__
	cpuinfo_isa.avx = true;
#endif
#ifdef __AVX2__
	cpuinfo_isa.avx2 = true;
#endif
#ifdef __FMA__
	cpuinfo_isa.fma3 = true;
#endif
#ifdef __BMI__
	cpuinfo_isa.bmi = true;
#endif
#ifdef __BMI2__
	cpuinfo_isa.bmi2 = true;
#endif
	return true;
}
uint32_t CPUINFO_ABI cpuinfo_get_cores_count(void) { return 0; }
const struct cpuinfo_core* CPUINFO_ABI cpuinfo_get_core(uint32_t) { return nullptr; }
uint32_t CPUINFO_ABI cpuinfo_get_uarchs_count(void) { return 0; }
const struct cpuinfo_uarch_info* CPUINFO_ABI cpuinfo_get_uarch(uint32_t) { return nullptr; }
// common/HostSys.cpp GetCPUInfo (thread counts for the SW rasteriser's defaults): no package
// name, no clusters, the logical processors the system reports.
uint32_t CPUINFO_ABI cpuinfo_get_processors_count(void) { return std::max(1u, std::thread::hardware_concurrency()); }
const struct cpuinfo_package* CPUINFO_ABI cpuinfo_get_package(uint32_t) { return nullptr; }
uint32_t CPUINFO_ABI cpuinfo_get_clusters_count(void) { return 0; }
const struct cpuinfo_cluster* CPUINFO_ABI cpuinfo_get_clusters(void) { return nullptr; }
}
#else
extern "C" bool cpuinfo_initialize(void) { return true; }
#endif

