#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Negative control for Check-T70.cmd. The generic ARM64 Windows desktop
can return correct pixels through the Microsoft software adapter even when
the runtime reports HAL and BLT support. It must not be reported as Mali.
Only the disposable guest's own keyboard is used."""
import argparse
import re
import runpy
import sys
import tempfile
import time
from pathlib import Path

sys.dont_write_bytecode = True
HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import t70vm

RUN = runpy.run_path(str(HERE / 'run-t70.py'))
CHECKS = ('T70GraphicsCheck', 'T70GraphicsCheck-x64', 'T70GraphicsCheck-x86')
START = r"""@echo off
powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -File "%~dp0test-collect-display.ps1" >"%~dp0out\test.txt" 2>&1
set "rc=%ERRORLEVEL%"
echo %~d0>"%~dp0out\where.txt"
echo verify=%rc% >>"%~dp0out\where.txt"
"""
CHECK = r"""@echo off
cd /d "%~dp0out"
call Check-T70.cmd
echo checks=%ERRORLEVEL% >status.txt
ren T70GraphicsCheck.txt desktop.txt
rundll32.exe user32.dll,LockWorkStation
ping.exe -n 9 127.0.0.1 >nul
T70GraphicsCheck.exe
ren T70GraphicsCheck.txt locked.txt
ren desktop.txt T70GraphicsCheck.txt
shutdown.exe /s /t 1
"""


def desktop(vm, card, work):
    # At startup the base's agent runs in session 0. Use it for the parser
    # tests only. The display probes belong on the guest's logged-in desktop.
    marker = work / 'where.txt'
    start = time.monotonic()
    while vm.wait(10):
        card.read(work, vm, only={'where.txt'})
        if marker.is_file() and 'verify=' in marker.read_text():
            break
        if time.monotonic() - start > 150:
            raise RuntimeError('guest service did not start')
    drive, status = marker.read_text().strip().splitlines()
    assert re.fullmatch('[D-N]:', drive, re.I) and status == 'verify=0', (drive, status)
    vm.wait(14)
    vm.keys('meta_l-r')
    vm.wait(1.5)
    for char in drive.lower() + r'\t70\go.cmd':
        vm.keys({':': 'shift-semicolon', '\\': 'backslash', '.': 'dot'}.get(char, char))
        vm.wait(.14)
    vm.wait(.5)
    vm.keys('ret')
    start = time.monotonic()
    while vm.wait(5):
        if any(k == 'SHUTDOWN' for _, k, _ in vm.events):
            return
        if time.monotonic() - start > 240:
            raise RuntimeError('desktop test timed out')


def verify(work, base, tools):
    assert base.is_file()
    with base.open('rb') as f:
        assert f.read(4) == b'QFI\xfb'
    image = work / 'desktop.qcow2'
    t70vm.overlay(base, image)
    card = t70vm.Card(image, work)
    files = {f't70/{name}': text.replace('\n', '\r\n').encode('ascii')
             for name, text in (('run.cmd', START), ('go.cmd', CHECK))}
    for name in ('Collect-T70Display.ps1', 'test-collect-display.ps1'):
        files['t70/' + name] = RUN['crlf'](HERE.parents[1] / 'Tools' / name)
    for name in ('Check-T70.cmd', 'T70TpmCheck.exe', *(stem + '.exe' for stem in CHECKS)):
        files['t70/out/' + name] = tools / name
    card.write(files)
    vm = t70vm.virt(work, [(image, 'qcow2')])
    try:
        desktop(vm, card, work)
    finally:
        vm.stop()
    card.read(work, only={'status.txt', 't70checks.txt', 't70tpmcheck.txt', 'locked.txt',
                          *(stem.lower() + '.txt' for stem in CHECKS)})
    assert (work / 'status.txt').read_text().strip() == 'checks=1'
    report = (work / 'T70Checks.txt').read_text(errors='replace')
    assert 'FwGpuSegment=unavailable' in report and 'IsReadOnly' in report and 'TPM readiness unavailable' in report
    assert report.count('exit=15') == 3 and 'SDBootAndReadOnlyUFS=False' in report, report
    tpm = (work / 'T70TpmCheck.txt').read_text()
    assert 'T70CheckMask=' in tpm and 'T70CheckMask=0' not in tpm, tpm
    for stem in CHECKS:
        text = (work / (stem + '.txt')).read_text()
        assert text.count('serviceSession=0 remoteSession=0') == 4, text
        assert text.count('desktopLocked=0') == 4, text
        assert 'hardwareBlt=1' in text and 'CreateDeviceHAL=0x00000000' in text, text
        assert text.count('pixels=1024 mismatches=0') == 3 and 'vendor=0x1414' in text, text
        # The drawing steps are right when Microsoft's renderer draws them.
        steps = re.findall('^draw (.+): (.+)$', text, re.M)
        assert len(steps) == (44 if stem.endswith('x86') else 42), text
        assert {result for _, result in steps} == {'ok', 'not offered by this adapter'}, text
        assert [how for how, result in steps if result != 'ok'] == ['YUY2 to RGB'], text
        assert text.count('MaliPathAndPixels=unconfirmed') == 4 and 'UnconfirmedMask=15' in text, text
        print(stem, 'four correct software renderings, no false Mali detection')
    text = (work / 'locked.txt').read_text()
    assert text.count('desktopLocked=1') == 4 and 'UnconfirmedMask=15' in text, text
    assert 'CreateDeviceHAL=0x8876086c' in text and 'draw ' not in text.split('[Direct3D12]')[0], text
    print('T70GraphicsCheck a locked desktop is reported')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--base', required=True, type=Path, help='base.qcow2 made by make-base.py')
    parser.add_argument('--checks', required=True, type=Path, help='output of build-checks.py --emulated')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='t70-fallback-') as tmp:
        verify(Path(tmp), args.base, args.checks)
