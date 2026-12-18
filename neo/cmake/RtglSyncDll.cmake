# -P helper for the RtglSyncDll custom target (see neo/CMakeLists.txt).
# Sync the standalone-built RTGL1.dll into dhewm3's private runtime when the
# source is newer AND its content differs. Expects:
#   -DRTGL_SRC_DLL=<standalone rt/bin/RTGL1.dll>
#   -DRTGL_DST_DLL=<runtime bin/RTGL1.dll>
#
# A custom target's COMMAND runs on every build (the target is always out of
# date), unlike add_custom_command(OUTPUT ...) rules which are skipped once
# their output is up to date. That is what makes a plain build of dhewm3 pick
# up a freshly rebuilt RTGL1.dll without any manual copy step.

if(NOT RTGL_SRC_DLL OR NOT RTGL_DST_DLL)
	message(FATAL_ERROR "RTGL dll sync: RTGL_SRC_DLL / RTGL_DST_DLL not set")
endif()

if(NOT EXISTS "${RTGL_SRC_DLL}")
	message(STATUS "RTGL dll sync: standalone DLL not built yet (${RTGL_SRC_DLL}) - skipping")
	return()
endif()

# ISO timestamps compare lexicographically = chronologically, and avoid the
# platform-specific %s strftime extension. The deployed file's mtime is only
# changed by copy_if_different when the content actually differs, so a rebuilt
# but byte-identical DLL does not cause a copy on every subsequent build.
file(TIMESTAMP "${RTGL_SRC_DLL}" _src_ts "%Y-%m-%dT%H:%M:%S")
set(_dst_ts "")
if(EXISTS "${RTGL_DST_DLL}")
	file(TIMESTAMP "${RTGL_DST_DLL}" _dst_ts "%Y-%m-%dT%H:%M:%S")
	if(NOT _src_ts STRGREATER _dst_ts)
		message(STATUS "RTGL dll sync: deployed DLL is up to date")
		return()
	endif()
endif()

execute_process(
	COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${RTGL_SRC_DLL}" "${RTGL_DST_DLL}"
	RESULT_VARIABLE _res)
if(NOT _res EQUAL 0)
	message(FATAL_ERROR "RTGL dll sync: copy_if_different failed (${_res})")
endif()

file(TIMESTAMP "${RTGL_DST_DLL}" _after "%Y-%m-%dT%H:%M:%S")
if(_after STREQUAL _dst_ts)
	message(STATUS "RTGL dll sync: source newer but content identical - deployed DLL unchanged")
else()
	message(STATUS "RTGL dll sync: updated ${RTGL_DST_DLL} from ${RTGL_SRC_DLL}")
endif()
