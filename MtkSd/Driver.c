// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <ntifs.h>
#define T70_TRACE_DRIVER "MtkSd"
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
#define SD_DMA_SEGMENT_BYTES 0xf000U
#define SD_DMA_MAX_SEGMENTS ((SD_MAX_DATA_BYTES + SD_DMA_SEGMENT_BYTES - 1U) / SD_DMA_SEGMENT_BYTES)
#define SD_COMMON_BYTES (SD_BUFFER_OFFSET + SD_MAX_DATA_BYTES)
#define SD_COMMAND_TIMEOUT_100NS 8000000ULL
/* Stock msdc_cmd_is_ready allows 20 ms. Poll from the timer DPC so the
 * SDPORT submission holds its request without stalling at DISPATCH_LEVEL. */
#define SD_COMMAND_READY_100NS 200000ULL
#define SD_DATA_TIMEOUT_100NS 50000000ULL
/* Erase: CMD32 and CMD33 (R1) give the first and last write block, CMD38
 * (R1b) erases them while the card holds DAT0 low. CMD38 argument 1 is a
 * discard, 2 a full user area logical erase. The busy bound follows Linux
 * mmc_sd_erase_timeout without an SD status register: 250 ms for a discard,
 * otherwise 250 ms per write block and at least 1 s. It is capped at 60 s,
 * the bound sdport itself gives CMD38 on an MMC card (SdhostIssueRequest). */
#define SD_ERASE_WR_BLK_START 32U
#define SD_ERASE_WR_BLK_END 33U
#define SD_ERASE 38U
#define SD_DISCARD_ARG 1U
#define SD_DISCARD_TIMEOUT_100NS 2500000ULL
#define SD_ERASE_BLOCK_TIMEOUT_100NS 2500000ULL
#define SD_ERASE_MIN_TIMEOUT_100NS 10000000ULL
#define SD_ERASE_MAX_TIMEOUT_100NS 600000000ULL
#define SD_DMA_STOP_TIMEOUT_100NS 100000ULL
#define SD_DMA_QUIESCE_TIMEOUT_US 100000U
#define SD_DMA_QUIESCE_POLL_US 100U
/* Interrupt-driven phases: MSDC1 raises the status bits the command and DMA
 * engines consume (Linux mtk-sd cmd_ints_mask/data_ints_mask), so the line
 * only wakes the slot DPC. Phases with no interrupt (R1b and write busy on
 * DAT0, DMA stop) poll every millisecond on a high-resolution timer; an
 * interrupt-driven phase keeps a slow poll in case an interrupt is lost. */
#define SD_WAKE_SOURCES (MTK_SD_COMMAND_IRQ_MASK | MTK_SD_DMA_IRQ_MASK | MSDC_AUTO_STOP_MASK)
#define SD_POLL_100NS 10000LL
#define SD_FALLBACK_100NS 100000LL
/* msdc_reset_hw: MSDC_CFG_RST and MSDC_FIFOCS_CLR clear themselves within a
 * few bus clocks. Linux polls them without a bound; the slot gives up after
 * SD_RESET_POLLS uncached reads, so a wedged MSDC1 cannot hold the processor. */
#define MSDC_CFG_RST (1U << 2)
#define SD_RESET_POLLS 10000U
#define SD_FIFO_COUNTS 0x00ff00ffU
/*
 * Block request recovery, as mainline mmc_blk_mq_rw_recovery with
 * mmc_blk_fix_state: after a command, data or timeout error on CMD17/18/24/25
 * the slot stops the DMA engine (msdc_data_xfer_done), resets MSDC1
 * (msdc_reset_hw), asks the card where it is (CMD13), ends a transfer it
 * still holds open (CMD12) and polls CMD13 until the card is back in TRAN.
 * It then sends the block command again, at most SD_DATA_RETRIES times
 * (MMC_DATA_RETRIES). CMD13 failing SD_STATUS_TRIES times in a row gets a
 * blind CMD12 as mmc_blk_fix_state sends; twice that many ends recovery.
 * The card has SD_RECOVERY_TIMEOUT_100NS to return to TRAN.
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
/* Card detect debounce, as mmc-core's default cd_debounce_delay_ms (200 ms):
 * a card that was present is declared removed only when SDCD reads absent
 * SD_CD_SAMPLES times, SD_CD_INTERVAL_MS apart. */
#define SD_CD_SAMPLES 3U
#define SD_CD_INTERVAL_MS 100U

enum {
    SdRecoveryIdle = 0,
    SdRecoveryDrain,    /* wait for the DMA engine to stop, then reset MSDC1 */
    SdRecoveryStatus,   /* CMD13: where the card is */
    SdRecoveryStop,     /* CMD12: end the transfer the card still holds open */
    SdRecoveryResend    /* the card is in TRAN: arm the data path, send again */
};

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
#define SD_MEDIA_CHECK_PENDING  0x01U
#define SD_MEDIA_LOSS_PENDING   0x02U

C_ASSERT(MTK_SD_DMA_TABLE_BYTES <= SD_BUFFER_OFFSET);
C_ASSERT(SD_DMA_MAX_SEGMENTS <= MTK_SD_DMA_MAX_DESCRIPTORS);
C_ASSERT(MTK_SD_DUMP_DESCRIPTORS <= MTK_SD_DMA_MAX_DESCRIPTORS);
C_ASSERT((SD_DUMP_PIO_BYTES & 3U) == 0);

/* Card-detect, bus-operation and command events, kept under Services\MtkSd
 * as REG_BINARY MtkSlot, so a started host without a card disk can be
 * explained from WinPE with reg query. Line is the Driver.c source line of
 * the event; Flags holds HostReady, Power.Settled, Faulted, HostClockOpen,
 * CardRemoved and Removing as bits 0 to 5. A completed command is noted
 * with its full 32-bit response (status = command index) or, on failure,
 * with its NTSTATUS. Successful block I/O, CMD12 and CMD13 only count in
 * Routine, so the ring and the write budget keep card setup and failures.
 * A card power change is noted with value 0x535000E0 + MTK_SD_POWER_EVENT,
 * plus 0x100 for power-on: 1 lease taken, 2 lease given back, 3 firmware
 * rails adopted (PRM not open), 4 power-off deferred (PRM not open), 5 the
 * adopted rails taken under a lease, 6 lease taken and given back after
 * adoption. Its status is the PRM result behind 3 and 4: 0xC0EE020D while
 * the PRM interface is closed, or STATUS_DEVICE_BUSY. */
#define SD_NOTE_SLOTS 32U
#define SD_POWER_NOTE(On, Event) (0x535000E0U + ((On) ? 0x100U : 0U) + (ULONG)(Event))
#define SD_NOTE_REQUEST_BUSY 0x53510001U
#define SD_NOTE_REQUEST_BUSY_SDC_STS 0x53510002U
#define SD_NOTE_COMMAND_WAIT 0x53510003U
/* Block request recovery: value 0x5352CCTS, status the error being
 * recovered. CC is the block command, T the times it was sent again so far,
 * S the step: 1 recovery started, 2 block command sent again, 3 recovery
 * ended without a good transfer, 4 MSDC1 did not come out of reset
 * (Faulted), 5 DMA STOP did not finish even after a reset (no command is
 * issued until the engine stops or SDPORT resets the host). */
#define SD_NOTE_RECOVERY(Step, Index) (0x53520000U | ((ULONG)(Index) << 8) | (Step))
/* Card detect that did not hold: value 0x534380NN, status SDCD's last read
 * (1, or 0xffffffff for no answer), NN the SDCD reads taken. NN 0: an
 * absent notification (0x80) whose first read already found the card. */
#define SD_NOTE_CARD_GLITCH 0x53438000U
/* The interrupt callback claimed the MSDC1 line while MSDC_INTEN read all
 * ones: value SD_NOTE_INTERRUPT_UNREAD, status the claims so far. */
#define SD_NOTE_INTERRUPT_UNREAD 0x53490001U
#define SD_BUSY_BUS_OPERATION 0x1U
#define SD_BUSY_ACTIVE_REQUEST 0x2U
#define SD_BUSY_COMMAND_ENGINE 0x4U
#define SD_BUSY_REQUIRES_RESET 0x8U
#define SD_RECORD_WRITES 128U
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
/* Block transfers since start, kept beside MtkSlot as REG_BINARY MtkSdIo at
 * most every SD_IO_RECORD_MS while transfers finish, so a slow install onto
 * the card shows how much it moved and how long that took (12-02: only
 * failures were recorded). A transfer runs from its CMD17/18/24/25 to the
 * last block; Rounds counts the per-block hand-overs to SDPORT (PIO), Passes
 * the slot DPC runs, ReadUs/WriteUs the summed transfer times. */
#define SD_IO_RECORD_MS 2000U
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
} SD_IO_RECORD;
C_ASSERT(sizeof(SD_IO_RECORD) == 16 * 4 + 16);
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
    MTK_SD_HOST_STATE SavedHost;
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
    ULONG EraseStart;   /* CMD32 argument, valid with EraseRange bit 0 */
    ULONG EraseEnd;     /* CMD33 argument, valid with EraseRange bit 1 */
    /* The response SDPORT reads (GetResponse): the last command a request
     * waited for. Recovery's own CMD13 and CMD12 leave it alone. */
    ULONG Response[4];
    /* Block request recovery (SD_DATA_RETRIES), under Lock. */
    MTK_SD_COMMAND_REQUEST BlockCommand; /* CMD17/18/24/25 as issued; Index 0 otherwise */
    ULONGLONG RecoveryDeadline;
    NTSTATUS RecoveryStatus;    /* the error recovered from, the result if recovery ends */
    UCHAR Recovery;             /* SdRecovery* step; SdRecoveryIdle when none runs */
    UCHAR RecoveryTries;        /* times BlockCommand was sent again */
    UCHAR StatusFailures;       /* CMD13 transport failures in this recovery */
    BOOLEAN RecoveryOver;       /* recovery ended; DataStatus is the transfer's result */
    BOOLEAN ResendInternal;     /* the command in flight is a re-send no request waits for */
    BOOLEAN BlindStopSent;      /* this recovery sent CMD12 without a CMD13 answer */
    BOOLEAN DrainTimedOut;      /* DMA STOP did not finish, even after a reset */
    BOOLEAN PayloadReady;       /* a write's data is in place for the engine (StartWrite) */
    BOOLEAN RcaValid;           /* Rca is the card selected with CMD7 */
    USHORT Rca;
    /* Recovery notes of one DPC pass, written once Lock is released. */
    SD_PASS_NOTES PassNotes;
    UCHAR EraseRange;
    BOOLEAN WaitDat0;
    BOOLEAN AutoStop;
    BOOLEAN AutoStopDone;
    BOOLEAN DmaDone;
    BOOLEAN HostClockOpen;
    BOOLEAN HostReady;
    BOOLEAN CardPresent;
    BOOLEAN CardRemoved;
    BOOLEAN Busy;
    BOOLEAN Faulted;
    BOOLEAN Removing;
    BOOLEAN Suspended;
    BOOLEAN ContextValid;
    BOOLEAN ResumeFailed;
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
    // Protected by Lock. Either bit makes the worker read SDCD through the
    // debounce window; an absent notification alone removes nothing.
    ULONG CardDetectPending;
    BOOLEAN CardDetectQueued;
    BOOLEAN CardDetectClosing;
    PIO_WORKITEM RecordWork;
    volatile LONG RecordState;
    volatile LONG RecordDirty;
    SD_RECORD Record;
    /* The block transfer in flight (IoActive) and the MtkSdIo totals. */
    SD_IO_RECORD IoRecord;
    volatile LONG IoDirty;
    ULONGLONG IoFlushed;
    ULONGLONG IoStart;
    ULONG IoBlocks;
    UCHAR IoIndex;
    BOOLEAN IoWrite;
    BOOLEAN IoActive;
} MTK_SD_SLOT;

static IO_WORKITEM_ROUTINE RecordWorker;

/* Request deadlines. In dump mode the interrupt time stands still and only
 * the precise time, which reads the counter, moves. */
static ULONGLONG
SlotTime(const MTK_SD_SLOT *Slot)
{
    ULONG64 Counter;
    return Slot->CrashdumpMode ? KeQueryInterruptTimePrecise(&Counter) : KeQueryInterruptTime();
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
        DbgPrintEx(DPFLTR_IHVDRIVER_ID,
                   Status == STATUS_SUCCESS ? DPFLTR_INFO_LEVEL : DPFLTR_ERROR_LEVEL,
                   "MtkSd: initialize stage %lu status 0x%08lx detail %lu\n",
                   Stage, (ULONG)Status, Detail);
    }
    return Status;
}

static ULONG
SdBootMs(void)
{
    return (ULONG)(KeQueryInterruptTime() / 10000ULL);
}

/* DISPATCH_LEVEL or lower, outside Slot->Lock: the worker writes MtkSlot
 * while it has news and write budget, and MtkSdIo when IoDue. */
static void
QueueRecord(MTK_SD_SLOT *Slot, BOOLEAN IoDue)
{
    if (Slot->RecordWork != NULL &&
        ((Slot->RecordDirty != 0 && Slot->Record.Writes < SD_RECORD_WRITES) || IoDue) &&
        InterlockedCompareExchange(&Slot->RecordState, 1, 0) == 0) {
        IoQueueWorkItem(Slot->RecordWork, RecordWorker, DelayedWorkQueue, Slot);
    }
}

/* DISPATCH_LEVEL or lower. The registry write runs later in one PASSIVE
 * system worker; the queued item holds the FDO, so the driver cannot unload
 * under it. RecordState: 0 idle, 1 queued, 2 closed by FreeRecordWork. */
static void
SdNoteAt(MTK_SD_SLOT *Slot, ULONG Line, ULONG Status, ULONG Value)
{
    ULONG Index = (ULONG)InterlockedIncrement(&Slot->Record.Count) - 1U;
    SD_NOTE *Note = &Slot->Record.Notes[Index % SD_NOTE_SLOTS];

    Note->Line = (USHORT)Line;
    Note->Present = Slot->CardPresent;
    Note->Flags = (UCHAR)((Slot->HostReady ? 1U : 0U) | (Slot->Power.Settled ? 2U : 0U) |
                          (Slot->Faulted ? 4U : 0U) | (Slot->HostClockOpen ? 8U : 0U) |
                          (Slot->CardRemoved ? 16U : 0U) | (Slot->Removing ? 32U : 0U));
    Note->Status = Status;
    Note->Value = Value;
    Note->Ms = (ULONG)(KeQueryInterruptTime() / 10000ULL);
    InterlockedExchange(&Slot->RecordDirty, 1);
    QueueRecord(Slot, FALSE);
}
#define SdNote(Slot, Status, Value) SdNoteAt((Slot), __LINE__, (ULONG)(Status), (ULONG)(Value))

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

/* DISPATCH_LEVEL or lower, outside Lock. */
static void
WritePassNotes(MTK_SD_SLOT *Slot, const SD_PASS_NOTES *Notes)
{
    for (ULONG Index = 0; Index < Notes->Count; ++Index) {
        SdNoteAt(Slot, Notes->Note[Index].Line, Notes->Note[Index].Status, Notes->Note[Index].Value);
    }
}

static VOID
RecordWorker(PDEVICE_OBJECT Device, PVOID Context)
{
    MTK_SD_SLOT *Slot = Context;
    SD_RECORD Copy;
    ULONG Round;

    UNREFERENCED_PARAMETER(Device);
    for (Round = 0; Round < 4U && Slot->Record.Writes < SD_RECORD_WRITES &&
         InterlockedExchange(&Slot->RecordDirty, 0) != 0; Round++) {
        Slot->Record.Writes++;
        RtlCopyMemory(&Copy, &Slot->Record, sizeof(Copy));
        (void)RtlWriteRegistryValue(RTL_REGISTRY_SERVICES, L"MtkSd", L"MtkSlot", REG_BINARY,
                                    &Copy, sizeof(Copy));
    }
    if (InterlockedExchange(&Slot->IoDirty, 0) != 0) {
        SD_IO_RECORD Io;
        Slot->IoRecord.Version = 2;
        Slot->IoRecord.RecordWrites++;
        Slot->IoRecord.Interrupts = (ULONG)Slot->Interrupts;
        Slot->IoRecord.PollWakes = (ULONG)Slot->PollWakes;
        Slot->IoRecord.Ms = (ULONG)(KeQueryInterruptTime() / 10000ULL);
        Slot->IoRecord.ClockKhz = Slot->CardClockHz / 1000U;
        Slot->IoRecord.BusWidth = Slot->BusWidth;
        RtlCopyMemory(&Io, &Slot->IoRecord, sizeof(Io));
        (void)RtlWriteRegistryValue(RTL_REGISTRY_SERVICES, L"MtkSd", L"MtkSdIo", REG_BINARY,
                                    &Io, sizeof(Io));
    }
    InterlockedExchange(&Slot->RecordState, 0);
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

static void
WriteRegister(void *Context, uint32_t Offset, uint32_t Value)
{
    SdPortWriteRegisterUlong(((MTK_SD_SLOT *)Context)->Registers, Offset, Value);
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
    ULONG InputBytes;
    USHORT ValueBytes;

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
    if (Config == MAXULONG) {
        SdNote(Slot, 0x11, Config);
        SdNote(Slot, 0x12, Dma);
        return false;
    }
    /* A DMA still active (MSDC_DMA_CFG_STS) is stopped by the reset below,
     * as msdc_reset_hw does; it is recorded, not refused. */
    if ((Dma & 1U) != 0) {
        SdNote(Slot, 0x12, Dma);
    }
    WriteRegister(Slot, MSDC_INTEN, 0);
    WriteRegister(Slot, MSDC_CFG, Config & ~MSDC_CARD_CLOCK);
    Fence(Slot);
    Config = ReadRegister(Slot, MSDC_CFG);
    if ((Config & MSDC_CARD_CLOCK) != 0) {
        SdNote(Slot, 0x13, Config);
        return false;
    }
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
        SdNote(Slot, 0x1b, Slot->SourceClockHz / 1000U);
    }
    if (!MtkSdResetHostStep(&Slot->Host, &Step)) {
        SdNote(Slot, 0x18, Step);
        SdNote(Slot, 0x16, ReadRegister(Slot, MSDC_CFG));
        SdNote(Slot, 0x17, ReadRegister(Slot, MSDC_PS));
        return false;
    }
    Slot->Command = (MTK_SD_COMMAND){0};
    Slot->EraseRange = 0;
    Slot->CardClockHz = 0;
    Slot->BusWidth = 1;
    // A full reset clears a removal only once SDCD has reported the card again.
    Slot->CardRemoved = !Slot->CardPresent;
    Slot->HostReady = TRUE;
    return true;
}

/*
 * msdc_reset_hw, under Lock or in dump mode, MMIO only: reset the MSDC1 core
 * and its FIFO and clear the interrupt status. Clocks, bus width, timing,
 * pads and the DMA descriptor address survive it. Callers stop a data path
 * through MtkSdUpdateDma first, so the DMA phase follows the engine. A
 * command in flight is abandoned. It fails only when MSDC1 does not answer,
 * which takes a host reset from SDPORT (ResetController).
 */
static bool
ResetHw(MTK_SD_SLOT *Slot)
{
    ULONG Value;
    ULONG Polls;

    Slot->Command = (MTK_SD_COMMAND){0};
    if (!Slot->HostClockOpen) {
        return false;
    }
    Value = ReadRegister(Slot, MSDC_CFG);
    if (Value == MAXULONG) {
        return false;
    }
    WriteRegister(Slot, MSDC_CFG, Value | MSDC_CFG_RST);
    for (Polls = 0; (ReadRegister(Slot, MSDC_CFG) & MSDC_CFG_RST) != 0; ++Polls) {
        if (Polls >= SD_RESET_POLLS) {
            return false;
        }
    }
    Value = ReadRegister(Slot, MTK_SD_FIFO_STATUS);
    if (Value == MAXULONG) {
        return false;
    }
    WriteRegister(Slot, MTK_SD_FIFO_STATUS, Value | MTK_SD_FIFO_CLEAR);
    for (Polls = 0; (ReadRegister(Slot, MTK_SD_FIFO_STATUS) & MTK_SD_FIFO_CLEAR) != 0; ++Polls) {
        if (Polls >= SD_RESET_POLLS) {
            return false;
        }
    }
    Value = ReadRegister(Slot, MSDC_INT);
    if (Value == MAXULONG) {
        return false;
    }
    WriteRegister(Slot, MSDC_INT, Value);
    return true;
}

/* After an error MSDC1 itself reported (command or data CRC or timeout, an
 * unreadable register): reset it as msdc_cmd_done and msdc_request_done do.
 * Only an MSDC1 that does not come out of reset stops the slot until SDPORT
 * resets the host or powers the card again (Faulted). */
static void
ResetAfterError(MTK_SD_SLOT *Slot)
{
    if (!ResetHw(Slot)) {
        Slot->Faulted = TRUE;
    }
}

/* A failure MSDC1 reported, as opposed to card status (R1), removal or a
 * cancel. */
static BOOLEAN
TransportError(NTSTATUS Status)
{
    return Status == STATUS_IO_TIMEOUT || Status == STATUS_CRC_ERROR || Status == STATUS_IO_DEVICE_ERROR;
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

static bool
SetCardClock(MTK_SD_SLOT *Slot, uint32_t RequestedHz)
{
    uint32_t SourceHz = Slot->SourceClockHz != 0 ? Slot->SourceClockHz : MTK_SD_SOURCE_HZ;
    return MtkSdSetCardClockWithSource(&Slot->Host, SourceHz, RequestedHz, &Slot->CardClockHz);
}

static void
ResetDataState(MTK_SD_SLOT *Slot)
{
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
    Slot->Recovery = SdRecoveryIdle;
    Slot->RecoveryTries = 0;
    Slot->StatusFailures = 0;
    Slot->RecoveryOver = FALSE;
    Slot->ResendInternal = FALSE;
    Slot->BlindStopSent = FALSE;
    Slot->DrainTimedOut = FALSE;
    Slot->PayloadReady = FALSE;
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
    ULONG Events;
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
    Events = ReadRegister(Slot, MSDC_INT);
    if (Events == MAXULONG) {
        return MtkSdDmaUnavailable;
    }
    WriteRegister(Slot, MSDC_INT, Events & MSDC_AUTO_STOP_MASK);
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
    const ULONGLONG DataAddress = (ULONGLONG)Slot->LogicalAddress.QuadPart + SD_BUFFER_OFFSET;
    ULONG SegmentCount = 0;
    ULONG Offset = 0;
    ULONG Events;

    Events = ReadRegister(Slot, MSDC_INT);
    if (Events == MAXULONG) {
        return MtkSdDmaUnavailable;
    }
    WriteRegister(Slot, MSDC_INT, Events & MSDC_AUTO_STOP_MASK);
    while (Offset < Length && SegmentCount < SD_DMA_MAX_SEGMENTS) {
        ULONG Chunk = min(Length - Offset, SD_DMA_SEGMENT_BYTES);
        Slot->SgSegments[SegmentCount++] = (MTK_SD_DMA_SEGMENT){DataAddress + Offset, Chunk};
        Offset += Chunk;
    }
    if (Offset != Length || SegmentCount == 0) {
        return MtkSdDmaInvalid;
    }
    MTK_SD_DMA_RESULT Result = MtkSdArmDma(
        &Slot->Dma, &Slot->Io, Slot->CommonBuffer, SD_BUFFER_OFFSET,
        (ULONGLONG)Slot->LogicalAddress.QuadPart, Slot->SgSegments, SegmentCount, Length);
    if (Result == MtkSdDmaReady) {
        ResetDataState(Slot);
        Slot->AutoStop = AutoStop;
        Slot->DataBytes = Length;
        Slot->SgCount = SegmentCount;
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
    ULONG Events;

    Events = ReadRegister(Slot, MSDC_INT);
    if (Events == MAXULONG) {
        return MtkSdDmaUnavailable;
    }
    WriteRegister(Slot, MSDC_INT, Events & MSDC_AUTO_STOP_MASK);
    Result = MtkSdArmDma(&Slot->Dma, &Slot->Io, Slot->CommonBuffer, SD_BUFFER_OFFSET,
                         (ULONGLONG)Slot->LogicalAddress.QuadPart, Slot->SgSegments,
                         Slot->SgCount, Slot->DataBytes);
    if (Result == MtkSdDmaReady) {
        Slot->DataStatus = STATUS_PENDING;
        Slot->DrainDeadline = 0;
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
    case MtkSdCommandRemoved: return STATUS_NO_MEDIA_IN_DEVICE;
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
    case MtkSdDmaRemoved: return STATUS_NO_MEDIA_IN_DEVICE;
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

static void
ServiceData(MTK_SD_SLOT *Slot, MTK_SD_DMA_STOP Stop)
{
    MTK_SD_DMA_RESULT Result;

    if (Slot->DataBytes == 0) {
        return;
    }
    if (Stop == MtkSdDmaKeepRunning && Slot->DataStatus == STATUS_PENDING &&
        Slot->AutoStop) {
        ULONG Events = ReadRegister(Slot, MSDC_INT);
        if (Events == MAXULONG) {
            Slot->DataStatus = STATUS_IO_DEVICE_ERROR;
        } else {
            WriteRegister(Slot, MSDC_INT, Events & MSDC_AUTO_STOP_MASK);
            if ((Events & MSDC_AUTO_STOP_TIMEOUT) != 0) {
                Slot->DataStatus = STATUS_IO_TIMEOUT;
            } else if ((Events & MSDC_AUTO_STOP_CRC) != 0) {
                Slot->DataStatus = STATUS_CRC_ERROR;
            } else if ((Events & MSDC_AUTO_STOP_OK) != 0) {
                if ((ReadRegister(Slot, SDC_ACMD_RESP) & SD_R1_CMD_ERRORS_EXCL_OOR) != 0) {
                    Slot->DataStatus = STATUS_DEVICE_DATA_ERROR;
                } else {
                    Slot->AutoStopDone = TRUE;
                }
            }
        }
    }
    if (!Slot->DmaDone && Slot->Fifo) {
        ServiceFifo(Slot, Stop);
    } else if (!Slot->DmaDone) {
        Result = MtkSdUpdateDma(&Slot->Dma, 0, Slot->DataStatus == STATUS_PENDING ? Stop : MtkSdDmaCancel);
        if (Result != MtkSdDmaPending && Result != MtkSdDmaReady) {
            Slot->DmaDone = TRUE;
            if (Result != MtkSdDmaComplete && Slot->DataStatus == STATUS_PENDING) {
                Slot->DataStatus = DataStatus(Result);
            }
        }
    }
    if (Stop != MtkSdDmaKeepRunning &&
        (Slot->DataStatus == STATUS_PENDING || Stop == MtkSdDmaMediaRemoved)) {
        Slot->DataStatus = Stop == MtkSdDmaDeadline ? STATUS_IO_TIMEOUT :
                           Stop == MtkSdDmaMediaRemoved ? STATUS_NO_MEDIA_IN_DEVICE : STATUS_CANCELLED;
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
                Slot->DataStatus = STATUS_SUCCESS;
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
    const MTK_SD_DMA_STOP Stop = SlotTime(Slot) >= Slot->Deadline ?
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
    if (Slot->Fifo) {
        Slot->FifoStarted = TRUE; // ServiceFifo feeds TXDATA from Bounce.
        return;
    }
    // For SdTransferMethodSgDma, sdport BuildScatterGatherList already flushed
    // caller RAM; the DMA START barrier publishes the descriptors.
    if (MtkSdStartDma(&Slot->Dma) != MtkSdDmaPending) {
        Slot->DataStatus = STATUS_IO_DEVICE_ERROR;
        ServiceData(Slot, MtkSdDmaCancel);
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
        !Slot->HostClockOpen) {
        return 0;
    }
    if (Slot->Command.Phase == MtkSdCommandResponse) {
        Sources |= MTK_SD_COMMAND_IRQ_MASK;
    }
    if (Slot->Command.Phase == MtkSdCommandIdle && Slot->DataBytes != 0 &&
        Slot->DataStatus == STATUS_PENDING && Slot->Dma.Phase == MtkSdDmaRunning) {
        Sources |= MTK_SD_DMA_IRQ_MASK;
        if (Slot->AutoStop && !Slot->AutoStopDone) {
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
    const LONGLONG Due = Sources != 0 ? SD_FALLBACK_100NS : SD_POLL_100NS;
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
    }
    KeCancelTimer(&Slot->Timer);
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

/* How long CMD38 may keep DAT0 low (see SD_ERASE). The write blocks are the
 * CMD32..CMD33 range the slot saw last; without one, a single block. */
static ULONGLONG
EraseTimeout(const MTK_SD_SLOT *Slot, ULONG Argument)
{
    ULONGLONG Blocks = 1;
    ULONGLONG Timeout;

    if (Argument == SD_DISCARD_ARG) {
        return SD_DISCARD_TIMEOUT_100NS;
    }
    if (Slot->EraseRange == 3 && Slot->EraseEnd >= Slot->EraseStart) {
        Blocks = (ULONGLONG)Slot->EraseEnd - Slot->EraseStart + 1;
    }
    Timeout = Blocks * SD_ERASE_BLOCK_TIMEOUT_100NS;
    return Timeout < SD_ERASE_MIN_TIMEOUT_100NS ? SD_ERASE_MIN_TIMEOUT_100NS :
           Timeout > SD_ERASE_MAX_TIMEOUT_100NS ? SD_ERASE_MAX_TIMEOUT_100NS : Timeout;
}

/* Under Slot->Lock when an erase command has finished. The card reports
 * write protection in R1 (WP_VIOLATION, WP_ERASE_SKIP) and an out of range
 * or out of sequence erase in the other error bits. */
static NTSTATUS
FinishErase(MTK_SD_SLOT *Slot, const SDPORT_COMMAND *Command, NTSTATUS Status)
{
    const ULONG Response = Slot->Response[0];

    if (Status == STATUS_SUCCESS) {
        if ((Response & (SD_R1_WP_VIOLATION | SD_R1_WP_ERASE_SKIP)) != 0) {
            Status = STATUS_MEDIA_WRITE_PROTECTED;
        } else if ((Response & SD_R1_ERRORS) != 0) {
            Status = STATUS_DEVICE_DATA_ERROR;
        }
    }
    if (Command->Index == SD_ERASE_WR_BLK_START) {
        Slot->EraseStart = Command->Argument;
        Slot->EraseRange = Status == STATUS_SUCCESS ? 1U : 0U;
    } else if (Command->Index == SD_ERASE_WR_BLK_END && Status == STATUS_SUCCESS &&
               (Slot->EraseRange & 1U) != 0) {
        Slot->EraseEnd = Command->Argument;
        Slot->EraseRange = 3;
    } else {
        // CMD38 ends the sequence; a failed CMD33 leaves no usable range.
        Slot->EraseRange = 0;
    }
    return Status;
}

/* DISPATCH_LEVEL or lower, outside Slot->Lock (SDPORT runs one request at a
 * time): a block transfer ends with its last block or with any failure; the
 * command's own success only starts the data. */
static void
RecordTransfer(MTK_SD_SLOT *Slot, const SDPORT_REQUEST *Request, NTSTATUS Status)
{
    SD_IO_RECORD *R = &Slot->IoRecord;
    ULONGLONG Now, Us;

    if (!Slot->IoActive || Request->Type == SdRequestTypeCommandNoTransfer) {
        return;
    }
    if (Request->Type == SdRequestTypeStartTransfer) {
        R->Rounds++;
        if (Status == STATUS_MORE_PROCESSING_REQUIRED) {
            return;
        }
    } else if (Status == STATUS_SUCCESS) {
        return;
    }
    Now = KeQueryInterruptTime();
    Us = Now >= Slot->IoStart ? (Now - Slot->IoStart) / 10ULL : 0;
    if (Slot->IoWrite) {
        R->WriteCommands++; R->WriteBlocks += Slot->IoBlocks; R->WriteUs += Us;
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
    InterlockedExchange(&Slot->IoDirty, 1);
    if (!Slot->IoFlushed || Now < Slot->IoFlushed || Now - Slot->IoFlushed >= SD_IO_RECORD_MS * 10000ULL) {
        Slot->IoFlushed = Now;
        QueueRecord(Slot, TRUE);
    }
}

/* DISPATCH_LEVEL or lower, outside Slot->Lock, before the request completes. */
static void
RecordCompletion(MTK_SD_SLOT *Slot, const SDPORT_REQUEST *Request, NTSTATUS Status)
{
    const ULONG Index = Request->Command.Index;
    const ULONG Response = Slot->Response[0];

    RecordTransfer(Slot, Request, Status);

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
        SdNote(Slot, Index, Response); // success: status = CMD index, value = full response
    } else {
        SdNote(Slot, Status, (Index << 24) | (Response & 0xffffffU));
    }
}

/* STATUS_RETRY is internal: the MSDC bus was busy before issuing the command. */
static NTSTATUS IssueCommand(MTK_SD_SLOT *Slot, PSDPORT_REQUEST Request);

static ULONGLONG
BusWaitTime(void)
{
    ULONG64 Counter;
    return KeQueryInterruptTimePrecise(&Counter);
}

/* Under Lock, when a command a request waited for has finished: keep its
 * response for GetResponse, and follow the card's address as SDPORT selects
 * it. CMD3 (R6) gives the card a new RCA, CMD7 with an RCA selects it, and
 * CMD7 0, CMD0 and CMD15 leave no card selected. */
static void
FinishRequestCommand(MTK_SD_SLOT *Slot, const SDPORT_COMMAND *Command, NTSTATUS Status)
{
    RtlCopyMemory(Slot->Response, Slot->Command.ResponseWords, sizeof(Slot->Response));
    if (Command->Class == SdCommandClassApp) {
        return;
    }
    switch (Command->Index) {
    case 0:
    case 15:
        Slot->RcaValid = FALSE;
        break;
    case 3:
        if (Status == STATUS_SUCCESS) {
            Slot->Rca = (USHORT)(Slot->Command.ResponseWords[0] >> 16);
        }
        Slot->RcaValid = FALSE;
        break;
    case 7:
        Slot->RcaValid = Status == STATUS_SUCCESS && (Command->Argument >> 16) != 0;
        if (Slot->RcaValid) {
            Slot->Rca = (USHORT)(Command->Argument >> 16);
        }
        break;
    default:
        break;
    }
}

/* Whether a failed block transfer is recovered (see SD_DATA_RETRIES): the
 * live slot's CMD17/18/24/25 that the slot itself stops (single block, or
 * multi-block with auto CMD12; SDPORT sends CMD12 after any other), on the
 * card selected with a known RCA, after an error MSDC1 reported. A write's
 * command is sent again while SDPORT still waits for its response; its data
 * only once StartWrite has put the payload in place. */
static BOOLEAN
CanRecover(const MTK_SD_SLOT *Slot, NTSTATUS Status)
{
    const ULONG Index = Slot->BlockCommand.Index;

    return TransportError(Status) && !Slot->CrashdumpMode && !Slot->RecoveryOver &&
           !Slot->DrainTimedOut && !Slot->Fifo && Slot->RcaValid && Slot->DataBytes != 0 &&
           Slot->SgCount != 0 && Slot->CardPresent && !Slot->CardRemoved &&
           (Index == 17 || Index == 18 || Index == 24 || Index == 25) &&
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
    Slot->ResendInternal = FALSE;
    Slot->DataStatus = STATUS_PENDING;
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
    Command.Argument = Index == 13 ? (ULONG)Slot->Rca << 16 : 0;
    Command.Response = Index == 12 ? MtkSdResponseBusy : MtkSdResponseShort;
    return MtkSdIssueCommand(&Slot->Command, &Slot->Io, &Command);
}

/*
 * One step of block request recovery, under Lock. The steps follow
 * mmc_blk_mq_rw_recovery: stop the DMA engine and reset MSDC1, CMD13 (twice
 * before a blind CMD12, as mmc_blk_fix_state), CMD12 while the card is in
 * DATA or RCV, CMD13 again until it is in TRAN and ready for data, then the
 * block command again. A step that waits for the card returns; the slot DPC
 * comes back on the command interrupt or the next 1 ms poll. A card in any
 * other state has lost its setup; identifying it again is SDPORT's.
 */
static void
ServiceRecovery(MTK_SD_SLOT *Slot, ULONGLONG Now)
{
    const BOOLEAN Removed = Slot->CardRemoved || !Slot->CardPresent;
    MTK_SD_COMMAND_RESULT Result;
    ULONG Response;

    if (Removed) {
        (void)MtkSdUpdateCommand(&Slot->Command, 0, MtkSdDmaMediaRemoved);
        Slot->RecoveryStatus = STATUS_NO_MEDIA_IN_DEVICE;
        Slot->Recovery = SdRecoveryDrain;
    }
    for (;;) {
        switch (Slot->Recovery) {
        case SdRecoveryDrain:
            if (Slot->Dma.Phase != MtkSdDmaIdle) {
                (void)MtkSdUpdateDma(&Slot->Dma, 0, MtkSdDmaCancel);
            }
            if (Slot->Dma.Phase != MtkSdDmaIdle && Now < Slot->RecoveryDeadline) {
                return;
            }
            if (Slot->Dma.Phase != MtkSdDmaIdle) {
                /* STOP did not finish: msdc_data_xfer_done resets MSDC1. */
                (void)ResetHw(Slot);
                (void)MtkSdUpdateDma(&Slot->Dma, 0, MtkSdDmaCancel);
            }
            if (Slot->Dma.Phase != MtkSdDmaIdle) {
                Slot->DrainTimedOut = TRUE;
                EndRecovery(Slot, Slot->RecoveryStatus, 5);
                return;
            }
            if (!ResetHw(Slot)) {
                Slot->Faulted = TRUE;
                EndRecovery(Slot, Slot->RecoveryStatus, 4);
                return;
            }
            if (Removed) {
                EndRecovery(Slot, STATUS_NO_MEDIA_IN_DEVICE, 3);
                return;
            }
            Slot->Recovery = SdRecoveryStatus;
            Slot->RecoveryDeadline = Now + SD_RECOVERY_TIMEOUT_100NS;
            break;
        case SdRecoveryStatus:
        case SdRecoveryStop:
            if (Slot->Command.Phase == MtkSdCommandIdle) {
                if (Now >= Slot->RecoveryDeadline) {
                    EndRecovery(Slot, Slot->RecoveryStatus, 3);
                    return;
                }
                Result = IssueRecoveryCommand(Slot, Slot->Recovery == SdRecoveryStop ? 12 : 13);
                if (Result != MtkSdCommandPending && Result != MtkSdCommandBusBusy && !ResetHw(Slot)) {
                    Slot->Faulted = TRUE;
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
            if (Result != MtkSdCommandComplete && !ResetHw(Slot)) {
                Slot->Faulted = TRUE;
                EndRecovery(Slot, Slot->RecoveryStatus, 4);
                return;
            }
            if (Slot->Recovery == SdRecoveryStop) {
                // Whatever CMD12 got, CMD13 says where the card went.
                Slot->Recovery = SdRecoveryStatus;
                break;
            }
            if (Result != MtkSdCommandComplete) {
                if (++Slot->StatusFailures >= 2U * SD_STATUS_TRIES) {
                    EndRecovery(Slot, Slot->RecoveryStatus, 3);
                    return;
                }
                if (Slot->StatusFailures >= SD_STATUS_TRIES && !Slot->BlindStopSent) {
                    Slot->BlindStopSent = TRUE;
                    Slot->Recovery = SdRecoveryStop;
                    break;
                }
                return;
            }
            Slot->StatusFailures = 0;
            switch (SD_R1_STATE(Response)) {
            case SD_STATE_TRAN:
                if ((Response & SD_R1_READY_FOR_DATA) == 0) {
                    return;
                }
                Slot->Recovery = SdRecoveryResend;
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
        case SdRecoveryResend:
            if (Slot->RecoveryTries >= SD_DATA_RETRIES) {
                EndRecovery(Slot, Slot->RecoveryStatus, 3);
                return;
            }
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
            Slot->Recovery = SdRecoveryIdle;
            Slot->ResendInternal = Slot->ActiveRequest == NULL ||
                                   Slot->ActiveRequest->Type == SdRequestTypeStartTransfer;
            Slot->Deadline = Now + SD_COMMAND_TIMEOUT_100NS;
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

    Slot->IoRecord.Passes++;
    if (Slot->Busy || Slot->Removing) {
        goto Exit;
    }
    if (Slot->Suspended || Slot->ResumeFailed) {
        Slot->WaitingForBus = FALSE;
        Slot->Recovery = SdRecoveryIdle;
        (void)MtkSdUpdateCommand(&Slot->Command, 0, MtkSdDmaCancel);
        /* The engine may still write the caller's pages: an SG request waits
         * for STOP, then for a reset of MSDC1, then for SDPORT's request
         * timeout and host reset. */
        if (Slot->Dma.Phase != MtkSdDmaIdle && Slot->HostClockOpen &&
            Slot->DataTransferMethod == SdTransferMethodSgDma && Slot->ActiveRequest != NULL) {
            (void)MtkSdUpdateDma(&Slot->Dma, 0, MtkSdDmaCancel);
            Now = SlotTime(Slot);
            if (Slot->Dma.Phase != MtkSdDmaIdle && !Slot->DrainTimedOut) {
                if (Slot->DrainDeadline == 0) {
                    Slot->DrainDeadline = Now + SD_DMA_STOP_TIMEOUT_100NS;
                } else if (Now >= Slot->DrainDeadline) {
                    (void)ResetHw(Slot);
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
        Completion = Slot->ActiveRequest;
        Slot->ActiveRequest = NULL;
        Status = Slot->CardRemoved ? STATUS_NO_MEDIA_IN_DEVICE : STATUS_DEVICE_POWER_FAILURE;
        ResetDataState(Slot);
        goto Exit;
    }
    Now = SlotTime(Slot);
    if (Slot->WaitingForBus) {
        if (Slot->CardRemoved || !Slot->CardPresent) {
            Status = STATUS_NO_MEDIA_IN_DEVICE;
        } else if (BusWaitTime() >= Slot->Deadline) {
            // msdc_cmd_is_ready: a bus that stays busy is reset (CMDTMO).
            ResetAfterError(Slot);
            Status = STATUS_IO_TIMEOUT;
        } else {
            Status = IssueCommand(Slot, Slot->ActiveRequest);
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
        Completion = Slot->ActiveRequest;
        Slot->ActiveRequest = NULL;
        goto Exit;
    }
    if (Slot->Recovery != SdRecoveryIdle) {
        ServiceRecovery(Slot, Now);
        if (Slot->Recovery != SdRecoveryIdle || Slot->Command.Phase != MtkSdCommandIdle) {
            goto Arm;
        }
    }
    Stop = Slot->CardRemoved || !Slot->CardPresent ? MtkSdDmaMediaRemoved :
           Now >= Slot->Deadline &&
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
                    Slot->Deadline = Now + SD_DATA_TIMEOUT_100NS;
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
                    Completion = Slot->ActiveRequest;
                    Slot->ActiveRequest = NULL;
                    if (Completion != NULL) {
                        FinishRequestCommand(Slot, &Completion->Command, Status);
                        if (Slot->DataBytes == 0 && IsEraseCommand(&Completion->Command)) {
                            Status = FinishErase(Slot, &Completion->Command, Status);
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

    if (Slot->Command.Phase == MtkSdCommandIdle && Slot->DataBytes != 0) {
        ServiceData(Slot, Stop);
        if (Slot->Dma.Phase == MtkSdDmaDraining && !Slot->DrainTimedOut) {
            if (Slot->DrainDeadline == 0) {
                Slot->DrainDeadline = Now + SD_DMA_STOP_TIMEOUT_100NS;
            } else if (Now >= Slot->DrainDeadline) {
                /* STOP did not finish (msdc_data_xfer_done): the transfer
                 * fails, MSDC1 is reset and the engine looked at once more. */
                if (Slot->DataStatus == STATUS_PENDING) {
                    Slot->DataStatus = STATUS_IO_TIMEOUT;
                }
                (void)ResetHw(Slot);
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
            Completion = Slot->ActiveRequest;
            Slot->ActiveRequest = NULL;
            Status = Slot->DataStatus;
            if (Status == STATUS_SUCCESS) {
                if (Slot->DataTransferMethod == SdTransferMethodSgDma) {
                    Completion->Command.BlockCount = 0;
                } else if (Slot->DataDirection == SdTransferDirectionWrite) {
                    Completion->Command.DataBuffer += Slot->DataBytes - Slot->DataBlockSize;
                    Completion->Command.BlockCount = 0;
                } else {
                    Status = CopyReadBlock(Slot, &Completion->Command);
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
    Notes = TakePassNotes(Slot);
    // The ISR only counts claims it could not read MSDC1 for; note them here.
    Unread = (ULONG)Slot->UnreadInterrupts;
    NoteUnread = Unread != Slot->UnreadNoted;
    Slot->UnreadNoted = Unread;
    KeReleaseSpinLockFromDpcLevel(&Slot->Lock);
    WritePassNotes(Slot, &Notes);
    if (NoteUnread) {
        SdNote(Slot, Unread, SD_NOTE_INTERRUPT_UNREAD);
    }
    if (Completion != NULL) {
        RecordCompletion(Slot, Completion, Status);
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
    if (Slot->Faulted || !Slot->HostReady || !Slot->HostClockOpen || !Slot->Power.Settled ||
        Slot->CardClockHz == 0 || Slot->DataBytes != 0 ||
        Slot->Dma.Phase != MtkSdDmaIdle) {
        return STATUS_DEVICE_NOT_READY;
    }
    if (IsRestrictedCommand(Input)) {
        return STATUS_NOT_SUPPORTED;
    }
    // msdc_start_command: data left in the FIFO is reset away first.
    FifoStatus = ReadRegister(Slot, MTK_SD_FIFO_STATUS);
    if (FifoStatus != MAXULONG && (FifoStatus & SD_FIFO_COUNTS) != 0 && !ResetHw(Slot)) {
        Slot->Faulted = TRUE;
        return STATUS_DEVICE_NOT_READY;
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
    Command.Argument = Input->Argument;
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
        if (!MtkSdSetDataTimeout(&Slot->Host, Slot->CardClockHz,
                                 BlockWrite ? MTK_SD_WRITE_TIMEOUT_NS : MTK_SD_READ_TIMEOUT_NS, 0)) {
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
    if (Length != 0 && (Input->Index == 17 || Input->Index == 18 || Input->Index == 24 || Input->Index == 25)) {
        if (Input->Class != SdCommandClassApp) {
            Slot->BlockCommand = Command;
        }
        Slot->IoActive = TRUE;
        Slot->IoStart = SlotTime(Slot);
        Slot->IoBlocks = Length / 512U;
        Slot->IoIndex = (UCHAR)Input->Index;
        Slot->IoWrite = BlockWrite;
    }
    /* CMD38 (R1b) stays in MtkSdCommandCardBusy, polling DAT0 (MSDC_PS bit 16)
     * every millisecond, as Linux polls msdc_card_busy after an R1b erase. */
    Slot->Deadline = SlotTime(Slot) +
                     (Input->Index == SD_ERASE && IsEraseCommand(Input) ?
                      EraseTimeout(Slot, Input->Argument) : SD_COMMAND_TIMEOUT_100NS);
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
    ULONG DeferredIndex = 0;

    if (Request == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (!Slot->CrashdumpMode) {
        KeAcquireSpinLockAtDpcLevel(&Slot->Lock);
    }
    if (Slot->Removing || !Slot->CardPresent) {
        Status = STATUS_NO_MEDIA_IN_DEVICE;
    } else if (Slot->Suspended || Slot->ResumeFailed || Slot->CardRemoved) {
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
            if (Slot->DataDirection == SdTransferDirectionWrite &&
                (Slot->Fifo ? !Slot->FifoStarted : Slot->Dma.Phase == MtkSdDmaArmed)) {
                StartWrite(Slot, Input);
            }
            Status = STATUS_PENDING;
        }
    } else {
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
        Slot->Deadline = BusWaitTime() + SD_COMMAND_READY_100NS;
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
        } else if (Request->Type == SdRequestTypeStartTransfer && Slot->DataStatus != STATUS_PENDING) {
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

/* The port serializes bus operations, but the timer DPC can still be active. */
static bool
Quiesce(MTK_SD_SLOT *Slot, PSDPORT_REQUEST *Aborted)
{
    KIRQL Irql;
    ULONG ElapsedUs;

    Irql = SlotLock(Slot);
    *Aborted = Slot->ActiveRequest;
    Slot->ActiveRequest = NULL;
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
    for (ElapsedUs = 0; ElapsedUs < SD_DMA_QUIESCE_TIMEOUT_US;
         ElapsedUs += SD_DMA_QUIESCE_POLL_US) {
        Irql = SlotLock(Slot);
        MtkSdUpdateDma(&Slot->Dma, 0, MtkSdDmaCancel);
        if (Slot->Dma.Phase == MtkSdDmaIdle) {
            ResetDataState(Slot);
            SlotUnlock(Slot, Irql);
            return true;
        }
        SlotUnlock(Slot, Irql);
        SdPortWait(SD_DMA_QUIESCE_POLL_US);
    }
    return false;
}

/* Lock held. A confirmed removal invalidates any retained card context and
 * fails the request in flight; a bus reset clears CardRemoved once SDCD
 * reports a card again. */
static void
ObserveCardPresenceLocked(MTK_SD_SLOT *Slot, BOOLEAN Present)
{
    if (!Present && Slot->CardPresent) {
        Slot->CardRemoved = TRUE;
        if (Slot->ContextValid) {
            Slot->ContextValid = FALSE;
            Slot->ResumeFailed = TRUE;
        }
        if (Slot->ActiveRequest != NULL || Slot->DataBytes != 0) {
            KeInsertQueueDpc(&Slot->Dpc, NULL, NULL);
        }
    }
    Slot->CardPresent = Present;
}

/* PASSIVE or APC level. SDCD: 1 present, 0 absent; any other value, or no
 * answer, is unknown. A removing device reads as absent. */
static BOOLEAN
ReadCardDetect(MTK_SD_SLOT *Slot, ULONGLONG *State)
{
    *State = 0;
    return Slot->Removing || (AcpiInteger(Slot, "SDCD", false, 0, State) && *State <= 1);
}

static VOID
CardDetectDelay(ULONG Milliseconds)
{
    LARGE_INTEGER Interval;

    Interval.QuadPart = -(LONGLONG)Milliseconds * 10000LL;
    (void)KeDelayExecutionThread(KernelMode, FALSE, &Interval);
}

/*
 * The caller holds Control at PASSIVE or APC level. SDCD reads the stock
 * GPIO7 input independently of the MSDC1 clock. Resets also sample it for
 * firmware and Windows images that do not deliver ACPI notifications.
 * The card is the boot disk, so a read that finds it gone is believed only
 * when the reads after it, SD_CD_SAMPLES in all SD_CD_INTERVAL_MS apart,
 * agree: the mmc core waits out the slot's debounce (mmc_gpio_cd_irqt) and
 * removes a card only once it no longer answers (_mmc_detect_card_removed).
 * A read that finds the card, or gets no answer, ends the removal.
 */
static BOOLEAN
SampleCardDetectReads(MTK_SD_SLOT *Slot, ULONG *ReadsTaken)
{
    ULONGLONG State;
    BOOLEAN Present, Known, Held = FALSE;
    ULONG Reads = 1;
    KIRQL Irql;

    Known = ReadCardDetect(Slot, &State);
    if (Known && State == 0 && !Slot->Removing) {
        KeAcquireSpinLock(&Slot->Lock, &Irql);
        Held = Slot->CardPresent;
        KeReleaseSpinLock(&Slot->Lock, Irql);
        while (Held && Known && State == 0 && Reads < SD_CD_SAMPLES) {
            CardDetectDelay(SD_CD_INTERVAL_MS);
            Known = ReadCardDetect(Slot, &State);
            Reads++;
        }
    }
    KeAcquireSpinLock(&Slot->Lock, &Irql);
    Present = Known ? State == 1 : Slot->CardPresent;
    if (Known) {
        ObserveCardPresenceLocked(Slot, Present);
    }
    KeReleaseSpinLock(&Slot->Lock, Irql);
    if (Held && (!Known || State != 0)) {
        SdNote(Slot, Known ? (ULONG)State : 0xffffffffU, SD_NOTE_CARD_GLITCH | Reads);
    }
    SdNote(Slot, Known ? (ULONG)State : 0xffffffffU, Present);
    if (ReadsTaken != NULL) {
        *ReadsTaken = Reads;
    }
    return Present;
}

static BOOLEAN
SampleCardDetect(MTK_SD_SLOT *Slot)
{
    return SampleCardDetectReads(Slot, NULL);
}

static VOID
CardDetectWorker(PDEVICE_OBJECT Device, PVOID Context)
{
    MTK_SD_SLOT *Slot = Context;
    ULONG Pending, Reads = 0;
    KIRQL Irql;

    UNREFERENCED_PARAMETER(Device);
    for (;;) {
        KeAcquireSpinLock(&Slot->Lock, &Irql);
        Pending = Slot->CardDetectPending;
        Slot->CardDetectPending = 0;
        if (Slot->CardDetectClosing || !Pending) {
            Slot->CardDetectQueued = FALSE;
            KeSetEvent(&Slot->CardDetectIdle, IO_NO_INCREMENT, FALSE);
            KeReleaseSpinLock(&Slot->Lock, Irql);
            return;
        }
        KeReleaseSpinLock(&Slot->Lock, Irql);

        KeWaitForSingleObject(&Slot->Control, Executive, KernelMode, FALSE, NULL);
        if (!Slot->Removing && SampleCardDetectReads(Slot, &Reads) &&
            (Pending & SD_MEDIA_LOSS_PENDING) != 0 && Reads == 1) {
            // The loss was over before the worker's first read.
            SdNote(Slot, 1, SD_NOTE_CARD_GLITCH);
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
    /* Run SDCD on our worker, outside the ACPI notification callback. An
     * absent notification removes nothing by itself: GPIO7 bounces as a
     * card seats, and the worker reads it through the debounce window. */
    KeAcquireSpinLock(&Slot->Lock, &Irql);
    if (!Slot->CardDetectClosing) {
        Slot->CardDetectPending |= Code == SD_MEDIA_ABSENT_NOTIFY ?
                                   SD_MEDIA_LOSS_PENDING : SD_MEDIA_CHECK_PENDING;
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
        SdNote(Slot, Slot->Power.Cause, SD_POWER_NOTE(On, Slot->Power.Event));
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

/* In dump mode the rails stay as the live driver left them, on (the PMIC
 * broker's baseline for the card it booted from), so power is only the card
 * clock and a card stays in its state for CMD0 to reset. */
static NTSTATUS
SetCardPower(MTK_SD_SLOT *Slot, BOOLEAN On)
{
    NTSTATUS Status;

    if (On) {
        if ((!Slot->HostReady || Slot->Faulted || Slot->CardRemoved) && !ResetController(Slot)) {
            return STATUS_DEVICE_NOT_READY;
        }
        Status = Slot->CrashdumpMode ? STATUS_SUCCESS : MtkSdPowerSet(&Slot->Power, TRUE);
        NotePower(Slot, TRUE);
        if (!Slot->CrashdumpMode) NotePowerClose(Slot);
        if (Status != STATUS_SUCCESS) {
            return Status;
        }
        if (Slot->PendingClockHz != 0 &&
            !SetCardClock(Slot, Slot->PendingClockHz)) {
            return STATUS_IO_DEVICE_ERROR;
        }
        Slot->Faulted = FALSE;
        return STATUS_SUCCESS;
    }
    Slot->RcaValid = FALSE;
    if (Slot->HostClockOpen && !SetCardClock(Slot, 0)) {
        return STATUS_IO_DEVICE_ERROR;
    }
    if (Slot->CrashdumpMode) {
        return STATUS_SUCCESS;
    }
    Status = MtkSdPowerSet(&Slot->Power, FALSE);
    NotePower(Slot, FALSE);
    NotePowerClose(Slot);
    if (Status == STATUS_SUCCESS) {
        Slot->HostReady = FALSE;
    }
    return Status;
}

static NTSTATUS
SlotBusOperation(PVOID PrivateExtension, PSDPORT_BUS_OPERATION Operation)
{
    MTK_SD_SLOT *Slot = PrivateExtension;
    PSDPORT_REQUEST Aborted = NULL;
    NTSTATUS Status = STATUS_NOT_SUPPORTED;
    KIRQL Irql;
    BOOLEAN Reset;
    BOOLEAN PoweredOff;
    BOOLEAN ClockOff;
    BOOLEAN RecoverContext;

    if (Operation == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    Reset = Operation->Type == SdResetHost || Operation->Type == SdResetHw;
    PoweredOff = (Operation->Type == SdSetVoltage && Operation->Parameters.Voltage == SdBusVoltageOff) ||
                 (Operation->Type == SdSetPower && !Operation->Parameters.PowerEnabled);
    ClockOff = Operation->Type == SdSetClock && Operation->Parameters.FrequencyKhz == 0;
    SlotControl(Slot);
    Irql = SlotLock(Slot);
    if ((Slot->Suspended && !Reset && !PoweredOff && !ClockOff) ||
        (Slot->ResumeFailed && !Reset && !PoweredOff)) {
        SlotUnlock(Slot, Irql);
        SlotReleaseControl(Slot);
        return STATUS_DEVICE_NOT_READY;
    }
    if (Slot->Removing || (!Reset && !PoweredOff &&
        (Slot->ActiveRequest != NULL || Slot->DataBytes != 0))) {
        SlotUnlock(Slot, Irql);
        SlotReleaseControl(Slot);
        return STATUS_DEVICE_BUSY;
    }
    Slot->Busy = TRUE;
    RecoverContext = Slot->ResumeFailed;
    if (Reset || PoweredOff || ClockOff) {
        Slot->ContextValid = FALSE;
        Slot->ResumeFailed = FALSE;
    }
    SlotUnlock(Slot, Irql);
    if (Reset || PoweredOff) {
        BOOLEAN Idle = Quiesce(Slot, &Aborted);
        // The GPIO is independent of MSDC, including when DMA cannot stop.
        if (Reset && !Slot->CrashdumpMode) {
            (void)SampleCardDetect(Slot);
        }
        if (!Idle) {
            Status = STATUS_IO_TIMEOUT;
            goto Exit;
        }
    }

    switch (Operation->Type) {
    case SdResetHost:
    case SdResetHw: {
        ULONG Clock = Slot->PendingClockHz;
        ULONG Width = Slot->BusWidth;
        const BOOLEAN Full = Operation->Type == SdResetHw || Operation->Parameters.ResetType == SdResetTypeAll;
        if (!ResetController(Slot)) {
            Status = STATUS_IO_DEVICE_ERROR;
            break;
        }
        if (Full) {
            // The card goes back to idle; SDPORT identifies and selects it again.
            Slot->PendingClockHz = 0;
            Slot->RcaValid = FALSE;
        } else if (!MtkSdSetBusWidth(&Slot->Host, Width) ||
                   (Slot->Power.Settled && !SetCardClock(Slot, Clock))) {
            Status = STATUS_IO_DEVICE_ERROR;
            break;
        } else {
            Slot->BusWidth = Width;
        }
        Slot->Faulted = FALSE;
        Status = STATUS_SUCCESS;
        break;
    }
    case SdSetClock:
        if (Operation->Parameters.FrequencyKhz > MTK_SD_MAX_HZ / 1000 ||
            (Operation->Parameters.FrequencyKhz != 0 && Operation->Parameters.FrequencyKhz < 2)) {
            Status = STATUS_INVALID_PARAMETER;
            break;
        }
        Slot->PendingClockHz = Operation->Parameters.FrequencyKhz * 1000;
        Status = STATUS_SUCCESS;
        if (Slot->Power.Settled &&
            !SetCardClock(Slot, Slot->PendingClockHz)) {
            Status = STATUS_IO_DEVICE_ERROR;
        }
        break;
    case SdSetVoltage:
        if (Operation->Parameters.Voltage == SdBusVoltage33 || PoweredOff) {
            Status = SetCardPower(Slot, !PoweredOff);
        }
        break;
    case SdSetPower:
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
        if (Operation->Parameters.BusSpeed == SdBusSpeedNormal ||
            Operation->Parameters.BusSpeed == SdBusSpeedHigh) {
            Status = STATUS_SUCCESS;
        }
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
    Slot->Faulted |= Status == STATUS_IO_DEVICE_ERROR || Status == STATUS_IO_TIMEOUT;
    Slot->ResumeFailed |= (RecoverContext || (Slot->Suspended && ClockOff)) && Status != STATUS_SUCCESS;
    Slot->Busy = FALSE;
    SlotUnlock(Slot, Irql);
    SlotReleaseControl(Slot);
    SdNote(Slot, Status, ((ULONG)Operation->Type << 24) |
                         (*(const ULONG *)&Operation->Parameters & 0xffffffU));
    /* Do not call SdPortCompleteRequest for Aborted here: sdport!SdhostErrorRecoveryWorker
     * calls SdResetHost for an already-timed-out/failed request and then completes
     * that request itself. Completing it again inside SlotBusOperation triggers a
     * double IofCompleteRequest (BugCheck 0x7E in KeInsertQueueApc). */
    UNREFERENCED_PARAMETER(Aborted);
    return Status;
}

/* SDPORT permits these callbacks at DISPATCH_LEVEL. The normal bus
 * operations own the ACPI clocks, pad setup and PMIC power lease. */
/* Power callback messages reuse the bounded MtkSlot ring, consumed by the
 * normal passive worker. Only actual suspend/resume transitions are noted. */
enum {
    SdSavedHost = 1, SdSaveBusy, SdSaveDma, SdSaveRejected, SdSaveNoHost,
    SdRestoredHost, SdRestoreRejected, SdRestoreNoHost, SdRestoreNeedsReset
};
static VOID
SdPowerTransition(MTK_SD_SLOT *Slot, ULONG Step, NTSTATUS Status)
{
    if (Step == 0) return;
    SdNote(Slot, Status, 0x53500000U | Step);
    if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID,
            Status == STATUS_SUCCESS ? DPFLTR_INFO_LEVEL : DPFLTR_ERROR_LEVEL,
            "MtkSd: power context step %lu status 0x%08lx\n", Step, (ULONG)Status);
    }
}

static VOID
SlotSaveContext(PVOID PrivateExtension)
{
    MTK_SD_SLOT *Slot = PrivateExtension;
    KIRQL Irql;
    ULONG Step = 0;
    NTSTATUS Status = STATUS_SUCCESS;

    if (Slot->CrashdumpMode) {
        return;
    }
    KeAcquireSpinLock(&Slot->Lock, &Irql);
    if (!Slot->Removing && !Slot->Suspended) {
        Slot->Suspended = TRUE;
        Step = SdSaveNoHost;
        if (Slot->Busy) {
            Step = SdSaveBusy;
            Status = STATUS_DEVICE_BUSY;
            Slot->ResumeFailed = TRUE;
        } else if (Slot->ActiveRequest != NULL || Slot->DataBytes != 0 || Slot->Dma.Phase != MtkSdDmaIdle) {
            Step = SdSaveDma;
            Status = STATUS_DEVICE_BUSY;
            Slot->ResumeFailed = TRUE;
            CancelPoll(Slot);
            /* A draining DMA keeps its mapping until a bus reset or cleanup
               can observe STOP complete. The DPC only retires the request. */
            if (Slot->HostClockOpen && ReadRegister(Slot, MSDC_CFG) != MAXULONG) {
                MaskWake(Slot);
                MtkSdUpdateDma(&Slot->Dma, 0, MtkSdDmaCancel);
            }
            KeInsertQueueDpc(&Slot->Dpc, NULL, NULL);
        } else if (Slot->HostReady && Slot->Power.Settled && !Slot->ResumeFailed) {
            Slot->ContextValid = !Slot->Faulted &&
                MtkSdSaveHostState(&Slot->Host, Slot->CardClockHz != 0, &Slot->SavedHost);
            Slot->ResumeFailed = !Slot->ContextValid;
            Step = Slot->ContextValid ? SdSavedHost : SdSaveRejected;
            Status = Slot->ContextValid ? STATUS_SUCCESS : STATUS_IO_DEVICE_ERROR;
        } else if (Slot->ResumeFailed) {
            Step = SdSaveRejected;
            Status = STATUS_DEVICE_NOT_READY;
        }
    }
    KeReleaseSpinLock(&Slot->Lock, Irql);
    SdPowerTransition(Slot, Step, Status);
}

static VOID
SlotRestoreContext(PVOID PrivateExtension)
{
    MTK_SD_SLOT *Slot = PrivateExtension;
    KIRQL Irql;
    ULONG Step = 0;
    NTSTATUS Status = STATUS_SUCCESS;

    if (Slot->CrashdumpMode) {
        return;
    }
    KeAcquireSpinLock(&Slot->Lock, &Irql);
    if (!Slot->Removing && Slot->Suspended) {
        if (Slot->ContextValid) {
            Slot->ResumeFailed = !MtkSdRestoreHostState(&Slot->Host, &Slot->SavedHost);
            Step = Slot->ResumeFailed ? SdRestoreRejected : SdRestoredHost;
            Status = Slot->ResumeFailed ? STATUS_IO_DEVICE_ERROR : STATUS_SUCCESS;
        } else {
            Step = Slot->ResumeFailed ? SdRestoreNeedsReset : SdRestoreNoHost;
            Status = Slot->ResumeFailed ? STATUS_DEVICE_NOT_READY : STATUS_SUCCESS;
        }
        Slot->ContextValid = FALSE;
        Slot->Suspended = FALSE;
    }
    KeReleaseSpinLock(&Slot->Lock, Irql);
    SdPowerTransition(Slot, Step, Status);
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
    MTK_SD_SLOT *Slot = PrivateExtension;
    BOOLEAN Protected;
    KIRQL Irql;

    if (Slot->CrashdumpMode) {
        return FALSE;
    }
    if (Slot->AcpiDevice == NULL) {
        return TRUE;
    }
    // The microSD slot has card-detect GPIO7 and no write-protect switch.
    KeAcquireSpinLock(&Slot->Lock, &Irql);
    Protected = Slot->Removing || Slot->CardRemoved || !Slot->CardPresent;
    KeReleaseSpinLock(&Slot->Lock, Irql);
    return Protected;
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
    Slot->Host = (MTK_SD_HOST_IO){&Slot->Io, Slot, DumpSourceClock, DumpPadSampling, Delay};
    Slot->Bounce = Slot->DumpPio;
    Slot->SourceClockHz = MTK_SD_MAX_SOURCE_HZ;
    Slot->BusWidth = 1;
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
    Enabled = ReadRegister(Slot, MSDC_INTEN);
    if (Enabled == MAXULONG) {
        SdNote(Slot, 0x1c, Enabled);
        return;
    }
    WriteRegister(Slot, MSDC_INTEN, 0);
    Pending = ReadRegister(Slot, MSDC_INT);
    if (Pending != 0 && Pending != MAXULONG) {
        WriteRegister(Slot, MSDC_INT, Pending);
    }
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
    Slot->Host = (MTK_SD_HOST_IO){&Slot->Io, Slot, SetSourceClock, ConfigurePadSampling, Delay};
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
    PSDPORT_REQUEST Aborted;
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
    Idle = Quiesce(Slot, &Aborted);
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
     * after Miniport->Cleanup returns; do not double-complete Aborted here. */
    UNREFERENCED_PARAMETER(Aborted);
    /* A stuck bus master must retain its DMA mapping through surprise removal. */
    if (Idle) {
        ReleaseDma(Slot);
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
 * slot never reports). The port fails the request itself; stop the engines
 * so the reset that follows finds the controller idle. */
static VOID
DumpAbort(MTK_SD_SLOT *Slot)
{
    ULONG ElapsedUs;

    Slot->DumpCompletion = NULL;
    Slot->ActiveRequest = NULL;
    Slot->WaitingForBus = FALSE;
    MtkSdUpdateCommand(&Slot->Command, 0, MtkSdDmaCancel);
    if (Slot->Fifo) {
        WriteRegister(Slot, MTK_SD_FIFO_STATUS, MTK_SD_FIFO_CLEAR);
    }
    for (ElapsedUs = 0; Slot->Dma.Phase != MtkSdDmaIdle && ElapsedUs < SD_DMA_QUIESCE_TIMEOUT_US;
         ElapsedUs += SD_DMA_QUIESCE_POLL_US) {
        MtkSdUpdateDma(&Slot->Dma, 0, MtkSdDmaCancel);
        if (Slot->Dma.Phase != MtkSdDmaIdle) {
            SdPortWait(SD_DMA_QUIESCE_POLL_US);
        }
    }
    if (Slot->Dma.Phase == MtkSdDmaIdle) {
        ResetDataState(Slot);
    }
    Slot->Faulted = TRUE;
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
    RecordCompletion(Slot, Completion, Slot->DumpStatus);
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

#undef T70_TRACE_DRIVER
