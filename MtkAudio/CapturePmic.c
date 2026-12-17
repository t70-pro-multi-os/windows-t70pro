// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "CapturePmic.h"

#ifndef STATUS_PRM_MODULE_ALREADY_LOCKED
#define STATUS_PRM_MODULE_ALREADY_LOCKED ((NTSTATUS)0xC0EE0204L)
#endif

#define CAPTURE_PMIC_POLL_US 10U
#define CAPTURE_PMIC_JOB_100NS 400000ULL
#define CAPTURE_PMIC_MAX_CALLS 4096U
#define CAPTURE_PMIC_CONTENDED_PAUSE_100NS 10000LL
#define CAPTURE_PMIC_CONTENDED_LIMIT_100NS 500000ULL

C_ASSERT(sizeof(MTK_CAPTURE_PMIC_REQUEST) == 64U);

static const GUID PmicHandler = MTK_CAPTURE_PMIC_GUID;

typedef struct {
    ULONGLONG Start;
    ULONG Calls;
} CAPTURE_PMIC_POLL;

static ULONGLONG PmicNow(VOID)
{
    ULONGLONG Counter;
    return KeQueryInterruptTimePrecise(&Counter);
}

static NTSTATUS PmicSessionStatus(NTSTATUS Status)
{
    return Status == STATUS_PRM_CONCURRENT_OPERATION ? STATUS_DEVICE_BUSY : Status;
}

/* Another PRM caller holds the module: retry after 1 ms, for up to 50 ms. */
static BOOLEAN PmicContended(NTSTATUS Status, ULONGLONG *Since)
{
    if (Status != STATUS_PRM_CONCURRENT_OPERATION || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return FALSE;
    }
    ULONGLONG Now = PmicNow();
    if (*Since == MAXULONGLONG) {
        *Since = Now;
    }
    if (Now < *Since || Now - *Since >= CAPTURE_PMIC_CONTENDED_LIMIT_100NS) {
        return FALSE;
    }
    LARGE_INTEGER Delay;
    Delay.QuadPart = -CAPTURE_PMIC_CONTENDED_PAUSE_100NS;
    return KeDelayExecutionThread(KernelMode, FALSE, &Delay) == STATUS_SUCCESS;
}

static NTSTATUS PmicCall(MTK_CAPTURE_PMIC *Pmic, CAPTURE_PMIC_POLL *Poll, USHORT Operation,
                         ULONGLONG Generation, ULONG Address, ULONG Value,
                         MTK_CAPTURE_PMIC_REQUEST *Reply)
{
    const BOOLEAN PlaybackAcquire=(Pmic->Version==MTK_HEADPHONE_PMIC_VERSION ||
                                   Pmic->Version==MTK_DUPLEX_PMIC_VERSION) &&
                                    Operation==MtkCapturePmicOpAcquire;
    while (Poll->Calls < CAPTURE_PMIC_MAX_CALLS && PmicNow() - Poll->Start < CAPTURE_PMIC_JOB_100NS) {
        GUID Guid = PmicHandler;
        ULONGLONG EfiStatus = MAXULONGLONG;
        RtlZeroMemory(Reply, sizeof(*Reply));
        Reply->Size = sizeof(*Reply);
        Reply->Version = Pmic->Version;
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
            if (PlaybackAcquire) return STATUS_DEVICE_BUSY;
            KeStallExecutionProcessor(CAPTURE_PMIC_POLL_US);
            continue;
        }
        if (Status != STATUS_SUCCESS || EfiStatus) {
            return STATUS_IO_DEVICE_ERROR;
        }
        if (Reply->Size != sizeof(*Reply) || Reply->Version != Pmic->Version ||
            Reply->Operation != Operation || Reply->Reserved0 || Reply->Reserved[0] ||
            Reply->Reserved[1] || Reply->Reserved[2] || Reply->State > MtkCapturePmicFault ||
            Reply->Result > MtkCapturePmicExhausted ||
            (Reply->Flags && (Operation != MtkCapturePmicOpQuery || Reply->Result != MtkCapturePmicSuccess))) {
            return STATUS_DEVICE_DATA_ERROR;
        }
        if (Reply->Result != MtkCapturePmicBusy) {
            return STATUS_SUCCESS;
        }
        if (Reply->State != MtkCapturePmicIdle || Reply->Generation != Generation ||
            Reply->Address != Address || Reply->Value != Value) {
            return STATUS_DEVICE_DATA_ERROR;
        }
        if (PlaybackAcquire) return STATUS_DEVICE_BUSY;
        KeStallExecutionProcessor(CAPTURE_PMIC_POLL_US);
    }
    return STATUS_DEVICE_BUSY;
}

static NTSTATUS PmicResult(ULONG Result)
{
    switch (Result) {
    case MtkCapturePmicInvalid: return STATUS_INVALID_PARAMETER;
    case MtkCapturePmicWrongState:
    case MtkCapturePmicStaleGeneration: return STATUS_INVALID_DEVICE_STATE;
    case MtkCapturePmicExhausted: return STATUS_INTEGER_OVERFLOW;
    case MtkCapturePmicIoError: return STATUS_IO_DEVICE_ERROR;
    case MtkCapturePmicTimeout: return STATUS_IO_TIMEOUT;
    default: return STATUS_DEVICE_DATA_ERROR;
    }
}

static BOOLEAN BeginRejected(const MTK_CAPTURE_PMIC_REQUEST *Reply)
{
    return Reply->State == MtkCapturePmicIdle &&
           (Reply->Result == MtkCapturePmicInvalid ||
            Reply->Result == MtkCapturePmicWrongState ||
            Reply->Result == MtkCapturePmicStaleGeneration ||
            Reply->Result == MtkCapturePmicExhausted);
}

/* One broker job. A write completes with the register as read back; the
 * broker has already compared the masked field (IoError when it differs). */
static NTSTATUS PmicJob(MTK_CAPTURE_PMIC *Pmic, USHORT Operation, ULONG Address,
                        ULONG Value, PULONG ReadValue)
{
    BOOLEAN Acquire = Operation == MtkCapturePmicOpAcquire;
    BOOLEAN Write = Operation == MtkCapturePmicOpWrite;
    ULONG Mask = Value >> 16, Data = Value & 0xFFFFU;
    CAPTURE_PMIC_POLL Poll = {PmicNow(), 0};
    MTK_CAPTURE_PMIC_REQUEST Reply;
    NTSTATUS Status = PmicCall(Pmic, &Poll, Operation, Pmic->Lease, Address, Value, &Reply);
    if (Status == STATUS_DEVICE_BUSY || Status == STATUS_PRM_INTERFACE_INACCESSIBLE) {
        return Status; /* nothing was accepted */
    }
    if (Status != STATUS_SUCCESS) {
        goto Uncertain;
    }
    if (BeginRejected(&Reply)) {
        return PmicResult(Reply.Result);
    }
    ULONGLONG Job = Reply.Generation;
    if (Job <= Pmic->Lease || Reply.Address != Address || Reply.Value != Value ||
        (Acquire ? (Reply.State != MtkCapturePmicDone || Reply.Result != MtkCapturePmicSuccess)
                 : (Reply.State != MtkCapturePmicPending || Reply.Result != MtkCapturePmicInProgress))) {
        Status = STATUS_DEVICE_DATA_ERROR;
        goto Uncertain;
    }
    while (Reply.State == MtkCapturePmicPending) {
        KeStallExecutionProcessor(CAPTURE_PMIC_POLL_US);
        Status = PmicCall(Pmic, &Poll, MtkCapturePmicOpStep, Job, 0, 0, &Reply);
        if (Status != STATUS_SUCCESS) {
            goto Uncertain;
        }
        if (Reply.Generation != Job || Reply.Address != Address ||
            (Reply.State == MtkCapturePmicPending && Reply.Result != MtkCapturePmicInProgress)) {
            Status = STATUS_DEVICE_DATA_ERROR;
            goto Uncertain;
        }
    }
    if (Reply.State == MtkCapturePmicFault) {
        Status = PmicResult(Reply.Result);
        goto Uncertain;
    }
    if (Reply.State != MtkCapturePmicDone ||
        (Reply.Result != MtkCapturePmicSuccess && (!Write || Reply.Result != MtkCapturePmicIoError)) ||
        (Acquire ? Reply.Value != 0 : Reply.Value > MAXUSHORT) ||
        (Write && Reply.Result == MtkCapturePmicSuccess && (Reply.Value & Mask) != Data)) {
        Status = STATUS_DEVICE_DATA_ERROR;
        goto Uncertain;
    }
    ULONG Result = Reply.Result;
    ULONG CompleteValue = Reply.Value;
    Status = PmicCall(Pmic, &Poll, MtkCapturePmicOpAck, Job, 0, 0, &Reply);
    if (Status != STATUS_SUCCESS) {
        goto Uncertain;
    }
    if (Reply.State != MtkCapturePmicIdle || Reply.Result != MtkCapturePmicSuccess ||
        Reply.Generation != Job || Reply.Address != Address || Reply.Value != CompleteValue) {
        Status = STATUS_DEVICE_DATA_ERROR;
        goto Uncertain;
    }
    if (Result != MtkCapturePmicSuccess) {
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
    /* The job may still own a WACS response or have changed the codec.
       Keep the lease and the module until the device is restarted. */
    Pmic->Uncertain = TRUE;
    return Status == STATUS_DEVICE_BUSY ? STATUS_IO_TIMEOUT : Status;
}

static NTSTATUS PmicUnlock(MTK_CAPTURE_PMIC *Pmic)
{
    GUID Guid = PmicHandler;
    ULONGLONG Since = MAXULONGLONG;
    NTSTATUS Status;
    do {
        Status = Pmic->Interface.UnlockModule(&Guid);
    } while (PmicContended(Status, &Since));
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

static NTSTATUS PmicLock(MTK_CAPTURE_PMIC *Pmic)
{
    if (Pmic->Uncertain) {
        return STATUS_DEVICE_NOT_READY;
    }
    if (Pmic->ModuleLocked) {
        /* Only a definitely unexecuted unlock can leave a reusable lock. */
        NTSTATUS Status = PmicUnlock(Pmic);
        if (Status != STATUS_SUCCESS) {
            return Status;
        }
    }
    GUID Guid = PmicHandler;
    ULONGLONG Since = MAXULONGLONG;
    NTSTATUS Status;
    do {
        Status = Pmic->Interface.LockModule(&Guid);
        if (Status == STATUS_PRM_MODULE_ALREADY_LOCKED) {
            Status = STATUS_PRM_CONCURRENT_OPERATION;
        }
    } while (PmicContended(Status, &Since));
    Status = PmicSessionStatus(Status);
    if (Status == STATUS_SUCCESS) {
        Pmic->ModuleLocked = TRUE;
    }
    return NT_SUCCESS(Status) && Status != STATUS_SUCCESS ? STATUS_UNSUCCESSFUL : Status;
}

static NTSTATUS PmicEndWindow(MTK_CAPTURE_PMIC *Pmic, NTSTATUS Status)
{
    if (Pmic->ModuleLocked && !Pmic->Uncertain) {
        NTSTATUS Unlock = PmicUnlock(Pmic);
        if (Unlock != STATUS_SUCCESS) {
            return Unlock;
        }
    }
    return Status;
}

static NTSTATUS PmicScopedJob(MTK_CAPTURE_PMIC *Pmic, USHORT Operation, ULONG Address,
                              ULONG Value, PULONG ReadValue)
{
    NTSTATUS Status = PmicLock(Pmic);
    if (Status != STATUS_SUCCESS) {
        return Status;
    }
    /* Pin across Begin/Step/Ack only. Firmware keeps the audio lease
       and its snapshots, while CONN, BAT0 and UFS can acquire the OS pin
       between complete jobs. A module replacement without that lease
       returns stale/wrong-state; never silently reacquire or replay. */
    return PmicEndWindow(Pmic, PmicJob(Pmic, Operation, Address, Value, ReadValue));
}

static NTSTATUS PmicAcquire(MTK_CAPTURE_PMIC *Pmic,USHORT Version,ULONG Capability)
{
    if (!Pmic || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (Pmic->Uncertain) {
        return STATUS_DEVICE_NOT_READY;
    }
    if (Pmic->ModuleLocked || Pmic->Lease) {
        return STATUS_DEVICE_BUSY;
    }
    PRM_INTERFACE Interface;
    RtlZeroMemory(&Interface, sizeof(Interface));
    NTSTATUS Status = PmicSessionStatus(ExGetPrmInterface(PRM_INTERFACE_V1, &Interface));
    if (Status != STATUS_SUCCESS) {
        return NT_SUCCESS(Status) ? STATUS_UNSUCCESSFUL : Status;
    }
    if (Interface.Version != PRM_INTERFACE_V1 || !Interface.LockModule || !Interface.UnlockModule ||
        !Interface.QueryHandler || !Interface.InvokeHandler) {
        return STATUS_NOT_SUPPORTED;
    }
    Pmic->Interface = Interface;
    Pmic->Version = Version;
    Status = PmicLock(Pmic);
    if (Status != STATUS_SUCCESS) {
        return Status;
    }

    GUID Guid = PmicHandler;
    BOOLEAN Present = FALSE;
    ULONGLONG Since = MAXULONGLONG;
    do {
        Status = Interface.QueryHandler(&Guid, &Present);
    } while (PmicContended(Status, &Since));
    Status = PmicSessionStatus(Status);
    if (Status == STATUS_SUCCESS && Present == TRUE) {
        CAPTURE_PMIC_POLL Poll = {PmicNow(), 0};
        MTK_CAPTURE_PMIC_REQUEST Reply;
        Status = PmicCall(Pmic, &Poll, MtkCapturePmicOpQuery, 0, 0, 0, &Reply);
        if (Status == STATUS_SUCCESS) {
            /* Older firmware answers an unknown version Invalid. */
            if (Reply.Result == MtkCapturePmicInvalid || (Reply.Flags & Capability) == 0) {
                Status = STATUS_NOT_SUPPORTED;
            } else if (Reply.State != MtkCapturePmicIdle || Reply.Result != MtkCapturePmicSuccess ||
                       Reply.Flags != Capability ||
                       Reply.Generation || Reply.Address || Reply.Value) {
                Status = STATUS_DEVICE_DATA_ERROR;
            } else {
                Status = PmicJob(Pmic, MtkCapturePmicOpAcquire, 0, 0, NULL);
            }
        }
    } else if (NT_SUCCESS(Status)) {
        Status = Status == STATUS_SUCCESS ? STATUS_NOT_SUPPORTED : STATUS_UNSUCCESSFUL;
    }
    if (!Pmic->Uncertain) {
        NTSTATUS Unlock = PmicUnlock(Pmic);
        if (Unlock != STATUS_SUCCESS) {
            Status = Unlock;
        }
    }
    /* Only ExGetPrmInterface or the initial LockModule refusal can defer
       a startup probe. After taking the lock even a failed unlock or a
       missing Ack must remain a hard failure for this open. */
    return Status == STATUS_PRM_INTERFACE_INACCESSIBLE ? STATUS_DEVICE_NOT_READY : Status;
}

NTSTATUS MtkCapturePmicAcquire(MTK_CAPTURE_PMIC *Pmic)
{
    return PmicAcquire(Pmic, MTK_CAPTURE_PMIC_VERSION, MTK_CAPTURE_PMIC_CAP_AUDIO);
}

NTSTATUS MtkHeadphonePmicAcquire(MTK_CAPTURE_PMIC *Pmic)
{
    return PmicAcquire(Pmic, MTK_HEADPHONE_PMIC_VERSION, MTK_HEADPHONE_PMIC_CAP_AUDIO);
}

NTSTATUS MtkDuplexPmicAcquire(MTK_CAPTURE_PMIC *Pmic)
{
    return PmicAcquire(Pmic, MTK_DUPLEX_PMIC_VERSION, MTK_DUPLEX_PMIC_CAP_AUDIO);
}

NTSTATUS MtkCapturePmicRelease(MTK_CAPTURE_PMIC *Pmic)
{
    if (!Pmic || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (Pmic->Uncertain) {
        return STATUS_DEVICE_NOT_READY;
    }
    if (!Pmic->Lease) {
        return PmicEndWindow(Pmic, STATUS_SUCCESS);
    }
    NTSTATUS Status = PmicLock(Pmic);
    if (Status != STATUS_SUCCESS) {
        return Status;
    }
    CAPTURE_PMIC_POLL Poll = {PmicNow(), 0};
    MTK_CAPTURE_PMIC_REQUEST Reply;
    Status = PmicCall(Pmic, &Poll, MtkCapturePmicOpRelease, Pmic->Lease, 0, 0, &Reply);
    if (Status == STATUS_SUCCESS) {
        if (BeginRejected(&Reply)) {
            Status = PmicResult(Reply.Result);
        } else if (Reply.State != MtkCapturePmicIdle || Reply.Result != MtkCapturePmicSuccess ||
                   Reply.Generation < Pmic->Lease || Reply.Address || Reply.Value) {
            /* Release answers with the broker's latest job generation. */
            Status = STATUS_DEVICE_DATA_ERROR;
        } else {
            Pmic->Lease = 0;
        }
    }
    /* Release is a metadata operation, idempotent for the old token.
       It cannot leave a WACS command pending, even with a lost reply. */
    return PmicEndWindow(Pmic, Status);
}

NTSTATUS MtkCapturePmicRead(MTK_CAPTURE_PMIC *Pmic, ULONG Address, ULONG *Value)
{
    ULONG Result;
    if (!Pmic || !Value || Address > MAXUSHORT || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (!Pmic->Lease || Pmic->Uncertain) {
        return STATUS_DEVICE_NOT_READY;
    }
    NTSTATUS Status = PmicScopedJob(Pmic, MtkCapturePmicOpRead, Address, 0, &Result);
    if (Status == STATUS_SUCCESS) {
        *Value = Result;
    }
    return Status;
}

NTSTATUS MtkCapturePmicUpdate(MTK_CAPTURE_PMIC *Pmic, ULONG Address, ULONG Mask, ULONG Data)
{
    if (!Pmic || Address > MAXUSHORT || !Mask || Mask > MAXUSHORT || (Data & ~Mask) ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (!Pmic->Lease || Pmic->Uncertain) {
        return STATUS_DEVICE_NOT_READY;
    }
    return PmicScopedJob(Pmic, MtkCapturePmicOpWrite, Address, (Mask << 16) | Data, NULL);
}
