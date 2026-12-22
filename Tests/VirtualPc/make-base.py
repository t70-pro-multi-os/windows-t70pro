#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Install Windows 11 ARM64 from the official ISO into the base image of the
virtual T70, unattended (macOS, QEMU with HVF, wimlib).

    python3 make-base.py --iso Win11_arm64.iso --out NEW_FOLDER

The stock QEMU "virt" machine only installs Windows here; no tablet driver
or table is involved. NEW_FOLDER gets

  base.qcow2  a 64 GiB card (QEMU's SD card wants a power of two): EFI, MSR,
              Windows and the FAT32 exchange volume T70X; guest/autounattend.xml
              and guest/base.cmd say what is set in it, base.log what happened
  winpe.img   the ISO's Setup Windows PE on a start disk; it runs \\t70\\pe.cmd
              of the exchange volume (run-t70.py adds a driver set offline with it)
"""
import argparse
import shutil
import subprocess
import sys
import time
from pathlib import Path

sys.dont_write_bytecode = True
HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import t70vm  # noqa: E402

SPLIT_MIB = 3800                        # FAT32 files end at 4 GiB


def crlf(path):
    return path.read_bytes().replace(b'\r\n', b'\n').replace(b'\n', b'\r\n')


def install_disk(iso_root, work):
    """The ISO's files on one FAT32 disk, with the answer file and base.cmd."""
    files = {p.relative_to(iso_root).as_posix(): p for p in iso_root.rglob('*') if p.is_file()}
    image = next(k for k in files if k.lower() == 'sources/install.wim')
    if files[image].stat().st_size >= 4 << 30:
        parts = work / 'swm'
        parts.mkdir()
        t70vm.run('wimlib-imagex', 'split', files.pop(image), parts / 'install.swm', SPLIT_MIB)
        files.update({f'sources/{p.name}': p for p in parts.iterdir()})
    answer = crlf(HERE / 'guest/autounattend.xml')
    files.update({'autounattend.xml': answer, 'sources/autounattend.xml': answer,
                  't70/base.cmd': crlf(HERE / 'guest/base.cmd'), 't70/agent.cmd': crlf(HERE / 'guest/agent.cmd')})
    need = sum(len(v) if isinstance(v, bytes) else v.stat().st_size for v in files.values())
    t70vm.write_fat32(work / 'install.img', (need * 21 // 20 + (256 << 20)) >> 20 << 20, 'T70SETUP', files, partition=1 << 20)
    shutil.rmtree(work / 'swm', ignore_errors=True)
    return work / 'install.img'


def winpe_disk(iso_root, work, out):
    """Start disk with the ISO's boot files and its Setup image (image 2 of
    boot.wim, which has DISM), whose shell is guest/pe-start.cmd."""
    wim = work / 'boot.wim'
    source = next(p for p in (iso_root / 'sources').iterdir() if p.name.lower() == 'boot.wim')
    t70vm.run('wimlib-imagex', 'export', source, '2', wim, '--boot')
    (work / 'winpeshl.ini').write_bytes(b'[LaunchApps]\r\n%SYSTEMROOT%\\System32\\cmd.exe, /c %SYSTEMROOT%\\System32\\t70pe.cmd\r\n')
    (work / 't70pe.cmd').write_bytes(crlf(HERE / 'guest/pe-start.cmd'))
    t70vm.run('wimlib-imagex', 'update', wim, '1', input=''.join(
        f'add "{work / name}" /Windows/System32/{name}\n' for name in ('winpeshl.ini', 't70pe.cmd')))
    files = {p.relative_to(iso_root).as_posix(): p for p in iso_root.rglob('*')
             if p.is_file() and p.relative_to(iso_root).parts[0].lower() in ('efi', 'boot', 'bootmgr.efi')}
    files['sources/boot.wim'] = wim
    need = sum(p.stat().st_size for p in files.values())
    t70vm.write_fat32(out, (need + (128 << 20)) >> 20 << 20, 'T70PE', files, partition=1 << 20)
    for name in ('boot.wim', 'winpeshl.ini', 't70pe.cmd'):
        (work / name).unlink()


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    ap.add_argument('--iso', required=True, type=Path)
    ap.add_argument('--out', required=True, type=Path)
    ap.add_argument('--minutes', type=int, default=90)
    ap.add_argument('--winpe-only', action='store_true', help='make only winpe.img, in an existing folder')
    a = ap.parse_args()
    out = a.out.resolve()
    work = out / 'work'
    if not a.winpe_only:
        out.mkdir(parents=True)
    work.mkdir()
    mount = work / 'iso'
    mount.mkdir()
    t70vm.run('hdiutil', 'attach', '-readonly', '-nobrowse', '-noverify', '-mountpoint', mount, a.iso)
    try:
        print('writing the Windows PE disk ...', flush=True)
        winpe_disk(mount, work, out / 'winpe.img')
        if not a.winpe_only:
            print('writing the install disk ...', flush=True)
            stick = install_disk(mount, work)
    finally:
        subprocess.run(['hdiutil', 'detach', str(mount)], capture_output=True)
        mount.rmdir()
    if a.winpe_only:
        work.rmdir()
        return
    disk = work / 'base.qcow2'
    t70vm.run('qemu-img', 'create', '-q', '-f', 'qcow2', disk, '64G')
    vm = t70vm.virt(work, [(disk, 'qcow2'), (stick, 'raw')])
    start, shot = time.monotonic(), 0
    try:
        while vm.wait(5) and time.monotonic() - start < a.minutes * 60:
            for at, name, data in vm.events:
                print(f'{at:7.0f} s {name} {data.get("reason", "")}', flush=True)
            vm.events.clear()
            if time.monotonic() - shot > 30:
                shot = time.monotonic()
                vm.shot(work / 'screen.png')
        finished = not vm.alive()
    finally:
        vm.stop()
    if not finished:
        sys.exit(f'Windows did not finish in {a.minutes} minutes; see {work}/screen.png')
    card = t70vm.Card(disk, work)
    card.read(work)
    text = (work / 'base.log').read_bytes().decode('cp949', 'replace') if (work / 'base.log').exists() else ''
    if 'done' not in text:
        sys.exit(f'base.cmd did not finish; see {work}')
    card.write({})
    shutil.move(disk, out / 'base.qcow2')
    (out / 'base.log').write_text(text)
    shutil.rmtree(work)
    print(f'{out}/base.qcow2 after {int(time.monotonic() - start) // 60} min; what was set: {out}/base.log')


if __name__ == '__main__':
    main()
