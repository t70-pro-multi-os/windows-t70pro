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

static void BtHciWipeReceive(MTK_BT_HCI_TRANSPORT *Hci) {
    RtlSecureZeroMemory(Hci->Receive, sizeof(Hci->Receive));
    RtlSecureZeroMemory(&Hci->Events, sizeof(Hci->Events));
    RtlSecureZeroMemory(&Hci->Acl, sizeof(Hci->Acl));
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
    Hci->TxRemaining = Hci->PendingTxBytes = Hci->QueuedTxBytes = 0;
    Hci->QueueIfBusy = FALSE;
    RtlSecureZeroMemory(Hci->Transmit, sizeof(Hci->Transmit));
    BtHciWipeReceive(Hci);
    return STATUS_SUCCESS;
}

static MTK_BT_HCI_QUEUE *BtHciQueue(MTK_BT_HCI_TRANSPORT *Hci, UCHAR Type) {
    return Type == HciPacketEvent ? &Hci->Events : &Hci->Acl;
}

static BOOLEAN BtHciPublishPacket(MTK_BT_HCI_TRANSPORT *Hci) {
    MTK_BT_HCI_QUEUE *Queue;
    MTK_BT_HCI_PACKET *Packet;
    if (!Hci->Expected || Hci->Used != Hci->Expected) return TRUE;
    Queue = BtHciQueue(Hci, Hci->Receive[0]);
    if (Queue->Count == MTK_BT_PENDING_PACKETS) return FALSE;
    Packet = &Queue->Packets[(Queue->Head + Queue->Count) % MTK_BT_PENDING_PACKETS];
    Packet->Length = Hci->Used - 1;
    RtlCopyMemory(Packet->Bytes, Hci->Receive + 1, Packet->Length);
    Queue->Count++;
    RtlSecureZeroMemory(Hci->Receive, Hci->Used);
    Hci->Used = Hci->Expected = 0;
    return TRUE;
}

NTSTATUS MtkBtHciReceive(MTK_BT_HCI_TRANSPORT *Hci, ULONG Epoch,
                        const MTK_STP_FRAME *Frame, PULONG Consumed) {
    NTSTATUS Status = BtHciState(Hci, Epoch);
    if (!Consumed) return STATUS_INVALID_PARAMETER;
    *Consumed = 0;
    if (Status != STATUS_SUCCESS) return Status;
    if (!Frame || Frame->Length > MTK_STP_RX_MAX || (!Frame->Data && Frame->Length))
        return STATUS_INVALID_PARAMETER;
    if (Frame->Channel != MTK_BT_STP_CHANNEL) return STATUS_NOT_SUPPORTED;
    if (!BtHciPublishPacket(Hci)) return STATUS_DEVICE_BUSY;

    while (*Consumed < Frame->Length) {
        UCHAR Byte = Frame->Data[(*Consumed)++];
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
        if (!BtHciPublishPacket(Hci)) return STATUS_DEVICE_BUSY;
    }
    return STATUS_SUCCESS;
}

NTSTATUS MtkBtHciRead(MTK_BT_HCI_TRANSPORT *Hci, ULONG Epoch, UCHAR Type,
                     PBTHX_HCI_READ_WRITE_CONTEXT Output, SIZE_T OutputBytes,
                     SIZE_T *Returned) {
    MTK_BT_HCI_QUEUE *Queue;
    MTK_BT_HCI_PACKET *Packet;
    SIZE_T Bytes;
    NTSTATUS Status = BtHciState(Hci, Epoch);
    if (!Returned || !Output || (Type != HciPacketAclData && Type != HciPacketEvent))
        return STATUS_INVALID_PARAMETER;
    *Returned = 0;
    if (Status != STATUS_SUCCESS) return Status;
    Queue = BtHciQueue(Hci, Type);
    if (!Queue->Count) return STATUS_NO_MORE_ENTRIES;
    Packet = &Queue->Packets[Queue->Head];
    Bytes = FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data) + Packet->Length;
    if (OutputBytes < Bytes) return STATUS_BUFFER_TOO_SMALL;
    Output->Type = Type;
    Output->DataLen = Packet->Length;
    RtlCopyMemory(Output->Data, Packet->Bytes, Packet->Length);
    *Returned = Bytes;
    RtlSecureZeroMemory(Packet->Bytes, Packet->Length);
    Packet->Length = 0;
    Queue->Head = (Queue->Head + 1U) % MTK_BT_PENDING_PACKETS;
    Queue->Count--;
    (void)BtHciPublishPacket(Hci);
    return STATUS_SUCCESS;
}

static NTSTATUS PostHci(MTK_BT_HCI_TRANSPORT *Hci, ULONG Bytes)
{
    const ULONG Before = Hci->Btif->Count;
    const MTK_STP_STATUS Sent = MtkStpFullTransmit(Hci->Link, MTK_BT_STP_CHANNEL, Hci->Transmit,
                                                  Bytes + 1U, Hci->NowMs);
    if (Sent == MtkStpFull) return STATUS_DEVICE_BUSY;
    RtlSecureZeroMemory(Hci->Transmit, Bytes + 1U);
    if (Sent != MtkStpOk) return BtHciFault(Hci, STATUS_IO_DEVICE_ERROR);
    if (Hci->Btif->Count <= Before) return BtHciFault(Hci, STATUS_DATA_ERROR);
    Hci->TxRemaining = Hci->Btif->Count;
    Hci->PendingTxBytes = Bytes;
    return STATUS_SUCCESS;
}

NTSTATUS MtkBtHciWrite(MTK_BT_HCI_TRANSPORT *Hci, ULONG Epoch,
                      const BTHX_HCI_READ_WRITE_CONTEXT *Input, SIZE_T InputBytes,
                      PULONG Written) {
    const SIZE_T Offset = FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data);
    NTSTATUS Status = BtHciState(Hci, Epoch);
    if (!Written) return STATUS_INVALID_PARAMETER;
    *Written = 0;
    if (!Input || InputBytes < Offset) return STATUS_INVALID_PARAMETER;
    if (Status != STATUS_SUCCESS) return Status;
    UCHAR Type = Input->Type;
    ULONG Bytes = Input->DataLen;
    USHORT Header = BtHciHeaderBytes(Type);
    if ((Type != HciPacketCommand && Type != HciPacketAclData) ||
        Bytes < Header || Bytes > MTK_BT_MAX_ACL_BYTES || InputBytes - Offset < Bytes ||
        BtHciPacketBytes(Type, Input->Data, Header) != Bytes)
        return STATUS_INVALID_PARAMETER;

    if (Hci->QueuedTxBytes) return STATUS_DEVICE_BUSY;
    Hci->Transmit[0] = Type;
    RtlCopyMemory(Hci->Transmit + 1, Input->Data, Bytes);
    Status = PostHci(Hci, Bytes);
    if (Status == STATUS_DEVICE_BUSY) {
        if (Hci->QueueIfBusy) {
            Hci->QueuedTxBytes = Bytes;
            Status = STATUS_SUCCESS;
        } else {
            RtlSecureZeroMemory(Hci->Transmit, Bytes + 1U);
        }
    }
    if (Status == STATUS_SUCCESS) *Written = Bytes;
    return Status;
}

NTSTATUS MtkBtHciPostQueued(MTK_BT_HCI_TRANSPORT *Hci, ULONG Epoch)
{
    NTSTATUS Status = BtHciState(Hci, Epoch);
    if (Status != STATUS_SUCCESS) return Status;
    if (!Hci->QueuedTxBytes || Hci->TxRemaining) return STATUS_INVALID_DEVICE_STATE;
    Status = PostHci(Hci, Hci->QueuedTxBytes);
    if (Status != STATUS_DEVICE_BUSY) Hci->QueuedTxBytes = 0;
    return Status;
}

static MTK_BTIF_CORE *BtHciBtif(const MTK_BT_HCI_TRANSPORT *Hci) {
    if (!Hci->Link || !Hci->Btif || !Hci->Link->Context ||
        Hci->Link->Context != Hci->Btif || Hci->Link->Write != MtkBtifFullStpWrite ||
        !Hci->Btif->Running || !Hci->Btif->Owned)
        return NULL;
    return Hci->Btif;
}

NTSTATUS MtkBtBthxRequest(MTK_BT_HCI_TRANSPORT *Hci, ULONG Epoch, ULONG Code,
                         const void *Input, SIZE_T InputBytes,
                         void *Output, SIZE_T OutputBytes, SIZE_T *Returned) {
    NTSTATUS Status;
    MTK_BTIF_CORE *Btif;
    ULONG Written;
    UCHAR Type;
    SIZE_T Maximum;
    BTHX_VERSION Version = {BTHX_DDI_VERSION_1};

    if (!Returned) return STATUS_INVALID_PARAMETER;
    *Returned = 0;
    // The BTHX child receives these stateless requests before device start.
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
    default:
        break;
    }

    Status = BtHciState(Hci, Epoch);
    if (Status != STATUS_SUCCESS) return Status;
    Btif = BtHciBtif(Hci);
    if (!Btif) return STATUS_DEVICE_NOT_READY;
    if (Btif->Faulted) return STATUS_DEVICE_DATA_ERROR;
    switch (Code) {
    case IOCTL_BTHX_READ_HCI:
        if (!Input || InputBytes < sizeof(Type)) return STATUS_BUFFER_TOO_SMALL;
        Type = *(const UCHAR *)Input;
        if (Type != HciPacketEvent && Type != HciPacketAclData) return STATUS_INVALID_PARAMETER;
        Maximum = Type == HciPacketEvent ? 257U : MTK_BT_MAX_ACL_BYTES;
        if (!Output || OutputBytes < FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data) + Maximum)
            return STATUS_BUFFER_TOO_SMALL;
        return MtkBtHciRead(Hci, Epoch, Type, Output, OutputBytes, Returned);
    case IOCTL_BTHX_WRITE_HCI:
        if (!Output || OutputBytes < sizeof(ULONG)) return STATUS_BUFFER_TOO_SMALL;
        if (Hci->TxRemaining) return STATUS_DEVICE_BUSY;
        Status = MtkBtHciWrite(Hci, Epoch, Input, InputBytes, &Written);
        if (Status != STATUS_SUCCESS) return Status;
        // Completion waits until the accepted full-mode frame has left BTIF.
        return STATUS_PENDING;
    default:
        return STATUS_INVALID_DEVICE_REQUEST;
    }
}

static NTSTATUS BtHciTransmitState(MTK_BT_HCI_TRANSPORT *Hci, ULONG Epoch, PULONG Written) {
    NTSTATUS Status;
    if (!Written) return STATUS_INVALID_PARAMETER;
    *Written = 0;
    Status = BtHciState(Hci, Epoch);
    if (Status == STATUS_DEVICE_DATA_ERROR) Hci->TxRemaining = Hci->PendingTxBytes = 0;
    if (Status != STATUS_SUCCESS) return Status;
    return BtHciBtif(Hci) ? STATUS_SUCCESS : STATUS_DEVICE_NOT_READY;
}

static VOID BtHciTransmitted(MTK_BT_HCI_TRANSPORT *Hci, ULONG Transmitted, PULONG Written) {
    if (Hci->TxRemaining && Transmitted >= Hci->TxRemaining) {
        *Written = Hci->PendingTxBytes;
        Hci->TxRemaining = Hci->PendingTxBytes = 0;
    } else if (Hci->TxRemaining) {
        Hci->TxRemaining -= Transmitted;
    }
}

NTSTATUS MtkBtBthxService(MTK_BT_HCI_TRANSPORT *Hci, ULONG Epoch,
                         UCHAR *Rx, ULONG Capacity, MTK_BTIF_SERVICE *Service, PULONG Written) {
    MTK_BTIF_STATUS Result;
    NTSTATUS Status = BtHciTransmitState(Hci, Epoch, Written);
    if (Status != STATUS_SUCCESS) return Status;
    Result = MtkBtifService(Hci->Btif, Rx, Capacity, Service);
    if (Result == MtkBtifInvalid) return STATUS_INVALID_PARAMETER;
    if (Result != MtkBtifOk && Result != MtkBtifMore && Result != MtkBtifNotOurs) {
        Hci->TxRemaining = Hci->PendingTxBytes = 0;
        return BtHciFault(Hci, STATUS_IO_DEVICE_ERROR);
    }
    BtHciTransmitted(Hci, Service->Transmitted, Written);
    return STATUS_SUCCESS;
}

NTSTATUS MtkBtBthxAccount(MTK_BT_HCI_TRANSPORT *Hci, ULONG Epoch, ULONG Transmitted,
                         PULONG Written) {
    NTSTATUS Status = BtHciTransmitState(Hci, Epoch, Written);
    if (Status != STATUS_SUCCESS) return Status;
    BtHciTransmitted(Hci, Transmitted, Written);
    return STATUS_SUCCESS;
}

BOOLEAN MtkBtBthxCancelWrite(MTK_BT_HCI_TRANSPORT *Hci, ULONG Epoch) {
    if (!Hci || !Hci->Link || Hci->Epoch != Epoch) return FALSE;
    if (Hci->QueuedTxBytes) {
        RtlSecureZeroMemory(Hci->Transmit, Hci->QueuedTxBytes + 1U);
        Hci->QueuedTxBytes = 0;
        return TRUE;
    }
    if (!Hci->PendingTxBytes) return FALSE;
    Hci->PendingTxBytes = 0;
    return TRUE;
}
