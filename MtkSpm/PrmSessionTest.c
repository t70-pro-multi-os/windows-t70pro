/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Execute the production session owner against a simulated PRM library. */
#include <ntddk.h>
#include <prminterface.h>

static NTSTATUS TestGet(ULONG, PPRM_INTERFACE);
static VOID TestMutexInit(PRKMUTEX, ULONG);
static LONG TestMutexRelease(PRKMUTEX, BOOLEAN);
static NTSTATUS TestWait(PVOID, KWAIT_REASON, KPROCESSOR_MODE, BOOLEAN, PLARGE_INTEGER);
static PKTHREAD TestThread(void);
static ULONGLONG TestPrecise(PULONG64 Counter);
static VOID TestStall(ULONG Microseconds);
static NTSTATUS TestDelay(KPROCESSOR_MODE Mode, BOOLEAN Alert, PLARGE_INTEGER Interval);
static KIRQL TestIrql;
#define ExGetPrmInterface TestGet
#define KeInitializeMutex TestMutexInit
#define KeReleaseMutex TestMutexRelease
#define KeWaitForSingleObject TestWait
#undef KeGetCurrentThread
#define KeGetCurrentThread() TestThread()
#undef KeGetCurrentIrql
#define KeGetCurrentIrql() TestIrql
#include "PrmSession.c"
#undef ExGetPrmInterface
#include "RtcEventsPrm.c"
#define PMIC_PRM_NOW() (0ULL)
#include "PmicPrm.c"
#undef PmicNow
#define PmicNow PmicLeaseNow
#define PmicHandler PmicLeaseHandler
#define KeQueryInterruptTimePrecise TestPrecise
#define KeStallExecutionProcessor TestStall
#define KeDelayExecutionThread TestDelay
#include "PmicLease.c"
#undef PmicNow
#undef PmicHandler

__declspec(dllexport) ULONG MtkPrmSessionAssertionCount;
static ULONG Failure, Locks, Unlocks, Queries, Invokes, Bodies, Gets;
static NTSTATUS LockStatus, UnlockStatus, GetStatus;
static BOOLEAN Held, WrongThread, ReleaseOnError, RealRtc, RealPmic, RealLease;
static ULONG LeaseAddress;
#define CHECK(Expression) do { ++MtkPrmSessionAssertionCount; if (!(Expression) && !Failure) Failure=__LINE__; } while (0)

static PKTHREAD TestThread(void) { return (PKTHREAD)(ULONG_PTR)(WrongThread ? 0x2000 : 0x1000); }
static ULONGLONG TestPrecise(PULONG64 Counter) { if(Counter)*Counter=0; return 0; }
static VOID TestStall(ULONG Microseconds) { (void)Microseconds; CHECK(FALSE); }
static NTSTATUS TestDelay(KPROCESSOR_MODE Mode, BOOLEAN Alert, PLARGE_INTEGER Interval)
{
    (void)Mode; (void)Alert; (void)Interval; CHECK(FALSE); return STATUS_UNSUCCESSFUL;
}
static VOID TestMutexInit(PRKMUTEX Mutex, ULONG Level)
{
    CHECK(Mutex == &OwnerLock && Level == 0);
    RtlZeroMemory(Mutex, sizeof(*Mutex));
    Mutex->Header.SignalState = 1;
}
static LONG TestMutexRelease(PRKMUTEX Mutex, BOOLEAN Wait)
{
    CHECK(Mutex == &OwnerLock && !Wait && Mutex->Header.SignalState == 0);
    Mutex->Header.SignalState = 1;
    return 0;
}
static NTSTATUS TestWait(PVOID Object, KWAIT_REASON Reason, KPROCESSOR_MODE Mode,
                         BOOLEAN Alert, PLARGE_INTEGER Timeout)
{
    CHECK(Object == &OwnerLock && Reason == Executive && Mode == KernelMode && !Alert && !Timeout);
    CHECK(OwnerLock.Header.SignalState == 1);
    OwnerLock.Header.SignalState = 0;
    return STATUS_SUCCESS;
}
static NTSTATUS FakeLock(LPGUID Handler)
{
    CHECK(Handler && RtlEqualMemory(Handler, &PmicHandler, sizeof(*Handler)));
    ++Locks;
    if (LockStatus != STATUS_SUCCESS) return LockStatus;
    if (Held) return STATUS_PRM_MODULE_ALREADY_LOCKED;
    Held = TRUE;
    return STATUS_SUCCESS;
}
static NTSTATUS FakeUnlock(LPGUID Handler)
{
    CHECK(Handler && RtlEqualMemory(Handler, &PmicHandler, sizeof(*Handler)));
    ++Unlocks;
    if (UnlockStatus != STATUS_SUCCESS) {
        if (ReleaseOnError) Held = FALSE;
        return UnlockStatus;
    }
    if (!Held) return STATUS_PRM_MODULE_UNLOCKED;
    Held = FALSE;
    return STATUS_SUCCESS;
}
static NTSTATUS FakeQuery(LPGUID Handler, PBOOLEAN Found)
{
    CHECK(Held && KnownHandler(Handler) && Found);
    ++Queries;
    *Found = TRUE;
    return STATUS_SUCCESS;
}
static NTSTATUS FakeInvoke(LPGUID Handler, PVOID Parameter, ULONG Reserved, PULONG64 EfiStatus)
{
    CHECK(Held && KnownHandler(Handler) && Parameter && !Reserved && EfiStatus);
    ++Invokes;
    if (RealLease) {
        MTK_PMIC_BROKER_REQUEST *Request = Parameter;
        CHECK(RtlEqualMemory(Handler, &PmicHandler, sizeof(*Handler)) &&
              Request->Version == MTK_PMIC_BROKER_VERSION_CONN_RAILS);
        switch(Request->Operation) {
        case MtkPmicBrokerQuery:
            Request->Flags=MTK_PMIC_BROKER_CAP_CONN_RAIL_LEASE;
            Request->State=MtkPmicBrokerStateIdle;
            Request->Result=MtkPmicBrokerResultSuccess;
            break;
        case MtkPmicBrokerAcquireConnRails:
            Request->Generation=1;
            Request->State=MtkPmicBrokerStateDone;
            Request->Result=MtkPmicBrokerResultSuccess;
            break;
        case MtkPmicBrokerBeginConnRead:
            LeaseAddress=Request->Address;
            Request->Generation=2;
            Request->State=MtkPmicBrokerStatePending;
            Request->Result=MtkPmicBrokerResultInProgress;
            break;
        case MtkPmicBrokerStep:
            Request->Address=LeaseAddress;
            Request->Value=0x1234;
            Request->State=MtkPmicBrokerStateDone;
            Request->Result=MtkPmicBrokerResultSuccess;
            break;
        case MtkPmicBrokerAck:
            if(Request->Generation==2)Request->Value=0x1234;
            Request->State=MtkPmicBrokerStateIdle;
            Request->Result=MtkPmicBrokerResultSuccess;
            break;
        case MtkPmicBrokerReleaseConnRails:
            Request->State=MtkPmicBrokerStateIdle;
            Request->Result=MtkPmicBrokerResultSuccess;
            break;
        default:
            CHECK(FALSE);
        }
    }
    if (RealPmic) {
        MTK_PMIC_BROKER_REQUEST *Request = Parameter;
        CHECK(RtlEqualMemory(Handler, &PmicHandler, sizeof(*Handler)) &&
              Request->Version == MTK_PMIC_BROKER_VERSION_KEY_IRQ &&
              Request->Operation == MtkPmicBrokerQuery);
        Request->Flags = MTK_PMIC_BROKER_CAP_KEY_IRQ_LEASE | MTK_PMIC_BROKER_CAP_CAPTURED_KEY_ACK;
        Request->State = MtkPmicBrokerStateIdle;
        Request->Result = MtkPmicBrokerResultSuccess;
    }
    if (RealRtc) {
        MTK_RTC_EVENT_REQUEST *Request = Parameter;
        CHECK(RtlEqualMemory(Handler, &RtcHandler, sizeof(*Handler)) &&
              Request->Command == MtkRtcAcpiReadPmicEvents);
        Request->Events.Summary = PMIC_PSC_PENDING;
        Request->Events.KeyStatus = 5;
    }
    *EfiStatus = 0;
    return STATUS_SUCCESS;
}
static NTSTATUS TestGet(ULONG Version, PPRM_INTERFACE Interface)
{
    CHECK(Version == PRM_INTERFACE_V1 && Interface);
    ++Gets;
    if (GetStatus != STATUS_SUCCESS) return GetStatus;
    *Interface = (PRM_INTERFACE){PRM_INTERFACE_V1, FakeUnlock, FakeLock, FakeInvoke, FakeQuery};
    return STATUS_SUCCESS;
}
static NTSTATUS Body(PVOID Context)
{
    PRM_INTERFACE Interface;
    GUID Pmic = PmicHandler, Rtc = RtcHandler, Unknown = {0};
    BOOLEAN Found = FALSE;
    ULONG Data = 42;
    ULONG64 EfiStatus = 1;
    CHECK(Context == &Bodies && Held);
    ++Bodies;
    CHECK(MtkPrmScopedInterface(PRM_INTERFACE_V1, &Interface) == STATUS_SUCCESS);
    CHECK(Interface.LockModule(&Unknown) == STATUS_INVALID_DEVICE_STATE);
    CHECK(Interface.LockModule(&Pmic) == STATUS_SUCCESS);
    CHECK(Interface.QueryHandler(&Pmic, &Found) == STATUS_SUCCESS && Found);
    CHECK(Interface.InvokeHandler(&Pmic, &Data, 0, &EfiStatus) == STATUS_SUCCESS && !EfiStatus);
    CHECK(Interface.LockModule(&Rtc) == STATUS_SUCCESS);
    CHECK(Interface.QueryHandler(&Rtc, &Found) == STATUS_SUCCESS && Found);
    CHECK(Interface.InvokeHandler(&Rtc, &Data, 0, &EfiStatus) == STATUS_SUCCESS);
    CHECK(Interface.UnlockModule(&Rtc) == STATUS_SUCCESS);
    CHECK(Interface.UnlockModule(&Pmic) == STATUS_SUCCESS);
    CHECK(Interface.UnlockModule(&Pmic) == STATUS_INVALID_DEVICE_STATE);
    WrongThread = TRUE;
    CHECK(Interface.QueryHandler(&Pmic, &Found) == STATUS_INVALID_DEVICE_STATE);
    WrongThread = FALSE;
    return STATUS_SUCCESS;
}
typedef struct {
    MTK_PMIC_LEASE Lease;
    ULONG Read;
} TEST_LEASE;

static NTSTATUS LeaseAcquireBody(PVOID Context)
{
    TEST_LEASE *State=Context;
    CHECK(MtkPmicLeaseAcquire(&State->Lease,MtkPmicLeaseConnRails,0)==STATUS_SUCCESS);
    CHECK(State->Lease.Lease==1 && !State->Lease.ModuleLocked && Current->ScopedLocks==0);
    return STATUS_SUCCESS;
}
static NTSTATUS LeaseReadBody(PVOID Context)
{
    TEST_LEASE *State=Context;
    CHECK(MtkPrmScopedInterface(PRM_INTERFACE_V1,&State->Lease.Interface)==STATUS_SUCCESS);
    CHECK(MtkPmicLeaseRead(&State->Lease,0x1c58,&State->Read)==STATUS_SUCCESS);
    CHECK(State->Read==0x1234 && !State->Lease.ModuleLocked && Current->ScopedLocks==0);
    return STATUS_SUCCESS;
}
static NTSTATUS LeaseReleaseBody(PVOID Context)
{
    TEST_LEASE *State=Context;
    CHECK(MtkPrmScopedInterface(PRM_INTERFACE_V1,&State->Lease.Interface)==STATUS_SUCCESS);
    CHECK(MtkPmicLeaseRelease(&State->Lease)==STATUS_SUCCESS);
    CHECK(!State->Lease.Lease && !State->Lease.ModuleLocked && Current->ScopedLocks==0);
    return STATUS_SUCCESS;
}

static NTSTATUS PmicBody(PVOID Context)
{
    UNREFERENCED_PARAMETER(Context);
    CHECK(MtkSpmPmicPrmQueryKeyIrq() == MaliOk);
    CHECK(Current && Current->ScopedLocks == 0);
    return STATUS_SUCCESS;
}

static NTSTATUS RtcBody(PVOID Context)
{
    MTK_RTC_PMIC_EVENTS *Events = Context;
    CHECK(MtkSpmRtcReadPmicEvents(Events) == MaliOk);
    CHECK(Events->Summary == PMIC_PSC_PENDING && Events->KeyStatus == 5);
    CHECK(Current && Current->ScopedLocks == 0);
    return STATUS_SUCCESS;
}

int TestMain(void)
{
    BOOLEAN Invoked = TRUE;
    MTK_PRM_STAGE Stage = PrmStageNone;
    PRM_INTERFACE Interface;
    MtkPrmOwnerInitialize();
    CHECK(MtkPrmScopedInterface(PRM_INTERFACE_V1, &Interface) == STATUS_INVALID_DEVICE_STATE);
    CHECK(MtkPrmRun(Body, &Bodies, &Invoked, NULL) == STATUS_SUCCESS && Invoked);
    CHECK(Bodies == 1 && Gets == 1 && Locks == 1 && Unlocks == 1 && Queries == 2 && Invokes == 2 && !Held);

    LockStatus = STATUS_PRM_MODULE_ALREADY_LOCKED;
    CHECK(MtkPrmRun(Body, &Bodies, &Invoked, &Stage) == STATUS_PRM_MODULE_ALREADY_LOCKED &&
          !Invoked && Stage == PrmStageLock);
    CHECK(Bodies == 1 && Unlocks == 1 && !Held);
    LockStatus = STATUS_SUCCESS;
    GetStatus = STATUS_PRM_INTERFACE_INACCESSIBLE;
    CHECK(MtkPrmRun(Body, &Bodies, &Invoked, &Stage) == STATUS_PRM_INTERFACE_INACCESSIBLE &&
          !Invoked && Stage == PrmStageInterface);
    GetStatus = STATUS_SUCCESS;

    UnlockStatus = STATUS_PRM_CONCURRENT_OPERATION;
    CHECK(MtkPrmRun(Body, &Bodies, &Invoked, NULL) == STATUS_SUCCESS && Invoked && Held);
    CHECK(Bodies == 2 && LockState == PrmRetained);
    ULONG PriorLocks = Locks, PriorBodies = Bodies;
    CHECK(MtkPrmRun(Body, &Bodies, &Invoked, &Stage) == STATUS_PRM_CONCURRENT_OPERATION &&
          !Invoked && Stage == PrmStageDrain);
    CHECK(Locks == PriorLocks && Bodies == PriorBodies && Held);
    UnlockStatus = STATUS_SUCCESS;
    CHECK(MtkPrmRun(Body, &Bodies, &Invoked, NULL) == STATUS_SUCCESS && Invoked && !Held);
    CHECK(Bodies == 3 && LockState == PrmUnlocked);

    MTK_RTC_PMIC_EVENTS Events = {0};
    ULONG BeforeLocks = Locks, BeforeUnlocks = Unlocks;
    RealPmic = TRUE;
    CHECK(MtkPrmRun(PmicBody, NULL, &Invoked, NULL) == STATUS_SUCCESS && Invoked);
    RealPmic = FALSE;
    CHECK(Locks == BeforeLocks + 1 && Unlocks == BeforeUnlocks + 1 && !Held);
    TEST_LEASE Lease = {0};
    RealLease = TRUE;
    BeforeLocks = Locks;
    BeforeUnlocks = Unlocks;
    CHECK(MtkPrmRun(LeaseAcquireBody,&Lease,&Invoked,NULL)==STATUS_SUCCESS && Invoked);
    CHECK(MtkPrmRun(LeaseReadBody,&Lease,&Invoked,NULL)==STATUS_SUCCESS && Invoked);
    CHECK(MtkPrmRun(LeaseReleaseBody,&Lease,&Invoked,NULL)==STATUS_SUCCESS && Invoked);
    CHECK(Locks==BeforeLocks+3 && Unlocks==BeforeUnlocks+3 && !Held);
    RealLease = FALSE;
    BeforeLocks = Locks;
    BeforeUnlocks = Unlocks;
    RealRtc = TRUE;
    CHECK(MtkPrmRun(RtcBody, &Events, &Invoked, NULL) == STATUS_SUCCESS && Invoked);
    RealRtc = FALSE;
    CHECK(Locks == BeforeLocks + 1 && Unlocks == BeforeUnlocks + 1 && !Held);

    UnlockStatus = STATUS_DEVICE_HARDWARE_ERROR;
    ReleaseOnError = TRUE;
    CHECK(MtkPrmRun(Body, &Bodies, &Invoked, NULL) == STATUS_SUCCESS && Invoked && !Held);
    CHECK(LockState == PrmUnknown);
    UnlockStatus = STATUS_SUCCESS;
    ReleaseOnError = FALSE;
    CHECK(MtkPrmRun(Body, &Bodies, &Invoked, NULL) == STATUS_SUCCESS && Invoked && !Held);
    CHECK(LockState == PrmUnlocked);

    UnlockStatus = STATUS_DEVICE_HARDWARE_ERROR;
    CHECK(MtkPrmRun(Body, &Bodies, &Invoked, NULL) == STATUS_SUCCESS && Invoked && Held);
    CHECK(LockState == PrmUnknown);
    PriorBodies = Bodies;
    ULONG PriorUnlocks = Unlocks;
    UnlockStatus = STATUS_SUCCESS;
    CHECK(MtkPrmRun(Body, &Bodies, &Invoked, NULL) == STATUS_PRM_MODULE_ALREADY_LOCKED && !Invoked);
    CHECK(Bodies == PriorBodies && Unlocks == PriorUnlocks && Held);
    /* The prior pin was released externally. A fresh lock can now succeed. */
    Held = FALSE;
    CHECK(MtkPrmRun(Body, &Bodies, &Invoked, NULL) == STATUS_SUCCESS && Invoked && !Held);

    MTK_PRM_OWNER_STATS Stats;
    CHECK(MtkPrmReadStats(&Stats) == STATUS_SUCCESS);
    CHECK(Stats.LockOk >= 4 && Stats.LockRefused >= 2 && Stats.UnlockRefused >= 2 && !Stats.LockKept);
    TestIrql = DISPATCH_LEVEL;
    CHECK(MtkPrmRun(Body, &Bodies, &Invoked, NULL) == STATUS_INVALID_DEVICE_STATE && !Invoked);
    return (int)Failure;
}
