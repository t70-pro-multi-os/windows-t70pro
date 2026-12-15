/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_BATTERY_PMIC_TRIP_INTERFACE_H
#define MTK_BATTERY_PMIC_TRIP_INTERFACE_H

#include <wdm.h>

/* Kernel query interface between the board's GPIO188 owner and BAT0. */
static const GUID GUID_DEVINTERFACE_MTK_BATTERY_PMIC_TRIP =
    {0x90e83a0e, 0xa0ee, 0x4f73, {0x8c, 0xf2, 0x69, 0xee, 0xfe, 0x5e, 0x2b, 0xfc}};
static const GUID GUID_MTK_BATTERY_PMIC_TRIP_INTERFACE_V1 =
    {0x1586db72, 0x9601, 0x40ed, {0x8e, 0xaf, 0x02, 0xc6, 0x26, 0x62, 0x25, 0xbc}};

typedef struct {
    INTERFACE Header;
    /* PASSIVE_LEVEL, outside the owner's interrupt lock. FALSE releases
       BAT0's comparator lease before the owner disconnects. */
    NTSTATUS (NTAPI *SetReady)(PVOID Context,BOOLEAN Ready);
    /* PASSIVE_LEVEL. Accept the event for a fresh gauge sample, including
       while BAT0 is leaving or returning to D0. No class callback here. */
    NTSTATUS (NTAPI *NotifyTrip)(PVOID Context,ULONG Causes);
} MTK_BATTERY_PMIC_TRIP_INTERFACE;

#endif
