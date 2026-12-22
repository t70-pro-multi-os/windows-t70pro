/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <stdio.h>
#include <stdlib.h>
#include "PmicWakeDispatch.c"

static unsigned Checks, RtcCalls, ReadCalls, KeyCalls, GateCalls;
static MALI_RESULT RtcResult, ReadResult, KeysResult, GateResult;
static MTK_RTC_PMIC_EVENTS Rtc, Readback;
static uint8_t GateValue;
static int Context;

#define CHECK(Expr) do { ++Checks; if (!(Expr)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #Expr); abort(); } } while (0)

MALI_RESULT MtkSpmRtcServicePmicAlarm(uint32_t RouteToken, MTK_RTC_PMIC_EVENTS *Events)
{
    CHECK(RouteToken == (MTK_RTC_ROUTE_TOKEN | 1U));
    ++RtcCalls;
    if (RtcResult == MaliOk) *Events = Rtc;
    return RtcResult;
}

MALI_RESULT MtkSpmRtcReadPmicEvents(MTK_RTC_PMIC_EVENTS *Events)
{
    ++ReadCalls;
    if (ReadResult == MaliOk) *Events = Readback;
    return ReadResult;
}

static MALI_RESULT ServiceKeys(void *Argument)
{
    CHECK(Argument == &Context);
    ++KeyCalls;
    return KeysResult;
}

static MALI_RESULT Gate(void *Argument, uint8_t Requested)
{
    CHECK(Argument == &Context && Requested <= 1);
    ++GateCalls;
    GateValue = Requested;
    return GateResult;
}

static void Reset(void)
{
    RtcCalls = ReadCalls = KeyCalls = GateCalls = 0;
    RtcResult = ReadResult = KeysResult = GateResult = MaliOk;
    Rtc = (MTK_RTC_PMIC_EVENTS){0};
    Readback = (MTK_RTC_PMIC_EVENTS){0};
    GateValue = 0;
}

int main(void)
{
    const MTK_PMIC_WAKE_OPERATIONS Ops = { &Context, MTK_RTC_ROUTE_TOKEN | 1U, ServiceKeys, Gate };
    MTK_PMIC_WAKE_REPORT Report;

    Reset();
    Rtc = (MTK_RTC_PMIC_EVENTS){PMIC_PSC_PENDING, 0, 5, MTK_RTC_EVENT_SERVICED | MTK_RTC_EVENT_PENDING, 42};
    Readback = (MTK_RTC_PMIC_EVENTS){0, 0, 0, MTK_RTC_EVENT_PENDING, 42};
    CHECK(MtkSpmDispatchPmicWake(&Ops, 0, &Report) == MaliOk);
    CHECK(RtcCalls == 1 && KeyCalls == 1 && ReadCalls == 1 && GateCalls == 0);
    CHECK(Report.AlarmGeneration == 42 && !Report.RemainingSummary && Report.SummaryKnown && !Report.Quarantined);

    Reset();
    Rtc.Summary = 0x10;
    Rtc.Generation = 43;
    CHECK(MtkSpmDispatchPmicWake(&Ops, 0, &Report) == MaliBusy);
    CHECK(!KeyCalls && !ReadCalls && GateCalls == 1 && GateValue == 1);
    CHECK(Report.AlarmGeneration == 43 && Report.SummaryKnown && Report.Quarantined);
    Rtc.Summary = 0;
    CHECK(MtkSpmDispatchPmicWake(&Ops, 1, &Report) == MaliOk);
    CHECK(GateCalls == 2 && GateValue == 0 && !Report.Quarantined);

    Reset();
    Rtc.Summary = PMIC_PSC_PENDING;
    Rtc.KeyStatus = 0x40;  // A PSC source without a handler: its group is still acknowledged.
    CHECK(MtkSpmDispatchPmicWake(&Ops, 0, &Report) == MaliOk);
    CHECK(KeyCalls == 1 && ReadCalls == 1 && !GateCalls && !Report.Quarantined);

    Reset();
    Rtc.Summary = PMIC_PSC_PENDING;
    Rtc.KeyStatus = 1;
    Rtc.Generation = 44;
    KeysResult = MaliBusy;
    CHECK(MtkSpmDispatchPmicWake(&Ops, 0, &Report) == MaliBusy);
    CHECK(KeyCalls == 1 && !ReadCalls && GateCalls == 1 && Report.Quarantined);
    CHECK(Report.AlarmGeneration == 44 && !Report.SummaryKnown);

    Reset();
    Rtc.Summary = PMIC_PSC_PENDING;
    Rtc.KeyStatus = 4;
    Readback.Summary = PMIC_SCK_PENDING;  // New RTC event during the key service.
    CHECK(MtkSpmDispatchPmicWake(&Ops, 0, &Report) == MaliBusy);
    CHECK(KeyCalls == 1 && ReadCalls == 1 && Report.Quarantined);
    CHECK(Report.RemainingSummary == PMIC_SCK_PENDING && Report.SummaryKnown);

    Reset();
    RtcResult = ReadResult = MaliOffline;
    GateResult = MaliFault;
    CHECK(MtkSpmDispatchPmicWake(&Ops, 0, &Report) == MaliFault);
    CHECK(GateCalls == 1 && !Report.Quarantined && !Report.SummaryKnown);
    CHECK(MtkSpmDispatchPmicWake(&Ops, 1, &Report) == MaliOffline);
    CHECK(GateCalls == 1 && Report.Quarantined && Report.RtcResult == MaliOffline);

    // Without a route, or with a refused service, the power key still goes on.
    for (unsigned Route = 0; Route < 2; ++Route) {
        const MTK_PMIC_WAKE_OPERATIONS Keyed = { &Context, Route ? Ops.RouteToken : 0, ServiceKeys, Gate };
        Reset();
        RtcResult = MaliFault;
        Readback.Summary = PMIC_PSC_PENDING;
        Readback.KeyStatus = 5;
        KeysResult = MaliBusy;
        CHECK(MtkSpmDispatchPmicWake(&Keyed, 0, &Report) == MaliBusy);
        CHECK(RtcCalls == Route && ReadCalls == 1 && KeyCalls == 1 && Report.Quarantined);
        CHECK(Report.RtcResult == (Route ? MaliFault : MaliUnsupported));
        Readback.Summary = Readback.KeyStatus = 0;
        CHECK(MtkSpmDispatchPmicWake(&Keyed, 1, &Report) == MaliOk);
        CHECK(!Report.Quarantined && Report.SummaryKnown && KeyCalls == 1);
        // The RTC cause nobody cleared keeps the line held.
        Readback.Summary = PMIC_SCK_PENDING;
        CHECK(MtkSpmDispatchPmicWake(&Keyed, 0, &Report) == MaliBusy);
        CHECK(Report.Quarantined && Report.RemainingSummary == PMIC_SCK_PENDING);
    }

    CHECK(MtkSpmDispatchPmicWake(NULL, 0, &Report) == MaliInvalid);
    {
        const MTK_PMIC_WAKE_OPERATIONS Untagged = { &Context, 1, ServiceKeys, Gate };
        CHECK(MtkSpmDispatchPmicWake(&Untagged, 0, &Report) == MaliInvalid);
    }
    CHECK(MtkSpmDispatchPmicWake(&Ops, 2, &Report) == MaliInvalid);
    printf("Windows PMIC wake dispatch: %u checks passed (RTC/key separation, failed-source quarantine and recovery)\n",Checks);
    return 0;
}
