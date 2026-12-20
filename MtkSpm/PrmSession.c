/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "PrmSession.h"
#include <Library/MtkPmicBroker.h>
#include <Library/MtkRtcEventWire.h>

#ifndef STATUS_PRM_MODULE_ALREADY_LOCKED
#define STATUS_PRM_MODULE_ALREADY_LOCKED ((NTSTATUS)0xC0EE0204L)
#endif

/* Only these handlers are called through this owner. Both are exported by
 * the same MtkUfsPrm module, so one module pin covers either handler. */
static const GUID PmicHandler = MTK_PMIC_PRM_HANDLER_GUID;
static const GUID RtcHandler = MTK_RTC_ACPI_PRM_HANDLER_GUID;

typedef enum { PrmUnlocked, PrmRetained, PrmUnknown } PRM_LOCK_STATE;
typedef struct {
    PRM_INTERFACE Interface;
    ULONG ScopedLocks;
} PRM_SESSION;

static KMUTEX OwnerLock;
static PRM_SESSION *Current;
static PKTHREAD OwnerThread;
static PRM_INTERFACE RetainedInterface;
static PRM_LOCK_STATE LockState;
static MTK_PRM_OWNER_STATS OwnerStats;

static BOOLEAN KnownHandler(const GUID *Handler)
{
    return Handler && (RtlEqualMemory(Handler, &PmicHandler, sizeof(*Handler)) ||
                       RtlEqualMemory(Handler, &RtcHandler, sizeof(*Handler)));
}

static BOOLEAN Scoped(const GUID *Handler)
{
    return Current && OwnerThread == KeGetCurrentThread() && KnownHandler(Handler);
}

static NTSTATUS ScopedLock(LPGUID Handler)
{
    if (!Scoped(Handler)) return STATUS_INVALID_DEVICE_STATE;
    ++Current->ScopedLocks;
    return STATUS_SUCCESS;
}

static NTSTATUS ScopedUnlock(LPGUID Handler)
{
    if (!Scoped(Handler) || !Current->ScopedLocks) return STATUS_INVALID_DEVICE_STATE;
    --Current->ScopedLocks;
    return STATUS_SUCCESS;
}

static NTSTATUS ScopedQuery(LPGUID Handler, PBOOLEAN Found)
{
    if (!Scoped(Handler) || !Found) return STATUS_INVALID_DEVICE_STATE;
    return Current->Interface.QueryHandler(Handler, Found);
}

static NTSTATUS ScopedInvoke(LPGUID Handler, PVOID Parameter, ULONG Reserved, PULONG64 EfiStatus)
{
    if (!Scoped(Handler) || !Parameter || !EfiStatus) return STATUS_INVALID_DEVICE_STATE;
    return Current->Interface.InvokeHandler(Handler, Parameter, Reserved, EfiStatus);
}

void MtkPrmOwnerInitialize(void)
{
    KeInitializeMutex(&OwnerLock, 0);
    Current = NULL;
    OwnerThread = NULL;
    RtlZeroMemory(&RetainedInterface, sizeof(RetainedInterface));
    LockState = PrmUnlocked;
    RtlZeroMemory(&OwnerStats, sizeof(OwnerStats));
}

static NTSTATUS EnterOwner(void)
{
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) return STATUS_INVALID_DEVICE_STATE;
    NTSTATUS Status = KeWaitForSingleObject(&OwnerLock, Executive, KernelMode, FALSE, NULL);
    return Status == STATUS_SUCCESS ? STATUS_SUCCESS :
           NT_SUCCESS(Status) ? STATUS_UNSUCCESSFUL : Status;
}

static void LeaveOwner(void)
{
    (void)KeReleaseMutex(&OwnerLock, FALSE);
}

static void Count(ULONG *Value)
{
    if (*Value != MAXULONG) ++*Value;
}

static NTSTATUS LockModule(PRM_INTERFACE *Interface, LPGUID Handler)
{
    NTSTATUS Status = Interface->LockModule(Handler);
    if (Status == STATUS_SUCCESS) Count(&OwnerStats.LockOk);
    else {
        Count(&OwnerStats.LockRefused);
        OwnerStats.LastLockStatus = (ULONG)Status;
    }
    return Status;
}

static NTSTATUS UnlockModule(PRM_INTERFACE *Interface, LPGUID Handler)
{
    NTSTATUS Status = Interface->UnlockModule(Handler);
    if (Status == STATUS_SUCCESS) Count(&OwnerStats.UnlockOk);
    else {
        Count(&OwnerStats.UnlockRefused);
        OwnerStats.LastUnlockStatus = (ULONG)Status;
    }
    return Status;
}

/* An explicit refusal means Unlock did not run. Keep that known pin with
 * its original interface and release it before the next operation. An
 * unexpected result has an uncertain outcome and is never replayed. */
static NTSTATUS DrainOwner(void)
{
    if (LockState != PrmRetained) return STATUS_SUCCESS;
    GUID Handler = PmicHandler;
    NTSTATUS Status = UnlockModule(&RetainedInterface, &Handler);
    if (Status == STATUS_SUCCESS || Status == STATUS_PRM_MODULE_UNLOCKED) {
        LockState = PrmUnlocked;
        RtlZeroMemory(&RetainedInterface, sizeof(RetainedInterface));
        return STATUS_SUCCESS;
    }
    if (Status != STATUS_PRM_CONCURRENT_OPERATION && Status != STATUS_PRM_INTERFACE_INACCESSIBLE)
        LockState = PrmUnknown;
    return Status;
}

static NTSTATUS GetInterface(PRM_INTERFACE *Interface)
{
    RtlZeroMemory(Interface, sizeof(*Interface));
    NTSTATUS Status = ExGetPrmInterface(PRM_INTERFACE_V1, Interface);
    if (Status != STATUS_SUCCESS) return Status;
    if (Interface->Version != PRM_INTERFACE_V1 || !Interface->LockModule ||
        !Interface->UnlockModule || !Interface->QueryHandler || !Interface->InvokeHandler)
        return STATUS_NOT_SUPPORTED;
    return STATUS_SUCCESS;
}

NTSTATUS MtkPrmRun(MTK_PRM_SESSION_BODY *Body, PVOID Context, PBOOLEAN Invoked, MTK_PRM_STAGE *Stage)
{
    if (!Body || !Invoked) return STATUS_INVALID_PARAMETER;
    *Invoked = FALSE;
    if (Stage) *Stage = PrmStageOwner;
    NTSTATUS Status = EnterOwner();
    if (Status != STATUS_SUCCESS) return Status;
    if (Stage) *Stage = PrmStageDrain;
    Status = DrainOwner();
    PRM_SESSION Session;
    RtlZeroMemory(&Session, sizeof(Session));
    if (Status == STATUS_SUCCESS) {
        if (Stage) *Stage = PrmStageInterface;
        Status = GetInterface(&Session.Interface);
    }
    GUID Handler = PmicHandler;
    if (Status == STATUS_SUCCESS) {
        if (Stage) *Stage = PrmStageLock;
        Status = LockModule(&Session.Interface, &Handler);
    }
    if (Status == STATUS_SUCCESS) {
        if (Stage) *Stage = PrmStageNone;
        /* A new successful lock also proves a previous ambiguous unlock
         * left the module available. No foreign lock is released. */
        LockState = PrmUnlocked;
        Current = &Session;
        OwnerThread = KeGetCurrentThread();
        *Invoked = TRUE;
        Status = Body(Context);
        OwnerThread = NULL;
        Current = NULL;
        NTSTATUS Unlock = UnlockModule(&Session.Interface, &Handler);
        if (Unlock != STATUS_SUCCESS && Unlock != STATUS_PRM_MODULE_UNLOCKED) {
            if (Unlock == STATUS_PRM_CONCURRENT_OPERATION || Unlock == STATUS_PRM_INTERFACE_INACCESSIBLE) {
                RetainedInterface = Session.Interface;
                LockState = PrmRetained;
            } else {
                LockState = PrmUnknown;
            }
        }
    }
    LeaveOwner();
    return Status;
}

/* If an unlock had an ambiguous result, try acquiring a fresh module lock.
 * A successful acquire proves the prior lock is gone. A refused acquire
 * never unlocks another caller's module. */
static NTSTATUS CheckUnknownOwner(void)
{
    if (LockState != PrmUnknown) return STATUS_SUCCESS;
    PRM_INTERFACE Interface;
    NTSTATUS Status = GetInterface(&Interface);
    GUID Handler = PmicHandler;
    if (Status == STATUS_SUCCESS) Status = LockModule(&Interface, &Handler);
    if (Status != STATUS_SUCCESS) return Status;
    LockState = PrmUnlocked;
    Status = UnlockModule(&Interface, &Handler);
    if (Status == STATUS_SUCCESS || Status == STATUS_PRM_MODULE_UNLOCKED)
        return STATUS_SUCCESS;
    if (Status == STATUS_PRM_CONCURRENT_OPERATION || Status == STATUS_PRM_INTERFACE_INACCESSIBLE) {
        RetainedInterface = Interface;
        LockState = PrmRetained;
    } else {
        LockState = PrmUnknown;
    }
    return Status;
}

NTSTATUS MtkPrmProbe(void)
{
    NTSTATUS Status = EnterOwner();
    if (Status != STATUS_SUCCESS) return Status;
    Status = DrainOwner();
    if (Status == STATUS_SUCCESS) Status = CheckUnknownOwner();
    PRM_INTERFACE Interface;
    if (Status == STATUS_SUCCESS) Status = GetInterface(&Interface);
    LeaveOwner();
    return Status;
}

NTSTATUS MtkPrmDrain(void)
{
    NTSTATUS Status = EnterOwner();
    if (Status != STATUS_SUCCESS) return Status;
    Status = DrainOwner();
    if (Status == STATUS_SUCCESS) Status = CheckUnknownOwner();
    LeaveOwner();
    return Status;
}

NTSTATUS MtkPrmReadStats(MTK_PRM_OWNER_STATS *Stats)
{
    if (!Stats) return STATUS_INVALID_PARAMETER;
    NTSTATUS Status = EnterOwner();
    if (Status != STATUS_SUCCESS) return Status;
    *Stats = OwnerStats;
    Stats->LockKept = LockState != PrmUnlocked;
    LeaveOwner();
    return STATUS_SUCCESS;
}

NTSTATUS MtkPrmScopedInterface(ULONG Version, PPRM_INTERFACE Interface)
{
    if (!Interface || Version != PRM_INTERFACE_V1 || !Current ||
        OwnerThread != KeGetCurrentThread()) return STATUS_INVALID_DEVICE_STATE;
    *Interface = (PRM_INTERFACE){PRM_INTERFACE_V1, ScopedUnlock, ScopedLock, ScopedInvoke, ScopedQuery};
    return STATUS_SUCCESS;
}
