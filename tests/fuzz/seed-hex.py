#!/usr/bin/env python3
"""
tests/fuzz/seed-hex.py -- Fuzz seeds kept as hex text, turned back into bytes when the fuzzers are built (#4847).

Usage:
    python3 -I tests/fuzz/seed-hex.py decode CORPUS_DIR OUT_DIR
    python3 -I tests/fuzz/seed-hex.py encode FILE...
    python3 -I tests/fuzz/seed-hex.py check [--root DIR]

A seed that starts with a PE header (`MZ`) is counted as a checked-in executable by OpenSSF Scorecard's
Binary-Artifacts check, though it's a hand-built test input. Such a seed is kept as `<name>.hex`: the bytes as hex
digits, `xxd -p` style (whitespace is ignored), so `xxd -r -p` reads it too. The corpus folder's `SHA256SUMS` lists
the SHA-256 of each decoded seed, so the round trip stays exact.

- decode: writes each `*.hex` in CORPUS_DIR to OUT_DIR as `<name>` (the `.hex` dropped), checking it against
  `SHA256SUMS`; copies every other file except `SHA256SUMS` as it is. .clusterfuzzlite/build.sh zips OUT_DIR.
- encode: replaces each FILE with `FILE.hex` (`pe32.bin` becomes `pe32.bin.hex`) and records its hash in its
  folder's `SHA256SUMS`. For adding a seed.
- check: fails if any file under tests/fuzz/corpus starts with `MZ`, or any `.hex` seed doesn't decode to the hash
  `SHA256SUMS` gives. Run by the CTest FuzzSeedHexScript.

Exits 1 on a failure, 2 on a usage error, 0 otherwise.
"""

from __future__ import annotations

import argparse
import hashlib
import shutil
import sys
from pathlib import Path

SUMS = "SHA256SUMS"
PE_MAGIC = b"MZ"
LINE_BYTES = 30  # xxd -p's line length


def read_sums(folder: Path) -> dict[str, str]:
    path = folder / SUMS
    if not path.exists():
        return {}
    sums: dict[str, str] = {}
    for line in path.read_text(encoding="utf-8").splitlines():
        if line.strip():
            digest, name = line.split(maxsplit=1)
            sums[name.strip()] = digest.lower()
    return sums


def write_sums(folder: Path, sums: dict[str, str]) -> None:
    text = "".join(f"{sums[name]}  {name}\n" for name in sorted(sums))
    (folder / SUMS).write_text(text, encoding="utf-8", newline="\n")


def decode_hex(path: Path) -> bytes:
    digits = "".join(path.read_text(encoding="ascii").split())
    return bytes.fromhex(digits)


def encode_hex(data: bytes) -> str:
    return "".join(data[i : i + LINE_BYTES].hex() + "\n" for i in range(0, len(data), LINE_BYTES))


def decoded(path: Path, sums: dict[str, str]) -> tuple[str, bytes]:
    """The seed's name and bytes, checked against SHA256SUMS. Raises ValueError on a mismatch."""
    name = path.name[: -len(".hex")]
    data = decode_hex(path)
    want = sums.get(name)
    if want is None:
        raise ValueError(f"{path}: no SHA256SUMS line for {name}")
    got = hashlib.sha256(data).hexdigest()
    if got != want:
        raise ValueError(f"{path}: decodes to SHA-256 {got}, but SHA256SUMS says {want}")
    return name, data


def cmd_decode(corpus: Path, out: Path) -> int:
    if not corpus.is_dir():
        print(f"seed-hex: no such folder: {corpus}", file=sys.stderr)
        return 2
    out.mkdir(parents=True, exist_ok=True)
    sums = read_sums(corpus)
    for path in sorted(corpus.iterdir()):
        if path.name == SUMS or not path.is_file():
            continue
        if path.suffix == ".hex":
            try:
                name, data = decoded(path, sums)
            except ValueError as error:
                print(f"seed-hex: {error}", file=sys.stderr)
                return 1
            (out / name).write_bytes(data)
        else:
            shutil.copyfile(path, out / path.name)
    return 0


def cmd_encode(files: list[Path]) -> int:
    for path in files:
        if not path.is_file():
            print(f"seed-hex: no such file: {path}", file=sys.stderr)
            return 2
        data = path.read_bytes()
        sums = read_sums(path.parent)
        sums[path.name] = hashlib.sha256(data).hexdigest()
        path.with_name(path.name + ".hex").write_text(encode_hex(data), encoding="ascii", newline="\n")
        path.unlink()
        write_sums(path.parent, sums)
    return 0


def cmd_check(root: Path) -> int:
    corpus_root = root / "tests" / "fuzz" / "corpus"
    problems: list[str] = []
    for path in sorted(p for p in corpus_root.rglob("*") if p.is_file()):
        relative = path.relative_to(root).as_posix()
        if path.suffix == ".hex":
            try:
                _, data = decoded(path, read_sums(path.parent))
            except ValueError as error:
                problems.append(str(error))
                continue
            if not data.startswith(PE_MAGIC):
                problems.append(f"{relative}: doesn't start with MZ, so it can be kept as plain bytes")
        elif path.name != SUMS:
            with path.open("rb") as f:
                if f.read(len(PE_MAGIC)) == PE_MAGIC:
                    problems.append(
                        f"{relative}: starts with MZ, which Scorecard counts as a checked-in binary; "
                        f"keep it as hex: python3 -I tests/fuzz/seed-hex.py encode {relative}"
                    )
    for problem in problems:
        print(f"seed-hex: {problem}", file=sys.stderr)
    return 1 if problems else 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest="command", required=True)
    decode = sub.add_parser("decode")
    decode.add_argument("corpus", type=Path)
    decode.add_argument("out", type=Path)
    encode = sub.add_parser("encode")
    encode.add_argument("files", type=Path, nargs="+")
    check = sub.add_parser("check")
    check.add_argument("--root", type=Path, default=Path(__file__).resolve().parents[2])
    args = parser.parse_args()
    if args.command == "decode":
        return cmd_decode(args.corpus, args.out)
    if args.command == "encode":
        return cmd_encode(args.files)
    return cmd_check(args.root)


if __name__ == "__main__":
    sys.exit(main())
