#!/usr/bin/env python3
"""
tools/check-disabled-nolint.py -- Fail on a NOLINT that names a check .clang-tidy turns off (#4372).

Usage:
    python -I tools/check-disabled-nolint.py [--fix] FILE...

A NOLINT, NOLINTNEXTLINE, NOLINTBEGIN or NOLINTEND that names a check the repository's .clang-tidy
disables (a `-check-name` entry in its Checks list) suppresses nothing, and clang-tidy doesn't report
an unused NOLINT. Such a comment reads as though a check ran at that line, and hides the ones that
matter. Each is reported as `file:line: names disabled <check>`. Exits 1 if any were found, else 0.

--fix rewrites them instead: the disabled names are dropped from the list, and a list left with only
live names keeps them. A list left empty drops the NOLINT marker but keeps its reason as a plain
comment ("// NOLINTNEXTLINE(...-vararg) - POSIX open() is variadic" becomes "// POSIX open() is
variadic"), and a marker with no reason goes. A NOLINTBEGIN and its NOLINTEND get the same rewrite,
so they still pair. Only `//` comments that start with the marker are rewritten; anything else is
reported and left for a person.
"""

from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent

# `// NOLINTNEXTLINE(a, b) - reason`: the code before the comment, the kind, the list, the rest.
_COMMENT = re.compile(r"^(?P<code>.*?)(?P<slashes>//\s*)(?P<kind>NOLINT(?:NEXTLINE|BEGIN|END)?)\((?P<checks>[^)]*)\)(?P<rest>.*)$")
_ANY_MARKER = re.compile(r"NOLINT(?:NEXTLINE|BEGIN|END)?\((?P<checks>[^)]*)\)")
# What sits between the list and the reason: " - ", " -- ", ": ", " — " and the like.
_SEPARATOR = re.compile(r"^\s*(?:[-:;,]+|—|–)?\s*")


def disabled_checks(clang_tidy: Path) -> set[str]:
    """The check names .clang-tidy's Checks list turns off (its `-name` entries, globs left out)."""
    text = clang_tidy.read_text(encoding="utf-8")
    block = re.search(r"^Checks:\s*>?\s*\n(?P<body>(?:[ \t]+.*\n|\s*\n)+)", text, re.MULTILINE)
    if block is None:
        raise SystemExit(f"{clang_tidy}: no Checks list")
    names = set()
    for entry in re.split(r"[,\s]+", block.group("body")):
        entry = entry.strip().strip("'\"")
        if entry.startswith("-") and "*" not in entry:
            names.add(entry[1:])
    return names


def comment_start(body: str) -> int | None:
    """Where the line's `//` comment starts, past string and character literals; None if it has none.

    A `// NOLINT(...)` inside "..." or R"(...)" is program data, never a comment to rewrite. A raw string or a
    block comment that runs over several lines isn't tracked: a marker on such a line is reported, not rewritten.
    """
    i = 0
    while i < len(body):
        ch = body[i]
        if body.startswith("//", i):
            return i
        if body.startswith("/*", i):
            end = body.find("*/", i + 2)
            if end < 0:
                return None
            i = end + 2
            continue
        if ch == "R" and i + 1 < len(body) and body[i + 1] == '"' and (i == 0 or not (body[i - 1].isalnum() or body[i - 1] == "_") or body[i - 1] in "uU8L"):
            open_paren = body.find("(", i + 2)
            if open_paren < 0:
                return None
            delimiter = body[i + 2 : open_paren]
            end = body.find(")" + delimiter + '"', open_paren + 1)
            if end < 0:
                return None
            i = end + len(delimiter) + 2
            continue
        if ch in "\"'":
            j = i + 1
            while j < len(body) and body[j] != ch:
                j += 2 if body[j] == "\\" else 1
            if j >= len(body):
                return None
            i = j + 1
            continue
        i += 1
    return None


def _names(checks: str) -> list[str]:
    return [name.strip() for name in checks.split(",") if name.strip()]


def rewrite_line(line: str, disabled: set[str]) -> str | None:
    """The line with its disabled NOLINT names dropped; None to delete it; the line itself if unchanged.

    Raises ValueError for a marker naming a disabled check in a shape this doesn't rewrite.
    """
    newline = line[len(line.rstrip("\r\n")):]
    body = line[: len(line) - len(newline)]
    marker = _ANY_MARKER.search(body)
    if marker is None or not any(name in disabled for name in _names(marker.group("checks"))):
        return line
    start = comment_start(body)
    if start is None or marker.start() < start:
        # Before any // comment: in a string or character literal it's program data, left alone; anywhere else (a
        # block comment, say) it's a marker this doesn't rewrite.
        if any(quote in body[: marker.start()] for quote in "\"'"):
            return line
        raise ValueError("NOLINT not at the start of a // comment")
    # The comment must begin with the marker: `code; // NOLINT(...)`, matched from where the comment starts.
    match = _COMMENT.match(body[start:])
    if match is None or match.group("code"):
        raise ValueError("NOLINT not at the start of a // comment")
    code_prefix = body[:start]
    names = _names(match.group("checks"))
    live = [name for name in names if name not in disabled]
    if len(live) == len(names):
        return line
    code, rest = code_prefix, match.group("rest")
    if live:
        separator = ", " if ", " in match.group("checks") else ","
        return f"{code}{match.group('slashes')}{match.group('kind')}({separator.join(live)}){rest}{newline}"
    reason = _SEPARATOR.sub("", rest, count=1).rstrip()
    if reason:
        return f"{code}// {reason}{newline}"
    if code.strip():
        return f"{code.rstrip()}{newline}"
    return None


def check_file(path: Path, disabled: set[str], fix: bool) -> list[str]:
    """The problems in one file, as `file:line: message`. With fix, rewrites what it can."""
    try:
        with path.open(encoding="utf-8", newline="") as file:  # newline="": each line keeps its own ending
            lines = file.read().splitlines(keepends=True)
    except (OSError, UnicodeDecodeError) as error:
        return [f"{path}: can't read: {error}"]
    problems = []
    out = []
    for number, line in enumerate(lines, start=1):
        try:
            new = rewrite_line(line, disabled)
        except ValueError as error:
            problems.append(f"{path}:{number}: {error}")
            out.append(line)
            continue
        if new == line:
            out.append(line)
            continue
        if not fix:
            marker = _ANY_MARKER.search(line)
            dead = [name for name in _names(marker.group("checks")) if name in disabled] if marker else []
            problems.append(f"{path}:{number}: names disabled {', '.join(dead)}")
            out.append(line)
        elif new is not None:
            out.append(new)
    if fix and out != lines:
        with path.open("w", encoding="utf-8", newline="") as file:
            file.write("".join(out))
    return problems


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0].strip())
    parser.add_argument("--fix", action="store_true", help="rewrite the comments instead of failing on them")
    parser.add_argument("--clang-tidy", type=Path, default=REPO_ROOT / ".clang-tidy", help=argparse.SUPPRESS)
    parser.add_argument("files", nargs="*", type=Path)
    args = parser.parse_args(argv)
    disabled = disabled_checks(args.clang_tidy)
    problems = [problem for path in args.files for problem in check_file(path, disabled, args.fix)]
    for problem in problems:
        print(problem)
    if problems and not args.fix:
        print(
            f"{len(problems)} NOLINT(s) name a check .clang-tidy disables, so they suppress nothing. "
            "Run: python tools/check-disabled-nolint.py --fix <files>",
            file=sys.stderr,
        )
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
