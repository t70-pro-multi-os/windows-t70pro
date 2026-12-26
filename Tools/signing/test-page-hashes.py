#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise only the signing plan and page-table presence check, without keys."""
from pathlib import Path
import runpy
import struct
import tempfile
import unittest

SIGN = runpy.run_path(str(Path(__file__).with_name("sign-hvf.py")))


class PageHashTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)

    def test_sign_and_verify_each_graphics_image_only(self):
        names = ("maliwddm", "mtkvcu", "MtkThermal", "d12lab", "MtkSystTimer")
        for name in names:
            folder = self.root / name
            folder.mkdir()
            (folder / (name + ".inf")).write_text(f"[Version]\nCatalogFile = {name}.cat\n")
            (folder / (name + ".sys")).write_bytes(b"fixture")
            if name == "maliwddm":
                (folder / "maliumd_fwd.dll").write_bytes(b"fixture")
                (folder / "malivk.json").write_text("{}")
            if name == "MtkSystTimer":
                (folder / "HalExtMtkSyst.dll").write_bytes(b"fixture")
        SIGN["stage_packages"](self.root, self.root / "stage", names)
        for name in names:
            directory = self.root / "stage" / name
            lines = (directory / "sign.cmd").read_text().splitlines()
            signing = [s for s in lines if " sign /fd " in s and " /ph " in s]
            checking = [s for s in lines if " verify /pa /v /ph " in s]
            expected = {"maliwddm": 2, "mtkvcu": 1}.get(name, 0)
            self.assertEqual(len(signing), expected, name)
            self.assertEqual(len(checking), expected, name)
            self.assertFalse(any(" /ph " in s and ('.cat"' in s or '.json"' in s) for s in lines))
            for image in directory.iterdir():
                if expected and image.suffix.lower() in (".dll", ".sys"):
                    self.assertTrue(any(f'"{image.name}"' in s for s in signing))
                    self.assertTrue(any(f'"{image.name}"' in s for s in checking))

    def test_only_accept_marker_inside_pe_certificate(self):
        marker = SIGN["PAGE_HASH_OID"]
        path = self.root / "test.dll"
        def check(data):
            path.write_bytes(data)
            return SIGN["has_page_hashes"](path)
        self.assertFalse(check(marker))
        for magic, offset in [(0x10b, 96), (0x20b, 112)]:
            data = bytearray(1088)
            data[:2] = b"MZ"
            struct.pack_into("<I", data, 60, 128)
            data[128:132] = b"PE\0\0"
            struct.pack_into("<H", data, 148, offset + 128)
            struct.pack_into("<H", data, 152, magic)
            struct.pack_into("<I", data, 152 + offset - 4, 16)
            entry = 152 + offset + 32
            struct.pack_into("<II", data, entry, 1024, 64)
            struct.pack_into("<IHH", data, 1024, 64, 0x200, 2)
            data[600:600 + len(marker)] = marker
            self.assertFalse(check(data))
            data[1040:1040 + len(marker)] = marker
            self.assertTrue(check(data))
            self.assertFalse(check(data[:-1]))
            for location, value in [(entry, 0), (entry + 4, 0xffffffff), (1024, 12), (1024, 65),
                                    (152 + offset - 4, 4)]:
                bad = bytearray(data)
                struct.pack_into("<I", bad, location, value)
                self.assertFalse(check(bad))


if __name__ == "__main__":
    unittest.main()
