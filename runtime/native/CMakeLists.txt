# SPDX-License-Identifier: GPL-3.0-or-later
#
# rt_native: TTT's characters drawn natively (README.md). Built from runtime/CMakeLists.txt.
#   rt_native        the portable CPU half (model walk, the skinning programs, GS draw lists, the stage program)
#   rt_native_metal  the Metal renderer (Apple only)
#   rt-n12a-chars    the offline tool on an rt-boot --n12a-capture (needs rt_gs for the replays)
add_library(rt_native STATIC src/chars.cpp src/chars_gpu.cpp src/stage_gpu.cpp src/stage_vertex_cpu.c src/skin_programs.cpp)
target_include_directories(rt_native PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
# stage_vertex_cpu.c: the stage vertex program on the CPU (the EFU model of the translator's headers).
get_filename_component(_rt_native_recomp_inc "${CMAKE_CURRENT_SOURCE_DIR}/../../recomp/include" ABSOLUTE)
target_include_directories(rt_native SYSTEM PRIVATE "${_rt_native_recomp_inc}")
set_source_files_properties(src/skin_programs.cpp PROPERTIES COMPILE_OPTIONS "-ffp-contract=off")
# (stage_vertex.inc's functions all take the context parameters, used or not)
set_source_files_properties(src/stage_vertex_cpu.c PROPERTIES COMPILE_OPTIONS "-ffp-contract=off;-Wno-unused-parameter")
target_compile_features(rt_native PUBLIC cxx_std_20)
target_link_libraries(rt_native PRIVATE rt_flags)
target_compile_options(rt_native PRIVATE -Wshorten-64-to-32)

add_executable(rt_native_tests tests/test_chars.cpp tests/test_stage.cpp tests/test_vectors.cpp)
target_link_libraries(rt_native_tests PRIVATE rt_native rt_flags rt_test_support)
# The clean-room specification's vectors (tests/vectors/convert.py; synthetic values).
target_compile_definitions(rt_native_tests PRIVATE "RT_NATIVE_VECTORS_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}/tests/vectors\"")
set_source_files_properties(tests/test_vectors.cpp PROPERTIES COMPILE_OPTIONS "-ffp-contract=off")
foreach(_t IN ITEMS skin_diffuse_one_bone skin_two_bones_sum skin_envmap_coordinates skin_specular_power
	        walk_strip_packet gpu_list_matches_walk decode_packed_tags collector_strip_triangles collector_adc_skips
	        stage_static_form stage_cpu_form)
	add_test(NAME rt_native.${_t} COMMAND rt_native_tests ${_t})
endforeach()
# The clean-room vectors are not in the public snapshot (scripts/release/public-snapshot.txt):
# without them these two tests are left out.
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/vectors/stage.txt" AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/vectors/chars.txt")
	foreach(_t IN ITEMS stage_vectors skin_vectors)
		add_test(NAME rt_native.${_t} COMMAND rt_native_tests ${_t})
	endforeach()
endif()

if(APPLE)
	enable_language(OBJCXX)
	add_library(rt_native_metal STATIC src/chars_metal.mm)
	target_link_libraries(rt_native_metal PUBLIC rt_native "-framework Metal" "-framework Foundation" PRIVATE rt_flags)
	set_target_properties(rt_native_metal PROPERTIES OBJCXX_STANDARD 20)
	target_compile_options(rt_native_metal PRIVATE $<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>)
endif()

if(TARGET rt_gs)
	add_executable(rt-n12a-chars tools/rt_n12a_chars.cpp)
	target_link_libraries(rt-n12a-chars PRIVATE rt_native rt_gs rt_gif rt_flags)
	target_compile_options(rt-n12a-chars PRIVATE -Wshorten-64-to-32)
	if(APPLE)
		target_link_libraries(rt-n12a-chars PRIVATE rt_native_metal)
		target_compile_definitions(rt-n12a-chars PRIVATE RT_NATIVE_METAL=1)
	endif()
endif()
