// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "SdPower.h"
#include <Library/MtkPmicBroker.h>

#define SD_POWER_POLL_US 10U
#define SD_POWER_MAX_CALLS 4096U
#define SD_POWER_JOB_100NS 400000ULL
#define SD_POWER_SETTLE_100NS 200000ULL
#define SD_VMCH_VOLTAGE 0x1E48U
#define SD_PRM_CONTENDED_PAUSE_100NS 10000LL
#define SD_PRM_CONTENDED_LIMIT_100NS 500000ULL
#ifndef STATUS_PRM_MODULE_ALREADY_LOCKED
#define STATUS_PRM_MODULE_ALREADY_LOCKED ((NTSTATUS)0xC0EE0204L)
#endif

C_ASSERT(sizeof(MTK_PMIC_BROKER_REQUEST) == 64);

typedef struct {
    ULONGLONG Start;
    ULONG Calls;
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
    return KeDelayExecutionThread(KernelMode, FALSE, &Delay) == STATUS_SUCCESS;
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
    while (Poll->Calls < SD_POWER_MAX_CALLS && SdNow() - Poll->Start < SD_POWER_JOB_100NS) {
        GUID Guid = SdPowerHandler;
        ULONGLONG EfiStatus = MAXULONGLONG;
        RtlZeroMemory(Request, sizeof(*Request));
        Request->Size = sizeof(*Request);
        Request->Version = MTK_PMIC_BROKER_VERSION_SD_POWER;
        Request->Operation = Operation;
        Request->Generation = Generation;
        ++Poll->Calls;
        NTSTATUS Status = Power->Interface.InvokeHandler(&Guid, Request, 0, &EfiStatus);
        if (Status == STATUS_PRM_INTERFACE_INACCESSIBLE) {
            return Status;
        }
        if (SdPrmIsBusy(Status)) {
            KeStallExecutionProcessor(SD_POWER_POLL_US);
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
            Request->Address || Request->Value) {
            return STATUS_DEVICE_DATA_ERROR;
        }
        KeStallExecutionProcessor(SD_POWER_POLL_US);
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

    SD_POWER_POLL Poll = {SdNow(), 0};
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
    return STATUS_SUCCESS;
}

/* A documented refusal means the unlock did not run and we still own the
 * OS pin; only then may we retry. Any other failure is ambiguous. */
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
    if (Power->UnlockUncertain) {
        return STATUS_DEVICE_NOT_READY;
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
    Status = SdExactStatus(Status);
    if (Status == STATUS_SUCCESS) {
        Power->ModuleLocked = FALSE;
    } else {
        Power->UnlockUncertain = TRUE;
        Power->Faulted = TRUE;
    }
    return Status;
}

static NTSTATUS
SdRunJob(MTK_SD_POWER *Power, BOOLEAN Enable)
{
    SD_POWER_POLL Poll = {SdNow(), 0};
    MTK_PMIC_BROKER_REQUEST Request;
    USHORT Operation = Enable ? MtkPmicBrokerAcquireSdPower : MtkPmicBrokerReleaseSdPower;
    NTSTATUS Status = SdCall(Power, &Poll, Operation, Power->Lease, &Request);
    if (Status == STATUS_DEVICE_BUSY || Status == STATUS_PRM_INTERFACE_INACCESSIBLE) {
        /* Not run: nothing was accepted. */
        return Status;
    }
    if (Status != STATUS_SUCCESS) {
        goto Uncertain;
    }
    if (Request.State == MtkPmicBrokerStateIdle &&
        (Request.Result == MtkPmicBrokerResultInvalid || Request.Result == MtkPmicBrokerResultWrongState ||
         Request.Result == MtkPmicBrokerResultStaleGeneration || Request.Result == MtkPmicBrokerResultExhausted)) {
        Power->Faulted = !Enable;
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (!Enable && Request.State == MtkPmicBrokerStateIdle &&
        Request.Result == MtkPmicBrokerResultSuccess && Request.Generation > Power->Lease &&
        !Request.Address && !Request.Value) {
        /* A validated replay of an already acknowledged release. */
        Power->Lease = 0;
        Power->Settled = FALSE;
        return STATUS_SUCCESS;
    }
    if (Request.State != MtkPmicBrokerStatePending || Request.Result != MtkPmicBrokerResultInProgress ||
        Request.Generation <= Power->Lease || Request.Address != SD_VMCH_VOLTAGE || Request.Value) {
        Status = STATUS_DEVICE_DATA_ERROR;
        goto Uncertain;
    }

    ULONGLONG Job = Request.Generation;
    for (;;) {
        KeStallExecutionProcessor(SD_POWER_POLL_US);
        Status = SdCall(Power, &Poll, MtkPmicBrokerStep, Job, &Request);
        if (Status != STATUS_SUCCESS) {
            goto Uncertain;
        }
        if (Request.Generation != Job) {
            Status = STATUS_DEVICE_DATA_ERROR;
            goto Uncertain;
        }
        if (Request.State != MtkPmicBrokerStatePending ||
            Request.Result != MtkPmicBrokerResultInProgress || Request.Value || !SdKnownRail(Request.Address)) {
            break;
        }
    }
    if (Request.State == MtkPmicBrokerStateFault) {
        Status = Request.Result == MtkPmicBrokerResultTimeout ? STATUS_IO_TIMEOUT : STATUS_IO_DEVICE_ERROR;
        goto Uncertain;
    }
    BOOLEAN Completed = Request.Result == MtkPmicBrokerResultSuccess &&
                        !Request.Address && Request.Value == (Enable ? 1U : 0U);
    BOOLEAN Rejected = (Request.Result == MtkPmicBrokerResultWrongState ||
                        Request.Result == MtkPmicBrokerResultIoError) &&
                       !Request.Value && SdKnownRail(Request.Address);
    if (Request.State != MtkPmicBrokerStateDone || (!Completed && !Rejected)) {
        Status = STATUS_DEVICE_DATA_ERROR;
        goto Uncertain;
    }
    ULONG Address = Request.Address;
    ULONG Value = Request.Value;
    ULONG Result = Request.Result;
    Status = SdCall(Power, &Poll, MtkPmicBrokerAck, Job, &Request);
    if (Status != STATUS_SUCCESS) {
        goto Uncertain;
    }
    if (Request.State != MtkPmicBrokerStateIdle || Request.Result != MtkPmicBrokerResultSuccess ||
        Request.Generation != Job || Request.Address != Address || Request.Value != Value) {
        Status = STATUS_DEVICE_DATA_ERROR;
        goto Uncertain;
    }
    if (!Completed) {
        Power->Faulted = !Enable || Result == MtkPmicBrokerResultIoError;
        return Result == MtkPmicBrokerResultWrongState ? STATUS_INVALID_DEVICE_STATE : STATUS_IO_DEVICE_ERROR;
    }
    Power->Lease = Enable ? Job : 0;
    Power->Settled = FALSE;
    return STATUS_SUCCESS;

Uncertain:
    /* An accepted job may still own WACS. Leave its module pinned and avoid
       replaying any operation after losing its response or deadline. */
    Power->Faulted = TRUE;
    return Status == STATUS_DEVICE_BUSY ? STATUS_IO_TIMEOUT :
           Status == STATUS_PRM_INTERFACE_INACCESSIBLE ? STATUS_IO_DEVICE_ERROR : Status;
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
        Status = SdRunJob(Power, TRUE);
    }
    if (Status == STATUS_SUCCESS) {
        Power->Firmware = MtkSdFirmwareNone;
        Power->Event = Firmware == MtkSdFirmwareNone ? MtkSdPowerLeased : MtkSdPowerAdoptionLeased;
        if (!Enable) {
            Status = SdRunJob(Power, FALSE);
            if (Status == STATUS_SUCCESS) {
                Power->Event = MtkSdPowerAdoptionReleased;
            }
        }
        return Status;
    }
    if (Power->Faulted || Power->Lease ||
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
        NTSTATUS Status = SdExactStatus(KeDelayExecutionThread(KernelMode, FALSE, &Delay));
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
                Power->Settled = FALSE;
                Status = SdRunJob(Power, FALSE);
                if (Status == STATUS_SUCCESS) {
                    Power->Event = MtkSdPowerReleased;
                }
            }
        }
    } else if (Enable || Power->Firmware != MtkSdFirmwareNone) {
        Status = SdNoLease(Power, Enable);
    }
    /* Preserve an operation's failure; never mask a failed close as success.
     * A known-retained pin is drained before retrying or during slot cleanup.
     * Never replay accepted/uncertain power work to get another unlock. */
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
