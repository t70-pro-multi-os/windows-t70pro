# SPDX-License-Identifier: BSD-2-Clause-Patent
# Run from Install.cmd in an elevated, native Windows PowerShell session.
[CmdletBinding()]
param([switch]$VerifyOnly, [switch]$RepairRadios)
$ErrorActionPreference = 'Stop'
$script:log = $null
$flat = $null
$result = 1
$accepted = $false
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
        if ($line -notmatch '^([0-9a-f]{64})  ((?:Drivers/[a-z0-9_-]+/[a-z0-9_.-]+\.(?:inf|sys|cat|dll|bin|man|json)|Drivers/MtkGnss/(?:libmnl\.so|MNL_Config\.xml)|Drivers/MtkUsbMtp(?:Function)?/T70UsbMtp\.exe|Certs/[a-z0-9_-]+\.cer|Remove-Old\.ps1|Remove\.txt))$') {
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
    foreach ($required in @('Remove-Old.ps1','Remove.txt','Certs/T70Pro-Setup-Test-CA.cer','Certs/T70Pro-Setup-Test-Publisher.cer')) {
        if (-not $seen.ContainsKey($required)) { throw "필수 파일이 빠졌습니다. $required" }
    }
    if ($names.ContainsKey('MtkSystTimer.inf')) {
        foreach ($required in @('Certs/T70HALROOT.cer','Certs/T70HALEXT.cer')) {
            if (-not $seen.ContainsKey($required)) { throw "필수 HAL 서명 인증서 누락 $required" }
        }
    }
    $infs = @($files | Where-Object { $_.File.Extension -eq '.inf' })
    if (-not $infs.Count -or -not $names.ContainsKey('MtkUsb.inf')) { throw '장치 설치 목록이 비어 있거나 허브가 빠졌습니다.' }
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
    if ($names.ContainsKey('maliwddm.inf')) {
        foreach ($conflict in @('MtkDisplay.inf','malikm.inf','MtkMali.inf','MtkMaliBoard.inf','MtkMaliSoc.inf')) {
            if ($names.ContainsKey($conflict)) { throw "화면 제어 프로그램이 중복됩니다. $conflict" }
        }
        foreach ($required in @('MtkSpm.inf','maliwddm.man','malivk.json','maliumd_arm64.dll')) {
            if (-not $names.ContainsKey($required)) { throw "그래픽 장치 필수 파일 누락 $required" }
        }
    }
    return $files
}
# Check only the T70 GPU function and its currently bound driver.
function Get-DisplayState([version]$RequestedVersion) {
    $state = [PSCustomObject]@{
        Bound = $false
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
            $propertyNames = @('DEVPKEY_Device_Service', 'DEVPKEY_Device_DriverVersion')
            $properties = @(Get-PnpDeviceProperty -InstanceId $device.InstanceId -KeyName $propertyNames -ErrorAction Stop)
            $serviceEntry = @($properties |
                Where-Object { $_.KeyName -eq 'DEVPKEY_Device_Service' } |
                Select-Object -First 1)
            $versionEntry = @($properties |
                Where-Object { $_.KeyName -eq 'DEVPKEY_Device_DriverVersion' } |
                Select-Object -First 1)
            if (-not $serviceEntry.Count -or -not $versionEntry.Count -or
                [string]::IsNullOrWhiteSpace([string]$serviceEntry[0].Data) -or
                [string]::IsNullOrWhiteSpace([string]$versionEntry[0].Data)) {
                throw "현재 HANA678E 바인딩을 확인하지 못했습니다. $id"
            }

            $service = [string]$serviceEntry[0].Data
            try { $version = [version]$versionEntry[0].Data }
            catch { throw "현재 HANA678E 버전을 읽지 못했습니다. $id" }
            $state.Bound = $true
            $state.Service = $service
            $state.Version = $version
            $state.InstanceId = $id
            if ($service -ne 'maliwddm') {
                $state.Conflict = "$service $id"
                return $state
            }
            if ($version -gt $RequestedVersion) {
                $state.Conflict = "maliwddm $version"
                return $state
            }
        }
    }
    return $state
}
function Initialize-GpuTrial($Key, [bool]$NewDriver) {
    # Do not reset a counter or turn a previous failure into another attempt.
    $dword = [Microsoft.Win32.RegistryValueKind]::DWord
    if ($null -ne $Key.GetValue('Mt6789GuardOverride')) { throw '기존 그래픽 보호 설정을 확인해 주세요.' }
    $limit = $Key.GetValue('Mt6789Probation')
    $starts = $Key.GetValue('Mt6789ProbationBoots')
    if ($null -eq $limit -and $null -eq $starts) {
        if (-not $NewDriver) { return }
        $Key.SetValue('Mt6789Probation', 3, $dword)
        $Key.Flush()
        $limit = $Key.GetValue('Mt6789Probation')
    }
    if ($null -eq $limit -or $Key.GetValueKind('Mt6789Probation') -ne $dword -or $limit -ne 3) {
        throw '그래픽 시험 보호값을 확인하지 못했습니다.'
    }
    if ($null -ne $starts -and ($Key.GetValueKind('Mt6789ProbationBoots') -ne $dword -or $starts -lt 0 -or $starts -ge 2)) {
        throw '이전 그래픽 시험의 시작 기록을 확인해 주세요.'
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
    if ($VerifyOnly -and $RepairRadios) { throw '검증 모드와 무선 복구 모드는 함께 사용할 수 없습니다.' }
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
    if ($RepairRadios) { Note 'T70 무선 장치 상태 확인 및 복구' }
    else { Note "T70 통합 설치 · 장치 $($infs.Count)개 · 재시작 때 적용" }
    foreach ($pkg in $infs) {
        $ver = Select-String -LiteralPath $pkg.File.FullName -Pattern '^\s*DriverVer\s*=' | Select-Object -First 1
        Note "$($pkg.File.BaseName) $($ver.Line)"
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
        $gpu = @($infs | Where-Object { $_.File.Name -eq 'maliwddm.inf' })
        $hold = $null
        if ($gpu.Count) {
            $ver = Select-String -LiteralPath $gpu[0].File.FullName -Pattern '^\s*DriverVer\s*=\s*[^,]+,\s*([0-9.]+)\s*$'
            $gpuVersion = [version]$ver.Matches[0].Groups[1].Value
            try {
                Note '현재 ACPI HANA678E 그래픽 바인딩 확인'
                $display = Get-DisplayState $gpuVersion
                $hold = $display.Conflict
                if (-not $hold) {
                    if ($display.Bound) {
                        Note "HANA678E service=$($display.Service) version=$($display.Version)"
                    } else {
                        Note 'HANA678E 현재 인스턴스 없음 · 새 그래픽 시험'
                    }
                    $key = [Microsoft.Win32.Registry]::LocalMachine.CreateSubKey('SYSTEM\CurrentControlSet\Services\maliwddm\Parameters')
                    try { Initialize-GpuTrial $key (-not $display.Bound) }
                    finally { $key.Close() }
                }
            } catch {
                $hold = $_.Exception.Message
            }
            if ($hold) {
                # Keep Mali out of the restart set until HANA678E is safe.
                Note "Mali 업데이트를 설치 예약에서 제외함 · 화면 전환 보류 사유 $hold"
                foreach ($f in $packages) {
                    if ($f.File.DirectoryName -eq $gpu[0].File.DirectoryName) {
                        [IO.File]::Delete((Join-Path $flat $f.File.Name))
                    }
                }
                $infs = @($infs | Where-Object { $_.File.Name -ne 'maliwddm.inf' })
            }
        }
        & "$sys\reg.exe" add 'HKLM\SYSTEM\CurrentControlSet\Control\TimeZoneInformation' /v RealTimeIsUniversal /t REG_DWORD /d 1 /f | Out-File -LiteralPath $script:log -Append -Encoding utf8
        if ($LASTEXITCODE -ne 0) { throw '시계 설정 실패' }
        Note "DiInstallDriverW INSTALL_AS_SET count=$($infs.Count)"
        [int]$reboot = 0
        $code = [T70DriverSet]::Stage($flat, [ref]$reboot)
        if ($code -ne 0) { throw ('통합 설치 예약 실패 0x{0:X8}' -f $code) }
        $accepted = $true
        Note "장치 $($infs.Count)개 설치 예약 완료. 기존 부팅판으로 윈도우를 다시 시작하세요. (NeedReboot=$reboot)"
    }
    $result = 0
} catch {
    Write-Host "오류 $($_.Exception.Message)"
    if ($script:log) { Write-Output "FAILED $($_.Exception.Message)" | Out-File -LiteralPath $script:log -Append -Encoding utf8 }
} finally {
    if ($flat) {
        try { Remove-Item -LiteralPath $flat -Recurse -Force }
        catch { Write-Warning "임시 폴더를 지우지 못했습니다. $flat" }
    }
    if ($script:log) { Write-Host "기록 $script:log" }
    if ($accepted -and $result -ne 0) { Write-Warning '윈도우가 이미 설치를 예약했습니다. 다시 실행하지 마세요.' }
}
exit $result
