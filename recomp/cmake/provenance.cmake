# SPDX-License-Identifier: GPL-3.0-or-later
#
# Build provenance of the shipped programs (rt-boot, ttt-broker, rc-build-module): the git commit
# of the source tree and whether that tree was clean, embedded at build time and printed by
# `PROGRAM --version` ("NAME COMMIT clean|dirty"). scripts/release/package.py refuses a binary
# that does not report the release's commit and "clean".
#
#   include(<recomp>/cmake/provenance.cmake)
#   rc_add_provenance(TARGET)      # links rc_provenance: `extern "C" const char rc_provenance[];`
#
# rc_provenance holds "TTT-PROVENANCE <commit> <clean|dirty>". It is regenerated on every build
# (provenance_gen.cmake, written only when it changes, so nothing else is rebuilt). A tree that is
# not its own git work tree (an archive) reports "unknown dirty": a release is built from a
# fresh git checkout of the commit (scripts/release/make-release.py).
include_guard(GLOBAL)

set(_rc_prov_dir "${CMAKE_CURRENT_LIST_DIR}")
get_filename_component(_rc_prov_src "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
find_package(Git QUIET)
set(_rc_prov_git "${GIT_EXECUTABLE}")
if(NOT _rc_prov_git)
	set(_rc_prov_git "git-not-found")
endif()
set(_rc_prov_out "${CMAKE_BINARY_DIR}/rc_provenance/rc_provenance.c")
set(_rc_prov_args -DRC_PROV_SRC=${_rc_prov_src} -DRC_PROV_OUT=${_rc_prov_out} -DRC_PROV_GIT=${_rc_prov_git}
	-P "${_rc_prov_dir}/provenance_gen.cmake")
# Once at configure time (the source exists for the generator and the File API), then before
# every build.
execute_process(COMMAND "${CMAKE_COMMAND}" ${_rc_prov_args})
add_custom_target(rc_provenance_gen
	COMMAND "${CMAKE_COMMAND}" ${_rc_prov_args}
	BYPRODUCTS "${_rc_prov_out}"
	COMMENT "build provenance (git commit, clean or dirty)"
	VERBATIM)
add_library(rc_provenance STATIC "${_rc_prov_out}")
set_source_files_properties("${_rc_prov_out}" PROPERTIES GENERATED TRUE)
add_dependencies(rc_provenance rc_provenance_gen)

function(rc_add_provenance target)
	target_link_libraries(${target} PRIVATE rc_provenance)
endfunction()
