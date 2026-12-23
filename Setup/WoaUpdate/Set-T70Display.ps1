# SPDX-License-Identifier: BSD-2-Clause-Patent
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [ValidateSet('Basic', 'Restore', 'Copy', 'RestoreCopy')]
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


# Use the same hardware key as maliwddm's MwSetting (PLUGPLAY_REGKEY_DEVICE).
# SetupDiOpenDevRegKey opens an existing key for this exact instance.
function Open-T70DisplayKey {
    if (-not ('T70DisplayKey' -as [type])) {
        Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.Runtime.InteropServices;
using Microsoft.Win32;
using Microsoft.Win32.SafeHandles;
public static class T70DisplayKey {
    [StructLayout(LayoutKind.Sequential)]
    struct DeviceInfo { public int Size; public Guid ClassGuid; public int DevInst; public IntPtr Reserved; }

    [DllImport("setupapi.dll", SetLastError=true)]
    static extern IntPtr SetupDiCreateDeviceInfoList(IntPtr cls, IntPtr parent);
    [DllImport("setupapi.dll", CharSet=CharSet.Unicode, SetLastError=true)]
    static extern bool SetupDiOpenDeviceInfo(IntPtr list, string id, IntPtr parent, int flags, ref DeviceInfo info);
    [DllImport("setupapi.dll", SetLastError=true)]
    static extern IntPtr SetupDiOpenDevRegKey(IntPtr list, ref DeviceInfo info, int scope, int profile, int kind, int access);
    [DllImport("setupapi.dll")]
    static extern bool SetupDiDestroyDeviceInfoList(IntPtr list);

    public static RegistryKey Open(string id) {
        IntPtr invalid = new IntPtr(-1);
        IntPtr list = SetupDiCreateDeviceInfoList(IntPtr.Zero, IntPtr.Zero);
        if (list == invalid) throw new Win32Exception(Marshal.GetLastWin32Error());
        try {
            DeviceInfo info = new DeviceInfo();
            info.Size = Marshal.SizeOf(typeof(DeviceInfo));
            if (!SetupDiOpenDeviceInfo(list, id, IntPtr.Zero, 0, ref info))
                throw new Win32Exception(Marshal.GetLastWin32Error());
            // DICS_FLAG_GLOBAL, DIREG_DEV, KEY_QUERY_VALUE | KEY_SET_VALUE | KEY_ENUMERATE_SUB_KEYS.
            IntPtr h = SetupDiOpenDevRegKey(list, ref info, 1, 0, 1, 0x0b);
            if (h == invalid) throw new Win32Exception(Marshal.GetLastWin32Error());
            SafeRegistryHandle key = new SafeRegistryHandle(h, true);
            try { return RegistryKey.FromHandle(key); }
            catch { key.Dispose(); throw; }
        } finally { SetupDiDestroyDeviceInfoList(list); }
    }
}
'@
    }
    return [T70DisplayKey]::Open($GpuInstanceId)
}

# One change only. Preserve absence separately from an explicit ScanOut=1.
# Save before changing anything so an interrupted operation can be resumed.
function Set-T70ScanOut($Key, [bool]$Restore) {
    $Backup = 'T70ProPreviousScanOutV1'
    $Saved = $Key.GetValue($Backup)
    $Current = $Key.GetValue('ScanOut')
    if ($null -ne $Current -and ($Current -isnot [int] -or $Current -notin @(0, 1, 2))) {
        throw 'Unknown ScanOut setting. No change made.'
    }
    if ($null -ne $Saved -and ($Saved -isnot [int] -or $Saved -notin @(-1, 1, 2))) {
        throw 'Unknown saved display setting. No change made.'
    }
    $Previous = if ($null -eq $Current) { -1 } else { $Current }
    if ($Restore) {
        if ($null -eq $Saved) { throw 'This helper has no previous setting to restore.' }
        if ($Previous -ne 0 -and $Previous -ne $Saved) {
            throw 'The setting was changed separately. No change made.'
        }
        if ($Previous -eq 0) {
            if ($Saved -eq -1) { $Key.DeleteValue('ScanOut') }
            else { $Key.SetValue('ScanOut', $Saved, 'DWord') }
        }
        if ($Key.GetValue('ScanOut', -1) -ne $Saved) { throw 'Could not verify restore. The backup was kept.' }
        $Key.DeleteValue($Backup)
        $Key.Flush()
        Write-Output 'Previous scan-out setting restored. Restart the computer.'
        return
    }
    if ($Previous -eq 0) {
        Write-Output 'Copy mode is already selected. No change made.'
        return
    }
    if ($null -eq $Saved) {
        $Key.SetValue($Backup, $Previous, 'DWord')
        $Key.Flush()
        if ($Key.GetValue($Backup) -ne $Previous) { throw 'Could not verify the saved setting.' }
    } elseif ($Saved -ne $Previous) {
        throw 'The setting was changed separately. No change made.'
    }
    $Key.SetValue('ScanOut', 0, 'DWord')
    $Key.Flush()
    if ($Key.GetValue('ScanOut') -ne 0) { throw 'Could not verify copy mode. The backup was kept.' }
    Write-Output 'Mali framebuffer copy selected. Restart the computer. Restore-T70ScanOut.cmd undoes this change.'
}

if ($Mode -in @('Copy', 'RestoreCopy')) {
    $Gpu = Get-T70DisplayDevice $GpuInstanceId 'maliwddm' $GpuClassGuid
    if ($Mode -eq 'Copy' -and $Gpu.ProblemCode -ne 0) {
        throw "Mali device problem code $($Gpu.ProblemCode). No change made."
    }
    $Key = Open-T70DisplayKey
    try {
        if ($Mode -eq 'Copy') {
            $Trace = $Key.OpenSubKey('maliwddm')
            if ($null -eq $Trace) { throw 'No Mali start record on this device. No change made.' }
            try {
                $Start = $Trace.GetValue('ScanOutAtStart')
                if ($Start -isnot [int]) { throw 'No recorded scan-out mode. No change made.' }
                Write-Output ("Last recorded scan-out mode {0} (0 means copy)." -f ($Start -band 255))
            } finally { $Trace.Dispose() }
        }
        Set-T70ScanOut $Key ($Mode -eq 'RestoreCopy')
    } finally { $Key.Dispose() }
    exit 0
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
