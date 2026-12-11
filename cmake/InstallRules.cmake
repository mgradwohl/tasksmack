# Install rules for the TaskSmack binary, runtime assets, licences, and the FreeType runtime
# copy for portable layouts.
# Include AFTER the TaskSmack target is defined and PROJECT_NAME_LOWER is set.

include(GNUInstallDirs)

# Linux packages (.deb/.tar.gz) install the executable under bin/ so the .deb lands it in
# /usr/bin (on PATH, conventional FHS layout -- see #845) and the .tar.gz gets a bin/TaskSmack
# layout; src/UI/AssetPath.cpp's selectAssetsDir() already has a "one level up" candidate
# (exeDir/../share/<app>/assets) specifically for this case. Windows and macOS keep the existing
# flat "." layout unchanged (Windows: documented, NSIS packaging untested from this change; macOS:
# unsupported per README, but cmake/Packaging.cmake still configures a DragNDrop package for it,
# so this is scoped to Linux specifically -- UNIX AND NOT APPLE, matching the existing convention
# in cmake/CompilerOptions.cmake -- rather than "not Windows").
if(UNIX AND NOT APPLE)
    # GNUInstallDirs' CMAKE_INSTALL_BINDIR (default "bin") rather than a hardcoded literal,
    # so a packager overriding it (e.g. -DCMAKE_INSTALL_BINDIR=libexec for a distro-specific
    # layout) is actually honored, the same way CMAKE_INSTALL_DATADIR already is below for
    # assets/desktop files.
    set(TASKSMACK_RUNTIME_DESTINATION ${CMAKE_INSTALL_BINDIR})
else()
    set(TASKSMACK_RUNTIME_DESTINATION .)
endif()

# Copy FreeType runtime (if shared/imported) next to the executable for portable layout
if(TARGET Freetype::Freetype)
    get_target_property(_ft_alias Freetype::Freetype ALIASED_TARGET)
    if(_ft_alias)
        set(_ft_target ${_ft_alias})
    else()
        set(_ft_target Freetype::Freetype)
    endif()

    get_target_property(_ft_imported ${_ft_target} IMPORTED)
    if(_ft_imported)
        set(_ft_runtime_file $<TARGET_FILE:${_ft_target}>)
        set(_ft_needs_copy ON)
    else()
        get_target_property(_ft_type ${_ft_target} TYPE)
        if(_ft_type STREQUAL "SHARED_LIBRARY" OR _ft_type STREQUAL "MODULE_LIBRARY")
            set(_ft_runtime_file $<TARGET_FILE:${_ft_target}>)
            set(_ft_needs_copy ON)
        endif()
    endif()

    if(_ft_needs_copy)
        add_custom_command(TARGET TaskSmack POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                ${_ft_runtime_file}
                $<TARGET_FILE_DIR:TaskSmack>
            COMMENT "Copying FreeType runtime to build directory")

        install(TARGETS ${_ft_target}
            RUNTIME DESTINATION ${TASKSMACK_RUNTIME_DESTINATION}
            LIBRARY DESTINATION ${TASKSMACK_RUNTIME_DESTINATION}
        )
    endif()
endif()

# Note: SDL3 handles X11/Wayland internally, no explicit X11 linking needed

install(TARGETS TaskSmack
    BUNDLE DESTINATION .
    RUNTIME DESTINATION ${TASKSMACK_RUNTIME_DESTINATION}
    LIBRARY DESTINATION ${TASKSMACK_RUNTIME_DESTINATION}
    ARCHIVE DESTINATION .
)

# imgui_lib, implot_lib, glad_gl_core_33 and the FetchContent dependencies are linked statically
# into TaskSmack, so none of their libraries or headers are installed (#1398).

# Licences: TaskSmack's own, plus those of the third-party code compiled into the executable (the
# fonts' notices ship with assets/fonts). Linux follows the Debian layout, the copyright file in
# share/doc/<package>; Windows puts LICENSE.txt beside TaskSmack.exe and the rest in
# third_party_licenses/.
if(UNIX AND NOT APPLE)
    set(_ts_license_dir ${CMAKE_INSTALL_DATADIR}/doc/${PROJECT_NAME_LOWER})
    install(FILES ${CMAKE_SOURCE_DIR}/LICENSE DESTINATION ${_ts_license_dir} RENAME copyright)
    set(_ts_license_dir ${_ts_license_dir}/third_party)
else()
    install(FILES ${CMAKE_SOURCE_DIR}/LICENSE DESTINATION . RENAME LICENSE.txt)
    set(_ts_license_dir third_party_licenses)
endif()
foreach(_ts_dep_license IN ITEMS
        "SDL3|${sdl3_SOURCE_DIR}/LICENSE.txt"
        "FreeType|${freetype_SOURCE_DIR}/LICENSE.TXT"
        "FreeType|${freetype_SOURCE_DIR}/docs/FTL.TXT"
        "imgui|${imgui_SOURCE_DIR}/LICENSE.txt"
        "implot|${implot_SOURCE_DIR}/LICENSE"
        "spdlog|${spdlog_SOURCE_DIR}/LICENSE"
        "tomlplusplus|${tomlplusplus_SOURCE_DIR}/LICENSE"
        "stb|${stb_SOURCE_DIR}/LICENSE"
        "glad|${glad_SOURCE_DIR}/LICENSE")
    string(REPLACE "|" ";" _ts_dep_license "${_ts_dep_license}")
    list(GET _ts_dep_license 0 _ts_dep_name)
    list(GET _ts_dep_license 1 _ts_dep_file)
    if(NOT EXISTS "${_ts_dep_file}")
        message(FATAL_ERROR "Third-party licence file not found: ${_ts_dep_file}")
    endif()
    install(FILES "${_ts_dep_file}" DESTINATION ${_ts_license_dir}/${_ts_dep_name})
endforeach()
# What each of those is, at its pinned version, and the patch TaskSmack applies to toml++ (#2490;
# its path is Dependencies.cmake's TASKSMACK_TOMLPLUSPLUS_PATCH, checked to exist there, #2779).
include(${CMAKE_CURRENT_LIST_DIR}/ThirdPartyNotices.cmake)
ts_write_third_party_notices("${CMAKE_BINARY_DIR}/THIRD_PARTY_NOTICES.txt")
install(FILES "${CMAKE_BINARY_DIR}/THIRD_PARTY_NOTICES.txt"
              "${TASKSMACK_TOMLPLUSPLUS_PATCH}"
        DESTINATION ${_ts_license_dir})
unset(_ts_license_dir)
unset(_ts_dep_license)
unset(_ts_dep_name)
unset(_ts_dep_file)

# Install runtime assets (fonts/themes/icons) using GNUInstallDirs for FHS compliance.
# On Linux this resolves to share/<project_name_lower>/assets/; on Windows the prefix root is typically
# the install directory so share/<project_name_lower>/assets/ lives alongside the binary.
install(DIRECTORY ${CMAKE_SOURCE_DIR}/assets/fonts
        ${CMAKE_SOURCE_DIR}/assets/themes
        ${CMAKE_SOURCE_DIR}/assets/icons
    DESTINATION ${CMAKE_INSTALL_DATADIR}/${PROJECT_NAME_LOWER}/assets
)

# Desktop integration (Linux only, see #845): a system install (the .deb) is now on PATH
# (Exec=TaskSmack, matching TASKSMACK_RUNTIME_DESTINATION=bin above), so also install the
# existing launcher entry and hicolor icons that tools/install-local.sh already installs for a
# local dev install, so a packaged install is equally discoverable from an application menu.
# Included for both TGZ and DEB since both share these install() rules -- harmless extra files
# in the portable .tar.gz, which is still just "extract and run bin/TaskSmack" for anyone who
# doesn't want a system install. Icon/menu caches (update-desktop-database,
# gtk-update-icon-cache) are not triggered automatically by this CPack-generated .deb (no
# postinst hook), so the entry may need a desktop-session restart to appear, same as it would
# for any manually-copied .desktop file. UNIX AND NOT APPLE (not "not Windows"): this is a
# Linux desktop-entry/hicolor-icon convention that doesn't apply to the separate macOS
# DragNDrop package cmake/Packaging.cmake configures.
if(UNIX AND NOT APPLE)
    install(FILES ${CMAKE_SOURCE_DIR}/assets/linux/app.tasksmack.TaskSmack.desktop
        DESTINATION ${CMAKE_INSTALL_DATADIR}/applications
    )
    foreach(_ts_icon_size 16 24 32 48 128 256)
        install(FILES ${CMAKE_SOURCE_DIR}/assets/icons/tasksmack-${_ts_icon_size}.png
            DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/${_ts_icon_size}x${_ts_icon_size}/apps
            RENAME app.tasksmack.TaskSmack.png
        )
    endforeach()
    install(FILES ${CMAKE_SOURCE_DIR}/assets/icons/tasksmack.svg
        DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/apps
        RENAME app.tasksmack.TaskSmack.svg
    )
    # The AppStream metadata software centers read (#4460). A release build (no version suffix) names its release; a
    # -dev build names none, rather than claim to be a release whose tag doesn't exist yet. The date is
    # string(TIMESTAMP)'s, which honors SOURCE_DATE_EPOCH: release builds set it from the tagged commit, so two builds
    # of a tag match, and the date shown is the candidate commit's, which can be a few days before the tag.
    set(TASKSMACK_METAINFO_RELEASES "")
    if(TASKSMACK_RESOLVED_VERSION_SUFFIX STREQUAL "")
        string(TIMESTAMP _ts_metainfo_date "%Y-%m-%d" UTC)
        string(CONCAT TASKSMACK_METAINFO_RELEASES
            "\n  <releases>"
            "\n    <release version=\"${PROJECT_VERSION}\" date=\"${_ts_metainfo_date}\">"
            "\n      <url type=\"details\">https://github.com/mgradwohl/tasksmack/releases/tag/v${PROJECT_VERSION}</url>"
            "\n    </release>"
            "\n  </releases>")
    endif()
    configure_file(${CMAKE_SOURCE_DIR}/assets/linux/app.tasksmack.TaskSmack.metainfo.xml.in
        ${CMAKE_BINARY_DIR}/generated/app.tasksmack.TaskSmack.metainfo.xml
        @ONLY
    )
    install(FILES ${CMAKE_BINARY_DIR}/generated/app.tasksmack.TaskSmack.metainfo.xml
        DESTINATION ${CMAKE_INSTALL_DATADIR}/metainfo
    )
endif()

# "TaskSmack (Administrator)" (#3580): a second launcher that runs pkexec /usr/bin/TaskSmack, and the polkit
# action that lets pkexec start it with the display. In the "administrator" component, which the .deb and .rpm
# carry (cmake/CPackProjectConfig.cmake.in): the action names TaskSmack's path in a system install, which the
# portable .tar.gz doesn't have; from one, start TaskSmack with sudo instead. EXCLUDE_FROM_ALL (#3898): a plain
# `cmake --install --prefix P` (tools/install-local.sh, a source install) leaves both out, since both name
# /usr/bin/TaskSmack whatever P is, and polkit reads actions only from /usr/share; the packages name the
# component, so CPack still installs it.
if(UNIX AND NOT APPLE)
    install(FILES ${CMAKE_SOURCE_DIR}/assets/linux/app.tasksmack.TaskSmack.Administrator.desktop
        DESTINATION ${CMAKE_INSTALL_DATADIR}/applications
        COMPONENT administrator
        EXCLUDE_FROM_ALL
    )
    install(FILES ${CMAKE_SOURCE_DIR}/assets/linux/app.tasksmack.TaskSmack.Administrator.policy
        DESTINATION ${CMAKE_INSTALL_DATADIR}/polkit-1/actions
        COMPONENT administrator
        EXCLUDE_FROM_ALL
    )
endif()

# Windows' elevated helper (#2550; #2517), beside TaskSmack.exe, where TaskSmack starts it from: the
# "windows_helper" component, which the .zip and the NSIS installer carry only when
# TASKSMACK_PACKAGE_WINDOWS_HELPER is on, for an Authenticode-signed build (cmake/Packaging.cmake). It
# serves only an install TaskSmack's user can't change (BrokerHelper::checkUnchangeableBy), such as
# the NSIS installer's Program Files folder; from a portable or per-user copy it refuses, and TaskSmack
# doesn't offer it.
if(WIN32 AND TARGET TaskSmackHelper)
    install(TARGETS TaskSmackHelper
        RUNTIME DESTINATION ${TASKSMACK_RUNTIME_DESTINATION}
        COMPONENT windows_helper
    )
endif()
