# SPDX-License-Identifier: GPL-3.0-or-later
#
# The host runtime's game-free libraries and their tests. C++20 inside, a C ABI at each
# library's edge; CMake with clang only; no dependency is fetched.
#
#   cmake -S runtime -B build/runtime -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang \
#         -DCMAKE_CXX_COMPILER=clang++
#   cmake --build build/runtime -j4
#   ctest --test-dir build/runtime --output-on-failure
#
# Build only under the repository's ignored build/ folder (or outside the work tree), like
# recomp/.
cmake_minimum_required(VERSION 3.20)
project(rc_runtime VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

set(_rt_dir "${CMAKE_CURRENT_SOURCE_DIR}")
set(_rt_top "")
while(TRUE)
	if(EXISTS "${_rt_dir}/.git")
		set(_rt_top "${_rt_dir}")
		break()
	endif()
	get_filename_component(_rt_parent "${_rt_dir}" DIRECTORY)
	if(_rt_parent STREQUAL _rt_dir)
		break()
	endif()
	set(_rt_dir "${_rt_parent}")
endwhile()
if(_rt_top)
	file(RELATIVE_PATH _rt_rel "${_rt_top}" "${CMAKE_BINARY_DIR}")
	if(NOT _rt_rel MATCHES "^\\.\\./" AND NOT _rt_rel MATCHES "^(build|test-out)/")
		message(FATAL_ERROR "build runtime under ${_rt_top}/build/ (e.g. -B build/runtime) or outside the work tree, not in ${CMAKE_BINARY_DIR}")
	endif()
endif()

option(RT_WERROR "Treat warnings as errors in our own code" ON)
option(RT_SANITIZE "Build the libraries and tests with AddressSanitizer and UBSan (test builds)" ON)

# Common flags of every runtime target (an interface library the subdirectories link).
add_library(rt_flags INTERFACE)
target_compile_options(rt_flags INTERFACE -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wno-sign-conversion)
if(RT_WERROR)
	target_compile_options(rt_flags INTERFACE -Werror)
endif()
if(WIN32)
	# The C library's portable functions (fopen, sscanf, strncpy) without MSVC's "_s" deprecation
	# warnings.
	target_compile_definitions(rt_flags INTERFACE _CRT_SECURE_NO_WARNINGS _CRT_NONSTDC_NO_WARNINGS)
	# clang for the MSVC target links no compiler runtime: 128-bit division (__udivti3) and
	# friends come from LLVM's own builtins library.
	execute_process(COMMAND "${CMAKE_CXX_COMPILER}" --rtlib=compiler-rt --print-libgcc-file-name
		OUTPUT_VARIABLE _rt_builtins OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
	if(_rt_builtins AND EXISTS "${_rt_builtins}")
		set(RT_CLANG_BUILTINS "${_rt_builtins}" CACHE FILEPATH "clang's compiler-rt builtins library")
		target_link_libraries(rt_flags INTERFACE "${RT_CLANG_BUILTINS}")
	endif()
endif()
# Windows: debug information in every build type (a PDB beside each program, for the crash
# report's stack: rt_os crash.cpp) without changing the code: /OPT:REF and /OPT:ICF as without
# /DEBUG (checked on rt-boot: the same functions at the same addresses).
option(RT_WIN_PDB "Windows: build with debug information and keep a PDB beside each program" ON)
if(WIN32 AND RT_WIN_PDB)
	if(MSVC AND NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
		add_compile_options(/Z7)
	else()
		add_compile_options(-g)
	endif()
	add_link_options(LINKER:/DEBUG LINKER:/OPT:REF LINKER:/OPT:ICF)
endif()
add_library(rt_test_support INTERFACE)
target_include_directories(rt_test_support INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/testing")
if(RT_SANITIZE)
	target_compile_options(rt_flags INTERFACE -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
	target_link_options(rt_flags INTERFACE -fsanitize=address,undefined)
endif()

enable_testing()

# Build provenance (git commit, clean or dirty) for rt-boot and ttt-broker's --version.
include("${CMAKE_CURRENT_SOURCE_DIR}/../recomp/cmake/provenance.cmake")

add_subdirectory(os)
add_subdirectory(mem)
add_subdirectory(dmac)
add_subdirectory(gif)
add_subdirectory(time)
add_subdirectory(vif)
add_subdirectory(kernel)
# The online versus broker and its client (net/README.md).
add_subdirectory(net)

# rt_host and its end-to-end test: our translated code on our
# runtime. It compiles recomp/'s translator sources into the test (no rc-codegen build step and
# no recomp/ configure: the runtime job stays one configure) and needs clang at test time for
# the generated module.
option(RT_HOST "Build rt_host and its end-to-end test (needs recomp/ and clang)" ON)
find_program(RT_MODULE_CC NAMES clang clang-18 clang-19 clang-20 clang-17
	DOC "C compiler for the end-to-end test's generated module (clang)")
if(RT_HOST AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../recomp/src/codegen/driver.cpp" AND RT_MODULE_CC)
	add_subdirectory(host)
elseif(RT_HOST)
	message(STATUS "rt_host skipped: recomp/ sources or clang not found")
endif()
add_subdirectory(cdvd)
add_subdirectory(sif)
add_subdirectory(vu)
add_subdirectory(pad)
add_subdirectory(mc)
add_subdirectory(ipu)
add_subdirectory(limbs/spu2)
add_subdirectory(rspu2)
add_subdirectory(limbs/gs)
# Our own renderer (render/README.md).
add_subdirectory(render)
# rt_gs_hw (limbs/gs-pin/README.md): a development-only option that compiles the reference
# emulator's (ARMSX2's) GS core from a separate checkout, which is not part of this source tree
# and never part of a release; off by default. Metal on darwin-aarch64, D3D11 on windows-x86_64.
option(RT_GS_PIN_METAL "Build rt_gs_hw (ARMSX2's GSRendererHW + GSDeviceMTL, development only) and rt-boot --gs metal" OFF)
option(RT_GS_PIN_D3D11 "Build rt_gs_hw (ARMSX2's GSRendererHW + GSDevice11, development only) and rt-boot --gs d3d11" OFF)
add_subdirectory(limbs/gs-pin)
add_subdirectory(iop)
# TTT's characters drawn natively (native/README.md).
add_subdirectory(native)
# rt_render's skinned draw checked against rt_native's C++ form of the skinning stage.
if(TARGET rt_render_tests AND TARGET rt_native)
	target_link_libraries(rt_render_tests PRIVATE rt_native)
	target_compile_definitions(rt_render_tests PRIVATE RT_RENDER_TEST_NATIVE=1)
	add_test(NAME rt_render.metal_skinned_matches_packets COMMAND rt_render_tests metal_skinned_matches_packets)
endif()
if(TARGET rt_host AND TARGET rt_gs)
	add_subdirectory(host/tools)
endif()
