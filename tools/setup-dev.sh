#!/usr/bin/env bash
# tools/setup-dev.sh — Install TaskSmack development prerequisites on Linux.
#
# Usage:
#   ./tools/setup-dev.sh              # Install all prerequisites
#   ./tools/setup-dev.sh --dry-run    # Print what would be installed without running apt
#   ./tools/setup-dev.sh --minimal    # Install build prerequisites only (skip coverage/profiling tools)
#
# After running this script, verify your environment with: ./tools/check-prereqs.sh
#
# See CONTRIBUTING.md for full documentation of prerequisites.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"

# shellcheck source=tools/common.sh
source "${SCRIPT_DIR}/common.sh"

DRY_RUN=false
MINIMAL=false
# Single source of truth for the LLVM major version this repo's presets/CI currently
# validate against -- Renovate's LLVM customManager (.github/renovate.json5) bumps this
# literal, and the --llvm guard below reads it back rather than hardcoding "23" a second
# time, so a Renovate-proposed bump can't silently desync the guard from the default it's
# supposed to be checking.
readonly LLVM_SUPPORTED_VERSION=23
LLVM_VERSION=$LLVM_SUPPORTED_VERSION

# Single source of truth for the Python major.minor version this script installs -- Renovate's
# Python customManager (.github/renovate.json5) bumps this literal, and both the apt package
# names and the venv-creation command below derive from it instead of hardcoding "3.14" a
# second and third time.
readonly PYTHON_VERSION=3.15

usage() {
    cat <<EOF
Usage: $(basename "$0") [OPTIONS]

Install TaskSmack development prerequisites on Ubuntu.

Options:
  --dry-run    Print apt commands without executing them
  --minimal    Install build prerequisites only; skip coverage/profiling/format tools
  --llvm VER   LLVM major version to install (currently must be $LLVM_SUPPORTED_VERSION)
  -h, --help   Show this help
EOF
    exit "${1:-0}"
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --dry-run) DRY_RUN=true; shift ;;
        --minimal) MINIMAL=true; shift ;;
        --llvm)
            if [[ $# -lt 2 ]]; then
                echo "Error: --llvm requires a version." >&2
                exit 2
            fi
            LLVM_VERSION="$2"
            shift 2
            ;;
        -h|--help) usage ;;
        *) echo "Unknown argument: $1" >&2; usage 1 ;;
    esac
done

if [[ "$LLVM_VERSION" != "$LLVM_SUPPORTED_VERSION" ]]; then
    echo "Error: TaskSmack presets currently require LLVM $LLVM_SUPPORTED_VERSION; received LLVM $LLVM_VERSION." >&2
    exit 2
fi

run_apt() {
    if $DRY_RUN; then
        echo "[dry-run] sudo apt-get install -y $*"
    else
        sudo apt-get install -y "$@"
    fi
}

run_cmd() {
    if $DRY_RUN; then
        echo "[dry-run] $*"
    else
        "$@"
    fi
}

# The project-local Python environment. Linux venvs keep the interpreter in bin/; the Windows ones
# setup-dev.ps1 creates keep it in Scripts/. Both read the same pyvenv.cfg, so `python -m venv` over
# a Windows venv in a checkout shared with WSL rewrites its home/executable to Linux paths and
# breaks Scripts/python.exe (#2351).
PYTHON_ENV="${REPO_ROOT}/.venv"

# Stop, before anything is installed, when $1 is a Windows venv (Scripts/python.exe, no
# bin/python): setup-dev.ps1's check for a Linux venv (#2252), reversed. Under --dry-run, only warn.
check_venv() {
    local env_dir="$1"
    if [[ -f "$env_dir/Scripts/python.exe" && ! -e "$env_dir/bin/python" && ! -L "$env_dir/bin/python" ]]; then
        # Recreating it in place would break it for Windows, so leave the choice to the developer.
        if $DRY_RUN; then
            echo "WARNING: $env_dir exists but has no bin/python (a Windows venv from setup-dev.ps1?); a real run would stop here." >&2
            return 0
        fi
        echo "Error: $env_dir exists but has no bin/python (a Windows venv from setup-dev.ps1?). Remove or rename it, then rerun this script." >&2
        exit 1
    fi
}

# Create $1 with Python $PYTHON_VERSION, or refresh the Linux venv already there.
create_venv() {
    local env_dir="$1"
    check_venv "$env_dir"
    if [[ -e "$env_dir/bin/python" || -L "$env_dir/bin/python" ]]; then
        echo "  Using existing virtual environment: $env_dir"
    fi
    run_cmd "python${PYTHON_VERSION}" -m venv "$env_dir"
}

# Point an unversioned tool name at the installed LLVM version's binary (#4704). The priority is the version times ten
# (230 for LLVM 23), the convention a distribution's clang packages use, so the pinned LLVM outranks an older one
# registered that way, where a fixed 100 lost to 220. Then the group goes back to automatic, so the highest priority
# wins: --install alone leaves a group an earlier --set made manual pointing where it was.
register_alternative() {
    local name="$1"
    run_cmd sudo update-alternatives --install "/usr/bin/$name" "$name" "/usr/bin/$name-$LLVM_VERSION" "$((LLVM_VERSION * 10))"
    run_cmd sudo update-alternatives --auto "$name"
}

APT_DIR=/etc/apt

# Print the first enabled source file, other than this script's own $3, that already lists suite $2 from host $1.
# One with source packages only (deb-src), or limited to other architectures, doesn't count: nothing could be
# installed from it here.
other_apt_source() {
    local host="$1" suite="$2" own="$3" file separator arch
    arch="$(dpkg --print-architecture)"
    for file in "$APT_DIR"/sources.list "$APT_DIR"/sources.list.d/*.list "$APT_DIR"/sources.list.d/*.sources; do
        [[ -f "$file" && "${file##*/}" != "$own" ]] || continue
        # A .list entry is one line; a .sources entry is a paragraph.
        separator=$'\n'
        [[ "$file" == *.sources ]] && separator=""
        if grep -v '^[[:space:]]*#' "$file" | awk -v RS="$separator" -v host="$host" -v suite="$suite" -v arch="$arch" '
            tolower($0) ~ /(^|\n)enabled:[ \t]*(no|false|0)/ { next }
            $1 != "deb" && tolower($0) !~ /(^|\n)types:([^\n]*[ \t])?deb([ \t\n]|$)/ { next }
            match(tolower($0), /[[ \t]arch=[^] \t]*|(^|\n)architectures:[^\n]*/) {
                only = substr(tolower($0), RSTART, RLENGTH)
                gsub(/[=:,\t]/, " ", only)
                if (index(only " ", " " arch " ") == 0) next
            }
            index($0, "://" host "/") { for (i = 1; i <= NF; i++) if ($i == suite) found = 1 }
            END { exit !found }'; then
            echo "$file"
            return 0
        fi
    done
}

# apt reads nothing at all when two files list one repository with different Signed-By keys. So where another file
# already has suite $2 of host $1, keep that one and drop this script's own $3. Returns 1 when there is no other.
reuse_apt_source() {
    local other
    other="$(other_apt_source "$@")"
    [[ -n "$other" ]] || return 1
    echo "  $1 is already set up in $other; using that"
    if [[ -e "$APT_DIR/sources.list.d/$3" ]]; then
        run_cmd sudo rm -f "$APT_DIR/sources.list.d/$3"
    fi
}

# Sourced (tests/tools/test_setup_dev_sh.py): define the functions only
if [[ "${BASH_SOURCE[0]}" != "$0" ]]; then
    return 0
fi

echo "=== TaskSmack Dev Setup ==="
echo "LLVM version: $LLVM_VERSION"
if $DRY_RUN; then echo "(dry-run mode — nothing will be installed)"; fi
echo ""

# Before the apt steps, so a Windows .venv stops the run before anything is installed
check_venv "$PYTHON_ENV"

# ── Step 1: Signed package repositories ───────────────────────────────────────
echo "==> Configuring signed package repositories..."
if $DRY_RUN; then
    echo "[dry-run] sudo apt-get update"
else
    # shellcheck disable=SC1091
    source /etc/os-release
    if [[ "${ID:-}" != "ubuntu" || -z "${UBUNTU_CODENAME:-}" ]]; then
        echo "Error: automatic setup currently supports Ubuntu only." >&2
        exit 1
    fi

    # Before the first update, which a duplicate left by an earlier run would fail
    ADD_KITWARE=true
    ADD_LLVM=true
    if reuse_apt_source apt.kitware.com "$UBUNTU_CODENAME" kitware.list; then ADD_KITWARE=false; fi
    if reuse_apt_source apt.llvm.org "llvm-toolchain-${UBUNTU_CODENAME}-${LLVM_VERSION}" llvm.list; then ADD_LLVM=false; fi

    sudo apt-get update
fi
run_apt ca-certificates gnupg software-properties-common wget

if $DRY_RUN; then
    echo "[dry-run] add signed Kitware, deadsnakes, and apt.llvm.org repositories"
else
    # Expected fingerprints, cross-checked against each vendor's own published
    # setup instructions (https://apt.kitware.com/, https://apt.llvm.org/) at
    # the time this check was added. If a vendor rotates their signing key,
    # this script will fail loudly with the new key's actual fingerprint —
    # update the expected value below only after independently confirming the
    # new fingerprint via the vendor's official documentation, not just by
    # trusting the download.
    KITWARE_KEY_FINGERPRINT="4DBEBE3EEC96E7B8C6EC5BE99E92FDC6C5B9BA75"
    LLVM_KEY_FINGERPRINT="6084F3CF814B57C1CF12EFD515CF4D18AF4F7421"

    verify_key_fingerprint() {
        local label="$1" keyfile="$2" expected="$3"
        # Only count fingerprints that follow a "pub:" record (the primary key), not a
        # "sub:" record (a subkey) -- a real key legitimately has subkey fingerprints that
        # differ from its own. Collecting a plain first-match would let a tampered file place
        # the real key first and append an attacker-controlled *second primary key*, which gpg
        # --dearmor would still install and apt would then also trust. Requiring exactly one
        # primary key total closes that regardless of ordering.
        local -a primary_fprs=()
        local want_fpr=0 record_type fpr
        while IFS=: read -r record_type _ _ _ _ _ _ _ _ fpr _; do
            case "$record_type" in
                pub) want_fpr=1 ;;
                fpr)
                    if [[ "$want_fpr" == 1 ]]; then
                        primary_fprs+=("$fpr")
                    fi
                    want_fpr=0
                    ;;
                *) want_fpr=0 ;;
            esac
        done < <(gpg --show-keys --with-fingerprint --with-colons "$keyfile" 2>/dev/null)

        if [[ ${#primary_fprs[@]} -ne 1 ]]; then
            echo "Error: $label key file contains ${#primary_fprs[@]} primary key(s); expected exactly 1." >&2
            printf '  found: %s\n' "${primary_fprs[@]}" >&2
            echo "  Refusing to trust a key file with an unexpected number of primary keys." >&2
            exit 1
        fi

        local actual="${primary_fprs[0]}"
        if [[ "$actual" != "$expected" ]]; then
            echo "Error: $label signing key fingerprint mismatch." >&2
            echo "  expected: $expected" >&2
            echo "  actual:   ${actual:-<none>}" >&2
            echo "  Do not install this key. If $label rotated its signing key," >&2
            echo "  confirm the new fingerprint via their official documentation" >&2
            echo "  and update KITWARE_KEY_FINGERPRINT/LLVM_KEY_FINGERPRINT in" >&2
            echo "  tools/setup-dev.sh (and tools/setup-dev.ps1 if applicable)." >&2
            exit 1
        fi
        echo "==> Verified $label signing key fingerprint: $actual"
    }

    KITWARE_KEY_FILE=$(mktemp)
    LLVM_KEY_FILE=$(mktemp)
    trap 'rm -f "$KITWARE_KEY_FILE" "$LLVM_KEY_FILE"' EXIT

    if $ADD_KITWARE; then
        wget -qO "$KITWARE_KEY_FILE" https://apt.kitware.com/keys/kitware-archive-latest.asc
        verify_key_fingerprint "Kitware" "$KITWARE_KEY_FILE" "$KITWARE_KEY_FINGERPRINT"
        gpg --dearmor < "$KITWARE_KEY_FILE" |
            sudo tee /usr/share/keyrings/kitware-archive-keyring.gpg >/dev/null
        echo "deb [signed-by=/usr/share/keyrings/kitware-archive-keyring.gpg] https://apt.kitware.com/ubuntu/ ${UBUNTU_CODENAME} main" |
            sudo tee /etc/apt/sources.list.d/kitware.list >/dev/null
    fi

    sudo add-apt-repository -y ppa:deadsnakes/ppa

    if $ADD_LLVM; then
        wget -qO "$LLVM_KEY_FILE" https://apt.llvm.org/llvm-snapshot.gpg.key
        verify_key_fingerprint "LLVM" "$LLVM_KEY_FILE" "$LLVM_KEY_FINGERPRINT"
        gpg --dearmor < "$LLVM_KEY_FILE" |
            sudo tee /usr/share/keyrings/llvm-archive-keyring.gpg >/dev/null
        echo "deb [signed-by=/usr/share/keyrings/llvm-archive-keyring.gpg] https://apt.llvm.org/${UBUNTU_CODENAME}/ llvm-toolchain-${UBUNTU_CODENAME}-${LLVM_VERSION} main" |
            sudo tee /etc/apt/sources.list.d/llvm.list >/dev/null
    fi

    rm -f "$KITWARE_KEY_FILE" "$LLVM_KEY_FILE"
    trap - EXIT

    sudo apt-get update
fi

# ── Step 2: Base build tools ──────────────────────────────────────────────────
echo "==> Installing base build tools (CMake, Ninja, Python $PYTHON_VERSION, ccache)..."
run_apt cmake ninja-build "python${PYTHON_VERSION}" "python${PYTHON_VERSION}-venv" ccache libsystemd-dev libcurl4-openssl-dev libbpf-dev pkg-config

create_venv "$PYTHON_ENV"
run_cmd "$PYTHON_ENV/bin/python" -m pip install --upgrade pip
run_cmd "$PYTHON_ENV/bin/python" -m pip install --require-hashes -r "${REPO_ROOT}/requirements-glad.txt"

# ── Step 3: LLVM / Clang toolchain ───────────────────────────────────────────
echo ""
echo "==> Installing LLVM $LLVM_VERSION toolchain..."
run_apt \
    "clang-$LLVM_VERSION" \
    "clang-tidy-$LLVM_VERSION" \
    "clang-format-$LLVM_VERSION" \
    "lld-$LLVM_VERSION" \
    "llvm-$LLVM_VERSION" \
    "libc++-$LLVM_VERSION-dev" \
    "libc++abi-$LLVM_VERSION-dev" \
    "libclang-rt-$LLVM_VERSION-dev"
# libclang-rt is only a Recommends of clang-N, so --no-install-recommends setups miss it; the
# coverage, PGO and sanitizer presets link its runtimes.

# Unversioned names for everything check-prereqs.sh and the tools/ scripts look up on PATH.
# ld.lld is the name check-prereqs.sh reads the version from; `lld` alone is the generic driver,
# which prints no version.
for tool in clang++ clang lld ld.lld clang-tidy clang-format; do
    register_alternative "$tool"
done

# ── Step 4: Build-time GUI prerequisites ─────────────────────────────────────
echo ""
echo "==> Installing GUI build prerequisites..."
run_apt \
    libgl1-mesa-dev \
    libx11-dev \
    libxrandr-dev \
    libxinerama-dev \
    libxcursor-dev \
    libxi-dev \
    libxext-dev \
    libwayland-dev \
    libxkbcommon-dev \
    libdecor-0-dev \
    libdbus-1-dev

if ! $MINIMAL; then
    # ── Step 5: Coverage and profiling tools ─────────────────────────────────
    echo ""
    echo "==> Installing coverage and profiling tools..."
    run_apt "clangd-$LLVM_VERSION"
    # check-prereqs.sh requires an unversioned clangd on PATH (VS Code's clangd settings use it)
    for tool in clangd llvm-profdata llvm-cov; do
        register_alternative "$tool"
    done

    # heaptrack (tools/profile-heap.sh) and the FlameGraph scripts (analyze-perf.sh) are
    # zero-risk to install here: heaptrack is a plain apt package, FlameGraph is just a
    # git clone. Neither is coupled to the running kernel version, unlike `perf` itself
    # (linux-tools-$(uname -r)) -- that one is deliberately left as a manual step;
    # check-prereqs.sh already detects and prints the exact install command for it, and
    # getting the wrong kernel-flavor package here could fail in ways that are confusing
    # to unwind, especially on WSL2 (see the WSL2 notes in this script and
    # tools/profile-perf.sh).
    run_apt heaptrack
    if [[ ! -d "$HOME/opt/FlameGraph" ]]; then
        if ! command -v git &>/dev/null; then
            echo "WARNING: git not found; skipping FlameGraph clone. Install git and re-run, or clone" >&2
            echo "         manually: git clone https://github.com/brendangregg/FlameGraph ~/opt/FlameGraph" >&2
        else
            # git clone fails if the destination's parent directory doesn't exist yet.
            run_cmd mkdir -p "$HOME/opt"
            # Best-effort: FlameGraph is optional tooling, so a transient network/proxy
            # failure here shouldn't abort the rest of setup under `set -e`.
            if ! run_cmd git clone --depth 1 https://github.com/brendangregg/FlameGraph "$HOME/opt/FlameGraph"; then
                echo "WARNING: FlameGraph clone failed; continuing setup. Retry manually with:" >&2
                echo "         git clone https://github.com/brendangregg/FlameGraph ~/opt/FlameGraph" >&2
            fi
        fi
    fi

    # ── Step 6: Headless test runtime ────────────────────────────────────────
    echo ""
    echo "==> Installing headless test runtime..."
    run_apt xvfb

    # ── Step 7: Development Python dependencies ─────────────────────────────
    echo ""
    echo "==> Installing development Python dependencies..."
    run_cmd "$PYTHON_ENV/bin/python" -m pip install -r "${REPO_ROOT}/requirements.txt"
fi

echo ""
echo "=== Setup complete ==="
echo ""
echo "Next steps:"
echo "  1. Activate Python:     source .venv/bin/activate"
echo "  2. Verify environment:  ./tools/check-prereqs.sh"
echo "  3. Configure project:   cmake --preset debug"
echo "  4. Build:               cmake --build --preset debug"
echo "  5. Run tests:           ctest --preset debug"
echo ""
echo "Not installed here (optional, build or install by hand):"
echo "  - IWYU (./tools/iwyu.sh): build it against Clang $LLVM_VERSION as CONTRIBUTING.md's Include-What-You-Use"
echo "    section says; apt's iwyu is built against an older Clang (#4708)"
echo "  - perf (./tools/profile-perf.sh): linux-tools for your running kernel"
echo ""
echo "For full documentation see CONTRIBUTING.md"
