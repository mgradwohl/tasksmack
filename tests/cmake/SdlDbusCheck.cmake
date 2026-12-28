# cmake/SdlDbusCheck.cmake against SDL settings files it writes (#5369), run with -P:
#   cmake -DTS_SOURCE_DIR=<checkout> -DTS_WORK_DIR=<scratch folder> -DTS_CASE=<case> -P SdlDbusCheck.cmake
# present: D-Bus is on: passes.
# absent:  D-Bus is off; the "/* #undef */" line doesn't count: fails, naming the package.
# missing: no settings file at all: fails, saying so.

include("${TS_SOURCE_DIR}/cmake/SdlDbusCheck.cmake")
file(REMOVE_RECURSE "${TS_WORK_DIR}")
file(MAKE_DIRECTORY "${TS_WORK_DIR}/CMakeFiles")
set(_file "${TS_WORK_DIR}/CMakeFiles/SDL_build_config.h.intermediate")

if(TS_CASE STREQUAL "present")
    file(WRITE "${_file}" "#define HAVE_DBUS_DBUS_H 1\n")
elseif(TS_CASE STREQUAL "absent")
    file(WRITE "${_file}" "/* #undef HAVE_DBUS_DBUS_H */\n")
elseif(NOT TS_CASE STREQUAL "missing")
    message(FATAL_ERROR "unknown TS_CASE '${TS_CASE}'")
endif()
ts_check_sdl_dbus("${TS_WORK_DIR}")
message(STATUS "SdlDbusCheck: ${TS_CASE} passed the check")
