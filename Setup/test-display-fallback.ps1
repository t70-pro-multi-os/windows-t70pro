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
