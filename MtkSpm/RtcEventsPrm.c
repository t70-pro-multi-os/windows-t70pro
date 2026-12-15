/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "RtcEventsPrm.h"
#if defined(MTK_PMIC_PRM_HOST_TEST)
#include "PmicPrmHostShim.h"
#else
#include <ntddk.h>
#include <prminterface.h>
#endif

#define EFI_ERROR_STATUS(Code) (UINT64_C(0x8000000000000000) | (Code))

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
    case STATUS_DEVICE_BUSY:
        return MaliBusy;
    case STATUS_TIMEOUT:
        return MaliTimeout;
    default:
        return MaliFault;
    }
}

static MALI_RESULT RtcEventsCall(MTK_RTC_ACPI_COMMAND Command, uint32_t Generation,
                                 MTK_RTC_PMIC_EVENTS *Events)
{
    GUID HandlerGuid = MTK_RTC_ACPI_PRM_HANDLER_GUID;
    PRM_INTERFACE Interface;
    BOOLEAN Found = FALSE;
    ULONG64 EfiStatus = EFI_ERROR_STATUS(7);
    MTK_RTC_EVENT_REQUEST Request = {
        MTK_RTC_ACPI_BUFFER_SIGNATURE, sizeof(Request), Command, 0,
        {0, 0, 0, 0, Generation}
    };
    NTSTATUS Status;

    if (Events == NULL ||
        ((Command == MtkRtcAcpiClearEvent || Command == MtkRtcAcpiReleaseEventRoute) && Generation == 0))
        return MaliInvalid;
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

    /* The handler completes under one firmware lock. The generation in the
       reply protects a later clear across independent driver calls. */
    Status = Interface.InvokeHandler(&HandlerGuid, &Request, 0, &EfiStatus);
    if (Status != STATUS_SUCCESS)
        return RtcTransportResult(Status);
    switch (EfiStatus) {
    case 0:
        break;
    case EFI_ERROR_STATUS(2):  /* Invalid parameter, or an older clock-only PRM. */
        return Command == MtkRtcAcpiReadPmicEvents ? MaliUnsupported : MaliInvalid;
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
