@echo off
rem SPDX-License-Identifier: BSD-2-Clause-Patent
rem Run as administrator to undo Use-BasicDisplay.cmd.
setlocal EnableExtensions DisableDelayedExpansion
set "PS=%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe"
if exist "%SystemRoot%\Sysnative\WindowsPowerShell\v1.0\powershell.exe" set "PS=%SystemRoot%\Sysnative\WindowsPowerShell\v1.0\powershell.exe"
"%PS%" -NoProfile -NonInteractive -ExecutionPolicy Bypass -File "%~dp0Set-T70Display.ps1" -Mode Restore
set "RC=%errorlevel%"
if not "%RC%"=="0" echo Display restore failed with exit code %RC%.
pause
exit /b %RC%
