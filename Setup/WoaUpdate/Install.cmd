@echo off
rem Run only the complete set. Paths including exclamation marks must survive.
setlocal EnableExtensions DisableDelayedExpansion
set "HERE=%~dp0"
title T70 Pro - Install on restart
set "PS=%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe"
if exist "%SystemRoot%\Sysnative\WindowsPowerShell\v1.0\powershell.exe" set "PS=%SystemRoot%\Sysnative\WindowsPowerShell\v1.0\powershell.exe"
set "T70INSTALLMODE="
if /i "%~1"=="/repair-radios" set "T70INSTALLMODE=-RepairRadios"
if /i "%~1"=="/confirm-graphics" set "T70INSTALLMODE=-ConfirmGraphics"
if /i "%~1"=="/check" set "T70INSTALLMODE=-Check"
"%PS%" -NoProfile -NonInteractive -ExecutionPolicy Bypass -File "%HERE%Stage-Set.ps1" %T70INSTALLMODE%
set "RC=%errorlevel%"
if not "%RC%"=="0" if not "%T70INSTALLMODE%"=="-Check" echo FAILED. Do not flash a new boot image.
if /i not "%~1"=="/quiet" if /i not "%~2"=="/quiet" pause
exit /b %RC%
