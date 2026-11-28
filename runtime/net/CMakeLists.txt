# SPDX-License-Identifier: GPL-3.0-or-later
#
# rt_net (O3, runtime/net/README.md): the online versus broker (ttt-broker), its client (the room
# list, rooms, UDP hole punching, the relay fallback) and a portable UDP socket. C++17 code, no
# dependency. Built from runtime/CMakeLists.txt with the runtime's flags, or alone (for the
# broker's machine, which needs nothing else from the repository):
#
#   cmake -S runtime/net -B build/net -DCMAKE_BUILD_TYPE=Release && cmake --build build/net
#   ctest --test-dir build/net --output-on-failure
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
	cmake_minimum_required(VERSION 3.16)
	project(rt_net VERSION 0.1.0 LANGUAGES C CXX)
	include("${CMAKE_CURRENT_SOURCE_DIR}/../../recomp/cmake/provenance.cmake")
	set(CMAKE_CXX_STANDARD 17)
	set(CMAKE_CXX_STANDARD_REQUIRED ON)
	set(CMAKE_CXX_EXTENSIONS OFF)
	add_library(rt_flags INTERFACE)
	if(NOT MSVC)
		target_compile_options(rt_flags INTERFACE -Wall -Wextra -Wshadow)
	endif()
	add_library(rt_test_support INTERFACE)
	target_include_directories(rt_test_support INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/../testing")
	find_package(Threads REQUIRED)
	enable_testing()
endif()

add_library(rt_net STATIC src/udp.cpp src/proto.cpp src/broker.cpp src/rendezvous.cpp)
target_include_directories(rt_net PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_compile_features(rt_net PUBLIC cxx_std_17)
target_link_libraries(rt_net PRIVATE rt_flags)
if(WIN32)
	target_link_libraries(rt_net PUBLIC ws2_32)
endif()

add_executable(ttt-broker tools/ttt_broker.cpp)
target_link_libraries(ttt-broker PRIVATE rt_net rt_flags)
rc_add_provenance(ttt-broker)

# The broker and the client on a simulated network with NATs, and on the loopback interface.
add_executable(rt_net_tests tests/test_net.cpp)
target_link_libraries(rt_net_tests PRIVATE rt_net rt_flags rt_test_support)
if(NOT WIN32)
	find_package(Threads REQUIRED)
	target_link_libraries(rt_net_tests PRIVATE Threads::Threads)
endif()
foreach(_t IN ITEMS proto_roundtrip proto_fuzz lobby_create_join_start punch_open punch_cone_nats
                    punch_same_nat_lan robust_rtt symmetric_nat_relays force_relay profile_refused leave_and_timeout
                    rate_limit duplicate_rooms_merge rematch loopback_sockets proto_rounds room_rounds)
	add_test(NAME rt_net.${_t} COMMAND rt_net_tests ${_t})
endforeach()
