# SPDX-License-Identifier: BSD-2-Clause-Patent
# Synthetic parser checks. No registry, service, or network-device access.
$ErrorActionPreference='Stop'
. (Join-Path $PSScriptRoot 'Collect-T70Cellular.ps1')
$sample=[ordered]@{
    Stage=9; Status=[uint32]3221225473; Substep=20
    PrmStatus=[uint32]0; PrmCompleted=3; AcquireStatus=[uint32]0
    BootResult=[uint32]1; RuntimeBuildStatus=[uint32]0; RuntimeStatus=[uint32]0
    BootState=4; BootDetail=7; BootRailsStatus=[uint32]0
    PowerStep=15; PowerStatus=[uint32]0; Hs1Bytes=64; Hs1TimeMs=218
    WaitTimeMs=940; MdmMdmExFileDetail='private-sentinel'
}
$decoded=@(ConvertFrom-T70MdmDiagValues $sample)
if ($decoded.Count -ne 2 -or $decoded[0] -notlike '*BootWaitHs1(9)*PowerStartPlatform(20)*' -or
    $decoded[0] -notlike '*status=0xC0000001*' -or
    $decoded[1] -notlike '*Hs1Bytes=64*Hs1TimeMs=218*WaitTimeMs=940*' -or
    ($decoded -join ' ') -like '*private-sentinel*') { throw 'MtkMdm startup diagnostics failed.' }
if ((Get-T70WwanAdapterSummary @()) -ne 'WWAN adapters total=0 up=0 disconnected=0 disabled=0 notPresent=0 other=0') {
    throw 'Empty WWAN adapter summary failed.'
}
$adapters=@(
    [pscustomobject]@{Name='private-sentinel';NdisPhysicalMedium=8;Status='Up';MacAddress='private-sentinel'},
    [pscustomobject]@{Name='private-sentinel';NdisPhysicalMedium=8;Status='Disconnected';MacAddress='private-sentinel'},
    [pscustomobject]@{Name='private-sentinel';NdisPhysicalMedium=9;Status='Up';MacAddress='private-sentinel'}
)
$summary=Get-T70WwanAdapterSummary $adapters
if ($summary -ne 'WWAN adapters total=2 up=1 disconnected=1 disabled=0 notPresent=0 other=0' -or
    $summary -like '*private-sentinel*') { throw 'WWAN adapter filtering failed.' }
$unknown=@(ConvertFrom-T70MdmDiagValues ([ordered]@{Stage=999;Substep=999}))
if ($unknown.Count -ne 1 -or $unknown[0] -notlike '*Unknown(999)*') {
    throw 'Unknown numeric diagnostic values failed.'
}
Write-Output 'Cellular PnP, MtkMdm and aggregate WWAN parsers passed.'

# The WWAN startup values are REG_DWORD, which GetValue returns as signed Int32.
$key=[pscustomobject]@{}
$key | Add-Member ScriptMethod GetValue {
    param($name,$fallback,$options)
    switch ($name) {
        'MtkMdmD0Entries' {return 2}
        'MtkMdmLastDx' {return 4}
        'MtkMdmLastPowerAction' {return 3}
        'MtkMdmRadioHeld' {return 1}
        'MtkMdmRadioHoldStatus' {return 259}
        'MtkMdmStage' {return 10}
        'MtkMdmStatus' {return [int]0xC0000483}
        'MtkMdmBootResult' {return 6}
        'MtkMdmWaitTimeDetail' {return 30523}
        'MtkMdmFsRequestCount' {return 104}
        default {return $null}
    }
}
$hs2 = (ConvertFrom-T70MdmDiagValues (Read-T70MdmDiag $key)) -join ' '
if ($hs2 -notlike '*BootWaitHs2(10)*0xC0000483*FsRequestCount=104*WaitTimeMs=30523*') {throw 'HS2 timeout decode.'}

if ($hs2 -notlike '*D0Entries=2 LastDx=4 LastPowerAction=3 RadioHeld=1 RadioHoldStatus=0x00000103*') {
    throw 'S0 reference or prior hibernate status lost.'
}
