# SPDX-License-Identifier: GPL-3.0-or-later
#
# The translator (rc-codegen), its helpers and its game-free tests.
#
#   cmake -S recomp -B build/recomp -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang \
#         -DCMAKE_CXX_COMPILER=clang++
#   cmake --build build/recomp -j4
#   ctest --test-dir build/recomp --output-on-failure
# (-G Ninja works as well). The optional RC_ARMSX2_DIR (an ARMSX2 checkout that still has its
# tests/, not part of this source tree) adds the cross-checks against that emulator's tables;
# without it those tests are left out or report "skipped".
#
# Build only under the repository's ignored build/ folder (or outside the work tree): the tests
# write generated C and modules there, which the data guard flags anywhere else.
cmake_minimum_required(VERSION 3.20)
project(ps2rc VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

# The tests write generated C, modules and test ELFs into the build folder. Inside the git work
# tree, only its ignored build/ and test-out/ may hold them.
set(_rc_dir "${CMAKE_CURRENT_SOURCE_DIR}")
set(_rc_top "")
while(TRUE)
	if(EXISTS "${_rc_dir}/.git")
		set(_rc_top "${_rc_dir}")
		break()
	endif()
	get_filename_component(_rc_parent "${_rc_dir}" DIRECTORY)
	if(_rc_parent STREQUAL _rc_dir)
		break()
	endif()
	set(_rc_dir "${_rc_parent}")
endwhile()
if(_rc_top)
	file(RELATIVE_PATH _rc_rel "${_rc_top}" "${CMAKE_BINARY_DIR}")
	if(NOT _rc_rel MATCHES "^\\.\\./" AND NOT _rc_rel MATCHES "^(build|test-out)/")
		message(FATAL_ERROR "build recomp under ${_rc_top}/build/ (e.g. -B build/recomp) or outside the work tree, not in ${CMAKE_BINARY_DIR}")
	endif()
endif()

option(RC_WERROR "Treat warnings as errors in our own code" ON)
set(RC_ARMSX2_DIR "" CACHE PATH
	"ARMSX2 checkout that still has tests/ (enables the table and encoder cross-checks)")
set(RC_FIXTURES_DIR "" CACHE PATH
	"Folder of the F0 fixture programs, built separately (enables the F0 fixture runs)")
# A folder that is given must hold what its test group reads; otherwise that group would only
# report "skipped" and a CI job would pass without checking anything.
if(RC_ARMSX2_DIR)
	foreach(_rc_f pcsx2/R5900OpcodeTables.cpp tests/ctest/core/recompilers/harness/MipsEncode.h)
		if(NOT EXISTS "${RC_ARMSX2_DIR}/${_rc_f}")
			message(FATAL_ERROR "RC_ARMSX2_DIR=${RC_ARMSX2_DIR} has no ${_rc_f}")
		endif()
	endforeach()
endif()
if(RC_FIXTURES_DIR)
	foreach(_rc_f f0/cflow.elf f0/isa_probe.elf)
		if(NOT EXISTS "${RC_FIXTURES_DIR}/${_rc_f}")
			message(FATAL_ERROR "RC_FIXTURES_DIR=${RC_FIXTURES_DIR} has no ${_rc_f}")
		endif()
	endforeach()
endif()
find_program(RC_MODULE_CC NAMES clang clang-18 clang-19 clang-20 clang-17
	DOC "C compiler the tests use for generated modules (clang)")
if(NOT RC_MODULE_CC)
	set(RC_MODULE_CC "${CMAKE_C_COMPILER}")
endif()

if(NOT CMAKE_C_COMPILER_ID MATCHES "Clang|GNU" OR NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
	message(FATAL_ERROR "recomp builds with clang (or GCC); found ${CMAKE_C_COMPILER_ID}/${CMAKE_CXX_COMPILER_ID}")
endif()

set(RC_WARNINGS -Wall -Wextra)
if(RC_WERROR)
	list(APPEND RC_WARNINGS -Werror)
endif()

# ---- the module flags: one copy, module_flags.txt ---------------------------------------------
# Read at configure time, so nothing needs rc-codegen before it is built. Each "key: flags" line
# becomes RC_MF_<KEY> (a string, upper case, "-" as "_") and RC_MF_<KEY>_LIST (a CMake list). A
# key given twice stops the configure.
set(RC_MODULE_FLAGS_FILE "${CMAKE_CURRENT_SOURCE_DIR}/module_flags.txt")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${RC_MODULE_FLAGS_FILE}")
file(STRINGS "${RC_MODULE_FLAGS_FILE}" _rc_mf_lines REGEX "^[a-z0-9_-]+:")
set(RC_MF_MODULE_AARCH64 "")
set(_rc_mf_seen "")
foreach(_rc_mf_line IN LISTS _rc_mf_lines)
	if(NOT _rc_mf_line MATCHES "^([a-z0-9_-]+):[ \t]*(.*)$")
		message(FATAL_ERROR "${RC_MODULE_FLAGS_FILE}: cannot read the line '${_rc_mf_line}'")
	endif()
	if(CMAKE_MATCH_1 IN_LIST _rc_mf_seen)
		message(FATAL_ERROR "${RC_MODULE_FLAGS_FILE}: the key '${CMAKE_MATCH_1}' appears twice")
	endif()
	list(APPEND _rc_mf_seen "${CMAKE_MATCH_1}")
	string(TOUPPER "${CMAKE_MATCH_1}" _rc_mf_key)
	string(REPLACE "-" "_" _rc_mf_key "${_rc_mf_key}")
	string(STRIP "${CMAKE_MATCH_2}" RC_MF_${_rc_mf_key})
endforeach()
foreach(_rc_mf_key MODULE MODULE_X86_64 MODULE_AARCH64 TEST_WARNINGS TEST_SHARED TEST_LINK_LINUX TEST_LINK_DARWIN UBSAN VU_MODULE LOCAL)
	if(NOT DEFINED RC_MF_${_rc_mf_key} OR (NOT RC_MF_${_rc_mf_key} AND NOT _rc_mf_key STREQUAL "MODULE_AARCH64"))
		message(FATAL_ERROR "${RC_MODULE_FLAGS_FILE} has no line for ${_rc_mf_key}")
	endif()
	separate_arguments(RC_MF_${_rc_mf_key}_LIST UNIX_COMMAND "${RC_MF_${_rc_mf_key}}")
endforeach()
if(APPLE)
	set(RC_MF_TEST_LINK "${RC_MF_TEST_LINK_DARWIN}")
else()
	set(RC_MF_TEST_LINK "${RC_MF_TEST_LINK_LINUX}")
endif()
# The flag lines as string literals for a target's C/C++ sources.
function(rc_module_flag_definitions target)
	target_compile_definitions(${target} PRIVATE
		RC_MF_MODULE="${RC_MF_MODULE}"
		RC_MF_MODULE_X86_64="${RC_MF_MODULE_X86_64}"
		RC_MF_MODULE_AARCH64="${RC_MF_MODULE_AARCH64}"
		RC_MF_TEST_WARNINGS="${RC_MF_TEST_WARNINGS}"
		RC_MF_TEST_SHARED="${RC_MF_TEST_SHARED}"
		RC_MF_TEST_LINK="${RC_MF_TEST_LINK}"
		RC_MF_UBSAN="${RC_MF_UBSAN}"
		RC_MF_VU_MODULE="${RC_MF_VU_MODULE}"
		RC_MF_LOCAL="${RC_MF_LOCAL}"
	)
endfunction()

# ---- the translator --------------------------------------------------------------------------
add_library(rc_core STATIC
	src/analyze/elf.cpp
	src/analyze/program.cpp
	src/analyze/r5900.cpp
	src/analyze/sha256.cpp
	src/codegen/driver.cpp
	src/codegen/emit_c.cpp
	src/codegen/output.cpp
)
target_include_directories(rc_core PUBLIC include src)
target_compile_options(rc_core PRIVATE ${RC_WARNINGS})

add_executable(rc-codegen src/codegen/main.cpp)
target_link_libraries(rc-codegen PRIVATE rc_core)
target_compile_options(rc-codegen PRIVATE ${RC_WARNINGS})
rc_module_flag_definitions(rc-codegen)  # --print-cflags

# ---- VU1 micro mode ahead of time: rc-vucodegen -----------------------------------------------
add_library(rc_vucodegen STATIC src/vucodegen/vucodegen.cpp)
target_include_directories(rc_vucodegen PUBLIC include src)
target_compile_options(rc_vucodegen PRIVATE ${RC_WARNINGS})
add_executable(rc-vucodegen src/vucodegen/vucodegen_main.cpp)
target_link_libraries(rc-vucodegen PRIVATE rc_vucodegen)
target_compile_options(rc-vucodegen PRIVATE ${RC_WARNINGS})

# ---- local translation: rc-build-module, the player's disc in, the modules out ----------------
add_library(rc_build STATIC src/build/modbuild.cpp src/build/iso9660.cpp src/build/proc.cpp)
target_link_libraries(rc_build PUBLIC rc_core rc_vucodegen)
target_compile_options(rc_build PRIVATE ${RC_WARNINGS})
rc_module_flag_definitions(rc_build)
if(WIN32)
	target_compile_definitions(rc_build PRIVATE _CRT_SECURE_NO_WARNINGS _CRT_NONSTDC_NO_WARNINGS)
endif()
add_executable(rc-build-module src/build/build_main.cpp)
target_link_libraries(rc-build-module PRIVATE rc_build)
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/provenance.cmake")
rc_add_provenance(rc-build-module)
target_compile_options(rc-build-module PRIVATE ${RC_WARNINGS})

# ---- the analyzer: entry discovery L0-L2 and the facts writer --------------------------------
add_library(rc_analyze STATIC src/analyze/discover.cpp src/analyze/facts_writer.cpp)
target_link_libraries(rc_analyze PUBLIC rc_core)
target_compile_options(rc_analyze PRIVATE ${RC_WARNINGS})

add_executable(rc-analyze src/analyze/analyze_main.cpp)
target_link_libraries(rc-analyze PRIVATE rc_analyze)
target_compile_options(rc-analyze PRIVATE ${RC_WARNINGS})

# ---- tests -------------------------------------------------------------------------------------
# The public source snapshot leaves out the tests built on third-party test data (the FPU suite,
# the ARMSX2 table and encoder checks, the ps2autotests rows, the P1 manifest); the tests below
# that need them are added only where their sources exist, and the rest run in either tree.
option(RC_TESTS "Build the translator's tests" ON)
if(RC_TESTS)

# ---- the tiny host test runner ---------------------------------------------------------------
# rc_events.c is the COP0 and synthetic event model of the test runner.
add_library(rc_run STATIC tests/runner/rc_run.c tests/runner/rc_events.c)
target_include_directories(rc_run PUBLIC include tests/runner)
target_compile_options(rc_run PRIVATE ${RC_WARNINGS})
target_link_libraries(rc_run PUBLIC ${CMAKE_DL_LIBS})

add_executable(rc-run tests/runner/rc_run_main.c)
target_link_libraries(rc-run PRIVATE rc_run)
target_compile_options(rc-run PRIVATE ${RC_WARNINGS})

# ---- tests -------------------------------------------------------------------------------------
enable_testing()
set(_rc_test_sources
	tests/support/test.cpp
	tests/support/mips_asm.cpp
	tests/support/pipeline.cpp
	tests/support/slots.cpp
	tests/test_decoder.cpp
	tests/test_e2e.cpp
	tests/test_entries.cpp
	tests/test_fixtures.cpp
	tests/test_tools.cpp
	tests/cross/test_cross.cpp
	tests/vu0/test_vu0.cpp
	tests/vu0/test_vu0_vectors.cpp
	tests/test_build.cpp
)
# The groups on third-party test data (left out of the public snapshot): group and source.
foreach(_rc_opt armsx2:tests/test_armsx2.cpp vu0_ps2autotests:tests/vu0/test_vu0_ps2autotests.cpp
		p1_manifest:tests/test_p1_manifest.cpp)
	string(REPLACE ":" ";" _rc_opt "${_rc_opt}")
	list(GET _rc_opt 0 _rc_opt_group)
	list(GET _rc_opt 1 _rc_opt_src)
	if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${_rc_opt_src}")
		list(APPEND _rc_test_sources "${_rc_opt_src}")
		set(RC_TEST_HAVE_${_rc_opt_group} ON)
	else()
		set(RC_TEST_HAVE_${_rc_opt_group} OFF)
	endif()
endforeach()
add_executable(rc_tests ${_rc_test_sources})
target_link_libraries(rc_tests PRIVATE rc_build rc_run)
target_include_directories(rc_tests PRIVATE tests)
target_compile_options(rc_tests PRIVATE ${RC_WARNINGS})
target_compile_definitions(rc_tests PRIVATE
	RC_MODULE_CC="${RC_MODULE_CC}"
	RC_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
	RC_TEST_WORK="${CMAKE_CURRENT_BINARY_DIR}/test-work"
	RC_CODEGEN_EXE="$<TARGET_FILE:rc-codegen>"
	RC_ARMSX2_DIR="${RC_ARMSX2_DIR}"
	RC_FIXTURES_DIR="${RC_FIXTURES_DIR}"
)
rc_module_flag_definitions(rc_tests)
add_dependencies(rc_tests rc-codegen)
if(RC_TEST_HAVE_armsx2 AND RC_ARMSX2_DIR AND EXISTS "${RC_ARMSX2_DIR}/tests/ctest/core/recompilers/harness/MipsEncode.h")
	# ARMSX2's encoder, with our shim for its one engine header (tests/shim/common/Pcsx2Defs.h).
	target_include_directories(rc_tests PRIVATE tests/shim "${RC_ARMSX2_DIR}/tests/ctest/core/recompilers")
	target_compile_definitions(rc_tests PRIVATE RC_HAVE_MIPSENCODE=1)
endif()

# ARMSX2's console capture autocases_fpuovf.h for vu0_vectors (its 8 VU0 rows), included as it
# stands with tests/fpu/shim for the one engine header it names (as rc_fpu_tests does).
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/fpu/shim" AND RC_ARMSX2_DIR AND EXISTS "${RC_ARMSX2_DIR}/tests/ctest/core/recompilers/autocases_fpuovf.h")
	set_source_files_properties(tests/vu0/test_vu0_vectors.cpp PROPERTIES
		INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/tests/fpu/shim;${RC_ARMSX2_DIR}/tests/ctest/core/recompilers"
		COMPILE_DEFINITIONS RC_VU0_HAVE_FPUOVF=1)
endif()

# ARMSX2's three tables for p1_manifest's counts, included as they stand, as above.
if(RC_TEST_HAVE_p1_manifest AND RC_ARMSX2_DIR AND EXISTS "${RC_ARMSX2_DIR}/tests/ctest/core/recompilers/autocases.h"
   AND EXISTS "${RC_ARMSX2_DIR}/tests/ctest/core/recompilers/autocases_sa.h"
   AND EXISTS "${RC_ARMSX2_DIR}/tests/ctest/core/recompilers/autocases_fpuovf.h")
	set_source_files_properties(tests/test_p1_manifest.cpp PROPERTIES
		INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/tests/fpu/shim;${RC_ARMSX2_DIR}/tests/ctest/core/recompilers"
		COMPILE_DEFINITIONS RC_P1_HAVE_TABLES=1)
endif()

# (The list stays literal: test_p1_manifest.cpp reads the registered names from this line.)
foreach(group decoder armsx2 e2e entries fixtures tools)
	if(group STREQUAL "armsx2" AND NOT RC_TEST_HAVE_armsx2)
		continue()
	endif()
	add_test(NAME rc_${group} COMMAND rc_tests ${group})
	set_tests_properties(rc_${group} PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 600)
endforeach()
# The e2e programs again, each module built with the "ubsan" line: a trap kills
# the test (SIGILL on x86-64, SIGTRAP on aarch64), and a control unit that must trap runs first.
# Then rc_cross: the ABI layout probe and every module rc_e2e wrote, compiled for both Linux
# triples (compile only).
add_test(NAME rc_e2e_ubsan COMMAND rc_tests e2e --ubsan)
add_test(NAME rc_cross COMMAND rc_tests cross)
set_tests_properties(rc_e2e_ubsan rc_cross PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 600)
set_tests_properties(rc_e2e PROPERTIES FIXTURES_SETUP rc_e2e_modules)
set_tests_properties(rc_cross PROPERTIES FIXTURES_REQUIRED rc_e2e_modules)

# The COP1 (EE FPU, Tier A) tests: rc_fpu_tests and its checks (not in the public snapshot).
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/fpu/CMakeLists.txt")
	add_subdirectory(tests/fpu)
endif()
# The MMI tests: rc_mmi_tests.
add_subdirectory(tests/mmi)

# The COP2 slice's groups of rc_tests, no new binary:
#   rc_vu0               the emitted set, the 4-bit VI fields, the vu0.h helpers, the FMAC
#                        statements and helpers, the divide unit's, the conversions' and
#                        CLIP's statements and helpers
#   rc_vu0_vectors       the 8 VU0 rows of ARMSX2's console capture autocases_fpuovf.h
#                        (RC_ARMSX2_DIR; that test skipped without it) through the helper and
#                        through generated code, and the fixed ITOF/FTOI vectors
#   rc_vu0_ps2autotests  the ps2autotests cpu/vu0_macro captures (integer.expected,
#                        transfer.expected) against programs built from the inputs that
#                        vu0/ps2autotests_rows.inc transcribes from the ISC sources; it reads
#                        RC_PS2AUTOTESTS_DIR (tests/mmi's cache variable, passed in the
#                        environment) and reports "skipped" without it (not in the public
#                        snapshot)
add_test(NAME rc_vu0 COMMAND rc_tests vu0)
add_test(NAME rc_vu0_vectors COMMAND rc_tests vu0_vectors)
set_tests_properties(rc_vu0 rc_vu0_vectors PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 600)
if(RC_TEST_HAVE_vu0_ps2autotests)
	add_test(NAME rc_vu0_ps2autotests COMMAND rc_tests vu0_ps2autotests)
	set_tests_properties(rc_vu0_ps2autotests PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 600)
	if(RC_PS2AUTOTESTS_DIR)
		set_tests_properties(rc_vu0_ps2autotests PROPERTIES ENVIRONMENT "RC_PS2AUTOTESTS_DIR=${RC_PS2AUTOTESTS_DIR}")
	endif()
endif()
# The P1 manifest: recomp/tests/p1_manifest.json, every source of hardware rows with its count
# and status, checked and printed as numbers; ARMSX2's table counts with RC_ARMSX2_DIR (not in
# the public snapshot).
if(RC_TEST_HAVE_p1_manifest)
	add_test(NAME rc_p1_manifest COMMAND rc_tests p1_manifest)
	set_tests_properties(rc_p1_manifest PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 600)
endif()

# rc-analyze's tests (group "analyze"): synthetic ELFs, stripped and unstripped, the function map
# invariants and the entry rule against rc-codegen's analysis, the facts text through
# tools/facts' linter and export check (when python3 is present), and our F0 fixtures with
# RC_FIXTURES_DIR.
add_executable(rc_analyze_tests tests/support/test.cpp tests/support/mips_asm.cpp tests/analyze/test_analyze.cpp)
target_link_libraries(rc_analyze_tests PRIVATE rc_analyze)
target_include_directories(rc_analyze_tests PRIVATE tests)
target_compile_options(rc_analyze_tests PRIVATE ${RC_WARNINGS})
target_compile_definitions(rc_analyze_tests PRIVATE
	RC_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
	RC_TEST_WORK="${CMAKE_CURRENT_BINARY_DIR}/test-work"
	RC_FIXTURES_DIR="${RC_FIXTURES_DIR}"
)
add_test(NAME rc_analyze COMMAND rc_analyze_tests analyze)
set_tests_properties(rc_analyze PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 600)

endif() # RC_TESTS
