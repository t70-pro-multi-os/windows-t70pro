/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Run the production data path against a model of the DPMAIF v1 registers, the
 * BAT and PIT tables and the modem side of SMEM_USER_MD_DATA. Offsets and
 * entry layouts on the model side are the stock ones, not the driver's types. */
#include "../MdmData.h"

#define CHECK(x) do { if (!(x)) return __LINE__; } while (0)
#define ALLOCATIONS (1U + 2U + 2U * MDM_RX_CHUNKS + MTK_DPMAIF_HW_TX_QUEUES)
#define MAX_ALLOCATION (64U * 1024U)
#define CCMNI_0 5U /* the interfaces of session 0 and session 3 */
#define CCMNI_3 1U

/* dpmaif_reg_v1.h relative to the AO and PD pages. */
enum {
    PitProducer = 0x428 / 4, AoDlMask = 0x40c / 4,
    BatInit = 0x100 / 4, BatAdd = 0x104 / 4, PitInit = 0x120 / 4, PitAdd = 0x124 / 4,
    UlIdle = 0x088 / 4, DlIdle = 0x1b4 / 4,
    UlStatus = 0x400 / 4, UlMask = 0x404 / 4, UlClear = 0x408 / 4, UlSet = 0x40c / 4,
    DlStatus = 0x450 / 4, DlMask = 0x454 / 4, DlClear = 0x458 / 4, DlSet = 0x45c / 4,
    IpBusy = 0x460 / 4,
};

static MDM_DATA Data;
static MDM_CONTROL Control;
static MTK_MD_SMEM_REGION Region;
static MDM_RX_POOL Pool;
static ULONG Ao[1024], Pd[1024], Misc[1024];
static unsigned Reads, Writes, Kicks, Overruns, Locked, LockedPolls, Serving, PollReads, PollClearAt, StuckAdd;
static uint32_t Posted[2], Fetch[2], PitPosted, PitWrite, ModemRead[3];
static DECLSPEC_ALIGN(4096) uint8_t Shared[0x10000 + 0x500000]; /* LK reserves 5 MiB */
static DECLSPEC_ALIGN(4096) uint8_t Memory[4 * 1024 * 1024];
static struct { uint8_t *Va; uint64_t Bus; ULONG Bytes; } Buffers[ALLOCATIONS];
static unsigned BufferCount, FailAllocation;
static BOOLEAN PoolAllocated;
static uint32_t MemoryUsed;
static uint64_t Clock;
static unsigned LateDownlink;
static BOOLEAN DuringUnmask;
static void PublishDuringUnmask(void);
static void PublishDuringCredit(void);

static ULONG FakeRead(volatile ULONG *Register)
{
    const ULONG Value = *Register;
    ++Reads;
    if (StuckAdd) {
        LockedPolls += Locked & Value >> 31; /* a wait for the engine at DISPATCH_LEVEL */
        return Value;
    }
    if (Register == Pd + BatInit || Register == Pd + PitInit ||
        ((Register == Pd + BatAdd || Register == Pd + PitAdd) &&
         (!PollClearAt || ++PollReads == PollClearAt)))
        *Register &= ~0x80000000U; /* busy for one read */
    return PollClearAt ? *Register : Value;
}

static void FakeWrite(volatile ULONG *Register, ULONG Value)
{
    ++Writes;
    if (Register == Pd + BatAdd || Register == Pd + PitAdd) {
        Overruns += *Register >> 31;
        if (Value & 0x80000000U)
            *(Register == Pd + PitAdd ? &PitPosted : &Posted[Value >> 16 & 1U]) += Value & 0xffffU;
    }
    if (DuringUnmask && Register == Pd + DlClear) {
        DuringUnmask = FALSE;
        PublishDuringUnmask();
    }
    if (LateDownlink && Register == Pd + PitAdd) {
        --LateDownlink;
        PublishDuringCredit();
    }
    if (Register == Pd + UlStatus || Register == Pd + DlStatus || Register == Pd + IpBusy) { *Register &= ~Value; return; }
    if (Register == Pd + UlSet || Register == Pd + DlSet) { Register[-2] |= Value; return; }
    if (Register == Pd + UlClear || Register == Pd + DlClear) { Register[-1] &= ~Value; return; }
    if (Register == Misc + 0x1c / 4)
        Kicks += Value == 3U;
    *Register = Value;
}

/* What a service pass shares with the queue callbacks: it changes under the lock only. */
static uint64_t Guarded(void)
{
    uint64_t Sum = Data.RxPackets ^ Data.TxPackets << 16 ^ (uint64_t)Data.RxDrops << 32 ^ (uint64_t)Data.TxDrops << 48;
    for (unsigned I = 0; Data.Queues && I < MDM_MAX_SESSIONS; ++I)
        Sum = Sum * 31U + Data.Queues[I].Read * 2048U + Data.Queues[I].Write;
    return (Sum * 31U + Data.FreePackets) * 31U + Data.Reached;
}
static LONG WasOnline;
static uint64_t WasGuarded;
static void FakeLock(KSPIN_LOCK *Lock, KIRQL *Irql)
{
    (void)Lock;
    *Irql = 0;
    Overruns += Locked++ || (WasOnline && Data.Online && WasGuarded != Guarded());
    WasOnline = Data.Online;
}
static void FakeUnlock(KSPIN_LOCK *Lock, KIRQL Irql)
{
    (void)Lock; (void)Irql;
    --Locked;
    WasGuarded = Guarded();
    Overruns += WasOnline && !Data.Online && !Serving; /* a service pass could still be running */
}
static void FakeEnter(FAST_MUTEX *Mutex) { Overruns += Serving++ || Locked || Mutex != &Data.Service; }
static void FakeLeave(FAST_MUTEX *Mutex) { Overruns += --Serving || Locked || Mutex != &Data.Service; }
static void *FakePool(ULONG64 Flags, SIZE_T Bytes, ULONG Tag)
{
    (void)Tag;
    if (Flags != POOL_FLAG_NON_PAGED || Bytes != sizeof(Pool) || PoolAllocated)
        return NULL;
    PoolAllocated = TRUE;
    return &Pool;
}
static void FakeFreePool(void *Pointer, ULONG Tag)
{
    (void)Tag;
    Overruns += Pointer != &Pool || !PoolAllocated;
    PoolAllocated = FALSE;
}
static void DeviceCopy(volatile void *To, const volatile void *From, SIZE_T Bytes)
{
    Overruns += Locked; /* a batch of uncached reads outlasts the 25 us of a spin lock */
    memcpy((void *)To, (const void *)From, Bytes);
}

#undef READ_REGISTER_ULONG
#undef WRITE_REGISTER_ULONG
#undef KeInitializeSpinLock
#undef KeAcquireSpinLock
#undef KeReleaseSpinLock
#undef ExInitializeFastMutex
#undef ExAcquireFastMutex
#undef ExReleaseFastMutex
#undef RtlCopyDeviceMemory
#undef RtlZeroDeviceMemory
#undef KeQueryInterruptTime
#define READ_REGISTER_ULONG FakeRead
#define WRITE_REGISTER_ULONG FakeWrite
#define KeInitializeSpinLock(Lock) ((void)(Lock))
#define KeAcquireSpinLock FakeLock
#define KeReleaseSpinLock FakeUnlock
#define ExInitializeFastMutex(Mutex) ((void)(Mutex))
#define ExAcquireFastMutex FakeEnter
#define ExReleaseFastMutex FakeLeave
#define KeQueryInterruptTime() Clock
#define ExAllocatePool2 FakePool
#define ExFreePoolWithTag FakeFreePool
#define RtlCopyDeviceMemory DeviceCopy
#define RtlZeroDeviceMemory(Memory, Bytes) memset((void *)(Memory), 0, (Bytes))
#include "../DpmaifDescriptor.c"
#include "../MdmData.c"
#include "../MdmPowerLease.h"

NTSTATUS MtkDpmaifWdmDmaInitialize(MTK_DPMAIF_WDM_DMA *Dma, PDEVICE_OBJECT Pdo, ULONG Bytes)
{
    (void)Pdo;
    if (Dma->Ready || Bytes > MAX_ALLOCATION)
        return STATUS_INSUFFICIENT_RESOURCES;
    Dma->Ready = TRUE;
    return STATUS_SUCCESS;
}
NTSTATUS MtkDpmaifWdmDmaRelease(MTK_DPMAIF_WDM_DMA *Dma) { Dma->Ready = FALSE; return STATUS_SUCCESS; }
NTSTATUS MtkDpmaifWdmAllocateCommonBuffer(MTK_DPMAIF_WDM_DMA *Dma, ULONG Bytes, ULONG Alignment,
                                          BOOLEAN Cached, MTK_DPMAIF_COMMON_BUFFER *Buffer)
{
    const ULONG Rounded = (Bytes + PAGE_SIZE - 1U) & ~(PAGE_SIZE - 1U);
    if (Alignment != PAGE_SIZE || Cached || BufferCount == ALLOCATIONS ||
        Bytes > MAX_ALLOCATION || Rounded > sizeof(Memory) - MemoryUsed ||
        BufferCount + 1U == FailAllocation)
        return STATUS_INSUFFICIENT_RESOURCES;
    Buffers[BufferCount].Va = Buffer->VirtualAddress = Memory + MemoryUsed;
    Buffers[BufferCount].Bus = 0x100000000ULL + BufferCount * 0x1000000ULL;
    Buffer->LogicalAddress.QuadPart = (LONGLONG)Buffers[BufferCount].Bus;
    Buffers[BufferCount++].Bytes = Buffer->Length = Bytes;
    Buffer->Owner = Dma;
    MemoryUsed += Rounded;
    return STATUS_SUCCESS;
}
NTSTATUS MtkDpmaifWdmFreeCommonBuffer(MTK_DPMAIF_WDM_DMA *Dma, MTK_DPMAIF_COMMON_BUFFER *Buffer)
{
    if (Buffer->Owner != Dma || !Buffer->VirtualAddress || !BufferCount)
        return STATUS_INVALID_PARAMETER;
    memset(Buffer, 0, sizeof(*Buffer));
    if (!--BufferCount)
        MemoryUsed = 0;
    return STATUS_SUCCESS;
}
const MTK_MD_SMEM_REGION *MtkMdSmemFind(const MTK_MD_SMEM_LAYOUT *Layout, uint32_t Id)
{
    return Layout == &Control.Layout && Id == 42U ? &Region : NULL;
}

/* Engine side. */
static uint8_t *BusToVa(uint64_t Bus, ULONG Bytes)
{
    for (unsigned I = 0; I < BufferCount; ++I)
        if (Bytes <= Buffers[I].Bytes && Bus >= Buffers[I].Bus &&
            Bus - Buffers[I].Bus <= Buffers[I].Bytes - Bytes)
            return Buffers[I].Va + (Bus - Buffers[I].Bus);
    return NULL;
}
static void PutPit(uint32_t W0, uint32_t W1, uint32_t W2)
{
    uint32_t *Entry = (uint32_t *)Data.Pit.VirtualAddress + PitWrite * 3U;
    Overruns += !PitPosted;
    --PitPosted;
    Entry[0] = W0; Entry[1] = W1; Entry[2] = W2;
    Ao[PitProducer] = PitWrite = (PitWrite + 1U) % 2048U;
}
static uint32_t TakeBat(unsigned Kind)
{
    const uint32_t Slot = Fetch[Kind];
    Overruns += !Posted[Kind];
    --Posted[Kind];
    Fetch[Kind] = (Slot + 1U) % 1024U;
    return Slot;
}
static void PutMessage(unsigned Channel) { PutPit(1U | Channel << 16, 0, 0); }
static void PutData(unsigned Kind, uint32_t Slot, const uint8_t *Bytes, ULONG Length, BOOLEAN More)
{
    const uint32_t *Bat = (const uint32_t *)Data.Bat[Kind].VirtualAddress + Slot * 2U;
    uint8_t *Va = BusToVa(Bat[0] | (uint64_t)(Bat[1] & 0xffU) << 32, Length);
    if (Va)
        memcpy(Va, Bytes, Length);
    else
        ++Overruns;
    PutPit((More ? 2U : 0U) | Kind << 2 | Slot << 3 | Length << 16, Bat[0], Bat[1]);
}
static void PutPacket(unsigned Channel, const uint8_t *Bytes, ULONG Length)
{
    PutMessage(Channel);
    PutData(0, TakeBat(0), Bytes, Length, FALSE);
}

/* Modem side of the shared region, at raw offsets. */
static uint32_t *SharedWord(uint32_t Offset) { return (uint32_t *)(Shared + 0x10000 + Offset); }
static int ModemTake(unsigned Q, unsigned Channel, const uint8_t *Packet, ULONG Bytes)
{
    const uint32_t Read = ModemRead[Q];
    const uint32_t *Msg = SharedWord(0x30U + Q * 2048U * 8U + Read * 8U);
    const uint32_t *Pay = SharedWord(0x30U + Q * 2048U * 8U + (Read + 1U) % 1024U * 8U);
    CHECK(*SharedWord(Q * 16U + 4U) != Read && *SharedWord(Q * 16U + 12U) == 1024U);
    CHECK(Msg[0] == (1U | 1U << 2 | Bytes << 16) && Msg[1] == Channel << 16);
    CHECK((Pay[0] & 0xffU) == 0 && Pay[0] >> 16 == Bytes && !(Pay[0] >> 8 & 0xffU));
    CHECK(Pay[1] >= Region.MdView + 0xc030U + Q * 1024U * 1600U &&
          Pay[1] + Bytes <= Region.MdView + 0xc030U + (Q + 1U) * 1024U * 1600U);
    CHECK(!memcmp(Shared + 0x10000 + (Pay[1] - Region.MdView), Packet, Bytes));
    ModemRead[Q] = (Read + 2U) % 1024U;
    return 0;
}
static void ModemPublish(unsigned Q) { *SharedWord(Q * 16U) = ModemRead[Q]; }

static ULONG MakeIp(uint8_t *Packet, unsigned Version, ULONG Bytes, uint8_t Protocol, uint8_t Flags, uint8_t Seed)
{
    const ULONG Header = Version == 6 ? 40U : 20U;
    for (ULONG I = 0; I < Bytes; ++I)
        Packet[I] = (uint8_t)(Seed + I);
    Packet[0] = Version == 6 ? 0x60 : 0x45;
    Packet[Version == 6 ? 4 : 2] = (uint8_t)((Bytes - (Version == 6 ? 40U : 0U)) >> 8);
    Packet[Version == 6 ? 5 : 3] = (uint8_t)(Bytes - (Version == 6 ? 40U : 0U));
    Packet[Version == 6 ? 6 : 9] = Protocol;
    if (Protocol == 6U) {
        Packet[Header + 12U] = 0x50;
        Packet[Header + 13U] = Flags;
    }
    return Bytes;
}

static uint8_t In[2048], Out[2048];
static BOOLEAN Tx;

static int Start(void)
{
    memset(Pd, 0, sizeof(Pd)); memset(Ao, 0, sizeof(Ao)); memset(Misc, 0, sizeof(Misc));
    memset(ModemRead, 0, sizeof(ModemRead)); memset(Posted, 0, sizeof(Posted)); memset(Fetch, 0, sizeof(Fetch));
    PitWrite = Kicks = Overruns = 0;
    PitPosted = 2047;
    Data.Registers[0] = Ao; Data.Registers[1] = Pd; Data.Registers[2] = Misc;
    Pd[UlIdle] = 1U << 26; Pd[DlIdle] = 1U << 25;
    CHECK(MdmDataStart(&Data) == 0 && Data.StartDiag.Step == MdmDataDiagComplete && Data.Armed);
    CHECK(Posted[0] == 1023 && Posted[1] == 1023 && !Overruns);
    CHECK(Pd[UlMask] == ~0x000fff0fU && Pd[DlMask] == ~0x41U);
    MdmDataSetInterface(&Data, 0, CCMNI_0);
    MdmDataSetInterface(&Data, 3, CCMNI_3);
    MdmDataSetInterface(&Data, 8, CCMNI_3); /* no such session */
    MdmDataSetSession(&Data, 0, TRUE);
    MdmDataSetSession(&Data, 3, TRUE);
    return 0;
}
static int Stop(uint32_t Fault, uint32_t Detail)
{
    Pd[DlStatus] = 1U; /* work left for the next service pass */
    CHECK(MdmDataInterrupt(&Data));
    CHECK(MdmDataStop(&Data) == STATUS_SUCCESS && !Data.Armed && !Locked && !LockedPolls && !Serving && !Overruns);
    CHECK(Data.StopDiag.Step == MdmDataDiagComplete);
    CHECK(Data.StopDiag.BatKind == Fault && Data.StopDiag.BatIndex == Detail);
    /* A late worker, sender or interrupt leaves the stopped engine alone. */
    Writes = 0;
    CHECK(!MdmDataService(&Data, &Tx) && !Tx && !MdmDataInterrupt(&Data));
    CHECK(MdmDataSend(&Data, 0, In, MakeIp(In, 4, 40, 17, 0, 0)) && !Writes);
    return 0;
}

static int TestPrepareFailure(void)
{
    /* Fail after several receive chunks have already been allocated. */
    FailAllocation = 1U + 2U + MTK_DPMAIF_HW_TX_QUEUES + 5U;
    CHECK(MdmDataPrepare(&Data, NULL) == STATUS_INSUFFICIENT_RESOURCES);
    CHECK(Data.AllocationStage == MdmDataAllocateRx && Data.AllocationIndex == 4U);
    CHECK(Data.AllocationBytes == 32U * MTK_DPMAIF_V1_PKT_BUFFER_BYTES);
    CHECK(!BufferCount && !MemoryUsed && !PoolAllocated && !Data.Dma.Ready && !Data.Queues);
    MdmDataRelease(&Data); /* KMDF calls ReleaseHardware after PrepareHardware fails. */
    CHECK(!Overruns && !BufferCount && !PoolAllocated);
    FailAllocation = 0;
    return 0;
}

static int TestPrepare(void)
{
    /* Without a usable region the engine must not start. */
    Data.Registers[0] = Ao; Data.Registers[1] = Pd; Data.Registers[2] = Misc;
    CHECK(MdmDataPrepare(&Data, NULL) == STATUS_SUCCESS && BufferCount == ALLOCATIONS);
    CHECK(MdmDataStart(&Data) == -1 && Data.StartDiag.Step == MdmDataDiagUplink && !Data.StartDiag.Result);
    Data.Control = &Control;
    Control.Shared.Va = Shared;
    Control.Runtime.SharedBase = 0x90000000U;
    Control.Runtime.SharedBytes = sizeof(Shared);
    Region.ApAccess = 0x90010000U;
    Region.MdView = 0x46010000U;
    Region.Size = 0x500000U;
    CHECK(MdmDataStart(&Data) == -1 && Data.StartDiag.Step == MdmDataDiagUplink); /* not mapped */
    Region.Mapped = 1;
    Region.ApAccess += 0x1000U;
    CHECK(MdmDataStart(&Data) == -1 && Data.StartDiag.Result == 0x500000U); /* past the mapping */
    Region.ApAccess -= 0x1000U;
    CHECK(!Data.Armed && !Writes);
    memset(Shared + 0x10000, 0xa5, 0x100);
    return 0;
}

static int TestUplink(void)
{
    int Line = Start();
    CHECK(!Line);
    CHECK(!*SharedWord(0) && !*SharedWord(4) && !*SharedWord(8) && *SharedWord(12) == 1024U);
    CHECK(*SharedWord(28) == 1024U && *SharedWord(44) == 1024U && !*SharedWord(0x30));
    /* Bad input is dropped, not retried. */
    MakeIp(In, 4, 1500, 17, 0, 1);
    CHECK(MdmDataSend(&Data, 1, In, 1500) && MdmDataSend(&Data, 0, In, 1499) && MdmDataSend(&Data, 8, In, 1500));
    CHECK(Data.TxDrops == 3 && !Kicks);
    /* 511 two-entry packets fill a 1024-entry ring. */
    for (unsigned I = 0; I < 511; ++I)
        CHECK(MdmDataSend(&Data, 3, In, MakeIp(In, 4, 1500 - I, 17, 0, (uint8_t)I)) && Kicks == I + 1);
    CHECK(!MdmDataSend(&Data, 3, In, 990) && Kicks == 511 && *SharedWord(4) == 1022U);
    MdmDataService(&Data, &Tx);
    CHECK(!Tx);
    for (unsigned I = 0; I < 511; ++I) {
        MakeIp(In, 4, 1500 - I, 17, 0, (uint8_t)I);
        Line = ModemTake(0, CCMNI_3, In, 1500 - I);
        CHECK(!Line);
    }
    ModemPublish(0);
    MdmDataService(&Data, &Tx);
    CHECK(Tx && *SharedWord(8) == 1022U);
    /* Across the wrap, and the data buffer index keeps running. */
    for (unsigned I = 0; I < 3; ++I) {
        CHECK(MdmDataSend(&Data, 0, In, MakeIp(In, 6, 1280, 17, 0, (uint8_t)I)));
        Line = ModemTake(0, CCMNI_0, In, 1280);
        CHECK(!Line);
    }
    ModemPublish(0);
    MdmDataService(&Data, &Tx);
    CHECK(Tx && *SharedWord(8) == 4U);
    /* A bare ACK and a SYN go to queue 1, data and FIN do not. */
    static const struct { uint8_t Version, Bytes, Protocol, Flags, Queue; } Kinds[] = {
        {4, 40, 6, 0x10, 1}, {6, 60, 6, 0x10, 1}, {4, 60, 6, 0x02, 1}, {4, 41, 6, 0x18, 0},
        {4, 40, 6, 0x11, 0}, {4, 40, 6, 0x14, 0}, {4, 113, 6, 0x02, 0}, {4, 40, 17, 0x10, 0},
    };
    for (unsigned I = 0; I < RTL_NUMBER_OF(Kinds); ++I) {
        CHECK(MdmDataSend(&Data, 0, In, MakeIp(In, Kinds[I].Version, Kinds[I].Bytes, Kinds[I].Protocol, Kinds[I].Flags, 0)));
        Line = ModemTake(Kinds[I].Queue, CCMNI_0, In, Kinds[I].Bytes);
        CHECK(!Line);
    }
    ModemPublish(0);
    ModemPublish(1);
    MdmDataService(&Data, &Tx);
    CHECK(Tx && *SharedWord(8) == 14U && *SharedWord(24) == 6U && !Data.Failed);
    /* The modem cannot complete what was never posted. */
    *SharedWord(16) = 8U;
    MdmDataService(&Data, &Tx);
    CHECK(Data.Failed && *SharedWord(24) == 6U && Pd[DlMask] == MAXULONG);
    CHECK(MdmDataSend(&Data, 0, In, 40) == MdmTxDiscarded && Data.TxDrops == 4);
    return Stop(MdmDataFaultUplink, 1U << 16 | 8U);
}

static int TestQueueMapping(void)
{
    CHECK(Start() == 0 && Control.Rpc.RemapQueue);
    const ULONG Bytes = MakeIp(In, 4, 40, 6, 0x10, 0);
    /* Normal routing initially leaves ACK priority enabled. The RPC addresses
     * interface 5 (session 0), not session 5 or session 3's interface 1. */
    Control.Rpc.RemapQueue(Control.Rpc.QueueContext, CCMNI_0, MDM_LHIF_AP_UL_Q0);
    CHECK(MdmDataSend(&Data, 0, In, Bytes) && ModemTake(1, CCMNI_0, In, Bytes) == 0);
    Control.Rpc.RemapQueue(Control.Rpc.QueueContext, CCMNI_0, MDM_LHIF_AP_UL_Q1);
    CHECK(MdmDataSend(&Data, 0, In, Bytes) && ModemTake(2, CCMNI_0, In, Bytes) == 0);
    CHECK(MdmDataSend(&Data, 3, In, Bytes) && ModemTake(1, CCMNI_3, In, Bytes) == 0);
    Control.Rpc.RemapQueue(Control.Rpc.QueueContext, CCMNI_0, MDM_LHIF_AP_UL_Q0);
    CHECK(MdmDataSend(&Data, 0, In, Bytes) && ModemTake(0, CCMNI_0, In, Bytes) == 0);
    for (unsigned Q = 0; Q < MDM_UL_QUEUES; ++Q)
        ModemPublish(Q);
    MdmDataService(&Data, &Tx);
    CHECK(Tx && !Data.Failed && !Locked);
    CHECK(Stop(0, 0) == 0 && Start() == 0);
    MakeIp(In, 4, Bytes, 6, 0x10, 0);
    CHECK(MdmDataSend(&Data, 0, In, Bytes) && ModemTake(1, CCMNI_0, In, Bytes) == 0);
    ModemPublish(1);
    MdmDataService(&Data, &Tx);
    return Stop(0, 0);
}

static int Receive(unsigned Session, const uint8_t *Packet, ULONG Bytes)
{
    memset(Out, 0, sizeof(Out));
    CHECK(MdmDataReceive(&Data, Session, Out, sizeof(Out)) == Bytes && !memcmp(Out, Packet, Bytes));
    return 0;
}

static int TestDownlink(void)
{
    int Line = Start();
    CHECK(!Line);
    /* The channel of one message entry covers several packets; a short packet
     * loses its padding; buffers come back out of order. */
    const uint32_t A = TakeBat(0), B = TakeBat(0), C = TakeBat(0);
    MakeIp(In, 4, 600, 17, 0, 7);
    PutMessage(CCMNI_3);
    PutData(0, C, In, 640, FALSE);
    PutData(0, A, In, 600, FALSE);
    CHECK(MdmDataService(&Data, &Tx) == 8U && Posted[0] == 1021U && PitPosted == 2047U);
    PutData(0, B, In, 600, FALSE);
    CHECK(MdmDataService(&Data, &Tx) == 8U && Posted[0] == 1023U);
    for (unsigned I = 0; I < 3; ++I) {
        Line = Receive(3, In, 600);
        CHECK(!Line);
    }
    CHECK(!MdmDataReceive(&Data, 3, Out, sizeof(Out)));
    /* A linear head with two fragments, over two service calls. */
    MakeIp(In, 6, 1500, 17, 0, 9);
    PutMessage(CCMNI_0);
    PutData(0, TakeBat(0), In, 500, TRUE);
    CHECK(!MdmDataService(&Data, &Tx));
    PutData(1, TakeBat(1), In + 500, 900, TRUE);
    PutData(1, TakeBat(1), In + 1400, 100, FALSE);
    CHECK(MdmDataService(&Data, &Tx) == 1U && Posted[0] == 1023U && Posted[1] == 1023U);
    Line = Receive(0, In, 1500);
    CHECK(!Line && !Data.RxDrops);
    /* Dropped: fragment without a head, over the MTU, not IP, an interface no
     * session has, even when it looks like a session number. */
    PutData(1, TakeBat(1), In, 1500, FALSE);
    PutData(0, TakeBat(0), In, 1500, TRUE);
    PutData(1, TakeBat(1), In, 100, FALSE);
    PutData(0, TakeBat(0), In + 1, 100, FALSE);
    PutPacket(3, In, 1500);
    PutPacket(200, In, 1500);
    CHECK(!MdmDataService(&Data, &Tx) && Data.RxDrops == 5U && !Data.Failed);
    CHECK(Posted[0] == 1023U && Posted[1] == 1023U && PitPosted == 2047U);
    /* 1000 packets, 2000 PIT entries, in one call. */
    for (unsigned I = 0; I < 1000; ++I)
        PutPacket(CCMNI_0, In, MakeIp(In, 4, 40, 17, 0, (uint8_t)I));
    CHECK(MdmDataService(&Data, &Tx) == 1U && Data.RxDrops == 5U && Data.RxPackets == 1004U);
    CHECK(Posted[0] == 1023U && PitPosted == 2047U && !Overruns);
    /* The reader is behind: 1023 datagrams are held, the rest are dropped. */
    for (unsigned I = 0; I < 30; ++I)
        PutPacket(CCMNI_0, In, 40);
    CHECK(MdmDataService(&Data, &Tx) == 1U && Data.RxDrops == 12U && Posted[0] == 1023U);
    MakeIp(In, 4, 40, 17, 0, 0);
    Line = Receive(0, In, 40);
    CHECK(!Line);
    MdmDataSetSession(&Data, 0, FALSE);
    MdmDataSetSession(&Data, 0, TRUE);
    CHECK(!MdmDataReceive(&Data, 0, Out, sizeof(Out)) && Data.FreePackets + (Data.Packet != NO_PACKET) == 1023U);
    PutPacket(CCMNI_0, In, 40);
    CHECK(MdmDataService(&Data, &Tx) == 1U && !Receive(0, In, 40));
    /* Not the engine's buffer. */
    PutMessage(CCMNI_0);
    PutData(0, (Fetch[0] + 1023U) % 1024U, In, 40, FALSE);
    CHECK(!MdmDataService(&Data, &Tx) && Data.Failed);
    return Stop(MdmDataFaultBuffer, (Fetch[0] + 1023U) % 1024U);
}

static uint32_t Reached(MDM_DATA_SNAPSHOT *Snapshot)
{
    MdmDataService(&Data, &Tx);
    MdmDataGetSnapshot(&Data, Snapshot);
    return Snapshot->Reached;
}

/* The record must tell apart: sent, read by the modem, left unread for a
 * second, downlink on a channel no session has, and downlink delivered. */
static int TestProgress(void)
{
    MDM_DATA_SNAPSHOT S;
    int Line = Start();
    CHECK(!Line);
    CHECK(!Reached(&S) && S.Connected == 9U && S.Interface[0] == CCMNI_0 && S.Interface[3] == CCMNI_3);
    MakeIp(In, 4, 1400, 17, 0, 1);
    CHECK(MdmDataSend(&Data, 3, In, 1400));
    Line = ModemTake(0, CCMNI_3, In, 1400);
    CHECK(!Line);
    CHECK(Reached(&S) == MdmDataSent && S.UlWrite[0] == 2U && !S.UlRead[0]);
    ModemPublish(0);
    CHECK(Reached(&S) == (MdmDataSent | MdmDataTaken) && S.UlRead[0] == 2U);
    Clock += 5U * MDM_UL_STALL; /* an empty ring does not stall */
    CHECK(MdmDataSend(&Data, 3, In, 1400) && Reached(&S) == (MdmDataSent | MdmDataTaken));
    Clock += MDM_UL_STALL - 1U;
    CHECK(MdmDataSend(&Data, 3, In, 1400) && Reached(&S) == (MdmDataSent | MdmDataTaken));
    ++Clock;
    CHECK(Reached(&S) == (MdmDataSent | MdmDataTaken | MdmDataStalled) && S.UlWrite[0] == 6U && !Data.Failed);
    PutPacket(7, In, 1400);
    CHECK((Reached(&S) & (MdmDataReceived | MdmDataRxDropped)) == MdmDataRxDropped && S.Channel == 7U);
    PutPacket(CCMNI_0, In, 1400);
    CHECK((Reached(&S) & MdmDataReceived) && S.Channel == CCMNI_0 && S.RxPackets == (uint32_t)Data.RxPackets);
    CHECK(MdmDataSend(&Data, 5, In, 1400) && (Reached(&S) & MdmDataTxDropped) && S.TxDrops == Data.TxDrops);
    Line = Stop(0, 0);
    CHECK(!Line);
    Line = Start();
    CHECK(!Line && !Reached(&S));
    return Stop(0, 0);
}

/* Another packet arrives before the first batch's PIT credit reaches the
 * modem. QDONE is masked. Both the late packet and a separate MTU report
 * must survive the transition back to interrupts. */
static void PublishDuringCredit(void)
{
    if (!(Pd[DlMask] & 1U)) ++Overruns;
    PutPacket(CCMNI_3, In, 40);
    Pd[DlStatus] |= 0x41U;
    Pd[IpBusy] |= 1U;
}

static void PublishDuringUnmask(void)
{
    PutPacket(CCMNI_3, In, 40);
}

static int TestLateDownlink(void)
{
    CHECK(!Start());
    MakeIp(In, 4, 40, 17, 0, 8);
    PutPacket(CCMNI_0, In, 40);
    Pd[DlStatus] = 1U;
    CHECK(MdmDataInterrupt(&Data) && (Pd[DlMask] & 1U));
    LateDownlink = TRUE;
    CHECK(MdmDataService(&Data, &Tx) == 9U);
    CHECK(!LateDownlink && Data.PitRead == PitWrite && PitPosted == 2047U);
    CHECK(!Pd[IpBusy] && Pd[DlStatus] == 0x40U);
    CHECK(!(Ao[AoDlMask] & 1U) && !(Pd[DlMask] & 1U));
    CHECK(!Receive(0, In, 40) && !Receive(3, In, 40));
    CHECK(!MdmDataService(&Data, &Tx) && !Data.Failed && !Overruns);
    CHECK((Data.Reached & MdmDataLateRx) && !Data.MoreRx && !Data.PendingDl);

    /* Publication between the final producer read and interrupt unmask
     * still needs service even when the line does not fire again. */
    PutPacket(CCMNI_0, In, 40);
    Pd[DlStatus] = 1U;
    CHECK(MdmDataInterrupt(&Data));
    DuringUnmask = TRUE;
    CHECK(MdmDataService(&Data, &Tx) == 1U);
    CHECK(!DuringUnmask && Data.MoreRx && !Data.PendingDl);
    CHECK(MdmDataService(&Data, &Tx) == 8U);
    CHECK(!Data.MoreRx && Data.PitRead == PitWrite);
    CHECK(!Receive(0, In, 40) && !Receive(3, In, 40));

    /* Keep advancing the producer through an entire work budget. The
     * first worker must yield with the line masked. The next one takes
     * the final datagram even if no further interrupt is delivered. */
    PutPacket(CCMNI_0, In, 40);
    Pd[DlStatus] = 1U;
    CHECK(MdmDataInterrupt(&Data));
    LateDownlink = 128;
    CHECK(MdmDataService(&Data, &Tx) == 9U);
    CHECK(!LateDownlink && Data.MoreRx && Data.PendingDl && (Pd[DlMask] & 1U));
    CHECK(Data.PitRead != PitWrite && !Data.Failed);
    CHECK(MdmDataService(&Data, &Tx) == 8U);
    CHECK(!Data.MoreRx && !Data.PendingDl && !(Pd[DlMask] & 1U));
    CHECK(Data.PitRead == PitWrite && PitPosted == 2047U && !Overruns);
    CHECK(!Receive(0, In, 40));
    for (unsigned I = 0; I < 128; ++I) CHECK(!Receive(3, In, 40));
    CHECK(!MdmDataReceive(&Data, 3, Out, sizeof(Out)) && !Data.Failed);
    return Stop(0, 0);
}

static int TestInterrupt(void)
{
    CHECK(!MdmDataInterrupt(&Data)); /* disarmed */
    int Line = Start();
    CHECK(!Line);
    MakeIp(In, 4, 40, 17, 0, 0);
    /* Queue-done stays masked until the PIT is drained. */
    PutPacket(CCMNI_0, In, 40);
    Pd[DlStatus] = 1U;
    CHECK(MdmDataInterrupt(&Data) && !Pd[DlStatus] && (Pd[DlMask] & 1U) && (Ao[AoDlMask] & 1U));
    CHECK(MdmDataService(&Data, &Tx) == 1U && Pd[DlMask] == ~0x41U && !(Ao[AoDlMask] & 1U));
    /* MTU and MD-not-ready reports are acknowledged and logged by drv1_isr, nothing
     * more; the buffer length report (bit 1) is masked and stays. */
    Pd[DlStatus] = 0x42U;
    Pd[UlStatus] = 0x000fff01U;
    Pd[IpBusy] = 1U;
    CHECK(MdmDataInterrupt(&Data) && Pd[DlStatus] == 2U && !Pd[UlStatus] && !Pd[IpBusy] && !Data.Failed && (Pd[UlMask] & 1U));
    MdmDataService(&Data, &Tx);
    CHECK(!Data.Failed && Pd[UlMask] == ~0x000fff0fU);
    CHECK(!MdmDataInterrupt(&Data));
    /* An add register that never frees is recorded with its offset. */
    StuckAdd = 1;
    Pd[PitAdd] = 0x80000000U;
    Reads = 0;
    PutMessage(CCMNI_0);
    MdmDataService(&Data, &Tx);
    StuckAdd = 0;
    CHECK(Data.Failed && Reads >= 1600000U);
    Line = Stop(MdmDataFaultCredit, 0x124U);
    CHECK(!Line);
    Line = Start();
    CHECK(!Line);
    Ao[PitProducer] = 2048U;
    MdmDataService(&Data, &Tx);
    CHECK(Data.Failed);
    Line = Stop(MdmDataFaultProducer, 2048U);
    CHECK(!Line);
    MdmDataRelease(&Data);
    CHECK(!BufferCount && !Data.Pool && !Data.Queues && !Data.Uplink);
    return 0;
}

static int OldWriteConvention(void *Context, uint8_t Page, uint32_t Offset, uint32_t Value)
{
    return DpmaifWrite32(Context, Page, Offset, Value) ? 0 : -1;
}

/* The callbacks follow the executor's convention: nonzero is success. */
static int TestExecutor(void)
{
    MDM_DATA *D = &Data;
    const MTK_DPMAIF_HW_IO Io = {D, DpmaifRead32, DpmaifWrite32, PollStep};
    const MTK_DPMAIF_HW_IO OldIo = {D, DpmaifRead32, OldWriteConvention, PollStep};
    const MTK_DPMAIF_HW_OP Ops[] = {
        {.Region = 1, .Kind = MtkDpmaifHwWrite, .Offset = 0x10, .Mask = UINT32_MAX, .Value = 0x30},
        {.Region = 1, .Kind = MtkDpmaifHwUpdate, .Offset = 0x10, .Mask = 0x0f, .Value = 0x02},
        {.Region = 1, .Kind = MtkDpmaifHwPollMaskedEqual, .Offset = 0x10, .Mask = 0xff, .Value = 0x32, .PollLimit = 1},
    };
    MTK_DPMAIF_HW_EXEC_DIAG Diag;
    uint32_t Value = 0;
    Data.Registers[0] = NULL;
    Reads = Writes = Pd[4] = 0;
    CHECK(MtkDpmaifApplyQueueInitPlanDiag(Ops, RTL_NUMBER_OF(Ops), &OldIo, &Diag) == MtkDpmaifHwExecIoError);
    CHECK(Diag.Index == 1 && Reads == 0 && Writes == 1);
    Pd[4] = Writes = 0;
    CHECK(MtkDpmaifApplyQueueInitPlanDiag(Ops, RTL_NUMBER_OF(Ops), &Io, &Diag) == MtkDpmaifHwExecSuccess);
    CHECK(Reads == 2 && Writes == 2 && Pd[4] == 0x32 && Diag.Index == 3 && Diag.LastValueValid && Diag.LastValue == 0x32);
    /* PollStep must not cut a stock 1.6M-read poll short. */
    const MTK_DPMAIF_HW_OP LongPoll = {.Region = 1, .Kind = MtkDpmaifHwPollClear, .Offset = 0x104,
                                       .Mask = 0x80000000U, .PollLimit = 150000U};
    Pd[BatAdd] = 0x80000000U;
    PollClearAt = 100001U;
    PollReads = 0;
    CHECK(MtkDpmaifApplyQueueInitPlanDiag(&LongPoll, 1, &Io, &Diag) == MtkDpmaifHwExecSuccess);
    CHECK(PollReads == 100001U && Diag.LastValueValid && !Diag.LastValue);
    PollClearAt = 0;
    CHECK(!DpmaifRead32(D, 0, 0, &Value) && !DpmaifRead32(D, 1, 1, &Value) && !DpmaifWrite32(D, 1, PAGE_SIZE, 1));
    Pd[4] = MAXULONG;
    CHECK(MtkDpmaifApplyQueueInitPlanDiag(Ops + 1, 1, &Io, &Diag) == MtkDpmaifHwExecIoError);
    CHECK(!Diag.LastValueValid && Writes == 2);
    return 0;
}

static NTSTATUS ReleaseStatus;
static unsigned Acquires, Releases;
static NTSTATUS NTAPI AcquirePower(PVOID Context, PULONGLONG Token)
{
    (void)Context;
    ++Acquires;
    *Token = 7;
    return STATUS_SUCCESS;
}
static NTSTATUS NTAPI ReleasePower(PVOID Context, ULONGLONG Token)
{
    (void)Context;
    if (Token != 7)
        return STATUS_INVALID_PARAMETER;
    ++Releases;
    return ReleaseStatus;
}
static int TestLease(void)
{
    const MTK_MD_POWER_INTERFACE Provider = {.Acquire=AcquirePower, .Release=ReleasePower};
    ULONGLONG Token = 0;
    CHECK(MdmLeaseAcquire(&Provider, &Token) == STATUS_SUCCESS && Token == 7 && Acquires == 1);
    ReleaseStatus = STATUS_DEVICE_BUSY;
    CHECK(MdmLeaseRelease(&Provider, &Token) == STATUS_DEVICE_BUSY && Token == 7 && Releases == 1);
    CHECK(MdmLeaseAcquire(&Provider, &Token) == STATUS_DEVICE_BUSY && Token == 7 && Acquires == 1);
    ReleaseStatus = STATUS_PENDING;
    CHECK(MdmLeaseRelease(&Provider, &Token) == STATUS_UNSUCCESSFUL && Token == 7 && Releases == 2);
    ReleaseStatus = STATUS_SUCCESS;
    CHECK(MdmLeaseRelease(&Provider, &Token) == STATUS_SUCCESS && !Token && Releases == 3);
    CHECK(MdmLeaseRelease(&Provider, &Token) == STATUS_SUCCESS && Releases == 3);
    return 0;
}

int TestMain(void)
{
    static int (*const Tests[])(void) = {
        TestPrepareFailure, TestPrepare, TestUplink, TestQueueMapping, TestDownlink,
        TestProgress, TestLateDownlink, TestInterrupt, TestExecutor, TestLease,
    };
    for (unsigned I = 0; I < RTL_NUMBER_OF(Tests); ++I) {
        const int Line = Tests[I]();
        if (Line)
            return Line;
    }
    return 0;
}
