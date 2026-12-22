# SPDX-License-Identifier: BSD-2-Clause-Patent
# Driver Verifier and the WDF verifier for the tablet's own drivers.
#
#   verifier.ps1 arm [-Profile first|pool|lowres] [-BootMode persistent|resetonbootfail|oneboot]
#   verifier.ps1 stats [-Out FOLDER]
#   verifier.ps1 disarm
#
# verifier-plan.json beside this file names the driver images, the groups and the flags:
#   first   every driver, the standard flags 0x209BB: special pool 0x1, forced IRQL checks 0x2, pool
#           tracking 0x8, I/O verification 0x10, deadlock detection 0x20, DMA checks 0x80, security
#           checks 0x100, miscellaneous checks 0x800, DDI compliance 0x20000
#   pool    the same flags for the audio and network drivers only. Driver Verifier has one flag set
#           for all verified drivers, so the special pool cannot be given to single drivers; when
#           "stats" of a "first" run shows allocations outside the special pool, this profile gives
#           the whole special pool to these drivers
#   lowres  first plus randomized low resources 0x4, not for a first run
# Every service of these drivers also gets the framework verifier values of the plan
# (Services\<name>\Parameters\Wdf, for UMDF below Windows NT\CurrentVersion\WUDF\Services).
# arm and disarm take effect at the next start. Run elevated.
param(
    [Parameter(Mandatory = $true, Position = 0)][ValidateSet('arm', 'stats', 'disarm')][string]$Action,
    [string]$Profile = 'first',
    [ValidateSet('persistent', 'resetonbootfail', 'oneboot')][string]$BootMode = 'persistent',
    [string]$Plan,
    [string]$Out = '.'
)
$ErrorActionPreference = 'Stop'
# Not a default of the parameter: $PSScriptRoot is still empty there in Windows PowerShell 5.1.
if (-not $Plan) { $Plan = Join-Path (Split-Path -Parent $MyInvocation.MyCommand.Path) 'verifier-plan.json' }
$spec = Get-Content -Raw -LiteralPath $Plan | ConvertFrom-Json
$memory = 'HKLM:\SYSTEM\CurrentControlSet\Control\Session Manager\Memory Management'
$kernelServices = 'HKLM:\SYSTEM\CurrentControlSet\Services'
$userServices = 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion\WUDF\Services'

function Test-Name([string]$Name, $Patterns) {
    foreach ($pattern in $Patterns) { if ($Name -like $pattern) { return $true } }
    return $false
}

# Every service of ours: name, image file, and the key of its WDF parameters. Windows does not make
# that key for every KMDF driver, so arm makes it; its values mean nothing to a driver without WDF.
function Get-Service-List {
    foreach ($key in Get-ChildItem $kernelServices) {
        $image = (Get-ItemProperty -LiteralPath $key.PSPath -Name ImagePath -ErrorAction SilentlyContinue).ImagePath
        if (-not $image) { continue }
        $file = Split-Path -Leaf ($image -replace '"', '')
        if (-not (Test-Name $file $spec.drivers)) { continue }
        [pscustomobject]@{ Service = $key.PSChildName; Image = $file; Kind = 'kernel'; Wdf = (Join-Path $key.PSPath 'Parameters\Wdf') }
    }
    if (Test-Path $userServices) {
        foreach ($key in Get-ChildItem $userServices) {
            $image = (Get-ItemProperty -LiteralPath $key.PSPath -Name ImagePath -ErrorAction SilentlyContinue).ImagePath
            if ($image -and (Test-Name (Split-Path -Leaf $image) $spec.userDrivers)) {
                [pscustomobject]@{ Service = $key.PSChildName; Image = (Split-Path -Leaf $image); Kind = 'user'
                    Wdf = (Join-Path $key.PSPath 'Parameters\Wdf') }
            }
        }
    }
}

function Get-Framework-State($Service) {
    $state = [ordered]@{}
    if (Test-Path -LiteralPath $Service.Wdf) {
        $values = Get-ItemProperty -LiteralPath $Service.Wdf
        foreach ($name in $spec.frameworkVerifier.PSObject.Properties.Name) {
            if ($null -ne $values.$name) { $state[$name] = $values.$name }
        }
    }
    $state
}

function Get-Text([string[]]$Arguments) {
    $ErrorActionPreference = 'Continue'
    (& verifier.exe @Arguments 2>&1 | Out-String)
}

function Read-Query {
    # "verifier /query" is written in the display language, so its numbers are taken by position:
    # the summary has these eleven counters in this order, every driver its name with loads and
    # unloads, four (nonpaged/paged) pairs and two contiguous-memory numbers.
    $summary = 'RaiseIrqls', 'AcquireSpinLocks', 'SynchronizeExecutions', 'Trims', 'AllocationsAttempted', 'AllocationsSucceeded',
        'AllocationsSucceededSpecialPool', 'AllocationsWithNoTag', 'UnTrackedPool', 'AllocationsFailed', 'AllocationsFailedDeliberately'
    $pairs = 'CurrentPoolAllocations', 'CurrentPoolBytes', 'PeakPoolAllocations', 'PeakPoolBytes'
    $text = Get-Text '/query'
    $result = [ordered]@{ active = $false; flags = $null; counters = [ordered]@{}; drivers = @() }
    $driver = $null
    $numbers = @()
    foreach ($line in $text -split "`r?`n") {
        if ($line -match '^\s*[^:(]+:\s*(\S+\.(?:sys|dll))\s*\(\D*(\d+)\D+(\d+)\)\s*$') {
            $driver = [ordered]@{ image = $Matches[1]; loads = [int]$Matches[2]; unloads = [int]$Matches[3] }
            $result.drivers += $driver
            $seen = 0
        } elseif ($driver -and $line -match '\(\s*(\d+)\s*/\s*(\d+)\s*\)\s*$' -and $seen -lt $pairs.Count) {
            $driver['NonPaged' + $pairs[$seen]] = [uint64]$Matches[1]
            $driver['Paged' + $pairs[$seen]] = [uint64]$Matches[2]
            $seen++
        } elseif ($driver -and $line -match '^\s*[^:(]+:\s*(\d+)\s*$') {
            $driver[$(if ($driver.Contains('ContiguousBytes')) { 'PeakContiguousBytes' } else { 'ContiguousBytes' })] = [uint64]$Matches[1]
        } elseif ($line -match '^\s*[^:(]+:\s*(\d+)\s*$') {
            $numbers += [uint64]$Matches[1]
        } elseif (-not $result.flags -and $line -match '^[^\[]*:\s*(0x[0-9a-fA-F]{8})\s*$') {
            $result.flags = $Matches[1]
        }
    }
    if ($numbers.Count -eq $summary.Count) {
        for ($i = 0; $i -lt $summary.Count; $i++) { $result.counters[$summary[$i]] = $numbers[$i] }
    } elseif ($numbers.Count) {
        $result.counters.unnamed = $numbers
    }
    $result.active = [bool]($result.drivers.Count -or $numbers.Count)
    $result.text = $text
    $result
}

$ours = @(Get-Service-List)
switch ($Action) {
    'arm' {
        $chosen = $spec.profiles.$Profile
        if (-not $chosen) { throw "profile '$Profile' is not in $Plan" }
        $images = @($ours | Where-Object { $_.Kind -eq 'kernel' } | ForEach-Object { $_.Image })
        $images += @(Get-ChildItem (Join-Path $env:SystemRoot 'System32\drivers') -File |
            Where-Object { Test-Name $_.Name $spec.drivers } | ForEach-Object { $_.Name })
        if ($chosen.groups.Count) {
            $wanted = @($chosen.groups | ForEach-Object { $spec.groups.$_ })
            $images = @($images | Where-Object { Test-Name $_ $wanted })
        }
        $images = @($images | Sort-Object -Unique)
        if (-not $images.Count) { throw 'none of the drivers of the plan is installed' }
        & verifier.exe /bootmode $BootMode /flags $chosen.flags /driver @images | Out-Host
        if ($LASTEXITCODE -notin 0, 2) { throw "verifier.exe failed with exit code $LASTEXITCODE" }
        foreach ($service in $ours) {
            if (-not (Test-Path -LiteralPath $service.Wdf)) { New-Item -Path $service.Wdf -Force | Out-Null }
            foreach ($value in $spec.frameworkVerifier.PSObject.Properties) {
                if ($value.Value -is [array]) {
                    New-ItemProperty -LiteralPath $service.Wdf -Name $value.Name -PropertyType MultiString -Value ([string[]]$value.Value) -Force | Out-Null
                } else {
                    New-ItemProperty -LiteralPath $service.Wdf -Name $value.Name -PropertyType DWord -Value ([int]$value.Value) -Force | Out-Null
                }
            }
        }
        "armed profile $Profile, flags $($chosen.flags), $($images.Count) images: $($images -join ' ')"
        "framework verifier: $(@($ours | ForEach-Object { $_.Service }) -join ' ')"
        'restart Windows to start verification'
    }
    'disarm' {
        & verifier.exe /reset | Out-Host
        if ($LASTEXITCODE -notin 0, 2) { throw "verifier.exe failed with exit code $LASTEXITCODE" }
        foreach ($service in $ours | Where-Object { Test-Path -LiteralPath $_.Wdf }) {
            foreach ($name in $spec.frameworkVerifier.PSObject.Properties.Name) {
                Remove-ItemProperty -LiteralPath $service.Wdf -Name $name -ErrorAction SilentlyContinue
            }
        }
        'disarmed, restart Windows'
    }
    'stats' {
        $query = Read-Query
        $settings = Get-ItemProperty -LiteralPath $memory
        $loaded = @(Get-CimInstance Win32_SystemDriver | Where-Object { $_.State -eq 'Running' } | ForEach-Object { $_.Name })
        $verified = @($query.drivers | ForEach-Object { $_.image.ToLower() })
        $succeeded = [double]$query.counters.AllocationsSucceeded
        $report = [ordered]@{
            time = (Get-Date).ToUniversalTime().ToString('o')
            bootTime = (Get-CimInstance Win32_OperatingSystem).LastBootUpTime.ToUniversalTime().ToString('o')
            active = $query.active
            nextBoot = [ordered]@{ drivers = $settings.VerifyDrivers; flags = $(if ($null -ne $settings.VerifyDriverLevel) { '0x{0:X8}' -f [int]$settings.VerifyDriverLevel }) }
            counters = $query.counters
            flags = $query.flags
            specialPoolShare = $(if ($succeeded) { [math]::Round($query.counters.AllocationsSucceededSpecialPool / $succeeded, 4) } else { $null })
            drivers = $query.drivers
            services = @($ours | ForEach-Object {
                [ordered]@{ service = $_.Service; image = $_.Image; kind = $_.Kind; running = ($loaded -contains $_.Service)
                    verified = ($verified -contains $_.Image.ToLower()); framework = (Get-Framework-State $_) } })
            hostCrashes = @(Get-WinEvent -FilterHashtable @{ LogName = 'System'; ProviderName = 'Microsoft-Windows-DriverFrameworks-UserMode'; Id = 10110, 10111 } -ErrorAction SilentlyContinue |
                ForEach-Object { [ordered]@{ time = $_.TimeCreated.ToUniversalTime().ToString('o'); id = $_.Id; text = $_.Message } })
            query = $query.text
            querySettings = Get-Text '/querysettings'
        }
        New-Item -ItemType Directory -Force -Path $Out | Out-Null
        $report | ConvertTo-Json -Depth 6 | Set-Content -Encoding UTF8 -LiteralPath (Join-Path $Out 'verifier-stats.json')
        "Driver Verifier active: $($query.active), flags $($query.flags); for the next start: flags 0x$('{0:X8}' -f [int]$settings.VerifyDriverLevel), drivers $($settings.VerifyDrivers)"
        if ($query.counters.Count) {
            "pool allocations $($query.counters.AllocationsSucceeded) of $($query.counters.AllocationsAttempted), from the special pool $($query.counters.AllocationsSucceededSpecialPool), failed $($query.counters.AllocationsFailed), without tag $($query.counters.AllocationsWithNoTag), untracked $($query.counters.UnTrackedPool)"
            "IRQL raises $($query.counters.RaiseIrqls), spin locks $($query.counters.AcquireSpinLocks), trims $($query.counters.Trims)"
        }
        $report.services | ForEach-Object {
            '{0,-18} {1,-22} {2,-6} running={3,-5} verified={4,-5} framework={5}' -f $_.service, $_.image, $_.kind, $_.running, $_.verified,
                (($_.framework.GetEnumerator() | ForEach-Object { "$($_.Key)=$($_.Value)" }) -join ',')
        }
        foreach ($driver in $query.drivers) {
            '{0,-22} loads {1} unloads {2}, pool now {3}+{4} allocations {5}+{6} bytes, peak {7}+{8} allocations {9}+{10} bytes (nonpaged+paged)' -f $driver.image,
                $driver.loads, $driver.unloads, $driver.NonPagedCurrentPoolAllocations, $driver.PagedCurrentPoolAllocations,
                $driver.NonPagedCurrentPoolBytes, $driver.PagedCurrentPoolBytes, $driver.NonPagedPeakPoolAllocations, $driver.PagedPeakPoolAllocations,
                $driver.NonPagedPeakPoolBytes, $driver.PagedPeakPoolBytes
        }
    }
}
