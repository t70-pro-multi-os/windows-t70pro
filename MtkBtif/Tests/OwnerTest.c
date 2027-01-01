// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef const char *PCSTR;
typedef KEVENT *PKEVENT;

static size_t RtlCompareMemory(const void *Left, const void *Right, size_t Bytes)
{
    const unsigned char *A = Left, *B = Right;
    size_t Matched = 0;
    while (Matched < Bytes && A[Matched] == B[Matched]) ++Matched;
    return Matched;
}
#include "../Driver.c"


#define CHECK(X) do { ++Checks; if (!(X)) { fprintf(stderr, "%d: %s\n", __LINE__, #X); abort(); } } while (0)
#define DEVICE ((WDFDEVICE)(uintptr_t)1)
#define LOCK ((WDFWAITLOCK)(uintptr_t)2)
#define TARGET ((WDFIOTARGET)(uintptr_t)3)
#define PROVIDER ((PDEVICE_OBJECT)(uintptr_t)5)
#define PDO ((PDEVICE_OBJECT)(uintptr_t)6)
#define CHILD_LIST ((WDFCHILDLIST)(uintptr_t)7)
#define PDO_INIT ((PWDFDEVICE_INIT)(uintptr_t)8)
#define PARENT_QUEUE ((WDFQUEUE)(uintptr_t)9)
#define IRQ_TX ((WDFINTERRUPT)(uintptr_t)15)
#define IRQ_RX ((WDFINTERRUPT)(uintptr_t)16)
#define ENABLER ((WDFDMAENABLER)(uintptr_t)17)
#define BUFFER0 ((WDFCOMMONBUFFER)(uintptr_t)18)
#define BUFFER1 ((WDFCOMMONBUFFER)(uintptr_t)19)
#define TIMER ((WDFTIMER)(uintptr_t)20)
#define START_LOCK ((WDFWAITLOCK)(uintptr_t)21)
#define WORKER ((HANDLE)(uintptr_t)22)
#define FLUSHER ((HANDLE)(uintptr_t)23)
#define FDO ((PDEVICE_OBJECT)(uintptr_t)24)

#define VFF MTK_BTIF_DMA_VFF_BYTES
#define DMA_BIT(Region) (1U << (Region))
/* APDMA channel register offsets, btif_dma_priv.h. */
#define R_FLAG 0x00U
#define R_INT_EN 0x04U
#define R_EN 0x08U
#define R_RST 0x0cU
#define R_STOP 0x10U
#define R_FLUSH 0x14U
#define R_ADDR 0x1cU
#define R_LEN 0x24U
#define R_THRE 0x28U
#define R_WPT 0x2cU
#define R_RPT 0x30U
#define R_VALID 0x3cU
#define R_LEFT 0x40U
#define R_ADDR_H 0x54U
#define REG(Region, Offset) S.Regs[(Region)][(Offset) / 4]
#define REQUEST(Id) ((WDFREQUEST)(uintptr_t)(Id))
#define EVENT_READ_BYTES (FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data) + 257U)

typedef struct {
    WDFREQUEST Request;
    PVOID Input, Output;
    size_t InputBytes, OutputBytes;
    ULONG Code;
} TEST_REQUEST_BUFFERS;

/* The Bluetooth child as KMDF keeps it. The one that a reset removes can still
 * exist while the next one is created. */
enum { EventQueue, AclQueue, WriteQueue, DefaultQueue, ChildQueues };
typedef struct {
    WDFDEVICE Device;
    WDF_IO_QUEUE_CONFIG Config;
    WDFREQUEST Requests[16], Presented;
    unsigned Count;
} TEST_QUEUE;
typedef struct {
    BTIF_CHILD Context;
    TEST_QUEUE Queues[ChildQueues];
    unsigned QueueCount, Description;
    DEVICE_RESET_INTERFACE_STANDARD Reset;
    BOOLEAN PnpSet, PowerSet, InD0;
} TEST_CHILD;

typedef struct {
    unsigned Region, Offset, Value;
} TEST_WRITE;

static unsigned Checks;
static ULONGLONG TimerDue;
static BTIF_OWNER Owner;
static void Settle(void);
static UCHAR TempCommands[16], TempCount, TempValue, TempSilent, TempInvalid;
static int RequestMode;
static unsigned DataDuringThermal;
int WdfRequestGetRequestorMode(WDFREQUEST Request) { return RequestMode; }

NTSTATUS WdfDeviceCreateDeviceInterface(WDFDEVICE Device, const GUID *Class, const UNICODE_STRING *Ref)
{
    CHECK(Device == DEVICE && Class == &MtkBtifTemperatureInterface && !Ref);
    return STATUS_SUCCESS;
}
/* The MCU's end of the STP link. */
static MTK_STP_DECODER TestDecoder;
static MTK_STP_FULL_LINK TestPeer;
static BOOLEAN TestFull;
static struct { ULONG Count; CM_PARTIAL_RESOURCE_DESCRIPTOR R[6]; } Lists[2];
static TEST_REQUEST_BUFFERS RequestBuffers[64];
static const UCHAR FactoryAddressFixture[MTK_BT_ADDRESS_BYTES] = {0x02, 0x70, 0x33, 0x44, 0x55, 0x66};
static TEST_CHILD Children[2], *Creating, *Radio;
/* By MTK_BTIF_LINE_*: the APDMA lines, resources 4 and 5. */
static const WDFINTERRUPT Irqs[3] = {NULL, IRQ_TX, IRQ_RX};
static UCHAR Vff[2][VFF] __attribute__((aligned(16)));
static struct {
    unsigned Maps, Unmaps, FailMap, NullIndex, Reads, Writes, Barriers;
    unsigned Ref, PdoRef, Opens, Closes, Deletes, Interrupts, Failed, Relations;
    unsigned Acquires, Access, Releases, Quiesced, Lock, StartLock, Guard, BarrierPending;
    unsigned Paths, BadInterface, RemoveDuringQuery, Lost;
    unsigned Worker, WorkerWoke, WorkHeld, FlushPending, Threads, Connected, NeedReset, Resets, Boots, WmtReadies;
    unsigned ControlWakes, ControlTimeouts;
    unsigned TxUsed, TxFrames, Acks, PowerSteps, RejectStep, BtOn;
    unsigned Silent, SilentBoots, RejectMode, DelayAck, RemoveDuringWait, RadioSilent, AssertBoots, AssertStep;
    unsigned PdoIds, QueueCreates, ChildAdds, ChildDrops, Completions, Canceled;
    unsigned Direct, DirectWrites;
    unsigned DataFrames, RadioFrames, AdieFrames, AdieRejectCount, DataPayloadBytes;
    unsigned IrqFailAt;
    unsigned Alignment, Enablers, EnablerDeletes, Buffers, BufferFail;
    unsigned ResetStuck, HardStuck, StopStuck, StopIgnored, FlushStuck, FlushClearUs, ArmRxEnable, TxHold;
    unsigned StallUs, HoldStallUs, MaxHoldStallUs, TxDmaBytes, Flushes;
    unsigned WmtTailPending, WmtTailDrained;
    BOOLEAN DeferWmtTxBurst, RadioWakeDuringAccess;
    unsigned TimerStops;
    unsigned LogOn, LogCount;
    TEST_WRITE Log[2048];
    size_t BufferLength;
    ULONGLONG La[2];
    WDFREQUEST Completed[256];
    NTSTATUS CompletionStatuses[256];
    ULONG_PTR CompletionInfo[256];
    void (*OnComplete)(WDFREQUEST Request); // the stack's completion routine
    void (*OnDelay)(void);                  // another thread, while the bring-up polls
    BOOLEAN Listed;
    WDF_CHILD_LIST_CONFIG List;
    UCHAR DataTags[32];
    NTSTATUS ThreadStatus, CreateStatus, ChildCreateStatus, ChildListStatus, DriverStatus, AcquireStatus, IrqStatus, EnablerStatus;
    ULONGLONG Token, NextToken, Session, NowMs, AckAt;
    ULONG Regs[3][0x1000 / 4];
    unsigned RxHead, RxTail;
    UCHAR Rx[2048], Tx[512];
    ULONG VendorAdie, VendorCommands, RejectVendor, SilentVendor, RandomCalls;
    ULONG RadioCaps, ClientControlFrames, ClientDataFrames, SharedTxCount, SharedTxChannels[16];
    BOOLEAN SilentSharedControl;
    MTK_CONN_RADIO_CHANNELS Channels;
    MTK_CONN_BTIF_RADIO_WAKE *RadioWake;
    PVOID RadioWakeContext;
    MTK_CONN_BTIF_RESET *Reset;
    PVOID ResetContext;
    BOOLEAN VendorCommandStatus;
    MTK_BT_VENDOR_DIAG VendorDiag;
    BOOLEAN BdStored, FactoryNvram;
    unsigned FactoryReads;
    UCHAR BdAddress[MTK_BT_ADDRESS_BYTES];
} S;
static WDF_PNPPOWER_EVENT_CALLBACKS Callbacks, ChildCallbacks;
static WDF_DRIVER_CONFIG DriverConfig;

/* The device's Device Parameters key. Durable is the start record at the last
 * flush. Fresh() starts with an empty key. */
typedef struct { ULONG Stage, Status, Detail; } START_RECORD;
typedef struct {
    START_RECORD Start, Durable, Fault;
    ULONG Interrupted, Faults, FaultTxIrqRepeats;
    BOOLEAN WmtDiagPresent;
    MTK_BTIF_WMT_DIAG WmtDiag;
    ULONG AssertBytes;
    UCHAR Assert[1024];
    unsigned Writes, Flushes, Opens, Closes;
} KEY_STATE;
static KEY_STATE Reg;
static BOOLEAN KeyFail, SetFail;
static UCHAR TestIrql;
/* Simulated reset after Windows wrote the record of stage CrashAt to disk. */
static ULONG CrashAt;
static BOOLEAN Crashed;
static START_RECORD CrashImage;
/* Distinct recorded stages seen by hardware and WCN0 steps while Track is set. */
static BOOLEAN Track;
static ULONG Seen[32];
static unsigned SeenCount;
#define KEY ((HANDLE)(uintptr_t)0xe1)

static ULONG OpenStage(void) { return Reg.Start.Status == (ULONG)STATUS_PENDING ? Reg.Start.Stage : 0; }

static void Observe(void)
{
    if (Track && (!SeenCount || Seen[SeenCount - 1] != OpenStage())) {
        CHECK(SeenCount < RTL_NUMBER_OF(Seen));
        Seen[SeenCount++] = OpenStage();
    }
}
static WDF_INTERRUPT_CONFIG IrqConfigs[3];
static WDF_IO_TARGET_OPEN_PARAMS TargetConfig;

static TEST_REQUEST_BUFFERS *BuffersFor(WDFREQUEST Request)
{
    for (unsigned Index = 0; Index < RTL_NUMBER_OF(RequestBuffers); ++Index)
        if (RequestBuffers[Index].Request == Request) return &RequestBuffers[Index];
    return NULL;
}

static void MapRequestBuffers(WDFREQUEST Request, PVOID Input, size_t InputBytes,
                              PVOID Output, size_t OutputBytes)
{
    for (unsigned Index = 0; Index < RTL_NUMBER_OF(RequestBuffers); ++Index) {
        if (!RequestBuffers[Index].Request || RequestBuffers[Index].Request == Request) {
            RequestBuffers[Index] = (TEST_REQUEST_BUFFERS){
                Request, Input, Output, InputBytes, OutputBytes, 0
            };
            return;
        }
    }
    abort();
}


static TEST_CHILD *ChildOf(WDFOBJECT Device)
{
    CHECK(Device == &Children[0] || Device == &Children[1]);
    return Device;
}

PVOID TestWdfContext(WDFOBJECT Device)
{
    if (Device == DEVICE) return &Owner;
    return &ChildOf(Device)->Context;
}

static int MatchesUnicode(PUNICODE_STRING Value, const WCHAR *Text, USHORT Bytes)
{
    const UNICODE_STRING *String = (const UNICODE_STRING *)Value;
    return String && String->Length == Bytes && memcmp(String->Buffer, Text, Bytes) == 0;
}

ULONG WdfCmResourceListGetCount(WDFCMRESLIST List)
{
    CHECK(List == &Lists[0] || List == &Lists[1]);
    return List == &Lists[0] ? Lists[0].Count : Lists[1].Count;
}

PCM_PARTIAL_RESOURCE_DESCRIPTOR WdfCmResourceListGetDescriptor(WDFCMRESLIST List, ULONG Index)
{
    CHECK(List == &Lists[0] || List == &Lists[1]);
    CHECK(Index < 6);
    return S.NullIndex == Index + 1 ? NULL : &Lists[List == &Lists[0] ? 0 : 1].R[Index];
}

PVOID MmMapIoSpaceEx(PHYSICAL_ADDRESS Address, SIZE_T Bytes, ULONG Protection)
{
    Observe();
    unsigned Index = S.Maps++;
    CHECK(Index < 3 && (ULONGLONG)Address.QuadPart == BtifBase[Index] && Bytes == BtifLength[Index]);
    CHECK(Protection == (PAGE_READWRITE | PAGE_NOCACHE));
    return S.FailMap == Index + 1 ? NULL : S.Regs[Index];
}

VOID MmUnmapIoSpace(PVOID Address, SIZE_T Bytes)
{
    unsigned Index = S.Maps - S.Unmaps++ - (S.FailMap != 0 ? 2 : 1);
    CHECK(Index < 3 && Address == S.Regs[Index] && Bytes == BtifLength[Index] && !S.Guard && !S.Token);
}

// Outside a WCN0 Access callback only the lease-held quiet and halt paths may
// touch hardware: the controller's DMA_EN, and each channel's IER, interrupt
// flag, EN, STOP and RST registers.
static int DirectAllowed(unsigned Region, uintptr_t Offset)
{
    return Region == 0 ? Offset == 0x4c :
           Offset == R_INT_EN || Offset == R_FLAG || Offset == R_EN || Offset == R_STOP || Offset == R_RST;
}

static unsigned Register(const volatile void *Address, unsigned *Region)
{
    CHECK(S.Lock && S.Token && !S.BarrierPending);
    for (*Region = 0; *Region < 3; ++*Region) {
        uintptr_t Offset = (uintptr_t)Address - (uintptr_t)S.Regs[*Region];
        if (Offset < BtifLength[*Region]) {
            CHECK(Owner.Mapping[*Region] == S.Regs[*Region]);
            CHECK(S.Guard ? !S.Lost : DirectAllowed(*Region, Offset));
            S.Direct += !S.Guard;
            return (unsigned)Offset;
        }
    }
    abort();
}

static unsigned VffUsed(unsigned Region)
{
    unsigned Write = REG(Region, R_WPT), Read = REG(Region, R_RPT);
    return ((Write ^ Read) & 0x10000U) ? (Write & 0xffffU) + VFF - (Read & 0xffffU) :
                                        (Write & 0xffffU) - (Read & 0xffffU);
}

static unsigned Advance(unsigned Pointer, unsigned Count)
{
    unsigned Offset = (Pointer & 0xffffU) + Count, Wrap = Pointer & 0x10000U;
    if (Offset >= VFF) {
        Offset -= VFF;
        Wrap ^= 0x10000U;
    }
    return Offset | Wrap;
}

// A channel may only move bytes through the common buffer handed to it.
static UCHAR *VffFor(unsigned Region)
{
    CHECK(Region == 1 || Region == 2);
    CHECK(REG(Region, R_ADDR) == (ULONG)S.La[Region - 1] && REG(Region, R_ADDR_H) == 0 &&
          REG(Region, R_LEN) == VFF);
    return Vff[Region - 1];
}

static void PeerByte(UCHAR Value);
static BOOLEAN Interrupt(void);

// APDMA TX threshold (LEFT >= VFF - 7, at most seven bytes remain): the channel
// raises the flag and clears INT_EN by itself ("HW auto set to 0 when left size
// >= threshold", mtk-uart-apdma.c:173).
static void TxThreshold(void)
{
    if (!(REG(1, R_INT_EN) & 1) || VffUsed(1) > 7) return;
    REG(1, R_FLAG) |= 1;
    REG(1, R_INT_EN) &= ~1U;
}

// APDMA TX: the channel moves 8-byte bursts from the VFF to BTIF; a tail of
// fewer than eight bytes waits for FLUSH.
static void TxConsume(BOOLEAN All)
{
    if (!(REG(1, R_EN) & 1) || !(REG(0, 0x4c) & 2) || S.TxHold) return;
    const UCHAR *Memory = VffFor(1);
    unsigned Used = VffUsed(1), Count = All ? Used : Used & ~7U;
    for (unsigned Index = 0; Index < Count; ++Index) {
        unsigned Read = REG(1, R_RPT);
        PeerByte(Memory[Read & 0xffffU]);
        REG(1, R_RPT) = Advance(Read, 1);
        ++S.TxDmaBytes;
    }
    TxThreshold();
}

/* Let the modeled APDMA finish an asynchronous TX flush between IRQ/poll
 * passes. No driver stall is charged for this peripheral progress. */
static void AdvanceTxFlush(unsigned Microseconds)
{
    if (!S.FlushClearUs || !(REG(1, R_FLUSH) & 1)) return;
    if (Microseconds < S.FlushClearUs) {
        S.FlushClearUs -= Microseconds;
        return;
    }
    BOOLEAN WmtTail = REG(1, R_WPT) == 26U && REG(1, R_RPT) == 24U && VffUsed(1) == 2U;
    S.FlushClearUs = 0;
    REG(1, R_FLUSH) = 0;
    TxConsume(TRUE);
    REG(1, R_EN) = 0; /* hardware stops TX DMA when flush completes */
    if (WmtTail && REG(1, R_RPT) == REG(1, R_WPT) && VffUsed(1) == 0U)
        ++S.WmtTailDrained;
}

// APDMA RX: BTIF hands received bytes to the enabled channel, which writes
// them at WPT and raises the threshold flag (DMA_RX_THRE = 1).
static void RxPump(void)
{
    unsigned Moved = 0;
    if (!(REG(2, R_EN) & 1) || !(REG(0, 0x4c) & 1)) return;
    UCHAR *Memory = VffFor(2);
    while (S.RxHead < S.RxTail && VffUsed(2) < VFF) {
        unsigned Write = REG(2, R_WPT);
        Memory[Write & 0xffffU] = S.Rx[S.RxHead++];
        REG(2, R_WPT) = Advance(Write, 1);
        ++Moved;
    }
    if (Moved) REG(2, R_FLAG) |= 1;
}

ULONG READ_REGISTER_ULONG(volatile ULONG *Address)
{
    unsigned Region, Offset = Register(Address, &Region);
    CHECK((Offset & 3) == 0);
    S.Reads++;
    if (Region == 0 && Offset == 8) {
        RxPump();
        return (S.RxHead != S.RxTail && !(REG(0, 0x4c) & 1) ? 4U : 0U) | (S.Regs[0][1] & 2U);
    }
    if (Region == 2 && (Offset == R_WPT || Offset == R_VALID)) RxPump();
    if (Region && Offset == R_VALID) return VffUsed(Region);
    if (Region && Offset == R_LEFT) return VFF - VffUsed(Region);
    return S.Regs[Region][Offset / 4];
}

VOID WRITE_REGISTER_ULONG(volatile ULONG *Address, ULONG Value)
{
    unsigned Region, Offset = Register(Address, &Region);
    CHECK((Offset & 3) == 0 && (Region || Offset != 0));
    S.Writes++;
    S.DirectWrites += !S.Guard;
    S.BarrierPending = 1;
    if (S.LogOn && S.LogCount < RTL_NUMBER_OF(S.Log)) {
        S.Log[S.LogCount++] = (TEST_WRITE){Region, Offset, Value};
    }
    if (!Region) {
        S.Regs[0][Offset / 4] = Value;
        // Model a channel left running by an earlier owner at DMA start.
        if (Offset == 4 && (Value & 1) && S.ArmRxEnable) {
            S.ArmRxEnable = 0;
            REG(2, R_EN) = 1;
        }
        return;
    }
    ULONG *Target = &S.Regs[Region][Offset / 4];
    const unsigned Bit = DMA_BIT(Region);
    switch (Offset) {
    case R_FLAG:
        // TX acknowledges by clearing bit 0; RX flags are write-one-to-clear.
        *Target = Region == 1 ? Value : *Target & ~(Value & 3U);
        break;
    case R_INT_EN:
        *Target = Value;
        if (Region == 1) TxThreshold();
        break;
    case R_EN:
        if (Value & 1) (void)VffFor(Region);
        *Target = Value;
        break;
    case R_RST:
        CHECK(!(Value & ~3U));
        if (((Value & 1) && !(S.ResetStuck & Bit)) || ((Value & 2) && !(S.HardStuck & Bit))) {
            REG(Region, R_EN) = REG(Region, R_STOP) = 0;
        }
        *Target = 0;
        break;
    case R_STOP:
        *Target = (Value & 1) && (S.StopStuck & Bit);
        if ((Value & 1) && !((S.StopStuck | S.StopIgnored) & Bit)) REG(Region, R_EN) = 0;
        break;
    case R_FLUSH:
        CHECK(Region == 1);
        if (Value & 1) ++S.Flushes;
        if ((Value & 1) && REG(1, R_WPT) == 26U && REG(1, R_RPT) == 24U && VffUsed(1) == 2U)
            ++S.WmtTailPending;
        if ((Value & 1) && !S.FlushStuck && !S.FlushClearUs) {
            *Target = 0;
            TxConsume(TRUE);
            REG(1, R_EN) = 0; /* hardware stops TX DMA when flush completes */
        } else {
            *Target = Value;
        }
        break;
    case R_WPT:
        // RX WPT belongs to the device once its channel runs.
        CHECK(Region == 1 || !(REG(2, R_EN) & 1));
        CHECK(!(Value & ~0x1ffffU) && (Value & 0xffffU) < VFF);
        *Target = Value;
        if (Region == 1 && !S.DeferWmtTxBurst) TxConsume(FALSE);
        break;
    case R_RPT:
        CHECK(!(Value & ~0x1ffffU) && (Value & 0xffffU) < VFF);
        if (Region == 1) {
            CHECK(!(REG(1, R_EN) & 1));
        } else if (REG(2, R_EN) & 1) {
            // RPT may only release bytes the device has written.
            unsigned Old = *Target;
            unsigned Released = ((Value ^ Old) & 0x10000U) ?
                (Value & 0xffffU) + VFF - (Old & 0xffffU) : (Value & 0xffffU) - (Old & 0xffffU);
            CHECK(Released <= VffUsed(2));
        }
        *Target = Value;
        break;
    default:
        *Target = Value;
        break;
    }
}

// DMA mode never touches the PIO byte FIFO.
UCHAR READ_REGISTER_UCHAR(volatile UCHAR *Address)
{
    (void)Address;
    CHECK(!"PIO RX byte read");
    return 0;
}

VOID WRITE_REGISTER_UCHAR(volatile UCHAR *Address, UCHAR Value)
{
    (void)Address;
    (void)Value;
    CHECK(!"PIO TX byte write");
}

static void ReceiveBytes(const UCHAR *Bytes, unsigned Length)
{
    CHECK(S.RxTail + Length <= sizeof(S.Rx));
    memcpy(S.Rx + S.RxTail, Bytes, Length);
    S.RxTail += Length;
}

static MTK_STP_STATUS WritePeer(void *Context, const UCHAR *Bytes, unsigned Length, unsigned *Written)
{
    CHECK(!Context);
    ReceiveBytes(Bytes, Length);
    *Written = Length;
    return MtkStpOk;
}

/* The stock MT6789 power-on: command and event of each WMT step. The UTC
 * command is compared up to its time. */
static const struct { UCHAR Length, EventLength, Command[20], Event[16]; } PowerOn[] = {
    {20, 16, {1,8,16,0,2,1,0,1,8,0,0,0x80,0,0,0,0,0xff,0xff,0,0}, {2,8,4,0,0,0,0,1,8,0,0,0x80,0x89,0x67,0,0}},
    {20, 16, {1,8,16,0,2,1,0,1,0,0,0,0x80,0,0,0,0,0xff,0xff,0,0}, {2,8,4,0,0,0,0,1,0,0,0,0x80,0,0x8a,0,0}},
    {20, 16, {1,8,16,0,2,1,0,1,4,0,0,0x80,0,0,0,0,0xff,0xff,0,0}, {2,8,4,0,0,0,0,1,4,0,0,0x80,0x34,0x12,0,0}},
    {5, 10, {1,4,1,0,4}, {2,4,6,0,0,4,0x11,0,0,0}},
    {9, 6, {1,4,5,0,3,0xdb,0x0e,0x68,1}, {2,4,2,0,0,3}},
    {5, 10, {1,4,1,0,4}, {2,4,6,0,0,4,0xdb,0x0e,0x68,1}},
    {9, 5, {1,2,5,0,0x11,0x89,0x67,0,0}, {2,2,1,0,0}},
    {5, 9, {1,2,1,0,0x12}, {2,2,5,0,0,0x31,0x66,0,0}},
    {8, 5, {1,2,4,0,0x10,3,0xc0,0x0e}, {2,2,1,0,0}},
    {8, 6, {1,0x14,4,0,7,2,0,2}, {2,0x14,2,0,0,7}},
    {5, 6, {1,0x14,1,0,1}, {2,0x14,2,0,0,1}},
    {8, 5, {1,0x10,4,0,0x1e,0,0,0}, {2,0x10,1,0,0}},
    {8, 5, {1,0x10,4,0,0x1f,0,0,0}, {2,0x10,1,0,0}},
    {8, 5, {1,0x10,4,0,0x20,0,0,0}, {2,0x10,1,0,0}},
    {6, 6, {1,5,2,0,2,2}, {2,5,2,0,0,2}},
    {5, 6, {1,0xf0,9,0,2}, {2,0xf0,2,0,2,0}},
    {6, 6, {1,0xf0,2,0,3,1}, {2,0xf0,2,0,3,0}},
};
C_ASSERT(RTL_NUMBER_OF(PowerOn) == MtkWmtModeReady);
#define VENDOR_COMMANDS 6U
/* 2025-12-21 00:00:00 UTC at NowMs 0. */
#define TEST_UTC_US (1766275200ULL * 1000000U)

LONG InterlockedExchange(volatile LONG *Target, LONG Value)
{
    LONG Old = *Target;
    *Target = Value;
    return Old;
}

VOID KeQuerySystemTimePrecise(LARGE_INTEGER *Time)
{
    Time->QuadPart = 116444736000000000LL + (LONGLONG)(TEST_UTC_US * 10U + S.NowMs * 10000U);
}

/* A chip reset or the first start: the MCU knows no session. */
static void ChipBoot(void)
{
    MtkStpDecoderInit(&TestDecoder, MTK_STP_BTIF_MANDATORY);
    TestFull = FALSE;
    S.RxHead = S.RxTail = S.TxUsed = S.PowerSteps = S.BtOn = 0;
    S.AckAt = 0;
    S.Silent = S.SilentBoots != 0;
    S.SilentBoots -= S.Silent;
    ++S.Boots;
}

static void ChipSend(unsigned Channel, const UCHAR *Data, unsigned Length)
{
    UCHAR Wire[32];
    unsigned Bytes;
    if (TestFull) {
        CHECK(MtkStpFullTransmit(&TestPeer, Channel, Data, Length, S.NowMs) == MtkStpOk);
        return;
    }
    CHECK(MtkStpEncode(MTK_STP_BTIF_MANDATORY, Channel, Data, Length, Wire, sizeof(Wire), &Bytes) == MtkStpOk);
    ReceiveBytes(Wire, Bytes);
}

static void ChipAck(void)
{
    CHECK(MtkStpFullService(&TestPeer, S.NowMs) == MtkStpOk);
}

static UCHAR AssertByte(unsigned Index) { return (UCHAR)(Index * 37U + (Index >> 8)); }

/* The text of a firmware assert, a frame of STP task 5. Bytes of it and of what
 * follows leave the MCU before the reset. */
static void ChipAssert(unsigned Length, unsigned Bytes)
{
    UCHAR Frame[4 + 1024] = {0x80, (UCHAR)(0x50 | Length >> 8), (UCHAR)Length};
    if (TestFull) Frame[3] = (UCHAR)(Frame[0] + Frame[1] + Frame[2]);
    for (unsigned Index = 0; Index < Bytes; ++Index) Frame[4 + Index] = AssertByte(Index);
    ReceiveBytes(Frame, 4 + Bytes);
    S.Silent = TRUE;
}

static void ChipPowerOn(const MTK_STP_FRAME *Frame)
{
    const unsigned Step = S.PowerSteps;
    UCHAR Event[16];
    memcpy(Event, PowerOn[Step].Event, sizeof(Event));
    CHECK(Frame->Length == (Step == MtkWmtModeUtcSync ? 13U : PowerOn[Step].Length) &&
          !memcmp(Frame->Data, PowerOn[Step].Command, PowerOn[Step].Length));
    if (S.AssertBoots && Step == S.AssertStep) {
        --S.AssertBoots;
        ChipAssert(300, 340);
        return;
    }
    if (Step == MtkWmtModeUtcSync) {
        ULONG Time[2];
        memcpy(Time, Frame->Data + 5, sizeof(Time));
        CHECK(Time[1] < 1000000U && Time[0] * 1000000ULL + Time[1] == TEST_UTC_US + S.NowMs * 1000U);
    }
    if (Step == MtkWmtModeQueryAdie) ++S.AdieFrames;
    if (Step == MtkWmtModeQueryAdie && S.AdieRejectCount) {
        --S.AdieRejectCount;
        Event[4] = 1;
        S.PowerSteps -= S.AdieFrames & 1U; /* stock asks once more */
    } else if ((Step == MtkWmtModeSetFull && S.RejectMode) || (S.RejectStep && Step == S.RejectStep)) {
        Event[4] = 1;
    }
    ++S.PowerSteps;
    if (Step == MtkWmtModeQueryFull && S.DelayAck) {
        /* The event overtakes the ACK of its command. */
        TestPeer.RxNext = (TestPeer.RxNext - 1U) & 7U;
        ChipSend(MTK_STP_WMT_CHANNEL, Event, PowerOn[Step].EventLength);
        TestPeer.RxNext = (TestPeer.RxNext + 1U) & 7U;
        TestPeer.AckPending = 1;
        S.AckAt = S.NowMs + 25;
        return;
    }
    ChipSend(MTK_STP_WMT_CHANNEL, Event, PowerOn[Step].EventLength);
    if (Step == MtkWmtModeSetFull) {
        TestFull = TRUE;
        CHECK(MtkStpFullInit(&TestPeer, NULL, WritePeer) == MtkStpOk);
    }
}

static void ChipThermal(const MTK_STP_FRAME *Frame)
{
    UCHAR Op = Frame->Data[4];
    CHECK(Frame->Length == 5 && !memcmp(Frame->Data, (const UCHAR[]){1,0x11,1,0}, 4) && Op >= 1 && Op <= 3);
    CHECK(TempCount < sizeof(TempCommands));
    TempCommands[TempCount++] = Op;
    UCHAR Response[] = {2,0x11,Op == 2 ? 2 : 1,0,Op == TempInvalid,TempValue};
    if (TempSilent != Op) ChipSend(MTK_STP_WMT_CHANNEL, Response, Op == 2 ? 6 : 5);
    else ChipAck();
}

static void ChipFunction(const MTK_STP_FRAME *Frame)
{
    UCHAR Reply[] = {2, 6, 1, 0, 0};
    const unsigned Function = Frame->Data[4], On = Frame->Data[5];
    CHECK(Frame->Length == 6 && !memcmp(Frame->Data, (const UCHAR[]){1,6,2,0}, 4) && On <= 1);
    if (Function == MTK_WMT_FUNCTION_BT) {
        ++S.RadioFrames;
        CHECK(S.BtOn != On);
        /* 1: no ACK, 2: no event, 3: rejected. */
        if (On && S.RadioSilent == 1) return;
        if (On && S.RadioSilent == 2) { ChipAck(); return; }
        Reply[4] = On && S.RadioSilent == 3;
        if (!Reply[4]) S.BtOn = On;
        S.VendorCommands = 0;
    } else {
        CHECK(S.RadioCaps & (1U << Function));
        ++S.ClientControlFrames;
        if (S.SilentSharedControl) { ChipAck(); return; }
    }
    ChipSend(MTK_STP_WMT_CHANNEL, Reply, sizeof(Reply));
}

static void ChipVendor(const MTK_STP_FRAME *Frame)
{
    static const USHORT Opcodes[VENDOR_COMMANDS] = {0xfc1a, 0xfc79, 0xfc2d, 0xfc93, 0xfc7a, 0x0c03};
    static const UCHAR Lengths[VENDOR_COMMANDS] = {6, 8, 255, 96, 7, 0};
    const UCHAR *H4 = Frame->Data;
    USHORT Opcode = (USHORT)(H4[1] | (H4[2] << 8));
    CHECK(H4[0] == 1 && Opcode == Opcodes[S.VendorCommands] &&
          H4[3] == Lengths[S.VendorCommands] && Frame->Length == 4U + H4[3]);
    if (Opcode == 0xfc1a)
        for (unsigned I = 0; I < 6; ++I) CHECK(S.BdAddress[5 - I] == H4[4 + I]);
    if (Opcode == 0xfc79) {
        CHECK(H4[4] == (S.VendorAdie == 0x6631U ? 7 : 8));
        CHECK(H4[8] == (S.VendorAdie == 0x6631U ? 5 : 6));
    }
    ++S.VendorCommands;
    UCHAR Event[] = {4, 0x0e, 4, 1, H4[1], H4[2], (UCHAR)(S.RejectVendor == Opcode)};
    UCHAR Rejected[] = {4, 0x0f, 4, 1, 1, H4[1], H4[2]};
    if (S.VendorCommandStatus && S.RejectVendor == Opcode) ChipSend(MTK_BT_STP_CHANNEL, Rejected, sizeof(Rejected));
    else if (S.SilentVendor != Opcode) ChipSend(MTK_BT_STP_CHANNEL, Event, sizeof(Event));
    else ChipAck();
}

/* Host data is not acknowledged until AckLink, unless clients share the link. */
static void ChipData(const MTK_STP_FRAME *Frame)
{
    if (Frame->Channel == MTK_BT_STP_CHANNEL && S.DataFrames <= RTL_NUMBER_OF(S.DataTags))
        S.DataTags[S.DataFrames - 1] = Frame->Data[1];
    if (Frame->Channel != MTK_BT_STP_CHANNEL) {
        CHECK((S.RadioCaps & (1U << Frame->Channel)) && Frame->Length > 0);
        ++S.ClientDataFrames;
        DataDuringThermal += Owner.ThermalActive;
    }
    if (S.RadioCaps) ChipAck();
}

static void ChipFrame(const MTK_STP_FRAME *Frame)
{
    if (Frame->Channel != MTK_STP_WMT_CHANNEL)
        if (Frame->Channel == MTK_BT_STP_CHANNEL && S.VendorCommands < VENDOR_COMMANDS) ChipVendor(Frame);
        else ChipData(Frame);
    else if (S.PowerSteps < RTL_NUMBER_OF(PowerOn)) ChipPowerOn(Frame);
    else if (Frame->Data[1] == 0x11) ChipThermal(Frame);
    else ChipFunction(Frame);
}

/* Count the frame that Value ends on the wire, retransmissions included. */
static void CountFrame(UCHAR Value)
{
    CHECK(S.TxUsed < sizeof(S.Tx));
    S.Tx[S.TxUsed++] = Value;
    unsigned Prefix = S.Tx[0] == 0x7f ? 4U : 0U;
    if (S.TxUsed < Prefix + 4U) return;
    const UCHAR *Header = S.Tx + Prefix;
    unsigned Payload = ((unsigned)(Header[1] & 15U) << 8) | Header[2], Channel = (Header[1] >> 4) & 7U;
    if (S.TxUsed < Prefix + 4U + (Payload ? Payload + 2U : 0U)) return;
    S.TxUsed = 0;
    ++S.TxFrames;
    if (!Payload) {
        ++S.Acks;
    } else if (S.BtOn && S.VendorCommands == VENDOR_COMMANDS && Channel != MTK_STP_WMT_CHANNEL) {
        if (Channel == MTK_BT_STP_CHANNEL) {
            ++S.DataFrames;
            S.DataPayloadBytes = Payload;
        }
        if (S.RadioCaps) {
            CHECK(S.SharedTxCount < RTL_NUMBER_OF(S.SharedTxChannels));
            S.SharedTxChannels[S.SharedTxCount++] = Channel;
        }
    }
}

// The BTIF peer sees the bytes the TX channel moves out of the VFF.
static void PeerByte(UCHAR Value)
{
    MTK_STP_FRAME Frame;
    unsigned Consumed;
    CountFrame(Value);
    if (S.Silent) return;
    MTK_STP_STATUS Status = TestFull ? MtkStpFullReceive(&TestPeer, &Value, 1, &Consumed, &Frame) :
                                       MtkStpReceive(&TestDecoder, &Value, 1, &Consumed, &Frame);
    CHECK((Status == MtkStpNeedMore || Status == MtkStpFrameReady) && Consumed == 1);
    if (Status != MtkStpFrameReady) return;
    if (TestFull) CHECK(MtkStpFullAccept(&TestPeer) == MtkStpOk);
    ChipFrame(&Frame);
}

VOID TestDsb(unsigned Barrier)
{
    CHECK(Barrier == 15 && S.Lock && (S.Guard || S.Token));
    S.Barriers += S.BarrierPending;
    S.BarrierPending = 0;
}

VOID KeStallExecutionProcessor(ULONG Microseconds)
{
    CHECK(S.Lock && S.Token && Microseconds && Microseconds <= 100);
    S.StallUs += Microseconds;
    S.HoldStallUs += Microseconds;
    AdvanceTxFlush(Microseconds);
}

ULONGLONG KeQueryInterruptTimePrecise(ULONGLONG *Counter)
{
    CHECK(Counter);
    *Counter = 0;
    return S.NowMs * 10000;
}

NTSTATUS KeDelayExecutionThread(int Mode, BOOLEAN Alertable, const LARGE_INTEGER *Delay)
{
    CHECK(!S.Lock && !S.Guard && Mode == KernelMode && !Alertable && Delay->QuadPart == -10000);
    ++S.NowMs;
    AdvanceTxFlush(1000U);
    if (TimerDue && TimerDue <= S.NowMs) {
        TimerDue = 0;
        BtifRetryTimeout(TIMER);
    }
    if (S.AckAt && S.NowMs == S.AckAt) {
        CHECK(Owner.Negotiating && Owner.Mode.Link.TxLength);
        ChipAck();
    }
    if (TestFull && TestPeer.TxLength && S.NowMs - TestPeer.LastSendMs >= MTK_STP_FULL_ACK_MS) ChipAck();
    if (S.RemoveDuringWait) {
        S.RemoveDuringWait = 0;
        S.Lost = 1;
        TargetConfig.EvtIoTargetRemoveComplete(TARGET);
    }
    if (S.Connected) (void)Interrupt();
    if (S.OnDelay) S.OnDelay();
    return STATUS_SUCCESS;
}

VOID RtlCopyMemory(PVOID To, const void *From, SIZE_T Bytes) { memcpy(To, From, Bytes); }
PVOID RtlSecureZeroMemory(PVOID Memory, SIZE_T Bytes) { memset(Memory, 0, Bytes); return Memory; }
PVOID ExAllocatePool2(ULONGLONG Flags, SIZE_T Bytes, ULONG Tag)
{
    CHECK(Flags == POOL_FLAG_PAGED && Tag != 0);
    return calloc(1, Bytes);
}
VOID ExFreePool(PVOID Memory) { CHECK(Memory); free(Memory); }

NTSTATUS MtkNvReadRecord(PDRIVER_OBJECT Driver, PCSTR Path, PVOID Buffer, ULONG Bytes, PKEVENT Cancel,
                         ULONG Seconds, MTK_NV_RECORD *Record)
{
    CHECK(!Driver && !Cancel && !Seconds && !S.Lock && !S.Token);
    CHECK(!strcmp(Path, "APCFG/APRDEB/BT_Addr") && Bytes == MTK_BT_NVRAM_RECORD_BYTES);
    ++S.FactoryReads;
    memset(Record, 0, sizeof(*Record));
    if (!S.FactoryNvram) return STATUS_OBJECT_NAME_NOT_FOUND;
    memcpy(Buffer, FactoryAddressFixture, sizeof(FactoryAddressFixture));
    return STATUS_SUCCESS;
}
VOID ObReferenceObject(PDEVICE_OBJECT Object) { CHECK(Object == PROVIDER); ++S.PdoRef; }
VOID ObDereferenceObject(PDEVICE_OBJECT Object) { CHECK(Object == PROVIDER && S.PdoRef); --S.PdoRef; }

static VOID RefConn(PVOID Context) { CHECK(Context == PROVIDER); ++S.Ref; }
static VOID DerefConn(PVOID Context) { CHECK(Context == PROVIDER && S.Ref && !S.Lock && !S.Token); --S.Ref; }

/* Acquire may sleep and reset CONN: it runs without the owner lock. */
static NTSTATUS AcquireConn(PVOID Context, PULONGLONG Token)
{
    CHECK(Context == PROVIDER && S.Ref && !S.Lock && S.StartLock && !S.Token);
    Observe();
    ++S.Acquires;
    *Token = 0;
    if (S.AcquireStatus != STATUS_SUCCESS) return S.AcquireStatus;
    if (S.NeedReset) {
        S.NeedReset = 0;
        S.Session = 0;
        ++S.Resets;
    }
    if (!S.Session) ChipBoot();
    *Token = S.Token = ++S.NextToken;
    return STATUS_SUCCESS;
}

static NTSTATUS AccessConn(PVOID Context, ULONGLONG Token, MTK_CONN_BTIF_ACCESS *Op, PVOID Arg)
{
    CHECK(Context == PROVIDER && S.Ref && S.Lock && !S.Guard && Token && Token == S.Token);
    Observe();
    ++S.Access;
    if (S.Lost) {
        return STATUS_DEVICE_REMOVED;
    }
    S.Guard = 1;
    if (S.RadioWakeDuringAccess) {
        S.RadioWakeDuringAccess = FALSE;
        CHECK(S.RadioWake != NULL);
        S.RadioWake(S.RadioWakeContext);
    }
    NTSTATUS Status = Op(Arg);
    CHECK(!S.BarrierPending);
    S.Guard = 0;
    return Status;
}

static NTSTATUS ReleaseConn(PVOID Context, ULONGLONG Token, BOOLEAN Quiesced)
{
    CHECK(Context == PROVIDER && S.Ref && S.Lock && !S.Guard && Token && Token == S.Token && !S.RadioWake);
    // A quiesced release requires a masked controller, both DMA channels and
    // BTIF DMA mode off, and Bluetooth switched off in the MCU.
    CHECK(!Quiesced || (!S.Lost && !(S.Regs[0][1] & 3) && !Owner.Fifo.Owned && !Owner.Fifo.Running &&
                        !Owner.Dma.Live && !(REG(0, 0x4c) & 3) && !(REG(1, R_EN) & 1) &&
                        !(REG(2, R_EN) & 1) && !S.BtOn));
    ++S.Releases;
    S.Quiesced += Quiesced;
    S.NeedReset |= !Quiesced;
    S.Token = 0;
    S.Reset = NULL;
    return S.Lost ? STATUS_DEVICE_REMOVED : STATUS_SUCCESS;
}

static NTSTATUS ClaimConn(PVOID Context, ULONGLONG Token, PULONGLONG Session, BOOLEAN *Fresh)
{
    CHECK(Context == PROVIDER && S.Ref && S.Lock && !S.Guard && Token && Token == S.Token);
    Observe();
    *Fresh = !S.Session;
    if (*Fresh) {
        S.Session = Token;
    }
    *Session = S.Session;
    return S.Lost ? STATUS_DEVICE_REMOVED : STATUS_SUCCESS;
}

/* The session's whole WMT software init precedes the report. */
static NTSTATUS ReadyConn(PVOID Context, ULONGLONG Token, MTK_CONN_BTIF_RESET *Reset, PVOID ResetContext)
{
    CHECK(Context == PROVIDER && S.StartLock && !S.Lock && Token == S.Token && !S.Reset &&
          Reset == BtifResetRequest && ResetContext == &Owner);
    CHECK(S.PowerSteps == RTL_NUMBER_OF(PowerOn) && !S.BtOn && Owner.ModeSession == S.Session);
    S.Reset = Reset;
    S.ResetContext = ResetContext;
    ++S.WmtReadies;
    return STATUS_SUCCESS;
}

NTSTATUS IoGetDeviceInterfaces(const GUID *Class, PDEVICE_OBJECT Pdo, ULONG Flags, PWSTR *Paths)
{
    CHECK(!memcmp(Class, &GUID_DEVINTERFACE_MTK_CONN_BTIF, sizeof(*Class)) && !Pdo && !Flags && !S.Lock);
    Observe();
    static const wchar_t Empty[] = L"\0";
    static const wchar_t One[] = L"\\??\\WCN0\0";
    static const wchar_t Two[] = L"\\??\\WCN0\0\\??\\WCN1\0";
    const wchar_t *Data = S.Paths == 1 ? One : S.Paths ? Two : Empty;
    size_t Size = S.Paths == 1 ? sizeof(One) : S.Paths ? sizeof(Two) : sizeof(Empty);
    *Paths = malloc(Size);
    CHECK(*Paths);
    memcpy(*Paths, Data, Size);
    return STATUS_SUCCESS;
}

NTSTATUS WdfIoTargetCreate(WDFDEVICE Device, WDF_OBJECT_ATTRIBUTES *Attrs, WDFIOTARGET *Target)
{
    CHECK(Device == DEVICE && !Attrs && !S.Lock);
    *Target = TARGET;
    return STATUS_SUCCESS;
}

NTSTATUS WdfIoTargetOpen(WDFIOTARGET Target, WDF_IO_TARGET_OPEN_PARAMS *Params)
{
    CHECK(Target == TARGET && Owner.Target == TARGET && !S.Lock);
    CHECK(!wcscmp(Params->Name.Buffer, L"\\??\\WCN0"));
    CHECK(Params->Access == FILE_READ_ATTRIBUTES && Params->ShareAccess == (FILE_SHARE_READ | FILE_SHARE_WRITE));
    CHECK(Params->EvtIoTargetQueryRemove(Target) == STATUS_DEVICE_BUSY && Params->EvtIoTargetRemoveComplete);
    TargetConfig = *Params;
    ++S.Opens;
    return STATUS_SUCCESS;
}

WDFDEVICE WdfIoTargetGetDevice(WDFIOTARGET Target) { CHECK(Target == TARGET); return DEVICE; }

static NTSTATUS TestGetAdie(PVOID Context, ULONGLONG Token, PULONG Adie)
{
    CHECK(S.Lock && Context == PROVIDER && Token == S.Token);
    *Adie = S.VendorAdie;
    return STATUS_SUCCESS;
}

static NTSTATUS TestBindRadio(PVOID Context, ULONGLONG Token,
    MTK_CONN_BTIF_RADIO_WAKE *Wake, PVOID WakeContext, MTK_CONN_BTIF_RADIO *Radio)
{
    CHECK(Context == PROVIDER && Token == S.Token && S.Lock && !S.Guard);
    Observe();
    if (!Radio) {
        MtkRadioStop(&S.Channels);
        S.RadioWake = NULL;
        return STATUS_SUCCESS;
    }
    if (!S.RadioCaps) return STATUS_NOT_SUPPORTED;
    CHECK(Wake && WakeContext == TIMER && MtkRadioStart(&S.Channels, S.RadioCaps) == MtkRadioOk);
    S.RadioWake = Wake;
    S.RadioWakeContext = WakeContext;
    *Radio = (MTK_CONN_BTIF_RADIO){&S.Channels, MtkRadioNextTx, MtkRadioTxPosted,
                                   MtkRadioControlReply, MtkRadioReceive, MtkRadioStop};
    return STATUS_SUCCESS;
}

NTSTATUS WdfIoTargetQueryForInterface(WDFIOTARGET Target, const GUID *Id, INTERFACE *Header,
                                    USHORT Size, USHORT Version, void *Data)
{
    CHECK(Target == TARGET && !S.Lock && !Data);
    CHECK(!memcmp(Id, &GUID_MTK_CONN_BTIF_INTERFACE, sizeof(*Id)) &&
          Size == sizeof(MTK_CONN_BTIF_INTERFACE) && Version == MTK_CONN_BTIF_INTERFACE_VERSION);
    if (S.RemoveDuringQuery) {
        S.Lost = 1;
        TargetConfig.EvtIoTargetRemoveComplete(TARGET);
    }
    *(MTK_CONN_BTIF_INTERFACE *)Header = (MTK_CONN_BTIF_INTERFACE){
        {Size, (USHORT)(Version + S.BadInterface), PROVIDER, RefConn, DerefConn},
        AcquireConn, AccessConn, ReleaseConn, ClaimConn, TestGetAdie, ReadyConn, TestBindRadio
    };
    Header->InterfaceReference(Header->Context);
    return STATUS_SUCCESS;
}

PDEVICE_OBJECT WdfIoTargetWdmGetTargetPhysicalDevice(WDFIOTARGET Target)
{
    CHECK(Target == TARGET && S.Lock && !S.Lost);
    return PROVIDER;
}

VOID WdfIoTargetClose(WDFIOTARGET Target) { CHECK(Target == TARGET && !S.Lock); ++S.Closes; }

VOID WdfObjectDelete(WDFOBJECT Object)
{
    CHECK(!S.Lock);
    if (Object == ENABLER) {
        // VFF memory is freed only once no channel can still move it: our
        // channels are stopped, or BTIF no longer requests DMA in that direction.
        CHECK(!Owner.Dma.Live && S.Enablers > S.EnablerDeletes);
        for (unsigned Region = 1; Region <= 2; ++Region) {
            CHECK(!(REG(Region, R_EN) & 1) || REG(Region, R_ADDR) != (ULONG)S.La[Region - 1] ||
                  !(REG(0, 0x4c) & (Region == 1 ? 2U : 1U)));
        }
        ++S.EnablerDeletes;
        memset(Vff, 0xdd, sizeof(Vff));
        return;
    }
    CHECK(Object == TARGET && !Owner.Target);
    ++S.Deletes;
}

VOID WdfDeviceSetFailed(WDFDEVICE Device, ULONG How)
{
    CHECK(Device == DEVICE && !S.Lock && How == WdfDeviceFailedNoRestart);
    ++S.Failed;
}

PDEVICE_OBJECT WdfDeviceWdmGetPhysicalDevice(WDFDEVICE Device) { CHECK(Device == DEVICE); return PDO; }
PDEVICE_OBJECT WdfDeviceWdmGetDeviceObject(WDFDEVICE Device) { CHECK(Device == DEVICE); return FDO; }
VOID IoInvalidateDeviceRelations(PDEVICE_OBJECT Pdo, DEVICE_RELATION_TYPE Type)
{
    CHECK(Pdo == PDO && Type == PowerRelations && !S.Lock);
    ++S.Relations;
}
NTSTATUS WdfDeviceWdmDispatchPreprocessedIrp(WDFDEVICE Device, PIRP Irp)
{
    CHECK(Device == DEVICE && !S.Lock && Irp->Skipped == 1);
    return Irp->IoStatus.Status;
}

/* StartLock is taken first. */
VOID WdfWaitLockAcquire(WDFWAITLOCK Lock, const LARGE_INTEGER *Timeout)
{
    CHECK(!Timeout && !S.Lock);
    if (Lock == START_LOCK) {
        CHECK(!S.StartLock);
        S.StartLock = 1;
        return;
    }
    CHECK(Lock == LOCK);
    S.Lock = 1;
    S.HoldStallUs = 0;
}

VOID WdfWaitLockRelease(WDFWAITLOCK Lock)
{
    if (Lock == START_LOCK) {
        CHECK(S.StartLock && !S.Lock);
        S.StartLock = 0;
        return;
    }
    CHECK(Lock == LOCK && S.Lock && !S.Guard);
    // Every bounded hardware wait under the owner lock stays well below 100 ms.
    CHECK(S.HoldStallUs < 100000);
    if (S.HoldStallUs > S.MaxHoldStallUs) S.MaxHoldStallUs = S.HoldStallUs;
    S.Lock = 0;
}

/* The driver's threads run where the test lets them. */
NTSTATUS IoCreateSystemThread(PVOID Object, HANDLE *Thread, ULONG Access, OBJECT_ATTRIBUTES *Attributes,
                              HANDLE Process, PVOID Client, PKSTART_ROUTINE Routine, PVOID Context)
{
    const BOOLEAN Flush = Routine == BtifFlushKey;
    CHECK(Object == FDO && Access == THREAD_ALL_ACCESS && !Process && !Client && !S.Lock && !S.StartLock);
    CHECK(Attributes->Attributes == OBJ_KERNEL_HANDLE && !Attributes->ObjectName && !Attributes->RootDirectory);
    CHECK(Flush ? Context == KEY && !S.FlushPending : Routine == BtifWorker && Context == DEVICE && !S.Worker);
    if (S.ThreadStatus != STATUS_SUCCESS) return S.ThreadStatus;
    *(Flush ? &S.FlushPending : &S.Worker) = 1;
    ++S.Threads;
    *Thread = Flush ? FLUSHER : WORKER;
    return STATUS_SUCCESS;
}

/* One pass of the worker, which then waits again. */
static void WorkerPass(void)
{
    CHECK(S.Worker && !Owner.WorkerExit && !S.Lock && !S.StartLock);
    S.WorkerWoke = 0;
    BtifWorker(DEVICE);
    CHECK(Owner.WorkerExit && !S.Lock && !S.StartLock && Owner.Settled.Signaled);
    Owner.WorkerExit = FALSE;
}

/* Run the bring-up or recovery that is due; false if none is. */
static BOOLEAN RunWork(void)
{
    if (!Owner.Work.Signaled) return FALSE;
    WorkerPass();
    // A try that failed on the way woke the worker again: nothing is left to do.
    if (Owner.Work.Signaled) {
        const unsigned Acquires = S.Acquires;
        WorkerPass();
        CHECK(S.Acquires == Acquires && !Owner.Work.Signaled);
    }
    return TRUE;
}

/* ReleaseHardware ends the worker, whatever was still due. */
NTSTATUS ZwWaitForSingleObject(HANDLE Handle, BOOLEAN Alertable, LARGE_INTEGER *Timeout)
{
    const unsigned Access = S.Access, Acquires = S.Acquires;
    CHECK(Handle == WORKER && S.Worker && !Alertable && !Timeout && !S.Lock && !S.StartLock);
    CHECK(Owner.WorkerExit && Owner.Work.Signaled);
    S.WorkerWoke = 0;
    BtifWorker(DEVICE);
    CHECK(S.Access == Access && S.Acquires == Acquires && !Owner.Work.Signaled);
    S.Worker = 0;
    return STATUS_SUCCESS;
}

static void RunFlush(void)
{
    if (!S.FlushPending) return;
    S.FlushPending = 0;
    BtifFlushKey(KEY);
}

VOID KeInitializeSpinLock(KSPIN_LOCK *Lock) { *Lock = 0; }
VOID KeAcquireSpinLock(KSPIN_LOCK *Lock, KIRQL *OldIrql)
{
    CHECK(*Lock == 0);
    *OldIrql = 0;
    *Lock = 1;
}
VOID KeReleaseSpinLock(KSPIN_LOCK *Lock, KIRQL OldIrql)
{
    CHECK(*Lock == 1 && OldIrql == 0);
    *Lock = 0;
}

VOID KeInitializeEvent(KEVENT *Event, int Type, BOOLEAN State)
{
    CHECK(Event == &Owner.Work || Event == &Owner.ControlProgress ?
          Type == SynchronizationEvent : Event == &Owner.Settled && Type == NotificationEvent);
    Event->Signaled = State;
}

LONG KeSetEvent(KEVENT *Event, LONG Increment, BOOLEAN Wait)
{
    CHECK((Event == &Owner.Work || Event == &Owner.Settled || Event == &Owner.ControlProgress) &&
          !Increment && !Wait);
    const LONG Old = Event->Signaled;
    Event->Signaled = TRUE;
    return Old;
}

VOID KeClearEvent(KEVENT *Event) { CHECK(Event == &Owner.Settled); Event->Signaled = FALSE; }

NTSTATUS KeWaitForSingleObject(PVOID Object, int Reason, int Mode, BOOLEAN Alertable, LARGE_INTEGER *Timeout)
{
    CHECK(Reason == Executive && Mode == KernelMode && !Alertable && !S.Lock);
    if (Object == &Owner.ControlProgress) {
        CHECK(Timeout && Timeout->QuadPart == -10000 && S.StartLock);
        if (!Owner.ControlProgress.Signaled)
            (void)KeDelayExecutionThread(Mode, Alertable, Timeout);
        if (!Owner.ControlProgress.Signaled) {
            ++S.ControlTimeouts;
            return STATUS_TIMEOUT;
        }
        ++S.ControlWakes;
        Owner.ControlProgress.Signaled = FALSE;
        return STATUS_SUCCESS;
    }
    CHECK(!S.StartLock);
    if (Object == &Owner.Work) {
        CHECK(S.Worker && !Timeout && (S.WorkerWoke || Owner.Work.Signaled));
        // The second wait of a pass gives the thread back to the test.
        if (S.WorkerWoke) Owner.WorkerExit = TRUE;
        else Owner.Work.Signaled = FALSE;
        S.WorkerWoke = 1;
        return STATUS_SUCCESS;
    }
    CHECK(Object == &Owner.Settled && Timeout->QuadPart == -185000000LL);
    // The bring-up runs on, unless the test holds it back.
    if (!Owner.Settled.Signaled && !S.WorkHeld) CHECK(RunWork());
    if (Owner.Settled.Signaled) return STATUS_SUCCESS;
    S.NowMs += 18500;
    return STATUS_TIMEOUT;
}

NTSTATUS WdfTimerCreate(WDF_TIMER_CONFIG *Config, WDF_OBJECT_ATTRIBUTES *Attrs, WDFTIMER *Timer)
{
    CHECK(Attrs->ParentObject == DEVICE && Attrs->ExecutionLevel == WdfExecutionLevelPassive);
    CHECK(Config->Callback == BtifRetryTimeout && !Config->AutomaticSerialization);
    *Timer = TIMER;
    return STATUS_SUCCESS;
}

WDFOBJECT WdfTimerGetParentObject(WDFTIMER Timer)
{
    CHECK(Timer == TIMER);
    return DEVICE;
}

BOOLEAN WdfTimerStart(WDFTIMER Timer, LONGLONG Due)
{
    CHECK(Timer == TIMER && Due < 0);
    CHECK(S.Lock || (S.RadioWake && Due == WDF_REL_TIMEOUT_IN_MS(1)));
    BOOLEAN Pending = TimerDue != 0;
    TimerDue = S.NowMs + (ULONGLONG)(-Due) / 10000U;
    return Pending;
}

BOOLEAN WdfTimerStop(WDFTIMER Timer, BOOLEAN Wait)
{
    CHECK(Timer == TIMER);
    CHECK(Wait ? (!S.Lock && Owner.RetryTimerLock == 0) :
                 (S.Lock && Owner.RetryTimerLock == 1));
    ++S.TimerStops;
    BOOLEAN Pending = TimerDue != 0;
    TimerDue = 0;
    return Pending;
}

NTSTATUS WdfWaitLockCreate(WDF_OBJECT_ATTRIBUTES *Attrs, WDFWAITLOCK *Lock)
{
    CHECK(Attrs->ParentObject == DEVICE && (Lock == &Owner.Lock || Lock == &Owner.StartLock));
    *Lock = Lock == &Owner.Lock ? LOCK : START_LOCK;
    return STATUS_SUCCESS;
}

NTSTATUS WdfInterruptCreate(WDFDEVICE Device, WDF_INTERRUPT_CONFIG *Config,
                            WDF_OBJECT_ATTRIBUTES *Attrs, WDFINTERRUPT *Interrupt)
{
    Observe();
    const unsigned Line = ++S.Interrupts;
    CHECK(Line <= 2 && Device == DEVICE && !Attrs && !S.Lock && !S.Token);
    CHECK(Config->PassiveHandling && Config->WaitLock == NULL && Owner.Lock == LOCK &&
          !Config->EvtInterruptWorkItem && Config->EvtInterruptIsr == BtifInterrupt);
    CHECK(Config->InterruptRaw == &Lists[0].R[3 + Line] && Config->InterruptTranslated == &Lists[1].R[3 + Line]);
    CHECK(Config->InterruptRaw->u.Interrupt.Vector == BtifGsi[Line] &&
          Config->InterruptTranslated->u.Interrupt.Vector == 0x80 + Line);
    IrqConfigs[Line] = *Config;
    if (S.IrqStatus != STATUS_SUCCESS && Line == (S.IrqFailAt ? S.IrqFailAt : 1U)) {
        *Interrupt = NULL;
        return S.IrqStatus;
    }
    *Interrupt = Irqs[Line];
    return STATUS_SUCCESS;
}

WDFDEVICE WdfInterruptGetDevice(WDFINTERRUPT Interrupt)
{
    CHECK(Interrupt == IRQ_TX || Interrupt == IRQ_RX);
    return DEVICE;
}

VOID WdfDeviceSetAlignmentRequirement(WDFDEVICE Device, ULONG Requirement)
{
    CHECK(Device == DEVICE && !S.Lock);
    S.Alignment = Requirement + 1;
}

NTSTATUS WdfDmaEnablerCreate(WDFDEVICE Device, WDF_DMA_ENABLER_CONFIG *Config,
                             WDF_OBJECT_ATTRIBUTES *Attrs, WDFDMAENABLER *Enabler)
{
    CHECK(Device == DEVICE && !Attrs && !S.Lock && S.Alignment == 8);
    Observe();
    CHECK(Config->Profile == WdfDmaProfilePacket && Config->MaximumLength == VFF);
    CHECK(S.Enablers == S.EnablerDeletes);
    *Enabler = NULL;
    if (S.EnablerStatus != STATUS_SUCCESS) return S.EnablerStatus;
    ++S.Enablers;
    S.Buffers = 0;
    *Enabler = ENABLER;
    return STATUS_SUCCESS;
}

NTSTATUS WdfCommonBufferCreate(WDFDMAENABLER Enabler, size_t Length, WDF_OBJECT_ATTRIBUTES *Attrs,
                               WDFCOMMONBUFFER *Buffer)
{
    CHECK(Enabler == ENABLER && Length == VFF && !Attrs && !S.Lock && S.Buffers < 2);
    *Buffer = NULL;
    if (S.BufferFail == S.Buffers + 1) return STATUS_INSUFFICIENT_RESOURCES;
    memset(Vff[S.Buffers], 0xcc, VFF); // must be zeroed as by __GFP_ZERO
    *Buffer = S.Buffers ? BUFFER1 : BUFFER0;
    ++S.Buffers;
    return STATUS_SUCCESS;
}

static unsigned BufferIndex(WDFCOMMONBUFFER Buffer)
{
    CHECK(Buffer == BUFFER0 || Buffer == BUFFER1);
    return Buffer == BUFFER1;
}

PVOID WdfCommonBufferGetAlignedVirtualAddress(WDFCOMMONBUFFER Buffer) { return Vff[BufferIndex(Buffer)]; }
PHYSICAL_ADDRESS WdfCommonBufferGetAlignedLogicalAddress(WDFCOMMONBUFFER Buffer)
{
    return (PHYSICAL_ADDRESS){.QuadPart = (LONGLONG)S.La[BufferIndex(Buffer)]};
}
size_t WdfCommonBufferGetLength(WDFCOMMONBUFFER Buffer)
{
    (void)BufferIndex(Buffer);
    return S.BufferLength ? S.BufferLength : VFF;
}

VOID WdfDeviceInitSetPnpPowerEventCallbacks(PWDFDEVICE_INIT Init, WDF_PNPPOWER_EVENT_CALLBACKS *C)
{
    CHECK(Init);
    if (Init == PDO_INIT) ChildCallbacks = *C;
    else Callbacks = *C;
}

NTSTATUS WdfDeviceInitAssignWdmIrpPreprocessCallback(PWDFDEVICE_INIT Init,
                  EVT_WDFDEVICE_WDM_IRP_PREPROCESS *Callback, UCHAR Major, UCHAR *Minor, ULONG Count)
{
    CHECK(Init && Callback == BtifQueryRelations && Major == IRP_MJ_PNP);
    CHECK(Count == 1 && *Minor == IRP_MN_QUERY_DEVICE_RELATIONS);
    return STATUS_SUCCESS;
}

NTSTATUS WdfDeviceCreate(PWDFDEVICE_INIT *Init, WDF_OBJECT_ATTRIBUTES *Attrs, WDFDEVICE *Device)
{
    CHECK(Init && *Init && Attrs && Device);
    CHECK(Attrs->ExecutionLevel == WdfExecutionLevelPassive &&
          Attrs->SynchronizationScope == WdfSynchronizationScopeNone);
    if (*Init == (PWDFDEVICE_INIT)1) {
        CHECK(Attrs->ContextSize == sizeof(Owner));
        *Device = NT_SUCCESS(S.CreateStatus) ? DEVICE : NULL;
        return S.CreateStatus;
    }
    CHECK(*Init == PDO_INIT && Attrs->ContextSize == sizeof(BTIF_CHILD) && Creating);
    *Device = NT_SUCCESS(S.ChildCreateStatus) ? Creating : NULL;
    return S.ChildCreateStatus;
}

VOID WdfFdoInitSetDefaultChildListConfig(PWDFDEVICE_INIT Init, WDF_CHILD_LIST_CONFIG *Config,
                                         WDF_OBJECT_ATTRIBUTES *Attrs)
{
    CHECK(Init == (PWDFDEVICE_INIT)1 && !Attrs && Config->EvtChildListCreateDevice == BtifCreateChild &&
          Config->IdentificationDescriptionSize == sizeof(WDF_CHILD_IDENTIFICATION_DESCRIPTION_HEADER));
    S.List = *Config;
}

WDFCHILDLIST WdfFdoGetDefaultChildList(WDFDEVICE Device) { CHECK(Device == DEVICE); return CHILD_LIST; }
WDFDEVICE WdfChildListGetDevice(WDFCHILDLIST List) { CHECK(List == CHILD_LIST); return DEVICE; }

/* Both calls only change the list and ask PnP to look at the bus again. */
NTSTATUS WdfChildListAddOrUpdateChildDescriptionAsPresent(WDFCHILDLIST List,
    PWDF_CHILD_IDENTIFICATION_DESCRIPTION_HEADER Description, PVOID Address)
{
    CHECK(List == CHILD_LIST && Description->IdentificationDescriptionSize == sizeof(*Description) && !Address);
    if (S.Listed) return STATUS_OBJECT_NAME_EXISTS;
    if (S.ChildListStatus != STATUS_SUCCESS) return S.ChildListStatus;
    S.Listed = TRUE;
    ++S.ChildAdds;
    return STATUS_SUCCESS;
}

NTSTATUS WdfChildListUpdateChildDescriptionAsMissing(WDFCHILDLIST List,
    PWDF_CHILD_IDENTIFICATION_DESCRIPTION_HEADER Description)
{
    CHECK(List == CHILD_LIST && Description->IdentificationDescriptionSize == sizeof(*Description));
    if (!S.Listed) return STATUS_NO_SUCH_DEVICE;
    S.Listed = FALSE;
    ++S.ChildDrops;
    return STATUS_SUCCESS;
}

NTSTATUS WdfPdoInitAssignDeviceID(PWDFDEVICE_INIT Init, PUNICODE_STRING Id)
{
    static const WCHAR Expected[] = L"MTKBTHX\\HCI";
    CHECK(Init == PDO_INIT && MatchesUnicode(Id, Expected, sizeof(Expected)-sizeof(WCHAR)));
    ++S.PdoIds;
    return STATUS_SUCCESS;
}

NTSTATUS WdfPdoInitAddHardwareID(PWDFDEVICE_INIT Init, PUNICODE_STRING Id)
{
    static const WCHAR Expected[] = L"MTKBTHX\\HCI";
    CHECK(Init == PDO_INIT && MatchesUnicode(Id, Expected, sizeof(Expected)-sizeof(WCHAR)));
    ++S.PdoIds;
    return STATUS_SUCCESS;
}

NTSTATUS WdfPdoInitAddCompatibleID(PWDFDEVICE_INIT Init, PUNICODE_STRING Id)
{
    static const WCHAR Expected[] = L"MS_BTHX_BTHMINI";
    CHECK(Init == PDO_INIT && MatchesUnicode(Id, Expected, sizeof(Expected)-sizeof(WCHAR)));
    ++S.PdoIds;
    return STATUS_SUCCESS;
}

NTSTATUS WdfPdoInitAssignInstanceID(PWDFDEVICE_INIT Init, PUNICODE_STRING Id)
{
    static const WCHAR Expected[] = L"0";
    CHECK(Init == PDO_INIT && MatchesUnicode(Id, Expected, sizeof(Expected)-sizeof(WCHAR)));
    ++S.PdoIds;
    return STATUS_SUCCESS;
}

NTSTATUS WdfPdoInitAssignContainerID(PWDFDEVICE_INIT Init, PUNICODE_STRING Id)
{
    static const WCHAR Expected[] = L"{00000000-0000-0000-ffff-ffffffffffff}";
    CHECK(Init == PDO_INIT && MatchesUnicode(Id, Expected, sizeof(Expected)-sizeof(WCHAR)));
    ++S.PdoIds;
    return STATUS_SUCCESS;
}

VOID WdfDeviceSetPnpCapabilities(WDFDEVICE Device, WDF_DEVICE_PNP_CAPABILITIES *Capabilities)
{
    CHECK(Device == Creating && !Capabilities->Removable && Capabilities->SurpriseRemovalOK);
    Creating->PnpSet = TRUE;
}

/* Left to itself, KMDF reports the capabilities of the parent. */
VOID WdfDeviceSetPowerCapabilities(WDFDEVICE Device, WDF_DEVICE_POWER_CAPABILITIES *Caps)
{
    CHECK(Device == Creating && !Caps->DeviceD1 && !Caps->DeviceD2);
    CHECK(!Caps->WakeFromD0 && !Caps->WakeFromD1 && !Caps->WakeFromD2 && !Caps->WakeFromD3);
    CHECK(Caps->DeviceState[PowerSystemWorking] == PowerDeviceD0);
    for (unsigned State = PowerSystemSleeping1; State <= PowerSystemShutdown; ++State)
        CHECK(Caps->DeviceState[State] == PowerDeviceD3);
    Creating->PowerSet = TRUE;
}

VOID WdfDeviceInterfaceReferenceNoOp(PVOID Context) { (void)ChildOf(Context); }
VOID WdfDeviceInterfaceDereferenceNoOp(PVOID Context) { (void)ChildOf(Context); }

NTSTATUS WdfDeviceAddQueryInterface(WDFDEVICE Device, WDF_QUERY_INTERFACE_CONFIG *Config)
{
    const DEVICE_RESET_INTERFACE_STANDARD *Reset = (const void *)Config->Interface;
    CHECK(Device == Creating && !memcmp(Config->InterfaceType, &GUID_DEVICE_RESET_INTERFACE_STANDARD, sizeof(GUID)));
    // KMDF rejects a caller that asks for less than the published size and version.
    CHECK(Reset->Version == DEVICE_RESET_INTERFACE_VERSION_1 && Reset->Context == Creating &&
          Reset->Size == FIELD_OFFSET(DEVICE_RESET_INTERFACE_STANDARD, QueryBusSpecificResetInfo));
    CHECK(Reset->InterfaceReference && Reset->InterfaceDereference && Reset->DeviceReset == BtifChildReset &&
          Reset->SupportedResetTypes == 1U << PlatformLevelDeviceReset);
    Creating->Reset = *Reset;
    return STATUS_SUCCESS;
}

NTSTATUS WdfIoQueueCreate(WDFDEVICE Device, WDF_IO_QUEUE_CONFIG *Config,
                          WDF_OBJECT_ATTRIBUTES *Attributes, WDFQUEUE *Queue)
{
    CHECK(Config && !Attributes && Config->PowerManaged == WdfFalse);
    ++S.QueueCreates;
    if (Device == DEVICE) {
        CHECK(!Queue && Config->DefaultQueue && Config->DispatchType == WdfIoQueueDispatchParallel &&
              Config->EvtIoDeviceControl == BtifThermalIoctl);
        return STATUS_SUCCESS;
    }
    TEST_CHILD *Child = ChildOf(Device);
    const unsigned Index = Child->QueueCount++;
    CHECK(Child == Creating && Index < ChildQueues && Config->DefaultQueue == (Index == DefaultQueue));
    CHECK(Index == DefaultQueue ? !Queue && Config->DispatchType == WdfIoQueueDispatchSequential &&
                                  Config->EvtIoDeviceControl == BtifChildIoctl :
                                  Queue && Config->DispatchType == WdfIoQueueDispatchManual &&
                                  !Config->EvtIoDeviceControl);
    Child->Queues[Index].Device = Child;
    Child->Queues[Index].Config = *Config;
    if (Queue) *Queue = &Child->Queues[Index];
    return STATUS_SUCCESS;
}

static TEST_QUEUE *QueueOf(WDFQUEUE Queue)
{
    for (unsigned Child = 0; Child < RTL_NUMBER_OF(Children); ++Child)
        for (unsigned Index = 0; Index < ChildQueues; ++Index)
            if (Queue == &Children[Child].Queues[Index]) return Queue;
    abort();
}

WDFDEVICE WdfIoQueueGetDevice(WDFQUEUE Queue) { return Queue == PARENT_QUEUE ? DEVICE : QueueOf(Queue)->Device; }
WDFDEVICE WdfPdoGetParent(WDFDEVICE Child) { (void)ChildOf(Child); return DEVICE; }

static void Push(TEST_QUEUE *Queue, WDFREQUEST Request)
{
    CHECK(Queue->Count < RTL_NUMBER_OF(Queue->Requests));
    Queue->Requests[Queue->Count++] = Request;
}

static WDFREQUEST Pop(TEST_QUEUE *Queue)
{
    WDFREQUEST Request = Queue->Requests[0];
    CHECK(Queue->Count);
    memmove(Queue->Requests, Queue->Requests + 1, --Queue->Count * sizeof(Queue->Requests[0]));
    return Request;
}

/* The driver gives up a request that its sequential queue presented. */
static void Presented(WDFREQUEST Request, BOOLEAN Required)
{
    BOOLEAN Found = FALSE;
    for (unsigned Child = 0; Child < RTL_NUMBER_OF(Children); ++Child) {
        TEST_QUEUE *Queue = &Children[Child].Queues[DefaultQueue];
        if (Queue->Presented != Request) continue;
        Queue->Presented = NULL;
        Found = TRUE;
    }
    CHECK(Found || !Required);
}

NTSTATUS WdfRequestForwardToIoQueue(WDFREQUEST Request, WDFQUEUE Queue)
{
    CHECK(Request && !S.Lock);
    Presented(Request, TRUE);
    Push(QueueOf(Queue), Request);
    return STATUS_SUCCESS;
}

NTSTATUS WdfIoQueueRetrieveNextRequest(WDFQUEUE Queue, WDFREQUEST *Request)
{
    TEST_QUEUE *From = QueueOf(Queue);
    CHECK(S.Lock && From != &ChildOf(From->Device)->Queues[DefaultQueue]);
    *Request = From->Count ? Pop(From) : NULL;
    return *Request ? STATUS_SUCCESS : STATUS_NO_MORE_ENTRIES;
}

/* BthMini sends an IOCTL. The sequential queue presents the next request once
 * the one before it was completed or forwarded. */
static void HostSend(WDFREQUEST Request, ULONG Code)
{
    TEST_QUEUE *Queue = &Radio->Queues[DefaultQueue];
    BuffersFor(Request)->Code = Code;
    Push(Queue, Request);
    while (!Queue->Presented && Queue->Count) {
        const TEST_REQUEST_BUFFERS *Next = BuffersFor(Pop(Queue));
        Queue->Presented = Next->Request;
        Queue->Config.EvtIoDeviceControl(Queue, Next->Request, Next->OutputBytes, Next->InputBytes, Next->Code);
        CHECK(Queue->Presented != Next->Request && !S.Lock);
    }
}

/* The child enters or leaves D0. BthMini cancels its requests first. */
static void ChildPower(BOOLEAN On)
{
    CHECK(Radio->InD0 != On && !S.Lock && !S.StartLock);
    for (unsigned Index = 0; !On && Index < DefaultQueue; ++Index) {
        S.Canceled += Radio->Queues[Index].Count;
        Radio->Queues[Index].Count = 0;
    }
    // The power-up fails if the bring-up outlasts its wait.
    const BOOLEAN Late = On && S.WorkHeld;
    CHECK((On ? ChildCallbacks.EvtDeviceD0Entry : ChildCallbacks.EvtDeviceD0Exit)(Radio, WdfPowerDeviceD3) ==
          (Late ? STATUS_DEVICE_NOT_READY : STATUS_SUCCESS));
    Radio->InD0 = On && !Late;
    CHECK(Owner.Child == (Radio->InD0 ? Radio : NULL));
}

/* PnP looks at the bus: a device whose description went is removed, and a new
 * description gets a new device. */
static void Enumerate(void)
{
    CHECK(!S.Lock && !S.StartLock);
    if (Radio && (!S.Listed || Radio->Description != S.ChildAdds)) {
        if (Radio->InD0) {
            for (unsigned Index = 0; Index < DefaultQueue; ++Index) S.Canceled += Radio->Queues[Index].Count;
            CHECK(ChildCallbacks.EvtDeviceD0Exit(Radio, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
        }
        Radio = NULL;
    }
    if (Radio || !S.Listed) return;
    WDF_CHILD_IDENTIFICATION_DESCRIPTION_HEADER Description = {sizeof(Description)};
    Creating = &Children[S.ChildAdds & 1U];
    memset(Creating, 0, sizeof(*Creating));
    Creating->Description = S.ChildAdds;
    S.PdoIds = 0;
    if (S.List.EvtChildListCreateDevice(CHILD_LIST, &Description, PDO_INIT) != STATUS_SUCCESS) return;
    CHECK(S.PdoIds == 5 && Creating->QueueCount == ChildQueues && Creating->PnpSet && Creating->PowerSet &&
          Creating->Reset.DeviceReset);
    Radio = Creating;
    ChildPower(TRUE);
}

NTSTATUS WdfRequestRetrieveInputBuffer(WDFREQUEST Request, size_t Minimum, PVOID *Buffer,
                                       size_t *Length)
{
    TEST_REQUEST_BUFFERS *Mapped = BuffersFor(Request);
    CHECK(Request && Buffer && Length);
    if (!Mapped || !Mapped->Input || Mapped->InputBytes < Minimum) return STATUS_BUFFER_TOO_SMALL;
    *Buffer = Mapped->Input;
    *Length = Mapped->InputBytes;
    return STATUS_SUCCESS;
}

NTSTATUS WdfRequestRetrieveOutputBuffer(WDFREQUEST Request, size_t Minimum, PVOID *Buffer,
                                        size_t *Length)
{
    TEST_REQUEST_BUFFERS *Mapped = BuffersFor(Request);
    CHECK(Request && Buffer && Length);
    if (!Mapped || !Mapped->Output || Mapped->OutputBytes < Minimum) return STATUS_BUFFER_TOO_SMALL;
    *Buffer = Mapped->Output;
    *Length = Mapped->OutputBytes;
    return STATUS_SUCCESS;
}

VOID WdfRequestCompleteWithInformation(WDFREQUEST Request, NTSTATUS Status, ULONG_PTR Information)
{
    const unsigned Index = S.Completions++;
    CHECK(Request && !S.Lock && !S.StartLock && Index < RTL_NUMBER_OF(S.Completed));
    Presented(Request, FALSE);
    S.Completed[Index] = Request;
    S.CompletionStatuses[Index] = Status;
    S.CompletionInfo[Index] = Information;
    if (S.OnComplete) S.OnComplete(Request);
}

VOID WdfRequestComplete(WDFREQUEST Request, NTSTATUS Status) { WdfRequestCompleteWithInformation(Request, Status, 0); }

NTSTATUS WdfDriverCreate(PDRIVER_OBJECT Driver, PUNICODE_STRING Path, WDF_OBJECT_ATTRIBUTES *Attrs,
                         WDF_DRIVER_CONFIG *Config, WDFDRIVER *Handle)
{
    DriverConfig = *Config;
    CHECK(!Attrs && !Handle);
    return S.DriverStatus;
}

UCHAR KeGetCurrentIrql(VOID) { return TestIrql; }
ULONG DbgPrintEx(ULONG Component, ULONG Level, const char *Format, ...)
{
    (void)Component; (void)Level; (void)Format;
    return 0;
}

NTSTATUS BCryptGenRandom(PVOID Handle, PUCHAR Buffer, ULONG Size, ULONG Flags)
{
    CHECK(!Handle && Size == MTK_BT_ADDRESS_BYTES && Flags == BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    for (ULONG I = 0; I < Size; ++I) Buffer[I] = (UCHAR)(0x21 + I);
    ++S.RandomCalls;
    return STATUS_SUCCESS;
}

static int NameIs(const UNICODE_STRING *Name, const wchar_t *Text)
{
    return Name && Name->Length == wcslen(Text) * sizeof(wchar_t) && !memcmp(Name->Buffer, Text, Name->Length);
}

NTSTATUS IoOpenDeviceRegistryKey(PDEVICE_OBJECT Pdo, ULONG Type, ULONG Access, HANDLE *Key)
{
    CHECK(Pdo == PDO && Type == PLUGPLAY_REGKEY_DEVICE && Key && !TestIrql);
    CHECK(Access == KEY_QUERY_VALUE || Access == KEY_SET_VALUE ||
          Access == (KEY_QUERY_VALUE | KEY_SET_VALUE));
    if (KeyFail) return STATUS_INSUFFICIENT_RESOURCES;
    ++Reg.Opens;
    *Key = KEY;
    return STATUS_SUCCESS;
}

NTSTATUS ZwClose(HANDLE Handle)
{
    if (Handle == FLUSHER || Handle == WORKER) {
        // The flush needs no handle; the handle of the worker is kept until it ended.
        CHECK(S.Threads && !(Handle == WORKER && S.Worker));
        --S.Threads;
        return STATUS_SUCCESS;
    }
    CHECK(Handle == KEY && Reg.Closes < Reg.Opens);
    ++Reg.Closes;
    return STATUS_SUCCESS;
}

static ULONG *RecordValue(const UNICODE_STRING *Name)
{
    static const struct { const wchar_t *Name; ULONG *Value; } Values[] = {
        {L"MtkBtifStage", &Reg.Start.Stage}, {L"MtkBtifStatus", &Reg.Start.Status},
        {L"MtkBtifDetail", &Reg.Start.Detail}, {L"MtkBtifInterrupted", &Reg.Interrupted},
        {L"MtkBtifFaults", &Reg.Faults}, {L"MtkBtifFaultStage", &Reg.Fault.Stage},
        {L"MtkBtifFaultStatus", &Reg.Fault.Status}, {L"MtkBtifFaultDetail", &Reg.Fault.Detail},
        {L"MtkBtifFaultTxIrqRepeats", &Reg.FaultTxIrqRepeats},
    };
    for (unsigned Index = 0; Index < RTL_NUMBER_OF(Values); ++Index)
        if (NameIs(Name, Values[Index].Name)) return Values[Index].Value;
    abort();
}

NTSTATUS ZwQueryValueKey(HANDLE Key, UNICODE_STRING *Name, KEY_VALUE_INFORMATION_CLASS Class,
                         PVOID Output, ULONG Length, ULONG *Result)
{
    KEY_VALUE_PARTIAL_INFORMATION *Info = Output;
    CHECK(Key == KEY && Class == KeyValuePartialInformation && Output && Result);
    if (NameIs(Name, L"BdAddr")) {
        if (!S.BdStored) return STATUS_OBJECT_NAME_NOT_FOUND;
        CHECK(Length >= FIELD_OFFSET(KEY_VALUE_PARTIAL_INFORMATION, Data) + sizeof(S.BdAddress));
        Info->Type = REG_BINARY;
        Info->DataLength = sizeof(S.BdAddress);
        memcpy(Info->Data, S.BdAddress, sizeof(S.BdAddress));
        *Result = FIELD_OFFSET(KEY_VALUE_PARTIAL_INFORMATION, Data) + sizeof(S.BdAddress);
        return STATUS_SUCCESS;
    }
    CHECK(Length == sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG));
    if (!Reg.Writes) return STATUS_OBJECT_NAME_NOT_FOUND;
    Info->Type = REG_DWORD;
    Info->DataLength = sizeof(ULONG);
    memcpy(Info->Data, RecordValue(Name), sizeof(ULONG));
    *Result = Length;
    return STATUS_SUCCESS;
}

NTSTATUS ZwSetValueKey(HANDLE Key, UNICODE_STRING *Name, ULONG TitleIndex, ULONG Type, PVOID Data, ULONG Size)
{
    CHECK(Key == KEY && !TitleIndex && Data);
    if (NameIs(Name, L"MtkBtifWmtDiag")) {
        CHECK(Type == REG_BINARY && Size == sizeof(Reg.WmtDiag));
        if (SetFail) return STATUS_INSUFFICIENT_RESOURCES;
        memcpy(&Reg.WmtDiag, Data, Size);
        Reg.WmtDiagPresent = TRUE;
        ++Reg.Writes;
        return STATUS_SUCCESS;
    }
    if (NameIs(Name, L"MtkBtifAssert")) {
        CHECK(Type == REG_BINARY && Size && Size <= sizeof(Reg.Assert));
        memcpy(Reg.Assert, Data, Size);
        Reg.AssertBytes = Size;
        return STATUS_SUCCESS;
    }
    if (NameIs(Name, L"MtkBtifVendorDiag")) {
        CHECK(Type == REG_BINARY && Size == sizeof(S.VendorDiag));
        memcpy(&S.VendorDiag, Data, Size);
        return STATUS_SUCCESS;
    }
    if (NameIs(Name, L"BdAddr")) {
        CHECK(Type == REG_BINARY && Size == sizeof(S.BdAddress));
        memcpy(S.BdAddress, Data, Size);
        S.BdStored = TRUE;
        return STATUS_SUCCESS;
    }
    CHECK(Type == REG_DWORD && Size == sizeof(ULONG));
    ULONG *Value = RecordValue(Name);
    if (SetFail) return STATUS_INSUFFICIENT_RESOURCES;
    memcpy(Value, Data, sizeof(ULONG));
    ++Reg.Writes;
    if (Value == &Reg.Start.Detail && CrashAt && !Crashed && OpenStage() == CrashAt) {
        Crashed = TRUE;
        CrashImage = Reg.Start;
    }
    return STATUS_SUCCESS;
}

NTSTATUS ZwDeleteValueKey(HANDLE Key, UNICODE_STRING *Name)
{
    CHECK(Key == KEY);
    if (NameIs(Name, L"MtkBtifAssert")) {
        const BOOLEAN Present = Reg.AssertBytes != 0;
        Reg.AssertBytes = 0;
        return Present ? STATUS_SUCCESS : STATUS_OBJECT_NAME_NOT_FOUND;
    }
    CHECK(NameIs(Name, L"MtkBtifWmtDiag"));
    if (!Reg.WmtDiagPresent) return STATUS_OBJECT_NAME_NOT_FOUND;
    Reg.WmtDiagPresent = FALSE;
    return STATUS_SUCCESS;
}

/* The hive flush can take a minute: nothing may wait for it. */
NTSTATUS ZwFlushKey(HANDLE Key)
{
    CHECK(Key == KEY && !S.Lock && !S.StartLock);
    ++Reg.Flushes;
    Reg.Durable = Reg.Start;
    return STATUS_SUCCESS;
}

/* The start record is closed. */
static void Recorded(ULONG Stage, NTSTATUS Status, ULONG Detail)
{
    if (Reg.Start.Stage != Stage || Reg.Start.Status != (ULONG)Status || Reg.Start.Detail != Detail)
        fprintf(stderr, "record %u/%#x/%#x, expected %u/%#x/%#x\n", Reg.Start.Stage, Reg.Start.Status,
                Reg.Start.Detail, Stage, (ULONG)Status, Detail);
    CHECK(Reg.Start.Stage == Stage && Reg.Start.Status == (ULONG)Status && Reg.Start.Detail == Detail);
    CHECK(!Owner.Starting && Reg.Opens == Reg.Closes);
}

/* Count sessions were lost, the last series of them beginning like this. */
static void Faulted(ULONG Count, ULONG Stage, NTSTATUS Status)
{
    if (Reg.Faults != Count || Reg.Fault.Stage != Stage || Reg.Fault.Status != (ULONG)Status)
        fprintf(stderr, "faults %u, first %u/%#x, expected %u, %u/%#x\n", Reg.Faults, Reg.Fault.Stage,
                Reg.Fault.Status, Count, Stage, (ULONG)Status);
    CHECK(Reg.Faults == Count && Reg.Fault.Stage == Stage && Reg.Fault.Status == (ULONG)Status);
}

static void Fresh(void)
{
    CHECK(!S.Ref && !S.PdoRef && !S.Lock && !S.StartLock && !S.Token && !S.Worker && !S.Threads);
    memset(&Reg, 0, sizeof(Reg));
    KeyFail = SetFail = FALSE;
    TimerDue = 0;
    memset(&Owner, 0, sizeof(Owner));
    memset(&S, 0, sizeof(S));
    S.VendorAdie = 0x6631U;
    memset(&TestPeer, 0, sizeof(TestPeer));
    TestFull = FALSE;
    memset(Lists, 0, sizeof(Lists));
    memset(RequestBuffers, 0, sizeof(RequestBuffers));
    memset(Children, 0, sizeof(Children));
    Creating = Radio = NULL;
    memset(IrqConfigs, 0, sizeof(IrqConfigs));
    memset(Vff, 0xee, sizeof(Vff));
    S.Paths = 1;
    S.La[0] = 0x80000000ULL;
    S.La[1] = 0x80002000ULL;
    S.Regs[0][0x14 / 4] = 0x40;
    S.Regs[0][0x6c / 4] = 0x20;
    S.Regs[0][0x0c / 4] = 0x51;
    for (unsigned Page = 0; Page < 2; ++Page) {
        Lists[Page].Count = 6;
        for (unsigned I = 0; I < 3; ++I) {
            Lists[Page].R[I].Type = CmResourceTypeMemory;
            Lists[Page].R[I].u.Memory.Start.QuadPart = BtifBase[I];
            Lists[Page].R[I].u.Memory.Length = BtifLength[I];
            Lists[Page].R[I + 3].Type = CmResourceTypeInterrupt;
            Lists[Page].R[I + 3].ShareDisposition = CmResourceShareDeviceExclusive;
            Lists[Page].R[I + 3].u.Interrupt.Vector = Page ? 0x80 + I : BtifGsi[I];
            Lists[Page].R[I + 3].u.Interrupt.Level = 5 + I;
            Lists[Page].R[I + 3].u.Interrupt.Affinity = 1ULL << I;
        }
    }
    CHECK(BtifDeviceAdd(NULL, (void *)1) == STATUS_SUCCESS && Owner.Lock == LOCK &&
          Owner.StartLock == START_LOCK && !S.Threads);
    CHECK(S.List.EvtChildListCreateDevice && S.QueueCreates == 1 && Owner.Stopped && !Owner.Settled.Signaled &&
          !S.Listed);
}

static void FireAckTimer(void);

static BOOLEAN Halted(void)
{
    return !Owner.Dma.Live && !Owner.Dma.Running && !(REG(0, 0x4c) & 3) &&
           !(REG(1, R_EN) & 1) && !(REG(2, R_EN) & 1) && !REG(1, R_INT_EN) && !REG(2, R_INT_EN) &&
           !REG(1, R_FLAG) && !REG(2, R_FLAG);
}

static unsigned FindLog(unsigned From, TEST_WRITE Write)
{
    for (unsigned Index = From; Index < S.LogCount; ++Index) {
        if (S.Log[Index].Region == Write.Region && S.Log[Index].Offset == Write.Offset &&
            S.Log[Index].Value == Write.Value)
            return Index;
    }
    return S.LogCount;
}

static void ExpectLog(unsigned From, const TEST_WRITE *Expected, unsigned Count)
{
    CHECK(From + Count <= S.LogCount);
    for (unsigned Index = 0; Index < Count; ++Index) {
        const TEST_WRITE *Actual = &S.Log[From + Index];
        if (Actual->Region != Expected[Index].Region || Actual->Offset != Expected[Index].Offset ||
            Actual->Value != Expected[Index].Value) {
            fprintf(stderr, "write %u: got %u:%#x=%#x expected %u:%#x=%#x\n", Index,
                    Actual->Region, Actual->Offset, Actual->Value, Expected[Index].Region,
                    Expected[Index].Offset, Expected[Index].Value);
            CHECK(0);
        }
        ++Checks;
    }
}

static NTSTATUS Prepare(void) { return BtifPrepare(DEVICE, &Lists[0], &Lists[1]); }

/* Enter D0. The power callbacks touch no hardware and wait for nothing: the
 * bring-up and the hive flush run in threads of their own. A child that resumes waits for
 * the bring-up, a new one is created after it. Returns why the device failed. */
static NTSTATUS StartOwner(void)
{
    const unsigned Access = S.Access, Acquires = S.Acquires, Now = (unsigned)S.NowMs;
    CHECK(BtifD0Entry(DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
    // KMDF connects the interrupts, then reports them enabled.
    S.Connected = TRUE;
    CHECK(BtifD0EntryPostInterruptsEnabled(DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
    CHECK(S.Access == Access && S.Acquires == Acquires && S.NowMs == Now && Owner.Work.Signaled &&
          !Owner.Settled.Signaled);
    RunFlush();
    if (Radio) ChildPower(TRUE);
    if (!S.WorkHeld) CHECK(!!RunWork() == !Radio);
    return S.Failed ? (NTSTATUS)Reg.Start.Status : STATUS_SUCCESS;
}

static NTSTATUS Start(void)
{
    const NTSTATUS Status = StartOwner();
    Enumerate();
    return Status;
}

static NTSTATUS Stop(void)
{
    if (Radio && Radio->InD0) ChildPower(FALSE);
    S.Connected = FALSE; // KMDF disconnects them before D0Exit
    return BtifD0Exit(DEVICE, WdfPowerDeviceD3);
}

static void Release(void)
{
    CHECK(BtifRelease(DEVICE, NULL) == STATUS_SUCCESS);
    CHECK(!S.Ref && !S.PdoRef && !S.Token && !Owner.Work.Signaled && !Owner.Prepared && !Owner.Target && !Owner.Provider);
    CHECK(!Owner.Interrupts[0] && !Owner.Interrupts[1] && !Owner.Worker && !Owner.WorkerExit && !S.Threads);
}
static void Rejected(void)
{
    CHECK(Prepare() == STATUS_DEVICE_CONFIGURATION_ERROR && !S.Maps && !S.Unmaps && !Owner.Prepared);
    Recorded(MtkBtifStageResources, STATUS_DEVICE_CONFIGURATION_ERROR, Lists[0].Count);
}

static BOOLEAN Isr(unsigned Index)
{
    return IrqConfigs[Index].EvtInterruptIsr(Irqs[Index], 0);
}

// Line state as the GIC sees it: the TX flag alone, as INT_EN is already clear
// when it is raised; an RX flag gated by its enable.
static BOOLEAN Asserted(unsigned Index)
{
    if (Index == 2) RxPump();
    return Index == 1 ? REG(1, R_FLAG) & 1 : (REG(2, R_FLAG) & REG(2, R_INT_EN) & 3) != 0;
}

// One delivery round: each asserted level line runs its passive ISR, which
// must acknowledge and claim it. Returns whether any line was asserted.
static BOOLEAN Interrupt(void)
{
    BOOLEAN Any = FALSE;
    for (unsigned Line = 2; Line; --Line) {
        if (!Asserted(Line)) continue;
        Any = TRUE;
        CHECK(Isr(Line));
    }
    return Any;
}

// Deliver until every line is quiet; a line that keeps asserting is a storm.
static void Settle(void)
{
    for (unsigned Round = 0;; ++Round) {
        if (Round) AdvanceTxFlush(10U);
        if (!Interrupt()) break;
        CHECK(Round < 512);
    }
}

static void TestResources(void)
{
    for (unsigned I = 1; I <= 3; ++I) {
        Fresh();
        S.FailMap = I;
        CHECK(Prepare() == STATUS_INSUFFICIENT_RESOURCES && S.Maps == I && S.Unmaps == I - 1);
        Recorded(MtkBtifStageResources, STATUS_INSUFFICIENT_RESOURCES, 6);
        Release();
        CHECK(!S.Reads && !S.Writes && !S.Opens && !S.Enablers);
    }
    for (unsigned Page = 0; Page < 2; ++Page) {
        for (unsigned Count = 0; Count < 8; ++Count) {
            if (Count != 6) { Fresh(); Lists[Page].Count = Count; Rejected(); }
        }
        for (unsigned I = 0; I < 3; ++I) {
            Fresh(); Lists[Page].R[I].u.Memory.Start.QuadPart++; Rejected();
            Fresh(); Lists[Page].R[I].u.Memory.Length--; Rejected();
            Fresh(); Lists[Page].R[I].Flags = 1; Rejected();
            Fresh(); Lists[Page].R[I].Flags = CM_RESOURCE_MEMORY_WRITE_ONLY; Rejected();
            Fresh(); Lists[Page].R[I].Type = CmResourceTypeInterrupt; Rejected();
        }
        for (unsigned I = 3; I < 6; ++I) {
            Fresh(); Lists[Page].R[I].ShareDisposition = CmResourceShareShared; Rejected();
            Fresh(); Lists[Page].R[I].Flags = CM_RESOURCE_INTERRUPT_LATCHED; Rejected();
            Fresh(); Lists[Page].R[I].Flags = CM_RESOURCE_INTERRUPT_MESSAGE; Rejected();
            Fresh(); Lists[Page].R[I].Flags = CM_RESOURCE_INTERRUPT_SECONDARY_INTERRUPT; Rejected();
            if (!Page) { Fresh(); Lists[0].R[I].u.Interrupt.Vector++; Rejected(); }
        }
    }
    for (unsigned I = 1; I <= 6; ++I) {
        Fresh(); S.NullIndex = I; Rejected();
    }
    Fresh();
    CHECK(BtifPrepare(DEVICE, NULL, &Lists[1]) == STATUS_DEVICE_CONFIGURATION_ERROR);
    Recorded(MtkBtifStageResources, STATUS_DEVICE_CONFIGURATION_ERROR, 0);
    CHECK(BtifPrepare(DEVICE, &Lists[0], NULL) == STATUS_DEVICE_CONFIGURATION_ERROR);
}

static void TestProviderFailures(void)
{
    Fresh();
    S.Paths = 0;
    CHECK(Prepare() == STATUS_DEVICE_NOT_READY && !S.Interrupts && !S.Opens && !S.Enablers);
    Recorded(MtkBtifStageProvider, STATUS_DEVICE_NOT_READY, 0);
    Release();
    CHECK(S.Unmaps == 3);
    Fresh();
    S.Paths = 2;
    CHECK(Prepare() == STATUS_DEVICE_CONFIGURATION_ERROR && !S.Opens);
    Release();
    Fresh();
    S.BadInterface = 1;
    CHECK(Prepare() == STATUS_DEVICE_CONFIGURATION_ERROR && S.Opens == 1 && !S.Interrupts && !S.Ref);
    Release();
    CHECK(S.Deletes == 1);
    Fresh();
    S.RemoveDuringQuery = 1;
    CHECK(Prepare() == STATUS_DEVICE_REMOVED && S.Closes == 1 && S.Failed == 1 && !S.Ref && !S.PdoRef);
    Release();
    Fresh();
    S.IrqStatus = STATUS_INSUFFICIENT_RESOURCES;
    CHECK(Prepare() == S.IrqStatus && S.Interrupts == 1 && !S.Reads && !S.Writes && !S.Enablers);
    Recorded(MtkBtifStageInterrupts, STATUS_INSUFFICIENT_RESOURCES, 216);
    Release();
    CHECK(S.Unmaps == 3 && S.Deletes == 1);
    // The RX DMA line (resource 5) failing to connect fails before DMA memory.
    Fresh();
    S.IrqStatus = STATUS_INSUFFICIENT_RESOURCES;
    S.IrqFailAt = 2;
    CHECK(Prepare() == S.IrqStatus && S.Interrupts == 2 && !S.Reads && !S.Writes && !S.Enablers);
    Recorded(MtkBtifStageInterrupts, STATUS_INSUFFICIENT_RESOURCES, 217);
    Release();
    CHECK(S.Unmaps == 3 && S.Deletes == 1);
}

static void TestThreads(void)
{
    // Without the worker nothing would bring the radio up: the start fails.
    Fresh();
    S.ThreadStatus = STATUS_INSUFFICIENT_RESOURCES;
    CHECK(Prepare() == STATUS_INSUFFICIENT_RESOURCES && !Owner.Prepared && !Owner.Worker);
    Recorded(MtkBtifStageDma, STATUS_INSUFFICIENT_RESOURCES, 0);
    Release();
    CHECK(S.EnablerDeletes == 1 && S.Unmaps == 3 && !S.Writes);
    // The flush only helps the record.
    Fresh();
    CHECK(Prepare() == STATUS_SUCCESS);
    S.ThreadStatus = STATUS_INSUFFICIENT_RESOURCES;
    CHECK(Start() == STATUS_SUCCESS && Radio && !Reg.Flushes);
    Recorded(MtkBtifStageStarted, STATUS_SUCCESS, 1);
    // A recovery that is still due does not outlive the device.
    static const UCHAR Assert[] = {0x80,0x50,1,0xd1};
    Settle();
    ReceiveBytes(Assert, sizeof(Assert));
    CHECK(Interrupt() && Owner.Faulted && Stop() == STATUS_SUCCESS && Owner.Work.Signaled);
    Release();
    CHECK(S.Boots == 1 && S.Acquires == 1 && !S.Quiesced);
}

static void TestDmaResources(void)
{
    // Enabler and common buffer failures fail PrepareHardware (Code 10) before
    // any register access; a created enabler is deleted again.
    Fresh();
    S.EnablerStatus = STATUS_INSUFFICIENT_RESOURCES;
    CHECK(Prepare() == STATUS_INSUFFICIENT_RESOURCES && S.Interrupts == 2 && !S.Enablers &&
          !Owner.DmaEnabler && !Owner.Prepared);
    Recorded(MtkBtifStageDma, STATUS_INSUFFICIENT_RESOURCES, 0);
    Release();
    CHECK(!S.Reads && !S.Writes && S.Unmaps == 3);
    for (unsigned Fail = 1; Fail <= 2; ++Fail) {
        Fresh();
        S.BufferFail = Fail;
        CHECK(Prepare() == STATUS_INSUFFICIENT_RESOURCES && S.Enablers == 1 &&
              S.EnablerDeletes == 1 && !Owner.DmaEnabler && !Owner.Dma.Attached);
        Release();
        CHECK(!S.Reads && !S.Writes && S.EnablerDeletes == 1);
    }
    Fresh();
    S.BufferLength = VFF - 8;
    CHECK(Prepare() == STATUS_INSUFFICIENT_RESOURCES && S.EnablerDeletes == 1);
    Release();
    // Windows the stock 32-bit VFF_ADDR (GFP_DMA32, mask 0xfffffff8) cannot use.
    static const ULONGLONG Bad[][2] = {
        {0x100000000ULL, 0x80002000ULL},
        {0x80000000ULL, 0x1fffff000ULL},
        {0xfffff000ULL, 0x80002000ULL},
        {0x80000004ULL, 0x80002000ULL},
        {0x80000000ULL, 0x80002001ULL},
        {0x80000000ULL, 0x80001000ULL},
    };
    for (unsigned I = 0; I < RTL_NUMBER_OF(Bad); ++I) {
        Fresh();
        S.La[0] = Bad[I][0];
        S.La[1] = Bad[I][1];
        CHECK(Prepare() == STATUS_DEVICE_CONFIGURATION_ERROR && S.EnablerDeletes == 1 &&
              !Owner.DmaEnabler && !Owner.Prepared);
        Release();
        CHECK(!S.Reads && !S.Writes);
    }
    // The highest pair of windows below 4 GiB is accepted and zeroed.
    Fresh();
    S.La[0] = 0x100000000ULL - 2 * VFF;
    S.La[1] = 0x100000000ULL - VFF;
    CHECK(Prepare() == STATUS_SUCCESS && Owner.DmaEnabler == ENABLER && Owner.Dma.Attached &&
          Owner.Dma.Logical[0] == S.La[0] && Owner.Dma.Logical[1] == S.La[1] && !S.Reads);
    for (unsigned Index = 0; Index < VFF; ++Index) CHECK(!Vff[0][Index] && !Vff[1][Index]);
    Release();
    CHECK(S.EnablerDeletes == 1 && !Owner.DmaEnabler && !Owner.Dma.Attached);
}

static void TestPowerRelations(void)
{
    IRP Irp = {0};
    Irp.Current.Parameters.QueryDeviceRelations.Type = PowerRelations;
    Irp.IoStatus.Status = STATUS_NOT_SUPPORTED;
    CHECK(BtifQueryRelations(DEVICE, &Irp) == STATUS_SUCCESS && S.PdoRef == 2);
    PDEVICE_RELATIONS Relations = (PDEVICE_RELATIONS)Irp.IoStatus.Information;
    CHECK(Relations && Relations->Count == 1 && Relations->Objects[0] == PROVIDER);
    Irp.Skipped = 0;
    CHECK(BtifQueryRelations(DEVICE, &Irp) == STATUS_SUCCESS && S.PdoRef == 2);
    CHECK((PDEVICE_RELATIONS)Irp.IoStatus.Information == Relations);
    ObDereferenceObject(Relations->Objects[0]);
    ExFreePool(Relations);
}

// After hal_btif_hw_init, _btif_tx_dma_setup and _btif_rx_dma_setup:
// hal_btif_dma_hw_init, hal_btif_dma_ctrl(ENABLE) and
// hal_btif_{tx,rx}_mode_ctrl(BTIF_MODE_DMA), in that order.
static void CheckStartSequence(void)
{
    const unsigned La0 = (unsigned)S.La[0], La1 = (unsigned)S.La[1];
    const TEST_WRITE Expected[] = {
        {1, R_RST, 1}, {1, R_ADDR, La0}, {1, R_ADDR_H, 0}, {1, R_LEN, VFF}, {1, R_WPT, 0},
        {1, R_RPT, 0}, {1, R_THRE, VFF - 7}, {1, R_FLAG, 0}, {1, R_INT_EN, 0}, {1, R_EN, 1},
        {0, 0x4c, 6},
        {2, R_RST, 1}, {2, R_ADDR, La1}, {2, R_ADDR_H, 0}, {2, R_LEN, VFF}, {2, R_WPT, 0},
        {2, R_RPT, 0}, {2, R_THRE, 1}, {2, R_FLAG, 3}, {2, R_INT_EN, 3}, {2, R_EN, 1},
        {0, 0x4c, 7},
    };
    unsigned From = FindLog(0, (TEST_WRITE){1, R_RST, 1});
    CHECK(From > 0 && From < S.LogCount);
    ExpectLog(From, Expected, RTL_NUMBER_OF(Expected));
}

/* A running device. */
static void StartRunning(void)
{
    Fresh();
    CHECK(Prepare() == STATUS_SUCCESS && Start() == STATUS_SUCCESS && Radio && Owner.Child == Radio);
    Settle();
    CHECK(!S.Completions && !Owner.Work.Signaled);
}

/* PnP removed the failed device, and the user enables it again. */
static void Reenable(void)
{
    CHECK(Stop() == STATUS_SUCCESS && !S.Token && !Owner.Work.Signaled);
    Release();
    S.Failed = S.Maps = S.Unmaps = S.Interrupts = 0;
    CHECK(Prepare() == STATUS_SUCCESS && !Reg.Faults && Start() == STATUS_SUCCESS && Radio);
}

/* BthMini asks for one packet of a type. */
static void HostRead(WDFREQUEST Request, UCHAR Type, PVOID Output, size_t Bytes)
{
    static UCHAR Types[] = {HciPacketAclData, HciPacketEvent};
    MapRequestBuffers(Request, &Types[Type == HciPacketEvent], 1, Output, Bytes);
    HostSend(Request, IOCTL_BTHX_READ_HCI);
}

/* BthMini sends the HCI command {Tag, 0x0c, 0}. */
static void HostWrite(WDFREQUEST Request, UCHAR Tag, PULONG Written)
{
    static UCHAR Inputs[16][FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data) + 3U];
    PBTHX_HCI_READ_WRITE_CONTEXT Packet = (PVOID)Inputs[Tag % RTL_NUMBER_OF(Inputs)];
    Packet->Type = HciPacketCommand;
    Packet->DataLen = 3;
    Packet->Data[0] = Tag;
    Packet->Data[1] = 0x0c;
    Packet->Data[2] = 0;
    MapRequestBuffers(Request, Packet, sizeof(Inputs[0]), Written, sizeof(*Written));
    HostSend(Request, IOCTL_BTHX_WRITE_HCI);
}

static void WriteCommand(WDFREQUEST Request, PULONG Written) { HostWrite(Request, 3, Written); }

static NTSTATUS HostReset(TEST_CHILD *Child, DEVICE_RESET_TYPE Type)
{
    return Child->Reset.DeviceReset(Child->Reset.Context, Type, 0, NULL);
}

/* An HCI event {Tag, 1, 0}. */
static void ChipEvent(UCHAR Tag)
{
    const UCHAR Event[] = {HciPacketEvent, Tag, 1, 0};
    ChipSend(MTK_BT_STP_CHANNEL, Event, sizeof(Event));
}

/* The chip acknowledges the host's frame; a write that waited then follows. */
static void AckLink(void)
{
    const unsigned Frames = S.DataFrames;
    ChipAck();
    Settle();
    CHECK(TestPeer.AckPending == (S.DataFrames != Frames));
}

static void TestInterrupt(void)
{
    // No lease: RETRYTIMES of wmt_lib_cmb_rst, then the device fails.
    Fresh();
    S.AcquireStatus = STATUS_DEVICE_BUSY;
    CHECK(Prepare() == STATUS_SUCCESS && Start() == S.AcquireStatus);
    CHECK(S.Failed == 1 && !Radio && !S.Listed && S.Acquires == 10 && !S.Token && !S.Access && !S.Reads);
    Recorded(MtkBtifStageLease, STATUS_DEVICE_BUSY, 0);
    Faulted(10, MtkBtifStageLease, STATUS_DEVICE_BUSY);
    CHECK(!Reg.WmtDiagPresent);
    S.AcquireStatus = STATUS_SUCCESS;
    Reenable();
    CHECK(Stop() == STATUS_SUCCESS && S.Quiesced == 1);
    Release();

    Fresh();
    CHECK(Prepare() == STATUS_SUCCESS && S.Maps == 3 && !S.Reads && !S.Writes && S.Ref == 1);
    CHECK(S.Interrupts == 2 && S.Enablers == 1 && S.Buffers == 2 && Owner.DmaEnabler == ENABLER);
    CHECK(Owner.Interrupts[0] == IRQ_TX && Owner.Interrupts[1] == IRQ_RX);
    TestPowerRelations();
    for (unsigned Line = 1; Line <= 2; ++Line) CHECK(!Isr(Line) && !S.Reads);
    S.DelayAck = 1;
    S.LogOn = 1;
    NTSTATUS Started = Start();
    S.LogOn = 0;
    CHECK(Started == STATUS_SUCCESS && S.Token && Owner.Fifo.Running && Owner.Dma.Running && !Reg.Faults);
    Recorded(MtkBtifStageStarted, STATUS_SUCCESS, 1);
    CheckStartSequence();
    // As stock: hal_btif_hw_init leaves the RX IER on, and DMA does not touch it.
    CHECK(S.Regs[0][1] == 1);
    for (unsigned Index = FindLog(0, (TEST_WRITE){1, R_RST, 1}); Index < S.LogCount; ++Index)
        CHECK(S.Log[Index].Region || S.Log[Index].Offset != 4);
    /* Flush completion sends the last WMT tail and stops TX DMA as stock
       does; the next outbound frame restarts it. RX remains armed. */
    CHECK((REG(0, 0x4c) & 7) == 7 && !(REG(1, R_EN) & 1) && (REG(2, R_EN) & 1));
    CHECK(S.PowerSteps == RTL_NUMBER_OF(PowerOn) && S.AdieFrames == 1 && S.RadioFrames == 1 && S.BtOn &&
          S.VendorCommands == VENDOR_COMMANDS && S.WmtReadies == 1 && S.Reset);
    CHECK(S.AckAt && S.NowMs >= S.AckAt && Owner.ModeSession == S.Session && Owner.RadioReady &&
          Owner.VendorReady && Owner.Online && !Owner.Negotiating);
    CHECK(Owner.Mode.ChipId == 0x6789 && Owner.Mode.HardwareVersion == 0x8a00 && Owner.Mode.FirmwareVersion == 0x1234);
    CHECK(S.TxDmaBytes && S.Flushes && !Owner.Fifo.Count);
    CHECK(Radio && Owner.Child == Radio && S.ChildAdds == 1 && !S.ChildDrops);
    // Control exchanges use the IRQ wake and the timed fallback. Traffic
    // after bring-up must not signal the control event.
    CHECK(S.ControlWakes && S.ControlTimeouts);
    Owner.ControlProgress.Signaled = FALSE;
    Settle();
    CHECK(!Interrupt() && !S.Failed && !Owner.Work.Signaled && !Owner.ControlProgress.Signaled);

    UCHAR Data[300];
    memset(Data, 0xa5, sizeof(Data));
    unsigned StartRx = S.RxTail, Next = (Owner.Mode.Link.RxNext + 1U) & 7U, Acks = S.Acks;
    ChipSend(1, Data, sizeof(Data));
    unsigned EndRx = S.RxTail;
    S.RxTail = StartRx + 2;
    CHECK(Interrupt() && S.RxHead == StartRx + 2 && Owner.Mode.Link.HeaderUsed == 2);
    CHECK(REG(2, R_INT_EN) == 3 && !(REG(2, R_FLAG) & 3));
    S.RxTail = EndRx;
    unsigned Passes = S.Access, Rpt = REG(2, R_RPT);
    S.LogOn = 1;
    S.LogCount = 0;
    CHECK(Asserted(2) && Isr(2) && S.RxHead == EndRx && !Owner.Mode.Link.HeaderUsed);
    S.LogOn = 0;
    // The rest of the frame exceeds MTK_BTIF_RX_BUDGET: one ISR runs two passes.
    // hal_rx_dma_irq_handler: disable the RX IER, clear both flags, advance RPT,
    // re-enable the RX IER.
    const TEST_WRITE RxHead[] = {
        {2, R_INT_EN, 0}, {2, R_FLAG, 3}, {2, R_RPT, Advance(Rpt, MTK_BTIF_RX_BUDGET)}, {2, R_INT_EN, 3},
        {2, R_RPT, Advance(Rpt, EndRx - StartRx - 2)},
    };
    ExpectLog(0, RxHead, RTL_NUMBER_OF(RxHead));
    CHECK(S.Access - Passes == 2);
    CHECK(Owner.Mode.Link.RxNext == Next && !memcmp(Owner.Mode.Link.Body, Data, sizeof(Data)));
    // The ACK went out in the second pass (hal_dma_send_data): mask the TX IER,
    // enable the channel, publish WPT, flush the 4-byte tail, enable the TX IER.
    unsigned Send = FindLog(0, (TEST_WRITE){1, R_INT_EN, 0});
    CHECK(Send < S.LogCount && S.Log[Send + 1].Region == 1 && S.Log[Send + 1].Offset == R_EN &&
          S.Log[Send + 2].Offset == R_WPT && S.Log[Send + 3].Offset == R_FLUSH &&
          S.Log[Send + 4].Offset == R_INT_EN && S.Log[Send + 4].Value == 1);
    CHECK(S.Acks == Acks + 1 && !TestPeer.TxLength && !Owner.Fifo.Count && VffUsed(1) == 0);
    // hal_tx_dma_irq_handler with an empty VFF: disable the IER, which the channel
    // has already done, and clear the flag. One interrupt leaves the line quiet.
    S.LogOn = 1;
    S.LogCount = 0;
    CHECK(Asserted(1) && Isr(1));
    S.LogOn = 0;
    const TEST_WRITE TxDone[] = {{1, R_INT_EN, 0}, {1, R_FLAG, 0}};
    ExpectLog(0, TxDone, RTL_NUMBER_OF(TxDone));
    CHECK(!Interrupt() && !S.Failed && !Owner.Work.Signaled);
    ULONGLONG Token = S.Token;
    S.LogOn = 1;
    S.LogCount = 0;
    // Bluetooth is switched off before the transport stops (stock func_off).
    CHECK(Stop() == STATUS_SUCCESS && !S.Token && !S.BtOn && S.RadioFrames == 2 && S.Quiesced == 1 &&
          S.Releases == 1);
    S.LogOn = 0;
    // btif_{tx,rx}_dma_ctrl(DMA_CTRL_DISABLE) and PIO mode, then the BTIF IRQ.
    // btif_close (mtk_btif.c:1587) restores no other control.
    const TEST_WRITE StopHead[] = {
        {1, R_INT_EN, 0}, {2, R_INT_EN, 0}, {1, R_STOP, 1}, {2, R_STOP, 1},
        {1, R_FLAG, 0}, {2, R_FLAG, 3}, {0, 0x4c, 5}, {0, 0x4c, 4}, {0, 4, 0},
    };
    ExpectLog(S.LogCount - RTL_NUMBER_OF(StopHead), StopHead, RTL_NUMBER_OF(StopHead));
    CHECK(Halted() && !Owner.VendorReady && !Owner.HciEpoch && S.Listed);
    // The MCU kept its WMT session: only Bluetooth starts again.
    ULONG OldEpoch = Owner.Hci.Epoch;
    CHECK(Start() == STATUS_SUCCESS && S.Token > Token && S.Boots == 1 && S.RadioFrames == 3 && S.BtOn);
    CHECK(Owner.ModeSession == Token && Owner.RadioReady && Owner.VendorReady && S.WmtReadies == 2);
    CHECK(Owner.HciEpoch != 0 && Owner.HciEpoch != OldEpoch && Owner.Hci.Link == &Owner.Mode.Link);
    CHECK(Owner.Child == Radio && S.ChildAdds == 1 && !S.ChildDrops);
    Recorded(MtkBtifStageStarted, STATUS_SUCCESS, 0);
    Settle();
    CHECK(Stop() == STATUS_SUCCESS && S.Quiesced == 2 && S.Writes == S.Barriers && Halted());
    Release();
    Release();
    CHECK(S.Unmaps == 3 && S.Deletes == 1 && S.Releases == 2 && S.EnablerDeletes == 1);
    // A new device start does not know the session's STP state: reset the MCU.
    S.Maps = S.Unmaps = S.Interrupts = 0;
    CHECK(Prepare() == STATUS_SUCCESS && !Reg.Faults && Start() == STATUS_SUCCESS);
    Faulted(1, MtkBtifStageSession, STATUS_DEVICE_NOT_READY);
    CHECK(S.Resets == 1 && S.Boots == 2 && S.Enablers == 2 && Owner.ModeSession > Token && Owner.VendorReady);
    Recorded(MtkBtifStageStarted, STATUS_SUCCESS, 1);
    Settle();
    CHECK(Stop() == STATUS_SUCCESS && Halted());
    Release();
    CHECK(S.EnablerDeletes == 2 && S.MaxHoldStallUs < 100000);
}

/* The queued recovery takes the radio off its bus, resets CONN, starts WMT and
 * Bluetooth again and enumerates a new radio. */
static void Recovers(NTSTATUS Status)
{
    const unsigned Boots = S.Boots, Faults = Reg.Faults, Adds = S.ChildAdds, Drops = S.ChildDrops;
    const TEST_CHILD *Old = Radio;
    CHECK(Owner.Faulted && Owner.FaultStatus == Status && Owner.Work.Signaled && !Interrupt());
    CHECK(!(REG(1, R_INT_EN) & 1) && !(REG(2, R_INT_EN) & 3));
    CHECK(RunWork() && !Owner.Work.Signaled && !S.Failed);
    Faulted(Faults + 1, MtkBtifStageStarted, Status);
    CHECK(Reg.WmtDiagPresent && Reg.WmtDiag.ModeStatus == (ULONG)Status);
    Recorded(MtkBtifStageStarted, STATUS_SUCCESS, 1);
    CHECK(S.Boots == Boots + 1 && S.Resets == S.Boots - 1 && !S.Quiesced && Owner.VendorReady && Owner.Online);
    CHECK(S.ChildDrops == Drops + 1 && S.ChildAdds == Adds + 1 && !Owner.Child);
    Enumerate();
    CHECK(Radio && Radio != Old && Owner.Child == Radio);
    Settle();
}

static void TestFaults(void)
{
    // hal_btif_dma_hw_init resets a channel that an earlier owner left running.
    Fresh();
    CHECK(Prepare() == STATUS_SUCCESS);
    REG(1, R_EN) = 1;
    CHECK(Start() == STATUS_SUCCESS && !Reg.Faults && Stop() == STATUS_SUCCESS);
    Release();
    // The BTIF window reads all ones: ten tries, then the start fails.
    Fresh();
    CHECK(Prepare() == STATUS_SUCCESS);
    REG(0, 0x6c) = MAXULONG;
    CHECK(Start() == STATUS_IO_DEVICE_ERROR && S.Releases == 10 && !S.Quiesced && !S.TxFrames);
    Recorded(MtkBtifStageFifo, STATUS_IO_DEVICE_ERROR, 0);
    Faulted(10, MtkBtifStageFifo, STATUS_IO_DEVICE_ERROR);
    CHECK(!Owner.Dma.Live && !REG(1, R_ADDR) && S.Failed == 1 && !S.Listed && Owner.Stopped);
    REG(0, 0x6c) = 0x20;
    Reenable();
    CHECK(Stop() == STATUS_SUCCESS && S.Quiesced == 1);
    Release();
    static const UCHAR InvalidChannel[] = {0x80,0x50,1,0xd1};
    StartRunning();
    ReceiveBytes(InvalidChannel, sizeof(InvalidChannel));
    CHECK(Interrupt());
    Recovers(STATUS_DATA_ERROR);
    // A Bluetooth frame that starts no H4 event or ACL packet.
    static const UCHAR InvalidPacket[] = {HciPacketCommand, 3, 0x0c, 0};
    ChipSend(MTK_BT_STP_CHANNEL, InvalidPacket, sizeof(InvalidPacket));
    CHECK(Interrupt());
    Recovers(STATUS_DEVICE_DATA_ERROR);
    CHECK(Stop() == STATUS_SUCCESS && S.Quiesced == 1 && Halted());
    Release();
    CHECK(S.EnablerDeletes == 1);
    // A fault latched outside the ISR with RX DMA still enabled must not leave
    // the level line unclaimed: the ISR masks and claims it.
    StartRunning();
    WdfWaitLockAcquire(Owner.Lock, NULL);
    BtifFault(&Owner, STATUS_DATA_ERROR);
    WdfWaitLockRelease(Owner.Lock);
    static const UCHAR Byte[] = {0x80};
    ReceiveBytes(Byte, sizeof(Byte));
    CHECK(REG(2, R_INT_EN) == 3 && Asserted(2) && Interrupt());
    Recovers(STATUS_DATA_ERROR);
    CHECK(Stop() == STATUS_SUCCESS && Halted());
    Release();
    // The same for the TX DMA line left asserted by D0 entry; its quiet path
    // masks the RX line too, which is then no longer asserted.
    Fresh();
    CHECK(Prepare() == STATUS_SUCCESS && Start() == STATUS_SUCCESS);
    WdfWaitLockAcquire(Owner.Lock, NULL);
    BtifFault(&Owner, STATUS_DATA_ERROR);
    WdfWaitLockRelease(Owner.Lock);
    REG(1, R_FLAG) = 1;
    CHECK(Asserted(1) && Isr(1));
    Recovers(STATUS_DATA_ERROR);
    CHECK(Stop() == STATUS_SUCCESS && Halted());
    Release();
    // A quiet that cannot read one channel still claims the line it silenced
    // on the other. CONN runs it once: a second pass would find the enable
    // already cleared and claim nothing.
    StartRunning();
    WdfWaitLockAcquire(Owner.Lock, NULL);
    BtifFault(&Owner, STATUS_DATA_ERROR);
    WdfWaitLockRelease(Owner.Lock);
    ReceiveBytes(Byte, sizeof(Byte));
    REG(1, R_INT_EN) = MAXULONG;
    unsigned Access = S.Access, Direct = S.DirectWrites;
    CHECK(Asserted(2) && Isr(2) && !REG(2, R_INT_EN) && !(REG(2, R_FLAG) & 3));
    CHECK(S.Access == Access + 1 && S.DirectWrites == Direct);
    REG(1, R_INT_EN) = 0;
    CHECK(!Interrupt());
    // A TX flag raises the line with INT_EN clear: acknowledged and claimed.
    // With nothing enabled or flagged the line is not claimed.
    REG(1, R_FLAG) |= 1;
    CHECK(Asserted(1) && Isr(1) && !Asserted(1));
    CHECK(!Isr(1) && !Isr(2));
    // Leaving D0 before the recovery ran: the next start resets the MCU. The
    // radio was in D3 meanwhile, so the stack initializes it anyway.
    CHECK(Stop() == STATUS_SUCCESS && !S.Quiesced && S.Boots == 1 && !Reg.Faults && Halted());
    CHECK(RunWork() && !S.Token && S.Acquires == 1);
    CHECK(Start() == STATUS_SUCCESS && S.Boots == 2 && !Reg.Faults && !S.ChildDrops);
    CHECK(Stop() == STATUS_SUCCESS && S.Quiesced == 1);
    Release();
    // A frame cut off by the stop is sent again after its ACK time.
    StartRunning();
    static const UCHAR Partial[] = {0x80,0x40};
    ReceiveBytes(Partial, sizeof(Partial));
    CHECK(Interrupt() && Owner.Mode.Link.HeaderUsed == sizeof(Partial) && !Owner.Work.Signaled);
    CHECK(Stop() == STATUS_SUCCESS && S.Quiesced == 1 && Halted());
    Release();
    CHECK(S.EnablerDeletes == 1);
}

typedef struct {
    MTK_BTIF_DMA *Dma;
    MTK_BTIF_CORE *Core;
    ULONG Transmitted;
} TEST_DMA_SEND;

static NTSTATUS TestDmaSend(PVOID Context)
{
    TEST_DMA_SEND *Send = Context;
    return MtkBtifDmaSend(Send->Dma, Send->Core, &Send->Transmitted);
}

static void TestDmaTx(void)
{
    ULONG Written = 0;
    unsigned Stalled;
    static const UCHAR Data[] = {0xa5, 0xa5};
    // A delayed flush is retried by the stock TX-line path without an ISR wait.
    StartRunning();
    unsigned Completed = S.Completions;
    S.FlushClearUs = 30;
    WriteCommand((WDFREQUEST)(uintptr_t)401, &Written);
    CHECK(S.Completions == Completed + 1 && Written == 3 && VffUsed(1) == 2 && (REG(1, R_FLUSH) & 1));
    CHECK(!S.DataFrames && Asserted(1));
    Settle();
    CHECK(!S.FlushClearUs && VffUsed(1) == 0 && S.DataFrames == 1);
    CHECK(!Owner.Faulted && !(REG(1, R_INT_EN) & 1));
    AckLink();
    // hal_dma_is_tx_allow: a link ACK queued while a flush still runs leaves
    // WPT alone after one short wait; later TX service sends it after the tail.
    Written = 0;
    S.FlushClearUs = 30;
    WriteCommand((WDFREQUEST)(uintptr_t)402, &Written);
    CHECK(S.Completions == Completed + 2 && Written == 3 && (REG(1, R_FLUSH) & 1));
    ChipSend(1, Data, sizeof(Data));
    unsigned Acks = S.Acks;
    Stalled = S.StallUs;
    CHECK(Asserted(2) && Isr(2) && Owner.Fifo.Count == 4 && S.Acks == Acks && S.StallUs - Stalled == 8);
    Settle();
    CHECK(S.Acks == Acks + 1 && S.DataFrames == 2 && VffUsed(1) == 0 && !Owner.Fifo.Count && !Owner.Faulted);
    AckLink();
    CHECK(Stop() == STATUS_SUCCESS && S.Quiesced == 1 && Halted());
    Release();

    // A tail that never flushes: hal_tx_dma_irq_handler repeats the flush 512
    // times and then only disables its interrupt. The STP timeout decides.
    StartRunning();
    Completed = S.Completions;
    S.FlushStuck = 1;
    Written = 0;
    WriteCommand((WDFREQUEST)(uintptr_t)403, &Written);
    CHECK(S.Completions == Completed + 1 && Written == 3 && VffUsed(1) == 2);
    Stalled = S.StallUs;
    for (unsigned Repeat = 1; Repeat < 512; ++Repeat)
        CHECK(Asserted(1) && Interrupt() && Owner.Dma.TxRepeats == Repeat);
    CHECK(Asserted(1) && Interrupt() && Owner.Dma.TxRepeats == 512 && !(REG(1, R_INT_EN) & 1) &&
          !(REG(1, R_FLAG) & 1) && S.StallUs == Stalled);
    CHECK(!Interrupt() && !Owner.Faulted && TimerDue);
    unsigned Retries = 0;
    for (; !Owner.Faulted; ++Retries) FireAckTimer();
    CHECK(Retries == MTK_STP_FULL_RETRIES + 1U && !TimerDue);
    S.FlushStuck = 0;
    S.FlushClearUs = 30; // BTIF takes bytes again
    Recovers(STATUS_IO_TIMEOUT);
    CHECK(Stop() == STATUS_SUCCESS && S.Quiesced == 1 && Halted());
    Release();
    CHECK(S.EnablerDeletes == 1);

    /* TX may move again just before the repeat limit. Progress through the
     * DMA read pointer must give the next frame its own flush budget. */
    StartRunning();
    ULONG FirstWritten = 0, NextWritten = 0;
    S.FlushStuck = 1;
    WriteCommand(REQUEST(406), &FirstWritten);
    CHECK(FirstWritten == 3 && VffUsed(1) == 2);
    for (unsigned Repeat = 1; Repeat < 512; ++Repeat)
        CHECK(Asserted(1) && Isr(1) && Owner.Dma.TxRepeats == Repeat);
    WriteCommand(REQUEST(407), &NextWritten);
    CHECK(!NextWritten && !S.DataFrames);
    S.FlushStuck = 0;
    S.FlushClearUs = 1;
    AdvanceTxFlush(1);
    CHECK(S.DataFrames == 1 && !VffUsed(1));
    S.FlushClearUs = 30;
    ChipAck();
    CHECK(Asserted(2) && Isr(2) && NextWritten == 3 && VffUsed(1) == 2);
    CHECK(Asserted(1) && Isr(1) && Owner.Dma.TxRepeats == 1 && Asserted(1));
    Settle();
    CHECK(S.DataFrames == 2 && !VffUsed(1));
    AckLink();
    CHECK(Stop() == STATUS_SUCCESS && S.Quiesced == 1 && Halted());
    Release();

    // A short WPT is published with no RPT advance until the first TX IRQ.
    // A fresh, successful publication must restore one bounded flush budget.
    StartRunning();
    static const UCHAR Tail[] = {0xa0, 0xa1, 0xa2, 0xa3, 0xa4};
    const ULONG OldWpt = REG(1, R_WPT), OldRpt = REG(1, R_RPT), OldBytes = S.TxDmaBytes;
    memcpy(Owner.Fifo.Tx, Tail, sizeof(Tail));
    Owner.Fifo.Head = 0;
    Owner.Fifo.Tail = sizeof(Tail);
    Owner.Fifo.Count = sizeof(Tail);
    Owner.Dma.TxRepeats = 512;
    Owner.Dma.TxReadPointer = OldRpt;
    S.FlushStuck = 1;
    TEST_DMA_SEND Send = {&Owner.Dma, &Owner.Fifo, 0};
    WdfWaitLockAcquire(Owner.Lock, NULL);
    NTSTATUS Sent = Owner.Conn.Access(Owner.Conn.Header.Context, Owner.Token, TestDmaSend, &Send);
    WdfWaitLockRelease(Owner.Lock);
    CHECK(Sent == STATUS_SUCCESS && Send.Transmitted == sizeof(Tail) && Owner.Fifo.Count == 0);
    CHECK(REG(1, R_WPT) == Advance(OldWpt, (unsigned)sizeof(Tail)) &&
          REG(1, R_RPT) == OldRpt && VffUsed(1) == sizeof(Tail));
    CHECK(Asserted(1) && Isr(1));
    CHECK(Owner.Dma.TxRepeats == 1 && Asserted(1));

    // Once BTIF accepts bytes, the tail drains and the empty-VFF IRQ masks.
    S.Silent = 1;
    S.FlushStuck = 0;
    S.FlushClearUs = 1;
    AdvanceTxFlush(1);
    CHECK(!VffUsed(1) && REG(1, R_RPT) == REG(1, R_WPT) &&
          S.TxDmaBytes == OldBytes + sizeof(Tail));
    CHECK(Asserted(1) && Isr(1) && !(REG(1, R_INT_EN) & 1) && Owner.Dma.TxRepeats == 0);
    S.Silent = 0;
    CHECK(Stop() == STATUS_SUCCESS && S.Quiesced == 1 && Halted());
    Release();
}

static void TestDmaChannels(void)
{
    // A channel whose STOP never clears, or clears while EN stays set: after at
    // most the stock 10 ms the channel reset ends it, and the stop is clean.
    for (unsigned Case = 0; Case < 2; ++Case) {
        StartRunning();
        CHECK(REG(2, R_EN) & 1);
        *(Case ? &S.StopIgnored : &S.StopStuck) = DMA_BIT(2);
        S.MaxHoldStallUs = 0;
        S.LogOn = 1;
        CHECK(Stop() == STATUS_SUCCESS && !S.Token && S.Quiesced == 1 && Halted());
        S.LogOn = 0;
        const unsigned Reset = FindLog(0, (TEST_WRITE){2, R_RST, 1});
        CHECK(Reset < S.LogCount && S.Log[Reset - 1].Region == 2 && S.Log[Reset - 1].Offset == R_STOP);
        CHECK(S.MaxHoldStallUs == (Case ? 0 : 10000));
        Release();
        CHECK(S.EnablerDeletes == 1);
    }
    // Not even the hard reset ends it: the clean stop and the teardown halt
    // each give up, BTIF stops requesting DMA, the lease is released unquiesced
    // and the VFF memory is kept.
    StartRunning();
    S.StopStuck = S.ResetStuck = S.HardStuck = DMA_BIT(2);
    S.MaxHoldStallUs = 0;
    CHECK(Stop() == STATUS_SUCCESS && !S.Token && !S.Quiesced && S.Releases == 1);
    CHECK(Owner.Dma.Live && !(REG(1, R_EN) & 1) && (REG(2, R_EN) & 1) && !(REG(0, 0x4c) & 3));
    CHECK(!REG(1, R_INT_EN) && !REG(2, R_INT_EN));
    CHECK(S.MaxHoldStallUs == 2 * (10000 + 1000));
    Release();
    CHECK(Owner.DmaEnabler == ENABLER && !S.EnablerDeletes && S.Unmaps == 3);
    // The next start resets that channel and uses the same memory.
    S.StopStuck = S.ResetStuck = S.HardStuck = S.Maps = S.Unmaps = S.Interrupts = 0;
    CHECK(Prepare() == STATUS_SUCCESS && S.Enablers == 1 && Start() == STATUS_SUCCESS && !Reg.Faults && S.Boots == 2);
    Settle();
    CHECK(Stop() == STATUS_SUCCESS && S.Quiesced == 1 && Halted());
    Release();
    CHECK(S.EnablerDeletes == 1 && !Owner.DmaEnabler);

    // A channel found running at DMA start (here RX): the warm reset does not
    // clear EN, so after ten 100 us polls the stock hard reset recovers it.
    Fresh();
    CHECK(Prepare() == STATUS_SUCCESS);
    S.ArmRxEnable = 1;
    S.ResetStuck = DMA_BIT(2);
    S.LogOn = 1;
    CHECK(Start() == STATUS_SUCCESS && Owner.Dma.Running && !Reg.Faults);
    S.LogOn = 0;
    unsigned Hard = FindLog(0, (TEST_WRITE){2, R_RST, 2});
    CHECK(Hard < S.LogCount && S.Log[Hard - 1].Value == 1 && S.Log[Hard + 1].Offset == R_RST &&
          S.Log[Hard + 1].Value == 0 && S.Log[Hard + 2].Offset == R_ADDR);
    CHECK(S.StallUs >= 10 * 100);
    Settle();
    CHECK(Stop() == STATUS_SUCCESS && Halted());
    Release();

    // If the hard reset does not stop it either, the VFF is never programmed
    // under it: the try ends with a stop, and the next one starts the channel.
    Fresh();
    CHECK(Prepare() == STATUS_SUCCESS);
    S.ArmRxEnable = 1;
    S.ResetStuck = S.HardStuck = DMA_BIT(2);
    S.LogOn = 1;
    CHECK(Start() == STATUS_SUCCESS && S.Releases == 1 && !S.Quiesced);
    S.LogOn = 0;
    Faulted(1, MtkBtifStageFifo, STATUS_IO_TIMEOUT);
    CHECK(FindLog(0, (TEST_WRITE){2, R_ADDR, (unsigned)S.La[1]}) > FindLog(0, (TEST_WRITE){2, R_STOP, 1}));
    CHECK(Stop() == STATUS_SUCCESS && S.Quiesced == 1);
    Release();
    CHECK(S.EnablerDeletes == 1);
}

static void FireAckTimer(void)
{
    CHECK(TimerDue != 0 && TimerDue >= S.NowMs);
    S.NowMs = TimerDue;
    TimerDue = 0;
    BtifRetryTimeout(TIMER);
}

static void RunRadioWork(void)
{
    CHECK(S.RadioWake);
    S.RadioWake(S.RadioWakeContext);
    FireAckTimer();
    Settle();
}

static void TestThermal(void)
{
    for (unsigned Test = 0; Test < 7; ++Test) {
        Fresh();
        S.VendorAdie = 0x6635U;
        S.RadioCaps = (1U << MTK_CONN_RADIO_FM);
        TempCount = 0;
        TempValue = Test == 1 ? 0x87 : Test == 2 ? 0xff : 42;
        TempSilent = Test == 3 ? 2 : Test == 4 ? 1 : Test == 5 ? 3 : 0;
        TempInvalid = Test == 6 ? 2 : 0;
        LONG Degrees = 333;
        CHECK(Prepare() == STATUS_SUCCESS && Start() == STATUS_SUCCESS);
        Settle();
        WDFREQUEST Request = (WDFREQUEST)(uintptr_t)935;
        MapRequestBuffers(Request, NULL, 0, &Degrees, sizeof(Degrees));
        RequestMode = 1;
        BtifThermalIoctl(PARENT_QUEUE, Request, sizeof(Degrees), 0, IOCTL_MTK_BTIF_TEMPERATURE);
        CHECK(S.CompletionStatuses[S.Completions-1] == STATUS_INVALID_DEVICE_REQUEST && !TempCount);
        RequestMode = KernelMode;
        BtifThermalIoctl(PARENT_QUEUE, Request, 1, 0, IOCTL_MTK_BTIF_TEMPERATURE);
        CHECK(S.CompletionStatuses[S.Completions-1] == STATUS_INVALID_DEVICE_REQUEST && !TempCount);
        Owner.ThermalActive = TRUE;
        CHECK(BtifReadTemperature(&Owner, &Degrees) == STATUS_DEVICE_BUSY && !TempCount);
        Owner.ThermalActive = FALSE;
        BtifThermalIoctl(PARENT_QUEUE, Request, sizeof(Degrees), 0, IOCTL_MTK_BTIF_TEMPERATURE);
        NTSTATUS Status = S.CompletionStatuses[S.Completions-1];
        CHECK(S.CompletionInfo[S.Completions-1] == (Test < 2 ? sizeof(Degrees) : 0));
        CHECK(!S.Lock && !Owner.ThermalActive && !Owner.Faulted);
        CHECK(TempCount == (Test == 4 ? 2 : 3) && TempCommands[0] == 1 &&
              TempCommands[TempCount-1] == 3 && (Test == 4 || TempCommands[1] == 2));
        if (Test < 2) CHECK(Status == STATUS_SUCCESS && Degrees == (Test ? -7 : 42));
        else CHECK(Degrees == 333 && Status == (TempSilent ? STATUS_IO_TIMEOUT : STATUS_DEVICE_DATA_ERROR));
        if (TempSilent || TempInvalid)
            CHECK(BtifReadTemperature(&Owner, &Degrees) == STATUS_DEVICE_NOT_CONNECTED);
        Settle();
        CHECK(Stop() == STATUS_SUCCESS);
        CHECK(BtifReadTemperature(&Owner, &Degrees) == STATUS_DEVICE_NOT_CONNECTED);
        Release();
    }
}

static void TestSharedRadio(void)
{
    Fresh();
    S.VendorAdie = 0x6635U;
    S.RadioCaps = (1U << MTK_CONN_RADIO_FM) | (1U << MTK_CONN_RADIO_GPS);
    CHECK(Prepare() == STATUS_SUCCESS && Start() == STATUS_SUCCESS && S.Channels.Online);
    Settle();
    char FmFile = 0, GpsFile = 0;
    MTK_CONN_RADIO_HANDLE Fm, Gps;
    uint64_t FmTicket, GpsTicket;
    CHECK(MtkRadioBeginOpen(&S.Channels, &FmFile, 1, &Fm, &FmTicket) == MtkRadioPending);
    CHECK(MtkRadioBeginOpen(&S.Channels, &GpsFile, 2, &Gps, &GpsTicket) == MtkRadioPending);
    RunRadioWork();
    CHECK(MtkRadioGetResult(&S.Channels, &FmFile, &Fm, FmTicket) == MtkRadioOk);
    CHECK(MtkRadioGetResult(&S.Channels, &GpsFile, &Gps, GpsTicket) == MtkRadioOk);
    CHECK(S.ClientControlFrames == 2 && !Owner.SharedTicket);
    TempCount = TempSilent = TempInvalid = 0;
    TempValue = 35;
    LONG Degrees = 0;
    CHECK(BtifReadTemperature(&Owner, &Degrees) == STATUS_SUCCESS && Degrees == 35);
    CHECK(TempCount == 3 && !Owner.SharedTicket && !Owner.SharedUncertain);

    // The WMT read reply is lost, but the concurrent GPS payload must be
    // transmitted before the temperature request times out.
    const UCHAR During[] = {0x42, 0x35};
    CHECK(MtkRadioBeginWrite(&S.Channels, &GpsFile, &Gps, During, sizeof(During), &GpsTicket) == MtkRadioPending);
    DataDuringThermal = TempCount = 0;
    TempSilent = 2;
    CHECK(BtifReadTemperature(&Owner, &Degrees) == STATUS_IO_TIMEOUT);
    CHECK(DataDuringThermal == 1 && TempCount == 3 && TempCommands[2] == 3);
    CHECK(MtkRadioGetResult(&S.Channels, &GpsFile, &Gps, GpsTicket) == MtkRadioOk);
    CHECK(!Owner.Faulted && !Owner.SharedUncertain);
    TempSilent = 0;

    const UCHAR Payload[] = {0x1a, 0x2b, 0x3c};
    CHECK(MtkRadioBeginWrite(&S.Channels, &GpsFile, &Gps, Payload, sizeof(Payload), &GpsTicket) == MtkRadioPending);
    CHECK(MtkRadioBeginWrite(&S.Channels, &FmFile, &Fm, Payload, sizeof(Payload), &FmTicket) == MtkRadioPending);
    S.RadioWake(S.RadioWakeContext);
    FireAckTimer();
    CHECK(Owner.Mode.Link.TxLength && S.ClientDataFrames == 2);
    ULONG First = S.SharedTxCount - 1;
    ULONG Written = 0;
    WriteCommand((WDFREQUEST)(uintptr_t)657, &Written);
    Settle();
    CHECK(Written == 3 && S.DataFrames == 1 && S.ClientDataFrames == 3);
    CHECK(S.SharedTxChannels[First] == 1 && S.SharedTxChannels[First + 1] == 0 &&
          S.SharedTxChannels[First + 2] == 2);
    CHECK(MtkRadioGetResult(&S.Channels, &GpsFile, &Gps, GpsTicket) == MtkRadioOk &&
          MtkRadioGetResult(&S.Channels, &FmFile, &Fm, FmTicket) == MtkRadioOk);
    CHECK(MtkStpFullTransmit(&TestPeer, 1, Payload, sizeof(Payload), S.NowMs) == MtkStpOk);
    Settle();
    UCHAR Out[sizeof(Payload)];
    size_t Bytes;
    CHECK(MtkRadioRead(&S.Channels, &FmFile, &Fm, Out, sizeof(Out), &Bytes) == MtkRadioOk &&
          Bytes == sizeof(Out) && !memcmp(Out, Payload, Bytes));
    CHECK(MtkRadioRead(&S.Channels, &GpsFile, &Gps, Out, sizeof(Out), &Bytes) == MtkRadioPending);

    S.SilentSharedControl = TRUE;
    CHECK(MtkRadioBeginClose(&S.Channels, &FmFile, &Fm, &FmTicket) == MtkRadioPending);
    RunRadioWork();
    CHECK(Owner.SharedTicket && !Owner.Mode.Link.TxLength && !Owner.Faulted);
    FireAckTimer();
    CHECK(!Owner.SharedTicket && Owner.SharedUncertain && !Owner.Faulted && !S.Channels.Online);
    CHECK(MtkRadioGetResult(&S.Channels, &FmFile, &Fm, FmTicket) == MtkRadioReset);

    Written = 0;
    WriteCommand((WDFREQUEST)(uintptr_t)658, &Written);
    CHECK(Written == 3 && S.DataFrames == 2 && !Owner.Faulted);
    Settle();
    // The lost reply leaves the MCU's state unknown: it is reset at the next start.
    CHECK(Stop() == STATUS_SUCCESS && !S.Quiesced && !S.RadioWake);
    Release();
}

static void TestVendorStart(void)
{
    for (unsigned Variant = 0; Variant < 5; ++Variant) {
        Fresh();
        S.VendorAdie = Variant == 0 ? 0x6631U : 0x6635U;
        S.RadioCaps = (1U << MTK_CONN_RADIO_FM) | (1U << MTK_CONN_RADIO_GPS);
        if (Variant == 1) {
            const UCHAR Existing[] = {2, 3, 4, 5, 6, 7};
            memcpy(S.BdAddress, Existing, sizeof(Existing));
            S.BdStored = TRUE;
        }
        if (Variant == 2 || Variant == 3) S.RejectVendor = 0xfc79;
        S.VendorCommandStatus = Variant == 3;
        if (Variant == 4) S.SilentVendor = 0xfc79;
        CHECK(Prepare() == STATUS_SUCCESS && Start() == STATUS_SUCCESS && S.Boots == 1 && !Reg.Faults);
        if (Variant >= 2) {
            // As in stock, only Bluetooth is off again: WMT serves WLAN, FM and GPS.
            const NTSTATUS Status = Variant == 4 ? STATUS_IO_TIMEOUT : STATUS_DEVICE_DATA_ERROR;
            Recorded(MtkBtifStageVendor, Status, 0xfc790000U | (Variant != 4));
            CHECK(S.VendorDiag.Result == (Variant == 4 ? MtkBtVendorTimeout : MtkBtVendorRejected) &&
                  S.VendorDiag.Completed == 1);
            CHECK(!Owner.VendorReady && !Owner.HciEpoch && !S.BtOn && S.RadioFrames == 2);
            CHECK(Owner.Online && S.WmtReadies == 1 && S.Token && S.Channels.Online && !Owner.Work.Signaled);
            CHECK(!S.Listed && !Radio);
            Settle();
            CHECK(Stop() == STATUS_SUCCESS && S.Quiesced == 1);
        } else {
            CHECK(Owner.VendorReady && S.VendorCommands == VENDOR_COMMANDS);
            CHECK(S.BdStored && MtkBtAddressValid(S.BdAddress) && S.RandomCalls == (Variant == 0));
            CHECK(S.VendorDiag.Completed == 6 && S.VendorDiag.Adie == S.VendorAdie);
            CHECK(S.VendorDiag.AddressSource == (Variant == 0 ? MtkBtAddressGenerated : MtkBtAddressStored));
            Settle();
            CHECK(Stop() == STATUS_SUCCESS && !Owner.VendorReady);
            // Function-off drops the MCU's Bluetooth state: the script runs at each start.
            S.VendorCommands = 0;
            CHECK(Start() == STATUS_SUCCESS && S.Boots == 1 && S.VendorCommands == VENDOR_COMMANDS &&
                  Owner.VendorAttempts == 2);
            Settle();
            CHECK(Stop() == STATUS_SUCCESS && S.Quiesced == 2);
        }
        Release();
    }
    // Function-on: rejected by the firmware, or a peer that stops answering.
    for (unsigned Silent = 1; Silent <= 3; ++Silent) {
        Fresh();
        S.RadioSilent = Silent;
        CHECK(Prepare() == STATUS_SUCCESS);
        const NTSTATUS Status = Silent == 3 ? STATUS_DEVICE_NOT_READY : STATUS_IO_TIMEOUT;
        const ULONG Detail = Silent == 3 ? 1U | 1U << 17 : 255U | 1U << 16;
        CHECK(Start() == (Silent == 3 ? STATUS_SUCCESS : Status) && !S.BtOn && !Owner.VendorReady && !Radio);
        Recorded(MtkBtifStageRadio, Status, Detail);
        if (Silent == 3) {
            CHECK(Owner.Online && S.Boots == 1 && !Reg.Faults && S.RadioFrames == 1);
            CHECK(Stop() == STATUS_SUCCESS && S.Quiesced == 1);
        } else {
            Faulted(10, MtkBtifStageRadio, Status);
            CHECK(S.Boots == 10 && !Owner.Online && !S.Token && Reg.Fault.Detail == Detail && S.Failed == 1);
            CHECK(Stop() == STATUS_SUCCESS);
        }
        Release();
    }
}

static void TestFactoryAddress(void)
{
    Fresh();
    S.FactoryNvram = TRUE;
    S.BdAddress[0] = 0x22;
    S.BdStored = TRUE;
    CHECK(Prepare() == STATUS_SUCCESS && S.FactoryReads == 1);
    CHECK(Start() == STATUS_SUCCESS && Owner.VendorReady && !S.RandomCalls);
    CHECK(S.VendorDiag.AddressSource == MtkBtAddressFactory &&
          !memcmp(S.BdAddress, FactoryAddressFixture, sizeof(FactoryAddressFixture)));
    Settle();
    CHECK(Stop() == STATUS_SUCCESS);
    CHECK(Start() == STATUS_SUCCESS && Owner.VendorReady && S.FactoryReads == 1);
    Settle();
    CHECK(Stop() == STATUS_SUCCESS);
    Release();
}

static void TestQuietPeer(void)
{
    ULONG Written = 0;
    StartRunning();
    WriteCommand((WDFREQUEST)(uintptr_t)630, &Written);
    CHECK(Written == 3 && Owner.Mode.Link.TxLength && TimerDue);
    unsigned Frames = S.DataFrames;
    FireAckTimer();
    CHECK(S.DataFrames == Frames + 1 && TimerDue && !Owner.Faulted);
    AckLink();
    CHECK(!TimerDue && !Owner.RetryTimerArmed && S.DataFrames == Frames + 1 && !Owner.Faulted);
    CHECK(Stop() == STATUS_SUCCESS && S.Quiesced == 1);
    Release();

    StartRunning();
    WriteCommand((WDFREQUEST)(uintptr_t)631, &Written);
    for (unsigned Retry = 0; Retry < MTK_STP_FULL_RETRIES + 1U; ++Retry)
        FireAckTimer();
    CHECK(!TimerDue);
    Recovers(STATUS_IO_TIMEOUT);
    CHECK(Stop() == STATUS_SUCCESS && S.Quiesced == 1);
    Release();
    const unsigned Access = S.Access;
    BtifRetryTimeout(TIMER);
    CHECK(S.Access == Access && !TimerDue);
}

static void TestSharedWakeTimer(void)
{
    Fresh();
    S.VendorAdie = 0x6635U;
    S.RadioCaps = (1U << MTK_CONN_RADIO_FM) | (1U << MTK_CONN_RADIO_GPS);
    CHECK(Prepare() == STATUS_SUCCESS && Start() == STATUS_SUCCESS && S.Channels.Online);
    Settle();
    CHECK(S.RadioWake);
    if (!S.RadioWake) return;
    CHECK(!TimerDue && !Owner.RetryTimerArmed && !Owner.SharedWakePending);
    unsigned Stops = S.TimerStops;
    CHECK(!BtifServiceLoop(&Owner, MTK_BTIF_LINE_NONE));
    CHECK(!BtifServiceLoop(&Owner, MTK_BTIF_LINE_NONE));
    CHECK(S.TimerStops == Stops && !TimerDue); /* no repeated idle cancellation */

    S.RadioWake(S.RadioWakeContext);
    CHECK(TimerDue == S.NowMs + 1U && Owner.RetryTimerArmed && Owner.SharedWakePending);
    // A service pass may beat the deferred one-shot timer. It drains this wake
    // and cancels that stale callback without losing a wake arriving mid-pass.
    CHECK(!BtifServiceLoop(&Owner, MTK_BTIF_LINE_NONE));
    CHECK(!TimerDue && !Owner.RetryTimerArmed && !Owner.SharedWakePending && S.TimerStops == Stops + 1U);
    S.RadioWakeDuringAccess = TRUE;
    CHECK(!BtifServiceLoop(&Owner, MTK_BTIF_LINE_NONE));
    CHECK(TimerDue == S.NowMs + 1U && Owner.RetryTimerArmed && Owner.SharedWakePending);
    FireAckTimer();
    CHECK(!TimerDue && !Owner.RetryTimerArmed && !Owner.SharedWakePending && !Owner.Faulted);
    CHECK(S.TimerStops == Stops + 2U);
    CHECK(Stop() == STATUS_SUCCESS && !Owner.RetryTimerArmed);
    Release();
}

static void TestDmaRepeats(void)
{
    ULONG Written = 0;
    // A TX flag that keeps returning while the VFF does not drain: each stale
    // flag is acknowledged, and the 512th disables the interrupt until the
    // STP retry sends again.
    StartRunning();
    S.TxHold = 1;
    WriteCommand((WDFREQUEST)(uintptr_t)601, &Written);
    CHECK(Written == 3 && VffUsed(1) == 10 && (REG(1, R_INT_EN) & 1) && !Asserted(1));
    for (unsigned Repeat = 1; Repeat < 512; ++Repeat) {
        REG(1, R_FLAG) |= 1;
        REG(1, R_INT_EN) = 0;
        CHECK(Asserted(1) && Isr(1) && !Asserted(1) && (REG(1, R_INT_EN) & 1));
    }
    REG(1, R_FLAG) |= 1;
    CHECK(Isr(1) && !Asserted(1) && !REG(1, R_INT_EN) && !Owner.Faulted && TimerDue);
    S.TxHold = 0;
    FireAckTimer();
    CHECK(S.DataFrames == 2 && !VffUsed(1) && Asserted(1));
    AckLink();
    CHECK(!Owner.Faulted && Stop() == STATUS_SUCCESS && S.Quiesced == 1 && Halted());
    Release();

    // An RX flag without data is acknowledged like any other.
    StartRunning();
    for (unsigned Repeat = 0; Repeat < 600; ++Repeat) {
        REG(2, R_FLAG) |= Repeat & 1U ? 1 : 2;
        CHECK(Asserted(2) && Isr(2) && REG(2, R_INT_EN) == 3 && !Asserted(2) && !Owner.Faulted);
    }
    CHECK(Stop() == STATUS_SUCCESS && S.Quiesced == 1 && Halted());
    Release();
}

/* The chip's window holds seven frames: it sends on before the first ACK. */
static void ChipBurst(unsigned Events)
{
    for (unsigned Index = 0; Index < Events; ++Index) {
        ChipEvent((UCHAR)(0x40 + Index));
        TestPeer.TxLength = 0;
        TestPeer.TxNext = (TestPeer.TxNext + 1U) & 7U;
    }
}

/* stp_process_packet acknowledges each frame before it looks at the queue, and
 * drops what the full queue cannot take. The 16384 bytes hold 63 events of the
 * largest size, and then a smaller one. */
static void TestFullQueue(void)
{
    UCHAR Output[EVENT_READ_BYTES], Event[3 + 255] = {HciPacketEvent, 0xff, 255};
    const BTHX_HCI_READ_WRITE_CONTEXT *Packet = (const void *)Output;
    unsigned Completions = 0;
    StartRunning();
    for (unsigned Round = 0; Round < 3; ++Round) {
        for (unsigned Index = 0; Index < 70; ++Index) {
            const unsigned Acks = S.Acks;
            CHECK(S.RxHead == S.RxTail);
            S.RxHead = S.RxTail = 0;
            for (unsigned Byte = 3; Byte < sizeof(Event); ++Byte) Event[Byte] = (UCHAR)(Round * 100 + Index + Byte);
            ChipSend(MTK_BT_STP_CHANNEL, Event, sizeof(Event));
            Settle();
            CHECK(S.Acks == Acks + 1 && !TestPeer.TxLength && REG(2, R_INT_EN) == 3 && !Owner.Fifo.Count);
            CHECK(Owner.Hci.Events.Count == (Index < 63 ? Index + 1 : 63) && !Owner.Faulted);
        }
        ChipEvent(0x40);
        Settle();
        CHECK(Owner.Hci.Events.Count == 64);
        for (unsigned Index = 0; Index < 64; ++Index) {
            HostRead(REQUEST(500 + Index), HciPacketEvent, Output, sizeof(Output));
            CHECK(S.Completions == ++Completions && S.CompletionStatuses[Completions - 1] == STATUS_SUCCESS);
            CHECK(Packet->DataLen == (Index < 63 ? 257 : 3) && Packet->Data[0] == (Index < 63 ? 0xff : 0x40));
            for (unsigned Byte = 0; Index < 63 && Byte < 255; ++Byte)
                CHECK(Packet->Data[2 + Byte] == (UCHAR)(Round * 100 + Index + Byte + 3));
        }
        CHECK(!Owner.Hci.Events.Count && !Owner.Hci.Events.Bytes);
    }
    // One interrupt drains more than one pass can take.
    S.RxHead = S.RxTail = 0;
    ChipBurst(40);
    CHECK(S.RxTail > MTK_BTIF_RX_BUDGET && Asserted(2) && Isr(2) && !VffUsed(2) && Owner.Hci.Events.Count == 40);
    Settle();
    CHECK(Stop() == STATUS_SUCCESS && S.Quiesced == 1 && Halted() && !Owner.Hci.Events.Count);
    Release();
}

static void TestHciRequests(void)
{
    UCHAR Output[EVENT_READ_BYTES] = {0};
    const BTHX_HCI_READ_WRITE_CONTEXT *Packet = (const void *)Output;
    BTHX_VERSION Version = {0};
    ULONG Written = 0;
    StartRunning();
    // Answered at once: a query, and requests that no session could serve.
    MapRequestBuffers(REQUEST(300), NULL, 0, &Version, sizeof(Version));
    HostSend(REQUEST(300), IOCTL_BTHX_GET_VERSION);
    CHECK(S.Completions == 1 && S.CompletionStatuses[0] == STATUS_SUCCESS &&
          S.CompletionInfo[0] == sizeof(Version) && Version.Version == BTHX_DDI_VERSION_1);
    HostSend(REQUEST(300), 0);
    CHECK(S.Completions == 2 && S.CompletionStatuses[1] == STATUS_INVALID_DEVICE_REQUEST);
    HostRead(REQUEST(301), HciPacketEvent, Output, sizeof(Output) - 1);
    CHECK(S.Completions == 3 && S.CompletionStatuses[2] == STATUS_BUFFER_TOO_SMALL && !S.CompletionInfo[2]);

    HostRead(REQUEST(301), HciPacketEvent, Output, sizeof(Output));
    CHECK(S.Completions == 3 && Radio->Queues[EventQueue].Count == 1);
    unsigned Next = (Owner.Mode.Link.RxNext + 1U) & 7U, Acks = S.Acks;
    ChipEvent(0x0e);
    // The RX VFF threshold line delivers the event.
    CHECK(Asserted(2) && Interrupt());
    CHECK(S.Completions == 4 && S.Completed[3] == REQUEST(301) && S.CompletionStatuses[3] == STATUS_SUCCESS);
    CHECK(S.CompletionInfo[3] == FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data) + 3U);
    CHECK(Packet->Type == HciPacketEvent && Packet->DataLen == 3 &&
          Packet->Data[0] == 0x0e && Packet->Data[1] == 1 && Packet->Data[2] == 0);
    CHECK(Owner.Hci.Events.Count == 0 && Owner.Mode.Link.RxNext == Next);
    // The link ACK queued by Accept left through the TX VFF in the same pass,
    // and the TX line it raised was handled in the same delivery round.
    CHECK(S.Acks == Acks + 1 && !TestPeer.TxLength && !Owner.Fifo.Count && !Interrupt());

    // There is no TX doorbell in DMA mode: the request path moves the whole
    // frame into the TX VFF (an 8-byte burst plus a flushed 2-byte tail). As
    // __bt_write, the write ends once STP holds the frame, before its ACK.
    unsigned Flushes = S.Flushes;
    WriteCommand(REQUEST(302), &Written);
    CHECK(S.DataFrames == 1 && S.DataPayloadBytes == 4 && S.Flushes == Flushes + 1 && Owner.Mode.Link.TxLength);
    CHECK(S.Completions == 5 && S.CompletionStatuses[4] == STATUS_SUCCESS &&
          S.CompletionInfo[4] == sizeof(Written) && Written == 3);
    // The drained VFF raises the TX threshold line once; its handler masks it.
    CHECK(Asserted(1) && Interrupt() && !(REG(1, R_INT_EN) & 1) && !(REG(1, R_FLAG) & 1));
    CHECK(!Interrupt());
    AckLink();

    // The stack cancels what waits before the radio leaves D0; nothing of it is
    // left for the next D0.
    HostRead(REQUEST(303), HciPacketEvent, Output, sizeof(Output));
    CHECK(Stop() == STATUS_SUCCESS && S.Quiesced == 1 && Halted() && S.Canceled == 1 && S.Completions == 5);
    CHECK(Start() == STATUS_SUCCESS);
    Settle();
    WriteCommand(REQUEST(304), &Written);
    CHECK(S.Completions == 6 && S.CompletionStatuses[5] == STATUS_SUCCESS);
    AckLink();
    // Packets that nobody read end with the session, and do not spoil it.
    ChipBurst(6);
    Settle();
    CHECK(Owner.Hci.Events.Count == 6 && Stop() == STATUS_SUCCESS && S.Quiesced == 2 && Halted());
    CHECK(!Owner.Hci.Events.Count);
    Release();
    CHECK(S.EnablerDeletes == 1);

    // Acceptance by STP is insufficient when posting the frame to APDMA fails.
    StartRunning();
    REG(1, R_INT_EN) = MAXULONG; // the TX window is unreadable during send
    Written = 0;
    WriteCommand(REQUEST(305), &Written);
    CHECK(!S.DataFrames && Owner.Faulted && Owner.FaultStatus == STATUS_IO_DEVICE_ERROR);
    CHECK(S.Completions == 1 && S.CompletionStatuses[0] == STATUS_IO_DEVICE_ERROR &&
          !S.CompletionInfo[0] && !Written);
    REG(1, R_INT_EN) = 0;
    Recovers(STATUS_IO_DEVICE_ERROR);
    CHECK(Stop() == STATUS_SUCCESS && Halted());
    Release();
}

/* The stack's completion routine takes the packet and sends the read again. The
 * chip goes on meanwhile, and another processor takes the interrupt. */
static UCHAR OrderOutput[3][EVENT_READ_BYTES], OrderTags[32];
static unsigned OrderTaken, OrderNested;
static void OrderComplete(WDFREQUEST Request)
{
    const unsigned Slot = (unsigned)(uintptr_t)Request - 800U;
    CHECK(Slot < 3 && OrderTaken < RTL_NUMBER_OF(OrderTags) && S.CompletionStatuses[S.Completions - 1] == STATUS_SUCCESS);
    OrderTags[OrderTaken++] = ((PBTHX_HCI_READ_WRITE_CONTEXT)OrderOutput[Slot])->Data[0];
    const unsigned Taken = OrderTaken;
    if (S.RxTail < sizeof(S.Rx) - 32U && OrderNested < 20U) {
        ChipEvent((UCHAR)(0x60 + ++OrderNested));
        CHECK(Interrupt() && OrderTaken == Taken);
    }
    HostRead(Request, HciPacketEvent, OrderOutput[Slot], sizeof(OrderOutput[Slot]));
    CHECK(OrderTaken == Taken); // the thread that completes this read does the next
}

static void TestHciOrder(void)
{
    // Commands sent at once wait for the one STP slot, and none fails.
    ULONG Written[6] = {0};
    StartRunning();
    for (unsigned Index = 0; Index < 6; ++Index) HostWrite(REQUEST(700 + Index), (UCHAR)(1 + Index), &Written[Index]);
    for (unsigned Index = 0; Index < 6; ++Index) {
        CHECK(S.Completions == Index + 1 && S.DataFrames == Index + 1 && S.DataTags[Index] == 1 + Index);
        CHECK(S.Completed[Index] == REQUEST(700 + Index) && S.CompletionStatuses[Index] == STATUS_SUCCESS &&
              Written[Index] == 3 && Radio->Queues[WriteQueue].Count == 5 - Index);
        AckLink();
    }
    CHECK(S.Completions == 6 && !Owner.Mode.Link.TxLength);

    // Three reads are always pending, and packets arrive during completions.
    OrderTaken = OrderNested = 0;
    for (unsigned Slot = 0; Slot < 3; ++Slot)
        HostRead(REQUEST(800 + Slot), HciPacketEvent, OrderOutput[Slot], sizeof(OrderOutput[Slot]));
    S.OnComplete = OrderComplete;
    ChipEvent(0x60);
    Settle();
    S.OnComplete = NULL;
    CHECK(OrderNested == 20 && OrderTaken == 21 && Radio->Queues[EventQueue].Count == 3);
    for (unsigned Index = 0; Index < OrderTaken; ++Index) CHECK(OrderTags[Index] == 0x60 + Index);
    CHECK(Stop() == STATUS_SUCCESS && S.Quiesced == 1 && S.Canceled == 3);
    Release();
}

/* The link serves WLAN, FM and GPS too, whether or not a radio in D0 reads. */
static void TestNoReader(void)
{
    static const UCHAR Fm[] = {0x1a, 0x2b};
    char File = 0;
    MTK_CONN_RADIO_HANDLE Handle;
    uint64_t Ticket;
    UCHAR Output[EVENT_READ_BYTES], Out[sizeof(Fm)];
    size_t Bytes;
    Fresh();
    S.VendorAdie = 0x6635U;
    S.RadioCaps = 1U << MTK_CONN_RADIO_FM;
    // The bring-up is done, but PnP has not started the child yet.
    CHECK(Prepare() == STATUS_SUCCESS && StartOwner() == STATUS_SUCCESS && S.Listed && !Owner.Child);
    for (unsigned Index = 0; Index < 10; ++Index) {
        ChipEvent((UCHAR)Index);
        Settle();
        CHECK(Owner.Hci.Events.Count == Index + 1 && !TestPeer.TxLength);
    }
    CHECK(MtkRadioBeginOpen(&S.Channels, &File, MTK_CONN_RADIO_FM, &Handle, &Ticket) == MtkRadioPending);
    RunRadioWork();
    CHECK(MtkRadioGetResult(&S.Channels, &File, &Handle, Ticket) == MtkRadioOk);
    // As BT_open, the start of the radio empties the queue.
    Enumerate();
    CHECK(Radio && Owner.Child == Radio && !Owner.Hci.Events.Count);
    ChipEvent(0x55);
    Settle();
    CHECK(Owner.Hci.Events.Count == 1);
    HostRead(REQUEST(900), HciPacketEvent, Output, sizeof(Output));
    CHECK(S.Completions == 1 && ((PBTHX_HCI_READ_WRITE_CONTEXT)Output)->Data[0] == 0x55);
    // Bluetooth is disabled with packets unread, and the chip goes on.
    ChipBurst(6);
    Settle();
    CHECK(Owner.Hci.Events.Count == 6);
    ChildPower(FALSE);
    ChipBurst(6);
    Settle();
    CHECK(!Owner.Faulted && REG(2, R_INT_EN) == 3);
    CHECK(MtkStpFullTransmit(&TestPeer, MTK_CONN_RADIO_FM, Fm, sizeof(Fm), S.NowMs) == MtkStpOk);
    Settle();
    CHECK(MtkRadioRead(&S.Channels, &File, &Handle, Out, sizeof(Out), &Bytes) == MtkRadioOk &&
          Bytes == sizeof(Fm) && !memcmp(Out, Fm, Bytes));
    // Enabled again, the radio starts without any of the old packets.
    ChildPower(TRUE);
    CHECK(Owner.Child == Radio && !Owner.Hci.Events.Count);
    CHECK(Stop() == STATUS_SUCCESS && S.Quiesced == 1);
    Release();
}

static void LeaveWmtTail(void)
{
    CHECK(Owner.Negotiating && Owner.Mode.Stage == MtkWmtModeReadChipId);
    CHECK(REG(1, R_WPT) == 26U && REG(1, R_RPT) == 0 && (REG(1, R_INT_EN) & 1));
    S.OnDelay = NULL;
    S.DeferWmtTxBurst = FALSE;
    TxConsume(FALSE);
    CHECK(REG(1, R_RPT) == 24U && VffUsed(1) == 2U);
    CHECK(Asserted(1) && !(REG(1, R_INT_EN) & 1));
    REG(1, R_FLAG) = 0; // only the poll is left to flush the tail
    S.LogOn = 1;
    S.FlushClearUs = 1000U;
}

static void TestWmtTailWithInterruptMasked(void)
{
    Fresh();
    S.DeferWmtTxBurst = TRUE;
    S.OnDelay = LeaveWmtTail;
    CHECK(Prepare() == STATUS_SUCCESS && Start() == STATUS_SUCCESS);
    CHECK(S.Boots == 1 && S.WmtTailPending == 1 && S.WmtTailDrained == 1 && S.WmtReadies == 1);
    CHECK(FindLog(0, (TEST_WRITE){1, R_FLUSH, 1}) < FindLog(0, (TEST_WRITE){1, R_INT_EN, 1}));
    CHECK(Stop() == STATUS_SUCCESS && Halted());
    Release();
}

static void TestModeFailure(void)
{
    Fresh();
    S.SilentBoots = 10;
    CHECK(Prepare() == STATUS_SUCCESS);
    S.FlushClearUs = 2500;
    CHECK(Start() == STATUS_IO_TIMEOUT && S.Failed == 1 && !S.Listed);
    Recorded(MtkBtifStageMode, STATUS_IO_TIMEOUT, BtifModeDetail(&Owner));
    Faulted(10, MtkBtifStageMode, STATUS_IO_TIMEOUT);
    CHECK(Reg.Start.Detail >> 24 == MtkWmtModeReadChipId && Reg.Fault.Detail == Reg.Start.Detail);
    CHECK(Reg.WmtDiagPresent && Reg.WmtDiag.Version == MTK_BTIF_WMT_DIAG_VERSION &&
          Reg.WmtDiag.Size == sizeof(Reg.WmtDiag));
    CHECK(Reg.WmtDiag.CaptureStatus == STATUS_SUCCESS && Reg.WmtDiag.ModeStatus == (ULONG)STATUS_IO_TIMEOUT &&
          Reg.WmtDiag.ModeStage == MtkWmtModeReadChipId &&
          Reg.WmtDiag.ModeFailure == MtkWmtUncertain && Reg.WmtDiag.ModeReplyBytes == 0);
    CHECK(Reg.WmtDiag.ReadMask == MtkBtifWmtDiagAllReads && Reg.WmtDiag.Uptime100ns != 0 &&
          Reg.WmtDiag.WcnSession == 1);
    CHECK(S.WmtTailPending != 0 && S.WmtTailDrained == 1 && S.FlushClearUs == 0);
    CHECK((Reg.WmtDiag.BtifDmaEnable & 3) == 3 && Reg.WmtDiag.TxDmaEnable == 0 &&
          Reg.WmtDiag.RxDmaEnable == 1 && Reg.WmtDiag.RxWpt == Reg.WmtDiag.RxRpt &&
          Reg.WmtDiag.TxWpt == 26U && Reg.WmtDiag.TxRpt == 26U && Reg.WmtDiag.TxValid == 0 &&
          Reg.WmtDiag.TxValid + Reg.WmtDiag.TxLeft == VFF &&
          Reg.WmtDiag.RxValid + Reg.WmtDiag.RxLeft == VFF);
    CHECK(S.TxFrames == 10 && S.NowMs == 10 * MTK_WMT_MODE_TIMEOUT_MS && S.Boots == 10 && S.Resets == 9);
    CHECK(!S.Token && !Owner.ModeSession && S.Releases == 10 && !S.Quiesced && !S.WmtReadies &&
          Halted() && !Owner.Work.Signaled);
    for (unsigned Line = 1; Line <= 2; ++Line) CHECK(!Isr(Line));
    CHECK(Stop() == STATUS_SUCCESS && S.Releases == 10);
    Release();
    CHECK(S.EnablerDeletes == 1);

    // The MCU answers after a chip reset: the record keeps the try that failed.
    Fresh();
    S.SilentBoots = 1;
    CHECK(Prepare() == STATUS_SUCCESS && Start() == STATUS_SUCCESS && Owner.VendorReady && S.Boots == 2);
    Faulted(1, MtkBtifStageMode, STATUS_IO_TIMEOUT);
    Recorded(MtkBtifStageStarted, STATUS_SUCCESS, 1);
    CHECK(Reg.WmtDiagPresent && Reg.WmtDiag.ModeStage == MtkWmtModeReadChipId);
    CHECK(Stop() == STATUS_SUCCESS && S.Quiesced == 1);
    Release();

    // The 26-byte WMT request leaves a two-byte tail that never flushes.
    // Only real IRQ deliveries consume the stock repeat limit.
    Fresh();
    S.SilentBoots = 10;
    S.FlushStuck = 1;
    CHECK(Prepare() == STATUS_SUCCESS && Start() == STATUS_IO_TIMEOUT);
    CHECK(S.WmtTailPending == 1U + 512U && S.WmtTailDrained == 0 && S.Boots == 10 && Halted());
    CHECK(Stop() == STATUS_SUCCESS);
    Release();
    CHECK(S.EnablerDeletes == 1);

    Fresh();
    S.RejectMode = 1;
    CHECK(Prepare() == STATUS_SUCCESS && Start() == STATUS_DATA_ERROR);
    Recorded(MtkBtifStageMode, STATUS_DATA_ERROR, BtifModeDetail(&Owner));
    CHECK(Reg.Start.Detail >> 24 == MtkWmtModeSetFull && (Reg.Start.Detail & 0xffffU));
    CHECK(S.Boots == 10 && !Owner.ModeSession && !S.Quiesced && Halted() && S.Failed == 1);
    CHECK(Stop() == STATUS_SUCCESS);
    Release();

    /* Stock retries the A-die query once, and refuses startup after two failures. */
    for (unsigned Rejects = 1; Rejects <= 2; ++Rejects) {
        Fresh();
        S.AdieRejectCount = Rejects;
        CHECK(Prepare() == STATUS_SUCCESS && Start() == STATUS_SUCCESS);
        CHECK(S.AdieFrames == Rejects + 1 && S.Boots == Rejects && Reg.Faults == Rejects - 1 && Owner.RadioReady);
        if (Reg.Faults) CHECK(Reg.Fault.Stage == MtkBtifStageMode && Reg.Fault.Detail >> 24 == MtkWmtModeQueryAdie);
        CHECK(Stop() == STATUS_SUCCESS);
        Release();
    }

    // A step whose failure stock ignores is only recorded.
    Fresh();
    S.RejectStep = MtkWmtModeBtTssi;
    CHECK(Prepare() == STATUS_SUCCESS && Start() == STATUS_SUCCESS && S.Boots == 1);
    Recorded(MtkBtifStageStarted, STATUS_SUCCESS, 1U | 1U << MtkWmtModeBtTssi);
    CHECK(Stop() == STATUS_SUCCESS);
    Release();

    Fresh();
    S.RemoveDuringWait = 1;
    CHECK(Prepare() == STATUS_SUCCESS && Start() == STATUS_PENDING && S.Failed == 1 && !S.Listed);
    // The first WMT frame left through DMA in the first pass, before the wait.
    CHECK(S.TxFrames == 1 && S.Boots == 1 && !Owner.ModeSession && !S.Token && !S.Quiesced && S.Releases == 1);
    CHECK(Halted() && !Reg.Faults);
    for (unsigned Line = 1; Line <= 2; ++Line) CHECK(!Isr(Line));
    CHECK(Stop() == STATUS_SUCCESS);
    Recorded(MtkBtifStageMode, STATUS_REQUEST_ABORTED, WdfPowerDeviceD3);
    Release();
    CHECK(S.EnablerDeletes == 1);
}

static void TestWmtDmaSnapshotReadOnly(void)
{
    BTIF_SAMPLE Sample = { .Owner = &Owner, .Status = STATUS_IO_TIMEOUT };
    const MTK_BTIF_WMT_DIAG *Diag = &Sample.Diag;
    Fresh();
    CHECK(Prepare() == STATUS_SUCCESS && Start() == STATUS_SUCCESS && Owner.Dma.Live);
    Owner.Mode.Stage = MtkWmtModeReadChipId;
    Owner.Mode.Failure = MtkWmtUncertain;
    Owner.Mode.ReplyBytes = 0;
    unsigned Reads = S.Reads, Writes = S.Writes;
    BOOLEAN Live = Owner.Dma.Live, Running = Owner.Dma.Running, Faulted = Owner.Dma.Faulted;
    WdfWaitLockAcquire(Owner.Lock, NULL);
    CHECK(Owner.Conn.Access(Owner.Conn.Header.Context, Owner.Token, BtifSampleDma,
                            &Sample) == STATUS_SUCCESS && !Sample.AssertBytes);
    WdfWaitLockRelease(Owner.Lock);
    CHECK(S.Reads == Reads + 14 && S.Writes == Writes && Owner.Dma.Live == Live &&
          Owner.Dma.Running == Running && Owner.Dma.Faulted == Faulted);
    CHECK(Diag->CaptureStatus == STATUS_SUCCESS);
    CHECK(Diag->Version == MTK_BTIF_WMT_DIAG_VERSION && Diag->Size == sizeof(*Diag) &&
          Diag->ModeStatus == (ULONG)STATUS_IO_TIMEOUT && Diag->ModeStage == MtkWmtModeReadChipId &&
          Diag->ModeFailure == MtkWmtUncertain && Diag->ModeReplyBytes == 0 &&
          Diag->ReadMask == MtkBtifWmtDiagAllReads);

    ULONG SavedEnable = REG(1, R_INT_EN);
    REG(1, R_INT_EN) = MAXULONG;
    Reads = S.Reads;
    Writes = S.Writes;
    WdfWaitLockAcquire(Owner.Lock, NULL);
    CHECK(Owner.Conn.Access(Owner.Conn.Header.Context, Owner.Token, BtifSampleDma,
                            &Sample) == STATUS_SUCCESS && !Sample.AssertBytes);
    WdfWaitLockRelease(Owner.Lock);
    CHECK(S.Reads == Reads + 14 && S.Writes == Writes &&
          Diag->CaptureStatus == (ULONG)STATUS_IO_DEVICE_ERROR &&
          !(Diag->ReadMask & MtkBtifWmtDiagTxInterruptEnable) &&
          Diag->TxInterruptEnable == MAXULONG && !Owner.Dma.Faulted);
    REG(1, R_INT_EN) = SavedEnable;
    CHECK(Stop() == STATUS_SUCCESS);
    Release();
}

static void TestRemoval(void)
{
    for (unsigned Case = 0; Case < 3; ++Case) {
        Fresh();
        CHECK(Prepare() == STATUS_SUCCESS && Start() == STATUS_SUCCESS);
        Settle();
        unsigned Access = S.Access, Direct = S.DirectWrites;
        if (Case == 0) {
            S.Lost = 1;
            TargetConfig.EvtIoTargetRemoveComplete(TARGET);
            CHECK(S.Failed == 1 && S.Closes == 1 && !Interrupt());
            CHECK(!REG(2, R_INT_EN) && S.DirectWrites > Direct);
            CHECK(Stop() == STATUS_SUCCESS);
        } else if (Case == 1) {
            Callbacks.EvtDeviceSurpriseRemoval(DEVICE);
            CHECK(!Interrupt() && Stop() == STATUS_SUCCESS);
        } else {
            ChildPower(FALSE);
            Access = S.Access;
        }
        // Case 2 exercises ReleaseHardware even if D0Exit was bypassed.
        Release();
        // Removal never runs the FIFO stop and never uses the withdrawn CONN
        // path. The lease-held direct window masks the live sources and halts
        // both channels before the VFF memory is freed.
        CHECK(S.Access == Access && S.Regs[0][1] == 1 && Halted());
        CHECK(S.Unmaps == 3 && S.Releases == 1 && !S.Quiesced && S.Deletes == 1 && S.EnablerDeletes == 1);
    }
}

/* A lost session (wmt_lib_cmb_rst): the radio leaves its bus, the chip is reset
 * and the stack gets a new radio, which it initializes from the start. */
static void TestRecovery(void)
{
    UCHAR Output[EVENT_READ_BYTES];
    // The header that announces the text of a firmware assert (STP task 5).
    static const UCHAR Assert[] = {0x80,0x50,1,0xd1};
    for (unsigned Case = 0; Case < 2; ++Case) {
        ULONG Written = 0;
        StartRunning();
        const TEST_CHILD *Old = Radio;
        HostRead(REQUEST(701), HciPacketEvent, Output, sizeof(Output));
        if (Case) {
            // WCN0 asks for the reset of a link that still works. It holds its lock.
            const unsigned Access = S.Access;
            S.Reset(S.ResetContext);
            CHECK(!Owner.Faulted && Owner.ResetRequested == BTIF_RESET_CONN && Owner.Work.Signaled && S.Access == Access);
        } else {
            ReceiveBytes(Assert, sizeof(Assert));
            CHECK(Interrupt() && Owner.Faulted && Owner.Work.Signaled);
            // A lost session fails no request. The stack cancels it with the radio.
            WriteCommand(REQUEST(703), &Written);
            CHECK(!Written && !S.DataFrames && Radio->Queues[WriteQueue].Count == 1);
        }
        // The interrupts stay connected while the new session negotiates.
        CHECK(RunWork() && !Owner.Work.Signaled && !S.Failed && S.Boots == 2 && S.Resets == 1 && S.WmtReadies == 2);
        Faulted(1, MtkBtifStageStarted, Case ? STATUS_DEVICE_RESET_REQUIRED : STATUS_DATA_ERROR);
        CHECK(Reg.Fault.Detail == (Case ? BTIF_RESET_CONN : 0xd1015080U));
        Recorded(MtkBtifStageStarted, STATUS_SUCCESS, 1);
        CHECK(!S.Completions && S.ChildDrops == 1 && S.ChildAdds == 2 && !Owner.ResetRequested && Owner.VendorReady);
        Enumerate();
        CHECK(Radio && Radio != Old && Owner.Child == Radio && S.Canceled == (Case ? 1 : 2));
        Settle();
        WriteCommand(REQUEST(704), &Written);
        CHECK(Written == 3 && S.DataFrames == 1);
        AckLink();
        CHECK(Stop() == STATUS_SUCCESS && S.Quiesced == 1);
        Release();
    }

    // The MCU stays dead: the stock number of resets, then the device fails.
    // The record keeps the start of the series, not only its end.
    StartRunning();
    S.SilentBoots = 100;
    ReceiveBytes(Assert, sizeof(Assert));
    CHECK(Interrupt());
    CHECK(RunWork() && S.Failed == 1 && S.Resets == 10 && !S.Token && !Owner.Online && !S.Listed && !Owner.Child);
    Recorded(MtkBtifStageMode, STATUS_IO_TIMEOUT, BtifModeDetail(&Owner));
    Faulted(11, MtkBtifStageStarted, STATUS_DATA_ERROR);
    CHECK(Reg.WmtDiagPresent && Reg.WmtDiag.WcnSession == 1);
    Enumerate();
    CHECK(!Radio && !Owner.Work.Signaled);
    // The next start of the device counts and records from the beginning.
    S.SilentBoots = 1;
    Reenable();
    Faulted(1, MtkBtifStageMode, STATUS_IO_TIMEOUT);
    CHECK(Stop() == STATUS_SUCCESS && S.Quiesced == 1);
    Release();

    // WCN0 goes away during the recovery: its removal fails the device.
    StartRunning();
    ReceiveBytes(Assert, sizeof(Assert));
    CHECK(Interrupt());
    S.RemoveDuringWait = 1;
    CHECK(RunWork() && S.Failed == 1 && S.Boots == 2 && !S.Token && !S.Listed);
    Faulted(1, MtkBtifStageStarted, STATUS_DATA_ERROR);
    CHECK(Stop() == STATUS_SUCCESS);
    Recorded(MtkBtifStageMode, STATUS_REQUEST_ABORTED, WdfPowerDeviceD3);
    Release();
}

/* Bytes of the assert text are on record, and nothing else. */
static BOOLEAN AssertRecorded(ULONG Bytes)
{
    for (ULONG Index = 0; Index < Reg.AssertBytes; ++Index)
        if (Reg.Assert[Index] != AssertByte(Index)) return FALSE;
    return Reg.AssertBytes == Bytes;
}

static void TestAssertText(void)
{
    // Length of the text, bytes sent, bytes recorded.
    static const unsigned Texts[][3] = {{90, 130, 90}, {600, 640, 600}, {600, 500, 500}, {600, 0, 0}};
    for (unsigned Index = 0; Index < RTL_NUMBER_OF(Texts); ++Index) {
        StartRunning();
        CHECK(S.RxHead == S.RxTail);
        S.RxHead = S.RxTail = 0;
        // It begins in the middle of a pass, behind Bluetooth events.
        ChipBurst(12);
        ChipAssert(Texts[Index][0], Texts[Index][1]);
        CHECK(Interrupt() && Owner.Faulted && Owner.Hci.Events.Count == 12);
        CHECK(RunWork() && !S.Failed && S.Boots == 2);
        Faulted(1, MtkBtifStageStarted, STATUS_DATA_ERROR);
        CHECK((Reg.Fault.Detail & 0x7000) == 0x5000 && AssertRecorded(Texts[Index][2]));
        // A later failure of another kind takes the text off the record.
        Enumerate();
        Settle();
        S.Reset(S.ResetContext);
        CHECK(RunWork() && !S.Failed && S.Boots == 3);
        Faulted(2, MtkBtifStageStarted, STATUS_DEVICE_RESET_REQUIRED);
        CHECK(!Reg.AssertBytes);
        CHECK(Stop() == STATUS_SUCCESS);
        Release();
    }

    // A link that falls silent within a Bluetooth packet: no byte of it.
    ULONG Written = 0;
    StartRunning();
    WriteCommand(REQUEST(705), &Written);
    CHECK(Written == 3);
    const UCHAR Half[] = {0x87, 0, 200, 0x4f, HciPacketAclData, 1, 2, 3};
    ReceiveBytes(Half, sizeof(Half));
    CHECK(Interrupt() && Owner.Mode.Link.HeaderUsed == 4 && Owner.Mode.Link.BodyUsed == 4);
    for (unsigned Retry = 0; Retry < MTK_STP_FULL_RETRIES + 1U; ++Retry) FireAckTimer();
    CHECK(Owner.Faulted && RunWork());
    Faulted(1, MtkBtifStageStarted, STATUS_IO_TIMEOUT);
    CHECK(Reg.Fault.Detail == 0x4fc80087U && !Reg.AssertBytes);
    Enumerate();
    CHECK(Stop() == STATUS_SUCCESS);
    Release();

    // Asserts before and after the WMT start switches to full mode.
    for (unsigned Full = 0; Full < 2; ++Full) {
        Fresh();
        S.AssertBoots = 1;
        S.AssertStep = Full ? MtkWmtModeQueryAdie : MtkWmtModeReadChipId;
        CHECK(Prepare() == STATUS_SUCCESS && Start() == STATUS_SUCCESS && Owner.VendorReady && S.Boots == 2);
        Faulted(1, MtkBtifStageMode, STATUS_DATA_ERROR);
        CHECK(Reg.Fault.Detail >> 24 == S.AssertStep && AssertRecorded(300));
        CHECK(Stop() == STATUS_SUCCESS && S.Quiesced == 1);
        Release();
    }

    // The next start of the device fails before there is a session: no old text.
    Fresh();
    S.AssertBoots = 10;
    CHECK(Prepare() == STATUS_SUCCESS && Start() == STATUS_DATA_ERROR && S.Failed == 1 && AssertRecorded(300));
    S.ArmRxEnable = 1;
    S.ResetStuck = S.HardStuck = DMA_BIT(2);
    Reenable();
    Faulted(1, MtkBtifStageFifo, STATUS_IO_TIMEOUT);
    CHECK(!Reg.AssertBytes);
    CHECK(Stop() == STATUS_SUCCESS && S.Quiesced == 1);
    Release();
}

/* The wait of the radio's D0 entry ends while an interrupt has queued an event
 * of the vendor script. */
static void EnterWhileConfiguring(void)
{
    if (Owner.Stage != MtkBtifStageVendor || !Owner.Hci.Events.Count) return;
    const ULONGLONG Now = S.NowMs;
    const unsigned StartLock = S.StartLock; // the worker holds it, not this thread
    S.OnDelay = NULL;
    S.StartLock = 0;
    S.WorkHeld = TRUE;
    ChildPower(TRUE);
    S.WorkHeld = FALSE;
    S.StartLock = StartLock;
    S.NowMs = Now;
}

/* bthport resets a radio that stops answering, and expects it to leave. */
static void TestHostReset(void)
{
    UCHAR Output[EVENT_READ_BYTES];
    StartRunning();
    TEST_CHILD *Old = Radio;
    HostRead(REQUEST(710), HciPacketEvent, Output, sizeof(Output));
    CHECK(HostReset(Old, FunctionLevelDeviceReset) == STATUS_NOT_SUPPORTED && S.Listed && !Owner.Work.Signaled);
    CHECK(HostReset(Old, PlatformLevelDeviceReset) == STATUS_SUCCESS);
    CHECK(!S.Listed && !Owner.Child && Owner.Work.Signaled && Owner.ResetRequested == BTIF_RESET_HOST && !S.Resets);
    CHECK(RunWork() && S.Resets == 1 && S.Boots == 2 && S.ChildDrops == 1 && S.ChildAdds == 2);
    Faulted(1, MtkBtifStageStarted, STATUS_DEVICE_RESET_REQUIRED);
    CHECK(Reg.Fault.Detail == BTIF_RESET_HOST);
    Enumerate();
    CHECK(Radio && Radio != Old && S.Canceled == 1);
    // A late call for the radio that went changes nothing.
    CHECK(HostReset(Old, PlatformLevelDeviceReset) == STATUS_SUCCESS && S.Listed && !Owner.Work.Signaled &&
          Owner.Child == Radio && !Owner.ResetRequested);
    Settle();
    CHECK(Stop() == STATUS_SUCCESS && S.Quiesced == 1);
    Release();

    StartRunning();
    Old = Radio;
    ChildPower(FALSE);
    CHECK(Owner.Settled.Signaled && !Owner.Child);
    // WMT can be online for WLAN even when the Bluetooth vendor script failed.
    Owner.VendorReady = FALSE;
    CHECK(BtifChildD0Entry(Old, WdfPowerDeviceD3) == STATUS_DEVICE_NOT_READY &&
          !Owner.Child && !Owner.ChildLate);
    Owner.VendorReady = TRUE;
    CHECK(Stop() == STATUS_SUCCESS);
    Release();

    // After a resume the bring-up outlasts the wait of the child, before it runs
    // or while it configures the radio. That radio stays failed; the end of the
    // bring-up enumerates a new one, which works.
    for (unsigned During = 0; During < 2; ++During) {
        ULONG Written = 0;
        StartRunning();
        CHECK(Stop() == STATUS_SUCCESS && S.Quiesced == 1);
        Old = Radio;
        const ULONGLONG Now = S.NowMs;
        S.WorkHeld = TRUE;
        CHECK(StartOwner() == STATUS_SUCCESS && S.NowMs == Now + 18500U && !Old->InD0 && !Owner.Child);
        // The stack resets a radio that already went: nothing changes.
        CHECK(HostReset(Old, PlatformLevelDeviceReset) == STATUS_SUCCESS && !Owner.ResetRequested);
        S.WorkHeld = FALSE;
        if (During) S.OnDelay = EnterWhileConfiguring;
        CHECK(RunWork() && !S.OnDelay && Owner.Online && Owner.VendorReady && !Owner.Child);
        CHECK(S.ChildDrops == 1 && S.ChildAdds == 2 && S.Boots == 1 && !Reg.Faults);
        Enumerate();
        CHECK(Radio && Radio != Old && Owner.Child == Radio);
        Settle();
        WriteCommand(REQUEST(711), &Written);
        CHECK(Written == 3 && S.Completions == 1);
        AckLink();
        CHECK(Stop() == STATUS_SUCCESS && S.Quiesced == 2);
        // The next resume is in time and keeps the radio.
        CHECK(Start() == STATUS_SUCCESS && S.ChildDrops == 1 && S.ChildAdds == 2 && Radio->InD0);
        Settle();
        CHECK(Stop() == STATUS_SUCCESS && S.Quiesced == 3);
        Release();
    }
}

/* PnP cannot create the child: WMT stays up for the other radios. */
static void TestChildFailure(void)
{
    for (unsigned Case = 0; Case < 2; ++Case) {
        Fresh();
        *(Case ? &S.ChildListStatus : &S.ChildCreateStatus) = STATUS_INSUFFICIENT_RESOURCES;
        CHECK(Prepare() == STATUS_SUCCESS && Start() == STATUS_SUCCESS && !Radio && Owner.Online && !S.Failed);
        Recorded(MtkBtifStageChild, STATUS_INSUFFICIENT_RESOURCES, 0);
        Settle();
        CHECK(Stop() == STATUS_SUCCESS && S.Quiesced == 1);
        Release();
    }
}

/* D0 exit on another thread: it tells the bring-up to end and waits for it. */
static unsigned StopAfter;
static void StopDuringStart(void)
{
    if (!StopAfter || --StopAfter) return;
    WdfWaitLockAcquire(LOCK, NULL);
    Owner.Stopped = TRUE;
    WdfWaitLockRelease(LOCK);
}

static void TestAbortedStart(void)
{
    unsigned Aborted = 0;
    for (unsigned Delay = 1;; ++Delay) {
        Fresh();
        CHECK(Prepare() == STATUS_SUCCESS);
        StopAfter = Delay;
        S.OnDelay = StopDuringStart;
        CHECK(StartOwner() == STATUS_SUCCESS);
        S.OnDelay = NULL;
        if (StopAfter) break; // the bring-up needed fewer polls
        ++Aborted;
        // Ended early, not failed: nothing is counted and no try follows.
        CHECK(!S.Listed && !Owner.Online && !Reg.Faults && !S.Failed && S.Acquires == 1 && Owner.Settled.Signaled);
        CHECK(Stop() == STATUS_SUCCESS && !S.Token && Halted());
        CHECK(Reg.Start.Status == (ULONG)STATUS_REQUEST_ABORTED && Reg.Start.Detail == WdfPowerDeviceD3);
        const unsigned Kept = S.Quiesced;
        CHECK(Start() == STATUS_SUCCESS && Radio && !Reg.Faults && S.Boots == 2 - Kept);
        CHECK(Stop() == STATUS_SUCCESS && S.Quiesced == Kept + 1);
        Release();
    }
    StopAfter = 0;
    CHECK(Aborted > RTL_NUMBER_OF(PowerOn));
    Enumerate();
    CHECK(Stop() == STATUS_SUCCESS);
    Release();
}

static void StartStop(void)
{
    CHECK(Prepare() == STATUS_SUCCESS && Start() == STATUS_SUCCESS && Owner.RadioReady);
    CHECK(Stop() == STATUS_SUCCESS);
    Release();
}

static void TestStartRecord(void)
{
    // The stage is on record before its first hardware or WCN0 step.
    static const ULONG FullStart[] = {
        MtkBtifStageResources, MtkBtifStageProvider, MtkBtifStageInterrupts, MtkBtifStageDma,
        MtkBtifStageLease, MtkBtifStageFifo, MtkBtifStageMode, MtkBtifStageRadio, MtkBtifStageVendor
    };
    Fresh();
    Track = TRUE;
    SeenCount = 0;
    CHECK(Prepare() == STATUS_SUCCESS && !Reg.Flushes && Start() == STATUS_SUCCESS);
    Track = FALSE;
    CHECK(SeenCount >= RTL_NUMBER_OF(FullStart) && !memcmp(Seen, FullStart, sizeof(FullStart)));
    CHECK(SeenCount == RTL_NUMBER_OF(FullStart) || (SeenCount == RTL_NUMBER_OF(FullStart) + 1 && !Seen[SeenCount - 1]));
    Recorded(MtkBtifStageStarted, STATUS_SUCCESS, 1);
    CHECK(!Reg.Interrupted && !Reg.Faults);
    // One flush for each device start, with the first bring-up on record.
    CHECK(Reg.Flushes == 1 && Reg.Durable.Stage == MtkBtifStageLease && Reg.Durable.Status == (ULONG)STATUS_PENDING);
    // Leaving D0 after a completed start writes nothing.
    unsigned Writes = Reg.Writes;
    CHECK(Stop() == STATUS_SUCCESS && Reg.Writes == Writes);
    CHECK(Start() == STATUS_SUCCESS && Stop() == STATUS_SUCCESS && Reg.Flushes == 1);
    Release();
    S.Maps = S.Unmaps = S.Interrupts = 0;
    StartStop();
    CHECK(Reg.Flushes == 2);

    // KMDF could not connect the interrupts: D0Exit closes the record.
    Fresh();
    CHECK(Prepare() == STATUS_SUCCESS && BtifD0Entry(DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
    CHECK(Owner.Starting && OpenStage() == MtkBtifStageConnect);
    CHECK(BtifD0Exit(DEVICE, WdfPowerDeviceD3Final) == STATUS_SUCCESS && !Owner.Work.Signaled && !S.Acquires);
    Recorded(MtkBtifStageConnect, STATUS_REQUEST_ABORTED, WdfPowerDeviceD3Final);
    Release();

    // A hang or bugcheck in any stage is reported by the next start, which
    // runs normally. The start after that reports nothing.
    for (ULONG Stage = MtkBtifStageResources; Stage <= MtkBtifStageVendor; ++Stage) {
        if (Stage == MtkBtifStageSession) continue; /* part of the Fifo step */
        Fresh();
        CrashAt = Stage;
        StartStop();
        CHECK(Crashed);
        CrashAt = 0;
        Crashed = FALSE;
        Fresh();
        Reg.Start = CrashImage;
        Reg.Writes = 1;
        StartStop();
        CHECK(Reg.Interrupted == Stage);
        Recorded(MtkBtifStageStarted, STATUS_SUCCESS, 1);
        S.Maps = S.Unmaps = S.Interrupts = 0;
        CHECK(Prepare() == STATUS_SUCCESS && !Reg.Interrupted);
        Release();
    }

    // Registry failures never block a start.
    Fresh();
    KeyFail = TRUE;
    S.VendorAdie = 0x6635U;
    CHECK(Prepare() == STATUS_SUCCESS && Start() == STATUS_SUCCESS && Owner.Online && !Reg.Opens);
    CHECK(Stop() == STATUS_SUCCESS);
    Release();
    Fresh();
    SetFail = TRUE;
    StartStop();
    CHECK(!Reg.Writes && Reg.Opens && Reg.Opens == Reg.Closes);
    SetFail = FALSE;
    // Above PASSIVE_LEVEL the registry is never opened.
    unsigned Opens = Reg.Opens;
    TestIrql = 2;
    BtifRecordStart(DEVICE, MtkBtifStageLease, STATUS_IO_TIMEOUT, 0);
    BtifRecordFault(DEVICE, MtkBtifStageLease, STATUS_IO_TIMEOUT, 0);
    TestIrql = 0;
    CHECK(Reg.Opens == Opens);
}

int main(void)
{
    Fresh();
    S.DriverStatus = STATUS_INSUFFICIENT_RESOURCES;
    CHECK(DriverEntry(NULL, NULL) == S.DriverStatus && DriverConfig.EvtDriverDeviceAdd == BtifDeviceAdd);
    S.DriverStatus = STATUS_SUCCESS;
    CHECK(DriverEntry(NULL, NULL) == STATUS_SUCCESS);
    S.CreateStatus = STATUS_INSUFFICIENT_RESOURCES;
    CHECK(BtifDeviceAdd(NULL, (void *)1) == S.CreateStatus && !S.Maps);
    CHECK(Callbacks.EvtDevicePrepareHardware == BtifPrepare && Callbacks.EvtDeviceReleaseHardware == BtifRelease);
    CHECK(Callbacks.EvtDeviceD0Entry == BtifD0Entry && Callbacks.EvtDeviceD0Exit == BtifD0Exit);
    CHECK(Callbacks.EvtDeviceD0EntryPostInterruptsEnabled == BtifD0EntryPostInterruptsEnabled);
    TestResources();
    TestProviderFailures();
    TestDmaResources();
    TestThreads();
    TestInterrupt();
    TestHciRequests();
    TestHciOrder();
    TestNoReader();
    TestFaults();
    TestDmaTx();
    TestDmaChannels();
    TestDmaRepeats();
    TestQuietPeer();
    TestSharedWakeTimer();
    TestVendorStart();
    TestFactoryAddress();
    TestThermal();
    TestSharedRadio();
    TestFullQueue();
    TestWmtTailWithInterruptMasked();
    TestWmtDmaSnapshotReadOnly();
    TestModeFailure();
    TestRemoval();
    TestRecovery();
    TestAssertText();
    TestHostReset();
    TestChildFailure();
    TestAbortedStart();
    TestStartRecord();
    printf("BTIF owner: %u checks passed (PnP, WCN0 access, WMT mode/radio gate and temperature, APDMA TX/RX IRQs, HCI requests, teardown, chip reset, radio enumeration and start record)\n", Checks);
    return 0;
}
