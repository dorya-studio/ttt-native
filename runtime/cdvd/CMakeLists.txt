# SPDX-License-Identifier: GPL-3.0-or-later
#
# rt_cdvd: the disc side for the EE (runtime/cdvd/README.md): image reader, ISO 9660 lookup and
# the libcdvd HLE drive. Built from runtime/CMakeLists.txt (add_subdirectory(cdvd)), which
# supplies C++20, the warning set with -Werror and ASan/UBSan through rt_flags.
add_library(rt_cdvd STATIC src/image.cpp src/drive.cpp)
target_include_directories(rt_cdvd PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_compile_features(rt_cdvd PUBLIC cxx_std_20)
target_link_libraries(rt_cdvd PRIVATE rt_flags)

add_executable(rt_cdvd_tests tests/test_cdvd.cpp)
target_link_libraries(rt_cdvd_tests PRIVATE rt_cdvd rt_flags rt_test_support)
foreach(_t IN ITEMS iso2048_detect_and_lookup missing_and_wrong_kind directory_over_two_sectors
	        raw_2352_mode2_mode1_pregap_2336 sheets_cue_toc async_read_many_sectors read_errors
	        raw_patterns tray_and_no_disc)
	add_test(NAME rt_cdvd.${_t} COMMAND rt_cdvd_tests ${_t})
endforeach()
