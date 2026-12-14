#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""stage-fm-package.py on synthetic inputs only: a fake ARM64 DLL, the source
INF and generated firmware whose hashes replace the stock constants."""
import importlib.util
import io
import json
from pathlib import Path
import struct
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.dont_write_bytecode = True
SCRIPT = Path(sys.argv[1]).resolve()
spec = importlib.util.spec_from_file_location('stage_fm', SCRIPT)
m = importlib.util.module_from_spec(spec)
spec.loader.exec_module(m)
ROOT = m.ROOT
STOCK = dict(m.STOCK_FIRMWARE)
SOURCES = ['Windows/MtkFm/Driver.c', 'Windows/MtkFm/FmCore.c', 'Windows/MtkFm/MtkFm.inf']


def dll(machine=0xaa64, flags=0x2022, subsystem=2, certificate=False):
    image = bytearray(512)
    image[:2] = b'MZ'
    struct.pack_into('<I', image, 60, 64)
    image[64:68] = b'PE\0\0'
    struct.pack_into('<HH', image, 68, machine, 1)
    struct.pack_into('<HH', image, 84, 240, flags)
    struct.pack_into('<H', image, 88, 0x20b)
    struct.pack_into('<H', image, 88 + 68, subsystem)
    struct.pack_into('<I', image, 88 + 108, 16)
    if certificate:
        struct.pack_into('<II', image, 88 + 144, 0x100, 0x20)
    return bytes(image)


class StagingTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix='fm-package-fixture-')
        self.addCleanup(self.tmp.cleanup)
        base = Path(self.tmp.name)
        self.build, self.firmware, self.output = base / 'build', base / 'firmware', base / 'package'
        self.build.mkdir()
        self.firmware.mkdir()
        stock = {}
        for i, name in enumerate(m.STOCK_FIRMWARE):
            data = bytes((i * 31 + k) & 0xFF for k in range(100 + i))
            (self.firmware / name).write_bytes(data)
            stock[name] = (len(data), m.sha(data))
        patcher = patch.object(m, 'STOCK_FIRMWARE', stock)
        patcher.start()
        self.addCleanup(patcher.stop)
        self.dll = dll()
        self.inf = (ROOT / 'Windows/MtkFm/MtkFm.inf').read_bytes()
        self.report = {'status': 'passed', 'umdf_minimum_version_required': 33,
                       'source_sha256': {p: m.sha((ROOT / p).read_bytes()) for p in SOURCES},
                       'artifacts': {}}

    def save(self):
        (self.build / 'MtkFm.dll').write_bytes(self.dll)
        (self.build / 'MtkFm.inf').write_bytes(self.inf)
        self.report['artifacts'] = {'MtkFm.dll': {'sha256': m.sha(self.dll)}, 'MtkFm.inf': {'sha256': m.sha(self.inf)}}
        (self.build / 'mtkfm-verification.json').write_text(json.dumps(self.report))

    def stage(self):
        self.save()
        return m.stage(self.build, self.firmware, self.output)

    def refused(self, message):
        with self.assertRaises(ValueError) as caught:
            self.stage()
        self.assertIn(message, str(caught.exception))
        self.assertFalse(self.output.exists())

    def test_package(self):
        manifest = self.stage()
        names = sorted(['MtkFm.dll', 'MtkFm.inf', *m.STOCK_FIRMWARE])
        self.assertEqual(sorted(p.name for p in self.output.iterdir()), sorted(names + ['manifest.json']))
        for name in names:
            source = self.build / name if name.startswith('MtkFm') else self.firmware / name
            self.assertEqual((self.output / name).read_bytes(), source.read_bytes())
            self.assertEqual(manifest['files'][name], m.sha(source.read_bytes()))
        self.assertEqual(json.loads((self.output / 'manifest.json').read_text()), manifest)
        self.assertEqual(manifest['status'], 'unsigned_unvalidated_staging_only')
        self.assertEqual(manifest['stock_firmware_device_dir'], '/vendor/firmware')
        self.assertEqual(manifest['umdf_library_version'], '2.33')

    def test_stock_table(self):
        table = STOCK
        self.assertEqual(sorted(table), sorted(f'mt66{d}_fm_v1_{k}.bin' for d in ('31', '35') for k in ('patch', 'coeff')))
        self.assertEqual({table[n][0] for n in table if 'patch' in n}, {1028})
        self.assertEqual({table[n][0] for n in table if 'coeff' in n}, {1092})
        self.assertEqual(table['mt6631_fm_v1_patch.bin'], table['mt6635_fm_v1_patch.bin'])
        self.assertEqual(table['mt6631_fm_v1_coeff.bin'], table['mt6635_fm_v1_coeff.bin'])
        self.assertTrue(all(len(h) == 64 and int(h, 16) >= 0 for _, h in table.values()))

    def test_firmware(self):
        name = 'mt6635_fm_v1_coeff.bin'
        good = (self.firmware / name).read_bytes()
        (self.firmware / name).write_bytes(good[:-1] + bytes([good[-1] ^ 1]))
        self.refused(name + ' is not the stock file')
        (self.firmware / name).write_bytes(good + b'\0')
        self.refused(name + ' is not the stock file')
        (self.firmware / name).unlink()
        self.refused('missing firmware ' + name)
        (self.firmware / name).symlink_to(self.firmware / 'mt6631_fm_v1_coeff.bin')
        self.refused('missing firmware ' + name)

    def test_report(self):
        self.report['status'] = 'failed'
        self.refused('did not pass')
        self.report['status'] = 'passed'
        self.report['umdf_minimum_version_required'] = 31
        self.refused('UMDF minimum')
        self.report['umdf_minimum_version_required'] = 33
        digest = self.report['source_sha256']['Windows/MtkFm/FmCore.c']
        self.report['source_sha256']['Windows/MtkFm/FmCore.c'] = '0' * 64
        self.refused('stale build: Windows/MtkFm/FmCore.c changed')
        self.report['source_sha256']['Windows/MtkFm/FmCore.c'] = digest
        self.report['source_sha256']['../outside'] = digest
        self.refused('unexpected source path')
        self.report['source_sha256'] = {}
        self.refused('no source hashes')

    def test_artifacts(self):
        self.save()
        (self.build / 'MtkFm.dll').write_bytes(dll(subsystem=3))
        with self.assertRaises(ValueError) as caught:
            m.stage(self.build, self.firmware, self.output)
        self.assertIn('MtkFm.dll hash mismatch', str(caught.exception))
        for image, message in ((dll(machine=0x8664), 'not an ARM64 DLL'), (dll(flags=0x22), 'not an ARM64 DLL'),
                               (dll(subsystem=1), 'not a Windows GUI subsystem DLL'),
                               (dll(certificate=True), 'Authenticode'), (b'MZ' + bytes(10), 'missing DOS header')):
            self.dll = image
            self.refused(message)
        self.dll = dll()
        self.inf = self.inf.replace(b'Description="MT6789 FM radio receiver"', b'Description="other"')
        self.refused('differs from the source INF')

    def test_inf(self):
        m.verify_inf(self.inf)
        self.assertEqual(m.inf_sections(self.inf)['devicesecurity'],
                         ['hkr,,security,0x00000000,"d:p(a;;ga;;;sy)(a;;grgw;;;ba)(a;;grgw;;;iu)"'])
        for old, new, message in (
                (b'UmdfLibraryVersion=2.33', b'UmdfLibraryVersion=2.31', 'UmdfLibraryVersion'),
                (b'mt6631_fm_v1_patch.bin\r\n', b'', 'driver copy'),
                (b'mt6631_fm_v1_patch.bin\n', b'', 'driver copy'),
                (b'(A;;GRGW;;;IU)', b'', 'device security'),
                (b'MTK\\MT6789_FM', b'MTK\\MT6789_GNSS', 'hardware ID'),
                (b'Class=System', b'Class=Media', 'class'),
                (b'ServiceBinary=%13%\\MtkFm.dll', b'ServiceBinary=%12%\\MtkFm.dll', 'service binary'),
                (b'DriverCopy=13', b'DriverCopy=12', 'driver store'),
                (b'UmdfService=MtkFm,Umdf', b'UmdfService=Other,Umdf', 'UMDF service')):
            if old not in self.inf:
                continue
            with self.assertRaises(ValueError) as caught:
                m.verify_inf(self.inf.replace(old, new, 1))
            self.assertIn(message, str(caught.exception))
        self.assertEqual(m.strip_comment('a="x;y" ; note'), 'a="x;y" ')

    def test_output(self):
        self.save()
        self.output.mkdir()
        with self.assertRaises(ValueError) as caught:
            m.stage(self.build, self.firmware, self.output)
        self.assertIn('already exists', str(caught.exception))
        self.assertEqual(list(self.output.iterdir()), [])
        self.output.rmdir()
        missing = self.output / 'deeper'
        with self.assertRaises(ValueError) as caught:
            m.stage(self.build, self.firmware, missing)
        self.assertIn('parent', str(caught.exception))
        with self.assertRaises(ValueError) as caught:
            m.stage(self.build, self.firmware, ROOT / 'Windows/MtkFm/package-fixture')
        self.assertIn('outside the repository', str(caught.exception))
        self.assertFalse((ROOT / 'Windows/MtkFm/package-fixture').exists())

    def test_cleanup(self):
        self.save()
        with patch.object(Path, 'write_text', side_effect=OSError('disk full')):
            with self.assertRaises(OSError):
                m.stage(self.build, self.firmware, self.output)
        self.assertFalse(self.output.exists())

    def test_command_line(self):
        self.save()
        out = io.StringIO()
        saved, sys.stdout = sys.stdout, out
        try:
            failed = m.main(['--build', str(self.build), '--firmware', str(self.build), '--output', str(self.output)])
            passed = m.main(['--build', str(self.build), '--firmware', str(self.firmware), '--output', str(self.output)])
        finally:
            sys.stdout = saved
        first, second = out.getvalue().split('\n', 1)
        self.assertEqual((failed, passed), (1, 0))
        self.assertEqual(json.loads(first)['result'], 'fail')
        self.assertEqual(json.loads(second)['status'], 'unsigned_unvalidated_staging_only')


if __name__ == '__main__':
    stream = io.StringIO()
    result = unittest.TextTestRunner(stream=stream, verbosity=2).run(
        unittest.defaultTestLoader.loadTestsFromTestCase(StagingTests))
    if not result.wasSuccessful():
        print(stream.getvalue())
        sys.exit(1)
    print(f'stage-fm-package: {result.testsRun} synthetic staging tests passed')
