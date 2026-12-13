#!/usr/bin/env bash
# tools/aur-package.sh -- Point the AUR package (packaging/aur) at a release: its version and its .debs' checksums,
# in PKGBUILD and .SRCINFO (#3488). It edits files only; it never talks to the AUR or the network.
# Linux only (#4512): it updates an Arch Linux package, a step of agent:WSL's in every release.
#
# Usage:
#   tools/aur-package.sh <version> <SHA256SUMS> [directory]
#
#   version      X.Y.Z, without the v
#   SHA256SUMS   the release's own file, already verified (its Sigstore bundle: "Verifying a Release" in the guide)
#   directory    holds PKGBUILD and .SRCINFO; packaging/aur by default
#
# .SRCINFO is what `makepkg --printsrcinfo` prints. It's edited here rather than generated, so this runs without
# Arch's tools; .github/workflows/aur-package.yml checks the two agree on Arch itself.

set -euo pipefail

die() {
    echo "aur-package: $*" >&2
    exit 1
}

# The SHA-256 of one file named in SHA256SUMS ("<hash>  <name>"), which must list it exactly once.
checksum_of() {
    local file="$1" sums="$2" found
    found="$(awk -v name="${file}" '$2 == name || $2 == "*" name { print $1 }' "${sums}")"
    [[ "${found}" =~ ^[0-9a-f]{64}$ ]] || die "${sums} has no single SHA-256 for ${file}"
    printf '%s\n' "${found}"
}

main() {
    if [[ "${1:-}" == -h || "${1:-}" == --help ]]; then
        sed -n '2,/^$/p' "${BASH_SOURCE[0]}" | sed -E 's/^# ?//'
        exit 0
    fi
    [[ $# -eq 2 || $# -eq 3 ]] || { echo "usage: tools/aur-package.sh <version> <SHA256SUMS> [directory]" >&2; exit 2; }
    local version="$1" sums="$2" dir="${3:-}"
    [[ -n "${dir}" ]] || dir="$(dirname "${BASH_SOURCE[0]}")/../packaging/aur"
    [[ "${version}" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]] || { echo "aur-package: not a version: ${version}" >&2; exit 2; }
    [[ -f "${sums}" ]] || die "no such file: ${sums}"
    local file
    for file in "${dir}/PKGBUILD" "${dir}/.SRCINFO"; do
        [[ -f "${file}" ]] || die "no such file: ${file}"
    done

    # Both checksums are read before either file is changed
    local x64 arm64 old
    x64="$(checksum_of "TaskSmack-${version}-Linux.deb" "${sums}")"
    arm64="$(checksum_of "TaskSmack-${version}-linux-aarch64.deb" "${sums}")"
    old="$(sed -n 's/^pkgver=//p' "${dir}/PKGBUILD")"
    [[ "${old}" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]] || die "${dir}/PKGBUILD has no pkgver=X.Y.Z"

    # pkgrel counts repackagings of one version, so a new version starts again at 1
    if [[ "${old}" != "${version}" ]]; then
        sed -i -E 's/^pkgrel=.*/pkgrel=1/' "${dir}/PKGBUILD"
        sed -i -E 's/^(\tpkgrel = ).*/\11/' "${dir}/.SRCINFO"
    fi
    sed -i -E \
        -e "s/^pkgver=.*/pkgver=${version}/" \
        -e "s/^(sha256sums_x86_64=).*/\1('${x64}')/" \
        -e "s/^(sha256sums_aarch64=).*/\1('${arm64}')/" "${dir}/PKGBUILD"
    sed -i -E \
        -e "s/^(\tpkgver = ).*/\1${version}/" \
        -e "s/^(\tprovides = tasksmack=).*/\1${version}/" \
        -e "s#^(\tsource_x86_64 = .*/download/).*#\1v${version}/TaskSmack-${version}-Linux.deb#" \
        -e "s#^(\tsource_aarch64 = .*/download/).*#\1v${version}/TaskSmack-${version}-linux-aarch64.deb#" \
        -e "s/^(\tsha256sums_x86_64 = ).*/\1${x64}/" \
        -e "s/^(\tsha256sums_aarch64 = ).*/\1${arm64}/" "${dir}/.SRCINFO"
    echo "${dir}: tasksmack-bin ${version}"
}

main "$@"
exit
