# SPDX-License-Identifier: BSD-2-Clause-Patent
[CmdletBinding()]
param([ValidateRange(1,60)][int]$Seconds = 15)
$ErrorActionPreference = 'Stop'
$CounterNames = @(
 'Build','RamMb','FwGpuSegment','SegmentMb','ScanOutAtStart','ScanOutSetting','ScanOutSoc','ScanOutIommu','Mt6789Resources','Mt6789Guard',
 'PanelDepth','PanelLevelFirmware','PanelBrightnessInterface','PanelState','Backlight','BacklightDuty',
 'BacklightEnable','BacklightOff','BacklightSets','BacklightRamps','AdapterPowerState','VsyncPeriod100ns',
 'TimingPixelRate','TdrCount','T_VisibleOff','T_VisibleOn','T_SourceVisible','T_FlipsInvisible',
 'T_Flips','T_FlipsScanned','T_Presents','T_PresentBltUsAvg','T_PresentBltMB',
 'T_FlipWaitUsAvg','T_FlipWaitUsMax','T_FlipCopyMsTotal','T_CopyDeferred',
 'T_FlipCopies','T_FlipCopySkips','T_FlipCopyUsAvg','T_FlipCopyUsMax','T_VsyncGapUsAvg',
 'T_VsyncGapUsMax','T_BacklightOff','T_BacklightSets','T_BacklightRamps','T_BacklightDuty',
 'CommitRotation','UpdatePathRotation','Fail_UpdatePathRotation','T_Rotation','T_RotFlipCopies','T_RotPresents'
)
$RotationCounterNames = @('CommitRotation','UpdatePathRotation','Fail_UpdatePathRotation','T_Rotation','T_RotFlipCopies','T_RotPresents')
$AllowedSteps = @(0x70,0x95,0xA9,0xC0,0xC1,0xC2,0xC3,0xC6,0xC7,0xAF,0xD0,0xD1,0xD4,0xB1,0xB2)

function Get-T70DisplayCounters($Key) {
    $values = [ordered]@{}
    if ($null -eq $Key) { return $values }
    foreach ($name in $CounterNames) {
        try {
            $value = $Key.GetValue($name,$null,[Microsoft.Win32.RegistryValueOptions]::DoNotExpandEnvironmentNames)
            if ($value -is [int] -or $value -is [uint32]) {
                $values[$name] = [BitConverter]::ToUInt32([BitConverter]::GetBytes([int]$value),0)
            }
        } catch {}
    }
    return $values
}

function Get-T70DisplayChanges([System.Collections.IDictionary]$Current,[System.Collections.IDictionary]$Previous) {
    $changes = New-Object 'System.Collections.Generic.List[string]'
    foreach ($name in $CounterNames) {
        if (-not $Current -or -not $Current.Contains($name)) { continue }
        [uint32]$value = $Current[$name]
        if ($null -eq $Previous -and $name -in $RotationCounterNames) { continue }
        if ($null -eq $Previous -or -not $Previous.Contains($name) -or [uint32]$Previous[$name] -ne $value) {
            if ($name -in @('CommitRotation','UpdatePathRotation','T_Rotation')) {
                $changes.Add(('{0}={1}deg' -f $name,$value))
            } elseif ($name -in @('RamMb','SegmentMb')) {
                $changes.Add(('{0}={1} MiB' -f $name,$value))
            } elseif ($name -eq 'FwGpuSegment') {
                $choice = switch ($value) {
                    0 { 'driver setting' }
                    1 { 'automatic' }
                    {$_ -in @(1024,1536,2048)} { "$_ MiB" }
                    default { 'unrecognized' }
                }
                $changes.Add(('FwGpuSegment={0} ({1})' -f $value,$choice))
            } elseif ($name -eq 'ScanOutAtStart') {
                $changes.Add(('ScanOutAtStart=0x{0:X8} mode={1} reason={2}' -f $value,($value -band 255),($value -shr 8)))
            } else { $changes.Add(('{0}=0x{1:X8}' -f $name,$value)) }
        }
    }
    return $changes.ToArray()
}

function ConvertFrom-T70DisplayRing([byte[]]$Bytes,[uint32]$After = 0) {
    if ($null -eq $Bytes -or $Bytes.Length -ne 16384) { throw 'Mt6789Record is not 16384 bytes.' }
    if ([BitConverter]::ToUInt32($Bytes,0) -ne 0x47523754 -or
        [BitConverter]::ToUInt16($Bytes,4) -ne 1 -or [BitConverter]::ToUInt16($Bytes,6) -ne 32 -or
        [BitConverter]::ToUInt16($Bytes,8) -ne 32 -or [BitConverter]::ToUInt16($Bytes,10) -ne 511) {
        throw 'Mt6789Record is not T7RG version 1.'
    }
    $next = [BitConverter]::ToUInt32($Bytes,12)
    $session = [BitConverter]::ToUInt32($Bytes,16)
    $events = New-Object 'System.Collections.Generic.List[object]'
    for ($slot = 0; $slot -lt 511; $slot++) {
        $offset = 32 + ($slot * 32)
        $sequence = [BitConverter]::ToUInt32($Bytes,$offset)
        if ($sequence -eq 0 -or $sequence -le $After -or $sequence -gt $next -or
            (($sequence - 1) % 511) -ne $slot -or $Bytes[$offset+5] -ne ($session -band 255)) { continue }
        $rawStep = [BitConverter]::ToUInt16($Bytes,$offset+6)
        $step = $rawStep -band 0x7FFF
        if ($Bytes[$offset+4] -ne 87 -or $step -notin $AllowedSteps) { continue }
        $values = @(
            [BitConverter]::ToUInt32($Bytes,$offset+16),
            [BitConverter]::ToUInt32($Bytes,$offset+20),
            [BitConverter]::ToUInt32($Bytes,$offset+24),
            [BitConverter]::ToUInt32($Bytes,$offset+28)
        )
        $events.Add([pscustomobject]@{
            Sequence=$sequence; Step=$step; Begin=(($rawStep -band 0x8000) -ne 0)
            Status=[BitConverter]::ToUInt32($Bytes,$offset+8)
            BootMs=[BitConverter]::ToUInt32($Bytes,$offset+12); Values=$values
        })
    }
    return [pscustomobject]@{ Next=$next; Session=$session; Events=@($events | Sort-Object Sequence) }
}

function Format-T70DisplayRecord($Event) {
    $value = $Event.Values
    $begin = if ($Event.Begin) { ' begin' } else { '' }
    $line = 'GPU seq={0} step=0x{1:X2}{2} status=0x{3:X8} bootMs={4}' -f
        $Event.Sequence,$Event.Step,$begin,$Event.Status,$Event.BootMs
    switch ($Event.Step) {
        0x70 { $details='DSTATE from={0} to={1} gpuUp={2} gpuPowered={3}' -f $value[0],$value[1],$value[2],$value[3] }
        0x95 {
            $target = if ($value[0] -band 1) { 'adapter' } else { 'child' }
            $state = if ($value[0] -band 2) { 'D0' } else { 'off' }
            $details='PANEL_POWER target={0} request={1} action={2} adapterOff={3} childOff={4} before={5} after={6}' -f
                $target,$state,$value[1],($value[2] -band 1),(($value[2] -shr 1) -band 1),($value[3] -band 255),($value[3] -shr 8)
        }
        0xA9 {
            $state = if ($value[0]) { 'D0' } else { 'leavingD0' }
            $details='SCAN_POWER state={0} mode={1} frameDone={2} why={3}' -f $state,$value[1],$value[2],$value[3]
        }
        0xC0 { $details='RPM_DECLARE enabled={0} components={1} latencyUs={2} residencyMs={3}' -f $value[0],$value[1],$value[2],$value[3] }
        0xAF { $details='SCAN_IOMMU event={0}' -f $value[0] }
        0xC1 { $details='RPM_F component={0} from={1} to={2} request={3} sinceAskUs={4}' -f
            ($value[0] -band 255),(($value[0] -shr 8) -band 255),(($value[0] -shr 16) -band 255),$value[2],$value[3] }
        0xC2 { $details='RPM_OFF reason={0} count={1} offUs={2} longestUs={3}' -f
            ($value[0] -band 255),$value[1],$value[2],$value[3] }
        0xC3 { $details='RPM_ON reason={0} count={1} onUs={2} sinceAskUs={3}' -f
            ($value[0] -band 255),$value[1],$value[2],$value[3] }
        0xC6 { $details='RPM_SLOW actualUs={0} declaredUs={1} count={2}' -f $value[0],$value[1],$value[2] }
        0xD0 { $details='DVFS_START requested={0} active={1} topRow={2}' -f
            ($value[0] -band 255),(($value[0] -shr 8) -band 255),$value[1] }
        0xD1 { $details='OPP from={0} to={1} shadow={2} waitUs={3}' -f
            ($value[0] -band 255),(($value[0] -shr 8) -band 255),[bool]($value[0] -band 0x800000),$value[3] }
        0xD4 { $details='OPP_SUMMARY changes={0} row={1} ceiling={2} loadPct={3} samples={4} periodMs={5}' -f
            $value[0],(($value[1] -shr 16) -band 255),($value[1] -shr 24),($value[2] -band 255),($value[2] -shr 16),$value[3] }
        0xC7 { $details='RPM_TDR heldResets={0} node={1} gpuPowered={2}' -f $value[0],$value[1],$value[2] }
        0xB1 { $details='SCAN_VISIBILITY visible={0} on={1} off={2} flips={3}' -f $value[0],$value[1],$value[2],$value[3] }
        0xB2 { $details='SCAN_PAINT flags=0x{0:X8} kind={1} offscreenWrites={2} flips={3}' -f $value[0],$value[1],$value[2],$value[3] }
    }
    return $line + ' ' + $details
}

function Get-T70DisplaySummary($Records) {
    $off=0; $on=0; $down=0; $wake=0; $blank=0; $show=0; $reset=0
    foreach ($r in $Records) {
        if ($r.Begin) { continue }
        $v=$r.Values
        switch ($r.Step) {
            0x95 {
                # PANEL_POWER is emitted after the request. Both old and new
                # states must be PNL_LIT and the monitor child must be on.
                if ($r.Status -eq 0 -and ($v[2] -band 2) -eq 0 -and $v[3] -eq 0) {
                    if ($v[0] -eq 1 -and $v[1] -eq 0) { $down++ }
                    if ($v[0] -eq 3) { $wake++ }
                }
                if (($v[0] -band 1) -eq 0) {
                    if (($v[0] -band 2) -ne 0) { $on++ } else { $off++ }
                }
            }
            0xB1 { if ($v[0]) { $show++ } else { $blank++ } }
            0xC7 { $reset++ }
        }
    }
    return "litAdapterIdle=$down litAdapterD0=$wake childOffRequests=$off childOnRequests=$on hide=$blank show=$show rpmTdr=$reset"
}

function Format-T70DisplayFailure($Event) {
    $provider = [string]$Event.ProviderName
    $id = [int]$Event.Id
    $level = [int]$Event.Level
    $allowed = ($provider -ceq 'Display' -and $id -eq 4101) -or
        ($provider -cin @('Microsoft-Windows-Dwm-Core','Microsoft-Windows-DxgKrnl') -and $level -ge 1 -and $level -le 3)
    if (-not $allowed) { return $null }
    return '{0} provider={1} event={2} level={3} record={4}' -f
        $Event.TimeCreated.ToUniversalTime().ToString('o'),$provider,$id,$level,$Event.RecordId
}



function ConvertFrom-T70HubStatus([byte[]]$Bytes) {
    # ScpBootDxe T7SC revision 1. No device identifiers or physical addresses.
    if ($null -eq $Bytes -or $Bytes.Length -ne 56 -or
        [Text.Encoding]::ASCII.GetString($Bytes,0,4) -cne 'T7SC' -or
        [BitConverter]::ToUInt32($Bytes,4) -ne 56 -or $Bytes[8] -ne 1 -or
        [Text.Encoding]::ASCII.GetString($Bytes,10,14) -cne 'T70PROT70SCP01') {
        throw 'Invalid T7SC header.'
    }
    $sum=0
    foreach ($b in $Bytes) { $sum+=$b }
    if ($sum -band 255) { throw 'Invalid T7SC checksum.' }
    $step=[BitConverter]::ToUInt32($Bytes,36)
    $status=[BitConverter]::ToInt32($Bytes,40)
    $flags=[BitConverter]::ToUInt32($Bytes,44)
    $names=@('none','map','table','image','calibration','resource','mpu','release','ready','sync','running','sleep','done','power')
    $stage=if ($step -lt $names.Count) { $names[$step] } else { "unknown-$step" }
    $handoff=($step -eq 12 -and $status -eq 0 -and ($flags -band 255) -eq 255)
    $detail=''
    $index=($flags -shr 8) -band 3
    if ($step -eq 9 -and $status -lt 0 -and $index -gt 0) {
        $detail=' syncMHz=' + @(0,250,330,400)[$index]
        if ($status -eq -11) { $detail += ' requestPending=' + [bool]($flags -band 0x400) }
    }
    return ('T7SC stage={0} status={1} flags=0x{2:X8} readyMs={3} smc=0x{4:X8} startupComplete={5}{6}' -f
        $stage,$status,$flags,[BitConverter]::ToUInt32($Bytes,48),[BitConverter]::ToUInt32($Bytes,52),$handoff,$detail)
}

function Read-T70AcpiTable([uint32]$Id,[byte[]]$Buffer) {
    if (-not ('T70.HubFirmware' -as [type])) {
        Add-Type -Namespace T70 -Name HubFirmware -MemberDefinition @'
[System.Runtime.InteropServices.DllImport("kernel32.dll")]
public static extern uint GetSystemFirmwareTable(uint provider, uint id,
    [System.Runtime.InteropServices.Out] byte[] buffer, uint size);
'@
    }
    return [T70.HubFirmware]::GetSystemFirmwareTable(0x41435049,$Id,$Buffer,$Buffer.Length)
}

function Get-T70HubStatus {
    try {
        $bytes=[byte[]]::new(56)
        $length=Read-T70AcpiTable 0x43533754 $bytes
        if ($length -eq 0) { return 'T7SC absent or inaccessible.' }
        if ($length -ne $bytes.Length) { return 'Unexpected T7SC size.' }
        return ConvertFrom-T70HubStatus $bytes
    } catch { return 'T7SC unavailable or invalid.' }
}

function ConvertFrom-T70OpticalBootStatus([byte[]]$Bytes) {
    if ($null -eq $Bytes -or $Bytes.Length -notin 60,68,80 -or
        [Text.Encoding]::ASCII.GetString($Bytes,0,4) -cne 'T7SO' -or
        [BitConverter]::ToUInt32($Bytes,4) -ne $Bytes.Length -or
        ($Bytes.Length -eq 60 -and $Bytes[8] -notin 1,2) -or
        ($Bytes.Length -eq 68 -and $Bytes[8] -ne 3) -or
        ($Bytes.Length -eq 80 -and $Bytes[8] -ne 4) -or
        [Text.Encoding]::ASCII.GetString($Bytes,10,14) -cne 'T70PROT70OPT01') {
        throw 'Invalid T7SO header.'
    }
    $sum=0
    foreach ($byte in $Bytes) { $sum+=$byte }
    if ($sum -band 255) { throw 'Invalid T7SO checksum.' }

    $flags=[BitConverter]::ToUInt32($Bytes,36)
    $pinModes=[BitConverter]::ToUInt32($Bytes,40)
    $deviceId=[BitConverter]::ToUInt32($Bytes,44)
    $known=@(0,0x7F,0xFFFF,0xFFFFF,0xFFFFF)[$Bytes[8]]
    if (($flags -band $known) -ne $flags -or
        (($flags -band 0x7C) -ne 0 -and ($flags -band 2) -eq 0) -or
        (($flags -band 0x31878) -ne 0 -and ($flags -band 4) -eq 0) -or
        (($flags -band 0xC700) -ne 0 -and ($flags -band 0x80) -eq 0) -or
        (($flags -band 1) -ne 0 -and $pinModes -gt 255) -or
        (($flags -band 0x408) -ne 0 -and $deviceId -gt 255)) {
        throw 'Invalid T7SO fields.'
    }
    $pins=if ($flags -band 1) {
        'gpio148={0} gpio149={1} expected=2/2' -f ($pinModes -band 15),($pinModes -shr 4)
    } else { 'pinModes=unknown' }
    $line='T7SO {0} loggerDescriptor={1} logSnapshot={2}' -f $pins,[bool]($flags -band 2),[bool]($flags -band 4)
    if ($flags -band 8) { $line+=' deviceId=0x{0:X2}' -f $deviceId }
    if ($flags -band 16) { $line+=' probeStatus=' + [BitConverter]::ToInt32($Bytes,48) }
    if ($flags -band 32) { $line+=' i2cStatus=' + [BitConverter]::ToInt32($Bytes,52) }
    if ($flags -band 64) { $line+=' registerStatus=' + [BitConverter]::ToInt32($Bytes,56) }
    if ($Bytes[8] -ge 2) {
        $line+=' lateSample=' + [bool]($flags -band 0x2000)
        if ($flags -band 0x80) {
            $line+=' probeEntered={0} busConfigured={1}' -f [bool]($flags -band 0x100),[bool]($flags -band 0x200)
            if ($flags -band 0x200) { $line+=' stockBusAddressEint=' + [bool]($flags -band 0x8000) }
            if ($flags -band 0x400) { $line+=' acceptedId=0x{0:X2} sensorInitialized={1}' -f $deviceId,[bool]($flags -band 0x4000) }
        } else { $line+=' probeState=unavailable' }
        if ($flags -band 0x800) { $line+=' moduleInitFailed=True' }
        if ($flags -band 0x1000) { $line+=' boardKeyMissing=True' }
    }
    if ($Bytes[8] -ge 3) {
        $line+=' bootLogger={0} dramSnapshot={1}' -f [bool]($flags -band 0x40000),[bool]($flags -band 0x80000)
    }
    if ($flags -band 0x10000) { $line+=' controllerAck=0x{0:X}' -f [BitConverter]::ToUInt32($Bytes,60) }
    if ($flags -band 0x20000) { $line+=' controllerBus=0x{0:X}' -f [BitConverter]::ToUInt32($Bytes,64) }
    if ($Bytes[8] -eq 4) {
        $policy=[BitConverter]::ToUInt32($Bytes,68)
        $on=[BitConverter]::ToUInt32($Bytes,72)
        $started=[BitConverter]::ToUInt32($Bytes,76)
        if (($policy -band 7) -ne $policy -or ($on -band $policy) -ne $on -or
            ($started -band $on) -ne $started) { throw 'Invalid T7SO stock I/O rails.' }
        $names=@('vio18','vaux18','vio28')
        foreach ($i in 0..2) {
            $bit=1 -shl $i
            if (($policy -band $bit) -eq 0) { continue }
            $state=if ($started -band $bit) { 'enabledAtBoot' } elseif ($on -band $bit) { 'alreadyOn' } else { 'unconfirmed' }
            $line+=' {0}={1}' -f $names[$i],$state
        }
    }
    return $line
}

function Get-T70OpticalBootStatus {
    try {
        $bytes=[byte[]]::new(80)
        $length=Read-T70AcpiTable 0x4F533754 $bytes
        if ($length -eq 0) { return 'T7SO absent or inaccessible.' }
        if ($length -in 60,68) { $bytes=[byte[]]$bytes[0..($length - 1)] }
        elseif ($length -ne $bytes.Length) { return 'Unexpected T7SO size.' }
        return ConvertFrom-T70OpticalBootStatus $bytes
    } catch { return 'T7SO unavailable or invalid.' }
}

function ConvertFrom-T70AutoRotationFlags([uint32]$State) {
    if ($State -eq 0) { return 'AR_ENABLED' }
    $flags = New-Object 'System.Collections.Generic.List[string]'
    foreach ($entry in @(
        [pscustomobject]@{Bit=0x01;Name='AR_DISABLED'},
        [pscustomobject]@{Bit=0x02;Name='AR_SUPPRESSED'},
        [pscustomobject]@{Bit=0x04;Name='AR_REMOTESESSION'},
        [pscustomobject]@{Bit=0x08;Name='AR_MULTIMON'},
        [pscustomobject]@{Bit=0x10;Name='AR_NOSENSOR'},
        [pscustomobject]@{Bit=0x20;Name='AR_NOT_SUPPORTED'},
        [pscustomobject]@{Bit=0x40;Name='AR_DOCKED'},
        [pscustomobject]@{Bit=0x80;Name='AR_LAPTOP'}
    )) {
        if (($State -band [uint32]$entry.Bit) -ne 0) { $flags.Add($entry.Name) }
    }
    $unknown = $State -band [uint32]4294967040
    if ($unknown -ne 0) { $flags.Add(('UNKNOWN_0x{0:X8}' -f $unknown)) }
    return $flags -join '|'
}

function Get-T70AutoRotationState {
    try {
        if ($null -eq ('T70DisplayAutoRotationNative' -as [type])) {
            Add-Type -TypeDefinition @'
using System.Runtime.InteropServices;
public static class T70DisplayAutoRotationNative {
    [DllImport("user32.dll", ExactSpelling = true, SetLastError = true)]
    public static extern bool GetAutoRotationState(out uint state);
}
'@ -ErrorAction Stop
        }
        [uint32]$state = 0
        if ([T70DisplayAutoRotationNative]::GetAutoRotationState([ref]$state)) {
            return [pscustomobject]@{Available=$true; State=$state; Flags=(ConvertFrom-T70AutoRotationFlags $state)}
        }
    } catch {}
    return [pscustomobject]@{Available=$false; State=$null; Flags='unavailable'}
}

# GetCurrentOrientation can block for seconds on a stationary tablet.
# WinRT returns a registration token that Register-ObjectEvent cannot
# remove. Keep the newest event per sender using a managed delegate.
# A WinRT callback thread has no PowerShell runspace.
function Start-T70OrientationWatch([type]$SensorType) {
    try {
        if ($null -eq $SensorType) {
            Add-Type -AssemblyName System.Runtime.WindowsRuntime -ErrorAction Stop
            $SensorType = [Windows.Devices.Sensors.SimpleOrientationSensor,Windows.Devices.Sensors,ContentType=WindowsRuntime]
        }
        $sensor = $SensorType::GetDefault()
        if ($null -eq $sensor) { return [pscustomobject]@{Status='not-present'} }
        $eventInfo = $SensorType.GetEvent('OrientationChanged')
        $latest = [System.Collections.Concurrent.ConcurrentDictionary[object,object]]::new()
        $handler = [Delegate]::CreateDelegate($eventInfo.EventHandlerType,$latest,$latest.GetType().GetMethod('set_Item'))
        $watch = [pscustomobject]@{
            Status='pending'; Sensor=$sensor; Latest=$latest
            Remove=$eventInfo.GetRemoveMethod(); Token=$handler
        }
        $token = $eventInfo.GetAddMethod().Invoke($sensor,@($handler))
        # Ordinary .NET events use the handler itself for removal.
        if ($null -ne $token) { $watch.Token=$token }
        return $watch
    } catch { return [pscustomobject]@{Status='unavailable'} }
}

function Get-T70SimpleOrientation($Watch) {
    if (!$Watch) { return 'unavailable' }
    if (!$Watch.Latest -or !$Watch.Latest.Count) { return $Watch.Status }
    try { return [string]@($Watch.Latest.Values)[0].Orientation }
    catch { return 'unavailable' }
}

function Stop-T70OrientationWatch($Watch) {
    if (!$Watch -or !$Watch.Sensor) { return }
    try { $null=$Watch.Remove.Invoke($Watch.Sensor,@($Watch.Token)) }
    catch { Write-Warning 'Could not unsubscribe from orientation events.' }
    $Watch.Sensor=$null
}

function Get-T70SensorPnpState {
    $keyPath = 'SYSTEM\CurrentControlSet\Enum\ACPI\HANA67A0\0'
    $enumerated = $false
    $service = 'unknown'
    $present = $null
    $status = 'unavailable'
    $problem = 'unknown'
    $registry = $null
    $deviceKey = $null
    try {
        $registry = [Microsoft.Win32.RegistryKey]::OpenBaseKey(
            [Microsoft.Win32.RegistryHive]::LocalMachine,[Microsoft.Win32.RegistryView]::Registry64)
        $deviceKey = $registry.OpenSubKey($keyPath,$false)
        if ($deviceKey) {
            $enumerated = $true
            $serviceValue = $deviceKey.GetValue('Service',$null,[Microsoft.Win32.RegistryValueOptions]::DoNotExpandEnvironmentNames)
            if ($null -ne $serviceValue) { $service = [string]$serviceValue }
        }
    } catch {} finally {
        if ($deviceKey) { $deviceKey.Close() }
        if ($registry) { $registry.Close() }
    }
    try {
        $device = @(Get-PnpDevice -PresentOnly -InstanceId 'ACPI\HANA67A0\0' -ErrorAction Stop)
        if ($device.Count -gt 0) {
            $present = $true
            $status = [string]$device[0].Status
            foreach ($propertyName in @('ConfigManagerErrorCode','ProblemCode','Problem')) {
                $property = $device[0].PSObject.Properties[$propertyName]
                if ($null -ne $property -and $null -ne $property.Value) {
                    $problem = [string]$property.Value
                    break
                }
            }
        } elseif ($enumerated) {
            $present = $false
            $status = 'not-present'
        } else {
            $status = 'not-enumerated'
        }
    } catch {
        if (-not $enumerated) { $status = 'unavailable' }
    }
    return [pscustomobject]@{Enumerated=$enumerated;Present=$present;Status=$status;Problem=$problem;Service=$service}
}

function Get-T70SensorDiagBitsetWords([byte[]]$Bytes,[int]$Offset) {
    $words = [uint32[]]::new(3)
    for ($index = 0; $index -lt $words.Length; $index++) {
        $words[$index] = [BitConverter]::ToUInt32($Bytes,$Offset + (4 * $index))
    }
    return $words
}

function Get-T70SensorDiagWireTypes([uint32[]]$Words) {
    $types = New-Object 'System.Collections.Generic.List[int]'
    for ($type = 1; $type -le 68; $type++) {
        $wordIndex = [int][Math]::Floor($type / 32)
        $bitIndex = $type % 32
        if (([uint64]$Words[$wordIndex] -band ([uint64]1 -shl $bitIndex)) -ne 0) {
            $types.Add($type)
        }
    }
    return $types.ToArray()
}

function Get-T70SensorDiagTypeName([int]$Type) {
    switch ($Type) {
        1 { 'accelerometer' }
        2 { 'magnetometer' }
        3 { 'orientation' }
        4 { 'gyroscope' }
        5 { 'ambient light' }
        6 { 'pressure' }
        8 { 'proximity' }
        9 { 'gravity' }
        10 { 'linear acceleration' }
        11 { 'rotation vector' }
        14 { 'uncalibrated magnetometer' }
        15 { 'game rotation vector' }
        16 { 'uncalibrated gyroscope' }
        17 { 'significant motion' }
        18 { 'step detector' }
        19 { 'step counter' }
        20 { 'geomagnetic rotation vector' }
        22 { 'tilt' }
        23 { 'wake gesture' }
        24 { 'glance gesture' }
        25 { 'pick-up gesture' }
        27 { 'device orientation' }
        29 { 'stationary detection' }
        30 { 'motion detection' }
        35 { 'uncalibrated accelerometer' }
        36 { 'hinge angle' }
        55 { 'vendor 55 (RGBW on supported models)' }
        56 { 'vendor 56 (gyroscope temperature on supported models)' }
        57 { 'vendor 57 (SAR proximity on supported models)' }
        0 { 'none' }
        default { 'wire sensor' }
    }
}

function Format-T70SensorDiagWireTypes([int[]]$Types) {
    if ($null -eq $Types -or $Types.Count -eq 0) { return 'none' }
    return (@($Types | ForEach-Object {
        '{0} {1}' -f $_,(Get-T70SensorDiagTypeName $_)
    }) -join ', ')
}

function Get-T70SensorDiagStatusName([int]$Status) {
    switch ($Status.ToString('X8')) {
        '00000000' { 'STATUS_SUCCESS' }
        '80070079' { 'HRESULT_FROM_WIN32(ERROR_SEM_TIMEOUT)' }
        'C000000D' { 'STATUS_INVALID_PARAMETER' }
        'C000009A' { 'STATUS_INSUFFICIENT_RESOURCES' }
        'C00000B5' { 'STATUS_IO_TIMEOUT' }
        default { 'unknown' }
    }
}

function ConvertFrom-T70SensorDiag([byte[]]$Bytes) {
    if ($null -eq $Bytes -or $Bytes.Length -lt 0xA0) { throw 'MtkSensorsDiag is truncated.' }
    if ([BitConverter]::ToUInt32($Bytes,0) -ne 0x44534E53) { throw 'MtkSensorsDiag magic is invalid.' }
    $version = [BitConverter]::ToUInt16($Bytes,4)
    $layout = switch ($version) { 1 {0xA0} 2 {0xB0} 3 {0xC0} 4 {0xC8} 5 {0xE0} 6 {0x120} default {throw 'MtkSensorsDiag version is unsupported.'} }
    $declared = [BitConverter]::ToUInt16($Bytes,6)
    if ($declared -ne $layout -or $Bytes.Length -lt $layout) { throw 'MtkSensorsDiag size is invalid or truncated.' }
    $u32 = { param([int]$Offset) [BitConverter]::ToUInt32($Bytes,$Offset) }
    $stages = @('none','resources mapped','interrupt created','READY answered','memory shared',
        'time synchronised','sensor list read','calibration restored','sensors created','D0','left D0','released')
    $stageCode = & $u32 0x0C
    $failedCode = & $u32 0x14
    $created = & $u32 0x28
    $started = & $u32 0x2C
    $enabled = & $u32 0x30
    $list = & $u32 0x1C
    $listedWireTypes = @()
    $zeroGainMask = $null
    $createdByType = $null
    $reportedByType = $null
    $registrationFailed = $null
    $zeroGainWireTypes = @()
    $createdWireTypes = @()
    $reportedWireTypes = @()
    $registrationFailedWireTypes = @()
    if ($version -ge 6) {
        $listedWireTypes = @(Get-T70SensorDiagWireTypes (Get-T70SensorDiagBitsetWords $Bytes 0x1C))
        $zeroGainMask = @(Get-T70SensorDiagBitsetWords $Bytes 0xE8)
        $createdByType = @(Get-T70SensorDiagBitsetWords $Bytes 0xF4)
        $reportedByType = @(Get-T70SensorDiagBitsetWords $Bytes 0x100)
        $registrationFailed = @(Get-T70SensorDiagBitsetWords $Bytes 0x10C)
        $zeroGainWireTypes = @(Get-T70SensorDiagWireTypes $zeroGainMask)
        $createdWireTypes = @(Get-T70SensorDiagWireTypes $createdByType)
        $reportedWireTypes = @(Get-T70SensorDiagWireTypes $reportedByType)
        $registrationFailedWireTypes = @(Get-T70SensorDiagWireTypes $registrationFailed)
    }
    $orientationBit = [uint32](1 -shl 11)
    $stage = if ($stageCode -lt $stages.Count) { $stages[$stageCode] } else { 'unknown' }
    $failed = if ($failedCode -eq 0) { 'none' } elseif ($failedCode -lt $stages.Count) { $stages[$failedCode] } else { 'unknown' }
    return [pscustomobject]@{
        Version=$version; Bytes=$declared; Writes=(& $u32 0x08)
        Stage=$stage; StageCode=$stageCode; StageStatus=(& $u32 0x10)
        FailedStage=$failed; FailedStageCode=$failedCode; FailedStatus=(& $u32 0x18)
        ListCount=(& $u32 0x74); CreatedMask=$created; StartedMask=$started; EnabledMask=$enabled
        AccelListed=(($list -band 2) -ne 0); OrientationListed=(($list -band (1 -shl 27)) -ne 0)
        SimpleOrientationCreated=(($created -band $orientationBit) -ne 0)
        SimpleOrientationStarted=(($started -band $orientationBit) -ne 0)
        SimpleOrientationEnabled=(($enabled -band $orientationBit) -ne 0)
        TickMs=(& $u32 0x9C); Acks=(& $u32 0x38); LastCommand=(& $u32 0x64)
        Interrupts=(& $u32 0x34); AckTimeouts=(& $u32 0x3C); Refused=(& $u32 0x40)
        DataNotifies=(& $u32 0x48); RingCorrupt=(& $u32 0x54); Reports=(& $u32 0x5C)
        ReadyWaitMs=(& $u32 0x68); D0Entries=(& $u32 0x6C); D0Exits=(& $u32 0x70)
        AwakeTransactions=$(if ($version -ge 3) { & $u32 0xB0 })
        AwakeAcquireStatus=$(if ($version -ge 3) { & $u32 0xB4 })
        AwakeReleaseStatus=$(if ($version -ge 3) { & $u32 0xB8 })
        AwakeErrors=$(if ($version -ge 3) { & $u32 0xBC })
        AwakeOpenStatus=$(if ($version -ge 4) { & $u32 0xC0 })
        AwakeAcquireRequests=$(if ($version -ge 4) { & $u32 0xC4 })
        ReadyTxCount=$(if ($version -ge 5) { & $u32 0xC8 })
        ReadyTxStatus=$(if ($version -ge 5) { & $u32 0xCC })
        ReadyTxHeader=$(if ($version -ge 5) { & $u32 0xD0 })
        ReadyTxSet=$(if ($version -ge 5) { & $u32 0xD4 })
        ReadyWaitTxSet=$(if ($version -ge 5) { & $u32 0xD8 })
        ReadyWaitRxSet=$(if ($version -ge 5) { & $u32 0xDC })
        ListedWireTypes=$listedWireTypes
        ListRequests=$(if ($version -ge 6) { & $u32 0xE0 })
        ListReplies=$(if ($version -ge 6) { & $u32 0xE4 })
        ZeroGainMask=$zeroGainMask; ZeroGainWireTypes=$zeroGainWireTypes
        CreatedByType=$createdByType; CreatedWireTypes=$createdWireTypes
        ReportedByType=$reportedByType; ReportedWireTypes=$reportedWireTypes
        RegistrationFailed=$registrationFailed; RegistrationFailedWireTypes=$registrationFailedWireTypes
        LastRegistrationStatus=$(if ($version -ge 6) { [BitConverter]::ToInt32($Bytes,0x118) })
        LastRegistrationType=$(if ($version -ge 6) { & $u32 0x11C })
    }
}

function Get-T70SensorDiag {
    $registry = $null
    $key = $null
    try {
        $registry = [Microsoft.Win32.RegistryKey]::OpenBaseKey(
            [Microsoft.Win32.RegistryHive]::LocalMachine,[Microsoft.Win32.RegistryView]::Registry64)
        $key = $registry.OpenSubKey(
            'SYSTEM\CurrentControlSet\Enum\ACPI\HANA67A0\0\Device Parameters\MtkSensors',$false)
        if ($null -eq $key) { return $null }
        $raw = [byte[]]$key.GetValue('MtkSensorsDiag',$null,[Microsoft.Win32.RegistryValueOptions]::DoNotExpandEnvironmentNames)
        if ($null -eq $raw) { return $null }
        return ConvertFrom-T70SensorDiag $raw
    } catch {
        return $null
    } finally {
        if ($key) { $key.Close() }
        if ($registry) { $registry.Close() }
    }
}

function Add-T70AutoRotationSnapshot([System.Collections.Generic.List[string]]$Lines,[string]$Label,$Watch) {
    try {
        $state = Get-T70AutoRotationState
        if ($state.Available) {
            $Lines.Add(('AutoRotation {0} GetAutoRotationState=0x{1:X8} flags={2}' -f $Label,$state.State,$state.Flags))
        } else {
            $Lines.Add(('AutoRotation {0} GetAutoRotationState=unavailable' -f $Label))
        }
    } catch { $Lines.Add(('AutoRotation {0} GetAutoRotationState=unavailable' -f $Label)) }
    try {
        $Lines.Add(('SimpleOrientationSensor {0} orientation={1}' -f $Label,(Get-T70SimpleOrientation $Watch)))
    } catch { $Lines.Add(('SimpleOrientationSensor {0} orientation=unavailable' -f $Label)) }
    try {
        $pnp = Get-T70SensorPnpState
        $presentText = if ($null -eq $pnp.Present) { 'unknown' } else { $pnp.Present.ToString().ToLowerInvariant() }
        $Lines.Add(('HANA67A0 PnP {0} enumerated={1} present={2} status={3} problem={4} service={5}' -f
            $Label,$pnp.Enumerated.ToString().ToLowerInvariant(),$presentText,$pnp.Status,$pnp.Problem,$pnp.Service))
    } catch { $Lines.Add(('HANA67A0 PnP {0} unavailable' -f $Label)) }
    try {
        $diag = Get-T70SensorDiag
        if ($null -eq $diag) {
            $Lines.Add(('MtkSensorsDiag {0} unavailable or invalid' -f $Label))
        } else {
            $Lines.Add(('MtkSensorsDiag {0} v={1} bytes={2} writes={3} stage={4}({5}) status=0x{6:X8} firstFailure={7}({8})/0x{9:X8} simpleOrientationCreated={10} simpleOrientationStarted={11} simpleOrientationEnabled={12} listCount={13} reports={14} dataNotifies={15} ackTimeouts={16} refused={17} ringCorrupt={18} d0Entries={19} d0Exits={20} accelListed={21} orientationListed={22}' -f
                $Label,$diag.Version,$diag.Bytes,$diag.Writes,$diag.Stage,$diag.StageCode,$diag.StageStatus,
                $diag.FailedStage,$diag.FailedStageCode,$diag.FailedStatus,$diag.SimpleOrientationCreated,
                $diag.SimpleOrientationStarted,$diag.SimpleOrientationEnabled,$diag.ListCount,$diag.Reports,
                $diag.DataNotifies,$diag.AckTimeouts,$diag.Refused,$diag.RingCorrupt,$diag.D0Entries,$diag.D0Exits,$diag.AccelListed,$diag.OrientationListed))
            $Lines.Add(('SCP control {0} snapshotTickMs={1} acks={2} ackTimeouts={3} lastType={4} lastCommand={5}' -f
                $Label,$diag.TickMs,$diag.Acks,$diag.AckTimeouts,($diag.LastCommand -shr 8),($diag.LastCommand -band 255)))
            if ($diag.Version -ge 3) {
                $Lines.Add(('SCP awake {0} transactions={1} acquire=0x{2:X8} release=0x{3:X8} errors={4}' -f
                    $Label,$diag.AwakeTransactions,$diag.AwakeAcquireStatus,$diag.AwakeReleaseStatus,$diag.AwakeErrors))
            }
            if ($diag.Version -ge 4) {
                $Lines.Add(('SCP target {0} open=0x{1:X8} acquireRequests={2}' -f
                    $Label,$diag.AwakeOpenStatus,$diag.AwakeAcquireRequests))
            }
            if ($diag.Version -ge 5) {
                $Lines.Add(('SCP READY {0} sends={1} sendStatus=0x{2:X8} header=0x{3:X8} setAfterSend=0x{4:X8} setAfterWait=0x{5:X8} receiveAfterWait=0x{6:X8}' -f
                    $Label,$diag.ReadyTxCount,$diag.ReadyTxStatus,$diag.ReadyTxHeader,$diag.ReadyTxSet,$diag.ReadyWaitTxSet,$diag.ReadyWaitRxSet))
            }
            if ($diag.Version -ge 6) {
                $Lines.Add(('Sensor wire IDs {0} listed=[{1}] created=[{2}] reported=[{3}] registrationFailed=[{4}] zeroGain=[{5}]' -f
                    $Label,(Format-T70SensorDiagWireTypes $diag.ListedWireTypes),
                    (Format-T70SensorDiagWireTypes $diag.CreatedWireTypes),
                    (Format-T70SensorDiagWireTypes $diag.ReportedWireTypes),
                    (Format-T70SensorDiagWireTypes $diag.RegistrationFailedWireTypes),
                    (Format-T70SensorDiagWireTypes $diag.ZeroGainWireTypes)))
                $Lines.Add(('Sensor list {0} requests={1} replies={2} lastRegistrationStatus=0x{3:X8}({4}) lastRegistrationType={5} {6}' -f
                    $Label,$diag.ListRequests,$diag.ListReplies,$diag.LastRegistrationStatus,
                    (Get-T70SensorDiagStatusName $diag.LastRegistrationStatus),$diag.LastRegistrationType,
                    (Get-T70SensorDiagTypeName $diag.LastRegistrationType)))
            }
        }
    } catch { $Lines.Add(('MtkSensorsDiag {0} unavailable or invalid' -f $Label)) }
}

function Get-T70DisplayBinding {
    $registry = [Microsoft.Win32.RegistryKey]::OpenBaseKey(
        [Microsoft.Win32.RegistryHive]::LocalMachine,[Microsoft.Win32.RegistryView]::Registry64)
    $service = $null
    $version = $null
    try {
        $device = $registry.OpenSubKey('SYSTEM\CurrentControlSet\Enum\ACPI\HANA678E\0',$false)
        if ($device) {
            try {
                $service = [string]$device.GetValue('Service')
                $reference = [string]$device.GetValue('Driver')
                if ($reference -match '\A\{[0-9A-Fa-f-]{36}\}\\[0-9]+\z') {
                    $class = $registry.OpenSubKey(('SYSTEM\CurrentControlSet\Control\Class\' + $reference),$false)
                    if ($class) { try { $version=[string]$class.GetValue('DriverVersion') } finally { $class.Close() } }
                }
            } finally { $device.Close() }
        }
    } finally { $registry.Close() }
    $present = $false
    $status = 'Unavailable'
    $problem = $null
    try {
        $device = Get-PnpDevice -PresentOnly -InstanceId 'ACPI\HANA678E\0' -ErrorAction Stop
        if ($null -ne $device) {
            $present = $true
            $status = [string]$device.Status
            if ($null -ne $device.ConfigManagerErrorCode) { $problem=[uint32]$device.ConfigManagerErrorCode }
        }
    } catch {}
    return [pscustomobject]@{ Present=$present; Status=$status; Problem=$problem; Service=$service; Version=$version }
}

function Get-T70DisplayReportPath {
    $folder = [Environment]::GetFolderPath([Environment+SpecialFolder]::DesktopDirectory)
    if ([string]::IsNullOrWhiteSpace($folder) -or -not (Test-Path -LiteralPath $folder -PathType Container)) {
        $folder = [Environment]::GetFolderPath([Environment+SpecialFolder]::MyDocuments)
    }
    if ([string]::IsNullOrWhiteSpace($folder) -or -not (Test-Path -LiteralPath $folder -PathType Container)) {
        $folder = $env:TEMP
    }
    return Join-Path $folder ('T70Display-{0}.txt' -f (Get-Date -Format 'yyyyMMdd-HHmmss-fff'))
}

function Invoke-T70DisplayCollection {
    $startUtc = [DateTime]::UtcNow
    $clock = [Diagnostics.Stopwatch]::StartNew()
    $lines = New-Object 'System.Collections.Generic.List[string]'
    $lines.Add('T70 GPU display sample')
    $lines.Add('T_ values are snapshots from prior graphics statistics queries. Missing values are unknown.')
    $lines.Add('Power and DVFS records are sampled by the driver. Counts need not include every transition.')
    $lines.Add('Window UTC start ' + $startUtc.ToString('o'))
    $lines.Add(('Target seconds {0}' -f $Seconds))
    $lines.Add(('PowerShell version {0}' -f $PSVersionTable.PSVersion))

    $registry = [Microsoft.Win32.RegistryKey]::OpenBaseKey(
        [Microsoft.Win32.RegistryHive]::LocalMachine,[Microsoft.Win32.RegistryView]::Registry64)
    $parameters=$null
    $mali=$null
    $previous=$null
    $session=$null
    $after=[uint32]0
    $badRing=$false
    $samples=New-Object 'System.Collections.Generic.List[object]'
    $readRing=$false
    $orientationWatch=$null
    try {
        $parameters=$registry.OpenSubKey('SYSTEM\CurrentControlSet\Enum\ACPI\HANA678E\0\Device Parameters',$false)
        if ($parameters) { $mali=$parameters.OpenSubKey('maliwddm',$false) }
        $binding=Get-T70DisplayBinding
        $lines.Add(('HANA678E present={0} status={1} problem={2} service={3} version={4}' -f
            $binding.Present,$binding.Status,$binding.Problem,$binding.Service,$binding.Version))
        if ($binding.Service -cne 'maliwddm') { $lines.Add('Current display service is not maliwddm.') }
        $lines.Add((Get-T70HubStatus))
        $lines.Add((Get-T70OpticalBootStatus))
        $orientationWatch=Start-T70OrientationWatch
        Add-T70AutoRotationSnapshot $lines 'before' $orientationWatch
        $lastOrientation=Get-T70SimpleOrientation $orientationWatch

        Write-Host "Sampling display events for $Seconds seconds. Keep using the screen."
        $clock.Restart()
        do {
            $orientation=Get-T70SimpleOrientation $orientationWatch
            if ($orientation -ne $lastOrientation) {
                $lines.Add(('Orientation UTC {0} {1}' -f [DateTime]::UtcNow.ToString('o'),$orientation))
                $lastOrientation=$orientation
            }
            if ($mali) {
                $current=Get-T70DisplayCounters $mali
                foreach ($change in (Get-T70DisplayChanges $current $previous)) {
                    $lines.Add(('Counter UTC {0} {1}' -f [DateTime]::UtcNow.ToString('o'),$change))
                }
                $previous=$current
            }
            if ($parameters) {
                try {
                    $raw=[byte[]]$parameters.GetValue(
                        'Mt6789Record',$null,[Microsoft.Win32.RegistryValueOptions]::DoNotExpandEnvironmentNames)
                    if ($raw) {
                        $ring=ConvertFrom-T70DisplayRing $raw $after
                        $readRing=$true
                        if ($null -eq $session -or $session -ne $ring.Session -or $ring.Next -lt $after) {
                            $session=$ring.Session
                            $lines.Add("Session $session. Previous entries through sequence $($ring.Next)")
                            $ring=ConvertFrom-T70DisplayRing $raw
                            $lines.Add('Retained session history: ' + (Get-T70DisplaySummary $ring.Events))
                            foreach ($event in ($ring.Events | Select-Object -Last 24)) {
                                $lines.Add('Baseline ' + (Format-T70DisplayRecord $event))
                            }
                        } else {
                            if (($ring.Next - $after) -gt 511) { $lines.Add('Ring wrapped between samples.') }
                            foreach ($event in $ring.Events) {
                                $samples.Add($event)
                                $lines.Add((Format-T70DisplayRecord $event))
                            }
                        }
                        $after=$ring.Next
                    }
                } catch {
                    if (-not $badRing) {
                        $lines.Add('T7RG unavailable or invalid. Raw record not included.')
                        $badRing=$true
                    }
                }
            }
            if ($clock.Elapsed.TotalSeconds -ge $Seconds) { break }
            Start-Sleep -Milliseconds 500
        } while ($true)
        if ($readRing) { $lines.Add('During sample: ' + (Get-T70DisplaySummary $samples)) }
        else { $lines.Add('No readable T7RG session.') }
        Add-T70AutoRotationSnapshot $lines 'after' $orientationWatch
        $endUtc=[DateTime]::UtcNow
        $lines.Add('Window UTC end ' + $endUtc.ToString('o'))
        $lines.Add(('Observed seconds {0:N1}' -f $clock.Elapsed.TotalSeconds))
    } finally {
        Stop-T70OrientationWatch $orientationWatch
        if ($mali) { $mali.Close() }
        if ($parameters) { $parameters.Close() }
        $registry.Close()
    }

    $failures = New-Object 'System.Collections.Generic.List[string]'
    foreach ($provider in @('Display','Microsoft-Windows-Dwm-Core','Microsoft-Windows-DxgKrnl')) {
        try {
            $filter=@{LogName='System';ProviderName=$provider;StartTime=$startUtc;EndTime=$endUtc}
            foreach ($event in (Get-WinEvent -FilterHashtable $filter -MaxEvents 256 -ErrorAction Stop)) {
                $line=Format-T70DisplayFailure $event
                if ($null -ne $line) { $failures.Add($line) }
            }
        } catch {}
    }
    try {
        $filter=@{LogName='Microsoft-Windows-Dwm-Core/Operational';StartTime=$startUtc;EndTime=$endUtc;Level=@(1,2,3)}
        foreach ($event in (Get-WinEvent -FilterHashtable $filter -MaxEvents 256 -ErrorAction Stop)) {
            $line=Format-T70DisplayFailure $event
            if ($null -ne $line) { $failures.Add($line) }
        }
    } catch {}
    $lines.Add('System display/DWM failure event IDs and timestamps:')
    if ($failures.Count -eq 0) { $lines.Add('  none returned or event log unavailable') }
    else { foreach ($line in ($failures | Sort-Object -Unique)) { $lines.Add('  '+$line) } }

    $path=Get-T70DisplayReportPath
    $encoding=New-Object System.Text.UTF8Encoding($false)
    $bytes=$encoding.GetBytes(($lines -join [Environment]::NewLine)+[Environment]::NewLine)
    $stream=New-Object System.IO.FileStream($path,[System.IO.FileMode]::CreateNew,
        [System.IO.FileAccess]::Write,[System.IO.FileShare]::None)
    try { $stream.Write($bytes,0,$bytes.Length) } finally { $stream.Dispose() }
    Write-Host ('Display sample saved: '+$path)
}

if ($MyInvocation.InvocationName -ne '.') { Invoke-T70DisplayCollection }
