# SPDX-License-Identifier: BSD-2-Clause-Patent
# End boot tracing: stop the running session and restore the logger and filter
# values saved by Enable-T70Debug.ps1. The trace of an older set has no saved
# values; then only Start is cleared, which keeps the session from starting
# (MSDN "Configuring and Starting the Global Logger Session").
#requires -Version 5.1
[CmdletBinding()]
param()
$ErrorActionPreference = 'Stop'
$elevation = & (Join-Path $PSScriptRoot 'Start-T70Admin.ps1') -Tool Disable-T70Debug -IfNeeded @PSBoundParameters
if ($null -ne $elevation) { exit $elevation }
$BackupFile = Join-Path $env:ProgramData 'T70Pro\DebugTrace\RegistryBefore.json'
cmd.exe /d /c 'logman stop "NT Kernel Logger" -ets >nul 2>&1'
$Root = [Microsoft.Win32.Registry]::LocalMachine
if (-not (Test-Path -LiteralPath $BackupFile)) {
    $Global = $Root.OpenSubKey('SYSTEM\CurrentControlSet\Control\WMI\GlobalLogger', $true)
    $Enabled = $null -ne $Global -and $Global.GetValue('Start') -eq 1
    if ($Enabled) { $Global.SetValue('Start', 0, [Microsoft.Win32.RegistryValueKind]::DWord) }
    if ($Global) { $Global.Close() }
    if ($Enabled) { Write-Output 'Boot tracing was ended (GlobalLogger Start = 0). No saved settings exist, so the other logger values stay.' }
    else { Write-Output 'Boot tracing is not enabled; no registry values were changed.' }
    return
}
$Snapshot = Get-Content -LiteralPath $BackupFile -Raw | ConvertFrom-Json
foreach ($Section in $Snapshot.Keys) {
    $Key = $Root.OpenSubKey([string]$Section.Path, $true)
    if ($null -eq $Key -and $Section.KeyExisted) {
        $Key = $Root.CreateSubKey([string]$Section.Path)
    }
    if ($null -eq $Key) { continue }
    foreach ($Saved in $Section.Values) {
        if (-not $Saved.Present) {
            $Key.DeleteValue([string]$Saved.Name, $false)
            continue
        }
        $Kind = [Enum]::Parse([Microsoft.Win32.RegistryValueKind], [string]$Saved.Kind)
        $Value = $Saved.Value
        switch ([string]$Saved.Kind) {
            'Binary' { $Value = [byte[]]@($Value | ForEach-Object { [byte]$_ }) }
            'DWord' { $Value = [int]$Value }
            'QWord' { $Value = [long]$Value }
            'String' { $Value = [string]$Value }
            'ExpandString' { $Value = [string]$Value }
            'MultiString' { $Value = [string[]]@($Value) }
        }
        $Key.SetValue([string]$Saved.Name, $Value, $Kind)
    }
    $KeyIsEmpty = $Key.GetValueNames().Count -eq 0 -and $Key.GetSubKeyNames().Count -eq 0
    $Key.Close()
    if (-not $Section.KeyExisted -and $KeyIsEmpty) {
        $Path = [string]$Section.Path
        $Split = $Path.LastIndexOf('\')
        $Parent = $Root.OpenSubKey($Path.Substring(0, $Split), $true)
        if ($Parent) { $Parent.DeleteSubKey($Path.Substring($Split + 1), $false); $Parent.Close() }
    }
}
Remove-Item -LiteralPath $BackupFile -Force
Write-Output 'The previous GlobalLogger and Debug Print Filter settings were restored.'
