/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_SPM_PRM_SESSION_H
#define MTK_SPM_PRM_SESSION_H

#include <ntddk.h>
#include <prminterface.h>

/* MtkUfsPrm exports the PMIC and RTC handlers from one firmware module. A run
 * is one PMIC operation; it locks the module for each firmware job in it and
 * is the only place that waits for the lock. The provider serializes all
 * calls (PmicMutex). */
typedef NTSTATUS MTK_PRM_SESSION_BODY(PVOID Context);
/* Where a run stopped before Body; None: Body ran and its status is returned. */
typedef enum { PrmStageNone, PrmStageInterface, PrmStageLock } MTK_PRM_STAGE;
typedef struct {
    ULONG LockOk, LockRefused, LastLockStatus;
    ULONG UnlockOk, UnlockRefused, LastUnlockStatus;
    ULONG LockKept;
} MTK_PRM_OWNER_STATS;
NTSTATUS MtkPrmRun(MTK_PRM_SESSION_BODY *Body, PVOID Context, MTK_PRM_STAGE *Stage);
/* One lock and unlock: STATUS_PRM_INTERFACE_INACCESSIBLE until Windows opens PRM. */
NTSTATUS MtkPrmProbe(void);
/* Finish an unlock that prm.sys kept refusing, before the provider unloads. */
NTSTATUS MtkPrmDrain(void);
void MtkPrmReadStats(MTK_PRM_OWNER_STATS *Stats);
/* For Body: query and invoke; the lock members are NULL. */
NTSTATUS MtkPrmScopedInterface(ULONG Version, PPRM_INTERFACE Interface);

#endif
