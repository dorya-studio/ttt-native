# SPDX-License-Identifier: GPL-3.0-or-later
#
# rt_rspu2: the RSPU2DRV RPC server as host HLE (runtime/rspu2/README.md). Built from
# runtime/CMakeLists.txt (add_subdirectory(rspu2)), which supplies C++20, the warning set with
# -Werror and ASan/UBSan through rt_flags. Links rt_cdvd and rt_sif.
add_library(rt_rspu2 STATIC src/rspu2.cpp)
target_include_directories(rt_rspu2 PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_compile_features(rt_rspu2 PUBLIC cxx_std_20)
target_link_libraries(rt_rspu2 PUBLIC rt_cdvd rt_sif rt_spu2 PRIVATE rt_flags)

add_executable(rt_rspu2_tests tests/test_rspu2.cpp)
target_link_libraries(rt_rspu2_tests PRIVATE rt_rspu2 rt_flags rt_test_support)
foreach(_t IN ITEMS init_magic_and_lookup ee_read_in_chunks status_poll_drives_reads spu_read_rounds_to_64
	        abort_after_current_chunk read_past_image_retries_then_ends sound_commands_accepted
	        bytecode_and_stream stream_feeds_ring unknown_returns_old_result sif_end_to_end sound_drives_limb
	        bgm_resident_type2 bgm_ee_type3 movie_audio_bounded bgm_ready_status)
	add_test(NAME rt_rspu2.${_t} COMMAND rt_rspu2_tests ${_t})
endforeach()
