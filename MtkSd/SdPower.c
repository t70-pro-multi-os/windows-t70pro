// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "SdPower.h"
#include <Library/MtkPmicBroker.h>
#include "../Tools/T70Delay.h"

/* Broker polls: about 1 ms of 10 us polls, then 1 ms sleeps (the callers run
 * at or below APC_LEVEL). The firmware lock is also held by EFI runtime RTC
 * calls and UFS power jobs, and the broker takes over a job whose owner has
 * not called for MTK_PMIC_BROKER_STALE_US. A Begin waits up to 100 ms, past
 * that takeover; an accepted job gets 250 ms, then the next call settles it. */
#define SD_POWER_POLL_US 10U
#define SD_POWER_SPIN_POLLS 100U
#define SD_POWER_SLEEP_100NS 10000LL
#define SD_POWER_MAX_CALLS 4096U
#define SD_POWER_BEGIN_100NS 1000000ULL
#define SD_POWER_JOB_100NS 2500000ULL
/* Consecutive lost or malformed Step/Ack replies before giving up. */
#define SD_POWER_MAX_LOST 8U
#define SD_POWER_SETTLE_100NS 200000ULL
#define SD_VMCH_VOLTAGE 0x1E48U
#define SD_PRM_CONTENDED_PAUSE_100NS 10000LL
#define SD_PRM_CONTENDED_LIMIT_100NS 500000ULL
#ifndef STATUS_PRM_MODULE_ALREADY_LOCKED
#define STATUS_PRM_MODULE_ALREADY_LOCKED ((NTSTATUS)0xC0EE0204L)
#endif
#ifndef STATUS_PRM_MODULE_UNLOCKED
#define STATUS_PRM_MODULE_UNLOCKED ((NTSTATUS)0xC0EE020CL)
#endif
/* SdSettle/SdAck: the broker no longer holds the job as live. SdCall never
 * returns this status. */
#define SD_JOB_GONE STATUS_INVALID_DEVICE_STATE

C_ASSERT(sizeof(MTK_PMIC_BROKER_REQUEST) == 64);

typedef struct {
    ULONGLONG Start;
    ULONG Calls;
    ULONGLONG Budget;
    ULONG Waits;
} SD_POWER_POLL;

typedef struct {
    ULONGLONG Since;
    BOOLEAN Started;
} SD_PRM_CONTENTION;

static const GUID SdPowerHandler = MTK_PMIC_PRM_HANDLER_GUID;

static ULONGLONG
SdNow(VOID)
{
    ULONGLONG PerformanceCounter;
    return KeQueryInterruptTimePrecise(&PerformanceCounter);
}

static NTSTATUS
SdExactStatus(NTSTATUS Status)
{
    return NT_SUCCESS(Status) && Status != STATUS_SUCCESS ? STATUS_UNSUCCESSFUL : Status;
}

static SD_POWER_POLL
SdPoll(ULONGLONG Budget)
{
    SD_POWER_POLL Poll = {SdNow(), 0, Budget, 0};
    return Poll;
}

static BOOLEAN
SdPollExpired(const SD_POWER_POLL *Poll)
{
    ULONGLONG Now = SdNow();
    return Poll->Calls >= SD_POWER_MAX_CALLS || Now < Poll->Start || Now - Poll->Start >= Poll->Budget;
}

/* Wait before asking the broker again. */
static VOID
SdPollWait(SD_POWER_POLL *Poll)
{
    if (Poll->Waits++ < SD_POWER_SPIN_POLLS || KeGetCurrentIrql() > APC_LEVEL) {
        KeStallExecutionProcessor(SD_POWER_POLL_US);
        return;
    }
    LARGE_INTEGER Delay;
    Delay.QuadPart = -SD_POWER_SLEEP_100NS;
    (VOID)T70DelayThread(KernelMode, FALSE, &Delay);
}

/*
 * Two PRM statuses say the call did not run. The kernel returns
 * STATUS_PRM_INTERFACE_INACCESSIBLE until it opens the PRM interface, which
 * it does once, after IoInitSystem; IoInitSystem waits for every START, this
 * host's included, so waiting for it here cannot succeed. prm.sys returns
 * STATUS_PRM_CONCURRENT_OPERATION when another caller is inside the module:
 * it tries the module lock once, at DISPATCH_LEVEL. Neither faults the slot.
 * A session call (LockModule, QueryHandler, UnlockModule) that meets the
 * second is made again after 1 ms at PASSIVE_LEVEL, for up to 50 ms; then,
 * or above PASSIVE_LEVEL, it is busy. An invocation that meets it is a wire
 * Busy (SdCall).
 */
static BOOLEAN
SdPrmIsBusy(NTSTATUS Status)
{
    return Status == STATUS_PRM_CONCURRENT_OPERATION ||
           Status == STATUS_PRM_MODULE_ALREADY_LOCKED;
}

static BOOLEAN
SdPrmContended(SD_PRM_CONTENTION *Contention, NTSTATUS Status)
{
    if (!SdPrmIsBusy(Status) || KeGetCurrentIrql() > APC_LEVEL) {
        return FALSE;
    }
    ULONGLONG Now = SdNow();
    if (!Contention->Started) {
        Contention->Started = TRUE;
        Contention->Since = Now;
    }
    if (Now < Contention->Since || Now - Contention->Since >= SD_PRM_CONTENDED_LIMIT_100NS) {
        return FALSE;
    }
    LARGE_INTEGER Delay;
    Delay.QuadPart = -SD_PRM_CONTENDED_PAUSE_100NS;
    return T70DelayThread(KernelMode, FALSE, &Delay) == STATUS_SUCCESS;
}

/* A session call's result; STATUS_PRM_INTERFACE_INACCESSIBLE stays for
 * MtkSdPowerSet, which then keeps the firmware rails. */
static NTSTATUS
SdPrmStatus(NTSTATUS Status)
{
    return SdPrmIsBusy(Status) ? STATUS_DEVICE_BUSY : SdExactStatus(Status);
}

static BOOLEAN
SdKnownRail(ULONG Address)
{
    return Address == SD_VMCH_VOLTAGE || Address == 0x1E4CU || Address == 0x1D70U ||
           Address == 0x1CD8U || Address == 0x1CC4U;
}

/* Only a validated wire Busy, or an invocation that did not run, proves that
   the input had no side effects. */
static NTSTATUS
SdCall(MTK_SD_POWER *Power, SD_POWER_POLL *Poll, USHORT Operation,
       ULONGLONG Generation, MTK_PMIC_BROKER_REQUEST *Request)
{
    const ULONG Value = Operation == MtkPmicBrokerReleaseSdPower && Power->Cut ? 1U : 0U;

    while (!SdPollExpired(Poll)) {
        GUID Guid = SdPowerHandler;
        ULONGLONG EfiStatus = MAXULONGLONG;
        RtlZeroMemory(Request, sizeof(*Request));
        Request->Size = sizeof(*Request);
        Request->Version = MTK_PMIC_BROKER_VERSION_SD_POWER;
        Request->Operation = Operation;
        Request->Generation = Generation;
        Request->Value = Value;
        ++Poll->Calls;
        NTSTATUS Status = Power->Interface.InvokeHandler(&Guid, Request, 0, &EfiStatus);
        if (Status == STATUS_PRM_INTERFACE_INACCESSIBLE) {
            return Status;
        }
        if (SdPrmIsBusy(Status)) {
            SdPollWait(Poll);
            continue;
        }
        if (Status != STATUS_SUCCESS || EfiStatus) {
            return STATUS_IO_DEVICE_ERROR;
        }
        if (Request->Size != sizeof(*Request) || Request->Version != MTK_PMIC_BROKER_VERSION_SD_POWER ||
            Request->Operation != Operation || Request->Reserved0 || Request->Reserved[0] ||
            Request->Reserved[1] || Request->Reserved[2] || Request->State > MtkPmicBrokerStateFault ||
            Request->Result > MtkPmicBrokerResultExhausted ||
            (Request->Flags && (Operation != MtkPmicBrokerQuery ||
             Request->Result != MtkPmicBrokerResultSuccess))) {
            return STATUS_DEVICE_DATA_ERROR;
        }
        if (Request->Result != MtkPmicBrokerResultBusy) {
            return STATUS_SUCCESS;
        }
        if (Request->State != MtkPmicBrokerStateIdle || Request->Generation != Generation ||
            Request->Address || Request->Value != Value) {
            return STATUS_DEVICE_DATA_ERROR;
        }
        SdPollWait(Poll);
    }
    return STATUS_DEVICE_BUSY;
}

static NTSTATUS
SdOpen(MTK_SD_POWER *Power)
{
    GUID Guid = SdPowerHandler;
    BOOLEAN Found = FALSE;
    SD_PRM_CONTENTION Contention = {0};
    NTSTATUS Status;
    /* Do not start a fresh job on top of an incomplete previous close. */
    if (Power->ModuleLocked) {
        return STATUS_DEVICE_BUSY;
    }
    do {
        Status = Power->Interface.LockModule(&Guid);
    } while (SdPrmContended(&Contention, Status));
    Status = SdPrmStatus(Status);
    if (Status != STATUS_SUCCESS) {
        return Status;
    }
    Power->ModuleLocked = TRUE;
    Contention.Started = FALSE;
    do {
        Status = Power->Interface.QueryHandler(&Guid, &Found);
    } while (SdPrmContended(&Contention, Status));
    Status = SdPrmStatus(Status);
    if (Status != STATUS_SUCCESS || Found != TRUE) {
        return Status == STATUS_SUCCESS ? STATUS_NOT_SUPPORTED : Status;
    }

    SD_POWER_POLL Poll = SdPoll(SD_POWER_BEGIN_100NS);
    MTK_PMIC_BROKER_REQUEST Request;
    Status = SdCall(Power, &Poll, MtkPmicBrokerQuery, 0, &Request);
    if (Status != STATUS_SUCCESS) {
        return Status;
    }
    if (Request.Result == MtkPmicBrokerResultInvalid ||
        (Request.Flags & MTK_PMIC_BROKER_CAP_SD_POWER_LEASE) == 0) {
        return STATUS_NOT_SUPPORTED;
    }
    if (Request.State != MtkPmicBrokerStateIdle || Request.Result != MtkPmicBrokerResultSuccess ||
        Request.Generation || Request.Address || Request.Value) {
        return STATUS_DEVICE_DATA_ERROR;
    }
    return Power->Cut && (Request.Flags & MTK_PMIC_BROKER_CAP_SD_POWER_CUT) == 0 ?
           STATUS_NOT_SUPPORTED : STATUS_SUCCESS;
}

/* Anything but success keeps ModuleLocked, and the next call unlocks again
 * before it locks. The pin only keeps the PRM module from being replaced;
 * the broker serializes jobs itself. A pin left held for the boot would
 * refuse every other PRM client (STATUS_PRM_MODULE_ALREADY_LOCKED). */
static NTSTATUS
SdClose(MTK_SD_POWER *Power)
{
    GUID Guid = SdPowerHandler;
    SD_PRM_CONTENTION Contention = {0};
    NTSTATUS Status;
    ULONG Attempts = 0;
    BOOLEAN RetriedOffline = FALSE;
    if (!Power->ModuleLocked) {
        return STATUS_SUCCESS;
    }
    for (;;) {
        Status = Power->Interface.UnlockModule(&Guid);
        Power->UnlockRawStatus = Status;
        if (++Attempts >= 52U) {
            break;
        }
        if (Status == STATUS_PRM_INTERFACE_INACCESSIBLE && !RetriedOffline) {
            /* No waiting for the PRM interface during boot admission. */
            RetriedOffline = TRUE;
            continue;
        }
        if (!SdPrmContended(&Contention, Status)) {
            break;
        }
    }
    if (Status == STATUS_PRM_INTERFACE_INACCESSIBLE) {
        return STATUS_DEVICE_NOT_READY;
    }
    if (SdPrmIsBusy(Status)) {
        return STATUS_DEVICE_BUSY;
    }
    if (Status == STATUS_PRM_MODULE_UNLOCKED) {
        Status = STATUS_SUCCESS;
    }
    Status = SdExactStatus(Status);
    Power->UnlockUncertain = Status != STATUS_SUCCESS;
    if (Status == STATUS_SUCCESS) {
        Power->ModuleLocked = FALSE;
    }
    return Status;
}

static VOID
SdForget(MTK_SD_POWER *Power)
{
    Power->Outstanding = 0;
    Power->OutstandingOutcome = MtkSdOutcomeUnknown;
}

/* Step an accepted job until it leaves Pending. SD_JOB_GONE: the broker no
 * longer has it as live. A lost or malformed reply is asked again: Step
 * never replays a finished phase. */
static NTSTATUS
SdSettle(MTK_SD_POWER *Power, SD_POWER_POLL *Poll, ULONGLONG Job, MTK_PMIC_BROKER_REQUEST *Request)
{
    ULONG Lost = 0;
    for (;;) {
        NTSTATUS Status = SdCall(Power, Poll, MtkPmicBrokerStep, Job, Request);
        if (Status == STATUS_DEVICE_BUSY || Status == STATUS_PRM_INTERFACE_INACCESSIBLE) {
            return Status;
        }
        if (Status == STATUS_SUCCESS && Request->State == MtkPmicBrokerStateIdle &&
            (Request->Result == MtkPmicBrokerResultStaleGeneration ||
             Request->Result == MtkPmicBrokerResultWrongState)) {
            return SD_JOB_GONE;
        }
        if (Status == STATUS_SUCCESS && Request->Generation != Job) {
            Status = STATUS_DEVICE_DATA_ERROR;
        }
        if (Status == STATUS_SUCCESS) {
            Lost = 0;
            if (Request->State != MtkPmicBrokerStatePending ||
                Request->Result != MtkPmicBrokerResultInProgress || Request->Value ||
                !SdKnownRail(Request->Address)) {
                return STATUS_SUCCESS;
            }
        } else if (++Lost >= SD_POWER_MAX_LOST) {
            return Status;
        }
        if (SdPollExpired(Poll)) {
            return STATUS_DEVICE_BUSY;
        }
        SdPollWait(Poll);
    }
}

/* Acknowledge a terminal job: frees a Done journal and closes a Fault once
 * the broker finds WACS2 idle (Busy until then). */
static NTSTATUS
SdAck(MTK_SD_POWER *Power, SD_POWER_POLL *Poll, ULONGLONG Job, MTK_PMIC_BROKER_REQUEST *Request)
{
    ULONG Lost = 0;
    for (;;) {
        NTSTATUS Status = SdCall(Power, Poll, MtkPmicBrokerAck, Job, Request);
        if (Status == STATUS_DEVICE_BUSY || Status == STATUS_PRM_INTERFACE_INACCESSIBLE) {
            return Status;
        }
        if (Status == STATUS_SUCCESS) {
            if (Request->State == MtkPmicBrokerStateIdle && Request->Generation == Job &&
                Request->Result == MtkPmicBrokerResultSuccess) {
                return STATUS_SUCCESS;
            }
            if (Request->State == MtkPmicBrokerStateIdle &&
                (Request->Result == MtkPmicBrokerResultStaleGeneration ||
                 Request->Result == MtkPmicBrokerResultWrongState)) {
                return SD_JOB_GONE;
            }
            Status = STATUS_DEVICE_DATA_ERROR;
        }
        if (++Lost >= SD_POWER_MAX_LOST || SdPollExpired(Poll)) {
            return Status;
        }
        SdPollWait(Poll);
    }
}

/* Apply a terminal Step reply of this owner's job; Outcome records it. */
static NTSTATUS
SdOutcome(MTK_SD_POWER *Power, const MTK_PMIC_BROKER_REQUEST *Request, BOOLEAN Enable)
{
    if (Request->State == MtkPmicBrokerStateFault) {
        /* Not a rail state: WACS2 failed or the job ran out of time. The
           broker restarts the rail walk on the next request. */
        Power->OutstandingOutcome = MtkSdOutcomeFailed;
        return Request->Result == MtkPmicBrokerResultTimeout ? STATUS_IO_TIMEOUT : STATUS_IO_DEVICE_ERROR;
    }
    BOOLEAN Completed = Request->Result == MtkPmicBrokerResultSuccess &&
                        !Request->Address && Request->Value == (Enable ? 1U : 0U);
    BOOLEAN Rejected = (Request->Result == MtkPmicBrokerResultWrongState ||
                        Request->Result == MtkPmicBrokerResultIoError) &&
                       !Request->Value && SdKnownRail(Request->Address);
    if (Request->State != MtkPmicBrokerStateDone || (!Completed && !Rejected)) {
        Power->OutstandingOutcome = MtkSdOutcomeFailed;
        return STATUS_DEVICE_DATA_ERROR;
    }
    if (!Completed) {
        /* The broker found rails it may not take, or a rail that did not
           take its value (its SdPowerFault): a card slot fault, not PRM. */
        Power->OutstandingOutcome = MtkSdOutcomeFailed;
        Power->Faulted = !Enable || Request->Result == MtkPmicBrokerResultIoError;
        return Request->Result == MtkPmicBrokerResultWrongState ? STATUS_INVALID_DEVICE_STATE : STATUS_IO_DEVICE_ERROR;
    }
    Power->OutstandingOutcome = MtkSdOutcomeCompleted;
    return STATUS_SUCCESS;
}

static VOID
SdCommit(MTK_SD_POWER *Power, ULONGLONG Job, BOOLEAN Enable)
{
    if (Power->OutstandingOutcome == MtkSdOutcomeCompleted) {
        Power->Lease = Enable ? Job : 0;
        Power->Settled = FALSE;
    }
    SdForget(Power);
}

static NTSTATUS SdRunJob(MTK_SD_POWER *Power, BOOLEAN Enable);

/* Settle the job this owner left at an earlier call before any new job: the
 * broker keeps it, or its result after a takeover, for its owner. */
static NTSTATUS
SdResolve(MTK_SD_POWER *Power)
{
    if (!Power->Outstanding) {
        return STATUS_SUCCESS;
    }
    const ULONGLONG Job = Power->Outstanding;
    const BOOLEAN Enable = Power->OutstandingEnable;
    SD_POWER_POLL Poll = SdPoll(SD_POWER_JOB_100NS);
    MTK_PMIC_BROKER_REQUEST Request;
    NTSTATUS Status = STATUS_SUCCESS;
    if (Power->OutstandingOutcome == MtkSdOutcomeUnknown) {
        Status = SdSettle(Power, &Poll, Job, &Request);
        if (Status == STATUS_SUCCESS) {
            (VOID)SdOutcome(Power, &Request, Enable);
        } else if (Status == SD_JOB_GONE) {
            /* Neither live nor kept for us: the broker retired it among more
               takeovers than it keeps, or firmware started again. The next
               acquire finds the rails as they are; a release is asked again,
               which settles whether the lease still exists. */
            SdForget(Power);
            return Enable ? STATUS_SUCCESS : SdRunJob(Power, FALSE);
        } else {
            return Status == STATUS_PRM_INTERFACE_INACCESSIBLE ? Status : STATUS_DEVICE_BUSY;
        }
    }
    Status = SdAck(Power, &Poll, Job, &Request);
    if (Status != STATUS_SUCCESS && Status != SD_JOB_GONE) {
        return Status == STATUS_PRM_INTERFACE_INACCESSIBLE ? Status : STATUS_DEVICE_BUSY;
    }
    SdCommit(Power, Job, Enable);
    return STATUS_SUCCESS;
}

static NTSTATUS
SdRunJob(MTK_SD_POWER *Power, BOOLEAN Enable)
{
    SD_POWER_POLL Poll = SdPoll(SD_POWER_BEGIN_100NS);
    MTK_PMIC_BROKER_REQUEST Request;
    USHORT Operation = Enable ? MtkPmicBrokerAcquireSdPower : MtkPmicBrokerReleaseSdPower;
    NTSTATUS Status = SdCall(Power, &Poll, Operation, Power->Lease, &Request);
    if (Status != STATUS_SUCCESS) {
        /* Busy or closed: nothing was accepted. A lost reply: the broker
           finishes a job whose owner never calls. */
        return Status == STATUS_PRM_INTERFACE_INACCESSIBLE || Status == STATUS_DEVICE_BUSY ?
               Status : STATUS_IO_DEVICE_ERROR;
    }
    if (Request.State == MtkPmicBrokerStateIdle &&
        (Request.Result == MtkPmicBrokerResultInvalid || Request.Result == MtkPmicBrokerResultWrongState ||
         Request.Result == MtkPmicBrokerResultStaleGeneration || Request.Result == MtkPmicBrokerResultExhausted)) {
        if (!Enable && (Request.Result == MtkPmicBrokerResultWrongState ||
                        Request.Result == MtkPmicBrokerResultStaleGeneration)) {
            /* The broker knows no lease of ours: firmware started it again
               (hibernation, which SDPORT does not tell the slot about) and
               the rails are its own. A rail fault it holds back still refuses
               the next acquire. */
            Power->Lease = 0;
            Power->Settled = FALSE;
            Power->Firmware = MtkSdFirmwareOffDeferred;
            return Power->Cut ? STATUS_DEVICE_BUSY : STATUS_SUCCESS; // asked again, it acquires first
        }
        Power->Faulted = !Enable;
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (Request.State == MtkPmicBrokerStateIdle && Request.Result == MtkPmicBrokerResultSuccess &&
        Request.Generation > Power->Lease && !Request.Address && Request.Value == (Enable ? 1U : 0U)) {
        /* Release: a validated replay of an already acknowledged release.
           Acquire: the rails of an earlier acquire that this owner never
           saw accepted (its Begin reply was lost) and the broker finished. */
        Power->Lease = Enable ? Request.Generation : 0;
        Power->Settled = FALSE;
        return STATUS_SUCCESS;
    }
    if (Request.State != MtkPmicBrokerStatePending || Request.Result != MtkPmicBrokerResultInProgress ||
        Request.Generation <= Power->Lease || Request.Address != SD_VMCH_VOLTAGE || Request.Value) {
        return STATUS_DEVICE_DATA_ERROR;
    }

    /* Accepted: this owner's job until acknowledged, here or at the next call. */
    ULONGLONG Job = Request.Generation;
    Power->Outstanding = Job;
    Power->OutstandingEnable = Enable;
    Power->OutstandingOutcome = MtkSdOutcomeUnknown;
    Poll = SdPoll(SD_POWER_JOB_100NS);
    Status = SdSettle(Power, &Poll, Job, &Request);
    if (Status == SD_JOB_GONE) {
        SdForget(Power);
        return STATUS_DEVICE_DATA_ERROR;
    }
    if (Status != STATUS_SUCCESS) {
        /* Left outstanding: the next call settles it. */
        return Status == STATUS_DEVICE_BUSY ? STATUS_IO_TIMEOUT :
               Status == STATUS_PRM_INTERFACE_INACCESSIBLE ? STATUS_IO_DEVICE_ERROR : Status;
    }
    NTSTATUS Outcome = SdOutcome(Power, &Request, Enable);
    Status = SdAck(Power, &Poll, Job, &Request);
    if (Status != STATUS_SUCCESS && Status != SD_JOB_GONE) {
        /* Known outcome, Ack not delivered: the next call acknowledges it.
           A lease counts only once acknowledged. */
        if (Outcome != STATUS_SUCCESS) {
            return Outcome;
        }
        return Status == STATUS_DEVICE_BUSY ? STATUS_IO_TIMEOUT :
               Status == STATUS_PRM_INTERFACE_INACCESSIBLE ? STATUS_IO_DEVICE_ERROR : Status;
    }
    SdCommit(Power, Job, Enable);
    return Outcome;
}

/*
 * No lease held: power-on, or the first power operation since firmware rails
 * were adopted. The broker takes rails it finds on and, at release, restores
 * what it found, so an off after adoption leaves the firmware rails on.
 * When nothing ran (PRM not open, or, with firmware rails in use, only
 * refusals), the firmware rails stay in use: on is reported at once and the
 * card's answers to sdport's next commands show whether it has power; off is
 * deferred to the first operation with PRM open.
 */
static NTSTATUS
SdNoLease(MTK_SD_POWER *Power, BOOLEAN Enable)
{
    MTK_SD_FIRMWARE_POWER Firmware = Power->Firmware;
    NTSTATUS Status = SdOpen(Power);
    if (Status == STATUS_SUCCESS) {
        /* An acquire left by an earlier call may turn out held. */
        Status = SdResolve(Power);
    }
    if (Status == STATUS_SUCCESS && !Power->Lease) {
        if (!Enable && Firmware == MtkSdFirmwareNone && !Power->Cut) {
            return STATUS_SUCCESS;
        }
        Status = SdRunJob(Power, TRUE);
    }
    if (Status == STATUS_SUCCESS) {
        Power->Firmware = MtkSdFirmwareNone;
        Power->Event = Firmware == MtkSdFirmwareNone ? MtkSdPowerLeased : MtkSdPowerAdoptionLeased;
        if (!Enable) {
            Status = SdRunJob(Power, FALSE);
            if (Status == STATUS_SUCCESS) {
                Power->Event = Power->Cut ? MtkSdPowerCut :
                               Firmware == MtkSdFirmwareNone ? MtkSdPowerReleased : MtkSdPowerAdoptionReleased;
            }
        }
        return Status;
    }
    if (Power->Faulted || Power->Lease || Power->Outstanding || Power->Cut ||
        (Status != STATUS_PRM_INTERFACE_INACCESSIBLE &&
         (Status != STATUS_DEVICE_BUSY || Firmware == MtkSdFirmwareNone))) {
        return Status;
    }
    Power->Cause = Status;
    Power->Firmware = Enable ? MtkSdFirmwareOn : MtkSdFirmwareOffDeferred;
    Power->Settled = Enable;
    Power->Event = Enable ? MtkSdPowerAdopted : MtkSdPowerOffDeferred;
    return STATUS_SUCCESS;
}

static NTSTATUS
SdWaitSettled(MTK_SD_POWER *Power)
{
    ULONGLONG Started = SdNow();
    for (ULONG Pass = 0; ; ++Pass) {
        ULONGLONG Now = SdNow();
        if (Now < Started) {
            return STATUS_IO_DEVICE_ERROR;
        }
        ULONGLONG Elapsed = Now - Started;
        if (Elapsed >= SD_POWER_SETTLE_100NS) {
            Power->Settled = TRUE;
            return STATUS_SUCCESS;
        }
        if (Pass == 8) {
            return STATUS_IO_TIMEOUT;
        }
        LARGE_INTEGER Delay;
        Delay.QuadPart = -(LONGLONG)(SD_POWER_SETTLE_100NS - Elapsed);
        NTSTATUS Status = SdExactStatus(T70DelayThread(KernelMode, FALSE, &Delay));
        if (Status != STATUS_SUCCESS) {
            return Status;
        }
    }
}

NTSTATUS
MtkSdPowerInitialize(MTK_SD_POWER *Power)
{
    /* PASSIVE_LEVEL only: ExGetPrmInterface bugchecks (0x121) at any other
       IRQL. It succeeds before the PRM interface opens; the calls through
       the interface report that. */
    if (!Power || KeGetCurrentIrql() != PASSIVE_LEVEL || Power->Interface.Version) {
        return STATUS_INVALID_PARAMETER;
    }
    PRM_INTERFACE Interface = {0};
    NTSTATUS Status = SdExactStatus(ExGetPrmInterface(PRM_INTERFACE_V1, &Interface));
    if (Status != STATUS_SUCCESS) {
        return Status;
    }
    if (Interface.Version != PRM_INTERFACE_V1 || !Interface.LockModule || !Interface.UnlockModule ||
        !Interface.QueryHandler || !Interface.InvokeHandler) {
        return STATUS_NOT_SUPPORTED;
    }
    Power->Interface = Interface;
    return STATUS_SUCCESS;
}

NTSTATUS
MtkSdPowerSet(MTK_SD_POWER *Power, BOOLEAN Enable)
{
    if (!Power || KeGetCurrentIrql() > APC_LEVEL || Power->Interface.Version != PRM_INTERFACE_V1) {
        return STATUS_INVALID_PARAMETER;
    }
    if (InterlockedCompareExchange(&Power->Busy, 1, 0)) {
        return STATUS_DEVICE_BUSY;
    }
    NTSTATUS Status = STATUS_SUCCESS;
    Power->Event = MtkSdPowerNoChange;
    Power->Cause = STATUS_SUCCESS;
    if (Power->ModuleLocked) {
        Status = SdClose(Power);
        if (Status != STATUS_SUCCESS) {
            goto Exit;
        }
    }
    if (Power->Faulted) {
        Status = STATUS_DEVICE_NOT_READY;
    } else if (Power->Lease) {
        if (!Enable) {
            Status = SdOpen(Power);
            if (Status == STATUS_SUCCESS) {
                Status = SdResolve(Power);
            }
            if (Status == STATUS_SUCCESS && Power->Lease) {
                Power->Settled = FALSE;
                Status = SdRunJob(Power, FALSE);
                if (Status == STATUS_SUCCESS) {
                    Power->Event = Power->Cut ? MtkSdPowerCut : MtkSdPowerReleased;
                }
            }
        } else if (Power->Outstanding) {
            /* A left release: settle it; the card stays powered if it did not run. */
            Status = SdOpen(Power);
            if (Status == STATUS_SUCCESS) {
                Status = SdResolve(Power);
            }
            if (Status == STATUS_SUCCESS && !Power->Lease) {
                Status = SdRunJob(Power, TRUE);
                if (Status == STATUS_SUCCESS) {
                    Power->Firmware = MtkSdFirmwareNone;
                    Power->Event = MtkSdPowerLeased;
                }
            }
        }
    } else if (Enable || Power->Firmware != MtkSdFirmwareNone || Power->Outstanding || Power->Cut) {
        Status = SdNoLease(Power, Enable);
    }
    /* Preserve an operation's failure; never mask a failed close as success.
     * A pin still held is unlocked again at the next call or drain. A job
     * left outstanding is settled, never replayed, at the next call. */
    if (Power->ModuleLocked) {
        NTSTATUS CloseStatus = SdClose(Power);
        if (Status == STATUS_SUCCESS && CloseStatus != STATUS_SUCCESS) {
            Status = CloseStatus;
        }
    }
    if (Status == STATUS_SUCCESS && Enable && !Power->Settled) {
        Status = SdWaitSettled(Power);
    }
Exit:
    if (Status == STATUS_PRM_INTERFACE_INACCESSIBLE) {
        Status = STATUS_DEVICE_NOT_READY;
    }
    InterlockedExchange(&Power->Busy, 0);
    return Status;
}

NTSTATUS
MtkSdPowerDrain(MTK_SD_POWER *Power)
{
    if (!Power || KeGetCurrentIrql() > APC_LEVEL ||
        Power->Interface.Version != PRM_INTERFACE_V1) {
        return STATUS_INVALID_PARAMETER;
    }
    if (InterlockedCompareExchange(&Power->Busy, 1, 0)) {
        return STATUS_DEVICE_BUSY;
    }
    NTSTATUS Status = SdClose(Power);
    InterlockedExchange(&Power->Busy, 0);
    return Status;
}
