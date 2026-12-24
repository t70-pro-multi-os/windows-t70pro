# SPDX-License-Identifier: BSD-2-Clause-Patent
# Parse a synthetic T7RG snapshot. No hardware, registry or event channel access.
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'Collect-T70Display.ps1')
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
$old = [ordered]@{Build=96; ScanOutAtStart=2}
$new = [ordered]@{Build=96; ScanOutAtStart=256; Private=123}
$delta = @(Get-T70DisplayChanges $new $old)
if ($delta.Count -ne 1 -or $delta[0] -notlike '*mode=0 reason=1') { throw 'Counter filtering failed.' }
$ev = [pscustomobject]@{ProviderName='Display'; Id=4101; Level=3; TimeCreated=[datetime]::UtcNow; RecordId=99; Message='Private'}
$line=Format-T70DisplayFailure $ev
if ($line -notlike '*event=4101*' -or $line -like '*Private*') { throw 'Failure filtering failed.' }
$ev.Id=123
if (Format-T70DisplayFailure $ev) { throw 'Unexpected event.' }
Write-Output 'Display record, counter and event filters passed.'
