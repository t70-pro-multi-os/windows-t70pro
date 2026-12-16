# SPDX-License-Identifier: BSD-2-Clause-Patent
import unittest

import configure_service


class ServiceConfigurationTest(unittest.TestCase):
    def test_explicit_share(self):
        path = r"D:\T70\사진 공유"
        result = configure_service.render_service(path, "sample-unique-id", read_only=True).decode("utf-16")
        self.assertIn(f"[{configure_service.KEY}]\r\n", result)
        self.assertIn('"ExportDirectory"="D:\\\\T70\\\\사진 공유"\r\n', result)
        self.assertIn('"Serial"="sample-unique-id"\r\n', result)
        self.assertIn('"ReadOnly"=dword:00000001\r\n', result)

    def test_only_local_path_and_bounded_serial(self):
        for path in (r"relative", r"C:relative", r"\\server\share", "C:\\foo\n", "C:\\foo:stream"):
            with self.subTest(path=path), self.assertRaises(ValueError):
                configure_service.render_service(path, "valid")
        for serial in ("", "line\nbreak", "x" * 65, "한글"):
            with self.subTest(serial=serial), self.assertRaises(ValueError):
                configure_service.render_service(r"D:\share", serial)

    def test_programdata_transfer_is_expand_string(self):
        result = configure_service.render_service(
            r"%ProgramData%\T70Transfer", "sample-unique-id", expand=True
        ).decode("utf-16")
        encoded = ",".join(
            f"{byte:02x}" for byte in
            (r"%ProgramData%\T70Transfer" + "\0").encode("utf-16-le")
        )
        self.assertIn(f'"ExportDirectory"=hex(2):{encoded}\r\n', result)
        with self.assertRaises(ValueError):
            configure_service.render_service(r"\\server\share", "valid", expand=True)
