@echo off
rem SPDX-License-Identifier: BSD-2-Clause-Patent
setlocal EnableExtensions DisableDelayedExpansion
set "WOA=%SystemDrive%\WOA"
set "T70_REPAIR_TARGET="
set "T70_REPAIR_MEDIA="
set "ambiguous="
set "usbRepair="
set "disarmed="
wpeinit.exe
if exist "%WOA%\usb-target.bin" goto :UsbRepair
for %%D in (C D E F G H I J K L M N O P Q R S T U V W Y Z) do call :Probe %%D:
if defined ambiguous goto :NoTarget
if not defined T70_REPAIR_TARGET goto :NoTarget

:CheckTarget
"%WOA%\WoaCheckRepairTarget.exe"
if errorlevel 1 goto :UnsafeTarget
set "repair=%T70_REPAIR_TARGET%\T70DriverRecovery"
if defined usbRepair (
    call :DisarmUsb
    if errorlevel 1 goto :UnsafeTarget
    if not exist "%repair%\" mkdir "%repair%" || goto :UnsafeTarget
    set "status=usb-status.txt"
) else (
    ren "%repair%\pending.tag" started.tag || goto :UnsafeTarget
    set "status=status.txt"
)
echo Installing the T70 ARM64 drivers in %T70_REPAIR_TARGET%.
call "%WOA%\WoaSetup.cmd" /service-drivers %T70_REPAIR_TARGET%
set "result=%errorlevel%"
if exist "%WOA%\WoaSetup.log" copy /y "%WOA%\WoaSetup.log" "%repair%\repair.log" >nul
if exist "%WOA%\dism.log" copy /y "%WOA%\dism.log" "%repair%\dism.log" >nul
if "%result%"=="0" (
    >"%repair%\%status%" echo COMPLETE
    echo The required drivers were verified in the offline Windows driver store.
) else (
    >"%repair%\%status%" echo FAILED
    echo Driver recovery failed. See T70DriverRecovery\repair.log in Windows.
)
goto :Restart

:UsbRepair
set "usbRepair=1"
set "bootMedia="
set "ramdiskSource="
wpeutil.exe UpdateBootInfo >nul
for /f "tokens=3" %%B in ('reg.exe query HKLM\SYSTEM\CurrentControlSet\Control /v PEBootRamdiskSourceDrive 2^>nul') do set "ramdiskSource=%%B"
for %%D in (C D E F G H I J K L M N O P Q R S T U V W Y Z) do (
    if /i "%ramdiskSource%"=="%%D" set "bootMedia=%%D:"
    if /i "%ramdiskSource%"=="%%D:" set "bootMedia=%%D:"
    if /i "%ramdiskSource%"=="%%D:\" set "bootMedia=%%D:"
)
for %%D in (C D E F G H I J K L M N O P Q R S T U V W Y Z) do call :ProbeMedia %%D:
if defined ambiguous goto :NoTarget
if not defined T70_REPAIR_MEDIA goto :NoTarget
set "selected="
for %%D in (C D E F G H I J K L M N O P Q R S T U V W Y Z) do call :ProbeUsbTarget %%D:
if defined ambiguous goto :NoTarget
if not defined selected goto :NoTarget
set "T70_REPAIR_TARGET=%selected%"
goto :CheckTarget

:ProbeMedia
if defined bootMedia if /i not "%~1"=="%bootMedia%" exit /b 0
if not exist "%~1\T70DriverRecovery\usb.pending" exit /b 0
if not exist "%~1\EFI\Boot\BOOTAA64.EFI" exit /b 0
if defined T70_REPAIR_MEDIA set "ambiguous=1"
set "T70_REPAIR_MEDIA=%~1"
exit /b 0

:ProbeUsbTarget
if /i "%~1"=="%T70_REPAIR_MEDIA%" exit /b 0
if not exist "%~1\Windows\System32\config\SOFTWARE" exit /b 0
set "T70_REPAIR_TARGET=%~1"
"%WOA%\WoaCheckRepairTarget.exe"
if not "%errorlevel%"=="0" if not "%errorlevel%"=="2" exit /b 0
if defined selected set "ambiguous=1"
set "selected=%~1"
exit /b 0

:DisarmUsb
rem The only removable-media EFI entry is on the checked recovery disk.
move /y "%T70_REPAIR_MEDIA%\EFI\Boot\BOOTAA64.EFI" "%T70_REPAIR_MEDIA%\EFI\Boot\BOOTAA64.USED" >nul || exit /b 1
set "disarmed=1"
move /y "%T70_REPAIR_MEDIA%\T70DriverRecovery\usb.pending" "%T70_REPAIR_MEDIA%\T70DriverRecovery\usb.used" >nul || exit /b 1
exit /b 0

:Probe
if /i "%~1"=="%SystemDrive%" exit /b 0
if not exist "%~1\Windows\System32\config\SOFTWARE" exit /b 0
if not exist "%~1\T70DriverRecovery\pending.tag" exit /b 0
if defined T70_REPAIR_TARGET set "ambiguous=1"
set "T70_REPAIR_TARGET=%~1"
exit /b 0

:NoTarget
echo Could not identify one recovery medium and its intended Windows volume.
goto :Restart

:UnsafeTarget
echo The recovery request could not be verified, or the volume is hibernated or read-only.

:Restart
if defined usbRepair if not defined disarmed goto :PowerOff
wpeutil.exe reboot
exit /b

:PowerOff
wpeutil.exe shutdown
