# SPDX-License-Identifier: BSD-2-Clause-Patent
param([string]$OutputRoot = (Join-Path $PSScriptRoot 'T70Debug'))

$ErrorActionPreference = 'Stop'
[void][IO.Directory]::CreateDirectory($OutputRoot)
$OutputFile = Join-Path $OutputRoot ('Radio-' + (Get-Date -Format 'yyyyMMdd-HHmmss-fff') + '.txt')
$Utf8 = [Text.UTF8Encoding]::new($false)
function Record([string]$Text) {
    [IO.File]::AppendAllText($OutputFile, $Text + [Environment]::NewLine, $Utf8)
}
function DwordValues($Key, [string[]]$Names) {
    foreach ($Name in $Names) {
        $Value = $Key.GetValue($Name)
        if ($Value -is [int]) { Record ('  {0}=0x{1:X8}' -f $Name, $Value) }
    }
}
function BinaryValues([byte[]]$Bytes, $Fields) {
    foreach ($Name in $Fields.Keys) {
        $Offset, $Width = $Fields[$Name]
        if ($Offset + $Width -le $Bytes.Length) {
            $Value = if ($Width -eq 2) { [BitConverter]::ToUInt16($Bytes, $Offset) }
                     else { [BitConverter]::ToUInt32($Bytes, $Offset) }
            Record ('  {0}={1}' -f $Name, $Value)
        }
    }
}

Record ('T70 Pro radio diagnostics ' + (Get-Date -Format o))
$Machine = [Microsoft.Win32.Registry]::LocalMachine
$Control = 'SYSTEM\CurrentControlSet'
$WlanNames = @('MtkWlanStage','MtkWlanStatus','MtkWlanNvramStatus','MtkWlanConnectStage',
    'MtkWlanConnectTaskStatus','MtkWlanConnectCandidateCount','MtkWlanConnectHostBssCount',
    'MtkWlanConnectMissingBssDataCount','MtkWlanD0EntryStatus','MtkWlanD0ExitStatus',
    'MtkWlanLeaseRecoveryStatus')
$BtNames = @('MtkBtifStage','MtkBtifStatus','MtkBtifFaults','MtkBtifFaultStage',
    'MtkBtifFaultStatus','MtkBtifFaultDetail','MtkBtifFaultTxIrqRepeats')
foreach ($Id in @('HANA67B0','HANA6795','HANA6796')) {
    $Device = $Machine.OpenSubKey("$Control\Enum\ACPI\$Id\0")
    if (-not $Device) { Record "$Id missing in device registry"; continue }
    try {
        $Relative = [string]$Device.GetValue('Driver')
        $Flags = $Device.GetValue('ConfigFlags', 0)
        $Class = if ($Relative -match '^\{[0-9a-f-]+\}\\[0-9]+$') {
            $Machine.OpenSubKey("$Control\Control\Class\$Relative")
        }
        try {
            $Version = if ($Class) { $Class.GetValue('DriverVersion', '-') } else { '-' }
            Record ('{0} version={1} config=0x{2:X8}' -f $Id,$Version,$Flags)
        } finally { if ($Class) { $Class.Close() } }
        $Params = $Device.OpenSubKey('Device Parameters')
        if (-not $Params) { continue }
        try {
            if ($Id -eq 'HANA67B0') {
                DwordValues $Params $WlanNames
                $Bytes = $Params.GetValue('MtkWlanDiag')
                if ($Bytes -is [byte[]] -and $Bytes.Length -ge 8 -and
                    [Text.Encoding]::ASCII.GetString($Bytes,0,4) -eq 'MWLD') {
                    BinaryValues $Bytes ([ordered]@{Scans=@(0x48,4); Connects=@(0x50,4);
                        ConnectFailures=@(0x54,4); Status80211=@(0x5c,2); Reason80211=@(0x5e,2);
                        FailedPhase=@(0x64,4); SaeSent=@(0x68,4); SaeReceived=@(0x6c,4)})
                }
            } elseif ($Id -eq 'HANA6795') {
                DwordValues $Params $BtNames
                $Bytes = $Params.GetValue('MtkBtifWmtDiag')
                if ($Bytes -is [byte[]] -and $Bytes.Length -eq 104 -and
                    [BitConverter]::ToUInt32($Bytes,0) -eq 1) {
                    BinaryValues $Bytes ([ordered]@{ApdmaTxIer=@(60,4); ApdmaTxWrite=@(64,4);
                        ApdmaTxRead=@(68,4); ApdmaTxValid=@(72,4); ApdmaRxIer=@(84,4);
                        ApdmaRxWrite=@(88,4); ApdmaRxRead=@(92,4); ApdmaRxValid=@(96,4)})
                }
            } else {
                DwordValues $Params @('MtkConnStage','MtkConnStatus','MtkConnResets')
            }
        } finally { $Params.Close() }
    } finally { $Device.Close() }
}

$Since = (Get-Date).AddMinutes(-30)
$Queries = @(
    @{LogName='Microsoft-Windows-WLAN-AutoConfig/Operational'; StartTime=$Since},
    @{LogName='System'; ProviderName=@('BTHUSB','BTHPORT','BTHMINI'); StartTime=$Since},
    @{LogName='Microsoft-Windows-Bluetooth-BthLEEnum/Operational'; StartTime=$Since}
)
$NumericFields = @('ReasonCode','FailureReason','Status','StatusCode','ErrorCode',
                   'AuthenticationStatus','AssociationStatus','Dot11StatusCode','HciStatus')
foreach ($Query in $Queries) {
    Record ("Events " + $Query.LogName)
    try { $Events = @(Get-WinEvent -FilterHashtable $Query -MaxEvents 40 -ErrorAction Stop) }
    catch { Record '  No matching readable events'; continue }
    foreach ($Event in $Events) {
        [xml]$Xml = $Event.ToXml()
        $Codes = foreach ($Item in @($Xml.Event.EventData.Data)) {
            if ($Item -and $Item.Name -in $NumericFields -and $Item.'#text' -match '^(?:0x[0-9a-f]+|-?\d+)$') {
                ('{0}={1}' -f $Item.Name,$Item.'#text')
            }
        }
        Record ('  {0:O} id={1} {2}' -f $Event.TimeCreated,$Event.Id,($Codes -join ' '))
    }
}
Write-Host "Saved $OutputFile"
