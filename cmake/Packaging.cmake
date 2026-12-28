# CPack configuration for packaging (ZIP/TGZ everywhere, NSIS on Windows,
# DragNDrop on macOS, DEB/RPM on Linux when tooling is available).
# Include LAST, after install rules and subdirectories.

set(CPACK_PACKAGE_NAME "${PROJECT_NAME}")
set(CPACK_PACKAGE_VERSION "${PROJECT_VERSION}")
# The synopsis (Debian Policy 3.4.1) is what apt, dpkg -l and the software centres show beside the name, so it never
# repeats it (#4442: "TaskSmack - TaskSmack"); it matches the desktop entry's Comment.
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "Modern system monitor and task manager")
# Lines of at most 80 characters: the .deb's extended description keeps CPack's line breaks.
set(CPACK_PACKAGE_DESCRIPTION
    "Shows CPU, memory, disk, network and GPU use for the whole system and for each\nprocess, with history, and lets you end, suspend or reprioritize processes.")
set(CPACK_PACKAGE_HOMEPAGE_URL "https://github.com/mgradwohl/tasksmack")
set(CPACK_PACKAGE_VENDOR "TaskSmack Contributors")
# Also the .deb Maintainer field (CPACK_DEBIAN_PACKAGE_MAINTAINER below) and the NSIS Contact (CPACK_NSIS_CONTACT
# defaults to it), so it takes the RFC 5322 "Name <address>" form Debian Policy asks for (#3493).
set(CPACK_PACKAGE_CONTACT "TaskSmack <tasksmack@uppercutwoodworks.com>")
set(CPACK_RESOURCE_FILE_LICENSE "${CMAKE_SOURCE_DIR}/LICENSE")
set(CPACK_RESOURCE_FILE_README "${CMAKE_SOURCE_DIR}/README.md")
set(CPACK_PACKAGE_ICON "${CMAKE_SOURCE_DIR}/assets/icons/tasksmack.ico")

# Package only the default install component, i.e. TaskSmack's own install() rules in
# cmake/InstallRules.cmake. The FetchContent dependencies (cmake/Dependencies.cmake), tests/
# (googletest, rapidcheck) and benchmarks/ install into their own third_party/tests/benchmarks
# components, so nothing a dependency installs ends up in a package (#1398).
set(CPACK_INSTALL_CMAKE_PROJECTS "${CMAKE_BINARY_DIR};${PROJECT_NAME};Unspecified;/")
# The .deb and .rpm add the "TaskSmack (Administrator)" launcher and its polkit action (the
# "administrator" component, cmake/InstallRules.cmake; #3580): cmake/CPackProjectConfig.cmake.in widens
# the list above for them. pkexec stays recommended: the launcher and Run new task's "Run as administrator" use it.
# The .zip and the NSIS installer add TaskSmackHelper.exe (the "windows_helper" component; #2550) only
# for a build that is Authenticode-signed (#2302), and then check both executables' signatures first.
if(WIN32 AND TARGET TaskSmackHelper AND TASKSMACK_PACKAGE_WINDOWS_HELPER)
    set(TASKSMACK_PACKAGES_WINDOWS_HELPER ON)
else()
    set(TASKSMACK_PACKAGES_WINDOWS_HELPER OFF)
endif()
configure_file(${CMAKE_SOURCE_DIR}/cmake/CPackProjectConfig.cmake.in ${CMAKE_BINARY_DIR}/CPackProjectConfig.cmake @ONLY)
set(CPACK_PROJECT_CONFIG_FILE "${CMAKE_BINARY_DIR}/CPackProjectConfig.cmake")

# Package file names (#2214): x64 keeps CPack's default system name (win64 / Linux), so the
# release asset names existing download links point at don't change; an ARM64 build is named
# windows-arm64 / linux-aarch64, so its .zip, .tar.gz and .deb can sit beside the x64 ones on one
# release. Decided from what the compiler targets rather than CMAKE_SYSTEM_PROCESSOR, which on
# Windows comes from the environment of the CMake process (AMD64 when an x64 CMake runs emulated on
# an ARM64 machine). Compiled only, never linked, so the release link flags play no part.
block(SCOPE_FOR VARIABLES PROPAGATE TASKSMACK_PACKAGE_TARGETS_ARM64)
    include(CheckCXXSourceCompiles)
    set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
    check_cxx_source_compiles(
        "#if !defined(__aarch64__) && !defined(_M_ARM64)
#error not ARM64
#endif
int main() { return 0; }"
        TASKSMACK_PACKAGE_TARGETS_ARM64)
endblock()
if(TASKSMACK_PACKAGE_TARGETS_ARM64)
    if(WIN32)
        set(CPACK_SYSTEM_NAME "windows-arm64")
    elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        set(CPACK_SYSTEM_NAME "linux-aarch64")
    endif()
endif()

# Output directory for packages
set(CPACK_PACKAGE_DIRECTORY "${CMAKE_SOURCE_DIR}/dist")

# Archive generators (cross-platform)
set(CPACK_GENERATOR "ZIP;TGZ")

# Platform-specific generators
if(WIN32)
    list(APPEND CPACK_GENERATOR "NSIS")
    # An installed version is uninstalled first by cmake/CPackProjectConfig.cmake.in's install lines, not by
    # CPack's own .onInit (#3276): those run the old uninstaller with /TASKSMACK_UPGRADE when the new version
    # goes to the same folder, so Replace Task Manager and Start at sign-in survive the upgrade. CPack's call
    # (`"<old>\Uninstall.exe" /S _?=<old dir>`) can't be told apart from a user's uninstall. Keep this OFF.
    set(CPACK_NSIS_ENABLE_UNINSTALL_BEFORE_INSTALL OFF)
    # The Uninstall key's name, which those install lines read the old version's UninstallString from.
    set(CPACK_PACKAGE_INSTALL_REGISTRY_KEY "${PROJECT_NAME}")
    # No "Add to PATH" page (#4300): a GUI app needn't be on PATH, and NSIS's 1024-character strings truncate a long
    # PATH. CPACK_NSIS_MODIFY_PATH is left unset (OFF), so the template writes no PATH entry; its uninstaller still
    # removes one an older installer added (see tests/tools/test_nsis_unicode.py).
    set(CPACK_NSIS_MUI_ICON "${CMAKE_SOURCE_DIR}/assets/icons/tasksmack.ico")
    # Per machine, in Program Files, by an administrator (#2550): the template's RequestExecutionLevel
    # admin, and the 64-bit Program Files named here rather than left to CPack's default. Only an install
    # TaskSmack's user can't change may use TaskSmackHelper.exe (#2572), so a copy in a folder the user
    # picks instead, such as one under their profile, runs but can't act as an administrator. An upgrade stays
    # in the folder the installed copy is in (InstallDirRegKey, #4445), and the old Uninstall.exe runs only from
    # an admin-only folder or when validly signed (#4444): cmake/CPackProjectConfig.cmake.in.
    set(CPACK_NSIS_INSTALL_ROOT "$PROGRAMFILES64")
    set(CPACK_PACKAGE_INSTALL_DIRECTORY "${PROJECT_NAME}")
    # A Start menu shortcut to the installed TaskSmack.exe, which is at the install's root (InstallRules.cmake).
    set(CPACK_PACKAGE_EXECUTABLES "${PROJECT_NAME};${PROJECT_NAME}")
    set(CPACK_NSIS_EXECUTABLES_DIRECTORY ".")
    set(CPACK_NSIS_INSTALLED_ICON_NAME "${PROJECT_NAME}.exe")
    set(CPACK_NSIS_DISPLAY_NAME "${PROJECT_NAME}")
    set(CPACK_NSIS_HELP_LINK "https://github.com/mgradwohl/tasksmack")
    set(CPACK_NSIS_URL_INFO_ABOUT "https://github.com/mgradwohl/tasksmack")
    # How the uninstaller is built so it can be signed (#2302), and how release.yml builds the installer
    # it publishes from the signed .zip: cmake/CPackProjectConfig.cmake.in. Needs NSIS 3.08 or later.
elseif(APPLE)
    list(APPEND CPACK_GENERATOR "DragNDrop")
elseif(UNIX)
    # Check for dpkg (Debian/Ubuntu)
    find_program(DPKG_PROGRAM dpkg)
    if(DPKG_PROGRAM)
        list(APPEND CPACK_GENERATOR "DEB")
        set(CPACK_DEBIAN_PACKAGE_MAINTAINER "${CPACK_PACKAGE_CONTACT}")
        set(CPACK_DEBIAN_PACKAGE_SECTION "utils")
        set(CPACK_DEBIAN_PACKAGE_PRIORITY "optional")
        # Depends on the libraries the binary links (libc6, libgcc-s1, libx11-6, libgl1/
        # libopengl0, ...) come from dpkg-shlibdeps. libc++/libc++abi are linked statically in
        # Release (TASKSMACK_STATIC_LIBCXX, #1398), and SDL3 and FreeType are static too.
        set(CPACK_DEBIAN_PACKAGE_SHLIBDEPS ON)
        # dpkg-shlibdeps can't see what SDL3 dlopen()s at run time. X11 needs libX11 and libXext,
        # and the GL context is created through GLX or EGL, so those are hard dependencies. The
        # rest SDL3 uses when present: the other X11 extensions, Wayland, libdbus (the desktop's file dialogs, #5369)
        # and Mesa's drivers.
        set(CPACK_DEBIAN_PACKAGE_DEPENDS "libx11-6, libxext6, libgl1, libegl1")
        # xdg-utils: xdg-open, which Open folder, Edit Config File and Open Themes Folder run (#4463).
        set(CPACK_DEBIAN_PACKAGE_RECOMMENDS
            "libxcursor1, libxi6, libxrandr2, libxfixes3, libxkbcommon0, libwayland-client0, libwayland-cursor0, libwayland-egl1, libdecor-0-0, libdbus-1-3, libgl1-mesa-dri, libegl-mesa0, pkexec | policykit-1, xdg-utils")
        # What Process Details' Trace (strace) and Dump (gcore, from gdb) run: offered by apt, never installed with
        # TaskSmack, since few people use them and both are unavailable, saying why, without (#4463).
        set(CPACK_DEBIAN_PACKAGE_SUGGESTS "strace, gdb")
    endif()
    # The .rpm (#4449), for Fedora, RHEL and openSUSE: the same files, dependencies and metadata as the .deb. In the
    # default generators when rpmbuild is installed; set either way, so `cpack -G RPM` after installing it gets them.
    find_program(RPMBUILD_PROGRAM rpmbuild)
    if(RPMBUILD_PROGRAM)
        list(APPEND CPACK_GENERATOR "RPM")
    endif()
    set(CPACK_RPM_PACKAGE_LICENSE "MIT")
    # CPackRPM, unlike CPackDeb, doesn't fall back to CPACK_PACKAGE_DESCRIPTION: without this %description is CPack's
    # "This is an installer created using CPack" placeholder.
    set(CPACK_RPM_PACKAGE_DESCRIPTION "${CPACK_PACKAGE_DESCRIPTION}")
    set(CPACK_RPM_PACKAGE_URL "${CPACK_PACKAGE_HOMEPAGE_URL}")
    # release-linux-validate's "Check the .rpm's version" expects this release (#5313).
    set(CPACK_RPM_PACKAGE_RELEASE "1")
    # Group is deprecated on Fedora, and CPack would write "unknown" without one.
    set(CPACK_RPM_PACKAGE_GROUP "Applications/System")
    # The libraries the binary links come from rpmbuild's automatic Requires (soname()(64bit) names, the same on
    # every rpm distribution); libc++ is static, as in the .deb. What SDL3 dlopen()s it can't see, so those are
    # named here the same way, rather than by Fedora's or openSUSE's package names: X11 and libXext, and GLX or
    # EGL for the GL context, are required; the rest SDL3 uses when present.
    set(CPACK_RPM_PACKAGE_AUTOREQ ON)
    set(CPACK_RPM_PACKAGE_REQUIRES
        "libX11.so.6()(64bit), libXext.so.6()(64bit), libGL.so.1()(64bit), libEGL.so.1()(64bit)")
    # The weak dependencies, as the .deb's Recommends and Suggests: the libraries SDL3 uses when present, Mesa's GL
    # drivers and EGL vendor library (the .deb's libgl1-mesa-dri and libegl-mesa0: libglvnd alone has no driver, so a
    # minimal install couldn't make a GL context), named by Fedora's or openSUSE's package in a rich dependency since
    # the drivers have no soname, pkexec (the polkit package everywhere) for the Administrator launcher and xdg-open
    # for Open folder (#4463); strace and gdb suggested. Written as spec lines below, not CPACK_RPM_PACKAGE_RECOMMENDS/SUGGESTS: CPack drops those whenever
    # `rpm --suggests`, run with no package, fails, which it does on Ubuntu 24.04's rpm, though rpmbuild supports them.
    set(_ts_rpm_recommends
        "libXcursor.so.1()(64bit)" "libXi.so.6()(64bit)" "libXrandr.so.2()(64bit)" "libXfixes.so.3()(64bit)"
        "libxkbcommon.so.0()(64bit)" "libwayland-client.so.0()(64bit)" "libwayland-cursor.so.0()(64bit)"
        "libwayland-egl.so.1()(64bit)" "libdecor-0.so.0()(64bit)" "libdbus-1.so.3()(64bit)"
        "(mesa-dri-drivers or Mesa-dri)" "(mesa-libEGL or Mesa-libEGL1)" "/usr/bin/pkexec" "/usr/bin/xdg-open")
    set(_ts_rpm_suggests strace gdb)
    # Directories the system's filesystem and hicolor-icon-theme packages own: listing them too would make the
    # install conflict with those packages.
    set(CPACK_RPM_EXCLUDE_FROM_AUTO_FILELIST_ADDITION
        /usr/share/applications
        /usr/share/icons
        /usr/share/icons/hicolor
        /usr/share/metainfo
        /usr/share/polkit-1
        /usr/share/polkit-1/actions)
    foreach(_ts_icon_size 16 24 32 48 128 256)
        list(APPEND CPACK_RPM_EXCLUDE_FROM_AUTO_FILELIST_ADDITION
            /usr/share/icons/hicolor/${_ts_icon_size}x${_ts_icon_size}
            /usr/share/icons/hicolor/${_ts_icon_size}x${_ts_icon_size}/apps)
    endforeach()
    list(APPEND CPACK_RPM_EXCLUDE_FROM_AUTO_FILELIST_ADDITION
        /usr/share/icons/hicolor/scalable /usr/share/icons/hicolor/scalable/apps)
    # Reproducible (#2636): with SOURCE_DATE_EPOCH set, as release builds do, rpmbuild uses it as the build time
    # and clamps every file's time to it, and the build host is a fixed name. These lines land in the spec's
    # preamble, before %description, so the weak dependency tags work here too.
    set(CPACK_RPM_SPEC_MORE_DEFINE
        "%define use_source_date_epoch_as_buildtime 1"
        "%define clamp_mtime_to_source_date_epoch 1"
        "%define _buildhost tasksmack"
        # No /usr/lib/.build-id links: they're for a -debuginfo package, which TaskSmack doesn't publish, and the
        # .rpm keeps to /usr/bin and /usr/share as the .deb does.
        "%define _build_id_links none"
        # Ubuntu's libcurl versions its symbols CURL_OPENSSL_4 and Fedora's doesn't version them, so rpmbuild's
        # libcurl.so.4(CURL_OPENSSL_4)(64bit) requirement can't be met there. The loader takes an unversioned library
        # for versioned references, so the .rpm requires libcurl.so.4()(64bit) alone, which rpmbuild also writes.
        "%global __requires_exclude ^libcurl[.]so[.]4[(]CURL_OPENSSL_[0-9]+[)]")
    foreach(_ts_dep IN LISTS _ts_rpm_recommends)
        list(APPEND CPACK_RPM_SPEC_MORE_DEFINE "Recommends: ${_ts_dep}")
    endforeach()
    foreach(_ts_dep IN LISTS _ts_rpm_suggests)
        list(APPEND CPACK_RPM_SPEC_MORE_DEFINE "Suggests: ${_ts_dep}")
    endforeach()
    # One line each: CPack 3.31 writes a list here as one line with ';' between the entries, which rpmbuild reads as
    # the first %define's value, so neither the defines nor the dependencies take effect. Newer CPack joins a list
    # itself, and a single string is left as it is.
    list(JOIN CPACK_RPM_SPEC_MORE_DEFINE "\n" CPACK_RPM_SPEC_MORE_DEFINE)
endif()

include(CPack)
