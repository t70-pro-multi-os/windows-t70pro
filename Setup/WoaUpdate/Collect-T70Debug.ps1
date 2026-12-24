# SPDX-License-Identifier: BSD-2-Clause-Patent
# Stop and collect the Global Logger trace, the Windows logs and the driver records.
#requires -Version 5.1
[CmdletBinding()]
param()
$ErrorActionPreference = 'Stop'
$elevation = & (Join-Path $PSScriptRoot 'Start-T70Admin.ps1') -Tool Collect-T70Debug -IfNeeded @PSBoundParameters
if ($null -ne $elevation) { exit $elevation }

$OutputRoot = Join-Path $env:SystemDrive 'T70Debug'
$OutputDirectory = Join-Path $OutputRoot (Get-Date -Format 'yyyyMMdd-HHmmss-fff')
New-Item -ItemType Directory -Path $OutputDirectory -Force | Out-Null

$GlobalPath = 'SYSTEM\CurrentControlSet\Control\WMI\GlobalLogger'
$Global = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey($GlobalPath, $false)
if ($Global) {
    try {
        $TraceStart = $Global.GetValue('Start')
        $TracePath = [string]$Global.GetValue('FileName', $null,
            [Microsoft.Win32.RegistryValueOptions]::DoNotExpandEnvironmentNames)
    } finally {
        $Global.Close()
    }
    if ([string]::IsNullOrWhiteSpace($TracePath)) {
        $TracePath = Join-Path $env:SystemRoot 'System32\LogFiles\WMI\GlobalLogger.etl'
    }
    $TracePath = [Environment]::ExpandEnvironmentVariables($TracePath)
    $TraceDirectory = Split-Path -Parent $TracePath
    $TraceName = Split-Path -Leaf $TracePath
    $Logman = Join-Path $env:SystemRoot 'System32\logman.exe'
    cmd.exe /d /c "`"$Logman`" stop `"NT Kernel Logger`" -ets >nul 2>&1"
    $Candidates = @(Get-ChildItem -LiteralPath $TraceDirectory -File -ErrorAction SilentlyContinue |
        Where-Object { $_.Name -eq $TraceName -or $_.Name.StartsWith($TraceName + '.') } |
        Sort-Object LastWriteTimeUtc -Descending | Select-Object -First 2)
    if (-not $Candidates.Count) {
        Write-Warning "No Global Logger ETL was found beside $TracePath."
    }
    foreach ($Candidate in $Candidates) {
        try {
            Copy-Item -LiteralPath $Candidate.FullName -Destination $OutputDirectory
        } catch {
            Write-Warning "Could not copy $($Candidate.Name). $($_.Exception.Message)"
        }
    }
    # A watchdog trace is for one capture: left on, it writes the buffers of
    # all CPUs at every flush for each later boot.
    if ($TraceStart -eq 1 -and $TraceName -eq 'T70Pro-Watchdog.etl') {
        try {
            & (Join-Path $PSScriptRoot 'Disable-T70Debug.ps1')
            Write-Output 'The watchdog boot trace was ended with this capture. Enable-T70Watchdog.cmd starts another one.'
        } catch {
            Write-Warning "Could not end the watchdog boot trace. $($_.Exception.Message)"
        }
    } elseif ($TraceStart -eq 1) {
        Write-Output 'Boot tracing stays on for the next boot. Disable-T70Debug.cmd ends it.'
    }
    if ($Candidates.Count -and $TraceName -ne 'T70Pro-Watchdog.etl') {
        $TraceCopy = Join-Path $OutputDirectory $Candidates[0].Name
        if (Test-Path -LiteralPath $TraceCopy) {
            try {
                $Tracerpt = Join-Path $env:SystemRoot 'System32\tracerpt.exe'
                $Xml = Join-Path $OutputDirectory 'T70Pro-Debug.xml'
                & $Tracerpt $TraceCopy -o $Xml -of XML -y | Out-Null
                if ($LASTEXITCODE -ne 0) {
                    Write-Warning "tracerpt returned $LASTEXITCODE. The original ETL was saved."
                }
            } catch {
                Write-Warning "Could not decode the ETL. $($_.Exception.Message)"
            }
        }
    }
} else {
    Write-Warning 'Global Logger is not configured. Windows event logs will still be collected.'
}

# Application holds the crash and hang reports that System lacks. The WLAN and
# WWAN service logs name networks, access points and the subscriber, and stay.
$Channels = @(
    'System',
    'Application',
    'Microsoft-Windows-Kernel-PnP/Configuration',
    'Microsoft-Windows-Kernel-PnP/Driver Watchdog',
    'Microsoft-Windows-DriverFrameworks-UserMode/Operational',
    'Microsoft-Windows-Storage-Storport/Operational',
    'Microsoft-Windows-USB-UCX/Operational',
    'Microsoft-Windows-USB-USBHUB3/Operational'
)
$Wevtutil = Join-Path $env:SystemRoot 'System32\wevtutil.exe'
foreach ($Channel in $Channels) {
    $FileName = ($Channel -replace '[^A-Za-z0-9_-]', '_') + '.evtx'
    try {
        & $Wevtutil epl $Channel (Join-Path $OutputDirectory $FileName) /ow:true 2>$null
        if ($LASTEXITCODE -ne 0) { Write-Warning "Could not export $Channel." }
    } catch {
        Write-Warning "Could not export $Channel."
    }
}
# Keep only timing and result fields. Full profile and Wi-Fi events can
# identify an account, an access point, or a network.
function Get-SignInTimeline {
    $EventLogs = @(
        'System',
        'Microsoft-Windows-Kernel-Boot/Operational',
        'Microsoft-Windows-Winlogon/Operational',
        'Microsoft-Windows-User Profile Service/Operational',
        'Microsoft-Windows-Diagnostics-Performance/Operational',
        'Microsoft-Windows-WLAN-AutoConfig/Operational'
    )
    $Numbers = @('Event', 'Status', 'ErrorCode', 'Result', 'ReasonCode', 'Duration',
                 'TimeTaken', 'BootTime', 'BootPostBootTime', 'BootUserProfileProcessingTime',
                 'MainPathBootTime', 'BootDriverInitTime', 'BootDevicesInitTime',
                 'BootExplorerInitTime', 'UserLogonWaitDuration', 'BootType', 'BootId',
                 'FailureStatus', 'FailurePoint', 'BootAppStatus', 'LastBootId', 'BugcheckCode',
                 'SleepInProgress', 'Checkpoint', 'CheckpointStatus', 'TargetState', 'EffectiveState',
                 'SleepDurationInUs', 'SystemSleepTransitionsToOn', 'PowerButtonTimestamp',
                 'WHEABootErrorCount', 'UpdateStatusEnum')
    foreach ($Log in $EventLogs) {
        try {
            if ($Log -eq 'System') {
                $Filter = @{ LogName = 'System'
                             ProviderName = @('Microsoft-Windows-Kernel-Boot', 'Microsoft-Windows-Kernel-Power') }
                $Entries = Get-WinEvent -FilterHashtable $Filter -MaxEvents 500 -ErrorAction Stop
            } else {
                $Entries = Get-WinEvent -LogName $Log -MaxEvents 500 -ErrorAction Stop
            }
        } catch {
            Write-Warning "No readable events for $Log."
            continue
        }
        foreach ($Entry in $Entries) {
            try {
                [xml]$Xml = $Entry.ToXml()
                $Fields = foreach ($Item in $Xml.Event.EventData.Data) {
                    $Value = [string]$Item.'#text'
                    if ($Item.Name -in $Numbers -and $Value -match '^(?:0x[0-9a-f]+|-?[0-9]+)$') {
                        '{0}={1}' -f $Item.Name, $Value
                    } elseif ($Log -eq 'System' -and $Item.Name -eq 'ConnectedStandbyInProgress' -and
                              $Value -match '^(?:true|false|0|1)$') {
                        "ConnectedStandbyInProgress=$Value"
                    } elseif ($Log -eq 'Microsoft-Windows-Winlogon/Operational' -and
                              $Item.Name -eq 'SubscriberName' -and $Value -eq 'Profiles') {
                        'SubscriberName=Profiles'
                    }
                }
                $Source = if ($Log -eq 'System') { $Entry.ProviderName } else { $Log }
                '{0:O} {1} id={2} {3}' -f $Entry.TimeCreated.ToUniversalTime(), $Source, $Entry.Id, ($Fields -join ' ')
            } catch {
                Write-Warning "An event in $Log could not be decoded."
            }
        }
    }
}
Get-SignInTimeline | Sort-Object | Set-Content -LiteralPath (Join-Path $OutputDirectory 'SignInAndWireless.txt') -Encoding UTF8

# /a reports availability. Only a recorded power transition shows what ran.
try {
    $SleepStates = & (Join-Path $env:SystemRoot 'System32\powercfg.exe') /a
    if ($LASTEXITCODE -eq 0) {
        $SleepStates | Set-Content -LiteralPath (Join-Path $OutputDirectory 'PowerStates.txt') -Encoding UTF8
    } else {
        Write-Warning "powercfg /a returned $LASTEXITCODE."
    }
} catch {
    Write-Warning 'Could not collect the available sleep states.'
}

$SetupApi = Join-Path $env:SystemRoot 'inf\setupapi.dev.log'
if (Test-Path -LiteralPath $SetupApi) {
    Copy-Item -LiteralPath $SetupApi -Destination (Join-Path $OutputDirectory 'setupapi.dev.log')
}
# The table of Install.cmd /check: each package of the set against the driver
# its devices have now.
$StageSet = Join-Path $PSScriptRoot 'Stage-Set.ps1'
if ((Test-Path -LiteralPath $StageSet) -and (Test-Path -LiteralPath (Join-Path $PSScriptRoot 'Drivers'))) {
    try {
        & $StageSet -Check -Report (Join-Path $OutputDirectory 'SetCheck.txt')
    } catch {
        Write-Warning "Could not compare the set with the devices. $($_.Exception.Message)"
    }
}
# How the boot before this one ended: the firmware publishes LK's boot reason
# and the two status words of the reset controller as SMBIOS OEM strings
# (ResetReasonDxe; Tools/README-diagnostic-coverage.md has the sources).
function Format-ResetRecord([string[]]$Strings) {
    foreach ($Text in $Strings) {
        if ($Text -notmatch '^T70Reset') { continue }
        $Text
        if ($Text -notmatch '^T70ResetStatus=([0-9A-Fa-f]{8}),([0-9A-Fa-f]{8})$') { continue }
        $First = [Convert]::ToUInt32($Matches[1], 16)
        $Second = [Convert]::ToUInt32($Matches[2], 16)
        $Sources = @{ 31 = 'watchdog expired'; 29 = 'watchdog interrupt stage'; 28 = 'security'; 20 = 'debug'
            18 = 'thermal direct'; 16 = 'SSPM watchdog'; 3 = 'SYSRST (not enabled on this board)'
            2 = 'EINT (not enabled on this board)'; 1 = 'SPM request' }
        $Set = @(foreach ($Bit in $Sources.Keys | Sort-Object -Descending) {
            if (($First -shr $Bit) -band 1) { "bit $Bit $($Sources[$Bit])" }
        })
        if ($Set.Count) { '  first word: ' + ($Set -join ', ') }
        else { '  first word: no SoC reset source; with "reboot" Windows or TF-A reset the tablet, with PowerKey or usb it was off' }
        $Crash = @('none', 'Watchdog', 'kernel_panic', 'kernel_panic', 'mrdump', 'hang_detect', 'lk_bl33_crash',
            'lk_bl2_ext_crash', 'lk_aee_crash', 'tfa_crash', 'pl_crash', 'gz_crash')
        $Code = ($Second -shr 4) -band 0x7F
        $Name = if ($Code -lt $Crash.Count) { $Crash[$Code] } else { 'unknown' }
        "  second word: secure crash code $Code ($Name), boot stage field $(($Second -shr 26) -band 7)"
        '  The crash code is not cleared by any stage that was read: the first reading after a new firmware can be old.'
    }
}
$ResetRecord = @('Reset record of the boot before this one (SMBIOS OEM strings).')
try {
    $ResetRecord += 'This boot started ' + ([datetime](Get-CimInstance Win32_OperatingSystem).LastBootUpTime).ToUniversalTime().ToString('o')
    $Published = @(Format-ResetRecord @((Get-CimInstance Win32_ComputerSystem).OEMStringArray))
    if ($Published.Count) { $ResetRecord += $Published }
    else { $ResetRecord += 'The firmware publishes no T70Reset strings (older than ResetReasonDxe).' }
} catch {
    $ResetRecord += "Not read. $($_.Exception.Message)"
}
$ResetRecord | Set-Content -LiteralPath (Join-Path $OutputDirectory 'ResetRecord.txt') -Encoding UTF8
# Save the timestamps of existing dumps so an offline reader can match
# them to Kernel-Power / bugcheck events before reading any dump.
$Dumps = @(foreach ($Folder in @('Minidump', 'LiveKernelReports')) {
    $DumpDir = Join-Path $env:SystemRoot $Folder
    Get-ChildItem -LiteralPath $DumpDir -Recurse -File -Filter '*.dmp' -ErrorAction SilentlyContinue
})
$Dumps += @(Get-Item -LiteralPath (Join-Path $env:SystemRoot 'MEMORY.DMP') -ErrorAction SilentlyContinue)
$DumpInventory = @('Existing Windows crash dumps (UTC timestamp, bytes, path)') +
    @($Dumps | Sort-Object LastWriteTimeUtc -Descending | Select-Object -First 30 | ForEach-Object {
        '{0:o} {1} {2}' -f $_.LastWriteTimeUtc, $_.Length, $_.FullName
    })
$DumpInventory | Set-Content -LiteralPath (Join-Path $OutputDirectory 'CrashInventory.txt') -Encoding UTF8
# The drivers keep their records under names of their own in their device key
# and service key, and under any name in a subkey that is theirs alone (Mtk*,
# Diag). Identities and the calibration of the sensors stay out.
$DeviceDiagnostics = [System.Collections.Generic.List[string]]::new()
$DeviceDiagnostics.Add('Mtk device-parameter diagnostics.')
$RegistryRoot = [Microsoft.Win32.Registry]::LocalMachine
$RecordName = '^(?:Mtk|Mt6789Record$|HmDiag$|DeepIdle|DvfsRecord$)'
$TpmRecordName = '^(?:Time|Result|Status|RamSequence|FileSequence|WrittenFile|Saves|Refusals|Errors)$'
$PrivateName = '(?i)(?:imei|imsi|iccid|phone|subscriber|apn|password|(?-i:Mac|MAC)|address|serial|^Cal\d)'
function Add-Records([string]$Path, [string]$Label, [string]$Names) {
    $Key = $RegistryRoot.OpenSubKey($Path, $false)
    if (-not $Key) { return }
    foreach ($Name in $Key.GetValueNames() | Sort-Object) {
        if ($Name -notmatch $Names -or $Name -match $PrivateName) { continue }
        $Value = $Key.GetValue($Name)
        if ($Value -is [int]) { $Text = '0x' + $Value.ToString('X8') }
        elseif ($Value -is [long]) { $Text = '0x' + $Value.ToString('X16') }
        elseif ($Value -is [byte[]]) { $Text = '0x' + [BitConverter]::ToString($Value).Replace('-', '') }
        else { $Text = "$Value" -replace '[\r\n]', ' ' }
        $DeviceDiagnostics.Add("$Label $Name=$Text")
    }
    foreach ($Sub in $Key.GetSubKeyNames()) {
        if ($Sub -match '^(?:Mtk|Diag$)') { Add-Records "$Path\$Sub" "$Label\$Sub" '.' }
        elseif ($Sub -match '^(?:Parameters|Device\d*)$') { Add-Records "$Path\$Sub" "$Label\$Sub" $Names }
    }
    $Key.Close()
}
foreach ($Bus in @('ACPI', 'MTK')) {
    $BusPath = "SYSTEM\CurrentControlSet\Enum\$Bus"
    $BusKey = $RegistryRoot.OpenSubKey($BusPath, $false)
    if (-not $BusKey) { continue }
    foreach ($HardwareId in $BusKey.GetSubKeyNames()) {
        $DeviceKey = $RegistryRoot.OpenSubKey("$BusPath\$HardwareId", $false)
        if (-not $DeviceKey) { continue }
        foreach ($Instance in $DeviceKey.GetSubKeyNames()) {
            Add-Records "$BusPath\$HardwareId\$Instance\Device Parameters" "$HardwareId\$Instance" $(
                if ($HardwareId -eq 'HANA67C0') { $TpmRecordName } else { $RecordName })
        }
        $DeviceKey.Close()
    }
    $BusKey.Close()
}
$ServicesPath = 'SYSTEM\CurrentControlSet\Services'
$ServicesKey = $RegistryRoot.OpenSubKey($ServicesPath, $false)
foreach ($Service in $ServicesKey.GetSubKeyNames() | Where-Object { $_ -match '^(?:Mtk|HimaxTouch$)' }) {
    Add-Records "$ServicesPath\$Service" "Services\$Service" $RecordName
}
$ServicesKey.Close()
$DeviceDiagnostics | Set-Content -LiteralPath (Join-Path $OutputDirectory 'DeviceDiagnostics.txt') -Encoding UTF8
Set-Content -LiteralPath (Join-Path $OutputDirectory 'README.txt') -Encoding UTF8 -Value @(
    'T70 driver debug trace collected by Collect-T70Debug.ps1.',
    'The ETL files contain the original events. T70Pro-Debug.xml is a decoded copy when available.',
    'The watchdog capture retains the ETL for DPC, ISR, scheduler, registry and disk I/O analysis.',
    'PowerStates.txt reports available sleep states. System.evtx records the actual transitions.',
    'SignInAndWireless.txt lists UTC boot, sign-in and wireless events with selected timing and result fields.',
    'CrashInventory.txt lists existing crash dump timestamps, minidumps and LiveKernelReports alike.',
    'SetCheck.txt compares each package of the set with the driver of its devices (Install.cmd /check).',
    'ResetRecord.txt has the reset reason and status the firmware recorded for the boot before this one.',
    'The EVTX files are exported Windows event channels; setupapi.dev.log records package selection.',
    'The WLAN and WWAN service logs are not exported: they name networks, access points and the subscriber.',
    'DeviceDiagnostics.txt contains the records of the T70 drivers from their device and service keys.'
)
Write-Output "T70 debug trace saved to $OutputDirectory"
