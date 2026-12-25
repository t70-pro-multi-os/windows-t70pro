#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Run the installer of a set, its check and the trace scripts in PowerShell on fixtures.

Stage-Set.ps1 runs whole, from its parameters to its exit code. HKLM is an object;
the driver store, the devices, the certificate store, certutil, reg, logman and
DiInstallDriverW are stand-ins, so no driver, registry or certificate of the host is
touched. PowerShell 7 runs on the build host: put pwsh on PATH or give its path. What
Windows PowerShell 5.1 cannot run is the subject of test-powershell51.py. None of this
is a run on Windows.
"""
from pathlib import Path
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
from tempfile import TemporaryDirectory
import unittest

HERE = Path(__file__).resolve().parent
SET = HERE / 'WoaUpdate'
PWSH = sys.argv.pop() if len(sys.argv) > 1 and Path(sys.argv[-1]).is_file() else shutil.which('pwsh')
LOGGER = 'SYSTEM\\CurrentControlSet\\Control\\WMI\\GlobalLogger'
CRASH = 'SYSTEM\\CurrentControlSet\\Control\\CrashControl'
CONN = 'SYSTEM\\CurrentControlSet\\Enum\\ACPI\\HANA6796\\0\\Device Parameters'
# HKLM as an object: World.json has its keys and what the stand-ins answer; the run
# leaves the keys, the calls in their order and what Windows was given in it.
RUNNER = r'''
param($World, $Script)
class Key {
    [string]$Path; [hashtable]$Keys; [bool]$Writable
    [hashtable] Values() { return $this.Keys[$this.Path] }
    [object] GetValue([string]$Name) { return $this.GetValue($Name, $null) }
    [object] GetValue([string]$Name, [object]$Default) {
        if ($this.Values().ContainsKey($Name)) { return $this.Values()[$Name] }
        return $Default }
    [object] GetValue([string]$Name, [object]$Default, [Microsoft.Win32.RegistryValueOptions]$Options) {
        return $this.GetValue($Name, $Default) }
    [string[]] GetValueNames() { return [string[]]@($this.Values().Keys) }
    [string[]] GetSubKeyNames() {
        $prefix = $this.Path + '\'
        return [string[]]@($this.Keys.Keys | Where-Object { $_.StartsWith($prefix) -and $_.Substring($prefix.Length) -notmatch '\\' } |
            ForEach-Object { $_.Substring($prefix.Length) }) }
    [Microsoft.Win32.RegistryValueKind] GetValueKind([string]$Name) {
        $value = $this.Values()[$Name]
        if ($value -is [int]) { return 'DWord' } elseif ($value -is [byte[]]) { return 'Binary' }
        return 'String' }
    [void] SetValue([string]$Name, [object]$Value, [Microsoft.Win32.RegistryValueKind]$Kind) {
        if (-not $this.Writable) { throw "write to read-only $($this.Path)" }
        if ($Kind -eq 'DWord') { $Value = [int]$Value } elseif ($Kind -eq 'Binary') { $Value = [byte[]]$Value }
        elseif ($Kind -ne 'String') { throw "kind $Kind" }
        $this.Values()[$Name] = $Value
        $global:Calls += "set $($this.Path)\$Name" }
    [void] DeleteValue([string]$Name, [bool]$Strict) {
        if (-not $this.Writable) { throw "write to read-only $($this.Path)" }
        $this.Values().Remove($Name) }
    [void] DeleteSubKey([string]$Name, [bool]$Strict) { $this.Keys.Remove($this.Path + '\' + $Name) }
    [void] Flush() { }
    [void] Close() { }
}
class Hklm {
    [hashtable]$Keys = @{}
    [Key] OpenSubKey([string]$Path) { return $this.OpenSubKey($Path, $false) }
    [Key] OpenSubKey([string]$Path, [bool]$Writable) {
        if (-not $this.Keys.ContainsKey($Path)) { return $null }
        return [Key]@{ Path = $Path; Keys = $this.Keys; Writable = $Writable } }
    [Key] CreateSubKey([string]$Path) {
        if (-not $this.Keys.ContainsKey($Path)) { $this.Keys[$Path] = @{} }
        return $this.OpenSubKey($Path, $true) }
}
$state = Get-Content -LiteralPath $World -Raw | ConvertFrom-Json -AsHashtable
$Registry = [Hklm]::new()
foreach ($path in $state.registry.Keys) {
    if ($null -eq $state.registry[$path]) { continue }
    $values = @{}
    foreach ($name in $state.registry[$path].Keys) {
        $value = $state.registry[$path][$name]
        $values[$name] = if ($value -is [array]) { , [byte[]]$value } elseif ($value -is [long]) { [int]$value } else { $value }
    }
    $Registry.Keys[$path] = $values
}
$global:Calls = @()
$global:Answers = $state
function Get-ItemProperty { [PSCustomObject]@{ CurrentBuildNumber = '26100' } }
function Get-WindowsDriver([switch]$Online) {
    $global:Calls += 'list the driver store'
    Get-ChildItem -LiteralPath (Join-Path $env:SystemRoot 'store') -Recurse -Filter '*.inf' -ErrorAction SilentlyContinue | ForEach-Object {
        [PSCustomObject]@{ Driver = $_.Directory.Parent.Name + '.inf'; OriginalFileName = $_.FullName } }
}
function Get-PnpDevice {
    [CmdletBinding()] param([switch]$PresentOnly)
    if (-not $PresentOnly) { throw 'devices that are gone must not count' }
    foreach ($d in $global:Answers.devices) {
        [PSCustomObject]@{ InstanceId = $d.id; HardwareID = $d.hardware; CompatibleID = $d.compatible
            ConfigManagerErrorCode = [int]$d.problem } }
}
function Get-PnpDeviceProperty {
    [CmdletBinding()] param([string]$InstanceId, [string[]]$KeyName)
    $d = $global:Answers.devices | Where-Object { $_.id -eq $InstanceId }
    foreach ($k in $KeyName) { [PSCustomObject]@{ KeyName = $k; Data = $d[$k.Replace('DEVPKEY_Device_', '')] } }
}
function cmd.exe { $global:Calls += "cmd $args" }
$options = $state.options
& $Script @options
$code = $LASTEXITCODE
$left = @{ calls = $global:Calls; staged = $global:Staged; registry = @{} }
foreach ($path in $Registry.Keys.Keys) {
    $left.registry[$path] = @{}
    foreach ($name in $Registry.Keys[$path].Keys) {
        $value = $Registry.Keys[$path][$name]
        $left.registry[$path][$name] = if ($value -is [byte[]]) { , @($value | ForEach-Object { [int]$_ }) } else { $value }
    }
}
$left | ConvertTo-Json -Depth 5 | Set-Content -LiteralPath $World
exit $code
'''
# What stands in for newdev.dll, advapi32.dll and the certificate store, put before
# the main part of Stage-Set.ps1. The graphics rules have test-stage-set.py.
STAND_INS = r'''
class T70DriverSet {
    static [int] Stage([string]$Path, [ref]$Reboot) {
        $global:Calls += 'stage'
        $global:Staged = @{}
        Get-ChildItem -LiteralPath $Path -File | ForEach-Object { $global:Staged[$_.Name] = (Get-FileHash -LiteralPath $_.FullName -Algorithm SHA256).Hash.ToLower() }
        $Reboot.Value = 1
        return [int]$global:Answers.stage
    }
    static [int] Flush([object]$Key) {
        $global:Calls += "flush $($Key.Path)"
        return [int]$global:Answers.flush[$Key.Path]
    }
}
function Load-SetApi { }
function Select-Graphics($Packages, $Infs, $Flat) { $Infs }
function Test-StoreCertificate([string]$Store, [string]$Path) { $global:Answers.certificates -contains "$Store,$(Split-Path -Leaf $Path)" }
'''
INF = '''[Version]
Signature="$WINDOWS NT$"
Class={cls}
CatalogFile={name}.cat ; signed
DriverVer = {version}
[Manufacturer]
%Provider%=Models,NTarm64.10.0...26100
[Models.NTarm64.10.0...26100]
{models}
'''


def powershell(script):
    """A script of the set with HKLM and the administrator test replaced by the stand-ins."""
    text = (SET / script).read_text(encoding='utf-8-sig').replace('\r\n', '\n')
    text = text.replace('[Microsoft.Win32.Registry]::LocalMachine', '$Registry')
    if script == 'Stage-Set.ps1':
        main = 'try {\n    if (@($VerifyOnly,'
        assert text.count(main) == 1
        text = text.replace(main, STAND_INS + main)
    return text


@unittest.skipUnless(PWSH, 'needs PowerShell 7 (pwsh)')
class InstallTests(unittest.TestCase):
    def setUp(self):
        tmp = TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.base = Path(tmp.name)
        self.set = self.base / 'WoaUpdate'
        self.root = self.base / 'Windows'
        self.calls = self.base / 'native.txt'
        for folder in (self.set / 'Certs', self.root / 'System32', self.root / 'Temp', self.root / 'INF', self.base / 'ProgramData'):
            folder.mkdir(parents=True)
        for tool in ('certutil.exe', 'reg.exe'):
            stub = self.root / 'System32' / tool
            stub.write_text(f'#!/bin/sh\necho "{tool} $*" >> "$T70_NATIVE"\n')
            stub.chmod(0o755)
        for name in ('Stage-Set.ps1', 'Disable-T70Debug.ps1', 'Enable-T70Debug.ps1'):
            (self.set / name).write_text(powershell(name))
        # Stub the privilege boundary only. test-admin.py exercises the broker.
        (self.set / 'Start-T70Admin.ps1').write_text(
            "if (-not $global:Answers.admin) { return 740 }\n")
        (self.base / 'runner.ps1').write_text(RUNNER)
        (self.set / 'Set.txt').write_text('Set: t70-test\n')
        for name in ('Remove-Old.ps1', 'Remove.txt', 'Certs/T70Pro-Setup-Test-CA.cer', 'Certs/T70Pro-Setup-Test-Publisher.cer'):
            (self.set / name).write_text(name)
        self.package('MtkUsb', '12/22/2026,0.3.14.20', 'ACPI\\HANA67AC', size=2_500_000)
        self.package('MtkConn', '12/22/2026,0.1.16.28', 'ACPI\\HANA6796')
        self.package('MtkFm', '12/22/2026,0.1.0.4', 'MTK\\MT6789_FM')
        self.package('MtkThermal', '12/22/2026,0.1.6.6', 'ACPI\\HANA6794', 'ACPI\\HANA679C')
        self.package('MtkUfsPower', '12/22/2026,0.2.6.5', 'ACPI\\HANA678B', cls='Extension')
        self.package('MtkWlan', '12/22/2026,0.2.0.2', 'ACPI\\HANA67B0')
        self.index()

    def package(self, name, version, *ids, cls='System', size=4096, root=None):
        folder = (root or self.set / 'Drivers') / name
        folder.mkdir(parents=True)
        models = '\n'.join(f'%Description%=Install,{hid} ; device' for hid in ids)
        (folder / f'{name}.inf').write_text(INF.format(cls=cls, name=name, version=version, models=models).replace('\n', '\r\n'))
        if not root:
            (folder / f'{name}.sys').write_bytes(hashlib.sha256(name.encode()).digest() * (size // 32))
            (folder / f'{name}.cat').write_bytes(b'catalog of ' + name.encode())

    def index(self):
        files = [p for p in sorted(self.set.rglob('*')) if p.is_file() and p.suffix != '.ps1' or p.name == 'Remove-Old.ps1']
        self.digests = {p.relative_to(self.set).as_posix(): hashlib.sha256(p.read_bytes()).hexdigest() for p in files}
        (self.set / 'Files.sha256').write_text(''.join(f'{digest}  {name}\n' for name, digest in self.digests.items()))

    def run_script(self, script, *options, registry=None, **answers):
        registry = {'DRIVERS': {}, 'SYSTEM': {}, 'SOFTWARE': {}, CRASH: {'MinidumpsCount': 5, 'CrashDumpEnabled': 3},
                    **(registry or {})}
        world = self.base / 'World.json'
        # A name alone is a switch; a value belongs to the name before it.
        named = {}
        for item in options:
            if item.startswith('-'):
                name = item[1:]
                named[name] = True
            else:
                named[name] = item
        world.write_text(json.dumps({'admin': True, 'stage': 0, 'flush': {}, 'certificates': [], 'devices': [],
                                     'registry': registry, 'options': named, **answers}))
        self.calls.write_text('')
        result = subprocess.run(
            [PWSH, '-NoProfile', '-File', self.base / 'runner.ps1', world, self.set / script],
            capture_output=True, text=True,
            env=dict(os.environ, DOTNET_SYSTEM_GLOBALIZATION_INVARIANT='1', NO_COLOR='1', SystemRoot=str(self.root),
                     ProgramData=str(self.base / 'ProgramData'), T70_NATIVE=str(self.calls)))
        self.assertEqual(result.stderr, '', result.stdout)
        left = json.loads(world.read_text())
        logs = sorted((self.set / 'Logs').glob('*.log')) if (self.set / 'Logs').is_dir() else []
        return dict(left, rc=result.returncode, out=result.stdout, native=self.calls.read_text().splitlines(),
                    log=logs[-1].read_text(encoding='utf-8-sig').splitlines() if logs else [])

    def install(self, *options, **world):
        return self.run_script('Stage-Set.ps1', *options, **world)

    def test_install_keeps_the_staged_set_through_a_crash(self):
        # The tablet of 12-22: watchdog trace left on, five minidumps, one certificate missing.
        run = self.install(registry={LOGGER: {'Start': 1, 'FileName': 'C:\\Windows\\System32\\LogFiles\\WMI\\T70Pro-Watchdog.etl',
                                              'FlushTimer': 1, 'BufferSize': 128}},
                           certificates=['Root,T70Pro-Setup-Test-CA.cer'])
        self.assertEqual(run['rc'], 0, run['out'])
        # Windows got each driver file once, with the bytes of the index.
        self.assertEqual(run['staged'], {Path(name).name: digest for name, digest in self.digests.items() if name.startswith('Drivers/')})
        self.assertEqual(list((self.root / 'Temp').iterdir()), [])
        # After Windows took the set, the hives of both driver database nodes and of the certificates are written.
        calls = run['calls']
        self.assertEqual(calls.count('list the driver store'), 1)
        self.assertEqual(calls[calls.index('stage'):], ['stage', 'flush DRIVERS', 'flush SYSTEM', 'flush SOFTWARE'])
        log = run['log']
        saved = log.index('레지스트리 저장 · DRIVERS · SYSTEM · SOFTWARE')
        restart = next(i for i, line in enumerate(log) if line.startswith('Restart Windows now'))
        self.assertLess(next(i for i, line in enumerate(log) if 'DiInstallDriverW' in line), saved)
        self.assertLess(saved, restart)
        self.assertIn('지금 윈도우를 다시 시작해야', log[restart - 1])
        self.assertIn('Install.cmd /check', log[restart + 1])
        # The leftover watchdog trace is ended and the running session stopped; the installer says so.
        self.assertEqual(run['registry'][LOGGER]['Start'], 0)
        self.assertIn('cmd /d /c logman stop "NT Kernel Logger" -ets >nul 2>&1', calls)
        self.assertTrue(any('워치독 부팅 추적을 껐습니다' in line and 'Enable-T70Watchdog.cmd' in line for line in log))
        # Fifty minidumps, the kind of dump as it was, and the way back.
        self.assertEqual(run['registry'][CRASH], {'MinidumpsCount': 50, 'CrashDumpEnabled': 3})
        self.assertTrue(any(f'reg add "HKLM\\{CRASH}" /v MinidumpsCount /t REG_DWORD /d 5 /f' in line for line in log))
        # certutil runs for the certificate the store lacks only.
        self.assertEqual([c for c in run['native'] if c.startswith('certutil')],
                         [f'certutil.exe -addstore -f TrustedPublisher {self.set}/Certs/T70Pro-Setup-Test-Publisher.cer'])
        # The time of each stage is in the log; the last line names the set and the result.
        self.assertRegex(log[-2], r'^걸린 시간\(초\) · 파일 대조와 복사 \d+\.\d · 버전 비교 \d+\.\d · 인증서 \d+\.\d · 설치 예약 \d+\.\d · 레지스트리 저장 \d+\.\d$')
        self.assertEqual(log[-1], '결과 · 세트 t70-test · 성공')

    def test_hive_that_is_not_written_is_named(self):
        run = self.install(registry={'DRIVERS': None}, flush={'SYSTEM': 5})
        self.assertEqual(run['rc'], 0, run['out'])
        self.assertIn('레지스트리 저장 · DRIVERS 열려 있지 않음 · SYSTEM 실패 5 · SOFTWARE', run['log'])
        self.assertTrue(any(line.startswith('경고 · 설치 예약을 디스크에 다 쓰지 못했습니다') for line in run['log']))

    def test_refused_set_is_not_reported_as_staged(self):
        run = self.install(stage=5)
        self.assertEqual(run['rc'], 1)
        self.assertNotIn('flush DRIVERS', run['calls'])
        self.assertIn('오류 통합 설치 예약 실패 0x00000005', run['out'])
        self.assertFalse(any('다시 시작' in line for line in run['log']))
        self.assertEqual(run['log'][-1], '결과 · 세트 t70-test · 실패')

    def test_changed_file_stops_the_run_before_any_change(self):
        with (self.set / 'Drivers/MtkUsb/MtkUsb.sys').open('r+b') as file:
            file.seek(2_000_000)
            file.write(b'\xff')
        run = self.install(registry={LOGGER: {'Start': 1, 'FileName': 'x\\T70Pro-Watchdog.etl'}})
        self.assertEqual(run['rc'], 1)
        self.assertIn('오류 파일 검증 실패 Drivers/MtkUsb/MtkUsb.sys', run['out'])
        self.assertEqual((run['calls'], run['native'], run['staged']), ([], [], None))
        self.assertEqual(run['registry'][LOGGER]['Start'], 1)
        self.assertEqual(list((self.root / 'Temp').iterdir()), [])

    def test_plain_trace_and_enough_dumps_are_left_alone(self):
        run = self.install(registry={LOGGER: {'Start': 1, 'FileName': 'C:\\Windows\\System32\\LogFiles\\WMI\\T70Pro-Debug.etl'},
                                     CRASH: {'MinidumpsCount': 100}})
        self.assertEqual(run['rc'], 0, run['out'])
        self.assertEqual((run['registry'][LOGGER]['Start'], run['registry'][CRASH]), (1, {'MinidumpsCount': 100}))
        self.assertIn('부팅 추적이 켜져 있습니다. Disable-T70Debug.cmd로 끌 수 있습니다.', run['log'])
        self.assertFalse(any('미니덤프' in line or '워치독' in line for line in run['log']))

    def test_dump_count_that_windows_chose_is_raised_with_its_way_back(self):
        run = self.install(registry={CRASH: {'CrashDumpEnabled': 3}})
        self.assertEqual(run['registry'][CRASH], {'MinidumpsCount': 50, 'CrashDumpEnabled': 3})
        self.assertTrue(any(f'reg delete "HKLM\\{CRASH}" /v MinidumpsCount /f' in line for line in run['log']))

    def device(self, instance, inf=None, problem=0, status=0, compatible=None, extended=None):
        hid = instance.rsplit('\\', 1)[0]
        return {'id': instance, 'hardware': [hid.replace('ACPI\\', 'ACPI\\VEN_HANA&DEV_').replace('HANA&DEV_HANA', 'HANA&DEV_'), hid],
                'compatible': compatible, 'problem': problem, 'DriverInfPath': inf, 'ProblemStatus': status,
                'ExtendedConfigurationIds': extended}

    def published(self, number, name, version, cls='System'):
        """A package of the driver store with the copy of its INF that Windows keeps in its INF folder."""
        self.package(name, version, 'X', cls=cls, root=self.root / 'store' / f'oem{number}')
        shutil.copyfile(self.root / 'store' / f'oem{number}' / name / f'{name}.inf', self.root / 'INF' / f'oem{number}.inf')
        return f'oem{number}.inf'

    def test_check_names_old_absent_and_failed_devices(self):
        devices = [
            self.device('ACPI\\HANA67AC\\0', self.published(1, 'MtkUsb', '12/20/2026,0.3.14.17')),        # the set was not applied
            self.device('ACPI\\HANA6796\\0', self.published(2, 'MtkConn', '12/22/2026,0.1.16.28'), 10, -1073741823),
            self.device('ACPI\\HANA6794\\0', self.published(3, 'MtkThermal', '12/22/2026,0.1.6.6')),
            self.device('ACPI\\HANA678B\\0', self.published(4, 'MtkUfs', '12/22/2026,0.3.4.6')),         # the extension is not named
        ]
        self.published(5, 'MtkWlan', '12/20/2026,0.2.0.1')
        run = self.install('-Check', devices=devices, registry={CONN: {'MtkConnStage': 8, 'MtkConnStatus': -1073741823,
                                                                       'MtkConnAcpiReadyStatus': 0, 'BdAddr': 'private'}})
        self.assertEqual(run['rc'], 1)
        log = '\n'.join(run['log'])
        self.assertRegex(log, r'MtkUsb +2026-12-22 0\.3\.14\.20 +이전 버전 2026-12-20 0\.3\.14\.17 oem1\.inf · ACPI\\HANA67AC\\0')
        self.assertRegex(log, r'MtkConn +2026-12-22 0\.1\.16\.28 +시작 실패 · 장치 코드 10 \(0xC0000001\) · ACPI\\HANA6796\\0')
        self.assertRegex(log, r'MtkThermal +2026-12-22 0\.1\.6\.6 +정상 · ACPI\\HANA6794\\0')
        # Windows sees no second sensor on this boot image; its driver is there and waits.
        self.assertRegex(log, r'MtkThermal +2026-12-22 0\.1\.6\.6 +장치 없음 · 드라이버는 설치됨 oem3\.inf · ACPI\\HANA679C\n +지금 부팅판의 ACPI에 이 장치가 없습니다')
        # A radio device that is absent comes with the state of the driver that makes it visible.
        reason = (r'\n +MtkConn\(ACPI\\HANA6796\)이 만드는 장치입니다. MtkConn 장치 코드 10 · '
                  r'MtkConnStage=0x00000008 MtkConnStatus=0xC0000001 MtkConnAcpiReadyStatus=0x00000000\n')
        self.assertRegex(log, r'MtkFm +2026-12-22 0\.1\.0\.4 +장치 없음 · 드라이버도 설치되지 않음 · MTK\\MT6789_FM' + reason)
        self.assertRegex(log, r'MtkWlan +2026-12-22 0\.2\.0\.2 +장치 없음 · 설치된 드라이버는 이전 버전 2026-12-20 0\.2\.0\.1 oem5\.inf · ACPI\\HANA67B0' + reason)
        self.assertRegex(log, r'MtkUfsPower +2026-12-22 0\.2\.6\.5 +확장 INF · 적용 여부를 읽지 못함 · ACPI\\HANA678B\\0')
        self.assertIn('정상 1개 · 이전 버전 3개 · 장치 없음 1개 · 실패 1개 · 확인 못 함 1개', log)
        for word in ('Old: the set was not applied', 'Failed: a device did not start', 'Absent: Windows does not see the device'):
            self.assertIn(word, log)
        self.assertNotIn('private', log)
        self.assertEqual(run['log'][-1], '결과 · 세트 t70-test · 실패')
        self.assertEqual((run['calls'], run['native'], run['staged']), (['list the driver store'], [], None))   # it only reads
        self.assertRegex(sorted((self.set / 'Logs').glob('*.log'))[-1].name, r'^check-\d{8}-\d{6}-\d{3}\.log$')

    def test_check_passes_when_every_device_runs_the_set(self):
        devices = [
            self.device('ACPI\\HANA67AC\\0', self.published(1, 'MtkUsb', '12/22/2026,0.3.14.20')),
            self.device('ACPI\\HANA6796\\0', self.published(2, 'MtkConn', '12/23/2026,0.1.16.29')),      # newer than the set
            self.device('MTK\\MT6789_FM\\1&0&FM', self.published(3, 'MtkFm', '12/22/2026,0.1.0.4'), compatible=['MTK\\MT6789_CONN_RADIO']),
            self.device('ACPI\\HANA6794\\0', self.published(4, 'MtkThermal', '12/22/2026,0.1.6.6')),
            self.device('ACPI\\HANA678B\\0', self.published(5, 'MtkUfs', '12/22/2026,0.3.4.6'),
                        extended=[self.published(6, 'MtkUfsPower', '12/22/2026,0.2.6.5', 'Extension') + ':0123456789abcdef:Install.NT:0.2.6.5:ACPI\\HANA678B,']),
            self.device('ACPI\\HANA67B0\\0', self.published(7, 'MtkWlan', '12/22/2026,0.2.0.2')),
            self.device('ACPI\\HANA679C\\0', 'oem4.inf'),
            self.device('ACPI\\HANA67AC\\1', 'usbxhci.inf'),                                             # not a driver of ours
        ]
        (self.root / 'INF/usbxhci.inf').write_text('[Version]\nDriverVer = 06/21/2006,10.0.26100.1\n')
        report = self.base / 'SetCheck.txt'
        run = self.install('-Check', '-Report', str(report), devices=devices[:-1])
        self.assertEqual(run['rc'], 0, run['out'])
        table = report.read_text(encoding='utf-8-sig')
        self.assertIn('정상 7개 · 이전 버전 0개 · 장치 없음 0개 · 실패 0개 · 확인 못 함 0개', table)
        self.assertRegex(table, r'MtkConn .* 정상 · 더 새 버전 2026-12-23 0\.1\.16\.29 · ACPI')
        self.assertTrue(table.rstrip().endswith('결과 · 세트 t70-test · 성공'))
        self.assertEqual(run['calls'], [])               # the slow listing of the store is not needed
        # The boot image of today may lack a device of the set: that is said, and it is no failure of the set.
        run = self.install('-Check', devices=devices[:-2])
        log = '\n'.join(run['log'])
        self.assertEqual(run['rc'], 0, run['out'])
        self.assertRegex(log, r'MtkThermal .* 장치 없음 · 드라이버는 설치됨 oem4\.inf · ACPI\\HANA679C\n')
        self.assertIn('정상 6개 · 이전 버전 0개 · 장치 없음 1개 · 실패 0개 · 확인 못 함 0개', log)
        self.assertIn('Absent: Windows does not see the device; its driver is installed and waits for it.', log)
        run = self.install('-Check', devices=devices)
        self.assertEqual(run['rc'], 1)
        self.assertRegex('\n'.join(run['log']), r'MtkUsb .* 다른 드라이버 usbxhci\.inf · ACPI\\HANA67AC\\1')

    def trace(self, script, *options, registry):
        return self.run_script(script, *options, registry=registry)

    def test_watchdog_trace_is_bounded_and_ends_with_the_values_it_found(self):
        before = {'Start': 0, 'FileName': 'C:\\old.etl', 'FlushTimer': 3}
        run = self.trace('Enable-T70Debug.ps1', '-Watchdog', registry={LOGGER: dict(before)})
        logger = run['registry'][LOGGER]
        # Each CPU's buffer is written in full at every flush: 8 x 32 KB each 10 s, 16 MB at most in memory.
        self.assertEqual((logger['Start'], logger['BufferSize'], logger['MaximumBuffers'], logger['FlushTimer']), (1, 32, 512, 10))
        self.assertLessEqual(logger['BufferSize'] * logger['MaximumBuffers'], 16 * 1024)
        self.assertTrue(logger['FileName'].endswith('T70Pro-Watchdog.etl'))
        self.assertEqual(logger['EnableKernelFlags'], [0x77, 0x0D, 0x06, 0x00])
        self.assertIn('one capture', run['out'])
        run = self.trace('Disable-T70Debug.ps1', registry=run['registry'])
        self.assertEqual(run['registry'][LOGGER], before)
        self.assertEqual(list((self.base / 'ProgramData/T70Pro/DebugTrace').iterdir()), [])
        self.assertIn('cmd /d /c logman stop "NT Kernel Logger" -ets >nul 2>&1', run['calls'])

    def test_trace_without_saved_values_is_ended_by_start_alone(self):
        left = {'Start': 1, 'FileName': 'C:\\x\\T70Pro-Watchdog.etl', 'BufferSize': 128}
        run = self.trace('Disable-T70Debug.ps1', registry={LOGGER: dict(left)})
        self.assertEqual((run['rc'], run['registry'][LOGGER]), (0, dict(left, Start=0)))
        self.assertIn('Boot tracing was ended (GlobalLogger Start = 0)', run['out'])
        run = self.trace('Disable-T70Debug.ps1', registry=run['registry'])
        self.assertEqual((run['rc'], run['registry'][LOGGER]), (0, dict(left, Start=0)))
        self.assertIn('Boot tracing is not enabled', run['out'])


class InstallTextTests(unittest.TestCase):
    def test_install_cmd_modes_and_unattended_run(self):
        raw = (SET / 'Install.cmd').read_bytes()
        self.assertFalse(raw.startswith(b'\xef\xbb\xbf'))
        head, body = raw.decode('utf-8').split('#__T70_PS_START__', 1)
        head.encode('ascii')
        lines = head.split('\r\n')
        self.assertIn('if /i "%~1"=="/check" set "T70_MODE=Check"', lines)
        self.assertIn('if /i "%~1"=="/verify" set "T70_MODE=VerifyOnly"', lines)
        self.assertIn('if /i "%~1"=="/confirm-graphics" set "T70_MODE=ConfirmGraphics"', lines)
        self.assertIn('if /i "%~1"=="/repair-radios" set "T70_MODE=RepairRadios"', lines)
        # Nothing waits for a key with /quiet, and the exit code is PowerShell's.
        self.assertFalse(any('pause' in l.lower() for l in lines))
        self.assertIn('set "T70_WAIT=1"', lines)
        for i in (1, 2):
            self.assertIn(f'if /i "%~{i}"=="/quiet" set "T70_WAIT=0"', lines)
        # A check or verify that finds an issue says so itself; the advice on the boot image is for a failed install.
        self.assertIn('if not "%RC%"=="0" if not "%RC%"=="1223" if /i not "%T70_MODE%"=="Check" if /i not "%T70_MODE%"=="VerifyOnly" echo FAILED. Do not flash a new boot image.', lines)
        self.assertEqual([l for l in lines if 'choice' in l.lower() or 'set /p' in l.lower()], [])
        self.assertIn(' -NonInteractive ', next(l for l in lines if '"%PS%"' in l))
        self.assertEqual(lines[-2:], ['exit /b %RC%', ''])
        self.assertIn('DiInstallDriverW', body)
        self.assertNotIn('Start-T70Admin.ps1', body)
        self.assertNotIn('Stage-Set.ps1', body)

    def test_collector_ends_the_watchdog_trace_and_writes_the_check(self):
        text = (SET / 'Collect-T70Debug.ps1').read_text()
        copy = text.index('Copy-Item -LiteralPath $Candidate.FullName')
        end = text.index("& (Join-Path $PSScriptRoot 'Disable-T70Debug.ps1')")
        self.assertLess(copy, end)                       # the files of this capture are safe first
        self.assertIn("if ($TraceStart -eq 1 -and $TraceName -eq 'T70Pro-Watchdog.etl') {", text[copy:end])
        self.assertIn("& $StageSet -Check -Report (Join-Path $OutputDirectory 'SetCheck.txt')", text)
        channels = re.search(r'\$Channels = @\((.*?)\n\)', text, re.S).group(1)
        self.assertIn("'Application'", channels)
        self.assertNotRegex(channels, 'WLAN|WWAN')       # they name networks and the subscriber

    def test_collector_reports_sleep_states_without_changing_power_policy(self):
        text = (SET / 'Collect-T70Debug.ps1').read_text()
        commands = [line.strip() for line in text.splitlines() if 'powercfg.exe' in line.lower()]
        self.assertEqual(commands, [r"$SleepStates = & (Join-Path $env:SystemRoot 'System32\powercfg.exe') /a"])
        self.assertIn("Join-Path $OutputDirectory 'PowerStates.txt'", text)
        timeline = text[text.index('function Get-SignInTimeline'):text.index('Get-SignInTimeline |')]
        self.assertIn("'Microsoft-Windows-Kernel-Boot/Operational'", timeline)
        for field in ('TargetState', 'EffectiveState', 'SleepInProgress', 'FailureStatus', 'BootAppStatus'):
            self.assertIn(f"'{field}'", timeline)
        self.assertIn("'Microsoft-Windows-Kernel-Power'", timeline)
        self.assertIn("'UserLogonWaitDuration'", timeline)
        self.assertIn("'BootExplorerInitTime'", timeline)
        self.assertIn('$Item.Name -in $Numbers -and $Value -match', timeline)

    @unittest.skipUnless(PWSH, 'needs PowerShell 7 (pwsh)')
    def test_boot_timeline_keeps_power_evidence_and_drops_identity(self):
        with TemporaryDirectory() as tmp:
            script = Path(tmp) / 'power.ps1'
            script.write_text(r'''
param($Collector)
$ErrorActionPreference = 'Stop'
$errors = $null
$ast = [Management.Automation.Language.Parser]::ParseFile($Collector, [ref]$null, [ref]$errors)
if ($errors) { throw $errors[0] }
. ([scriptblock]::Create($ast.Find({ param($n) $n -is [Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -eq 'Get-SignInTimeline' }, $true).Extent.Text))
function Get-WinEvent($LogName, $FilterHashtable, $MaxEvents, $ErrorAction) {
    if ($FilterHashtable) {
        if ($FilterHashtable.LogName -ne 'System' -or $FilterHashtable.ProviderName -notcontains 'Microsoft-Windows-Kernel-Power') { throw 'filter' }
        $provider = 'Microsoft-Windows-Kernel-Power'
        $data = '<Data Name="SleepInProgress">5</Data><Data Name="Checkpoint">16</Data><Data Name="BugcheckCode">0</Data><Data Name="ConnectedStandbyInProgress">false</Data>'
    } elseif ($LogName -eq 'Microsoft-Windows-Kernel-Boot/Operational') {
        $provider = $LogName
        $data = '<Data Name="FailureStatus">0xc0000411</Data><Data Name="FailureName">hidden</Data>'
    } elseif ($LogName -eq 'Microsoft-Windows-WLAN-AutoConfig/Operational') {
        $provider = $LogName
        $data = '<Data Name="SSID">12345</Data><Data Name="Status">hidden</Data><Data Name="ReasonCode">71</Data>'
    } else { return }
    $entry = [pscustomobject]@{TimeCreated=[datetime]'2026-12-24T00:00:00Z'; ProviderName=$provider; Id=41; Body=$data}
    $entry | Add-Member -MemberType ScriptMethod -Name ToXml -Value { '<Event><EventData>' + $this.Body + '</EventData></Event>' }
    $entry
}
Get-SignInTimeline
''')
            result = subprocess.run([PWSH, '-NoProfile', '-File', script, SET / 'Collect-T70Debug.ps1'],
                                    capture_output=True, text=True, check=True,
                                    env=dict(os.environ, DOTNET_SYSTEM_GLOBALIZATION_INVARIANT='1', NO_COLOR='1'))
        self.assertIn('Microsoft-Windows-Kernel-Power id=41 SleepInProgress=5 Checkpoint=16 BugcheckCode=0 ConnectedStandbyInProgress=false', result.stdout)
        self.assertIn('FailureStatus=0xc0000411', result.stdout)
        self.assertIn('ReasonCode=71', result.stdout)
        self.assertNotRegex(result.stdout, 'hidden|12345|SSID')

    @unittest.skipUnless(PWSH, 'needs PowerShell 7 (pwsh)')
    def test_reset_record_is_read_as_the_stock_stages_write_it(self):
        with TemporaryDirectory() as tmp:
            script = Path(tmp) / 'reset.ps1'
            script.write_text(r'''
param($Collector)
$ast = [Management.Automation.Language.Parser]::ParseFile($Collector, [ref]$null, [ref]$null)
. ([scriptblock]::Create($ast.Find({ param($n) $n -is [Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -eq 'Format-ResetRecord' }, $true).Extent.Text))
Format-ResetRecord @('other OEM text', 'T70ResetReason=wdt', 'T70ResetStatus=80000000,440020b0')
Format-ResetRecord @('T70ResetReason=reboot', 'T70ResetStatus=00000000,00000000')
Format-ResetRecord @('T70ResetStatus=00040002,00000090')
''')
            result = subprocess.run([PWSH, '-NoProfile', '-File', script, SET / 'Collect-T70Debug.ps1'], capture_output=True, text=True,
                                    env=dict(os.environ, DOTNET_SYSTEM_GLOBALIZATION_INVARIANT='1', NO_COLOR='1'))
        self.assertEqual(result.stderr, '')
        out = result.stdout
        self.assertNotIn('other OEM text', out)
        # ResetReasonDxeTest.c's record: watchdog expiry, GenieZone crash code 0x0B in bits 10:4.
        self.assertIn('T70ResetReason=wdt\nT70ResetStatus=80000000,440020b0\n  first word: bit 31 watchdog expired\n'
                      '  second word: secure crash code 11 (gz_crash), boot stage field 1\n', out)
        self.assertIn('T70ResetStatus=00000000,00000000\n  first word: no SoC reset source', out)
        self.assertIn('  second word: secure crash code 0 (none), boot stage field 0\n', out)
        self.assertIn('  first word: bit 18 thermal direct, bit 1 SPM request\n  second word: secure crash code 9 (tfa_crash)', out)


if __name__ == '__main__':
    unittest.main()
