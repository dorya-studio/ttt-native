# SPDX-License-Identifier: GPL-3.0-or-later
#
# rt_gs: SoftGs and the shared GS local memory (README.md). Built from runtime/CMakeLists.txt
# (add_subdirectory(limbs/gs)), which supplies C++20, the warning set and the sanitizers
# (rt_flags), and links rt_gif.
#
# The swizzle is ours (src/swizzle.cpp), so nothing here needs a third-party source. With the GS
# sources of an external ARMSX2 checkout ("the pin", not part of this repository and never shipped)
# under RT_GS_PIN_DIR, the test swizzle_tables_match_pin also compares our tables with that
# checkout's own addresses.
set(RT_GS_PIN_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../../build/engine-src" CACHE PATH
	"An external ARMSX2 checkout (not part of this repository): pcsx2/GS sources for the comparison test and the reference builds")
get_filename_component(_rt_gs_pin "${RT_GS_PIN_DIR}" ABSOLUTE)
set(_rt_gs_have_pin OFF)
if(EXISTS "${_rt_gs_pin}/pcsx2/GS/GSTables.cpp" AND EXISTS "${_rt_gs_pin}/pcsx2/GS/GSLocalMemory.h")
	set(_rt_gs_have_pin ON)
	# The pin's code with the pin's include layout (test only). It is not ours, so it does not get
	# our warning set or -Werror; it gets the sanitizers when the rest of the build does.
	add_library(rt_gs_pin STATIC
		"${_rt_gs_pin}/pcsx2/GS/GSTables.cpp"
		src/pin_swizzle.cpp)
	target_include_directories(rt_gs_pin PRIVATE "${_rt_gs_pin}/pcsx2" "${_rt_gs_pin}")
	target_compile_features(rt_gs_pin PUBLIC cxx_std_20)
	target_compile_options(rt_gs_pin PRIVATE -w)
	if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64|amd64")
		target_compile_options(rt_gs_pin PRIVATE -msse4.1)  # the pin's floor on x86-64 (common/VectorIntrin.h)
	endif()
	if(RT_SANITIZE)
		target_compile_options(rt_gs_pin PRIVATE -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
	endif()
else()
	message(STATUS "rt_gs: no pin GS sources under RT_GS_PIN_DIR=${_rt_gs_pin} (swizzle_tables_match_pin skipped)")
endif()

# rt_gs_mem: the local memory, transfers, CLUT loads and texel decoding shared by SoftGs and the
# renderer (runtime/render, rt_render's shadow memory).
add_library(rt_gs_mem STATIC src/local_memory.cpp src/swizzle.cpp)
target_include_directories(rt_gs_mem PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_compile_features(rt_gs_mem PUBLIC cxx_std_20)
target_link_libraries(rt_gs_mem PUBLIC rt_gif PRIVATE rt_flags)

add_library(rt_gs STATIC src/gs.cpp)
target_include_directories(rt_gs PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_compile_features(rt_gs PUBLIC cxx_std_20)
target_link_libraries(rt_gs PUBLIC rt_gif rt_gs_mem PRIVATE rt_flags)

add_executable(rt_gs_tests tests/test_gs.cpp)
target_include_directories(rt_gs_tests PRIVATE src)  # swizzle.h, pin_swizzle.h
target_link_libraries(rt_gs_tests PRIVATE rt_gs rt_gif rt_flags rt_test_support)
if(_rt_gs_have_pin)
	target_link_libraries(rt_gs_tests PRIVATE rt_gs_pin)
	target_compile_definitions(rt_gs_tests PRIVATE RT_GS_TEST_PIN=1)
endif()
foreach(_t IN ITEMS load_vram high_bit_index_formats swizzle_layout clear_and_sprites triangle_fill image_upload_ct32
	        image_upload_small_modes frame_ct16 frame_mask_and_scissor scene_golden
	        texture_ct32_tfx texture_clut pipeline_tests texture_bilinear crtc_merge_field
	        multipass_z_equal swizzle_tables_match_pin swizzle_known_addresses triangle_span_matches_edges image_ct32_fast_path image_small_fast_path threads_identical)
	add_test(NAME rt_gs.${_t} COMMAND rt_gs_tests ${_t})
endforeach()
