// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "HfpWcn.h"
#include "../MtkConn/BtifDeviceInterface.h"

namespace {
NTSTATUS NTAPI QueryComplete(PDEVICE_OBJECT, PIRP, PVOID Context)
{
    KeSetEvent(static_cast<PKEVENT>(Context), IO_NO_INCREMENT, FALSE);
    return STATUS_MORE_PROCESSING_REQUIRED;
}

NTSTATUS QueryPcm(PDEVICE_OBJECT Device, MTK_CONN_SCO_PCM_INTERFACE_V2 *Pcm)
{
    auto Irp = IoAllocateIrp(Device->StackSize, FALSE);
    if (!Irp)
        return STATUS_INSUFFICIENT_RESOURCES;
    KEVENT Done;
    KeInitializeEvent(&Done, NotificationEvent, FALSE);
    Irp->IoStatus.Status = STATUS_NOT_SUPPORTED;
    auto Stack = IoGetNextIrpStackLocation(Irp);
    Stack->MajorFunction = IRP_MJ_PNP;
    Stack->MinorFunction = IRP_MN_QUERY_INTERFACE;
    auto &Query = Stack->Parameters.QueryInterface;
    Query.InterfaceType = &GUID_MTK_CONN_SCO_PCM_INTERFACE_V2;
    Query.Size = sizeof(*Pcm);
    Query.Version = MTK_CONN_SCO_PCM_INTERFACE_VERSION_2;
    Query.Interface = &Pcm->V1.Header;
    Query.InterfaceSpecificData = nullptr;
    IoSetCompletionRoutine(Irp, QueryComplete, &Done, TRUE, TRUE, TRUE);
    (void)IoCallDriver(Device, Irp);
    KeWaitForSingleObject(&Done, Executive, KernelMode, FALSE, nullptr);
    const auto Status = Irp->IoStatus.Status;
    IoFreeIrp(Irp);
    if (Status != STATUS_SUCCESS)
        return NT_SUCCESS(Status) ? STATUS_DEVICE_NOT_READY : Status;

    const auto &P = Pcm->V1;
    if (P.Header.Size < sizeof(*Pcm) || P.Header.Version != MTK_CONN_SCO_PCM_INTERFACE_VERSION_2 ||
        !P.Header.Context || !P.Header.InterfaceReference || !P.Header.InterfaceDereference ||
        !P.Acquire || !P.Release || !P.QueueTx || !P.ReadRx ||
        !Pcm->GetTxProgress || !Pcm->ResetDirections) {
        if (P.Header.InterfaceDereference)
            P.Header.InterfaceDereference(P.Header.Context);
        return STATUS_DEVICE_DATA_ERROR;
    }
    return STATUS_SUCCESS;
}
}

NTSTATUS MtkHfpWcnOpen(MTK_HFP_PCM *Pcm)
{
    PAGED_CODE();
    if (!Pcm)
        return STATUS_INVALID_PARAMETER;
    *Pcm = {};
    PWSTR Interfaces = nullptr;
    auto Status = IoGetDeviceInterfaces(&GUID_DEVINTERFACE_MTK_CONN_BTIF, nullptr, 0, &Interfaces);
    if (!NT_SUCCESS(Status))
        return Status;

    Status = STATUS_DEVICE_NOT_CONNECTED;
    for (auto Cursor = Interfaces; *Cursor; ) {
        UNICODE_STRING Link;
        RtlInitUnicodeString(&Link, Cursor);
        Cursor += Link.Length / sizeof(WCHAR) + 1;
        PFILE_OBJECT File = nullptr;
        PDEVICE_OBJECT Device = nullptr;
        Status = IoGetDeviceObjectPointer(&Link, FILE_READ_DATA, &File, &Device);
        if (!NT_SUCCESS(Status))
            continue;
        Status = QueryPcm(Device, Pcm);
        if (Status == STATUS_SUCCESS) {
            Pcm->File = File;
            break;
        }
        *Pcm = {};
        ObDereferenceObject(File);
    }
    ExFreePool(Interfaces);
    return Status;
}

void MtkHfpWcnClose(MTK_HFP_PCM *Pcm)
{
    PAGED_CODE();
    const auto Header = Pcm->V1.Header;
    const auto File = Pcm->File;
    *Pcm = {};
    if (Header.InterfaceDereference)
        Header.InterfaceDereference(Header.Context);
    if (File)
        ObDereferenceObject(File); // Last: the dereference above is provider code.
}
