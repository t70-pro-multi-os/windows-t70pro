@echo off
setlocal EnableExtensions DisableDelayedExpansion
if "%~1"=="" goto samples
if not "%~2"=="" (
    echo Usage: Test-T70Media.cmd [playback-config.json]
    exit /b 2
)
"%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -NonInteractive -ExecutionPolicy RemoteSigned -File "%~dp0Test-T70Media.ps1" -PlaybackConfig "%~f1"
set "RC=%ERRORLEVEL%"
goto report
:samples
"%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -NonInteractive -ExecutionPolicy RemoteSigned -File "%~dp0Test-T70Media.ps1" -PlaySamples
set "RC=%ERRORLEVEL%"
:report
if not "%RC%"=="0" echo Playback verification incomplete. Check T70Media-*.txt in this folder.
pause
exit /b %RC%
