/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "PrmSession.h"
#include <Library/MtkPmicBroker.h>
#include "../Tools/T70Delay.h"

/* prm.sys never waits: it returns STATUS_PRM_CONCURRENT_OPERATION while
 * another caller is inside the module and STATUS_PRM_MODULE_LOCKED while
 * another client holds its lock (ntstatus.h). Both say the call did not run,
 * so it is made again after 1 ms. MtkSd, MtkUfsPower and the ACPI RTC methods
 * share this module. The limit is the longest a client keeps it for one
 * broker job: 100 ms to begin and 250 ms to finish (SdPower.c, PmicPrm.c). */
#define PRM_PAUSE_100NS 10000LL
#define PRM_LIMIT_100NS 3500000ULL

static GUID ModuleHandler = MTK_PMIC_PRM_HANDLER_GUID;
static PRM_INTERFACE Prm;
static BOOLEAN Held, Running, JobOpen;
static MTK_PRM_OWNER_STATS OwnerStats;

static ULONGLONG Now(void)
{
    ULONG64 Counter;
    return KeQueryInterruptTimePrecise(&Counter);
}

static BOOLEAN Refused(NTSTATUS Status)
{
    return Status == STATUS_PRM_CONCURRENT_OPERATION || Status == STATUS_PRM_MODULE_LOCKED;
}

/* TRUE after a pause when the refused call may be made again. */
static BOOLEAN Again(NTSTATUS Status, ULONGLONG Since)
{
    if (!Refused(Status) || Now() - Since >= PRM_LIMIT_100NS) return FALSE;
    LARGE_INTEGER Pause = {.QuadPart = -PRM_PAUSE_100NS};
    (void)T70DelayThread(KernelMode, FALSE, &Pause);
    return TRUE;
}

static void Count(NTSTATUS Status, ULONG *Ok, ULONG *Failed, ULONG *Last)
{
    ULONG *Value = Status == STATUS_SUCCESS ? Ok : Failed;
    if (*Value != MAXULONG) ++*Value;
    if (Status != STATUS_SUCCESS) *Last = (ULONG)Status;
}

static NTSTATUS Lock(void)
{
    if (Held) return STATUS_SUCCESS;
    ULONGLONG Since = Now();
    NTSTATUS Status;
    do Status = Prm.LockModule(&ModuleHandler); while (Again(Status, Since));
    Count(Status, &OwnerStats.LockOk, &OwnerStats.LockRefused, &OwnerStats.LastLockStatus);
    Held = Status == STATUS_SUCCESS;
    return Status;
}

/* An unlock that did not run leaves the module locked by this driver: the
 * next call uses that lock and ends it. Any other answer ends it. */
static NTSTATUS Unlock(void)
{
    if (!Held) return STATUS_SUCCESS;
    ULONGLONG Since = Now();
    NTSTATUS Status;
    do Status = Prm.UnlockModule(&ModuleHandler); while (Again(Status, Since));
    Count(Status, &OwnerStats.UnlockOk, &OwnerStats.UnlockRefused, &OwnerStats.LastUnlockStatus);
    Held = Refused(Status) || Status == STATUS_PRM_INTERFACE_INACCESSIBLE;
    return Held ? Status : STATUS_SUCCESS;
}

/* To Body, a module another client took after its last job is a refused call. */
static NTSTATUS Relock(void)
{
    NTSTATUS Status = Lock();
    return Refused(Status) ? STATUS_PRM_CONCURRENT_OPERATION : Status;
}

static NTSTATUS Query(LPGUID Handler, PBOOLEAN Found)
{
    NTSTATUS Status = Relock();
    return Status == STATUS_SUCCESS ? Prm.QueryHandler(Handler, Found) : Status;
}

/* The lock covers one broker job, from its Begin to its Ack: a client that got
 * in between would wait for a job this driver could not finish. It is free
 * between jobs, so that MtkSd can power the card while a battery or thermal
 * reading waits for its conversions. */
static NTSTATUS Invoke(LPGUID Handler, PVOID Parameter, ULONG Reserved, PULONG64 EfiStatus)
{
    NTSTATUS Status = Relock();
    if (Status != STATUS_SUCCESS) return Status;
    ULONGLONG Since = Now();
    do Status = Prm.InvokeHandler(Handler, Parameter, Reserved, EfiStatus); while (Again(Status, Since));
    if (Status == STATUS_SUCCESS && !*EfiStatus && RtlEqualMemory(Handler, &ModuleHandler, sizeof(*Handler))) {
        const MTK_PMIC_BROKER_REQUEST *Reply = Parameter;
        if (Reply->Result != MtkPmicBrokerResultBusy) JobOpen = Reply->State != MtkPmicBrokerStateIdle;
    }
    if (!JobOpen) (void)Unlock();
    return Status;
}

NTSTATUS MtkPrmRun(MTK_PRM_SESSION_BODY *Body, PVOID Context, MTK_PRM_STAGE *Stage)
{
    *Stage = PrmStageInterface;
    /* ExGetPrmInterface bugchecks (0x121) above PASSIVE_LEVEL. */
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) return STATUS_INVALID_DEVICE_STATE;
    NTSTATUS Status = STATUS_SUCCESS;
    if (!Held) Status = ExGetPrmInterface(PRM_INTERFACE_V1, &Prm);
    if (Status != STATUS_SUCCESS) return Status;
    *Stage = PrmStageLock;
    Status = Lock();
    if (Status != STATUS_SUCCESS) return Status;
    *Stage = PrmStageNone;
    Running = TRUE;
    JobOpen = FALSE;
    Status = Body(Context);
    Running = FALSE;
    (void)Unlock();
    return Status;
}

static NTSTATUS Nothing(PVOID Context)
{
    UNREFERENCED_PARAMETER(Context);
    return STATUS_SUCCESS;
}

NTSTATUS MtkPrmProbe(void)
{
    MTK_PRM_STAGE Stage;
    return MtkPrmRun(Nothing, NULL, &Stage);
}

NTSTATUS MtkPrmDrain(void)
{
    return Unlock();
}

void MtkPrmReadStats(MTK_PRM_OWNER_STATS *Stats)
{
    *Stats = OwnerStats;
    Stats->LockKept = Held;
}

NTSTATUS MtkPrmScopedInterface(ULONG Version, PPRM_INTERFACE Interface)
{
    if (!Running || Version != PRM_INTERFACE_V1) return STATUS_INVALID_DEVICE_STATE;
    *Interface = (PRM_INTERFACE){PRM_INTERFACE_V1, NULL, NULL, Invoke, Query};
    return STATUS_SUCCESS;
}
