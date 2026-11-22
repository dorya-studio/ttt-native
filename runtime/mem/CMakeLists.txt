# SPDX-License-Identifier: GPL-3.0-or-later
# rt_mem: the EE physical memory map.
add_library(rt_mem STATIC src/rt_mem.cpp)
target_include_directories(rt_mem PUBLIC include)
target_link_libraries(rt_mem PRIVATE rt_flags)

add_executable(rt_mem_tests tests/test_mem.cpp)
target_link_libraries(rt_mem_tests PRIVATE rt_mem rt_flags rt_test_support)
add_test(NAME rt_mem COMMAND rt_mem_tests)
