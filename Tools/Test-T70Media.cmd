@echo off
setlocal EnableExtensions DisableDelayedExpansion
"%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -NonInteractive -ExecutionPolicy RemoteSigned -File "%~dp0Test-T70Media.ps1" -PlaySamples
set "RC=%ERRORLEVEL%"
if not "%RC%"=="0" echo Playback verification incomplete. Check T70Media-*.txt in this folder.
pause
exit /b %RC%
