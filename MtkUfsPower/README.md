# UFS power offline diagnostics (0.2.6.4)

Capture Windows System.evtx, including raw data for MtkUfsPower error
records (status-coded event `0xE0EE0F70`, low event ID `0x0F70`).
The raw DumpData starts with `UPD1` (DWORD `0x31445055`); it does not
require a localized Event Viewer message. Binary payload: 112 bytes,
little-endian, DWORD fields in this order:

1. Magic, version (1), device worker's power-IRP sequence, target Windows
   device power state (1 D0, 4 D3), flags (bit 0 system S4, bit 1 previously
   retained S4 D3, bit 2 previously unmanaged D3, bit 3 now faulted),
   phase bitmask, operation completion NTSTATUS.
2. Seven phase triples `NTSTATUS, detail, raw`. A set bit means that
   phase failed at least once; the first recorded failure survives rollback.

| Phase | Detail | Raw |
|---|---|---|
| 0 Lower power | 0 removal, 1 dispatch, 2 wait, 3 completion | original NTSTATUS if applicable |
| 1 Miniport query | 0 transport, 1 result, 2 reply validation | firmware result if applicable |
| 2 Miniport operation | opcode | validated miniport result |
| 3 PRM transaction | opcode | validated firmware result |
| 4 D3 preflight | 0 query, 1 state, 2 PRM | unknown, actual miniport state, or PRM ownership declined (0/1) |
| 5 D3 rollback | 0 | unknown |
| 6 S4 cold-host restore | 0 | unknown |

Unknown raw values are `0xFFFFFFFF`. The record may flag a failed preflight
even when the ordinary Storport pass-through subsequently succeeded.
At most eight packets per device lifetime are attempted, only at the end of
the existing serialized power worker and after internal locks are released.
The event uses the asynchronous kernel I/O error-log queue; the driver does
not wait for the event to reach disk and queue allocation failure does not
affect power results. Failure to boot or immediate reset can prevent persistence.


A PRM unlock explicitly refused before execution retains known ownership.
The next PRM entry first attempts cleanup (also if the client is quarantined).
After removal drains outstanding IRPs, and again on driver unload, a bounded
passive cleanup can release that known lock without calling the UFS handler.
An ambiguous unlock quarantines the client and is never retried: a sibling
may already own the module. A completed firmware reply is still passed
through to the power state machine, avoiding false rollback or replay.
