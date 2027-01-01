/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_PMIC_WDF_CLIENT_H
#define MTK_PMIC_WDF_CLIENT_H
#include "PmicClientLifetime.h"

static NTSTATUS PmicClientIoInit(WDFDEVICE Device)
{
    MtkPmicClientAttach(WdfDriverWdmGetDriverObject(WdfDeviceGetDriver(Device)));
    return STATUS_SUCCESS;
}

static VOID PmicClientIoCleanup(WDFDEVICE Device)
{
    UNREFERENCED_PARAMETER(Device);
    MtkPmicClientDetach();
}
#endif
