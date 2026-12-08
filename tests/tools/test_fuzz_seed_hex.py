#!/usr/bin/env python3
"""Tests for tests/fuzz/seed-hex.py (#4847): fuzz seeds that start with a PE header are kept as hex, and
.clusterfuzzlite/build.sh decodes them byte for byte. Registered in tests/CMakeLists.txt as FuzzSeedHexScript.
"""

from __future__ import annotations

import hashlib
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "tests" / "fuzz" / "seed-hex.py"
PE_SEED = b"MZ\x90\x00" + bytes(range(256)) * 3


def run(*args: str) -> subprocess.CompletedProcess:
    return subprocess.run([sys.executable, "-I", str(SCRIPT), *args], capture_output=True, text=True)


class SeedHexTests(unittest.TestCase):
    def setUp(self):
        self.scratch = tempfile.TemporaryDirectory()
        self.root = Path(self.scratch.name)
        self.corpus = self.root / "tests" / "fuzz" / "corpus" / "fuzz_x"
        self.corpus.mkdir(parents=True)

    def tearDown(self):
        self.scratch.cleanup()

    def test_the_repository_passes(self):
        result = run("check")
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_the_repository_holds_no_seed_that_starts_with_mz(self):
        for path in (ROOT / "tests" / "fuzz" / "corpus").rglob("*"):
            if path.is_file() and path.suffix != ".hex":
                with self.subTest(path=path), path.open("rb") as f:
                    self.assertNotEqual(f.read(2), b"MZ")

    def test_encode_then_decode_gives_the_same_bytes(self):
        (self.corpus / "pe.bin").write_bytes(PE_SEED)
        (self.corpus / "plain.bin").write_bytes(b"VS_VERSION_INFO")
        self.assertEqual(run("encode", str(self.corpus / "pe.bin")).returncode, 0)
        self.assertFalse((self.corpus / "pe.bin").exists())
        hex_text = (self.corpus / "pe.bin.hex").read_text(encoding="ascii")
        self.assertTrue(hex_text.startswith("4d5a9000"))
        self.assertTrue(all(len(line) <= 60 for line in hex_text.splitlines()), "xxd -p's 60-digit lines")
        sums = (self.corpus / "SHA256SUMS").read_text(encoding="utf-8")
        self.assertIn(f"{hashlib.sha256(PE_SEED).hexdigest()}  pe.bin\n", sums)

        out = self.root / "out"
        result = run("decode", str(self.corpus), str(out))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(sorted(p.name for p in out.iterdir()), ["pe.bin", "plain.bin"])
        self.assertEqual((out / "pe.bin").read_bytes(), PE_SEED)
        self.assertEqual((out / "plain.bin").read_bytes(), b"VS_VERSION_INFO")
        self.assertEqual(run("check", "--root", str(self.root)).returncode, 0)

    def test_a_changed_hex_seed_fails_decode_and_check(self):
        (self.corpus / "pe.bin").write_bytes(PE_SEED)
        run("encode", str(self.corpus / "pe.bin"))
        hex_path = self.corpus / "pe.bin.hex"
        hex_path.write_text(hex_path.read_text(encoding="ascii").replace("4d5a9000", "4d5a9001", 1), encoding="ascii")
        result = run("decode", str(self.corpus), str(self.root / "out"))
        self.assertEqual(result.returncode, 1)
        self.assertIn("SHA256SUMS says", result.stderr)
        self.assertEqual(run("check", "--root", str(self.root)).returncode, 1)

    def test_a_hex_seed_with_no_hash_fails(self):
        (self.corpus / "pe.bin.hex").write_text("4d5a\n", encoding="ascii")
        result = run("decode", str(self.corpus), str(self.root / "out"))
        self.assertEqual(result.returncode, 1)
        self.assertIn("no SHA256SUMS line", result.stderr)

    def test_check_fails_on_a_new_mz_file(self):
        (self.corpus / "new.bin").write_bytes(PE_SEED)
        result = run("check", "--root", str(self.root))
        self.assertEqual(result.returncode, 1)
        self.assertIn("tests/fuzz/corpus/fuzz_x/new.bin: starts with MZ", result.stderr)
        self.assertIn("seed-hex.py encode", result.stderr)

    def test_check_fails_on_a_hex_seed_that_needs_no_hex(self):
        (self.corpus / "plain.bin").write_bytes(b"plain")
        run("encode", str(self.corpus / "plain.bin"))
        result = run("check", "--root", str(self.root))
        self.assertEqual(result.returncode, 1)
        self.assertIn("doesn't start with MZ", result.stderr)

    def test_usage_errors(self):
        self.assertEqual(run("decode", str(self.root / "missing"), str(self.root / "out")).returncode, 2)
        self.assertEqual(run("encode", str(self.root / "missing.bin")).returncode, 2)
        self.assertEqual(run().returncode, 2)


if __name__ == "__main__":
    unittest.main()
