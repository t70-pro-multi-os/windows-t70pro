@echo off
setlocal DisableDelayedExpansion
set "T70_COLLECT_SELF=%~f0"
"%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe" -NoLogo -NoProfile -NonInteractive -Command "$ErrorActionPreference='Stop'; $src=[IO.File]::ReadAllText($env:T70_COLLECT_SELF); $parts=$src -split '(?m)^:T70_PS_PAYLOAD\r?$',2; if($parts.Count -ne 2){throw 'Collector payload missing'}; & ([scriptblock]::Create($parts[1]))"
set "T70_RC=%ERRORLEVEL%"
if not "%T70_RC%"=="0" echo Collection failed. No system settings were changed.
pause
exit /b %T70_RC%
:T70_PS_PAYLOAD
$ErrorActionPreference = 'Stop'
$ids = @('HANA6789','HANA678A','HANA678B','HANA678C','HANA678E','HANA678F','HANA6790','HANA6792','HANA6794','HANA6795','HANA6796','HANA6797','HANA6798','HANA6799','HANA679A','HANA679C','HANA67A0','HANA67A9','HANA67AA','HANA67AB','HANA67AC','HANA67AD','HANA67AE','HANA67AF','HANA67B0','HANA67B1','HANA67B2','HANA67B8','HANA67C0','HANA67C9','HANA67D0','HANA8313','PNP0C0A','HANA67B3','HANA67C8','MSFT0101')
$names = @('EmuTpmNv','HimaxTouch','MtkAudio','MtkBattery','MtkBtif','MtkButtons','MtkCamera','MtkCameraHub','MtkConn','MtkCpu','MtkFm','MtkGnss','MtkGpio','MtkI2c','MtkMali','MtkMdm','MtkPmicWake','MtkSd','MtkSensors','MtkSpm','MtkThermal','MtkUfs','MtkUfsPower','MtkUsb','MtkUsbConnector','MtkUsbFunction','MtkUsbRole','MtkUsbUrsHost','MtkWlan','maliwddm','mtkvcu','TPM')
$mtkIdRe = '^(?:MTK\\(?:MT6789_FM|MT6789_GNSS)|USBFN\\MTKUSBMTP)\\'
$idRe = '^ACPI\\(?:' + ($ids -join '|') + ')\\'
$prop = @('ProblemCode','ProblemStatus','DriverInfPath','DriverVersion','DriverDate','Service','DevNodeStatus','Parent')
# The drivers name their values Mtk*: take them all, so that new ones are not dropped, except identities.
$regName = '^Mtk(?!.*(?i:imei|imsi|iccid|phone|subscriber|apn|password|(?-i:Mac|MAC)|address|serial))'
$report = New-Object 'System.Collections.Generic.List[string]'
function Line([string]$s) { $report.Add($s) }
function Value($v) {
    if ($null -eq $v) { return '<unavailable>' }
    if ($v -is [datetime]) { return $v.ToUniversalTime().ToString('o') }
    if ($v -is [int] -or $v -is [uint32]) { return ('{0} (0x{0:X8})' -f $v) }
    if ($v -is [string]) { return ($v -replace '[\r\n]',' ') }
    if ($v -is [string[]]) { return ($v -join ', ') }
    if ($v -is [long] -or $v -is [uint64]) { return ('{0} (0x{0:X16})' -f $v) }
    return '<non-scalar omitted>'
}
# Only the drivers' own structures; do not export arbitrary binary registry content.
$boardBinary = $regName + '|^Diag$'
function BoardValue([string]$name,$v) {
    if ($name -match $boardBinary -and $v -is [byte[]]) {
        if ($v.Length -le 4096) { return ([BitConverter]::ToString($v) -replace '-','') }
        return ('<board blob exceeds 4096 bytes: ' + $v.Length + '>')
    }
    return (Value $v)
}
function Note($err) { Line ('  Not available: ' + $err.Exception.Message) }
Line 'T70 Pro Windows full device diagnostic v13'
Line ('CollectedUtc: ' + [datetime]::UtcNow.ToString('o'))
$stamp = [datetime]::UtcNow.ToString('yyyyMMdd-HHmmssfff')
$unique = [guid]::NewGuid().ToString('N').Substring(0,6)
$filename = 'T70-WoA-Full-Diag-' + $stamp + 'Z-' + $unique + '.txt'
$dest = Join-Path (Split-Path -LiteralPath $env:T70_COLLECT_SELF) $filename
$encoding = [Text.UTF8Encoding]::new($true)
$partial = $dest + '.partial'
try { [IO.File]::WriteAllLines($partial,$report,$encoding) }
catch {
    $dest = Join-Path ([Environment]::GetFolderPath('DesktopDirectory')) $filename
    $partial = $dest + '.partial'
    [IO.File]::WriteAllLines($partial,$report,$encoding)
}
function Save-Partial { [IO.File]::WriteAllLines($partial,$report,$encoding) }
function Stage([string]$label) {
    Write-Host ('Collecting: ' + $label)
    Line ('StageUtc: ' + [datetime]::UtcNow.ToString('o') + ' ' + $label)
    Save-Partial
}
Write-Host ('Partial report: ' + $partial)
Stage 'board registry and driver status'
Line '=== Device registry diagnostics (may persist across boots) ==='
$read = @{}
$busyEvidence = New-Object 'System.Collections.Generic.List[string]'
$enum = 'Registry::HKEY_LOCAL_MACHINE\SYSTEM\CurrentControlSet\Enum\ACPI'
foreach ($id in $ids) {
    $root = Join-Path $enum $id
    if (-not (Test-Path -LiteralPath $root)) { continue }
    try {
        foreach ($inst in Get-ChildItem -LiteralPath $root) {
            foreach ($key in @($inst.PSPath, (Join-Path $inst.PSPath 'Device Parameters'))) {
                if (-not (Test-Path -LiteralPath $key)) { continue }
                $obj = Get-ItemProperty -LiteralPath $key
                $fields = @($obj.PSObject.Properties | Where-Object { $_.Name -match $regName -or ($id -eq 'HANA67C0' -and $_.Name -match '^(?:Time|Result|Status|RamSequence|FileSequence|WrittenFile|Saves|Refusals|Errors)$') })
                if (-not $fields) { continue }
                $suffix = if ($key -eq $inst.PSPath) { 'Instance' } else { 'Device Parameters' }
                Line ('ACPI\' + $id + '\' + $inst.PSChildName + ' [' + $suffix + ']')
                foreach ($field in ($fields | Sort-Object Name)) {
                    $read[$id + ':' + $field.Name] = $field.Value
                    if ($id -eq 'HANA67C9' -and $field.Name -eq 'MtkPmicWakeDiagV1' -and $field.Value -is [byte[]]) {
                        $blob = $field.Value
                        if ($blob.Length -eq 224 -and [BitConverter]::ToUInt32($blob,0) -eq 1 -and [BitConverter]::ToUInt32($blob,4) -eq 27) {
                            $labels = @('prepare','rtc-snapshot','gpio-provider','key-provider','battery-notify-register','gpio-quarantine-acquire','gpio-quarantine-release','firmware-route-acquire','firmware-route-release','wake-dispatch','battery-trip-read','battery-trip-service','battery-provider','battery-trip-notify','battery-trip-ack','aml-alarm-notify','alarm-mark','rtc-wake-service','d0-entry-state','arm','d0-quiesce-state','battery-close','battery-notify-unregister','release','key-drain','dispatch-flags','remaining-mask')
                            Line '  MtkPmicWakeDiagV1: last observed values, not timestamped'
                            for ($i=0; $i -lt $labels.Count; $i++) {
                                $off = 8 + 8*$i
                                if ([BitConverter]::ToUInt32($blob,$off+4) -eq 1) {
                                    Line ('    [{0}] {1}: 0x{2:X8}' -f $i,$labels[$i],[BitConverter]::ToUInt32($blob,$off))
                                }
                            }
                            Line ('    raw: ' + ([BitConverter]::ToString($blob) -replace '-',''))
                        } else { Line '  MtkPmicWakeDiagV1: <invalid record header>' }
                    } elseif ($id -match '^HANA679[4C]$' -and $field.Name -match '^MtkThermalD0(?:Entry|Exit)(?:Fail)?Diag$' -and $field.Value -is [byte[]]) {
                        $blob = $field.Value
                        if ($blob.Length -eq 48 -and [BitConverter]::ToUInt32($blob,0) -eq 1 -and [BitConverter]::ToUInt32($blob,4) -eq 48) {
                            $phase = [BitConverter]::ToUInt32($blob,8)
                            $phases = @('unknown','proxy','resources','ACPI-clock','calibration','ADC-control','clock-lost','power-rejected','LVTS-init','ready','stop')
                            $label = if ($phase -lt $phases.Count) { $phases[$phase] } else { 'unknown' }
                            $time = '<invalid FILETIME>'
                            try { $time = [DateTime]::FromFileTimeUtc([BitConverter]::ToInt64($blob,32)).ToString('o') } catch {}
                            Line ('  {0}: phase={1}({2}) powerState={3} status=0x{4:X8} detailStatus=0x{5:X8} cleanupStatus=0x{6:X8} flags=0x{7:X} recordUtc={8} uptime100ns={9}' -f $field.Name,$label,$phase,[BitConverter]::ToUInt32($blob,12),[BitConverter]::ToUInt32($blob,16),[BitConverter]::ToUInt32($blob,20),[BitConverter]::ToUInt32($blob,24),[BitConverter]::ToUInt32($blob,28),$time,[BitConverter]::ToUInt64($blob,40))
                        } else { Line ('  ' + $field.Name + ': <invalid record header>') }
                    } elseif ($field.Name -match '^MtkI2cD0(?:Entry|Exit)(?:Fail)?Diag$' -and $field.Value -is [byte[]]) {
                        $blob = $field.Value
                        if ($blob.Length -eq 56 -and [BitConverter]::ToUInt32($blob,0) -eq 1 -and [BitConverter]::ToUInt32($blob,4) -eq 56) {
                            $phase = [BitConverter]::ToUInt32($blob,8)
                            $phases = @('unknown','active-guard','resources','IRDY','IRCK','IRRS','clock-range','controller-init','controller-stop')
                            $label = if ($phase -lt $phases.Count) { $phases[$phase] } else { 'unknown' }
                            $time = '<invalid FILETIME>'
                            try { $time = [DateTime]::FromFileTimeUtc([BitConverter]::ToInt64($blob,40)).ToString('o') } catch {}
                            Line ('  {0}: phase={1}({2}) powerState={3} status=0x{4:X8} rawStatus=0x{5:X8} IRDY={6} clockHz={7} flags=0x{8:X} recordUtc={9} uptime100ns={10}' -f $field.Name,$label,$phase,[BitConverter]::ToUInt32($blob,12),[BitConverter]::ToUInt32($blob,16),[BitConverter]::ToUInt32($blob,20),[BitConverter]::ToUInt32($blob,24),[BitConverter]::ToUInt32($blob,28),[BitConverter]::ToUInt32($blob,32),$time,[BitConverter]::ToUInt64($blob,48))
                        } else { Line ('  ' + $field.Name + ': <invalid record header>') }
                    } elseif ($field.Name -eq 'MtkBatteryDiag' -and $field.Value -is [byte[]] -and $field.Value.Length -le 4096) {
                        Line ('  MtkBatteryDiag: ' + ([BitConverter]::ToString($field.Value) -replace '-',''))
                        $blob = $field.Value
                        if ($blob.Length -ge 52 -and [BitConverter]::ToUInt32($blob,0) -eq 0x4454424D -and
                            [BitConverter]::ToUInt32($blob,4) -eq 1 -and [BitConverter]::ToUInt32($blob,8) -eq $blob.Length) {
                            $sample = [BitConverter]::ToUInt32($blob,48)
                            $ok = [BitConverter]::ToUInt32($blob,28)
                            $failed = [BitConverter]::ToUInt32($blob,32)
                            $up = [BitConverter]::ToUInt32($blob,24)
                            Line ('  BatterySnapshot: result=' + $sample + ' ok=' + $ok + ' failed=' + $failed + ' millisecondsSinceBoot=' + $up)
                            if ($sample -eq 3) { $busyEvidence.Add($id + ': BAT0 snapshot Busy (source boundary only known if driver recorded it)') }
                        }
                    } elseif ($field.Name -eq 'MtkBatteryPmicBusy' -and $field.Value -is [byte[]] -and $field.Value.Length -le 4096) {
                        $blob = $field.Value
                        Line ('  MtkBatteryPmicBusy: ' + ([BitConverter]::ToString($blob) -replace '-',''))
                        if ($blob.Length -ne 172 -and $blob.Length -ne 164) {
                            Line ('  PmicBusyTrace: invalid length=' + $blob.Length + ' (expected 172 or 164); raw hex kept, boundary unknown, holder unknown')
                        } else {
                            $busyMagic = [BitConverter]::ToUInt32($blob,0)
                            $busyVersion = [BitConverter]::ToUInt16($blob,4)
                            $busySize = [BitConverter]::ToUInt16($blob,6)
                            if ($busyMagic -ne 0x59534250 -or $busyVersion -ne 1 -or $busySize -ne 164) {
                                Line ('  PmicBusyTrace: invalid header magic=0x' + ('{0:X8}' -f $busyMagic) + ' version=' + $busyVersion + ' size=' + $busySize + ' length=' + $blob.Length + '; raw hex kept, boundary unknown, holder unknown')
                            } else {
                                $busyTotal = [BitConverter]::ToUInt32($blob,8)
                                Line ('  PmicBusyTrace: header ok version=1 size=164 length=' + $blob.Length + ' busyTotal=' + $busyTotal + '; boundary in raw hex (decode-pmic-busy.py), holder not recorded')
                                if ($busyTotal -ne 0) { $busyEvidence.Add($id + ': BAT0 PMIC Busy trace total=' + $busyTotal + ' (answering boundary is in MtkBatteryPmicBusy; holder unknown)') }
                            }
                        }
                    } else {
                        Line ('  ' + $field.Name + ': ' + (BoardValue $field.Name $field.Value))
                        if ($field.Name -match '(?:Status|Result)$' -and (Value $field.Value) -match '0x(?:80000011|C0EE0202|C0EE0204)\b') {
                            $busyEvidence.Add($id + ': ' + $field.Name + ' = ' + (Value $field.Value))
                        }
                    }
                }
            }
        }
    } catch { Note $_ }
}
Line ''
Line '=== Board service diagnostics ==='
$servicesRoot = 'HKLM:\SYSTEM\CurrentControlSet\Services'
$usbDiagFields = '^[A-Za-z][A-Za-z0-9]*$' # The driver writes only diagnostics to this key: take every value, so new fields are not dropped (PD Hard Reset log, partner identity, step peaks were).
$serviceDiagnostics = @(
    @{Path='MtkGpio'; Fields='^Mtk'},
    @{Path='MtkUfs\Parameters\Device'; Fields='^Mtk'},
    @{Path='HimaxTouch'; Fields='^HmDiag$'},
    @{Path='MtkCpu\Parameters'; Fields='^(?:DeepIdle\w+|DvfsRecord)$'},
    @{Path='MtkDisplay'; Fields='^Mtk'},
    @{Path='MtkSd'; Fields='^Mtk'},
    @{Path='MtkUsb\Parameters\Diag'; Fields=$usbDiagFields},
    @{Path='MtkUsbConnector\Parameters\Diag'; Fields=$usbDiagFields},
    @{Path='MtkUsbRole\Parameters\Diag'; Fields='^(?:RoleSet|Park|Drain|D0Exit|Release)(?:Failure)?V1$'}
)
foreach ($entry in $serviceDiagnostics) {
    try {
        $key = Join-Path $servicesRoot $entry.Path
        if (-not (Test-Path -LiteralPath $key)) { continue }
        $fields = @((Get-ItemProperty -LiteralPath $key).PSObject.Properties |
            Where-Object { $_.Name -match $entry.Fields } | Sort-Object Name)
        if (-not $fields) { continue }
        Line ('  ' + $entry.Path + ' (persisted; may be from an earlier boot)')
        foreach ($field in $fields) {
            if ($field.Value -is [byte[]] -and $field.Value.Length -le 4096) {
                $display = [BitConverter]::ToString($field.Value) -replace '-',''
            } else {
                $display = Value $field.Value
            }
            Line ('    ' + $field.Name + ': ' + $display)
            if ($entry.Path -eq 'MtkUsbRole\Parameters\Diag' -and $field.Value -is [byte[]]) {
                $blob = $field.Value
                if ($blob.Length -eq 64 -and [BitConverter]::ToUInt32($blob,0) -eq 1 -and [BitConverter]::ToUInt32($blob,4) -eq 64) {
                    $phase = [BitConverter]::ToUInt32($blob,12)
                    $phases = @('unknown','reported-role','lease-begin','power-up','recover','initialize','neutral','route','route-confirm','transition','stale','drain','power-down','release')
                    $label = if ($phase -lt $phases.Count) { $phases[$phase] } else { 'unknown' }
                    Line ('      phase={0}({1}) status=0x{2:X8} requested={3} assigned={4} reported={5} route={6} generation={7} flags=0x{8:X} platform=0x{9:X8} cleanupPlatform=0x{10:X8} cleanupRoute=0x{11:X8} uptime100ns={12}' -f $label,$phase,[BitConverter]::ToUInt32($blob,8),[BitConverter]::ToUInt32($blob,16),[BitConverter]::ToUInt32($blob,20),[BitConverter]::ToUInt32($blob,24),[BitConverter]::ToUInt32($blob,28),[BitConverter]::ToUInt64($blob,32),[BitConverter]::ToUInt32($blob,40),[BitConverter]::ToUInt32($blob,44),[BitConverter]::ToUInt32($blob,48),[BitConverter]::ToUInt32($blob,52),[BitConverter]::ToUInt64($blob,56))
                } else { Line '      <invalid USB role record header>' }
            }
            if ($field.Name -eq 'DeepIdleBootFlags' -and $field.Value -is [int] -and ($field.Value -band 2)) {
                Line '      Always-on timer was not active in the recorded CPU boot; deep idle was withheld.'
            }
            if ($field.Name -eq 'MtkSlot' -and $field.Value -is [byte[]] -and
                $field.Value.Length -eq 528 -and [BitConverter]::ToUInt32($field.Value,0) -eq 1) {
                $ring = $field.Value
                $sequence = [long][BitConverter]::ToUInt32($ring,4)
                $first = [Math]::Max([long]0,([long]$sequence - 32))
                $stepNames = @('','save complete','save busy','save DMA active','save rejected',
                               'save without host','restore complete','restore rejected',
                               'restore without host','restore requires reset')
                for ($i = $first; $i -lt $sequence; $i++) {
                    $offset = [int](16 + ($i % 32) * 16)
                    $tag = [BitConverter]::ToUInt32($ring,$offset+8)
                    if ($tag -lt 0x53500001 -or $tag -gt 0x53500009) { continue }
                    $code = [BitConverter]::ToUInt32($ring,$offset+4)
                    $ms = [BitConverter]::ToUInt32($ring,$offset+12)
                    Line ('      SD {0}: 0x{1:X8} at {2} ms since recorded boot' -f $stepNames[$tag-0x53500000],$code,$ms)
                }
            }
            if ($field.Name -match 'Status$' -and $display -match '0x(?:80000011|C0EE0202|C0EE0204)\b') {
                $busyEvidence.Add($entry.Path + ': ' + $field.Name + ' = ' + $display)
            }
        }
    } catch { Note $_ }
}
Line ''
Line '=== UFS exact StorPort diagnostic records ==='
$ufs = Join-Path $enum 'HANA678B'
if (Test-Path -LiteralPath $ufs) {
    foreach ($instance in Get-ChildItem -LiteralPath $ufs) {
        try {
            $base = Join-Path $instance.PSPath 'Device Parameters'
            if (-not (Test-Path -LiteralPath $base)) { continue }
            $candidates = @(Get-Item -LiteralPath $base) + @(Get-ChildItem -LiteralPath $base -Recurse -Depth 2 | Select-Object -First 32)
            foreach ($key in $candidates) {
                foreach ($n in @('MtkFindAdapter','MtkInit','MtkIo')) {
                    $v = $key.GetValue($n)
                    if ($null -ne $v) {
                        Line ('  ' + $key.Name + ' | ' + $n + ': ' + (BoardValue $n $v))
                    }
                }
            }
        } catch { Note $_ }
    }
}
Line ''
Line '=== Busy attribution ==='
Line 'Registry Busy fields can be historical and need an independent timestamp.'
if ($busyEvidence.Count -eq 0) { Line 'No persisted Busy evidence found; no inference about current ownership.' }
foreach ($e in $busyEvidence) { Line ('  ' + $e) }
if ($read['HANA6796:MtkConnPmicStage'] -eq 2 -and
    ((Value $read['HANA6796:MtkConnPmicStatus']) -match '0x(?:80000011|C0EE0204)\b')) {
    Line '  CONN: the saved PRM record shows an earlier LockModule refusal; it does not identify the owner or prove this start reached PRM.'
}
Line '  Owner/lease fields above are reported only if a driver persisted them; a running service is not evidence it owns the lock.'
Line '  Recent PnP events below are tied to this boot. Device registry values can outlive a boot.'
Line ''
Stage 'Windows version and boot time'
$boot = $null
try {
    $os = Get-CimInstance Win32_OperatingSystem -OperationTimeoutSec 5
    $boot = [datetime]$os.LastBootUpTime
    Line ('OS: ' + $os.Caption + ' ' + $os.Version + ' ' + $os.OSArchitecture)
    Line ('BootUtc: ' + $boot.ToUniversalTime().ToString('o'))
} catch { Note $_ }
# How the boot before this one ended: LK's reason and the reset status words that the
# firmware publishes (ResetReasonDxe). README-diagnostic-coverage.md tells how to read them.
try {
    foreach ($text in @((Get-CimInstance Win32_ComputerSystem -OperationTimeoutSec 5).OEMStringArray)) {
        if ($text -match '^T70Reset') { Line $text }
    }
} catch { Note $_ }
Line ''
function Print-DeviceProperties([string]$instance, [string[]]$names) {
    $keys = @($names | ForEach-Object { 'DEVPKEY_Device_' + $_ })
    $props = @{}
    try {
        Get-PnpDeviceProperty -InstanceId $instance -KeyName $keys -ErrorAction SilentlyContinue |
            ForEach-Object { if ($_.KeyName) { $props[$_.KeyName] = $_.Data } }
    } catch { Note $_ }
    foreach ($key in $keys) {
        Line ('    ' + $key.Substring(15) + ': ' + (Value $props[$key]))
    }
}
Stage 'present devices and problem properties'
Line '=== All present Windows devices ==='
$all = @()
try {
    $all = @(Get-PnpDevice -PresentOnly)
    Line ('Present node count: ' + $all.Count)
    foreach ($dev in ($all | Sort-Object Class,FriendlyName)) {
        # Report hardware class and binding identifiers, not arbitrary peripheral serial suffixes.
        $parts = $dev.InstanceId -split '\\',3
        $key = ($parts | Select-Object -First 2) -join '\'
        $label = if ($dev.InstanceId -match $idRe) { $dev.FriendlyName } else { $key }
        $code = $dev.ConfigManagerErrorCode
        Line ('  ' + $dev.Status + ' | ' + $dev.Class + ' | ' + $key + ' | ' + $label + ' | Code=' + (Value $code))
        if ($dev.Status -ne 'OK' -and $dev.InstanceId -notmatch $idRe) {
            Print-DeviceProperties $dev.InstanceId @('ProblemCode','ProblemStatus','DriverInfPath','DriverVersion','Service')
        }
    }
} catch { Note $_ }
Line ''
Stage 'T70 driver bindings'
Line '=== T70 ACPI nodes and selected drivers ==='
try {
    $nodes = @($all | Where-Object { $_.InstanceId -match $idRe -or $_.InstanceId -match $mtkIdRe })
    foreach ($id in $ids) {
        if (-not ($nodes | Where-Object { $_.InstanceId -match ('^ACPI\\' + $id + '\\') })) {
            Line ('Not enumerated: ' + $id)
        }
    }
    foreach ($n in $nodes) {
        Line ('Device: ' + $n.InstanceId + ' | ' + $n.FriendlyName + ' | ' + $n.Status)
        Print-DeviceProperties $n.InstanceId $prop
    }
} catch { Note $_ }
Line ''
function Read-BoundedDiagnosticKey([string]$path, [int]$limit) {
    if (-not (Test-Path -LiteralPath $path)) { Line ('Not present: ' + $path); return }
    try {
        $rootKey = Get-Item -LiteralPath $path
        $keys = @($rootKey) + @(Get-ChildItem -LiteralPath $path -Recurse -Depth 2 | Select-Object -First $limit)
        foreach ($key in $keys) {
            Line ('Key: ' + $key.Name)
            foreach ($name in ($key.GetValueNames() | Sort-Object | Select-Object -First 48)) {
                $v = $key.GetValue($name)
                if ($v -is [byte[]] -and $name -notmatch $boardBinary) { Line ('  ' + $name + ': <binary ' + $v.Length + ' bytes>') }
                else { Line ('  ' + $name + ': ' + (BoardValue $name $v)) }
            }
        }
        Line ('Registry snapshot: at most ' + $limit + ' child keys, depth 2; may persist across boots.')
    } catch { Note $_ }
}
Stage 'Mali and TPM detailed diagnostics'
Line '=== MediaTek GPU / VCU persisted power and start rings ==='
foreach ($id in @('HANA678E','HANA67C8')) {
    $root = Join-Path $enum $id
    if (-not (Test-Path -LiteralPath $root)) { Line ('Not enumerated: ' + $id); continue }
    try {
        foreach ($instance in Get-ChildItem -LiteralPath $root) {
            $parameters = Join-Path $instance.PSPath 'Device Parameters'
            if (-not (Test-Path -LiteralPath $parameters)) { continue }
            $ring = (Get-Item -LiteralPath $parameters).GetValue('Mt6789Record')
            $label = $id + '\' + $instance.PSChildName + ' Mt6789Record'
            if ($ring -is [byte[]] -and $ring.Length -eq 16384) {
                Line ($label + ' (16384 bytes, raw for offline validation): ' + ([BitConverter]::ToString($ring) -replace '-',''))
            } elseif ($null -eq $ring) { Line ($label + ': absent') }
            elseif ($ring -is [byte[]]) { Line ($label + ': unexpected byte count ' + $ring.Length) }
            else { Line ($label + ': unexpected registry value type') }
        }
    } catch { Note $_ }
}
Line '=== Mali existing per-device and current probe journal ==='
$gpu = Join-Path $enum 'HANA678E'
if (Test-Path -LiteralPath $gpu) {
    foreach ($instance in Get-ChildItem -LiteralPath $gpu) {
        Read-BoundedDiagnosticKey (Join-Path $instance.PSPath 'Device Parameters\maliwddm') 32
    }
}
$probe = 'Registry::HKEY_LOCAL_MACHINE\SYSTEM\CurrentControlSet\Services\maliwddm\Probe'
try {
    if (Test-Path -LiteralPath $probe) {
        $last = (Get-Item -LiteralPath $probe).GetValue('LastBootKey')
        Line ('Mali LastBootKey: ' + (Value $last))
        if ($last -is [string] -and $last -match '^Boot[0-9]+$') {
            Read-BoundedDiagnosticKey (Join-Path $probe $last) 48
        } else { Line 'No valid current probe journal name; not reading other boots.' }
    } else { Line 'Mali service probe journal absent.' }
} catch { Note $_ }
Line '=== FM, GNSS and sensor driver records ==='
foreach ($record in @(@('MTK\MT6789_FM','MtkFm'),@('MTK\MT6789_GNSS','MtkGnss'),@('ACPI\HANA67A0','MtkSensors'))) {
    $root = 'Registry::HKEY_LOCAL_MACHINE\SYSTEM\CurrentControlSet\Enum\' + $record[0]
    if (-not (Test-Path -LiteralPath $root)) { Line ('Not enumerated: ' + $record[0]); continue }
    foreach ($instance in Get-ChildItem -LiteralPath $root) {
        Read-BoundedDiagnosticKey (Join-Path $instance.PSPath ('Device Parameters\' + $record[1])) 4
    }
}
Line '=== TPM and TPM-WMI events from this boot ==='
if ($null -ne $boot) {
    foreach ($provider in @('Microsoft-Windows-TPM','Microsoft-Windows-TPM-WMI')) {
        try {
            Get-WinEvent -FilterHashtable @{LogName='System'; ProviderName=$provider; StartTime=$boot} -MaxEvents 24 |
                ForEach-Object {
                    $msg = [string]$_.Message
                    if ($msg.Length -gt 1400) { $msg = $msg.Substring(0,1400) + ' <truncated>' }
                    Line ('  ' + $_.TimeCreated.ToUniversalTime().ToString('o') + ' ' + $provider +
                          ' ID=' + $_.Id + ' Record=' + $_.RecordId + ': ' + (Value $msg))
                }
        } catch {
            if ($_.FullyQualifiedErrorId -like 'NoMatchingEventsFound*') { Line ('No matching records: ' + $provider) }
            else { Note $_ }
        }
    }
} else { Line 'Skipped: current boot time unavailable.' }
Line ''
Line '=== UFS power driver events from this boot ==='
if ($null -ne $boot) {
    $ufsEventFound = 0
    try {
        Get-WinEvent -FilterHashtable @{LogName='System'; Id=3952; StartTime=$boot} -MaxEvents 32 |
            ForEach-Object {
                $ev = $_
                $xml = [xml]$ev.ToXml()
                $node = $xml.SelectSingleNode("//*[local-name()='EventData']/*[local-name()='Binary']")
                if ($null -eq $node) { return }
                $hex = $node.InnerText -replace '\s',''
                # Classic I/O error records may prefix the driver payload with packet fields.
                if ($hex.Length -gt 2048 -or ($hex.Length % 2) -ne 0 -or $hex -notmatch '^[0-9a-f]+$') { return }
                for ($off=0; $off+224 -le $hex.Length; $off+=2) {
                    if ($hex.Substring($off,16) -ne '5550443101000000') { continue }
                    $payload = $hex.Substring($off,224)
                    $blob = New-Object byte[] 112
                    for ($i=0; $i -lt 112; $i++) {
                        $blob[$i] = [Convert]::ToByte($payload.Substring(2*$i,2),16)
                    }
                    $mask = [BitConverter]::ToUInt32($blob,20)
                    if ($mask -eq 0 -or $mask -gt 127) { continue }
                    $ufsEventFound++
                    Line ('  UFS power Record={0} UTC={1} sequence={2} target={3} flags=0x{4:X} phases=0x{5:X} completion=0x{6:X8}' -f $ev.RecordId,$ev.TimeCreated.ToUniversalTime().ToString('o'),[BitConverter]::ToUInt32($blob,8),[BitConverter]::ToUInt32($blob,12),[BitConverter]::ToUInt32($blob,16),$mask,[BitConverter]::ToUInt32($blob,24))
                    $phases = @('lower-power','miniport-query','miniport-operation','PRM','D3-preflight','D3-rollback','S4-cold-restore')
                    for ($i=0; $i -lt $phases.Count; $i++) {
                        if (($mask -band (1 -shl $i)) -eq 0) { continue }
                        $pos = 28+12*$i
                        Line ('    {0}: status=0x{1:X8} detail=0x{2:X8} raw=0x{3:X8}' -f $phases[$i],[BitConverter]::ToUInt32($blob,$pos),[BitConverter]::ToUInt32($blob,$pos+4),[BitConverter]::ToUInt32($blob,$pos+8))
                    }
                    Line ('    raw: ' + $payload)
                    break
                }
            }
    } catch {
        if ($_.FullyQualifiedErrorId -notlike 'NoMatchingEventsFound*') { Note $_ }
    }
    if (-not $ufsEventFound) { Line 'No UFS power record found; does not prove successful power transition.' }
} else { Line 'Skipped: current boot time unavailable.' }
Line ''
Stage 'installed driver services'
Line '=== Installed driver services (presence is not proof of load) ==='
$names = @($names + @('MtkAudio','MtkUsb','MtkUfsPower','MtkSd','MtkMali','MtkPmicWake') | Sort-Object -Unique)
try {
    $drivers = @{}
    Get-CimInstance Win32_SystemDriver -OperationTimeoutSec 5 -Property Name,State,StartMode |
        ForEach-Object { if ($names -contains $_.Name) { $drivers[$_.Name] = $_ } }
    foreach ($name in $names) {
        $drv = $drivers[$name]
        if ($drv) { Line ($name + ': State=' + $drv.State + ' StartMode=' + $drv.StartMode) }
        else { Line ($name + ': not registered') }
    }
} catch { Note $_ }
Line ''
Stage 'USB MTP user service and wake timer HAL registration'
try {
    $mtp = Get-CimInstance Win32_Service -Filter "Name='T70UsbMtp'" -OperationTimeoutSec 5
    if ($mtp) {
        Line ('T70UsbMtp: State=' + $mtp.State + ' StartMode=' + $mtp.StartMode +
              ' ExitCode=' + $mtp.ExitCode + ' ServiceSpecificExitCode=' + $mtp.ServiceSpecificExitCode)
    } else { Line 'T70UsbMtp user service not registered.' }
} catch { Note $_ }
try {
    $hal = 'HKLM:\SYSTEM\CurrentControlSet\Control\OsExtensionDatabase\VEN_MTKS&DEV_0001&REV_0001'
    if (Test-Path -LiteralPath $hal) {
        $halDll = (Get-Item -LiteralPath $hal).GetValue('HALExtension')
        Line ('MtkSystTimer HAL registration: ' + (Value $halDll) + ' (not proof of runtime execution)')
        $file = Join-Path $env:SystemRoot 'System32\HalExtMtkSyst.dll'
        if (Test-Path -LiteralPath $file) { Line ('MtkSystTimer DLL version: ' + (Get-Item -LiteralPath $file).VersionInfo.FileVersion) }
        else { Line 'MtkSystTimer DLL absent from System32.' }
    } else { Line 'MtkSystTimer HAL extension not registered.' }
} catch { Note $_ }
Line ''
Stage 'Kernel-PnP events'
Line '=== Kernel-PnP configuration events from this boot ==='
if ($null -eq $boot) {
    Line 'Skipped: current boot time could not be established.'
} else {
    $eventFilter = @{LogName='Microsoft-Windows-Kernel-PnP/Configuration'; StartTime=$boot; Id=@(400,410,411,420)}
    Line 'Scope: newest 256 records matching event IDs, before board filtering.'
    $found = 0
    try {
        Get-WinEvent -FilterHashtable $eventFilter -MaxEvents 256 | ForEach-Object {
            $ev = $_
            $xml = [xml]$ev.ToXml()
            $data = @{}
            foreach ($field in $xml.Event.EventData.Data) {
                $key = $field.GetAttribute('Name')
                if ($key) { $data[$key] = $field.InnerText }
            }
            if (([string]$data['DeviceInstanceId'] -match $idRe) -or ([string]$data['DeviceInstanceId'] -match $mtkIdRe)) {
                $found++
                Line ('Event ' + $ev.Id + ' Record ' + $ev.RecordId + ' UTC ' + $ev.TimeCreated.ToUniversalTime().ToString('o'))
                foreach ($key in @('DeviceInstanceId','DriverName','DriverVersion','ServiceName','Problem','Status','DriverRank','MatchingDeviceId')) {
                    if ($data.ContainsKey($key)) { Line ('  ' + $key + ': ' + (Value $data[$key])) }
                }
            }
        }
    } catch {
        if ($_.FullyQualifiedErrorId -notlike 'NoMatchingEventsFound*') { Note $_ }
    }
    if (-not $found) { Line 'No matching record returned; this does not indicate a successful start.' }
}
Line ''
Stage 'crash and BAT0 installation evidence'
Line '=== Crash evidence (last 24 hours; event time is not necessarily fault time) ==='
$sinceCrash = (Get-Date).AddHours(-24)
$crashFilters = @(
    @{LogName='System'; ProviderName='Microsoft-Windows-Kernel-Power'; Id=41; StartTime=$sinceCrash},
    @{LogName='System'; ProviderName='Microsoft-Windows-WER-SystemErrorReporting'; Id=1001; StartTime=$sinceCrash},
    @{LogName='System'; ProviderName='volmgr'; Id=@(46,161); StartTime=$sinceCrash}
)
$crashEvents = @(
    foreach ($filter in $crashFilters) {
        try { Get-WinEvent -FilterHashtable $filter -MaxEvents 12 }
        catch { if ($_.FullyQualifiedErrorId -notlike 'NoMatchingEventsFound*') { Note $_ } }
    }
)
foreach ($evt in ($crashEvents | Sort-Object TimeCreated)) {
    Line ('  UTC={0} provider={1} id={2} record={3}' -f $evt.TimeCreated.ToUniversalTime().ToString('o'),$evt.ProviderName,$evt.Id,$evt.RecordId)
    try {
        $xml = [xml]$evt.ToXml()
        $data = @{}
        foreach ($node in $xml.SelectNodes("//*[local-name()='EventData']/*[local-name()='Data']")) {
            $key = $node.GetAttribute('Name')
            if ($key) { $data[$key] = $node.InnerText }
        }
        if ($evt.Id -eq 41) {
            [uint32]$code = 0
            if ([uint32]::TryParse([string]$data['BugcheckCode'],[ref]$code)) {
                Line ('    BugcheckCode: {0} (0x{0:X8})' -f $code)
                if ($code -eq 0) { Line '    No bugcheck code recorded; this does not establish the cause.' }
            }
            foreach ($key in @('BugcheckParameter1','BugcheckParameter2','BugcheckParameter3','BugcheckParameter4')) {
                if ([string]$data[$key] -match '^0x[0-9a-f]{1,16}$') { Line ('    ' + $key + ': ' + $data[$key]) }
            }
        } elseif ($evt.Id -eq 1001) {
            if ([string]$data['param1'] -match '^0x[0-9a-f]{8}(?: \(0x[0-9a-f]{1,16}(?:,\s*0x[0-9a-f]{1,16}){3}\))?$') {
                Line ('    Bugcheck: ' + $data['param1'])
            }
            $dumpName = [IO.Path]::GetFileName([string]$data['param2'])
            if ($dumpName -match '^(?:[0-9-]+|MEMORY)\.dmp$') { Line ('    Dump name: ' + $dumpName) }
        }
    } catch { Note $_ }
}
if (-not $crashEvents.Count) { Line 'No matching recent event was read; this does not rule out a crash.' }
try {
    $dumpDir = Join-Path $env:SystemRoot 'Minidump'
    if (Test-Path -LiteralPath $dumpDir) {
        Get-ChildItem -LiteralPath $dumpDir -File -Filter '*.dmp' |
            Where-Object { $_.LastWriteTime -ge $sinceCrash } |
            Sort-Object LastWriteTime -Descending | Select-Object -First 12 |
            ForEach-Object { Line ('  Dump metadata: {0} bytes={1} modifiedUtc={2}' -f $_.Name,$_.Length,$_.LastWriteTimeUtc.ToString('o')) }
    }
} catch { Note $_ }
Line ''
Line '=== BAT0 SetupAPI section status (recent log tail; not proof of runtime load) ==='
try {
    $setupLog = Join-Path $env:SystemRoot 'INF\setupapi.dev.log'
    if (Test-Path -LiteralPath $setupLog) {
        $head = $null
        $last = New-Object 'System.Collections.Generic.List[string]'
        $capture = New-Object 'System.Collections.Generic.List[string]'
        foreach ($entry in (Get-Content -LiteralPath $setupLog -Tail 16000)) {
            if ($entry -match '^>>>\s+\[') {
                if ($head) { $last.Add(($capture -join ' | ') + ' | no exit status in captured section') }
                $capture.Clear()
                $head = $null
                if ($entry -match '(?i)\bACPI\\(?:HANA67AE|VEN_HANA&DEV_67AE)\\[0-9a-z&._-]+') {
                    $head = $Matches[0]
                    $capture.Add($head)
                }
                continue
            }
            if (-not $head) { continue }
            if ($entry -match '^\s*(?:>>>\s+Section start|<<<\s+Section end)\s+[0-9/:. -]+$') {
                $capture.Add($entry.Trim())
            } elseif ($entry -match '(?i)\b(?:InfFile|Inf Name|Driver INF Path)\s*[-:=]\s*(?:[^\\\r\n]*\\)*(oem[0-9]+\.inf|MtkBattery\.inf)\b' -and $capture.Count -lt 8) {
                $capture.Add('INF=' + $Matches[1])
            } elseif ($entry -match '(?i)^<<<\s+\[Exit status:\s*(SUCCESS|FAILURE(?:\(0x[0-9a-f]{1,8}\))?|0x[0-9a-f]{1,8})\s*\]') {
                $capture.Add('Exit=' + $Matches[1])
                $last.Add($capture -join ' | ')
                $head = $null
            }
        }
        if ($head) { $last.Add(($capture -join ' | ') + ' | no exit status in captured section') }
        if ($last.Count) { $last | Select-Object -Last 8 | ForEach-Object { Line ('  ' + $_) } }
        else { Line 'No BAT0 device installation section was found in the captured tail.' }
    } else { Line 'SetupAPI.dev.log unavailable.' }
} catch { Note $_ }
Line ''
Line ''
Stage 'sleep and wake events'
Line '=== Sleep and wake timeline from this boot ==='
if ($null -ne $boot) {
    $events = @(
        @{LogName='System'; ProviderName='Microsoft-Windows-Kernel-Power'; Id=@(42,107,506,507); StartTime=$boot},
        @{LogName='System'; ProviderName='Microsoft-Windows-Power-Troubleshooter'; Id=1; StartTime=$boot}
    )
    $power = @(
        foreach ($filter in $events) {
            try { Get-WinEvent -FilterHashtable $filter -MaxEvents 48 }
            catch { if ($_.FullyQualifiedErrorId -notlike 'NoMatchingEventsFound*') { Note $_ } }
        }
    )
    foreach ($evt in ($power | Sort-Object TimeCreated)) {
        Line ('  ' + $evt.TimeCreated.ToUniversalTime().ToString('o') + ' ' + $evt.ProviderName +
              ' ID=' + $evt.Id + ' record=' + $evt.RecordId)
    }
    if (-not $power.Count) { Line 'No matching records returned; this does not prove the platform entered low power.' }
} else { Line 'Skipped: current boot time could not be established.' }
Line 'End of report.'
Save-Partial
[IO.File]::Move($partial,$dest)
Write-Host ('Saved: ' + $dest)
