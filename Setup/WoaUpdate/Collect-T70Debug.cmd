@echo off
setlocal EnableExtensions DisableDelayedExpansion
set "PS=%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe"
if exist "%SystemRoot%\Sysnative\WindowsPowerShell\v1.0\powershell.exe" set "PS=%SystemRoot%\Sysnative\WindowsPowerShell\v1.0\powershell.exe"
"%PS%" -NoProfile -NonInteractive -ExecutionPolicy Bypass -File "%~dp0Start-T70Admin.ps1" -Tool Collect-T70Debug -WaitForKey
set "RC=%errorlevel%"
if not "%RC%"=="0" echo Debug trace collection failed with exit code %RC%.
exit /b %RC%
