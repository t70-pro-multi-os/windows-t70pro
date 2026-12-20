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
static MTK_PMIC_BATTERY_TRIP ExpectedTrip, ReplyTrip;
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
    CHECK(memcmp(Handler, &RtcGuid, sizeof(RtcGuid)) == 0 && Reserved == 0);
    if (ExpectedCommand == MtkRtcTadMarkWake) {
        uint32_t Words[8];
        memcpy(Words, Parameter, sizeof(Words));
        CHECK(Words[0] == MTK_RTC_ACPI_BUFFER_SIGNATURE && Words[1] == 32);
        CHECK(Words[2] == 19 && Words[3] == 0);
        CHECK(Words[4] == ExpectedGeneration && !Words[5] && !Words[6] && !Words[7]);
        ++Invokes;
        *Result = EfiResult;
        return InvokeStatus;
    }
    if (ExpectedCommand >= MtkPmicBatteryTripProgram) {
        MTK_PMIC_BATTERY_TRIP_REQUEST *Request = Parameter;
        CHECK(Request->Signature == MTK_RTC_ACPI_BUFFER_SIGNATURE && Request->Length == 32);
        CHECK(Request->Command == ExpectedCommand && !Request->Reserved);
        CHECK(memcmp(&Request->Data, &ExpectedTrip, sizeof(ExpectedTrip)) == 0);
        ++Invokes;
        *Result = EfiResult;
        Request->Data = ReplyTrip;
        if (BadReply) ++Request->Length;
        return InvokeStatus;
    }
    MTK_RTC_EVENT_REQUEST *Request = Parameter;
    CHECK(Request->Signature == MTK_RTC_ACPI_BUFFER_SIGNATURE && Request->Length == 32);
    CHECK(Request->Command == ExpectedCommand && Request->Reserved == 0);
    CHECK(Request->Events.Generation == ExpectedGeneration && !Request->Events.Summary &&
          !Request->Events.RtcStatus && !Request->Events.KeyStatus && !Request->Events.Flags);

    ++Invokes;
    if (InvokeStatus != STATUS_SUCCESS)
        return InvokeStatus; /* prm.sys refused: the handler did not run. */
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

/* A refused call did not run: InvokeStatus holds for Refusals more calls. */
static unsigned Pauses, Refusals;
static NTSTATUS KeDelayExecutionThread(KPROCESSOR_MODE Mode, BOOLEAN Alertable, PLARGE_INTEGER Interval)
{
    CHECK(Mode == KernelMode && !Alertable && Interval->QuadPart == -10000 && Irql == PASSIVE_LEVEL);
    ++Pauses;
    if (Refusals && !--Refusals)
        InvokeStatus = STATUS_SUCCESS;
    return STATUS_SUCCESS;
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

    // Another caller inside the module, or another driver holding its lock
    // (BAT0 pins it for each PMIC job): asked again 1 ms apart, then Busy.
    unsigned Calls = Invokes;
    InvokeStatus = STATUS_PRM_CONCURRENT_OPERATION;
    CHECK(MtkSpmRtcServicePmicAlarm(ExpectedGeneration, &Events) == MaliBusy && memcmp(&Events, &Before, sizeof(Events)) == 0);
    CHECK(Invokes == Calls + 50 && Pauses == 49);
    InvokeStatus = STATUS_PRM_MODULE_ALREADY_LOCKED;
    CHECK(MtkSpmRtcServicePmicAlarm(ExpectedGeneration, &Events) == MaliBusy && Pauses == 98);
    ExpectedCommand = MtkRtcAcpiAcquireEventRoute;
    ExpectedGeneration = 0;
    Refusals = 3;
    Calls = Invokes;
    CHECK(MtkSpmRtcAcquireEventRoute(&Events) == MaliOk && Events.Generation == (MTK_RTC_ROUTE_TOKEN | 1U));
    CHECK(Invokes == Calls + 4 && Pauses == 101 && InvokeStatus == STATUS_SUCCESS);
    Events = Before;
    ExpectedCommand = MtkRtcAcpiServiceRtcEvent;
    ExpectedGeneration = MTK_RTC_ROUTE_TOKEN | 1U;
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
    uint32_t Token = 0;
    MTK_PMIC_BATTERY_TRIP Trip = {0};
    ExpectedCommand = MtkPmicBatteryTripRead;
    EfiResult = UINT64_C(0x8000000000000002);
    CHECK(MtkSpmBatteryTripRead(&Trip) == MaliUnsupported);
    EfiResult = 0;
    CHECK(MtkSpmBatteryTripProgram(NULL, 0, 5) == MaliInvalid);
    CHECK(MtkSpmBatteryTripProgram(&Token, MTK_BATTERY_TRIP_MAX_MAH_TENTH + 1U, 0) == MaliInvalid);
    CHECK(MtkSpmBatteryTripProgram(&Token, 0, 0) == MaliInvalid);
    ExpectedCommand = MtkPmicBatteryTripProgram;
    ExpectedTrip = (MTK_PMIC_BATTERY_TRIP){.Program={0, 900, 1800, 0}};
    ReplyTrip = (MTK_PMIC_BATTERY_TRIP){.Program={27, 900, 1800, 0}};
    CHECK(MtkSpmBatteryTripProgram(&Token, 900, 1800) == MaliOk && Token == 27);

    ExpectedCommand = MtkPmicBatteryTripService;
    ExpectedTrip = (MTK_PMIC_BATTERY_TRIP){0};
    ReplyTrip = (MTK_PMIC_BATTERY_TRIP){.Event={27, 55, MTK_BATTERY_TRIP_LOW, PMIC_PSC_PENDING}};
    CHECK(MtkSpmBatteryTripService(&Trip) == MaliOk && Trip.Event.Generation == 55 &&
          Trip.Event.Token == 27 && Trip.Event.Causes == MTK_BATTERY_TRIP_LOW);
    ReplyTrip.Event.Causes = 4;
    CHECK(MtkSpmBatteryTripService(&Trip) == MaliFault && Trip.Event.Causes == MTK_BATTERY_TRIP_LOW);
    ReplyTrip = (MTK_PMIC_BATTERY_TRIP){.Event={27, 55, MTK_BATTERY_TRIP_LOW, UINT32_MAX}};
    CHECK(MtkSpmBatteryTripService(&Trip) == MaliFault && Trip.Event.Summary == PMIC_PSC_PENDING);

    ExpectedCommand = MtkPmicBatteryTripAcknowledge;
    ExpectedTrip = (MTK_PMIC_BATTERY_TRIP){.Event={27, 55, 0, 0}};
    ReplyTrip = (MTK_PMIC_BATTERY_TRIP){0};
    EfiResult = UINT64_C(0x800000000000000E);
    CHECK(MtkSpmBatteryTripAcknowledge(27, 55) == MaliInvalid);
    EfiResult = 0;
    CHECK(MtkSpmBatteryTripAcknowledge(27, 55) == MaliOk);
    CHECK(MtkSpmBatteryTripAcknowledge(27, 0) == MaliInvalid);
    ExpectedCommand = MtkPmicBatteryTripRelease;
    ExpectedTrip = (MTK_PMIC_BATTERY_TRIP){.Program={.Token=27}};
    CHECK(MtkSpmBatteryTripRelease(27) == MaliOk);
    ExpectedCommand = MtkRtcTadMarkWake;
    ExpectedGeneration = 41;
    unsigned BeforeMark = Invokes;
    CHECK(MtkSpmRtcMarkAlarmWake(0) == MaliInvalid);
    CHECK(MtkSpmRtcMarkAlarmWake(MTK_RTC_ROUTE_TOKEN | 1U) == MaliInvalid);
    Irql = DISPATCH_LEVEL;
    CHECK(MtkSpmRtcMarkAlarmWake(41) == MaliBusy && Invokes == BeforeMark);
    Irql = PASSIVE_LEVEL;
    CHECK(MtkSpmRtcMarkAlarmWake(41) == MaliOk && Invokes == BeforeMark + 1);
    EfiResult = UINT64_C(0x800000000000000E);
    CHECK(MtkSpmRtcMarkAlarmWake(41) == MaliInvalid);
    EfiResult = UINT64_C(0x8000000000000002);
    CHECK(MtkSpmRtcMarkAlarmWake(41) == MaliUnsupported);
    EfiResult = UINT64_C(0x8000000000000003);
    CHECK(MtkSpmRtcMarkAlarmWake(41) == MaliUnsupported);
    printf("Windows RTC and battery trip PRM: %u checks passed (typed frames, errors and retained events)\n", Checks);
    return 0;
}
