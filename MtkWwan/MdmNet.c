/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* MtkMdmNet.sys: Class=Net MBBCx + NetAdapterCx client FDO binding to the
 * sibling static child PDOs (MTKMDM\EXEC0 = SIM 1, MTKMDM\EXEC1 = SIM 2)
 * enumerated by the Class=System MtkMdm.sys bus parent (ACPI\HANA67B8). */
#define NDIS630 1
#include <ntddk.h>
#include <wdf.h>
#include <netadaptercx.h>
#include <net/virtualaddress.h>
#include <mbbcx.h>
#include "MdmExecInterface.h"
#include "../Tools/T70NetTx.h"
#define T70_TRACE_DRIVER "MtkMdmNet"
#define T70_TRACE_FAILURES_ONLY
#include "../Tools/T70DriverTrace.h"

typedef struct {
    WDFDEVICE Device;
    WDFWAITLOCK Lock;
    KSPIN_LOCK ObjectLock;
    MDM_EXEC_INTERFACE Bus;
    BOOLEAN Bound;
    BOOLEAN Active;
    BOOLEAN RadioHeld;
    NETADAPTER Adapters[MDM_EXEC_MAX_SESSIONS];
    NETPACKETQUEUE RxQueues[MDM_EXEC_MAX_SESSIONS], TxQueues[MDM_EXEC_MAX_SESSIONS];
    volatile LONG TxProgress[MDM_EXEC_MAX_SESSIONS];
    volatile LONG RxArmed[MDM_EXEC_MAX_SESSIONS], TxArmed[MDM_EXEC_MAX_SESSIONS];
} MDM_NET_DEVICE;

typedef struct {
    MDM_NET_DEVICE *Net;
    ULONG LocalSession;
} MDM_NET_ADAPTER;

typedef struct {
    MDM_NET_ADAPTER *Adapter;
    const NET_RING_COLLECTION *Rings;
    NET_EXTENSION VirtualAddress;
    BOOLEAN Rx;
    uint8_t TxFrame[MDM_EXEC_IP_MTU];
} MDM_NET_QUEUE;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(MDM_NET_DEVICE, NetDevice);
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(MDM_NET_ADAPTER, NetAdapterCtx);
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(MDM_NET_QUEUE, NetQueueCtx);

DRIVER_INITIALIZE DriverEntry;
static EVT_WDF_DRIVER_DEVICE_ADD NetAddDevice;
static EVT_WDF_DEVICE_PREPARE_HARDWARE NetPrepareHardware;
static EVT_WDF_DEVICE_RELEASE_HARDWARE NetReleaseHardware;
static EVT_WDF_DEVICE_D0_ENTRY NetD0Entry;
static EVT_WDF_DEVICE_D0_EXIT NetD0Exit;
static EVT_MBB_DEVICE_SEND_MBIM_FRAGMENT NetSendFragment;
static EVT_MBB_DEVICE_RECEIVE_MBIM_FRAGMENT NetReceiveFragment;
static EVT_MBB_DEVICE_SEND_DEVICE_SERVICE_SESSION_DATA NetSendService;
static EVT_MBB_DEVICE_CREATE_ADAPTER NetCreateAdapter;

static void SetLink(NETADAPTER Adapter, BOOLEAN Up)
{
    NET_ADAPTER_LINK_STATE State;
    if (Up)
        NET_ADAPTER_LINK_STATE_INIT(&State, NET_ADAPTER_LINK_SPEED_UNKNOWN, MediaConnectStateConnected,
                                    MediaDuplexStateUnknown, NetAdapterPauseFunctionTypeUnsupported,
                                    NetAdapterAutoNegotiationFlagNone);
    else
        NET_ADAPTER_LINK_STATE_INIT_DISCONNECTED(&State);
    NetAdapterSetLinkState(Adapter, &State);
}

static VOID ClientResponseAvailable(PVOID ClientCtx)
{
    MDM_NET_DEVICE *N = ClientCtx;
    if (N && N->Device)
        MbbDeviceResponseAvailable(N->Device);
}

static VOID ClientLinkStateChanged(PVOID ClientCtx, ULONG LocalSession, BOOLEAN Up)
{
    MDM_NET_DEVICE *N = ClientCtx;
    if (!N || LocalSession >= MDM_EXEC_MAX_SESSIONS)
        return;
    KIRQL Irql;
    KeAcquireSpinLock(&N->ObjectLock, &Irql);
    NETADAPTER Adapter = N->Adapters[LocalSession];
    if (Adapter)
        WdfObjectReference(Adapter);
    KeReleaseSpinLock(&N->ObjectLock, Irql);
    if (Adapter) {
        SetLink(Adapter, Up);
        WdfObjectDereference(Adapter);
    }
}

static VOID ClientNotifyQueues(PVOID ClientCtx, ULONG LocalRxMask, BOOLEAN Tx)
{
    MDM_NET_DEVICE *N = ClientCtx;
    if (!N)
        return;
    NETPACKETQUEUE Rx[MDM_EXEC_MAX_SESSIONS] = {0}, Send[MDM_EXEC_MAX_SESSIONS] = {0};
    KIRQL Irql;
    if (!Tx && !LocalRxMask)
        return;
    /* All sessions share uplink credits. Snapshot references once, then
     * notify outside the lock. Preserve progress for late TX arming. */
    KeAcquireSpinLock(&N->ObjectLock, &Irql);
    for (ULONG Local = 0; Local < MDM_EXEC_MAX_SESSIONS; ++Local) {
        if ((LocalRxMask & (1U << Local)) && InterlockedExchange(&N->RxArmed[Local], 0)) {
            Rx[Local] = N->RxQueues[Local];
            if (Rx[Local])
                WdfObjectReference(Rx[Local]);
        }
        if (Tx && N->TxQueues[Local]) {
            BOOLEAN Armed = InterlockedExchange(&N->TxArmed[Local], 0) != 0;
            InterlockedExchange(&N->TxProgress[Local], !Armed);
            if (Armed) {
                Send[Local] = N->TxQueues[Local];
                WdfObjectReference(Send[Local]);
            }
        }
    }
    KeReleaseSpinLock(&N->ObjectLock, Irql);
    for (ULONG Local = 0; Local < MDM_EXEC_MAX_SESSIONS; ++Local) {
        NETPACKETQUEUE RxQueue = Rx[Local], TxQueue = Send[Local];
        if (RxQueue) {
            NetRxQueueNotifyMoreReceivedPacketsAvailable(RxQueue);
            WdfObjectDereference(RxQueue);
        }
        if (TxQueue) {
            NetTxQueueNotifyMoreCompletedPacketsAvailable(TxQueue);
            WdfObjectDereference(TxQueue);
        }
    }
}

static VOID ClientSetRadioHold(PVOID ClientCtx)
{
    MDM_NET_DEVICE *N = ClientCtx;
    if (!N || !N->Lock)
        return;
    WdfWaitLockAcquire(N->Lock, NULL);
    const BOOLEAN Want = N->Bound && N->Active &&
                         N->Bus.IsRadioWanted(N->Bus.Header.Context, N->Bus.ExecIndex);
    if (Want != N->RadioHeld) {
        if (Want) {
            N->RadioHeld = NT_SUCCESS(WdfDeviceStopIdle(N->Device, FALSE));
        } else {
            N->RadioHeld = FALSE;
            WdfDeviceResumeIdle(N->Device);
        }
    }
    WdfWaitLockRelease(N->Lock);
}

static const MDM_EXEC_CLIENT NetClientCallbacks = {
    ClientResponseAvailable,
    ClientLinkStateChanged,
    ClientNotifyQueues,
    ClientSetRadioHold,
};

static VOID NetSendFragment(WDFDEVICE Device, MBBREQUEST Request)
{
    MDM_NET_DEVICE *N = NetDevice(Device);
    if (!N || !N->Bound) {
        MbbRequestComplete(Request, STATUS_DEVICE_NOT_READY);
        return;
    }
    size_t Bytes = 0;
    const void *Buffer = MbbRequestGetBuffer(Request, &Bytes);
    NTSTATUS Status = N->Bus.SubmitFragment(N->Bus.Header.Context, N->Bus.ExecIndex, Buffer, Bytes);
    MbbRequestComplete(Request, Status);
}

static VOID NetReceiveFragment(WDFDEVICE Device, MBBREQUEST Request)
{
    MDM_NET_DEVICE *N = NetDevice(Device);
    if (!N || !N->Bound) {
        MbbRequestCompleteWithInformation(Request, STATUS_DEVICE_NOT_READY, 0);
        return;
    }
    size_t Capacity = 0, Bytes = 0;
    BOOLEAN More = FALSE;
    void *Buffer = MbbRequestGetBuffer(Request, &Capacity);
    NTSTATUS Status = N->Bus.FetchResponse(N->Bus.Header.Context, N->Bus.ExecIndex, Buffer, Capacity, &Bytes, &More);
    MbbRequestCompleteWithInformation(Request, Status, NT_SUCCESS(Status) ? Bytes : 0);
    if (More)
        MbbDeviceResponseAvailable(Device);
}

static VOID NetSendService(WDFDEVICE Device, DSS_SESSION_ID Session, WDFMEMORY Memory)
{
    UNREFERENCED_PARAMETER(Device);
    UNREFERENCED_PARAMETER(Session);
    MbbDeviceSendDeviceServiceSessionDataComplete(Memory, STATUS_NOT_SUPPORTED);
}

static VOID NetTxAdvance(NETPACKETQUEUE Object)
{
    MDM_NET_QUEUE *Q = NetQueueCtx(Object);
    NET_RING *Packets = NetRingCollectionGetPacketRing(Q->Rings);
    NET_RING *Fragments = NetRingCollectionGetFragmentRing(Q->Rings);
    MDM_NET_ADAPTER *A = Q->Adapter;
    MDM_NET_DEVICE *N = A->Net;
    InterlockedExchange(&N->TxProgress[A->LocalSession], 0);
    while (Packets->NextIndex != Packets->EndIndex) {
        const NET_PACKET *Packet = NetRingGetPacketAtIndex(Packets, Packets->NextIndex);
        const UCHAR *View;
        ULONG Bytes = T70ViewTxPacket(Packet, Fragments, &Q->VirtualAddress, Q->TxFrame, sizeof(Q->TxFrame), &View);
        if (Bytes) {
            if (!N->Bound || !N->Bus.SendPacket(N->Bus.Header.Context, N->Bus.ExecIndex,
                                                A->LocalSession, View, Bytes))
                break;
        }
        T70ReturnTxPacket(Packets, Fragments, Packet);
    }
}

static VOID NetRxAdvance(NETPACKETQUEUE Object)
{
    MDM_NET_QUEUE *Q = NetQueueCtx(Object);
    NET_RING *Packets = NetRingCollectionGetPacketRing(Q->Rings);
    NET_RING *Fragments = NetRingCollectionGetFragmentRing(Q->Rings);
    MDM_NET_ADAPTER *A = Q->Adapter;
    MDM_NET_DEVICE *N = A->Net;
    Fragments->NextIndex = Fragments->EndIndex;
    while (Packets->BeginIndex != Packets->EndIndex && Fragments->BeginIndex != Fragments->NextIndex) {
        NET_FRAGMENT *F = NetRingGetFragmentAtIndex(Fragments, Fragments->BeginIndex);
        const NET_FRAGMENT_VIRTUAL_ADDRESS *Va = NetExtensionGetFragmentVirtualAddress(&Q->VirtualAddress,
                                                                                       Fragments->BeginIndex);
        if (!Va->VirtualAddress || !N->Bound)
            break;
        const ULONG Bytes = N->Bus.ReceivePacket(N->Bus.Header.Context, N->Bus.ExecIndex,
                                                 A->LocalSession, Va->VirtualAddress, (ULONG)F->Capacity);
        if (!Bytes)
            break;
        F->Offset = 0;
        F->ValidLength = Bytes;
        NET_PACKET *Packet = NetRingGetPacketAtIndex(Packets, Packets->BeginIndex);
        RtlZeroMemory(Packet, sizeof(*Packet));
        Packet->FragmentIndex = Fragments->BeginIndex;
        Packet->FragmentCount = 1;
        /* For raw IP with no header offloads, NetAdapterCx detects the IP
         * version from a Null L2 layout. Its L3 parser expects an unspecified
         * type and zero header length when it determines the layout. */
        Packet->Layout.Layer2Type = NetPacketLayer2TypeNull;
        Fragments->BeginIndex = NetRingIncrementIndex(Fragments, Fragments->BeginIndex);
        Packets->BeginIndex = NetRingIncrementIndex(Packets, Packets->BeginIndex);
    }
}

static VOID NetTxNotify(NETPACKETQUEUE Object, BOOLEAN Enabled)
{
    MDM_NET_ADAPTER *A = NetQueueCtx(Object)->Adapter;
    MDM_NET_DEVICE *N = A->Net;
    KIRQL Irql;
    KeAcquireSpinLock(&N->ObjectLock, &Irql);
    BOOLEAN Notify = Enabled && InterlockedExchange(&N->TxProgress[A->LocalSession], 0);
    InterlockedExchange(&N->TxArmed[A->LocalSession], Enabled && !Notify);
    KeReleaseSpinLock(&N->ObjectLock, Irql);
    if (Notify)
        NetTxQueueNotifyMoreCompletedPacketsAvailable(Object);
}

static VOID NetRxNotify(NETPACKETQUEUE Object, BOOLEAN Enabled)
{
    MDM_NET_ADAPTER *A = NetQueueCtx(Object)->Adapter;
    MDM_NET_DEVICE *N = A->Net;
    InterlockedExchange(&N->RxArmed[A->LocalSession], Enabled);
    if (Enabled && N->Bound &&
        N->Bus.HasRxReady(N->Bus.Header.Context, N->Bus.ExecIndex, A->LocalSession) &&
        InterlockedExchange(&N->RxArmed[A->LocalSession], 0))
        NetRxQueueNotifyMoreReceivedPacketsAvailable(Object);
}

static VOID NetTxCancel(NETPACKETQUEUE Object)
{
    const NET_RING_COLLECTION *Rings = NetQueueCtx(Object)->Rings;
    NET_RING *Packets = NetRingCollectionGetPacketRing(Rings);
    NET_RING *Fragments = NetRingCollectionGetFragmentRing(Rings);
    Packets->NextIndex = Packets->BeginIndex = Packets->EndIndex;
    Fragments->NextIndex = Fragments->BeginIndex = Fragments->EndIndex;
}

static VOID NetRxCancel(NETPACKETQUEUE Object)
{
    const NET_RING_COLLECTION *Rings = NetQueueCtx(Object)->Rings;
    NET_RING *Packets = NetRingCollectionGetPacketRing(Rings);
    NET_RING *Fragments = NetRingCollectionGetFragmentRing(Rings);
    while (Packets->BeginIndex != Packets->EndIndex) {
        NetRingGetPacketAtIndex(Packets, Packets->BeginIndex)->Ignore = 1;
        Packets->BeginIndex = NetRingIncrementIndex(Packets, Packets->BeginIndex);
    }
    Fragments->NextIndex = Fragments->BeginIndex = Fragments->EndIndex;
}

static VOID NetQueueCleanup(WDFOBJECT Object)
{
    MDM_NET_QUEUE *Q = NetQueueCtx(Object);
    if (!Q->Adapter)
        return;
    MDM_NET_DEVICE *N = Q->Adapter->Net;
    ULONG Local = Q->Adapter->LocalSession;
    KIRQL Irql;
    KeAcquireSpinLock(&N->ObjectLock, &Irql);
    NETPACKETQUEUE *Slot = Q->Rx ? &N->RxQueues[Local] : &N->TxQueues[Local];
    if (*Slot == (NETPACKETQUEUE)Object) {
        *Slot = NULL;
        if (Q->Rx)
            InterlockedExchange(&N->RxArmed[Local], 0);
        else {
            InterlockedExchange(&N->TxArmed[Local], 0);
            InterlockedExchange(&N->TxProgress[Local], 0);
        }
    }
    KeReleaseSpinLock(&N->ObjectLock, Irql);
}

static NTSTATUS NetInitQueue(NETADAPTER Adapter, NETPACKETQUEUE Queue, BOOLEAN Rx)
{
    MDM_NET_QUEUE *Q = NetQueueCtx(Queue);
    Q->Rx = Rx;
    Q->Rings = Rx ? NetRxQueueGetRingCollection(Queue) : NetTxQueueGetRingCollection(Queue);
    NET_EXTENSION_QUERY Query;
    NET_EXTENSION_QUERY_INIT(&Query, NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_NAME,
                             NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_VERSION_1, NetExtensionTypeFragment);
    if (Rx)
        NetRxQueueGetExtension(Queue, &Query, &Q->VirtualAddress);
    else
        NetTxQueueGetExtension(Queue, &Query, &Q->VirtualAddress);
    if (!Q->VirtualAddress.Enabled)
        return STATUS_NOT_SUPPORTED;
    MDM_NET_ADAPTER *A = NetAdapterCtx(Adapter);
    MDM_NET_DEVICE *N = A->Net;
    Q->Adapter = A;
    KIRQL Irql;
    KeAcquireSpinLock(&N->ObjectLock, &Irql);
    NETPACKETQUEUE *Slot = Rx ? &N->RxQueues[A->LocalSession] : &N->TxQueues[A->LocalSession];
    *Slot = Queue;
    KeReleaseSpinLock(&N->ObjectLock, Irql);
    return STATUS_SUCCESS;
}

static NTSTATUS NetCreateTx(NETADAPTER Adapter, NETTXQUEUE_INIT *Init)
{
    NET_PACKET_QUEUE_CONFIG Config;
    NET_PACKET_QUEUE_CONFIG_INIT(&Config, NetTxAdvance, NetTxNotify, NetTxCancel);
    WDF_OBJECT_ATTRIBUTES Attributes;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attributes, MDM_NET_QUEUE);
    Attributes.EvtCleanupCallback = NetQueueCleanup;
    NETPACKETQUEUE Queue;
    NTSTATUS Status = NetTxQueueCreate(Init, &Attributes, &Config, &Queue);
    return NT_SUCCESS(Status) ? NetInitQueue(Adapter, Queue, FALSE) : Status;
}

static NTSTATUS NetCreateRx(NETADAPTER Adapter, NETRXQUEUE_INIT *Init)
{
    NET_PACKET_QUEUE_CONFIG Config;
    NET_PACKET_QUEUE_CONFIG_INIT(&Config, NetRxAdvance, NetRxNotify, NetRxCancel);
    WDF_OBJECT_ATTRIBUTES Attributes;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attributes, MDM_NET_QUEUE);
    Attributes.EvtCleanupCallback = NetQueueCleanup;
    NETPACKETQUEUE Queue;
    NTSTATUS Status = NetRxQueueCreate(Init, &Attributes, &Config, &Queue);
    return NT_SUCCESS(Status) ? NetInitQueue(Adapter, Queue, TRUE) : Status;
}

static VOID NetAdapterCleanup(WDFOBJECT Object)
{
    MDM_NET_ADAPTER *A = NetAdapterCtx(Object);
    if (!A->Net)
        return;
    MDM_NET_DEVICE *N = A->Net;
    KIRQL Irql;
    KeAcquireSpinLock(&N->ObjectLock, &Irql);
    if (N->Adapters[A->LocalSession] == (NETADAPTER)Object)
        N->Adapters[A->LocalSession] = NULL;
    KeReleaseSpinLock(&N->ObjectLock, Irql);
}

static NTSTATUS NetCreateAdapter(WDFDEVICE Device, NETADAPTER_INIT *Init)
{
    MDM_NET_DEVICE *N = NetDevice(Device);
    if (!N || !N->Bound)
        return STATUS_DEVICE_NOT_READY;
    NET_ADAPTER_DATAPATH_CALLBACKS Datapath;
    NET_ADAPTER_DATAPATH_CALLBACKS_INIT(&Datapath, NetCreateTx, NetCreateRx);
    NetAdapterInitSetDatapathCallbacks(Init, &Datapath);
    WDF_OBJECT_ATTRIBUTES Attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attr, MDM_NET_ADAPTER);
    Attr.EvtCleanupCallback = NetAdapterCleanup;
    NETADAPTER Adapter;
    NTSTATUS Status = NetAdapterCreate(Init, &Attr, &Adapter);
    if (!NT_SUCCESS(Status))
        return Status;
    Status = MbbAdapterInitialize(Adapter);
    if (!NT_SUCCESS(Status))
        return Status;
    ULONG LocalSession = MbbAdapterGetSessionId(Adapter);
    if (LocalSession >= MDM_EXEC_MAX_SESSIONS)
        return STATUS_NOT_SUPPORTED;
    *NetAdapterCtx(Adapter) = (MDM_NET_ADAPTER){N, LocalSession};
    NET_ADAPTER_LINK_LAYER_CAPABILITIES Link;
    NET_ADAPTER_LINK_LAYER_CAPABILITIES_INIT(&Link, 50000000ULL, 150000000ULL);
    NetAdapterSetLinkLayerCapabilities(Adapter, &Link);
    NetAdapterSetLinkLayerMtuSize(Adapter, MDM_EXEC_IP_MTU);
    NET_ADAPTER_TX_CAPABILITIES Tx;
    NET_ADAPTER_TX_CAPABILITIES_INIT(&Tx, 1);
    NET_ADAPTER_RX_CAPABILITIES Rx;
    NET_ADAPTER_RX_CAPABILITIES_INIT_SYSTEM_MANAGED(&Rx, MDM_EXEC_IP_MTU, 1);
    NetAdapterSetDataPathCapabilities(Adapter, &Tx, &Rx);
    SetLink(Adapter, FALSE);
    KIRQL Irql;
    KeAcquireSpinLock(&N->ObjectLock, &Irql);
    if (N->Adapters[LocalSession]) {
        KeReleaseSpinLock(&N->ObjectLock, Irql);
        return STATUS_OBJECT_NAME_COLLISION;
    }
    N->Adapters[LocalSession] = Adapter;
    KeReleaseSpinLock(&N->ObjectLock, Irql);
    Status = NetAdapterStart(Adapter);
    if (NT_SUCCESS(Status))
        N->Bus.RequestLinkSync(N->Bus.Header.Context, N->Bus.ExecIndex, LocalSession);
    return Status;
}

static NTSTATUS NetPrepareHardware(WDFDEVICE Device, WDFCMRESLIST Raw, WDFCMRESLIST Translated)
{
    T70_TRACE_ENTRY();
    UNREFERENCED_PARAMETER(Raw);
    UNREFERENCED_PARAMETER(Translated);
    MDM_NET_DEVICE *N = NetDevice(Device);
    RtlZeroMemory(&N->Bus, sizeof(N->Bus));
    NTSTATUS Status = WdfFdoQueryForInterface(Device, &GUID_MTKMDM_EXEC_INTERFACE,
                                              (PINTERFACE)&N->Bus, sizeof(N->Bus),
                                              MDM_EXEC_INTERFACE_VERSION, NULL);
    if (!NT_SUCCESS(Status))
        return (NTSTATUS)T70_TRACE_RESULT(Status);
    if (N->Bus.Header.Version != MDM_EXEC_INTERFACE_VERSION || !N->Bus.Attach || !N->Bus.Detach ||
        !N->Bus.SetActive || !N->Bus.SubmitFragment || !N->Bus.FetchResponse ||
        !N->Bus.SendPacket || !N->Bus.ReceivePacket || !N->Bus.HasRxReady ||
        !N->Bus.RequestLinkSync || !N->Bus.IsRadioWanted) {
        if (N->Bus.Header.InterfaceDereference)
            N->Bus.Header.InterfaceDereference(N->Bus.Header.Context);
        RtlZeroMemory(&N->Bus, sizeof(N->Bus));
        return (NTSTATUS)T70_TRACE_RESULT(STATUS_DEVICE_CONFIGURATION_ERROR);
    }
    ULONG SessionMask = 0;
    Status = N->Bus.Attach(N->Bus.Header.Context, N->Bus.ExecIndex, &NetClientCallbacks, N, &SessionMask);
    if (!NT_SUCCESS(Status)) {
        if (N->Bus.Header.InterfaceDereference)
            N->Bus.Header.InterfaceDereference(N->Bus.Header.Context);
        RtlZeroMemory(&N->Bus, sizeof(N->Bus));
        return (NTSTATUS)T70_TRACE_RESULT(Status);
    }
    N->Bound = TRUE;
    MBB_DEVICE_MBIM_PARAMETERS Params;
    MBB_DEVICE_MBIM_PARAMETERS_INIT(&Params, MbbMbimVersion1Dot0, MDM_CONTROL_MTU,
                                     MbbMbimExtendedVersion1Dot0);
    MbbDeviceSetMbimParameters(Device, &Params);
    return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

static NTSTATUS NetD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE PreviousState)
{
    T70_TRACE_POWER(PreviousState);
    UNREFERENCED_PARAMETER(PreviousState);
    MDM_NET_DEVICE *N = NetDevice(Device);
    if (!N->Bound)
        return (NTSTATUS)T70_TRACE_RESULT(STATUS_DEVICE_NOT_READY);
    WdfWaitLockAcquire(N->Lock, NULL);
    N->Active = TRUE;
    WdfWaitLockRelease(N->Lock);
    N->Bus.SetActive(N->Bus.Header.Context, N->Bus.ExecIndex, TRUE);
    return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

static NTSTATUS NetD0Exit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE TargetState)
{
    T70_TRACE_POWER(TargetState);
    UNREFERENCED_PARAMETER(TargetState);
    MDM_NET_DEVICE *N = NetDevice(Device);
    if (N->Bound)
        N->Bus.SetActive(N->Bus.Header.Context, N->Bus.ExecIndex, FALSE);
    WdfWaitLockAcquire(N->Lock, NULL);
    N->Active = FALSE;
    if (N->RadioHeld) {
        N->RadioHeld = FALSE;
        WdfDeviceResumeIdle(N->Device);
    }
    WdfWaitLockRelease(N->Lock);
    return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

static NTSTATUS NetReleaseHardware(WDFDEVICE Device, WDFCMRESLIST Translated)
{
    T70_TRACE_ENTRY();
    UNREFERENCED_PARAMETER(Translated);
    MDM_NET_DEVICE *N = NetDevice(Device);
    if (N->Bound) {
        N->Bus.Detach(N->Bus.Header.Context, N->Bus.ExecIndex, N);
        N->Bound = FALSE;
        if (N->Bus.Header.InterfaceDereference)
            N->Bus.Header.InterfaceDereference(N->Bus.Header.Context);
        RtlZeroMemory(&N->Bus, sizeof(N->Bus));
    }
    return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

static NTSTATUS NetAddDevice(WDFDRIVER Driver, PWDFDEVICE_INIT Init)
{
    T70_TRACE_ENTRY();
    UNREFERENCED_PARAMETER(Driver);
    NTSTATUS Status = NetDeviceInitConfig(Init);
    if (NT_SUCCESS(Status))
        Status = MbbDeviceInitConfig(Init);
    if (!NT_SUCCESS(Status))
        return (NTSTATUS)T70_TRACE_RESULT(Status);

    WDF_PNPPOWER_EVENT_CALLBACKS Pnp;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&Pnp);
    Pnp.EvtDevicePrepareHardware = NetPrepareHardware;
    Pnp.EvtDeviceReleaseHardware = NetReleaseHardware;
    Pnp.EvtDeviceD0Entry = NetD0Entry;
    Pnp.EvtDeviceD0Exit = NetD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(Init, &Pnp);

    WDF_OBJECT_ATTRIBUTES Attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attr, MDM_NET_DEVICE);
    Attr.ExecutionLevel = WdfExecutionLevelPassive;
    Attr.SynchronizationScope = WdfSynchronizationScopeNone;
    WDFDEVICE Device;
    Status = WdfDeviceCreate(&Init, &Attr, &Device);
    if (!NT_SUCCESS(Status))
        return (NTSTATUS)T70_TRACE_RESULT(Status);

    MDM_NET_DEVICE *N = NetDevice(Device);
    N->Device = Device;
    KeInitializeSpinLock(&N->ObjectLock);

    WDF_OBJECT_ATTRIBUTES LockAttr;
    WDF_OBJECT_ATTRIBUTES_INIT(&LockAttr);
    LockAttr.ParentObject = Device;
    Status = WdfWaitLockCreate(&LockAttr, &N->Lock);
    if (!NT_SUCCESS(Status))
        return (NTSTATUS)T70_TRACE_RESULT(Status);

    MBB_DEVICE_CONFIG Mbb;
    MBB_DEVICE_CONFIG_INIT(&Mbb, NetSendFragment, NetReceiveFragment, NetSendService, NetCreateAdapter);
    Status = MbbDeviceInitialize(Device, &Mbb);
    if (!NT_SUCCESS(Status))
        return (NTSTATUS)T70_TRACE_RESULT(Status);

    WDF_DEVICE_POWER_POLICY_IDLE_SETTINGS Idle;
    WDF_DEVICE_POWER_POLICY_IDLE_SETTINGS_INIT(&Idle, IdleCannotWakeFromS0);
    Idle.IdleTimeout = 2000;
    Idle.DxState = PowerDeviceD3;
    Idle.UserControlOfIdleSettings = IdleDoNotAllowUserControl;
    Status = WdfDeviceAssignS0IdleSettings(Device, &Idle);
    return (NTSTATUS)T70_TRACE_RESULT(Status);
}

NTSTATUS DriverEntry(PDRIVER_OBJECT Driver, PUNICODE_STRING Registry)
{
    T70_TRACE_ENTRY();
    WDF_DRIVER_CONFIG Config;
    WDF_DRIVER_CONFIG_INIT(&Config, NetAddDevice);
    return (NTSTATUS)T70_TRACE_RESULT(WdfDriverCreate(Driver, Registry, WDF_NO_OBJECT_ATTRIBUTES, &Config, WDF_NO_HANDLE));
}

#undef T70_TRACE_FAILURES_ONLY
#undef T70_TRACE_DRIVER
