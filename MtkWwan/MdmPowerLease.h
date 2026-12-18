/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_MDM_POWER_LEASE_H
#define MTK_MDM_POWER_LEASE_H
#include "../MtkSpm/MdPowerInterface.h"

/* Provider methods are synchronous. Informational/pending status has not
 * proved ownership changed; fail closed and retain the existing token. */
static inline NTSTATUS MdmLeaseAcquire(const MTK_MD_POWER_INTERFACE *Power, PULONGLONG Token)
{
    ULONGLONG Found = 0;
    if (*Token)
        return STATUS_DEVICE_BUSY;
    if (!Power->Acquire || !Power->Release)
        return STATUS_DEVICE_NOT_READY;
    NTSTATUS Status = Power->Acquire(Power->Header.Context, &Found);
    if (Status != STATUS_SUCCESS)
        return NT_SUCCESS(Status) ? STATUS_UNSUCCESSFUL : Status;
    if (!Found)
        return STATUS_DEVICE_DATA_ERROR;
    *Token = Found;
    return STATUS_SUCCESS;
}

static inline NTSTATUS MdmLeaseRelease(const MTK_MD_POWER_INTERFACE *Power, PULONGLONG Token)
{
    if (!*Token)
        return STATUS_SUCCESS;
    if (!Power->Release)
        return STATUS_DEVICE_NOT_READY;
    NTSTATUS Status = Power->Release(Power->Header.Context, *Token);
    if (Status == STATUS_SUCCESS) {
        *Token = 0;
        return STATUS_SUCCESS;
    }
    return NT_SUCCESS(Status) ? STATUS_UNSUCCESSFUL : Status;
}
#endif
