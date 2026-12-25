@echo off
rem SPDX-License-Identifier: BSD-2-Clause-Patent
rem Self-contained T70 Pro driver set installer. Works with only Certs\, Drivers\, Files.sha256 and Set.txt.
setlocal EnableExtensions DisableDelayedExpansion
set "T70_ROOT=%~dp0"
set "T70_SELF=%~f0"
title T70 Pro - Install on restart
set "PS=%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe"
if exist "%SystemRoot%\Sysnative\WindowsPowerShell\v1.0\powershell.exe" set "PS=%SystemRoot%\Sysnative\WindowsPowerShell\v1.0\powershell.exe"
set "T70_MODE=Install"
if /i "%~1"=="/repair-radios" set "T70_MODE=RepairRadios"
if /i "%~1"=="/confirm-graphics" set "T70_MODE=ConfirmGraphics"
if /i "%~1"=="/check" set "T70_MODE=Check"
if /i "%~1"=="/verify" set "T70_MODE=VerifyOnly"
set "T70_WAIT=1"
if /i "%~1"=="/quiet" set "T70_WAIT=0"
if /i "%~2"=="/quiet" set "T70_WAIT=0"
set "T70_RELAUNCHED="
"%PS%" -NoProfile -NonInteractive -ExecutionPolicy Bypass -Command "$raw=[IO.File]::ReadAllText($env:T70_SELF,[Text.Encoding]::UTF8);$m='#'+'__T70_PS_START__';$i=$raw.IndexOf($m);if($i -lt 0){throw 'Installer payload missing.'};.([scriptblock]::Create($raw.Substring($i)))"
set "RC=%errorlevel%"
if not "%RC%"=="0" if not "%RC%"=="1223" if /i not "%T70_MODE%"=="Check" if /i not "%T70_MODE%"=="VerifyOnly" echo FAILED. Do not flash a new boot image.
exit /b %RC%
#__T70_PS_START__
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Native Windows PowerShell 5.1 self-contained T70 Pro WoaUpdate installer.
$ErrorActionPreference = 'Stop'

$SelfPath = $env:T70_SELF
$ScriptRoot = if ($env:T70_ROOT) { $env:T70_ROOT } elseif ($SelfPath) { Split-Path -Parent $SelfPath } else { (Get-Location).Path }
$ScriptRoot = $ScriptRoot.TrimEnd('\', '/')
if ($ScriptRoot -match '^[A-Za-z]:$') { $ScriptRoot += '\' }

$Mode = if ($env:T70_MODE) { $env:T70_MODE } else { 'Install' }
$VerifyOnly = ($Mode -eq 'VerifyOnly')
$RepairRadios = ($Mode -eq 'RepairRadios')
$ConfirmGraphics = ($Mode -eq 'ConfirmGraphics')
$Check = ($Mode -eq 'Check')
$WaitForKey = ($env:T70_WAIT -ne '0')
$Relaunched = ($env:T70_RELAUNCHED -eq '1')

function Test-T70Admin {
    $identity = [Security.Principal.WindowsIdentity]::GetCurrent()
    try {
        $principal = [Security.Principal.WindowsPrincipal]::new($identity)
        return $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
    } finally { $identity.Dispose() }
}

function Get-T70PowerShell {
    $exe = 'WindowsPowerShell\v1.0\powershell.exe'
    $native = Join-Path $env:SystemRoot "Sysnative\$exe"
    if (Test-Path -LiteralPath $native -PathType Leaf) { return $native }
    return Join-Path $env:SystemRoot "System32\$exe"
}

function ConvertTo-Utf8B64([string]$Text) {
    return [Convert]::ToBase64String([Text.Encoding]::UTF8.GetBytes($Text))
}

if (-not $VerifyOnly -and -not (Test-T70Admin)) {
    $code = 1
    try {
        if ($Relaunched) { throw 'Administrator access was not granted. No action was run.' }
        $exe = Get-T70PowerShell
        $boot = @(
            '$f={[Text.Encoding]::UTF8.GetString([Convert]::FromBase64String($args[0]))}'
            "`$env:T70_SELF=& `$f '$(ConvertTo-Utf8B64 $SelfPath)'"
            "`$env:T70_ROOT=& `$f '$(ConvertTo-Utf8B64 $ScriptRoot)'"
            "`$env:T70_MODE=& `$f '$(ConvertTo-Utf8B64 $Mode)'"
            "`$env:T70_WAIT='$(if ($WaitForKey) { '1' } else { '0' })'"
            "`$env:T70_RELAUNCHED='1'"
            '$raw=[IO.File]::ReadAllText($env:T70_SELF,[Text.Encoding]::UTF8)'
            '$m=''#''+''__T70_PS_START__'''
            '$i=$raw.IndexOf($m)'
            'if($i -lt 0){throw ''Installer payload missing.''}'
            '.([scriptblock]::Create($raw.Substring($i)))'
        ) -join "`n"
        $encoded = [Convert]::ToBase64String([Text.Encoding]::Unicode.GetBytes($boot))
        $process = Start-Process -FilePath $exe -Verb RunAs -ArgumentList "-NoProfile -NonInteractive -ExecutionPolicy Bypass -EncodedCommand $encoded" -WorkingDirectory $ScriptRoot -Wait -PassThru -ErrorAction Stop
        if ($null -eq $process.ExitCode) { throw 'Windows did not return a process exit code.' }
        $code = $process.ExitCode
    } catch {
        $reason = $_.Exception
        while ($reason.InnerException) { $reason = $reason.InnerException }
        if ($reason -is [ComponentModel.Win32Exception] -and $reason.NativeErrorCode -eq 1223) {
            $code = 1223
            Write-Host 'Administrator request cancelled. No action was run.'
        } else {
            Write-Host $_.Exception.Message -ForegroundColor Red
            if ($WaitForKey) { & (Join-Path $env:SystemRoot 'System32\cmd.exe') /d /c pause }
        }
    }
    exit $code
}

$script:log = $null
$setName = '확인 안 됨'
$flat = $null
$result = 1
$accepted = $false
$hold = $null
$trial = $null
$clock = [Diagnostics.Stopwatch]::StartNew()
$laps = @()

function Note([string]$Message) {
    Write-Host $Message
    if ($script:log) {
        [IO.File]::AppendAllText($script:log, $Message + [Environment]::NewLine, [Text.Encoding]::UTF8)
    }
}

function Lap([string]$Stage) {
    $script:laps += '{0} {1:0.0}' -f $Stage, $clock.Elapsed.TotalSeconds
    $clock.Restart()
}

function Copy-Hashed([string]$Path, [string]$Target) {
    $sha = [Security.Cryptography.SHA256]::Create()
    $source = [IO.File]::OpenRead($Path)
    try {
        $copy = $null
        if ($Target) { $copy = New-Object IO.FileStream($Target, [IO.FileMode]::CreateNew) }
        try {
            $buffer = New-Object byte[] 1048576
            while (($count = $source.Read($buffer, 0, $buffer.Length)) -gt 0) {
                [void]$sha.TransformBlock($buffer, 0, $count, $null, 0)
                if ($copy) { $copy.Write($buffer, 0, $count) }
            }
            [void]$sha.TransformFinalBlock($buffer, 0, 0)
        } finally { if ($copy) { $copy.Dispose() } }
    } finally { $source.Dispose() }
    return [BitConverter]::ToString($sha.Hash).Replace('-', '')
}

function Check-Files([string]$Flat) {
    $index = Join-Path $ScriptRoot 'Files.sha256'
    $seen = @{}
    $names = @{}
    $files = @()
    foreach ($line in [IO.File]::ReadAllLines($index)) {
        if ($line -notmatch '^([0-9a-f]{64})  ((?:Drivers/[a-z0-9_-]+/[a-z0-9_.-]+\.(?:inf|sys|cat|dll|bin|man|json)|Drivers/MtkGnss/(?:libmnl\.so|MNL_Config\.xml)|Drivers/MtkUsbMtp(?:Function)?/T70UsbMtp\.exe|Certs/[a-z0-9_-]+\.cer|Remove-Old\.ps1|Remove\.txt|Set\.txt))$') {
            throw '파일 목록 형식이 잘못됐습니다.'
        }
        $digest = $Matches[1]
        $relative = $Matches[2]
        if ($seen.ContainsKey($relative)) { throw "목록 중복 $relative" }
        $seen[$relative] = $true
        $path = Join-Path $ScriptRoot $relative
        $entry = Get-Item -LiteralPath $path
        $target = $null
        if ($Flat -and $relative.StartsWith('Drivers/') -and -not $names.ContainsKey($entry.Name)) {
            $target = Join-Path $Flat $entry.Name
        }
        if ($entry.PSIsContainer -or ($entry.Attributes -band [IO.FileAttributes]::ReparsePoint) -or
            (Copy-Hashed $path $target) -ne $digest) {
            throw "파일 검증 실패 $relative"
        }
        if ($relative.StartsWith('Drivers/')) {
            if ($names.ContainsKey($entry.Name)) {
                $previous = $names[$entry.Name]
                $pairedHost = ($relative -eq 'Drivers/MtkUsb/MtkUsb.sys' -and
                               $previous.Relative -eq 'Drivers/MtkUsbUrsHost/MtkUsb.sys') -or
                              ($relative -eq 'Drivers/MtkUsbUrsHost/MtkUsb.sys' -and
                               $previous.Relative -eq 'Drivers/MtkUsb/MtkUsb.sys')
                if (($entry.Extension -ne '.bin' -and -not $pairedHost) -or $previous.Digest -ne $digest) {
                    throw "파일명 충돌 $relative"
                }
                continue
            }
            $names[$entry.Name] = @{ Digest = $digest; Relative = $relative }
            $files += [PSCustomObject]@{ File = $entry }
        }
    }
    $prefixLen = if ($ScriptRoot.EndsWith('\') -or $ScriptRoot.EndsWith('/')) { $ScriptRoot.Length } else { $ScriptRoot.Length + 1 }
    foreach ($name in @('Drivers','Certs')) {
        $root = Join-Path $ScriptRoot $name
        foreach ($item in Get-ChildItem -LiteralPath $root -Recurse -File -Force) {
            $key = $item.FullName.Substring($prefixLen).Replace('\','/')
            if (-not $seen.ContainsKey($key)) { throw "목록에 없는 파일 $key" }
        }
    }
    foreach ($required in @('Set.txt','Certs/T70Pro-Setup-Test-CA.cer','Certs/T70Pro-Setup-Test-Publisher.cer')) {
        if (-not $seen.ContainsKey($required)) { throw "필수 파일이 빠졌습니다. $required" }
    }
    if ($names.ContainsKey('MtkSystTimer.inf')) {
        foreach ($required in @('Certs/T70HALROOT.cer','Certs/T70HALEXT.cer')) {
            if (-not $seen.ContainsKey($required)) { throw "필수 HAL 서명 인증서 누락 $required" }
        }
    }
    $infs = @($files | Where-Object { $_.File.Extension -eq '.inf' })
    $graphicsOnly = $infs.Count -eq 2 -and $names.ContainsKey('maliwddm.inf') -and $names.ContainsKey('mtkvcu.inf')
    if (-not $infs.Count -or -not ($graphicsOnly -or $names.ContainsKey('MtkUsb.inf'))) { throw '장치 설치 목록이 비어 있거나 허브가 빠졌습니다.' }
    if ($names.ContainsKey('MtkUsbMtpFunction.inf') -or $names.ContainsKey('T70UsbMtp.exe')) {
        $mtpInf = $names['MtkUsbMtpFunction.inf']
        $mtpExe = $names['T70UsbMtp.exe']
        if (-not $mtpInf -or -not $mtpExe -or
            ($mtpInf.Relative -replace '/[^/]+$','') -ne ($mtpExe.Relative -replace '/[^/]+$','')) {
            throw 'MTP 드라이버와 응답기가 같은 패키지에 필요합니다.'
        }
    }
    foreach ($inf in $infs) {
        if (-not $names.ContainsKey($inf.File.BaseName+'.cat')) { throw "서명 목록 누락 $($inf.File.Name)" }
    }
    $display = @($infs | Where-Object { Select-String -LiteralPath $_.File.FullName -Pattern '^[^;]*ACPI\\HANA678E' -Quiet } |
        ForEach-Object { $_.File.Name })
    if ($display.Count -gt 1 -or @($display | Where-Object { $_ -notin @('maliwddm.inf','MtkDisplay.inf') }).Count) {
        throw "화면 제어 프로그램이 중복됩니다. $($display -join ', ')"
    }
    if ($names.ContainsKey('maliwddm.inf')) {
        foreach ($required in @('mtkvcu.inf','maliwddm.man','malivk.json','maliumd_arm64.dll') + @(if (-not $graphicsOnly) { 'MtkSpm.inf' })) {
            if (-not $names.ContainsKey($required)) { throw "그래픽 장치 필수 파일 누락 $required" }
        }
    }
    return $files
}

function Read-SetName {
    $lines = @([IO.File]::ReadAllLines((Join-Path $ScriptRoot 'Set.txt')))
    if ($lines[0] -notmatch '^Set: ([A-Za-z0-9._-]{1,64})$') { throw '세트 이름을 읽지 못했습니다. Set.txt' }
    $name = $Matches[1]
    Note "T70 드라이버 세트 $name"
    $lines | Select-Object -Skip 1 | ForEach-Object { Note "  $_" }
    Note "  Folder: $ScriptRoot"
    return $name
}

function Read-DriverVer([string]$Path) {
    $line = Select-String -LiteralPath $Path -Pattern '^\s*DriverVer\s*=\s*(\d+)/(\d+)/(\d+)\s*,\s*(\d+\.\d+\.\d+\.\d+)\s*(?:;.*)?$' |
        Select-Object -First 1
    if (-not $line) { throw "DriverVer를 읽지 못했습니다. $Path" }
    $g = $line.Matches[0].Groups
    $date = [datetime]::new([int]$g[3].Value, [int]$g[1].Value, [int]$g[2].Value)
    return [PSCustomObject]@{
        Date = $date; Version = [version]$g[4].Value; Package = ''
        Text = '{0}-{1}-{2} {3}' -f $g[3].Value, $g[1].Value.PadLeft(2,'0'), $g[2].Value.PadLeft(2,'0'), $g[4].Value
    }
}

function Compare-DriverVer($A, $B) {
    if ($A.Date -ne $B.Date) { return $A.Date.CompareTo($B.Date) }
    return $A.Version.CompareTo($B.Version)
}

function Get-StoreVersions($Infs) {
    $wanted = @($Infs | ForEach-Object { $_.File.Name })
    $store = @{}
    foreach ($driver in @(Get-WindowsDriver -Online)) {
        $name = [IO.Path]::GetFileName($driver.OriginalFileName)
        if ($wanted -notcontains $name) { continue }
        $ver = Read-DriverVer $driver.OriginalFileName
        $ver.Package = $driver.Driver
        if (-not $store.ContainsKey($name) -or (Compare-DriverVer $ver $store[$name]) -gt 0) { $store[$name] = $ver }
    }
    return $store
}

function Check-Versions($Infs, [string]$SetName, [switch]$Repair) {
    try { $store = Get-StoreVersions $Infs }
    catch {
        $store = $null
        Note "경고 · 설치된 드라이버 버전을 읽지 못해 비교하지 못했습니다. $($_.Exception.Message)"
    }
    $newer = @()
    $added = $updates = $same = 0
    foreach ($inf in $Infs) {
        $ver = Read-DriverVer $inf.File.FullName
        $state = '비교 안 함'
        if ($null -ne $store) {
            $have = $store[$inf.File.Name]
            if (-not $have) { $state = '설치된 것 없음'; $added++ }
            else {
                $order = Compare-DriverVer $ver $have
                if ($order -gt 0) { $state = "설치됨 $($have.Text) · 새로 바뀜"; $updates++ }
                elseif ($order -eq 0) { $state = '설치됨 · 같은 버전'; $same++ }
                else { $state = "설치됨 $($have.Text) $($have.Package) · 설치된 쪽이 더 새 버전"; $newer += $inf.File.BaseName }
            }
        }
        Note ('  {0,-18} {1,-24} {2}' -f $inf.File.BaseName, $ver.Text, $state)
    }
    if ($null -eq $store) { return [PSCustomObject]@{ Added = -1; Updates = -1; Same = 0; Newer = 0 } }
    Note "  새로 설치 $($added)개 · 업데이트 $($updates)개 · 같은 버전 $($same)개 · 설치된 쪽이 더 새 버전 $($newer.Count)개"
    if ($newer.Count) {
        if (-not ($added + $updates) -and -not $Repair) {
            throw "세트 $SetName 은 이미 설치된 드라이버보다 오래됐습니다. 새 세트의 Install.cmd를 실행해 주세요. 더 새로운 드라이버 $($newer.Count)개 · $($newer -join ', ')"
        }
        Note "경고 · 설치된 쪽이 더 새 버전이라 그대로 남는 드라이버 $($newer.Count)개 · $($newer -join ', ')"
    }
    return [PSCustomObject]@{ Added = $added; Updates = $updates; Same = $same; Newer = $newer.Count }
}

function Get-DisplayState($Requested) {
    $state = [PSCustomObject]@{
        Bound = $false; Order = 1; Problem = 0
        Conflict = $null; Service = $null; Version = $null; InstanceId = $null
    }
    $key = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey('SYSTEM\CurrentControlSet\Enum\ACPI\HANA678E')
    if ($null -eq $key) { return $state }
    try { $instances = @($key.GetSubKeyNames()) }
    finally { $key.Close() }

    foreach ($instance in $instances) {
        $id = "ACPI\HANA678E\$instance"
        $devices = @()
        try {
            $devices = @(Get-PnpDevice -InstanceId $id -PresentOnly -ErrorAction Stop)
        } catch {
            if ($_.CategoryInfo.Category -ne [System.Management.Automation.ErrorCategory]::ObjectNotFound) { throw }
        }
        foreach ($device in $devices) {
            $data = @{}
            foreach ($p in @(Get-PnpDeviceProperty -InstanceId $device.InstanceId -KeyName @('DEVPKEY_Device_Service', 'DEVPKEY_Device_DriverInfPath') -ErrorAction Stop)) {
                $data[$p.KeyName] = [string]$p.Data
            }
            $service = $data['DEVPKEY_Device_Service']
            if ([string]::IsNullOrWhiteSpace($service) -or $service -eq 'MtkDisplay') { continue }
            $infPath = $data['DEVPKEY_Device_DriverInfPath']
            if ([string]::IsNullOrWhiteSpace($infPath)) { throw "현재 HANA678E 바인딩을 확인하지 못했습니다. $id" }
            $installed = Read-DriverVer (Join-Path $env:SystemRoot "INF\$infPath")
            $state.Bound = $true
            $state.Order = Compare-DriverVer $Requested $installed
            $state.Problem = [int]$device.ConfigManagerErrorCode
            $state.Service = $service
            $state.Version = $installed.Text
            $state.InstanceId = $id
            if ($service -ne 'maliwddm') { $state.Conflict = "$service $id"; return $state }
            if ($state.Order -lt 0) { $state.Conflict = "maliwddm $($installed.Text)"; return $state }
        }
    }
    return $state
}

function Open-GpuParameters {
    return [Microsoft.Win32.Registry]::LocalMachine.CreateSubKey('SYSTEM\CurrentControlSet\Services\maliwddm\Parameters')
}

function Get-GpuTrial {
    $values = @{}
    $key = Open-GpuParameters
    try {
        foreach ($name in @('Mt6789Probation','Mt6789ProbationBoots','Mt6789ProbationBuild')) {
            $values[$name] = $key.GetValue($name)
        }
    } finally { $key.Close() }
    return $values
}

function Set-GpuTrial($Values) {
    $key = Open-GpuParameters
    try {
        foreach ($name in @('Mt6789Probation','Mt6789ProbationBoots','Mt6789ProbationBuild')) {
            if ($null -eq $Values[$name]) { $key.DeleteValue($name, $false) }
            else { $key.SetValue($name, $Values[$name], [Microsoft.Win32.RegistryValueKind]::DWord) }
        }
        $key.Flush()
    } finally { $key.Close() }
}

function Initialize-GpuTrial([bool]$NewDriver) {
    $old = Get-GpuTrial
    if ($NewDriver) {
        Set-GpuTrial @{ Mt6789Probation = 3 }
        if ((Get-GpuTrial)['Mt6789Probation'] -ne 3) { throw '그래픽 시험 보호값을 확인하지 못했습니다.' }
        return $old
    }
    if ($old['Mt6789Probation'] -and $old['Mt6789ProbationBoots'] + 1 -ge $old['Mt6789Probation']) {
        throw '이 그래픽 드라이버의 시험이 확인 없이 끝났습니다. 화면이 정상이었다면 Install.cmd /confirm-graphics 를 실행해 주세요.'
    }
}

function Select-Graphics($Packages, $Infs, [string]$Flat) {
    $gpu = @($Infs | Where-Object { $_.File.Name -eq 'maliwddm.inf' })
    if (-not $gpu.Count) { return $Infs }
    try {
        Note '현재 ACPI HANA678E 그래픽 바인딩 확인'
        if (-not @($Infs | Where-Object { $_.File.Name -eq 'MtkSpm.inf' }).Count -and
            $null -eq [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey('SYSTEM\CurrentControlSet\Services\MtkSpm')) {
            throw 'MtkSpm 드라이버를 먼저 설치해 주세요.'
        }
        $display = Get-DisplayState (Read-DriverVer $gpu[0].File.FullName)
        if ($display.Conflict) { throw $display.Conflict }
        if ($display.Bound) { Note "HANA678E service=$($display.Service) version=$($display.Version)" }
        else { Note 'HANA678E 드라이버 없음 · 새 그래픽 시험' }
        $script:trial = Initialize-GpuTrial (-not $display.Bound -or $display.Order -gt 0)
        return $Infs
    } catch {
        $script:hold = $_.Exception.Message
    }
    Note "Mali 업데이트를 설치 예약에서 제외함 · 화면 전환 보류 사유 $script:hold"
    $held = @('maliwddm.inf','mtkvcu.inf')
    $folders = @($Infs | Where-Object { $_.File.Name -in $held } | ForEach-Object { $_.File.DirectoryName })
    foreach ($f in $Packages) {
        if ($f.File.DirectoryName -in $folders) { [IO.File]::Delete((Join-Path $Flat $f.File.Name)) }
    }
    $rest = @($Infs | Where-Object { $_.File.Name -notin $held })
    if (-not $rest.Count) { throw "그래픽 세트를 설치하지 않았습니다. $script:hold" }
    return $rest
}

function Confirm-Graphics($Infs) {
    $inf = @($Infs | Where-Object { $_.File.Name -eq 'maliwddm.inf' })
    if (-not $inf.Count) { throw '이 세트에는 그래픽 드라이버가 없습니다.' }
    $display = Get-DisplayState (Read-DriverVer $inf[0].File.FullName)
    $values = Get-GpuTrial
    if (-not $display.Bound -or $display.Conflict -or $display.Order -ne 0 -or
        ($values['Mt6789Probation'] -and -not $values['Mt6789ProbationBoots'])) {
        throw "이 세트의 그래픽 드라이버로 시작한 상태가 아닙니다. 설치한 뒤 윈도우를 다시 시작하고 실행해 주세요. 현재 $($display.Service) $($display.Version)"
    }
    if ($display.Problem -eq 0) {
        Set-GpuTrial @{}
        Note "그래픽 시험 완료 · maliwddm $($display.Version)"
    } elseif ($values['Mt6789Probation'] -and $values['Mt6789ProbationBoots'] -ge $values['Mt6789Probation']) {
        Set-GpuTrial @{ Mt6789Probation = 3 }
        Note '확인이 없어 시험이 그래픽 드라이버를 멈췄습니다. 시험을 새로 시작했습니다. 윈도우를 다시 시작하고, 화면이 정상이면 Install.cmd를 한 번 더 실행해 주세요.'
    } else {
        throw "그래픽 장치가 시작되지 않았습니다. 장치 코드 $($display.Problem)"
    }
}

function Try-AutoConfirmGraphics($Infs, $VersionSummary) {
    if ($VersionSummary.Added -ne 0 -or $VersionSummary.Updates -ne 0) { return $false }
    $gpu = @($Infs | Where-Object { $_.File.Name -eq 'maliwddm.inf' })
    if (-not $gpu.Count) { return $false }
    $values = Get-GpuTrial
    if (-not $values['Mt6789Probation'] -or -not $values['Mt6789ProbationBoots']) { return $false }
    $display = Get-DisplayState (Read-DriverVer $gpu[0].File.FullName)
    if ($display.Bound -and -not $display.Conflict -and $display.Order -eq 0 -and $display.Problem -eq 0) {
        Confirm-Graphics $Infs
        return $true
    }
    return $false
}

function Get-RadioDevices([string]$HardwareId) {
    $escaped = $HardwareId.Replace('\', '\\')
    $filter = "Present = TRUE AND PNPDeviceID LIKE '$escaped\\%'"
    Get-CimInstance -ClassName Win32_PnPEntity -Filter $filter -ErrorAction Stop
}

function Repair-RadioBindings($Infs, [string]$Flat, [string]$System32) {
    $targets = @(
        @{HardwareId='ACPI\HANA67B0'; Service='MtkWlan'; Inf='MtkWlan.inf'},
        @{HardwareId='ACPI\HANA67B8'; Service='MtkMdm'; Inf='MtkMdm.inf'}
    )
    $incomplete = $false
    foreach ($target in $targets) {
        $devices = @(Get-RadioDevices $target.HardwareId)
        if ($devices.Count -ne 1) {
            Note "$($target.HardwareId) 개수 $($devices.Count) · 바인딩 상태 확인 필요"
            $incomplete = $true
            continue
        }
        $device = $devices[0]
        $problem = $device.ConfigManagerErrorCode
        if ($problem -eq 0 -and $device.Service -eq $target.Service) {
            Note "$($target.HardwareId) · $($device.Service) 시작 확인"
            continue
        }
        if ($problem -ne 28) {
            Note "$($target.HardwareId) · 장치 코드 $problem · 서비스 $($device.Service)"
            $incomplete = $true
            continue
        }
        $package = @($Infs | Where-Object { $_.File.Name -eq $target.Inf })
        if ($package.Count -ne 1) {
            Note "$($target.HardwareId) · 서명된 $($target.Inf) 패키지 누락"
            $incomplete = $true
            continue
        }
        $infPath = Join-Path $Flat $target.Inf
        Note "$($target.HardwareId) · 코드 28 · $($target.Inf) 장치 연결 시도"
        & "$System32\pnputil.exe" /add-driver $infPath /install | Out-File -LiteralPath $script:log -Append -Encoding utf8
        $code = $LASTEXITCODE
        if ($code -eq 3010) { Note "$($target.HardwareId) · 재시작 요청 · 재시작 후 장치 상태 확인"; continue }
        if ($code -notin @(0, 259)) { Note "$($target.HardwareId) · PnPUtil 종료 코드 $code"; $incomplete = $true; continue }
        $after = @(Get-RadioDevices $target.HardwareId | Where-Object { $_.PNPDeviceID -eq $device.PNPDeviceID })
        if ($after.Count -eq 1 -and $after[0].ConfigManagerErrorCode -eq 0 -and $after[0].Service -eq $target.Service) {
            Note "$($target.HardwareId) · $($after[0].Service) 시작 확인"
        } else {
            Note "$($target.HardwareId) · 바인딩 미완료 · 장치 코드 $($after.ConfigManagerErrorCode)"
            $incomplete = $true
        }
    }
    if ($incomplete) { throw '무선 장치 상태가 아직 정상으로 확인되지 않았습니다.' }
}

function Test-StoreCertificate([string]$Store, [string]$Path) {
    $certificate = New-Object Security.Cryptography.X509Certificates.X509Certificate2($Path)
    $have = New-Object Security.Cryptography.X509Certificates.X509Store($Store, [Security.Cryptography.X509Certificates.StoreLocation]::LocalMachine)
    $have.Open([Security.Cryptography.X509Certificates.OpenFlags]::ReadOnly)
    try {
        return $have.Certificates.Find([Security.Cryptography.X509Certificates.X509FindType]::FindByThumbprint, $certificate.Thumbprint, $false).Count -gt 0
    } finally { $have.Close() }
}

function Stop-WatchdogTrace {
    $key = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey('SYSTEM\CurrentControlSet\Control\WMI\GlobalLogger', $true)
    if (-not $key) { return }
    try {
        $start = $key.GetValue('Start')
        $file = [string]$key.GetValue('FileName')
        if ($start -ne 1) { return }
        if ($file -notlike '*\T70Pro-Watchdog.etl') {
            Note '부팅 추적이 켜져 있습니다.'
            return
        }
        $key.SetValue('Start', 0, [Microsoft.Win32.RegistryValueKind]::DWord)
        $key.Flush()
    } finally { $key.Close() }
    try {
        $logman = Join-Path $env:SystemRoot 'System32\logman.exe'
        if (Test-Path -LiteralPath $logman) { & $logman stop GlobalLogger -ets 2>$null | Out-Null }
    } catch { }
    Note '남아 있던 워치독 부팅 추적을 껐습니다.'
}

function Set-DumpCount {
    $path = 'SYSTEM\CurrentControlSet\Control\CrashControl'
    $key = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey($path, $true)
    if (-not $key) { return }
    try {
        $have = $key.GetValue('MinidumpsCount')
        if ($have -is [int] -and $have -ge 50) { return }
        $key.SetValue('MinidumpsCount', 50, [Microsoft.Win32.RegistryValueKind]::DWord)
        $key.Flush()
    } finally { $key.Close() }
    $was = if ($null -eq $have) { '기본값' } else { "$have" }
    Note "미니덤프 보관 개수를 $was 에서 50으로 늘렸습니다(MinidumpsCount)."
}

function Apply-CpuWorkProfile {
    if (-not (Test-Path 'HKLM:\SYSTEM\CurrentControlSet\Enum\ACPI\HANA6799')) { return }
    if (-not ('T70WorkPolicy' -as [type])) {
        Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.Runtime.InteropServices;
public static class T70WorkPolicy {
    [DllImport("powrprof.dll")] static extern uint PowerGetActiveScheme(IntPtr root, out IntPtr scheme);
    [DllImport("powrprof.dll")] static extern uint PowerSetActiveScheme(IntPtr root, ref Guid scheme);
    [DllImport("kernel32.dll")] static extern IntPtr LocalFree(IntPtr ptr);
    [DllImport("powrprof.dll")] static extern uint PowerReadACValueIndex(IntPtr root, ref Guid plan, ref Guid group, ref Guid id, out uint val);
    [DllImport("powrprof.dll")] static extern uint PowerReadDCValueIndex(IntPtr root, ref Guid plan, ref Guid group, ref Guid id, out uint val);
    [DllImport("powrprof.dll")] static extern uint PowerWriteACValueIndex(IntPtr root, ref Guid plan, ref Guid group, ref Guid id, uint val);
    [DllImport("powrprof.dll")] static extern uint PowerWriteDCValueIndex(IntPtr root, ref Guid plan, ref Guid group, ref Guid id, uint val);
    static Guid processor = new Guid("54533251-82be-4824-96c1-47b60b740d00");
    static void Check(uint rc) { if (rc != 0) throw new Win32Exception((int)rc); }
    public static Guid Active() {
        IntPtr p;
        Check(PowerGetActiveScheme(IntPtr.Zero, out p));
        try { return (Guid)Marshal.PtrToStructure(p, typeof(Guid)); }
        finally { LocalFree(p); }
    }
    public static int Read(Guid plan, Guid setting, bool ac) {
        uint value;
        uint rc = ac ? PowerReadACValueIndex(IntPtr.Zero, ref plan, ref processor, ref setting, out value)
                     : PowerReadDCValueIndex(IntPtr.Zero, ref plan, ref processor, ref setting, out value);
        if (rc == 2 || rc == 1168) return -1;
        Check(rc);
        return checked((int)value);
    }
    public static void Write(Guid plan, Guid setting, bool ac, uint value) {
        Check(ac ? PowerWriteACValueIndex(IntPtr.Zero, ref plan, ref processor, ref setting, value)
                 : PowerWriteDCValueIndex(IntPtr.Zero, ref plan, ref processor, ref setting, value));
    }
    public static void Apply(Guid plan) {
        if (Active() != plan) throw new InvalidOperationException("Active power plan changed.");
        Check(PowerSetActiveScheme(IntPtr.Zero, ref plan));
    }
}
'@
    }
    $cpuKeys = [ordered]@{
        CPMAXCORES  = [guid]'ea062031-0e34-4ff1-9b6d-eb1059334028'
        CPMINCORES  = [guid]'0cc5b647-c1df-4637-891a-dec35c318583'
        CPMAXCORES1 = [guid]'ea062031-0e34-4ff1-9b6d-eb1059334029'
        CPMINCORES1 = [guid]'0cc5b647-c1df-4637-891a-dec35c318584'
    }
    $mutex = New-Object Threading.Mutex($false, 'Global\T70ProCpuWorkPolicy')
    try {
        try { $owner = $mutex.WaitOne(0) } catch [Threading.AbandonedMutexException] { $owner = $true }
        if (-not $owner) { return }
        try {
            $plan = [T70WorkPolicy]::Active()
            $bkKey = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey('SOFTWARE\T70Pro\CpuWork')
            $existing = $null
            if ($bkKey) { try { $existing = $bkKey.GetValue([string]$plan) } finally { $bkKey.Close() } }
            if ($existing) { Note 'CPU 프로필 · 이미 적용됨'; return }
            $changes = @()
            foreach ($source in 'AC','DC') {
                $ac = ($source -eq 'AC')
                foreach ($cls in '','1') {
                    $ceil = [T70WorkPolicy]::Read($plan, $cpuKeys['CPMAXCORES'+$cls], $ac)
                    $floor = [T70WorkPolicy]::Read($plan, $cpuKeys['CPMINCORES'+$cls], $ac)
                    if ($ceil -ge 0 -and $floor -ge 0 -and $floor -lt $ceil) {
                        $changes += [pscustomobject]@{ Source=$source; Name=('CPMINCORES'+$cls); Original=$floor; Work=$ceil }
                    }
                }
            }
            if (-not $changes.Count) { return }
            $saveKey = [Microsoft.Win32.Registry]::LocalMachine.CreateSubKey('SOFTWARE\T70Pro\CpuWork')
            try { $saveKey.SetValue([string]$plan, (ConvertTo-Json -InputObject @($changes) -Compress), [Microsoft.Win32.RegistryValueKind]::String) }
            finally { $saveKey.Close() }
            try {
                foreach ($c in $changes) {
                    $ac = ($c.Source -eq 'AC')
                    [T70WorkPolicy]::Write($plan, $cpuKeys[$c.Name], $ac, [uint32]$c.Work)
                    if ([T70WorkPolicy]::Read($plan, $cpuKeys[$c.Name], $ac) -ne $c.Work) { throw "Readback failed for $($c.Name) on $($c.Source)." }
                    Note "  CPU $($c.Source) $($c.Name) $($c.Original) -> $($c.Work)"
                }
                [T70WorkPolicy]::Apply($plan)
                Note 'CPU 코어 파킹 해제 프로필 적용 완료'
            } catch {
                foreach ($c in $changes) {
                    try { [T70WorkPolicy]::Write($plan, $cpuKeys[$c.Name], ($c.Source -eq 'AC'), [uint32]$c.Original) } catch { }
                }
                try { [T70WorkPolicy]::Apply($plan) } catch { }
                $delKey = [Microsoft.Win32.Registry]::LocalMachine.CreateSubKey('SOFTWARE\T70Pro\CpuWork')
                try { $delKey.DeleteValue([string]$plan, $false) } finally { $delKey.Close() }
                throw
            }
        } finally { $mutex.ReleaseMutex() }
    } finally { $mutex.Dispose() }
}

function Save-Registry {
    $saved = @()
    foreach ($name in @('DRIVERS', 'SYSTEM', 'SOFTWARE')) {
        $key = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey($name)
        if (-not $key) { $saved += "$name 열려 있지 않음"; continue }
        try { $code = [T70DriverSet]::Flush($key) } finally { $key.Close() }
        if ($code -eq 0) { $saved += $name } else { $saved += "$name 실패 $code" }
    }
    Note "레지스트리 저장 · $($saved -join ' · ')"
    if ("$saved" -match '실패') { Note '경고 · 설치 예약을 디스크에 다 쓰지 못했습니다. 바로 다시 시작해 주세요.' }
}

function Read-Catalog([string]$Path) {
    $line = Select-String -LiteralPath $Path -Pattern '^\s*CatalogFile(?:\.\w+)?\s*=\s*([^\s;]+)' | Select-Object -First 1
    if ($line) { return $line.Matches[0].Groups[1].Value.ToLowerInvariant() }
    return ''
}

function Read-InfDevices([string]$Path) {
    $sections = @{}
    $section = ''
    foreach ($line in [IO.File]::ReadAllLines($Path)) {
        $text = ($line -replace ';.*$', '').Trim()
        if ($text -match '^\[(.+)\]$') { $section = $Matches[1].Trim().ToLowerInvariant(); continue }
        $at = $text.IndexOf('=')
        if ($at -lt 0) { continue }
        if (-not $sections.ContainsKey($section)) { $sections[$section] = New-Object Collections.ArrayList }
        [void]$sections[$section].Add(@($text.Substring($at + 1).Split(',') | ForEach-Object { $_.Trim().Trim('"') }))
    }
    foreach ($maker in $sections['manufacturer']) {
        foreach ($models in @($maker[0]) + @($maker | Select-Object -Skip 1 | ForEach-Object { $maker[0] + '.' + $_ })) {
            foreach ($entry in $sections[$models.ToLowerInvariant()]) {
                $ids = @($entry | Select-Object -Skip 1 | Where-Object { $_ })
                if ($ids.Count) { [PSCustomObject]@{ Ids = $ids } }
            }
        }
    }
}

function Get-ProviderReason([string]$HardwareId, $Present) {
    if ($HardwareId -notin @('MTK\MT6789_FM', 'MTK\MT6789_GNSS', 'ACPI\HANA67B0', 'ACPI\HANA6795')) {
        if ($HardwareId -like 'ACPI\*') { return '지금 부팅판의 ACPI에 이 장치가 없습니다.' }
        return ''
    }
    $conn = @($Present | Where-Object { $_.InstanceId -like 'ACPI\HANA6796\*' })
    if (-not $conn.Count) { return 'MtkConn 장치 ACPI\HANA6796 이 없습니다. 지금 부팅판의 ACPI를 확인해 주세요.' }
    $values = @()
    $key = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey("SYSTEM\CurrentControlSet\Enum\$($conn[0].InstanceId)\Device Parameters")
    if ($key) {
        try {
            foreach ($name in @('MtkConnStage', 'MtkConnStatus', 'MtkConnDetail', 'MtkConnStartOriginalStatus', 'MtkConnAcpiReadyStatus')) {
                $value = $key.GetValue($name)
                if ($value -is [int]) { $values += '{0}=0x{1:X8}' -f $name, $value }
            }
        } finally { $key.Close() }
    }
    return "MtkConn(ACPI\HANA6796)이 만드는 장치입니다. MtkConn 장치 코드 $([int]$conn[0].ConfigManagerErrorCode) · $($values -join ' ')"
}

function Check-Set {
    $present = @(Get-PnpDevice -PresentOnly)
    $count = @{ ok = 0; old = 0; missing = 0; failed = 0; unknown = 0 }
    $infs = @(Get-ChildItem -LiteralPath (Join-Path $ScriptRoot 'Drivers') -Recurse -File -Filter '*.inf' | Sort-Object Name |
        ForEach-Object { [PSCustomObject]@{ File = $_ } })
    $store = $null
    Note '설치 확인 · 패키지 · 세트의 버전 · 장치 상태'
    foreach ($item in $infs) {
        $inf = $item.File
        $ver = Read-DriverVer $inf.FullName
        $catalog = Read-Catalog $inf.FullName
        $extension = Select-String -LiteralPath $inf.FullName -Pattern '^\s*Class\s*=\s*Extension\b' -Quiet
        foreach ($entry in Read-InfDevices $inf.FullName) {
            $devices = @($present | Where-Object {
                $ids = @($_.HardwareID) + @($_.CompatibleID)
                @($entry.Ids | Where-Object { $ids -contains $_ }).Count })
            if (-not $devices.Count) {
                if ($null -eq $store) { $store = Get-StoreVersions $infs }
                $have = $store[$inf.Name]
                if (-not $have) { $kind = 'old'; $state = '장치 없음 · 드라이버도 설치되지 않음' }
                elseif ((Compare-DriverVer $ver $have) -gt 0) { $kind = 'old'; $state = "장치 없음 · 설치된 드라이버는 이전 버전 $($have.Text) $($have.Package)" }
                else { $kind = 'missing'; $state = "장치 없음 · 드라이버는 설치됨 $($have.Package)" }
                $count[$kind]++
                Note ('  {0,-18} {1,-24} {2} · {3}' -f $inf.BaseName, $ver.Text, $state, $entry.Ids[0])
                $reason = Get-ProviderReason $entry.Ids[0] $present
                if ($reason) { Note "      $reason" }
                continue
            }
            foreach ($device in $devices) {
                $data = @{}
                Get-PnpDeviceProperty -InstanceId $device.InstanceId -KeyName 'DEVPKEY_Device_DriverInfPath', 'DEVPKEY_Device_ExtendedConfigurationIds', 'DEVPKEY_Device_ProblemStatus' -ErrorAction SilentlyContinue |
                    ForEach-Object { $data[$_.KeyName] = $_.Data }
                $base = [string]$data['DEVPKEY_Device_DriverInfPath']
                $bound = @($base) + @($data['DEVPKEY_Device_ExtendedConfigurationIds'] | ForEach-Object { [regex]::Match([string]$_, '(?i)[\w.-]+\.inf').Value }) | Where-Object { $_ }
                $have = $null
                foreach ($name in $bound) {
                    $path = Join-Path $env:SystemRoot "INF\$name"
                    if ((Test-Path -LiteralPath $path) -and (Read-Catalog $path) -eq $catalog) {
                        $have = Read-DriverVer $path
                        $have.Package = $name
                        break
                    }
                }
                $problem = [int]$device.ConfigManagerErrorCode
                if ($have) {
                    $order = Compare-DriverVer $ver $have
                    if ($order -gt 0) { $kind = 'old'; $state = "이전 버전 $($have.Text) $($have.Package)" }
                    elseif ($problem) { $kind = 'failed'; $state = '시작 실패' }
                    elseif ($order -lt 0) { $kind = 'ok'; $state = "정상 · 더 새 버전 $($have.Text)" }
                    else { $kind = 'ok'; $state = '정상' }
                } elseif ($extension) { $kind = 'unknown'; $state = '확장 INF · 적용 여부를 읽지 못함' }
                elseif ($base) { $kind = 'old'; $state = "다른 드라이버 $base" }
                else { $kind = 'failed'; $state = '드라이버 없음' }
                if ($problem) { $state += ' · 장치 코드 {0} (0x{1:X8})' -f $problem, [int]$data['DEVPKEY_Device_ProblemStatus'] }
                $count[$kind]++
                Note ('  {0,-18} {1,-24} {2} · {3}' -f $inf.BaseName, $ver.Text, $state, $device.InstanceId)
            }
        }
    }
    Note "  정상 $($count.ok)개 · 이전 버전 $($count.old)개 · 장치 없음 $($count.missing)개 · 실패 $($count.failed)개 · 확인 못 함 $($count.unknown)개"
    if ($count.old) { Note '이전 버전 · 세트가 적용되지 않은 드라이버가 있습니다. Install.cmd를 실행하고 윈도우를 다시 시작해 주세요.' }
    if ($count.failed) { Note '실패 · 시작하지 못한 장치가 있습니다.' }
    if ($count.missing) { Note '장치 없음 · 윈도우에 보이지 않는 장치입니다. 드라이버는 설치되어 있어 장치가 나타나면 적용됩니다.' }
    if ($count.old + $count.failed) { return 1 }
    return 0
}

function Load-SetApi {
    if (-not ('T70DriverSet' -as [type])) {
        Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class T70DriverSet
{
    [DllImport("advapi32.dll", ExactSpelling=true)]
    [DefaultDllImportSearchPaths(DllImportSearchPath.System32)]
    private static extern int RegFlushKey(Microsoft.Win32.SafeHandles.SafeRegistryHandle key);
    public static int Flush(Microsoft.Win32.RegistryKey key) { return RegFlushKey(key.Handle); }
    [DllImport("newdev.dll", CharSet=CharSet.Unicode, ExactSpelling=true, SetLastError=true)]
    [DefaultDllImportSearchPaths(DllImportSearchPath.System32)]
    private static extern bool DiInstallDriverW(IntPtr parent, string path, uint flags, out int reboot);
    public static int Stage(string path, out int reboot)
    {
        const uint DIIRFLAG_INSTALL_AS_SET = 0x40;
        if (DiInstallDriverW(IntPtr.Zero, path, DIIRFLAG_INSTALL_AS_SET, out reboot)) return 0;
        int error = Marshal.GetLastWin32Error();
        return error == 0 ? -1 : error;
    }
}
'@
    }
}

try {
    if (-not $VerifyOnly) {
        $build = (Get-ItemProperty -LiteralPath 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion' -Name CurrentBuildNumber).CurrentBuildNumber
        if ([int]$build -lt 16299 -or -not [Environment]::Is64BitProcess) {
            throw '재시작 설치를 지원하는 64비트 윈도우에서 실행해 주세요.'
        }
        $logs = Join-Path $ScriptRoot 'Logs'
        [void][IO.Directory]::CreateDirectory($logs)
        $stamp = Get-Date -Format yyyyMMdd-HHmmss-fff
        $logName = if ($Check) { "check-$stamp.log" } else { "install-$stamp.log" }
        $script:log = Join-Path $logs $logName
    }
    if ($Check) {
        $setName = Read-SetName
        $result = Check-Set
    } else {
        if (-not $ConfirmGraphics) {
            $parent = if ($VerifyOnly) { [IO.Path]::GetTempPath() } else { Join-Path $env:SystemRoot 'Temp' }
            $flat = (New-Item -ItemType Directory -Path (Join-Path $parent ('T70Set-' + [Guid]::NewGuid().ToString('N')))).FullName
        }
        $packages = @(Check-Files $flat)
        Lap '파일 대조와 복사'
        $infs = @($packages | Where-Object { $_.File.Extension -eq '.inf' })
        $setName = Read-SetName
        if ($ConfirmGraphics) {
            Confirm-Graphics $infs
            $result = 0
        } elseif ($VerifyOnly) {
            Note "T70 통합 설치 검증 · 장치 $($infs.Count)개"
            foreach ($inf in $infs) { Note ('  {0,-18} {1}' -f $inf.File.BaseName, (Read-DriverVer $inf.File.FullName).Text) }
            Note '파일 대조 완료'
            $result = 0
        } else {
            if ($RepairRadios) { Note 'T70 무선 장치 상태 확인 및 복구' }
            else { Note "T70 통합 설치 · 장치 $($infs.Count)개 · 재시작 때 적용" }
            $summary = Check-Versions $infs $setName -Repair:$RepairRadios
            Lap '버전 비교'
            if (-not $RepairRadios -and (Try-AutoConfirmGraphics $infs $summary)) {
                $result = 0
            } else {
                Stop-WatchdogTrace
                Set-DumpCount
                if (-not $RepairRadios) { Load-SetApi }
                $sys = Join-Path $env:SystemRoot 'System32'
                $signers = @('Root,T70Pro-Setup-Test-CA.cer','TrustedPublisher,T70Pro-Setup-Test-Publisher.cer')
                if (@($infs | Where-Object { $_.File.Name -eq 'MtkSystTimer.inf' }).Count) {
                    $signers += 'Root,T70HALROOT.cer','TrustedPublisher,T70HALEXT.cer'
                }
                foreach ($pair in $signers) {
                    $store, $filename = $pair.Split(',')
                    $cert = Join-Path $ScriptRoot ("Certs/" + $filename)
                    if (Test-StoreCertificate $store $cert) { continue }
                    & "$sys\certutil.exe" -addstore -f $store $cert | Out-File -LiteralPath $script:log -Append -Encoding utf8
                    if ($LASTEXITCODE -ne 0) { throw "인증서 등록 실패 $filename" }
                }
                Lap '인증서'
                if ($RepairRadios) {
                    Repair-RadioBindings $infs $flat $sys
                } else {
                    $infs = @(Select-Graphics $packages $infs $flat)
                    & "$sys\reg.exe" add 'HKLM\SYSTEM\CurrentControlSet\Control\TimeZoneInformation' /v RealTimeIsUniversal /t REG_DWORD /d 1 /f | Out-File -LiteralPath $script:log -Append -Encoding utf8
                    if ($LASTEXITCODE -ne 0) { throw '시계 설정 실패' }
                    Note "DiInstallDriverW INSTALL_AS_SET count=$($infs.Count)"
                    [int]$reboot = 0
                    $code = [T70DriverSet]::Stage($flat, [ref]$reboot)
                    if ($code -ne 0) { throw ('통합 설치 예약 실패 0x{0:X8}' -f $code) }
                    $accepted = $true
                    Lap '설치 예약'
                    Save-Registry
                    Lap '레지스트리 저장'
                    try {
                        Apply-CpuWorkProfile
                        Lap 'CPU 프로필'
                    } catch { Note ('CPU 프로필 생략 · ' + $_.Exception.Message) }
                    Note "장치 $($infs.Count)개 설치 예약 완료 (NeedReboot=$reboot)."
                    Note '지금 윈도우를 다시 시작해야 새 드라이버가 적용됩니다. 시스템 종료가 아니라 다시 시작을 고르고, 부팅판은 지금 것을 그대로 두세요.'
                    Note '다시 시작한 뒤 Install.cmd /check 로 적용 결과를 볼 수 있습니다.'
                    if ($null -ne $trial) { Note '그래픽 시험 시작 · 다시 시작한 뒤 화면이 정상이면 Install.cmd를 한 번 더 실행해 확정해 주세요. 확인이 없으면 세 번째 시작부터 기본 화면을 씁니다.' }
                }
                $result = 0
            }
        }
    }
} catch {
    Write-Host "오류 $($_.Exception.Message)" -ForegroundColor Red
    if ($script:log) { Write-Output "FAILED $($_.Exception.Message)" | Out-File -LiteralPath $script:log -Append -Encoding utf8 }
    if ($null -ne $trial -and -not $accepted) { Set-GpuTrial $trial }
} finally {
    if ($flat) {
        try { Remove-Item -LiteralPath $flat -Recurse -Force }
        catch { Write-Warning "임시 폴더를 지우지 못했습니다. $flat" }
    }
    if (-not $VerifyOnly) {
        if ($laps.Count) { Note "걸린 시간(초) · $($laps -join ' · ')" }
        Note "결과 · 세트 $setName · $(if ($result -ne 0) { '실패' } elseif ($hold) { "성공 · 그래픽 제외 · $hold" } else { '성공' })"
    }
    if ($script:log) { Write-Host "기록 $script:log" }
    if ($accepted -and $result -ne 0) { Write-Warning '윈도우가 이미 설치를 예약했습니다. 다시 실행하지 마세요.' }
    if ($WaitForKey) {
        if ($result -ne 0) { Write-Host "Install exited with code $result." -ForegroundColor Red }
        & (Join-Path $env:SystemRoot 'System32\cmd.exe') /d /c pause
    }
}
exit $result
