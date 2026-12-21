# SPDX-License-Identifier: BSD-2-Clause-Patent
# Restore the kernel debug logger and filters saved by Enable-T70Debug.ps1.
#requires -Version 5.1
#requires -RunAsAdministrator
$ErrorActionPreference = 'Stop'
$BackupFile = Join-Path $env:ProgramData 'T70Pro\DebugTrace\RegistryBefore.json'
if (-not (Test-Path -LiteralPath $BackupFile)) {
    throw 'No saved debug-trace settings were found; no registry values were changed.'
}

cmd.exe /d /c 'logman stop "NT Kernel Logger" -ets >nul 2>&1'
$Snapshot = Get-Content -LiteralPath $BackupFile -Raw | ConvertFrom-Json
$Root = [Microsoft.Win32.Registry]::LocalMachine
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
        $ParentPath = [string]$Section.Path.Substring(0, [string]$Section.Path.LastIndexOf('\'))
        $Leaf = [string]$Section.Path.Substring([string]$Section.Path.LastIndexOf('\') + 1)
        $Parent = $Root.OpenSubKey($ParentPath, $true)
        if ($Parent) { $Parent.DeleteSubKey($Leaf, $false); $Parent.Close() }
    }
}
Remove-Item -LiteralPath $BackupFile -Force
Write-Output 'The previous GlobalLogger and Debug Print Filter settings were restored.'

