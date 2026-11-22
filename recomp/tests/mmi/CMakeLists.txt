# SPDX-License-Identifier: GPL-3.0-or-later
#
# The MMI slice's tests: the executable rc_mmi_tests and the
# CTest test rc_mmi. Added from recomp/CMakeLists.txt with add_subdirectory(tests/mmi), so it
# sees RC_MODULE_CC, RC_WARNINGS, RC_ARMSX2_DIR and RC_FIXTURES_DIR from there.
#
#   RC_ARMSX2_DIR        ARMSX2's console tables (autocases.h, autocases_sa.h); without it the
#                        console tests report "skipped"
#   RC_FIXTURES_DIR      our F0 fixture programs (built separately): mmi.fixture_isa_probe runs
#                        isa_probe's MMI and SA rows; without it that test reports "skipped"
#   RC_PS2AUTOTESTS_DIR  a ps2autotests checkout (only the
#                        tests/cpu/ee_simd/*.expected text files are read); without it the test
#                        mmi.ps2autotests reports "skipped". The environment variable of the same
#                        name works too (rc_mmi_tests run by hand).

set(RC_PS2AUTOTESTS_DIR "" CACHE PATH
	"A ps2autotests checkout (enables the raw-capture MMI checks)")
if(RC_PS2AUTOTESTS_DIR AND NOT EXISTS "${RC_PS2AUTOTESTS_DIR}/tests/cpu/ee_simd/muldiv.expected")
	message(FATAL_ERROR "RC_PS2AUTOTESTS_DIR=${RC_PS2AUTOTESTS_DIR} has no tests/cpu/ee_simd/muldiv.expected")
endif()
if(RC_ARMSX2_DIR)
	foreach(_rc_f tests/ctest/core/recompilers/autocases.h tests/ctest/core/recompilers/autocases_sa.h)
		if(NOT EXISTS "${RC_ARMSX2_DIR}/${_rc_f}")
			message(FATAL_ERROR "RC_ARMSX2_DIR=${RC_ARMSX2_DIR} has no ${_rc_f}")
		endif()
	endforeach()
endif()

add_executable(rc_mmi_tests
	test_mmi.cpp
	../support/test.cpp
	../support/mips_asm.cpp
	../support/pipeline.cpp
)
target_link_libraries(rc_mmi_tests PRIVATE rc_core rc_run ${CMAKE_DL_LIBS})
target_include_directories(rc_mmi_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/..")
target_compile_options(rc_mmi_tests PRIVATE ${RC_WARNINGS})
target_compile_definitions(rc_mmi_tests PRIVATE
	RC_MODULE_CC="${RC_MODULE_CC}"
	RC_SOURCE_DIR="${PROJECT_SOURCE_DIR}"
	RC_TEST_WORK="${PROJECT_BINARY_DIR}/test-work"
	RC_ARMSX2_DIR="${RC_ARMSX2_DIR}"
	RC_FIXTURES_DIR="${RC_FIXTURES_DIR}"
)
rc_module_flag_definitions(rc_mmi_tests)

add_test(NAME rc_mmi COMMAND rc_mmi_tests mmi)
set_tests_properties(rc_mmi PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 900)
if(RC_PS2AUTOTESTS_DIR)
	set_tests_properties(rc_mmi PROPERTIES ENVIRONMENT "RC_PS2AUTOTESTS_DIR=${RC_PS2AUTOTESTS_DIR}")
endif()
