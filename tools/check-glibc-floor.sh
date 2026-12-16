#!/usr/bin/env bash
# check-glibc-floor.sh -- Fail a Linux package whose binaries need a newer glibc than the docs promise.
#
# Usage:
#   check-glibc-floor.sh <file>...      each a .deb, an .rpm, a .tar.gz or an ELF binary
#   check-glibc-floor.sh --print-floor  print GLIBC_FLOOR and exit
#
# The Linux packages are built on Ubuntu 24.04 (glibc 2.39), but the user guide and the release's
# download guide promise glibc 2.38 or newer (#4443). A binary can quietly pick up a GLIBC_2.39
# symbol from that image: dpkg-shlibdeps then writes `libc6 (>= 2.39)`, apt refuses the .deb on a
# 2.38 system and the .tar.gz's program fails there at load time, while the docs still say 2.38.
# release.yml's build-linux runs this on the packages it just built, so that fails the release
# instead.
#
# For each ELF file in a package's bin/ directory (or each ELF named directly), the highest
# GLIBC_x.y version `objdump -T` lists must be at most GLIBC_FLOOR. A .deb's Depends must also hold
# `libc6 (>= V)` with V at most GLIBC_FLOOR: a missing one means dpkg-shlibdeps didn't run. An .rpm's
# automatic Requires (#4449) must name libc.so.6(GLIBC_V) with every V at most GLIBC_FLOOR, and at least
# one: none means rpmbuild's dependency generator didn't run. An .rpm needs rpm2cpio and cpio.
#
# GLIBC_FLOOR is the one place the floor lives: tests/tools/test_check_glibc_floor_sh.py checks
# that the user guide and the download guide state this value. Raise it only together with them,
# when a distribution is dropped on purpose.

set -euo pipefail

GLIBC_FLOOR="2.38"

usage() {
  echo "Usage: $0 <.deb | .rpm | .tar.gz | ELF binary>... | --print-floor" >&2
  exit 2
}

# The highest GLIBC_x.y[.z] version in `objdump -T` output on stdin, or nothing when there is none.
# GLIBC_PRIVATE and other names without a version number are ignored.
max_glibc_version() {
  { grep -oE 'GLIBC_[0-9]+(\.[0-9]+)+' || true; } | sed 's/^GLIBC_//' | sort -uV | tail -n 1
}

# True when version $1 is at most version $2.
version_le() {
  [[ "$(printf '%s\n%s\n' "$1" "$2" | sort -V | head -n 1)" == "$1" ]]
}

is_elf() {
  [[ -f "$1" && "$(head -c 4 "$1" | od -An -c | tr -d ' ')" == '177ELF' ]]
}

failed=0
# Every extraction directory, removed however the script ends
tmp_dirs=()
cleanup() {
  if [[ ${#tmp_dirs[@]} -gt 0 ]]; then
    rm -rf "${tmp_dirs[@]}"
  fi
}
trap cleanup EXIT

# Sets tmp_dir to a new directory. Not called in $(...): a subshell's tmp_dirs would be lost.
new_tmp_dir() {
  tmp_dir="$(mktemp -d)"
  tmp_dirs+=("$tmp_dir")
}

check_elf() {
  local label="$1" file="$2" symbols highest
  if ! symbols="$(objdump -T "$file" 2>&1)"; then
    echo "$label: objdump -T failed: $symbols" >&2
    failed=1
    return
  fi
  highest="$(max_glibc_version <<<"$symbols")"
  if [[ -z "$highest" ]]; then
    echo "$label: needs no versioned glibc symbol."
  elif version_le "$highest" "$GLIBC_FLOOR"; then
    echo "$label: needs GLIBC_$highest, within the GLIBC_$GLIBC_FLOOR floor."
  else
    echo "$label: needs GLIBC_$highest, above the GLIBC_$GLIBC_FLOOR floor the docs promise. These symbols:" >&2
    grep -F "(GLIBC_$highest)" <<<"$symbols" | sed 's/^/  /' >&2 || true
    failed=1
  fi
}

# Checks every ELF file directly in a bin/ directory under $2; $1 labels the package. The paths are
# matched relative to $2, so a bin/ in the temporary directory's own path doesn't count.
check_tree() {
  local label="$1" root="$2" found=0 file
  while IFS= read -r -d '' file; do
    if is_elf "$root/$file"; then
      found=1
      check_elf "$label: $file" "$root/$file"
    fi
  done < <(cd "$root" && find . -type f -regex '\./\(.*/\)?bin/[^/]*' -printf '%P\0' | sort -z)
  if [[ "$found" -eq 0 ]]; then
    echo "$label: no ELF binary under a bin/ directory." >&2
    failed=1
  fi
}

check_deb() {
  local deb="$1" depends libc6 version
  depends="$(dpkg-deb -f "$deb" Depends)"
  libc6="$(tr ',' '\n' <<<"$depends" | grep -oE '^[[:space:]]*libc6[[:space:]]*\(>=[[:space:]]*[^)]+\)' || true)"
  if [[ -z "$libc6" ]]; then
    echo "$deb: Depends has no 'libc6 (>= ...)': '$depends'." >&2
    failed=1
  else
    version="$(sed -E 's/.*>=[[:space:]]*([^)[:space:]]+).*/\1/' <<<"$libc6")"
    # A Debian revision (2.38-1) compares as the upstream version here.
    if version_le "${version%%-*}" "$GLIBC_FLOOR"; then
      echo "$deb: Depends libc6 (>= $version), within the $GLIBC_FLOOR floor."
    else
      echo "$deb: Depends libc6 (>= $version), above the $GLIBC_FLOOR floor the docs promise." >&2
      failed=1
    fi
  fi
  new_tmp_dir
  dpkg-deb -x "$deb" "$tmp_dir"
  check_tree "$deb" "$tmp_dir"
}

check_rpm() {
  local rpm="$1" requires highest path
  if ! requires="$(rpm -qp --requires "$rpm" 2>&1)"; then
    echo "$rpm: rpm -qp --requires failed: $requires" >&2
    failed=1
    return
  fi
  highest="$({ grep -E '^libc\.so\.6\(GLIBC_' || true; } <<<"$requires" | max_glibc_version)"
  if [[ -z "$highest" ]]; then
    echo "$rpm: Requires names no libc.so.6(GLIBC_...): rpmbuild's dependency generator didn't run." >&2
    failed=1
  elif version_le "$highest" "$GLIBC_FLOOR"; then
    echo "$rpm: Requires libc.so.6(GLIBC_$highest), within the $GLIBC_FLOOR floor."
  else
    echo "$rpm: Requires libc.so.6(GLIBC_$highest), above the $GLIBC_FLOOR floor the docs promise." >&2
    failed=1
  fi
  new_tmp_dir
  path="$(realpath "$rpm")"
  if ! (cd "$tmp_dir" && set -o pipefail && rpm2cpio "$path" | cpio -idm --quiet); then
    echo "$rpm: couldn't be extracted." >&2
    failed=1
    return
  fi
  check_tree "$rpm" "$tmp_dir"
}

check_tgz() {
  local tgz="$1"
  new_tmp_dir
  tar -xzf "$tgz" -C "$tmp_dir"
  check_tree "$tgz" "$tmp_dir"
}

main() {
  [[ $# -ge 1 ]] || usage
  if [[ "$1" == "--print-floor" ]]; then
    [[ $# -eq 1 ]] || usage
    echo "$GLIBC_FLOOR"
    return 0
  fi
  local file
  for file in "$@"; do
    if [[ ! -f "$file" ]]; then
      echo "$file: no such file." >&2
      failed=1
    elif [[ "$file" == *.deb ]]; then
      check_deb "$file"
    elif [[ "$file" == *.rpm ]]; then
      check_rpm "$file"
    elif [[ "$file" == *.tar.gz ]]; then
      check_tgz "$file"
    elif is_elf "$file"; then
      check_elf "$file" "$file"
    else
      echo "$file: not a .deb, an .rpm, a .tar.gz or an ELF binary." >&2
      failed=1
    fi
  done
  if [[ "$failed" -ne 0 ]]; then
    exit 1
  fi
}

# Sourced by its test for the helper functions; run, it checks the files it's given.
if [[ "${BASH_SOURCE[0]}" == "$0" ]]; then
  main "$@"
fi
