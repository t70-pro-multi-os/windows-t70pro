# WoaUpdate

Double-click `Install.cmd` in `C:\WoaUpdate`. Windows asks for administrator approval when needed.
Graphics confirmation, diagnostics, display restore and driver removal use
the same prompt. Cancel to stop before any changes. An elevated console
runs the commands directly. `Stage-Set.ps1 -VerifyOnly` runs without elevation.

The installer first prints the name of the set from `Set.txt`, the folder it runs from and
one line per package with the version in the set and the newest version of the
same INF in the driver store, then how many packages are new, newer, the same
or older. Windows selects the most recent `DriverVer` date, then the highest
version
([How Windows Selects Drivers](https://learn.microsoft.com/windows-hardware/drivers/install/overview-of-the-driver-selection-process)),
so an older package has no effect. If the set has older packages and none that
is newer or not installed yet, the run stops before it changes anything.
Otherwise it goes on and names the drivers that stay as they are;
`/repair-radios` always goes on. To go back to an older set on purpose, first
remove the newer packages with `pnputil /delete-driver oemNN.inf /uninstall`;
the table shows the `oemNN.inf` names. The window waits for a key at the
end. Use `/quiet` as the last argument to skip that pause. UAC still
applies. Run unattended jobs from an elevated process. The exit code
is 0 on success and 1223 when you cancel the Windows prompt.

`Logs\install-<time>.log` in the same folder keeps all of this and ends with a
line that names the set and the result.

## Checking full-screen flashes

While Windows is running, double-click `Collect-T70Display.cmd`. Keep using
the tablet during the 15-second sample. The collector writes a
`T70Display-*.txt` report to the desktop. It records the graphics driver
version and available counters, display power events, and recent graphics
errors. It captures no screen image. Build 97 adds visibility requests and
updates to hidden or unselected primaries to the driver record.
If the display is unstable, leave the graphics trial unconfirmed.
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

## CPU work mode

Run `Use-T70Work.cmd` for sustained interactive work. This opt-in profile
stays in effect for the active power plan on battery and AC until you run
`Restore-T70Cpu.cmd` on the same plan. Installation leaves it off.

It requests both A76 cores unparked within the existing parking ceiling,
prefers performance cores for long threads if scheduling was automatic,
and raises the minimum requested performance of both classes to 50%
within their existing limits. The T70 reference ranges are 0.5 to 2.0 GHz
and 0.725 to 2.2 GHz. A percentage is a policy request. It cannot guarantee
a clock or override thermal constraints. The battery performance increase
threshold uses the 60% AC target from the Windows Balanced profile when the
previous threshold was higher. The profile can consume more battery.
The restore command preserves subsequent changes to individual settings.

See [CPMinCores](https://learn.microsoft.com/en-us/windows-hardware/customize/power-settings/options-for-core-parking-cpmincores),
[SchedulingPolicy](https://learn.microsoft.com/en-us/windows-hardware/customize/power-settings/configuration-for-hetero-power-scheduling-schedulingpolicy)
and [PerfIncreaseThreshold](https://learn.microsoft.com/en-us/windows-hardware/customize/power-settings/options-for-perf-state-engine-perfincreasethreshold).

## Checking CPU use

Double-click `Collect-T70Cpu.cmd` and switch to the application within five
seconds. The tool samples CPU set classes, parking and activity for 12
seconds. Keep the workload running. Look for `T70Cpu-*.txt` on the desktop.
For a background worker use `Collect-T70Cpu.ps1 -ProcessId <PID>`.
With MtkCpu 0.1.5.9 this tool requests administrator access and reads
the controller once per sample. The CPFM rows give the last Windows
performance request (platform units), the target OPP and the selected
frequency in kHz. A question mark indicates an unavailable value.
CPUs 6 and 7 share the A76 frequency selector. Their parked flags are
individual. The selector does not measure clock cycles.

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

Windows stages the set, then makes matching packages available at shutdown.
Use Restart to boot the existing firmware first. Success means Windows
accepted the set. Check the actual device versions after restart.

The driver set uses the directory form of
[DiInstallDriverW](https://learn.microsoft.com/windows/win32/api/newdev/nf-newdev-diinstalldriverw)
with DIIRFLAG_INSTALL_AS_SET. There is no immediate rebind, forced replacement
or automatic restart. An error stops the run. There is no live-install fallback.

maliwddm and mtkvcu follow rules of their own ("The graphics driver" below).
Where one is not met, the run leaves these two out, logs why and installs the
rest of the set.

The HANA67AC USB host reports the Type-C input to HANA67AE (BAT0).
BAT0 owns the SC89890H and both output pins. Source power requires the
GPIO first-output interface. The hub can start before the charger is ready.
The bundled GPIO driver also handles
the HANA67AB camera outputs. The HANA67AD audio driver checks notification
state before dispatch. The index checks these drivers together. On an
existing installation, stage this set and restart before switching to the
new device IDs, so Windows has an input driver available at first boot.

## The graphics driver

maliwddm (GPU and display) and mtkvcu (video decoding) are one build and are
installed together or not at all. ACPI HANA678E, the GPU, takes one driver:
maliwddm, or MtkDisplay in a set without it. Both stay out of the run while

- malikm or a newer maliwddm is bound to HANA678E,
- MtkSpm, which powers the GPU, is neither installed nor in the set, or
- the trial of this very version has ended and nobody confirmed it.

`build-signed-update.py --graphics-only --gpu-drivers <package>` builds a set of
these two alone. Its MtkSpm is the installed one: restart after the set that
brings MtkSpm before installing this one.

The tablet has no second display, so a driver that leaves the panel dark must
go away by itself. Every maliwddm newer than the one in use starts a trial:
before staging, the installer sets `Mt6789Probation` to 3 under
`HKLM\SYSTEM\CurrentControlSet\Services\maliwddm\Parameters` and deletes the
old count. maliwddm counts its starts there and refuses the third, and Windows
draws on its basic display driver again. The same version keeps its count.

1. Run `Install.cmd` and choose Restart, not Shut down.
2. If the picture is good, run `Confirm-Graphics.cmd` on that
   desktop. Nothing ends the trial by itself: without this the driver stops at
   its third start, however well it ran.
3. If the panel stays dark for a few minutes, hold the power button for 10
   seconds and start again, twice at most. Windows is then back on the basic
   display.
4. If step 2 was forgotten and the trial has stopped a good driver, run
   `Confirm-Graphics.cmd`: it starts a new trial. Restart and run it once more.

The first of these sets needs a boot image with a complete GPU0. On an image
whose GPU0 lacks a register range, maliwddm 1.0.67 and later stop before they
touch the display. On the new one an old package that Windows falls back to
would start, and without a trial. So, in this order:

1. Remove all maliwddm packages, the oldest first, and restart. Do it before
   installing the new one, whose files in System32 have the same names:

   ```powershell
   Get-WindowsDriver -Online |
       Where-Object { [IO.Path]::GetFileName($_.OriginalFileName) -eq 'maliwddm.inf' } |
       Sort-Object Date, { [version]$_.Version } |
       ForEach-Object { pnputil /delete-driver $_.Driver /uninstall }
   ```

2. Install the graphics set and restart. On the old image the driver stops at
   its resource check, before it counts the start; Windows stays on the basic
   display.
3. Check in Device Manager that HANA678E has the version of the set.
4. Write the boot image with the complete GPU0. maliwddm's first start there
   is start 1 of the trial. Keep the old image: this driver does not start
   with it.

Ways to switch the driver off without a working Windows are in the driver's
repository, wddm-mali-g52, `tools/device-round/README.md`, "When the tablet
hangs".

## Recovering unbound radio devices

After restarting, run `Install.cmd /repair-radios` if Windows still shows
Code 28 for the WLAN or modem. This mode uses the verified package for a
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
