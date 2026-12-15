/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_SPM_RTC_EVENTS_PRM_H
#define MTK_SPM_RTC_EVENTS_PRM_H

#include "Result.h"
#include <Library/MtkRtcEventWire.h>

/* One bounded PRM invocation per call at PASSIVE_LEVEL. Results are copied
   on success only. Service acknowledges the RTC source and reports any
   remaining PMIC causes; the existing key IRQ owner drains PSC. */
MALI_RESULT MtkSpmRtcReadPmicEvents(MTK_RTC_PMIC_EVENTS *Events);
MALI_RESULT MtkSpmRtcServicePmicAlarm(uint32_t RouteToken, MTK_RTC_PMIC_EVENTS *Events);
MALI_RESULT MtkSpmRtcClearPmicAlarm(uint32_t Generation, MTK_RTC_PMIC_EVENTS *Events);
/* Use after claiming GPIO188. Keep the token until the enable bit is restored. */
MALI_RESULT MtkSpmRtcAcquireEventRoute(MTK_RTC_PMIC_EVENTS *Events);
MALI_RESULT MtkSpmRtcReleaseEventRoute(uint32_t Token, MTK_RTC_PMIC_EVENTS *Events);

#endif
