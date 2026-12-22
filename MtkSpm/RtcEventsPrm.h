/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_SPM_RTC_EVENTS_PRM_H
#define MTK_SPM_RTC_EVENTS_PRM_H

#include "Result.h"
#include <Library/MtkRtcEventWire.h>

/* One bounded firmware request per call at PASSIVE_LEVEL. Results are copied
   on success only. Service acknowledges the RTC source and reports any
   remaining PMIC causes; the existing key IRQ owner drains PSC. */
MALI_RESULT MtkSpmRtcReadPmicEvents(MTK_RTC_PMIC_EVENTS *Events);
MALI_RESULT MtkSpmRtcServicePmicAlarm(uint32_t RouteToken, MTK_RTC_PMIC_EVENTS *Events);
MALI_RESULT MtkSpmRtcClearPmicAlarm(uint32_t Generation, MTK_RTC_PMIC_EVENTS *Events);
/* Associate a possible S0 wake with this exact retained alarm generation. */
MALI_RESULT MtkSpmRtcMarkAlarmWake(uint32_t Generation);
/* Use after claiming GPIO188. Keep the token until the enable bit is restored. */
MALI_RESULT MtkSpmRtcAcquireEventRoute(MTK_RTC_PMIC_EVENTS *Events);
MALI_RESULT MtkSpmRtcReleaseEventRoute(uint32_t Token, MTK_RTC_PMIC_EVENTS *Events);

/* BAT1 trip bounds are relative to the latched hardware coulomb counter in
   tenths of a mAh. The caller retains the returned token until release. */
MALI_RESULT MtkSpmBatteryTripProgram(uint32_t *Token,uint32_t LowMahTenth,uint32_t HighMahTenth);
MALI_RESULT MtkSpmBatteryTripRelease(uint32_t Token);
MALI_RESULT MtkSpmBatteryTripRead(MTK_PMIC_BATTERY_TRIP *Trip);
MALI_RESULT MtkSpmBatteryTripService(MTK_PMIC_BATTERY_TRIP *Trip);
MALI_RESULT MtkSpmBatteryTripAcknowledge(uint32_t Token,uint32_t Generation);

#endif
