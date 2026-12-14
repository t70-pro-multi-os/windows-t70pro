@echo off
rem Test only (virtual PC): after the kit's install, put each kit driver on a
rem root-enumerated device with its hardware ID and record whether it loads.
setlocal EnableExtensions EnableDelayedExpansion
set "D=%~1"
set "T=%D%\woatest"
set "R=%T%\result"
mkdir "%R%" 2>nul
echo begin %date% %time% > "%R%\load.log"
bcdedit /enum {current} > "%R%\bcd.txt" 2>&1
pnputil /enum-drivers > "%R%\drivers.txt" 2>&1
certutil -store ROOT > "%R%\root.txt" 2>&1
certutil -store TrustedPublisher > "%R%\publisher.txt" 2>&1
for /d %%P in ("%T%\kit\payload\Drivers\*") do for %%I in ("%%~fP\*.inf") do (
    echo === %%~nxI >> "%R%\infverif.txt"
    "%T%\infverif.exe" /v "%%~fI" >> "%R%\infverif.txt" 2>&1
    echo exit !errorlevel! >> "%R%\infverif.txt"
    echo === %%~nxI >> "%R%\infverif-w.txt"
    "%T%\infverif.exe" /w /v "%%~fI" >> "%R%\infverif-w.txt" 2>&1
    echo exit !errorlevel! >> "%R%\infverif-w.txt"
)
for /f "usebackq tokens=1,2,3" %%A in ("%T%\order.txt") do (
    if exist "%T%\skip-%%A" (
        echo === %%A %%C skipped >> "%R%\load.log"
    ) else (
        echo === %%A %%C !time! >> "%R%\load.log"
        "%T%\woadevnode.exe" "%T%\kit\payload\Drivers\%%A\%%B" "%%C" >> "%R%\load.log" 2>&1
        ping -n 12 127.0.0.1 > nul
    )
)
pnputil /enum-devices /problem > "%R%\problems.txt" 2>&1
pnputil /enum-devices /enumerator ROOT /drivers > "%R%\root-devices.txt" 2>&1
driverquery /v > "%R%\driverquery.txt" 2>&1
copy /y C:\Windows\INF\setupapi.dev.log "%R%\" > nul
echo done %date% %time% >> "%R%\load.log"
shutdown /s /t 20
