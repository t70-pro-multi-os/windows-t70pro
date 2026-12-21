# SPDX-License-Identifier: BSD-2-Clause-Patent
# Stop and collect the Global Logger trace and radio-related Windows logs.
#requires -Version 5.1
#requires -RunAsAdministrator
$ErrorActionPreference = 'Stop'

$GlobalPath = 'SYSTEM\CurrentControlSet\Control\WMI\GlobalLogger'
$Global = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey($GlobalPath, $false)
if ($null -eq $Global) { throw 'GlobalLogger is not configured. Run Install.cmd and restart first.' }
$TracePath = $Global.GetValue('FileName', $null,
    [Microsoft.Win32.RegistryValueOptions]::DoNotExpandEnvironmentNames)
$Global.Close()
if ([string]::IsNullOrWhiteSpace([string]$TracePath)) {
    $TracePath = Join-Path $env:SystemRoot 'System32\LogFiles\WMI\GlobalLogger.etl'
}
$TracePath = [Environment]::ExpandEnvironmentVariables([string]$TracePath)

$Logman = Join-Path $env:SystemRoot 'System32\logman.exe'
cmd.exe /d /c "`"$Logman`" stop `"NT Kernel Logger`" -ets >nul 2>&1"
Start-Sleep -Milliseconds 500

$TraceDirectory = Split-Path -Parent $TracePath
$TraceName = Split-Path -Leaf $TracePath
$Candidates = @(Get-ChildItem -LiteralPath $TraceDirectory -File -ErrorAction SilentlyContinue |
    Where-Object { $_.Name -eq $TraceName -or $_.Name.StartsWith($TraceName + '.') } |
    Sort-Object LastWriteTimeUtc -Descending)
if ($Candidates.Count -eq 0) { throw "No Global Logger ETL file was found beside $TracePath." }

$OutputRoot = Join-Path $env:SystemDrive 'T70Debug'
$OutputDirectory = Join-Path $OutputRoot (Get-Date -Format 'yyyyMMdd-HHmmss')
New-Item -ItemType Directory -Path $OutputDirectory -Force | Out-Null
$TraceCopy = Join-Path $OutputDirectory $Candidates[0].Name
Copy-Item -LiteralPath $Candidates[0].FullName -Destination $TraceCopy

$Tracerpt = Join-Path $env:SystemRoot 'System32\tracerpt.exe'
$Xml = Join-Path $OutputDirectory 'T70Pro-Debug.xml'
& $Tracerpt $TraceCopy -o $Xml -of XML -y | Out-Null
if ($LASTEXITCODE -ne 0) { throw "tracerpt failed with exit code $LASTEXITCODE; the ETL was preserved." }

$Channels = @(
    'System',
    'Microsoft-Windows-Kernel-PnP/Configuration',
    'Microsoft-Windows-Kernel-PnP/Driver Watchdog',
    'Microsoft-Windows-WLAN-AutoConfig/Operational',
    'Microsoft-Windows-WWAN-SVC-Events/Operational'
)
$Wevtutil = Join-Path $env:SystemRoot 'System32\wevtutil.exe'
foreach ($Channel in $Channels) {
    $FileName = ($Channel -replace '[^A-Za-z0-9_-]', '_') + '.evtx'
    & $Wevtutil epl $Channel (Join-Path $OutputDirectory $FileName) /ow:true 2>$null
}
$SetupApi = Join-Path $env:SystemRoot 'inf\setupapi.dev.log'
if (Test-Path -LiteralPath $SetupApi) {
    Copy-Item -LiteralPath $SetupApi -Destination (Join-Path $OutputDirectory 'setupapi.dev.log')
}
$DeviceDiagnostics = [System.Collections.Generic.List[string]]::new()
$DeviceDiagnostics.Add('Mtk numeric device-parameter diagnostics (binary payloads omitted).')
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
                } elseif ($Name -eq 'MtkWlanDiag' -and $Kind -eq [Microsoft.Win32.RegistryValueKind]::Binary) {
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
    'T70Pro-Debug.xml is the decoded ETW trace. The matching .etl is the original trace file.',
    'The EVTX files are exported Windows event channels; setupapi.dev.log records package selection.',
    'DeviceDiagnostics.txt contains only Mtk numeric fields and the WLAN diagnostic record; other binary values are omitted.'
)
Write-Output "T70 debug trace saved to $OutputDirectory"

