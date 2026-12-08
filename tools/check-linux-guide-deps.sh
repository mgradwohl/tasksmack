#!/usr/bin/env bash
# check-linux-guide-deps.sh -- The user guide's Ubuntu/Debian apt line for the .tar.gz, against the .deb's Depends.
#
# Usage:
#   check-linux-guide-deps.sh --list <user-guide.md>
#   check-linux-guide-deps.sh <user-guide.md> <Depends field>
#
# The guide tells .tar.gz users on a minimal install which libraries to install ("On Ubuntu or Debian:
# `sudo apt install ...`", docs/guide/user-guide.md). That list is kept by hand, so it can drift from what the
# binary needs (#4450). release.yml's validate-linux-package compares it with the .deb's Depends, which
# dpkg-shlibdeps derives from the binary, and validate-linux-tarball installs exactly this list before it runs
# the .tar.gz.
#
# --list prints the guide's packages, one per line. Otherwise it compares them with the Depends field
# (`dpkg-deb -f <deb> Depends`) and exits 1, naming each difference, unless they are the same set of package
# names, where:
#   - libc6 and libgcc-s1 are left out of the Depends: every Ubuntu or Debian system has them;
#   - a Depends name ending in t64 matches the guide's name without it (libcurl4t64 and libcurl4): Ubuntu 24.04
#     renamed those packages for the 64-bit time_t transition, and each Provides its old name, which newer
#     Debian and Ubuntu releases use again;
#   - versions and alternatives (a | b) are ignored: the guide names packages, not versions.
# Exits 2 on bad usage or when the guide has no such line.

set -uo pipefail

usage() {
  echo "Usage: $0 --list <user-guide.md> | $0 <user-guide.md> <Depends field>" >&2
  exit 2
}

# The packages on the guide's "On Ubuntu or Debian: `sudo apt install ...`" line, one per line.
guide_packages() {
  local guide="$1" line
  if [[ ! -f "$guide" ]]; then
    echo "$guide doesn't exist." >&2
    return 2
  fi
  # The backticks are the guide's Markdown code span, not command substitution.
  # shellcheck disable=SC2016
  line=$(grep -oE 'On Ubuntu or Debian: `sudo apt install [^`]+`' "$guide" | head -n 1)
  if [[ -z "$line" ]]; then
    echo "$guide has no 'On Ubuntu or Debian: \`sudo apt install ...\`' line." >&2
    return 2
  fi
  line=${line#*sudo apt install }
  line=${line%\`}
  tr -s ' ' '\n' <<<"$line" | grep -v '^$'
}

if [[ $# -eq 2 && "$1" == "--list" ]]; then
  guide_packages "$2"
  exit $?
fi
[[ $# -eq 2 ]] || usage
guide="$1"
depends="$2"

if ! listed=$(guide_packages "$guide"); then
  exit 2
fi
guide_set=$(sort -u <<<"$listed")

# Each Depends entry's first alternative, by name alone, less libc6 and libgcc-s1, with a t64 suffix dropped.
deb_set=$(tr ',' '\n' <<<"$depends" | sed -E 's/\|.*//; s/\(.*\)//; s/^[[:space:]]+//; s/[[:space:]]+$//' |
  grep -v '^$' | grep -Evx 'libc6|libgcc-s1' | sed -E 's/t64$//' | sort -u)
if [[ -z "$deb_set" ]]; then
  echo "The Depends field '$depends' names no package besides libc6 and libgcc-s1." >&2
  exit 2
fi

missing=$(comm -13 <(echo "$guide_set") <(echo "$deb_set"))
extra=$(comm -23 <(echo "$guide_set") <(echo "$deb_set"))
if [[ -n "$missing" || -n "$extra" ]]; then
  echo "The user guide's Ubuntu/Debian apt line for the .tar.gz doesn't match the .deb's Depends ($depends)." >&2
  [[ -z "$missing" ]] || echo "The .deb depends on these, which the guide doesn't list: $(tr '\n' ' ' <<<"$missing")" >&2
  [[ -z "$extra" ]] || echo "The guide lists these, which the .deb doesn't depend on: $(tr '\n' ' ' <<<"$extra")" >&2
  echo "Update the apt line (and the dnf, pacman and zypper ones beside it) in $guide." >&2
  exit 1
fi
echo "The user guide's apt line lists exactly the .deb's Depends, less libc6 and libgcc-s1: $(tr '\n' ' ' <<<"$guide_set")"
