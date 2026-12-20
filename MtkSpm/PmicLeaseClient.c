/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "PmicInterface.h"

/* The caller owns the lease context throughout each synchronous provider
 * call. Firmware tokens and incomplete-job state remain in that context. */
static NTSTATUS LeaseCall(MTK_PMIC_REQUEST *Request)
{
    MALI_RESULT Result = MtkPmicCall(Request);
    if (Result == MaliOk) return Request->Status;
    if (Result == MaliInvalid) return STATUS_INVALID_PARAMETER;
    if (Result == MaliBusy) return STATUS_DEVICE_BUSY;
    if (Result == MaliOffline) {
        MTK_PMIC_LEASE *Lease = Request->Operation == MtkPmicLeaseProbe ? NULL : Request->Data.Lease.Lease;
        return Lease && (Lease->Lease || Lease->Outstanding || Lease->ModuleLocked || Lease->Uncertain) ?
            STATUS_DEVICE_NOT_READY : STATUS_PRM_INTERFACE_INACCESSIBLE;
    }
    return STATUS_IO_DEVICE_ERROR;
}

NTSTATUS MtkPmicLeaseProbeReady(VOID)
{
    MTK_PMIC_REQUEST Request = {.Operation = MtkPmicLeaseProbe};
    return LeaseCall(&Request);
}

NTSTATUS MtkPmicLeaseAcquire(MTK_PMIC_LEASE *Pmic, MTK_PMIC_LEASE_KIND Kind, ULONG Flags)
{
    if (!Pmic || Kind < MtkPmicLeaseConnRails || Kind > MtkPmicLeaseAudioDuplex ||
        (Flags & ~(MTK_PMIC_LEASE_TRY | MTK_PMIC_LEASE_DEFER_BEFORE_LOCK)) ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) return STATUS_INVALID_PARAMETER;
    Pmic->LastAcquireStep = MtkPmicLeaseStepNone;
    Pmic->LastAcquireFailure = Pmic->LastAcquireUnlock = Pmic->LastAcquireLockRaw = STATUS_SUCCESS;
    if (Pmic->Lease) return STATUS_DEVICE_BUSY;
    MTK_PMIC_REQUEST Request = {
        .Operation = MtkPmicLeaseAcquireOp, .Data.Lease = {.Lease = Pmic, .Kind = Kind, .Flags = Flags}
    };
    NTSTATUS Status = LeaseCall(&Request);
    if (Status == STATUS_PRM_INTERFACE_INACCESSIBLE && Pmic->LastAcquireStep == MtkPmicLeaseStepNone) {
        Pmic->LastAcquireStep = MtkPmicLeaseStepGetInterface;
        Pmic->LastAcquireFailure = Status;
    }
    return Status;
}

NTSTATUS MtkPmicLeaseRelease(MTK_PMIC_LEASE *Pmic)
{
    if (!Pmic || KeGetCurrentIrql() != PASSIVE_LEVEL) return STATUS_INVALID_PARAMETER;
    if (!Pmic->Lease && !Pmic->Outstanding && !Pmic->ModuleLocked) return STATUS_SUCCESS;
    MTK_PMIC_REQUEST Request = {.Operation = MtkPmicLeaseReleaseOp, .Data.Lease = {.Lease = Pmic}};
    return LeaseCall(&Request);
}

NTSTATUS MtkPmicLeaseDrainModule(MTK_PMIC_LEASE *Pmic)
{
    if (!Pmic || KeGetCurrentIrql() != PASSIVE_LEVEL) return STATUS_INVALID_PARAMETER;
    if (!Pmic->ModuleLocked) return STATUS_SUCCESS;
    MTK_PMIC_REQUEST Request = {.Operation = MtkPmicLeaseDrainOp, .Data.Lease = {.Lease = Pmic}};
    return LeaseCall(&Request);
}

NTSTATUS MtkPmicLeaseRead(MTK_PMIC_LEASE *Pmic, ULONG Address, ULONG *Value)
{
    if (!Pmic || !Value || Address > MAXUSHORT || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    if (!Pmic->Lease) return STATUS_DEVICE_NOT_READY;
    MTK_PMIC_REQUEST Request = {
        .Operation = MtkPmicLeaseReadOp, .Data.Lease = {.Lease = Pmic, .Address = Address, .ReadValue = Value}
    };
    return LeaseCall(&Request);
}

NTSTATUS MtkPmicLeaseWrite(MTK_PMIC_LEASE *Pmic, ULONG Address, ULONG Mask, ULONG Data)
{
    if (!Pmic || Address > MAXUSHORT || !Mask || Mask > MAXUSHORT || (Data & ~Mask) ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) return STATUS_INVALID_PARAMETER;
    if (!Pmic->Lease) return STATUS_DEVICE_NOT_READY;
    MTK_PMIC_REQUEST Request = {
        .Operation = MtkPmicLeaseWriteOp,
        .Data.Lease = {.Lease = Pmic, .Address = Address, .Mask = Mask, .Value = Data}
    };
    return LeaseCall(&Request);
}
