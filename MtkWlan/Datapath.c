// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * NetAdapter data path of the station port: up to eight WMM TID TX queues,
 * one broadcast/multicast TX queue, and one RX queue of native 802.11 frames.
 *
 * TX: MtkWlanTransmit copies the frame into a core buffer, so a packet is
 * returned to the OS as soon as the core accepted (or the station dropped)
 * it. When the core takes none the queue stops at that packet and the
 * station's TransmitReady (MtkWlanTransmitSlots grew) notifies the queue
 * again. RX: frames the core delivers are queued in WLAN_DEVICE.Rx under the
 * core lock and copied into system-managed RX buffers here. While Rx is full
 * the core leaves them in its ring.
 */
#include "Device.h"
#include "../Tools/T70NetTx.h"

typedef struct {
    WLAN_DEVICE *Wlan;
    NET_RING_COLLECTION const *Rings;
    NET_EXTENSION Va;
    NET_EXTENSION Exemption;
    UCHAR WmmInfo;
    UCHAR Slot;
    UCHAR Frame[DATA_FRAME_MAX_TX_80211];
} WLAN_TXQ;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(WLAN_TXQ, WlanTxContext)

typedef struct {
    WLAN_DEVICE *Wlan;
    NET_RING_COLLECTION const *Rings;
    NET_EXTENSION Va;
} WLAN_RXQ;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(WLAN_RXQ, WlanRxContext)

EVT_PACKET_QUEUE_ADVANCE WlanTxAdvance;
EVT_PACKET_QUEUE_START WlanTxStart;
EVT_PACKET_QUEUE_SET_NOTIFICATION_ENABLED WlanTxSetNotification;
EVT_PACKET_QUEUE_CANCEL WlanTxCancel;
EVT_PACKET_QUEUE_ADVANCE WlanRxAdvance;
EVT_PACKET_QUEUE_SET_NOTIFICATION_ENABLED WlanRxSetNotification;
EVT_PACKET_QUEUE_CANCEL WlanRxCancel;
EVT_WDF_OBJECT_CONTEXT_CLEANUP WlanTxCleanup;
EVT_WDF_OBJECT_CONTEXT_CLEANUP WlanRxCleanup;

VOID WlanTxAdvance(NETPACKETQUEUE TxQueue)
{
    WLAN_TXQ *Queue = WlanTxContext(TxQueue);
    WLAN_DEVICE *Wlan = Queue->Wlan;
    NET_RING *Packets = NetRingCollectionGetPacketRing(Queue->Rings);
    NET_RING *Fragments = NetRingCollectionGetFragmentRing(Queue->Rings);
    BOOLEAN CoreTouched = FALSE;
    while (Packets->NextIndex != Packets->EndIndex) {
        NET_PACKET const *Packet = NetRingGetPacketAtIndex(Packets, Packets->NextIndex);
        if (!Packet->Ignore) {
            const UCHAR *View;
            ULONG Bytes = T70ViewTxPacket(Packet, Fragments, &Queue->Va, Queue->Frame, sizeof(Queue->Frame), &View);
            UCHAR Action = WifiExtensionGetExemptionAction(&Queue->Exemption, Packets->NextIndex)->ExemptionAction;
            WlanLockCore(Wlan);
            CoreTouched = TRUE;
            MTK_WLAN_STATUS Status = MtkWlanOk;
            if (Bytes) {
                Status = StationTransmit(&Wlan->Front.Station, View, Bytes, Action,
                                         Queue->WmmInfo, Packets->NextIndex);
            } else {
                Wlan->Front.Diag.TxDrops++;
            }
            WlanUnlockCore(Wlan);
            if (Status == MtkWlanBusy) {
                // Keep this packet; TransmitReady resumes.
                break;
            }
        }
        T70ReturnTxPacket(Packets, Fragments, Packet);
    }
    // Flush once per touched batch, outside the per-packet critical section.
    if (CoreTouched) {
        WlanLockCore(Wlan);
        WlanUnlockCoreAndFlush(Wlan);
    }
}

VOID WlanTxSetNotification(NETPACKETQUEUE TxQueue, BOOLEAN Enabled)
{
    WLAN_TXQ *Queue = WlanTxContext(TxQueue);
    WLAN_DEVICE *Wlan = Queue->Wlan;
    WlanLockCore(Wlan);
    if (Queue->Slot < WLAN_TX_DEMUX_QUEUES && Wlan->TxQueues[Queue->Slot] == TxQueue)
        Wlan->TxQueueNotify[Queue->Slot] = Enabled;
    // A core slot freed before the queue armed must not be lost.
    BOOLEAN Ready = !Wlan->Front.Station.TxBlocked || !FrontRunning(&Wlan->Front) ||
                    MtkWlanTransmitSlots(Wlan->Front.Core) != 0;
    WlanUnlockCore(Wlan);
    if (Enabled && Ready)
        NetTxQueueNotifyMoreCompletedPacketsAvailable(TxQueue);
}

VOID WlanTxStart(NETPACKETQUEUE TxQueue)
{
    WLAN_TXQ *Queue = WlanTxContext(TxQueue);
    const UINT8 WmmInfo = WifiTxQueueGetDemuxWmmInfo(TxQueue);
    /* WMM INFO is a 3-bit user priority. The extra B/M queue uses BE. */
    Queue->WmmInfo = WmmInfo < WLAN_WMM_TX_QUEUES ? WmmInfo : 0;
}

VOID WlanTxCancel(NETPACKETQUEUE TxQueue)
{
    WLAN_TXQ *Queue = WlanTxContext(TxQueue);
    NET_RING *Packets = NetRingCollectionGetPacketRing(Queue->Rings);
    NET_RING *Fragments = NetRingCollectionGetFragmentRing(Queue->Rings);
    // Nothing is in flight in the queue: the core owns copies. Return all.
    Packets->NextIndex = Packets->EndIndex;
    Packets->BeginIndex = Packets->EndIndex;
    Fragments->NextIndex = Fragments->EndIndex;
    Fragments->BeginIndex = Fragments->EndIndex;
}

VOID WlanTxCleanup(WDFOBJECT Object)
{
    WLAN_TXQ *Queue = WlanTxContext(Object);
    WLAN_DEVICE *Wlan = Queue->Wlan;
    WlanLockCore(Wlan);
    if (Queue->Slot < WLAN_TX_DEMUX_QUEUES && Wlan->TxQueues[Queue->Slot] == (NETPACKETQUEUE)Object) {
        Wlan->TxQueues[Queue->Slot] = NULL;
        Wlan->TxQueueNotify[Queue->Slot] = FALSE;
    }
    WlanUnlockCore(Wlan);
}

NTSTATUS WlanCreateTxQueue(NETADAPTER Adapter, NETTXQUEUE_INIT *Init)
{
    WLAN_DEVICE *Wlan = WlanAdapterContext(Adapter)->Wlan;
    WDF_OBJECT_ATTRIBUTES Attributes;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attributes, WLAN_TXQ);
    Attributes.EvtCleanupCallback = WlanTxCleanup;
    NET_PACKET_QUEUE_CONFIG Config;
    NET_PACKET_QUEUE_CONFIG_INIT(&Config, WlanTxAdvance, WlanTxSetNotification, WlanTxCancel);
    Config.EvtStart = WlanTxStart;
    NETPACKETQUEUE TxQueue;
    NTSTATUS Status = NetTxQueueCreate(Init, &Attributes, &Config, &TxQueue);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    WLAN_TXQ *Queue = WlanTxContext(TxQueue);
    Queue->Wlan = Wlan;
    Queue->Rings = NetTxQueueGetRingCollection(TxQueue);
    Queue->Slot = 0xffU;
    NET_EXTENSION_QUERY Query;
    NET_EXTENSION_QUERY_INIT(&Query, NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_NAME,
                             NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_VERSION_1, NetExtensionTypeFragment);
    NetTxQueueGetExtension(TxQueue, &Query, &Queue->Va);
    NET_EXTENSION_QUERY_INIT(&Query, NET_PACKET_EXTENSION_WIFI_EXEMPTION_ACTION_NAME,
                             NET_PACKET_EXTENSION_WIFI_EXEMPTION_ACTION_VERSION_1, NetExtensionTypePacket);
    NetTxQueueGetExtension(TxQueue, &Query, &Queue->Exemption);
    // The exemption action says which frames (EAPOL) go out unencrypted.
    if (!Queue->Va.Enabled || !Queue->Exemption.Enabled) {
        return STATUS_UNSUCCESSFUL;
    }
    WlanLockCore(Wlan);
    for (UCHAR Slot = 0; Slot < WLAN_TX_DEMUX_QUEUES; ++Slot) {
        if (!Wlan->TxQueues[Slot]) {
            Queue->Slot = Slot;
            Wlan->TxQueues[Slot] = TxQueue;
            Wlan->TxQueueNotify[Slot] = FALSE;
            break;
        }
    }
    const BOOLEAN Registered = Queue->Slot < WLAN_TX_DEMUX_QUEUES;
    WlanUnlockCore(Wlan);
    return Registered ? STATUS_SUCCESS : STATUS_DEVICE_CONFIGURATION_ERROR;
}

uint8_t *WlanReserveReceive(void *Context, uint32_t *Capacity)
{
    WLAN_DEVICE *Wlan = Context;
    if (!Wlan->RxQueue || Wlan->RxCount == WLAN_RX_SLOTS)
        return NULL;
    WLAN_RX_SLOT *Slot = &Wlan->Rx[(Wlan->RxHead + Wlan->RxCount) % WLAN_RX_SLOTS];
    *Capacity = sizeof(Slot->Data);
    return Slot->Data;
}

void WlanCommitReceive(void *Context, uint32_t Bytes)
{
    WLAN_DEVICE *Wlan = Context;
    WLAN_RX_SLOT *Slot = &Wlan->Rx[(Wlan->RxHead + Wlan->RxCount) % WLAN_RX_SLOTS];
    Slot->Bytes = (USHORT)Bytes;
    Wlan->RxCount++;
    Wlan->RxKick = TRUE;
}

BOOLEAN WlanReceiveFull(WLAN_DEVICE *Wlan)
{
    Wlan->RxHeld = Wlan->RxQueue && Wlan->RxCount == WLAN_RX_SLOTS;
    return Wlan->RxHeld;
}

/* No interrupt follows for the frames that waited (__nicRxReturnRFB). */
static VOID WlanRxResume(WLAN_DEVICE *Wlan)
{
    if (Wlan->RxHeld && FrontRunning(&Wlan->Front)) {
        KeInsertQueueDpc(&Wlan->ServiceDpc, NULL, NULL);
    }
    Wlan->RxHeld = FALSE;
}

VOID WlanRxAdvance(NETPACKETQUEUE RxQueue)
{
    WLAN_RXQ *Queue = WlanRxContext(RxQueue);
    WLAN_DEVICE *Wlan = Queue->Wlan;
    NET_RING *Packets = NetRingCollectionGetPacketRing(Queue->Rings);
    NET_RING *Fragments = NetRingCollectionGetFragmentRing(Queue->Rings);
    WlanLockCore(Wlan);
    // Buffers are filled by copy: every buffer handed to us is "posted".
    Fragments->NextIndex = Fragments->EndIndex;
    while (Wlan->RxCount && Packets->BeginIndex != Packets->EndIndex &&
           Fragments->BeginIndex != Fragments->NextIndex) {
        WLAN_RX_SLOT *Slot = &Wlan->Rx[Wlan->RxHead];
        NET_FRAGMENT *Fragment = NetRingGetFragmentAtIndex(Fragments, Fragments->BeginIndex);
        NET_FRAGMENT_VIRTUAL_ADDRESS const *Va =
            NetExtensionGetFragmentVirtualAddress(&Queue->Va, Fragments->BeginIndex);
        if (Va->VirtualAddress && Slot->Bytes <= Fragment->Capacity) {
            RtlCopyMemory(Va->VirtualAddress, Slot->Data, Slot->Bytes);
            Fragment->ValidLength = Slot->Bytes;
            Fragment->Offset = 0;
            NET_PACKET *Packet = NetRingGetPacketAtIndex(Packets, Packets->BeginIndex);
            RtlZeroMemory(Packet, sizeof(*Packet));
            Packet->FragmentIndex = Fragments->BeginIndex;
            Packet->FragmentCount = 1;
            Fragments->BeginIndex = NetRingIncrementIndex(Fragments, Fragments->BeginIndex);
            Packets->BeginIndex = NetRingIncrementIndex(Packets, Packets->BeginIndex);
        } else {
            Wlan->Front.Diag.RxDrops++;
        }
        Wlan->RxHead = (Wlan->RxHead + 1) % WLAN_RX_SLOTS;
        Wlan->RxCount--;
    }
    if (Wlan->RxCount < WLAN_RX_SLOTS) {
        WlanRxResume(Wlan);
    }
    WlanUnlockCore(Wlan);
}

VOID WlanRxSetNotification(NETPACKETQUEUE RxQueue, BOOLEAN Enabled)
{
    WLAN_DEVICE *Wlan = WlanRxContext(RxQueue)->Wlan;
    InterlockedExchange(&Wlan->RxNotify, Enabled ? 1 : 0);
    if (Enabled) {
        WlanLockCore(Wlan);
        BOOLEAN Pending = Wlan->RxCount != 0;
        WlanUnlockCore(Wlan);
        if (Pending) {
            NetRxQueueNotifyMoreReceivedPacketsAvailable(RxQueue);
        }
    }
}

VOID WlanRxCancel(NETPACKETQUEUE RxQueue)
{
    WLAN_RXQ *Queue = WlanRxContext(RxQueue);
    NET_RING *Packets = NetRingCollectionGetPacketRing(Queue->Rings);
    NET_RING *Fragments = NetRingCollectionGetFragmentRing(Queue->Rings);
    while (Packets->BeginIndex != Packets->EndIndex) {
        NetRingGetPacketAtIndex(Packets, Packets->BeginIndex)->Ignore = 1;
        Packets->BeginIndex = NetRingIncrementIndex(Packets, Packets->BeginIndex);
    }
    Fragments->NextIndex = Fragments->EndIndex;
    Fragments->BeginIndex = Fragments->EndIndex;
}

VOID WlanRxCleanup(WDFOBJECT Object)
{
    WLAN_DEVICE *Wlan = WlanRxContext(Object)->Wlan;
    WlanLockCore(Wlan);
    if (Wlan->RxQueue == (NETPACKETQUEUE)Object) {
        Wlan->RxQueue = NULL;
        Wlan->RxCount = 0;
        WlanRxResume(Wlan);
    }
    WlanUnlockCore(Wlan);
}

NTSTATUS WlanCreateRxQueue(NETADAPTER Adapter, NETRXQUEUE_INIT *Init)
{
    WLAN_DEVICE *Wlan = WlanAdapterContext(Adapter)->Wlan;
    WDF_OBJECT_ATTRIBUTES Attributes;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attributes, WLAN_RXQ);
    Attributes.EvtCleanupCallback = WlanRxCleanup;
    NET_PACKET_QUEUE_CONFIG Config;
    NET_PACKET_QUEUE_CONFIG_INIT(&Config, WlanRxAdvance, WlanRxSetNotification, WlanRxCancel);
    NETPACKETQUEUE RxQueue;
    NTSTATUS Status = NetRxQueueCreate(Init, &Attributes, &Config, &RxQueue);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    WLAN_RXQ *Queue = WlanRxContext(RxQueue);
    Queue->Wlan = Wlan;
    Queue->Rings = NetRxQueueGetRingCollection(RxQueue);
    NET_EXTENSION_QUERY Query;
    NET_EXTENSION_QUERY_INIT(&Query, NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_NAME,
                             NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_VERSION_1, NetExtensionTypeFragment);
    NetRxQueueGetExtension(RxQueue, &Query, &Queue->Va);
    if (!Queue->Va.Enabled) {
        return STATUS_UNSUCCESSFUL;
    }
    WlanLockCore(Wlan);
    Wlan->RxQueue = RxQueue;
    Wlan->RxHead = Wlan->RxCount = 0;
    WlanUnlockCore(Wlan);
    return STATUS_SUCCESS;
}
