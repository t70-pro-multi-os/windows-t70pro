@echo off
rem Run only the complete set. Paths including exclamation marks must survive.
setlocal EnableExtensions DisableDelayedExpansion
set "HERE=%~dp0"
title T70 Pro - Install on restart
set "PS=%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe"
if exist "%SystemRoot%\Sysnative\WindowsPowerShell\v1.0\powershell.exe" set "PS=%SystemRoot%\Sysnative\WindowsPowerShell\v1.0\powershell.exe"
set "T70INSTALLMODE="
if /i "%~1"=="/repair-radios" set "T70INSTALLMODE=-RepairRadios"
"%PS%" -NoProfile -NonInteractive -ExecutionPolicy Bypass -File "%HERE%Stage-Set.ps1" %T70INSTALLMODE%
set "RC=%errorlevel%"
if "%RC%"=="0" (
  "%PS%" -NoProfile -NonInteractive -ExecutionPolicy Bypass -File "%HERE%Enable-T70Debug.ps1"
  if errorlevel 1 echo WARNING. Driver tracing could not be enabled; the driver set was staged.
)
if not "%RC%"=="0" echo FAILED. Do not flash a new boot image.
pause
exit /b %RC%
