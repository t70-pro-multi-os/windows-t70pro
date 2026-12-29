#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check the front ISP, D3D11 upload and JPEG colour in disposable ARM64 Windows.

No webcam, media file, driver installation or network is involved. WARP and
the packaged Direct3D driver (softpipe) run in separate guest processes.
"""
import argparse
import ast
import configparser
import hashlib
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import time
import zipfile

HERE = Path(__file__).resolve().parent
CAMERA = HERE.parent
RUN = r"""@echo off
cd /d %~dp0
mkdir out
set GALLIUM_DRIVER=softpipe
set D3D10UMD_UMDDDI=101
set D3D10UMD_UMDVIDEO=3
for %%a in (warp driver) do (
    pushd %%a
    powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -File photo.ps1 %%a >..\out\%%a.txt 2>&1
    if not errorlevel 1 echo DONE>>..\out\%%a.txt
    popd
)
shutdown.exe /s /t 1
"""


def build(args):
    config = configparser.ConfigParser(interpolation=None)
    config.read(args.toolchain / 'arm64.ini')
    clang = ast.literal_eval(config['binaries']['cpp'])
    flags = [*clang, '/nologo', '/O2', '/W3', '/MT']
    args.out.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.out) as tmp:
        subprocess.run([*flags, '/TC', '/std:c11', '/c', str(CAMERA / 'CameraIsp.c'),
                        '/Fo:isp.obj'], cwd=tmp, check=True)
        subprocess.run([*flags, '/EHsc', '/std:c++17', '/LD', '/I' + str(CAMERA),
                        str(HERE / 'CameraPhoto.cpp'), 'isp.obj', '/Fe:CameraPhoto.dll',
                        '/link', '/libpath:' + str(args.toolchain / 'lib/arm64')], cwd=tmp, check=True)
        (Path(tmp) / 'CameraPhoto.dll').replace(args.out / 'CameraPhoto.dll')


def payload(args):
    def dos(text):
        return text.replace('\n', '\r\n').encode('ascii')

    files = {'t70/run.cmd': dos(RUN)}
    for job in ('warp', 'driver'):
        files['t70/' + job + '/photo.ps1'] = dos((HERE / 'photo.ps1').read_text())
        files['t70/' + job + '/CameraPhoto.dll'] = args.probe.read_bytes()
    with zipfile.ZipFile(args.kit) as archive:
        names = archive.namelist()
        if len(names) != len(set(names)):
            raise ValueError('Duplicate archive members')
        index = {}
        for line in archive.read('Files.sha256').decode().splitlines():
            digest, name = line.split(None, 1)
            if name in index:
                raise ValueError('Duplicate index entry ' + name)
            index[name] = digest
        for suffix in ('fwd', 'arm64'):
            name = 'Drivers/maliwddm/maliumd_' + suffix + '.dll'
            blob = archive.read(name)
            if hashlib.sha256(blob).hexdigest() != index.get(name):
                raise ValueError('Index mismatch for ' + name)
            files['t70/driver/' + ('maliumd.dll' if suffix == 'fwd' else Path(name).name)] = blob
    return files


def check(work):
    rows = {}
    for job in ('warp', 'driver'):
        lines = (work / (job + '.txt')).read_text(errors='replace').splitlines()
        if not lines or lines[-1].strip() != 'DONE':
            raise RuntimeError(job + ' did not finish\n' + '\n'.join(lines[-12:]))
        for mode in ('raw', 'corrected', 'boxed'):
            pattern = rf'PHOTO {mode} Y=(\d+) UV=(\d+) spread=(\d+) edge=(\d+) green=(\d+) step=(-?\d+)'
            matches = [m for line in lines if (m := re.fullmatch(pattern, line.strip()))]
            if len(matches) != 1:
                raise RuntimeError(f'{job} missing or duplicate {mode} result')
            print(job, matches[0].group())
            rows[job, mode] = tuple(map(int, matches[0].groups()))
    for (job, mode), (y, uv, spread, edge, green, step) in rows.items():
        if y or uv or green:
            raise RuntimeError(f'{job} {mode} changed {y} Y and {uv} UV bytes, {green}/840 green samples')
        if step < 32:
            raise RuntimeError(f'{job} {mode} lost the neutral edge')
        if mode == 'raw':
            if spread < 8:
                raise RuntimeError('Missing uncorrected stripe control')
        elif spread > 2 or edge > 6 or rows[job, mode] != rows['warp', 'corrected']:
            raise RuntimeError(f'{job} {mode} failed shade or edge comparison')
    print('PASS synthetic front RAW10 to 1216x684 NV12 to JPEG')


def run(args):
    sys.dont_write_bytecode = True
    sys.path.insert(0, str(CAMERA.parent / 'Tests' / 'VirtualPc'))
    import t70vm
    original = args.base.stat()
    with tempfile.TemporaryDirectory(prefix='t70-photo-') as tmp:
        work = Path(tmp)
        image = work / 'guest.qcow2'
        t70vm.overlay(args.base, image)
        card = t70vm.Card(image, work)
        card.write(payload(args))
        vm = t70vm.virt(work, [(image, 'qcow2')])
        try:
            start = time.monotonic()
            while vm.wait(5):
                if time.monotonic() - start > 600:
                    raise TimeoutError('Photo test guest did not exit')
        finally:
            vm.stop()
        now = args.base.stat()
        if (original.st_size, original.st_mtime_ns) != (now.st_size, now.st_mtime_ns):
            raise RuntimeError('Windows base image changed')
        card.read(work, only={'driver.txt', 'warp.txt'})
        check(work)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest='mode', required=True)
    for name, options in [('build', ('toolchain', 'out')), ('run', ('base', 'probe', 'kit'))]:
        command = commands.add_parser(name)
        for option in options:
            command.add_argument('--' + option, type=lambda p: Path(p).resolve(), required=True)
    arguments = parser.parse_args()
    (build if arguments.mode == 'build' else run)(arguments)
