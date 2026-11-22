# SPDX-License-Identifier: GPL-3.0-or-later
#
# rt_iop_hle: a fake, booted IOP's RPC servers behind rt_sif (runtime/iop/README.md). Built from
# runtime/CMakeLists.txt (add_subdirectory(iop)), which supplies C++20, the warning set with
# -Werror and ASan/UBSan through rt_flags.
add_library(rt_iop_hle STATIC src/iop_hle.cpp)
target_include_directories(rt_iop_hle PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_compile_features(rt_iop_hle PUBLIC cxx_std_20)
target_link_libraries(rt_iop_hle PUBLIC rt_sif rt_cdvd rt_pad rt_mc rt_mem PRIVATE rt_flags)

add_executable(rt_iop_hle_tests tests/test_iop_hle.cpp)
target_link_libraries(rt_iop_hle_tests PRIVATE rt_iop_hle rt_os rt_flags rt_test_support)
foreach(_t IN ITEMS module_base bind_every_server cdvd_read_file loadfile_names pad_open_dma
	        mc_list_directory reboot_and_sync mtap_servers mc_sce_init_getinfo
	        mc_sce_save_sequence)
	add_test(NAME rt_iop_hle.${_t} COMMAND rt_iop_hle_tests ${_t})
endforeach()
