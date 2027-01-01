// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_CONN_FIRMWARE_H
#define MTK_CONN_FIRMWARE_H

#include <ntddk.h>
#include <Library/MtkConnRom.h>
#include "WlanFirmware.h"

typedef struct {
    MTK_CONN_ROM_SET Images[2];
} MTK_CONN_FIRMWARE;

/* The caller supplies zeroed storage and serializes calls. Images stay valid
 * until freed. MtkConnStart checks the selected stock images before use. */
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS MtkConnLoadFirmware(PDRIVER_OBJECT Driver, MTK_CONN_FIRMWARE *Firmware);

/* Called by the D0 owner with the current reserved EMI mapping, before it
 * admits radio clients. Load only the runtime image for the probed A-die. */
typedef struct {
    MTK_CONN_ROM_IMAGE Image;
    MTK_WLAN_RAM_PLAN Plan;
    ULONG Adie;
} MTK_CONN_WLAN_FIRMWARE;

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS MtkConnStageWlanEmi(PDRIVER_OBJECT Driver, ULONG Adie, PUCHAR Emi, SIZE_T EmiBytes,
                            MTK_CONN_WLAN_FIRMWARE *Firmware);
VOID MtkConnFreeWlanFirmware(MTK_CONN_WLAN_FIRMWARE *Firmware);

_IRQL_requires_(PASSIVE_LEVEL)
VOID MtkConnFreeFirmware(MTK_CONN_FIRMWARE *Firmware);

#endif
