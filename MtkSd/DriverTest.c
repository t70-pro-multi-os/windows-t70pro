// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <ntifs.h>
#include <acpiioct.h>
#include <sdport.h>
#include "SdPower.h"

static void LockAtDpc(PKSPIN_LOCK);
static void UnlockAtDpc(PKSPIN_LOCK);
static KIRQL Lock(PKSPIN_LOCK);
static void UnlockSlot(PKSPIN_LOCK, KIRQL);
static LONG ReleaseControl(PKMUTEX, BOOLEAN);
static void InitializeLock(PKSPIN_LOCK);
static void InitializeControl(PKMUTEX, ULONG);
static void InitializeTimer(PKTIMER);
static void InitializeDpc(PRKDPC, PKDEFERRED_ROUTINE, PVOID);
static void InitializeEvent(PRKEVENT, EVENT_TYPE, BOOLEAN);
static BOOLEAN SetTimer(PKTIMER, LARGE_INTEGER, PKDPC);
static BOOLEAN CancelTimer(PKTIMER);
static BOOLEAN QueueDpc(PRKDPC, PVOID, PVOID);
static BOOLEAN DequeueDpc(PRKDPC);
static void FlushDpcs(void);
static ULONGLONG QueryTime(void);
static ULONGLONG QueryTimePrecise(PULONG64);
static PDEVICE_OBJECT GetPdo(PDEVICE_OBJECT);
static PDMA_ADAPTER GetAdapter(PDEVICE_OBJECT, PDEVICE_DESCRIPTION, PULONG);
static void Dereference(PVOID);
static PIRP AllocateIrp(CCHAR, BOOLEAN);
static void FreeIrp(PIRP);
static LONG SignalIo(PKEVENT, KPRIORITY, BOOLEAN);
static NTSTATUS CallLower(PDEVICE_OBJECT, PIRP);
static NTSTATUS WaitForIo(PVOID, KWAIT_REASON, KPROCESSOR_MODE, BOOLEAN, PLARGE_INTEGER);

#undef KeAcquireSpinLock
#undef KeQueryInterruptTime
#undef IoCallDriver
#undef ObDereferenceObject
#define KeAcquireSpinLock(LockAddress, OldIrql) (*(OldIrql) = Lock(LockAddress))
#define KeAcquireSpinLockAtDpcLevel LockAtDpc
#define KeReleaseSpinLockFromDpcLevel UnlockAtDpc
#define KeReleaseSpinLock UnlockSlot
#define KeReleaseMutex ReleaseControl
#define KeInitializeMutex InitializeControl
#define KeSetEvent SignalIo
#define KeInitializeSpinLock InitializeLock
#define KeInitializeTimer InitializeTimer
#define KeInitializeDpc InitializeDpc
#define KeInitializeEvent InitializeEvent
static VOID ClearEvent(PKEVENT);
#define KeClearEvent ClearEvent
#define KeSetTimer SetTimer
#define KeCancelTimer CancelTimer
#define KeInsertQueueDpc QueueDpc
#define KeRemoveQueueDpc DequeueDpc
#define KeFlushQueuedDpcs FlushDpcs
#define KeQueryInterruptTime QueryTime
#define KeQueryInterruptTimePrecise QueryTimePrecise
#define IoGetLowerDeviceObject GetPdo
#define IoGetDeviceAttachmentBaseRef GetPdo
#define IoGetDmaAdapter GetAdapter
#define ObDereferenceObject Dereference
#define IoAllocateIrp AllocateIrp
#define IoFreeIrp FreeIrp
#define IoCallDriver CallLower
#define KeWaitForSingleObject WaitForIo
static PIO_WORKITEM AllocateWork(PDEVICE_OBJECT);
static void QueueWork(PIO_WORKITEM, PIO_WORKITEM_ROUTINE, WORK_QUEUE_TYPE, PVOID);
static void FreeWork(PIO_WORKITEM);
static NTSTATUS WriteRegistry(ULONG, PCWSTR, PCWSTR, ULONG, PVOID, ULONG);
#define IoAllocateWorkItem AllocateWork
#define IoQueueWorkItem QueueWork
#define IoFreeWorkItem FreeWork
#define RtlWriteRegistryValue WriteRegistry
static KIRQL CurrentIrql(void);
#define KeGetCurrentIrql CurrentIrql
static PEX_TIMER AllocateHrTimer(PEXT_CALLBACK, PVOID, ULONG);
static BOOLEAN SetHrTimer(PEX_TIMER, LONGLONG, LONGLONG, PEXT_SET_PARAMETERS);
static BOOLEAN CancelHrTimer(PEX_TIMER, PEXT_CANCEL_PARAMETERS);
static BOOLEAN DeleteHrTimer(PEX_TIMER, BOOLEAN, BOOLEAN, PEXT_DELETE_PARAMETERS);
#define ExAllocateTimer AllocateHrTimer
#define ExSetTimer SetHrTimer
#define ExCancelTimer CancelHrTimer
#define ExDeleteTimer DeleteHrTimer
static PVOID MapTop(PHYSICAL_ADDRESS, SIZE_T, ULONG);
static VOID UnmapTop(PVOID, SIZE_T);
static SIZE_T CompareBytes(const VOID *, const VOID *, SIZE_T);
#undef RtlCompareMemory
#define MmMapIoSpaceEx MapTop
#define MmUnmapIoSpace UnmapTop
#define RtlCompareMemory CompareBytes
static ULONG SdTestDbgPrintEx(ULONG Component,ULONG Level,const char *Format,...) {
  UNREFERENCED_PARAMETER(Component);
  UNREFERENCED_PARAMETER(Level);
  UNREFERENCED_PARAMETER(Format);
  return 0;
}
#define DbgPrintEx SdTestDbgPrintEx
#include "Driver.c"
#undef DbgPrintEx

#define TEST_COMMAND 0x034U
#define TEST_ARGUMENT 0x038U
#define TEST_RESPONSE 0x040U
#define TEST_DMA_ADDRESS 0x090U
#define TEST_DMA_CONTROL 0x098U
#define TEST_CLK_STABLE (1U << 7)
#define TEST_SDC_CFG 0x030U
#define TEST_SDC_STS 0x03CU
#define TEST_SDC_CMD_BUSY (1U << 1)
#define TEST_SDC_WIDTH_MASK (3U << 16)
#define TEST_PATCH0 0x0b0U
#define TEST_TICK_100NS 156250ULL

static SDPORT_INITIALIZATION_DATA Api;
static SD_MINIPORT Miniport;
static DECLSPEC_ALIGN(MEMORY_ALLOCATION_ALIGNMENT)
    UCHAR SlotStorage[FIELD_OFFSET(SDPORT_SLOT_EXTENSION, PrivateExtension) + sizeof(MTK_SD_SLOT)];
static MTK_SD_SLOT *Slot;
static DEVICE_OBJECT Fdo, Pdo;
static DMA_ADAPTER Adapter;
static DMA_OPERATIONS DmaOperations;
static IRP IoctlIrp;
static IO_STACK_LOCATION IoctlStack;
static BOOLEAN IoctlOwned, IoctlDone;
static ULONG IoctlAllocations, IoctlFrees;
static ULONG MmioReads;
static PKDEFERRED_ROUTINE TimerDpc;
static PVOID TimerContext;
static ULONGLONG Now;
static KIRQL Irql;
static BOOLEAN Card, UnknownCardState, PendingIo, BadOutput, BadAddress, ShortMap;
/* STOP, last written at StopAt, does not end the DMA, nor do the next
 * ResetsLost core resets. */
static BOOLEAN StopStuck;
static ULONG AutoStopDuringDmaStop;
static ULONG DelayOnAutoStopAckUs;
static ULONGLONG StopAt;
static ULONG ResetsLost;
static ULONG ResetsStuck; /* so many core resets do not end */
static BOOLEAN Hclk, Source, Timer, Queued, Locked, ControlHeld;
static BOOLEAN SaveDuringReset;
/* MSDC1 reads return all ones while its writes still land (a lost read). */
static BOOLEAN MmioReadsLost;
static ULONG RailDrains;
static ULONG MethodMs;    /* what every ACPI method takes */
static ULONG MethodFault, RailCalls, References, Allocations, Frees, AdapterPuts, Commands, Starts, Stops, Completions;
static ULONG Writes[4], PadWrites, Waits, MmioWrites, Failure;
static ULONG Registers[MSDC1_REGISTER_BYTES / sizeof(ULONG)];
/* EMMC_TOP: written by SDTC and, for the sampling delays, by the slot. */
static ULONG Top[EMMC_TOP_BYTES / sizeof(ULONG)];
static BOOLEAN NoTop;
static ULONG TopMaps, TopUnmaps;
static ULONG SourceRate;  /* SCFR; 0: no usable answer */
static ULONG PowerBusy;   /* so many MtkSdPowerSet calls find the broker busy */
static BOOLEAN CanCut;    /* the broker can take the rails down */
static ULONG Cuts;
/* CardTest.c: with SimOn set, its card is in the slot. */
static BOOLEAN SimOn;
static void SimCommand(ULONG Raw);
static void SimStartDma(void);
static void SimAdvance(void);
static void SimAbort(void);
static void SimPowerLost(void);
static DECLSPEC_ALIGN(16) UCHAR Common[SD_COMMON_BYTES];
static UCHAR ReadBuffer[1 + SD_MAX_DATA_BYTES + 1];
static UCHAR WriteBuffer[1 + SD_MAX_DATA_BYTES + 1];
static ULONG PendingWriteBytes;
static SDPORT_REQUEST Request, Other;
static PSDPORT_REQUEST Completed;
static NTSTATUS CompletionStatus;
/* The descriptor table the next DMA start must name: the slot's common
 * buffer, or in dump mode the port's descriptor buffer. */
static PUCHAR DmaTable = Common;
static ULONG DmaTableAddress = 0x80000000U;
/* MSDC1 FIFO model: RXDATA pops FifoRx, TXDATA appends to FifoTx. */
static UCHAR FifoRx[SD_DUMP_PIO_BYTES], FifoTx[SD_DUMP_PIO_BYTES];
static ULONG FifoRxBytes, FifoRxRead, FifoTxBytes, FifoTxHeld, FifoClears;
/* Card data that reaches RXDATA once the command is sent. */
static ULONG FifoRxArrive;
/* dumpsdport: SdPortCompleteRequest issues StartTransfer after a data
 * command's response, from inside the completion. */
static BOOLEAN DumpPort;
static ULONG NestedIssues;
static NTSTATUS NestedStatus;

__declspec(dllexport) volatile ULONG MtkSdAssertionCount;
#define CHECK(Condition) do { \
    ++MtkSdAssertionCount; \
    if (!(Condition) && Failure == 0) { Failure = __LINE__; } \
} while (0)

static BOOLEAN
SameBytes(const UCHAR *A, const UCHAR *B, ULONG Bytes)
{
    UCHAR Difference = 0;

    for (ULONG I = 0; I < Bytes; ++I) {
        Difference |= A[I] ^ B[I];
    }
    return Difference == 0;
}

/* MtkSlot: the worker runs at once, as a PASSIVE system thread would. */
static UCHAR WorkToken;
static ULONG WorkAllocs, WorkFrees, WorkQueues, RecordWrites, SdIoWrites;
static BOOLEAN InjectIoAlertDuringWrite;
static SD_RECORD LastSlotRecord;
static SD_IO_RECORD LastSdIo;
static UCHAR CardWorkToken;
static ULONG CardWorkAllocs, CardWorkFrees, CardWorkQueues;
static PIO_WORKITEM_ROUTINE PendingCardWork;
static BOOLEAN CardIdle, OfferCardNotify, RefuseCardNotify;
static ULONG CardNotifyRefs, CardNotifyRegistrations, CardNotifyUnregistrations;
static PDEVICE_NOTIFY_CALLBACK2 NotifyCard;
static UCHAR CardNotifyToken;

static void
RunCardWorker(void)
{
    PIO_WORKITEM_ROUTINE Routine = PendingCardWork;
    CHECK(Routine != NULL && Irql == PASSIVE_LEVEL && !Locked && !ControlHeld);
    PendingCardWork = NULL;
    if (Routine != NULL) {
        Routine(&Fdo, Slot);
    }
}

static PIO_WORKITEM
AllocateWork(PDEVICE_OBJECT Device)
{
    CHECK(Device == &Fdo && Irql == PASSIVE_LEVEL && !Slot->CrashdumpMode);
    if (Slot->RecordWork != NULL) {
        ++CardWorkAllocs;
        return (PIO_WORKITEM)&CardWorkToken;
    }
    ++WorkAllocs;
    return (PIO_WORKITEM)&WorkToken;
}

static void
QueueWork(PIO_WORKITEM Item, PIO_WORKITEM_ROUTINE Routine, WORK_QUEUE_TYPE Queue, PVOID Context)
{
    KIRQL Saved = Irql;
    CHECK(!Slot->CrashdumpMode);
    if (Item == (PIO_WORKITEM)&CardWorkToken) {
        CHECK(Routine == CardDetectWorker && Queue == DelayedWorkQueue && Context == Slot &&
              Irql <= DISPATCH_LEVEL && !Locked && Slot->CardDetectQueued && !PendingCardWork);
        ++CardWorkQueues;
        PendingCardWork = Routine;
        return;
    }
    CHECK(Item == (PIO_WORKITEM)&WorkToken && Routine == RecordWorker && Queue == DelayedWorkQueue &&
          Context == Slot && Irql <= DISPATCH_LEVEL && !Locked && Slot->RecordState == 1);
    ++WorkQueues;
    Irql = PASSIVE_LEVEL;
    Routine(&Fdo, Context);
    Irql = Saved;
}

static void
FreeWork(PIO_WORKITEM Item)
{
    if (Item == (PIO_WORKITEM)&CardWorkToken) {
        CHECK(Irql == PASSIVE_LEVEL && CardIdle && !PendingCardWork && !NotifyCard);
        ++CardWorkFrees;
        return;
    }
    CHECK(Item == (PIO_WORKITEM)&WorkToken && Irql == PASSIVE_LEVEL && Slot->RecordState == 2);
    ++WorkFrees;
}

static KIRQL
CurrentIrql(void)
{
    return Irql;
}

static ULONG Marks, LastSlotInit, LastSdInitStage, LastSdInitDetail, LastSdInitStatus;

static NTSTATUS
WriteRegistry(ULONG Relative, PCWSTR Path, PCWSTR Name, ULONG Type, PVOID Data, ULONG Length)
{
    CHECK(Slot == NULL || !Slot->CrashdumpMode);
    /* SdMark: synchronous progress values beside the slot record. */
    if (Type == REG_DWORD) {
        CHECK(Relative == RTL_REGISTRY_SERVICES && Length == sizeof(ULONG) && Irql == PASSIVE_LEVEL &&
              !Locked && Path[0] == L'M' && Path[5] == 0 && Name[0] == L'M' && Name[1] == L't');
        if (Name[2] == L'k' && Name[3] == L'S' && Name[4] == L'l') {
            LastSlotInit = *(const ULONG *)Data;
        } else if (Name[3] == L'S' && Name[4] == L'd' && Name[5] == L'I') {
            ULONG Value = *(const ULONG *)Data;
            if (Name[9] == L'D') LastSdInitDetail = Value;
            else if (Name[10] == L't' && Name[11] == L'a' && Name[12] == L'g') LastSdInitStage = Value;
            else LastSdInitStatus = Value;
        }
        ++Marks;
        return STATUS_SUCCESS;
    }
    /* MtkSdIo: block transfer totals. */
    if (Type == REG_BINARY && Length == sizeof(SD_IO_RECORD)) {
        CHECK(Relative == RTL_REGISTRY_SERVICES && Irql == PASSIVE_LEVEL && !Locked);
        CHECK(Path[0] == L'M' && Path[4] == L'd' && Path[5] == 0 && Name[0] == L'M' && Name[3] == L'S' &&
              Name[4] == L'd' && Name[5] == L'I' && Name[6] == L'o' && Name[7] == 0);
        RtlCopyMemory(&LastSdIo, Data, sizeof(LastSdIo));
        ++SdIoWrites;
        if (InjectIoAlertDuringWrite) {
            KIRQL SavedIrql;
            InjectIoAlertDuringWrite = FALSE;
            SavedIrql = SlotLock(Slot);
            Slot->IoRecord.Errors++;
            InterlockedIncrement(&Slot->IoGeneration);
            SlotUnlock(Slot, SavedIrql);
        }
        return STATUS_SUCCESS;
    }
    CHECK(Relative == RTL_REGISTRY_SERVICES && Type == REG_BINARY && Length == sizeof(SD_RECORD) &&
          Irql == PASSIVE_LEVEL && !Locked);
    CHECK(Path[0] == L'M' && Path[4] == L'd' && Path[5] == 0 && Name[0] == L'M' && Name[6] == L't' && Name[7] == 0);
    RtlCopyMemory(&LastSlotRecord, Data, sizeof(LastSlotRecord));
    ++RecordWrites;
    return STATUS_SUCCESS;
}

static void
LockAtDpc(PKSPIN_LOCK Address)
{
    CHECK(Address == &Slot->Lock && !Locked && Irql == DISPATCH_LEVEL);
    Locked = TRUE;
}

static void
UnlockAtDpc(PKSPIN_LOCK Address)
{
    CHECK(Address == &Slot->Lock && Locked && Irql == DISPATCH_LEVEL);
    Locked = FALSE;
}

static KIRQL
Lock(PKSPIN_LOCK Address)
{
    KIRQL Old = Irql;
    CHECK(Old <= DISPATCH_LEVEL);
    Irql = DISPATCH_LEVEL;
    LockAtDpc(Address);
    return Old;
}

static void
UnlockSlot(PKSPIN_LOCK Address, KIRQL Old)
{
    UnlockAtDpc(Address);
    Irql = Old;
}

static LONG
ReleaseControl(PKMUTEX Mutex, BOOLEAN Wait)
{
    CHECK(Mutex == &Slot->Control && ControlHeld && !Locked && Irql <= APC_LEVEL && !Wait);
    ControlHeld = FALSE;
    return 0;
}

static void InitializeLock(PKSPIN_LOCK Address) { CHECK(Address == &Slot->Lock && Irql == PASSIVE_LEVEL); }
static void InitializeControl(PKMUTEX Address, ULONG Level) { CHECK(Address == &Slot->Control && Level == 0 && Irql == PASSIVE_LEVEL); }
static void InitializeTimer(PKTIMER TimerObject) { CHECK(TimerObject == &Slot->Timer && Irql == PASSIVE_LEVEL); }
static void InitializeEvent(PRKEVENT Event, EVENT_TYPE Type, BOOLEAN Signaled)
{
    CHECK(Event != NULL && Type == NotificationEvent && Irql <= APC_LEVEL);
    if (Event == &Slot->CardDetectIdle) {
        CHECK(Signaled && Irql == PASSIVE_LEVEL);
        CardIdle = Signaled;
    } else {
        CHECK(!Signaled);
    }
}

static VOID ClearEvent(PKEVENT Event)
{
    CHECK(Event == &Slot->CardDetectIdle && Locked && CardIdle);
    CardIdle = FALSE;
}

static void
InitializeDpc(PRKDPC Dpc, PKDEFERRED_ROUTINE Routine, PVOID Context)
{
    CHECK(Dpc == &Slot->Dpc && Routine != NULL && Context == Slot && Irql == PASSIVE_LEVEL);
    TimerDpc = Routine;
    TimerContext = Context;
}

static BOOLEAN
SetTimer(PKTIMER Object, LARGE_INTEGER Due, PKDPC Dpc)
{
    BOOLEAN Previous = Timer;
    CHECK(Object == &Slot->Timer && Dpc == &Slot->Dpc && Locked && Slot->PollTimer == NULL &&
          !Slot->CrashdumpMode);
    CHECK(Due.QuadPart == -SD_POLL_100NS || Due.QuadPart == -SD_FALLBACK_100NS);
    Timer = TRUE;
    return Previous;
}

/* The high-resolution poll timer shares the Timer flag; Tick runs its expiry
 * (PollExpired queues the slot DPC) before the DPC. */
static UCHAR HrToken;
static BOOLEAN HrAllocFail;
static PEXT_CALLBACK HrCallback;
static PVOID HrContext;
static LONGLONG LastDue;
static ULONGLONG HrDue;
static ULONG HrAllocs, HrDeletes;

static PEX_TIMER
AllocateHrTimer(PEXT_CALLBACK Callback, PVOID Context, ULONG Attributes)
{
    CHECK(Callback == PollExpired && Context == Slot && Attributes == EX_TIMER_HIGH_RESOLUTION &&
          Irql == PASSIVE_LEVEL && !Locked);
    if (HrAllocFail) {
        return NULL;
    }
    ++HrAllocs;
    HrCallback = Callback;
    HrContext = Context;
    return (PEX_TIMER)&HrToken;
}

static BOOLEAN
SetHrTimer(PEX_TIMER Object, LONGLONG Due, LONGLONG Period, PEXT_SET_PARAMETERS Parameters)
{
    BOOLEAN Previous = Timer;
    CHECK(Object == (PEX_TIMER)&HrToken && Period == 0 && Parameters == NULL && Locked &&
          !Slot->CrashdumpMode);
    CHECK(Due == -SD_POLL_100NS || Due == -SD_FALLBACK_100NS);
    LastDue = Due;
    HrDue = Now - Due;
    Timer = TRUE;
    return Previous;
}

static BOOLEAN
CancelHrTimer(PEX_TIMER Object, PEXT_CANCEL_PARAMETERS Parameters)
{
    BOOLEAN Previous = Timer;
    CHECK(Object == (PEX_TIMER)&HrToken && Parameters == NULL && Locked && !Slot->CrashdumpMode);
    Timer = FALSE;
    return Previous;
}

static BOOLEAN
DeleteHrTimer(PEX_TIMER Object, BOOLEAN Cancel, BOOLEAN Wait, PEXT_DELETE_PARAMETERS Parameters)
{
    CHECK(Object == (PEX_TIMER)&HrToken && Cancel && Wait && Parameters == NULL &&
          Irql == PASSIVE_LEVEL && !Locked);
    Timer = FALSE;
    ++HrDeletes;
    return TRUE;
}

static BOOLEAN
CancelTimer(PKTIMER Object)
{
    BOOLEAN Previous = Timer;
    CHECK(Object == &Slot->Timer && Locked && !Slot->CrashdumpMode);
    Timer = FALSE;
    return Previous;
}

static BOOLEAN
QueueDpc(PRKDPC Dpc, PVOID A, PVOID B)
{
    BOOLEAN WasQueued = Queued;
    /* Under the slot lock, from the MSDC1 ISR or from the poll expiry. */
    CHECK(Dpc == &Slot->Dpc && A == NULL && B == NULL && Irql >= DISPATCH_LEVEL && !Slot->CrashdumpMode);
    Queued = TRUE;
    return !WasQueued;
}

static BOOLEAN
DequeueDpc(PRKDPC Dpc)
{
    BOOLEAN WasQueued = Queued;
    CHECK(Dpc == &Slot->Dpc && Irql == PASSIVE_LEVEL && !Locked && !ControlHeld);
    Queued = FALSE;
    return WasQueued;
}

static void FlushDpcs(void) { CHECK(Irql == PASSIVE_LEVEL && !Queued && !Timer && !Locked); }
/* MSDN: KeQueryInterruptTime counts whole clock ticks. */
static ULONGLONG QueryTime(void) { return Now - Now % TEST_TICK_100NS; }
static ULONG IrqTimeQueries;
static ULONGLONG
QueryTimePrecise(PULONG64 Counter)
{
    if (Irql == (KIRQL)4) {
        ++IrqTimeQueries;
    }
    *Counter = Now;
    return Now;
}

static PDEVICE_OBJECT
GetPdo(PDEVICE_OBJECT Device)
{
    CHECK(Device == &Fdo && Irql == PASSIVE_LEVEL && !Slot->CrashdumpMode);
    ++References;
    return &Pdo;
}

static void Dereference(PVOID Object) { CHECK(Object == &Pdo && References != 0); --References; }

static PVOID
AllocateCommon(PDMA_ADAPTER Dma, ULONG Length, PPHYSICAL_ADDRESS Logical, BOOLEAN Cached)
{
    CHECK(Dma == &Adapter && Length == SD_COMMON_BYTES && !Cached && Irql == PASSIVE_LEVEL);
    ++Allocations;
    Logical->QuadPart = BadAddress ? 0xffff0000LL : 0x80000000LL;
    return Common;
}

static void
FreeCommon(PDMA_ADAPTER Dma, ULONG Length, PHYSICAL_ADDRESS Logical, PVOID Buffer, BOOLEAN Cached)
{
    CHECK(Dma == &Adapter && Length == SD_COMMON_BYTES && Logical.QuadPart != 0 && Buffer == Common);
    CHECK(!Cached && Irql == PASSIVE_LEVEL && (Registers[MSDC_DMA_CFG / 4] & 1U) == 0);
    ++Frees;
}

static void PutAdapter(PDMA_ADAPTER Dma) { CHECK(Dma == &Adapter && Frees == Allocations); ++AdapterPuts; }

static PDMA_ADAPTER
GetAdapter(PDEVICE_OBJECT Device, PDEVICE_DESCRIPTION Description, PULONG Maps)
{
    CHECK(Device == &Pdo && Irql == PASSIVE_LEVEL && References == 2);
    CHECK(Description->Version == DEVICE_DESCRIPTION_VERSION && Description->Master &&
          Description->Dma32BitAddresses && Description->MaximumLength == SD_COMMON_BYTES);
    *Maps = ShortMap ? 0 : 32;
    return &Adapter;
}

static PVOID
MapTop(PHYSICAL_ADDRESS Address, SIZE_T Bytes, ULONG Protect)
{
    CHECK(Address.QuadPart == EMMC_TOP_BASE && Bytes == EMMC_TOP_BYTES && Irql == PASSIVE_LEVEL &&
          Protect == (PAGE_READWRITE | PAGE_NOCACHE) && !Slot->CrashdumpMode);
    if (NoTop) {
        return NULL;
    }
    ++TopMaps;
    return Top;
}

static VOID
UnmapTop(PVOID Address, SIZE_T Bytes)
{
    CHECK(Address == Top && Bytes == EMMC_TOP_BYTES && Irql <= DISPATCH_LEVEL && !Timer && !Queued);
    ++TopUnmaps;
}

static SIZE_T
CompareBytes(const VOID *A, const VOID *B, SIZE_T Bytes)
{
    SIZE_T Same = 0;

    while (Same < Bytes && ((const UCHAR *)A)[Same] == ((const UCHAR *)B)[Same]) {
        ++Same;
    }
    return Same;
}

static PIRP
AllocateIrp(CCHAR StackSize, BOOLEAN ChargeQuota)
{
    CHECK(StackSize == Pdo.StackSize && StackSize == 1 && !ChargeQuota && !IoctlOwned);
    RtlZeroMemory(&IoctlIrp, sizeof(IoctlIrp));
    RtlZeroMemory(&IoctlStack, sizeof(IoctlStack));
    IoctlIrp.Tail.Overlay.CurrentStackLocation = &IoctlStack + 1;
    IoctlIrp.StackCount = StackSize;
    IoctlIrp.CurrentLocation = StackSize + 1;
    IoctlOwned = TRUE;
    IoctlDone = FALSE;
    ++IoctlAllocations;
    return &IoctlIrp;
}

static void
FreeIrp(PIRP Irp)
{
    CHECK(Irp == &IoctlIrp && IoctlOwned && IoctlDone);
    IoctlOwned = FALSE;
    ++IoctlFrees;
}

static LONG
SignalIo(PKEVENT Event, KPRIORITY Increment, BOOLEAN Wait)
{
    if (Event == &Slot->CardDetectIdle) {
        CHECK(Increment == IO_NO_INCREMENT && !Wait && Locked && !CardIdle);
        CardIdle = TRUE;
        return 0;
    }
    CHECK(Event == IoctlStack.Context && Increment == IO_NO_INCREMENT && !Wait && IoctlOwned && !IoctlDone);
    IoctlDone = TRUE;
    return 0;
}

static void
CompleteIo(void)
{
    CHECK(IoctlStack.CompletionRoutine != NULL && !IoctlDone);
    CHECK(IoctlStack.CompletionRoutine(&Pdo, &IoctlIrp, IoctlStack.Context) == STATUS_MORE_PROCESSING_REQUIRED);
}

static VOID TestCardNotifyDereference(PVOID Context)
{
    CHECK(Context == &CardNotifyToken && CardNotifyRefs == 1 && !NotifyCard);
    --CardNotifyRefs;
}

static NTSTATUS
TestRegisterCardNotify(PVOID Context, PDEVICE_NOTIFY_CALLBACK2 Callback, PVOID CallbackContext)
{
    CHECK(Context == &CardNotifyToken && Callback && CallbackContext == Slot &&
          CardNotifyRefs == 1 && !NotifyCard && Irql == PASSIVE_LEVEL);
    if (RefuseCardNotify) {
        return STATUS_NOT_SUPPORTED;
    }
    NotifyCard = Callback;
    ++CardNotifyRegistrations;
    return STATUS_SUCCESS;
}

static VOID TestUnregisterCardNotify(PVOID Context)
{
    CHECK(Context == &CardNotifyToken && CardNotifyRefs == 1 && NotifyCard &&
          Slot->CardDetectClosing && !Locked && !ControlHeld);
    NotifyCard = NULL;
    ++CardNotifyUnregistrations;
}

static NTSTATUS
CallLower(PDEVICE_OBJECT Device, PIRP Irp)
{
    PIO_STACK_LOCATION Stack = IoGetNextIrpStackLocation(Irp);
    PACPI_EVAL_INPUT_BUFFER_SIMPLE_INTEGER Input = Irp->AssociatedIrp.SystemBuffer;
    PACPI_EVAL_OUTPUT_BUFFER IoOutput = Irp->AssociatedIrp.SystemBuffer;
    ULONG InBytes = Stack->Parameters.DeviceIoControl.InputBufferLength;
    ULONG Value = 1;
    CHECK(Device == &Pdo && Irp == &IoctlIrp && IoctlOwned && !Irp->Tail.Overlay.Thread && !Slot->CrashdumpMode);
    if (Stack->MajorFunction == IRP_MJ_PNP) {
        ACPI_INTERFACE_STANDARD2 *Notify = (ACPI_INTERFACE_STANDARD2 *)Stack->Parameters.QueryInterface.Interface;
        CHECK(Stack->MinorFunction == IRP_MN_QUERY_INTERFACE && Irql == PASSIVE_LEVEL && !Locked &&
              Stack->Parameters.QueryInterface.InterfaceType == &GUID_ACPI_INTERFACE_STANDARD2 &&
              Stack->Parameters.QueryInterface.Size == sizeof(*Notify) &&
              Stack->Parameters.QueryInterface.Version == 1 &&
              Stack->Parameters.QueryInterface.InterfaceSpecificData == NULL &&
              Irp->IoStatus.Status == STATUS_NOT_SUPPORTED && Notify == &Slot->CardNotify);
        if (OfferCardNotify) {
            CHECK(!CardNotifyRefs);
            ++CardNotifyRefs;
            Notify->Size = sizeof(*Notify);
            Notify->Version = 1;
            Notify->Context = &CardNotifyToken;
            Notify->InterfaceDereference = TestCardNotifyDereference;
            Notify->RegisterForDeviceNotifications = TestRegisterCardNotify;
            Notify->UnregisterForDeviceNotifications = TestUnregisterCardNotify;
            Irp->IoStatus.Status = STATUS_SUCCESS;
            if (PendingIo) {
                return STATUS_PENDING;
            }
        }
        CompleteIo();
        return Irp->IoStatus.Status;
    }
    CHECK(Stack->MajorFunction == IRP_MJ_DEVICE_CONTROL && Stack->Parameters.DeviceIoControl.IoControlCode == IOCTL_ACPI_EVAL_METHOD);
    CHECK(!Locked && Irql <= APC_LEVEL && Stack->Parameters.DeviceIoControl.OutputBufferLength >= sizeof(*IoOutput));
    Now += MethodMs * 10000ULL;
    if (Input->MethodNameAsUlong == 'POCS') {
        ULONG Operation = Input->IntegerArgument;
        CHECK(InBytes == sizeof(*Input) && Input->Signature == ACPI_EVAL_INPUT_BUFFER_SIMPLE_INTEGER_SIGNATURE);
        CHECK(Operation <= 3 && (Operation == 0 || (Registers[MSDC_CFG / 4] & MSDC_CARD_CLOCK) == 0));
        ++Writes[Operation];
        if (MethodFault == Operation + 1) {
            Value = 0;
        } else {
            if (SaveDuringReset && Operation == 0) {
                SaveDuringReset = FALSE;
                const ULONG Before = MmioWrites;
                Api.SaveContext(Slot);
                CHECK(Slot->Suspended && MmioWrites == Before);
            }
            Hclk = Operation != 3;
            if (Operation != 0) {
                Source = Operation == 2;
            }
        }
    } else {
        CHECK(InBytes == sizeof(ACPI_EVAL_INPUT_BUFFER) && Input->Signature == ACPI_EVAL_INPUT_BUFFER_SIGNATURE);
        if (Input->MethodNameAsUlong == 'DCDS') {
            Value = UnknownCardState ? 2 : Card ? 1 : 0;
        } else if (Input->MethodNameAsUlong == 'RFCS') {
            /* SCFR is read-only and only queried inside the prepared source. */
            CHECK(Hclk && Source);
            Value = SourceRate;
        } else {
            CHECK(Input->MethodNameAsUlong == 'CTDS' && Hclk && Source);
            ++PadWrites;
            Top[0] = 0xA000U;
            Top[1] = 0x800U;
        }
    }
    IoOutput->Signature = BadOutput ? 0 : ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE;
    IoOutput->Length = sizeof(*IoOutput);
    IoOutput->Count = 1;
    IoOutput->Argument[0].Type = ACPI_METHOD_ARGUMENT_INTEGER;
    IoOutput->Argument[0].DataLength = sizeof(ULONG);
    IoOutput->Argument[0].Argument = Value;
    Irp->IoStatus.Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = IoOutput->Length;
    if (PendingIo) {
        return STATUS_PENDING;
    }
    CompleteIo();
    return STATUS_SUCCESS;
}

static NTSTATUS
WaitForIo(PVOID Event, KWAIT_REASON Reason, KPROCESSOR_MODE Mode, BOOLEAN Alertable, PLARGE_INTEGER Timeout)
{
    CHECK(Reason == Executive && Mode == KernelMode && !Alertable && Timeout == NULL);
    CHECK(Irql <= APC_LEVEL && !Locked);
    if (Event == &Slot->Control) {
        CHECK(!ControlHeld);
        ControlHeld = TRUE;
        return STATUS_SUCCESS;
    }
    if (Event == &Slot->CardDetectIdle) {
        if (PendingCardWork != NULL) {
            RunCardWorker();
        }
        CHECK(CardIdle && !PendingCardWork && !Slot->CardDetectQueued);
        return STATUS_SUCCESS;
    }
    CHECK(Event == IoctlStack.Context && PendingIo && !IoctlDone);
    ++Waits;
    CompleteIo();
    return STATUS_SUCCESS;
}

NTSTATUS
MtkSdPowerInitialize(MTK_SD_POWER *Power)
{
    CHECK(Power == &Slot->Power && Irql == PASSIVE_LEVEL && !Power->Settled);
    return STATUS_SUCCESS;
}

NTSTATUS
MtkSdPowerSet(MTK_SD_POWER *Power, BOOLEAN Enable)
{
    CHECK(Power == &Slot->Power && Irql <= APC_LEVEL && !Locked && !Slot->CrashdumpMode);
    if (!Enable) {
        CHECK((Registers[MSDC_CFG / 4] & MSDC_CARD_CLOCK) == 0);
        CHECK((Registers[MSDC_DMA_CFG / 4] & 1U) == 0);
    }
    ++RailCalls;
    Power->Event = MtkSdPowerNoChange;
    Power->Cause = STATUS_SUCCESS;
    if (PowerBusy != 0) {
        --PowerBusy;
        return STATUS_DEVICE_BUSY;
    }
    if (Power->Cut) {
        CHECK(!Enable);
        if (!CanCut) {
            return STATUS_NOT_SUPPORTED;
        }
        ++Cuts;
        Power->Event = MtkSdPowerCut;
        SimPowerLost();
    }
    Power->Settled = Enable;
    return STATUS_SUCCESS;
}

NTSTATUS
MtkSdPowerDrain(MTK_SD_POWER *Power)
{
    CHECK(Power == &Slot->Power && Power->ModuleLocked && Irql <= APC_LEVEL &&
          !Locked && ControlHeld && !Slot->CrashdumpMode);
    ++RailDrains;
    Power->ModuleLocked = FALSE;
    return STATUS_SUCCESS;
}

NTSTATUS
SdPortInitialize(PVOID Object, PVOID Path, PSDPORT_INITIALIZATION_DATA Initialization)
{
    /* crashdmp calls the dump copy's DriverEntry without a driver object. */
    CHECK((Object == &Fdo || (Object == NULL && Irql == HIGH_LEVEL)) && Path == NULL &&
          Initialization->StructureSize == sizeof(Api));
    Api = *Initialization;
    return STATUS_SUCCESS;
}

void
SdPortCompleteRequest(PSDPORT_REQUEST Which, NTSTATUS Status)
{
    CHECK((Which == &Request || Which == &Other) && !Locked && !ControlHeld &&
          Which->RequiredEvents == 0 && Which->Status == Status);
    CHECK(Which != Slot->ActiveRequest);
    Completed = Which;
    CompletionStatus = Status;
    ++Completions;
    if (DumpPort && Which->Type == SdRequestTypeCommandWithTransfer && Status == STATUS_SUCCESS) {
        Which->Type = SdRequestTypeStartTransfer;
        ++NestedIssues;
        NestedStatus = Api.IssueRequest(Slot, Which);
    }
}

ULONG
SdPortReadRegisterUlong(PVOID Base, ULONG Offset)
{
    CHECK(Base == Registers && (Offset & 3U) == 0 && Offset < MSDC1_REGISTER_BYTES && Hclk);
    if (MmioReadsLost) {
        return MAXULONG;
    }
    ++MmioReads;
    if (SimOn && (Offset == MSDC_INT || Offset == MSDC_PS || Offset == MTK_SD_FIFO_STATUS)) {
        SimAdvance();
    }
    if (Offset == MSDC_CFG && Source) {
        return Registers[Offset / 4] | TEST_CLK_STABLE;
    }
    if (Offset == MTK_SD_FIFO_STATUS) {
        ULONG Rx = FifoRxBytes - FifoRxRead;
        return (Registers[Offset / 4] & ~0x00ff00ffU) | (Rx > MTK_SD_FIFO_BYTES ? MTK_SD_FIFO_BYTES : Rx) |
               (FifoTxHeld << 16U);
    }
    if (Offset == MTK_SD_FIFO_RX) {
        ULONG Word;
        CHECK((Registers[MSDC_CFG / 4] & MSDC_CFG_PIO) != 0 && FifoRxRead + 4U <= FifoRxBytes);
        if (FifoRxRead + 4U > FifoRxBytes) {
            return 0;
        }
        Word = (ULONG)FifoRx[FifoRxRead] | ((ULONG)FifoRx[FifoRxRead + 1] << 8) |
               ((ULONG)FifoRx[FifoRxRead + 2] << 16) | ((ULONG)FifoRx[FifoRxRead + 3] << 24);
        FifoRxRead += 4U;
        return Word;
    }
    return Registers[Offset / 4];
}

/* Card model for block request recovery: with CardModel set, the card
 * answers CMD13 with its state (READY_FOR_DATA in TRAN) and CMD12 by leaving
 * DATA or RCV for TRAN; StatusTimeouts makes that many CMD13 time out. */
static BOOLEAN CardModel;
static ULONG CardState = SD_STATE_TRAN, StatusTimeouts, StatusQueries, StopsSent;

static void
AnswerRecoveryCommand(ULONG Index)
{
    if (Index == 13U) {
        ++StatusQueries;
        CHECK(Registers[TEST_ARGUMENT / 4] == ((ULONG)Slot->Rca << 16) && Slot->Rca != 0);
        if (StatusTimeouts != 0) {
            --StatusTimeouts;
            Registers[MSDC_INT / 4] |= MTK_SD_COMMAND_IRQ_TIMEOUT;
            return;
        }
        Registers[TEST_RESPONSE / 4] = (CardState << 9) |
                                       (CardState == SD_STATE_TRAN ? SD_R1_READY_FOR_DATA : 0U);
    } else {
        ++StopsSent;
        Registers[TEST_RESPONSE / 4] = CardState << 9;
        if (CardState == SD_STATE_DATA || CardState == SD_STATE_RCV) {
            CardState = SD_STATE_TRAN;
        }
    }
    Registers[MSDC_INT / 4] |= MTK_SD_COMMAND_IRQ_READY;
}

void
SdPortWriteRegisterUlong(PVOID Base, ULONG Offset, ULONG Data)
{
    if (Base == Top) {
        /* EMMC_TOP hangs on the MSDC1 clocks; a dump copy has no mapping. */
        CHECK((Offset == 0 || Offset == 4U) && Hclk && Source && !Slot->CrashdumpMode);
        Top[Offset / 4] = Data;
        return;
    }
    CHECK(Base == Registers && (Offset & 3U) == 0 && Offset < MSDC1_REGISTER_BYTES && Hclk);
    ++MmioWrites;
    if (Offset == MSDC_INT) {
        if ((Data & MSDC_AUTO_STOP_OK) && DelayOnAutoStopAckUs) {
            Now += DelayOnAutoStopAckUs * 10ULL;
            DelayOnAutoStopAckUs = 0;
        }
        Registers[Offset / 4] &= ~Data;
        return;
    }
    if (Offset == MSDC_CFG) {
        if ((Data & (1U << 2)) != 0 && ResetsLost != 0) {
            --ResetsLost;
        } else if ((Data & (1U << 2)) != 0) {
            StopStuck = FALSE;
            Registers[TEST_DMA_CONTROL / 4] &= ~2U;
            Registers[MSDC_DMA_CFG / 4] &= ~1U;
            SimAbort();
        }
        Data &= ~TEST_CLK_STABLE;
        if ((Data & (1U << 2)) != 0 && ResetsStuck != 0) {
            --ResetsStuck;
        } else {
            Data &= ~(1U << 2);
        }
    } else if (Offset == 0x014U) {
        FifoClears += (Data & MTK_SD_FIFO_CLEAR) != 0;
        if (SimOn && (Data & MTK_SD_FIFO_CLEAR) != 0) {
            SimAbort();
        }
        Data &= ~(1U << 31);
    } else if (Offset == MTK_SD_FIFO_TX) {
        CHECK((Registers[MSDC_CFG / 4] & MSDC_CFG_PIO) != 0 && FifoTxBytes + 4U <= sizeof(FifoTx));
        if (FifoTxBytes + 4U <= sizeof(FifoTx)) {
            for (ULONG I = 0; I < 4U; ++I) {
                FifoTx[FifoTxBytes + I] = (UCHAR)(Data >> (8U * I));
            }
            FifoTxBytes += 4U;
        }
        return;
    } else if (Offset == TEST_COMMAND) {
        CHECK(Source && Slot->Power.Settled && Slot->CardClockHz != 0);
        ++Commands;
        if (SimOn) {
            Registers[Offset / 4] = Data;
            SimCommand(Data);
            return;
        }
        if (FifoRxArrive != 0) {
            FifoRxBytes = FifoRxArrive;
            FifoRxArrive = 0;
        }
        if (CardModel && ((Data & 0x3fU) == 12U || (Data & 0x3fU) == 13U)) {
            Registers[Offset / 4] = Data;
            AnswerRecoveryCommand(Data & 0x3fU);
            return;
        }
    } else if (Offset == TEST_DMA_CONTROL && (Data & 1U)) {
        CHECK(Source && Slot->Power.Settled && (Registers[MSDC_CFG / 4] & MSDC_CFG_PIO) == 0);
        CHECK(SimOn || (Registers[TEST_DMA_ADDRESS / 4] == DmaTableAddress && (DmaTable[0] & 1U) != 0));
        if (SimOn) {
            SimStartDma();
        } else if (!Slot->CrashdumpMode && (Registers[TEST_COMMAND / 4] & (1U << 13)) != 0) {
            CHECK(PendingWriteBytes > 0 && PendingWriteBytes <= SD_MAX_DATA_BYTES);
            CHECK(SameBytes(Common + SD_BUFFER_OFFSET, WriteBuffer + 1, PendingWriteBytes));
            PendingWriteBytes = 0;
        }
        ++Starts;
        Registers[MSDC_DMA_CFG / 4] |= 1U;
        Data &= ~1U;
    } else if (Offset == TEST_DMA_CONTROL && (Data & 2U)) {
        ++Stops;
        Registers[MSDC_INT / 4] |= AutoStopDuringDmaStop;
        AutoStopDuringDmaStop = 0;
        if (StopStuck) {
            StopAt = Now;
        } else {
            Registers[MSDC_DMA_CFG / 4] &= ~1U;
            Data &= ~2U;
        }
    }
    Registers[Offset / 4] = Data;
}

void
SdPortWait(ULONG Microseconds)
{
    /* The live slot must leave the spin lock before stalling the CPU. */
    CHECK((Irql < DISPATCH_LEVEL || Slot->CrashdumpMode) && !Locked);
    Now += Microseconds * 10ULL;
    /* sdport SdhostWait: a stall up to 50 us or from DISPATCH_LEVEL on, else
     * a wait with a timeout, which ends with a clock tick. */
    if (Irql < DISPATCH_LEVEL && Microseconds > 50U) {
        Now += TEST_TICK_100NS - 1U - (Now + TEST_TICK_100NS - 1U) % TEST_TICK_100NS;
    }
}


static void
Tick(ULONG Milliseconds)
{
    Now += Milliseconds * 10000ULL;
    CHECK(Irql == PASSIVE_LEVEL);
    if (Timer || Queued) {
        Irql = DISPATCH_LEVEL;
        if (Timer && Slot->PollTimer != NULL) {
            const LONG Wakes = Slot->PollWakes;
            Timer = FALSE;
            HrCallback((PEX_TIMER)&HrToken, HrContext);
            CHECK(Queued && Slot->PollWakes == Wakes + 1);
        }
        Timer = Queued = FALSE;
        TimerDpc(&Slot->Dpc, TimerContext, NULL, NULL);
        Irql = PASSIVE_LEVEL;
    }
}

static NTSTATUS
Issue(void)
{
    NTSTATUS Status;
    Irql = DISPATCH_LEVEL;
    Status = Api.IssueRequest(Slot, &Request);
    Irql = PASSIVE_LEVEL;
    return Status;
}

/* Synchronous failure in SlotIssueRequest must complete via SdPortCompleteRequest
 * and return STATUS_PENDING so sdport cancels Request->TimeoutTimer cleanly. */
static BOOLEAN
IssueRejected(PSDPORT_REQUEST Which, NTSTATUS Expected)
{
    const ULONG Before = Completions;
    NTSTATUS Status;
    Irql = DISPATCH_LEVEL;
    Status = Api.IssueRequest(Slot, Which);
    Irql = PASSIVE_LEVEL;
    return Status == STATUS_PENDING && Completions == Before + 1 &&
           Completed == Which && CompletionStatus == Expected &&
           Slot->ActiveRequest != Which;
}

/* SdResetHost asks the card for its state (CMD13) after a failed request. */
static NTSTATUS
Bus(SDPORT_BUS_OPERATION_TYPE Type, ULONG Value)
{
    SDPORT_BUS_OPERATION Operation = {0};
    const BOOLEAN Model = CardModel;
    NTSTATUS Status;
    Operation.Type = Type;
    switch (Type) {
    case SdSetClock: Operation.Parameters.FrequencyKhz = Value; break;
    case SdSetPower: Operation.Parameters.PowerEnabled = (BOOLEAN)Value; break;
    case SdSetVoltage: Operation.Parameters.Voltage = (SDPORT_BUS_VOLTAGE)Value; break;
    case SdSetBusWidth: Operation.Parameters.BusWidth = (SDPORT_BUS_WIDTH)Value; break;
    case SdSetBusSpeed: Operation.Parameters.BusSpeed = (SDPORT_BUS_SPEED)Value; break;
    case SdSetSignalingVoltage: Operation.Parameters.SignalingVoltage = (SDPORT_SIGNALING_VOLTAGE)Value; break;
    case SdResetHost: Operation.Parameters.ResetType = (SDPORT_RESET_TYPE)Value; CardModel = !SimOn; break;
    default: break;
    }
    Status = Api.IssueBusOperation(Slot, &Operation);
    CardModel = Model;
    return Status;
}

static NTSTATUS
Initialize(ULONGLONG Base, ULONG RegisterBytes, BOOLEAN Dump)
{
    PHYSICAL_ADDRESS Address;
    Address.QuadPart = Base;
    return Api.Initialize(Slot, Address, Registers, RegisterBytes, Dump);
}

static void
Setup(void)
{
    PSDPORT_SLOT_EXTENSION Extension = (PSDPORT_SLOT_EXTENSION)SlotStorage;
    Slot = (MTK_SD_SLOT *)Extension->PrivateExtension;
    Extension->Miniport = &Miniport;
    Miniport.SlotExtensionList[0] = Extension;
    Miniport.ConfigurationInfo.DeviceObject = &Fdo;
    Miniport.ConfigurationInfo.BusType = SdBusTypeAcpi;
    Adapter.DmaOperations = &DmaOperations;
    DmaOperations.AllocateCommonBuffer = AllocateCommon;
    DmaOperations.FreeCommonBuffer = FreeCommon;
    DmaOperations.PutDmaAdapter = PutAdapter;
    Card = TRUE;
    Pdo.StackSize = 1;
    PendingIo = TRUE;
    Now = 1;
    Registers[MSDC_PS / 4] = MSDC_DAT0;
}

static void CardDetectInterrupt(void);

static void
CheckResources(void)
{
    SDPORT_CAPABILITIES Capabilities;
    UCHAR Count = 0;
    ULONG IoctlBefore, MarksBefore;
    CHECK(DriverEntry(&Fdo, NULL) == STATUS_SUCCESS);
    CHECK(Api.PrivateExtensionSize == sizeof(*Slot) && Api.CrashdumpSupported);
    CHECK(Api.GetSlotCount(&Miniport, &Count) == STATUS_SUCCESS && Count == 1);
    Api.GetSlotCapabilities(Slot, &Capabilities);
    CHECK(Capabilities.MaximumOutstandingRequests == 1 && Capabilities.MaximumBlockSize == 512);
    CHECK(Capabilities.Supported.Voltage33V && !Capabilities.Supported.Voltage18V &&
          Capabilities.Supported.ScatterGatherDma && Capabilities.Supported.Address64Bit &&
          Capabilities.Supported.HighSpeed && Capabilities.Supported.AutoCmd12);
    /* sdport takes a card into SDR104 or SDR50 only when it offers them, which
     * one at 3.3 V does not, and never switches the voltage itself. The dump
     * copy drops SDR50 only with TuningForSDR50 set (SdhostDumpOpen). */
    CHECK(Capabilities.Supported.SDR50 && Capabilities.Supported.SDR104 && Capabilities.Supported.TuningForSDR50 &&
          !Capabilities.Supported.DDR50 && !Capabilities.Supported.SignalingVoltage18V);
    CHECK(Capabilities.Supported.SaveContext && Api.SaveContext != NULL && Api.RestoreContext != NULL);
    CHECK(Capabilities.Flags.UsePioForRead && Capabilities.Flags.UsePioForWrite);
    /* One map register's worth of dump descriptor buffer holds the chain of
     * the largest dump transfer. */
    CHECK(Capabilities.DmaDescriptorSize == MTK_SD_DUMP_TABLE_BYTES &&
          Capabilities.PioTransferMaxThreshold <= SD_DUMP_PIO_BYTES);
    CHECK(!Api.GetWriteProtectState(Slot));
    CHECK(Initialize(0x11230000, MSDC1_REGISTER_BYTES, FALSE) == STATUS_DEVICE_CONFIGURATION_ERROR);
    CHECK(LastSdInitStage == SdInitResources && LastSdInitDetail == 2 &&
          LastSdInitStatus == (ULONG)STATUS_DEVICE_CONFIGURATION_ERROR);
    CHECK(Initialize(MSDC1_BASE, 0x800, FALSE) == STATUS_DEVICE_CONFIGURATION_ERROR);
    CHECK(LastSdInitStage == SdInitResources && LastSdInitDetail == 4);
    /* A dump slot checks the same window, at HIGH_LEVEL, without ACPI. */
    MarksBefore = Marks;
    Irql = HIGH_LEVEL;
    CHECK(Initialize(0x11230000, MSDC1_REGISTER_BYTES, TRUE) == STATUS_DEVICE_CONFIGURATION_ERROR);
    CHECK(Initialize(MSDC1_BASE, 0x800, TRUE) == STATUS_DEVICE_CONFIGURATION_ERROR);
    Irql = PASSIVE_LEVEL;
    CHECK(References == 0 && Allocations == 0 && Marks == MarksBefore);
    ShortMap = TRUE;
    CHECK(Initialize(MSDC1_BASE, MSDC1_REGISTER_BYTES, FALSE) == STATUS_INSUFFICIENT_RESOURCES);
    CHECK(Allocations == 0 && Frees == 0 && AdapterPuts == 1 && References == 0);
    CHECK(LastSdInitStage == SdInitDma && LastSdInitStatus == (ULONG)STATUS_INSUFFICIENT_RESOURCES);
    ShortMap = FALSE;
    BadAddress = TRUE;
    CHECK(Initialize(MSDC1_BASE, MSDC1_REGISTER_BYTES, FALSE) == STATUS_DEVICE_CONFIGURATION_ERROR);
    CHECK(Frees == 1 && AdapterPuts == 2 && References == 0);
    BadAddress = FALSE;
    /* Firmware left an MSDC1 source enabled and pending on the level line:
     * Initialize opens the bus clock (SCOP(0)) and masks and clears it
     * before the port connects the interrupt. */
    Registers[MSDC_INTEN / 4] = 0x5U;
    Registers[MSDC_INT / 4] = 0x7U;
    CHECK(Initialize(MSDC1_BASE, MSDC1_REGISTER_BYTES, FALSE) == STATUS_SUCCESS);
    CHECK(Slot->CardPresent && References == 1 && Waits == 2 && RailCalls == 0);
    CHECK(Slot->HostClockOpen && Hclk && Writes[0] == 1 && !Slot->HostReady);
    CHECK(TopMaps == 1 && Slot->TopRegisters == Top && Slot->ModeLimit == SdModeSdr104);
    CHECK(Registers[MSDC_INTEN / 4] == 0 && Registers[MSDC_INT / 4] == 0);
    CHECK(LastSdInitStage == SdInitCardDetect && LastSdInitDetail == 1 &&
          LastSdInitStatus == (ULONG)STATUS_SUCCESS);
    CHECK(!Api.GetWriteProtectState(Slot));
    BadOutput = TRUE;
    CHECK(Api.GetCardDetectState(Slot) && !Slot->CardRemoved);
    BadOutput = FALSE;
    UnknownCardState = TRUE;
    CHECK(Api.GetCardDetectState(Slot) && !Slot->CardRemoved && !Api.GetWriteProtectState(Slot));
    UnknownCardState = FALSE;
    IoctlBefore = IoctlAllocations;
    PendingIo = FALSE;
    CHECK(Api.GetCardDetectState(Slot) &&
          IoctlAllocations == IoctlBefore + 1 && IoctlFrees == IoctlAllocations);
    PendingIo = TRUE;
    CardDetectInterrupt();
    PendingIo = FALSE;
}

static void
CardDetectInterrupt(void)
{
    ULONG Reads = MmioReads;
    ULONG WritesBefore = MmioWrites;
    ULONG Before = Completions, WaitsBefore = Waits;
    ULONG ReadsAfterDetect, WritesAfterDetect, WaitsAfterDetect;
    ULONG Events = 0xaaaaaaaaU;
    ULONG Errors = 0xbbbbbbbbU;
    BOOLEAN Changed = FALSE;
    BOOLEAN Sdio = TRUE;
    BOOLEAN Tuning = TRUE;
    NTSTATUS State;


    /*
     * sdport.sys connects the ACPI GpioInt for GPIO7 to its own ISR, which only
     * queues SDPORT's card-detect work. The miniport callback runs only for the
     * MSDC1 line; with no MSDC1 source enabled (Initialize masked what firmware
     * left) it declines after reading MSDC_INTEN, and writes nothing.
     */
    Irql = (KIRQL)4; // Model the host DIRQL callback.
    CHECK(!Api.Interrupt(Slot, &Events, &Errors, &Changed, &Sdio, &Tuning));
    CHECK(Events == 0 && Errors == 0 && !Changed && !Sdio && !Tuning);
    CHECK(MmioReads == Reads + 1 && MmioWrites == WritesBefore && Completions == Before);

    /* SDPORT's passive card-state method samples GPIO7 once. */
    Irql = PASSIVE_LEVEL;
    State = Api.GetCardDetectState(Slot) ? STATUS_SUCCESS : STATUS_NO_MEDIA_IN_DEVICE;
    CHECK(State == STATUS_SUCCESS && Waits == WaitsBefore + 1);
    /* A low sample is reported and nothing more: it removes no card that
     * still answers (mmc_detect_card_removed). CardPulled has the next power-on. */
    Card = FALSE;
    CHECK(!Api.GetCardDetectState(Slot) && !Slot->CardPresent && !Slot->CardRemoved &&
          !Api.GetWriteProtectState(Slot));
    CHECK(Waits == WaitsBefore + 2);
    CHECK(IssueRejected(&Request, STATUS_DEVICE_NOT_READY));
    Card = TRUE;
    CHECK(Api.GetCardDetectState(Slot) && Slot->CardPresent && !Slot->CardRemoved && Slot->CardOut);
    Slot->CardOut = FALSE;
    CHECK(!Api.GetWriteProtectState(Slot) && IssueRejected(&Request, STATUS_DEVICE_NOT_READY));
    CHECK(Waits == WaitsBefore + 3);
    ReadsAfterDetect = MmioReads;
    WritesAfterDetect = MmioWrites;
    WaitsAfterDetect = Waits;
    Before = Completions;

    /* Removal also declines the controller callback, writing nothing to MSDC1. */
    Events = Errors = 0xdeadbeefU;
    Changed = Sdio = Tuning = TRUE;
    Slot->Removing = TRUE;
    CHECK(!Api.Interrupt(Slot, &Events, &Errors, &Changed, &Sdio, &Tuning));
    CHECK(Events == 0 && Errors == 0 && !Changed && !Sdio && !Tuning);
    Slot->Removing = FALSE;
    CHECK(MmioReads == ReadsAfterDetect + 1 && MmioWrites == WritesAfterDetect &&
          Waits == WaitsAfterDetect && Completions == Before);
}

static void
PowerAndReset(void)
{
    CHECK(Bus(SdSetClock, 400) == STATUS_SUCCESS);
    CHECK(Bus(SdSetVoltage, SdBusVoltage18) == STATUS_NOT_SUPPORTED);
    MethodFault = 3; /* SCOP(2) */
    NTSTATUS FailedPower = Bus(SdSetPower, TRUE);
    CHECK(FailedPower == STATUS_DEVICE_NOT_READY);
    CHECK(!Slot->HostReady);
    CHECK(RailCalls == 0);
    MethodFault = 0;
    CHECK(Bus(SdSetPower, TRUE) == STATUS_SUCCESS && Slot->Power.Settled && RailCalls == 1);
    CHECK(Slot->CardClockHz == 382352 && Hclk && Source && PadWrites == 1);
    CHECK((Registers[MSDC_CFG / 4] & MSDC_CARD_CLOCK) != 0);
}

static void
ControllerInterrupt(void)
{
    ULONG Events, Errors, WritesBefore = MmioWrites;
    BOOLEAN Changed, Sdio, Tuning;

    /* The host polls with MSDC_INTEN zero; an MSDC1 interrupt is not ours. */
    CHECK(Slot->HostClockOpen && Hclk && Registers[MSDC_INTEN / 4] == 0);
    Irql = (KIRQL)4;
    CHECK(!Api.Interrupt(Slot, &Events, &Errors, &Changed, &Sdio, &Tuning));
    CHECK(Events == 0 && Errors == 0 && !Changed && !Sdio && !Tuning && MmioWrites == WritesBefore);

    /* A stale firmware source is masked and cleared, so the level line drops. */
    Registers[MSDC_INTEN / 4] = 0x5U;
    Registers[MSDC_INT / 4] = 0x7U;
    CHECK(Api.Interrupt(Slot, &Events, &Errors, &Changed, &Sdio, &Tuning));
    CHECK(Events == 0 && Errors == 0 && !Changed && !Sdio && !Tuning);
    CHECK(Registers[MSDC_INTEN / 4] == 0 && Registers[MSDC_INT / 4] == 0x2U);
    CHECK(!Api.Interrupt(Slot, &Events, &Errors, &Changed, &Sdio, &Tuning));
    Registers[MSDC_INT / 4] = 0;

    /* While removing, an armed line is still masked (an unclaimed level line
     * storms), but the slot DPC is not woken. */
    Registers[MSDC_INTEN / 4] = MTK_SD_COMMAND_IRQ_MASK;
    Registers[MSDC_INT / 4] = MTK_SD_COMMAND_IRQ_READY;
    Slot->Removing = TRUE;
    CHECK(Api.Interrupt(Slot, &Events, &Errors, &Changed, &Sdio, &Tuning) && !Queued);
    CHECK(Registers[MSDC_INTEN / 4] == 0 && Registers[MSDC_INT / 4] == MTK_SD_COMMAND_IRQ_READY);
    Slot->Removing = FALSE;
    Registers[MSDC_INTEN / 4] = 0;
    Registers[MSDC_INT / 4] = 0;
    /* With the bus clock closed the ISR never touches MSDC1. */
    WritesBefore = MmioWrites;
    Slot->HostClockOpen = FALSE;
    CHECK(!Api.Interrupt(Slot, &Events, &Errors, &Changed, &Sdio, &Tuning) && MmioWrites == WritesBefore);
    Slot->HostClockOpen = TRUE;
    Irql = PASSIVE_LEVEL;
}

/* A failed completion check names the line of its caller. */
#define CHECK_AT(Line, Condition) do { \
    ++MtkSdAssertionCount; \
    if (!(Condition) && Failure == 0) { Failure = (Line); } \
} while (0)

static void
CheckCompletionAt(ULONG Line, ULONG Before, NTSTATUS Status)
{
    CHECK_AT(Line, Completions == Before + 1 && Completed == &Request && CompletionStatus == Status);
    Tick(1);
    CHECK_AT(Line, Completions == Before + 1);
}
#define CheckCompletion(Before, Status) CheckCompletionAt(__LINE__, (Before), (Status))

static void
Command(UCHAR Index, SDPORT_RESPONSE_TYPE Response)
{
    RtlZeroMemory(&Request, sizeof(Request));
    Request.Type = SdRequestTypeCommandNoTransfer;
    Request.Command.TransferType = SdTransferTypeNone;
    Request.Command.Index = Index;
    Request.Command.ResponseType = Response;
}

static const SD_NOTE *LastNote(void);

static void
CheckCommands(void)
{
    ULONG Before = Completions;
    ULONG Response;
    Command(8, SdResponseTypeR1);
    Request.Command.Argument = 0x1AA;
    CHECK(Issue() == STATUS_PENDING);
    UnknownCardState = TRUE;
    CHECK(Api.GetCardDetectState(Slot) && Slot->ActiveRequest == &Request &&
          !Slot->CardRemoved && Completions == Before);
    UnknownCardState = FALSE;
    CHECK(Api.GetCardDetectState(Slot));
    CHECK(IssueRejected(&Other, STATUS_DEVICE_BUSY));
    Before = Completions;
    Tick(1);
    CHECK(Completions == Before);
    Registers[TEST_RESPONSE / 4] = 0x1AA;
    Registers[MSDC_INT / 4] = MTK_SD_COMMAND_IRQ_READY;
    Tick(1);
    CheckCompletion(Before, STATUS_SUCCESS);
    Api.GetResponse(Slot, &Request.Command, &Response);
    CHECK(Response == 0x1AA && Registers[MSDC_INT / 4] == 0);

    Before = Completions;
    Command(7, SdResponseTypeR1B);
    Registers[MSDC_PS / 4] = 0;
    CHECK(Issue() == STATUS_PENDING);
    Registers[MSDC_INT / 4] = MTK_SD_COMMAND_IRQ_READY;
    Tick(1);
    CHECK(Completions == Before && Slot->Command.Phase == MtkSdCommandCardBusy);
    Registers[MSDC_PS / 4] = MSDC_DAT0;
    Tick(1);
    CheckCompletion(Before, STATUS_SUCCESS);

    /* A command without data is sent again up to MMC_CMD_RETRIES times
     * (core.h:18) before its error goes to SDPORT, which gives the disk up. */
    Before = Completions;
    ULONG PreviousCommands = Commands;
    Command(13, SdResponseTypeR1);
    CHECK(Issue() == STATUS_PENDING);
    for (ULONG Try = 1; Try <= 3U; ++Try) {
        Registers[MSDC_INT / 4] = MTK_SD_COMMAND_IRQ_READY | MTK_SD_COMMAND_IRQ_CRC;
        Tick(1);
        CHECK(Completions == Before && Commands == PreviousCommands + Try &&
              LastNote()->Status == (ULONG)STATUS_CRC_ERROR &&
              LastNote()->Value == (SD_NOTE_RESENT | (Try << 8) | 13U));
        Tick(1);
        CHECK(Completions == Before && Commands == PreviousCommands + Try + 1U &&
              (Registers[TEST_COMMAND / 4] & 0x3fU) == 13U);
    }
    Registers[MSDC_INT / 4] = MTK_SD_COMMAND_IRQ_READY | MTK_SD_COMMAND_IRQ_CRC;
    Tick(1);
    CheckCompletion(Before, STATUS_CRC_ERROR);

    PreviousCommands = Commands;
    CHECK(Api.IssueRequest(Slot, NULL) == STATUS_INVALID_PARAMETER);
    Command(24, SdResponseTypeR1);
    CHECK(IssueRejected(&Request, STATUS_INVALID_PARAMETER));
    /* Only the commands that change the card for good are refused. */
    for (UCHAR Index = 26; Index <= 29; ++Index) {
        Command(Index, SdResponseTypeR1);
        Request.Command.Class = SdCommandClassStandard;
        CHECK(IssueRejected(&Request, STATUS_NOT_SUPPORTED));
    }
    CHECK(Commands == PreviousCommands);
    /* An SDIO write (CMD52, R/W flag set) goes to the card like any other command. */
    Before = Completions;
    Command(52, SdResponseTypeR5);
    Request.Command.Argument = 1U << 31;
    CHECK(Issue() == STATUS_PENDING && Commands == PreviousCommands + 1);
    Registers[TEST_RESPONSE / 4] = 0x1000;
    Registers[MSDC_INT / 4] = MTK_SD_COMMAND_IRQ_READY;
    Tick(1);
    CheckCompletion(Before, STATUS_SUCCESS);
    Registers[TEST_RESPONSE / 4] = 0;
}

static const SD_NOTE *
LastNote(void)
{
    CHECK(Slot->Record.Count > 0);
    return &Slot->Record.Notes[(ULONG)(Slot->Record.Count - 1) % SD_NOTE_SLOTS];
}

/*
 * 11-30 device run: sdstor's first command, SEND_CID, never reached the slot;
 * sdport refused it (STATUS_ACCESS_DENIED) because MtkSd.inf gave it no
 * SdCmdFlags. With the INF table (CMD10 and CMD9 0x19) sdport sends CMD7 0
 * without a response, CMD10 with the RCA (R2) and CMD7 with the RCA (R1b).
 * sdstor (SdStorInitializeFdoDevice) reads PRV, OID and MID from bytes 6,
 * 12-13 and 14 of the R2 buffer, the SDHCI layout of CID bits 127:8. The CID
 * is that card's: MID fe, OID "42", name "SD", PRV 2.0, MDT 0x1a8. Each
 * success is noted with its full 32-bit response.
 */
static void
IdentifyInStandby(void)
{
    static const ULONG Bank[4] = {0xeb01a877U, 0x20123456U, 0x44000000U, 0xfe343253U};
    UCHAR Cid[16];
    ULONG Before = Completions;
    ULONG I;

    Command(7, SdResponseTypeNone);
    CHECK(Issue() == STATUS_PENDING);
    CHECK(Registers[TEST_COMMAND / 4] == 7U && Registers[TEST_ARGUMENT / 4] == 0);
    Registers[TEST_RESPONSE / 4] = 0xffffffffU;
    Registers[MSDC_INT / 4] = MTK_SD_COMMAND_IRQ_READY;
    Tick(1);
    CheckCompletion(Before, STATUS_SUCCESS);
    CHECK(LastNote()->Status == 7 && LastNote()->Value == 0);

    Before = Completions;
    Command(10, SdResponseTypeR2);
    Request.Command.Argument = 0x00010000U;
    CHECK(Issue() == STATUS_PENDING);
    CHECK(Registers[TEST_COMMAND / 4] == (10U | (2U << 7)) && Registers[TEST_ARGUMENT / 4] == 0x00010000U);
    for (I = 0; I < 4; ++I) {
        Registers[TEST_RESPONSE / 4 + I] = Bank[I];
    }
    Registers[MSDC_INT / 4] = MTK_SD_COMMAND_IRQ_READY;
    Tick(1);
    CheckCompletion(Before, STATUS_SUCCESS);
    RtlFillMemory(Cid, sizeof(Cid), 0xCC);
    Api.GetResponse(Slot, &Request.Command, Cid);
    CHECK(Cid[15] == 0 && Cid[14] == 0xfe && Cid[13] == 0x34 && Cid[12] == 0x32);
    CHECK(Cid[11] == 'S' && Cid[10] == 'D' && Cid[9] == 0 && Cid[8] == 0 && Cid[7] == 0);
    CHECK(Cid[6] == 0x20 && Cid[2] == 0xeb && Cid[1] == 0x01 && Cid[0] == 0xa8);
    CHECK(LastNote()->Status == 10 && LastNote()->Value == 0x56eb01a8U);

    Before = Completions;
    Command(7, SdResponseTypeR1B);
    Request.Command.Argument = 0x00010000U;
    CHECK(Issue() == STATUS_PENDING);
    CHECK(Registers[TEST_COMMAND / 4] == (7U | (7U << 7)) && Registers[TEST_ARGUMENT / 4] == 0x00010000U);
    for (I = 0; I < 4; ++I) {
        Registers[TEST_RESPONSE / 4 + I] = 0;
    }
    Registers[TEST_RESPONSE / 4] = 0x00000700U;
    Registers[MSDC_INT / 4] = MTK_SD_COMMAND_IRQ_READY;
    Tick(1);
    CheckCompletion(Before, STATUS_SUCCESS);
    CHECK(LastNote()->Status == 7 && LastNote()->Value == 0x700U);

    /* The full word survives: an R3 OCR keeps busy and CCS (bits 31 and 30). */
    Before = Completions;
    Command(41, SdResponseTypeR3);
    Request.Command.Class = SdCommandClassApp;
    Request.Command.Argument = 0x40ff8000U;
    CHECK(Issue() == STATUS_PENDING);
    Registers[TEST_RESPONSE / 4] = 0xc0ff8000U;
    Registers[MSDC_INT / 4] = MTK_SD_COMMAND_IRQ_READY;
    Tick(1);
    CheckCompletion(Before, STATUS_SUCCESS);
    CHECK(LastNote()->Status == 41 && LastNote()->Value == 0xc0ff8000U);
    Registers[TEST_RESPONSE / 4] = 0;
}

static void
PrepareErase(UCHAR Index, ULONG Argument, SDPORT_RESPONSE_TYPE Response)
{
    Command(Index, Response);
    Request.Command.Class = SdCommandClassStandard;
    Request.Command.Argument = Argument;
}

/* The pending command's response arrives; DAT0 decides whether R1b waits. */
static void
AnswerCommandAt(ULONG Line, ULONG Response, NTSTATUS Status)
{
    const ULONG Before = Completions;
    Registers[TEST_RESPONSE / 4] = Response;
    Registers[MSDC_INT / 4] = MTK_SD_COMMAND_IRQ_READY;
    Tick(1);
    CheckCompletionAt(Line, Before, Status);
}
#define AnswerCommand(Response, Status) AnswerCommandAt(__LINE__, (Response), (Status))

static void
EraseSequence(ULONG First, ULONG Last)
{
    PrepareErase(32, First, SdResponseTypeR1);
    CHECK(Issue() == STATUS_PENDING);
    CHECK(Registers[TEST_COMMAND / 4] == (32U | (1U << 7)) && Registers[TEST_ARGUMENT / 4] == First);
    AnswerCommand(0x900, STATUS_SUCCESS);
    PrepareErase(33, Last, SdResponseTypeR1);
    CHECK(Issue() == STATUS_PENDING);
    CHECK(Registers[TEST_COMMAND / 4] == (33U | (1U << 7)) && Registers[TEST_ARGUMENT / 4] == Last);
    AnswerCommand(0x900, STATUS_SUCCESS);
}

/*
 * Erase reaches the card (0.2.8.0 and older refused CMD32/33/38 as write
 * protected). sdstor.sys never erases an SD card itself: its TRIM flag (FDO
 * flag 0x10) comes only from an MMC EXT_CSD, so the trim property and the LBP
 * VPD page say no and SdStorScsiUnMap refuses UNMAP, and sdport completes
 * SDRF_ERASE_COMMAND without sending a command. CMD32/33/38 come from the
 * IOCTL_SFFDISK_DEVICE_COMMAND pass-through. CMD38 waits for DAT0 as Linux
 * does on MSDC, but no longer than SDPORT waits: its timer gives an SD card 1 s
 * for a command without data, CMD38 included (SdhostIssueRequest, 0x2d54:
 * 60 s are for MMC alone).
 */
static void
EraseRange(void)
{
    ULONGLONG Issued;
    ULONG Before;

    EraseSequence(0x1000, 0x1007);
    PrepareErase(38, 0, SdResponseTypeR1B);
    Issued = Now;
    CHECK(Issue() == STATUS_PENDING);
    CHECK(Registers[TEST_COMMAND / 4] == (38U | (7U << 7)) && Registers[TEST_ARGUMENT / 4] == 0);
    CHECK(Slot->Deadline == Issued + SD_PORT_COMMAND_100NS - SD_PORT_MARGIN_100NS);
    Before = Completions;
    Registers[MSDC_PS / 4] = 0;
    Registers[TEST_RESPONSE / 4] = 0x900;
    Registers[MSDC_INT / 4] = MTK_SD_COMMAND_IRQ_READY;
    Tick(1);
    CHECK(Completions == Before && Slot->Command.Phase == MtkSdCommandCardBusy);
    Tick(900);
    CHECK(Completions == Before && Slot->Command.Phase == MtkSdCommandCardBusy);
    Registers[MSDC_PS / 4] = MSDC_DAT0;
    Tick(1);
    CheckCompletion(Before, STATUS_SUCCESS);
    CHECK(LastNote()->Status == 38 && LastNote()->Value == 0x900U);

    /* Asked as R1, CMD38 still waits for busy (R1b); a card that keeps DAT0
     * low times out while SDPORT still takes the answer, and MSDC1 is reset. */
    EraseSequence(0x2000, 0x2000);
    PrepareErase(38, 0, SdResponseTypeR1);
    CHECK(Issue() == STATUS_PENDING && Registers[TEST_COMMAND / 4] == (38U | (7U << 7)));
    Before = Completions;
    Registers[MSDC_PS / 4] = 0;
    Registers[TEST_RESPONSE / 4] = 0x900;
    Registers[MSDC_INT / 4] = MTK_SD_COMMAND_IRQ_READY;
    Tick(949);
    CHECK(Completions == Before && Slot->Command.Phase == MtkSdCommandCardBusy);
    const ULONG ClearsBefore = FifoClears;
    Tick(1);
    CheckCompletion(Before, STATUS_IO_TIMEOUT);
    CHECK(FifoClears == ClearsBefore + 1 && LastNote()->Status == (ULONG)STATUS_IO_TIMEOUT);
    Registers[MSDC_PS / 4] = MSDC_DAT0;
    CHECK(Bus(SdResetHost, SdResetTypeCmd) == STATUS_SUCCESS);

    /* Only the card's real write protection refuses an erase: WP_ERASE_SKIP or
     * WP_VIOLATION in R1. Other R1 errors fail as data errors; the slot stays usable. */
    EraseSequence(0x3000, 0x3000);
    PrepareErase(38, 0, SdResponseTypeR1B);
    CHECK(Issue() == STATUS_PENDING);
    AnswerCommand(0x900 | SD_R1_WP_ERASE_SKIP, STATUS_MEDIA_WRITE_PROTECTED);
    PrepareErase(32, 0x3000, SdResponseTypeR1);
    CHECK(Issue() == STATUS_PENDING);
    AnswerCommand(0x900 | SD_R1_WP_VIOLATION, STATUS_MEDIA_WRITE_PROTECTED);
    PrepareErase(32, 0xfffffff0U, SdResponseTypeR1);
    CHECK(Issue() == STATUS_PENDING);
    AnswerCommand(0x900 | (1U << 31), STATUS_DEVICE_DATA_ERROR);
    Registers[TEST_RESPONSE / 4] = 0;
}

/* SDC_CFG_DTOC after a data request was issued: msdc_timeout_cal for the mmc
 * core's 100 ms read and 3 s write limits at the card clocks used here. A
 * reset leaves 3 (msdc_init_hw). */
static BOOLEAN
DataTimeoutSet(BOOLEAN Write)
{
    const ULONG Field = Registers[TEST_SDC_CFG / 4] >> 24;

    switch (Slot->CardClockHz) {
    case 382352:
    case 400000: return Field == (Write ? 1U : 0U);
    case 13000000: return Field == (Write ? 37U : 1U);
    case 24000000: return Field == (Write ? 69U : 2U);
    case 25000000: return Field == (Write ? 71U : 2U);
    case 48000000: return Field == (Write ? 143U : 4U);
    case 96000000:
    case 192000000: return Field == (Write ? 255U : Slot->CardClockHz == 96000000 ? 9U : 19U);
    default: return FALSE;
    }
}

static void
PrepareRead(USHORT Bytes, USHORT Blocks, BOOLEAN AutoStop)
{
    Command(Blocks == 1 ? 17 : 18, SdResponseTypeR1);
    Request.Type = SdRequestTypeCommandWithTransfer;
    Request.Command.TransferType = Blocks == 1 ? SdTransferTypeSingleBlock : SdTransferTypeMultiBlock;
    Request.Command.TransferMethod = SdTransferMethodPio;
    Request.Command.TransferDirection = SdTransferDirectionRead;
    Request.Command.BlockSize = Bytes;
    Request.Command.BlockCount = Blocks;
    Request.Command.DataBuffer = ReadBuffer + 1;
    Request.Command.UseAutoCmd12 = AutoStop;
    RtlFillMemory(ReadBuffer, (ULONG)Bytes * Blocks + 2U, 0xCC);
    for (ULONG Block = 0; Block < Blocks; ++Block) {
        for (ULONG Byte = 0; Byte < Bytes; ++Byte) {
            Common[SD_BUFFER_OFFSET + Block * Bytes + Byte] = (UCHAR)(Block + Byte);
        }
    }
}

static void
BeginRead(USHORT Bytes, USHORT Blocks, BOOLEAN AutoStop)
{
    ULONG Before = Completions;
    ULONG Started = Starts;
    PrepareRead(Bytes, Blocks, AutoStop);
    CHECK(Issue() == STATUS_PENDING && Starts == Started && DataTimeoutSet(FALSE));
    Registers[TEST_RESPONSE / 4] = 0;
    Registers[MSDC_INT / 4] = MTK_SD_COMMAND_IRQ_READY;
    Tick(1);
    CHECK(Completions == Before + 1 && Starts == Started + 1 && CompletionStatus == STATUS_SUCCESS);
    Request.Type = SdRequestTypeStartTransfer;
    CHECK(Issue() == STATUS_PENDING);
}

static void
SetWidthAfterAcmd42(void)
{
    const ULONG WidthRequest = (ULONG)SdSetBusWidth << 24;
    ULONG Before;
    ULONG CommandsBefore;
    LONG BusyRecord;
    const SD_NOTE *Note;

    /* The 12-05 trace ends with ACMD42 completion and bus operation
     * 0x06000000. First verify that width zero works with an idle host. */
    CHECK(Bus(SdSetBusWidth, SdBusWidthUndefined) == STATUS_SUCCESS);
    Command(55, SdResponseTypeR1);
    Request.Command.Argument = 0x00010000U;
    Registers[TEST_SDC_STS / 4] = TEST_SDC_CMD_BUSY;
    Before = Completions;
    CommandsBefore = Commands;
    BusyRecord = Slot->Record.Count;
    CHECK(Issue() == STATUS_PENDING && Commands == CommandsBefore);
    if (Failure != 0) {
        return;
    }
    Note = &Slot->Record.Notes[BusyRecord % SD_NOTE_SLOTS];
    CHECK(Note->Status == SD_NOTE_COMMAND_WAIT && Note->Value == 55);
    Note = &Slot->Record.Notes[(BusyRecord + 1) % SD_NOTE_SLOTS];
    CHECK(Note->Status == SD_NOTE_REQUEST_BUSY_SDC_STS && Note->Value == TEST_SDC_CMD_BUSY);
    Tick(1);
    CHECK(Timer && Commands == CommandsBefore && Completions == Before);
    Registers[TEST_SDC_STS / 4] = 0;
    Tick(1);
    CHECK(Commands == CommandsBefore + 1 && Completions == Before);
    BusyRecord = Slot->Record.Count;
    CHECK(IssueRejected(&Other, STATUS_DEVICE_BUSY) && Slot->Record.Count == BusyRecord + 2);
    Note = &Slot->Record.Notes[BusyRecord % SD_NOTE_SLOTS];
    CHECK(Note->Status == SD_NOTE_REQUEST_BUSY && Note->Value == SD_BUSY_ACTIVE_REQUEST);
    AnswerCommand(0x920, STATUS_SUCCESS);
    Command(42, SdResponseTypeR1);
    Request.Command.Class = SdCommandClassApp;
    CHECK(Issue() == STATUS_PENDING);
    Registers[TEST_SDC_STS / 4] = TEST_SDC_CMD_BUSY;
    AnswerCommand(0x900, STATUS_SUCCESS);
    CHECK(Slot->CardPresent && Slot->HostReady && Slot->Power.Settled && Slot->HostClockOpen);
    CHECK(LastNote()->Status == 42 && (Registers[TEST_SDC_STS / 4] & TEST_SDC_CMD_BUSY) != 0);

    /* The command bus is still busy just after the response.
     * msdc_set_buswidth does not wait for it. */
    const ULONGLONG WidthAt = Now;
    CHECK(Bus(SdSetBusWidth, SdBusWidthUndefined) == STATUS_SUCCESS);
    CHECK(Now == WidthAt && Slot->BusWidth == 1 &&
          (Registers[TEST_SDC_CFG / 4] & TEST_SDC_WIDTH_MASK) == 0);
    Registers[TEST_SDC_STS / 4] = 0;
    CHECK(LastNote()->Status == STATUS_SUCCESS && LastNote()->Value == WidthRequest);
    if (Failure != 0) {
        return;
    }

    Command(55, SdResponseTypeR1);
    Request.Command.Argument = 0x00010000U;
    CHECK(Issue() == STATUS_PENDING);
    AnswerCommand(0x920, STATUS_SUCCESS);
    PrepareRead(8, 1, TRUE);
    Request.Command.Index = 51;
    Request.Command.Class = SdCommandClassApp;
    CommandsBefore = Commands;
    Registers[TEST_SDC_STS / 4] = 1U; // SDCBUSY alone blocks the SCR data command.
    /* No data request yet: the data timeout is still the reset value, and
     * commands without data left it alone. It is set when the data command
     * goes out. */
    CHECK(Registers[TEST_SDC_CFG / 4] >> 24 == 3U);
    CHECK(Issue() == STATUS_PENDING && Commands == CommandsBefore && Slot->Dma.Phase == MtkSdDmaIdle);
    Tick(1);
    CHECK(Commands == CommandsBefore && Slot->Dma.Phase == MtkSdDmaIdle);
    CHECK(Registers[TEST_SDC_CFG / 4] >> 24 == 3U);
    Registers[TEST_SDC_STS / 4] = 0;
    Tick(1);
    CHECK(Commands == CommandsBefore + 1 && (Registers[TEST_COMMAND / 4] & (1U << 28)) == 0);
    CHECK(DataTimeoutSet(FALSE));
    AnswerCommand(0x900, STATUS_SUCCESS);
    Request.Type = SdRequestTypeStartTransfer;
    CHECK(Issue() == STATUS_PENDING);
    Before = Completions;
    Registers[MSDC_INT / 4] = MTK_SD_DMA_IRQ_COMPLETE;
    Tick(1);
    CheckCompletion(Before, STATUS_SUCCESS);
    for (ULONG Index = 0; Index < 8; ++Index) {
        CHECK(ReadBuffer[1 + Index] == Index);
    }
    CHECK(ReadBuffer[0] == 0xcc && ReadBuffer[9] == 0xcc);
}

static void
CheckCommandBusWait(void)
{
    ULONG Before, CommandsBefore;

    Command(55, SdResponseTypeR1);
    CHECK(Issue() == STATUS_PENDING);
    AnswerCommand(0x120, STATUS_SUCCESS);
    Command(41, SdResponseTypeR3);
    Request.Command.Class = SdCommandClassApp;
    Request.Command.Argument = 0x40ff8000U;
    Before = Completions;
    CommandsBefore = Commands;
    Registers[TEST_SDC_STS / 4] = TEST_SDC_CMD_BUSY;
    CHECK(Issue() == STATUS_PENDING && Slot->WaitingForBus);
    Tick(7);
    CHECK(Commands == CommandsBefore && Completions == Before);
    Registers[TEST_SDC_STS / 4] = 0;
    Tick(1);
    CHECK(!Slot->WaitingForBus && Commands == CommandsBefore + 1 && Completions == Before);
    AnswerCommand(0xc1ff8000U, STATUS_SUCCESS);

    /* A command bus that stays busy resets MSDC1 (msdc_cmd_is_ready,
     * msdc_reset_hw), and the command is tried again like one that timed out;
     * then the request fails, and the slot stays usable. */
    Command(55, SdResponseTypeR1);
    Before = Completions;
    CommandsBefore = Commands;
    ULONG ClearsBefore = FifoClears;
    Registers[TEST_SDC_STS / 4] = TEST_SDC_CMD_BUSY;
    CHECK(Issue() == STATUS_PENDING);
    for (ULONG Try = 1; Try <= 3U; ++Try) {
        Tick(19);
        CHECK(Slot->WaitingForBus && FifoClears == ClearsBefore + Try - 1U);
        Tick(1);
        CHECK(Slot->WaitingForBus && FifoClears == ClearsBefore + Try && Completions == Before);
    }
    Tick(20);
    CheckCompletion(Before, STATUS_IO_TIMEOUT);
    CHECK(FifoClears == ClearsBefore + 4U && !Slot->WaitingForBus &&
          Commands == CommandsBefore);
    Registers[TEST_SDC_STS / 4] = 0;
    Tick(1);
    CHECK(Completions == Before + 1 && Commands == CommandsBefore);
    CHECK(Bus(SdResetHost, SdResetTypeCmd) == STATUS_SUCCESS);

    Before = Completions;
    Registers[TEST_SDC_STS / 4] = TEST_SDC_CMD_BUSY;
    CHECK(Issue() == STATUS_PENDING);
    Registers[TEST_SDC_STS / 4] = 0;
    CHECK(Bus(SdResetHost, SdResetTypeCmd) == STATUS_SUCCESS);
    CHECK(Slot->ActiveRequest == NULL && Completions == Before);
    Tick(21);
    CHECK(!Slot->WaitingForBus && Completions == Before && Commands == CommandsBefore);

    /* SDCD low does not stop a request. */
    Registers[TEST_SDC_STS / 4] = TEST_SDC_CMD_BUSY;
    CHECK(Issue() == STATUS_PENDING);
    Card = FALSE;
    CHECK(!Api.GetCardDetectState(Slot));
    Registers[TEST_SDC_STS / 4] = 0;
    Tick(1);
    CHECK(!Slot->WaitingForBus && Commands == CommandsBefore + 1);
    AnswerCommand(0x120, STATUS_SUCCESS);
    Card = TRUE;
    CHECK(Api.GetCardDetectState(Slot));

    /* An unreadable SDC_STS fails the request and resets MSDC1. */
    ClearsBefore = FifoClears;
    Registers[TEST_SDC_STS / 4] = MAXULONG;
    CHECK(IssueRejected(&Request, STATUS_DEVICE_BUSY) && !Slot->WaitingForBus);
    CHECK(FifoClears == ClearsBefore + 1 && Slot->Command.Phase == MtkSdCommandIdle &&
          !Slot->Command.NeedsReset);
    Registers[TEST_SDC_STS / 4] = 0;
    CHECK(Bus(SdResetHost, SdResetTypeCmd) == STATUS_SUCCESS);
}

static void
CheckBusWidthFailures(void)
{
    const ULONG CommandsBefore = Commands;

    CHECK(Bus(SdSetBusWidth, SdBusWidth8Bit) == STATUS_NOT_SUPPORTED);
    /* msdc_set_buswidth writes the width whatever SDC_STS says and reads
     * nothing back, and no bus operation stops the commands after it. */
    Registers[TEST_SDC_STS / 4] = TEST_SDC_CMD_BUSY;
    CHECK(Bus(SdSetBusWidth, SdBusWidth4Bit) == STATUS_SUCCESS && Slot->BusWidth == 4 &&
          (Registers[TEST_SDC_CFG / 4] & TEST_SDC_WIDTH_MASK) == (1U << 16));
    Registers[TEST_SDC_STS / 4] = 0;
    CHECK(Bus(SdSetBusWidth, SdBusWidth1Bit) == STATUS_SUCCESS && Slot->BusWidth == 1 &&
          (Registers[TEST_SDC_CFG / 4] & TEST_SDC_WIDTH_MASK) == 0);
    Command(13, SdResponseTypeR1);
    CHECK(Issue() == STATUS_PENDING && Commands == CommandsBefore + 1);
    AnswerCommand(0x900, STATUS_SUCCESS);
}

static void
ReadAndStop(void)
{
    /* Host resets also stop DMA (msdc_reset_hw); count this transfer's stop only. */
    const ULONG StopsBefore = Stops;
    /* Successful block I/O is counted, not noted: 1 command and 128 blocks. */
    const LONG NotesBefore = Slot->Record.Count;
    const LONG RoutineBefore = Slot->Record.Routine;
    QueueIoSnapshot(Slot, SdIoNegotiated);
    const SD_IO_RECORD IoBefore = Slot->IoRecord;
    const ULONG IoWritesBefore = SdIoWrites;
    BeginRead(512, 128, TRUE);
    CHECK(Slot->IoActive && !Slot->IoWrite && Slot->IoIndex == 18 && Slot->IoBlocks == 128);
    const ULONG Before = Completions;
    Registers[MSDC_INT / 4] = MTK_SD_DMA_IRQ_COMPLETE;
    Registers[MSDC_PS / 4] = 0;
    Tick(1);
    CHECK(Completions == Before && ReadBuffer[1] == 0xCC && Stops == StopsBefore + 1);
    Registers[MSDC_INT / 4] = MSDC_AUTO_STOP_OK;
    Tick(1);
    CHECK(Completions == Before && ReadBuffer[1] == 0xCC);
    Registers[MSDC_PS / 4] = MSDC_DAT0;
    Tick(1);
    for (USHORT Block = 0; Block < 128; ++Block) {
        CHECK(Completions == Before + Block + 1);
        CHECK(CompletionStatus == (Block == 127 ? STATUS_SUCCESS : STATUS_MORE_PROCESSING_REQUIRED));
        CHECK(Request.Command.BlockCount == 127 - Block);
        for (USHORT I = 0; I < 512; ++I) {
            CHECK(ReadBuffer[1 + Block * 512 + I] == (UCHAR)(Block + I));
        }
        if (Block != 127) {
            CHECK(ReadBuffer[1 + (Block + 1) * 512] == 0xCC && Issue() == STATUS_PENDING);
            Tick(0);
        }
    }
    CHECK(ReadBuffer[0] == 0xCC && ReadBuffer[1 + 128 * 512] == 0xCC);
    CHECK(Slot->Dma.Phase == MtkSdDmaIdle && Slot->DataBytes == 0 && !Timer && !Queued);
    CHECK(Slot->Record.Count == NotesBefore && Slot->Record.Routine == RoutineBefore + 129);
    /* Normal I/O updates RAM totals without another registry write. */
    CHECK(!Slot->IoActive && Slot->IoRecord.ReadCommands == IoBefore.ReadCommands + 1 &&
          Slot->IoRecord.ReadBlocks == IoBefore.ReadBlocks + 128 &&
          Slot->IoRecord.Rounds == IoBefore.Rounds + 128 && Slot->IoRecord.Errors == IoBefore.Errors &&
          Slot->IoRecord.WriteCommands == IoBefore.WriteCommands && Slot->IoRecord.Passes > IoBefore.Passes &&
          Slot->IoRecord.ReadUs == IoBefore.ReadUs + 4000U && Slot->IoRecord.MaxIndex == 18);
    CHECK(SdIoWrites == IoWritesBefore && LastSdIo.Version == 5 &&
          LastSdIo.ClockKhz == Slot->CardClockHz / 1000U &&
          LastSdIo.BusWidth == Slot->BusWidth && LastSdIo.RecordWrites == Slot->IoRecord.RecordWrites);
    CHECK(IssueRejected(&Request, STATUS_INVALID_PARAMETER));
}


/* Interrupt-driven read: the response phase arms only the command sources,
 * the ISR masks the line and wakes the DPC without touching the status bits,
 * the DPC consumes them and arms the data sources, and an idle slot leaves
 * MSDC_INTEN zero. No poll timer expiry is needed on the way. */
static void
InterruptWake(void)
{
    ULONG Events, Errors;
    BOOLEAN Changed, Sdio, Tuning;
    const LONG IrqBefore = Slot->Interrupts;
    const LONG WakesBefore = Slot->PollWakes;
    const ULONG Before = Completions, Started = Starts;

    PrepareRead(512, 8, TRUE);
    CHECK(Issue() == STATUS_PENDING && Starts == Started);
    CHECK(Registers[MSDC_INTEN / 4] == MTK_SD_COMMAND_IRQ_MASK && Timer && LastDue == -SD_FALLBACK_100NS);
    Registers[TEST_RESPONSE / 4] = 0;
    Registers[MSDC_INT / 4] = MTK_SD_COMMAND_IRQ_READY;
    Irql = (KIRQL)4;
    CHECK(Api.Interrupt(Slot, &Events, &Errors, &Changed, &Sdio, &Tuning));
    Irql = PASSIVE_LEVEL;
    CHECK(Events == 0 && Errors == 0 && !Changed && !Sdio && !Tuning && Queued);
    CHECK(Registers[MSDC_INTEN / 4] == 0 && Registers[MSDC_INT / 4] == MTK_SD_COMMAND_IRQ_READY);
    CHECK(Slot->Interrupts == IrqBefore + 1);
    Timer = FALSE; /* run the woken DPC, not the fallback expiry */
    Tick(0);
    CHECK(Completions == Before + 1 && CompletionStatus == STATUS_SUCCESS && Starts == Started + 1);
    CHECK(Registers[MSDC_INT / 4] == 0 && Slot->Dma.Phase == MtkSdDmaRunning);
    CHECK(Registers[MSDC_INTEN / 4] == (MTK_SD_DMA_IRQ_MASK | MSDC_AUTO_STOP_MASK) &&
          LastDue == -SD_FALLBACK_100NS);
    Request.Type = SdRequestTypeStartTransfer;
    CHECK(Issue() == STATUS_PENDING);
    Registers[MSDC_INT / 4] = MTK_SD_DMA_IRQ_COMPLETE | MSDC_AUTO_STOP_OK;
    Registers[MSDC_PS / 4] = MSDC_DAT0;
    Irql = (KIRQL)4;
    CHECK(Api.Interrupt(Slot, &Events, &Errors, &Changed, &Sdio, &Tuning));
    Irql = PASSIVE_LEVEL;
    CHECK(Queued && Registers[MSDC_INTEN / 4] == 0 && Slot->Interrupts == IrqBefore + 2);
    Timer = FALSE;
    Tick(0);
    for (USHORT Block = 0; Block < 8; ++Block) {
        CHECK(Completions == Before + 2 + Block);
        CHECK(CompletionStatus == (Block == 7 ? STATUS_SUCCESS : STATUS_MORE_PROCESSING_REQUIRED));
        for (USHORT I = 0; I < 512; ++I) {
            CHECK(ReadBuffer[1 + Block * 512 + I] == (UCHAR)(Block + I));
        }
        if (Block != 7) {
            CHECK(Issue() == STATUS_PENDING);
            Tick(0);
        }
    }
    CHECK(Registers[MSDC_INT / 4] == 0 && Registers[MSDC_INTEN / 4] == 0);
    CHECK(Slot->Dma.Phase == MtkSdDmaIdle && Slot->DataBytes == 0 && !Timer && !Queued);
    CHECK(Slot->PollWakes == WakesBefore);
}

/* Run the slot DPC, one pass a millisecond, until recovery has sent the
 * block command again or ended. Returns the passes taken. */
static ULONG
RunRecovery(ULONG Limit)
{
    ULONG Passes = 0;
    do {
        Tick(1);
        ++Passes;
    } while (Slot->Recovery != SdRecoveryIdle && Passes < Limit);
    return Passes;
}

static void
ReadErrors(void)
{
    const ULONG ErrorsBefore = Slot->IoRecord.Errors;
    ULONG Before;
    PrepareRead(512, 1, FALSE);
    Request.Command.TransferDirection = SdTransferDirectionWrite;
    CHECK(IssueRejected(&Request, STATUS_INVALID_PARAMETER));
    PrepareRead(512, 1, FALSE);
    Request.Command.Length = 511;
    CHECK(IssueRejected(&Request, STATUS_INVALID_BUFFER_SIZE));

    BeginRead(8, 1, FALSE);
    Before = Completions;
    Registers[MSDC_INT / 4] = MTK_SD_DMA_IRQ_COMPLETE;
    Tick(1);
    CheckCompletion(Before, STATUS_SUCCESS);
    CHECK(ReadBuffer[0] == 0xCC && ReadBuffer[1] == 0 && ReadBuffer[8] == 7 && ReadBuffer[9] == 0xCC);

    /* A data CRC error is recovered as mmc_blk_mq_rw_recovery does: the
     * engine is stopped and MSDC1 reset (msdc_reset_hw), CMD13 finds the card
     * back in TRAN, and the read is sent again with the same arguments. SDPORT
     * sees only the good transfer; the slot is not latched. */
    BeginRead(512, 1, FALSE);
    Before = Completions;
    ULONG ClearsBefore = FifoClears, CommandsBefore = Commands, StartsBefore = Starts;
    const ULONG Argument = Registers[TEST_ARGUMENT / 4];
    CardModel = TRUE;
    CardState = SD_STATE_TRAN;
    StatusQueries = StopsSent = 0;
    Registers[MSDC_INT / 4] = MTK_SD_DMA_IRQ_COMPLETE | MTK_SD_DMA_IRQ_CRC;
    Tick(1);
    CHECK(Completions == Before && Slot->Recovery == SdRecoveryStatus && StatusQueries == 1 &&
          FifoClears == ClearsBefore + 1 && Commands == CommandsBefore + 1 && Slot->Dma.Phase == MtkSdDmaIdle);
    Tick(1);
    CHECK(Completions == Before && Slot->Recovery == SdRecoveryIdle && Slot->RecoveryTries == 1 &&
          Slot->ResendInternal && Commands == CommandsBefore + 2 && StopsSent == 0 &&
          Registers[TEST_COMMAND / 4] == (17U | (1U << 7) | (1U << 11) | (512U << 16)) &&
          Registers[TEST_ARGUMENT / 4] == Argument && Slot->Dma.Phase == MtkSdDmaArmed);
    CHECK(LastNote()->Status == (ULONG)STATUS_CRC_ERROR &&
          LastNote()->Value == (SD_NOTE_RECOVERY(2, 17) | (1U << 4)));
    Registers[TEST_RESPONSE / 4] = 0x900U;
    Registers[MSDC_INT / 4] = MTK_SD_COMMAND_IRQ_READY;
    Tick(1);
    CHECK(Completions == Before && Starts == StartsBefore + 1 && Slot->Dma.Phase == MtkSdDmaRunning &&
          ReadBuffer[1] == 0xCC);
    Registers[MSDC_INT / 4] = MTK_SD_DMA_IRQ_COMPLETE;
    Tick(1);
    CheckCompletion(Before, STATUS_SUCCESS);
    CHECK(ReadBuffer[1] == 0 && ReadBuffer[512] == 0xff && ReadBuffer[513] == 0xCC);
    CardModel = FALSE;

    BeginRead(512, 2, TRUE);
    Before = Completions;
    Registers[MSDC_INT / 4] = MSDC_AUTO_STOP_OK | MTK_SD_DMA_IRQ_COMPLETE;
    Registers[SDC_ACMD_RESP / 4] = 1U << 19; /* R1 ERROR */
    Tick(1);
    CheckCompletion(Before, STATUS_DEVICE_DATA_ERROR);
    Registers[SDC_ACMD_RESP / 4] = 0;
    CHECK(Bus(SdResetHost, SdResetTypeCmd) == STATUS_SUCCESS);

    /* Stock CMD_ERRORS_EXCL_OOR: COM_CRC_ERROR and ILLEGAL_COMMAND describe
     * the previous command and OUT_OF_RANGE is expected on an open-ended
     * stop, so none of them fails the read or latches a fault. */
    BeginRead(512, 2, TRUE);
    Before = Completions;
    Registers[MSDC_INT / 4] = MSDC_AUTO_STOP_OK | MTK_SD_DMA_IRQ_COMPLETE;
    Registers[MSDC_PS / 4] = MSDC_DAT0;
    Registers[SDC_ACMD_RESP / 4] = (1U << 22) | (1U << 23) | (1U << 31);
    Tick(1);
    CHECK(Completions == Before + 1 && CompletionStatus == STATUS_MORE_PROCESSING_REQUIRED);
    CHECK(Issue() == STATUS_PENDING);
    Tick(0);
    CHECK(Completions == Before + 2 && CompletionStatus == STATUS_SUCCESS);
    Registers[SDC_ACMD_RESP / 4] = 0;

    /* SDCD low during a read: the card still answers, and the data counts. */
    const ULONG AbsentBefore = Slot->IoRecord.Absent;
    BeginRead(512, 1, FALSE);
    Before = Completions;
    Card = FALSE;
    CHECK(!Api.GetCardDetectState(Slot) && !Slot->CardRemoved && Slot->IoRecord.Absent == AbsentBefore + 1);
    Registers[MSDC_INT / 4] = MTK_SD_DMA_IRQ_COMPLETE;
    Tick(0);
    CheckCompletion(Before, STATUS_SUCCESS);
    CHECK(ReadBuffer[1] == 0 && ReadBuffer[512] == 0xff && ReadBuffer[513] == 0xCC);
    Card = TRUE;
    CHECK(Api.GetCardDetectState(Slot));

    /* SDPORT marks single-block CMD6/ACMD51 with UseAutoCmd12 (11-29 device
     * run: CMD6 refused, card init abandoned). Single block, no auto-stop. */
    BeginRead(8, 1, TRUE);
    CHECK((Registers[TEST_COMMAND / 4] & (1U << 28)) == 0 && !Slot->AutoStop && !Slot->WaitDat0);
    Before = Completions;
    Registers[MSDC_INT / 4] = MTK_SD_DMA_IRQ_COMPLETE;
    Tick(1);
    CheckCompletion(Before, STATUS_SUCCESS);
    CHECK(ReadBuffer[1] == 0 && ReadBuffer[8] == 7 && ReadBuffer[9] == 0xCC);
    PrepareRead(512, 1, FALSE);
    Request.Command.TransferType = SdTransferTypeMultiBlock;
    Request.Command.UseAutoCmd12 = TRUE;
    CHECK(IssueRejected(&Request, STATUS_INVALID_PARAMETER));

    /* SdhostSetBusWidthSd before the SCR is read: width 0 means 1-bit. */
    CHECK(Bus(SdSetBusWidth, SdBusWidth4Bit) == STATUS_SUCCESS && Slot->BusWidth == 4 &&
          (Registers[TEST_SDC_CFG / 4] & (3U << 16)) == (1U << 16));
    CHECK(Bus(SdSetBusWidth, SdBusWidthUndefined) == STATUS_SUCCESS && Slot->BusWidth == 1 &&
          (Registers[TEST_SDC_CFG / 4] & (3U << 16)) == 0);
    CHECK(Bus(SdSetBusWidth, SdBusWidth8Bit) == STATUS_NOT_SUPPORTED && Slot->BusWidth == 1);
    /* Failed transfers count in MtkSdIo. */
    CHECK(Slot->IoRecord.Errors > ErrorsBefore && !Slot->IoActive);
}

static void
PrepareWrite(USHORT Blocks, BOOLEAN AutoStop)
{
    Command(Blocks == 1 ? 24 : 25, SdResponseTypeR1);
    Request.Type = SdRequestTypeCommandWithTransfer;
    Request.Command.TransferType = Blocks == 1 ? SdTransferTypeSingleBlock : SdTransferTypeMultiBlock;
    Request.Command.TransferMethod = SdTransferMethodPio;
    Request.Command.TransferDirection = SdTransferDirectionWrite;
    Request.Command.BlockSize = 512;
    Request.Command.BlockCount = Blocks;
    Request.Command.Length = 512U * Blocks;
    Request.Command.Argument = 123;
    Request.Command.UseAutoCmd12 = AutoStop;
    // The payload becomes available with StartTransfer.
    Request.Command.DataBuffer = NULL;
    RtlFillMemory(Common + SD_BUFFER_OFFSET, Request.Command.Length, 0xCC);
    for (ULONG I = 0; I < 512U * Blocks; ++I) {
        WriteBuffer[1 + I] = (UCHAR)(I + I / 512);
    }
}

static void
AcceptWriteCommand(void)
{
    const ULONG Prior = Completions;
    const ULONG Started = Starts;
    const BOOLEAN Multi = Request.Command.Index == 25;

    CHECK(Issue() == STATUS_PENDING && Starts == Started && DataTimeoutSet(TRUE));
    CHECK(Registers[TEST_COMMAND / 4] ==
          ((Multi ? 0x02003099U : 0x02002898U) |
           (Request.Command.UseAutoCmd12 ? 1U << 28 : 0)));
    Registers[TEST_RESPONSE / 4] = 0;
    Registers[MSDC_INT / 4] = MTK_SD_COMMAND_IRQ_READY;
    Tick(1);
    CheckCompletion(Prior, STATUS_SUCCESS);
    CHECK(Slot->Dma.Phase == MtkSdDmaArmed && Starts == Started);
    CHECK(Common[SD_BUFFER_OFFSET] == 0xCC);
    Request.Type = SdRequestTypeStartTransfer;
    Request.Command.DataBuffer = WriteBuffer + 1;
}

static void
StartAcceptedWrite(void)
{
    const ULONG Started = Starts;
    PendingWriteBytes = Request.Command.Length;
    CHECK(Issue() == STATUS_PENDING && Starts == Started + 1 && !PendingWriteBytes);
    CHECK(Slot->Dma.Phase == MtkSdDmaRunning);
}

static void
WriteAndStop(void)
{
    const SD_IO_RECORD IoBefore = Slot->IoRecord;
    for (USHORT Blocks = 1; Blocks <= 128; Blocks += 127) {
        const BOOLEAN Multi = Blocks > 1;
        PrepareWrite(Blocks, Multi);
        AcceptWriteCommand();
        const ULONG Started = Starts;
        Request.Command.Length--;
        CHECK(IssueRejected(&Request, STATUS_INVALID_PARAMETER) && Starts == Started);
        Request.Command.Length++;
        StartAcceptedWrite();
        const ULONG Before = Completions;
        Registers[MSDC_PS / 4] = 0;
        Registers[MSDC_INT / 4] = MTK_SD_DMA_IRQ_COMPLETE;
        Tick(1);
        CHECK(Completions == Before && Slot->Dma.Phase == MtkSdDmaIdle);
        if (Multi) {
            CHECK(Registers[MSDC_INTEN / 4] == MSDC_AUTO_STOP_MASK && LastDue == -SD_POLL_100NS);
            Registers[MSDC_INT / 4] = MSDC_AUTO_STOP_OK;
            Tick(1);
            CHECK(Completions == Before && !Registers[MSDC_INTEN / 4] && Timer);
        }
        Registers[MSDC_PS / 4] = MSDC_DAT0;
        Tick(1);
        CheckCompletion(Before, STATUS_SUCCESS);
        CHECK(Request.Command.BlockCount == 0 && Slot->DataBytes == 0);
        CHECK(Request.Command.DataBuffer == WriteBuffer + 1 + (Blocks - 1) * 512);
    }

    PrepareWrite(2, FALSE);
    AcceptWriteCommand();
    StartAcceptedWrite();
    ULONG Before = Completions;
    Registers[MSDC_PS / 4] = 0;
    Registers[MSDC_INT / 4] = MTK_SD_DMA_IRQ_COMPLETE;
    Tick(1);
    CheckCompletion(Before, STATUS_SUCCESS);

    Before = Completions;
    Command(12, SdResponseTypeR1B);
    CHECK(Issue() == STATUS_PENDING);
    Registers[MSDC_INT / 4] = MTK_SD_COMMAND_IRQ_READY;
    Tick(1);
    CHECK(Completions == Before);
    Registers[MSDC_PS / 4] = MSDC_DAT0;
    Tick(1);
    CheckCompletion(Before, STATUS_SUCCESS);
    /* Three writes (1, 128 and 2 blocks; the last stopped by CMD12, which
     * is no transfer of its own) in MtkSdIo. */
    CHECK(!Slot->IoActive && Slot->IoRecord.WriteCommands == IoBefore.WriteCommands + 3 &&
          Slot->IoRecord.WriteBlocks == IoBefore.WriteBlocks + 131 &&
          Slot->IoRecord.ReadCommands == IoBefore.ReadCommands && Slot->IoRecord.Errors == IoBefore.Errors);

    /* A good command transport does not mean the card reported success.
     * Keep the full R1 error word for both a stop and a status query. */
    for (ULONG Index = 12; Index <= 13; Index++) {
        const ULONG R1 = 0x20000900U; // BLOCK_LEN_ERROR with ready/transfer state.
        const LONG Count = Slot->Record.Count, Routine = Slot->Record.Routine;
        Before = Completions;
        Command(Index, Index == 12 ? SdResponseTypeR1B : SdResponseTypeR1);
        CHECK(Issue() == STATUS_PENDING);
        Registers[TEST_RESPONSE / 4] = R1;
        Registers[MSDC_INT / 4] = MTK_SD_COMMAND_IRQ_READY;
        Tick(1);
        CheckCompletion(Before, STATUS_SUCCESS); // SDPORT still interprets R1.
        CHECK(Slot->Record.Count == Count + 1 && Slot->Record.Routine == Routine);
        const SD_NOTE *Note = &Slot->Record.Notes[(ULONG)Count % SD_NOTE_SLOTS];
        CHECK(Note->Status == Index && Note->Value == R1);
        CHECK(Slot->IoRecord.Errors == IoBefore.Errors);
    }
}

static void
LargeTransfers(void)
{
    const USHORT Blocks = (USHORT)(SD_MAX_DATA_BYTES / 512U);

    BeginRead(512, Blocks, TRUE);
    CHECK(Slot->IoActive && !Slot->IoWrite && Slot->IoIndex == 18 && Slot->IoBlocks == Blocks);
    ULONG Before = Completions;
    Registers[MSDC_INT / 4] = MTK_SD_DMA_IRQ_COMPLETE | MSDC_AUTO_STOP_OK;
    Registers[MSDC_PS / 4] = MSDC_DAT0;
    Tick(1);
    for (USHORT Block = 0; Block < Blocks; ++Block) {
        CHECK(Completions == Before + Block + 1);
        CHECK(CompletionStatus == (Block == Blocks - 1 ? STATUS_SUCCESS : STATUS_MORE_PROCESSING_REQUIRED));
        CHECK(Request.Command.BlockCount == Blocks - 1 - Block);
        CHECK(ReadBuffer[1 + (ULONG)Block * 512U] == (UCHAR)Block &&
              ReadBuffer[1 + (ULONG)Block * 512U + 511U] == (UCHAR)(Block + 511U));
        if (Block != Blocks - 1) {
            CHECK(Issue() == STATUS_PENDING);
            Tick(0);
        }
    }
    CHECK(ReadBuffer[0] == 0xCC && ReadBuffer[1 + SD_MAX_DATA_BYTES] == 0xCC);
    CHECK(Slot->Dma.Phase == MtkSdDmaIdle && Slot->DataBytes == 0);

    PrepareWrite(Blocks, TRUE);
    AcceptWriteCommand();
    StartAcceptedWrite();
    Before = Completions;
    Registers[MSDC_INT / 4] = MTK_SD_DMA_IRQ_COMPLETE | MSDC_AUTO_STOP_OK;
    Registers[MSDC_PS / 4] = MSDC_DAT0;
    Tick(1);
    CheckCompletion(Before, STATUS_SUCCESS);
    CHECK(Request.Command.BlockCount == 0 && Slot->DataBytes == 0);
    CHECK(Request.Command.DataBuffer == WriteBuffer + 1 + SD_MAX_DATA_BYTES - 512U);

    /* Requests exceeding SD_MAX_DATA_BYTES complete via SdPortCompleteRequest. */
    Command(18, SdResponseTypeR1);
    Request.Type = SdRequestTypeCommandWithTransfer;
    Request.Command.TransferType = SdTransferTypeMultiBlock;
    Request.Command.TransferMethod = SdTransferMethodPio;
    Request.Command.TransferDirection = SdTransferDirectionRead;
    Request.Command.BlockSize = 512;
    Request.Command.BlockCount = (USHORT)(SD_MAX_DATA_BYTES / 512U + 1U);
    Request.Command.Length = SD_MAX_DATA_BYTES + 512U;
    Request.Command.UseAutoCmd12 = TRUE;
    CHECK(IssueRejected(&Request, STATUS_INVALID_BUFFER_SIZE));
}

static void
WriteErrors(void)
{
    ULONG Before = Completions;
    const ULONG Started = Starts;

    PrepareWrite(1, FALSE);
    CHECK(Issue() == STATUS_PENDING);
    Registers[TEST_RESPONSE / 4] = SD_R1_WP_VIOLATION;
    Registers[MSDC_INT / 4] = MTK_SD_COMMAND_IRQ_READY;
    Tick(1);
    CheckCompletion(Before, STATUS_MEDIA_WRITE_PROTECTED);
    CHECK(Starts == Started && Slot->Dma.Phase == MtkSdDmaIdle);
    CHECK(Bus(SdResetHost, SdResetTypeCmd) == STATUS_SUCCESS);

    PrepareWrite(1, FALSE);
    AcceptWriteCommand();
    Before = Completions;
    Registers[MSDC_INT / 4] = MTK_SD_DMA_IRQ_TIMEOUT;
    CHECK(Issue() == STATUS_PENDING && Starts == Started);
    Tick(0);
    CheckCompletion(Before, STATUS_IO_TIMEOUT);
    CHECK(Common[SD_BUFFER_OFFSET] == 0xCC);
    CHECK(Bus(SdResetHost, SdResetTypeCmd) == STATUS_SUCCESS);

    PrepareWrite(1, FALSE);
    AcceptWriteCommand();
    Card = FALSE;
    CHECK(!Api.GetCardDetectState(Slot) && !Api.GetWriteProtectState(Slot));
    StartAcceptedWrite();
    Before = Completions;
    Registers[MSDC_INT / 4] = MTK_SD_DMA_IRQ_COMPLETE;
    Tick(1);
    CheckCompletion(Before, STATUS_SUCCESS);
    Card = TRUE;
    CHECK(Api.GetCardDetectState(Slot));

    /* A write CRC error leaves the card receiving (RCV): recovery stops it
     * with CMD12, waits for TRAN on CMD13 and sends CMD24 again over the
     * payload StartTransfer put in place. */
    PrepareWrite(1, FALSE);
    AcceptWriteCommand();
    StartAcceptedWrite();
    Before = Completions;
    CardModel = TRUE;
    CardState = SD_STATE_RCV;
    StatusQueries = StopsSent = 0;
    ULONG CommandsBefore = Commands;
    Registers[MSDC_INT / 4] = MTK_SD_DMA_IRQ_CRC | MTK_SD_DMA_IRQ_COMPLETE;
    CHECK(RunRecovery(8) == 4);
    CHECK(Slot->IoRecovered && Slot->WriteIrq == 0 && !Slot->WriteObserved);
    CHECK(Completions == Before && Slot->Recovery == SdRecoveryIdle && Slot->RecoveryTries == 1 &&
          StatusQueries == 2 && StopsSent == 1 && Commands == CommandsBefore + 4 &&
          (Registers[TEST_COMMAND / 4] & 0x3fU) == 24U && Slot->Dma.Phase == MtkSdDmaArmed &&
          Slot->ResendInternal);
    PendingWriteBytes = Request.Command.Length;
    Registers[TEST_RESPONSE / 4] = 0x900U;
    Registers[MSDC_INT / 4] = MTK_SD_COMMAND_IRQ_READY;
    Tick(1);
    CHECK(Completions == Before && !PendingWriteBytes && Slot->Dma.Phase == MtkSdDmaRunning);
    const LONG Notes = Slot->Record.Count;
    Registers[MSDC_INT / 4] = MTK_SD_DMA_IRQ_COMPLETE;
    Tick(1001);
    CheckCompletion(Before, STATUS_SUCCESS);
    CHECK(Slot->Record.Count == Notes + 1 && LastNote()->Value == (SD_NOTE_SLOW | 24U) &&
          !Slot->WriteObserved && !Slot->WriteIrq);
    CHECK(Slot->Dma.Phase == MtkSdDmaIdle && Request.Command.BlockCount == 0);
    CardModel = FALSE;
    CardState = SD_STATE_TRAN;
}

static void Transition(PSDPORT_SAVE_CONTEXT Callback);

/* Hand the pending StartTransfer of a PIO read its blocks, one per round. */
static void
FinishPioRead(ULONG Before, USHORT Blocks)
{
    for (USHORT Block = 0; Block < Blocks; ++Block) {
        CHECK(Completions == Before + Block + 1);
        CHECK(CompletionStatus == (Block == Blocks - 1 ? STATUS_SUCCESS : STATUS_MORE_PROCESSING_REQUIRED));
        CHECK(ReadBuffer[1 + Block * 512] == (UCHAR)Block);
        if (Block != Blocks - 1) {
            CHECK(Issue() == STATUS_PENDING);
            Tick(0);
        }
    }
}

/* A card pulled during a read: neither recovery nor SdResetHost gets an answer
 * to CMD13, and with SDCD low the card counts as removed until a reset finds
 * it again. This broker cannot take its supply away. */
static void
PullCard(void)
{
    const BOOLEAN Model = CardModel;

    BeginRead(512, 1, FALSE);
    const ULONG Before = Completions;
    CardModel = TRUE;
    Card = FALSE;
    StatusTimeouts = MAXULONG;
    Registers[MSDC_INT / 4] = MTK_SD_DMA_IRQ_CRC;
    for (ULONG Pass = 0; Pass < 20U && Completions == Before; ++Pass) {
        Tick(1);
    }
    CHECK(Completions == Before + 1 && CompletionStatus == STATUS_CRC_ERROR && !Slot->CardRemoved);
    CHECK(Bus(SdResetHost, SdResetTypeCmd) == STATUS_IO_DEVICE_ERROR);
    CHECK(!Slot->CardPresent && Slot->CardRemoved && Slot->ActiveRequest == NULL && !Timer);
    const SD_NOTE *Note = &Slot->Record.Notes[(ULONG)(Slot->Record.Count - 2) % SD_NOTE_SLOTS];
    CHECK(Note->Status == (ULONG)STATUS_NOT_SUPPORTED && Note->Value == (SD_NOTE_REVIVED | SD_REVIVE_REMOVED) &&
          Slot->CardClockHz != 0);
    CHECK(IssueRejected(&Request, STATUS_NO_MEDIA_IN_DEVICE));
    CardModel = Model;
}

static void
ReturnCard(void)
{
    StatusTimeouts = 0;
    CardState = SD_STATE_TRAN;
    Card = TRUE;
    CHECK(Bus(SdResetHost, SdResetTypeCmd) == STATUS_SUCCESS);
    CHECK(Slot->CardPresent && !Slot->CardRemoved && !Slot->CardDoubt && Slot->CardOut);
    Slot->CardOut = FALSE;
}

/*
 * Block request recovery (mmc_blk_mq_rw_recovery): a CRC error on the
 * response of CMD18 leaves the card sending (DATA). The slot resets MSDC1,
 * asks CMD13, stops the card with CMD12, asks again until it is in TRAN and
 * ready, and sends CMD18 again. The command request SDPORT waits for ends
 * with the good response; the read then runs as usual.
 */
static void
RecoveryRetry(void)
{
    ULONG Before = Completions, CommandsBefore, StartsBefore, Response = 0;

    CardModel = TRUE;
    StatusQueries = StopsSent = StatusTimeouts = 0;
    PrepareRead(512, 4, TRUE);
    CHECK(Issue() == STATUS_PENDING);
    CommandsBefore = Commands;
    StartsBefore = Starts;
    CardState = SD_STATE_DATA;
    Registers[MSDC_INT / 4] = MTK_SD_COMMAND_IRQ_READY | MTK_SD_COMMAND_IRQ_CRC;
    CHECK(RunRecovery(8) == 4);
    CHECK(Completions == Before && StatusQueries == 2 && StopsSent == 1 && Commands == CommandsBefore + 4);
    CHECK((Registers[TEST_COMMAND / 4] & 0x3fU) == 18U && (Registers[TEST_COMMAND / 4] & (1U << 28)) != 0 &&
          !Slot->ResendInternal && Slot->ActiveRequest == &Request && Starts == StartsBefore &&
          Slot->Dma.Phase == MtkSdDmaArmed && CardState == SD_STATE_TRAN);
    Registers[TEST_RESPONSE / 4] = 0x900U;
    Registers[MSDC_INT / 4] = MTK_SD_COMMAND_IRQ_READY;
    Tick(1);
    CHECK(Completions == Before + 1 && CompletionStatus == STATUS_SUCCESS && Starts == StartsBefore + 1);
    Api.GetResponse(Slot, &Request.Command, &Response);
    CHECK(Response == 0x900U);
    Request.Type = SdRequestTypeStartTransfer;
    CHECK(Issue() == STATUS_PENDING);
    Before = Completions;
    Registers[MSDC_INT / 4] = MTK_SD_DMA_IRQ_COMPLETE | MSDC_AUTO_STOP_OK;
    Registers[MSDC_PS / 4] = MSDC_DAT0;
    Tick(1);
    FinishPioRead(Before, 4);
    CHECK(Slot->DataBytes == 0 && Slot->Dma.Phase == MtkSdDmaIdle && !Timer && !Queued);

    /* SDPORT's host reset in the middle of recovery ends it; the aborted
     * request is SDPORT's to complete. */
    CardModel = FALSE;
    BeginRead(512, 1, FALSE);
    Before = Completions;
    Registers[MSDC_INT / 4] = MTK_SD_DMA_IRQ_CRC;
    Tick(1);
    CHECK(Slot->Recovery == SdRecoveryStatus && Slot->Command.Phase == MtkSdCommandResponse);
    CHECK(Bus(SdResetHost, SdResetTypeCmd) == STATUS_SUCCESS);
    CHECK(Slot->Recovery == SdRecoveryIdle && Slot->ActiveRequest == NULL && Slot->DataBytes == 0 &&
          Slot->Command.Phase == MtkSdCommandIdle && Completions == Before && !Timer);
    Tick(1);
    CHECK(Completions == Before);

    PullCard();
    CHECK(ReadBuffer[1] == 0xCC);
    ReturnCard();
}

/*
 * A read that keeps failing is sent again SD_DATA_RETRIES times and then
 * fails with its error, noted; the slot is not latched and the next read
 * goes to the card. A card that never answers CMD13 gets one CMD12 without
 * an answer (mmc_blk_fix_state) and the read fails without a re-send. A
 * transfer that runs into the slot's own deadline only has the card put
 * back in TRAN.
 */
static void
RecoveryExhausted(void)
{
    ULONG Before, CommandsBefore;
    const SD_NOTE *End;

    CardModel = TRUE;
    CardState = SD_STATE_TRAN;
    StatusTimeouts = 0;
    BeginRead(512, 4, TRUE);
    Before = Completions;
    CommandsBefore = Commands;
    for (ULONG Try = 0; Try < SD_DATA_RETRIES; ++Try) {
        Registers[MSDC_INT / 4] = MTK_SD_DMA_IRQ_CRC;
        CHECK(RunRecovery(4) == 2 && Slot->RecoveryTries == Try + 1 && Completions == Before);
        Registers[TEST_RESPONSE / 4] = 0x900U;
        Registers[MSDC_INT / 4] = MTK_SD_COMMAND_IRQ_READY;
        Tick(1);
        CHECK(Slot->Dma.Phase == MtkSdDmaRunning && Completions == Before && !Slot->ResendInternal);
    }
    Registers[MSDC_INT / 4] = MTK_SD_DMA_IRQ_CRC;
    Tick(1);
    CHECK(Completions == Before && Slot->Recovery == SdRecoveryStatus);
    Tick(1);
    CheckCompletion(Before, STATUS_CRC_ERROR);
    CHECK(Commands == CommandsBefore + 2U * SD_DATA_RETRIES + 1U &&
          Slot->DataBytes == 0 && Slot->Dma.Phase == MtkSdDmaIdle && ReadBuffer[1] == 0xCC);
    End = &Slot->Record.Notes[(ULONG)(Slot->Record.Count - 2) % SD_NOTE_SLOTS];
    CHECK(End->Status == (ULONG)STATUS_CRC_ERROR &&
          End->Value == (SD_NOTE_RECOVERY(3, 18) | (SD_DATA_RETRIES << 4)));
    CHECK(LastNote()->Status == (ULONG)STATUS_CRC_ERROR);
    BeginRead(8, 1, FALSE);
    Before = Completions;
    Registers[MSDC_INT / 4] = MTK_SD_DMA_IRQ_COMPLETE;
    Tick(1);
    CheckCompletion(Before, STATUS_SUCCESS);
    CHECK(ReadBuffer[1] == 0 && ReadBuffer[8] == 7);

    BeginRead(512, 1, FALSE);
    Before = Completions;
    CommandsBefore = Commands;
    StatusQueries = StopsSent = 0;
    StatusTimeouts = 2U * SD_STATUS_TRIES;
    Registers[MSDC_INT / 4] = MTK_SD_DMA_IRQ_CRC;
    for (ULONG Pass = 0; Pass < 20 && Completions == Before; ++Pass) {
        Tick(1);
    }
    CHECK(Completions == Before + 1 && CompletionStatus == STATUS_CRC_ERROR);
    CHECK(StatusQueries == 2U * SD_STATUS_TRIES && StopsSent == 1 && StatusTimeouts == 0 &&
          Commands == CommandsBefore + 2U * SD_STATUS_TRIES + 1U);
    Tick(1);
    CHECK(Completions == Before + 1 && !Timer);

    BeginRead(512, 1, FALSE);
    Before = Completions;
    CommandsBefore = Commands;
    Tick((ULONG)(SD_REQUEST_TIMEOUT_100NS / 10000ULL));
    CHECK(Completions == Before && Slot->Recovery == SdRecoveryStatus);
    Tick(1);
    CheckCompletion(Before, STATUS_IO_TIMEOUT);
    CHECK(Commands == CommandsBefore + 1 && Slot->DataBytes == 0);
    CardModel = FALSE;
}

/* An SG read completes only once the engine has stopped: the port unmaps and
 * flushes the caller's pages when the request completes, so a request may
 * not complete while the engine can still write them (msdc_dma_stop before
 * msdc_request_done). A bounce read may complete with STOP stuck
 * (TimeoutAndRemoval); the common buffer stays allocated. */
static union {
    SCATTER_GATHER_LIST List;
    UCHAR Bytes[sizeof(SCATTER_GATHER_LIST) + 2 * sizeof(SCATTER_GATHER_ELEMENT)];
} LiveSg;

/* The command's response is in and its DMA runs; SDPORT has yet to issue
 * the StartTransfer. */
static void
BeginSgCommand(void)
{
    const ULONG Before = Completions;

    PrepareRead(512, 4, TRUE);
    Request.Command.TransferMethod = SdTransferMethodSgDma;
    Request.Command.DataBuffer = NULL;
    Request.Command.ScatterGatherList = &LiveSg.List;
    LiveSg.List.NumberOfElements = 2;
    LiveSg.List.Elements[0].Address.QuadPart = 0x81000000LL;
    LiveSg.List.Elements[0].Length = 0x400U;
    LiveSg.List.Elements[1].Address.QuadPart = 0x81003000LL;
    LiveSg.List.Elements[1].Length = 0x400U;
    CHECK(Issue() == STATUS_PENDING);
    Registers[TEST_RESPONSE / 4] = 0;
    Registers[MSDC_INT / 4] = MTK_SD_COMMAND_IRQ_READY;
    Tick(1);
    CHECK(Completions == Before + 1 && CompletionStatus == STATUS_SUCCESS && Slot->Dma.Phase == MtkSdDmaRunning);
    Request.Type = SdRequestTypeStartTransfer;
}

static void
BeginSgRead(void)
{
    BeginSgCommand();
    CHECK(Issue() == STATUS_PENDING);
}

/* Deliver a level interrupt with the real watchdog still armed. The DPC
 * must rearm or cancel it. Do not advance a simulated timer here. */
static void
DeliverStatus(ULONG Status)
{
    ULONG Events, Errors;
    BOOLEAN Changed, Sdio, Tuning;
    CHECK((Registers[MSDC_INTEN / 4] & Status) && !Queued);
    Registers[MSDC_INT / 4] |= Status;
    Irql = (KIRQL)4;
    CHECK(Api.Interrupt(Slot, &Events, &Errors, &Changed, &Sdio, &Tuning) && Queued);
    Irql = DISPATCH_LEVEL;
    Queued = FALSE;
    TimerDpc(&Slot->Dpc, TimerContext, NULL, NULL);
    Irql = PASSIVE_LEVEL;
}

static void
SplitAutoStop(void)
{
    const ULONG Split = Slot->IoRecord.SplitStops;
    ULONG Before;
    LONG Wakes;
    Registers[MSDC_PS / 4] = MSDC_DAT0;
    Registers[SDC_ACMD_RESP / 4] = 0;
    for (unsigned Case = 0; Case < 3; ++Case) {
        BeginSgRead();
        Before = Completions;
        Wakes = Slot->PollWakes;
        DeliverStatus(MTK_SD_DMA_IRQ_COMPLETE);
        CHECK(Completions == Before && Slot->Dma.Phase == MtkSdDmaIdle && Slot->DmaDone);
        CHECK(Registers[MSDC_INTEN / 4] == MSDC_AUTO_STOP_MASK && Timer && LastDue == -SD_POLL_100NS);
        if (Case == 1) {
            // If delivery is lost the same response is consumed after 1 ms.
            Registers[MSDC_INT / 4] = MSDC_AUTO_STOP_OK;
            Tick(1);
        } else {
            // Response arrives 80 us after DMA. No poll or busy loop.
            Now += 800ULL;
            Registers[SDC_ACMD_RESP / 4] = Case == 2 ? 1U << 19 : 0;
            DeliverStatus(MSDC_AUTO_STOP_OK);
        }
        CHECK(Slot->PollWakes == Wakes + (Case == 1));
        CheckCompletion(Before, Case == 2 ? STATUS_DEVICE_DATA_ERROR : STATUS_SUCCESS);
        CHECK(!Timer && !Queued && !Registers[MSDC_INTEN / 4]);
    }
    CHECK(Slot->IoRecord.SplitStops == Split + 3);
    Registers[SDC_ACMD_RESP / 4] = 0;
    CHECK(Bus(SdResetHost, SdResetTypeCmd) == STATUS_SUCCESS);

    // A response latched while the controller accepts DMA STOP is consumed
    // during the same pass, before enabling another interrupt.
    BeginSgRead();
    Before = Completions;
    Wakes = Slot->PollWakes;
    AutoStopDuringDmaStop = MSDC_AUTO_STOP_OK;
    DeliverStatus(MTK_SD_DMA_IRQ_COMPLETE);
    CheckCompletion(Before, STATUS_SUCCESS);
    CHECK(!AutoStopDuringDmaStop && !(Registers[MSDC_INT / 4] & MSDC_AUTO_STOP_MASK));
    CHECK(!Timer && !Queued && Slot->PollWakes == Wakes && Slot->IoRecord.SplitStops == Split + 3);

    // In the reverse order, keep only DMA enabled until the payload arrives.
    BeginSgRead();
    Before = Completions;
    DeliverStatus(MSDC_AUTO_STOP_OK);
    CHECK(Completions == Before && Registers[MSDC_INTEN / 4] == MTK_SD_DMA_IRQ_MASK);
    DeliverStatus(MTK_SD_DMA_IRQ_COMPLETE);
    CheckCompletion(Before, STATUS_SUCCESS);
    CHECK(!Timer && !Queued && Slot->IoRecord.SplitStops == Split + 3);

    // The same split may occur before SDPORT has submitted StartTransfer.
    BeginSgCommand();
    Before = Completions;
    DeliverStatus(MTK_SD_DMA_IRQ_COMPLETE);
    CHECK(Registers[MSDC_INTEN / 4] == MSDC_AUTO_STOP_MASK);
    CHECK(Issue() == STATUS_PENDING && LastDue == -SD_POLL_100NS);
    DeliverStatus(MSDC_AUTO_STOP_OK);
    CheckCompletion(Before, STATUS_SUCCESS);
    CHECK(!Timer && !Queued && Slot->IoRecord.SplitStops == Split + 4);

    // Do not complete a write until the card has released DAT0. Distinguish
    // the response delay from time spent programming in the same request.
    PrepareWrite(8, TRUE);
    AcceptWriteCommand();
    StartAcceptedWrite();
    Before = Completions;
    Wakes = Slot->PollWakes;
    Registers[MSDC_PS / 4] = 0;
    Now += 2000;
    DeliverStatus(MTK_SD_DMA_IRQ_COMPLETE);
    Now += 800;
    DeliverStatus(MSDC_AUTO_STOP_OK);
    CHECK(Completions == Before && !Registers[MSDC_INTEN / 4] && Timer &&
          LastDue == -SD_POLL_100NS && Slot->PollWakes == Wakes);
    Registers[MSDC_PS / 4] = MSDC_DAT0;
    Tick(1800);
    CheckCompletion(Before, STATUS_SUCCESS);
    CHECK(Slot->IoRecord.MaxWriteBlocks == 8 && Slot->IoRecord.MaxWriteDmaUs == 200 &&
          Slot->IoRecord.MaxWriteStopUs == 80 && Slot->IoRecord.MaxWriteBusyUs == 1800000);
    CHECK(!Slot->ProgramPending && !Timer && !Queued);
}

static void
ReleaseStop(void)
{
    StopStuck = FALSE;
    ResetsLost = 0;
    Registers[TEST_DMA_CONTROL / 4] &= ~2U;
    Registers[MSDC_DMA_CFG / 4] &= ~1U;
}

/* Exercise the live ISR and timer independently. The mock worker runs
 * synchronously, so an extra publication would cost a second registry write. */
static void
LongWriteObservations(void)
{
    ULONG Events, Errors;
    BOOLEAN Changed, Sdio, Tuning;
    const SD_NOTE *Note;
    ULONG Before, Saved, Published;
    LONG Count;
    LONG64 Arm;
    ULONGLONG First;

    CHECK(WriteInterval(0) == 0 && WriteInterval(159999) == 15999 &&
          WriteInterval(160000) == (0x4000U | 16U) &&
          WriteInterval(SD_PORT_DATA_100NS - 1U) == (0x4000U | 9999U));
    Registers[MSDC_PS / 4] = MSDC_DAT0;
    Registers[SDC_ACMD_RESP / 4] = 0;
    Now += 30000000ULL;
    PrepareWrite(8, TRUE);
    AcceptWriteCommand();
    StartAcceptedWrite();
    Arm = Slot->WriteIrq;
    CHECK(Arm < 0 && Slot->Record.Writes < SD_RECORD_WRITES);
    Count = Slot->Record.Count;
    Saved = RecordWrites;
    Published = SdIoWrites;
    Before = Completions;
    Now += 480;
    First = Now;
    const ULONG Reads = MmioReads, WritesBefore = MmioWrites, Queries = IrqTimeQueries, Workers = WorkQueues;
    Registers[MSDC_INT / 4] = MTK_SD_DMA_IRQ_COMPLETE | MSDC_AUTO_STOP_OK;
    Irql = (KIRQL)4;
    CHECK(Api.Interrupt(Slot, &Events, &Errors, &Changed, &Sdio, &Tuning) && Queued);
    Irql = PASSIVE_LEVEL;
    CHECK(Slot->WriteIrq == (LONG64)First && (Registers[MSDC_INT / 4] & MTK_SD_DMA_IRQ_COMPLETE));
    CHECK(MmioReads == Reads + 3 && MmioWrites == WritesBefore + 1 && IrqTimeQueries == Queries + 1);

    // Simulate a repeated level assertion before service. It cannot
    // replace the timestamp or cost another precise clock query.
    Registers[MSDC_INTEN / 4] = MTK_SD_DMA_IRQ_MASK;
    Irql = (KIRQL)4;
    CHECK(Api.Interrupt(Slot, &Events, &Errors, &Changed, &Sdio, &Tuning) && Queued);
    Irql = PASSIVE_LEVEL;
    CHECK(Slot->WriteIrq == (LONG64)First && IrqTimeQueries == Queries + 1);

    // The watchdog also expires. A delayed DPC must retain the first IRQ
    // time through automatic CMD12 processing and the pending STOP.
    StopStuck = TRUE;
    DelayOnAutoStopAckUs = 77;
    Tick(1050);
    CHECK(Completions == Before && Slot->WriteObserved == First && Slot->WriteByIrq &&
          Slot->WriteService == First + 10500000ULL && Slot->WriteIrq == 0 && !DelayOnAutoStopAckUs &&
          Slot->Dma.Phase == MtkSdDmaDraining && StopAt == Slot->WriteService + 770ULL);
    Tick(1);
    CHECK(Completions == Before && Slot->WriteService == First + 10500000ULL);
    ReleaseStop();
    Tick(2);
    CheckCompletion(Before, STATUS_SUCCESS);
    CHECK(RecordWrites == Saved + 1 && SdIoWrites == Published + 1 && WorkQueues == Workers + 1 &&
          LastSdIo.Version == 5 && LastSdIo.MaxWriteDmaUs == 1053125U &&
          LastSlotRecord.Count == Count + 2 && LastSlotRecord.Writes == Slot->Record.Writes);
    Note = &LastSlotRecord.Notes[(ULONG)Count % SD_NOTE_SLOTS];
    CHECK(Note->Status == (48U | (0xc000U | 1050U) << 16) && Note->Value == (SD_NOTE_WRITE_IRQ | 3077U) &&
          Note->Ms == (ULONG)(First / 10000ULL));
    CHECK(LastNote()->Value == (SD_NOTE_SLOW | 25U) && LastNote()->Status == 1053U &&
          LastNote()->Ms == (ULONG)((First + 10530770ULL) / 10000ULL) && LastNote()->Line == Note->Line);
    const SD_WRITE_OBSERVATION *Peak = &LastSdIo.PeakWrite;
    CHECK(Peak->FirstSource == SdWriteFirstIrq && Peak->Command == 25U && Peak->Blocks == 8U &&
          Peak->FirstSeenUs == 48U && Peak->FirstToServiceUs == 1050000U &&
          Peak->ServiceToStopUs == 3077U && Peak->PendingChecks == 0 &&
          Peak->LastPendingUs == 0 && Peak->MaxCheckGapUs == 48U &&
          Peak->TotalUs == LastSdIo.MaxWriteUs && Peak->CompletedMs == LastNote()->Ms);
    CHECK(SameBytes((const UCHAR *)Peak, (const UCHAR *)&LastSdIo.LastSlowWrite, sizeof(*Peak)));

    // No auto-stop read, no IRQ. The DMA engine sees completion on the
    // fallback pass. Simulate an old ISR trying to publish into this arm.
    PrepareWrite(1, FALSE);
    AcceptWriteCommand();
    StartAcceptedWrite();
    CHECK(Slot->WriteIrq < 0 && Slot->WriteIrq != Arm);
    CHECK(InterlockedCompareExchange64(&Slot->WriteIrq, (LONG64)First, Arm) != Arm);
    Count = Slot->Record.Count;
    Saved = RecordWrites;
    Published = SdIoWrites;
    Before = Completions;
    Registers[MSDC_INT / 4] = MTK_SD_DMA_IRQ_COMPLETE;
    Tick(1061); // A new peak inside the two-second v4 coalescing window.
    CheckCompletion(Before, STATUS_SUCCESS);
    Note = &LastSlotRecord.Notes[(ULONG)Count % SD_NOTE_SLOTS];
    CHECK(Slot->WriteObserved == Slot->IdleSince && Slot->WriteService == Slot->IdleSince && !Slot->WriteByIrq &&
          Slot->WriteIrq == 0 && Note->Status == (0x80004000U | 1061U) && Note->Value == SD_NOTE_WRITE_POLL &&
          Note->Ms == LastNote()->Ms && LastNote()->Value == (SD_NOTE_SLOW | 24U));
    CHECK(RecordWrites == Saved + 1 && LastSlotRecord.Count == Count + 2 && SdIoWrites == Published);
    Peak = &Slot->IoRecord.PeakWrite;
    CHECK(Peak->FirstSource == SdWriteFirstPoll && Peak->FirstSeenUs == 1061000U &&
          Peak->PendingChecks == 0 && Peak->MaxCheckGapUs == 1061000U &&
          Peak->FirstToServiceUs == 0 && Peak->ServiceToStopUs == 0);

    // An all-ones status must not supply an IRQ timestamp. The pending
    // DPC polls the valid status later, before the STOP write.
    PrepareWrite(1, FALSE);
    AcceptWriteCommand();
    StartAcceptedWrite();
    Arm = Slot->WriteIrq;
    Before = Completions;
    Registers[MSDC_INT / 4] = MAXULONG;
    Irql = (KIRQL)4;
    CHECK(Api.Interrupt(Slot, &Events, &Errors, &Changed, &Sdio, &Tuning) && Queued);
    Irql = PASSIVE_LEVEL;
    CHECK(Arm < 0 && Slot->WriteIrq == Arm);
    Registers[MSDC_INT / 4] = MTK_SD_DMA_IRQ_COMPLETE;
    Tick(3);
    CheckCompletion(Before, STATUS_SUCCESS);
    CHECK(!Slot->WriteByIrq && Slot->WriteObserved == Slot->IdleSince && !Slot->WriteIrq);

    // An auto-stop IRQ without XFER_COMPL must not date the payload.
    // A fast write still produces no notes or registry writes.
    PrepareWrite(8, TRUE);
    AcceptWriteCommand();
    StartAcceptedWrite();
    Before = Completions;
    Saved = RecordWrites;
    Count = Slot->Record.Count;
    Arm = Slot->WriteIrq;
    DeliverStatus(MSDC_AUTO_STOP_OK);
    CHECK(Arm < 0 && Slot->WriteIrq == Arm && !Slot->WriteObserved && IrqTimeQueries == Queries + 1);
    Registers[MSDC_INT / 4] = MTK_SD_DMA_IRQ_COMPLETE;
    Tick(1);
    CheckCompletion(Before, STATUS_SUCCESS);
    CHECK(!Slot->WriteByIrq && Slot->WriteObserved == Slot->IdleSince && !Slot->WriteIrq &&
          RecordWrites == Saved && Slot->Record.Count == Count && SdIoWrites == Published);

    // The guard DPC did run throughout the slow transfer. Its last read
    // bounds when XFER_COMPL could occur, unlike the blind poll above.
    Now += 30000000ULL;
    PrepareWrite(1, FALSE);
    AcceptWriteCommand();
    StartAcceptedWrite();
    Before = Completions;
    Published = SdIoWrites;
    for (ULONG Pass = 0; Pass < 110; ++Pass) {
        Tick(10);
    }
    CHECK(Completions == Before && Slot->WritePendingChecks == 110 &&
          Slot->WriteLastPending == Slot->WriteStarted + 11000000ULL);
    Now += 20000ULL;
    DeliverStatus(MTK_SD_DMA_IRQ_COMPLETE);
    CheckCompletion(Before, STATUS_SUCCESS);
    Peak = &LastSdIo.PeakWrite;
    CHECK(SdIoWrites == Published + 1 && Peak->FirstSource == SdWriteFirstIrq &&
          Peak->PendingChecks == 110 && Peak->LastPendingUs == 1100000U &&
          Peak->MaxCheckGapUs == 10000U && Peak->FirstSeenUs == 1102000U &&
          Peak->FirstToServiceUs == 0 && Peak->ServiceToStopUs == 0);
}

static void
SgDrainOrdering(void)
{
    ULONG Before;

    /* At 20 ms start the controller reset. Each DPC leaves a stuck STOP
     * pending, with the SG mapping still owned; after its 99 ms the core
     * reset ends the transfer, and recovery finds the card in TRAN. */
    BeginSgRead();
    Before = Completions;
    StopStuck = CardModel = TRUE;
    CardState = SD_STATE_TRAN;
    Tick((ULONG)(SD_REQUEST_TIMEOUT_100NS / 10000ULL));
    CHECK(Completions == Before && Slot->Dma.Phase == MtkSdDmaDraining && Timer);
    Tick(20);
    CHECK(Completions == Before && Slot->Reset.Step == 1 && Timer);
    Tick(98);
    CHECK(Completions == Before && Slot->Reset.Step == 1 && Slot->Dma.Phase == MtkSdDmaDraining);
    Tick(1);
    CHECK(!StopStuck && Slot->Dma.Phase == MtkSdDmaIdle && Slot->HostReady && Completions == Before);
    (void)RunRecovery(8);
    CheckCompletion(Before, STATUS_IO_TIMEOUT);
    CHECK(Slot->DataBytes == 0 && !Timer);
    CardModel = FALSE;

    /* An engine the core reset does not end keeps the request. */
    BeginSgRead();
    Before = Completions;
    StopStuck = TRUE;
    ResetsLost = MAXULONG;
    Tick((ULONG)(SD_REQUEST_TIMEOUT_100NS / 10000ULL));
    CHECK(Completions == Before && Slot->Dma.Phase == MtkSdDmaDraining && Timer);
    Tick(19);
    CHECK(Completions == Before && Slot->Reset.Step == 0 && !Slot->DrainTimedOut &&
          Slot->Dma.Phase == MtkSdDmaDraining);
    Tick(1);
    CHECK(Completions == Before && Slot->Reset.Step == 1 && !Slot->DrainTimedOut && Timer);
    Tick(99);
    CHECK(Completions == Before && Slot->Reset.Step == 3 && !Slot->DrainTimedOut && Timer);
    Tick(98);
    CHECK(Completions == Before && Slot->Reset.Step == 3 && !Slot->DrainTimedOut && Timer);
    Tick(1);
    CHECK(Completions == Before && Slot->Reset.Step == 0 && Slot->DrainTimedOut &&
          Slot->Dma.Phase == MtkSdDmaDraining && Slot->ActiveRequest == &Request && Timer);
    for (ULONG Pass = 0; Pass < 5; ++Pass) {
        Tick(1);
    }
    CHECK(Completions == Before && Slot->ActiveRequest == &Request);
    ReleaseStop();
    Tick(1);
    CheckCompletion(Before, STATUS_IO_TIMEOUT);
    CHECK(Slot->Dma.Phase == MtkSdDmaIdle && Slot->DataBytes == 0 && !Timer);
    CHECK(Request.Command.BlockCount == 4 && !Slot->HostReady);
    CHECK(Bus(SdResetHost, SdResetTypeCmd) == STATUS_SUCCESS && Slot->HostReady);
    CHECK(Bus(SdSetClock, 400) == STATUS_SUCCESS);

    /* Suspend with the engine still running: the SG read is held until STOP
     * finishes or, after 20 ms, the reset of MSDC1 ends the DMA, then fails
     * as a power transition does. */
    for (ULONG Hung = 0; Hung < 2; ++Hung) {
        BeginSgRead();
        Before = Completions;
        StopStuck = TRUE;
        Transition(Api.SaveContext);
        CHECK(Slot->Suspended && Queued && Slot->Dma.Phase == MtkSdDmaDraining);
        Tick(0);
        CHECK(Completions == Before && Slot->ActiveRequest == &Request && Timer);
        Tick(19);
        CHECK(Completions == Before && Slot->Reset.Step == 0 && Timer);
        if (Hung == 0) {
            ReleaseStop();
        } else {
            Tick(1);
            CHECK(Completions == Before && Slot->Reset.Step == 1 && Timer);
            Tick(98);
            CHECK(Completions == Before && StopStuck && Timer);
        }
        Tick(1);
        CheckCompletion(Before, STATUS_DEVICE_POWER_FAILURE);
        CHECK(!StopStuck && Slot->Dma.Phase == MtkSdDmaIdle && Slot->DataBytes == 0 && !Timer);
        Transition(Api.RestoreContext);
        CHECK(Bus(SdResetHost, SdResetTypeCmd) == STATUS_SUCCESS && !Slot->Suspended);
    }
}

/* The DMA writes the caller's pages from the command's response on. A
 * StartTransfer that finds the slot suspended completes once the engine has
 * stopped, whether the DPC ran before it or not. */
static void
StartTransferAfterLoss(void)
{
    ULONG Before;

    for (ULONG Case = 0; Case < 2; ++Case) {
        BeginSgCommand();
        Before = Completions;
        StopStuck = TRUE;
        Transition(Api.SaveContext);
        CHECK(Slot->Suspended && Queued);
        if (Case != 0) {
            Tick(0);
            CHECK(Slot->Dma.Phase == MtkSdDmaDraining && Slot->DataBytes != 0 && Timer);
        }
        CHECK(Issue() == STATUS_PENDING && Slot->ActiveRequest == &Request && Queued);
        Tick(1);
        CHECK(Completions == Before && Slot->Dma.Phase == MtkSdDmaDraining && Timer);
        ReleaseStop();
        Tick(1);
        CheckCompletion(Before, STATUS_DEVICE_POWER_FAILURE);
        CHECK(Slot->Dma.Phase == MtkSdDmaIdle && Slot->DataBytes == 0 && !Timer);
        /* With the engine idle a late StartTransfer is refused at once. */
        CHECK(IssueRejected(&Request, STATUS_DEVICE_NOT_READY));
        Transition(Api.RestoreContext);
        CHECK(Bus(SdResetHost, SdResetTypeCmd) == STATUS_SUCCESS);
    }
}

/* CMD7 with the card's RCA, after which the slot knows whom to ask CMD13. */
static void
SelectCard(void)
{
    Command(7, SdResponseTypeR1B);
    Request.Command.Argument = 0x00010000U;
    CHECK(Issue() == STATUS_PENDING);
    AnswerCommand(0x700U, STATUS_SUCCESS);
    CHECK(Slot->RcaValid && Slot->Rca == 1U && Slot->PortRca == 1U);
}

/* SDPORT completes the failed request's IRP after SdResetHost whatever that
 * returns, so the reset itself has to end the DMA, STOP or no STOP. */
static void
ResetEndsDma(void)
{
    const SDPORT_BUS_OPERATION_TYPE Types[] = {SdResetHost, SdResetHw};

    for (ULONG Case = 0; Case < RTL_NUMBER_OF(Types); ++Case) {
        ULONG Before;
        ULONGLONG Started;

        BeginSgRead();
        Before = Completions;
        Now += TEST_TICK_100NS - Now % TEST_TICK_100NS + 120000U;
        Started = Now;
        StopStuck = TRUE;
        CHECK(Bus(Types[Case], SdResetTypeCmd) == STATUS_SUCCESS && !StopStuck && Slot->HostReady);
        /* The reset, which begins with a STOP of its own, comes 20 ms after
         * the first one, or at the clock tick that follows. */
        CHECK(StopAt - Started >= SD_DMA_STOP_TIMEOUT_100NS &&
              StopAt - Started <= SD_DMA_STOP_TIMEOUT_100NS + TEST_TICK_100NS);
        CHECK(Slot->Dma.Phase == MtkSdDmaIdle && Slot->DataBytes == 0 &&
              (Registers[MSDC_DMA_CFG / 4] & 1U) == 0);
        CHECK(Slot->ActiveRequest == NULL && Completions == Before && !Timer);
        CHECK(Bus(SdSetClock, 400) == STATUS_SUCCESS);
    }
    CHECK(Bus(SdSetBusWidth, SdBusWidth4Bit) == STATUS_SUCCESS);

    /* A DMA that writes the caller's pages is reset until it ends. */
    BeginSgRead();
    const ULONG Lost = Completions;
    StopStuck = TRUE;
    ResetsLost = 3;
    CHECK(Bus(SdResetHost, SdResetTypeCmd) == STATUS_SUCCESS && !StopStuck && ResetsLost == 0);
    CHECK(Slot->HostReady && Slot->Dma.Phase == MtkSdDmaIdle && Slot->DataBytes == 0);
    CHECK(Slot->ActiveRequest == NULL && Completions == Lost && !Timer);
    /* SdResetHw above began an identification: the card is to be selected again. */
    CHECK(!Slot->RcaValid);
    SelectCard();
}

/* The MSDC1 line is level triggered and exclusive. Whatever the slot's
 * state, an enabled source is masked and the interrupt claimed; a source
 * the driver never arms is cleared, one an engine consumes is left for it.
 * The ISR declines only while MSDC_INTEN is zero. */
static void
InterruptNotReady(void)
{
    ULONG Events, Errors, WritesBefore;
    BOOLEAN Changed, Sdio, Tuning;
    BOOLEAN *const States[] = {&Slot->HostReady, &Slot->Busy, &Slot->Suspended};

    for (ULONG Case = 0; Case < RTL_NUMBER_OF(States); ++Case) {
        const BOOLEAN Saved = *States[Case];
        *States[Case] = Case == 0 ? FALSE : TRUE;
        Registers[MSDC_INTEN / 4] = MTK_SD_COMMAND_IRQ_MASK | 0x5U;
        Registers[MSDC_INT / 4] = MTK_SD_COMMAND_IRQ_READY | 0x4U;
        Irql = (KIRQL)4;
        CHECK(Api.Interrupt(Slot, &Events, &Errors, &Changed, &Sdio, &Tuning));
        CHECK(Events == 0 && Errors == 0 && !Changed && !Sdio && !Tuning);
        CHECK(Registers[MSDC_INTEN / 4] == 0 && Registers[MSDC_INT / 4] == MTK_SD_COMMAND_IRQ_READY);
        /* Masked, the line is idle: a second delivery is declined. */
        WritesBefore = MmioWrites;
        CHECK(!Api.Interrupt(Slot, &Events, &Errors, &Changed, &Sdio, &Tuning) && MmioWrites == WritesBefore);
        Irql = PASSIVE_LEVEL;
        Tick(0);
        CHECK(Registers[MSDC_INTEN / 4] == 0 && Slot->ActiveRequest == NULL);
        *States[Case] = Saved;
        Registers[MSDC_INT / 4] = 0;
    }
    /* MSDC1 status that reads all ones shows nothing idle: every source is
     * masked anyway, the interrupt claimed and counted, and the slot DPC
     * notes the claims once. */
    const LONG UnreadBefore = Slot->UnreadInterrupts;
    Registers[MSDC_INTEN / 4] = MTK_SD_COMMAND_IRQ_MASK;
    Irql = (KIRQL)4;
    MmioReadsLost = TRUE;
    WritesBefore = MmioWrites;
    CHECK(Api.Interrupt(Slot, &Events, &Errors, &Changed, &Sdio, &Tuning));
    CHECK(Events == 0 && Errors == 0 && !Changed && !Sdio && !Tuning);
    MmioReadsLost = FALSE;
    CHECK(Registers[MSDC_INTEN / 4] == 0 && MmioWrites == WritesBefore + 1 &&
          Slot->UnreadInterrupts == UnreadBefore + 1 && Queued);
    Irql = PASSIVE_LEVEL;
    Tick(0);
    CHECK(LastNote()->Status == (ULONG)(UnreadBefore + 1) && LastNote()->Value == SD_NOTE_INTERRUPT_UNREAD);
    CHECK(Slot->UnreadNoted == (ULONG)(UnreadBefore + 1) && Registers[MSDC_INTEN / 4] == 0 &&
          Slot->ActiveRequest == NULL && !Queued);
}

static void
Transition(PSDPORT_SAVE_CONTEXT Callback)
{
    CHECK(Callback != NULL && Irql == PASSIVE_LEVEL && !ControlHeld);
    if (Callback != NULL) {
        Irql = DISPATCH_LEVEL;
        Callback(Slot);
        CHECK(Irql == DISPATCH_LEVEL && !Locked && !ControlHeld);
        Irql = PASSIVE_LEVEL;
    }
}

/*
 * D2 with SDPORT's own calls (SdhostPdoPowerDownD2 0x9000, SdhostPdoPowerUpD2
 * 0x9240): the card stays powered and selected, and SDPORT does not identify it
 * again, so everything but the card clock has to be there afterwards.
 */
static void
PowerTransitions(void)
{
    CHECK(Bus(SdSetBusWidth, SdBusWidth4Bit) == STATUS_SUCCESS);
    CHECK(Bus(SdSetPower, TRUE) == STATUS_SUCCESS && Slot->HostReady && Slot->HostClockOpen);
    CHECK(Bus(SdSetClock, 25000) == STATUS_SUCCESS);
    const ULONG Config = Registers[MSDC_CFG / 4];
    const ULONG Sdc = Registers[TEST_SDC_CFG / 4];
    const ULONG Patch = Registers[TEST_PATCH0 / 4];
    const ULONG StartsBefore = Starts;
    const ULONG RailsBefore = RailCalls;
    ULONG Before = Completions;
    Transition(Api.SaveContext);
    CHECK(Slot->Suspended);
    CHECK(!Queued);
    CHECK(Slot->Power.Settled);
    CHECK(LastNote()->Value == SD_NOTE_SUSPENDED && LastNote()->Status == STATUS_SUCCESS);
    Command(13, SdResponseTypeR1);
    CHECK(IssueRejected(&Request, STATUS_DEVICE_NOT_READY));
    /* D2 stops the card clock while keeping HCLK, the MSDC1 source and the card rails. */
    CHECK(Bus(SdSetVoltage, SdBusVoltageOff) == STATUS_SUCCESS && RailCalls == RailsBefore);
    CHECK((Registers[MSDC_CFG / 4] & MSDC_CARD_CLOCK) == 0 && Hclk && Source);

    /* MSDC1 lost its registers on the way. */
    Registers[MSDC_CFG / 4] = 0;
    Registers[TEST_SDC_CFG / 4] = 0;
    Registers[TEST_PATCH0 / 4] = 0;
    CHECK(Bus(SdResetHw, 0) == STATUS_SUCCESS && Bus(SdResetHost, SdResetTypeAll) == STATUS_SUCCESS);
    CHECK(Bus(SdSetVoltage, SdBusVoltage33) == STATUS_SUCCESS && Bus(SdSetClock, 25000) == STATUS_SUCCESS);
    CHECK(Slot->Suspended && Slot->RcaValid);
    Transition(Api.RestoreContext);
    CHECK(!Slot->Suspended && LastNote()->Value == SD_NOTE_RESUMED);
    CHECK(Slot->BusWidth == 4 && Slot->CardClockHz == 13000000 && Slot->RcaValid && Starts == StartsBefore);
    CHECK(Registers[MSDC_CFG / 4] == (Config | MSDC_CFG_PIO) && Registers[TEST_PATCH0 / 4] == Patch &&
          (Registers[TEST_SDC_CFG / 4] & TEST_SDC_WIDTH_MASK) == (Sdc & TEST_SDC_WIDTH_MASK));
    Before = Completions;
    CHECK(Issue() == STATUS_PENDING);
    AnswerCommand(0x900U, STATUS_SUCCESS);

    /* A request in flight fails; the DPC can come after RestoreContext. */
    for (ULONG Case = 0; Case < 2; ++Case) {
        Before = Completions;
        CHECK(Issue() == STATUS_PENDING);
        Transition(Api.SaveContext);
        CHECK(LastNote()->Value == SD_NOTE_SUSPENDED && LastNote()->Status == (ULONG)STATUS_DEVICE_BUSY);
        CHECK(!Timer && Queued && Completions == Before);
        if (Case != 0) {
            Transition(Api.RestoreContext);
            Tick(0);
            CHECK(Completions == Before && Slot->ActiveRequest == &Request);
            AnswerCommand(0x900U, STATUS_SUCCESS);
        } else {
            Tick(0);
            CheckCompletion(Before, STATUS_DEVICE_POWER_FAILURE);
            Transition(Api.RestoreContext);
        }
        CHECK(Bus(SdResetHost, SdResetTypeCmd) == STATUS_SUCCESS);
    }

    /* A bounce read ends although its DMA cannot; the common buffer stays. */
    BeginRead(512, 1, FALSE);
    Before = Completions;
    StopStuck = TRUE;
    ResetsLost = MAXULONG;
    Transition(Api.SaveContext);
    Tick(0);
    CheckCompletion(Before, STATUS_DEVICE_POWER_FAILURE);
    CHECK(ReadBuffer[1] == 0xCC && Slot->Dma.Phase == MtkSdDmaDraining && Frees == 1 && Source);
    CHECK(Bus(SdResetHw, 0) == STATUS_IO_TIMEOUT && !Slot->HostReady && Frees == 1);
    ReleaseStop();
    CHECK(Bus(SdResetHw, 0) == STATUS_SUCCESS && Slot->HostReady);
    CHECK(Bus(SdSetClock, 25000) == STATUS_SUCCESS);
    Transition(Api.RestoreContext);

    /* D2, then D3 and D0: SDPORT identifies the card and never calls
     * RestoreContext. CMD0 ends the suspend and what D2 kept. */
    CHECK(Bus(SdSetBusWidth, SdBusWidth4Bit) == STATUS_SUCCESS);
    Transition(Api.SaveContext);
    CHECK(Bus(SdSetVoltage, SdBusVoltageOff) == STATUS_SUCCESS && Bus(SdSetVoltage, SdBusVoltageOff) == STATUS_SUCCESS);
    CHECK(Bus(SdResetHw, 0) == STATUS_SUCCESS && Bus(SdResetHost, SdResetTypeAll) == STATUS_SUCCESS);
    CHECK(Bus(SdSetVoltage, SdBusVoltage33) == STATUS_SUCCESS && Bus(SdSetClock, 400) == STATUS_SUCCESS);
    CHECK(Slot->CardClockHz == 382352 && Slot->Suspended);
    Command(0, SdResponseTypeNone);
    CHECK(Issue() == STATUS_PENDING);
    AnswerCommand(0, STATUS_SUCCESS);
    CHECK(!Slot->Suspended && !Slot->RcaValid && Slot->BusWidth == 1 &&
          (Registers[TEST_SDC_CFG / 4] & TEST_SDC_WIDTH_MASK) == 0);
    SelectCard();

    /* SaveContext between the steps of a reset touches no register. */
    SaveDuringReset = TRUE;
    CHECK(Bus(SdResetHw, 0) == STATUS_SUCCESS && !SaveDuringReset && Slot->Suspended);
    Transition(Api.RestoreContext);
    CHECK(Bus(SdSetClock, 25000) == STATUS_SUCCESS);
    SelectCard();

    /* A bus clock that does not open fails a full reset; the next one works. */
    MethodFault = 1;
    CHECK(Bus(SdResetHost, SdResetTypeAll) == STATUS_IO_DEVICE_ERROR && !Slot->HostReady);
    CHECK(IssueRejected(&Request, STATUS_DEVICE_NOT_READY));
    MethodFault = 0;
    CHECK(Bus(SdResetHost, SdResetTypeAll) == STATUS_SUCCESS && Bus(SdSetClock, 25000) == STATUS_SUCCESS);

    /* The source and HCLK stay open through D3 for the dump path; only the
     * card clock stops (SCOP(3) closes them in Cleanup). */
    CHECK(Bus(SdSetClock, 0) == STATUS_SUCCESS && Source && Hclk);
    CHECK((Registers[MSDC_CFG / 4] & MSDC_CARD_CLOCK) == 0);
    CHECK(Bus(SdSetPower, FALSE) == STATUS_SUCCESS && !Slot->Power.Settled && Hclk && Source);
    CHECK(Bus(SdSetPower, TRUE) == STATUS_SUCCESS && Bus(SdSetClock, 25000) == STATUS_SUCCESS);
    CHECK(!Api.GetWriteProtectState(Slot));
    SelectCard();
}

static void
ResetAfterCardRemoval(void)
{
    /* SDCD low or unreadable with a card that answers CMD13 keeps the card. */
    for (ULONG Case = 0; Case < 2; ++Case) {
        const ULONG Before = Completions;

        Command(13, SdResponseTypeR1);
        CHECK(Issue() == STATUS_PENDING);
        Card = FALSE;
        UnknownCardState = Case == 0;
        CHECK(Bus(SdResetHost, SdResetTypeCmd) == STATUS_SUCCESS && !Slot->CardRemoved);
        CHECK(Slot->CardPresent == (Case == 0) && Slot->ActiveRequest == NULL && Completions == Before);
        CHECK(!Api.GetWriteProtectState(Slot) && !Slot->CardDoubt);
        UnknownCardState = FALSE;
        Card = TRUE;
    }
    CHECK(Bus(SdResetHost, SdResetTypeDat) == STATUS_SUCCESS && Slot->CardPresent);

    BeginRead(512, 1, FALSE);
    const ULONG Before = Completions;
    const ULONG FreesBeforeReset = Frees;
    StopStuck = TRUE;
    ResetsLost = MAXULONG;
    CHECK(Bus(SdResetHost, SdResetTypeCmd) == STATUS_IO_TIMEOUT);
    CHECK(Slot->ActiveRequest == NULL && Completions == Before);
    CHECK(Slot->Dma.Phase == MtkSdDmaDraining && Frees == FreesBeforeReset);
    Command(13, SdResponseTypeR1);
    CHECK(IssueRejected(&Request, STATUS_DEVICE_NOT_READY));
    Tick(0);
    CHECK(Completions == Before + 1 && Frees == FreesBeforeReset);
    ReleaseStop();
    CHECK(Bus(SdResetHost, SdResetTypeCmd) == STATUS_SUCCESS);
}

static void
TimeoutAndRemoval(void)
{
    /* A command the card never answers has CMD_TIMEOUT, 500 ms; MSDC1 is reset
     * and the command sent once more. The request ends 50 ms before SDPORT's
     * 1 s timer, and the next command goes out. */
    ULONG Before = Completions;
    ULONG ClearsBefore = FifoClears;
    ULONG CommandsBefore = Commands;
    Command(13, SdResponseTypeR1);
    CHECK(Issue() == STATUS_PENDING);
    Tick(499);
    CHECK(Completions == Before && Slot->Command.Phase != MtkSdCommandIdle);
    Tick(1);
    CHECK(Completions == Before && FifoClears == ClearsBefore + 1 && Slot->WaitingForBus);
    Tick(1);
    CHECK(Commands == CommandsBefore + 2 && !Slot->WaitingForBus);
    Tick(448);
    CHECK(Completions == Before && Slot->Command.Phase != MtkSdCommandIdle);
    Tick(1);
    CheckCompletion(Before, STATUS_IO_TIMEOUT);
    CHECK(Commands == CommandsBefore + 2 && FifoClears == ClearsBefore + 2 && Slot->Command.Phase == MtkSdCommandIdle);
    CHECK(Issue() == STATUS_PENDING);
    AnswerCommand(0x900U, STATUS_SUCCESS);
    /* Stock gives an R1B command 5 s; SDPORT takes no answer after 1 s. */
    Before = Completions;
    CommandsBefore = Commands;
    Command(7, SdResponseTypeR1B);
    Request.Command.Argument = 0x12340000U;
    CHECK(Issue() == STATUS_PENDING);
    Tick(949);
    CHECK(Completions == Before && Slot->Command.Phase != MtkSdCommandIdle);
    Tick(1);
    CheckCompletion(Before, STATUS_IO_TIMEOUT);
    CHECK(Commands == CommandsBefore + 1 && !Slot->RcaValid);
    SelectCard();
    CHECK(Bus(SdResetHost, SdResetTypeCmd) == STATUS_SUCCESS);

    PullCard();
    ReturnCard();

    BeginRead(512, 1, FALSE);
    Before = Completions;
    StopStuck = TRUE;
    ResetsLost = MAXULONG;
    Tick((ULONG)(SD_REQUEST_TIMEOUT_100NS / 10000ULL));
    CHECK(Completions == Before && Timer && Slot->Dma.Phase == MtkSdDmaDraining);
    const ULONG StopTimeoutMs = (ULONG)(SD_DMA_STOP_TIMEOUT_100NS / 10000ULL);
    Tick(StopTimeoutMs - 1);
    CHECK(Completions == Before && Slot->Reset.Step == 0 && Slot->Dma.Phase == MtkSdDmaDraining);
    Tick(1);
    CHECK(Completions == Before && Slot->Reset.Step != 0 && Timer);
    Tick(99);
    CHECK(Completions == Before && Slot->Reset.Step != 0 && Timer);
    Tick(99);
    CheckCompletion(Before, STATUS_IO_TIMEOUT);
    CHECK(ReadBuffer[1] == 0xCC && !Timer && Frees == 1);
    CHECK(Bus(SdResetHost, SdResetTypeCmd) == STATUS_IO_TIMEOUT && Frees == 1);
    ReleaseStop();
    CHECK(Bus(SdResetHost, SdResetTypeCmd) == STATUS_SUCCESS);

    BeginRead(512, 1, FALSE);
    Before = Completions;
    ULONG FreesBeforeQuiesce = Frees;
    ULONGLONG QuiesceStarted = Now;
    StopStuck = TRUE;
    ResetsLost = MAXULONG;
    CHECK(Bus(SdSetPower, FALSE) == STATUS_IO_TIMEOUT);
    /* STOP's 20 ms, then the reset with both of its STOPs stuck. */
    CHECK(Now - QuiesceStarted >= SD_DMA_STOP_TIMEOUT_100NS + 2U * 990000ULL &&
          Slot->Dma.Phase == MtkSdDmaDraining && Frees == FreesBeforeQuiesce);
    CHECK(Slot->ActiveRequest == NULL && Completions == Before);
    ReleaseStop();
    CHECK(Bus(SdSetPower, FALSE) == STATUS_SUCCESS);
    CHECK(!Slot->Power.Settled && ReadBuffer[1] == 0xCC && Hclk && Source);
    CHECK(Bus(SdSetPower, TRUE) == STATUS_SUCCESS);

    /* The next Initialize publishes a fresh controller with zero transfers.
     * Inspect the active slot's power-transition record before that reset. */
    CHECK(SdIoWrites > 0 && LastSdIo.Version == 5 && LastSdIo.ReadCommands > 0);
    CHECK(LastSdIo.PollWakes > 0 && LastSdIo.Interrupts > 0);

    /* Removal with a STOP that only the core reset ends still releases
     * everything. */
    BeginRead(512, 1, FALSE);
    Before = Completions;
    StopStuck = TRUE;
    Api.Cleanup(&Miniport);
    CHECK(Slot->ActiveRequest == NULL && Completions == Before && !StopStuck && TopUnmaps == TopMaps);
    CHECK(!Slot->Power.Settled && !Hclk && !Source && Frees == 2 && AdapterPuts == 3 && References == 0);
    Api.Cleanup(&Miniport);
    CHECK(Frees == 2 && AdapterPuts == 3 && References == 0 && Completions == Before);

    CHECK(Initialize(MSDC1_BASE, MSDC1_REGISTER_BYTES, FALSE) == STATUS_SUCCESS);
    CHECK(Bus(SdSetClock, 400) == STATUS_SUCCESS && Bus(SdSetPower, TRUE) == STATUS_SUCCESS);
    BeginRead(512, 1, FALSE);
    Before = Completions;
    StopStuck = TRUE;
    ResetsLost = MAXULONG;
    Transition(Api.SaveContext);
    CHECK(Queued && !Timer && Completions == Before);
    ULONG DrainsBefore = RailDrains, RailsBefore = RailCalls;
    Slot->Power.ModuleLocked = TRUE;
    Api.Cleanup(&Miniport);
    CHECK(RailDrains == DrainsBefore + 1 && RailCalls == RailsBefore && !Slot->Power.ModuleLocked);
    CHECK(Slot->ActiveRequest == NULL && Completions == Before);
    CHECK(Slot->Power.Settled && Hclk && Source && References == 0);
    CHECK(Frees == 2 && AdapterPuts == 3 && ReadBuffer[1] == 0xCC && !Timer && !Queued);
}

static void
CardNotifications(void)
{
    ULONG Before, Mark, Opens, Closed;
    OfferCardNotify = TRUE;
    RefuseCardNotify = TRUE;
    // Start a new controller fixture after the preceding stuck-DMA teardown test.
    ReleaseStop();
    Registers[MSDC_CFG / 4] &= ~MSDC_CARD_CLOCK;
    Registers[MSDC_INT / 4] = 0;
    Registers[MSDC_INTEN / 4] = 0;
    Hclk = Source = FALSE;
    // Release the prior test's quarantined allocation only after the fixture reset.
    ReleaseDma(Slot);
    Card = TRUE;
    PendingIo = TRUE;
    CHECK(Initialize(MSDC1_BASE, MSDC1_REGISTER_BYTES, FALSE) == STATUS_SUCCESS);
    CHECK(CardWorkAllocs == 1 && CardWorkFrees == 1 && !NotifyCard && !CardNotifyRefs);
    Api.Cleanup(&Miniport);

    RefuseCardNotify = FALSE;
    CHECK(Initialize(MSDC1_BASE, MSDC1_REGISTER_BYTES, FALSE) == STATUS_SUCCESS);
    CHECK(CardWorkAllocs == 2 && CardWorkFrees == 1 && NotifyCard && CardNotifyRefs == 1 &&
          CardNotifyRegistrations == 1 && CardIdle);
    CHECK(Bus(SdSetClock, 25000) == STATUS_SUCCESS && Bus(SdSetPower, TRUE) == STATUS_SUCCESS);
    Before = Completions;
    Command(13, SdResponseTypeR1);
    CHECK(Issue() == STATUS_PENDING);
    Card = FALSE;
    Mark = IoctlAllocations;
    Opens = CardWorkQueues;
    NotifyCard(Slot, 0x82);
    CHECK(CardWorkQueues == Opens && !PendingCardWork);
    /* The notification queues a passive worker, which samples GPIO7 once. */
    NotifyCard(Slot, SD_MEDIA_ABSENT_NOTIFY);
    CHECK(PendingCardWork && !CardIdle && IoctlAllocations == Mark && Completions == Before);
    CHECK(Slot->CardPresent && !Slot->CardRemoved && Slot->ActiveRequest == &Request);
    CHECK(IssueRejected(&Other, STATUS_DEVICE_BUSY));
    Before = Completions;
    RunCardWorker();
    CHECK(!Slot->CardPresent && !Slot->CardRemoved && CardIdle && !Queued);
    CHECK(IoctlAllocations == Mark + 1);
    AnswerCommand(0x900U, STATUS_SUCCESS);

    Card = TRUE;
    NotifyCard(Slot, SD_MEDIA_PRESENT_NOTIFY);
    RunCardWorker();
    CHECK(Slot->CardPresent && !Slot->CardRemoved);
    SelectCard();

    /* Both notifications arrive before the PASSIVE worker reads SDCD, which
     * finds the card: a contact that bounced as the card seated, or a
     * glitch on GPIO7. The boot disk stays and the read in flight ends well. */
    BeginRead(512, 1, FALSE);
    Before = Completions;
    Opens = CardWorkQueues;
    NotifyCard(Slot, SD_MEDIA_ABSENT_NOTIFY);
    NotifyCard(Slot, SD_MEDIA_PRESENT_NOTIFY);
    CHECK(CardWorkQueues == Opens + 1 && Slot->ActiveRequest && Completions == Before);
    RunCardWorker();
    CHECK(Slot->CardPresent && !Slot->CardRemoved);
    Registers[MSDC_INT / 4] = MTK_SD_DMA_IRQ_COMPLETE;
    Tick(1);
    CheckCompletion(Before, STATUS_SUCCESS);
    CHECK(ReadBuffer[1] == 0 && ReadBuffer[513] == 0xCC);

    /* A direct query uses the same single sample as the passive worker. */
    Mark = IoctlAllocations;
    Card = FALSE;
    CHECK(!Api.GetCardDetectState(Slot) && !Slot->CardRemoved &&
          IoctlAllocations == Mark + 1);
    Card = TRUE;

    NotifyCard(Slot, SD_MEDIA_PRESENT_NOTIFY);
    CHECK(PendingCardWork);
    Closed = CardWorkFrees;
    Api.Cleanup(&Miniport);
    CHECK(!NotifyCard && !PendingCardWork && !CardNotifyRefs && CardIdle &&
          CardNotifyUnregistrations == 1 && CardWorkFrees == Closed + 1);
    OfferCardNotify = FALSE;
}

/*
 * Crash dump and hibernation. dumpsdport gives the dump copy a zeroed private
 * extension and polls it at HIGH_LEVEL with interrupts off: Interrupt about
 * every microsecond until it reports events, then RequestDpc, until the
 * request needs no more events. Past its deadline it calls RequestDpc with
 * SDPORT_EVENT_ERROR. DumpHook plays the controller while it polls.
 */
static DECLSPEC_ALIGN(16) UCHAR DumpStorage[sizeof(MTK_SD_SLOT)];
static DECLSPEC_ALIGN(16) UCHAR DumpDescriptors[MTK_SD_DUMP_TABLE_BYTES];
#define TEST_DUMP_TABLE 0x40000000U
#define TEST_DUMP_ELEMENTS 17U
static void (*DumpHook)(ULONG Us);
static ULONG DumpHookAt, DumpHookEvents, DumpHookRx;
static union {
    SCATTER_GATHER_LIST List;
    UCHAR Bytes[sizeof(SCATTER_GATHER_LIST) + TEST_DUMP_ELEMENTS * sizeof(SCATTER_GATHER_ELEMENT)];
} DumpSg;

static void
RaiseAt(ULONG Us)
{
    if (Us == DumpHookAt) {
        Registers[MSDC_INT / 4] |= DumpHookEvents;
        if (DumpHookRx != 0) {
            FifoRxBytes = DumpHookRx;
        }
    }
}

static NTSTATUS
DumpPoll(PSDPORT_REQUEST Which, ULONG LimitUs)
{
    ULONG Events, Errors;
    BOOLEAN Changed, Sdio, Tuning;

    for (ULONG Us = 0; Which->RequiredEvents != 0; ++Us) {
        if (Us >= LimitUs) {
            Api.RequestDpc(Slot, Which, SDPORT_EVENT_ERROR, 0x11);
            return STATUS_IO_TIMEOUT;
        }
        if (DumpHook != NULL) {
            DumpHook(Us);
        }
        Events = Errors = 0xdeadbeefU;
        Changed = Sdio = Tuning = TRUE;
        if (Api.Interrupt(Slot, &Events, &Errors, &Changed, &Sdio, &Tuning)) {
            CHECK(Errors == 0 && !Changed && !Sdio && !Tuning && (Events & 0x80fbU) != 0);
            Api.RequestDpc(Slot, Which, Events & 0x80fbU, Errors);
        } else {
            CHECK(Events == 0 && Errors == 0 && !Changed && !Sdio && !Tuning);
        }
        CHECK(Irql == HIGH_LEVEL && !Locked && Registers[MSDC_INTEN / 4] == 0);
        Now += 10;
    }
    return Which->Status;
}

static NTSTATUS
DumpIssue(void)
{
    CHECK(Irql == HIGH_LEVEL);
    return Api.IssueRequest(Slot, &Request);
}

static void
DumpPio(UCHAR Index, USHORT Bytes, ULONG FirstRx)
{
    Command(Index, SdResponseTypeR1);
    Request.Type = SdRequestTypeCommandWithTransfer;
    Request.Command.Class = Index == 51 ? SdCommandClassApp : SdCommandClassStandard;
    Request.Command.TransferType = SdTransferTypeSingleBlock;
    Request.Command.TransferMethod = SdTransferMethodPio;
    Request.Command.TransferDirection = SdTransferDirectionRead;
    Request.Command.BlockSize = Bytes;
    Request.Command.BlockCount = 1;
    Request.Command.DataBuffer = ReadBuffer + 1;
    RtlFillMemory(ReadBuffer, Bytes + 2U, 0xCC);
    for (ULONG I = 0; I < Bytes; ++I) {
        FifoRx[I] = (UCHAR)(0x40U + I * 3U);
    }
    FifoRxBytes = 0;
    FifoRxArrive = FirstRx;
    FifoRxRead = 0;
}

static void
DumpSgTransfer(BOOLEAN Write)
{
    PSCATTER_GATHER_ELEMENT Element = DumpSg.List.Elements;
    ULONG Bytes = 0;

    Command(Write ? 25 : 18, SdResponseTypeR1);
    Request.Type = SdRequestTypeCommandWithTransfer;
    Request.Command.Class = SdCommandClassStandard;
    Request.Command.TransferType = SdTransferTypeMultiBlock;
    Request.Command.TransferMethod = SdTransferMethodSgDma;
    Request.Command.TransferDirection = Write ? SdTransferDirectionWrite : SdTransferDirectionRead;
    Request.Command.BlockSize = 512;
    Request.Command.BlockCount = (USHORT)(MTK_SD_DUMP_BYTES / 512U);
    Request.Command.Length = MTK_SD_DUMP_BYTES;
    Request.Command.Argument = 0x1000;
    Request.Command.UseAutoCmd12 = TRUE;
    Request.Command.ScatterGatherList = &DumpSg.List;
    Request.Command.DmaVirtualAddress = DumpDescriptors;
    Request.Command.DmaPhysicalAddress.QuadPart = TEST_DUMP_TABLE;
    /* 64 KiB from the middle of a page: 17 pages, none adjacent. */
    DumpSg.List.NumberOfElements = TEST_DUMP_ELEMENTS;
    for (ULONG I = 0; I < TEST_DUMP_ELEMENTS; ++I) {
        Element[I].Address.QuadPart = 0x81000000LL + (LONGLONG)I * 0x3000LL + (I == 0 ? 0x200 : 0);
        Element[I].Length = I == 0 ? 0xE00U : I == TEST_DUMP_ELEMENTS - 1 ? 0x200U : 0x1000U;
        Bytes += Element[I].Length;
    }
    CHECK(Bytes == MTK_SD_DUMP_BYTES);
    RtlFillMemory(DumpDescriptors, sizeof(DumpDescriptors), 0x5A);
}

static void
CheckDumpChain(void)
{
    const PSCATTER_GATHER_ELEMENT Element = DumpSg.List.Elements;
    const ULONG First = 2U * MTK_SD_DMA_GPD_BYTES;

    CHECK((DumpDescriptors[0] & 1U) != 0 && Registers[TEST_DMA_ADDRESS / 4] == TEST_DUMP_TABLE);
    for (ULONG I = 0; I < TEST_DUMP_ELEMENTS; ++I) {
        const UCHAR *Bd = DumpDescriptors + First + I * MTK_SD_DMA_BD_BYTES;
        const ULONG Address = (ULONG)Bd[8] | ((ULONG)Bd[9] << 8) | ((ULONG)Bd[10] << 16) | ((ULONG)Bd[11] << 24);
        const ULONG Length = (ULONG)Bd[12] | ((ULONG)Bd[13] << 8) | ((ULONG)Bd[14] << 16) | ((ULONG)Bd[15] << 24);
        CHECK(Address == Element[I].Address.LowPart && Length == Element[I].Length);
        CHECK(((Bd[0] & 1U) != 0) == (I == TEST_DUMP_ELEMENTS - 1));
    }
    /* The chain stays inside one map register's descriptor buffer. */
    CHECK(First + TEST_DUMP_ELEMENTS * MTK_SD_DMA_BD_BYTES <= MTK_SD_DUMP_TABLE_BYTES);
}

static void
DumpMode(void)
{
    MTK_SD_SLOT *const Live = Slot;
    const ULONG RailsBefore = RailCalls, MarksBefore = Marks, WorkBefore = WorkQueues;
    const ULONG RefsBefore = References, AllocsBefore = Allocations, HrBefore = HrAllocs;
    const ULONG IoctlBefore = IoctlAllocations, PadsBefore = PadWrites;
    const ULONG ClockCalls = Writes[0] + Writes[1] + Writes[2] + Writes[3];
    SDPORT_CAPABILITIES Capabilities;
    ULONG Before, Started, Stopped, Commanded;

    /* The live slot was cleaned up; the dump copy finds the bus clock and the
     * source as the running driver keeps them, and the card clock running. */
    Hclk = Source = TRUE;
    Registers[MSDC_CFG / 4] = MSDC_CARD_CLOCK;
    Registers[MSDC_INTEN / 4] = 0;
    Registers[MSDC_INT / 4] = 0;
    Registers[MSDC_DMA_CFG / 4] = 0;
    Registers[TEST_DMA_CONTROL / 4] = 0;
    Registers[MSDC_PS / 4] = MSDC_DAT0;
    StopStuck = FALSE;
    ResetsLost = 0;
    Irql = HIGH_LEVEL;
    CHECK(DriverEntry(NULL, NULL) == STATUS_SUCCESS && Api.CrashdumpSupported && Marks == MarksBefore);
    Slot = (MTK_SD_SLOT *)DumpStorage;
    RtlFillMemory(DumpStorage, sizeof(DumpStorage), 0);
    Slot->CrashdumpMode = TRUE; // the harness stubs see a dump slot from here on
    CHECK(Initialize(MSDC1_BASE, MSDC1_REGISTER_BYTES, TRUE) == STATUS_SUCCESS);
    CHECK(Slot->CrashdumpMode && Slot->Bounce == Slot->DumpPio && Slot->AcpiDevice == NULL &&
          Slot->RecordWork == NULL && Slot->PollTimer == NULL && Slot->CommonBuffer == NULL);
    CHECK(References == RefsBefore && Allocations == AllocsBefore && HrAllocs == HrBefore &&
          IoctlAllocations == IoctlBefore);
    Api.GetSlotCapabilities(Slot, &Capabilities);
    CHECK(Capabilities.DmaDescriptorSize == MTK_SD_DUMP_TABLE_BYTES);

    /* SdhostDumpOpen: resets, 3.3 V, 400 kHz, all without ACPI or the PMIC. */
    CHECK(Bus(SdResetHw, 0) == STATUS_SUCCESS);
    CHECK(Bus(SdResetHost, SdResetTypeAll) == STATUS_SUCCESS && Slot->HostReady);
    CHECK((Registers[MSDC_CFG / 4] & MSDC_CARD_CLOCK) == 0);
    CHECK(Bus(SdSetVoltage, SdBusVoltage33) == STATUS_SUCCESS);
    CHECK(Bus(SdSetClock, 400) == STATUS_SUCCESS && Slot->CardClockHz == 400000U);
    CHECK((Registers[MSDC_CFG / 4] & MSDC_CARD_CLOCK) != 0);
    CHECK(Bus(SdSetBusWidth, SdBusWidth1Bit) == STATUS_SUCCESS && Slot->BusWidth == 1);
    CHECK(Api.GetCardDetectState(Slot) && !Api.GetWriteProtectState(Slot));
    Api.SaveContext(Slot);
    Api.RestoreContext(Slot);
    CHECK(!Slot->Suspended);
    CHECK(RailCalls == RailsBefore && PadWrites == PadsBefore && IoctlAllocations == IoctlBefore &&
          Writes[0] + Writes[1] + Writes[2] + Writes[3] == ClockCalls);

    DumpPort = TRUE;
    /* CMD8, answered some polls later. */
    Before = Completions;
    Command(8, SdResponseTypeR1);
    Request.Command.Argument = 0x1AA;
    CHECK(DumpIssue() == STATUS_PENDING && Request.RequiredEvents == SDPORT_EVENT_CARD_RESPONSE);
    Registers[TEST_RESPONSE / 4] = 0x1AA;
    DumpHook = RaiseAt;
    DumpHookAt = 40;
    DumpHookEvents = MTK_SD_COMMAND_IRQ_READY;
    DumpHookRx = 0;
    CHECK(DumpPoll(&Request, 5000) == STATUS_SUCCESS && Completions == Before + 1 && Completed == &Request);
    {
        ULONG Response = 0;
        Api.GetResponse(Slot, &Request.Command, &Response);
        CHECK(Response == 0x1AA);
    }
    /* A CRC error ends the request with its status. */
    Before = Completions;
    CHECK(DumpIssue() == STATUS_PENDING);
    DumpHookAt = 3;
    DumpHookEvents = MTK_SD_COMMAND_IRQ_READY | MTK_SD_COMMAND_IRQ_CRC;
    CHECK(DumpPoll(&Request, 5000) == STATUS_CRC_ERROR && Completions == Before + 1);
    /* A request refused at once returns its status and is not completed. */
    Before = Completions;
    Command(27, SdResponseTypeR1);
    Request.Command.Class = SdCommandClassStandard;
    CHECK(DumpIssue() == STATUS_NOT_SUPPORTED && Request.RequiredEvents == 0 &&
          Request.Status == STATUS_NOT_SUPPORTED && Completions == Before && Slot->ActiveRequest == NULL);

    /* ACMD51 (SCR, 8 bytes) through the FIFO. */
    Before = Completions;
    NestedIssues = 0;
    Commanded = Commands;
    DumpPio(51, 8, 8);
    const ULONG Clears = FifoClears;
    CHECK(DumpIssue() == STATUS_PENDING && Commands == Commanded + 1 && DataTimeoutSet(FALSE));
    CHECK((Registers[MSDC_CFG / 4] & MSDC_CFG_PIO) != 0 && FifoClears == Clears + 1 && Slot->Fifo);
    Registers[TEST_RESPONSE / 4] = 0x920;
    DumpHookAt = 2;
    DumpHookEvents = MTK_SD_COMMAND_IRQ_READY | MTK_SD_DMA_IRQ_COMPLETE;
    CHECK(DumpPoll(&Request, 5000) == STATUS_SUCCESS && NestedIssues == 1 && NestedStatus == STATUS_PENDING);
    CHECK(Completions == Before + 2 && Request.Type == SdRequestTypeStartTransfer);
    CHECK(SameBytes(ReadBuffer + 1, FifoRx, 8) && ReadBuffer[9] == 0xCC && ReadBuffer[0] == 0xCC);
    CHECK(FifoRxRead == 8 && Slot->DataBytes == 0 && !Slot->Fifo && Registers[MSDC_DMA_CFG / 4] == 0);

    /* CMD6 (64 bytes): the transfer-complete bit comes before the last words. */
    Before = Completions;
    DumpPio(6, 64, 32);
    CHECK(DumpIssue() == STATUS_PENDING);
    Registers[MSDC_INT / 4] |= MTK_SD_COMMAND_IRQ_READY | MTK_SD_DMA_IRQ_COMPLETE;
    DumpHookAt = 25;
    DumpHookEvents = 0;
    DumpHookRx = 64;
    CHECK(DumpPoll(&Request, 5000) == STATUS_SUCCESS && Completions == Before + 2);
    CHECK(SameBytes(ReadBuffer + 1, FifoRx, 64) && ReadBuffer[65] == 0xCC);
    /* Words that never come fail the transfer, bounded; MSDC1 and its FIFO
     * are reset (msdc_reset_hw) and the slot stays usable. */
    Before = Completions;
    DumpPio(6, 64, 32);
    DumpHookRx = 0;
    CHECK(DumpIssue() == STATUS_PENDING);
    Registers[MSDC_INT / 4] |= MTK_SD_COMMAND_IRQ_READY | MTK_SD_DMA_IRQ_COMPLETE;
    const ULONG ClearsBeforeFailure = FifoClears;
    CHECK(DumpPoll(&Request, 5000) == STATUS_IO_DEVICE_ERROR && Completions == Before + 2);
    CHECK(Slot->DataBytes == 0);
    CHECK(FifoClears > ClearsBeforeFailure);
    CHECK(Bus(SdResetHost, SdResetTypeCmd) == STATUS_SUCCESS &&
          Slot->CardClockHz == 400000U);

    /* dumpsdport asks for the live slot's rate, also of a card the live slot
     * ran at 208 MHz (0x3064). The divider is figured from the fastest source,
     * so the card never runs faster than 25 MHz. */
    CHECK(Bus(SdSetBusWidth, SdBusWidth4Bit) == STATUS_SUCCESS && Slot->BusWidth == 4);
    CHECK(Bus(SdSetClock, 25000) == STATUS_SUCCESS && Slot->CardClockHz == 25000000U);
    CHECK(Bus(SdSetClock, 208000) == STATUS_SUCCESS && Slot->CardClockHz == 25000000U);

    /* A 64 KiB read by scatter/gather DMA through the port's descriptor buffer. */
    DmaTable = DumpDescriptors;
    DmaTableAddress = TEST_DUMP_TABLE;
    Before = Completions;
    Started = Starts;
    Stopped = Stops;
    DumpSgTransfer(FALSE);
    CHECK(DumpIssue() == STATUS_PENDING && (Registers[MSDC_CFG / 4] & MSDC_CFG_PIO) == 0);
    CHECK(Slot->CardClockHz == 25000000U && DataTimeoutSet(FALSE));
    CheckDumpChain();
    Registers[TEST_RESPONSE / 4] = 0x900;
    Registers[MSDC_INT / 4] |= MTK_SD_COMMAND_IRQ_READY;
    DumpHookAt = 60;
    DumpHookEvents = MTK_SD_DMA_IRQ_COMPLETE | MSDC_AUTO_STOP_OK;
    DumpHookRx = 0;
    CHECK(DumpPoll(&Request, 5000) == STATUS_SUCCESS && Completions == Before + 2);
    CHECK(Starts == Started + 1 && Stops == Stopped + 1 && Request.Command.BlockCount == 0);
    CHECK(Slot->Dma.Phase == MtkSdDmaIdle && Slot->DataBytes == 0);

    /* The same for a write; the payload is already in the caller's pages. */
    Before = Completions;
    Started = Starts;
    DumpSgTransfer(TRUE);
    CHECK(DumpIssue() == STATUS_PENDING && Starts == Started && DataTimeoutSet(TRUE));
    CheckDumpChain();
    Registers[MSDC_INT / 4] |= MTK_SD_COMMAND_IRQ_READY;
    Registers[MSDC_PS / 4] = 0;
    DumpHookAt = 30;
    DumpHookEvents = MTK_SD_DMA_IRQ_COMPLETE | MSDC_AUTO_STOP_OK;
    /* Programming holds DAT0 low past the port's deadline. The abort resets
     * MSDC1 as msdc_request_timeout does, and the next request is issued
     * whether or not the port resets the host first. */
    const ULONG ClearsBeforeAbort = FifoClears;
    CHECK(DumpPoll(&Request, 200) == STATUS_IO_TIMEOUT && Starts == Started + 1);
    CHECK(Slot->ActiveRequest == NULL && FifoClears == ClearsBeforeAbort + 1 && Slot->DataBytes == 0 &&
          Slot->Dma.Phase == MtkSdDmaIdle && Completions == Before + 1);
    Registers[MSDC_PS / 4] = MSDC_DAT0;
    Command(13, SdResponseTypeR1);
    CHECK(DumpIssue() == STATUS_PENDING);
    Registers[TEST_RESPONSE / 4] = 0x900;
    Registers[MSDC_INT / 4] |= MTK_SD_COMMAND_IRQ_READY;
    CHECK(DumpPoll(&Request, 5000) == STATUS_SUCCESS && Completions == Before + 2);
    CHECK(Bus(SdResetHost, SdResetTypeCmd) == STATUS_SUCCESS && Slot->BusWidth == 4);
    Before = Completions;
    Started = Starts;
    DumpSgTransfer(TRUE);
    CHECK(DumpIssue() == STATUS_PENDING);
    Registers[MSDC_INT / 4] |= MTK_SD_COMMAND_IRQ_READY;
    DumpHookAt = 30;
    DumpHookEvents = MTK_SD_DMA_IRQ_COMPLETE | MSDC_AUTO_STOP_OK;
    CHECK(DumpPoll(&Request, 5000) == STATUS_SUCCESS && Completions == Before + 2 && Starts == Started + 1);

    /* A data phase that never ends: the port's deadline stops the DMA. */
    Before = Completions;
    Stopped = Stops;
    DumpSgTransfer(FALSE);
    CHECK(DumpIssue() == STATUS_PENDING);
    Registers[MSDC_INT / 4] |= MTK_SD_COMMAND_IRQ_READY;
    DumpHook = NULL;
    CHECK(DumpPoll(&Request, 100) == STATUS_IO_TIMEOUT && Completions == Before + 1);
    /* Quiesce the transfer, then issue the STOPs on both sides of MSDC reset. */
    CHECK(Stops == Stopped + 3 && Slot->Dma.Phase == MtkSdDmaIdle && Slot->DataBytes == 0 &&
          (Registers[MSDC_DMA_CFG / 4] & 1U) == 0 && Slot->ActiveRequest == NULL);
    CHECK(Bus(SdResetHost, SdResetTypeCmd) == STATUS_SUCCESS);
    /* A STOP that never clears: the core reset ends the DMA. */
    DumpSgTransfer(FALSE);
    CHECK(DumpIssue() == STATUS_PENDING);
    Registers[MSDC_INT / 4] |= MTK_SD_COMMAND_IRQ_READY;
    StopStuck = TRUE;
    CHECK(DumpPoll(&Request, 100) == STATUS_IO_TIMEOUT && !StopStuck);
    CHECK(Slot->Dma.Phase == MtkSdDmaIdle && Slot->DataBytes == 0 && Slot->HostReady &&
          Slot->ActiveRequest == NULL && Irql == HIGH_LEVEL);
    CHECK(Bus(SdResetHost, SdResetTypeCmd) == STATUS_SUCCESS);

    /* SdhostDumpFinish: power off stops the card clock and leaves the rails. */
    CHECK(Bus(SdSetPower, FALSE) == STATUS_SUCCESS);
    CHECK((Registers[MSDC_CFG / 4] & MSDC_CARD_CLOCK) == 0 && Source && Hclk);
    CHECK(RailCalls == RailsBefore && Marks == MarksBefore && WorkQueues == WorkBefore &&
          References == RefsBefore && Allocations == AllocsBefore && HrAllocs == HrBefore &&
          IoctlAllocations == IoctlBefore && !Timer && !Queued && !Locked && !ControlHeld &&
          Registers[MSDC_INTEN / 4] == 0);
    CHECK(Writes[0] + Writes[1] + Writes[2] + Writes[3] == ClockCalls && PadWrites == PadsBefore);
    CHECK(Slot->Record.Count == 0 && Slot->IoGeneration == 0 && Slot->IoWrittenGeneration == 0);

    DumpPort = FALSE;
    DumpHook = NULL;
    DmaTable = Common;
    DmaTableAddress = 0x80000000U;
    Irql = PASSIVE_LEVEL;
    Slot = Live;
}

#include "CardTest.c"

int
TestMain(void)
{
    Setup();
    CheckResources();
    if (Failure) { return (int)Failure; }
    PowerAndReset();
    ControllerInterrupt();
    SetWidthAfterAcmd42();
    if (Failure) { return (int)Failure; }
    CheckCommandBusWait();
    if (Failure) { return (int)Failure; }
    CheckBusWidthFailures();
    if (Failure) { return (int)Failure; }
    CheckCommands();
    IdentifyInStandby();
    EraseRange();
    ReadAndStop();
    InterruptWake();
    ReadErrors();
    WriteAndStop();
    LongWriteObservations();
    LargeTransfers();
    WriteErrors();
    RecoveryRetry();
    RecoveryExhausted();
    SplitAutoStop();
    SgDrainOrdering();
    StartTransferAfterLoss();
    ResetEndsDma();
    InterruptNotReady();
    PowerTransitions();
    ResetAfterCardRemoval();
    TimeoutAndRemoval();
    DumpMode();
    /* The newest record names the last event and its line. */
    CHECK(WorkAllocs > 0 && WorkQueues > 0 && RecordWrites > 0 && LastSlotRecord.Version == 1);
    CHECK(LastSlotRecord.Count > 0 && LastSlotRecord.Writes > 0 && LastSlotRecord.Writes <= SD_RECORD_WRITES);
    CHECK(LastSlotRecord.Notes[(ULONG)(LastSlotRecord.Count - 1) % SD_NOTE_SLOTS].Line != 0);
    /* Each slot allocated a high-resolution poll timer and cleanup deleted it. */
    CHECK(HrAllocs > 0 && HrDeletes > 0);
    CardNotifications();
    CardTests();
    return (int)Failure;
}
