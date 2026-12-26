# Windows desktop SMS backend

Build `Sms.c`, `SmsSim.c` and `SmsPdu.c` as C with the app's ARM64 SDK
26100 flags, including `/MT /utf-8`. Use the static CRT and the existing
`kernel32.Lib`, `User32.Lib`, `AdvAPI32.Lib`, `SetupAPI.Lib`, `cfgmgr32.lib`,
`Ole32.Lib`, `OleAut32.Lib`, `Uuid.Lib` and `mbnapi_uuid.lib`.

## Lifetime and dialog integration

Use the dialog thread for the public API in `Sms.h`. Keep the message
loop running for the private message-only window too. A worker owns
device discovery, synchronous driver I/O and any legacy COM objects.
It posts pointer-free wakes. The dialog thread calls
`SendMessageW(window, message, wParam, lParam)` with the single-line
text and exposes `SmsDisplay(lParam)` only during that call.

| Call | Behavior |
| --- | --- |
| `SmsStart(window, message)` | Start asynchronous discovery. Success means the worker started. Connection failures appear as status lines. |
| `SmsRefresh()` | Request all stored records on each ready SIM. Repeated pending requests coalesce. Reading may mark messages as read. |
| `SmsSendOn(slot, number, text)` | Queue an explicit user send for SIM1 (0) or SIM2 (1). A successful return acknowledges queuing. Wait for `completed` and check `result`. An unready or unregistered line returns `ERROR_NOT_READY` as an HRESULT. |
| `SmsSend(number, text)` | Same as `SmsSendOn(0, number, text)` regardless of the data SIM. |
| `SmsStop()` | Detach the dialog before window destruction and signal cancellation. The worker retains its buffers until I/O unwinds. An already submitted segment may still be transmitted. |

Copy any needed fields of `SMS_DISPLAY` before the handler returns.
`slot` accompanies messages and send completions. Only incoming and
flash messages have `wParam == 1`. The first segment supplies the
stable store index of a multipart message. The dialog can key history
by slot and nonzero index. The backend logs no message contents or
identifiers. The dialog owns and clears its copies.

## Driver and legacy paths

The worker opens the single present `MdmPhoneInterface` with shared
read/write access and probes [SIM status](../MtkWwan/SimIo.h). This
uses the driver's existing caller checks. It never requests an elevation,
a data switch, radio changes, SMS deletion or subscriber information.
The status buffer is cleared after extracting readiness, registration,
generation and SMS event metadata.

- Each usable slot has its own event baseline, receive history, ticket,
  and reassembly pool. Idle polls run every 1.2 seconds. Event increases
  request the indicated one-based index, including the flash sentinel.
  Bursts and missing indices trigger an unread query. A pending indication
  is preserved when a history read finds the same record first.
- Each request carries its slot and the current generation. The worker
  polls a pending ticket every 100 ms, then reads all zero-based offsets.
  A submission is never replayed. A mismatched ticket, failed I/O, removal,
  status loss, remapping, registration loss or a two-minute ticket timeout
  ends the affected send. A fresh user request is required to send again.
- A generation or mapping change clears pending work, incomplete messages,
  queued display content and the affected slot's recent record fingerprints.
  The 128-entry in-memory cache distinguishes index reuse by PDU contents.
  An explicit refresh can restore history after the dialog clears its list.
- Only `ERROR_INVALID_FUNCTION` or `ERROR_NOT_SUPPORTED` from the initial
  SIM status control plus a successful old phone status probe allow MBN.
  Once the SIM control has answered, this session cannot downgrade. Denied
  access, missing devices, multiple interfaces and malformed responses
  leave sending disabled. The legacy path supports SIM1 only.
- Legacy MBN selects the single embedded ACPI network adapter matching
  `MtkMdm.inf` and uses its `NetCfgInstanceId`. The worker subscribes to
  [MBN events](https://learn.microsoft.com/en-us/windows/win32/api/mbnapi/nn-mbnapi-imbnsmsevents)
  and checks the source interface and request IDs across
  [all read batches](https://learn.microsoft.com/en-us/windows/win32/api/mbnapi/nf-mbnapi-imbnsmsevents-onsmsreadcomplete).

The driver in [MbimCore.c](../MtkWwan/MbimCore.c) buffers at most
`MBIM_CORE_SMS_RECORDS` (64) records per list request. Larger stores
can yield truncated history. Only the latest flash PDU is available
between polls.

## Encoding and limits

- The destination accepts 1–20 ASCII digits, an optional leading plus, and
  single spaces or hyphens between digits. An empty SMSC field selects the
  modem default. [SmsSendPdu](https://learn.microsoft.com/en-us/windows/win32/api/mbnapi/nf-mbnapi-imbnsms-smssendpdu)
  receives hex text and the TPDU byte count.
- The [GSM default and extension alphabets](https://www.etsi.org/deliver/etsi_ts/123000_123099/123038/17.00.00_60/ts_123038v170000p.pdf)
  allow 160 septets, or 153 per concatenated part. Escaped characters use
  two septets. Korean and other UCS-2 text allow 70 characters, or 67 per
  concatenated part. Surrogates, binary payloads, compression, port-addressed
  messages and national shift tables are unsupported.
- Each segment may incur a separate charge. The full text is encoded before
  the first submission. Up to 255 parts are sent sequentially. A failed part
  stops the sequence without retries. The completion line reports accepted
  segments. Recipient delivery is unconfirmed.
- [SMS-DELIVER and SMS-SUBMIT](https://www.etsi.org/deliver/etsi_ts/123000_123099/123040/07.02.00_60/ts_123040v070200p.pdf)
  records support numeric and GSM alphanumeric addresses. Reassembly accepts
  8- and 16-bit references, out-of-order parts and duplicates. The pool holds
  255 incomplete parts across senders. Entries older than 30 minutes expire
  on subsequent multipart processing. Conflicting copies of the same part
  discard that group. Reused references can still make messages ambiguous.

## Offline verification

Run `python3 -B PhoneApp/Tests/SmsTest.py` from the Windows repository on the
builder. The host suite exercises synthetic hex and binary PDUs under ASan
and UBSan. A link probe includes all public entry points. Two ARM64 Unicorn
runs exercise the legacy MBN vtables and the dual-SIM IOCTL path with a
deterministic worker and window queue. They cover mixed multipart streams,
reused indices, stale generations, denied access, ticket polling, failed
sends, callback lifetime and shutdown. Unexpected OS imports trap.
Temporary files are scoped to an automatically removed directory under
`~/out`.

The [desktop MBN APIs](https://learn.microsoft.com/en-us/windows/win32/api/mbnapi/nn-mbnapi-imbnsms)
are legacy APIs. Windows service availability, permissions, adapter mapping,
COM marshaling, modem behavior and carrier delivery remain unverified on
hardware. None of these tests starts a Windows service or opens a device.
