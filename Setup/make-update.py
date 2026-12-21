#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Produce a separate WoaUpdate set from an existing T70Pro-Install release."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import runpy
import shutil
import tempfile

HERE = Path(__file__).resolve().parent
KIT = runpy.run_path(str(HERE / 'make-kit.py'))
INDEX = runpy.run_path(str(HERE / 'index-update.py'))


def digest(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def verify_files(root):
    listed = {}
    manifest = root / 'SHA256SUMS.txt'
    if manifest.is_symlink():
        raise ValueError('linked kit manifest')
    for line in manifest.read_text(encoding='utf-8-sig').splitlines():
        match = re.fullmatch(r'([0-9a-f]{64})  (.+)', line)
        if not match or match[2] in listed:
            raise ValueError('invalid or duplicate kit manifest entry')
        listed[match[2]] = match[1]
    actual = {}
    for path in root.rglob('*'):
        if path.is_symlink():
            raise ValueError(f'linked kit member {path.name}')
        # Running the host USB builder may leave a top-level Python cache.
        # It is never part of the update or used during this build.
        if (path.parent == root/'__pycache__' and path.suffix == '.pyc'
                and path.relative_to(root).as_posix() not in listed):
            continue
        if path.is_file() and path != manifest:
            actual[path.relative_to(root).as_posix()] = digest(path)
    if actual != listed:
        mismatch = sorted(k for k in actual.keys() | listed.keys() if listed.get(k) != actual.get(k))
        raise ValueError(f'kit hash or membership mismatch: {mismatch[:5]}')
    return actual


def package_inventory(payload):
    src = payload / 'Drivers'
    packages = {}
    for folder in src.iterdir():
        if not folder.is_dir():
            raise ValueError(f'unexpected package entry {folder.name}')
        infs = list(folder.glob('*.inf'))
        if len(infs) != 1:
            raise ValueError(f'expected one INF for {folder.name}')
        inf = infs[0]
        declared = {line.partition('=')[0].strip().casefold()
                    for line in KIT['inf_sections'](inf).get('sourcedisksfiles', [])}
        actual = {p.name.casefold() for p in folder.iterdir()
                  if p.suffix.lower() not in ('.inf', '.cat')}
        if not declared or declared != actual:
            raise ValueError(f'files differ from SourceDisksFiles in {inf.name}')
        packages[folder.name] = inf.name
    versions = {}
    for row in (payload / 'driver-versions.txt').read_text(encoding='utf-8-sig').splitlines():
        if not row or row.startswith(';'):
            continue
        name, version, kind = row.split('|')
        if name in versions or kind not in ('required', 'optional'):
            raise ValueError(f'invalid inventory entry {name}')
        versions[name] = version
    expected = {name + '\\' + inf: '.'.join(map(str, KIT['driver_version'](src/name/inf)))
                for name, inf in packages.items()}
    if versions != expected:
        raise ValueError('driver-versions.txt differs from the supplied INFs')
    return packages, versions


def build(kit, output):
    if output.exists() or output.is_symlink() or output.resolve().is_relative_to(kit.resolve()):
        raise ValueError('choose a new output folder outside the input kit')
    hashes = verify_files(kit)
    pair = json.loads((kit/'firmware-driver-pair.json').read_text(encoding='utf-8-sig'))
    features, installed = set(), {}
    boot, tables, ids = KIT['paired_firmware'](kit/'boot_b.img', features=features, installed_hashes=installed)
    if pair['boot_b_sha256'] != hashlib.sha256(boot).hexdigest() or pair['acpi_tables'] not in (tables, installed):
        raise ValueError('boot image or ACPI tables differ from the release report')
    setup_ids = ids
    runtime = kit/'windows-boot_b.img'
    runtime_sha = pair.get('windows_boot_b_sha256')
    if runtime.exists() != (runtime_sha is not None):
        raise ValueError('full-Windows boot image differs from the release report')
    if runtime_sha is not None:
        features, installed = set(), {}
        windows_boot, tables, ids = KIT['paired_firmware'](runtime, features=features, installed_hashes=installed)
        if (runtime_sha != hashlib.sha256(windows_boot).hexdigest()
                or pair.get('windows_acpi_tables') not in (tables, installed)
                or 'usb_urs' not in features):
            raise ValueError('full-Windows boot image or ACPI tables differ from the release report')
    power_contract = KIT['usb_power_firmware_pair'](setup_ids, ids)
    if pair.get('usb_power_acpi_contract', power_contract) != power_contract:
        raise ValueError('USB power ACPI contract differs from the release report')
    payload = kit/'payload'
    packages, versions = package_inventory(payload)
    report = KIT['paired_driver_report'](payload/'Drivers', packages, ids, features=features)
    if (report['driver_bindings'] != pair['driver_bindings'] or
            report['windows_usb_children'] != pair.get('windows_usb_children', {}) or
            report['windows_target_usb_drivers'] != pair.get('windows_target_usb_drivers', [])):
        raise ValueError('INF bindings differ from the release report')
    profile = report['windows_usb_profile']
    if pair.get('windows_usb_profile', profile) != profile:
        raise ValueError('USB boot profile differs from the release report')
    marker = payload / KIT['USB_PROFILE_FILE']
    expected = KIT['USB_PROFILE_MARKERS'].get(profile)
    if marker.is_file() != (expected is not None) or (expected is not None and marker.read_bytes() != expected):
        raise ValueError('USB boot profile marker differs from the release report')
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output.parent) as tmp:
        stage = Path(tmp)/'WoaUpdate'
        stage.mkdir()
        for src, dest in [('Drivers', 'Drivers'), ('certs', 'Certs')]:
            shutil.copytree(payload/src, stage/dest, symlinks=True)
            for p in (stage/dest).rglob('*'):
                if p.is_symlink():
                    raise ValueError('linked update payload')
                if p.is_file():
                    key = 'payload/' + src + '/' + p.relative_to(stage/dest).as_posix()
                    if digest(p) != hashes[key]:
                        raise ValueError(f'copy mismatch {key}')
        for name in ('Install.cmd', 'README.md', 'Remove-Old.ps1', 'Stage-Set.ps1',
                     'Enable-T70Debug.ps1', 'Enable-T70Watchdog.cmd', 'Collect-T70Debug.cmd', 'Collect-T70Debug.ps1',
                     'Disable-T70Debug.cmd', 'Disable-T70Debug.ps1'):
            shutil.copy2(HERE / 'WoaUpdate' / name, stage / name)
        data, count = INDEX['write_update_files'](stage)
        if count != len(packages):
            raise ValueError('package count changed while staging')
        if verify_files(kit) != hashes:
            raise ValueError('source release changed during packaging')
        stage.rename(output)
    image_hashes = {'boot_sha256': pair['boot_b_sha256']}
    if runtime_sha is not None:
        image_hashes['windows_boot_sha256'] = runtime_sha
    return dict(status='pass', packages=count, **image_hashes,
                acpi_tables=len(tables), acpi_features=sorted(features), versions=versions,
                update_index_sha256=hashlib.sha256(data).hexdigest(),
                scope='Offline package checks. No signature trust validation, installation or device I/O.',
                **report)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('kit', type=Path)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    print(json.dumps(build(args.kit, args.output), indent=2))
