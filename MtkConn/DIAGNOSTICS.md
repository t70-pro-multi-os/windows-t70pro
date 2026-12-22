# CONN startup diagnostics

Use the existing T70 WoA full diagnostic collector to retrieve the device
registry entries. No new driver, install step, or registry configuration
is required by the collector.

- `MtkConnStage`, `MtkConnStatus` and `MtkConnDetail` (from 0.1.16.28)
  hold the start stage (`MTK_CONN_STAGE` in `Bootstrap.h`) that runs or
  that ended the last start. A stage is written before it runs, with Status
  0x103 (STATUS_PENDING). Stage 0, Status 0 is a completed start and Detail
  is the A-die. At Stage 19 (Stop) Detail is the stage that is unwound.
  Stages 20 to 22 are no longer used.
- `MtkConnInterrupted` (from 0.1.16.28) is the last stage on disk of a
  previous start that hung or bugchecked, 0 if it returned. For Stage 19 the
  unwound stage is in the high 16 bits. It is a record only: CONN starts
  again in any case. The driver flushes the record once, at Stage 8 before
  CONN gets power, and does not wait for it; Windows writes the later stages
  within a few seconds. After a hang the real stage can thus be later than
  this value, which is 0 if not even the flush ended. A power loss right
  after a completed start also leaves one here.
- `MtkConnStartOriginalStatus` and `MtkConnStartCleanupStatus` are why the
  last hardware start failed and the result of the stop that unwound it.
  An earlier resource or provider failure can leave the previous values.
- `MtkConnPmicStage`, `MtkConnPmicStatus`, `MtkConnPmicLockRawStatus`,
  and `MtkConnPmicUnlockStatus` capture the latest PMIC failure. A Windows
  PRM lock conflict does not identify the holder.
- `MtkConnBtLeaseReason` and `MtkConnWlanLeaseReason` (with their
  `...LeaseStatus` and `...LeaseUptimeDetail`, uptime in ms) keep the last
  refused BT or WLAN lease: 1 removed, 2 another owner, 3 not ready,
  4 already held, 5 tokens exhausted, 6 BTIF clock, 7 WLAN DMA unsafe,
  8 no CONN window, 9 no EMI, 10 unknown A-die, 11 no WLAN interrupt,
  12 WLAN firmware reset still due, 13 WMT software init not done within
  18.5 s (see `MtkBtifStage` of BTI0, which runs it).
- `MtkConnMdDirect` (from 0.1.16.29) reports the SPM0 handoff for the
  last start. 1 means LK supplied a validated MD_CONSYS range, 0 means no
  valid range and 2 means the older power interface. Only 1 enables the
  0x39c step. Check the start result separately for register failures.
- `MtkConnAcpiReadyStatus` is the result of the `WCN0.WLRD` call that
  makes ACPI report WLN0 and BTI0. `MtkConnWlanEmiStatus` is the result
  of copying the Wi-Fi firmware sections into the CONN firmware memory.
- `MtkConnResetStatus` and `MtkConnResets` (from 0.1.16.25) are the last
  status and the count of the whole-chip resets, the CONN power cycle of
  stock `mtk_wcn_consys_hw_rst`. A BT or WLAN lease that ends without
  its engine stopped, or a failed WLAN firmware start, needs one. From
  0.1.16.28 it runs in the next Acquire of the BTIF client, after the
  WLAN client was revoked, and WCN0 asks the BTIF client for it at once.

`MtkConnAttempt*` and `MtkConnGuard*` are left over from versions before
0.1.16.28 and no longer read or written. In those versions a start that did
not return left an attempt marker which refused every later start (Status
0xC00000A3). Stage 2 with Detail 0x10004 and Stage 25 were also part of that
marker.

Verbose debugger output under IHVDRIVER records stage transitions, retry
number/backoff/exhaustion, PMIC failure substep and raw status, and
cleanup. This live stream does not persist across reboots. No extra PMIC
transaction, ownership change, or retry is made just for logging.

In 0.1.16.19, PMIC acquisition stage 6 means draining a known retained
Windows PRM module pin before a new acquisition. The unlock result is in
the existing unlock-status field; the raw LockModule field still describes
only a new LockModule call. Early CONN stop errors also attempt release of
a known pin, without changing firmware rail ownership or the original stop
result. An ambiguous pin is never unlocked.

From 0.1.16.26 the PMIC stage is `MTK_PMIC_LEASE_STEP` of the MtkSpm
PMIC provider (`Windows/MtkSpm/PmicLease.h`, also used by MtkAudio). The numbers
are unchanged: 1 GetInterface, 2 LockModule, 3 QueryHandler, 4 QueryBroker,
5 Acquire (the CONN rail lease), 6 DrainModule.
