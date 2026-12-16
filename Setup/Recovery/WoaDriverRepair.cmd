@echo off
rem SPDX-License-Identifier: BSD-2-Clause-Patent
setlocal EnableExtensions DisableDelayedExpansion
set "WOA=%SystemDrive%\WOA"
set "T70_REPAIR_TARGET="
set "ambiguous="
wpeinit.exe
for %%D in (C D E F G H I J K L M N O P Q R S T U V W Y Z) do call :Probe %%D:
if defined ambiguous goto :NoTarget
if not defined T70_REPAIR_TARGET goto :NoTarget

"%WOA%\WoaCheckRepairTarget.exe"
if errorlevel 1 goto :UnsafeTarget
set "repair=%T70_REPAIR_TARGET%\T70DriverRecovery"
ren "%repair%\pending.tag" started.tag || goto :UnsafeTarget
echo Installing the T70 ARM64 drivers in %T70_REPAIR_TARGET%.
call "%WOA%\WoaSetup.cmd" /service-drivers %T70_REPAIR_TARGET%
set "result=%errorlevel%"
if exist "%WOA%\WoaSetup.log" copy /y "%WOA%\WoaSetup.log" "%repair%\repair.log" >nul
if exist "%WOA%\dism.log" copy /y "%WOA%\dism.log" "%repair%\dism.log" >nul
if "%result%"=="0" (
    >"%repair%\status.txt" echo COMPLETE
    echo The required drivers were verified in the offline Windows driver store.
) else (
    >"%repair%\status.txt" echo FAILED
    echo Driver recovery failed. See T70DriverRecovery\repair.log in Windows.
)
goto :Restart

:Probe
if /i "%~1"=="%SystemDrive%" exit /b 0
if not exist "%~1\Windows\System32\config\SOFTWARE" exit /b 0
if not exist "%~1\T70DriverRecovery\pending.tag" exit /b 0
if defined T70_REPAIR_TARGET set "ambiguous=1"
set "T70_REPAIR_TARGET=%~1"
exit /b 0

:NoTarget
echo No unique Windows volume with a T70 driver recovery request was found.
goto :Restart

:UnsafeTarget
echo The recovery request could not be verified, or the volume is hibernated or read-only.

:Restart
rem The Boot Manager consumes its one-time recovery entry before starting WinPE.
wpeutil.exe reboot
