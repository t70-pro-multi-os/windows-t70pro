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
#define CHILD_PDO(Exec) ((WDFDEVICE)(ULONG_PTR)(11 + (Exec)))
#define CHILD_PDO_INIT ((PWDFDEVICE_INIT)14)
#define LINE(Slot) ((WDFINTERRUPT)(ULONG_PTR)(16 + (Slot)))

static MDM_DEVICE Model;
static MDM_EXEC_INTERFACE ChildPdoInterface[SIM_COUNT];
static unsigned ChildPdosCreated, ChildPdosAdded;
static BOOLEAN FileConfigAssigned;
static unsigned ClientResponses[SIM_COUNT], ClientHoldSyncs[SIM_COUNT], ClientLinks[SIM_COUNT], ClientNotifyCount[SIM_COUNT];
static BOOLEAN ClientLastLinkUp[SIM_COUNT];
static ULONG ClientLastRxMask[SIM_COUNT];
static BOOLEAN ClientLastTx[SIM_COUNT];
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
static unsigned RegistryWrites, PnpFailures, LocalStops;
static BOOLEAN CancelAtLocalStop;
static MBIM_CORE_MODEM_STATE Modem;
static MTK_MD_BOOT_RESULT StartBootResult;
static NTSTATUS ThreadResult, StartResult, DataResult, PowerResult, ResetResult;
static void (*OnWait)(void), (*OnReady)(void), (*OnException)(void), (*OnExecDrain)(void);
static struct { PCWSTR Name; ULONGLONG Value; } Registry[256];

static unsigned Holds, Releases;
static BOOLEAN S0IdleAssigned;
static NTSTATUS RefStatus;
static uint64_t DueAt = UINT64_MAX;
static POWER_ACTION Action;

static NTSTATUS AssignS0Idle(PVOID G, WDFDEVICE Device, PWDF_DEVICE_POWER_POLICY_IDLE_SETTINGS Settings)
{
    (void)G;
    MUST(Device == DEVICE && Settings &&
         Settings->IdleCaps == IdleCannotWakeFromS0 &&
         Settings->DxState == PowerDeviceD3 && Settings->IdleTimeout == 2000 &&
         Settings->UserControlOfIdleSettings == IdleDoNotAllowUserControl);
    S0IdleAssigned = TRUE;
    return STATUS_SUCCESS;
}

static NTSTATUS RefIdle(PVOID G, WDFDEVICE Device, BOOLEAN WaitForD0, PVOID Tag, LONG Line, PCCH File)
{
    (void)G; (void)Tag; (void)Line; (void)File;
    MUST(Locked && !WaitForD0 && Device == DEVICE && Model.Active);
    MUST(Holds == Releases);
    if (NT_SUCCESS(RefStatus)) ++Holds;
    return RefStatus;
}
static VOID UnrefIdle(PVOID G, WDFDEVICE Device, PVOID Tag, LONG Line, PCCH File)
{
    (void)G; (void)Tag; (void)Line; (void)File;
    MUST(Locked && Device == DEVICE);
    MUST(Holds == Releases + 1);
    ++Releases;
}
static POWER_ACTION PowerAction(PVOID G, WDFDEVICE Device)
{
    (void)G;
    MUST(Device == DEVICE);
    return Action;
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
    if (Event == &Model.Control.Wake)
        MUST(!Set && Type == SynchronizationEvent);
    else
        MUST(Set && Type == NotificationEvent);
}
static VOID ResetEventStub(PRKEVENT Event) { (void)Event; }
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
    MUST(!Boost && !Wait);
    if (Event == &Model.Control.Wake)
        ++Wakes;
    else
        MUST(Event == &Model.Execs[0].CallbacksDrained || Event == &Model.Execs[1].CallbacksDrained);
    return 0;
}

static NTSTATUS Wait(PVOID Object, KWAIT_REASON Reason, KPROCESSOR_MODE Mode, BOOLEAN Alertable,
                     PLARGE_INTEGER Timeout)
{
    (void)Reason; (void)Mode;
    if (Object == &Model.Execs[0].CallbacksDrained) {
        MUST(!OnThread && !Locked && !Alertable && !Timeout && !Model.Execs[0].Active && OnExecDrain);
        if (OnExecDrain) OnExecDrain();
        return STATUS_SUCCESS;
    }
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
static PFN_WDFDEVICE_WDM_IRP_PREPROCESS DispatchPhone, DispatchShutdown;
static BOOLEAN ShutdownRegistered;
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
    } else if (Major == IRP_MJ_SHUTDOWN) {
        MUST(!Minors && !Count);
        DispatchShutdown = Callback;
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
IMPORT(KeClearEvent, ResetEventStub);
IMPORT(KeInitializeSpinLock, ClearLock);
IMPORT(KeQuerySystemTimePrecise, SystemTime);
IMPORT(KeReleaseSpinLock, Lower);
IMPORT(KeSetEvent, SetWake);
IMPORT(KeWaitForSingleObject, Wait);
IMPORT(MmMapIoSpaceEx, Map);
IMPORT(MmUnmapIoSpace, Unmap);
IMPORT(ObfDereferenceObject, Dereference);
IMPORT(ObfReferenceObject, Reference);
static NTSTATUS RegisterDisplay(PDEVICE_OBJECT Object, LPCGUID Guid,
                                PPOWER_SETTING_CALLBACK Callback, PVOID Context, PVOID *Notify)
{
    MUST(!Object && Guid && Callback && Context == &Model);
    *Notify = KEY;
    return STATUS_SUCCESS;
}
static NTSTATUS UnregisterDisplay(PVOID Notify)
{
    MUST(Notify == KEY);
    return STATUS_SUCCESS;
}
static NTSTATUS RegisterShutdown(PDEVICE_OBJECT Device)
{
    MUST(Device == (PDEVICE_OBJECT)DEVICE && !ShutdownRegistered);
    ShutdownRegistered = TRUE;
    return STATUS_SUCCESS;
}
static VOID UnregisterShutdown(PDEVICE_OBJECT Device)
{
    MUST(Device == (PDEVICE_OBJECT)DEVICE && ShutdownRegistered);
    ShutdownRegistered = FALSE;
}
IMPORT(IoRegisterShutdownNotification, RegisterShutdown);
IMPORT(IoUnregisterShutdownNotification, UnregisterShutdown);
IMPORT(PoRegisterPowerSettingCallback, RegisterDisplay);
IMPORT(PoUnregisterPowerSettingCallback, UnregisterDisplay);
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
static VOID SetFileConfig(PVOID G, PWDFDEVICE_INIT Init, PWDF_FILEOBJECT_CONFIG Config,
                          PWDF_OBJECT_ATTRIBUTES Attr)
{
    (void)G; (void)Init; (void)Attr;
    MUST(Config && Config->EvtDeviceFileCreate && Config->AutoForwardCleanupClose == WdfFalse);
    FileConfigAssigned = TRUE;
}
static NTSTATUS DeviceCreate(PVOID G, PWDFDEVICE_INIT *Init, PWDF_OBJECT_ATTRIBUTES Attributes, WDFDEVICE *Device)
{
    (void)G;
    if (Init && *Init == CHILD_PDO_INIT) {
        MUST(!Attributes && ChildPdosCreated < SIM_COUNT);
        *Init = NULL;
        *Device = CHILD_PDO(ChildPdosCreated++);
        return STATUS_SUCCESS;
    }
    MUST(Attributes && Attributes->ContextTypeInfo->ContextSize == sizeof(Model));
    *Device = DEVICE;
    return STATUS_SUCCESS;
}
static PVOID FASTCALL ContextOf(PVOID G, WDFOBJECT Handle, PCWDF_OBJECT_CONTEXT_TYPE_INFO TypeInfo)
{
    (void)G;
    if (Handle == DEVICE)
        return TypeInfo->ContextSize == sizeof(Model) ? (PVOID)&Model : NULL;
    return (PVOID)&Irq[(ULONG_PTR)Handle - 16].Context;
}
static PWDFDEVICE_INIT PdoAlloc(PVOID G, WDFDEVICE Parent)
{
    (void)G;
    MUST(Parent == DEVICE);
    return CHILD_PDO_INIT;
}
static VOID PdoLocale(PVOID G, PWDFDEVICE_INIT Init, LCID Locale)
{
    (void)G;
    MUST(Init == CHILD_PDO_INIT && Locale == 0x0409);
}
static VOID NoOpVoid(void) {}
static VOID CompleteReq(PVOID G, WDFREQUEST Req, NTSTATUS Status) { (void)G; (void)Req; MUST(NT_SUCCESS(Status)); }
static NTSTATUS AddQueryIf(PVOID G, WDFDEVICE Device, PWDF_QUERY_INTERFACE_CONFIG Config)
{
    (void)G;
    for (unsigned I = 0; I < SIM_COUNT; ++I) {
        if (Device == CHILD_PDO(I)) {
            MUST(Config && Config->Interface && Config->Interface->Size == sizeof(MDM_EXEC_INTERFACE) &&
                 Config->Interface->Version == MDM_EXEC_INTERFACE_VERSION);
            RtlCopyMemory(&ChildPdoInterface[I], Config->Interface, sizeof(MDM_EXEC_INTERFACE));
            MUST(ChildPdoInterface[I].ExecIndex == I);
            return STATUS_SUCCESS;
        }
    }
    return STATUS_SUCCESS;
}
static NTSTATUS AddStaticChild(PVOID G, WDFDEVICE Parent, WDFDEVICE Child)
{
    (void)G;
    MUST(Parent == DEVICE && ChildPdosAdded < SIM_COUNT && Child == CHILD_PDO(ChildPdosAdded));
    ++ChildPdosAdded;
    return STATUS_SUCCESS;
}
static NTSTATUS OpenParameters(PVOID G, WDFDRIVER Driver, ACCESS_MASK Access,
                               PWDF_OBJECT_ATTRIBUTES Attributes, WDFKEY *KeyOut)
{
    (void)G; (void)Driver;
    MUST(Access == KEY_READ && Attributes == WDF_NO_OBJECT_ATTRIBUTES);
    *KeyOut = (WDFKEY)KEY;
    return STATUS_SUCCESS;
}
static NTSTATUS QueryRadio(PVOID G, WDFKEY Key, PCUNICODE_STRING Name, PULONG Value)
{
    (void)G; (void)Key;
    if (SameName(Name->Buffer, L"MtkMdmDataSlot")) { *Value = 0; return STATUS_SUCCESS; }
    MUST(SameName(Name->Buffer, L"MtkMdmRadioOff") ||
         SameName(Name->Buffer, L"MtkMdmBlockHostIms"));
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
    ++PnpFailures;
    Step(Action == WdfDeviceFailedAttemptRestart ? 'F' : 'N');
}
static VOID Delete(PVOID G, WDFOBJECT Object) { (void)G; MUST(Lines && Object == LINE(4 - Lines)); --Lines; }

static PDEVICE_OBJECT FdoOf(PVOID G, WDFDEVICE Device) { (void)G; MUST(Device == DEVICE); return (PDEVICE_OBJECT)Device; }

static WDFFUNC Kmdf[WdfFunctionTableNumEntries];
const WDFFUNC *WdfFunctions = Kmdf;
PWDF_DRIVER_GLOBALS WdfDriverGlobals;
BOOLEAN WdfClientVersionHigherThanFramework;
ULONG WdfStructureCount;
WDF_STRUCT_INFO WdfStructures;

static void Bind(void)
{
#define ENTRY(Name, Function) {Wdf##Name##TableIndex, (WDFFUNC)(PVOID)(Function)}
    const struct { ULONG Index; WDFFUNC Function; } Table[] = {
        ENTRY(DriverCreate, DriverCreate), ENTRY(DeviceInitSetPnpPowerEventCallbacks, SetPnp),
        ENTRY(DeviceInitSetFileObjectConfig, SetFileConfig),
        ENTRY(DeviceInitAssignWdmIrpPreprocessCallback, AssignPreprocessor), ENTRY(DeviceCreate, DeviceCreate),
        ENTRY(DeviceCreateDeviceInterface, RegisterPhone), ENTRY(DeviceWdmDispatchPreprocessedIrp, Forward),
        ENTRY(ObjectGetTypedContextWorker, ContextOf), ENTRY(DeviceOpenRegistryKey, Succeed),
        ENTRY(DriverOpenParametersRegistryKey, OpenParameters),
        ENTRY(RegistryQueryValue, ReadModemId), ENTRY(RegistryQueryULong, QueryRadio), ENTRY(RegistryClose, Succeed), ENTRY(WaitLockCreate, LockCreate),
        ENTRY(WaitLockAcquire, LockAcquire), ENTRY(WaitLockRelease, LockRelease), ENTRY(WorkItemCreate, ItemCreate),
        ENTRY(WorkItemEnqueue, ItemQueue), ENTRY(WorkItemFlush, ItemFlush), ENTRY(WorkItemGetParentObject, ParentOf),
        ENTRY(TimerCreate, TimerCreate), ENTRY(TimerStart, TimerStart), ENTRY(TimerStop, TimerStop),
        ENTRY(TimerGetParentObject, ParentOf), ENTRY(DeviceAddQueryInterface, AddQueryIf),
        ENTRY(PdoInitAllocate, PdoAlloc), ENTRY(PdoInitAssignDeviceID, Succeed),
        ENTRY(PdoInitAddHardwareID, Succeed), ENTRY(PdoInitAssignInstanceID, Succeed),
        ENTRY(PdoInitAddDeviceText, Succeed), ENTRY(PdoInitSetDefaultLocale, PdoLocale),
        ENTRY(DeviceInitFree, NoOpVoid), ENTRY(DeviceSetPnpCapabilities, NoOpVoid),
        ENTRY(DeviceSetPowerCapabilities, NoOpVoid), ENTRY(FdoAddStaticChild, AddStaticChild),
        ENTRY(ObjectReferenceActual, NoOpVoid), ENTRY(ObjectDereferenceActual, NoOpVoid),
        ENTRY(RequestComplete, CompleteReq),
        ENTRY(CmResourceListGetCount, CountOf), ENTRY(CmResourceListGetDescriptor, ResourceOf),
        ENTRY(InterruptCreate, LineCreate), ENTRY(InterruptSynchronize, LineFence),
        ENTRY(InterruptQueueDpcForIsr, LineDpc), ENTRY(InterruptGetDevice, LineDevice),
        ENTRY(DeviceWdmGetDeviceObject, FdoOf), ENTRY(DeviceWdmGetPhysicalDevice, PdoOf),
        ENTRY(IoTargetWdmGetTargetPhysicalDevice, ProviderOf),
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
    if (OnThread) {
        MUST(!Locked && !Model.Ready && Model.Active && !C->Stopping);
        MUST(Modem == MbimModemFailed || Modem == MbimModemBooting);
        ++LocalStops;
        if (CancelAtLocalStop) StopBegins();
        if (NT_SUCCESS(PowerResult)) C->Boot.State = MtkMdBootGated;
    } else {
        MUST(C->Stopping && !Queued && !TimerOn && (!Thread || Ended));
    }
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
    if (OnThread) {
        MUST(!Locked && Model.Active && !Model.Ready);
        MUST(Modem == MbimModemFailed || Modem == MbimModemBooting);
    } else {
        MUST(!Queued && (!Thread || Ended));
    }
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
    MUST((Core == &Model.Mbim || Core == &Model.Second) &&
         Config->RadioOff && Config->BlockHostIms &&
         Config->MaxSessions == MDM_EXEC_SESSIONS &&
         (Io->Context == &Model.IoCtx[0] || Io->Context == &Model.IoCtx[1]));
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
    *Snapshot = (MBIM_CORE_SNAPSHOT){.ModemState = Modem, .RadioWanted = 1,
                                     .InitDone = Modem == MbimModemReady};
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
    R->Executors = 1; R->ExecSlot[0] = 0; R->ExecSlot[1] = 1;
}
void MbimLinesSetExecutors(MBIM_ROUTES *R, uint32_t Executors)
{
    MUST(R == &Model.Routes && Executors == SIM_COUNT);
    R->Executors = Executors;
    R->ExecSlot[0] = 0; R->ExecSlot[1] = 1;
}
MBIM_CORE *MbimLinesExecutor(MBIM_ROUTES *R, uint32_t Exec)
{
    return R->Lines[Exec < SIM_COUNT ? R->ExecSlot[Exec] : 0];
}
uint32_t MbimLinesSlotExecutor(const MBIM_ROUTES *R, uint32_t Slot)
{
    return (Slot < SIM_COUNT && R->ExecSlot[1] == Slot) ? 1U : 0U;
}
void MbimLinesFallbackRaw(MBIM_ROUTES *R) { UNREFERENCED_PARAMETER(R); }
void MbimLinesUpdate(MBIM_ROUTES *R, uint64_t Now) { MUST(Locked && R == &Model.Routes); }
void SimMuxStart(SIM_MUX *M, uint64_t Now) { MUST(Locked && M->Context == &Model && M->Write && M->Urc); }
void MbimLineSetTransport(MBIM_CORE *C, bool Online, uint64_t Now) { (void)C; (void)Online; (void)Now; MUST(Locked); }
void MbimLineDisplayPower(MBIM_CORE *C, bool On) { (void)C; (void)On; MUST(Locked); }
void SimMuxTick(SIM_MUX *M, uint64_t Now) { MUST(Locked); }
uint64_t SimMuxDeadline(const SIM_MUX *M) { return UINT64_MAX; }
unsigned SimMuxSlots(const SIM_MUX *M) { return 1; }
bool SimMuxFailed(const SIM_MUX *M) { return false; }
void SimMuxGetDiag(const SIM_MUX *M, SIM_MUX_DIAG *Out) { *Out = M->Diag; }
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
MBIM_CORE_RESULT MbimCoreFetchResponse(MBIM_CORE *Core, void *Buffer, size_t Capacity,
                                         size_t *Length, bool *More)
{
    MUST(Locked && Core == &Model.Mbim && Buffer && Capacity == 16);
    *Length = 16;
    *More = true;
    return MbimCoreOk;
}
UNUSED(void, MbimCoreAtReceive, (MBIM_CORE *Core, const void *Data, size_t Length, uint64_t Now), )
UNUSED(uint32_t, MtkMdSmemDescribe, (const MTK_MD_SMEM_LAYOUT *Layout, uint8_t *Out, uint32_t Capacity), 0)
#pragma clang diagnostic pop

/* ---- Scenarios ---------------------------------------------------------- */

static unsigned Sent;
MDM_TX_RESULT MdmDataSend(MDM_DATA *Data, ULONG Session, const uint8_t *Packet, ULONG Bytes)
{
    MUST(Data == &Model.Data && Session == 5 && Bytes == 4 && Packet[0] == 0x45);
    if (Packet[1])
        return MdmTxDiscarded;
    ++Sent;
    return MdmTxPosted;
}
ULONG MdmDataReceive(MDM_DATA *Data, ULONG Session, uint8_t *Packet, ULONG Capacity)
{
    MUST(Data == &Model.Data && Session == 5 && Capacity >= 4);
    Packet[0] = 0x60;
    return 4;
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
    CHECK(S0IdleAssigned && FileConfigAssigned && ChildPdosCreated == SIM_COUNT &&
          ChildPdosAdded == SIM_COUNT && Work && DiagWork && Tick);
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
    Model.Execs[0].SessionMask = 1;
    CHECK(DispatchPhone(DEVICE, &Irp) == STATUS_SUCCESS);
    Model.Execs[0].SessionMask = 0;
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
    CHECK(Recorded(L"MtkMdmRadioOff") == MAXULONGLONG); /* no early write during boot */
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

/* An adapter replacement can publish a partial snapshot before D0 settles. */
static int RadioPersistence(void)
{
    MBIM_CORE_SNAPSHOT Status = {.InitDone = 1, .RadioOn = 1, .RadioWanted = 0};
    MDM_DATA_SNAPSHOT Data = {0};
    SIM_MUX_DIAG Mux = {0};
    CHECK(Model.Diagnostics.SavedRadioWanted && Recorded(L"MtkMdmRadioOff") == 0);
    WriteProgress(&Model, &Status, &Data, &Mux, FALSE, STATUS_SUCCESS);
    CHECK(Recorded(L"MtkMdmRadioOff") == 0);
    Status.RadioOn = 0;
    Status.SessionsUp = 1;
    WriteProgress(&Model, &Status, &Data, &Mux, FALSE, STATUS_SUCCESS);
    CHECK(Recorded(L"MtkMdmRadioOff") == 0);
    Status.SessionsUp = 0;
    Status.Standby[1] = MbimStandbyDisplayOff | MbimStandbyHostRadioOff;
    WriteProgress(&Model, &Status, &Data, &Mux, FALSE, STATUS_SUCCESS);
    CHECK(Recorded(L"MtkMdmRadioOff") == 0 && Model.Diagnostics.SavedRadioWanted);
    Status.Standby[1] = 0;
    WriteProgress(&Model, &Status, &Data, &Mux, FALSE, STATUS_SUCCESS);
    CHECK(Recorded(L"MtkMdmRadioOff") == 1 && !Model.Diagnostics.SavedRadioWanted);
    Status.RadioWanted = Status.RadioOn = 1;
    WriteProgress(&Model, &Status, &Data, &Mux, FALSE, STATUS_SUCCESS);
    CHECK(Recorded(L"MtkMdmRadioOff") == 0 && Model.Diagnostics.SavedRadioWanted);
    (void)Saw("");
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
        Elsewhere(); /* Drain the initial READY snapshot before counting traffic. */
        const unsigned Writes = RegistryWrites;
        for (unsigned I = 0; I < 100; ++I) {
            ++Model.Mux.Diag.RxFrames;
            ++Model.Mux.Diag.TxFrames;
            RecordProgress(&Model);
            Elsewhere();
        }
        MUST(RegistryWrites == Writes && !DiagQueued);
        ++Model.Mux.Diag.UaSeen;
        RecordProgress(&Model);
        Elsewhere();
        MUST(RegistryWrites > Writes && Model.Diagnostics.Mux.RxFrames == 100);
        Clock += 60000ULL * 10000;
        Elsewhere();
        MUST(DataPasses == Before && Ticks == BeforeTicks);
        Interrupts();
        Elsewhere();
        MUST(DataPasses == Before + 1 && Model.Ready && Modem == MbimModemReady);
        /* A worker that yielded with RX outstanding gets one more
         * service pass, independent of TX and display-off backoff. */
        Model.Data.MoreRx = 1;
        Interrupts();
        Elsewhere();
        MUST(TimerOn && Model.ServiceDueMs == NowMs() + MDM_POLL_MS);
        Model.Data.MoreRx = 0;
        Elsewhere();
        MUST(!TimerOn && !Model.ServiceDueMs);
        /* A real outstanding UL descriptor re-arms one timer. Clearing
         * the last one lets the timer expire with no further service. */
        Model.Data.Ul[0].Write = 2;
        Model.Data.Ul[0].Since = Clock;
        ArmServiceAt(&Model, NowMs() + 5000);
        ArmServiceTimer(&Model);
        MUST(TimerOn && Model.ServiceDueMs == NowMs() + MDM_POLL_MS);
        ArmServiceAt(&Model, NowMs() + 1000);
        MUST(Model.ServiceDueMs == NowMs() + MDM_POLL_MS);
        Elsewhere();
        MUST(TimerOn);
        Model.DisplayOff = 1;
        Clock += MDM_UL_STALL;
        Elsewhere();
        MUST(TimerOn && Model.ServiceDueMs == NowMs() + MDM_STALLED_IDLE_POLL_MS);
        Model.Data.Ul[1].Write = 2;
        Model.Data.Ul[1].Since = Clock;
        ScheduleUplinkCheck(&Model);
        MUST(Model.ServiceDueMs == NowMs() + MDM_POLL_MS);
        Model.Data.Ul[1].Release = 2;
        Elsewhere();
        MUST(Model.ServiceDueMs == NowMs() + MDM_STALLED_IDLE_POLL_MS);
        Model.DisplayOff = 0;
        ScheduleUplinkCheck(&Model);
        MUST(Model.ServiceDueMs == NowMs() + MDM_POLL_MS);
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
    Model.Execs[0].SessionMask = 1;
    UpdateRadioReference(&Model);
    CHECK(Model.RadioHeld);
    Model.Execs[0].SessionMask = 0;
    /* With RF off, only the running parent stays in D0 until display wake. */
    Model.Ready = 1;
    Model.DisplayOff = 1;
    UpdateRadioReference(&Model);
    CHECK(Model.RadioHeld && !Model.Execs[0].WantRadioHold && !Model.Execs[1].WantRadioHold);
    Model.DisplayOff = 0;
    UpdateRadioReference(&Model);
    CHECK(!Model.RadioHeld && Holds == Releases);
    Model.DisplayOff = 1;
    UpdateRadioReference(&Model);
    CHECK(!Model.RadioHeld && Holds == Releases);
    Model.DisplayOff = 0;
    Model.Ready = 0;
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
    Model.Control.Hif.NotifyPending = 1U << 5;
    Model.Control.NotifyRetryUntil = 373;
    CHECK(ControlDeadline(&Model, 123) == 123 + MDM_POLL_MS);
    CHECK(ControlDeadline(&Model, 373) == UINT64_MAX);
    Model.Control.Hif.NotifyPending = 0;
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

static void HandshakeReturns(void)
{
    StartBootResult = MtkMdBootOk;
    StartResult = STATUS_SUCCESS;
}

static int FailedStart(void)
{
    StartResult = STATUS_DEVICE_HARDWARE_ERROR;
    CHECK(NT_SUCCESS(Enter()) && Saw("TS"));
    RunThread();
    Elsewhere();
    CHECK(Modem == MbimModemFailed && !Model.Ready && PnpFailures == 0);
    (void)Saw("");
    CHECK(Recorded(L"MtkMdmStage") == MdmDiagStageBootWaitHs2 && Recorded(L"MtkMdmExReason") == MtkMdEeException);
    CHECK(NT_SUCCESS(Exit()) && Saw("ctfjzwgdpg"));
    /* Boot timeout recovery must keep MBBCx and both executors bound.
     * Stop the engines exactly once per failed attempt, without a new PDO. */
    const unsigned FailedBefore = PnpFailures;
    for (unsigned I = 0; I < 2; ++I) {
        StartBootResult = I ? MtkMdBootHs2Timeout : MtkMdBootHs1Timeout;
        unsigned Before = Starts, Stops = LocalStops;
        CHECK(NT_SUCCESS(Enter()) && Saw("TS"));
        RunThread();
        Elsewhere();
        CHECK(Starts == Before + 2 && LocalStops == Stops + 2 && PnpFailures == FailedBefore);
        CHECK(Modem == MbimModemFailed && !Model.Ready && !Model.Data.Armed);
        CHECK(Recorded(L"MtkMdmBootResult") == (ULONG)StartBootResult);
        CHECK(Recorded(L"MtkMdmStage") == (I ? MdmDiagStageBootWaitHs2 : MdmDiagStageBootWaitHs1));
        (void)Saw("");
        CHECK(NT_SUCCESS(Exit()) && Saw("ctfjzwgdpg") && !Model.Data.Armed);
    }
    /* The second handshake succeeds without removing the device. */
    unsigned Before = Starts;
    StartBootResult = MtkMdBootHs2Timeout;
    OnException = HandshakeReturns;
    OnWait = StopBegins;
    CHECK(NT_SUCCESS(Enter()));
    RunThread();
    CHECK(Starts == Before + 2 && Model.Ready && PnpFailures == FailedBefore);
    CHECK(Recorded(L"MtkMdmExReason") == MtkMdEeHs2Timeout);
    CHECK(NT_SUCCESS(Exit()) && !Model.Data.Armed);
    OnWait = OnException = Nothing;
    StartResult = STATUS_DEVICE_HARDWARE_ERROR;
    StartBootResult = MtkMdBootHs2Timeout;
    /* A stop while the local power-off is in progress forbids a retry. */
    Before = Starts;
    CancelAtLocalStop = TRUE;
    CHECK(NT_SUCCESS(Enter()));
    RunThread();
    CancelAtLocalStop = FALSE;
    CHECK(Starts == Before + 1 && !Model.Active && Model.Control.Stopping);
    CHECK(PnpFailures == FailedBefore && NT_SUCCESS(Exit()));
    /* Failed hardware cleanup leaves the original failure visible. */
    Before = Starts;
    PowerResult = STATUS_IO_TIMEOUT;
    CHECK(NT_SUCCESS(Enter()));
    RunThread();
    CHECK(Starts == Before + 1 && !Model.Ready && Model.Control.NeedsPowerOff && Modem == MbimModemFailed);
    CHECK(PnpFailures == FailedBefore);
    PowerResult = STATUS_SUCCESS;
    CHECK(NT_SUCCESS(Exit()) && !Model.Control.NeedsPowerOff);
    (void)Saw("");
    /* A stop ends the exception flow; the device has not failed then. */
    CHECK(NT_SUCCESS(Enter()) && Saw("TS"));
    OnException = StopBegins;
    RunThread();
    OnException = Nothing;
    CHECK(!Model.Active && Model.Control.Stopping && !Model.Ready);
    (void)Saw("");
    CHECK(NT_SUCCESS(Exit()) && Saw("ctfjzwgdpfrg"));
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

static void FaultAgain(void)
{
    MUST(Modem == (Services == 3 ? MbimModemBooting : MbimModemFailed));
    FaultAt = Services + 2;
}

static int Faults(void)
{
    CHECK(NT_SUCCESS(Enter()));
    const unsigned Before = Starts, Stops = LocalStops, PnpBefore = PnpFailures;
    OnWait = Nothing;
    OnException = FaultAgain;
    Waits = Services = 0;
    /* The first runtime fault can recover even with READY logging delayed.
     * A second one stays failed and both executor PDOs remain bound. */
    FaultAt = 3;
    HoldDiagnostics = TRUE;
    RunThread();
    CHECK(DiagQueued && Starts == Before + 2 && LocalStops == Stops + 2 && PnpFailures == PnpBefore);
    HoldDiagnostics = FALSE;
    Elsewhere();
    FaultAt = 0;
    OnException = Nothing;
    CHECK(Services == 5 && Modem == MbimModemFailed && !Model.Ready);
    CHECK(Recorded(L"MtkMdmStage") == MdmDiagStageServiceFault);
    CHECK(Recorded(L"MtkMdmSubstep") == MdmDiagSubServiceControlFault);
    CHECK(Recorded(L"MtkMdmBootState") == MtkMdBootException && Recorded(L"MtkMdmExDataStep") == MAXULONGLONG);
    (void)Saw("");
    CHECK(NT_SUCCESS(Exit()) && Saw("ctfjzwgdpg"));

    CHECK(NT_SUCCESS(Enter()));
    OnWait = DataFails;
    Services = 0;
    RunThread();
    Elsewhere();
    CHECK(Services == 2 && Modem == MbimModemFailed && PnpFailures == PnpBefore);
    CHECK(Recorded(L"MtkMdmStage") == MdmDiagStageServiceFault);
    CHECK(Recorded(L"MtkMdmSubstep") == MdmDiagSubServiceDataFailed);
    CHECK(Recorded(L"MtkMdmExDataStep") == 6 && Recorded(L"MtkMdmExDataDetail") == 0x1234);
    (void)Saw("");
    CHECK(NT_SUCCESS(Exit()) && Saw("ctfjzwgdpg"));
    OnWait = Nothing;
    return Broken;
}

static void RequestRestart(void)
{
    IRP Irp = {0};
    MUST(Model.Active && Model.Ready && Model.Data.Armed && DispatchShutdown);
    MUST(NT_SUCCESS(DispatchShutdown(DEVICE, &Irp)) && NT_SUCCESS(Irp.IoStatus.Status));
    MUST(!Model.Active && Model.ShutdownRequested && Model.Control.Stopping && Model.Data.Armed);
    MUST(ChildPdoInterface[0].SubmitFragment(&Model, 0, NULL, 0) == STATUS_DEVICE_NOT_READY);
}

static int SystemShutdown(void)
{
    CHECK(NT_SUCCESS(Pnp.EvtDeviceSelfManagedIoInit(DEVICE)) && ShutdownRegistered);
    CHECK(NT_SUCCESS(Enter()));
    HoldDiagnostics = TRUE;
    const unsigned Writes = RegistryWrites, PnpBefore = PnpFailures;
    OnWait = RequestRestart;
    RunThread();
    CHECK(DiagQueued && !Model.Active && Model.ShutdownRequested && Model.Thread);
    /* The early shutdown IRP only signals. D0 exit joins the thread,
     * stops the DMA, and leaves registry work out of system shutdown. */
    Action = PowerActionShutdownReset;
    CHECK(NT_SUCCESS(Exit()) && !Model.Thread && !Model.Data.Armed);
    CHECK(RegistryWrites == Writes && PnpFailures == PnpBefore && DiagQueued);
    HoldDiagnostics = FALSE;
    Elsewhere();
    CHECK(!DiagQueued && RegistryWrites == Writes);
    Action = PowerActionNone;
    Pnp.EvtDeviceSelfManagedIoCleanup(DEVICE);
    CHECK(!ShutdownRegistered);
    OnWait = Nothing;
    (void)Saw("");
    return Broken;
}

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

static VOID StubResp(PVOID Ctx) { ULONG E = (ULONG)(ULONG_PTR)Ctx; ++ClientResponses[E]; }
static VOID StubLink(PVOID Ctx, ULONG Local, BOOLEAN Up) { (void)Local; ULONG E = (ULONG)(ULONG_PTR)Ctx; ++ClientLinks[E]; ClientLastLinkUp[E] = Up; }
static VOID StubNotify(PVOID Ctx, ULONG RxMask, BOOLEAN Tx) { ULONG E = (ULONG)(ULONG_PTR)Ctx; ++ClientNotifyCount[E]; ClientLastRxMask[E] = RxMask; ClientLastTx[E] = Tx; }
static VOID StubHold(PVOID Ctx) { ULONG E = (ULONG)(ULONG_PTR)Ctx; ++ClientHoldSyncs[E]; }

static void FinishFirstClient(void) { ReleaseExecClient(&Model, 0); }

static int ChildExecutors(void)
{
    const MDM_EXEC_CLIENT Client = {StubResp, StubLink, StubNotify, StubHold};
    for (unsigned E = 0; E < SIM_COUNT; ++E) {
        MDM_EXEC_INTERFACE *If = &ChildPdoInterface[E];
        ULONG Mask = 99;
        CHECK(If->Header.Context == &Model && If->ExecIndex == E);
        CHECK(NT_SUCCESS(If->Attach(If->Header.Context, E, &Client, (PVOID)(ULONG_PTR)E, &Mask)));
        CHECK(Mask == 0 && Model.Execs[E].Attached && !Model.Execs[E].Active);
        CHECK(If->Attach(If->Header.Context, E, &Client, (PVOID)(ULONG_PTR)E, &Mask) ==
              STATUS_OBJECT_NAME_COLLISION);
    }
    Model.Active = 1;
    Model.Mbim.DesiredRadioOn = true;
    Model.Second.DesiredRadioOn = true;
    /* Responses queued before SetActive(TRUE) are delivered upon activation. */
    ResponseReady(&Model.IoCtx[0]);
    ResponseReady(&Model.IoCtx[1]);
    Publish(&Model);
    CHECK(ClientResponses[0] == 0 && ClientResponses[1] == 0);
    for (unsigned E = 0; E < SIM_COUNT; ++E) {
        MDM_EXEC_INTERFACE *If = &ChildPdoInterface[E];
        If->SetActive(If->Header.Context, E, TRUE);
        CHECK(Model.Execs[E].Active && ClientResponses[E] == 1 && ClientHoldSyncs[E] == 1 &&
              If->IsRadioWanted(If->Header.Context, E));
    }
    /* Windows left D0 after being notified but before fetching its reply.
     * The other executor is idle and must not receive a notification. */
    Model.Mbim.OutUsed = 64;
    ChildPdoInterface[0].SetActive(&Model, 0, FALSE);
    ChildPdoInterface[0].SetActive(&Model, 0, TRUE);
    CHECK(ClientResponses[0] == 2 && ClientResponses[1] == 1 && Model.Mbim.OutUsed == 64);
    Model.Mbim.OutUsed = 0;
    /* A buffered response is consumed without waking the modem thread. */
    {
        const unsigned Before = Wakes;
        uint8_t Buffer[16];
        size_t Bytes = 0;
        BOOLEAN More = FALSE;
        Model.Ready = 1;
        CHECK(ChildPdoInterface[0].FetchResponse(&Model, 0, Buffer, sizeof(Buffer), &Bytes, &More) == STATUS_SUCCESS);
        CHECK(More && Bytes == sizeof(Buffer) && !TimerOn && Wakes == Before);
        Model.Ready = 0;
    }
    /* Queue notification splits global session mask across EXEC0 and EXEC1. */
    NotifyQueues(&Model, (1U << 0) | (1U << 5), TRUE);
    CHECK(ClientNotifyCount[0] == 1 && ClientLastRxMask[0] == 1U && ClientLastTx[0]);
    CHECK(ClientNotifyCount[1] == 1 && ClientLastRxMask[1] == 2U && ClientLastTx[1]);
    /* Data packet routing maps Exec 1, LocalSession 1 -> DataSession 5. */
    uint8_t Pkt[4] = {0x45, 0, 0, 4}, RxBuf[4] = {0};
    Pkt[1] = 1;
    CHECK(ChildPdoInterface[1].SendPacket(&Model, 1, 1, Pkt, sizeof(Pkt)) && !TimerOn);
    Pkt[1] = 0;
    CHECK(ChildPdoInterface[1].SendPacket(&Model, 1, 1, Pkt, sizeof(Pkt)) && Sent == 1);
    CHECK(ChildPdoInterface[1].ReceivePacket(&Model, 1, 1, RxBuf, sizeof(RxBuf)) == 4 && RxBuf[0] == 0x60);
    ChildPdoInterface[1].RequestLinkSync(&Model, 1, 1);
    CHECK(ClientLinks[1] == 1 && !ClientLastLinkUp[1]);
    /* A callback that took the client before suspend must finish. All
     * later notifications target the executor that is still active. */
    Model.Execs[0].InFlight = 1;
    OnExecDrain = FinishFirstClient;
    ChildPdoInterface[0].SetActive(&Model, 0, FALSE);
    CHECK(!Model.Execs[0].Active && !Model.Execs[0].InFlight);
    NotifyQueues(&Model, (1U << 0) | (1U << 5), TRUE);
    CHECK(ClientNotifyCount[0] == 1 && ClientNotifyCount[1] == 2);
    OnExecDrain = NULL;
    for (unsigned E = 0; E < SIM_COUNT; ++E) {
        MDM_EXEC_INTERFACE *If = &ChildPdoInterface[E];
        If->SetActive(If->Header.Context, E, FALSE);
        If->Detach(If->Header.Context, E, (PVOID)(ULONG_PTR)E);
        CHECK(!Model.Execs[E].Attached && !Model.Execs[E].Active);
    }
    TimerOn = FALSE;
    Model.ServiceDueMs = 0;
    Locked = TRUE;
    Model.Active = 0;
    Model.Mbim.DesiredRadioOn = false;
    Model.Second.DesiredRadioOn = false;
    UpdateRadioReference(&Model);
    Locked = FALSE;
    (void)Saw("");
    return Broken;
}

int TestMain(void)
{
    OnWait = OnReady = OnException = Nothing;
    Bind();
    RUN(Load());
    RUN(ChildExecutors());
    RUN(PhoneRequests());
    RUN(Normal());
    RUN(RadioPersistence());
    RUN(DeferredDiagnostics());
    RUN(ConnectedIdle());
    RUN(EarlyStop());
    RUN(FailedStart());
    RUN(Faults());
    RUN(SystemShutdown());
    RUN(BadStops());
    RUN(NoThread());
    return Broken;
}
