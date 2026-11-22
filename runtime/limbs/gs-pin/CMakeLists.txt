# SPDX-License-Identifier: GPL-3.0-or-later
#
# rt_gs_hw (README.md). The default build (the releases' only build) is the GS-thread host
# alone: src/gs_hw_ring.cpp + src/gs_hw_nopin.cpp + the present hooks (src/gs_hw_present_metal.mm
# on macOS, src/gs_hw_present_win.cpp on Windows): the ring and the GS thread feeding our renderer
# (runtime/render, rt-boot --render native), no third-party source (RT_GS_HW_PIN=0).
#
# Opt-in reference build for development comparisons only: the GS core of ARMSX2 ("the pin":
# GSState, GSRendererHW, the texture cache) with one of its GPU devices, compiled in place behind
# rt_gif's GsSink from an external ARMSX2 checkout given as RT_GS_PIN_DIR. That checkout (GPL code
# of the PCSX2/ARMSX2 projects) is not part of this repository and is never compiled into a
# release. Without it RT_GS_PIN_METAL falls back to the default build; RT_GS_PIN_D3D11 leaves
# rt_gs_hw out (keep both OFF, the default).
#   Metal (GSDeviceMTL)  darwin-aarch64, RT_GS_PIN_METAL=ON
#   D3D11 (GSDevice11)   windows-x86_64, RT_GS_PIN_D3D11=ON
# Nothing is fetched: the checkout's own 3rdparty/ (fmt, imgui, lzma, plutovg/plutosvg, vixl or
# xbyak) is compiled in place; zstd, libpng, libjpeg, libwebp and freetype come from the system
# (Homebrew on macOS, as the pin's own macOS build takes them; vcpkg on Windows, through its
# toolchain file).
#
# Standalone probe (compiles and links the pin's GS core with our stubs):
#   cmake -S runtime/limbs/gs-pin -B build/gs-pin -G Ninja -DCMAKE_BUILD_TYPE=Release \
#         -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ -DRT_GS_PIN_DIR=/path/to/armsx2-checkout
#   cmake --build build/gs-pin -- -k 0
cmake_minimum_required(VERSION 3.20)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
	project(rt_gs_hw_probe LANGUAGES C CXX)
	if(APPLE)
		set(RT_GS_PIN_METAL ON)
	elseif(WIN32)
		set(RT_GS_PIN_D3D11 ON)
	endif()
	set(RT_GS_PIN_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../../build/engine-src" CACHE PATH "An external ARMSX2 checkout (not part of this repository)")
endif()

# The host without the pin, for rt_render on Metal (rt-boot --gs metal --render native).
macro(_rt_gs_hw_nopin why)
	if(APPLE AND TARGET rt_render AND RT_RENDER_METAL AND NOT TARGET rt_gs_hw)
		enable_language(OBJCXX)
		# gs_hw_ring.cpp is Objective-C++ here (an autorelease pool around the GS thread's work).
		set_source_files_properties(src/gs_hw_ring.cpp PROPERTIES LANGUAGE OBJCXX)
		add_library(rt_gs_hw STATIC src/gs_hw_ring.cpp src/gs_hw_nopin.cpp src/gs_hw_present_metal.mm)
		target_include_directories(rt_gs_hw PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
		target_compile_definitions(rt_gs_hw PUBLIC RT_GS_HW_PIN=0 RT_GS_HW_BACKEND_none=1)
		target_compile_options(rt_gs_hw PRIVATE $<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>)
		set_target_properties(rt_gs_hw PROPERTIES CXX_STANDARD 20 OBJCXX_STANDARD 20)
		target_link_libraries(rt_gs_hw PUBLIC rt_gif "-framework Metal" "-framework QuartzCore" "-framework Foundation"
			PRIVATE rt_flags)
		message(STATUS "rt_gs_hw: the GS-thread host without the pin (${why}; rt-boot --render native only)")
	elseif(WIN32 AND TARGET rt_render AND RT_RENDER_D3D11 AND NOT TARGET rt_gs_hw)
		# The same host on Windows, for rt_render's D3D11 backend (rt-boot --gs d3d11).
		add_library(rt_gs_hw STATIC src/gs_hw_ring.cpp src/gs_hw_nopin.cpp src/gs_hw_present_win.cpp)
		target_include_directories(rt_gs_hw PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
		target_compile_definitions(rt_gs_hw PUBLIC RT_GS_HW_PIN=0 RT_GS_HW_BACKEND_none=1)
		set_target_properties(rt_gs_hw PROPERTIES CXX_STANDARD 20)
		target_link_libraries(rt_gs_hw PUBLIC rt_gif PRIVATE rt_flags)
		message(STATUS "rt_gs_hw: the GS-thread host without the pin (${why}; rt-boot --gs d3d11 --render native only)")
	endif()
endmacro()

set(_rt_gs_backend "")
if(APPLE AND CMAKE_SYSTEM_PROCESSOR MATCHES "arm64|aarch64" AND RT_GS_PIN_METAL)
	set(_rt_gs_backend metal)
elseif(WIN32 AND CMAKE_SYSTEM_PROCESSOR MATCHES "AMD64|x86_64|amd64" AND RT_GS_PIN_D3D11)
	set(_rt_gs_backend d3d11)
endif()
if(NOT _rt_gs_backend)
	_rt_gs_hw_nopin("RT_GS_PIN_METAL=OFF, RT_GS_PIN_D3D11=OFF")
	return()
endif()
get_filename_component(_p "${RT_GS_PIN_DIR}" ABSOLUTE)

if(_rt_gs_backend STREQUAL "metal")
	enable_language(OBJCXX)
	if(NOT EXISTS "${_p}/pcsx2/GS/Renderers/Metal/GSDeviceMTL.mm")
		message(STATUS "rt_gs_hw: no pin Metal GS sources under ${_p}")
		_rt_gs_hw_nopin("no pin sources")
		return()
	endif()
	find_path(_rt_zstd_inc zstd.h HINTS /opt/homebrew/include)
	find_library(_rt_zstd_lib zstd HINTS /opt/homebrew/lib)
	find_path(_rt_png_inc png.h HINTS /opt/homebrew/include)
	find_library(_rt_png_lib png16 HINTS /opt/homebrew/lib)
	if(NOT _rt_zstd_lib OR NOT _rt_png_lib)
		message(STATUS "rt_gs_hw: the pin needs zstd and libpng (brew install zstd libpng)")
		_rt_gs_hw_nopin("the pin's libraries missing")
		return()
	endif()
	find_path(_rt_ft_inc ft2build.h HINTS /opt/homebrew/include/freetype2)
	find_library(_rt_ft_lib freetype HINTS /opt/homebrew/lib)
	find_library(_rt_jpeg_lib jpeg HINTS /opt/homebrew/lib)
	find_library(_rt_webp_lib webp HINTS /opt/homebrew/lib)
	set(_rt_pin_libs "${_rt_zstd_lib}" "${_rt_png_lib}" "${_rt_jpeg_lib}" "${_rt_webp_lib}" "${_rt_ft_lib}")
	set(_rt_pin_dep_inc "${_rt_zstd_inc}" "${_rt_png_inc}" "${_rt_ft_inc}")
else()
	if(NOT EXISTS "${_p}/pcsx2/GS/Renderers/DX11/GSDevice11.cpp")
		message(STATUS "rt_gs_hw skipped: no pin D3D11 GS sources under ${_p}")
		return()
	endif()
	# vcpkg's static libraries with the dynamic C runtime (triplet x64-windows-static-md), found
	# through vcpkg's toolchain file.
	find_package(zstd CONFIG QUIET)
	find_package(PNG QUIET)
	find_package(JPEG QUIET)
	find_package(WebP CONFIG QUIET)
	find_package(Freetype QUIET)
	find_package(directx-headers CONFIG QUIET)  # D3D.cpp's <directx/d3d12.h> (adapter enumeration)
	if(NOT TARGET zstd::libzstd_static OR NOT PNG_FOUND OR NOT JPEG_FOUND OR NOT TARGET WebP::webp OR NOT FREETYPE_FOUND
	   OR NOT TARGET Microsoft::DirectX-Headers)
		message(STATUS "rt_gs_hw skipped: needs zstd, libpng, libjpeg-turbo, libwebp, freetype and directx-headers "
			"(vcpkg install ... --triplet x64-windows-static-md, then -DCMAKE_TOOLCHAIN_FILE=<vcpkg>/scripts/buildsystems/vcpkg.cmake -DVCPKG_TARGET_TRIPLET=x64-windows-static-md)")
		return()
	endif()
	# (With vcpkg's toolchain file, FindPNG and FindFreetype bring the static libraries' own
	# dependencies: zlib, bzip2, brotli.)
	set(_rt_pin_libs zstd::libzstd_static PNG::PNG JPEG::JPEG WebP::webp Freetype::Freetype Microsoft::DirectX-Headers)
	set(_rt_pin_dep_inc "")
endif()

# The pin's GS source list (pcsx2/CMakeLists.txt pcsx2GSSources + pcsx2GSSourcesUnshared), minus
# GSDumpBundle (libzip) and the driver report, plus the device and the SW JIT of the backend.
set(_gs
	GS/GS.cpp GS/GSCacheFile.cpp GS/GSClut.cpp GS/GSDrawingContext.cpp GS/GSDrawingEnvironment.cpp
	GS/GSDump.cpp GS/GSLocalMemory.cpp GS/GSLzma.cpp GS/GSPerfMon.cpp GS/GSPng.cpp
	GS/GSRingHeap.cpp GS/GSState.cpp GS/GSTables.cpp GS/GSUtil.cpp GS/GSVector.cpp GS/MultiISA.cpp
	GS/GSBlock.cpp GS/GSLocalMemoryMultiISA.cpp GS/GSXXH.cpp
	GS/Renderers/Common/GSDevice.cpp GS/Renderers/Common/GSDirtyRect.cpp
	GS/Renderers/Common/GSFieldShiftDetector.cpp GS/Renderers/Common/GSFunctionMap.cpp
	GS/Renderers/Common/GSHeadlessPresent.cpp GS/Renderers/Common/GSGPUDriverProfile.cpp
	GS/Renderers/Common/GSGPUProfile.cpp GS/Renderers/Common/GSGPUProfileMali.cpp
	GS/Renderers/Common/GSGPUProfileAdreno.cpp GS/Renderers/Common/GSGPUProfilePowerVR.cpp
	GS/Renderers/Common/GSPassScheduler.cpp GS/Renderers/Common/GSRenderer.cpp
	GS/Renderers/Common/GSTexture.cpp GS/Renderers/Common/GSVertexTrace.cpp
	GS/Renderers/Common/GSVertexTraceFMM.cpp
	GS/Renderers/Null/GSDeviceNone.cpp GS/Renderers/Null/GSRendererNull.cpp
	GS/Renderers/HW/GSDrawLog.cpp GS/Renderers/HW/GSHwHack.cpp GS/Renderers/HW/GSLineRuns.cpp
	GS/Renderers/HW/GSRendererHW.cpp GS/Renderers/HW/GSRendererHWMultiISA.cpp
	GS/Renderers/HW/GSTextureCache.cpp GS/Renderers/HW/GSTextureReplacementLoaders.cpp
	GS/Renderers/HW/GSTextureReplacements.cpp GS/Renderers/HW/GSTextureUpscaler.cpp
	GS/Renderers/SW/GSTextureCacheSW.cpp GS/Renderers/SW/GSDrawScanline.cpp
	GS/Renderers/SW/GSRasterizer.cpp GS/Renderers/SW/GSRendererSW.cpp)
# The pin's common/ pieces the GS needs (common/CMakeLists.txt).
set(_common AlignedMalloc.cpp Assertions.cpp Console.cpp Error.cpp FileSystem.cpp HostSys.cpp Image.cpp
	Perf.cpp ReadbackSpinManager.cpp SmallString.cpp StringUtil.cpp TextureDecompress.cpp Timer.cpp
	WindowInfo.cpp ProgressCallback.cpp FastJmp.cpp HostVFS.cpp Semaphore.cpp)
if(_rt_gs_backend STREQUAL "metal")
	# The Apple Metal files and the arm64 SW JIT; common/'s Darwin branch.
	list(APPEND _gs
		GS/Renderers/SW/GSDrawScanlineCodeGenerator.arm64.cpp GS/Renderers/SW/GSSetupPrimCodeGenerator.arm64.cpp
		GS/Renderers/Metal/GSDeviceMTL.mm GS/Renderers/Metal/GSMTLDeviceInfo.mm
		GS/Renderers/Metal/GSTextureMTL.mm)
	list(APPEND _common Darwin/DarwinThreads.cpp Darwin/DarwinMisc.cpp Linux/LnxHostSys.cpp)
else()
	# The D3D11 device (D3D.cpp is the adapter and shader-compiler helper GSDevice11 uses), the
	# D3D12 device GS.cpp's device factory names on Windows (built, not used by rt-boot), the x86
	# SW JIT (xbyak); common/'s Windows branch (MD5Digest: D3D11ShaderCache's keys).
	list(APPEND _gs
		GS/Renderers/SW/GSDrawScanlineCodeGenerator.all.cpp GS/Renderers/SW/GSSetupPrimCodeGenerator.all.cpp
		GS/Renderers/DX11/D3D.cpp GS/Renderers/DX11/D3D11ShaderCache.cpp GS/Renderers/DX11/GSDevice11.cpp
		GS/Renderers/DX11/GSTexture11.cpp
		GS/Renderers/DX12/D3D12Builders.cpp GS/Renderers/DX12/D3D12DescriptorHeapManager.cpp
		GS/Renderers/DX12/D3D12ShaderCache.cpp GS/Renderers/DX12/D3D12StreamBuffer.cpp
		GS/Renderers/DX12/GSDevice12.cpp GS/Renderers/DX12/GSTexture12.cpp)
	list(APPEND _common Windows/WinThreads.cpp Windows/WinHostSys.cpp Windows/WinMisc.cpp MD5Digest.cpp)
endif()
list(TRANSFORM _gs PREPEND "${_p}/pcsx2/")
list(TRANSFORM _common PREPEND "${_p}/common/")
set(_imgui imgui.cpp imgui_draw.cpp imgui_tables.cpp imgui_widgets.cpp imgui_freetype.cpp)
list(TRANSFORM _imgui PREPEND "${_p}/3rdparty/imgui/src/")
# The pin builds imgui with IMGUI_ENABLE_FREETYPE and plutosvg (3rdparty/imgui imconfig.h).
file(GLOB _pluto "${_p}/3rdparty/plutovg/source/*.c" "${_p}/3rdparty/plutosvg/source/*.c")
set(_lzma 7zCrc.c 7zCrcOpt.c Alloc.c CpuArch.c LzFind.c LzmaDec.c LzmaEnc.c Lzma2Dec.c Lzma2Enc.c
	Xz.c XzCrc64.c XzCrc64Opt.c XzDec.c XzEnc.c XzIn.c Bra.c Bra86.c BraIA64.c Delta.c Sha256.c
	Sha256Opt.c MtCoder.c MtDec.c Threads.c Lzma2DecMt.c LzFindMt.c LzFindOpt.c SwapBytes.c 7zStream.c)
list(TRANSFORM _lzma PREPEND "${_p}/3rdparty/lzma/src/")
set(_vixl "")
if(_rt_gs_backend STREQUAL "metal")
	file(GLOB _vixl "${_p}/3rdparty/vixl/src/*.cc" "${_p}/3rdparty/vixl/src/aarch64/*.cc")
	list(FILTER _vixl EXCLUDE REGEX "simulator-aarch64|debugger-aarch64")
endif()

# Pcsx2Config::GSOptions (defaults, comparisons, LoadSave) is in the pin's Pcsx2Config.cpp, which
# also holds every other subsystem's options (pads, USB, memory cards). Its GSOptions part is cut
# out at configure time, by the pin's own text between two markers, into the build folder;
# nothing of it is copied into our tree.
file(READ "${_p}/pcsx2/Pcsx2Config.cpp" _cfg)
string(FIND "${_cfg}" "const char* Pcsx2Config::GSOptions::AspectRatioNames" _a0)
string(FIND "${_cfg}" "const char* Pcsx2Config::AchievementsOptions::OverlayPositionNames" _a1)
string(FIND "${_cfg}" "const char* Pcsx2Config::GSOptions::GetRendererName" _b0)
string(FIND "${_cfg}" "static constexpr const std::array s_spu2_sync_mode_names" _b1)
if(_a0 LESS 0 OR _a1 LESS _a0 OR _b0 LESS _a1 OR _b1 LESS _b0)
	message(FATAL_ERROR "rt_gs_hw: the GSOptions markers moved in ${_p}/pcsx2/Pcsx2Config.cpp")
endif()
math(EXPR _al "${_a1} - ${_a0}")
math(EXPR _bl "${_b1} - ${_b0}")
string(SUBSTRING "${_cfg}" ${_a0} ${_al} _cfg_a)
string(SUBSTRING "${_cfg}" ${_b0} ${_bl} _cfg_b)
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/pin_gs_options.cpp"
"// Generated from the pin's pcsx2/Pcsx2Config.cpp (GPL-3.0+, PCSX2 Dev Team): GSOptions only.
#include \"common/FileSystem.h\"
#include \"common/Path.h\"
#include \"common/SettingsInterface.h\"
#include \"common/SettingsWrapper.h\"
#include \"common/StringUtil.h\"
#include \"common/SmallString.h\"
#include \"Config.h\"
#include \"GS.h\"
#include \"Host.h\"
#include \"fmt/format.h\"\n#define OpEqu(field) (field == right.field)
${_cfg_a}
${_cfg_b}
")

set(_rt_pin_inc
	"${_p}/pcsx2" "${_p}"
	"${_p}/3rdparty/fmt/include" "${_p}/3rdparty/imgui/include" "${_p}/3rdparty/cpuinfo/include"
	"${_p}/3rdparty/fast_float/include" "${_p}/3rdparty/include"
	"${_p}/3rdparty/lzma/include" ${_rt_pin_dep_inc}
	"${_p}/3rdparty/plutovg/include" "${_p}/3rdparty/plutosvg/source")
set(_rt_pin_defs FMT_USE_EXCEPTIONS=0 FMT_USE_RTTI=0 _7ZIP_ST PLUTOSVG_BUILD_STATIC PLUTOVG_BUILD_STATIC
	PLUTOSVG_HAS_FREETYPE)
if(_rt_gs_backend STREQUAL "metal")
	list(APPEND _rt_pin_inc "${_p}/3rdparty/vixl/include" "${_p}/3rdparty/vixl/include/vixl"
		"${_p}/3rdparty/vixl/include/vixl/aarch64")
	list(APPEND _rt_pin_defs __POSIX__ VIXL_INCLUDE_TARGET_A64 VIXL_CODE_BUFFER_MALLOC PCSX2_HAS_METALFX=0)
else()
	# The pin's Windows definitions (pcsx2/CMakeLists.txt, cmake/BuildParameters.cmake) and its
	# header-only Windows dependencies: WIL (COM pointers), xbyak (the SW JIT), D3D12MemAlloc and
	# Vulkan headers that D3D.cpp's adapter enumeration includes.
	list(APPEND _rt_pin_inc "${_p}/3rdparty/winwil/include" "${_p}/3rdparty/xbyak"
		"${_p}/3rdparty/d3d12memalloc/include" "${_p}/3rdparty/vulkan/include")
	list(APPEND _rt_pin_defs _M_X86=1 WINVER=0x0A00 _WIN32_WINNT=0x0A00 WIN32_LEAN_AND_MEAN WIL_SUPPRESS_EXCEPTIONS
		_CRT_NONSTDC_NO_WARNINGS _CRT_SECURE_NO_WARNINGS CRT_SECURE_NO_DEPRECATE _SCL_SECURE_NO_WARNINGS
		_UNICODE UNICODE)
endif()

set(_d3d12ma "")
if(_rt_gs_backend STREQUAL "d3d11")
	set(_d3d12ma "${_p}/3rdparty/d3d12memalloc/src/D3D12MemAlloc.cpp")
	set_source_files_properties(${_d3d12ma} PROPERTIES SKIP_PRECOMPILE_HEADERS ON)
endif()
add_library(rt_gs_hw_pin STATIC ${_gs} ${_common} ${_imgui} ${_lzma} ${_vixl} ${_pluto} ${_d3d12ma}
	"${_p}/3rdparty/fmt/src/format.cc" "${_p}/3rdparty/fmt/src/os.cc" "${_p}/common/SettingsWrapper.cpp"
	"${CMAKE_CURRENT_BINARY_DIR}/pin_gs_options.cpp" src/pin_stubs.cpp)
target_include_directories(rt_gs_hw_pin PUBLIC ${_rt_pin_inc})
target_compile_definitions(rt_gs_hw_pin PUBLIC ${_rt_pin_defs})
if(_rt_gs_backend STREQUAL "metal")
	target_compile_options(rt_gs_hw_pin PRIVATE -w -march=armv8.1-a -ffp-contract=fast -fno-strict-aliasing)
else()
	# One ISA, chosen at build time (MultiISA.h without MULTI_ISA_*: isa_native). x86-64-v3 is
	# AVX2, FMA and BMI2 (Haswell, Zen and later).
	set(RT_GS_PIN_X86_ARCH "x86-64-v3" CACHE STRING "-march for the pin's GS on x86-64 (x86-64-v2 = SSE4.2 only)")
	# (C and C++ only: the MASM assembler takes none of these.)
	target_compile_options(rt_gs_hw_pin PUBLIC "$<$<COMPILE_LANGUAGE:C,CXX>:-march=${RT_GS_PIN_X86_ARCH}>")
	target_compile_options(rt_gs_hw_pin PRIVATE "$<$<COMPILE_LANGUAGE:C,CXX>:-w;-fno-strict-aliasing>")
endif()
set_target_properties(rt_gs_hw_pin PROPERTIES CXX_STANDARD 20)
if(_rt_gs_backend STREQUAL "metal")
	set_target_properties(rt_gs_hw_pin PROPERTIES OBJCXX_STANDARD 20)
endif()
set_source_files_properties(${_lzma} ${_pluto} PROPERTIES SKIP_PRECOMPILE_HEADERS ON)
set_source_files_properties(${_vixl} ${_imgui} "${_p}/3rdparty/fmt/src/format.cc" "${_p}/3rdparty/fmt/src/os.cc"
	PROPERTIES SKIP_PRECOMPILE_HEADERS ON)
target_precompile_headers(rt_gs_hw_pin PRIVATE "$<$<COMPILE_LANGUAGE:CXX,OBJCXX>:${_p}/pcsx2/PrecompiledHeader.h>")
target_link_libraries(rt_gs_hw_pin PUBLIC ${_rt_pin_libs})
if(_rt_gs_backend STREQUAL "metal")
	target_link_libraries(rt_gs_hw_pin PUBLIC "-framework Metal" "-framework QuartzCore" "-framework Foundation"
		"-framework AppKit" "-framework IOKit" "-weak_framework MetalFX")
else()
	# FastJmp (setjmp for libjpeg's error path in common/Image.cpp) is MASM on Windows: LLVM's
	# llvm-ml64, or MSVC's ml64.
	if(NOT CMAKE_ASM_MASM_COMPILER)
		get_filename_component(_rt_llvm_bin "${CMAKE_CXX_COMPILER}" DIRECTORY)
		find_program(_rt_ml64 NAMES llvm-ml64 ml64 HINTS "${_rt_llvm_bin}")
		if(_rt_ml64)
			set(CMAKE_ASM_MASM_COMPILER "${_rt_ml64}")
		endif()
	endif()
	enable_language(ASM_MASM)
	target_sources(rt_gs_hw_pin PRIVATE "${_p}/common/FastJmp.asm")
	set_source_files_properties("${_p}/common/FastJmp.asm" PROPERTIES SKIP_PRECOMPILE_HEADERS ON)
	# The pin's Windows libraries (pcsx2/CMakeLists.txt PCSX2_FLAGS, common/): onecore for
	# VirtualAlloc2 and MapViewOfFile3 (common/Windows/WinHostSys.cpp). dxcompiler.dll (the
	# D3D12 shader compiler, not a system DLL) is delay-loaded as in the pin, so nothing needs it
	# unless a D3D12 device compiles a shader.
	target_link_libraries(rt_gs_hw_pin PUBLIC d3d11 d3d12 dxgi d3dcompiler dxcompiler dxguid winmm pathcch shlwapi
		ole32 user32 gdi32 dwmapi onecore delayimp)
	target_link_options(rt_gs_hw_pin INTERFACE "LINKER:/DELAYLOAD:dxcompiler.dll")
endif()

if(NOT TARGET rt_gif)
	add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../../gif" gif)
endif()

if(_rt_gs_backend STREQUAL "metal")
	# The Metal shaders, flattened by the host preprocessor into one source the device compiles at
	# run time (gs_hw_metal.mm). __METAL_VERSION__ 230 is the pin's Metal23 library
	# (-std=macos-metal2.3).
	set(_mtl "${_p}/pcsx2/GS/Renderers/Metal")
	file(READ "${CMAKE_CURRENT_SOURCE_DIR}/src/all_shaders.metal.in" _all)
	string(REPLACE "@M@" "${_mtl}" _all "${_all}")
	file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/shaders/all.metal" "${_all}")
	file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/shaders/fake/metal_stdlib" "")
	file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/shaders/fake/simd/simd.h" "")
	file(GLOB _mtl_deps "${_mtl}/*.metal" "${_mtl}/*.h" "${_p}/pcsx2/GS/Renderers/Common/GSShaderEnums.h")
	set(_flat "${CMAKE_CURRENT_BINARY_DIR}/shaders/rt_gs_hw.metal")
	add_custom_command(OUTPUT "${_flat}"
		COMMAND "${CMAKE_CXX_COMPILER}" -E -P -x c++ -std=c++17 -nostdinc
		        "-I${CMAKE_CURRENT_BINARY_DIR}/shaders/fake" -D__METAL_VERSION__=230 -D__METAL_MACOS__
		        "${CMAKE_CURRENT_BINARY_DIR}/shaders/all.metal" -o "${_flat}.body"
		COMMAND "${CMAKE_COMMAND}" -E echo "#include <metal_stdlib>" > "${_flat}"
		COMMAND "${CMAKE_COMMAND}" -E echo "#include <simd/simd.h>" >> "${_flat}"
		COMMAND cat "${_flat}.body" >> "${_flat}"
		DEPENDS ${_mtl_deps} "${CMAKE_CURRENT_SOURCE_DIR}/src/all_shaders.metal.in"
		VERBATIM)
	add_custom_target(rt_gs_hw_shaders DEPENDS "${_flat}")

	# gs_hw.cpp is Objective-C++ here (the autorelease pools around the pin's Metal calls).
	set_source_files_properties(src/gs_hw.cpp src/gs_hw_ring.cpp PROPERTIES LANGUAGE OBJCXX)
	add_library(rt_gs_hw STATIC src/gs_hw.cpp src/gs_hw_ring.cpp src/gs_hw_metal.mm src/gs_hw_present_metal.mm
		src/native_draw_metal.mm src/native_hud_metal.mm src/asset_map.cpp)
	# The pin's MRCOwned needs manual reference counting (like the pin's own Metal files).
	set_source_files_properties(src/native_draw_metal.mm src/native_hud_metal.mm PROPERTIES COMPILE_OPTIONS "-fno-objc-arc")
	add_dependencies(rt_gs_hw rt_gs_hw_shaders)
	target_compile_definitions(rt_gs_hw PRIVATE "RT_GS_HW_SHADERS=\"${_flat}\"")
	# The stage kernels' text (the stage on the GPU): the translator's GPU helpers (Tier C
	# arithmetic) and the stage vertex program.
	set(_rt_stage_inputs "${CMAKE_CURRENT_SOURCE_DIR}/../../../recomp/include/rc_vu1_gpu.h"
	                     "${CMAKE_CURRENT_SOURCE_DIR}/../../native/src/stage_vertex.inc")
	list(GET _rt_stage_inputs 0 _rt_f)
	file(READ "${_rt_f}" RT_VU1_GPU_H)
	list(GET _rt_stage_inputs 1 _rt_f)
	file(READ "${_rt_f}" RT_STAGE_VERTEX_INC)
	set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${_rt_stage_inputs}
	             "${CMAKE_CURRENT_SOURCE_DIR}/src/stage_kernel_src.h.in")
	configure_file(src/stage_kernel_src.h.in "${CMAKE_CURRENT_BINARY_DIR}/gen/stage_kernel_src.h" @ONLY)
	target_include_directories(rt_gs_hw PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/gen")
	target_compile_options(rt_gs_hw PRIVATE -w -fobjc-arc)
	set_target_properties(rt_gs_hw PROPERTIES OBJCXX_STANDARD 20)
else()
	# The HLSL the D3D11 device compiles at run time is read from EmuFolders::Resources
	# (shaders/dx11/*.fx, shaders/common/*): the pin's bin/resources by default; rt-boot looks
	# next to its executable first (resources/), so an installed copy needs no source tree.
	add_library(rt_gs_hw STATIC src/gs_hw.cpp src/gs_hw_ring.cpp src/gs_hw_d3d11.cpp src/native_draw_none.cpp
		src/native_hud_none.cpp src/asset_map.cpp)
	target_compile_definitions(rt_gs_hw PRIVATE "RT_GS_HW_RESOURCES=\"${_p}/bin/resources\"")
	target_compile_options(rt_gs_hw PRIVATE -w)
endif()
target_include_directories(rt_gs_hw PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
# rt_native/chars_gpu.h (the fighters' batches: header-only use, types and the marker encoding).
target_include_directories(rt_gs_hw PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../../native/include")
target_compile_definitions(rt_gs_hw PUBLIC "RT_GS_HW_BACKEND_${_rt_gs_backend}=1" RT_GS_HW_PIN=1)
set_target_properties(rt_gs_hw PROPERTIES CXX_STANDARD 20)
target_link_libraries(rt_gs_hw PUBLIC rt_gif PRIVATE rt_gs_hw_pin rt_native)

add_executable(rt_gs_hw_tests tests/test_gs_hw.cpp)
set_target_properties(rt_gs_hw_tests PROPERTIES CXX_STANDARD 20)
target_link_libraries(rt_gs_hw_tests PRIVATE rt_gs_hw rt_gif rt_native)
target_include_directories(rt_gs_hw_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../../native/include")
foreach(_t IN ITEMS open_surfaceless sprite_and_image readback_still raw_and_threaded ring_stress upscale_dump_replace rescale external_draw stage_stream stage_gpu hud_sprite asset_replace)
	add_test(NAME rt_gs_hw.${_t} COMMAND rt_gs_hw_tests ${_t})
endforeach()
