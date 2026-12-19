// SPDX-License-Identifier: BSD-2-Clause-Patent
/* The PMIC lease client (PmicLease.c) with the CONN rail lease against the
 * firmware broker core (MtkPmicBroker.c) and the CONN rail sequencer over a
 * WACS model. Only the kernel entry points are mocked. The audio leases run
 * the same client in Windows/MtkAudio/CapturePmicTest.c. */
#include "PmicLease.h"
#include <Library/MtkConnRails.h>
#include <Library/MtkPmicBroker.h>

static ULONG Failure;
__declspec(dllexport) volatile ULONG MtkPmicLeaseAssertionCount;
#define CHECK(X) do { \
    ++MtkPmicLeaseAssertionCount; \
    if (!(X) && !Failure) Failure = __LINE__; \
} while (0)

static NTSTATUS ModelGetInterface(ULONG Version, PPRM_INTERFACE Interface);
static KIRQL ModelIrql(VOID);
static ULONGLONG ModelTime(PULONG64 Counter);
static VOID ModelStall(ULONG Us);
static NTSTATUS ModelDelay(KPROCESSOR_MODE Mode, BOOLEAN Alertable, PLARGE_INTEGER Interval);
#define ExGetPrmInterface ModelGetInterface
#define KeGetCurrentIrql ModelIrql
#define KeQueryInterruptTimePrecise ModelTime
#define KeStallExecutionProcessor ModelStall
#define KeDelayExecutionThread ModelDelay
#include "PmicLease.c"

/* MTK_CONN_RAIL_IO callbacks, as MtkConn's Bootstrap.c adapts them. */
static int RailRead(void *Context, unsigned Address, unsigned *Value)
{
    ULONG Read = 0;
    NTSTATUS Status = Value ? MtkPmicLeaseRead(Context, Address, &Read) : STATUS_INVALID_PARAMETER;
    if (Status == STATUS_SUCCESS) *Value = Read;
    return Status;
}

static int RailWrite(void *Context, unsigned Address, unsigned Value)
{
    return MtkPmicLeaseWrite(Context, Address, MAXUSHORT, Value);
}

static MTK_PMIC_BROKER Broker;
static MTK_CONN_RAILS Rails;
static MTK_PMIC_LEASE Pmic;
static unsigned Registers[0x8000], Pins[0x400 / 4];
static unsigned Channel, Data, Response, Writes, Reads, Invocations, Locks, Unlocks;
static unsigned BusyCalls, IgnoreWrite, LoseOperation, FailUnlock, OwnedSteps, ForeignOnBegin;
static BOOLEAN Legacy, LoseWrite;
static unsigned BusyAdmission;
static ULONGLONG Time;
/* PRM answers that did not run, RefuseStatus (the PRM interface closed, or
 * another caller in the module), before a call reaches the model (~0U:
 * always); InvokeHandler only for RefuseOperation. */
static unsigned RefuseGet, RefuseLock, RefuseQuery, RefuseUnlock, RefuseInvoke, RefuseOperation;
static NTSTATUS RefuseStatus;
static unsigned Refusals, Pauses;
static LONGLONG LastPause;
static KIRQL Irql;

static BOOLEAN Refuse(unsigned *Count)
{
    if (!*Count) {
        return FALSE;
    }
    if (*Count != ~0U) {
        --*Count;
    }
    ++Refusals;
    return TRUE;
}

static MTK_PMIC_BROKER_IO_STATUS ModelRead(void *Context, uint32_t Offset, uint32_t *Value)
{
    CHECK(Context == &Broker);
    switch (Offset) {
    case 0: *Value = 1U; break;
    case 0x8A8: *Value = 0x8000U | (Channel << 1); break;
    case 0x894: *Value = Response; break;
    default: CHECK(FALSE); return MtkPmicBrokerIoFailed;
    }
    return MtkPmicBrokerIoOk;
}

static MTK_PMIC_BROKER_IO_STATUS ModelWrite(void *Context, uint32_t Offset, uint32_t Value)
{
    CHECK(Context == &Broker && MtkPmicBrokerWacsWriteAllowed(&Broker, Offset, Value));
    if (Offset == 0x884) {
        CHECK(!Channel && Value <= MAXUSHORT);
        Data = Value;
    } else if (Offset == 0x8A4) {
        CHECK(Channel == 6 && Value == 1);
        Channel = 0;
    } else {
        CHECK(Offset == 0x880 && !Channel);
        unsigned Address = Value & 0xFFFF;
        if (Address >= RTL_NUMBER_OF(Registers)) return MtkPmicBrokerIoFailed;
        if (Value & 0x20000000U) {
            ++Writes;
            if (Address == 0x1726) {
                Registers[0x1724] |= Data;
            } else if (Address == 0x1728) {
                Registers[0x1724] &= ~Data;
            } else if (Address != IgnoreWrite) {
                CHECK(Address != 0x1D2A);
                Registers[Address] = Data;
            }
        } else {
            ++Reads;
            Channel = 6;
            Response = Registers[Address];
            if (Address == 0x1C66 && (Registers[0x1C58] & 1)) Response |= 0x8000;
            if (Address == 0x1D2C && ((Registers[0x1D1C] | Registers[0x1D2A]) & 1)) Response |= 0x8000;
        }
    }
    return MtkPmicBrokerIoOk;
}

static uint64_t ModelUs(void *Context)
{
    CHECK(Context == &Broker);
    return Time / 10U;
}

static NTSTATUS ModelLock(LPGUID Guid)
{
    CHECK(RtlEqualMemory(Guid, &PmicHandler, sizeof(*Guid)) && Locks == Unlocks);
    if (Refuse(&RefuseLock)) {
        return RefuseStatus;
    }
    ++Locks;
    return STATUS_SUCCESS;
}

static NTSTATUS ModelUnlock(LPGUID Guid)
{
    CHECK(RtlEqualMemory(Guid, &PmicHandler, sizeof(*Guid)) && Locks == Unlocks + 1);
    if (Refuse(&RefuseUnlock)) {
        return RefuseStatus;
    }
    if (FailUnlock) {
        --FailUnlock;
        return STATUS_IO_DEVICE_ERROR;
    }
    ++Unlocks;
    return STATUS_SUCCESS;
}

static NTSTATUS ModelQuery(LPGUID Guid, PBOOLEAN Present)
{
    CHECK(RtlEqualMemory(Guid, &PmicHandler, sizeof(*Guid)) && Locks == Unlocks + 1);
    if (Refuse(&RefuseQuery)) {
        return RefuseStatus;
    }
    *Present = TRUE;
    return STATUS_SUCCESS;
}

static NTSTATUS ModelInvoke(LPGUID Guid, PVOID Buffer, ULONG Reserved, PULONG64 EfiStatus)
{
    CHECK(RtlEqualMemory(Guid, &PmicHandler, sizeof(*Guid)) && !Reserved && Locks == Unlocks + 1);
    MTK_PMIC_BROKER_REQUEST *Request = Buffer;
    if ((unsigned)Request->Operation == RefuseOperation && Refuse(&RefuseInvoke)) {
        return RefuseStatus;
    }
    MTK_PMIC_BROKER_REQUEST Input = *Request;
    MTK_PMIC_BROKER_IO Io = {&Broker, ModelRead, ModelWrite, ModelUs};
    unsigned Before = Writes;
    ++Invocations;
    *EfiStatus = 0;
    if (Legacy) {
        Request->Result = MtkPmicBrokerResultInvalid;
    } else if (BusyAdmission && Request->Operation == MtkPmicBrokerAcquireConnRails) {
        --BusyAdmission;
        Request->Result = MtkPmicBrokerResultBusy;
    } else if (BusyCalls && Request->Operation == MtkPmicBrokerBeginConnWrite) {
        --BusyCalls;
        Request->Result = MtkPmicBrokerResultBusy;
    } else {
        int OtherOwned = Request->Operation == MtkPmicBrokerStep && OwnedSteps != 0;
        if (OtherOwned) --OwnedSteps;
        /* Feed the real broker response to the Windows adapter unmodified. */
        if (ForeignOnBegin && Request->Operation == MtkPmicBrokerBeginConnRead) {
            --ForeignOnBegin;
            MTK_PMIC_BROKER_REQUEST Foreign = {0};
            Foreign.Size = sizeof(Foreign);
            Foreign.Version = MTK_PMIC_BROKER_VERSION;
            Foreign.Operation = MtkPmicBrokerBeginRead;
            Foreign.Address = 0x1520U;
            CHECK(MtkPmicBrokerHandle(&Broker, &Io, 0, &Foreign) == MtkPmicBrokerResultInProgress);
            const uint64_t Job = Foreign.Generation;
            const unsigned CommandsBefore = Reads + Writes;
            CHECK(MtkPmicBrokerHandle(&Broker, &Io, 0, Request) == MtkPmicBrokerResultBusy);
            CHECK(Reads + Writes == CommandsBefore && Broker.Generation == Job &&
                  Broker.State == MtkPmicBrokerStatePending && Broker.Address == 0x1520U);
            /* Complete the other owner before delivering the original Busy
               reply. The Windows adapter, not the fixture, retries CONN. */
            for (unsigned Index = 0; Index < 8 && Broker.State == MtkPmicBrokerStatePending; ++Index) {
                Foreign = (MTK_PMIC_BROKER_REQUEST){0};
                Foreign.Size = sizeof(Foreign);
                Foreign.Version = MTK_PMIC_BROKER_VERSION;
                Foreign.Operation = MtkPmicBrokerStep;
                Foreign.Generation = Job;
                (void)MtkPmicBrokerHandle(&Broker, &Io, 0, &Foreign);
            }
            CHECK(Broker.State == MtkPmicBrokerStateDone && Reads + Writes == CommandsBefore + 1 &&
                  Foreign.Value == Registers[0x1520]);
            Foreign = (MTK_PMIC_BROKER_REQUEST){0};
            Foreign.Size = sizeof(Foreign);
            Foreign.Version = MTK_PMIC_BROKER_VERSION;
            Foreign.Operation = MtkPmicBrokerAck;
            Foreign.Generation = Job;
            CHECK(MtkPmicBrokerHandle(&Broker, &Io, 0, &Foreign) == MtkPmicBrokerResultSuccess);
        } else {
            (void)MtkPmicBrokerHandle(&Broker, &Io, OtherOwned, Request);
        }
    }
    if ((LoseOperation && LoseOperation == Input.Operation) || (LoseWrite && Writes != Before)) {
        LoseOperation = 0;
        LoseWrite = FALSE;
        return STATUS_IO_DEVICE_ERROR;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS ModelGetInterface(ULONG Version, PPRM_INTERFACE Interface)
{
    CHECK(Version == PRM_INTERFACE_V1);
    if (Refuse(&RefuseGet)) {
        return RefuseStatus;
    }
    *Interface = (PRM_INTERFACE){Version, ModelUnlock, ModelLock, ModelInvoke, ModelQuery};
    return STATUS_SUCCESS;
}

static KIRQL ModelIrql(VOID)
{
    return Irql;
}

/* The 1 ms pause after a session call another caller kept out. */
static NTSTATUS ModelDelay(KPROCESSOR_MODE Mode, BOOLEAN Alertable, PLARGE_INTEGER Interval)
{
    CHECK(Mode == KernelMode && !Alertable && Interval && Interval->QuadPart < 0 && Irql == PASSIVE_LEVEL);
    if (!Interval) {
        return STATUS_INVALID_PARAMETER;
    }
    ++Pauses;
    LastPause = Interval->QuadPart;
    Time += (ULONGLONG)-Interval->QuadPart;
    return STATUS_SUCCESS;
}

static ULONGLONG ModelTime(PULONG64 Counter)
{
    *Counter = Time;
    return Time;
}

static VOID ModelStall(ULONG Us)
{
    CHECK(Us > 0 && Us <= 300U);
    Time += (ULONGLONG)Us * 10U;
}

static int ReadPin(void *Context, unsigned Offset, unsigned *Value)
{
    CHECK(Context == &Pmic && Pmic.Lease && Offset < sizeof(Pins) && !(Offset & 3U));
    *Value = Pins[Offset / 4U];
    return 0;
}

static int WritePin(void *Context, unsigned Offset, unsigned Value)
{
    CHECK(Context == &Pmic && Pmic.Lease && Offset < sizeof(Pins) && !(Offset & 3U));
    Pins[Offset / 4U] = Value;
    return 0;
}

static int WaitUs(void *Context, unsigned Us)
{
    CHECK(Context == &Pmic && Pmic.Lease);
    ModelStall(Us);
    return 0;
}

static int Authorized(void *Context, MTK_CONN_RAIL Rail)
{
    CHECK(Context == &Pmic && Rail <= MtkConnRuntimeVcn33);
    return Pmic.Lease && !Pmic.Uncertain;
}

static VOID Reset(VOID)
{
    MtkPmicBrokerInitialize(&Broker);
    RtlZeroMemory(&Rails, sizeof(Rails));
    RtlZeroMemory(&Pmic, sizeof(Pmic));
    RtlZeroMemory(Registers, sizeof(Registers));
    RtlZeroMemory(Pins, sizeof(Pins));
    Channel = Data = Response = Writes = Reads = Invocations = Locks = Unlocks = 0;
    BusyCalls = IgnoreWrite = LoseOperation = FailUnlock = OwnedSteps = ForeignOnBegin = BusyAdmission = 0;
    Legacy = LoseWrite = FALSE;
    Time = 0;
    RefuseGet = RefuseLock = RefuseQuery = RefuseUnlock = RefuseInvoke = Refusals = Pauses = 0;
    RefuseOperation = ~0U;
    RefuseStatus = STATUS_PRM_INTERFACE_INACCESSIBLE;
    LastPause = 0;
    Irql = PASSIVE_LEVEL;
}

static VOID TestRails(unsigned Adie)
{
    Reset();
    Registers[0x1C58] = 0x100;
    Registers[0x1E8C] = 0xB352;
    Registers[0x1E28] = 0x1840;
    Registers[0x1720] = 1;
    Registers[0x1724] = 0x20;
    Registers[0x172A] = 0x30;
    Registers[0x172E] = 0x60;
    Registers[0x170A] = 0x40;
    Pins[0x380 / 4] = 0x30000;
    CHECK(MtkPmicLeaseAcquire(&Pmic, MtkPmicLeaseConnRails, 0) == STATUS_SUCCESS && Pmic.Lease == Broker.ConnLeaseToken);
    CHECK(!Reads && !Writes && Locks == 1 && Unlocks == 1 && !Pmic.ModuleLocked);
    const MTK_CONN_RAIL_IO Io = {&Pmic, RailRead, RailWrite, ReadPin, WritePin,
                                WaitUs, Authorized};
    CHECK(MtkConnRailsInit(&Rails, &Io) == MtkConnPowerOk);
    BusyCalls = 3;
    OwnedSteps = 2;
    CHECK(MtkConnRailsAcquireRuntime(&Rails, Adie, &Rails) == MtkConnPowerOk);
    CHECK(!BusyCalls && !OwnedSteps && Reads && Writes && Broker.ConnDirty && !Pmic.Uncertain);
    CHECK(MtkConnRailsCheckRuntime(&Rails, &Rails) == MtkConnPowerOk);
    CHECK(Registers[0x1C58] == 0x101 && Registers[0x1E8C] == 0xBC50);
    if (Adie == 0x6631) {
        CHECK(Registers[0x1E28] == 0x1940 && Registers[0x1D1C] == 1U);
    } else {
        CHECK(Registers[0x1724] == 0x30 && (Pins[0x120 / 4] & 0x10));
    }
    CHECK(MtkPmicLeaseRelease(&Pmic) == STATUS_INVALID_DEVICE_STATE && Pmic.Lease && !Pmic.ModuleLocked);
    IgnoreWrite = 0x1C58;
    CHECK(MtkConnRailsReleaseRuntime(&Rails, &Rails) == MtkConnPowerIoError && Broker.ConnDirty);
    CHECK(Pmic.Lease && !Pmic.Uncertain && !MtkPmicBrokerBlocksUfs(&Broker));
    IgnoreWrite = 0;
    CHECK(MtkConnRailsReleaseRuntime(&Rails, &Rails) == MtkConnPowerOk);
    CHECK(Registers[0x1C58] == 0x100 && Registers[0x1E8C] == 0xB352 && Registers[0x1E28] == 0x1840);
    CHECK(Registers[0x1724] == 0x20 && Registers[0x172A] == 0x30 && Registers[0x172E] == 0x60 &&
          Registers[0x170A] == 0x40 && Pins[0x380 / 4] == 0x30000 && !Pins[0x120 / 4]);
    CHECK(MtkPmicLeaseRelease(&Pmic) == STATUS_SUCCESS && !Broker.ConnLeaseToken);
    CHECK(!Pmic.Lease && !Pmic.ModuleLocked && Unlocks == Locks && Locks > 1);
}

static VOID TestFailures(VOID)
{
    Reset();
    Legacy = TRUE;
    CHECK(MtkPmicLeaseAcquire(&Pmic, MtkPmicLeaseConnRails, 0) == STATUS_NOT_SUPPORTED && Locks == Unlocks && !Reads && !Writes);
    Legacy = FALSE;
    CHECK(MtkPmicLeaseAcquire(&Pmic, MtkPmicLeaseConnRails, 0) == STATUS_SUCCESS && Pmic.Lease);
    unsigned Value = 27;
    CHECK(RailRead(&Pmic, 0x1CD8, &Value) == STATUS_INVALID_PARAMETER && Value == 27);
    CHECK(RailWrite(&Pmic, 0x1D2A, 1) == STATUS_INVALID_PARAMETER && !Reads && !Writes);
    BusyCalls = 5000;
    CHECK(RailWrite(&Pmic, 0x1C58, 1) == STATUS_DEVICE_BUSY && !Pmic.Uncertain);
    CHECK(BusyCalls && !Reads && !Writes);
    LoseOperation = MtkPmicBrokerReleaseConnRails;
    CHECK(MtkPmicLeaseRelease(&Pmic) == STATUS_IO_DEVICE_ERROR);
    CHECK(!Broker.ConnLeaseToken && Pmic.Lease && !Pmic.ModuleLocked && Locks == Unlocks);
    CHECK(MtkPmicLeaseRelease(&Pmic) == STATUS_SUCCESS && !Pmic.Lease && Locks == Unlocks);

    Reset();
    CHECK(MtkPmicLeaseAcquire(&Pmic, MtkPmicLeaseConnRails, 0) == STATUS_SUCCESS && Pmic.Lease);
    /* A lost Step reply is asked again; the write is never replayed. */
    LoseWrite = TRUE;
    CHECK(RailWrite(&Pmic, 0x1C58, 1) == STATUS_SUCCESS);
    CHECK(!Pmic.Uncertain && !Pmic.Outstanding && Pmic.Lease && !Pmic.ModuleLocked &&
          Registers[0x1C58] == 1U && Writes == 1U && Locks == Unlocks);
    CHECK(RailWrite(&Pmic, 0x1C58, 0) == STATUS_SUCCESS && Registers[0x1C58] == 0U);
    CHECK(MtkPmicLeaseRelease(&Pmic) == STATUS_SUCCESS && !Pmic.Lease && Locks == Unlocks);
}

/* A job that cannot finish in its budget is left to the next call, never
 * to the module lock. The broker keeps it, or its result, for the owner. */
static VOID TestLeftJobs(VOID)
{
    unsigned Value = 0;

    /* UFS holds WACS2 past the budget: the job is left, the module free. */
    Reset();
    CHECK(MtkPmicLeaseAcquire(&Pmic, MtkPmicLeaseConnRails, 0) == STATUS_SUCCESS);
    Registers[0x1C66] = 0x55;
    OwnedSteps = ~0U;
    ULONGLONG Start = Time;
    CHECK(RailRead(&Pmic, 0x1C66, &Value) == STATUS_IO_TIMEOUT && Value == 0);
    CHECK(Pmic.Uncertain && Pmic.Outstanding == Broker.Generation && !Pmic.ModuleLocked &&
          Locks == Unlocks && Pauses && Time - Start >= PMIC_LEASE_JOB_100NS);
    CHECK(Broker.State == MtkPmicBrokerStatePending);
    /* Another caller after the owner went quiet takes the job over. */
    OwnedSteps = 0;
    Time += (MTK_PMIC_BROKER_STALE_US + 1ULL) * 10ULL;
    {
        MTK_PMIC_BROKER_IO Io = {&Broker, ModelRead, ModelWrite, ModelUs};
        CHECK(!MtkPmicBrokerService(&Broker, &Io, 0) && Broker.State == MtkPmicBrokerStateIdle);
    }
    /* The owner's next call collects the result, then runs its own job. */
    Registers[0x1C66] = 0x66;
    CHECK(RailRead(&Pmic, 0x1C66, &Value) == STATUS_SUCCESS && Value == 0x66);
    CHECK(!Pmic.Uncertain && !Pmic.Outstanding && Locks == Unlocks && Reads == 2);

    /* Still pending at the next call: the owner finishes it itself. */
    OwnedSteps = ~0U;
    CHECK(RailRead(&Pmic, 0x1C66, &Value) == STATUS_IO_TIMEOUT && Pmic.Outstanding);
    OwnedSteps = 0;
    CHECK(RailRead(&Pmic, 0x1C66, &Value) == STATUS_SUCCESS && Value == 0x66 && !Pmic.Outstanding);

    /* A channel stuck busy faults the job; the owner's Ack closes it once
       WACS2 is idle again, and nothing is replayed. */
    unsigned PriorReads = Reads;
    Channel = 1;
    CHECK(RailRead(&Pmic, 0x1C66, &Value) == STATUS_IO_TIMEOUT && Pmic.Outstanding &&
          !Pmic.Uncertain && Broker.State == MtkPmicBrokerStateFault && !Pmic.ModuleLocked);
    CHECK(MtkPmicBrokerBlocksUfs(&Broker) && Reads == PriorReads);
    Channel = 0;
    CHECK(RailRead(&Pmic, 0x1C66, &Value) == STATUS_SUCCESS && Value == 0x66 && !Pmic.Outstanding &&
          !MtkPmicBrokerBlocksUfs(&Broker) && Reads == PriorReads + 1);
    CHECK(MtkPmicLeaseRelease(&Pmic) == STATUS_SUCCESS && !Pmic.Lease && Locks == Unlocks);
}

/* A refusal before a job starts can be reported immediately. A refusal
 * after the broker accepts a job leaves that job to the next call. */
static VOID TestPrmNotRun(VOID)
{
    ULONGLONG Since = MAXULONGLONG;
    unsigned Value = 0;

    /* Preserve the exact reason from GetInterface and LockModule. */
    Reset();
    RefuseGet = RefuseLock = 1;
    CHECK(MtkPmicLeaseAcquire(&Pmic, MtkPmicLeaseConnRails, 0) == STATUS_PRM_INTERFACE_INACCESSIBLE && Refusals == 1 &&
          !Pmic.ModuleLocked && !Pmic.Lease && !Pmic.Uncertain && !Locks && !Invocations && !Pauses && !Time);
    CHECK(MtkPmicLeaseAcquire(&Pmic, MtkPmicLeaseConnRails, 0) == STATUS_PRM_INTERFACE_INACCESSIBLE && !Pmic.ModuleLocked && !Pmic.Lease &&
          !Pmic.Uncertain && !Locks && !Pauses && !Time);
    CHECK(MtkPmicLeaseAcquire(&Pmic, MtkPmicLeaseConnRails, 0) == STATUS_SUCCESS && Pmic.Lease == Broker.ConnLeaseToken && Locks == 1);
    CHECK(MtkPmicLeaseRelease(&Pmic) == STATUS_SUCCESS && Locks == Unlocks);
    /* The query and the acquire job not run: unlocked again, not uncertain. */
    Reset();
    RefuseQuery = 1;
    CHECK(MtkPmicLeaseAcquire(&Pmic, MtkPmicLeaseConnRails, 0) == STATUS_PRM_INTERFACE_INACCESSIBLE && !Pmic.ModuleLocked &&
          !Pmic.Uncertain && Locks == 1 && Unlocks == 1 && !Invocations && !Pauses);
    Reset();
    RefuseOperation = MtkPmicBrokerQuery;
    RefuseInvoke = 1;
    CHECK(MtkPmicLeaseAcquire(&Pmic, MtkPmicLeaseConnRails, 0) == STATUS_PRM_INTERFACE_INACCESSIBLE && !Pmic.ModuleLocked &&
          !Pmic.Uncertain && Locks == 1 && Unlocks == 1 && !Invocations && !Pauses);
    Reset();
    RefuseOperation = MtkPmicBrokerAcquireConnRails;
    RefuseInvoke = 1;
    CHECK(MtkPmicLeaseAcquire(&Pmic, MtkPmicLeaseConnRails, 0) == STATUS_PRM_INTERFACE_INACCESSIBLE && !Pmic.ModuleLocked && !Pmic.Lease &&
          !Pmic.Uncertain && Unlocks == 1 && !Broker.ConnLeaseToken);
    /* The broker accepted the acquire, but the Ack did not run. PRM was
       open for the Begin: an I/O error, not an early-boot deferral. */
    Reset();
    RefuseOperation = MtkPmicBrokerAck;
    RefuseInvoke = 1;
    CHECK(MtkPmicLeaseAcquire(&Pmic, MtkPmicLeaseConnRails, 0) == STATUS_IO_DEVICE_ERROR && !Pmic.ModuleLocked &&
          !Pmic.Uncertain && Pmic.Outstanding == Broker.ConnLeaseToken && !Pmic.Lease &&
          Broker.ConnLeaseToken && Locks == Unlocks && !Pauses);
    /* The next call acknowledges the grant, which becomes the lease. */
    CHECK(MtkPmicLeaseAcquire(&Pmic, MtkPmicLeaseConnRails, 0) == STATUS_SUCCESS &&
          Pmic.Lease == Broker.ConnLeaseToken && !Pmic.Outstanding && Locks == Unlocks);
    CHECK(MtkPmicLeaseRelease(&Pmic) == STATUS_SUCCESS && !Pmic.Lease && !Broker.ConnLeaseToken);
    /* Left unacknowledged past the stale time, the grant is withdrawn and
       the next acquire takes a fresh one. */
    Reset();
    RefuseOperation = MtkPmicBrokerAck;
    RefuseInvoke = 1;
    CHECK(MtkPmicLeaseAcquire(&Pmic, MtkPmicLeaseConnRails, 0) == STATUS_IO_DEVICE_ERROR && Pmic.Outstanding);
    ULONGLONG Withdrawn = Pmic.Outstanding;
    Time += (MTK_PMIC_BROKER_STALE_US + 1ULL) * 10ULL;
    {
        MTK_PMIC_BROKER_IO Io = {&Broker, ModelRead, ModelWrite, ModelUs};
        CHECK(!MtkPmicBrokerService(&Broker, &Io, 0) && !Broker.ConnLeaseToken);
    }
    CHECK(MtkPmicLeaseAcquire(&Pmic, MtkPmicLeaseConnRails, 0) == STATUS_SUCCESS &&
          Pmic.Lease > Withdrawn && Pmic.Lease == Broker.ConnLeaseToken && !Pmic.Outstanding);
    CHECK(MtkPmicLeaseRelease(&Pmic) == STATUS_SUCCESS && !Pmic.Lease && Locks == Unlocks);

    /* A job's Begin did not run. The caller keeps its lease. */
    Reset();
    CHECK(MtkPmicLeaseAcquire(&Pmic, MtkPmicLeaseConnRails, 0) == STATUS_SUCCESS);
    RefuseOperation = MtkPmicBrokerBeginConnRead;
    RefuseInvoke = 1;
    CHECK(RailRead(&Pmic, 0x1C66, &Value) == STATUS_PRM_INTERFACE_INACCESSIBLE &&
          Value == 0 && Pmic.Lease && !Pmic.Uncertain);
    Registers[0x1C66] = 0x77;
    Registers[0x1520] = 0x1234;
    ForeignOnBegin = 1;
    CHECK(RailRead(&Pmic, 0x1C66, &Value) == STATUS_SUCCESS && Value == 0x77 &&
          !ForeignOnBegin && !Pmic.Uncertain && !Pmic.ModuleLocked);
    /* Release not run: not ready, the lease kept; then released. */
    RefuseOperation = MtkPmicBrokerReleaseConnRails;
    RefuseInvoke = 1;
    CHECK(MtkPmicLeaseRelease(&Pmic) == STATUS_PRM_INTERFACE_INACCESSIBLE && Pmic.Lease && !Pmic.ModuleLocked &&
          !Pmic.Uncertain);
    CHECK(MtkPmicLeaseRelease(&Pmic) == STATUS_SUCCESS && !Pmic.Lease && !Pmic.ModuleLocked && Locks == Unlocks);
    /* A known retained module pin is drained before a fresh attempt.
       The refused drain does not invoke or touch the hardware lease. */
    Reset();
    CHECK(MtkPmicLeaseAcquire(&Pmic, MtkPmicLeaseConnRails, 0) == STATUS_SUCCESS);
    RefuseUnlock = 2;
    CHECK(MtkPmicLeaseRelease(&Pmic) == STATUS_PRM_INTERFACE_INACCESSIBLE && !Pmic.Lease && Pmic.ModuleLocked &&
          !Pmic.Uncertain);
    unsigned Before = Invocations, PriorLocks = Locks;
    CHECK(MtkPmicLeaseAcquire(&Pmic, MtkPmicLeaseConnRails, MTK_PMIC_LEASE_TRY) == STATUS_PRM_INTERFACE_INACCESSIBLE &&
          Pmic.LastAcquireStep == MtkPmicLeaseStepDrainModule &&
          Pmic.LastAcquireUnlock == STATUS_PRM_INTERFACE_INACCESSIBLE &&
          Pmic.LastAcquireLockRaw == STATUS_SUCCESS &&
          Invocations == Before && Locks == PriorLocks && !Pauses);
    CHECK(MtkPmicLeaseAcquire(&Pmic, MtkPmicLeaseConnRails, 0) == STATUS_SUCCESS && Pmic.Lease &&
          !Pmic.ModuleLocked && !Pmic.Uncertain && Locks == Unlocks && Locks == PriorLocks + 1);

    /* Release-only on stop keeps a completed acquire and its active rails. */
    Reset();
    RefuseUnlock = 1;
    CHECK(MtkPmicLeaseAcquire(&Pmic, MtkPmicLeaseConnRails, 0) == STATUS_PRM_INTERFACE_INACCESSIBLE && Pmic.Lease && Pmic.ModuleLocked);
    ULONGLONG Lease = Pmic.Lease;
    Before = Invocations;
    CHECK(MtkPmicLeaseAcquire(&Pmic, MtkPmicLeaseConnRails, 0) == STATUS_DEVICE_BUSY && Invocations == Before &&
          Pmic.Lease == Lease && Pmic.ModuleLocked);
    CHECK(MtkPmicLeaseDrainModule(&Pmic) == STATUS_SUCCESS && Invocations == Before &&
          Pmic.Lease == Lease && Broker.ConnLeaseToken == Lease && !Pmic.ModuleLocked && Locks == Unlocks);
    CHECK(MtkPmicLeaseRelease(&Pmic) == STATUS_SUCCESS && !Pmic.Lease);

    /* Contention on session calls: 1 ms pauses, then on. */
    Reset();
    RefuseStatus = STATUS_PRM_CONCURRENT_OPERATION;
    RefuseLock = RefuseQuery = 2;
    CHECK(MtkPmicLeaseAcquire(&Pmic, MtkPmicLeaseConnRails, 0) == STATUS_SUCCESS && Pmic.Lease && Pauses == 4 &&
          LastPause == -PMIC_LEASE_CONTENDED_PAUSE_100NS);
    RefuseUnlock = 2;
    CHECK(MtkPmicLeaseRelease(&Pmic) == STATUS_SUCCESS && !Pmic.ModuleLocked && Pauses == 6);
    /* Up to 50 ms, then busy: nothing held. */
    Reset();
    RefuseStatus = STATUS_PRM_CONCURRENT_OPERATION;
    RefuseLock = ~0U;
    CHECK(MtkPmicLeaseAcquire(&Pmic, MtkPmicLeaseConnRails, 0) == STATUS_DEVICE_BUSY && !Pmic.ModuleLocked && !Pmic.Uncertain &&
          Pauses == 50 && Refusals == 51 && Time == PMIC_LEASE_CONTENDED_LIMIT_100NS);
    /* An already locked module is a lock-only retry, not an authorization
     * to invoke or unlock on behalf of a different transaction. */
    Reset();
    RefuseStatus = STATUS_PRM_MODULE_ALREADY_LOCKED;
    RefuseLock = 3;
    CHECK(MtkPmicLeaseAcquire(&Pmic, MtkPmicLeaseConnRails, 0) == STATUS_SUCCESS && Pmic.Lease &&
          Pauses == 3 && Refusals == 3 && Locks == 1 && Unlocks == 1);
    CHECK(MtkPmicLeaseRelease(&Pmic) == STATUS_SUCCESS && Locks == Unlocks);
    Reset();
    RefuseStatus = STATUS_PRM_MODULE_ALREADY_LOCKED;
    RefuseLock = ~0U;
    CHECK(MtkPmicLeaseAcquire(&Pmic, MtkPmicLeaseConnRails, 0) == STATUS_DEVICE_BUSY && !Pmic.ModuleLocked &&
          !Pmic.Uncertain && !Locks && !Unlocks && !Invocations && Pauses == 50);
    /* On an invocation it is a wire Busy: stalls, no pause, inside the job too. */
    Reset();
    CHECK(MtkPmicLeaseAcquire(&Pmic, MtkPmicLeaseConnRails, 0) == STATUS_SUCCESS);
    Registers[0x1C66] = 0x1234;
    RefuseStatus = STATUS_PRM_CONCURRENT_OPERATION;
    RefuseOperation = MtkPmicBrokerStep;
    RefuseInvoke = 5;
    CHECK(RailRead(&Pmic, 0x1C66, &Value) == STATUS_SUCCESS && Value == 0x1234 && !Pmic.Uncertain &&
          !Pauses);
    /* A Begin kept out for its whole budget: about 1 ms of 10 us polls,
       then 1 ms sleeps, then busy with nothing accepted. */
    RefuseOperation = MtkPmicBrokerBeginConnRead;
    RefuseInvoke = ~0U;
    ULONGLONG Start = Time;
    CHECK(RailRead(&Pmic, 0x1C66, &Value) == STATUS_DEVICE_BUSY && !Pmic.Uncertain && !Pmic.Outstanding &&
          Pauses && LastPause == -PMIC_LEASE_SLEEP_100NS && Time - Start >= PMIC_LEASE_BEGIN_100NS &&
          !Pmic.ModuleLocked);

    /* No pause above PASSIVE_LEVEL, after 50 ms or for another status. */
    Reset();
    Irql = APC_LEVEL;
    CHECK(!PmicContended(STATUS_PRM_CONCURRENT_OPERATION, &Since) && Since == MAXULONGLONG);
    Irql = PASSIVE_LEVEL;
    CHECK(!PmicContended(STATUS_PRM_INTERFACE_INACCESSIBLE, &Since) &&
          !PmicContended(STATUS_DEVICE_BUSY, &Since) && !PmicContended(STATUS_SUCCESS, &Since));
    Time = PMIC_LEASE_CONTENDED_LIMIT_100NS + 1;
    Since = 1;
    CHECK(!PmicContended(STATUS_PRM_CONCURRENT_OPERATION, &Since) && !Pauses);
    Reset();
    CHECK(MtkPmicLeaseAcquire(&Pmic, MtkPmicLeaseConnRails, 0) == STATUS_SUCCESS);
    FailUnlock = 1;
    /* An unlock that failed is finished by the next call. */
    CHECK(MtkPmicLeaseRelease(&Pmic) == STATUS_IO_DEVICE_ERROR && Pmic.ModuleLocked && !Pmic.Uncertain &&
          !Pmic.Lease && !Pauses);
    CHECK(MtkPmicLeaseRelease(&Pmic) == STATUS_SUCCESS && !Pmic.ModuleLocked && Locks == Unlocks && !Pauses);
    CHECK(MtkPmicLeaseDrainModule(&Pmic) == STATUS_SUCCESS && Locks == Unlocks);
    CHECK(MtkPmicLeaseAcquire(&Pmic, MtkPmicLeaseConnRails, 0) == STATUS_SUCCESS);
    FailUnlock = 1;
    CHECK(MtkPmicLeaseRelease(&Pmic) == STATUS_IO_DEVICE_ERROR && Pmic.ModuleLocked);
    CHECK(MtkPmicLeaseDrainModule(&Pmic) == STATUS_SUCCESS && !Pmic.ModuleLocked && Locks == Unlocks);
}

static void TestDeferredAdmission(VOID)
{
    Reset();
    RefuseStatus = STATUS_PRM_MODULE_ALREADY_LOCKED;
    RefuseLock = 2;
    for (unsigned Attempt = 0; Attempt < 2; ++Attempt) {
        CHECK(MtkPmicLeaseAcquire(&Pmic, MtkPmicLeaseConnRails, MTK_PMIC_LEASE_TRY) == STATUS_DEVICE_BUSY &&
              Pmic.LastAcquireLockRaw == STATUS_PRM_MODULE_ALREADY_LOCKED &&
              Pmic.LastAcquireStep == MtkPmicLeaseStepLockModule &&
              !Pmic.ModuleLocked && !Pmic.Uncertain && !Pmic.Lease &&
              !Invocations && !Locks && !Unlocks && !Pauses);
    }
    CHECK(MtkPmicLeaseAcquire(&Pmic, MtkPmicLeaseConnRails, MTK_PMIC_LEASE_TRY) == STATUS_SUCCESS &&
          Pmic.LastAcquireLockRaw == STATUS_SUCCESS && Pmic.Lease &&
          Locks == Unlocks && !Pauses && !Reads && !Writes);
    CHECK(MtkPmicLeaseRelease(&Pmic) == STATUS_SUCCESS && !Pmic.Lease && Locks == Unlocks);
    /* A blocked admission must give an independent owner a chance to
       advance while no CONN lease, WACS operation or PRM pin is held. */
    static const MTK_PMIC_LEASE_STEP Stages[] = {
        MtkPmicLeaseStepQueryHandler, MtkPmicLeaseStepQueryBroker,
        MtkPmicLeaseStepAcquire
    };
    for (unsigned Case = 0; Case < sizeof(Stages) / sizeof(Stages[0]); ++Case) {
        Reset();
        RefuseStatus = STATUS_PRM_CONCURRENT_OPERATION;
        if (Case == 0) RefuseQuery = 1;
        if (Case == 1) { RefuseOperation = MtkPmicBrokerQuery; RefuseInvoke = 1; }
        if (Case == 2) BusyAdmission = 1;
        ULONGLONG Start = Time;
        CHECK(MtkPmicLeaseAcquire(&Pmic, MtkPmicLeaseConnRails, MTK_PMIC_LEASE_TRY) == STATUS_DEVICE_BUSY &&
              Pmic.LastAcquireStep == Stages[Case] &&
              Pmic.LastAcquireFailure == STATUS_DEVICE_BUSY &&
              Pmic.LastAcquireUnlock == STATUS_SUCCESS &&
              !Pmic.ModuleLocked && !Pmic.Uncertain && !Pmic.Lease &&
              Locks == 1 && Unlocks == 1 && !Pauses && !Reads && !Writes);
        CHECK(Time - Start < PMIC_LEASE_JOB_100NS);
        CHECK(MtkPmicLeaseAcquire(&Pmic, MtkPmicLeaseConnRails, MTK_PMIC_LEASE_TRY) == STATUS_SUCCESS &&
              Pmic.Lease && Locks == Unlocks && !Pauses);
        CHECK(MtkPmicLeaseRelease(&Pmic) == STATUS_SUCCESS &&
              !Pmic.Lease && Locks == Unlocks);
    }
}

static void TestAcquireDiagnostics(VOID)
{
    Reset();
    RefuseStatus = STATUS_PRM_INTERFACE_INACCESSIBLE;
    RefuseGet = 1;
    CHECK(MtkPmicLeaseAcquire(&Pmic, MtkPmicLeaseConnRails, 0) == STATUS_PRM_INTERFACE_INACCESSIBLE &&
          Pmic.LastAcquireStep == MtkPmicLeaseStepGetInterface &&
          Pmic.LastAcquireFailure == STATUS_PRM_INTERFACE_INACCESSIBLE &&
          Pmic.LastAcquireUnlock == STATUS_SUCCESS && !Locks && !Unlocks);
    Reset();
    RefuseStatus = STATUS_PRM_INTERFACE_INACCESSIBLE;
    RefuseQuery = 1;
    CHECK(MtkPmicLeaseAcquire(&Pmic, MtkPmicLeaseConnRails, 0) == STATUS_PRM_INTERFACE_INACCESSIBLE &&
          Pmic.LastAcquireStep == MtkPmicLeaseStepQueryHandler && Locks == Unlocks);
    Reset();
    RefuseStatus = STATUS_PRM_INTERFACE_INACCESSIBLE;
    RefuseOperation = MtkPmicBrokerQuery;
    RefuseInvoke = 1;
    FailUnlock = 1;
    CHECK(MtkPmicLeaseAcquire(&Pmic, MtkPmicLeaseConnRails, 0) == STATUS_IO_DEVICE_ERROR &&
          Pmic.LastAcquireStep == MtkPmicLeaseStepQueryBroker &&
          Pmic.LastAcquireFailure == STATUS_PRM_INTERFACE_INACCESSIBLE &&
          Pmic.LastAcquireUnlock == STATUS_IO_DEVICE_ERROR && Pmic.ModuleLocked && !Pmic.Uncertain);
    CHECK(MtkPmicLeaseRelease(&Pmic) == STATUS_SUCCESS && !Pmic.ModuleLocked && Locks == Unlocks);
}

static MTK_PMIC_BROKER_REQUEST GaugeWire(USHORT Operation, ULONGLONG Token, ULONG Address)
{
    MTK_PMIC_BROKER_REQUEST Req = {0};
    Req.Size = sizeof(Req);
    Req.Version = MTK_PMIC_BROKER_VERSION_GAUGE;
    Req.Operation = Operation;
    Req.Generation = Token;
    Req.Address = Address;
    GUID Guid = PmicHandler;
    ULONGLONG Efi = MAXULONGLONG;
    CHECK(ModelInvoke(&Guid, &Req, 0, &Efi) == STATUS_SUCCESS && Efi == 0);
    return Req;
}

static VOID TestBatteryInterleave(VOID)
{
    Reset();
    Registers[0x1088] = 0xBEEF;
    Registers[0x1C66] = 0x42;
    CHECK(MtkPmicLeaseAcquire(&Pmic, MtkPmicLeaseConnRails, 0) == STATUS_SUCCESS && Pmic.Lease && !Pmic.ModuleLocked);
    ULONGLONG ConnLease = Pmic.Lease;
    GUID Guid = PmicHandler;
    unsigned Conn = 0;
    CHECK(RailRead(&Pmic, 0x1C66, &Conn) == STATUS_SUCCESS && Conn == 0x42);

    // A sibling can actually acquire the shared Windows module and complete
    // its first gauge sample while the CONN firmware rail token stays live.
    CHECK(Locks == Unlocks && ModelLock(&Guid) == STATUS_SUCCESS);
    MTK_PMIC_BROKER_REQUEST Req = GaugeWire(MtkPmicBrokerAcquireGaugeLease, 0, 0);
    ULONGLONG GaugeLease = Req.Generation;
    CHECK(Req.Result == MtkPmicBrokerResultSuccess && GaugeLease && GaugeLease != ConnLease);
    CHECK(GaugeWire(MtkPmicBrokerAck, GaugeLease, 0).Result == MtkPmicBrokerResultSuccess);
    Req = GaugeWire(MtkPmicBrokerBeginGaugeRead, GaugeLease, 0x1088);
    CHECK(Req.Result == MtkPmicBrokerResultInProgress);
    ULONGLONG Job = Req.Generation;
    for (unsigned i = 0; i < 8 && Req.State == MtkPmicBrokerStatePending; ++i)
        Req = GaugeWire(MtkPmicBrokerStep, Job, 0);
    CHECK(Req.State == MtkPmicBrokerStateDone && Req.Result == MtkPmicBrokerResultSuccess &&
          Req.Value == 0xBEEF);
    CHECK(GaugeWire(MtkPmicBrokerAck, Job, 0).Result == MtkPmicBrokerResultSuccess);
    CHECK(GaugeWire(MtkPmicBrokerReleaseGaugeLease, GaugeLease, 0).Result == MtkPmicBrokerResultSuccess);
    CHECK(ModelUnlock(&Guid) == STATUS_SUCCESS && Locks == Unlocks);
    CHECK(Broker.ConnLeaseToken == ConnLease && !Broker.GaugeLeaseToken);
    CHECK(RailRead(&Pmic, 0x1C66, &Conn) == STATUS_SUCCESS && Conn == 0x42);
    CHECK(MtkPmicLeaseRelease(&Pmic) == STATUS_SUCCESS && Locks == Unlocks);

    // A module with no surviving rail journal may not touch the old rails.
    Reset();
    CHECK(MtkPmicLeaseAcquire(&Pmic, MtkPmicLeaseConnRails, 0) == STATUS_SUCCESS);
    ULONGLONG OldLease = Pmic.Lease;
    MtkPmicBrokerInitialize(&Broker);
    CHECK(RailWrite(&Pmic, 0x1C58, 1) == STATUS_INVALID_DEVICE_STATE &&
          !Reads && !Writes && Pmic.Lease == OldLease && !Pmic.ModuleLocked &&
          Locks == Unlocks);
}

ULONG TestMain(VOID)
{
    TestAcquireDiagnostics();
    TestDeferredAdmission();
    TestBatteryInterleave();
    TestRails(0x6631);
    TestRails(0x6635);
    TestFailures();
    TestLeftJobs();
    TestPrmNotRun();
    return Failure;
}
