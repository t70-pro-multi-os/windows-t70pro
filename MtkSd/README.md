# MT6789 Windows SDPORT driver

The portable C cores issue MSDC1 commands and drive read and write DMA
through an MMIO interface. SDPORT identifies the card and reads its replies.
The `SDC1` / `HANA6792` ACPI node provides card detection, pin configuration
and clock gates for the Windows host. The stock DTB identifies
`/soc/mmc@11240000` as `mediatek,mt6789-mmc`, with a four-bit SD bus.

## Command transport

`SdCommand.c` encodes MSDC command and data fields, acknowledges only
command status, and normalizes the response for SDPORT. It checks DAT0
after the response to commands with busy signaling. The caller serializes
the command and data paths and supplies a deadline and another service
opportunity while DAT0 stays low. A canceled, removed, or software-timed-out
command requires a controller reset before the slot can issue another command.

Run `CC=gcc python3 Windows/MtkSd/test-command.py` on the builder. It checks
all command indices and response formats, isolated command and data status,
DAT0 busy release, error precedence, and command reuse after recovery.

## Host setup

`SdHost.c` resets the slot, sets the card clock divider, and switches
between one-bit and four-bit bus widths. Every data request programs its
own data timeout before the command goes out (`MtkSdSetDataTimeout`, Linux
`msdc_set_timeout`): 100 ms for a read and 3 s for a write, the values the
mmc core's `mmc_set_data_timeout` gives SDHC and SDXC cards and the limit
it gives older cards, counted in the card clock then running.

The SD clock method `SCOP` opens the bus clock (0), gates the MSDC1 source
and selects its fastest live parent (1), opens the source (2) and closes both
(3). `SCFR` reports the rate. With MSDCPLL_D2, 192 MHz, a request for 400 kHz
gives 400 kHz, 25 MHz gives 24 MHz, 50 MHz gives 48 MHz, 100 MHz gives 96 MHz
and 208 MHz gives 192 MHz. Without a usable `SCFR` answer the dividers are those
of the 26 MHz oscillator that firmware without the method selects. `SDTC`
sets the sampling registers in EMMC_TOP during a host reset, and the slot
writes the tuned delays there (`MtkSdSetSampling`). `SDCD` reports the
active-high GPIO7 level or returns 2 when the pin state cannot be read. The
caller must stop the card clock and retire commands and DMA before the
source is gated.

Run `CC=gcc python3 Windows/MtkSd/test-host.py` for controller timing and
reset checks, and `python3 Windows/MtkSd/test-acpi.py` to exercise the
compiled AML and check its write addresses and masks under ACPICA.

## DMA

`SdDma.c` uses the MediaTek descriptor layout and DMA registers in
`drivers/mmc/host/mtk-sd.c`: a general descriptor, its zeroed terminator and
up to 1,024 linked buffer descriptors, one for each segment, with 24-bit
lengths and 36-bit addresses as in the stock driver (`msdc_dma_setup`).
Addresses and lengths are multiples of four. The checksum covers the first
16 bytes of each descriptor. Invalid maps are rejected before the descriptor
table or registers are changed.

The host owns the noncoherent cache synchronization, MMIO barrier and
interrupt serialization. Arm with a valid DMA map and clocks, then start
after the command response succeeds. Service the data interrupt or the
request's cancel, removal or timeout through `MtkSdUpdateDma`. Keep
the mappings until STOP has cleared and the engine reports inactive. The
first terminal result releases that request's DMA ownership. If STOP
stalls for 20 ms, `MtkSdAdvanceReset` runs `msdc_reset_hw`: its first STOP
may stay set, the core reset that follows ends the transfer.
Retire the request's interrupt snapshot before rearming the next request.

## Slot power

`SdPower.c` uses the firmware PMIC broker v3 to manage VMCH and VMC on
Windows 11 24H2. The slot initializes the PRM interface at PASSIVE_LEVEL
and can change card power from an SDPORT bus operation at APC_LEVEL.
Power-on waits for the acknowledged lease and the same 20 ms settle time
used by `SdCardIdentification`. Stop the clock and retire commands and
DMA before releasing power. The broker restores the rails it found, so the
boot card keeps its supply and its signalling voltage in D3.

SDPORT gives the disk up when one power-on fails, so the slot asks a busy
broker up to ten times. An accepted job whose end was not seen is settled at
the next call and never sent twice. Firmware that has started again, as it
does for hibernation without any call to the slot, knows no lease of this
driver: a release it refuses as unknown has nothing to give back, and the next
power-on takes a new lease.

With `Cut` set, a power-off takes the rails down instead of restoring them.
The slot uses that for a real power cycle and for an empty slot. It needs a
broker with `MTK_PMIC_BROKER_CAP_SD_POWER_CUT`; without it nothing changes.

The kernel opens the PRM interface only after `IoInitSystem`, which waits
for this host's START, so during boot every PRM call answers
`STATUS_PRM_INTERFACE_INACCESSIBLE` and waiting cannot help. The slot then
uses the rails UEFI `MsdcDxe` left on: power-on is reported at once without
a lease, power-off is deferred, and the first power operation with PRM open
takes the rails under a lease (or, for a power-off, takes and gives back
the lease; the broker restores the rails it found).
`STATUS_PRM_CONCURRENT_OPERATION` (another caller in the PRM module) is retried
briefly and then busy; neither status faults the slot. Each such step is a
MtkSlot note with value `0x535000E0` plus the event, `0x100` for power-on.

Run `python3 Windows/build.py --sd-power-test` on the builder. It compiles
the production code against the ARM64 WDK and runs the Windows caller and
firmware broker through emulated PRM and WACS registers.

The Windows PRM module pin covers one transaction and is not the rail lease.
Every other PRM client is refused while it is held, so it is given back
before a transaction counts as successful. A refused unlock is repeated for up
to 50 ms, one refused because the PRM interface is closed once. A pin that is
still held is unlocked again before the next rail request, and by the slot's
Cleanup also when DMA or the SD clock prevents the power-off. MtkSlot notes it
with the unmodified Windows status: value `0x53504C01` for a known pin,
`0x53504C02` when the result of the unlock is unclear. The crash dump copy
makes no PRM call.

## Windows SDPORT driver

Build the unsigned Windows 11 24H2 ARM64 driver on the builder with
`python3 Windows/build.py --sd`. The INF binds the driver to
`ACPI\HANA6792`. The driver supports the crash dump and hibernation path
(see Crash dump and hibernation).
SDPORT handles card enumeration. The miniport issues card commands and moves
blocks with scatter/gather DMA from and to the caller's pages. Only transfers
of up to 64 bytes (SCR, SWITCH and SD status) go through a private, noncached
buffer and the SDPORT PIO request sequence. For CMD24 and CMD25, it waits
for the card to accept the command and starts DMA when StartTransfer arrives.
A single-block or automatically stopped write waits for DAT0 to return high.
An explicitly stopped multi-block write leaves the final busy wait to CMD12.
The slot has no physical write-protect switch. An R1 write-protect violation
returns STATUS_MEDIA_WRITE_PROTECTED.

### Optional T70 Pro transfer limit

The `MtkSdFilter` extension attaches below the Windows disk class driver
on the native T70 Pro SD bus. It limits the adapter's reported transfer
size to 64 KiB, so the disk class driver can split larger reads and writes
before sending them to SDPORT. The extension is a separate package for
comparing concurrent read latency and sequential write throughput on the
same card.

Build with `python3 Windows/build.py --sd-filter`. Add `--test` to
exercise the ARM64 adapter response and board identity checks.

On an existing Windows installation, use
`pnputil /add-driver MtkSdFilter.inf /install` and restart Windows when
PnPUtil reports that a restart is required. Staging the INF through
offline DISM only adds it to the driver store. Check the loaded disk
stack and adapter descriptor after Windows restarts.

On the T70 Windows model, the SD card trace records a 252 KiB write as
three 64 KiB CMD25 transfers followed by one 60 KiB transfer. Measure
concurrent read latency and sequential throughput on the physical card
with the same workload before choosing this limit for normal use.

### Time limits

SDPORT arms its own timer before it hands over a request: 1 s without data,
10 s with data and 10 s again for the StartTransfer. When the timer expires
SDPORT resets the host and completes the IRP itself. It does not notice a
completion that comes later, and that completion ends the next request's IRP
(`SdhostIssueRequest`, `SdPortCompleteRequest`, sdport.sys 26300).
`BeginRequest` therefore sets one absolute deadline. Every phase of a request,
from the busy bus to recovery and tuning, ends 50 ms before SDPORT's limit,
and a request with less than 20 ms left is not completed any more: the slot
notes `0x535500xx` and leaves it to SDPORT's timeout and host reset.

Within the deadline the limits are the stock ones: 20 ms for a busy bus,
500 ms for a response, 5 s for an R1b command and for data, 20 ms for DMA
STOP. A write may program until the deadline, just under the 10 s of
`MMC_BLK_TIMEOUT_MS`. All of them run on `KeQueryInterruptTimePrecise`:
`KeQueryInterruptTime` is only accurate within a clock tick of up to 15.6 ms.

Erase goes to the card. CMD32 and CMD33 set the first and last write block.
CMD38 is always sent as R1b, and the slot polls DAT0 every millisecond until
the card releases it, as Linux does on MSDC. It has SDPORT's limit for a
command without data, so callers must split an erase that takes longer than
that. WP_VIOLATION or WP_ERASE_SKIP in R1 returns
STATUS_MEDIA_WRITE_PROTECTED, and other R1 errors return
STATUS_DEVICE_DATA_ERROR. `sdstor.sys` never erases an SD card itself: it
reports no TRIM for SD cards and refuses UNMAP, and `sdport.sys` completes an
SDRF_ERASE_COMMAND without sending anything. Erase commands come only from the
`IOCTL_SFFDISK_DEVICE_COMMAND` pass-through. The slot refuses only PROGRAM_CID,
PROGRAM_CSD, SET_WRITE_PROT and CLR_WRITE_PROT, with STATUS_NOT_SUPPORTED. They
change the card for good, and no Windows component sends them.

The INF also writes `Parameters\SdCmdFlags` and `SdAppCmdFlags` under the
service key, with the values of the inbox `sdbus.inf`. `SdPortInitialize`
loads these into the command tables that `sdport.sys` checks for every
command a card's function driver sends. Without them every such command
fails with STATUS_ACCESS_DENIED before it reaches the miniport. The 0.2.7.0
host initialized the card, but `sdstor.sys` failed START with 0xC0000022 at
its first command, SEND_CID. `python3 Windows/build.py --sd --test` runs
`Windows/MtkSd/test-inf.py`, which checks the INF tables against the
`sdport` checks for the SD commands `sdstor.sys` sends and for erase. Pass
`--sdbus-inf` with an inbox `sdbus.inf` to compare the tables with it.

### Records

The `MtkSlot` record under the service key keeps the last 32 slot events.
A CMD12/CMD13 transport success with R1 error bits is recorded here with
the command index and full response. SDPORT still receives the original
transport result and interprets the response.
A successful command is recorded with its index as the status and its full
32-bit response (R1 status, R3 OCR with CCS, R6 RCA). A failure is recorded
with its NTSTATUS. Successful block reads and writes, CMD12 and CMD13 only
increment the counter in the record header (bytes 12 to 15), and so does every
other success once a block has been read: SDPORT sets the card up again after
each 30 s without I/O. Card setup at the start and failures are kept.

Notes the slot makes itself carry these values:

| Value | Status | Event |
| --- | --- | --- |
| `0x535000En`, `0x535001En` | PRM status | rails off or on: 1 lease taken, 2 given back, 3 firmware's rails adopted, 4 off deferred, 5 and 6 as 1 and 2 after an adoption, 7 taken down |
| `0x53504C01`, `0x53504C02` | PRM status | PRM module pin still held, result unclear |
| `0x53500001`, `0x53500006` | | D2: card kept, card back |
| `0x5352CCTS` | first error | recovery of block command CC, T times sent again: S 1 started, 2 sent again, 3 given up, 4 MSDC1 stuck in reset, 5 DMA STOP stuck, 6 no delay works |
| `0x535400CC` | milliseconds | command CC took 1 s or longer |
| `0x535500CC` | its result | command CC left to SDPORT's timer |
| `0x53560TCC` | its error | command CC sent again, for the T-th time |
| `0x5357MFDD` | window length | delays tuned: mode M, falling edge F, delay DD; status 0: none worked |
| `0x535800CC` | power cycle | card set up again: CC 0 works, `0xfe` no supply, `0xff` card gone, else the command that failed |
| `0x53490001` | claims | interrupts claimed with MSDC1 unreadable |
| `0x5359TTTT` or `0x535ATTTT` | two intervals | the IRQ handler or a DPC status poll first recorded write completion, respectively |

### Reading a slow write

Run `python3 Windows/Tools/records/decode-woaslot.py WOA-devices.txt` on a
saved `MtkSlot` value. It also accepts the `MtkSlot:` line from the full
diagnostic collector. A successful, unretried CMD24 or CMD25 whose
`StartTransfer` lasted at least one second has a timing entry immediately
before its ordinary slow-request entry. The pair occupies two of the 32
slots in the same 528-byte record. The v4 `MtkSdIo` snapshot stays at
232 bytes. Its slow count starts at the block command, so a slow setup or
a failed or retried transfer may count without a timing pair.

The first timestamp is the earliest recorded observation of
`MSDC_INT.XFER_COMPL` in milliseconds since boot. The second is when the
slot took the request for completion, before calling SDPORT. Their
difference uses 32-bit wraparound and has millisecond resolution. The
first entry also gives three intervals.

| Field | Interval |
| --- | --- |
| Status bits 14–0 | DMA start to first observation |
| Status bits 30–16 | First observation to the DPC seeing the bit, zero for a poll |
| Value bits 14–0 | DPC observation through DMA STOP and the engine becoming idle |

Status bit 31 marks a timing entry. In each interval, bit 14 selects whole
milliseconds for durations of 16 ms or more. Otherwise bits 13–0 give
whole microseconds. Times are rounded down. An interrupt that wakes the
DPC for automatic CMD12 alone does not count as a DMA observation. A
poll can see completion before an interrupt is delivered. A long first
interval therefore cannot distinguish card latency from delayed host
observation. A long second interval places the delay between the ISR
and servicing the bit. The third includes any scheduling delay during
STOP. Automatic CMD12 and DAT0 can still delay slot completion after STOP.

The pair uses the existing slow-note publication. Once 64 of the 128
`MtkSlot` saves have been used, up to four repeated successful slow writes
share a save. Up to three recent pairs can remain only in RAM until the
next batch, new peak or other slot note. The separate `MtkSdIo` snapshot
continues to record write observations after the ring stops saving.
Run `python3 Windows/MtkSd/test-write-timing.py` to check both record readers.

### Transfer snapshots

`MtkSdIo` holds transfer totals and, from version 3, timing records for
diagnosing a freeze. Successful I/O keeps updating the in-memory totals and
never schedules a timed registry write. The first valid negotiated clock and
width, later changes to clock, width, mode or sampling, actual power transitions,
and transport recovery events publish a snapshot. Failures and transfers
lasting at least one second publish immediately, with repeated alerts coalesced
for up to two seconds. Crash dump operation does not write diagnostics.
Version 4 extends the snapshot to 232 bytes. Version 5 keeps that
layout and extends it to 320 bytes. All fields are 32-bit words except
where noted.

| Offset | Content |
| --- | --- |
| 0 | version, record writes, boot-relative milliseconds |
| 12 | read and write commands, read and write blocks, failed transfers, PIO rounds, DPC passes |
| 40 | longest transfer in microseconds and its command |
| 48 | card clock in kHz, bus width, MSDC1 interrupts, poll timer expiries |
| 64 | summed read and write time in microseconds, 64-bit |
| 80, 92, 104, 116, 128 | the longest request (command), gap between requests (next command), bus operation (`SDPORT_BUS_OPERATION_TYPE`), ACPI method (its name) and rail switch (1 on, 0 off): milliseconds, what, when |
| 140 | recoveries, commands sent again, tunings, cards set up again, requests left to SDPORT's timer, requests a bus operation ended, low `SDCD` samples, power-offs, power-ons |
| 176 | mode (bits 7:0) and the fastest still allowed (15:8); delay, bit 8 falling edge, bit 9 tuned |
| 184 | delays the last tuning read at, rising and falling edge, 64-bit each |
| 200 | writes lasting at least 1 s, longest successful write in microseconds, its 512-byte block count |
| 212 | microseconds of setup, DMA through engine stop, additional automatic CMD12 wait and observed DAT0 busy for that write |
| 228 | transfers still waiting for automatic CMD12 after DMA stopped, both reads and writes |
| 232, 276 | observations for the longest successful unretried write and for the latest such write of at least 1 s. Each has completion time in boot-relative ms, total us, blocks, CMD index, first source (0 unavailable, 1 IRQ, 2 poll), time from DMA start to first completion observation in us, number of incomplete observations, time from DMA start to last incomplete observation in us, largest observation gap in us including start and first completion, first completion to DPC service in us, and DPC service through DMA STOP in us |

The DPC uses its existing status reads. When a pass leaves DMA running
with the transfer pending, the time at the start of that pass is a lower
bound on when the controller still had not signalled completion. It is
available when the count of incomplete observations is positive. The
first observed completion is the upper bound. A large gap leaves the
exact completion time uncertain. A late completion with closely spaced
observations places the delay before MSDC1 signalled completion. That
interval can include the card's own programming. A long time after an
observed IRQ places the delay on the host. Both observations follow the
existing alert threshold and publication cadence.

The longest write breakdown excludes retries. A host observation includes
time spent waiting for the DPC to run. The DMA interval may include card
programming before the final block. A separate explicit CMD12 is outside
the write. Roundoff and final completion work can leave the phase sum
slightly below the total.

A long request spans both device and host processing. Compare its timing
with the write phases above. For a slow bus operation, compare the ACPI
and rail switch times. A gap with no request lies above the slot.
Failed transfers count only block transfers, not stop or status commands or
requests that failed before a block transfer started. Zero does not prove the
entire storage stack returned success.

Initialization keeps the last phase, detail, and full NTSTATUS in
MtkSdInitStage, MtkSdInitDetail, and MtkSdInitStatus beside MtkSlot.
Stage 1 validates resources (detail is the legacy rejection code), 2
gets the ACPI PDO, 3 initializes PMIC state, 4 allocates DMA, and 5 reaches
card detection (detail 1 means present). Stage 5 with detail 0 is not
a failure. Debugger output at PASSIVE_LEVEL mirrors the result.

### Card detection

`GetCardDetectState` reads active-high GPIO7 through `SDCD`. The host
`SDC1` `_CRS` describes the MSDC1 interrupt and its two MMIO ranges; this
keeps SD boot independent of GPIOClx. When GPO0 starts, its `_AEI` enables
both edges on GPIO7. `_EVT` reports the observed absence or presence to
`SDC1` as ACPI notification `0x80` or `0x81`.

The driver subscribes through the standard ACPI device interface. A
notification queues a passive worker that samples `SDCD`. The worker,
`GetCardDetectState` and the reset path each use one sample, as in
`msdc_get_cd` and `mmc_gpio_get_cd`. The stock `/soc/mmc@11240000` node
specifies `cd-debounce-delay-ms = <0>` and GPIO7, so a low sample can be a
bounce: it fails no request and removes no card. As in
`_mmc_detect_card_removed`, a card is gone when it does not answer CMD13
either. SdResetHost asks after a failed request. The slot then takes the
supply away (`mmc_sd_detect`) and refuses requests with
STATUS_NO_MEDIA_IN_DEVICE until a sample finds a card again. A card that was
out while the slot was in D3 is found the same way at the next power-on, and
gets a real power cycle.

The tested WinPE SDPORT enumerates cached slot state on a bus-relations query.
Automatic SD child re-enumeration for another card still needs a supported port
event path and runtime verification. The slot has no write-protect GPIO. An SD
card's R1 response can still report a write-protect violation.

### Interrupts

The miniport interrupt callback handles MSDC1 (GSIV 167). Initialize opens
the bus clock (`SCOP(0)`) and masks and clears any source firmware left
enabled before the port connects the level-triggered line. The slot arms
`MSDC_INTEN` only with the status bits the current phase consumes (Linux
`mtk-sd` command and data masks): CMDRDY, CMDTMO and RSPCRCERR while it waits
for a response; XFER_COMPL, DATTMO, DATCRCERR and the DMA checksum and protect
errors while the DMA runs, plus the auto-stop bits for an auto-stop transfer.
The callback masks the line and queues the slot DPC; it leaves the status
bits to the command and DMA engines, which read and clear them there, and the
DPC re-arms what the next phase needs. An idle slot keeps `MSDC_INTEN` zero.
A source this driver never arms can only be one firmware left enabled; the
callback masks and clears it as stock `msdc_irq` does. Phases with no
interrupt (R1b and write busy on DAT0, DMA stop) poll every millisecond on a
high-resolution timer. A command or active DMA has a 10 ms fallback.
When DMA finishes first the DPC samples the automatic CMD12 status once
more, then arms only the stop response and error interrupts with a 1 ms
fallback. A response arriving before DMA leaves the DMA interrupts armed.
The slot cancels the remaining watchdog when there is no more work.
The callback touches MSDC1 only while `SCOP(0)` holds the bus clock open.
Whatever the slot's state (not ready, busy, suspended, removing) an enabled
source is masked and the interrupt claimed; the callback declines only while
`MSDC_INTEN` reads zero, or before the bus clock is open. When `MSDC_INTEN`
reads all ones the callback still writes it to zero and claims the
interrupt: after a read that failed once the mask ends the level, and a dead
MSDC1 ignores it. The slot DPC notes the claims so far (value `0x53490001`).

### Recovery

A failed block transfer is recovered as mainline `mmc_blk_mq_rw_recovery`
does. After a command CRC or timeout, a data CRC or timeout, or an unreadable
status on CMD17, CMD18, CMD24 or CMD25 (single block, or multi-block with
auto CMD12), the slot DPC stops the DMA engine, resets MSDC1 and its FIFO
(`msdc_reset_hw`), and asks the card where it is with CMD13. A card still in
DATA or RCV is stopped with CMD12; CMD13 is asked again until the card is in
TRAN and ready for data. Two CMD13 failures in a row get one CMD12 without an
answer (`mmc_blk_fix_state`), four end recovery. The block command is then
sent again with the same arguments, at most twice (`MMC_DATA_RETRIES`); a
write is sent again over the payload already in place. After a CRC error in a
tuned mode the delays are tuned first. A transfer that ran into its own 5 s
limit is not sent again, the card is only put back in TRAN. The request fails
with its first error when recovery ends without a good transfer. Recovery runs
in the slot DPC under the slot lock, MMIO only; a host reset or power-off from
SDPORT ends it. It needs the card's address, which the slot follows from CMD3
and CMD7, and does not run in dump mode. The small reads SDPORT sends once at
every power-up (ACMD13, ACMD51, CMD6) are recovered the same way.

A command without data that got no valid answer is sent again up to three times
(`MMC_CMD_RETRIES`): CMD2, 3, 7, 8, 9, 10, 13, 16 and 55, an ACMD behind a new
CMD55, CMD8 behind another CMD0, and CMD7 behind a CMD7 for no card. SDPORT
repeats none of them, and one failure between D3 and D0 costs the disk.

Any other command or data error resets MSDC1 the same way before the request
completes (`msdc_cmd_done`, `msdc_request_done`), and a command that finds
data left in the FIFO resets it first (`msdc_start_command`). Clock, bus
width and tuned delays stay. An error clears `HostReady` only when MSDC1 does
not come out of the reset; a host reset or card power-on sets it again. A
transfer whose DMA STOP does not finish within 20 ms (`msdc_data_xfer_done`)
fails and MSDC1 is reset. A bounce-buffer transfer then completes; a
scatter/gather transfer waits until the engine stops, because SDPORT unmaps
the caller's pages when the request completes. That includes a read whose slot
was suspended between the command and its StartTransfer.

An otherwise valid request that encounters `CMDBUSY`, or `SDCBUSY` for a
data or R1b command, keeps its pending SDPORT request while the DPC polls
the bus. The response deadline starts when the hardware command is issued. A
command waiting for the bus holds no DMA transfer.

After a failed or timed-out request SDPORT calls SdResetHost and then
completes the IRP whatever the reset returned. The slot uses the call to bring
the card back before the next request (`RestoreCard`), each step only when the
one before did not help:

1. `msdc_reset_hw`, or the whole host setup when that does not finish;
2. CMD13, and CMD12 while the card holds a transfer open;
3. the same at 48 MHz for a card in a tuned mode, then tuning, or the next
   slower mode when tuning did not help;
4. a power cycle and a new identification (`ReviveCard`, as `mmc_blk_reset`).
   Without a broker that can cut the rails only CMD0 resets the card. A card
   with another CID is refused. SDPORT goes on using the address it knows.

A write or erase can still be programming when SDPORT gives up. The
controller and card have separate states. An idle DMA engine says nothing
about the flash operation. As of 0.2.15.15 the slot remembers a submitted
write or erase across MSDC1 resets. A low or unreadable DAT0 while that
operation is outstanding, or a CMD13 reporting PRG, protects the card
from a rail cut, clock stop, deselection, CMD0 and CMD15. This also covers
the CMD0 and CMD7 prefixes of retries. CMD12 and CMD13 remain available.
The failed request still returns its error within the port deadline.

A fresh CMD13 with TRAN and READY_FOR_DATA clears reported PRG, including
when a new power transition is the first call after a timeout. An empty slot
requires an absent card detect, no CMD13 reply and a released DAT0 before
forgetting a prior PRG. A refused revival records `0x535800FD` in the
`MtkSlot` note value and the timeout in its status field. See section 4.3
of the [SD Physical Layer Simplified Specification v7.10](https://www.sdcard.org/cms/wp-content/themes/sdcard-org/dl.php?f=Part1_Physical_Layer_Simplified_Specification_Ver7.10.pdf#page=64).

Run `Windows/build.py --sd --test --output-dir <new-output>` for the simulated
30-second write, missing status after erase, re-identification attempts,
power transitions, detection bounce and removal. The test covers host
behaviour and data readback in the model. It cannot diagnose the NAND or
filesystem of a particular card.

A host reset, a card power-off and cleanup give STOP its 20 ms and then reset
MSDC1; only an MSDC1 that does not come out of that reset fails them with
`STATUS_IO_TIMEOUT` (MtkSlot notes it with MSDC_DMA_CFG).

### Bus speed modes

The slot keeps the signaling voltage set by firmware. It never sends
CMD11. The ACMD41 S18A bit answers an S18R request. Linux 6.12 checks
group 1 support in CMD6 status to identify an existing 1.8 V signal
(`drivers/mmc/core/sd.c`, `mmc_sd_card_using_v18`). The slot reads that
bitmap from byte 13 and the selected function from byte 16 after a switch.
The fastest supported mode at 3.3 V is High Speed. At 1.8 V a card can
also offer SDR104 and SDR50.

Both are used only with tuned delays (`msdc_tune_together`): CMD19 at each of
the 64 command and data delays on the rising clock edge, on the falling edge
too when the rising window is not wide enough, and the delay `get_best_delay`
takes from the longest window. When no delay works the slot steps down itself,
SDR104, SDR50, High Speed, because SDPORT drops the disk on any error up to the
end of SdExecuteTuning. It follows the mode the card reports in its CMD6
answer, not the one SDPORT asked for. The delays stay through resets of MSDC1
and are written again with every clock change. Without EMMC_TOP the card stays
in High Speed.

### Power states

Windows puts the card in D3 after 30 s without I/O and in standby. SDPORT
identifies it again on the way back: SetVoltage(Off), then SdResetHw,
SdResetHost(All), SetVoltage(3.3), SetClock(400), CMD0 to CMD6. Around
hibernation it makes no call on the way down, and firmware runs the card in
between. The slot opens its clocks in SdResetHw and clears the card's mode
state at CMD0. On D0, SDPORT can reuse its saved speed mask. If the card
declines a stale UHS request at 3.3 V, the slot asks for High Speed.
During its own power-cycle recovery the slot reads a fresh CMD6 status
before choosing a function. If the card advertises no usable modes and
refuses the switch, the slot caps the clock at 25 MHz and ends tuning.

For D2, SDPORT calls SaveContext and expects the card as it was. The slot then
only stops the card clock and sets width, clock and delays up again, without
the broker. `sdstor.sys` always asks for D3 on an SD memory card; the
capability only keeps SDPORT from identifying the card twice at each controller
power-up. SDIO function I/O and wake from loss of board power are outside this
coverage.

### Tests

Run `python3 Windows/build.py --sd --test` for the ARM64 callback tests.
`DriverTest.c` checks the callbacks against MSDC1 registers: ACPI input and
reply validation, power and clock order, commands, 64 KiB reads and writes,
write direction and payload, DAT0 and CMD12 ordering, write-protect and
transfer errors, cancellation, block recovery and its ends, save and restore, a
scatter/gather read held until its DMA stops, and the interrupt callback in
every slot state.
With a DMA engine that neither STOP nor the core reset ends, the driver
reports the timeout and retains its buffer until the hardware becomes idle.
On removal in this state it retains the allocation to avoid writes into
released memory.

`CardTest.c` puts an SD card model on MSDC1 and the call sequences of
`sdport.sys` 26300, its request timers included, around the slot. It covers the
first start and D3 to D0 with a card at 3.3 V and at 1.8 V, every step down of
the bus speed modes, the loss or damage of each setup command, a busy PMIC
broker, a card that stays busy to just before and just after SDPORT's limits, a
card pulled and returned in D0 and in D3, hibernation with either voltage on
either side, and the dump copy with a read back of all it wrote.
The SD power client can be tested on its own with `--sd-power-test`.

## Crash dump and hibernation

The driver sets `CrashdumpSupported`, so `dumpsdport.sys` can write crash
dumps, the hibernation file and the Fast Startup image to a card the system
runs from. `crashdmp.sys` loads a second copy of the driver, calls its
DriverEntry without a driver object and its Initialize with CrashdumpMode on
a zeroed private extension, and drives it on one processor at HIGH_LEVEL with
interrupts off. That copy never waits, takes a lock, queues a DPC or work
item, arms a timer, allocates, writes the registry or evaluates ACPI, and it
times requests with `KeQueryInterruptTimePrecise`, because the interrupt
time stands still.

The port polls `Interrupt`, which steps the active request. When the request
has finished, `Interrupt` reports the events it waited for and `RequestDpc`
completes it. For a data command, `dumpsdport.sys` then issues StartTransfer
from inside `SdPortCompleteRequest`. A request refused at once returns its
status without a completion, because the dump port arms no request timer and
stops polling on that status. The port's own deadline arrives as
`SDPORT_EVENT_ERROR`; the slot then stops the command and DMA engines and
leaves the request to the port, which resets the host.

The dump copy cannot reach SCOP, SDTC, SCFR, SDCD or the PMIC broker. It
relies on what the live driver keeps while the slot is started: the bus
clock (closed only at cleanup), the source clock (a card clock stop no longer
gates it), the rails (the broker restores the rails it found, on for the
card the system booted from) and the EMMC_TOP sampling setup, which an MSDC1
reset keeps. Once the slot has cut the rails, D3 takes them down: a dump that
starts in D3 then finds no card. The copy programs dividers for the fastest
supported source, 200 MHz, so the card never runs faster than asked; on a
slower source it runs slower.
It cannot tune: `dumpsdport.sys` sets the card up in High Speed but asks for the
clock of the live slot, and above 50 MHz gets 25 MHz.
Power-off in dump mode stops the card clock and leaves the rails.

Block I/O in dump mode uses scatter/gather DMA with the descriptor buffer
`dumpsdport.sys` passes in `DmaVirtualAddress` and `DmaPhysicalAddress`.
`sdport.sys` sizes that buffer from `DmaDescriptorSize` times the adapter's
map registers, so `DmaDescriptorSize` is the whole chain of the largest dump
transfer, 64 KiB: `MTK_SD_DUMP_TABLE_BYTES`, two general descriptors and 17
buffer descriptors. The live slot builds its chains in its own common buffer
as before. The small PIO transfers (SCR, SWITCH status, SD status) go through
the MSDC1 FIFO in PIO mode, by whole words, as `MsdcDxe` moves all of its
data (`MtkSdServiceFifo` in `SdDma.c`).

A resume from hibernation does not finish. The in-box SD port drivers stop it in
three places, and the slot cannot keep them from it (build 26300, virtual tablet,
12-27):

1. The boot program restores only the memory marked for the boot phase. Windows
   then opens the card with the dump copy that wrote the image and reads the rest
   (`SdhostPdoScsiGetDumpPointers` offers this for every slot, flags 0xC).
   `dumpsdport.sys` does not mark its 512-byte buffer for SCR and SWITCH status,
   nor the MDL of it. The MDL is still zero then, and `DataBuffer` is what
   `MmMapLockedPagesSpecifyCache` returns for no pages: an address next to the
   last system mapping. Windows stops with 0xD1 in `hiber_MtkSd`, and again in
   the crash dump of that.
2. The other processors save the adapter of `dumpsdport.sys` while a write is
   under way, so the image can hold the list of outstanding requests with that
   write in it. Opening the card clears the request but not the list
   (`SdhostDumpOpen`), and the first command stops Windows with 0x139
   (`SdhostIssueRequest`). The request is gone before the slot is called, and the
   kernel takes no `PO_MEM_CLONE` range from a dump driver.
3. `sdport.sys` calls `PoFxReportDevicePoweredOn` only after a DevicePowerRequired
   callback (`SdhostFdoDeviceSetPowerWorker`), and a resume brings none.
   [The documentation](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/wdm/nf-wdm-pofxreportdevicepoweredon)
   asks for the call after every S0 IRP. The kernel holds that IRP for two minutes
   and stops with 0x9F (3). The slot has no handle to report with.

After 1 or 2 the screen stays at the logo until the power is cut, and no dump is
left. The next start logs Kernel-Power 41 with bugcheck 0, SleepInProgress 5,
BootAppStatus 0 and Checkpoint 16, as the tablet did on 12-26 at 22:52.

Two registry values took the virtual tablet through one hibernation and back, and
a crash dump was still written: `ResumeCapable` 0 under `Control\CrashControl`
(`crashdmp.sys` treats the dump driver as one without reads, and the boot program
reads the whole image) and `PoFxSystemIrpWaitForReportDevicePowered` 0 under
`Control\Power` (the kernel waits for no device's report). Microsoft documents
neither, and the second holds for the whole system, so the package sets neither.
A Storport miniport, as `MtkUfs` is one, uses neither of the two SD port drivers.
Fast Startup is untested: Windows made that shutdown a full one.

`sdport.sys` accepts the paging and hibernation device usage only for a
slot that is not removable, which the platform reports with an ACPI child
of the host with `_ADR` 8 and `_RMV` 0. Without that child the card is a
removable disk: `smss.exe` creates no page file on it and the usage
notifications fail, so Windows has no hibernation target and no page file
for a crash dump.

`python3 Windows/build.py --sd --test` runs the dump copy in the emulator at
HIGH_LEVEL: its DriverEntry and Initialize, the open sequence, polled
commands, FIFO reads with a late transfer-complete bit, 64 KiB scatter/gather
reads and writes through a port descriptor buffer, a refused request, and the
port deadline during a command and during DMA. `test-dma.py` checks the
FIFO step and the dump chain size natively under ASan and UBSan.

## Host validation

Run `python3 Windows/MtkSd/test-dma.py` to check descriptor layout, invalid
maps, selective interrupt acknowledgement, completion ordering, CRC,
timeout, cancellation, card removal and subsequent requests. Set `CC=gcc`
on builders with GCC's sanitizer runtime. The DMA source also compiles as
an ARM64 Windows kernel object. The Windows driver and its callbacks have been
built and tested with simulated SDPORT and MSDC1 services.
