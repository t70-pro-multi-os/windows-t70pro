// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_CONN_PMIC_H
#define MTK_CONN_PMIC_H

#include <ntddk.h>
#include <prminterface.h>

typedef enum {
    MtkConnPmicStepNone,
    MtkConnPmicStepGetInterface,
    MtkConnPmicStepLockModule,
    MtkConnPmicStepQueryHandler,
    MtkConnPmicStepQueryBroker,
    MtkConnPmicStepAcquireRails,
    MtkConnPmicStepDrainModule
} MTK_CONN_PMIC_STEP;

typedef struct {
    PRM_INTERFACE Interface;
    ULONGLONG Lease;
    BOOLEAN ModuleLocked;
    BOOLEAN Uncertain;
    MTK_CONN_PMIC_STEP LastAcquireStep;
    NTSTATUS LastAcquireFailure;
    NTSTATUS LastAcquireUnlock;
    NTSTATUS LastAcquireLockRaw;
} MTK_CONN_PMIC;

/* A passive-level board owner serializes calls and keeps this zero-initialized
 * context until Release succeeds. Stop CONN and restore its pin and rail
 * state before Release. The firmware lease spans rail ownership; pin the OS
 * module only during a complete job. Unknown completion keeps it pinned.
 * The client preserves STATUS_PRM_INTERFACE_INACCESSIBLE for PnP diagnostics. */
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS MtkConnPmicAcquire(MTK_CONN_PMIC *Pmic);
/* Return a refused initial LockModule to the caller-owned passive retry timer. */
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS MtkConnPmicTryAcquire(MTK_CONN_PMIC *Pmic);
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS MtkConnPmicProbeReady(VOID);
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS MtkConnPmicProbeReady(VOID);
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS MtkConnPmicRelease(MTK_CONN_PMIC *Pmic);
/* One non-waiting release of a known OS pin; no firmware calls or lease changes. */
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS MtkConnPmicDrainModule(MTK_CONN_PMIC *Pmic);

/* MTK_CONN_RAIL_IO PMIC callbacks. Context is the active MTK_CONN_PMIC. */
_IRQL_requires_(PASSIVE_LEVEL)
int MtkConnPmicRead(void *Context, unsigned Address, unsigned *Value);
_IRQL_requires_(PASSIVE_LEVEL)
int MtkConnPmicWrite(void *Context, unsigned Address, unsigned Value);

#endif
