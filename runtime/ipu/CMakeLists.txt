# SPDX-License-Identifier: GPL-3.0-or-later
#
# rt_ipu: the IPU as a temporary device (runtime/ipu/README.md). Built from
# runtime/CMakeLists.txt (add_subdirectory(ipu)), which supplies C++20, the warning set with
# -Werror and ASan/UBSan through rt_flags. It needs rt_mem and rt_dmac.
add_library(rt_ipu STATIC src/ipu.cpp)
target_include_directories(rt_ipu PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_compile_features(rt_ipu PUBLIC cxx_std_20)
target_link_libraries(rt_ipu PUBLIC rt_dmac rt_mem PRIVATE rt_flags)

add_executable(rt_ipu_tests tests/test_ipu.cpp)
target_include_directories(rt_ipu_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(rt_ipu_tests PRIVATE rt_ipu rt_dmac rt_mem rt_flags rt_test_support)
foreach(_t IN ITEMS registers bclr_bp fdec vdec_mbai vdec_mbtype setiq_cmd_peek top_latched_cmd_stale bdec_dc_only
	        bdec_ac_vs_reference idct_ieee1180 bdec_starve_resume bdec_non_intra_residual idec_two_mbs_rgb32 idec_rgb16_dither csc_known
	        csc_starve_offsets slice_end_zero_run setth_alpha pack_rgb16 setvq_pack_indx4 dmac_channels mmio_fifo)
	add_test(NAME rt_ipu.${_t} COMMAND rt_ipu_tests ${_t})
endforeach()
