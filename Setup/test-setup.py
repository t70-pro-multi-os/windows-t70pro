#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Host checks only: the order of steps in the Setup scripts, the BCD editor
# against a hive Windows wrote, and the kit builder. DISM and Windows Setup
# themselves run in the virtual-PC test, not here.
import hashlib
import importlib.util
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
setup = (HERE / 'WoaSetup.cmd').read_text()
service = (HERE / 'ServiceSetupImage.cmd').read_text()
apps_cmd = (HERE / 'WoaApps.cmd').read_text()


def before(a, b, text):
    assert text.index(a) < text.index(b), (a, b)


def section(text, label, following):
    return text[text.index(f'\n:{label}\n'):text.index(f'\n:{following}\n')]


# winpeshl.ini runs the script around Setup and nothing else.
assert (HERE / 'winpeshl.ini').read_text().split() == \
    ['[LaunchApps]', '%SYSTEMROOT%\\System32\\cmd.exe,', '/c', '%SYSTEMDRIVE%\\WOA\\WoaSetup.cmd']

# WoaSetup.cmd loads no driver and waits for nothing before Setup: Plug and
# Play started the drivers from the image's driver store as Windows PE booted.
main = setup[:setup.index('\n:NotInstalled\n')]
for banned in ('drvload', 'pnputil.exe /add-driver', 'ping.exe', 'for /l', 'LabConfig'):
    assert banned not in setup.lower() if banned.islower() else banned not in setup, banned
# The one registry value added after Setup: the hardware clock keeps UTC.
clock = section(setup, 'UtcClock', 'UsbBootProfile')
assert setup.lower().count('reg.exe add') == 1 and clock.count('reg.exe add') == 1
assert ('reg.exe add "HKLM\\WOASYS\\ControlSet00%controlSet%\\Control\\TimeZoneInformation" '
        '/v RealTimeIsUniversal /t REG_DWORD /d 1') in clock
before('reg.exe load HKLM\\WOASYS "%target%\\Windows\\System32\\config\\SYSTEM"',
       'reg.exe query HKLM\\WOASYS\\Select /v Current', clock)
before('reg.exe add', 'reg.exe unload HKLM\\WOASYS', clock)
assert 'goto :Stop' not in clock and clock.count('exit /b 0') == 2
assert setup.count('wpeinit.exe') == 1 and setup.count('/noreboot') == 1
before('wpeinit.exe', 'start "" /wait "%SystemDrive%\\sources\\setup.exe" /noreboot', main)
# Records and Setup's logs go to the stick whatever Setup did; nothing is
# changed unless Setup says it installed.
before('/noreboot', 'set "setupResult=%errorlevel%"', main)
before('set "setupResult=%errorlevel%"', 'call :SaveRecords', main)
before('call :SaveRecords', 'if not "%setupResult%"=="0" goto :NotInstalled', main)
before('if not "%setupResult%"=="0" goto :NotInstalled', 'call :MountEsp', main)
# The new Windows: test signing, drivers, certificates, then the restart.
before('call :FindTarget', 'testsigning on', main)
before('testsigning on', '/Add-Driver /Driver:"%WOA%\\Drivers" /Recurse', main)
before('/Recurse', 'call :VerifyDrivers', main)
before('call :VerifyDrivers', 'if errorlevel 1 goto :Stop\ncall :Log "driver certificates', main)
before('call :VerifyDrivers', 'reg.exe load HKLM\\WOAOS', main)
before('reg.exe import "%WOA%\\trust-os.reg"', 'reg.exe unload HKLM\\WOAOS', main)
before('reg.exe unload HKLM\\WOAOS', 'wpeutil.exe reboot', main)
before('reg.exe unload HKLM\\WOAOS', 'call :UtcClock', main)
before('call :UtcClock', 'wpeutil.exe reboot', main)
assert setup.count('wpeutil.exe reboot') == 1
# The kit's programs, after the drivers and the clock: copied to Program
# Files, registered by the new Windows once Setup ends; never fatal.
before('call :UtcClock', 'call :Apps', main)
before('call :Apps', 'wpeutil.exe reboot', main)
apps = setup[setup.index('\n:Apps\n'):setup.index('\n:CopyApp\n')]
copy_app = setup[setup.index('\n:CopyApp\n'):]
for text in (apps, copy_app):
    assert 'goto :Stop' not in text and 'exit /b 1' not in text and 'call :Fail' not in text
assert apps.index('if not exist "%WOA%\\apps.txt" exit /b 0') < apps.index('call :CopyApp "%%A"')
assert 'xcopy.exe "%WOA%\\Apps\\%~1" "%target%\\Program Files\\%~1\\"' in copy_app
before('if not defined appsCopied exit /b 0', '"%appScripts%\\WoaApps.txt"', apps)
before('"%appScripts%\\WoaApps.txt"', '"%appScripts%\\WoaApps.cmd"', apps)
before('"%appScripts%\\WoaApps.cmd"', '"%appScripts%\\SetupComplete.cmd"', apps)
# SetupComplete.cmd is appended to, never replaced.
assert apps.count('"%appScripts%\\SetupComplete.cmd"') == 1
assert '>>"%appScripts%\\SetupComplete.cmd" echo call "%%WINDIR%%\\Setup\\Scripts\\WoaApps.cmd"' in apps
# WoaApps.cmd, as SYSTEM on the new Windows: each listed program registers
# itself from Program Files; a failure is logged, never fatal.
assert 'in ("%HERE%WoaApps.txt")' in apps_cmd
assert 'set "exe=%ProgramFiles%\\%~1\\%~1.exe"' in apps_cmd
assert 'start "" /wait "%exe%" /register /quiet' in apps_cmd and 'exit /b 1' not in apps_cmd
# The successful path inventories once; only missing exact pairs are retried.
verify = section(setup, 'VerifyDrivers', 'ReadDriverInventory')
before('call :ReadDriverInventory', 'call :RetryMissing "%%P" "%%Q"', verify)
before('if not defined retried exit /b 0', 'call :ReportMissing "%%P" "%%Q" "%%R"', verify)
assert verify.count('call :ReadDriverInventory') == 2
assert verify.count('if errorlevel 1 goto :AddRequiredWithoutInventory') == 2
before('if defined missingRequired', 'exit /b 1', verify)
inventory = section(setup, 'ReadDriverInventory', 'RecordDriverVersion')
assert '/Get-Drivers /Format:List' in inventory and 'if not "%errorlevel%"=="0"' in inventory
for field in ('Published Name ', 'Original File Name ', 'Version '):
    assert f'"{field}"' in inventory
record = section(setup, 'RecordDriverVersion', 'RetryMissing')
assert 'if /i "%listedInf%"=="%%~nxP" if "%~1"=="%%Q"' in record
retry = section(setup, 'RetryMissing', 'ReportMissing')
before('if defined MtkDriver_%~nx1_%~2 exit /b 0', 'call :AddOne "%~1"', retry)
missing = section(setup, 'ReportMissing', 'AddRequiredWithoutInventory')
assert 'if /i "%~3"=="required" set "missingRequired=1"' in missing
fallback = section(setup, 'AddRequiredWithoutInventory', 'AddOne')
assert '"%WOA%\\winpe.txt"' in fallback and 'Optional driver presence is unverified' in fallback
assert 'in ("%driverVersions%") do if /i "%%R"=="required"' in fallback
assert 'call :AddOne "%%P"' in fallback
assert 'if errorlevel 1 set "addFailed=1"' in fallback
one = section(setup, 'AddOne', 'MountEsp')
assert '/Driver:"%WOA%\\Drivers\\%~1"' in one and '/Recurse' not in one
before('if not "%errorlevel%"=="0"', 'call :Log "DISM could not add %~1"', one)
before('call :Log "DISM could not add %~1"', 'exit /b 1', one)
records = section(setup, 'SaveRecords', 'VerifyDrivers')
for x in ('Services\\MtkSd /v MtkSdEntry', 'Services\\MtkSd /v MtkSdSlots', 'Services\\MtkSd /v MtkSlotInit',
          'Services\\MtkSd /v MtkSlot', 'Services\\MtkSd /v MtkSdIo', 'Services\\MtkUfs\\Parameters\\Device',
          'Services\\MtkUsb\\Parameters\\Diag', '/enum-devices /problem', '/class DiskDrive /connected', '"%stick%\\WOA-records.txt"',
          '%SystemDrive%\\Windows\\Panther', '%SystemDrive%\\$Windows.~bt\\Sources\\Panther'):
    assert x in records, x
assert records.count('>>"%stick%\\WOA-records.txt"') == 1, 'one write to the stick'
# The ESP: Setup's letter first, never the stick or X:, then mountvol /S.
esp = section(setup, 'MountEsp', 'EspLetter') + section(setup, 'EspLetter', 'PickLetter')
before('call :EspLetter', 'mountvol.exe %ESP% /S', esp)
assert 'if /i "%~1"=="%SystemDrive%" exit /b 0' in esp and 'if /i "%~1"=="%stick%" exit /b 0' in esp

# ServiceSetupImage.cmd: image 2 only; every winpe.txt package with DISM;
# the image trusts the certificates; Setup's checks and stop parameters;
# \WOA and winpeshl.ini; saved only when everything worked.
assert '/Mount-Image /ImageFile:"%WIM%" /Index:2 ' in service and '/Index:1' not in service
before('/Mount-Image', 'in ("%PAYLOAD%\\winpe.txt")', service)
driver = section(service, 'AddDriver', 'SystemSettings')
assert '/Add-Driver /Driver:"%PAYLOAD%\\Drivers\\%~1" /ForceUnsigned' in driver and '/Recurse' not in driver
before('in ("%PAYLOAD%\\winpe.txt")', 'reg.exe load HKLM\\WOAOS "%MOUNT%\\Windows\\System32\\config\\SOFTWARE"', service)
before('reg.exe import "%PAYLOAD%\\trust-os.reg"', 'reg.exe unload HKLM\\WOAOS', service)
settings = section(service, 'SystemSettings', 'Log')
assert 'HKLM\\WOASYS\\Setup\\LabConfig /v Bypass%%CCheck' in settings
assert all(c in settings for c in ('TPM', 'SecureBoot', 'CPU', 'RAM', 'Storage'))
assert '"%CS%\\Control\\CrashControl" /v DisplayParameters /t REG_DWORD /d 0' in settings
assert 'CrashDumpEnabled' not in settings
assert '"%CS%\\Control\\TimeZoneInformation" /v RealTimeIsUniversal /t REG_DWORD /d 1' in settings
assert 'set "CS=HKLM\\WOASYS\\ControlSet00%controlSet%"' in settings
before('reg.exe query HKLM\\WOASYS\\Select /v Current', 'call :SystemSettings', service)
for x in ('WoaSetup.cmd', 'trust-os.reg', 'winpe.txt', 'driver-versions.txt'):
    assert f'"%PAYLOAD%\\{x}" "%MOUNT%\\WOA\\{x}"' in service, x
assert '"%PAYLOAD%\\winpeshl.ini" "%MOUNT%\\Windows\\System32\\winpeshl.ini"' in service
add_apps = section(service, 'AddApps', 'SystemSettings')
before('xcopy.exe "%PAYLOAD%\\Drivers"', 'if exist "%PAYLOAD%\\apps.txt" (\n    call :AddApps\n    if errorlevel 1 exit /b 1', service)
before('call :AddApps', '/Unmount-Image /MountDir:"%MOUNT%" /Commit', service)
for x in ('apps.txt', 'WoaApps.cmd'):
    assert f'"%PAYLOAD%\\{x}" "%MOUNT%\\WOA\\{x}"' in add_apps, x
assert 'xcopy.exe "%PAYLOAD%\\Apps" "%MOUNT%\\WOA\\Apps\\"' in add_apps
assert service.count('/Commit') == 1 and 'echo COMPLETE' in service
before('/Unmount-Image /MountDir:"%MOUNT%" /Commit', 'echo COMPLETE', service)
fail = service[service.index('\n:Fail\n'):]
assert '/Unmount-Image /MountDir:"%MOUNT%" /Discard' in fail and 'echo FAILED' in fail
# Every failure path stops the script.
for line in service.splitlines():
    if 'call :Fail' in line and not line.strip().startswith('call :Fail'):
        assert '(call :Fail' in line and line.rstrip().endswith('& exit /b 1)'), line


# DISM exits with an HRESULT, negative on failure, which "if errorlevel 1"
# takes for success: every DISM call that can fail the run is compared with 0.
for name, text in (('WoaSetup.cmd', setup), ('ServiceSetupImage.cmd', service)):
    lines = text.splitlines()
    for i, line in enumerate(lines):
        if line.lstrip().startswith('dism.exe') and '/Get-Drivers' not in line and '/Discard' not in line:
            assert lines[i + 1].lstrip().startswith('if not "%errorlevel%"=="0"'), (name, line)

# WoaUpdate uses a single Windows driver set, never a sequence of live
# restarts. The legacy removal step may only delete unused packages.
update = (HERE / 'WoaUpdate' / 'Install.cmd').read_text(encoding='utf-8')
update_head, update_body = update.split('#__T70_PS_START__', 1)
remove = (HERE / 'WoaUpdate' / 'Remove-Old.ps1').read_text()
stage = (HERE / 'WoaUpdate' / 'Stage-Set.ps1').read_text(encoding='utf-8-sig')
assert '!' not in update_head and 'EnableDelayedExpansion' not in update_head
assert 'set "T70_ROOT=%~dp0"' in update_head and 'DisableDelayedExpansion' in update_head
assert 'Start-T70Admin.ps1' not in update and 'Stage-Set.ps1' not in update
assert 'set "RC=%errorlevel%"' in update_head and 'exit /b %RC%' in update_head
repair_start = stage.index('function Repair-RadioBindings')
repair_end = stage.index('function Load-SetApi', repair_start)
repair = stage[repair_start:repair_end]
stage_only = stage[:repair_start] + stage[repair_end:]
for text in (update_head, stage_only, remove):
    for option in ('/install', '/uninstall', '/restart-device', '/reboot'):
        assert option not in text.lower(), option
# Only the explicit radio recovery path can request live binding, and it
# does so for present Code 28 devices using Windows driver ranking.
assert '"/repair-radios" set "T70_MODE=RepairRadios"' in update_head
# An unattended run waits for no key.
assert 'pause' not in update_head and 'set "T70_WAIT=1"' in update_head
assert all(f'if /i "%~{n}"=="/quiet" set "T70_WAIT=0"' in update_head for n in (1, 2))
assert stage.count('Repair-RadioBindings $infs $flat $sys') == 1
before('certutil.exe', 'Repair-RadioBindings $infs $flat $sys', stage)
assert "if ($RepairRadios) {\n            Repair-RadioBindings" in stage
assert "HardwareId='ACPI\\HANA67B0'; Service='MtkWlan'; Inf='MtkWlan.inf'" in repair
assert "HardwareId='ACPI\\HANA67B8'; Service='MtkMdm'; Inf='MtkMdm.inf'" in repair
assert 'Present = TRUE AND PNPDeviceID LIKE' in stage
before('$devices.Count -ne 1', 'pnputil.exe', repair)
before('$problem -ne 28', 'pnputil.exe', repair)
assert '/add-driver $infPath /install' in repair
assert all(option not in repair.lower() for option in ('/force', '/remove-device', '/restart-device', '/reboot'))
assert '$after[0].ConfigManagerErrorCode -eq 0' in repair and '$after[0].Service -eq $target.Service' in repair
# A held display package is omitted from the restart set without staging it
# separately into Windows' Driver Store. Only the radio repair path above
# may call /add-driver.
update_repair_start = update_body.index('function Repair-RadioBindings')
update_repair_end = update_body.index('function Test-StoreCertificate', update_repair_start)
update_only = update_head + update_body[:update_repair_start] + update_body[update_repair_end:]
assert '/add-driver' not in update_only.lower() and '/add-driver' not in remove.lower()
assert '/add-driver' not in stage_only.lower()
before('Mali 업데이트를 설치 예약에서 제외함', '[IO.File]::Delete', stage)
assert 'const uint DIIRFLAG_INSTALL_AS_SET = 0x40;' in stage
assert stage.count('DiInstallDriverW(IntPtr.Zero, path, DIIRFLAG_INSTALL_AS_SET, out reboot)') == 1
assert stage.count('[T70DriverSet]::Stage($flat, [ref]$reboot)') == 1
assert 'Marshal.GetLastWin32Error()' in stage and 'if ($code -ne 0)' in stage
# Check-Files copies each driver file into the new $flat folder in the pass
# that hashes it, so the bytes checked are the bytes staged; a mismatch
# throws before certutil and staging, and finally removes $flat.
assert '(Copy-Hashed $path $target) -ne $digest' in stage
assert "[Guid]::NewGuid().ToString('N')" in stage
before('$packages = @(Check-Files $flat)', 'certutil.exe', stage)
before('certutil.exe', '::Stage($flat', stage)
assert not any("PSScriptRoot 'Remove-Old.ps1'" in line for line in stage.splitlines())
assert '/enum-devices' not in stage.lower()
# The version check only reads the driver store, and runs before any change.
assert stage.count('Get-WindowsDriver -Online') == 1
before('Get-WindowsDriver -Online', 'Compare-DriverVer $ver $have', stage)
before('Check-Versions $infs $setName', 'certutil.exe', stage)
# Boot tracing is opt-in. Install ends only a leftover one-shot watchdog trace
# (Enable-T70Watchdog.cmd) through Disable-T70Debug.ps1 and says so; any other
# boot trace stays and is only mentioned.
assert 'Debug' not in update
watch = stage[stage.index('function Stop-WatchdogTrace'):stage.index('function Set-DumpCount')]
assert "OpenSubKey('SYSTEM\\CurrentControlSet\\Control\\WMI\\GlobalLogger')" in watch
before("-notlike '*\\T70Pro-Watchdog.etl'", "'Disable-T70Debug.ps1'", watch)
assert 'Disable-T70Debug.cmd로 끌 수 있습니다' in watch and 'SetValue(' not in watch
assert '-File "%~dp0Start-T70Admin.ps1" -Tool Enable-T70Debug -WaitForKey\n' in (HERE / 'WoaUpdate/Enable-T70Debug.cmd').read_text()
# Enabling starts from the saved original values, so no mode leaves flags behind.
enable = (HERE / 'WoaUpdate/Enable-T70Debug.ps1').read_text()
before("'Disable-T70Debug.ps1')", '$Snapshot = [pscustomobject]', enable)
before('$Snapshot = [pscustomobject]', "SetValue('EnableKernelFlags'", enable)
display_state = stage[stage.index('function Get-DisplayState'):stage.index('function Open-GpuParameters')]
assert 'Get-CimInstance' not in display_state and 'Get-PnpDevice' in display_state
assert r'SYSTEM\CurrentControlSet\Enum\ACPI\HANA678E' in stage
assert 'Get-PnpDevice -InstanceId $id -PresentOnly' in stage
assert 'Get-PnpDeviceProperty -InstanceId $device.InstanceId' in stage
# A GPU without a driver is free for the set; a bound one whose INF is unknown is not.
before("$service -eq 'MtkDisplay') { continue }", '현재 HANA678E 바인딩을 확인하지 못했습니다.', display_state)
before('::Stage($flat', 'Remove-Item -LiteralPath $flat', stage)
assert 'finally {' in stage and 'if ($LASTEXITCODE -ne 0)' in stage
# The copy never overwrites, and its digest is taken from the bytes written.
assert 'New-Object IO.FileStream($Target, [IO.FileMode]::CreateNew)' in stage
assert '$copy.Write($buffer, 0, $count)' in stage
assert 'if ($names.ContainsKey($entry.Name))' in stage
assert 'if ($VerifyOnly)' in stage and 'exit $result' in stage
assert 'RealTimeIsUniversal' in stage
# The trial of a new graphics driver is on the disk before Windows takes the
# set; only Confirm-Graphics.cmd ends it (test-stage-set.py runs the rules).
select = stage[stage.index('function Select-Graphics'):stage.index('function Confirm-Graphics')]
before('if ($display.Conflict) { throw', 'Initialize-GpuTrial (-not $display.Bound -or $display.Order -gt 0)', select)
before('$infs = @(Select-Graphics $packages $infs $flat)', '::Stage($flat', stage)
trial = stage[stage.index('function Set-GpuTrial'):stage.index('function Initialize-GpuTrial')]
assert '$key.Flush()' in trial and trial.count('DeleteValue(') == stage.count('DeleteValue(') == 1
# Besides the GPU trial, the only registry write keeps 50 minidumps; the kind
# of dump is not changed and the log gives the way back.
dumps = stage[stage.index('function Set-DumpCount'):stage.index('function Save-Registry')]
assert "SetValue('MinidumpsCount', 50, " in dumps and 'reg delete' in dumps and 'reg add' in dumps
assert 'Mt6789GuardOverride' not in trial and stage.count('SetValue(') == 2
assert trial.count('SetValue(') == dumps.count('SetValue(') == 1
assert stage.count('Set-GpuTrial @{}') == 1 and 'Set-GpuTrial @{}' in stage[stage.index('function Confirm-Graphics'):]
assert '"/confirm-graphics" set "T70_MODE=ConfirmGraphics"' in update_head
assert (HERE / 'WoaUpdate/Confirm-Graphics.cmd').read_text().endswith('\n"%~dp0Install.cmd" /confirm-graphics\n')

# The opt-in display fallback targets only the recorded GPU instance and its
# undo is limited to a disable made by the helper.
basic = (HERE / 'WoaUpdate/Set-T70Display.ps1').read_text()
basic_cmd = (HERE / 'WoaUpdate/Use-BasicDisplay.cmd').read_text()
restore_cmd = (HERE / 'WoaUpdate/Restore-T70Gpu.cmd').read_text()
assert "$GpuInstanceId = 'ACPI\\HANA678E\\0'" in basic
assert "$GpuClassGuid = '{4d36e968-e325-11ce-bfc1-08002be10318}'" in basic
assert "$BasicInstanceId = 'ROOT\\BasicDisplay\\0000'" in basic
assert "$BasicClassGuid = '{4d36e97d-e325-11ce-bfc1-08002be10318}'" in basic
assert "$DeviceClassGuid = [guid]$Properties['DEVPKEY_Device_ClassGuid']" in basic
assert "$DeviceService = [string]$Properties['DEVPKEY_Device_Service']" in basic
assert 'ConfigManagerErrorCode' in basic
assert 'ProblemCode -ne 22' in basic and 'ProblemCode -ne 0' in basic
assert 'MarkerPath' in basic and '/disable-device $GpuInstanceId' in basic
assert '-PresentOnly' in basic
assert '/enable-device $GpuInstanceId' in basic
assert '$ExitCode -notin @(0, 3010)' in basic
assert "After restart, run Restore-T70Gpu.cmd again to verify and clear the saved state." in basic
assert basic.count('Restart Windows') == 2
assert '-Mode Basic' in basic_cmd and '-Mode Restore' in restore_cmd
assert '/reboot' not in basic.lower() and 'bcdedit' not in basic.lower()
assert (HERE / 'test-display-fallback.ps1').is_file()
assert (HERE / 'WoaUpdate/README.md').read_text().count('Use-BasicDisplay.cmd') >= 1

assert '$d.Driver -in $bound' in remove and '/force' not in remove.lower()
# Remove-Old.ps1 exits 1 on a delete that fails (0 and 3010 are success),
# and on a list or driver store it cannot read.
assert "$ErrorActionPreference = 'Stop'" in remove
reading = remove[remove.index('try {'):remove.index('foreach ($d in $drivers)')]
assert 'Get-Content -LiteralPath $ListFile' in reading and 'Get-WindowsDriver -Online' in reading
assert reading.index('} catch {') < reading.index('exit 1')
delete = remove[remove.index('& pnputil.exe /delete-driver'):]
assert delete.splitlines()[1].strip() == '$rc = $LASTEXITCODE'
assert 'if ($rc -ne 0 -and $rc -ne 3010) {' in delete and '$failed = $true' in delete
assert remove.rstrip().endswith('if ($failed) { exit 1 }\nexit 0')

spec = importlib.util.spec_from_file_location('reghive', HERE / 'reghive.py')
reghive = importlib.util.module_from_spec(spec)
spec.loader.exec_module(reghive)
mk = importlib.util.spec_from_file_location('make_kit', HERE / 'make-kit.py')
make_kit = importlib.util.module_from_spec(mk)
mk.loader.exec_module(make_kit)

# The lh hash is the one Windows writes.
assert reghive._lh_hash('16000049') == (((((((ord('1') * 37 + ord('6')) * 37 + ord('0')) * 37 + ord('0')) * 37
                                          + ord('0')) * 37 + ord('0')) * 37 + ord('4')) * 37 + ord('9')) & 0xFFFFFFFF

# A BCD given on the command line (the official ISO's efi/microsoft/boot/bcd):
# the edit adds exactly the key Windows' own bcdedit adds, nothing else.
if len(sys.argv) > 1:
    original = Path(sys.argv[1]).read_bytes()
    data, guid, state = reghive.bcd_testsigning(original)
    assert state == 'created' and guid == '{7619dcc9-fafe-11d9-b411-000476eba25f}'
    assert reghive.bcd_testsigning(data)[2] == 'unchanged'

    def tree(h, k, path=''):
        out = {(path, v['name']): (v['type'], v['data']) for v in h.values(k)}
        for s in h.subkeys(k):
            out.update(tree(h, s, path + '\\' + s['name']))
        return out
    a, b = reghive.Hive(data), reghive.Hive(original)
    ta, tb = tree(a, a.key(a.root)), tree(b, b.key(b.root))
    added = {k: ta[k] for k in ta.keys() - tb.keys()}
    assert added == {(f'\\Objects\\{guid}\\Elements\\16000049', 'Element'): (3, b'\x01')}, added
    assert not (tb.keys() - ta.keys()) and all(ta[k] == tb[k] for k in tb)
    new = a.open(f'Objects\\{guid}\\Elements\\16000049')
    assert (new['flags'], new['nval'], new['maxvname'], new['maxvdata']) == (0x20, 1, 14, 1)
    names = [s['name'] for s in a.subkeys(a.open(f'Objects\\{guid}\\Elements'))]
    assert names == sorted(names, key=str.upper)

# The certificate blob is the SHA-1 and DER properties Windows stores.
with tempfile.TemporaryDirectory() as tmp:
    key = Path(tmp) / 'k.pem'
    subprocess.run(['openssl', 'req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-keyout', str(key),
                    '-subj', '/CN=Test Root', '-days', '1', '-outform', 'DER', '-out', str(Path(tmp) / 'r.cer')],
                   check=True, capture_output=True)
    der = (Path(tmp) / 'r.cer').read_bytes()
issuer, subject = make_kit.cert_names(der)
assert issuer == subject
blob = make_kit.store_blob(der)
assert blob[:12] == struct.pack('<III', 3, 1, 20) and blob[12:32] == hashlib.sha1(der).digest()
assert blob[32:44] == struct.pack('<III', 0x20, 1, len(der)) and blob[44:] == der
reg = make_kit.reg_file('HKEY_LOCAL_MACHINE\\SOFTWARE', [('ROOT', der)]).decode('utf-16')
assert reg.startswith('Windows Registry Editor Version 5.00\r\n')
hexes = ''.join(c for c in reg.split('"Blob"=hex:')[1] if c in '0123456789abcdef')
assert bytes.fromhex(hexes) == blob
# The Setup image's driver store: the WINPE packages, USB first, each
# extension package just before its base package; other packages (and an
# extension whose base is not in Windows PE) only go to the new Windows.
with tempfile.TemporaryDirectory() as tmp:
    src = Path(tmp)
    def pkg(name, ids, extension=False):
        (src / name).mkdir()
        cls = 'Class=Extension\r\nExtensionId={00000000-0000-0000-0000-000000000001}' if extension else 'Class=SCSIAdapter'
        models = ''.join(f'%D%=Install,{i}\r\n' for i in ids)
        (src / name / f'{name}.inf').write_bytes(
            (f'[Version]\r\nSignature="$WINDOWS NT$"\r\n{cls}\r\nDriverVer=12/06/2026,00.2.03.0\r\n[Manufacturer]\r\n'
             f'%P%=Models,NTarm64.10.0...26100\r\n[Models.NTarm64.10.0...26100]\r\n{models}').encode('utf-16'))
    for n, ids in (('MtkGpio', ['ACPI\\HANA6781']), ('MtkI2c', ['ACPI\\HANA6782']),
                   ('MtkUfs', ['ACPI\\HANA678B']), ('MtkSd', ['ACPI\\HANA678C']),
                   ('MtkUsb', ['ACPI\\HANA67AC']), ('HimaxTouch', ['ACPI\\HANA67A1'])):  # Synthetic HID distinct from SNS0 HANA67A0.
        pkg(n, ids)
    pkg('MtkUfsPower', ['ACPI\\hana678b'], extension=True)
    pkg('MtkAudio', ['ACPI\\HANA67AD'])                    # new Windows only
    pkg('MtkAudioExt', ['ACPI\\HANA67AD'], extension=True)  # its base is not in Windows PE
    packages = {d.name: f'{d.name}.inf' for d in src.iterdir()}
    order = make_kit.winpe_packages(src, packages, require_battery=False)
    assert order == ['MtkUsb', 'MtkUfsPower', 'MtkUfs', 'MtkGpio', 'MtkI2c', 'MtkSd', 'HimaxTouch'], order
    manifest = make_kit.driver_versions(src, packages, order).decode('ascii').splitlines()
    assert manifest[1:] == [
        f'{n}\\{packages[n]}|0.2.3.0|{"required" if n in order else "optional"}'
        for n in order + ['MtkAudio', 'MtkAudioExt']]
    for invalid in ({**packages, 'bad folder': 'X.inf'},
                    {**packages, 'mtkusb': 'Another.inf'},
                    {**packages, 'Another': 'MTKUSB.inf'}):
        try:
            make_kit.driver_versions(src, invalid, order)
            raise AssertionError('invalid or ambiguous package names must be refused')
        except SystemExit:
            pass
    pkg('MtkBattery', ['ACPI\\HANA67AE'])
    packages['MtkBattery'] = 'MtkBattery.inf'
    gpio_inf = src / "MtkGpio" / packages["MtkGpio"]
    original_gpio = gpio_inf.read_text(encoding="utf-16")
    without_sd = {name: inf for name, inf in packages.items() if name != "MtkSd"}
    for start, flags, acceptable in (("3", "0x80", True), ("3", "0x88", False),
                                     ("3", "0136", False), ("0", "0x80", False),
                                     ("%Demand%", "%WinPE%", True), ("%Demand%", "%SdAndWinPE%", False)):
        gpio_inf.write_text(
            original_gpio + "\n[Install.NT.Services]\nAddService=%GpioName%,0x2,%GpioSection%\n"
            f"[GpioService]\nStartType={start}\nBootFlags={flags}\n"
            "[Strings]\nGpioName=MtkGpio\nGpioSection=GpioService\n"
            "Demand=3\nWinPE=0x80\nSdAndWinPE=0x88\n", encoding="utf-16")
        try:
            make_kit.check_sd_boot_gpio(src, packages)
        except SystemExit as error:
            assert not acceptable and "GPIOClx0101 is demand-start" in str(error), error
        else:
            assert acceptable, (start, flags)
        make_kit.check_sd_boot_gpio(src, without_sd)
    gpio_inf.write_text(original_gpio, encoding="utf-16")
    charger_order = make_kit.winpe_packages(src, packages)
    assert charger_order == [
        'MtkGpio', 'MtkI2c', 'MtkBattery', 'MtkUsb', 'MtkUfsPower', 'MtkUfs', 'MtkSd', 'HimaxTouch',
    ], charger_order
    for omitted in ('MtkBattery', 'MtkGpio', 'MtkI2c', 'MtkUsb'):
        incomplete = {name: inf for name, inf in packages.items() if name != omitted}
        try:
            make_kit.winpe_packages(src, incomplete)
            raise AssertionError(f'accepted WinPE BAT0 without {omitted}')
        except SystemExit as error:
            assert f'WinPE BAT0 requires base driver packages for {omitted}' in str(error), error
    battery_inf = src / 'MtkBattery' / packages['MtkBattery']
    battery_inf_text = battery_inf.read_text(encoding='utf-16')
    for old, replacement, diagnostic in (
        ('HANA67AE', 'HANA67A1', r'requires MtkBattery to match ACPI\HANA67AE'),
        ('Class=SCSIAdapter', 'Class=Extension', 'requires base driver packages for MtkBattery'),
    ):
        battery_inf.write_text(battery_inf_text.replace(old, replacement), encoding='utf-16')
        try:
            make_kit.winpe_packages(src, packages)
            raise AssertionError(f'accepted WinPE battery INF with {replacement}')
        except SystemExit as error:
            assert diagnostic in str(error), error
    battery_inf.write_text(battery_inf_text, encoding='utf-16')
    pkg('MtkSensors', [r'ACPI\HANA67A0'])
    packages['MtkSensors'] = 'MtkSensors.inf'
    sensor_inf = src / 'MtkSensors' / packages['MtkSensors']
    sensor_inf.write_text(sensor_inf.read_text(encoding='utf-16').replace('00.2.03.0', '0.2.4.2'),
                          encoding='utf-16')
    sensor_dll = bytearray(70)
    sensor_dll[:2] = b'MZ'
    struct.pack_into('<I', sensor_dll, 0x3c, 64)
    sensor_dll[64:] = b'PE\0\0\x64\xaa'
    (src / 'MtkSensors' / 'MtkSensors.dll').write_bytes(sensor_dll)
    pkg('MtkPmicWake', [r'ACPI\HANA67C9'])
    packages['MtkPmicWake'] = 'MtkPmicWake.inf'
    wake_inf = src / 'MtkPmicWake' / packages['MtkPmicWake']
    wake_inf.write_text(wake_inf.read_text(encoding='utf-16').replace('00.2.03.0', '0.1.0.0'),
                        encoding='utf-16')
    wake_sys = src / 'MtkPmicWake' / 'MtkPmicWake.sys'
    wake_sys.write_bytes(sensor_dll)
    paired_ids = {value[5:] for name, inf in packages.items()
                  for value in make_kit.hardware_ids(src / name / inf)}

    battery_contract = {'MtkBattery': '0.1.5.4', 'MtkUsb': '0.3.11.4', 'MtkGpio': '0.1.7.2'}
    for name, version in battery_contract.items():
        inf = src / name / packages[name]
        inf.write_text(inf.read_text(encoding='utf-16').replace('00.2.03.0', version), encoding='utf-16')
    make_kit.paired_driver_report(src, packages, paired_ids)

    # AML markers identify the devices and resources in their own tables.
    rtc_hid = b'RTC0\x08_HID\x0dACPI000E\0'
    calendar_aml = rtc_hid + b'\x08_GCP\x0a\x04'
    timer_aml = rtc_hid + b'RTMR_STV_CWS'
    calendar_features = make_kit.peripheral_features('T70RTC', calendar_aml)
    timer_features = make_kit.peripheral_features('T70RTC', timer_aml)
    assert calendar_features == {'rtc_calendar'}
    assert timer_features == {'rtc_timer'}
    assert make_kit.peripheral_features('DSDT', timer_aml) == set()
    pmic_aml = b'PWK0\x08_HID\x0dHANA67C9\0'
    pmic_features = make_kit.peripheral_features('T70PWK', pmic_aml)
    assert pmic_features == {'pmic_wake'}
    assert make_kit.peripheral_features('DSDT', pmic_aml) == set()
    sensor_hid = b'SNS0\x08_HID\x0dHANA67A0\0'
    legacy_irq = bytes.fromhex('89 06 00 01 01 f6 01 00 00')
    wake_irq = bytes.fromhex('89 06 00 11 01 f6 01 00 00')
    legacy_sensor_features = make_kit.peripheral_features('T70SENS', sensor_hid + legacy_irq)
    wake_sensor_features = make_kit.peripheral_features('T70SENS', sensor_hid + wake_irq)
    assert legacy_sensor_features == {'scp_sensors'}
    assert wake_sensor_features == {'scp_sensors', 'scp_sensor_wake'}
    assert make_kit.peripheral_features('DSDT', sensor_hid + wake_irq) == set()
    assert make_kit.peripheral_features('T70SENS', b'OTHER' + wake_irq) == set()

    calendar_features |= pmic_features
    timer_features |= pmic_features
    report = make_kit.paired_driver_report(src, packages, paired_ids,
                                           features=calendar_features | legacy_sensor_features)
    assert {'MtkPmicWake', 'MtkSensors'} <= set(report['windows_target_peripherals'])
    assert 'MtkPmicWake' in report['windows_target_platform']
    assert 'MtkPmicWake' not in make_kit.winpe_packages(src, packages)
    without_pmic = {name: inf for name, inf in packages.items() if name != 'MtkPmicWake'}
    try:
        make_kit.paired_driver_report(src, without_pmic, paired_ids,
                                      features=calendar_features | legacy_sensor_features)
        raise AssertionError('accepted PWK0 HANA67C9 without MtkPmicWake')
    except SystemExit as error:
        assert 'requires MtkPmicWake for HANA67C9' in str(error), error
    wake_sys.unlink()
    try:
        make_kit.paired_driver_report(src, packages, paired_ids, features=calendar_features)
        raise AssertionError('accepted an INF without the PMIC wake driver')
    except SystemExit as error:
        assert 'MtkPmicWake is missing MtkPmicWake.sys' in str(error), error
    wake_sys.write_bytes(sensor_dll)
    try:
        make_kit.paired_driver_report(src, packages, paired_ids,
                                      features=timer_features | legacy_sensor_features)
        raise AssertionError('accepted an old MtkPmicWake for timer-capable RTC AML')
    except SystemExit as error:
        assert 'requires MtkPmicWake 0.1.0.2' in str(error), error
    wake_inf_text = wake_inf.read_text(encoding='utf-16')
    wake_inf.write_text(wake_inf_text.replace('0.1.0.0', '0.1.0.2'), encoding='utf-16')
    make_kit.paired_driver_report(src, packages, paired_ids,
                                  features=timer_features | legacy_sensor_features)

    sensor_inf_text = sensor_inf.read_text(encoding='utf-16')
    sensor_inf.write_text(sensor_inf_text.replace('0.2.4.2', '0.2.4.1'), encoding='utf-16')
    try:
        make_kit.paired_driver_report(src, packages, paired_ids,
                                      features=calendar_features | legacy_sensor_features)
        raise AssertionError('accepted MtkSensors below the existing non-wake floor')
    except SystemExit as error:
        assert 'requires MtkSensors 0.2.4.2' in str(error), error
    sensor_inf.write_text(sensor_inf_text, encoding='utf-16')
    for version in ('0.2.4.2', '0.2.4.3'):
        sensor_inf.write_text(sensor_inf_text.replace('0.2.4.2', version), encoding='utf-16')
        try:
            make_kit.paired_driver_report(src, packages, paired_ids,
                                          features=timer_features | wake_sensor_features)
            raise AssertionError(f'accepted wake-capable SNS0 with MtkSensors {version}')
        except SystemExit as error:
            assert 'requires MtkSensors 0.2.4.4' in str(error), error
    sensor_inf.write_text(sensor_inf_text.replace('0.2.4.2', '0.2.4.4'), encoding='utf-16')
    make_kit.paired_driver_report(src, packages, paired_ids,
                                  features=timer_features | wake_sensor_features)

    pkg('MtkThermal', [r'ACPI\HANA6794', r'ACPI\HANA679C'])
    thermal = src / 'MtkThermal' / 'MtkThermal.inf'
    thermal.write_text(thermal.read_text(encoding='utf-16').replace('00.2.03.0', '0.1.5.0'), encoding='utf-16')
    trial_ids = paired_ids | {'HANA6794', 'HANA679C'}
    battery_inf = src / 'MtkBattery' / packages['MtkBattery']
    current_battery = battery_inf.read_text(encoding='utf-16')
    battery_inf.write_text(current_battery.replace('0.1.5.4', '0.1.5.3'), encoding='utf-16')
    try:
        make_kit.paired_driver_report(src, packages, paired_ids)
        raise AssertionError('accepted BAT0 without the AC-state recovery fix')
    except SystemExit as error:
        assert 'requires MtkBattery 0.1.5.4' in str(error), error
    battery_inf.write_text(current_battery, encoding='utf-16')
    usb_inf = src / 'MtkUsb' / packages['MtkUsb']
    current_usb = usb_inf.read_text(encoding='utf-16')
    usb_inf.write_text(current_usb.replace('0.3.11.4', '0.3.11.3'), encoding='utf-16')
    try:
        make_kit.paired_driver_report(src, packages, paired_ids)
        raise AssertionError('accepted USB without the charger interface')
    except SystemExit as error:
        assert 'requires MtkUsb 0.3.11.4' in str(error), error
    battery_inf.write_text(current_battery.replace('0.1.5.4', '0.1.6.3'), encoding='utf-16')
    usb_inf.write_text(current_usb.replace('0.3.11.4', '0.3.14.1'), encoding='utf-16')
    try:
        make_kit.paired_driver_report(src, packages, paired_ids)
        raise AssertionError('accepted USB without post-resume input refresh')
    except SystemExit as error:
        assert 'requires MtkUsb 0.3.14.2' in str(error), error
    usb_inf.write_text(current_usb.replace('0.3.11.4', '0.3.14.2'), encoding='utf-16')
    make_kit.paired_driver_report(src, packages, paired_ids)
    battery_inf.write_text(current_battery, encoding='utf-16')
    usb_inf.write_text(current_usb, encoding='utf-16')
    try:
        make_kit.paired_driver_report(src, packages, (paired_ids - {'HANA67AE'}) | {'HANA679B'})
        raise AssertionError('accepted an ARM64 driver for a different BAT0')
    except SystemExit as error:
        assert 'HANA67AE' in str(error), error
    # Setup stages the appropriate camera packages on both firmware revisions.
    pkg('MtkCameraHub', [r'ACPI\HANA67AB'])
    pkg('MtkCamera', [r'ACPI\HANA67A9', r'ACPI\HANA67AA'])
    camera_packages = dict(packages, MtkCameraHub='MtkCameraHub.inf', MtkCamera='MtkCamera.inf')
    for driver in ('MtkCameraHub', 'MtkCamera', 'MtkI2c'):
        pe = bytearray(70)
        pe[:2] = b'MZ'
        struct.pack_into('<I', pe, 0x3c, 64)
        pe[64:] = b'PE\0\0\x64\xaa'
        (src / driver / f'{driver}.sys').write_bytes(pe)
    i2c_inf = src / 'MtkI2c' / camera_packages['MtkI2c']
    original_i2c = i2c_inf.read_text(encoding='utf-16')
    i2c_inf.write_text(original_i2c.replace('HANA6782', 'HANA6789'), encoding='utf-16')
    old_camera_ids = (paired_ids - {'HANA6782'}) | {'HANA6789', 'HANA67AB', 'HANA67A9', 'HANA67AA'}
    new_camera_ids = (old_camera_ids - {'HANA67AB'}) | {'HANA67AF', 'HANA67B1'}
    hub_aml = b'CAMS\x08_HID\x0dHANA67AF\0'
    aux_aml = b'CAM2\x08_HID\x0dHANA67B1\0'
    lens_aml = b'\x0c\0\\_SB.I2C8\0\x0e\0\\_SB.I2C8\0'
    bus_aml = b'I2C2\x08_HID\x0dHANA6789\0'
    old_features = make_kit.peripheral_features('T70CAM', lens_aml + bus_aml)
    new_features = make_kit.peripheral_features('T70CAM', hub_aml + aux_aml + lens_aml + bus_aml)
    assert new_features == old_features | {'rear_aux'}
    for partial in (hub_aml, aux_aml):
        try:
            make_kit.peripheral_features('T70CAM', partial)
        except SystemExit as error:
            assert 'must appear together' in str(error), error
        else:
            raise AssertionError('accepted a partial auxiliary camera contract')

    def pair_camera(ids, features):
        return make_kit.paired_driver_report(src, camera_packages, ids, features=features)

    def reject_camera(ids, features, diagnostic):
        try:
            pair_camera(ids, features)
        except SystemExit as error:
            assert diagnostic in str(error), error
        else:
            raise AssertionError(diagnostic)

    assert pair_camera(old_camera_ids, old_features)['driver_bindings']['MtkCameraHub'] == ['HANA67AB']
    reject_camera(new_camera_ids, new_features, 'MtkCameraHub')
    hub_inf = src / 'MtkCameraHub' / camera_packages['MtkCameraHub']
    hub_inf.write_text(hub_inf.read_text(encoding='utf-16') + r'%AuxHub%=Install,ACPI\HANA67AF' + '\n',
                       encoding='utf-16')
    reject_camera(new_camera_ids, new_features, 'MtkCamera for HANA67B1')
    capture_inf = src / 'MtkCamera' / camera_packages['MtkCamera']
    capture_inf.write_text(capture_inf.read_text(encoding='utf-16') + r'%Aux%=Aux,ACPI\HANA67B1' + '\n',
                           encoding='utf-16')
    old_camera = pair_camera(old_camera_ids, old_features)
    # Use the exact CAM2-era package floor, not just matching HIDs.
    for inf, name, minimum, stale in (
        (hub_inf, 'MtkCameraHub', '0.1.3.1', '0.1.3.0'),
        (capture_inf, 'MtkCamera', '0.1.0.2', '0.1.0.1'),
        (i2c_inf, 'MtkI2c', '0.1.4.4', '0.1.4.3'),
    ):
        valid = inf.read_text(encoding='utf-16').replace('00.2.03.0', minimum)
        inf.write_text(valid.replace(minimum, stale), encoding='utf-16')
        reject_camera(new_camera_ids, new_features, f'requires {name} {minimum}')
        inf.write_text(valid, encoding='utf-16')
    new_camera = pair_camera(new_camera_ids, new_features)
    assert old_camera['driver_bindings']['MtkCameraHub'] == ['HANA67AB']
    assert old_camera['driver_bindings']['MtkCamera'] == ['HANA67A9', 'HANA67AA']
    assert new_camera['driver_bindings']['MtkCameraHub'] == ['HANA67AF']
    assert new_camera['driver_bindings']['MtkCamera'] == ['HANA67A9', 'HANA67AA', 'HANA67B1']
    assert {'MtkI2c', 'MtkCameraHub', 'MtkCamera'} <= set(new_camera['windows_target_peripherals'])
    assert not {'MtkCameraHub', 'MtkCamera'} & set(make_kit.winpe_packages(src, camera_packages))
    hub_models = hub_inf.read_text(encoding='utf-16')
    hub_inf.write_text(hub_models.replace(r'%D%=Install,ACPI\HANA67AB', r'%D%=Install,ACPI\HANA67A8'),
                       encoding='utf-16')
    reject_camera(new_camera_ids, new_features, 'must also bind HANA67AB')
    hub_inf.write_text(hub_models + r'%Other%=Install,ACPI\HANA67A8' + '\n', encoding='utf-16')
    reject_camera(new_camera_ids, new_features, 'IDs absent from boot_b: HANA67A8')
    i2c_inf.write_text(original_i2c, encoding='utf-16')

    radios = (
        ('MtkSpm', 'HANA679A', '0.1.2.2'), ('MtkConn', 'HANA6796', '0.1.9.2'),
        ('MtkBtif', 'HANA6795', '1.0.7.0'), ('MtkWlan', 'HANA67B0', '0.1.0.2'),
        ('MtkMdm', 'HANA67B8', '0.1.5.1'),
    )
    radio_ids = {device for _, device, _ in radios}
    for name, device, version in radios:
        pkg(name, [f'ACPI\\{device}'])
        packages[name] = f'{name}.inf'
        inf = src / name / packages[name]
        inf.write_text(inf.read_text(encoding='utf-16').replace('00.2.03.0', version), encoding='utf-16')
    report = make_kit.paired_driver_report(src, packages, paired_ids | radio_ids)
    winpe_order = make_kit.winpe_packages(src, packages)
    target_radios = report['windows_target_radio_drivers']
    assert make_kit.uses_modem_cooling(b'\x08_TZD\x12\x0c\x01\\._SB_MDM0')
    assert not make_kit.uses_modem_cooling(b'\x08_TZD\x12\x0c\x01\\._SB_GPU0')
    cooling = {'modem_cooling'}
    linked = dict(packages, MtkThermal=thermal.name)
    try:
        make_kit.paired_driver_report(src, linked, trial_ids | radio_ids, features=cooling)
        raise AssertionError('accepted MDM0 without modem thermal support')
    except SystemExit as error:
        assert 'requires MtkMdm 0.1.5.4' in str(error), error
    mdm = src / 'MtkMdm' / packages['MtkMdm']
    original_mdm = mdm.read_bytes()
    mdm.write_text(original_mdm.decode('utf-16').replace('0.1.5.1', '0.1.5.4'), encoding='utf-16')
    make_kit.paired_driver_report(src, linked, trial_ids | radio_ids, features=cooling)
    mdm.write_bytes(original_mdm)
    assert target_radios == [name for name, _, _ in radios]
    assert not set(target_radios) & set(winpe_order)
    manifest = make_kit.driver_versions(src, packages, winpe_order + target_radios).decode('ascii')
    for name, _, version in radios:
        assert f'{name}\\{name}.inf|{version}|required' in manifest
    for missing, _, _ in radios:
        try:
            without = {name: inf for name, inf in packages.items() if name != missing}
            make_kit.paired_driver_report(src, without, paired_ids | radio_ids)
            raise AssertionError(f'combined radio firmware accepted missing {missing}')
        except SystemExit as error:
            assert f'requires {missing}' in str(error), error
    conn_inf = src / 'MtkConn' / packages['MtkConn']
    conn_inf.write_text(conn_inf.read_text(encoding='utf-16').replace('0.1.9.2', '0.1.9.1'), encoding='utf-16')
    try:
        make_kit.paired_driver_report(src, packages, paired_ids | radio_ids)
        raise AssertionError('combined radio firmware accepted CONN without the Wi-Fi aperture lease')
    except SystemExit as error:
        assert 'requires MtkConn 0.1.9.2' in str(error), error
    # Versions with CONN radio PDOs must carry both UMDF drivers and the FM audio capture provider.
    conn_inf.write_text(conn_inf.read_text(encoding='utf-16').replace('0.1.9.1', '0.1.10.0'), encoding='utf-16')
    btif_inf = src / 'MtkBtif' / packages['MtkBtif']
    btif_inf.write_text(btif_inf.read_text(encoding='utf-16').replace('1.0.7.0', '1.0.8.0'), encoding='utf-16')
    extra = (
        ('MtkAudio', r'ACPI\HANA67AD', '0.3.2.0', ()),
        ('MtkGnss', r'MTK\MT6789_GNSS', '0.2.0.0', ('libmnl.so', 'MNL_Config.xml')),
        ('MtkFm', r'MTK\MT6789_FM', '0.1.0.2', (
            'mt6631_fm_v1_patch.bin', 'mt6631_fm_v1_coeff.bin',
            'mt6635_fm_v1_patch.bin', 'mt6635_fm_v1_coeff.bin')),
    )
    for name, device, version, firmware in extra:
        if name not in packages:
            pkg(name, [device])
            packages[name] = f'{name}.inf'
        folder = src / name
        inf = folder / packages[name]
        inf.write_text(inf.read_text(encoding='utf-16').replace('00.2.03.0', version), encoding='utf-16')
        if firmware:
            dll = bytearray(70)
            dll[:2], dll[64:70] = b'MZ', b'PE\0\0\x64\xaa'
            struct.pack_into('<I', dll, 0x3c, 64)
            (folder / (name + '.dll')).write_bytes(dll)
            for filename in firmware:
                (folder / filename).write_bytes(b'firmware')
    report = make_kit.paired_driver_report(src, packages, paired_ids | radio_ids | {'HANA67AD'})
    assert report['windows_radio_children'] == {name: device for name, device, _, files in extra if files}
    assert set(report['windows_target_radio_drivers']) == {name for name, _, _ in radios} | {
        name for name, _, _, _ in extra}
    mnl = src / 'MtkGnss/libmnl.so'
    mnl.unlink()
    try:
        make_kit.paired_driver_report(src, packages, paired_ids | radio_ids | {'HANA67AD'})
        raise AssertionError('GNSS package accepted without its engine')
    except SystemExit as error:
        assert 'MtkGnss is missing libmnl.so' in str(error), error
    mnl.write_bytes(b'firmware')
    without_fm = {name: inf for name, inf in packages.items() if name != 'MtkFm'}
    try:
        make_kit.paired_driver_report(src, without_fm, paired_ids | radio_ids | {'HANA67AD'})
        raise AssertionError('the shared CONN set accepted a missing FM package')
    except SystemExit as error:
        assert r'GNSS and FM require MtkFm for MTK\MT6789_FM' in str(error), error
    for name, hid in [('mtkvcu', 'HANA67C8'), ('maliwddm', 'HANA678E')]:
        pkg(name, [f'ACPI\\{hid}'])
        packages[name] = f'{name}.inf'
        inf = src / name / packages[name]
        inf.write_text(inf.read_text(encoding='utf-16').replace('00.2.03.0', '1.0.60.0'), encoding='utf-16')
    gpio = src / 'MtkGpio' / packages['MtkGpio']
    gpio_original = gpio.read_text(encoding='utf-16')
    gpio.write_text(gpio_original.replace('HANA6781', 'HANA678A'), encoding='utf-16')
    gpu_ids = (paired_ids - {'HANA6781'}) | radio_ids | {'HANA678A', 'HANA67C8', 'HANA678E'}
    make_kit.paired_driver_report(src, packages, gpu_ids, gpu_accelerated=True)
    dvfsrc = bytes.fromhex('86 09 00 01 00 20 01 10 00 10 00 00')
    spm_device = b'SPM0\x08_HID\x0dHANA679A\0'
    try:
        make_kit.peripheral_features('DSDT', spm_device + dvfsrc)
        raise AssertionError('accepted a DVFSRC range without the firmware readiness check')
    except SystemExit as error:
        assert 'DVFSRC requires the readiness-gated HANA679A resource' in str(error), error
    dsdt = spm_device + dvfsrc + b'\x93DVOK\x0cDFS1\xa4\x84SPMRDVRS\x00'
    features = make_kit.peripheral_features('DSDT', dsdt)
    assert features == {'vcodec_dvfsrc'}
    spm_pe = bytearray(70)
    spm_pe[:2], spm_pe[64:] = b'MZ', b'PE\0\0\x64\xaa'
    struct.pack_into('<I', spm_pe, 0x3c, 64)
    (src / 'MtkSpm/MtkSpm.sys').write_bytes(spm_pe)
    try:
        make_kit.paired_driver_report(src, packages, gpu_ids, gpu_accelerated=True, features=features)
        raise AssertionError('accepted an old MtkSpm driver for the DVFSRC firmware')
    except SystemExit as error:
        assert 'requires MtkSpm 0.1.2.3' in str(error), error
    spm_inf = src / 'MtkSpm' / packages['MtkSpm']
    spm_original = spm_inf.read_text(encoding='utf-16')
    spm_inf.write_text(spm_original.replace('0.1.2.2', '0.1.2.3'), encoding='utf-16')
    report = make_kit.paired_driver_report(src, packages, gpu_ids, gpu_accelerated=True, features=features)
    assert 'MtkSpm' in report['windows_target_peripherals']
    spm_inf.write_text(spm_original, encoding='utf-16')
    gpu_inf = src / 'maliwddm' / packages['maliwddm']
    preferred = gpu_inf.read_text(encoding='utf-16')
    gpu_inf.write_text(preferred.replace('1.0.60.0', '1.0.59.0'), encoding='utf-16')
    try:
        make_kit.paired_driver_report(src, packages, gpu_ids, gpu_accelerated=True)
        raise AssertionError('accepted an old Mali driver for the accelerated profile')
    except SystemExit as error:
        assert 'requires maliwddm 1.0.60.0' in str(error), error
    gpu_inf.write_text(preferred, encoding='utf-16')
    gpio.write_text(gpio_original, encoding='utf-16')
    try:
        make_kit.paired_driver_report(src, packages, gpu_ids | {'HANA6781'}, gpu_accelerated=True)
        raise AssertionError('accepted the accelerated profile without the GPIO provider')
    except SystemExit as error:
        assert 'requires MtkGpio as the sole provider for HANA678A' in str(error), error
    pkg('Orphan', ['ACPI\\HANA6799'], extension=True)
    packages['Orphan'] = 'Orphan.inf'
    try:
        make_kit.winpe_packages(src, packages)
        raise AssertionError('an extension without its base package must be refused')
    except SystemExit:
        pass
# Programs: NAME/NAME.exe folders, copied with apps.txt and WoaApps.cmd.
with tempfile.TemporaryDirectory() as tmp:
    apps_dir, payload = Path(tmp) / 'apps', Path(tmp) / 'payload'
    (apps_dir / 'FmRadio').mkdir(parents=True)
    (apps_dir / 'FmRadio' / 'FmRadio.exe').write_bytes(b'MZ')
    payload.mkdir()
    assert make_kit.add_apps(payload, apps_dir) == ['FmRadio']
    assert (payload / 'Apps/FmRadio/FmRadio.exe').read_bytes() == b'MZ'
    listed = (payload / 'apps.txt').read_bytes()
    assert listed.endswith(b'\r\nFmRadio\r\n') and listed.startswith(b';')
    assert b'\r\n' in (payload / 'WoaApps.cmd').read_bytes()
    for bad in ('Other', 'bad name'):
        (apps_dir / bad).mkdir()
        try:
            make_kit.app_names(apps_dir)
            raise AssertionError(f'{bad}: a folder without NAME.exe or with a bad name must be refused')
        except SystemExit:
            pass
        (apps_dir / bad).rmdir()
print('WoaSetup, ServiceSetupImage, WoaApps, reghive and make-kit checks passed')
