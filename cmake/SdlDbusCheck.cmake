# SDL's D-Bus build setting, checked at configure time (#5369).
#
# ts_check_sdl_dbus(<SDL binary dir>) fails the configure when SDL was built without D-Bus: SDL's configure turns it off
# without an error when pkg-config finds no dbus-1, and the desktop's file dialogs (xdg-desktop-portal) go with it,
# leaving only zenity. It reads SDL's CMakeFiles/SDL_build_config.h.intermediate, for the reasons SdlLibdecorCheck.cmake
# gives (#4661). A missing file fails, so the check can never pass by reading nothing.

function(ts_check_sdl_dbus sdl_binary_dir)
    set(_config "${sdl_binary_dir}/CMakeFiles/SDL_build_config.h.intermediate")
    if(NOT EXISTS "${_config}")
        message(FATAL_ERROR "SDL's configured build settings aren't at ${_config}, so whether it has D-Bus can't be "
                            "checked (#5369). An SDL update may have moved the file: update cmake/SdlDbusCheck.cmake.")
    endif()
    # Only a #define counts: an option SDL left off is still in the file, as "/* #undef NAME */".
    file(STRINGS "${_config}" _lines REGEX "^#define HAVE_DBUS_DBUS_H 1")
    if(NOT _lines)
        message(FATAL_ERROR "SDL was built without D-Bus (${_config}), so the desktop's file dialogs can't open and only "
                            "zenity works (#5369). Install libdbus-1-dev, or configure with "
                            "-DTASKSMACK_REQUIRE_SDL_DBUS=OFF.")
    endif()
endfunction()
