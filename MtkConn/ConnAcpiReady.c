// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <ntddk.h>
#include <wdf.h>
#include <acpiioct.h>

/* The matching EFI's WCN0.WLRD latches interface readiness for this boot.
 * ACPI delivers Device Check to the affected siblings, not to WCN0's PDO. */
NTSTATUS MtkConnAcpiPublishReady(WDFDEVICE Device, ULONG Mask)
{
    ACPI_EVAL_INPUT_BUFFER_SIMPLE_INTEGER In = {0};
    union { ACPI_EVAL_OUTPUT_BUFFER Header; UCHAR Bytes[64]; } Reply = {0};
    WDF_MEMORY_DESCRIPTOR Input, Output;
    WDF_REQUEST_SEND_OPTIONS Options;
    ULONG_PTR Returned = 0;
    const ULONG Start = FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER, Argument[0].Data);
    if (!Mask || (Mask & ~3UL)) return STATUS_INVALID_PARAMETER;
    In.Signature = ACPI_EVAL_INPUT_BUFFER_SIMPLE_INTEGER_SIGNATURE;
    RtlCopyMemory(In.MethodName, "WLRD", 4);
    In.IntegerArgument = Mask;
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&Input, &In, sizeof(In));
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&Output, &Reply, sizeof(Reply));
    WDF_REQUEST_SEND_OPTIONS_INIT(&Options, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&Options, WDF_REL_TIMEOUT_IN_MS(200));
    NTSTATUS Status = WdfIoTargetSendIoctlSynchronously(WdfDeviceGetIoTarget(Device),
        NULL, IOCTL_ACPI_EVAL_METHOD, &Input, &Output, &Options, &Returned);
    if (Status != STATUS_SUCCESS) return Status;
    const ACPI_EVAL_OUTPUT_BUFFER *Out = &Reply.Header;
    if (Returned < Start || Returned > sizeof(Reply) ||
        Out->Signature != ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE || Out->Count != 1 ||
        Out->Length > Returned || Out->Length < Start ||
        Out->Argument[0].Type != ACPI_METHOD_ARGUMENT_INTEGER ||
        (Out->Argument[0].DataLength != sizeof(ULONG) &&
         Out->Argument[0].DataLength != sizeof(ULONGLONG)) ||
        Out->Argument[0].DataLength > Out->Length - Start)
        return STATUS_DEVICE_PROTOCOL_ERROR;
    ULONGLONG Latch = 0;
    for (unsigned Index = 0; Index < Out->Argument[0].DataLength; ++Index)
        Latch |= (ULONGLONG)Out->Argument[0].Data[Index] << (8 * Index);
    return Latch <= 3 && (Latch & Mask) == Mask ? STATUS_SUCCESS : STATUS_DEVICE_PROTOCOL_ERROR;
}
