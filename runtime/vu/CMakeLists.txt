# SPDX-License-Identifier: GPL-3.0-or-later
#
# rt_vu: the VU1 micro-mode interpreter, a temporary device (runtime/vu/README.md). Built
# from runtime/CMakeLists.txt (add_subdirectory(vu)), which supplies C++20, the warning set with
# -Werror and ASan/UBSan through rt_flags. It needs rt_gif (the Qword type of PATH1) and the
# translator's Tier A helpers in recomp/include (header only), so it does not configure
# stand-alone.
get_filename_component(_rt_vu_recomp_inc "${CMAKE_CURRENT_SOURCE_DIR}/../../recomp/include" ABSOLUTE)
add_library(rt_vu STATIC src/vu.cpp)
target_include_directories(rt_vu PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
# SYSTEM: the C helpers are compiled under the translator's own warning set, not rt_flags'.
target_include_directories(rt_vu SYSTEM PUBLIC "${_rt_vu_recomp_inc}")
target_compile_features(rt_vu PUBLIC cxx_std_20)
target_link_libraries(rt_vu PUBLIC rt_gif PRIVATE rt_flags)

add_executable(rt_vu_tests tests/test_vu.cpp)
target_link_libraries(rt_vu_tests PRIVATE rt_vu rt_gif rt_flags rt_test_support)
foreach(_t IN ITEMS vector_transform loop_branches flags_mac_status clip_fcand xgkick_packet
	        xgkick_rt_gif ebit_delay_slot q_latency efu_p efu_series ibit_immediate pair_read_old
	        xtop_itop dbit_tbit unknown_opcode bal_jr pair_merge_targets vu0_in_place
	        tier_c_fmac tier_c_host_mode_in_xgkick tier_c_add_matches_a tier_c_lazy_flags tier_c_div decode_cache)
	add_test(NAME rt_vu.${_t} COMMAND rt_vu_tests ${_t})
endforeach()

# VU AOT: recomp's rc-vucodegen, built here as well so the differential test can generate,
# compile (RT_MODULE_CC) and load VU1 modules of its synthetic programs, and so rt-boot's build
# folder has the generator next to it.
get_filename_component(_rt_vu_recomp "${CMAKE_CURRENT_SOURCE_DIR}/../../recomp" ABSOLUTE)
add_library(rt_vucodegen STATIC "${_rt_vu_recomp}/src/vucodegen/vucodegen.cpp")
target_include_directories(rt_vucodegen PUBLIC "${_rt_vu_recomp}/src" "${_rt_vu_recomp}/include")
set_target_properties(rt_vucodegen PROPERTIES CXX_STANDARD 17)
target_compile_options(rt_vucodegen PRIVATE -Wall -Wextra)
if(RT_SANITIZE)
	target_compile_options(rt_vucodegen PRIVATE -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
endif()
add_executable(rc-vucodegen "${_rt_vu_recomp}/src/vucodegen/vucodegen_main.cpp")
target_link_libraries(rc-vucodegen PRIVATE rt_vucodegen rt_flags)

add_executable(rt_vu_aot_tests tests/test_vu_aot.cpp)
target_link_libraries(rt_vu_aot_tests PRIVATE rt_vu rt_gif rt_vucodegen rt_os rt_flags rt_test_support)
target_compile_definitions(rt_vu_aot_tests PRIVATE
	RT_VU_AOT_CC="${RT_MODULE_CC}"
	RT_VU_AOT_INCLUDE="${_rt_vu_recomp}/include"
	RT_VU_AOT_WORK="${CMAKE_CURRENT_BINARY_DIR}/test-work")
foreach(_t IN ITEMS hand_programs random_programs vu0_programs code_hash gpu_programs gpu_vu0_programs)
	add_test(NAME rt_vu_aot.${_t} COMMAND rt_vu_aot_tests ${_t})
	set_tests_properties(rt_vu_aot.${_t} PROPERTIES TIMEOUT 600)
endforeach()

# VU1 programs on the GPU (gpu/, an experiment). The
# backend-neutral interface is gpu/vu_gpu.h; Metal (macOS) is the only backend so far, so the
# bench is built on Apple only. It needs a capture and modules from the work folder to run, so
# it has no ctest entry; rt_vu_aot.gpu_programs checks the GPU form on synthetic programs (on
# other platforms it passes without running).
if(APPLE)
	enable_language(OBJCXX)
	add_executable(rt-vu1-gpu-bench gpu/vu_gpu_bench.cpp gpu/vu_gpu_metal.mm)
	target_include_directories(rt-vu1-gpu-bench PRIVATE gpu)
	target_link_libraries(rt-vu1-gpu-bench PRIVATE rt_vu rt_gif rt_flags ${CMAKE_DL_LIBS}
	                      "-framework Metal" "-framework Foundation")
	set_target_properties(rt-vu1-gpu-bench PROPERTIES OBJCXX_STANDARD 20)
	target_compile_options(rt-vu1-gpu-bench PRIVATE $<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>)
	target_compile_definitions(rt-vu1-gpu-bench PRIVATE RT_VU_GPU_HELPER="${_rt_vu_recomp}/include/rc_vu1_gpu.h")
	# VU0 micro calls on the GPU (gpu/vu0_gpu.h), checked on an rt-boot --vu0-capture.
	add_executable(rt-vu0-gpu-bench gpu/vu0_gpu_bench.cpp gpu/vu0_gpu_metal.mm)
	target_include_directories(rt-vu0-gpu-bench PRIVATE gpu)
	target_link_libraries(rt-vu0-gpu-bench PRIVATE rt_vu rt_gif rt_flags ${CMAKE_DL_LIBS}
	                      "-framework Metal" "-framework Foundation")
	set_target_properties(rt-vu0-gpu-bench PROPERTIES OBJCXX_STANDARD 20)
	target_compile_options(rt-vu0-gpu-bench PRIVATE $<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>)
	target_compile_definitions(rt-vu0-gpu-bench PRIVATE RT_VU_GPU_HELPER="${_rt_vu_recomp}/include/rc_vu1_gpu.h")
	# rt_vu_aot.gpu_programs and gpu_vu0_programs: the random programs through the GPU form on Metal.
	target_sources(rt_vu_aot_tests PRIVATE gpu/vu_gpu_metal.mm gpu/vu0_gpu_metal.mm)
	target_include_directories(rt_vu_aot_tests PRIVATE gpu)
	target_link_libraries(rt_vu_aot_tests PRIVATE "-framework Metal" "-framework Foundation")
	set_target_properties(rt_vu_aot_tests PROPERTIES OBJCXX_STANDARD 20)
	target_compile_options(rt_vu_aot_tests PRIVATE $<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>)
	target_compile_definitions(rt_vu_aot_tests PRIVATE RT_VU_GPU_METAL=1
	                           RT_VU_GPU_HELPER="${_rt_vu_recomp}/include/rc_vu1_gpu.h")
endif()
