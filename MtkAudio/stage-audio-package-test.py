#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Synthetic fixtures only; never stages or signs a real driver image."""
import copy
import importlib.util
import json
from pathlib import Path
import struct
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.dont_write_bytecode = True
ROOT = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location('stage', ROOT / 'stage-audio-package.py')
m = importlib.util.module_from_spec(spec)
spec.loader.exec_module(m)


class StagingTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix='t70-package-fixture-')
        self.addCleanup(self.tmp.cleanup)
        self.base = Path(self.tmp.name)
        self.output = self.base / 'package'
        self.rp = self.base / 'report.json'
        self.inf = self.base / 'source.inf'
        self.inf.write_bytes((ROOT / 'MtkAudio.inf').read_bytes())
        # Synthetic stand-in for the vendor ACF; the stock hash is patched.
        self.acf = self.base / 'aw882xx_acf.bin'
        self.acf.write_bytes(bytes(range(256)) * 3)
        patcher = patch.object(m, 'STOCK_ACF_SHA256', m.sha(self.acf.read_bytes()))
        patcher.start(); self.addCleanup(patcher.stop)
        self.image = bytearray(512)
        self.image[:2] = b'MZ'
        struct.pack_into('<I', self.image, 60, 64)
        self.image[64:68] = b'PE\0\0'
        struct.pack_into('<HH', self.image, 68, 0xaa64, 1)
        struct.pack_into('<HH', self.image, 84, 240, 2)
        struct.pack_into('<H', self.image, 88, 0x20b)
        struct.pack_into('<H', self.image, 156, 1)
        struct.pack_into('<I', self.image, 196, 16)
        self.report = {
            'audit_completed': True, 'driver_link_succeeded': True,
            'link': {'exit': 0}, 'unresolved_project_symbols': [],
            'components': [{'source': p.name, 'source_sha256': m.sha(p.read_bytes()), 'exit': 0, 'warnings': 0}
                           for p in ROOT.iterdir() if p.suffix in ('.c', '.cpp') and not p.stem.endswith('Test')],
            'project_headers_sha256': {p.name: m.sha(p.read_bytes()) for p in ROOT.glob('*.h')},
            'kmdf': {'headers': '1.33', 'libraries': '1.33', 'KMDF_MINIMUM_VERSION_REQUIRED': 33},
            'kmdf_binary_minimum': {'linked_minimum': {'value': 33}},
            'driver_image': '/unrelated/build/MtkAudio.sys',
        }

    def save(self):
        (self.base / 'MtkAudio.sys').write_bytes(self.image)
        self.report['driver_sha256'] = m.sha(self.image)
        self.rp.write_text(json.dumps(self.report))

    def stage(self, acf=True):
        return m.stage(self.rp, self.inf, self.output, self.acf if acf else None)

    def test_source_inf_lists_no_acf(self):
        # The checked-in INF installs without the vendor blob.
        source = self.inf.read_bytes()
        self.assertEqual(m.verify_inf(source, False), '1.33')
        with self.assertRaises(ValueError): m.verify_inf(source, True)
        staged = m.enable_acf(source)
        self.assertEqual(m.verify_inf(staged, True), '1.33')
        with self.assertRaises(ValueError): m.verify_inf(staged, False)
        # Exactly the two marker lines change; nothing else.
        diff = [(a, b) for a, b in zip(source.decode().splitlines(), staged.decode().splitlines()) if a != b]
        self.assertEqual(diff, [(';optional-acf aw882xx_acf.bin=1', 'aw882xx_acf.bin=1'),
                                (';optional-acf aw882xx_acf.bin', 'aw882xx_acf.bin')])
        self.assertEqual(len(source.splitlines()), len(staged.splitlines()))
        with self.assertRaises(ValueError): m.enable_acf(staged)
        crlf = source.replace(b'\n', b'\r\n')
        self.assertEqual(m.enable_acf(crlf), staged.replace(b'\n', b'\r\n'))

    def test_success_without_acf(self):
        self.save()
        r = self.stage(acf=False)
        self.assertEqual({p.name for p in self.output.iterdir()}, {'MtkAudio.sys', 'MtkAudio.inf', 'manifest.json'})
        self.assertEqual((self.output / 'MtkAudio.inf').read_bytes(), self.inf.read_bytes())
        self.assertEqual((self.output / 'MtkAudio.sys').read_bytes(), self.image)
        self.assertEqual(set(r['files']), {'MtkAudio.sys', 'MtkAudio.inf'})
        self.assertEqual(r['files']['MtkAudio.inf'], r['source_inf_sha256'])
        self.assertIn('held powered down', r['amplifier_profile'])
        self.assertEqual(r['stock_acf_device_path'], '/vendor/firmware/aw882xx_acf.bin')
        self.assertEqual(r['kmdf_library_version'], '1.33')

    def test_success_with_acf_exact_bytes_no_catalog(self):
        self.save()
        r = self.stage()
        self.assertEqual({p.name for p in self.output.iterdir()},
                         {'MtkAudio.sys', 'MtkAudio.inf', 'aw882xx_acf.bin', 'manifest.json'})
        self.assertEqual((self.output / 'aw882xx_acf.bin').read_bytes(), self.acf.read_bytes())
        self.assertEqual(r['files']['aw882xx_acf.bin'], m.sha(self.acf.read_bytes()))
        self.assertEqual((self.output / 'MtkAudio.sys').read_bytes(), self.image)
        self.assertEqual((self.output / 'MtkAudio.inf').read_bytes(), m.enable_acf(self.inf.read_bytes()))
        self.assertNotEqual(r['files']['MtkAudio.inf'], r['source_inf_sha256'])
        self.assertEqual(r['status'], 'unsigned_unvalidated_staging_only')
        self.assertIn('/os:10_GE_ARM64', r['inf2cat_command_template'])
        with self.assertRaises(ValueError): self.stage()
        self.assertEqual((self.output / 'MtkAudio.sys').read_bytes(), self.image)

    def test_report_failures_no_directory(self):
        cases = [('audit_completed', False), ('driver_link_succeeded', False),
                 ('link', {'exit': 1}), ('unresolved_project_symbols', ['T70Missing']),
                 ('components', []), ('project_headers_sha256', {}),
                 ('kmdf', {}), ('kmdf', {'headers': '1.35', 'libraries': '1.35', 'KMDF_MINIMUM_VERSION_REQUIRED': 33}),
                 ('kmdf', {'headers': '1.33', 'libraries': '1.33', 'KMDF_MINIMUM_VERSION_REQUIRED': 31}),
                 ('kmdf_binary_minimum', {}), ('driver_image', 'wrong.sys')]
        original = copy.deepcopy(self.report)
        for key, value in cases:
            for acf in (False, True):
                with self.subTest(key=key, value=value, acf=acf):
                    self.report = copy.deepcopy(original); self.report[key] = value; self.save()
                    with self.assertRaises(ValueError): self.stage(acf)
                    self.assertFalse(self.output.exists())
        for field, value in (('source_sha256', 'stale'), ('warnings', 1), ('exit', 1)):
            with self.subTest(component=field):
                self.report = copy.deepcopy(original)
                self.report['components'][0][field] = value
                self.save()
                with self.assertRaises(ValueError): self.stage(False)
                self.assertFalse(self.output.exists())

    def test_hash_and_inf_failures(self):
        self.save()
        (self.base / 'MtkAudio.sys').write_bytes(b'corrupt')
        with self.assertRaises(ValueError): self.stage()
        self.assertFalse(self.output.exists())
        original = self.inf.read_text()
        for old, new, modes in [('MtkAudio.cat', 'Other.cat', (False, True)), ('MtkAudio.sys', 'Other.sys', (False, True)),
                                ('NTarm64', 'NTamd64', (False, True)), ('CopyFiles=DriverCopy', 'CopyFiles=Other', (False, True)),
                                ('KmdfLibraryVersion=1.33', 'KmdfLibraryVersion=1.35', (False, True)),
                                # An actively listed ACF would make the package uninstallable without it.
                                (';optional-acf aw882xx_acf.bin=1', 'aw882xx_acf.bin=1', (False, True)),
                                ('\n;optional-acf aw882xx_acf.bin\n', '\naw882xx_acf.bin\n', (False, True)),
                                # Staging with the ACF requires both marker lines.
                                ('\n;optional-acf aw882xx_acf.bin\n', '\n', (True,)),
                                (';optional-acf aw882xx_acf.bin=1', ';optional-acf other.bin=1', (True,))]:
            for acf in modes:
                with self.subTest(old=old, acf=acf):
                    self.save(); self.inf.write_text(original.replace(old, new))
                    with self.assertRaises(ValueError): self.stage(acf)
                    self.assertFalse(self.output.exists())

    def test_acf_must_be_stock(self):
        self.save()
        self.acf.write_bytes(self.acf.read_bytes()[:-1])
        with self.assertRaises(ValueError): self.stage()
        self.assertFalse(self.output.exists())
        with self.assertRaises(OSError): m.stage(self.rp, self.inf, self.output, self.base / 'missing.bin')
        self.assertFalse(self.output.exists())

    def test_pe_failures(self):
        good = bytes(self.image)
        for offset, fmt, value in [(68, '<H', 0x8664), (88, '<H', 0x10b),
                                   (156, '<H', 3), (60, '<I', 500),
                                   (196, '<I', 17), (232, '<I', 1),
                                   (344, '<I', 1024)]:
            with self.subTest(offset=offset):
                self.image = bytearray(good); struct.pack_into(fmt, self.image, offset, value); self.save()
                with self.assertRaises(ValueError): self.stage()
                self.assertFalse(self.output.exists())

    def test_output_location(self):
        repo = next(p for p in ROOT.parents if (p / '.git').exists())
        # Read-only git check-ignore: Build/ is ignored, the source tree is not.
        self.assertTrue(m.output_allowed(repo, repo / 'Windows/Build/not-created-package'))
        self.assertFalse(m.output_allowed(repo, ROOT / 'not-created-package'))
        self.assertFalse(m.output_allowed(repo, repo))
        self.assertTrue(m.output_allowed(repo, self.base / 'package'))

    def test_output_and_write_failure(self):
        self.save()
        with self.assertRaises(ValueError): m.stage(self.rp, self.inf, ROOT / 'not-created-package', self.acf)
        self.assertFalse((ROOT / 'not-created-package').exists())
        self.output.symlink_to(self.base / 'absent')
        with self.assertRaises(ValueError): self.stage()
        self.output.unlink()
        original = Path.write_bytes
        def fail(path, data):
            if path.name == 'MtkAudio.inf': raise OSError('injected disk failure')
            return original(path, data)
        with patch.object(Path, 'write_bytes', fail):
            with self.assertRaises(OSError): self.stage()
        self.assertFalse(self.output.exists())


if __name__ == '__main__':
    unittest.main()
