/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_MDM_BATTERY_H
#define MTK_MDM_BATTERY_H
#include <ntddk.h>
#include <stdint.h>

/* Battery voltage for the modem's MD_GET_BATTERY_INFO; 0 without a reading, as
 * battery_get_bat_voltage (port_sysmsg.c) returns. PASSIVE_LEVEL. */
uint32_t MdmBatteryMilliVolts(void);
#endif
