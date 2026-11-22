# SPDX-License-Identifier: GPL-3.0-or-later
#
# rt_vif: the VIF0/VIF1 command interpreter. Built from
# runtime/CMakeLists.txt (add_subdirectory(vif)), which supplies C++20, the warning set with
# -Werror and ASan/UBSan through rt_flags. It needs rt_mem,
# rt_dmac and rt_gif, so it does not configure stand-alone.
add_library(rt_vif STATIC src/vif.cpp src/glue.cpp)
target_include_directories(rt_vif PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_compile_features(rt_vif PUBLIC cxx_std_20)
target_link_libraries(rt_vif PUBLIC rt_gif rt_dmac rt_mem PRIVATE rt_flags)

add_executable(rt_vif_tests tests/test_vif.cpp)
target_link_libraries(rt_vif_tests PRIVATE rt_vif rt_gif rt_dmac rt_mem rt_flags rt_test_support)
foreach(_t IN ITEMS unpack_formats unpack_golden unpack_cl_wl unpack_modes_masks double_buffer_tops
	        mpg_then_mscal flush_stalls_busy_vu gif_waits direct_fake_gif direct_rt_gif mskpath3
	        split_across_transfers tte_tags irq_stall_resume registers fbrst unknown_codes
	        dmac_chain mmio_and_fifo regs_copy)
	add_test(NAME rt_vif.${_t} COMMAND rt_vif_tests ${_t})
endforeach()
