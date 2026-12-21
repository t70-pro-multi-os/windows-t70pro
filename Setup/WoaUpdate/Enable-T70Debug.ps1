# SPDX-License-Identifier: BSD-2-Clause-Patent
# Enable the documented Global Logger DbgPrint ETW flag for the next boot.
# Registry values are saved once so Disable-T70Debug.ps1 can restore them.
#requires -Version 5.1
#requires -RunAsAdministrator
$ErrorActionPreference = 'Stop'

$GlobalPath = 'SYSTEM\CurrentControlSet\Control\WMI\GlobalLogger'
$FilterPath = 'SYSTEM\CurrentControlSet\Control\Session Manager\Debug Print Filter'
$GlobalNames = @('Start', 'EnableKernelFlags', 'FileName', 'LogFileMode', 'MaxFileSize',
                 'FileMax', 'BufferSize', 'MinimumBuffers', 'MaximumBuffers', 'FlushTimer')
$FilterNames = @('IHVDRIVER', 'IHVNETWORK', 'IHVVIDEO', 'IHVAUDIO', 'IHVSTREAMING', 'IHVBUS')
$StateDirectory = Join-Path $env:ProgramData 'T70Pro\DebugTrace'
$BackupFile = Join-Path $StateDirectory 'RegistryBefore.json'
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

if (-not (Test-Path -LiteralPath $BackupFile)) {
    $Snapshot = [pscustomobject]@{ Keys = @(
        (Get-KeySnapshot $GlobalPath $GlobalNames),
        (Get-KeySnapshot $FilterPath $FilterNames)
    ) }
    $Snapshot | ConvertTo-Json -Depth 8 | Set-Content -LiteralPath $BackupFile -Encoding UTF8
}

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
$Mask = [BitConverter]::ToUInt32($Flags, 0) -bor [uint32]0x00040000
[Array]::Copy([BitConverter]::GetBytes($Mask), 0, $Flags, 0, 4)
$Global.SetValue('Start', 1, [Microsoft.Win32.RegistryValueKind]::DWord)
$Global.SetValue('EnableKernelFlags', $Flags, [Microsoft.Win32.RegistryValueKind]::Binary)
if ([string]::IsNullOrWhiteSpace([string]$Global.GetValue('FileName', $null))) {
    $Global.SetValue('FileName', (Join-Path $LogDirectory 'T70Pro-Debug.etl'),
        [Microsoft.Win32.RegistryValueKind]::String)
}
$LogMode = $Global.GetValue('LogFileMode', $null)
if ($null -eq $LogMode -or [int]$LogMode -eq 0) {
    $Global.SetValue('LogFileMode', 2, [Microsoft.Win32.RegistryValueKind]::DWord)
}
foreach ($Setting in @(
    @{ Name = 'MaxFileSize'; Value = 16 },
    @{ Name = 'FileMax'; Value = 2 },
    @{ Name = 'BufferSize'; Value = 64 },
    @{ Name = 'MinimumBuffers'; Value = 16 },
    @{ Name = 'MaximumBuffers'; Value = 32 },
    @{ Name = 'FlushTimer'; Value = 1 }
)) {
    if ($null -eq $Global.GetValue($Setting.Name, $null)) {
        $Global.SetValue($Setting.Name, [int]$Setting.Value, [Microsoft.Win32.RegistryValueKind]::DWord)
    }
}
$Global.Close()

$Filter = [Microsoft.Win32.Registry]::LocalMachine.CreateSubKey($FilterPath)
foreach ($Name in $FilterNames) {
    $Filter.SetValue($Name, -1, [Microsoft.Win32.RegistryValueKind]::DWord)
}
$Filter.Close()
Write-Output 'Verbose DbgPrint ETW capture is enabled for the next boot; existing GlobalLogger file settings are preserved.'

