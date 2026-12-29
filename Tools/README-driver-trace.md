# T70 Windows driver lifecycle trace

The ARM64 kernel drivers emit opt-in kernel debugger lines prefixed with
`[T70/<driver>]`. Capture them in WinDbg with the IHVDRIVER trace bit (bit 2)
enabled. To preserve other bits, use `ed nt!Kd_IHVDRIVER_Mask (dwo(nt!Kd_IHVDRIVER_Mask) | 4)`
in the active debugger session. Output includes the callback, source line,
entry/exit, raw result and, for KMDF power callbacks, the incoming power
state. Mdm also mirrors stage/status/substep to the trace. For CONN use its
existing PRM acquire/release and guard records for the raw lock and unwind
results; Busy alone does not identify the owner.

MtkI2c, MtkGpio, HimaxTouch, MtkSd, MtkBattery, MtkPmicWake, MtkUfsPower,
MtkMdm, MtkMdmNet, MtkButtons, MtkWlan, MtkUfs and MtkUsb use the failure-only
lifecycle trace. Warnings and errors retain their NTSTATUS severity.

* MtkGpio records the outcome of start or restore and samples claimed
  pins once after success. In the version 2 record, Ticks stays at zero,
  the timer flag is clear and TimerStatus is STATUS_NOT_SUPPORTED.
* MtkButtons still samples keys. Events, including PMIC read failures
  and recovery, replace the idle heartbeat. MtkWlan saves start, power,
  station and fault events without a periodic record timer.
* MtkUsb schedules host work on requests, port interrupts and deadlines.
  See [USB diagnostics](../MtkUsb/DIAGNOSTICS.md) for the counters in RAM
  and the distinction between current traffic and saved fault windows.
* MtkSd and MtkUfs keep cumulative transfer counters in RAM. Ordinary
  traffic on a stable link no longer triggers a snapshot every minute.
  Use [the 15-second measurement](README-diagnostic-coverage.md) for
  current Windows volume latency. A saved record may be from a prior run.

[Microsoft debug print filter masks](https://learn.microsoft.com/en-us/windows-hardware/drivers/debugger/reading-and-filtering-debugging-messages)

The UMDF GNSS, Sensors and FM drivers send warning and error returns to
the user-mode debugger with the same prefix via OutputDebugStringA in
WUDFHost. Successful callbacks and power transitions are silent.

These messages are not an offline file format or a replacement for the
registry diagnostic snapshots and T70-Collect-WoA-Full-Diagnostics.cmd.
Read the saved snapshots after a reboot if no kernel debugger was attached.
The HAL system timer keeps its existing diagnostic memory record instead
of importing a print call into early HAL registration. USB MTP and FM player
are user-mode programs, not kernel drivers.

The trace does not read registers, touch the registry, change power state,
record pointers, identities or payloads, or log on IRQ/DPC/dump paths.
`state` is meaningful on power-enter; `status` is meaningful on exit.
Exit status is the exact 32-bit callback result (not necessarily NTSTATUS,
e.g. a boolean result). No output is emitted above PASSIVE_LEVEL.
