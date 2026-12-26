# Virtual T70: Windows with a driver set on the tablet's firmware

The tablet's Windows start, repeated in QEMU on a Mac. The `t70-test` board
(`Platforms/Teclast/t70proPkg/Tests/Qemu`) runs the product firmware image with the complete ACPI
tables it builds; Windows 11 ARM64 starts from the SD card behind MSDC1 with MtkSd as its boot
driver; a driver set (`WoaUpdate`) goes in the way the owner puts it on the tablet. Nothing is
cut down, replaced or preset for the test. Where the complete tables or the firmware do not work
with Windows here, that is the finding.

The stock QEMU machine `virt` does three jobs only: it installs Windows into the base image, adds
a set's boot drivers to the image offline, and starts a stopped Windows once more so that it saves
its dump. No driver or ACPI result comes from it.

| File | Does |
| --- | --- |
| `make-base.py`, `guest/autounattend.xml`, `guest/base.cmd`, `guest/agent.cmd` | install Windows from the ISO into the base image |
| `guest/pe-start.cmd`, `guest/service.cmd` | the ISO's Setup Windows PE as a start disk; adds drivers offline with the kit's `WoaSetup.cmd` |
| `run-t70.py`, `guest/run.cmd`, `guest/steps.ps1` | one run: starts the board, runs the plan inside Windows, collects, prints the summary |
| `t70vm.py` | QEMU with QMP, qcow2 overlays, the FAT32 exchange volume |
| `verify/` | Driver Verifier, the ACPI report, the dump reader ([verify/README.md](verify/README.md)) |
| `gpt-view-winpe.py` | WinPE on the synthetic Android disk with the partition attributes MtkUfs presents |

Needs on the Mac: Homebrew `qemu` (for `virt` and `qemu-img`) and `wimlib`, the board's QEMU
(`Tests/Qemu/prepare-qemu.py`) and a folder of `Tests/Qemu/virtual-tablet.py --run` with
`board.json` (firmware image, LK's device tree and tags).

## Base image, once per ISO

    python3 make-base.py --iso Windows11_Client_arm64.iso --out BASE

About 10 minutes. `BASE/base.qcow2` is a 64 GiB card: EFI, MSR, Windows (Pro, no tablet driver)
and the FAT32 exchange volume `T70X`. `BASE/winpe.img` is the Setup Windows PE start disk.
`BASE/base.log` shows what `guest/base.cmd` set:

- test signing on, recovery off (BCD and `reagentc`), boot status policy ignores failures, boot log
- no automatic restart after a stop (the stop screen stays, the runner reads the memory), small
  dumps, a fixed 5 GiB pagefile (enough for a full dump of 4 GiB)
- no display, sleep or hibernate timeout; the built-in Administrator signs in by itself
- Windows Update off (services and policy), no scheduled scans or maintenance; Defender runs as
  on the tablet but scans no file of `C:` and `T70X` (it guards its own switches, so real-time
  protection cannot be turned off from a script)
- the clock chip is read as UTC, as the set's `Install.cmd` sets it
- task `t70agent` (at start, on battery power too, SYSTEM) runs `\t70\run.cmd` of the exchange volume

Never start `base.qcow2` itself; every run works on a qcow2 overlay.

## Android partitions in Windows Setup

On the Linux builder use the start disk produced above. Run
`python3 -B gpt-view-winpe.py --winpe BASE/winpe.img --work OUT/pe-test --trace`
with a fresh directory under the build output. The test uses a temporary
overlay for the WinPE start disk, a FAT exchange volume and a synthetic
12 GiB NVMe disk. All 61 Android partitions must survive the WinPE checks
and both restored GPTs must match their on-disk checksums. The control
run with `--plain` omits the attributes and the delete requests. See
`Windows/build.py --ufs --test` for the miniport's write and TRIM checks.

## Windows on SD with Android partitions on UFS

Use the boot-driver card prepared by `run-t70.py`, an update made with
`build-signed-update.py --sd-protection`, and the ARM64 build of
`Tools/T70TpmCheck.c`. Use the product firmware with `T70_WINDOWS_SD=1`.

    python3 -B verify-sd.py --board DIR/board.json --qemu QEMU \
        --firmware RELEASE_CLANGPDB/T70Pro-UEFI-boot.img \
        --card BASE/sets/NAME-boot-HASH.qcow2 --kit OUT/WoaUpdate --probe OUT/T70TpmCheck.exe

By default the installer must match the checkout. For an archived set,
`--installer-sha256` accepts the digest of the installer from the corresponding
verified source revision. The package index is still checked.

The first boot stages both drivers on a disposable overlay. Boots two
and three attach a writable synthetic 4 KiB LU2. Windows must see 61
partitions on the read-only UFS and boot from the writable SD. The test
checks the active versions, QEMU read, write and UNMAP statistics, both
GPTs, both TPM device problem codes and the public TBS manufacturer query.
The last boot must restore TPM state from the SD ESP and report Windows
TPM readiness via `Win32_Tpm.IsReadyInformation`. Each boot receives
a fresh exchange volume, so a previous report cannot satisfy the checks.
The temporary card and synthetic UFS disappear with the run.

## CPU temperature response

    python3 -B verify-thermal.py --card INSTALLED.qcow2 --qemu QEMU \
        --board DIR/board.json --firmware BOOT.img --sha256 SHA256

Use a shut-down Windows image with MtkCpu, MtkThermal, MtkSd and the
battery-capable test agent installed. Use the T70 QEMU with the G3D1 board
thermistor curve and per-bank LVTS deadlines. The test boots a temporary
overlay and reads the normal CPFM and temperature interfaces. It records
the temperatures Windows sees, since a QEMU input can differ from the
reading after conversion by the board ADC.

The test checks a sustained warm board, a gradual change in both Windows
performance limits, both selectors held at their minimum at 85 C, and
recovery after an overshoot. It compares limits during cooling because an
idle CPU may stay slow even when the thermal ceiling has been released.
The selected OPP is a register value. Physical clock, heat dissipation and
the thermal response of the case need measurements on the tablet.

## Software rendering control

On a Mac with the generic Windows base installed, run

    python3 -B verify-graphics.py --base BASE/base.qcow2 --checks OUT

`OUT` comes from `Tools/build-checks.py --emulated`. The test runs the
collector fixtures in the virtual service session, then uses the generic
guest's own keyboard to start `Check-T70.cmd` on its local desktop. Even
with valid DirectDraw copies, a D3D9 HAL and matching Direct2D and Direct3D
12 pixels, the reports must mark all four paths unconfirmed on the Microsoft
software adapter. This is a negative control. The Mali hardware result needs the tablet.

## Direct3D 9 and 12 driver without a tablet

    python3 -B verify-graphics-driver.py --base BASE/base.qcow2 --checks OUT \
        --driver SET/WoaUpdate/Drivers/maliwddm --adapter SIGNED \
        --register SIGNED/register-vm-arm64.exe

`OUT` comes from `Tools/build-checks.py --virtual-gpu`. `SIGNED` holds the
render-only test adapter of wddm-mali-g52 (`tests/umd-d3d12/d12lab.inf`),
signed by `Tools/signing/sign-hvf.py`, with its two public certificates and
the program that adds the device.

Microsoft's `ddraw.dll`, `d3d9.dll` and `d3d12.dll` load the user-mode driver
of `SET` for ARM64, x64 and x86 programs, and the steps of `T70GraphicsCheck`
must give the expected pixels. Mesa's softpipe computes them. A second pass has
Panfrost make commands for the Mali-G57, which nothing executes. Those of
Direct3D 12 are in `tools/verify-d3d12-runtime.py` of wddm-mali-g52. The adapter
has no allocations of its own, so windows, flips, shared surfaces and
multisampling are left to the tablet, as is every result of the real GPU.
Direct3D 12 runs last. Its window ends the guest's DWM, which gets no GPU from
that adapter.

A driver without the Direct3D 9 part (1.0.102.0) must fail: DirectDraw
reports `hardwareBlt=0` and `CreateSource=0x88760233`.

`virtual-gpu.exe Direct3D9 REPORT kernel` binds the driver to maliwddm's own
code, as on the tablet. The script does not use it yet. It needs the test
adapter of wddm-mali-g52 be26138 or later and was run once by hand, for
ARM64: Windows took the allocations, locks and submissions of 1.0.104.0
without an error. Its last step, the flips, ends the guest's DWM, which gets
no GPU from that adapter.

## A run

    python3 run-t70.py --base BASE --qemu QEMU --board DIR/board.json \
        --set ~/out/t70-woaupdate-NAME --out RUN --symbols STORE

1. The first set's boot drivers are added offline, as Setup does on the tablet: `Setup/make-kit.py`
   builds the payload, the kit's `WoaSetup.cmd /service-drivers` adds it with DISM in Windows PE.
   The result is kept as `BASE/sets/<set>-boot-<hash>.qcow2` with its logs beside it.
2. The run's card is an overlay on that. Its exchange volume gets the sets, the plan,
   `guest/steps.ps1` and `verify/`.
3. The board starts from `board.json` with the card behind MSDC1 (HVF, 8 processors as the MADT
   lists, 4 GiB, no network). The plan runs inside Windows:
   `collect start`, then per set `install` (the whole set as `C:\WoaUpdate`, its own `Install.cmd`),
   `restart`, `collect <set>`, then the scenarios, then `shutdown`.
4. A Windows whose clock stands still for 40 s has stopped: its memory goes to
   `start-N/memory.elf`, `verify/read-dump.py` names the bug check, and a copy of the card starts
   once in `virt` so that Windows saves the dump (`Minidump/`).

| Option | Plan |
| --- | --- |
| `--set A --set B` | B installed over A, each followed by a restart and a device list |
| `--board OLD --board NEW` | the second firmware from the second start of the machine on |
| `--restarts N` | N more restarts, a device list after each |
| `--cycle` | disable and enable every device that runs on a driver of the sets |
| `--faststartup`, `--hibernate` | shut down for a fast startup, or hibernate; the next start says how Windows came back |
| `--sleep SECONDS` | the power key sends Windows to sleep (S0 idle) and wakes it after SECONDS |
| `--remove NAME.inf` | remove that package with `pnputil /delete-driver /uninstall`, restart |
| `--verifier PROFILE`, `--acpi` | Driver Verifier around the scenarios; the ACPI report before and after each set |
| `--kernel-dump`, `--crash` | kernel dumps instead of small ones; end with a deliberate stop (0xEF) |
| `--step 'LINE'` | one more plan line, e.g. `run <command line>`, `wait 60`, `dump full` |
| `--offline-all` | every package of the first set offline, as the kit does after Setup |
| `--board-arg=ARG` | one more QEMU argument, e.g. a model switched off or a trace |
| `--stock-machine` | the plan in `virt`: a test of these scripts, never a result |

## What a run leaves in RUN

- `summary.txt`: one line per driver of the sets (installed, the devices it runs with problem code
  and status), devices without a driver, every stop with its bug check, how far the plan came
- `<collect name>/`: `devices.json` (every device node: status, problem code and status, ACPI
  path, driver, version, resources), `drivers.json`, `packages.json`, `system.txt`, `problems.txt`,
  `tree.txt`, `acpi.reg`, the event logs as `.xml` and `.evtx`, `setupapi.dev.log`, `ntbtlog.txt`,
  and `T70Debug/` from the set's own `Collect-T70Debug.cmd`
- `install-*.txt` and `install-*-logs/`: what `Install.cmd` printed and logged; `agent.log`: the plan
- `start-N/`: `qemu.log`, `cpus.txt` (Windows' clock and the program counters every 10 s),
  `machine.json` (what the board's models report at the end: register pages no model answered,
  what the chip models refused), `memory.txt` and `.json` of a stop
- `screens/`: the display every 10 s while it changes; `Minidump/`: dumps with their reading

## Limits

- The firmware reads the card by PIO; in QEMU that is about 1 MB/s, so a start needs about two
  minutes before the kernel runs.
- No EMS or kernel debugger on a serial line: the complete tables have neither SPCR nor DBG2.
- The first set's boot drivers are trusted by the kit's offline step; test signing is on in the
  base image.
