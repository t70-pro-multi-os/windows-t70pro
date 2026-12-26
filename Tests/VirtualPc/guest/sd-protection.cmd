@echo off
rem SPDX-License-Identifier: BSD-2-Clause-Patent
rem Virtual T70 only. The host gives each boot a fresh exchange volume.
setlocal EnableExtensions
set "out=%~dp0out"
if not exist "%out%" mkdir "%out%"
if not exist "%~dp0WoaUpdate\Install.cmd" goto verify
call "%~dp0WoaUpdate\Install.cmd" /quiet >"%out%\install.txt" 2>&1
echo install_rc=%ERRORLEVEL% >"%out%\phase.txt"
goto off
:verify
ping.exe -n 9 127.0.0.1 >nul
"%out%\T70TpmCheck.exe"
echo tpm_rc=%ERRORLEVEL% >"%out%\phase.txt"
powershell.exe -NoProfile -NonInteractive -Command "$ErrorActionPreference='Stop'; $d=Get-Disk | Select-Object Number,BusType,IsReadOnly,IsSystem,IsBoot,PartitionStyle,NumberOfPartitions,Size,LogicalSectorSize; $v=@{}; foreach($name in 'HANA678B','HANA67C0') { $p=Get-PnpDeviceProperty -InstanceId ('ACPI\'+$name+'\0') -KeyName 'DEVPKEY_Device_DriverVersion'; $v[$name]=$p.Data }; $ready=$null; try { $ready=Get-CimInstance -Namespace root\CIMV2\Security\MicrosoftTpm -ClassName Win32_Tpm | Invoke-CimMethod -MethodName IsReadyInformation | Select-Object ReturnValue,IsReady,Information } catch {}; @{Disks=@($d); Versions=$v; Readiness=$ready} | ConvertTo-Json -Depth 4 -Compress" >"%out%\disks.txt" 2>&1
echo ps_rc=%ERRORLEVEL% >>"%out%\phase.txt"
:off
shutdown.exe /s /t 1
