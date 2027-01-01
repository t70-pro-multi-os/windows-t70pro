/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "RtcEventsPrm.h"
#if defined(MTK_PMIC_PRM_HOST_TEST)
#include "PmicPrmHostShim.h"
#else
#include <ntddk.h>
#include <prminterface.h>
#endif
#include "../Tools/T70Delay.h"

#if !defined(MTK_PMIC_PRM_HOST_TEST) && !defined(ExGetPrmInterface)
#include "PrmSession.h"
#define ExGetPrmInterface MtkPrmScopedInterface
#endif

/* prm.sys returns the low 32 bits of the handler's EFI_STATUS, sign-extended
 * (prminterface.h: PRM_HANDLER_ROUTINE returns NTSTATUS), so the error bit is
 * lost and the code arrives alone. */
enum {
    EfiSuccess, EfiInvalidParameter = 2, EfiUnsupported = 3, EfiNotReady = 6,
    EfiDeviceError = 7, EfiNotFound = 14, EfiAccessDenied = 15, EfiTimeout = 18
};

/* A request starts within the broker's takeover of a left job (50 ms); once it
 * runs, the firmware ends it, after 1 s per RTC commit (MTK_RTC_POLL_TIMEOUT). */
#define RTC_START_LIMIT_100NS   1000000ULL
#define RTC_REQUEST_LIMIT_100NS 50000000ULL
#define RTC_FAST_STEPS          64U

typedef char RtcEventRequestSize[(sizeof(MTK_RTC_EVENT_REQUEST) == 32) ? 1 : -1];

/* prm.sys did not run the handler; a contended call has already waited in
 * PrmSession.c. */
static MALI_RESULT RtcTransportResult(NTSTATUS Status)
{
    switch (Status) {
    case STATUS_PRM_HANDLER_NOT_FOUND:
    case STATUS_NOT_FOUND: /* The same from QueryHandler. */
    case STATUS_NOT_SUPPORTED:
        return MaliUnsupported;
    case STATUS_PRM_INTERFACE_INACCESSIBLE:
        return MaliOffline;
    case STATUS_PRM_CONCURRENT_OPERATION:
        return MaliBusy;
    default:
        return MaliFault;
    }
}

/* Handlers run at DISPATCH_LEVEL, so a request is made in calls of about 50 us
 * (MtkRtcEventWire.h). Firmware without steps refuses the first one before it
 * accesses anything, and is asked to finish the request in one call. */
static NTSTATUS RtcInvoke(PPRM_INTERFACE Interface,void *Request,uint32_t *Step,uint32_t *Efi)
{
    GUID HandlerGuid = MTK_RTC_ACPI_PRM_HANDLER_GUID;
    ULONG64 Qpc, Result = 0;
    const ULONGLONG Start = KeQueryInterruptTimePrecise(&Qpc);

    *Step = MTK_RTC_STEP_FIRST;
    for (ULONG Calls = 1;; ++Calls) {
        NTSTATUS Status = Interface->InvokeHandler(&HandlerGuid, Request, 0, &Result);
        if (Status != STATUS_SUCCESS)
            return Status;
        *Efi = (uint32_t)Result;
        if (*Efi == EfiInvalidParameter && Calls == 1) {
            *Step = 0;
            continue;
        }
        if (*Efi || !*Step)
            return STATUS_SUCCESS;
        const BOOLEAN Waiting = *Step == MTK_RTC_STEP_FIRST; /* The PMIC is in use elsewhere. */
        if (KeQueryInterruptTimePrecise(&Qpc) - Start >= (Waiting ? RTC_START_LIMIT_100NS : RTC_REQUEST_LIMIT_100NS)) {
            *Efi = Waiting ? EfiNotReady : EfiTimeout;
            return STATUS_SUCCESS;
        }
        if (Calls >= RTC_FAST_STEPS) {
            LARGE_INTEGER Pause;
            Pause.QuadPart = -10000;
            (void)T70DelayThread(KernelMode, FALSE, &Pause);
        }
    }
}

static MALI_RESULT InvokeRtcHandler(void *Request,uint32_t *Step,MTK_RTC_ACPI_COMMAND Command)
{
    GUID HandlerGuid = MTK_RTC_ACPI_PRM_HANDLER_GUID;
    PRM_INTERFACE Interface;
    BOOLEAN Found = FALSE;
    uint32_t Efi = EfiDeviceError;
    NTSTATUS Status = ExGetPrmInterface(PRM_INTERFACE_V1, &Interface);

    if (Status == STATUS_SUCCESS)
        Status = Interface.QueryHandler(&HandlerGuid, &Found);
    if (Status == STATUS_SUCCESS && !Found)
        return MaliUnsupported;
    if (Status == STATUS_SUCCESS)
        Status = RtcInvoke(&Interface, Request, Step, &Efi);
    if (Status != STATUS_SUCCESS)
        return RtcTransportResult(Status);
    switch (Efi) {
    case EfiSuccess:
        return MaliOk;
    case EfiInvalidParameter: /* Or an older handler. */
        return Command == MtkRtcAcpiReadPmicEvents || Command == MtkPmicBatteryTripRead ||
               Command == MtkRtcTadMarkWake ? MaliUnsupported : MaliInvalid;
    case EfiUnsupported:
        return MaliUnsupported;
    case EfiNotReady:
        return MaliBusy;
    case EfiNotFound: /* No matching retained event. */
        return MaliInvalid;
    case EfiAccessDenied: /* Firmware up to 2026-12-22 refuses the route while RTC_IRQ_EN has another source. */
        return Command == MtkRtcAcpiAcquireEventRoute ? MaliUnsupported : MaliFault;
    case EfiTimeout:
        return MaliTimeout;
    default:
        return MaliFault;
    }
}

static MALI_RESULT RtcEventsCall(MTK_RTC_ACPI_COMMAND Command, uint32_t Generation,
                                 MTK_RTC_PMIC_EVENTS *Events)
{
    MTK_RTC_EVENT_REQUEST Request = {
        MTK_RTC_ACPI_BUFFER_SIGNATURE, sizeof(Request), Command, 0,
        {0, 0, 0, 0, Generation}
    };
    MALI_RESULT Status;

    if (Events == NULL ||
        ((Command == MtkRtcAcpiClearEvent || Command == MtkRtcAcpiReleaseEventRoute) && Generation == 0))
        return MaliInvalid;
    Status = InvokeRtcHandler(&Request, &Request.Reserved, Command);
    if (Status != MaliOk)
        return Status;

    if (Request.Signature != MTK_RTC_ACPI_BUFFER_SIGNATURE || Request.Length != sizeof(Request) ||
        Request.Command != Command || Request.Reserved ||
        (Request.Events.Flags & ~(MTK_RTC_EVENT_PENDING | MTK_RTC_EVENT_SERVICED)) ||
        ((Request.Events.Flags & MTK_RTC_EVENT_SERVICED) &&
         (Command != MtkRtcAcpiServiceRtcEvent || !Request.Events.Generation)))
        return MaliFault;

    if (Command == MtkRtcAcpiAcquireEventRoute && !(Request.Events.Generation & MTK_RTC_ROUTE_TOKEN))
        return MaliFault;
    if (Command == MtkRtcAcpiReleaseEventRoute && Request.Events.Generation != Generation)
        return MaliFault;

    *Events = Request.Events;
    return MaliOk;
}

MALI_RESULT MtkSpmRtcReadPmicEvents(MTK_RTC_PMIC_EVENTS *Events)
{
    return RtcEventsCall(MtkRtcAcpiReadPmicEvents, 0, Events);
}

MALI_RESULT MtkSpmRtcServicePmicAlarm(uint32_t RouteToken, MTK_RTC_PMIC_EVENTS *Events)
{
    if (!(RouteToken & MTK_RTC_ROUTE_TOKEN))
        return MaliInvalid;
    return RtcEventsCall(MtkRtcAcpiServiceRtcEvent, RouteToken, Events);
}

MALI_RESULT MtkSpmRtcClearPmicAlarm(uint32_t Generation, MTK_RTC_PMIC_EVENTS *Events)
{
    return RtcEventsCall(MtkRtcAcpiClearEvent, Generation, Events);
}

MALI_RESULT MtkSpmRtcMarkAlarmWake(uint32_t Generation)
{
    if (!Generation || (Generation & MTK_RTC_ROUTE_TOKEN))
        return MaliInvalid;
    /* MarkWake takes the generation in the first DWORD of the payload. */
    MTK_RTC_EVENT_REQUEST Request = {
        .Signature = MTK_RTC_ACPI_BUFFER_SIGNATURE,
        .Length = sizeof(Request),
        .Command = MtkRtcTadMarkWake,
        .Events = {.Summary = Generation},
    };
    return InvokeRtcHandler(&Request, &Request.Reserved, MtkRtcTadMarkWake);
}

MALI_RESULT MtkSpmRtcAcquireEventRoute(MTK_RTC_PMIC_EVENTS *Events)
{
    return RtcEventsCall(MtkRtcAcpiAcquireEventRoute, 0, Events);
}

MALI_RESULT MtkSpmRtcReleaseEventRoute(uint32_t Token, MTK_RTC_PMIC_EVENTS *Events)
{
    if (!(Token & MTK_RTC_ROUTE_TOKEN))
        return MaliInvalid;
    return RtcEventsCall(MtkRtcAcpiReleaseEventRoute, Token, Events);
}

static MALI_RESULT BatteryTripCall(MTK_RTC_ACPI_COMMAND Command,MTK_PMIC_BATTERY_TRIP *Trip)
{
    MTK_PMIC_BATTERY_TRIP_REQUEST Request = {
        .Signature = MTK_RTC_ACPI_BUFFER_SIGNATURE,
        .Length = sizeof(Request),
        .Command = Command,
        .Data = *Trip,
    };
    MALI_RESULT Status = InvokeRtcHandler(&Request, &Request.Reserved, Command);
    if (Status != MaliOk)
        return Status;
    if (Request.Signature != MTK_RTC_ACPI_BUFFER_SIGNATURE || Request.Length != sizeof(Request) ||
        Request.Command != Command || Request.Reserved)
        return MaliFault;
    if (Command == MtkPmicBatteryTripProgram && !Request.Data.Program.Token)
        return MaliFault;
    if (Command == MtkPmicBatteryTripRead || Command == MtkPmicBatteryTripService) {
        if ((Request.Data.Event.Causes & ~(MTK_BATTERY_TRIP_LOW | MTK_BATTERY_TRIP_HIGH)) ||
            (!!Request.Data.Event.Causes != !!Request.Data.Event.Generation) ||
            (Request.Data.Event.Causes && !Request.Data.Event.Token) ||
            Request.Data.Event.Summary > UINT16_MAX)
            return MaliFault;
    }
    *Trip = Request.Data;
    return MaliOk;
}

MALI_RESULT MtkSpmBatteryTripProgram(uint32_t *Token,uint32_t LowMahTenth,uint32_t HighMahTenth)
{
    MTK_PMIC_BATTERY_TRIP Trip;
    MALI_RESULT Status;
    if (!Token || (!LowMahTenth && !HighMahTenth) ||
        LowMahTenth > MTK_BATTERY_TRIP_MAX_MAH_TENTH ||
        HighMahTenth > MTK_BATTERY_TRIP_MAX_MAH_TENTH)
        return MaliInvalid;
    Trip = (MTK_PMIC_BATTERY_TRIP){.Program={*Token,LowMahTenth,HighMahTenth,0}};
    Status = BatteryTripCall(MtkPmicBatteryTripProgram, &Trip);
    if (Status == MaliInvalid && *Token) {
        /* The firmware restarted under this driver (S4, Fast Startup) and
           does not know the token: program as a new owner. */
        Trip.Program.Token = 0;
        Status = BatteryTripCall(MtkPmicBatteryTripProgram, &Trip);
    }
    if (Status == MaliOk)
        *Token = Trip.Program.Token;
    return Status;
}

MALI_RESULT MtkSpmBatteryTripRelease(uint32_t Token)
{
    MTK_PMIC_BATTERY_TRIP Trip = {.Program={.Token=Token}};
    MALI_RESULT Status;
    if (!Token)
        return MaliInvalid;
    Status = BatteryTripCall(MtkPmicBatteryTripRelease, &Trip);
    return Status == MaliInvalid ? MaliOk : Status; /* A token the firmware does not hold. */
}

static MALI_RESULT GetBatteryTrip(MTK_RTC_ACPI_COMMAND Command,MTK_PMIC_BATTERY_TRIP *Trip)
{
    MTK_PMIC_BATTERY_TRIP Result = {0};
    MALI_RESULT Status;
    if (!Trip)
        return MaliInvalid;
    Status = BatteryTripCall(Command, &Result);
    if (Status == MaliOk)
        *Trip = Result;
    return Status;
}

MALI_RESULT MtkSpmBatteryTripRead(MTK_PMIC_BATTERY_TRIP *Trip)
{
    return GetBatteryTrip(MtkPmicBatteryTripRead, Trip);
}

MALI_RESULT MtkSpmBatteryTripService(MTK_PMIC_BATTERY_TRIP *Trip)
{
    return GetBatteryTrip(MtkPmicBatteryTripService, Trip);
}

MALI_RESULT MtkSpmBatteryTripAcknowledge(uint32_t Token,uint32_t Generation)
{
    MTK_PMIC_BATTERY_TRIP Trip = {.Event={.Token=Token,.Generation=Generation}};
    return Token && Generation ? BatteryTripCall(MtkPmicBatteryTripAcknowledge, &Trip) : MaliInvalid;
}
