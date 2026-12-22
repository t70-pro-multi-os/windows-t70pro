@echo off
rem Virtual T70, stock machine: winpeshl.ini of winpe.img starts this in the
rem ISO's Setup Windows PE. It runs \t70\pe.cmd of the exchange volume and
rem powers off.
wpeinit.exe
set "x="
for /l %%R in (1,1,60) do if not defined x (
    for %%D in (C D E F G H I J K L M N) do if exist "%%D:\t70\pe.cmd" set "x=%%D:"
    if not defined x ping.exe -n 2 127.0.0.1 >nul
)
if defined x call "%x%\t70\pe.cmd" %x%
wpeutil.exe shutdown
