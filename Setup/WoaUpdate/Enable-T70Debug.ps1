# SPDX-License-Identifier: BSD-2-Clause-Patent
# Configure the Global Logger for the next boot.
# The registry values are saved first so Disable-T70Debug.ps1 can restore them.
#requires -Version 5.1
#requires -RunAsAdministrator
[CmdletBinding()]
param([switch]$Watchdog)
$ErrorActionPreference = 'Stop'

$GlobalPath = 'SYSTEM\CurrentControlSet\Control\WMI\GlobalLogger'
$FilterPath = 'SYSTEM\CurrentControlSet\Control\Session Manager\Debug Print Filter'
$GlobalNames = @('Start', 'EnableKernelFlags', 'FileName', 'LogFileMode', 'MaxFileSize',
                 'FileMax', 'BufferSize', 'MinimumBuffers', 'MaximumBuffers', 'FlushTimer')
$FilterNames = @('IHVDRIVER', 'IHVNETWORK', 'IHVVIDEO', 'IHVAUDIO', 'IHVSTREAMING', 'IHVBUS')
$StateDirectory = Join-Path $env:ProgramData 'T70Pro\DebugTrace'
$BackupFile = Join-Path $StateDirectory 'RegistryBefore.json'
# Start from the original values: the kernel flags, file and buffers of an
# earlier -Watchdog run do not stay in a plain trace.
if (Test-Path -LiteralPath $BackupFile) { & (Join-Path $PSScriptRoot 'Disable-T70Debug.ps1') }
New-Item -ItemType Directory -Path $StateDirectory -Force | Out-Null

function Get-KeySnapshot([string]$Path, [string[]]$Names) {
    $Key = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey($Path, $false)
    $Existed = $null -ne $Key
    $Values = @()
    foreach ($Name in $Names) {
        $Present = $false
        if ($Existed) {
            $Present = $Key.GetValueNames() -contains $Name
        }
        $Kind = $null
        $Value = $null
        if ($Present) {
            $Kind = $Key.GetValueKind($Name).ToString()
            $Value = $Key.GetValue($Name, $null, [Microsoft.Win32.RegistryValueOptions]::DoNotExpandEnvironmentNames)
        }
        $Values += [pscustomobject]@{ Name = $Name; Present = $Present; Kind = $Kind; Value = $Value }
    }
    if ($Key) { $Key.Close() }
    return [pscustomobject]@{ Path = $Path; KeyExisted = $Existed; Values = $Values }
}

$Snapshot = [pscustomobject]@{ Keys = @(
    (Get-KeySnapshot $GlobalPath $GlobalNames),
    (Get-KeySnapshot $FilterPath $FilterNames)
) }
$Snapshot | ConvertTo-Json -Depth 8 | Set-Content -LiteralPath $BackupFile -Encoding UTF8

$LogDirectory = Join-Path $env:SystemRoot 'System32\LogFiles\WMI'
New-Item -ItemType Directory -Path $LogDirectory -Force | Out-Null
$Global = [Microsoft.Win32.Registry]::LocalMachine.CreateSubKey($GlobalPath)
$OldFlags = $Global.GetValue('EnableKernelFlags', $null,
    [Microsoft.Win32.RegistryValueOptions]::DoNotExpandEnvironmentNames)
if ($null -eq $OldFlags) {
    $Flags = [byte[]]::new(4)
} elseif ($OldFlags -is [byte[]]) {
    $Flags = [byte[]]$OldFlags.Clone()
    if ($Flags.Length -lt 4) {
        $Expanded = [byte[]]::new(4)
        [Array]::Copy($Flags, $Expanded, $Flags.Length)
        $Flags = $Expanded
    }
} elseif ($OldFlags -is [int] -or $OldFlags -is [long]) {
    $Flags = [BitConverter]::GetBytes([uint32]$OldFlags)
} else {
    throw 'GlobalLogger EnableKernelFlags has an unsupported registry type.'
}
# EVENT_TRACE_PROPERTIES_V2.EnableFlags in evntrace.h.
$KernelFlags = [uint32]0x00040000 # DbgPrint
if ($Watchdog) {
    # Registry, ReadyThread, disk I/O and I/O init, ISR, DPC, CSwitch,
    # image load, thread and process. These share the debug trace clock.
    $KernelFlags = $KernelFlags -bor [uint32]0x00020D77
}
$Mask = [BitConverter]::ToUInt32($Flags, 0) -bor $KernelFlags
[Array]::Copy([BitConverter]::GetBytes($Mask), 0, $Flags, 0, 4)
$TraceName = if ($Watchdog) { 'T70Pro-Watchdog.etl' } else { 'T70Pro-Debug.etl' }
if ($Watchdog -or [string]::IsNullOrWhiteSpace([string]$Global.GetValue('FileName', $null))) {
    $Global.SetValue('FileName', (Join-Path $LogDirectory $TraceName),
        [Microsoft.Win32.RegistryValueKind]::String)
}
$LogMode = $Global.GetValue('LogFileMode', $null)
if ($Watchdog -or $null -eq $LogMode -or [int]$LogMode -eq 0) {
    $Global.SetValue('LogFileMode', 2, [Microsoft.Win32.RegistryValueKind]::DWord)
}
$MaxFileSize = if ($Watchdog) { 128 } else { 16 }
$BufferSize = if ($Watchdog) { 128 } else { 64 }
$MinimumBuffers = if ($Watchdog) { 32 } else { 16 }
$MaximumBuffers = if ($Watchdog) { 128 } else { 32 }
foreach ($Setting in @(
    @{ Name = 'MaxFileSize'; Value = $MaxFileSize },
    @{ Name = 'FileMax'; Value = 2 },
    @{ Name = 'BufferSize'; Value = $BufferSize },
    @{ Name = 'MinimumBuffers'; Value = $MinimumBuffers },
    @{ Name = 'MaximumBuffers'; Value = $MaximumBuffers },
    @{ Name = 'FlushTimer'; Value = 1 }
)) {
    if ($Watchdog -or $null -eq $Global.GetValue($Setting.Name, $null)) {
        $Global.SetValue($Setting.Name, [int]$Setting.Value, [Microsoft.Win32.RegistryValueKind]::DWord)
    }
}
$Global.SetValue('EnableKernelFlags', $Flags, [Microsoft.Win32.RegistryValueKind]::Binary)
$Global.SetValue('Start', 1, [Microsoft.Win32.RegistryValueKind]::DWord)
$Global.Close()

$Filter = [Microsoft.Win32.Registry]::LocalMachine.CreateSubKey($FilterPath)
foreach ($Name in $FilterNames) {
    $Filter.SetValue($Name, -1, [Microsoft.Win32.RegistryValueKind]::DWord)
}
$Filter.Close()
if ($Watchdog) {
    Write-Output 'Watchdog boot tracing enabled. Restart Windows and collect the trace after reproducing the delay.'
} else {
    Write-Output 'Verbose DbgPrint boot tracing enabled.'
}
