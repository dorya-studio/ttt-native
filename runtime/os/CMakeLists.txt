# SPDX-License-Identifier: GPL-3.0-or-later
#
# rt_os: the operating-system services that differ between POSIX and Windows (module loading,
# process id, thread CPU time, the state-dump request, the write tracking); include/rt_os/os.h,
# include/rt_os/write_track.h.
add_library(rt_os STATIC src/os.cpp src/crash.cpp src/write_track.cpp)
target_include_directories(rt_os PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_compile_features(rt_os PUBLIC cxx_std_20)
target_link_libraries(rt_os PUBLIC ${CMAKE_DL_LIBS} PRIVATE rt_flags)
if(WIN32)
	# crash.cpp: StackWalk64, SymFromAddr, MiniDumpWriteDump.
	target_link_libraries(rt_os PRIVATE dbghelp)
endif()

add_executable(rt_os_tests tests/test_write_track.cpp)
find_package(Threads REQUIRED)
target_link_libraries(rt_os_tests PRIVATE rt_os rt_flags rt_test_support Threads::Threads)
foreach(_t IN ITEMS reports_written_pages other_threads_seen disarmed_records_nothing two_at_once)
	add_test(NAME rt_os.${_t} COMMAND rt_os_tests ${_t})
endforeach()
