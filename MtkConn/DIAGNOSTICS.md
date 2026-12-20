# CONN startup diagnostics

Use the existing T70 WoA full diagnostic collector to retrieve the device
registry entries. No new driver, install step, or registry configuration
is required by the collector.

- `MtkConnStage`, `MtkConnStatus`, and `MtkConnDetail` describe the last
  recorded start outcome. `MtkConnAttempt` is the restart guard and not
  proof that a reset occurred.
- `MtkConnStartOriginalStatus` and `MtkConnStartCleanupStatus` split the
  hardware start result from the subsequent stop result. These are a
  snapshot of the last hardware-start path that reached this logging point;
  an earlier resource or provider failure can leave the previous values.
- `MtkConnPmicStage`, `MtkConnPmicStatus`, `MtkConnPmicLockRawStatus`,
  and `MtkConnPmicUnlockStatus` capture the latest PMIC failure. A Windows
  PRM lock conflict does not identify the holder.
- `MtkConnBtLeaseReason` and `MtkConnWlanLeaseReason` (with their
  `...LeaseStatus` and `...LeaseUptimeDetail`, uptime in ms) keep the last
  refused BT or WLAN lease: 1 removed, 2 another owner, 3 not ready,
  4 already held, 5 tokens exhausted, 6 BTIF clock, 7 WLAN DMA unsafe,
  8 no CONN window, 9 no EMI, 10 unknown A-die, 11 no WLAN interrupt.
- `MtkConnResetStatus` and `MtkConnResets` (from 0.1.16.25): a BT or WLAN
  lease that ended without its engine stopped (a BT link stopped
  mid-frame, a WFDMA that did not drain) needs CONN to stop. With no
  lease left, the next Acquire stops CONN and starts it again in place;
  these are its last status and count. Before 0.1.16.25 only a WCN0 D0Exit
  did, so after a driver update or a failed client start, BT (reason 3)
  and WLAN (reason 7) stayed refused until the next boot.
- `MtkConnGuardDeleteStatus` and `MtkConnGuardFlushStatus` report the
  attempt-marker cleanup. Flush status 0x103 means not attempted or not
  yet saved. Registry writes and flushes are best effort; missing fields
  or an old marker are not evidence of a specific reset or owner.

A start record of Stage 2 (Resources), Detail 0x10004 (GuardFlush),
Status 0xC000014D (STATUS_REGISTRY_IO_FAILED) means the new attempt
marker could not be made durable. This is an intentional crash-loop
guard, not optional telemetry: CONN stops before mapping registers or
acquiring PMIC resources. A successful marker cleanup permits a later
start once registry persistence works; it does not turn this attempt
into a success. An older PMIC status in the same record does not explain
this attempt, and the flush failure alone does not identify the failing
storage component. Do not bypass the guard or clear a marker from an
interrupted start based on this code alone.

Up to 0.1.16.20 every boot recorded exactly this: the PnP start of CONN
runs before the configuration manager attaches the SYSTEM hive to its
file (it is not yet listed under `HKLM\SYSTEM\CurrentControlSet\Control\hivelist`),
and any flush then fails with 0xC000014D. A start after boot, such as
the one at driver installation, succeeded. From 0.1.16.21 CONN checks
the hive first (`Windows/Tools/T70SystemHive.h`, shared with MtkCpu).
While it is not on disk, PrepareHardware runs without a marker (it
touches no CONN register), D0 leaves CONN untouched, and the start
waits in the start timer:

- Stage 25 (HiveWait), Status 0x103: waiting for the hive. A later
  successful start replaces this record with Stage 0.
- Stage 25, Status 0xC00000B5 (STATUS_IO_TIMEOUT), Detail = polls: the
  hive was not on disk within three minutes and this start was given up
  without touching CONN.

Once the hive is on disk the marker check is repeated (an older-version
marker gets its one rearmed retry here), then the Entry stop and the
start run under durable markers as in any other start. A record of
Stage 2 / 0x10004 from 0.1.16.21 therefore means a real flush failure
with the hive already on disk.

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
