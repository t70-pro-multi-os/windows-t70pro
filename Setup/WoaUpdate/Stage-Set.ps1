# SPDX-License-Identifier: BSD-2-Clause-Patent
# Run from Install.cmd in an elevated, native Windows PowerShell session.
[CmdletBinding()]
param([switch]$VerifyOnly, [switch]$RepairRadios, [switch]$ConfirmGraphics)
$ErrorActionPreference = 'Stop'
$script:log = $null
$setName = '확인 안 됨'
$flat = $null
$result = 1
$accepted = $false
$hold = $null       # why the graphics packages stay out of this run
$trial = $null      # what a new graphics trial replaced
function Note([string]$Message) {
    Write-Host $Message
    if ($script:log) {
        [IO.File]::AppendAllText($script:log, $Message + [Environment]::NewLine, [Text.Encoding]::UTF8)
    }
}
function Check-Files {
    $index = Join-Path $PSScriptRoot 'Files.sha256'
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
        $path = Join-Path $PSScriptRoot $relative
        $entry = Get-Item -LiteralPath $path
        if ($entry.PSIsContainer -or ($entry.Attributes -band [IO.FileAttributes]::ReparsePoint) -or
            (Get-FileHash -Algorithm SHA256 -LiteralPath $path).Hash -ne $digest) {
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
            $files += [PSCustomObject]@{File=$entry; Digest=$digest}
        }
    }
    foreach ($name in @('Drivers','Certs')) {
        $root = Join-Path $PSScriptRoot $name
        foreach ($item in Get-ChildItem -LiteralPath $root -Recurse -File -Force) {
            $key = $item.FullName.Substring($PSScriptRoot.Length + 1).Replace('\','/')
            if (-not $seen.ContainsKey($key)) { throw "목록에 없는 파일 $key" }
        }
    }
    foreach ($required in @('Set.txt','Remove-Old.ps1','Remove.txt','Certs/T70Pro-Setup-Test-CA.cer','Certs/T70Pro-Setup-Test-Publisher.cer')) {
        if (-not $seen.ContainsKey($required)) { throw "필수 파일이 빠졌습니다. $required" }
    }
    if ($names.ContainsKey('MtkSystTimer.inf')) {
        foreach ($required in @('Certs/T70HALROOT.cer','Certs/T70HALEXT.cer')) {
            if (-not $seen.ContainsKey($required)) { throw "필수 HAL 서명 인증서 누락 $required" }
        }
    }
    $infs = @($files | Where-Object { $_.File.Extension -eq '.inf' })
    # A graphics set: the display and the video driver of one build, nothing else.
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
    # GPU0 takes one driver: maliwddm, or the display-only MtkDisplay.
    $display = @($infs | Where-Object { Select-String -LiteralPath $_.File.FullName -Pattern '^[^;]*ACPI\\HANA678E' -Quiet } |
        ForEach-Object { $_.File.Name })
    if ($display.Count -gt 1 -or @($display | Where-Object { $_ -notin @('maliwddm.inf','MtkDisplay.inf') }).Count) {
        throw "화면 제어 프로그램이 중복됩니다. $($display -join ', ')"
    }
    if ($names.ContainsKey('maliwddm.inf')) {
        # A graphics set needs the installed MtkSpm (Select-Graphics).
        foreach ($required in @('mtkvcu.inf','maliwddm.man','malivk.json','maliumd_arm64.dll') + @(if (-not $graphicsOnly) { 'MtkSpm.inf' })) {
            if (-not $names.ContainsKey($required)) { throw "그래픽 장치 필수 파일 누락 $required" }
        }
    }
    return $files
}
function Read-SetName {
    $lines = @([IO.File]::ReadAllLines((Join-Path $PSScriptRoot 'Set.txt')))
    if ($lines[0] -notmatch '^Set: ([A-Za-z0-9._-]{1,64})$') { throw '세트 이름을 읽지 못했습니다. Set.txt' }
    $name = $Matches[1]
    Note "T70 드라이버 세트 $name"
    $lines | Select-Object -Skip 1 | ForEach-Object { Note "  $_" }
    Note "  Folder: $PSScriptRoot"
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
# Of packages with equal rank Windows takes the most recent DriverVer date,
# then the highest version (MSDN "How Windows Selects Drivers"), and
# DIIRFLAG_INSTALL_AS_SET ignores DIIRFLAG_FORCE_INF (MSDN DiInstallDriverW).
# So an older package changes nothing, and one the store lacks gets installed.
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
    if ($null -eq $store) { return }
    Note "  새로 설치 $($added)개 · 업데이트 $($updates)개 · 같은 버전 $($same)개 · 설치된 쪽이 더 새 버전 $($newer.Count)개"
    if (-not $newer.Count) { return }
    if (-not ($added + $updates) -and -not $Repair) {
        throw "세트 $SetName 은 이미 설치된 드라이버보다 오래됐습니다. 새 세트의 Install.cmd를 실행해 주세요. 더 새로운 드라이버 $($newer.Count)개 · $($newer -join ', ')"
    }
    Note "경고 · 설치된 쪽이 더 새 버전이라 그대로 남는 드라이버 $($newer.Count)개 · $($newer -join ', ')"
}
# The T70 GPU function and the driver it is bound to now. Order compares the
# set's DriverVer with that of the INF this driver was installed from, which
# Windows keeps a copy of (MSDN DEVPKEY_Device_DriverInfPath): 1 is an update.
function Get-DisplayState($Requested) {
    $state = [PSCustomObject]@{
        Bound = $false
        Order = 1
        Problem = 0
        Conflict = $null
        Service = $null
        Version = $null
        InstanceId = $null
    }
    $path = 'SYSTEM\CurrentControlSet\Enum\ACPI\HANA678E'
    $key = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey($path)
    if ($null -eq $key) { return $state }
    try { $instances = @($key.GetSubKeyNames()) }
    finally { $key.Close() }

    foreach ($instance in $instances) {
        $id = "ACPI\HANA678E\$instance"
        $devices = @()
        try {
            $devices = @(Get-PnpDevice -InstanceId $id -PresentOnly -ErrorAction Stop)
        } catch {
            if ($_.CategoryInfo.Category -ne [System.Management.Automation.ErrorCategory]::ObjectNotFound) {
                throw
            }
        }
        foreach ($device in $devices) {
            $propertyNames = @('DEVPKEY_Device_Service', 'DEVPKEY_Device_DriverInfPath')
            $data = @{}
            foreach ($p in @(Get-PnpDeviceProperty -InstanceId $device.InstanceId -KeyName $propertyNames -ErrorAction Stop)) {
                $data[$p.KeyName] = [string]$p.Data
            }
            # No driver yet (Code 28), or MtkDisplay, which ranks below maliwddm.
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
            if ($service -ne 'maliwddm') {
                $state.Conflict = "$service $id"
                return $state
            }
            if ($state.Order -lt 0) {
                $state.Conflict = "maliwddm $($installed.Text)"
                return $state
            }
        }
    }
    return $state
}
# The trial of a graphics driver (wddm-mali-g52 docs/MT6789-RECORD.md, "The
# probation"): while Mt6789Probation is 3, maliwddm counts its starts and
# refuses the third, so a dark panel ends on the basic display driver.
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
# Writes the trial values given and deletes the others.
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
# A new driver starts a trial of its own, and what this replaced is returned.
# The same driver keeps its count: a failure is not turned into another try.
function Initialize-GpuTrial([bool]$NewDriver) {
    $old = Get-GpuTrial
    if ($NewDriver) {
        Set-GpuTrial @{ Mt6789Probation = 3 }
        if ((Get-GpuTrial)['Mt6789Probation'] -ne 3) { throw '그래픽 시험 보호값을 확인하지 못했습니다.' }
        return $old
    }
    if ($old['Mt6789Probation'] -and $old['Mt6789ProbationBoots'] + 1 -ge $old['Mt6789Probation']) {
        throw '이 그래픽 드라이버의 시험이 확인 없이 끝났습니다. 화면이 정상이었다면 Confirm-Graphics.cmd를 실행해 주세요.'
    }
}
# The INFs to stage. maliwddm and mtkvcu are one build and stay out together,
# with the reason in $script:hold, unless HANA678E is free for them; then the
# trial of a new driver is set before Windows takes the set.
function Select-Graphics($Packages, $Infs, [string]$Flat) {
    $gpu = @($Infs | Where-Object { $_.File.Name -eq 'maliwddm.inf' })
    if (-not $gpu.Count) { return $Infs }
    try {
        Note '현재 ACPI HANA678E 그래픽 바인딩 확인'
        # MtkSpm lends maliwddm the GPU's power.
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
    # Keep Mali out of the restart set until HANA678E is safe.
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
# Confirm-Graphics.cmd: whoever started it sees the picture of the driver in
# use, and that ends its trial. The driver cannot end it: a dark panel gets its
# frames too. One that the trial stopped gets a new trial, never a free start.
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
        Note '확인이 없어 시험이 그래픽 드라이버를 멈췄습니다. 시험을 새로 시작했습니다. 윈도우를 다시 시작하고, 화면이 정상이면 이 파일을 한 번 더 실행해 주세요.'
    } else {
        throw "그래픽 장치가 시작되지 않았습니다. 장치 코드 $($display.Problem)"
    }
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
        & "$System32\pnputil.exe" /add-driver $infPath /install |
            Out-File -LiteralPath $script:log -Append -Encoding utf8
        $code = $LASTEXITCODE
        if ($code -eq 3010) {
            Note "$($target.HardwareId) · 재시작 요청 · 재시작 후 장치 상태 확인"
            continue
        }
        if ($code -notin @(0, 259)) {
            Note "$($target.HardwareId) · PnPUtil 종료 코드 $code"
            $incomplete = $true
            continue
        }

        $after = @(Get-RadioDevices $target.HardwareId |
            Where-Object { $_.PNPDeviceID -eq $device.PNPDeviceID })
        if ($after.Count -eq 1 -and $after[0].ConfigManagerErrorCode -eq 0 -and
            $after[0].Service -eq $target.Service) {
            Note "$($target.HardwareId) · $($after[0].Service) 시작 확인"
        } else {
            Note "$($target.HardwareId) · 바인딩 미완료 · 장치 코드 $($after.ConfigManagerErrorCode)"
            $incomplete = $true
        }
    }
    if ($incomplete) { throw '무선 장치 상태가 아직 정상으로 확인되지 않았습니다.' }
}

function Load-SetApi {
    Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class T70DriverSet
{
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
try {
    if (@($VerifyOnly, $RepairRadios, $ConfirmGraphics | Where-Object { $_ }).Count -gt 1) { throw '실행 모드는 하나만 고를 수 있습니다.' }
    if (-not $VerifyOnly) {
        $principal = New-Object Security.Principal.WindowsPrincipal([Security.Principal.WindowsIdentity]::GetCurrent())
        if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
            throw '관리자 권한으로 실행해 주세요.'
        }
        $build = (Get-ItemProperty -LiteralPath 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion' -Name CurrentBuildNumber).CurrentBuildNumber
        if ([int]$build -lt 16299 -or -not [Environment]::Is64BitProcess) {
            throw '재시작 설치를 지원하는 64비트 윈도우에서 실행해 주세요.'
        }
        $logs = Join-Path $PSScriptRoot 'Logs'
        [void][IO.Directory]::CreateDirectory($logs)
        $stamp = Get-Date -Format yyyyMMdd-HHmmss-fff
        $script:log = Join-Path $logs "install-$stamp.log"
    }
    $packages = @(Check-Files)
    $infs = @($packages | Where-Object { $_.File.Extension -eq '.inf' })
    $setName = Read-SetName
    if ($ConfirmGraphics) {
        Confirm-Graphics $infs
        $result = 0
        exit $result
    }
    if ($RepairRadios) { Note 'T70 무선 장치 상태 확인 및 복구' }
    else { Note "T70 통합 설치 · 장치 $($infs.Count)개 · 재시작 때 적용" }
    if ($VerifyOnly) {
        foreach ($inf in $infs) { Note ('  {0,-18} {1}' -f $inf.File.BaseName, (Read-DriverVer $inf.File.FullName).Text) }
    } else {
        Check-Versions $infs $setName -Repair:$RepairRadios
        $trace = Get-ItemProperty -LiteralPath 'HKLM:\SYSTEM\CurrentControlSet\Control\WMI\GlobalLogger' -Name Start -ErrorAction SilentlyContinue
        if ($trace -and $trace.Start -eq 1) { Note '부팅 추적이 켜져 있습니다. Disable-T70Debug.cmd로 끌 수 있습니다.' }
    }
    # The API takes a single directory. Keep the validated INFs together
    # with their catalogs and source files. Never depend on recursion.
    $parent = if ($VerifyOnly) { [IO.Path]::GetTempPath() } else { Join-Path $env:SystemRoot 'Temp' }
    $name = 'T70Set-' + [Guid]::NewGuid().ToString('N')
    $flat = (New-Item -ItemType Directory -Path (Join-Path $parent $name)).FullName
    foreach ($item in $packages) {
        $copy = Join-Path $flat $item.File.Name
        [IO.File]::Copy($item.File.FullName, $copy, $false)
        if ((Get-FileHash -LiteralPath $copy -Algorithm SHA256).Hash -ne $item.Digest) {
            throw "복사 확인 실패 $($item.File.Name)"
        }
    }
    if (-not $RepairRadios) { Load-SetApi }
    if ($VerifyOnly) {
        Note '파일 대조 완료'
    } else {
        $sys = Join-Path $env:SystemRoot 'System32'
        $signers = @('Root,T70Pro-Setup-Test-CA.cer','TrustedPublisher,T70Pro-Setup-Test-Publisher.cer')
        if (@($infs | Where-Object { $_.File.Name -eq 'MtkSystTimer.inf' }).Count) {
            $signers += 'Root,T70HALROOT.cer','TrustedPublisher,T70HALEXT.cer'
        }
        foreach ($pair in $signers) {
            $store, $filename = $pair.Split(',')
            $cert = Join-Path $PSScriptRoot ("Certs/" + $filename)
            & "$sys\certutil.exe" -addstore -f $store $cert | Out-File -LiteralPath $script:log -Append -Encoding utf8
            if ($LASTEXITCODE -ne 0) { throw "인증서 등록 실패 $filename" }
        }
        if ($RepairRadios) {
            Repair-RadioBindings $infs $flat $sys
            $result = 0
            exit $result
        }
        $infs = @(Select-Graphics $packages $infs $flat)
        & "$sys\reg.exe" add 'HKLM\SYSTEM\CurrentControlSet\Control\TimeZoneInformation' /v RealTimeIsUniversal /t REG_DWORD /d 1 /f | Out-File -LiteralPath $script:log -Append -Encoding utf8
        if ($LASTEXITCODE -ne 0) { throw '시계 설정 실패' }
        Note "DiInstallDriverW INSTALL_AS_SET count=$($infs.Count)"
        [int]$reboot = 0
        $code = [T70DriverSet]::Stage($flat, [ref]$reboot)
        if ($code -ne 0) { throw ('통합 설치 예약 실패 0x{0:X8}' -f $code) }
        $accepted = $true
        Note "장치 $($infs.Count)개 설치 예약 완료. 기존 부팅판으로 윈도우를 다시 시작하세요. (NeedReboot=$reboot)"
        if ($null -ne $trial) { Note '그래픽 시험 시작 · 다시 시작한 뒤 화면이 정상이면 Confirm-Graphics.cmd를 실행해 주세요. 확인이 없으면 세 번째 시작부터 기본 화면을 씁니다.' }
    }
    $result = 0
} catch {
    Write-Host "오류 $($_.Exception.Message)"
    if ($script:log) { Write-Output "FAILED $($_.Exception.Message)" | Out-File -LiteralPath $script:log -Append -Encoding utf8 }
    # Windows did not take the new driver: the one in use goes on as it was.
    if ($null -ne $trial -and -not $accepted) { Set-GpuTrial $trial }
} finally {
    if ($flat) {
        try { Remove-Item -LiteralPath $flat -Recurse -Force }
        catch { Write-Warning "임시 폴더를 지우지 못했습니다. $flat" }
    }
    if (-not $VerifyOnly) {
        Note "결과 · 세트 $setName · $(if ($result -ne 0) { '실패' } elseif ($hold) { "성공 · 그래픽 제외 · $hold" } else { '성공' })"
    }
    if ($script:log) { Write-Host "기록 $script:log" }
    if ($accepted -and $result -ne 0) { Write-Warning '윈도우가 이미 설치를 예약했습니다. 다시 실행하지 마세요.' }
}
exit $result
