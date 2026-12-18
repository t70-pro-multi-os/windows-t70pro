# T70 WoA callback contract audit

This review checks paired producers and consumers for inverted predicates, loss of
the original status, and false success after a failed ownership transfer. Tests
use the checked-in sources and simulated peripherals; this is not a claim of
tablet hardware validation.

## Fixed and tested

- **Legacy MtkWwan** (`45964c5`): build uses its original pinned split ACPI
  fixture and validates separately that the current firmware exposes only the
  combined MDM0 device. Do not deploy the legacy INF on the current EFI.
- **MtkMdm DPMAIF** (`6543251`): MMIO callbacks are success predicates.
  The ARM64 regression runs the same planner with the old zero-success writer
  and observes I/O failure at operation one. The repaired adapters pass
  write/RMW/read, all-ones rejection, doorbell and TX reclaim.
- **MtkMdm handshake** (`1d1fb59`): never publish Ready after runtime
  dispatch failed. A busy SRAM channel is retried only before any writes.
  The status is reported separately from the handshake timeout.
- **MtkMdm SPM owner** (`4116fd1`): release failure retains the modem
  token and blocks successful startup or reset. A nonfinal status does not
  acknowledge release. Runtime/cleanup status remains in the registry.
- **Battery gauge** (`3db1946`): a successful unlatch and release do not
  overwrite Busy from FG_CTRL or FG_CURRENT. A failed unwind still
  quarantines the gauge. Battery, SPM, Buttons and Thermal ARM64 builds pass.
- **GNSS** (`a617163`): a rejected CLOSE keeps the old session for retry,
  blocks data I/O on it, and prevents another OPEN. Covered by ARM64 tests.

- **MtkMdm CCIF ring**: after the ring accepts a frame, a failed doorbell
  does not make it safe to post the frame again. Caller ownership advances
  once; only the doorbell is retried twice. Test covers repeated faults and
  later notification, not tablet recovery after a persistent failure.

## Confirmed, not yet patched

- **Camera stop**: CameraSoc stop failure can still clear stream/port
  ownership; CameraHubCore also resets the ring and marks the hub inactive.
  Capture then discards the status, and forced teardown can reach DMA buffer
  release without confirmed stop. Do not fix this by merely forwarding a
  return value: retain ownership until reset or power-off is proven, keep
  any still-armed DMA buffers quarantined, and test normal stop separately
  from forced teardown.

No additional inverted return polarity was confirmed in the inspected
USB PD/role/function, SD, UFS, CPU, PMIC wake, audio, GPU, display, GPIO,
sensors, touch, I2C, thermal, buttons, TPM and HAL callbacks. This is a
source audit of the inspected boundaries, not exhaustive hardware validation.
