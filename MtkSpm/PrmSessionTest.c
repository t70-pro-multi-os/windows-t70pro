/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The production session owner with its three clients (PMIC, lease, RTC)
 * against a model of prm.sys: it never waits, it refuses every call while
 * another caller is inside the module, and a lock while a client holds one. */
#include <ntddk.h>
#include <prminterface.h>

static NTSTATUS TestGet(ULONG, PPRM_INTERFACE);
static ULONGLONG TestPrecise(PULONG64 Counter);
static VOID TestStall(ULONG Microseconds);
static NTSTATUS TestDelay(KPROCESSOR_MODE Mode, BOOLEAN Alert, PLARGE_INTEGER Interval);
static PEX_TIMER TestTimerAllocate(PEXT_CALLBACK Callback, PVOID Context, ULONG Attributes);
static BOOLEAN TestTimerSet(PEX_TIMER Timer, LONGLONG Due, LONGLONG Period, PEXT_SET_PARAMETERS Params);
static BOOLEAN TestTimerDelete(PEX_TIMER Timer, BOOLEAN Cancel, BOOLEAN Wait, PEXT_DELETE_PARAMETERS Params);
static VOID TestEventInit(PKEVENT Event, EVENT_TYPE Type, BOOLEAN State);
static LONG TestSignal(PRKEVENT Event, KPRIORITY Increment, BOOLEAN Wait);
static NTSTATUS TestWait(PVOID Object, KWAIT_REASON Reason, KPROCESSOR_MODE Mode, BOOLEAN Alert, PLARGE_INTEGER Timeout);
#define ExAllocateTimer TestTimerAllocate
#define ExSetTimer TestTimerSet
#define ExDeleteTimer TestTimerDelete
#define KeInitializeEvent TestEventInit
#define KeSetEvent TestSignal
#define KeWaitForSingleObject TestWait
static KIRQL TestIrql;
#define ExGetPrmInterface TestGet
#undef KeGetCurrentIrql
#define KeGetCurrentIrql() TestIrql
#define KeQueryInterruptTimePrecise TestPrecise
#define KeStallExecutionProcessor TestStall
#define KeDelayExecutionThread TestDelay
#define T70_DELAY_TEST_PRECISE /* the real T70DelayThread on the timer below */
#include "PrmSession.c"
/* The clients are compiled against the scoped interface, as in the driver. */
#undef ExGetPrmInterface
#include "RtcEventsPrm.c"
#include "PmicPrm.c"
#define PmicNow PmicLeaseNow
#include "PmicLease.c"
#undef PmicNow

__declspec(dllexport) ULONG MtkPrmSessionAssertionCount;
static ULONG Failure;
#define CHECK(Expression) do { ++MtkPrmSessionAssertionCount; if (!(Expression) && !Failure) Failure=__LINE__; } while (0)

#define MS(Value) ((Value) * 10000ULL)
#define FOREVER MAXULONGLONG
static ULONGLONG Time, CoarseSleep100ns;
/* Until when another caller is inside the module, or another client holds it. */
static ULONGLONG InsideUntil, OthersUntil;
static BOOLEAN Closed, Locked, RealRtc, RealPmic, RealLease;
static NTSTATUS LockError, UnlockError;
static ULONG64 HandlerError;
static ULONG Gets, Locks, Unlocks, Queries, Invokes, Bodies, LeaseAddress;
/* What the firmware answers to the test's own PMIC calls. */
static USHORT ReplyState, ReplyResult;
/* Another caller enters, or PRM closes, right after this many handler calls. */
static ULONG DisturbAfter;
static ULONGLONG StayInside;
static BOOLEAN CloseInside;
static VOID Disturb(VOID)
{
    InsideUntil=StayInside==FOREVER ? FOREVER : Time+StayInside;
    Closed=CloseInside;
}

static ULONGLONG TestPrecise(PULONG64 Counter) { *Counter=Time; return Time; }
static VOID TestStall(ULONG Microseconds) { Time+=Microseconds*10ULL; }
static NTSTATUS TestDelay(KPROCESSOR_MODE Mode, BOOLEAN Alert, PLARGE_INTEGER Interval)
{
    CHECK(Mode==KernelMode && !Alert && Interval->QuadPart==-10000 && TestIrql==PASSIVE_LEVEL);
    Time+=CoarseSleep100ns ? CoarseSleep100ns : MS(1);
    return STATUS_SUCCESS;
}

#define TEST_ADC_TIMER ((PEX_TIMER)(ULONG_PTR)0x2710)
static PEXT_CALLBACK AdcTimerCallback;
static PVOID AdcTimerContext;
static ULONGLONG AdcTimerDue;
static BOOLEAN TimerFail, TimerSignaled;

static PEX_TIMER TestTimerAllocate(PEXT_CALLBACK Callback, PVOID Context, ULONG Attributes)
{
    CHECK(Callback==T70DelayExpired && Context && Attributes==EX_TIMER_HIGH_RESOLUTION);
    if (TimerFail) return NULL;
    AdcTimerCallback=Callback;
    AdcTimerContext=Context;
    return TEST_ADC_TIMER;
}

static BOOLEAN TestTimerSet(PEX_TIMER Timer, LONGLONG Due, LONGLONG Period, PEXT_SET_PARAMETERS Params)
{
    CHECK(Timer==TEST_ADC_TIMER && !AdcTimerDue && Due<0 && !Period && !Params);
    AdcTimerDue=Time-Due;
    return FALSE;
}

static BOOLEAN TestTimerDelete(PEX_TIMER Timer, BOOLEAN Cancel, BOOLEAN Wait, PEXT_DELETE_PARAMETERS Params)
{
    CHECK(Timer==TEST_ADC_TIMER && Cancel && Wait && !Params && !AdcTimerDue);
    AdcTimerContext=NULL;
    return FALSE;
}

static VOID TestEventInit(PKEVENT Event, EVENT_TYPE Type, BOOLEAN State)
{
    CHECK(Event && Type==SynchronizationEvent && !State);
    TimerSignaled=FALSE;
}

static LONG TestSignal(PRKEVENT Event, KPRIORITY Increment, BOOLEAN Wait)
{
    CHECK(Event==AdcTimerContext && !Increment && !Wait);
    TimerSignaled=TRUE;
    return 0;
}

static NTSTATUS TestWait(PVOID Object, KWAIT_REASON Reason, KPROCESSOR_MODE Mode, BOOLEAN Alert, PLARGE_INTEGER Timeout)
{
    CHECK(Object==AdcTimerContext && Reason==Executive && Mode==KernelMode && !Alert &&
          !Timeout && AdcTimerDue>Time && !TimerSignaled);
    Time=AdcTimerDue;
    AdcTimerDue=0;
    AdcTimerCallback(TEST_ADC_TIMER,AdcTimerContext);
    CHECK(TimerSignaled);
    return STATUS_SUCCESS;
}

static VOID TestAdcDelay(VOID)
{
    TestIrql=PASSIVE_LEVEL;
    Time=0;
    CoarseSleep100ns=156250;
    CHECK(PmicBatteryAdcDelay(80) && Time==800 && !AdcTimerContext);
    CHECK(PmicBatteryAdcDelay(1280) && Time==13600 && !AdcTimerContext);
    CHECK(PmicAdcPollPause(0,26) && Time==23600 && !AdcTimerContext);
    TimerFail=TRUE;
    CHECK(PmicBatteryAdcDelay(1000) && Time==179850 && !AdcTimerContext);
    TimerFail=FALSE;
    CoarseSleep100ns=0;
}

static BOOLEAN KnownHandler(LPGUID Handler)
{
    static const GUID Pmic=MTK_PMIC_PRM_HANDLER_GUID, Rtc=MTK_RTC_ACPI_PRM_HANDLER_GUID;
    return RtlEqualMemory(Handler,&Pmic,sizeof(Pmic)) || RtlEqualMemory(Handler,&Rtc,sizeof(Rtc));
}
static NTSTATUS Entry(LPGUID Handler)
{
    CHECK(KnownHandler(Handler));
    if (Closed) return STATUS_PRM_INTERFACE_INACCESSIBLE;
    return Time<InsideUntil ? STATUS_PRM_CONCURRENT_OPERATION : STATUS_SUCCESS;
}
static NTSTATUS FakeLock(LPGUID Handler)
{
    ++Locks;
    NTSTATUS Status=Entry(Handler);
    if (Status!=STATUS_SUCCESS) return Status;
    if (LockError!=STATUS_SUCCESS) return LockError;
    CHECK(!Locked);
    if (Time<OthersUntil) return STATUS_PRM_MODULE_LOCKED;
    Locked=TRUE;
    return STATUS_SUCCESS;
}
static NTSTATUS FakeUnlock(LPGUID Handler)
{
    ++Unlocks;
    CHECK(Locked);
    NTSTATUS Status=Entry(Handler);
    if (Status!=STATUS_SUCCESS) return Status;
    Locked=FALSE;
    return UnlockError;
}
static NTSTATUS FakeQuery(LPGUID Handler, PBOOLEAN Found)
{
    CHECK(Locked && KnownHandler(Handler));
    ++Queries;
    *Found=TRUE;
    return STATUS_SUCCESS;
}
static NTSTATUS FakeInvoke(LPGUID Handler, PVOID Parameter, ULONG Reserved, PULONG64 EfiStatus)
{
    CHECK(Locked && Parameter && !Reserved);
    NTSTATUS Status=Entry(Handler);
    if (Status!=STATUS_SUCCESS) return Status;
    ++Invokes;
    if (!RealLease && !RealPmic && !RealRtc && RtlEqualMemory(Handler,&ModuleHandler,sizeof(ModuleHandler))) {
        MTK_PMIC_BROKER_REQUEST *Request=Parameter;
        Request->State=ReplyState;
        Request->Result=ReplyResult;
    }
    if (RealLease) {
        MTK_PMIC_BROKER_REQUEST *Request=Parameter;
        CHECK(Request->Version==MTK_PMIC_BROKER_VERSION_CONN_RAILS);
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
        MTK_PMIC_BROKER_REQUEST *Request=Parameter;
        CHECK(Request->Version==MTK_PMIC_BROKER_VERSION_KEY_IRQ && Request->Operation==MtkPmicBrokerQuery);
        Request->Flags=MTK_PMIC_BROKER_CAP_KEY_IRQ_LEASE | MTK_PMIC_BROKER_CAP_CAPTURED_KEY_ACK;
        Request->State=MtkPmicBrokerStateIdle;
        Request->Result=MtkPmicBrokerResultSuccess;
    }
    if (RealRtc) {
        MTK_RTC_EVENT_REQUEST *Request=Parameter;
        CHECK(Request->Command==MtkRtcAcpiReadPmicEvents);
        if (Request->Reserved==MTK_RTC_STEP_FIRST) {
            Request->Reserved=MTK_RTC_STEP_TICKET|1U;
        } else {
            CHECK(Request->Reserved==(MTK_RTC_STEP_TICKET|1U));
            Request->Reserved=0;
            Request->Events.Summary=PMIC_PSC_PENDING;
            Request->Events.KeyStatus=5;
        }
    }
    *EfiStatus=HandlerError;
    if (Invokes==DisturbAfter) Disturb();
    return STATUS_SUCCESS;
}
/* Pointers only: this succeeds before Windows opens PRM. */
static NTSTATUS TestGet(ULONG Version, PPRM_INTERFACE Interface)
{
    CHECK(Version==PRM_INTERFACE_V1 && TestIrql==PASSIVE_LEVEL);
    ++Gets;
    *Interface=(PRM_INTERFACE){PRM_INTERFACE_V1,FakeUnlock,FakeLock,FakeInvoke,FakeQuery};
    return STATUS_SUCCESS;
}

static VOID Reset(VOID)
{
    CHECK(!Locked && !Held && !Running);
    OwnerStats=(MTK_PRM_OWNER_STATS){0};
    Time=MS(5);
    InsideUntil=OthersUntil=0;
    Closed=RealRtc=RealPmic=RealLease=FALSE;
    LockError=UnlockError=STATUS_SUCCESS;
    HandlerError=StayInside=0;
    CloseInside=FALSE;
    ReplyState=MtkPmicBrokerStateIdle;
    ReplyResult=MtkPmicBrokerResultSuccess;
    Gets=Locks=Unlocks=Queries=Invokes=Bodies=DisturbAfter=0;
    TestIrql=PASSIVE_LEVEL;
}

static NTSTATUS Body(PVOID Context)
{
    PRM_INTERFACE Interface;
    GUID Pmic=MTK_PMIC_PRM_HANDLER_GUID, Rtc=MTK_RTC_ACPI_PRM_HANDLER_GUID;
    BOOLEAN Found=FALSE;
    MTK_PMIC_BROKER_REQUEST Data={0};
    ULONG64 EfiStatus=1;
    CHECK(Locked);
    ++Bodies;
    CHECK(MtkPrmScopedInterface(PRM_INTERFACE_V1+1,&Interface)==STATUS_INVALID_DEVICE_STATE);
    CHECK(MtkPrmScopedInterface(PRM_INTERFACE_V1,&Interface)==STATUS_SUCCESS);
    CHECK(!Interface.LockModule && !Interface.UnlockModule);
    CHECK(Interface.QueryHandler(&Pmic,&Found)==STATUS_SUCCESS && Found);
    CHECK(Interface.InvokeHandler(&Pmic,&Data,0,&EfiStatus)==STATUS_SUCCESS && !EfiStatus);
    /* An RTC method is one call; its reply is not a broker reply. */
    Data.State=MtkPmicBrokerStatePending;
    CHECK(Interface.InvokeHandler(&Rtc,&Data,0,&EfiStatus)==STATUS_SUCCESS);
    return Context ? *(NTSTATUS *)Context : STATUS_SUCCESS;
}

static VOID TestRun(VOID)
{
    MTK_PRM_STAGE Stage;
    PRM_INTERFACE Interface;
    Reset();
    CHECK(MtkPrmScopedInterface(PRM_INTERFACE_V1,&Interface)==STATUS_INVALID_DEVICE_STATE);
    CHECK(MtkPrmRun(Body,NULL,&Stage)==STATUS_SUCCESS && Stage==PrmStageNone);
    CHECK(Gets==1 && Locks==2 && Unlocks==2 && Queries==1 && Invokes==2 && Bodies==1 && !Locked && Time==MS(5));
    CHECK(MtkPrmScopedInterface(PRM_INTERFACE_V1,&Interface)==STATUS_INVALID_DEVICE_STATE);
    /* The body ran: whatever it returns is its result and is not made again. */
    NTSTATUS Result=STATUS_PRM_CONCURRENT_OPERATION;
    CHECK(MtkPrmRun(Body,&Result,&Stage)==Result && Stage==PrmStageNone && Bodies==2 && !Locked);
    /* ExGetPrmInterface may only be called at PASSIVE_LEVEL. */
    TestIrql=DISPATCH_LEVEL;
    CHECK(MtkPrmRun(Body,NULL,&Stage)==STATUS_INVALID_DEVICE_STATE && Stage==PrmStageInterface);
    CHECK(Gets==2 && Bodies==2);
    TestIrql=PASSIVE_LEVEL;
}

static VOID TestLockWait(VOID)
{
    MTK_PRM_STAGE Stage;
    MTK_PRM_OWNER_STATS Stats;
    /* MtkSd holds the module across one card power job (SdPower.c). */
    Reset();
    OthersUntil=Time+MS(349);
    CHECK(MtkPrmRun(Body,NULL,&Stage)==STATUS_SUCCESS && Bodies==1 && Locks==351 && Time==MS(354) && !Locked);
    /* An RTC method runs its handler without the lock. */
    Reset();
    InsideUntil=Time+MS(3);
    CHECK(MtkPrmRun(Body,NULL,&Stage)==STATUS_SUCCESS && Bodies==1 && Locks==5 && Time==MS(8) && !Locked);
    /* Not released in time: the reason. Nothing ran and nothing is held. */
    static const NTSTATUS Refusals[]={STATUS_PRM_MODULE_LOCKED,STATUS_PRM_CONCURRENT_OPERATION};
    for(ULONG Index=0;Index<RTL_NUMBER_OF(Refusals);++Index) {
        Reset();
        if(Index==0)OthersUntil=FOREVER; else InsideUntil=FOREVER;
        CHECK(MtkPrmRun(Body,NULL,&Stage)==Refusals[Index] && Stage==PrmStageLock);
        CHECK(!Bodies && !Unlocks && !Locked && Time==MS(5)+PRM_LIMIT_100NS);
        MtkPrmReadStats(&Stats);
        CHECK(!Stats.LockOk && Stats.LockRefused==1 && Stats.LastLockStatus==(ULONG)Refusals[Index] && !Stats.LockKept);
        OthersUntil=InsideUntil=0;
        CHECK(MtkPrmRun(Body,NULL,&Stage)==STATUS_SUCCESS && Stage==PrmStageNone && Bodies==1 && !Locked);
    }
    /* Any other answer is final. */
    static const NTSTATUS Errors[]={STATUS_PRM_HANDLER_NOT_FOUND,STATUS_PRM_MODULE_UPDATE_PENDING,
                                    STATUS_PRM_INTERFACE_INACCESSIBLE};
    for(ULONG Index=0;Index<RTL_NUMBER_OF(Errors);++Index) {
        Reset();
        LockError=Errors[Index];
        CHECK(MtkPrmRun(Body,NULL,&Stage)==Errors[Index] && Stage==PrmStageLock);
        CHECK(!Bodies && Locks==1 && !Unlocks && Time==MS(5));
    }
}

/* Body unlocks after each of its two handler calls. */
static VOID TestUnlockWait(VOID)
{
    MTK_PRM_STAGE Stage;
    MTK_PRM_OWNER_STATS Stats;
    Reset();
    StayInside=MS(7);
    DisturbAfter=2;
    CHECK(MtkPrmRun(Body,NULL,&Stage)==STATUS_SUCCESS && !Locked && Unlocks==9 && Time==MS(12));
    /* Still refused: the operation succeeded, the lock is this driver's. The
       next call uses it and ends it. */
    Reset();
    StayInside=FOREVER;
    DisturbAfter=2;
    CHECK(MtkPrmRun(Body,NULL,&Stage)==STATUS_SUCCESS && Stage==PrmStageNone && Locked && Locks==2);
    CHECK(Time==MS(5)+2*PRM_LIMIT_100NS);
    MtkPrmReadStats(&Stats);
    CHECK(Stats.LockOk==2 && Stats.UnlockOk==1 && Stats.UnlockRefused==2 && Stats.LockKept==1 &&
          Stats.LastUnlockStatus==(ULONG)STATUS_PRM_CONCURRENT_OPERATION);
    InsideUntil=0;
    CHECK(MtkPrmRun(Body,NULL,&Stage)==STATUS_SUCCESS && Bodies==2 && Locks==3 && Gets==1 && !Locked);
    MtkPrmReadStats(&Stats);
    CHECK(Stats.UnlockOk==3 && !Stats.LockKept);
    /* With no next run, the unload finishes it. */
    DisturbAfter=Invokes+2;
    CHECK(MtkPrmRun(Body,NULL,&Stage)==STATUS_SUCCESS && Locked);
    CHECK(MtkPrmDrain()==STATUS_PRM_CONCURRENT_OPERATION && Locked);
    InsideUntil=0;
    CHECK(MtkPrmDrain()==STATUS_SUCCESS && !Locked);
    ULONG Before=Unlocks;
    CHECK(MtkPrmDrain()==STATUS_SUCCESS && Unlocks==Before);
    /* A closed PRM did not unlock either. There is nothing to wait for. */
    Reset();
    CloseInside=TRUE;
    DisturbAfter=2;
    CHECK(MtkPrmRun(Body,NULL,&Stage)==STATUS_SUCCESS && Locked && Time==MS(5));
    Closed=FALSE;
    CHECK(MtkPrmDrain()==STATUS_SUCCESS && !Locked);
    /* Any other answer ends the lock. */
    Reset();
    UnlockError=STATUS_PRM_MODULE_UNLOCKED;
    CHECK(MtkPrmRun(Body,NULL,&Stage)==STATUS_SUCCESS && Unlocks==2);
    MtkPrmReadStats(&Stats);
    CHECK(!Stats.LockKept && Stats.LastUnlockStatus==(ULONG)STATUS_PRM_MODULE_UNLOCKED);
    UnlockError=STATUS_SUCCESS;
    CHECK(MtkPrmRun(Body,NULL,&Stage)==STATUS_SUCCESS && Locks==4 && !Locked);
}

static NTSTATUS Broker(USHORT State, USHORT Result)
{
    PRM_INTERFACE Interface;
    GUID Pmic=MTK_PMIC_PRM_HANDLER_GUID;
    MTK_PMIC_BROKER_REQUEST Data={0};
    ULONG64 EfiStatus=1;
    CHECK(MtkPrmScopedInterface(PRM_INTERFACE_V1,&Interface)==STATUS_SUCCESS);
    ReplyState=State;
    ReplyResult=Result;
    NTSTATUS Status=Interface.InvokeHandler(&Pmic,&Data,0,&EfiStatus);
    CHECK(EfiStatus==(Status==STATUS_SUCCESS?HandlerError:1U));
    return Status;
}

/* The module stays this driver's from the Begin of a job to its Ack and is
 * free for the others at any other time. */
static NTSTATUS JobsBody(PVOID Context)
{
    UNREFERENCED_PARAMETER(Context);
    /* Begin refused by the firmware: the job it waits for is another client's. */
    CHECK(Broker(MtkPmicBrokerStateIdle,MtkPmicBrokerResultBusy)==STATUS_SUCCESS && !Locked);
    CHECK(Broker(MtkPmicBrokerStatePending,MtkPmicBrokerResultInProgress)==STATUS_SUCCESS && Locked);
    /* A Step that did not run, or whose reply is lost, does not end the job. */
    CHECK(Broker(MtkPmicBrokerStateIdle,MtkPmicBrokerResultBusy)==STATUS_SUCCESS && Locked);
    HandlerError=1;
    CHECK(Broker(MtkPmicBrokerStateIdle,MtkPmicBrokerResultSuccess)==STATUS_SUCCESS && Locked);
    HandlerError=0;
    CHECK(Broker(MtkPmicBrokerStateDone,MtkPmicBrokerResultSuccess)==STATUS_SUCCESS && Locked && Locks==2);
    CHECK(Broker(MtkPmicBrokerStateIdle,MtkPmicBrokerResultSuccess)==STATUS_SUCCESS && !Locked);
    /* MtkSd powers the card between two jobs. */
    OthersUntil=Time+MS(20);
    CHECK(Broker(MtkPmicBrokerStatePending,MtkPmicBrokerResultInProgress)==STATUS_SUCCESS && Locked && Time==MS(25));
    CHECK(Broker(MtkPmicBrokerStateFault,MtkPmicBrokerResultTimeout)==STATUS_SUCCESS && Locked);
    CHECK(Broker(MtkPmicBrokerStateIdle,MtkPmicBrokerResultSuccess)==STATUS_SUCCESS && !Locked);
    /* It does not give the module back: the handler did not run. */
    PRM_INTERFACE Interface;
    GUID Pmic=MTK_PMIC_PRM_HANDLER_GUID;
    BOOLEAN Found=FALSE;
    ULONG Before=Invokes;
    OthersUntil=FOREVER;
    CHECK(Broker(MtkPmicBrokerStatePending,MtkPmicBrokerResultInProgress)==STATUS_PRM_CONCURRENT_OPERATION);
    CHECK(Invokes==Before && !Locked && Time==MS(25)+PRM_LIMIT_100NS);
    CHECK(MtkPrmScopedInterface(PRM_INTERFACE_V1,&Interface)==STATUS_SUCCESS);
    CHECK(Interface.QueryHandler(&Pmic,&Found)==STATUS_PRM_CONCURRENT_OPERATION && !Queries && !Found);
    OthersUntil=0;
    /* A job the call could not finish does not keep the module. */
    CHECK(Broker(MtkPmicBrokerStatePending,MtkPmicBrokerResultInProgress)==STATUS_SUCCESS && Locked);
    return STATUS_SUCCESS;
}

/* The job that an earlier run left open says nothing about the next one. */
static NTSTATUS BusyBody(PVOID Context)
{
    UNREFERENCED_PARAMETER(Context);
    CHECK(Broker(MtkPmicBrokerStateIdle,MtkPmicBrokerResultBusy)==STATUS_SUCCESS && !Locked);
    return STATUS_SUCCESS;
}

static VOID TestJobs(VOID)
{
    MTK_PRM_STAGE Stage;
    Reset();
    CHECK(MtkPrmRun(JobsBody,NULL,&Stage)==STATUS_SUCCESS && Stage==PrmStageNone && !Locked);
    CHECK(MtkPrmRun(BusyBody,NULL,&Stage)==STATUS_SUCCESS && !Locked);
}

static NTSTATUS RefusedInvokeBody(PVOID Context)
{
    UNREFERENCED_PARAMETER(Context);
    Disturb();
    NTSTATUS Status=Broker(MtkPmicBrokerStateIdle,MtkPmicBrokerResultSuccess);
    InsideUntil=0;
    return Status;
}

/* A refused invocation did not reach the handler. */
static VOID TestInvokeWait(VOID)
{
    MTK_PRM_STAGE Stage;
    Reset();
    StayInside=MS(2);
    CHECK(MtkPrmRun(RefusedInvokeBody,NULL,&Stage)==STATUS_SUCCESS && Invokes==1 && Time==MS(7) && !Locked);
    Reset();
    StayInside=FOREVER;
    CHECK(MtkPrmRun(RefusedInvokeBody,NULL,&Stage)==STATUS_PRM_CONCURRENT_OPERATION && Stage==PrmStageNone);
    CHECK(!Invokes && !Locked);
}

static VOID TestProbe(VOID)
{
    MTK_PRM_STAGE Stage;
    Reset();
    Closed=TRUE;
    CHECK(MtkPrmProbe()==STATUS_PRM_INTERFACE_INACCESSIBLE && Gets==1 && Locks==1 && !Unlocks && !Locked);
    CHECK(MtkPrmRun(Body,NULL,&Stage)==STATUS_PRM_INTERFACE_INACCESSIBLE && Stage==PrmStageLock && !Bodies);
    Closed=FALSE;
    CHECK(MtkPrmProbe()==STATUS_SUCCESS && Locks==3 && Unlocks==1 && !Invokes && !Locked);
}

typedef struct {
    MTK_PMIC_LEASE Lease;
    ULONG Read;
} TEST_LEASE;

static NTSTATUS LeaseAcquireBody(PVOID Context)
{
    TEST_LEASE *State=Context;
    CHECK(MtkPmicLeaseAcquire(&State->Lease,MtkPmicLeaseConnRails,0)==STATUS_SUCCESS && State->Lease.Lease==1);
    return STATUS_SUCCESS;
}
static NTSTATUS LeaseReadBody(PVOID Context)
{
    TEST_LEASE *State=Context;
    CHECK(MtkPrmScopedInterface(PRM_INTERFACE_V1,&State->Lease.Interface)==STATUS_SUCCESS);
    CHECK(MtkPmicLeaseRead(&State->Lease,0x1c58,&State->Read)==STATUS_SUCCESS && State->Read==0x1234);
    return STATUS_SUCCESS;
}
static NTSTATUS LeaseReleaseBody(PVOID Context)
{
    TEST_LEASE *State=Context;
    CHECK(MtkPrmScopedInterface(PRM_INTERFACE_V1,&State->Lease.Interface)==STATUS_SUCCESS);
    CHECK(MtkPmicLeaseRelease(&State->Lease)==STATUS_SUCCESS && !State->Lease.Lease);
    return STATUS_SUCCESS;
}
static NTSTATUS PmicBody(PVOID Context)
{
    UNREFERENCED_PARAMETER(Context);
    CHECK(MtkSpmPmicPrmQueryKeyIrq()==MaliOk);
    return STATUS_SUCCESS;
}
static NTSTATUS RtcBody(PVOID Context)
{
    MTK_RTC_PMIC_EVENTS *Events=Context;
    CHECK(MtkSpmRtcReadPmicEvents(Events)==MaliOk);
    CHECK(Events->Summary==PMIC_PSC_PENDING && Events->KeyStatus==5);
    return STATUS_SUCCESS;
}

/* Each client call is one lock and one unlock of the module per firmware job. */
static VOID TestClients(VOID)
{
    MTK_PRM_STAGE Stage;
    MTK_RTC_PMIC_EVENTS Events={0};
    TEST_LEASE Lease={0};
    Reset();
    RealPmic=TRUE;
    CHECK(MtkPrmRun(PmicBody,NULL,&Stage)==STATUS_SUCCESS && Locks==1 && Unlocks==1 && !Locked);
    RealPmic=FALSE;
    RealLease=TRUE;
    CHECK(MtkPrmRun(LeaseAcquireBody,&Lease,&Stage)==STATUS_SUCCESS && !Locked);
    CHECK(MtkPrmRun(LeaseReadBody,&Lease,&Stage)==STATUS_SUCCESS && !Locked);
    CHECK(MtkPrmRun(LeaseReleaseBody,&Lease,&Stage)==STATUS_SUCCESS && !Locked);
    CHECK(Locks==5 && Unlocks==5);
    RealLease=FALSE;
    RealRtc=TRUE;
    ULONG Before=Invokes;
    /* The module is free between two steps of an RTC request. */
    CHECK(MtkPrmRun(RtcBody,&Events,&Stage)==STATUS_SUCCESS && Invokes==Before+2 &&
          Locks==7 && Unlocks==7 && !Locked);
}

int TestMain(void)
{
    TestRun();
    TestLockWait();
    TestUnlockWait();
    TestJobs();
    TestInvokeWait();
    TestProbe();
    TestClients();
    TestAdcDelay();
    return (int)Failure;
}
