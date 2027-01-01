// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "PmicLease.h"
#include <Library/MtkPmicBroker.h>
#include "../Tools/T70Delay.h"
#if !defined(MTK_PMIC_PRM_HOST_TEST) && !defined(ExGetPrmInterface)
#include "PrmSession.h"
#define ExGetPrmInterface MtkPrmScopedInterface
#endif

/* Broker polls: about 1 ms of 10 us polls, then 1 ms sleeps (all callers run
 * at PASSIVE_LEVEL). The firmware lock is also held by EFI runtime RTC calls
 * and UFS power jobs, and the broker takes over a job whose owner has not
 * called for MTK_PMIC_BROKER_STALE_US. A Begin waits up to 100 ms, past that
 * takeover; an accepted job gets 250 ms before it is left outstanding. */
#define PMIC_LEASE_POLL_US 10U
#define PMIC_LEASE_SPIN_POLLS 100U
#define PMIC_LEASE_SLEEP_100NS 10000LL
#define PMIC_LEASE_BEGIN_100NS 1000000ULL
#define PMIC_LEASE_JOB_100NS 2500000ULL
/* Consecutive lost or malformed Step/Ack replies before giving up; both are
 * safe to ask again for the same job. */
#define PMIC_LEASE_MAX_LOST 8U
/* PmicSettle/PmicClose: the broker no longer holds the job as live. PmicCall
 * never returns this status, so it cannot be confused with a call result. */
#define PMIC_JOB_GONE STATUS_INVALID_DEVICE_STATE

C_ASSERT(sizeof(MTK_PMIC_BROKER_REQUEST) == 64U);

static const GUID PmicHandler = MTK_PMIC_PRM_HANDLER_GUID;

/* What differs between the leases. Everything else is one protocol. */
typedef struct {
    USHORT Version;
    USHORT Acquire, Release, Read, Write;
    ULONG Capability;
    /* Request Value is Mask << 16 | Data and Done returns the register as
       read back; otherwise Done echoes the whole-register value. */
    BOOLEAN MaskedWrite;
    /* Return a contended acquire job at once even without TRY: a playback
       open must not stall behind another lease owner's job. */
    BOOLEAN YieldAcquire;
} PMIC_LEASE_KIND;

static const PMIC_LEASE_KIND Kinds[] = {
    [MtkPmicLeaseConnRails] = {
        MTK_PMIC_BROKER_VERSION_CONN_RAILS, MtkPmicBrokerAcquireConnRails,
        MtkPmicBrokerReleaseConnRails, MtkPmicBrokerBeginConnRead, MtkPmicBrokerBeginConnWrite,
        MTK_PMIC_BROKER_CAP_CONN_RAIL_LEASE, FALSE, FALSE},
    [MtkPmicLeaseAudioCapture] = {
        MTK_PMIC_BROKER_VERSION_AUDIO, MtkPmicBrokerAcquireAudioLease,
        MtkPmicBrokerReleaseAudioLease, MtkPmicBrokerBeginAudioRead, MtkPmicBrokerBeginAudioWrite,
        MTK_PMIC_BROKER_CAP_AUDIO_LEASE, TRUE, FALSE},
    [MtkPmicLeaseAudioHeadphone] = {
        MTK_PMIC_BROKER_VERSION_HEADPHONE, MtkPmicBrokerAcquireAudioLease,
        MtkPmicBrokerReleaseAudioLease, MtkPmicBrokerBeginAudioRead, MtkPmicBrokerBeginAudioWrite,
        MTK_PMIC_BROKER_CAP_HEADPHONE, TRUE, TRUE},
    [MtkPmicLeaseAudioDuplex] = {
        MTK_PMIC_BROKER_VERSION_AUDIO_DUPLEX, MtkPmicBrokerAcquireAudioLease,
        MtkPmicBrokerReleaseAudioLease, MtkPmicBrokerBeginAudioRead, MtkPmicBrokerBeginAudioWrite,
        MTK_PMIC_BROKER_CAP_AUDIO_DUPLEX, TRUE, TRUE},
};

typedef struct {
    ULONGLONG Start;
    BOOLEAN YieldOnBusy;
    ULONGLONG Budget;
    ULONG Waits;
    USHORT Version;
} PMIC_LEASE_POLL;

static ULONGLONG PmicNow(VOID)
{
    ULONGLONG Counter;
    return KeQueryInterruptTimePrecise(&Counter);
}

static PMIC_LEASE_POLL PmicPoll(USHORT Version, ULONGLONG Budget, BOOLEAN YieldOnBusy)
{
    PMIC_LEASE_POLL Poll = {PmicNow(), YieldOnBusy, Budget, 0, Version};
    return Poll;
}

/* Wait before asking the broker again. */
static VOID PmicPollWait(PMIC_LEASE_POLL *Poll)
{
    if (Poll->Waits++ < PMIC_LEASE_SPIN_POLLS) {
        KeStallExecutionProcessor(PMIC_LEASE_POLL_US);
        return;
    }
    LARGE_INTEGER Delay;
    Delay.QuadPart = -PMIC_LEASE_SLEEP_100NS;
    (VOID)T70DelayThread(KernelMode, FALSE, &Delay);
}

/* The caller runs inside the module lock (PrmSession.c), which also waits out
 * a refused invocation; one still refused is a broker Busy here. */
static NTSTATUS PmicCall(MTK_PMIC_LEASE *Pmic, PMIC_LEASE_POLL *Poll,
                         USHORT Operation, ULONGLONG Generation, ULONG Address,
                         ULONG Value, MTK_PMIC_BROKER_REQUEST *Reply)
{
    const USHORT Version = Poll->Version;
    while (PmicNow() - Poll->Start < Poll->Budget) {
        GUID Guid = PmicHandler;
        ULONGLONG EfiStatus = MAXULONGLONG;
        *Reply = (MTK_PMIC_BROKER_REQUEST){0};
        Reply->Size = sizeof(*Reply);
        Reply->Version = Version;
        Reply->Operation = Operation;
        Reply->Generation = Generation;
        Reply->Address = Address;
        Reply->Value = Value;
        NTSTATUS Status = Pmic->Interface.InvokeHandler(&Guid, Reply, 0, &EfiStatus);
        if (Status == STATUS_PRM_INTERFACE_INACCESSIBLE) {
            return Status;
        }
        if (Status == STATUS_PRM_CONCURRENT_OPERATION) {
            if (Poll->YieldOnBusy) return STATUS_DEVICE_BUSY;
            PmicPollWait(Poll);
            continue;
        }
        if (Status != STATUS_SUCCESS || EfiStatus) {
            return STATUS_IO_DEVICE_ERROR;
        }
        if (Reply->Size != sizeof(*Reply) || Reply->Version != Version ||
            Reply->Operation != Operation || Reply->Reserved0 || Reply->Reserved[0] ||
            Reply->Reserved[1] || Reply->Reserved[2] || Reply->State > MtkPmicBrokerStateFault ||
            Reply->Result > MtkPmicBrokerResultExhausted ||
            (Reply->Flags && (Operation != MtkPmicBrokerQuery || Reply->Result != MtkPmicBrokerResultSuccess))) {
            return STATUS_DEVICE_DATA_ERROR;
        }
        if (Reply->Result != MtkPmicBrokerResultBusy) {
            return STATUS_SUCCESS;
        }
        if (Reply->State != MtkPmicBrokerStateIdle || Reply->Generation != Generation ||
            Reply->Address != Address || Reply->Value != Value) {
            return STATUS_DEVICE_DATA_ERROR;
        }
        if (Poll->YieldOnBusy) return STATUS_DEVICE_BUSY;
        PmicPollWait(Poll);
    }
    return STATUS_DEVICE_BUSY;
}

static NTSTATUS PmicResult(ULONG Result)
{
    switch (Result) {
    case MtkPmicBrokerResultInvalid: return STATUS_INVALID_PARAMETER;
    case MtkPmicBrokerResultWrongState:
    case MtkPmicBrokerResultStaleGeneration: return STATUS_INVALID_DEVICE_STATE;
    case MtkPmicBrokerResultExhausted: return STATUS_INTEGER_OVERFLOW;
    case MtkPmicBrokerResultIoError: return STATUS_IO_DEVICE_ERROR;
    case MtkPmicBrokerResultTimeout: return STATUS_IO_TIMEOUT;
    default: return STATUS_DEVICE_DATA_ERROR;
    }
}

static BOOLEAN BeginRejected(const MTK_PMIC_BROKER_REQUEST *Reply)
{
    return Reply->State == MtkPmicBrokerStateIdle &&
           (Reply->Result == MtkPmicBrokerResultInvalid ||
            Reply->Result == MtkPmicBrokerResultWrongState ||
            Reply->Result == MtkPmicBrokerResultStaleGeneration ||
            Reply->Result == MtkPmicBrokerResultExhausted);
}

static VOID PmicForget(MTK_PMIC_LEASE *Pmic)
{
    Pmic->Outstanding = 0;
    Pmic->OutstandingOperation = 0;
    Pmic->Uncertain = FALSE;
}

/* The job left to the next call. Uncertain while its outcome is unknown. */
static VOID PmicLeave(MTK_PMIC_LEASE *Pmic, ULONGLONG Job, USHORT Operation, BOOLEAN Known)
{
    Pmic->Outstanding = Job;
    Pmic->OutstandingKind = Pmic->Kind;
    Pmic->OutstandingOperation = Operation;
    Pmic->Uncertain = !Known;
}

/* Step an accepted job until it leaves Pending. PMIC_JOB_GONE: the broker
 * no longer has the job as live (Idle and stale or wrong state); only its
 * Ack can still tell whether it was acknowledged. A lost or malformed reply
 * is asked again: Step never replays a finished phase. */
static NTSTATUS PmicSettle(MTK_PMIC_LEASE *Pmic, PMIC_LEASE_POLL *Poll, ULONGLONG Job,
                           MTK_PMIC_BROKER_REQUEST *Reply)
{
    ULONG Lost = 0;
    for (;;) {
        NTSTATUS Status = PmicCall(Pmic, Poll, MtkPmicBrokerStep, Job, 0, 0, Reply);
        if (Status == STATUS_DEVICE_BUSY || Status == STATUS_PRM_INTERFACE_INACCESSIBLE) return Status;
        if (Status == STATUS_SUCCESS && Reply->State == MtkPmicBrokerStateIdle &&
            (Reply->Result == MtkPmicBrokerResultStaleGeneration ||
             Reply->Result == MtkPmicBrokerResultWrongState)) {
            return PMIC_JOB_GONE;
        }
        if (Status == STATUS_SUCCESS && Reply->Generation != Job) Status = STATUS_DEVICE_DATA_ERROR;
        if (Status == STATUS_SUCCESS) {
            Lost = 0;
            if (Reply->State != MtkPmicBrokerStatePending) return STATUS_SUCCESS;
            if (Reply->Result != MtkPmicBrokerResultInProgress) return STATUS_DEVICE_DATA_ERROR;
        } else if (++Lost >= PMIC_LEASE_MAX_LOST) {
            return Status;
        }
        if (PmicNow() - Poll->Start >= Poll->Budget) return STATUS_DEVICE_BUSY;
        PmicPollWait(Poll);
    }
}

/* Acknowledge a terminal job: frees a Done journal, and closes a Fault once
 * the broker finds WACS2 idle (Busy until then). PMIC_JOB_GONE: the job
 * was neither live nor acknowledged (a lease grant the broker withdrew). */
static NTSTATUS PmicClose(MTK_PMIC_LEASE *Pmic, PMIC_LEASE_POLL *Poll, ULONGLONG Job,
                          MTK_PMIC_BROKER_REQUEST *Reply)
{
    ULONG Lost = 0;
    for (;;) {
        NTSTATUS Status = PmicCall(Pmic, Poll, MtkPmicBrokerAck, Job, 0, 0, Reply);
        if (Status == STATUS_DEVICE_BUSY || Status == STATUS_PRM_INTERFACE_INACCESSIBLE) return Status;
        if (Status == STATUS_SUCCESS) {
            if (Reply->State == MtkPmicBrokerStateIdle && Reply->Result == MtkPmicBrokerResultSuccess &&
                Reply->Generation == Job) {
                return STATUS_SUCCESS;
            }
            if (Reply->State == MtkPmicBrokerStateIdle &&
                (Reply->Result == MtkPmicBrokerResultStaleGeneration ||
                 Reply->Result == MtkPmicBrokerResultWrongState)) {
                return PMIC_JOB_GONE;
            }
            Status = STATUS_DEVICE_DATA_ERROR;
        }
        if (++Lost >= PMIC_LEASE_MAX_LOST) return Status;
        if (PmicNow() - Poll->Start >= Poll->Budget) return STATUS_DEVICE_BUSY;
        PmicPollWait(Poll);
    }
}

/* Settle the job this owner left at an earlier call, before any new job:
 * the broker keeps it, or its result after a takeover, for its owner. An
 * acquire that turns out granted and acknowledged becomes the lease. */
static NTSTATUS PmicResolve(MTK_PMIC_LEASE *Pmic, BOOLEAN YieldOnBusy)
{
    if (!Pmic->Outstanding) return STATUS_SUCCESS;
    const PMIC_LEASE_KIND *Kind = &Kinds[Pmic->OutstandingKind];
    const ULONGLONG Job = Pmic->Outstanding;
    PMIC_LEASE_POLL Poll = PmicPoll(Kind->Version, PMIC_LEASE_JOB_100NS, YieldOnBusy);
    MTK_PMIC_BROKER_REQUEST Reply;
    NTSTATUS Status = PmicSettle(Pmic, &Poll, Job, &Reply);
    BOOLEAN Granted = FALSE;
    if (Status == STATUS_SUCCESS) {
        Granted = Reply.State == MtkPmicBrokerStateDone && Reply.Result == MtkPmicBrokerResultSuccess;
        /* The outcome is known now; only its Ack may be outstanding. */
        Pmic->Uncertain = FALSE;
    } else if (Status != PMIC_JOB_GONE) {
        return Status == STATUS_PRM_INTERFACE_INACCESSIBLE ? Status : STATUS_DEVICE_BUSY;
    } else {
        /* An acquire acknowledged before its reply was lost is still held. */
        Granted = TRUE;
    }
    Status = PmicClose(Pmic, &Poll, Job, &Reply);
    if (Status == PMIC_JOB_GONE) {
        PmicForget(Pmic);
        return STATUS_SUCCESS;
    }
    if (Status != STATUS_SUCCESS) {
        return Status == STATUS_PRM_INTERFACE_INACCESSIBLE ? Status : STATUS_DEVICE_BUSY;
    }
    if (Granted && Pmic->OutstandingOperation == Kind->Acquire && !Pmic->Lease) {
        Pmic->Lease = Job;
        Pmic->Kind = Pmic->OutstandingKind;
    }
    PmicForget(Pmic);
    return STATUS_SUCCESS;
}

/* One broker job. A write may complete Invalid (CONN: the broker refused
 * the rail value) or IoError (the read back differs); both are acknowledged
 * and reported. A job that cannot be finished within its budget is left to
 * the next call (PmicResolve). */
static NTSTATUS PmicJob(MTK_PMIC_LEASE *Pmic, USHORT Operation, ULONG Address,
                        ULONG Value, PULONG ReadValue, BOOLEAN YieldOnBusy)
{
    const PMIC_LEASE_KIND *Kind = &Kinds[Pmic->Kind];
    BOOLEAN Acquire = Operation == Kind->Acquire;
    BOOLEAN Write = Operation == Kind->Write;
    BOOLEAN Masked = Write && Kind->MaskedWrite;
    ULONG Mask = Value >> 16, Data = Value & 0xFFFFU;
    PMIC_LEASE_POLL Poll = PmicPoll(Kind->Version, PMIC_LEASE_BEGIN_100NS, YieldOnBusy);
    MTK_PMIC_BROKER_REQUEST Reply;
    NTSTATUS Status = PmicCall(Pmic, &Poll, Operation, Pmic->Lease, Address, Value, &Reply);
    if (Status != STATUS_SUCCESS) {
        /* Busy or closed: nothing was accepted. A lost reply: the broker
           finishes and retires a job whose owner never calls again. */
        return Status;
    }
    if (BeginRejected(&Reply)) {
        return PmicResult(Reply.Result);
    }
    ULONGLONG Job = Reply.Generation;
    if (Job <= Pmic->Lease || Reply.Address != Address || Reply.Value != Value ||
        (Acquire ? (Reply.State != MtkPmicBrokerStateDone || Reply.Result != MtkPmicBrokerResultSuccess)
                 : (Reply.State != MtkPmicBrokerStatePending || Reply.Result != MtkPmicBrokerResultInProgress))) {
        return STATUS_DEVICE_DATA_ERROR;
    }
    /* A job was accepted: it is this owner's until acknowledged. */
    PmicLeave(Pmic, Job, Operation, Acquire);
    Poll = PmicPoll(Kind->Version, PMIC_LEASE_JOB_100NS, FALSE);
    if (Reply.State == MtkPmicBrokerStatePending) {
        Status = PmicSettle(Pmic, &Poll, Job, &Reply);
        if (Status != STATUS_SUCCESS) {
            /* Busy past the budget, or lost: the next call settles it. PRM
               was open for the Begin, so this is no early-boot deferral. */
            return Status == STATUS_PRM_INTERFACE_INACCESSIBLE ? STATUS_IO_DEVICE_ERROR : STATUS_IO_TIMEOUT;
        }
    }
    /* A masked write reports the register as read back; every other job
       echoes the request value. */
    if (Reply.Address != Address) {
        return STATUS_DEVICE_DATA_ERROR;
    }
    Pmic->Uncertain = FALSE;
    if (Reply.State == MtkPmicBrokerStateFault) {
        ULONG Fault = Reply.Result;
        Status = PmicClose(Pmic, &Poll, Job, &Reply);
        if (Status == STATUS_SUCCESS || Status == PMIC_JOB_GONE) PmicForget(Pmic);
        return PmicResult(Fault);
    }
    if (Reply.State != MtkPmicBrokerStateDone ||
        (Reply.Result != MtkPmicBrokerResultSuccess &&
         (!Write || (Reply.Result != MtkPmicBrokerResultInvalid && Reply.Result != MtkPmicBrokerResultIoError))) ||
        (ReadValue || Masked ? Reply.Value > MAXUSHORT : Reply.Value != Value) ||
        (Masked && Reply.Result == MtkPmicBrokerResultSuccess && (Reply.Value & Mask) != Data)) {
        /* Acknowledge what the broker reports; never use it. */
        Status = PmicClose(Pmic, &Poll, Job, &Reply);
        if (Status == STATUS_SUCCESS || Status == PMIC_JOB_GONE) PmicForget(Pmic);
        return STATUS_DEVICE_DATA_ERROR;
    }
    ULONG Result = Reply.Result;
    ULONG CompleteValue = Reply.Value;
    Status = PmicClose(Pmic, &Poll, Job, &Reply);
    if (Status == PMIC_JOB_GONE && Acquire) {
        /* A lease grant the broker withdrew before its Ack: not held. */
        PmicForget(Pmic);
        return STATUS_DEVICE_BUSY;
    }
    if (Status == PMIC_JOB_GONE) {
        /* Finished and retired by the broker: the result above stands. */
        Status = STATUS_SUCCESS;
    } else if (Status == STATUS_SUCCESS && Reply.Value != CompleteValue) {
        PmicForget(Pmic);
        return STATUS_DEVICE_DATA_ERROR;
    }
    if (Status != STATUS_SUCCESS) {
        /* Done, Ack not delivered. The next call acknowledges it; an
           acquire is held only once acknowledged. */
        if (Acquire) return Status == STATUS_PRM_INTERFACE_INACCESSIBLE ? STATUS_IO_DEVICE_ERROR : STATUS_IO_TIMEOUT;
        if (Result != MtkPmicBrokerResultSuccess) return PmicResult(Result);
        if (ReadValue) *ReadValue = CompleteValue;
        return STATUS_SUCCESS;
    }
    PmicForget(Pmic);
    if (Result != MtkPmicBrokerResultSuccess) {
        return PmicResult(Result);
    }
    if (Acquire) {
        Pmic->Lease = Job;
    }
    if (ReadValue) {
        *ReadValue = CompleteValue;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS PmicLeaseJob(MTK_PMIC_LEASE *Pmic, USHORT Operation, ULONG Address,
                             ULONG Value, PULONG ReadValue)
{
    /* A lease the firmware no longer holds answers stale or wrong state;
       never silently reacquire or replay. */
    NTSTATUS Status = PmicResolve(Pmic, FALSE);
    if (Status != STATUS_SUCCESS) return Status;
    return !Pmic->Lease ? STATUS_DEVICE_NOT_READY :
        PmicJob(Pmic, Operation, Address, Value, ReadValue, FALSE);
}

static NTSTATUS PmicAcquire(MTK_PMIC_LEASE *Pmic, MTK_PMIC_LEASE_KIND Kind, BOOLEAN Try)
{
    const BOOLEAN Yield = Try || Kinds[Kind].YieldAcquire;
    const ULONG Capability = Kinds[Kind].Capability;
    Pmic->LastAcquireStep = MtkPmicLeaseStepGetInterface;
    NTSTATUS Status = ExGetPrmInterface(PRM_INTERFACE_V1, &Pmic->Interface);
    if (Status != STATUS_SUCCESS) return Status;
    Pmic->LastAcquireStep = MtkPmicLeaseStepQueryHandler;
    BOOLEAN Present = FALSE;
    GUID Guid = PmicHandler;
    Status = Pmic->Interface.QueryHandler(&Guid, &Present);
    if (Status != STATUS_SUCCESS) return Status;
    if (!Present) return STATUS_NOT_SUPPORTED;
    Pmic->LastAcquireStep = MtkPmicLeaseStepQueryBroker;
    PMIC_LEASE_POLL Poll = PmicPoll(Kinds[Kind].Version, PMIC_LEASE_BEGIN_100NS, Try);
    MTK_PMIC_BROKER_REQUEST Reply;
    Status = PmicCall(Pmic, &Poll, MtkPmicBrokerQuery, 0, 0, 0, &Reply);
    if (Status != STATUS_SUCCESS) return Status;
    /* Older firmware answers an unknown version Invalid. */
    if (Reply.Result == MtkPmicBrokerResultInvalid || (Reply.Flags & Capability) == 0) return STATUS_NOT_SUPPORTED;
    if (Reply.State != MtkPmicBrokerStateIdle || Reply.Result != MtkPmicBrokerResultSuccess ||
        Reply.Flags != Capability || Reply.Generation || Reply.Address || Reply.Value) {
        return STATUS_DEVICE_DATA_ERROR;
    }
    Pmic->LastAcquireStep = MtkPmicLeaseStepAcquire;
    Status = PmicResolve(Pmic, Yield);
    if (Status != STATUS_SUCCESS) return Status;
    /* A settled acquire of another kind is held: not this one. */
    if (Pmic->Lease) return Pmic->Kind == Kind ? STATUS_SUCCESS : STATUS_DEVICE_BUSY;
    Pmic->Kind = Kind;
    return PmicJob(Pmic, Kinds[Kind].Acquire, 0, 0, NULL, Yield);
}

NTSTATUS MtkPmicLeaseAcquire(MTK_PMIC_LEASE *Pmic, MTK_PMIC_LEASE_KIND Kind, ULONG Flags)
{
    if (!Pmic || Kind < MtkPmicLeaseConnRails || Kind > MtkPmicLeaseAudioDuplex ||
        (Flags & ~(MTK_PMIC_LEASE_TRY | MTK_PMIC_LEASE_DEFER_BEFORE_LOCK)) ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    Pmic->LastAcquireStep = MtkPmicLeaseStepNone;
    Pmic->LastAcquireFailure = STATUS_SUCCESS;
    Pmic->LastAcquireUnlock = STATUS_SUCCESS;
    Pmic->LastAcquireLockRaw = STATUS_SUCCESS;
    if (Pmic->Lease) {
        return STATUS_DEVICE_BUSY;
    }
    NTSTATUS Status = PmicAcquire(Pmic, Kind, (Flags & MTK_PMIC_LEASE_TRY) != 0);
    if (Status == STATUS_SUCCESS) Pmic->LastAcquireStep = MtkPmicLeaseStepNone;
    Pmic->LastAcquireFailure = Status;
    return (Flags & MTK_PMIC_LEASE_DEFER_BEFORE_LOCK) &&
           Status == STATUS_PRM_INTERFACE_INACCESSIBLE ? STATUS_DEVICE_NOT_READY : Status;
}

NTSTATUS MtkPmicLeaseRelease(MTK_PMIC_LEASE *Pmic)
{
    if (!Pmic || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (!Pmic->Lease && !Pmic->Outstanding) return STATUS_SUCCESS;
    /* A left job is settled first; a settled acquire is released too. */
    NTSTATUS Status = PmicResolve(Pmic, FALSE);
    if (Status != STATUS_SUCCESS || !Pmic->Lease) return Status;
    PMIC_LEASE_POLL Poll = PmicPoll(Kinds[Pmic->Kind].Version, PMIC_LEASE_BEGIN_100NS, FALSE);
    MTK_PMIC_BROKER_REQUEST Reply;
    Status = PmicCall(Pmic, &Poll, Kinds[Pmic->Kind].Release, Pmic->Lease, 0, 0, &Reply);
    if (Status == STATUS_SUCCESS) {
        if (BeginRejected(&Reply)) {
            /* Not held: the firmware restarted under this driver (S4, Fast
               Startup). CONN answers wrong state for a lease it still holds,
               while its rails are not restored. */
            if (Reply.Result == MtkPmicBrokerResultStaleGeneration ||
                (Reply.Result == MtkPmicBrokerResultWrongState && Pmic->Kind != MtkPmicLeaseConnRails)) {
                Pmic->Lease = 0;
            } else {
                Status = PmicResult(Reply.Result);
            }
        } else if (Reply.State != MtkPmicBrokerStateIdle || Reply.Result != MtkPmicBrokerResultSuccess ||
                   Reply.Generation < Pmic->Lease || Reply.Address || Reply.Value) {
            /* CONN echoes the lease; audio answers the latest job generation. */
            Status = STATUS_DEVICE_DATA_ERROR;
        } else {
            Pmic->Lease = 0;
        }
    }
    /* Release is a metadata operation, idempotent for the old token.
       It cannot leave a WACS command pending, even with a lost reply. */
    return Status;
}

NTSTATUS MtkPmicLeaseRead(MTK_PMIC_LEASE *Pmic, ULONG Address, ULONG *Value)
{
    ULONG Result;
    if (!Pmic || !Value || Address > MAXUSHORT || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (!Pmic->Lease) {
        return STATUS_DEVICE_NOT_READY;
    }
    NTSTATUS Status = PmicLeaseJob(Pmic, Kinds[Pmic->Kind].Read, Address, 0, &Result);
    if (Status == STATUS_SUCCESS) {
        *Value = Result;
    }
    return Status;
}

NTSTATUS MtkPmicLeaseWrite(MTK_PMIC_LEASE *Pmic, ULONG Address, ULONG Mask, ULONG Data)
{
    if (!Pmic || Address > MAXUSHORT || !Mask || Mask > MAXUSHORT || (Data & ~Mask) ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (!Pmic->Lease) {
        return STATUS_DEVICE_NOT_READY;
    }
    const PMIC_LEASE_KIND *Kind = &Kinds[Pmic->Kind];
    if (!Kind->MaskedWrite && Mask != MAXUSHORT) {
        return STATUS_INVALID_PARAMETER;
    }
    return PmicLeaseJob(Pmic, Kind->Write, Address, Kind->MaskedWrite ? (Mask << 16) | Data : Data, NULL);
}
