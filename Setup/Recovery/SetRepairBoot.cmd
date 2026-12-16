@echo off
rem SPDX-License-Identifier: BSD-2-Clause-Patent
rem Args: Windows volume, new OS loader and device GUIDs, optional offline BCD.
setlocal EnableExtensions DisableDelayedExpansion
set "volume=%~1"
set "loader=%~2"
set "options=%~3"
set "store=%~4"
set "madeLoader="
set "madeOptions="
if not exist "%volume%\T70DriverRecovery\boot.wim" exit /b 1
if not exist "%volume%\T70DriverRecovery\boot.sdi" exit /b 1
if not exist "%volume%\T70DriverRecovery\pending.tag" exit /b 1

call :Bcd /create "%options%" /d "T70 Driver Recovery Ramdisk" /device || goto :Failed
set "madeOptions=1"
call :Bcd /set "%options%" ramdisksdidevice partition=%volume% || goto :Failed
call :Bcd /set "%options%" ramdisksdipath \T70DriverRecovery\boot.sdi || goto :Failed
call :Bcd /create "%loader%" /d "T70 Driver Recovery" /application osloader || goto :Failed
set "madeLoader=1"
set "ramdisk=ramdisk=[%volume%]\T70DriverRecovery\boot.wim,%options%"
call :Bcd /set "%loader%" device "%ramdisk%" || goto :Failed
call :Bcd /set "%loader%" osdevice "%ramdisk%" || goto :Failed
call :Bcd /set "%loader%" path \Windows\System32\Boot\winload.efi || goto :Failed
call :Bcd /set "%loader%" systemroot \Windows || goto :Failed
call :Bcd /set "%loader%" winpe yes || goto :Failed
call :Bcd /set "%loader%" testsigning yes || goto :Failed
call :Bcd /bootsequence "%loader%" /addfirst || goto :Failed
exit /b 0

:Failed
if defined madeLoader call :Bcd /delete "%loader%" /cleanup
if defined madeOptions call :Bcd /delete "%options%"
exit /b 1

:Bcd
if defined store (
    "%SystemRoot%\System32\bcdedit.exe" /store "%store%" %*
) else (
    "%SystemRoot%\System32\bcdedit.exe" %*
)
exit /b %errorlevel%
