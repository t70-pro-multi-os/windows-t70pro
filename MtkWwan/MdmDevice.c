/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <ntifs.h>
#include <bcrypt.h>
#include "MdmDeviceContext.h"
#include "MdmPhoneIo.h"
#include "MbimProtocol.h"
#include "../Tools/T70NetTx.h"
#define T70_TRACE_DRIVER "MtkMdm"
#include "../Tools/T70DriverTrace.h"

typedef struct {
    MDM_DEVICE *Device;
    ULONG Session;
} MDM_ADAPTER;

typedef struct {
    MDM_ADAPTER *Adapter;
    const NET_RING_COLLECTION *Rings;
    NET_EXTENSION VirtualAddress;
    BOOLEAN Rx;
    uint8_t TxFrame[MDM_IP_MTU];
} MDM_QUEUE;

typedef struct { unsigned Line; } MDM_IRQ;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(MDM_DEVICE, ModemDevice);
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(MDM_ADAPTER, ModemAdapter);
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(MDM_QUEUE, ModemQueue);
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(MDM_IRQ, ModemInterrupt);

DRIVER_INITIALIZE DriverEntry;
static EVT_WDF_DRIVER_DEVICE_ADD AddDevice;
static EVT_MBB_DEVICE_SEND_MBIM_FRAGMENT SendFragment;
static EVT_MBB_DEVICE_RECEIVE_MBIM_FRAGMENT ReceiveFragment;
static EVT_MBB_DEVICE_SEND_DEVICE_SERVICE_SESSION_DATA SendService;
static EVT_MBB_DEVICE_CREATE_ADAPTER CreateAdapter;
static EVT_WDF_DEVICE_PREPARE_HARDWARE PrepareHardware;
static EVT_WDF_DEVICE_RELEASE_HARDWARE ReleaseHardware;
static EVT_WDF_DEVICE_D0_ENTRY_POST_INTERRUPTS_ENABLED StartDevice;
static EVT_WDF_DEVICE_D0_EXIT_PRE_INTERRUPTS_DISABLED StopDevice;
static KSTART_ROUTINE ModemThread;
static EVT_WDF_WORKITEM ServiceWork;
static EVT_WDF_WORKITEM DiagnosticsWork;
static EVT_WDF_TIMER PollTimer;
static EVT_WDF_INTERRUPT_ISR Interrupt;
static EVT_WDF_INTERRUPT_DPC InterruptDpc;
static EVT_WDF_INTERRUPT_SYNCHRONIZE FenceInterrupt;
static EVT_WDFDEVICE_WDM_IRP_PREPROCESS QueryRelations;
static EVT_WDFDEVICE_WDM_IRP_PREPROCESS PhoneIo;

static void WriteRegDword(HANDLE Key, PCWSTR Name, uint32_t Value)
{
    UNICODE_STRING Entry;
    RtlInitUnicodeString(&Entry, Name);
    ULONG Data = Value;
    (void)ZwSetValueKey(Key, &Entry, 0, REG_DWORD, &Data, sizeof(Data));
}

static void WriteRegQword(HANDLE Key, PCWSTR Name, uint64_t Value)
{
    UNICODE_STRING Entry;
    RtlInitUnicodeString(&Entry, Name);
    ULONGLONG Data = Value;
    (void)ZwSetValueKey(Key, &Entry, 0, REG_QWORD, &Data, sizeof(Data));
}

#define DIAG_VALUE(Field) {L"MtkMdm" #Field, FIELD_OFFSET(MDM_DIAG, Field), RTL_FIELD_SIZE(MDM_DIAG, Field)}
static const struct {
    PCWSTR Name;
    USHORT Offset, Bytes;
} DiagValues[] = {
    DIAG_VALUE(Stage), DIAG_VALUE(Status), DIAG_VALUE(Substep),
    DIAG_VALUE(PrmStatus), DIAG_VALUE(PrmEfiStatus), DIAG_VALUE(PrmCompleted), DIAG_VALUE(PrmRequest),
    DIAG_VALUE(PrmArgument),
    DIAG_VALUE(AcquireStatus), DIAG_VALUE(PowerReleaseCount), DIAG_VALUE(PowerReleaseStatus),
    DIAG_VALUE(FirstPowerReleaseFailureStatus),
    DIAG_VALUE(BootResult), DIAG_VALUE(BootState), DIAG_VALUE(BootDetail), DIAG_VALUE(BootRailsStatus),
    DIAG_VALUE(PowerStep), DIAG_VALUE(PowerStatus), DIAG_VALUE(LastValue), DIAG_VALUE(BromResult),
    DIAG_VALUE(BootStatus0), DIAG_VALUE(BootStatus1), DIAG_VALUE(ColdOffStep),
    DIAG_VALUE(ReleaseStatus0), DIAG_VALUE(ReleaseStatus1),
    DIAG_VALUE(SmemReason), DIAG_VALUE(SmemRegion), DIAG_VALUE(SmemBase), DIAG_VALUE(SmemBytes),
    DIAG_VALUE(Hs1Bytes), DIAG_VALUE(Hs1TimeDetail), DIAG_VALUE(RuntimeBuildStatus), DIAG_VALUE(RuntimeStatus),
    DIAG_VALUE(WaitTimeDetail), DIAG_VALUE(ExceptionChannels), DIAG_VALUE(ForceAssertReason),
    DIAG_VALUE(SequenceGapDetail), DIAG_VALUE(RingErrorStatus), DIAG_VALUE(SystemMessageDetail),
    DIAG_VALUE(NvImportStatus), DIAG_VALUE(NvImportCount),
    DIAG_VALUE(FsRequestFlags), DIAG_VALUE(FsRequestCount), DIAG_VALUE(FsRejectedCount),
    DIAG_VALUE(FsLastRequest), DIAG_VALUE(FsFailedRequest), DIAG_VALUE(FsFailedStatus),
    DIAG_VALUE(RpcRequestFlags), DIAG_VALUE(RpcLastRequest), DIAG_VALUE(RpcRefusedRequest),
    DIAG_VALUE(DrdiStatus), DIAG_VALUE(DrdiLoadStatus),
};
#undef DIAG_VALUE

static void MdmRecordDiag(PDEVICE_OBJECT Pdo, const MDM_DIAG *Diag)
{
    if (!Pdo || !Diag)
        return;
    T70_TRACE_STAGE(Diag->Stage, Diag->Status, Diag->Substep);
    if (Diag->SmemReason != MdmDiagSmemNone)
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "MtkMdm: SMEM reason=%lu region=%lu base=%I64x bytes=%lu\n", (ULONG)Diag->SmemReason,
                   (ULONG)Diag->SmemRegion, (ULONGLONG)Diag->SmemBase, (ULONG)Diag->SmemBytes);
    HANDLE Key = NULL;
    if (!NT_SUCCESS(IoOpenDeviceRegistryKey(Pdo, PLUGPLAY_REGKEY_DEVICE, KEY_SET_VALUE, &Key)))
        return;
    for (unsigned Index = 0; Index < RTL_NUMBER_OF(DiagValues); ++Index) {
        const void *Field = (const uint8_t *)Diag + DiagValues[Index].Offset;
        if (DiagValues[Index].Bytes == sizeof(uint64_t))
            WriteRegQword(Key, DiagValues[Index].Name, *(const uint64_t *)Field);
        else
            WriteRegDword(Key, DiagValues[Index].Name, *(const uint32_t *)Field);
    }
    ZwClose(Key);
}

/* Why the modem and why the data path last failed, each with its time (UTC,
 * 100 ns). A later start leaves these values alone. */
static void MdmRecordException(const MDM_DEVICE *D)
{
    const MDM_CONTROL *C = &D->Control;
    const MTK_MD_EXCEPTION *E = &C->Exception;
    MTK_MD_EE_INFO Info;
    LARGE_INTEGER Time;
    HANDLE Key;
    if ((E->Reason == MtkMdEeNone && !D->Data.Failed) ||
        !NT_SUCCESS(IoOpenDeviceRegistryKey(WdfDeviceWdmGetPhysicalDevice(D->Device), PLUGPLAY_REGKEY_DEVICE,
                                            KEY_SET_VALUE, &Key)))
        return;
    KeQuerySystemTimePrecise(&Time);
#define VALUE(Name, Value) WriteRegDword(Key, L"MtkMdmEx" Name, (uint32_t)(Value))
    if (D->Data.Failed) {
        WriteRegQword(Key, L"MtkMdmExDataTimeDetail", (uint64_t)Time.QuadPart);
        VALUE(L"DataStep", D->Data.FaultStep);
        VALUE(L"DataDetail", D->Data.FaultDetail);
    }
    if (E->Reason == MtkMdEeNone) {
        ZwClose(Key);
        return;
    }
    MtkMdExceptionParse(E->Record, E->RecordBytes, &Info);
    WriteRegQword(Key, L"MtkMdmExTimeDetail", (uint64_t)Time.QuadPart);
    VALUE(L"Reason", E->Reason);
    VALUE(L"Flags", E->Flags);
    VALUE(L"FromMessage", E->FromMessage);
    VALUE(L"ChannelsDetail", E->Channels);
    VALUE(L"Sequence", C->FaultSequence);
    VALUE(L"BootStatus0", C->FaultStatus[0]);
    VALUE(L"BootStatus1", C->FaultStatus[1]);
    VALUE(L"MpuStatus0", C->FaultMpu[0]);
    VALUE(L"MpuStatus1", C->FaultMpu[1]);
    VALUE(L"MpuStatus2", C->FaultMpu[2]);
    VALUE(L"ClassDetail", Info.Class);
    VALUE(L"TypeDetail", Info.Type);
    VALUE(L"LineDetail", Info.Line);
    VALUE(L"Para1Detail", Info.Para[0]);
    VALUE(L"Para2Detail", Info.Para[1]);
    VALUE(L"Para3Detail", Info.Para[2]);
    VALUE(L"Code1Detail", Info.Code[0]);
    VALUE(L"Code2Detail", Info.Code[1]);
    VALUE(L"Code3Detail", Info.Code[2]);
    VALUE(L"CpuStatus", Info.Status);
    VALUE(L"CauseDetail", Info.Cause);
    VALUE(L"FaultDetail", Info.Address);
    VALUE(L"PcDetail", Info.Pc);
    VALUE(L"LrDetail", Info.Lr);
    VALUE(L"SpDetail", Info.Sp);
#undef VALUE
    const char *const Parts[] = {Info.Core, Info.File, Info.Task};
    WCHAR Text[sizeof(Info.Core) + sizeof(Info.File) + sizeof(Info.Task)];
    ULONG Length = 0;
    for (unsigned Part = 0; Part < RTL_NUMBER_OF(Parts); ++Part) {
        if (Part)
            Text[Length++] = L'|';
        for (const char *Char = Parts[Part]; *Char; ++Char)
            Text[Length++] = (UCHAR)*Char;
    }
    Text[Length++] = 0;
    UNICODE_STRING Name;
    RtlInitUnicodeString(&Name, L"MtkMdmExFileDetail");
    (void)ZwSetValueKey(Key, &Name, 0, REG_SZ, Text, Length * sizeof(WCHAR));
    RtlInitUnicodeString(&Name, L"MtkMdmExRecordDiag");
    (void)ZwSetValueKey(Key, &Name, 0, REG_BINARY, (PVOID)E->Record, min(E->RecordBytes, MTK_MD_EE_OVERVIEW_BYTES));
    RtlInitUnicodeString(&Name, L"MtkMdmExSramDiag");
    (void)ZwSetValueKey(Key, &Name, 0, REG_BINARY, (PVOID)E->Sram, sizeof(E->Sram));
    ZwClose(Key);
}

/* After a failed shared-memory step, the parsed LK tables as
 * MtkMdSmemDescribe lays them out: the tag values a fix has to follow.
 * Addresses and sizes of the modem shared memory only. */
#define MDM_SMEM_LAYOUT_DIAG_BYTES 4096U
static void MdmRecordSmemLayout(PDEVICE_OBJECT Pdo, const MDM_CONTROL *Control)
{
    if (!Pdo || Control->Diag.SmemReason == MdmDiagSmemNone)
        return;
    uint8_t *Blob = ExAllocatePool2(POOL_FLAG_PAGED, MDM_SMEM_LAYOUT_DIAG_BYTES, 'lSkM');
    if (!Blob)
        return;
    uint32_t Bytes = MtkMdSmemDescribe(&Control->Layout, Blob, MDM_SMEM_LAYOUT_DIAG_BYTES);
    HANDLE Key = NULL;
    if (Bytes && NT_SUCCESS(IoOpenDeviceRegistryKey(Pdo, PLUGPLAY_REGKEY_DEVICE, KEY_SET_VALUE, &Key))) {
        UNICODE_STRING Name;
        RtlInitUnicodeString(&Name, L"MtkMdmSmemLayoutDiag");
        (void)ZwSetValueKey(Key, &Name, 0, REG_BINARY, Blob, Bytes);
        ZwClose(Key);
    }
    ExFreePoolWithTag(Blob, 'lSkM');
}

/* StartDiag is immutable after MdmDataStart until the modem thread
 * and its diagnostics have both drained. StopDiag belongs to D0 exit. */
static void MdmRecordDpmaif(MDM_DEVICE *D, BOOLEAN Stop, uint64_t UptimeMs,
                          NTSTATUS Data, NTSTATUS Reset, NTSTATUS Power,
                          NTSTATUS ResetRelease, NTSTATUS PowerRelease)
{
    const MDM_DATA_DIAG *Trace = Stop ? &D->Data.StopDiag : &D->Data.StartDiag;
    DbgPrintEx(DPFLTR_IHVDRIVER_ID,
               Trace->Step == MdmDataDiagApplyPlan ? DPFLTR_ERROR_LEVEL : DPFLTR_INFO_LEVEL,
               "MtkMdm: DPMAIF %s step=%lu result=%lu BAT=%lu/%lu op=%lu/%lu region=%u kind=%u offset=%03lx value=%08lx valid=%lu\n",
               Stop ? "stop" : "start", (ULONG)Trace->Step, (ULONG)Trace->Result,
               (ULONG)Trace->BatKind, (ULONG)Trace->BatIndex, (ULONG)Trace->Exec.Index,
               (ULONG)Trace->PlanCount, (unsigned)Trace->Operation.Region,
               (unsigned)Trace->Operation.Kind, (ULONG)Trace->Operation.Offset,
               (ULONG)Trace->Exec.LastValue, (ULONG)Trace->Exec.LastValueValid);
    HANDLE Key;
    PDEVICE_OBJECT Pdo = WdfDeviceWdmGetPhysicalDevice(D->Device);
    if (!NT_SUCCESS(IoOpenDeviceRegistryKey(Pdo, PLUGPLAY_REGKEY_DEVICE, KEY_SET_VALUE, &Key)))
        return;
#define FIELD(Name, Value) WriteRegDword(Key, Stop ? L"MtkMdmDpmaifStop" Name : L"MtkMdmDpmaifStart" Name, (uint32_t)(Value))
    FIELD(L"Step", Trace->Step);
    FIELD(L"Result", Trace->Result);
    FIELD(L"BatKindDetail", Trace->BatKind);
    FIELD(L"BatIndexDetail", Trace->BatIndex);
    FIELD(L"OperationStep", Trace->Exec.Index);
    FIELD(L"OperationCount", Trace->PlanCount);
    FIELD(L"RegionDetail", Trace->Operation.Region);
    FIELD(L"KindDetail", Trace->Operation.Kind);
    FIELD(L"OffsetDetail", Trace->Operation.Offset);
    FIELD(L"MaskDetail", Trace->Operation.Mask);
    FIELD(L"ExpectedDetail", Trace->Operation.Value);
    FIELD(L"LastValue", Trace->Exec.LastValue);
    FIELD(L"LastValueValidState", Trace->Exec.LastValueValid);
#undef FIELD
    WriteRegDword(Key, L"MtkMdmD0Entries", D->D0Entries);
    if (Stop) {
        WriteRegDword(Key, L"MtkMdmLastDx", D->LastDx);
        WriteRegDword(Key, L"MtkMdmLastPowerAction", D->LastPowerAction);
    }
    WriteRegQword(Key, Stop ? L"MtkMdmDpmaifStopUptimeDetail" : L"MtkMdmDpmaifStartUptimeDetail", UptimeMs);
    if (Stop) {
        WriteRegDword(Key, L"MtkMdmDataStopOriginalStatus", (uint32_t)Data);
        WriteRegDword(Key, L"MtkMdmDataResetStatus", (uint32_t)Reset);
        WriteRegDword(Key, L"MtkMdmPowerStopStatus", (uint32_t)Power);
        WriteRegDword(Key, L"MtkMdmPowerStopStep", D->Control.StopStep);
        WriteRegDword(Key, L"MtkMdmDataResetReleaseStatus", (uint32_t)ResetRelease);
        WriteRegDword(Key, L"MtkMdmPowerStopReleaseStatus", (uint32_t)PowerRelease);
        WriteRegDword(Key, L"MtkMdmDpmaifCleanupFinalArmedState", D->Data.Armed);
        WriteRegDword(Key, L"MtkMdmCleanupNeedsPowerOffState", D->Control.NeedsPowerOff);
    }
    ZwClose(Key);
}

/* WdfWorkItemEnqueue can start another callback while the first is still
 * running. Hand ownership to one writer and drain until the slot is empty.
 * Called with ObjectLock held. */
static void ScheduleDiagnostics(MDM_DIAGNOSTICS *Log)
{
    if (!Log->Scheduled) {
        Log->Scheduled = TRUE;
        WdfWorkItemEnqueue(Log->Work);
    }
}

static void QueueReadyRecord(MDM_DEVICE *D, ULONGLONG UptimeMs)
{
    const MDM_DIAG *Start = MdmControlDiag(&D->Control);
    KIRQL Irql;
    KeAcquireSpinLock(&D->ObjectLock, &Irql);
    D->Diagnostics.Start = *Start;
    D->Diagnostics.StartUptimeMs = UptimeMs;
    D->Diagnostics.StartPending = TRUE;
    ScheduleDiagnostics(&D->Diagnostics);
    KeReleaseSpinLock(&D->ObjectLock, Irql);
}

/* Serialize producers at the snapshot. Compare to the last queued state,
 * including one currently being written. Packet counts alone only require
 * a final update at D0 exit. */
static MBIM_CORE *HostLine(MDM_DEVICE *D)
{
    return D->Routes.DataSlot ? &D->Second : &D->Mbim;
}

static void RecordProgress(MDM_DEVICE *D)
{
    MBIM_CORE_SNAPSHOT Mbim;
    MDM_DATA_SNAPSHOT Data;
    MDM_DIAGNOSTICS *Log = &D->Diagnostics;
    WdfWaitLockAcquire(D->ControlLock, NULL);
    MbimCoreGetSnapshot(HostLine(D), &Mbim);
    MdmDataGetSnapshot(&D->Data, &Data);
    KIRQL Irql;
    KeAcquireSpinLock(&D->ObjectLock, &Irql);
    if (!D->Active || !RtlEqualMemory(&Mbim, &Log->Mbim, sizeof(Mbim)) ||
        D->RadioHeld != Log->RadioHeld || D->RadioHoldStatus != Log->HoldStatus ||
        Data.Reached != Log->Data.Reached || Data.Connected != Log->Data.Connected) {
        Log->RadioHeld = D->RadioHeld;
        Log->HoldStatus = D->RadioHoldStatus;
        Log->Mbim = Mbim;
        Log->Data = Data;
        Log->ProgressPending = TRUE;
        ScheduleDiagnostics(Log);
    }
    KeReleaseSpinLock(&D->ObjectLock, Irql);
    WdfWaitLockRelease(D->ControlLock);
}

static void WriteProgress(MDM_DEVICE *D, const MBIM_CORE_SNAPSHOT *Mbim, const MDM_DATA_SNAPSHOT *Data,
                          BOOLEAN Held, NTSTATUS HoldStatus)
{
    HANDLE Key;
    if (!NT_SUCCESS(IoOpenDeviceRegistryKey(WdfDeviceWdmGetPhysicalDevice(D->Device),
                                            PLUGPLAY_REGKEY_DEVICE, KEY_SET_VALUE, &Key)))
        return;
    UNICODE_STRING Name;
    if (Mbim->RadioWanted != D->Diagnostics.SavedRadioWanted) {
        RtlInitUnicodeString(&Name, L"MtkMdmRadioOff");
        ULONG Off = !Mbim->RadioWanted;
        if (NT_SUCCESS(ZwSetValueKey(Key, &Name, 0, REG_DWORD, &Off, sizeof(Off))))
            D->Diagnostics.SavedRadioWanted = Mbim->RadioWanted;
    }
    if (Mbim->SlotCount == SIM_COUNT && !Mbim->SwitchError &&
        Mbim->DataSlot != D->Diagnostics.SavedSlot) {
        ULONG Slot = Mbim->DataSlot;
        RtlInitUnicodeString(&Name, L"MtkMdmDataSlot");
        if (NT_SUCCESS(ZwSetValueKey(Key, &Name, 0, REG_DWORD, &Slot, sizeof(Slot))))
            D->Diagnostics.SavedSlot = Slot;
    }
    WriteRegDword(Key, L"MtkMdmRadioHeld", Held);
    WriteRegDword(Key, L"MtkMdmRadioHoldStatus", (ULONG)HoldStatus);
    RtlInitUnicodeString(&Name, L"MtkMdmMbimDiag");
    (void)ZwSetValueKey(Key, &Name, 0, REG_BINARY, (PVOID)Mbim, sizeof(*Mbim));
    RtlInitUnicodeString(&Name, L"MtkMdmDataDiag");
    (void)ZwSetValueKey(Key, &Name, 0, REG_BINARY, (PVOID)Data, sizeof(*Data));
    ZwClose(Key);
}

static VOID DiagnosticsWork(WDFWORKITEM Item)
{
    MDM_DEVICE *D = ModemDevice((WDFDEVICE)WdfWorkItemGetParentObject(Item));
    MDM_DIAGNOSTICS *Log = &D->Diagnostics;
    for (;;) {
        KIRQL Irql;
        KeAcquireSpinLock(&D->ObjectLock, &Irql);
        if (!Log->StartPending && !Log->ProgressPending) {
            Log->Scheduled = FALSE;
            KeReleaseSpinLock(&D->ObjectLock, Irql);
            return;
        }
        const BOOLEAN Start = Log->StartPending;
        const BOOLEAN Progress = Log->ProgressPending;
        const BOOLEAN Held = Log->RadioHeld;
        const NTSTATUS HoldStatus = Log->HoldStatus;
        const ULONGLONG UptimeMs = Log->StartUptimeMs;
        const MDM_DIAG Diag = Log->Start;
        const MBIM_CORE_SNAPSHOT Mbim = Log->Mbim;
        const MDM_DATA_SNAPSHOT Data = Log->Data;
        Log->StartPending = Log->ProgressPending = FALSE;
        KeReleaseSpinLock(&D->ObjectLock, Irql);
        if (Start) {
            MdmRecordDpmaif(D, FALSE, UptimeMs, STATUS_PENDING, STATUS_PENDING,
                            STATUS_PENDING, STATUS_PENDING, STATUS_PENDING);
            MdmRecordDiag(WdfDeviceWdmGetPhysicalDevice(D->Device), &Diag);
        }
        if (Progress)
            WriteProgress(D, &Mbim, &Data, Held, HoldStatus);
    }
}

static uint64_t NowMs(void)
{
    return KeQueryInterruptTime() / 10000U;
}

/* MDM0 has no independent ACPI wake line. Keep the CCIF and DPMAIF
 * interrupts connected while the user wants service, even without a PDP
 * session. A nonwaiting reference only applies to device idle in S0.
 * It does not veto system sleep, hibernate, removal or a directed stop.
 * Called under ControlLock, after the first D0 entry. */
static void UpdateRadioReference(MDM_DEVICE *D)
{
    const BOOLEAN Wanted = D->Active &&
        (HostLine(D)->DesiredRadioOn || D->Mbim.SwRadioOn || D->Second.SwRadioOn || D->SessionMask != 0);
    if (Wanted == D->RadioHeld)
        return;
    if (Wanted) {
        D->RadioHoldStatus = WdfDeviceStopIdle(D->Device, FALSE);
        D->RadioHeld = NT_SUCCESS(D->RadioHoldStatus);
    } else {
        D->RadioHeld = FALSE;
        WdfDeviceResumeIdle(D->Device);
    }
}

/* Shared-memory uplink completion has no guaranteed ACK interrupt.
 * Schedule a single recheck without moving an already pending deadline.
 * The stop closes the gate under the same lock before WdfTimerStop. */
static void ArmServiceAt(MDM_DEVICE *D, uint64_t Due)
{
    KIRQL Irql;
    KeAcquireSpinLock(&D->ObjectLock, &Irql);
    if (D->Active && Due != UINT64_MAX && (!D->ServiceDueMs || Due < D->ServiceDueMs)) {
        uint64_t Now = NowMs();
        uint64_t Delay = Due > Now ? min(Due - Now, MAXULONG) : 1;
        D->ServiceDueMs = Now + Delay;
        WdfTimerStart(D->Timer, WDF_REL_TIMEOUT_IN_MS(Delay));
    }
    KeReleaseSpinLock(&D->ObjectLock, Irql);
}

static void ArmServiceTimer(MDM_DEVICE *D)
{
    ArmServiceAt(D, NowMs() + MDM_POLL_MS);
}

static BOOLEAN UplinkOutstanding(MDM_DATA *Data)
{
    KIRQL Irql;
    BOOLEAN Outstanding = FALSE;
    KeAcquireSpinLock(&Data->Lock, &Irql);
    for (unsigned I = 0; I < MDM_UL_QUEUES; ++I)
        if (Data->Ul[I].Write != Data->Ul[I].Release)
            Outstanding = TRUE;
    KeReleaseSpinLock(&Data->Lock, Irql);
    return Outstanding;
}

/* While the modem thread is booting or collecting a fault, ServiceWork
 * maintains host MBIM deadlines. Once ready the thread owns them. */
static void ControlChanged(MDM_DEVICE *D)
{
    if (D->Ready)
        KeSetEvent(&D->Control.Wake, IO_NO_INCREMENT, FALSE);
    else
        ArmServiceTimer(D);
}

static VOID CoolingChanged(PVOID Context, ULONG Percentage)
{
    MDM_DEVICE *D = Context;
    MdmPassiveCooling(Context, Percentage);
    if (D && D->Ready && Percentage <= 100U)
        KeSetEvent(&D->Control.Wake, IO_NO_INCREMENT, FALSE);
}

static bool UartWrite(void *Context, const uint8_t *Bytes, size_t Length)
{
    MDM_DEVICE *D = Context;
    return MdmControlSendAt(&D->Control, Bytes, Length);
}

static bool AtWrite(void *Context, const uint8_t *Bytes, size_t Length)
{
    return SimMuxWrite(&((MDM_DEVICE *)Context)->Mux, 0, Bytes, Length);
}

static bool AtWriteSecond(void *Context, const uint8_t *Bytes, size_t Length)
{
    return SimMuxWrite(&((MDM_DEVICE *)Context)->Mux, 1, Bytes, Length);
}

static void AtResponse(void *Context, unsigned Slot, const uint8_t *Bytes, size_t Length)
{
    MDM_DEVICE *D = Context;
    if (Slot < SIM_COUNT) MbimCoreAtReceive(D->Routes.Lines[Slot], Bytes, Length, NowMs());
}

static void AtNotice(void *Context, unsigned Slot, const uint8_t *Bytes, size_t Length)
{
    MDM_DEVICE *D = Context;
    if (Slot < SIM_COUNT) MbimLineUrc(D->Routes.Lines[Slot], Bytes, Length, NowMs());
}

static void AtReceive(void *Context, const uint8_t *Bytes, uint32_t Length)
{
    SimMuxFeed(&((MDM_DEVICE *)Context)->Mux, Bytes, Length, NowMs());
}

/* No AT text can enter the framed link before negotiation. All transitions
 * and DLCI callbacks are serialized on the existing control plane. */
static void StartLines(MDM_DEVICE *D, uint64_t Now)
{
    unsigned Count = SimMuxSlots(&D->Mux);
    if (!Count || D->Routes.Available) return;
    D->Routes.Available = Count;
    if (Count == 1 && D->Routes.DataSlot) {
        /* A remembered SIM2 must never activate a different data plan. */
        D->Routes.SwitchError = MBIM_STATUS_NO_DEVICE_SUPPORT;
        D->Routes.Uncertain = true;
    }
    D->Mbim.DesiredRadioOn = HostLine(D)->DesiredRadioOn;
    MbimCoreSetModemState(&D->Mbim, MbimModemReady, Now);
}

static void LinesState(MDM_DEVICE *D, MBIM_CORE_MODEM_STATE State, uint64_t Now)
{
    D->Routes.Available = D->Routes.SwitchStep = D->Routes.SwitchError = 0;
    D->Routes.HostRequest = D->Routes.Uncertain = D->Routes.DualRadio = false;
    RtlZeroMemory(D->Routes.LastSlotState, sizeof(D->Routes.LastSlotState));
    RtlZeroMemory(&D->Mux, sizeof(D->Mux));
    D->Mux.Context = D;
    D->Mux.Write = UartWrite;
    D->Mux.Receive = AtResponse;
    D->Mux.Urc = AtNotice;
    MbimCoreSetModemState(&D->Second, State, Now);
    MbimCoreSetModemState(&D->Mbim, State, Now);
}

static void ResponseReady(void *Context)
{
    MDM_DEVICE *D = Context;
    InterlockedExchange(&D->Response, 1);
}

static void SessionChanged(void *Context, uint32_t Session, bool Up, const MBIM_CORE_IP_INFO *Info)
{
    MDM_DEVICE *D = Context;
    if (Session >= MDM_MAX_SESSIONS)
        return;
    if (Up)
        MdmDataSetInterface(&D->Data, Session, Info->Interface);
    MdmDataSetSession(&D->Data, Session, Up);
    LONG Bit = 1L << Session;
    if (Up)
        InterlockedOr(&D->SessionMask, Bit);
    else
        InterlockedAnd(&D->SessionMask, ~Bit);
    InterlockedOr(&D->LinkChanged, Bit);
}

static void PacketStats(void *Context, MBIM_CORE_PACKET_STATS *Stats)
{
    MDM_DATA *D = &((MDM_DEVICE *)Context)->Data;
    KIRQL Irql;
    KeAcquireSpinLock(&D->Lock, &Irql);
    Stats->InPackets = D->RxPackets;
    Stats->InOctets = D->RxOctets;
    Stats->InDiscards = D->RxDrops;
    Stats->OutPackets = D->TxPackets;
    Stats->OutOctets = D->TxOctets;
    Stats->OutDiscards = D->TxDrops;
    KeReleaseSpinLock(&D->Lock, Irql);
}

static int StartData(void *Context)
{
    return MdmDataStart(&((MDM_DEVICE *)Context)->Data);
}

static void Report(void *Context)
{
    MDM_DEVICE *D = Context;
    MdmRecordDiag(WdfDeviceWdmGetPhysicalDevice(D->Device), MdmControlDiag(&D->Control));
}

static void SetLink(NETADAPTER Adapter, BOOLEAN Up)
{
    NET_ADAPTER_LINK_STATE State;
    if (Up)
        NET_ADAPTER_LINK_STATE_INIT(&State, NET_ADAPTER_LINK_SPEED_UNKNOWN, MediaConnectStateConnected,
                                    MediaDuplexStateUnknown, NetAdapterPauseFunctionTypeUnsupported,
                                    NetAdapterAutoNegotiationFlagNone);
    else
        NET_ADAPTER_LINK_STATE_INIT_DISCONNECTED(&State);
    NetAdapterSetLinkState(Adapter, &State);
}

static void Publish(MDM_DEVICE *D)
{
    if (InterlockedExchange(&D->Response, 0))
        MbbDeviceResponseAvailable(D->Device);
    ULONG Changed = (ULONG)InterlockedExchange(&D->LinkChanged, 0);
    ULONG Up = (ULONG)InterlockedCompareExchange(&D->SessionMask, 0, 0);
    for (unsigned Session = 0; Changed && Session < MDM_MAX_SESSIONS; ++Session) {
        ULONG Bit = 1U << Session;
        if (!(Changed & Bit))
            continue;
        Changed &= ~Bit;
        KIRQL Irql;
        KeAcquireSpinLock(&D->ObjectLock, &Irql);
        NETADAPTER Adapter = D->Adapters[Session];
        if (Adapter)
            WdfObjectReference(Adapter);
        KeReleaseSpinLock(&D->ObjectLock, Irql);
        if (Adapter) {
            SetLink(Adapter, (Up & Bit) != 0);
            WdfObjectDereference(Adapter);
        }
    }
}

/* NetAdapterCx takes one notification each time it enabled them. */
static void NotifyQueues(MDM_DEVICE *D, ULONG Rx, BOOLEAN Tx)
{
    for (unsigned Session = 0; Session < MDM_MAX_SESSIONS; ++Session) {
        KIRQL Irql;
        KeAcquireSpinLock(&D->ObjectLock, &Irql);
        NETPACKETQUEUE RxQueue = (Rx & (1U << Session)) && InterlockedExchange(&D->RxArmed[Session], 0) ?
                                 D->RxQueues[Session] : NULL;
        if (Tx)
            InterlockedExchange(&D->TxProgress[Session], 1);
        NETPACKETQUEUE TxQueue = Tx && InterlockedExchange(&D->TxArmed[Session], 0) ? D->TxQueues[Session] : NULL;
        if (RxQueue)
            WdfObjectReference(RxQueue);
        if (TxQueue) {
            InterlockedExchange(&D->TxProgress[Session], 0);
            WdfObjectReference(TxQueue);
        }
        KeReleaseSpinLock(&D->ObjectLock, Irql);
        if (RxQueue) {
            NetRxQueueNotifyMoreReceivedPacketsAvailable(RxQueue);
            WdfObjectDereference(RxQueue);
        }
        if (TxQueue) {
            NetTxQueueNotifyMoreCompletedPacketsAvailable(TxQueue);
            WdfObjectDereference(TxQueue);
        }
    }
}

/* A call slot may be reused without an intervening host poll. The epoch
 * changes when the modem reports a new call, even if the slot is the same. */
static uint32_t VoiceCall(const MDM_DEVICE *D, uint64_t Now)
{
    const MBIM_CORE *C = D->VoiceSlot ? &D->Second : &D->Mbim;
    const MBIM_CORE *Other = D->VoiceSlot ? &D->Mbim : &D->Second;
    if (Other->Phone.State == MDM_PHONE_STATE_ACTIVE || D->Routes.SwitchStep) return 0;
    return C->Phone.State == MDM_PHONE_STATE_ACTIVE && C->CallId &&
           C->Phone.Pending != MDM_PHONE_ACTION_HANGUP && C->SwRadioOn &&
           C->DesiredRadioOn && !C->SimAbsent && Now < C->VoiceValidUntil &&
           !D->Control.ForceAsserted && D->Control.Fault == MtkMdEeNone ? C->CallEpoch : 0;
}

/* NetAdapterCx shares this FDO with the networking stack. Intercept only
 * these two buffered requests. Do not replace its queue, file object policy
 * or SDDL. Check the issuing thread even if a handle has been duplicated. */
static BOOLEAN PhoneCallerAllowed(PIRP Irp)
{
    if (Irp->RequestorMode != UserMode || KeGetCurrentIrql() != PASSIVE_LEVEL ||
        !Irp->Tail.Overlay.Thread)
        return FALSE;
    PEPROCESS Process = IoGetRequestorProcess(Irp);
    if (!Process)
        return FALSE;
    SECURITY_SUBJECT_CONTEXT Subject;
    SeCaptureSubjectContextEx(Irp->Tail.Overlay.Thread, Process, &Subject);
    BOOLEAN Allowed = !Subject.ClientToken && SeTokenIsAdmin(Subject.PrimaryToken) &&
                      !SeTokenIsRestricted(Subject.PrimaryToken);
    SeReleaseSubjectContext(&Subject);
    return Allowed;
}

C_ASSERT(sizeof(VOICE_REQUEST) == 24);
C_ASSERT(sizeof(VOICE_REPLY) == 32);

static NTSTATUS PhoneIo(WDFDEVICE Device, PIRP Irp)
{
    PIO_STACK_LOCATION Stack = IoGetCurrentIrpStackLocation(Irp);
    ULONG Code = Stack->Parameters.DeviceIoControl.IoControlCode;
    const BOOLEAN TaggedVoice = Code == IOCTL_MDM_SIM_VOICE;
    const BOOLEAN Voice = Code == IOCTL_MDM_VOICE || TaggedVoice;
    ULONG RequiredIn = 0, RequiredOut = 0;
    switch (Code) {
    case IOCTL_MDM_PHONE_STATUS: RequiredOut = sizeof(MDM_PHONE_STATUS); break;
    case IOCTL_MDM_PHONE_REQUEST: RequiredIn = sizeof(MDM_PHONE_REQUEST); break;
    case IOCTL_MDM_VOICE: RequiredIn = sizeof(VOICE_REQUEST); RequiredOut = sizeof(VOICE_REPLY); break;
    case IOCTL_MDM_SIM_VOICE: RequiredIn = sizeof(SIM_VOICE); RequiredOut = sizeof(VOICE_REPLY); break;
    case IOCTL_MDM_SIM_STATUS: RequiredOut = sizeof(SIM_STATUS); break;
    case IOCTL_MDM_SIM_SMS: RequiredIn = sizeof(SIM_SMS_REQUEST); RequiredOut = sizeof(SIM_SMS_REPLY); break;
    case IOCTL_MDM_SIM_CALL: RequiredIn = sizeof(SIM_CALL); break;
    case IOCTL_MDM_SIM_DATA: RequiredIn = sizeof(SIM_TARGET); break;
    default:
        IoSkipCurrentIrpStackLocation(Irp);
        return WdfDeviceWdmDispatchPreprocessedIrp(Device, Irp);
    }
    ULONG In = Stack->Parameters.DeviceIoControl.InputBufferLength;
    ULONG Out = Stack->Parameters.DeviceIoControl.OutputBufferLength;
    PVOID Buffer = Irp->AssociatedIrp.SystemBuffer;
    const BOOLEAN Query = Code == IOCTL_MDM_PHONE_STATUS;
    NTSTATUS Status = STATUS_ACCESS_DENIED;
    Irp->IoStatus.Information = 0;
    if (!PhoneCallerAllowed(Irp))
        goto Complete;
    if (!Buffer || In != RequiredIn || Out != RequiredOut) {
        Status = STATUS_INFO_LENGTH_MISMATCH;
        goto Complete;
    }
    MDM_DEVICE *D = ModemDevice(Device);
    Status = STATUS_DEVICE_NOT_READY;
    /* Do not wake the radio or acquire a D0 reference just to poll state.
     * The modem thread and D0 exit serialize with us on ControlLock. */
    WdfWaitLockAcquire(D->ControlLock, NULL);
    if (D->Active && D->Ready && !D->Control.Stopping) {
        MBIM_ROUTES *R = &D->Routes;
        if (Code == IOCTL_MDM_SIM_STATUS) {
            MbimLinesStatus(R, Buffer);
            Status = STATUS_SUCCESS;
            Irp->IoStatus.Information = sizeof(SIM_STATUS);
            goto Unlock;
        }
        const BOOLEAN Tagged = TaggedVoice || Code == IOCTL_MDM_SIM_CALL ||
                               Code == IOCTL_MDM_SIM_DATA || Code == IOCTL_MDM_SIM_SMS;
        SIM_TARGET Target = {0, D->Mbim.LineGeneration};
        if (Tagged) {
            RtlCopyMemory(&Target, Buffer, sizeof(Target));
            if (Target.Slot >= R->Available || Target.Slot >= SIM_COUNT ||
                R->Lines[Target.Slot]->LineGeneration != Target.Generation) {
                Status = STATUS_RETRY;
                goto Unlock;
            }
        }
        MBIM_CORE *Line = Target.Slot ? &D->Second : &D->Mbim;
        if (Code == IOCTL_MDM_SIM_CALL || Code == IOCTL_MDM_SIM_DATA || Code == IOCTL_MDM_SIM_SMS) {
            bool Ok;
            if (Code == IOCTL_MDM_SIM_CALL)
                Ok = MbimLineCall(R, Buffer, NowMs());
            else if (Code == IOCTL_MDM_SIM_DATA)
                Ok = !D->SessionMask && D->Control.Voice.Step == VoiceIdle &&
                     MbimLinesSelect(R, Target, NowMs());
            else {
                SIM_SMS_REQUEST Input;
                RtlCopyMemory(&Input, Buffer, sizeof(Input));
                Ok = MbimLineSms(Line, IoGetRequestorProcessId(Irp), &Input, Buffer, NowMs());
                RtlSecureZeroMemory(&Input, sizeof(Input));
                if (Ok) Irp->IoStatus.Information = sizeof(SIM_SMS_REPLY);
            }
            if (Ok) KeSetEvent(&D->Control.Wake, IO_NO_INCREMENT, FALSE);
            Status = Ok ? STATUS_SUCCESS : STATUS_INVALID_DEVICE_STATE;
            goto Unlock;
        }
        MDM_PHONE_STATUS Snapshot = {0};
        MbimCorePhoneStatus(Line, &Snapshot);
        if (Voice) {
            const VOICE_REQUEST Request = TaggedVoice ?
                ((const SIM_VOICE *)Buffer)->Request : *(const VOICE_REQUEST *)Buffer;
            if (Request.Action == VOICE_BEGIN && D->Control.Voice.Step == VoiceIdle)
                D->VoiceSlot = Target.Slot;
            if (D->VoiceSlot != Target.Slot) {
                Status = STATUS_INVALID_DEVICE_STATE;
                RtlSecureZeroMemory(&Snapshot, sizeof(Snapshot));
                goto Unlock;
            }
            VOICE_REPLY Reply;
            const uint64_t Now = NowMs();
            const uint32_t Owner = IoGetRequestorProcessId(Irp);
            if (MdmVoiceRequest(&D->Control.Voice, VoiceCall(D, Now), Snapshot.Sequence,
                                Owner, &Request, &Reply, Now)) {
                RtlCopyMemory(Buffer, &Reply, sizeof(Reply));
                Irp->IoStatus.Information = sizeof(Reply);
                Status = STATUS_SUCCESS;
            } else Status = STATUS_INVALID_DEVICE_STATE;
            if (Request.Action != VOICE_KEEP || D->Control.Voice.Step == VoicePostOff)
                KeSetEvent(&D->Control.Wake, IO_NO_INCREMENT, FALSE);
        } else if (Query) {
            RtlCopyMemory(Buffer, &Snapshot, sizeof(Snapshot));
            Irp->IoStatus.Information = sizeof(Snapshot);
            Status = STATUS_SUCCESS;
        } else {
            const MDM_PHONE_REQUEST *Request = Buffer;
            if (Request->Version != Snapshot.Version)
                Status = STATUS_REVISION_MISMATCH;
            else if (Request->Sequence != Snapshot.Sequence)
                Status = STATUS_RETRY;
            else if (!R->SwitchStep && (Request->Action != MDM_PHONE_ACTION_DIAL ||
                      (!D->Second.Phone.State && !D->Second.Phone.Pending)) &&
                     MbimCorePhoneRequest(&D->Mbim, Request, NowMs())) {
                KeSetEvent(&D->Control.Wake, IO_NO_INCREMENT, FALSE);
                Status = STATUS_SUCCESS; /* accepted, not a network result */
            } else
                Status = STATUS_INVALID_DEVICE_STATE;
        }
        RtlSecureZeroMemory(&Snapshot, sizeof(Snapshot));
    }
Unlock:
    WdfWaitLockRelease(D->ControlLock);
Complete:
    Irp->IoStatus.Status = Status;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return Status;
}

static VOID SendFragment(WDFDEVICE Device, MBBREQUEST Request)
{
    MDM_DEVICE *D = ModemDevice(Device);
    size_t Bytes;
    const void *Buffer = MbbRequestGetBuffer(Request, &Bytes);
    WdfWaitLockAcquire(D->ControlLock, NULL);
    MBIM_CORE_RESULT Result = MbimCoreSubmitFragment(HostLine(D), Buffer, Bytes, NowMs());
    UpdateRadioReference(D);
    WdfWaitLockRelease(D->ControlLock);
    ControlChanged(D);
    MbbRequestComplete(Request, Result == MbimCoreOk ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER);
    Publish(D);
}

static VOID ReceiveFragment(WDFDEVICE Device, MBBREQUEST Request)
{
    MDM_DEVICE *D = ModemDevice(Device);
    size_t Capacity, Bytes = 0;
    bool More = false;
    void *Buffer = MbbRequestGetBuffer(Request, &Capacity);
    WdfWaitLockAcquire(D->ControlLock, NULL);
    MBIM_CORE_RESULT Result = MbimCoreFetchResponse(HostLine(D), Buffer, Capacity, &Bytes, &More);
    WdfWaitLockRelease(D->ControlLock);
    ControlChanged(D);
    NTSTATUS Status = Result == MbimCoreOk ? STATUS_SUCCESS :
                      Result == MbimCoreBufferTooSmall ? STATUS_BUFFER_TOO_SMALL : STATUS_NO_MORE_ENTRIES;
    MbbRequestCompleteWithInformation(Request, Status, Result == MbimCoreOk ? Bytes : 0);
    if (More)
        InterlockedExchange(&D->Response, 1);
    Publish(D);
}

static VOID SendService(WDFDEVICE Device, DSS_SESSION_ID Session, WDFMEMORY Memory)
{
    UNREFERENCED_PARAMETER(Device);
    UNREFERENCED_PARAMETER(Session);
    MbbDeviceSendDeviceServiceSessionDataComplete(Memory, STATUS_NOT_SUPPORTED);
}

static VOID TxAdvance(NETPACKETQUEUE Object)
{
    MDM_QUEUE *Q = ModemQueue(Object);
    NET_RING *Packets = NetRingCollectionGetPacketRing(Q->Rings);
    NET_RING *Fragments = NetRingCollectionGetFragmentRing(Q->Rings);
    MDM_ADAPTER *A = Q->Adapter;
    BOOLEAN Submitted = FALSE;
    InterlockedExchange(&A->Device->TxProgress[A->Session], 0);
    while (Packets->NextIndex != Packets->EndIndex) {
        const NET_PACKET *Packet = NetRingGetPacketAtIndex(Packets, Packets->NextIndex);
        ULONG Bytes = T70CopyTxPacket(Packet, Fragments, &Q->VirtualAddress, Q->TxFrame, sizeof(Q->TxFrame));
        if (Bytes) {
            Submitted = TRUE;
            if (!MdmDataSend(&A->Device->Data, A->Session, Q->TxFrame, Bytes))
                break;
        }
        T70ReturnTxPacket(Packets, Fragments, Packet);
    }
    if (Submitted)
        ArmServiceTimer(A->Device);
}

static VOID RxAdvance(NETPACKETQUEUE Object)
{
    MDM_QUEUE *Q = ModemQueue(Object);
    NET_RING *Packets = NetRingCollectionGetPacketRing(Q->Rings);
    NET_RING *Fragments = NetRingCollectionGetFragmentRing(Q->Rings);
    Fragments->NextIndex = Fragments->EndIndex;
    while (Packets->BeginIndex != Packets->EndIndex && Fragments->BeginIndex != Fragments->NextIndex) {
        NET_FRAGMENT *F = NetRingGetFragmentAtIndex(Fragments, Fragments->BeginIndex);
        const NET_FRAGMENT_VIRTUAL_ADDRESS *Va = NetExtensionGetFragmentVirtualAddress(&Q->VirtualAddress,
                                                                                       Fragments->BeginIndex);
        if (!Va->VirtualAddress)
            break;
        const ULONG Bytes = MdmDataReceive(&Q->Adapter->Device->Data, Q->Adapter->Session,
                                           Va->VirtualAddress, (ULONG)F->Capacity);
        if (!Bytes)
            break;
        F->Offset = 0;
        F->ValidLength = Bytes;
        NET_PACKET *Packet = NetRingGetPacketAtIndex(Packets, Packets->BeginIndex);
        RtlZeroMemory(Packet, sizeof(*Packet));
        Packet->FragmentIndex = Fragments->BeginIndex;
        Packet->FragmentCount = 1;
        /* For raw IP with no header offloads, NetAdapterCx detects the IP
         * version from a Null L2 layout. Its L3 parser expects an unspecified
         * type and zero header length when it determines the layout. */
        Packet->Layout.Layer2Type = NetPacketLayer2TypeNull;
        Fragments->BeginIndex = NetRingIncrementIndex(Fragments, Fragments->BeginIndex);
        Packets->BeginIndex = NetRingIncrementIndex(Packets, Packets->BeginIndex);
    }
}

static VOID TxNotify(NETPACKETQUEUE Object, BOOLEAN Enabled)
{
    MDM_ADAPTER *A = ModemQueue(Object)->Adapter;
    MDM_DEVICE *D = A->Device;
    KIRQL Irql;
    KeAcquireSpinLock(&D->ObjectLock, &Irql);
    /* A descriptor release between Advance and enable must not get lost. */
    BOOLEAN Notify = Enabled && InterlockedExchange(&D->TxProgress[A->Session], 0);
    InterlockedExchange(&D->TxArmed[A->Session], Enabled && !Notify);
    KeReleaseSpinLock(&D->ObjectLock, Irql);
    if (Notify)
        NetTxQueueNotifyMoreCompletedPacketsAvailable(Object);
}

static VOID RxNotify(NETPACKETQUEUE Object, BOOLEAN Enabled)
{
    MDM_ADAPTER *A = ModemQueue(Object)->Adapter;
    MDM_DATA *Data = &A->Device->Data;
    InterlockedExchange(&A->Device->RxArmed[A->Session], Enabled);
    if (Enabled) {
        KIRQL Irql;
        KeAcquireSpinLock(&Data->Lock, &Irql);
        const MDM_RX_QUEUE *Q = Data->Queues ? &Data->Queues[A->Session] : NULL;
        BOOLEAN Ready = Q && Q->Read != Q->Write;
        KeReleaseSpinLock(&Data->Lock, Irql);
        if (Ready && InterlockedExchange(&A->Device->RxArmed[A->Session], 0))
            NetRxQueueNotifyMoreReceivedPacketsAvailable(Object);
    }
}

static VOID TxCancel(NETPACKETQUEUE Object)
{
    const NET_RING_COLLECTION *Rings = ModemQueue(Object)->Rings;
    NET_RING *Packets = NetRingCollectionGetPacketRing(Rings);
    NET_RING *Fragments = NetRingCollectionGetFragmentRing(Rings);
    Packets->NextIndex = Packets->BeginIndex = Packets->EndIndex;
    Fragments->NextIndex = Fragments->BeginIndex = Fragments->EndIndex;
}

static VOID RxCancel(NETPACKETQUEUE Object)
{
    const NET_RING_COLLECTION *Rings = ModemQueue(Object)->Rings;
    NET_RING *Packets = NetRingCollectionGetPacketRing(Rings);
    NET_RING *Fragments = NetRingCollectionGetFragmentRing(Rings);
    while (Packets->BeginIndex != Packets->EndIndex) {
        NetRingGetPacketAtIndex(Packets, Packets->BeginIndex)->Ignore = 1;
        Packets->BeginIndex = NetRingIncrementIndex(Packets, Packets->BeginIndex);
    }
    Fragments->NextIndex = Fragments->BeginIndex = Fragments->EndIndex;
}

static VOID QueueCleanup(WDFOBJECT Object)
{
    MDM_QUEUE *Q = ModemQueue(Object);
    if (!Q->Adapter)
        return;
    MDM_DEVICE *D = Q->Adapter->Device;
    ULONG Session = Q->Adapter->Session;
    KIRQL Irql;
    KeAcquireSpinLock(&D->ObjectLock, &Irql);
    NETPACKETQUEUE *Slot = Q->Rx ? &D->RxQueues[Session] : &D->TxQueues[Session];
    if (*Slot == (NETPACKETQUEUE)Object) {
        *Slot = NULL;
        if (Q->Rx)
            InterlockedExchange(&D->RxArmed[Session], 0);
        else {
            InterlockedExchange(&D->TxArmed[Session], 0);
            InterlockedExchange(&D->TxProgress[Session], 0);
        }
    }
    KeReleaseSpinLock(&D->ObjectLock, Irql);
}

static NTSTATUS InitQueue(NETADAPTER Adapter, NETPACKETQUEUE Queue, BOOLEAN Rx)
{
    MDM_QUEUE *Q = ModemQueue(Queue);
    Q->Rx = Rx;
    Q->Rings = Rx ? NetRxQueueGetRingCollection(Queue) : NetTxQueueGetRingCollection(Queue);
    NET_EXTENSION_QUERY Query;
    NET_EXTENSION_QUERY_INIT(&Query, NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_NAME,
                             NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_VERSION_1, NetExtensionTypeFragment);
    if (Rx)
        NetRxQueueGetExtension(Queue, &Query, &Q->VirtualAddress);
    else
        NetTxQueueGetExtension(Queue, &Query, &Q->VirtualAddress);
    if (!Q->VirtualAddress.Enabled)
        return STATUS_NOT_SUPPORTED;
    MDM_ADAPTER *A = ModemAdapter(Adapter);
    Q->Adapter = A;
    KIRQL Irql;
    KeAcquireSpinLock(&A->Device->ObjectLock, &Irql);
    NETPACKETQUEUE *Slot = Rx ? &A->Device->RxQueues[A->Session] : &A->Device->TxQueues[A->Session];
    *Slot = Queue;
    KeReleaseSpinLock(&A->Device->ObjectLock, Irql);
    return STATUS_SUCCESS;
}

static NTSTATUS CreateTx(NETADAPTER Adapter, NETTXQUEUE_INIT *Init)
{
    NET_PACKET_QUEUE_CONFIG Config;
    NET_PACKET_QUEUE_CONFIG_INIT(&Config, TxAdvance, TxNotify, TxCancel);
    WDF_OBJECT_ATTRIBUTES Attributes;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attributes, MDM_QUEUE);
    Attributes.EvtCleanupCallback = QueueCleanup;
    NETPACKETQUEUE Queue;
    NTSTATUS Status = NetTxQueueCreate(Init, &Attributes, &Config, &Queue);
    return NT_SUCCESS(Status) ? InitQueue(Adapter, Queue, FALSE) : Status;
}

static NTSTATUS CreateRx(NETADAPTER Adapter, NETRXQUEUE_INIT *Init)
{
    NET_PACKET_QUEUE_CONFIG Config;
    NET_PACKET_QUEUE_CONFIG_INIT(&Config, RxAdvance, RxNotify, RxCancel);
    WDF_OBJECT_ATTRIBUTES Attributes;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attributes, MDM_QUEUE);
    Attributes.EvtCleanupCallback = QueueCleanup;
    NETPACKETQUEUE Queue;
    NTSTATUS Status = NetRxQueueCreate(Init, &Attributes, &Config, &Queue);
    return NT_SUCCESS(Status) ? InitQueue(Adapter, Queue, TRUE) : Status;
}

static VOID AdapterCleanup(WDFOBJECT Object)
{
    MDM_ADAPTER *A = ModemAdapter(Object);
    if (!A->Device)
        return;
    KIRQL Irql;
    KeAcquireSpinLock(&A->Device->ObjectLock, &Irql);
    if (A->Device->Adapters[A->Session] == (NETADAPTER)Object)
        A->Device->Adapters[A->Session] = NULL;
    KeReleaseSpinLock(&A->Device->ObjectLock, Irql);
}

static NTSTATUS CreateAdapter(WDFDEVICE Device, NETADAPTER_INIT *Init)
{
    NET_ADAPTER_DATAPATH_CALLBACKS Datapath;
    NET_ADAPTER_DATAPATH_CALLBACKS_INIT(&Datapath, CreateTx, CreateRx);
    NetAdapterInitSetDatapathCallbacks(Init, &Datapath);
    WDF_OBJECT_ATTRIBUTES Attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attr, MDM_ADAPTER);
    Attr.EvtCleanupCallback = AdapterCleanup;
    NETADAPTER Adapter;
    NTSTATUS Status = NetAdapterCreate(Init, &Attr, &Adapter);
    if (!NT_SUCCESS(Status))
        return Status;
    Status = MbbAdapterInitialize(Adapter);
    if (!NT_SUCCESS(Status))
        return Status;
    ULONG Session = MbbAdapterGetSessionId(Adapter);
    if (Session >= MDM_MAX_SESSIONS)
        return STATUS_NOT_SUPPORTED;
    MDM_DEVICE *D = ModemDevice(Device);
    *ModemAdapter(Adapter) = (MDM_ADAPTER){D, Session};
    NET_ADAPTER_LINK_LAYER_CAPABILITIES Link;
    NET_ADAPTER_LINK_LAYER_CAPABILITIES_INIT(&Link, 50000000ULL, 150000000ULL);
    NetAdapterSetLinkLayerCapabilities(Adapter, &Link);
    NetAdapterSetLinkLayerMtuSize(Adapter, MDM_IP_MTU);
    NET_ADAPTER_TX_CAPABILITIES Tx;
    NET_ADAPTER_TX_CAPABILITIES_INIT(&Tx, 1);
    NET_ADAPTER_RX_CAPABILITIES Rx;
    NET_ADAPTER_RX_CAPABILITIES_INIT_SYSTEM_MANAGED(&Rx, MDM_IP_MTU, 1);
    NetAdapterSetDataPathCapabilities(Adapter, &Tx, &Rx);
    SetLink(Adapter, FALSE);
    KIRQL Irql;
    KeAcquireSpinLock(&D->ObjectLock, &Irql);
    if (D->Adapters[Session]) {
        KeReleaseSpinLock(&D->ObjectLock, Irql);
        return STATUS_OBJECT_NAME_COLLISION;
    }
    D->Adapters[Session] = Adapter;
    KeReleaseSpinLock(&D->ObjectLock, Irql);
    Status = NetAdapterStart(Adapter);
    if (NT_SUCCESS(Status)) {
        InterlockedOr(&D->LinkChanged, 1L << Session);
        Publish(D);
    }
    return Status;
}

static BOOLEAN Interrupt(WDFINTERRUPT Object, ULONG Message)
{
    UNREFERENCED_PARAMETER(Message);
    MDM_DEVICE *D = ModemDevice(WdfInterruptGetDevice(Object));
    unsigned Line = ModemInterrupt(Object)->Line;
    /* Service the source even while stopping: returning FALSE on a level
     * line that is still asserted re-enters this ISR forever. */
    BOOLEAN Claimed = Line == 2 ? MdmDataInterrupt(&D->Data) : MdmControlInterrupt(&D->Control, Line);
    if (Claimed && D->Active)
        WdfInterruptQueueDpcForIsr(Object);
    return Claimed;
}

static VOID InterruptDpc(WDFINTERRUPT Object, WDFOBJECT Device)
{
    MDM_DEVICE *D = ModemDevice((WDFDEVICE)Device);
    if (ModemInterrupt(Object)->Line == 2)
        WdfWorkItemEnqueue(D->ServiceWork);
    else
        KeSetEvent(&D->Control.Wake, IO_NO_INCREMENT, FALSE);
}

static BOOLEAN FenceInterrupt(WDFINTERRUPT Object, WDFCONTEXT Context)
{
    UNREFERENCED_PARAMETER(Object);
    UNREFERENCED_PARAMETER(Context);
    return TRUE;
}

static void FenceInterrupts(void *Context)
{
    MDM_DEVICE *D = Context;
    for (unsigned I = 0; I < RTL_NUMBER_OF(D->Irqs); ++I)
        if (D->Irqs[I])
            WdfInterruptSynchronize(D->Irqs[I], FenceInterrupt, NULL);
}

static VOID PollTimer(WDFTIMER Timer)
{
    MDM_DEVICE *D = ModemDevice((WDFDEVICE)WdfTimerGetParentObject(Timer));
    KIRQL Irql;
    KeAcquireSpinLock(&D->ObjectLock, &Irql);
    D->ServiceDueMs = 0;
    BOOLEAN Active = D->Active != 0;
    KeReleaseSpinLock(&D->ObjectLock, Irql);
    if (Active)
        WdfWorkItemEnqueue(D->ServiceWork);
}

static NTSTATUS QueryRelations(WDFDEVICE Device, PIRP Irp)
{
    if (IoGetCurrentIrpStackLocation(Irp)->Parameters.QueryDeviceRelations.Type == PowerRelations) {
        MDM_DEVICE *D = ModemDevice(Device);
        KIRQL Irql;
        KeAcquireSpinLock(&D->ObjectLock, &Irql);
        PDEVICE_OBJECT Provider = D->PowerPdo;
        if (Provider)
            ObReferenceObject(Provider);
        KeReleaseSpinLock(&D->ObjectLock, Irql);
        if (Provider) {
            PDEVICE_RELATIONS Old = (PDEVICE_RELATIONS)Irp->IoStatus.Information;
            const ULONG Count = Old ? Old->Count : 0;
            BOOLEAN Found = FALSE;
            for (ULONG I = 0; I < Count; ++I)
                Found |= Old->Objects[I] == Provider;
            if (!Found) {
                const SIZE_T Bytes = FIELD_OFFSET(DEVICE_RELATIONS, Objects) +
                                     ((SIZE_T)Count + 1) * sizeof(PDEVICE_OBJECT);
                PDEVICE_RELATIONS Relations = ExAllocatePool2(POOL_FLAG_NON_PAGED, Bytes, 'rDkM');
                if (!Relations) {
                    ObDereferenceObject(Provider);
                    Irp->IoStatus.Status = STATUS_INSUFFICIENT_RESOURCES;
                    IoCompleteRequest(Irp, IO_NO_INCREMENT);
                    return STATUS_INSUFFICIENT_RESOURCES;
                }
                if (Old) {
                    RtlCopyMemory(Relations->Objects, Old->Objects, Count * sizeof(PDEVICE_OBJECT));
                    ExFreePool(Old);
                }
                Relations->Count = Count + 1;
                Relations->Objects[Count] = Provider;
                Irp->IoStatus.Information = (ULONG_PTR)Relations;
                Irp->IoStatus.Status = STATUS_SUCCESS;
            } else {
                ObDereferenceObject(Provider);
            }
        }
    }
    IoSkipCurrentIrpStackLocation(Irp);
    return WdfDeviceWdmDispatchPreprocessedIrp(Device, Irp);
}

static NTSTATUS PrepareHardware(WDFDEVICE Device, WDFCMRESLIST Raw, WDFCMRESLIST Translated)
{
    T70_TRACE_ENTRY();
    static const uint64_t Addresses[] = {0x10209000, 0x1020a000, 0x10014000, 0x1022d000, 0x1022c000,
                                       0x1022e000, 0x0d0cf000, MTK_CCCI_MEMORY_HANDOFF_ADDRESS,
                                       MTK_CCCI_RUNTIME_ADDRESS};
    static const ULONG Lines[] = {258, 259, 273, 142};
    MDM_DEVICE *D = ModemDevice(Device);
    const ULONG Count = WdfCmResourceListGetCount(Raw);
    ULONG SeenMem = 0, SeenIrq = 0;
    if (Count != WdfCmResourceListGetCount(Translated) || D->Data.Armed)
        return (NTSTATUS)T70_TRACE_RESULT(STATUS_DEVICE_CONFIGURATION_ERROR);
    for (ULONG Index = 0; Index < Count; ++Index) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR R = WdfCmResourceListGetDescriptor(Raw, Index);
        PCM_PARTIAL_RESOURCE_DESCRIPTOR T = WdfCmResourceListGetDescriptor(Translated, Index);
        if (!R || !T || R->Type != T->Type)
            return (NTSTATUS)T70_TRACE_RESULT(STATUS_DEVICE_CONFIGURATION_ERROR);
        if (R->Type == CmResourceTypeMemory) {
            unsigned Slot;
            for (Slot = 0; Slot < RTL_NUMBER_OF(Addresses); ++Slot)
                if ((uint64_t)R->u.Memory.Start.QuadPart == Addresses[Slot])
                    break;
            if (Slot == RTL_NUMBER_OF(Addresses) || (SeenMem & (1U << Slot)) ||
                R->u.Memory.Length != (Slot < 7 ? 0x1000U : 0x40U) ||
                T->u.Memory.Length != R->u.Memory.Length)
                return (NTSTATUS)T70_TRACE_RESULT(STATUS_DEVICE_CONFIGURATION_ERROR);
            ULONG Access = Slot < 6 ? PAGE_READWRITE : PAGE_READONLY;
            D->Views[Slot] = (MDM_VIEW){MmMapIoSpaceEx(T->u.Memory.Start, T->u.Memory.Length,
                                                       Access | PAGE_NOCACHE), T->u.Memory.Length};
            if (!D->Views[Slot].Va)
                return (NTSTATUS)T70_TRACE_RESULT(STATUS_INSUFFICIENT_RESOURCES);
            SeenMem |= 1U << Slot;
        } else if (R->Type == CmResourceTypeInterrupt) {
            unsigned Slot;
            for (Slot = 0; Slot < RTL_NUMBER_OF(Lines); ++Slot)
                if (R->u.Interrupt.Vector == Lines[Slot])
                    break;
            if (Slot == RTL_NUMBER_OF(Lines) || (SeenIrq & (1U << Slot)) ||
                ((T->Flags & CM_RESOURCE_INTERRUPT_LATCHED) != 0) != (Slot == 3))
                return (NTSTATUS)T70_TRACE_RESULT(STATUS_DEVICE_CONFIGURATION_ERROR);
            WDF_INTERRUPT_CONFIG Config;
            WDF_INTERRUPT_CONFIG_INIT(&Config, Interrupt, InterruptDpc);
            Config.InterruptRaw = R;
            Config.InterruptTranslated = T;
            WDF_OBJECT_ATTRIBUTES Attr;
            WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attr, MDM_IRQ);
            NTSTATUS Status = WdfInterruptCreate(Device, &Config, &Attr, &D->Irqs[Slot]);
            if (!NT_SUCCESS(Status))
                return (NTSTATUS)T70_TRACE_RESULT(Status);
            ModemInterrupt(D->Irqs[Slot])->Line = Slot;
            SeenIrq |= 1U << Slot;
        }
    }
    if (SeenMem != ((1U << RTL_NUMBER_OF(Addresses)) - 1U) || SeenIrq != 0xfU) {
        MDM_DIAG Diag = {.Stage = MdmDiagStagePrepareResources,
                         .Status = (uint32_t)STATUS_DEVICE_CONFIGURATION_ERROR,
                         .Substep = (SeenIrq << 16) | SeenMem};
        MdmRecordDiag(WdfDeviceWdmGetPhysicalDevice(Device), &Diag);
        return (NTSTATUS)T70_TRACE_RESULT(STATUS_DEVICE_CONFIGURATION_ERROR);
    }
    for (unsigned I = 0; I < RTL_NUMBER_OF(D->Data.Registers); ++I)
        D->Data.Registers[I] = (volatile ULONG *)D->Views[I + 2].Va;
    D->Data.Control = &D->Control;
    NTSTATUS Status = MdmControlPrepare(&D->Control, Device, D->Views[0], D->Views[1],
                                       &D->Views[7], &D->Views[8]);
    if (NT_SUCCESS(Status)) {
        D->Control.Diag.Stage = MdmDiagStagePrepareData;
        Status = MdmDataPrepare(&D->Data, WdfDeviceWdmGetPhysicalDevice(Device));
        if (!NT_SUCCESS(Status))
            D->Control.Diag.Status = (uint32_t)Status;
    }
    if (!NT_SUCCESS(Status)) {
        MdmRecordDiag(WdfDeviceWdmGetPhysicalDevice(Device), &D->Control.Diag);
        return (NTSTATUS)T70_TRACE_RESULT(Status);
    }
    PDEVICE_OBJECT PowerPdo = WdfIoTargetWdmGetTargetPhysicalDevice(D->Control.PowerTarget);
    if (!PowerPdo) {
        D->Control.Diag.Stage = MdmDiagStagePreparePowerPdo;
        D->Control.Diag.Status = (uint32_t)STATUS_DEVICE_NOT_READY;
        MdmRecordDiag(WdfDeviceWdmGetPhysicalDevice(Device), &D->Control.Diag);
        return (NTSTATUS)T70_TRACE_RESULT(STATUS_DEVICE_NOT_READY);
    }
    ObReferenceObject(PowerPdo);
    KIRQL Irql;
    KeAcquireSpinLock(&D->ObjectLock, &Irql);
    D->PowerPdo = PowerPdo;
    KeReleaseSpinLock(&D->ObjectLock, Irql);
    IoInvalidateDeviceRelations(WdfDeviceWdmGetPhysicalDevice(Device), PowerRelations);
    MBB_DEVICE_MBIM_PARAMETERS Params;
    MBB_DEVICE_MBIM_PARAMETERS_INIT(&Params, MbbMbimVersion1Dot0, MDM_CONTROL_MTU,
                                     MbbMbimExtendedVersion1Dot0);
    MbbDeviceSetMbimParameters(Device, &Params);
    return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

/* CCIF receive notifications wake the modem thread. A full outgoing
 * ring, in contrast, can drain without generating a new incoming packet. */
static uint64_t ControlDeadline(MDM_DEVICE *D, uint64_t Now)
{
    const MDM_CONTROL *C = &D->Control;
    uint64_t Due = MbimCoreNextDeadline(&D->Mbim);
    uint64_t Secondary = MbimCoreNextDeadline(&D->Second);
    uint64_t MuxDue = SimMuxDeadline(&D->Mux);
    if (Secondary < Due) Due = Secondary;
    if (MuxDue < Due) Due = MuxDue;
    if (D->CoolingRetryMs && D->CoolingRetryMs < Due)
        Due = D->CoolingRetryMs;
    uint64_t VoiceDue = MdmVoiceDeadline(&C->Voice);
    if (VoiceDue < Due) Due = VoiceDue;
    const MBIM_CORE *Line = D->VoiceSlot ? &D->Second : &D->Mbim;
    if (C->Voice.Step == VoiceRunning && Line->VoiceValidUntil < Due)
        Due = Line->VoiceValidUntil;
    BOOLEAN Retry = C->RpcReplyBytes || C->TxPowerRequested || C->VoiceNotify;
    for (unsigned I = 0; !Retry && I < MTK_FS_SLOTS; ++I)
        Retry = C->Fs.Slots[I].ReplyOffset < C->Fs.Slots[I].ReplyBytes;
    if (Retry && Due > Now + MDM_POLL_MS)
        Due = Now + MDM_POLL_MS;
    return Due;
}

static void WaitForControl(MDM_DEVICE *D, uint64_t Due)
{
    LARGE_INTEGER Interval;
    if (Due != UINT64_MAX) {
        const uint64_t Now = NowMs();
        if (Due <= Now)
            return;
        Interval.QuadPart = -(LONGLONG)min(Due - Now, MAXULONG) * 10000;
    }
    /* SynchronizationEvent retains a signal arriving between service and
     * this wait. A stop signals the same event before joining the thread. */
    (void)KeWaitForSingleObject(&D->Control.Wake, Executive, KernelMode, FALSE,
                                Due == UINT64_MAX ? NULL : &Interval);
}

/* One pass of the control plane, the modem's file requests included. FALSE: the
 * modem or the data path has failed. */
static BOOLEAN ServiceModem(MDM_DEVICE *D, uint64_t *Due)
{
    WdfWaitLockAcquire(D->ControlLock, NULL);
    BOOLEAN Good = !D->Data.Failed && MdmControlService(&D->Control);
    const uint64_t Now = NowMs();
    if (Good) {
        SimMuxTick(&D->Mux, Now);
        if (SimMuxFailed(&D->Mux)) Good = FALSE;
    }
    if (Good) {
        StartLines(D, Now);
        MbimCoreTick(&D->Mbim, Now);
        if (D->Routes.Available == SIM_COUNT && D->Mbim.InitDone &&
            D->Second.ModemState == MbimModemBooting)
            MbimCoreSetModemState(&D->Second, MbimModemReady, Now);
        MbimCoreTick(&D->Second, Now);
        MbimLinesUpdate(&D->Routes, Now);
        MdmVoiceService(&D->Control.Voice, VoiceCall(D, Now), Now, MdmControlVoiceSend, &D->Control);
        if (D->Control.Voice.Step == VoiceIdle || D->Control.Voice.Step == VoiceQuarantined)
            D->Control.VoiceNotify = FALSE;
        ServiceCooling(D, Now);
        UpdateRadioReference(D);
        *Due = ControlDeadline(D, Now);
    } else {
        InterlockedExchange(&D->Ready, 0);
        LinesState(D, MbimModemFailed, Now);
    }
    WdfWaitLockRelease(D->ControlLock);
    Publish(D);
    return Good;
}

static void RunModem(MDM_DEVICE *D)
{
    /* A start can end before MdmDataStart clears what the last one left. */
    RtlZeroMemory(&D->Data.StartDiag, sizeof(D->Data.StartDiag));
    InterlockedExchange(&D->Data.Failed, 0);
    NTSTATUS Status = MdmControlStart(&D->Control);
    if (!D->Active)
        return;
    WdfWaitLockAcquire(D->ControlLock, NULL);
    if (NT_SUCCESS(Status)) {
        SimMuxStart(&D->Mux, NowMs());
        StartLines(D, NowMs());
    } else LinesState(D, MbimModemFailed, NowMs());
    InterlockedExchange(&D->Ready, NT_SUCCESS(Status));
    WdfWaitLockRelease(D->ControlLock);
    Publish(D);
    /* The modem waits for the exception handshake; the registry can be slow. */
    if (!NT_SUCCESS(Status)) {
        MdmControlException(&D->Control);
        MdmRecordDpmaif(D, FALSE, NowMs(), STATUS_PENDING, STATUS_PENDING,
                        STATUS_PENDING, STATUS_PENDING, STATUS_PENDING);
        Report(D);
        MdmRecordSmemLayout(WdfDeviceWdmGetPhysicalDevice(D->Device), &D->Control);
        MdmRecordException(D);
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "MtkMdm: modem startup %#lx\n", Status);
        /* A missing HS1/HS2 is a modem boot timeout. After recording the
         * exception, let PnP run the same D0 teardown and re-enumeration
         * as a runtime fault. KMDF bounds repeated restart attempts.
         * Never retry device configuration, power or file import errors. */
        const uint32_t Result = D->Control.Diag.BootResult;
        const BOOLEAN Timeout = Result == MtkMdBootHs1Timeout || Result == MtkMdBootHs2Timeout;
        if (D->Active && !D->Control.Stopping)
            WdfDeviceSetFailed(D->Device, Timeout ? WdfDeviceFailedAttemptRestart : WdfDeviceFailedNoRestart);
        return;
    }

    /* Linux services its CCCI ports as soon as HS2 arrives. Keep slow
     * SYSTEM writes off the thread that drains those ports. */
    QueueReadyRecord(D, NowMs());
    /* An RX interrupt might have arrived before READY, when the worker
     * only handled MBIM. Drain the ring once before relying on interrupts. */
    WdfWorkItemEnqueue(D->ServiceWork);
    uint64_t Due = UINT64_MAX;
    while (D->Active && ServiceModem(D, &Due)) {
        RecordProgress(D);
        if (D->Active)
            WaitForControl(D, Due);
    }
    if (!D->Active)
        return;
    MDM_DIAG Fault = *MdmControlDiag(&D->Control);
    Fault.Stage = MdmDiagStageServiceFault;
    Fault.Status = (uint32_t)STATUS_DEVICE_HARDWARE_ERROR;
    Fault.Substep = D->Control.Fault == MtkMdEeNone ? MdmDiagSubServiceDataFailed : MdmDiagSubServiceControlFault;
    Fault.BootState = (uint32_t)D->Control.Boot.State;
    MdmControlException(&D->Control);
    /* A delayed READY write must never overwrite the terminal fault. */
    WdfWorkItemFlush(D->Diagnostics.Work);
    MdmRecordDiag(WdfDeviceWdmGetPhysicalDevice(D->Device), &Fault);
    MdmRecordException(D);
    /* Stock resets the modem after an exception too (muxreport, libtrm.so). */
    if (D->Active)
        WdfDeviceSetFailed(D->Device, WdfDeviceFailedAttemptRestart);
}

/* The modem has its own thread, as fsm_main_thread in ccci_fsm.c: its start,
 * its file requests and its exception flow take longer than a work item may
 * (MSDN, "System Worker Threads"). */
static VOID ModemThread(PVOID Context)
{
    RunModem(Context);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* The data path, which never waits for the control plane. Until the modem is
 * ready, and after a fault, the MBIM time limits (MbimCore.h). */
static VOID ServiceWork(WDFWORKITEM Item)
{
    MDM_DEVICE *D = ModemDevice((WDFDEVICE)WdfWorkItemGetParentObject(Item));
    if (!D->Active)
        return;
    if (D->Ready) {
        BOOLEAN Tx = FALSE;
        const ULONG Rx = MdmDataService(&D->Data, &Tx);
        NotifyQueues(D, Rx, Tx);
        if (D->Data.Failed)
            KeSetEvent(&D->Control.Wake, IO_NO_INCREMENT, FALSE);
        else if (UplinkOutstanding(&D->Data))
            ArmServiceTimer(D);
        return;
    }
    WdfWaitLockAcquire(D->ControlLock, NULL);
    if (!D->Active || D->Ready) {
        WdfWaitLockRelease(D->ControlLock);
        return;
    }
    MbimCoreTick(HostLine(D), NowMs());
    UpdateRadioReference(D);
    uint64_t Due = MbimCoreNextDeadline(HostLine(D));
    WdfWaitLockRelease(D->ControlLock);
    if (Due != UINT64_MAX)
        ArmServiceAt(D, Due);
    Publish(D);
    RecordProgress(D);
}

static NTSTATUS StartDevice(WDFDEVICE Device, WDF_POWER_DEVICE_STATE PreviousState)
{
    T70_TRACE_POWER(PreviousState);
    UNREFERENCED_PARAMETER(PreviousState);
    MDM_DEVICE *D = ModemDevice(Device);
    if (D->Data.Armed || D->Control.NeedsPowerOff) {
        MDM_DIAG Diag = {.Stage = MdmDiagStageStartDeviceBusy,
                         .Status = (uint32_t)STATUS_DEVICE_HARDWARE_ERROR,
                         .Substep = (D->Data.Armed ? 1U : 0U) | (D->Control.NeedsPowerOff ? 2U : 0U)};
        MdmRecordDiag(WdfDeviceWdmGetPhysicalDevice(Device), &Diag);
        return (NTSTATUS)T70_TRACE_RESULT(STATUS_DEVICE_HARDWARE_ERROR);
    }
    InterlockedExchange(&D->Control.Stopping, 0);
    InterlockedExchange(&D->Active, 1);
    WdfWaitLockAcquire(D->ControlLock, NULL);
    RtlZeroMemory(&D->Cooling, sizeof(D->Cooling));
    D->CoolingRetryMs = 0;
    MdmVoiceReset(&D->Control.Voice);
    D->Control.VoiceNotify = FALSE;
    ++D->D0Entries;
    D->RadioHoldStatus = STATUS_SUCCESS;
    LinesState(D, MbimModemBooting, NowMs());
    UpdateRadioReference(D);
    WdfWaitLockRelease(D->ControlLock);
    OBJECT_ATTRIBUTES Attributes;
    InitializeObjectAttributes(&Attributes, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
    NTSTATUS Status = PsCreateSystemThread(&D->Thread, SYNCHRONIZE, &Attributes, NULL, NULL, ModemThread, D);
    if (!NT_SUCCESS(Status)) {
        D->Thread = NULL;
        InterlockedExchange(&D->Active, 0);
        WdfWaitLockAcquire(D->ControlLock, NULL);
        UpdateRadioReference(D);
        WdfWaitLockRelease(D->ControlLock);
        return (NTSTATUS)T70_TRACE_RESULT(Status);
    }
    ArmServiceTimer(D);
    return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

static NTSTATUS StopDevice(WDFDEVICE Device, WDF_POWER_DEVICE_STATE TargetState)
{
    T70_TRACE_POWER(TargetState);
    MDM_DEVICE *D = ModemDevice(Device);
    D->LastDx = (ULONG)TargetState;
    D->LastPowerAction = (ULONG)WdfDeviceGetSystemPowerAction(Device);
    KIRQL Irql;
    KeAcquireSpinLock(&D->ObjectLock, &Irql);
    InterlockedExchange(&D->Active, 0);
    D->ServiceDueMs = 0;
    KeReleaseSpinLock(&D->ObjectLock, Irql);
    MdmControlCancel(&D->Control);
    WdfTimerStop(D->Timer, TRUE);
    FenceInterrupts(D);
    if (D->Thread) {
        (void)ZwWaitForSingleObject(D->Thread, FALSE, NULL);
        (void)ZwClose(D->Thread);
        D->Thread = NULL;
    }
    WdfWorkItemFlush(D->ServiceWork);
    InterlockedExchange(&D->Ready, 0); /* not earlier: the thread sets it */
    WdfWaitLockAcquire(D->ControlLock, NULL);
    UpdateRadioReference(D);
    WdfWaitLockRelease(D->ControlLock);
    RecordProgress(D);
    WdfWorkItemFlush(D->Diagnostics.Work);
    WdfWaitLockAcquire(D->ControlLock, NULL);
    MdmVoiceReset(&D->Control.Voice);
    LinesState(D, MbimModemOff, NowMs());
    WdfWaitLockRelease(D->ControlLock);
    Publish(D);
    /* The modem thread has ended, so nothing can power the modem again. The order
     * is that of fsm_routine_stop: DPMAIF pre-stop, modem power-off and ccif_stop,
     * DPMAIF clocks and reset. The CCIF and DPMAIF lines are serviced until then. */
    BOOLEAN Armed = D->Data.Armed;
    NTSTATUS Data = MdmDataStop(&D->Data);
    NTSTATUS OriginalData = Data, Reset = STATUS_PENDING, ResetRelease = STATUS_PENDING;
    ULONG Before = D->Control.Diag.PowerReleaseCount;
    NTSTATUS Power = MdmControlStop(&D->Control);
    NTSTATUS PowerRelease = D->Control.Diag.PowerReleaseCount != Before ?
                            (NTSTATUS)D->Control.Diag.PowerReleaseStatus : STATUS_PENDING;
    Before = D->Control.Diag.PowerReleaseCount;
    if (Armed) {
        /* The engine loses its clocks: its ISR ends here, also after a failed stop,
         * which has masked every source first. */
        Armed = D->Data.Armed;
        D->Data.Armed = FALSE;
        FenceInterrupts(D);
        Reset = MdmControlResetData(&D->Control);
        if (D->Control.Diag.PowerReleaseCount != Before)
            ResetRelease = (NTSTATUS)D->Control.Diag.PowerReleaseStatus;
        if (NT_SUCCESS(Reset)) {
            Data = STATUS_SUCCESS;
        } else {
            D->Data.Armed = Armed; /* its DMA may go on: keep the buffers */
            if (NT_SUCCESS(Data))
                Data = Reset;
        }
    }
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL,
               "MtkMdm: cleanup data=%08lx reset=%08lx power=%08lx step=%lu reset-release=%08lx power-release=%08lx armed=%u\n",
               (ULONG)OriginalData, (ULONG)Reset, (ULONG)Power, (ULONG)D->Control.StopStep,
               (ULONG)ResetRelease, (ULONG)PowerRelease, (unsigned)D->Data.Armed);
    MdmRecordDpmaif(D, TRUE, NowMs(), OriginalData, Reset, Power, ResetRelease, PowerRelease);
    return (NTSTATUS)T70_TRACE_RESULT(NT_SUCCESS(Data) ? Power : Data);
}

static NTSTATUS ReleaseHardware(WDFDEVICE Device, WDFCMRESLIST Translated)
{
    T70_TRACE_ENTRY();
    UNREFERENCED_PARAMETER(Translated);
    MDM_DEVICE *D = ModemDevice(Device);
    KIRQL Irql;
    KeAcquireSpinLock(&D->ObjectLock, &Irql);
    PDEVICE_OBJECT PowerPdo = D->PowerPdo;
    D->PowerPdo = NULL;
    KeReleaseSpinLock(&D->ObjectLock, Irql);
    if (PowerPdo) {
        ObDereferenceObject(PowerPdo);
        IoInvalidateDeviceRelations(WdfDeviceWdmGetPhysicalDevice(Device), PowerRelations);
    }
    MdmDataRelease(&D->Data);
    NTSTATUS Lease = MdmControlRelease(&D->Control);
    for (unsigned I = 0; I < RTL_NUMBER_OF(D->Irqs); ++I) {
        if (D->Irqs[I])
            WdfObjectDelete(D->Irqs[I]);
        D->Irqs[I] = NULL;
    }
    for (unsigned I = 0; I < RTL_NUMBER_OF(D->Views); ++I) {
        if (D->Views[I].Va)
            MmUnmapIoSpace(D->Views[I].Va, D->Views[I].Bytes);
        D->Views[I].Va = NULL;
        D->Views[I].Bytes = 0;
    }
    return (NTSTATUS)T70_TRACE_RESULT(Lease);
}

static NTSTATUS AddDevice(WDFDRIVER Driver, PWDFDEVICE_INIT Init)
{
    T70_TRACE_ENTRY();
    UNREFERENCED_PARAMETER(Driver);
    NTSTATUS Status = NetDeviceInitConfig(Init);
    if (NT_SUCCESS(Status))
        Status = MbbDeviceInitConfig(Init);
    if (!NT_SUCCESS(Status))
        return (NTSTATUS)T70_TRACE_RESULT(Status);

    WDF_PNPPOWER_EVENT_CALLBACKS Pnp;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&Pnp);
    Pnp.EvtDevicePrepareHardware = PrepareHardware;
    Pnp.EvtDeviceReleaseHardware = ReleaseHardware;
    Pnp.EvtDeviceD0EntryPostInterruptsEnabled = StartDevice;
    Pnp.EvtDeviceD0ExitPreInterruptsDisabled = StopDevice;
    WdfDeviceInitSetPnpPowerEventCallbacks(Init, &Pnp);
    UCHAR Minor = IRP_MN_QUERY_DEVICE_RELATIONS;
    Status = WdfDeviceInitAssignWdmIrpPreprocessCallback(Init, QueryRelations, IRP_MJ_PNP, &Minor, 1);
    if (NT_SUCCESS(Status))
        Status = WdfDeviceInitAssignWdmIrpPreprocessCallback(Init, PhoneIo, IRP_MJ_DEVICE_CONTROL, NULL, 0);
    if (!NT_SUCCESS(Status))
        return (NTSTATUS)T70_TRACE_RESULT(Status);
    WDF_OBJECT_ATTRIBUTES Attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attr, MDM_DEVICE);
    Attr.ExecutionLevel = WdfExecutionLevelPassive;
    Attr.SynchronizationScope = WdfSynchronizationScopeNone;
    WDFDEVICE Device;
    Status = WdfDeviceCreate(&Init, &Attr, &Device);
    if (!NT_SUCCESS(Status))
        return (NTSTATUS)T70_TRACE_RESULT(Status);

    MDM_DEVICE *D = ModemDevice(Device);
    D->Device = Device;
    KeInitializeSpinLock(&D->ObjectLock);
    KeInitializeSpinLock(&D->Data.Lock);
    KeInitializeEvent(&D->Control.Wake, SynchronizationEvent, FALSE);
    D->Control.Context = D;
    D->Control.StartData = StartData;
    D->Control.AtReceive = AtReceive;
    D->Control.FenceInterrupts = FenceInterrupts;
    D->Control.Report = Report;
    WDFKEY Key;
    ULONG RadioOff = 0, DataSlot = 0;
    ULONGLONG ModemId = 0;
    DECLARE_CONST_UNICODE_STRING(SlotName, L"MtkMdmDataSlot");
    DECLARE_CONST_UNICODE_STRING(IdName, L"MtkMdmModemId");
    DECLARE_CONST_UNICODE_STRING(RadioName, L"MtkMdmRadioOff");
    if (NT_SUCCESS(WdfDeviceOpenRegistryKey(Device, PLUGPLAY_REGKEY_DEVICE, KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &Key))) {
        (void)WdfRegistryQueryULong(Key, &RadioName, &RadioOff);
        (void)WdfRegistryQueryULong(Key, &SlotName, &DataSlot);
        ULONG Bytes = 0, Type = 0;
        if (!NT_SUCCESS(WdfRegistryQueryValue(Key, &IdName, sizeof(ModemId), &ModemId, &Bytes, &Type)) ||
            Bytes != sizeof(ModemId) || Type != REG_QWORD)
            ModemId = 0;
        WdfRegistryClose(Key);
    }
    /* A locally generated modem ID survives card changes. Never use an
     * equipment or subscriber number as a Windows slot identifier. */
    if (!ModemId &&
        NT_SUCCESS(WdfDeviceOpenRegistryKey(Device, PLUGPLAY_REGKEY_DEVICE, KEY_SET_VALUE,
                                             WDF_NO_OBJECT_ATTRIBUTES, &Key))) {
        if (!NT_SUCCESS(BCryptGenRandom(NULL, (PUCHAR)&ModemId, sizeof(ModemId), BCRYPT_USE_SYSTEM_PREFERRED_RNG)) ||
            !NT_SUCCESS(WdfRegistryAssignValue(Key, &IdName, REG_QWORD, sizeof(ModemId), &ModemId)))
            ModemId = 0;
        WdfRegistryClose(Key);
    }
    D->Diagnostics.SavedRadioWanted = !RadioOff;
    MBIM_CORE_CONFIG Mbim = {.MaxControlTransfer = MDM_CONTROL_MTU, .MaxSessions = MDM_MAX_SESSIONS,
                             .DefaultMtu = MDM_IP_MTU, .HardwareInfo = "MediaTek MT6789",
                             .RadioOff = RadioOff != 0};
    MBIM_CORE_IO Io = {D, AtWrite, ResponseReady, SessionChanged, PacketStats};
    MbimCoreInitialize(&D->Mbim, &Mbim, &Io);
    Io.AtWrite = AtWriteSecond;
    MbimCoreInitialize(&D->Second, &Mbim, &Io);
    MbimLinesInitialize(&D->Routes, &D->Mbim, &D->Second, ModemId);
    D->Routes.DataSlot = D->Diagnostics.SavedSlot = DataSlot < SIM_COUNT ? DataSlot : 0;
    WDF_OBJECT_ATTRIBUTES_INIT(&Attr);
    Attr.ParentObject = Device;
    Status = WdfWaitLockCreate(&Attr, &D->ControlLock);
    if (!NT_SUCCESS(Status))
        return (NTSTATUS)T70_TRACE_RESULT(Status);

    WDF_WORKITEM_CONFIG Work;
    WDF_WORKITEM_CONFIG_INIT(&Work, ServiceWork);
    Work.AutomaticSerialization = FALSE;
    Status = WdfWorkItemCreate(&Work, &Attr, &D->ServiceWork);
    if (NT_SUCCESS(Status)) {
        WDF_WORKITEM_CONFIG_INIT(&Work, DiagnosticsWork);
        Work.AutomaticSerialization = FALSE;
        Status = WdfWorkItemCreate(&Work, &Attr, &D->Diagnostics.Work);
    }
    WDF_TIMER_CONFIG Timer;
    WDF_TIMER_CONFIG_INIT(&Timer, PollTimer);
    Timer.AutomaticSerialization = FALSE;
    // One shot, only when work needs a recheck.
    Attr.ExecutionLevel = WdfExecutionLevelDispatch;
    if (NT_SUCCESS(Status))
        Status = WdfTimerCreate(&Timer, &Attr, &D->Timer);
    if (!NT_SUCCESS(Status))
        return (NTSTATUS)T70_TRACE_RESULT(Status);

    THERMAL_COOLING_INTERFACE Cooling = {0};
    WDF_QUERY_INTERFACE_CONFIG Query;
    Cooling.Size = sizeof(Cooling);
    Cooling.Version = THERMAL_COOLING_INTERFACE_VERSION;
    Cooling.Context = D;
    Cooling.InterfaceReference = WdfDeviceInterfaceReferenceNoOp;
    Cooling.InterfaceDereference = WdfDeviceInterfaceDereferenceNoOp;
    Cooling.PassiveCooling = CoolingChanged;
    WDF_QUERY_INTERFACE_CONFIG_INIT(&Query, (PINTERFACE)&Cooling, &GUID_THERMAL_COOLING_INTERFACE, NULL);
    Status = WdfDeviceAddQueryInterface(Device, &Query);
    if (!NT_SUCCESS(Status))
        return (NTSTATUS)T70_TRACE_RESULT(Status);

    MBB_DEVICE_CONFIG Mbb;
    MBB_DEVICE_CONFIG_INIT(&Mbb, SendFragment, ReceiveFragment, SendService, CreateAdapter);
    Status = MbbDeviceInitialize(Device, &Mbb);
    if (NT_SUCCESS(Status)) {
        /* With a NULL reference string NDIS would consume these requests. */
        DECLARE_CONST_UNICODE_STRING(Name, MDM_PHONE_REFERENCE);
        Status = WdfDeviceCreateDeviceInterface(Device, &MdmPhoneInterface, &Name);
    }
    if (!NT_SUCCESS(Status))
        return (NTSTATUS)T70_TRACE_RESULT(Status);
    {
        WDF_DEVICE_POWER_POLICY_IDLE_SETTINGS Idle;
        WDF_DEVICE_POWER_POLICY_IDLE_SETTINGS_INIT(&Idle, IdleCannotWakeFromS0);
        Idle.IdleTimeout = 2000;
        Idle.DxState = PowerDeviceD3;
        Idle.UserControlOfIdleSettings = IdleDoNotAllowUserControl;
        Status = WdfDeviceAssignS0IdleSettings(Device, &Idle);
    }
    return (NTSTATUS)T70_TRACE_RESULT(Status);
}

NTSTATUS DriverEntry(PDRIVER_OBJECT Driver, PUNICODE_STRING Registry)
{
    T70_TRACE_ENTRY();
    WDF_DRIVER_CONFIG Config;
    WDF_DRIVER_CONFIG_INIT(&Config, AddDevice);
    return (NTSTATUS)T70_TRACE_RESULT(WdfDriverCreate(Driver, Registry, WDF_NO_OBJECT_ATTRIBUTES, &Config, WDF_NO_HANDLE));
}

#undef T70_TRACE_DRIVER
