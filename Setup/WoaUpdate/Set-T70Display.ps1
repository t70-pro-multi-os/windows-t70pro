# SPDX-License-Identifier: BSD-2-Clause-Patent
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [ValidateSet('Basic', 'Restore')]
    [string]$Mode
)

$ErrorActionPreference = 'Stop'
$GpuInstanceId = 'ACPI\HANA678E\0'
$GpuClassGuid = '{4d36e968-e325-11ce-bfc1-08002be10318}'
$BasicInstanceId = 'ROOT\BasicDisplay\0000'
$BasicClassGuid = '{4d36e97d-e325-11ce-bfc1-08002be10318}'
$MarkerDirectory = Join-Path $env:ProgramData 'T70Pro'
$MarkerPath = Join-Path $MarkerDirectory 'BasicDisplay-HANA678E.txt'
$PnpUtil = Join-Path $env:SystemRoot 'System32\pnputil.exe'

$Identity = [Security.Principal.WindowsIdentity]::GetCurrent()
$Principal = New-Object Security.Principal.WindowsPrincipal($Identity)
if (-not $Principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw 'Run this command as administrator.'
}

$Build = (Get-ItemProperty -LiteralPath 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion' -Name CurrentBuildNumber).CurrentBuildNumber
if ([int]$Build -lt 19041) {
    throw 'PnPUtil device enable and disable requires Windows 10 version 2004 or newer.'
}
if (-not (Test-Path -LiteralPath $PnpUtil -PathType Leaf)) {
    throw 'The Windows PnPUtil executable was not found.'
}

function Get-T70DisplayDevice([string]$InstanceId, [string]$Service, [guid]$ClassGuid) {
    $Devices = @(Get-PnpDevice -InstanceId $InstanceId -PresentOnly -ErrorAction Stop)
    if ($Devices.Count -ne 1) {
        throw "Expected one present device instance for $InstanceId, found $($Devices.Count)."
    }
    $Device = $Devices[0]
    $Properties = @{}
    foreach ($Property in @(Get-PnpDeviceProperty -InstanceId $InstanceId -KeyName @('DEVPKEY_Device_Service', 'DEVPKEY_Device_ClassGuid') -ErrorAction Stop)) {
        $Properties[$Property.KeyName] = $Property.Data
    }
    $DeviceService = [string]$Properties['DEVPKEY_Device_Service']
    $DeviceClassGuid = [guid]$Properties['DEVPKEY_Device_ClassGuid']
    if ($DeviceService -ine $Service -or $DeviceClassGuid -ne $ClassGuid) {
        throw "Device $InstanceId does not have the expected service and class GUID."
    }
    if ($null -eq $Device.ConfigManagerErrorCode) {
        throw "Windows did not return the problem code for $InstanceId."
    }
    return [pscustomobject]@{
        InstanceId = $InstanceId
        ProblemCode = [int]$Device.ConfigManagerErrorCode
    }
}

if ($Mode -eq 'Basic') {
    if (Test-Path -LiteralPath $MarkerPath) {
        throw 'This command already disabled the GPU. Use Restore-T70Gpu.cmd to undo it.'
    }

    $Gpu = Get-T70DisplayDevice $GpuInstanceId 'maliwddm' $GpuClassGuid
    if ($Gpu.ProblemCode -eq 22) {
        Write-Output 'The Mali display device is already disabled. This command made no change.'
        exit 0
    }
    if ($Gpu.ProblemCode -ne 0) {
        throw "The Mali display device has existing problem code $($Gpu.ProblemCode). No change was made."
    }

    $BasicDisplay = Get-T70DisplayDevice $BasicInstanceId 'BasicDisplay' $BasicClassGuid
    if ($BasicDisplay.ProblemCode -ne 0) {
        throw "Windows Basic Display has problem code $($BasicDisplay.ProblemCode). No change was made."
    }

    New-Item -ItemType Directory -Path $MarkerDirectory -Force | Out-Null
    Set-Content -LiteralPath $MarkerPath -Value $GpuInstanceId -Encoding ASCII -NoNewline
    & $PnpUtil /disable-device $GpuInstanceId
    $ExitCode = $LASTEXITCODE
    if ($ExitCode -notin @(0, 3010)) {
        Remove-Item -LiteralPath $MarkerPath -Force
        throw "PnPUtil could not disable the Mali display device. Exit code $ExitCode."
    }

    if ($ExitCode -eq 0) {
        $Disabled = Get-T70DisplayDevice $GpuInstanceId 'maliwddm' $GpuClassGuid
        if ($Disabled.ProblemCode -ne 22) {
            throw "PnPUtil returned success but the Mali display device is not disabled. Problem code $($Disabled.ProblemCode)."
        }
    }
    Write-Output 'The Mali display device is disabled. Restart Windows to use its Basic Display fallback.'
    if ($ExitCode -eq 3010) {
        Write-Output 'Windows reported that a restart is required to complete the change.'
    }
    exit 0
}

if (-not (Test-Path -LiteralPath $MarkerPath -PathType Leaf)) {
    throw 'This helper has no recorded GPU disable to undo. No change was made.'
}
$RecordedInstance = (Get-Content -LiteralPath $MarkerPath -Raw -Encoding ASCII).Trim()
if ($RecordedInstance -cne $GpuInstanceId) {
    throw 'The saved display state does not match this device. No change was made.'
}
$Gpu = Get-T70DisplayDevice $GpuInstanceId 'maliwddm' $GpuClassGuid
if ($Gpu.ProblemCode -eq 0) {
    Remove-Item -LiteralPath $MarkerPath -Force
    Write-Output 'The Mali display device is already enabled. No change was made.'
    exit 0
}
if ($Gpu.ProblemCode -ne 22) {
    throw "The Mali display device has existing problem code $($Gpu.ProblemCode). No change was made."
}

& $PnpUtil /enable-device $GpuInstanceId
$ExitCode = $LASTEXITCODE
if ($ExitCode -notin @(0, 3010)) {
    throw "PnPUtil could not enable the Mali display device. Exit code $ExitCode."
}
if ($ExitCode -eq 0) {
    $Enabled = Get-T70DisplayDevice $GpuInstanceId 'maliwddm' $GpuClassGuid
    if ($Enabled.ProblemCode -ne 0) {
        throw "PnPUtil returned success but the Mali display device is not enabled. Problem code $($Enabled.ProblemCode)."
    }
}
if ($ExitCode -eq 3010) {
    Write-Output 'Windows reported that a restart is required to complete the change.'
    Write-Output 'After restart, run Restore-T70Gpu.cmd again to verify and clear the saved state.'
    exit 0
}
Remove-Item -LiteralPath $MarkerPath -Force
Write-Output 'The Mali display device is enabled. Restart Windows to use the installed Mali driver.'
