# Checks inside the virtual T70 and the tools that read their results

`../run-t70.py` runs the two guest scripts (`--verifier PROFILE`, `--acpi`) and reads a stopped
Windows with `read-dump.py` (`--symbols STORE`). Every script also works alone, the guest scripts
on the tablet too. A run on the stock QEMU machine tests these tools only; it is never a driver
or an ACPI result.

| File | Runs | Does |
| --- | --- | --- |
| `verifier.ps1`, `verifier-plan.json` | in Windows, elevated | arms Driver Verifier and the KMDF verifier for our drivers, reads the counters, disarms |
| `acpi-report.ps1` | in Windows, elevated | writes what Windows holds of ACPI: tables, device nodes, resources, events, sleep, wake, processors, thermal zones, battery |
| `acpi-compare.py`, `acpiaml.py` | host | prints one report against the tables of the firmware build, or the changes between two reports |
| `read-dump.py`, `windump.py`, `winpe.py`, `winpdb.py` | host | bug check, registers and stack with function and source line from a minidump, a `MEMORY.DMP` or QEMU's memory image |
| `set-symbols.py` | builder | builds a set's commits again and stores `.pdb` and `.map` for every image that comes out the same |

## Driver Verifier

    verifier.ps1 arm [-Profile first|pool|lowres] [-BootMode persistent|resetonbootfail|oneboot]
    verifier.ps1 stats -Out FOLDER        (before each restart: the counters live for one start)
    verifier.ps1 disarm

`first`: standard flags with DMA, IRQL and lock checking on every driver of the plan. `pool`: the
same on the audio and network drivers only, so that all their allocations fit the special pool.
`lowres`: adds randomized low resources; not for a first run. Each profile also sets the KMDF
verifier (VerifierOn, VerifyOn, TrackHandles) for the services of those drivers. Settings take
effect at the next start. `stats` writes `verifier-stats.json`; `verifier /query` is localized,
so its numbers are read by position.

## Crashes

    read-dump.py DUMP... --symbols STORE [--set <set>/WoaUpdate]... [--download] [--scan] [--json FILE]

DUMP is `Windows\Minidump\*.dmp`, a kernel `MEMORY.DMP`, or `memory.elf` of QEMU's
`dump-guest-memory`; the last two show every processor and the device tree (instance path,
service, state, problem code and status of every node: which device did not start, also when
Windows never got as far as the guest scripts), and the memory image also a Windows that stood
still without a bug check. `--download` fetches Microsoft's images and PDBs
(the kernel's PDB is needed for a memory image). STORE is laid out as Microsoft's symbol server,
`<file>/<TimeDateStamp><SizeOfImage>/`; for our drivers that folder holds the `.pdb` and `.map`
`set-symbols.py` made. `--set` names every loaded driver that is not the set's file.

## Symbols of a driver set

    set-symbols.py --set ~/out/<set> --store STORE --work ~/scratch/<name> [--only MtkAudio ...]

A set keeps no `.map` or `.pdb`. The script exports the commits of `build-report.json`, builds
them in WORK (about three minutes for all drivers) and stores symbols for each image that equals
the set's file bit for bit: the `.map`, and a PDB from a second link with debug information when
that has the same code (not so for `MtkGpio.sys`: names only). An image that does not repeat is
reported with the time stamp the commits give: it was built from other sources than the report
says.

## ACPI

    acpi-report.ps1 -Out FOLDER
    acpi-compare.py FOLDER --build <firmware build>/AARCH64        (one report, tables against the build)
    acpi-compare.py OLD NEW [--build ...]                          (what changed; exit 1 when something did)

The build folder is the firmware's output, `<build>/RELEASE_CLANGPDB/AARCH64` (the `.aml` and
`.acpi` files below it). Tables the firmware makes at run time have no file there and are named
as such. A device without a node, or one that waits for a dependency (problem 51), is shown
with the objects of its `_DEP` and their state.
