// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "ConnPmic.h"
#include <Library/MtkPmicBroker.h>

#ifndef STATUS_PRM_MODULE_ALREADY_LOCKED
#define STATUS_PRM_MODULE_ALREADY_LOCKED ((NTSTATUS)0xC0EE0204L)
#endif

#define CONN_PMIC_POLL_US 10U
#define CONN_PMIC_JOB_100NS 400000ULL
#define CONN_PMIC_MAX_CALLS 4096U
#define CONN_PMIC_CONTENDED_PAUSE_100NS 10000LL
#define CONN_PMIC_CONTENDED_LIMIT_100NS 500000ULL

C_ASSERT(sizeof(MTK_PMIC_BROKER_REQUEST) == 64U);

static const GUID PmicHandler = MTK_PMIC_PRM_HANDLER_GUID;

typedef struct {
    ULONGLONG Start;
    ULONG Calls;
    BOOLEAN YieldOnBusy;
} CONN_PMIC_POLL;

static ULONGLONG PmicNow(VOID)
{
    ULONGLONG Counter;
    return KeQueryInterruptTimePrecise(&Counter);
}

/* Preserve STATUS_PRM_INTERFACE_INACCESSIBLE for the WCN start status and
   return immediately when PRM is closed. Contention on a session call is
   retried for up to 50 ms, then reported as busy. Invocation contention
   uses the broker poll budget. A refused unlock leaves ModuleLocked for
   cleanup to finish. All entry points run at PASSIVE_LEVEL. */
static NTSTATUS PmicSessionStatus(NTSTATUS Status)
{
    return Status == STATUS_PRM_CONCURRENT_OPERATION ? STATUS_DEVICE_BUSY : Status;
}

/* TRUE after a 1 ms pause, until 50 ms after the first (*Since, MAXULONGLONG before it). */
static BOOLEAN PmicContended(NTSTATUS Status, ULONGLONG *Since)
{
    if (Status != STATUS_PRM_CONCURRENT_OPERATION || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return FALSE;
    }
    ULONGLONG Now = PmicNow();
    if (*Since == MAXULONGLONG) {
        *Since = Now;
    }
    if (Now < *Since || Now - *Since >= CONN_PMIC_CONTENDED_LIMIT_100NS) {
        return FALSE;
    }
    LARGE_INTEGER Delay;
    Delay.QuadPart = -CONN_PMIC_CONTENDED_PAUSE_100NS;
    return KeDelayExecutionThread(KernelMode, FALSE, &Delay) == STATUS_SUCCESS;
}

static NTSTATUS PmicCall(MTK_CONN_PMIC *Pmic, CONN_PMIC_POLL *Poll,
                        USHORT Operation, ULONGLONG Generation, ULONG Address,
                        ULONG Value, MTK_PMIC_BROKER_REQUEST *Reply)
{
    while (Poll->Calls < CONN_PMIC_MAX_CALLS && PmicNow() - Poll->Start < CONN_PMIC_JOB_100NS) {
        GUID Guid = PmicHandler;
        ULONGLONG EfiStatus = MAXULONGLONG;
        *Reply = (MTK_PMIC_BROKER_REQUEST){0};
        Reply->Size = sizeof(*Reply);
        Reply->Version = MTK_PMIC_BROKER_VERSION_CONN_RAILS;
        Reply->Operation = Operation;
        Reply->Generation = Generation;
        Reply->Address = Address;
        Reply->Value = Value;
        ++Poll->Calls;
        NTSTATUS Status = Pmic->Interface.InvokeHandler(&Guid, Reply, 0, &EfiStatus);
        if (Status == STATUS_PRM_INTERFACE_INACCESSIBLE) {
            return Status;
        }
        if (Status == STATUS_PRM_CONCURRENT_OPERATION) {
            if (Poll->YieldOnBusy) return STATUS_DEVICE_BUSY;
            KeStallExecutionProcessor(CONN_PMIC_POLL_US);
            continue;
        }
        if (Status != STATUS_SUCCESS || EfiStatus) {
            return STATUS_IO_DEVICE_ERROR;
        }
        if (Reply->Size != sizeof(*Reply) || Reply->Version != MTK_PMIC_BROKER_VERSION_CONN_RAILS ||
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
        KeStallExecutionProcessor(CONN_PMIC_POLL_US);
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

static NTSTATUS PmicJob(MTK_CONN_PMIC *Pmic, USHORT Operation, ULONG Address,
                       ULONG Value, PULONG ReadValue, BOOLEAN DeferredAdmission)
{
    BOOLEAN Acquire = Operation == MtkPmicBrokerAcquireConnRails;
    CONN_PMIC_POLL Poll = {PmicNow(), 0, DeferredAdmission};
    MTK_PMIC_BROKER_REQUEST Reply;
    NTSTATUS Status = PmicCall(Pmic, &Poll, Operation, Pmic->Lease, Address, Value, &Reply);
    if (Status == STATUS_DEVICE_BUSY || Status == STATUS_PRM_INTERFACE_INACCESSIBLE) {
        /* Not run: nothing was accepted. */
        return Status;
    }
    if (Status != STATUS_SUCCESS) {
        goto Uncertain;
    }
    if (BeginRejected(&Reply)) {
        return PmicResult(Reply.Result);
    }
    ULONGLONG Job = Reply.Generation;
    if (Job <= Pmic->Lease || Reply.Address != Address || Reply.Value != Value ||
        (Acquire ? (Reply.State != MtkPmicBrokerStateDone || Reply.Result != MtkPmicBrokerResultSuccess)
                 : (Reply.State != MtkPmicBrokerStatePending || Reply.Result != MtkPmicBrokerResultInProgress))) {
        Status = STATUS_DEVICE_DATA_ERROR;
        goto Uncertain;
    }
    /* A job was accepted. Never yield its PRM pin before Step/Ack finishes. */
    Poll.YieldOnBusy = FALSE;
    while (Reply.State == MtkPmicBrokerStatePending) {
        KeStallExecutionProcessor(CONN_PMIC_POLL_US);
        Status = PmicCall(Pmic, &Poll, MtkPmicBrokerStep, Job, 0, 0, &Reply);
        if (Status != STATUS_SUCCESS) {
            goto Uncertain;
        }
        if (Reply.Generation != Job || Reply.Address != Address ||
            (Reply.State == MtkPmicBrokerStatePending &&
             (Reply.Result != MtkPmicBrokerResultInProgress || Reply.Value != Value))) {
            Status = STATUS_DEVICE_DATA_ERROR;
            goto Uncertain;
        }
    }
    if (Reply.State == MtkPmicBrokerStateFault) {
        Status = PmicResult(Reply.Result);
        goto Uncertain;
    }
    if (Reply.State != MtkPmicBrokerStateDone ||
        (Reply.Result != MtkPmicBrokerResultSuccess &&
         (Operation != MtkPmicBrokerBeginConnWrite ||
          (Reply.Result != MtkPmicBrokerResultInvalid && Reply.Result != MtkPmicBrokerResultIoError))) ||
        (ReadValue ? Reply.Value > MAXUSHORT : Reply.Value != Value)) {
        Status = STATUS_DEVICE_DATA_ERROR;
        goto Uncertain;
    }
    ULONG Result = Reply.Result;
    ULONG CompleteValue = Reply.Value;
    Status = PmicCall(Pmic, &Poll, MtkPmicBrokerAck, Job, 0, 0, &Reply);
    if (Status != STATUS_SUCCESS) {
        goto Uncertain;
    }
    if (Reply.State != MtkPmicBrokerStateIdle || Reply.Result != MtkPmicBrokerResultSuccess ||
        Reply.Generation != Job || Reply.Address != Address || Reply.Value != CompleteValue) {
        Status = STATUS_DEVICE_DATA_ERROR;
        goto Uncertain;
    }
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

Uncertain:
    /* The call may own a WACS response or have changed a rail. Retain the
       lease and module after losing the accepted job or its completion. */
    Pmic->Uncertain = TRUE;
    return Status == STATUS_DEVICE_BUSY ? STATUS_IO_TIMEOUT : Status;
}

static NTSTATUS PmicUnlock(MTK_CONN_PMIC *Pmic, BOOLEAN Wait)
{
    GUID Guid = PmicHandler;
    ULONGLONG Since = MAXULONGLONG;
    NTSTATUS Status;
    do {
        Status = Pmic->Interface.UnlockModule(&Guid);
    } while (Wait && PmicContended(Status, &Since));
    if (Status == STATUS_SUCCESS) {
        Pmic->ModuleLocked = FALSE;
    } else if (Status != STATUS_PRM_CONCURRENT_OPERATION &&
               Status != STATUS_PRM_INTERFACE_INACCESSIBLE) {
        /* An ambiguous unlock must never be retried against a later owner. */
        Pmic->Uncertain = TRUE;
    }
    Status = PmicSessionStatus(Status);
    return NT_SUCCESS(Status) && Status != STATUS_SUCCESS ? STATUS_UNSUCCESSFUL : Status;
}

NTSTATUS MtkConnPmicDrainModule(MTK_CONN_PMIC *Pmic)
{
    if (!Pmic || KeGetCurrentIrql() != PASSIVE_LEVEL) return STATUS_INVALID_PARAMETER;
    if (Pmic->Uncertain) return STATUS_DEVICE_NOT_READY;
    if (!Pmic->ModuleLocked) return STATUS_SUCCESS;
    return PmicUnlock(Pmic, FALSE);
}

static NTSTATUS PmicLock(MTK_CONN_PMIC *Pmic, BOOLEAN Wait, NTSTATUS *Raw)
{
    if (Pmic->Uncertain) return STATUS_DEVICE_NOT_READY;
    if (Pmic->ModuleLocked) {
        // Only a definitely unexecuted unlock can leave a reusable lock.
        NTSTATUS Status = PmicUnlock(Pmic, TRUE);
        if (Status != STATUS_SUCCESS) return Status;
    }
    GUID Guid = PmicHandler;
    ULONGLONG Since = MAXULONGLONG;
    NTSTATUS Status;
    do {
        Status = Pmic->Interface.LockModule(&Guid);
        if (Raw) *Raw = Status;
        if (Status == STATUS_PRM_MODULE_ALREADY_LOCKED)
            Status = STATUS_PRM_CONCURRENT_OPERATION;
    } while (Wait && PmicContended(Status, &Since));
    Status = PmicSessionStatus(Status);
    if (Status == STATUS_SUCCESS) Pmic->ModuleLocked = TRUE;
    return NT_SUCCESS(Status) && Status != STATUS_SUCCESS ? STATUS_UNSUCCESSFUL : Status;
}

static NTSTATUS PmicEndWindow(MTK_CONN_PMIC *Pmic, NTSTATUS Status)
{
    if (Pmic->ModuleLocked && !Pmic->Uncertain) {
        NTSTATUS Unlock = PmicUnlock(Pmic, TRUE);
        if (Unlock != STATUS_SUCCESS) return Unlock;
    }
    return Status;
}

static NTSTATUS PmicScopedJob(MTK_CONN_PMIC *Pmic, USHORT Op, ULONG Address,
                              ULONG Value, PULONG ReadValue)
{
    NTSTATUS Status = PmicLock(Pmic, TRUE, NULL);
    if (Status != STATUS_SUCCESS) return Status;
    /* Pin across Begin/Step/Ack only. Firmware keeps the rail lease
       and its snapshots, while BAT0 and UFS can acquire the OS pin
       between complete jobs. A module replacement without that lease
       returns stale/wrong-state; never silently reacquire or replay. */
    return PmicEndWindow(Pmic, PmicJob(Pmic, Op, Address, Value, ReadValue, FALSE));
}

NTSTATUS MtkConnPmicProbeReady(VOID)
{
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) return STATUS_INVALID_PARAMETER;
    PRM_INTERFACE Interface = {0};
    /* No module lock, firmware invocation or hardware access. Do not turn
       on CONN's power/pins merely to discover Windows PRM is still closed. */
    NTSTATUS Status = ExGetPrmInterface(PRM_INTERFACE_V1, &Interface);
    if (Status != STATUS_SUCCESS) return NT_SUCCESS(Status) ? STATUS_UNSUCCESSFUL : Status;
    return Interface.Version == PRM_INTERFACE_V1 && Interface.LockModule &&
           Interface.UnlockModule && Interface.QueryHandler && Interface.InvokeHandler ?
           STATUS_SUCCESS : STATUS_NOT_SUPPORTED;
}

static NTSTATUS PmicAcquire(MTK_CONN_PMIC *Pmic, BOOLEAN WaitForLock)
{
    if (!Pmic || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    Pmic->LastAcquireStep = MtkConnPmicStepNone;
    Pmic->LastAcquireFailure = STATUS_SUCCESS;
    Pmic->LastAcquireUnlock = STATUS_SUCCESS;
    Pmic->LastAcquireLockRaw = STATUS_SUCCESS;
    if (Pmic->Uncertain) {
        return STATUS_DEVICE_NOT_READY;
    }
    if (Pmic->Lease) {
        return STATUS_DEVICE_BUSY;
    }
    if (Pmic->ModuleLocked) {
        /* Release the old module pin through the interface that acquired it,
           before fetching a new interface or calling the firmware broker. */
        Pmic->LastAcquireStep = MtkConnPmicStepDrainModule;
        Pmic->LastAcquireUnlock = PmicUnlock(Pmic, WaitForLock);
        if (Pmic->LastAcquireUnlock != STATUS_SUCCESS) {
            return Pmic->LastAcquireFailure = Pmic->LastAcquireUnlock;
        }
    }
    Pmic->LastAcquireStep = MtkConnPmicStepGetInterface;
    PRM_INTERFACE Interface = {0};
    NTSTATUS Status = PmicSessionStatus(ExGetPrmInterface(PRM_INTERFACE_V1, &Interface));
    if (Status != STATUS_SUCCESS) {
        return Pmic->LastAcquireFailure = NT_SUCCESS(Status) ? STATUS_UNSUCCESSFUL : Status;
    }
    if (Interface.Version != PRM_INTERFACE_V1 || !Interface.LockModule || !Interface.UnlockModule ||
        !Interface.QueryHandler || !Interface.InvokeHandler) {
        return Pmic->LastAcquireFailure = STATUS_NOT_SUPPORTED;
    }
    Pmic->LastAcquireStep = MtkConnPmicStepLockModule;
    Pmic->Interface = Interface;
    Status = PmicLock(Pmic, WaitForLock, &Pmic->LastAcquireLockRaw);
    if (Status != STATUS_SUCCESS) {
        return Pmic->LastAcquireFailure = Status;
    }

    Pmic->LastAcquireStep = MtkConnPmicStepQueryHandler;
    BOOLEAN Present = FALSE;
    GUID Guid = PmicHandler;
    ULONGLONG Since = MAXULONGLONG;
    do {
        Status = Interface.QueryHandler(&Guid, &Present);
    } while (WaitForLock && PmicContended(Status, &Since));
    Status = PmicSessionStatus(Status);
    if (Status == STATUS_SUCCESS && Present == TRUE) {
        Pmic->LastAcquireStep = MtkConnPmicStepQueryBroker;
        CONN_PMIC_POLL Poll = {PmicNow(), 0, !WaitForLock};
        MTK_PMIC_BROKER_REQUEST Reply;
        Status = PmicCall(Pmic, &Poll, MtkPmicBrokerQuery, 0, 0, 0, &Reply);
        if (Status == STATUS_SUCCESS) {
            if (Reply.Result == MtkPmicBrokerResultInvalid ||
                (Reply.Flags & MTK_PMIC_BROKER_CAP_CONN_RAIL_LEASE) == 0) {
                Status = STATUS_NOT_SUPPORTED;
            } else if (Reply.State != MtkPmicBrokerStateIdle || Reply.Result != MtkPmicBrokerResultSuccess ||
                       Reply.Flags != MTK_PMIC_BROKER_CAP_CONN_RAIL_LEASE ||
                       Reply.Generation || Reply.Address || Reply.Value) {
                Status = STATUS_DEVICE_DATA_ERROR;
            } else {
                Pmic->LastAcquireStep = MtkConnPmicStepAcquireRails;
                Status = PmicJob(Pmic, MtkPmicBrokerAcquireConnRails, 0, 0, NULL, !WaitForLock);
            }
        }
    } else if (NT_SUCCESS(Status)) {
        Status = Status == STATUS_SUCCESS ? STATUS_NOT_SUPPORTED : STATUS_UNSUCCESSFUL;
    }
    Pmic->LastAcquireFailure = Status;
    if (!Pmic->Uncertain) {
        Pmic->LastAcquireUnlock = PmicUnlock(Pmic, TRUE);
        if (Pmic->LastAcquireUnlock != STATUS_SUCCESS) return Pmic->LastAcquireUnlock;
    }
    if (Status == STATUS_SUCCESS) Pmic->LastAcquireStep = MtkConnPmicStepNone;
    return Status;
}

NTSTATUS MtkConnPmicAcquire(MTK_CONN_PMIC *Pmic)
{
    return PmicAcquire(Pmic, TRUE);
}

NTSTATUS MtkConnPmicTryAcquire(MTK_CONN_PMIC *Pmic)
{
    /* The start timer waits without holding the CONN owner lock. Only the
       admission calls do not poll while holding the shared module pin.
       A proven nonexecution is returned to the timer after unlock; an
       accepted broker job still drains before handing the pin back. */
    return PmicAcquire(Pmic, FALSE);
}

NTSTATUS MtkConnPmicRelease(MTK_CONN_PMIC *Pmic)
{
    if (!Pmic || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (Pmic->Uncertain) {
        return STATUS_DEVICE_NOT_READY;
    }
    if (!Pmic->Lease) return PmicEndWindow(Pmic, STATUS_SUCCESS);

    NTSTATUS Status = PmicLock(Pmic, TRUE, NULL);
    if (Status != STATUS_SUCCESS) return Status;
    CONN_PMIC_POLL Poll = {PmicNow(), 0, FALSE};
    MTK_PMIC_BROKER_REQUEST Reply;
    Status = PmicCall(Pmic, &Poll, MtkPmicBrokerReleaseConnRails, Pmic->Lease, 0, 0, &Reply);
    if (Status == STATUS_SUCCESS) {
        if (BeginRejected(&Reply)) {
            Status = PmicResult(Reply.Result);
        } else if (Reply.State != MtkPmicBrokerStateIdle || Reply.Result != MtkPmicBrokerResultSuccess ||
                   Reply.Generation != Pmic->Lease || Reply.Address || Reply.Value) {
            Status = STATUS_DEVICE_DATA_ERROR;
        } else {
            Pmic->Lease = 0;
        }
    }
    // Release is a metadata operation, idempotent for the old token.
    // It cannot leave a WACS command pending, even with a lost reply.
    return PmicEndWindow(Pmic, Status);
}

int MtkConnPmicRead(void *Context, unsigned Address, unsigned *Value)
{
    MTK_CONN_PMIC *Pmic = Context;
    ULONG Result;
    if (!Pmic || !Value || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (!Pmic->Lease || Pmic->Uncertain) {
        return STATUS_DEVICE_NOT_READY;
    }
    NTSTATUS Status = PmicScopedJob(Pmic, MtkPmicBrokerBeginConnRead, Address, 0, &Result);
    if (Status == STATUS_SUCCESS) {
        *Value = Result;
    }
    return Status;
}

int MtkConnPmicWrite(void *Context, unsigned Address, unsigned Value)
{
    MTK_CONN_PMIC *Pmic = Context;
    if (!Pmic || Value > MAXUSHORT || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (!Pmic->Lease || Pmic->Uncertain) {
        return STATUS_DEVICE_NOT_READY;
    }
    return PmicScopedJob(Pmic, MtkPmicBrokerBeginConnWrite, Address, Value, NULL);
}
