#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Run the update launcher's PowerShell logic with fake Windows tokens and ShellExecute."""
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

KIT = Path(__file__).resolve().parent / 'WoaUpdate'
PWSH = sys.argv.pop() if len(sys.argv) > 1 and Path(sys.argv[-1]).is_file() else shutil.which('pwsh')
MOCK = r'''
function Test-T70Admin { return $env:MOCK_ADMIN -eq '1' }
function Get-T70PowerShell { return $env:MOCK_PWSH }
function Start-Process {
    [CmdletBinding()]
    param($FilePath, $Verb, [string]$ArgumentList, $WorkingDirectory, [switch]$Wait, [switch]$PassThru)
    if ($Verb -ne 'RunAs' -or -not $Wait -or -not $PassThru -or $FilePath -ne $env:MOCK_PWSH -or
        $WorkingDirectory -ne $PSScriptRoot) { throw 'Bad request' }
    Add-Content -LiteralPath $env:MOCK_CALLS -Value $ArgumentList
    if ($env:MOCK_CANCEL) { throw [ComponentModel.Win32Exception]::new(1223) }
    if ($env:MOCK_NO_STATUS) { return [pscustomobject]@{} }
    return [pscustomobject]@{ ExitCode = 37 }
}
'''
TASKS = {
    'Install': 'Stage-Set', 'Confirm-Graphics': 'Stage-Set',
    'Enable-T70Debug': 'Enable-T70Debug', 'Enable-T70Watchdog': 'Enable-T70Debug',
    'Disable-T70Debug': 'Disable-T70Debug', 'Collect-T70Debug': 'Collect-T70Debug',
    'Use-BasicDisplay': 'Set-T70Display', 'Restore-T70Gpu': 'Set-T70Display',
    'Restore-T70Cpu': 'Set-T70Cpu',
    'Use-T70Copy': 'Set-T70Display', 'Restore-T70ScanOut': 'Set-T70Display',
}


class Routes(unittest.TestCase):
    def test_all_commands_and_direct_scripts(self):
        self.assertEqual({p.stem for p in KIT.glob('*.cmd')}, set(TASKS))
        for name, tool in TASKS.items():
            cmd = (KIT / (name + '.cmd')).read_text()
            self.assertIn('DisableDelayedExpansion', cmd)
            self.assertNotIn('%*', cmd)
            if name == 'Confirm-Graphics':
                self.assertIn('Install.cmd" /confirm-graphics', cmd)
                continue
            if name == 'Install':
                head = cmd.split('#__T70_PS_START__', 1)[0]
                self.assertIn('Sysnative', head)
                self.assertIn('Test-T70Admin', cmd)
                self.assertIn('-Verb RunAs', cmd)
                self.assertNotIn('Start-T70Admin.ps1', cmd)
                continue
            self.assertIn('Sysnative', cmd)
            self.assertIn('Start-T70Admin.ps1" -Tool ' + tool, cmd)
            self.assertIn('-WaitForKey', cmd)
        for name in set(TASKS.values()) | {'Remove-Old'}:
            ps = (KIT / (name + '.ps1')).read_text(encoding='utf-8-sig')
            self.assertNotIn('#requires -RunAsAdministrator', ps)
            self.assertIn(f"-Tool {name} -IfNeeded @PSBoundParameters", ps)


@unittest.skipUnless(PWSH, 'needs PowerShell 7')
class Admin(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name) / "태블릿 & (Test)! 'update' %7"
        self.root.mkdir()
        self.script = self.root / 'Start-T70Admin.ps1'
        source = (KIT / self.script.name).read_text(encoding='utf-8-sig')
        self.script.write_text(source[:source.index('function Test-T70Admin')] + MOCK +
                               source[source.index('function Get-T70ToolArguments'):])
        self.calls = self.root / 'calls.txt'
        self.ran = self.root / 'ran.json'
        for name in set(TASKS.values()) | {'Remove-Old'}:
            (self.root / (name + '.ps1')).write_text(
                'ConvertTo-Json -InputObject @($args) | Set-Content -LiteralPath $env:MOCK_RAN\nexit 17\n')

    def invoke(self, *args, admin=False, cancel=False, no_status=False):
        self.calls.unlink(missing_ok=True)
        self.ran.unlink(missing_ok=True)
        env = dict(os.environ, DOTNET_SYSTEM_GLOBALIZATION_INVARIANT='1', NO_COLOR='1',
                   MOCK_PWSH=str(PWSH), MOCK_NO_STATUS='1' if no_status else '', MOCK_ADMIN=str(int(admin)), MOCK_CANCEL='1' if cancel else '',
                   MOCK_CALLS=str(self.calls), MOCK_RAN=str(self.ran))
        return subprocess.run([PWSH, '-NoProfile', '-NonInteractive', '-File', self.script, *args],
                              env=env, cwd=self.root, capture_output=True, text=True, timeout=15)

    def test_consent_keeps_modes_and_paths(self):
        for tool, args in [('Stage-Set', []), ('Stage-Set', ['-RepairRadios']),
                           ('Stage-Set', ['-ConfirmGraphics']), ('Stage-Set', ['-Check', '-Report', str(self.ran)]),
                           ('Set-T70Cpu', ['-Mode', 'Work']),
                           ('Set-T70Display', ['-Mode', 'RestoreCopy']), ('Enable-T70Debug', ['-Watchdog']),
                           ('Disable-T70Debug', []), ('Collect-T70Debug', []),
                           ('Remove-Old', ['-ListFile', str(self.ran), '-Log', str(self.calls)])]:
            with self.subTest(tool=tool, args=args):
                result = self.invoke('-Tool', tool, *args)
                self.assertEqual(result.returncode, 37, result)
                line, = self.calls.read_text().splitlines()
                self.assertEqual(re.findall('"([^"]*)"', line), [
                    '-NoProfile','-NonInteractive','-ExecutionPolicy','Bypass','-File',str(self.script),
                    '-Tool',tool,'-Relaunched', *args])
                self.assertFalse(self.ran.exists())

    def test_admin_runs_once_and_propagates_result(self):
        result = self.invoke('-Tool', 'Stage-Set', '-Check', '-Report', str(self.calls), admin=True)
        self.assertEqual(result.returncode, 17, result)
        self.assertEqual(json.loads(self.ran.read_text()), ['-Check', '-Report', str(self.calls)])
        self.assertFalse(self.calls.exists())
        result = self.invoke('-Tool', 'Stage-Set', '-IfNeeded', admin=True)
        self.assertEqual((result.returncode, result.stdout), (0, ''))
        self.assertFalse(self.ran.exists() or self.calls.exists())

    def test_decline_and_no_elevation_loop(self):
        result = self.invoke('-Tool', 'Stage-Set', cancel=True)
        self.assertEqual(result.returncode, 1223 if os.name == 'nt' else 1223 % 256, result)
        self.assertIn('cancelled', result.stdout)
        self.assertFalse(self.ran.exists())
        for args in (['-Tool', 'Stage-Set', '-Relaunched'], ['-Tool', 'Collect-T70Debug', '-RepairRadios'],
                     ['-Tool', 'Stage-Set', '-Report', 'bad"file'], ['-Tool', '../other']):
            result = self.invoke(*args)
            self.assertNotEqual(result.returncode, 0)
            self.assertFalse(self.ran.exists() or self.calls.exists())

    def test_direct_script_and_pause(self):
        result = self.invoke('-Tool', 'Set-T70Display', '-Mode', 'Basic', '-IfNeeded')
        self.assertEqual(result.stdout.strip(), '37', result)
        self.assertNotIn('-IfNeeded', self.calls.read_text())
        result = self.invoke('-Tool', 'Stage-Set', '-IfNeeded', no_status=True)
        self.assertEqual(result.stdout.splitlines()[-1], '1', result)
        self.assertFalse(self.ran.exists())
        result = self.invoke('-Tool', 'Stage-Set', '-WaitForKey')
        self.assertEqual(result.returncode, 37, result)
        self.assertIn('"-WaitForKey"', self.calls.read_text())


if __name__ == '__main__':
    unittest.main()
