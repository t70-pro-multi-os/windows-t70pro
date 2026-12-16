@echo off
rem Configure the USB function and the dedicated share on the offline Windows.
setlocal EnableExtensions DisableDelayedExpansion
set "target=%~1"
if not exist "%target%\Windows\System32\config\SYSTEM" exit /b 1
for %%F in (urscx01000.sys ucmcx.sys ufx01000.sys genericusbfn.sys genericusbfn.inf) do (
    call :InboxFile "%%F" || exit /b 1
)
reg.exe load HKLM\WOAMTP "%target%\Windows\System32\config\SYSTEM" || exit /b 1
call :Configure
set "result=%errorlevel%"
reg.exe unload HKLM\WOAMTP || exit /b 1
exit /b %result%

:InboxFile
if exist "%target%\Windows\System32\drivers\%~1" exit /b 0
if exist "%target%\Windows\INF\%~1" exit /b 0
dir /a:-d /b /s "%target%\Windows\System32\DriverStore\FileRepository\%~1" >nul 2>&1 && exit /b 0
echo Missing Windows USB component %~1
exit /b 1

:Configure
set "ordinal="
for /f "tokens=1-3" %%A in ('reg.exe query HKLM\WOAMTP\Select /v Default 2^>nul') do (
    if /i "%%A"=="Default" if /i "%%B"=="REG_DWORD" set /a "ordinal=%%C"
)
if not defined ordinal exit /b 1
if %ordinal% LSS 1 exit /b 1
if %ordinal% GTR 999 exit /b 1
set "controlSet=000%ordinal%"
set "system=HKLM\WOAMTP\ControlSet%controlSet:~-3%"
reg.exe query "%system%" >nul 2>&1 || exit /b 1
set "usb=%system%\Control\USBFN"
set "parameters=%system%\Services\T70UsbMtp\Parameters"
set "share=%target%\ProgramData\T70Transfer"
set "current="
for /f "tokens=1,2,*" %%A in ('reg.exe query "%usb%" /v CurrentConfiguration 2^>nul') do (
    if /i "%%A"=="CurrentConfiguration" set "current=%%C"
)
setlocal EnableDelayedExpansion
if defined current if /i not "!current!"=="Default" if /i not "!current!"=="@MTP_CONFIGURATION@" (
    echo The offline Windows already selects a different USB function composition.
    endlocal
    exit /b 1
)
endlocal
rem Keep an already configured export and its access settings.
reg.exe query "%parameters%" /v ExportDirectory >nul 2>&1
if not errorlevel 1 goto :Serial
if exist "%share%\" (
    set "nonempty="
    for /f "delims=" %%F in ('dir /a /b "%share%" 2^>nul') do set "nonempty=1"
    if defined nonempty (
        echo T70Transfer already contains files and has not been configured for USB sharing.
        exit /b 1
    )
) else (
    mkdir "%share%" || exit /b 1
)
rem The responder's service SID is unavailable for name lookup before first boot.
icacls.exe "%target%\ProgramData" /restore "%~dp0WoaUsbMtp.acl" /L || exit /b 1
reg.exe add "%parameters%" /v ExportDirectory /t REG_EXPAND_SZ /d "%%ProgramData%%\T70Transfer" /f || exit /b 1

:Serial
reg.exe query "%parameters%" /v Serial >nul 2>&1
if errorlevel 1 (
    reg.exe add "%parameters%" /v Serial /t REG_SZ /d "T70-%RANDOM%-%RANDOM%-%RANDOM%-%RANDOM%-%RANDOM%-%RANDOM%" /f || exit /b 1
)

:UsbFn
reg.exe add "%usb%\Default" /f || exit /b 1
reg.exe add "%usb%\Configurations\@MTP_CONFIGURATION@" /v InterfaceList /t REG_MULTI_SZ /d "@MTP_INTERFACE@" /f || exit /b 1
reg.exe add "%usb%\Interfaces\@MTP_INTERFACE@" /v InterfaceGUID /t REG_SZ /d "@MTP_INTERFACE_GUID@" /f || exit /b 1
reg.exe add "%usb%\Interfaces\@MTP_INTERFACE@" /v InterfaceDescriptor /t REG_BINARY /d "@MTP_INTERFACE_DESCRIPTOR@" /f || exit /b 1
reg.exe add "%usb%\Interfaces\@MTP_INTERFACE@" /v ClassEndpointRequestEnabled /t REG_DWORD /d 0 /f || exit /b 1
reg.exe add "%usb%" /v idVendor /t REG_DWORD /d 0x0e8d /f || exit /b 1
reg.exe add "%usb%" /v idProduct /t REG_DWORD /d 0x2008 /f || exit /b 1
reg.exe add "%usb%" /v ManufacturerString /t REG_SZ /d Teclast /f || exit /b 1
reg.exe add "%usb%" /v ProductString /t REG_SZ /d T70Pro_ROW /f || exit /b 1
reg.exe add "%usb%" /v IncludeDefaultCfg /t REG_DWORD /d 0 /f || exit /b 1
reg.exe add "%usb%" /v ClassEndpointRequestEnabled /t REG_DWORD /d 0 /f || exit /b 1
reg.exe add "%usb%" /v CurrentConfiguration /t REG_SZ /d "@MTP_CONFIGURATION@" /f || exit /b 1
exit /b 0
