// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "HciTransport.h"

// bt_drv_connac1x.ko __bt_write and BT_read pass the H4 stream through
// unchanged on STP channel zero. BTHX packet types are the H4 indicators.
C_ASSERT(HciPacketCommand == 1 && HciPacketAclData == 2 && HciPacketEvent == 4);
C_ASSERT(FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data) == 5);
// The BTHX contract requires HCI-bypass SCO with exactly one channel or the
// stack does not load. Voice uses the controller's sideband CVSD path; HCI SCO
// data is never carried on this transport. Idle and wake stay off until a BTIF
// wake source is wired, so the stack never idles the child.
static const BTHX_CAPABILITIES BthxCapabilities = {
    MTK_BT_MAX_ACL_BYTES, ScoSupportHCIBypass, 1, FALSE, FALSE
};

static USHORT BtHciHeaderBytes(UCHAR Type) {
    switch (Type) {
    case HciPacketCommand: return 3;
    case HciPacketAclData: return 4;
    case HciPacketEvent: return 2;
    default: return 0;
    }
}

// Packet points to the HCI header, excluding the H4 indicator.
static ULONG BtHciPacketBytes(UCHAR Type, const UCHAR *Packet, USHORT Header) {
    ULONG Length = Packet[Header - 1];
    if (Type == HciPacketAclData) Length = Packet[2] | (Length << 8);
    return Header + Length;
}

static NTSTATUS BtHciState(const MTK_BT_HCI_TRANSPORT *Hci, ULONG Epoch) {
    if (!Hci || !Epoch) return STATUS_INVALID_PARAMETER;
    if (!Hci->Link || !Hci->Btif || Hci->Epoch != Epoch) return STATUS_DEVICE_NOT_CONNECTED;
    if (Hci->Faulted || Hci->Link->Faulted || Hci->Btif->Faulted) return STATUS_DEVICE_DATA_ERROR;
    return STATUS_SUCCESS;
}

VOID MtkBtHciFlush(MTK_BT_HCI_TRANSPORT *Hci) {
    RtlSecureZeroMemory(&Hci->Events, sizeof(Hci->Events));
    RtlSecureZeroMemory(&Hci->Acl, sizeof(Hci->Acl));
}

static void BtHciWipeReceive(MTK_BT_HCI_TRANSPORT *Hci) {
    MtkBtHciFlush(Hci);
    RtlSecureZeroMemory(Hci->Receive, sizeof(Hci->Receive));
    Hci->Used = Hci->Expected = 0;
}

static NTSTATUS BtHciFault(MTK_BT_HCI_TRANSPORT *Hci, NTSTATUS Status) {
    Hci->Faulted = TRUE;
    BtHciWipeReceive(Hci);
    return Status;
}

NTSTATUS MtkBtHciOpen(MTK_BT_HCI_TRANSPORT *Hci, MTK_STP_FULL_LINK *Link,
                          MTK_BTIF_CORE *Btif, PULONG Epoch) {
    if (!Hci || !Link || !Btif || !Epoch || !Link->Write) return STATUS_INVALID_PARAMETER;
    if (Hci->Link) return STATUS_DEVICE_BUSY;
    if (Link->Context != Btif || Link->Write != MtkBtifFullStpWrite ||
        Link->Faulted || !Btif->Running || !Btif->Owned || Btif->Faulted)
        return STATUS_DEVICE_NOT_READY;
    if (Hci->Epoch == MAXULONG) return STATUS_DEVICE_NOT_READY;
    Hci->Faulted = FALSE;
    Hci->Link = Link;
    Hci->Btif = Btif;
    *Epoch = ++Hci->Epoch;
    return STATUS_SUCCESS;
}

NTSTATUS MtkBtHciClose(MTK_BT_HCI_TRANSPORT *Hci, ULONG Epoch) {
    if (!Hci || !Epoch) return STATUS_INVALID_PARAMETER;
    if (Hci->Epoch != Epoch) return STATUS_DEVICE_NOT_CONNECTED;
    Hci->Link = NULL;
    Hci->Btif = NULL;
    RtlSecureZeroMemory(Hci->Transmit, sizeof(Hci->Transmit));
    BtHciWipeReceive(Hci);
    return STATUS_SUCCESS;
}

static MTK_BT_HCI_QUEUE *BtHciQueue(MTK_BT_HCI_TRANSPORT *Hci, UCHAR Type) {
    return Type == HciPacketEvent ? &Hci->Events : &Hci->Acl;
}

// stp_add_to_rx_queue (stp_core.c:960), for one packet.
static void BtHciQueuePacket(MTK_BT_HCI_TRANSPORT *Hci) {
    MTK_BT_HCI_QUEUE *Queue = BtHciQueue(Hci, Hci->Receive[0]);
    if (Hci->Used - 1U <= MTK_BT_QUEUE_BYTES - Queue->Bytes) {
        for (ULONG Index = 1; Index < Hci->Used; ++Index)
            Queue->Data[(Queue->Head + Queue->Bytes++) % MTK_BT_QUEUE_BYTES] = Hci->Receive[Index];
        Queue->Count++;
    }
    RtlSecureZeroMemory(Hci->Receive, Hci->Used);
    Hci->Used = Hci->Expected = 0;
}

NTSTATUS MtkBtHciReceive(MTK_BT_HCI_TRANSPORT *Hci, ULONG Epoch,
                        const MTK_STP_FRAME *Frame) {
    NTSTATUS Status = BtHciState(Hci, Epoch);
    if (Status != STATUS_SUCCESS) return Status;
    if (!Frame || Frame->Length > MTK_STP_RX_MAX || (!Frame->Data && Frame->Length))
        return STATUS_INVALID_PARAMETER;
    if (Frame->Channel != MTK_BT_STP_CHANNEL) return STATUS_NOT_SUPPORTED;

    for (ULONG Index = 0; Index < Frame->Length; ++Index) {
        UCHAR Byte = Frame->Data[Index];
        if (!Hci->Used && Byte != HciPacketAclData && Byte != HciPacketEvent)
            return BtHciFault(Hci, STATUS_DEVICE_DATA_ERROR);
        Hci->Receive[Hci->Used++] = Byte;
        UCHAR Type = Hci->Receive[0];
        USHORT Header = BtHciHeaderBytes(Type);
        if (Hci->Used == Header + 1U) {
            ULONG PacketBytes = BtHciPacketBytes(Type, Hci->Receive + 1, Header);
            if (PacketBytes > MTK_BT_MAX_ACL_BYTES)
                return BtHciFault(Hci, STATUS_DEVICE_DATA_ERROR);
            Hci->Expected = (USHORT)(PacketBytes + 1U);
        }
        if (Hci->Used == Hci->Expected) BtHciQueuePacket(Hci);
    }
    return STATUS_SUCCESS;
}

NTSTATUS MtkBtHciRead(MTK_BT_HCI_TRANSPORT *Hci, ULONG Epoch, UCHAR Type,
                     PBTHX_HCI_READ_WRITE_CONTEXT Output, SIZE_T OutputBytes,
                     SIZE_T *Returned) {
    UCHAR Head[4];
    NTSTATUS Status = BtHciState(Hci, Epoch);
    if (!Returned || !Output || (Type != HciPacketAclData && Type != HciPacketEvent))
        return STATUS_INVALID_PARAMETER;
    *Returned = 0;
    if (Status != STATUS_SUCCESS) return Status;
    MTK_BT_HCI_QUEUE *Queue = BtHciQueue(Hci, Type);
    if (!Queue->Count) return STATUS_NO_MORE_ENTRIES;
    const USHORT Header = BtHciHeaderBytes(Type);
    for (ULONG Index = 0; Index < Header; ++Index)
        Head[Index] = Queue->Data[(Queue->Head + Index) % MTK_BT_QUEUE_BYTES];
    const ULONG Length = BtHciPacketBytes(Type, Head, Header);
    const SIZE_T Bytes = FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data) + Length;
    if (OutputBytes < Bytes) return STATUS_BUFFER_TOO_SMALL;
    Output->Type = Type;
    Output->DataLen = Length;
    for (ULONG Index = 0; Index < Length; ++Index) {
        Output->Data[Index] = Queue->Data[Queue->Head];
        Queue->Data[Queue->Head] = 0;
        Queue->Head = (Queue->Head + 1U) % MTK_BT_QUEUE_BYTES;
    }
    Queue->Bytes -= Length;
    Queue->Count--;
    *Returned = Bytes;
    return STATUS_SUCCESS;
}

static NTSTATUS BtHciCheckWrite(const BTHX_HCI_READ_WRITE_CONTEXT *Input, SIZE_T InputBytes) {
    const SIZE_T Offset = FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data);
    if (!Input || InputBytes < Offset) return STATUS_INVALID_PARAMETER;
    const USHORT Header = BtHciHeaderBytes(Input->Type);
    return (Input->Type != HciPacketCommand && Input->Type != HciPacketAclData) ||
           Input->DataLen < Header || Input->DataLen > MTK_BT_MAX_ACL_BYTES ||
           InputBytes - Offset < Input->DataLen ||
           BtHciPacketBytes(Input->Type, Input->Data, Header) != Input->DataLen ?
           STATUS_INVALID_PARAMETER : STATUS_SUCCESS;
}

NTSTATUS MtkBtHciWrite(MTK_BT_HCI_TRANSPORT *Hci, ULONG Epoch,
                      const BTHX_HCI_READ_WRITE_CONTEXT *Input, SIZE_T InputBytes,
                      PULONG Written) {
    if (!Written) return STATUS_INVALID_PARAMETER;
    *Written = 0;
    NTSTATUS Status = BtHciCheckWrite(Input, InputBytes);
    if (Status == STATUS_SUCCESS) Status = BtHciState(Hci, Epoch);
    if (Status != STATUS_SUCCESS) return Status;
    const ULONG Bytes = Input->DataLen;
    Hci->Transmit[0] = Input->Type;
    RtlCopyMemory(Hci->Transmit + 1, Input->Data, Bytes);
    const MTK_STP_STATUS Sent = MtkStpFullTransmit(Hci->Link, MTK_BT_STP_CHANNEL, Hci->Transmit,
                                                  Bytes + 1U, Hci->NowMs);
    RtlSecureZeroMemory(Hci->Transmit, Bytes + 1U);
    if (Sent == MtkStpFull) return STATUS_DEVICE_BUSY;
    if (Sent != MtkStpOk) return BtHciFault(Hci, STATUS_IO_DEVICE_ERROR);
    *Written = Bytes;
    return STATUS_SUCCESS;
}

NTSTATUS MtkBtBthxRequest(ULONG Code, const void *Input, SIZE_T InputBytes,
                         void *Output, SIZE_T OutputBytes, SIZE_T *Returned) {
    BTHX_VERSION Version = {BTHX_DDI_VERSION_1};
    UCHAR Type;
    if (!Returned) return STATUS_INVALID_PARAMETER;
    *Returned = 0;
    switch (Code) {
    case IOCTL_BTHX_GET_VERSION:
        if (!Output || OutputBytes < sizeof(Version)) return STATUS_BUFFER_TOO_SMALL;
        RtlCopyMemory(Output, &Version, sizeof(Version));
        *Returned = sizeof(Version);
        return STATUS_SUCCESS;
    case IOCTL_BTHX_SET_VERSION:
        if (!Input || InputBytes < sizeof(Version)) return STATUS_BUFFER_TOO_SMALL;
        RtlCopyMemory(&Version, Input, sizeof(Version));
        return Version.Version == BTHX_DDI_VERSION_1 ? STATUS_SUCCESS : STATUS_NOT_SUPPORTED;
    case IOCTL_BTHX_QUERY_CAPABILITIES:
        if (!Output || OutputBytes < sizeof(BthxCapabilities)) return STATUS_BUFFER_TOO_SMALL;
        RtlCopyMemory(Output, &BthxCapabilities, sizeof(BthxCapabilities));
        *Returned = sizeof(BthxCapabilities);
        return STATUS_SUCCESS;
    case IOCTL_BTHX_READ_HCI:
        if (!Input || InputBytes < sizeof(Type)) return STATUS_BUFFER_TOO_SMALL;
        Type = *(const UCHAR *)Input;
        if (Type != HciPacketEvent && Type != HciPacketAclData) return STATUS_INVALID_PARAMETER;
        return Output && OutputBytes >= FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data) +
                   (Type == HciPacketEvent ? 257U : MTK_BT_MAX_ACL_BYTES) ?
               STATUS_PENDING : STATUS_BUFFER_TOO_SMALL;
    case IOCTL_BTHX_WRITE_HCI: {
        if (!Output || OutputBytes < sizeof(ULONG)) return STATUS_BUFFER_TOO_SMALL;
        const NTSTATUS Status = BtHciCheckWrite(Input, InputBytes);
        return Status == STATUS_SUCCESS ? STATUS_PENDING : Status;
    }
    default:
        return STATUS_INVALID_DEVICE_REQUEST;
    }
}
