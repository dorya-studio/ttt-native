# SPDX-License-Identifier: GPL-3.0-or-later
#
# rt-boot (runtime/host/README.md "rt-boot"): boots an ELF and its generated module on rt_host
# with the disc reader, the RSPU2DRV HLE and the GS limb. Added from runtime/CMakeLists.txt after
# limbs/gs, so it is built only when rt_host and rt_gs both are.
# Local translation (local_setup.h): recomp's translator core, rc-vucodegen's and
# rc-build-module's code (recomp/src/build) in rt-boot, C++17 with recomp's own warning set, and
# the module flags of recomp/module_flags.txt (the only copy) as RC_MF_* definitions.
set(_rtb_recomp "${CMAKE_CURRENT_SOURCE_DIR}/../../../recomp")
add_library(rt_modbuild STATIC
	${_rtb_recomp}/src/analyze/elf.cpp
	${_rtb_recomp}/src/analyze/program.cpp
	${_rtb_recomp}/src/analyze/r5900.cpp
	${_rtb_recomp}/src/analyze/sha256.cpp
	${_rtb_recomp}/src/codegen/driver.cpp
	${_rtb_recomp}/src/codegen/emit_c.cpp
	${_rtb_recomp}/src/codegen/output.cpp
	${_rtb_recomp}/src/build/modbuild.cpp
	${_rtb_recomp}/src/build/iso9660.cpp
	${_rtb_recomp}/src/build/proc.cpp
)
target_include_directories(rt_modbuild PUBLIC "${_rtb_recomp}/include" "${_rtb_recomp}/src")
target_link_libraries(rt_modbuild PUBLIC rt_vucodegen)
set_target_properties(rt_modbuild PROPERTIES CXX_STANDARD 17)
target_compile_options(rt_modbuild PRIVATE -Wall -Wextra)
if(WIN32)
	target_compile_definitions(rt_modbuild PRIVATE _CRT_SECURE_NO_WARNINGS _CRT_NONSTDC_NO_WARNINGS)
endif()
if(RT_WERROR)
	target_compile_options(rt_modbuild PRIVATE -Werror)
endif()
if(RT_SANITIZE)
	target_compile_options(rt_modbuild PRIVATE -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
endif()
set(_rtb_mf_file "${_rtb_recomp}/module_flags.txt")
file(STRINGS "${_rtb_mf_file}" _rtb_mf_lines REGEX "^[a-z0-9_-]+:")
set(_rtb_mf_MODULE_AARCH64 "")
foreach(_rtb_mf_line IN LISTS _rtb_mf_lines)
	if(_rtb_mf_line MATCHES "^([a-z0-9_-]+):[ \t]*(.*)$")
		string(TOUPPER "${CMAKE_MATCH_1}" _rtb_k)
		string(REPLACE "-" "_" _rtb_k "${_rtb_k}")
		string(STRIP "${CMAKE_MATCH_2}" _rtb_mf_${_rtb_k})
	endif()
endforeach()
foreach(_rtb_k MODULE MODULE_X86_64 VU_MODULE LOCAL)
	if(NOT _rtb_mf_${_rtb_k})
		message(FATAL_ERROR "${_rtb_mf_file} has no line for ${_rtb_k}")
	endif()
endforeach()
target_compile_definitions(rt_modbuild PRIVATE
	RC_MF_MODULE="${_rtb_mf_MODULE}" RC_MF_MODULE_X86_64="${_rtb_mf_MODULE_X86_64}"
	RC_MF_MODULE_AARCH64="${_rtb_mf_MODULE_AARCH64}" RC_MF_VU_MODULE="${_rtb_mf_VU_MODULE}" RC_MF_LOCAL="${_rtb_mf_LOCAL}")

add_executable(rt-boot rt_boot.cpp net_session.cpp native_chars.cpp native_stage.cpp native_hud.cpp native_vu1x.cpp asset_track.cpp key_events.cpp display_clock.cpp
	lobby.cpp lobby_ui.cpp local_setup.cpp bgm_host.cpp)
# The lobby's overlay vertex (rt_render/ui_vertex.h, header only: also where rt_render is not built).
target_include_directories(rt-boot PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../../render/include")
if(APPLE)
	# key_events.cpp: an NSEvent monitor through the Objective-C runtime and a block.
	set_source_files_properties(key_events.cpp PROPERTIES COMPILE_OPTIONS "-fblocks")
	target_link_libraries(rt-boot PRIVATE objc "-framework CoreVideo")
endif()
target_link_libraries(rt-boot PRIVATE rt_host rt_gs rt_rspu2 rt_spu2 rt_cdvd rt_native rt_net rt_modbuild rt_flags)
rc_add_provenance(rt-boot)
if(WIN32)
	# The UTF-8 process code page and DPI awareness (rt-boot.manifest), embedded by lld-link.
	target_link_options(rt-boot PRIVATE "LINKER:/manifest:embed"
		"LINKER:/manifestinput:${CMAKE_CURRENT_SOURCE_DIR}/rt-boot.manifest")
	set_property(TARGET rt-boot APPEND PROPERTY LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/rt-boot.manifest")
	# PI4: display_clock.cpp reads the compositor's timing.
	target_link_libraries(rt-boot PRIVATE dwmapi)
endif()

# --window (optional): a live SDL2 window with the keyboard as pad 1.
find_package(SDL2 CONFIG QUIET)
if(SDL2_FOUND)
	target_compile_definitions(rt-boot PRIVATE RT_BOOT_WINDOW=1)
	target_link_libraries(rt-boot PRIVATE SDL2::SDL2)
	message(STATUS "rt-boot: --window enabled (SDL2 ${SDL2_VERSION})")
	if(TARGET rt_gs_hw)
		target_compile_definitions(rt-boot PRIVATE RT_BOOT_GS_HW=1)
		target_link_libraries(rt-boot PRIVATE rt_gs_hw)
		# --render native|auto (render_tap.h): rt_render on the GS thread's ring, Metal or (R7) D3D11.
		if(TARGET rt_render AND ((APPLE AND RT_RENDER_METAL) OR (WIN32 AND RT_RENDER_D3D11)))
			target_compile_definitions(rt-boot PRIVATE RT_BOOT_RENDER=1)
			target_link_libraries(rt-boot PRIVATE rt_render)
			message(STATUS "rt-boot: --render native|auto enabled (rt_render)")
		endif()
		if(APPLE)
			target_compile_definitions(rt-boot PRIVATE RT_BOOT_METAL=1)
			message(STATUS "rt-boot: --gs metal enabled (rt_gs_hw)")
		elseif(WIN32)
			target_compile_definitions(rt-boot PRIVATE RT_BOOT_D3D11=1)
			message(STATUS "rt-boot: --gs d3d11 enabled (rt_gs_hw)")
		endif()
	endif()
endif()

# pacer.h (the --window pacing and the title's rate meter) on a synthetic clock.
add_executable(rt_boot_pacer_tests test_pacer.cpp)
target_link_libraries(rt_boot_pacer_tests PRIVATE rt_flags rt_test_support)
foreach(_t IN ITEMS host_ahead_waits_to_ntsc host_behind_never_waits_then_resyncs host_jitter_catches_up
                    audio_wait_by_queue display_locks_and_adapts display_slow_guest_no_burst rate_meter_windows
                    display_multiples display_flip_learns_short display_two_refreshes_no_lost_vblanks
                    display_wrong_clock_no_queue display_drop_not_hold)
	add_test(NAME rt_boot.pacer.${_t} COMMAND rt_boot_pacer_tests ${_t})
endforeach()

# bgm_host.h (--bgm-host: the host's BGM player and the device mix) on synthetic ADPCM sectors.
add_executable(rt_boot_bgm_tests test_bgm_host.cpp bgm_host.cpp)
target_link_libraries(rt_boot_bgm_tests PRIVATE rt_rspu2 rt_spu2 rt_flags rt_test_support)
foreach(_t IN ITEMS type1_matches_guest_bus type1_plays_through_a_stall stop_fades_and_restart type2_matches_guest_voices
                    mix_fades_at_gaps)
	add_test(NAME rt_boot.bgm.${_t} COMMAND rt_boot_bgm_tests ${_t})
endforeach()

# asset_track.h (--asset-log, --gs-asset-textures) on a synthetic table, load and GIF stream.
add_executable(rt_boot_asset_tests test_asset_track.cpp asset_track.cpp)
target_link_libraries(rt_boot_asset_tests PRIVATE rt_gif rt_mem rt_flags)
foreach(_t IN ITEMS provenance changed_and_unloaded runtime_keys)
	add_test(NAME rt_boot.asset.${_t} COMMAND rt_boot_asset_tests ${_t})
endforeach()

# net_session.h (--net-host, --net-join) with two sessions on the loopback interface; sim_profile.h
# and state_hash.h on synthetic data.
add_executable(rt_boot_net_tests test_net.cpp net_session.cpp)
target_link_libraries(rt_boot_net_tests PRIVATE rt_net)
target_include_directories(rt_boot_net_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../../../recomp/include")
target_link_libraries(rt_boot_net_tests PRIVATE rt_flags rt_test_support)
if(WIN32)
	# R7: Winsock (net_session.cpp).
	target_link_libraries(rt_boot_net_tests PRIVATE ws2_32)
	target_link_libraries(rt-boot PRIVATE ws2_32)
endif()
foreach(_t IN ITEMS lockstep_agree lockstep_loss_jitter profile_refused desync_found sim_parse profile_text state_hash
                    logic_hash broker_direct broker_relay rollback_agree rollback_desync_found rollback_needs_both
                    rollback_queue rollback_window_file logic_hash_session rollback_round_delay rollback_delay0_agree
                    rollback_window_rises lockstep_auto rounds_option)
	add_test(NAME rt_boot.net.${_t} COMMAND rt_boot_net_tests ${_t})
endforeach()

# The online lobby (O3 phase B): lobby.h, lobby_ui.h, lobby_ini.h, online_play.h; two lobbies and a
# broker on the loopback interface.
add_executable(rt_boot_lobby_tests test_lobby.cpp lobby.cpp lobby_ui.cpp)
target_include_directories(rt_boot_lobby_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../../render/include")
target_link_libraries(rt_boot_lobby_tests PRIVATE rt_net rt_flags rt_test_support)
if(WIN32)
	target_link_libraries(rt_boot_lobby_tests PRIVATE ws2_32)
endif()
foreach(_t IN ITEMS utf8 ini_roundtrip canvas_text autopilot_reaches_vs_select autopilot_gives_up masks_and_view
                    test_bot_picks_and_leaves two_lobbies_match_and_resume vs_rules auto_delay rollback_setting
                    cover_bot_walk direct_select)
	add_test(NAME rt_boot.lobby.${_t} COMMAND rt_boot_lobby_tests ${_t})
endforeach()

# latency.h (--latency-log, --latency-probe) on a synthetic clock.
add_executable(rt_boot_latency_tests test_latency.cpp)
target_link_libraries(rt_boot_latency_tests PRIVATE rt_flags rt_test_support)
foreach(_t IN ITEMS press_all_stages only_new_buttons detected_response frame_hash_differs)
	add_test(NAME rt_boot.latency.${_t} COMMAND rt_boot_latency_tests ${_t})
endforeach()

# pc_input.h (the keyboard and controllers as pad 1: the stick's sectors, taps held for a read, the
# chord window) on synthetic events.
add_executable(rt_boot_pc_input_tests test_pc_input.cpp)
target_link_libraries(rt_boot_pc_input_tests PRIVATE rt_flags rt_test_support)
foreach(_t IN ITEMS stick_sectors tap_inside_frame_reaches_read directions_at_read_only no_tap_no_change
                    no_read_hook_vblank_commits slow_frame_and_stale log_and_drop
                    chord_late_button chord_early_button chord_meeting_and_bounds chord_leaves_other_inputs)
	add_test(NAME rt_boot.pc_input.${_t} COMMAND rt_boot_pc_input_tests ${_t})
endforeach()
