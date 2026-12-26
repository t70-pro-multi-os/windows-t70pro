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
    static [hashtable]$Plan = @{}
    static [hashtable]$Windows = @{}
    static [int]$Writes
    static [int]$Applied
    static [guid]ActivePlan() { return [guid]'381b4222-f694-41f0-9685-ff5bb260df2e' }
    static [int]Value([hashtable]$From, [guid]$Setting, [bool]$Ac) {
        $value = $From["$Setting $Ac"]
        if ($null -eq $value) { return -1 }
        return $value
    }
    static [int]ReadCpu([guid]$Plan, [guid]$Setting, [bool]$Ac) { return [T70InstallApi]::Value([T70InstallApi]::Plan, $Setting, $Ac) }
    static [int]DefaultCpu([guid]$Plan, [guid]$Setting, [bool]$Ac) { return [T70InstallApi]::Value([T70InstallApi]::Windows, $Setting, $Ac) }
    static [bool]WriteCpu([guid]$Plan, [guid]$Setting, [bool]$Ac, [uint32]$Data) {
        [T70InstallApi]::Writes++
        [T70InstallApi]::Plan["$Setting $Ac"] = [int]$Data
        return $true
    }
    static [void]ApplyPlan([guid]$Plan) { [T70InstallApi]::Applied++ }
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

# CPU power settings: what Windows ships, on AC and on battery, and what older sets left.
$settings = @{
    '0cc5b647-c1df-4637-891a-dec35c318583' = 10, 10, 100; '0cc5b647-c1df-4637-891a-dec35c318584' = 0, 0, 100
    '893dee8e-2bef-41e0-89c6-b55d0929964c' = 5, 5, 50;    '893dee8e-2bef-41e0-89c6-b55d0929964d' = 5, 5, 50
    '06cadf0e-64ed-448a-8927-ce7bf90eb35d' = 60, 90, 40;  '06cadf0e-64ed-448a-8927-ce7bf90eb35e' = 60, 90, 60
    '36687f9e-e3a5-4dbf-b1dc-15eb381c6863' = 33, 50, 33;  '36687f9e-e3a5-4dbf-b1dc-15eb381c6864' = 33, 50, 33
    '93b8b6dc-0698-4d1c-9ee4-0644e900c85d' = 5, 5, 2;     'bae08b81-2d5e-4688-ad6a-13243356654b' = 5, 5, 2
}
foreach ($g in $settings.Keys) {
    [T70InstallApi]::Windows["$g True"], [T70InstallApi]::Windows["$g False"] = $settings[$g][0..1]
    [T70InstallApi]::Plan["$g True"] = [T70InstallApi]::Plan["$g False"] = $settings[$g][2]
}
Check (Reset-T70CpuPolicy) 'values of older sets go'
foreach ($k in [T70InstallApi]::Windows.Keys) { Check ([T70InstallApi]::Plan[$k] -eq [T70InstallApi]::Windows[$k]) "Windows default back: $k" }
Check ([T70InstallApi]::Applied -eq 1) 'plan applied once'
[T70InstallApi]::Writes = 0
Check (-not (Reset-T70CpuPolicy)) 'a clean Windows needs nothing'
$floor = '0cc5b647-c1df-4637-891a-dec35c318584'; $rise = '06cadf0e-64ed-448a-8927-ce7bf90eb35d'; $place = '93b8b6dc-0698-4d1c-9ee4-0644e900c85d'
[T70InstallApi]::Plan["$floor True"] = 50
[T70InstallApi]::Plan.Remove("$rise False")
[T70InstallApi]::Plan["$place True"] = 2
[T70InstallApi]::Windows.Remove("$place True")
Check (-not (Reset-T70CpuPolicy)) 'other values, missing settings and unknown defaults stay'
Check ([T70InstallApi]::Writes -eq 0 -and [T70InstallApi]::Applied -eq 1) 'nothing written without a reason'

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
    'Standalone installer tests passed'
} finally { $folder.Delete($true) }
