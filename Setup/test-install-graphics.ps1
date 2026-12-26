# SPDX-License-Identifier: BSD-2-Clause-Patent
# Exercise the embedded installer without a registry, a GPU or a staging call.
$ErrorActionPreference = 'Stop'

class T70InstallApi {
    static [int]$Result
    static [int]$Calls
    static [int]Stage([string]$Folder, [ref]$Reboot) {
        [T70InstallApi]::Calls++
        $Reboot.Value = 1
        return [T70InstallApi]::Result
    }
}
class FakeGpuKey {
    [hashtable]$Values = @{}
    [int]$Flushes
    [object] GetValue([string]$Name) { return $this.Values[$Name] }
    [void] SetValue([string]$Name, [object]$Data, [Microsoft.Win32.RegistryValueKind]$Kind) {
        if ($Kind -ne 'DWord') { throw 'Unexpected registry type' }
        $this.Values[$Name] = $Data
    }
    [void] DeleteValue([string]$Name, [bool]$Strict) { $this.Values.Remove($Name) }
    [void] Flush() { $this.Flushes++ }
    [void] Close() {}
}

function Check([bool]$Result, [string]$Label) { if (-not $Result) { throw $Label } }
function Refused([scriptblock]$Action) {
    try { $null = & $Action } catch { return }
    throw "Expected refusal: $Action"
}

$cmd = [IO.File]::ReadAllText((Join-Path $PSScriptRoot 'WoaUpdate/Install.cmd'))
$body = $cmd.Substring($cmd.IndexOf('#__PS__'))
$parseErrors = $null
$tree = [Management.Automation.Language.Parser]::ParseInput($body, [ref]$null, [ref]$parseErrors)
if ($parseErrors) { throw $parseErrors[0] }
foreach ($item in $tree.EndBlock.Statements) {
    if ($item -is [Management.Automation.Language.FunctionDefinitionAst]) {
        . ([scriptblock]::Create($item.Extent.Text))
    }
}
Check (Test-T70PairOnly @('mtkvcu.inf','MaliWddm.inf')) 'graphics only leaves system settings alone'
Check (Test-T70PairOnly @('MtkUfs.inf','EmuTpmNv.inf')) 'SD protection leaves system settings alone'
Check (-not (Test-T70PairOnly @('mtkvcu.inf','maliwddm.inf','MtkCpu.inf'))) 'full set still applies settings'
Check (-not (Test-T70PairOnly @('mtkvcu.inf','MtkCpu.inf'))) 'mixed pair is not a graphics set'
$mock = [FakeGpuKey]::new()
function Open-T70GpuKey { return $script:mock }
function Get-PnpDevice { param([switch]$PresentOnly,$InstanceId,$ErrorAction)
    return @{ConfigManagerErrorCode=$script:problem} }
function Get-PnpDeviceProperty { param($InstanceId,$KeyName,$ErrorAction)
    @{KeyName='DEVPKEY_Device_Service';Data=$script:service}
    @{KeyName='DEVPKEY_Device_DriverVersion';Data=$script:version} }

$folder = [IO.Directory]::CreateDirectory((Join-Path ([IO.Path]::GetTempPath()) ('gpu-stage-'+[guid]::NewGuid().ToString('N'))))
try {
    $service = 'maliwddm'
    $version = '1.0.103.0'
    $problem = 0
    $display = Join-Path $folder.FullName 'maliwddm.inf'
    $video = Join-Path $folder.FullName 'mtkvcu.inf'
    $line = 'DriverVer   = 12/26/2026,1.0.104.0'
    [IO.File]::WriteAllText($display,$line)
    [IO.File]::WriteAllText($video,$line,[Text.Encoding]::Unicode)
    $files = @(Get-ChildItem $folder.FullName)
    Check (-not (Test-T70GpuPackage @())) 'no graphics in set'
    Refused { Test-T70GpuPackage @($files[0]) }
    [IO.File]::WriteAllText($video,'DriverVer=12/26/2026,1.0.103.0')
    Refused { Test-T70GpuPackage $files }
    [IO.File]::WriteAllText($video,$line,[Text.Encoding]::Unicode)
    Check (Test-T70GpuPackage $files) 'new version'
    $version = '1.0.105.0'
    Refused { Test-T70GpuPackage $files }
    $service = 'malikm'
    Refused { Test-T70GpuPackage $files }
    $service = 'maliwddm'
    $version = '1.0.104.0'
    Check (Test-T70GpuPackage $files) 'same version'
    $mock.Values = @{Mt6789Probation=3;Mt6789ProbationBoots=2;Mt6789ProbationBuild=103;Mt6789GuardOverride=1}
    [T70InstallApi]::Result = 5
    Refused { Invoke-T70Stage 'test' $true }
    Check ($mock.Values.Count -eq 4 -and $mock.Flushes -eq 0) 'no registry changes on failure'
    [T70InstallApi]::Result = 0
    $null = Invoke-T70Stage 'test' $false
    Check ($mock.Values.Count -eq 4 -and $mock.Flushes -eq 0) 'no registry changes without graphics'
    Check ((Invoke-T70Stage 'test' $true) -eq 1) 'reboot flag'
    Check ($mock.Values.Count -eq 1 -and $mock.Values.Mt6789GuardOverride -eq 1) 'remove only obsolete limit'
    Check ($mock.Flushes -eq 1) 'flush the cleanup'
    $null = Invoke-T70Stage 'test' $true
    Check ($mock.Values.Count -eq 1 -and $mock.Values.Mt6789GuardOverride -eq 1) 'no limit on repeat'
    Check ([T70InstallApi]::Calls -eq 4) 'one staging call per install'
    'Standalone graphics installer tests passed'
} finally { $folder.Delete($true) }
