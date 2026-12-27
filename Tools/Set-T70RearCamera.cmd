@echo off
setlocal EnableExtensions DisableDelayedExpansion
"%~dp0T70CameraPreference.exe" --rear
set "RC=%ERRORLEVEL%"
pause
exit /b %RC%
