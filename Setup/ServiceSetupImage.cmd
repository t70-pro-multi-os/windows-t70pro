@echo off
rem SPDX-License-Identifier: BSD-2-Clause-Patent
rem
rem Adds the tablet drivers and settings to the Setup image (image 2) of a copy
rem of the official boot.wim, with DISM, as Microsoft documents for drivers
rem Windows PE needs: in its driver store, Plug and Play starts them while
rem Windows PE boots. make-usb runs this on Windows; on macOS and Linux,
rem which have no DISM, make-usb runs it in a virtual machine started from a
rem copy of the same Setup image.
rem
rem   ServiceSetupImage.cmd BOOT.WIM PAYLOAD WORK RESULT
rem
rem BOOT.WIM  the copy to change (image 2 is changed, image 1 is not)
rem PAYLOAD   the kit's payload folder
rem WORK      an empty folder on an NTFS volume (DISM mounts the image there)
rem RESULT    a folder for the logs; RESULT\completion.txt says COMPLETE or FAILED
setlocal EnableExtensions DisableDelayedExpansion
set "WIM=%~f1"
set "PAYLOAD=%~f2"
set "WORK=%~f3"
set "RESULT=%~f4"
set "MOUNT=%WORK%\mount"
set "SCRATCH=%WORK%\scratch"
set "LOG=%RESULT%\service.log"
set "DISMLOG=%RESULT%\dism.log"
set "mounted="
if not exist "%RESULT%" mkdir "%RESULT%"
>"%RESULT%\completion.txt" echo RUNNING
>"%LOG%" echo MT6789 Setup image servicing
if not exist "%WIM%" (call :Fail "%WIM% not found" & exit /b 1)
if not exist "%PAYLOAD%\winpe.txt" (call :Fail "%PAYLOAD%\winpe.txt not found" & exit /b 1)
if not exist "%PAYLOAD%\driver-versions.txt" (call :Fail "%PAYLOAD%\driver-versions.txt not found" & exit /b 1)
mkdir "%MOUNT%" "%SCRATCH%" >>"%LOG%" 2>&1
if not exist "%MOUNT%" (call :Fail "could not make %MOUNT%" & exit /b 1)

call :Log "mounting image 2 of %WIM%"
dism.exe /English /LogPath:"%DISMLOG%" /Mount-Image /ImageFile:"%WIM%" /Index:2 /MountDir:"%MOUNT%" /ScratchDir:"%SCRATCH%" >>"%LOG%" 2>&1
if not "%errorlevel%"=="0" (call :Fail "DISM could not mount image 2" & exit /b 1)
set "mounted=1"
if exist "%MOUNT%\Windows\System32\winpeshl.ini" (call :Fail "image 2 already has a winpeshl.ini; use the unmodified official ISO" & exit /b 1)
if exist "%MOUNT%\WOA" (call :Fail "image 2 already has \WOA; use the unmodified official ISO" & exit /b 1)

rem The drivers Windows PE needs for Setup (winpe.txt, one INF per line):
rem USB first in the list, as the stick sits behind the tablet USB controller.
rem DISM exits with an HRESULT, negative when it fails, so its result is
rem compared with 0 ("if errorlevel 1" would take a failure for success).
rem They are test signed with a certificate no Windows trusts yet, so DISM
rem is told not to require a trusted signature (/ForceUnsigned); the image
rem trusts the certificate below, and the stick's boot entry has test signing.
for /f "usebackq eol=; delims=" %%I in ("%PAYLOAD%\winpe.txt") do (
    call :AddDriver "%%I"
    if errorlevel 1 exit /b 1
)
dism.exe /English /LogPath:"%DISMLOG%" /Image:"%MOUNT%" /Get-Drivers /ScratchDir:"%SCRATCH%" >"%RESULT%\drivers.txt" 2>&1

call :Log "trusting the driver certificates in the image"
reg.exe load HKLM\WOAOS "%MOUNT%\Windows\System32\config\SOFTWARE" >>"%LOG%" 2>&1
if errorlevel 1 (call :Fail "could not open the image's SOFTWARE hive" & exit /b 1)
reg.exe import "%PAYLOAD%\trust-os.reg" >>"%LOG%" 2>&1
set "regResult=%errorlevel%"
reg.exe unload HKLM\WOAOS >>"%LOG%" 2>&1
if not "%regResult%"=="0" (call :Fail "could not add the certificates" & exit /b 1)

call :Log "Setup requirement checks and stop code parameters"
reg.exe load HKLM\WOASYS "%MOUNT%\Windows\System32\config\SYSTEM" >>"%LOG%" 2>&1
if errorlevel 1 (call :Fail "could not open the image's SYSTEM hive" & exit /b 1)
set "controlSet="
for /f "tokens=3" %%V in ('reg.exe query HKLM\WOASYS\Select /v Current 2^>nul') do set /a "controlSet=%%V"
set "regResult=1"
if defined controlSet call :SystemSettings
reg.exe unload HKLM\WOASYS >>"%LOG%" 2>&1
if not "%regResult%"=="0" (call :Fail "could not change the image's SYSTEM hive" & exit /b 1)

call :Log "adding \WOA and winpeshl.ini"
mkdir "%MOUNT%\WOA" >>"%LOG%" 2>&1
copy /y "%PAYLOAD%\WoaSetup.cmd" "%MOUNT%\WOA\WoaSetup.cmd" >>"%LOG%" 2>&1 || (call :Fail "could not copy WoaSetup.cmd" & exit /b 1)
copy /y "%PAYLOAD%\trust-os.reg" "%MOUNT%\WOA\trust-os.reg" >>"%LOG%" 2>&1 || (call :Fail "could not copy trust-os.reg" & exit /b 1)
copy /y "%PAYLOAD%\winpe.txt" "%MOUNT%\WOA\winpe.txt" >>"%LOG%" 2>&1 || (call :Fail "could not copy winpe.txt" & exit /b 1)
copy /y "%PAYLOAD%\driver-versions.txt" "%MOUNT%\WOA\driver-versions.txt" >>"%LOG%" 2>&1 || (call :Fail "could not copy driver-versions.txt" & exit /b 1)
xcopy.exe "%PAYLOAD%\Drivers" "%MOUNT%\WOA\Drivers\" /e /i /y /q >>"%LOG%" 2>&1 || (call :Fail "could not copy the drivers" & exit /b 1)
if exist "%PAYLOAD%\T70USB.BIN" (
    copy /b /y "%PAYLOAD%\T70USB.BIN" "%MOUNT%\WOA\T70USB.BIN" >>"%LOG%" 2>&1 || (call :Fail "could not copy the USB boot profile marker" & exit /b 1)
)
if exist "%PAYLOAD%\WoaUsbMtp.cmd" (
    copy /y "%PAYLOAD%\WoaUsbMtp.cmd" "%MOUNT%\WOA\WoaUsbMtp.cmd" >>"%LOG%" 2>&1 || (call :Fail "could not copy WoaUsbMtp.cmd" & exit /b 1)
    copy /y "%PAYLOAD%\WoaUsbMtp.acl" "%MOUNT%\WOA\WoaUsbMtp.acl" >>"%LOG%" 2>&1 || (call :Fail "could not copy WoaUsbMtp.acl" & exit /b 1)
)
if exist "%PAYLOAD%\apps.txt" (
    call :AddApps
    if errorlevel 1 exit /b 1
)
copy /y "%PAYLOAD%\winpeshl.ini" "%MOUNT%\Windows\System32\winpeshl.ini" >>"%LOG%" 2>&1 || (call :Fail "could not copy winpeshl.ini" & exit /b 1)

call :Log "saving image 2"
dism.exe /English /LogPath:"%DISMLOG%" /Unmount-Image /MountDir:"%MOUNT%" /Commit /ScratchDir:"%SCRATCH%" >>"%LOG%" 2>&1
if not "%errorlevel%"=="0" (call :Fail "DISM could not save image 2" & exit /b 1)
set "mounted="
call :Log "done"
>"%RESULT%\completion.txt" echo COMPLETE
exit /b 0

:AddDriver
call :Log "adding %~1"
dism.exe /English /LogPath:"%DISMLOG%" /Image:"%MOUNT%" /Add-Driver /Driver:"%PAYLOAD%\Drivers\%~1" /ForceUnsigned /ScratchDir:"%SCRATCH%" >>"%LOG%" 2>&1
if not "%errorlevel%"=="0" (
    call :Fail "DISM could not add %~1"
    exit /b 1
)
exit /b 0

:AddApps
rem Programs for the new Windows (apps.txt); WoaSetup.cmd copies them there.
copy /y "%PAYLOAD%\apps.txt" "%MOUNT%\WOA\apps.txt" >>"%LOG%" 2>&1 || (call :Fail "could not copy apps.txt" & exit /b 1)
copy /y "%PAYLOAD%\WoaApps.cmd" "%MOUNT%\WOA\WoaApps.cmd" >>"%LOG%" 2>&1 || (call :Fail "could not copy WoaApps.cmd" & exit /b 1)
xcopy.exe "%PAYLOAD%\Apps" "%MOUNT%\WOA\Apps\" /e /i /y /q >>"%LOG%" 2>&1 || (call :Fail "could not copy the programs" & exit /b 1)
exit /b 0

:SystemSettings
rem No TPM, and the SoC is not on the Windows 11 processor list.
set "CS=HKLM\WOASYS\ControlSet00%controlSet%"
for %%C in (TPM SecureBoot CPU RAM Storage) do (
    reg.exe add HKLM\WOASYS\Setup\LabConfig /v Bypass%%CCheck /t REG_DWORD /d 1 /f >>"%LOG%" 2>&1 || exit /b 0
)
rem A stop code shows its four parameters on the blue screen; Windows PE
rem keeps no crash dump, so they are all a stop leaves.
reg.exe add "%CS%\Control\CrashControl" /v DisplayParameters /t REG_DWORD /d 1 /f >>"%LOG%" 2>&1 || exit /b 0
rem The tablet's hardware clock keeps UTC; Windows reads it as local time
rem unless RealTimeIsUniversal is 1.
reg.exe add "%CS%\Control\TimeZoneInformation" /v RealTimeIsUniversal /t REG_DWORD /d 1 /f >>"%LOG%" 2>&1 || exit /b 0
set "regResult=0"
exit /b 0

:Log
>>"%LOG%" echo [%date% %time%] %~1
echo %~1
exit /b 0

:Fail
call :Log "FAILED: %~1"
if defined mounted dism.exe /English /LogPath:"%DISMLOG%" /Unmount-Image /MountDir:"%MOUNT%" /Discard >>"%LOG%" 2>&1
>"%RESULT%\completion.txt" echo FAILED %~1
exit /b 1
