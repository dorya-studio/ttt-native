# SPDX-License-Identifier: GPL-3.0-or-later
#
# rt_time: the EE timing model.
# Normally built from runtime/CMakeLists.txt (add_subdirectory(time)), which supplies C++20, the
# warning set with -Werror and ASan/UBSan through rt_flags.
# It also configures stand-alone for quick local work, with the same warnings and no sanitizers:
#   cmake -S runtime/time -B build/rt-time -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=clang++
cmake_minimum_required(VERSION 3.20)
if(NOT TARGET rt_flags)
	project(rt_time VERSION 0.1.0 LANGUAGES CXX)
	set(CMAKE_CXX_STANDARD 20)
	set(CMAKE_CXX_STANDARD_REQUIRED ON)
	set(CMAKE_CXX_EXTENSIONS OFF)
	add_library(rt_flags INTERFACE)
	target_compile_options(rt_flags INTERFACE -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wno-sign-conversion -Werror)
	enable_testing()
endif()

add_library(rt_time STATIC src/time.cpp)
target_include_directories(rt_time PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_compile_features(rt_time PUBLIC cxx_std_20)
target_link_libraries(rt_time PRIVATE rt_flags)

add_executable(rt_time_tests tests/test_time.cpp)
target_link_libraries(rt_time_tests PRIVATE rt_time rt_flags)
foreach(_t IN ITEMS timing_table vblank_cadence field_alternation hblank timer_overflow
	        timer_compare_table timer_comp_behind_count timer_hblank_clock timer_gates
	        timer_registers budget_and_deadline event_queue review_zret_comp_zero
	        deadline_skips_hblank)
	add_test(NAME rt_time.${_t} COMMAND rt_time_tests ${_t})
endforeach()
