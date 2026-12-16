#!/usr/bin/env bash
# Common shell functions for TaskSmack build tools
# Source this file in other scripts: source "$(dirname "$0")/common.sh"
set -euo pipefail

# The tests that act on the machine only as root (#3836): CI's PR root step (.github/workflows/reusable-build-test.yml)
# and tools/coverage.sh's root pass both run exactly these, under sudo. Each suite skips when not root. A root suite
# added later goes here, once.
root_test_filter() {
    printf '%s\n' 'DetachedSpawnTest.AsRoot*:*/UdpByteCounterRootTest.*:UdpTrafficCollectorRootTest.*:SessionUserRootTest.*:RootCapabilitiesRootTest.*:LinuxProcessActionsRootTest.*:RootDumpFolderRootTest.*:RootEnvironmentRootTest.*:UserConfigRootTest.*:NetlinkSocketStatsRootTest.*:LinuxHeldFolderRootTest.*'
}

# Check if a command exists and provide installation instructions if missing
# Usage: check_command "cmake" "apt install cmake"
# Returns: 0 if command exists, 1 if not found
check_command() {
    local cmd="$1"
    local install_msg="$2"
    if ! command -v "$cmd" &>/dev/null; then
        echo "Error: $cmd not found. Install via: $install_msg" >&2
        return 1
    fi
    return 0
}

# Validate build prerequisites (cmake, ninja, clang++)
# Returns: 0 if all prerequisites are met, 1 otherwise
validate_build_prereqs() {
    check_command cmake "apt install cmake" || return 1
    check_command ninja "apt install ninja-build" || return 1
    # Use the version-aware finder so the check stays valid after LLVM upgrades.
    local clangpp
    clangpp="$(find_llvm_tool "clang++" 2>/dev/null || true)"
    if [[ -z "$clangpp" ]]; then
        echo "Error: clang++ not found. Install via: apt install clang-23 lld-23 (or later)" >&2
        return 1
    fi
    local clangpp_version
    clangpp_version="$(get_llvm_tool_major_version "$clangpp" 2>/dev/null || true)"
    if [[ -z "$clangpp_version" || "$clangpp_version" -lt 23 ]]; then
        echo "Error: clang++ >= 23 required, found: ${clangpp_version:-unknown} ($clangpp)" >&2
        return 1
    fi
    return 0
}

# Validate coverage prerequisites (llvm-cov, llvm-profdata), found as coverage.sh then runs them: with
# find_llvm_tool(), the LLVM folders before PATH (#4711). A --minimal setup-dev.sh installs llvm-23 but registers no
# unversioned llvm-cov or llvm-profdata, and a PATH-only check refused it with every binary present. Held to the
# clang floor as validate_build_prereqs() is, and the hint names the versioned package (apt's llvm is older).
# Returns: 0 if all prerequisites are met, 1 otherwise
validate_coverage_prereqs() {
    local tool path version
    for tool in llvm-cov llvm-profdata; do
        path="$(find_llvm_tool "$tool" 2>/dev/null || true)"
        if [[ -z "$path" ]]; then
            echo "Error: $tool not found. Install via: apt install llvm-23" >&2
            return 1
        fi
        version="$(get_llvm_tool_major_version "$path" 2>/dev/null || true)"
        if [[ -z "$version" || "$version" -lt 23 ]]; then
            echo "Error: $tool >= 23 required, found: ${version:-unknown} ($path). Install via: apt install llvm-23" >&2
            return 1
        fi
    done
    return 0
}

# Find LLVM tool (tries versioned paths first, then PATH)
# Usage: find_llvm_tool "clang-format"
# Returns: path to tool or empty string if not found
# TASKSMACK_LLVM_LIB_ROOT stands in for /usr/lib, for tests (tests/tools/test_check_prereqs_sh.py, #4705).
find_llvm_tool() {
    local tool="$1"
    local root="${TASKSMACK_LLVM_LIB_ROOT:-/usr/lib}"

    # Try versioned LLVM installations first
    for ver in 23 22 21 20 19 18 17; do
        if [[ -x "$root/llvm-$ver/bin/$tool" ]]; then
            echo "$root/llvm-$ver/bin/$tool"
            return 0
        fi
    done

    # Fall back to PATH
    if command -v "$tool" &>/dev/null; then
        command -v "$tool"
        return 0
    fi

    return 1
}

# Print the LLVM major version for the given executable path.
get_llvm_tool_major_version() {
    local tool_path="$1"
    "$tool_path" --version 2>/dev/null | grep -oE 'version [0-9]+' | grep -oE '[0-9]+' | head -1
}

# Print $1 without its carriage returns and leading or trailing whitespace. For a value a native
# Windows tool printed: Windows Python's print() ends the line with CRLF, and $(...) drops only the LF
# in MSYS2 and Cygwin bash builds without Git for Windows' patch (#3517).
# Usage: value="$(strip_native_output "$("$tool" ...)")"
strip_native_output() {
    local value="${1//$'\r'/}"
    value="${value#"${value%%[![:space:]]*}"}"
    value="${value%"${value##*[![:space:]]}"}"
    printf '%s' "$value"
}

# Returns 0 if the given executable exists and is Python >= 3.14 (project minimum).
# Usage: _python_meets_min python3
_python_meets_min() {
    local exe="$1"
    command -v "$exe" &>/dev/null || return 1
    local ver
    ver="$("$exe" -c 'import sys; print(f"{sys.version_info.major}.{sys.version_info.minor}")')" || return 1
    ver="$(strip_native_output "$ver")"
    [[ "$ver" =~ ^[0-9]+\.[0-9]+$ ]] || return 1
    local major="${ver%%.*}" minor="${ver##*.}"
    (( major > 3 || (major == 3 && minor >= 14) ))
}

# Find the first Python >= 3.14 interpreter in the project venv or PATH.
# Order: the POSIX venv (.venv/bin/python), the Windows venv that setup-dev.ps1 creates
# (.venv/Scripts/python.exe, used from Git Bash; #2276), then python3.15 (the version setup-dev.sh installs),
# python3.14, python3, python on PATH. 3.14 stays the minimum: the lockfiles install on both, and it's Ubuntu 26.04's.
# The Windows venv is a candidate only on a Windows bash (Git Bash, MSYS2 or Cygwin: OSTYPE msys*
# or cygwin*, and recent Git for Windows reports cygwin), the split
# cmake/Dependencies.cmake makes on CMAKE_HOST_WIN32. In WSL, a checkout shared with Windows has
# that python.exe too, and interop runs it, but it reads Linux paths as C:\mnt\... (#2411).
# The version check also rules out the Microsoft Store python3/python stub, which is not 3.14+.
# Prints the resolved filesystem path on success; returns 1 if no qualifying interpreter found.
find_python() {
    local exe
    local common_dir repo_root
    common_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
    repo_root="$(cd "${common_dir}/.." && pwd)"
    local -a candidates=("${repo_root}/.venv/bin/python")
    case "${OSTYPE:-}" in
        msys* | cygwin*) candidates+=("${repo_root}/.venv/Scripts/python.exe") ;;
    esac
    for exe in "${candidates[@]}" python3.15 python3.14 python3 python; do
        if _python_meets_min "$exe"; then
            command -v "$exe"
            return 0
        fi
    done
    return 1
}

# Print the LLVM major version CI pins: the mirrors-clang-format `rev:` in .pre-commit-config.yaml,
# which moves with the LLVM_VERSION the CI workflows install. Prints nothing if it can't be read. The rev is a
# commit with its tag in a `# frozen: v23.1.5` comment (#3824), which is read first; a plain `rev: v23.1.5` too.
pinned_llvm_major() {
    local common_dir config line
    common_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
    config="${common_dir}/../.pre-commit-config.yaml"
    [[ -f "$config" ]] || return 0
    line="$(grep -A1 'mirrors-clang-format' "$config" | grep 'rev:' | head -1 || true)"
    if [[ "$line" =~ frozen:\ *v?([0-9]+)\. ]] || [[ "$line" =~ rev:\ *v?([0-9]+)\. ]]; then
        printf '%s\n' "${BASH_REMATCH[1]}"
    fi
}

# Warn when an LLVM tool's major version differs from the one CI pins (pinned_llvm_major).
# Different majors can format the same code differently or report different clang-tidy findings,
# so a failure from check-format.sh or clang-tidy.sh, or a rewrite by clang-format.sh, may be the
# toolchain rather than the tree (#916). Never fails; prints to stderr only.
# Usage: warn_llvm_version_skew "/usr/bin/clang-format" "clang-format"
warn_llvm_version_skew() {
    local tool_path="$1" name="$2"
    local pinned local_version
    pinned="$(pinned_llvm_major)"
    local_version="$(get_llvm_tool_major_version "$tool_path" || true)"
    if [[ -n "$pinned" && -n "$local_version" && "$pinned" != "$local_version" ]]; then
        echo "Warning: $tool_path is $name $local_version, but CI pins LLVM $pinned (.pre-commit-config.yaml)." >&2
        if [[ "$name" == "clang-format" ]]; then
            echo "         Results can differ from CI; 'pre-commit run clang-format --all-files' uses the pinned version." >&2
        else
            echo "         Results can differ from CI; install $name-$pinned for CI-identical results." >&2
        fi
    fi
    return 0
}

# The directories holding C++ sources that the format scripts check and format. pre-commit's
# clang-format hook formats every C++ file in the repo, and these are the directories that have any.
# shellcheck disable=SC2034  # used by the scripts that source this file
FORMAT_DIRS=(src tests benchmarks)

# The C++ sources (*.cpp, *.h) the format scripts check and format, NUL-separated full paths: every
# one under FORMAT_DIRS, less any inside a build or .git directory. find runs from the root, so its
# -path patterns see the path relative to it, never the full path: a checkout that itself sits under a
# folder named build (/build/tasksmack) still finds its files (#3528). Get-FormatSourceFile in
# common.ps1 is the twin.
# Usage: list_format_files "/path/to/repo"
list_format_files() {
    local root="$1" file
    (cd "$root" && find "${FORMAT_DIRS[@]}" -type f \( -name "*.cpp" -o -name "*.h" \) \
        ! -path "*/build/*" ! -path "*/.git/*" -print0 2>/dev/null || true) |
        while IFS= read -r -d '' file; do
            printf '%s/%s\0' "$root" "$file"
        done
}

# The -ignore-filename-regex llvm-cov gets in tools/coverage.sh: generated and third-party sources
# (any _deps or .cache directory) and the project's own build, tests and benchmarks directories. Those
# three are anchored at the root: llvm-cov matches the whole recorded path, so an unanchored "build"
# or "tests" segment matched a checkout under such a folder and left every file out of the report
# (#3528). The root is matched as given and as its physical path (symlinks resolved), since CMake may
# record either. Get-CoverageIgnoreRegex in common.ps1 is the twin.
# Usage: coverage_ignore_regex "/path/to/repo"
coverage_ignore_regex() {
    local root="$1" physical roots
    physical="$(cd "$root" && pwd -P)"
    roots="$(printf '%s' "$root" | sed 's/[][\.^$|?*+(){}]/\\&/g')"
    if [[ "$physical" != "$root" ]]; then
        roots="${roots}|$(printf '%s' "$physical" | sed 's/[][\.^$|?*+(){}]/\\&/g')"
    fi
    printf '^(%s)/(build|tests|benchmarks)/|/(_deps|\\.cache)/' "$roots"
}

# List the files this branch changes, for the --changed-only modes of clang-format.sh and
# clang-tidy.sh: everything that differs from the merge-base with origin/main (or local main) --
# commits already on the branch, staged and unstaged edits -- plus untracked files that aren't
# ignored. `git diff HEAD` alone missed both the branch's commits and new files (#1187). Deleted
# files are left out. Falls back to HEAD when neither main ref exists. Paths are relative to the
# repository root, one per line.
# Usage: list_changed_files "/path/to/repo"
list_changed_files() {
    local root="$1"
    local base="HEAD" ref
    for ref in origin/main main; do
        if git -C "$root" rev-parse --verify --quiet "${ref}^{commit}" >/dev/null; then
            base="$(git -C "$root" merge-base HEAD "$ref" 2>/dev/null || echo HEAD)"
            break
        fi
    done
    {
        # core.quotePath=false: non-ASCII paths come out as UTF-8 rather than quoted octal escapes.
        git -C "$root" -c core.quotePath=false diff --name-only --diff-filter=d "$base" 2>/dev/null || true
        git -C "$root" -c core.quotePath=false ls-files --others --exclude-standard 2>/dev/null || true
    } | sort -u
}
