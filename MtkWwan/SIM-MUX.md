# Cellular UART2 multiplexer

`SimMux.c` handles the byte stream between CCCI UART2 and two independent AT
engines. It receives no CCCI header. The existing control transport strips
the 16-byte header on RX channel 10 and adds it on TX channel 12, queue 5.
No additional device interface, user-supplied AT command or change of caller
permissions is involved.

## Channel assignment

The stock vendor service in `/etc/init/gsm0710muxd.rc` selects
`/dev/ttyC0 -f 512 -n 8 -m basic`. In `/bin/gsm0710muxd`, the dual-SIM
path at 0x107d0 and 0x10880–0x108c4 indexes 16-byte records from 0x180e0.
Each record holds a 32-bit DLCI, a 32-bit frame size and a relocated pointer.
The first single-SIM name at 0x18018 belongs to a different table.
The RIL channel grouping (`RfxChannelManager`, 0x14c3e8 in
`libmtk-ril.so`) selects the notification pipe and the first command pipe
per slot. Read the numeric DLCI from the record, eight bytes before the
name relocation.

| SimIo slot | RIL channel | Name under /dev/radio | Relocation target | DLCI | Direction |
| --- | --- | --- | --- | --- | --- |
| 0 | 0 | pttynoti | 0x18108 | 2 | Events to Urc |
| 0 | 1 | pttycmd1 | 0x18118 | 3 | Commands and replies |
| 1 | 12 | ptty2noti | 0x181b8 | 7 | Events to Urc |
| 1 | 13 | ptty2cmd1 | 0x181c8 | 8 | Commands and replies |

Only these four pipes and control DLCI 0 are opened. This leaves the
additional command pipes, ATCI and the shared network pipes unmapped.
The observations above are static firmware evidence. The vendor executable
was read through a pipe from the existing EROFS image.

## Bringing up the link

1. With the modem newly booted and UART2 in raw mode, set `Context`,
   `Write`, `Receive` and optionally `Urc`. Call `SimMuxStart` once under
   the same control lock used for the AT engines. The function preserves
   the callbacks. Never use it to retry on an already multiplexed port.
2. Start AT synchronization on `+EIND: 128`. If the event has not arrived
   after 1.5 s, send one `AT` probe. If it fails, keep the 10 s readiness
   deadline and both regular attempts. After a successful probe, send
   `ATE0` and `AT+CMUX=0,0,5,512`, each terminated by CR. The transport
   leaves profile reset, PIN handling and per-slot initialization to the
   existing control layer. The basic-mode formatter at 0x11fd4 takes speed
   code 5 from 0x1c02c and N1 from the service's frame-size argument. The
   branch at 0x120d8 is for advanced mode. See
   [TS 27.007, +CMUX](https://www.etsi.org/deliver/etsi_ts/127000_127099/127007/18.07.00_60/ts_127007v180700p.pdf#page=30).
3. The stock `chatCmux` path at 0x122fc recognizes `+CMUX: READY`.
   A final `OK` with READY starts framing immediately. An OK alone starts
   the older modem's one-second settling interval (0x1269c–0x126e8).
   READY or a start flag can end this interval early.
4. Send SABM with P set on DLCIs 0, 2, 3, 7 and 8 in order. Each requires
   its own UA with F set. T1 is 100 ms and N2 is three retries. Unsolicited,
   duplicate, malformed and out-of-order acknowledgements cannot open the
   next channel. Data is delivered only after the full set is established.
   See [TS 27.010 §§5.4, 5.7 and 5.8](https://www.etsi.org/deliver/etsi_ts/127000_127099/127010/17.00.00_60/ts_127010v170000p.pdf).

## Transport contract

Call `SimMuxFeed` with each UART2 payload. Call `SimMuxTick` at
`SimMuxDeadline`, an absolute monotonic millisecond value or `UINT64_MAX`
when idle. Recheck readiness and deadlines after input and timer work.
Include the active AT engines' deadlines in the driver's next wake-up.

- `SimMuxSlots() == 0` keeps both AT engines stopped. Inspect
  `SimMuxFailed` to distinguish negotiation from a terminal failure.
- `SimMuxSlots() == 1` gives the original raw stream to slot 0. This is
  safe before CMUX was queued or upon an explicit rejection before either
  positive marker. The original engine can retry synchronization if the
  initial probes received no reply. Raw writes retain the 1024-byte
  CCCI limit.
- `SimMuxSlots() == 2` permits both engines to start. This reports the
  negotiated transport only. SIM presence, registration and service
  availability still require evidence for each slot.
- `Receive` gets replies on the command pipe. With `Urc` set, event
  fragments go to a separate per-slot parser. Otherwise they use
  `Receive`. Buffers are valid only during the callback. Either callback
  can call `SimMuxWrite` immediately because TX storage is independent.
  The lower `Write` callback must copy the entire buffer and return true,
  or enqueue nothing and return false. It cannot reenter the multiplexer.

The basic-mode decoder handles split and concatenated frames, repeated
or shared flags and embedded 0xf9 payload bytes. The second length octet
contains the full upper length bits. UIH checks the header only. UI also
checks the payload. Bad frames are discarded and a partial frame expires
after one second. The header checks in the host test match the stock FCS
table at 0x6dcb and the transmit path at 0xc468–0xc4d0.

DLCI 0 handles modem status, aggregate flow control, TEST, close-down and
unsupported-command replies. `SimMuxWrite` rejects a paused channel and
splits longer writes into UIH frames of at most 512 information bytes.
The transport never retries user data. A failed first write returns false.
A failed write after sending a prefix stops the session to prevent the
next command from completing that prefix.

After startup, DISC or DM on a slot's DLCI stops that slot's requests and
drops its old subscriber and bearer state. The driver tries to reopen the
closed pipe and queries the subscriber once both pipes are online. After
the retry limit, a peer SABM can still reopen the pipe. The other slot
continues to use its own pipes.

A missing CMUX final result, a contradictory reply after acceptance,
exhausted startup retries, loss of DLCI 0, multiplexer close-down or an
unsent control-channel reply stops the session. Recovery from those faults
requires a fresh modem boot before `SimMuxStart`.

## Offline checks

Build the isolated test from `MtkWwan` with a scratch directory under
`~/out`. It uses a synthetic peer, fixed SABM/UA vectors and a second FCS
implementation. Coverage includes all payload lengths 1–512, every split
of a full-size frame, binary flags, simultaneous slot traffic, immediate
writes from both receive callbacks, flow stops, timeouts, malformed inputs
and queue failures.

```sh
(
    set -eu
    export TMPDIR
    TMPDIR=$(mktemp -d "$HOME/out/t70-simmux.XXXXXXXX")
    trap 'rm -f "$TMPDIR/SimMuxTest" && rmdir "$TMPDIR"' EXIT
    clang -std=c11 -O1 -g -Wall -Wextra -Werror -pedantic \
        -fsanitize=address,undefined -fno-sanitize-recover=all \
        SimMux.c Tests/SimMuxTest.c -o "$TMPDIR/SimMuxTest"
    "$TMPDIR/SimMuxTest"
)
```

Host checks and compilation for the Windows ARM64 kernel do not establish
that the physical modem will accept these DLCIs, register either SIM or
route every carrier service on the selected pipes. No device or line was
used for this qualification.
