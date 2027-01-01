/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Exercise the real PMIC client with an I/O-manager and provider fixture. */
#include <ntddk.h>

static NTSTATUS TestInterfaces(const GUID *, PDEVICE_OBJECT, ULONG, PWSTR *);
static NTSTATUS TestOpen(PUNICODE_STRING, ACCESS_MASK, PFILE_OBJECT *, PDEVICE_OBJECT *);
static PIRP TestAllocate(CCHAR, BOOLEAN);
static VOID TestFreeIrp(PIRP);
static VOID TestCompletion(PIRP, PIO_COMPLETION_ROUTINE, PVOID);
static NTSTATUS TestCall(PDEVICE_OBJECT, PIRP);
static VOID TestEvent(PRKEVENT, EVENT_TYPE, BOOLEAN);
static LONG TestSetEvent(PRKEVENT, KPRIORITY, BOOLEAN);
static NTSTATUS TestWait(PVOID, KWAIT_REASON, KPROCESSOR_MODE, BOOLEAN, PLARGE_INTEGER);
static VOID TestFreePool(PVOID);
static LONG_PTR TestDereference(PVOID);
static KIRQL CurrentIrql;
static VOID TestCritical(VOID);
static VOID TestLock(PEX_PUSH_LOCK);
static VOID TestUnlock(PEX_PUSH_LOCK);
static NTSTATUS TestRegister(IO_NOTIFICATION_EVENT_CATEGORY, ULONG, PVOID, PDRIVER_OBJECT,
                            PDRIVER_NOTIFICATION_CALLBACK_ROUTINE, PVOID, PVOID *);
static NTSTATUS TestUnregister(PVOID);

#define KeEnterCriticalRegion TestCritical
#define KeLeaveCriticalRegion TestCritical
#undef ExAcquirePushLockExclusive
#undef ExAcquirePushLockShared
#undef ExReleasePushLockExclusive
#undef ExReleasePushLockShared
#define ExAcquirePushLockExclusive TestLock
#define ExAcquirePushLockShared TestLock
#define ExReleasePushLockExclusive TestUnlock
#define ExReleasePushLockShared TestUnlock
#define IoRegisterPlugPlayNotification TestRegister
#define IoUnregisterPlugPlayNotificationEx TestUnregister

#undef KeGetCurrentIrql
#define KeGetCurrentIrql() CurrentIrql
#define IoGetDeviceInterfaces TestInterfaces
#define IoGetDeviceObjectPointer TestOpen
#define IoAllocateIrp TestAllocate
#define IoFreeIrp TestFreeIrp
#undef IoSetCompletionRoutine
#define IoSetCompletionRoutine(Irp, Routine, Context, Success, Error, Cancel) TestCompletion(Irp, Routine, Context)
#undef IoCallDriver
#define IoCallDriver TestCall
#define KeInitializeEvent TestEvent
#define KeSetEvent TestSetEvent
#define KeWaitForSingleObject TestWait
#undef ExFreePool
#define ExFreePool TestFreePool
#undef ObDereferenceObject
#define ObDereferenceObject TestDereference
#include "PmicClient.c"
#include "PmicLeaseClient.c"

__declspec(dllexport) ULONG MtkPmicClientAssertionCount;
static ULONG Failure, PathsFreed, FilesReleased, IrpsFreed, ReferencesReleased, Calls;
static BOOLEAN Available, Multiple, OpenFails, AllocateFails, QueryFails, Incomplete, Removed, Pending;
static DEVICE_OBJECT Provider;
static DRIVER_OBJECT Consumer;
static PDRIVER_NOTIFICATION_CALLBACK_ROUTINE Changed;
static ULONG Enumerations, Registrations, Unregistrations, Locked;
static BOOLEAN RemoveOnCachedOpen;
static IRP FakeIrp;
static IO_STACK_LOCATION Stacks[2];
static PIO_COMPLETION_ROUTINE Completion;
static PVOID CompletionContext;
static WCHAR OnePath[] = L"\\??\\MTK-SPM\0";
static WCHAR TwoPaths[] = L"\\??\\MTK-SPM\0\\??\\OTHER\0";
#define FILE_OBJECT_VALUE ((PFILE_OBJECT)(ULONG_PTR)0x1234)
#define CHECK(Expression) do { ++MtkPmicClientAssertionCount; if (!(Expression) && !Failure) Failure=__LINE__; } while (0)

static VOID TestCritical(VOID) {}
static VOID TestLock(PEX_PUSH_LOCK Lock) { CHECK(Lock == &PmicPathLock && !Locked); Locked++; }
static VOID TestUnlock(PEX_PUSH_LOCK Lock) { CHECK(Lock == &PmicPathLock && Locked == 1); Locked--; }
static NTSTATUS TestRegister(IO_NOTIFICATION_EVENT_CATEGORY Category, ULONG Flags, PVOID Guid,
                             PDRIVER_OBJECT Driver, PDRIVER_NOTIFICATION_CALLBACK_ROUTINE Callback,
                             PVOID Context, PVOID *Token)
{
    CHECK(Category == EventCategoryDeviceInterfaceChange && !Flags && Driver == &Consumer &&
          RtlEqualMemory(Guid, &GUID_DEVINTERFACE_MTK_CONN_POWER, sizeof(GUID)));
    CHECK(!Context && Callback && !Changed && Token);
    ++Registrations;
    Changed = Callback;
    *Token = &Registrations;
    return STATUS_SUCCESS;
}
static NTSTATUS TestUnregister(PVOID Token)
{
    CHECK(Changed && Token == &Registrations);
    Changed = NULL;
    ++Unregistrations;
    return STATUS_SUCCESS;
}

static NTSTATUS TestInterfaces(const GUID *Class, PDEVICE_OBJECT Pdo, ULONG Flags, PWSTR *Paths)
{
    CHECK(Class && RtlEqualMemory(Class, &GUID_DEVINTERFACE_MTK_CONN_POWER, sizeof(*Class)));
    CHECK(!Pdo && !Flags && Paths);
    ++Enumerations;
    *Paths = Available ? (Multiple ? TwoPaths : OnePath) : NULL;
    return STATUS_SUCCESS;
}
static NTSTATUS TestOpen(PUNICODE_STRING Name, ACCESS_MASK Access, PFILE_OBJECT *File, PDEVICE_OBJECT *Device)
{
    CHECK(Name && Name->Length == sizeof(OnePath) - 2*sizeof(WCHAR) &&
          RtlEqualMemory(Name->Buffer, OnePath, Name->Length) && Access == FILE_READ_ATTRIBUTES && !Locked);
    if (OpenFails) return STATUS_DEVICE_NOT_READY;
    if (RemoveOnCachedOpen) {
        CHECK(Name->Buffer != OnePath && Changed);
        RemoveOnCachedOpen = FALSE;
        Available = FALSE;
        CHECK(Changed(NULL, NULL) == STATUS_SUCCESS);
    }
    *File = FILE_OBJECT_VALUE;
    *Device = &Provider;
    return STATUS_SUCCESS;
}
static PIRP TestAllocate(CCHAR StackSize, BOOLEAN ChargeQuota)
{
    CHECK(StackSize == 2 && !ChargeQuota);
    if (AllocateFails) return NULL;
    RtlZeroMemory(&FakeIrp, sizeof(FakeIrp));
    RtlZeroMemory(Stacks, sizeof(Stacks));
    FakeIrp.Tail.Overlay.CurrentStackLocation = &Stacks[1];
    return &FakeIrp;
}
static VOID TestFreeIrp(PIRP Irp) { CHECK(Irp == &FakeIrp); ++IrpsFreed; }
static VOID TestCompletion(PIRP Irp, PIO_COMPLETION_ROUTINE Routine, PVOID Context)
{
    CHECK(Irp == &FakeIrp && Routine && Context);
    Completion = Routine;
    CompletionContext = Context;
}
static VOID TestReference(PVOID Context) { CHECK(Context == &Provider); }
static VOID TestInterfaceDereference(PVOID Context)
{
    CHECK(Context == &Provider);
    ++ReferencesReleased;
}
static MALI_RESULT NTAPI TestExecute(PVOID Context, MTK_PMIC_REQUEST *Request)
{
    CHECK(Context == &Provider && Request);
    ++Calls;
    if (Removed) return MaliOffline;
    switch (Request->Operation) {
    case MtkPmicQueryKey:
        return MaliOk;
    case MtkPmicThermal:
        CHECK(Request->Data.Thermal.Site == 2 && Request->Data.Thermal.Raw && Request->Data.Thermal.Trim);
        *Request->Data.Thermal.Raw = 1234;
        Request->Data.Thermal.Trim[0] = 5678;
        return MaliOk;
    case MtkPmicBatteryVoltage:
        CHECK(Request->Data.Word.Value != NULL);
        *Request->Data.Word.Value = 3900;
        return MaliOk;
    case MtkPmicReadTrace:
        CHECK(Request->Data.Trace.Trace != NULL);
        Request->Data.Trace.Trace->Total = 7;
        Request->Data.Trace.Trace->LastInvokeStatus = (uint32_t)STATUS_DEVICE_NOT_READY;
        return MaliOk;
    case MtkPmicRtcRead:
        CHECK(Request->Data.Rtc.Events != NULL);
        Request->Data.Rtc.Events->Generation = 77;
        return MaliOk;
    case MtkPmicTripProgram:
        CHECK(Request->Data.Rtc.TokenOutput && Request->Data.Rtc.LowMahTenth == 10 &&
              Request->Data.Rtc.HighMahTenth == 20);
        *Request->Data.Rtc.TokenOutput = 91;
        return MaliOk;
    case MtkPmicLeaseProbe:
        Request->Status = STATUS_SUCCESS;
        return MaliOk;
    case MtkPmicLeaseAcquireOp:
        CHECK(Request->Data.Lease.Lease && Request->Data.Lease.Kind == MtkPmicLeaseConnRails);
        Request->Data.Lease.Lease->Lease = 42;
        Request->Status = STATUS_SUCCESS;
        return MaliOk;
    case MtkPmicLeaseReadOp:
        CHECK(Request->Data.Lease.Lease->Lease == 42 && Request->Data.Lease.Address == 0x1526);
        *Request->Data.Lease.ReadValue = 99;
        Request->Status = STATUS_SUCCESS;
        return MaliOk;
    case MtkPmicLeaseReleaseOp:
        CHECK(Request->Data.Lease.Lease->Lease == 42);
        Request->Data.Lease.Lease->Lease = 0;
        Request->Status = STATUS_SUCCESS;
        return MaliOk;
    default:
        return MaliInvalid;
    }
}
static NTSTATUS TestCall(PDEVICE_OBJECT Device, PIRP Irp)
{
    PIO_STACK_LOCATION Stack = &Stacks[0];
    CHECK(Device == &Provider && Irp == &FakeIrp && Irp->RequestorMode == KernelMode);
    CHECK(Stack->MajorFunction == IRP_MJ_PNP && Stack->MinorFunction == IRP_MN_QUERY_INTERFACE);
    CHECK(Stack->Parameters.QueryInterface.Version == MTK_PMIC_INTERFACE_VERSION &&
          Stack->Parameters.QueryInterface.Size == sizeof(MTK_PMIC_INTERFACE) &&
          RtlEqualMemory(Stack->Parameters.QueryInterface.InterfaceType, &GUID_MTK_PMIC_INTERFACE_V1, sizeof(GUID)));
    if (!QueryFails) {
        MTK_PMIC_INTERFACE *Out = (MTK_PMIC_INTERFACE *)Stack->Parameters.QueryInterface.Interface;
        Out->Header.Size = sizeof(*Out);
        Out->Header.Version = MTK_PMIC_INTERFACE_VERSION;
        Out->Header.Context = &Provider;
        Out->Header.InterfaceReference = TestReference;
        Out->Header.InterfaceDereference = TestInterfaceDereference;
        Out->Execute = Incomplete ? NULL : TestExecute;
    }
    Irp->IoStatus.Status = QueryFails ? STATUS_NOT_SUPPORTED : STATUS_SUCCESS;
    CHECK(Completion(Device, Irp, CompletionContext) == STATUS_MORE_PROCESSING_REQUIRED);
    return Pending ? STATUS_PENDING : Irp->IoStatus.Status;
}
static VOID TestEvent(PRKEVENT Event, EVENT_TYPE Type, BOOLEAN State)
{
    CHECK(Type == NotificationEvent && !State);
    RtlZeroMemory(Event, sizeof(*Event));
}
static LONG TestSetEvent(PRKEVENT Event, KPRIORITY Increment, BOOLEAN Wait)
{
    CHECK(Event == CompletionContext && !Increment && !Wait);
    Event->Header.SignalState = 1;
    return 0;
}
static NTSTATUS TestWait(PVOID Event, KWAIT_REASON Reason, KPROCESSOR_MODE Mode,
                         BOOLEAN Alert, PLARGE_INTEGER Timeout)
{
    CHECK(Event == CompletionContext && Reason == Executive && Mode == KernelMode && !Alert && !Timeout);
    CHECK(((PKEVENT)Event)->Header.SignalState == 1);
    return STATUS_SUCCESS;
}
static VOID TestFreePool(PVOID Pointer)
{
    CHECK(Pointer == OnePath || Pointer == TwoPaths);
    ++PathsFreed;
}
static LONG_PTR TestDereference(PVOID Object)
{
    CHECK(Object == FILE_OBJECT_VALUE);
    ++FilesReleased;
    return 0;
}

/* A provider that cannot be reached: every call is offline, and the trace
 * says how many did not get there, where the last one ended and why. */
static VOID NotReached(ULONG Step, NTSTATUS Status)
{
    MTK_PMIC_BUSY_TRACE Trace;
    ULONG Before = Calls, Lost = PmicLookup.Calls;
    CHECK(MtkSpmPmicPrmQueryKeyIrq() == MaliOffline);
    MtkSpmPmicPrmReadBusyTrace(&Trace);
    CHECK(Calls == Before && Trace.Magic == MTK_PMIC_BUSY_TRACE_MAGIC &&
          Trace.Version == MTK_PMIC_BUSY_TRACE_VERSION && Trace.Size == sizeof(Trace));
    CHECK(Trace.ClientState == Step && Trace.LastInvokeStatus == (uint32_t)Status &&
          Trace.InvokeNotRun == Lost + 2 && !Trace.Total && !Trace.BatteryCalls);
}

int TestMain(void)
{
    uint16_t Raw = 0, Trim[6] = {0}, Voltage = 0;
    MTK_PMIC_BUSY_TRACE Trace;
    Provider.StackSize = 2;

    NotReached(MtkPmicLookupInterface, STATUS_SUCCESS);
    PmicLookup.Step = PmicLookup.Calls = 0;
    PathsFreed = 0;
    Available = TRUE;
    CHECK(MtkSpmPmicPrmQueryKeyIrq() == MaliOk && Calls == 1);
    CHECK(PathsFreed == 1 && FilesReleased == 1 && IrpsFreed == 1 && ReferencesReleased == 1);
    Pending = TRUE;
    CHECK(MtkSpmPmicPrmReadThermalSite(2, &Raw, Trim) == MaliOk && Raw == 1234 && Trim[0] == 5678);
    CHECK(MtkSpmPmicPrmReadBatteryVoltageMv(&Voltage) == MaliOk && Voltage == 3900);
    MtkSpmPmicPrmReadBusyTrace(&Trace);
    CHECK(Trace.Total == 7 && !Trace.ClientState);
    Removed = TRUE;
    CHECK(MtkSpmPmicPrmQueryKeyIrq() == MaliOffline && !PmicLookup.Calls);
    Removed = FALSE;
    Multiple = TRUE;
    NotReached(MtkPmicLookupInterface, STATUS_SUCCESS);
    Multiple = FALSE;
    OpenFails = TRUE;
    NotReached(MtkPmicLookupOpen, STATUS_DEVICE_NOT_READY);
    OpenFails = FALSE;
    AllocateFails = TRUE;
    NotReached(MtkPmicLookupIrp, STATUS_SUCCESS);
    AllocateFails = FALSE;
    Incomplete = TRUE;
    NotReached(MtkPmicLookupQuery, STATUS_SUCCESS);
    Incomplete = FALSE;
    QueryFails = TRUE;
    NotReached(MtkPmicLookupQuery, STATUS_NOT_SUPPORTED);
    QueryFails = FALSE;
    /* Reached again: MtkSpm's trace, and where the reader was stopped last. */
    MtkSpmPmicPrmReadBusyTrace(&Trace);
    CHECK(Trace.Total == 7 && Trace.ClientState == MtkPmicLookupQuery && !Trace.InvokeNotRun &&
          Trace.LastInvokeStatus == (uint32_t)STATUS_DEVICE_NOT_READY);
    CurrentIrql = DISPATCH_LEVEL;
    CHECK(MtkSpmPmicPrmQueryKeyIrq() == MaliInvalid);
    CurrentIrql = PASSIVE_LEVEL;
    MTK_RTC_PMIC_EVENTS Events = {0};
    uint32_t TripToken = 0;
    CHECK(MtkSpmRtcReadPmicEvents(&Events) == MaliOk && Events.Generation == 77);
    CHECK(MtkSpmBatteryTripProgram(&TripToken, 10, 20) == MaliOk && TripToken == 91);
    MTK_PMIC_LEASE Lease = {0};
    ULONG Value = 0;
    Available = FALSE;
    CHECK(MtkPmicLeaseAcquire(&Lease, MtkPmicLeaseConnRails, 0) == STATUS_PRM_INTERFACE_INACCESSIBLE);
    CHECK(Lease.LastAcquireStep == MtkPmicLeaseStepGetInterface);
    Available = TRUE;
    CHECK(MtkPmicLeaseProbeReady() == STATUS_SUCCESS);
    CHECK(MtkPmicLeaseAcquire(&Lease, MtkPmicLeaseConnRails, 0) == STATUS_SUCCESS && Lease.Lease == 42);
    CHECK(MtkPmicLeaseRead(&Lease, 0x1526, &Value) == STATUS_SUCCESS && Value == 99);
    Removed = TRUE;
    CHECK(MtkPmicLeaseRelease(&Lease) == STATUS_DEVICE_NOT_READY && Lease.Lease == 42);
    Removed = FALSE;
    CHECK(MtkPmicLeaseRelease(&Lease) == STATUS_SUCCESS && Lease.Lease == 0);
    CHECK(MtkPmicLeaseRelease(&Lease) == STATUS_SUCCESS);
    MtkPmicClientAttach(&Consumer);
    MtkPmicClientAttach(&Consumer);
    CHECK(Registrations == 1 && !Unregistrations);
    ULONG Before = Enumerations;
    ULONG Released = FilesReleased;
    for (ULONG I = 0; I < 64; ++I)
        CHECK(MtkSpmPmicPrmQueryKeyIrq() == MaliOk);
    CHECK(Enumerations == Before + 1 && FilesReleased == Released + 64);
    MtkPmicClientDetach();
    CHECK(!Unregistrations);
    CHECK(Changed(NULL, NULL) == STATUS_SUCCESS);
    Multiple = TRUE;
    NotReached(MtkPmicLookupInterface, STATUS_SUCCESS);
    Multiple = FALSE;
    CHECK(MtkSpmPmicPrmQueryKeyIrq() == MaliOk);
    RemoveOnCachedOpen = TRUE;
    NotReached(MtkPmicLookupInterface, STATUS_SUCCESS);
    Available = TRUE;
    CHECK(Changed(NULL, NULL) == STATUS_SUCCESS);
    CHECK(MtkSpmPmicPrmQueryKeyIrq() == MaliOk);
    MtkPmicClientDetach();
    CHECK(Unregistrations == 1 && !PmicPathLength && !Changed);
    Before = Enumerations;
    CHECK(MtkSpmPmicPrmQueryKeyIrq() == MaliOk && Enumerations == Before + 1);
    return (int)Failure;
}
