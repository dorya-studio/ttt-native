# SPDX-License-Identifier: GPL-3.0-or-later
#
# rt_host: the first host integration (runtime/host/README.md). Built from
# runtime/CMakeLists.txt (add_subdirectory(host), option RT_HOST), which supplies C++20, the
# warning set with -Werror and ASan/UBSan through rt_flags.
#
# The end-to-end test needs the translator: it compiles recomp/'s analyzer and C emitter (the
# sources of rc-codegen's rc_core) and recomp/tests' assembler into a private static library,
# translates a program it assembles in process, compiles the generated C with clang and the
# flags of recomp/module_flags.txt (as recomp/tests' pipeline does), and loads the module into
# rt_host. Generated C and modules are marker-carrying test outputs under this build folder's
# test-work/; they never leave the machine or the CI job.
set(_rt_recomp "${CMAKE_CURRENT_SOURCE_DIR}/../../recomp")

add_library(rt_host STATIC src/host.cpp src/snap_file.cpp src/page_ring.cpp)
target_include_directories(rt_host PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_compile_features(rt_host PUBLIC cxx_std_20)
target_link_libraries(rt_host PUBLIC rt_iop_hle rt_ipu rt_kernel rt_vu rt_vif rt_gif rt_dmac rt_mem rt_time rt_os PRIVATE rt_flags)

# recomp's translator core, C++17 as in recomp/CMakeLists.txt, with recomp's own warning set
# (not rt_flags' -Wconversion), and the same sanitizers as the rest of the test binary.
add_library(rt_host_rc STATIC
	${_rt_recomp}/src/analyze/elf.cpp
	${_rt_recomp}/src/analyze/program.cpp
	${_rt_recomp}/src/analyze/r5900.cpp
	${_rt_recomp}/src/analyze/sha256.cpp
	${_rt_recomp}/src/codegen/driver.cpp
	${_rt_recomp}/src/codegen/emit_c.cpp
	${_rt_recomp}/src/codegen/output.cpp
	${_rt_recomp}/tests/support/mips_asm.cpp
)
target_include_directories(rt_host_rc PUBLIC "${_rt_recomp}/include" "${_rt_recomp}/src" "${_rt_recomp}/tests")
set_target_properties(rt_host_rc PROPERTIES CXX_STANDARD 17)
target_compile_options(rt_host_rc PRIVATE -Wall -Wextra)
if(RT_WERROR)
	target_compile_options(rt_host_rc PRIVATE -Werror)
endif()
if(RT_SANITIZE)
	target_compile_options(rt_host_rc PRIVATE -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
endif()

# The module flags: recomp/module_flags.txt's "module", "test-warnings", "test-shared" and the
# host's link line (the only copy, TRANSLATOR.md 4.7; read here as recomp/CMakeLists.txt reads it).
set(_rt_mf_file "${_rt_recomp}/module_flags.txt")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_rt_mf_file}")
file(STRINGS "${_rt_mf_file}" _rt_mf_lines REGEX "^[a-z0-9_-]+:")
foreach(_rt_mf_line IN LISTS _rt_mf_lines)
	if(_rt_mf_line MATCHES "^([a-z0-9_-]+):[ \t]*(.*)$")
		string(TOUPPER "${CMAKE_MATCH_1}" _rt_k)
		string(REPLACE "-" "_" _rt_k "${_rt_k}")
		string(STRIP "${CMAKE_MATCH_2}" _rt_mf_${_rt_k})
	endif()
endforeach()
foreach(_rt_k MODULE TEST_WARNINGS TEST_SHARED TEST_LINK_LINUX TEST_LINK_DARWIN TEST_LINK_WINDOWS)
	if(NOT _rt_mf_${_rt_k})
		message(FATAL_ERROR "${_rt_mf_file} has no line for ${_rt_k}")
	endif()
endforeach()
if(APPLE)
	set(_rt_mf_link "${_rt_mf_TEST_LINK_DARWIN}")
elseif(WIN32)
	set(_rt_mf_link "${_rt_mf_TEST_LINK_WINDOWS}")
	string(REGEX REPLACE "(^| )-fPIC( |$)" "\\1" _rt_mf_TEST_SHARED "${_rt_mf_TEST_SHARED}")
else()
	set(_rt_mf_link "${_rt_mf_TEST_LINK_LINUX}")
endif()

add_executable(rt_host_tests tests/test_host.cpp)
target_link_libraries(rt_host_tests PRIVATE rt_host rt_host_rc rt_os rt_flags rt_test_support)
target_compile_definitions(rt_host_tests PRIVATE
	RT_HOST_MODULE_CC="${RT_MODULE_CC}"
	RT_HOST_MODULE_FLAGS="${_rt_mf_MODULE} ${_rt_mf_TEST_WARNINGS} ${_rt_mf_TEST_SHARED} ${_rt_mf_link}"
	RT_HOST_RECOMP_INCLUDE="${_rt_recomp}/include"
	RT_HOST_TEST_WORK="${CMAKE_CURRENT_BINARY_DIR}/test-work"
	RT_HOST_SIM_GOLDEN="${CMAKE_CURRENT_SOURCE_DIR}/tests/sim_golden.txt"
)
foreach(_t IN ITEMS threads_vblank_gif_dma vif_mpg_mscal_xgkick vif_vu_sliced iop_hle_wired elf_bss_argv miss_learned sif_syscalls_fbrst vu0_vcallms vcallms_vu0_in_place vcallms_vu0_aot vcallms_vu0_direct code_page_data_store smc_store load_exec function_override snapshot_ring sim_golden)
	add_test(NAME rt_host.${_t} COMMAND rt_host_tests ${_t})
	set_tests_properties(rt_host.${_t} PROPERTIES TIMEOUT 300)
endforeach()

# O5b: the incremental snapshot ring on its own (no module).
find_package(Threads REQUIRED)
add_executable(rt_page_ring_tests tests/test_page_ring.cpp)
target_link_libraries(rt_page_ring_tests PRIVATE rt_host rt_os rt_flags rt_test_support Threads::Threads)
foreach(_t IN ITEMS page_ring_round_trip page_ring_two_slots page_ring_threads)
	add_test(NAME rt_host.${_t} COMMAND rt_page_ring_tests ${_t})
endforeach()
