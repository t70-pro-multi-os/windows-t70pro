# T70 Windows driver lifecycle trace

The ARM64 kernel drivers emit opt-in kernel debugger lines prefixed with
`[T70/<driver>]`. Capture them in WinDbg with the IHVDRIVER trace bit (bit 2)
enabled. To preserve other bits, use `ed nt!Kd_IHVDRIVER_Mask (dwo(nt!Kd_IHVDRIVER_Mask) | 4)`
in the active debugger session. Output includes the callback, source line,
entry/exit, raw result and, for KMDF power callbacks, the incoming power
state. Mdm also mirrors stage/status/substep to the trace. For CONN use its
existing PRM acquire/release and guard records for the raw lock and unwind
results; Busy alone does not identify the owner.

The UMDF GNSS, Sensors and FM drivers emit the same prefix through the user-mode
Debugger (OutputDebugStringA in WUDFHost), not the kernel mask.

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
