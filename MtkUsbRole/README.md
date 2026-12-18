# T70 Pro USB role controller

The URS client owns the MT6789 MAC, USB2 PHY and the GPIO99/4/104 hub route. The HUSB311 connector driver and BAT0 continue to own Type-C negotiation and charging. A USB role child receives an exclusive controller lease and uses its own GSIV160 line interrupt.

On the prepared Windows 11 Pro ARM64 image, URS marks the old PDO missing before it creates the replacement. It can call the replacement's role callback before the old child finishes D0 exit. The role client first reports detach, waits for the child to return its lease, parks MUSB, and then reports the new role. The outgoing child's controller clocks stay live until release. A failed shutdown requires verified SESSION, SOFTCONN, interrupt and DMA/QMU idle state before recovery.

The role client queries B2 for the current connector generation. The USB function child checks the lease and confirms that BAT0 has released the charger data lines before connecting the pull-up. A PD dock can supply VBUS while the tablet acts as USB host. MtkUsbConnector 0.1.0.4 handles Windows data-role requests for this connection, waits for the peer's DR_Swap response, and reports the result through UcmCx. B2 verifies the external power and BAT0 releases D+/D- before MtkUsbUrsHost 0.3.14.11 receives the host lease. For a Windows power-role request, B2 reports success only once the old source has brought VBUS to vSafe0V and the new source is present with PS_RDY. BAT0 suspends its input before local boost, and URS loses its port lease during the handoff. The direct route uses GPIO10 high and GPIO99/4/104 low. The pogo hub uses GPIO10 low and powers the hub in the stock order.

Set T70_WINDOWS_URS_AUTO=1 to use one firmware profile for Setup and installed Windows. The boot manager selects URS for the Windows loader on the EFI volume marked by the install kit after driver staging. Setup and unmarked loads use USB0. For the fallback EFI path, the firmware checks that the loader matches the Windows Boot Manager on the same volume.

Set T70_WINDOWS_URS=1 for a fixed full-Windows ACPI profile. It activates the B2 connector, B3 controller and address-based host and function companions. USB0 then has zero status and an empty resource list. The HUSB311 GenericSerialBus region is omitted from the full-Windows profile so B2 has the sole I2C connection. The default build serves Setup WinPE through USB0.

The ACPICA fixture uses the same B2 and B3 definitions with both devices absent. The verifier also compiles the full-Windows profile and checks its register interpretation, IRQ and GPIO resources, retained clock and firmware handoff methods.

Build the unsigned client and run the lease and hardware transition tests with the pinned WDK. The fixture check uses iasl and acpiexec.

    python3 Windows/MtkUsbRole/build.py --output-dir ROLE_BUILD --test
    python3 Windows/MtkUsbRole/verify-acpi.py --output-dir ROLE_ACPI
    T70_WINDOWS_URS=1 bash Platforms/Teclast/t70proPkg/build.sh acpi

A full-Windows install needs the B2/B3 packages, both URS role clients and a USB function composition. The new dock path uses MtkUsbConnector 0.1.0.4 and MtkUsbUrsHost 0.3.14.11 together. PC enumeration, dock operation and charging while transferring data remain tablet tests.

## Offline role diagnostics

The passive callbacks record transition evidence under
`HKLM\SYSTEM\CurrentControlSet\Services\MtkUsbRole\Parameters\Diag`.
`RoleSetV1`, `ParkV1`, `DrainV1`, `D0ExitV1` and `ReleaseV1`
each have a separate `FailureV1` variant (for example, `RoleSetFailureV1`).
These fixed slots retain the latest sampled result, not a chronological log,
and limit writes to one per second per slot. Compare interrupt-time values
only within one boot. Inspect PnP events alongside them to establish chronology.

Each REG_BINARY value is 16 little-endian DWORDs: version (1), length (64),
NTSTATUS, phase, requested role, assigned URS role, reported URS event,
current route, connector generation (low/high), flags, platform transition
result, cleanup platform result, cleanup route NTSTATUS, and interrupt time
(low/high in 100-ns units). Requested role: 0 neutral, 1 host, 2 function.
Flags bits 0–5: child holds lease, clock live, data lines released, detach
required, lease online, lease faulted. A result of 0xffffffff was not taken.
Phases 1–13: role event check, begin, power up, recover, core init, neutral,
route, confirm function, target transition, stale completion, drain,
power down, release. Registry errors do not affect the role result.
