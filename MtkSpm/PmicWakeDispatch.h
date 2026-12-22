/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_PMIC_WAKE_DISPATCH_H
#define MTK_PMIC_WAKE_DISPATCH_H

#include "RtcEventsPrm.h"

typedef struct {
    void *Context;
    uint32_t RouteToken;
    MALI_RESULT (*ServicePowerKeys)(void *Context); /* acknowledges the whole PSC group */
    MALI_RESULT (*SetQuarantine)(void *Context,uint8_t Quarantined);
} MTK_PMIC_WAKE_OPERATIONS;

typedef struct {
    uint32_t AlarmGeneration;
    uint32_t RemainingSummary;
    MALI_RESULT RtcResult; /* RTC service; MaliUnsupported without a route */
    uint8_t SummaryKnown;
    uint8_t Quarantined;
} MTK_PMIC_WAKE_REPORT;

/* One serialized PASSIVE_LEVEL dispatch pass for the GPIO188 owner. A zero
   RouteToken serves the power key alone. An unresolved source leaves the
   parent quarantined; call again from a recovery worker to release it after
   the PMIC summary is quiet. The retained alarm generation must be handled
   even if servicing a peer fails. */
MALI_RESULT MtkSpmDispatchPmicWake(const MTK_PMIC_WAKE_OPERATIONS *Operations,
                                  uint8_t Quarantined, MTK_PMIC_WAKE_REPORT *Report);

#endif
