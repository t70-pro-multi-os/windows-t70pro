# SPDX-License-Identifier: BSD-2-Clause-Patent
$ErrorActionPreference = 'Stop'
$scheduleLock = $null
$locked = $false

try {
    $principal = New-Object Security.Principal.WindowsPrincipal(
        [Security.Principal.WindowsIdentity]::GetCurrent())
    if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
        Start-Process -FilePath (Join-Path $PSHOME 'powershell.exe') -Verb RunAs -ArgumentList (
            '-NoProfile -ExecutionPolicy Bypass -File "{0}"' -f $PSCommandPath)
        exit 0
    }
    if ($env:PROCESSOR_ARCHITECTURE -ne 'ARM64' -or
        (Test-Path 'HKLM:\SYSTEM\CurrentControlSet\Control\MiniNT')) {
        throw 'Start this file from the installed ARM64 Windows.'
    }

    $scheduleLock = New-Object Threading.Mutex($false, 'Global\T70DriverRecoverySchedule')
    try {
        $locked = $scheduleLock.WaitOne(0)
    } catch [Threading.AbandonedMutexException] {
        $locked = $true
    }
    if (-not $locked) { throw 'Driver recovery is already being scheduled.' }

    $helpers = Get-Content -LiteralPath (Join-Path $PSScriptRoot 'repair-sha256.txt')
    foreach ($name in @('boot.wim', 'boot.sdi', 'repair.tag', 'SetRepairBoot.cmd')) {
        $entry = @($helpers | Where-Object { $_ -match ('^[0-9a-f]{64}  ' + [regex]::Escape($name) + '$') })
        $source = Join-Path $PSScriptRoot $name
        if ($entry.Count -ne 1 -or (Get-FileHash -LiteralPath $source -Algorithm SHA256).Hash -ne $entry[0].Substring(0, 64)) {
            throw "Package checksum is invalid for $name."
        }
    }

    $folder = Join-Path "$($env:SystemDrive)\" 'T70DriverRecovery'
    $tag = Join-Path $PSScriptRoot 'repair.tag'
    $owner = Join-Path $folder 'owner.tag'
    $pending = Join-Path $folder 'pending.tag'
    $state = Join-Path $folder 'boot-entries.json'
    $bcd = Join-Path $env:SystemRoot 'System32\bcdedit.exe'
    $tagHash = (Get-FileHash -LiteralPath $tag -Algorithm SHA256).Hash
    if (Test-Path -LiteralPath $folder) {
        $attributes = (Get-Item -LiteralPath $folder -Force).Attributes
        if (($attributes -band [IO.FileAttributes]::ReparsePoint) -or
            -not (Test-Path -LiteralPath $owner -PathType Leaf) -or
            (Get-FileHash -LiteralPath $owner -Algorithm SHA256).Hash -ne $tagHash) {
            throw "The recovery folder already exists and is not owned by this installer."
        }
    } else {
        New-Item -ItemType Directory -Path $folder | Out-Null
        Copy-Item -LiteralPath $tag -Destination $owner
    }

    if (Test-Path -LiteralPath $state) {
        $previous = Get-Content -LiteralPath $state -Raw | ConvertFrom-Json
        $bootManager = (& $bcd /enum '{bootmgr}') -join "`n"
        if ($LASTEXITCODE -ne 0) { throw 'Could not read Windows Boot Manager.' }
        foreach ($field in @('loader', 'options')) {
            $oldId = [Guid]::Empty
            if (-not [Guid]::TryParseExact($previous.$field, 'B', [ref] $oldId)) {
                throw 'The previous recovery entry IDs are invalid.'
            }
            if ($bootManager.Contains($oldId.ToString('B'))) {
                throw 'The previous recovery boot is already scheduled. Restart to run it.'
            }
        }
        foreach ($field in @('loader', 'options')) {
            $oldId = ([Guid] $previous.$field).ToString('B')
            $title = if ($field -eq 'loader') { 'T70 Driver Recovery' } else { 'T70 Driver Recovery Ramdisk' }
            $entry = (& $bcd /enum $oldId) -join "`n"
            if ($LASTEXITCODE -eq 0) {
                if ($entry -notmatch ('(?m)\s+' + [regex]::Escape($title) + '[ \t]*$')) {
                    throw 'A previous boot entry has a different owner.'
                }
                & $bcd /delete $oldId | Out-Null
                if ($LASTEXITCODE -ne 0) { throw 'Could not remove the previous recovery entry.' }
            }
        }
    }

    foreach ($name in @('boot.wim', 'boot.sdi')) {
        $source = Join-Path $PSScriptRoot $name
        $destination = Join-Path $folder $name
        $staged = "$destination.new"
        if (Test-Path -LiteralPath $staged) { Remove-Item -LiteralPath $staged -Force }
        Copy-Item -LiteralPath $source -Destination $staged
        if ((Get-FileHash -LiteralPath $source -Algorithm SHA256).Hash -ne
            (Get-FileHash -LiteralPath $staged -Algorithm SHA256).Hash) {
            throw "Could not verify the staged $name."
        }
        Move-Item -LiteralPath $staged -Destination $destination -Force
    }

    $loader = [Guid]::NewGuid().ToString('B')
    $options = [Guid]::NewGuid().ToString('B')
    @{loader=$loader; options=$options} | ConvertTo-Json | Set-Content -LiteralPath $state -Encoding ASCII
    Remove-Item -LiteralPath (Join-Path $folder 'started.tag') -Force -ErrorAction SilentlyContinue
    Copy-Item -LiteralPath $tag -Destination $pending -Force
    & (Join-Path $PSScriptRoot 'SetRepairBoot.cmd') $env:SystemDrive $loader $options
    if ($LASTEXITCODE -ne 0) {
        Remove-Item -LiteralPath $pending -Force
        throw 'Windows Boot Manager did not accept the recovery entry.'
    }
    Write-Host 'The next restart runs the driver recovery once.'
    & "$env:SystemRoot\System32\shutdown.exe" /r /t 0
    if ($LASTEXITCODE -ne 0) {
        Write-Host 'The recovery is scheduled. Restart Windows to run it.'
        [void](Read-Host 'Press Enter to close')
    }
} catch {
    Write-Host $_.Exception.Message
    [void](Read-Host 'Press Enter to close')
    exit 1
} finally {
    if ($locked) { $scheduleLock.ReleaseMutex() }
    if ($null -ne $scheduleLock) { $scheduleLock.Dispose() }
}
