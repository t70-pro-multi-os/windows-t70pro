/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Run the production MdmNet.c MBBCx/NetAdapterCx client driver on a model of
 * KMDF, NetAdapterCx, MBBCx and the private bus interface (MdmExecInterface.h). */
#define NDIS630 1
#include <ntddk.h>
#include <wdf.h>
#include <netadaptercx.h>
#include <net/virtualaddress.h>
#include <mbbcx.h>
#include "../MdmExecInterface.h"

#define CHECK(x) do { if (!(x)) return __LINE__; } while (0)
#define RUN(x) do { const int Line = (x); if (Line) return Line; } while (0)
#define MUST(x) do { if (!(x) && !Broken) Broken = __LINE__; } while (0)

#define NET_DEVICE ((WDFDEVICE)1)
#define NET_LOCK ((WDFWAITLOCK)2)
#define NET_ADAPTER ((NETADAPTER)3)
#define TEST_PACKET_QUEUE ((NETPACKETQUEUE)(ULONG_PTR)10)
#define TEST_MBB_REQ ((MBBREQUEST)(ULONG_PTR)11)

static int Broken;
static PFN_WDF_DRIVER_DEVICE_ADD Add;
static WDF_PNPPOWER_EVENT_CALLBACKS Pnp;
static MBB_DEVICE_CONFIG MbbCfg;
static PVOID TestDeviceContext, TestAdapterContext, TestQueueContext;
static BOOLEAN S0IdleAssigned, MbimParamsSet, Locked;
static unsigned Holds, Releases, RespNotifies, LinkUps, LinkDowns, TxNotices, RxNotices;
static unsigned BusRefs, BusAttaches, BusDetaches, BusActives, BusInactives, BusSyncs;
static BOOLEAN BusRadioWanted, BusTxRoom, BusRxReady;
static unsigned BusTxSent;
static const UCHAR *BusRxData;
static ULONG BusRxBytes;
static MDM_EXEC_CLIENT AttachedClient;
static PVOID AttachedCtx;
static NTSTATUS CompleteStatus;
static ULONG_PTR CompleteInfo;
static UCHAR ReqBuf[64];
static size_t ReqLen;
static BOOLEAN BusFetchMore;

static VOID BusRef(PVOID Ctx) { (void)Ctx; ++BusRefs; }
static VOID BusDeref(PVOID Ctx) { (void)Ctx; MUST(BusRefs > 0); --BusRefs; }

static NTSTATUS BusAttach(PVOID Ctx, ULONG Exec, const MDM_EXEC_CLIENT *Client,
                          PVOID ClientCtx, ULONG *OutMask)
{
    MUST(Ctx == (PVOID)0x1234 && Exec == 1 && Client && ClientCtx);
    ++BusAttaches;
    AttachedClient = *Client;
    AttachedCtx = ClientCtx;
    if (OutMask) *OutMask = 0;
    return STATUS_SUCCESS;
}
static VOID BusDetach(PVOID Ctx, ULONG Exec, PVOID ClientCtx)
{
    MUST(Ctx == (PVOID)0x1234 && Exec == 1 && ClientCtx == AttachedCtx);
    ++BusDetaches;
    RtlZeroMemory(&AttachedClient, sizeof(AttachedClient));
    AttachedCtx = NULL;
}
static VOID BusSetActive(PVOID Ctx, ULONG Exec, BOOLEAN Active)
{
    MUST(Ctx == (PVOID)0x1234 && Exec == 1);
    if (Active) ++BusActives; else ++BusInactives;
}
static NTSTATUS BusSubmit(PVOID Ctx, ULONG Exec, const void *Buf, size_t Bytes)
{
    MUST(Ctx == (PVOID)0x1234 && Exec == 1 && Buf == ReqBuf && Bytes == ReqLen);
    return STATUS_SUCCESS;
}
static NTSTATUS BusFetch(PVOID Ctx, ULONG Exec, void *Buf, size_t Cap, size_t *Bytes, BOOLEAN *More)
{
    MUST(Ctx == (PVOID)0x1234 && Exec == 1 && Buf == ReqBuf && Cap == sizeof(ReqBuf));
    *Bytes = 12;
    *More = BusFetchMore;
    return STATUS_SUCCESS;
}
static BOOLEAN BusSendPacket(PVOID Ctx, ULONG Exec, ULONG Local, const uint8_t *Packet, ULONG Bytes)
{
    MUST(Ctx == (PVOID)0x1234 && Exec == 1 && Local == 1 && Bytes == 20);
    MUST(Packet[0] == 0x45 && Packet[9] == 17 && Packet[19] == 0xab);
    if (!BusTxRoom) return FALSE;
    ++BusTxSent;
    return TRUE;
}
static ULONG BusReceivePacket(PVOID Ctx, ULONG Exec, ULONG Local, uint8_t *Packet, ULONG Cap)
{
    MUST(Ctx == (PVOID)0x1234 && Exec == 1 && Local == 1);
    if (!BusRxData || BusRxBytes > Cap) return 0;
    RtlCopyMemory(Packet, BusRxData, BusRxBytes);
    BusRxData = NULL;
    return BusRxBytes;
}
static BOOLEAN BusHasRxReady(PVOID Ctx, ULONG Exec, ULONG Local)
{
    MUST(Ctx == (PVOID)0x1234 && Exec == 1 && Local == 1);
    return BusRxReady;
}
static VOID BusLinkSync(PVOID Ctx, ULONG Exec, ULONG Local)
{
    MUST(Ctx == (PVOID)0x1234 && Exec == 1 && Local == 1);
    ++BusSyncs;
}
static BOOLEAN BusIsRadioWanted(PVOID Ctx, ULONG Exec)
{
    MUST(Ctx == (PVOID)0x1234 && Exec == 1);
    return BusRadioWanted;
}

/* ---- Kernel stubs ---- */
static KIRQL Irql(void) { return PASSIVE_LEVEL; }
static ULONG Print(ULONG C, ULONG L, ...) { (void)C; (void)L; return 0; }
static NTSTATUS Unexpected(void) { MUST(FALSE); return STATUS_NOT_IMPLEMENTED; }
static KIRQL Raise(PKSPIN_LOCK Lock) { MUST(!*Lock); *Lock = 1; return PASSIVE_LEVEL; }
static VOID Lower(PKSPIN_LOCK Lock, KIRQL Old) { MUST(*Lock && Old == PASSIVE_LEVEL); *Lock = 0; }
static VOID ClearLock(PKSPIN_LOCK Lock) { *Lock = 0; }

#define IMPORT(Name, Function) PVOID __imp_##Name = (PVOID)(Function)
IMPORT(DbgPrintEx, Print);
IMPORT(KeAcquireSpinLockRaiseToDpc, Raise);
IMPORT(KeGetCurrentIrql, Irql);
IMPORT(KeInitializeSpinLock, ClearLock);
IMPORT(KeReleaseSpinLock, Lower);

/* ---- Framework stubs ---- */
static NTSTATUS Succeed(void) { return STATUS_SUCCESS; }
static VOID NoOp(void) {}
static NTSTATUS DriverCreate(PVOID G, PDRIVER_OBJECT O, PCUNICODE_STRING P,
                             PWDF_OBJECT_ATTRIBUTES A, PWDF_DRIVER_CONFIG C)
{
    (void)G; (void)O; (void)P; (void)A;
    Add = C->EvtDriverDeviceAdd;
    return STATUS_SUCCESS;
}
static VOID SetPnp(PVOID G, PWDFDEVICE_INIT I, PWDF_PNPPOWER_EVENT_CALLBACKS C) { (void)G; (void)I; Pnp = *C; }
static NTSTATUS DevCreate(PVOID G, PWDFDEVICE_INIT *I, PWDF_OBJECT_ATTRIBUTES A, WDFDEVICE *D)
{
    (void)G; (void)I; (void)A;
    *D = NET_DEVICE;
    return STATUS_SUCCESS;
}
static NTSTATUS LockCreate(PVOID G, PWDF_OBJECT_ATTRIBUTES A, WDFWAITLOCK *L) { (void)G; (void)A; *L = NET_LOCK; return STATUS_SUCCESS; }
static NTSTATUS LockAcquire(PVOID G, WDFWAITLOCK L) { (void)G; MUST(L == NET_LOCK && !Locked); Locked = TRUE; return STATUS_SUCCESS; }
static VOID LockRelease(PVOID G, WDFWAITLOCK L) { (void)G; MUST(L == NET_LOCK && Locked); Locked = FALSE; }
static NTSTATUS AssignS0Idle(PVOID G, WDFDEVICE D, PWDF_DEVICE_POWER_POLICY_IDLE_SETTINGS S)
{
    (void)G;
    MUST(D == NET_DEVICE && S && S->IdleTimeout == 2000 && S->DxState == PowerDeviceD3);
    S0IdleAssigned = TRUE;
    return STATUS_SUCCESS;
}
static NTSTATUS RefIdle(PVOID G, WDFDEVICE D, BOOLEAN WaitForD0, PVOID T, LONG L, PCCH F)
{
    (void)G; (void)T; (void)L; (void)F;
    MUST(D == NET_DEVICE && !WaitForD0 && Locked && Holds == Releases);
    ++Holds;
    return STATUS_SUCCESS;
}
static VOID UnrefIdle(PVOID G, WDFDEVICE D, PVOID T, LONG L, PCCH F)
{
    (void)G; (void)T; (void)L; (void)F;
    MUST(D == NET_DEVICE && Locked && Holds == Releases + 1);
    ++Releases;
}
static NTSTATUS QueryBusIf(PVOID G, WDFDEVICE D, const GUID *Type, PINTERFACE Out,
                           USHORT Size, USHORT Version, PVOID Specific)
{
    (void)G; (void)Type; (void)Specific;
    MUST(D == NET_DEVICE && Size == sizeof(MDM_EXEC_INTERFACE) && Version == MDM_EXEC_INTERFACE_VERSION);
    MDM_EXEC_INTERFACE *If = (MDM_EXEC_INTERFACE *)Out;
    RtlZeroMemory(If, sizeof(*If));
    If->Header.Size = sizeof(*If);
    If->Header.Version = MDM_EXEC_INTERFACE_VERSION;
    If->Header.Context = (PVOID)0x1234;
    If->Header.InterfaceReference = BusRef;
    If->Header.InterfaceDereference = BusDeref;
    If->ExecIndex = 1;
    If->Attach = BusAttach;
    If->Detach = BusDetach;
    If->SetActive = BusSetActive;
    If->SubmitFragment = BusSubmit;
    If->FetchResponse = BusFetch;
    If->SendPacket = BusSendPacket;
    If->ReceivePacket = BusReceivePacket;
    If->HasRxReady = BusHasRxReady;
    If->RequestLinkSync = BusLinkSync;
    If->IsRadioWanted = BusIsRadioWanted;
    BusRef(If->Header.Context);
    return STATUS_SUCCESS;
}
static PVOID FASTCALL ContextOf(PVOID G, WDFOBJECT H, PCWDF_OBJECT_CONTEXT_TYPE_INFO T)
{
    (void)G; (void)T;
    if (H == NET_DEVICE) return TestDeviceContext;
    if (H == (WDFOBJECT)NET_ADAPTER) return TestAdapterContext;
    if (H == (WDFOBJECT)TEST_PACKET_QUEUE) return TestQueueContext;
    MUST(FALSE);
    return NULL;
}
static NTSTATUS MbbInit(PVOID G, WDFDEVICE D, PMBB_DEVICE_CONFIG C) { (void)G; MUST(D == NET_DEVICE); MbbCfg = *C; return STATUS_SUCCESS; }
static VOID MbbSetParams(PVOID G, WDFDEVICE D, PMBB_DEVICE_MBIM_PARAMETERS P)
{
    (void)G;
    MUST(D == NET_DEVICE && P && P->MaximumFragmentSize == MDM_CONTROL_MTU);
    MbimParamsSet = TRUE;
}
static VOID MbbRespAvail(PVOID G, WDFDEVICE D) { (void)G; MUST(D == NET_DEVICE); ++RespNotifies; }
static PVOID MbbGetBuf(PVOID G, MBBREQUEST R, size_t *Sz) { (void)G; MUST(R == TEST_MBB_REQ); *Sz = ReqLen; return ReqBuf; }
static VOID MbbComplete(PVOID G, MBBREQUEST R, NTSTATUS S) { (void)G; MUST(R == TEST_MBB_REQ); CompleteStatus = S; }
static VOID MbbCompleteInfo(PVOID G, MBBREQUEST R, NTSTATUS S, ULONG_PTR I)
{
    (void)G; MUST(R == TEST_MBB_REQ); CompleteStatus = S; CompleteInfo = I;
}
static VOID NetSetLink(PVOID G, NETADAPTER A, NET_ADAPTER_LINK_STATE *S)
{
    (void)G; MUST(A == NET_ADAPTER && S);
    if (S->MediaConnectState == MediaConnectStateConnected) ++LinkUps;
    else ++LinkDowns;
}
static VOID TxNotice(PVOID G, NETPACKETQUEUE Q) { (void)G; MUST(Q == TEST_PACKET_QUEUE); ++TxNotices; }
static VOID RxNotice(PVOID G, NETPACKETQUEUE Q) { (void)G; MUST(Q == TEST_PACKET_QUEUE); ++RxNotices; }

static WDFFUNC Kmdf[WdfFunctionTableNumEntries];
const WDFFUNC *WdfFunctions = Kmdf;
PWDF_DRIVER_GLOBALS WdfDriverGlobals;
BOOLEAN WdfClientVersionHigherThanFramework;
ULONG WdfStructureCount;
WDF_STRUCT_INFO WdfStructures;
NETFUNC NetFunctions[NetFunctionTableNumEntries];
PNET_DRIVER_GLOBALS NetDriverGlobals;
MBBFUNC MbbFunctions[MbbFunctionTableNumEntries];
PMBB_DRIVER_GLOBALS MbbDriverGlobals;

static void Bind(void)
{
#define ENTRY(Name, Function) {Wdf##Name##TableIndex, (WDFFUNC)(PVOID)(Function)}
    const struct { ULONG Index; WDFFUNC Function; } Table[] = {
        ENTRY(DriverCreate, DriverCreate), ENTRY(DeviceInitSetPnpPowerEventCallbacks, SetPnp),
        ENTRY(DeviceCreate, DevCreate), ENTRY(ObjectGetTypedContextWorker, ContextOf),
        ENTRY(WaitLockCreate, LockCreate), ENTRY(WaitLockAcquire, LockAcquire),
        ENTRY(WaitLockRelease, LockRelease), ENTRY(DeviceAssignS0IdleSettings, AssignS0Idle),
        ENTRY(DeviceStopIdleActual, RefIdle), ENTRY(DeviceResumeIdleActual, UnrefIdle),
        ENTRY(FdoQueryForInterface, QueryBusIf),
        ENTRY(ObjectReferenceActual, NoOp), ENTRY(ObjectDereferenceActual, NoOp),
    };
#undef ENTRY
    for (unsigned I = 0; I < RTL_NUMBER_OF(Kmdf); ++I) Kmdf[I] = (WDFFUNC)(PVOID)Unexpected;
    for (unsigned I = 0; I < RTL_NUMBER_OF(Table); ++I) Kmdf[Table[I].Index] = Table[I].Function;
    for (unsigned I = 0; I < RTL_NUMBER_OF(NetFunctions); ++I) NetFunctions[I] = (NETFUNC)(PVOID)Unexpected;
    for (unsigned I = 0; I < RTL_NUMBER_OF(MbbFunctions); ++I) MbbFunctions[I] = (MBBFUNC)(PVOID)Unexpected;
    NetFunctions[NetDeviceInitConfigTableIndex] = (NETFUNC)(PVOID)Succeed;
    NetFunctions[NetAdapterSetLinkStateTableIndex] = (NETFUNC)(PVOID)NetSetLink;
    NetFunctions[NetTxQueueNotifyMoreCompletedPacketsAvailableTableIndex] = (NETFUNC)(PVOID)TxNotice;
    NetFunctions[NetRxQueueNotifyMoreReceivedPacketsAvailableTableIndex] = (NETFUNC)(PVOID)RxNotice;
    MbbFunctions[MbbDeviceInitConfigTableIndex] = (MBBFUNC)(PVOID)Succeed;
    MbbFunctions[MbbDeviceInitializeTableIndex] = (MBBFUNC)(PVOID)MbbInit;
    MbbFunctions[MbbDeviceSetMbimParametersTableIndex] = (MBBFUNC)(PVOID)MbbSetParams;
    MbbFunctions[MbbDeviceResponseAvailableTableIndex] = (MBBFUNC)(PVOID)MbbRespAvail;
    MbbFunctions[MbbRequestGetBufferTableIndex] = (MBBFUNC)(PVOID)MbbGetBuf;
    MbbFunctions[MbbRequestCompleteTableIndex] = (MBBFUNC)(PVOID)MbbComplete;
    MbbFunctions[MbbRequestCompleteWithInformationTableIndex] = (MBBFUNC)(PVOID)MbbCompleteInfo;
}

#include "../MdmNet.c"

static MDM_NET_DEVICE ModelNet;

static int LifecycleAndMbim(void)
{
    TestDeviceContext = &ModelNet;
    CHECK(NT_SUCCESS(DriverEntry(NULL, NULL)) && NT_SUCCESS(Add(NULL, NULL)));
    CHECK(S0IdleAssigned && MbbCfg.SendMbimFragment == NetSendFragment);
    CHECK(NT_SUCCESS(Pnp.EvtDevicePrepareHardware(NET_DEVICE, NULL, NULL)));
    CHECK(BusRefs == 1 && BusAttaches == 1 && ModelNet.Bound && MbimParamsSet);
    CHECK(NT_SUCCESS(Pnp.EvtDeviceD0Entry(NET_DEVICE, WdfPowerDeviceD3)));
    CHECK(BusActives == 1 && ModelNet.Active);

    /* Bus -> Client callbacks */
    AttachedClient.ResponseAvailable(AttachedCtx);
    CHECK(RespNotifies == 1);
    BusRadioWanted = TRUE;
    AttachedClient.SetRadioHold(AttachedCtx);
    CHECK(Holds == 1 && Releases == 0 && ModelNet.RadioHeld);
    BusRadioWanted = FALSE;
    AttachedClient.SetRadioHold(AttachedCtx);
    CHECK(Holds == 1 && Releases == 1 && !ModelNet.RadioHeld);
    BusRadioWanted = TRUE;
    AttachedClient.SetRadioHold(AttachedCtx);
    CHECK(Holds == 2 && ModelNet.RadioHeld);

    /* Link state notification */
    ModelNet.Adapters[1] = NET_ADAPTER;
    AttachedClient.LinkStateChanged(AttachedCtx, 1, TRUE);
    AttachedClient.LinkStateChanged(AttachedCtx, 1, FALSE);
    CHECK(LinkUps == 1 && LinkDowns == 1);
    ModelNet.Adapters[1] = NULL;

    /* MBIM fragment round-trip including More=TRUE chaining */
    ReqLen = 16;
    NetSendFragment(NET_DEVICE, TEST_MBB_REQ);
    CHECK(CompleteStatus == STATUS_SUCCESS);
    ReqLen = sizeof(ReqBuf);
    BusFetchMore = TRUE;
    NetReceiveFragment(NET_DEVICE, TEST_MBB_REQ);
    CHECK(CompleteStatus == STATUS_SUCCESS && CompleteInfo == 12 && RespNotifies == 2);
    BusFetchMore = FALSE;

    /* D0Exit releases S0 idle hold automatically; ReleaseHardware detaches */
    CHECK(NT_SUCCESS(Pnp.EvtDeviceD0Exit(NET_DEVICE, WdfPowerDeviceD3)));
    CHECK(BusInactives == 1 && !ModelNet.Active && !ModelNet.RadioHeld && Holds == Releases);
    CHECK(NT_SUCCESS(Pnp.EvtDeviceReleaseHardware(NET_DEVICE, NULL)));
    CHECK(BusDetaches == 1 && BusRefs == 0 && !ModelNet.Bound);
    return Broken;
}

static int TxPackets(void)
{
    enum { Count = 4 };
    static union { NET_RING Ring; UCHAR Storage[sizeof(NET_RING) + Count * sizeof(NET_PACKET)]; } P;
    static union { NET_RING Ring; UCHAR Storage[sizeof(NET_RING) + Count * sizeof(NET_FRAGMENT)]; } F;
    static MDM_NET_QUEUE Queue;
    CHECK(NT_SUCCESS(Pnp.EvtDevicePrepareHardware(NET_DEVICE, NULL, NULL)));
    MDM_NET_ADAPTER Adapter = {&ModelNet, 1};
    NET_RING_COLLECTION Rings = {0};
    NET_RING *Packets = Rings.Rings[NetRingTypePacket] = &P.Ring;
    NET_RING *Fragments = Rings.Rings[NetRingTypeFragment] = &F.Ring;
    Packets->ElementStride = sizeof(NET_PACKET);
    Fragments->ElementStride = sizeof(NET_FRAGMENT);
    Packets->NumberOfElements = Fragments->NumberOfElements = Count;
    Packets->ElementIndexMask = Fragments->ElementIndexMask = Count - 1;
    Packets->BeginIndex = Packets->NextIndex = 3;
    Packets->EndIndex = 1;
    Fragments->BeginIndex = Fragments->NextIndex = 3;
    Fragments->EndIndex = 1;
    NET_PACKET *Ignored = NetRingGetPacketAtIndex(Packets, 3);
    Ignored->Ignore = 1;
    Ignored->FragmentIndex = 0;
    Ignored->FragmentCount = 1;
    NET_PACKET *Ip = NetRingGetPacketAtIndex(Packets, 0);
    Ip->FragmentIndex = 3;
    Ip->FragmentCount = 2;
    uint8_t First[12] = {0, 0, 0x45, 0, 0, 20, 0, 0, 0, 0, 64, 17};
    uint8_t Second[10] = {0};
    Second[9] = 0xab;
    NET_FRAGMENT_VIRTUAL_ADDRESS Va[Count] = {0};
    Va[3].VirtualAddress = First;
    Va[0].VirtualAddress = Second;
    NET_FRAGMENT *Part = NetRingGetFragmentAtIndex(Fragments, 3);
    Part->Offset = 2;
    Part->Capacity = sizeof(First);
    Part->ValidLength = 10;
    Part = NetRingGetFragmentAtIndex(Fragments, 0);
    Part->Capacity = Part->ValidLength = sizeof(Second);
    Queue.Adapter = &Adapter;
    Queue.Rings = &Rings;
    Queue.VirtualAddress.Enabled = TRUE;
    Queue.VirtualAddress.Reserved[0] = Va;
    Queue.VirtualAddress.Reserved[1] = (PVOID)(ULONG_PTR)sizeof(Va[0]);
    TestQueueContext = &Queue;
    ModelNet.TxQueues[1] = TEST_PACKET_QUEUE;
    BusTxRoom = FALSE;
    NetTxAdvance(TEST_PACKET_QUEUE);
    CHECK(!BusTxSent && Packets->BeginIndex == 0 && Packets->NextIndex == 0);
    CHECK(Fragments->BeginIndex == 3 && Fragments->NextIndex == 3);
    AttachedClient.NotifyQueues(AttachedCtx, 0, TRUE);
    NetTxNotify(TEST_PACKET_QUEUE, TRUE);
    CHECK(TxNotices == 1 && !ModelNet.TxArmed[1] && !ModelNet.TxProgress[0]);
    NetTxNotify(TEST_PACKET_QUEUE, TRUE);
    AttachedClient.NotifyQueues(AttachedCtx, 0, FALSE);
    CHECK(TxNotices == 1 && ModelNet.TxArmed[1]);
    AttachedClient.NotifyQueues(AttachedCtx, 0, TRUE);
    CHECK(TxNotices == 2 && !ModelNet.TxArmed[1] && !ModelNet.TxProgress[1]);
    NetTxNotify(TEST_PACKET_QUEUE, FALSE);
    BusTxRoom = TRUE;
    NetTxAdvance(TEST_PACKET_QUEUE);
    CHECK(BusTxSent == 1 && Packets->NextIndex == 1 && Packets->BeginIndex == 1);
    CHECK(Fragments->BeginIndex == 1 && Fragments->NextIndex == 1);
    Ignored = NetRingGetPacketAtIndex(Packets, 1);
    Ignored->Ignore = 1;
    Ignored->FragmentIndex = 2;
    Ignored->FragmentCount = 1;
    Packets->EndIndex = 2;
    NetTxAdvance(TEST_PACKET_QUEUE);
    CHECK(BusTxSent == 1 && Packets->NextIndex == 2 && Packets->BeginIndex == 2);
    CHECK(Fragments->BeginIndex == 1 && Fragments->NextIndex == 1);
    const UCHAR *View;
    CHECK(!T70ViewTxPacket(Ignored, Fragments, NULL, NULL, 0, &View));
    Ip->FragmentCount = 1;
    CHECK(T70ViewTxPacket(Ip, Fragments, &Queue.VirtualAddress, NULL, 10, &View) == 10 && View == First + 2);
    CHECK(!T70ViewTxPacket(Ip, Fragments, &Queue.VirtualAddress, NULL, 9, &View));
    Va[3].VirtualAddress = NULL;
    CHECK(!T70ViewTxPacket(Ip, Fragments, &Queue.VirtualAddress, NULL, 10, &View));
    Va[3].VirtualAddress = First;
    ModelNet.TxQueues[1] = NULL;
    Ip->FragmentCount = 2;
    CHECK(!T70ViewTxPacket(Ip, Fragments, &Queue.VirtualAddress, Queue.TxFrame, 19, &View));
    Part->Capacity = 9;
    CHECK(!T70ViewTxPacket(Ip, Fragments, &Queue.VirtualAddress, Queue.TxFrame, sizeof(Queue.TxFrame), &View));
    Part->Capacity = 10;
    Part->Offset = 11;
    CHECK(!T70ViewTxPacket(Ip, Fragments, &Queue.VirtualAddress, Queue.TxFrame, sizeof(Queue.TxFrame), &View));
    TestQueueContext = NULL;
    CHECK(NT_SUCCESS(Pnp.EvtDeviceReleaseHardware(NET_DEVICE, NULL)));
    return Broken;
}

static int RxPackets(void)
{
    enum { Count = 2 };
    static union { NET_RING Ring; UCHAR Storage[sizeof(NET_RING) + Count * sizeof(NET_PACKET)]; } P;
    static union { NET_RING Ring; UCHAR Storage[sizeof(NET_RING) + Count * sizeof(NET_FRAGMENT)]; } F;
    static MDM_NET_QUEUE Queue;
    static const UCHAR Ipv4[28] = {0x45, 0, 0, 28, [8] = 64, [9] = 17, [25] = 8};
    static const UCHAR Ipv6[40] = {0x60, [6] = 59, [7] = 64};
    const struct {const UCHAR *Data; ULONG Bytes;} Ip[] = {{Ipv4, sizeof(Ipv4)}, {Ipv6, sizeof(Ipv6)}};
    CHECK(NT_SUCCESS(Pnp.EvtDevicePrepareHardware(NET_DEVICE, NULL, NULL)));
    MDM_NET_ADAPTER Adapter = {&ModelNet, 1};
    NET_RING_COLLECTION Rings = {0};
    NET_RING *Packets = Rings.Rings[NetRingTypePacket] = &P.Ring;
    NET_RING *Fragments = Rings.Rings[NetRingTypeFragment] = &F.Ring;
    Packets->ElementStride = sizeof(NET_PACKET);
    Fragments->ElementStride = sizeof(NET_FRAGMENT);
    Packets->NumberOfElements = Fragments->NumberOfElements = Count;
    Packets->ElementIndexMask = Fragments->ElementIndexMask = Count - 1;
    UCHAR Buffer[64] = {0};
    NET_FRAGMENT_VIRTUAL_ADDRESS Va[Count] = {0};
    Queue.Adapter = &Adapter;
    Queue.Rings = &Rings;
    Queue.VirtualAddress.Enabled = TRUE;
    Queue.VirtualAddress.Reserved[0] = Va;
    Queue.VirtualAddress.Reserved[1] = (PVOID)(ULONG_PTR)sizeof(Va[0]);
    TestQueueContext = &Queue;
    BusRxReady = TRUE;
    NetRxNotify(TEST_PACKET_QUEUE, TRUE);
    CHECK(RxNotices == 1 && !ModelNet.RxArmed[1]);
    BusRxReady = FALSE;
    for (ULONG Index = 0; Index < RTL_NUMBER_OF(Ip); ++Index) {
        Packets->BeginIndex = Fragments->BeginIndex = Index;
        Packets->EndIndex = Fragments->EndIndex = NetRingIncrementIndex(Packets, Index);
        Va[Index].VirtualAddress = Buffer;
        NET_FRAGMENT *Fragment = NetRingGetFragmentAtIndex(Fragments, Index);
        Fragment->Capacity = sizeof(Buffer);
        Fragment->Offset = 3;
        NET_PACKET *Packet = NetRingGetPacketAtIndex(Packets, Index);
        RtlFillMemory(Packet, sizeof(*Packet), 0xff);
        BusRxData = Ip[Index].Data;
        BusRxBytes = Ip[Index].Bytes;
        NetRxAdvance(TEST_PACKET_QUEUE);
        CHECK(!BusRxData && Packets->BeginIndex == Packets->EndIndex && Fragments->BeginIndex == Fragments->EndIndex);
        CHECK(!Packet->Ignore && Packet->FragmentIndex == Index && Packet->FragmentCount == 1);
        CHECK(!Fragment->Offset && Fragment->ValidLength == BusRxBytes && !memcmp(Buffer, Ip[Index].Data, BusRxBytes));
        CHECK(Packet->Layout.Layer2Type == NetPacketLayer2TypeNull && !Packet->Layout.Layer2HeaderLength);
        CHECK(Packet->Layout.Layer3Type == NetPacketLayer3TypeUnspecified && !Packet->Layout.Layer3HeaderLength);
        CHECK(Packet->Layout.Layer4Type == NetPacketLayer4TypeUnspecified && !Packet->Layout.Layer4HeaderLength);
    }
    TestQueueContext = NULL;
    CHECK(NT_SUCCESS(Pnp.EvtDeviceReleaseHardware(NET_DEVICE, NULL)));
    return Broken;
}

int TestMain(void)
{
    Bind();
    RUN(LifecycleAndMbim());
    RUN(TxPackets());
    RUN(RxPackets());
    return Broken;
}
