# PMIC wake diagnostics (since 0.1.0.5)

Read the `REG_BINARY` value `MtkPmicWakeDiagV1` under the ACPI device
`HANA67C9` Device Parameters key. Little-endian layout: version DWORD (1),
count DWORD (27), then 27 QWORD slots. A zero slot was not observed; bit 32
marks a recorded value and bits 31:0 contain the last result for that phase
during the current driver instance. Slots do not form a timestamped trace.

| Slot | Phase | Low DWORD |
|---|---|---|
| 0 | PrepareHardware result | NTSTATUS |
| 1 | PrepareHardware RTC snapshot | MALI_RESULT |
| 2 | GPIO provider open/validation, `0xC00002B6` after it left | NTSTATUS |
| 3 | Power-key provider open/validation, `0xC00002B6` after it left | NTSTATUS |
| 4 | Register battery PnP notification | NTSTATUS |
| 5–6 | Acquire/release GPIO quarantine | NTSTATUS |
| 7–8 | Acquire (again after a system sleep) / release firmware RTC route; the power key and battery work without it | MALI_RESULT |
| 9 | Wake dispatch | MALI_RESULT |
| 10–11 | Battery trip read/service | MALI_RESULT |
| 12 | Battery provider open/ready, `0xC00002B6` after it left | NTSTATUS |
| 13 | Battery trip notify | NTSTATUS |
| 14 | Battery trip acknowledge | MALI_RESULT |
| 15 | AML alarm notify | NTSTATUS |
| 16–17 | Alarm mark / RTC read at resume or last RTC service | MALI_RESULT |
| 18 | D0 entry | Previous WDF power state |
| 19 | Arm wake | NTSTATUS |
| 20 | D0 quiesce | Target WDF power state |
| 21–23 | Close battery / unregister notification / release hardware | NTSTATUS |
| 24 | Drain power keys | NTSTATUS |
| 25 | Dispatch summary flags | bit 0 known, bit 1 quarantined |
| 26 | Remaining summary | IRQ-source mask, meaningful with slot 25 bit 0 |

MALI_RESULT: 0 OK, 1 invalid, 2 unsupported, 3 busy, 4 timeout, 5 fault,
6 offline. GPIO gate acquisition success with no token records protocol error
while retaining the driver's existing result behavior. No lease tokens, alarm
generations or trip payload are persisted. Interrupt and locked operations only
update fixed atomic slots. Passive timer writes only changed snapshots and tries
at most 16 writes per D0; lifecycle callbacks are not subject to that limit,
and no synchronous hive flush is requested.
