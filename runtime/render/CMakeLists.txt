# SPDX-License-Identifier: GPL-3.0-or-later
#
# rt_render: our own renderer for TTT's GS stream (README.md). Built from runtime/CMakeLists.txt
# after limbs/gs (it needs rt_gs_mem, the shadow memory; no third-party source).
#   rt_render          the CPU half (front end, shadow memory, targets, texture cache, refusals,
#                      the movie fields of R3)
#                      and the backends: null always, Metal with RT_RENDER_METAL (Apple), D3D11 with
#                      RT_RENDER_D3D11 (Windows; R7)
#   rt_render_tests    ctest on synthetic streams (Metal cases skip without a device)
#   rt-render-replay   the offline check on an rt-boot --gs soft --n12a-capture capture
if(NOT TARGET rt_gs_mem)
	message(STATUS "rt_render skipped: no rt_gs_mem")
	return()
endif()

set(_rt_render_metal_default OFF)
if(APPLE)
	set(_rt_render_metal_default ON)
endif()
option(RT_RENDER_METAL "Build rt_render's Metal backend (Apple only)" ${_rt_render_metal_default})
set(_rt_render_d3d11_default OFF)
if(WIN32)
	set(_rt_render_d3d11_default ON)
endif()
option(RT_RENDER_D3D11 "Build rt_render's D3D11 backend (Windows only; R7)" ${_rt_render_d3d11_default})

add_library(rt_render STATIC src/core.cpp src/frontend.cpp src/movie.cpp src/backend_null.cpp src/backend_queue.cpp src/asset_pack.cpp)
target_include_directories(rt_render PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include" PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_features(rt_render PUBLIC cxx_std_20)
target_link_libraries(rt_render PUBLIC rt_gif rt_gs_mem PRIVATE rt_flags)
# The replacement pack (R2, src/asset_pack.cpp) is read with zstd when the system has it.
find_path(_rt_render_zstd_inc zstd.h HINTS /opt/homebrew/include)
find_library(_rt_render_zstd_lib zstd HINTS /opt/homebrew/lib)
if(_rt_render_zstd_inc AND _rt_render_zstd_lib)
	target_include_directories(rt_render PRIVATE "${_rt_render_zstd_inc}")
	target_link_libraries(rt_render PUBLIC "${_rt_render_zstd_lib}")
	target_compile_definitions(rt_render PRIVATE RT_RENDER_ZSTD=1)
else()
	message(STATUS "rt_render: no zstd, replacement packs off")
endif()
find_package(Threads REQUIRED)
target_link_libraries(rt_render PUBLIC Threads::Threads)
if(APPLE AND RT_RENDER_METAL)
	enable_language(OBJCXX)
	target_sources(rt_render PRIVATE src/backend_metal.mm)
	set_source_files_properties(src/backend_metal.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
	# rt_native/skin_msl.h: the fighters' skinning as shader text (header only)
	target_include_directories(rt_render PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../native/include")
	set_target_properties(rt_render PROPERTIES OBJCXX_STANDARD 20)
	target_compile_definitions(rt_render PUBLIC RT_RENDER_METAL=1)
	target_link_libraries(rt_render PUBLIC "-framework Metal" "-framework QuartzCore" "-framework Foundation" "-framework ImageIO" "-framework CoreGraphics")
	message(STATUS "rt_render: Metal backend")
endif()
if(WIN32 AND RT_RENDER_D3D11)
	# The HLSL is compiled at run time by d3dcompiler_47.dll (part of Windows 10 and 11); images
	# are decoded with WIC (windowscodecs, ole32).
	target_sources(rt_render PRIVATE src/backend_d3d11.cpp)
	# (COM's IID_PPV_ARGS is __uuidof, a Microsoft extension)
	set_source_files_properties(src/backend_d3d11.cpp PROPERTIES COMPILE_OPTIONS "-Wno-language-extension-token")
	target_compile_definitions(rt_render PUBLIC RT_RENDER_D3D11=1)
	target_link_libraries(rt_render PUBLIC d3d11 dxgi d3dcompiler windowscodecs ole32)
	message(STATUS "rt_render: D3D11 backend")
endif()

add_executable(rt_render_tests tests/test_render.cpp)
target_link_libraries(rt_render_tests PRIVATE rt_render rt_gs rt_gif rt_flags rt_test_support)
# The pack's prefetch (src/asset_pack.h) on a pack the test writes with zstd.
if(_rt_render_zstd_inc AND _rt_render_zstd_lib)
	target_include_directories(rt_render_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src" "${_rt_render_zstd_inc}")
	target_compile_definitions(rt_render_tests PRIVATE RT_RENDER_TEST_ZSTD=1)
endif()
foreach(_t IN ITEMS auto_scale_whole display_merge_empty_circuit frontend_matches_rt_gif frontend_split_spans null_counts_and_drops_copy refusals_by_scene
	        targets_and_feedback texture_cache_stamps markers_and_sprites texture_tiles metal_matches_softgs
	        metal_scaled_frame metal_queued_matches_direct metal_scaled_edges metal_feedback_region
	        asset_pack_prefetch_2d)
	add_test(NAME rt_render.${_t} COMMAND rt_render_tests ${_t})
endforeach()

if(TARGET rt_gs)
	add_executable(rt-render-replay tools/rt_render_replay.cpp)
	target_link_libraries(rt-render-replay PRIVATE rt_render rt_gs rt_gif rt_flags)
endif()
