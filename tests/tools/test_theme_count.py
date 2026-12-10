#!/usr/bin/env python3
"""The number of bundled themes the docs give matches assets/themes (#4465).

README.md and the user guide say how many themes TaskSmack ships; that number must be the count of
assets/themes/*.toml, so adding or removing a theme fails here until the docs are updated. The WinGet
description gives no number at all: `wingetcreate update` carries the published package's locale fields
forward, so a count written there would stay wrong after the next theme lands.
"""

import re
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
THEMES = REPO / "assets" / "themes"
# Each place that states the count, and the pattern that finds it there.
DOCUMENTS = {
    "README.md": re.compile(r"(\d+) bundled themes"),
    "docs/guide/user-guide.md": re.compile(r"ships (\d+) themes"),
}
WINGET_LOCALE = REPO / "packaging" / "winget" / "TaskSmack.TaskSmack.locale.en-US.yaml"


def theme_count() -> int:
    return len(list(THEMES.glob("*.toml")))


class ThemeCountTest(unittest.TestCase):
    def test_there_are_themes(self):
        self.assertGreater(theme_count(), 0, f"no themes found in {THEMES}")

    def test_the_docs_give_the_number_of_theme_files(self):
        expected = theme_count()
        for relative, pattern in DOCUMENTS.items():
            with self.subTest(document=relative):
                text = (REPO / relative).read_text(encoding="utf-8")
                found = pattern.findall(text)
                self.assertTrue(found, f"{relative} no longer says how many themes ship ({pattern.pattern})")
                for number in found:
                    self.assertEqual(
                        int(number),
                        expected,
                        f"{relative} says {number} themes, but assets/themes holds {expected} .toml files",
                    )

    def test_the_winget_description_gives_no_count(self):
        text = WINGET_LOCALE.read_text(encoding="utf-8")
        self.assertIsNone(
            re.search(r"\d+\s+(?:\w+\s+)?themes", text),
            "the WinGet description names a theme count, which wingetcreate update would carry forward stale",
        )


if __name__ == "__main__":
    unittest.main()
