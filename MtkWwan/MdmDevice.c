/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <ntifs.h>
#include <bcrypt.h>
#include "MdmDeviceContext.h"
#include "MdmPhoneIo.h"
#include "MbimProtocol.h"
#define T70_TRACE_DRIVER "MtkMdm"
#define T70_TRACE_FAILURES_ONLY
#include "../Tools/T70DriverTrace.h"

typedef struct { unsigned Line; } MDM_IRQ;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(MDM_DEVICE, ModemDevice);
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(MDM_IRQ, ModemInterrupt);

DRIVER_INITIALIZE DriverEntry;
static EVT_WDF_DRIVER_DEVICE_ADD AddDevice;
static EVT_WDF_DEVICE_FILE_CREATE FileCreate;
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

static MBIM_CORE *ExecLine(MDM_DEVICE *D, ULONG Exec)
{
    return MbimLinesExecutor(&D->Routes, Exec);
}

static VOID FileCreate(WDFDEVICE Device, WDFREQUEST Request, WDFFILEOBJECT FileObject)
{
    UNREFERENCED_PARAMETER(Device);
    UNREFERENCED_PARAMETER(FileObject);
    WdfRequestComplete(Request, STATUS_SUCCESS);
}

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
    DIAG_VALUE(BootNotifyPending), DIAG_VALUE(BootNotifyDeferred), DIAG_VALUE(BootNotifyKicks),
    DIAG_VALUE(DataAllocationStage), DIAG_VALUE(DataAllocationIndex), DIAG_VALUE(DataAllocationBytes),
    DIAG_VALUE(BootLastReplyMs), DIAG_VALUE(DrdiLoadMs), DIAG_VALUE(BootFsServiceMs),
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

static void MdmRecordDpmaif(MDM_DEVICE *D, BOOLEAN Stop, const MDM_DATA_DIAG *Trace,
                           uint64_t UptimeMs, NTSTATUS Data, NTSTATUS Reset, NTSTATUS Power,
                           NTSTATUS ResetRelease, NTSTATUS PowerRelease)
{
    if (Trace->Step != MdmDataDiagComplete && Trace->Step != MdmDataDiagNotArmed &&
        Trace->Step != MdmDataDiagNone) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "MtkMdm: DPMAIF %s step=%lu result=%lu BAT=%lu/%lu op=%lu/%lu region=%u kind=%u offset=%03lx value=%08lx valid=%lu\n",
                   Stop ? "stop" : "start", (ULONG)Trace->Step, (ULONG)Trace->Result,
                   (ULONG)Trace->BatKind, (ULONG)Trace->BatIndex, (ULONG)Trace->Exec.Index,
                   (ULONG)Trace->PlanCount, (unsigned)Trace->Operation.Region,
                   (unsigned)Trace->Operation.Kind, (ULONG)Trace->Operation.Offset,
                   (ULONG)Trace->Exec.LastValue, (ULONG)Trace->Exec.LastValueValid);
    }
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

static uint64_t NowMs(void);

static void QueueBootStatus(MDM_DEVICE *D, const MDM_DIAG *Status, BOOLEAN RecordStart)
{
    MDM_DIAGNOSTICS *Log = &D->Diagnostics;
    KIRQL Irql;
    KeAcquireSpinLock(&D->ObjectLock, &Irql);
    if (D->Active) {
        Log->Status = *Status;
        Log->StatusPending = TRUE;
        if (RecordStart) {
            Log->StartData = D->Data.StartDiag;
            Log->StartUptimeMs = NowMs();
            Log->StartPending = TRUE;
        }
        ScheduleDiagnostics(Log);
    }
    KeReleaseSpinLock(&D->ObjectLock, Irql);
}

/* Serialize producers at the snapshot. Compare to the last queued state,
 * including one currently being written. Packet counts alone only require
 * a final update at D0 exit. */
static MBIM_CORE *HostLine(MDM_DEVICE *D)
{
    return D->Routes.DataSlot ? &D->Second : &D->Mbim;
}

static void MdmRecordMuxDiag(PDEVICE_OBJECT Pdo, const SIM_MUX_DIAG *Mux)
{
    HANDLE Key;
    if (!Pdo || !Mux ||
        !NT_SUCCESS(IoOpenDeviceRegistryKey(Pdo, PLUGPLAY_REGKEY_DEVICE, KEY_SET_VALUE, &Key)))
        return;
    UNICODE_STRING Name;
    RtlInitUnicodeString(&Name, L"MtkMdmMuxDiag");
    (void)ZwSetValueKey(Key, &Name, 0, REG_BINARY, (PVOID)Mux, sizeof(*Mux));
    ZwClose(Key);
}

static void RecordProgress(MDM_DEVICE *D)
{
    MBIM_CORE_SNAPSHOT Mbim;
    MDM_DATA_SNAPSHOT Data;
    SIM_MUX_DIAG Mux;
    MDM_DIAGNOSTICS *Log = &D->Diagnostics;
    WdfWaitLockAcquire(D->ControlLock, NULL);
    MbimCoreGetSnapshot(HostLine(D), &Mbim);
    MdmDataGetSnapshot(&D->Data, &Data);
    if (D->MuxFailed) Mux = D->LastMuxDiag;
    else SimMuxGetDiag(&D->Mux, &Mux);
    KIRQL Irql;
    KeAcquireSpinLock(&D->ObjectLock, &Irql);
    /* Progress snapshots still include frame counters. Routine AT traffic
     * must not enqueue SYSTEM hive writes on every receive and transmit. */
    const BOOLEAN MuxChanged = Mux.Phase != Log->Mux.Phase || Mux.FailReason != Log->Mux.FailReason ||
        Mux.Opened != Log->Mux.Opened || Mux.Attempts != Log->Mux.Attempts ||
        Mux.ReadySeen != Log->Mux.ReadySeen || Mux.UaSeen != Log->Mux.UaSeen;
    if (!D->Active || MuxChanged || !RtlEqualMemory(&Mbim, &Log->Mbim, sizeof(Mbim)) ||
        D->RadioHeld != Log->RadioHeld || D->RadioHoldStatus != Log->HoldStatus ||
        Data.Reached != Log->Data.Reached || Data.Connected != Log->Data.Connected) {
        Log->RadioHeld = D->RadioHeld;
        Log->HoldStatus = D->RadioHoldStatus;
        Log->Mbim = Mbim;
        Log->Data = Data;
        Log->Mux = Mux;
        Log->ProgressPending = TRUE;
        ScheduleDiagnostics(Log);
    }
    KeReleaseSpinLock(&D->ObjectLock, Irql);
    WdfWaitLockRelease(D->ControlLock);
}

static void WriteProgress(MDM_DEVICE *D, const MBIM_CORE_SNAPSHOT *Mbim, const MDM_DATA_SNAPSHOT *Data,
                          const SIM_MUX_DIAG *Mux, BOOLEAN Held, NTSTATUS HoldStatus)
{
    HANDLE Key;
    if (!NT_SUCCESS(IoOpenDeviceRegistryKey(WdfDeviceWdmGetPhysicalDevice(D->Device),
                                            PLUGPLAY_REGKEY_DEVICE, KEY_SET_VALUE, &Key)))
        return;
    UNICODE_STRING Name;
    /* Keep the last accepted setting through boot and adapter teardown.
     * Never latch OFF while the modem still reports an active radio or bearer. */
    /* Honor a live standby OFF but do not store a screen-off network
     * policy transition as the preference for the next cold boot. */
    const ULONG Standby = Mbim->Standby[0] | Mbim->Standby[1];
    const BOOLEAN StandbyOff = (Standby & MbimStandbyDisplayOff) &&
                                (Standby & MbimStandbyHostRadioOff);
    if (Mbim->InitDone && (Mbim->RadioWanted || (!Mbim->RadioOn && !Mbim->SessionsUp && !StandbyOff)) &&
        Mbim->RadioWanted != D->Diagnostics.SavedRadioWanted) {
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
    RtlInitUnicodeString(&Name, L"MtkMdmMuxDiag");
    (void)ZwSetValueKey(Key, &Name, 0, REG_BINARY, (PVOID)Mux, sizeof(*Mux));
    ZwClose(Key);
}

static VOID DiagnosticsWork(WDFWORKITEM Item)
{
    MDM_DEVICE *D = ModemDevice((WDFDEVICE)WdfWorkItemGetParentObject(Item));
    MDM_DIAGNOSTICS *Log = &D->Diagnostics;
    for (;;) {
        KIRQL Irql;
        KeAcquireSpinLock(&D->ObjectLock, &Irql);
        if (D->ShutdownRequested || (!Log->StartPending && !Log->StatusPending && !Log->ProgressPending)) {
            Log->StartPending = Log->StatusPending = Log->ProgressPending = FALSE;
            Log->Scheduled = FALSE;
            KeReleaseSpinLock(&D->ObjectLock, Irql);
            return;
        }
        const BOOLEAN Start = Log->StartPending;
        const BOOLEAN Status = Log->StatusPending;
        const BOOLEAN Progress = Log->ProgressPending;
        const BOOLEAN Held = Log->RadioHeld;
        const NTSTATUS HoldStatus = Log->HoldStatus;
        const ULONGLONG UptimeMs = Log->StartUptimeMs;
        const MDM_DIAG Diag = Log->Status;
        const MDM_DATA_DIAG StartData = Log->StartData;
        const MBIM_CORE_SNAPSHOT Mbim = Log->Mbim;
        const MDM_DATA_SNAPSHOT Data = Log->Data;
        const SIM_MUX_DIAG Mux = Log->Mux;
        Log->StartPending = Log->StatusPending = Log->ProgressPending = FALSE;
        KeReleaseSpinLock(&D->ObjectLock, Irql);
        if (Start)
            MdmRecordDpmaif(D, FALSE, &StartData, UptimeMs, STATUS_PENDING, STATUS_PENDING,
                            STATUS_PENDING, STATUS_PENDING, STATUS_PENDING);
        if (Status)
            MdmRecordDiag(WdfDeviceWdmGetPhysicalDevice(D->Device), &Diag);
        if (Progress)
            WriteProgress(D, &Mbim, &Data, &Mux, Held, HoldStatus);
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
    const BOOLEAN AnySession = (D->Execs[0].SessionMask | D->Execs[1].SessionMask) != 0;
    /* During screen-off Windows can switch both radios off for Wi-Fi.
     * Honor EFUN and release the child holds, but keep an already-running
     * parent warm so waking up does not need another firmware boot. */
    const BOOLEAN KeepWarm = D->Ready && D->RadioHeld && D->DisplayOff == 1;
    const BOOLEAN Wanted = D->Active &&
        (D->Mbim.DesiredRadioOn || D->Second.DesiredRadioOn ||
         D->Mbim.SwRadioOn || D->Second.SwRadioOn || AnySession || KeepWarm);
    if (Wanted != D->RadioHeld) {
        if (Wanted) {
            D->RadioHoldStatus = WdfDeviceStopIdle(D->Device, FALSE);
            D->RadioHeld = NT_SUCCESS(D->RadioHoldStatus);
        } else {
            D->RadioHeld = FALSE;
            WdfDeviceResumeIdle(D->Device);
        }
    }
    for (unsigned Exec = 0; Exec < SIM_COUNT; ++Exec) {
        MBIM_CORE *Line = ExecLine(D, Exec);
        MDM_EXEC *E = &D->Execs[Exec];
        const LONG ExecWanted = (D->Active &&
            (Line->DesiredRadioOn || Line->SwRadioOn || E->SessionMask != 0)) ? 1 : 0;
        if (InterlockedExchange(&E->WantRadioHold, ExecWanted) != ExecWanted)
            InterlockedExchange(&E->RadioHoldSync, 1);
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

/* Shared uplink descriptors have no completion IRQ guarantee. Back off
 * only when every pending queue has been stalled for a full watchdog
 * interval with the display off. A new send still arms the fast timer. */
static void ScheduleUplinkCheck(MDM_DEVICE *D)
{
    MDM_DATA *Data = &D->Data;
    KIRQL Irql;
    ULONG Delay = 0;
    const BOOLEAN ScreenOff = InterlockedCompareExchange(&D->DisplayOff, 0, 0) == 1;
    KeAcquireSpinLock(&Data->Lock, &Irql);
    const uint64_t Now = KeQueryInterruptTime();
    for (unsigned I = 0; I < MDM_UL_QUEUES; ++I) {
        if (Data->Ul[I].Write == Data->Ul[I].Release)
            continue;
        if (!ScreenOff || Now - Data->Ul[I].Since < MDM_UL_STALL) {
            Delay = MDM_POLL_MS;
            break;
        }
        Delay = MDM_STALLED_IDLE_POLL_MS;
    }
    KeReleaseSpinLock(&Data->Lock, Irql);
    if (Delay)
        ArmServiceAt(D, NowMs() + Delay);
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

/* The AT engine retries only writes that accepted no bytes. Its largest
 * command or prompt payload must fit in one atomic CMUX frame. */
_Static_assert(AT_ENGINE_MAX_COMMAND <= SIM_MUX_N1 && AT_ENGINE_MAX_PAYLOAD <= SIM_MUX_N1,
               "AT writes must fit in one CMUX frame");
static bool AtWrite(void *Context, const uint8_t *Bytes, size_t Length)
{
    const MDM_IO_CTX *Ctx = Context;
    return SimMuxWrite(&Ctx->Device->Mux, Ctx->Slot, Bytes, Length);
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

static void AtLinkChanged(void *Context, unsigned Slot, bool Online)
{
    MDM_DEVICE *D = Context;
    MbimLineSetTransport(D->Routes.Lines[Slot], Online, NowMs());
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
    if (Count == 1) {
        if (D->Routes.DataSlot) {
            /* A remembered SIM2 must never activate a different data plan;
             * move the host link back to slot 0 so raw AT can still answer. */
            MbimLinesFallbackRaw(&D->Routes);
        }
        if (D->Routes.Executors == SIM_COUNT)
            MbimCoreSetModemState(&D->Second, MbimModemFailed, Now);
    }
    if (D->Routes.Executors < SIM_COUNT) {
        const MBIM_CORE *Host = HostLine(D);
        D->Mbim.DesiredRadioOn = Host->DesiredRadioOn;
        D->Mbim.AcceptedRadioOn = Host->AcceptedRadioOn;
    }
    MbimCoreSetModemState(&D->Mbim, MbimModemReady, Now);
    if (Count == SIM_COUNT)
        MbimCoreSetModemState(&D->Second, MbimModemReady, Now);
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
    D->Mux.LinkChanged = AtLinkChanged;
    MbimCoreSetModemState(&D->Second, State, Now);
    MbimCoreSetModemState(&D->Mbim, State, Now);
}

static void ResponseReady(void *Context)
{
    const MDM_IO_CTX *Ctx = Context;
    MDM_DEVICE *D = Ctx->Device;
    ULONG Exec = MbimLinesSlotExecutor(&D->Routes, Ctx->Slot);
    if (Exec < SIM_COUNT)
        InterlockedExchange(&D->Execs[Exec].Response, 1);
}

static void SessionChanged(void *Context, uint32_t LocalSession, bool Up, const MBIM_CORE_IP_INFO *Info)
{
    const MDM_IO_CTX *Ctx = Context;
    MDM_DEVICE *D = Ctx->Device;
    ULONG Exec = MbimLinesSlotExecutor(&D->Routes, Ctx->Slot);
    if (Exec >= SIM_COUNT || LocalSession >= MDM_EXEC_SESSIONS)
        return;
    ULONG Session = Exec * MDM_EXEC_SESSIONS + LocalSession;
    if (Up)
        MdmDataSetInterface(&D->Data, Session, Info->Interface);
    MdmDataSetSession(&D->Data, Session, Up);
    MDM_EXEC *E = &D->Execs[Exec];
    LONG Bit = 1L << LocalSession;
    if (Up)
        InterlockedOr(&E->SessionMask, Bit);
    else
        InterlockedAnd(&E->SessionMask, ~Bit);
    InterlockedOr(&E->LinkChanged, Bit);
}

static void PacketStats(void *Context, MBIM_CORE_PACKET_STATS *Stats)
{
    MDM_DATA *D = &((const MDM_IO_CTX *)Context)->Device->Data;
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
    QueueBootStatus(D, MdmControlDiag(&D->Control), FALSE);
}

static void ReleaseExecClient(MDM_DEVICE *D, ULONG Exec)
{
    MDM_EXEC *E = &D->Execs[Exec];
    KIRQL Irql;
    KeAcquireSpinLock(&D->ObjectLock, &Irql);
    if (--E->InFlight == 0)
        KeSetEvent(&E->CallbacksDrained, IO_NO_INCREMENT, FALSE);
    KeReleaseSpinLock(&D->ObjectLock, Irql);
}

static void Publish(MDM_DEVICE *D)
{
    for (unsigned Exec = 0; Exec < SIM_COUNT; ++Exec) {
        MDM_EXEC *E = &D->Execs[Exec];
        MDM_EXEC_CLIENT Client = {0};
        PVOID ClientCtx = NULL;
        BOOLEAN Acquired = FALSE, DoHold = FALSE, DoResp = FALSE;
        ULONG Changed = 0, Up = 0;
        KIRQL Irql;
        KeAcquireSpinLock(&D->ObjectLock, &Irql);
        if (D->Active && E->Attached && E->Active) {
            DoHold = InterlockedExchange(&E->RadioHoldSync, 0) != 0;
            DoResp = InterlockedExchange(&E->Response, 0) != 0;
            Changed = (ULONG)InterlockedExchange(&E->LinkChanged, 0);
            Up = (ULONG)InterlockedCompareExchange(&E->SessionMask, 0, 0);
            if (DoHold || DoResp || Changed) {
                if (E->InFlight++ == 0)
                    KeClearEvent(&E->CallbacksDrained);
                Client = E->Client;
                ClientCtx = E->ClientCtx;
                Acquired = TRUE;
            }
        }
        KeReleaseSpinLock(&D->ObjectLock, Irql);
        if (!Acquired)
            continue;
        if (DoHold && Client.SetRadioHold)
            Client.SetRadioHold(ClientCtx);
        if (DoResp && Client.ResponseAvailable)
            Client.ResponseAvailable(ClientCtx);
        for (unsigned Local = 0; Changed && Local < MDM_EXEC_SESSIONS; ++Local) {
            ULONG Bit = 1U << Local;
            if (!(Changed & Bit))
                continue;
            Changed &= ~Bit;
            if (Client.LinkStateChanged)
                Client.LinkStateChanged(ClientCtx, Local, (Up & Bit) != 0);
        }
        ReleaseExecClient(D, Exec);
    }
}

/* NetAdapterCx takes one notification each time it enabled them. */
static void NotifyQueues(MDM_DEVICE *D, ULONG Rx, BOOLEAN Tx)
{
    const ULONG ExecMask = (1U << MDM_EXEC_SESSIONS) - 1U;
    for (unsigned Exec = 0; Exec < SIM_COUNT; ++Exec) {
        ULONG LocalRx = (Rx >> (Exec * MDM_EXEC_SESSIONS)) & ExecMask;
        if (!LocalRx && !Tx)
            continue;
        MDM_EXEC *E = &D->Execs[Exec];
        MDM_EXEC_CLIENT Client = {0};
        PVOID ClientCtx = NULL;
        BOOLEAN Acquired = FALSE;
        KIRQL Irql;
        KeAcquireSpinLock(&D->ObjectLock, &Irql);
        if (D->Active && E->Attached && E->Active && E->Client.NotifyQueues) {
            if (E->InFlight++ == 0)
                KeClearEvent(&E->CallbacksDrained);
            Client = E->Client;
            ClientCtx = E->ClientCtx;
            Acquired = TRUE;
        }
        KeReleaseSpinLock(&D->ObjectLock, Irql);
        if (Acquired) {
            Client.NotifyQueues(ClientCtx, LocalRx, Tx);
            ReleaseExecClient(D, Exec);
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
    if (!D->Active)
        goto Complete;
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
                Ok = D->Control.Voice.Step == VoiceIdle &&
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

static NTSTATUS ExecAttach(PVOID BusCtx, ULONG ExecIndex, const MDM_EXEC_CLIENT *Client,
                           PVOID ClientCtx, ULONG *OutSessionMask)
{
    MDM_DEVICE *D = BusCtx;
    if (!D || ExecIndex >= SIM_COUNT || !Client || !Client->ResponseAvailable ||
        !Client->LinkStateChanged || !Client->NotifyQueues || !Client->SetRadioHold)
        return STATUS_INVALID_PARAMETER;
    MDM_EXEC *E = &D->Execs[ExecIndex];
    KIRQL Irql;
    KeAcquireSpinLock(&D->ObjectLock, &Irql);
    if (E->Attached || E->InFlight) {
        KeReleaseSpinLock(&D->ObjectLock, Irql);
        return STATUS_OBJECT_NAME_COLLISION;
    }
    E->Attached = TRUE;
    E->Active = FALSE;
    E->Client = *Client;
    E->ClientCtx = ClientCtx;
    ULONG Mask = (ULONG)InterlockedCompareExchange(&E->SessionMask, 0, 0);
    KeReleaseSpinLock(&D->ObjectLock, Irql);
    if (OutSessionMask)
        *OutSessionMask = Mask;
    return STATUS_SUCCESS;
}

static VOID ExecDetach(PVOID BusCtx, ULONG ExecIndex, PVOID ClientCtx)
{
    MDM_DEVICE *D = BusCtx;
    if (!D || ExecIndex >= SIM_COUNT)
        return;
    MDM_EXEC *E = &D->Execs[ExecIndex];
    BOOLEAN Wait = FALSE;
    KIRQL Irql;
    KeAcquireSpinLock(&D->ObjectLock, &Irql);
    if (E->Attached && E->ClientCtx == ClientCtx) {
        E->Attached = FALSE;
        E->Active = FALSE;
        E->ClientCtx = NULL;
        RtlZeroMemory(&E->Client, sizeof(E->Client));
        Wait = E->InFlight != 0;
    }
    KeReleaseSpinLock(&D->ObjectLock, Irql);
    if (Wait)
        (void)KeWaitForSingleObject(&E->CallbacksDrained, Executive, KernelMode, FALSE, NULL);
}

static VOID ExecSetActive(PVOID BusCtx, ULONG ExecIndex, BOOLEAN Active)
{
    MDM_DEVICE *D = BusCtx;
    if (!D || ExecIndex >= SIM_COUNT)
        return;
    MDM_EXEC *E = &D->Execs[ExecIndex];
    KIRQL Irql;
    KeAcquireSpinLock(&D->ObjectLock, &Irql);
    if (E->Attached) {
        E->Active = Active;
        if (Active)
            InterlockedExchange(&E->RadioHoldSync, 1);
    }
    const BOOLEAN Drain = !Active && E->InFlight != 0;
    KeReleaseSpinLock(&D->ObjectLock, Irql);
    if (Drain)
        (void)KeWaitForSingleObject(&E->CallbacksDrained, Executive, KernelMode, FALSE, NULL);
    if (Active) {
        WdfWaitLockAcquire(D->ControlLock, NULL);
        /* The last notification may have preceded D0 exit without a fetch.
         * Re-signal the existing queue, including partially read fragments. */
        if (ExecLine(D, ExecIndex)->OutUsed)
            InterlockedExchange(&E->Response, 1);
        UpdateRadioReference(D);
        WdfWaitLockRelease(D->ControlLock);
        Publish(D);
    }
}

static NTSTATUS ExecSubmitFragment(PVOID BusCtx, ULONG ExecIndex, const void *Buffer, size_t Bytes)
{
    MDM_DEVICE *D = BusCtx;
    if (!D || ExecIndex >= SIM_COUNT || !D->Active)
        return STATUS_DEVICE_NOT_READY;
    WdfWaitLockAcquire(D->ControlLock, NULL);
    if (!D->Active) {
        WdfWaitLockRelease(D->ControlLock);
        return STATUS_DEVICE_NOT_READY;
    }
    MBIM_CORE_RESULT Result = MbimCoreSubmitFragment(ExecLine(D, ExecIndex), Buffer, Bytes, NowMs());
    UpdateRadioReference(D);
    WdfWaitLockRelease(D->ControlLock);
    ControlChanged(D);
    Publish(D);
    return Result == MbimCoreOk ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
}

static NTSTATUS ExecFetchResponse(PVOID BusCtx, ULONG ExecIndex, void *Buffer, size_t Capacity,
                                  size_t *Bytes, BOOLEAN *More)
{
    MDM_DEVICE *D = BusCtx;
    if (!Bytes || !More)
        return STATUS_INVALID_PARAMETER;
    *Bytes = 0;
    *More = FALSE;
    if (!D || ExecIndex >= SIM_COUNT || !D->Active)
        return STATUS_DEVICE_NOT_READY;
    size_t OutBytes = 0;
    bool OutMore = false;
    WdfWaitLockAcquire(D->ControlLock, NULL);
    if (!D->Active) {
        WdfWaitLockRelease(D->ControlLock);
        return STATUS_DEVICE_NOT_READY;
    }
    MBIM_CORE_RESULT Result = MbimCoreFetchResponse(ExecLine(D, ExecIndex), Buffer, Capacity, &OutBytes, &OutMore);
    WdfWaitLockRelease(D->ControlLock);
    /* Fetch consumes buffered output only. MBBCx uses More for subsequent
     * fragments, so no modem wake or additional timer is needed. */
    *Bytes = Result == MbimCoreOk ? OutBytes : 0;
    *More = OutMore ? TRUE : FALSE;
    return Result == MbimCoreOk ? STATUS_SUCCESS :
           Result == MbimCoreBufferTooSmall ? STATUS_BUFFER_TOO_SMALL : STATUS_NO_MORE_ENTRIES;
}

static BOOLEAN ExecSendPacket(PVOID BusCtx, ULONG ExecIndex, ULONG LocalSession,
                              const uint8_t *Packet, ULONG Bytes)
{
    MDM_DEVICE *D = BusCtx;
    if (!D || ExecIndex >= SIM_COUNT || LocalSession >= MDM_EXEC_SESSIONS || !D->Active)
        return FALSE;
    ULONG DataSession = ExecIndex * MDM_EXEC_SESSIONS + LocalSession;
    MDM_TX_RESULT Result = MdmDataSend(&D->Data, DataSession, Packet, Bytes);
    if (Result != MdmTxDiscarded)
        ArmServiceTimer(D);
    return Result != MdmTxBusy;
}

static ULONG ExecReceivePacket(PVOID BusCtx, ULONG ExecIndex, ULONG LocalSession,
                               uint8_t *Packet, ULONG Capacity)
{
    MDM_DEVICE *D = BusCtx;
    if (!D || ExecIndex >= SIM_COUNT || LocalSession >= MDM_EXEC_SESSIONS || !D->Active)
        return 0;
    ULONG DataSession = ExecIndex * MDM_EXEC_SESSIONS + LocalSession;
    return MdmDataReceive(&D->Data, DataSession, Packet, Capacity);
}

static BOOLEAN ExecHasRxReady(PVOID BusCtx, ULONG ExecIndex, ULONG LocalSession)
{
    MDM_DEVICE *D = BusCtx;
    if (!D || ExecIndex >= SIM_COUNT || LocalSession >= MDM_EXEC_SESSIONS || !D->Active)
        return FALSE;
    ULONG DataSession = ExecIndex * MDM_EXEC_SESSIONS + LocalSession;
    KIRQL Irql;
    KeAcquireSpinLock(&D->Data.Lock, &Irql);
    const MDM_RX_QUEUE *Q = D->Data.Queues ? &D->Data.Queues[DataSession] : NULL;
    BOOLEAN Ready = Q && Q->Read != Q->Write;
    KeReleaseSpinLock(&D->Data.Lock, Irql);
    return Ready;
}

static VOID ExecRequestLinkSync(PVOID BusCtx, ULONG ExecIndex, ULONG LocalSession)
{
    MDM_DEVICE *D = BusCtx;
    if (!D || ExecIndex >= SIM_COUNT || LocalSession >= MDM_EXEC_SESSIONS)
        return;
    InterlockedOr(&D->Execs[ExecIndex].LinkChanged, 1L << LocalSession);
    Publish(D);
}

static BOOLEAN ExecIsRadioWanted(PVOID BusCtx, ULONG ExecIndex)
{
    MDM_DEVICE *D = BusCtx;
    if (!D || ExecIndex >= SIM_COUNT)
        return FALSE;
    return InterlockedCompareExchange(&D->Execs[ExecIndex].WantRadioHold, 0, 0) != 0;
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
        if (!NT_SUCCESS(Status)) {
            D->Control.Diag.Status = (uint32_t)Status;
            D->Control.Diag.DataAllocationStage = D->Data.AllocationStage;
            D->Control.Diag.DataAllocationIndex = D->Data.AllocationIndex;
            D->Control.Diag.DataAllocationBytes = D->Data.AllocationBytes;
        }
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
    BOOLEAN Retry = C->RpcReplyBytes || C->TxPowerRequested || C->VoiceNotify ||
                    (C->Hif.NotifyPending && Now < C->NotifyRetryUntil);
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

/* GUID_CONSOLE_DISPLAY_STATE. The power manager calls at PASSIVE_LEVEL.
 * The modem thread owns AT commands and takes the control lock. */
static const GUID ConsoleDisplayState =
    {0x6fe69556, 0x704a, 0x47a0, {0x8f,0x24,0xc2,0x8d,0x93,0x6f,0xda,0x47}};

static NTSTATUS DisplayPowerChanged(LPCGUID Setting, PVOID Value, ULONG Bytes, PVOID Context)
{
    MDM_DEVICE *D = Context;
    if (!Setting || !Value || Bytes < sizeof(ULONG) ||
        !RtlEqualMemory(Setting, &ConsoleDisplayState, sizeof(GUID)))
        return STATUS_SUCCESS;
    const LONG Off = *(const ULONG *)Value == 0;
    const LONG Previous = InterlockedExchange(&D->DisplayOff, Off);
    if (Previous != Off && (Previous >= 0 || Off)) {
        InterlockedExchange(&D->DisplayChanged, 1);
        if (D->Ready)
            KeSetEvent(&D->Control.Wake, IO_NO_INCREMENT, FALSE);
    }
    return STATUS_SUCCESS;
}

/* Close admission and wake the boot/service thread while the rest of
 * the system can still finish any file requests already in progress. */
static void Quiesce(MDM_DEVICE *D)
{
    KIRQL Irql;
    KeAcquireSpinLock(&D->ObjectLock, &Irql);
    InterlockedExchange(&D->Active, 0);
    D->ServiceDueMs = 0;
    KeReleaseSpinLock(&D->ObjectLock, Irql);
    MdmControlCancel(&D->Control);
}

static NTSTATUS ShutdownDevice(WDFDEVICE Device, PIRP Irp)
{
    MDM_DEVICE *D = ModemDevice(Device);
    InterlockedExchange(&D->ShutdownRequested, 1);
    Quiesce(D);
    Irp->IoStatus.Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

static NTSTATUS SuspendIo(WDFDEVICE Device)
{
    Quiesce(ModemDevice(Device));
    return STATUS_SUCCESS;
}

static NTSTATUS StartNotifications(WDFDEVICE Device)
{
    MDM_DEVICE *D = ModemDevice(Device);
    D->ShutdownRegistered = NT_SUCCESS(IoRegisterShutdownNotification(WdfDeviceWdmGetDeviceObject(Device)));
    D->DisplayOff = -1;
    (void)PoRegisterPowerSettingCallback(NULL, &ConsoleDisplayState, DisplayPowerChanged,
                                        D, &D->DisplayNotify);
    return STATUS_SUCCESS;
}

static VOID StopNotifications(WDFDEVICE Device)
{
    MDM_DEVICE *D = ModemDevice(Device);
    if (D->ShutdownRegistered) {
        IoUnregisterShutdownNotification(WdfDeviceWdmGetDeviceObject(Device));
        D->ShutdownRegistered = FALSE;
    }
    if (D->DisplayNotify) {
        (void)PoUnregisterPowerSettingCallback(D->DisplayNotify);
        D->DisplayNotify = NULL;
    }
}

/* One pass of the control plane, the modem's file requests included. FALSE: the
 * modem or the data path has failed. */
static BOOLEAN ServiceModem(MDM_DEVICE *D, uint64_t *Due, BOOLEAN CanRecover)
{
    WdfWaitLockAcquire(D->ControlLock, NULL);
    BOOLEAN Good = !D->Data.Failed && MdmControlService(&D->Control);
    if (!D->Active) {
        WdfWaitLockRelease(D->ControlLock);
        return FALSE;
    }
    BOOLEAN MuxFailed = FALSE;
    const uint64_t Now = NowMs();
    if (Good) {
        SimMuxTick(&D->Mux, Now);
        if (SimMuxFailed(&D->Mux)) {
            MuxFailed = TRUE;
            Good = FALSE;
        }
    }
    if (Good) {
        StartLines(D, Now);
        if (InterlockedExchange(&D->DisplayChanged, 0)) {
            const bool On = !InterlockedCompareExchange(&D->DisplayOff, 0, 0);
            MbimLineDisplayPower(&D->Mbim, On);
            MbimLineDisplayPower(&D->Second, On);
            if (On)
                ScheduleUplinkCheck(D);
        }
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
        D->MuxFailed = MuxFailed;
        SimMuxGetDiag(&D->Mux, &D->LastMuxDiag);
        InterlockedExchange(&D->Ready, 0);
        /* Both Windows clients remain attached while MD1 recovers.
         * Publish initialization until the local recovery actually fails. */
        LinesState(D, CanRecover ? MbimModemBooting : MbimModemFailed, Now);
    }
    WdfWaitLockRelease(D->ControlLock);
    Publish(D);
    return Good;
}

static NTSTATUS StopEngines(MDM_DEVICE *D);

static BOOLEAN BootCanRetry(const MDM_DEVICE *D)
{
    const uint32_t Result = D->Control.Diag.BootResult;
    return Result == MtkMdBootHs1Timeout || Result == MtkMdBootHs2Timeout;
}

/* Called only by the modem thread before READY. The MBIM host continues
 * to get responses and deadlines on ServiceWork while MD1 starts. */
static NTSTATUS StartOnce(MDM_DEVICE *D, BOOLEAN FirstAttempt)
{
    /* A start can end before MdmDataStart clears what the last one left. */
    RtlZeroMemory(&D->Data.StartDiag, sizeof(D->Data.StartDiag));
    RtlZeroMemory(&D->LastMuxDiag, sizeof(D->LastMuxDiag));
    D->MuxFailed = FALSE;
    InterlockedExchange(&D->Data.Failed, 0);
    NTSTATUS Status = MdmControlStart(&D->Control);
    if (!D->Active || D->Control.Stopping)
        return STATUS_CANCELLED;
    WdfWaitLockAcquire(D->ControlLock, NULL);
    if (NT_SUCCESS(Status)) {
        SimMuxStart(&D->Mux, NowMs());
        StartLines(D, NowMs());
    } else {
        LinesState(D, FirstAttempt && BootCanRetry(D) ? MbimModemBooting : MbimModemFailed, NowMs());
    }
    InterlockedExchange(&D->Ready, NT_SUCCESS(Status));
    WdfWaitLockRelease(D->ControlLock);
    Publish(D);
    /* The modem waits for the exception handshake; the registry can be slow. */
    if (!NT_SUCCESS(Status)) {
        MdmControlException(&D->Control);
        if (!D->Active)
            return STATUS_CANCELLED;
        QueueBootStatus(D, MdmControlDiag(&D->Control), TRUE);
        MdmRecordSmemLayout(WdfDeviceWdmGetPhysicalDevice(D->Device), &D->Control);
        MdmRecordException(D);
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "MtkMdm: modem startup %#lx\n", Status);
    }
    return Status;
}

/* Returns once the runtime stops or the modem has a fault. The executor
 * PDOs stay bound across recovery, including asynchronous MBBCx callbacks. */
static BOOLEAN RunReadyModem(MDM_DEVICE *D, BOOLEAN CanRecover)
{
    QueueBootStatus(D, MdmControlDiag(&D->Control), TRUE);
    /* The first RX interrupt can precede READY. */
    WdfWorkItemEnqueue(D->ServiceWork);
    uint64_t Due = UINT64_MAX;
    while (D->Active && ServiceModem(D, &Due, CanRecover)) {
        RecordProgress(D);
        if (D->Active)
            WaitForControl(D, Due);
    }
    if (!D->Active)
        return FALSE;
    MDM_DIAG Fault = *MdmControlDiag(&D->Control);
    Fault.Stage = MdmDiagStageServiceFault;
    Fault.Status = (uint32_t)STATUS_DEVICE_HARDWARE_ERROR;
    Fault.Substep = D->Control.Fault != MtkMdEeNone ? MdmDiagSubServiceControlFault
                    : D->MuxFailed ? MdmDiagSubServiceMuxFailed
                                   : MdmDiagSubServiceDataFailed;
    Fault.BootState = (uint32_t)D->Control.Boot.State;
    MdmControlException(&D->Control);
    if (!D->Active)
        return FALSE;
    QueueBootStatus(D, &Fault, FALSE);
    MdmRecordMuxDiag(WdfDeviceWdmGetPhysicalDevice(D->Device), &D->LastMuxDiag);
    MdmRecordException(D);
    return TRUE;
}

static void RunModem(MDM_DEVICE *D)
{
    for (unsigned Attempt = 0; ; ++Attempt) {
        const NTSTATUS Status = StartOnce(D, Attempt == 0);
        if (!D->Active || D->Control.Stopping)
            return;
        BOOLEAN Retry;
        if (NT_SUCCESS(Status)) {
            if (!RunReadyModem(D, Attempt == 0))
                return;
            Retry = TRUE;
        } else {
            Retry = BootCanRetry(D);
        }
        if (!D->Active || D->Control.Stopping)
            return;

        /* The control thread owns teardown until D0 exit has joined it.
         * Recover once per D0 entry, only after the engine is fully gated. */
        const NTSTATUS Stop = StopEngines(D);
        if (!Retry || Attempt || !D->Active || D->Control.Stopping)
            return;
        const BOOLEAN Gated = Stop == STATUS_SUCCESS && !D->Data.Armed &&
            !D->Control.NeedsPowerOff && !D->Control.CcifPowered &&
            D->Control.Boot.State == MtkMdBootGated;
        WdfWaitLockAcquire(D->ControlLock, NULL);
        if (D->Active && !D->Control.Stopping) {
            LinesState(D, Gated ? MbimModemBooting : MbimModemFailed, NowMs());
            UpdateRadioReference(D);
        }
        WdfWaitLockRelease(D->ControlLock);
        if (!Gated) {
            Publish(D);
            return;
        }
        if (!D->Active || D->Control.Stopping)
            return;
    }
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
        else if (D->Data.MoreRx || D->Data.PendingDl)
            ArmServiceTimer(D); /* bounded RX batch or an ISR raced the scan */
        else
            ScheduleUplinkCheck(D);
        return;
    }
    WdfWaitLockAcquire(D->ControlLock, NULL);
    if (!D->Active || D->Ready) {
        WdfWaitLockRelease(D->ControlLock);
        return;
    }
    const uint64_t Now = NowMs();
    MbimCoreTick(&D->Mbim, Now);
    MbimCoreTick(&D->Second, Now);
    UpdateRadioReference(D);
    uint64_t Due = MbimCoreNextDeadline(&D->Mbim);
    uint64_t Due2 = MbimCoreNextDeadline(&D->Second);
    if (Due2 < Due) Due = Due2;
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
    InterlockedExchange(&D->ShutdownRequested, 0);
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
    if (D->LastPowerAction == PowerActionShutdown || D->LastPowerAction == PowerActionShutdownReset ||
        D->LastPowerAction == PowerActionShutdownOff)
        InterlockedExchange(&D->ShutdownRequested, 1);
    Quiesce(D);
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
    if (!D->ShutdownRequested) {
        RecordProgress(D);
        WdfWorkItemFlush(D->Diagnostics.Work);
    }
    WdfWaitLockAcquire(D->ControlLock, NULL);
    MdmVoiceReset(&D->Control.Voice);
    LinesState(D, MbimModemOff, NowMs());
    WdfWaitLockRelease(D->ControlLock);
    return (NTSTATUS)T70_TRACE_RESULT(StopEngines(D));
}

/* Either the modem thread itself before READY or D0 exit after joining
 * that thread owns the hardware. Keep the interrupt lines serviced up
 * to the same fences in both paths. */
static NTSTATUS StopEngines(MDM_DEVICE *D)
{
    /* fsm_routine_stop: DPMAIF pre-stop, modem power-off and ccif_stop,
     * DPMAIF clocks and reset. */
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
    if (!NT_SUCCESS(OriginalData) || !NT_SUCCESS(Reset) || !NT_SUCCESS(Power) ||
        !NT_SUCCESS(ResetRelease) || !NT_SUCCESS(PowerRelease) || D->Data.Armed) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "MtkMdm: cleanup data=%08lx reset=%08lx power=%08lx step=%lu reset-release=%08lx power-release=%08lx armed=%u\n",
                   (ULONG)OriginalData, (ULONG)Reset, (ULONG)Power, (ULONG)D->Control.StopStep,
                   (ULONG)ResetRelease, (ULONG)PowerRelease, (unsigned)D->Data.Armed);
    }
    if (!D->ShutdownRequested)
        MdmRecordDpmaif(D, TRUE, &D->Data.StopDiag, NowMs(), OriginalData, Reset,
                        Power, ResetRelease, PowerRelease);
    return NT_SUCCESS(Data) ? Power : Data;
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

static VOID ExecInterfaceReference(PVOID Context)
{
    MDM_DEVICE *D = Context;
    if (D && D->Device)
        WdfObjectReference(D->Device);
}

static VOID ExecInterfaceDereference(PVOID Context)
{
    MDM_DEVICE *D = Context;
    if (D && D->Device)
        WdfObjectDereference(D->Device);
}

static NTSTATUS CreateChildExec(WDFDEVICE ParentDevice, MDM_DEVICE *D, ULONG ExecIndex)
{
    static const struct {
        PCWSTR DeviceId;
        PCWSTR InstanceId;
        PCWSTR Description;
        PCWSTR Location;
    } Specs[SIM_COUNT] = {
        {L"MTKMDM\\EXEC0", L"0", L"MediaTek MT6789 LTE modem (SIM 1)", L"SIM 1"},
        {L"MTKMDM\\EXEC1", L"1", L"MediaTek MT6789 LTE modem (SIM 2)", L"SIM 2"},
    };
    if (ExecIndex >= SIM_COUNT)
        return STATUS_INVALID_PARAMETER;

    UNICODE_STRING DeviceId, InstanceId, Description, Location;
    RtlInitUnicodeString(&DeviceId, Specs[ExecIndex].DeviceId);
    RtlInitUnicodeString(&InstanceId, Specs[ExecIndex].InstanceId);
    RtlInitUnicodeString(&Description, Specs[ExecIndex].Description);
    RtlInitUnicodeString(&Location, Specs[ExecIndex].Location);

    PWDFDEVICE_INIT PdoInit = WdfPdoInitAllocate(ParentDevice);
    if (!PdoInit)
        return STATUS_INSUFFICIENT_RESOURCES;
    NTSTATUS Status = WdfPdoInitAssignDeviceID(PdoInit, &DeviceId);
    if (NT_SUCCESS(Status))
        Status = WdfPdoInitAddHardwareID(PdoInit, &DeviceId);
    if (NT_SUCCESS(Status))
        Status = WdfPdoInitAssignInstanceID(PdoInit, &InstanceId);
    if (NT_SUCCESS(Status))
        Status = WdfPdoInitAddDeviceText(PdoInit, &Description, &Location, 0x0409);
    if (NT_SUCCESS(Status))
        WdfPdoInitSetDefaultLocale(PdoInit, 0x0409);
    if (!NT_SUCCESS(Status)) {
        WdfDeviceInitFree(PdoInit);
        return Status;
    }

    WDFDEVICE ChildPdo;
    Status = WdfDeviceCreate(&PdoInit, WDF_NO_OBJECT_ATTRIBUTES, &ChildPdo);
    if (!NT_SUCCESS(Status)) {
        if (PdoInit)
            WdfDeviceInitFree(PdoInit);
        return Status;
    }

    WDF_DEVICE_PNP_CAPABILITIES PnpCaps;
    WDF_DEVICE_PNP_CAPABILITIES_INIT(&PnpCaps);
    PnpCaps.Removable = WdfFalse;
    PnpCaps.UniqueID = WdfTrue;
    PnpCaps.SilentInstall = WdfTrue;
    PnpCaps.SurpriseRemovalOK = WdfFalse;
    PnpCaps.Address = ExecIndex;
    PnpCaps.UINumber = ExecIndex;
    WdfDeviceSetPnpCapabilities(ChildPdo, &PnpCaps);

    WDF_DEVICE_POWER_CAPABILITIES PowerCaps;
    WDF_DEVICE_POWER_CAPABILITIES_INIT(&PowerCaps);
    PowerCaps.DeviceD1 = WdfFalse;
    PowerCaps.DeviceD2 = WdfFalse;
    PowerCaps.WakeFromD0 = WdfFalse;
    PowerCaps.WakeFromD1 = WdfFalse;
    PowerCaps.WakeFromD2 = WdfFalse;
    PowerCaps.WakeFromD3 = WdfFalse;
    PowerCaps.DeviceState[PowerSystemWorking] = PowerDeviceD0;
    PowerCaps.DeviceState[PowerSystemSleeping1] = PowerDeviceD3;
    PowerCaps.DeviceState[PowerSystemSleeping2] = PowerDeviceD3;
    PowerCaps.DeviceState[PowerSystemSleeping3] = PowerDeviceD3;
    PowerCaps.DeviceState[PowerSystemHibernate] = PowerDeviceD3;
    PowerCaps.DeviceState[PowerSystemShutdown] = PowerDeviceD3;
    WdfDeviceSetPowerCapabilities(ChildPdo, &PowerCaps);

    MDM_EXEC_INTERFACE ExecIf = {0};
    ExecIf.Header.Size = sizeof(ExecIf);
    ExecIf.Header.Version = MDM_EXEC_INTERFACE_VERSION;
    ExecIf.Header.Context = D;
    ExecIf.Header.InterfaceReference = ExecInterfaceReference;
    ExecIf.Header.InterfaceDereference = ExecInterfaceDereference;
    ExecIf.ExecIndex = ExecIndex;
    ExecIf.Attach = ExecAttach;
    ExecIf.Detach = ExecDetach;
    ExecIf.SetActive = ExecSetActive;
    ExecIf.SubmitFragment = ExecSubmitFragment;
    ExecIf.FetchResponse = ExecFetchResponse;
    ExecIf.SendPacket = ExecSendPacket;
    ExecIf.ReceivePacket = ExecReceivePacket;
    ExecIf.HasRxReady = ExecHasRxReady;
    ExecIf.RequestLinkSync = ExecRequestLinkSync;
    ExecIf.IsRadioWanted = ExecIsRadioWanted;
    WDF_QUERY_INTERFACE_CONFIG Query;
    WDF_QUERY_INTERFACE_CONFIG_INIT(&Query, (PINTERFACE)&ExecIf, &GUID_MTKMDM_EXEC_INTERFACE, NULL);
    Status = WdfDeviceAddQueryInterface(ChildPdo, &Query);
    if (!NT_SUCCESS(Status)) {
        WdfObjectDelete(ChildPdo);
        return Status;
    }

    Status = WdfFdoAddStaticChild(ParentDevice, ChildPdo);
    if (!NT_SUCCESS(Status))
        WdfObjectDelete(ChildPdo);
    return Status;
}

static NTSTATUS AddDevice(WDFDRIVER Driver, PWDFDEVICE_INIT Init)
{
    T70_TRACE_ENTRY();

    WDF_PNPPOWER_EVENT_CALLBACKS Pnp;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&Pnp);
    Pnp.EvtDevicePrepareHardware = PrepareHardware;
    Pnp.EvtDeviceReleaseHardware = ReleaseHardware;
    Pnp.EvtDeviceSelfManagedIoInit = StartNotifications;
    Pnp.EvtDeviceSelfManagedIoSuspend = SuspendIo;
    Pnp.EvtDeviceSelfManagedIoCleanup = StopNotifications;
    Pnp.EvtDeviceD0EntryPostInterruptsEnabled = StartDevice;
    Pnp.EvtDeviceD0ExitPreInterruptsDisabled = StopDevice;
    WdfDeviceInitSetPnpPowerEventCallbacks(Init, &Pnp);

    WDF_FILEOBJECT_CONFIG FileConfig;
    WDF_FILEOBJECT_CONFIG_INIT(&FileConfig, FileCreate, WDF_NO_EVENT_CALLBACK, WDF_NO_EVENT_CALLBACK);
    FileConfig.AutoForwardCleanupClose = WdfFalse;
    FileConfig.FileObjectClass = WdfFileObjectNotRequired;
    WdfDeviceInitSetFileObjectConfig(Init, &FileConfig, WDF_NO_OBJECT_ATTRIBUTES);

    UCHAR Minor = IRP_MN_QUERY_DEVICE_RELATIONS;
    NTSTATUS Status = WdfDeviceInitAssignWdmIrpPreprocessCallback(Init, QueryRelations, IRP_MJ_PNP, &Minor, 1);
    if (NT_SUCCESS(Status))
        Status = WdfDeviceInitAssignWdmIrpPreprocessCallback(Init, PhoneIo, IRP_MJ_DEVICE_CONTROL, NULL, 0);
    if (NT_SUCCESS(Status))
        Status = WdfDeviceInitAssignWdmIrpPreprocessCallback(Init, ShutdownDevice, IRP_MJ_SHUTDOWN, NULL, 0);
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
    D->IoCtx[0] = (MDM_IO_CTX){D, 0};
    D->IoCtx[1] = (MDM_IO_CTX){D, 1};
    KeInitializeSpinLock(&D->ObjectLock);
    KeInitializeSpinLock(&D->Data.Lock);
    KeInitializeEvent(&D->Control.Wake, SynchronizationEvent, FALSE);
    for (unsigned I = 0; I < SIM_COUNT; ++I)
        KeInitializeEvent(&D->Execs[I].CallbacksDrained, NotificationEvent, TRUE);
    D->Control.Context = D;
    D->Control.StartData = StartData;
    D->Control.AtReceive = AtReceive;
    D->Control.FenceInterrupts = FenceInterrupts;
    D->Control.Report = Report;
    WDFKEY Key;
    ULONG RadioOff = 0, DataSlot = 0, BlockHostIms = 0;
    ULONGLONG ModemId = 0;
    DECLARE_CONST_UNICODE_STRING(SlotName, L"MtkMdmDataSlot");
    DECLARE_CONST_UNICODE_STRING(IdName, L"MtkMdmModemId");
    DECLARE_CONST_UNICODE_STRING(RadioName, L"MtkMdmRadioOff");
    DECLARE_CONST_UNICODE_STRING(ImsBlockName, L"MtkMdmBlockHostIms");
    if (NT_SUCCESS(WdfDriverOpenParametersRegistryKey(Driver, KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &Key))) {
        (void)WdfRegistryQueryULong(Key, &ImsBlockName, &BlockHostIms);
        WdfRegistryClose(Key);
    }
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
    /* A malformed DWORD must not silently disable both executors. */
    RadioOff = RadioOff == 1U;
    D->Diagnostics.SavedRadioWanted = !RadioOff;
    MBIM_CORE_CONFIG Mbim = {.MaxControlTransfer = MDM_CONTROL_MTU, .MaxSessions = MDM_EXEC_SESSIONS,
                             .DefaultMtu = MDM_IP_MTU, .HardwareInfo = "MediaTek MT6789",
                             .RadioOff = RadioOff != 0, .BlockHostIms = BlockHostIms == 1};
    MBIM_CORE_IO Io0 = {&D->IoCtx[0], AtWrite, ResponseReady, SessionChanged, PacketStats};
    MBIM_CORE_IO Io1 = {&D->IoCtx[1], AtWrite, ResponseReady, SessionChanged, PacketStats};
    MbimCoreInitialize(&D->Mbim, &Mbim, &Io0);
    MbimCoreInitialize(&D->Second, &Mbim, &Io1);
    MbimLinesInitialize(&D->Routes, &D->Mbim, &D->Second, ModemId);
    MbimLinesSetExecutors(&D->Routes, SIM_COUNT);
    D->Routes.DataSlot = D->Diagnostics.SavedSlot = DataSlot < SIM_COUNT ? DataSlot : 0;
    WDF_OBJECT_ATTRIBUTES_INIT(&Attr);
    Attr.ParentObject = Device;
    Status = WdfWaitLockCreate(&Attr, &D->ControlLock);
    if (!NT_SUCCESS(Status))
        return (NTSTATUS)T70_TRACE_RESULT(Status);
    D->Control.RuntimeLock = D->ControlLock;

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
    Timer.UseHighResolutionTimer = WdfTrue; // 10 ms uplink reclaim, armed only with sends pending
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

    DECLARE_CONST_UNICODE_STRING(Name, MDM_PHONE_REFERENCE);
    Status = WdfDeviceCreateDeviceInterface(Device, &MdmPhoneInterface, &Name);
    for (unsigned I = 0; NT_SUCCESS(Status) && I < SIM_COUNT; ++I)
        Status = CreateChildExec(Device, D, I);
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

#undef T70_TRACE_FAILURES_ONLY
#undef T70_TRACE_DRIVER
