#!/usr/bin/env python3
"""Tests for the AppStream metainfo's screenshots (#5005).

Software centers load each one from the docs site, which serves docs/ from main, and take PNG or JPEG only.
`appstreamcli validate --no-net` doesn't look at the files, so this checks that every link has its file in docs/,
that it is a PNG of the size the metainfo gives, and that tools/screenshots.sh still writes it.
"""

import struct
import unittest
import xml.etree.ElementTree as ET
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
METAINFO = REPO_ROOT / "assets" / "linux" / "app.tasksmack.TaskSmack.metainfo.xml.in"
SCREENSHOTS_SH = REPO_ROOT / "tools" / "screenshots.sh"
SITE = "https://mgradwohl.github.io/tasksmack/"
FOLDER = "images/screenshots/linux/appstream/"


def png_size(path):
    """The width and height in a PNG's IHDR, or None for a file that isn't a PNG."""
    head = path.read_bytes()[:24]
    if head[:8] != b"\x89PNG\r\n\x1a\n" or head[12:16] != b"IHDR":
        return None
    return struct.unpack(">II", head[16:24])


class MetainfoScreenshotsTest(unittest.TestCase):
    def setUp(self):
        self.screenshots = ET.parse(METAINFO).getroot().findall("screenshots/screenshot")

    def test_one_is_the_default_and_each_has_a_caption(self):
        self.assertGreaterEqual(len(self.screenshots), 2)
        self.assertEqual([s.get("type") for s in self.screenshots].count("default"), 1)
        for shot in self.screenshots:
            self.assertTrue(shot.findtext("caption", "").strip())

    def test_each_image_is_a_png_in_docs_of_the_size_given(self):
        for shot in self.screenshots:
            image = shot.find("image")
            url = image.text.strip()
            with self.subTest(url=url):
                self.assertTrue(url.startswith(SITE + FOLDER))
                path = REPO_ROOT / "docs" / url.removeprefix(SITE)
                self.assertTrue(path.is_file(), f"{path} is missing")
                self.assertEqual(png_size(path), (int(image.get("width")), int(image.get("height"))))

    def test_the_screenshot_script_writes_each(self):
        script = SCREENSHOTS_SH.read_text(encoding="utf-8")
        for shot in self.screenshots:
            name = Path(shot.find("image").text.strip()).stem
            self.assertIn(f'"{name}-$DARK"', script)


if __name__ == "__main__":
    unittest.main()
