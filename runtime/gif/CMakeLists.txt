# SPDX-License-Identifier: GPL-3.0-or-later
#
# rt_gif: the GIF unit and the GS privileged registers.
# Normally built from runtime/CMakeLists.txt (add_subdirectory(gif)), which supplies C++20, the
# warning set with -Werror and ASan/UBSan through rt_flags.
# It also configures stand-alone for quick local work, with the same warnings and no sanitizers:
#   cmake -S runtime/gif -B build/rt-gif -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=clang++
cmake_minimum_required(VERSION 3.20)
if(NOT TARGET rt_flags)
	project(rt_gif VERSION 0.1.0 LANGUAGES CXX)
	set(CMAKE_CXX_STANDARD 20)
	set(CMAKE_CXX_STANDARD_REQUIRED ON)
	set(CMAKE_CXX_EXTENSIONS OFF)
	add_library(rt_flags INTERFACE)
	target_compile_options(rt_flags INTERFACE -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wno-sign-conversion -Werror)
	enable_testing()
endif()

add_library(rt_gif STATIC src/gif.cpp)
target_include_directories(rt_gif PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_compile_features(rt_gif PUBLIC cxx_std_20)
target_link_libraries(rt_gif PRIVATE rt_flags)

add_executable(rt_gif_tests tests/test_gif.cpp)
target_link_libraries(rt_gif_tests PRIVATE rt_gif rt_flags)
foreach(_t IN ITEMS tag_parse packed_expansion_table packed_stream reglist image_and_disabled
	        nloop_zero eop_across_pushes priority path3_masking intermittent_mode gif_registers
	        csr_clear_semantics display_registers signal_finish_label clut_side_effects review_probes
	        raw_passthrough)
	add_test(NAME rt_gif.${_t} COMMAND rt_gif_tests ${_t})
endforeach()
