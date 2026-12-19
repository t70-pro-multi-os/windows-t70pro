# BTIF FIFO driver

The KMDF driver owns the tablet BTIF resources declared by `RadioBtif.asl`.

| DT/ACPI index | Resource |
|---|---|
| reg 0 | 0x1100c000 / 0x1000 |
| reg 1 | 0x10217b00 / 0x80 |
| reg 2 | 0x10217b80 / 0x80 |
| IRQ 0/1/2 | GSIV 222 / 216 / 217, level, exclusive |

`HANA6795` is the board's development hardware ID. All three ranges and IRQs
are checked before mapping.

## DMA mode

The stock `mtk_btif.h` sets `ENABLE_BTIF_TX_DMA` and `ENABLE_BTIF_RX_DMA`, and
`hal_dma_set_default_setting` in `btif_dma_plat.c` maps reg/IRQ index 1
(0x10217b00, GSIV 216) to the APDMA TX channel and index 2 (0x10217b80,
GSIV 217) to RX. `BtifDma.c` follows `btif_dma_plat.c`: after `MtkBtifCore`
starts the controller it runs `_btif_tx_dma_setup` then `_btif_rx_dma_setup`
(warm reset with ten 100 us polls and the stock hard reset, VFF address,
length, WPT/RPT and thresholds `8192 - 7` and `1`, TX IER off and RX IER on,
channel enable, BTIF `DMA_EN`). Each direction has an 8 KiB KMDF common buffer
from a packet-profile (32-bit) DMA enabler, matching the stock `GFP_DMA32`
allocation; `VFF_ADDR_H` is written as zero. BTI0 has no `_CCA`, so the
buffers are treated as non-coherent and every VFF access is ordered by DSB.

Stock disables the BTIF IRQ at the GIC in DMA mode. Here the BTIF IER stays
masked in hardware, `MtkBtifCore`'s IER writes go to a shadow, and byte FIFO
access is refused, so GSIV 222 stays quiet. GSIV 217 runs the head of
`hal_rx_dma_irq_handler` (mask IER, write-one-clear both flags), then bounded
passes of at most 256 bytes advance RPT and the IER is re-enabled. GSIV 216
runs `hal_tx_dma_irq_handler`: a tail of fewer than eight bytes is flushed and
waited for at most 1 ms instead of refiring, an empty VFF clears the flag and
masks the IER, and a stale flag is acknowledged. Either line that returns 512
times without progress (stock `MAX_CONTINUOUS_TIMES`) fails the device. TX
moves the `MtkBtifCore` queue into the VFF as `hal_dma_send_data` does
(including the one retry while a flush runs); a BTHX write completes once its
frame has entered the VFF. RX backpressure masks both channel IERs and skips
TX until a completed read resumes and drains the VFF.

All three lines are exclusive and level-triggered, so an ISR that returns
FALSE while its line is raised is delivered again at once. A line that fires
while the owner is faulted, removed or not started masks the BTIF IER and
both channel IERs and acknowledges both channels' flags (as the stock
completion paths do), and is claimed when its source was enabled or flagged.
A paused pass acknowledges nothing, since the resume needs the flags; a source
found enabled behind the pause fails the device and is masked and claimed.
FALSE is returned only when the line's source shows nothing enabled or
flagged, or when the lease is not held.

D0 exit stops cleanly only after `btif_is_tx_complete`/`btif_is_rx_complete`
(TX drain waited at most 5 ms), then `DMA_CTRL_DISABLE` for both channels
(STOP polled at most 10 ms each) and BTIF PIO mode before `MtkBtifCore`
restores its controls. Faults and removal use the same steps without the idle
requirement, through the still-mapped windows while the lease is held. The
common buffers are freed only after both channels report EN clear; a channel
that will not stop keeps them (BTIF no longer requests DMA) and blocks reuse.

The driver acquires BTIF access from WCN0 at D0 entry. WCN0 holds its power
lock around bounded register operations. BTIF's passive interrupt lock
serializes FIFO access, STP decoding, and teardown. On a fresh MCU boot, BTIF
polls the FIFO until WMT confirms the switch from mandatory framing to full
mode 4 and the first full-mode exchange is acknowledged. The driver releases
both locks between polls. It retains the link sequence numbers across a clean
D0 exit and entry with the same MCU session.

When WCN0 or BTIF is removed, the driver retires its lease before unmapping.
A failed or uncertain stop leaves clock recovery to WCN0 after CONN isolation.

Build the unsigned ARM64 SYS using the existing WDK on the builder:

```sh
python3 Windows/MtkBtif/build.py --prototype --output-dir Windows/Build/btif-fifo-dev
```

Use a new output directory. The target links the KMDF 1.33 driver and HCI
adapter, checks the PE checksum, entrypoint and loader imports, and copies the
ACPI parent INF. The driver creates a BTHX child with the Microsoft compatible
ID and handles static version/capability queries. Event/ACL reads and HCI writes use non-power-managed manual queues. The ISR
completes reads when channel-zero HCI packets arrive and writes when their full
STP frame drains into the BTIF FIFO. D0 exit and removal close the HCI epoch and
fail queued requests; a clean same-session resume opens a new epoch. Radio
firmware startup and RF power ownership are not connected, so these queues do
not establish a usable Bluetooth radio by themselves.

Run the native checks on the builder:

```sh
python3 Windows/MtkBtif/test-owner.py
python3 Windows/MtkBtif/test-build.py
```

The owner check runs the production callbacks, PDO creation, BTHX child forwarding and the actual HCI adapter through read/write queue requests, plus FIFO/STP code under ASan/UBSan. It exercises resource validation, WCN0 query and lease failures,
mode negotiation and timeout, split frames, the interrupt budget, idle
register restoration, same-session resume, surprise removal, BTHX PDO creation,
compatible ID, non-power-managed queues, IOCTL forwarding, cancellation,
power-exit queue draining and HCI epoch rebinding. The simulated registers
require an active WCN0 lease on every read and write; outside an Access
callback only the lease-held quiet and halt registers may be touched. An APDMA
model moves VFF bytes, raises the threshold flags and simulates stuck reset,
stop and flush. Current result: 205,942 assertions under ASan/UBSan.

## HCI packet adapter

`HciTransport.c` binds to `MtkWmtMode.Link` after the MCU enters STP full mode, then maps the Bluetooth H4 byte stream on channel 0 to WDK `BTHX_HCI_READ_WRITE_CONTEXT` command, event and ACL buffers. It does not send HCI using the startup-only mandatory framing. The channel and
payload framing follow `__bt_write` and `BT_read` in the board's
`bt_drv_connac1x.ko` (SHA-256
`f64d70ae7dd1351d7370683fb69f76860db0bb81abe431aca3804b744b86b73c`).
The adapter reassembles packets across STP frames, preserves queue order within
each BTHX packet type and reports byte counts with the H4 indicator removed.
An ACL packet including its HCI header is limited to 1995 bytes by the STP
transmitter. RX backpressure preserves a complete packet and reports the
consumed prefix so the caller can retain the suffix. A partial TX acceptance
requires stream recovery. The KMDF owner now serializes HCI with STP and binds the BTHX read/write
queues. After full-mode negotiation, D0 startup sends the WMT Bluetooth
function-on command and waits up to two seconds for the firmware status and
the STP/FIFO queues to drain. The function ID `0` matches `WMTDRV_TYPE_BT=0` in the tablet kernel-reference
`wmt_exp.h` at commit `a71515dbaf0d539ffb36416f14186dad17eef743` (header SHA-256
`47d802fc0fe3df51d87dd35ce67c511ca970c7e4de5a06f340ae088be1af2054`).

`MtkBtBthxRequest` processes static version/capability requests before the
BTIF session exists, since the Bluetooth child receives them before D0.
The BTHX child forwards static queries and HCI data through non-power-managed
parent queues; HCI data still requires an active BTIF session. The adapter validates
the WDK version, capabilities and packet buffers. Packet reads preserve data when their buffers are too short. An
accepted write reports pending until `MtkBtBthxService` moves its whole STP
frame into the BTIF FIFO. Shared WMT frames queued earlier are included in the
bytes ahead of the write. Cancellation completes the request without
replaying the packet and lets its already-enqueued frame drain in order.
The capability reply advertises `ScoSupportHCIBypass` with one SCO channel, as the [BTHX capability contract](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/bthxddi/ni-bthxddi-ioctl_bthx_query_capabilities) requires; any other reply keeps the Bluetooth stack from loading. Idle and wake are not advertised. HCI SCO data is never carried on this transport: MT6789 voice uses the controller's CVSD/mSBC packet SRAM (`mtk-btcvsd-snd`, 0x18050000 and 0x18080000, GSIV 439), so the HFP audio endpoint must consume `GUID_DEVINTERFACE_BLUETOOTH_HFP_SCO_HCIBYPASS` and use MtkConn's sideband CVSD-to-PCM interface for narrowband audio. ACL traffic (pairing, A2DP, HID, BLE) does not depend on it. The child PDO carries the internal container ID `{00000000-0000-0000-ffff-ffffffffffff}` so the radio belongs to the computer. The WMT function-on path has host coverage only; firmware acknowledgement, signed package installation, Windows loading and RF exchange remain unverified.

To build an ARM64 static library and check the same object code on the builder:

```sh
Resources/Scripts/with-build-lock MT6789 'Verify BTIF HCI' -- \
  ../.venv/bin/python Windows/MtkBtif/test-hci.py --output-dir Windows/Build/btif-hci-dev
```

The ARM64 test executes the production adapter over STP full mode and the WDK packet layout, STP parser/encoder and BTIF FIFO code with simulated registers. It verifies exact full-mode transmit bytes, split and
coalesced input, ACL size limits, short reads, both queue pressure paths,
partial writes, and stale epochs after teardown. It also checks BTHX buffer
sizes, delayed FIFO completion, WMT ordering, cancellation, and transmit
failure after a partial FIFO transfer.

## Controller initialization

With the V3 BTIF interface, the owner obtains the probed A-die from WCN0 under its active BTIF token. On a fresh MCU session it waits for the WMT function-on response and runs the six stock HCI initialization commands before accepting BTHX traffic. It selects the radio parameters for MT6631 or MT6635. The V2 provider continues to use the existing WMT start path. A clean same-session resume reuses the configured controller.

The six-byte `BdAddr` value under the BTI0 device key holds the Windows controller identity in most-significant-byte-first order. A missing or invalid value is replaced with a locally generated unicast address and flushed before the first controller command. At stage 13, `MtkBtifDetail` records the opcode in bits 31–16 and the HCI status in bits 7–0. `MtkBtifVendorDiag` records the detected A-die, address source and number of completed commands. Pairing and headset audio need device verification.

## Shared CONN power domain

`MtkConnPower.c` follows the tablet stock WMT driver’s CCIF4 clock and SCPSYS
runtime power path. It waits for both SPM status registers, releases the island
reset before opening the three bus protections, and closes the protections
before power-off. A shutdown timeout retains ownership for a retry. An
already-powered island is left to its existing owner.

The caller serializes power transitions, prepares the parent clocks and supplies,
and provides a contiguous 5 MiB firmware reservation aligned to 16 MiB below
2 GiB. The owner programs and verifies the firmware and peripheral address
windows before enabling CCIF4, and restores the previous fields after
power-off. A timeout leaves the firmware reservation pinned until Stop
succeeds. Bluetooth, Wi-Fi and other CONN users must be drained before shutdown.
The CCCI owner still supplies the modem-sharing window.
Run the SPM and INFRACFG model on the builder from the repository root:

```sh
cc -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
  -I Silicon/MediaTek/MediaTekPkg/Include \
  Silicon/MediaTek/MediaTekPkg/Library/MtkStpCoreLib/MtkConnPower.c \
  Platforms/Teclast/t70proPkg/Tests/MtkConnPowerTest.c \
  -o /tmp/woa-conn-power-test
/tmp/woa-conn-power-test
```

## CONN PMIC access from Windows

MtkConn reaches the CONN PMIC rails through the shared lease client in
`Windows/MtkSpm/PmicLease.c` (the same client MtkAudio uses for its codec
leases), at `PASSIVE_LEVEL` through the firmware PRM broker. Windows 11 24H2
or later provides the PRM interface. The firmware accepts the CONN rail fields
used by the stock MT6631 and MT6635 sequences and shares WACS arbitration with
UFS, SD and keys. The lease stays held until the broker has observed each
changed field restored. A lost response during a register operation keeps the
module locked because the outcome of the accepted operation can be unknown.

The board owner still needs to supply GPIO callbacks, coordinate CONN clock
and firmware memory ownership, and attach the power sequence to the KMDF D0
lifecycle. Run the ARM64 client with the firmware broker, the CONN rail
sequencer and simulated PMIC registers on the builder:

```sh
../.venv/bin/python Windows/build.py --pmic-prm-test
```

## Connectivity temperature

Version 1.0.9.0 publishes a kernel-only temperature request to MtkThermal
0.1.5.0. The stock consys zone uses CNTS (HANA679C channel 0x300) and
TCNS in RadioBtif.asl. Only a running shared BTIF session can supply a
sample. A request cannot power on Bluetooth or claim a second DMA queue.

The BTIF owner sends WMT opcode 0x11 on the existing STP channel. It enables
measurement, reads a signed-magnitude Celsius byte, then disables measurement
before reporting success. Each step is bounded to 150 ms. The sequence
excludes other WMT function controls while HCI and shared data can proceed.
After an ambiguous transaction the driver blocks more temperature requests
on that MCU session because late replies have no transaction ID.

Run test-owner.py for transport and client concurrency checks. The platform
test Tests/test-stock-radio-thermal.py takes the extracted vendor_dlkm
directory and effective DTB. It checks the original command and event bytes,
the three calls and all 256 temperature byte conversions. The tests model
radio traffic. Physical radio and temperature readings remain unverified.
