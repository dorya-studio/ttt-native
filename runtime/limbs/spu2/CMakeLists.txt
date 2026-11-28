# SPDX-License-Identifier: GPL-3.0-or-later
#
# rt_spu2: the SPU2 limb (README.md). Built from runtime/CMakeLists.txt (add_subdirectory(limbs/spu2)),
# which supplies C++20, the warning set with -Werror and the sanitizers (rt_flags). Our own code,
# written from public SPU hardware descriptions (src/spu2.cpp); no emulator source is involved.
add_library(rt_spu2 STATIC src/spu2.cpp)
target_include_directories(rt_spu2 PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_compile_features(rt_spu2 PUBLIC cxx_std_20)
target_link_libraries(rt_spu2 PRIVATE rt_flags)

add_executable(rt_spu2_tests tests/test_spu2.cpp)
target_link_libraries(rt_spu2_tests PRIVATE rt_spu2 rt_flags rt_test_support)
foreach(_t IN ITEMS adpcm_decode adsr_attack_release voice_plays_and_loops voice_end_stops voice_attr_parse
	        stream_interleave_and_rate render_split_sums)
	add_test(NAME rt_spu2.${_t} COMMAND rt_spu2_tests ${_t})
endforeach()
