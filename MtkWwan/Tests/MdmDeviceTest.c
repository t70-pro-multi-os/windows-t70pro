/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Run the production driver object, from DriverEntry to the release of its
 * resources, on a model of the frameworks. The control plane, the data path and
 * the MBIM core are stubs that check how they are called. What another processor
 * does meanwhile is called from the waits and from the stubs. */
#include <ntifs.h>
#include "../MdmDeviceContext.h"
#include "../MdmPhoneIo.h"

#define CHECK(x) do { if (!(x)) return __LINE__; } while (0)
#define RUN(x) do { const int Line = (x); if (Line) return Line; } while (0)
#define MUST(x) do { if (!(x) && !Broken) Broken = __LINE__; } while (0) /* a rule of the model */

#define DEVICE ((WDFDEVICE)1)
#define ITEM ((WDFWORKITEM)2)
#define DIAG_ITEM ((WDFWORKITEM)9)
#define TIMER ((WDFTIMER)3)
#define LOCK ((WDFWAITLOCK)4)
#define THREAD ((HANDLE)5)
#define KEY ((HANDLE)6)
#define PDO ((PDEVICE_OBJECT)7)
#define PROVIDER ((PDEVICE_OBJECT)8)
#define LINE(Slot) ((WDFINTERRUPT)(ULONG_PTR)(16 + (Slot)))

static MDM_DEVICE Model;
#define TEST_PACKET_QUEUE ((NETPACKETQUEUE)(ULONG_PTR)10)
static PVOID TestQueueContext;
static uint64_t Clock;
static int Broken; /* the line of the first MUST that failed */
static char Order[32];
static unsigned Steps;
static PFN_WDF_DRIVER_DEVICE_ADD Add;
static WDF_PNPPOWER_EVENT_CALLBACKS Pnp;
static PFN_WDF_WORKITEM Work, DiagWork;
static PFN_WDF_TIMER Tick;
static struct { PFN_WDF_INTERRUPT_ISR Isr; PFN_WDF_INTERRUPT_DPC Dpc; ULONG_PTR Context; } Irq[4];
static CM_PARTIAL_RESOURCE_DESCRIPTOR Resources[13];
static PKSTART_ROUTINE Thread;
static PVOID ThreadContext;
static BOOLEAN OnThread, Ended, Locked, TimerOn, Queued, Dpc;
static BOOLEAN DiagQueued, HoldDiagnostics, InDiagnosticsWork;
static unsigned Lines, Mapped, References, Waits, Starts, Services, DataPasses, Ticks, Wakes, FaultAt, Values;
static unsigned RegistryWrites;
static MBIM_CORE_MODEM_STATE Modem;
static MTK_MD_BOOT_RESULT StartBootResult;
static NTSTATUS ThreadResult, StartResult, DataResult, PowerResult, ResetResult;
static void (*OnWait)(void), (*OnReady)(void), (*OnException)(void);
static struct { PCWSTR Name; ULONGLONG Value; } Registry[256];

static unsigned Holds, Releases, TxNotices;
static BOOLEAN S0IdleAssigned;
static NTSTATUS RefStatus;
static uint64_t DueAt = UINT64_MAX;
static POWER_ACTION Action;

static NTSTATUS AssignS0Idle(PVOID G, WDFDEVICE Device, PWDF_DEVICE_POWER_POLICY_IDLE_SETTINGS Settings)
{
    (void)G;
    MUST(Device == DEVICE && Settings && Settings->IdleCaps == IdleCannotWakeFromS0 &&
         Settings->DxState == PowerDeviceD3 && Settings->IdleTimeout == 2000 &&
         Settings->UserControlOfIdleSettings == IdleDoNotAllowUserControl);
    S0IdleAssigned = TRUE;
    return STATUS_SUCCESS;
}

static NTSTATUS RefIdle(PVOID G, WDFDEVICE Device, BOOLEAN WaitForD0, PVOID Tag, LONG Line, PCCH File)
{
    (void)G; (void)Tag; (void)Line; (void)File;
    MUST(Locked && !WaitForD0 && Device == DEVICE && Model.Active && Holds == Releases);
    if (NT_SUCCESS(RefStatus)) ++Holds;
    return RefStatus;
}
static VOID UnrefIdle(PVOID G, WDFDEVICE Device, PVOID Tag, LONG Line, PCCH File)
{
    (void)G; (void)Tag; (void)Line; (void)File;
    MUST(Locked && Device == DEVICE && Holds == Releases + 1);
    ++Releases;
}
static POWER_ACTION PowerAction(PVOID G, WDFDEVICE Device)
{
    (void)G;
    MUST(Device == DEVICE);
    return Action;
}
static VOID TxNotice(PVOID G, NETPACKETQUEUE Queue)
{
    (void)G;
    MUST(Queue == TEST_PACKET_QUEUE && !Model.ObjectLock);
    ++TxNotices;
}

static void Step(char What)
{
    if (Steps < sizeof(Order) - 1 && (!Steps || Order[Steps - 1] != What))
        Order[Steps++] = What;
}

static BOOLEAN Saw(const char *Expected)
{
    const BOOLEAN Same = !strncmp(Order, Expected, sizeof(Order));
    RtlZeroMemory(Order, sizeof(Order));
    Steps = 0;
    return Same;
}

static BOOLEAN SameName(PCWSTR A, PCWSTR B)
{
    while (*A && *A == *B)
        ++A, ++B;
    return *A == *B;
}

static ULONGLONG Recorded(PCWSTR Name)
{
    for (unsigned I = 0; I < Values; ++I)
        if (SameName(Registry[I].Name, Name))
            return Registry[I].Value;
    return MAXULONGLONG;
}

static void Nothing(void) {}

static void RunDiagnostics(void)
{
    if (!DiagQueued)
        return;
    DiagQueued = FALSE;
    const BOOLEAN WasWriting = InDiagnosticsWork;
    InDiagnosticsWork = TRUE;
    DiagWork(DIAG_ITEM);
    InDiagnosticsWork = WasWriting;
}

/* A timer tick, and the work item that anything has queued. */
static void Elsewhere(void)
{
    const BOOLEAN Outer = OnThread;
    OnThread = FALSE;
    if (TimerOn) {
        TimerOn = FALSE;
        Tick(TIMER);
    }
    while (Queued || (DiagQueued && !HoldDiagnostics)) {
        if (Queued) {
            Queued = FALSE;
            Work(ITEM);
        }
        if (DiagQueued && !HoldDiagnostics)
            RunDiagnostics();
    }
    OnThread = Outer;
}

static void RunThread(void)
{
    MUST(Thread && !Ended && !OnThread);
    OnThread = TRUE;
    Thread(ThreadContext);
    OnThread = FALSE;
    MUST(Ended);
}

/* The first steps of a stop on another processor; the rest waits for the thread. */
static void StopBegins(void)
{
    Model.Active = 0;
    MdmControlCancel(&Model.Control);
}

/* ---- Kernel ------------------------------------------------------------- */

static KIRQL Irql(void) { return PASSIVE_LEVEL; }
static ULONG Print(ULONG Component, ULONG Level, ...) { (void)Component; (void)Level; return 0; }
static PVOID NoPool(void) { return NULL; }
static NTSTATUS Unexpected(void) { MUST(FALSE); return STATUS_NOT_IMPLEMENTED; }
static KIRQL Raise(PKSPIN_LOCK Lock) { MUST(!*Lock); *Lock = 1; return PASSIVE_LEVEL; }
static VOID Lower(PKSPIN_LOCK Lock, KIRQL Old) { MUST(*Lock && Old == PASSIVE_LEVEL); *Lock = 0; }
static VOID ClearLock(PKSPIN_LOCK Lock) { *Lock = 0; }
static VOID ClearEvent(PRKEVENT Event, EVENT_TYPE Type, BOOLEAN Set)
{
    MUST(!Set && (Event != &Model.Control.Wake || Type == SynchronizationEvent));
}
static VOID SystemTime(PLARGE_INTEGER Time) { Time->QuadPart = (LONGLONG)Clock; }
static VOID Invalidate(PDEVICE_OBJECT Pdo, DEVICE_RELATION_TYPE Type) { MUST(Pdo == PDO && Type == PowerRelations); }
static LONG_PTR FASTCALL Reference(PVOID Object) { MUST(Object == PROVIDER); return (LONG_PTR)++References; }
static LONG_PTR FASTCALL Dereference(PVOID Object) { MUST(Object == PROVIDER); return (LONG_PTR)--References; }
static VOID NameOf(PUNICODE_STRING Name, PCWSTR Text) { Name->Buffer = (PWSTR)Text; }
static PVOID Map(PHYSICAL_ADDRESS Physical, SIZE_T Bytes, ULONG Protect)
{
    MUST(Bytes && (Protect & PAGE_NOCACHE));
    ++Mapped;
    return (PVOID)(ULONG_PTR)Physical.QuadPart;
}
static VOID Unmap(PVOID Va, SIZE_T Bytes) { MUST(Va && Bytes); --Mapped; }

static LONG SetWake(PRKEVENT Event, KPRIORITY Boost, BOOLEAN Wait)
{
    MUST(Event == &Model.Control.Wake && !Boost && !Wait);
    ++Wakes;
    return 0;
}

static NTSTATUS Wait(PVOID Object, KWAIT_REASON Reason, KPROCESSOR_MODE Mode, BOOLEAN Alertable,
                     PLARGE_INTEGER Timeout)
{
    (void)Reason; (void)Mode;
    MUST(OnThread && !Locked && !Alertable && Object == &Model.Control.Wake);
    if (DueAt == UINT64_MAX)
        MUST(!Timeout); /* no periodic wake in connected idle */
    else {
        MUST(Timeout && Timeout->QuadPart < 0);
        if (Timeout) Clock -= Timeout->QuadPart;
    }
    if (++Waits > 1000)
        StopBegins(); /* a loop that nothing ends */
    OnWait();
    return STATUS_TIMEOUT;
}

static NTSTATUS OpenKey(PDEVICE_OBJECT Pdo, ULONG Type, ACCESS_MASK Access, PHANDLE Key)
{
    MUST(Pdo == PDO && Type == PLUGPLAY_REGKEY_DEVICE && Access == KEY_SET_VALUE);
    *Key = KEY;
    return STATUS_SUCCESS;
}

static NTSTATUS SetValue(HANDLE Key, PUNICODE_STRING Name, ULONG Index, ULONG Type, PVOID Data, ULONG Bytes)
{
    unsigned I = 0;
    (void)Index;
    MUST(Key == KEY && !Model.ObjectLock && (InDiagnosticsWork ? !OnThread : !Locked));
    ++RegistryWrites;
    Step('g');
    while (I < Values && !SameName(Registry[I].Name, Name->Buffer))
        ++I;
    MUST(I < RTL_NUMBER_OF(Registry));
    Values += I == Values;
    Registry[I].Name = Name->Buffer;
    Registry[I].Value = Type == REG_DWORD ? *(ULONG *)Data : Type == REG_QWORD ? *(ULONGLONG *)Data : Bytes;
    return STATUS_SUCCESS;
}

static NTSTATUS CreateThread(PHANDLE Handle, ULONG Access, POBJECT_ATTRIBUTES Attributes, HANDLE Process,
                             PCLIENT_ID Client, PKSTART_ROUTINE Routine, PVOID Context)
{
    MUST(!Locked && !Process && !Client && (Access & SYNCHRONIZE) && Attributes->Attributes == OBJ_KERNEL_HANDLE);
    if (!NT_SUCCESS(ThreadResult))
        return ThreadResult;
    Step('T');
    Thread = Routine;
    ThreadContext = Context;
    Ended = FALSE;
    *Handle = THREAD;
    return STATUS_SUCCESS;
}

static NTSTATUS EndThread(NTSTATUS Status)
{
    MUST(OnThread && !Ended && !Locked && Status == STATUS_SUCCESS);
    Ended = TRUE;
    return STATUS_SUCCESS;
}

static NTSTATUS WaitThread(HANDLE Handle, BOOLEAN Alertable, PLARGE_INTEGER Timeout)
{
    MUST(Handle == THREAD && !Alertable && !Timeout && !Locked && !Model.Active && Model.Control.Stopping);
    Step('j');
    if (!Ended)
        RunThread();
    return STATUS_SUCCESS;
}

static NTSTATUS CloseHandle(HANDLE Handle)
{
    MUST(Handle == KEY || (Handle == THREAD && Ended));
    if (Handle == THREAD)
        Step('z');
    return STATUS_SUCCESS;
}

#define IMPORT(Name, Function) PVOID __imp_##Name = (PVOID)(Function)
IMPORT(DbgPrintEx, Print);
IMPORT(ExAllocatePool2, NoPool);
IMPORT(ExFreePoolWithTag, Unexpected);
/* Model the original user request, including a duplicated handle, not
 * the token of whatever thread happens to execute the callback. */
static BOOLEAN IsAdmin, IsRestricted, IsImpersonating, PhoneRegistered;
static unsigned Completed, PassedThrough, Accepted, Captured;
static PFN_WDFDEVICE_WDM_IRP_PREPROCESS DispatchPhone;
static PEPROCESS Issuer(PIRP Irp) { return (PEPROCESS)Irp->Tail.Overlay.Thread; }
static VOID Capture(PETHREAD ThreadObject, PEPROCESS Process, PSECURITY_SUBJECT_CONTEXT Subject)
{
    MUST(Process && (PVOID)ThreadObject == (PVOID)Process);
    ++Captured;
    Subject->PrimaryToken = (PACCESS_TOKEN)PDO;
    Subject->ClientToken = IsImpersonating ? (PACCESS_TOKEN)KEY : NULL;
}
static VOID Release(PSECURITY_SUBJECT_CONTEXT Subject)
{
    MUST(Captured == 1 && Subject->PrimaryToken == (PACCESS_TOKEN)PDO);
    --Captured;
}
static BOOLEAN Admin(PACCESS_TOKEN Token) { MUST(Token == (PACCESS_TOKEN)PDO); return IsAdmin; }
static BOOLEAN Restricted(PACCESS_TOKEN Token) { MUST(Token == (PACCESS_TOKEN)PDO); return IsRestricted; }
static VOID CompleteIrp(PIRP Irp, CCHAR Increment)
{
    MUST(!Locked && !Captured && !Increment && !Irp->PendingReturned);
    ++Completed;
}
static NTSTATUS RegisterPhone(PVOID G, WDFDEVICE Device, const GUID *Id, PCUNICODE_STRING Name)
{
    (void)G;
    MUST(Device == DEVICE && !memcmp(Id, &MdmPhoneInterface, sizeof(*Id)));
    MUST(Name && SameName(Name->Buffer, MDM_PHONE_REFERENCE));
    PhoneRegistered = TRUE;
    return STATUS_SUCCESS;
}
static NTSTATUS AssignPreprocessor(PVOID G, PWDFDEVICE_INIT Init,
                                   PFN_WDFDEVICE_WDM_IRP_PREPROCESS Callback, UCHAR Major, PUCHAR Minors, ULONG Count)
{
    (void)G; (void)Init;
    if (Major == IRP_MJ_DEVICE_CONTROL) {
        MUST(!Minors && !Count);
        DispatchPhone = Callback;
    } else
        MUST(Major == IRP_MJ_PNP && Count == 1 && Minors[0] == IRP_MN_QUERY_DEVICE_RELATIONS);
    return STATUS_SUCCESS;
}
static NTSTATUS Forward(PVOID G, WDFDEVICE Device, PIRP Irp)
{
    (void)G;
    MUST(Device == DEVICE && !Locked && !Captured && Irp->CurrentLocation == 2);
    ++PassedThrough;
    return STATUS_NOT_SUPPORTED;
}
static ULONG IssuerId(PIRP Irp) { MUST(Irp->RequestorMode == UserMode); return 21; }
IMPORT(IoGetRequestorProcessId, IssuerId);
IMPORT(IoGetRequestorProcess, Issuer);
IMPORT(SeCaptureSubjectContextEx, Capture);
IMPORT(SeReleaseSubjectContext, Release);
IMPORT(SeTokenIsAdmin, Admin);
IMPORT(SeTokenIsRestricted, Restricted);
IMPORT(IofCompleteRequest, CompleteIrp);
IMPORT(IoInvalidateDeviceRelations, Invalidate);
IMPORT(IoOpenDeviceRegistryKey, OpenKey);
IMPORT(KeAcquireSpinLockRaiseToDpc, Raise);
IMPORT(KeGetCurrentIrql, Irql);
IMPORT(KeInitializeEvent, ClearEvent);
IMPORT(KeInitializeSpinLock, ClearLock);
IMPORT(KeQuerySystemTimePrecise, SystemTime);
IMPORT(KeReleaseSpinLock, Lower);
IMPORT(KeSetEvent, SetWake);
IMPORT(KeWaitForSingleObject, Wait);
IMPORT(MmMapIoSpaceEx, Map);
IMPORT(MmUnmapIoSpace, Unmap);
IMPORT(ObfDereferenceObject, Dereference);
IMPORT(ObfReferenceObject, Reference);
IMPORT(PsCreateSystemThread, CreateThread);
IMPORT(PsTerminateSystemThread, EndThread);
IMPORT(RtlInitUnicodeString, NameOf);
IMPORT(ZwClose, CloseHandle);
IMPORT(ZwSetValueKey, SetValue);
IMPORT(ZwWaitForSingleObject, WaitThread);

/* ---- Frameworks: the first argument is their globals -------------------- */

static NTSTATUS Succeed(void) { return STATUS_SUCCESS; }
static NTSTATUS DriverCreate(PVOID G, PDRIVER_OBJECT Object, PCUNICODE_STRING Path, PWDF_OBJECT_ATTRIBUTES Attributes,
                             PWDF_DRIVER_CONFIG Config)
{
    (void)G; (void)Object; (void)Path; (void)Attributes;
    Add = Config->EvtDriverDeviceAdd;
    return STATUS_SUCCESS;
}
static NTSTATUS ReadModemId(PVOID G, WDFKEY Key, PCUNICODE_STRING Name,
                             ULONG Length, PVOID Out, PULONG Bytes, PULONG Type)
{
    (void)G; (void)Key;
    MUST(Length == 8 && SameName(Name->Buffer, L"MtkMdmModemId"));
    *Bytes = 8; *Type = REG_QWORD; *(ULONGLONG *)Out = 33;
    return STATUS_SUCCESS;
}
#include <bcrypt.h>
#define BCryptGenRandom(Algorithm, Data, Bytes, Flags) (RtlFillMemory(Data, Bytes, 0x5a), STATUS_SUCCESS)
static VOID SetPnp(PVOID G, PWDFDEVICE_INIT Init, PWDF_PNPPOWER_EVENT_CALLBACKS Callbacks)
{
    (void)G; (void)Init;
    Pnp = *Callbacks;
}
static NTSTATUS DeviceCreate(PVOID G, PWDFDEVICE_INIT *Init, PWDF_OBJECT_ATTRIBUTES Attributes, WDFDEVICE *Device)
{
    (void)G; (void)Init;
    MUST(Attributes->ContextTypeInfo->ContextSize == sizeof(Model));
    *Device = DEVICE;
    return STATUS_SUCCESS;
}
static PVOID FASTCALL ContextOf(PVOID G, WDFOBJECT Handle)
{
    (void)G;
    if (Handle == (WDFOBJECT)TEST_PACKET_QUEUE)
        return TestQueueContext;
    return Handle == DEVICE ? (PVOID)&Model : (PVOID)&Irq[(ULONG_PTR)Handle - 16].Context;
}
static NTSTATUS QueryRadio(PVOID G, WDFKEY Key, PCUNICODE_STRING Name, PULONG Value)
{
    (void)G; (void)Key;
    if (SameName(Name->Buffer, L"MtkMdmDataSlot")) { *Value = 0; return STATUS_SUCCESS; }
    MUST(SameName(Name->Buffer, L"MtkMdmRadioOff"));
    *Value = 1;
    return STATUS_SUCCESS;
}
static NTSTATUS LockCreate(PVOID G, PWDF_OBJECT_ATTRIBUTES Attributes, WDFWAITLOCK *Lock)
{
    (void)G; (void)Attributes;
    *Lock = LOCK;
    return STATUS_SUCCESS;
}
static NTSTATUS LockAcquire(PVOID G, WDFWAITLOCK Lock)
{
    (void)G;
    MUST(Lock == LOCK && !Locked); /* else this caller waits behind the control plane */
    Locked = TRUE;
    return STATUS_SUCCESS;
}
static VOID LockRelease(PVOID G, WDFWAITLOCK Lock) { (void)G; MUST(Lock == LOCK && Locked); Locked = FALSE; }
static NTSTATUS ItemCreate(PVOID G, PWDF_WORKITEM_CONFIG Config, PWDF_OBJECT_ATTRIBUTES Attributes, WDFWORKITEM *Item)
{
    (void)G;
    MUST(Attributes->ParentObject == DEVICE && !Config->AutomaticSerialization);
    if (!Work) {
        Work = Config->EvtWorkItemFunc;
        *Item = ITEM;
    } else {
        MUST(!DiagWork);
        DiagWork = Config->EvtWorkItemFunc;
        *Item = DIAG_ITEM;
    }
    return STATUS_SUCCESS;
}
static VOID ItemQueue(PVOID G, WDFWORKITEM Item)
{
    (void)G;
    if (Item == ITEM) {
        Queued = TRUE;
    } else {
        MUST(Item == DIAG_ITEM);
        DiagQueued = TRUE;
        MUST(Model.ObjectLock);
    }
}
static VOID ItemFlush(PVOID G, WDFWORKITEM Item)
{
    (void)G;
    if (Item == ITEM) {
        MUST(!TimerOn);
        Step('w');
        Elsewhere();
        return;
    }
    MUST(Item == DIAG_ITEM);
    const BOOLEAN Outer = OnThread;
    OnThread = FALSE;
    while (DiagQueued)
        RunDiagnostics();
    OnThread = Outer;
}
static WDFOBJECT ParentOf(PVOID G, WDFOBJECT Object) { (void)G; (void)Object; return DEVICE; }
static NTSTATUS TimerCreate(PVOID G, PWDF_TIMER_CONFIG Config, PWDF_OBJECT_ATTRIBUTES Attributes, WDFTIMER *Timer)
{
    (void)G;
    MUST(Config->Period == 0 && Attributes->ParentObject == DEVICE);
    Tick = Config->EvtTimerFunc;
    *Timer = TIMER;
    return STATUS_SUCCESS;
}
static BOOLEAN TimerStart(PVOID G, WDFTIMER Timer, LONGLONG Due)
{
    (void)G;
    MUST(Timer == TIMER && Due < 0 && Model.Active);
    MUST(Model.ServiceDueMs == Clock / 10000 + (uint64_t)(-Due / 10000));
    if (!OnThread && Modem == MbimModemBooting) Step('S');
    TimerOn = TRUE;
    return FALSE;
}
static BOOLEAN TimerStop(PVOID G, WDFTIMER Timer, BOOLEAN Finish)
{
    (void)G;
    MUST(Timer == TIMER && Finish);
    Step('t');
    TimerOn = FALSE;
    return TRUE;
}
static ULONG CountOf(PVOID G, WDFCMRESLIST List) { (void)G; (void)List; return RTL_NUMBER_OF(Resources); }
static PCM_PARTIAL_RESOURCE_DESCRIPTOR ResourceOf(PVOID G, WDFCMRESLIST List, ULONG Index)
{
    (void)G; (void)List;
    return &Resources[Index];
}
static NTSTATUS LineCreate(PVOID G, WDFDEVICE Device, PWDF_INTERRUPT_CONFIG Config, PWDF_OBJECT_ATTRIBUTES Attributes,
                           WDFINTERRUPT *Interrupt)
{
    (void)G; (void)Device; (void)Attributes;
    Irq[Lines].Isr = Config->EvtInterruptIsr;
    Irq[Lines].Dpc = Config->EvtInterruptDpc;
    *Interrupt = LINE(Lines++);
    return STATUS_SUCCESS;
}
static BOOLEAN LineFence(PVOID G, WDFINTERRUPT Line, PFN_WDF_INTERRUPT_SYNCHRONIZE Callback, WDFCONTEXT Context)
{
    (void)G;
    Step('f');
    return Callback(Line, Context);
}
static BOOLEAN LineDpc(PVOID G, WDFINTERRUPT Line) { (void)G; (void)Line; return Dpc = TRUE; }
static WDFDEVICE LineDevice(PVOID G, WDFINTERRUPT Line) { (void)G; (void)Line; return DEVICE; }
static PDEVICE_OBJECT PdoOf(PVOID G, WDFDEVICE Device) { (void)G; MUST(Device == DEVICE); return PDO; }
static PDEVICE_OBJECT ProviderOf(PVOID G, WDFIOTARGET Target) { (void)G; (void)Target; return PROVIDER; }
static VOID SetFailed(PVOID G, WDFDEVICE Device, WDF_DEVICE_FAILED_ACTION Action)
{
    (void)G;
    MUST(Device == DEVICE && OnThread && !Locked && Model.Active);
    Step(Action == WdfDeviceFailedAttemptRestart ? 'F' : 'N');
}
static VOID Delete(PVOID G, WDFOBJECT Object) { (void)G; MUST(Lines && Object == LINE(4 - Lines)); --Lines; }

static WDFFUNC Kmdf[WdfFunctionTableNumEntries];
const WDFFUNC *WdfFunctions = Kmdf;
PWDF_DRIVER_GLOBALS WdfDriverGlobals;
BOOLEAN WdfClientVersionHigherThanFramework;
ULONG WdfStructureCount;
WDF_STRUCT_INFO WdfStructures;
NETFUNC NetFunctions[NetFunctionTableNumEntries];
PNET_DRIVER_GLOBALS NetDriverGlobals;
MBBFUNC MbbFunctions[MbbFunctionTableNumEntries];
PMBB_DRIVER_GLOBALS MbbDriverGlobals;

static void Bind(void)
{
#define ENTRY(Name, Function) {Wdf##Name##TableIndex, (WDFFUNC)(PVOID)(Function)}
    const struct { ULONG Index; WDFFUNC Function; } Table[] = {
        ENTRY(DriverCreate, DriverCreate), ENTRY(DeviceInitSetPnpPowerEventCallbacks, SetPnp),
        ENTRY(DeviceInitAssignWdmIrpPreprocessCallback, AssignPreprocessor), ENTRY(DeviceCreate, DeviceCreate),
        ENTRY(DeviceCreateDeviceInterface, RegisterPhone), ENTRY(DeviceWdmDispatchPreprocessedIrp, Forward),
        ENTRY(ObjectGetTypedContextWorker, ContextOf), ENTRY(DeviceOpenRegistryKey, Succeed),
        ENTRY(RegistryQueryValue, ReadModemId), ENTRY(RegistryQueryULong, QueryRadio), ENTRY(RegistryClose, Succeed), ENTRY(WaitLockCreate, LockCreate),
        ENTRY(WaitLockAcquire, LockAcquire), ENTRY(WaitLockRelease, LockRelease), ENTRY(WorkItemCreate, ItemCreate),
        ENTRY(WorkItemEnqueue, ItemQueue), ENTRY(WorkItemFlush, ItemFlush), ENTRY(WorkItemGetParentObject, ParentOf),
        ENTRY(TimerCreate, TimerCreate), ENTRY(TimerStart, TimerStart), ENTRY(TimerStop, TimerStop),
        ENTRY(TimerGetParentObject, ParentOf), ENTRY(DeviceAddQueryInterface, Succeed),
        ENTRY(CmResourceListGetCount, CountOf), ENTRY(CmResourceListGetDescriptor, ResourceOf),
        ENTRY(InterruptCreate, LineCreate), ENTRY(InterruptSynchronize, LineFence),
        ENTRY(InterruptQueueDpcForIsr, LineDpc), ENTRY(InterruptGetDevice, LineDevice),
        ENTRY(DeviceWdmGetPhysicalDevice, PdoOf), ENTRY(IoTargetWdmGetTargetPhysicalDevice, ProviderOf),
        ENTRY(DeviceStopIdleActual, RefIdle), ENTRY(DeviceResumeIdleActual, UnrefIdle),
        ENTRY(DeviceAssignS0IdleSettings, AssignS0Idle),
        ENTRY(DeviceGetSystemPowerAction, PowerAction),
        ENTRY(DeviceSetFailed, SetFailed), ENTRY(ObjectDelete, Delete),
    };
#undef ENTRY
    for (unsigned I = 0; I < RTL_NUMBER_OF(Kmdf); ++I)
        Kmdf[I] = (WDFFUNC)(PVOID)Unexpected;
    for (unsigned I = 0; I < RTL_NUMBER_OF(Table); ++I)
        Kmdf[Table[I].Index] = Table[I].Function;
    for (unsigned I = 0; I < RTL_NUMBER_OF(NetFunctions); ++I)
        NetFunctions[I] = (NETFUNC)(PVOID)Unexpected;
    for (unsigned I = 0; I < RTL_NUMBER_OF(MbbFunctions); ++I)
        MbbFunctions[I] = (MBBFUNC)(PVOID)Unexpected;
    NetFunctions[NetTxQueueNotifyMoreCompletedPacketsAvailableTableIndex] = (NETFUNC)(PVOID)TxNotice;
    NetFunctions[NetDeviceInitConfigTableIndex] = (NETFUNC)(PVOID)Succeed;
    MbbFunctions[MbbDeviceInitConfigTableIndex] = MbbFunctions[MbbDeviceInitializeTableIndex] =
        MbbFunctions[MbbDeviceSetMbimParametersTableIndex] = (MBBFUNC)(PVOID)Succeed;
}

#undef KeQueryInterruptTime
#define KeQueryInterruptTime() Clock
#include "../MdmDevice.c"

/* ---- Control plane, data path and MBIM core ----------------------------- */

NTSTATUS MdmControlPrepare(MDM_CONTROL *C, WDFDEVICE Device, MDM_VIEW Ap, MDM_VIEW Md, const MDM_VIEW *Handoff,
                           const MDM_VIEW *Runtime)
{
    MUST(C == &Model.Control && Device == DEVICE && Ap.Va == (PVOID)0x10209000 && Md.Va == (PVOID)0x1020a000);
    MUST(Handoff->Bytes == 0x40 && Runtime->Bytes == 0x40);
    return STATUS_SUCCESS;
}

NTSTATUS MdmControlStart(MDM_CONTROL *C)
{
    MUST(OnThread && !Locked && !Model.Ready);
    ++Starts;
    Elsewhere();
    C->Fault = MtkMdEeNone;
    if (C->Stopping)
        return STATUS_CANCELLED;
    MUST(!C->StartData(C->Context));
    C->Boot.State = NT_SUCCESS(StartResult) ? MtkMdBootReady : MtkMdBootException;
    C->Fault = NT_SUCCESS(StartResult) ? MtkMdEeNone : MtkMdEeException;
    C->Diag.BootResult = (uint32_t)StartBootResult;
    C->Diag.Stage = NT_SUCCESS(StartResult) ? MdmDiagStageReady : MdmDiagStageBootWaitHs2;
    if (StartBootResult == MtkMdBootHs1Timeout) {
        C->Diag.Stage = MdmDiagStageBootWaitHs1;
        C->Fault = MtkMdEeHs1Timeout;
    } else if (StartBootResult == MtkMdBootHs2Timeout) {
        C->Fault = MtkMdEeHs2Timeout;
    }
    if (!NT_SUCCESS(StartResult))
        (void)Saw(""); /* the order from the failure on */
    return StartResult;
}

/* It may serve file requests for long: the data path goes on meanwhile. */
BOOLEAN MdmControlService(MDM_CONTROL *C)
{
    const unsigned Before = DataPasses;
    MUST(OnThread && Locked && Model.Ready);
    ++Services;
    Elsewhere();
    MUST(!TimerOn || DataPasses == Before + 1);
    if (Services != FaultAt)
        return TRUE;
    C->Fault = MtkMdEeException;
    C->Boot.State = MtkMdBootException;
    (void)Saw("");
    return FALSE;
}

void MdmControlException(MDM_CONTROL *C)
{
    MUST(OnThread && !Locked && !Model.Ready);
    if (C->Fault == MtkMdEeNone)
        return;
    Step('X');
    C->Exception.Reason = C->Fault;
    const unsigned Before = Ticks;
    ControlChanged(&Model); /* MBIM host fragment during the exception */
    Elsewhere();
    MUST(Ticks == Before + 1); /* the host's requests still time out */
    OnException();
}

void MdmControlCancel(MDM_CONTROL *C) { Step('c'); C->Stopping = 1; }
const MDM_DIAG *MdmControlDiag(MDM_CONTROL *C) { return &C->Diag; }
NTSTATUS MdmControlStop(MDM_CONTROL *C)
{
    MUST(C->Stopping && !Queued && !TimerOn && (!Thread || Ended));
    Step('p');
    C->NeedsPowerOff = !NT_SUCCESS(PowerResult);
    return PowerResult;
}
NTSTATUS MdmControlResetData(MDM_CONTROL *C)
{
    MUST(C == &Model.Control && !Model.Data.Armed);
    Step('r');
    return ResetResult;
}
NTSTATUS MdmControlRelease(MDM_CONTROL *C) { (void)C; return STATUS_SUCCESS; }
BOOLEAN MdmControlInterrupt(MDM_CONTROL *C, unsigned Line)
{
    MUST(C == &Model.Control && Line != 2 && Line < 4);
    return TRUE;
}

NTSTATUS MdmDataPrepare(MDM_DATA *Data, PDEVICE_OBJECT Pdo)
{
    MUST(Pdo == PDO && Data->Control == &Model.Control);
    MUST(Data->Registers[0] == (PVOID)0x10014000 && Data->Registers[3] == (PVOID)0x1022e000);
    return STATUS_SUCCESS;
}
int MdmDataStart(MDM_DATA *Data) { MUST(OnThread && !Data->Armed); Data->Armed = TRUE; return 0; }
NTSTATUS MdmDataStop(MDM_DATA *Data)
{
    MUST(!Queued && (!Thread || Ended));
    Step('d');
    if (NT_SUCCESS(DataResult))
        Data->Armed = FALSE;
    return DataResult;
}
void MdmDataRelease(MDM_DATA *Data) { MUST(!Data->Armed); }
BOOLEAN MdmDataInterrupt(MDM_DATA *Data) { MUST(Data == &Model.Data); return TRUE; }
ULONG MdmDataService(MDM_DATA *Data, BOOLEAN *Tx)
{
    MUST(!OnThread && Data->Armed && Model.Active);
    ++DataPasses;
    *Tx = FALSE;
    return 0;
}
void MdmDataGetSnapshot(MDM_DATA *Data, MDM_DATA_SNAPSHOT *Snapshot)
{
    (void)Data;
    RtlZeroMemory(Snapshot, sizeof(*Snapshot));
}

void MbimCoreInitialize(MBIM_CORE *Core, const MBIM_CORE_CONFIG *Config, const MBIM_CORE_IO *Io)
{
    MUST((Core == &Model.Mbim || Core == &Model.Second) && Config->RadioOff && Io->Context == &Model);
}
void MbimCoreSetModemState(MBIM_CORE *Core, MBIM_CORE_MODEM_STATE State, uint64_t Now)
{
    (void)Core; (void)Now;
    MUST(Locked);
    if (Core == &Model.Second) return;
    Modem = State;
    if (State == MbimModemReady)
        OnReady();
}
void MbimCoreTick(MBIM_CORE *Core, uint64_t Now)
{
    (void)Core; (void)Now;
    MUST(Locked && Modem != MbimModemOff);
    if (Core != &Model.Second) ++Ticks;
}
uint64_t MbimCoreNextDeadline(const MBIM_CORE *Core)
{
    if (Core == &Model.Second) return UINT64_MAX;
    MUST(Core == &Model.Mbim && Locked);
    return DueAt;
}
void MbimCoreGetSnapshot(const MBIM_CORE *Core, MBIM_CORE_SNAPSHOT *Snapshot)
{
    (void)Core;
    MUST(Locked);
    *Snapshot = (MBIM_CORE_SNAPSHOT){.ModemState = Modem, .RadioWanted = 1};
}
MTK_CCIF_HIF_STATUS MtkCcifThermalUpdate(MTK_CCIF_HIF *Hif, const MTK_CCCI_CCIF_IO *Io, MTK_MD_COOLING *Cooling,
                                         uint32_t Reduction)
{
    (void)Hif; (void)Io; (void)Cooling; (void)Reduction;
    MUST(OnThread && Locked);
    return MtkCcifHifOk;
}

/* Reached only through adapters, requests and a failed layout, which this test
 * does not have. */
#define UNUSED(Type, Name, Arguments, Result) Type Name Arguments { MUST(FALSE); return Result; }
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-parameter"
void MbimLinesInitialize(MBIM_ROUTES *R, MBIM_CORE *A, MBIM_CORE *B, uint64_t Id)
{
    MUST(Id == 33 && A == &Model.Mbim && B == &Model.Second);
    R->Lines[0] = A; R->Lines[1] = B;
}
void MbimLinesUpdate(MBIM_ROUTES *R, uint64_t Now) { MUST(Locked && R == &Model.Routes); }
void SimMuxStart(SIM_MUX *M, uint64_t Now) { MUST(Locked && M->Context == &Model && M->Write && M->Urc); }
void SimMuxTick(SIM_MUX *M, uint64_t Now) { MUST(Locked); }
uint64_t SimMuxDeadline(const SIM_MUX *M) { return UINT64_MAX; }
unsigned SimMuxSlots(const SIM_MUX *M) { return 1; }
bool SimMuxFailed(const SIM_MUX *M) { return false; }
UNUSED(bool, SimMuxWrite, (SIM_MUX *M, unsigned S, const uint8_t *B, size_t N), false)
UNUSED(void, SimMuxFeed, (SIM_MUX *M, const uint8_t *B, size_t N, uint64_t Now), )
UNUSED(void, MbimLineUrc, (MBIM_CORE *C,const uint8_t *B,size_t N,uint64_t Now), )
void MbimLinesStatus(const MBIM_ROUTES *R, SIM_STATUS *S)
{
    MUST(Locked && R == &Model.Routes);
    *S = (SIM_STATUS){.Version=SIM_IO_VERSION,.Flags=SIM_DUAL};
    S->Lines[1].Generation = R->Lines[1]->LineGeneration;
}
bool MbimLineCall(MBIM_ROUTES *R, const SIM_CALL *Call, uint64_t Now)
{
    MUST(Locked && R == &Model.Routes && Call->Target.Slot == 1 && Now == NowMs());
    return Call->Request.Action == MDM_PHONE_ACTION_ANSWER;
}
bool MbimLinesSelect(MBIM_ROUTES *R, SIM_TARGET T, uint64_t Now)
{
    MUST(Locked && R == &Model.Routes && T.Slot == 1 && T.Generation == 9);
    return true;
}
bool MbimLineSms(MBIM_CORE *C, uint32_t Owner, const SIM_SMS_REQUEST *I, SIM_SMS_REPLY *Reply, uint64_t Now)
{
    MUST(Locked && C == &Model.Second && I->Target.Slot == 1 && Owner == 21 &&
         (const void *)I != (void *)Reply && I->Action == SIM_SMS_ALL);
    *Reply = (SIM_SMS_REPLY){.Ticket = 5, .State = SIM_SMS_WAITING};
    return true;
}
UNUSED(VOICE_WRITE, MdmControlVoiceSend, (void *Context, uint8_t *Frame, uint32_t Bytes), VoiceIoFailed)
UNUSED(bool, MdmControlSendAt, (MDM_CONTROL *C, const uint8_t *Data, size_t Length), false)
UNUSED(void, MdmDataSetInterface, (MDM_DATA *Data, ULONG Session, ULONG Interface), )
UNUSED(void, MdmDataSetSession, (MDM_DATA *Data, ULONG Session, BOOLEAN Connected), )
UNUSED(MBIM_CORE_RESULT, MbimCoreSubmitFragment, (MBIM_CORE *Core, const void *Data, size_t Length, uint64_t Now), 0)
UNUSED(MBIM_CORE_RESULT, MbimCoreFetchResponse, (MBIM_CORE *Core, void *Buffer, size_t Capacity, size_t *Length,
                                                 bool *More), 0)
UNUSED(void, MbimCoreAtReceive, (MBIM_CORE *Core, const void *Data, size_t Length, uint64_t Now), )
UNUSED(uint32_t, MtkMdSmemDescribe, (const MTK_MD_SMEM_LAYOUT *Layout, uint8_t *Out, uint32_t Capacity), 0)
#pragma clang diagnostic pop

/* ---- Scenarios ---------------------------------------------------------- */

static BOOLEAN TxRoom;
static unsigned Sent;
BOOLEAN MdmDataSend(MDM_DATA *Data, ULONG Session, const uint8_t *Packet, ULONG Bytes)
{
    MUST(Data == &Model.Data && Session == 1 && Bytes == 20);
    MUST(Packet[0] == 0x45 && Packet[9] == 17 && Packet[19] == 0xab);
    if (!TxRoom)
        return FALSE;
    ++Sent;
    return TRUE;
}

/* Use the WDK ring accessors and the production TxAdvance callback. For a
 * packet marked Ignore, the fragment fields are not supplied by NetAdapterCx.
 * A stale value must never return fragments belonging to the next packet. */
static int TxPackets(void)
{
    enum { Count = 4 };
    static union { NET_RING Ring; UCHAR Storage[sizeof(NET_RING) + Count * sizeof(NET_PACKET)]; } P;
    static union { NET_RING Ring; UCHAR Storage[sizeof(NET_RING) + Count * sizeof(NET_FRAGMENT)]; } F;
    static MDM_QUEUE Queue;
    MDM_ADAPTER Adapter = {&Model, 1};
    NET_RING_COLLECTION Rings = {0};
    NET_RING *Packets = Rings.Rings[NetRingTypePacket] = &P.Ring;
    NET_RING *Fragments = Rings.Rings[NetRingTypeFragment] = &F.Ring;
    Packets->ElementStride = sizeof(NET_PACKET);
    Fragments->ElementStride = sizeof(NET_FRAGMENT);
    Packets->NumberOfElements = Fragments->NumberOfElements = Count;
    Packets->ElementIndexMask = Fragments->ElementIndexMask = Count - 1;
    Packets->BeginIndex = Packets->NextIndex = 3;
    Packets->EndIndex = 1;
    Fragments->BeginIndex = Fragments->NextIndex = 3;
    Fragments->EndIndex = 1;
    NET_PACKET *Ignored = NetRingGetPacketAtIndex(Packets, 3);
    Ignored->Ignore = 1;
    Ignored->FragmentIndex = 0;
    Ignored->FragmentCount = 1;
    NET_PACKET *Ip = NetRingGetPacketAtIndex(Packets, 0);
    Ip->FragmentIndex = 3;
    Ip->FragmentCount = 2;
    uint8_t First[12] = {0, 0, 0x45, 0, 0, 20, 0, 0, 0, 0, 64, 17};
    uint8_t Second[10] = {0};
    Second[9] = 0xab;
    NET_FRAGMENT_VIRTUAL_ADDRESS Va[Count] = {0};
    Va[3].VirtualAddress = First;
    Va[0].VirtualAddress = Second;
    NET_FRAGMENT *Part = NetRingGetFragmentAtIndex(Fragments, 3);
    Part->Offset = 2;
    Part->Capacity = sizeof(First);
    Part->ValidLength = 10;
    Part = NetRingGetFragmentAtIndex(Fragments, 0);
    Part->Capacity = Part->ValidLength = sizeof(Second);
    Queue.Adapter = &Adapter;
    Queue.Rings = &Rings;
    Queue.VirtualAddress.Enabled = TRUE;
    Queue.VirtualAddress.Reserved[0] = Va;
    Queue.VirtualAddress.Reserved[1] = (PVOID)(ULONG_PTR)sizeof(Va[0]);
    TestQueueContext = &Queue;
    TxRoom = FALSE;
    TxAdvance(TEST_PACKET_QUEUE);
    CHECK(!Sent && Packets->BeginIndex == 0 && Packets->NextIndex == 0);
    CHECK(Fragments->BeginIndex == 3 && Fragments->NextIndex == 3);
    /* No timer/artificial completion for a quiet TX queue. The modem
     * read index can advance just before the framework arms the queue. */
    NotifyQueues(&Model, 0, TRUE);
    TxNotify(TEST_PACKET_QUEUE, TRUE);
    CHECK(TxNotices == 1 && !Model.TxArmed[1]);
    TxNotify(TEST_PACKET_QUEUE, TRUE);
    NotifyQueues(&Model, 0, FALSE);
    CHECK(TxNotices == 1 && Model.TxArmed[1]);
    TxNotify(TEST_PACKET_QUEUE, FALSE);
    TxRoom = TRUE;
    TxAdvance(TEST_PACKET_QUEUE);
    CHECK(Sent == 1 && Packets->NextIndex == 1 && Packets->BeginIndex == 1);
    CHECK(Fragments->BeginIndex == 1 && Fragments->NextIndex == 1);
    Ignored = NetRingGetPacketAtIndex(Packets, 1);
    Ignored->Ignore = 1;
    Ignored->FragmentIndex = 2;
    Ignored->FragmentCount = 1;
    Packets->EndIndex = 2;
    TxAdvance(TEST_PACKET_QUEUE);
    CHECK(Sent == 1 && Packets->NextIndex == 2 && Packets->BeginIndex == 2);
    CHECK(Fragments->BeginIndex == 1 && Fragments->NextIndex == 1);
    /* Bounds checks apply to both Wi-Fi MPDUs and cellular datagrams. */
    CHECK(!T70CopyTxPacket(Ignored, Fragments, NULL, NULL, 0));
    CHECK(!T70CopyTxPacket(Ip, Fragments, &Queue.VirtualAddress, Queue.TxFrame, 19));
    Part->Capacity = 9;
    CHECK(!T70CopyTxPacket(Ip, Fragments, &Queue.VirtualAddress, Queue.TxFrame, sizeof(Queue.TxFrame)));
    Part->Capacity = 10;
    Part->Offset = 11;
    CHECK(!T70CopyTxPacket(Ip, Fragments, &Queue.VirtualAddress, Queue.TxFrame, sizeof(Queue.TxFrame)));
    TestQueueContext = NULL;
    return Broken;
}

static const UCHAR *RxData;
static ULONG RxBytes;
ULONG MdmDataReceive(MDM_DATA *Data, ULONG Session, uint8_t *Packet, ULONG Capacity)
{
    MUST(Data == &Model.Data && Session == 1);
    if (!RxData || RxBytes > Capacity)
        return 0;
    RtlCopyMemory(Packet, RxData, RxBytes);
    RxData = NULL;
    return RxBytes;
}

/* The framework parses headers itself for raw IPv4 and IPv6. The layout
 * passed by the real RX callback must leave layer 3 and layer 4 unspecified. */
static int RxPackets(void)
{
    enum { Count = 2 };
    static union { NET_RING Ring; UCHAR Storage[sizeof(NET_RING) + Count * sizeof(NET_PACKET)]; } P;
    static union { NET_RING Ring; UCHAR Storage[sizeof(NET_RING) + Count * sizeof(NET_FRAGMENT)]; } F;
    static MDM_QUEUE Queue;
    static const UCHAR Ipv4[28] = {0x45, 0, 0, 28, [8] = 64, [9] = 17, [25] = 8};
    static const UCHAR Ipv6[40] = {0x60, [6] = 59, [7] = 64};
    const struct {const UCHAR *Data; ULONG Bytes;} Ip[] = {{Ipv4, sizeof(Ipv4)}, {Ipv6, sizeof(Ipv6)}};
    MDM_ADAPTER Adapter = {&Model, 1};
    NET_RING_COLLECTION Rings = {0};
    NET_RING *Packets = Rings.Rings[NetRingTypePacket] = &P.Ring;
    NET_RING *Fragments = Rings.Rings[NetRingTypeFragment] = &F.Ring;
    Packets->ElementStride = sizeof(NET_PACKET);
    Fragments->ElementStride = sizeof(NET_FRAGMENT);
    Packets->NumberOfElements = Fragments->NumberOfElements = Count;
    Packets->ElementIndexMask = Fragments->ElementIndexMask = Count - 1;
    UCHAR Buffer[64] = {0};
    NET_FRAGMENT_VIRTUAL_ADDRESS Va[Count] = {0};
    Queue.Adapter = &Adapter;
    Queue.Rings = &Rings;
    Queue.VirtualAddress.Enabled = TRUE;
    Queue.VirtualAddress.Reserved[0] = Va;
    Queue.VirtualAddress.Reserved[1] = (PVOID)(ULONG_PTR)sizeof(Va[0]);
    TestQueueContext = &Queue;
    for (ULONG Index = 0; Index < RTL_NUMBER_OF(Ip); ++Index) {
        Packets->BeginIndex = Fragments->BeginIndex = Index;
        Packets->EndIndex = Fragments->EndIndex = NetRingIncrementIndex(Packets, Index);
        Va[Index].VirtualAddress = Buffer;
        NET_FRAGMENT *Fragment = NetRingGetFragmentAtIndex(Fragments, Index);
        Fragment->Capacity = sizeof(Buffer);
        Fragment->Offset = 3;
        NET_PACKET *Packet = NetRingGetPacketAtIndex(Packets, Index);
        RtlFillMemory(Packet, sizeof(*Packet), 0xff);
        RxData = Ip[Index].Data;
        RxBytes = Ip[Index].Bytes;
        RxAdvance(TEST_PACKET_QUEUE);
        CHECK(!RxData && Packets->BeginIndex == Packets->EndIndex && Fragments->BeginIndex == Fragments->EndIndex);
        CHECK(!Packet->Ignore && Packet->FragmentIndex == Index && Packet->FragmentCount == 1);
        CHECK(!Fragment->Offset && Fragment->ValidLength == RxBytes && !memcmp(Buffer, Ip[Index].Data, RxBytes));
        CHECK(Packet->Layout.Layer2Type == NetPacketLayer2TypeNull && !Packet->Layout.Layer2HeaderLength);
        CHECK(Packet->Layout.Layer3Type == NetPacketLayer3TypeUnspecified && !Packet->Layout.Layer3HeaderLength);
        CHECK(Packet->Layout.Layer4Type == NetPacketLayer4TypeUnspecified && !Packet->Layout.Layer4HeaderLength);
    }
    TestQueueContext = NULL;
    return Broken;
}

static NTSTATUS Enter(void) { return Pnp.EvtDeviceD0EntryPostInterruptsEnabled(DEVICE, WdfPowerDeviceD3); }
static NTSTATUS Exit(void) { return Pnp.EvtDeviceD0ExitPreInterruptsDisabled(DEVICE, WdfPowerDeviceD3); }

static int Load(void)
{
    static const ULONGLONG Memory[] = {0x10209000, 0x1020a000, 0x10014000, 0x1022d000, 0x1022c000, 0x1022e000,
                                       0x0d0cf000, MTK_CCCI_MEMORY_HANDOFF_ADDRESS, MTK_CCCI_RUNTIME_ADDRESS};
    static const ULONG Vector[] = {258, 259, 273, 142};
    for (unsigned I = 0; I < RTL_NUMBER_OF(Memory); ++I) {
        Resources[I].Type = CmResourceTypeMemory;
        Resources[I].u.Memory.Start.QuadPart = (LONGLONG)Memory[I];
        Resources[I].u.Memory.Length = I < 7 ? 0x1000 : 0x40;
    }
    for (unsigned I = 0; I < RTL_NUMBER_OF(Vector); ++I) {
        Resources[9 + I].Type = CmResourceTypeInterrupt;
        Resources[9 + I].Flags = I == 3 ? CM_RESOURCE_INTERRUPT_LATCHED : 0;
        Resources[9 + I].u.Interrupt.Vector = Vector[I];
    }
    CHECK(NT_SUCCESS(DriverEntry(NULL, NULL)) && NT_SUCCESS(Add(NULL, NULL)));
    CHECK(S0IdleAssigned && Work && DiagWork && Tick);
    CHECK(NT_SUCCESS(Pnp.EvtDevicePrepareHardware(DEVICE, NULL, NULL)));
    CHECK(Mapped == 9 && Lines == 4 && References == 1);
    return Broken;
}

void MbimCorePhoneStatus(const MBIM_CORE *Core, MDM_PHONE_STATUS *Status)
{
    MUST((Core == &Model.Mbim || Core == &Model.Second) && Locked);
    *Status = (MDM_PHONE_STATUS){.Version = 1, .Sequence = 17, .State = 1, .SmsEvents = 6};
}
bool MbimCorePhoneRequest(MBIM_CORE *Core, const MDM_PHONE_REQUEST *Request, uint64_t Now)
{
    MUST(Core == &Model.Mbim && Locked && Now == NowMs());
    if (Request->Action != 2) return false;
    ++Accepted;
    return true;
}

static int PhoneRequests(void)
{
    IRP Irp = {0};
    IO_STACK_LOCATION Stack[2] = {0};
    MDM_PHONE_STATUS Snapshot = {0};
    MDM_PHONE_REQUEST Request = {.Version = 1, .Action = 2, .Sequence = 17};
    unsigned Before = Wakes;
    CHECK(PhoneRegistered && DispatchPhone);
    Irp.Tail.Overlay.CurrentStackLocation = Stack;
    Irp.Tail.Overlay.Thread = (PETHREAD)KEY;
    Irp.CurrentLocation = 1;
    Irp.RequestorMode = UserMode;
    Stack->MajorFunction = IRP_MJ_DEVICE_CONTROL;
    CHECK(DispatchPhone(DEVICE, &Irp) == STATUS_NOT_SUPPORTED && PassedThrough == 1 && !Completed);
    Irp.Tail.Overlay.CurrentStackLocation = Stack;
    Irp.CurrentLocation = 1;
    Irp.AssociatedIrp.SystemBuffer = &Snapshot;
    Stack->Parameters.DeviceIoControl.IoControlCode = IOCTL_MDM_PHONE_STATUS;
    Stack->Parameters.DeviceIoControl.OutputBufferLength = sizeof(Snapshot);
    CHECK(DispatchPhone(DEVICE, &Irp) == STATUS_ACCESS_DENIED);
    IsAdmin = IsRestricted = TRUE;
    CHECK(DispatchPhone(DEVICE, &Irp) == STATUS_ACCESS_DENIED);
    IsRestricted = FALSE;
    IsImpersonating = TRUE;
    CHECK(DispatchPhone(DEVICE, &Irp) == STATUS_ACCESS_DENIED);
    IsImpersonating = FALSE;
    CHECK(DispatchPhone(DEVICE, &Irp) == STATUS_DEVICE_NOT_READY && !Irp.IoStatus.Information);
    Model.Active = Model.Ready = 1;
    CHECK(DispatchPhone(DEVICE, &Irp) == STATUS_SUCCESS && Irp.IoStatus.Information == sizeof(Snapshot));
    CHECK(Snapshot.Sequence == 17 && Snapshot.SmsEvents == 6 && !Snapshot.Number[0] && Wakes == Before);
    Stack->Parameters.DeviceIoControl.IoControlCode = IOCTL_MDM_PHONE_REQUEST;
    CHECK(DispatchPhone(DEVICE, &Irp) == STATUS_INFO_LENGTH_MISMATCH && !Irp.IoStatus.Information);
    Stack->Parameters.DeviceIoControl.InputBufferLength = sizeof(Request);
    Stack->Parameters.DeviceIoControl.OutputBufferLength = 0;
    Irp.AssociatedIrp.SystemBuffer = &Request;
    Request.Version = 2;
    CHECK(DispatchPhone(DEVICE, &Irp) == STATUS_REVISION_MISMATCH);
    Request.Version = 1;
    --Request.Sequence;
    CHECK(DispatchPhone(DEVICE, &Irp) == STATUS_RETRY);
    ++Request.Sequence;
    Request.Action = 99;
    CHECK(DispatchPhone(DEVICE, &Irp) == STATUS_INVALID_DEVICE_STATE);
    Request.Action = 2;
    CHECK(!Accepted && Wakes == Before);
    CHECK(DispatchPhone(DEVICE, &Irp) == STATUS_SUCCESS && Wakes == Before + 1 && Accepted == 1);
    Model.Control.Stopping = 1;
    CHECK(DispatchPhone(DEVICE, &Irp) == STATUS_DEVICE_NOT_READY && Accepted == 1);
    Model.Active = Model.Ready = Model.Control.Stopping = 0;
    CHECK(Completed == 11 && !Captured && !Irp.IoStatus.Information && !Locked);
    union { VOICE_REQUEST In; VOICE_REPLY Out; } Voice;
    Irp.AssociatedIrp.SystemBuffer = &Voice;
    Stack->Parameters.DeviceIoControl.IoControlCode = IOCTL_MDM_VOICE;
    Stack->Parameters.DeviceIoControl.InputBufferLength = sizeof(Voice.In);
    Stack->Parameters.DeviceIoControl.OutputBufferLength = sizeof(Voice.Out);
    Model.Active = Model.Ready = 1;
    Voice.In = (VOICE_REQUEST){VOICE_VERSION, VOICE_BEGIN, 17, VOICE_WIRED, 0};
    CHECK(DispatchPhone(DEVICE, &Irp) == STATUS_INVALID_DEVICE_STATE);
    Model.Mbim.CallId = 1;
    Model.Mbim.CallEpoch = 3;
    Model.Mbim.VoiceValidUntil = NowMs() + 10000;
    Model.Mbim.SwRadioOn = Model.Mbim.DesiredRadioOn = TRUE;
    Model.Mbim.Phone.State = MDM_PHONE_STATE_ACTIVE;
    IsAdmin = FALSE;
    CHECK(DispatchPhone(DEVICE, &Irp) == STATUS_ACCESS_DENIED);
    IsAdmin = TRUE;
    CHECK(DispatchPhone(DEVICE, &Irp) == STATUS_SUCCESS && Voice.Out.Phase == VOICE_STARTING);
    CHECK(Voice.Out.Lease && !Voice.Out.Rate && Irp.IoStatus.Information == sizeof(Voice.Out));
    Voice.In = (VOICE_REQUEST){VOICE_VERSION, VOICE_KEEP, 0, VOICE_WIRED, Voice.Out.Lease};
    Model.Mbim.CallEpoch++;
    CHECK(DispatchPhone(DEVICE, &Irp) == STATUS_SUCCESS && Voice.Out.Failure == VOICE_LOST_CALL);
    RtlZeroMemory(&Model.Mbim, sizeof(Model.Mbim));
    Model.Routes.Available = SIM_COUNT;
    Model.Second.LineGeneration = 9;
    union { SIM_STATUS State; SIM_TARGET Target; SIM_CALL Call; SIM_VOICE Audio;
            VOICE_REPLY Result; SIM_SMS_REQUEST Sms; SIM_SMS_REPLY Reply; } Lines;
    Irp.AssociatedIrp.SystemBuffer = &Lines;
    Stack->Parameters.DeviceIoControl.IoControlCode = IOCTL_MDM_SIM_STATUS;
    Stack->Parameters.DeviceIoControl.InputBufferLength = 0;
    Stack->Parameters.DeviceIoControl.OutputBufferLength = sizeof(SIM_STATUS);
    CHECK(DispatchPhone(DEVICE, &Irp) == STATUS_SUCCESS && Irp.IoStatus.Information == sizeof(SIM_STATUS));
    CHECK(Lines.State.Flags == SIM_DUAL && Lines.State.Lines[1].Generation == 9);
    Stack->Parameters.DeviceIoControl.IoControlCode = IOCTL_MDM_SIM_DATA;
    Stack->Parameters.DeviceIoControl.InputBufferLength = sizeof(SIM_TARGET);
    Stack->Parameters.DeviceIoControl.OutputBufferLength = 0;
    Lines.Target = (SIM_TARGET){1, 8};
    CHECK(DispatchPhone(DEVICE, &Irp) == STATUS_RETRY);
    Lines.Target = (SIM_TARGET){1, 9};
    Model.SessionMask = 1;
    CHECK(DispatchPhone(DEVICE, &Irp) == STATUS_INVALID_DEVICE_STATE);
    Model.SessionMask = 0;
    CHECK(DispatchPhone(DEVICE, &Irp) == STATUS_SUCCESS);
    Stack->Parameters.DeviceIoControl.IoControlCode = IOCTL_MDM_SIM_CALL;
    Stack->Parameters.DeviceIoControl.InputBufferLength = sizeof(SIM_CALL);
    Lines.Call = (SIM_CALL){{1,9},{1,MDM_PHONE_ACTION_ANSWER,17,{0}}};
    CHECK(DispatchPhone(DEVICE, &Irp) == STATUS_SUCCESS);
    Stack->Parameters.DeviceIoControl.IoControlCode = IOCTL_MDM_SIM_SMS;
    Stack->Parameters.DeviceIoControl.InputBufferLength = sizeof(SIM_SMS_REQUEST);
    Stack->Parameters.DeviceIoControl.OutputBufferLength = sizeof(SIM_SMS_REPLY);
    Lines.Sms = (SIM_SMS_REQUEST){.Target={1,9},.Action=SIM_SMS_ALL};
    CHECK(DispatchPhone(DEVICE, &Irp) == STATUS_SUCCESS && Lines.Reply.Ticket == 5 &&
          Irp.IoStatus.Information == sizeof(SIM_SMS_REPLY));
    Stack->Parameters.DeviceIoControl.IoControlCode = IOCTL_MDM_SIM_VOICE;
    Stack->Parameters.DeviceIoControl.InputBufferLength = sizeof(SIM_VOICE);
    Stack->Parameters.DeviceIoControl.OutputBufferLength = sizeof(VOICE_REPLY);
    Lines.Audio = (SIM_VOICE){{1,9},{VOICE_VERSION,VOICE_BEGIN,17,VOICE_WIRED,0}};
    Model.Second.CallId = 1;
    Model.Second.CallEpoch = 1;
    Model.Second.VoiceValidUntil = NowMs() + 5000;
    Model.Second.SwRadioOn = Model.Second.DesiredRadioOn = true;
    Model.Second.Phone.State = MDM_PHONE_STATE_ACTIVE;
    CHECK(DispatchPhone(DEVICE, &Irp) == STATUS_SUCCESS && Lines.Result.Phase == VOICE_STARTING &&
          Model.VoiceSlot == 1);
    Lines.Audio = (SIM_VOICE){{0,0},{VOICE_VERSION,VOICE_KEEP,0,VOICE_WIRED,Lines.Result.Lease}};
    CHECK(DispatchPhone(DEVICE, &Irp) == STATUS_INVALID_DEVICE_STATE);
    RtlZeroMemory(&Model.Second, sizeof(Model.Second));
    Model.Routes.Available = Model.VoiceSlot = 0;
    MdmVoiceReset(&Model.Control.Voice);
    Model.Active = Model.Ready = 0;
    return Broken;
}

/* All interrupts: only the DPMAIF's goes to the work item. */
static void Interrupts(void)
{
    for (unsigned Slot = 0; Slot < 4; ++Slot) {
        const unsigned Before = Wakes;
        const BOOLEAN BeforeQueue = Queued;
        Dpc = FALSE;
        MUST(Irq[Slot].Isr(LINE(Slot), 0) && Dpc);
        Irq[Slot].Dpc(LINE(Slot), DEVICE);
        MUST(Queued == (BeforeQueue || Slot == 2) && Wakes == Before + (Slot != 2));
    }
}

static void Steady(void)
{
    MUST(Model.Ready && Modem == MbimModemReady);
    if (Waits == 2)
        Interrupts();
    Elsewhere();
    if (Waits == 5)
        StopBegins();
}

static int Normal(void)
{
    CHECK(NT_SUCCESS(Enter()) && Saw("TS") && Modem == MbimModemBooting && !Starts);
    Elsewhere();
    CHECK(Ticks == 1 && !DataPasses);
    (void)Saw("");
    Waits = 0;
    OnWait = Steady;
    RunThread();
    CHECK(Starts == 1 && Services == 5 && Waits == 5 && Recorded(L"MtkMdmStage") == MdmDiagStageReady);
    CHECK(!Recorded(L"MtkMdmRadioOff") && Recorded(L"MtkMdmMbimDiag") == sizeof(MBIM_CORE_SNAPSHOT));
    /* A level line is served until the block is off, without a DPC. */
    Dpc = FALSE;
    CHECK(Irq[0].Isr(LINE(0), 0) && Irq[2].Isr(LINE(2), 0) && !Dpc && Saw("gc"));
    CHECK(NT_SUCCESS(Exit()) && Saw("ctfjzwgdpfrg") && Modem == MbimModemOff && !Model.Ready && !Model.Thread);
    CHECK(!Recorded(L"MtkMdmPowerStopStatus") && !Recorded(L"MtkMdmDpmaifCleanupFinalArmedState"));
    return Broken;
}

/* Slow registry I/O must not delay the first or subsequent CCIF service pass. */
static int DeferredDiagnostics(void)
{
    const unsigned WritesBefore = RegistryWrites;
    HoldDiagnostics = TRUE;
    Waits = Services = 0;
    FaultAt = 0;
    OnWait = Steady;
    CHECK(NT_SUCCESS(Enter()));
    RunThread();
    OnWait = Nothing;
    CHECK(Services == 5 && RegistryWrites == WritesBefore && DiagQueued);
    HoldDiagnostics = FALSE;
    Elsewhere();
    CHECK(!DiagQueued && RegistryWrites > WritesBefore);
    CHECK(Recorded(L"MtkMdmStage") == MdmDiagStageReady);
    CHECK(Recorded(L"MtkMdmMbimDiag") == sizeof(MBIM_CORE_SNAPSHOT));
    CHECK(NT_SUCCESS(Exit()));
    (void)Saw("");
    return Broken;
}

/* No user traffic for a minute. Both interrupt paths are still live,
 * without periodic Control.Wake timeouts or polling the receive ring. */
static void WhileConnected(void)
{
    MUST(Model.RadioHeld && Model.Ready && !TimerOn && !Queued);
    if (Waits == 1) {
        const unsigned Before = DataPasses, BeforeTicks = Ticks;
        Clock += 60000ULL * 10000;
        Elsewhere();
        MUST(DataPasses == Before && Ticks == BeforeTicks);
        Interrupts();
        Elsewhere();
        MUST(DataPasses == Before + 1 && Model.Ready && Modem == MbimModemReady);
        /* A real outstanding UL descriptor re-arms one timer. Clearing
         * the last one lets the timer expire with no further service. */
        Model.Data.Ul[0].Write = 2;
        ArmServiceAt(&Model, NowMs() + 5000);
        ArmServiceTimer(&Model);
        MUST(TimerOn && Model.ServiceDueMs == NowMs() + MDM_POLL_MS);
        ArmServiceAt(&Model, NowMs() + 1000);
        MUST(Model.ServiceDueMs == NowMs() + MDM_POLL_MS);
        Elsewhere();
        MUST(TimerOn);
        Model.Data.Ul[0].Release = 2;
        Elsewhere();
        MUST(!TimerOn && !Model.ServiceDueMs);
        const unsigned BeforeWake = Wakes;
        CoolingChanged(&Model, 60);
        MUST(Wakes == BeforeWake + 1 && Model.CoolingReduction == 40);
        DueAt = NowMs() + 120;
    } else {
        MUST(Waits == 2 && NowMs() == DueAt);
        DueAt = UINT64_MAX;
        StopBegins();
    }
}

static int ConnectedIdle(void)
{
    const unsigned Before = Starts;
    Model.Mbim.DesiredRadioOn = true;
    RefStatus = STATUS_PENDING; /* nonblocking, release it just once */
    CHECK(NT_SUCCESS(Enter()) && Model.RadioHeld && Holds == Releases + 1);
    Waits = Services = 0;
    OnWait = WhileConnected;
    RunThread();
    CHECK(Starts == Before + 1 && Waits == 2 && Services == 2 && Recorded(L"MtkMdmRadioHeld") == 1);
    CHECK(!TimerOn);
    Action = PowerActionHibernate;
    CHECK(NT_SUCCESS(Exit()) && Holds == Releases && !Model.RadioHeld && !Model.Data.Armed);
    CHECK(Recorded(L"MtkMdmLastPowerAction") == PowerActionHibernate);
    CHECK(Recorded(L"MtkMdmRadioHeld") == 0);
    CHECK(Recorded(L"MtkMdmLastDx") == WdfPowerDeviceD3);
    Action = PowerActionNone;
    OnWait = Nothing;
    (void)Saw("");
    RefStatus = STATUS_SUCCESS;
    CHECK(NT_SUCCESS(Enter()) && Model.RadioHeld);
    /* A user radio-off operation releases only after RF and sessions are down. */
    Locked = TRUE;
    Model.Mbim.DesiredRadioOn = false;
    Model.Mbim.SwRadioOn = true;
    UpdateRadioReference(&Model);
    CHECK(Model.RadioHeld);
    Model.Mbim.SwRadioOn = false;
    Model.SessionMask = 1;
    UpdateRadioReference(&Model);
    CHECK(Model.RadioHeld);
    Model.SessionMask = 0;
    UpdateRadioReference(&Model);
    CHECK(!Model.RadioHeld && Holds == Releases);
    RefStatus = STATUS_INVALID_DEVICE_STATE;
    Model.Mbim.DesiredRadioOn = true;
    UpdateRadioReference(&Model);
    CHECK(!Model.RadioHeld && Model.RadioHoldStatus == STATUS_INVALID_DEVICE_STATE);
    Model.Mbim.DesiredRadioOn = false;
    UpdateRadioReference(&Model);
    RefStatus = STATUS_SUCCESS;
    CHECK(Holds == Releases);
    /* Only a blocked reply or cooling retry warrants a timer. */
    CHECK(ControlDeadline(&Model, 123) == UINT64_MAX);
    Model.Control.Fs.Slots[0].ReplyBytes = 16;
    CHECK(ControlDeadline(&Model, 123) == 123 + MDM_POLL_MS);
    Model.Control.Fs.Slots[0].ReplyBytes = 0;
    Model.Control.RpcReplyBytes = 16;
    CHECK(ControlDeadline(&Model, 123) == 123 + MDM_POLL_MS);
    Model.Control.RpcReplyBytes = 0;
    Model.CoolingRetryMs = 222;
    CHECK(ControlDeadline(&Model, 123) == 222);
    Model.CoolingRetryMs = 0;
    Locked = FALSE;
    CHECK(NT_SUCCESS(Exit()));
    ArmServiceTimer(&Model);
    CHECK(!TimerOn && !Model.ServiceDueMs);
    (void)Saw("");
    return Broken;
}

/* The stop comes before the thread has run, then while it reports the modem ready. */
static int EarlyStop(void)
{
    CHECK(NT_SUCCESS(Enter()) && NT_SUCCESS(Exit()) && Saw("TSctfjzwgdpg") && Modem == MbimModemOff);
    CHECK(NT_SUCCESS(Enter()) && Saw("TS"));
    OnReady = StopBegins;
    RunThread();
    OnReady = Nothing;
    CHECK(Saw("c"));
    CHECK(NT_SUCCESS(Exit()) && Saw("ctfjzwgdpfrg") && !Model.Ready);
    return Broken;
}

static int FailedStart(void)
{
    StartResult = STATUS_DEVICE_HARDWARE_ERROR;
    CHECK(NT_SUCCESS(Enter()) && Saw("TS"));
    RunThread();
    CHECK(Saw("XgN") && Modem == MbimModemFailed && !Model.Ready);
    CHECK(Recorded(L"MtkMdmStage") == MdmDiagStageBootWaitHs2 && Recorded(L"MtkMdmExReason") == MtkMdEeException);
    CHECK(NT_SUCCESS(Exit()) && Saw("ctfjzwgdpfrg"));
    /* A missing handshake is recoverable through PnP. Complete the power
     * and DMA teardown before starting the next simulated device. */
    for (unsigned I = 0; I < 2; ++I) {
        StartBootResult = I ? MtkMdBootHs2Timeout : MtkMdBootHs1Timeout;
        CHECK(NT_SUCCESS(Enter()) && Saw("TS"));
        RunThread();
        CHECK(Saw("XgF") && Modem == MbimModemFailed && !Model.Ready);
        CHECK(Recorded(L"MtkMdmBootResult") == (ULONG)StartBootResult);
        CHECK(Recorded(L"MtkMdmStage") == (I ? MdmDiagStageBootWaitHs2 : MdmDiagStageBootWaitHs1));
        CHECK(NT_SUCCESS(Exit()) && Saw("ctfjzwgdpfrg") && !Model.Data.Armed);
    }
    /* A stop ends the exception flow; the device has not failed then. */
    CHECK(NT_SUCCESS(Enter()) && Saw("TS"));
    OnException = StopBegins;
    RunThread();
    OnException = Nothing;
    CHECK(Saw("Xgcg") && NT_SUCCESS(Exit()) && Saw("ctfjzwgdpfrg"));
    StartBootResult = MtkMdBootOk;
    StartResult = STATUS_SUCCESS;
    return Broken;
}

static void DataFails(void)
{
    (void)Saw("");
    Model.Data.FaultStep = 6;
    Model.Data.FaultDetail = 0x1234;
    Model.Data.Failed = 1;
}

static int Faults(void)
{
    CHECK(NT_SUCCESS(Enter()));
    OnWait = Nothing;
    Waits = Services = 0;
    /* A delayed READY write must finish before the fault becomes visible. */
    FaultAt = 3;
    HoldDiagnostics = TRUE;
    RunThread();
    CHECK(!DiagQueued);
    HoldDiagnostics = FALSE;
    FaultAt = 0;
    CHECK(Saw("XgF") && Services == 3 && Modem == MbimModemFailed && !Model.Ready);
    CHECK(Recorded(L"MtkMdmStage") == MdmDiagStageServiceFault);
    CHECK(Recorded(L"MtkMdmSubstep") == MdmDiagSubServiceControlFault);
    CHECK(Recorded(L"MtkMdmBootState") == MtkMdBootException && Recorded(L"MtkMdmExDataStep") == MAXULONGLONG);
    CHECK(NT_SUCCESS(Exit()) && Saw("ctfjzwgdpfrg"));

    CHECK(NT_SUCCESS(Enter()));
    OnWait = DataFails;
    Services = 0;
    RunThread();
    CHECK(Saw("gF") && Services == 1 && Modem == MbimModemFailed);
    CHECK(Recorded(L"MtkMdmStage") == MdmDiagStageServiceFault);
    CHECK(Recorded(L"MtkMdmSubstep") == MdmDiagSubServiceDataFailed);
    CHECK(Recorded(L"MtkMdmExDataStep") == 6 && Recorded(L"MtkMdmExDataDetail") == 0x1234);
    CHECK(NT_SUCCESS(Exit()) && Saw("ctfjzwgdpfrg"));
    return Broken;
}

/* What does not stop keeps its buffers, and the device does not start again. */
static int BadStops(void)
{
    OnWait = StopBegins;
    CHECK(NT_SUCCESS(Enter()));
    RunThread();
    DataResult = STATUS_DEVICE_HARDWARE_ERROR;
    CHECK(NT_SUCCESS(Exit()) && !Model.Data.Armed); /* the reset has stopped it */
    CHECK(NT_SUCCESS(Enter()));
    RunThread();
    ResetResult = STATUS_DEVICE_BUSY;
    CHECK(Exit() == STATUS_DEVICE_HARDWARE_ERROR && Model.Data.Armed);
    CHECK(Recorded(L"MtkMdmDataResetStatus") == (ULONG)STATUS_DEVICE_BUSY);
    CHECK(Recorded(L"MtkMdmDpmaifCleanupFinalArmedState") == 1);
    (void)Saw("");
    CHECK(Enter() == STATUS_DEVICE_HARDWARE_ERROR && Saw("g") && !Model.Active && !Model.Thread);
    CHECK(Recorded(L"MtkMdmStage") == MdmDiagStageStartDeviceBusy && Recorded(L"MtkMdmSubstep") == 1);
    DataResult = ResetResult = STATUS_SUCCESS;
    Model.Data.Armed = FALSE;
    CHECK(NT_SUCCESS(Enter()));
    RunThread();
    PowerResult = STATUS_IO_TIMEOUT;
    CHECK(Exit() == STATUS_IO_TIMEOUT && Recorded(L"MtkMdmPowerStopStatus") == (ULONG)STATUS_IO_TIMEOUT);
    CHECK(Enter() == STATUS_DEVICE_HARDWARE_ERROR && Recorded(L"MtkMdmSubstep") == 2);
    PowerResult = STATUS_SUCCESS;
    Model.Control.NeedsPowerOff = FALSE;
    (void)Saw("");
    return Broken;
}

static int NoThread(void)
{
    ThreadResult = STATUS_INSUFFICIENT_RESOURCES;
    Thread = NULL;
    Model.Mbim.DesiredRadioOn = true;
    CHECK(Enter() == STATUS_INSUFFICIENT_RESOURCES && Saw("") && !Model.Active && !TimerOn);
    CHECK(!Model.RadioHeld && Holds == Releases);
    CHECK(NT_SUCCESS(Exit()) && Saw("ctfwgdpg"));
    CHECK(NT_SUCCESS(Pnp.EvtDeviceReleaseHardware(DEVICE, NULL)));
    CHECK(!Mapped && !Lines && !References && !Model.Irqs[0] && !Model.PowerPdo);
    return Broken;
}

int TestMain(void)
{
    OnWait = OnReady = OnException = Nothing;
    Bind();
    RUN(Load());
    RUN(PhoneRequests());
    RUN(TxPackets());
    RUN(RxPackets());
    RUN(Normal());
    RUN(DeferredDiagnostics());
    RUN(ConnectedIdle());
    RUN(EarlyStop());
    RUN(FailedStart());
    RUN(Faults());
    RUN(BadStops());
    RUN(NoThread());
    return Broken;
}
