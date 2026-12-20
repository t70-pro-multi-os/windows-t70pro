# MT6789 Windows SDPORT driver

The portable C cores issue MSDC1 commands, validate SD responses, and drive
read and write DMA through an MMIO interface. The `SDC1` / `HANA6792` ACPI node
provides card detection, pin configuration and clock gates for the Windows host.

The port driver must validate card initialization replies before
using an RCA or issuing the next application command. These three bounded
checks reuse the working EFI implementation's response-payload contract rather
than inventing Windows hardware behavior:

| API | Existing source evidence in `MsdcDxe.c` |
| --- | --- |
| `MtkSdCheckCmd8` | CMD8 sent with `0x1AA`; low 12 bits must echo it; bit 22 must be clear |
| `MtkSdCheckAppCommand` | `SdCardSendOpCond` checks APP_CMD bit 5 and ILLEGAL_COMMAND bit 22 after CMD55 |
| `MtkSdDecodeRelativeAddress` | `SdCardSetRca` rejects R6 bits 15:13 and RCA zero before publishing the upper 16 bits |

Source: `Silicon/MediaTek/MediaTekPkg/Drivers/MsdcDxe/MsdcDxe.c`.
The stock DTB identifies `/soc/mmc@11240000` as `mediatek,mt6789-mmc`, with
a four-bit SD bus.

## Caller contract

Only call these functions after the transport has established successful
completion, correct response type, and valid timeout/CRC status. Pass the
normalized host-endian 32-bit response payload, equivalent to EFI `Resp0`, not
raw SD wire bytes. R6 is SD CMD3, **not eMMC's CMD3 response**. CMD8 is restricted
to the existing `0x1AA` request. No fallback to a legacy card is decided here.

The CMD55 helper checks only application-command acknowledgement. It does not
validate every R1 error bit, decide data readiness, or authorize an I/O request.
Bits outside each documented mask are intentionally ignored, matching the EFI
checks. The RCA output stays unchanged on rejected input. Result values are
portable enum values, not EFI_STATUS or NTSTATUS.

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
it gives older cards, counted in the card clock then running. The SD clock
method `SCOP` enables the AXI-side gate, isolates the source to select the
26 MHz oscillator, and restores the stock pin masks. Run `SDTC` to set the MT6789
sampling registers during host reset. `SDCD` reports the active-high GPIO7
level or returns 2 when the pin state cannot be read. The caller must stop
the card clock and retire commands and DMA before isolating the source.
The initial 400 kHz request yields 382,352 Hz. With the oscillator source,
the 25 MHz request currently yields 13 MHz.

Run `CC=gcc python3 Windows/MtkSd/test-host.py` for controller timing and
reset checks, and `python3 Windows/MtkSd/test-acpi.py` to exercise the
compiled AML and check its write addresses and masks under ACPICA.

## DMA

`SdDma.c` uses the MediaTek descriptor layout and DMA registers in
`drivers/mmc/host/mtk-sd.c`. It uses four-byte-aligned segments in a
32-bit DMA mapping, a general descriptor and its zeroed terminator, and
up to 1,024 linked buffer descriptors with 16-bit lengths. The checksum
covers the first 16 bytes of each descriptor. Invalid maps are rejected
before the descriptor table or registers are changed.

The host owns the noncoherent cache synchronization, MMIO barrier and
interrupt serialization. Arm with a valid DMA map and clocks, then start
after the command response succeeds. Service the data interrupt or the
request's cancel, removal or timeout through `MtkSdUpdateDma`. Keep
the mappings until STOP has cleared and the engine reports inactive. The
first terminal result releases that request's DMA ownership. If STOP
stalls, the host must quiesce or reset the engine before freeing buffers.
Retire the request's interrupt snapshot before rearming the next request.
An unavailable card-detect sample retains the last observed state. A confirmed
removal aborts the active request.

## Slot power

`SdPower.c` uses the firmware PMIC broker v3 to manage VMCH and VMC on
Windows 11 24H2. The slot initializes the PRM interface at PASSIVE_LEVEL
and can change card power from an SDPORT bus operation at APC_LEVEL.
Power-on waits for the acknowledged lease and the same 20 ms settle time
used by `SdCardIdentification`. Stop the clock and retire commands and
DMA before releasing power. The broker restores the inherited rail state.
An uncertain accepted operation blocks further rail requests; it does not
permit replay. The operating system module pin is handled separately as
described below.

The kernel opens the PRM interface only after `IoInitSystem`, which waits
for this host's START, so during boot every PRM call answers
`STATUS_PRM_INTERFACE_INACCESSIBLE` and waiting cannot help. The slot then
uses the rails UEFI `MsdcDxe` left on: power-on is reported at once without
a lease, power-off is deferred, and the first power operation with PRM open
takes the rails under a lease (or, for a power-off, takes and gives back
the lease; the broker restores the rails it found). `STATUS_PRM_CONCURRENT_OPERATION`
(another caller in the PRM module) is retried briefly and then busy;
neither status faults the slot. Each such step is a MtkSlot note with value
`0x535000E0` plus the event, `0x100` for power-on (see `Driver.c`).

Run `python3 Windows/build.py --sd-power-test` on the builder. It compiles
the production code against the ARM64 WDK and runs the Windows caller and
firmware broker through emulated PRM and WACS registers.

## Windows SDPORT driver

Build the unsigned Windows 11 24H2 ARM64 driver on the builder with
`python3 Windows/build.py --sd`. The INF binds the driver to
`ACPI\HANA6792`. The driver supports the crash dump and hibernation path
(see Crash dump and hibernation).
SDPORT handles card enumeration. The miniport issues card commands and
reads and writes through MSDC1 using a private, noncached DMA buffer. For a
multi-block read, it waits for DMA and automatic stop to finish, then delivers
each block using the SDPORT PIO request sequence. For CMD24 and CMD25, it waits
for the card to accept the command, copies the complete SDPORT buffer when
StartTransfer arrives, and starts DMA. A single-block or automatically stopped
write waits for DAT0 to return high. An explicitly stopped multi-block write
leaves the final busy wait to CMD12. The slot has no physical write-protect
switch. An R1 write-protect violation returns STATUS_MEDIA_WRITE_PROTECTED.

Erase goes to the card. CMD32 and CMD33 set the first and last write block.
CMD38 is always sent as R1b, and the slot polls DAT0 every millisecond until
the card releases it, as Linux does on MSDC. The wait is bounded as in Linux
`mmc_sd_erase_timeout` without an SD status register: 250 ms for a discard
(argument 1), otherwise 250 ms per block of the CMD32..CMD33 range, at least
1 s and at most 60 s. 60 s is the limit `sdport.sys` gives CMD38 on an MMC
card. For an SD card, `sdport.sys` fails any command without data after 1 s
and resets the host, so callers must split a longer erase. WP_VIOLATION or
WP_ERASE_SKIP in R1 returns STATUS_MEDIA_WRITE_PROTECTED, and other R1
errors return STATUS_DEVICE_DATA_ERROR. `sdstor.sys` never erases an SD card
itself: it reports no TRIM for SD cards and refuses UNMAP, and `sdport.sys`
completes an SDRF_ERASE_COMMAND without sending anything. Erase commands come
only from the `IOCTL_SFFDISK_DEVICE_COMMAND` pass-through. The slot refuses
only PROGRAM_CID, PROGRAM_CSD, SET_WRITE_PROT and CLR_WRITE_PROT, with
STATUS_NOT_SUPPORTED. They change the card for good, and no Windows component
sends them.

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

The `MtkSlot` record under the service key keeps the last 32 slot events.
A CMD12/CMD13 transport success with R1 error bits is recorded here with
the command index and full response. SDPORT still receives the original
transport result and interprets the response. `MtkSdIo.Errors` counts only
block-transfer failures, not stop/status commands or requests that failed
before a block transfer started. Zero does not prove the entire storage
stack returned success.
A successful command is recorded with its index as the status and its full
32-bit response (R1 status, R3 OCR with CCS, R6 RCA). A failure is recorded
with its NTSTATUS. Successful block reads and writes, CMD12 and CMD13 only
increment the counter in the record header (bytes 12 to 15), so card setup
and failures are kept.

Initialization keeps the last phase, detail, and full NTSTATUS in
MtkSdInitStage, MtkSdInitDetail, and MtkSdInitStatus beside MtkSlot.
Stage 1 validates resources (detail is the legacy rejection code), 2
gets the ACPI PDO, 3 initializes PMIC state, 4 allocates DMA, and 5 reaches
card detection (detail 1 means present). Stage 5 with detail 0 is not
a failure. Debugger output at PASSIVE_LEVEL mirrors the result.

Suspend/save and restore write bounded MtkSlot notes with value
0x53500000 OR the context step: 1 saved, 2 bus operation busy, 3 DMA or
request busy, 4 context rejected, 5 no host state needed, 6 restored, 7
restore rejected, 8 no context needed, 9 requires reset. The note has the
original decision status, boot-relative milliseconds, and existing
host/power flags. DISPATCH_LEVEL uses the existing passive work item for
storage; dump mode does not emit these events.

`GetCardDetectState` reads active-high GPIO7 through `SDCD`. The host
`SDC1` `_CRS` describes the MSDC1 interrupt and its two MMIO ranges; this
keeps SD boot independent of GPIOClx. When GPO0 starts, its `_AEI` enables
both edges on GPIO7. `_EVT` reports the observed absence or presence to
`SDC1` as ACPI notification `0x80` or `0x81`.

Version 0.2.15.1 subscribes through the standard ACPI device interface.
A notification only queues a passive worker that reads `SDCD`. The card is
the boot disk, so a read that finds it gone is believed only when the next
reads agree: three reads 100 ms apart, the 200 ms window of the mmc core's
default card-detect debounce. A read that finds the card, or gets no
answer, ends the removal and is noted (`0x534380NN`). GPIO7 bouncing as a
card seats, or a glitch on it, therefore no longer takes the boot disk
away. A confirmed removal fails the request in flight with no media, and a
reset must identify the card before the miniport accepts further I/O.
`GetCardDetectState` and the reset path debounce the same way. A card
swapped inside the debounce window is not seen as removed; the new card
does not answer the old address, so I/O to it fails and recovery gives up.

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
high-resolution timer; an interrupt-driven phase keeps a 10 ms poll in case an
interrupt is lost. `MtkSdIo` version 2 counts the interrupts and poll expiries.
The callback touches MSDC1 only while `SCOP(0)` holds the bus clock open.
Whatever the slot's state (not ready, busy, suspended, removing) an enabled
source is masked and the interrupt claimed; the callback declines only while
`MSDC_INTEN` reads zero, or before the bus clock is open. When `MSDC_INTEN`
reads all ones the callback still writes it to zero and claims the
interrupt: after a read that failed once the mask ends the level, and a dead
MSDC1 ignores it. The slot DPC notes the claims so far (value `0x53490001`).

A failed block transfer is recovered as mainline `mmc_blk_mq_rw_recovery`
does. After a command CRC or timeout, a data CRC or timeout, or an unreadable
status on CMD17, CMD18, CMD24 or CMD25 (single block, or multi-block with
auto CMD12), the slot DPC stops the DMA engine, resets MSDC1 and its FIFO
(`msdc_reset_hw`), and asks the card where it is with CMD13. A card still in
DATA or RCV is stopped with CMD12; CMD13 is asked again until the card is in
TRAN and ready for data. Two CMD13 failures in a row get one CMD12 without an
answer (`mmc_blk_fix_state`), four end recovery. The block command is then
sent again with the same arguments, at most twice (`MMC_DATA_RETRIES`); a
write is sent again over the payload already in place. A transfer that hits
the slot's own 5 s deadline only has the card put back in TRAN, so SDPORT's
request timer is not outrun. The request fails with its first error when
recovery ends without a good transfer. Recovery runs in the slot DPC under
the slot lock, MMIO only; a host reset or power-off from SDPORT ends it. It
needs the card's address, which the slot follows from CMD3 and CMD7; it does
not run in dump mode or for the FIFO path. MtkSlot notes it with value
`0x5352CCTS` (CC the block command, T the re-sends so far, S the step).

Any other command or data error resets MSDC1 the same way before the request
completes (`msdc_cmd_done`, `msdc_request_done`), and a command that finds
data left in the FIFO resets it first (`msdc_start_command`). No error
latches the slot any more: `Faulted` is set only when MSDC1 does not come out
of reset, by a failed bus operation, or when dumpsdport gives up on a
request, and a host reset or card power-on clears it. A transfer whose
DMA STOP does not finish fails and MSDC1 is reset. A bounce-buffer transfer
then completes; a scatter/gather transfer waits until the engine stops,
because SDPORT unmaps the caller's pages when the request completes.

An otherwise valid request that encounters `CMDBUSY`, or `SDCBUSY` for a
data or R1b command, keeps its pending SDPORT request while the DPC polls
the bus. The ready deadline is 20 ms. The response deadline starts when
the hardware command is issued. A command waiting for the bus holds no
DMA transfer. Card removal, reset and suspend retire it through the same
request completion paths.

A host reset samples `SDCD` after its bounded DMA stop attempt. This
also handles removal on older firmware or before the notification path is
available. A confirmed loss completes active requests with
`STATUS_NO_MEDIA_IN_DEVICE` and retains the DMA mapping until the engine
stops. The ARM64 test covers removal during I/O, rapid replacement,
subscription refusal and cleanup. The tested WinPE SDPORT enumerates cached
slot state on a bus-relations query. Automatic SD child re-enumeration
still needs a supported port event path and runtime verification.

It currently reports up to four-bit, 3.3 V operation using the 26 MHz
oscillator. SDPORT's save and restore callbacks pause the card clock and
restore the controller's timing and bus width when the board clocks,
pads and card supply are retained. The callbacks use MMIO at
DISPATCH_LEVEL. The normal bus operations own ACPI and PMIC calls.
An interrupted request completes once. A failed restore or detected
removal requires a bus reset before further I/O. SDIO function I/O,
UHS and wake from loss of board power are outside this coverage.

Run `python3 Windows/build.py --sd --test` for the ARM64 callback tests.
They cover ACPI input and reply validation, power/clock order, commands,
64 KiB reads and writes, write direction and payload, DAT0 and CMD12 ordering,
write-protect and transfer errors, card replacement before DMA, cancellation,
and SDPORT save and restore with retained and lost controller state. They
also cover recovery of read, write and command CRC errors, recovery that
runs out of re-sends or gets no CMD13 answer, recovery ended by a host reset
or a removal, card-detect glitches that do not remove the card, a
scatter/gather read held until its DMA stops, and the interrupt callback in
every slot state.
With a DMA engine that cannot be stopped, the driver reports the timeout
and retains its buffer until the hardware becomes idle. On removal in
this state it retains the allocation to avoid writes into released memory.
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
reset keeps. It programs dividers for the fastest supported source, 200 MHz,
so the card never runs faster than asked; on a slower source it runs slower.
Power-off in dump mode stops the card clock and leaves the rails.

Block I/O in dump mode uses scatter/gather DMA with the descriptor buffer
`dumpsdport.sys` passes in `DmaVirtualAddress` and `DmaPhysicalAddress`.
`sdport.sys` sizes that buffer from `DmaDescriptorSize` times the adapter's
map registers, so `DmaDescriptorSize` is the whole chain of the largest dump
transfer, 64 KiB: `MTK_SD_DUMP_TABLE_BYTES`, two general descriptors and 18
buffer descriptors. The live slot builds its chains in its own common buffer
as before. The small PIO transfers (SCR, SWITCH status, SD status) go through
the MSDC1 FIFO in PIO mode, by whole words, as `MsdcDxe` moves all of its
data (`MtkSdServiceFifo` in `SdDma.c`).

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

Run `python3 Windows/MtkSd/test-response.py` from the repository root.
The actual C decoder runs with `-Wall -Wextra -Werror` and ASan/UBSan:

- all 65,536 R6 low-status combinations for five RCA boundaries;
- every nonzero 16-bit RCA and unchanged output on rejection;
- every 12-bit CMD8 response with and without illegal-command indication;
- walking-bit and all-ones inputs for CMD8/CMD55;
- all APP_CMD/ILLEGAL_COMMAND combinations and null output pointers.

Run `python3 Windows/MtkSd/test-dma.py` to check descriptor layout, invalid
maps, selective interrupt acknowledgement, completion ordering, CRC,
timeout, cancellation, card removal and subsequent requests. Set `CC=gcc`
on builders with GCC's sanitizer runtime. The DMA source also compiles as
an ARM64 Windows kernel object. The Windows driver and its callbacks have been
built and tested with simulated SDPORT and MSDC1 services.

## SD power PRM close policy (0.2.15.2)

The Windows PRM module pin and the firmware SD power lease have distinct
lifetimes. SD always attempts to return the former before reporting a successful
transaction; a legitimate firmware rail lease can remain held. Only statuses
that explicitly refuse execution permit retrying the unlock. Contention has
the existing 50 ms budget plus an explicit attempt limit. Interface inaccessible
gets at most one immediate retry and cannot delay boot waiting for PRM to open.

After a refused unlock, the next live power call must close the recorded pin
before it can start any other rail request. The passive slot Cleanup callback
also attempts a close-only drain even when DMA or the SD clock blocks rail-off.
A failed close is never reported as success. After an ambiguous unlock error
the driver quarantines rail operations and does not try to unlock since Windows
may already have granted the module to a sibling. Exhausted refusals are not
proof of an unowned lock. No force-unlock, new waits in SDPORT Save/RestoreContext,
nor PRM work in the crash-dump path.

The existing offline MtkSd slot record includes a power close note with the
unmodified Windows status: value `0x53504C01` means known pin retained,
`0x53504C02` means ambiguous ownership. This is separate from PMIC response
Busy, rail adoption/fallback, or any evidence about the holder of another
driver's lock.
