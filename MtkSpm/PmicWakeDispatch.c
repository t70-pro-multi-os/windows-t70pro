/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "PmicWakeDispatch.h"
#include <stddef.h>

MALI_RESULT MtkSpmDispatchPmicWake(const MTK_PMIC_WAKE_OPERATIONS *Operations,
                                  uint8_t Quarantined, MTK_PMIC_WAKE_REPORT *Report)
{
    MTK_RTC_PMIC_EVENTS Events;
    MALI_RESULT Status;

    if (Operations == NULL || Report == NULL || Operations->ServicePowerKeys == NULL ||
        Operations->SetQuarantine == NULL ||
        (Operations->RouteToken && !(Operations->RouteToken & MTK_RTC_ROUTE_TOKEN)) || Quarantined > 1)
        return MaliInvalid;

    Status = Operations->RouteToken ? MtkSpmRtcServicePmicAlarm(Operations->RouteToken, &Events) :
             MaliUnsupported;
    *Report = (MTK_PMIC_WAKE_REPORT){ .RtcResult = Status, .Quarantined = Quarantined };
    /* mt6358-irq.c runs the handler of every pending group. A failed RTC
       handler leaves its own status set and does not stop the power key. */
    if (Status != MaliOk)
        Status = MtkSpmRtcReadPmicEvents(&Events);
    if (Status == MaliOk) {
        Report->AlarmGeneration = Events.Generation;
        if (Events.Summary & PMIC_PSC_PENDING) {
            Status = Operations->ServicePowerKeys(Operations->Context);
            if (Status == MaliOk)
                Status = MtkSpmRtcReadPmicEvents(&Events);
        }
    }

    if (Status == MaliOk) {
        Report->SummaryKnown = 1;
        Report->RemainingSummary = Events.Summary;
        Report->AlarmGeneration = Events.Generation;
        if (Report->RemainingSummary)
            Status = MaliBusy;
    }

    // A level interrupt may be asserted when execution returns to GpioClx.
    // Leave it quarantined if a cause is unserviced or its state is unknown.
    uint8_t NeedQuarantine = Status != MaliOk;
    if (NeedQuarantine != Report->Quarantined) {
        MALI_RESULT Gate = Operations->SetQuarantine(Operations->Context, NeedQuarantine);
        if (Gate != MaliOk)
            return Gate;
        Report->Quarantined = NeedQuarantine;
    }
    return Status;
}
