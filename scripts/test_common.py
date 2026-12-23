#!/usr/bin/env python3
"""Unit tests for shared stdlib utilities in scripts/_common.py."""

from __future__ import annotations

import hashlib
import struct
import sys
import tempfile
import unittest
import zlib
from pathlib import Path

SCRIPTS_DIR = Path(__file__).resolve().parent
if str(SCRIPTS_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPTS_DIR))

import _common  # noqa: E402


class CommonUtilsTest(unittest.TestCase):
    def test_atomic_write_bytes_and_text_lf(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            bin_path = root / "nested" / "data.bin"
            _common.atomic_write_bytes(bin_path, b"\x00\x01\x02\xff")
            self.assertEqual(bin_path.read_bytes(), b"\x00\x01\x02\xff")

            txt_path = root / "nested" / "note.txt"
            _common.atomic_write_text_lf(txt_path, "a\r\nb\rc\n")
            raw = txt_path.read_bytes()
            self.assertFalse(raw.startswith(b"\xef\xbb\xbf"))
            self.assertEqual(raw, b"a\nb\nc\n")

    def test_sha256_file_and_zip_deflate_size(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "sample.bin"
            payload = b"petitmeow-common-test-" * 256
            path.write_bytes(payload)
            self.assertEqual(_common.sha256_file(path), hashlib.sha256(payload).hexdigest())
            raw_sz, zip_sz = _common.measure_zip_deflate_size(path)
            self.assertEqual(raw_sz, len(payload))
            self.assertGreater(zip_sz, 0)
            self.assertLess(zip_sz, raw_sz)

    def test_png_helpers_and_sort_topo(self) -> None:
        self.assertEqual(_common.paeth_predictor(10, 20, 15), 15)
        self.assertEqual(_common.paeth_predictor(10, 20, 25), 10)
        self.assertEqual(_common.paeth_predictor(20, 10, 25), 10)
        self.assertEqual(_common.paeth_predictor(10, 10, 10), 10)

        chunk = _common.png_chunk(b"IEND", b"")
        self.assertEqual(chunk[:8], struct.pack(">I", 0) + b"IEND")
        expected_crc = zlib.crc32(b"IEND") & 0xFFFFFFFF
        self.assertEqual(struct.unpack(">I", chunk[8:12])[0], expected_crc)

        order = {"n2": 2, "n0": 0, "n1": 1}
        self.assertEqual(_common.sort_topo(["n2", "", "n1", "n2", "nx", "n0"], order), ["n0", "n1", "n2", "nx"])


if __name__ == "__main__":
    unittest.main()
