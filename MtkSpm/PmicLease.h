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
 * TRY: return a broker Busy at once instead of polling. The provider still
 *   serializes the call and waits for the module lock (PrmSession.c).
 * DEFER_BEFORE_LOCK: return STATUS_PRM_INTERFACE_INACCESSIBLE only when the
 *   module was not locked. After that it becomes STATUS_DEVICE_NOT_READY, a
 *   hard failure. */
#define MTK_PMIC_LEASE_TRY 0x1U
#define MTK_PMIC_LEASE_DEFER_BEFORE_LOCK 0x2U

typedef struct {
    PRM_INTERFACE Interface;
    ULONGLONG Lease;
    MTK_PMIC_LEASE_KIND Kind;
    BOOLEAN ModuleLocked; /* always FALSE; kept for the shared layout */
    /* A job was accepted but its outcome is not known yet. Cleared when the
     * next call settles it (Outstanding). */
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
 * the owner's use; the provider locks the module only across each complete
 * job, so BAT0, UFS and the other lease owners share it between jobs. A job
 * that cannot finish in its budget is settled by the next call. Once a job
 * was accepted, PRM refusing a later call of that job is
 * STATUS_IO_DEVICE_ERROR, never the early-boot
 * STATUS_PRM_INTERFACE_INACCESSIBLE. */
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS MtkPmicLeaseProbeReady(VOID);
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS MtkPmicLeaseAcquire(MTK_PMIC_LEASE *Pmic, MTK_PMIC_LEASE_KIND Kind, ULONG Flags);
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS MtkPmicLeaseRelease(MTK_PMIC_LEASE *Pmic);
/* Nothing to do: the provider ends every module lock itself. */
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
