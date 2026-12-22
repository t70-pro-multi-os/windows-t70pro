# SPDX-License-Identifier: BSD-2-Clause-Patent
# ACPI as Windows sees it, written to FOLDER\acpi-report.json for verify/acpi-compare.py:
# the tables Windows holds (HKLM\HARDWARE\ACPI and the firmware table interface) as
# acpi-tables\*.aml, every device node with ACPI path, status, problem and driver, the allocated
# resources, the ACPI, PnP, power and processor events of the event logs, the sleep states with
# their reasons, wake sources, processor idle and performance states, thermal zones and
# batteries, and powercfg's energy and sleep study reports where Windows makes them.
#
#   acpi-report.ps1 -Out FOLDER [-EnergySeconds 10]      (run elevated; works on the tablet too)
param(
    [string]$Out = '.',
    [int]$EnergySeconds = 10
)
$ErrorActionPreference = 'Stop'
$tables = Join-Path $Out 'acpi-tables'
New-Item -ItemType Directory -Force -Path $tables | Out-Null

Add-Type -Namespace T70 -Name Native -MemberDefinition @'
[DllImport("kernel32.dll")] public static extern uint EnumSystemFirmwareTables(uint provider, byte[] buffer, uint size);
[DllImport("kernel32.dll")] public static extern uint GetSystemFirmwareTable(uint provider, uint id, byte[] buffer, uint size);
[DllImport("powrprof.dll")] public static extern byte GetPwrCapabilities(byte[] capabilities);
[DllImport("powrprof.dll")] public static extern uint CallNtPowerInformation(int level, IntPtr input, uint inputSize, byte[] output, uint outputSize);
'@

function Get-Text([scriptblock]$Command) {
    # The output of a console tool, with its exit code when that is not 0.
    $ErrorActionPreference = 'Continue'
    $global:LASTEXITCODE = 0
    try { $text = (& $Command 2>&1 | Out-String).Trim() } catch { return "FAILED: $_" }
    if ($LASTEXITCODE) { "$text`r`n(exit code $LASTEXITCODE)".Trim() } else { $text }
}

function Get-Report([string]$Path, [scriptblock]$Command) {
    # A powercfg report: its console text, and whether the file came. /energy ends without a
    # report and without an error when it runs from a start-up task (seen on build 26300).
    $text = Get-Text $Command
    if (Test-Path $Path) { $text } else { "NO REPORT WRITTEN`r`n$text".Trim() }
}

function Get-Rows([scriptblock]$Query, [string[]]$Names) {
    # CIM instances as plain rows; nothing when the class does not exist here.
    try { $rows = @(& $Query) } catch { return @() }
    foreach ($row in $rows) {
        $plain = [ordered]@{}
        foreach ($name in $Names) { $plain[$name] = $row.$name }
        $plain
    }
}

# --- tables -----------------------------------------------------------------------------------
$sha = [Security.Cryptography.SHA256]::Create()
$seen = @{}
$tableList = @()
function Add-Table([byte[]]$Bytes, [string]$Source) {
    if ($Bytes.Length -lt 8) { return }
    $hash = -join ($sha.ComputeHash($Bytes) | ForEach-Object { $_.ToString('x2') })
    if ($seen.ContainsKey($hash)) { return }
    $signature = [Text.Encoding]::ASCII.GetString($Bytes, 0, 4)
    $index = @($script:tableList | Where-Object { $_.signature -eq $signature }).Count
    $file = '{0}-{1}.aml' -f ($signature -replace '[^A-Za-z0-9]', '_'), $index
    [IO.File]::WriteAllBytes((Join-Path $tables $file), $Bytes)
    $seen[$hash] = $true
    $header = $Bytes.Length -ge 36 -and $signature -ne 'FACS'
    $script:tableList += [ordered]@{
        signature = $signature; file = $file; source = $Source; length = $Bytes.Length; sha256 = $hash
        revision = $(if ($header) { $Bytes[8] })
        oemId = $(if ($header) { [Text.Encoding]::ASCII.GetString($Bytes, 10, 6).Trim([char]0, ' ') })
        oemTableId = $(if ($header) { [Text.Encoding]::ASCII.GetString($Bytes, 16, 8).Trim([char]0, ' ') })
        oemRevision = $(if ($header) { [BitConverter]::ToUInt32($Bytes, 24) })
    }
}
foreach ($key in Get-ChildItem 'HKLM:\HARDWARE\ACPI' -Recurse) {
    $value = $key.GetValue('00000000')
    if ($value -is [byte[]]) { Add-Table $value ('registry ' + ($key.Name -replace '^HKEY_LOCAL_MACHINE\\HARDWARE\\ACPI\\', '')) }
}
$provider = 0x41435049                                # 'ACPI'
$size = [T70.Native]::EnumSystemFirmwareTables($provider, $null, 0)
$names = New-Object byte[] $size
[void][T70.Native]::EnumSystemFirmwareTables($provider, $names, $size)
for ($i = 0; $i + 4 -le $size; $i += 4) {
    $id = [BitConverter]::ToUInt32($names, $i)
    $length = [T70.Native]::GetSystemFirmwareTable($provider, $id, $null, 0)
    if ($length) {
        $bytes = New-Object byte[] $length
        [void][T70.Native]::GetSystemFirmwareTable($provider, $id, $bytes, $length)
        Add-Table $bytes 'firmware table interface'
    }
}

# --- devices ----------------------------------------------------------------------------------
$keys = 'DEVPKEY_Device_BiosDeviceName', 'DEVPKEY_Device_ProblemStatus', 'DEVPKEY_Device_DevNodeStatus',
    'DEVPKEY_Device_DriverVersion', 'DEVPKEY_Device_DriverInfPath', 'DEVPKEY_Device_DriverProvider', 'DEVPKEY_Device_Parent',
    'DEVPKEY_Device_PowerData', 'DEVPKEY_Device_MatchingDeviceId', 'DEVPKEY_Device_Stack'
$devices = foreach ($device in Get-PnpDevice -PresentOnly) {
    $p = @{}
    foreach ($property in Get-PnpDeviceProperty -InstanceId $device.InstanceId -KeyName $keys -ErrorAction SilentlyContinue) { $p[$property.KeyName] = $property.Data }
    $power = $p['DEVPKEY_Device_PowerData']
    [ordered]@{
        id = $device.InstanceId; acpiPath = $p['DEVPKEY_Device_BiosDeviceName']; name = $device.FriendlyName; class = $device.Class
        hardwareIds = @($device.HardwareID); compatibleIds = @($device.CompatibleID)
        status = $device.Status; problem = [int]$device.ConfigManagerErrorCode
        problemStatus = $(if ($null -ne $p['DEVPKEY_Device_ProblemStatus']) { '0x{0:X8}' -f [uint32]([int64]$p['DEVPKEY_Device_ProblemStatus'] -band 0xffffffffL) })
        nodeStatus = $(if ($null -ne $p['DEVPKEY_Device_DevNodeStatus']) { '0x{0:X8}' -f [uint32]$p['DEVPKEY_Device_DevNodeStatus'] })
        service = $device.Service; inf = $p['DEVPKEY_Device_DriverInfPath']; driverVersion = $p['DEVPKEY_Device_DriverVersion']
        driverProvider = $p['DEVPKEY_Device_DriverProvider']; matchedId = $p['DEVPKEY_Device_MatchingDeviceId']
        parent = $p['DEVPKEY_Device_Parent']; stack = @($p['DEVPKEY_Device_Stack'])
        # CM_POWER_DATA: capabilities, the D state per S state (S0..S5) and the deepest S state the device wakes from
        power = $(if ($power -is [byte[]] -and $power.Length -ge 56) { [ordered]@{
            state = [BitConverter]::ToUInt32($power, 4); capabilities = '0x{0:X}' -f [BitConverter]::ToUInt32($power, 8)
            deviceStates = @(1..6 | ForEach-Object { [BitConverter]::ToUInt32($power, 24 + 4 * $_) })
            deepestWake = [BitConverter]::ToUInt32($power, 52) } })
    }
}
$memory = @{}
Get-Rows { Get-CimInstance Win32_DeviceMemoryAddress } 'StartingAddress', 'EndingAddress' | ForEach-Object { $memory[[string]$_.StartingAddress] = $_.EndingAddress }
$resources = foreach ($link in $(try { Get-CimInstance Win32_PnPAllocatedResource } catch { @() })) {
    $what = $link.Antecedent
    $entry = [ordered]@{ device = $link.Dependent.DeviceID }
    switch ($what.CimSystemProperties.ClassName) {
        'Win32_DeviceMemoryAddress' { $entry.kind = 'memory'; $entry.start = '0x{0:X}' -f [uint64]$what.StartingAddress
            $entry.end = '0x{0:X}' -f [uint64]$memory[[string]$what.StartingAddress] }
        'Win32_IRQResource' { $entry.kind = 'interrupt'; $entry.start = [int64]$what.IRQNumber }
        'Win32_PortResource' { $entry.kind = 'port'; $entry.start = '0x{0:X}' -f [uint64]$what.StartingAddress }
        default { $entry.kind = $what.CimSystemProperties.ClassName }
    }
    $entry
}

# --- events -----------------------------------------------------------------------------------
$wanted = '^(ACPI|Microsoft-Windows-(ACPI|Kernel-PnP|Kernel-Power|Kernel-Processor-Power|Kernel-Boot|Kernel-General|WHEA-Logger|' +
    'UserPnp|DriverFrameworks-UserMode|Thermal-UI|Battery|Power-Troubleshooter|TPM-WMI)|PRM|BugCheck|volmgr|Tpm|WHEA-Logger)'
$logs = 'System', 'Microsoft-Windows-Kernel-PnP/Configuration', 'Microsoft-Windows-Kernel-PnP/Driver Watchdog',
    'Microsoft-Windows-Kernel-Power/Thermal-Operational', 'Microsoft-Windows-Kernel-Acpi/Diagnostic'
$events = foreach ($log in $logs) {
    foreach ($record in $(try { Get-WinEvent -LogName $log -MaxEvents 20000 -ErrorAction Stop } catch { @() })) {
        if ($log -ne 'System' -or $record.ProviderName -match $wanted) {
            $text = [string]$record.Message
            [ordered]@{ log = $log; time = $record.TimeCreated.ToUniversalTime().ToString('o'); provider = $record.ProviderName; id = $record.Id
                level = $record.Level; data = @($record.Properties | ForEach-Object { if ($_.Value -is [byte[]]) { -join ($_.Value | ForEach-Object { $_.ToString('x2') }) } else { [string]$_.Value } })
                text = $text.Substring(0, [Math]::Min(700, $text.Length)) }
        }
    }
}

# --- power, processors, thermal zones, batteries ----------------------------------------------
$caps = New-Object byte[] 128
[void][T70.Native]::GetPwrCapabilities($caps)
$flags = 'PowerButtonPresent', 'SleepButtonPresent', 'LidPresent', 'SystemS1', 'SystemS2', 'SystemS3', 'SystemS4', 'SystemS5', 'HiberFilePresent',
    'FullWake', 'VideoDimPresent', 'ApmPresent', 'UpsPresent', 'ThermalControl', 'ProcessorThrottle', 'ProcessorMinThrottle', 'ProcessorMaxThrottle',
    'FastSystemS4', 'Hiberboot', 'WakeAlarmPresent', 'AoAc', 'DiskSpinDown', 'HiberFileType', 'AoAcConnectivitySupported'
$capabilities = [ordered]@{}
for ($i = 0; $i -lt $flags.Count; $i++) { $capabilities[$flags[$i]] = [int]$caps[$i] }
$capabilities.SystemBatteriesPresent = [int]$caps[30]
$i = 56
foreach ($name in 'AcOnLineWake', 'SoftLidWake', 'RtcWake', 'MinDeviceWakeState', 'DefaultLowLatencyWake') { $capabilities[$name] = [BitConverter]::ToInt32($caps, $i); $i += 4 }
$count = [Environment]::ProcessorCount
$raw = New-Object byte[] (24 * $count)
$processors = @()
if ([T70.Native]::CallNtPowerInformation(11, [IntPtr]::Zero, 0, $raw, $raw.Length) -eq 0) {      # ProcessorInformation
    $processors = for ($n = 0; $n -lt $count; $n++) {
        $v = 0..5 | ForEach-Object { [BitConverter]::ToUInt32($raw, 24 * $n + 4 * $_) }
        [ordered]@{ number = $v[0]; maxMhz = $v[1]; currentMhz = $v[2]; mhzLimit = $v[3]; maxIdleState = $v[4]; currentIdleState = $v[5] }
    }
}
$energy = Join-Path $Out 'energy-report.xml'
$study = Join-Path $Out 'sleepstudy.xml'
$battery = Join-Path $Out 'battery-report.xml'
$os = Get-CimInstance Win32_OperatingSystem
$computer = Get-CimInstance Win32_ComputerSystem
$bios = Get-CimInstance Win32_BIOS
$report = [ordered]@{
    schema = 1
    time = (Get-Date).ToUniversalTime().ToString('o')
    system = [ordered]@{ manufacturer = $computer.Manufacturer; model = $computer.Model; firmware = $bios.SMBIOSBIOSVersion; firmwareDate = [string]$bios.ReleaseDate
        build = $os.Version + '.' + (Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion').UBR; language = $os.OSLanguage
        bootTime = $os.LastBootUpTime.ToUniversalTime().ToString('o'); processors = $count; memoryMB = [int]($computer.TotalPhysicalMemory / 1MB) }
    tables = $tableList
    devices = @($devices)
    resources = @($resources)
    events = @($events)
    power = [ordered]@{
        capabilities = $capabilities
        processors = @($processors)
        processorCounters = @(Get-Rows { Get-CimInstance Win32_PerfFormattedData_Counters_ProcessorInformation } 'Name', 'ProcessorFrequency',
            'PercentofMaximumFrequency', 'PercentProcessorPerformance', 'PercentC1Time', 'PercentC2Time', 'PercentC3Time', 'ParkingStatus', 'PercentPerformanceLimit')
        sleepStates = Get-Text { powercfg.exe /a }
        wakeArmed = Get-Text { powercfg.exe /devicequery wake_armed }
        wakeProgrammable = Get-Text { powercfg.exe /devicequery wake_programmable }
        wakeFromAny = Get-Text { powercfg.exe /devicequery wake_from_any }
        lastWake = Get-Text { powercfg.exe /lastwake }
        wakeTimers = Get-Text { powercfg.exe /waketimers }
        requests = Get-Text { powercfg.exe /requests }
        energy = Get-Report $energy { powercfg.exe /energy /xml /output $energy /duration $EnergySeconds }
        sleepStudy = Get-Report $study { powercfg.exe /sleepstudy /xml /output $study }
        batteryReport = Get-Report $battery { powercfg.exe /batteryreport /xml /output $battery }
    }
    thermal = [ordered]@{
        acpiZones = @(Get-Rows { Get-CimInstance -Namespace root/wmi MSAcpi_ThermalZoneTemperature } 'InstanceName', 'Active', 'CurrentTemperature',
            'CriticalTripPoint', 'PassiveTripPoint', 'ActiveTripPoint', 'ThermalConstant1', 'ThermalConstant2', 'SamplingPeriod', 'ThermalStamp')
        zones = @(Get-Rows { Get-CimInstance Win32_PerfFormattedData_Counters_ThermalZoneInformation } 'Name', 'Temperature', 'HighPrecisionTemperature',
            'PercentPassiveLimit', 'ThrottleReasons')
    }
    battery = [ordered]@{
        batteries = @(Get-Rows { Get-CimInstance Win32_Battery } 'DeviceID', 'Name', 'BatteryStatus', 'EstimatedChargeRemaining', 'DesignVoltage', 'Chemistry', 'Status')
        status = @(Get-Rows { Get-CimInstance -Namespace root/wmi BatteryStatus } 'InstanceName', 'PowerOnline', 'Charging', 'Discharging', 'Critical',
            'RemainingCapacity', 'ChargeRate', 'DischargeRate', 'Voltage')
        static = @(Get-Rows { Get-CimInstance -Namespace root/wmi BatteryStaticData } 'InstanceName', 'DesignedCapacity', 'DesignVoltage', 'DeviceName',
            'ManufactureName', 'SerialNumber', 'Chemistry', 'DefaultAlert1', 'DefaultAlert2')
        fullCharged = @(Get-Rows { Get-CimInstance -Namespace root/wmi BatteryFullChargedCapacity } 'InstanceName', 'FullChargedCapacity')
    }
}
$report | ConvertTo-Json -Depth 6 | Set-Content -Encoding UTF8 -LiteralPath (Join-Path $Out 'acpi-report.json')
$bad = @($report.devices | Where-Object { $_.problem })
"ACPI report: $($tableList.Count) tables, $($report.devices.Count) devices ($(@($report.devices | Where-Object { $_.acpiPath }).Count) in the ACPI namespace), $($bad.Count) with a problem, $($report.events.Count) events"
$bad | ForEach-Object { '  problem {0,2} {1} {2} {3} {4}' -f $_.problem, $_.problemStatus, $_.acpiPath, $_.id, $_.service }
