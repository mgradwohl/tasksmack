# Anything installed from here (rapidcheck's install() rules are unconditional: headers, library,
# CMake and pkg-config files) goes into a "tests" component, which cmake/Packaging.cmake leaves out
# of the packages (#1398). Directory-scoped, so it doesn't reach the app's own install rules.
set(CMAKE_INSTALL_DEFAULT_COMPONENT_NAME tests)

# Google Test setup
include(FetchContent)

FetchContent_Declare(
    googletest
    GIT_REPOSITORY https://github.com/google/googletest.git
    GIT_TAG 063de7e9578f82b369302001269680b4b1553359  # v1.18.0 - pinned to SHA for supply chain security
    SYSTEM  # Treat as system headers to suppress warnings from gtest
    BINARY_DIR "${TASKSMACK_DEPS_BINARY_DIR}/googletest-build"  # per-preset build tree (#1308)
    SUBBUILD_DIR "${TASKSMACK_DEPS_SUBBUILD_DIR}/googletest-subbuild"  # per-host sub-build (#2253)
)

# For Windows: Prevent overriding the parent project's compiler/linker settings
set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)

# Disable GoogleTest's own compile warnings
set(gtest_disable_pthreads OFF CACHE BOOL "" FORCE)
set(BUILD_GMOCK ON CACHE BOOL "" FORCE)
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)

FetchContent_MakeAvailable(googletest)

# Property-based testing (#139): rapidcheck and its Google Test integration (RC_GTEST_PROP). It has no
# releases, so a master commit is pinned; its ext/ submodules are only for its own tests and examples.
FetchContent_Declare(
    rapidcheck
    GIT_REPOSITORY https://github.com/emil-e/rapidcheck.git
    GIT_TAG 2c3c4365aca21ef4e612768fdc95b1ce8b39a651  # master 2026-10-05 (#348: the <algorithm>/<iterator> includes libc++ 23 no longer pulls in) - pinned to SHA for supply chain security
    GIT_SUBMODULES ""
    SYSTEM  # Treat as system headers to suppress warnings from rapidcheck
    BINARY_DIR "${TASKSMACK_DEPS_BINARY_DIR}/rapidcheck-build"  # per-preset build tree (#1308)
    SUBBUILD_DIR "${TASKSMACK_DEPS_SUBBUILD_DIR}/rapidcheck-subbuild"  # per-host sub-build (#2253)
)
set(RC_ENABLE_GTEST ON CACHE BOOL "" FORCE)
set(RC_ENABLE_TESTS OFF CACHE BOOL "" FORCE)
set(RC_ENABLE_EXAMPLES OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(rapidcheck)

# Ensure Google Test headers are treated as SYSTEM to suppress warnings
# Apply SYSTEM include directories to all gtest/gmock targets
foreach(_gtest_target gtest gtest_main gmock gmock_main)
    if(TARGET ${_gtest_target})
        get_target_property(_includes ${_gtest_target} INTERFACE_INCLUDE_DIRECTORIES)
        if(_includes)
            set_target_properties(${_gtest_target} PROPERTIES
                INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "${_includes}"
            )
        endif()
        # Suppress warnings when compiling gtest itself
        if(CMAKE_CXX_COMPILER_ID MATCHES "Clang" OR CMAKE_CXX_COMPILER_ID MATCHES "GNU")
            target_compile_options(${_gtest_target} PRIVATE -w)
        elseif(MSVC)
            target_compile_options(${_gtest_target} PRIVATE /w)
        endif()
    endif()
endforeach()

# tasksmack_gtest_add_suites(): one ctest entry per gtest suite, not per case (#1871)
include(../cmake/GTestSuites.cmake)

# A test that runs a PowerShell 7 script under ${TASKSMACK_PWSH}. Every one of them goes through here (#5274):
# - RESOURCE_LOCK pwsh-script-tests: the PowerShell script tests take turns (#2054). Each starts pwsh, several
#   compile C# with Add-Type, and some start further pwsh or stub processes; run together under `ctest -j` on a
#   4-core CI runner they slowed each other down many times over (CMakeCacheScript, 1.5-4.4 s alone, passed 60 s
#   beside ResizeCaptureScript, BenchScript and BenchShScript). Taking turns costs about a minute in all
#   (EtwCaptureScript 33-52 s, BenchScript 14-17 s, the rest under 5 s each on CI), which the gtest suites fill
#   on the other slots.
# - LABELS pwsh-script: reusable-build-test.yml reruns these once on windows-11-arm (#2832).
# - TIMEOUT: their own, rather than the CI steps' 60 s --timeout: about twice the slowest CI time seen, measured
#   with the scripts all running at once (EtwCaptureScript 74 s, BenchScript 44 s, ResizeCaptureScript 26 s), and
#   120 s (the default here) for the short ones.
# A test that needs an ENVIRONMENT sets it with its own set_tests_properties() after the call.
function(tasksmack_add_pwsh_test)
    cmake_parse_arguments(PARSE_ARGV 0 ARG "" "NAME;SCRIPT;TIMEOUT" "")
    if(NOT ARG_TIMEOUT)
        set(ARG_TIMEOUT 120)
    endif()
    add_test(NAME ${ARG_NAME} COMMAND ${TASKSMACK_PWSH} -NoProfile -File ${ARG_SCRIPT})
    set_tests_properties(${ARG_NAME} PROPERTIES RESOURCE_LOCK pwsh-script-tests LABELS pwsh-script TIMEOUT ${ARG_TIMEOUT})
endfunction()

if(WIN32)
    find_program(TASKSMACK_PWSH NAMES pwsh)
    if(TASKSMACK_PWSH)
        tasksmack_add_pwsh_test(NAME ResizeCaptureScript SCRIPT ${CMAKE_SOURCE_DIR}/tools/test-profile-etw-resize.ps1)
        # Runs real stub apps through the app-capture lifecycle (#1186).
        tasksmack_add_pwsh_test(NAME EtwCaptureScript SCRIPT ${CMAKE_SOURCE_DIR}/tools/test-profile-etw.ps1 TIMEOUT 180)
        tasksmack_add_pwsh_test(NAME EtwAnalysisScript SCRIPT ${CMAKE_SOURCE_DIR}/tools/test-analyze-etw.ps1)
        # tools/cmake-cache.ps1, the CMakeCache.txt reader bench.ps1 and the ETW scripts share (#1479).
        tasksmack_add_pwsh_test(NAME CMakeCacheScript SCRIPT ${CMAKE_SOURCE_DIR}/tools/test-cmake-cache.ps1)
        # tools/clang-tidy.ps1, and tools/clang-tidy.sh from Git Bash, report a finding in a project header
        # the analyzed .cpp includes, as CI's Windows clang-tidy does (#3500). A fixture and a one-entry
        # compile database; about two seconds. Skips when clang-tidy isn't installed.
        tasksmack_add_pwsh_test(NAME ClangTidyHeadersScript SCRIPT ${CMAKE_SOURCE_DIR}/tools/test-clang-tidy-headers.ps1)
        # tools/check-format.ps1, tools/clang-format.ps1 and coverage.ps1's ignore regex find the sources of a
        # checkout under a folder named build (#3528): a junction to the checkout and a small copy, in TEMP.
        # Skips the two script runs when clang-format isn't installed.
        tasksmack_add_pwsh_test(NAME FormatSourcesScript SCRIPT ${CMAKE_SOURCE_DIR}/tools/test-format-sources.ps1)
        # tools/bench.ps1 against a stub benchmark binary: exit-code propagation (#1423) and the
        # provenance manifest (#1424). The stub benchmark is a Python script when CMake's interpreter
        # is passed in (much cheaper to start than PowerShell).
        tasksmack_add_pwsh_test(NAME BenchScript SCRIPT ${CMAKE_SOURCE_DIR}/tools/test-bench.ps1 TIMEOUT 180)
        set_tests_properties(BenchScript PROPERTIES ENVIRONMENT "TASKSMACK_TEST_PYTHON=${Python3_EXECUTABLE}")
        # tools/bench.ps1 -Baseline measures flagged benchmarks across launches with
        # tools/bench-across-launches.py and checks the median across them (#3448). A stub binary
        # copies canned runs; no benchmark runs. About 25 seconds alone (a PowerShell start per launch),
        # so it gets BenchScript's 180 s below.
        tasksmack_add_pwsh_test(NAME BenchAcrossLaunchesPs1Script SCRIPT ${CMAKE_SOURCE_DIR}/tools/test-bench-across-launches.ps1 TIMEOUT 180)
        set_tests_properties(BenchAcrossLaunchesPs1Script PROPERTIES ENVIRONMENT "TASKSMACK_TEST_PYTHON=${Python3_EXECUTABLE}")
        # tools/pgo.ps1 --help exits 0 and an unknown command exits 1 (#4239); no build runs.
        tasksmack_add_pwsh_test(NAME PgoScript SCRIPT ${CMAKE_SOURCE_DIR}/tools/test-pgo.ps1)
        # tools/check-prereqs.ps1 reads a two-component ccache version (#2350); one full checker run.
        tasksmack_add_pwsh_test(NAME CheckPrereqsScript SCRIPT ${CMAKE_SOURCE_DIR}/tools/test-check-prereqs.ps1)
        # tools/dev-env.ps1 replaces a stale Visual Studio environment, takes a whole command line, and fails clearly
        # with no Visual Studio (#4906); a fake installation, so none is needed.
        tasksmack_add_pwsh_test(NAME DevEnvScript SCRIPT ${CMAKE_SOURCE_DIR}/tools/test-dev-env.ps1)
        # Windows PowerShell 5.1 gets a clear "needs PowerShell 7" message from the tools scripts, not parse
        # errors from a non-ASCII byte (#4319): #Requires lines, ASCII-only newcomer scripts, the 5.1 parser.
        tasksmack_add_pwsh_test(NAME Ps1CompatScript SCRIPT ${CMAKE_SOURCE_DIR}/tools/test-ps1-compat.ps1)
        # tools/time-trace.ps1 (#4907): the argument checks, which JSON files are traces, and the merge, on fixture
        # trace files; -NoOpen, so nothing is opened.
        tasksmack_add_pwsh_test(NAME TimeTracePs1Script SCRIPT ${CMAKE_SOURCE_DIR}/tools/test-time-trace.ps1)
        # tools/ui-compare.ps1 (#4907): the argument checks, the dependency seeding and a whole run in a throwaway
        # git repository with a stub cmake and ctest, which write fake frames for the real report script. The real
        # scenario suite (it drives the mouse) never runs.
        tasksmack_add_pwsh_test(NAME UiComparePs1Script SCRIPT ${CMAKE_SOURCE_DIR}/tools/test-ui-compare.ps1 TIMEOUT 240)
        set_tests_properties(UiComparePs1Script PROPERTIES ENVIRONMENT "TASKSMACK_TEST_PYTHON=${Python3_EXECUTABLE}")
        # tools/iwyu.ps1 reads wslpath's UTF-8 output as UTF-8, so a non-ASCII user name survives (#4321).
        # Stub wsl; WSL itself never runs.
        tasksmack_add_pwsh_test(NAME IwyuScript SCRIPT ${CMAKE_SOURCE_DIR}/tools/test-iwyu.ps1)
        # tools/setup-dev.ps1 installs winget's newest version of a package, with a warning, when the
        # catalog no longer carries the pinned one (#2844). Stub winget; nothing is installed.
        tasksmack_add_pwsh_test(NAME SetupDevScript SCRIPT ${CMAKE_SOURCE_DIR}/tools/test-setup-dev.ps1)
        # tools/newcomer-check.ps1's stall rule (#4781): a setup step whose process tree makes no progress for
        # the window, or that sits behind a Bad Image box, is failed instead of waiting out the setup timeout.
        # Short real shells (a sleep, a spin); nothing is installed.
        tasksmack_add_pwsh_test(NAME NewcomerCheckScript SCRIPT ${CMAKE_SOURCE_DIR}/tools/test-newcomer-check.ps1)
        # The Authenticode gate's decision (cmake/VerifyWindowsSignatures.cmake): only an Artifact
        # Signing certificate passes, not a trusted self-signed CN=Matt Gradwohl one (#2990). The
        # certificates are made in memory; nothing is signed, stored or trusted.
        tasksmack_add_pwsh_test(NAME VerifyWindowsSignaturesScript SCRIPT ${CMAKE_SOURCE_DIR}/tools/test-verify-windows-signatures.ps1)
        set_tests_properties(VerifyWindowsSignaturesScript PROPERTIES ENVIRONMENT "TASKSMACK_TEST_CMAKE=${CMAKE_COMMAND}")
        # tools/check-windows-imports.ps1 (#4439): a shipped PE importing the MSVC runtime, a UCRT API set or a
        # DLL outside the allowlist fails the release check. PEs built from bytes, x64 and ARM64.
        tasksmack_add_pwsh_test(NAME CheckWindowsImportsScript SCRIPT ${CMAKE_SOURCE_DIR}/tools/test-check-windows-imports.ps1)
        # The NSIS installer's second pass (#2302): only a .zip whose files are the ones the uninstaller
        # deletes is packaged, with the given uninstaller. Stub makensis; nothing is installed.
        tasksmack_add_pwsh_test(NAME BuildWindowsInstallerScript SCRIPT ${CMAKE_SOURCE_DIR}/tools/test-build-windows-installer.ps1)
        # tools/resize-perf-summary.ps1, measure-idle.ps1's ResizePerf summary reader: a window that drew no
        # frame (minimized) is left out of the frame and loop figures, n/a when none drew one (#3210).
        tasksmack_add_pwsh_test(NAME ResizePerfSummaryScript SCRIPT ${CMAKE_SOURCE_DIR}/tools/test-resize-perf-summary.ps1)
        # tools/idle-sample.ps1, measure-idle.ps1's wake-ups, thread modules, timer resolution, phases,
        # dwm and machine load, and memory series (#3715): recorded figures, and one 3 s phase of a
        # hidden, sleeping pwsh. TaskSmack is never launched.
        tasksmack_add_pwsh_test(NAME MeasureIdleScript SCRIPT ${CMAKE_SOURCE_DIR}/tools/test-measure-idle.ps1)
        # tools/winget-manifest.ps1 fills in packaging/winget/'s templates from a release's SHA256SUMS (#3486).
        # Fixture SHA256SUMS files; nothing is downloaded, and winget isn't needed.
        tasksmack_add_pwsh_test(NAME WingetManifestScript SCRIPT ${CMAKE_SOURCE_DIR}/tools/test-winget-manifest.ps1)
        # tools/check-winget-manifests.ps1, which release.yml's dry run runs on the previous release's manifests
        # (#3822): schema, version, installer URLs and hashes, from manifests winget-manifest.ps1 wrote and then
        # broke one way at a time. Fixture installers; nothing is downloaded, and winget isn't needed.
        tasksmack_add_pwsh_test(NAME CheckWingetManifestsScript SCRIPT ${CMAKE_SOURCE_DIR}/tools/test-check-winget-manifests.ps1)
        # tools/release.ps1 (#4854): its argument checks, the tag commands and the bump pull request's text. gh is
        # never called; nothing is downloaded, pushed or dispatched.
        tasksmack_add_pwsh_test(NAME ReleaseScript SCRIPT ${CMAKE_SOURCE_DIR}/tools/test-release.ps1)
        # The agent merge gate's PowerShell versions, tools/agent/pr-gate.ps1, classify-failure.ps1 and
        # cancel-superseded.ps1 (#4905), against a fake gh: the cases tests/tools/test_agent_gate_sh.py runs on the
        # .sh versions. gh is never called; nothing reaches GitHub. About 35 s (a pwsh start per case).
        tasksmack_add_pwsh_test(NAME AgentGatePs1Script SCRIPT ${CMAKE_SOURCE_DIR}/tools/test-agent-gate.ps1 TIMEOUT 240)
        # tools/sandbox-install-check.ps1 (#4854): its argument checks, the .wsb and the in-Sandbox script it
        # writes. No Sandbox starts and nothing is downloaded.
        tasksmack_add_pwsh_test(NAME SandboxInstallCheckScript SCRIPT ${CMAKE_SOURCE_DIR}/tools/test-sandbox-install-check.ps1)
        # tools/release-smoke-check.ps1 starts each run in an empty work folder (#3530). Only its work-folder
        # functions run, in TEMP; the smoke check itself launches TaskSmack, so it never runs here.
        tasksmack_add_pwsh_test(NAME ReleaseSmokeCheckScript SCRIPT ${CMAKE_SOURCE_DIR}/tools/test-release-smoke-check.ps1)
        # release.yml's Windows upgrade check (#3757): which release tools/fetch-previous-windows-release.ps1
        # upgrades from, its SHA256SUMS check, and how tools/windows-upgrade-check.ps1 judges the installed
        # folder, the winget entry and config.toml. Only those functions run; nothing is downloaded or installed.
        tasksmack_add_pwsh_test(NAME WindowsUpgradeCheckScript SCRIPT ${CMAKE_SOURCE_DIR}/tools/test-windows-upgrade-check.ps1)
        # The PowerShell script tests take turns (#2054). Each starts pwsh, several compile C# with
        # Add-Type, and some start further pwsh or stub processes; run together under `ctest -j` on a
        # 4-core CI runner they slowed each other down many times over (CMakeCacheScript, 1.5-4.4 s
        # alone, passed 60 s beside ResizeCaptureScript, BenchScript and BenchShScript). Taking turns
        # costs about a minute in all (EtwCaptureScript 33-52 s, BenchScript 14-17 s, the rest under
        # 5 s each on CI), which the gtest suites fill on the other slots.
        #
        # Their own TIMEOUTs, rather than the CI steps' 60 s --timeout: about twice the slowest CI
        # time seen, measured with the scripts all running at once (EtwCaptureScript 74 s, BenchScript
        # 44 s, ResizeCaptureScript 26 s), and 120 s for the short ones.
        #
        # tasksmack_add_pwsh_test(), above, gives every test that runs under pwsh the `pwsh-script` label
        # (#2832): on the windows-11-arm runner the interpreter itself dies now and then, a few seconds into
        # a script, with .NET's "Fatal error. Internal CLR error. (0x80131506)" (ctest: SEGFAULT), and only
        # there, so reusable-build-test.yml gives the labelled entries, and no others, a second attempt on
        # that leg. The function sets the label, the lock and the TIMEOUT in one place, so a new pwsh test
        # can't be left off a hand-kept list (#5274: PgoScript, IwyuScript, Ps1CompatScript and
        # CheckWindowsImportsScript were, and IwyuScript and PgoScript died that way; #3746 before them).
    else()
        # Say so rather than leave the ETW script tests silently missing from ctest (#1187).
        message(WARNING "pwsh (PowerShell 7) not found: the ResizeCaptureScript, EtwCaptureScript, "
                        "EtwAnalysisScript, CMakeCacheScript, BenchScript, BenchAcrossLaunchesPs1Script, "
                        "CheckPrereqsScript, DevEnvScript, SetupDevScript, VerifyWindowsSignaturesScript, "
                        "BuildWindowsInstallerScript, ResizePerfSummaryScript, MeasureIdleScript, "
                        "WingetManifestScript, ClangTidyHeadersScript, FormatSourcesScript, "
                        "ReleaseSmokeCheckScript, WindowsUpgradeCheckScript, CheckWingetManifestsScript, ReleaseScript, "
                        "TimeTracePs1Script, UiComparePs1Script and SandboxInstallCheckScript tests "
                        "are not registered. Install PowerShell 7 to run them.")
    endif()
    # The Authenticode gate on packaging TaskSmackHelper.exe (#2550): the build's own, unsigned
    # executables are refused, by name, before anything could be packaged.
    if(TARGET TaskSmackHelper)
        add_test(NAME WindowsSignatureGateScript
            COMMAND ${CMAKE_COMMAND} -DTASKSMACK_VERIFY_DIR=$<TARGET_FILE_DIR:TaskSmack>
                    -P ${CMAKE_SOURCE_DIR}/cmake/VerifyWindowsSignatures.cmake)
        set_tests_properties(WindowsSignatureGateScript PROPERTIES
            # CMake wraps the message, so any run of spaces and line breaks may separate the words.
            PASS_REGULAR_EXPRESSION "TaskSmack(Helper)?\\.exe[ \r\n]+isn't[ \r\n]+Authenticode-signed[ \r\n]+\\(NotSigned\\)"
            # It starts PowerShell too, so it takes its turn with the script tests above (#2054), and
            # gets their second attempt on windows-11-arm (#2832).
            RESOURCE_LOCK pwsh-script-tests
            LABELS pwsh-script
            TIMEOUT 120)
    endif()
endif()

# THIRD_PARTY_NOTICES.txt's generator (#2753): a notice for each dependency in Dependencies.cmake, and a
# FetchContent_Declare() in a shape it can't read fails the configure rather than being left out.
add_test(NAME ThirdPartyNoticesScript
    COMMAND ${CMAKE_COMMAND} -DTS_SOURCE_DIR=${CMAKE_SOURCE_DIR} -DTS_WORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/third-party-notices-real
            -DTS_CASE=real -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/ThirdPartyNoticesCheck.cmake)
add_test(NAME ThirdPartyNoticesUnparsedDeclareScript
    COMMAND ${CMAKE_COMMAND} -DTS_SOURCE_DIR=${CMAKE_SOURCE_DIR} -DTS_WORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/third-party-notices-unparsed
            -DTS_CASE=unparsed -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/ThirdPartyNoticesCheck.cmake)
# CMake wraps the message, so any run of spaces and line breaks may separate the words.
set_tests_properties(ThirdPartyNoticesUnparsedDeclareScript PROPERTIES
    PASS_REGULAR_EXPRESSION "FetchContent_Declare\\(\\)[ \r\n]+calls,[ \r\n]+but[ \r\n]+only")

# SDL's libdecor configure check (#4661): it reads the settings SDL's configure writes, never a generate-time file that a
# fresh tree hasn't made yet, and a missing file fails rather than passing with nothing read. Each case is its own test.
foreach(_ts_case IN ITEMS loaded none missing linked required)
    add_test(NAME SdlLibdecorCheckScript_${_ts_case}
        COMMAND ${CMAKE_COMMAND} -DTS_SOURCE_DIR=${CMAKE_SOURCE_DIR}
                -DTS_WORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/sdl-libdecor-check-${_ts_case} -DTS_CASE=${_ts_case}
                -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/SdlLibdecorCheck.cmake)
endforeach()
unset(_ts_case)
# A failing case passes on its own message; CMake wraps it, so any run of spaces and line breaks may separate the words.
set_tests_properties(SdlLibdecorCheckScript_loaded SdlLibdecorCheckScript_none PROPERTIES
    PASS_REGULAR_EXPRESSION "passed the check")
set_tests_properties(SdlLibdecorCheckScript_missing PROPERTIES
    PASS_REGULAR_EXPRESSION "can.t[ \r\n]+be[ \r\n]+checked")
set_tests_properties(SdlLibdecorCheckScript_linked PROPERTIES
    PASS_REGULAR_EXPRESSION "links[ \r\n]+libdecor[ \r\n]+instead")
set_tests_properties(SdlLibdecorCheckScript_required PROPERTIES
    PASS_REGULAR_EXPRESSION "built[ \r\n]+without[ \r\n]+libdecor")

# SDL's D-Bus configure check (#5369), the same way.
foreach(_ts_case IN ITEMS present absent missing)
    add_test(NAME SdlDbusCheckScript_${_ts_case}
        COMMAND ${CMAKE_COMMAND} -DTS_SOURCE_DIR=${CMAKE_SOURCE_DIR}
                -DTS_WORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/sdl-dbus-check-${_ts_case} -DTS_CASE=${_ts_case}
                -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/SdlDbusCheck.cmake)
endforeach()
unset(_ts_case)
set_tests_properties(SdlDbusCheckScript_present PROPERTIES
    PASS_REGULAR_EXPRESSION "passed the check")
set_tests_properties(SdlDbusCheckScript_absent PROPERTIES
    PASS_REGULAR_EXPRESSION "built[ \r\n]+without[ \r\n]+D-Bus")
set_tests_properties(SdlDbusCheckScript_missing PROPERTIES
    PASS_REGULAR_EXPRESSION "can.t[ \r\n]+be[ \r\n]+checked")

# tools/bench.sh against a stub benchmark binary (#1423, #1424), wherever bash exists. On Windows
# only Git for Windows' bash: a bare `bash` there can be WSL's, which cannot run this checkout.
if(WIN32)
    find_program(TASKSMACK_BASH NAMES bash
        HINTS "$ENV{ProgramFiles}/Git/bin" "$ENV{ProgramW6432}/Git/bin" NO_DEFAULT_PATH)
else()
    find_program(TASKSMACK_BASH NAMES bash)
endif()
if(TASKSMACK_BASH)
    add_test(NAME BenchShScript
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_bench_sh.py)
    # About 25 s idle, but over twenty bench.sh runs, each starting bash, Python and git: on a
    # Windows machine busy with other builds it passed 180 s (#1797). 600 s is headroom for that,
    # not the expected time.
    set_tests_properties(BenchShScript PROPERTIES ENVIRONMENT "TASKSMACK_TEST_BASH=${TASKSMACK_BASH}" TIMEOUT 600)
endif()

# tools/install-local.sh writes its binary path as one escaped desktop-entry Exec argument (#2342).
# The installer is Linux-only, so the test is too.
if(TASKSMACK_BASH AND NOT WIN32)
    add_test(NAME InstallLocalShScript
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_install_local_sh.py)
    set_tests_properties(InstallLocalShScript PROPERTIES ENVIRONMENT "TASKSMACK_TEST_BASH=${TASKSMACK_BASH}" TIMEOUT 120)
endif()

# tools/check-glibc-floor.sh fails a Linux package that needs a newer glibc than the docs promise (#4443), with
# objdump stubbed. release.yml runs it on Linux only, so the test is Linux-only too.
if(TASKSMACK_BASH AND NOT WIN32)
    add_test(NAME CheckGlibcFloorShScript
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_check_glibc_floor_sh.py)
    set_tests_properties(CheckGlibcFloorShScript PROPERTIES ENVIRONMENT "TASKSMACK_TEST_BASH=${TASKSMACK_BASH}" TIMEOUT 60)
endif()

# The "TaskSmack (Administrator)" launcher runs pkexec on the path its polkit action names, with the display
# (#3580). Linux-only files, so the test is too.
if(NOT WIN32)
    add_test(NAME AdministratorLauncherTools
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_administrator_launcher.py)
    set_tests_properties(AdministratorLauncherTools PROPERTIES TIMEOUT 60)
endif()

# Each screenshot the AppStream metainfo links is a PNG the docs site serves, of the size it says (#5005).
if(NOT WIN32)
    add_test(NAME MetainfoScreenshotsTools
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_metainfo_screenshots.py)
    set_tests_properties(MetainfoScreenshotsTools PROPERTIES TIMEOUT 60)
endif()

# The AppStream metadata the Linux packages install (#4460) validates: appstreamcli, offline, on the file CMake
# configured. Reported as skipped where appstreamcli isn't installed (the appstream package); the release's package
# validation always runs it on the installed file.
if(UNIX AND NOT APPLE)
    find_program(TASKSMACK_APPSTREAMCLI NAMES appstreamcli)
    if(TASKSMACK_APPSTREAMCLI)
        add_test(NAME MetainfoValidates
            COMMAND ${TASKSMACK_APPSTREAMCLI} validate --no-net --explain
                    ${CMAKE_BINARY_DIR}/generated/app.tasksmack.TaskSmack.metainfo.xml)
    else()
        add_test(NAME MetainfoValidates COMMAND sh -c "echo 'appstreamcli is not installed'; exit 77")
    endif()
    set_tests_properties(MetainfoValidates PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77)
endif()

# tools/setup-dev.sh stops before rewriting a Windows .venv in a checkout shared with WSL (#2351).
# Sourced with a stub python3.15, so it installs nothing and runs under Git for Windows' bash too.
if(TASKSMACK_BASH)
    add_test(NAME SetupDevShScript
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_setup_dev_sh.py)
    set_tests_properties(SetupDevShScript PROPERTIES ENVIRONMENT "TASKSMACK_TEST_BASH=${TASKSMACK_BASH}" TIMEOUT 120)
endif()

# tools/common.sh's find_python uses a Windows .venv only from a Windows bash, never in WSL (#2411).
# OSTYPE is set per case, so either kind of bash runs every case.
if(TASKSMACK_BASH)
    add_test(NAME CommonShScript
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_common_sh.py)
    set_tests_properties(CommonShScript PROPERTIES ENVIRONMENT "TASKSMACK_TEST_BASH=${TASKSMACK_BASH}" TIMEOUT 120)
endif()

# tools/release-smoke-check.sh fails a binary that doesn't log exactly its release's version (#4456), run on a
# stub TaskSmack. release.yml runs the script on Linux only, so the test is Linux-only too.
if(TASKSMACK_BASH AND NOT WIN32)
    add_test(NAME ReleaseSmokeCheckShScript
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_release_smoke_check_sh.py)
    set_tests_properties(ReleaseSmokeCheckShScript PROPERTIES ENVIRONMENT "TASKSMACK_TEST_BASH=${TASKSMACK_BASH}" TIMEOUT 120)
endif()

# tools/aur-package.sh points packaging/aur at a release (#3488). It edits with GNU sed and runs on Linux only.
if(TASKSMACK_BASH AND NOT WIN32)
    add_test(NAME AurPackageShScript
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_aur_package_sh.py)
    set_tests_properties(AurPackageShScript PROPERTIES ENVIRONMENT "TASKSMACK_TEST_BASH=${TASKSMACK_BASH}" TIMEOUT 60)
endif()

# tools/check-linux-guide-deps.sh compares the user guide's apt line for the .tar.gz with the .deb's Depends (#4450).
# release.yml runs it on Linux only, so the test is Linux-only too.
if(TASKSMACK_BASH AND NOT WIN32)
    add_test(NAME CheckLinuxGuideDepsShScript
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_check_linux_guide_deps_sh.py)
    set_tests_properties(CheckLinuxGuideDepsShScript PROPERTIES ENVIRONMENT "TASKSMACK_TEST_BASH=${TASKSMACK_BASH}" TIMEOUT 60)
endif()

# tools/fetch-previous-linux-release.sh picks the release the Linux upgrade check starts from and verifies its .debs
# (#4459), with gh and cosign stubbed. release.yml runs it on Linux only, so the test is Linux-only too.
if(TASKSMACK_BASH AND NOT WIN32)
    add_test(NAME FetchPreviousLinuxReleaseShScript
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_fetch_previous_linux_release_sh.py)
    set_tests_properties(FetchPreviousLinuxReleaseShScript PROPERTIES ENVIRONMENT "TASKSMACK_TEST_BASH=${TASKSMACK_BASH}" TIMEOUT 60)
endif()

# tools/check-prereqs.sh reads a two-component ccache version, and an unreadable or missing ccache
# (optional) never ends the check before its summary (#2350). The checker is Linux-only, so the
# test is too.
if(TASKSMACK_BASH AND NOT WIN32)
    add_test(NAME CheckPrereqsShScript
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_check_prereqs_sh.py)
    set_tests_properties(CheckPrereqsShScript PROPERTIES ENVIRONMENT "TASKSMACK_TEST_BASH=${TASKSMACK_BASH}" TIMEOUT 120)
endif()

# tools/iwyu.sh names a translation unit IWYU crashed on, and fails outside --report, instead of
# counting it clean (#2666). Stub IWYU binaries; the script and its CI job are Linux-only, so the test is too.
if(TASKSMACK_BASH AND NOT WIN32)
    add_test(NAME IwyuShScript
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_iwyu_sh.py)
    set_tests_properties(IwyuShScript PROPERTIES ENVIRONMENT "TASKSMACK_TEST_BASH=${TASKSMACK_BASH}" TIMEOUT 120)
endif()

# The agent merge gate in tools/agent/ (#4134, #4512): pr-gate.sh, classify-failure.sh and cancel-superseded.sh
# against a fake gh, so nothing reaches GitHub. Bash, and Linux like the agent:WSL lane that runs them.
if(TASKSMACK_BASH AND NOT WIN32)
    add_test(NAME AgentGateShScript
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_agent_gate_sh.py)
    set_tests_properties(AgentGateShScript PROPERTIES ENVIRONMENT "TASKSMACK_TEST_BASH=${TASKSMACK_BASH}" TIMEOUT 120)
endif()

# tools/check-guidance-sync.py: the review checklist copies, CLAUDE.md's import of AGENTS.md, and AGENTS.md's link to
# the agent lanes' working rules (#2246, #4134).
add_test(NAME CheckGuidanceSyncScript
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_check_guidance_sync.py)
set_tests_properties(CheckGuidanceSyncScript PROPERTIES TIMEOUT 60)

# tools/prune-artifacts.py, artifact-prune.yml's nightly selection (#4617): the newest copy of a name on its branch,
# anything under 6 hours old, and the benchmark and dashboard artifacts are kept.
add_test(NAME PruneArtifactsScript
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_prune_artifacts.py)
set_tests_properties(PruneArtifactsScript PROPERTIES TIMEOUT 60)

# tools/md-link-audit.sh, the docs-hygiene link check: code spans and fenced blocks aren't links (#3001), and
# a root-absolute link under docs/ resolves from docs/ (#2953). Linux, as its CI job is.
if(TASKSMACK_BASH AND NOT WIN32)
    add_test(NAME MdLinkAuditScript
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_md_link_audit.py)
    set_tests_properties(MdLinkAuditScript PROPERTIES ENVIRONMENT "TASKSMACK_TEST_BASH=${TASKSMACK_BASH}" TIMEOUT 60)
endif()
# Its Windows twin, tools/md-link-audit.ps1, through the same cases, plus the checkout itself with no broken
# link: it resolved docs/'s root-absolute links against the repository root (#3529). It starts pwsh, so it
# takes its turn with the PowerShell script tests (#2054) and gets their second attempt on windows-11-arm.
if(WIN32 AND TASKSMACK_PWSH)
    add_test(NAME MdLinkAuditPs1Script
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_md_link_audit.py MdLinkAuditPs1Test)
    set_tests_properties(MdLinkAuditPs1Script PROPERTIES ENVIRONMENT "TASKSMACK_TEST_PWSH=${TASKSMACK_PWSH}"
        RESOURCE_LOCK pwsh-script-tests LABELS pwsh-script TIMEOUT 120)
endif()

# tools/resize-perf-summary.awk, measure-idle.sh's ResizePerf summary reader: a window that drew no frame
# (minimized) is left out of the frame and loop figures, n/a when none drew one (#3210). Canned log lines
# through bash's awk, so it runs under Git for Windows' bash too.
if(TASKSMACK_BASH)
    add_test(NAME ResizePerfSummaryAwkScript
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_resize_perf_summary_awk.py)
    set_tests_properties(ResizePerfSummaryAwkScript PROPERTIES ENVIRONMENT "TASKSMACK_TEST_BASH=${TASKSMACK_BASH}" TIMEOUT 60)
endif()

# tools/pidstat-threads.awk, measure-idle.sh's reader of pidstat's averages, whether or not this sysstat repeats the
# column names above them. Canned output through bash's awk, as above.
if(TASKSMACK_BASH)
    add_test(NAME PidstatThreadsAwkScript
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_pidstat_threads_awk.py)
    set_tests_properties(PidstatThreadsAwkScript PROPERTIES ENVIRONMENT "TASKSMACK_TEST_BASH=${TASKSMACK_BASH}" TIMEOUT 60)
endif()

# tools/idle-sample.py, measure-idle.sh's per-phase /proc sampler: wake-ups, memory, the compositor and the
# machine load under measure-idle.ps1's field names (#3729). Canned /proc text and a fake /proc tree; it reads
# Linux's /proc layout and SC_CLK_TCK, so the test is Linux-only.
if(NOT WIN32)
    add_test(NAME IdleSampleScript COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_idle_sample.py)
    set_tests_properties(IdleSampleScript PROPERTIES TIMEOUT 60)
endif()

# tools/docs-sri.py: the docs site's jsDelivr pins carry SRI hashes matching docs/cdn-integrity.json (#3167).
# Pure Python and offline, so on every platform.
add_test(NAME DocsSriScript COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_docs_sri.py)
set_tests_properties(DocsSriScript PROPERTIES TIMEOUT 60)

# tools/cpp-deps-sbom.py: the source SBOM and the OSV gate list every FetchContent_Declare() pin, at its commit,
# with its licence, and a pin missing from the SBOM fails (#4438). Pure Python and offline (OSV is a fake), so on
# every platform.
add_test(NAME CppDepsSbomScript COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_cpp_deps_sbom.py)
set_tests_properties(CppDepsSbomScript PROPERTIES TIMEOUT 60)

# The NSIS uninstaller's start-at-sign-in step (#3093 part 2), cmake/CPackProjectConfig.cmake.in: it deletes
# the HKCU Run value only when it starts this installation's TaskSmack.exe. Pure Python, on every platform.
add_test(NAME NsisRunUninstallScript COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_nsis_run_uninstall.py)
set_tests_properties(NsisRunUninstallScript PROPERTIES TIMEOUT 60)

# The Clang floor (#4352): cmake/CompilerOptions.cmake's TASKSMACK_MIN_CLANG_VERSION equals check-prereqs.ps1's and
# .sh's MIN_CLANG_VERSION, and the configure error names each platform's setup and check scripts. Pure Python.
add_test(NAME ClangFloorScript COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_clang_floor.py)

# The NSIS installer's upgrade step (#3276), cmake/CPackProjectConfig.cmake.in: it runs the old uninstaller with
# /TASKSMACK_UPGRADE when it installs to the same folder, and the two steps above then keep their values; run
# against fakes, through those steps' interpreters. It also gates the old uninstaller on its folder being admin-only
# or the file validly signed (#4444) and keeps an upgrade in its folder (#4445), and on Windows runs
# cmake/nsis/TaskSmackUninstallerTrust.ps1 on temporary folders. Pure Python, no install, no elevation, no makensis.
add_test(NAME NsisUpgradeStep COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_nsis_upgrade.py)
set_tests_properties(NsisUpgradeStep PROPERTIES TIMEOUT 180)

# The uninstaller's "also remove my settings" lines (#4115), run against fakes: the box, /REMOVESETTINGS, upgrades and
# moves, and a TaskSmack.exe that isn't safe to run or refuses. Pure Python, on every platform, no makensis.
add_test(NAME NsisRemoveSettings COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_nsis_remove_settings.py)
set_tests_properties(NsisRemoveSettings PROPERTIES TIMEOUT 60)

# The installer's Installed apps entry has its folder, size and silent uninstall command (#4455). Pure Python, on every
# platform, no makensis.
add_test(NAME NsisArpEntry COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_nsis_arp.py)
set_tests_properties(NsisArpEntry PROPERTIES TIMEOUT 60)

# The installer is a Unicode NSIS target and has no Add-to-PATH option (#4300): CPACK_NSIS_DEFINES starts with
# `Unicode true` and CPACK_NSIS_MODIFY_PATH is gone. Pure Python, on every platform.
add_test(NAME NsisUnicodeScript COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_nsis_unicode.py)
set_tests_properties(NsisUnicodeScript PROPERTIES TIMEOUT 60)

# The installer and the uninstaller stop, before they change anything, while TaskSmack.exe or TaskSmackHelper.exe
# runs (#4436): TaskSmackInUseCheck, run against a fake folder, and where both call it. Pure Python, on every platform.
add_test(NAME NsisInUseCheck COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_nsis_in_use.py)
set_tests_properties(NsisInUseCheck PROPERTIES TIMEOUT 60)

# Only the windows-arm64 installer refuses to run on x64 Windows (#4446): cmake/CPackProjectConfig.cmake.in is configured
# and read as CPack does, per system name, and the x64 installer has no such check. Pure Python plus cmake, no makensis.
add_test(NAME NsisArchGuard COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_nsis_arch.py)
set_tests_properties(NsisArchGuard PROPERTIES TIMEOUT 120)

# tools/profile-heap.sh refuses a --bench-filter that matches no benchmark before starting heaptrack (#2987).
# Stub binaries; the script is Linux-only, so the test is too.
if(TASKSMACK_BASH AND NOT WIN32)
    add_test(NAME ProfileHeapShScript
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_profile_heap_sh.py)
    set_tests_properties(ProfileHeapShScript PROPERTIES ENVIRONMENT "TASKSMACK_TEST_BASH=${TASKSMACK_BASH}" TIMEOUT 120)
endif()

# tools/profile-perf.sh's bench mode and option checks: its defaults (#4222, #4223), the call-graph mode
# (#4210), a failed capture (#4211) and each mode refusing the other's options (#4212). A stub perf and stub
# benchmarks; the script is Linux-only, so the test is too.
if(TASKSMACK_BASH AND NOT WIN32)
    add_test(NAME ProfilePerfShScript
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_profile_perf_sh.py)
    set_tests_properties(ProfilePerfShScript PROPERTIES ENVIRONMENT "TASKSMACK_TEST_BASH=${TASKSMACK_BASH}" TIMEOUT 120)
endif()

# tools/pgo.sh's help exits 0 and an unknown action 1 (#4216), and it takes llvm-profdata from LLVM 23 only (#4226);
# nothing is built. Linux-only.
if(TASKSMACK_BASH AND NOT WIN32)
    add_test(NAME PgoShScript
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_pgo_sh.py)
    set_tests_properties(PgoShScript PROPERTIES ENVIRONMENT "TASKSMACK_TEST_BASH=${TASKSMACK_BASH}" TIMEOUT 60)
endif()

# tools/analyze-perf.sh fails, rather than summarizing, when every TaskSmack function it sampled is an
# unresolved address (#2977). A stub perf; the script is Linux-only, so the test is too.
if(TASKSMACK_BASH AND NOT WIN32)
    add_test(NAME AnalyzePerfShScript
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_analyze_perf_sh.py)
    set_tests_properties(AnalyzePerfShScript PROPERTIES ENVIRONMENT "TASKSMACK_TEST_BASH=${TASKSMACK_BASH}" TIMEOUT 120)
endif()

# tools/merge-profraw.sh, coverage.sh's merge step, skips an unreadable profile and names it, failing only when none
# can be merged (#4080). A stub llvm-profdata; coverage.sh is Linux-only, so the test is too.
if(TASKSMACK_BASH AND NOT WIN32)
    add_test(NAME MergeProfrawShScript
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_merge_profraw_sh.py)
    set_tests_properties(MergeProfrawShScript PROPERTIES ENVIRONMENT "TASKSMACK_TEST_BASH=${TASKSMACK_BASH}" TIMEOUT 60)
endif()

# tools/check-benchmark-regression.py gates CI on benchmark regressions; Python3_EXECUTABLE is
# already required (GLAD generation, cmake/Dependencies.cmake).
add_test(NAME BenchmarkRegressionGateScript
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_check_benchmark_regression.py)

# tools/merge-benchmark-baselines.py builds the CI baseline from captures on several runner classes (#3395).
add_test(NAME MergeBenchmarkBaselinesScript
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_merge_benchmark_baselines.py)

# The committed perf-data/ baselines against the BENCHMARK(...) registrations, split by platform as
# benchmarks/CMakeLists.txt builds them: no baseline name may be unregistered, and each baseline covers at
# least 90% of its platform's benchmarks (#4207).
add_test(NAME BenchmarkBaselinesScript
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_benchmark_baselines.py)

# tools/bench-across-launches.py re-measures the benchmarks the CI gate flagged in separate launches, and the gate
# checks the median across them (#3476).
add_test(NAME BenchAcrossLaunchesScript
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_bench_across_launches.py)

# tools/docs-site-smoke.py's local server (#4528): the docs folder at /tasksmack/, with no symlink (which needed a
# privilege on Windows); a stub stands in for Playwright.
add_test(NAME DocsSiteSmokeServerScript
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_docs_site_smoke.py)

# tools/check-no-reverts.py, the revert guard (#3986, after #3972): a change whose diff undoes a recent merge is
# found, on scratch git repositories. Like TidyChangedFilesScript's below, each git process is far slower on a loaded
# Windows runner: main's ARM64 runs took 20 s, then 30 s, then hit ctest's 60 s default (#5026). 600 s keeps it clear.
add_test(NAME CheckNoRevertsScript
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_check_no_reverts.py)
set_tests_properties(CheckNoRevertsScript PROPERTIES TIMEOUT 600)

# tools/tidy-changed-files.py picks the PR clang-tidy jobs' translation units (#1406, #1626). The tests
# build throwaway git repositories (about 10 s idle). On a loaded Windows machine each git process is
# far slower and the run neared 180 s (#1797); 600 s keeps it clear of that and of the CI --timeout.
add_test(NAME TidyChangedFilesScript
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_tidy_changed_files.py)
set_tests_properties(TidyChangedFilesScript PROPERTIES TIMEOUT 600)

# tools/tidy-cache.py keys the clang-tidy jobs' per-file result cache (#1785).
add_test(NAME TidyCacheScript
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_tidy_cache.py)

# tools/tidy-findings.py writes the clang-tidy jobs' summary, including the result-cache line (#3101).
add_test(NAME TidyFindingsScript
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_tidy_findings.py)

# The NSIS uninstaller's Replace Task Manager step (cmake/CPackProjectConfig.cmake.in, #3072), run against a
# fake registry: it removes only a TaskSmack's taskmgr.exe IFEO Debugger, and the key only when TaskSmack made it.
add_test(NAME NsisIfeoUninstallStep
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_nsis_ifeo_uninstall.py)

# tools/ui-compare.sh's argument checks (#4213) and dependency seeding (#4214): sourced, on fixture trees and
# throwaway git repositories; nothing is built. The script is Linux-only, so the test is too.
if(TASKSMACK_BASH AND NOT WIN32)
    add_test(NAME UiCompareShScript
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_ui_compare_sh.py)
    set_tests_properties(UiCompareShScript PROPERTIES ENVIRONMENT "TASKSMACK_TEST_BASH=${TASKSMACK_BASH}" TIMEOUT 60)
endif()

# tools/ui-compare-report.py turns two refs' UI scenario frames into the ui-compare.sh report (#2712).
add_test(NAME UiCompareReportScript
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_ui_compare_report.py)

# tools/ninja-build-profile.py, the build-profile summary CI appends to a job's summary (#1875, #4226).
add_test(NAME NinjaBuildProfileScript
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_ninja_build_profile.py)

# tools/merge-gtest-results.py folds the per-suite entries' gtest reports into CI's JUnit report (#1871).
add_test(NAME MergeGtestResultsScript
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_merge_gtest_results.py)

# tools/allocation-hook-summary.py reports which tests ran with the allocation-failure hook armed (#3342).
add_test(NAME AllocationHookSummaryScript
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_allocation_hook_summary.py)

# tools/coverage-mismatches.py explains tools/coverage.sh's "functions have mismatched data" warning (#1544).
add_test(NAME CoverageMismatchesScript
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_coverage_mismatches.py)

# tools/lcov-exclude.py leaves the lines no test can run out of the Linux LCOV report (#2039, #3221).
add_test(NAME LcovExcludeScript
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_lcov_exclude.py)

# tools/check-cache-prune-triggers.py keeps cache-prune.yml's workflow_run list complete (#2410).
add_test(NAME CheckCachePruneTriggersScript
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_check_cache_prune_triggers.py)

# Heavy Checks' push-scope must cover everything benchmarks/*.cpp includes, and the build settings (#4195).
add_test(NAME HeavyChecksPushScopeScript
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_heavy_checks_push_scope.py)

# tools/release-dashboard.py works out the Release Command Center's data from what the GitHub API returned, and
# its output for a made-up repository is the fixture docs/release/ is tested against (#4524).
add_test(NAME ReleaseDashboardScript
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_release_dashboard.py)

# tools/compose-release-notes.py writes a release's notes over release.yml's placeholder (#3144).
add_test(NAME ComposeReleaseNotesScript
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_compose_release_notes.py)

# tests/App/fixtures/config-v0.8.0.expected.txt, the one list of settings an upgrade must keep, stays well
# formed and equal to the fixture, and the release checks that read it keep no list of their own (#3831).
add_test(NAME UpgradeSettingsList
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_upgrade_settings_list.py)

# tests/fuzz/seed-hex.py: fuzz seeds that start with MZ are kept as hex and decoded byte for byte (#4847).
add_test(NAME FuzzSeedHexScript
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_fuzz_seed_hex.py)
set_tests_properties(FuzzSeedHexScript PROPERTIES TIMEOUT 60)

# tools/check-cflite-paths.py keeps the ClusterFuzzLite baseline build's paths equal to PR fuzzing's (#2533).
add_test(NAME CheckCflitePathsScript
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_check_cflite_paths.py)

# tools/arm64-paths.py decides from the labeler's `ci:arm64` globs whether a change runs ARM64 CI (#3930).
add_test(NAME Arm64PathsScript
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_arm64_paths.py)

# tools/check-arm64-catch-returns.py finds the catch blocks clang miscompiles for Windows ARM64 (#5047).
add_test(NAME CheckArm64CatchReturnsScript
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_check_arm64_catch_returns.py)

# tools/check-dll-loads.py keeps src/ from loading a DLL by bare name (#2530).
add_test(NAME CheckDllLoadsScript
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_check_dll_loads.py)

# tools/check-utf8.py refuses text that isn't UTF-8 or was encoded twice (#1648, #2529).
add_test(NAME CheckUtf8Script
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_check_utf8.py)
add_test(NAME CheckDisabledNolintScript
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_check_disabled_nolint.py)

# README.md and the user guide give the count of assets/themes/*.toml; the WinGet description gives none (#4465).
add_test(NAME ThemeCountScript
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_theme_count.py)

# src/main.cpp enables SeDebugPrivilege on Windows before the Application and its probes exist (#2128).
add_test(NAME StartupWiringScript
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_startup_wiring.py)

# The run: scripts of renovate.yml's dry-run choice (#2527), sanitizers.yml's job summary (#2532),
# main-health.yml's per-job check (#2313), release.yml's Windows digest comparison (#2952),
# codeql.yml's src/ filter (#2992), changelog.yml's release notes (#3144) and heavy-checks.yml's re-measurement of
# flagged benchmarks across launches (#3476), read from the workflows and run with bash (pwsh for release.yml's)
# against stubs and fixtures (#2478). The Main Health and CodeQL cases also need jq on bash's PATH, and
# the release.yml cases pwsh on PATH; each is skipped without.
if(TASKSMACK_BASH)
    # setup-llvm's cache-key and install cases (#3635) run install-llvm.sh dozens of times and have their own
    # entry (#3643), as do Heavy Checks' benchmark-gate cases (#3709), which run its steps' bash launches
    # dozens of times: together with the rest they outran the 120 s timeout on the slow bash spawns of the
    # windows-11-arm runner. They grew back to 114-120 s there (#4770), so release.yml's cases (the ones that
    # start pwsh) and the release dashboard's have entries of their own too. By 2026-12-10 the rest took
    # 107-111 s there and timed out twice (#4946), so main-health.yml's cases have one as well, and so do Heavy
    # Checks' push-scope cases and release.yml's draft-digest cases, which started about 60% of its processes.
    # WorkflowRunStepsScript runs everything else.
    add_test(NAME WorkflowRunStepsScript
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_workflow_run_steps.py --skip-setup-llvm
                --skip-benchmark-gate --skip-release --skip-release-dashboard --skip-main-health --skip-push-scope
                --skip-release-draft)
    set_tests_properties(WorkflowRunStepsScript PROPERTIES
        ENVIRONMENT "TASKSMACK_TEST_BASH=${TASKSMACK_BASH}"
        TIMEOUT 120)
    add_test(NAME ReleaseWorkflowStepsScript
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_workflow_run_steps.py --only-release)
    set_tests_properties(ReleaseWorkflowStepsScript PROPERTIES
        ENVIRONMENT "TASKSMACK_TEST_BASH=${TASKSMACK_BASH}"
        # The release.yml cases start pwsh (#2964), so it takes its turn with the pwsh script tests
        # (#2054) and gets their second attempt on windows-11-arm (#2832, #2991).
        RESOURCE_LOCK pwsh-script-tests
        LABELS pwsh-script
        TIMEOUT 120)
    add_test(NAME ReleaseDashboardStepsScript
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_workflow_run_steps.py --only-release-dashboard)
    set_tests_properties(ReleaseDashboardStepsScript PROPERTIES
        ENVIRONMENT "TASKSMACK_TEST_BASH=${TASKSMACK_BASH}"
        TIMEOUT 120)
    add_test(NAME SetupLlvmInstallScript
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_workflow_run_steps.py --only-setup-llvm)
    set_tests_properties(SetupLlvmInstallScript PROPERTIES
        ENVIRONMENT "TASKSMACK_TEST_BASH=${TASKSMACK_BASH}"
        TIMEOUT 120)
    add_test(NAME MainHealthStepsScript
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_workflow_run_steps.py --only-main-health)
    set_tests_properties(MainHealthStepsScript PROPERTIES
        ENVIRONMENT "TASKSMACK_TEST_BASH=${TASKSMACK_BASH}"
        TIMEOUT 120)
    add_test(NAME BenchmarkGateStepsScript
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_workflow_run_steps.py --only-benchmark-gate)
    set_tests_properties(BenchmarkGateStepsScript PROPERTIES
        ENVIRONMENT "TASKSMACK_TEST_BASH=${TASKSMACK_BASH}"
        TIMEOUT 120)
    add_test(NAME HeavyChecksPushScopeStepsScript
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_workflow_run_steps.py --only-push-scope)
    set_tests_properties(HeavyChecksPushScopeStepsScript PROPERTIES
        ENVIRONMENT "TASKSMACK_TEST_BASH=${TASKSMACK_BASH}"
        TIMEOUT 120)
    add_test(NAME ReleaseDraftDigestStepsScript
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_workflow_run_steps.py --only-release-draft)
    set_tests_properties(ReleaseDraftDigestStepsScript PROPERTIES
        ENVIRONMENT "TASKSMACK_TEST_BASH=${TASKSMACK_BASH}"
        TIMEOUT 120)
endif()

# tools/ci-change-classifier.py picks the C++ jobs a pull request needs (#3104): its table of paths, its
# allowlist rules, and ci.yml's classify and CI Success steps run with bash on throwaway merge commits and
# job results. The step cases need bash and are skipped without it. They build git repositories, about 50 s
# on an idle Windows machine; 300 s is headroom for a busy one (#1797).
add_test(NAME CiChangeClassifierScript
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_ci_change_classifier.py)
set_tests_properties(CiChangeClassifierScript PROPERTIES TIMEOUT 300)
if(TASKSMACK_BASH)
    set_tests_properties(CiChangeClassifierScript PROPERTIES ENVIRONMENT "TASKSMACK_TEST_BASH=${TASKSMACK_BASH}")
endif()

# tools/cache-prune-stale.py picks the superseded cache entries cache-prune.yml deletes (#1583, #2528).
add_test(NAME CachePruneStaleScript
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_cache_prune_stale.py)

# setup-llvm's backup of the pinned LLVM .debs, restored when an evicted cache entry misses (#4982). The
# script runs only on Linux runners, so the test is Linux-only: it runs it under bash with a fake gh, and
# needs jq (as gh --jq does).
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_test(NAME LlvmDebsBackupScript
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_llvm_debs_backup.py)
endif()

# cmake/ReproducibleTarball.cmake makes the Linux .tar.gz byte-reproducible (#2636). It needs GNU
# tar, so the test is Linux-only, like the script's use.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_test(NAME ReproducibleTarballScript
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_reproducible_tarball.py)
    set_tests_properties(ReproducibleTarballScript PROPERTIES
        # The project config CPack reads (cmake/Packaging.cmake), to check it hands the TGZ to the script.
        ENVIRONMENT "TASKSMACK_TEST_CMAKE=${CMAKE_COMMAND};TASKSMACK_TEST_CPACK_CONFIG=${CMAKE_BINARY_DIR}/CPackProjectConfig.cmake"
        TIMEOUT 120)
endif()

# The short Python script tests (under 6 s each, even with every script test running at once) get
# their own limit too, so a busy runner can't trip the CI steps' 60 s --timeout on them (#2054).
set_tests_properties(BenchmarkRegressionGateScript TidyCacheScript TidyFindingsScript MergeGtestResultsScript
    CoverageMismatchesScript LcovExcludeScript CheckCachePruneTriggersScript CheckDllLoadsScript CheckArm64CatchReturnsScript CachePruneStaleScript CheckUtf8Script
    StartupWiringScript CheckDisabledNolintScript PROPERTIES TIMEOUT 120)

# Test sources. Every list is defined on every platform, so the registration check below can see
# all of them; the platform branch then picks its own.
set(COMMON_TEST_SOURCES
    test_main.cpp
    Benchmarks/test_AllocationCounter.cpp
    Benchmarks/test_ProcessTreeFixture.cpp
    Core/test_Application.cpp
    Core/test_ConfigDirOverride.cpp
    Core/test_ReadWholeFile.cpp  # a read that fails part-way is a failure, not the end of the file (#4652)
    Core/test_EnvUtils.cpp
    Core/test_FramebufferCapture.cpp
    Core/test_GraphicsReset.cpp
    Core/test_LibcxxHardening.cpp # the app's libc++ checks in the tests too (#3900)
    Core/test_LocaleSetup.cpp
    Core/test_ApplicationEvents.cpp
    Core/test_Event.cpp
    Core/test_Layer.cpp
    Core/test_OpenGLRequirement.cpp
    Core/test_PathService.cpp
    Core/test_SaveFileDialog.cpp
    Core/test_SwapInterval.cpp # the swap interval set only on a change (#3511)
    Core/test_VideoBackend.cpp
    Core/test_Window.cpp
    Core/test_WindowEventRouting.cpp
    Core/test_WindowEvents.cpp
    Core/test_WindowGeometry.cpp
    Core/test_WindowVisibility.cpp
    Core/test_FrameLoopState.cpp # run()'s loop phases, each on its own (#3791)
    Core/test_FrameWake.cpp # the publication wake and a static frame's wait (#3156)
    Core/test_IdleWaitTimer.cpp # the idle wait's high-resolution wake on Windows (#3712)
    Domain/test_History.cpp
    Domain/test_SharedHistory.cpp
    Domain/test_ProcessConnections.cpp
    Domain/test_ProcessSecurity.cpp
    Domain/test_ProcessMemoryMap.cpp  # a memory map's totals by kind and file (#3089)
    Domain/test_BatteryTime.cpp # the shared validity check for a computed battery time (#5315)
    Domain/test_Numeric.cpp
    Domain/test_SingleLineText.cpp
    Domain/test_Utf8Sanitize.cpp
    Domain/test_DisplayText.cpp  # display text for raw OS bytes (#4328)
    Domain/test_AccountName.cpp # a process owner's DOMAIN\user, written and matched (#3328)
    Domain/test_ProcessEnergyAttribution.cpp
    Domain/test_ProcessModel.cpp  # split by feature (#3850): the helpers are in ProcessModelTestSupport.h
    Domain/test_ProcessModelRates.cpp
    Domain/test_ProcessModelHistoryAndGpu.cpp
    Domain/test_ProcessModelPassthrough.cpp
    Domain/test_ProcessRowHistory.cpp
    Domain/test_SocketTrafficAccumulator.cpp
    Domain/test_GPUModel.cpp
    Domain/test_ProcessStatus.cpp
    Domain/test_ProcessState.cpp
    Domain/test_SystemModel.cpp
    Domain/AllocationFailureHook.cpp
    Domain/test_SystemModelAllocationFailure.cpp
    Domain/test_GPUModelAllocationFailure.cpp
    Domain/test_SensorModelAllocationFailure.cpp # SensorModel under allocation failure (#3342)
    Domain/test_SnapshotModelsAllocationFailure.cpp # Service, Startup and Users models under allocation failure (#3342)
    Domain/test_ConnectionsModelAllocationFailure.cpp # ConnectionsModel under allocation failure (#3400)
    Domain/test_ProcessModelAllocationFailure.cpp
    Domain/test_StorageModel.cpp
    Domain/test_AlertMonitor.cpp  # the alerts the user set, and the session's list (#3078)
    Domain/test_AlertTaps.cpp  # what each sampler hands the alerts (#3078)
    Domain/test_OneCoreCpuWindow.cpp  # a process's CPU as a share of one core (#5302)
    Domain/test_AlertWatch.cpp  # when an alert starts and ends (#3078)
    Domain/test_StartupModel.cpp
    Domain/test_StartupImpact.cpp  # the Startup impact rating and its thresholds (#3073)
    Domain/test_SensorModel.cpp
    Domain/test_SensorHomes.cpp # each sensor's home tab (#4876)
    Domain/test_SystemInfoModel.cpp
    Domain/test_CrashHistory.cpp
    Domain/test_UpdateCheck.cpp # the update check's versions, reply reader and schedule (#3093)
    Domain/test_VirusTotal.cpp # Look up on VirusTotal's request, reply reader and result line (#3094)
    Domain/test_StartAtLogin.cpp # start at sign-in: the entry's text and what it means for this copy (#3093 part 2)
    Domain/test_StorageModelAllocationFailure.cpp
    Domain/test_ServiceModel.cpp
    Domain/test_ProcessServices.cpp
    Domain/test_BackgroundSampler.cpp
    Domain/test_TimingHistogram.cpp
    Domain/test_SamplerTimingBoard.cpp
    Domain/test_PriorityConfig.cpp
    Domain/test_SamplingConfig.cpp
    Domain/test_HistorySeries.cpp
    Domain/test_LruMap.cpp
    Domain/test_ScopeFail.cpp # runs a cleanup only when an exception leaves the scope (#4518)
    Domain/test_Worker.cpp # the background worker primitive (#3343)
    Domain/test_KeyedLookup.cpp # a lookup made once per key on a worker of its own (#3718)
    Domain/test_DrainTrigger.cpp # the drain worker KeyedLookup and ProcessIconCache share (#3790)
    Domain/test_RateTracker.cpp # rates by acquisition time, keyed on identity (#3344)
    Domain/test_PidIndex.cpp
    Domain/test_ProcessGeneration.cpp # rows, PID index and tree published together (#3345)
    Domain/test_ProcessIconCache.cpp
    # Linux desktop-entry icon lookup (#1800): pure std::filesystem, run on every platform
    Platform/test_DesktopEntryIcons.cpp
    UI/test_ChartWidgets.cpp
    UI/test_Clipboard.cpp
    UI/test_ChartGridLayout.cpp
    UI/test_HistoryPlotHeight.cpp
    UI/test_FillPlotLayout.cpp
    UI/test_ChartGeometryBudget.cpp
    # The chart caches that keep per-publication work out of the frames between samples (#843)
    UI/test_ChartFrameCaches.cpp
    UI/test_NowBarsRender.cpp
    # ImPlot lines sample ImGui's baked line texture (#2744)
    UI/test_PlotLineTexture.cpp
    # Chart fills draw at their colour's alpha, FillAlpha applied once (ImPlot v1.1, #3166)
    UI/test_PlotShadedFill.cpp
    UI/test_ChartWidgetsEdgeCases.cpp
    UI/test_HistoryCsv.cpp
    UI/test_HistoryChartCsvRender.cpp
    UI/test_EmptyState.cpp
    UI/test_Format.cpp
    UI/test_SourceEncoding.cpp
    UI/test_RenderMetrics.cpp
    UI/test_RenderMetricsOverlay.cpp
    UI/test_RateAxis.cpp
    UI/test_InlineText.cpp
    UI/test_CellText.cpp
    UI/test_LabelledText.cpp # a label and a value from outside, drawn whole past ImGui's 3 KB buffer (#4306)
    UI/test_BundledThemes.cpp
    UI/test_ColorContrast.cpp
    UI/test_ColorDifference.cpp
    UI/test_StyleScale.cpp
    UI/test_DialogMetrics.cpp
    UI/test_ModalPopupState.cpp # one popup open/dismiss state for the row-action dialogs (#4384)
    UI/test_ChromeLayout.cpp
    UI/test_ChromeWidgets.cpp
    UI/test_VerticalBar.cpp  # drawVerticalBarWithValue's text and tooltip (#1891)
    UI/test_LineLayout.cpp
    UI/test_SeriesLabelAlignment.cpp
    UI/test_IconEncoding.cpp
    App/test_AccessChoice.cpp  # Standard or Administrator: the notice decision and wording (#2728)
    App/test_DialogGeometry.cpp
    UI/test_ThemeCatalog.cpp
    UI/test_FormatProperties.cpp
    UI/test_ThemeLoader.cpp
    UI/test_AssetPath.cpp
    UI/test_ThemeHeader.cpp
    UI/test_FontPointSize.cpp # the Font size setting as a point size, and the named sizes it replaced (#3375)
    UI/test_WidgetsHeader.cpp
    UI/test_IconLoader.cpp
    UI/test_IconTextureCache.cpp
    App/test_ProcessIconView.cpp
    App/test_StartupServicesIcons.cpp
    UI/test_DpiScale.cpp
    UI/test_ImGuiTimers.cpp # the frames ImGui's own timers need on a static tab (#3156)
    UI/test_FontFileCache.cpp
    UI/test_TabularDigits.cpp
    App/test_ProcessColumnConfig.cpp
    App/test_ProcessSortUtils.cpp
    App/test_ProcessLookup.cpp # Open file location and Search online (#3064)
    App/test_RunTask.cpp # Run new task (#3065)
    App/test_ProcessPins.cpp # pinned processes (#3061)
    App/test_Connections.cpp # the Connections tab (#3066)
    App/test_UserSessions.cpp # the signed-in sessions: model, actions and feed (#3076, #3377)
    App/test_UserGrouping.cpp # account matching for Group: User (#3377)
    Domain/test_HandleSearch.cpp # Find handles (#3067)
    App/test_ProcessGrouping.cpp # Group by (#3068)
    App/test_ProcessTreeFlatten.cpp
    App/test_ProcessTreeIndent.cpp
    App/test_ProcessTableFlags.cpp
    App/test_ProcessTableLayout.cpp
    App/test_ProcessTableSettings.cpp
    App/test_ProcessTableSettingsRoundTrip.cpp
    App/test_ProcessDetailsLayout.cpp
    App/test_GpuClockReference.cpp
    App/test_GpuSeriesScale.cpp
    App/test_GpuSectionEmptyState.cpp
    App/test_GpuSectionDrawList.cpp
    App/test_ProcessRowFormat.cpp
    App/test_ProcessColumnAvailability.cpp
    App/test_ProcessStateColor.cpp
    App/test_ProcessTypeColor.cpp
    App/test_ProcessSignatureText.cpp # the Signature column's and row's colours and words (#3070)
    App/test_ProcessArchitectureNote.cpp
    App/test_ProcessCellWidths.cpp
    App/test_ProcessFilterCache.cpp
    App/test_ProcessDisplayFreeze.cpp
    App/test_CpuCoreGridIds.cpp
    App/test_CpuCoreKinds.cpp
    App/test_ProcessRowMeter.cpp
    App/test_ProcessRowSelection.cpp
    App/test_CpuSummaryText.cpp
    App/test_CpuDetailsText.cpp
    App/test_CpuDetailsBlockRender.cpp
    App/test_NumaNodesText.cpp
    App/test_BatteryDetails.cpp
    Platform/test_CgroupContainer.cpp
    Platform/test_CgroupService.cpp
    Platform/test_CgroupProcessType.cpp # the Linux Type column (#3430)
    Platform/test_ElfArchitecture.cpp
    Platform/test_ProcessArchitecture.cpp
    Platform/test_CgroupFreezerPath.cpp
    Platform/test_CpuDetails.cpp
    Platform/test_LinuxCpuDetails.cpp
    Platform/test_LinuxOsInfo.cpp
    Platform/test_NetworkdLinkJson.cpp
    Platform/test_DnsMessage.cpp
    Platform/test_PublicIpLookup.cpp  # what either OS's public IP lookup does with a reply (#3117)
    Platform/test_Sha256.cpp  # SHA-256 for Look up on VirusTotal (#3094)
    Platform/test_PeImageMatch.cpp  # a running image compared with its file: Herpaderping (#4022)
    Platform/test_PlatformInterfaceDefaults.cpp  # the Platform interfaces' default methods (#3374)
    Platform/test_HttpsRequestRules.cpp  # what every platform's HTTPS client refuses to send (#3870)
    Platform/test_LinuxDiskSmart.cpp
    Platform/test_SmbiosParser.cpp
    Platform/test_PartitionTable.cpp
    Platform/test_GraphicsInfo.cpp
    Platform/test_VulkanInfo.cpp
    Platform/test_DevicesInfo.cpp
    Platform/test_DriversInfo.cpp
    Platform/test_CrashesInfo.cpp
    Platform/test_WindowsSystemInfoReaders.cpp
    Platform/test_StartupImpact.cpp  # a startup entry's share of a sign-in measurement (#3073)
    Platform/test_ProcMapsParser.cpp
    Platform/test_SmapsRollupParser.cpp
    Platform/test_SmapsParser.cpp  # /proc/[pid]/smaps as a memory map (#3089)
    Platform/test_ProcFdParser.cpp
    Platform/test_ProcStatusSecurityParser.cpp
    Platform/test_ProcessIdentity.cpp
    Platform/test_SchedPolicy.cpp # scheduling policy labels and order (#3086)
    Platform/test_ProcessName.cpp
    Platform/test_ProcessEnvironment.cpp
    Platform/test_CpuAffinity.cpp
    Platform/test_AsciiTrim.cpp
    Platform/test_AsciiCase.cpp
    Platform/test_Utf8CaseFold.cpp
    Platform/test_BatteryCapacity.cpp
    Platform/test_BrokerProtocol.cpp
    Platform/test_BrokerSessionRules.cpp  # each request kind's category trait (#3783)
    Platform/test_BrokeredReader.cpp  # each read kind's BrokeredReader traits (#3782)
    Platform/test_TaskManagerReplacement.cpp  # Replace Task Manager's paths, state machine and service (#3072)
    Platform/test_ThreadName.cpp
    Platform/test_CurrentProcess.cpp
    Platform/test_Factory.cpp
    App/test_FpsCounter.cpp
    App/test_Panel.cpp
    App/test_PanelPlatforms.cpp  # what PanelPlatforms makes for a real run (#3093, #3580)
    App/test_ProcessesPanel.cpp
    App/test_ShellLayer.cpp
    App/test_ShellLayerRender.cpp
    App/test_TitleBarGeometry.cpp
    App/test_TitleBarViewRender.cpp
    App/test_WindowInteraction.cpp
    App/test_UserConfig.cpp
    App/test_UserConfigHelpers.cpp
    App/test_UserConfigPersistence.cpp
    App/test_NonAsciiRoundTrips.cpp
    App/test_InstanceLock.cpp
    App/test_StartupSequence.cpp  # the order main.cpp starts in (#4362)
    App/test_LinuxHeldFolder.cpp  # root for a user's held config folder (#4167, #4257); Linux only, guarded
    App/test_DebugLogFile.cpp
    App/test_PanelTabs.cpp
    App/test_MainTabId.cpp  # the main tabs' ids, their parse and ActiveTabChangedEvent (#4413)
    App/test_MainTabBarViewRender.cpp
    App/test_TabLabel.cpp
    App/test_PriorityHelpers.cpp
    App/test_ProcessGpuHelpers.cpp
    App/test_ProcessResourceHelpers.cpp
    App/test_ProcessHistoryHelpers.cpp
    App/test_ProcessDetailsHistory.cpp
    App/test_ProcessDetailsChartHelpers.cpp
    App/test_ProcessDetailsChartsRender.cpp
    App/test_ProcessSmoothedUsage.cpp
    App/test_ProcessActionHelpers.cpp
    App/test_ProcessActionsView.cpp
    App/test_PriorityChangesInFlight.cpp # the priority changes in flight both panels share (#3467)
    App/test_AuthorizeWording.cpp
    App/test_ProcessDumpView.cpp
    App/test_ProcessWaitChainDialog.cpp # Analyze wait chain's dialog (#3084)
    App/test_ProcessActionConfirmPopup.cpp
    App/test_ProcessActionsBlockRender.cpp
    App/test_ProcessPriorityView.cpp
    App/test_ProcessPriorityViewRender.cpp
    App/test_ProcessIoPriorityView.cpp
    App/test_IoPriorityText.cpp  # the I/O priority's words and order, shared with the I/O Priority column (#3551)
    App/test_ProcessIoPriorityViewRender.cpp
    App/test_ProcessEnvironmentMasking.cpp
    App/test_ProcessEnvironmentView.cpp
    App/test_ProcessEnvironmentViewRender.cpp
    App/test_ProcessConnectionsView.cpp
    App/test_ProcessConnectionsViewRender.cpp
    App/test_ProcessModulesViewRender.cpp
    App/test_ProcessMemoryMapViewRender.cpp # Process Details Memory map (#3089)
    App/test_ProcessThreadsView.cpp # Process Details Threads (#3069)
    App/test_ProcessCrashHistoryView.cpp
    App/test_ProcessOpenFilesViewRender.cpp
    App/test_BackgroundTask.cpp
    App/test_BackgroundOpen.cpp # links, files and folders opened on a worker (#3155)
    App/test_PlatformOpenRouting.cpp # an elevated TaskSmack opens through the user's shell, never elevated (#3658)
    App/test_RestartAsAdministratorButton.cpp # a refusal with no helper offers Restart as administrator... (#3658)
    App/test_RefusalOffer.cpp # one rule and one draw for Retry or Restart as administrator (#3812)
    App/test_UdpTraceSwitch.cpp # the UDP event trace started and stopped on a worker (#3155)
    App/test_UdpCountingStatus.cpp  # Count UDP traffic per process's status for Settings (#3366)
    App/test_CoalescingWriter.cpp
    App/test_LazyBackgroundRead.cpp
    App/test_SectionCaches.cpp  # the list sections' filter and header caches (#3887)
    App/test_AffinityLayoutRead.cpp # the Set affinity dialog's CPU layout, read once on a worker (#3182)
    App/test_ProcessSecurityViewRender.cpp
    App/test_ServiceActionsView.cpp
    App/test_ServicesViewRender.cpp
    App/test_StartupViewRender.cpp
    App/test_StartupActionsView.cpp
    App/test_SystemInfoView.cpp
    App/test_SystemInfoPanelRender.cpp
    App/test_SamplingGate.cpp
    App/test_SettingsLayerDetail.cpp
    App/test_SettingsDialogRender.cpp
    App/test_SettingsLayerRender.cpp
    App/test_TaskManagerReplacementApp.cpp  # Replace Task Manager: the command line, the words, the controller (#3072)
    App/test_TaskManagerReplacementRender.cpp  # its Settings rows and startup notice, headless (#3072)
    App/test_NetInterfaceUtils.cpp
    App/test_PowerStatusText.cpp
    App/test_StatusBarText.cpp
    App/test_UpdateChecker.cpp # the update check's worker, with a fake client and clock (#3093)
    App/test_VirusTotalLookup.cpp # Look up on VirusTotal's worker half, with a fake client and actions (#3094)
    App/test_StartAtLoginSetting.cpp # start at sign-in's worker, with a fake entry (#3093 part 2)
    App/test_SessionAccountCheck.cpp # whose TaskSmack this is, read once on a worker (#3671)
    App/test_LaunchOptions.cpp # --minimized on the command line (#3093 part 2)
    App/test_StatusBarViewRender.cpp
    App/test_FontSizeChange.cpp
    App/test_InterfaceScaleChange.cpp # the Interface scale setting's one change path (#3376)
    App/test_KeyboardShortcuts.cpp
    App/test_ProcessTableNavigation.cpp
    App/test_ProcessSelection.cpp
    # The PGO UI training plan (#880): workload weights, frame allocation, the driver's command line
    Training/test_UiTrainingPlan.cpp
    App/test_ProcessBatchAction.cpp
    App/test_NewProcessHighlight.cpp  # the new-process row tint (#3060)
    App/test_StuckProcesses.cpp  # the stuck-in-D row tint (#3097)
    App/test_IncrementalSearch.cpp  # the Processes table's "/" search (#3097)
    App/test_NiceStep.cpp  # F7/F8 priority steps (#3097)
    App/test_ExitingProcessRows.cpp # exited processes kept as dimmed rows (#3060)
    App/test_ProcessBatchRun.cpp
    App/test_ProcessActionRun.cpp
    App/test_ProcessBatchPriorityDialogRender.cpp
    App/test_ProcessBatchIoPriorityDialogRender.cpp  # Set I/O priority for N processes (#3551)
    App/test_ProcessAffinityDialog.cpp
    App/test_ProcessSchedPolicyDialog.cpp  # Set scheduling policy (#3086)
    App/test_AboutDialogRender.cpp
    App/test_AlertNotifications.cpp  # a notification when an alert starts (#3078)
    App/test_AlertsView.cpp  # the alerts' words and list (#3078)
    App/test_AccessNoticeDialogRender.cpp  # Standard or Administrator, headless (#2728)
    App/test_ElevationNoticeLayer.cpp  # the notice's layer: Restart as administrator through a fake restart (#2728)
    App/test_HelpContent.cpp
    App/test_HelpWindowRender.cpp
    App/test_KeyboardInputRender.cpp
    App/test_MainTabSelectionRender.cpp
    App/test_EnvHooks.cpp
    App/test_DemoOverride.cpp
    App/test_RenderMetricsOverride.cpp
    App/test_ScreenshotOverride.cpp
    App/test_SelectOverride.cpp
    App/test_SyntheticScenario.cpp
    App/test_SystemSectionsRender.cpp
    App/test_GpuSectionRender.cpp
    App/test_ChartSourceGenerations.cpp # one chart data generation per source (#843)
    App/test_ValueStripText.cpp # the strips' texts, held in place (#843)
    App/test_SystemMetricsPanelRender.cpp
    App/test_ProcessDetailsPanelRender.cpp
    App/test_ProcessesPanelRender.cpp  # split by feature (#3850): the fixture is in ProcessesPanelRenderFixture.h
    App/test_ProcessesPanelRenderColumns.cpp
    App/test_ProcessesPanelRenderGroups.cpp
    App/test_ProcessesPanelRenderActions.cpp
    App/test_FindHandlesFormat.cpp # the Find handles order and status line (#3374)
    App/test_FindHandlesDialogRender.cpp # the dialog's Stop and its administrator's search, headless (#3374)
    App/test_ServicesStartupPanelsRender.cpp
    App/test_WindowOverride.cpp
    Platform/test_SyntheticWorkload.cpp
)
# The Windows probes' pure *Math.h helpers include no Windows header, so their tests are built on
# every platform: Linux CI runs them under its sanitizers and coverage too (#1133). Tests that need
# a probe, Windows types or fakes of Windows APIs stay in WINDOWS_PLATFORM_TEST_SOURCES.
set(WINDOWS_MATH_TEST_SOURCES
    Platform/WindowsMath/test_AdapterPerfDataMath.cpp  # D3DKMT adapter perf data as GPU sensors (#2586)
    Platform/WindowsMath/test_DXGIGPUProbeMath.cpp
    Platform/WindowsMath/test_WindowsDiskProbeMath.cpp
    Platform/WindowsMath/test_WindowsEtwNetMath.cpp
    Platform/WindowsMath/test_WindowsGPUProbeMath.cpp
    Platform/WindowsMath/test_WindowsPathProviderMath.cpp
    Platform/WindowsMath/test_WindowsPowerProbeMath.cpp
    Platform/WindowsMath/test_WindowsEnergyMeterMath.cpp  # EMI metadata and measurement blocks, package channel names (#2587)
    Platform/WindowsMath/test_WindowsProcessProbeMath.cpp
    Platform/WindowsMath/test_WindowsProcessSnapshotSize.cpp  # the first SystemProcessInformation buffer and its growth (#4277)
    Platform/WindowsMath/test_WindowsStartupProbeMath.cpp
    Platform/WindowsMath/test_WindowsStartupImpact.cpp  # the WDI StartupInfo sign-in measurements (#3073)
    Platform/WindowsMath/test_WindowsScheduledTasksMath.cpp  # scheduled tasks' triggers, owners and wording (#3424)
    Platform/WindowsMath/test_WindowsOsInfoMath.cpp
    Platform/WindowsMath/test_WindowsStorageSmartMath.cpp  # ATA SMART pages, thresholds and return status as AtaHealth (#2588)
    Platform/WindowsMath/test_WindowsServiceActionsMath.cpp
    Platform/WindowsMath/test_WindowsUserSessionsMath.cpp # WTS sessions as UserSessions, and the action checks (#3076)
    Platform/WindowsMath/test_WindowsServiceProbeMath.cpp
    Platform/WindowsMath/test_WindowsSystemProbeMath.cpp
    Platform/WindowsMath/test_WindowsProcessIconMath.cpp
    Platform/WindowsMath/test_WindowsPackageLogoMath.cpp
    Platform/WindowsMath/test_WindowsAffinityMath.cpp
    Platform/WindowsMath/test_WindowsConversions.cpp
    Platform/WindowsMath/test_WindowsProcessDumpMath.cpp
    Platform/WindowsMath/test_WindowsProcessMachineMath.cpp
    Platform/WindowsMath/test_WindowsWaitChainMath.cpp # Analyze wait chain's decoding (#3084)
    Platform/WindowsMath/test_WindowsImageSignature.cpp # image signatures: wording, order, cache key, check (#3070)
    Platform/WindowsMath/test_WindowsSignatureWorker.cpp # the probe's signature worker through fakes (#3070)
    Platform/WindowsMath/test_WindowsVersionResourceMath.cpp # the version resource walk the Publisher column reads a held file with (#4057)
)
list(APPEND COMMON_TEST_SOURCES ${WINDOWS_MATH_TEST_SOURCES})
set(WINDOWS_PLATFORM_TEST_SOURCES
    # The broker's client and request mapping, Windows only since Linux has no helper (#3580, #3784)
    Platform/test_BrokerRequestMapping.cpp  # what the helper does with each request (#2517)
    Platform/test_BrokeredProcessActions.cpp
    Platform/test_BrokeredUserSessions.cpp  # another user's Windows session through the helper (#3076)
    Platform/test_ProcessProbeContract.cpp
    Platform/test_SystemProbeContract.cpp
    Platform/test_ProcessActionsContract.cpp
    Platform/test_PathProviderContract.cpp
    Platform/test_PowerProbeContract.cpp
    Platform/test_WindowsProcessProbe.cpp
    Platform/test_WindowsProcessProbeSeams.cpp
    Platform/test_WindowsEtwNetCollector.cpp
    Platform/test_WindowsSystemProbe.cpp
    Platform/test_WindowsSystemProbeSeams.cpp
    Platform/test_WindowsSystemProbeNetwork.cpp
    Platform/test_WindowsProcessActions.cpp
    Platform/test_WindowsProcessActionsSeams.cpp
    Platform/test_WindowsFileLocation.cpp  # Open file location: SHOpenFolderAndSelectItems, then explorer.exe /select, through fakes (#3426)
    Platform/test_WindowsImageSha256.cpp  # Look up on VirusTotal: the image's SHA-256 through fakes and on this test process (#3646)
    Platform/test_WindowsImageBinding.cpp  # an image bound only when Windows says it is the process's image file: decoys refused, relocated images bound (#4075)
    Platform/test_CiRealSystemImageMatch.cpp  # Herpaderping refused, and no real image refused as changed, on a CI runner (#4022)
    Platform/test_ImageMatchReport.cpp  # the real-system image-match test's log names a refused process, version and signer (#5314)
    Platform/test_WindowsRunProgram.cpp  # Run new task: ShellExecuteExW open/runas and a cancelled UAC prompt, through fakes (#3427)
    Platform/test_WindowsWaitChain.cpp  # Analyze wait chain: the WCT session through fakes, and one real child (#3084)
    Platform/test_WindowsSignatureCheck.cpp  # WinVerifyTrust, embedded and catalog, through fakes and on notepad.exe (#3070)
    Platform/test_WindowsDebugPrivilege.cpp
    Platform/test_WindowsElevation.cpp
    Platform/test_WindowsSecurityOwners.cpp # the owner predicates over SDDL-built descriptors, and real handles' owners (#4368)
    Platform/test_WindowsFinalPath.cpp # the shared final-path reader: its prefix policies and buffer sizings, through a fake (#4368)
    Platform/test_BrokerPipe.cpp  # the privileged broker's named-pipe transport (#2311)
    Platform/test_BrokerHelper.cpp  # TaskSmackHelper.exe: its parent checks, its session and the exe itself (#2517)
    # CI real-system tests (#3489): Realtime, Run new task, Compressed memory, Open file location and the helper's
    # session end for real, on a disposable runner only (tests/Support/CiRealSystem.h's guard skips them elsewhere)
    Platform/test_CiRealSystemWindows.cpp
    Platform/test_CiRealSystemHelper.cpp
    # Phase 2 (#3490): the real HKLM IFEO key, Run value and StartupApproved values; Not responding and its wait
    # chain, the UDP trace's ETW session, SeDebugPrivilege, the critical-process guard, and the elevated-only skips
    # run as a standard user
    Platform/test_CiRealSystemWindowsRegistry.cpp
    Platform/test_CiRealSystemWindowsProcess.cpp
    # The Startup tab's scheduled tasks (#3424): a throwaway logon task listed, disabled, enabled and deleted
    Platform/test_CiRealSystemWindowsScheduledTask.cpp
    # Services: start, stop, restart and the startup type on throwaway services (TaskSmackCiService.exe)
    Platform/test_CiRealSystemWindowsService.cpp
    # TaskSmack.exe started on the runner: --minimized, a second start in Task Manager's place, the folder dialog and
    # the title bar's system menu
    Platform/test_CiRealSystemWindowsApp.cpp
    Platform/test_RealSystemPathSupport.cpp  # the path comparison those tests check images with; changes nothing
    Platform/test_HelperLauncher.cpp  # starting the helper with ShellExecuteExW("runas"), through fakes (#2549)
    Platform/test_ElevatedRestart.cpp  # Restart as administrator: ShellExecuteExW("runas") and the hand-off wait, through fakes (#2728)
    Platform/test_DllSearchPolicy.cpp  # where TaskSmack.exe lets a DLL loaded by name come from, elevated or not (#3897)
    Platform/test_SdlEnvironment.cpp  # the SDL variables an elevated TaskSmack.exe removes, through a fake environment and this process's (#4103)
    Platform/test_PinnedFolder.cpp  # the handed-over config folder: every open relative to its held handle, through fakes and in a temp folder (#3774)
    Platform/test_WindowsSettingsRemoval.cpp  # the uninstaller's "also remove my settings", in a temp folder that stands for a profile (#4115)
    Platform/test_HandleRelativeFile.cpp  # opens, renames and deletes relative to a held folder handle, through fakes and in a temp folder (#4143)
    Platform/test_WindowsDumpFolder.cpp  # an elevated dump's held folder: junctions refused, and who can read it, on temp folders with explicit SDDL (#4164)
    Platform/test_WindowsFactory.cpp  # every Windows factory product is the Windows one, with Windows' capabilities (#3676)
    Platform/test_WindowsTaskManagerReplacement.cpp  # taskmgr.exe's IFEO key, on a scratch HKCU key, and the helper's checks (#3072)
    Platform/test_WindowsUserSessions.cpp  # the WTS sessions reader and actions through fakes, and this machine's sessions (#3076)
    Platform/test_WindowsProcessIdentity.cpp
    Platform/test_WindowsDesktopNotifier.cpp  # an alert's notification through a fake Shell_NotifyIconW: nothing shows (#5109)
    Platform/test_ComTypes.cpp  # the BSTR, VARIANT and PROPVARIANT owners: ownership, move, clear on destruct and put() (#3865)
    Platform/test_WindowsProcessConnections.cpp
    Platform/test_WindowsSystemConnectionsReader.cpp  # the Connections tab's reader through fakes, and a real loopback pair in CI (#3356)
    Platform/test_WindowsTcpClose.cpp  # Close connection through a fake SetTcpEntry, and a real loopback reset in CI (#3358)
    Platform/test_WindowsProcessEnvironmentReader.cpp  # the environment block out of a fake process's PEB, and this process's own (#2569)
    Platform/test_WindowsProcessIconSource.cpp
    Platform/test_WindowsPackageLogo.cpp
    Platform/test_WindowsProcessModules.cpp
    Platform/test_WindowsLocalNtFile.cpp  # the shared open by NT name: no link followed, no share opened, through fakes and a real junction (#4482)
    Platform/test_WindowsProcessMemoryMap.cpp  # the region walk through fakes, the decoding, device paths, this process's own (#3089)
    Platform/test_WindowsProcessOpenFiles.cpp
    Platform/test_WindowsProcessSecurity.cpp
    Platform/test_WindowsThreadActions.cpp  # one thread's Suspend, Resume and End: the guard table through fakes, and a test thread of its own (#3069)
    Platform/test_WindowsProcessSnapshot.cpp  # the kernel's process list: the shared walk (#4377)
    Platform/test_WindowsProcessThreads.cpp  # Process Details Threads: the snapshot parse, names, suspend counts, this process's own (#3069)
    Platform/test_WindowsDiskProbe.cpp
    Platform/test_WindowsDiskProbeSeams.cpp
    Platform/test_PerfProviderApartment.cpp
    Platform/test_WindowsPathProvider.cpp
    Platform/test_WindowsBatteryInfo.cpp
    Platform/test_WindowsDeviceSensors.cpp  # the disks' and batteries' temperatures through fake device calls (#4893)
    Platform/test_WindowsPowerProbe.cpp
    Platform/test_WindowsEnergyMeter.cpp  # the EMI package energy through fake device calls, and the probe's reading (#2587)
    Platform/test_WindowsNVMLGPUProbe.cpp
    Platform/test_WindowsNVMLLoader.cpp
    Platform/test_WindowsPDHGPUProbe.cpp
    Platform/test_WindowsGPUProbe.cpp
    Platform/test_WindowsD3DKMTAdapterPerfData.cpp  # the kernel adapter's perf data through fake D3DKMT calls (#2586)
    Platform/test_WindowsDXGIGPUProbe.cpp
    Platform/test_WindowsDXGIGPUProbeDXCore.cpp
    Platform/test_WindowsGPURescan.cpp
    Platform/test_WindowsDriverNodes.cpp
    Platform/test_WindowsProcAddress.cpp
    Platform/test_WindowsStartupProbe.cpp
    Platform/test_WindowsStartupProbeSeams.cpp
    Platform/test_WindowsStartupActions.cpp
    Platform/test_WindowsScheduledTasks.cpp  # the Startup tab's scheduled tasks through a fake Task Scheduler (#3424)
    Platform/test_WindowsSystemInfoProbe.cpp
    Platform/test_WindowsSystemInfoProbeSeams.cpp
    Platform/test_WindowsSystemInfoLiveReaders.cpp
    Platform/test_WindowsStartupLiveReaders.cpp  # the real StartupInfo, Task Scheduler and boot-event readers, read only (#3676)
    Platform/test_WindowsServiceActions.cpp
    Platform/test_WindowsServiceProbe.cpp
    Platform/test_WindowsServiceConfig.cpp
    Platform/test_WindowsInferredOwner.cpp  # a service's, DWM's and the font driver's accounts, worked out (#4786)
    Platform/test_WindowsHandles.cpp
    Platform/test_WindowsNetworkAdapters.cpp
    Platform/test_WindowsPublicIp.cpp
    Platform/test_WindowsHttpsClient.cpp # what WinHTTP's client refuses before sending anything (#3093)
    Platform/test_WindowsStartAtLogin.cpp # the Run value through fakes, and a scratch HKCU key (#3093 part 2)
    Platform/test_WindowsSessionAccount.cpp # the token's user against the session's, through fakes (#3671)
    Platform/test_WinString.cpp
    Platform/test_OrdinalCase.cpp # equalsOrdinalIgnoreCase: É and é are one letter, bad UTF-8 compares exactly (#4309)
)
# Each in its own unit in a unity build (#5092): nearly every one has a table of fake Win32 calls, named alike
# (fake(), fakeOpen(), ...), and they clash in a batch.
if(WIN32)
    set_source_files_properties(${WINDOWS_PLATFORM_TEST_SOURCES} PROPERTIES SKIP_UNITY_BUILD_INCLUSION ON)
endif()
set(WINDOWS_INTEGRATION_TEST_SOURCES
    Integration/test_CrossLayer.cpp
    Integration/test_WindowsRealProbes.cpp
)
set(LINUX_PLATFORM_TEST_SOURCES
    Platform/test_ProcessProbeContract.cpp
    Platform/test_SystemProbeContract.cpp
    Platform/test_ProcessActionsContract.cpp
    Platform/test_PathProviderContract.cpp
    Platform/test_PowerProbeContract.cpp
    Platform/test_LinuxProcessProbe.cpp
    Platform/test_LinuxSystemInfoProbe.cpp
    Platform/test_Nl80211.cpp  # Wi-Fi rates and standard from nl80211 (#2591)
    Platform/test_LinuxPublicIp.cpp
    Platform/test_NetworkTextProperties.cpp
    Platform/test_LinuxSystemProbe.cpp
    Core/test_RuntimeDir.cpp
    Platform/test_LinuxProcessActions.cpp
    Platform/test_UdpByteCounter.cpp  # the eBPF UDP byte counter root loads (#3366, #3580)
    Platform/test_LinuxUdpTrafficCollector.cpp  # root's in-process UDP collector (#3580)
    Platform/test_SyscallTrace.cpp
    Platform/test_RunProgramLookup.cpp  # Run new task finds the program as the account it runs as (#4532, #4400)
    Platform/test_LinuxCoreDump.cpp  # "Create dump file" on Linux: names, gcore command, refusals (#807)
    Platform/test_RootDumpFolder.cpp  # a root session's own default dump folder (#4181)
    Platform/test_UserFolderAccess.cpp  # whether the user a root session runs for could open a folder (#4765)
    Platform/test_DetachedSpawn.cpp
    Platform/test_SessionUser.cpp  # whom a run as root opens links and folders as (#2461)
    Platform/test_RootCapabilities.cpp  # what an Administrator session keeps of root's capabilities (#3621)
    Platform/test_LinuxSdlEnvironment.cpp  # a session run as root for a user takes no SDL variable (#4111)
    Platform/test_RootEnvironment.cpp  # a root session with a user's environment keeps an allow-list (#4158, #4159, #4179)
    Platform/test_LinuxStartup.cpp  # the Startup tab on Linux: XDG autostart (#2541)
    Platform/test_ReplaceFile.cpp  # a file replaced whole, through an unpredictable O_EXCL staging file (#3771)
    Platform/test_CronTab.cpp # cron tables for the Linux Startup tab (#3425)
    Platform/test_CommandOutput.cpp # a short command's output, for crontab -l (#3425)
    Platform/test_ScopedEnv.cpp  # the tests' one environment-variable guard, tests/Support/ScopedEnv.h (#4361)
    Platform/test_LinuxHttpsClient.cpp  # the update check's HTTPS client on Linux: libcurl (#3238)
    Platform/test_LinuxStartAtLogin.cpp  # start at sign-in on Linux: the XDG autostart entry (#3254)
    Platform/test_LinuxIoPriority.cpp
    Platform/test_LinuxProcessEnvironmentReader.cpp
    Platform/test_LinuxProcessConnectionsReader.cpp
    Platform/test_LinuxProcessModulesReader.cpp
    Platform/test_LinuxProcessThreadsReader.cpp # Process Details Threads (#3069)
    Platform/test_LinuxProcessMemoryMapReader.cpp # a process's memory map from smaps (#3089)
    Platform/test_LinuxSystemConnectionsReader.cpp # the Connections tab (#3066)
    Platform/test_LinuxProcessOpenFilesReader.cpp
    Platform/test_LinuxProcessSecurityReader.cpp
    Platform/test_SystemdBus.cpp
    Platform/test_SystemdBusFake.cpp
    Platform/test_SystemdServices.cpp
    Platform/test_SystemdActions.cpp  # systemd service control (#2006 phase 2)
    Platform/test_LinuxDesktopNotifier.cpp  # desktop notifications, against a fake service (#3078)
    Platform/test_LogindSessions.cpp  # logind's signed-in sessions (#3076)
    Platform/test_ProcParsing.cpp  # the file readers and parseDouble (#1891)
    Platform/test_PressureParser.cpp  # /proc/pressure parsing (#3062)
    Platform/test_LinuxNuma.cpp  # the NUMA nodes from /sys/devices/system/node (#3088)
    Platform/test_SystemdJournal.cpp
    Platform/test_InetSocketTable.cpp
    Platform/test_LinuxProcessStatus.cpp
    Platform/test_LinuxDiskProbe.cpp
    Platform/test_LinuxPathProvider.cpp
    Platform/test_LinuxPowerProbe.cpp
    Platform/test_LinuxGPUProbe.cpp
    Platform/test_LinuxNVMLGPUProbe.cpp
    Platform/test_LinuxROCmGPUProbe.cpp
    Platform/test_NetlinkSocketStats.cpp
    Platform/test_DRMGPUProbe.cpp
    Platform/test_AccelNpuProbe.cpp
    Platform/test_LinuxProcessIconSource.cpp
    Core/test_X11ConnectionLoss.cpp  # a broken X connection exits without static destructors (#2657)
)
set(LINUX_INTEGRATION_TEST_SOURCES
    Integration/test_CrossLayer.cpp
    Integration/test_LinuxRealProbes.cpp
)

# Platform-specific test sources
if(WIN32)
    set(PLATFORM_TEST_SOURCES ${WINDOWS_PLATFORM_TEST_SOURCES})
    set(INTEGRATION_TEST_SOURCES ${WINDOWS_INTEGRATION_TEST_SOURCES})
    # The platform sources come from the app's own list (root CMakeLists.txt), so a new platform .cpp is
    # added in one place (#1702). Only the list is shared: the tests still compile their own selection
    # of sources (Mocks/ThemeStub.cpp for UI/Theme.cpp, no panels or layers), so they can't link
    # TaskSmackApp the way the benchmarks do (#1703).
    list(TRANSFORM PLATFORM_SOURCES_WINDOWS PREPEND "${CMAKE_SOURCE_DIR}/" OUTPUT_VARIABLE PLATFORM_SRC_UNDER_TEST)
else()
    set(PLATFORM_TEST_SOURCES ${LINUX_PLATFORM_TEST_SOURCES})
    set(INTEGRATION_TEST_SOURCES ${LINUX_INTEGRATION_TEST_SOURCES})
    list(TRANSFORM PLATFORM_SOURCES_LINUX PREPEND "${CMAKE_SOURCE_DIR}/" OUTPUT_VARIABLE PLATFORM_SRC_UNDER_TEST)
endif()

# Every tests/**/test_*.cpp must be in one of the lists above; otherwise it is never built and its
# tests silently never run, as test_Numeric.cpp wasn't for months (#1135). Compared against the
# lists themselves, not the text of this file, so a mention in a comment doesn't count.
# The real UI::Theme's tests, built into TaskSmackThemeTests below rather than TaskSmackTests (#1547)
set(THEME_REAL_TEST_SOURCES
    UI/test_ThemeReal.cpp
    UI/test_FontLoading.cpp
)
# Tests that need the whole app, built into TaskSmackAppTests below (#1395)
set(APP_REAL_TEST_SOURCES
    App/test_UiLayersOnDisplay.cpp  # split by feature (#3850): the shared checks and fixture are in UiLayersOnDisplayFixture.h
    App/test_UiLayersOnDisplayDrag.cpp
    App/test_UiLayersOnDisplayResize.cpp
    App/test_UiLayersOnDisplayShell.cpp
    App/test_ScreenshotOnDisplay.cpp  # TASKSMACK_SCREENSHOT and TASKSMACK_DEMO end to end (#2827)
    App/test_UiScenariosOnDisplay.cpp # the #2700 sign-off's steps through the whole shell (#2711)
    App/test_AccessNoticeOnDisplay.cpp # the startup notice in a real application (#2728)
    App/test_GraphicsRecoveryOnDisplay.cpp # a GPU reset reported to the real UI layers (#4355)
    App/test_SettingsThemeApply.cpp  # a theme picked in Settings applies on Save, not before (#2713)
)
# Linux-only app tests, listed on every platform so the registration check below sees them
set(APP_REAL_LINUX_TEST_SOURCES
    App/test_PlatformOpen.cpp  # a fake xdg-open on PATH (#1395)
)
if(UNIX AND NOT APPLE)
    list(APPEND APP_REAL_TEST_SOURCES ${APP_REAL_LINUX_TEST_SOURCES})
endif()
set(TASKSMACK_REGISTERED_TEST_SOURCES
    ${COMMON_TEST_SOURCES}
    ${WINDOWS_PLATFORM_TEST_SOURCES}
    ${WINDOWS_INTEGRATION_TEST_SOURCES}
    ${LINUX_PLATFORM_TEST_SOURCES}
    ${LINUX_INTEGRATION_TEST_SOURCES}
    ${THEME_REAL_TEST_SOURCES}
    ${APP_REAL_TEST_SOURCES}
    ${APP_REAL_LINUX_TEST_SOURCES}
)
file(GLOB_RECURSE TASKSMACK_TEST_FILES RELATIVE "${CMAKE_CURRENT_SOURCE_DIR}" CONFIGURE_DEPENDS
     "${CMAKE_CURRENT_SOURCE_DIR}/test_*.cpp")
foreach(test_file IN LISTS TASKSMACK_TEST_FILES)
    if(NOT test_file IN_LIST TASKSMACK_REGISTERED_TEST_SOURCES)
        message(FATAL_ERROR "tests/${test_file} is not in any test source list in tests/CMakeLists.txt, so it would never be built or run")
    endif()
endforeach()

# stb's implementation stays its own unit in a unity build, as the top-level CMakeLists.txt keeps it for the app
# (#4783): its implementation macros would reach the files after it in a batch. A source file's properties belong to
# the directory that sets them, so this directory sets its own.
set_source_files_properties(${CMAKE_SOURCE_DIR}/src/Platform/StbImage.cpp PROPERTIES SKIP_UNITY_BUILD_INCLUSION ON)

# Test executable with all test sources
add_executable(TaskSmackTests
    ${COMMON_TEST_SOURCES}
    ${PLATFORM_TEST_SOURCES}
    ${INTEGRATION_TEST_SOURCES}
    # Source files under test
    ${CMAKE_SOURCE_DIR}/src/Core/Application.cpp
    ${CMAKE_SOURCE_DIR}/src/Core/FrameLoopState.cpp
    ${CMAKE_SOURCE_DIR}/src/Core/ConfigDirOverride.cpp
    ${CMAKE_SOURCE_DIR}/src/Core/LocaleSetup.cpp
    ${CMAKE_SOURCE_DIR}/src/Core/PathService.cpp
    ${CMAKE_SOURCE_DIR}/src/Core/VideoBackend.cpp
    ${CMAKE_SOURCE_DIR}/src/Core/Window.cpp
    # The screenshot hook's framebuffer read and PNG writer (#2827): test_FramebufferCapture.cpp runs
    # the row flip and writePng() without a GL context
    ${CMAKE_SOURCE_DIR}/src/Core/FramebufferCapture.cpp
    ${CMAKE_SOURCE_DIR}/src/Core/SaveFileDialog.cpp
    ${CMAKE_SOURCE_DIR}/src/Core/X11ConnectionLoss.cpp
    ${CMAKE_SOURCE_DIR}/src/Core/X11WindowManager.cpp
    # App layer
    ${CMAKE_SOURCE_DIR}/src/App/UserConfig.cpp
    ${CMAKE_SOURCE_DIR}/src/App/InstanceLock.cpp
    ${CMAKE_SOURCE_DIR}/src/App/LinuxHeldFolder.cpp # root for a user's held config folder (#4167); empty off Linux
    ${CMAKE_SOURCE_DIR}/src/App/DebugLogFile.cpp
    # Synthetic scenario (#1413): the env-var parser, composition helpers and history preload
    ${CMAKE_SOURCE_DIR}/src/App/SyntheticScenario.cpp
    # Startup-selection test hook (#1559): the platform name comparisons test_SelectOverride.cpp exercises
    ${CMAKE_SOURCE_DIR}/src/App/SelectOverride.cpp
    # The Render Metrics hook's CSV writer (#2923): test_RenderMetricsOverride.cpp compares its file with toCsv()
    ${CMAKE_SOURCE_DIR}/src/App/RenderMetricsOverride.cpp
    # The process-action confirm modal, the Overview's Actions block, the priority controls, the chart tabs and
    # the Environment and Connections sections, run headless (test_ProcessActionConfirmPopup.cpp,
    # test_ProcessPriorityViewRender.cpp, test_ProcessIoPriorityViewRender.cpp,
    # test_ProcessDetailsChartsRender.cpp, test_ProcessEnvironmentViewRender.cpp,
    # test_ProcessConnectionsViewRender.cpp), the Modules section (test_ProcessModulesViewRender.cpp, #802),
    # the Memory map section (test_ProcessMemoryMapViewRender.cpp, #3089),
    # the Open files section (test_ProcessOpenFilesViewRender.cpp, #183), the Security section
    # (test_ProcessSecurityViewRender.cpp, #1526), and the batch priority dialog (#1484,
    # test_ProcessBatchPriorityDialogRender.cpp), and the batch I/O priority dialog (#3551,
    # test_ProcessBatchIoPriorityDialogRender.cpp)
    ${CMAKE_SOURCE_DIR}/src/App/Panels/ProcessActionConfirm.cpp
    ${CMAKE_SOURCE_DIR}/src/App/Panels/ProcessBatchPriorityDialog.cpp
    ${CMAKE_SOURCE_DIR}/src/App/Panels/ProcessBatchIoPriorityDialog.cpp
    ${CMAKE_SOURCE_DIR}/src/App/Panels/ProcessAffinityDialog.cpp
    ${CMAKE_SOURCE_DIR}/src/App/Panels/ProcessSchedPolicyDialog.cpp
    ${CMAKE_SOURCE_DIR}/src/App/Panels/RunTaskDialog.cpp
    ${CMAKE_SOURCE_DIR}/src/App/Panels/FindHandlesDialog.cpp
    ${CMAKE_SOURCE_DIR}/src/App/Panels/ProcessActionsView.cpp
    ${CMAKE_SOURCE_DIR}/src/App/Panels/ProcessDumpView.cpp
    ${CMAKE_SOURCE_DIR}/src/App/Panels/ProcessWaitChainDialog.cpp
    ${CMAKE_SOURCE_DIR}/src/App/Panels/ProcessActionsBlock.cpp
    ${CMAKE_SOURCE_DIR}/src/App/Panels/ProcessPriorityView.cpp
    ${CMAKE_SOURCE_DIR}/src/App/Panels/ProcessIoPriorityView.cpp
    ${CMAKE_SOURCE_DIR}/src/App/Panels/ProcessDetailsCharts.cpp
    ${CMAKE_SOURCE_DIR}/src/App/Panels/ProcessEnvironmentView.cpp
    ${CMAKE_SOURCE_DIR}/src/App/Panels/ProcessConnectionsView.cpp
    ${CMAKE_SOURCE_DIR}/src/App/Panels/ProcessModulesView.cpp
    ${CMAKE_SOURCE_DIR}/src/App/Panels/ProcessMemoryMapView.cpp
    ${CMAKE_SOURCE_DIR}/src/App/Panels/ProcessThreadsView.cpp
    # Process Details' Recent crashes line (#1675), run headless (test_ProcessCrashHistoryView.cpp)
    ${CMAKE_SOURCE_DIR}/src/App/Panels/ProcessCrashHistoryView.cpp
    ${CMAKE_SOURCE_DIR}/src/App/Panels/ProcessOpenFilesView.cpp
    ${CMAKE_SOURCE_DIR}/src/App/Panels/ProcessSecurityView.cpp
    # The Overview's CPU Details block, run headless (test_CpuDetailsBlockRender.cpp, #809)
    ${CMAKE_SOURCE_DIR}/src/App/Panels/CpuDetailsBlock.cpp
    # The System Metrics tab's Memory & Swap, CPU Cores, Disk I/O and Network sections and the render-metrics
    # overlay, run headless (test_SystemSectionsRender.cpp, test_RenderMetricsOverlay.cpp, #1395)
    ${CMAKE_SOURCE_DIR}/src/App/Panels/MemorySection.cpp
    ${CMAKE_SOURCE_DIR}/src/App/Panels/CpuCoresSection.cpp
    ${CMAKE_SOURCE_DIR}/src/App/Panels/NumaNodesView.cpp # The CPU Cores tab's NUMA nodes card (#3088)
    ${CMAKE_SOURCE_DIR}/src/App/Panels/StorageSection.cpp
    ${CMAKE_SOURCE_DIR}/src/App/Panels/NetworkSection.cpp
    # The GPU tab, run headless (test_GpuSectionRender.cpp, #1545)
    ${CMAKE_SOURCE_DIR}/src/App/Panels/GpuSection.cpp
    # The System Metrics panel as a whole, with mock probes through its seam (test_SystemMetricsPanelRender.cpp, #1546)
    ${CMAKE_SOURCE_DIR}/src/App/Panels/SystemMetricsPanel.cpp
    # The Process Details panel as a whole, with mock actions and readers (test_ProcessDetailsPanelRender.cpp, #1546)
    ${CMAKE_SOURCE_DIR}/src/App/Panels/ProcessDetailsPanel.cpp
    # The Processes panel as a whole, with a mock probe through its seam (test_ProcessesPanelRender.cpp, #1546)
    ${CMAKE_SOURCE_DIR}/src/App/Panels/ProcessesPanel.cpp
    ${CMAKE_SOURCE_DIR}/src/App/Panels/ProcessesPanelUserGroups.cpp
    ${CMAKE_SOURCE_DIR}/src/App/Panels/ProcessesPanelGroupRows.cpp
    ${CMAKE_SOURCE_DIR}/src/App/Panels/ProcessesPanelRowActions.cpp
    ${CMAKE_SOURCE_DIR}/src/App/Panels/ProcessesPanelBatch.cpp
    # The icon beside each process name (#1800): the panels draw it; test_ProcessIconView.cpp runs it
    # headless with a fake texture backend
    ${CMAKE_SOURCE_DIR}/src/App/Panels/ProcessIconView.cpp
    ${CMAKE_SOURCE_DIR}/src/UI/IconTextureCache.cpp
    ${CMAKE_SOURCE_DIR}/src/Domain/ProcessIconCache.cpp
    ${CMAKE_SOURCE_DIR}/src/UI/RenderMetrics.cpp
    # The Services tab's table (#800), run headless (test_ServicesViewRender.cpp)
    ${CMAKE_SOURCE_DIR}/src/App/Panels/ServiceActionsView.cpp
    ${CMAKE_SOURCE_DIR}/src/App/Panels/ServicesView.cpp
    # The Startup tab's table (#801), run headless (test_StartupViewRender.cpp)
    ${CMAKE_SOURCE_DIR}/src/App/Panels/StartupView.cpp
    ${CMAKE_SOURCE_DIR}/src/App/Panels/StartupActionsView.cpp
    # The Services and Startup panels as a whole, with fake probes and actions through their seam
    # (test_ServicesStartupPanelsRender.cpp, #1721)
    ${CMAKE_SOURCE_DIR}/src/App/Panels/ServicesPanel.cpp
    ${CMAKE_SOURCE_DIR}/src/App/Panels/StartupPanel.cpp
    ${CMAKE_SOURCE_DIR}/src/App/Panels/ConnectionsPanel.cpp
    ${CMAKE_SOURCE_DIR}/src/App/Panels/ConnectionsView.cpp
    ${CMAKE_SOURCE_DIR}/src/App/Panels/UserGrouping.cpp
    ${CMAKE_SOURCE_DIR}/src/App/Panels/UserSessionsFeed.cpp
    ${CMAKE_SOURCE_DIR}/src/App/Panels/SessionActionView.cpp
    # The System Information page (#1399), run headless (test_SystemInfoView.cpp)
    ${CMAKE_SOURCE_DIR}/src/App/Panels/SystemInfoSections.cpp
    ${CMAKE_SOURCE_DIR}/src/App/Panels/SystemInfoView.cpp
    # The keyboard shortcuts' ImGui adapter (#160, #170), run headless (test_KeyboardInputRender.cpp)
    ${CMAKE_SOURCE_DIR}/src/App/KeyboardInput.cpp
    # The main tab bar (#1547), run headless (test_MainTabBarViewRender.cpp)
    ${CMAKE_SOURCE_DIR}/src/App/MainTabBarView.cpp
    # The status bar (#1547), run headless (test_StatusBarViewRender.cpp)
    ${CMAKE_SOURCE_DIR}/src/App/StatusBarView.cpp
    ${CMAKE_SOURCE_DIR}/src/App/AlertNotifications.cpp
    ${CMAKE_SOURCE_DIR}/src/App/AlertText.cpp
    ${CMAKE_SOURCE_DIR}/src/App/AlertsDialog.cpp
    # The shell's frame (#1547): the main window, tab bar and status bar over the panels, drawn
    # headless with a fake host (test_ShellLayerRender.cpp), and what it pulls in
    ${CMAKE_SOURCE_DIR}/src/App/ShellLayer.cpp
    ${CMAKE_SOURCE_DIR}/src/App/ShellPanels.cpp
    ${CMAKE_SOURCE_DIR}/src/App/PanelPlatforms.cpp
    ${CMAKE_SOURCE_DIR}/src/App/NativeWindow.cpp
    ${CMAKE_SOURCE_DIR}/src/App/Panels/SystemInfoPanel.cpp
    ${CMAKE_SOURCE_DIR}/src/App/WindowOverride.cpp
    # The custom title bar (#1547), run headless (test_TitleBarViewRender.cpp)
    ${CMAKE_SOURCE_DIR}/src/App/TitleBarView.cpp
    # Its native Windows system menu, shown and answered for real on the CI runner (test_CiRealSystemWindowsApp.cpp)
    ${CMAKE_SOURCE_DIR}/src/App/WindowsSystemMenu.cpp
    # The Settings dialog (#1547), run headless (test_SettingsDialogRender.cpp)
    ${CMAKE_SOURCE_DIR}/src/App/SettingsDialog.cpp
    # The Settings layer around it (#1395), run headless through its seam (test_SettingsLayerRender.cpp)
    ${CMAKE_SOURCE_DIR}/src/App/SettingsLayer.cpp
    ${CMAKE_SOURCE_DIR}/src/App/UdpCountingStatus.cpp
    # Replace Task Manager's controller, rows and startup notice (#3072)
    ${CMAKE_SOURCE_DIR}/src/App/TaskManagerReplacementController.cpp
    ${CMAKE_SOURCE_DIR}/src/App/TaskManagerReplacementRows.cpp
    ${CMAKE_SOURCE_DIR}/src/App/TaskManagerNoticeLayer.cpp
    # The About dialog (#1490), run headless (test_AboutDialogRender.cpp), the layer that opens it on
    # Core::OpenAboutEvent (#1600), and the link opener they call
    ${CMAKE_SOURCE_DIR}/src/App/AboutDialog.cpp
    ${CMAKE_SOURCE_DIR}/src/App/AboutLayer.cpp
    ${CMAKE_SOURCE_DIR}/src/App/PlatformOpen.cpp
    # The startup notice, Standard or Administrator (#2728), run headless (test_AccessNoticeDialogRender.cpp)
    ${CMAKE_SOURCE_DIR}/src/App/AccessNoticeDialog.cpp
    ${CMAKE_SOURCE_DIR}/src/App/ElevationNoticeLayer.cpp # its layer and the Windows restart, headless (test_ElevationNoticeLayer.cpp)
    # The Help window (#172), run headless (test_HelpWindowRender.cpp)
    ${CMAKE_SOURCE_DIR}/src/App/HelpWindow.cpp
    # The PGO UI training plan (#880), pure: test_UiTrainingPlan.cpp
    ${CMAKE_SOURCE_DIR}/src/Training/UiTrainingPlan.cpp
    # Domain layer
    ${CMAKE_SOURCE_DIR}/src/Domain/ProcessModel.cpp
    ${CMAKE_SOURCE_DIR}/src/Domain/ProcessRowHistory.cpp
    ${CMAKE_SOURCE_DIR}/src/Domain/GPUModel.cpp
    ${CMAKE_SOURCE_DIR}/src/Domain/SystemModel.cpp
    ${CMAKE_SOURCE_DIR}/src/Domain/StorageModel.cpp
    ${CMAKE_SOURCE_DIR}/src/Domain/AlertMonitor.cpp
    ${CMAKE_SOURCE_DIR}/src/Domain/AlertTaps.cpp
    ${CMAKE_SOURCE_DIR}/src/Domain/StartupModel.cpp
    ${CMAKE_SOURCE_DIR}/src/Domain/ConnectionsModel.cpp
    ${CMAKE_SOURCE_DIR}/src/Domain/UsersModel.cpp
    ${CMAKE_SOURCE_DIR}/src/Domain/HandleSearch.cpp
    ${CMAKE_SOURCE_DIR}/src/Domain/SensorHomes.cpp
    ${CMAKE_SOURCE_DIR}/src/Domain/SensorModel.cpp
    ${CMAKE_SOURCE_DIR}/src/Domain/SensorTracker.cpp
    ${CMAKE_SOURCE_DIR}/src/Domain/SystemInfoModel.cpp
    ${CMAKE_SOURCE_DIR}/src/Domain/CrashHistory.cpp
    ${CMAKE_SOURCE_DIR}/src/Domain/UpdateCheck.cpp
    ${CMAKE_SOURCE_DIR}/src/Domain/VirusTotal.cpp
    # The update check's worker (#3093), with a fake client (test_UpdateChecker.cpp)
    ${CMAKE_SOURCE_DIR}/src/App/UpdateChecker.cpp
    # Start at sign-in's worker (#3093 part 2), with a fake entry (test_StartAtLoginSetting.cpp)
    ${CMAKE_SOURCE_DIR}/src/App/StartAtLoginSetting.cpp
    # Whose TaskSmack this is (#3671), with a fake read (test_SessionAccountCheck.cpp)
    ${CMAKE_SOURCE_DIR}/src/App/SessionAccountCheck.cpp
    ${CMAKE_SOURCE_DIR}/src/Domain/ServiceModel.cpp
    ${CMAKE_SOURCE_DIR}/src/Domain/BackgroundSampler.cpp
    ${CMAKE_SOURCE_DIR}/src/Domain/SamplerTimingBoard.cpp
    ${CMAKE_SOURCE_DIR}/src/Platform/ThreadName.cpp
    ${CMAKE_SOURCE_DIR}/src/Platform/ThreadApartment.cpp # the sampler thread's COM apartment (#2731)
    ${CMAKE_SOURCE_DIR}/src/Platform/BrokerProtocol.cpp
    ${CMAKE_SOURCE_DIR}/src/Platform/TaskManagerReplacementService.cpp
    ${CMAKE_SOURCE_DIR}/src/Platform/CurrentProcess.cpp
    ${CMAKE_SOURCE_DIR}/src/Platform/PublicIpLookup.cpp
    ${CMAKE_SOURCE_DIR}/src/Platform/Sha256.cpp
    ${CMAKE_SOURCE_DIR}/src/Platform/PeImageMatch.cpp
    ${CMAKE_SOURCE_DIR}/src/Platform/Synthetic/SyntheticProbes.cpp
    ${CMAKE_SOURCE_DIR}/src/Platform/Synthetic/SyntheticWorkload.cpp
    # UI source files under test (Note: Theme.cpp excluded - requires ImGui/ImPlot runtime context)
    ${CMAKE_SOURCE_DIR}/src/UI/ThemeLoader.cpp
    ${CMAKE_SOURCE_DIR}/src/UI/AssetPath.cpp
    # IconLoader.cpp only needs imgui.h for type declarations (no ImGui:: calls) and its GL
    # calls resolve against glad_gl_core_33 (linked below) - unlike Theme.cpp it doesn't need
    # a live ImGui/GL context to link, only to actually load a texture successfully (#771).
    ${CMAKE_SOURCE_DIR}/src/UI/IconLoader.cpp
    # stb_image's implementation, which IconLoader.cpp and the Linux process icons call (#1800); never in a unity
    # batch (set below)
    ${CMAKE_SOURCE_DIR}/src/Platform/StbImage.cpp
    # Icons held as image files: desktop entries' PNGs, packaged apps' logos (#1800)
    ${CMAKE_SOURCE_DIR}/src/Platform/IconImageFile.cpp
    # Marker glyphs for the value strip and series, drawn by test_FillPlotLayout.cpp and
    # test_ChartGeometryBudget.cpp under a live ImGui context
    ${CMAKE_SOURCE_DIR}/src/UI/ChartLegend.cpp
    # A table cell's text, ellipsized with its full text as a tooltip when clipped (#914, #1920):
    # every table draws its cells with it; test_CellText.cpp runs it headless
    ${CMAKE_SOURCE_DIR}/src/UI/CellText.cpp
    # Measures font files with FreeType (linked below), no ImGui context needed (#1201)
    ${CMAKE_SOURCE_DIR}/src/UI/TabularDigits.cpp
    # Stub: satisfies Theme symbols referenced by UserConfig.cpp without a live ImGui context
    ${CMAKE_CURRENT_SOURCE_DIR}/Mocks/ThemeStub.cpp
    ${PLATFORM_SRC_UNDER_TEST}
)

# The Theme stub defines Theme::get() & co. with the same names (and bodies) as src/UI/Theme.cpp.
# With honest coverage (#1131) the report merges the test binary with the app binary, and LLVM matches
# profile counters by function name and hash, not by binary -- so stub executions were credited to the
# production Theme.cpp, which no test runs. Leave the stub uninstrumented; Theme.cpp keeps its coverage.
if(TASKSMACK_ENABLE_COVERAGE)
    if(CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
        set(TASKSMACK_NO_COVERAGE_FLAGS "/clang:-fno-profile-instr-generate" "/clang:-fno-coverage-mapping")
    else()
        set(TASKSMACK_NO_COVERAGE_FLAGS -fno-profile-instr-generate -fno-coverage-mapping)
    endif()
    set_source_files_properties(${CMAKE_CURRENT_SOURCE_DIR}/Mocks/ThemeStub.cpp PROPERTIES COMPILE_OPTIONS "${TASKSMACK_NO_COVERAGE_FLAGS}")
endif()

target_include_directories(TaskSmackTests PRIVATE
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}  # For tests/Mocks includes
    ${CMAKE_SOURCE_DIR}/benchmarks  # For AllocationCounter.h and ProcessTreeFixture.h (no Google Benchmark dependency)
    ${CMAKE_BINARY_DIR}/generated  # For generated version.h
    ${imgui_SOURCE_DIR}
    ${imgui_SOURCE_DIR}/backends
    ${imgui_SOURCE_DIR}/misc/cpp
    ${implot_SOURCE_DIR}
    ${CMAKE_BINARY_DIR}/gladsources/include  # For glad/gl.h
)
target_include_directories(TaskSmackTests SYSTEM PRIVATE ${stb_SOURCE_DIR})  # For IconLoader.cpp

target_link_libraries(TaskSmackTests PRIVATE
    gtest
    gmock
    rapidcheck_gtest  # property-based tests (#139)
    spdlog::spdlog_header_only
    tomlplusplus::tomlplusplus
    SDL3::SDL3
    glad_gl_core_33
    Freetype::Freetype  # For TabularDigits.cpp
    # test_TabLabel.cpp checks labels against ImGui's own ImHashStr() (no ImGui context needed);
    # test_ProcessTableSettingsRoundTrip.cpp runs headless ImGui frames to load saved table layouts.
    imgui_lib
    # test_ChartGeometryBudget.cpp renders the real ImPlot charts headless to count their geometry (#1421).
    implot_lib
)
tasksmack_apply_linux_toolchain(TaskSmackTests)

# Platform-specific library linking
if(UNIX AND NOT APPLE)
    # tasksmack_sdbus: libsystemd and TASKSMACK_HAS_SDBUS when found, as for the app (#1525). No X11:
    # Core/X11WindowManager.cpp dlopen()s libX11, as for the app and the benchmarks (#1702).
    target_link_libraries(TaskSmackTests PRIVATE ${CMAKE_DL_LIBS} tasksmack_sdbus tasksmack_curl)
    # The eBPF UDP byte counter (#3366; its loader is among the platform sources, #3580): libbpf, and the embedded BPF
    # object it opens.
    target_link_libraries(TaskSmackTests PRIVATE tasksmack_bpf)
    add_dependencies(TaskSmackTests tasksmack_bpf_object)

    add_library(TaskSmackNVMLMock SHARED
        Mocks/NVMLMock.cpp
    )
    target_include_directories(TaskSmackNVMLMock PRIVATE
        ${CMAKE_SOURCE_DIR}/src
    )
    set_target_properties(TaskSmackNVMLMock PROPERTIES
        PREFIX ""
        SUFFIX ""
        OUTPUT_NAME "libnvidia-ml.so.1"
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/mocks"
    )
    tasksmack_apply_default_warnings(TaskSmackNVMLMock)
    tasksmack_apply_text_encoding(TaskSmackNVMLMock)

    add_library(TaskSmackROCmMock SHARED
        Mocks/ROCmMock.cpp
    )
    target_include_directories(TaskSmackROCmMock PRIVATE
        ${CMAKE_SOURCE_DIR}/src
    )
    set_target_properties(TaskSmackROCmMock PROPERTIES
        PREFIX ""
        SUFFIX ""
        OUTPUT_NAME "librocm_smi64.so.6"
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/mocks"
    )
    tasksmack_apply_default_warnings(TaskSmackROCmMock)
    tasksmack_apply_text_encoding(TaskSmackROCmMock)

    # The mocks stay uninstrumented, like the Theme stub: they are test code, outside the report. Each
    # instrumented library would carry its own profile runtime, which in continuous mode (%c, #3221)
    # maps the same profile file as the test binary, and the test died of SIGBUS once one was loaded.
    if(TASKSMACK_ENABLE_COVERAGE)
        foreach(mock TaskSmackNVMLMock TaskSmackROCmMock)
            target_compile_options(${mock} PRIVATE ${TASKSMACK_NO_COVERAGE_FLAGS})
            target_link_options(${mock} PRIVATE ${TASKSMACK_NO_COVERAGE_FLAGS})
        endforeach()
    endif()

    add_dependencies(TaskSmackTests TaskSmackNVMLMock TaskSmackROCmMock)
    target_compile_definitions(TaskSmackTests PRIVATE
        TASKSMACK_TEST_GPU_MOCK_DIR="${CMAKE_CURRENT_BINARY_DIR}/mocks"
    )
endif()

# test_BrokerProtocol.cpp checks fuzz_broker_protocol's seeds: one per message kind, each decoding (#2643).
target_compile_definitions(TaskSmackTests PRIVATE
    TASKSMACK_BROKER_FUZZ_CORPUS_DIR="${CMAKE_SOURCE_DIR}/tests/fuzz/corpus/fuzz_broker_protocol"
    TASKSMACK_SMBIOS_FUZZ_CORPUS_DIR="${CMAKE_SOURCE_DIR}/tests/fuzz/corpus/fuzz_smbios" # test_SmbiosParser.cpp (#3848)
)

# test_BrokerHelper.cpp runs TaskSmackHelper.exe directly, unelevated, as this user (#2517). The helper
# serves only the TaskSmack.exe beside it that started it, from an install its user can't change (#2549).
# The tests copy the helper and TaskSmackHelperTestParent.exe, as TaskSmack.exe, into a folder of their
# own, which that starts the helper from through HelperLauncher, with CreateProcessW in place of "runas",
# just as a program trying to use the helper on its own would: the helper must refuse it. Nothing is
# elevated, no prompt raised.
if(TARGET TaskSmackHelper)
    add_executable(TaskSmackHelperTestParent
        Platform/HelperTestParent.cpp
        ${CMAKE_SOURCE_DIR}/src/Platform/Windows/HelperLauncher.cpp
        ${CMAKE_SOURCE_DIR}/src/Platform/BrokerProtocol.cpp
        ${CMAKE_SOURCE_DIR}/src/Platform/Windows/PipeBroker.cpp
        ${CMAKE_SOURCE_DIR}/src/Platform/Windows/BrokerHelper.cpp
        ${CMAKE_SOURCE_DIR}/src/Platform/Windows/BrokerPipe.cpp
        ${CMAKE_SOURCE_DIR}/src/Platform/Windows/BrokerPipeServer.cpp
        ${CMAKE_SOURCE_DIR}/src/Platform/Windows/WindowsElevation.cpp # HelperLauncher::availability()
        ${CMAKE_SOURCE_DIR}/src/Platform/Windows/WindowsSecurityOwners.cpp # BrokerHelper's TrustedInstaller check (#4368)
        ${CMAKE_SOURCE_DIR}/src/Platform/Windows/OrdinalCase.cpp # BrokerHelper's path comparisons (#4368)
        ${CMAKE_SOURCE_DIR}/src/Platform/Windows/WindowsProcessIdentity.cpp
        ${CMAKE_SOURCE_DIR}/src/Platform/Windows/WinString.cpp
        ${CMAKE_SOURCE_DIR}/src/Platform/ThreadName.cpp # PipeBroker names its launch thread (#2768)
    )
    target_compile_features(TaskSmackHelperTestParent PRIVATE cxx_std_23)
    tasksmack_apply_default_warnings(TaskSmackHelperTestParent)
    tasksmack_apply_text_encoding(TaskSmackHelperTestParent)
    tasksmack_apply_windows_platform(TaskSmackHelperTestParent)
    target_include_directories(TaskSmackHelperTestParent PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_BINARY_DIR}/generated)
    target_link_libraries(TaskSmackHelperTestParent PRIVATE spdlog::spdlog_header_only)

    add_dependencies(TaskSmackTests TaskSmackHelper TaskSmackHelperTestParent)
    target_compile_definitions(TaskSmackTests PRIVATE
        TASKSMACK_WINDOWS_HELPER_PATH="$<TARGET_FILE:TaskSmackHelper>"
        TASKSMACK_WINDOWS_HELPER_TEST_PARENT_PATH="$<TARGET_FILE:TaskSmackHelperTestParent>"
        # Whether the helper and TaskSmack.exe are built with CFG and CETCOMPAT, which the tests then check they
        # have (#2557, #3897; tasksmack_apply_privileged_hardening)
        $<$<BOOL:${TASKSMACK_WINDOWS_HARDENED}>:TASKSMACK_WINDOWS_HARDENED>
    )

    # The CI real-system tests' copy of the helper (#3489, test_CiRealSystemHelper.cpp): the same sources,
    # definitions and libraries as TaskSmackHelper.exe, but a session that ends after 3 s idle instead of five
    # minutes (TASKSMACK_HELPER_TEST_IDLE_TIMEOUT_MS, HelperMain.cpp), so the idle exit is seen for real. Test
    # code only: nothing ships it, and it has no version resource or CFG of its own. Everything else is the
    # helper's own setup (tasksmack_configure_windows_helper(), CMakeLists.txt, #3902).
    add_executable(TaskSmackHelperShortIdle WIN32 ${TASKSMACK_WINDOWS_HELPER_SOURCES})
    tasksmack_configure_windows_helper(TaskSmackHelperShortIdle)
    target_compile_definitions(TaskSmackHelperShortIdle PRIVATE TASKSMACK_HELPER_TEST_IDLE_TIMEOUT_MS=3000)
    add_dependencies(TaskSmackTests TaskSmackHelperShortIdle)
    target_compile_definitions(TaskSmackTests PRIVATE
        TASKSMACK_WINDOWS_HELPER_SHORT_IDLE_PATH="$<TARGET_FILE:TaskSmackHelperShortIdle>"
    )
endif()

# TaskSmackCiStub.exe (#3489): the idle program the CI real-system tests start through the shell, show in
# Explorer and act on. It only sleeps, and every test ends it.
if(WIN32)
    add_executable(TaskSmackCiStub WIN32 Support/CiStub.cpp)
    target_compile_features(TaskSmackCiStub PRIVATE cxx_std_23)
    tasksmack_apply_default_warnings(TaskSmackCiStub)
    tasksmack_apply_text_encoding(TaskSmackCiStub)
    tasksmack_apply_windows_platform(TaskSmackCiStub)
    add_dependencies(TaskSmackTests TaskSmackCiStub)
    target_compile_definitions(TaskSmackTests PRIVATE TASKSMACK_CI_STUB_PATH="$<TARGET_FILE:TaskSmackCiStub>")

    # TaskSmackCiStubRelocated.exe (#4075): the same idle program, linked without ASLR at a preferred base Windows
    # always has taken (0x7FFE0000, the shared user data page), so Windows relocates it and its image isn't at its
    # entry point, as a .NET Framework executable's isn't. test_CiRealSystemImageMatch.cpp binds it by Windows' answer.
    # x64 only: ARM64 requires ASLR, so the linker refuses /DYNAMICBASE:NO there, and an ASLR image's section is made at
    # its random base, where its entry point is mapped; the test isn't built for ARM64. Decided from what the compiler
    # targets, as cmake/Packaging.cmake does, not CMAKE_SYSTEM_PROCESSOR (AMD64 for an emulated x64 CMake on ARM64).
    block(SCOPE_FOR VARIABLES PROPAGATE TASKSMACK_TESTS_TARGET_ARM64)
        include(CheckCXXSourceCompiles)
        set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
        check_cxx_source_compiles(
            "#if !defined(__aarch64__) && !defined(_M_ARM64)
#error not ARM64
#endif
int main() { return 0; }"
            TASKSMACK_TESTS_TARGET_ARM64)
    endblock()
    if(NOT TASKSMACK_TESTS_TARGET_ARM64)
        add_executable(TaskSmackCiStubRelocated WIN32 Support/CiStub.cpp)
        target_compile_features(TaskSmackCiStubRelocated PRIVATE cxx_std_23)
        tasksmack_apply_default_warnings(TaskSmackCiStubRelocated)
        tasksmack_apply_text_encoding(TaskSmackCiStubRelocated)
        tasksmack_apply_windows_platform(TaskSmackCiStubRelocated)
        target_link_options(TaskSmackCiStubRelocated PRIVATE "LINKER:/BASE:0x7FFE0000" "LINKER:/DYNAMICBASE:NO" "LINKER:/FIXED:NO")
        add_dependencies(TaskSmackTests TaskSmackCiStubRelocated)
        target_compile_definitions(TaskSmackTests PRIVATE TASKSMACK_CI_STUB_RELOCATED_PATH="$<TARGET_FILE:TaskSmackCiStubRelocated>")
    endif()

    # TaskSmackCiStubDll.dll (#3897): no exports, and a DllMain that refuses to load. test_CiRealSystemWindowsApp.cpp
    # puts it beside a scratch TaskSmack.exe as version.dll, which TaskSmack must never load (/DEPENDENTLOADFLAG).
    add_library(TaskSmackCiStubDll MODULE Support/CiStubDll.cpp)
    target_compile_features(TaskSmackCiStubDll PRIVATE cxx_std_23)
    tasksmack_apply_default_warnings(TaskSmackCiStubDll)
    tasksmack_apply_text_encoding(TaskSmackCiStubDll)
    tasksmack_apply_windows_definitions(TaskSmackCiStubDll)
    add_dependencies(TaskSmackTests TaskSmackCiStubDll)
    target_compile_definitions(TaskSmackTests PRIVATE TASKSMACK_CI_STUB_DLL_PATH="$<TARGET_FILE:TaskSmackCiStubDll>")

    # TaskSmackCiService.exe (#3490): the throwaway service the CI real-system service tests install, control
    # through the real WindowsServiceActions and delete. It only reports itself running until it is stopped.
    add_executable(TaskSmackCiService WIN32 Support/CiService.cpp)
    target_compile_features(TaskSmackCiService PRIVATE cxx_std_23)
    tasksmack_apply_default_warnings(TaskSmackCiService)
    tasksmack_apply_text_encoding(TaskSmackCiService)
    tasksmack_apply_windows_platform(TaskSmackCiService)
    add_dependencies(TaskSmackTests TaskSmackCiService)
    target_compile_definitions(TaskSmackTests PRIVATE TASKSMACK_CI_SERVICE_PATH="$<TARGET_FILE:TaskSmackCiService>")

    # TaskSmack.exe itself (#3490), which test_CiRealSystemWindowsApp.cpp copies and starts on the runner. Only its
    # path: CI's build makes every target, and a TaskSmackTests build of its own needn't relink the app for tests
    # that skip off the runner (a missing copy fails them there).
    target_compile_definitions(TaskSmackTests PRIVATE TASKSMACK_APP_PATH="$<TARGET_FILE:TaskSmack>")
endif()

# test_BundledThemes.cpp checks the shipped theme files themselves, from the source tree.
target_compile_definitions(TaskSmackTests PRIVATE TASKSMACK_SOURCE_THEMES_DIR="${CMAKE_SOURCE_DIR}/assets/themes"
                                                  TASKSMACK_SOURCE_ASSETS_DIR="${CMAKE_SOURCE_DIR}/assets")
# test_UserConfigPersistence.cpp loads a config.toml saved by the released v0.8.0 (#2725).
target_compile_definitions(TaskSmackTests PRIVATE TASKSMACK_APP_TEST_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/App/fixtures")
# The app's assets beside the test binaries, as the app has them beside itself (CMakeLists.txt): the
# real-display tests then run UILayer with the app's fonts, title font, chrome icon font and window icon
# instead of ImGui's built-in font and no icon ("Failed to load icon ... tests/assets/icons"), so the title
# bar is drawn and pressed as users see it (#1954).
# One target copies them, and both test binaries (in the same directory) depend on it: a POST_BUILD copy
# on each raced when Ninja linked the two at once, and Windows failed the build on a file the other copy
# held open ("Permission denied", #3208). copy_directory_if_different keeps an up-to-date build cheap.
add_custom_target(TaskSmackTestAssets
    COMMAND ${CMAKE_COMMAND} -E copy_directory_if_different "${CMAKE_SOURCE_DIR}/assets/fonts" "$<TARGET_FILE_DIR:TaskSmackTests>/assets/fonts"
    COMMAND ${CMAKE_COMMAND} -E copy_directory_if_different "${CMAKE_SOURCE_DIR}/assets/icons" "$<TARGET_FILE_DIR:TaskSmackTests>/assets/icons"
    COMMAND ${CMAKE_COMMAND} -E copy_directory_if_different "${CMAKE_SOURCE_DIR}/assets/themes" "$<TARGET_FILE_DIR:TaskSmackTests>/assets/themes"
    COMMENT "Copying assets (fonts, icons, themes) beside the test binaries"
    VERBATIM
)
add_dependencies(TaskSmackTests TaskSmackTestAssets)

if(WIN32)
    # The same Windows definitions and system libraries as the app's targets, from the one list in
    # the root CMakeLists.txt (#1702), so a library the platform sources gain links here too.
    tasksmack_apply_windows_platform(TaskSmackTests)
    # The tests also link these, beyond the app's list; kept here so the app's link line is unchanged.
    target_link_libraries(TaskSmackTests PRIVATE
        dxguid # tests/Mocks/WindowsDXCoreFake.h: the SDK's DXCore interface and hardware-type GUIDs (#2039)
        pdh
        psapi
        userenv
    )
endif()

tasksmack_apply_default_warnings(TaskSmackTests)
tasksmack_apply_text_encoding(TaskSmackTests)
tasksmack_apply_stl_hardening(TaskSmackTests) # the standard library's checks, as the app ships with them (#3900, #4341)

# Precompiled headers for tests (speeds up compilation)
if(TASKSMACK_ENABLE_PCH)
    include(../cmake/TestPrecompiledHeaders.cmake)
    target_precompile_headers(TaskSmackTests PRIVATE ${TASKSMACK_TEST_PCH_HEADERS})
endif()

# One ctest entry per gtest suite, not per case (#1871): see cmake/GTestSuites.cmake. Most suites take
# well under a second in one Windows debug process. ApplicationTest, about 12 s of many cases that
# each open a window, is split so it isn't a long pole for `ctest -j`. The next slowest are about 8 s
# and are one or two slow cases (SyntheticWorkloadTest.SystemBusyCoversProcessWorkWithinCapacity,
# WindowsSystemInfoProbeTest's driver reads), which shards would not split.
#
# An entry's TIMEOUT covers its whole suite, so it is set here rather than left to the CI steps'
# per-entry --timeout (60 s, 120 s under the sanitizers), which was sized for one case: a suite under
# TSan can run several times its debug time. It still ends a hung suite.
set(TASKSMACK_GTEST_PROPERTIES TIMEOUT 300)
# The suite list is read when a binary links (`--gtest_list_tests`, a build step, so ninja runs it beside
# the other links). Its 30 s default cap failed the Build step of an otherwise green PR on a loaded
# windows-2025 runner (#2838, run 39880473743: TaskSmackThemeTests and TaskSmackAppTests both
# "terminated due to timeout" while the three big executables linked at once; the same tree lists its
# tests in under a second alone). Listing only loads the debug binary and runs its static initialisers,
# so this is load-time headroom, not a test timeout; a real hang still fails the build, 90 s later.
set(TASKSMACK_GTEST_DISCOVERY_TIMEOUT 120)
if(NOT WIN32)
    # Prepend the mocks directory to LD_LIBRARY_PATH before the test process starts so
    # dlopen("libnvidia-ml.so.1") and dlopen("librocm_smi64.so.6") find the mock shared
    # libraries built in the mocks/ directory. The dynamic linker caches LD_LIBRARY_PATH at
    # process startup; runtime setenv() does not affect subsequent dlopen() calls, so the
    # path must be injected via CTest's ENVIRONMENT_MODIFICATION test property.
    # ENVIRONMENT_MODIFICATION prepends rather than replacing, preserving any SDL/driver/system
    # library paths already set by the developer or CI runner.
    list(APPEND TASKSMACK_GTEST_PROPERTIES
        ENVIRONMENT_MODIFICATION "LD_LIBRARY_PATH=path_list_prepend:${CMAKE_CURRENT_BINARY_DIR}/mocks")
endif()
# On Windows, ImGui's clipboard is the system clipboard, which every process shares: suites that
# copy and read it back take turns, or one reads what another just wrote.
tasksmack_gtest_add_suites(TaskSmackTests
    DISCOVERY_TIMEOUT ${TASKSMACK_GTEST_DISCOVERY_TIMEOUT}
    SHARDS ApplicationTest=3
    PROPERTIES ${TASKSMACK_GTEST_PROPERTIES}
    SUITE_PROPERTIES
        HistoryChartCsvRenderTest RESOURCE_LOCK clipboard
        ProcessesPanelRenderTest RESOURCE_LOCK clipboard
        SystemInfoPanelRenderTest RESOURCE_LOCK clipboard
)

# The real UI::Theme (#1547), in its own executable: TaskSmackTests links Mocks/ThemeStub.cpp, which
# defines the same symbols, so Theme.cpp can't be linked there. Headless ImGui/ImPlot, no SDL or GL.
add_executable(TaskSmackThemeTests
    ${THEME_REAL_TEST_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/UI/Theme.cpp
    ${CMAKE_SOURCE_DIR}/src/UI/ThemeLoader.cpp
    # The app's fonts registered with the real Theme (test_FontLoading.cpp)
    ${CMAKE_SOURCE_DIR}/src/UI/FontLoading.cpp
    ${CMAKE_SOURCE_DIR}/src/UI/TabularDigits.cpp
)
target_include_directories(TaskSmackThemeTests PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_BINARY_DIR}/generated)  # FallbackTheme.h
target_link_libraries(TaskSmackThemeTests PRIVATE gtest gtest_main spdlog::spdlog_header_only tomlplusplus::tomlplusplus imgui_lib implot_lib
                      Freetype::Freetype) # TabularDigits.cpp
target_compile_definitions(TaskSmackThemeTests PRIVATE TASKSMACK_SOURCE_THEMES_DIR="${CMAKE_SOURCE_DIR}/assets/themes"
                                                       TASKSMACK_SOURCE_ASSETS_DIR="${CMAKE_SOURCE_DIR}/assets")
if(WIN32)
    # ThemeLoader.cpp's filesystem errors go through Core::errorCodeText(), which formats Win32 errors (#4308)
    target_sources(TaskSmackThemeTests PRIVATE ${CMAKE_SOURCE_DIR}/src/Platform/Windows/WinString.cpp)
    target_compile_definitions(TaskSmackThemeTests PRIVATE NOMINMAX) # WinString.cpp includes <windows.h>, as the app's targets build it
endif()
tasksmack_apply_linux_toolchain(TaskSmackThemeTests)
tasksmack_apply_default_warnings(TaskSmackThemeTests)
tasksmack_apply_text_encoding(TaskSmackThemeTests)
tasksmack_apply_stl_hardening(TaskSmackThemeTests) # the standard library's checks, as the app ships with them (#3900, #4341)
tasksmack_gtest_add_suites(TaskSmackThemeTests DISCOVERY_TIMEOUT ${TASKSMACK_GTEST_DISCOVERY_TIMEOUT} PROPERTIES TIMEOUT 300)

# Tests that need the whole app (#1395): a real Core::Application with the real UI::Theme, UILayer and
# TitleBarLayer on a display. Built from the app's own objects (TaskSmackApp, everything but main()),
# the way the benchmarks are, so it links what the app links. tools/coverage.sh runs it too: its
# counters match the app binary's functions by name and hash, so they count for the app's files.
add_executable(TaskSmackAppTests
    App/AppTestsMain.cpp  # its own main(): a temporary TASKSMACK_CONFIG_DIR before any test runs
    ${APP_REAL_TEST_SOURCES}
    $<TARGET_OBJECTS:TaskSmackApp>
)
tasksmack_configure_app_target(TaskSmackAppTests)
tasksmack_apply_stl_hardening(TaskSmackAppTests) # the standard library's checks, as the app ships with them (#3900, #4341)
target_include_directories(TaskSmackAppTests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})  # Core/HeadlessVideoDriverTestUtils.h
target_link_libraries(TaskSmackAppTests PRIVATE gtest)
target_compile_definitions(TaskSmackAppTests PRIVATE TASKSMACK_SOURCE_THEMES_DIR="${CMAKE_SOURCE_DIR}/assets/themes"
                                                     # test_UiLayersOnDisplay.cpp's first-run golden config.toml (#2727)
                                                     TASKSMACK_APP_TEST_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/App/fixtures")
# The real-display tests are in this binary: the same assets beside it (see TaskSmackTests above), so
# building this target alone still runs them with the app's fonts and icon (#1954). It sits in the same
# directory as TaskSmackTests, so it shares that copy rather than racing it (#3208).
add_dependencies(TaskSmackAppTests TaskSmackTestAssets)
# The UI scenarios (#2711) run on a synthetic machine, the same on every runner; TASKSMACK_SYNTHETIC is read
# once per process, and each suite is its own process. TASKSMACK_UI_CAPTURE_DIR, when set, passes through.
# The on-display suites open real windows and, since #2717, drive every resize edge live: 35-40 s on a
# windows-2025 runner, which a slow one pushed past the CI steps' 60 s --timeout (main 82d9b173). The
# same whole-suite limit as every other executable's entries.
tasksmack_gtest_add_suites(TaskSmackAppTests
    DISCOVERY_TIMEOUT ${TASKSMACK_GTEST_DISCOVERY_TIMEOUT}
    PROPERTIES TIMEOUT 300
    # UiScenarioTest also runs alone (RUN_SERIAL): it drives the mouse, and on Windows the cursor and the
    # window under it are the desktop's, so another on-display suite's window opened beside it took the
    # pointer's hover and its drags failed when ctest ran them in parallel.
    SUITE_PROPERTIES
        UiScenarioTest ENVIRONMENT "TASKSMACK_SYNTHETIC=processes=120,seed=2711"
        UiScenarioTest RUN_SERIAL TRUE)

# The headless PGO UI training driver (#880) runs its whole plan for a few frames and exits 0: every
# main tab drawn by the real panels, with no window, once on the real probes and once on a small
# synthetic machine. It fails if a workload never brought its tab forward. No PGO toolchain needed.
if(TARGET TaskSmackUiTraining)
    add_test(NAME UiTrainingSmokeReal
        COMMAND $<TARGET_FILE:TaskSmackUiTraining> --probes real --frames 100 --fps 0)
    add_test(NAME UiTrainingSmokeSynthetic
        COMMAND $<TARGET_FILE:TaskSmackUiTraining> --synthetic processes=300,history=60 --frames 100 --fps 0)
    set_tests_properties(UiTrainingSmokeReal UiTrainingSmokeSynthetic PROPERTIES TIMEOUT 180 LABELS "ui-training")
endif()
