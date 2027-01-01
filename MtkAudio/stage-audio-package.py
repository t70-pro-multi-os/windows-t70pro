#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Stage a verified ARM64 MtkAudio link and its INF, unsigned.

The report is the one Windows/MtkAudio/build.py writes next to MtkAudio.sys.
aw882xx_acf.bin is optional: it is a stock vendor blob that is not in the
repository. Without --stock-acf the package is MtkAudio.inf + MtkAudio.sys and
the driver starts with both amplifiers held powered down (silent). With
--stock-acf (accepted only with the stock SHA256) the file is placed next to
MtkAudio.sys and the staged INF uncomments its two ";optional-acf " lines, so
the driver store receives it and the driver applies its register profile 0.
The source INF itself is never modified. It is UTF-8 text; the staged INF is
UTF-16LE with a byte order mark, the only encoding in which Windows reads INF
text outside ASCII (the FM endpoint's name) without the system code page.
This is not InfVerif/Inf2Cat validation, installation, or a working-driver claim.
"""
import argparse
import codecs
import hashlib
import json
from pathlib import Path
import shutil
import struct
import subprocess
import sys


STOCK_ACF_NAME = 'aw882xx_acf.bin'
STOCK_ACF_SHA256 = '4bb530416e53d20bdb4e42fd63a77e04c7d1aa26ced0c24404752bf967385bd5'
# Stock location on the Android vendor partition (vendor_a EROFS /firmware).
STOCK_ACF_DEVICE_PATH = '/vendor/firmware/aw882xx_acf.bin'
OPTIONAL_PREFIX = ';optional-acf '
ACF_LINES = {'sourcedisksfiles': STOCK_ACF_NAME + '=1', 'drivercopy': STOCK_ACF_NAME}


def sha(data):
    return hashlib.sha256(data).hexdigest()


def need(ok, message):
    if not ok:
        raise ValueError(message)


def production_sources(here):
    """Every source compiled into MtkAudio.sys; build.py and the staging check share this list."""
    own = [p for p in [*here.glob('*.c'), *here.glob('*.cpp')] if not p.stem.endswith('Test')]
    # Both audio and CONN call the PMIC service in MtkSpm.
    return sorted(own) + [here.parent / 'MtkSpm' / name for name in ('PmicClient.c', 'PmicLeaseClient.c')]


def shared_headers(here):
    """Headers outside this directory that the driver may include."""
    windows = here.parent
    pmic = ('PmicLease.h', 'PmicPrm.h', 'PmicInterface.h', 'PmicClientLifetime.h', 'Result.h',
            'ConnPowerInterface.h', 'RtcEventsPrm.h')
    silicon = windows.parent / 'Silicon/MediaTek/MediaTekPkg/Include/Library'
    return [windows / 'MtkButtons/HeadsetRouteInterface.h',
            *[windows / 'MtkConn' / name for name in ('BtifDeviceInterface.h', 'ScoInterface.h', 'ScoStream.h')],
            windows / 'Tools/T70DriverTrace.h',
            windows / 'Tools/T70Delay.h',
            *[windows / 'MtkSpm' / name for name in pmic],
            *[silicon / name for name in ('MtkPmicBroker.h', 'MtkConnPower.h', 'MtkRtcEventWire.h')]]


def project_headers(here):
    return sorted(here.glob('*.h')) + shared_headers(here)


def verify_pe(data):
    need(len(data) >= 64 and data[:2] == b'MZ', 'missing DOS header')
    pe = struct.unpack_from('<I', data, 60)[0]
    need(pe >= 64 and pe + 24 <= len(data) and data[pe:pe+4] == b'PE\0\0', 'invalid PE header')
    machine, count = struct.unpack_from('<HH', data, pe + 4)
    size, flags = struct.unpack_from('<HH', data, pe + 20)
    op = pe + 24
    need(machine == 0xaa64 and count > 0 and flags & 2, 'not executable ARM64 PE')
    need(size >= 112 and op + size + count * 40 <= len(data), 'truncated PE headers')
    need(struct.unpack_from('<H', data, op)[0] == 0x20b, 'not PE32+')
    need(struct.unpack_from('<H', data, op + 68)[0] == 1, 'not native subsystem')
    directories = struct.unpack_from('<I', data, op + 108)[0]
    need(directories <= (size - 112) // 8, 'truncated PE directories')
    if directories > 4:
        need(data[op+144:op+152] == bytes(8), 'unexpected Authenticode certificate')
    for i in range(count):
        row = op + size + i * 40
        length, offset = struct.unpack_from('<II', data, row + 16)
        need(not length or (offset > 0 and offset + length <= len(data)), 'section outside image')


def inf_text(data):
    """The text of a source (UTF-8) or staged (UTF-16 with BOM) INF."""
    if data[:2] in (codecs.BOM_UTF16_LE, codecs.BOM_UTF16_BE):
        return data.decode('utf-16')
    return data.decode('utf-8-sig')


def unicode_inf(data):
    """A UTF-8 source INF as UTF-16LE with BOM, line for line."""
    return codecs.BOM_UTF16_LE + data.decode('utf-8-sig').encode('utf-16-le')


def inf_sections(data):
    # Deliberately bounded to this project's source INF, not a general INF parser.
    sections = {}
    current = None
    for raw in inf_text(data).splitlines():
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


def verify_inf(data, acf):
    """Checks the package INF; returns its KmdfLibraryVersion. acf: lists the ACF."""
    sections = inf_sections(data)
    def entry(section, key):
        pairs = [line.split('=', 1)[1].strip() for line in sections.get(section, [])
                 if '=' in line and line.split('=', 1)[0].strip() == key]
        need(len(pairs) == 1, 'missing/duplicate INF ' + section + '/' + key)
        return pairs[0]
    need(entry('version', 'catalogfile') == 'mtkaudio.cat', 'unexpected catalog name')
    need(not any(x.split('=', 1)[0].strip().startswith('catalogfile.') for x in sections['version']), 'decorated catalog unsupported')
    files = ['mtkaudio.sys'] + ([STOCK_ACF_NAME] if acf else [])
    need(len(sections.get('sourcedisksfiles', [])) == len(files) and
         all(entry('sourcedisksfiles', name) == '1' for name in files), 'unexpected source files')
    need(sections.get('drivercopy') == files, 'unexpected driver copy list')
    need(entry('install.nt', 'copyfiles') == 'drivercopy', 'copy section mismatch')
    need(entry('service', 'servicebinary') == '%13%\\mtkaudio.sys', 'service binary mismatch')
    need(sections.get('manufacturer') == ['%provider%=models,ntarm64.10.0...26100'], 'unexpected architecture/OS target')
    models = {name: rows for name, rows in sections.items() if name == 'models' or name.startswith('models.')}
    need(models == {'models.ntarm64.10.0...26100': [r'%description%=install,acpi\hana67ad']},
         'expected only the HANA67AD AFE hardware ID')
    return entry('wdf', 'kmdflibraryversion')


def enable_acf(data):
    """Uncomment exactly the two ';optional-acf ' lines, keeping everything else."""
    bom = data.startswith(codecs.BOM_UTF8)
    lines = data.decode('utf-8-sig').splitlines(keepends=True)
    section, hits = None, {}
    for index, raw in enumerate(lines):
        line = raw.split(';', 1)[0].strip()
        if line.startswith('[') and line.endswith(']'):
            section = line[1:-1].lower()
            continue
        body = raw.strip()
        if body.lower().startswith(OPTIONAL_PREFIX):
            need(section in ACF_LINES and section not in hits and
                 body[len(OPTIONAL_PREFIX):].strip().lower() == ACF_LINES[section], 'unexpected optional-acf line')
            hits[section] = index
    need(set(hits) == set(ACF_LINES), 'INF lacks the optional-acf lines')
    for index in hits.values():
        raw = lines[index]
        lines[index] = raw.strip()[len(OPTIONAL_PREFIX):].strip() + raw[len(raw.rstrip('\r\n')):]
    return (codecs.BOM_UTF8 if bom else b'') + ''.join(lines).encode('utf-8')


def output_allowed(repo, resolved):
    """Outside the repository, or at a path its .gitignore excludes (e.g. Build/)."""
    if resolved != repo and repo not in resolved.parents:
        return True
    if resolved == repo or not (repo / '.git').exists():
        return False
    result = subprocess.run(['git', '-C', str(repo), 'check-ignore', '-q', '--no-index',
                             str(resolved.relative_to(repo))], capture_output=True)
    return result.returncode == 0


def stage(report_path, inf_path, output, acf_path=None):
    root = Path(__file__).resolve().parent
    repo = next((p for p in root.parents if (p / '.git').exists()), root)
    output = output.absolute()
    resolved = output.resolve()
    need(output_allowed(repo, resolved), 'output must be outside the repository or in a git-ignored path')
    need(not output.exists() and not output.is_symlink(), 'output already exists')
    need(output.parent.is_dir(), 'output parent must already exist')
    report_bytes = report_path.read_bytes()
    report = json.loads(report_bytes)
    need(report.get('audit_completed') is True and report.get('driver_link_succeeded') is True, 'incomplete/failed build report')
    need(report.get('link', {}).get('exit') == 0, 'failed link')
    need(report.get('unresolved_project_symbols') == [], 'unresolved project symbols')
    components = report.get('components')
    need(isinstance(components, list) and components and
         all(x.get('exit') == 0 and x.get('warnings') == 0 for x in components), 'failed/missing components')
    current_sources = {p.name: sha(p.read_bytes()) for p in production_sources(root)}
    recorded_sources = {x.get('source'): x.get('source_sha256') for x in components}
    need(len(recorded_sources) == len(components) and recorded_sources == current_sources,
         'stale/incomplete production source hashes')
    current_headers = {p.name: sha(p.read_bytes()) for p in project_headers(root)}
    need(report.get('project_headers_sha256') == current_headers, 'stale/incomplete header hashes')
    kmdf = report.get('kmdf', {})
    need(kmdf.get('headers') == kmdf.get('libraries') and kmdf.get('libraries') in ('1.33',), 'KMDF build version not recorded')
    minimum = int(kmdf['libraries'].split('.')[1])
    need(kmdf.get('KMDF_MINIMUM_VERSION_REQUIRED') == minimum, 'KMDF minimum macro mismatch')
    need(report.get('kmdf_binary_minimum', {}).get('linked_minimum', {}).get('value') == minimum, 'KMDF linked minimum not verified')
    need(Path(report.get('driver_image', '')).name == 'MtkAudio.sys', 'unexpected reported driver name')
    # Use the sibling artifact so a copied report cannot select an unrelated path.
    driver = (report_path.parent / 'MtkAudio.sys').read_bytes()
    need(sha(driver) == report.get('driver_sha256'), 'driver hash mismatch')
    verify_pe(driver)
    source_inf = inf_path.read_bytes()
    need(verify_inf(source_inf, False) == kmdf['libraries'], 'INF KmdfLibraryVersion differs from the linked KMDF')
    files = {'MtkAudio.sys': driver}
    if acf_path is None:
        inf = source_inf
    else:
        acf = acf_path.read_bytes()
        need(sha(acf) == STOCK_ACF_SHA256, 'not the identified stock MT6789 aw882xx_acf.bin')
        inf = enable_acf(source_inf)
        need(verify_inf(inf, True) == kmdf['libraries'], 'staged INF KMDF version changed')
        files[STOCK_ACF_NAME] = acf
    files['MtkAudio.inf'] = unicode_inf(inf)
    need(inf_text(files['MtkAudio.inf']) == inf.decode('utf-8-sig'), 'staged INF text changed')
    manifest = {
        'status': 'unsigned_unvalidated_staging_only',
        'files': {name: sha(data) for name, data in sorted(files.items())},
        'build_report_sha256': sha(report_bytes),
        'source_inf': str(inf_path.resolve()), 'source_inf_sha256': sha(source_inf),
        'inf_encoding': 'UTF-16LE with BOM, from the UTF-8 source',
        'kmdf_library_version': kmdf['libraries'],
        'amplifier_profile': ('stock ' + STOCK_ACF_NAME + ' staged: register profile 0 applied at start'
                              if acf_path else 'no ' + STOCK_ACF_NAME + ': amplifiers held powered down, silent'),
        'stock_acf_device_path': STOCK_ACF_DEVICE_PATH,
        'catalog_expected_but_not_generated': 'MtkAudio.cat',
        'inf2cat_command_template': 'Inf2Cat /driver:"<package-directory-on-Windows>" /os:10_GE_ARM64',
        'limitations': ['No CAT/signature generated; no InfVerif or Inf2Cat run.',
                        'No installation, OS load, endpoint or playback validation.',
                        'Start requires the audio power/clock/pinmux state that the tablet UEFI '
                        'AudioPowerDxe leaves (verified read-only by the driver).'],
    }
    # All input validation precedes creation. Exclusive mkdir refuses collisions.
    output.mkdir()
    try:
        for name, data in files.items():
            (output / name).write_bytes(data)
        (output / 'manifest.json').write_text(json.dumps(manifest, indent=2) + '\n')
    except BaseException:
        shutil.rmtree(output)
        raise
    return manifest


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--report', type=Path, required=True)
    p.add_argument('--inf', type=Path, default=Path(__file__).with_name('MtkAudio.inf'))
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--stock-acf', type=Path,
                   help='optional extracted stock vendor aw882xx_acf.bin (' + STOCK_ACF_DEVICE_PATH +
                        ', SHA256 checked)')
    a = p.parse_args()
    try:
        result = stage(a.report, a.inf, a.output, a.stock_acf)
    except (OSError, ValueError, TypeError, AttributeError, KeyError, struct.error) as error:
        print(json.dumps({'result': 'fail', 'error': str(error)}))
        return 1
    print(json.dumps(result, indent=2))
    return 0


if __name__ == '__main__':
    sys.exit(main())
