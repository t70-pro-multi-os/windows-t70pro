/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <ntddk.h>
#include <aux_klib.h>
#include <wdf.h>
#include "StoragePolicy.h"

#define ACPI_PROVIDER 0x41435049U
#define DSDT_TABLE 0x54445344U
#define MAX_DSDT_BYTES (64U * 1024U)
#define SD_FILTER_TAG 'fSdM'

DRIVER_INITIALIZE DriverEntry;
static EVT_WDF_DRIVER_DEVICE_ADD SdFilterAddDevice;
static EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL SdFilterDeviceControl;
static EVT_WDF_REQUEST_COMPLETION_ROUTINE SdFilterAdapterComplete;

/* The card's disk PDO has SD\GenDisk but no ACPI location path. The
 * SDC1 controller is the only native SD bus on this platform. Match its
 * board DSDT so the generic SD ID cannot opt another machine in. */
static BOOLEAN
IsT70SdDisk(PDEVICE_OBJECT Pdo)
{
    WCHAR Enumerator[3];
    ULONG Bytes;
    ULONG Read = 0;
    PUCHAR Table;
    NTSTATUS Status;
    BOOLEAN Match;

    Status = IoGetDeviceProperty(Pdo, DevicePropertyEnumeratorName,
                                 sizeof(Enumerator), Enumerator, &Bytes);
    if (!NT_SUCCESS(Status) || Bytes != sizeof(Enumerator) ||
        Enumerator[0] != L'S' || Enumerator[1] != L'D' || Enumerator[2] != L'\0') {
        return FALSE;
    }

    if (!NT_SUCCESS(AuxKlibInitialize())) {
        return FALSE;
    }
    Status = AuxKlibGetSystemFirmwareTable(ACPI_PROVIDER, DSDT_TABLE, NULL, 0, &Bytes);
    if ((Status != STATUS_BUFFER_TOO_SMALL && !NT_SUCCESS(Status)) ||
        Bytes < FIRMWARE_HEADER_BYTES || Bytes > MAX_DSDT_BYTES) {
        return FALSE;
    }
    Table = ExAllocatePool2(POOL_FLAG_PAGED, Bytes, SD_FILTER_TAG);
    if (Table == NULL) {
        return FALSE;
    }
    Status = AuxKlibGetSystemFirmwareTable(ACPI_PROVIDER, DSDT_TABLE, Table, Bytes, &Read);
    Match = NT_SUCCESS(Status) && Read <= Bytes && IsT70Dsdt(Table, Read);
    ExFreePoolWithTag(Table, SD_FILTER_TAG);
    return Match;
}

static void
SdFilterAdapterComplete(WDFREQUEST Request, WDFIOTARGET Target,
                        PWDF_REQUEST_COMPLETION_PARAMS Params, WDFCONTEXT Context)
{
    const NTSTATUS Status = Params->IoStatus.Status;
    const ULONG_PTR Information = Params->IoStatus.Information;
    const size_t OutputLength = (size_t)(ULONG_PTR)Context;
    PVOID Buffer;
    size_t Bytes;

    UNREFERENCED_PARAMETER(Target);
    if (NT_SUCCESS(Status) &&
        NT_SUCCESS(WdfRequestRetrieveOutputBuffer(Request,
                   FIELD_OFFSET(STORAGE_ADAPTER_DESCRIPTOR, BusMajorVersion), &Buffer, &Bytes))) {
        LimitSdAdapter(Buffer, min(Bytes, min(OutputLength, Information)));
    }
    WdfRequestCompleteWithInformation(Request, Status, Information);
}

static void
SdFilterDeviceControl(WDFQUEUE Queue, WDFREQUEST Request, size_t OutputLength,
                      size_t InputLength, ULONG ControlCode)
{
    WDFIOTARGET Target = WdfDeviceGetIoTarget(WdfIoQueueGetDevice(Queue));
    WDF_REQUEST_SEND_OPTIONS Options;
    PWDF_REQUEST_SEND_OPTIONS Send = NULL;
    PVOID Query = NULL;
    BOOLEAN Filter = FALSE;

    if (ControlCode == IOCTL_STORAGE_QUERY_PROPERTY &&
        InputLength >= FIELD_OFFSET(STORAGE_PROPERTY_QUERY, AdditionalParameters) &&
        NT_SUCCESS(WdfRequestRetrieveInputBuffer(Request,
                   FIELD_OFFSET(STORAGE_PROPERTY_QUERY, AdditionalParameters), &Query, NULL))) {
        Filter = IsAdapterQuery(ControlCode, Query, InputLength) &&
                 OutputLength >= FIELD_OFFSET(STORAGE_ADAPTER_DESCRIPTOR, BusMajorVersion);
    }

    WdfRequestFormatRequestUsingCurrentType(Request);
    if (Filter) {
        WdfRequestSetCompletionRoutine(Request, SdFilterAdapterComplete, (WDFCONTEXT)(ULONG_PTR)OutputLength);
    } else {
        WDF_REQUEST_SEND_OPTIONS_INIT(&Options, WDF_REQUEST_SEND_OPTION_SEND_AND_FORGET);
        Send = &Options;
    }
    if (!WdfRequestSend(Request, Target, Send)) {
        WdfRequestComplete(Request, WdfRequestGetStatus(Request));
    }
}

static NTSTATUS
SdFilterAddDevice(WDFDRIVER Driver, PWDFDEVICE_INIT Init)
{
    WDFDEVICE Device;
    WDFQUEUE Queue;
    WDF_IO_QUEUE_CONFIG Config;
    NTSTATUS Status;

    UNREFERENCED_PARAMETER(Driver);
    WdfFdoInitSetFilter(Init);
    if (!IsT70SdDisk(WdfFdoInitWdmGetPhysicalDevice(Init))) {
        return STATUS_SUCCESS;
    }

    Status = WdfDeviceCreate(&Init, WDF_NO_OBJECT_ATTRIBUTES, &Device);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    WdfDeviceSetSpecialFileSupport(Device, WdfSpecialFileBoot, TRUE);
    WdfDeviceSetSpecialFileSupport(Device, WdfSpecialFilePaging, TRUE);
    WdfDeviceSetSpecialFileSupport(Device, WdfSpecialFileHibernation, TRUE);
    WdfDeviceSetSpecialFileSupport(Device, WdfSpecialFileDump, TRUE);

    /* Disk queries the lower stack while it starts. A queue waiting for
     * its own power transition could hold up that query. */
    WDF_IO_QUEUE_CONFIG_INIT(&Config, WdfIoQueueDispatchParallel);
    Config.PowerManaged = WdfFalse;
    Config.EvtIoDeviceControl = SdFilterDeviceControl;
    Status = WdfIoQueueCreate(Device, &Config, WDF_NO_OBJECT_ATTRIBUTES, &Queue);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    return WdfDeviceConfigureRequestDispatching(Device, Queue, WdfRequestTypeDeviceControl);
}

NTSTATUS
DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG Config;

    WDF_DRIVER_CONFIG_INIT(&Config, SdFilterAddDevice);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &Config, WDF_NO_HANDLE);
}
