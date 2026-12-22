# SPDX-License-Identifier: BSD-2-Clause-Patent
# Virtual T70, inside Windows: runs the steps of \t70\plan.txt, one per line,
# across restarts. \t70\state.txt holds the number of the next step and is
# written before a step starts, so a step that stops Windows is not repeated.
param([string]$Drive)
$ErrorActionPreference = 'Continue'
$root = "$Drive\t70"
$out = "$root\out"
$sys = "$env:SystemRoot\System32"

function Say([string]$Text) { Write-Output ('{0} {1}' -f (Get-Date -Format 'HH:mm:ss'), $Text) }
function Flush { Write-VolumeCache -DriveLetter $Drive[0] -ErrorAction SilentlyContinue }
function Save([string]$File, [scriptblock]$What) { & $What *>&1 | Out-File $File -Encoding utf8 }

# After a shutdown that keeps the kernel (fast startup, hibernation) this
# process goes on at the next start: wait for that start and say how it went.
function Wait-Start([datetime]$Since) {
    foreach ($i in 1..120) {
        Start-Sleep 5
        $boot = Get-WinEvent -FilterHashtable @{ LogName = 'System'; ProviderName = 'Microsoft-Windows-Kernel-Boot'; Id = 27; StartTime = $Since } -MaxEvents 1 -ErrorAction SilentlyContinue
        if ($boot) { Say "started again, boot type $($boot.Properties[0].Value) (1 fast startup, 2 from hibernation)"; return }
    }
    Say 'Windows did not power off and start again in 10 minutes'
}

# Every device node Windows knows, present or not, with what it runs on.
function Save-Devices([string]$Folder) {
    $keys = 'DEVPKEY_Device_ProblemStatus', 'DEVPKEY_Device_DevNodeStatus', 'DEVPKEY_Device_BiosDeviceName', 'DEVPKEY_Device_Parent',
            'DEVPKEY_Device_LocationPaths', 'DEVPKEY_Device_DriverInfPath', 'DEVPKEY_Device_DriverInfSection', 'DEVPKEY_Device_DriverVersion',
            'DEVPKEY_Device_DriverDate', 'DEVPKEY_Device_DriverProvider', 'DEVPKEY_Device_MatchingDeviceId', 'DEVPKEY_Device_DriverRank',
            'DEVPKEY_Device_Stack', 'DEVPKEY_Device_LastArrivalDate', 'DEVPKEY_Device_FirstInstallDate'
    $ends = @{}
    foreach ($m in @(Get-CimInstance Win32_DeviceMemoryAddress -ErrorAction SilentlyContinue)) { $ends[[uint64]$m.StartingAddress] = [uint64]$m.EndingAddress }
    $resources = @{}
    foreach ($r in @(Get-CimInstance Win32_PnPAllocatedResource -ErrorAction SilentlyContinue)) {
        $a = $r.Antecedent
        $text = switch ($a.CimClass.CimClassName) {
            'Win32_DeviceMemoryAddress' { 'mem 0x{0:X}-0x{1:X}' -f [uint64]$a.StartingAddress, $ends[[uint64]$a.StartingAddress] }
            'Win32_IRQResource' { 'irq {0}' -f $a.IRQNumber }
            default { '{0} {1}' -f ($a.CimClass.CimClassName -replace '^Win32_'), (($a.CimInstanceProperties | Where-Object { $null -ne $_.Value } | ForEach-Object { $_.Value }) -join ' ') }
        }
        $resources[[string]$r.Dependent.DeviceID] += @($text)
    }
    $list = foreach ($d in @(Get-PnpDevice)) {
        $p = @{}
        if ($d.Present) {
            foreach ($v in @(Get-PnpDeviceProperty -InstanceId $d.InstanceId -KeyName $keys -ErrorAction SilentlyContinue)) {
                if ($v.Type -ne 'Empty') { $p[$v.KeyName.Substring(15)] = $v.Data }
            }
        }
        [ordered]@{
            InstanceId = $d.InstanceId; Class = $d.Class; Name = $d.FriendlyName; Present = [bool]$d.Present
            Status = $d.Status; Problem = [int]$d.ConfigManagerErrorCode
            ProblemStatus = if ($null -ne $p.ProblemStatus) { '0x{0:X8}' -f [uint32]([int64]$p.ProblemStatus -band 0xFFFFFFFFL) } else { $null }
            DevNodeStatus = if ($null -ne $p.DevNodeStatus) { '0x{0:X8}' -f [uint32]$p.DevNodeStatus } else { $null }
            AcpiPath = $p.BiosDeviceName; Parent = $p.Parent; LocationPaths = @($p.LocationPaths)
            Service = $d.Service; HardwareIds = @($d.HardwareID); MatchingDeviceId = $p.MatchingDeviceId; Rank = $p.DriverRank
            Inf = $p.DriverInfPath; InfSection = $p.DriverInfSection; DriverVersion = $p.DriverVersion; DriverProvider = $p.DriverProvider
            DriverDate = if ($p.DriverDate) { ([datetime]$p.DriverDate).ToString('yyyy-MM-dd') } else { $null }
            Stack = @($p.Stack); Resources = @($resources[$d.InstanceId])
            LastArrival = if ($p.LastArrivalDate) { ([datetime]$p.LastArrivalDate).ToString('s') } else { $null }
            FirstInstall = if ($p.FirstInstallDate) { ([datetime]$p.FirstInstallDate).ToString('s') } else { $null }
        }
    }
    ConvertTo-Json @($list) -Depth 4 | Set-Content "$Folder\devices.json" -Encoding UTF8
}

function Collect([string]$Name) {
    $dir = "$out\$Name"
    New-Item -ItemType Directory -Path $dir -Force | Out-Null
    Save-Devices $dir
    Get-CimInstance Win32_SystemDriver | Select-Object Name, State, Started, StartMode, ErrorControl, ExitCode, ServiceSpecificExitCode, PathName |
        ConvertTo-Json | Set-Content "$dir\drivers.json" -Encoding UTF8
    $packages = foreach ($d in @(Get-WindowsDriver -Online -ErrorAction SilentlyContinue)) {
        [ordered]@{ Published = $d.Driver; Inf = [IO.Path]::GetFileName($d.OriginalFileName); Class = $d.ClassName; Provider = $d.ProviderName
                    Version = $d.Version; Date = $d.Date.ToString('yyyy-MM-dd'); BootCritical = [bool]$d.BootCritical }
    }
    ConvertTo-Json @($packages) | Set-Content "$dir\packages.json" -Encoding UTF8
    $boot = Get-WinEvent -FilterHashtable @{ LogName = 'System'; ProviderName = 'Microsoft-Windows-Kernel-Boot'; Id = 27 } -MaxEvents 1
    $guard = Get-MpComputerStatus -ErrorAction SilentlyContinue
    @("boot type $($boot.Properties[0].Value) (0 full, 1 fast startup, 2 from hibernation) at $($boot.TimeCreated.ToString('s')), options$($boot.Properties[1].Value)"
      "Defender: real-time protection $($guard.RealTimeProtectionEnabled), tamper protection $($guard.IsTamperProtected)"
      (Get-Service wuauserv, UsoSvc, WinDefend, SysMain | ForEach-Object { "service $($_.Name): $($_.Status), $($_.StartType)" })
    ) | Set-Content "$dir\system.txt" -Encoding UTF8
    Save "$dir\problems.txt" { & "$sys\pnputil.exe" /enum-devices /problem /drivers /stack /resources }
    Save "$dir\tree.txt" { & "$sys\pnputil.exe" /enum-devices /connected /relations /stack /resources }
    Save "$dir\bcd.txt" { & "$sys\bcdedit.exe" /enum all }
    Save "$dir\power.txt" { & "$sys\powercfg.exe" /a; & "$sys\reg.exe" query HKLM\SYSTEM\CurrentControlSet\Control\CrashControl }
    & "$sys\reg.exe" export HKLM\HARDWARE\ACPI "$dir\acpi.reg" /y | Out-Null
    foreach ($channel in 'System', 'Microsoft-Windows-Kernel-PnP/Configuration', 'Microsoft-Windows-Kernel-PnP/Driver Watchdog',
                         'Microsoft-Windows-DriverFrameworks-UserMode/Operational', 'Microsoft-Windows-Kernel-Boot/Operational') {
        $file = "$dir\" + ($channel -replace '[^A-Za-z0-9_-]', '_')
        & "$sys\cmd.exe" /c "wevtutil.exe qe `"$channel`" /f:xml /e:Events > `"$file.xml`" 2>nul"
        & "$sys\wevtutil.exe" epl $channel "$file.evtx" /ow:true 2>$null
    }
    foreach ($log in 'INF\setupapi.dev.log', 'INF\setupapi.setup.log', 'INF\setupapi.offline.log', 'ntbtlog.txt') {
        # Windows keeps some of them open for writing.
        try {
            $from = [IO.File]::Open("$env:SystemRoot\$log", 'Open', 'Read', 'ReadWrite, Delete')
            $to = [IO.File]::Create("$dir\$(Split-Path $log -Leaf)")
            $from.CopyTo($to)
        } catch [IO.IOException] { } finally { if ($from) { $from.Dispose() }; if ($to) { $to.Dispose() }; $from = $to = $null }
    }
    # FAT32 holds files below 4 GiB.
    $dumps = @(Get-ChildItem "$env:SystemRoot\Minidump", "$env:SystemRoot\LiveKernelReports" -Recurse -File -Filter *.dmp -ErrorAction SilentlyContinue) +
             @(Get-Item "$env:SystemRoot\MEMORY.DMP" -ErrorAction SilentlyContinue)
    foreach ($dump in $dumps | Where-Object { $_ -and $_.Length -lt 4GB - 1 }) {
        $target = "$out\Minidump\$($dump.Name)"
        if (-not (Test-Path $target) -or (Get-Item $target).LastWriteTimeUtc -ne $dump.LastWriteTimeUtc) {
            New-Item -ItemType Directory -Path "$out\Minidump" -Force | Out-Null
            Copy-Item $dump.FullName $target -Force
        }
    }
    # The set's own collector, as the owner runs it after a failed start.
    if (Test-Path C:\WoaUpdate\Collect-T70Debug.cmd) {
        Save "$dir\Collect-T70Debug.txt" { & "$sys\cmd.exe" /c 'C:\WoaUpdate\Collect-T70Debug.cmd < nul' }
        $newest = Get-ChildItem C:\T70Debug -Directory -ErrorAction SilentlyContinue | Sort-Object Name | Select-Object -Last 1
        if ($newest) { Copy-Item $newest.FullName "$dir\T70Debug" -Recurse -Force }
    }
}

# The device nodes above the volume Windows runs from; never disabled.
function Get-BootPath {
    $ids = @()
    $path = (Get-Partition -DriveLetter $env:SystemDrive[0] | Get-Disk).Path
    $id = ($path -replace '^\\\\\?\\', '' -replace '#\{[^}]+\}$', '').Replace('#', '\')
    while ($id) {
        $ids += $id
        $id = (Get-PnpDeviceProperty -InstanceId $id -KeyName DEVPKEY_Device_Parent -ErrorAction SilentlyContinue).Data
    }
    return $ids
}

# Disable and enable every present device that runs on a driver package of
# the set (oem*.inf), one after the other.
function Cycle-Devices {
    $keep = @(Get-BootPath)
    Say "boot path, left alone: $($keep -join ' <- ')"
    foreach ($d in @(Get-PnpDevice -PresentOnly)) {
        $inf = (Get-PnpDeviceProperty -InstanceId $d.InstanceId -KeyName DEVPKEY_Device_DriverInfPath -ErrorAction SilentlyContinue).Data
        if ($inf -notlike 'oem*.inf' -or $keep -contains $d.InstanceId) { continue }
        $line = "$($d.InstanceId) $inf"
        foreach ($verb in '/disable-device', '/enable-device') {
            Say "cycle $verb $line"
            Flush
            & "$sys\pnputil.exe" $verb $d.InstanceId | Out-Null
            $now = Get-PnpDevice -InstanceId $d.InstanceId -ErrorAction SilentlyContinue
            $line += " | $verb exit $LASTEXITCODE status $($now.Status) problem $([int]$now.ConfigManagerErrorCode)"
        }
        Add-Content "$out\cycle.txt" $line
    }
}

$plan = @(Get-Content "$root\plan.txt" | Where-Object { $_.Trim() })
$next = if (Test-Path "$root\state.txt") { [int](Get-Content "$root\state.txt") } else { 0 }
Say "start, step $($next + 1) of $($plan.Count) is next"
while ($next -lt $plan.Count) {
    $verb, $arg = $plan[$next].Trim() -split '\s+', 2
    $next++
    Set-Content "$root\state.txt" $next
    Say "step $next of $($plan.Count): $verb $arg"
    Flush
    switch ($verb) {
        'install' {
            # The owner's way: the whole set as C:\WoaUpdate, Install.cmd as administrator.
            Remove-Item C:\WoaUpdate -Recurse -Force -ErrorAction SilentlyContinue
            Copy-Item "$root\sets\$arg\WoaUpdate" C:\WoaUpdate -Recurse
            Save "$out\install-$next-$arg.txt" { & "$sys\cmd.exe" /c 'C:\WoaUpdate\Install.cmd < nul' }
            Say "Install.cmd of $arg returned $LASTEXITCODE"
            Copy-Item C:\WoaUpdate\Logs "$out\install-$next-$arg-logs" -Recurse -Force -ErrorAction SilentlyContinue
        }
        'collect' { Collect $arg }
        'cycle' { Cycle-Devices }
        'remove' {
            foreach ($p in @(Get-WindowsDriver -Online | Where-Object { [IO.Path]::GetFileName($_.OriginalFileName) -eq $arg })) {
                Save "$out\remove-$arg-$($p.Driver).txt" { & "$sys\pnputil.exe" /delete-driver $p.Driver /uninstall }
                Say "pnputil /delete-driver $($p.Driver) ($arg) /uninstall returned $LASTEXITCODE"
            }
        }
        'dump' {
            $kind = @{ small = 3; kernel = 2; full = 1 }[$arg]
            & "$sys\reg.exe" add HKLM\SYSTEM\CurrentControlSet\Control\CrashControl /v CrashDumpEnabled /t REG_DWORD /d $kind /f | Out-Null
        }
        'wait' { Start-Sleep -Seconds ([int]$arg) }
        'crash' {
            # A critical process that ends stops Windows with 0xEF.
            Flush
            Add-Type -Namespace T70 -Name Stop -MemberDefinition '[DllImport("ntdll.dll")] public static extern int RtlSetProcessIsCritical(bool on, out bool old, bool check);'
            [Diagnostics.Process]::EnterDebugMode()
            $old = $false
            [void][T70.Stop]::RtlSetProcessIsCritical($true, [ref]$old, $false)
            Stop-Process -Id $PID -Force
        }
        # verify/verifier.ps1 and verify/acpi-report.ps1, copied to the exchange volume.
        'verifier' {
            $mode, $name = $arg -split '\s+', 2
            $more = @{ arm = @('-Profile', $name); stats = @('-Out', "$out\$name") }[$mode]
            if ($mode -eq 'stats') { New-Item -ItemType Directory -Path "$out\$name" -Force | Out-Null }
            Save "$out\verifier-$next-$mode.txt" { & "$sys\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -ExecutionPolicy Bypass -File "$root\verify\verifier.ps1" $mode @more }
            Say "verifier.ps1 $mode returned $LASTEXITCODE"
        }
        'acpi' {
            New-Item -ItemType Directory -Path "$out\$arg" -Force | Out-Null
            Save "$out\$arg\acpi-report.txt" { & "$sys\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -ExecutionPolicy Bypass -File "$root\verify\acpi-report.ps1" -Out "$out\$arg" }
            Say "acpi-report.ps1 returned $LASTEXITCODE"
        }
        'restart' { Flush; & "$sys\shutdown.exe" /r /t 0; exit }
        'shutdown' { Flush; & "$sys\shutdown.exe" /s /t 0; exit }
        'faststartup' { Flush; $since = Get-Date; & "$sys\shutdown.exe" /s /hybrid /t 0; Wait-Start $since }
        'sleep' {
            # The host presses the power key when it reads this step and again $arg seconds later.
            $since = Get-Date
            Flush
            $power = @{ LogName = 'System'; ProviderName = 'Microsoft-Windows-Kernel-Power'; StartTime = $since }
            foreach ($i in 1..(([int]$arg + 300) / 5)) {
                Start-Sleep 5
                # 507: out of S0 idle (modern standby); 107: back from S3.
                $back = Get-WinEvent -FilterHashtable ($power + @{ Id = 507, 107 }) -MaxEvents 1 -ErrorAction SilentlyContinue
                if ($back) { break }
            }
            foreach ($e in @(Get-WinEvent -FilterHashtable $power -ErrorAction SilentlyContinue | Sort-Object TimeCreated)) {
                Say "Kernel-Power $($e.Id) at $($e.TimeCreated.ToString('HH:mm:ss')): $(($e.Message -split "`r?`n")[0])"
            }
            if (-not $back) { Say 'no sleep and wake seen' }
        }
        'hibernate' { Flush; $since = Get-Date; & "$sys\shutdown.exe" /h; Wait-Start $since }
        # Any command line; %T70% is the folder \t70 of the exchange volume.
        'run' { $env:T70 = $root; Save "$out\run-$next.txt" { & "$sys\cmd.exe" /c $arg }; Say "returned $LASTEXITCODE" }
        default { Say "unknown step $verb" }
    }
}
Say 'plan finished'
Flush
