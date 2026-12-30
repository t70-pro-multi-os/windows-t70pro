// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <ntifs.h>
#define T70_TRACE_DRIVER "MtkSd"
#define T70_TRACE_FAILURES_ONLY
#include "../Tools/T70DriverTrace.h"
#include <acpiioct.h>
#include <sdport.h>
#include <initguid.h>
#include <wdmguid.h>
#include "SdCommand.h"
#include "SdHost.h"
#include "SdPower.h"

#define MSDC1_BASE 0x11240000ULL
#define MSDC1_REGISTER_BYTES 0x1000U
/* EMMC_TOP, the second memory resource of SDC1; sdport maps the first only. */
#define EMMC_TOP_BASE 0x11EF0000LL
#define EMMC_TOP_BYTES 0x1000U
#define MSDC_CFG 0x000U
#define SDC_CFG 0x030U
#define SDC_STS 0x03CU
#define MSDC_PS 0x008U
#define MSDC_INT 0x00cU
#define MSDC_INTEN 0x010U
#define SDC_ACMD_RESP 0x080U
#define MSDC_DMA_CFG 0x09cU
#define MSDC_CARD_CLOCK 2U
#define MSDC_DAT0 (1U << 16)
#define MSDC_AUTO_STOP_OK (1U << 3)
#define MSDC_AUTO_STOP_TIMEOUT (1U << 4)
#define MSDC_AUTO_STOP_CRC (1U << 5)
#define MSDC_AUTO_STOP_MASK (MSDC_AUTO_STOP_OK | MSDC_AUTO_STOP_TIMEOUT | MSDC_AUTO_STOP_CRC)
#define SD_R1_ERRORS 0xfff9e008U
/* Data-path R1 checks, as mainline block.c: CMD_ERRORS for the read/write
 * command and CMD_ERRORS_EXCL_OOR for the open-ended stop (OUT_OF_RANGE is
 * expected there after the last block). COM_CRC_ERROR and ILLEGAL_COMMAND
 * describe the previous command, and CARD_IS_LOCKED, ECC_DISABLED,
 * ERASE_RESET and AKE_SEQ_ERROR are status: none fails a transfer. */
#define SD_R1_CMD_ERRORS_EXCL_OOR 0x64380000U
#define SD_R1_CMD_ERRORS (SD_R1_CMD_ERRORS_EXCL_OOR | 0x80000000U)
#define SD_R1_WP_VIOLATION (1U << 26)
#define SD_R1_WP_ERASE_SKIP (1U << 15)
#define SD_BUFFER_OFFSET 0x5000U
/* sdport.sys hardcodes SDPROP_HOST_BLOCK_COUNT to 1024 (512 KiB) and
 * Slot->MaximumTransferLength to 1 MiB, ignoring Capabilities.MaximumBlockCount.
 * Size the DMA common buffer for 1 MiB so multi-block I/O never fails with
 * STATUS_INVALID_BUFFER_SIZE. */
#define SD_MAX_DATA_BYTES 0x100000U
#define SD_COMMON_BYTES (SD_BUFFER_OFFSET + SD_MAX_DATA_BYTES)
/* sdport.sys (26300) SdhostIssueRequest arms the port's own timer before it
 * calls the miniport: 10 s for a request with data and again for its
 * StartTransfer, 1 s for one without (0x2d10-0x2d78). Once it expires the port
 * resets the host and completes the IRP itself. SdPortCompleteRequest does not
 * check for that, so a completion that comes later ends the next request's
 * IRP. Every phase of a request therefore ends SD_PORT_MARGIN before the
 * port's limit, and none is completed within SD_PORT_TICK of it: a KTIMER runs
 * from the last clock tick, up to 15.625 ms ago (MSDN KeSetTimer). */
#define SD_PORT_DATA_100NS 100000000ULL
#define SD_PORT_COMMAND_100NS 10000000ULL
#define SD_PORT_MARGIN_100NS 500000ULL
#define SD_PORT_TICK_100NS 200000ULL
/* dumpsdport has no such timer; it polls each phase of a request for 5 s
 * (SdhostDumpProcessBusRequest, 0x1e44). */
#define SD_DUMP_PHASE_100NS 50000000ULL
#define SD_SLOW_REQUEST_MS 1000U
/* CMD_TIMEOUT, 500 ms (mtk-mmc.h:413): what msdc_command_resp_polling gives
 * a command it polls for its response (mtk-mmc.c:1731-1748, 1826). */
#define SD_COMMAND_TIMEOUT_100NS 5000000ULL
/* msdc_cmd_is_ready allows 20 ms (mtk-mmc.c:1694-1720). Poll from the timer
 * DPC so the SDPORT submission holds its request without stalling at
 * DISPATCH_LEVEL. */
#define SD_COMMAND_READY_100NS 200000ULL
/* DAT_TIMEOUT, 5 s (mtk-mmc.h:414): the request timeout msdc_start_command
 * arms for every command and msdc_start_data arms again for the data phase
 * (mtk-mmc.c:1786, 1464). It is the only limit on a command Linux waits for
 * by interrupt, which is an R1B command (mtk-mmc.c:1365-1393, 1801-1803).
 * A write's programming time after its last block is not part of it: Linux
 * polls for that up to MMC_BLK_TIMEOUT_MS, 10 s (block.c:78, 2083). */
#define SD_REQUEST_TIMEOUT_100NS 50000000ULL
/* Erase: CMD32 and CMD33 (R1) give the first and last write block, CMD38
 * (R1b) erases them while the card holds DAT0 low. */
#define SD_ERASE_WR_BLK_START 32U
#define SD_ERASE_WR_BLK_END 33U
#define SD_ERASE 38U
/* msdc_data_xfer_done gives MSDC_DMA_CTRL_STOP 20 ms to clear
 * (mtk-mmc.c:2130-2131). */
#define SD_DMA_STOP_TIMEOUT_100NS 200000ULL
#define SD_DMA_QUIESCE_POLL_US 100U
/* Interrupt-driven phases: MSDC1 raises the status bits the command and DMA
 * engines consume (Linux mtk-sd cmd_ints_mask/data_ints_mask), so the line
 * only wakes the slot DPC. Phases with no interrupt (R1b and write busy on
 * DAT0, DMA stop) poll every millisecond on a high-resolution timer; an
 * interrupt-driven phase keeps a slow poll in case an interrupt is lost. */
#define SD_WAKE_SOURCES (MTK_SD_COMMAND_IRQ_MASK | MTK_SD_DMA_IRQ_MASK | MSDC_AUTO_STOP_MASK)
#define SD_POLL_100NS 10000LL
#define SD_FALLBACK_100NS 100000LL
#define SD_FIFO_COUNTS 0x00ff00ffU
/*
 * Block request recovery, as mainline mmc_blk_mq_rw_recovery with
 * mmc_blk_fix_state: after a command, data or timeout error on CMD17/18/24/25
 * the slot stops the DMA engine (msdc_data_xfer_done), resets MSDC1
 * (msdc_reset_hw), asks the card where it is (CMD13), ends a transfer it
 * still holds open (CMD12) and polls CMD13 until the card is back in TRAN.
 * It then sends the block command again, at most SD_DATA_RETRIES times
 * (MMC_DATA_RETRIES), after a CRC error in a tuned mode only once the delays
 * have been tuned again (mmc_retune_needed). CMD13 failing SD_STATUS_TRIES
 * times in a row gets a blind CMD12 as mmc_blk_fix_state sends; twice that
 * many ends recovery. The card has SD_RECOVERY_TIMEOUT_100NS to return to
 * TRAN. The small reads of card setup (CMD6, ACMD13, ACMD51) recover the same
 * way: sdport sends each once, and a card it cannot set up is a lost disk.
 */
#define SD_DATA_RETRIES 2U
#define SD_STATUS_TRIES 2U
#define SD_RECOVERY_TIMEOUT_100NS 10000000ULL
#define SD_R1_STATE(Response) (((Response) >> 9) & 0xfU)
#define SD_R1_READY_FOR_DATA (1U << 8)
#define SD_STATE_TRAN 4U
#define SD_STATE_DATA 5U
#define SD_STATE_RCV 6U
#define SD_STATE_PRG 7U
enum {
    SdRecoveryIdle = 0,
    SdRecoveryDrain,    /* wait for the DMA engine to stop */
    SdRecoveryReset,    /* reset MSDC1 before any further card command */
    SdRecoveryStatus,   /* CMD13: where the card is */
    SdRecoveryStop,     /* CMD12: end the transfer the card still holds open */
    SdRecoveryTune,     /* CMD19 at every delay, then CMD13 again */
    SdRecoveryApp,      /* CMD55: the command to send again is an ACMD */
    SdRecoveryResend    /* the card is in TRAN: arm the data path, send again */
};
/* A command without data that got no valid answer is sent again this often
 * (MMC_CMD_RETRIES, core.h:18), an ACMD behind its CMD55 (sd_ops.c:76-106).
 * CMD8 goes behind another CMD0, as in mmc_sd_get_cid: that CMD0 got lost shows
 * only now. CMD7 goes behind CMD7 0 (mmc_deselect_cards): the card it selected
 * with a damaged answer gives no second one. */
#define SD_COMMAND_RETRIES 3U
#define SD_NO_PREFIX 0xffU
/* A power-on the PMIC broker is too busy for is asked again: sdport drops the
 * disk when one fails (0x8cc0-0x8ce0). */
#define SD_POWER_TRIES 10U
#define SD_POWER_RETRY_US 1000U
/* ReviveCard: how long a card that still programs is waited for
 * (MMC_BLK_TIMEOUT_MS, block.c:78), the pause between two looks at it, and
 * between two ACMD41 (mmc_send_app_op_cond). */
#define SD_PROGRAM_TIMEOUT_100NS 100000000ULL
#define SD_CARD_POLL_US 1000U
#define SD_OCR_POLL_US 10000U

/*
 * UHS-I. The firmware hands the boot card over at 1.8 V (new firmware) or at
 * 3.3 V, and only firmware can switch it: no broker call lowers VMC. The slot
 * keeps the voltage it finds, 3.3 V after a power cycle, and does not report
 * SignalingVoltage18V, so sdport sends no CMD11 (0xc508); it takes SDR104 or
 * SDR50 when the card offers them (0xce58), which a card at 3.3 V does not
 * (mainline sd.c:1018-1030), and asks for 208000 or 100000 kHz (0xa700).
 * It checks neither the function CMD6 reports nor has it a way back: any
 * error up to the end of SdExecuteTuning drops the disk (0xb4e8-0xb650). The
 * slot therefore follows the mode the card reports, and when no delay works
 * steps down itself: SDR104, SDR50, High Speed. CardMode is the group 1
 * function in byte 16 of the CMD6 answer (sd.c:512-524).
 */
enum {
    SdModeNormal = 0,
    SdModeHigh = 1,
    SdModeSdr50 = 2,
    SdModeSdr104 = 3
};
#define SD_PORT_MAX_KHZ 208000U
#define SD_HIGH_SPEED_HZ 50000000U
#define SD_NORMAL_SPEED_HZ 25000000U
#define SD_SWITCH_ACCESS_MODE 0x80fffff0U /* CMD6 mode 1, group 1 (sd_ops.c:339-352) */
#define SD_OCR_READY 0x80000000U
#define SD_BLOCK_BYTES 64U                /* a CMD19 or CMD6 answer */
/* 40 CMD19 are to take less than 150 ms (mmc_ops.c:703-707). */
#define SD_TUNE_TIMEOUT_100NS 37500ULL
#define SD_SWITCH_TIMEOUT_100NS (MTK_SD_READ_TIMEOUT_NS / 100U)
#define SD_BLOCK_POLL_US 5U

/*
 * Crash dump and hibernation (dumpsdport). crashdmp calls DriverEntry
 * without a driver object, then Initialize with CrashdumpMode on a zeroed
 * private extension, on one processor at HIGH_LEVEL with interrupts off.
 * The port then polls: IssueRequest, Interrupt until it reports the
 * request's events, RequestDpc, and for a data command the StartTransfer
 * from inside SdPortCompleteRequest. Its own deadline reaches RequestDpc as
 * SDPORT_EVENT_ERROR. Nothing in this mode may wait, take a lock, queue a
 * DPC or work item, arm a timer, allocate, write the registry or evaluate
 * ACPI, and KeQueryInterruptTime stands still (SlotTime).
 * dumpsdport moves at most MTK_SD_DUMP_BYTES per request and gives every
 * scatter/gather request a noncached descriptor buffer below 4 GB of
 * DmaDescriptorSize bytes per map register of the live adapter, so
 * DmaDescriptorSize alone holds the chain of the largest dump transfer
 * (MTK_SD_DUMP_TABLE_BYTES). Its small transfers (SCR, SWITCH status) are
 * PIO and use the MSDC1 FIFO (MtkSdServiceFifo).
 */
#define SD_DUMP_PIO_BYTES 512U
#define MSDC_CFG_PIO (1U << 3)
#define SD_FIFO_CLEAR_US 1000U
#define SD_MEDIA_ABSENT_NOTIFY  0x80U
#define SD_MEDIA_PRESENT_NOTIFY 0x81U

C_ASSERT(MTK_SD_DMA_TABLE_BYTES <= SD_BUFFER_OFFSET);
C_ASSERT(MTK_SD_DUMP_DESCRIPTORS <= MTK_SD_DMA_MAX_DESCRIPTORS);
C_ASSERT((SD_DUMP_PIO_BYTES & 3U) == 0);

/* Card-detect, bus-operation and command events, kept under Services\MtkSd
 * as REG_BINARY MtkSlot, so a started host without a card disk can be
 * explained from WinPE with reg query. Line is the Driver.c source line of
 * the event; Flags holds HostReady (bit 0), Power.Settled (1), HostClockOpen
 * (3), CardRemoved (4) and Removing (5). A completed command is noted
 * with its full 32-bit response (status = command index) or, on failure,
 * with its NTSTATUS. Successful block I/O, CMD12 and CMD13 only count in
 * Routine, and so does every other success once a block transfer has ended:
 * SDPORT sets the card up again after each 30 s without I/O, which would push
 * the failures out of the ring.
 * A card power change is noted with value 0x535000E0 + MTK_SD_POWER_EVENT,
 * plus 0x100 for power-on: 1 lease taken, 2 lease given back, 3 firmware
 * rails adopted (PRM not open), 4 power-off deferred (PRM not open), 5 the
 * adopted rails taken under a lease, 6 lease taken and given back after
 * adoption, 7 rails taken down (CutPower). Its status is the PRM result
 * behind 3 and 4: 0xC0EE020D while the PRM interface is closed, or
 * STATUS_DEVICE_BUSY. */
#define SD_NOTE_SLOTS 32U
#define SD_POWER_NOTE(On, Event) (0x535000E0U + ((On) ? 0x100U : 0U) + (ULONG)(Event))
#define SD_NOTE_REQUEST_BUSY 0x53510001U
#define SD_NOTE_REQUEST_BUSY_SDC_STS 0x53510002U
#define SD_NOTE_COMMAND_WAIT 0x53510003U
/* Block request recovery: value 0x5352CCTS, status the error being
 * recovered. CC is the block command, T the times it was sent again so far,
 * S the step: 1 recovery started, 2 block command sent again, 3 recovery
 * ended without a good transfer, 4 MSDC1 did not come out of reset, 5 DMA
 * STOP did not finish even after a reset (no command is issued until the
 * engine stops or SDPORT resets the host), 6 no delay worked when the slot
 * tuned again (the next SdResetHost steps the card down). */
#define SD_NOTE_RECOVERY(Step, Index) (0x53520000U | ((ULONG)(Index) << 8) | (Step))
/* The interrupt callback claimed the MSDC1 line while MSDC_INTEN read all
 * ones: value SD_NOTE_INTERRUPT_UNREAD, status the claims so far. */
#define SD_NOTE_INTERRUPT_UNREAD 0x53490001U
/* D2: 1 the card is kept, 6 it is back. */
#define SD_NOTE_SUSPENDED 0x53500001U
#define SD_NOTE_RESUMED 0x53500006U
/* With the command index: a request that took SD_SLOW_REQUEST_MS or longer
 * (status: milliseconds), one left to the port because its timer may have
 * expired (status: the result it had), and a command sent again (status: its
 * error, try in bits 15:8). */
#define SD_NOTE_SLOW 0x53540000U
#define SD_NOTE_LATE 0x53550000U
#define SD_NOTE_RESENT 0x53560000U
/* One companion to an existing slow StartTransfer note. The timestamp
 * belongs to the first observation of XFER_COMPL. See SlowWriteTiming. */
#define SD_NOTE_WRITE_IRQ  0x53590000U
#define SD_NOTE_WRITE_POLL 0x535a0000U
/* A sweep of the delays: value mode, falling edge, delay; status the length of
 * the window, 0 when no delay worked. */
#define SD_NOTE_TUNED(Mode, Falling, Delay) \
    (0x53570000U | ((ULONG)(Mode) << 12) | ((Falling) ? 0x100U : 0U) | (ULONG)(Delay))
/* A card that did not come back to TRAN after a failed request: value the
 * command its new setup failed at, 0 when it works again, SD_REVIVE_REMOVED
 * when SDCD does not see it either; status the result of the power cycle
 * (STATUS_NOT_SUPPORTED: the broker cannot take the rails down). */
#define SD_NOTE_REVIVED 0x53580000U
#define SD_REVIVE_REMOVED 0xffU
#define SD_REVIVE_POWER 0xfeU
#define SD_REVIVE_PROGRAMMING 0xfdU /* timed out with the card still writing, no cut or CMD0 */
#define SD_BUSY_BUS_OPERATION 0x1U
#define SD_BUSY_ACTIVE_REQUEST 0x2U
#define SD_BUSY_COMMAND_ENGINE 0x4U
#define SD_BUSY_REQUIRES_RESET 0x8U
#define SD_RECORD_WRITES 128U
/* In the second half of the existing budget, save up to four repeated
 * successful slow writes together. New peaks and other events still
 * publish immediately. Four pairs occupy only a quarter of the ring. */
#define SD_SLOW_WRITE_BATCH 4U
typedef struct {
    USHORT Line;
    UCHAR Present;
    UCHAR Flags;
    ULONG Status;
    ULONG Value;
    ULONG Ms;
} SD_NOTE;
typedef struct {
    ULONG Version;
    volatile LONG Count;
    ULONG Writes;
    volatile LONG Routine;
    SD_NOTE Notes[SD_NOTE_SLOTS];
} SD_RECORD;
C_ASSERT(sizeof(SD_NOTE) == 16);
C_ASSERT(sizeof(SD_RECORD) == 16 + 16 * SD_NOTE_SLOTS);
/* Block totals stay in RAM during ordinary I/O. MtkSdIo is published for
 * negotiated hardware changes, recovery events, failures, or slow requests.
 * A transfer runs from CMD17/18/24/25 to the last block; Rounds counts the
 * per-block hand-overs to SDPORT (PIO), Passes the slot DPC runs, and ReadUs/
 * WriteUs the summed transfer times. */
#define SD_IO_ALERT_MS 2000U
/* The longest of a kind, what it was and when it ended (ms since boot). */
typedef struct {
    ULONG Ms;
    ULONG What;
    ULONG At;
} SD_IO_LONGEST;

enum { SdWriteFirstIrq = 1, SdWriteFirstPoll = 2 };

typedef struct {
    ULONG CompletedMs;
    ULONG TotalUs;
    ULONG Blocks;
    ULONG Command;
    ULONG FirstSource;          /* 0: unavailable; IRQ or a locked status read */
    ULONG FirstSeenUs;          /* DMA start to first XFER_COMPL observation */
    ULONG PendingChecks;
    ULONG LastPendingUs;        /* DMA start to last confirmed incomplete */
    ULONG MaxCheckGapUs;        /* includes start and first XFER_COMPL */
    ULONG FirstToServiceUs;
    ULONG ServiceToStopUs;
} SD_WRITE_OBSERVATION;

typedef struct {
    ULONG Version;
    ULONG RecordWrites;
    ULONG Ms;
    ULONG ReadCommands;
    ULONG WriteCommands;
    ULONG ReadBlocks;
    ULONG WriteBlocks;
    ULONG Errors;
    ULONG Rounds;
    ULONG Passes;
    ULONG MaxUs;
    ULONG MaxIndex;
    ULONG ClockKhz;
    ULONG BusWidth;
    ULONG Interrupts;   /* v2: MSDC1 interrupts that woke the slot */
    ULONG PollWakes;    /* v2: high-resolution poll timer expiries */
    ULONGLONG ReadUs;
    ULONGLONG WriteUs;
    /* v3. A freeze with a long Request is the card's, with a long Bus the
     * firmware's (Acpi, Power), with a long Gap it lies above the slot. */
    SD_IO_LONGEST Request;  /* command index */
    SD_IO_LONGEST Gap;      /* no request from SDPORT; the command that ended it */
    SD_IO_LONGEST Bus;      /* SDPORT_BUS_OPERATION_TYPE */
    SD_IO_LONGEST Acpi;     /* one method, its name */
    SD_IO_LONGEST Power;    /* card rails with all repeats, 1 on, 0 off */
    ULONG Recoveries;       /* failed block transfers taken up again */
    ULONG Resends;          /* commands sent again */
    ULONG Tunings;          /* sweeps of the delays */
    ULONG Revivals;         /* cards set up again (ReviveCard) */
    ULONG Late;             /* requests left to SDPORT's timer (SD_NOTE_LATE) */
    ULONG Dropped;          /* requests a bus operation took from the slot */
    ULONG Absent;           /* SDCD 0 with a card in use */
    ULONG PowerOffs;
    ULONG PowerOns;
    ULONG Mode;             /* CardMode, bits 15:8 the fastest mode still allowed */
    ULONG Sampling;         /* delay, bit 8 falling edge, bit 9 tuned */
    ULONGLONG TunePass[2];  /* delays the last sweep read at, rising and falling */
    /* v4. All MaxWrite fields describe the same successful, unretried
     * request. These are host observations, including scheduling delays. */
    ULONG SlowWrites;
    ULONG MaxWriteUs;
    ULONG MaxWriteBlocks;
    ULONG MaxWriteSetupUs;
    ULONG MaxWriteDmaUs;
    ULONG MaxWriteStopUs;
    ULONG MaxWriteBusyUs;
    ULONG SplitStops;       /* DMA finished before automatic CMD12 */
    /* v5. Keep the split with the corresponding write beyond MtkSlot's cap. */
    SD_WRITE_OBSERVATION PeakWrite;
    SD_WRITE_OBSERVATION LastSlowWrite;
} SD_IO_RECORD;
C_ASSERT(FIELD_OFFSET(SD_IO_RECORD, SlowWrites) == 200);
C_ASSERT(FIELD_OFFSET(SD_IO_RECORD, PeakWrite) == 232);
C_ASSERT(FIELD_OFFSET(SD_IO_RECORD, LastSlowWrite) == 276);
C_ASSERT(sizeof(SD_IO_RECORD) == 320);
C_ASSERT(sizeof(SD_IO_RECORD) <= sizeof(SD_RECORD));
typedef struct {
    ULONG Count;
    struct { ULONG Line, Status, Value; } Note[2];
} SD_PASS_NOTES;

typedef struct {
    PVOID Registers;
    PDEVICE_OBJECT AcpiDevice;
    PDMA_ADAPTER DmaAdapter;
    PUCHAR CommonBuffer;
    PHYSICAL_ADDRESS LogicalAddress;
    MTK_SD_POWER Power;
    MTK_SD_DMA_IO Io;
    MTK_SD_HOST_IO Host;
    MTK_SD_TIMEOUT_CACHE TimeoutCache[2];
    PVOID TopRegisters;     /* EMMC_TOP; NULL in dump mode */
    MTK_SD_RESET Reset;
    MTK_SD_COMMAND Command;
    MTK_SD_DMA Dma;
    KSPIN_LOCK Lock;
    KMUTEX Control;
    KTIMER Timer;
    PEX_TIMER PollTimer;    /* high resolution; NULL: Timer, tick-rounded */
    KDPC Dpc;
    volatile LONG Interrupts;
    volatile LONG PollWakes;
    volatile LONG UnreadInterrupts; /* claimed with MSDC_INTEN unreadable (ISR) */
    ULONG UnreadNoted;              /* UnreadInterrupts last noted, under Lock */
    PSDPORT_REQUEST ActiveRequest;
    BOOLEAN WaitingForBus;
    ULONGLONG RequestStart; /* the request accepted last (BeginRequest) */
    ULONGLONG RequestEnd;   /* no phase of it runs longer */
    ULONGLONG RequestLimit; /* it is not completed any more */
    ULONGLONG IdleSince;    /* the last one ended */
    UCHAR RequestIndex;
    UCHAR CommandTries;     /* times its command was sent again */
    UCHAR Prefix;           /* the command that goes first, or is in flight; SD_NO_PREFIX */
    ULONG AppArgument;      /* the RCA of SDPORT's last CMD55 */
    ULONGLONG Deadline;
    ULONGLONG DrainDeadline;
    uint32_t SourceClockHz;
    uint32_t CardClockHz;
    ULONG PendingClockHz;
    ULONG BusWidth;
    ULONG DataBytes;
    USHORT DataBlockSize;
    USHORT DataBlocksRemaining;
    NTSTATUS DataStatus;
    SDPORT_TRANSFER_DIRECTION DataDirection;
    SDPORT_TRANSFER_METHOD DataTransferMethod;
    MTK_SD_DMA_SEGMENT SgSegments[MTK_SD_DMA_MAX_DESCRIPTORS];
    ULONG SgCount;      /* SgSegments in use by the armed transfer */
    /* The response SDPORT reads (GetResponse): the last command a request
     * waited for. Recovery's own CMD13 and CMD12 leave it alone. */
    ULONG Response[4];
    /* Block request recovery (SD_DATA_RETRIES), under Lock. */
    MTK_SD_COMMAND_REQUEST BlockCommand; /* the data command as issued; Index 0: not one to repeat */
    BOOLEAN BlockApp;                    /* it is an ACMD */
    ULONGLONG RecoveryDeadline;
    NTSTATUS RecoveryStatus;    /* the error recovered from, the result if recovery ends */
    UCHAR Recovery;             /* SdRecovery* step; SdRecoveryIdle when none runs */
    UCHAR RecoveryTries;        /* times BlockCommand was sent again */
    UCHAR StatusFailures;       /* CMD13 transport failures in this recovery */
    BOOLEAN RecoveryOver;       /* recovery ended; DataStatus is the transfer's result */
    BOOLEAN ResendInternal;     /* the command in flight is a re-send no request waits for */
    BOOLEAN BlindStopSent;      /* this recovery sent CMD12 without a CMD13 answer */
    BOOLEAN RecoveryTuned;      /* this recovery tuned the delays */
    BOOLEAN StepDown;           /* tuning did not help: the next SdResetHost slows the card */
    BOOLEAN DrainResetStarted;
    BOOLEAN DrainTimedOut;      /* DMA STOP did not finish, even after a reset */
    BOOLEAN PayloadReady;       /* a write's data is in place for the engine (StartWrite) */
    BOOLEAN RcaValid;           /* SDPORT selected the card with CMD7 */
    BOOLEAN CardDoubt;          /* a request on it failed: ask it before the next one */
    BOOLEAN ProgramPending;     /* write or erase may outlive the request and MSDC1 reset */
    BOOLEAN ProgramReported;    /* CMD13 has explicitly reported PRG since the last ready state */
    USHORT Rca;                 /* its address, and the one SDPORT knows (CardArgument) */
    USHORT PortRca;
    ULONG Cid[4];               /* its CMD2 answer and the ACMD41 it was ready for */
    ULONG OcrArgument;
    /* Recovery notes of one DPC pass, written once Lock is released. */
    SD_PASS_NOTES PassNotes;
    UCHAR CardMode;             /* selected CMD6 group 1 function */
    UCHAR CardModeSupport;      /* CMD6 status group 1 support at the current signaling voltage */
    UCHAR ModeLimit;            /* the fastest mode that has worked at this voltage */
    BOOLEAN Tuned;              /* TunedDelay and TunedFalling suit the card and mode */
    BOOLEAN TunedFalling;
    UCHAR TunedDelay;
    UCHAR TunePoint;            /* the sweep: delay, plus MTK_SD_DELAYS on the falling edge */
    ULONGLONG TunePass[2];
    /* The slot's own 64-byte read (AdvanceBlockRead). */
    ULONGLONG BlockDeadline;    /* 0: none runs */
    BOOLEAN BlockIssued;
    BOOLEAN BlockCrc;
    DECLSPEC_ALIGN(4) UCHAR Block[SD_BLOCK_BYTES];
    BOOLEAN WaitDat0;
    BOOLEAN AutoStop;
    BOOLEAN AutoStopDone;
    BOOLEAN DmaDone;
    BOOLEAN HostClockOpen;
    BOOLEAN HostReady;
    BOOLEAN CardPresent;
    BOOLEAN CardRemoved;
    BOOLEAN CardOut;            /* SDCD read low since the last power-on */
    BOOLEAN Busy;
    BOOLEAN Removing;
    BOOLEAN Suspended;          /* D2: the card stays powered and selected (SlotSaveContext) */
    /* Dump mode (MTK_SD_DUMP_BYTES). */
    BOOLEAN CrashdumpMode;
    BOOLEAN Fifo;           /* the data phase uses the MSDC1 FIFO, not DMA */
    BOOLEAN FifoStarted;    /* a FIFO write has its payload in Bounce */
    MTK_SD_FIFO FifoData;
    PSDPORT_REQUEST DumpCompletion; /* found by Interrupt, delivered by RequestDpc */
    NTSTATUS DumpStatus;
    PUCHAR Bounce;          /* PIO data: the common buffer, or DumpPio */
    DECLSPEC_ALIGN(8) UCHAR DumpPio[SD_DUMP_PIO_BYTES];
    ACPI_INTERFACE_STANDARD2 CardNotify;
    PIO_WORKITEM CardDetectWork;
    KEVENT CardDetectIdle;
    // Protected by Lock. Pending: the worker has an SDCD sample to take.
    BOOLEAN CardDetectPending;
    BOOLEAN CardDetectQueued;
    BOOLEAN CardDetectClosing;
    PIO_WORKITEM RecordWork;
    volatile LONG RecordState;
    volatile LONG RecordDirty;
    SD_RECORD Record;
    /* The block transfer in flight (IoActive) and the MtkSdIo totals. */
    SD_IO_RECORD IoRecord;
    volatile LONG IoGeneration;
    volatile LONG IoWrittenGeneration;
    ULONGLONG IoAlert;
    ULONGLONG IoStart;
    ULONGLONG WriteStarted, WriteDmaEnd, WriteBusyStart;
    /* ISR and slot lock owner share only this aligned latch. Zero is
     * inactive, negative is a fresh arm, positive is the first IRQ time. */
    volatile LONG64 WriteIrq;
    ULONG WriteSequence;
    ULONG BufferedSlowWrites;   /* under Lock, reset when MtkSlot is copied */
    ULONGLONG WriteObserved, WriteService;
    ULONGLONG WriteLastPending, WriteMaxCheckGap;
    ULONG WritePendingChecks;
    BOOLEAN WriteByIrq;
    BOOLEAN IoRecovered, WaitedForAutoStop;
    ULONG IoBlocks;
    UCHAR IoIndex;
    BOOLEAN IoWrite;
    BOOLEAN IoActive;
} MTK_SD_SLOT;
C_ASSERT((FIELD_OFFSET(MTK_SD_SLOT, WriteIrq) & 7U) == 0);

static IO_WORKITEM_ROUTINE RecordWorker;
typedef enum { SdIoNegotiated, SdIoAlert, SdIoTransition } SD_IO_EVENT;
static void QueueIoSnapshot(MTK_SD_SLOT *Slot, SD_IO_EVENT Event);

/* The clock of every limit. KeQueryInterruptTime is only accurate within a
 * clock tick, up to 15.625 ms of a 20 ms limit (MSDN
 * KeQueryInterruptTimePrecise), and stands still in dump mode. */
static ULONGLONG
SlotTime(void)
{
    ULONG64 Counter;
    return KeQueryInterruptTimePrecise(&Counter);
}

/* Slot->Lock and Slot->Control. Dump mode runs alone with interrupts off,
 * where raising IRQL or waiting is not allowed. */
static KIRQL
SlotLock(MTK_SD_SLOT *Slot)
{
    KIRQL Irql = HIGH_LEVEL;

    if (!Slot->CrashdumpMode) {
        KeAcquireSpinLock(&Slot->Lock, &Irql);
    }
    return Irql;
}

static void
SlotUnlock(MTK_SD_SLOT *Slot, KIRQL Irql)
{
    if (!Slot->CrashdumpMode) {
        KeReleaseSpinLock(&Slot->Lock, Irql);
    }
}

static void
SlotControl(MTK_SD_SLOT *Slot)
{
    if (!Slot->CrashdumpMode) {
        KeWaitForSingleObject(&Slot->Control, Executive, KernelMode, FALSE, NULL);
    }
}

static void
SlotReleaseControl(MTK_SD_SLOT *Slot)
{
    if (!Slot->CrashdumpMode) {
        KeReleaseMutex(&Slot->Control, FALSE);
    }
}

/* Written synchronously beside MtkSlot, so a host that never reaches the
 * asynchronous slot record still says how far it got (PASSIVE_LEVEL only):
 * MtkSdEntry and MtkSdSlots hold milliseconds since boot when DriverEntry
 * and GetSlotCount ran; MtkSlotInit the last SlotInitialize step:
 * 0x80 entered, 1..6 the check that refused, 0x81 before card detect,
 * 0x100 | present when it returned success, 0x200 | step on a failure. */
static void
SdMark(PCWSTR Name, ULONG Value)
{
    if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
        (void)RtlWriteRegistryValue(RTL_REGISTRY_SERVICES, L"MtkSd", Name, REG_DWORD,
                                    &Value, sizeof(Value));
    }
}

enum {
    SdInitResources = 1,
    SdInitAcpi,
    SdInitPower,
    SdInitDma,
    SdInitCardDetect
};

static NTSTATUS
SdInitResult(ULONG Stage, ULONG Detail, NTSTATUS Status)
{
    if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
        SdMark(L"MtkSdInitStage", Stage);
        SdMark(L"MtkSdInitDetail", Detail);
        SdMark(L"MtkSdInitStatus", (ULONG)Status);
        if (!NT_SUCCESS(Status)) {
            DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                       "MtkSd: initialize stage %lu status 0x%08lx detail %lu\n",
                       Stage, (ULONG)Status, Detail);
        }
    }
    return Status;
}

static ULONG
SdBootMs(void)
{
    return (ULONG)(KeQueryInterruptTime() / 10000ULL);
}

static BOOLEAN
NoteLongest(SD_IO_LONGEST *Longest, ULONGLONG Start, ULONG What)
{
    const ULONG Ms = (ULONG)((SlotTime() - Start) / 10000ULL);

    if (Ms > Longest->Ms) {
        *Longest = (SD_IO_LONGEST){Ms, What, SdBootMs()};
        return TRUE;
    }
    return FALSE;
}

/* DISPATCH_LEVEL or lower, outside Slot->Lock. */
static void
QueueRecord(MTK_SD_SLOT *Slot)
{
    const LONG IoGeneration = InterlockedCompareExchange(&Slot->IoGeneration, 0, 0);
    const LONG IoWritten = InterlockedCompareExchange(&Slot->IoWrittenGeneration, 0, 0);

    if (Slot->RecordWork != NULL &&
        ((Slot->RecordDirty != 0 && Slot->Record.Writes < SD_RECORD_WRITES) || IoGeneration != IoWritten) &&
        InterlockedCompareExchange(&Slot->RecordState, 1, 0) == 0) {
        IoQueueWorkItem(Slot->RecordWork, RecordWorker, DelayedWorkQueue, Slot);
    }
}

static UCHAR
NoteFlags(const MTK_SD_SLOT *Slot)
{
    return (UCHAR)((Slot->HostReady ? 1U : 0U) | (Slot->Power.Settled ? 2U : 0U) |
                   (Slot->HostClockOpen ? 8U : 0U) | (Slot->CardRemoved ? 16U : 0U) |
                   (Slot->Removing ? 32U : 0U));
}

/* DISPATCH_LEVEL or lower. The registry write runs later in one PASSIVE
 * system worker; the queued item holds the FDO, so the driver cannot unload
 * under it. RecordState: 0 idle, 1 queued, 2 closed by FreeRecordWork. */
static void
SdNoteAt(MTK_SD_SLOT *Slot, ULONG Line, ULONG Status, ULONG Value)
{
    if (Slot->CrashdumpMode) {
        return;
    }
    ULONG Index = (ULONG)InterlockedIncrement(&Slot->Record.Count) - 1U;
    SD_NOTE *Note = &Slot->Record.Notes[Index % SD_NOTE_SLOTS];

    Note->Line = (USHORT)Line;
    Note->Present = Slot->CardPresent;
    Note->Flags = NoteFlags(Slot);
    Note->Status = Status;
    Note->Value = Value;
    Note->Ms = (ULONG)(KeQueryInterruptTime() / 10000ULL);
    InterlockedExchange(&Slot->RecordDirty, 1);
    QueueRecord(Slot);
}
#define SdNote(Slot, Status, Value) SdNoteAt((Slot), __LINE__, (ULONG)(Status), (ULONG)(Value))

/* A step of card setup: its success is routine once a read has ended
 * (SD_NOTE_SLOTS). */
static void
SdNoteSetupAt(MTK_SD_SLOT *Slot, ULONG Line, bool Success, ULONG Status, ULONG Value)
{
    if (Slot->CrashdumpMode) {
        return;
    }
    if (Success && Slot->IoRecord.ReadCommands != 0) {
        InterlockedIncrement(&Slot->Record.Routine);
    } else {
        SdNoteAt(Slot, Line, Status, Value);
    }
}
#define SdNoteSetup(Slot, Success, Status, Value) \
    SdNoteSetupAt((Slot), __LINE__, (Success), (ULONG)(Status), (ULONG)(Value))

/* Under Lock, where the note worker cannot be queued: keep a note for
 * WritePassNotes. A pass keeps its first notes; one past those is dropped. */
static void
PassNoteAt(MTK_SD_SLOT *Slot, ULONG Line, ULONG Status, ULONG Value)
{
    SD_PASS_NOTES *Notes = &Slot->PassNotes;

    if (Notes->Count < RTL_NUMBER_OF(Notes->Note)) {
        Notes->Note[Notes->Count].Line = Line;
        Notes->Note[Notes->Count].Status = Status;
        Notes->Note[Notes->Count].Value = Value;
        Notes->Count++;
    }
}
#define PassNote(Slot, Status, Value) PassNoteAt((Slot), __LINE__, (ULONG)(Status), (ULONG)(Value))

/* Under Lock: take the pass's notes, to write once the lock is released. */
static SD_PASS_NOTES
TakePassNotes(MTK_SD_SLOT *Slot)
{
    SD_PASS_NOTES Notes = Slot->PassNotes;

    Slot->PassNotes.Count = 0;
    return Notes;
}

/* A failure MSDC1 reported, as opposed to card status (R1), removal or a
 * cancel. */
static BOOLEAN
TransportError(NTSTATUS Status)
{
    return Status == STATUS_IO_TIMEOUT || Status == STATUS_CRC_ERROR || Status == STATUS_IO_DEVICE_ERROR;
}

/* Under Lock, for a request the slot accepts (SD_PORT_DATA_100NS). */
static void
BeginRequest(MTK_SD_SLOT *Slot, const SDPORT_REQUEST *Request)
{
    const ULONGLONG Limit = Slot->CrashdumpMode ? SD_DUMP_PHASE_100NS :
                            Request->Command.TransferType > SdTransferTypeNone ? SD_PORT_DATA_100NS :
                            SD_PORT_COMMAND_100NS;

    Slot->RequestStart = SlotTime();
    Slot->RequestEnd = Slot->RequestStart + Limit - SD_PORT_MARGIN_100NS;
    Slot->RequestLimit = Slot->CrashdumpMode ? MAXULONGLONG : Slot->RequestStart + Limit - SD_PORT_TICK_100NS;
    Slot->RequestIndex = Request->Command.Index;
    Slot->CommandTries = 0;
    Slot->Prefix = SD_NO_PREFIX;
    if (Slot->IdleSince != 0) {
        NoteLongest(&Slot->IoRecord.Gap, Slot->IdleSince, Slot->RequestIndex);
    }
}

/* The end of a phase that may take Limit, within the request. */
static ULONGLONG
Until(const MTK_SD_SLOT *Slot, ULONGLONG Now, ULONGLONG Limit)
{
    return min(Now + Limit, Slot->RequestEnd);
}

/* Under Lock: the active request leaves the slot. */
static PSDPORT_REQUEST
EndRequest(MTK_SD_SLOT *Slot)
{
    PSDPORT_REQUEST Request = Slot->ActiveRequest;

    if (Request != NULL) {
        Slot->ActiveRequest = NULL;
        Slot->IdleSince = SlotTime();
        NoteLongest(&Slot->IoRecord.Request, Slot->RequestStart, Slot->RequestIndex);
    }
    return Request;
}

/* Under Lock: the active request, for the caller to complete with Status.
 * NULL when the port's timer for it may have expired: SDPORT then resets the
 * host and completes the IRP itself. */
static PSDPORT_REQUEST
TakeRequest(MTK_SD_SLOT *Slot, NTSTATUS Status)
{
    PSDPORT_REQUEST Request = EndRequest(Slot);

    if (Status != STATUS_SUCCESS && Slot->RcaValid) {
        Slot->CardDoubt = TRUE;
    }
    if (Request != NULL && Slot->IdleSince >= Slot->RequestLimit) {
        Slot->IoRecord.Late++;
        PassNote(Slot, Status, SD_NOTE_LATE | Slot->RequestIndex);
        return NULL;
    }
    return Request;
}

/* DISPATCH_LEVEL or lower, outside Lock. */
static void
WritePassNotes(MTK_SD_SLOT *Slot, const SD_PASS_NOTES *Notes)
{
    BOOLEAN Snapshot = FALSE;
    for (ULONG Index = 0; Index < Notes->Count; ++Index) {
        const ULONG Kind = Notes->Note[Index].Value & 0xffff0000U;
        if ((Notes->Note[Index].Value & 0xffff000fU) == SD_NOTE_RECOVERY(1, 0) ||
            Kind == SD_NOTE_LATE || Kind == SD_NOTE_RESENT) {
            Snapshot = TRUE;
        }
        SdNoteAt(Slot, Notes->Note[Index].Line, Notes->Note[Index].Status, Notes->Note[Index].Value);
    }
    if (Snapshot) {
        QueueIoSnapshot(Slot, SdIoTransition);
    }
}

static VOID
RecordWorker(PDEVICE_OBJECT Device, PVOID Context)
{
    MTK_SD_SLOT *Slot = Context;
    SD_RECORD Copy;
    ULONG Round;
    LONG IoGeneration;
    BOOLEAN IoWriteFailed = FALSE, HaveIo = FALSE;

    UNREFERENCED_PARAMETER(Device);
    if (Slot->CrashdumpMode) {
        InterlockedExchange(&Slot->RecordState, 0);
        return;
    }
    for (Round = 0; Round < 4U && Slot->Record.Writes < SD_RECORD_WRITES &&
         InterlockedExchange(&Slot->RecordDirty, 0) != 0; Round++) {
        // Do not copy half of the pair produced by SlowWriteTiming.
        const KIRQL Irql = SlotLock(Slot);
        Slot->Record.Writes++;
        Slot->BufferedSlowWrites = 0;
        RtlCopyMemory(&Copy, &Slot->Record, sizeof(Copy));
        SlotUnlock(Slot, Irql);
        (void)RtlWriteRegistryValue(RTL_REGISTRY_SERVICES, L"MtkSd", L"MtkSlot", REG_BINARY,
                                    &Copy, sizeof(Copy));
    }
    IoGeneration = InterlockedCompareExchange(&Slot->IoGeneration, 0, 0);
    if (IoGeneration != InterlockedCompareExchange(&Slot->IoWrittenGeneration, 0, 0)) {
        KIRQL Irql = SlotLock(Slot);
        IoGeneration = InterlockedCompareExchange(&Slot->IoGeneration, 0, 0);
        if (IoGeneration != InterlockedCompareExchange(&Slot->IoWrittenGeneration, 0, 0)) {
            Slot->IoRecord.Version = 5;
            Slot->IoRecord.RecordWrites++;
            Slot->IoRecord.Interrupts = (ULONG)Slot->Interrupts;
            Slot->IoRecord.PollWakes = (ULONG)Slot->PollWakes;
            Slot->IoRecord.Ms = (ULONG)(KeQueryInterruptTime() / 10000ULL);
            Slot->IoRecord.ClockKhz = Slot->CardClockHz / 1000U;
            Slot->IoRecord.BusWidth = Slot->BusWidth;
            Slot->IoRecord.Mode = Slot->CardMode | ((ULONG)Slot->ModeLimit << 8);
            Slot->IoRecord.Sampling = Slot->TunedDelay | (Slot->TunedFalling ? 0x100U : 0U) |
                                      (Slot->Tuned ? 0x200U : 0U);
            Slot->IoRecord.TunePass[0] = Slot->TunePass[0];
            Slot->IoRecord.TunePass[1] = Slot->TunePass[1];
            RtlCopyMemory(&Copy, &Slot->IoRecord, sizeof(Slot->IoRecord));
            HaveIo = TRUE;
        }
        SlotUnlock(Slot, Irql);
        if (HaveIo) {
            const NTSTATUS Status = RtlWriteRegistryValue(RTL_REGISTRY_SERVICES, L"MtkSd", L"MtkSdIo",
                                                           REG_BINARY, &Copy, sizeof(Slot->IoRecord));
            if (NT_SUCCESS(Status)) {
                InterlockedExchange(&Slot->IoWrittenGeneration, IoGeneration);
            } else {
                IoWriteFailed = TRUE;
            }
        }
    }
    InterlockedExchange(&Slot->RecordState, 0);
    const LONG CurrentGeneration = InterlockedCompareExchange(&Slot->IoGeneration, 0, 0);
    const LONG WrittenGeneration = InterlockedCompareExchange(&Slot->IoWrittenGeneration, 0, 0);
    if ((Slot->RecordDirty != 0 && Slot->Record.Writes < SD_RECORD_WRITES) ||
        (CurrentGeneration != WrittenGeneration && (!IoWriteFailed || CurrentGeneration != IoGeneration))) {
        QueueRecord(Slot);
    }
}

/* PASSIVE_LEVEL. Waits for a queued worker; one that never runs keeps its
 * item, since freeing a queued item is worse than leaking it. */
static void
FreeRecordWork(MTK_SD_SLOT *Slot)
{
    ULONG Waited;

    if (Slot->RecordWork == NULL) {
        return;
    }
    for (Waited = 0; Waited < 1000000U; Waited += 1000U) {
        if (InterlockedCompareExchange(&Slot->RecordState, 2, 0) == 0) {
            IoFreeWorkItem(Slot->RecordWork);
            Slot->RecordWork = NULL;
            return;
        }
        SdPortWait(1000U);
    }
}

static uint32_t
ReadRegister(void *Context, uint32_t Offset)
{
    return SdPortReadRegisterUlong(((MTK_SD_SLOT *)Context)->Registers, Offset);
}

/* SD Physical Layer v7.10, section 4.3: CMD0/CMD15 can destroy data while a card
 * programs. Resetting the controller, retiring DMA and expiring the port
 * timer do not finish the card's work. Keep this state across all three.
 * Check DAT0 only for operations that could have started programming: a
 * normal low data pin during identification is not evidence of a write. */
static BOOLEAN
ProgramBusy(MTK_SD_SLOT *Slot)
{
    ULONG Pins;

    if (Slot->ProgramReported) {
        return TRUE;
    }
    if (!Slot->ProgramPending) {
        return FALSE;
    }
    if (!Slot->HostClockOpen) {
        return TRUE;
    }
    Pins = ReadRegister(Slot, MSDC_PS);
    return Pins == MAXULONG || (Pins & MSDC_DAT0) == 0;
}

static void
NoteProgramStatus(MTK_SD_SLOT *Slot, ULONG Response)
{
    if (SD_R1_STATE(Response) == SD_STATE_PRG) {
        Slot->ProgramReported = TRUE;
        Slot->ProgramPending = TRUE;
    } else if (SD_R1_STATE(Response) == SD_STATE_TRAN && (Response & SD_R1_READY_FOR_DATA) != 0) {
        Slot->ProgramReported = FALSE;
        Slot->ProgramPending = FALSE;
    }
}

static void
WriteRegister(void *Context, uint32_t Offset, uint32_t Value)
{
    SdPortWriteRegisterUlong(((MTK_SD_SLOT *)Context)->Registers, Offset, Value);
}

static void
WriteTop(void *Context, uint32_t Offset, uint32_t Value)
{
    SdPortWriteRegisterUlong(((MTK_SD_SLOT *)Context)->TopRegisters, Offset, Value);
}

static void
Fence(void *Context)
{
    UNREFERENCED_PARAMETER(Context);
    KeMemoryBarrier();
}

static void
Delay(void *Context, uint32_t Microseconds)
{
    UNREFERENCED_PARAMETER(Context);
    SdPortWait(Microseconds);
}

static NTSTATUS
AcpiComplete(PDEVICE_OBJECT Device, PIRP Irp, PVOID Context)
{
    UNREFERENCED_PARAMETER(Device);
    UNREFERENCED_PARAMETER(Irp);
    KeSetEvent((PKEVENT)Context, IO_NO_INCREMENT, FALSE);
    return STATUS_MORE_PROCESSING_REQUIRED;
}

static bool
AcpiInteger(MTK_SD_SLOT *Slot, const char Name[4], bool HasArgument, ULONG Argument, ULONGLONG *Value)
{
    union {
        ACPI_EVAL_INPUT_BUFFER_SIMPLE_INTEGER Input;
        ACPI_EVAL_OUTPUT_BUFFER Acpi;
        UCHAR Bytes[sizeof(ACPI_EVAL_OUTPUT_BUFFER) + 8];
    } Buffer = {0};
    PIO_STACK_LOCATION Stack;
    IO_STATUS_BLOCK IoStatus;
    KEVENT Event;
    PIRP Irp;
    NTSTATUS Status;
    ULONG InputBytes, Method;
    USHORT ValueBytes;
    const ULONGLONG Start = SlotTime();

    if (Slot->AcpiDevice == NULL) {
        return false;
    }
    Buffer.Input.Signature = HasArgument ? ACPI_EVAL_INPUT_BUFFER_SIMPLE_INTEGER_SIGNATURE :
                                          ACPI_EVAL_INPUT_BUFFER_SIGNATURE;
    RtlCopyMemory(Buffer.Input.MethodName, Name, 4);
    Buffer.Input.IntegerArgument = Argument;
    InputBytes = HasArgument ? sizeof(Buffer.Input) : sizeof(ACPI_EVAL_INPUT_BUFFER);
    KeInitializeEvent(&Event, NotificationEvent, FALSE);
    // SDPORT also permits APC_LEVEL callers. Complete without a thread APC.
    Irp = IoAllocateIrp(Slot->AcpiDevice->StackSize, FALSE);
    if (Irp == NULL) {
        return false;
    }
    Irp->RequestorMode = KernelMode;
    Irp->Flags = IRP_BUFFERED_IO;
    Irp->AssociatedIrp.SystemBuffer = &Buffer;
    Stack = IoGetNextIrpStackLocation(Irp);
    Stack->MajorFunction = IRP_MJ_DEVICE_CONTROL;
    Stack->Parameters.DeviceIoControl.IoControlCode = IOCTL_ACPI_EVAL_METHOD;
    Stack->Parameters.DeviceIoControl.InputBufferLength = InputBytes;
    Stack->Parameters.DeviceIoControl.OutputBufferLength = sizeof(Buffer);
    IoSetCompletionRoutine(Irp, AcpiComplete, &Event, TRUE, TRUE, TRUE);
    Status = IoCallDriver(Slot->AcpiDevice, Irp);
    if (Status == STATUS_PENDING) {
        KeWaitForSingleObject(&Event, Executive, KernelMode, FALSE, NULL);
        Status = Irp->IoStatus.Status;
    }
    IoStatus = Irp->IoStatus;
    IoFreeIrp(Irp);
    RtlCopyMemory(&Method, Name, sizeof(Method));
    KIRQL Irql = SlotLock(Slot);
    NoteLongest(&Slot->IoRecord.Acpi, Start, Method);
    SlotUnlock(Slot, Irql);
    if (Status != STATUS_SUCCESS || IoStatus.Information < sizeof(ACPI_EVAL_OUTPUT_BUFFER) ||
        IoStatus.Information > sizeof(Buffer) ||
        Buffer.Acpi.Signature != ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE || Buffer.Acpi.Count != 1 ||
        Buffer.Acpi.Length > IoStatus.Information ||
        Buffer.Acpi.Argument[0].Type != ACPI_METHOD_ARGUMENT_INTEGER) {
        return false;
    }
    ValueBytes = Buffer.Acpi.Argument[0].DataLength;
    if ((ValueBytes != sizeof(ULONG) && ValueBytes != sizeof(ULONGLONG)) ||
        Buffer.Acpi.Length < FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER, Argument[0].Data) + ValueBytes) {
        return false;
    }
    *Value = 0;
    RtlCopyMemory(Value, Buffer.Acpi.Argument[0].Data, ValueBytes);
    return true;
}

static bool
AcpiResult(MTK_SD_SLOT *Slot, const char Name[4], bool HasArgument, ULONG Argument, ULONG Expected)
{
    ULONGLONG Value;
    return AcpiInteger(Slot, Name, HasArgument, Argument, &Value) && Value == Expected;
}

static bool
SetSourceClock(void *Context, bool Enabled)
{
    return AcpiResult(Context, "SCOP", true, Enabled ? 2 : 1, 1);
}

static bool
ConfigurePadSampling(void *Context)
{
    return AcpiResult(Context, "SDTC", false, 0, 1);
}

/* Dump mode cannot evaluate SCOP or SDTC. The live driver keeps the bus
 * clock and the MSDC1 source open while the slot is started (a card clock
 * stop leaves the source running), and EMMC_TOP keeps its sampling setup
 * through an MSDC1 reset, so the dump host programs MSDC1 alone. A divider
 * change then runs with only the card clock gated, and the clock-stable wait
 * still bounds it. */
static bool
DumpSourceClock(void *Context, bool Enabled)
{
    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(Enabled);
    return true;
}

static bool
DumpPadSampling(void *Context)
{
    UNREFERENCED_PARAMETER(Context);
    return true;
}

/* SCOP's raw result for the MtkSlot record: 1 is success, 0 a refusal and
 * MAXULONG a failed evaluation. */
static ULONG
ClockOperation(MTK_SD_SLOT *Slot, ULONG Operation)
{
    ULONGLONG Value = 0;

    if (!AcpiInteger(Slot, "SCOP", true, Operation, &Value) || Value > MAXULONG) {
        return MAXULONG;
    }
    return (ULONG)Value;
}

/* Each refusal is recorded with the step (Status) and what it saw (Value). */
static bool
ResetController(MTK_SD_SLOT *Slot)
{
    ULONG Config, Dma, Result;
    uint32_t Step;

    Slot->HostReady = FALSE;
    if (!Slot->CrashdumpMode) {
        Result = ClockOperation(Slot, 0);
        if (Result != 1) {
            SdNote(Slot, 0x10, Result);
            return false;
        }
        Slot->HostClockOpen = TRUE;
    }
    Config = ReadRegister(Slot, MSDC_CFG);
    Dma = ReadRegister(Slot, MSDC_DMA_CFG);
    if (Config == MAXULONG || Dma == MAXULONG) {
        SdNote(Slot, 0x16, Config);
        SdNote(Slot, 0x12, Dma);
        return false;
    }
    /* A DMA still active (MSDC_DMA_CFG_STS) ends before SCOP(1) gates its
     * clock. Whatever this first msdc_reset_hw reports, msdc_init_hw below
     * runs it again. */
    if ((Dma & 1U) != 0) {
        SdNote(Slot, 0x12, Dma);
        (void)MtkSdResetHw(&Slot->Host);
    }
    /* The card clock is off while SCOP switches the source below, as
     * msdc_set_mclk has it (mtk-mmc.c:1291-1305). */
    WriteRegister(Slot, MSDC_INTEN, 0);
    WriteRegister(Slot, MSDC_CFG, Config & ~MSDC_CARD_CLOCK);
    Fence(Slot);
    if (Slot->CrashdumpMode) {
        /* The source the live driver selected keeps running (DumpSourceClock);
         * its rate is unknown here, so dividers assume the fastest parent. */
        Slot->SourceClockHz = MTK_SD_MAX_SOURCE_HZ;
    } else {
        Result = ClockOperation(Slot, 1);
        if (Result != 1) {
            SdNote(Slot, 0x14, Result);
            return false;
        }
        Result = ClockOperation(Slot, 2);
        if (Result != 1) {
            SdNote(Slot, 0x15, Result);
            return false;
        }
        ULONGLONG Rate = 0;
        if (AcpiInteger(Slot, "SCFR", false, 0, &Rate) &&
            Rate >= 10000000ULL && Rate <= MTK_SD_MAX_SOURCE_HZ) {
            Slot->SourceClockHz = (uint32_t)Rate;
        } else {
            Slot->SourceClockHz = MTK_SD_SOURCE_HZ;
        }
        SdNoteSetup(Slot, true, 0x1b, Slot->SourceClockHz / 1000U);
    }
    if (!MtkSdResetHostStep(&Slot->Host, &Step)) {
        SdNote(Slot, 0x18, Step);
        SdNote(Slot, 0x16, ReadRegister(Slot, MSDC_CFG));
        SdNote(Slot, 0x17, ReadRegister(Slot, MSDC_PS));
        return false;
    }
    Slot->Command = (MTK_SD_COMMAND){0};
    Slot->CardClockHz = 0;
    Slot->BusWidth = 1;
    Slot->HostReady = TRUE;
    return true;
}

static void MaskWake(MTK_SD_SLOT *Slot);
static void Schedule(MTK_SD_SLOT *Slot, ULONG Sources);

/* Under Lock. A pending reset masks all MSDC1 sources and advances through
 * the existing timer DPC. SdPortWait stalls the caller, so the live slot
 * must not poll reset bits with it while holding a spin lock. */
static MTK_SD_RESET_RESULT
AdvanceHostReset(MTK_SD_SLOT *Slot)
{
    uint32_t FailedStep;
    MTK_SD_RESET_RESULT Result = MtkSdAdvanceReset(&Slot->Host, &Slot->Reset, SlotTime() / 10,
                                                 &FailedStep);

    if (Result == MtkSdResetPending && !Slot->Busy) {
        Schedule(Slot, 0);
    } else if (Result == MtkSdResetFailed) {
        Slot->HostReady = FALSE;
        PassNote(Slot, STATUS_IO_DEVICE_ERROR, FailedStep);
    }
    return Result;
}

static MTK_SD_RESET_RESULT
ResetHw(MTK_SD_SLOT *Slot)
{
    Slot->Command = (MTK_SD_COMMAND){0};
    if (!Slot->HostClockOpen) {
        Slot->HostReady = FALSE;
        return MtkSdResetFailed;
    }
    if (Slot->CrashdumpMode) {
        if (MtkSdResetHw(&Slot->Host)) {
            return MtkSdResetComplete;
        }
        Slot->HostReady = FALSE;
        return MtkSdResetFailed;
    }
    MaskWake(Slot);
    return AdvanceHostReset(Slot);
}

/* msdc_cmd_done, msdc_data_xfer_done and msdc_request_done reset MSDC1
 * after transport errors. New commands wait for reset completion. */
static void
ResetAfterError(MTK_SD_SLOT *Slot)
{
    (void)ResetHw(Slot);
}

static NTSTATUS
AllocateDma(MTK_SD_SLOT *Slot, PDEVICE_OBJECT Fdo)
{
    DEVICE_DESCRIPTION Description = {0};
    ULONG MapRegisters = 0;
    PDEVICE_OBJECT Pdo = IoGetDeviceAttachmentBaseRef(Fdo);

    if (Pdo == NULL) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Description.Version = DEVICE_DESCRIPTION_VERSION;
    Description.Master = TRUE;
    Description.Dma32BitAddresses = TRUE;
    Description.InterfaceType = Internal;
    Description.MaximumLength = SD_COMMON_BYTES;
    Slot->DmaAdapter = IoGetDmaAdapter(Pdo, &Description, &MapRegisters);
    ObDereferenceObject(Pdo);
    /* AllocateCommonBuffer allocates contiguous memory directly and does not
     * consume map registers; ARM64 HAL can cap 32-bit map registers below 1 MiB. */
    if (Slot->DmaAdapter == NULL || MapRegisters == 0) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    Slot->CommonBuffer = Slot->DmaAdapter->DmaOperations->AllocateCommonBuffer(
        Slot->DmaAdapter, SD_COMMON_BYTES, &Slot->LogicalAddress, FALSE);
    if (Slot->CommonBuffer == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    if ((ULONGLONG)Slot->LogicalAddress.QuadPart > MAXULONG - (SD_COMMON_BYTES - 1) ||
        (Slot->LogicalAddress.LowPart & 3U) != 0) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Slot->Bounce = Slot->CommonBuffer + SD_BUFFER_OFFSET;
    return STATUS_SUCCESS;
}

static void
ReleaseDma(MTK_SD_SLOT *Slot)
{
    if (Slot->CommonBuffer != NULL) {
        Slot->DmaAdapter->DmaOperations->FreeCommonBuffer(
            Slot->DmaAdapter, SD_COMMON_BYTES, Slot->LogicalAddress, Slot->CommonBuffer, FALSE);
        Slot->CommonBuffer = NULL;
    }
    if (Slot->DmaAdapter != NULL) {
        Slot->DmaAdapter->DmaOperations->PutDmaAdapter(Slot->DmaAdapter);
        Slot->DmaAdapter = NULL;
    }
}

static UCHAR
FastestMode(const MTK_SD_SLOT *Slot)
{
    const UCHAR Limit = min(Slot->ModeLimit, SdModeSdr104);

    for (UCHAR Mode = Limit; Mode > SdModeNormal; --Mode) {
        if ((Slot->CardModeSupport & (1U << Mode)) != 0) {
            return Mode;
        }
    }
    return SdModeNormal;
}

/* The card clock, no faster than the card's mode allows, with the sampling
 * msdc_set_mclk uses at that rate (mtk-mmc.c:1326-1350). A crash dump of a
 * card in a tuned mode is asked for the live rate, 208000 kHz, in High Speed
 * (dumpsdport SdhostPowerOnSd, 0x3064) and cannot reach EMMC_TOP: 25 MHz
 * leaves room for the delay the live slot tuned. */
static bool
SetCardClock(MTK_SD_SLOT *Slot, uint32_t RequestedHz)
{
    static const uint32_t MaxHz[] = {SD_NORMAL_SPEED_HZ, SD_HIGH_SPEED_HZ, 100000000U, MTK_SD_MAX_HZ};
    const uint32_t SourceHz = Slot->SourceClockHz != 0 ? Slot->SourceClockHz : MTK_SD_SOURCE_HZ;
    const uint32_t LimitHz = Slot->CrashdumpMode && RequestedHz > SD_HIGH_SPEED_HZ ? SD_NORMAL_SPEED_HZ :
                             MaxHz[min(Slot->CardMode, FastestMode(Slot))];

    if (!MtkSdSetCardClockWithSource(&Slot->Host, SourceHz, min(RequestedHz, LimitHz), &Slot->CardClockHz)) {
        return false;
    }
    if (RequestedHz != 0) {
        const bool Tuned = Slot->Tuned && Slot->CardClockHz > MTK_SD_TUNED_HZ;

        MtkSdSetSampling(&Slot->Host, Tuned && Slot->TunedFalling, Tuned ? Slot->TunedDelay : 0);
    }
    return true;
}

static void
ResetDataState(MTK_SD_SLOT *Slot)
{
    // Keep the locked timestamps until RecordTransferLocked consumes them.
    if (ReadNoFence64(&Slot->WriteIrq) != 0) {
        WriteRelease64(&Slot->WriteIrq, 0);
    }
    Slot->DataBytes = 0;
    Slot->DataBlockSize = 0;
    Slot->DataBlocksRemaining = 0;
    Slot->DataStatus = STATUS_PENDING;
    Slot->DataDirection = SdTransferDirectionUndefined;
    Slot->DataTransferMethod = SdTransferMethodUndefined;
    Slot->WaitDat0 = FALSE;
    Slot->DrainDeadline = 0;
    Slot->AutoStop = FALSE;
    Slot->AutoStopDone = FALSE;
    Slot->DmaDone = FALSE;
    Slot->Fifo = FALSE;
    Slot->FifoStarted = FALSE;
    RtlZeroMemory(&Slot->FifoData, sizeof(Slot->FifoData));
    Slot->SgCount = 0;
    RtlZeroMemory(&Slot->BlockCommand, sizeof(Slot->BlockCommand));
    Slot->BlockApp = FALSE;
    Slot->Recovery = SdRecoveryIdle;
    Slot->RecoveryTries = 0;
    Slot->StatusFailures = 0;
    Slot->RecoveryOver = FALSE;
    Slot->ResendInternal = FALSE;
    Slot->BlindStopSent = FALSE;
    Slot->DrainResetStarted = FALSE;
    Slot->DrainTimedOut = FALSE;
    Slot->PayloadReady = FALSE;
}

/* Retire only stale automatic stop status before arming a data transfer.
 * Most commands have no stale bits and need no write to the W1C register. */
static BOOLEAN
ClearAutoStop(MTK_SD_SLOT *Slot)
{
    const ULONG Events = ReadRegister(Slot, MSDC_INT);
    if (Events == MAXULONG) {
        return FALSE;
    }
    if (Events & MSDC_AUTO_STOP_MASK) {
        WriteRegister(Slot, MSDC_INT, Events & MSDC_AUTO_STOP_MASK);
    }
    return TRUE;
}

/* The descriptor chain lives in the slot's common buffer, or in dump mode in
 * the descriptor buffer dumpsdport passes with the command. */
static MTK_SD_DMA_RESULT
ArmDataSg(MTK_SD_SLOT *Slot, const SDPORT_COMMAND *Input, ULONG Length, BOOLEAN AutoStop)
{
    PSCATTER_GATHER_LIST Sg = Input->ScatterGatherList;
    PUCHAR Table = Slot->CommonBuffer;
    ULONGLONG TableAddress = (ULONGLONG)Slot->LogicalAddress.QuadPart;
    size_t TableBytes = SD_BUFFER_OFFSET;
    ULONG Count;

    if (Slot->CrashdumpMode) {
        Table = Input->DmaVirtualAddress;
        TableAddress = (ULONGLONG)Input->DmaPhysicalAddress.QuadPart;
        TableBytes = MTK_SD_DUMP_TABLE_BYTES;
    }
    if (Table == NULL || Sg == NULL || Sg->NumberOfElements == 0 ||
        Sg->NumberOfElements > MTK_SD_DMA_MAX_DESCRIPTORS) {
        return MtkSdDmaInvalid;
    }
    if (!ClearAutoStop(Slot)) {
        return MtkSdDmaUnavailable;
    }
    Count = Sg->NumberOfElements;
    for (ULONG Index = 0; Index < Count; ++Index) {
        Slot->SgSegments[Index].Address = (uint64_t)Sg->Elements[Index].Address.QuadPart;
        Slot->SgSegments[Index].Length = Sg->Elements[Index].Length;
    }
    MTK_SD_DMA_RESULT Result = MtkSdArmDma(
        &Slot->Dma, &Slot->Io, Table, TableBytes, TableAddress, Slot->SgSegments, Count, Length);
    if (Result == MtkSdDmaReady) {
        ResetDataState(Slot);
        Slot->AutoStop = AutoStop;
        Slot->DataBytes = Length;
        Slot->SgCount = Count;
    }
    return Result;
}

/* Dump mode: a PIO data phase goes through the MSDC1 FIFO in PIO mode
 * (MSDC_CFG bit 3), staged in DumpPio. ServiceFifo moves it. */
static MTK_SD_DMA_RESULT
ArmFifo(MTK_SD_SLOT *Slot, ULONG Length, BOOLEAN Write)
{
    ULONG Config;
    ULONG Waited;

    if (Length == 0 || Length > SD_DUMP_PIO_BYTES) {
        return MtkSdDmaInvalid;
    }
    Config = ReadRegister(Slot, MSDC_CFG);
    if (Config == MAXULONG || (ReadRegister(Slot, MSDC_DMA_CFG) & 1U) != 0) {
        return MtkSdDmaUnavailable;
    }
    WriteRegister(Slot, MSDC_INT, MTK_SD_DMA_IRQ_MASK | MSDC_AUTO_STOP_MASK);
    WriteRegister(Slot, MSDC_CFG, Config | MSDC_CFG_PIO);
    WriteRegister(Slot, MTK_SD_FIFO_STATUS, MTK_SD_FIFO_CLEAR);
    for (Waited = 0; (ReadRegister(Slot, MTK_SD_FIFO_STATUS) & MTK_SD_FIFO_CLEAR) != 0; ++Waited) {
        if (Waited >= SD_FIFO_CLEAR_US) {
            return MtkSdDmaUnavailable;
        }
        SdPortWait(1);
    }
    ResetDataState(Slot);
    Slot->Fifo = TRUE;
    Slot->FifoData.Buffer = Slot->Bounce;
    Slot->FifoData.Bytes = Length;
    Slot->FifoData.Write = Write != FALSE;
    Slot->DataBytes = Length;
    return MtkSdDmaReady;
}

static MTK_SD_DMA_RESULT
ArmData(MTK_SD_SLOT *Slot, ULONG Length, BOOLEAN AutoStop)
{
    if (!ClearAutoStop(Slot)) {
        return MtkSdDmaUnavailable;
    }
    Slot->SgSegments[0] = (MTK_SD_DMA_SEGMENT){(ULONGLONG)Slot->LogicalAddress.QuadPart + SD_BUFFER_OFFSET, Length};
    MTK_SD_DMA_RESULT Result = MtkSdArmDma(
        &Slot->Dma, &Slot->Io, Slot->CommonBuffer, SD_BUFFER_OFFSET,
        (ULONGLONG)Slot->LogicalAddress.QuadPart, Slot->SgSegments, 1, Length);
    if (Result == MtkSdDmaReady) {
        ResetDataState(Slot);
        Slot->AutoStop = AutoStop;
        Slot->DataBytes = Length;
        Slot->SgCount = 1;
    }
    return Result;
}

/* Recovery: arm the same transfer again (live slot, common buffer chain).
 * The segments still name the bounce buffer or the caller's mapped pages,
 * and a write's payload is still there; only the outcome is cleared. */
static MTK_SD_DMA_RESULT
RearmData(MTK_SD_SLOT *Slot)
{
    MTK_SD_DMA_RESULT Result;
    if (!ClearAutoStop(Slot)) {
        return MtkSdDmaUnavailable;
    }
    Result = MtkSdArmDma(&Slot->Dma, &Slot->Io, Slot->CommonBuffer, SD_BUFFER_OFFSET,
                         (ULONGLONG)Slot->LogicalAddress.QuadPart, Slot->SgSegments,
                         Slot->SgCount, Slot->DataBytes);
    if (Result == MtkSdDmaReady) {
        Slot->DataStatus = STATUS_PENDING;
        Slot->DrainDeadline = 0;
        Slot->DrainResetStarted = FALSE;
        Slot->AutoStopDone = FALSE;
        Slot->DmaDone = FALSE;
    }
    return Result;
}

static NTSTATUS
CommandStatus(MTK_SD_COMMAND_RESULT Result)
{
    switch (Result) {
    case MtkSdCommandComplete: return STATUS_SUCCESS;
    case MtkSdCommandTimeout: return STATUS_IO_TIMEOUT;
    case MtkSdCommandCrcError: return STATUS_CRC_ERROR;
    case MtkSdCommandCanceled: return STATUS_CANCELLED;
    default: return STATUS_IO_DEVICE_ERROR;
    }
}

static NTSTATUS
DataStatus(MTK_SD_DMA_RESULT Result)
{
    switch (Result) {
    case MtkSdDmaComplete: return STATUS_SUCCESS;
    case MtkSdDmaTimeout: return STATUS_IO_TIMEOUT;
    case MtkSdDmaCrcError: return STATUS_CRC_ERROR;
    case MtkSdDmaCanceled: return STATUS_CANCELLED;
    default: return STATUS_IO_DEVICE_ERROR;
    }
}

/* A FIFO data phase (dump mode). Sets DmaDone when it has ended. */
static void
ServiceFifo(MTK_SD_SLOT *Slot, MTK_SD_DMA_STOP Stop)
{
    MTK_SD_DMA_RESULT Result;

    if (Stop == MtkSdDmaKeepRunning && Slot->DataStatus == STATUS_PENDING) {
        if (Slot->FifoData.Write && !Slot->FifoStarted) {
            return;
        }
        Result = MtkSdServiceFifo(&Slot->FifoData, &Slot->Io);
        if (Result == MtkSdDmaPending) {
            return;
        }
        if (Result != MtkSdDmaComplete) {
            Slot->DataStatus = DataStatus(Result);
        }
    }
    if (Slot->DataStatus != STATUS_PENDING || Stop != MtkSdDmaKeepRunning) {
        WriteRegister(Slot, MTK_SD_FIFO_STATUS, MTK_SD_FIFO_CLEAR);
    }
    Slot->DmaDone = TRUE;
}

/* Under Lock. Both ServiceAutoStop and the DMA engine can be first to
 * read XFER_COMPL. Timestamp that existing read, before W1C or STOP. Do
 * not infer its source from which callback happened to queue the DPC. */
static uint32_t
ReadForWriteTiming(void *Context, uint32_t Offset)
{
    MTK_SD_SLOT *Slot = Context;
    const ULONG Events = ReadRegister(Context, Offset);

    if (Offset == MSDC_INT && (Events & MTK_SD_DMA_IRQ_MASK) == MTK_SD_DMA_IRQ_COMPLETE &&
        Slot->Dma.Phase == MtkSdDmaRunning && ReadNoFence64(&Slot->WriteIrq) != 0) {
        const ULONGLONG Service = SlotTime();
        const LONG64 Irq = InterlockedExchange64(&Slot->WriteIrq, 0);
        Slot->WriteService = Service;
        Slot->WriteByIrq = Irq > 0 && (ULONGLONG)Irq <= Service;
        Slot->WriteObserved = Slot->WriteByIrq ? (ULONGLONG)Irq : Service;
    }
    return Events;
}

/* CMD12 completes independently of the data DMA. Leave the other W1C
 * bits for the DMA and command engines. */
static void
ServiceAutoStop(MTK_SD_SLOT *Slot)
{
    ULONG Events = ReadForWriteTiming(Slot, MSDC_INT);
    if (Events == MAXULONG) {
        Slot->DataStatus = STATUS_IO_DEVICE_ERROR;
        return;
    }
    Events &= MSDC_AUTO_STOP_MASK;
    if (!Events) {
        return;
    }
    WriteRegister(Slot, MSDC_INT, Events);
    if (Events & MSDC_AUTO_STOP_TIMEOUT) {
        Slot->DataStatus = STATUS_IO_TIMEOUT;
    } else if (Events & MSDC_AUTO_STOP_CRC) {
        Slot->DataStatus = STATUS_CRC_ERROR;
    } else if (ReadRegister(Slot, SDC_ACMD_RESP) & SD_R1_CMD_ERRORS_EXCL_OOR) {
        Slot->DataStatus = STATUS_DEVICE_DATA_ERROR;
    } else {
        Slot->AutoStopDone = TRUE;
    }
}

static void
ServiceData(MTK_SD_SLOT *Slot, MTK_SD_DMA_STOP Stop)
{
    MTK_SD_DMA_RESULT Result;

    if (Slot->DataBytes == 0) {
        return;
    }
    if (Stop == MtkSdDmaKeepRunning && Slot->DataStatus == STATUS_PENDING &&
        Slot->AutoStop && !Slot->AutoStopDone) {
        ServiceAutoStop(Slot);
    }
    if (!Slot->DmaDone && Slot->Fifo) {
        ServiceFifo(Slot, Stop);
    } else if (!Slot->DmaDone) {
        Result = MtkSdUpdateDma(&Slot->Dma, 0, Slot->DataStatus == STATUS_PENDING ? Stop : MtkSdDmaCancel);
        if (Result != MtkSdDmaPending && Result != MtkSdDmaReady) {
            Slot->DmaDone = TRUE;
            if (Result != MtkSdDmaComplete && Slot->DataStatus == STATUS_PENDING) {
                Slot->DataStatus = DataStatus(Result);
            } else if (Stop == MtkSdDmaKeepRunning && Slot->DataStatus == STATUS_PENDING) {
                if (Slot->IoActive && Slot->IoWrite && !Slot->CrashdumpMode) {
                    Slot->WriteDmaEnd = SlotTime();
                }
                if (Slot->AutoStop && !Slot->AutoStopDone) {
                    // The response can arrive during the DMA STOP handshake.
                    // Check once, then let the interrupt signal its arrival.
                    ServiceAutoStop(Slot);
                    if (!Slot->AutoStopDone && Slot->DataStatus == STATUS_PENDING &&
                        Slot->IoActive && !Slot->CrashdumpMode) {
                        Slot->WaitedForAutoStop = TRUE;
                        Slot->IoRecord.SplitStops++;
                    }
                }
            }
        }
    }
    if (Stop != MtkSdDmaKeepRunning && Slot->DataStatus == STATUS_PENDING) {
        Slot->DataStatus = Stop == MtkSdDmaDeadline ? STATUS_IO_TIMEOUT : STATUS_CANCELLED;
    }
    if (Slot->DataStatus == STATUS_PENDING && Slot->DmaDone &&
        (!Slot->AutoStop || Slot->AutoStopDone)) {
        if (!Slot->WaitDat0) {
            Slot->DataStatus = STATUS_SUCCESS;
        } else {
            ULONG Pins = ReadRegister(Slot, MSDC_PS);
            if (Pins == MAXULONG) {
                Slot->DataStatus = STATUS_IO_DEVICE_ERROR;
            } else if ((Pins & MSDC_DAT0) != 0) {
                if (Slot->DataDirection == SdTransferDirectionWrite) {
                    Slot->ProgramPending = FALSE;
                }
                Slot->DataStatus = STATUS_SUCCESS;
            } else {
                if (Slot->IoActive && Slot->IoWrite && !Slot->WriteBusyStart && !Slot->CrashdumpMode) {
                    Slot->WriteBusyStart = SlotTime();
                }
                Slot->Deadline = Slot->RequestEnd; // only programming is left
            }
        }
    }
}

/* Slot->CommonBuffer is an uncached DMA common buffer (Device memory on
 * Windows ARM64). Ordinary RtlCopyMemory/memcpy can issue unaligned or SIMD
 * accesses against it and fault with STATUS_DATATYPE_MISALIGNMENT (0x1E).
 * Access the device side only through naturally aligned volatile transfers. */
static void
CopyToDeviceBuffer(volatile UCHAR *Destination, const UCHAR *Source, ULONG Bytes)
{
    while (Bytes != 0 && (((ULONG_PTR)Destination & 7U) != 0)) {
        *Destination++ = *Source++;
        Bytes--;
    }
    while (Bytes >= 8U) {
        ULONGLONG Word = 0;
        ULONG Byte;
        for (Byte = 0; Byte < 8U; Byte++) {
            Word |= (ULONGLONG)Source[Byte] << (8U * Byte);
        }
        *(volatile ULONGLONG *)Destination = Word;
        Destination += 8;
        Source += 8;
        Bytes -= 8U;
    }
    while (Bytes != 0) {
        *Destination++ = *Source++;
        Bytes--;
    }
}

static void
CopyFromDeviceBuffer(PVOID Destination, const volatile UCHAR *Source, ULONG Bytes)
{
    PUCHAR Out = Destination;

    while (Bytes != 0 && (((ULONG_PTR)Source & 7U) != 0)) {
        *Out++ = *Source++;
        Bytes--;
    }
    while (Bytes >= 8U) {
        ULONGLONG Word = *(const volatile ULONGLONG *)Source;
        ULONG Byte;
        for (Byte = 0; Byte < 8U; Byte++) {
            Out[Byte] = (UCHAR)(Word >> (8U * Byte));
        }
        Out += 8;
        Source += 8;
        Bytes -= 8U;
    }
    while (Bytes != 0) {
        *Out++ = *Source++;
        Bytes--;
    }
}

static void
StartWrite(MTK_SD_SLOT *Slot, const SDPORT_COMMAND *Command)
{
    const MTK_SD_DMA_STOP Stop = SlotTime() >= Slot->Deadline ?
                                 MtkSdDmaDeadline : MtkSdDmaKeepRunning;

    // Retire a timeout or card error before giving the controller the payload.
    ServiceData(Slot, Stop);
    if (Slot->DataStatus != STATUS_PENDING) {
        return;
    }
    if (Slot->DataTransferMethod == SdTransferMethodPio) {
        CopyToDeviceBuffer(Slot->Bounce, Command->DataBuffer, Slot->DataBytes);
    }
    Slot->PayloadReady = TRUE;
    Slot->ProgramPending = TRUE;
    Slot->WriteStarted = SlotTime();
    Slot->Deadline = Until(Slot, Slot->WriteStarted, SD_REQUEST_TIMEOUT_100NS); // msdc_start_data
    if (Slot->Fifo) {
        Slot->FifoStarted = TRUE; // ServiceFifo feeds TXDATA from Bounce.
        return;
    }
    // For SdTransferMethodSgDma, sdport BuildScatterGatherList already flushed
    // caller RAM; the DMA START barrier publishes the descriptors.
    if (MtkSdStartDma(&Slot->Dma) != MtkSdDmaPending) {
        Slot->DataStatus = STATUS_IO_DEVICE_ERROR;
        ServiceData(Slot, MtkSdDmaCancel);
    } else if (!Slot->CrashdumpMode && Slot->IoActive && Slot->IoWrite && !Slot->IoRecovered &&
               Slot->RecordWork) {
        // Arm before ArmWake unmasks the line. MtkSdArmDma installs the
        // ordinary register reader again on every new transfer.
        Slot->Dma.Io.Read32 = ReadForWriteTiming;
        WriteRelease64(&Slot->WriteIrq, -1LL - Slot->WriteSequence++);
    }
}

/* The MSDC1 status bits that end the current phase, under Slot->Lock. The
 * command engine clears CMD bits before it issues and consumes them in the
 * response phase; the DMA engine clears its bits when armed and consumes them
 * while running; ArmData clears the auto-stop bits, which ServiceData
 * consumes. A source is armed only in the phase that consumes it, so an
 * armed level interrupt always ends in a status write. */
static ULONG
WakeSources(const MTK_SD_SLOT *Slot)
{
    ULONG Sources = 0;

    if (Slot->CrashdumpMode || Slot->Busy || Slot->Removing || Slot->Suspended ||
        !Slot->HostClockOpen || !Slot->HostReady || Slot->Reset.Step != 0) {
        return 0;
    }
    if (Slot->Command.Phase == MtkSdCommandResponse) {
        Sources |= MTK_SD_COMMAND_IRQ_MASK;
    }
    if (Slot->Command.Phase == MtkSdCommandIdle && Slot->Recovery == SdRecoveryTune &&
        Slot->BlockDeadline != 0 && Slot->BlockIssued) {
        Sources |= MTK_SD_DMA_IRQ_MASK;
    }
    if (Slot->Command.Phase == MtkSdCommandIdle && Slot->DataBytes != 0 &&
        Slot->DataStatus == STATUS_PENDING) {
        const BOOLEAN Running = Slot->Dma.Phase == MtkSdDmaRunning;
        if (Running) {
            Sources |= MTK_SD_DMA_IRQ_MASK;
        }
        // The DMA engine can already be idle when the card sends its
        // automatic stop response. Keep its success and error IRQs live.
        if ((Running || Slot->DmaDone) && Slot->AutoStop && !Slot->AutoStopDone) {
            Sources |= MSDC_AUTO_STOP_MASK;
        }
    }
    return Sources;
}

/* Under Slot->Lock: unmask what the phase waits for. A bit already set
 * asserts the level line at once, so nothing that happened before is lost. */
static ULONG
ArmWake(MTK_SD_SLOT *Slot)
{
    const ULONG Sources = WakeSources(Slot);

    if (!Slot->CrashdumpMode && Slot->HostClockOpen && !Slot->Busy && !Slot->Removing) {
        WriteRegister(Slot, MSDC_INTEN, Sources);
    }
    return Sources;
}

/* Under Slot->Lock with the bus clock open. */
static void
MaskWake(MTK_SD_SLOT *Slot)
{
    if (Slot->HostClockOpen) {
        WriteRegister(Slot, MSDC_INTEN, 0);
    }
}

static void
Schedule(MTK_SD_SLOT *Slot, ULONG Sources)
{
    // Keep the previous 1 ms safety bound if the only remaining event
    // is automatic CMD12. A missed IRQ must not turn into a 10 ms wait.
    const LONGLONG Due = (Sources & ~MSDC_AUTO_STOP_MASK) ? SD_FALLBACK_100NS : SD_POLL_100NS;
    LARGE_INTEGER Relative;

    if (Slot->CrashdumpMode) {
        return; // dumpsdport polls Interrupt instead.
    }
    if (Slot->PollTimer != NULL) {
        (void)ExSetTimer(Slot->PollTimer, -Due, 0, NULL);
        return;
    }
    Relative.QuadPart = -Due;
    KeSetTimer(&Slot->Timer, Relative, &Slot->Dpc);
}

static void
CancelPoll(MTK_SD_SLOT *Slot)
{
    if (Slot->CrashdumpMode) {
        return;
    }
    if (Slot->PollTimer != NULL) {
        (void)ExCancelTimer(Slot->PollTimer, NULL);
    } else {
        KeCancelTimer(&Slot->Timer);
    }
}

static VOID
PollExpired(PEX_TIMER Timer, PVOID Context)
{
    MTK_SD_SLOT *Slot = Context;

    UNREFERENCED_PARAMETER(Timer);
    InterlockedIncrement(&Slot->PollWakes);
    KeInsertQueueDpc(&Slot->Dpc, NULL, NULL);
}

static void
CompleteRequest(PSDPORT_REQUEST Request, NTSTATUS Status)
{
    Request->RequiredEvents = 0;
    Request->Status = Status;
    SdPortCompleteRequest(Request, Status);
}

static NTSTATUS
CopyReadBlock(MTK_SD_SLOT *Slot, SDPORT_COMMAND *Command)
{
    ULONG Offset = Slot->DataBytes - (ULONG)Slot->DataBlocksRemaining * Slot->DataBlockSize;

    Fence(Slot);
    CopyFromDeviceBuffer(Command->DataBuffer, Slot->Bounce + Offset, Slot->DataBlockSize);
    Slot->DataBlocksRemaining--;
    Command->BlockCount--;
    if (Slot->DataBlocksRemaining != 0) {
        Command->DataBuffer += Slot->DataBlockSize;
        return STATUS_MORE_PROCESSING_REQUIRED;
    }
    return STATUS_SUCCESS;
}

/*
 * The only standard commands the slot refuses. Each one changes the card for
 * good: PROGRAM_CID and PROGRAM_CSD rewrite its identity and registers (a CSD
 * write can set PERM_WRITE_PROTECT, which never clears), SET_WRITE_PROT and
 * CLR_WRITE_PROT change write protection that survives power loss. No
 * Windows component sends them: sdstor.sys has no descriptor for them and
 * its SFFDISK pass-through table (sdstor.inf SdCmdFlags) does not list 1A to
 * 1D, so SdStorSffdiskDeviceCommand refuses them before sdport. Everything
 * else, erase included, goes to the card, which reports its own write
 * protection.
 */
static bool
IsRestrictedCommand(const SDPORT_COMMAND *Command)
{
    if (Command->Class == SdCommandClassApp) {
        return false;
    }
    switch (Command->Index) {
    case 26: /* PROGRAM_CID */
    case 27: /* PROGRAM_CSD */
    case 28: /* SET_WRITE_PROT */
    case 29: /* CLR_WRITE_PROT */
        return true;
    default:
        return false;
    }
}

static bool
IsEraseCommand(const SDPORT_COMMAND *Command)
{
    return Command->Class != SdCommandClassApp &&
           (Command->Index == SD_ERASE_WR_BLK_START || Command->Index == SD_ERASE_WR_BLK_END ||
            Command->Index == SD_ERASE);
}

/* The card reports write protection in R1 (WP_VIOLATION, WP_ERASE_SKIP) and
 * an out of range or out of sequence erase in the other error bits. */
static NTSTATUS
EraseStatus(const MTK_SD_SLOT *Slot, NTSTATUS Status)
{
    const ULONG Response = Slot->Response[0];

    if (Status != STATUS_SUCCESS || (Response & SD_R1_ERRORS) == 0) {
        return Status;
    }
    return (Response & (SD_R1_WP_VIOLATION | SD_R1_WP_ERASE_SKIP)) != 0 ?
           STATUS_MEDIA_WRITE_PROTECTED : STATUS_DEVICE_DATA_ERROR;
}

/* The slot lock covers both the counters and the decision to publish.
 * Queue the passive worker only after dropping that lock. */
static BOOLEAN
MarkIoSnapshotLocked(MTK_SD_SLOT *Slot, SD_IO_EVENT Event)
{
    if (Slot->CrashdumpMode) {
        return FALSE;
    }
    if (Event == SdIoAlert) {
        const ULONGLONG Now = SlotTime();
        if (Slot->IoAlert && Now >= Slot->IoAlert && Now - Slot->IoAlert < SD_IO_ALERT_MS * 10000ULL) {
            return FALSE;
        }
        Slot->IoAlert = Now;
    } else if (Event == SdIoNegotiated) {
        const SD_IO_RECORD *R = &Slot->IoRecord;
        const ULONG Mode = Slot->CardMode | ((ULONG)Slot->ModeLimit << 8);
        const ULONG Sampling = Slot->TunedDelay | (Slot->TunedFalling ? 0x100U : 0U) |
                               (Slot->Tuned ? 0x200U : 0U);
        if (!Slot->CardClockHz || (Slot->BusWidth != 1U && Slot->BusWidth != 4U)) {
            return FALSE;
        }
        if (R->ClockKhz == Slot->CardClockHz / 1000U && R->BusWidth == Slot->BusWidth &&
            R->Mode == Mode && R->Sampling == Sampling && R->TunePass[0] == Slot->TunePass[0] &&
            R->TunePass[1] == Slot->TunePass[1]) {
            return FALSE;
        }
    }
    InterlockedIncrement(&Slot->IoGeneration);
    return TRUE;
}

static void
QueueIoSnapshot(MTK_SD_SLOT *Slot, SD_IO_EVENT Event)
{
    KIRQL Irql = SlotLock(Slot);
    const BOOLEAN Queue = MarkIoSnapshotLocked(Slot, Event);
    SlotUnlock(Slot, Irql);
    if (Queue) {
        QueueRecord(Slot);
    }
}

/* Three intervals in one extra MtkSlot entry, only when the request
 * already gets a slow note. Use whole us below 16 ms and tagged whole
 * ms thereafter. SDPORT's 10 s limit fits without saturation. Bit 31 of
 * Status distinguishes timing from command indices and old status tags. */
static ULONG
WriteInterval(ULONGLONG Ticks)
{
    return Ticks < 160000ULL ? (ULONG)(Ticks / 10ULL) : 0x4000U | (ULONG)(Ticks / 10000ULL);
}

/* Locked, after TakeRequest and before SDPORT can submit another write.
 * Pending DMA STOP may span many passes. Keep the first service time
 * and the actual end of the handshake, not the last poll's timestamp. */
static BOOLEAN
SlowWriteTiming(MTK_SD_SLOT *Slot, ULONG Index, BOOLEAN NewPeak, BOOLEAN *Noted)
{
    if (Slot->Record.Writes >= SD_RECORD_WRITES || !Slot->WriteObserved || Slot->IoRecovered ||
        Slot->WriteStarted < Slot->RequestStart ||
        Slot->WriteObserved < Slot->WriteStarted || Slot->WriteService < Slot->WriteObserved ||
        Slot->WriteDmaEnd < Slot->WriteService || Slot->IdleSince < Slot->WriteDmaEnd ||
        Slot->IdleSince - Slot->RequestStart >= SD_PORT_DATA_100NS) {
        return FALSE;
    }
    // Reserve adjacent entries even if another producer races us. Both
    // dates use the precise clock. Keep the usual slow note last.
    const ULONG First = (ULONG)InterlockedExchangeAdd(&Slot->Record.Count, 2);
    const SD_NOTE End = {
        (USHORT)__LINE__, Slot->CardPresent, NoteFlags(Slot),
        (ULONG)((Slot->IdleSince - Slot->RequestStart) / 10000ULL),
        SD_NOTE_SLOW | Index, (ULONG)(Slot->IdleSince / 10000ULL)
    };
    SD_NOTE Seen = End;
    Seen.Ms = (ULONG)(Slot->WriteObserved / 10000ULL);
    Seen.Status = 0x80000000U | WriteInterval(Slot->WriteObserved - Slot->WriteStarted) |
                  (WriteInterval(Slot->WriteService - Slot->WriteObserved) << 16);
    Seen.Value = (Slot->WriteByIrq ? SD_NOTE_WRITE_IRQ : SD_NOTE_WRITE_POLL) |
                 WriteInterval(Slot->WriteDmaEnd - Slot->WriteService);
    Slot->Record.Notes[First % SD_NOTE_SLOTS] = Seen;
    Slot->Record.Notes[(First + 1U) % SD_NOTE_SLOTS] = End;
    *Noted = TRUE;
    if (Slot->Record.Writes >= SD_RECORD_WRITES / 2U && !NewPeak &&
        ++Slot->BufferedSlowWrites < SD_SLOW_WRITE_BATCH) {
        return FALSE;
    }
    InterlockedExchange(&Slot->RecordDirty, 1);
    return TRUE;
}

/* Pair the completion with the last data pass that still had an
 * incomplete DMA. Its timestamp preceded the status read, so it is a
 * lower bound. FirstSeen is an observation, not a hardware timestamp. */
static void
SaveWriteObservation(const MTK_SD_SLOT *Slot, ULONGLONG Now, ULONG Us, SD_WRITE_OBSERVATION *Record)
{
    const ULONGLONG Pending = Slot->WritePendingChecks ? Slot->WriteLastPending : Slot->WriteStarted;

    if (!Slot->WriteObserved || Slot->WriteStarted < Slot->IoStart ||
        Pending < Slot->WriteStarted || Slot->WriteObserved < Pending ||
        Slot->WriteService < Slot->WriteObserved || Slot->WriteDmaEnd < Slot->WriteService ||
        Now < Slot->WriteDmaEnd) {
        return;
    }
    *Record = (SD_WRITE_OBSERVATION){
        .CompletedMs = (ULONG)(Now / 10000ULL),
        .TotalUs = Us,
        .Blocks = Slot->IoBlocks,
        .Command = Slot->IoIndex,
        .FirstSource = Slot->WriteByIrq ? SdWriteFirstIrq : SdWriteFirstPoll,
        .FirstSeenUs = (ULONG)((Slot->WriteObserved - Slot->WriteStarted) / 10ULL),
        .PendingChecks = Slot->WritePendingChecks,
        .LastPendingUs = (ULONG)((Pending - Slot->WriteStarted) / 10ULL),
        .MaxCheckGapUs = (ULONG)(max(Slot->WriteMaxCheckGap, Slot->WriteObserved - Pending) / 10ULL),
        .FirstToServiceUs = (ULONG)((Slot->WriteService - Slot->WriteObserved) / 10ULL),
        .ServiceToStopUs = (ULONG)((Slot->WriteDmaEnd - Slot->WriteService) / 10ULL)
    };
}

/* Reuse ServiceRequest's lock. A successful command starts the data
 * phase. Count the transfer once, at its last block or first failure. */
static BOOLEAN
RecordTransferLocked(MTK_SD_SLOT *Slot, const SDPORT_REQUEST *Request, NTSTATUS Status,
                     BOOLEAN *SlowNoted)
{
    SD_IO_RECORD *R = &Slot->IoRecord;
    ULONGLONG Now, Us;
    BOOLEAN SaveSlot = FALSE;

    if (!Slot->IoActive || Request->Type == SdRequestTypeCommandNoTransfer) {
        return FALSE;
    }
    if (Request->Type == SdRequestTypeStartTransfer) {
        R->Rounds++;
        if (Status == STATUS_MORE_PROCESSING_REQUIRED) {
            return FALSE;
        }
    } else if (Status == STATUS_SUCCESS) {
        return FALSE;
    }
    Now = SlotTime();
    Us = Now >= Slot->IoStart ? (Now - Slot->IoStart) / 10ULL : 0;
    if (Slot->IoWrite) {
        R->WriteCommands++; R->WriteBlocks += Slot->IoBlocks; R->WriteUs += Us;
        const BOOLEAN Slow = Us >= SD_SLOW_REQUEST_MS * 1000ULL;
        if (Slow) {
            R->SlowWrites++;
            if (Status == STATUS_SUCCESS && Slot->IdleSince >= Slot->RequestStart + SD_SLOW_REQUEST_MS * 10000ULL) {
                SaveSlot = SlowWriteTiming(Slot, Request->Command.Index, Us > R->MaxWriteUs, SlowNoted);
            }
        }
        if (Status == STATUS_SUCCESS && !Slot->IoRecovered && Us <= MAXULONG &&
            Slot->WriteStarted >= Slot->IoStart && Slot->WriteDmaEnd >= Slot->WriteStarted &&
            Now >= Slot->WriteDmaEnd && (Slow || Us > R->MaxWriteUs)) {
            SD_WRITE_OBSERVATION Observation = {0};
            SaveWriteObservation(Slot, Now, (ULONG)Us, &Observation);
            if (Slow && Observation.FirstSource) {
                R->LastSlowWrite = Observation;
            }
            if (Us > R->MaxWriteUs) {
                const ULONGLONG Busy = Slot->WriteBusyStart ? Slot->WriteBusyStart : Now;
                R->MaxWriteUs = (ULONG)Us;
                R->MaxWriteBlocks = Slot->IoBlocks;
                R->MaxWriteSetupUs = (ULONG)((Slot->WriteStarted - Slot->IoStart) / 10ULL);
                R->MaxWriteDmaUs = (ULONG)((Slot->WriteDmaEnd - Slot->WriteStarted) / 10ULL);
                R->MaxWriteStopUs = Slot->WaitedForAutoStop && Busy >= Slot->WriteDmaEnd ?
                                    (ULONG)((Busy - Slot->WriteDmaEnd) / 10ULL) : 0;
                R->MaxWriteBusyUs = Now >= Busy ? (ULONG)((Now - Busy) / 10ULL) : 0;
                R->PeakWrite = Observation;
            }
        }
    } else {
        R->ReadCommands++; R->ReadBlocks += Slot->IoBlocks; R->ReadUs += Us;
    }
    if (Status != STATUS_SUCCESS) {
        R->Errors++;
    }
    if (Us > R->MaxUs) {
        R->MaxUs = Us > MAXULONG ? MAXULONG : (ULONG)Us;
        R->MaxIndex = Slot->IoIndex;
    }
    Slot->IoActive = FALSE;
    // Evaluate the I/O alert independently of the capped event ring.
    const BOOLEAN SaveIo = (Status != STATUS_SUCCESS || Us >= SD_SLOW_REQUEST_MS * 1000ULL) &&
                           MarkIoSnapshotLocked(Slot, SdIoAlert);
    return SaveIo || SaveSlot;
}

/* DISPATCH_LEVEL or lower, outside Slot->Lock, before the request completes. */
static void
RecordCompletion(MTK_SD_SLOT *Slot, const SDPORT_REQUEST *Request, NTSTATUS Status, BOOLEAN SlowNoted)
{
    const ULONG Index = Request->Command.Index;
    const ULONG Response = Slot->Response[0];
    const ULONG Ms = (ULONG)((Slot->IdleSince - Slot->RequestStart) / 10000ULL);

    if (!SlowNoted && Ms >= SD_SLOW_REQUEST_MS) {
        SdNote(Slot, Ms, SD_NOTE_SLOW | Index);
    }

    /* A valid transport response can still report a card-side failure.
     * Do not change SDPORT's status/response contract for CMD12 or CMD13,
     * but don't discard their full R1/R1b as routine traffic either. */
    if (Status == STATUS_SUCCESS && Request->Type == SdRequestTypeCommandNoTransfer &&
        (Index == 12 || Index == 13) &&
        (Request->Command.ResponseType == SdResponseTypeR1 ||
         Request->Command.ResponseType == SdResponseTypeR1B) &&
        (Response & SD_R1_ERRORS) != 0) {
        SdNote(Slot, Index, Response);
        return;
    }

    if (Status == STATUS_MORE_PROCESSING_REQUIRED ||
        (Status == STATUS_SUCCESS && (Request->Type == SdRequestTypeStartTransfer ||
         Index == 12 || Index == 13 || Index == 17 || Index == 18 || Index == 24 || Index == 25))) {
        InterlockedIncrement(&Slot->Record.Routine);
    } else if (Status == STATUS_SUCCESS) {
        // R1 error and lock bits, R3 busy and CCS, R6 RCA: nothing cut.
        SdNoteSetup(Slot, true, Index, Response); // success: status = CMD index, value = full response
    } else {
        SdNote(Slot, Status, (Index << 24) | (Response & 0xffffffU));
    }
}

/* STATUS_RETRY is internal: the MSDC bus was busy before issuing the command. */
static NTSTATUS IssueCommand(MTK_SD_SLOT *Slot, PSDPORT_REQUEST Request);

/* CMD0 puts the card in idle state, one bit wide and out of its bus speed
 * mode, whatever the slot knew of it: SDPORT also identifies a card again that
 * firmware ran in between (hibernation, without any call on the way down) or
 * that D2 had kept. */
static bool
IsGoIdle(const SDPORT_COMMAND *Command)
{
    return Command->Class != SdCommandClassApp && Command->Index == 0;
}

static void
ForgetCard(MTK_SD_SLOT *Slot)
{
    Slot->Suspended = FALSE;
    Slot->RcaValid = FALSE;
    Slot->CardDoubt = FALSE;
    Slot->ProgramPending = FALSE;
    Slot->ProgramReported = FALSE;
    Slot->CardMode = SdModeNormal;
    Slot->CardModeSupport = 0;
    Slot->Tuned = FALSE;
    Slot->StepDown = FALSE;
    (void)MtkSdSetBusWidth(&Slot->Host, 1);
    Slot->BusWidth = 1;
}

/* Function: byte 16 of a CMD6 answer; 0xf: the card changed nothing. */
static void
NoteCardMode(MTK_SD_SLOT *Slot, UCHAR Function)
{
    Function &= 0xf;
    if (Function <= SdModeSdr104) {
        Slot->CardMode = Function;
    }
}

/* CMD6 status: group 1 support in byte 13, selected function in byte 16.
 * Like Linux mmc_sd_card_using_v18(), the support bits describe the modes the
 * card exposes at its current signaling voltage. S18A only answers an S18R
 * request and does not report the voltage currently on the bus. */
static void
NoteCardStatus(MTK_SD_SLOT *Slot, const UCHAR *Status, BOOLEAN Switched)
{
    Slot->CardModeSupport = Status[13] & 0x0fU;
    if (Switched) {
        NoteCardMode(Slot, Status[16]);
    }
}

/* Under Lock, when a command a request waited for has finished: keep its
 * response for GetResponse, and what ReviveCard needs to know of the card.
 * CMD3 (R6) gives the card a new RCA, CMD7 with an RCA selects it, and
 * CMD7 0 and CMD15 leave no card selected. */
static void
FinishRequestCommand(MTK_SD_SLOT *Slot, const SDPORT_COMMAND *Command, NTSTATUS Status)
{
    const USHORT Rca = (USHORT)(Command->Argument >> 16);

    RtlCopyMemory(Slot->Response, Slot->Command.ResponseWords, sizeof(Slot->Response));
    if (Command->Class == SdCommandClassApp) {
        if (Command->Index == 41 && (Slot->Response[0] & SD_OCR_READY) != 0) {
            Slot->OcrArgument = Command->Argument;
        }
        return;
    }
    switch (Command->Index) {
    case 2:
        RtlCopyMemory(Slot->Cid, Slot->Response, sizeof(Slot->Cid));
        break;
    case 13:
        if (Status == STATUS_SUCCESS && Command->ResponseType == SdResponseTypeR1) {
            NoteProgramStatus(Slot, Slot->Response[0]);
        }
        break;
    case 12:
    case SD_ERASE:
        if (Status == STATUS_SUCCESS && Command->ResponseType == SdResponseTypeR1B) {
            Slot->ProgramPending = FALSE;
        }
        break;
    case 15:
        Slot->RcaValid = FALSE;
        break;
    case 3:
        if (Status == STATUS_SUCCESS) {
            Slot->Rca = Slot->PortRca = (USHORT)(Slot->Response[0] >> 16);
        }
        Slot->RcaValid = FALSE;
        break;
    case 7:
        Slot->RcaValid = Status == STATUS_SUCCESS && Rca != 0;
        if (Slot->RcaValid && Rca != Slot->PortRca) {
            Slot->Rca = Slot->PortRca = Rca;
        }
        break;
    default:
        break;
    }
}

/* The argument as the card knows it: ReviveCard can have given it an RCA
 * SDPORT does not know. */
static ULONG
CardArgument(const MTK_SD_SLOT *Slot, const SDPORT_COMMAND *Command)
{
    if (Command->Class != SdCommandClassApp && Slot->PortRca != 0 &&
        Command->Argument >> 16 == Slot->PortRca) {
        switch (Command->Index) {
        case 7: case 9: case 10: case 13: case 15: case 55:
            return (ULONG)Slot->Rca << 16 | (Command->Argument & 0xffffU);
        default:
            break;
        }
    }
    return Command->Argument;
}

/* The data commands recovery sends again: reads and writes of blocks, and the
 * reads SDPORT sets the card up with (SD status, SWITCH, SCR). */
static bool
IsRepeatable(const SDPORT_COMMAND *Command)
{
    if (Command->Class == SdCommandClassApp) {
        return Command->Index == 13 || Command->Index == 51;
    }
    return Command->Index == 6 || Command->Index == 17 || Command->Index == 18 ||
           Command->Index == 24 || Command->Index == 25;
}

/* Whether a failed block transfer is recovered (see SD_DATA_RETRIES): a data
 * command that may be sent again and that the slot itself stops (single
 * block, or multi-block with auto CMD12; SDPORT sends CMD12 after any other),
 * on the live slot's card selected with a known RCA, after an error MSDC1
 * reported. A write's command is sent again while SDPORT still waits for its
 * response; its data only once StartWrite has put the payload in place. */
static BOOLEAN
CanRecover(const MTK_SD_SLOT *Slot, NTSTATUS Status)
{
    return TransportError(Status) && !Slot->CrashdumpMode && !Slot->RecoveryOver &&
           !Slot->DrainTimedOut && Slot->RcaValid && Slot->DataBytes != 0 &&
           Slot->SgCount != 0 && Slot->BlockCommand.Index != 0 &&
           (Slot->BlockCommand.Blocks == 1 || Slot->BlockCommand.AutoStop) &&
           (Slot->DataDirection != SdTransferDirectionWrite ||
            (Slot->ActiveRequest != NULL &&
             (Slot->ActiveRequest->Type == SdRequestTypeCommandWithTransfer || Slot->PayloadReady)));
}

/* Under Lock: recovery is over without a good transfer. DataStatus takes
 * the error to the request as a failed transfer would. */
static void
EndRecovery(MTK_SD_SLOT *Slot, NTSTATUS Status, ULONG Step)
{
    Slot->Recovery = SdRecoveryIdle;
    Slot->RecoveryOver = TRUE;
    Slot->DataStatus = Status;
    Slot->DmaDone = Slot->Dma.Phase == MtkSdDmaIdle;
    PassNote(Slot, Status, SD_NOTE_RECOVERY(Step, Slot->BlockCommand.Index) |
                           ((ULONG)Slot->RecoveryTries << 4));
}

/* Under Lock: a block transfer failed (CanRecover). Resend is FALSE once the
 * software deadline has passed: the card is then only put back in TRAN. */
static void
BeginRecovery(MTK_SD_SLOT *Slot, NTSTATUS Status, BOOLEAN Resend, ULONGLONG Now)
{
    Slot->Recovery = SdRecoveryDrain;
    Slot->RecoveryStatus = Status;
    Slot->RecoveryDeadline = Now + SD_DMA_STOP_TIMEOUT_100NS;
    Slot->StatusFailures = 0;
    Slot->BlindStopSent = FALSE;
    Slot->RecoveryTuned = FALSE;
    Slot->ResendInternal = FALSE;
    Slot->DataStatus = STATUS_PENDING;
    Slot->IoRecovered = TRUE;
    WriteRelease64(&Slot->WriteIrq, 0);
    Slot->IoRecord.Recoveries++;
    if (!Resend) {
        Slot->RecoveryTries = SD_DATA_RETRIES;
    }
    PassNote(Slot, Status, SD_NOTE_RECOVERY(1, Slot->BlockCommand.Index) |
                           ((ULONG)Slot->RecoveryTries << 4));
}

static MTK_SD_COMMAND_RESULT
IssueRecoveryCommand(MTK_SD_SLOT *Slot, UCHAR Index)
{
    MTK_SD_COMMAND_REQUEST Command = {0};

    Command.Index = Index;
    Command.Argument = Index == 13 ? (ULONG)Slot->Rca << 16 : Index == 55 ? Slot->AppArgument : 0;
    Command.Response = Index == 0 || Index == 7 ? MtkSdResponseNone :
                       Index == 12 ? MtkSdResponseBusy : MtkSdResponseShort;
    return MtkSdIssueCommand(&Slot->Command, &Slot->Io, &Command);
}

/* Under Lock, when the command of a request without data has ended: TRUE when
 * the slot sends another one for it, which the DPC does once the bus is free.
 * Nothing sdport sends before the card is in TRAN is repeated by sdport, and
 * one failure there drops the disk (SdhostPowerOnSd 0xb4e8, 0x8cc0-0x8ce0). */
static BOOLEAN
ResendCommand(MTK_SD_SLOT *Slot, NTSTATUS Status, ULONGLONG Now)
{
    const SDPORT_COMMAND *Command;

    if (Slot->ActiveRequest == NULL || Slot->DataBytes != 0) {
        return FALSE;
    }
    if (Slot->Prefix != SD_NO_PREFIX && Status == STATUS_SUCCESS) {
        Slot->Prefix = SD_NO_PREFIX; // it is through: now the command itself
    } else {
        Command = &Slot->ActiveRequest->Command;
        /* In particular a CMD8 retry would issue a bare CMD0 and a CMD7
         * retry would disconnect the busy card before IssueCommand runs.
         * Retry only after this card can accept normal commands again. */
        if (!TransportError(Status) || Slot->CrashdumpMode || ProgramBusy(Slot) ||
            Slot->CommandTries >= SD_COMMAND_RETRIES || Now >= Slot->RequestEnd) {
            return FALSE;
        }
        if (Command->Class == SdCommandClassApp) {
            Slot->Prefix = 55;
        } else {
            switch (Command->Index) {
            case 7: Slot->Prefix = 7; break;
            case 8: Slot->Prefix = 0; break;
            case 2: case 3: case 9: case 10: case 13: case 16: case 55: break;
            default: return FALSE;
            }
        }
        Slot->CommandTries++;
        Slot->IoRecord.Resends++;
        PassNote(Slot, Status, SD_NOTE_RESENT | ((ULONG)Slot->CommandTries << 8) | Command->Index);
        ResetAfterError(Slot);
    }
    Slot->WaitingForBus = TRUE;
    Slot->Deadline = Until(Slot, Now, SD_COMMAND_READY_100NS);
    return TRUE;
}

static NTSTATUS
IssuePrefix(MTK_SD_SLOT *Slot)
{
    if ((Slot->Prefix == 0 || Slot->Prefix == 7) && ProgramBusy(Slot)) {
        return STATUS_IO_TIMEOUT;
    }
    const MTK_SD_COMMAND_RESULT Result = IssueRecoveryCommand(Slot, Slot->Prefix);

    if (Result == MtkSdCommandPending) {
        Slot->Deadline = Until(Slot, SlotTime(), SD_COMMAND_TIMEOUT_100NS);
        return STATUS_PENDING;
    }
    return Result == MtkSdCommandBusBusy ? STATUS_RETRY : STATUS_IO_DEVICE_ERROR;
}

/*
 * One step of a 64-byte read the slot makes for itself (CMD19, CMD6), through
 * the MSDC1 FIFO, so the DMA chain and the bounce buffer of a request in
 * recovery stay as they are. The first call issues the command; the caller
 * comes back while the result is pending. Any failure resets MSDC1, as
 * msdc_request_done does, but a CRC error in the response alone does not end
 * the data phase (mtk-mmc.c:1633-1643, 1813-1831).
 */
static MTK_SD_DMA_RESULT
AdvanceBlockRead(MTK_SD_SLOT *Slot, UCHAR Index, ULONG Argument, ULONGLONG Limit, ULONGLONG Now)
{
    MTK_SD_DMA_RESULT Result = MtkSdDmaPending;
    MTK_SD_COMMAND_RESULT Response = MtkSdCommandPending;

    if (Slot->BlockDeadline == 0) {
        Slot->BlockDeadline = Now + Limit;
        Slot->BlockIssued = FALSE;
        Slot->BlockCrc = FALSE;
    }
    if (!Slot->BlockIssued) {
        const MTK_SD_COMMAND_REQUEST Command = {
            .Argument = Argument, .BlockBytes = SD_BLOCK_BYTES, .Blocks = 1,
            .Index = Index, .Response = MtkSdResponseShort,
        };

        Slot->FifoData = (MTK_SD_FIFO){.Buffer = Slot->Block, .Bytes = SD_BLOCK_BYTES};
        WriteRegister(Slot, MSDC_INT, MTK_SD_DMA_IRQ_MASK);
        WriteRegister(Slot, MSDC_CFG, ReadRegister(Slot, MSDC_CFG) | MSDC_CFG_PIO);
        Response = MtkSdIssueCommand(&Slot->Command, &Slot->Io, &Command);
        if (Response == MtkSdCommandBusBusy && Now < Slot->BlockDeadline) {
            return MtkSdDmaPending;
        }
        Slot->BlockIssued = Response == MtkSdCommandPending;
    }
    if (Slot->Command.Phase != MtkSdCommandIdle) {
        Response = MtkSdUpdateCommand(&Slot->Command, 0, Now >= Slot->BlockDeadline ?
                                      MtkSdDmaDeadline : MtkSdDmaKeepRunning);
        if (Response == MtkSdCommandPending) {
            return MtkSdDmaPending;
        }
        Slot->BlockCrc = Response == MtkSdCommandCrcError;
        if (Response == MtkSdCommandComplete || Slot->BlockCrc) {
            Response = MtkSdCommandPending;
        }
    }
    if (Response != MtkSdCommandPending) {
        Result = MtkSdDmaTimeout;
    } else {
        do { // the last words can follow the end of the transfer (MTK_SD_FIFO_DRAIN_POLLS)
            Result = MtkSdServiceFifo(&Slot->FifoData, &Slot->Io);
        } while (Result == MtkSdDmaPending && Slot->FifoData.Complete);
        if (Result == MtkSdDmaPending) {
            if (Now < Slot->BlockDeadline) {
                return MtkSdDmaPending;
            }
            Result = MtkSdDmaTimeout;
        }
    }
    Slot->BlockDeadline = 0;
    if (Result == MtkSdDmaComplete && Slot->BlockCrc) {
        Result = MtkSdDmaCrcError;
    }
    if (Result != MtkSdDmaComplete) {
        ResetAfterError(Slot);
    }
    return Result;
}

static void
BeginTune(MTK_SD_SLOT *Slot)
{
    Slot->Tuned = FALSE;
    Slot->TunePoint = 0;
    Slot->TunePass[0] = Slot->TunePass[1] = 0;
    Slot->BlockDeadline = 0;
    Slot->IoRecord.Tunings++;
}

/* The longer window of the two edges, the rising one of equal ones. */
static BOOLEAN
FinishTune(MTK_SD_SLOT *Slot)
{
    const MTK_SD_WINDOW Rising = MtkSdBestWindow(Slot->TunePass[0]);
    const MTK_SD_WINDOW Falling = MtkSdBestWindow(Slot->TunePass[1]);
    const MTK_SD_WINDOW *Window = Falling.Length > Rising.Length ? &Falling : &Rising;

    Slot->Tuned = Window->Length != 0;
    Slot->TunedFalling = Window == &Falling;
    Slot->TunedDelay = (UCHAR)Window->Delay;
    PassNote(Slot, Window->Length, SD_NOTE_TUNED(Slot->CardMode, Slot->TunedFalling, Slot->TunedDelay));
    if (Slot->Tuned) {
        MtkSdSetSampling(&Slot->Host, Slot->TunedFalling, Slot->TunedDelay);
    }
    return Slot->Tuned;
}

/*
 * One step of msdc_tune_together (mtk-mmc.c:3215-3334) in the mode and at the
 * clock the card runs: CMD19 once at each command and data delay on the rising
 * edge, on the falling edge too unless the rising window is wide. Pending: one
 * CMD19 is in flight, or MSDC1 is being reset. Complete: the delays are set.
 */
static MTK_SD_DMA_RESULT
AdvanceTune(MTK_SD_SLOT *Slot, ULONGLONG Now)
{
    static const UCHAR Pattern[SD_BLOCK_BYTES] = { /* mmc_ops.c:27-36 */
        0xff, 0x0f, 0xff, 0x00, 0xff, 0xcc, 0xc3, 0xcc, 0xc3, 0x3c, 0xcc, 0xff, 0xfe, 0xff, 0xfe, 0xef,
        0xff, 0xdf, 0xff, 0xdd, 0xff, 0xfb, 0xff, 0xfb, 0xbf, 0xff, 0x7f, 0xff, 0x77, 0xf7, 0xbd, 0xef,
        0xff, 0xf0, 0xff, 0xf0, 0x0f, 0xfc, 0xcc, 0x3c, 0xcc, 0x33, 0xcc, 0xcf, 0xff, 0xef, 0xff, 0xee,
        0xff, 0xfd, 0xff, 0xfd, 0xdf, 0xff, 0xbf, 0xff, 0xbb, 0xff, 0xf7, 0xff, 0xf7, 0x7f, 0x7b, 0xde,
    };
    MTK_SD_DMA_RESULT Result;

    while (Slot->Reset.Step == 0) {
        const ULONG Edge = Slot->TunePoint / MTK_SD_DELAYS;
        const ULONG Delays = Slot->TunePoint % MTK_SD_DELAYS;

        if (!Slot->HostReady) {
            return MtkSdDmaUnavailable;
        }
        if (Slot->BlockDeadline == 0) {
            if (Delays == 0 && Edge != 0) {
                const MTK_SD_WINDOW Rising = MtkSdBestWindow(Slot->TunePass[0]);

                if (Edge == 2 || MtkSdWindowIsWide(&Rising)) {
                    return FinishTune(Slot) ? MtkSdDmaComplete : MtkSdDmaCrcError;
                }
            }
            MtkSdSetSampling(&Slot->Host, Edge != 0, Delays);
        }
        Result = AdvanceBlockRead(Slot, 19, 0, SD_TUNE_TIMEOUT_100NS, Now);
        if (Result == MtkSdDmaPending) {
            return MtkSdDmaPending;
        }
        if (Result == MtkSdDmaComplete && RtlCompareMemory(Slot->Block, Pattern, sizeof(Pattern)) == sizeof(Pattern)) {
            Slot->TunePass[Edge] |= 1ULL << Delays;
        }
        Slot->TunePoint++;
    }
    return MtkSdDmaPending;
}

/* A CRC error in a tuned mode: the delays have to be tuned before the card is
 * asked again (mmc_request_done, core.c:139-150; mtk-mmc.c:1649-1657). */
static BOOLEAN
NeedsTuning(const MTK_SD_SLOT *Slot)
{
    return Slot->RecoveryStatus == STATUS_CRC_ERROR && Slot->CardClockHz > MTK_SD_TUNED_HZ &&
           !Slot->RecoveryTuned;
}

/*
 * One step of block request recovery, under Lock. The steps follow
 * mmc_blk_mq_rw_recovery: stop the DMA engine and reset MSDC1, CMD13 (twice
 * before a blind CMD12, as mmc_blk_fix_state), CMD12 while the card is in
 * DATA or RCV, CMD13 again until it is in TRAN and ready for data, tuning
 * when the error asks for it, then the block command again. A step that waits
 * for the card returns; the slot DPC comes back on the interrupt or the next
 * 1 ms poll. A card in any other state has lost its setup (ReviveCard).
 */
static void
ServiceRecovery(MTK_SD_SLOT *Slot, ULONGLONG Now)
{
    MTK_SD_COMMAND_RESULT Result;
    MTK_SD_DMA_RESULT Tuned;
    ULONG Response;

    while (Slot->Reset.Step == 0) {
        switch (Slot->Recovery) {
        case SdRecoveryDrain:
            if (Slot->Dma.Phase != MtkSdDmaIdle) {
                (void)MtkSdUpdateDma(&Slot->Dma, 0, MtkSdDmaCancel);
            }
            if (Slot->Dma.Phase != MtkSdDmaIdle && Now < Slot->RecoveryDeadline) {
                return;
            }
            Slot->Recovery = SdRecoveryReset;
            if (ResetHw(Slot) == MtkSdResetPending) {
                return;
            }
            break;
        case SdRecoveryReset:
            (void)MtkSdUpdateDma(&Slot->Dma, 0, MtkSdDmaCancel);
            if (Slot->Dma.Phase != MtkSdDmaIdle) {
                Slot->DrainTimedOut = TRUE;
                EndRecovery(Slot, Slot->RecoveryStatus, 5);
                return;
            }
            if (!Slot->HostReady) {
                EndRecovery(Slot, Slot->RecoveryStatus, 4);
                return;
            }
            Slot->Recovery = SdRecoveryStatus;
            Slot->RecoveryDeadline = Until(Slot, Now, SD_RECOVERY_TIMEOUT_100NS);
            break;
        case SdRecoveryStatus:
        case SdRecoveryStop:
        case SdRecoveryApp:
            if (!Slot->HostReady) {
                EndRecovery(Slot, Slot->RecoveryStatus, 4);
                return;
            }
            if (Slot->Command.Phase == MtkSdCommandIdle) {
                if (Now >= Slot->RecoveryDeadline) {
                    EndRecovery(Slot, Slot->RecoveryStatus, 3);
                    return;
                }
                Result = IssueRecoveryCommand(Slot, Slot->Recovery == SdRecoveryStop ? 12 :
                                                    Slot->Recovery == SdRecoveryApp ? 55 : 13);
                if (Result != MtkSdCommandPending && Result != MtkSdCommandBusBusy &&
                    ResetHw(Slot) == MtkSdResetFailed) {
                    EndRecovery(Slot, Slot->RecoveryStatus, 4);
                }
                return;
            }
            Result = MtkSdUpdateCommand(&Slot->Command, 0, Now >= Slot->RecoveryDeadline ?
                                        MtkSdDmaDeadline : MtkSdDmaKeepRunning);
            if (Result == MtkSdCommandPending) {
                return;
            }
            Response = Slot->Command.ResponseWords[0];
            if (Result != MtkSdCommandComplete && ResetHw(Slot) == MtkSdResetFailed) {
                EndRecovery(Slot, Slot->RecoveryStatus, 4);
                return;
            }
            if (Slot->Recovery == SdRecoveryStop) {
                /* Whatever CMD12 got, CMD13 says where the card went. If its
                 * answers had CRC errors, only after tuning (mainline's
                 * second CMD13 lets the core tune first). */
                Slot->Recovery = SdRecoveryStatus;
                if (Slot->BlindStopSent && NeedsTuning(Slot)) {
                    BeginTune(Slot);
                    Slot->Recovery = SdRecoveryTune;
                }
                break;
            }
            if (Result != MtkSdCommandComplete) {
                if (++Slot->StatusFailures >= 2U * SD_STATUS_TRIES) {
                    EndRecovery(Slot, Slot->RecoveryStatus, 3);
                    return;
                }
                Slot->Recovery = SdRecoveryStatus;
                if (Slot->StatusFailures >= SD_STATUS_TRIES && !Slot->BlindStopSent) {
                    Slot->BlindStopSent = TRUE;
                    Slot->Recovery = SdRecoveryStop;
                    break;
                }
                return;
            }
            if (Slot->Recovery == SdRecoveryApp) {
                Slot->RecoveryDeadline = Until(Slot, Now, SD_COMMAND_READY_100NS);
                Slot->Recovery = SdRecoveryResend;
                break;
            }
            Slot->StatusFailures = 0;
            NoteProgramStatus(Slot, Response);
            switch (SD_R1_STATE(Response)) {
            case SD_STATE_TRAN:
                if ((Response & SD_R1_READY_FOR_DATA) == 0) {
                    return;
                }
                if (Slot->RecoveryTries >= SD_DATA_RETRIES ||
                    Now + SD_COMMAND_TIMEOUT_100NS > Slot->RequestEnd) {
                    // Delays that were just tuned did not help either.
                    Slot->StepDown = NeedsTuning(Slot) && Slot->RecoveryTries >= SD_DATA_RETRIES;
                    EndRecovery(Slot, Slot->RecoveryStatus, 3);
                    return;
                }
                if (NeedsTuning(Slot)) {
                    BeginTune(Slot);
                    Slot->Recovery = SdRecoveryTune;
                    break;
                }
                Slot->RecoveryDeadline = Until(Slot, Now, Slot->BlockApp ? SD_COMMAND_TIMEOUT_100NS :
                                                          SD_COMMAND_READY_100NS);
                Slot->Recovery = Slot->BlockApp ? SdRecoveryApp : SdRecoveryResend;
                break;
            case SD_STATE_DATA:
            case SD_STATE_RCV:
                Slot->Recovery = SdRecoveryStop;
                break;
            case SD_STATE_PRG:
                return;
            default:
                EndRecovery(Slot, Slot->RecoveryStatus, 3);
                return;
            }
            break;
        case SdRecoveryTune:
            if (Now >= Slot->RequestEnd) {
                (void)MtkSdUpdateCommand(&Slot->Command, 0, MtkSdDmaCancel);
                ResetAfterError(Slot);
                EndRecovery(Slot, Slot->RecoveryStatus, 3);
                return;
            }
            Tuned = AdvanceTune(Slot, Now);
            if (Tuned == MtkSdDmaPending) {
                return;
            }
            if (Tuned != MtkSdDmaComplete) {
                Slot->StepDown = TRUE;
                EndRecovery(Slot, Slot->RecoveryStatus, 6);
                return;
            }
            Slot->RecoveryTuned = TRUE;
            Slot->StatusFailures = 0;
            Slot->RecoveryDeadline = Until(Slot, Now, SD_RECOVERY_TIMEOUT_100NS);
            Slot->Recovery = SdRecoveryStatus;
            break;
        case SdRecoveryResend:
            Result = MtkSdCheckCommandBus(&Slot->Command, &Slot->Io, &Slot->BlockCommand);
            if (Result == MtkSdCommandBusBusy && Now < Slot->RecoveryDeadline) {
                return;
            }
            if (Result != MtkSdCommandReady || RearmData(Slot) != MtkSdDmaReady) {
                ResetAfterError(Slot);
                EndRecovery(Slot, Slot->RecoveryStatus, 3);
                return;
            }
            Result = MtkSdIssueCommand(&Slot->Command, &Slot->Io, &Slot->BlockCommand);
            if (Result != MtkSdCommandPending) {
                (void)MtkSdUpdateDma(&Slot->Dma, 0, MtkSdDmaCancel);
                ResetAfterError(Slot);
                EndRecovery(Slot, Slot->RecoveryStatus, 3);
                return;
            }
            Slot->RecoveryTries++;
            Slot->IoRecord.Resends++;
            if (Slot->BlockCommand.Write && Slot->PayloadReady) {
                Slot->ProgramPending = TRUE;
            }
            Slot->Recovery = SdRecoveryIdle;
            Slot->ResendInternal = Slot->ActiveRequest == NULL ||
                                   Slot->ActiveRequest->Type == SdRequestTypeStartTransfer;
            Slot->Deadline = Until(Slot, Now, SD_COMMAND_TIMEOUT_100NS);
            PassNote(Slot, Slot->RecoveryStatus, SD_NOTE_RECOVERY(2, Slot->BlockCommand.Index) |
                                                 ((ULONG)Slot->RecoveryTries << 4));
            return;
        default:
            EndRecovery(Slot, Slot->RecoveryStatus, 3);
            return;
        }
    }
}

/* One step of the active request, under Slot->Lock (the slot DPC) or in
 * dump mode from Interrupt. Returns the request that has finished, with its
 * status in *Result; the caller completes it outside the lock. */
static PSDPORT_REQUEST
ServiceSlot(MTK_SD_SLOT *Slot, NTSTATUS *Result)
{
    PSDPORT_REQUEST Completion = NULL;
    NTSTATUS Status = STATUS_PENDING;
    MTK_SD_DMA_STOP Stop;
    ULONGLONG Now;
    ULONG Sources;

    if (!Slot->CrashdumpMode) {
        Slot->IoRecord.Passes++;
    }
    if (Slot->Busy || Slot->Removing) {
        goto Exit;
    }
    if (Slot->Reset.Step != 0) {
        if (AdvanceHostReset(Slot) == MtkSdResetPending) {
            goto Exit;
        }
        if (Slot->WaitingForBus) {
            Slot->Deadline = Until(Slot, SlotTime(), SD_COMMAND_READY_100NS);
        }
    }
    if (Slot->Suspended) {
        Slot->WaitingForBus = FALSE;
        Slot->Recovery = SdRecoveryIdle;
        (void)MtkSdUpdateCommand(&Slot->Command, 0, MtkSdDmaCancel);
        /* The engine may still write the caller's pages: an SG request, also
         * one between its command and its StartTransfer, waits for STOP, then
         * for a reset of MSDC1, then for SDPORT's request timeout and host
         * reset. */
        if (Slot->Dma.Phase != MtkSdDmaIdle && Slot->HostClockOpen &&
            Slot->DataTransferMethod == SdTransferMethodSgDma) {
            (void)MtkSdUpdateDma(&Slot->Dma, 0, MtkSdDmaCancel);
            Now = SlotTime();
            if (Slot->Dma.Phase != MtkSdDmaIdle && !Slot->DrainTimedOut) {
                if (Slot->DrainDeadline == 0) {
                    Slot->DrainDeadline = Now + SD_DMA_STOP_TIMEOUT_100NS;
                } else if (Now >= Slot->DrainDeadline) {
                    if (!Slot->DrainResetStarted) {
                        Slot->DrainResetStarted = TRUE;
                        if (ResetHw(Slot) == MtkSdResetPending) {
                            goto Exit;
                        }
                    }
                    (void)MtkSdUpdateDma(&Slot->Dma, 0, MtkSdDmaCancel);
                    if (Slot->Dma.Phase != MtkSdDmaIdle) {
                        Slot->DrainTimedOut = TRUE;
                        PassNote(Slot, STATUS_IO_TIMEOUT, SD_NOTE_RECOVERY(5, Slot->BlockCommand.Index));
                    }
                }
            }
            if (Slot->Dma.Phase != MtkSdDmaIdle) {
                if (!Slot->DrainTimedOut) {
                    Schedule(Slot, 0);
                }
                goto Exit;
            }
        } else if (Slot->Dma.Phase != MtkSdDmaIdle && Slot->HostClockOpen) {
            (void)MtkSdUpdateDma(&Slot->Dma, 0, MtkSdDmaCancel);
        }
        Status = STATUS_DEVICE_POWER_FAILURE;
        Completion = TakeRequest(Slot, Status);
        ResetDataState(Slot);
        goto Exit;
    }
    Now = SlotTime();
    if (Slot->WaitingForBus) {
        if (!Slot->HostReady) {
            Status = STATUS_IO_DEVICE_ERROR;
        } else if (Now >= Slot->Deadline) {
            /* msdc_cmd_is_ready: a bus that stays busy is reset, and the
             * command has timed out (CMDTMO). */
            Status = STATUS_IO_TIMEOUT;
            if (ResendCommand(Slot, Status, Now)) {
                Schedule(Slot, 0);
                goto Exit;
            }
            ResetAfterError(Slot);
        } else {
            Status = Slot->Prefix != SD_NO_PREFIX ? IssuePrefix(Slot) : IssueCommand(Slot, Slot->ActiveRequest);
            if (Status == STATUS_RETRY) {
                Schedule(Slot, 0);
                goto Exit;
            }
            if (Status == STATUS_PENDING) {
                Slot->WaitingForBus = FALSE;
                Schedule(Slot, ArmWake(Slot));
                goto Exit;
            }
        }
        Slot->WaitingForBus = FALSE;
        Completion = TakeRequest(Slot, Status);
        goto Exit;
    }
    if (Slot->Recovery != SdRecoveryIdle) {
        ServiceRecovery(Slot, Now);
        if (Slot->Recovery != SdRecoveryIdle || Slot->Command.Phase != MtkSdCommandIdle) {
            goto Arm;
        }
    }
    Stop = Now >= Slot->Deadline &&
           (Slot->Command.Phase != MtkSdCommandIdle || Slot->DataStatus == STATUS_PENDING) ?
           MtkSdDmaDeadline : MtkSdDmaKeepRunning;

    if (Slot->Command.Phase != MtkSdCommandIdle) {
        MTK_SD_COMMAND_RESULT Result = MtkSdUpdateCommand(&Slot->Command, 0, Stop);
        if (Result != MtkSdCommandPending) {
            /* A re-send no request waits for: its response only starts the
             * data again, and a failure goes to the data phase's request. */
            const BOOLEAN Internal = Slot->ResendInternal;

            Slot->ResendInternal = FALSE;
            Status = CommandStatus(Result);
            if (ResendCommand(Slot, Status, Now)) {
                Schedule(Slot, 0);
                goto Exit;
            }
            if (Status == STATUS_SUCCESS && Slot->DataBytes != 0) {
                ULONG Response = Slot->Command.ResponseWords[0];
                if ((Response & SD_R1_CMD_ERRORS) != 0) {
                    Status = Slot->DataDirection == SdTransferDirectionWrite &&
                             (Response & SD_R1_WP_VIOLATION) != 0 ?
                             STATUS_MEDIA_WRITE_PROTECTED : STATUS_DEVICE_DATA_ERROR;
                } else if (!Slot->Fifo &&
                           (Slot->DataDirection == SdTransferDirectionRead ||
                            (Internal && Slot->ActiveRequest != NULL)) &&
                           MtkSdStartDma(&Slot->Dma) != MtkSdDmaPending) {
                    Status = STATUS_IO_DEVICE_ERROR;
                } else {
                    Slot->Deadline = Until(Slot, Now, SD_REQUEST_TIMEOUT_100NS);
                    Stop = MtkSdDmaKeepRunning;
                }
            }
            if (Status != STATUS_SUCCESS && CanRecover(Slot, Status)) {
                BeginRecovery(Slot, Status, Stop != MtkSdDmaDeadline, Now);
                ServiceRecovery(Slot, Now);
                if (Slot->Recovery != SdRecoveryIdle || Slot->Command.Phase != MtkSdCommandIdle) {
                    goto Arm;
                }
            } else {
                // A data command that failed has an armed, never started engine.
                if (Status != STATUS_SUCCESS && Slot->DataBytes != 0) {
                    if (Slot->Fifo) {
                        WriteRegister(Slot, MTK_SD_FIFO_STATUS, MTK_SD_FIFO_CLEAR);
                    } else {
                        (void)MtkSdUpdateDma(&Slot->Dma, 0, MtkSdDmaCancel);
                    }
                }
                if (Internal) {
                    if (Status != STATUS_SUCCESS) {
                        Slot->DataStatus = Status;
                        Slot->RecoveryOver = TRUE;
                        Slot->DmaDone = Slot->Dma.Phase == MtkSdDmaIdle;
                    }
                } else {
                    if (Status != STATUS_SUCCESS && Slot->DataBytes != 0) {
                        ResetDataState(Slot);
                    }
                    Completion = TakeRequest(Slot, Status);
                    if (Completion != NULL) {
                        FinishRequestCommand(Slot, &Completion->Command, Status);
                        if (IsEraseCommand(&Completion->Command)) {
                            Status = EraseStatus(Slot, Status);
                        }
                    }
                }
                /* msdc_cmd_done resets MSDC1 after a command timeout or CRC
                 * error; so does an engine abandoned by a deadline or cancel. */
                if (TransportError(CommandStatus(Result)) || Slot->Command.NeedsReset) {
                    ResetAfterError(Slot);
                }
            }
        }
    }

    if (Slot->Reset.Step != 0) {
        goto Arm;
    }
    if (Slot->Command.Phase == MtkSdCommandIdle && Slot->DataBytes != 0) {
        ServiceData(Slot, Stop);
        if (Slot->Dma.Phase == MtkSdDmaRunning && Slot->DataStatus == STATUS_PENDING &&
            ReadNoFence64(&Slot->WriteIrq) != 0) {
            // ServiceData already checked the status and left DMA running.
            // Reuse this pass's clock, with no additional polling.
            const ULONGLONG Previous = Slot->WritePendingChecks ? Slot->WriteLastPending : Slot->WriteStarted;
            if (Now >= Previous) {
                Slot->WriteMaxCheckGap = max(Slot->WriteMaxCheckGap, Now - Previous);
                Slot->WriteLastPending = Now;
                Slot->WritePendingChecks++;
            }
        }
        if (Slot->Dma.Phase == MtkSdDmaDraining && !Slot->DrainTimedOut) {
            if (Slot->DrainDeadline == 0) {
                Slot->DrainDeadline = Now + SD_DMA_STOP_TIMEOUT_100NS;
            } else if (Now >= Slot->DrainDeadline) {
                /* STOP did not finish (msdc_data_xfer_done): the transfer
                 * fails, MSDC1 is reset and the engine looked at once more. */
                if (Slot->DataStatus == STATUS_PENDING) {
                    Slot->DataStatus = STATUS_IO_TIMEOUT;
                }
                if (!Slot->DrainResetStarted) {
                    Slot->DrainResetStarted = TRUE;
                    if (ResetHw(Slot) == MtkSdResetPending) {
                        goto Arm;
                    }
                }
                ServiceData(Slot, MtkSdDmaKeepRunning);
                if (Slot->Dma.Phase != MtkSdDmaIdle) {
                    Slot->DrainTimedOut = TRUE;
                    PassNote(Slot, Slot->DataStatus, SD_NOTE_RECOVERY(5, Slot->BlockCommand.Index));
                }
            }
        }
        if (TransportError(Slot->DataStatus) && !Slot->RecoveryOver) {
            if (CanRecover(Slot, Slot->DataStatus)) {
                BeginRecovery(Slot, Slot->DataStatus, Stop != MtkSdDmaDeadline, Now);
                ServiceRecovery(Slot, Now);
                if (Slot->Recovery != SdRecoveryIdle || Slot->Command.Phase != MtkSdCommandIdle) {
                    goto Arm;
                }
            } else if (Slot->Dma.Phase == MtkSdDmaIdle) {
                // msdc_request_done resets MSDC1 after a data error.
                ResetAfterError(Slot);
                Slot->RecoveryOver = TRUE;
            }
        }
        /* A data request completes only once the engine has stopped
         * (msdc_dma_stop): SG DMA writes the caller's pages, which SDPORT
         * unmaps and flushes when the request completes. A bounce transfer
         * may complete with STOP stuck; the common buffer stays allocated. */
        if (Slot->DataStatus != STATUS_PENDING && Slot->ActiveRequest != NULL &&
            (Slot->Dma.Phase == MtkSdDmaIdle ||
             (Slot->DrainTimedOut && Slot->DataTransferMethod != SdTransferMethodSgDma))) {
            Status = Slot->DataStatus;
            Completion = TakeRequest(Slot, Status);
            if (Completion != NULL && Status == STATUS_SUCCESS) {
                SDPORT_COMMAND *Command = &Completion->Command;

                if (Slot->DataTransferMethod == SdTransferMethodSgDma) {
                    Command->BlockCount = 0;
                } else if (Slot->DataDirection == SdTransferDirectionWrite) {
                    Command->DataBuffer += Slot->DataBytes - Slot->DataBlockSize;
                    Command->BlockCount = 0;
                } else {
                    if (Command->Class != SdCommandClassApp && Command->Index == 6 &&
                        Slot->DataBytes == SD_BLOCK_BYTES) {
                        NoteCardStatus(Slot, Slot->Bounce, (Command->Argument & 0x80000000U) != 0);
                    }
                    Status = CopyReadBlock(Slot, Command);
                }
            }
            if (Status != STATUS_MORE_PROCESSING_REQUIRED) {
                ResetDataState(Slot);
            }
        }
    }
Arm:
    Sources = ArmWake(Slot);
    if (Slot->Command.Phase != MtkSdCommandIdle || Slot->Recovery != SdRecoveryIdle ||
        (Slot->DataBytes != 0 && (Slot->DataStatus == STATUS_PENDING ||
                                  Slot->Dma.Phase != MtkSdDmaIdle))) {
        Schedule(Slot, Sources);
    } else if (!Slot->Reset.Step) {
        // The ISR may have beaten the one-shot watchdog. Disarm it while
        // the slot lock still excludes the next SDPORT request.
        CancelPoll(Slot);
    }
Exit:
    *Result = Status;
    return Completion;
}

static void
ServiceRequest(KDPC *Dpc, void *Context, void *Argument1, void *Argument2)
{
    MTK_SD_SLOT *Slot = Context;
    PSDPORT_REQUEST Completion;
    SD_PASS_NOTES Notes;
    NTSTATUS Status;
    ULONG Unread;
    BOOLEAN NoteUnread;

    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(Argument1);
    UNREFERENCED_PARAMETER(Argument2);
    KeAcquireSpinLockAtDpcLevel(&Slot->Lock);
    Completion = ServiceSlot(Slot, &Status);
    BOOLEAN SlowNoted = FALSE;
    const BOOLEAN Publish = Completion && RecordTransferLocked(Slot, Completion, Status, &SlowNoted);
    Notes = TakePassNotes(Slot);
    // The ISR only counts claims it could not read MSDC1 for; note them here.
    Unread = (ULONG)Slot->UnreadInterrupts;
    NoteUnread = Unread != Slot->UnreadNoted;
    Slot->UnreadNoted = Unread;
    KeReleaseSpinLockFromDpcLevel(&Slot->Lock);
    if (Publish) {
        QueueRecord(Slot);
    }
    WritePassNotes(Slot, &Notes);
    if (NoteUnread) {
        SdNote(Slot, Unread, SD_NOTE_INTERRUPT_UNREAD);
    }
    if (Completion != NULL) {
        RecordCompletion(Slot, Completion, Status, SlowNoted);
        CompleteRequest(Completion, Status);
    }
}

static NTSTATUS
IssueCommand(MTK_SD_SLOT *Slot, PSDPORT_REQUEST Request)
{
    const SDPORT_COMMAND *Input = &Request->Command;
    const bool BlockWrite = Input->Index == 24 || Input->Index == 25;
    MTK_SD_COMMAND_REQUEST Command = {0};
    ULONG Length = 0;
    MTK_SD_COMMAND_RESULT Result;
    ULONG FifoStatus;

    RtlZeroMemory(Slot->Response, sizeof(Slot->Response));
    if (!Slot->HostReady || !Slot->HostClockOpen || !Slot->Power.Settled ||
        Slot->CardClockHz == 0 || Slot->DataBytes != 0 ||
        Slot->Dma.Phase != MtkSdDmaIdle) {
        return STATUS_DEVICE_NOT_READY;
    }
    if (IsRestrictedCommand(Input)) {
        return STATUS_NOT_SUPPORTED;
    }
    /* msdc_start_command resets the host when the FIFO still holds data or
     * the DMA engine is still active (mtk-mmc.c:1790-1795). */
    if (Slot->Reset.Step != 0) {
        return STATUS_RETRY;
    }
    /* CMD12 can end a still-open transfer and CMD13 reports progress.
     * Never deselect a busy card or let a fresh CMD0 erase the evidence. */
    if ((Input->Class == SdCommandClassApp || Request->Type != SdRequestTypeCommandNoTransfer ||
         (Input->Index != 12 && Input->Index != 13)) && ProgramBusy(Slot)) {
        return STATUS_RETRY;
    }
    if (IsGoIdle(Input)) {
        ForgetCard(Slot);
    }
    FifoStatus = ReadRegister(Slot, MTK_SD_FIFO_STATUS);
    if ((FifoStatus & SD_FIFO_COUNTS) != 0 || (ReadRegister(Slot, MSDC_DMA_CFG) & 1U) != 0) {
        MTK_SD_RESET_RESULT ResetResult = ResetHw(Slot);
        if (ResetResult != MtkSdResetComplete) {
            return ResetResult == MtkSdResetPending ? STATUS_RETRY : STATUS_IO_DEVICE_ERROR;
        }
    }
    switch (Input->ResponseType) {
    case SdResponseTypeNone: Command.Response = MtkSdResponseNone; break;
    case SdResponseTypeR1:
    case SdResponseTypeR5:
    case SdResponseTypeR6: Command.Response = MtkSdResponseShort; break;
    case SdResponseTypeR1B:
    case SdResponseTypeR5B: Command.Response = MtkSdResponseBusy; break;
    case SdResponseTypeR2: Command.Response = MtkSdResponseLong; break;
    case SdResponseTypeR3: Command.Response = MtkSdResponseR3; break;
    case SdResponseTypeR4: Command.Response = MtkSdResponseR4; break;
    default: return STATUS_INVALID_PARAMETER;
    }
    if (Input->Index == SD_ERASE && IsEraseCommand(Input) && Command.Response == MtkSdResponseShort) {
        // The card answers CMD38 with R1b whatever a pass-through caller asked.
        Command.Response = MtkSdResponseBusy;
    }
    Command.Index = Input->Index;
    Command.Argument = CardArgument(Slot, Input);
    if (Request->Type == SdRequestTypeCommandWithTransfer) {
        /* SDPORT (SdhostBuildTransfer) sets UseAutoCmd12 on every data command
         * once the host reports AutoCmd12, including single-block CMD6 and
         * ACMD51. As in the Microsoft sdhc sample, it only means auto-stop
         * for a multi-block transfer. */
        const BOOLEAN AutoStop = Input->UseAutoCmd12 && Input->TransferType == SdTransferTypeMultiBlock;
        const BOOLEAN IsSgDma = Input->TransferMethod == SdTransferMethodSgDma;
        if (Input->TransferDirection != (BlockWrite ? SdTransferDirectionWrite : SdTransferDirectionRead) ||
            (Input->TransferMethod != SdTransferMethodPio && !IsSgDma) || Input->UseAutoCmd23 ||
            (AutoStop && Input->BlockCount < 2) ||
            Input->BlockSize == 0 || Input->BlockSize > 512 || Input->BlockCount == 0 ||
            (Input->TransferType == SdTransferTypeSingleBlock && Input->BlockCount != 1) ||
            (Input->TransferType != SdTransferTypeSingleBlock && Input->TransferType != SdTransferTypeMultiBlock &&
             Input->TransferType != SdTransferTypeMultiBlockNoStop)) {
            return STATUS_INVALID_PARAMETER;
        }
        if (IsSgDma && (Input->ScatterGatherList == NULL ||
            Input->ScatterGatherList->NumberOfElements == 0 ||
            Input->ScatterGatherList->NumberOfElements > MTK_SD_DMA_MAX_DESCRIPTORS)) {
            return STATUS_INVALID_PARAMETER;
        }
        if (BlockWrite && (Input->Class == SdCommandClassApp || Input->ResponseType != SdResponseTypeR1 ||
            (Input->Index == 24 && Input->TransferType != SdTransferTypeSingleBlock) ||
            (Input->Index == 25 && (Input->TransferType == SdTransferTypeSingleBlock || Input->BlockCount < 2)))) {
            return STATUS_INVALID_PARAMETER;
        }
        Length = (ULONG)Input->BlockSize * Input->BlockCount;
        if (Length > SD_MAX_DATA_BYTES || (Input->Length != 0 && Length != Input->Length) || (Length & 3U) != 0) {
            return STATUS_INVALID_BUFFER_SIZE;
        }
        Command.BlockBytes = Input->BlockSize;
        Command.Blocks = Input->BlockCount;
        Command.AutoStop = AutoStop != FALSE;
        Command.Write = BlockWrite;
        Result = MtkSdCheckCommandBus(&Slot->Command, &Slot->Io, &Command);
        if (Result != MtkSdCommandReady) {
            if (Slot->Command.NeedsReset) {
                ResetAfterError(Slot);
            }
            return Result == MtkSdCommandBusBusy ? STATUS_RETRY : STATUS_DEVICE_BUSY;
        }
        /* msdc_cmd_prepare_raw_cmd (mtk-mmc.c:1441-1444): every data request
         * sets its own data timeout, which the mmc core fixes by direction
         * for an SD card (SdHost.h). */
        if (!MtkSdApplyTimeout(&Slot->Host, Slot->CardClockHz,
                               BlockWrite ? MTK_SD_WRITE_TIMEOUT_NS : MTK_SD_READ_TIMEOUT_NS, 0,
                               &Slot->TimeoutCache[BlockWrite ? 1 : 0])) {
            return STATUS_IO_DEVICE_ERROR;
        }
        if (IsSgDma) {
            if (ArmDataSg(Slot, Input, Length, AutoStop) != MtkSdDmaReady) {
                return STATUS_IO_DEVICE_ERROR;
            }
        } else if (Slot->CrashdumpMode) {
            if (AutoStop || ArmFifo(Slot, Length, BlockWrite) != MtkSdDmaReady) {
                return STATUS_IO_DEVICE_ERROR;
            }
        } else {
            if (ArmData(Slot, Length, AutoStop) != MtkSdDmaReady) {
                return STATUS_IO_DEVICE_ERROR;
            }
        }
        Slot->DataBlockSize = Input->BlockSize;
        Slot->DataBlocksRemaining = Input->BlockCount;
        Slot->DataDirection = Input->TransferDirection;
        Slot->DataTransferMethod = Input->TransferMethod;
        // Without automatic or predefined stop, SDPORT sends CMD12 before the
        // card's final busy wait. Single-block writes must finish programming.
        Slot->WaitDat0 = Command.AutoStop || (BlockWrite && Input->TransferType != SdTransferTypeMultiBlock);
    } else if (Request->Type != SdRequestTypeCommandNoTransfer || Input->TransferType != SdTransferTypeNone ||
               BlockWrite || Input->TransferDirection == SdTransferDirectionWrite) {
        return STATUS_INVALID_PARAMETER;
    }

    Result = MtkSdIssueCommand(&Slot->Command, &Slot->Io, &Command);
    if (Result != MtkSdCommandPending) {
        if (Length != 0) {
            if (Slot->Fifo) {
                WriteRegister(Slot, MTK_SD_FIFO_STATUS, MTK_SD_FIFO_CLEAR);
            } else {
                MtkSdUpdateDma(&Slot->Dma, 0, MtkSdDmaCancel);
            }
            ResetDataState(Slot);
        }
        if (Slot->Command.NeedsReset) {
            ResetAfterError(Slot);
        }
        if (Result == MtkSdCommandBusBusy && Slot->Dma.Phase == MtkSdDmaIdle) {
            return STATUS_RETRY;
        }
        return Result == MtkSdCommandInvalid ? STATUS_INVALID_PARAMETER : STATUS_DEVICE_BUSY;
    }
    if (Input->Index == SD_ERASE && Input->Class != SdCommandClassApp) {
        Slot->ProgramPending = TRUE;
    }
    if (Length != 0 && IsRepeatable(Input)) {
        Slot->BlockCommand = Command;
        Slot->BlockApp = Input->Class == SdCommandClassApp;
    }
    if (Input->Index == 55 && Input->Class != SdCommandClassApp) {
        Slot->AppArgument = Command.Argument;
    }
    if (Length != 0 && (Input->Index == 17 || Input->Index == 18 || Input->Index == 24 || Input->Index == 25)) {
        if (Slot->IoActive) {
            Slot->IoRecord.Errors++; // the port ended the last one itself
        }
        Slot->IoActive = TRUE;
        Slot->IoStart = SlotTime();
        Slot->IoRecovered = Slot->WaitedForAutoStop = FALSE;
        Slot->WriteStarted = Slot->WriteDmaEnd = Slot->WriteBusyStart = 0;
        Slot->WriteObserved = Slot->WriteService = 0;
        Slot->WriteLastPending = Slot->WriteMaxCheckGap = 0;
        Slot->WritePendingChecks = 0;
        Slot->WriteByIrq = FALSE;
        Slot->IoBlocks = Length / 512U;
        Slot->IoIndex = (UCHAR)Input->Index;
        Slot->IoWrite = BlockWrite;
    }
    /* An R1b command stays in MtkSdCommandCardBusy, polling DAT0 (MSDC_PS bit
     * 16) every millisecond, as Linux polls msdc_card_busy after an erase. */
    Slot->Deadline = Until(Slot, SlotTime(), Command.Response == MtkSdResponseBusy ?
                                             SD_REQUEST_TIMEOUT_100NS : SD_COMMAND_TIMEOUT_100NS);
    return STATUS_PENDING;
}

static NTSTATUS
SlotIssueRequest(PVOID PrivateExtension, PSDPORT_REQUEST Request)
{
    MTK_SD_SLOT *Slot = PrivateExtension;
    NTSTATUS Status;
    ULONG BusyReason = 0;
    ULONG ControllerStatus = 0;
    BOOLEAN HaveControllerStatus = FALSE;
    BOOLEAN Deferred = FALSE;
    BOOLEAN Drain = FALSE;
    ULONG DeferredIndex = 0;

    if (Request == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (!Slot->CrashdumpMode) {
        KeAcquireSpinLockAtDpcLevel(&Slot->Lock);
    }
    if (Request->Type == SdRequestTypeStartTransfer && Slot->ActiveRequest == NULL &&
        (Slot->Dma.Phase == MtkSdDmaRunning || Slot->Dma.Phase == MtkSdDmaDraining) &&
        !Slot->Removing && !Slot->Busy && Slot->DataBytes != 0 && Slot->Suspended) {
        /* A read's command response started the DMA: the slot DPC fails this
         * request once the engine has let go of the caller's pages. (While
         * Removing or Busy, SDPORT's SdResetHost for the failed request waits
         * for the Quiesce of the operation that holds Control.) */
        Drain = TRUE;
        BeginRequest(Slot, Request);
        Status = STATUS_PENDING;
    } else if (Slot->Removing || Slot->CardRemoved) {
        Status = STATUS_NO_MEDIA_IN_DEVICE;
    } else if (Slot->Suspended && !IsGoIdle(&Request->Command)) {
        Status = STATUS_DEVICE_NOT_READY;
    } else if (Slot->Busy || Slot->ActiveRequest != NULL) {
        Status = STATUS_DEVICE_BUSY;
        BusyReason = (Slot->Busy ? SD_BUSY_BUS_OPERATION : 0U) |
                     (Slot->ActiveRequest != NULL ? SD_BUSY_ACTIVE_REQUEST : 0U);
    } else if (Request->Type == SdRequestTypeStartTransfer) {
        const SDPORT_COMMAND *Input = &Request->Command;
        if (Slot->DataBytes == 0 ||
            Input->TransferMethod != Slot->DataTransferMethod ||
            (Input->TransferMethod == SdTransferMethodPio && Input->DataBuffer == NULL) ||
            (Input->TransferMethod == SdTransferMethodSgDma && Input->ScatterGatherList == NULL) ||
            Input->BlockSize != Slot->DataBlockSize || Input->BlockCount != Slot->DataBlocksRemaining ||
            Input->TransferDirection != Slot->DataDirection ||
            (Slot->DataDirection == SdTransferDirectionWrite && Input->Length != 0 && Input->Length != Slot->DataBytes)) {
            Status = STATUS_INVALID_PARAMETER;
        } else {
            BeginRequest(Slot, Request);
            if (Slot->DataDirection == SdTransferDirectionWrite &&
                (Slot->Fifo ? !Slot->FifoStarted : Slot->Dma.Phase == MtkSdDmaArmed)) {
                StartWrite(Slot, Input);
            }
            Status = STATUS_PENDING;
        }
    } else {
        BeginRequest(Slot, Request);
        Status = IssueCommand(Slot, Request);
        if (Status == STATUS_DEVICE_BUSY || Status == STATUS_RETRY) {
            BusyReason = SD_BUSY_COMMAND_ENGINE |
                         (Slot->Command.NeedsReset ? SD_BUSY_REQUIRES_RESET : 0U);
            if (Slot->HostReady && Slot->HostClockOpen && Slot->Power.Settled) {
                ControllerStatus = ReadRegister(Slot, SDC_STS);
                HaveControllerStatus = TRUE;
            }
        }
    }
    if (Status == STATUS_RETRY) {
        Slot->WaitingForBus = TRUE;
        Slot->Deadline = Until(Slot, SlotTime(), SD_COMMAND_READY_100NS);
        RtlZeroMemory(Slot->Response, sizeof(Slot->Response));
        Deferred = TRUE;
        DeferredIndex = Request->Command.Index;
        Status = STATUS_PENDING;
    }
    if (Status == STATUS_PENDING) {
        Request->Status = STATUS_PENDING;
        Request->RequiredEvents = SDPORT_EVENT_CARD_RESPONSE;
        if (Request->Type == SdRequestTypeStartTransfer) {
            Request->RequiredEvents = SDPORT_EVENT_CARD_RW_END;
        }
        Slot->ActiveRequest = Request;
        if (Slot->CrashdumpMode) {
            // dumpsdport polls Interrupt, which steps the request.
        } else if (Drain || (Request->Type == SdRequestTypeStartTransfer && Slot->DataStatus != STATUS_PENDING)) {
            KeInsertQueueDpc(&Slot->Dpc, NULL, NULL);
        } else {
            Schedule(Slot, ArmWake(Slot));
        }
    }
    if (!Slot->CrashdumpMode) {
        KeReleaseSpinLockFromDpcLevel(&Slot->Lock);
    }
    if (Deferred) {
        SdNote(Slot, SD_NOTE_COMMAND_WAIT, DeferredIndex);
        if (HaveControllerStatus) {
            SdNote(Slot, SD_NOTE_REQUEST_BUSY_SDC_STS, ControllerStatus);
        }
    } else if (Status != STATUS_PENDING) {
        if (BusyReason != 0) {
            SdNote(Slot, SD_NOTE_REQUEST_BUSY, BusyReason);
        }
        if (HaveControllerStatus) {
            SdNote(Slot, SD_NOTE_REQUEST_BUSY_SDC_STS, ControllerStatus);
        }
        SdNote(Slot, Status, ((ULONG)Request->Command.Index << 24) | (ULONG)Request->Type);
        if (Slot->CrashdumpMode) {
            /* dumpsdport arms no request timer and stops polling on the
             * status returned; completing the request here as well would
             * leave its poll loop waiting on a request that already ended. */
            Request->RequiredEvents = 0;
            Request->Status = Status;
            return Status;
        }
        /* sdport!SdhostIssueRequest arms Request->TimeoutTimer before calling
         * SlotIssueRequest. Returning an error directly leaves that timer armed
         * while SdhostStartNextQueuedRequest frees Request and completes the
         * IRP, causing a second IofCompleteRequest (BugCheck 0x7E in
         * KeInsertQueueApc) when the timer fires. Always complete via
         * SdPortCompleteRequest (which cancels TimeoutTimer) and return
         * STATUS_PENDING. */
        CompleteRequest(Request, Status);
        return STATUS_PENDING;
    }
    return Status;
}

/*
 * The port serializes bus operations, but the timer DPC can still be active.
 * SDPORT completes the request's IRP after the reset or cleanup this belongs
 * to, whatever its status, so the engine must let go of the caller's pages
 * here: STOP has the 20 ms of msdc_data_xfer_done, then msdc_reset_hw ends the
 * transfer (mtk-mmc.c:2127-2146). That reset has no time limit in stock
 * (mtk-mmc.c:834-844); it is repeated while the engine still runs on an SG
 * request. False: the engine did not stop and only the slot's own buffer is
 * at stake, or nothing can stop it (dump mode, removal, MSDC1 unreadable).
 */
static bool
Quiesce(MTK_SD_SLOT *Slot)
{
    KIRQL Irql;
    ULONGLONG Deadline;
    BOOLEAN ResetTried = FALSE, Noted = FALSE;

    Irql = SlotLock(Slot);
    if (EndRequest(Slot) != NULL) {
        Slot->IoRecord.Dropped++;
        Slot->CardDoubt = Slot->RcaValid;
    }
    Slot->WaitingForBus = FALSE;
    // SDPORT's reset or power-off ends any recovery of the aborted request.
    Slot->Recovery = SdRecoveryIdle;
    Slot->ResendInternal = FALSE;
    Slot->RecoveryOver = TRUE;
    if (Slot->DataBytes != 0 && Slot->DataStatus == STATUS_PENDING) {
        Slot->DataStatus = STATUS_CANCELLED;
    }
    CancelPoll(Slot);
    MaskWake(Slot);
    MtkSdUpdateCommand(&Slot->Command, 0, MtkSdDmaCancel);
    SlotUnlock(Slot, Irql);
    Deadline = SlotTime() + SD_DMA_STOP_TIMEOUT_100NS;
    for (;;) {
        Irql = SlotLock(Slot);
        if (Slot->Reset.Step == 0 || AdvanceHostReset(Slot) != MtkSdResetPending) {
            MtkSdUpdateDma(&Slot->Dma, 0, MtkSdDmaCancel);
            if (Slot->Dma.Phase == MtkSdDmaIdle) {
                ResetDataState(Slot);
                SlotUnlock(Slot, Irql);
                return true;
            }
            if (ResetTried) {
                const ULONG Dma = ReadRegister(Slot, MSDC_DMA_CFG);
                const BOOLEAN GiveUp = Slot->CrashdumpMode || Slot->Removing || Dma == MAXULONG ||
                                       Slot->DataTransferMethod != SdTransferMethodSgDma;

                SlotUnlock(Slot, Irql);
                if (!Noted) {
                    Noted = TRUE;
                    SdNote(Slot, STATUS_IO_TIMEOUT, Dma);
                }
                if (GiveUp) {
                    return false;
                }
                ResetTried = FALSE;
                Deadline = SlotTime() + SD_DMA_STOP_TIMEOUT_100NS;
                SdPortWait(SD_DMA_QUIESCE_POLL_US);
                continue;
            }
            if (SlotTime() >= Deadline) {
                ResetTried = TRUE;
                (void)ResetHw(Slot);
            }
        }
        SlotUnlock(Slot, Irql);
        SdPortWait(SD_DMA_QUIESCE_POLL_US);
    }
}

/* PASSIVE_LEVEL. SDCD: 1 present, 0 absent; any other value, or no
 * answer, is unknown. A removing device reads as absent. */
static BOOLEAN
ReadCardDetect(MTK_SD_SLOT *Slot, ULONGLONG *State)
{
    *State = 0;
    return Slot->Removing || (AcpiInteger(Slot, "SDCD", false, 0, State) && *State <= 1);
}

/*
 * The caller holds Control at PASSIVE_LEVEL. Stock /soc/mmc@11240000
 * declares cd-gpios GPIO7 and cd-debounce-delay-ms = <0>, so a low sample can
 * be a bounce. It fails no request and does not refuse the card: as in
 * _mmc_detect_card_removed (core.c:2105-2132) the card is only removed when it
 * does not answer CMD13 either (RestoreCard).
 */
static BOOLEAN
SampleCardDetect(MTK_SD_SLOT *Slot)
{
    ULONGLONG State;
    const BOOLEAN Known = ReadCardDetect(Slot, &State);

    if (Known) {
        Slot->CardPresent = State == 1;
        if (Slot->CardPresent) {
            Slot->CardRemoved = FALSE;
        } else {
            Slot->CardOut = TRUE;
            KIRQL Irql = SlotLock(Slot);
            Slot->IoRecord.Absent += Slot->RcaValid;
            SlotUnlock(Slot, Irql);
        }
    }
    SdNoteSetup(Slot, Known && Slot->CardPresent, Known ? (ULONG)State : 0xffffffffU, Slot->CardPresent);
    return Slot->CardPresent;
}

static VOID
CardDetectWorker(PDEVICE_OBJECT Device, PVOID Context)
{
    MTK_SD_SLOT *Slot = Context;
    BOOLEAN Pending;
    KIRQL Irql;

    UNREFERENCED_PARAMETER(Device);
    for (;;) {
        KeAcquireSpinLock(&Slot->Lock, &Irql);
        Pending = Slot->CardDetectPending;
        Slot->CardDetectPending = FALSE;
        if (Slot->CardDetectClosing || !Pending) {
            Slot->CardDetectQueued = FALSE;
            KeSetEvent(&Slot->CardDetectIdle, IO_NO_INCREMENT, FALSE);
            KeReleaseSpinLock(&Slot->Lock, Irql);
            return;
        }
        KeReleaseSpinLock(&Slot->Lock, Irql);

        KeWaitForSingleObject(&Slot->Control, Executive, KernelMode, FALSE, NULL);
        if (!Slot->Removing) {
            (void)SampleCardDetect(Slot);
        }
        KeReleaseMutex(&Slot->Control, FALSE);
    }
}

static VOID
CardDetectNotify(PVOID Context, ULONG Code)
{
    MTK_SD_SLOT *Slot = Context;
    BOOLEAN Queue = FALSE;
    KIRQL Irql;

    if (Code != SD_MEDIA_ABSENT_NOTIFY && Code != SD_MEDIA_PRESENT_NOTIFY) {
        return;
    }
    // Run SDCD on our worker, outside the ACPI notification callback.
    KeAcquireSpinLock(&Slot->Lock, &Irql);
    if (!Slot->CardDetectClosing) {
        Slot->CardDetectPending = TRUE;
        if (!Slot->CardDetectQueued) {
            Slot->CardDetectQueued = TRUE;
            KeClearEvent(&Slot->CardDetectIdle);
            Queue = TRUE;
        }
    }
    KeReleaseSpinLock(&Slot->Lock, Irql);
    if (Queue) {
        IoQueueWorkItem(Slot->CardDetectWork, CardDetectWorker, DelayedWorkQueue, Slot);
    }
}

/* SD remains bootable before GpioClx/GPO0 starts. This interface belongs to
 * ACPI on the existing device stack; no GPIO I/O target is opened by SD. */
static void
OpenCardDetect(MTK_SD_SLOT *Slot, PDEVICE_OBJECT Fdo)
{
    ACPI_INTERFACE_STANDARD2 *Notify = &Slot->CardNotify;
    KEVENT Event;
    PIO_STACK_LOCATION Stack;
    NTSTATUS Status;
    PIRP Irp = IoAllocateIrp(Slot->AcpiDevice->StackSize, FALSE);

    if (Irp == NULL) {
        return;
    }
    KeInitializeEvent(&Event, NotificationEvent, FALSE);
    Irp->IoStatus.Status = STATUS_NOT_SUPPORTED;
    Irp->RequestorMode = KernelMode;
    Stack = IoGetNextIrpStackLocation(Irp);
    Stack->MajorFunction = IRP_MJ_PNP;
    Stack->MinorFunction = IRP_MN_QUERY_INTERFACE;
    Stack->Parameters.QueryInterface.InterfaceType = &GUID_ACPI_INTERFACE_STANDARD2;
    Stack->Parameters.QueryInterface.Size = sizeof(*Notify);
    Stack->Parameters.QueryInterface.Version = 1;
    Stack->Parameters.QueryInterface.Interface = (PINTERFACE)Notify;
    Stack->Parameters.QueryInterface.InterfaceSpecificData = NULL;
    IoSetCompletionRoutine(Irp, AcpiComplete, &Event, TRUE, TRUE, TRUE);
    Status = IoCallDriver(Slot->AcpiDevice, Irp);
    if (Status == STATUS_PENDING) {
        KeWaitForSingleObject(&Event, Executive, KernelMode, FALSE, NULL);
        Status = Irp->IoStatus.Status;
    }
    IoFreeIrp(Irp);
    if (Status != STATUS_SUCCESS) {
        return;
    }
    if (Notify->Size >= sizeof(*Notify) && Notify->Version == 1 &&
        Notify->InterfaceDereference && Notify->RegisterForDeviceNotifications &&
        Notify->UnregisterForDeviceNotifications) {
        Slot->CardDetectWork = IoAllocateWorkItem(Fdo);
        if (Slot->CardDetectWork != NULL) {
            KeInitializeEvent(&Slot->CardDetectIdle, NotificationEvent, TRUE);
            Status = Notify->RegisterForDeviceNotifications(Notify->Context, CardDetectNotify, Slot);
            if (NT_SUCCESS(Status)) {
                return;
            }
            IoFreeWorkItem(Slot->CardDetectWork);
            Slot->CardDetectWork = NULL;
        }
    }
    if (Notify->InterfaceDereference) {
        Notify->InterfaceDereference(Notify->Context);
    }
}

static void
CloseCardDetect(MTK_SD_SLOT *Slot)
{
    KIRQL Irql;

    if (Slot->CardDetectWork == NULL) {
        return;
    }
    KeAcquireSpinLock(&Slot->Lock, &Irql);
    Slot->CardDetectClosing = TRUE;
    KeReleaseSpinLock(&Slot->Lock, Irql);
    Slot->CardNotify.UnregisterForDeviceNotifications(Slot->CardNotify.Context);
    KeWaitForSingleObject(&Slot->CardDetectIdle, Executive, KernelMode, FALSE, NULL);
    /* A worker signals idle while holding Lock and releases it before return. */
    KeAcquireSpinLock(&Slot->Lock, &Irql);
    KeReleaseSpinLock(&Slot->Lock, Irql);
    Slot->CardNotify.InterfaceDereference(Slot->CardNotify.Context);
    IoFreeWorkItem(Slot->CardDetectWork);
    Slot->CardDetectWork = NULL;
}

/* What MtkSdPowerSet did to the rails, when it did anything (SD_POWER_NOTE). */
static VOID
NotePower(MTK_SD_SLOT *Slot, BOOLEAN On)
{
    if (Slot->Power.Event != MtkSdPowerNoChange) {
        SdNoteSetup(Slot, Slot->Power.Cause == STATUS_SUCCESS, Slot->Power.Cause,
                    SD_POWER_NOTE(On, Slot->Power.Event));
    }
}

/* Separate raw Windows PRM unlock status from a firmware Busy/adoption note. */
static VOID
NotePowerClose(MTK_SD_SLOT *Slot)
{
    if (Slot->Power.ModuleLocked) {
        SdNote(Slot, Slot->Power.UnlockRawStatus,
               0x53504C00U | (Slot->Power.UnlockUncertain ? 2U : 1U));
    }
}

static NTSTATUS
SwitchRails(MTK_SD_SLOT *Slot, BOOLEAN On)
{
    const ULONGLONG Start = SlotTime();
    const BOOLEAN WasSettled = Slot->Power.Settled;
    NTSTATUS Status;
    KIRQL Irql;

    for (ULONG Try = 1; ; ++Try) {
        Status = MtkSdPowerSet(&Slot->Power, On);
        NotePower(Slot, On);
        NotePowerClose(Slot);
        if ((Status != STATUS_DEVICE_BUSY && Status != STATUS_IO_TIMEOUT) || Try >= SD_POWER_TRIES) {
            break;
        }
        SdNote(Slot, Status, SD_POWER_NOTE(On, MtkSdPowerNoChange));
        SdPortWait(SD_POWER_RETRY_US);
    }
    Irql = SlotLock(Slot);
    if (Status == STATUS_SUCCESS) {
        (*(On ? &Slot->IoRecord.PowerOns : &Slot->IoRecord.PowerOffs))++;
    }
    NoteLongest(&Slot->IoRecord.Power, Start, On);
    SlotUnlock(Slot, Irql);
    if (WasSettled != Slot->Power.Settled) {
        QueueIoSnapshot(Slot, SdIoTransition);
    }
    return Status;
}

/*
 * The slot's own card commands inside a bus operation: no request is active,
 * the poll timer and the MSDC1 interrupts are off, and SDPORT calls at
 * APC_LEVEL or below, so they are polled.
 */
static void
FinishReset(MTK_SD_SLOT *Slot)
{
    while (Slot->Reset.Step != 0 && AdvanceHostReset(Slot) == MtkSdResetPending) {
        SdPortWait(SD_BLOCK_POLL_US);
    }
}

static MTK_SD_DMA_RESULT
RunBlockRead(MTK_SD_SLOT *Slot, UCHAR Index, ULONG Argument, ULONGLONG Limit)
{
    MTK_SD_DMA_RESULT Result;

    Slot->BlockDeadline = 0;
    while ((Result = AdvanceBlockRead(Slot, Index, Argument, Limit, SlotTime())) == MtkSdDmaPending) {
        SdPortWait(SD_BLOCK_POLL_US);
    }
    FinishReset(Slot);
    return Result;
}

static BOOLEAN
RunTune(MTK_SD_SLOT *Slot)
{
    MTK_SD_DMA_RESULT Result;

    BeginTune(Slot);
    while ((Result = AdvanceTune(Slot, SlotTime())) == MtkSdDmaPending) {
        FinishReset(Slot);
        SdPortWait(SD_BLOCK_POLL_US);
    }
    return Result == MtkSdDmaComplete;
}

/* A command without data. FALSE: no valid answer in 1 + SD_COMMAND_RETRIES
 * tries. */
static BOOLEAN
RunCommand(MTK_SD_SLOT *Slot, UCHAR Index, ULONG Argument, MTK_SD_COMMAND_RESPONSE Response)
{
    const MTK_SD_COMMAND_REQUEST Command = {.Argument = Argument, .Index = Index, .Response = Response};

    for (ULONG Try = 0; Try <= SD_COMMAND_RETRIES; ++Try) {
        const ULONGLONG End = SlotTime() + SD_COMMAND_TIMEOUT_100NS;
        MTK_SD_COMMAND_RESULT Result = MtkSdIssueCommand(&Slot->Command, &Slot->Io, &Command);

        while ((Result == MtkSdCommandBusBusy && SlotTime() < End) || Result == MtkSdCommandPending) {
            SdPortWait(SD_BLOCK_POLL_US);
            Result = Result == MtkSdCommandBusBusy ? MtkSdIssueCommand(&Slot->Command, &Slot->Io, &Command) :
                     MtkSdUpdateCommand(&Slot->Command, 0, SlotTime() >= End ? MtkSdDmaDeadline :
                                                           MtkSdDmaKeepRunning);
        }
        if (Result == MtkSdCommandComplete) {
            return TRUE;
        }
        ResetAfterError(Slot);
        FinishReset(Slot);
    }
    return FALSE;
}

/* A D3 or full-reset retry can be the first call since a timeout. Once
 * DAT0 rises ask the selected card for a fresh status before changing its
 * power or losing its address. This runs under Control, never in the DPC. */
static BOOLEAN
ProgramBlocksTransition(MTK_SD_SLOT *Slot)
{
    if (Slot->ProgramReported && Slot->HostReady && Slot->HostClockOpen &&
        Slot->RcaValid && Slot->CardClockHz != 0 && Slot->Reset.Step == 0 &&
        Slot->Command.Phase == MtkSdCommandIdle && !Slot->Command.NeedsReset) {
        const ULONG Pins = ReadRegister(Slot, MSDC_PS);

        if (Pins != MAXULONG && (Pins & MSDC_DAT0) != 0 &&
            RunCommand(Slot, 13, (ULONG)Slot->Rca << 16, MtkSdResponseShort)) {
            NoteProgramStatus(Slot, Slot->Command.ResponseWords[0]);
        }
    }
    return ProgramBusy(Slot);
}

/* mmc_blk_fix_state: CMD13 until the card is in TRAN, CMD12 while it still
 * holds a transfer open. FALSE: it does not answer, has lost its setup or
 * never ends programming. */
static BOOLEAN
CardInTran(MTK_SD_SLOT *Slot)
{
    const ULONGLONG End = SlotTime() + SD_PROGRAM_TIMEOUT_100NS;
    ULONG Response;

    do {
        if (!RunCommand(Slot, 13, (ULONG)Slot->Rca << 16, MtkSdResponseShort)) {
            /* A confirmed empty socket cannot keep a past card's PRG
             * latched on its replacement. SDCD alone can bounce. Require
             * failed CMD13 as well as a released DAT0. */
            if (!Slot->CardPresent && Slot->CardOut && Slot->ProgramReported) {
                const ULONG Pins = ReadRegister(Slot, MSDC_PS);
                if (Pins != MAXULONG && (Pins & MSDC_DAT0) != 0) {
                    Slot->ProgramReported = Slot->ProgramPending = FALSE;
                }
            }
            return FALSE;
        }
        Response = Slot->Command.ResponseWords[0];
        NoteProgramStatus(Slot, Response);
        switch (SD_R1_STATE(Response)) {
        case SD_STATE_TRAN:
            if ((Response & SD_R1_READY_FOR_DATA) != 0) {
                return TRUE;
            }
            break;
        case SD_STATE_DATA:
        case SD_STATE_RCV:
            (void)RunCommand(Slot, 12, 0, MtkSdResponseBusy);
            break;
        case SD_STATE_PRG:
            break;
        default:
            return FALSE;
        }
        SdPortWait(SD_CARD_POLL_US);
    } while (SlotTime() < End);
    return FALSE;
}

/* Asks the card for a bus speed mode; CardMode is what it answers. FALSE: no
 * valid answer. */
static BOOLEAN
SwitchCard(MTK_SD_SLOT *Slot, UCHAR Mode)
{
    for (ULONG Try = 0; Try <= SD_COMMAND_RETRIES; ++Try) {
        if (RunBlockRead(Slot, 6, SD_SWITCH_ACCESS_MODE | Mode, SD_SWITCH_TIMEOUT_100NS) == MtkSdDmaComplete) {
            NoteCardStatus(Slot, Slot->Block, TRUE);
            return TRUE;
        }
    }
    return FALSE;
}

/*
 * Tune the card in its mode, or take it down until one works (the stock
 * ladder, sdcard_reset_tuning, without its power cycle: Windows has no CMD11
 * to come back from one). The clock goes down before the card is asked for a
 * lower mode. FALSE only when the card does not answer at 48 MHz either.
 */
static BOOLEAN
TuneCard(MTK_SD_SLOT *Slot)
{
    while (Slot->CardMode > SdModeHigh) {
        if (Slot->CardMode <= FastestMode(Slot)) {
            if (!SetCardClock(Slot, MTK_SD_MAX_HZ)) {
                return FALSE;
            }
            if (RunTune(Slot)) {
                return TRUE;
            }
            Slot->ModeLimit = Slot->CardMode - 1U;
        }
        const UCHAR Fastest = FastestMode(Slot);

        if (!SetCardClock(Slot, SD_HIGH_SPEED_HZ) || !CardInTran(Slot) || !SwitchCard(Slot, Fastest)) {
            return FALSE;
        }
        if (Slot->CardMode > Fastest) {
            // A card that refuses every group 1 function has no safe mode above normal speed.
            if (Fastest == SdModeNormal) {
                Slot->ModeLimit = SdModeNormal;
                return SetCardClock(Slot, Slot->PendingClockHz);
            }
            // Refused. It answers at 48 MHz; that has to do when High Speed is refused too.
            if (Fastest == SdModeHigh) {
                Slot->CardMode = SdModeHigh;
            }
            Slot->ModeLimit = SdModeHigh;
        }
    }
    return SetCardClock(Slot, Slot->PendingClockHz);
}

/* The rails off, for a broker that can: a release only restores what firmware
 * left, on and maybe with VMC at 1.8 V. After a cut both start at 3.3 V. */
static NTSTATUS
CutPower(MTK_SD_SLOT *Slot)
{
    NTSTATUS Status;

    if (ProgramBusy(Slot)) {
        return STATUS_DEVICE_BUSY;
    }
    if (!SetCardClock(Slot, 0)) {
        return STATUS_IO_DEVICE_ERROR;
    }
    Slot->Power.Cut = TRUE;
    Status = SwitchRails(Slot, FALSE);
    Slot->Power.Cut = FALSE;
    if (Slot->Power.Settled) { // refused, the rails are as before
        (void)SetCardClock(Slot, Slot->PendingClockHz);
    }
    return Status;
}

/* mmc_power_cycle. The rails are on afterwards (Power.Settled) also when the
 * broker refused to cut them. */
static NTSTATUS
CyclePower(MTK_SD_SLOT *Slot)
{
    const NTSTATUS Cut = CutPower(Slot);
    NTSTATUS On = STATUS_SUCCESS;

    if (!Slot->Power.Settled) {
        SdPortWait(SD_POWER_RETRY_US);
        On = SwitchRails(Slot, TRUE);
    }
    return Cut == STATUS_SUCCESS ? On : Cut;
}

/* In dump mode the rails stay as the live driver left them, on (the PMIC
 * broker's baseline for the card it booted from), so power is only the card
 * clock and a card stays in its state for CMD0 to reset. The same goes for a
 * card kept in D2 (SlotSaveContext). */
static NTSTATUS
SetCardPower(MTK_SD_SLOT *Slot, BOOLEAN On)
{
    NTSTATUS Status = STATUS_SUCCESS;

    if (On) {
        if (!Slot->HostReady && !ResetController(Slot)) {
            return STATUS_DEVICE_NOT_READY;
        }
        if (!Slot->CrashdumpMode && Slot->HostReady && !Slot->HostClockOpen) {
            if (!AcpiResult(Slot, "SCOP", true, 0, 1) ||
                !AcpiResult(Slot, "SCOP", true, 2, 1)) {
                return STATUS_IO_DEVICE_ERROR;
            }
            Slot->HostClockOpen = TRUE;
        }
        if (!Slot->CrashdumpMode) {
            Status = SwitchRails(Slot, TRUE);
        }
        if (Status == STATUS_SUCCESS && Slot->CardOut) {
            if (ProgramBusy(Slot)) {
                return STATUS_DEVICE_BUSY;
            }
            /* A card that was taken out signals at 3.3 V again. The one that
             * stayed still answers at its address. */
            if (!SetCardClock(Slot, MTK_SD_INITIAL_HZ) ||
                !RunCommand(Slot, 13, (ULONG)Slot->Rca << 16, MtkSdResponseShort)) {
                Status = CyclePower(Slot);
                Status = Slot->Power.Settled ? STATUS_SUCCESS : Status;
            }
            Slot->CardOut = Status != STATUS_SUCCESS;
        }
        if (Status == STATUS_SUCCESS && !SetCardClock(Slot, Slot->PendingClockHz)) {
            Status = STATUS_IO_DEVICE_ERROR;
        }
        return Status;
    }
    if (ProgramBlocksTransition(Slot)) {
        return STATUS_DEVICE_BUSY;
    }
    if (Slot->HostClockOpen && !SetCardClock(Slot, 0)) {
        return STATUS_IO_DEVICE_ERROR;
    }
    if (Slot->CrashdumpMode) {
        return STATUS_SUCCESS;
    }
    if (!Slot->Suspended) {
        Slot->RcaValid = FALSE;
        Status = SwitchRails(Slot, FALSE);
        if (Status == STATUS_SUCCESS) {
            Slot->HostReady = FALSE;
        }
        /* Keep HCLK and the MSDC1 source open through D3 (closed only in
         * Cleanup): dumpsdport.sys runs at HIGH_LEVEL without ACPI, and a
         * crash dump, Fast Startup or standby-to-hibernation transition can
         * start while the live slot is already in D3. */
    }
    return Status;
}

/* mmc_sd_init_card for a card already known. Returns the command that failed,
 * 0 when the card is in TRAN in the fastest mode allowed. */
static ULONG
IdentifyCard(MTK_SD_SLOT *Slot, ULONG Width)
{
    const ULONGLONG End = SlotTime() + SD_RECOVERY_TIMEOUT_100NS;

    SdPortWait(SD_CARD_POLL_US); // 74 clocks or 1 ms (mmc_power_up)
    (void)RunCommand(Slot, 0, 0, MtkSdResponseNone);
    SdPortWait(SD_CARD_POLL_US); // mmc_go_idle
    if (!RunCommand(Slot, 8, 0x1aaU, MtkSdResponseShort)) {
        return 8;
    }
    for (;;) {
        if (!RunCommand(Slot, 55, 0, MtkSdResponseShort) ||
            !RunCommand(Slot, 41, Slot->OcrArgument, MtkSdResponseR3)) {
            return 41;
        }
        if ((Slot->Command.ResponseWords[0] & SD_OCR_READY) != 0) {
            break;
        }
        if (SlotTime() >= End) {
            return 41;
        }
        SdPortWait(SD_OCR_POLL_US);
    }
    if (!RunCommand(Slot, 2, 0, MtkSdResponseLong) ||
        RtlCompareMemory(Slot->Command.ResponseWords, Slot->Cid, sizeof(Slot->Cid)) != sizeof(Slot->Cid)) {
        return 2; // another card: not the disk Windows mounted
    }
    if (!RunCommand(Slot, 3, 0, MtkSdResponseShort)) {
        return 3;
    }
    Slot->Rca = (USHORT)(Slot->Command.ResponseWords[0] >> 16);
    if (!RunCommand(Slot, 7, (ULONG)Slot->Rca << 16, MtkSdResponseBusy)) {
        return 7;
    }
    if (Width == 4 && (!RunCommand(Slot, 55, (ULONG)Slot->Rca << 16, MtkSdResponseShort) ||
                       !RunCommand(Slot, 6, 2, MtkSdResponseShort) || !MtkSdSetBusWidth(&Slot->Host, 4))) {
        return 55;
    }
    /* SDPORT may reuse a CMD6 support bitmap from its first start after
     * recovery. Read the card's current-voltage status ourselves before
     * selecting a mode; a refused function leaves the actual selection in
     * byte 16 and is handled by the existing High Speed fallback. */
    if (RunBlockRead(Slot, 6, 0x00ffffffU, SD_SWITCH_TIMEOUT_100NS) != MtkSdDmaComplete) {
        return 6;
    }
    NoteCardStatus(Slot, Slot->Block, FALSE);
    return SwitchCard(Slot, FastestMode(Slot)) && TuneCard(Slot) ? 0 : 6;
}

/*
 * The last step of mainline's recovery (mmc_blk_reset, mmc_sd_hw_reset): a
 * card that does not answer or has lost its setup is power-cycled and set up
 * again. SDPORT has no such step (sdstor never uses its device reset), and
 * Windows runs from this card.
 */
static BOOLEAN
ReviveCard(MTK_SD_SLOT *Slot)
{
    const ULONG Width = Slot->BusWidth;
    const NTSTATUS Cycled = CyclePower(Slot);
    ULONG Failed = SD_REVIVE_POWER;

    /* Even a refused rail cut normally leads to CMD0. A write that
     * became busy before the cut must survive both actions. */
    if (ProgramBusy(Slot)) {
        SdNote(Slot, STATUS_IO_TIMEOUT, SD_NOTE_REVIVED | SD_REVIVE_PROGRAMMING);
        return FALSE;
    }
    ForgetCard(Slot);
    if (Slot->Power.Settled && SetCardClock(Slot, MTK_SD_INITIAL_HZ)) {
        Failed = IdentifyCard(Slot, Width);
    }
    // For SDPORT the card is still selected: the next failure tries again.
    Slot->RcaValid = TRUE;
    Slot->BusWidth = Width;
    if (Failed == 0) {
        KIRQL Irql = SlotLock(Slot);
        Slot->IoRecord.Revivals++;
        SlotUnlock(Slot, Irql);
    }
    SdNote(Slot, Cycled, SD_NOTE_REVIVED | Failed);
    return Failed == 0;
}

/*
 * SdResetHost after a failed request: bring the card back to TRAN before
 * SDPORT sends the next one, as mmc_blk_mq_rw_recovery does. A card that does
 * not answer in a tuned mode is asked at 48 MHz, where it needs no tuning.
 * FALSE: there is no card to work with.
 */
static BOOLEAN
RestoreCard(MTK_SD_SLOT *Slot)
{
    BOOLEAN Works = !Slot->RcaValid || (!Slot->StepDown && !Slot->CardDoubt);

    if (!Works && Slot->CardClockHz != 0) { // off after CutPower: nobody to ask
        Works = !Slot->StepDown && CardInTran(Slot);
        if (!Works && !Slot->ProgramReported && Slot->CardMode > SdModeHigh &&
            SetCardClock(Slot, SD_HIGH_SPEED_HZ) && CardInTran(Slot)) {
            if (Slot->StepDown) {
                Slot->ModeLimit = Slot->CardMode - 1U;
            }
            Works = TuneCard(Slot);
        }
    }
    if (!Works && ProgramBusy(Slot)) {
        Slot->CardDoubt = TRUE;
        Slot->StepDown = FALSE;
        SdNote(Slot, STATUS_IO_TIMEOUT, SD_NOTE_REVIVED | SD_REVIVE_PROGRAMMING);
        return FALSE;
    }
    if (!Works && !Slot->CardPresent) {
        if (!Slot->CardRemoved) {
            Slot->CardRemoved = TRUE;
            // An empty slot has no supply (mmc_sd_detect, sd.c:1625-1646).
            SdNote(Slot, CutPower(Slot), SD_NOTE_REVIVED | SD_REVIVE_REMOVED);
        }
        return FALSE;
    }
    Works = Works || ReviveCard(Slot);
    Slot->StepDown = FALSE;
    Slot->CardDoubt = !Works;
    return Works;
}

/* SdSetClock on a powered card. sdport wants more than 50 MHz only after it
 * asked for a UHS-I mode. A card that has come back at 3.3 V (sdport asks for
 * the mode it saw at the first start) refused that one: ask for High Speed.
 * SDR50 gets no SdExecuteTuning, which stock runs for it too (sd.c:622-631). */
static BOOLEAN
SetPortClock(MTK_SD_SLOT *Slot)
{
    if (!Slot->CrashdumpMode && Slot->PendingClockHz > SD_HIGH_SPEED_HZ) {
        if (Slot->CardMode < SdModeHigh) {
            (void)SwitchCard(Slot, SdModeHigh);
        } else if (Slot->CardMode == SdModeSdr50 && !Slot->Tuned) {
            return TuneCard(Slot);
        }
    }
    return SetCardClock(Slot, Slot->PendingClockHz);
}

static NTSTATUS
SlotBusOperation(PVOID PrivateExtension, PSDPORT_BUS_OPERATION Operation)
{
    MTK_SD_SLOT *Slot = PrivateExtension;
    NTSTATUS Status = STATUS_NOT_SUPPORTED;
    KIRQL Irql;
    BOOLEAN Idle = TRUE;
    BOOLEAN Reset;
    BOOLEAN PoweredOff;
    SD_PASS_NOTES Notes;
    ULONGLONG Start;

    if (Operation == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    Reset = Operation->Type == SdResetHost || Operation->Type == SdResetHw;
    PoweredOff = (Operation->Type == SdSetVoltage && Operation->Parameters.Voltage == SdBusVoltageOff) ||
                 (Operation->Type == SdSetPower && !Operation->Parameters.PowerEnabled);
    SlotControl(Slot);
    Start = SlotTime();
    Irql = SlotLock(Slot);
    if (Slot->Removing || (!Reset && !PoweredOff &&
        (Slot->ActiveRequest != NULL || Slot->DataBytes != 0 || Slot->Reset.Step != 0))) {
        SlotUnlock(Slot, Irql);
        SlotReleaseControl(Slot);
        return STATUS_DEVICE_BUSY;
    }
    Slot->Busy = TRUE;
    SlotUnlock(Slot, Irql);
    if (Reset || PoweredOff) {
        /* SdResetHw starts every D0. After hibernation sdport made no call on
         * the way down (0x8c08) and MSDC1 is as firmware left it: its bus
         * clock first. */
        if (Operation->Type == SdResetHw && !Slot->CrashdumpMode) {
            Slot->HostClockOpen = ClockOperation(Slot, 0) == 1;
        }
        Idle = Quiesce(Slot);
        // The GPIO is independent of MSDC, including when DMA cannot stop.
        if (Reset && !Slot->CrashdumpMode) {
            (void)SampleCardDetect(Slot);
        }
        // A reset still opens the clocks and runs msdc_init_hw below.
        if (!Idle && !Reset) {
            Status = STATUS_IO_TIMEOUT;
            goto Exit;
        }
    }

    switch (Operation->Type) {
    case SdResetHost:
    case SdResetHw: {
        const ULONG Clock = Slot->PendingClockHz;
        const ULONG Width = Slot->BusWidth;
        const BOOLEAN Full = Operation->Type == SdResetHw || Operation->Parameters.ResetType == SdResetTypeAll;

        /* After an error stock runs msdc_reset_hw and no more (mtk-mmc.c:1643,
         * 2146): clock, width and tuned delays stay. */
        if (Full && ProgramBlocksTransition(Slot)) {
            Status = STATUS_DEVICE_BUSY;
            break;
        }
        if (Full || !Idle || !Slot->HostReady || !MtkSdResetHw(&Slot->Host)) {
            if (!ResetController(Slot) || (!Idle && !Quiesce(Slot))) {
                Slot->HostReady = FALSE;
                Status = Idle ? STATUS_IO_DEVICE_ERROR : STATUS_IO_TIMEOUT;
                break;
            }
            if (Full && !Slot->Suspended) {
                // The card goes back to idle; SDPORT identifies and selects it again.
                Slot->PendingClockHz = 0;
                Slot->RcaValid = FALSE;
                Status = STATUS_SUCCESS;
                break;
            }
            if (!MtkSdSetBusWidth(&Slot->Host, Width) ||
                (Slot->Power.Settled && !SetCardClock(Slot, Clock))) {
                Status = STATUS_IO_DEVICE_ERROR;
                break;
            }
            Slot->BusWidth = Width;
        }
        Slot->Command = (MTK_SD_COMMAND){0};
        Status = Slot->CrashdumpMode || Slot->Suspended || RestoreCard(Slot) ? STATUS_SUCCESS :
                                                                             STATUS_IO_DEVICE_ERROR;
        break;
    }
    case SdSetClock:
        if (Operation->Parameters.FrequencyKhz == 0 && ProgramBlocksTransition(Slot)) {
            Status = STATUS_DEVICE_BUSY;
            break;
        }
        if (Operation->Parameters.FrequencyKhz > SD_PORT_MAX_KHZ ||
            (Operation->Parameters.FrequencyKhz != 0 && Operation->Parameters.FrequencyKhz < 2)) {
            Status = STATUS_INVALID_PARAMETER;
            break;
        }
        Slot->PendingClockHz = min(Operation->Parameters.FrequencyKhz * 1000U, MTK_SD_MAX_HZ);
        Status = !Slot->Power.Settled || SetPortClock(Slot) ? STATUS_SUCCESS : STATUS_IO_DEVICE_ERROR;
        break;
    case SdSetVoltage:
        if (Operation->Parameters.Voltage == SdBusVoltage33 || PoweredOff) {
            Status = SetCardPower(Slot, !PoweredOff);
        }
        break;
    case SdSetPower:
        if (PoweredOff) {
            /* Transitioning D2 -> D3 drops the retained D2 card rails too. */
            Slot->Suspended = FALSE;
        }
        Status = SetCardPower(Slot, !PoweredOff);
        break;
    case SdSetBusWidth: {
        /* SDPORT SdhostSetBusWidthSd passes its stored width, still
         * SdBusWidthUndefined (0) before the SCR is read; the card was told
         * 1-bit (ACMD6 argument 0). The sdhc sample programs 1-bit then. */
        ULONG Width = Operation->Parameters.BusWidth == SdBusWidthUndefined ?
                      1U : (ULONG)Operation->Parameters.BusWidth;
        if (Slot->HostClockOpen && (Width == 1U || Width == 4U)) {
            if (MtkSdSetBusWidth(&Slot->Host, Width)) {
                Slot->BusWidth = Width;
                Status = STATUS_SUCCESS;
            } else {
                /* The card may already have accepted ACMD6. Stop issuing
                 * commands until reset can restore a known controller state. */
                Status = STATUS_IO_DEVICE_ERROR;
                SdNote(Slot, 0x19, ReadRegister(Slot, SDC_STS));
                SdNote(Slot, 0x1a, ReadRegister(Slot, SDC_CFG));
            }
        }
        break;
    }
    case SdSetBusSpeed:
        // The slot follows the mode the card reported (NoteCardMode).
        if (Operation->Parameters.BusSpeed == SdBusSpeedNormal || Operation->Parameters.BusSpeed == SdBusSpeedHigh ||
            Operation->Parameters.BusSpeed == SdBusSpeedSDR50 || Operation->Parameters.BusSpeed == SdBusSpeedSDR104) {
            Status = STATUS_SUCCESS;
        }
        break;
    case SdExecuteTuning:
        Status = TuneCard(Slot) ? STATUS_SUCCESS : STATUS_IO_DEVICE_ERROR;
        break;
    case SdSetSignalingVoltage:
        if (Operation->Parameters.SignalingVoltage == SdSignalingVoltage33) {
            Status = STATUS_SUCCESS;
        }
        break;
    case SdSetBlockGapInterrupt:
        if (!Operation->Parameters.BlockGapIntEnabled) {
            Status = STATUS_SUCCESS;
        }
        break;
    case SdSetPresetValue:
        if (!Operation->Parameters.PresetValueEnabled) {
            Status = STATUS_SUCCESS;
        }
        break;
    default:
        break;
    }

Exit:
    Irql = SlotLock(Slot);
    Slot->Busy = FALSE;
    if (Slot->Reset.Step != 0) {
        Schedule(Slot, 0);
    }
    Notes = TakePassNotes(Slot);
    /* A stalled control path can leave the slot with no more transfers. */
    const BOOLEAN SlowBus = NoteLongest(&Slot->IoRecord.Bus, Start, Operation->Type) &&
                            Slot->IoRecord.Bus.Ms >= SD_SLOW_REQUEST_MS;
    const BOOLEAN Publish = MarkIoSnapshotLocked(Slot, Status != STATUS_SUCCESS || SlowBus ?
                                                 SdIoAlert : SdIoNegotiated);
    SlotUnlock(Slot, Irql);
    SlotReleaseControl(Slot);
    if (Publish) {
        QueueRecord(Slot);
    }
    WritePassNotes(Slot, &Notes);
    SdNoteSetup(Slot, Status == STATUS_SUCCESS, Status,
                ((ULONG)Operation->Type << 24) | (*(const ULONG *)&Operation->Parameters & 0xffffffU));
    /* The request Quiesce dropped is not completed here: sdport!SdhostErrorRecoveryWorker
     * calls SdResetHost for an already-timed-out/failed request and then completes
     * that request itself. Completing it again inside SlotBusOperation triggers a
     * double IofCompleteRequest (BugCheck 0x7E in KeInsertQueueApc). */
    return Status;
}

/*
 * D2, at DISPATCH_LEVEL or below. The card stays powered and selected, in its
 * bus mode, as in msdc_runtime_suspend. sdport (26300, SdhostPdoPowerDownD2
 * 0x9000, SdhostPdoPowerUpD2 0x9240) calls SaveContext and SetVoltage(Off), and
 * on the way up ResetHw, ResetHost(All), SetVoltage(3.3), SetClock and then
 * RestoreContext, without identifying the card. While Suspended those only
 * stop the card clock and bring width, clock and delays back. If the slot
 * goes on to D3 from here, sdport identifies the card at the next D0 without
 * RestoreContext (ForgetCard).
 */
static VOID
SlotSaveContext(PVOID PrivateExtension)
{
    MTK_SD_SLOT *Slot = PrivateExtension;
    KIRQL Irql;
    BOOLEAN Active;

    if (Slot->CrashdumpMode) {
        return;
    }
    KeAcquireSpinLock(&Slot->Lock, &Irql);
    Active = !Slot->Busy && !Slot->Removing &&
             (Slot->ActiveRequest != NULL || Slot->DataBytes != 0 ||
              Slot->Dma.Phase != MtkSdDmaIdle || Slot->Reset.Step != 0);
    Slot->Suspended = TRUE;
    if (Active) {
        CancelPoll(Slot);
        /* The DPC fails the request, an SG one only after STOP or the reset
         * of MSDC1 has ended its DMA (ServiceSlot). A bus reset or cleanup
         * takes over an engine neither has ended. */
        if (Slot->HostClockOpen) {
            MaskWake(Slot);
            if (Slot->Reset.Step == 0) {
                MtkSdUpdateDma(&Slot->Dma, 0, MtkSdDmaCancel);
            }
        }
        KeInsertQueueDpc(&Slot->Dpc, NULL, NULL);
    }
    KeReleaseSpinLock(&Slot->Lock, Irql);
    SdNote(Slot, Active ? STATUS_DEVICE_BUSY : STATUS_SUCCESS, SD_NOTE_SUSPENDED);
}

static VOID
SlotRestoreContext(PVOID PrivateExtension)
{
    MTK_SD_SLOT *Slot = PrivateExtension;
    KIRQL Irql;

    if (Slot->CrashdumpMode) {
        return;
    }
    KeAcquireSpinLock(&Slot->Lock, &Irql);
    Slot->Suspended = FALSE;
    KeReleaseSpinLock(&Slot->Lock, Irql);
    SdNote(Slot, STATUS_SUCCESS, SD_NOTE_RESUMED);
}

/* The boot slot uses SDCD when SDPORT requests a presence sample. The
 * GPIO controller's ACPI event is independent of this SDPORT callback. */
static BOOLEAN
SlotCardPresent(PVOID PrivateExtension)
{
    MTK_SD_SLOT *Slot = PrivateExtension;
    BOOLEAN Present;

    if (Slot->CrashdumpMode) {
        return TRUE; // The dump target is the card the system runs from.
    }
    KeWaitForSingleObject(&Slot->Control, Executive, KernelMode, FALSE, NULL);
    Present = SampleCardDetect(Slot);
    KeReleaseMutex(&Slot->Control, FALSE);
    return Present;
}

static BOOLEAN
SlotWriteProtected(PVOID PrivateExtension)
{
    UNREFERENCED_PARAMETER(PrivateExtension);
    /* Stock has no wp-gpios (mmc_gpio_get_ro). SDPORT obtains presence
     * from GetCardDetectState; card-side write protection is reported by R1. */
    return FALSE;
}

static VOID
SlotGetResponse(PVOID PrivateExtension, PSDPORT_COMMAND Command, PVOID Buffer)
{
    MTK_SD_SLOT *Slot = PrivateExtension;
    KIRQL Irql;
    if (Command == NULL || Buffer == NULL || Command->ResponseType == SdResponseTypeNone) {
        return;
    }
    Irql = SlotLock(Slot);
    RtlCopyMemory(Buffer, Slot->Response,
                  Command->ResponseType == SdResponseTypeR2 ? sizeof(Slot->Response) : sizeof(ULONG));
    SlotUnlock(Slot, Irql);
}

static NTSTATUS
GetSlotCount(PSD_MINIPORT Miniport, PUCHAR Count)
{
    SdMark(L"MtkSdSlots", SdBootMs());
    if (Miniport->ConfigurationInfo.BusType != SdBusTypeAcpi) {
        SdMark(L"MtkSlotInit", 7U);
        return STATUS_NOT_SUPPORTED;
    }
    *Count = 1;
    return STATUS_SUCCESS;
}

static VOID
SlotCapabilities(PVOID PrivateExtension, PSDPORT_CAPABILITIES Capabilities)
{
    UNREFERENCED_PARAMETER(PrivateExtension);
    RtlZeroMemory(Capabilities, sizeof(*Capabilities));
    Capabilities->SpecVersion = 2;
    Capabilities->MaximumOutstandingRequests = 1;
    Capabilities->MaximumBlockSize = 512;
    Capabilities->MaximumBlockCount = SD_MAX_DATA_BYTES / 512;
    Capabilities->BaseClockFrequencyKhz = MTK_SD_MAX_SOURCE_HZ / 1000;
    /* The slot builds its own chain in its common buffer. sdport sizes the
     * dump descriptor buffer from this value (MTK_SD_DUMP_TABLE_BYTES). */
    Capabilities->DmaDescriptorSize = MTK_SD_DUMP_TABLE_BYTES;
    Capabilities->AlignmentRequirement = 3;
    /* Keep tiny control transfers (CMD6 64B, ACMD51 8B, ACMD13 64B, ACMD22 4B)
     * on the private PIO bounce buffer; all 512B..1MiB disk I/O uses zero-copy
     * 36-bit Scatter-Gather DMA directly into/from caller RAM. */
    Capabilities->PioTransferMaxThreshold = 64;
    Capabilities->Flags.UsePioForRead = TRUE;
    Capabilities->Flags.UsePioForWrite = TRUE;
    Capabilities->Supported.ScatterGatherDma = 1;
    Capabilities->Supported.Address64Bit = 1;
    Capabilities->Supported.HighSpeed = 1;
    /* No SignalingVoltage18V: the slot takes the card at the voltage firmware
     * left it at (SdModeSdr104). No DDR50: sdport would clock it at 100 MHz.
     * TuningForSDR50 also keeps SDR50 from the crash dump copy, which cannot
     * tune (dumpsdport SdhostDumpOpen, 0x4da0-0x4dc8). */
    Capabilities->Supported.SDR50 = 1;
    Capabilities->Supported.SDR104 = 1;
    Capabilities->Supported.TuningForSDR50 = 1;
    Capabilities->Supported.Voltage33V = 1;
    Capabilities->Supported.AutoCmd12 = 1;
    Capabilities->Supported.SaveContext = 1;
}

/*
 * Dump mode. The private extension is the port's own zeroed copy, not part
 * of a slot extension with a miniport or device object, and the register
 * window is the live mapping of MSDC1. The slot starts with the state the
 * live driver keeps while the card is in use: bus clock and source open,
 * rails on, card present. The port then resets the host and the card and
 * identifies the card again.
 */
static NTSTATUS
DumpInitialize(MTK_SD_SLOT *Slot, PHYSICAL_ADDRESS PhysicalBase, PVOID VirtualBase, ULONG Length)
{
    if (PhysicalBase.QuadPart != MSDC1_BASE || VirtualBase == NULL || Length != MSDC1_REGISTER_BYTES) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    RtlZeroMemory(Slot, sizeof(*Slot));
    Slot->CrashdumpMode = TRUE;
    Slot->Registers = VirtualBase;
    Slot->Io = (MTK_SD_DMA_IO){Slot, ReadRegister, WriteRegister, Fence};
    Slot->Host = (MTK_SD_HOST_IO){&Slot->Io, Slot, DumpSourceClock, DumpPadSampling, Delay, NULL};
    Slot->Bounce = Slot->DumpPio;
    Slot->SourceClockHz = MTK_SD_MAX_SOURCE_HZ;
    Slot->BusWidth = 1;
    Slot->ModeLimit = SdModeHigh;
    Slot->CardPresent = TRUE;
    Slot->HostClockOpen = TRUE;
    Slot->Power.Settled = TRUE;
    ResetDataState(Slot);
    return STATUS_SUCCESS;
}

/*
 * Initialize, PASSIVE_LEVEL, Control held. Firmware can leave MSDC1 sources
 * enabled and pending in MSDC_INTEN/MSDC_INT, and the line is level
 * triggered. The ISR reads MSDC1 only while SCOP(0) holds its bus clock
 * open, and returns FALSE only when MSDC_INTEN is zero, so open the clock
 * now and mask and clear what firmware left, as msdc_init_hw does before
 * requesting the IRQ. Noted as step 0x1c (MSDC_INTEN) and 0x1d (MSDC_INT)
 * when anything was left; 0x10 when SCOP(0) failed.
 */
static void
QuiesceFirmwareInterrupts(MTK_SD_SLOT *Slot)
{
    ULONG Result = ClockOperation(Slot, 0);
    ULONG Enabled, Pending;

    if (Result != 1) {
        SdNote(Slot, 0x10, Result);
        return;
    }
    Slot->HostClockOpen = TRUE;
    /* "Disable and clear all interrupts" (mtk-mmc.c:2499-2502). */
    Enabled = ReadRegister(Slot, MSDC_INTEN);
    WriteRegister(Slot, MSDC_INTEN, 0);
    Pending = ReadRegister(Slot, MSDC_INT);
    WriteRegister(Slot, MSDC_INT, Pending);
    if (Enabled != 0 || Pending != 0) {
        SdNote(Slot, 0x1c, Enabled);
        SdNote(Slot, 0x1d, Pending);
    }
}

static NTSTATUS
SlotInitialize(PVOID PrivateExtension, PHYSICAL_ADDRESS PhysicalBase, PVOID VirtualBase,
               ULONG Length, BOOLEAN CrashdumpMode)
{
    MTK_SD_SLOT *Slot = PrivateExtension;
    PSDPORT_SLOT_EXTENSION Extension;
    PDEVICE_OBJECT Fdo;
    NTSTATUS Status;
    ULONG Refused, Step = SdInitPower;

    if (CrashdumpMode) {
        return DumpInitialize(Slot, PhysicalBase, VirtualBase, Length);
    }
    T70_TRACE_ENTRY();
    Extension = CONTAINING_RECORD(PrivateExtension, SDPORT_SLOT_EXTENSION, PrivateExtension);
    Fdo = Extension->Miniport->ConfigurationInfo.DeviceObject;
    SdMark(L"MtkSlotInit", 0x80U);
    Refused = PhysicalBase.QuadPart != MSDC1_BASE ? 2U :
              VirtualBase == NULL ? 3U : Length != MSDC1_REGISTER_BYTES ? 4U :
              Fdo == NULL ? 5U : 0U;
    if (Refused != 0) {
        SdMark(L"MtkSlotInit", Refused);
        return (NTSTATUS)T70_TRACE_RESULT(SdInitResult(SdInitResources, Refused, STATUS_DEVICE_CONFIGURATION_ERROR));
    }
    RtlZeroMemory(Slot, sizeof(*Slot));
    Slot->Registers = VirtualBase;
    Slot->Io = (MTK_SD_DMA_IO){Slot, ReadRegister, WriteRegister, Fence};
    Slot->Host = (MTK_SD_HOST_IO){&Slot->Io, Slot, SetSourceClock, ConfigurePadSampling, Delay, NULL};
    Slot->AcpiDevice = IoGetLowerDeviceObject(Fdo);
    if (Slot->AcpiDevice == NULL) {
        SdMark(L"MtkSlotInit", 6U);
        return (NTSTATUS)T70_TRACE_RESULT(SdInitResult(SdInitAcpi, 6U, STATUS_DEVICE_CONFIGURATION_ERROR));
    }
    Slot->Record.Version = 1;
    Slot->RecordWork = IoAllocateWorkItem(Fdo);
    KeInitializeSpinLock(&Slot->Lock);
    KeInitializeMutex(&Slot->Control, 0);
    KeInitializeTimer(&Slot->Timer);
    KeInitializeDpc(&Slot->Dpc, ServiceRequest, Slot);
    Slot->PollTimer = ExAllocateTimer(PollExpired, Slot, EX_TIMER_HIGH_RESOLUTION);
    Slot->BusWidth = 1;
    ResetDataState(Slot);
    Status = MtkSdPowerInitialize(&Slot->Power);
    if (Status == STATUS_SUCCESS) {
        Step = SdInitDma;
        Status = AllocateDma(Slot, Fdo);
    }
    if (Status != STATUS_SUCCESS) {
        SdMark(L"MtkSlotInit", 0x200U | (ULONG)(Status & 0xFFFF));
        SdNote(Slot, Status, 0);
        FreeRecordWork(Slot);
        ReleaseDma(Slot);
        if (Slot->PollTimer != NULL) {
            (void)ExDeleteTimer(Slot->PollTimer, TRUE, TRUE, NULL);
            Slot->PollTimer = NULL;
        }
        ObDereferenceObject(Slot->AcpiDevice);
        Slot->AcpiDevice = NULL;
        return (NTSTATUS)T70_TRACE_RESULT(SdInitResult(Step, 0, Status));
    }
    // Without the delays in EMMC_TOP the card stays at High Speed.
    Slot->TopRegisters = MmMapIoSpaceEx((PHYSICAL_ADDRESS){.QuadPart = EMMC_TOP_BASE}, EMMC_TOP_BYTES,
                                        PAGE_READWRITE | PAGE_NOCACHE);
    if (Slot->TopRegisters != NULL) {
        Slot->Host.WriteTop = WriteTop;
        Slot->ModeLimit = SdModeSdr104;
    } else {
        Slot->ModeLimit = SdModeHigh;
        SdNote(Slot, STATUS_INSUFFICIENT_RESOURCES, EMMC_TOP_BASE);
    }
    KeWaitForSingleObject(&Slot->Control, Executive, KernelMode, FALSE, NULL);
    QuiesceFirmwareInterrupts(Slot);
    OpenCardDetect(Slot, Fdo);
    SdMark(L"MtkSlotInit", 0x81U);
    Slot->CardPresent = AcpiResult(Slot, "SDCD", false, 0, 1);
    SdNote(Slot, STATUS_SUCCESS, Slot->CardPresent);
    SdMark(L"MtkSlotInit", 0x100U | (Slot->CardPresent ? 1U : 0U));
    Refused = Slot->CardPresent ? 1U : 0U;
    KeReleaseMutex(&Slot->Control, FALSE);
    return (NTSTATUS)T70_TRACE_RESULT(SdInitResult(SdInitCardDetect, Refused, STATUS_SUCCESS));
}

static VOID
Cleanup(PSD_MINIPORT Miniport)
{
    PSDPORT_SLOT_EXTENSION Extension = Miniport->SlotExtensionList[0];
    MTK_SD_SLOT *Slot;
    KIRQL Irql;
    BOOLEAN Idle;

    if (Extension == NULL) {
        return;
    }
    Slot = (MTK_SD_SLOT *)Extension->PrivateExtension;
    if (Slot->AcpiDevice == NULL) {
        return;
    }
    CloseCardDetect(Slot);
    KeWaitForSingleObject(&Slot->Control, Executive, KernelMode, FALSE, NULL);
    KeAcquireSpinLock(&Slot->Lock, &Irql);
    Slot->Busy = TRUE;
    Slot->Removing = TRUE;
    KeReleaseSpinLock(&Slot->Lock, Irql);
    Idle = Quiesce(Slot);
    if (Idle && SetCardPower(Slot, FALSE) == STATUS_SUCCESS && Slot->HostClockOpen &&
        AcpiResult(Slot, "SCOP", true, 3, 1)) {
        Slot->HostClockOpen = FALSE;
    }
    /* The OS module pin is separate from the rails. It must be closed even
     * when stopping DMA or the SD clock prevented the rail-off request. */
    if (!Slot->CrashdumpMode && Slot->Power.ModuleLocked) {
        (void)MtkSdPowerDrain(&Slot->Power);
        NotePowerClose(Slot);
    }
    KeReleaseMutex(&Slot->Control, FALSE);
    if (Slot->PollTimer != NULL) {
        /* Cancels and waits for a running expiry, which only queues the DPC. */
        (void)ExDeleteTimer(Slot->PollTimer, TRUE, TRUE, NULL);
        Slot->PollTimer = NULL;
    }
    KeRemoveQueueDpc(&Slot->Dpc);
    KeFlushQueuedDpcs();
    /* sdport completes and frees any remaining ActiveRequestList entries right
     * after Miniport->Cleanup returns, the one Quiesce dropped included.
     * A stuck bus master must retain its DMA mapping through surprise removal. */
    if (Idle) {
        ReleaseDma(Slot);
    }
    if (Slot->TopRegisters != NULL) {
        MmUnmapIoSpace(Slot->TopRegisters, EMMC_TOP_BYTES);
        Slot->TopRegisters = NULL;
    }
    SdNote(Slot, Idle, 0);
    FreeRecordWork(Slot);
    ObDereferenceObject(Slot->AcpiDevice);
    Slot->AcpiDevice = NULL;
}

static BOOLEAN
SlotInterrupt(PVOID PrivateExtension, PULONG Events, PULONG Errors,
              PBOOLEAN CardChange, PBOOLEAN SdioInterrupt, PBOOLEAN Tuning)
{
    MTK_SD_SLOT *Slot = PrivateExtension;
    ULONG Enabled;
    ULONG Pending;

    *Events = *Errors = 0;
    *CardChange = *SdioInterrupt = *Tuning = FALSE;

    /* Dump mode: dumpsdport polls this with interrupts off. Step the request
     * and report the events it waits for once it has finished; RequestDpc
     * then completes it. MSDC_INTEN stays zero. */
    if (Slot->CrashdumpMode) {
        if (Slot->DumpCompletion == NULL) {
            NTSTATUS Status = STATUS_PENDING;
            PSDPORT_REQUEST Completion = ServiceSlot(Slot, &Status);
            if (Completion == NULL) {
                return FALSE;
            }
            Slot->DumpCompletion = Completion;
            Slot->DumpStatus = Status;
        }
        *Events = Slot->DumpCompletion->RequiredEvents;
        return TRUE;
    }

    /*
     * SDPORT calls this only from its ISR for the MSDC1 line (GSIV 167,
     * level). The GPIO controller delivers card changes through an ACPI
     * notification and a separate passive worker. The slot arms only
     * SD_WAKE_SOURCES, in the phase that
     * consumes them (ArmWake). Mask the line and wake the slot DPC; leave the
     * status bits to the engines, which read and clear them there and re-arm
     * the next phase. A source this driver never arms can only be one
     * firmware left enabled: clear it as stock msdc_irq does, or the level
     * line storms. Touch MSDC1 only while SCOP(0) holds its bus clock open,
     * and never call ACPI/GPIO from here. The line can only be MSDC1's while
     * a source is enabled: Initialize masks what firmware left before the
     * port connects the interrupt (QuiesceFirmwareInterrupts), and the clock
     * closes only after Quiesce has masked them. Whatever the slot's state
     * (not ready, busy, suspended, removing), an enabled source is masked
     * and the interrupt claimed; FALSE means MSDC_INTEN reads zero.
     */
    if (!Slot->HostClockOpen) {
        return FALSE;
    }
    // Capture the arm before either MMIO read. An old ISR cannot publish
    // into a new transfer, even if the poll DPC retires this one meanwhile.
    const LONG64 Arm = ReadAcquire64(&Slot->WriteIrq);
    Enabled = ReadRegister(Slot, MSDC_INTEN);
    if (Enabled == 0) {
        return FALSE;
    }
    if (Enabled == MAXULONG) {
        /* MSDC1 does not answer reads, so nothing shows the line idle: mask
         * every source anyway and claim it. After a read that failed once
         * the mask ends the level; a dead MSDC1 ignores it. The slot DPC
         * notes the claim (SD_NOTE_INTERRUPT_UNREAD) and re-arms the phase
         * in progress, or fails it if MSDC1 stays unreadable. */
        WriteRegister(Slot, MSDC_INTEN, 0);
        (void)ReadRegister(Slot, MSDC_INTEN);
        InterlockedIncrement(&Slot->UnreadInterrupts);
        if (!Slot->Removing) {
            KeInsertQueueDpc(&Slot->Dpc, NULL, NULL);
        }
        return TRUE;
    }
    Pending = ReadRegister(Slot, MSDC_INT);
    if (Arm < 0 && (Enabled & MTK_SD_DMA_IRQ_COMPLETE) &&
        (Pending & MTK_SD_DMA_IRQ_MASK) == MTK_SD_DMA_IRQ_COMPLETE) {
        (void)InterlockedCompareExchange64(&Slot->WriteIrq, (LONG64)SlotTime(), Arm);
    }
    WriteRegister(Slot, MSDC_INTEN, 0);
    if (Pending != MAXULONG && (Pending & Enabled & ~SD_WAKE_SOURCES) != 0) {
        WriteRegister(Slot, MSDC_INT, Pending & Enabled & ~SD_WAKE_SOURCES);
    }
    // Read back so the mask reaches MSDC1 before SDPORT ends the interrupt.
    (void)ReadRegister(Slot, MSDC_INTEN);
    if ((Enabled & SD_WAKE_SOURCES) != 0 && !Slot->Removing) {
        InterlockedIncrement(&Slot->Interrupts);
        KeInsertQueueDpc(&Slot->Dpc, NULL, NULL);
    }
    return TRUE;
}

static VOID
SlotToggleEvents(PVOID PrivateExtension, ULONG EventMask, BOOLEAN Enable)
{
    UNREFERENCED_PARAMETER(PrivateExtension);
    UNREFERENCED_PARAMETER(EventMask);
    UNREFERENCED_PARAMETER(Enable);
}

static VOID
SlotClearEvents(PVOID PrivateExtension, ULONG EventMask)
{
    UNREFERENCED_PARAMETER(PrivateExtension);
    UNREFERENCED_PARAMETER(EventMask);
}

/* Dump mode: the port's deadline passed (SDPORT_EVENT_ERROR, which the
 * slot never reports). The port fails the request itself.
 * msdc_request_timeout ends the command or the data as timed out, which
 * resets the host (mtk-mmc.c:2253-2276, 1633-1643, 2144-2146). */
static VOID
DumpAbort(MTK_SD_SLOT *Slot)
{
    Slot->DumpCompletion = NULL;
    (void)Quiesce(Slot);
    ResetAfterError(Slot);
}

/*
 * The live port never calls this; it completes requests from the slot DPC.
 * In dump mode it follows an Interrupt that reported events, and completing
 * a data command's response lets the port issue its StartTransfer from
 * inside SdPortCompleteRequest.
 */
static VOID
SlotRequestDpc(PVOID PrivateExtension, PSDPORT_REQUEST Request, ULONG Events, ULONG Errors)
{
    MTK_SD_SLOT *Slot = PrivateExtension;
    PSDPORT_REQUEST Completion;

    UNREFERENCED_PARAMETER(Errors);
    if (!Slot->CrashdumpMode) {
        return;
    }
    if ((Events & SDPORT_EVENT_ERROR) != 0) {
        DumpAbort(Slot);
        return;
    }
    Completion = Slot->DumpCompletion;
    if (Completion == NULL || Completion != Request) {
        return;
    }
    Slot->DumpCompletion = NULL;
    RecordCompletion(Slot, Completion, Slot->DumpStatus, FALSE);
    CompleteRequest(Completion, Slot->DumpStatus);
}

NTSTATUS
DriverEntry(PVOID DriverObject, PVOID RegistryPath)
{
    T70_TRACE_ENTRY();
    SDPORT_INITIALIZATION_DATA Initialization = {0};

    // crashdmp loads the dump copy at HIGH_LEVEL with no driver object.
    if (DriverObject != NULL) {
        SdMark(L"MtkSdEntry", SdBootMs());
    }
    Initialization.StructureSize = sizeof(Initialization);
    Initialization.GetSlotCount = GetSlotCount;
    Initialization.GetSlotCapabilities = SlotCapabilities;
    Initialization.Interrupt = SlotInterrupt;
    Initialization.IssueRequest = SlotIssueRequest;
    Initialization.GetResponse = SlotGetResponse;
    Initialization.RequestDpc = SlotRequestDpc;
    Initialization.ToggleEvents = SlotToggleEvents;
    Initialization.ClearEvents = SlotClearEvents;
    Initialization.SaveContext = SlotSaveContext;
    Initialization.RestoreContext = SlotRestoreContext;
    Initialization.Initialize = SlotInitialize;
    Initialization.IssueBusOperation = SlotBusOperation;
    Initialization.GetCardDetectState = SlotCardPresent;
    Initialization.GetWriteProtectState = SlotWriteProtected;
    Initialization.Cleanup = Cleanup;
    Initialization.PrivateExtensionSize = sizeof(MTK_SD_SLOT);
    Initialization.CrashdumpSupported = TRUE;
    return (NTSTATUS)T70_TRACE_RESULT(SdPortInitialize(DriverObject, RegistryPath, &Initialization));
}

#undef T70_TRACE_FAILURES_ONLY
#undef T70_TRACE_DRIVER
