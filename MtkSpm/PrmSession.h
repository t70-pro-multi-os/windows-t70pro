/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_SPM_PRM_SESSION_H
#define MTK_SPM_PRM_SESSION_H

#include <ntddk.h>
#include <prminterface.h>

#ifndef STATUS_PRM_MODULE_ALREADY_LOCKED
#define STATUS_PRM_MODULE_ALREADY_LOCKED ((NTSTATUS)0xC0EE0204L)
#endif

/* MtkUfsPrm exports the PMIC and RTC handlers from one firmware module.
 * The owner pins that module once around a complete high-level operation.
 * A body can get the scoped interface only on the executing thread. */
typedef NTSTATUS MTK_PRM_SESSION_BODY(PVOID Context);
typedef enum { PrmStageNone, PrmStageOwner, PrmStageDrain, PrmStageInterface, PrmStageLock } MTK_PRM_STAGE;
typedef struct {
    ULONG LockOk, LockRefused, LastLockStatus;
    ULONG UnlockOk, UnlockRefused, LastUnlockStatus;
    ULONG LockKept;
} MTK_PRM_OWNER_STATS;
void MtkPrmOwnerInitialize(void);
NTSTATUS MtkPrmReadStats(MTK_PRM_OWNER_STATS *Stats);
NTSTATUS MtkPrmRun(MTK_PRM_SESSION_BODY *Body, PVOID Context, PBOOLEAN Invoked, MTK_PRM_STAGE *Stage);
NTSTATUS MtkPrmProbe(void);
NTSTATUS MtkPrmDrain(void);
NTSTATUS MtkPrmScopedInterface(ULONG Version, PPRM_INTERFACE Interface);

#endif
