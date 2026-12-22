#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Stage a verified ARM64 MtkGnss package with the two stock engine files, unsigned.

The report is the mtkgnss-verification.json that Windows/MtkGnss/build.py
writes next to MtkGnss.dll; the DLL must have been built with the engine
host. The stock files are not in the repository and are accepted only with
their stock SHA-256:

    libmnl.so        /vendor/lib64/mt6789/libmnl.so
    MNL_Config.xml   /vendor/etc/MNL_Config.xml

Give them in one of four ways:

    --files LIBMNL CONFIG       the two files
    --vendor-tree DIR           an extracted vendor_a partition root
    --vendor-image IMG          the stock vendor_a erofs image, read with
                                dump.erofs (erofs-utils)
    --firmware-archive RAR      the stock firmware archive; Firmware/super.img
                                is extracted into --work (a new, empty
                                directory that is removed afterwards), read
                                as an Android sparse image with LP metadata,
                                and vendor_a is read with dump.erofs. Needs
                                bsdtar and erofs-utils.

The package directory receives MtkGnss.dll, MtkGnss.inf, libmnl.so,
MNL_Config.xml and manifest.json. This is not InfVerif/Inf2Cat validation,
installation or a working-driver claim.
"""
import argparse
import bisect
import hashlib
import importlib.util
import json
from pathlib import Path
import shutil
import struct
import subprocess
import sys

LIBMNL, CONFIG = 'libmnl.so', 'MNL_Config.xml'
STOCK_SHA256 = {LIBMNL: 'ae71dc763ef0f69ee2be01fde6dd7c48e4c4ddd2aab4cd3eeaa868d0abb3c319',
                CONFIG: 'e7ec51bf060b486814dcadd5d82af07bba617fa53b1dd005dc54e55ea32ba88a'}
# Paths inside the vendor partition; the first one that exists is used.
VENDOR_PATHS = {LIBMNL: ('lib64/mt6789/libmnl.so', 'lib64/libmnl.so'), CONFIG: ('etc/MNL_Config.xml',)}
ARCHIVE_SUPER = 'Firmware/super.img'
VENDOR_PARTITION = 'vendor_a'
MAX_FILE = 64 * 1024 * 1024
MAX_SUPER = 16 * 1024 * 1024 * 1024
MAX_VENDOR = 2 * 1024 * 1024 * 1024
PACKAGE_FILES = ('MtkGnss.dll', LIBMNL, CONFIG)
UMDF = '2.33'


def sha(data):
    return hashlib.sha256(data).hexdigest()


def need(ok, message):
    if not ok:
        raise ValueError(message)


def verify_pe(data):
    """ARM64 PE32+ DLL for the Windows GUI subsystem, unsigned."""
    need(len(data) >= 64 and data[:2] == b'MZ', 'missing DOS header')
    pe = struct.unpack_from('<I', data, 60)[0]
    need(pe >= 64 and pe + 24 <= len(data) and data[pe:pe + 4] == b'PE\0\0', 'invalid PE header')
    machine, count = struct.unpack_from('<HH', data, pe + 4)
    size, flags = struct.unpack_from('<HH', data, pe + 20)
    op = pe + 24
    need(machine == 0xaa64 and count > 0 and flags & 2 and flags & 0x2000, 'not an executable ARM64 DLL')
    need(size >= 112 and op + size + count * 40 <= len(data), 'truncated PE headers')
    need(struct.unpack_from('<H', data, op)[0] == 0x20b, 'not PE32+')
    need(struct.unpack_from('<H', data, op + 68)[0] == 2, 'not a Windows GUI subsystem DLL')
    directories = struct.unpack_from('<I', data, op + 108)[0]
    need(directories <= (size - 112) // 8, 'truncated PE directories')
    if directories > 4:
        need(data[op + 144:op + 152] == bytes(8), 'unexpected Authenticode certificate')
    for i in range(count):
        row = op + size + i * 40
        length, offset = struct.unpack_from('<II', data, row + 16)
        need(not length or (offset > 0 and offset + length <= len(data)), 'section outside image')


def inf_sections(data):
    # Deliberately bounded to this project's source INF, not a general INF parser.
    sections, current = {}, None
    for raw in data.decode('utf-8-sig').splitlines():
        line = raw.split(';', 1)[0].strip()
        if not line:
            continue
        if line.startswith('[') and line.endswith(']'):
            current = line[1:-1].lower()
            need(current not in sections, 'duplicate INF section')
            sections[current] = []
        else:
            need(current is not None, 'INF entry outside section')
            sections[current].append(line.lower())
    return sections


def verify_inf(data):
    """Checks the package INF; returns its DriverVer."""
    sections = inf_sections(data)

    def entry(section, key):
        pairs = [line.split('=', 1)[1].strip() for line in sections.get(section, [])
                 if '=' in line and line.split('=', 1)[0].strip() == key]
        need(len(pairs) == 1, 'missing/duplicate INF ' + section + '/' + key)
        return pairs[0]
    need(entry('version', 'catalogfile') == 'mtkgnss.cat', 'unexpected catalog name')
    files = [n.lower() for n in PACKAGE_FILES]
    need(sorted(sections.get('sourcedisksfiles', [])) == sorted(n + '=1' for n in files), 'unexpected source files')
    need(sorted(sections.get('drivercopy', [])) == sorted(files), 'unexpected driver copy list')
    need(entry('install.nt', 'copyfiles') == 'drivercopy', 'copy section mismatch')
    need(entry('umdf', 'servicebinary') == '%13%\\mtkgnss.dll', 'service binary mismatch')
    need(entry('umdf', 'umdflibraryversion') == UMDF, 'UMDF library version is not ' + UMDF)
    need(entry('install.nt.wdf', 'umdfhostprocesssharing') == 'processsharingdisabled', 'engine host process is shared')
    need(entry('manufacturer', '%provider%') == 'models,ntarm64.10.0...26100', 'unexpected architecture/OS target')
    return entry('version', 'driverver')


def check_stock(name, data, expected):
    need(len(data) <= MAX_FILE, name + ' too large')
    need(sha(data) == expected[name], 'not the identified stock ' + name)
    return data


def from_files(libmnl, config, expected):
    return {LIBMNL: check_stock(LIBMNL, libmnl.read_bytes(), expected),
            CONFIG: check_stock(CONFIG, config.read_bytes(), expected)}


def from_vendor_tree(root, expected):
    root = root.resolve()
    files = {}
    for name, candidates in VENDOR_PATHS.items():
        path = next((root / c for c in candidates if (root / c).is_file()), None)
        need(path is not None, 'vendor tree has no ' + ' or '.join(candidates))
        need(path.resolve().is_relative_to(root), name + ' leaves the vendor tree')
        files[name] = check_stock(name, path.read_bytes(), expected)
    return files


class SparseImage:
    """Read-only view of an Android sparse image (or a raw one) by output offset."""

    def __init__(self, stream):
        self.stream = stream
        head = self._read_file(0, 28)
        magic, major, _, header, chunk_header, block, blocks, chunks = struct.unpack_from('<IHHHHIII', head)
        if magic != 0xED26FF3A:
            stream.seek(0, 2)
            self.size, self.raw = stream.tell(), True
            return
        need(major == 1 and header >= 28 and chunk_header >= 12 and block and block % 4 == 0,
             'unsupported sparse image header')
        self.raw, self.block = False, block
        self.starts, self.chunks = [], []
        offset, position = header, 0
        for _ in range(chunks):
            kind, _, count, total = struct.unpack('<HHII', self._read_file(offset, 12))
            data = offset + chunk_header
            if kind == 0xCAC1:
                need(total == chunk_header + count * block, 'bad raw chunk')
                self.starts.append(position); self.chunks.append((count, 'raw', data))
            elif kind == 0xCAC2:
                need(total == chunk_header + 4, 'bad fill chunk')
                self.starts.append(position); self.chunks.append((count, 'fill', self._read_file(data, 4)))
            elif kind == 0xCAC3:
                need(total == chunk_header, 'bad skip chunk')
                self.starts.append(position); self.chunks.append((count, 'skip', None))
            else:
                need(kind == 0xCAC4 and total == chunk_header + 4 and not count, 'bad sparse chunk')
            position += count
            offset += total
        need(position == blocks, 'sparse block count mismatch')
        self.size = blocks * block

    def _read_file(self, offset, length):
        self.stream.seek(offset)
        data = self.stream.read(length)
        need(len(data) == length, 'truncated image')
        return data

    def read_at(self, offset, length):
        need(0 <= offset and offset + length <= self.size, 'read outside the image')
        if self.raw:
            return self._read_file(offset, length)
        out = bytearray()
        while length:
            block, within = divmod(offset, self.block)
            index = bisect.bisect_right(self.starts, block) - 1
            count, kind, value = self.chunks[index]
            start = self.starts[index]
            n = min(length, (start + count) * self.block - offset)
            if kind == 'raw':
                out += self._read_file(value + (block - start) * self.block + within, n)
            elif kind == 'fill':
                out += (value * ((within % 4 + n) // 4 + 2))[within % 4:within % 4 + n]
            else:
                out += bytes(n)
            offset += n
            length -= n
        return bytes(out)


class _Stream:
    """seek/read over SparseImage for the LP metadata reader."""

    def __init__(self, image):
        self.image, self.position = image, 0

    def seek(self, offset, whence=0):
        self.position = offset

    def read(self, length):
        data = self.image.read_at(self.position, length)
        self.position += length
        return data


def _lp_reader():
    path = Path(__file__).resolve().parents[2] / 'Platforms/Teclast/t70proPkg/inspect-stock-modules.py'
    spec = importlib.util.spec_from_file_location('t70_stock_lp', path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module.logical_partitions


def vendor_from_super(super_path, vendor_path):
    """Writes the vendor_a partition of a (sparse) super image to vendor_path."""
    with super_path.open('rb') as stream:
        image = SparseImage(stream)
        need(0 < image.size <= MAX_SUPER, 'super image size out of bounds')
        parts, _ = _lp_reader()(_Stream(image), {'offset_bytes': 0, 'size_bytes': image.size})
        need(VENDOR_PARTITION in parts, 'super has no ' + VENDOR_PARTITION)
        part = parts[VENDOR_PARTITION]
        need(0 < part['bytes'] <= MAX_VENDOR, VENDOR_PARTITION + ' size out of bounds')
        with vendor_path.open('xb') as out:
            for extent in part['extents']:
                for offset in range(0, extent['bytes'], 4 * 1024 * 1024):
                    n = min(4 * 1024 * 1024, extent['bytes'] - offset)
                    out.write(image.read_at(extent['super_offset'] + offset, n) if extent['type'] == 0 else bytes(n))


def erofs_file(image, path):
    result = subprocess.run(['dump.erofs', '--cat', '--path=/' + path, str(image)],
                            capture_output=True, timeout=300)
    return result.stdout or None  # dump.erofs exits 0 for a missing path


def from_vendor_image(image, expected):
    need(shutil.which('dump.erofs'), 'dump.erofs is required to read a vendor image')
    need(image.is_file(), 'no vendor image ' + str(image))
    files = {}
    for name, candidates in VENDOR_PATHS.items():
        data = next((d for d in (erofs_file(image, c) for c in candidates) if d is not None), None)
        need(data is not None, VENDOR_PARTITION + ' has no ' + ' or '.join(candidates))
        files[name] = check_stock(name, data, expected)
    return files


def from_archive(archive, work, expected):
    need(not work.exists() and work.parent.is_dir(), '--work must be a new directory in an existing parent')
    need(shutil.which('bsdtar'), 'bsdtar is required for --firmware-archive')
    listing = subprocess.run(['bsdtar', '-tf', str(archive)], capture_output=True, text=True, timeout=600)
    need(listing.returncode == 0, 'cannot list the archive')
    need(listing.stdout.splitlines().count(ARCHIVE_SUPER) == 1, 'archive has no single ' + ARCHIVE_SUPER)
    work.mkdir()
    try:
        extracted = subprocess.run(['bsdtar', '-xf', str(archive), '-C', str(work), ARCHIVE_SUPER],
                                   capture_output=True, timeout=3600)
        super_path = work / ARCHIVE_SUPER
        need(extracted.returncode == 0 and super_path.is_file() and not super_path.is_symlink(),
             'cannot extract ' + ARCHIVE_SUPER)
        vendor = work / (VENDOR_PARTITION + '.img')
        vendor_from_super(super_path, vendor)
        super_path.unlink()
        return from_vendor_image(vendor, expected)
    finally:
        shutil.rmtree(work, ignore_errors=True)


def output_allowed(repo, resolved):
    """Outside the repository, or at a path its .gitignore excludes (e.g. Build/)."""
    if resolved != repo and repo not in resolved.parents:
        return True
    if resolved == repo or not (repo / '.git').exists():
        return False
    result = subprocess.run(['git', '-C', str(repo), 'check-ignore', '-q', '--no-index',
                             str(resolved.relative_to(repo))], capture_output=True)
    return result.returncode == 0


def stage(report_path, inf_path, output, stock, expected=STOCK_SHA256):
    """stock: ('files', libmnl, config) | ('vendor', dir) | ('image', img) | ('archive', rar, work)."""
    root = Path(__file__).resolve().parent
    repo = next((p for p in root.parents if (p / '.git').exists()), root)
    output = output.absolute()
    need(output_allowed(repo, output.resolve()), 'output must be outside the repository or in a git-ignored path')
    need(not output.exists() and not output.is_symlink(), 'output already exists')
    need(output.parent.is_dir(), 'output parent must already exist')
    report_bytes = report_path.read_bytes()
    report = json.loads(report_bytes)
    need(report.get('status') == 'passed', 'build report did not pass')
    need(report.get('engine_host') == 'engine/ sources', 'the DLL was built without the engine host')
    need(report.get('umdf') == UMDF, 'UMDF version not recorded')
    artifacts = report.get('artifacts', {})
    # Use the sibling artifact so a copied report cannot select an unrelated path.
    driver = (report_path.parent / 'MtkGnss.dll').read_bytes()
    need(sha(driver) == artifacts.get('MtkGnss.dll', {}).get('sha256'), 'driver hash mismatch')
    verify_pe(driver)
    inf = inf_path.read_bytes()
    recorded = report.get('source_sha256', {})
    need(sha(inf) in [v for k, v in recorded.items() if k.endswith('MtkGnss.inf')], 'INF differs from the one built')
    driver_ver = verify_inf(inf)
    kind = stock[0]
    if kind == 'files':
        files = from_files(stock[1], stock[2], expected)
    elif kind == 'vendor':
        files = from_vendor_tree(stock[1], expected)
    elif kind == 'image':
        files = from_vendor_image(stock[1], expected)
    else:
        files = from_archive(stock[1], stock[2], expected)
    package = {'MtkGnss.dll': driver, LIBMNL: files[LIBMNL], CONFIG: files[CONFIG], 'MtkGnss.inf': inf}
    manifest = {
        'status': 'unsigned_unvalidated_staging_only',
        'files': {name: sha(data) for name, data in sorted(package.items())},
        'build_report_sha256': sha(report_bytes),
        'source_inf': str(inf_path.resolve()), 'driver_ver': driver_ver, 'umdf_library_version': UMDF,
        'stock_source': {'files': 'two files', 'vendor': 'extracted vendor tree',
                         'image': VENDOR_PARTITION + ' image',
                         'archive': 'firmware archive ' + ARCHIVE_SUPER + ' ' + VENDOR_PARTITION}[kind],
        'stock_device_paths': {LIBMNL: '/vendor/lib64/mt6789/libmnl.so', CONFIG: '/vendor/etc/MNL_Config.xml'},
        'catalog_expected_but_not_generated': 'MtkGnss.cat',
        'inf2cat_command_template': 'Inf2Cat /driver:"<package-directory-on-Windows>" /os:10_GE_ARM64',
        'limitations': ['No CAT/signature generated; no InfVerif or Inf2Cat run.',
                        'No installation, OS load, engine start or fix validation.'],
    }
    # All input validation precedes creation. Exclusive mkdir refuses collisions.
    output.mkdir()
    try:
        for name, data in package.items():
            (output / name).write_bytes(data)
        (output / 'manifest.json').write_text(json.dumps(manifest, indent=2) + '\n')
    except BaseException:
        shutil.rmtree(output)
        raise
    return manifest


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--report', type=Path, required=True)
    p.add_argument('--inf', type=Path, default=Path(__file__).with_name('MtkGnss.inf'))
    p.add_argument('--output', type=Path, required=True)
    source = p.add_mutually_exclusive_group(required=True)
    source.add_argument('--files', type=Path, nargs=2, metavar=('LIBMNL', 'CONFIG'))
    source.add_argument('--vendor-tree', type=Path)
    source.add_argument('--vendor-image', type=Path)
    source.add_argument('--firmware-archive', type=Path)
    p.add_argument('--work', type=Path, help='new directory for --firmware-archive extraction')
    a = p.parse_args()
    if a.firmware_archive and not a.work:
        p.error('--firmware-archive needs --work')
    stock = (('files', *a.files) if a.files else ('vendor', a.vendor_tree) if a.vendor_tree
             else ('image', a.vendor_image) if a.vendor_image else ('archive', a.firmware_archive, a.work))
    try:
        result = stage(a.report, a.inf, a.output, stock)
    except (OSError, ValueError, TypeError, AttributeError, KeyError, struct.error,
            subprocess.SubprocessError) as error:
        print(json.dumps({'result': 'fail', 'error': str(error)}))
        return 1
    print(json.dumps(result, indent=2))
    return 0


if __name__ == '__main__':
    sys.exit(main())
