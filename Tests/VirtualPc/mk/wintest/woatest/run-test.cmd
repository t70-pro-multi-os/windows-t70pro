@echo off
rem Test only: run the kit's Windows stick maker on the blank USB disk.
set "D=%~1"
set "OUT=%D%\woatest\result"
mkdir "%OUT%" 2>nul
(bcdedit /enum {current} & driverquery /v & pnputil /enum-drivers) > "%OUT%\installed-os.txt" 2>&1
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%D%\woatest\pick-disk.ps1" > "%OUT%\disk.txt" 2>&1
set /p DISK=<"%OUT%\disk.txt"
call "%D%\woatest\kit\make-usb.cmd" -Iso "%D%\woatest\Windows11_Client_arm64_ko-kr_26300_9457.iso" -Disk %DISK% -Yes > "%OUT%\make-usb.txt" 2>&1
echo rc=%errorlevel% >> "%OUT%\make-usb.txt"
copy /y C:\Windows\Logs\DISM\dism.log "%OUT%\dism.log" >nul 2>&1
shutdown /s /t 30
