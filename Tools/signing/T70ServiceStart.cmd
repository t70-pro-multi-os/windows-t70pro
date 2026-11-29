@echo off
wpeinit
for /l %%R in (1,1,30) do (
    for %%D in (C D E F G H I J K L M N O P Q R S T U V W Y Z) do if exist "%%D:\T70SERV.TAG" (
        call "%%D:\service.cmd"
        if errorlevel 1 exit /b 1
        wpeutil shutdown
        exit /b 0
    )
    ping -n 2 127.0.0.1 > nul
)
echo No T70 servicing media found.
