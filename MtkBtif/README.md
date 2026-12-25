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
allocation; `VFF_ADDR_H` is written as zero. BTI0 has `_CCA` 0, as the stock
node has no `dma-coherent`: the HAL maps the buffers uncached, and every VFF
access is ordered by DSB.

Stock disables the BTIF IRQ at the GIC in DMA mode (`mtk_btif.c:1506`) and
leaves on the RX IER that `hal_btif_hw_init` has set. Here GSIV 222 is not
connected, and nothing touches the BTIF IER while DMA runs. GSIV 217 runs the
head of `hal_rx_dma_irq_handler` (mask IER, write-one-clear both flags), then
bounded passes of at most 256 bytes advance RPT and the IER is re-enabled.
GSIV 216 runs `hal_tx_dma_irq_handler`: a tail of fewer than eight bytes is
flushed, an empty VFF masks the IER and clears the flag, and a stale flag is
acknowledged. The TX channel clears `INT_EN` by itself when it raises the flag
("HW auto set to 0 when left size >= threshold", Linux `mtk-uart-apdma.c`), so
the flag alone drives the line and `INT_EN` reads zero in every TX interrupt.
Stock does not look at it there. Until 1.0.9.16 the handler returned on a zero
`INT_EN` with the flag still set: from the first sent frame on, the tablet took
about 58,000 interrupts a second, which kept CPU 0 and one big core busy and
both clusters at their highest frequency (measured 12/26/2026).

An advance of the DMA read pointer clears the repeat count. After 512 returns
without progress (stock `MAX_CONTINUOUS_TIMES`), the TX IER is masked until the
next send. Polling can flush a short tail while the IER is masked and leaves the
interrupt flags and retry counter alone.
TX moves the `MtkBtifCore` queue into the VFF as `hal_dma_send_data` does,
including the one retry while a flush runs.

Both lines are exclusive and level-triggered, so an ISR that returns FALSE while
its line is raised is delivered again at once. A line that fires while the owner
is faulted, removed or not started masks both channel IERs and acknowledges both
channels' flags (as the stock completion paths do), and is claimed when its
source was enabled or flagged. FALSE is returned only when the line's source
shows nothing enabled or flagged, or when the lease is not held.

D0 exit switches Bluetooth off at WMT, then stops cleanly only after
`btif_is_tx_complete`/`btif_is_rx_complete` (TX drain waited at most 5 ms):
`DMA_CTRL_DISABLE` for both channels (STOP polled at most 10 ms each), both
interrupt flags cleared as in Linux `mtk_uart_apdma_terminate_all`, BTIF PIO
mode, BTIF IRQs masked. A channel whose EN is still set after STOP gets the
reset that begins the next stock start. As `btif_close` (`mtk_btif.c:1587`),
nothing else is restored; the next start writes the whole controller setup of
`hal_btif_hw_init` again. A fault or removal uses the same steps without the
idle requirement, through the still-mapped windows while the lease is held. The
VFF memory of a channel that not even the hard reset ends is kept for the next
start.

## Start, recovery and shared WMT

BTI0 owns the WMT power-on, which every CONN radio needs. Ten chip resets can
take minutes, so the power callbacks wait for nothing: D0 entry wakes a thread
of the device, as stock runs its chip reset in the `stp_btm` thread
(`wmt_lib.c:2129`). System worker threads are for short work only
([System worker threads](https://learn.microsoft.com/en-us/windows-hardware/drivers/kernel/system-worker-threads)).
The bring-up

1. takes the WCN0 lease, which resets CONN first if the last session did not
   end cleanly,
2. starts the BTIF controller and both APDMA channels,
3. on a new MCU session, polls through `MtkWmtMode.c`: the switch from mandatory
   framing to STP full mode and the rest of the stock `opfunc_pwr_on` and
   `mtk_wcn_soc_sw_init` sequence (see `MtkStpCoreLib/README.md`),
4. reports `WmtReady` to WCN0, which then admits WLAN,
5. sends the WMT Bluetooth function-on and runs the vendor HCI script,
6. reports the Bluetooth child to PnP.

A clean D0 exit and entry in the same MCU session keeps the STP sequence
numbers and skips step 3. A child that resumes waits in its own D0 entry for the
bring-up, at most the 18.5 s of `MAX_FUNC_ON_TIME` (`wmt_lib.h:86`). After that
its D0 entry fails, and the end of the bring-up enumerates the radio again. As in
stock, a rejected function-on or a failed script in step 5 leaves WMT up for
WLAN, FM and GPS; Bluetooth is tried again at the next bring-up.

A lost STP link, a failure before step 4, or a reset request from WCN0 (a
failed WLAN firmware start) or from the Bluetooth stack leads to the whole-chip
reset of `wmt_lib_cmb_rst` (`wmt_lib.c:2349`), at most ten times in a row like
its `RETRYTIMES`. The Bluetooth child leaves its bus and is enumerated again once
the radio is back, so that Windows initializes it from the start
([Bluetooth radio reset and recovery](https://learn.microsoft.com/en-us/windows-hardware/drivers/bluetooth/bluetooth-radio-error-recovery)).
The stack asks for this through `GUID_DEVICE_RESET_INTERFACE_STANDARD`, which
offers the platform-level reset. When the last try fails, the device is marked
failed.

The start record holds REG_DWORD values in the BTI0 `Device Parameters` key:

| Value | Meaning |
|---|---|
| `MtkBtifStage`, `MtkBtifStatus` | The stage that runs (Status 0x103) or that ended the last start. Stage 0, Status 0 is a completed start. |
| `MtkBtifDetail` | Stage 0: 0 for a kept MCU session, else bit 0 and a bit for each non-fatal WMT step that failed (bit number = `MTK_WMT_MODE_STAGE`). Stage 9: WMT step in bits 31-24, `MTK_WMT_STATUS` in bits 23-16 (5 rejected, 6 malformed, 7 no reply), reply bytes in bits 15-0. 6 with 0 reply bytes is a frame that no command asked for, such as a firmware assert. Stage 11: firmware status in bits 15-0, control flags in bits 19-16. Stage 13: opcode in bits 31-16, HCI status in bits 7-0. |
| `MtkBtifInterrupted` | Stage in which the previous start hung or bugchecked, 0 if it returned. |
| `MtkBtifFaults` | Sessions lost and bring-ups that failed since PrepareHardware. A chip reset followed each of them. |
| `MtkBtifFaultStage`, `...Status`, `...Detail` | The first of the last series of them, in the same format. Stage 0 is a session lost while running. Its detail is the last STP header, low byte first (channel 5 in bits 14-12 is the text of a firmware assert), or with Status 0x800001B6 who asked for the reset: 1 WCN0, 2 the Bluetooth stack. |
| `MtkBtifAssert` | REG_BINARY. The text of the firmware assert behind that fault (file, line, task), as far as it had arrived. Absent for any other fault. |

The stages are 2 resources, 3 WCN0 interface, 4 interrupts, 5 DMA, 12 interrupt
connect, 6 lease, 7 controller and APDMA start, 8 MCU session, 9 WMT, 10 HCI,
11 Bluetooth function-on, 13 vendor script, 14 Bluetooth child. A start that ends
at 10 or later runs without Bluetooth. `MtkBtifWmtDiag` holds the controller and
APDMA registers of the fault record (`MTK_BTIF_WMT_DIAG`), `MtkBtifVendorDiag`
the last vendor script (`MTK_BT_VENDOR_DIAG`). Windows writes these values to
disk with the rest of the hive. The driver asks for it once for each device
start, as the first bring-up begins, and does not wait for it: `ZwFlushKey`
writes the whole hive, in a thread of its own. `MtkBtifAttempt` and
`MtkBtifStartCleanupStatus` are left over from versions before 1.0.9.9 and no
longer read or written.

Build the unsigned ARM64 SYS using the existing WDK on the builder:

```sh
python3 Windows/MtkBtif/build.py --prototype --output-dir Windows/Build/btif-fifo-dev
```

Use a new output directory. The target links the KMDF 1.33 driver and HCI
adapter, checks the PE checksum, entrypoint and loader imports, and copies the
ACPI parent INF. The BTHX child has the Microsoft compatible ID and answers the
version and capability queries itself. HCI reads and writes wait in its manual
queues. None of its queues is power managed, and the default queue is sequential,
which keeps the packets in order. A read completes when a packet of its type has
arrived. A write completes when STP takes its frame and TX service succeeds.
A DMA error during that service reaches the BTHX write before the session
recovers. STP takes a frame before its peer ACKs, as `__bt_write` does
(`stp_chrdev_bt.c:432`). STP holds one frame at a time, so the next write waits
for the ACK. BthMini cancels queued requests when the child leaves D0 or its
bus after losing the session.

The link is shared with WMT, WLAN control, FM and GPS, so it never waits for a
reader. As in stock, each frame is acknowledged, 16 KiB of packets wait for the
reads, and a packet that no longer fits is dropped (`stp_process_packet`,
`stp_core.c:1364-1418`; `stp_add_to_rx_queue`, `:960`). The child's D0 entry
empties the queues, as `BT_open` does (`stp_exp.c:226`).

Run the native checks on the builder:

```sh
python3 Windows/MtkBtif/test-owner.py
python3 Windows/MtkBtif/test-build.py
```

The owner check runs the production callbacks, the PDO creation and the HCI
adapter through BTHX requests, plus FIFO/STP code under ASan/UBSan. A chip model
answers the stock WMT power-on, the Bluetooth function control and the vendor
script byte by byte, acknowledges STP frames and loses its session on a CONN
reset. The check covers resource validation, WCN0 query and lease failures, every
WMT step failure, split frames, the interrupt budget, packet order under nested
completions, full packet queues, the start record after a crash in each stage, a D0
exit at every step of the bring-up, chip resets asked for by the link, WCN0 and
the stack, same-session resume and surprise removal. The simulated registers
require an active WCN0 lease on every read and write; outside an Access callback
only the lease-held quiet and halt registers may be touched. An APDMA model moves
VFF bytes, raises the threshold flags and simulates stuck reset, stop and flush.
Current result: 5,837,703 checks.

## HCI packet adapter

`HciTransport.c` binds to `MtkWmtMode.Link` after the MCU enters STP full mode, then maps the Bluetooth H4 byte stream on channel 0 to WDK `BTHX_HCI_READ_WRITE_CONTEXT` command, event and ACL buffers. It does not send HCI using the startup-only mandatory framing. The channel and
payload framing follow `__bt_write` and `BT_read` in the board's
`bt_drv_connac1x.ko` (SHA-256
`f64d70ae7dd1351d7370683fb69f76860db0bb81abe431aca3804b744b86b73c`).
The adapter reassembles packets across STP frames, preserves queue order within
each BTHX packet type and reports byte counts with the H4 indicator removed.
An ACL packet including its HCI header is limited to 1995 bytes by the STP
transmitter. A packet without room in the 16 KiB queue of its type is dropped as
a whole, which keeps the H4 stream in step. The KMDF owner serializes
HCI with STP. The start sends the WMT Bluetooth
function-on command and waits up to two seconds for the firmware status and
the STP/FIFO queues to drain. The function ID `0` matches `WMTDRV_TYPE_BT=0` in the tablet kernel-reference
`wmt_exp.h` at commit `a71515dbaf0d539ffb36416f14186dad17eef743` (header SHA-256
`47d802fc0fe3df51d87dd35ce67c511ca970c7e4de5a06f340ae088be1af2054`).

`MtkBtBthxRequest` answers the version and capability requests, which need no
session, and checks the packet type, length and buffers of a read or write
before it waits in its queue. A read that finds too short a buffer leaves the
packet in the queue. A write that STP cannot take yet changes nothing.
The capability reply advertises `ScoSupportHCIBypass` with one SCO channel, as the [BTHX capability contract](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/bthxddi/ni-bthxddi-ioctl_bthx_query_capabilities) requires; any other reply keeps the Bluetooth stack from loading. Idle and wake are not advertised. HCI SCO data is never carried on this transport: MT6789 voice uses the controller's CVSD/mSBC packet SRAM (`mtk-btcvsd-snd`, 0x18050000 and 0x18080000, GSIV 439), so the HFP audio endpoint must consume `GUID_DEVINTERFACE_BLUETOOTH_HFP_SCO_HCIBYPASS` and use MtkConn's sideband CVSD-to-PCM interface for narrowband audio. ACL traffic (pairing, A2DP, HID, BLE) does not depend on it. The child PDO carries the internal container ID `{00000000-0000-0000-ffff-ffffffffffff}` so the radio belongs to the computer. The WMT function-on path has host coverage only; firmware acknowledgement, signed package installation, Windows loading and RF exchange remain unverified.

To build an ARM64 static library and check the same object code on the builder:

```sh
Resources/Scripts/with-build-lock MT6789 'Verify BTIF HCI' -- \
  ../.venv/bin/python Windows/MtkBtif/test-hci.py --output-dir Windows/Build/btif-hci-dev
```

The ARM64 test executes the production adapter over STP full mode and the WDK packet layout, STP parser/encoder and BTIF FIFO code with simulated registers. It verifies exact full-mode transmit bytes, split and
coalesced input, ACL size limits, short reads, full queues, the flush for a new
reader, stale epochs after teardown, BTHX buffer sizes, the WMT function
control and a transmit failure after a partial FIFO transfer.

## Controller initialization

The owner obtains the probed A-die from WCN0 under its active BTIF token. After every WMT function-on it runs the six stock HCI initialization commands before accepting BTHX traffic, as the stock HAL does at each open. It selects the radio parameters for MT6631 or MT6635.

The driver reads this tablet's controller identity from `nvdata:/APCFG/APRDEB/BT_Addr` during PrepareHardware without waiting for disk arrival. The six-byte `BdAddr` value under BTI0 persists that identity in most-significant-byte-first order. An unavailable stock record falls back to the stored address or a generated unicast address. `MtkBtifVendorDiag` records the detected A-die, address source and number of completed commands. Pairing and headset audio need device verification.

## Shared CONN power domain

`MtkConnPower.c` follows the tablet stock WMT driver’s CCIF4 clock and SCPSYS
runtime power path (`mtk-scpsys.c`, `mtk-scpsys-mt6789.c`). It turns on the first
power switch and the second one 50 us after the first has reported, enables the
clock, ends the isolation, releases the reset and then opens the bus
protections. Power-off closes the protections, isolates, asserts the reset, gates
the clock and turns off both switches. A shutdown timeout retains ownership for a
retry. An already-powered island is left to its existing owner.

The caller serializes power transitions, prepares the parent clocks and supplies,
and provides a contiguous 5 MiB firmware reservation aligned to 16 MiB below
2 GiB. The owner programs and verifies the firmware and peripheral address
windows before enabling CCIF4, and restores the previous fields after
power-off. A timeout leaves the firmware reservation pinned until Stop
succeeds. Bluetooth, Wi-Fi and other CONN users must be drained before shutdown.
For the third window SPM0 reads the firmware's reserved CCCI records and
decodes the LK tables with the modem driver's parser. As in MT6789
`consys_emi_set_remapping_reg` and `get_smem_phy_start_addr`, a nonempty
`RAW_MD_CONSYS` region supplies the AP physical address. The WCN0 power
sequence puts bits 35 through 16 into INFRACFG 0x39c bits 19 through 0,
and restores the inherited field at shutdown. The AP never maps this
region here. Without a validated region or with a V1 power provider,
WCN0 leaves the register alone.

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

Run the ARM64 client with the firmware broker, the CONN rail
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
before reporting success. Each step waits at most the 2 s of
`WMT_LIB_RX_TIMEOUT` (`wmt_lib.h:72`). The sequence
excludes other WMT function controls while HCI and shared data can proceed.
After an ambiguous transaction the driver blocks more temperature requests
on that MCU session because late replies have no transaction ID.

Run test-owner.py for transport and client concurrency checks. The platform
test Tests/test-stock-radio-thermal.py takes the extracted vendor_dlkm
directory and effective DTB. It checks the original command and event bytes,
the three calls and all 256 temperature byte conversions. The tests model
radio traffic. Physical radio and temperature readings remain unverified.
