#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Run both collectors in PowerShell on a mocked registry: every record a driver
writes has to come out, identities and sensor calibration must not.

PowerShell 7 runs on the build host: put pwsh on PATH or give its path. Files,
events and devices of the host are not read. This shows what the collectors
export, not what a driver writes on the device.
"""
from itertools import count
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
from tempfile import TemporaryDirectory
import unittest

WIN = Path(__file__).resolve().parent.parent
PWSH = sys.argv.pop() if len(sys.argv) > 1 and Path(sys.argv[-1]).is_file() else shutil.which('pwsh')
CONTROL_SET = 'SYSTEM\\CurrentControlSet\\'
PRIVATE = 'C0FFEEC0FFEE'
# Every place a driver records in, with one value of each kind: d, q, text or
# the length of a structure. "scan" stands for the names in the driver sources.
PLACES = {
    'Enum\\ACPI\\HANA6796\\0\\Device Parameters': 'scan',
    'Enum\\ACPI\\HANA67AE\\0\\Device Parameters': {'MtkBatteryDiag': 256, 'MtkBatteryPmicBusy': 172},
    'Enum\\ACPI\\HANA67AD\\0\\Device Parameters': {'MtkRenderDiag': 512},
    'Enum\\ACPI\\HANA67B8\\0\\Device Parameters': {'MtkMdmSmemLayoutDiag': 4096, 'MtkMdmExFileDetail': 'text'},
    'Enum\\ACPI\\HANA67C0\\0\\Device Parameters': {
        'Time': 'q', 'Result': 'd', 'Status': 'd', 'RamSequence': 'q', 'FileSequence': 'q', 'WrittenFile': 'd',
        'Saves': 'd', 'Refusals': 'd', 'Errors': 'd'},
    'Enum\\ACPI\\HANA678E\\0\\Device Parameters': {'Mt6789Record': 16384},
    'Enum\\ACPI\\HANA67A0\\0\\Device Parameters\\MtkSensors': {'MtkSensorsDiag': 184, 'Cal01': PRIVATE},
    'Enum\\ACPI\\HANA6797\\0\\Device Parameters': {'BdAddr': PRIVATE},
    'Enum\\ACPI\\HANA67B0\\0\\Device Parameters': {'MtkWlanAddress': PRIVATE, 'MtkWlanDiag': 128},
    'Enum\\MTK\\MT6789_FM\\1&0&0\\Device Parameters\\MtkFm': {
        'Attempt': 'd', 'Stage': 'd', 'Status': 'd', 'Detail': 'd', 'Diag': 216},
    'Enum\\MTK\\MT6789_GNSS\\1&0&1\\Device Parameters\\MtkGnss': {'PoisonCount': 'd', 'Diag': 320},
    'Services\\HimaxTouch': {'HmDiag': 128},
    'Services\\MtkCpu\\Parameters': {'DeepIdlePolicy': 'd', 'DeepIdlePrevious': 4096, 'DvfsRecord': 40},
    'Services\\MtkDisplay': {'MtkDisplayStart': 108, 'MtkDisplayPower': 896},
    'Services\\MtkGpio': {'MtkGpioDiag': 256},
    'Services\\MtkSd': {'MtkSdEntry': 'd', 'MtkSdInitStage': 'd', 'MtkSlot': 528, 'MtkSdIo': 640},
    'Services\\MtkUfs\\Parameters\\Device': {'MtkFindAdapter': 64, 'MtkInit': 64, 'MtkIo': 64},
    'Services\\MtkUsb\\Parameters\\Diag': {'PortStatus': 'd'},
    'Services\\MtkUsbConnector\\Parameters\\Diag': {'Phase': 'd'},
    'Services\\MtkUsbRole\\Parameters\\Diag': {'D0ExitFailureV1': 64},
}
HARNESS = r'''
param($Registry, $Trace, $Out)
$ErrorActionPreference = 'Stop'
$MockKeys = @{ '' = @{ Values = [ordered]@{}; Names = @() } }
foreach ($v in Get-Content -Raw -LiteralPath $Registry | ConvertFrom-Json) {
    $path = ''
    foreach ($part in $v.Key.Split('\')) {
        $parent, $path = $path, "$path\$part".TrimStart('\')
        if ($MockKeys.ContainsKey($path)) { continue }
        $MockKeys[$path] = @{ Values = [ordered]@{}; Names = @() }
        $MockKeys[$parent].Names += $part
    }
    $MockKeys[$path].Values[$v.Name] = if ($v.Type -eq 'd') { [int]$v.Data } elseif ($v.Type -eq 'q') { [long]$v.Data }
        elseif ($v.Type -eq 'text') { $v.Data } else { , [Convert]::FromHexString($v.Data) }
}
function Key-Path([string]$Path) { $Path -replace '^(?:Registry::HKEY_LOCAL_MACHINE|HKLM:)\\', '' }
function Open-Key([string]$Path) {
    if (-not $MockKeys.ContainsKey($Path)) { return }
    $key = [PSCustomObject]@{ Path = $Path; Name = "HKEY_LOCAL_MACHINE\$Path"
        PSPath = "Registry::HKEY_LOCAL_MACHINE\$Path"; PSChildName = $Path.Split('\')[-1] }
    $key | Add-Member ScriptMethod OpenSubKey { param($Name, $Writable) Open-Key "$($this.Path)\$Name".TrimStart('\') }
    $key | Add-Member ScriptMethod GetSubKeyNames { $MockKeys[$this.Path].Names }
    $key | Add-Member ScriptMethod GetValueNames { $MockKeys[$this.Path].Values.Keys }
    $key | Add-Member ScriptMethod GetValue { param($Name) , $MockKeys[$this.Path].Values[$Name] }
    $key | Add-Member ScriptMethod Close { }
    $key
}

# The registry part of Collect-T70Debug.ps1.
$text = Get-Content -Raw -LiteralPath $Trace
$start = $text.IndexOf('$DeviceDiagnostics = ')
$block = $text.Substring($start, $text.IndexOf('$DeviceDiagnostics | Set-Content') - $start)
. ([scriptblock]::Create($block.Replace('[Microsoft.Win32.Registry]::LocalMachine', "(Open-Key '')")))
[IO.File]::WriteAllLines((Join-Path $Out 'trace.txt'), $DeviceDiagnostics)

# The whole full collector, with the registry provider and the system queries replaced.
function Test-Path([string]$LiteralPath) { $MockKeys.ContainsKey((Key-Path $LiteralPath)) }
function Get-Item([string]$LiteralPath) { Open-Key (Key-Path $LiteralPath) }
function Get-ItemProperty([string]$LiteralPath) { [PSCustomObject]$MockKeys[(Key-Path $LiteralPath)].Values }
function Get-ChildItem([string]$LiteralPath, [switch]$Recurse, [int]$Depth) {
    foreach ($name in $MockKeys[(Key-Path $LiteralPath)].Names) {
        Open-Key "$(Key-Path $LiteralPath)\$name"
        if ($Recurse -and $Depth) { Get-ChildItem -LiteralPath "$LiteralPath\$name" -Recurse -Depth ($Depth - 1) }
    }
}
function Join-Path([string]$Path, [string]$ChildPath) {
    if ($Path -match '^(?:Registry::|HKLM:)') { "$Path\$ChildPath" } else { [IO.Path]::Combine($Path, $ChildPath) }
}
function Get-CimInstance { throw 'no WMI on the host' }
function Get-PnpDevice { }
function Get-PnpDeviceProperty { }
function Get-WinEvent { }
function Write-Host { }
$parts = [IO.File]::ReadAllText($env:T70_COLLECT_SELF) -split '(?m)^:T70_PS_PAYLOAD\r?$', 2
& ([scriptblock]::Create($parts[1]))
'''


def record_names():
    """The device values named in the driver sources. MtkWlanAddress is an identity."""
    names = set()
    for path in WIN.glob('Mtk*/**/*.[ch]*'):
        if path.is_file() and 'Test' not in str(path.relative_to(WIN)):
            text = path.read_text(errors='replace')
            names.update(re.findall(r'L"(Mtk\w+)"', text))
            names.update('MtkMdm' + field for field in re.findall(r'DIAG_VALUE\((\w+)\)[,;]', text))
    return names - {'MtkWlanAddress'}


@unittest.skipUnless(PWSH, 'needs PowerShell 7 (pwsh)')
class CollectRecordsTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.expected, registry, number = [], [], count(0x5A000001)
        for key, values in PLACES.items():
            if values == 'scan':
                values = dict.fromkeys(sorted(record_names()), 'd')
            for name, kind in values.items():
                n = next(number)
                data = {'d': n, 'q': n << 24, 'text': f'md1|file{n}.c|TASK'}.get(kind)
                text = {'d': f'0x{n:08X}', 'q': f'0x{n << 24:016X}', 'text': data}.get(kind)
                if data is None:
                    data = text = kind if kind == PRIVATE else f'{n:08X}' * (kind // 4)
                registry.append({'Key': CONTROL_SET + key, 'Name': name, 'Type': kind, 'Data': data})
                if kind != PRIVATE:
                    cls.expected.append((key, name, text))
        with TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            (tmp / 'harness.ps1').write_text(HARNESS)
            (tmp / 'registry.json').write_text(json.dumps(registry))
            collector = tmp / 'collector.cmd'
            shutil.copyfile(WIN / 'Tools/T70-Collect-WoA-Full-Diagnostics.cmd', collector)
            result = subprocess.run(
                [PWSH, '-NoProfile', '-File', tmp / 'harness.ps1', tmp / 'registry.json',
                 WIN / 'Setup/WoaUpdate/Collect-T70Debug.ps1', tmp],
                capture_output=True, text=True,
                env=dict(os.environ, T70_COLLECT_SELF=str(collector), NO_COLOR='1',
                         DOTNET_SYSTEM_GLOBALIZATION_INVARIANT='1'))
            if result.returncode:
                raise AssertionError(result.stdout + result.stderr)
            cls.trace = (tmp / 'trace.txt').read_text()
            report, = tmp.glob('T70-WoA-Full-Diag-*.txt')
            cls.full = report.read_text(encoding='utf-8-sig')

    def test_trace_collector_exports_every_record(self):
        lines = set(self.trace.splitlines())
        for key, name, text in self.expected:
            label = key.split('\\', 2)[2].replace('\\Device Parameters', '') if key.startswith('Enum') else key
            value = text if text.startswith(('0x', 'md1|')) else '0x' + text
            self.assertIn(f'{label} {name}={value}', lines)
        self.assertEqual(len(lines), len(self.expected) + 1)   # and nothing but the heading

    def test_full_collector_exports_every_record(self):
        lines = self.full.splitlines()
        for key, name, text in self.expected:
            self.assertTrue(any(name in line and text in line for line in lines), (key, name))
        self.assertEqual(lines[-1], 'End of report.')

    def test_nothing_private(self):
        for output in (self.trace, self.full):
            self.assertNotIn(PRIVATE, output)


if __name__ == '__main__':
    unittest.main()
