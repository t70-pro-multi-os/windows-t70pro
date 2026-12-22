# WoaUpdate

Run `Install.cmd` as administrator from the single `C:\WoaUpdate` folder.

It first prints the name of the set from `Set.txt`, the folder it runs from and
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
the table shows the `oemNN.inf` names. There is no question to answer in any
case. At the end the window waits for a key; `/quiet` as the last argument
skips that for an unattended run. The exit code is 0 only on success.

`Logs\install-<time>.log` in the same folder keeps all of this and ends with a
line that names the set and the result.

## Boot tracing

Installing a set does not turn on boot tracing. If it is already on, the
installer says so.

`Enable-T70Debug.cmd`, run as administrator, records `DbgPrint` and
`DbgPrintEx` output from the IHV driver categories in an ETW file from the next
boot, including trace-level messages. The default file is a 16 MB circular log
with at most two boot files; existing GlobalLogger file settings are preserved.

For watchdog delays, run `Enable-T70Watchdog.cmd` instead. It keeps two 128 MB
circular ETLs with DPC, ISR, scheduler, image load, registry and disk I/O
events on the same timeline as the driver prints.

After the failed start or the delay, run `Collect-T70Debug.cmd` as
administrator before restarting. It stops and flushes the kernel trace, copies
the ETL, converts it to XML, and exports the driver records from the registry,
the System, Kernel-PnP, WLAN and WWAN event logs, the PnP watchdog events, a
list of existing dumps and the SetupAPI log to `C:\T70Debug\<timestamp>`. From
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

With maliwddm, the installer checks the present ACPI HANA678E instance and
its bound service and version. If the binding is unknown or conflicts, the run
omits Mali from the restart set and logs why. A driver newer than the one in
use starts a trial. The installer sets `Mt6789Probation` to 3 before staging;
maliwddm counts its starts and refuses the third, so a dark panel ends on the
basic display. If the picture is good after the restart, run
`Confirm-Graphics.cmd` as administrator on that desktop to end the trial.
Installing the same driver again does not reset the count.

The HANA67AC USB host reports the Type-C input to HANA67AE (BAT0).
BAT0 owns the SC89890H and both output pins. Source power requires the
GPIO first-output interface. The hub can start before the charger is ready.
The bundled GPIO driver also handles
the HANA67AB camera outputs. The HANA67AD audio driver checks notification
state before dispatch. The index checks these drivers together. On an
existing installation, stage this set and restart before switching to the
new device IDs, so Windows has an input driver available at first boot.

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
