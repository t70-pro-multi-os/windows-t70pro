@echo off
rem SPDX-License-Identifier: BSD-2-Clause-Patent
setlocal EnableExtensions DisableDelayedExpansion
start "" /wait "%~dp0FmRadio.exe" /install
exit /b %errorlevel%
