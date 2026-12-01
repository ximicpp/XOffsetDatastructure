import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import check_old_name as check  # noqa: E402

BASE = "https://github.com/ximicpp/XOffsetDatastructure/releases/download"


def flagged(text, rel="README.md"):
    return [number for number, _ in check.leftovers(rel, text)]


class CheckOldNameTests(unittest.TestCase):
    def test_repository_urls_are_kept(self):
        self.assertEqual(flagged("see https://github.com/ximicpp/XOffsetDatastructure/pull/404 and "
                                 "ximicpp/xoffsetdatastructure"), [])

    def test_published_asset_keeps_its_old_basename(self):
        for n in range(1, 9):
            with self.subTest(preview=n):
                self.assertEqual(flagged(f"[a]({BASE}/v2.0.0-preview.{n}/xoffsetdatastructure-2.0.0-preview.{n}.tar.gz)"), [])
                self.assertEqual(flagged(f"{BASE}/v2.0.0-preview.{n}/xoffsetdatastructure-2.0.0-preview.{n}.manifest.json"), [])

    def test_old_basename_of_an_unpublished_version_is_refused(self):
        for version in ("2.0.0-preview.9", "2.0.0", "2.1.0"):
            with self.subTest(version=version):
                self.assertEqual(flagged(f"[a]({BASE}/v{version}/xoffsetdatastructure-{version}.tar.gz)"), [1])
                self.assertEqual(flagged(f"xoffsetdatastructure-{version}.tar.gz"), [1])

    def test_new_basename_passes(self):
        self.assertEqual(flagged(f"{BASE}/v2.0.0-preview.9/xbuffer-2.0.0-preview.9.tar.gz"), [])

    def test_old_names_outside_the_allowlist_are_refused(self):
        self.assertEqual(flagged("#include \"xoffsetdatastructure.hpp\"\nnamespace XOffsetDatastructure {}\nXOFFSET_HARDENED"),
                         [1, 2, 3])
        self.assertEqual(flagged("xoffset.hello and XOffsetCS and xoffset-competitor-v1"), [])


if __name__ == "__main__":
    unittest.main()
