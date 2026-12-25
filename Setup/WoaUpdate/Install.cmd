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
set "T70_ELEV="
"%PS%" -NoProfile -NonInteractive -ExecutionPolicy Bypass -Command "$r=[IO.File]::ReadAllText($env:T70_SELF,[Text.Encoding]::UTF8);$i=$r.IndexOf('#'+'__PS__');.([scriptblock]::Create($r.Substring($i)))"
exit /b %errorlevel%
#__PS__
$ErrorActionPreference = 'Stop'
$self = $env:T70_SELF
$root = $env:T70_ROOT.TrimEnd('\', '/')
if ($root -match '^[A-Za-z]:$') { $root += '\' }
$wait = ($env:T70_WAIT -ne '0')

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

$flat = $null
$rc = 1
try {
    $sys = Join-Path $env:SystemRoot 'System32'
    $certsDir = Join-Path $root 'Certs'
    $driversDir = Join-Path $root 'Drivers'
    if (-not (Test-Path -LiteralPath $driversDir -PathType Container)) { throw "Drivers 폴더가 없습니다: $driversDir" }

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

    $gpuKey = [Microsoft.Win32.Registry]::LocalMachine.CreateSubKey('SYSTEM\CurrentControlSet\Services\maliwddm\Parameters')
    try {
        foreach ($v in @('Mt6789Probation','Mt6789ProbationBoots','Mt6789ProbationBuild')) { $gpuKey.DeleteValue($v, $false) }
        $gpuKey.Flush()
    } finally { $gpuKey.Close() }

    & "$sys\reg.exe" add 'HKLM\SYSTEM\CurrentControlSet\Control\TimeZoneInformation' /v RealTimeIsUniversal /t REG_DWORD /d 1 /f | Out-Null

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
}
'@
    }

    Write-Host "드라이버 ${infs}개 설치 예약 중..."
    [int]$reboot = 0
    $code = [T70InstallApi]::Stage($flat, [ref]$reboot)
    if ($code -ne 0) { throw ('설치 예약 실패 0x{0:X8}' -f $code) }

    foreach ($hive in @('DRIVERS','SYSTEM','SOFTWARE')) {
        $k = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey($hive)
        if ($k) { try { [void][T70InstallApi]::Flush($k) } finally { $k.Close() } }
    }

    Write-Host "완료 (${infs}개 패키지). Windows를 다시 시작하세요." -ForegroundColor Green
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
