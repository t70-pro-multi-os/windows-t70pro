/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "RtcEventsPrm.h"
#if defined(MTK_PMIC_PRM_HOST_TEST)
#include "PmicPrmHostShim.h"
#else
#include <ntddk.h>
#include <prminterface.h>
#endif

#define EFI_ERROR_STATUS(Code) (UINT64_C(0x8000000000000000) | (Code))
#ifndef STATUS_PRM_MODULE_ALREADY_LOCKED
#define STATUS_PRM_MODULE_ALREADY_LOCKED ((NTSTATUS)0xC0EE0204L)
#endif

/* The RTC handlers share one PRM module with the PMIC broker and UFS power
 * (MtkUfsPrm). prm.sys refuses a call that then does not run with
 * STATUS_PRM_CONCURRENT_OPERATION while another caller is inside the module,
 * and with STATUS_PRM_MODULE_ALREADY_LOCKED while another driver holds the
 * module lock: MtkBattery, MtkConn, MtkSd, MtkUfsPower and the PMIC leases
 * pin it for every PMIC job, BAT0 about ten times a second. Both are asked
 * again after 1 ms, up to RTC_PRM_TRIES calls, then are MaliBusy, which the
 * callers retry. Before, a module lock was MaliFault, and MtkPmicWake gave up
 * its device at the first one (code 10, STATUS_IO_DEVICE_ERROR, every boot). */
#define RTC_PRM_TRIES 50U
#define RTC_PRM_PAUSE_100NS 10000

static BOOLEAN RtcPrmBusy(NTSTATUS Status)
{
    return Status == STATUS_PRM_CONCURRENT_OPERATION || Status == STATUS_PRM_MODULE_ALREADY_LOCKED;
}

typedef char RtcEventRequestSize[(sizeof(MTK_RTC_EVENT_REQUEST) == 32) ? 1 : -1];

static MALI_RESULT RtcTransportResult(NTSTATUS Status)
{
    switch (Status) {
    case STATUS_SUCCESS:
        return MaliOk;
    case STATUS_NOT_FOUND:
    case STATUS_NOT_SUPPORTED:
        return MaliUnsupported;
    case STATUS_PRM_INTERFACE_INACCESSIBLE:
    case STATUS_DEVICE_NOT_READY:
        return MaliOffline;
    case STATUS_PRM_CONCURRENT_OPERATION:
    case STATUS_PRM_MODULE_ALREADY_LOCKED:
    case STATUS_DEVICE_BUSY:
        return MaliBusy;
    case STATUS_TIMEOUT:
        return MaliTimeout;
    default:
        return MaliFault;
    }
}

static MALI_RESULT InvokeRtcHandler(void *Request,MTK_RTC_ACPI_COMMAND Command)
{
    GUID HandlerGuid = MTK_RTC_ACPI_PRM_HANDLER_GUID;
    PRM_INTERFACE Interface;
    BOOLEAN Found = FALSE;
    ULONG64 EfiStatus = EFI_ERROR_STATUS(7);
    NTSTATUS Status;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return MaliBusy;

    RtlZeroMemory(&Interface, sizeof(Interface));
    Status = ExGetPrmInterface(PRM_INTERFACE_V1, &Interface);
    if (Status != STATUS_SUCCESS)
        return RtcTransportResult(Status);
    if (Interface.QueryHandler == NULL || Interface.InvokeHandler == NULL)
        return MaliUnsupported;
    Status = Interface.QueryHandler(&HandlerGuid, &Found);
    if (Status != STATUS_SUCCESS)
        return RtcTransportResult(Status);
    if (!Found)
        return MaliUnsupported;

    for (unsigned Try = 1;; ++Try) {
        Status = Interface.InvokeHandler(&HandlerGuid, Request, 0, &EfiStatus);
        if (!RtcPrmBusy(Status) || Try >= RTC_PRM_TRIES)
            break;
        LARGE_INTEGER Pause;
        Pause.QuadPart = -RTC_PRM_PAUSE_100NS;
        (void)KeDelayExecutionThread(KernelMode, FALSE, &Pause);
    }
    if (Status != STATUS_SUCCESS)
        return RtcTransportResult(Status);
    switch (EfiStatus) {
    case 0:
        return MaliOk;
    case EFI_ERROR_STATUS(2):  /* Invalid parameter, or an older handler. */
        return Command == MtkRtcAcpiReadPmicEvents || Command == MtkPmicBatteryTripRead ||
               Command == MtkRtcTadMarkWake ? MaliUnsupported : MaliInvalid;
    case EFI_ERROR_STATUS(3):  /* Unsupported. */
        return MaliUnsupported;
    case EFI_ERROR_STATUS(6):  /* Not ready. */
        return MaliBusy;
    case EFI_ERROR_STATUS(14): /* No matching retained event. */
        return MaliInvalid;
    case EFI_ERROR_STATUS(18):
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
    Status = InvokeRtcHandler(&Request, Command);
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
    return InvokeRtcHandler(&Request, MtkRtcTadMarkWake);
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
    MALI_RESULT Status = InvokeRtcHandler(&Request, Command);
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
    if (Status == MaliOk)
        *Token = Trip.Program.Token;
    return Status;
}

MALI_RESULT MtkSpmBatteryTripRelease(uint32_t Token)
{
    MTK_PMIC_BATTERY_TRIP Trip = {.Program={.Token=Token}};
    return Token ? BatteryTripCall(MtkPmicBatteryTripRelease, &Trip) : MaliInvalid;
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
