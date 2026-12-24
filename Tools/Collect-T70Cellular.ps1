# SPDX-License-Identifier: BSD-2-Clause-Patent
# Read-only cellular startup diagnostics for Windows PowerShell 5.1.
# Output contains PnP state, WwanSvc state, aggregate WWAN adapter states,
# and numeric MtkMdm startup fields documented by MtkWwan/MdmDiag.h.
$ErrorActionPreference = 'Stop'

$script:T70MdmFields = [ordered]@{
    D0Entries='MtkMdmD0Entries'; LastDx='MtkMdmLastDx'; LastPowerAction='MtkMdmLastPowerAction'
    RadioHeld='MtkMdmRadioHeld'; RadioHoldStatus='MtkMdmRadioHoldStatus'
    FsRequestCount='MtkMdmFsRequestCount'; FsRejectedCount='MtkMdmFsRejectedCount'
    Stage='MtkMdmStage'; Status='MtkMdmStatus'; Substep='MtkMdmSubstep'
    PrmStatus='MtkMdmPrmStatus'; PrmCompleted='MtkMdmPrmCompleted'
    AcquireStatus='MtkMdmAcquireStatus'; BootResult='MtkMdmBootResult'
    RuntimeBuildStatus='MtkMdmRuntimeBuildStatus'; RuntimeStatus='MtkMdmRuntimeStatus'
    BootState='MtkMdmBootState'; BootDetail='MtkMdmBootDetail'
    BootRailsStatus='MtkMdmBootRailsStatus'; PowerStep='MtkMdmPowerStep'
    PowerStatus='MtkMdmPowerStatus'; Hs1Bytes='MtkMdmHs1Bytes'
    Hs1TimeMs='MtkMdmHs1TimeDetail'; WaitTimeMs='MtkMdmWaitTimeDetail'
}
$script:T70MdmStages = @{
    0='None';1='PrepareResources';2='PrepareHandoff';3='PreparePowerBind'
    4='PrepareFileSystem';5='PrepareData';6='BootPrmWait';7='BootHif'
    8='BootPower';9='BootWaitHs1';10='BootWaitHs2';11='Ready'
    12='ServiceFault';13='PreparePowerPdo';14='StartDeviceBusy';15='BootImport'
}
$script:T70MdmSubsteps = @{
    0='None';1='HifAcquire';2='HifStartPlatform';3='HifCcifClocks'
    4='HifCcifReset';5='HifDpmaifClocks';6='HifDpmaifReset'
    7='HifDpmaifWakeup';8='HifSramReset';9='HifStartData';10='HifRelease'
    11='PowerSmemPlan';12='PowerCcifInit';13='PowerDbm';14='PowerAcquire'
    15='PowerOn';16='PowerLetGo';17='PowerRelease';18='HifSmemPlan'
    19='HifCcifInit';20='PowerStartPlatform';21='ServiceDataFailed'
    22='ServiceControlFault';23='PowerBootRails'
}

function ConvertFrom-T70MdmDiagValues([System.Collections.IDictionary]$Values) {
    $lines = New-Object 'System.Collections.Generic.List[string]'
    if ($null -eq $Values -or $Values.Count -eq 0) {
        $lines.Add('MtkMdm startup diagnostics unavailable.')
        return $lines.ToArray()
    }
    if ($Values.Contains('Stage')) {
        [uint32]$stageCode = $Values['Stage']
        $stageName = if ($script:T70MdmStages.ContainsKey([int]$stageCode)) {
            $script:T70MdmStages[[int]$stageCode]
        } else { 'Unknown' }
        $statusText = if ($Values.Contains('Status')) {
            '0x{0:X8}' -f [uint32]$Values['Status']
        } else { 'unavailable' }
        $substepText = 'unavailable'
        if ($Values.Contains('Substep')) {
            [uint32]$substepCode = $Values['Substep']
            $substepName = if ($script:T70MdmSubsteps.ContainsKey([int]$substepCode)) {
                $script:T70MdmSubsteps[[int]$substepCode]
            } else { 'Unknown' }
            $substepText = '{0}({1})' -f $substepName,$substepCode
        }
        $lines.Add(('MtkMdm startup stage={0}({1}) substep={2} status={3}' -f
            $stageName,$stageCode,$substepText,$statusText))
    }
    $fields = @('D0Entries','LastDx','LastPowerAction','RadioHeld','RadioHoldStatus',
        'FsRequestCount','FsRejectedCount','PrmStatus','PrmCompleted','AcquireStatus','BootResult',
        'RuntimeBuildStatus','RuntimeStatus','BootState','BootDetail','BootRailsStatus',
        'PowerStep','PowerStatus','Hs1Bytes','Hs1TimeMs','WaitTimeMs')
    $parts = New-Object 'System.Collections.Generic.List[string]'
    foreach ($name in $fields) {
        if (-not $Values.Contains($name)) { continue }
        [uint32]$value = $Values[$name]
        if ($name -match '^(RadioHoldStatus|PrmStatus|AcquireStatus|BootResult|RuntimeBuildStatus|RuntimeStatus|BootRailsStatus|PowerStatus)$') {
            $parts.Add(('{0}=0x{1:X8}' -f $name,$value))
        } else {
            $parts.Add(('{0}={1}' -f $name,$value))
        }
    }
    if ($parts.Count -gt 0) { $lines.Add(('MtkMdm startup details ' + ($parts -join ' '))) }
    return $lines.ToArray()
}

function Read-T70MdmDiag($DeviceKey) {
    $values = [ordered]@{}
    if ($null -eq $DeviceKey) { return $values }
    foreach ($name in $script:T70MdmFields.Keys) {
        try {
            $value = $DeviceKey.GetValue($script:T70MdmFields[$name],$null,
                [Microsoft.Win32.RegistryValueOptions]::DoNotExpandEnvironmentNames)
            if ($value -is [int]) {
                $values[$name] = [BitConverter]::ToUInt32([BitConverter]::GetBytes($value),0)
            } elseif ($value -is [uint32]) {
                $values[$name] = $value
            }
        } catch {}
    }
    return $values
}

function Test-T70WwanAdapter($Adapter) {
    if ($null -eq $Adapter) { return $false }
    try {
        $medium = $Adapter.PSObject.Properties['NdisPhysicalMedium']
        if ($medium -and $null -ne $medium.Value -and [uint32]$medium.Value -eq 8) { return $true }
    } catch {}
    try {
        $physical = $Adapter.PSObject.Properties['PhysicalMediaType']
        if ($physical -and [string]$physical.Value -match '^(Wireless WAN|WWAN)$') { return $true }
    } catch {}
    return $false
}

function Get-T70WwanAdapterSummary([object[]]$Adapters) {
    $counts = @{Up=0;Disconnected=0;Disabled=0;NotPresent=0;Other=0}
    $total = 0
    foreach ($adapter in @($Adapters)) {
        if (-not (Test-T70WwanAdapter $adapter)) { continue }
        $total++
        $property = $adapter.PSObject.Properties['Status']
        $status = if ($property) { [string]$property.Value } else { '' }
        switch -CaseSensitive ($status) {
            'Up' { $counts.Up++ }
            'Disconnected' { $counts.Disconnected++ }
            'Disabled' { $counts.Disabled++ }
            'NotPresent' { $counts.NotPresent++ }
            default { $counts.Other++ }
        }
    }
    return ('WWAN adapters total={0} up={1} disconnected={2} disabled={3} notPresent={4} other={5}' -f
        $total,$counts.Up,$counts.Disconnected,$counts.Disabled,$counts.NotPresent,$counts.Other)
}

function Get-T70CellularReportLines {
    $lines = New-Object 'System.Collections.Generic.List[string]'
    $lines.Add('T70 Pro cellular diagnostics')
    $lines.Add(('UTC {0}' -f [DateTime]::UtcNow.ToString('o')))
    $registry=$null; $parent=$null; $deviceKey=$null; $classKey=$null
    $enumerated=$false; $present='unknown'; $pnpStatus='unavailable'; $problem='unavailable'
    $boundService='unavailable'; $driverVersion='unavailable'; $diag=[ordered]@{}
    try {
        $registry=[Microsoft.Win32.RegistryKey]::OpenBaseKey(
            [Microsoft.Win32.RegistryHive]::LocalMachine,[Microsoft.Win32.RegistryView]::Registry64)
        $parent=$registry.OpenSubKey('SYSTEM\CurrentControlSet\Enum\ACPI\HANA67B8',$false)
        if ($parent) {
            $instances=@($parent.GetSubKeyNames() | Sort-Object)
            if ($instances.Count -gt 0) {
                $enumerated=$true
                $instanceId='ACPI\HANA67B8\' + [string]$instances[0]
                $deviceKey=$parent.OpenSubKey([string]$instances[0],$false)
                if ($deviceKey) {
                    $serviceValue=$deviceKey.GetValue('Service',$null,
                        [Microsoft.Win32.RegistryValueOptions]::DoNotExpandEnvironmentNames)
                    if ($serviceValue -is [string] -and $serviceValue -ceq 'MtkMdm') {
                        $boundService='MtkMdm'
                    } else { $boundService='other or unavailable' }
                    $driverRef=$deviceKey.GetValue('Driver',$null,
                        [Microsoft.Win32.RegistryValueOptions]::DoNotExpandEnvironmentNames)
                    if ($driverRef -is [string] -and $driverRef -match '^\{[0-9A-Fa-f-]{36}\}\\[0-9]{4}$') {
                        $classKey=$registry.OpenSubKey(
                            ('SYSTEM\CurrentControlSet\Control\Class\' + $driverRef),$false)
                        if ($classKey) {
                            $version=$classKey.GetValue('DriverVersion',$null,
                                [Microsoft.Win32.RegistryValueOptions]::DoNotExpandEnvironmentNames)
                            if ($version -is [string] -and $version -match '^(?:[0-9]{2}/[0-9]{2}/[0-9]{4},)?[0-9]+(?:\.[0-9]+){3}$') {
                                $driverVersion=$version
                            }
                        }
                    }
                    # IoOpenDeviceRegistryKey(PLUGPLAY_REGKEY_DEVICE) writes to Device Parameters.
                    $parameters=$deviceKey.OpenSubKey('Device Parameters',$false)
                    if ($parameters) {
                        try { $diag=Read-T70MdmDiag $parameters }
                        finally { $parameters.Close() }
                    }
                }
                try {
                    if (Get-Command Get-PnpDevice -ErrorAction Stop) {
                        $found=@(Get-PnpDevice -PresentOnly -InstanceId $instanceId -ErrorAction Stop)
                        if ($found.Count -gt 0) {
                            $present=$true
                            $pnpStatus=[string]$found[0].Status
                            try {
                                $entry=Get-PnpDeviceProperty -InstanceId $instanceId -KeyName 'DEVPKEY_Device_ProblemCode' -ErrorAction Stop
                                if ($null -ne $entry.Data) { $problem=[string][uint32]$entry.Data }
                            } catch {}
                        } else { $pnpStatus='not present'; $problem='unknown' }
                    }
                } catch {}
            } else { $pnpStatus='not enumerated'; $problem='unknown' }
        } else { $pnpStatus='not enumerated'; $problem='unknown' }
    } catch {
        $pnpStatus='unavailable'; $problem='unavailable'
    } finally {
        if ($classKey) { $classKey.Close() }
        if ($deviceKey) { $deviceKey.Close() }
        if ($parent) { $parent.Close() }
        if ($registry) { $registry.Close() }
    }
    $lines.Add(('HANA67B8 enumerated={0} present={1} status={2} problem={3}' -f
        $enumerated.ToString().ToLowerInvariant(),$present.ToString().ToLowerInvariant(),$pnpStatus,$problem))
    $lines.Add(('HANA67B8 binding service={0} driverVersion={1}' -f $boundService,$driverVersion))
    $lines.AddRange([string[]](ConvertFrom-T70MdmDiagValues $diag))
    try {
        $service=Get-Service -Name 'WwanSvc' -ErrorAction Stop
        $lines.Add(('WwanSvc status={0}' -f [string]$service.Status))
    } catch { $lines.Add('WwanSvc status=unavailable') }
    try {
        $adapters=@(Get-NetAdapter -IncludeHidden -ErrorAction Stop)
        $lines.Add((Get-T70WwanAdapterSummary $adapters))
    } catch { $lines.Add('WWAN adapter data unavailable') }
    return $lines.ToArray()
}

function Get-T70CellularReportPath {
    $desktop=[Environment]::GetFolderPath([Environment+SpecialFolder]::DesktopDirectory)
    if (-not [string]::IsNullOrWhiteSpace($desktop) -and (Test-Path -LiteralPath $desktop -PathType Container)) {
        return Join-Path $desktop ('T70Cellular-{0}.txt' -f (Get-Date -Format 'yyyyMMdd-HHmmss-fff'))
    }
    $documents=[Environment]::GetFolderPath([Environment+SpecialFolder]::MyDocuments)
    if (-not [string]::IsNullOrWhiteSpace($documents) -and (Test-Path -LiteralPath $documents -PathType Container)) {
        return Join-Path $documents ('T70Cellular-{0}.txt' -f (Get-Date -Format 'yyyyMMdd-HHmmss-fff'))
    }
    return $null
}
function Invoke-T70CellularCollection {
    $path=Get-T70CellularReportPath
    if ($null -eq $path) { Write-Host 'Cellular diagnostics could not find a desktop folder.'; return }
    [IO.File]::WriteAllLines($path,(Get-T70CellularReportLines),(New-Object System.Text.UTF8Encoding($false)))
    Write-Host 'Cellular diagnostics saved to the desktop.'
}
if ($MyInvocation.InvocationName -ne '.') { Invoke-T70CellularCollection }
