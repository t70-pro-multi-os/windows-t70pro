/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "MdmData.h"
#include "DpmaifDescriptor.h"

#define MDM_DATA_TAG 'dDkM'
#define RX_ENTRIES MTK_DPMAIF_V1_BAT_ENTRIES
#define TX_ENTRIES MTK_DPMAIF_V1_DRB_ENTRIES
#define PIT_ENTRIES MTK_DPMAIF_V1_PIT_ENTRIES
#define TX_SLOTS 128U
#define TX_STRIDE 1536U
#define RX_NORMAL 0U
#define RX_FRAG 1U
#define CREDIT_PIT 2U

/* dpmaif_reg_v1.h, non-MT6297, no early-metal workaround. Offsets are
 * relative to ACPI region 2 (AO) and region 3 (PD) of the modem. */
#define AO_PIT_PRODUCER 0x428U
#define PD_BAT_ADD 0x104U
#define PD_PIT_ADD 0x124U
#define PD_DRB_ADD 0x0b0U
#define PD_DRB_CONSUMER 0x060U
#define ADD_BUSY 0x80000000U
#define ADD_FRAGMENT 0x00010000U

static const ULONG RxStride[] = {MTK_DPMAIF_V1_PKT_BUFFER_BYTES, MTK_DPMAIF_V1_FRG_BUFFER_BYTES};

static int Read(void *Context, uint8_t Region, uint32_t Offset, uint32_t *Value)
{
    MDM_DATA *D = Context;
    if (Region >= RTL_NUMBER_OF(D->Registers) || !D->Registers[Region] ||
        Offset >= PAGE_SIZE || (Offset & 3U))
        return -1;
    *Value = READ_REGISTER_ULONG(D->Registers[Region] + Offset / sizeof(ULONG));
    return *Value == MAXULONG ? -1 : 0;
}

static int Write(void *Context, uint8_t Region, uint32_t Offset, uint32_t Value)
{
    MDM_DATA *D = Context;
    if (Region >= RTL_NUMBER_OF(D->Registers) || !D->Registers[Region] ||
        Offset >= PAGE_SIZE || (Offset & 3U))
        return -1;
    WRITE_REGISTER_ULONG(D->Registers[Region] + Offset / sizeof(ULONG), Value);
    return 0;
}

static int PollStep(void *Context)
{
    MDM_DATA *D = Context;
    return ++D->Polls < 100000U;
}

static NTSTATUS Allocate(MDM_DATA *D, ULONG Bytes, MTK_DPMAIF_COMMON_BUFFER *Buffer)
{
    return MtkDpmaifWdmAllocateCommonBuffer(&D->Dma, Bytes, PAGE_SIZE, FALSE, Buffer);
}

NTSTATUS MdmDataPrepare(MDM_DATA *D, PDEVICE_OBJECT Pdo)
{
    KeInitializeSpinLock(&D->Lock);
    D->Io = (MTK_DPMAIF_HW_IO){D, Read, Write, PollStep};
    D->Queues = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*D->Queues) * MDM_MAX_SESSIONS, MDM_DATA_TAG);
    if (!D->Queues)
        return STATUS_INSUFFICIENT_RESOURCES;
    NTSTATUS Status = MtkDpmaifWdmDmaInitialize(&D->Dma, Pdo, RX_ENTRIES * RxStride[RX_FRAG]);
    if (NT_SUCCESS(Status))
        Status = Allocate(D, PIT_ENTRIES * MTK_DPMAIF_V1_PIT_ENTRY_BYTES, &D->Pit);
    for (unsigned I = 0; NT_SUCCESS(Status) && I < 2; ++I) {
        Status = Allocate(D, RX_ENTRIES * MTK_DPMAIF_V1_BAT_ENTRY_BYTES, &D->Bat[I]);
        if (NT_SUCCESS(Status))
            Status = Allocate(D, RX_ENTRIES * RxStride[I], &D->Rx[I]);
    }
    for (unsigned I = 0; NT_SUCCESS(Status) && I < MTK_DPMAIF_HW_TX_QUEUES; ++I)
        Status = Allocate(D, TX_ENTRIES * MTK_DPMAIF_V1_DRB_ENTRY_BYTES, &D->Drb[I]);
    if (NT_SUCCESS(Status))
        Status = Allocate(D, TX_SLOTS * TX_STRIDE, &D->Tx);
    return Status;
}

static MTK_DPMAIF_STATUS PostBat(MDM_DATA *D, unsigned Kind, uint32_t Index, uint32_t Buffer)
{
    MTK_DPMAIF_BAT Entry = {
        .BufferAddress = (uint64_t)D->Rx[Kind].LogicalAddress.QuadPart + Buffer * RxStride[Kind],
    };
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
    RtlZeroMemory(D->Pit.VirtualAddress, D->Pit.Length);
    RtlZeroMemory(&D->Interrupt, sizeof(D->Interrupt));
    RtlZeroMemory(D->Credit, sizeof(D->Credit));
    D->TxRead = D->TxWrite = D->PitRead = D->AssembleBytes = 0;
    D->HaveMessage = D->DropPacket = FALSE;
    InterlockedExchange(&D->PendingUl, 0);
    InterlockedExchange(&D->PendingDl, 0);
    InterlockedExchange(&D->Failed, 0);
    for (unsigned I = 0; I < 2; ++I) {
        D->BatRead[I] = 0;
        D->BatWrite[I] = RX_ENTRIES - 1;
        for (uint32_t Index = 0; Index < RX_ENTRIES; ++Index) {
            MTK_DPMAIF_STATUS Result = PostBat(D, I, Index, Index);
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
        RtlZeroMemory(D->Drb[I].VirtualAddress, D->Drb[I].Length);
        Config.TxDrbAddress[I] = (uint64_t)D->Drb[I].LogicalAddress.QuadPart;
        Config.TxDrbEntries[I] = TX_ENTRIES;
    }
    Diag->Step = MdmDataDiagBuildPlan;
    Diag->Result = (uint32_t)MtkDpmaifV1BuildStartupPlan(&Config, Plan, RTL_NUMBER_OF(Plan), &Count);
    if (Diag->Result != MtkDpmaifRingSuccess)
        return -1;
    KeMemoryBarrier();
    D->Polls = 0;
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
    KIRQL Irql;
    KeAcquireSpinLock(&D->Lock, &Irql);
    InterlockedExchange(&D->Online, 0);
    KeReleaseSpinLock(&D->Lock, Irql);
    if (!D->Armed) {
        Diag->Step = MdmDataDiagNotArmed;
        return STATUS_SUCCESS;
    }
    MTK_DPMAIF_HW_OP Plan[MTK_DPMAIF_HW_MAX_PLAN_OPS];
    size_t Count;
    D->Polls = 0;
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
            if (D->Rx[I].VirtualAddress)
                (void)MtkDpmaifWdmFreeCommonBuffer(&D->Dma, &D->Rx[I]);
            if (D->Bat[I].VirtualAddress)
                (void)MtkDpmaifWdmFreeCommonBuffer(&D->Dma, &D->Bat[I]);
        }
        for (unsigned I = 0; I < MTK_DPMAIF_HW_TX_QUEUES; ++I)
            if (D->Drb[I].VirtualAddress)
                (void)MtkDpmaifWdmFreeCommonBuffer(&D->Dma, &D->Drb[I]);
        if (D->Pit.VirtualAddress)
            (void)MtkDpmaifWdmFreeCommonBuffer(&D->Dma, &D->Pit);
        if (D->Tx.VirtualAddress)
            (void)MtkDpmaifWdmFreeCommonBuffer(&D->Dma, &D->Tx);
        if (D->Dma.Ready)
            (void)MtkDpmaifWdmDmaRelease(&D->Dma);
    }
    if (D->Queues) {
        ExFreePoolWithTag(D->Queues, MDM_DATA_TAG);
        D->Queues = NULL;
    }
}

BOOLEAN MdmDataInterrupt(MDM_DATA *D)
{
    if (!InterlockedCompareExchange(&D->Online, 0, 0))
        return FALSE;
    MTK_DPMAIF_V1_ISR_RESULT Result;
    if (MtkDpmaifV1ServiceInterrupt(&D->Io, &D->Interrupt, &Result) != MtkDpmaifHwExecSuccess) {
        InterlockedExchange(&D->Failed, 1);
        return FALSE;
    }
    InterlockedOr(&D->PendingUl, Result.TxDoneQueues);
    if (Result.RxDone)
        InterlockedExchange(&D->PendingDl, 1);
    if (Result.Masked || (Result.UlStatus & ~MTK_DPMAIF_V1_UL_QDONE_MASK) ||
        (Result.DlStatus & ~MTK_DPMAIF_V1_DL_QDONE_MASK))
        InterlockedExchange(&D->Failed, 1);
    return Result.Claimed != 0;
}

static BOOLEAN Doorbell(MDM_DATA *D, uint32_t Offset, uint32_t Count, uint32_t Select)
{
    uint32_t Value;
    if (Read(D, MtkDpmaifHwRegionPdUl, Offset, &Value) || (Value & ADD_BUSY))
        return FALSE;
    KeMemoryBarrier();
    return Write(D, MtkDpmaifHwRegionPdUl, Offset, ADD_BUSY | Select | Count) == 0;
}

static void PublishCredits(MDM_DATA *D)
{
    if (D->Credit[RX_FRAG] && Doorbell(D, PD_BAT_ADD, D->Credit[RX_FRAG], ADD_FRAGMENT))
        D->Credit[RX_FRAG] = 0;
    if (D->Credit[RX_NORMAL] && Doorbell(D, PD_BAT_ADD, D->Credit[RX_NORMAL], 0))
        D->Credit[RX_NORMAL] = 0;
    if (D->Credit[CREDIT_PIT] && Doorbell(D, PD_PIT_ADD, D->Credit[CREDIT_PIT], 0))
        D->Credit[CREDIT_PIT] = 0;
}

static BOOLEAN CheckIp(const uint8_t *Data, ULONG Bytes)
{
    if (Bytes < 20U || Bytes > MDM_IP_MTU)
        return FALSE;
    ULONG Field = (ULONG)Data[2] << 8 | Data[3];
    if ((Data[0] >> 4) == 4)
        return (Data[0] & 0xfU) >= 5 && (Data[0] & 0xfU) * 4U <= Bytes && Field == Bytes;
    Field = (ULONG)Data[4] << 8 | Data[5];
    return (Data[0] >> 4) == 6 && Bytes >= 40U && Field == Bytes - 40U;
}

static BOOLEAN CollectPayload(MDM_DATA *D, const MTK_DPMAIF_DATA_PIT *Payload)
{
    const unsigned Kind = Payload->BufferType ? RX_FRAG : RX_NORMAL;
    uint32_t Id = Payload->BufferId;
    if (Id >= RX_ENTRIES || Id != D->BatRead[Kind])
        return FALSE;
    MTK_DPMAIF_BAT Entry;
    const uint8_t *Table = D->Bat[Kind].VirtualAddress;
    if (MtkDpmaifDecodeBat(Table + Id * MTK_DPMAIF_V1_BAT_ENTRY_BYTES, MTK_DPMAIF_V1_BAT_ENTRY_BYTES,
                           &Entry) != MtkDpmaifSuccess)
        return FALSE;
    const uint64_t Base = (uint64_t)D->Rx[Kind].LogicalAddress.QuadPart, Bus = Payload->DataAddress;
    if (Bus < Entry.BufferAddress || Bus - Entry.BufferAddress >= RxStride[Kind] ||
        !Payload->DataLength || Payload->DataLength > RxStride[Kind] - (Bus - Entry.BufferAddress) ||
        Entry.BufferAddress < Base || Entry.BufferAddress - Base >= D->Rx[Kind].Length)
        return FALSE;
    if (!D->DropPacket && Payload->DataLength <= sizeof(D->Assemble) - D->AssembleBytes) {
        RtlCopyMemory(D->Assemble + D->AssembleBytes,
                      (const uint8_t *)D->Rx[Kind].VirtualAddress + (size_t)(Bus - Base),
                      Payload->DataLength);
        D->AssembleBytes += Payload->DataLength;
    } else {
        D->DropPacket = TRUE;
    }
    // Move this consumed buffer into the previous empty BAT slot.
    uint32_t Buffer = (uint32_t)((Entry.BufferAddress - Base) / RxStride[Kind]);
    if (PostBat(D, Kind, D->BatWrite[Kind], Buffer) != MtkDpmaifSuccess)
        return FALSE;
    D->BatRead[Kind] = (Id + 1) & (RX_ENTRIES - 1U);
    D->BatWrite[Kind] = (D->BatWrite[Kind] + 1) & (RX_ENTRIES - 1U);
    ++D->Credit[Kind];
    return TRUE;
}

static ULONG FinishPacket(MDM_DATA *D)
{
    ULONG Ready = 0;
    if (!D->DropPacket && D->Session < MDM_MAX_SESSIONS && D->Connected[D->Session] &&
        CheckIp(D->Assemble, D->AssembleBytes)) {
        MDM_RX_QUEUE *Queue = &D->Queues[D->Session];
        uint8_t Next = (uint8_t)((Queue->Write + 1U) % MDM_RX_SLOTS);
        if (Next != Queue->Read) {
            MDM_DATAGRAM *Datagram = &Queue->Packets[Queue->Write];
            Datagram->Length = (uint16_t)D->AssembleBytes;
            RtlCopyMemory(Datagram->Bytes, D->Assemble, Datagram->Length);
            Queue->Write = Next;
            ++D->RxPackets;
            D->RxOctets += Datagram->Length;
            Ready = 1U << D->Session;
        }
    }
    if (!Ready)
        ++D->RxDrops;
    D->AssembleBytes = 0;
    D->HaveMessage = FALSE;
    return Ready;
}

static BOOLEAN ReclaimTx(MDM_DATA *D, BOOLEAN *Advanced)
{
    uint32_t Raw;
    if (Read(D, MtkDpmaifHwRegionPdUl, PD_DRB_CONSUMER, &Raw))
        return FALSE;
    /* HW counts 32-bit words. Reclaim completed packet pairs only. */
    uint32_t ReadAt = (Raw & 0xffffU) / 2U & ~1U;
    if (ReadAt >= TX_ENTRIES)
        return FALSE;
    const uint32_t Mask = TX_ENTRIES - 1;
    if (((ReadAt - D->TxRead) & Mask) > ((D->TxWrite - D->TxRead) & Mask))
        return FALSE;
    *Advanced = ReadAt != D->TxRead;
    D->TxRead = ReadAt;
    return TRUE;
}

ULONG MdmDataService(MDM_DATA *D, BOOLEAN *TxAvailable)
{
    ULONG Notify = 0;
    KIRQL Irql;
    *TxAvailable = FALSE;
    KeAcquireSpinLock(&D->Lock, &Irql);
    if (!D->Online || D->Failed)
        goto Exit;

    uint32_t Producer;
    if (!ReclaimTx(D, TxAvailable) ||
        Read(D, MtkDpmaifHwRegionAoUl, AO_PIT_PRODUCER, &Producer) ||
        (Producer & 0xffffU) >= PIT_ENTRIES)
        goto Fault;
    Producer &= 0xffffU;
    for (unsigned Budget = 0; Budget < 64 && D->PitRead != Producer; ++Budget) {
        MTK_DPMAIF_V1_PIT Pit;
        if (MtkDpmaifV1PeekPit(D->Pit.VirtualAddress, D->Pit.Length, D->PitRead, Producer,
                               &Pit) != MtkDpmaifSuccess)
            goto Fault;
        if (Pit.Kind == MtkDpmaifRxMessage) {
            if (D->HaveMessage)
                ++D->RxDrops;
            D->HaveMessage = TRUE;
            D->DropPacket = Pit.Entry.Message.Error != 0;
            D->Session = Pit.Entry.Message.ChannelId;
            D->AssembleBytes = 0;
        } else {
            if (!D->HaveMessage)
                D->DropPacket = TRUE;
            if (!CollectPayload(D, &Pit.Entry.Data))
                goto Fault;
            if (!Pit.Continuation)
                Notify |= FinishPacket(D);
        }
        D->PitRead = (D->PitRead + 1U) & (PIT_ENTRIES - 1U);
        ++D->Credit[CREDIT_PIT];
    }
    PublishCredits(D);
    ULONG Ul = (ULONG)InterlockedExchange(&D->PendingUl, 0);
    ULONG Dl = D->PitRead == Producer && !D->Credit[CREDIT_PIT] ?
               (ULONG)InterlockedExchange(&D->PendingDl, 0) : 0;
    if (MtkDpmaifV1SetInterruptMask(&D->Io, Ul, Dl, 0) != MtkDpmaifHwExecSuccess)
        goto Fault;
    goto Exit;
Fault:
    InterlockedExchange(&D->Failed, 1);
    (void)MtkDpmaifV1MaskAll(&D->Io);
Exit:
    KeReleaseSpinLock(&D->Lock, Irql);
    return Notify;
}

void MdmDataSetSession(MDM_DATA *D, ULONG Session, BOOLEAN Connected)
{
    if (Session >= MDM_MAX_SESSIONS)
        return;
    KIRQL Irql;
    KeAcquireSpinLock(&D->Lock, &Irql);
    D->Connected[Session] = Connected;
    if (!Connected && D->Queues)
        D->Queues[Session].Read = D->Queues[Session].Write = 0;
    KeReleaseSpinLock(&D->Lock, Irql);
}

BOOLEAN MdmDataSend(MDM_DATA *D, ULONG Session, const uint8_t *Packet, ULONG Bytes)
{
    KIRQL Irql;
    BOOLEAN Finished = TRUE;
    KeAcquireSpinLock(&D->Lock, &Irql);
    if (!D->Online || D->Failed || Session >= MDM_MAX_SESSIONS || !D->Connected[Session] ||
        !CheckIp(Packet, Bytes)) {
        ++D->TxDrops;
        goto Exit;
    }
    const uint32_t Index = D->TxWrite;
    if (((Index - D->TxRead) & (TX_ENTRIES - 1U)) >= (TX_SLOTS - 1U) * 2U) {
        Finished = FALSE;
        goto Exit;
    }
    uint32_t Slot = (Index / 2U) % TX_SLOTS;
    uint8_t *BytesAt = (uint8_t *)D->Tx.VirtualAddress + Slot * TX_STRIDE;
    uint8_t *Drb = (uint8_t *)D->Drb[0].VirtualAddress + Index * MTK_DPMAIF_V1_DRB_ENTRY_BYTES;
    MTK_DPMAIF_TX_MESSAGE Msg = {.Type = 1, .Continuation = 1, .PacketLength = (uint16_t)Bytes,
                                 .ChannelId = (uint8_t)Session};
    uint64_t Address = (uint64_t)D->Tx.LogicalAddress.QuadPart + Slot * TX_STRIDE;
    MTK_DPMAIF_TX_DATA Payload = {.DataLength = (uint16_t)Bytes, .DataAddress = Address,
                                  .AddressLow = (uint32_t)Address, .AddressExtension = (uint8_t)(Address >> 32)};
    if (MtkDpmaifEncodeTxMessage(&Msg, Drb, 8) != MtkDpmaifSuccess ||
        MtkDpmaifEncodeTxData(&Payload, Drb + 8, 8) != MtkDpmaifSuccess) {
        ++D->TxDrops;
        goto Exit;
    }
    RtlCopyMemory(BytesAt, Packet, Bytes);
    if (!Doorbell(D, PD_DRB_ADD, 4, 0)) {
        Finished = FALSE;
        goto Exit;
    }
    D->TxWrite = (Index + 2U) & (TX_ENTRIES - 1U);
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
            const MDM_DATAGRAM *Datagram = &Queue->Packets[Queue->Read];
            if (Datagram->Length <= Capacity) {
                Bytes = Datagram->Length;
                RtlCopyMemory(Packet, Datagram->Bytes, Bytes);
            } else {
                ++D->RxDrops;
            }
            Queue->Read = (uint8_t)((Queue->Read + 1U) % MDM_RX_SLOTS);
        }
    }
    KeReleaseSpinLock(&D->Lock, Irql);
    return Bytes;
}
