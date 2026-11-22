# SPDX-License-Identifier: GPL-3.0-or-later
#
# rt_mc: libmc HLE over a host directory per card (runtime/mc/README.md). Built from
# runtime/CMakeLists.txt (add_subdirectory(mc)), which supplies C++20, the warning set and the
# sanitizers (rt_flags). Tests write only into a fresh mkdtemp folder they remove again.
add_library(rt_mc STATIC src/mc.cpp)
target_include_directories(rt_mc PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_compile_features(rt_mc PUBLIC cxx_std_20)
target_link_libraries(rt_mc PRIVATE rt_flags)

add_executable(rt_mc_tests tests/test_mc.cpp)
target_link_libraries(rt_mc_tests PRIVATE rt_mc rt_os rt_flags rt_test_support)
foreach(_t IN ITEMS getinfo_states file_roundtrip directory_listing delete_and_format
	        path_confinement handle_limit)
	add_test(NAME rt_mc.${_t} COMMAND rt_mc_tests ${_t})
endforeach()
