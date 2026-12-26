#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The Mali driver's Direct3D 9 and 12 parts under Microsoft's own runtimes,
without a tablet: DirectDraw, Direct3D 7, 9 and 12 programs of all three
architectures draw the pictures of T70GraphicsCheck on it.

A disposable Windows guest gets the render-only test adapter of
wddm-mali-g52 and the user-mode files of a driver set. The adapter has no
GPU: Mesa's softpipe makes the pixels, and a second pass has Panfrost make
the Mali-G57's commands, which a stand-in kernel accepts and never runs.
Direct3D 12 takes no stand-in: verify-d3d12-runtime.py of wddm-mali-g52 has
its commands."""
import argparse
import re
import sys
import tempfile
import time
from pathlib import Path

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
import t70vm

ARCHES = ('arm64', 'x64', 'x86')
# DirectDraw's steps, two more of Direct3D 7 in x86, Direct3D 9's and 12's.
STEPS = {'DirectDraw7': 4, 'Direct3D9': 25, 'Direct3D12': 13}
# Direct3D 12 goes last: after its window DirectDraw finds no window surface.
PASSES = (('pixels', ('DirectDraw7', 'Direct3D9')), ('commands', ('DirectDraw7', 'Direct3D9')), ('pixels', ('Direct3D12',)))
# The software screen has neither samples nor kernel allocations, so nothing
# of it reaches a window or another device. These need the tablet.
TABLET = {'4x multisample', 'DirectDraw copy to a window', 'Present to a window', '9Ex flips to a window',
          '9Ex surface opened by Direct3D 11', 'Direct3D 11 surface opened by 9Ex', '12 4x multisample',
          '12 Present to a window', '12 texture opened by Direct3D 11', 'Direct3D 11 texture opened by 12'}
FILES = {'maliumd_fwd.dll': r'System32\maliumd.dll', 'maliumd_arm64.dll': r'System32\maliumd_arm64.dll',
         'maliumd_x64.dll': r'System32\maliumd_x64.dll', 'maliumd_x86.dll': r'SysWOW64\maliumd_x86.dll'}
RUN = r"""@echo off
powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -File "%~dp0driver.ps1" >"%~dp0out\guest.txt" 2>&1
mkdir "%~dp0out\log"
copy C:\mali\log\*.txt "%~dp0out\log\" >nul 2>&1
shutdown.exe /s /f /t 0
"""
# Installed after the start: with the adapter there from the beginning Basic
# Display gives up the screen. The shell would move to the new adapter, fail
# to share surfaces there and end again and again, so it goes first.
SETUP = r"""$out = "$PSScriptRoot\out"
$end = (Get-Date).AddSeconds(60)
while (!(Get-Process explorer -ErrorAction SilentlyContinue) -and (Get-Date) -lt $end) { Start-Sleep -Milliseconds 500 }
Set-ItemProperty 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Winlogon' AutoRestartShell 0
Stop-Process -Force -ErrorAction SilentlyContinue -Name sihost, explorer, ShellHost, StartMenuExperienceHost, SearchHost, TextInputHost, Widgets
Set-Location "$PSScriptRoot\adapter"
Get-ChildItem *CA.cer | ForEach-Object { certutil -addstore -f Root $_.Name }
Get-ChildItem *Publisher.cer | ForEach-Object { certutil -addstore -f TrustedPublisher $_.Name }
.\register-vm.exe --direct
FILES
$class = 'HKLM:\SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}'
$key = Get-ChildItem $class -ErrorAction SilentlyContinue | Where-Object { $_.GetValue('MatchingDeviceId') -like 'ROOT\T70*LAB' }
Set-ItemProperty $key.PSPath UserModeDriverName ([string[]](,'maliumd.dll' * 4)) -Type MultiString
Set-ItemProperty $key.PSPath UserModeDriverNameWow ([string[]](,'maliumd_x86.dll' * 4)) -Type MultiString
pnputil /restart-device (Get-PnpDevice -Class Display | Where-Object { $_.InstanceId -like 'ROOT\*' }).InstanceId
New-Item -ItemType Directory C:\mali\log -Force | Out-Null
$run = New-ScheduledTaskAction -Execute conhost.exe -Argument "cmd.exe /c `"$PSScriptRoot\go.cmd`""
Register-ScheduledTask driver -Action $run -Principal (New-ScheduledTaskPrincipal -GroupId 'S-1-5-32-545') -Force | Out-Null
Start-ScheduledTask driver
$end = (Get-Date).AddSeconds(60)
while (!(Test-Path "$out\finished.txt") -and (Get-Date) -lt $end) { Start-Sleep -Milliseconds 500 }
"""


def plan():
    copies = '\n'.join(f"if (Test-Path C:\\Windows\\{to}) {{ Move-Item C:\\Windows\\{to} C:\\Windows\\{to}.old -Force }}\n"
                       f'Copy-Item "$PSScriptRoot\\driver\\{name}" C:\\Windows\\{to}' for name, to in FILES.items())
    go = ['@echo off', 'cd /d "%~dp0out"']
    for kind, apis in PASSES:
        go += ['set GALLIUM_DRIVER=softpipe', 'set MALIKM_FAKE='] if kind == 'pixels' else \
              ['set GALLIUM_DRIVER=panfrost', 'set MALIKM_FAKE=1', 'set MALIKM_FAKE_GPU=g57']
        for arch in ARCHES:
            exe = 'virtual-gpu' + ('' if arch == 'arm64' else '-' + arch) + '.exe'
            for api in apis:
                job = f'{arch}-{api}-{kind}'
                go += [rf'..\checks\{exe} {api} {job}.txt >{job}-console.txt 2>&1', f'echo {job} %ERRORLEVEL% >>status.txt']
    go += ['echo done >finished.txt', '']
    return {'t70/run.cmd': RUN, 't70/driver.ps1': SETUP.replace('FILES', copies), 't70/go.cmd': '\n'.join(go)}


def check(folder):
    guest = (folder / 'guest.txt').read_bytes().decode('cp949', 'replace')
    assert (folder / 'finished.txt').is_file(), 'the tests did not end\n' + guest[-1500:]
    ended = dict(line.split() for line in (folder / 'status.txt').read_text().splitlines())
    for arch in ARCHES:
        for kind, apis in PASSES:
            drew = set()
            for api in apis:
                job = f'{arch}-{api}-{kind}'
                text = (folder / (job + '.txt')).read_text(errors='replace')
                # 1: no Mali was found, which is right. Anything else is a crash.
                assert ended.get(job) == '1' and re.search(r'driver maliumd(_x86)?\.dll', text), (job, ended.get(job), text)
                steps = re.findall('^draw (.+?): (.+)$', text, re.M)
                # A step that fails in two ways has two lines.
                assert len({how for how, _ in steps}) == STEPS[api] + 2 * (api == 'DirectDraw7' and arch == 'x86'), text
                assert 'after drawing=0x00000000' in text or api == 'DirectDraw7', text
                assert not re.search('^kernel: ', text.split('9Ex')[0], re.M), text
                for how, result in steps:
                    if how not in TABLET:
                        assert result == 'ok' if kind == 'pixels' else 'FAILED' not in result, (job, how, result)
                        drew.add((api, how))
                if kind == 'commands':
                    console = (folder / (job + '-console.txt')).read_text(errors='replace')
                    assert console.count('malikm-fake: submit ') >= 4, console
            print(arch, *apis, len(drew), 'steps drew the expected pixels' if kind == 'pixels' else 'steps made commands for the Mali-G57')
    failed = [f.name for f in (folder / 'log').glob('virtual-gpu*assert*')]
    assert not failed, failed


def verify(work, args):
    image = work / 'driver.qcow2'
    t70vm.overlay(args.base, image)
    card = t70vm.Card(image, work)
    files = {name: text.replace('\n', '\r\n').encode('ascii') for name, text in plan().items()}
    files['t70/out/started.txt'] = b'-'
    files['t70/adapter/d12-virtual-test-only.tag'] = b'QEMU generic Windows overlay only'
    files['t70/adapter/register-vm.exe'] = args.register
    for f in args.adapter.rglob('*'):
        if f.suffix.lower() in ('.inf', '.cat', '.sys', '.dll', '.cer'):
            files['t70/adapter/' + f.name] = f
    files.update({'t70/driver/' + name: args.driver / name for name in FILES})
    files.update({'t70/checks/' + f.name: f for f in args.checks.glob('virtual-gpu*.exe')})
    card.write(files)
    vm = t70vm.virt(work, [(image, 'qcow2')])
    try:
        start = time.monotonic()
        while vm.wait(3) and not any(name == 'SHUTDOWN' for _, name, _ in vm.events):
            if time.monotonic() - start > 180:
                raise RuntimeError('the guest did not end')
    finally:
        vm.stop()
    card.read(work)
    check(work)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--base', required=True, type=Path, help='base.qcow2 made by make-base.py')
    parser.add_argument('--checks', required=True, type=Path, help='output of build-checks.py --virtual-gpu')
    parser.add_argument('--driver', required=True, type=Path, help="a driver set's Drivers/maliwddm")
    parser.add_argument('--adapter', required=True, type=Path, help='the signed test adapter with its two certificates')
    parser.add_argument('--register', required=True, type=Path, help='register-vm-arm64.exe of the same build')
    with tempfile.TemporaryDirectory(prefix='t70-driver-') as tmp:
        verify(Path(tmp), parser.parse_args())
