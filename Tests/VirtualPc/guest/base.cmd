@echo off
rem Base image of the virtual T70: the answer file runs this from the install
rem disk in the specialize pass and at the first logon.
setlocal
if /i "%1"=="logon" goto logon

rem --- specialize: Windows Update is off before it first runs; every other service stays as on the tablet
reg add HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\OOBE /v BypassNRO /t REG_DWORD /d 1 /f
for %%s in (wuauserv UsoSvc WaaSMedicSvc DoSvc) do reg add HKLM\SYSTEM\CurrentControlSet\Services\%%s /v Start /t REG_DWORD /d 4 /f
reg add HKLM\SOFTWARE\Policies\Microsoft\Windows\WindowsUpdate\AU /v NoAutoUpdate /t REG_DWORD /d 1 /f
reg add HKLM\SOFTWARE\Policies\Microsoft\Windows\WindowsUpdate /v ExcludeWUDriversInQualityUpdate /t REG_DWORD /d 1 /f
reg add HKLM\SOFTWARE\Policies\Microsoft\Windows\DriverSearching /v SearchOrderConfig /t REG_DWORD /d 0 /f
reg add HKLM\SOFTWARE\Policies\Microsoft\Windows\CloudContent /v DisableWindowsConsumerFeatures /t REG_DWORD /d 1 /f
reg add HKLM\SOFTWARE\Policies\Microsoft\Windows\OOBE /v DisablePrivacyExperience /t REG_DWORD /d 1 /f
reg add HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Policies\System /v EnableFirstLogonAnimation /t REG_DWORD /d 0 /f
reg add HKLM\SYSTEM\CurrentControlSet\Control\BitLocker /v PreventDeviceEncryption /t REG_DWORD /d 1 /f
reg add "HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Schedule\Maintenance" /v MaintenanceDisabled /t REG_DWORD /d 1 /f
exit /b 0

:logon
mkdir C:\t70
for /f %%x in ('powershell -NoProfile -Command "(Get-Volume -FileSystemLabel T70X).DriveLetter"') do set "x=%%x:"
(
rem --- boot: test-signed drivers, no repair environment, a list of loaded drivers
bcdedit /set {current} testsigning on
bcdedit /set {current} recoveryenabled no
bcdedit /set {current} bootstatuspolicy ignoreallfailures
bcdedit /set {current} bootlog yes
bcdedit /timeout 0
reagentc /disable
rem --- crashes: stay on the stop screen with its four values, small dump, room for a full one
reg add HKLM\SYSTEM\CurrentControlSet\Control\CrashControl /v AutoReboot /t REG_DWORD /d 0 /f
reg add HKLM\SYSTEM\CurrentControlSet\Control\CrashControl /v CrashDumpEnabled /t REG_DWORD /d 3 /f
reg add HKLM\SYSTEM\CurrentControlSet\Control\CrashControl /v AlwaysKeepMemoryDump /t REG_DWORD /d 1 /f
reg add HKLM\SYSTEM\CurrentControlSet\Control\CrashControl /v DisplayParameters /t REG_DWORD /d 1 /f
reg add "HKLM\SYSTEM\CurrentControlSet\Control\Session Manager\Memory Management" /v PagingFiles /t REG_MULTI_SZ /d "C:\pagefile.sys 5120 5120" /f
reg add "HKLM\SOFTWARE\Microsoft\Windows\Windows Error Reporting" /v DontShowUI /t REG_DWORD /d 1 /f
rem --- the clock chip runs on UTC, as the set's Install.cmd sets it on the tablet
reg add HKLM\SYSTEM\CurrentControlSet\Control\TimeZoneInformation /v RealTimeIsUniversal /t REG_DWORD /d 1 /f
rem --- power and sign-in: the screen stays on, the throwaway account signs in by itself
powercfg /x monitor-timeout-ac 0
powercfg /x monitor-timeout-dc 0
powercfg /x standby-timeout-ac 0
powercfg /x standby-timeout-dc 0
powercfg /x hibernate-timeout-ac 0
powercfg /x hibernate-timeout-dc 0
reg add "HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Winlogon" /v AutoAdminLogon /t REG_SZ /d 1 /f
reg add "HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Winlogon" /v DefaultUserName /t REG_SZ /d Administrator /f
reg add "HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Winlogon" /v DefaultPassword /t REG_SZ /d T70vm-throwaway /f
reg delete "HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Winlogon" /v AutoLogonCount /f
net accounts /maxpwage:unlimited
rem --- background work: no scheduled scans, and Defender (it guards its own switches) scans no file of these volumes
powershell -NoProfile -Command "Add-MpPreference -ExclusionPath 'C:\','%x%\'; Get-MpPreference | Format-List ExclusionPath; Get-MpComputerStatus | Format-List AMServiceEnabled,RealTimeProtectionEnabled,IsTamperProtected"
for %%t in ("\Microsoft\Windows\Defrag\ScheduledDefrag" "\Microsoft\Windows\Windows Defender\Windows Defender Scheduled Scan" "\Microsoft\Windows\SystemRestore\SR" "\Microsoft\Windows\UpdateOrchestrator\Schedule Scan" "\Microsoft\Windows\Application Experience\Microsoft Compatibility Appraiser" "\Microsoft\Windows\Maintenance\WinSAT" "\Microsoft\Windows\DiskCleanup\SilentCleanup") do schtasks /change /tn %%t /disable
rem --- the agent: at every start, as SYSTEM, run what the exchange volume holds
copy /y "%~dp0agent.cmd" C:\t70\agent.cmd
schtasks /create /f /tn t70agent /sc onstart /ru SYSTEM /rl highest /tr C:\t70\agent.cmd
rem schtasks makes tasks that neither start nor go on under battery power, which is what the tablet runs on without a charger
powershell -NoProfile -Command "Set-ScheduledTask t70agent -Settings (New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries)"
rem --- what was built
ver
bcdedit /enum {current}
powercfg /a
sc query wuauserv
pnputil /enum-devices /problem
echo done
) > C:\t70\base.log 2>&1
mkdir %x%\t70\out
copy /y C:\t70\base.log %x%\t70\out\base.log
shutdown /s /t 5
