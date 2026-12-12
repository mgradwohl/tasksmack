#!/usr/bin/env python3
"""Tests for tools/check-glibc-floor.sh, release.yml's check of the glibc floor the docs promise (#4443).

objdump is a stub that prints the `objdump -T` text kept beside each fake binary (<binary>.dynsym),
so the version extraction and the floor comparison are tested without a real binary built against
a particular glibc. The .deb cases build a package with dpkg-deb and skip where it isn't installed. The
.rpm cases (#4449) need no rpmbuild: a stub rpm prints the Requires kept beside the package
(<package>.requires) and a stub rpm2cpio prints the package, which is a cpio archive made with the
real cpio; they skip where cpio isn't installed.
The docs cases read the floor from the script and check the user guide and the download guide state
it. Needs bash; registered in CTest on Linux only, where release.yml runs the script.
"""

import io
import os
import re
import shutil
import stat
import subprocess
import tarfile
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
SCRIPT = REPO_ROOT / "tools" / "check-glibc-floor.sh"
USER_GUIDE = REPO_ROOT / "docs" / "guide" / "user-guide.md"
DOWNLOAD_GUIDE = REPO_ROOT / ".github" / "release-notes" / "download-guide.md"
BASH = os.environ.get("TASKSMACK_TEST_BASH") or shutil.which("bash") or "bash"
DPKG_DEB = shutil.which("dpkg-deb")
CPIO = shutil.which("cpio")

# objdump -T lines as binutils prints them, one per version under test
SYMBOL = "0000000000000000      DF *UND*\t0000000000000000 ({version}) {name}\n"
STUB_OBJDUMP = """#!/usr/bin/env bash
# Prints the dynamic symbols kept beside the binary named last
cat "${@: -1}.dynsym"
"""
# rpm -qp --requires <package>: the Requires kept beside it, or rpm's failure when there are none
STUB_RPM = """#!/usr/bin/env bash
if [[ ! -f "${@: -1}.requires" ]]; then
  echo "error: open of ${@: -1} failed" >&2
  exit 1
fi
cat "${@: -1}.requires"
"""
# rpm2cpio <package>: the stub package is already the cpio archive
STUB_RPM2CPIO = """#!/usr/bin/env bash
cat "$1"
"""


def dynsym(*versions):
    return "".join(SYMBOL.format(version=v, name=f"sym{i}") for i, v in enumerate(versions))


def floor():
    result = subprocess.run([BASH, str(SCRIPT), "--print-floor"], capture_output=True, text=True, check=True)
    return result.stdout.strip()


class Sandbox:
    """A temporary directory with the objdump stub first on PATH."""

    def __init__(self, test):
        self.dir = Path(tempfile.mkdtemp(prefix="glibc-floor-"))
        test.addCleanup(shutil.rmtree, self.dir, True)
        stub_dir = self.dir / "stub"
        stub_dir.mkdir()
        for name, text in [("objdump", STUB_OBJDUMP), ("rpm", STUB_RPM), ("rpm2cpio", STUB_RPM2CPIO)]:
            stub = stub_dir / name
            stub.write_text(text, encoding="utf-8")
            stub.chmod(stub.stat().st_mode | stat.S_IEXEC)
        self.env = dict(os.environ, PATH=f"{stub_dir}{os.pathsep}{os.environ.get('PATH', '')}")

    def binary(self, path, symbols, elf=True):
        path = self.dir / path
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes((b"\x7fELF" if elf else b"#!/bin/sh") + b"\x00" * 60)
        path.with_name(path.name + ".dynsym").write_text(symbols, encoding="utf-8")
        return path

    def tgz(self, name, members):
        path = self.dir / name
        with tarfile.open(path, "w:gz") as tar:
            for member, data in members.items():
                info = tarfile.TarInfo(member)
                info.size = len(data)
                tar.addfile(info, io.BytesIO(data))
        return path

    def deb(self, name, depends, symbols):
        root = self.dir / f"{name}-root"
        (root / "DEBIAN").mkdir(parents=True)
        control = "Package: tasksmack\nVersion: 1.0\nArchitecture: all\nMaintainer: t <t@example.invalid>\n"
        if depends is not None:
            control += f"Depends: {depends}\n"
        control += "Description: test package\n"
        (root / "DEBIAN" / "control").write_text(control, encoding="utf-8")
        self.binary(Path(f"{name}-root") / "usr" / "bin" / "TaskSmack", symbols)
        path = self.dir / f"{name}.deb"
        subprocess.run([DPKG_DEB, "--root-owner-group", "-b", str(root), str(path)], capture_output=True, check=True)
        return path

    def rpm(self, name, requires, symbols):
        root = self.dir / f"{name}-rpmroot"
        self.binary(Path(f"{name}-rpmroot") / "usr" / "bin" / "TaskSmack", symbols)
        members = sorted(str(p.relative_to(root)) for p in root.rglob("*"))
        archive = subprocess.run([CPIO, "-o", "-H", "newc", "--quiet"], input="\n".join(["."] + [f"./{m}" for m in members]).encode(),
                                 cwd=root, capture_output=True, check=True).stdout
        path = self.dir / f"{name}.rpm"
        path.write_bytes(archive)
        if requires is not None:
            path.with_name(path.name + ".requires").write_text("".join(f"{r}\n" for r in requires), encoding="utf-8")
        return path

    def run(self, *args):
        return subprocess.run([BASH, str(SCRIPT), *map(str, args)], capture_output=True, text=True, env=self.env, check=False)


class HelperTest(unittest.TestCase):
    def call(self, script, stdin=""):
        result = subprocess.run(
            [BASH, "-c", f'source "$1"; {script}', "test", str(SCRIPT)],
            input=stdin,
            capture_output=True,
            text=True,
            check=False,
        )
        return result

    def test_the_highest_version_is_compared_numerically_not_as_text(self):
        result = self.call("max_glibc_version", dynsym("GLIBC_2.9", "GLIBC_2.38", "GLIBC_2.2.5", "GLIBC_2.17"))
        self.assertEqual(result.stdout.strip(), "2.38")

    def test_names_without_a_version_number_are_ignored(self):
        result = self.call("max_glibc_version", dynsym("GLIBC_PRIVATE", "GLIBC_2.34", "GLIBCXX_3.4.30"))
        self.assertEqual(result.stdout.strip(), "2.34")

    def test_no_versioned_symbol_gives_nothing(self):
        # Under the script's set -e: grep finding nothing must not end it (code review of #4443)
        result = self.call("set -euo pipefail; v=$(max_glibc_version); echo \"[$v]\"", dynsym("Base", "GLIBC_PRIVATE"))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout.strip(), "[]")

    def test_version_le(self):
        for low, high, expected in [("2.38", "2.38", 0), ("2.9", "2.38", 0), ("2.39", "2.38", 1), ("2.38.1", "2.38", 1)]:
            with self.subTest(low=low, high=high):
                self.assertEqual(self.call(f"version_le {low} {high}").returncode, expected)


class BinaryTest(unittest.TestCase):
    def setUp(self):
        self.box = Sandbox(self)

    def test_a_binary_at_the_floor_passes(self):
        binary = self.box.binary("TaskSmack", dynsym("GLIBC_2.34", f"GLIBC_{floor()}"))
        result = self.box.run(binary)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn(f"needs GLIBC_{floor()}, within", result.stdout)

    def test_a_binary_above_the_floor_fails_and_names_the_symbols(self):
        binary = self.box.binary("TaskSmack", dynsym("GLIBC_2.34", "GLIBC_2.38", "GLIBC_2.39"))
        result = self.box.run(binary)
        self.assertEqual(result.returncode, 1)
        self.assertIn("needs GLIBC_2.39, above the GLIBC_2.38 floor", result.stderr)
        self.assertIn("(GLIBC_2.39) sym2", result.stderr)
        self.assertNotIn("sym1", result.stderr)

    def test_a_binary_with_no_versioned_symbol_passes_and_the_next_file_is_still_checked(self):
        first = self.box.binary("first", dynsym("GLIBC_PRIVATE"))
        second = self.box.binary("second", dynsym("GLIBC_2.39"))
        result = self.box.run(first, second)
        self.assertEqual(result.returncode, 1)
        self.assertIn("first: needs no versioned glibc symbol", result.stdout)
        self.assertIn("second: needs GLIBC_2.39, above", result.stderr)

    def test_a_file_that_is_not_a_package_or_an_elf_binary_fails(self):
        script = self.box.binary("TaskSmack", dynsym("GLIBC_2.34"), elf=False)
        result = self.box.run(script)
        self.assertEqual(result.returncode, 1)
        self.assertIn("not a .deb, an .rpm, a .tar.gz or an ELF binary", result.stderr)

    def test_a_missing_file_fails(self):
        result = self.box.run(self.box.dir / "absent")
        self.assertEqual(result.returncode, 1)
        self.assertIn("no such file", result.stderr)

    def test_no_arguments_is_a_usage_error(self):
        self.assertEqual(self.box.run().returncode, 2)


class TarballTest(unittest.TestCase):
    def setUp(self):
        self.box = Sandbox(self)

    def members(self, symbols):
        return {
            "TaskSmack-1.0-Linux/bin/TaskSmack": b"\x7fELF" + b"\x00" * 60,
            "TaskSmack-1.0-Linux/bin/TaskSmack.dynsym": symbols.encode(),
            "TaskSmack-1.0-Linux/share/tasksmack/readme.txt": b"not checked",
        }

    def test_a_tarball_within_the_floor_passes(self):
        result = self.box.run(self.box.tgz("ok.tar.gz", self.members(dynsym("GLIBC_2.38"))))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("TaskSmack-1.0-Linux/bin/TaskSmack: needs GLIBC_2.38", result.stdout)

    def test_a_tarball_above_the_floor_fails(self):
        result = self.box.run(self.box.tgz("new.tar.gz", self.members(dynsym("GLIBC_2.41"))))
        self.assertEqual(result.returncode, 1)
        self.assertIn("needs GLIBC_2.41, above", result.stderr)

    def test_only_files_directly_in_a_bin_directory_are_checked(self):
        # A TMPDIR with bin/ in its path must not make every packaged file count (code review of #4443)
        tmpdir = self.box.dir / "bin" / "tmp"
        tmpdir.mkdir(parents=True)
        members = self.members(dynsym("GLIBC_2.38"))
        members["TaskSmack-1.0-Linux/lib/libnew.so"] = b"\x7fELF" + b"\x00" * 60
        members["TaskSmack-1.0-Linux/lib/libnew.so.dynsym"] = dynsym("GLIBC_2.41").encode()
        members["TaskSmack-1.0-Linux/bin/sub/helper"] = b"\x7fELF" + b"\x00" * 60
        members["TaskSmack-1.0-Linux/bin/sub/helper.dynsym"] = dynsym("GLIBC_2.41").encode()
        tgz = self.box.tgz("lib.tar.gz", members)
        result = subprocess.run(
            [BASH, str(SCRIPT), str(tgz)], capture_output=True, text=True, env=dict(self.box.env, TMPDIR=str(tmpdir)), check=False
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertNotIn("libnew", result.stdout)
        self.assertNotIn("helper", result.stdout)
        self.assertEqual(list(tmpdir.iterdir()), [], "the extraction directory is removed")

    def test_a_corrupt_tarball_fails_and_leaves_no_extraction_directory(self):
        tmpdir = self.box.dir / "tmp"
        tmpdir.mkdir()
        bad = self.box.dir / "bad.tar.gz"
        bad.write_bytes(b"not gzip")
        result = subprocess.run(
            [BASH, str(SCRIPT), str(bad)], capture_output=True, text=True, env=dict(self.box.env, TMPDIR=str(tmpdir)), check=False
        )
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(list(tmpdir.iterdir()), [])

    def test_a_tarball_without_a_binary_fails(self):
        result = self.box.run(self.box.tgz("empty.tar.gz", {"TaskSmack-1.0-Linux/share/readme.txt": b"x"}))
        self.assertEqual(result.returncode, 1)
        self.assertIn("no ELF binary under a bin/ directory", result.stderr)


@unittest.skipUnless(DPKG_DEB, "dpkg-deb isn't installed")
class DebTest(unittest.TestCase):
    def setUp(self):
        self.box = Sandbox(self)

    def test_a_deb_within_the_floor_passes(self):
        deb = self.box.deb("ok", "libc6 (>= 2.38), libstdc++6 (>= 13)", dynsym("GLIBC_2.38"))
        result = self.box.run(deb)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("Depends libc6 (>= 2.38), within", result.stdout)
        self.assertIn("usr/bin/TaskSmack: needs GLIBC_2.38, within", result.stdout)

    def test_a_lower_libc6_dependency_passes(self):
        deb = self.box.deb("low", "libgl1, libc6 (>= 2.34)", dynsym("GLIBC_2.34"))
        result = self.box.run(deb)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_a_libc6_dependency_above_the_floor_fails(self):
        deb = self.box.deb("high", "libc6 (>= 2.39)", dynsym("GLIBC_2.38"))
        result = self.box.run(deb)
        self.assertEqual(result.returncode, 1)
        self.assertIn("Depends libc6 (>= 2.39), above the 2.38 floor", result.stderr)

    def test_a_deb_without_a_libc6_dependency_fails(self):
        for depends in [None, "libgl1, libc6-dev (>= 2.38)"]:
            with self.subTest(depends=depends):
                deb = self.box.deb(f"none{0 if depends is None else 1}", depends, dynsym("GLIBC_2.38"))
                result = self.box.run(deb)
                self.assertEqual(result.returncode, 1)
                self.assertIn("Depends has no 'libc6 (>= ...)'", result.stderr)

    def test_a_deb_whose_binary_is_above_the_floor_fails(self):
        deb = self.box.deb("sym", "libc6 (>= 2.38)", dynsym("GLIBC_2.39"))
        result = self.box.run(deb)
        self.assertEqual(result.returncode, 1)
        self.assertIn("needs GLIBC_2.39, above", result.stderr)


@unittest.skipUnless(CPIO, "cpio is not installed")
class RpmTest(unittest.TestCase):
    """An .rpm (#4449): its automatic libc.so.6(GLIBC_...) Requires, then its binaries."""

    def setUp(self):
        self.box = Sandbox(self)

    def test_an_rpm_within_the_floor_passes(self):
        rpm = self.box.rpm("ok", ["libGL.so.1()(64bit)", "libc.so.6()(64bit)", "libc.so.6(GLIBC_2.34)(64bit)",
                                  "libc.so.6(GLIBC_2.38)(64bit)"], dynsym("GLIBC_2.38"))
        result = self.box.run(rpm)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("Requires libc.so.6(GLIBC_2.38), within", result.stdout)
        self.assertIn("usr/bin/TaskSmack: needs GLIBC_2.38, within", result.stdout)

    def test_a_relative_path_is_extracted(self):
        rpm = self.box.rpm("rel", ["libc.so.6(GLIBC_2.38)(64bit)"], dynsym("GLIBC_2.38"))
        result = subprocess.run([BASH, str(SCRIPT), rpm.name], capture_output=True, text=True, env=self.box.env,
                                cwd=rpm.parent, check=False)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("needs GLIBC_2.38, within", result.stdout)

    def test_a_requires_above_the_floor_fails(self):
        rpm = self.box.rpm("high", ["libc.so.6(GLIBC_2.39)(64bit)"], dynsym("GLIBC_2.38"))
        result = self.box.run(rpm)
        self.assertEqual(result.returncode, 1)
        self.assertIn("Requires libc.so.6(GLIBC_2.39), above the 2.38 floor", result.stderr)

    def test_an_rpm_without_a_versioned_libc_requires_fails(self):
        rpm = self.box.rpm("none", ["libc.so.6()(64bit)", "libX11.so.6()(64bit)"], dynsym("GLIBC_2.38"))
        result = self.box.run(rpm)
        self.assertEqual(result.returncode, 1)
        self.assertIn("names no libc.so.6(GLIBC_...)", result.stderr)

    def test_an_rpm_whose_binary_is_above_the_floor_fails(self):
        rpm = self.box.rpm("sym", ["libc.so.6(GLIBC_2.38)(64bit)"], dynsym("GLIBC_2.39"))
        result = self.box.run(rpm)
        self.assertEqual(result.returncode, 1)
        self.assertIn("needs GLIBC_2.39, above", result.stderr)

    def test_an_rpm_rpm_cannot_read_fails(self):
        rpm = self.box.rpm("bad", None, dynsym("GLIBC_2.38"))
        result = self.box.run(rpm)
        self.assertEqual(result.returncode, 1)
        self.assertIn("rpm -qp --requires failed", result.stderr)

    def test_an_rpm_that_will_not_extract_fails(self):
        rpm = self.box.dir / "corrupt.rpm"
        rpm.write_bytes(b"not a cpio archive")
        rpm.with_name("corrupt.rpm.requires").write_text("libc.so.6(GLIBC_2.38)(64bit)\n", encoding="utf-8")
        result = self.box.run(rpm)
        self.assertEqual(result.returncode, 1)
        self.assertIn("couldn't be extracted", result.stderr)


class DocsTest(unittest.TestCase):
    """The docs state the floor the release checks: change them together."""

    def test_the_floor_is_a_version(self):
        self.assertRegex(floor(), r"^\d+\.\d+$")

    def test_the_user_guide_states_the_floor(self):
        text = USER_GUIDE.read_text(encoding="utf-8")
        version = floor()
        self.assertGreaterEqual(text.count(f"glibc {version} or newer"), 2, "both the download and requirements text")
        self.assertIn(f"`libc6 (>= {version})`", text)
        self.assertIn(f"`GLIBC_{version}`", text)
        # Only the packages' sentences: the x86-64-v2 paragraph's "glibc 2.33 or newer" is about ld.so --help
        packages = [line for line in text.splitlines() if "packages" in line and "glibc" in line]
        self.assertEqual(len(packages), 2, "the download and System Requirements sentences")
        for line in packages:
            self.assertEqual(set(re.findall(r"glibc (\d+\.\d+) or newer", line)), {version}, line)

    def test_the_download_guide_states_the_floor(self):
        text = DOWNLOAD_GUIDE.read_text(encoding="utf-8")
        self.assertIn(f"glibc {floor()} or newer", text)
        self.assertEqual(set(re.findall(r"glibc (\d+\.\d+) or newer", text)), {floor()})


if __name__ == "__main__":
    unittest.main()
