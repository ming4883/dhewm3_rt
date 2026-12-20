# -P helper for the RtglDeploy custom target (see neo/CMakeLists.txt).
# Deploy every build-produced RTGL runtime artifact into dhewm3's private
# runtime folder on EVERY build (the caller is an always-out-of-date custom
# target), so the launcher can never run against stale DLLs/shaders:
#
#   - RTGL1.dll   from the standalone RTGL build (rt/bin/RTGL1.dll)
#   - core .spv   from the standalone RTGL build (rt/shaders/*.spv)
#   - heat-haze   RsHeatHaze.vert/frag.spv from the app build (runtime/shaders/)
#   - rtgl-debug.cfg + base/pbr/pbr_materials.cfg from the source tree -> VFS
#
# Content (SHA256) is the source of truth, NOT timestamps: a rebuilt-but-
# identical DLL, or a runtime shader whose mtime is newer than the source but
# whose bytes are old, must still be corrected. Only files whose hash differs
# are copied (with cmake -E copy_if_different), so an unchanged deploy costs
# nothing and never retriggers later builds by changing destination mtimes.
#
# Expected -D arguments:
#   RTGL_STANDALONE_DIR   = standalone build dir (contains rt/bin, rt/shaders)
#   RTGL_RUNTIME_DIR      = runtime dir (bin/, shaders/, RTGL1.json)
#   RTGL_SOURCE_DIR       = repo root (rtgl-debug.cfg, base/pbr/)
#   RTGL_VFS_CFG_DIR      = %USERPROFILE%/Documents/My Games/dhewm3/base
#   RTGL_HAZE_NAMES       = semicolon list of app-side .spv file names

cmake_minimum_required(VERSION 3.16)

foreach(_v RTGL_STANDALONE_DIR RTGL_RUNTIME_DIR RTGL_SOURCE_DIR
           RTGL_VFS_CFG_DIR)
	if(NOT ${_v})
		message(FATAL_ERROR "RTGL deploy: ${_v} not set")
	endif()
endforeach()

# Global counters via cache-like properties so they survive function scopes.
set_property(GLOBAL PROPERTY _rtgl_updated 0)
set_property(GLOBAL PROPERTY _rtgl_checked 0)
set_property(GLOBAL PROPERTY _rtgl_missing 0)

function(_rtgl_bump prop)
	get_property(_n GLOBAL PROPERTY ${prop})
	math(EXPR _n "${_n}+1")
	set_property(GLOBAL PROPERTY ${prop} ${_n})
endfunction()

# Deploy one file when its content differs from the destination.
function(_rtgl_deploy_file src dst label)
	_rtgl_bump(_rtgl_checked)
	if(NOT EXISTS "${src}")
		message(STATUS "RTGL deploy: ${label} not built yet (${src}) - skipping")
		set_property(GLOBAL PROPERTY _rtgl_missing 1)
		return()
	endif()
	if(EXISTS "${dst}")
		file(SHA256 "${src}" _a)
		file(SHA256 "${dst}" _b)
		if(_a STREQUAL _b)
			return()
		endif()
	endif()
	execute_process(
		COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${src}" "${dst}"
		RESULT_VARIABLE _res)
	if(NOT _res EQUAL 0)
		message(FATAL_ERROR "RTGL deploy: failed to copy ${src} -> ${dst} (${_res})")
	endif()
	message(STATUS "RTGL deploy: updated ${label} -> ${dst}")
	_rtgl_bump(_rtgl_updated)
endfunction()

# Deploy all files matching a glob from src_dir into dst_dir.
function(_rtgl_deploy_glob src_dir dst_dir pattern label)
	file(GLOB _files "${src_dir}/${pattern}")
	if(NOT _files)
		message(STATUS "RTGL deploy: no ${label} found in ${src_dir} - skipping")
		set_property(GLOBAL PROPERTY _rtgl_missing 1)
		return()
	endif()
	file(MAKE_DIRECTORY "${dst_dir}")
	foreach(_f IN LISTS _files)
		get_filename_component(_name "${_f}" NAME)
		_rtgl_deploy_file("${_f}" "${dst_dir}/${_name}" "${label}/${_name}")
	endforeach()
endfunction()

# 1) RTGL1.dll (standalone) -> runtime/bin
file(MAKE_DIRECTORY "${RTGL_RUNTIME_DIR}/bin")
_rtgl_deploy_file(
	"${RTGL_STANDALONE_DIR}/rt/bin/RTGL1.dll"
	"${RTGL_RUNTIME_DIR}/bin/RTGL1.dll"
	"RTGL1.dll")

# 2) core shaders (standalone) -> runtime/shaders
_rtgl_deploy_glob(
	"${RTGL_STANDALONE_DIR}/rt/shaders"
	"${RTGL_RUNTIME_DIR}/shaders"
	"*.spv"
	"core shaders")

# 3) app-side heat-haze shaders: the RtglHeatHazeShaders target compiles them
#    straight into runtime/shaders/ and RtglDeploy depends on them, so here we
#    only verify they exist (no second copy).
if(RTGL_HAZE_NAMES)
	foreach(_n IN LISTS RTGL_HAZE_NAMES)
		_rtgl_bump(_rtgl_checked)
		if(NOT EXISTS "${RTGL_RUNTIME_DIR}/shaders/${_n}")
			message(STATUS "RTGL deploy: heat-haze ${_n} not built yet - skipping")
			set_property(GLOBAL PROPERTY _rtgl_missing 1)
		endif()
	endforeach()
endif()

# 4) config files -> engine VFS config dir (fs_configpath/base).
#    The launcher also copies these, but doing it at build time keeps the VFS
#    in sync even when the game is launched directly (no launcher).
if(EXISTS "${RTGL_VFS_CFG_DIR}")
	_rtgl_deploy_file(
		"${RTGL_SOURCE_DIR}/rtgl-debug.cfg"
		"${RTGL_VFS_CFG_DIR}/rtgl-debug.cfg"
		"rtgl-debug.cfg")
	file(MAKE_DIRECTORY "${RTGL_VFS_CFG_DIR}/pbr")
	_rtgl_deploy_file(
		"${RTGL_SOURCE_DIR}/base/pbr/pbr_materials.cfg"
		"${RTGL_VFS_CFG_DIR}/pbr/pbr_materials.cfg"
		"pbr_materials.cfg")
else()
	message(STATUS "RTGL deploy: VFS config dir not present (${RTGL_VFS_CFG_DIR}) - skipping cfg")
endif()

get_property(_n_up GLOBAL PROPERTY _rtgl_updated)
get_property(_n_ch GLOBAL PROPERTY _rtgl_checked)
get_property(_n_mi GLOBAL PROPERTY _rtgl_missing)
if(_n_mi)
	message(STATUS "RTGL deploy: ${_n_up}/${_n_ch} updated; some artifacts are not built yet, run ALL_BUILD of the standalone RTGL project first")
else()
	message(STATUS "RTGL deploy: ${_n_up}/${_n_ch} updated; runtime is in sync")
endif()
