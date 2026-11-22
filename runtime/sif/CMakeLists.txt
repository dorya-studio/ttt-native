# SPDX-License-Identifier: GPL-3.0-or-later
#
# rt_sif: the EE<->IOP SIF transport skeleton (runtime/sif/README.md). Built from
# runtime/CMakeLists.txt (add_subdirectory(sif)), which supplies C++20, the warning set with
# -Werror and ASan/UBSan through rt_flags. Links rt_mem and rt_dmac.
add_library(rt_sif STATIC src/sif.cpp)
target_include_directories(rt_sif PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_compile_features(rt_sif PUBLIC cxx_std_20)
target_link_libraries(rt_sif PUBLIC rt_mem rt_dmac PRIVATE rt_flags)

add_executable(rt_sif_tests tests/test_sif.cpp)
target_link_libraries(rt_sif_tests PRIVATE rt_sif rt_flags rt_test_support)
foreach(_t IN ITEMS registers init_waits_for_iop sreg_get_set user_cmd_handlers_both_ways bind_and_call
	        bind_retries_until_registered nowait_calls_and_end_functions blocking_without_iop_fails
	        reset_command)
	add_test(NAME rt_sif.${_t} COMMAND rt_sif_tests ${_t})
endforeach()
