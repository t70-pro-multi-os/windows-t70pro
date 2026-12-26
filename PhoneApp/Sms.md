# Windows desktop SMS backend

Build `Sms.c` and `SmsPdu.c` as C with the app's ARM64 SDK 26100 flags,
including `/MT /utf-8`. Link the static CRT and `kernel32.Lib`, `User32.Lib`,
`AdvAPI32.Lib`, `SetupAPI.Lib`, `Ole32.Lib`, `OleAut32.Lib`, `Uuid.Lib` and
`mbnapi_uuid.lib`. The dialog gets structured message details through `SmsDisplay` during notification. Borrowed fields expire when it returns.

## Lifetime and notifications

Call all four functions on the window's STA between COM initialization and
shutdown. Keep the normal thread message loop running, including messages
for the backend's private message-only window.

| Call | Behavior |
| --- | --- |
| `SmsStart(window, message)` | Select the single present ACPI network adapter with hardware ID `ACPI\HANA67B8` and service `MtkMdm`. Open its `NetCfgInstanceId` through the MBN manager, require GSM PDU send and receive support, then subscribe. No automatic history read or send. |
| `SmsRefresh()` | Request all stored messages. A read already in progress queues the refresh and returns `S_FALSE`. The modem may mark messages as read. Each explicit refresh can display the same history again. |
| `SmsSend(number, text)` | Call only for an explicit user send. `S_OK` means the first segment was submitted. A second simultaneous send returns `HRESULT_FROM_WIN32(ERROR_BUSY)`. |
| `SmsStop()` | Call before destroying the receiving window. Discard pending work, unadvise and release COM objects. An already submitted segment may still be transmitted. |

Immediate errors are returned to the caller. Asynchronous results arrive
on the STA via `SendMessageW(window, message, wParam, lParam)`. Copy the
borrowed single-line UTF-16 string during the handler. Only new incoming
and flash messages have `wParam == 1`. History, errors and send results
have zero. No message content or identifiers are logged or persisted by
the backend. Its queue, outgoing PDUs and incomplete messages are held
in memory and cleared on stop. The GUI owns any copies it makes.

The [MBN event subscription](https://learn.microsoft.com/en-us/windows/win32/api/mbnapi/nn-mbnapi-imbnsmsevents)
covers every interface. The sink filters by interface, takes a local copy
of the decoded messages and posts a pointer-free wakeup to the STA. The
STA checks request IDs and handles [all read batches](https://learn.microsoft.com/en-us/windows/win32/api/mbnapi/nf-mbnapi-imbnsmsevents-onsmsreadcomplete).
A store change requests the indicated index or unread messages if the
index is unavailable. MtkMdm's store-status query can return only the
full flag even after a new-message indication. Flash messages come directly
from the event. No SMS configuration, deletion, radio or SIM changes are requested.

The current `MtkWwan/MbimCore.c` stores at most `MBIM_CORE_SMS_RECORDS`
(64) records for a list request. The GUI can receive all pages supplied
by Windows, but a larger modem store may yield a truncated history.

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
builder. It uses the existing toolchain and Unicorn environment. The host
suite runs synthetic PDU cases with ASan and UBSan. A link probe keeps
all four production entry points. A separate ARM64 image exercises the
backend with SDK vtables, synthetic callbacks and a simulated UI queue.
The existing emulator traps any attempted OS imports. Temporary files
are scoped to an automatically removed directory under `~/out`.

The [desktop MBN APIs](https://learn.microsoft.com/en-us/windows/win32/api/mbnapi/nn-mbnapi-imbnsms)
are legacy APIs. Windows service availability, permissions, adapter mapping,
COM marshaling, modem behavior and carrier delivery remain unverified on
hardware. None of these tests starts a Windows service or opens a device.
