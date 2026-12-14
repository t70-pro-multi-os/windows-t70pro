@echo off
rem SPDX-License-Identifier: BSD-2-Clause-Patent
rem
rem Registers the kit's programs on the new Windows. WoaSetup.cmd copied each
rem program in WoaApps.txt (one folder name per line) to Program Files and
rem had SetupComplete.cmd call this script, which Windows runs once, as
rem SYSTEM, after Setup and before the first sign-in. Each program registers
rem itself with "<name>.exe /register /quiet": its Start menu entry for all
rem users and its entry under installed apps, from where it is removed. A
rem program that fails is logged and left unregistered; Windows starts anyway.
setlocal EnableExtensions DisableDelayedExpansion
set "HERE=%~dp0"
set "LOG=%HERE%WoaApps.log"
if not exist "%HERE%WoaApps.txt" exit /b 0
for /f "usebackq eol=; delims=" %%A in ("%HERE%WoaApps.txt") do call :Register "%%A"
exit /b 0

:Register
set "exe=%ProgramFiles%\%~1\%~1.exe"
if not exist "%exe%" (
    >>"%LOG%" echo [%date% %time%] %~1: not in Program Files
    exit /b 0
)
start "" /wait "%exe%" /register /quiet
>>"%LOG%" echo [%date% %time%] %~1: /register returned %errorlevel%
exit /b 0
