/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <stdio.h>
#include <stdlib.h>
#include "PmicPrmHostShim.h"
#include "RtcEventsPrm.h"

static unsigned Checks, Queries, Invokes;
static KIRQL Irql;
static BOOLEAN Found = TRUE;
static BOOLEAN BadReply;
static NTSTATUS InvokeStatus;
static ULONG64 EfiResult;
static uint32_t ExpectedCommand, ExpectedGeneration;
static const GUID RtcGuid = MTK_RTC_ACPI_PRM_HANDLER_GUID;

#define CHECK(Expr) do { ++Checks; if (!(Expr)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #Expr); abort(); } } while (0)

static KIRQL KeGetCurrentIrql(void)
{
    return Irql;
}

static NTSTATUS QueryHandler(LPGUID Handler, PBOOLEAN IsFound)
{
    CHECK(memcmp(Handler, &RtcGuid, sizeof(RtcGuid)) == 0);
    ++Queries;
    *IsFound = Found;
    return STATUS_SUCCESS;
}

static NTSTATUS InvokeHandler(LPGUID Handler, PVOID Parameter, ULONG Reserved, PULONG64 Result)
{
    MTK_RTC_EVENT_REQUEST *Request = Parameter;
    CHECK(memcmp(Handler, &RtcGuid, sizeof(RtcGuid)) == 0 && Reserved == 0);
    CHECK(Request->Signature == MTK_RTC_ACPI_BUFFER_SIGNATURE && Request->Length == 32);
    CHECK(Request->Command == ExpectedCommand && Request->Reserved == 0);
    CHECK(Request->Events.Generation == ExpectedGeneration && !Request->Events.Summary &&
          !Request->Events.RtcStatus && !Request->Events.KeyStatus && !Request->Events.Flags);

    ++Invokes;
    *Result = EfiResult;
    if (BadReply)
        ++Request->Length;
    Request->Events = (MTK_RTC_PMIC_EVENTS){PMIC_PSC_PENDING, 0, 5,
        Request->Command == MtkRtcAcpiServiceRtcEvent ?
        MTK_RTC_EVENT_PENDING | MTK_RTC_EVENT_SERVICED : 0,
        Request->Command == MtkRtcAcpiServiceRtcEvent ? 41 : 0};
    if (Request->Command == MtkRtcAcpiAcquireEventRoute)
        Request->Events = (MTK_RTC_PMIC_EVENTS){.Generation = MTK_RTC_ROUTE_TOKEN | 1U};
    if (Request->Command == MtkRtcAcpiReleaseEventRoute)
        Request->Events = (MTK_RTC_PMIC_EVENTS){.Generation = ExpectedGeneration};
    return InvokeStatus;
}

static NTSTATUS ExGetPrmInterface(ULONG Version, PPRM_INTERFACE Interface)
{
    CHECK(Version == PRM_INTERFACE_V1);
    Interface->QueryHandler = QueryHandler;
    Interface->InvokeHandler = InvokeHandler;
    return STATUS_SUCCESS;
}

#define MTK_PMIC_PRM_HOST_TEST
#include "RtcEventsPrm.c"

int main(void)
{
    MTK_RTC_PMIC_EVENTS Events = {0};
    MTK_RTC_PMIC_EVENTS Before;

    CHECK(MtkSpmRtcReadPmicEvents(NULL) == MaliInvalid && Invokes == 0);
    CHECK(MtkSpmRtcClearPmicAlarm(0, &Events) == MaliInvalid && Invokes == 0);
    Irql = DISPATCH_LEVEL;
    CHECK(MtkSpmRtcReadPmicEvents(&Events) == MaliBusy && Invokes == 0 && Queries == 0);
    Irql = PASSIVE_LEVEL;
    Found = FALSE;
    CHECK(MtkSpmRtcReadPmicEvents(&Events) == MaliUnsupported && Invokes == 0 && Queries == 1);
    Found = TRUE;

    ExpectedCommand = MtkRtcAcpiReadPmicEvents;
    CHECK(MtkSpmRtcReadPmicEvents(&Events) == MaliOk && Invokes == 1);
    CHECK(Events.Summary == PMIC_PSC_PENDING && Events.KeyStatus == 5 && Events.Flags == 0);

    ExpectedCommand = MtkRtcAcpiServiceRtcEvent;
    ExpectedGeneration = MTK_RTC_ROUTE_TOKEN | 1U;
    CHECK(MtkSpmRtcServicePmicAlarm(0, &Events) == MaliInvalid);
    CHECK(MtkSpmRtcServicePmicAlarm(ExpectedGeneration, &Events) == MaliOk);
    CHECK(Events.Summary == PMIC_PSC_PENDING && Events.KeyStatus == 5 && Events.Generation == 41);
    CHECK(Events.Flags == (MTK_RTC_EVENT_PENDING | MTK_RTC_EVENT_SERVICED));
    Before = Events;

    InvokeStatus = STATUS_PRM_CONCURRENT_OPERATION;
    CHECK(MtkSpmRtcServicePmicAlarm(ExpectedGeneration, &Events) == MaliBusy && memcmp(&Events, &Before, sizeof(Events)) == 0);
    InvokeStatus = STATUS_SUCCESS;
    BadReply = TRUE;
    CHECK(MtkSpmRtcServicePmicAlarm(ExpectedGeneration, &Events) == MaliFault && memcmp(&Events, &Before, sizeof(Events)) == 0);
    BadReply = FALSE;

    ExpectedCommand = MtkRtcAcpiClearEvent;
    ExpectedGeneration = 40;
    EfiResult = UINT64_C(0x800000000000000E);
    CHECK(MtkSpmRtcClearPmicAlarm(40, &Events) == MaliInvalid && memcmp(&Events, &Before, sizeof(Events)) == 0);
    ExpectedGeneration = 41;
    EfiResult = 0;
    CHECK(MtkSpmRtcClearPmicAlarm(41, &Events) == MaliOk);
    CHECK(!Events.Generation && !Events.Flags && Events.KeyStatus == 5);

    ExpectedCommand = MtkRtcAcpiAcquireEventRoute;
    ExpectedGeneration = 0;
    CHECK(MtkSpmRtcAcquireEventRoute(&Events) == MaliOk && Events.Generation == (MTK_RTC_ROUTE_TOKEN | 1U));
    CHECK(MtkSpmRtcReleaseEventRoute(1, &Events) == MaliInvalid);
    ExpectedCommand = MtkRtcAcpiReleaseEventRoute;
    ExpectedGeneration = Events.Generation;
    CHECK(MtkSpmRtcReleaseEventRoute(ExpectedGeneration, &Events) == MaliOk);
    CHECK(Events.Generation == ExpectedGeneration && !Events.Flags);
    printf("Windows RTC PRM: %u checks passed (passive entry, exact request, errors and retained event)\n", Checks);
    return 0;
}
