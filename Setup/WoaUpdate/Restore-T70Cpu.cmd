@echo off
rem SPDX-License-Identifier: BSD-2-Clause-Patent
setlocal EnableExtensions DisableDelayedExpansion
set "PS=%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe"
if exist "%SystemRoot%\Sysnative\WindowsPowerShell\v1.0\powershell.exe" set "PS=%SystemRoot%\Sysnative\WindowsPowerShell\v1.0\powershell.exe"
"%PS%" -NoProfile -NonInteractive -ExecutionPolicy Bypass -File "%~dp0Start-T70Admin.ps1" -Tool Set-T70Cpu -WaitForKey -Mode Restore
set "RC=%errorlevel%"
if not "%RC%"=="0" echo CPU policy change failed with exit code %RC%.
exit /b %RC%
