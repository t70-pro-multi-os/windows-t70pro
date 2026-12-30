# WoaUpdate

Double-click `Install.cmd` and restart Windows. Windows asks for administrator
approval; Cancel stops before any change. `/quiet` leaves out the key press at
the end. The exit code is 0 on success and 1223 after Cancel.

`Install.cmd` is one file and needs only `Certs` and `Drivers` beside it. It

1. refuses a graphics driver without its video driver, of another version than
   it, or older than the one the tablet runs,
2. puts back the CPU power settings of older sets ("CPU power settings" below),
3. adds the certificates of `Certs`,
4. takes out of the driver store what an earlier run left there unused
   ("After an interrupted run" below),
5. hands all packages to Windows as one set,
6. applies the SD power policy below when the set includes the CPU and SD drivers.

## Sleep with Windows on the built-in microSD

The package uses Modern Standby and disables hibernation and Fast Startup
when the running Windows volume is behind the built-in T70 SD host and
Windows reports Modern Standby support. Windows on this card has failed
to resume after automatic and critical-battery hibernation. The SD port
failures were reproduced on the virtual tablet. See
[the power transition records](../../POWER-STATES.md).

On a running installation, run `Install.cmd /sd-sleep` to apply only this
power policy. It takes effect without restarting Windows. A fully discharged
battery can still end a standby session. The Windows command
`powercfg /hibernate on` restores hibernation. Use it after verifying S4
resume with the storage stack on the device.

## Checking full-screen flashes

While Windows is running, double-click `Collect-T70Display.cmd`. Keep using
the tablet during the 15-second sample. The collector writes a
`T70Display-*.txt` report to the desktop. It records the graphics driver
version and available counters, display power events, and recent graphics
errors. It captures no screen image. Build 97 adds visibility requests and
updates to hidden or unselected primaries to the driver record.
Use `Use-BasicDisplay.cmd` and restart for the fallback described below.

The report separates earlier events still in the driver's ring from the
current sample. `litAdapterIdle` counts idle requests with the panel lit.
`litAdapterD0` counts adapter returns with the panel still lit. These
counters describe power notifications. They do not count observed flashes.

The same report includes GPU power-up latency, operating point records
and available copy and wait time counters. The driver samples power
events. It publishes the T_ counters on an explicit statistics query,
so an absent or unchanged counter cannot rule out a bottleneck.

## Checking a missing Cellular menu

Run `Collect-T70Cellular.cmd` while the menu is missing. The report checks
the HANA67B8 device, the mobile broadband service and the modem startup
stage. It leaves the radio state and the network configuration unchanged.
The driver asks Windows to restart the device if HS1 or HS2 times out.
No device restart is requested for an explicit stop or a configuration failure.

For screen-off LTE, compare two `Collect-T70Cellular.cmd` reports from the
same boot. `RadioHeld=1` means MtkMdm holds a D0 reference for the radio.
An increased `D0Entries` count means the device re-entered D0. A full
hibernate (S4) still powers off the modem and requires a fresh connection.

## CPU power settings

There is nothing to set. `Install.cmd` leaves the processor power settings
to Windows.

Sets up to 20261226e rewrote some of them: core parking off, a 40% clock
increase threshold, another energy preference and thread placement. The
tool of 20261224 also raised the minimum clock to 50%. Where such a value
is still in the active plan, `Install.cmd` puts the Windows default back.
It changes nothing else.

Core parking off held the A55 cluster at 2.0 GHz. While an A76 core is
unparked, Windows keeps class 0 processors at
[HeteroClass0FloorPerf](https://learn.microsoft.com/en-us/windows-hardware/customize/power-settings/configuration-for-hetero-power-scheduling-heteroclass0floorperf)
or above, 100% by default, and with parking off that never ends. Without
load and with every core unparked, the A55 cluster of the virtual tablet
stayed at 2000 MHz. With that floor at 0 it stayed at 500 MHz.

The chip's own value comes with the driver: `MtkCpu.inf` (0.1.5.12) sets the
Windows default of that floor to 0 in the Balanced and Power saver plans and
leaves High performance at 100. Microsoft leaves
[this tuning](https://learn.microsoft.com/en-us/windows-hardware/customize/power-settings/configure-processor-power-management-options)
to the SoC vendor, and its image carries values for Qualcomm chips only: 80
for all of them and 0 for the 8cx Gen3. The MT6789 gets 0 because the stock
kernel has no such floor either: each cluster has a cpufreq policy of its
own. A value written into the plan by hand still wins over the default.

This has a price beside a busy A76 thread. New work starts on an A55 core,
now at the clock of that cluster's own load. Medians on the virtual tablet,
where N ms of work is N ms at the top clock of an A76:

| Work beside an A76 thread | Floor 100 | Floor 0 |
| --- | --- | --- |
| 8 ms | 11-14 ms | 15-16 ms |
| 25 ms | 35-37 ms | 40-45 ms |
| 80 ms | 101-111 ms | 116-148 ms |

Work that starts alone takes the same time with both, and with every core
busy both clusters reach their top clock.

## Checking CPU use

Double-click `Collect-T70Cpu.cmd` and switch to the application within five
seconds. The tool samples CPU set classes, parking and activity for 12
seconds. Keep the workload running. Look for `T70Cpu-*.txt` on the desktop.
For a background worker use `Collect-T70Cpu.ps1 -ProcessId <PID>`.
With MtkCpu 0.1.5.10 this tool requests administrator access and reads
the controller once per sample. The CPFM rows give the composed Windows
request (platform units), the target OPP and the selected frequency in
kHz; the window rows give each processor's own minimum/desired/maximum.
CPUs 6 and 7 share the A76 frequency selector. With MtkCpu 0.1.5.11 and
SW_ANY coordination, Windows combines requests for each cluster. The
selector does not measure clock cycles.

Each sample also records the board thermistor (`SKN0_C`) and the hottest
chip sensor (`SOC0_C`) in degrees Celsius beside the CPFM rows. A question
mark indicates an unavailable value. Compare loads and idle periods at the
same temperatures. The progressive policy reduces the ceiling above 69 C on
the chip and above 61 C on the board. At a peak chip temperature of 85 C
both clusters use their lowest operating point. Earlier firmware used the
85 C chip threshold without the gradual reduction and started board cooling
at 56 C or 61 C. A low clock alone cannot identify the limiting factor.

## Mali framebuffer copy trial

For full-screen flicker with maliwddm running on the T70 Pro, run
`Use-T70Copy.cmd` and restart. It selects the driver's
`ScanOut=0` mode, leaving the GPU enabled. Mode 0 copies frames into the
firmware framebuffer and keeps the panel's source address fixed. Copying
can cost performance or show tearing. Run the command again after restart
to check the last mode recorded by the driver. 0 means copy.

Run `Restore-T70ScanOut.cmd` and restart to restore the
previous value, including the default when no value existed. Neither
command stages a driver or changes the boot image. The installer does
not run these commands.

## Microsoft Basic Display fallback

Run `Use-BasicDisplay.cmd` to disable only the Mali display
device, `ACPI\HANA678E\0`. Windows can then use its Microsoft Basic Display
driver with the UEFI framebuffer. Restart Windows after the command.

Run `Restore-T70Gpu.cmd` to undo this helper's disable and
restore the installed Mali driver. Restart Windows after restoring it. The
restore command only enables the exact device when this helper recorded that
it disabled it. If Windows reports that the restore needs a restart, restart
Windows, then run Restore-T70Gpu.cmd again to verify and clear the saved state.

The command checks that the Mali device and an error-free Microsoft Basic
Display device are present before it acts. It reports a restart-required
result and never restarts Windows automatically.

[Microsoft Basic Display driver](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/microsoft-basic-display-driver)
uses the UEFI framebuffer and provides a fallback when an IHV display driver
is disabled. [PnPUtil disable and enable device commands](https://learn.microsoft.com/en-us/windows-hardware/drivers/devtest/pnputil-command-syntax)
support the reversible device operation.

## Boot tracing

Installing a set does not turn on boot tracing. If it is already on, the
installer says so.

`Enable-T70Debug.cmd` records `DbgPrint` and
`DbgPrintEx` output from the IHV driver categories in an ETW file from the next
boot, including trace-level messages. The default file is a 16 MB circular log
with at most two boot files; existing GlobalLogger file settings are preserved.

For watchdog delays, run `Enable-T70Watchdog.cmd` instead. It keeps two 128 MB
circular ETLs with DPC, ISR, scheduler, image load, registry and disk I/O
events on the same timeline as the driver prints.

After the failed start or the delay, run `Collect-T70Debug.cmd` before restarting. It stops and flushes the kernel trace, copies
the ETL, converts it to XML, and exports the driver records from the registry,
the System and Application logs, the PnP watchdog events, a list of existing
dumps and the SetupAPI log. `SignInAndWireless.txt` puts recent sign-in,
profile, Kernel-Boot and Wi-Fi events in UTC order with numeric status and
timing fields, including the user logon wait when Windows reports it.
`PowerStates.txt` records the sleep states available to Windows (`powercfg /a`).
Check the Kernel-Power events in `System.evtx` for the actual transition and
the Kernel-Boot entries for any subsequent restore error.
The collector saves these files to `C:\T70Debug\<timestamp>`. From
Ubuntu Touch, the same files are available under the Windows volume's
`T70Debug` folder after Windows has shut down.

`Disable-T70Debug.cmd` stops the current trace and restores the debug filter
and logger values that were present before tracing was enabled. Both enable
commands do the same first, so values of a watchdog trace do not stay behind.

## How the set is installed

Windows stages the set and gives the devices their drivers at the next
restart. Use Restart, not Shut down. Success means that Windows accepted the
set. Check the versions of the devices after the restart.

The driver set uses the directory form of
[DiInstallDriverW](https://learn.microsoft.com/windows/win32/api/newdev/nf-newdev-diinstalldriverw)
with DIIRFLAG_INSTALL_AS_SET. There is no immediate rebind, forced replacement
or automatic restart. An error stops the run. There is no live-install fallback.
Of two versions of one driver Windows takes the one with the later `DriverVer`
date, then the higher version
([How Windows Selects Drivers](https://learn.microsoft.com/windows-hardware/drivers/install/overview-of-the-driver-selection-process)),
so an older package of a set has no effect.

### After an interrupted run

Windows installs a set from the packages that are new to its driver store. One
that is there already, and does not wait for the restart, it passes over and
still reports success (`already imported and is not currently pending` in
`setupapi.dev.log`). Two things leave a package in that state:

- a run that ended after the import and before Windows had marked the package
  for the restart. A tablet kept graphics 104 that way through two more
  installations of the set with 105,
- `Roll Back Driver` in Device Manager. The newer package stays in the store.

So the installer compares each package with the store. If the store holds the
same one while a present device that it is for runs an older version, another
driver or none, or lacks the extension INF, the package leaves the store with
`pnputil /delete-driver` and comes in again with the set. Windows refuses that
for a package in use, and nothing is forced. A device that already runs the
same or a newer version is left alone, and so is a package without a device.

Both cases were made on a Windows 11 26300 guest: the first with
`pnputil /add-driver` for devices with the IDs of mtkvcu and MtkUfsPower, the
second by rolling back the test adapter of wddm-mali-g52. Without the step the
set was accepted with no restart pending and the older drivers stayed. With it
the restart brought the newer ones.

The HANA67AC USB host reports the Type-C input to HANA67AE (BAT0).
BAT0 owns the SC89890H and both output pins. Source power requires the
GPIO first-output interface. The hub can start before the charger is ready.
The bundled GPIO driver also handles
the HANA67AB camera outputs. The HANA67AD audio driver checks notification
state before dispatch. The index checks these drivers together. On an
existing installation, stage this set and restart before switching to the
new device IDs, so Windows has an input driver available at first boot.

## The graphics driver

A set has maliwddm (display) and mtkvcu (video) together, in one version. The
installer checks both and the HANA678E device before it changes anything.
Windows shows that device once MtkSpm, the GPU's power, runs. A full set brings
MtkSpm and also installs where the device is not shown yet. A graphics-only set
needs MtkSpm already installed.

To go back, open Device Manager, Display adapters, Properties, Driver, Roll
Back Driver, and restart. A guest with the test adapter of wddm-mali-g52 went
back that way and forward again with the installer. The tablet has not been
tried yet.

Run the installer once and restart Windows. A successful graphics update
removes the old limit on the number of starts. There is no follow-up step.
Driver hang detection and the manual Basic Display fallback remain available.
Keep the last working boot image until the new display path has been tested.

Ways to switch the driver off without a working Windows are in the driver's
repository, wddm-mali-g52, `tools/device-round/README.md`, "When the tablet
hangs".

## Stage-Set.ps1

The installer of earlier sets. It is no longer part of a set; its rules and
tests are kept here. `Stage-Set.ps1 -VerifyOnly` runs without elevation.

It first prints the name of the set from `Set.txt`, the folder it runs from and
one line per package with the version in the set and the newest version of the
same INF in the driver store, then how many packages are new, newer, the same
or older. If the set has older packages and none that
is newer or not installed yet, the run stops before it changes anything.
Otherwise it goes on and names the drivers that stay as they are;
`-RepairRadios` always goes on. To go back to an older set on purpose, first
remove the newer packages with `pnputil /delete-driver oemNN.inf /uninstall`;
the table shows the `oemNN.inf` names.

`Logs\install-<time>.log` in the same folder keeps all of this and ends with a
line that names the set and the result.

Where maliwddm and mtkvcu miss one of their rules, it leaves these two out,
logs why and installs the rest of the set.

`-RepairRadios`, after a restart, is for a WLAN or modem that still shows
Code 28. This mode uses the verified package for a
present HANA67B0 or HANA67B8 device, lets Windows select the driver by rank,
and checks the expected service and device status afterward. The log records
a restart request or any device that still needs attention. Resolve a WCN0
start error before retrying WLAN that remains absent.

## Rebuilding from the matching release

With Python 3.11 or later and lz4 on the build host, run these commands
from the Mu-Silicium root. Use a fresh destination outside the release.

```sh
python3 -B Windows/Setup/make-update.py /path/to/T70Pro-Install /new/WoaUpdate
python3 -B Windows/Setup/index-update.py /new/WoaUpdate --check
python3 -B Windows/Setup/test-make-update.py /path/to/T70Pro-Install
```

The builder compares the boot image, ACPI inventory, driver versions,
INF source files and release hashes. It copies the original driver packages
and certificates into a separate update folder, with no automatic driver
removal list. It neither installs drivers nor writes a boot image.
These consistency checks do not verify Windows signature trust.

## Preparing the folder

1. Add one signed package per `Drivers/<name>` directory. Use unique driver and
   catalog filenames. Packages may share a firmware `.bin` filename when the
   bytes match. Each INF names its catalog. Use the test CA and publisher under
   `Certs`.
2. Run `index-update.py`'s `write_update_files(folder, name, details...)`. It
   copies the scripts of this folder, writes `Set.txt` with the name of the set
   and an empty `Remove.txt`, checks the packages and creates `Files.sha256`.
   `make-update.py`, `make-kit.py` and `build-signed-update.py` do this, so
   every set carries its own name.
3. Put the original INF names of obsolete, unused packages in `Remove.txt`,
   one per line. Keep this file empty if no removals are needed. Run the
   cleanup helper separately after checking the replacement drivers. It
   skips graphics packages that are still in use.
4. After any change by hand, including step 3, run
   `python3 -I Windows/Setup/index-update.py <folder>` to create `Files.sha256`
   again and repeat with `--check` to verify it. Always replace the complete
   bundle. Do not mix previous driver packages into the folder.

`Stage-Set.ps1 -VerifyOnly` verifies the input and the flat directory copied
for the Windows API. It performs no registry, certificate or driver changes.
The temporary directory is removed on exit. During a real install the log
in `Logs` records the package versions, any held graphics update and the
result of the single submission. A failed update can have staged some
packages. Review the setup log and the active device versions before retrying.

`python3 Windows/Setup/test-stage-set.py [path to pwsh]` runs the script in
PowerShell 7 on the build host with a mocked driver store.
