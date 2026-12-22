#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Synthetic fixtures only; never stages a real driver image or stock file."""
import hashlib
import importlib.util
import json
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

sys.dont_write_bytecode = True
ROOT = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location('stage', ROOT / 'stage-gnss-package.py')
m = importlib.util.module_from_spec(spec)
spec.loader.exec_module(m)

LIB = bytes((i * 7 + 1) & 0xFF for i in range(10000))
CFG = b'<?xml version="1.0"?>\n<mnl_config/>\n'
EXPECTED = {m.LIBMNL: hashlib.sha256(LIB).hexdigest(), m.CONFIG: hashlib.sha256(CFG).hexdigest()}
ARCHIVE_TOOLS = ('bsdtar', 'mkfs.erofs', 'dump.erofs', 'img2simg')


def dll():
    """Smallest ARM64 PE32+ GUI-subsystem DLL the checks accept."""
    data = bytearray(0x400)
    data[:2] = b'MZ'
    struct.pack_into('<I', data, 60, 64)
    data[64:68] = b'PE\0\0'
    struct.pack_into('<HHIIIHH', data, 68, 0xaa64, 1, 0, 0, 0, 240, 0x2022)
    op = 88
    struct.pack_into('<H', data, op, 0x20b)
    struct.pack_into('<H', data, op + 68, 2)
    struct.pack_into('<I', data, op + 108, 16)
    struct.pack_into('<II', data, op + 240 + 16, 0x200, 0x200)
    return bytes(data)


def lp_super(vendor, first_sector=2048):
    """Raw super image with LP metadata (v10.0) holding vendor_a at first_sector."""
    vendor += bytes(-len(vendor) % 4096)
    size = first_sector * 512 + len(vendor)
    image = bytearray(size)
    image[first_sector * 512:] = vendor
    maximum = 4096
    geometry = bytearray(52)
    struct.pack_into('<II', geometry, 0, 0x616C4467, 52)
    struct.pack_into('<III', geometry, 40, maximum, 1, 4096)
    geometry[8:40] = hashlib.sha256(geometry).digest()
    image[4096:4148] = geometry
    image[8192:8244] = geometry
    partitions = b'vendor_a'.ljust(36, b'\0') + struct.pack('<4I', 1, 0, 1, 0)
    partitions += b'odm_a'.ljust(36, b'\0') + struct.pack('<4I', 1, 1, 0, 0)
    extents = struct.pack('<QIQI', len(vendor) // 512, 0, first_sector, 0)
    groups = b'default'.ljust(36, b'\0') + struct.pack('<IQ', 0, 0)
    devices = struct.pack('<QIIQ', first_sector, 0, 0, size) + b'super'.ljust(36, b'\0') + struct.pack('<I', 0)
    tables = partitions + extents + groups + devices
    header = bytearray(128)
    struct.pack_into('<IHHI', header, 0, 0x414C5030, 10, 0, 128)
    struct.pack_into('<I', header, 44, len(tables))
    header[48:80] = hashlib.sha256(tables).digest()
    offset = 0
    for at, table, width in ((80, partitions, 52), (92, extents, 24), (104, groups, 48), (116, devices, 64)):
        struct.pack_into('<III', header, at, offset, len(table) // width, width)
        offset += len(table)
    header[12:44] = hashlib.sha256(header).digest()
    image[12288:12288 + 128 + len(tables)] = bytes(header) + tables
    return bytes(image)


def sparse(raw, block=4096):
    """Sparse image with raw, fill, skip and CRC chunks."""
    assert len(raw) % block == 0
    chunks, count = [], 0
    for i in range(0, len(raw), block):
        piece = raw[i:i + block]
        if piece == bytes(block):
            chunks.append(struct.pack('<HHII', 0xCAC3, 0, 1, 12))
        elif piece == piece[:4] * (block // 4):
            chunks.append(struct.pack('<HHII', 0xCAC2, 0, 1, 16) + piece[:4])
        else:
            chunks.append(struct.pack('<HHII', 0xCAC1, 0, 1, 12 + block) + piece)
        count += 1
    chunks.append(struct.pack('<HHII', 0xCAC4, 0, 0, 16) + bytes(4))
    head = struct.pack('<IHHHHIII', 0xED26FF3A, 1, 0, 28, 12, block, count, len(chunks)) + bytes(4)
    return head + b''.join(chunks)


class StagingTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix='gnss-package-fixture-')
        self.addCleanup(self.tmp.cleanup)
        self.base = Path(self.tmp.name)
        self.output = self.base / 'package'
        self.build = self.base / 'build'
        self.build.mkdir()
        self.inf = self.base / 'MtkGnss.inf'
        self.inf.write_bytes((ROOT / 'MtkGnss.inf').read_bytes())
        (self.build / 'MtkGnss.dll').write_bytes(dll())
        self.lib = self.base / 'libmnl.so'
        self.lib.write_bytes(LIB)
        self.cfg = self.base / 'MNL_Config.xml'
        self.cfg.write_bytes(CFG)
        self.report = {'status': 'passed', 'engine_host': 'engine/ sources', 'umdf': '2.33',
                       'source_sha256': {'Windows/MtkGnss/MtkGnss.inf': m.sha(self.inf.read_bytes())},
                       'artifacts': {'MtkGnss.dll': {'sha256': m.sha(dll())}}}
        self.rp = self.build / 'mtkgnss-verification.json'
        self.write_report()

    def write_report(self):
        self.rp.write_text(json.dumps(self.report))

    def stage(self, stock=None):
        return m.stage(self.rp, self.inf, self.output, stock or ('files', self.lib, self.cfg), EXPECTED)

    def fails(self, text, stock=None):
        with self.assertRaisesRegex(ValueError, text):
            self.stage(stock)
        self.assertFalse(self.output.exists())

    def test_files(self):
        manifest = self.stage()
        self.assertEqual(sorted(p.name for p in self.output.iterdir()),
                         ['MNL_Config.xml', 'MtkGnss.dll', 'MtkGnss.inf', 'libmnl.so', 'manifest.json'])
        self.assertEqual((self.output / 'libmnl.so').read_bytes(), LIB)
        self.assertEqual((self.output / 'MtkGnss.inf').read_bytes(), self.inf.read_bytes())
        self.assertEqual(manifest['files']['libmnl.so'], EXPECTED[m.LIBMNL])
        self.assertEqual(manifest['umdf_library_version'], '2.33')
        driver_ver = next(line.split('=', 1)[1] for line in self.inf.read_text().splitlines()
                          if line.startswith('DriverVer='))
        self.assertEqual(manifest['driver_ver'], driver_ver)
        with self.assertRaisesRegex(ValueError, 'output already exists'):
            self.stage()

    def test_stock_hash(self):
        self.cfg.write_bytes(CFG + b' ')
        self.fails('not the identified stock MNL_Config.xml')
        self.assertNotEqual(m.STOCK_SHA256[m.LIBMNL], EXPECTED[m.LIBMNL])
        with self.assertRaisesRegex(ValueError, 'not the identified stock libmnl.so'):
            m.stage(self.rp, self.inf, self.output, ('files', self.lib, self.cfg))

    def test_vendor_tree(self):
        tree = self.base / 'vendor'
        (tree / 'lib64').mkdir(parents=True)
        (tree / 'etc').mkdir()
        (tree / 'lib64/libmnl.so').write_bytes(LIB)
        self.fails('vendor tree has no etc/MNL_Config.xml', ('vendor', tree))
        (tree / 'etc/MNL_Config.xml').write_bytes(CFG)
        self.assertEqual(self.stage(('vendor', tree))['stock_source'], 'extracted vendor tree')
        # The mt6789 copy wins over lib64/libmnl.so.
        shutil.rmtree(self.output)
        (tree / 'lib64/mt6789').mkdir()
        (tree / 'lib64/mt6789/libmnl.so').write_bytes(LIB[:-1])
        self.fails('not the identified stock libmnl.so', ('vendor', tree))

    def test_report(self):
        for key, value, text in (('status', 'failed', 'did not pass'),
                                 ('engine_host', 'absent (EngineAbsent.c)', 'without the engine host'),
                                 ('umdf', '2.31', 'UMDF version')):
            saved = self.report[key]
            self.report[key] = value
            self.write_report()
            self.fails(text)
            self.report[key] = saved
        self.write_report()
        (self.build / 'MtkGnss.dll').write_bytes(dll()[:-1] + b'\1')
        self.fails('driver hash mismatch')
        broken = bytearray(dll())
        struct.pack_into('<H', broken, 88 + 68, 1)
        (self.build / 'MtkGnss.dll').write_bytes(bytes(broken))
        self.report['artifacts']['MtkGnss.dll']['sha256'] = m.sha(bytes(broken))
        self.write_report()
        self.fails('not a Windows GUI subsystem DLL')

    def test_inf(self):
        self.inf.write_bytes(self.inf.read_bytes() + b'\n; changed after the build\n')
        self.fails('INF differs from the one built')
        for old, new, text in ((b'UmdfLibraryVersion=2.33', b'UmdfLibraryVersion=2.31', 'UMDF library version'),
                               (b'MNL_Config.xml=1\r\n', b'\r\n', 'unexpected source files'),
                               (b'MNL_Config.xml=1\n', b'\n', 'unexpected source files'),
                               (b'ProcessSharingDisabled', b'ProcessSharingEnabled', 'process is shared')):
            source = (ROOT / 'MtkGnss.inf').read_bytes()
            if old not in source:
                continue
            self.inf.write_bytes(source.replace(old, new))
            self.report['source_sha256']['Windows/MtkGnss/MtkGnss.inf'] = m.sha(self.inf.read_bytes())
            self.write_report()
            self.fails(text)

    def test_output_in_repository(self):
        self.output = ROOT / 'package-fixture'
        with self.assertRaisesRegex(ValueError, 'outside the repository'):
            self.stage()
        self.assertFalse(self.output.exists())

    def test_sparse_reader(self):
        raw = bytes(range(256)) * 16 + b'\xab\xcd\xef\x01' * 1024 + bytes(4096) + bytes(range(255, -1, -1)) * 16
        path = self.base / 'x.img'
        path.write_bytes(sparse(raw))
        with path.open('rb') as stream:
            image = m.SparseImage(stream)
            self.assertFalse(image.raw)
            self.assertEqual(image.size, len(raw))
            for offset, length in ((0, len(raw)), (4093, 10), (5000, 9000), (8190, 4100), (len(raw) - 3, 3)):
                self.assertEqual(image.read_at(offset, length), raw[offset:offset + length])
            with self.assertRaises(ValueError):
                image.read_at(len(raw) - 3, 4)
        path.write_bytes(raw)
        with path.open('rb') as stream:
            image = m.SparseImage(stream)
            self.assertTrue(image.raw and image.read_at(4093, 10) == raw[4093:4103])
        bad = bytearray(sparse(raw))
        struct.pack_into('<I', bad, 16, 5)
        path.write_bytes(bytes(bad))
        with path.open('rb') as stream, self.assertRaisesRegex(ValueError, 'block count'):
            m.SparseImage(stream)

    def test_super(self):
        vendor = bytes((i * 31) & 0xFF for i in range(3 * 4096 + 100))
        path = self.base / 'super.img'
        path.write_bytes(sparse(lp_super(vendor)))
        out = self.base / 'vendor_a.img'
        m.vendor_from_super(path, out)
        self.assertEqual(out.read_bytes()[:len(vendor)], vendor)
        corrupt = bytearray(lp_super(vendor))
        corrupt[12288 + 200] ^= 1
        path.write_bytes(bytes(corrupt))
        with self.assertRaisesRegex(ValueError, 'checksum'):
            m.vendor_from_super(path, self.base / 'other.img')

    @unittest.skipUnless(all(shutil.which(t) for t in ARCHIVE_TOOLS[1:3]), 'needs erofs-utils')
    def test_vendor_image(self):
        tree = self.base / 'tree'
        (tree / 'lib64/mt6789').mkdir(parents=True)
        (tree / 'lib64/mt6789/libmnl.so').write_bytes(LIB)
        image = self.base / 'vendor.img'
        subprocess.run(['mkfs.erofs', str(image), str(tree)], check=True, capture_output=True)
        self.fails('vendor_a has no etc/MNL_Config.xml', ('image', image))
        (tree / 'etc').mkdir()
        (tree / 'etc/MNL_Config.xml').write_bytes(CFG)
        image.unlink()
        self.fails('no vendor image', ('image', image))
        subprocess.run(['mkfs.erofs', str(image), str(tree)], check=True, capture_output=True)
        self.assertEqual(self.stage(('image', image))['stock_source'], 'vendor_a image')
        self.assertEqual((self.output / 'libmnl.so').read_bytes(), LIB)

    @unittest.skipUnless(all(shutil.which(t) for t in ARCHIVE_TOOLS), 'needs ' + ', '.join(ARCHIVE_TOOLS))
    def test_firmware_archive(self):
        tree = self.base / 'tree'
        (tree / 'lib64/mt6789').mkdir(parents=True)
        (tree / 'etc').mkdir()
        (tree / 'lib64/mt6789/libmnl.so').write_bytes(LIB)
        (tree / 'etc/MNL_Config.xml').write_bytes(CFG)
        erofs = self.base / 'vendor.erofs'
        subprocess.run(['mkfs.erofs', str(erofs), str(tree)], check=True, capture_output=True)
        raw = self.base / 'super.raw'
        raw.write_bytes(lp_super(erofs.read_bytes()))
        (self.base / 'pack/Firmware').mkdir(parents=True)
        subprocess.run(['img2simg', str(raw), str(self.base / 'pack/Firmware/super.img')], check=True, capture_output=True)
        archive = self.base / 'firmware.tar'
        subprocess.run(['bsdtar', '-cf', str(archive), '-C', str(self.base / 'pack'), 'Firmware'], check=True)
        work = self.base / 'work'
        manifest = self.stage(('archive', archive, work))
        self.assertFalse(work.exists())
        self.assertEqual((self.output / 'MNL_Config.xml').read_bytes(), CFG)
        self.assertEqual(manifest['files']['libmnl.so'], EXPECTED[m.LIBMNL])
        shutil.rmtree(self.output)
        work.mkdir()
        self.fails('new directory', ('archive', archive, work))
        work.rmdir()
        other = self.base / 'other.tar'
        subprocess.run(['bsdtar', '-cf', str(other), '-C', str(self.base), 'tree'], check=True)
        self.fails('no single Firmware/super.img', ('archive', other, work))
        self.assertFalse(work.exists())


if __name__ == '__main__':
    unittest.main(verbosity=1)
