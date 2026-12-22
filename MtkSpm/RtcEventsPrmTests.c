/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <stdio.h>
#include <stdlib.h>
#include "PmicPrmHostShim.h"
#include "RtcEventsPrm.h"

static unsigned Checks, Queries, Invokes;
static BOOLEAN Found = TRUE;
static BOOLEAN BadReply;
static NTSTATUS QueryStatus, InvokeStatus;
static ULONG64 EfiResult;
static uint32_t ExpectedCommand, ExpectedGeneration;
static MTK_PMIC_BATTERY_TRIP ExpectedTrip, ReplyTrip;
static uint32_t UnknownTripToken; /* sent once by a client older than the firmware */
static const GUID RtcGuid = MTK_RTC_ACPI_PRM_HANDLER_GUID;

#define CHECK(Expr) do { ++Checks; if (!(Expr)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #Expr); abort(); } } while (0)

static NTSTATUS QueryHandler(LPGUID Handler, PBOOLEAN IsFound)
{
    CHECK(memcmp(Handler, &RtcGuid, sizeof(RtcGuid)) == 0);
    ++Queries;
    if (QueryStatus != STATUS_SUCCESS)
        return QueryStatus;
    *IsFound = Found;
    return STATUS_SUCCESS;
}

/* The finished request, as firmware without steps runs it in one call. */
static ULONG64 RunRequest(PVOID Parameter)
{
    if (ExpectedCommand == MtkRtcTadMarkWake) {
        uint32_t Words[8];
        memcpy(Words, Parameter, sizeof(Words));
        CHECK(Words[0] == MTK_RTC_ACPI_BUFFER_SIGNATURE && Words[1] == 32);
        CHECK(Words[2] == 19 && Words[3] == 0);
        CHECK(Words[4] == ExpectedGeneration && !Words[5] && !Words[6] && !Words[7]);
        ++Invokes;
        return EfiResult;
    }
    if (ExpectedCommand >= MtkPmicBatteryTripProgram) {
        MTK_PMIC_BATTERY_TRIP_REQUEST *Request = Parameter;
        CHECK(Request->Signature == MTK_RTC_ACPI_BUFFER_SIGNATURE && Request->Length == 32);
        CHECK(Request->Command == ExpectedCommand && !Request->Reserved);
        ++Invokes;
        if (UnknownTripToken) {
            CHECK(Request->Data.Program.Token == UnknownTripToken);
            UnknownTripToken = 0;
            return UINT64_C(0x800000000000000E);
        }
        CHECK(memcmp(&Request->Data, &ExpectedTrip, sizeof(ExpectedTrip)) == 0);
        Request->Data = ReplyTrip;
        if (BadReply) ++Request->Length;
        return EfiResult;
    }
    MTK_RTC_EVENT_REQUEST *Request = Parameter;
    CHECK(Request->Signature == MTK_RTC_ACPI_BUFFER_SIGNATURE && Request->Length == 32);
    CHECK(Request->Command == ExpectedCommand && Request->Reserved == 0);
    CHECK(Request->Events.Generation == ExpectedGeneration && !Request->Events.Summary &&
          !Request->Events.RtcStatus && !Request->Events.KeyStatus && !Request->Events.Flags);

    ++Invokes;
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
    return EfiResult;
}

/* MtkRtcEventWire.h: firmware without steps refuses a nonzero Reserved before
 * it does anything. Firmware with steps answers "waiting" (the PMIC is in use
 * elsewhere) or "running" and wants the same buffer back until it finishes. */
static BOOLEAN Stepped;
static unsigned Waiting, Running, Left, Refused, Sleeps;
static uint32_t Answer;
static MTK_RTC_EVENT_REQUEST Sent;
static ULONGLONG Now;

static ULONGLONG KeQueryInterruptTimePrecise(PULONG64 Qpc)
{
    *Qpc = Now;
    return Now;
}

static NTSTATUS KeDelayExecutionThread(KPROCESSOR_MODE Mode, BOOLEAN Alertable, PLARGE_INTEGER Interval)
{
    CHECK(Mode == KernelMode && !Alertable && Interval->QuadPart == -10000);
    ++Sleeps;
    Now += 10000;
    return STATUS_SUCCESS;
}

static ULONG64 Firmware(PVOID Parameter)
{
    MTK_RTC_EVENT_REQUEST Request;

    memcpy(&Request, Parameter, sizeof(Request));
    if (Request.Reserved) {
        if (!Stepped) {
            CHECK(Request.Reserved == MTK_RTC_STEP_FIRST);
            ++Refused;
            return UINT64_C(0x8000000000000002);
        }
        if (!Answer) {
            CHECK(Request.Reserved == MTK_RTC_STEP_FIRST);
            Sent = Request;
            Left = Waiting + Running;
        } else {
            Sent.Reserved = Answer;
            CHECK(memcmp(&Request, &Sent, sizeof(Request)) == 0);
        }
        if (Left) {
            Answer = Left-- > Running ? MTK_RTC_STEP_FIRST : MTK_RTC_STEP_TICKET | 7U;
            Request.Reserved = Answer;
            memcpy(Parameter, &Request, sizeof(Request));
            return 0;
        }
        Answer = 0;
        Request.Reserved = 0;
    }
    const ULONG64 Status = RunRequest(&Request);
    if (!Status)
        memcpy(Parameter, &Request, sizeof(Request));
    return Status;
}

/* prm.sys takes a handler's result as PRM_HANDLER_ROUTINE declares it, an
 * NTSTATUS, and sign-extends it: 0x8000000000000002 arrives as 2. */
static NTSTATUS InvokeHandler(LPGUID Handler, PVOID Parameter, ULONG Reserved, PULONG64 Result)
{
    CHECK(memcmp(Handler, &RtcGuid, sizeof(RtcGuid)) == 0 && Reserved == 0);
    Now += 500; /* 50 us */
    if (InvokeStatus != STATUS_SUCCESS) {
        ++Invokes;
        return InvokeStatus; /* prm.sys refused: the handler did not run. */
    }
    *Result = (ULONG64)(LONGLONG)(LONG)Firmware(Parameter);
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

static void TestRequests(void)
{
    MTK_RTC_PMIC_EVENTS Events = {0};
    MTK_RTC_PMIC_EVENTS Before;

    Queries = Invokes = Refused = 0;
    EfiResult = 0;
    ExpectedGeneration = 0;
    ExpectedTrip = ReplyTrip = (MTK_PMIC_BATTERY_TRIP){0};

    CHECK(MtkSpmRtcReadPmicEvents(NULL) == MaliInvalid && Invokes == 0);
    CHECK(MtkSpmRtcClearPmicAlarm(0, &Events) == MaliInvalid && Invokes == 0);
    Found = FALSE;
    CHECK(MtkSpmRtcReadPmicEvents(&Events) == MaliUnsupported && Invokes == 0 && Queries == 1);
    Found = TRUE;
    QueryStatus = STATUS_NOT_FOUND; /* What prm.sys answers for a missing handler. */
    CHECK(MtkSpmRtcReadPmicEvents(&Events) == MaliUnsupported && Invokes == 0 && Queries == 2);
    QueryStatus = STATUS_SUCCESS;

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

    /* prm.sys did not run the handler. PrmSession.c has already waited, so
       this is one call, and it leaves the output alone. */
    static const struct { NTSTATUS Status; MALI_RESULT Result; } NotRun[] = {
        {STATUS_PRM_CONCURRENT_OPERATION, MaliBusy},
        {STATUS_PRM_INTERFACE_INACCESSIBLE, MaliOffline},
        {STATUS_PRM_HANDLER_NOT_FOUND, MaliUnsupported},
        {STATUS_UNSUCCESSFUL, MaliFault},
    };
    for (unsigned Index = 0; Index < RTL_NUMBER_OF(NotRun); ++Index) {
        unsigned Calls = Invokes;
        InvokeStatus = NotRun[Index].Status;
        CHECK(MtkSpmRtcServicePmicAlarm(ExpectedGeneration, &Events) == NotRun[Index].Result &&
              Invokes == Calls + 1 && memcmp(&Events, &Before, sizeof(Events)) == 0);
    }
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
    /* The recorded result tells a source owned elsewhere from an I/O fault. */
    static const struct { uint32_t Code; MALI_RESULT Result; } Firmware[] = {
        {3, MaliUnsupported}, {6, MaliBusy}, {7, MaliFault}, {15, MaliUnsupported}, {18, MaliTimeout},
    };
    for (unsigned Index = 0; Index < RTL_NUMBER_OF(Firmware); ++Index) {
        EfiResult = UINT64_C(0x8000000000000000) | Firmware[Index].Code;
        CHECK(MtkSpmRtcAcquireEventRoute(&Events) == Firmware[Index].Result &&
              Events.Generation == (MTK_RTC_ROUTE_TOKEN | 1U));
    }
    EfiResult = 0;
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
    /* The firmware restarted (S4, Fast Startup): it takes a new owner only. */
    UnknownTripToken = 27;
    ReplyTrip.Program.Token = 1;
    unsigned BeforeTrip = Invokes;
    CHECK(MtkSpmBatteryTripProgram(&Token, 900, 1800) == MaliOk && Token == 1 && Invokes == BeforeTrip + 2);
    EfiResult = UINT64_C(0x800000000000000E);
    ExpectedTrip.Program.Token = 0;
    Token = 0;
    CHECK(MtkSpmBatteryTripProgram(&Token, 900, 1800) == MaliInvalid && !Token && Invokes == BeforeTrip + 3);
    EfiResult = 0;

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
    /* MtkBattery takes MaliUnsupported for "nothing to release". */
    EfiResult = UINT64_C(0x800000000000000F);
    CHECK(MtkSpmBatteryTripRelease(27) == MaliFault);
    EfiResult = 0;
    CHECK(MtkSpmBatteryTripRelease(27) == MaliOk);
    UnknownTripToken = 27;
    CHECK(MtkSpmBatteryTripRelease(27) == MaliOk && !UnknownTripToken);
    CHECK(MtkSpmBatteryTripRelease(0) == MaliInvalid);
    ExpectedCommand = MtkRtcTadMarkWake;
    ExpectedGeneration = 41;
    unsigned BeforeMark = Invokes;
    CHECK(MtkSpmRtcMarkAlarmWake(0) == MaliInvalid);
    CHECK(MtkSpmRtcMarkAlarmWake(MTK_RTC_ROUTE_TOKEN | 1U) == MaliInvalid);
    CHECK(MtkSpmRtcMarkAlarmWake(41) == MaliOk && Invokes == BeforeMark + 1);
    EfiResult = UINT64_C(0x800000000000000E);
    CHECK(MtkSpmRtcMarkAlarmWake(41) == MaliInvalid);
    EfiResult = UINT64_C(0x8000000000000002);
    CHECK(MtkSpmRtcMarkAlarmWake(41) == MaliUnsupported);
    EfiResult = UINT64_C(0x8000000000000003);
    CHECK(MtkSpmRtcMarkAlarmWake(41) == MaliUnsupported);
    /* Older firmware refuses every request once, and then answers it. */
    CHECK(Refused == (Stepped ? 0U : Invokes - RTL_NUMBER_OF(NotRun)));
}

/* A request in steps: short waits without a sleep, bounded, and nothing is
 * returned from one that did not finish. */
static void TestSteps(void)
{
    MTK_RTC_PMIC_EVENTS Events = {.Generation = 77};
    ULONGLONG Start;

    ExpectedCommand = MtkRtcAcpiReadPmicEvents;
    ExpectedGeneration = 0;
    EfiResult = 0;
    Stepped = FALSE;
    Invokes = Refused = Sleeps = 0;
    CHECK(MtkSpmRtcReadPmicEvents(&Events) == MaliOk && Refused == 1 && Invokes == 1 && !Sleeps);

    Stepped = TRUE;
    Waiting = 3;
    Running = 60;
    CHECK(MtkSpmRtcReadPmicEvents(&Events) == MaliOk && Refused == 1 && Invokes == 2 && !Sleeps && !Answer);
    Running = 63;
    CHECK(MtkSpmRtcReadPmicEvents(&Events) == MaliOk && Invokes == 3 && Sleeps == 3);

    /* An error ends the request where it is. */
    EfiResult = UINT64_C(0x8000000000000012);
    CHECK(MtkSpmRtcReadPmicEvents(&Events) == MaliTimeout && Invokes == 4);
    /* Only the first answer can come from firmware without steps. */
    EfiResult = UINT64_C(0x8000000000000002);
    CHECK(MtkSpmRtcReadPmicEvents(&Events) == MaliUnsupported && Invokes == 5);
    EfiResult = 0;

    /* The PMIC never gets free: not started, busy after 100 ms. */
    Events.Generation = 77;
    Running = 0;
    Waiting = UINT32_MAX;
    Start = Now;
    CHECK(MtkSpmRtcReadPmicEvents(&Events) == MaliBusy && Events.Generation == 77 && Invokes == 5);
    CHECK(Now - Start >= 1000000 && Now - Start < 1100000);
    /* Firmware that never finishes: given up after 5 s. */
    Answer = 0;
    Waiting = 0;
    Running = UINT32_MAX;
    Start = Now;
    CHECK(MtkSpmRtcReadPmicEvents(&Events) == MaliTimeout && Events.Generation == 77 && Invokes == 5);
    CHECK(Now - Start >= 50000000 && Now - Start < 50100000);
    Answer = 0;
}

int main(void)
{
    TestRequests();
    Stepped = TRUE;
    Waiting = 1;
    Running = 2;
    TestRequests();
    TestSteps();
    printf("Windows RTC and battery trip PRM: %u checks passed (typed frames, errors and retained events)\n", Checks);
    return 0;
}
