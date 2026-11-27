#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise dump extent and status checks with sparse files."""
import os
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory
import unittest

NANDTEST = Path(__file__).with_name("nandtest").resolve()
RAW_PAGE = 16448


def segment(root, bus, cau, first, blocks, pages):
    path = root / f"bus{bus}-cau{cau}.b{first}.bin"
    with path.open("wb") as dump, path.with_suffix(".bin.st").open("wb") as status:
        dump.truncate(blocks * pages * RAW_PAGE)
        status.truncate(blocks * pages)
    return path


class DumpInputTest(unittest.TestCase):
    def setUp(self):
        self.tmp = TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.slc = self.root / "slc"
        self.slc.mkdir()
        for bus in range(2):
            for cau in range(2):
                segment(self.root, bus, cau, 0, 2088, 128)
                segment(self.slc, bus, cau, 2086, 2, 64)

    def check_input(self, expected=None):
        result = subprocess.run([NANDTEST, self.root, "--check-input"], capture_output=True,
                                text=True, env={**os.environ, "NANDTEST_GEO": "2088,128,64"})
        if expected is None:
            self.assertEqual(result.returncode, 0, result.stderr)
        else:
            self.assertNotEqual(result.returncode, 0, result.stdout)
            self.assertIn(expected, result.stderr)

    def test_complete(self):
        self.check_input()

    def test_overlapping_segments_with_same_total_size(self):
        segment(self.root, 0, 0, 0, 1044, 128)
        segment(self.root, 0, 0, 1043, 1044, 128)
        self.check_input("overlaps at block 1043")

    def test_gap(self):
        segment(self.root, 0, 0, 0, 2087, 128)
        self.check_input("missing block 2087")

    def test_truncated_status(self):
        with (self.root / "bus1-cau0.b0.bin.st").open("r+b") as status:
            status.truncate(2088 * 128 - 1)
        self.check_input("invalid data or status length")

    def test_truncated_data(self):
        with (self.root / "bus1-cau0.b0.bin").open("r+b") as dump:
            dump.truncate(2088 * 128 * RAW_PAGE - 1)
        self.check_input("invalid data or status length")

    def test_missing_slc_vfl_block(self):
        segment(self.slc, 0, 1, 2086, 1, 64)
        self.check_input("missing block 2087")


if __name__ == "__main__":
    unittest.main()
