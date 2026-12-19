// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_PMIC_LEASE_H
#define MTK_PMIC_LEASE_H

#include <ntddk.h>
#include <prminterface.h>

/* The one Windows client of the firmware PMIC broker's register leases
 * (PRM handler MTK_PMIC_PRM_HANDLER_GUID, request ABI in
 * Silicon/MediaTek/MediaTekPkg/Include/Library/MtkPmicBroker.h). MtkConn
 * holds the CONN rail lease, MtkAudio the capture, headphone or duplex codec
 * lease. Each job is Begin, Step until Done, then Ack. */

typedef enum {
    MtkPmicLeaseConnRails = 1,
    MtkPmicLeaseAudioCapture,
    MtkPmicLeaseAudioHeadphone,
    MtkPmicLeaseAudioDuplex
} MTK_PMIC_LEASE_KIND;

/* Where the last Acquire stopped. The values are recorded in MtkConn's
 * registry diagnostics (MtkConnPmicStage); keep them stable. */
typedef enum {
    MtkPmicLeaseStepNone,
    MtkPmicLeaseStepGetInterface,
    MtkPmicLeaseStepLockModule,
    MtkPmicLeaseStepQueryHandler,
    MtkPmicLeaseStepQueryBroker,
    MtkPmicLeaseStepAcquire,
    MtkPmicLeaseStepDrainModule
} MTK_PMIC_LEASE_STEP;

/* Acquire options.
 * TRY: do not wait for the module lock and return broker Busy at once.
 *   An accepted broker job still finishes before the pin is handed back.
 * DEFER_BEFORE_LOCK: return STATUS_PRM_INTERFACE_INACCESSIBLE only when no
 *   module lock was taken (ExGetPrmInterface or the first LockModule).
 *   After that it becomes STATUS_DEVICE_NOT_READY, a hard failure. */
#define MTK_PMIC_LEASE_TRY 0x1U
#define MTK_PMIC_LEASE_DEFER_BEFORE_LOCK 0x2U

typedef struct {
    PRM_INTERFACE Interface;
    ULONGLONG Lease;
    MTK_PMIC_LEASE_KIND Kind;
    BOOLEAN ModuleLocked;
    /* A job was accepted but its outcome is not known yet. Cleared when the
     * next call settles it (Outstanding); it never keeps the module locked. */
    BOOLEAN Uncertain;
    MTK_PMIC_LEASE_STEP LastAcquireStep;
    NTSTATUS LastAcquireFailure;
    NTSTATUS LastAcquireUnlock;
    NTSTATUS LastAcquireLockRaw;
    /* The accepted job not yet acknowledged, 0 if none. Every call settles
     * it first, through the broker's record of it, before a new job. */
    ULONGLONG Outstanding;
    MTK_PMIC_LEASE_KIND OutstandingKind;
    USHORT OutstandingOperation;
} MTK_PMIC_LEASE;

/* All calls run at PASSIVE_LEVEL, serialized by one owner that keeps this
 * zero-initialized context until Release succeeds. The firmware lease spans
 * the owner's use; the OS module is pinned only across each complete job,
 * so BAT0, UFS and the other lease owners share the module between jobs.
 * A job that cannot finish in its budget is settled by the next call; an
 * unlock that did not complete is finished by the next call. Once a job was
 * accepted, PRM refusing a later call of that job is STATUS_IO_DEVICE_ERROR,
 * never the early-boot STATUS_PRM_INTERFACE_INACCESSIBLE. */
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS MtkPmicLeaseProbeReady(VOID);
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS MtkPmicLeaseAcquire(MTK_PMIC_LEASE *Pmic, MTK_PMIC_LEASE_KIND Kind, ULONG Flags);
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS MtkPmicLeaseRelease(MTK_PMIC_LEASE *Pmic);
/* One non-waiting unlock of a known OS pin; no firmware calls or lease changes. */
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS MtkPmicLeaseDrainModule(MTK_PMIC_LEASE *Pmic);
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS MtkPmicLeaseRead(MTK_PMIC_LEASE *Pmic, ULONG Address, ULONG *Value);
/* Write Data under Mask (both 16-bit, Data within Mask). The CONN rail
 * lease writes whole registers (Mask 0xFFFF) and the broker owns the field
 * rules; an audio lease updates the masked field and checks the read back. */
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS MtkPmicLeaseWrite(MTK_PMIC_LEASE *Pmic, ULONG Address, ULONG Mask, ULONG Data);

#endif
