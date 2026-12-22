@echo off
rem Virtual T70, stock machine, the ISO's Setup Windows PE (pe-start.cmd calls
rem this as \t70\pe.cmd with the drive of the exchange volume): add the drivers
rem of \t70\WOA to the installed Windows the way Setup does on the tablet, with
rem the kit's own WoaSetup.cmd. The kit trusts its certificates in the Setup
rem image it starts from; here they go into the running one.
setlocal EnableExtensions DisableDelayedExpansion
set "out=%~1\t70\out"
mkdir "%out%" 2>nul
xcopy.exe "%~1\t70\WOA" "%SystemDrive%\WOA\" /e /i /y /q >nul
reg.exe import "%SystemDrive%\WOA\trust-pe.reg" >"%out%\service.txt" 2>&1
set "T70_REPAIR_TARGET="
for %%D in (C D E F G H I J K L M N) do if not defined T70_REPAIR_TARGET if /i not "%%D:"=="%SystemDrive%" if exist "%%D:\Windows\System32\config\SOFTWARE" set "T70_REPAIR_TARGET=%%D:"
call "%SystemDrive%\WOA\WoaSetup.cmd" /service-drivers %T70_REPAIR_TARGET% >>"%out%\service.txt" 2>&1
>>"%out%\service.txt" echo WoaSetup.cmd /service-drivers %T70_REPAIR_TARGET% returned %errorlevel%
copy /y "%SystemDrive%\WOA\WoaSetup.log" "%out%\" >nul
copy /y "%SystemDrive%\WOA\dism.log" "%out%\" >nul
copy /y "%T70_REPAIR_TARGET%\Windows\INF\setupapi.offline.log" "%out%\" >nul
