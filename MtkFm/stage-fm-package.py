#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Stage the MtkFm driver package, unsigned.

--build is the directory Windows/MtkFm/build.py wrote (MtkFm.dll, MtkFm.inf,
mtkfm-verification.json); its recorded source hashes must match the tree.
--firmware is a directory holding the stock FM files of the vendor partition
(/vendor/firmware): mt6631_fm_v1_patch.bin, mt6631_fm_v1_coeff.bin,
mt6635_fm_v1_patch.bin and mt6635_fm_v1_coeff.bin. Each is accepted only with
its stock size and SHA-256. The firmware is never part of the repository; it
reaches the package only through this script.

The package is MtkFm.inf, MtkFm.dll, the four firmware files and
manifest.json. No catalog, signature, InfVerif run or installation.
"""
import argparse
import hashlib
import json
from pathlib import Path
import shutil
import struct
import subprocess
import sys

UMDF_MINOR = 33
# Stock vendor files; the MT6631 and MT6635 copies are identical.
STOCK_FIRMWARE = {
    'mt6631_fm_v1_patch.bin': (1028, 'ba35c74d26660729caf83b41a567e700f633b6c99384dfa6cbb3c17ceb767e26'),
    'mt6631_fm_v1_coeff.bin': (1092, 'd32f4a16b35f950ed1a57f2ae88f77ac4b5674d5c4210b65f6fe7912901fd8db'),
    'mt6635_fm_v1_patch.bin': (1028, 'ba35c74d26660729caf83b41a567e700f633b6c99384dfa6cbb3c17ceb767e26'),
    'mt6635_fm_v1_coeff.bin': (1092, 'd32f4a16b35f950ed1a57f2ae88f77ac4b5674d5c4210b65f6fe7912901fd8db'),
}
STOCK_DEVICE_DIR = '/vendor/firmware'
SECURITY = 'd:p(a;;ga;;;sy)(a;;grgw;;;ba)(a;;grgw;;;iu)'
ROOT = Path(__file__).resolve().parents[2]


def sha(data):
    return hashlib.sha256(data).hexdigest()


def need(ok, message):
    if not ok:
        raise ValueError(message)


def verify_dll(data):
    """An unsigned ARM64 PE32+ DLL for the Windows GUI subsystem (UMDF host)."""
    need(len(data) >= 64 and data[:2] == b'MZ', 'missing DOS header')
    pe = struct.unpack_from('<I', data, 60)[0]
    need(pe >= 64 and pe + 24 <= len(data) and data[pe:pe+4] == b'PE\0\0', 'invalid PE header')
    machine, count = struct.unpack_from('<HH', data, pe + 4)
    size, flags = struct.unpack_from('<HH', data, pe + 20)
    op = pe + 24
    need(machine == 0xaa64 and count > 0 and flags & 0x2002 == 0x2002, 'not an ARM64 DLL')
    need(size >= 112 and op + size + count * 40 <= len(data), 'truncated PE headers')
    need(struct.unpack_from('<H', data, op)[0] == 0x20b, 'not PE32+')
    need(struct.unpack_from('<H', data, op + 68)[0] == 2, 'not a Windows GUI subsystem DLL')
    directories = struct.unpack_from('<I', data, op + 108)[0]
    need(directories <= (size - 112) // 8, 'truncated PE directories')
    if directories > 4:
        need(data[op+144:op+152] == bytes(8), 'unexpected Authenticode certificate')
    for i in range(count):
        row = op + size + i * 40
        length, offset = struct.unpack_from('<II', data, row + 16)
        need(not length or (offset > 0 and offset + length <= len(data)), 'section outside image')


def strip_comment(raw):
    """Drop a ';' comment; a ';' inside a quoted string (the SDDL) is text."""
    quoted = False
    for i, c in enumerate(raw):
        if c == '"':
            quoted = not quoted
        elif c == ';' and not quoted:
            return raw[:i]
    return raw


def inf_sections(data):
    # Bounded to this project's INF, not a general INF parser.
    sections = {}
    current = None
    for raw in data.decode('utf-8-sig').splitlines():
        line = strip_comment(raw).strip()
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
    sections = inf_sections(data)
    def entry(section, key):
        pairs = [line.split('=', 1)[1].strip() for line in sections.get(section, [])
                 if '=' in line and line.split('=', 1)[0].strip() == key]
        need(len(pairs) == 1, 'missing/duplicate INF ' + section + '/' + key)
        return pairs[0]
    need(entry('version', 'class') == 'system', 'unexpected class')
    need(entry('version', 'catalogfile') == 'mtkfm.cat', 'unexpected catalog name')
    files = ['mtkfm.dll'] + list(STOCK_FIRMWARE)
    need(len(sections.get('sourcedisksfiles', [])) == len(files) and
         all(entry('sourcedisksfiles', name) == '1' for name in files), 'unexpected source files')
    need(sections.get('drivercopy') == files, 'unexpected driver copy list')
    need(entry('destinationdirs', 'drivercopy') == '13', 'driver files must go to the driver store (13)')
    need(entry('install.nt', 'copyfiles') == 'drivercopy', 'copy section mismatch')
    need(entry('manufacturer', '%provider%') == 'models,ntarm64.10.0...26100', 'unexpected architecture/OS target')
    need(sections.get('models.ntarm64.10.0...26100') == ['%description%=install,mtk\\mt6789_fm'], 'unexpected hardware ID')
    need(sections.get('devicesecurity') == ['hkr,,security,0x00000000,"' + SECURITY + '"'], 'unexpected device security')
    need(entry('install.nt.wdf', 'umdfservice') == 'mtkfm,umdf', 'UMDF service mismatch')
    need(entry('umdf', 'servicebinary') == '%13%\\mtkfm.dll', 'service binary mismatch')
    need(entry('umdf', 'umdflibraryversion') == f'2.{UMDF_MINOR}', 'UmdfLibraryVersion differs from the build')


def output_allowed(repo, resolved):
    """Outside the repository, or at a path its .gitignore excludes. The
    innermost repository holding the output decides: Windows/ is a
    submodule, which the outer one's check-ignore cannot look into."""
    if resolved != repo and repo not in resolved.parents:
        return True
    repo = next((p for p in resolved.parents if (p / '.git').exists() and (p == repo or repo in p.parents)),
                repo)
    if resolved == repo or not (repo / '.git').exists():
        return False
    result = subprocess.run(['git', '-C', str(repo), 'check-ignore', '-q', '--no-index',
                             str(resolved.relative_to(repo))], capture_output=True)
    return result.returncode == 0


def stage(build, firmware, output, root=ROOT):
    output = output.absolute()
    need(output_allowed(root, output.resolve()), 'output must be outside the repository or in a git-ignored path')
    need(not output.exists() and not output.is_symlink(), 'output already exists')
    need(output.parent.is_dir(), 'output parent must already exist')
    report_bytes = (build / 'mtkfm-verification.json').read_bytes()
    report = json.loads(report_bytes)
    need(report.get('status') == 'passed', 'build report did not pass')
    need(report.get('umdf_minimum_version_required') == UMDF_MINOR, 'UMDF minimum version not verified')
    sources = report.get('source_sha256')
    need(isinstance(sources, dict) and 'Windows/MtkFm/Driver.c' in sources, 'no source hashes in the report')
    for path, digest in sources.items():
        need(not Path(path).is_absolute() and '..' not in Path(path).parts, 'unexpected source path')
        file = root / path
        need(file.is_file() and sha(file.read_bytes()) == digest, 'stale build: ' + path + ' changed')
    files = {}
    for name in ('MtkFm.dll', 'MtkFm.inf'):
        data = (build / name).read_bytes()
        need(report.get('artifacts', {}).get(name, {}).get('sha256') == sha(data), name + ' hash mismatch')
        files[name] = data
    verify_dll(files['MtkFm.dll'])
    need(files['MtkFm.inf'] == (root / 'Windows/MtkFm/MtkFm.inf').read_bytes(), 'MtkFm.inf differs from the source INF')
    verify_inf(files['MtkFm.inf'])
    for name, (length, digest) in STOCK_FIRMWARE.items():
        path = firmware / name
        need(path.is_file() and not path.is_symlink(), 'missing firmware ' + name)
        data = path.read_bytes()
        need(len(data) == length and sha(data) == digest, name + ' is not the stock file')
        files[name] = data
    manifest = {
        'status': 'unsigned_unvalidated_staging_only',
        'files': {name: sha(data) for name, data in sorted(files.items())},
        'build_report_sha256': sha(report_bytes),
        'stock_firmware_device_dir': STOCK_DEVICE_DIR,
        'umdf_library_version': f'2.{UMDF_MINOR}',
        'catalog_expected_but_not_generated': 'MtkFm.cat',
        'inf2cat_command_template': 'Inf2Cat /driver:"<package-directory-on-Windows>" /os:10_GE_ARM64',
        'limitations': ['No CAT or signature generated; test signing happens on Windows.',
                        'No InfVerif, installation, receiver or audio validation.',
                        'The device appears only as a child of the CONN owner (MtkConn).'],
    }
    # All checks come first; an exclusive mkdir refuses collisions.
    output.mkdir()
    try:
        for name, data in files.items():
            (output / name).write_bytes(data)
        (output / 'manifest.json').write_text(json.dumps(manifest, indent=2) + '\n')
    except BaseException:
        shutil.rmtree(output)
        raise
    return manifest


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--build', type=Path, required=True, help='build.py output directory')
    p.add_argument('--firmware', type=Path, required=True,
                   help='directory with the stock ' + STOCK_DEVICE_DIR + ' FM files')
    p.add_argument('--output', type=Path, required=True, help='new package directory')
    a = p.parse_args(argv)
    try:
        result = stage(a.build, a.firmware, a.output)
    except (OSError, ValueError, TypeError, AttributeError, KeyError, struct.error) as error:
        print(json.dumps({'result': 'fail', 'error': str(error)}))
        return 1
    print(json.dumps(result, indent=2))
    return 0


if __name__ == '__main__':
    sys.exit(main())
