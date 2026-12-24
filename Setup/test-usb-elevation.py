#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise make-usb elevation argument round trips without disk operations."""
import os
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory

if len(sys.argv) != 3:
    raise SystemExit("usage: test-usb-elevation.py POWERSHELL TEST_OUTPUT_DIR")

pwsh = Path(sys.argv[1]).resolve()
output_root = Path(sys.argv[2]).resolve()
if not pwsh.is_file():
    raise SystemExit(f"PowerShell was not found: {pwsh}")
output_root.mkdir(parents=True, exist_ok=True)

HERE = Path(__file__).resolve().parent

HARNESS = r"""
param($ScriptPath, $CmdPath, $ReadmePath, $FakePath, $CapturePath, $WorkPath, $IsoPath, $PowerShellPath)
$ErrorActionPreference = 'Stop'
$source = [IO.File]::ReadAllText($ScriptPath)
$tokens = $null
$parseErrors = $null
$ast = [Management.Automation.Language.Parser]::ParseInput($source, [ref]$tokens, [ref]$parseErrors)
if ($parseErrors.Count) { throw "make-usb.ps1 did not parse: $($parseErrors[0].Message)" }
foreach ($name in @('Quote-WindowsArgument', 'New-ElevatedUsbArguments')) {
    $node = $ast.Find({
        param($item)
        $item -is [Management.Automation.Language.FunctionDefinitionAst] -and $item.Name -eq $name
    }, $true)
    if ($null -eq $node) { throw "Missing function $name." }
    . ([scriptblock]::Create($node.Extent.Text))
}

$wrapper = [IO.File]::ReadAllText($CmdPath)
foreach ($required in @('-File "%~dp0make-usb.ps1" %*', 'set "RC=%errorlevel%"', 'exit /b %RC%')) {
    if (-not $wrapper.Contains($required)) { throw "make-usb.cmd does not preserve $required" }
}
if (-not $wrapper.Contains('make-usb.ps1 requests administrator approval')) {
    throw 'The command wrapper must make clear that the PowerShell entry point displays UAC.'
}
$readme = [IO.File]::ReadAllText($ReadmePath)
if ($readme.Contains('터미널"을 오른쪽 클릭하고 "관리자 권한으로 실행')) {
    throw 'The README still asks the user to launch an elevated terminal.'
}
if (-not $readme.Contains('관리자 권한 요청')) { throw 'The README does not describe the prompt.' }
if (-not $readme.Contains('앱이 필요한 경우 관리자 권한을 요청합니다')) {
    throw 'The FM registration instructions still require a manually elevated terminal.'
}
foreach ($required in @('-Verb RunAs', '-WorkingDirectory $workingDirectory', '-Wait -PassThru',
                         'exit [int]$elevated.ExitCode', '-ScriptPath $PSCommandPath', '-Relaunched',
                         'NativeErrorCode -eq 1223', 'while ($null -ne $exception)')) {
    if (-not $source.Contains($required)) { throw "The PowerShell entry point is missing $required." }
}
if ($source.Contains('-EncodedCommand')) { throw 'The elevated process must use native -File arguments.' }
if (-not $source.Contains('if ($Relaunched)')) { throw 'A failed elevation must not relaunch repeatedly.' }

$badPaths = @(
    ('C:\bad' + [char]34 + 'path.iso'),
    ('C:\bad' + [char]13 + 'path.iso'),
    'C:\folder\'
)
foreach ($bad in $badPaths) {
    $rejected = $false
    try { [void](Quote-WindowsArgument $bad) } catch { $rejected = $true }
    if (-not $rejected) { throw "Unsafe native argument was accepted: $bad" }
}

function Invoke-FakeFile([System.Collections.IDictionary]$BoundParameters, [bool]$ExpectYes) {
    Remove-Item -LiteralPath $CapturePath -Force -ErrorAction SilentlyContinue
    $arguments = @(New-ElevatedUsbArguments -ScriptPath $FakePath -BoundParameters $BoundParameters)
    if ($arguments[0] -ne '-NoProfile' -or $arguments[1] -ne '-ExecutionPolicy' -or
        $arguments[2] -ne 'Bypass' -or $arguments[3] -ne '-File') {
        throw "Unexpected native PowerShell prefix: $($arguments -join ' ')"
    }
    if ($arguments[4] -cne ('"' + $FakePath + '"')) { throw "The script path is not quoted and absolute: $($arguments[4])" }
    if ($arguments[5] -cne '-Relaunched') { throw 'The one-request elevation guard was not forwarded.' }
    $isoIndex = [Array]::IndexOf($arguments, '-Iso')
    $diskIndex = [Array]::IndexOf($arguments, '-Disk')
    $yesIndex = [Array]::IndexOf($arguments, '-Yes')
    if ($isoIndex -ne 6 -or $arguments[$isoIndex + 1] -cne ('"' + $IsoPath + '"')) {
        throw "The absolute ISO path was not quoted: $($arguments -join ' ')"
    }
    if ($diskIndex -ne 8 -or $arguments[$diskIndex + 1] -ne '7') {
        throw "The numeric disk was not preserved: $($arguments -join ' ')"
    }
    if ($ExpectYes -ne ($yesIndex -ge 0)) { throw "The -Yes switch was not preserved: $($arguments -join ' ')" }
    if ($yesIndex -ge 0 -and $yesIndex -ne 10) { throw "Unexpected -Yes position: $yesIndex" }

    # Simulate Windows' native argv parse by removing the surrounding path quotes,
    # then execute a harmless fake -File child. No disk cmdlets are called.
    $nativeArguments = [System.Collections.Generic.List[string]]::new()
    foreach ($argument in $arguments) {
        if ($argument.Length -ge 2 -and $argument[0] -eq '"' -and $argument[$argument.Length - 1] -eq '"') {
            $nativeArguments.Add($argument.Substring(1, $argument.Length - 2))
        } else {
            $nativeArguments.Add($argument)
        }
    }
    Push-Location -LiteralPath $WorkPath
    try {
        & $PowerShellPath -NoLogo @nativeArguments
        $exitCode = $LASTEXITCODE
    } finally {
        Pop-Location
    }
    if ($exitCode -ne 37) { throw "The child exit code was $exitCode, expected 37." }
    $capture = Get-Content -LiteralPath $CapturePath -Raw | ConvertFrom-Json
    if ($capture.Iso -cne $IsoPath) { throw "ISO path changed: $($capture.Iso)" }
    if ($capture.Disk -ne 7) { throw "Disk changed: $($capture.Disk)" }
    if ($capture.Cwd -cne $WorkPath) { throw "Working directory changed: $($capture.Cwd)" }
    if (-not $capture.Relaunched) { throw 'The restarted child did not receive the one-request guard.' }
    if ([bool]$capture.Yes -ne $ExpectYes) { throw "Unexpected Yes state: $($capture.Yes)" }
}

function Test-UsbParameters([string]$Iso, [int]$Disk, [switch]$Yes) {
    Invoke-FakeFile $PSBoundParameters ([bool]$Yes)
}
Test-UsbParameters -Iso 'relative ISO folder/Windows 11.iso' -Disk 7
Test-UsbParameters -Iso 'relative ISO folder/Windows 11.iso' -Disk 7 -Yes
Test-UsbParameters -Iso 'relative ISO folder/Windows 11.iso' -Disk 7 -Yes:$false
Write-Output 'UAC native -File argument, quote checks, one-request guard, working-directory and exit-code tests passed.'
"""

FAKE = r"""
param([string]$Iso, [int]$Disk = -1, [switch]$Yes, [switch]$Relaunched)
$state = [ordered]@{
    Iso = $Iso
    Disk = $Disk
    Yes = [bool]$Yes
    Relaunched = [bool]$Relaunched
    Cwd = (Get-Location).ProviderPath
}
[IO.File]::WriteAllText($env:T70_USB_ELEVATION_CAPTURE,
    ($state | ConvertTo-Json -Compress))
exit 37
"""

with TemporaryDirectory(prefix="usb-elevation-", dir=output_root) as folder:
    work = Path(folder) / "caller work's directory"
    work.mkdir()
    iso = work / "relative ISO folder" / "Windows 11.iso"
    iso.parent.mkdir()
    iso.write_bytes(b"mock ISO path")
    fake = Path(folder) / "mock make-usb's script.ps1"
    capture = Path(folder) / "elevated-result.json"
    harness = Path(folder) / "harness.ps1"
    fake.write_text(FAKE, encoding="utf-8")
    harness.write_text(HARNESS, encoding="utf-8")
    env = dict(os.environ, T70_USB_ELEVATION_CAPTURE=str(capture))
    result = subprocess.run(
        [str(pwsh), "-NoLogo", "-NoProfile", "-File", str(harness),
         str(HERE / "make-usb.ps1"), str(HERE / "make-usb.cmd"),
         str(HERE / "README.md"), str(fake), str(capture), str(work), str(iso), str(pwsh)],
        cwd=work, env=env, capture_output=True, text=True)
    if result.returncode:
        print(result.stdout, end="")
        print(result.stderr, file=sys.stderr, end="")
        raise SystemExit(result.returncode)
    print(result.stdout, end="")
