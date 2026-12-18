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

From 0.1.16.20 the PMIC stage is `MTK_PMIC_LEASE_STEP` of the shared lease
client (`Windows/MtkSpm/PmicLease.h`, also used by MtkAudio). The numbers
are unchanged: 1 GetInterface, 2 LockModule, 3 QueryHandler, 4 QueryBroker,
5 Acquire (the CONN rail lease), 6 DrainModule.
