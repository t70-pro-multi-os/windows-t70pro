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
$mock = [FakeGpuKey]::new()
function Open-T70GpuKey { return $script:mock }
function Get-PnpDevice { param([switch]$PresentOnly,$InstanceId,$ErrorAction)
    return @{ConfigManagerErrorCode=$script:problem} }
function Get-PnpDeviceProperty { param($InstanceId,$KeyName,$ErrorAction)
    @{KeyName='DEVPKEY_Device_Service';Data=$script:service}
    @{KeyName='DEVPKEY_Device_DriverVersion';Data=$script:version} }

$folder = [IO.Directory]::CreateTempSubdirectory('gpu-stage-')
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
    Check (-not (Get-T70GpuUpgrade @() $false)) 'no graphics in set'
    Refused { Get-T70GpuUpgrade @() $true }
    Refused { Get-T70GpuUpgrade @($files[0]) $false }
    [IO.File]::WriteAllText($video,'DriverVer=12/26/2026,1.0.103.0')
    Refused { Get-T70GpuUpgrade $files $false }
    [IO.File]::WriteAllText($video,$line,[Text.Encoding]::Unicode)
    Check (Get-T70GpuUpgrade $files $false) 'new version'
    $version = '1.0.105.0'
    Refused { Get-T70GpuUpgrade $files $false }
    $service = 'malikm'
    Refused { Get-T70GpuUpgrade $files $false }
    $service = 'maliwddm'
    $version = '1.0.104.0'
    Check (-not (Get-T70GpuUpgrade $files $false)) 'same version'
    $mock.Values = @{Mt6789ProbationBoots=2;Mt6789ProbationBuild=103;GuardOverride=1}
    [T70InstallApi]::Result = 5
    Refused { Invoke-T70Stage 'test' $true }
    Check (-not $mock.Values.ContainsKey('Mt6789Probation')) 'failed staging restored absent limit'
    $mock.Values.Mt6789Probation = 4
    Refused { Invoke-T70Stage 'test' $true }
    Check ($mock.Values.Mt6789Probation -eq 4) 'failed staging restored previous limit'
    [T70InstallApi]::Result = 0
    Check ((Invoke-T70Stage 'test' $true) -eq 1) 'reboot flag'
    Check ($mock.Values.Mt6789Probation -eq 3 -and $mock.Flushes -eq 5) 'arm and flush'
    $null = Invoke-T70Stage 'test' $false
    Check ($mock.Flushes -eq 5 -and $mock.Values.Mt6789ProbationBoots -eq 2) 'preserve trial count'
    Refused { Get-T70GpuUpgrade $files $true }
    $mock.Values.Mt6789ProbationBuild = 104
    $mock.Values.Mt6789ProbationBoots = 0
    Refused { Get-T70GpuUpgrade $files $true }
    $mock.Values.Mt6789ProbationBoots = 3
    Refused { Get-T70GpuUpgrade $files $true }
    $mock.Values.Mt6789ProbationBoots = 1
    $problem = 10
    Refused { Get-T70GpuUpgrade $files $true }
    $problem = 0
    $null = Get-T70GpuUpgrade $files $true
    Check ($mock.Values.Count -eq 1 -and $mock.Values.GuardOverride -eq 1) 'confirm only this trial'
    Check ([T70InstallApi]::Calls -eq 4) 'confirmation must not stage drivers'
    'Standalone graphics installer tests passed'
} finally { $folder.Delete($true) }
