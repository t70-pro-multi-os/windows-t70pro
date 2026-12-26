@echo off
rem SPDX-License-Identifier: BSD-2-Clause-Patent
setlocal EnableExtensions DisableDelayedExpansion
set "T70_ROOT=%~dp0"
set "T70_SELF=%~f0"
title T70 Pro Driver Install
set "PS=%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe"
if exist "%SystemRoot%\Sysnative\WindowsPowerShell\v1.0\powershell.exe" set "PS=%SystemRoot%\Sysnative\WindowsPowerShell\v1.0\powershell.exe"
set "T70_WAIT=1"
if /i "%~1"=="/quiet" set "T70_WAIT=0"
set "T70_CONFIRM_GPU=0"
if /i "%~1"=="/confirm-graphics" set "T70_CONFIRM_GPU=1"
if /i "%~2"=="/quiet" set "T70_WAIT=0"
set "T70_ELEV="
"%PS%" -NoProfile -NonInteractive -ExecutionPolicy Bypass -Command "$r=[IO.File]::ReadAllText($env:T70_SELF,[Text.Encoding]::UTF8);$i=$r.IndexOf('#'+'__PS__');.([scriptblock]::Create($r.Substring($i)))"
exit /b %errorlevel%
#__PS__
$ErrorActionPreference = 'Stop'
$self = $env:T70_SELF
$root = $env:T70_ROOT.TrimEnd('\', '/')
if ($root -match '^[A-Za-z]:$') { $root += '\' }
$wait = ($env:T70_WAIT -ne '0')
$confirmGpu = ($env:T70_CONFIRM_GPU -eq '1')

$id = [Security.Principal.WindowsIdentity]::GetCurrent()
$isAdmin = ([Security.Principal.WindowsPrincipal]::new($id)).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
$id.Dispose()

if (-not $isAdmin) {
    if ($env:T70_ELEV -eq '1') { Write-Host 'Administrator privilege required.' -ForegroundColor Red; exit 1 }
    $ps = Join-Path $env:SystemRoot 'Sysnative\WindowsPowerShell\v1.0\powershell.exe'
    if (-not (Test-Path -LiteralPath $ps -PathType Leaf)) { $ps = Join-Path $env:SystemRoot 'System32\WindowsPowerShell\v1.0\powershell.exe' }
    $bSelf = [Convert]::ToBase64String([Text.Encoding]::UTF8.GetBytes($self))
    $bRoot = [Convert]::ToBase64String([Text.Encoding]::UTF8.GetBytes($root))
    $boot = @(
        '$d={[Text.Encoding]::UTF8.GetString([Convert]::FromBase64String($args[0]))}'
        "`$env:T70_SELF=& `$d '$bSelf'"
        "`$env:T70_ROOT=& `$d '$bRoot'"
        "`$env:T70_WAIT='$(if ($wait) { '1' } else { '0' })'"
        "`$env:T70_ELEV='1'"
        "`$env:T70_CONFIRM_GPU='$(if ($confirmGpu) { '1' } else { '0' })'"
        '$r=[IO.File]::ReadAllText($env:T70_SELF,[Text.Encoding]::UTF8)'
        '$i=$r.IndexOf(''#''+''__PS__'')'
        '.([scriptblock]::Create($r.Substring($i)))'
    ) -join "`n"
    $enc = [Convert]::ToBase64String([Text.Encoding]::Unicode.GetBytes($boot))
    try {
        $p = Start-Process -FilePath $ps -Verb RunAs -ArgumentList "-NoProfile -NonInteractive -ExecutionPolicy Bypass -EncodedCommand $enc" -WorkingDirectory $root -Wait -PassThru -ErrorAction Stop
        exit $p.ExitCode
    } catch {
        $e = $_.Exception
        while ($e.InnerException) { $e = $e.InnerException }
        if ($e -is [ComponentModel.Win32Exception] -and $e.NativeErrorCode -eq 1223) { exit 1223 }
        Write-Host $e.Message -ForegroundColor Red
        if ($wait) { & (Join-Path $env:SystemRoot 'System32\cmd.exe') /d /c pause }
        exit 1
    }
}

# The installer also runs outside a driver kit. Keep the panel fallback
# active until the person looking at the new desktop explicitly confirms it.
function Get-T70GpuVersion([string]$Inf) {
    $text = [IO.File]::ReadAllText($Inf)
    if ($text -notmatch '(?im)^\s*DriverVer\s*=\s*\d+/\d+/\d+,\s*(\d+\.\d+\.\d+\.\d+)\s*(?:;.*)?$') {
        throw "그래픽 패키지 버전을 읽지 못했습니다. $Inf"
    }
    return [version]$Matches[1]
}

function Get-T70GpuState {
    $instance = 'ACPI\HANA678E\0'
    $device = Get-PnpDevice -PresentOnly -InstanceId $instance -ErrorAction Stop
    $properties = @{}
    foreach ($p in Get-PnpDeviceProperty -InstanceId $instance -KeyName 'DEVPKEY_Device_Service','DEVPKEY_Device_DriverVersion' -ErrorAction Stop) {
        $properties[$p.KeyName] = $p.Data
    }
    $service = [string]$properties['DEVPKEY_Device_Service']
    $version = $properties['DEVPKEY_Device_DriverVersion']
    if ($service -eq 'maliwddm' -and -not $version) { throw '현재 그래픽 버전을 확인하지 못했습니다.' }
    return @{Service=$service; Version=$version; Problem=$device.ConfigManagerErrorCode}
}

function Open-T70GpuKey {
    return [Microsoft.Win32.Registry]::LocalMachine.CreateSubKey('SYSTEM\CurrentControlSet\Services\maliwddm\Parameters')
}

function Get-T70GpuUpgrade($Drivers, [bool]$Confirm) {
    $display = @($Drivers | Where-Object Name -eq 'maliwddm.inf')
    $video = @($Drivers | Where-Object Name -eq 'mtkvcu.inf')
    if (-not $display.Count -and -not $video.Count -and -not $Confirm) { return $false }
    if ($display.Count -ne 1 -or $video.Count -ne 1) { throw '그래픽과 비디오 드라이버 한 쌍이 필요합니다.' }
    $target = Get-T70GpuVersion $display[0].FullName
    if ($target -ne (Get-T70GpuVersion $video[0].FullName)) { throw '그래픽과 비디오 버전이 다릅니다.' }
    $current = Get-T70GpuState
    $bound = $current.Service -eq 'maliwddm'
    if ($Confirm) {
        if (-not $bound -or $target -ne [version]$current.Version -or
            $null -eq $current.Problem -or [int]$current.Problem -ne 0) {
            throw '이 세트의 그래픽 드라이버가 정상으로 시작되지 않았습니다.'
        }
        $key = Open-T70GpuKey
        try {
            if ($key.GetValue('Mt6789ProbationBuild') -ne $target.Build -or
                $key.GetValue('Mt6789ProbationBoots') -lt 1 -or
                $key.GetValue('Mt6789ProbationBoots') -ge $key.GetValue('Mt6789Probation')) {
                throw '이 그래픽 버전의 정상 시작 기록이 없습니다.'
            }
            foreach ($name in @('Mt6789Probation','Mt6789ProbationBoots','Mt6789ProbationBuild')) {
                $key.DeleteValue($name, $false)
            }
            $key.Flush()
        } finally { $key.Close() }
        Write-Host "그래픽 드라이버 $target 화면 확인 완료."
        return $false
    }
    if ($current.Service -and $current.Service -notin @('maliwddm','MtkDisplay','BasicDisplay')) {
        throw "다른 그래픽 드라이버가 연결돼 있습니다. $($current.Service)"
    }
    if ($bound -and [version]$current.Version -gt $target) { throw '설치된 그래픽 드라이버가 더 최신입니다.' }
    return (-not $bound -or [version]$current.Version -lt $target)
}

function Invoke-T70Stage([string]$Folder, [bool]$Upgrade) {
    $key = $null
    $changed = $false
    try {
        if ($Upgrade) {
            $key = Open-T70GpuKey
            $old = $key.GetValue('Mt6789Probation')
            # The miniport starts a different build at one. Never erase the
            # previous build or boot count here, even on a repeated install.
            if ($old -ne 3) {
                $changed = $true
                $key.SetValue('Mt6789Probation', 3, [Microsoft.Win32.RegistryValueKind]::DWord)
                $key.Flush()
                if ($key.GetValue('Mt6789Probation') -ne 3) { throw '화면 복구 설정 확인 실패' }
            }
        }
        [int]$reboot = 0
        $code = [T70InstallApi]::Stage($Folder, [ref]$reboot)
        if ($code -ne 0) { throw ('설치 예약 실패 0x{0:X8}' -f $code) }
        return $reboot
    } catch {
        if ($changed) {
            if ($null -eq $old) { $key.DeleteValue('Mt6789Probation', $false) }
            else { $key.SetValue('Mt6789Probation', $old, [Microsoft.Win32.RegistryValueKind]::DWord) }
            $key.Flush()
        }
        throw
    } finally { if ($key) { $key.Close() } }
}

$flat = $null
$rc = 1
try {
    $sys = Join-Path $env:SystemRoot 'System32'
    $certsDir = Join-Path $root 'Certs'
    $driversDir = Join-Path $root 'Drivers'
    if (-not (Test-Path -LiteralPath $driversDir -PathType Container)) { throw "Drivers 폴더가 없습니다: $driversDir" }

    if (-not ('T70InstallApi' -as [type])) {
        Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class T70InstallApi {
    [DllImport("advapi32.dll", ExactSpelling=true)]
    [DefaultDllImportSearchPaths(DllImportSearchPath.System32)]
    static extern int RegFlushKey(Microsoft.Win32.SafeHandles.SafeRegistryHandle k);
    public static int Flush(Microsoft.Win32.RegistryKey k) { return RegFlushKey(k.Handle); }
    [DllImport("newdev.dll", CharSet=CharSet.Unicode, ExactSpelling=true, SetLastError=true)]
    [DefaultDllImportSearchPaths(DllImportSearchPath.System32)]
    static extern bool DiInstallDriverW(IntPtr p, string path, uint flags, out int reboot);
    public static int Stage(string path, out int reboot) {
        if (DiInstallDriverW(IntPtr.Zero, path, 0x40, out reboot)) return 0;
        int e = Marshal.GetLastWin32Error();
        return e == 0 ? -1 : e;
    }
    [DllImport("powrprof.dll", ExactSpelling=true)]
    [DefaultDllImportSearchPaths(DllImportSearchPath.System32)]
    static extern uint PowerGetActiveScheme(IntPtr root, out IntPtr scheme);
    [DllImport("powrprof.dll", ExactSpelling=true)]
    [DefaultDllImportSearchPaths(DllImportSearchPath.System32)]
    static extern uint PowerSetActiveScheme(IntPtr root, ref Guid scheme);
    [DllImport("kernel32.dll", ExactSpelling=true)]
    [DefaultDllImportSearchPaths(DllImportSearchPath.System32)]
    static extern IntPtr LocalFree(IntPtr ptr);
    [DllImport("powrprof.dll", ExactSpelling=true)]
    [DefaultDllImportSearchPaths(DllImportSearchPath.System32)]
    static extern uint PowerReadACValueIndex(IntPtr root, ref Guid plan, ref Guid group, ref Guid id, out uint val);
    [DllImport("powrprof.dll", ExactSpelling=true)]
    [DefaultDllImportSearchPaths(DllImportSearchPath.System32)]
    static extern uint PowerReadDCValueIndex(IntPtr root, ref Guid plan, ref Guid group, ref Guid id, out uint val);
    [DllImport("powrprof.dll", ExactSpelling=true)]
    [DefaultDllImportSearchPaths(DllImportSearchPath.System32)]
    static extern uint PowerWriteACValueIndex(IntPtr root, ref Guid plan, ref Guid group, ref Guid id, uint val);
    [DllImport("powrprof.dll", ExactSpelling=true)]
    [DefaultDllImportSearchPaths(DllImportSearchPath.System32)]
    static extern uint PowerWriteDCValueIndex(IntPtr root, ref Guid plan, ref Guid group, ref Guid id, uint val);
    static Guid cpuGroup = new Guid("54533251-82be-4824-96c1-47b60b740d00");
    public static Guid ActivePlan() {
        IntPtr p;
        uint rc = PowerGetActiveScheme(IntPtr.Zero, out p);
        if (rc != 0) throw new InvalidOperationException("PowerGetActiveScheme " + rc);
        try { return (Guid)Marshal.PtrToStructure(p, typeof(Guid)); }
        finally { LocalFree(p); }
    }
    public static int ReadCpu(Guid plan, Guid setting, bool ac) {
        uint v;
        uint rc = ac ? PowerReadACValueIndex(IntPtr.Zero, ref plan, ref cpuGroup, ref setting, out v)
                     : PowerReadDCValueIndex(IntPtr.Zero, ref plan, ref cpuGroup, ref setting, out v);
        return rc == 0 ? checked((int)v) : -1;
    }
    public static bool WriteCpu(Guid plan, Guid setting, bool ac, uint val) {
        uint rc = ac ? PowerWriteACValueIndex(IntPtr.Zero, ref plan, ref cpuGroup, ref setting, val)
                     : PowerWriteDCValueIndex(IntPtr.Zero, ref plan, ref cpuGroup, ref setting, val);
        return rc == 0;
    }
    public static void ApplyPlan(Guid plan) {
        if (ActivePlan() == plan) PowerSetActiveScheme(IntPtr.Zero, ref plan);
    }
}
'@
    }

    $drivers = @(Get-ChildItem -LiteralPath $driversDir -Recurse -File -Filter '*.inf' |
        Where-Object { -not $_.Name.StartsWith('._') })
    $gpuUpgrade = Get-T70GpuUpgrade $drivers $confirmGpu
    if ($confirmGpu) { exit 0 }
    $packages = @($drivers | ForEach-Object { $_.Name })
    $sdProtection = $packages.Count -eq 2 -and $packages -contains 'MtkUfs.inf' -and $packages -contains 'EmuTpmNv.inf'
    if (-not $sdProtection) {
        try {
            $plan = [T70InstallApi]::ActivePlan()
            $gMax0 = [guid]'ea062031-0e34-4ff1-9b6d-eb1059334028'
            $gMin0 = [guid]'0cc5b647-c1df-4637-891a-dec35c318583'
            $gMax1 = [guid]'ea062031-0e34-4ff1-9b6d-eb1059334029'
            $gMin1 = [guid]'0cc5b647-c1df-4637-891a-dec35c318584'
            $gSched = [guid]'93b8b6dc-0698-4d1c-9ee4-0644e900c85d'
            $gShort = [guid]'bae08b81-2d5e-4688-ad6a-13243356654b'
            $gInc0 = [guid]'06cadf0e-64ed-448a-8927-ce7bf90eb35d'
            $gDec0 = [guid]'12a0ab44-fe28-4fa9-b3bd-4b64f44960a6'
            $gInc1 = [guid]'06cadf0e-64ed-448a-8927-ce7bf90eb35e'
            $gDec1 = [guid]'12a0ab44-fe28-4fa9-b3bd-4b64f44960a7'
            $gEpp0 = [guid]'36687f9e-e3a5-4dbf-b1dc-15eb381c6863'
            $gEpp1 = [guid]'36687f9e-e3a5-4dbf-b1dc-15eb381c6864'
            $cpuChanged = $false
            foreach ($ac in @($true, $false)) {
                $hi0 = [T70InstallApi]::ReadCpu($plan, $gMax0, $ac)
                $lo0 = [T70InstallApi]::ReadCpu($plan, $gMin0, $ac)
                if ($hi0 -ge 0 -and $lo0 -ge 0 -and $lo0 -lt $hi0) {
                    if ([T70InstallApi]::WriteCpu($plan, $gMin0, $ac, [uint32]$hi0)) { $cpuChanged = $true }
                }
                $hi1 = [T70InstallApi]::ReadCpu($plan, $gMax1, $ac)
                $lo1 = [T70InstallApi]::ReadCpu($plan, $gMin1, $ac)
                if ($hi1 -ge 0 -and $lo1 -ge 0 -and $lo1 -lt $hi1) {
                    if ([T70InstallApi]::WriteCpu($plan, $gMin1, $ac, [uint32]$hi1)) { $cpuChanged = $true }
                }
                foreach ($g in @($gSched, $gShort)) {
                    $cur = [T70InstallApi]::ReadCpu($plan, $g, $ac)
                    if ($cur -ge 0 -and $cur -ne 2) {
                        if ([T70InstallApi]::WriteCpu($plan, $g, $ac, 2)) { $cpuChanged = $true }
                    }
                }
                $inc0 = [T70InstallApi]::ReadCpu($plan, $gInc0, $ac)
                $dec0 = [T70InstallApi]::ReadCpu($plan, $gDec0, $ac)
                if ($inc0 -gt 40 -and $dec0 -ge 0 -and $dec0 -lt 40) {
                    if ([T70InstallApi]::WriteCpu($plan, $gInc0, $ac, 40)) { $cpuChanged = $true }
                }
                $inc1 = [T70InstallApi]::ReadCpu($plan, $gInc1, $ac)
                $dec1 = [T70InstallApi]::ReadCpu($plan, $gDec1, $ac)
                if ($inc1 -gt 40 -and $dec1 -ge 0 -and $dec1 -lt 40) {
                    if ([T70InstallApi]::WriteCpu($plan, $gInc1, $ac, 40)) { $cpuChanged = $true }
                }
                foreach ($g in @($gEpp0, $gEpp1)) {
                    $epp = [T70InstallApi]::ReadCpu($plan, $g, $ac)
                    if ($epp -gt 33) {
                        if ([T70InstallApi]::WriteCpu($plan, $g, $ac, 33)) { $cpuChanged = $true }
                    }
                }
            }
            if ($cpuChanged) {
                [T70InstallApi]::ApplyPlan($plan)
                Write-Host 'CPU 파킹 해제 및 스케줄링 정책 적용 완료.'
            }
        } catch {
            Write-Warning "CPU 정책 적용 생략: $($_.Exception.Message)"
        }
    }

    foreach ($pair in @('Root,T70Pro-Setup-Test-CA.cer','TrustedPublisher,T70Pro-Setup-Test-Publisher.cer','Root,T70HALROOT.cer','TrustedPublisher,T70HALEXT.cer')) {
        $store, $fn = $pair.Split(',')
        $cert = Join-Path $certsDir $fn
        if (Test-Path -LiteralPath $cert -PathType Leaf) {
            & "$sys\certutil.exe" -addstore -f $store $cert | Out-Null
            if ($LASTEXITCODE -ne 0) { throw "인증서 등록 실패: $fn" }
        }
    }

    $flat = (New-Item -ItemType Directory -Path (Join-Path (Join-Path $env:SystemRoot 'Temp') ('T70Set-' + [Guid]::NewGuid().ToString('N')))).FullName
    $infs = 0
    foreach ($f in Get-ChildItem -LiteralPath $driversDir -Recurse -File) {
        if ($f.Name.StartsWith('._')) { continue }
        $dst = Join-Path $flat $f.Name
        if (-not (Test-Path -LiteralPath $dst)) { Copy-Item -LiteralPath $f.FullName -Destination $dst -Force }
        if ($f.Extension -ieq '.inf') { $infs++ }
    }
    if ($infs -eq 0) { throw '설치할 INF 파일이 없습니다.' }

    if (-not $sdProtection) {
        & "$sys\reg.exe" add 'HKLM\SYSTEM\CurrentControlSet\Control\TimeZoneInformation' /v RealTimeIsUniversal /t REG_DWORD /d 1 /f | Out-Null
    }

    Write-Host "드라이버 ${infs}개 설치 예약 중..."
    $reboot = Invoke-T70Stage $flat $gpuUpgrade
    if ($gpuUpgrade) {
        Write-Host '다시 시작한 뒤 화면이 정상이면 이 폴더에서 Install.cmd /confirm-graphics 를 실행해 주세요. 세 번째 시작부터는 기본 화면으로 복구됩니다.'
    }

    foreach ($hive in @('DRIVERS','SYSTEM','SOFTWARE')) {
        $k = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey($hive)
        if ($k) { try { [void][T70InstallApi]::Flush($k) } finally { $k.Close() } }
    }

    Write-Host "완료 (${infs}개 패키지, NeedReboot=$reboot). 종료가 아니라 [다시 시작]을 해야 적용됩니다." -ForegroundColor Green
    $rc = 0
} catch {
    Write-Host "오류: $($_.Exception.Message)" -ForegroundColor Red
} finally {
    if ($flat -and (Test-Path -LiteralPath $flat)) {
        Remove-Item -LiteralPath $flat -Recurse -Force -ErrorAction SilentlyContinue
    }
    if ($wait) { & (Join-Path $env:SystemRoot 'System32\cmd.exe') /d /c pause }
}
exit $rc
