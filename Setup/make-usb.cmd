@echo off
rem SPDX-License-Identifier: BSD-2-Clause-Patent
rem Windows entry point of the tablet stick maker; see make-usb.ps1.
rem make-usb.ps1 requests administrator approval when needed.
setlocal EnableExtensions DisableDelayedExpansion
set "PS=%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe"
if exist "%SystemRoot%\Sysnative\WindowsPowerShell\v1.0\powershell.exe" set "PS=%SystemRoot%\Sysnative\WindowsPowerShell\v1.0\powershell.exe"
"%PS%" -NoProfile -ExecutionPolicy Bypass -File "%~dp0make-usb.ps1" %*
set "RC=%errorlevel%"
exit /b %RC%
