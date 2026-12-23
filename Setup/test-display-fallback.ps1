# SPDX-License-Identifier: BSD-2-Clause-Patent
$ErrorActionPreference = 'Stop'
$Setup = Split-Path -Parent $MyInvocation.MyCommand.Path
$Helper = Join-Path $Setup 'WoaUpdate/Set-T70Display.ps1'
$Tokens = $null
$ParseErrors = $null
$Ast = [System.Management.Automation.Language.Parser]::ParseFile($Helper, [ref]$Tokens, [ref]$ParseErrors)
if ($ParseErrors.Count) { throw "Set-T70Display.ps1 did not parse: $($ParseErrors[0].Message)" }

$Function = $Ast.Find({
    param($Node)
    $Node -is [System.Management.Automation.Language.FunctionDefinitionAst] -and
        $Node.Name -eq 'Get-T70DisplayDevice'
}, $true)
if ($null -eq $Function) { throw 'Get-T70DisplayDevice is missing.' }
. ([scriptblock]::Create($Function.Extent.Text))

$script:DeviceState = @{
    'ACPI\HANA678E\0' = [pscustomobject]@{
        Service = 'maliwddm'
        ClassGuid = '{4d36e968-e325-11ce-bfc1-08002be10318}'
        ProblemCode = 0
        Present = $true
    }
    'ROOT\BasicDisplay\0000' = [pscustomobject]@{
        Service = 'BasicDisplay'
        ClassGuid = '4d36e97d-e325-11ce-bfc1-08002be10318'
        ProblemCode = 0
        Present = $true
    }
}

function Get-PnpDevice {
    [CmdletBinding()]
    param([string]$InstanceId, [switch]$PresentOnly)
    $Device = $script:DeviceState[$InstanceId]
    if ($null -eq $Device -or ($PresentOnly -and -not $Device.Present)) { return }
    [pscustomobject]@{ ConfigManagerErrorCode = $Device.ProblemCode }
}

function Get-PnpDeviceProperty {
    [CmdletBinding()]
    param([string]$InstanceId, [string[]]$KeyName)
    $Device = $script:DeviceState[$InstanceId]
    if ($null -eq $Device) { throw "Unknown simulated device $InstanceId." }
    foreach ($Key in $KeyName) {
        $Value = switch ($Key) {
            'DEVPKEY_Device_Service' { $Device.Service; break }
            'DEVPKEY_Device_ClassGuid' { $Device.ClassGuid; break }
            default { throw "Unexpected property $Key." }
        }
        [pscustomobject]@{ KeyName = $Key; Data = $Value }
    }
}

$Gpu = Get-T70DisplayDevice 'ACPI\HANA678E\0' 'maliwddm' ([guid]'{4d36e968-e325-11ce-bfc1-08002be10318}')
$Basic = Get-T70DisplayDevice 'ROOT\BasicDisplay\0000' 'BasicDisplay' ([guid]'{4d36e97d-e325-11ce-bfc1-08002be10318}')
if ($Gpu.ProblemCode -ne 0 -or $Basic.ProblemCode -ne 0) {
    throw 'The enabled simulated devices did not pass.'
}
$script:DeviceState['ACPI\HANA678E\0'].ProblemCode = 22
$Disabled = Get-T70DisplayDevice 'ACPI\HANA678E\0' 'maliwddm' ([guid]'{4d36e968-e325-11ce-bfc1-08002be10318}')
if ($Disabled.ProblemCode -ne 22) { throw 'A disabled Mali device was not recognized.' }
$script:DeviceState['ACPI\HANA678E\0'].ProblemCode = 0

$script:DeviceState['ROOT\BasicDisplay\0000'].ClassGuid = '{4d36e968-e325-11ce-bfc1-08002be10318}'
$RejectedClass = $false
try { Get-T70DisplayDevice 'ROOT\BasicDisplay\0000' 'BasicDisplay' ([guid]'{4d36e97d-e325-11ce-bfc1-08002be10318}') | Out-Null }
catch { $RejectedClass = $true }
if (-not $RejectedClass) { throw 'Basic Display accepted a Display class GUID.' }
$script:DeviceState['ROOT\BasicDisplay\0000'].ClassGuid = '4d36e97d-e325-11ce-bfc1-08002be10318'

$script:DeviceState['ROOT\BasicDisplay\0000'].Present = $false
$RejectedMissing = $false
try { Get-T70DisplayDevice 'ROOT\BasicDisplay\0000' 'BasicDisplay' ([guid]'{4d36e97d-e325-11ce-bfc1-08002be10318}') | Out-Null }
catch { $RejectedMissing = $true }
if (-not $RejectedMissing) { throw 'A missing Basic Display device was accepted.' }

Write-Output 'T70 display fallback PnP class and problem-code mocks passed.'

# Compile the native SetupAPI declarations without calling Windows on the host.
$Source = $Ast.Find({
    param($Node)
    $Node -is [System.Management.Automation.Language.StringConstantExpressionAst] -and
        $Node.Value.Contains('public static class T70DisplayKey')
}, $true)
if (-not $Source) { throw 'Missing hardware-key helper.' }
Add-Type -TypeDefinition $Source.Value
$Function = $Ast.Find({
    param($Node)
    $Node -is [System.Management.Automation.Language.FunctionDefinitionAst] -and
        $Node.Name -eq 'Set-T70ScanOut'
}, $true)
. ([scriptblock]::Create($Function.Extent.Text))

class MockScanKey {
    [hashtable] $Values = @{}
    [bool] $FailWrite
    [object] GetValue([string]$Name) { return $this.Values[$Name] }
    [object] GetValue([string]$Name, [object]$Default) {
        if ($this.Values.ContainsKey($Name)) { return $this.Values[$Name] }
        return $Default
    }
    [void] SetValue([string]$Name, [int]$Data, [string]$Kind) {
        if ($Kind -ne 'DWord') { throw 'Wrong data type.' }
        if ($this.FailWrite -and $Name -eq 'ScanOut') { throw 'Simulated interruption.' }
        $this.Values[$Name] = $Data
    }
    [void] DeleteValue([string]$Name) { $this.Values.Remove($Name) }
    [void] Flush() {}
}
$SavedName = 'T70ProPreviousScanOutV1'
foreach ($Was in @(-1, 1, 2)) {
    $Key = [MockScanKey]::new()
    if ($Was -gt 0) { $Key.Values.ScanOut = $Was }
    $Key.Values.DirectFlip = 1
    $Key.FailWrite = $true
    $Rejected = $false
    try { Set-T70ScanOut $Key $false | Out-Null } catch { $Rejected = $true }
    if (-not $Rejected -or $Key.Values[$SavedName] -ne $Was) { throw 'Lost original setting.' }
    $Key.FailWrite = $false
    Set-T70ScanOut $Key $false | Out-Null
    Set-T70ScanOut $Key $false | Out-Null
    if ($Key.Values.ScanOut -ne 0 -or $Key.Values[$SavedName] -ne $Was) { throw 'Repeat changed backup.' }
    Set-T70ScanOut $Key $true | Out-Null
    if ($Key.Values.ContainsKey($SavedName) -or $Key.GetValue('ScanOut', -1) -ne $Was -or
        ($Was -eq -1 -and $Key.Values.ContainsKey('ScanOut')) -or $Key.Values.DirectFlip -ne 1) {
        throw 'Wrong restored state.'
    }
}
$Key = [MockScanKey]::new()
$Key.Values.ScanOut = 0
Set-T70ScanOut $Key $false | Out-Null
if ($Key.Values.ContainsKey($SavedName)) { throw 'Took ownership of an existing override.' }
foreach ($Bad in @(@{ScanOut=0}, @{ScanOut=1; T70ProPreviousScanOutV1=2},
                   @{ScanOut=0; T70ProPreviousScanOutV1=3}, @{ScanOut='1'; T70ProPreviousScanOutV1=1})) {
    $Key.Values = $Bad
    $Rejected = $false
    try { Set-T70ScanOut $Key $true | Out-Null } catch { $Rejected = $true }
    if (-not $Rejected) { throw 'Accepted an unexpected restore state.' }
}
Write-Output 'Copy mode, preserved settings, interruption recovery and restore guards passed.'
