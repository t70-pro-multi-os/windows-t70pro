# SPDX-License-Identifier: BSD-2-Clause-Patent
# Parse a synthetic T7RG snapshot. No hardware, registry or event channel access.
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'Collect-T70Display.ps1')
# Stand still for a whole capture interval. Waiting for an orientation
# change must not stop the graphics or sensor counter sampler.
if ($null -eq ('T70TestDirection' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
public sealed class T70TestDirection {
    public static T70TestDirection Instance = new T70TestDirection();
    public static T70TestDirection GetDefault() { return Instance; }
    public event EventHandler<T70DirectionArgs> OrientationChanged;
    public int Subscribers { get { return OrientationChanged == null ? 0 : OrientationChanged.GetInvocationList().Length; } }
    public int Reads;
    public string GetCurrentOrientation() { Reads++; throw new InvalidOperationException(); }
    public void Publish(string direction) {
        if (OrientationChanged != null) OrientationChanged(this, new T70DirectionArgs { Orientation = direction });
    }
}
public sealed class T70DirectionArgs : EventArgs {
    public string Orientation { get; set; }
}
'@
}
$source = [T70TestDirection]::Instance
$watch = Start-T70OrientationWatch ([T70TestDirection])
try {
    if ($source.Subscribers -ne 1) { throw 'Expected one orientation subscription.' }
    foreach ($tick in 1..16) {
        if ((Get-T70SimpleOrientation $watch) -ne 'pending') { throw 'A missing event was reported as a reading.' }
    }
    $source.Publish('Rotated90DegreesCounterclockwise')
    if ((Get-T70SimpleOrientation $watch) -ne 'Rotated90DegreesCounterclockwise') { throw 'First direction was missed.' }
    $source.Publish('Faceup')
    $source.Publish('NotRotated')
    if ((Get-T70SimpleOrientation $watch) -ne 'NotRotated' -or $watch.Latest.Count -ne 1) { throw 'Latest orientation was not retained.' }
} finally { Stop-T70OrientationWatch $watch }
if ($source.Subscribers -or $source.Reads) { throw 'Leaked subscription or blocking direction call.' }
[T70TestDirection]::Instance = $null
try {
    $missing = Start-T70OrientationWatch ([T70TestDirection])
    if ((Get-T70SimpleOrientation $missing) -ne 'not-present') { throw 'Missing sensor was not identified.' }
    Stop-T70OrientationWatch $missing
} finally { [T70TestDirection]::Instance = $source }

$b = [byte[]]::new(16384)
function Put16($Offset, $N) { [BitConverter]::GetBytes([uint16]$N).CopyTo($b, $Offset) }
function Put32($Offset, $N) { [BitConverter]::GetBytes([uint32]$N).CopyTo($b, $Offset) }
Put32 0 0x47523754
Put16 4 1
Put16 6 32
Put16 8 32
Put16 10 511
Put32 12 516
Put32 16 259
function Add-TestRecord([int]$Seq, [int]$Step, [int]$Session=3, [int]$Writer=87) {
    $offset = 32 + (($Seq - 1) % 511) * 32
    Put32 $offset $Seq
    $b[$offset+4] = $Writer
    $b[$offset+5] = $Session
    Put16 ($offset+6) $Step
    Put32 ($offset+16) 1
    Put32 ($offset+24) 2
}
Add-TestRecord 510 0x70
Add-TestRecord 511 0x95
Add-TestRecord 512 0xB1
Add-TestRecord 513 0xB2
Add-TestRecord 514 0xB1 2
Add-TestRecord 515 0xA9 3 86
Add-TestRecord 516 0xEE
$events = (ConvertFrom-T70DisplayRing $b).Events
if (($events.Sequence -join ',') -ne '510,511,512,513') { throw 'Session, step or writer filtering failed.' }
if ((ConvertFrom-T70DisplayRing $b 511).Events.Count -ne 2) { throw 'Sequence filtering failed.' }
if ((ConvertFrom-T70DisplayRing $b 516).Events.Count) { throw 'Duplicate records.' }
if ((Format-T70DisplayRecord $events[1]) -notlike '*PANEL_POWER*childOff=1*') { throw 'Power decode failed.' }
if ((Format-T70DisplayRecord $events[2]) -notlike '*SCAN_VISIBILITY visible=1*') { throw 'Visibility decode failed.' }
if ((Format-T70DisplayRecord $events[3]) -notlike '*SCAN_PAINT flags=0x00000001*') { throw 'Paint decode failed.' }
$history=@(
    [pscustomobject]@{Step=0x95; Begin=$false; Status=0; Values=@(1,0,1,0)},
    [pscustomobject]@{Step=0x95; Begin=$false; Status=0; Values=@(3,0,0,0)},
    [pscustomobject]@{Step=0x95; Begin=$false; Status=0; Values=@(3,0,2,257)},
    [pscustomobject]@{Step=0x95; Begin=$false; Status=0; Values=@(1,2,1,0)},
    [pscustomobject]@{Step=0x95; Begin=$false; Status=0; Values=@(0,0,2,256)},
    [pscustomobject]@{Step=0xB1; Begin=$false; Status=0; Values=@(0,0,1,12)}
)
$sum=Get-T70DisplaySummary $history
if ($sum -ne 'litAdapterIdle=1 litAdapterD0=1 childOffRequests=1 childOnRequests=0 hide=1 show=0 rpmTdr=0') {
    throw "Unexpected lit-panel count: $sum"
}
$b[0]=0
$bad=$false
try { ConvertFrom-T70DisplayRing $b } catch { $bad=$true }
if (!$bad) { throw 'Invalid header was accepted.' }
$limits = [ordered]@{RamMb=7881; FwGpuSegment=1; SegmentMb=2048; UnknownField=7}
if ((@(Get-T70DisplayChanges $limits $null) -join ',') -ne 'RamMb=7881 MiB,FwGpuSegment=1 (automatic),SegmentMb=2048 MiB') {
    throw 'GPU memory values or firmware automatic mode were lost.'
}
foreach ($v in @(0,1024,1536,2048,9)) {
    $changed = [ordered]@{RamMb=7881; FwGpuSegment=$v; SegmentMb=2048}
    $label = if (!$v) { 'driver setting' } elseif ($v -eq 9) { 'unrecognized' } else { "$v MiB" }
    if ((@(Get-T70DisplayChanges $changed $limits) -join ',') -ne "FwGpuSegment=$v ($label)") {
        throw 'GPU policy, legacy fallback or change filtering was misreported.'
    }
}
$old = [ordered]@{Build=96; ScanOutAtStart=2}
$new = [ordered]@{Build=96; ScanOutAtStart=256; Private=123}
$delta = @(Get-T70DisplayChanges $new $old)
if ($delta.Count -ne 1 -or $delta[0] -notlike '*mode=0 reason=1') { throw 'Counter filtering failed.' }
$ev = [pscustomobject]@{ProviderName='Display'; Id=4101; Level=3; TimeCreated=[datetime]::UtcNow; RecordId=99; Message='Private'}
$line=Format-T70DisplayFailure $ev
if ($line -notlike '*event=4101*' -or $line -like '*Private*') { throw 'Failure filtering failed.' }
$ev.Id=123
if (Format-T70DisplayFailure $ev) { throw 'Unexpected event.' }

if ((ConvertFrom-T70AutoRotationFlags 0) -ne 'AR_ENABLED') { throw 'Enabled auto-rotation flag decode failed.' }
if ((ConvertFrom-T70AutoRotationFlags 0x11) -ne 'AR_DISABLED|AR_NOSENSOR') { throw 'Combined auto-rotation flag decode failed.' }
if ((ConvertFrom-T70AutoRotationFlags 0x100) -ne 'UNKNOWN_0x00000100') { throw 'Unknown auto-rotation flag decode failed.' }

$rotationInitial = [ordered]@{
    CommitRotation=0; UpdatePathRotation=0; Fail_UpdatePathRotation=0
    T_Rotation=0; T_RotFlipCopies=0; T_RotPresents=0
}
if (@(Get-T70DisplayChanges $rotationInitial $null).Count -ne 0) {
    throw 'GPU rotation counters must not emit their baseline.'
}
$rotationAfter = [ordered]@{
    CommitRotation=90; UpdatePathRotation=0; Fail_UpdatePathRotation=0
    T_Rotation=90; T_RotFlipCopies=4; T_RotPresents=0; Private=77
}
$rotationDelta = @(Get-T70DisplayChanges $rotationAfter $rotationInitial)
if ($rotationDelta.Count -ne 3 -or
    ($rotationDelta -join ';') -notlike '*CommitRotation=90deg*' -or
    ($rotationDelta -join ';') -notlike '*T_Rotation=90deg*' -or
    ($rotationDelta -join ';') -notlike '*T_RotFlipCopies=0x00000004*' -or
    ($rotationDelta -join ';') -like '*Private*') {
    throw 'GPU rotation counter change filtering failed.'
}

function Put-SensorDiag32([byte[]]$Target,[int]$Offset,[uint32]$Value) {
    [BitConverter]::GetBytes($Value).CopyTo($Target,$Offset)
}
function Put-SensorDiag16([byte[]]$Target,[int]$Offset,[uint16]$Value) {
    [BitConverter]::GetBytes($Value).CopyTo($Target,$Offset)
}
$diagBytes = [byte[]]::new(0xB0)
Put-SensorDiag32 $diagBytes 0x00 0x44534E53
Put-SensorDiag16 $diagBytes 0x04 2
Put-SensorDiag16 $diagBytes 0x06 0xB0
Put-SensorDiag32 $diagBytes 0x08 12
Put-SensorDiag32 $diagBytes 0x0C 8
Put-SensorDiag32 $diagBytes 0x1C ((1 -shl 27) -bor 2)
Put-SensorDiag32 $diagBytes 0x28 (1 -shl 11)
Put-SensorDiag32 $diagBytes 0x2C (1 -shl 11)
Put-SensorDiag32 $diagBytes 0x30 (1 -shl 11)
Put-SensorDiag32 $diagBytes 0x34 23
Put-SensorDiag32 $diagBytes 0x3C 1
Put-SensorDiag32 $diagBytes 0x40 2
Put-SensorDiag32 $diagBytes 0x48 9
Put-SensorDiag32 $diagBytes 0x54 0
Put-SensorDiag32 $diagBytes 0x5C 7
Put-SensorDiag32 $diagBytes 0x68 10
Put-SensorDiag32 $diagBytes 0x6C 5
Put-SensorDiag32 $diagBytes 0x70 4
Put-SensorDiag32 $diagBytes 0x74 13
$sensorDiag = ConvertFrom-T70SensorDiag $diagBytes
if ($sensorDiag.Version -ne 2 -or $sensorDiag.Stage -ne 'sensors created' -or
    !$sensorDiag.AccelListed -or !$sensorDiag.OrientationListed -or
    !$sensorDiag.SimpleOrientationCreated -or !$sensorDiag.SimpleOrientationStarted -or
    !$sensorDiag.SimpleOrientationEnabled -or $sensorDiag.Reports -ne 7 -or
    $sensorDiag.AckTimeouts -ne 1 -or $sensorDiag.Refused -ne 2) {
    throw 'MtkSensorsDiag v2 decode failed.'
}
$diagV5 = [byte[]]::new(0xE0)
[Array]::Copy($diagBytes,$diagV5,$diagBytes.Length)
Put-SensorDiag16 $diagV5 0x04 5
Put-SensorDiag16 $diagV5 0x06 0xE0
Put-SensorDiag32 $diagV5 0xC8 2
Put-SensorDiag32 $diagV5 0xCC 0
Put-SensorDiag32 $diagV5 0xD0 0x00040000
Put-SensorDiag32 $diagV5 0xD4 0x00000100
Put-SensorDiag32 $diagV5 0xD8 0
Put-SensorDiag32 $diagV5 0xDC 0x00004000
$readyDiag = ConvertFrom-T70SensorDiag $diagV5
if ($readyDiag.Version -ne 5 -or $readyDiag.ReadyTxCount -ne 2 -or
    $readyDiag.ReadyTxStatus -ne 0 -or $readyDiag.ReadyTxHeader -ne 0x00040000 -or
    $readyDiag.ReadyTxSet -ne 0x00000100 -or $readyDiag.ReadyWaitTxSet -ne 0 -or
    $readyDiag.ReadyWaitRxSet -ne 0x00004000) {
    throw 'MtkSensorsDiag v5 READY mailbox decode failed.'
}
$diagV6 = [byte[]]::new(0x120)
[Array]::Copy($diagV5,$diagV6,$diagV5.Length)
Put-SensorDiag16 $diagV6 0x04 6
Put-SensorDiag16 $diagV6 0x06 0x120
Put-SensorDiag32 $diagV6 0x1C ((1 -shl 1) -bor (1 -shl 27))
Put-SensorDiag32 $diagV6 0x20 ((1 -shl 0) -bor (1 -shl 4))
Put-SensorDiag32 $diagV6 0x24 (1 -shl 4)
Put-SensorDiag32 $diagV6 0x38 498
Put-SensorDiag32 $diagV6 0x64 1024
Put-SensorDiag32 $diagV6 0x9C 2298625
Put-SensorDiag32 $diagV6 0xE0 9
Put-SensorDiag32 $diagV6 0xE4 8
Put-SensorDiag32 $diagV6 0xE8 ((1 -shl 5) -bor (1 -shl 8))
Put-SensorDiag32 $diagV6 0xEC (1 -shl 23)
Put-SensorDiag32 $diagV6 0xF0 (1 -shl 4)
Put-SensorDiag32 $diagV6 0xF4 (1 -shl 1)
Put-SensorDiag32 $diagV6 0xF8 (1 -shl 0)
Put-SensorDiag32 $diagV6 0xFC (1 -shl 4)
Put-SensorDiag32 $diagV6 0x100 (1 -shl 5)
Put-SensorDiag32 $diagV6 0x104 ((1 -shl 4) -bor (1 -shl 25))
Put-SensorDiag32 $diagV6 0x108 0
Put-SensorDiag32 $diagV6 0x10C (1 -shl 8)
Put-SensorDiag32 $diagV6 0x110 (1 -shl 23)
Put-SensorDiag32 $diagV6 0x114 (1 -shl 0)
Put-SensorDiag32 $diagV6 0x118 ([Convert]::ToUInt32('80070079',16))
Put-SensorDiag32 $diagV6 0x11C 55
$wireDiag = ConvertFrom-T70SensorDiag $diagV6
if ($wireDiag.Version -ne 6 -or $wireDiag.Bytes -ne 0x120 -or
    $wireDiag.Acks -ne 498 -or $wireDiag.LastCommand -ne 1024 -or $wireDiag.TickMs -ne 2298625 -or
    $wireDiag.ListRequests -ne 9 -or $wireDiag.ListReplies -ne 8 -or
    ($wireDiag.ListedWireTypes -join ',') -ne '1,27,32,36,68' -or
    ($wireDiag.ZeroGainWireTypes -join ',') -ne '5,8,55,68' -or
    ($wireDiag.CreatedWireTypes -join ',') -ne '1,32,68' -or
    ($wireDiag.ReportedWireTypes -join ',') -ne '5,36,57' -or
    ($wireDiag.RegistrationFailedWireTypes -join ',') -ne '8,55,64' -or
    $wireDiag.LastRegistrationStatus -ne -2147024775 -or
    $wireDiag.LastRegistrationType -ne 55) {
    throw 'MtkSensorsDiag v6 fields or wire-ID bitsets failed.'
}
if ((Format-T70SensorDiagWireTypes $wireDiag.ListedWireTypes) -ne
    '1 accelerometer, 27 device orientation, 32 wire sensor, 36 hinge angle, 68 wire sensor' -or
    (Get-T70SensorDiagStatusName $wireDiag.LastRegistrationStatus) -ne 'HRESULT_FROM_WIN32(ERROR_SEM_TIMEOUT)') {
    throw 'MtkSensorsDiag v6 readable sensor or registration status output failed.'
}
$diagV1 = [byte[]]::new(0xA0)
[Array]::Copy($diagBytes,$diagV1,0xA0)
Put-SensorDiag16 $diagV1 0x04 1
Put-SensorDiag16 $diagV1 0x06 0xA0
if ((ConvertFrom-T70SensorDiag $diagV1).Version -ne 1) { throw 'MtkSensorsDiag v1 decode failed.' }
$badSensorDiag = $false
try { ConvertFrom-T70SensorDiag ([byte[]]::new(0x9F)) } catch { $badSensorDiag = $true }
if (!$badSensorDiag) { throw 'Truncated MtkSensorsDiag was accepted.' }
$badSensorDiag = $false
$diagV1[0] = 0
try { ConvertFrom-T70SensorDiag $diagV1 } catch { $badSensorDiag = $true }
if (!$badSensorDiag) { throw 'Invalid MtkSensorsDiag magic was accepted.' }

Write-Output 'Display, auto-rotation and sensor diagnostic decoders passed.'

$hub=[byte[]]::new(56)
[Text.Encoding]::ASCII.GetBytes('T7SC').CopyTo($hub,0)
$hub[4]=56
$hub[8]=1
[Text.Encoding]::ASCII.GetBytes('T70PROT70SCP01').CopyTo($hub,10)
$hub[36]=13
[BitConverter]::GetBytes([int]-5).CopyTo($hub,40)
$hub[44]=5
function Seal-HubTest {
    $hub[9]=0
    $s=0
    foreach ($x in $hub) { $s+=$x }
    $hub[9]=[byte]((-$s) -band 255)
}
Seal-HubTest
if ((ConvertFrom-T70HubStatus $hub) -notlike '*stage=power status=-5*startupComplete=False') { throw 'SCP failure decode.' }
# The first firmware to hear READY reported no command index.
$hub[36]=9
[BitConverter]::GetBytes([int]-11).CopyTo($hub,40)
$hub[44]=0x1f
Seal-HubTest
if ((ConvertFrom-T70HubStatus $hub) -notlike '*stage=sync status=-11*startupComplete=False') { throw 'Legacy sync timeout.' }
foreach ($i in 1..3) {
    $mhz=@(0,250,330,400)[$i]
    foreach ($pending in 0,4) {
        $hub[45]=$i -bor $pending
        Seal-HubTest
        $expected="*startupComplete=False syncMHz=$mhz requestPending=$([bool]$pending)"
        if ((ConvertFrom-T70HubStatus $hub) -notlike $expected) { throw "SCP reply detail $expected" }
    }
}
$hub[45]=0
$hub[36]=12
[BitConverter]::GetBytes([int]0).CopyTo($hub,40)
$hub[44]=255
Seal-HubTest
if ((ConvertFrom-T70HubStatus $hub) -notlike '*stage=done status=0*startupComplete=True') { throw 'SCP success decode.' }
$hub[44]=0
$rejected=$false
try { ConvertFrom-T70HubStatus $hub } catch { $rejected=$true }
if (!$rejected) { throw 'Bad SCP checksum was accepted.' }
Write-Output 'SCP firmware status tests passed.'

$optic=[byte[]]::new(60)
[Text.Encoding]::ASCII.GetBytes('T7SO').CopyTo($optic,0)
$optic[4]=60
$optic[8]=1
[Text.Encoding]::ASCII.GetBytes('T70PROT70OPT01').CopyTo($optic,10)
function Seal-OpticalBootFixture {
    $optic[9]=0
    $sum=0
    foreach ($value in $optic) { $sum+=$value }
    $optic[9]=[byte]((-$sum) -band 255)
}
Seal-OpticalBootFixture
if ((ConvertFrom-T70OpticalBootStatus $optic) -cne 'T7SO pinModes=unknown loggerDescriptor=False logSnapshot=False') {
    throw 'Missing optical evidence was reported as available.'
}
$optic[36]=0x7F
$optic[40]=0x32
$optic[44]=0x12
[BitConverter]::GetBytes([int]-19).CopyTo($optic,48)
[BitConverter]::GetBytes([int]-121).CopyTo($optic,52)
[BitConverter]::GetBytes([int]-5).CopyTo($optic,56)
Seal-OpticalBootFixture
$opticalLine='T7SO gpio148=2 gpio149=3 expected=2/2 loggerDescriptor=True logSnapshot=True deviceId=0x12 probeStatus=-19 i2cStatus=-121 registerStatus=-5'
if ((ConvertFrom-T70OpticalBootStatus $optic) -cne $opticalLine) { throw 'Optical fields were decoded incorrectly.' }

function Assert-InvalidOpticalBootStatus([byte[]]$Bytes) {
    try { $null=ConvertFrom-T70OpticalBootStatus $Bytes } catch { return }
    throw 'Invalid optical boot record was accepted.'
}
Assert-InvalidOpticalBootStatus ([byte[]]::new(59))
$optic[8]=3
Seal-OpticalBootFixture
Assert-InvalidOpticalBootStatus $optic
$optic[8]=2
[BitConverter]::GetBytes([uint32]0xE781).CopyTo($optic,36)
[BitConverter]::GetBytes([uint32]0x13).CopyTo($optic,44)
Seal-OpticalBootFixture
if ((ConvertFrom-T70OpticalBootStatus $optic) -notlike '*lateSample=True probeEntered=True busConfigured=True stockBusAddressEint=True acceptedId=0x13 sensorInitialized=True') {
    throw 'Durable optical probe fields were decoded incorrectly.'
}
[BitConverter]::GetBytes([uint32]0x400).CopyTo($optic,36)
Seal-OpticalBootFixture
Assert-InvalidOpticalBootStatus $optic
$optic[8]=1
[BitConverter]::GetBytes([uint32]0).CopyTo($optic,36)
$optic[36]=8
Seal-OpticalBootFixture
Assert-InvalidOpticalBootStatus $optic
$optic[36]=0x7F
Seal-OpticalBootFixture
$optic[44]=0
Assert-InvalidOpticalBootStatus $optic
$native=[byte[]]::new(68)
[Array]::Copy($optic,$native,60)
$optic=$native
$optic[4]=68
$optic[8]=3
[BitConverter]::GetBytes([uint32]0xF0007).CopyTo($optic,36)
[BitConverter]::GetBytes([uint32]2147483650).CopyTo($optic,60)
[BitConverter]::GetBytes([uint32]0x120).CopyTo($optic,64)
Seal-OpticalBootFixture
if ((ConvertFrom-T70OpticalBootStatus $optic) -notlike '*bootLogger=True dramSnapshot=True controllerAck=0x80000002 controllerBus=0x120') {
    throw 'Native optical controller errors were decoded incorrectly.'
}
[BitConverter]::GetBytes([uint32]0x10000).CopyTo($optic,36)
Seal-OpticalBootFixture
Assert-InvalidOpticalBootStatus $optic
$stockIo=[byte[]]::new(80)
[Array]::Copy($optic,$stockIo,68)
$optic=$stockIo
$optic[4]=80
$optic[8]=4
[BitConverter]::GetBytes([uint32]0x30007).CopyTo($optic,36)
$optic[68]=7
$optic[72]=5
$optic[76]=4
Seal-OpticalBootFixture
if ((ConvertFrom-T70OpticalBootStatus $optic) -notlike '*vio18=alreadyOn vaux18=unconfirmed vio28=enabledAtBoot') {
    throw 'Stock I/O rail states were decoded incorrectly.'
}
$optic[76]=2
Seal-OpticalBootFixture
Assert-InvalidOpticalBootStatus $optic
Write-Output 'SCP optical boot status tests passed.'

$power=[pscustomobject]@{Step=0xC3; Begin=$false; Sequence=97; BootMs=300; Status=0; Values=@(3,10,2550,4500)}
if ((Format-T70DisplayRecord $power) -notlike '*RPM_ON reason=3 count=10 onUs=2550 sinceAskUs=4500') {throw 'GPU wake latency.'}
$power.Step=0xD4
$power.Values=@(11,0x01050201,0x01230141,1234)
if ((Format-T70DisplayRecord $power) -notlike '*OPP_SUMMARY changes=11 row=5 ceiling=1 loadPct=65 samples=291 periodMs=1234') {
    throw 'GPU operating point summary.'
}
