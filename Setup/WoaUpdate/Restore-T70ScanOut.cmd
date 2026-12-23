@echo off
rem SPDX-License-Identifier: BSD-2-Clause-Patent
rem Run as administrator to select or restore the T70 Mali scan-out mode.
setlocal EnableExtensions DisableDelayedExpansion
set "PS=%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe"
if exist "%SystemRoot%\Sysnative\WindowsPowerShell\v1.0\powershell.exe" set "PS=%SystemRoot%\Sysnative\WindowsPowerShell\v1.0\powershell.exe"
"%PS%" -NoProfile -NonInteractive -ExecutionPolicy Bypass -File "%~dp0Set-T70Display.ps1" -Mode RestoreCopy
set "RC=%errorlevel%"
if not "%RC%"=="0" echo Display change failed with exit code %RC%.
pause
exit /b %RC%
