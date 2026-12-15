// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "HfpPeer.h"

// The HFP DDI uses these Win32 types in otherwise kernel-only declarations.
using BOOL = int;
using DWORD = ULONG;
#include <bthhfpddi.h>

struct MTK_HFP_PEER_CONNECTION_WATCH {
    PIRP Irp;
    KEVENT Done;
    BOOL Value;
    MTK_HFP_PEER_CONNECTION_CALLBACK Callback;
    PVOID Context;
};

namespace {

constexpr ULONG PeerTag = 0x70483754; // T7Hp
constexpr LONGLONG RequestTimeout = -60LL * 10000000;
constexpr UCHAR CvsdCodecId = 0; // The Windows HFP bypass codec ID.

struct IOCTL_COMPLETION {
    KEVENT Event;
    IO_STATUS_BLOCK Result;
};

NTSTATUS NTAPI CompleteIoctl(PDEVICE_OBJECT Device, PIRP Irp, PVOID Context)
{
    UNREFERENCED_PARAMETER(Device);
    auto *Completion = static_cast<IOCTL_COMPLETION *>(Context);
    Completion->Result = Irp->IoStatus;
    KeSetEvent(&Completion->Event, IO_NO_INCREMENT, FALSE);
    return STATUS_MORE_PROCESSING_REQUIRED;
}

void FormatPeerIoctl(PIRP Irp, const MTK_HFP_PEER &Peer, ULONG Code,
                     PVOID Input, ULONG InputBytes, PVOID Output, ULONG OutputBytes)
{
    // bthhfpddi.h uses METHOD_NEITHER. Each caller retains both kernel buffers
    // through completion, including completion after cancellation.
    Irp->RequestorMode = KernelMode;
    Irp->UserBuffer = Output;
    auto *Stack = IoGetNextIrpStackLocation(Irp);
    Stack->MajorFunction = IRP_MJ_DEVICE_CONTROL;
    Stack->FileObject = Peer.FileObject;
    Stack->Parameters.DeviceIoControl.IoControlCode = Code;
    Stack->Parameters.DeviceIoControl.InputBufferLength = InputBytes;
    Stack->Parameters.DeviceIoControl.OutputBufferLength = OutputBytes;
    Stack->Parameters.DeviceIoControl.Type3InputBuffer = Input;
}

NTSTATUS PeerIoctlResult(NTSTATUS Status)
{
    if (Status == STATUS_TIMEOUT) return STATUS_IO_TIMEOUT;
    return Status != STATUS_SUCCESS && NT_SUCCESS(Status) ? STATUS_DEVICE_NOT_READY : Status;
}

NTSTATUS NTAPI CompleteConnectionWatch(PDEVICE_OBJECT Device, PIRP Irp, PVOID Context)
{
    UNREFERENCED_PARAMETER(Device);
    auto *Watch = static_cast<MTK_HFP_PEER_CONNECTION_WATCH *>(Context);
    NTSTATUS Status = PeerIoctlResult(Irp->IoStatus.Status);
    if (Status == STATUS_SUCCESS && Irp->IoStatus.Information != sizeof(Watch->Value))
        Status = STATUS_DEVICE_DATA_ERROR;

    Watch->Callback(Watch->Context, Status, Status == STATUS_SUCCESS && Watch->Value ? TRUE : FALSE);
    // Stop owns the IRP and watch. It can free them as soon as Done is signaled.
    KeSetEvent(&Watch->Done, IO_NO_INCREMENT, FALSE);
    return STATUS_MORE_PROCESSING_REQUIRED;
}

NTSTATUS PeerIoctl(const MTK_HFP_PEER &Peer, ULONG Code,
                   PVOID Input, ULONG InputBytes, PVOID Output, ULONG OutputBytes,
                   PULONG_PTR Information = nullptr)
{
    PIRP Irp = IoAllocateIrp(Peer.DeviceObject->StackSize, FALSE);
    if (!Irp) return STATUS_INSUFFICIENT_RESOURCES;

    IOCTL_COMPLETION Completion = {};
    KeInitializeEvent(&Completion.Event, NotificationEvent, FALSE);
    FormatPeerIoctl(Irp, Peer, Code, Input, InputBytes, Output, OutputBytes);
    IoSetCompletionRoutine(Irp, CompleteIoctl, &Completion, TRUE, TRUE, TRUE);
    (void)IoCallDriver(Peer.DeviceObject, Irp);

    LARGE_INTEGER Timeout;
    Timeout.QuadPart = RequestTimeout;
    const NTSTATUS Wait = KeWaitForSingleObject(&Completion.Event, Executive, KernelMode,
                                                 FALSE, &Timeout);
    if (Wait != STATUS_SUCCESS) {
        // Completion stops unwinding and never frees this IRP. It can race
        // cancellation, so wait for it before releasing buffers or the IRP.
        (void)IoCancelIrp(Irp);
        (void)KeWaitForSingleObject(&Completion.Event, Executive, KernelMode, FALSE, nullptr);
    }

    IoFreeIrp(Irp);
    if (Information) *Information = Completion.Result.Information;
    // A late success can have opened the stream. Preserve the final result.
    if (Wait == STATUS_TIMEOUT && Completion.Result.Status == STATUS_CANCELLED)
        return STATUS_IO_TIMEOUT;
    return PeerIoctlResult(Completion.Result.Status);
}

bool UnsupportedIoctl(NTSTATUS Status)
{
    return Status == STATUS_INVALID_DEVICE_REQUEST || Status == STATUS_NOT_SUPPORTED;
}

NTSTATUS CopyName(const UNICODE_STRING &Name, const void *Reply, SIZE_T HeaderBytes,
                  SIZE_T ReplyBytes, SIZE_T AllocatedBytes, UNICODE_STRING *Owned)
{
    if (Name.Length > Name.MaximumLength || Name.Length > MAXUSHORT - sizeof(WCHAR) ||
        (Name.Length % sizeof(WCHAR)) || (Name.MaximumLength % sizeof(WCHAR)))
        return STATUS_DEVICE_DATA_ERROR;

    if (Name.Buffer) {
        const auto Base = reinterpret_cast<ULONG_PTR>(Reply);
        const auto Address = reinterpret_cast<ULONG_PTR>(Name.Buffer);
        if (Address < Base || Address % alignof(WCHAR)) return STATUS_DEVICE_DATA_ERROR;
        const SIZE_T Offset = Address - Base;
        if (Offset < HeaderBytes || Offset > ReplyBytes ||
            Name.Length > ReplyBytes - Offset || Name.MaximumLength > AllocatedBytes - Offset)
            return STATUS_DEVICE_DATA_ERROR;
    } else if (Name.MaximumLength) {
        return STATUS_DEVICE_DATA_ERROR;
    }

    const SIZE_T Characters = Name.Length / sizeof(WCHAR);
    for (SIZE_T Index = 0; Index < Characters; ++Index) {
        const WCHAR Unit = Name.Buffer[Index];
        if (!Unit || (Unit >= 0xdc00 && Unit <= 0xdfff)) return STATUS_DEVICE_DATA_ERROR;
        if (Unit >= 0xd800 && Unit <= 0xdbff) {
            ++Index;
            if (Index == Characters || Name.Buffer[Index] < 0xdc00 || Name.Buffer[Index] > 0xdfff)
                return STATUS_DEVICE_DATA_ERROR;
        }
    }

    const auto Bytes = static_cast<USHORT>(Name.Length + sizeof(WCHAR));
    auto *Copy = static_cast<PWSTR>(ExAllocatePool2(POOL_FLAG_NON_PAGED, Bytes, PeerTag));
    if (!Copy) return STATUS_INSUFFICIENT_RESOURCES;
    if (Name.Length) RtlCopyMemory(Copy, Name.Buffer, Name.Length);
    Copy[Characters] = UNICODE_NULL;
    *Owned = {Name.Length, Bytes, Copy};
    return STATUS_SUCCESS;
}

template<typename Descriptor>
NTSTATUS ReadDescriptor(MTK_HFP_PEER &Peer, ULONG Code)
{
    ULONG_PTR Required = 0;
    NTSTATUS Status = PeerIoctl(Peer, Code, nullptr, 0, nullptr, 0, &Required);
    if (Status != STATUS_BUFFER_TOO_SMALL)
        return Status == STATUS_SUCCESS ? STATUS_DEVICE_DATA_ERROR : Status;
    // FriendlyName is the only variable-length field in either descriptor.
    if (Required < sizeof(Descriptor) || Required > sizeof(Descriptor) + MAXUSHORT)
        return STATUS_DEVICE_DATA_ERROR;

    auto *Reply = static_cast<Descriptor *>(ExAllocatePool2(POOL_FLAG_NON_PAGED, Required, PeerTag));
    if (!Reply) return STATUS_INSUFFICIENT_RESOURCES;

    ULONG_PTR Written = 0;
    Status = PeerIoctl(Peer, Code, nullptr, 0, Reply, static_cast<ULONG>(Required), &Written);
    if (Status == STATUS_SUCCESS) {
        if (Written < sizeof(Descriptor) || Written > Required) {
            Status = STATUS_DEVICE_DATA_ERROR;
        } else {
            Status = CopyName(Reply->FriendlyName, Reply, sizeof(Descriptor), Written, Required,
                              &Peer.FriendlyName);
            if (Status == STATUS_SUCCESS) {
                Peer.InputPinCategory = Reply->InputPinCategory;
                Peer.OutputPinCategory = Reply->OutputPinCategory;
                Peer.ContainerId = Reply->ContainerId;
            }
        }
    }
    ExFreePoolWithTag(Reply, PeerTag);
    return Status;
}

NTSTATUS CheckCodec(const MTK_HFP_PEER &Peer)
{
    constexpr UCHAR UnknownCodec = 0xff;
    HFP_BYPASS_CODEC_ID_VERSION Version = REQ_HFP_BYPASS_CODEC_ID_V1;
    HFP_BYPASS_CODEC_ID_V1 Codec = {UnknownCodec};
    ULONG_PTR Information = 0;
    NTSTATUS Status = PeerIoctl(Peer, IOCTL_BTHHFP_DEVICE_GET_CODEC_ID, &Version, sizeof(Version),
                                &Codec, sizeof(Codec), &Information);
    if (UnsupportedIoctl(Status)) return STATUS_SUCCESS; // Narrowband capability was accepted.
    if (Status != STATUS_SUCCESS) return Status;

    // The HFP IOCTL documents the codec ID in Information. Also accept the
    // ordinary byte-count convention, but require a written codec structure.
    if (Codec.CodecId == UnknownCodec ||
        (Information != sizeof(Codec) && Information != Codec.CodecId))
        return STATUS_DEVICE_DATA_ERROR;
    return Codec.CodecId == CvsdCodecId ? STATUS_SUCCESS : STATUS_NOT_SUPPORTED;
}

} // namespace

NTSTATUS MtkHfpPeerOpen(MTK_HFP_PEER *Peer, PCUNICODE_STRING Link)
{
    if (!Peer || !Link || KeGetCurrentIrql() != PASSIVE_LEVEL || !Link->Buffer ||
        !Link->Length || Link->Length % sizeof(WCHAR) || Link->Length > Link->MaximumLength)
        return STATUS_INVALID_PARAMETER;
    if (Peer->DeviceObject || Peer->FileObject || Peer->FriendlyName.Buffer ||
        Peer->OpenStream || Peer->ConnectionWatch)
        return STATUS_INVALID_DEVICE_STATE;

    MTK_HFP_PEER Opened = {};
    UNICODE_STRING Name = *Link;
    // The HFP IOCTLs are FILE_ANY_ACCESS. Hold one file reference for the peer.
    NTSTATUS Status = IoGetDeviceObjectPointer(&Name, FILE_READ_ATTRIBUTES,
                                              &Opened.FileObject, &Opened.DeviceObject);
    if (Status != STATUS_SUCCESS) return NT_SUCCESS(Status) ? STATUS_DEVICE_NOT_READY : Status;
    if (!Opened.FileObject || !Opened.DeviceObject) {
        MtkHfpPeerClose(&Opened);
        return STATUS_DEVICE_DATA_ERROR;
    }

    BTHHFP_AUDIO_DEVICE_CAPABILTIES Capabilities;
    BTHHFP_AUDIO_DEVICE_CAPABILTIES_INIT(&Capabilities);
    Capabilities.Supports16kHzSampling = FALSE;
    Status = PeerIoctl(Opened, IOCTL_BTHHFP_DEVICE_INDICATE_AUDIO_DEVICE_CAPABILITIES,
                       &Capabilities, sizeof(Capabilities), nullptr, 0);
    if (Status == STATUS_SUCCESS) {
        Status = ReadDescriptor<BTHHFP_DESCRIPTOR2>(Opened, IOCTL_BTHHFP_DEVICE_GET_DESCRIPTOR2);
        if (UnsupportedIoctl(Status))
            Status = ReadDescriptor<BTHHFP_DESCRIPTOR>(Opened, IOCTL_BTHHFP_DEVICE_GET_DESCRIPTOR);
    }
    if (Status != STATUS_SUCCESS) {
        MtkHfpPeerClose(&Opened);
        return Status;
    }

    *Peer = Opened;
    return STATUS_SUCCESS;
}

NTSTATUS MtkHfpPeerGetConnected(MTK_HFP_PEER *Peer, BOOLEAN *Connected)
{
    if (!Peer || !Connected || KeGetCurrentIrql() != PASSIVE_LEVEL) return STATUS_INVALID_PARAMETER;
    if (!Peer->FileObject || !Peer->DeviceObject) return STATUS_DEVICE_NOT_READY;

    if (Peer->ConnectionWatch && !KeReadStateEvent(&Peer->ConnectionWatch->Done))
        return STATUS_DEVICE_BUSY;

    BOOL Value = TRUE; // Request immediate completion.
    ULONG_PTR Written = 0;
    const NTSTATUS Status = PeerIoctl(*Peer, IOCTL_BTHHFP_DEVICE_GET_CONNECTION_STATUS_UPDATE,
                                     &Value, sizeof(Value), &Value, sizeof(Value), &Written);
    if (Status != STATUS_SUCCESS) return Status;
    if (Written != sizeof(Value)) return STATUS_DEVICE_DATA_ERROR;

    *Connected = Value ? TRUE : FALSE;
    return STATUS_SUCCESS;
}

NTSTATUS MtkHfpPeerRequestConnection(MTK_HFP_PEER *Peer, BOOLEAN Connect)
{
    if (!Peer || KeGetCurrentIrql() != PASSIVE_LEVEL) return STATUS_INVALID_PARAMETER;
    if (!Peer->FileObject || !Peer->DeviceObject) return STATUS_DEVICE_NOT_READY;

    const ULONG Code = Connect ? IOCTL_BTHHFP_DEVICE_REQUEST_CONNECT
                               : IOCTL_BTHHFP_DEVICE_REQUEST_DISCONNECT;
    return PeerIoctl(*Peer, Code, nullptr, 0, nullptr, 0);
}

NTSTATUS MtkHfpPeerStartConnectionWatch(MTK_HFP_PEER *Peer,
                                       MTK_HFP_PEER_CONNECTION_CALLBACK Callback, PVOID Context)
{
    if (!Peer || !Callback || KeGetCurrentIrql() != PASSIVE_LEVEL) return STATUS_INVALID_PARAMETER;
    if (!Peer->FileObject || !Peer->DeviceObject) return STATUS_DEVICE_NOT_READY;
    if (Peer->ConnectionWatch) return STATUS_DEVICE_BUSY;

    auto *Watch = static_cast<MTK_HFP_PEER_CONNECTION_WATCH *>(
        ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(MTK_HFP_PEER_CONNECTION_WATCH), PeerTag));
    if (!Watch) return STATUS_INSUFFICIENT_RESOURCES;

    Watch->Irp = IoAllocateIrp(Peer->DeviceObject->StackSize, FALSE);
    if (!Watch->Irp) {
        ExFreePoolWithTag(Watch, PeerTag);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    KeInitializeEvent(&Watch->Done, NotificationEvent, FALSE);
    Watch->Value = FALSE; // Wait for a change. The same BOOL receives the result.
    Watch->Callback = Callback;
    Watch->Context = Context;
    FormatPeerIoctl(Watch->Irp, *Peer, IOCTL_BTHHFP_DEVICE_GET_CONNECTION_STATUS_UPDATE,
                    &Watch->Value, sizeof(Watch->Value), &Watch->Value, sizeof(Watch->Value));
    IoSetCompletionRoutine(Watch->Irp, CompleteConnectionWatch, Watch, TRUE, TRUE, TRUE);
    Peer->ConnectionWatch = Watch;
    // Even a synchronous target error completes through the callback.
    (void)IoCallDriver(Peer->DeviceObject, Watch->Irp);
    return STATUS_SUCCESS;
}

VOID MtkHfpPeerStopConnectionWatch(MTK_HFP_PEER *Peer)
{
    if (!Peer || KeGetCurrentIrql() != PASSIVE_LEVEL) return;
    auto *Watch = Peer->ConnectionWatch;
    if (!Watch) return;

    // Completion never frees this IRP, including if it wins the cancel race.
    if (!KeReadStateEvent(&Watch->Done)) (void)IoCancelIrp(Watch->Irp);
    (void)KeWaitForSingleObject(&Watch->Done, Executive, KernelMode, FALSE, nullptr);
    IoFreeIrp(Watch->Irp);
    Peer->ConnectionWatch = nullptr;
    ExFreePoolWithTag(Watch, PeerTag);
}

NTSTATUS MtkHfpPeerStreamOpen(MTK_HFP_PEER *Peer)
{
    if (!Peer || KeGetCurrentIrql() != PASSIVE_LEVEL) return STATUS_INVALID_PARAMETER;
    if (!Peer->FileObject || !Peer->DeviceObject) return STATUS_DEVICE_NOT_READY;
    if (Peer->OpenStream) return STATUS_DEVICE_BUSY;

    const NTSTATUS Status = PeerIoctl(*Peer, IOCTL_BTHHFP_STREAM_OPEN, nullptr, 0, nullptr, 0);
    if (Status != STATUS_SUCCESS) return Status;
    Peer->OpenStream = TRUE;

    const NTSTATUS CodecStatus = CheckCodec(*Peer);
    if (CodecStatus == STATUS_SUCCESS) return STATUS_SUCCESS;

    const NTSTATUS Rollback = MtkHfpPeerStreamClose(Peer);
    return Rollback == STATUS_SUCCESS ? CodecStatus : Rollback;
}

NTSTATUS MtkHfpPeerStreamClose(MTK_HFP_PEER *Peer)
{
    if (!Peer || KeGetCurrentIrql() != PASSIVE_LEVEL) return STATUS_INVALID_PARAMETER;
    if (!Peer->OpenStream) return STATUS_SUCCESS;
    if (!Peer->FileObject || !Peer->DeviceObject) return STATUS_DEVICE_NOT_READY;

    const NTSTATUS Status = PeerIoctl(*Peer, IOCTL_BTHHFP_STREAM_CLOSE, nullptr, 0, nullptr, 0);
    if (Status == STATUS_SUCCESS) Peer->OpenStream = FALSE;
    return Status;
}

VOID MtkHfpPeerClose(MTK_HFP_PEER *Peer)
{
    if (!Peer || KeGetCurrentIrql() != PASSIVE_LEVEL) return;

    MtkHfpPeerStopConnectionWatch(Peer);
    (void)MtkHfpPeerStreamClose(Peer);
    if (Peer->FriendlyName.Buffer) ExFreePoolWithTag(Peer->FriendlyName.Buffer, PeerTag);
    if (Peer->FileObject) ObDereferenceObject(Peer->FileObject);
    *Peer = {};
}
