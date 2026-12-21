# SPDX-License-Identifier: BSD-2-Clause-Patent
# Stop and collect the Global Logger trace and radio-related Windows logs.
#requires -Version 5.1
#requires -RunAsAdministrator
$ErrorActionPreference = 'Stop'

$OutputRoot = Join-Path $env:SystemDrive 'T70Debug'
$OutputDirectory = Join-Path $OutputRoot (Get-Date -Format 'yyyyMMdd-HHmmss-fff')
New-Item -ItemType Directory -Path $OutputDirectory -Force | Out-Null

$GlobalPath = 'SYSTEM\CurrentControlSet\Control\WMI\GlobalLogger'
$Global = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey($GlobalPath, $false)
if ($Global) {
    try {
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

$Channels = @(
    'System',
    'Microsoft-Windows-Kernel-PnP/Configuration',
    'Microsoft-Windows-Kernel-PnP/Driver Watchdog',
    'Microsoft-Windows-DriverFrameworks-UserMode/Operational',
    'Microsoft-Windows-Storage-Storport/Operational',
    'Microsoft-Windows-USB-UCX/Operational',
    'Microsoft-Windows-USB-USBHUB3/Operational',
    'Microsoft-Windows-WLAN-AutoConfig/Operational',
    'Microsoft-Windows-WWAN-SVC-Events/Operational'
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
$SetupApi = Join-Path $env:SystemRoot 'inf\setupapi.dev.log'
if (Test-Path -LiteralPath $SetupApi) {
    Copy-Item -LiteralPath $SetupApi -Destination (Join-Path $OutputDirectory 'setupapi.dev.log')
}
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
$DeviceDiagnostics = [System.Collections.Generic.List[string]]::new()
$DeviceDiagnostics.Add('Mtk numeric device-parameter diagnostics.')
$EnumRoot = 'SYSTEM\CurrentControlSet\Enum\ACPI'
$RegistryRoot = [Microsoft.Win32.Registry]::LocalMachine
$HardwareRoot = $RegistryRoot.OpenSubKey($EnumRoot, $false)
if ($HardwareRoot) {
    foreach ($HardwareId in $HardwareRoot.GetSubKeyNames()) {
        $DeviceKey = $RegistryRoot.OpenSubKey(($EnumRoot + '\' + $HardwareId), $false)
        if (-not $DeviceKey) { continue }
        foreach ($Instance in $DeviceKey.GetSubKeyNames()) {
            $Parameters = $RegistryRoot.OpenSubKey(($EnumRoot + '\' + $HardwareId + '\' + $Instance + '\Device Parameters'), $false)
            if (-not $Parameters) { continue }
            foreach ($Name in $Parameters.GetValueNames() | Where-Object { $_ -like 'Mtk*' -and $_ -notmatch '(?i)(imei|imsi|iccid|phone|subscriber|apn|password|mac|address|serial)' }) {
                $Kind = $Parameters.GetValueKind($Name)
                if ($Kind -eq [Microsoft.Win32.RegistryValueKind]::DWord) {
                    $Value = [int]$Parameters.GetValue($Name)
                    $DeviceDiagnostics.Add(($HardwareId + '\' + $Instance + ' ' + $Name + '=0x' + $Value.ToString('X8')))
                } elseif ($Kind -eq [Microsoft.Win32.RegistryValueKind]::QWord) {
                    $Value = [long]$Parameters.GetValue($Name)
                    $DeviceDiagnostics.Add(($HardwareId + '\' + $Instance + ' ' + $Name + '=0x' + $Value.ToString('X16')))
                } elseif ($Name -in @('MtkWlanDiag', 'MtkWlanFwdlDiag', 'MtkBtifWmtDiag', 'MtkBatteryDiag') -and $Kind -eq [Microsoft.Win32.RegistryValueKind]::Binary) {
                    $Value = [byte[]]$Parameters.GetValue($Name)
                    $DeviceDiagnostics.Add(($HardwareId + '\' + $Instance + ' ' + $Name + '=0x' + [BitConverter]::ToString($Value).Replace('-', '')))
                }
            }
            $Parameters.Close()
        }
        $DeviceKey.Close()
    }
    $HardwareRoot.Close()
}
$DeviceDiagnostics | Set-Content -LiteralPath (Join-Path $OutputDirectory 'DeviceDiagnostics.txt') -Encoding UTF8
Set-Content -LiteralPath (Join-Path $OutputDirectory 'README.txt') -Encoding UTF8 -Value @(
    'T70 driver debug trace collected by Collect-T70Debug.ps1.',
    'The ETL files contain the original events. T70Pro-Debug.xml is a decoded copy when available.',
    'The watchdog capture retains the ETL for DPC, ISR, scheduler, registry and disk I/O analysis.',
    'CrashInventory.txt lists existing crash dump timestamps.',
    'The EVTX files are exported Windows event channels; setupapi.dev.log records package selection.',
    'DeviceDiagnostics.txt contains Mtk numeric fields and selected WLAN, BTIF and battery diagnostic records.'
)
Write-Output "T70 debug trace saved to $OutputDirectory"

