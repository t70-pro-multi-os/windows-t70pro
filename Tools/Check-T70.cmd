@echo off
rem SPDX-License-Identifier: BSD-2-Clause-Patent
rem Run from the tablet's local desktop. This script never installs a driver.
setlocal EnableExtensions DisableDelayedExpansion
set "out=%~dp0T70Checks.txt"
set "rc=0"
> "%out%" echo T70 Windows checks
if errorlevel 1 exit /b 2
for %%f in (T70TpmCheck T70GraphicsCheck T70GraphicsCheck-x64 T70GraphicsCheck-x86) do call :probe %%f
"%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -NonInteractive -Command ^
  "$ErrorActionPreference='Stop'; $ready=$false;" ^
  "try { $tpm=Get-CimInstance -Namespace root\CIMV2\Security\MicrosoftTpm -ClassName Win32_Tpm | Invoke-CimMethod -MethodName IsReadyInformation;" ^
  "if ($null -eq $tpm) { throw 'missing' }; $ready=($tpm.ReturnValue -eq 0 -and $tpm.IsReady);" ^
  "Write-Output ('TPM IsReady={0} Information=0x{1:X8} ReturnValue={2}' -f $tpm.IsReady,$tpm.Information,$tpm.ReturnValue)" ^
  "} catch { Write-Output 'TPM readiness unavailable' };" ^
  "$disks=@(Get-Disk); $disks | Select-Object Number,BusType,IsReadOnly,IsBoot,IsSystem,NumberOfPartitions,Size | Format-Table -AutoSize;" ^
  "$sd=@($disks | Where-Object {$_.BusType -eq 'SD' -and $_.IsBoot -and $_.IsSystem -and !$_.IsReadOnly});" ^
  "$ufs=@($disks | Where-Object {$_.BusType -eq 'UFS' -and !$_.IsBoot -and !$_.IsSystem -and $_.IsReadOnly});" ^
  "$protected=($sd.Count -eq 1 -and $ufs.Count -eq 1); Write-Output ('SDBootAndReadOnlyUFS='+$protected);" ^
  "$k='HKLM:\SYSTEM\CurrentControlSet\Enum\ACPI\HANA678E\0\Device Parameters';" ^
  "foreach($pair in @('GpuSegmentMB','UmdD3D9','maliwddm\Build','maliwddm\RamMb','maliwddm\FwGpuSegment','maliwddm\SegmentMb')) {" ^
  "try { $part=$pair.Split('\'); $path=$k; if ($part.Count -eq 2) { $path=Join-Path $path $part[0] };" ^
  "$v=Get-ItemPropertyValue -LiteralPath $path -Name $part[-1];" ^
  "if ($v -is [int]) { Write-Output ($pair+'='+$v) } else { Write-Output ($pair+'=unexpected type') }" ^
  "} catch { Write-Output ($pair+'=unavailable') } }; if (!$ready -or !$protected) { exit 1 }" >> "%out%" 2>&1
if errorlevel 1 set "rc=1"
echo Check T70Checks.txt and the individual reports in this folder.
exit /b %rc%

:probe
if not exist "%~dp0%1.exe" (
    >> "%out%" echo %1 missing
    set "rc=1"
    exit /b
)
echo Running %1 ...
"%~dp0%1.exe"
set "code=%errorlevel%"
>> "%out%" echo %1 exit=%code%
if not "%code%"=="0" set "rc=1"
exit /b
