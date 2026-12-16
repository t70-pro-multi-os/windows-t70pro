@echo off
rem SPDX-License-Identifier: BSD-2-Clause-Patent
rem
rem Windows Setup on an MT6789 install stick; winpeshl.ini starts it in the
rem Setup Windows PE (image 2 of the stick's boot.wim). It loads no driver:
rem make-usb added the tablet drivers to this image's driver store with DISM, so
rem Plug and Play started them while Windows PE booted. It runs the image's
rem own Setup, which finds the stick by itself, and then does the one thing
rem Setup has no step for: the drivers are test signed, so before the new
rem Windows first starts, its boot entry needs test signing, its driver store
rem the tablet drivers (its own disk is behind one) and its certificate stores
rem their certificates. It also copies the kit's programs, if any, for the
rem new Windows to register when Setup ends. Last, it leaves the driver
rem records and Setup's logs on the stick and restarts.
setlocal EnableExtensions DisableDelayedExpansion
set "WOA=%SystemDrive%\WOA"
set "LOG=%WOA%\WoaSetup.log"
set "stick="
set "serviceOnly="
if /i "%~1"=="/service-drivers" goto :ServiceOnly
call :Log "Windows Setup"
wpeinit.exe
start "" /wait "%SystemDrive%\sources\setup.exe" /noreboot
set "setupResult=%errorlevel%"
call :Log "Setup returned %setupResult%"
call :FindStick
call :SaveRecords
if not "%setupResult%"=="0" goto :NotInstalled

call :MountEsp
if errorlevel 1 goto :Stop
if not defined ESP (
    call :Fail "Setup finished but no EFI system partition with Windows boot files was found."
    goto :Stop
)
call :FindTarget
if errorlevel 1 goto :Stop
call :Log "New Windows on %target%, boot files on %ESP%: test signing"
bcdedit.exe /store "%ESP%\EFI\Microsoft\Boot\BCD" /set {default} testsigning on >>"%LOG%" 2>&1
if errorlevel 1 (
    call :Fail "Could not switch on test signing for the new Windows."
    goto :Stop
)
:ServiceDrivers
rem Try all drivers in one pass, then verify which versions are staged.
rem A directory add can skip a package even when DISM returns success.
rem DISM exits with an HRESULT, negative on failure: compare with 0.
call :Log "adding the tablet drivers to the new Windows"
dism.exe /English /Image:%target%\ /Add-Driver /Driver:"%WOA%\Drivers" /Recurse /LogPath:"%WOA%\dism.log" >>"%LOG%" 2>&1
if not "%errorlevel%"=="0" call :Log "Bulk driver addition reported an error; checking the driver store."
call :VerifyDrivers
if errorlevel 1 goto :Stop
call :Log "driver certificates for the new Windows"
reg.exe load HKLM\WOAOS "%target%\Windows\System32\config\SOFTWARE" >>"%LOG%" 2>&1
if errorlevel 1 (
    call :Fail "Could not open the new Windows registry."
    goto :Stop
)
reg.exe import "%WOA%\trust-os.reg" >>"%LOG%" 2>&1
set "trustResult=%errorlevel%"
reg.exe unload HKLM\WOAOS >>"%LOG%" 2>&1
if not "%trustResult%"=="0" (
    call :Fail "Could not add the driver certificates to the new Windows."
    goto :Stop
)
if defined serviceOnly exit /b 0
call :UtcClock
if exist "%WOA%\WoaUsbMtp.cmd" (
    call :Log "configuring USB file transfer for the new Windows"
    call "%WOA%\WoaUsbMtp.cmd" "%target%" >>"%LOG%" 2>&1
    if errorlevel 1 (
        call :Fail "Could not configure the full-Windows USB file transfer profile."
        goto :Stop
    )
)
call :Apps
call :UsbBootProfile
if errorlevel 1 goto :Stop
if defined espMounted mountvol.exe %ESP% /D >>"%LOG%" 2>&1
call :Log "Done; restarting into the new Windows."
call :SaveLog
wpeutil.exe reboot
exit /b 0

:UtcClock
rem The tablet's hardware clock keeps UTC; without RealTimeIsUniversal the
rem new Windows reads it as local time. A failure leaves the clock offset
rem by the time zone but does not stop the installation.
call :Log "UTC hardware clock for the new Windows"
reg.exe load HKLM\WOASYS "%target%\Windows\System32\config\SYSTEM" >>"%LOG%" 2>&1
if errorlevel 1 (
    call :Log "Could not open the new Windows SYSTEM hive; the clock will read as local time."
    exit /b 0
)
set "controlSet="
for /f "tokens=3" %%V in ('reg.exe query HKLM\WOASYS\Select /v Current 2^>nul') do set /a "controlSet=%%V"
set "clockResult=1"
if defined controlSet reg.exe add "HKLM\WOASYS\ControlSet00%controlSet%\Control\TimeZoneInformation" /v RealTimeIsUniversal /t REG_DWORD /d 1 /f >>"%LOG%" 2>&1 && set "clockResult=0"
reg.exe unload HKLM\WOASYS >>"%LOG%" 2>&1
if not "%clockResult%"=="0" call :Log "Could not set RealTimeIsUniversal; the clock will read as local time."
exit /b 0

:UsbBootProfile
if not exist "%WOA%\T70USB.BIN" exit /b 0
if not exist "%ESP%\EFI\Microsoft\Boot\bootmgfw.efi" (
    call :Fail "The EFI system partition does not contain the installed Windows boot manager."
    exit /b 1
)
rem Firmware variables do not survive a reboot on this board. Supply the
rem standard removable path when Setup did not leave a fallback loader.
if not exist "%ESP%\EFI\Boot\BOOTAA64.EFI" (
    if not exist "%ESP%\EFI\Boot\" mkdir "%ESP%\EFI\Boot" >>"%LOG%" 2>&1
    copy /b /y "%ESP%\EFI\Microsoft\Boot\bootmgfw.efi" "%ESP%\EFI\Boot\BOOTAA64.EFI" >>"%LOG%" 2>&1
    if errorlevel 1 (
        call :Fail "Could not publish the ARM64 Windows fallback loader."
        exit /b 1
    )
)
copy /b /y "%WOA%\T70USB.BIN" "%ESP%\EFI\Microsoft\Boot\T70USB.BIN" >>"%LOG%" 2>&1
if errorlevel 1 (
    call :Fail "Could not publish the installed Windows USB boot profile."
    exit /b 1
)
exit /b 0

:NotInstalled
call :Log "Setup ended without installing; nothing was changed."
call :SaveLog
exit /b 0

:Stop
if defined serviceOnly exit /b 1
call :SaveLog
echo.
echo The new Windows is not ready to start; see WOA-setup.log on the stick.
pause
exit /b 1

:ServiceOnly
rem The recovery launcher has checked the on-disk request and hibernation.
if /i not "%SystemDrive%"=="X:" exit /b 1
if /i not "%~2"=="%T70_REPAIR_TARGET%" exit /b 1
if /i "%~2"=="%SystemDrive%" exit /b 1
if not exist "%~2\Windows\System32\config\SOFTWARE" exit /b 1
set "target=%~2"
set "serviceOnly=1"
goto :ServiceDrivers

:FindStick
rem The stick: Setup's files and an install image, on a drive other than X:.
for %%D in (C D E F G H I J K L M N O P Q R S T U V W Y Z) do if not defined stick call :Probe %%D:
if defined stick (call :Log "Installation stick on %stick%") else call :Log "Installation stick not found; records stay on X:"
exit /b 0

:Probe
if not exist "%~1\sources\setup.exe" exit /b 0
if not exist "%~1\efi\microsoft\boot\bcd" exit /b 0
if exist "%~1\sources\install.wim" set "stick=%~1"
if exist "%~1\sources\install.esd" set "stick=%~1"
if exist "%~1\sources\install.swm" set "stick=%~1"
exit /b 0

:SaveRecords
rem What the drivers recorded about the tablet (SD commands and transfers,
rem UFS events, link state and I/O, the USB worker), the devices Windows PE
rem could not start, the disks it sees, and Setup's own logs, which say why
rem it stopped if it did.
if not defined stick exit /b 0
set "REC=%WOA%\records.txt"
>"%REC%" echo [%date% %time%] Setup returned %setupResult%
reg.exe query HKLM\SYSTEM\CurrentControlSet\Services\MtkSd /v MtkSdEntry >>"%REC%" 2>&1
reg.exe query HKLM\SYSTEM\CurrentControlSet\Services\MtkSd /v MtkSdSlots >>"%REC%" 2>&1
reg.exe query HKLM\SYSTEM\CurrentControlSet\Services\MtkSd /v MtkSlotInit >>"%REC%" 2>&1
reg.exe query HKLM\SYSTEM\CurrentControlSet\Services\MtkSd /v MtkSlot >>"%REC%" 2>&1
reg.exe query HKLM\SYSTEM\CurrentControlSet\Services\MtkSd /v MtkSdIo >>"%REC%" 2>&1
reg.exe query HKLM\SYSTEM\CurrentControlSet\Services\MtkUfs\Parameters\Device >>"%REC%" 2>&1
reg.exe query HKLM\SYSTEM\CurrentControlSet\Services\MtkUsb\Parameters\Diag >>"%REC%" 2>&1
pnputil.exe /enum-devices /problem >>"%REC%" 2>&1
pnputil.exe /enum-devices /class DiskDrive /connected >>"%REC%" 2>&1
type "%REC%" >>"%stick%\WOA-records.txt"
if exist "%SystemDrive%\Windows\Panther" xcopy.exe "%SystemDrive%\Windows\Panther" "%stick%\WOA-panther\pe\" /e /i /y /h /c /q >>"%LOG%" 2>&1
if exist "%SystemDrive%\$Windows.~bt\Sources\Panther" xcopy.exe "%SystemDrive%\$Windows.~bt\Sources\Panther" "%stick%\WOA-panther\bt\" /e /i /y /h /c /q >>"%LOG%" 2>&1
call :Log "Records saved to %stick%\WOA-records.txt and %stick%\WOA-panther"
exit /b 0

:VerifyDrivers
set "driverVersions=%WOA%\driver-versions.txt"
if not exist "%driverVersions%" goto :AddRequiredWithoutInventory
call :ReadDriverInventory
if errorlevel 1 goto :AddRequiredWithoutInventory
set "retried="
for /f "usebackq eol=; tokens=1,2 delims=|" %%P in ("%driverVersions%") do call :RetryMissing "%%P" "%%Q"
if not defined retried exit /b 0
call :ReadDriverInventory
if errorlevel 1 goto :AddRequiredWithoutInventory
set "missingRequired="
for /f "usebackq eol=; tokens=1,2,3 delims=|" %%P in ("%driverVersions%") do call :ReportMissing "%%P" "%%Q" "%%R"
if defined missingRequired (
    call :Fail "The new Windows driver store is missing a required MT6789 driver."
    exit /b 1
)
exit /b 0

:ReadDriverInventory
set "inventory=%WOA%\driver-inventory.txt"
dism.exe /English /Image:%target%\ /Get-Drivers /Format:List /LogPath:"%WOA%\dism.log" >"%inventory%" 2>>"%LOG%"
if not "%errorlevel%"=="0" (
    call :Log "DISM could not list the new Windows driver store."
    exit /b 1
)
for /f "usebackq eol=; tokens=1,2 delims=|" %%P in ("%driverVersions%") do set "MtkDriver_%%~nxP_%%Q="
set "listedInf="
for /f "usebackq tokens=1,* delims=:" %%K in ("%inventory%") do (
    if /i "%%K"=="Published Name " set "listedInf="
    if /i "%%K"=="Original File Name " for /f "tokens=1" %%N in ("%%L") do set "listedInf=%%N"
    if /i "%%K"=="Version " for /f "tokens=1" %%V in ("%%L") do call :RecordDriverVersion "%%V"
)
exit /b 0

:RecordDriverVersion
if not defined listedInf exit /b 0
for /f "usebackq eol=; tokens=1,2 delims=|" %%P in ("%driverVersions%") do if /i "%listedInf%"=="%%~nxP" if "%~1"=="%%Q" set "MtkDriver_%%~nxP_%%Q=1"
set "listedInf="
exit /b 0

:RetryMissing
if defined MtkDriver_%~nx1_%~2 exit /b 0
set "retried=1"
call :Log "Retrying missing driver %~1 version %~2."
call :AddOne "%~1"
exit /b 0

:ReportMissing
if defined MtkDriver_%~nx1_%~2 exit /b 0
call :Log "Driver store is missing %~3 driver %~1 version %~2."
if /i "%~3"=="required" set "missingRequired=1"
exit /b 0

:AddRequiredWithoutInventory
if defined serviceOnly (
    call :Fail "Could not verify the repaired Windows driver store."
    exit /b 1
)
call :Log "Driver inventory is unavailable; retrying the required drivers. Optional driver presence is unverified."
set "addFailed="
if exist "%driverVersions%" (
    for /f "usebackq eol=; tokens=1,2,3 delims=|" %%P in ("%driverVersions%") do if /i "%%R"=="required" (
        call :AddOne "%%P"
        if errorlevel 1 set "addFailed=1"
    )
) else (
    for /f "usebackq eol=; delims=" %%I in ("%WOA%\winpe.txt") do (
        call :AddOne "%%I"
        if errorlevel 1 set "addFailed=1"
    )
)
if defined addFailed (
    call :Fail "Could not add the required MT6789 drivers to the new Windows."
    exit /b 1
)
exit /b 0

:AddOne
dism.exe /English /Image:%target%\ /Add-Driver /Driver:"%WOA%\Drivers\%~1" /LogPath:"%WOA%\dism.log" >>"%LOG%" 2>&1
if not "%errorlevel%"=="0" (
    call :Log "DISM could not add %~1"
    exit /b 1
)
call :Log "added %~1"
exit /b 0

:MountEsp
rem The EFI system partition Setup put the new Windows' boot files on. Right
rem after Setup it still has the letter Setup gave it; otherwise it takes
rem one only through mountvol /S.
set "espMounted="
set "espCount=0"
set "ESP="
for %%D in (C D E F G H I J K L M N O P Q R S T U V W Y Z) do call :EspLetter %%D:
if "%espCount%"=="1" (
    call :Log "Windows boot files on %ESP%"
    exit /b 0
)
if not "%espCount%"=="0" (
    call :Fail "Found %espCount% drives with Windows boot files; expected one."
    exit /b 1
)
call :PickLetter
if errorlevel 1 exit /b 1
mountvol.exe %ESP% /S >>"%LOG%" 2>&1
if errorlevel 1 (
    set "ESP="
    exit /b 0
)
if not exist "%ESP%\EFI\Microsoft\Boot\BCD" (
    mountvol.exe %ESP% /D >nul 2>&1
    set "ESP="
    exit /b 0
)
set "espMounted=1"
call :Log "EFI system partition mounted on %ESP%"
exit /b 0

:EspLetter
if /i "%~1"=="%SystemDrive%" exit /b 0
if /i "%~1"=="%stick%" exit /b 0
if not exist "%~1\EFI\Microsoft\Boot\BCD" exit /b 0
if exist "%~1\sources\setup.exe" exit /b 0
set "ESP=%~1"
set /a espCount+=1
exit /b 0

:PickLetter
rem A drive letter no volume uses, from mountvol's own list.
for %%L in (A B C D E F G H I J K L M N O P Q R S T U V W X Y Z) do set "used_%%L="
for /f "tokens=1" %%V in ('mountvol.exe') do call :NoteLetter "%%V"
set "ESP="
for %%L in (S T U V W Y Z R Q P O N M L K) do if not defined ESP if not defined used_%%L set "ESP=%%L:"
if not defined ESP (
    call :Fail "No free drive letter for the EFI system partition."
    exit /b 1
)
exit /b 0

:NoteLetter
set "entry=%~1"
if "%entry:~1,2%"==":\" if "%entry:~3%"=="" set "used_%entry:~0,1%=1"
exit /b 0

:FindTarget
set "osdevice="
for /f "tokens=1,2" %%A in ('bcdedit.exe /store "%ESP%\EFI\Microsoft\Boot\BCD" /enum {default}') do if /i "%%A"=="osdevice" set "osdevice=%%B"
if /i not "%osdevice:~0,10%"=="partition=" (
    call :Fail "The new boot entry does not name a Windows partition (%osdevice%)."
    exit /b 1
)
set "target=%osdevice:~10%"
if not exist "%target%\Windows\System32\config\SOFTWARE" (
    call :Fail "No Windows found on %target%."
    exit /b 1
)
exit /b 0

:Log
>>"%LOG%" echo [%date% %time%] %~1
echo %~1
exit /b 0

:SaveLog
if not defined stick exit /b 0
copy /y "%LOG%" "%stick%\WOA-setup.log" >nul 2>&1
if exist "%WOA%\dism.log" copy /y "%WOA%\dism.log" "%stick%\WOA-dism.log" >nul 2>&1
exit /b 0

:Fail
call :Log "FAIL: %~1"
exit /b 1

:Apps
rem Programs that are not drivers (apps.txt, one folder name per line): each
rem goes to Program Files of the new Windows, and SetupComplete.cmd, which
rem Windows runs as SYSTEM once Setup ends, calls WoaApps.cmd to register
rem them there. A failure leaves a program out but does not stop the
rem installation.
if not exist "%WOA%\apps.txt" exit /b 0
call :Log "programs for the new Windows"
set "appsCopied="
for /f "usebackq eol=; delims=" %%A in ("%WOA%\apps.txt") do call :CopyApp "%%A"
if not defined appsCopied exit /b 0
set "appScripts=%target%\Windows\Setup\Scripts"
if not exist "%appScripts%" mkdir "%appScripts%" >>"%LOG%" 2>&1
copy /y "%WOA%\apps.txt" "%appScripts%\WoaApps.txt" >>"%LOG%" 2>&1 || (call :Log "Could not copy apps.txt; the programs stay unregistered." & exit /b 0)
copy /y "%WOA%\WoaApps.cmd" "%appScripts%\WoaApps.cmd" >>"%LOG%" 2>&1 || (call :Log "Could not copy WoaApps.cmd; the programs stay unregistered." & exit /b 0)
>>"%appScripts%\SetupComplete.cmd" echo call "%%WINDIR%%\Setup\Scripts\WoaApps.cmd"
call :Log "programs are registered when Setup ends"
exit /b 0

:CopyApp
xcopy.exe "%WOA%\Apps\%~1" "%target%\Program Files\%~1\" /e /i /y /q >>"%LOG%" 2>&1
if errorlevel 1 (
    call :Log "Could not copy %~1 to the new Windows."
    exit /b 0
)
set "appsCopied=1"
call :Log "copied %~1"
exit /b 0
