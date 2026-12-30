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
set "T70_SD_SLEEP=0"
if /i "%~1"=="/sd-sleep" set "T70_SD_SLEEP=1"
if not "%~2"=="" exit /b 2
if not "%~1"=="" if /i not "%~1"=="/quiet" if /i not "%~1"=="/sd-sleep" exit /b 2
set "T70_ELEV="
"%PS%" -NoProfile -NonInteractive -ExecutionPolicy Bypass -Command "$r=[IO.File]::ReadAllText($env:T70_SELF,[Text.Encoding]::UTF8);$i=$r.IndexOf('#'+'__PS__');.([scriptblock]::Create($r.Substring($i)))"
exit /b %errorlevel%
#__PS__
$ErrorActionPreference = 'Stop'
$self = $env:T70_SELF
$root = $env:T70_ROOT.TrimEnd('\', '/')
if ($root -match '^[A-Za-z]:$') { $root += '\' }
$wait = ($env:T70_WAIT -ne '0')
$sdSleepOnly = ($env:T70_SD_SLEEP -eq '1')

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
        "`$env:T70_SD_SLEEP='$(if ($sdSleepOnly) { '1' } else { '0' })'"
        "`$env:T70_ELEV='1'"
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

# Refuse an incomplete display/video pair or a downgrade before staging.
function Get-T70GpuVersion([string]$Inf) {
    $text = [IO.File]::ReadAllText($Inf)
    if ($text -notmatch '(?im)^\s*DriverVer\s*=\s*\d+/\d+/\d+,\s*(\d+\.\d+\.\d+\.\d+)\s*(?:;.*)?$') {
        throw "그래픽 패키지 버전을 읽지 못했습니다. $Inf"
    }
    return [version]$Matches[1]
}

# Windows shows the GPU once the driver of its power runs: GPU0 depends on SPM0
# (_DEP), which MtkSpm serves. Nothing comes back where it is not shown yet.
function Get-T70GpuState([string[]]$PresentIds, [string]$Instance, [string]$ExpectedService) {
    if ($Instance -notin $PresentIds) { return }
    $properties = @{}
    foreach ($p in Get-PnpDeviceProperty -InstanceId $instance -KeyName 'DEVPKEY_Device_Service','DEVPKEY_Device_DriverVersion' -ErrorAction Stop) {
        $properties[$p.KeyName] = $p.Data
    }
    $service = [string]$properties['DEVPKEY_Device_Service']
    $version = $properties['DEVPKEY_Device_DriverVersion']
    if ($service -eq $ExpectedService -and -not $version) { throw "현재 $ExpectedService 버전을 확인하지 못했습니다." }
    return @{Service=$service; Version=$version}
}

function Test-T70GpuPackage($Drivers) {
    $display = @($Drivers | Where-Object Name -eq 'maliwddm.inf')
    $video = @($Drivers | Where-Object Name -eq 'mtkvcu.inf')
    if (-not $display.Count -and -not $video.Count) { return $false }
    if ($display.Count -ne 1 -or $video.Count -ne 1) { throw '그래픽과 비디오 드라이버 한 쌍이 필요합니다.' }
    $target = Get-T70GpuVersion $display[0].FullName
    $targetVideo = Get-T70GpuVersion $video[0].FullName
    # VCU 117 was tested with display 114 on the T70 Pro (MT6789-VIDEO.md).
    $validatedPair = $target -eq [version]'1.0.114.0' -and $targetVideo -eq [version]'1.0.117.0'
    if ($target -ne $targetVideo -and -not $validatedPair) { throw '검증되지 않은 그래픽과 비디오 드라이버 조합입니다.' }
    $presentIds = @(Get-PnpDevice -PresentOnly -ErrorAction Stop | Select-Object -ExpandProperty InstanceId)
    $currentVideo = Get-T70GpuState $presentIds 'ACPI\HANA67C8\0' 'mtkvcu'
    if ($currentVideo -and $currentVideo.Service -eq 'mtkvcu' -and [version]$currentVideo.Version -gt $targetVideo) {
        throw '설치된 영상 디코더 드라이버가 더 최신입니다.'
    }
    $current = Get-T70GpuState $presentIds 'ACPI\HANA678E\0' 'maliwddm'
    if (-not $current) {
        if (@($Drivers | Where-Object Name -eq 'MtkSpm.inf').Count) { return $true }
        throw '그래픽 장치가 아직 보이지 않습니다. 그래픽 전원 드라이버(MtkSpm)가 든 전체 세트를 먼저 설치하십시오.'
    }
    $bound = $current.Service -eq 'maliwddm'
    if ($current.Service -and $current.Service -notin @('maliwddm','MtkDisplay','BasicDisplay')) {
        throw "다른 그래픽 드라이버가 연결돼 있습니다. $($current.Service)"
    }
    if ($bound -and [version]$current.Version -gt $target) { throw '설치된 그래픽 드라이버가 더 최신입니다.' }
    return $true
}

# Only an update that includes the CPU driver applies platform defaults.
function Test-T70PlatformDefaults([string[]]$Names) {
    return $Names -contains 'MtkCpu.inf'
}

# The CPU needs no power setting of ours. Older sets kept every core unparked
# and moved the clock and placement settings. With an A76 core always
# unparked, Windows held the A55 cluster at its top clock without a pause
# (HeteroClass0FloorPerf, 100% by default). Where a value of those sets is
# still in the active plan, the Windows default comes back.
function Reset-T70CpuPolicy {
    $plan = [T70InstallApi]::ActivePlan()
    $changed = $false
    foreach ($old in @(
        @('0cc5b647-c1df-4637-891a-dec35c318583', 100),    # CPMINCORES
        @('0cc5b647-c1df-4637-891a-dec35c318584', 100),    # CPMINCORES1
        @('893dee8e-2bef-41e0-89c6-b55d0929964c', 50),     # PROCTHROTTLEMIN
        @('893dee8e-2bef-41e0-89c6-b55d0929964d', 50),     # PROCTHROTTLEMIN1
        @('06cadf0e-64ed-448a-8927-ce7bf90eb35d', 40, 60), # PERFINCTHRESHOLD
        @('06cadf0e-64ed-448a-8927-ce7bf90eb35e', 40, 60), # PERFINCTHRESHOLD1
        @('36687f9e-e3a5-4dbf-b1dc-15eb381c6863', 33),     # PERFEPP
        @('36687f9e-e3a5-4dbf-b1dc-15eb381c6864', 33),     # PERFEPP1
        @('93b8b6dc-0698-4d1c-9ee4-0644e900c85d', 2),      # SCHEDPOLICY
        @('bae08b81-2d5e-4688-ad6a-13243356654b', 2))) {   # SHORTSCHEDPOLICY
        $setting = [guid]$old[0]
        foreach ($ac in @($true, $false)) {
            $now = [T70InstallApi]::ReadCpu($plan, $setting, $ac)
            $default = [T70InstallApi]::DefaultCpu($plan, $setting, $ac)
            if ($now -in $old[1..2] -and $default -ge 0 -and $default -ne $now -and
                [T70InstallApi]::WriteCpu($plan, $setting, $ac, [uint32]$default)) { $changed = $true }
        }
    }
    if ($changed) { [T70InstallApi]::ApplyPlan($plan) }
    return $changed
}

# The running Windows partition must be behind the T70's on-board SD host.
# A card used for data, an SD card on another host and the EFI volume alone
# do not qualify.
function Test-T70SdBoot {
    if ($env:SystemDrive -notmatch '^[A-Z]:$') { return $false }
    $partition = Get-Partition -DriveLetter $env:SystemDrive[0] -ErrorAction Stop
    if (-not $partition.IsBoot) { return $false }
    $disk = Get-Disk -Number $partition.DiskNumber -ErrorAction Stop
    if ($disk.BusType -ne 'SD') { return $false }
    $instance = (Get-CimInstance Win32_DiskDrive -Filter "Index=$($disk.Number)" -ErrorAction Stop).PNPDeviceID
    for ($i = 0; $i -lt 8 -and $instance; $i++) {
        if ($instance -like 'ACPI\HANA6792\*') { return $true }
        $instance = (Get-PnpDeviceProperty -InstanceId $instance -KeyName DEVPKEY_Device_Parent -ErrorAction SilentlyContinue).Data
    }
    return $false
}

function Set-T70SdSleep([string]$System32) {
    if (-not (Test-T70SdBoot)) { return $false }
    $caps = [T70InstallApi]::PowerCapabilities()
    if (-not ($caps -band 1)) { return $false }
    if ($caps -band 2) {
        # The Windows SD port can write the image but has failed to resume it.
        & (Join-Path $System32 'powercfg.exe') /hibernate off | Out-Null
        if ($LASTEXITCODE -ne 0) { throw "최대 절전 설정을 바꾸지 못했습니다. powercfg 종료 코드 $LASTEXITCODE" }
        if ([T70InstallApi]::PowerCapabilities() -ne 1) {
            throw '최대 절전 해제와 Modern Standby 지원을 확인하지 못했습니다.'
        }
    }
    Write-Host '내장 SD의 Windows에서 Modern Standby를 사용합니다. 최대 절전과 빠른 시작은 꺼져 있습니다.'
    return $true
}

function Read-T70Inf([string]$Inf) {
    $text = [IO.File]::ReadAllText($Inf)
    if ($text -notmatch '(?im)^\s*DriverVer\s*=\s*(\d+/\d+/\d+)\s*,\s*(\d+\.\d+\.\d+\.\d+)\s*(?:;.*)?$') {
        throw "드라이버 버전을 읽지 못했습니다. $Inf"
    }
    $date = [datetime]::ParseExact($Matches[1], 'M/d/yyyy', [Globalization.CultureInfo]::InvariantCulture)
    $version = [version]$Matches[2]
    $extension = if ($text -match '(?im)^\s*ExtensionId\s*=\s*(\{[0-9a-f-]+\})') { $Matches[1] } else { '' }
    $ids = @([regex]::Matches($text, '(?m)^[^;=\[\r\n]+=[^;,\r\n]+,([^;\r\n]+)') |
        ForEach-Object { $_.Groups[1].Value.Split(',') } | ForEach-Object { $_.Trim() } | Where-Object { $_ -match '\\' })
    return @{Date=$date; Version=$version; Extension=$extension; Ids=$ids}
}

# Windows installs a set from the packages that are new to its driver store and
# passes over one that is there already. A run that was cut off after the
# import, or a driver rolled back since, leaves such a package behind, and the
# device keeps the older driver however often the set is installed. A package
# that the store holds while its device runs an older driver leaves the store,
# so it comes in again with the set. Windows refuses that for one in use.
function Remove-T70PassedOver($Drivers) {
    $held = @{}
    $stored = @{}
    foreach ($p in Get-WindowsDriver -Online -ErrorAction Stop) {
        $stored[[string]$p.Driver] = [string]$p.OriginalFileName
        if (@($Drivers | ForEach-Object { $_.Name }) -contains [IO.Path]::GetFileName($p.OriginalFileName)) {
            $held[(Get-FileHash -LiteralPath $p.OriginalFileName -Algorithm SHA256).Hash] = [string]$p.Driver
        }
    }
    $devices = $null
    foreach ($inf in $Drivers) {
        $name = $held[(Get-FileHash -LiteralPath $inf.FullName -Algorithm SHA256).Hash]
        if (-not $name) { continue }
        $new = Read-T70Inf $inf.FullName
        if ($null -eq $devices) { $devices = @(Get-PnpDevice -PresentOnly -ErrorAction Stop) }
        $behind = $false
        foreach ($d in $devices) {
            $match = @(@($d.HardwareID) + @($d.CompatibleID) | Where-Object { $_ -and $new.Ids -contains $_ })
            if (-not $match.Count) { continue }
            $now = @{}
            foreach ($p in Get-PnpDeviceProperty -InstanceId $d.InstanceId -KeyName 'DEVPKEY_Device_DriverInfPath','DEVPKEY_Device_ExtendedConfigurationIds' -ErrorAction Stop) {
                $now[$p.KeyName] = $p.Data
            }
            $used = if ($new.Extension) {
                @($now['DEVPKEY_Device_ExtendedConfigurationIds'] | Where-Object { $_ } | ForEach-Object { ([string]$_).Split(':')[0] })
            } else { @([string]$now['DEVPKEY_Device_DriverInfPath']) }
            $served = $false
            foreach ($u in $used) {
                if (-not $stored[$u]) { continue }
                $old = Read-T70Inf $stored[$u]
                if ($old.Extension -eq $new.Extension -and ($old.Date -gt $new.Date -or
                    ($old.Date -eq $new.Date -and $old.Version -ge $new.Version))) { $served = $true }
            }
            if (-not $served) { $behind = $true }
        }
        if (-not $behind) { continue }
        & (Join-Path $env:SystemRoot 'System32\pnputil.exe') /delete-driver $name | Out-Null
        if ($LASTEXITCODE -eq 0) { $inf.Name } else { Write-Warning "이미 들어 있는 드라이버를 다시 넣지 못했습니다. $($inf.Name)" }
    }
}

function Open-T70GpuKey {
    return [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey('SYSTEM\CurrentControlSet\Services\maliwddm\Parameters', $true)
}

function Invoke-T70Stage([string]$Folder, [bool]$HasGraphics) {
    [int]$reboot = 0
    $code = [T70InstallApi]::Stage($Folder, [ref]$reboot)
    if ($code -ne 0) { throw ('설치 예약 실패 0x{0:X8}' -f $code) }

    # Old sets capped the number of starts even for a healthy display.
    # Retire that limit only after Windows accepts the graphics pair.
    if ($HasGraphics) {
        $key = Open-T70GpuKey
        if ($key) {
            try {
                foreach ($name in @('Mt6789Probation','Mt6789ProbationBoots','Mt6789ProbationBuild')) {
                    $key.DeleteValue($name, $false)
                }
                $key.Flush()
            } finally { $key.Close() }
        }
    }
    return $reboot
}

$flat = $null
$rc = 1
try {
    $sys = Join-Path $env:SystemRoot 'System32'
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
    [DllImport("powrprof.dll", ExactSpelling=true)]
    [DefaultDllImportSearchPaths(DllImportSearchPath.System32)]
    static extern uint PowerReadACDefaultIndex(IntPtr root, ref Guid personality, ref Guid group, ref Guid id, out uint val);
    [DllImport("powrprof.dll", ExactSpelling=true)]
    [DefaultDllImportSearchPaths(DllImportSearchPath.System32)]
    static extern uint PowerReadDCDefaultIndex(IntPtr root, ref Guid personality, ref Guid group, ref Guid id, out uint val);
    [DllImport("powrprof.dll", ExactSpelling=true, SetLastError=true)]
    [DefaultDllImportSearchPaths(DllImportSearchPath.System32)]
    [return: MarshalAs(UnmanagedType.U1)]
    static extern bool GetPwrCapabilities([Out] byte[] capabilities);
    public static int PowerCapabilities() {
        // SYSTEM_POWER_CAPABILITIES has byte fields AoAc and HiberFilePresent.
        byte[] caps = new byte[128];
        if (!GetPwrCapabilities(caps)) throw new InvalidOperationException("GetPwrCapabilities " + Marshal.GetLastWin32Error());
        return (caps[20] != 0 ? 1 : 0) | (caps[8] != 0 ? 2 : 0);
    }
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
    // The plans of Windows are their own personality; any other plan counts as Balanced.
    public static int DefaultCpu(Guid plan, Guid setting, bool ac) {
        Guid personality = plan;
        if (plan != new Guid("a1841308-3541-4fab-bc81-f71556f20b4a") && plan != new Guid("8c5e7fda-e8bf-4a96-9a85-a6e23a8c635c"))
            personality = new Guid("381b4222-f694-41f0-9685-ff5bb260df2e");
        uint v;
        uint rc = ac ? PowerReadACDefaultIndex(IntPtr.Zero, ref personality, ref cpuGroup, ref setting, out v)
                     : PowerReadDCDefaultIndex(IntPtr.Zero, ref personality, ref cpuGroup, ref setting, out v);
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

    if ($sdSleepOnly) {
        if (-not (Set-T70SdSleep $sys)) { throw '내장 SD에서 시작한 T70 Pro Windows와 Modern Standby 지원을 확인할 수 없습니다.' }
        exit 0
    }

    $certsDir = Join-Path $root 'Certs'
    $driversDir = Join-Path $root 'Drivers'
    if (-not (Test-Path -LiteralPath $driversDir -PathType Container)) { throw "Drivers 폴더가 없습니다: $driversDir" }

    $drivers = @(Get-ChildItem -LiteralPath $driversDir -Recurse -File -Filter '*.inf' |
        Where-Object { -not $_.Name.StartsWith('._') })
    $hasGraphics = Test-T70GpuPackage $drivers
    $packages = @($drivers | ForEach-Object { $_.Name })
    $applyPlatformDefaults = Test-T70PlatformDefaults $packages
    if ($applyPlatformDefaults) {
        try {
            if (Reset-T70CpuPolicy) { Write-Host '예전 세트가 바꾼 CPU 전원 설정을 Windows 기본값으로 되돌렸습니다.' }
        } catch {
            Write-Warning "CPU 전원 설정 되돌리기 생략: $($_.Exception.Message)"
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

    if ($applyPlatformDefaults) {
        & "$sys\reg.exe" add 'HKLM\SYSTEM\CurrentControlSet\Control\TimeZoneInformation' /v RealTimeIsUniversal /t REG_DWORD /d 1 /f | Out-Null
    }

    try {
        $again = @(Remove-T70PassedOver $drivers)
        if ($again.Count) { Write-Host "전에 들어갔지만 적용되지 않은 드라이버를 다시 설치합니다: $($again -join ', ')" }
    } catch {
        Write-Warning "적용되지 않은 드라이버 확인 생략: $($_.Exception.Message)"
    }

    Write-Host "드라이버 ${infs}개 설치 예약 중..."
    $reboot = Invoke-T70Stage $flat $hasGraphics

    if ($applyPlatformDefaults -and $packages -contains 'MtkSd.inf') {
        try { $null = Set-T70SdSleep $sys } catch {
            Write-Warning "내장 SD 절전 설정 확인 실패: $($_.Exception.Message)"
        }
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
