#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Run Stage-Set.ps1 in PowerShell with a set and a driver store made of fixtures.

PowerShell 7 runs on the build host: put pwsh on PATH or give its path. The
driver store is a mocked Get-WindowsDriver, the registry and the GPU device are
objects; no driver, registry or certificate is touched.
"""
from pathlib import Path
import hashlib
import json
import os
import runpy
import shutil
import subprocess
import sys
from tempfile import TemporaryDirectory
import unittest

HERE = Path(__file__).resolve().parent
INDEX = runpy.run_path(str(HERE / 'index-update.py'))
PWSH = sys.argv.pop() if len(sys.argv) > 1 and Path(sys.argv[-1]).is_file() else shutil.which('pwsh')
ENV = dict(os.environ, DOTNET_SYSTEM_GLOBALIZATION_INVARIANT='1', NO_COLOR='1')
# The functions of Stage-Set.ps1 without its main part. $Registry stands for HKLM.
FUNCTIONS = r'''
$ErrorActionPreference = 'Stop'
$errors = $null
$ast = [Management.Automation.Language.Parser]::ParseFile($Script, [ref]$null, [ref]$errors)
if ($errors) { throw $errors[0] }
$ast.EndBlock.Statements | Where-Object { $_ -is [Management.Automation.Language.FunctionDefinitionAst] } |
    ForEach-Object { . ([scriptblock]::Create($_.Extent.Text.Replace('[Microsoft.Win32.Registry]::LocalMachine', '$Registry'))) }
'''
HARNESS = r'''
param($Script, $Set, $MockStore, [switch]$Repair)
''' + FUNCTIONS + r'''
function Get-WindowsDriver([switch]$Online) {
    if ($MockStore -eq 'fail') { throw 'store unavailable' }
    $n = 0
    Get-ChildItem -LiteralPath $MockStore -Recurse -Filter '*.inf' | ForEach-Object {
        [PSCustomObject]@{ Driver = "oem$($n).inf"; OriginalFileName = $_.FullName }; $n++ }
}
$script:log = $null
$infs = @(Get-ChildItem -LiteralPath $Set -Recurse -Filter '*.inf' | Sort-Object Name | ForEach-Object { [PSCustomObject]@{File=$_} })
try { Check-Versions $infs 't70-test' -Repair:$Repair; 'ACCEPTED' } catch { "REFUSED $($_.Exception.Message)" }
'''
SERVICES = 'SYSTEM\\CurrentControlSet\\Services\\'
# World.json has the registry values and GPU0 as Windows shows it; the run leaves
# the values, the INFs it would stage and the files left for them in it.
GRAPHICS = r'''
param($Script, $Set, $World, [switch]$Confirm)
enum Problem { CM_PROB_NONE = 0; CM_PROB_FAILED_START = 10; CM_PROB_FAILED_INSTALL = 28; CM_PROB_FAILED_POST_START = 43 }
class Key {
    [hashtable]$Values; [string[]]$Names; [bool]$Dirty
    [object] GetValue([string]$Name) { return $this.Values[$Name] }
    [string[]] GetSubKeyNames() { return $this.Names }
    [void] SetValue([string]$Name, [object]$Value, [Microsoft.Win32.RegistryValueKind]$Kind) {
        if ($Kind -ne 'DWord') { throw "kind $Kind" }
        $this.Values[$Name] = [int]$Value; $this.Dirty = $true }
    [void] DeleteValue([string]$Name, [bool]$Strict) {
        if ($Strict -and -not $this.Values.ContainsKey($Name)) { throw "no value $Name" }
        $this.Values.Remove($Name); $this.Dirty = $true }
    [void] Flush() { $this.Dirty = $false }
    [void] Close() { if ($this.Dirty) { throw 'closed before the flush' } }
}
class Hklm {
    [hashtable]$Keys = @{}
    [Key] OpenSubKey([string]$Path) { return $this.Keys[$Path] }
    [Key] CreateSubKey([string]$Path) {
        if (-not $this.Keys[$Path]) { $this.Keys[$Path] = [Key]@{ Values = @{} } }
        return $this.Keys[$Path] }
}
''' + FUNCTIONS + r'''
$state = Get-Content -LiteralPath $World -Raw | ConvertFrom-Json -AsHashtable
$Registry = [Hklm]::new()
foreach ($path in $state.registry.Keys) { $Registry.Keys[$path] = [Key]@{ Values = $state.registry[$path] } }
$gpu0 = $state.gpu
if ($gpu0) { $Registry.Keys['SYSTEM\CurrentControlSet\Enum\ACPI\HANA678E'] = [Key]@{ Names = @('0') } }
function Get-PnpDevice {
    [CmdletBinding()] param([string]$InstanceId, [switch]$PresentOnly)
    if ($InstanceId -ne 'ACPI\HANA678E\0') { throw "asked for $InstanceId" }
    if (-not $gpu0.present) { Write-Error 'no such device' -Category ObjectNotFound }
    else { [PSCustomObject]@{ InstanceId = $InstanceId; ConfigManagerErrorCode = [Problem]$gpu0.problem } }
}
function Get-PnpDeviceProperty {
    [CmdletBinding()] param([string]$InstanceId, [string[]]$KeyName)
    foreach ($k in $KeyName) { [PSCustomObject]@{ KeyName = $k; Data = $gpu0[$k.Replace('DEVPKEY_Device_', '')] } }
}
$env:SystemRoot = Split-Path $World
$script:log = $script:hold = $script:trial = $null
$packages = @(Get-ChildItem -LiteralPath $Set -Recurse -File | Sort-Object Name | ForEach-Object { [PSCustomObject]@{File=$_} })
$infs = @($packages | Where-Object { $_.File.Extension -eq '.inf' })
$flat = Join-Path $env:SystemRoot 'flat'
[void][IO.Directory]::CreateDirectory($flat)
$packages | ForEach-Object { [IO.File]::Copy($_.File.FullName, (Join-Path $flat $_.File.Name)) }
$left = @{ values = @{} }
try {
    if ($Confirm) { Confirm-Graphics $infs }
    else { $left.staged = @(Select-Graphics $packages $infs $flat | ForEach-Object { $_.File.Name }) }
} catch { $left.refused = $_.Exception.Message }
$left.hold = $script:hold
$left.files = @(Get-ChildItem -LiteralPath $flat -Name | Sort-Object)
$key = $Registry.Keys['SYSTEM\CurrentControlSet\Services\maliwddm\Parameters']
if ($key) { $left.values = $key.Values.Clone() }
if ($null -ne $script:trial) { Set-GpuTrial $script:trial; $left.restored = $key.Values }
$left | ConvertTo-Json -Depth 4 | Set-Content -LiteralPath $World
'''


@unittest.skipUnless(PWSH, 'needs PowerShell 7 (pwsh)')
class StageSetTests(unittest.TestCase):
    def setUp(self):
        tmp = TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.base = Path(tmp.name)
        self.set = self.base / 'set'
        self.store = self.base / 'store'
        self.store.mkdir()
        self.harness = self.base / 'harness.ps1'
        self.harness.write_text(HARNESS)

    def inf(self, root, name, version, folder=None, encoding='utf-8'):
        path = root / (folder or name) / (name + '.inf')
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(f'[Version]\r\nCatalogFile={name}.cat\r\nDriverVer = {version} ; note\r\n', encoding=encoding)
        return path

    def check(self, *options, store=None):
        result = subprocess.run([PWSH, '-NoProfile', '-File', self.harness, HERE / 'WoaUpdate/Stage-Set.ps1',
                                 self.set, store or self.store, *options], capture_output=True, text=True, env=ENV)
        self.assertEqual(result.returncode, 0, result.stderr)
        return result.stdout

    def test_older_set_is_refused(self):
        # Set q after set t: one package is unchanged, the others are older.
        self.inf(self.set, 'MtkUsb', '12/20/2026,0.3.14.17')
        self.inf(self.set, 'MtkWlan', '12/20/2026,0.1.0.9')
        self.inf(self.set, 'MtkCpu', '12/15/2026,0.1.5.3')
        self.inf(self.store, 'mtkusb', '12/22/2026,0.3.14.19', 'usb-new')
        self.inf(self.store, 'mtkusb', '12/20/2026,0.3.14.17', 'usb-old')
        self.inf(self.store, 'mtkwlan', '12/21/2026,0.1.0.11')
        self.inf(self.store, 'mtkcpu', '12/15/2026,0.1.5.3')
        out = self.check()
        self.assertRegex(out, r'MtkUsb +2026-12-20 0\.3\.14\.17 +설치됨 2026-12-22 0\.3\.14\.19 oem\d\.inf')
        self.assertRegex(out, r'MtkCpu .*같은 버전')
        self.assertIn('새로 설치 0개 · 업데이트 0개 · 같은 버전 1개 · 설치된 쪽이 더 새 버전 2개', out)
        self.assertIn('REFUSED 세트 t70-test 은 이미 설치된 드라이버보다 오래됐습니다', out)
        self.assertIn('MtkUsb, MtkWlan', out)
        # /repair-radios gives a package to a device that has none, so an older set may run.
        out = self.check('-Repair')
        self.assertRegex(out, r'경고 .*2개 · MtkUsb, MtkWlan\nACCEPTED')

    def test_older_set_with_a_missing_package_is_accepted(self):
        # DiInstallDriverW installs each staged package where it is the best match.
        self.inf(self.set, 'MtkUsb', '12/20/2026,0.3.14.17')
        self.inf(self.set, 'MtkGnss', '12/20/2026,0.2.0.2')
        self.inf(self.store, 'mtkusb', '12/22/2026,0.3.14.19')
        out = self.check()
        self.assertIn('새로 설치 1개 · 업데이트 0개 · 같은 버전 0개 · 설치된 쪽이 더 새 버전 1개', out)
        self.assertRegex(out, r'경고 .*1개 · MtkUsb\nACCEPTED')

    def test_newer_set_is_accepted(self):
        self.inf(self.set, 'MtkUsb', '12/22/2026,0.3.14.19')
        self.inf(self.set, 'MtkGnss', '12/22/2026,0.2.0.4')
        self.inf(self.store, 'mtkusb', '12/20/2026,0.3.14.20')   # the date ranks before the version
        self.inf(self.store, 'other', 'not a version')
        out = self.check()
        self.assertRegex(out, r'MtkUsb .*설치됨 2026-12-20 0\.3\.14\.20 · 새로 바뀜')
        self.assertRegex(out, r'MtkGnss .*설치된 것 없음')
        self.assertIn('ACCEPTED', out)
        self.assertNotIn('경고', out)

    def test_same_set_again_and_first_install(self):
        self.inf(self.set, 'MtkUsb', '12/22/2026,0.3.14.19')
        self.assertRegex(self.check(), r'설치된 것 없음\n +새로 설치 1개 .*\nACCEPTED')
        self.inf(self.store, 'mtkusb', '12/22/2026,0.3.14.19', encoding='utf-16')
        self.assertRegex(self.check(), r'같은 버전\n +새로 설치 0개 · 업데이트 0개 · 같은 버전 1개 .*\nACCEPTED')

    def test_one_newer_driver_is_a_warning(self):
        self.inf(self.set, 'MtkUsb', '12/22/2026,0.3.14.19')
        self.inf(self.set, 'MtkWlan', '12/21/2026,0.1.0.11')
        self.inf(self.store, 'mtkusb', '12/20/2026,0.3.14.17')
        self.inf(self.store, 'mtkwlan', '12/21/2026,0.1.0.12')
        out = self.check()
        self.assertRegex(out, r'경고 .*1개 · MtkWlan')
        self.assertIn('ACCEPTED', out)

    def test_unreadable_store_is_a_warning(self):
        self.inf(self.set, 'MtkUsb', '12/22/2026,0.3.14.19')
        out = self.check(store='fail')
        self.assertRegex(out, r'경고 .*store unavailable')
        self.assertIn('ACCEPTED', out)

    # GPU0 bound to a driver, its INF in Windows' INF folder, and the trial values.
    def graphics(self, installed=None, service='maliwddm', problem=10, values=None, present=True, spm=True, confirm=False):
        shutil.rmtree(self.base / 'world', ignore_errors=True)
        world = self.base / 'world'
        gpu = {'present': present, 'problem': problem}
        if installed:
            self.inf(world, 'oem5', installed, 'INF')
            gpu.update(Service=service, DriverInfPath='oem5.inf')
        registry = {SERVICES + 'maliwddm\\Parameters': values} if values is not None else {}
        if spm:
            registry[SERVICES + 'MtkSpm'] = {}
        world.mkdir(exist_ok=True)
        state = world / 'World.json'
        state.write_text(json.dumps({'gpu': gpu, 'registry': registry}))
        script = self.base / 'graphics.ps1'
        script.write_text(GRAPHICS)
        result = subprocess.run([PWSH, '-NoProfile', '-File', script, HERE / 'WoaUpdate/Stage-Set.ps1', self.set, state,
                                 *(['-Confirm'] if confirm else [])], capture_output=True, text=True, env=ENV)
        self.assertEqual((result.returncode, result.stderr), (0, ''), result.stdout)
        return dict(json.loads(state.read_text()), out=result.stdout)

    def graphics_set(self, version='12/22/2026,1.0.94.0', *others):
        shutil.rmtree(self.set, ignore_errors=True)
        for name in ('maliwddm', 'mtkvcu'):
            self.inf(self.set, name, version).with_suffix('.sys').write_text(name)
        for name in others:
            self.inf(self.set, name, '12/22/2026,0.1.0.0').with_suffix('.sys').write_text(name)

    def assert_held(self, left, reason, rest=()):
        self.assertRegex(left['hold'], reason)
        self.assertEqual(left.get('staged', []), [name + '.inf' for name in rest])
        self.assertEqual(left['files'], sorted((name + end for name in rest for end in ('.inf', '.sys')), key=str.lower))
        self.assertNotIn('restored', left)
        if not rest:
            self.assertRegex(left['refused'], '그래픽 세트를 설치하지 않았습니다. ' + reason)

    def test_new_graphics_driver_gets_a_trial(self):
        # The tablet of 12/22: 1.0.93.0 fails to start, its probe left its own values.
        probe = {'WddmProbeStage': 2, 'WddmProbeFellBackBuild': 93}
        self.graphics_set()
        left = self.graphics('12/20/2026,1.0.93.0', values=dict(probe))
        self.assertIsNone(left['hold'])
        self.assertEqual(left['staged'], ['maliwddm.inf', 'mtkvcu.inf'])
        self.assertEqual(left['values'], dict(probe, Mt6789Probation=3))
        self.assertEqual(left['restored'], probe)       # as it was, when Windows refuses the set
        # The trial of the build before it, over or not, does not count against this one.
        for boots in (1, 2, 3):
            old = {'Mt6789Probation': 3, 'Mt6789ProbationBoots': boots, 'Mt6789ProbationBuild': 93}
            left = self.graphics('12/20/2026,1.0.93.0', values=dict(old))
            self.assertEqual((left['hold'], left['values']), (None, {'Mt6789Probation': 3}))
            self.assertEqual(left['restored'], old)
        # An override, one try after a hang, is the driver's to use and to delete.
        left = self.graphics('12/20/2026,1.0.93.0', values={'Mt6789GuardOverride': 1})
        self.assertEqual((left['hold'], left['values']), (None, {'Mt6789GuardOverride': 1, 'Mt6789Probation': 3}))

    def test_graphics_without_a_driver_gets_a_trial(self):
        self.graphics_set()
        for left in (self.graphics(problem=28), self.graphics(present=False), self.graphics(problem=28, values={}),
                     self.graphics('12/22/2026,0.1.4.5', service='MtkDisplay', problem=0)):
            self.assertEqual((left['hold'], left['values']), (None, {'Mt6789Probation': 3}))
            self.assertEqual(left['staged'], ['maliwddm.inf', 'mtkvcu.inf'])

    def test_same_graphics_driver_keeps_its_count(self):
        self.graphics_set()
        for values in ({}, {'Mt6789Probation': 3}, {'Mt6789Probation': 3, 'Mt6789ProbationBoots': 1}):
            left = self.graphics('12/22/2026,1.0.94.0', problem=0, values=dict(values))
            self.assertEqual((left['hold'], left['values']), (None, values))
            self.assertNotIn('restored', left)
        for boots in (2, 3):
            values = {'Mt6789Probation': 3, 'Mt6789ProbationBoots': boots}
            left = self.graphics('12/22/2026,1.0.94.0', values=dict(values))
            self.assert_held(left, '이 그래픽 드라이버의 시험이 .* Confirm-Graphics.cmd')
            self.assertEqual(left['values'], values)

    def test_graphics_date_ranks_before_the_version(self):
        self.graphics_set('12/22/2026,1.0.60.0')
        self.assertIsNone(self.graphics('12/20/2026,1.0.93.0')['hold'])
        self.graphics_set('12/20/2026,1.0.60.0')
        left = self.graphics('12/20/2026,1.0.93.0', values={})
        self.assert_held(left, r'maliwddm 2026-12-20 1\.0\.93\.0')
        self.assertEqual(left['values'], {})

    def test_graphics_held_back(self):
        # Neither of the two packages of one build goes in without the other.
        self.graphics_set('12/22/2026,1.0.94.0', 'MtkUsb', 'MtkSpm')
        rest = ('MtkSpm', 'MtkUsb')
        left = self.graphics('12/20/2026,1.0.93.0', service='malikm', values={})
        self.assert_held(left, r'malikm ACPI\\HANA678E\\0', rest)
        self.assertEqual(left['values'], {})
        self.assertIn('Mali 업데이트를 설치 예약에서 제외함', left['out'])
        self.assertEqual(self.graphics('12/20/2026,1.0.93.0', spm=False)['staged'],
                         ['maliwddm.inf', 'MtkSpm.inf', 'MtkUsb.inf', 'mtkvcu.inf'])     # the set brings MtkSpm
        self.graphics_set()
        self.assert_held(self.graphics('12/20/2026,1.0.93.0', spm=False), 'MtkSpm 드라이버를 먼저')
        self.assert_held(self.graphics('12/22/2026,1.0.95.0'), 'maliwddm 2026-12-22')

    def test_confirm_graphics(self):
        self.graphics_set()
        def confirm(installed='12/22/2026,1.0.94.0', **options):
            return self.graphics(installed, confirm=True, **options)
        counted = {'Mt6789Probation': 3, 'Mt6789ProbationBoots': 1, 'Mt6789ProbationBuild': 94}
        # The picture of this driver, after a start that was counted: the trial is over.
        left = confirm(problem=0, values=dict(counted, WddmProbeStage=2))
        self.assertNotIn('refused', left)
        self.assertEqual(left['values'], {'WddmProbeStage': 2})
        self.assertNotIn('refused', confirm(problem=0, values={}))      # and stays over
        # Forgotten until the third start was refused: a new trial, not a free start.
        left = confirm(problem=10, values=dict(counted, Mt6789ProbationBoots=3))
        self.assertNotIn('refused', left)
        self.assertEqual(left['values'], {'Mt6789Probation': 3})
        self.assertIn('시험을 새로 시작했습니다', left['out'])
        # Anything else is not a trial that went well, and leaves the values alone.
        for left, reason, values in (
                (confirm(problem=10, values=dict(counted)), '시작되지 않았습니다. 장치 코드 10', counted),
                (confirm(problem=43, values={}), '장치 코드 43', {}),
                (confirm(problem=0, values={'Mt6789Probation': 3}), '다시 시작하고', {'Mt6789Probation': 3}),
                (confirm('12/20/2026,1.0.93.0', problem=0, values=dict(counted)), '다시 시작하고', counted),
                (confirm('12/22/2026,1.0.95.0', problem=0, values=dict(counted)), '다시 시작하고', counted),
                (confirm('12/22/2026,1.0.94.0', service='MtkDisplay', problem=0, values=dict(counted)), '다시 시작하고', counted),
                (confirm(None, problem=28, values=dict(counted)), '다시 시작하고', counted)):
            self.assertIn(reason, left.get('refused', ''))
            self.assertEqual(left['values'], values)
        shutil.rmtree(self.set / 'maliwddm')
        self.assertIn('그래픽 드라이버가 없습니다', confirm(problem=0, values=dict(counted))['refused'])

    def file(self, name, data=b'test'):
        path = self.set / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)

    def package(self, name, hid, version, *extra):
        for file in (name + '.cat', name + '.sys', *extra):
            self.file(f'Drivers/{name}/{file}')
        self.file(f'Drivers/{name}/{name}.inf', f'CatalogFile={name}.cat\r\nDriverVer=12/22/2026,{version}\r\n'
                  f'%D%=Install,ACPI\\{hid}\r\n[SourceDisksFiles]\r\n{name}.sys=1\r\n'.encode()
                  + b''.join(f'{file}=1\r\n'.encode() for file in extra))

    def verify(self):
        # Stage-Set is the legacy verifier. The standalone Install.cmd no
        # longer ships it or the two cleanup files its own index requires.
        self.file('Remove-Old.ps1', b'# legacy verifier fixture\r\n')
        self.file('Remove.txt', b'')
        (self.set / 'Stage-Set.ps1').symlink_to(HERE / 'WoaUpdate/Stage-Set.ps1')
        for name in ('T70Pro-Setup-Test-CA.cer', 'T70Pro-Setup-Test-Publisher.cer'):
            self.file('Certs/' + name)
        INDEX['write_update_files'](self.set, 't70-woaupdate-20261222x', 'Source: Windows abc')
        return self.verify_only()

    def verify_only(self):
        result = subprocess.run([PWSH, '-NoProfile', '-File', self.set / 'Stage-Set.ps1', '-VerifyOnly'],
                                capture_output=True, text=True, env=dict(ENV, TMPDIR=str(self.base)))
        return result.returncode, result.stdout + result.stderr

    def test_verify_only(self):
        for name, hid, version in (('MtkUsb', 'HANA67AC', '0.3.14.19'), ('MtkGpio', 'HANA678A', '0.1.7.12'),
                                   ('MtkBattery', 'HANA67AE', '0.1.5.9')):
            self.package(name, hid, version)
        code, out = self.verify()
        self.assertEqual(code, 0, out)
        self.assertIn('T70 드라이버 세트 t70-woaupdate-20261222x\n  Source: Windows abc\n', out)
        self.assertRegex(out, r'MtkUsb +2026-12-22 0\.3\.14\.19')
        self.file('Set.txt', b'Set: t70-woaupdate-20261222y\r\n')
        code, out = self.verify_only()
        self.assertEqual(code, 1)
        self.assertIn('파일 검증 실패 Set.txt', out)

    def test_verify_graphics_only(self):
        self.package('maliwddm', 'HANA678E', '1.0.94.0', 'maliwddm.man', 'malivk.json', 'maliumd_arm64.dll')
        self.package('mtkvcu', 'HANA67C8', '1.0.94.0')
        code, out = self.verify()
        self.assertEqual(code, 0, out)
        self.assertRegex(out, r'장치 2개(.|\n)*maliwddm +2026-12-22 1\.0\.94\.0\n +mtkvcu ')
        # Files.sha256 written for something the index refuses.
        def reindex(drop=None):
            shutil.rmtree(self.set / 'Drivers' / drop) if drop else None
            rows = [f'{hashlib.sha256(p.read_bytes()).hexdigest()}  {p.relative_to(self.set).as_posix()}' for p in sorted(
                [*self.set.glob('Drivers/*/*'), *self.set.glob('Certs/*'),
                 *(self.set / n for n in ('Remove-Old.ps1', 'Remove.txt', 'Set.txt'))])]
            (self.set / 'Files.sha256').write_text('\r\n'.join(rows) + '\r\n')
            return self.verify_only()
        self.package('malikm', 'HANA678E', '1.0.94.0')
        self.assertIn('허브가 빠졌습니다', reindex()[1])
        self.package('MtkUsb', 'HANA67AC', '0.3.14.19')
        self.assertIn('화면 제어 프로그램이 중복됩니다. malikm.inf, maliwddm.inf', reindex()[1])
        self.assertIn('그래픽 장치 필수 파일 누락 MtkSpm.inf', reindex('malikm')[1])
        self.package('MtkSpm', 'HANA6799', '0.1.2.15')
        self.assertEqual(reindex()[0], 0)
        self.assertIn('그래픽 장치 필수 파일 누락 mtkvcu.inf', reindex('mtkvcu')[1])

    def test_scripts_parse(self):
        for script in sorted((HERE / 'WoaUpdate').glob('*.ps1')):
            result = subprocess.run([PWSH, '-NoProfile', '-Command',
                '$e=$null; [void][Management.Automation.Language.Parser]::ParseFile($env:T70_SCRIPT,[ref]$null,[ref]$e); '
                '$e | ForEach-Object { "$_" }; exit $e.Count'], capture_output=True, text=True,
                env=dict(ENV, T70_SCRIPT=str(script)))
            self.assertEqual((result.returncode, result.stdout), (0, ''), script.name)


if __name__ == '__main__':
    unittest.main()
