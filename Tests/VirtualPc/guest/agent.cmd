@echo off
rem Virtual T70, in the base image as C:\t70\agent.cmd: at every start run
rem \t70\run.cmd of the exchange volume, which the host writes for each run.
rem The image also starts from NVMe in the stock machine (servicing, reading a
rem crashed run), so Windows must not switch that boot driver off.
reg delete HKLM\SYSTEM\CurrentControlSet\Services\stornvme\StartOverride /f >nul 2>&1
for /l %%i in (1,1,150) do (
  for %%d in (D E F G H I J K L M N) do if exist %%d:\t70\run.cmd (
    call %%d:\t70\run.cmd %%d:
    exit /b
  )
  ping -n 2 127.0.0.1 >nul
)
