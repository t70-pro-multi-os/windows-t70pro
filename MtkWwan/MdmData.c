/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "MdmDataIo.h"
#include "DpmaifDescriptor.h"

#define MDM_DATA_TAG 'dDkM'
#define RX_ENTRIES MTK_DPMAIF_V1_BAT_ENTRIES
#define TX_ENTRIES MTK_DPMAIF_V1_DRB_ENTRIES
#define PIT_ENTRIES MTK_DPMAIF_V1_PIT_ENTRIES
#define RX_NORMAL 0U
#define RX_FRAG 1U
#define CREDIT_PIT 2U
#define RX_BATCH 16U /* PIT entries between credits */
#define NO_PACKET MAXUINT16

/* dpmaif_reg_v1.h, non-MT6297, no early-metal workaround. Offsets are
 * relative to ACPI region 2 (AO) and region 3 (PD) of the modem. */
#define AO_PIT_PRODUCER 0x428U
#define PD_BAT_ADD 0x104U
#define PD_PIT_ADD 0x124U
#define ADD_FRAGMENT 0x00010000U
/* dpmaif_set_skb_data_to_smem_drb: pd_md_misc register and value that tell
 * the modem to read the shared uplink rings. */
#define MD_MISC_UPLINK 0x01cU
#define UPLINK_KICK 0x03U
#define UL_NORMAL 0U /* MD_HW_NORMAL_Q */
#define UL_HIGH 1U   /* MD_HW_HIGH_Q */

static const ULONG RxStride[] = {MTK_DPMAIF_V1_PKT_BUFFER_BYTES, MTK_DPMAIF_V1_FRG_BUFFER_BYTES};

/* The DPMAIF common buffers are uncached (_CCA 0): Device memory on Windows
 * ARM64. Bulk fills and copies go through RtlZeroDeviceMemory and
 * RtlCopyDeviceMemory (volatileaccessk.lib), never memset/memcpy, whose
 * unaligned tails and DC ZVA fault there. Descriptors use byte accessors. */
static NTSTATUS Allocate(MDM_DATA *D, uint32_t Stage, uint32_t Index, ULONG Bytes,
                         MTK_DPMAIF_COMMON_BUFFER *Buffer)
{
    D->AllocationStage = Stage;
    D->AllocationIndex = Index;
    D->AllocationBytes = Bytes;
    return MtkDpmaifWdmAllocateCommonBuffer(&D->Dma, Bytes, PAGE_SIZE, FALSE, Buffer);
}

NTSTATUS MdmDataPrepare(MDM_DATA *D, PDEVICE_OBJECT Pdo)
{
    if (D->Armed || D->Pool || D->Dma.Ready)
        return STATUS_DEVICE_BUSY;
    KeInitializeSpinLock(&D->Lock);
    ExInitializeFastMutex(&D->Service);
    D->Io = (MTK_DPMAIF_HW_IO){D, DpmaifRead32, DpmaifWrite32, PollStep};
    D->AllocationStage = MdmDataAllocatePool;
    D->AllocationIndex = 0;
    D->AllocationBytes = sizeof(*D->Pool);
    D->Pool = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*D->Pool), MDM_DATA_TAG);
    if (!D->Pool)
        return STATUS_INSUFFICIENT_RESOURCES;
    D->Queues = D->Pool->Queues;
    const ULONG MaxChunkBytes = MDM_RX_BUFFERS_PER_CHUNK * RxStride[RX_FRAG];
    D->AllocationStage = MdmDataAllocateAdapter;
    D->AllocationBytes = MaxChunkBytes;
    NTSTATUS Status = MtkDpmaifWdmDmaInitialize(&D->Dma, Pdo, MaxChunkBytes);
    if (NT_SUCCESS(Status))
        Status = Allocate(D, MdmDataAllocatePit, 0, PIT_ENTRIES * MTK_DPMAIF_V1_PIT_ENTRY_BYTES, &D->Pit);
    for (unsigned Kind = 0; NT_SUCCESS(Status) && Kind < 2; ++Kind)
        Status = Allocate(D, MdmDataAllocateBat, Kind, RX_ENTRIES * MTK_DPMAIF_V1_BAT_ENTRY_BYTES,
                          &D->Bat[Kind]);
    for (unsigned Queue = 0; NT_SUCCESS(Status) && Queue < MTK_DPMAIF_HW_TX_QUEUES; ++Queue)
        Status = Allocate(D, MdmDataAllocateDrb, Queue, TX_ENTRIES * MTK_DPMAIF_V1_DRB_ENTRY_BYTES,
                          &D->Drb[Queue]);
    /* BAT entries carry individual bus addresses. The payloads can live in
     * separate chunks while the hardware tables themselves stay contiguous. */
    for (unsigned Kind = 0; NT_SUCCESS(Status) && Kind < 2; ++Kind) {
        for (unsigned Chunk = 0; NT_SUCCESS(Status) && Chunk < MDM_RX_CHUNKS; ++Chunk) {
            Status = Allocate(D, MdmDataAllocateRx, Kind * MDM_RX_CHUNKS + Chunk,
                              MDM_RX_BUFFERS_PER_CHUNK * RxStride[Kind], &D->Rx[Kind][Chunk]);
        }
    }
    if (!NT_SUCCESS(Status)) {
        MdmDataRelease(D);
    } else {
        D->AllocationStage = D->AllocationIndex = D->AllocationBytes = 0;
    }
    return Status;
}

/* ccci_rpc_remap_queue selects MD_HW_IMS_Q (3). MT6789 has three
 * shared rings: dpmaif_tx_send_skb_to_smem uses the last ring for IMS.
 * Returning from IMS to normal keeps the explicit route (ioctl_or_rpc). */
#define UL_AUTOMATIC 0xffU
static void RemapQueue(void *Context, uint32_t Interface, uint32_t Queue)
{
    MDM_DATA *D = Context;
    KIRQL Irql;
    KeAcquireSpinLock(&D->Lock, &Irql);
    if (Queue == MDM_LHIF_AP_UL_Q1)
        D->UplinkQueue[Interface] = MDM_UL_QUEUES - 1U;
    else if (D->UplinkQueue[Interface] != UL_AUTOMATIC)
        D->UplinkQueue[Interface] = UL_NORMAL;
    KeReleaseSpinLock(&D->Lock, Irql);
}

/* dpmaif_tx_sw_solution_init and dpmaif_alloc_smem_to_drb: clear the region,
 * then publish the ring sizes. The caller runs before the modem starts. */
static BOOLEAN PrepareUplink(MDM_DATA *D, uint32_t *Bytes)
{
    MDM_CONTROL *C = D->Control;
    const MTK_MD_SMEM_REGION *R = C ? MtkMdSmemFind(&C->Layout, MTK_SMEM_USER_MD_DATA) : NULL;
    if (!R || !R->Mapped)
        return FALSE;
    *Bytes = R->Size;
    if (R->Size < sizeof(MDM_UL_SHARED) || !C->Shared.Va || R->Size > C->Runtime.SharedBytes ||
        R->ApAccess < C->Runtime.SharedBase ||
        R->ApAccess - C->Runtime.SharedBase > C->Runtime.SharedBytes - R->Size)
        return FALSE;
    D->Uplink = (MDM_UL_SHARED *)(C->Shared.Va + (size_t)(R->ApAccess - C->Runtime.SharedBase));
    D->UplinkBus = R->MdView;
    memset(D->UplinkQueue, UL_AUTOMATIC, sizeof(D->UplinkQueue));
    C->Rpc.QueueContext = D;
    C->Rpc.RemapQueue = RemapQueue;
    RtlZeroMemory(D->Uplink, R->Size);
    RtlZeroMemory(D->Ul, sizeof(D->Ul));
    for (unsigned Q = 0; Q < MDM_UL_QUEUES; ++Q)
        D->Uplink->Info[Q].Size = MDM_UL_ENTRIES;
    return TRUE;
}

/* Slot Index always points at its own buffer, so the table is written once. */
static MTK_DPMAIF_STATUS PostBat(MDM_DATA *D, unsigned Kind, uint32_t Index)
{
    const MTK_DPMAIF_COMMON_BUFFER *Chunk = &D->Rx[Kind][Index / MDM_RX_BUFFERS_PER_CHUNK];
    const uint32_t Offset = (Index % MDM_RX_BUFFERS_PER_CHUNK) * RxStride[Kind];
    MTK_DPMAIF_BAT Entry = {.BufferAddress = (uint64_t)Chunk->LogicalAddress.QuadPart + Offset};
    uint8_t *Table = D->Bat[Kind].VirtualAddress;
    return MtkDpmaifEncodeBat(&Entry, Table + Index * MTK_DPMAIF_V1_BAT_ENTRY_BYTES,
                              MTK_DPMAIF_V1_BAT_ENTRY_BYTES);
}

static MTK_DPMAIF_HW_EXEC_STATUS ApplyTrace(MDM_DATA *D, const MTK_DPMAIF_HW_OP *Plan,
                                          size_t Count, MDM_DATA_DIAG *Diag)
{
    Diag->Step = MdmDataDiagApplyPlan;
    Diag->PlanCount = (uint32_t)Count;
    MTK_DPMAIF_HW_EXEC_STATUS Result = MtkDpmaifApplyQueueInitPlanDiag(Plan, Count, &D->Io, &Diag->Exec);
    if (Diag->Exec.Index && Diag->Exec.Index <= Count)
        Diag->Operation = Plan[Diag->Exec.Index - 1U];
    Diag->Result = (uint32_t)Result;
    if (Result == MtkDpmaifHwExecSuccess)
        Diag->Step = MdmDataDiagComplete;
    return Result;
}

int MdmDataStart(MDM_DATA *D)
{
    MDM_DATA_DIAG *Diag = &D->StartDiag;
    RtlZeroMemory(Diag, sizeof(*Diag));
    if (D->Armed) {
        Diag->Step = MdmDataDiagAlreadyArmed;
        return -1;
    }
    if (!PrepareUplink(D, &Diag->Result)) {
        Diag->Step = MdmDataDiagUplink;
        return -1;
    }
    MTK_DPMAIF_QUEUE_CONFIG Config = {
        .PitAddress = (uint64_t)D->Pit.LogicalAddress.QuadPart, .PitEntries = PIT_ENTRIES,
        .RequestBatAddress = (uint64_t)D->Bat[RX_NORMAL].LogicalAddress.QuadPart,
        .RequestBatEntries = RX_ENTRIES, .RequestBatPostedEntries = RX_ENTRIES - 1,
        .FragmentBatAddress = (uint64_t)D->Bat[RX_FRAG].LogicalAddress.QuadPart,
        .FragmentBatEntries = RX_ENTRIES, .FragmentBatPostedEntries = RX_ENTRIES - 1,
        .FragmentEnabled = 1,
    };
    MTK_DPMAIF_HW_OP Plan[MTK_DPMAIF_HW_MAX_PLAN_OPS];
    size_t Count;
    RtlZeroDeviceMemory(D->Pit.VirtualAddress, D->Pit.Length);
    RtlZeroMemory(&D->Interrupt, sizeof(D->Interrupt));
    RtlZeroMemory(D->Credit, sizeof(D->Credit));
    D->PitRead = D->FaultStep = D->FaultDetail = D->Reached = 0;
    D->Packet = NO_PACKET;
    D->DropPacket = FALSE;
    D->Channel = 0;
    for (unsigned I = 0; I < MDM_MAX_SESSIONS; ++I)
        D->Queues[I].Read = D->Queues[I].Write = 0;
    for (D->FreePackets = 0; D->FreePackets < MDM_RX_PACKETS; ++D->FreePackets)
        D->Pool->Free[D->FreePackets] = D->FreePackets;
    InterlockedExchange(&D->PendingUl, 0);
    InterlockedExchange(&D->PendingDl, 0);
    InterlockedExchange(&D->MoreRx, 0);
    InterlockedExchange(&D->Failed, 0);
    for (unsigned I = 0; I < 2; ++I) {
        D->BatWrite[I] = RX_ENTRIES - 1;
        for (uint32_t Index = 0; Index < RX_ENTRIES; ++Index) {
            D->Taken[I][Index] = Index == RX_ENTRIES - 1;
            MTK_DPMAIF_STATUS Result = PostBat(D, I, Index);
            if (Result != MtkDpmaifSuccess) {
                Diag->Step = MdmDataDiagEncodeBat;
                Diag->Result = (uint32_t)Result;
                Diag->BatKind = I;
                Diag->BatIndex = Index;
                return -1;
            }
        }
    }
    for (unsigned I = 0; I < MTK_DPMAIF_HW_TX_QUEUES; ++I) {
        RtlZeroDeviceMemory(D->Drb[I].VirtualAddress, D->Drb[I].Length);
        Config.TxDrbAddress[I] = (uint64_t)D->Drb[I].LogicalAddress.QuadPart;
        Config.TxDrbEntries[I] = TX_ENTRIES;
    }
    Diag->Step = MdmDataDiagBuildPlan;
    Diag->Result = (uint32_t)MtkDpmaifV1BuildStartupPlan(&Config, Plan, RTL_NUMBER_OF(Plan), &Count);
    if (Diag->Result != MtkDpmaifRingSuccess)
        return -1;
    KeMemoryBarrier();
    D->Armed = TRUE;
    InterlockedExchange(&D->Online, 1);
    if (ApplyTrace(D, Plan, Count, Diag) != MtkDpmaifHwExecSuccess) {
        InterlockedExchange(&D->Online, 0);
        return -1;
    }
    return 0;
}

NTSTATUS MdmDataStop(MDM_DATA *D)
{
    MDM_DATA_DIAG *Diag = &D->StopDiag;
    RtlZeroMemory(Diag, sizeof(*Diag));
    Diag->BatKind = D->FaultStep;
    Diag->BatIndex = D->FaultDetail;
    KIRQL Irql;
    ExAcquireFastMutex(&D->Service);
    KeAcquireSpinLock(&D->Lock, &Irql);
    InterlockedExchange(&D->Online, 0);
    KeReleaseSpinLock(&D->Lock, Irql);
    ExReleaseFastMutex(&D->Service);
    if (!D->Armed) {
        Diag->Step = MdmDataDiagNotArmed;
        return STATUS_SUCCESS;
    }
    MTK_DPMAIF_HW_OP Plan[MTK_DPMAIF_HW_MAX_PLAN_OPS];
    size_t Count;
    Diag->Step = MdmDataDiagBuildPlan;
    Diag->Result = (uint32_t)MtkDpmaifV1BuildStopPlan(Plan, RTL_NUMBER_OF(Plan), &Count);
    if (Diag->Result != MtkDpmaifRingSuccess ||
        ApplyTrace(D, Plan, Count, Diag) != MtkDpmaifHwExecSuccess)
        return STATUS_DEVICE_HARDWARE_ERROR;
    D->Armed = FALSE;
    return STATUS_SUCCESS;
}

void MdmDataRelease(MDM_DATA *D)
{
    // A failed stop leaves the common buffers pinned while the engine can see them.
    if (!D->Armed) {
        for (unsigned I = 0; I < 2; ++I) {
            for (unsigned Chunk = 0; Chunk < MDM_RX_CHUNKS; ++Chunk)
                if (D->Rx[I][Chunk].VirtualAddress)
                    (void)MtkDpmaifWdmFreeCommonBuffer(&D->Dma, &D->Rx[I][Chunk]);
            if (D->Bat[I].VirtualAddress)
                (void)MtkDpmaifWdmFreeCommonBuffer(&D->Dma, &D->Bat[I]);
        }
        for (unsigned I = 0; I < MTK_DPMAIF_HW_TX_QUEUES; ++I)
            if (D->Drb[I].VirtualAddress)
                (void)MtkDpmaifWdmFreeCommonBuffer(&D->Dma, &D->Drb[I]);
        if (D->Pit.VirtualAddress)
            (void)MtkDpmaifWdmFreeCommonBuffer(&D->Dma, &D->Pit);
        if (D->Dma.Ready)
            (void)MtkDpmaifWdmDmaRelease(&D->Dma);
    }
    if (D->Control && D->Control->Rpc.QueueContext == D) {
        D->Control->Rpc.RemapQueue = NULL;
        D->Control->Rpc.QueueContext = NULL;
    }
    D->Uplink = NULL;
    D->Queues = NULL;
    if (D->Pool) {
        ExFreePoolWithTag(D->Pool, MDM_DATA_TAG);
        D->Pool = NULL;
    }
}

static BOOLEAN Fault(MDM_DATA *D, uint32_t Step, uint32_t Detail)
{
    if (!InterlockedExchange(&D->Failed, 1)) {
        D->FaultStep = Step;
        D->FaultDetail = Detail;
    }
    (void)MtkDpmaifV1MaskAll(&D->Io);
    return FALSE;
}

/* GSIV 273 is an exclusive level line. While the engine is armed its
 * registers are live, so an interrupt outside Online (stop in progress, a
 * failed start) masks every L2 source at the device and is claimed instead
 * of being re-delivered forever. Disarmed means the stop plan masked it. */
BOOLEAN MdmDataInterrupt(MDM_DATA *D)
{
    if (!D->Armed)
        return FALSE;
    if (!InterlockedCompareExchange(&D->Online, 0, 0))
        return MtkDpmaifV1MaskAll(&D->Io) == MtkDpmaifHwExecSuccess;
    MTK_DPMAIF_V1_ISR_RESULT Result;
    /* drv1_isr only logs UL errors, MD-not-ready and DL length or MTU errors:
     * the acknowledged status is not a reason to give up the engine. */
    if (MtkDpmaifV1ServiceInterrupt(&D->Io, &D->Interrupt, &Result) != MtkDpmaifHwExecSuccess ||
        Result.Masked) {
        (void)Fault(D, MdmDataFaultInterrupt, 0);
        return TRUE;
    }
    InterlockedOr(&D->PendingUl, Result.TxDoneQueues);
    if (Result.RxDone)
        InterlockedExchange(&D->PendingDl, 1);
    return Result.Claimed;
}

static BOOLEAN PublishCredits(MDM_DATA *D)
{
    static const struct { uint8_t Credit; uint16_t Offset; uint32_t Select; } Adds[] = {
        {RX_FRAG, PD_BAT_ADD, ADD_FRAGMENT}, {RX_NORMAL, PD_BAT_ADD, 0}, {CREDIT_PIT, PD_PIT_ADD, 0},
    };
    for (unsigned I = 0; I < RTL_NUMBER_OF(Adds); ++I) {
        uint32_t *Credit = &D->Credit[Adds[I].Credit];
        if (*Credit && !AddCount(D, Adds[I].Offset, Adds[I].Select | *Credit))
            return Fault(D, MdmDataFaultCredit, Adds[I].Offset);
        *Credit = 0;
    }
    return TRUE;
}

/* Length from the IP header, 0 for anything that is not a whole IPv4 or IPv6 packet. */
static ULONG IpBytes(const uint8_t *Data, ULONG Bytes)
{
    ULONG Total = 0;
    if (Bytes >= 20U && Data[0] >> 4 == 4 && (Data[0] & 0xfU) >= 5U) {
        Total = (ULONG)Data[2] << 8 | Data[3];
        if (Total < (Data[0] & 0xfU) * 4U)
            return 0;
    } else if (Bytes >= 40U && Data[0] >> 4 == 6) {
        Total = 40U + ((ULONG)Data[4] << 8 | Data[5]);
    }
    return Total <= Bytes ? Total : 0;
}

/* The engine returns buffers by id in any order. The slot at the write index
 * is always empty and goes back once the next one is too, as in
 * dpmaif_alloc_one_bat_check_next. A linear buffer starts a packet, fragments
 * continue it. The uncached reads of a batch take longer than a spin lock may
 * be held (25 us, MSDN "Introduction to Spin Locks"): copy without it. */
static BOOLEAN TakePayload(MDM_DATA *D, const MTK_DPMAIF_DATA_PIT *Pit)
{
    const unsigned Kind = Pit->BufferType ? RX_FRAG : RX_NORMAL;
    const uint32_t Id = Pit->BufferId;
    if (Id >= RX_ENTRIES || D->Taken[Kind][Id])
        return Fault(D, MdmDataFaultBuffer, Kind << 16 | Id);
    if (Kind == RX_NORMAL) {
        KIRQL Irql;
        KeAcquireSpinLock(&D->Lock, &Irql);
        if (D->Packet == NO_PACKET && D->FreePackets)
            D->Packet = D->Pool->Free[--D->FreePackets];
        KeReleaseSpinLock(&D->Lock, Irql);
        if (D->Packet != NO_PACKET)
            D->Pool->Packets[D->Packet].Length = 0;
        D->DropPacket = FALSE;
    }
    MDM_DATAGRAM *Packet = D->Packet == NO_PACKET ? NULL : &D->Pool->Packets[D->Packet];
    if (Packet && Pit->DataLength <= RxStride[Kind] && Pit->DataLength <= MDM_IP_MTU - Packet->Length) {
        const MTK_DPMAIF_COMMON_BUFFER *Chunk = &D->Rx[Kind][Id / MDM_RX_BUFFERS_PER_CHUNK];
        const uint32_t Offset = (Id % MDM_RX_BUFFERS_PER_CHUNK) * RxStride[Kind];
        RtlCopyDeviceMemory(Packet->Bytes + Packet->Length,
                            (const volatile uint8_t *)Chunk->VirtualAddress + Offset, Pit->DataLength);
        Packet->Length = (uint16_t)(Packet->Length + Pit->DataLength);
    } else {
        D->DropPacket = TRUE;
    }
    D->Taken[Kind][Id] = TRUE;
    for (uint32_t Next; Next = (D->BatWrite[Kind] + 1U) & (RX_ENTRIES - 1U), D->Taken[Kind][Next];
         D->BatWrite[Kind] = Next) {
        D->Taken[Kind][D->BatWrite[Kind]] = FALSE;
        ++D->Credit[Kind];
    }
    return TRUE;
}

static ULONG FinishPacket(MDM_DATA *D)
{
    MDM_DATAGRAM *Packet = D->Packet == NO_PACKET ? NULL : &D->Pool->Packets[D->Packet];
    const ULONG Bytes = Packet && !D->DropPacket ? IpBytes(Packet->Bytes, Packet->Length) : 0;
    ULONG Session = 0, Notify = 0;
    KIRQL Irql;
    KeAcquireSpinLock(&D->Lock, &Irql);
    while (Session < MDM_MAX_SESSIONS && (!D->Connected[Session] || D->Interface[Session] != D->Channel))
        ++Session;
    if (!Bytes || Session == MDM_MAX_SESSIONS) {
        D->Reached |= MdmDataRxDropped;
        ++D->RxDrops;
        D->DropPacket = TRUE;
    } else {
        MDM_RX_QUEUE *Queue = &D->Queues[Session];
        Packet->Length = (uint16_t)Bytes;
        Queue->Packets[Queue->Write] = D->Packet;
        Queue->Write = (Queue->Write + 1U) & (MDM_RX_SLOTS - 1U);
        D->Packet = NO_PACKET;
        D->Reached |= MdmDataReceived;
        ++D->RxPackets;
        D->RxOctets += Bytes;
        Notify = 1U << Session;
    }
    KeReleaseSpinLock(&D->Lock, Irql);
    return Notify;
}

static BOOLEAN ReadPitProducer(MDM_DATA *D, uint32_t *Producer)
{
    *Producer = MAXULONG;
    if (!DpmaifRead32(D, MtkDpmaifHwRegionAoUl, AO_PIT_PRODUCER, Producer) ||
        (*Producer &= 0xffffU) >= PIT_ENTRIES)
        return Fault(D, MdmDataFaultProducer, *Producer);
    KeMemoryBarrier();
    return TRUE;
}

/* dpmaif_rxq_start_read_from_pit. v1 ignores the message error bit, and the
 * channel of a message entry stays valid for the packets after it. */
static BOOLEAN ServiceRx(MDM_DATA *D, ULONG *Notify, BOOLEAN *More)
{
    uint32_t Producer;
    if (!ReadPitProducer(D, &Producer)) return FALSE;
    for (unsigned Budget = RX_BATCH; Budget && D->PitRead != Producer; --Budget) {
        MTK_DPMAIF_V1_PIT Pit;
        if (MtkDpmaifV1PeekPit(D->Pit.VirtualAddress, D->Pit.Length, D->PitRead, Producer,
                               &Pit) != MtkDpmaifSuccess)
            return Fault(D, MdmDataFaultPit, D->PitRead);
        if (Pit.Kind == MtkDpmaifRxMessage) {
            D->Channel = Pit.Entry.Message.ChannelId;
        } else {
            if (!TakePayload(D, &Pit.Entry.Data))
                return FALSE;
            if (!Pit.Continuation)
                *Notify |= FinishPacket(D);
        }
        D->PitRead = (D->PitRead + 1U) & (PIT_ENTRIES - 1U);
        ++D->Credit[CREDIT_PIT];
    }
    *More = D->PitRead != Producer;
    return TRUE;
}

/* dpmaif_smem_release_tx_buffer: Release follows the modem's Read index. */
static BOOLEAN ReleaseTx(MDM_DATA *D, BOOLEAN *Advanced)
{
    const uint64_t Now = KeQueryInterruptTime();
    for (unsigned Q = 0; Q < MDM_UL_QUEUES; ++Q) {
        MDM_UL_INFO *Info = &D->Uplink->Info[Q];
        const uint32_t Read = Info->Read, Release = D->Ul[Q].Release, Mask = MDM_UL_ENTRIES - 1U;
        if (Read > Mask || ((Read - Release) & Mask) > ((D->Ul[Q].Write - Release) & Mask))
            return Fault(D, MdmDataFaultUplink, Q << 16 | (Read & 0xffffU));
        if (Read != Release) {
            Info->Release = D->Ul[Q].Release = Read;
            D->Ul[Q].Since = Now;
            D->Reached |= MdmDataTaken;
            *Advanced = TRUE;
        } else if (Read != D->Ul[Q].Write && Now - D->Ul[Q].Since >= MDM_UL_STALL) {
            D->Reached |= MdmDataStalled;
        }
    }
    return TRUE;
}

static BOOLEAN CheckLateRx(MDM_DATA *D, BOOLEAN *More)
{
    uint32_t Producer;
    if (!ReadPitProducer(D, &Producer))
        return FALSE;
    *More = D->PitRead != Producer;
    if (*More) {
        KIRQL Irql;
        KeAcquireSpinLock(&D->Lock, &Irql);
        D->Reached |= MdmDataLateRx;
        KeReleaseSpinLock(&D->Lock, Irql);
    }
    return TRUE;
}

/* An arriving packet can share the masked interrupt with the last
 * batch. Match dpmaif_rxq_data_collect: return credits, acknowledge
 * QDONE only, then sample the producer again before unmasking. */
ULONG MdmDataService(MDM_DATA *D, BOOLEAN *TxAvailable)
{
    ULONG Notify = 0;
    BOOLEAN Good = TRUE, More = TRUE;
    *TxAvailable = FALSE;
    ExAcquireFastMutex(&D->Service);
    /* Only take ownership of interrupts that preceded our first scan.
     * A later ISR owns its mask until the next service pass. */
    const ULONG Dl = (ULONG)InterlockedExchange(&D->PendingDl, 0);
    for (uint32_t Seen = 0; Good && More && Seen < PIT_ENTRIES; Seen += RX_BATCH) {
        KIRQL Irql;
        KeAcquireSpinLock(&D->Lock, &Irql);
        Good = D->Online && !D->Failed && ReleaseTx(D, TxAvailable);
        KeReleaseSpinLock(&D->Lock, Irql);
        Good = Good && ServiceRx(D, &Notify, &More) && PublishCredits(D);
        if (Good && Dl && !More) {
            if (MtkDpmaifV1AckRxDone(&D->Io) != MtkDpmaifHwExecSuccess) {
                Good = Fault(D, MdmDataFaultMask, Dl);
                break;
            }
            Good = CheckLateRx(D, &More);
        }
    }
    if (Good) {
        const ULONG Ul = (ULONG)InterlockedExchange(&D->PendingUl, 0);
        if (Dl && More) InterlockedOr(&D->PendingDl, Dl);
        if (MtkDpmaifV1SetInterruptMask(&D->Io, Ul, More ? 0U : Dl, 0) != MtkDpmaifHwExecSuccess)
            Good = Fault(D, MdmDataFaultMask, 0);
        else if (Dl && !More)
            /* A packet may have appeared between our last read and
             * unmask. Arrange a follow-up even without a new edge. */
            Good = CheckLateRx(D, &More);
    }
    InterlockedExchange(&D->MoreRx, Good && More);
    ExReleaseFastMutex(&D->Service);
    return Notify;
}

/* Take the oldest datagram of a session off its queue. Lock held. */
static const MDM_DATAGRAM *PopPacket(MDM_DATA *D, MDM_RX_QUEUE *Queue)
{
    const uint16_t Index = Queue->Packets[Queue->Read];
    Queue->Read = (Queue->Read + 1U) & (MDM_RX_SLOTS - 1U);
    D->Pool->Free[D->FreePackets++] = Index;
    return &D->Pool->Packets[Index];
}

void MdmDataSetInterface(MDM_DATA *D, ULONG Session, ULONG Interface)
{
    KIRQL Irql;
    KeAcquireSpinLock(&D->Lock, &Irql);
    if (Session < MDM_MAX_SESSIONS)
        D->Interface[Session] = (uint8_t)Interface;
    KeReleaseSpinLock(&D->Lock, Irql);
}

void MdmDataSetSession(MDM_DATA *D, ULONG Session, BOOLEAN Connected)
{
    if (Session >= MDM_MAX_SESSIONS)
        return;
    KIRQL Irql;
    KeAcquireSpinLock(&D->Lock, &Irql);
    D->Connected[Session] = Connected;
    if (!Connected && D->Pool)
        while (D->Queues[Session].Read != D->Queues[Session].Write)
            (void)PopPacket(D, &D->Queues[Session]);
    KeReleaseSpinLock(&D->Lock, Irql);
}

/* ccmni_select_queue with ack_prio_en, its default: is_ack_skb sends a SYN, or
 * a segment without data, FIN and RST, to the high queue when it fits the
 * modem's 128-byte buffer less the 16-byte CCCI header. */
static unsigned SelectQueue(const uint8_t *Packet, ULONG Bytes)
{
    const BOOLEAN V6 = Packet[0] >> 4 == 6;
    const ULONG Ip = V6 ? 40U : (Packet[0] & 0xfU) * 4U;
    if (Bytes > 112U || Bytes < Ip + 20U || Packet[V6 ? 6 : 9] != 6U)
        return UL_NORMAL;
    const uint8_t Flags = Packet[Ip + 13U];
    return (Flags & 0x02U) || (!(Flags & 0x05U) && Bytes == Ip + (Packet[Ip + 12U] >> 4) * 4U) ?
           UL_HIGH : UL_NORMAL;
}

/* dpmaif_handle_skb_data and dpmaif_set_skb_data_to_smem_drb for a linear
 * packet: one message DRB and one data DRB. Only MdmTxBusy retains the packet for retry. */
MDM_TX_RESULT MdmDataSend(MDM_DATA *D, ULONG Session, const uint8_t *Packet, ULONG Bytes)
{
    KIRQL Irql;
    MDM_TX_RESULT Finished = MdmTxPosted;
    KeAcquireSpinLock(&D->Lock, &Irql);
    if (!D->Online || D->Failed || Session >= MDM_MAX_SESSIONS || !D->Connected[Session] ||
        !Bytes || Bytes > MDM_IP_MTU || IpBytes(Packet, Bytes) != Bytes) {
        D->Reached |= MdmDataTxDropped;
        ++D->TxDrops;
        Finished = MdmTxDiscarded;
        goto Exit;
    }
    /* ccmni_select_queue: a per-interface route overrides ACK priority. */
    const uint8_t Interface = D->Interface[Session];
    const unsigned Route = Interface < MDM_CCMNI_INTERFACES ? D->UplinkQueue[Interface] : UL_AUTOMATIC;
    const unsigned Q = Route == UL_AUTOMATIC ? SelectQueue(Packet, Bytes) : Route;
    const uint32_t Mask = MDM_UL_ENTRIES - 1U, Index = D->Ul[Q].Write, Slot = D->Ul[Q].Buffer;
    if (((D->Ul[Q].Release - Index - 1U) & Mask) < 2U) {
        Finished = MdmTxBusy;
        goto Exit;
    }
    uint8_t *Buffer = D->Uplink->Buffer[Q][Slot];
    const uint64_t Address = D->UplinkBus + (uint64_t)(Buffer - (uint8_t *)D->Uplink);
    const MTK_DPMAIF_TX_MESSAGE Msg = {.Type = 1, .Continuation = 1, .PacketLength = (uint16_t)Bytes,
                                       .ChannelId = D->Interface[Session]};
    const MTK_DPMAIF_TX_DATA Payload = {.DataLength = (uint16_t)Bytes, .DataAddress = Address,
                                        .AddressLow = (uint32_t)Address, .AddressExtension = (uint8_t)(Address >> 32)};
    (void)MtkDpmaifEncodeTxMessage(&Msg, D->Uplink->Drb[Q][Index], MTK_DPMAIF_V1_DRB_ENTRY_BYTES);
    (void)MtkDpmaifEncodeTxData(&Payload, D->Uplink->Drb[Q][(Index + 1U) & Mask], MTK_DPMAIF_V1_DRB_ENTRY_BYTES);
    RtlCopyMemory(Buffer, Packet, Bytes);
    KeMemoryBarrier();
    D->Ul[Q].Buffer = (Slot + 1U) & Mask;
    D->Uplink->Info[Q].Write = D->Ul[Q].Write = (Index + 2U) & Mask;
    (void)DpmaifWrite32(D, MtkDpmaifHwRegionPdMdMisc, MD_MISC_UPLINK, UPLINK_KICK);
    if (D->Ul[Q].Release == Index)
        D->Ul[Q].Since = KeQueryInterruptTime();
    D->Reached |= MdmDataSent;
    ++D->TxPackets;
    D->TxOctets += Bytes;
Exit:
    KeReleaseSpinLock(&D->Lock, Irql);
    return Finished;
}

ULONG MdmDataReceive(MDM_DATA *D, ULONG Session, uint8_t *Packet, ULONG Capacity)
{
    KIRQL Irql;
    ULONG Bytes = 0;
    KeAcquireSpinLock(&D->Lock, &Irql);
    if (D->Online && !D->Failed && Session < MDM_MAX_SESSIONS && D->Connected[Session]) {
        MDM_RX_QUEUE *Queue = &D->Queues[Session];
        if (Queue->Read != Queue->Write) {
            const MDM_DATAGRAM *Datagram = PopPacket(D, Queue);
            if (Datagram->Length <= Capacity) {
                Bytes = Datagram->Length;
                RtlCopyMemory(Packet, Datagram->Bytes, Bytes);
            } else {
                D->Reached |= MdmDataRxDropped;
                ++D->RxDrops;
            }
        }
    }
    KeReleaseSpinLock(&D->Lock, Irql);
    return Bytes;
}

void MdmDataGetSnapshot(MDM_DATA *D, MDM_DATA_SNAPSHOT *Snapshot)
{
    KIRQL Irql;
    KeAcquireSpinLock(&D->Lock, &Irql);
    *Snapshot = (MDM_DATA_SNAPSHOT){
        .Reached = D->Reached, .TxPackets = (uint32_t)D->TxPackets, .TxDrops = D->TxDrops,
        .RxPackets = (uint32_t)D->RxPackets, .RxDrops = D->RxDrops, .Channel = D->Channel,
    };
    for (unsigned Q = 0; Q < MDM_UL_QUEUES; ++Q) {
        Snapshot->UlWrite[Q] = D->Ul[Q].Write;
        Snapshot->UlRead[Q] = D->Ul[Q].Release;
    }
    for (unsigned Session = 0; Session < MDM_MAX_SESSIONS; ++Session) {
        Snapshot->Connected |= (uint32_t)(D->Connected[Session] != 0) << Session;
        Snapshot->Interface[Session] = D->Interface[Session];
    }
    KeReleaseSpinLock(&D->Lock, Irql);
}
