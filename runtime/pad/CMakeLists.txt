# SPDX-License-Identifier: GPL-3.0-or-later
#
# rt_pad: libpad / libmtap HLE (runtime/pad/README.md). Built from runtime/CMakeLists.txt
# (add_subdirectory(pad)), which supplies C++20, the warning set and the sanitizers (rt_flags).
add_library(rt_pad STATIC src/pad.cpp)
target_include_directories(rt_pad PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_compile_features(rt_pad PUBLIC cxx_std_20)
target_link_libraries(rt_pad PRIVATE rt_flags)

add_executable(rt_pad_tests tests/test_pad.cpp)
target_link_libraries(rt_pad_tests PRIVATE rt_pad rt_flags rt_test_support)
foreach(_t IN ITEMS open_requires_init digital_button_sequence refresh_between_vsyncs analog_mode_switch pressure_mode
	        rumble_callback multitap_slots hotplug)
	add_test(NAME rt_pad.${_t} COMMAND rt_pad_tests ${_t})
endforeach()
