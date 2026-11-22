# SPDX-License-Identifier: GPL-3.0-or-later
# rt_dmac: the EE DMA controller.
add_library(rt_dmac STATIC src/rt_dmac.cpp)
target_include_directories(rt_dmac PUBLIC include)
target_link_libraries(rt_dmac PUBLIC rt_mem PRIVATE rt_flags)

add_executable(rt_dmac_tests tests/test_dmac.cpp)
target_link_libraries(rt_dmac_tests PRIVATE rt_dmac rt_mem rt_flags rt_test_support)
add_test(NAME rt_dmac COMMAND rt_dmac_tests)
