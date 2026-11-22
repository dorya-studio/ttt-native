# SPDX-License-Identifier: GPL-3.0-or-later
#
# rt_kernel: the EE kernel HLE subset. Built from
# runtime/CMakeLists.txt (add_subdirectory(kernel)), which supplies C++20, the warning set with
# -Werror and ASan/UBSan through rt_flags. It uses rc_abi.h from recomp/include (the contract
# with generated code) and links rt_mem, rt_dmac, rt_gif and rt_time.
add_library(rt_kernel STATIC src/kernel.cpp)
target_include_directories(rt_kernel PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include"
	"${CMAKE_CURRENT_SOURCE_DIR}/../../recomp/include")
target_compile_features(rt_kernel PUBLIC cxx_std_20)
target_link_libraries(rt_kernel PUBLIC rt_mem rt_dmac rt_gif rt_time PRIVATE rt_flags)

add_executable(rt_kernel_tests tests/test_kernel.cpp)
target_link_libraries(rt_kernel_tests PRIVATE rt_kernel rt_flags rt_test_support)
foreach(_t IN ITEMS priority_scheduling round_robin_rotation semaphores sema_signal_from_interrupt
	        sleep_wakeup_counts suspend_resume alarms intc_handler_order dmac_handler_order
	        dmac_kick_chain vsync_field_alternation thread_lifecycle_context preempt_waits_for_entry
	        misc_syscalls)
	add_test(NAME rt_kernel.${_t} COMMAND rt_kernel_tests ${_t})
endforeach()
