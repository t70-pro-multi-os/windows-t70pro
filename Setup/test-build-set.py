#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The rules a set is built under, on fixtures and on the INFs of the checkout.

No driver is built or signed here: build-signed-update.py's checks run on hand-made
PE images, on a record of shipped versions made for the test, and on the tree's INFs.
"""
from pathlib import Path
import hashlib
import json
import runpy
from tempfile import TemporaryDirectory
from unittest.mock import patch
import unittest

SETUP = Path(__file__).resolve().parent
WINDOWS = SETUP.parent
BUILDER = runpy.run_path(str(SETUP / 'build-signed-update.py'))
GLOBALS = BUILDER['main'].__globals__
PACKAGES, EXCLUDED = BUILDER['PACKAGES'], BUILDER['EXCLUDED']
OPTIONAL = 0x98


def image(code, certificate=b'', checksum=0):
    """A PE32+ image; with a certificate as signtool leaves it: the file padded to
    8 bytes, the table appended and entered in data directory 4, the checksum set."""
    header = bytearray(0x200)
    header[:2], header[0x3c:0x40], header[0x80:0x84] = b'MZ', (0x80).to_bytes(4, 'little'), b'PE\0\0'
    header[OPTIONAL:OPTIONAL + 2] = b'\x0b\x02'
    header[OPTIONAL + 64:OPTIONAL + 68] = checksum.to_bytes(4, 'little')
    data = bytes(header) + code
    if certificate:
        data += b'\0' * (-len(data) % 8)
        entry = OPTIONAL + 112 + 4 * 8
        data = data[:entry] + len(data).to_bytes(4, 'little') + len(certificate).to_bytes(4, 'little') + data[entry + 8:]
        data += certificate
    return data


def tree_infs():
    for inf in sorted([*WINDOWS.glob('*/*.inf'), *WINDOWS.glob('*/*/*.inf')]):
        if not {'Build', 'Toolchain', 'Tests', 'Setup', 'Tools'} & set(inf.relative_to(WINDOWS).parts):
            yield inf


class SetRuleTests(unittest.TestCase):
    def setUp(self):
        tmp = TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.tmp = Path(tmp.name).resolve()     # /var is a link on macOS; the builder resolves its paths

    def refused(self, function, *arguments):
        with self.assertRaises(SystemExit) as stop:
            function(*arguments)
        return str(stop.exception)

    def test_sd_pair_builds_only_ufs_and_tpm_without_stock_files(self):
        packages = BUILDER['sd_packages']()
        self.assertEqual(set(packages), {'MtkUfs', 'EmuTpmNv'})
        folders = {folder for folder, _ in packages.values()}
        commands = []
        def builder(command, log):
            commands.append(command)
            return type('Result', (), {'returncode': 0, 'stdout': ''})()
        # A path outside the mount cannot be passed to the builder.
        with patch.dict(GLOBALS, MOUNT=self.tmp, REPO=self.tmp / 'src', builder=builder):
            BUILDER['build'](self.tmp / 'out', 'python3', self.tmp.parent / 'no-stock', folders)
        self.assertEqual(len(commands), 2)
        self.assertEqual({c.split('Windows/build.py ')[1].split(' --output-dir ')[0] for c in commands},
                         {'--ufs', '--tpm-nv'})

    def test_signing_does_not_change_what_is_compared(self):
        digest = BUILDER['content_digest']
        code = bytes(range(1, 252))                      # not a multiple of 8: signtool pads
        built, signed, other = self.tmp / 'built.sys', self.tmp / 'signed.sys', self.tmp / 'other.sys'
        built.write_bytes(image(code))
        signed.write_bytes(image(code, certificate=b'PKCS7' * 300, checksum=0x1234abcd))
        other.write_bytes(image(code[:100] + b'\0' + code[101:], certificate=b'PKCS7' * 300, checksum=0x1234abcd))
        self.assertNotEqual(hashlib.sha256(built.read_bytes()).digest(), hashlib.sha256(signed.read_bytes()).digest())
        self.assertEqual(digest(built), digest(signed))
        self.assertNotEqual(digest(signed), digest(other))
        (self.tmp / 'text.dll').write_text('not an image')
        self.assertIn('is not a PE image', self.refused(digest, self.tmp / 'text.dll'))

    def test_package_below_the_shipped_version_or_with_other_bytes_is_refused(self):
        check = BUILDER['check_shipped']
        # The tablet's MtkCpu 0.1.5.5 of 12/17 came from no set that is still there: no bytes to compare.
        record = {'MtkCpu': {'12/15/2026,0.1.5.3': {'MtkCpu.sys': 'aa'}, '12/17/2026,0.1.5.5': {}},
                  'MtkUsb': {'12/9/2026,0.3.14.9': {'MtkUsb.sys': 'old'}, '12/20/2026,0.3.14.17': {'MtkUsb.sys': 'bb', 'MtkUsbRole.dll': 'cc'}}}
        self.assertIn('MtkCpu 12/15/2026,0.1.5.3 is older than the shipped 12/17/2026,0.1.5.5: raise DriverVer',
                      self.refused(check, record, {'MtkCpu': ['12/15/2026,0.1.5.3', {'MtkCpu.sys': 'aa'}]}))
        self.assertIn('MtkCpu 12/17/2026,0.1.5.5 was shipped with other bytes of MtkCpu.sys',
                      self.refused(check, record, {'MtkCpu': ['12/17/2026,0.1.5.5', {'MtkCpu.sys': 'dd'}]}))
        # Windows compares the date first, then the version (MSDN "How Windows Selects Drivers").
        self.assertIn('older than the shipped', self.refused(check, record, {'MtkCpu': ['12/16/2026,0.9.0.0', {'MtkCpu.sys': 'dd'}]}))
        self.assertIn('older than the shipped', self.refused(check, record, {'MtkUsb': ['12/10/2026,0.3.14.18', {}]}))
        check(record, {'MtkCpu': ['12/18/2026,0.1.0.0', {'MtkCpu.sys': 'dd'}]})
        check(record, {'MtkCpu': ['12/17/2026,0.1.5.6', {'MtkCpu.sys': 'dd'}]})
        # The same source built again gives the same bytes; one changed file of two is named.
        check(record, {'MtkUsb': ['12/20/2026,0.3.14.17', {'MtkUsb.sys': 'bb', 'MtkUsbRole.dll': 'cc'}]})
        message = self.refused(check, record, {'MtkUsb': ['12/20/2026,0.3.14.17', {'MtkUsb.sys': 'bb', 'MtkUsbRole.dll': 'ee'}]})
        self.assertIn('other bytes of MtkUsbRole.dll: raise DriverVer', message)
        check(record, {'MtkNew': ['1/1/2026,0.0.0.1', {'MtkNew.sys': 'ff'}]})

    def package(self, root, name, version, code):
        folder = root / name
        folder.mkdir(parents=True)
        (folder / f'{name}.inf').write_text(f'[Version]\nDriverVer = {version}\nCatalogFile={name}.cat\n')
        (folder / f'{name}.sys').write_bytes(image(code, certificate=b'signature of ' + name.encode()))
        (folder / f'{name}.cat').write_bytes(b'catalog')
        return hashlib.sha256(image(code).rstrip(b'\0')).hexdigest()

    def test_sets_still_in_out_count_as_shipped(self):
        record = self.tmp / 'shipped-versions.json'
        record.write_text(json.dumps({'MtkCpu': {'12/17/2026,0.1.5.5': {}}, 'MtkSd': {'12/20/2026,0.2.1.1': {'MtkSd.sys': 'recorded'}}}))
        out = self.tmp / 'out'
        self.package(out / 't70-woaupdate-a/WoaUpdate/Drivers', 'MtkSd', '12/20/2026,0.2.1.1', b'another build')
        self.package(out / 't70-woaupdate-a/WoaUpdate/Drivers', 'MtkCpu', '12/15/2026,0.1.5.3', b'cpu')
        self.package(out / 't70-woaupdate-b/WoaUpdate/Drivers', 'MtkSd', '12/21/2026,0.2.1.2', b'sd of b')
        self.package(out / 't70-woaupdate-b/WoaUpdate/Drivers', 'maliwddm', '12/21/2026,1.0.93.0', b'gpu')
        (out / 'halium-16').mkdir()                      # ~/out holds other builds too
        with patch.dict(GLOBALS, {'SHIPPED': record}):
            shipped = BUILDER['shipped'](out)
        self.assertEqual(sorted(shipped), ['MtkCpu', 'MtkSd'])     # the graphics packages have their own rule
        self.assertEqual(sorted(shipped['MtkCpu']), ['12/15/2026,0.1.5.3', '12/17/2026,0.1.5.5'])
        self.assertEqual(shipped['MtkSd']['12/20/2026,0.2.1.1'], {'MtkSd.sys': 'recorded'})   # the repository's record stands
        self.assertEqual(len(shipped['MtkSd']['12/21/2026,0.2.1.2']['MtkSd.sys']), 64)
        # A new build of 0.2.1.2 with other code is a second driver under one version.
        new = self.tmp / 'unsigned'
        self.package(new, 'MtkSd', '12/21/2026,0.2.1.2', b'sd of c')
        self.assertIn('MtkSd 12/21/2026,0.2.1.2 was shipped with other bytes of MtkSd.sys',
                      self.refused(BUILDER['check_shipped'], shipped, BUILDER['set_versions'](new)))

    def test_gpu_build_number_is_above_every_known_one(self):
        out = self.tmp / 'out'
        (out / 'mesa-umd/mt6789-95').mkdir(parents=True)
        record = self.tmp / 'shipped.json'
        record.write_text(json.dumps({'maliwddm': {'12/20/2026,1.0.93.0': {}}}))
        with patch.dict(GLOBALS, SHIPPED=record):
            self.assertEqual(BUILDER['next_gpu_build'](out), 96)
            self.package(out / 't70-woaupdate-b/WoaUpdate/Drivers', 'mtkvcu', '12/21/2026,1.0.99.0', b'vcu')
            self.assertEqual(BUILDER['next_gpu_build'](out), 100)

    def test_set_without_the_gpu_checkout_is_refused(self):
        with patch.dict(GLOBALS, GPU_REPO=self.tmp / 'empty'):
            self.assertIn('submodule update --init wddm-mali-g52', self.refused(BUILDER['gpu_build'], self.tmp, 'python3', 1))

    def test_every_driver_of_the_checkout_is_in_the_set_or_excluded_with_a_reason(self):
        BUILDER['check_tree']()
        stems = {inf.stem for inf in tree_infs()}
        self.assertEqual(set(PACKAGES) & set(EXCLUDED), set())
        self.assertEqual(set(EXCLUDED) - stems, set())   # no reason for a driver that is gone
        self.assertTrue(all(len(reason) > 20 for reason in EXCLUDED.values()))
        with patch.dict(GLOBALS, {'PACKAGES': {name: PACKAGES[name] for name in PACKAGES if name != 'MtkGnss'}}):
            self.assertIn('Windows/MtkGnss/MtkGnss.inf is neither in PACKAGES nor in EXCLUDED', self.refused(BUILDER['check_tree']))

    def test_inf_of_every_package_can_be_signed(self):
        checked = []
        for inf in tree_infs():
            if inf.stem in PACKAGES:
                BUILDER['check_package'](inf.stem, inf)
                checked.append(inf.stem)
        self.assertIn('MtkGnss', checked)
        self.assertGreater(len(checked), 20)

    def changed(self, old, new):
        text = (WINDOWS / 'MtkGnss/MtkGnss.inf').read_text()
        self.assertEqual(text.count(old), 1, old)
        inf = self.tmp / 'MtkGnss.inf'
        inf.write_text(text.replace(old, new))
        return self.refused(BUILDER['check_package'], 'MtkGnss', inf)

    def test_inf_that_cannot_be_signed_or_loaded_is_refused(self):
        # MSDN "INF SourceDisksFiles Section": a file of a signed package has an entry there and a CopyFiles directive.
        self.assertIn("copies ['mnl_config.xml'] without a SourceDisksFiles entry", self.changed('MNL_Config.xml=1\n', ''))
        self.assertIn("lists ['extra.bin'] in SourceDisksFiles without CopyFiles", self.changed('libmnl.so=1\n', 'libmnl.so=1\nextra.bin=1\n'))
        # MSDN "Specifying WDF Directives in INF Files".
        self.assertIn('needs one UmdfServiceOrder', self.changed('UmdfServiceOrder=MtkGnss\n', ''))
        self.assertIn('needs UmdfLibraryVersion 2.x and a ServiceBinary of the package', self.changed('UmdfLibraryVersion=2.33\n', ''))
        self.assertIn('ServiceBinary of the package', self.changed('ServiceBinary=%13%\\MtkGnss.dll', 'ServiceBinary=%13%\\Other.dll'))
        # Stage-Set.ps1 -Check knows a package by the name of its catalog.
        self.assertIn('needs CatalogFile=MtkGnss.cat', self.changed('CatalogFile=MtkGnss.cat', 'CatalogFile=Gnss.cat'))

    def test_missing_package_file_stops_the_build_before_signing(self):
        source = self.tmp / 'out/build/MtkGnss-package'
        source.mkdir(parents=True)
        (source / 'MtkGnss.inf').write_bytes((WINDOWS / 'MtkGnss/MtkGnss.inf').read_bytes())
        (source / 'MtkGnss.dll').write_bytes(image(b'gnss'))
        (source / 'libmnl.so').write_bytes(b'engine')
        (self.tmp / 'stock').mkdir()
        message = self.refused(BUILDER['assemble'], self.tmp / 'out', self.tmp / 'stock', {'MtkGnss': PACKAGES['MtkGnss']})
        self.assertIn('MtkGnss: MNL_Config.xml is neither built nor in', message)
        self.assertFalse((self.tmp / 'out/signed').exists())

    def test_checkout_is_not_behind_what_was_shipped(self):
        record, key = json.loads((SETUP / 'shipped-versions.json').read_text()), BUILDER['version_key']
        self.assertIn('12/17/2026,0.1.5.5', record['MtkCpu'])        # the tablet's, from no set of ~/out
        for versions in record.values():
            for version, binaries in versions.items():
                key(version)
                self.assertTrue(all(len(d) == 64 for d in binaries.values()), version)
        behind = [f'{inf.stem} {BUILDER["driver_version"](inf)} < {max(record[inf.stem], key=key)}' for inf in tree_infs()
                  if inf.stem in PACKAGES and inf.stem in record
                  and key(BUILDER['driver_version'](inf)) < key(max(record[inf.stem], key=key))]
        self.assertEqual(behind, [])


if __name__ == '__main__':
    unittest.main()
