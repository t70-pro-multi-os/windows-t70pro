// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "../Driver.c"



#define CHECK(X) do { ++Checks; if (!(X)) { fprintf(stderr, "%d: %s\n", __LINE__, #X); abort(); } } while (0)
#define DEVICE ((WDFDEVICE)(uintptr_t)1)
#define LOCK ((WDFWAITLOCK)(uintptr_t)2)
#define TARGET ((WDFIOTARGET)(uintptr_t)3)
#define IRQ ((WDFINTERRUPT)(uintptr_t)4)
#define PROVIDER ((PDEVICE_OBJECT)(uintptr_t)5)
#define PDO ((PDEVICE_OBJECT)(uintptr_t)6)
#define CHILD ((WDFDEVICE)(uintptr_t)7)
#define PDO_INIT ((PWDFDEVICE_INIT)(uintptr_t)8)
#define PARENT_QUEUE ((WDFQUEUE)(uintptr_t)9)
#define CHILD_QUEUE ((WDFQUEUE)(uintptr_t)10)
#define IRQ_TX ((WDFINTERRUPT)(uintptr_t)15)
#define IRQ_RX ((WDFINTERRUPT)(uintptr_t)16)
#define ENABLER ((WDFDMAENABLER)(uintptr_t)17)
#define BUFFER0 ((WDFCOMMONBUFFER)(uintptr_t)18)
#define BUFFER1 ((WDFCOMMONBUFFER)(uintptr_t)19)
#define TIMER ((WDFTIMER)(uintptr_t)20)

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

typedef struct {
    WDFREQUEST Request;
    PVOID Input, Output;
    size_t InputBytes, OutputBytes;
} TEST_REQUEST_BUFFERS;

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
static MTK_STP_FULL_LINK TestPeer;
static BOOLEAN TestPeerStarted;
static struct { ULONG Count; CM_PARTIAL_RESOURCE_DESCRIPTOR R[6]; } Lists[2];
static TEST_REQUEST_BUFFERS RequestBuffers[8];
static const WDFINTERRUPT Irqs[3] = {IRQ, IRQ_TX, IRQ_RX};
static UCHAR Vff[2][VFF] __attribute__((aligned(16)));
static struct {
    unsigned Maps, Unmaps, FailMap, NullIndex, Reads, Writes, Barriers;
    unsigned Ref, PdoRef, Opens, Closes, Deletes, Interrupts, Work, Failed, Relations;
    unsigned Acquires, Access, Releases, Quiesced, Lock, Guard, BarrierPending;
    unsigned Paths, BadInterface, RemoveDuringQuery, Lost, RejectStartWrite;
    unsigned TxUsed, TxFrames, AckNext, Acks;
    unsigned Silent, RejectMode, DelayAck, RemoveDuringWait, RadioSilent;
    unsigned PdoAllocations, PdoIds, QueueCreates, ChildAdds, ForwardRequests, Completions, DeviceInitFrees;
    unsigned CancelMarks, CancelUnmarks, Direct, DirectWrites;
    unsigned DataFrames, RadioFrames, ChipFrames, AdieFrames, AdieRejectCount, DataChannel, DataPayloadBytes;
    unsigned WorkLine[3], IrqFailAt;
    unsigned Alignment, Enablers, EnablerDeletes, Buffers, BufferFail;
    unsigned ResetStuck, HardStuck, StopStuck, FlushStuck, FlushClearUs, ArmRxEnable, TxHold;
    unsigned StallUs, HoldStallUs, MaxHoldStallUs, TxDmaBytes, Flushes;
    unsigned WmtTailPending, WmtTailDrained;
    unsigned LogOn, LogCount;
    TEST_WRITE Log[512];
    size_t BufferLength;
    ULONGLONG La[2];
    WDFREQUEST PendingRequests[3];
    NTSTATUS CompletionStatuses[32];
    ULONG_PTR CompletionInfo[32];
    NTSTATUS CreateStatus, ChildCreateStatus, DriverStatus, AcquireStatus, IrqStatus, EnablerStatus;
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
    BOOLEAN VendorCommandStatus;
    MTK_BT_VENDOR_DIAG VendorDiag;
    BOOLEAN BdStored;
    UCHAR BdAddress[MTK_BT_ADDRESS_BYTES];
} S;
static WDF_PNPPOWER_EVENT_CALLBACKS Callbacks;
static WDF_DRIVER_CONFIG DriverConfig;

/* The device's Device Parameters key. Durable* is what a reset keeps: the
 * state at the last flush. Fresh() starts a new device with an empty key. */
typedef struct {
    BOOLEAN Present, DurablePresent;
    ULONG Marker, DurableMarker, Type, Length;
    BOOLEAN Recorded;
    ULONG Record[3], StartCleanupStatus;
    BOOLEAN WmtDiagPresent;
    MTK_BTIF_WMT_DIAG WmtDiag;
    unsigned Writes, Flushes, Opens, Closes;
} KEY_STATE;
static KEY_STATE Reg;
static BOOLEAN KeyFail, SetFail;
static UCHAR TestIrql;
/* Simulated reset: the durable key when the marker first reaches CrashAt. */
static ULONG CrashAt;
static BOOLEAN Crashed;
static KEY_STATE CrashImage;
/* Distinct durable markers seen by hardware and WCN0 steps while Track is set. */
static BOOLEAN Track;
static ULONG Seen[32];
static unsigned SeenCount;
#define KEY ((HANDLE)(uintptr_t)0xe1)

static ULONG Durable(void) { return Reg.DurablePresent ? Reg.DurableMarker : 0; }

static void Observe(void)
{
    if (Track && (!SeenCount || Seen[SeenCount - 1] != Durable())) {
        CHECK(SeenCount < RTL_NUMBER_OF(Seen));
        Seen[SeenCount++] = Durable();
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
                Request, Input, Output, InputBytes, OutputBytes
            };
            return;
        }
    }
    abort();
}


PVOID TestWdfContext(WDFOBJECT Device)
{
    CHECK(Device == DEVICE);
    return &Owner;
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
// touch hardware: the controller IER and DMA_EN, and each channel's IER,
// interrupt flag, EN and STOP registers.
static int DirectAllowed(unsigned Region, uintptr_t Offset)
{
    return Region == 0 ? Offset == 4 || Offset == 0x4c :
           Offset == R_INT_EN || Offset == R_FLAG || Offset == R_EN || Offset == R_STOP;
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

// APDMA TX: the channel moves 8-byte bursts from the VFF to BTIF; a tail of
// fewer than eight bytes waits for FLUSH. The threshold flag (LEFT >= VFF - 7)
// is raised whenever at most seven bytes remain.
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
    if (VffUsed(1) <= 7) REG(1, R_FLAG) |= 1;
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
        if (S.RejectStartWrite && Offset == 0x6c) {
            S.RejectStartWrite--;
        } else {
            S.Regs[0][Offset / 4] = Value;
        }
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
    case R_EN:
        if (Value & 1) (void)VffFor(Region);
        *Target = Value;
        break;
    case R_RST:
        CHECK(!(Value & ~3U));
        if (((Value & 1) && !(S.ResetStuck & Bit)) || ((Value & 2) && !(S.HardStuck & Bit))) {
            REG(Region, R_EN) = 0;
        }
        *Target = 0;
        break;
    case R_STOP:
        if (Value & 1) {
            if (S.StopStuck & Bit) {
                *Target = 1;
            } else {
                *Target = 0;
                REG(Region, R_EN) = 0;
            }
        } else {
            *Target = Value;
        }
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
        if (Region == 1) TxConsume(FALSE);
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

// The BTIF peer sees the bytes the TX channel moves out of the VFF.
static void PeerByte(UCHAR Value)
{
    static const struct {
        UCHAR Command[26], Reply[22];
        unsigned CommandLength, ReplyLength;
    } Exchange[] = {
        {{0x80,0x40,20,0,1,8,16,0,2,1,0,1,8,0,0,0x80,0,0,0,0,0xff,0xff,0,0,0,0},
         {0x80,0x40,16,0,2,8,4,0,0,0,0,1,8,0,0,0x80,0x89,0x67,0,0,0,0}, 26, 22},
        {{0x80,0x40,20,0,1,8,16,0,2,1,0,1,0,0,0,0x80,0,0,0,0,0xff,0xff,0,0,0,0},
         {0x80,0x40,16,0,2,8,4,0,0,0,0,1,0,0,0,0x80,0,0x8a,0,0,0,0}, 26, 22},
        {{0x80,0x40,20,0,1,8,16,0,2,1,0,1,4,0,0,0x80,0,0,0,0,0xff,0xff,0,0,0,0},
         {0x80,0x40,16,0,2,8,4,0,0,0,0,1,4,0,0,0x80,0x34,0x12,0,0,0,0}, 26, 22},
        {{0x80,0x40,5,0,1,4,1,0,4,0,0},
         {0x80,0x40,10,0,2,4,6,0,0,4,0x11,0,0,0,0,0}, 11, 16},
        {{0x80,0x40,9,0,1,4,5,0,3,0xdb,0x0e,0x68,1,0,0},
         {0x80,0x40,6,0,2,4,2,0,0,3,0,0}, 15, 12},
        {{0x87,0x40,5,0xcc,1,4,1,0,4,0x6c,0xf3},
         {0x80,0x40,10,0xca,2,4,6,0,0,4,0xdb,0x0e,0x68,1,0x57,0xc7}, 11, 16}
    };
    CHECK(S.TxUsed < sizeof(S.Tx));
    S.Tx[S.TxUsed++] = Value;

    unsigned Step = S.TxFrames;
    if (Step < RTL_NUMBER_OF(Exchange)) {
        if (S.TxUsed < Exchange[Step].CommandLength) {
            return;
        }
        if (memcmp(S.Tx, Exchange[Step].Command, S.TxUsed)) {
            fprintf(stderr, "WMT mismatch step=%u used=%u expected=%u bytes=", Step,
                    S.TxUsed, Exchange[Step].CommandLength);
            for (unsigned I = 0; I < S.TxUsed; ++I) fprintf(stderr, "%02x", S.Tx[I]);
            fprintf(stderr, "\n");
            abort();
        }
        if (Step == 5) {
            CHECK(S.NowMs >= MTK_WMT_MODE_SETTLE_MS);
        }
        if (!S.Silent) {
            UCHAR Reply[sizeof(Exchange[Step].Reply)];
            memcpy(Reply, Exchange[Step].Reply, sizeof(Reply));
            if (Step == 4 && S.RejectMode) {
                Reply[8] = 1;
            }
            if (Step == 5 && S.DelayAck) {
                Reply[0] = 0x87;
                Reply[3] = 0xd1;
                S.AckAt = S.NowMs + 25;
            }
            ReceiveBytes(Reply, Exchange[Step].ReplyLength);
        }
        ++S.TxFrames;
        S.TxUsed = 0;
    } else if (S.TxUsed >= 4 && (S.Tx[0] & 0xf8U) == 0x80U && S.Tx[1] == 0 && S.Tx[2] == 0 &&
               S.Tx[3] == S.Tx[0]) {
        // A full-mode link ACK: no payload, sequence bits clear.
        CHECK(S.TxUsed == 4);
        S.AckNext = (S.Tx[0] + 1U) & 7U;
        if (TestPeerStarted) {
            MTK_STP_FRAME Ack;
            unsigned Consumed;
            CHECK(MtkStpFullReceive(&TestPeer, S.Tx, S.TxUsed, &Consumed, &Ack) == MtkStpNeedMore);
        }
        ++S.Acks;
        ++S.TxFrames;
        S.TxUsed = 0;
    } else {
        unsigned Prefix = S.TxUsed >= 4 && S.Tx[0] == 0x7f && S.Tx[1] == 0x7f &&
                          S.Tx[2] == 0x7f && S.Tx[3] == 0x7f ? 4U : 0U;
        if (S.TxUsed < Prefix + 4U) return;
        unsigned Header = Prefix;
        unsigned Payload = ((unsigned)(S.Tx[Header + 1U] & 15U) << 8) |
                           S.Tx[Header + 2U];
        unsigned FrameBytes = Prefix + Payload + 6U;
        if (S.TxUsed < FrameBytes) return;
        CHECK(S.TxUsed == FrameBytes && (S.Tx[Header] & 0x80U) &&
              S.Tx[Header + 3U] == (UCHAR)(S.Tx[Header] + S.Tx[Header + 1U] +
                                             S.Tx[Header + 2U]));
        unsigned Channel = (S.Tx[Header + 1U] >> 4) & 7U;
        if (Channel == MTK_STP_WMT_CHANNEL && Owner.Mode.Stage == MtkWmtModeSetChipId) {
            static const UCHAR Command[] = {1, 2, 5, 0, 0x11, 0x89, 0x67, 0, 0};
            static const UCHAR Reply[] = {2, 2, 1, 0, 0};
            MTK_STP_FRAME Wmt;
            unsigned Consumed = 0;
            if (!TestPeerStarted) {
                CHECK(MtkStpFullInit(&TestPeer, NULL, WritePeer) == MtkStpOk);
                TestPeer.TxNext = Owner.Mode.Link.RxNext;
                TestPeer.RxNext = Owner.Mode.Link.TxNext;
                TestPeerStarted = TRUE;
            }
            CHECK(MtkStpFullReceive(&TestPeer, S.Tx, S.TxUsed, &Consumed, &Wmt) == MtkStpFrameReady &&
                  Consumed == S.TxUsed && Wmt.Channel == MTK_STP_WMT_CHANNEL &&
                  Wmt.Length == sizeof(Command) && !memcmp(Wmt.Data, Command, sizeof(Command)));
            CHECK(MtkStpFullAccept(&TestPeer) == MtkStpOk);
            CHECK(MtkStpFullService(&TestPeer, S.NowMs) == MtkStpOk);
            CHECK(MtkStpFullTransmit(&TestPeer, MTK_STP_WMT_CHANNEL, Reply,
                                    sizeof(Reply), S.NowMs) == MtkStpOk);
            S.ChipFrames++;
        } else if (Channel == MTK_STP_WMT_CHANNEL && Owner.Mode.Stage == MtkWmtModeQueryAdie) {
            static const UCHAR Command[] = {1, 2, 1, 0, 0x12};
            UCHAR Reply[] = {2, 2, 5, 0, 0};
            MTK_STP_FRAME Wmt;
            unsigned Consumed = 0;
            CHECK(TestPeerStarted);
            CHECK(MtkStpFullReceive(&TestPeer, S.Tx, S.TxUsed, &Consumed, &Wmt) == MtkStpFrameReady &&
                  Consumed == S.TxUsed && Wmt.Channel == MTK_STP_WMT_CHANNEL &&
                  Wmt.Length == sizeof(Command) && !memcmp(Wmt.Data, Command, sizeof(Command)));
            CHECK(MtkStpFullAccept(&TestPeer) == MtkStpOk);
            CHECK(MtkStpFullService(&TestPeer, S.NowMs) == MtkStpOk);
            if (S.AdieRejectCount) { Reply[4] = 1; --S.AdieRejectCount; }
            CHECK(MtkStpFullTransmit(&TestPeer, MTK_STP_WMT_CHANNEL, Reply,
                                    sizeof(Reply), S.NowMs) == MtkStpOk);
            S.AdieFrames++;
        } else if (Channel == MTK_STP_WMT_CHANNEL && Owner.Radio.Pending) {
            static const UCHAR Reply[] = {2, 6, 1, 0, 0};
            MTK_STP_FRAME Wmt;
            unsigned Consumed = 0;
            if (S.RadioSilent) {
                S.TxUsed = 0;
                return;
            }
            if (!TestPeerStarted) {
                CHECK(MtkStpFullInit(&TestPeer, NULL, WritePeer) == MtkStpOk);
                TestPeer.TxNext = Owner.Mode.Link.RxNext;
                TestPeer.RxNext = Owner.Mode.Link.TxNext;
                TestPeerStarted = TRUE;
            }
            CHECK(MtkStpFullReceive(&TestPeer, S.Tx, S.TxUsed, &Consumed, &Wmt) ==
                  MtkStpFrameReady && Consumed == S.TxUsed && Wmt.Channel == MTK_STP_WMT_CHANNEL &&
                  Wmt.Length == 6 && Wmt.Data[0] == 1 && Wmt.Data[1] == 6 &&
                  Wmt.Data[4] == MTK_WMT_FUNCTION_BT && Wmt.Data[5] == 1);
            CHECK(MtkStpFullAccept(&TestPeer) == MtkStpOk);
            CHECK(MtkStpFullService(&TestPeer, S.NowMs) == MtkStpOk);
            CHECK(MtkStpFullTransmit(&TestPeer, MTK_STP_WMT_CHANNEL, Reply,
                                    sizeof(Reply), S.NowMs) == MtkStpOk);
            S.RadioFrames++;
        } else if (Channel == MTK_BT_STP_CHANNEL && S.VendorAdie && !Owner.VendorReady) {
            static const USHORT Opcodes[] = {0xfc1a, 0xfc79, 0xfc2d, 0xfc93, 0xfc7a, 0x0c03};
            static const UCHAR Lengths[] = {6, 8, 255, 96, 7, 0};
            MTK_STP_FRAME Frame;
            unsigned Consumed = 0;
            CHECK(S.VendorCommands < RTL_NUMBER_OF(Opcodes));
            CHECK(MtkStpFullReceive(&TestPeer, S.Tx, S.TxUsed, &Consumed, &Frame) == MtkStpFrameReady);
            const UCHAR *H4 = Frame.Data;
            USHORT Opcode = (USHORT)(H4[1] | (H4[2] << 8));
            CHECK(H4[0] == 1 && Opcode == Opcodes[S.VendorCommands] &&
                  H4[3] == Lengths[S.VendorCommands] && Frame.Length == 4U + H4[3]);
            if (Opcode == 0xfc1a)
                for (unsigned I = 0; I < 6; ++I) CHECK(S.BdAddress[5 - I] == H4[4 + I]);
            if (Opcode == 0xfc79) {
                CHECK(H4[4] == (S.VendorAdie == 0x6631U ? 7 : 8));
                CHECK(H4[8] == (S.VendorAdie == 0x6631U ? 5 : 6));
            }
            UCHAR Event[] = {4, 0x0e, 4, 1, H4[1], H4[2], (UCHAR)(S.RejectVendor == Opcode)};
            CHECK(MtkStpFullAccept(&TestPeer) == MtkStpOk);
            CHECK(MtkStpFullService(&TestPeer, S.NowMs) == MtkStpOk);
            if (S.VendorCommandStatus && S.RejectVendor == Opcode) {
                UCHAR Rejected[] = {4, 0x0f, 4, 1, 1, H4[1], H4[2]};
                CHECK(MtkStpFullTransmit(&TestPeer, MTK_BT_STP_CHANNEL, Rejected, sizeof(Rejected), S.NowMs) == MtkStpOk);
            } else if (S.SilentVendor != Opcode) {
                CHECK(MtkStpFullTransmit(&TestPeer, MTK_BT_STP_CHANNEL, Event, sizeof(Event), S.NowMs) == MtkStpOk);
            }
            ++S.VendorCommands;
        } else if (S.RadioCaps && Owner.VendorReady) {
            CHECK(S.SharedTxCount < RTL_NUMBER_OF(S.SharedTxChannels));
            S.SharedTxChannels[S.SharedTxCount++] = Channel;
            MTK_STP_FRAME Frame;
            unsigned Consumed;
            CHECK(MtkStpFullReceive(&TestPeer, S.Tx, S.TxUsed, &Consumed, &Frame) == MtkStpFrameReady &&
                  Frame.Channel == Channel);
            CHECK(MtkStpFullAccept(&TestPeer) == MtkStpOk && MtkStpFullService(&TestPeer, S.NowMs) == MtkStpOk);
            if (Channel == MTK_STP_WMT_CHANNEL && Frame.Length == 5 && Frame.Data[1] == 0x11) {
                UCHAR Op = Frame.Data[4];
                CHECK(!memcmp(Frame.Data,(const UCHAR[]){1,0x11,1,0},4) && Op >= 1 && Op <= 3);
                CHECK(TempCount < sizeof(TempCommands));
                TempCommands[TempCount++] = Op;
                UCHAR Response[] = {2,0x11,Op == 2 ? 2 : 1,0,Op == TempInvalid,TempValue};
                if (TempSilent != Op)
                    CHECK(MtkStpFullTransmit(&TestPeer, Channel, Response, Op == 2 ? 6 : 5, S.NowMs) == MtkStpOk);
            } else if (Channel == MTK_STP_WMT_CHANNEL) {
                const UCHAR Reply[] = {2, 6, 1, 0, 0};
                CHECK(Frame.Length == 6 && Frame.Data[0] == 1 && Frame.Data[1] == 6 &&
                      (S.RadioCaps & (1U << Frame.Data[4])));
                if (!S.SilentSharedControl)
                    CHECK(MtkStpFullTransmit(&TestPeer, MTK_STP_WMT_CHANNEL, Reply, sizeof(Reply), S.NowMs) == MtkStpOk);
                ++S.ClientControlFrames;
            } else if (Channel == MTK_BT_STP_CHANNEL) {
                ++S.DataFrames;
            } else {
                CHECK((S.RadioCaps & (1U << Channel)) && Frame.Length > 0);
                ++S.ClientDataFrames;
                if (Owner.ThermalActive) ++DataDuringThermal;
            }
        } else if (Channel == MTK_BT_STP_CHANNEL) {
            S.DataFrames++;
            S.DataChannel = Channel;
            S.DataPayloadBytes = Payload;
        }
        S.TxUsed = 0;
    }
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
    CHECK(Counter && S.Lock);
    *Counter = 0;
    return S.NowMs * 10000;
}

NTSTATUS KeDelayExecutionThread(int Mode, BOOLEAN Alertable, const LARGE_INTEGER *Delay)
{
    CHECK(!S.Lock && !S.Guard && Mode == KernelMode && !Alertable && Delay->QuadPart == -10000);
    ++S.NowMs;
    AdvanceTxFlush(1000U);
    if (Owner.ThermalActive) {
        if (TimerDue && TimerDue <= S.NowMs) {
            TimerDue = 0;
            BtifRetryTimeout(TIMER);
        }
        Settle();
    }
    if (S.AckAt && S.NowMs == S.AckAt) {
        static const UCHAR Ack[] = {0x80,0,0,0x80};
        CHECK(S.TxFrames == 7 && !Owner.ModeSession && Owner.Mode.Link.TxLength);
        ReceiveBytes(Ack, sizeof(Ack));
    }
    if (S.RemoveDuringWait) {
        S.RemoveDuringWait = 0;
        S.Lost = 1;
        TargetConfig.EvtIoTargetRemoveComplete(TARGET);
    }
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
VOID ObReferenceObject(PDEVICE_OBJECT Object) { CHECK(Object == PROVIDER); ++S.PdoRef; }
VOID ObDereferenceObject(PDEVICE_OBJECT Object) { CHECK(Object == PROVIDER && S.PdoRef); --S.PdoRef; }

static VOID RefConn(PVOID Context) { CHECK(Context == PROVIDER); ++S.Ref; }
static VOID DerefConn(PVOID Context) { CHECK(Context == PROVIDER && S.Ref && !S.Lock && !S.Token); --S.Ref; }

static NTSTATUS AcquireConn(PVOID Context, PULONGLONG Token)
{
    CHECK(Context == PROVIDER && S.Ref && S.Lock && !S.Token);
    Observe();
    ++S.Acquires;
    *Token = 0;
    if (S.AcquireStatus == STATUS_SUCCESS) {
        *Token = S.Token = ++S.NextToken;
    }
    return S.AcquireStatus;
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
    NTSTATUS Status = Op(Arg);
    CHECK(!S.BarrierPending);
    S.Guard = 0;
    return Status;
}

static NTSTATUS ReleaseConn(PVOID Context, ULONGLONG Token, BOOLEAN Quiesced)
{
    CHECK(Context == PROVIDER && S.Ref && S.Lock && !S.Guard && Token && Token == S.Token);
    // A quiesced release requires the FIFO restored and both DMA channels and
    // BTIF DMA mode off.
    CHECK(!Quiesced || (!S.Lost && S.Regs[0][1] == 0 && !Owner.Fifo.Owned && !Owner.Fifo.Running &&
                        !Owner.Dma.Live && !(REG(0, 0x4c) & 3) && !(REG(1, R_EN) & 1) &&
                        !(REG(2, R_EN) & 1)));
    ++S.Releases;
    S.Quiesced += Quiesced;
    S.Token = 0;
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
    if (!Radio) {
        MtkRadioStop(&S.Channels);
        S.RadioWake = NULL;
        return STATUS_SUCCESS;
    }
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
    if (!memcmp(Id, &GUID_MTK_CONN_BTIF_INTERFACE_V4, sizeof(*Id))) {
        if (!S.RadioCaps) return STATUS_NOT_SUPPORTED;
        CHECK(Size == sizeof(MTK_CONN_BTIF_INTERFACE_V4) && Version == MTK_CONN_BTIF_VERSION_4);
        MTK_CONN_BTIF_INTERFACE_V4 *Full = (MTK_CONN_BTIF_INTERFACE_V4 *)Header;
        Full->V3.GetAdie = TestGetAdie;
        Full->BindRadio = TestBindRadio;
    } else if (!memcmp(Id, &GUID_MTK_CONN_BTIF_INTERFACE_V3, sizeof(*Id))) {
        if (!S.VendorAdie) return STATUS_NOT_SUPPORTED;
        CHECK(Size == sizeof(MTK_CONN_BTIF_INTERFACE_V3) && Version == MTK_CONN_BTIF_VERSION_3);
        ((MTK_CONN_BTIF_INTERFACE_V3 *)Header)->GetAdie = TestGetAdie;
    } else {
        CHECK(!memcmp(Id, &GUID_MTK_CONN_BTIF_INTERFACE_V2, sizeof(*Id)));
        CHECK(Size == sizeof(MTK_CONN_BTIF_INTERFACE) && Version == MTK_CONN_BTIF_INTERFACE_VERSION);
    }
    if (S.RemoveDuringQuery) {
        S.Lost = 1;
        TargetConfig.EvtIoTargetRemoveComplete(TARGET);
    }
    *(MTK_CONN_BTIF_INTERFACE *)Header = (MTK_CONN_BTIF_INTERFACE){
        {Size, (USHORT)(Version + S.BadInterface), PROVIDER, RefConn, DerefConn},
        AcquireConn, AccessConn, ReleaseConn, ClaimConn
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

VOID WdfWaitLockAcquire(WDFWAITLOCK Lock, const LARGE_INTEGER *Timeout)
{
    CHECK(Lock == LOCK && !Timeout && !S.Lock);
    S.Lock = 1;
    S.HoldStallUs = 0;
}

VOID WdfWaitLockRelease(WDFWAITLOCK Lock)
{
    CHECK(Lock == LOCK && S.Lock && !S.Guard);
    // Every bounded hardware wait under the owner lock stays well below 100 ms.
    CHECK(S.HoldStallUs < 100000);
    if (S.HoldStallUs > S.MaxHoldStallUs) S.MaxHoldStallUs = S.HoldStallUs;
    S.Lock = 0;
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
    CHECK(Timer == TIMER && Wait && !S.Lock);
    BOOLEAN Pending = TimerDue != 0;
    TimerDue = 0;
    return Pending;
}

NTSTATUS WdfWaitLockCreate(WDF_OBJECT_ATTRIBUTES *Attrs, WDFWAITLOCK *Lock)
{
    CHECK(Attrs->ParentObject == DEVICE);
    *Lock = LOCK;
    return STATUS_SUCCESS;
}

static unsigned IrqIndex(WDFINTERRUPT Interrupt)
{
    for (unsigned Index = 0; Index < RTL_NUMBER_OF(Irqs); ++Index)
        if (Irqs[Index] == Interrupt) return Index;
    abort();
}

NTSTATUS WdfInterruptCreate(WDFDEVICE Device, WDF_INTERRUPT_CONFIG *Config,
                            WDF_OBJECT_ATTRIBUTES *Attrs, WDFINTERRUPT *Interrupt)
{
    Observe();
    unsigned Index = S.Interrupts++;
    CHECK(Index < 3 && Device == DEVICE && !Attrs && !S.Lock && !S.Token);
    CHECK(Config->PassiveHandling && Config->WaitLock == NULL && Owner.Lock == LOCK &&
          Config->EvtInterruptWorkItem == BtifInterruptFailure && Config->EvtInterruptIsr == BtifInterrupt);
    CHECK(Config->InterruptRaw == &Lists[0].R[3 + Index] && Config->InterruptTranslated == &Lists[1].R[3 + Index]);
    CHECK(Config->InterruptRaw->u.Interrupt.Vector == BtifGsi[Index] &&
          Config->InterruptTranslated->u.Interrupt.Vector == 0x80 + Index);
    IrqConfigs[Index] = *Config;
    if (S.IrqStatus != STATUS_SUCCESS && Index + 1 == (S.IrqFailAt ? S.IrqFailAt : 1U)) {
        *Interrupt = NULL;
        return S.IrqStatus;
    }
    *Interrupt = Irqs[Index];
    return STATUS_SUCCESS;
}

WDFDEVICE WdfInterruptGetDevice(WDFINTERRUPT Interrupt) { (void)IrqIndex(Interrupt); return DEVICE; }
BOOLEAN WdfInterruptQueueWorkItemForIsr(WDFINTERRUPT Interrupt)
{
    unsigned Index = IrqIndex(Interrupt);
    CHECK(S.Lock && S.WorkLine[Index] == 0);
    ++S.WorkLine[Index];
    ++S.Work;
    return TRUE;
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
    Callbacks = *C;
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
    if (*Init == (PWDFDEVICE_INIT)1) {
        CHECK(Attrs->ContextSize == sizeof(Owner));
        CHECK(Attrs->ExecutionLevel == WdfExecutionLevelPassive &&
              Attrs->SynchronizationScope == WdfSynchronizationScopeNone);
        *Device = NT_SUCCESS(S.CreateStatus) ? DEVICE : NULL;
        return S.CreateStatus;
    }
    CHECK(*Init == PDO_INIT && Attrs->ContextSize == 0);
    *Device = NT_SUCCESS(S.ChildCreateStatus) ? CHILD : NULL;
    return S.ChildCreateStatus;
}

PWDFDEVICE_INIT WdfPdoInitAllocate(WDFDEVICE Parent)
{
    CHECK(Parent == DEVICE);
    ++S.PdoAllocations;
    return PDO_INIT;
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

VOID WdfPdoInitAllowForwardingRequestToParent(PWDFDEVICE_INIT Init)
{
    CHECK(Init == PDO_INIT);
}

VOID WdfDeviceInitFree(PWDFDEVICE_INIT Init)
{
    CHECK(Init == PDO_INIT);
    ++S.DeviceInitFrees;
}

VOID WdfDeviceSetPnpCapabilities(WDFDEVICE Device, WDF_DEVICE_PNP_CAPABILITIES *Capabilities)
{
    CHECK(Device == CHILD && Capabilities && !Capabilities->Removable &&
          Capabilities->SurpriseRemovalOK);
}

NTSTATUS WdfIoQueueCreate(WDFDEVICE Device, WDF_IO_QUEUE_CONFIG *Config,
                          WDF_OBJECT_ATTRIBUTES *Attributes, WDFQUEUE *Queue)
{
    CHECK(Config && !Attributes && Config->PowerManaged == WdfFalse);
    ++S.QueueCreates;
    if (Device == DEVICE && Config->DispatchType == WdfIoQueueDispatchParallel) {
        CHECK(Queue == &Owner.ParentQueue && Config->EvtIoDeviceControl == BtifParentIoctl);
        *Queue = PARENT_QUEUE;
    } else if (Device == DEVICE && Config->DispatchType == WdfIoQueueDispatchManual) {
        CHECK(Queue != NULL && Config->EvtIoDeviceControl == NULL && !Config->PowerManaged);
        if (Queue == &Owner.ReadEventQueue) {
            CHECK(Config->EvtIoCanceledOnQueue == BtifReadCanceledOnQueue);
            *Queue = (WDFQUEUE)(uintptr_t)12;
        } else if (Queue == &Owner.ReadAclQueue) {
            CHECK(Config->EvtIoCanceledOnQueue == BtifReadCanceledOnQueue);
            *Queue = (WDFQUEUE)(uintptr_t)13;
        } else if (Queue == &Owner.WriteQueue) {
            CHECK(Config->EvtIoCanceledOnQueue == BtifWriteCanceled);
            *Queue = (WDFQUEUE)(uintptr_t)14;
        } else abort();
    } else {
        CHECK(Device == CHILD && Queue && Config->DispatchType == WdfIoQueueDispatchParallel &&
              Config->EvtIoDeviceControl == BtifChildIoctl);
        *Queue = CHILD_QUEUE;
    }
    return STATUS_SUCCESS;
}
NTSTATUS WdfFdoAddStaticChild(WDFDEVICE Parent, WDFDEVICE ChildDevice)
{
    CHECK(Parent == DEVICE && ChildDevice == CHILD);
    ++S.ChildAdds;
    return STATUS_SUCCESS;
}

WDFDEVICE WdfIoQueueGetDevice(WDFQUEUE Queue)
{
    if (Queue == PARENT_QUEUE) return DEVICE;
    CHECK(Queue == CHILD_QUEUE);
    return CHILD;
}

WDFDEVICE WdfPdoGetParent(WDFDEVICE ChildDevice)
{
    CHECK(ChildDevice == CHILD);
    return DEVICE;
}

WDFQUEUE WdfDeviceGetDefaultQueue(WDFDEVICE Device)
{
    CHECK(Device == DEVICE);
    return Owner.ParentQueue;
}

NTSTATUS WdfRequestForwardToParentDeviceIoQueue(WDFREQUEST Request, WDFQUEUE Queue,
                                                WDF_REQUEST_FORWARD_OPTIONS *Options)
{
    CHECK(Request && Queue == PARENT_QUEUE && Options &&
          Options->Flags == WDF_REQUEST_FORWARD_OPTION_SEND_AND_FORGET);
    ++S.ForwardRequests;
    return STATUS_SUCCESS;
}

NTSTATUS WdfRequestForwardToIoQueue(WDFREQUEST Request, WDFQUEUE Queue)
{
    unsigned Index;
    CHECK(Request && (Queue == Owner.ReadEventQueue || Queue == Owner.ReadAclQueue ||
                      Queue == Owner.WriteQueue));
    Index = Queue == Owner.ReadEventQueue ? 0 : Queue == Owner.ReadAclQueue ? 1 : 2;
    if (S.PendingRequests[Index]) return STATUS_DEVICE_BUSY;
    S.PendingRequests[Index] = Request;
    return STATUS_SUCCESS;
}

NTSTATUS WdfIoQueueRetrieveNextRequest(WDFQUEUE Queue, WDFREQUEST *Request)
{
    unsigned Index;
    CHECK(Queue == Owner.ReadEventQueue || Queue == Owner.ReadAclQueue || Queue == Owner.WriteQueue);
    Index = Queue == Owner.ReadEventQueue ? 0 : Queue == Owner.ReadAclQueue ? 1 : 2;
    *Request = S.PendingRequests[Index];
    S.PendingRequests[Index] = NULL;
    return *Request ? STATUS_SUCCESS : STATUS_NO_MORE_ENTRIES;
}

NTSTATUS WdfRequestMarkCancelableEx(WDFREQUEST Request, EVT_WDF_REQUEST_CANCEL *Cancel)
{
    CHECK(Request && Cancel);
    S.CancelMarks++;
    return STATUS_SUCCESS;
}

NTSTATUS WdfRequestUnmarkCancelable(WDFREQUEST Request)
{
    CHECK(Request);
    S.CancelUnmarks++;
    return STATUS_SUCCESS;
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

VOID WdfRequestComplete(WDFREQUEST Request, NTSTATUS Status)
{
    CHECK(Request != NULL && S.Completions < RTL_NUMBER_OF(S.CompletionStatuses));
    S.CompletionStatuses[S.Completions++] = Status;
}

VOID WdfRequestCompleteWithInformation(WDFREQUEST Request, NTSTATUS Status, ULONG_PTR Information)
{
    unsigned Index = S.Completions;
    CHECK(Request != NULL && Index < RTL_NUMBER_OF(S.CompletionInfo));
    WdfRequestComplete(Request, Status);
    S.CompletionInfo[Index] = Information;
}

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

NTSTATUS ZwClose(HANDLE Key)
{
    CHECK(Key == KEY && Reg.Closes < Reg.Opens);
    ++Reg.Closes;
    return STATUS_SUCCESS;
}

NTSTATUS ZwQueryValueKey(HANDLE Key, UNICODE_STRING *Name, KEY_VALUE_INFORMATION_CLASS Class,
                         PVOID Output, ULONG Length, ULONG *Result)
{
    if (NameIs(Name, L"BdAddr")) {
        CHECK(Key == KEY && Class == KeyValuePartialInformation && Output && Result);
        if (!S.BdStored) return STATUS_OBJECT_NAME_NOT_FOUND;
        KEY_VALUE_PARTIAL_INFORMATION *Address = Output;
        CHECK(Length >= FIELD_OFFSET(KEY_VALUE_PARTIAL_INFORMATION, Data) + sizeof(S.BdAddress));
        Address->Type = REG_BINARY;
        Address->DataLength = sizeof(S.BdAddress);
        memcpy(Address->Data, S.BdAddress, sizeof(S.BdAddress));
        *Result = FIELD_OFFSET(KEY_VALUE_PARTIAL_INFORMATION, Data) + sizeof(S.BdAddress);
        return STATUS_SUCCESS;
    }
    CHECK(Key == KEY && NameIs(Name, L"MtkBtifAttempt") && Class == KeyValuePartialInformation);
    CHECK(Output && Result && Length == sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG));
    if (!Reg.Present) return STATUS_OBJECT_NAME_NOT_FOUND;
    KEY_VALUE_PARTIAL_INFORMATION *Info = Output;
    Info->TitleIndex = 0;
    Info->Type = Reg.Type;
    Info->DataLength = Reg.Length;
    memcpy(Info->Data, &Reg.Marker, sizeof(ULONG));
    *Result = Length;
    return STATUS_SUCCESS;
}

NTSTATUS ZwSetValueKey(HANDLE Key, UNICODE_STRING *Name, ULONG TitleIndex, ULONG Type, PVOID Data, ULONG Size)
{
    static const wchar_t *const Record[] = {L"MtkBtifStage", L"MtkBtifStatus", L"MtkBtifDetail"};
    if (NameIs(Name, L"MtkBtifWmtDiag")) {
        CHECK(Key == KEY && !TitleIndex && Type == REG_BINARY && Data && Size == sizeof(Reg.WmtDiag));
        if (SetFail) return STATUS_INSUFFICIENT_RESOURCES;
        memcpy(&Reg.WmtDiag, Data, Size);
        Reg.WmtDiagPresent = TRUE;
        ++Reg.Writes;
        return STATUS_SUCCESS;
    }
    if (NameIs(Name, L"MtkBtifVendorDiag")) {
        CHECK(Key == KEY && !TitleIndex && Type == REG_BINARY && Data && Size == sizeof(S.VendorDiag));
        memcpy(&S.VendorDiag, Data, Size);
        return STATUS_SUCCESS;
    }
    if (NameIs(Name, L"BdAddr")) {
        CHECK(Key == KEY && !TitleIndex && Type == REG_BINARY && Data && Size == sizeof(S.BdAddress));
        memcpy(S.BdAddress, Data, Size);
        S.BdStored = TRUE;
        return STATUS_SUCCESS;
    }
    CHECK(Key == KEY && !TitleIndex && Type == REG_DWORD && Data && Size == sizeof(ULONG));
    if (SetFail) return STATUS_INSUFFICIENT_RESOURCES;
    ++Reg.Writes;
    if (NameIs(Name, L"MtkBtifStartCleanupStatus")) {
        memcpy(&Reg.StartCleanupStatus, Data, sizeof(ULONG));
        return STATUS_SUCCESS;
    }
    if (NameIs(Name, L"MtkBtifAttempt")) {
        Reg.Present = TRUE;
        Reg.Type = REG_DWORD;
        Reg.Length = sizeof(ULONG);
        memcpy(&Reg.Marker, Data, sizeof(ULONG));
        return STATUS_SUCCESS;
    }
    for (unsigned Index = 0; Index < RTL_NUMBER_OF(Record); ++Index) {
        if (NameIs(Name, Record[Index])) {
            memcpy(&Reg.Record[Index], Data, sizeof(ULONG));
            Reg.Recorded = TRUE;
            return STATUS_SUCCESS;
        }
    }
    CHECK(0);
    return STATUS_INVALID_PARAMETER;
}

NTSTATUS ZwDeleteValueKey(HANDLE Key, UNICODE_STRING *Name)
{
    if (NameIs(Name, L"MtkBtifWmtDiag")) {
        CHECK(Key == KEY);
        if (!Reg.WmtDiagPresent) return STATUS_OBJECT_NAME_NOT_FOUND;
        Reg.WmtDiagPresent = FALSE;
        return STATUS_SUCCESS;
    }
    CHECK(Key == KEY && NameIs(Name, L"MtkBtifAttempt"));
    if (!Reg.Present) return STATUS_OBJECT_NAME_NOT_FOUND;
    Reg.Present = FALSE;
    return STATUS_SUCCESS;
}

NTSTATUS ZwFlushKey(HANDLE Key)
{
    CHECK(Key == KEY);
    ++Reg.Flushes;
    Reg.DurablePresent = Reg.Present;
    Reg.DurableMarker = Reg.Marker;
    if (CrashAt && !Crashed && Reg.DurablePresent && Reg.DurableMarker == CrashAt) {
        Crashed = TRUE;
        CrashImage = Reg;
    }
    return STATUS_SUCCESS;
}

static void Recorded(ULONG Stage, NTSTATUS Status, ULONG Detail)
{
    CHECK(Reg.Recorded && Reg.Record[0] == Stage && Reg.Record[1] == (ULONG)Status && Reg.Record[2] == Detail);
}

/* No attempt is open and no marker is left behind. */
static void NoMarker(void)
{
    CHECK(!Owner.Attempt && !Reg.Present && !Reg.DurablePresent && Reg.Opens == Reg.Closes);
}

static void Fresh(void)
{
    CHECK(!S.Ref && !S.PdoRef && !S.Lock && !S.Token);
    memset(&Reg, 0, sizeof(Reg));
    KeyFail = SetFail = FALSE;
    memset(&Owner, 0, sizeof(Owner));
    memset(&S, 0, sizeof(S));
    memset(&TestPeer, 0, sizeof(TestPeer)); TestPeerStarted = FALSE;
    memset(Lists, 0, sizeof(Lists));
    memset(RequestBuffers, 0, sizeof(RequestBuffers));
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
    CHECK(BtifDeviceAdd(NULL, (void *)1) == STATUS_SUCCESS && Owner.Lock == LOCK);
    CHECK(Owner.BthxChild == CHILD && Owner.ParentQueue == PARENT_QUEUE);
    CHECK(Owner.ReadEventQueue == (WDFQUEUE)(uintptr_t)12 &&
          Owner.ReadAclQueue == (WDFQUEUE)(uintptr_t)13 && Owner.WriteQueue == (WDFQUEUE)(uintptr_t)14);
    CHECK(S.PdoAllocations == 1 && S.PdoIds == 5 && S.QueueCreates == 5 && S.ChildAdds == 1);
    BtifChildIoctl(CHILD_QUEUE, (WDFREQUEST)(uintptr_t)11, 0, 0, IOCTL_BTHX_GET_VERSION);
    CHECK(S.ForwardRequests == 1 && S.Completions == 0);
    BtifChildIoctl(CHILD_QUEUE, (WDFREQUEST)(uintptr_t)11, 0, 0, 0);
    CHECK(S.ForwardRequests == 1 && S.Completions == 1);
}

static NTSTATUS Prepare(void);
static NTSTATUS Start(void);
static NTSTATUS Stop(void);
static void Release(void);
static BOOLEAN Interrupt(void);
static void Settle(void);
static BOOLEAN Asserted(unsigned Index);

static BOOLEAN Halted(void)
{
    return !Owner.Dma.Live && !Owner.Dma.Running && !(REG(0, 0x4c) & 3) &&
           !(REG(1, R_EN) & 1) && !(REG(2, R_EN) & 1) && !REG(1, R_INT_EN) && !REG(2, R_INT_EN);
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

static void TestHciOwnerQueues(void)
{
    UCHAR ReadInput[1] = {HciPacketEvent};
    UCHAR ReadOutput[FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data) + 257U] = {0};
    static const UCHAR Event[] = {HciPacketEvent, 0x0e, 1, 0};
    WDFREQUEST ReadRequest = (WDFREQUEST)(uintptr_t)301;
    MTK_STP_FULL_LINK Peer;
    unsigned Completed;

    Fresh();
    CHECK(Prepare() == STATUS_SUCCESS && Start() == STATUS_SUCCESS);
    Settle();
    MapRequestBuffers(ReadRequest, ReadInput, sizeof(ReadInput), ReadOutput, sizeof(ReadOutput));
    Completed = S.Completions;
    BtifParentIoctl(PARENT_QUEUE, ReadRequest, sizeof(ReadOutput), sizeof(ReadInput),
                    IOCTL_BTHX_READ_HCI);
    CHECK(S.PendingRequests[0] == ReadRequest && S.Completions == Completed);
    CHECK(MtkStpFullInit(&Peer, NULL, WritePeer) == MtkStpOk);
    Peer.TxNext = Owner.Mode.Link.RxNext;
    Peer.RxNext = Owner.Mode.Link.TxNext;
    CHECK(MtkStpFullTransmit(&Peer, MTK_BT_STP_CHANNEL, Event, sizeof(Event), S.NowMs) == MtkStpOk);
    unsigned Acks = S.Acks;
    // The RX VFF threshold line delivers the event; GSIV222 stays quiet.
    CHECK(!Asserted(0) && Asserted(2) && Interrupt());
    PBTHX_HCI_READ_WRITE_CONTEXT ReadResult = (PBTHX_HCI_READ_WRITE_CONTEXT)ReadOutput;
    CHECK(S.Completions == Completed + 1 && S.CompletionStatuses[Completed] == STATUS_SUCCESS);
    CHECK(S.CompletionInfo[Completed] == FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data) + 3U);
    CHECK(ReadResult->Type == HciPacketEvent && ReadResult->DataLen == 3 &&
          ReadResult->Data[0] == 0x0e && ReadResult->Data[1] == 1 && ReadResult->Data[2] == 0);
    CHECK(Owner.Hci.Events.Count == 0 && Owner.Mode.Link.RxNext == 5);
    // The link ACK queued by Accept left through the TX VFF in the same pass,
    // and the TX line it raised was handled in the same delivery round.
    CHECK(S.Acks == Acks + 1 && !Owner.Fifo.Count && !Interrupt());
    CHECK(S.CancelMarks == 0U && S.CancelUnmarks == 0U);
    Owner.RxPaused = TRUE;
    Owner.PendingHciFrameActive = TRUE;
    Owner.PendingHciFrameOffset = 7U;
    Owner.PendingHciFrameLength = 11U;
    Owner.PendingHciRawLength = 9U;
    CHECK(BtifD0Exit(DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
    CHECK(!Owner.RxPaused && !Owner.PendingHciFrameActive &&
          Owner.PendingHciFrameOffset == 0U && Owner.PendingHciFrameLength == 0U &&
          Owner.PendingHciRawLength == 0U && Halted());
    Release();

    UCHAR WriteInput[FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data) + 3U] = {0};
    ULONG BytesWritten = 0;
    WDFREQUEST WriteRequest = (WDFREQUEST)(uintptr_t)302;
    PBTHX_HCI_READ_WRITE_CONTEXT WritePacket = (PBTHX_HCI_READ_WRITE_CONTEXT)WriteInput;
    WritePacket->Type = HciPacketCommand;
    WritePacket->DataLen = 3;
    WritePacket->Data[0] = 0x03;
    WritePacket->Data[1] = 0x0c;
    WritePacket->Data[2] = 0;
    Fresh();
    CHECK(Prepare() == STATUS_SUCCESS && Start() == STATUS_SUCCESS);
    Settle();
    MapRequestBuffers(WriteRequest, WriteInput, sizeof(WriteInput), &BytesWritten, sizeof(BytesWritten));
    Completed = S.Completions;
    unsigned Flushes = S.Flushes;
    BtifParentIoctl(PARENT_QUEUE, WriteRequest, sizeof(BytesWritten), sizeof(WriteInput),
                    IOCTL_BTHX_WRITE_HCI);
    // There is no TX doorbell in DMA mode: the request path moved the whole
    // frame into the TX VFF (an 8-byte burst plus a flushed 2-byte tail) and
    // completed the write from the write queue.
    CHECK(S.PendingRequests[2] == NULL && S.DataFrames == 1 &&
          S.DataChannel == MTK_BT_STP_CHANNEL && S.DataPayloadBytes == 4 && S.Flushes == Flushes + 1);
    CHECK(S.Completions == Completed + 1 && S.CompletionStatuses[Completed] == STATUS_SUCCESS);
    CHECK(S.CompletionInfo[Completed] == sizeof(BytesWritten) && BytesWritten == 3);
    CHECK(S.CancelMarks == 0U && S.CancelUnmarks == 0U);
    // The drained VFF raises the TX threshold line once; its handler masks it.
    CHECK(Asserted(1) && Interrupt() && !(REG(1, R_INT_EN) & 1) && !(REG(1, R_FLAG) & 1));
    CHECK(!Interrupt());
    UCHAR Ack[4] = {(UCHAR)(0x80U | Owner.Mode.Link.TxNext), 0, 0,
                    (UCHAR)(0x80U | Owner.Mode.Link.TxNext)};
    ReceiveBytes(Ack, sizeof(Ack));
    CHECK(Interrupt() && Owner.Mode.Link.TxLength == 0);
    CHECK(Stop() == STATUS_SUCCESS && Halted());
    Release();
    CHECK(S.EnablerDeletes == 1);
}

static void TestQueueCancellation(void)
{
    unsigned Completed = S.Completions;
    BtifReadCanceledOnQueue(Owner.ReadEventQueue, (WDFREQUEST)(uintptr_t)201);
    BtifReadCanceledOnQueue(Owner.ReadAclQueue, (WDFREQUEST)(uintptr_t)202);
    BtifWriteCanceled(Owner.WriteQueue, (WDFREQUEST)(uintptr_t)203);
    CHECK(!S.Lock && S.Completions == Completed + 3);
    CHECK(S.CompletionStatuses[Completed] == STATUS_CANCELLED &&
          S.CompletionStatuses[Completed + 1] == STATUS_CANCELLED &&
          S.CompletionStatuses[Completed + 2] == STATUS_CANCELLED);
}

static NTSTATUS Prepare(void) { return BtifPrepare(DEVICE, &Lists[0], &Lists[1]); }
static NTSTATUS Start(void)
{
    TestPeerStarted = FALSE;
    NTSTATUS Status = BtifD0Entry(DEVICE, WdfPowerDeviceD3);
    // KMDF connects the interrupts, then reports them enabled.
    return Status == STATUS_SUCCESS ? BtifD0EntryPostInterruptsEnabled(DEVICE, WdfPowerDeviceD3) : Status;
}
static NTSTATUS Stop(void) { return BtifD0Exit(DEVICE, WdfPowerDeviceD3); }

static void Release(void)
{
    CHECK(BtifRelease(DEVICE, NULL) == STATUS_SUCCESS);
    CHECK(!S.Ref && !S.PdoRef && !S.Token && !Owner.Prepared && !Owner.Target && !Owner.Provider);
    CHECK(!Owner.Interrupts[0] && !Owner.Interrupts[1] && !Owner.Interrupts[2]);
}
static void Rejected(void)
{
    CHECK(Prepare() == STATUS_DEVICE_CONFIGURATION_ERROR && !S.Maps && !S.Unmaps && !Owner.Prepared);
    Recorded(MtkBtifStageResources, STATUS_DEVICE_CONFIGURATION_ERROR, Lists[0].Count);
    NoMarker();
}

static BOOLEAN Isr(unsigned Index)
{
    return IrqConfigs[Index].EvtInterruptIsr(Irqs[Index], 0);
}

// Line state as the GIC sees it: a source flag gated by its enable.
static BOOLEAN Asserted(unsigned Index)
{
    if (Index == 0) {
        return (S.Regs[0][1] & 2U) ||
               ((S.Regs[0][1] & 1U) && S.RxHead != S.RxTail && !(REG(0, 0x4c) & 1));
    }
    if (Index == 2) RxPump();
    return (REG(Index, R_FLAG) & REG(Index, R_INT_EN) & (Index == 1 ? 1U : 3U)) != 0;
}

// One delivery round: each asserted level line runs its passive ISR, which
// must acknowledge and claim it. Returns whether any line was asserted.
static BOOLEAN Interrupt(void)
{
    static const unsigned Order[] = {2, 1, 0};
    BOOLEAN Any = FALSE;
    for (unsigned Index = 0; Index < RTL_NUMBER_OF(Order); ++Index) {
        if (!Asserted(Order[Index])) continue;
        Any = TRUE;
        CHECK(Isr(Order[Index]));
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
    CHECK(Start() == STATUS_DEVICE_NOT_READY && !S.Reads);
    Recorded(MtkBtifStageLease, STATUS_DEVICE_NOT_READY, 0);
    NoMarker();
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
    Recorded(MtkBtifStageInterrupts, STATUS_INSUFFICIENT_RESOURCES, 222);
    Release();
    CHECK(S.Unmaps == 3 && S.Deletes == 1);
    // The RX DMA line (resource 5) failing to connect fails before DMA memory.
    Fresh();
    S.IrqStatus = STATUS_INSUFFICIENT_RESOURCES;
    S.IrqFailAt = 3;
    CHECK(Prepare() == S.IrqStatus && S.Interrupts == 3 && !S.Reads && !S.Writes && !S.Enablers);
    Recorded(MtkBtifStageInterrupts, STATUS_INSUFFICIENT_RESOURCES, 217);
    Release();
    CHECK(S.Unmaps == 3 && S.Deletes == 1);
}

static void TestDmaResources(void)
{
    // Enabler and common buffer failures fail PrepareHardware (Code 10) before
    // any register access; a created enabler is deleted again.
    Fresh();
    S.EnablerStatus = STATUS_INSUFFICIENT_RESOURCES;
    CHECK(Prepare() == STATUS_INSUFFICIENT_RESOURCES && S.Interrupts == 3 && !S.Enablers &&
          !Owner.DmaEnabler && !Owner.Prepared);
    Recorded(MtkBtifStageDma, STATUS_INSUFFICIENT_RESOURCES, 0);
    NoMarker();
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

// _btif_controller_setup leaves the BTIF IRQ disabled, then _btif_tx_dma_setup
// and _btif_rx_dma_setup: hal_btif_dma_hw_init, hal_btif_dma_ctrl(ENABLE) and
// hal_btif_{tx,rx}_mode_ctrl(BTIF_MODE_DMA), in that order.
static void CheckStartSequence(void)
{
    const unsigned La0 = (unsigned)S.La[0], La1 = (unsigned)S.La[1];
    const TEST_WRITE Expected[] = {
        {0, 0x04, 0},
        {1, R_RST, 1}, {1, R_ADDR, La0}, {1, R_ADDR_H, 0}, {1, R_LEN, VFF}, {1, R_WPT, 0},
        {1, R_RPT, 0}, {1, R_THRE, VFF - 7}, {1, R_FLAG, 0}, {1, R_INT_EN, 0}, {1, R_EN, 1},
        {0, 0x4c, 6},
        {2, R_RST, 1}, {2, R_ADDR, La1}, {2, R_ADDR_H, 0}, {2, R_LEN, VFF}, {2, R_WPT, 0},
        {2, R_RPT, 0}, {2, R_THRE, 1}, {2, R_FLAG, 3}, {2, R_INT_EN, 3}, {2, R_EN, 1},
        {0, 0x4c, 7},
    };
    unsigned From = FindLog(0, (TEST_WRITE){1, R_RST, 1});
    CHECK(From > 0 && From < S.LogCount);
    ExpectLog(From - 1, Expected, RTL_NUMBER_OF(Expected));
}

static void TestInterrupt(void)
{
    Fresh();
    CHECK(Prepare() == STATUS_SUCCESS && S.Maps == 3 && !S.Reads && !S.Writes && S.Ref == 1);
    CHECK(S.Interrupts == 3 && S.Enablers == 1 && S.Buffers == 2 && Owner.DmaEnabler == ENABLER);
    CHECK(Owner.Interrupts[0] == IRQ && Owner.Interrupts[1] == IRQ_TX && Owner.Interrupts[2] == IRQ_RX);
    CHECK(Prepare() == STATUS_INVALID_DEVICE_STATE);
    TestPowerRelations();
    for (unsigned Line = 0; Line < 3; ++Line) CHECK(!Isr(Line) && !S.Reads);
    S.AcquireStatus = STATUS_DEVICE_BUSY;
    CHECK(Start() == S.AcquireStatus && !S.Token && !S.Access && !S.Reads);
    Recorded(MtkBtifStageLease, STATUS_DEVICE_BUSY, 0);
    NoMarker();
    S.AcquireStatus = STATUS_SUCCESS;
    S.DelayAck = 1;
    S.LogOn = 1;
    NTSTATUS Started = Start();
    S.LogOn = 0;
    CHECK(Started == STATUS_SUCCESS && S.Token && Owner.Fifo.Running && Owner.Dma.Running);
    Recorded(MtkBtifStageStarted, STATUS_SUCCESS, 1);
    NoMarker();
    CheckStartSequence();
    // DMA owns the data path: the controller IER is masked in hardware, the
    // core's RX enable and the TX enables of its queued writes live in the
    // shadow, and GSIV222 cannot assert.
    CHECK(!S.Regs[0][1] && Owner.Dma.Shadow && Owner.Dma.CoreIer == 3 && !Asserted(0));
    /* Flush completion sends the last WMT tail and stops TX DMA as stock
       does; the next outbound frame restarts it. RX remains armed. */
    CHECK((REG(0, 0x4c) & 7) == 7 && !(REG(1, R_EN) & 1) && (REG(2, R_EN) & 1));
    CHECK(S.TxFrames == 10 && S.ChipFrames == 1 && S.AdieFrames == 1 && S.NowMs >= S.AckAt && Owner.ModeSession == S.Session && Owner.RadioReady);
    CHECK(Owner.Mode.Link.TxNext == 4 && Owner.Mode.Link.RxNext == 4 && !Owner.Fifo.Count);
    CHECK(S.TxDmaBytes && S.Flushes);
    // Lines left by polling during D0 entry: the RX threshold and the drained TX VFF.
    Settle();
    CHECK(!Interrupt() && !S.Failed && !S.Work);

    UCHAR Data[300];
    memset(Data, 0xa5, sizeof(Data));
    MTK_STP_FULL_LINK Peer;
    CHECK(MtkStpFullInit(&Peer, NULL, WritePeer) == MtkStpOk);
    Peer.TxNext = Owner.Mode.Link.RxNext;
    Peer.RxNext = Owner.Mode.Link.TxNext;
    unsigned StartRx = S.RxTail;
    CHECK(MtkStpFullTransmit(&Peer, 1, Data, sizeof(Data), S.NowMs) == MtkStpOk);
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
    CHECK(Owner.Mode.Link.RxNext == 5 && !memcmp(Owner.Mode.Link.Body, Data, sizeof(Data)));
    // The ACK went out in the second pass (hal_dma_send_data): mask the TX IER,
    // enable the channel, publish WPT, flush the 4-byte tail, enable the TX IER.
    unsigned Send = FindLog(0, (TEST_WRITE){1, R_INT_EN, 0});
    CHECK(Send < S.LogCount && S.Log[Send + 1].Region == 1 && S.Log[Send + 1].Offset == R_EN &&
          S.Log[Send + 2].Offset == R_WPT && S.Log[Send + 3].Offset == R_FLUSH &&
          S.Log[Send + 4].Offset == R_INT_EN && S.Log[Send + 4].Value == 1);
    CHECK(S.TxFrames == 11 && !Owner.Fifo.Count && VffUsed(1) == 0);
    // hal_tx_dma_irq_handler with an empty VFF: clear the flag, disable the IER.
    S.LogOn = 1;
    S.LogCount = 0;
    CHECK(Asserted(1) && Isr(1));
    S.LogOn = 0;
    const TEST_WRITE TxDone[] = {{1, R_FLAG, 0}, {1, R_INT_EN, 0}};
    ExpectLog(0, TxDone, RTL_NUMBER_OF(TxDone));
    CHECK(!Interrupt() && !S.Failed && !S.Work);
    ULONGLONG Token = S.Token;
    unsigned Completed = S.Completions;
    S.PendingRequests[0] = (WDFREQUEST)(uintptr_t)101;
    S.PendingRequests[1] = (WDFREQUEST)(uintptr_t)102;
    S.PendingRequests[2] = (WDFREQUEST)(uintptr_t)103;
    S.LogOn = 1;
    S.LogCount = 0;
    CHECK(Stop() == STATUS_SUCCESS && !S.Token && S.Quiesced == 1 && S.Releases == 1);
    S.LogOn = 0;
    // btif_{tx,rx}_dma_ctrl(DMA_CTRL_DISABLE) and PIO mode before the restore.
    const TEST_WRITE StopHead[] = {
        {1, R_INT_EN, 0}, {2, R_INT_EN, 0}, {1, R_STOP, 1}, {2, R_STOP, 1},
        {0, 0x4c, 5}, {0, 0x4c, 4},
    };
    ExpectLog(0, StopHead, RTL_NUMBER_OF(StopHead));
    CHECK(S.Completions == Completed + 3);
    CHECK(S.CompletionStatuses[Completed] == STATUS_DEVICE_NOT_CONNECTED &&
          S.CompletionStatuses[Completed + 1] == STATUS_DEVICE_NOT_CONNECTED &&
          S.CompletionStatuses[Completed + 2] == STATUS_DEVICE_NOT_CONNECTED);
    CHECK(S.Regs[0][0x6c / 4] == 0x20 && S.Regs[0][0x0c / 4] == 0x51 && !S.Regs[0][1]);
    CHECK(Halted() && !Owner.Dma.Shadow && !Owner.Dma.CoreIer);
    ULONG OldEpoch = Owner.HciEpoch;
    CHECK(Start() == STATUS_SUCCESS && S.Token > Token && S.TxFrames == 12 && Owner.RadioReady);
    CHECK(Owner.ModeSession == Token && Owner.Mode.Link.RxNext == 6 && Owner.Mode.Link.TxNext == 5);
    CHECK(Owner.HciEpoch != 0 && Owner.HciEpoch != OldEpoch && Owner.Hci.Link == &Owner.Mode.Link);
    Settle();
    CHECK(Stop() == STATUS_SUCCESS && S.Quiesced == 2 && S.Writes == S.Barriers && Halted());
    Release();
    Release();
    CHECK(S.Unmaps == 3 && S.Deletes == 1 && S.Releases == 2 && S.EnablerDeletes == 1);
    S.Maps = S.Unmaps = S.Interrupts = 0;
    CHECK(Prepare() == STATUS_SUCCESS && Start() == STATUS_DEVICE_NOT_READY && S.TxFrames == 12);
    CHECK(Halted() && S.Enablers == 2);
    S.Session = S.TxFrames = S.AckNext = S.DelayAck = 0;
    CHECK(Start() == STATUS_SUCCESS && S.TxFrames == 10 && Owner.ModeSession > Token && Owner.RadioReady);
    Settle();
    CHECK(Stop() == STATUS_SUCCESS && Halted());
    Release();
    CHECK(S.EnablerDeletes == 2 && S.MaxHoldStallUs < 100000);
}

static void TestFaults(void)
{
    Fresh();
    CHECK(Prepare() == STATUS_SUCCESS);
    S.Regs[1][2] = 1;
    CHECK(Start() == STATUS_DEVICE_BUSY && !S.Writes && !S.Quiesced && S.Releases == 1 && !S.Token);
    Recorded(MtkBtifStageFifo, STATUS_DEVICE_BUSY, 0);
    NoMarker();
    Release();
    Fresh();
    CHECK(Prepare() == STATUS_SUCCESS);
    S.RejectStartWrite = 1;
    CHECK(Start() == STATUS_IO_DEVICE_ERROR && !Owner.Fifo.Owned && S.Quiesced == 1 && S.Releases == 1);
    Recorded(MtkBtifStageFifo, STATUS_IO_DEVICE_ERROR, 0);
    NoMarker();
    CHECK(!Owner.Dma.Live && !REG(1, R_ADDR));
    CHECK(Start() == STATUS_SUCCESS && Stop() == STATUS_SUCCESS);
    Release();
    Fresh();
    CHECK(Prepare() == STATUS_SUCCESS && Start() == STATUS_SUCCESS);
    Settle();
    static const UCHAR InvalidChannel[] = {0x80,0x50,1,0xd1};
    ReceiveBytes(InvalidChannel, sizeof(InvalidChannel));
    CHECK(Interrupt() && S.WorkLine[2] == 1 && Owner.Faulted && !S.Regs[0][1]);
    CHECK(!REG(1, R_INT_EN) && !REG(2, R_INT_EN));
    CHECK(!Interrupt());
    IrqConfigs[2].EvtInterruptWorkItem(IRQ_RX, DEVICE);
    CHECK(S.Failed == 1 && Stop() == STATUS_IO_DEVICE_ERROR && S.Releases == 1 && !S.Quiesced);
    CHECK(Halted());
    Release();
    CHECK(S.EnablerDeletes == 1);
    // A fault latched outside the ISR with RX DMA still enabled must not leave
    // the level line unclaimed: the ISR masks it, claims it and fails the device.
    Fresh();
    CHECK(Prepare() == STATUS_SUCCESS && Start() == STATUS_SUCCESS);
    Settle();
    Owner.Faulted = TRUE;
    static const UCHAR Byte[] = {0x80};
    ReceiveBytes(Byte, sizeof(Byte));
    CHECK(REG(2, R_INT_EN) == 3 && Asserted(2) && Interrupt() && S.WorkLine[2] == 1 && !REG(2, R_INT_EN));
    CHECK(!Interrupt() && S.Work == 1);
    IrqConfigs[2].EvtInterruptWorkItem(IRQ_RX, DEVICE);
    CHECK(S.Failed == 1 && Stop() == STATUS_IO_DEVICE_ERROR && !S.Quiesced && Halted());
    Release();
    // The same for the TX DMA line left asserted by D0 entry; its quiet path
    // masks the RX line too, which is then no longer asserted.
    Fresh();
    CHECK(Prepare() == STATUS_SUCCESS && Start() == STATUS_SUCCESS);
    Owner.Faulted = TRUE;
    CHECK(Asserted(1) && Isr(1) && S.WorkLine[1] == 1 && !REG(1, R_INT_EN) && !REG(2, R_INT_EN));
    CHECK(!Interrupt() && S.Work == 1);
    IrqConfigs[1].EvtInterruptWorkItem(IRQ_TX, DEVICE);
    CHECK(S.Failed == 1 && Stop() == STATUS_IO_DEVICE_ERROR && !S.Quiesced && Halted());
    Release();
    // A quiet that masks the APDMA channels but cannot read the BTIF
    // controller still claims the line it silenced. CONN runs it once: a
    // second pass would find the enable already cleared and claim nothing.
    Fresh();
    CHECK(Prepare() == STATUS_SUCCESS && Start() == STATUS_SUCCESS);
    Settle();
    Owner.Faulted = TRUE;
    ReceiveBytes(Byte, sizeof(Byte));
    S.Regs[0][1] = MAXULONG;
    unsigned Access = S.Access, Direct = S.DirectWrites;
    CHECK(Asserted(2) && Isr(2) && S.WorkLine[2] == 1 && !REG(2, R_INT_EN) && !(REG(2, R_FLAG) & 3));
    CHECK(S.Access == Access + 1 && S.DirectWrites == Direct);
    S.Regs[0][1] = 0;
    CHECK(!Interrupt());
    // A flag left behind an IER that is already masked is acknowledged and
    // claimed as well. With nothing enabled or flagged the line is not claimed.
    REG(1, R_FLAG) |= 1;
    CHECK(!Asserted(1) && Isr(1) && S.WorkLine[1] == 1 && !(REG(1, R_FLAG) & 1));
    CHECK(!Isr(1) && !Isr(2) && S.Work == 2);
    IrqConfigs[2].EvtInterruptWorkItem(IRQ_RX, DEVICE);
    CHECK(S.Failed == 1 && Stop() == STATUS_IO_DEVICE_ERROR && !S.Quiesced && Halted());
    Release();
    Fresh();
    CHECK(Prepare() == STATUS_SUCCESS && Start() == STATUS_SUCCESS);
    Settle();
    static const UCHAR Partial[] = {0x80,0x40};
    ReceiveBytes(Partial, sizeof(Partial));
    CHECK(Interrupt() && Owner.Mode.Link.HeaderUsed == sizeof(Partial) && !S.Work);
    // An unclean stop still halts both channels through the lease.
    CHECK(Stop() == STATUS_IO_DEVICE_ERROR && !S.Quiesced && !S.Regs[0][1] && Halted());
    Release();
    CHECK(S.EnablerDeletes == 1);
}

static void WriteCommand(WDFREQUEST Request, PULONG BytesWritten)
{
    static UCHAR WriteInput[FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data) + 3U];
    PBTHX_HCI_READ_WRITE_CONTEXT Packet = (PBTHX_HCI_READ_WRITE_CONTEXT)WriteInput;
    Packet->Type = HciPacketCommand;
    Packet->DataLen = 3;
    Packet->Data[0] = 0x03;
    Packet->Data[1] = 0x0c;
    Packet->Data[2] = 0;
    MapRequestBuffers(Request, WriteInput, sizeof(WriteInput), BytesWritten, sizeof(*BytesWritten));
    BtifParentIoctl(PARENT_QUEUE, Request, sizeof(*BytesWritten), sizeof(WriteInput),
                    IOCTL_BTHX_WRITE_HCI);
}

static void AckLink(void)
{
    UCHAR Ack[4] = {(UCHAR)(0x80U | Owner.Mode.Link.TxNext), 0, 0,
                    (UCHAR)(0x80U | Owner.Mode.Link.TxNext)};
    ReceiveBytes(Ack, sizeof(Ack));
    Settle();
    CHECK(!Owner.Mode.Link.TxLength);
}

static void TestDmaTx(void)
{
    ULONG Written = 0;
    unsigned Stalled;
    static const UCHAR Data[] = {0xa5, 0xa5};
    MTK_STP_FULL_LINK Peer;
    // A delayed flush is retried by the stock TX-line path without an ISR wait.
    Fresh();
    CHECK(Prepare() == STATUS_SUCCESS && Start() == STATUS_SUCCESS);
    Settle();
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
    CHECK(MtkStpFullInit(&Peer, NULL, WritePeer) == MtkStpOk);
    Peer.TxNext = Owner.Mode.Link.RxNext;
    Peer.RxNext = Owner.Mode.Link.TxNext;
    CHECK(MtkStpFullTransmit(&Peer, 1, Data, sizeof(Data), S.NowMs) == MtkStpOk);
    unsigned Acks = S.Acks;
    Stalled = S.StallUs;
    CHECK(Asserted(2) && Isr(2) && Owner.Fifo.Count == 4 && S.Acks == Acks && S.StallUs - Stalled == 8);
    Settle();
    CHECK(S.Acks == Acks + 1 && S.DataFrames == 2 && VffUsed(1) == 0 && !Owner.Fifo.Count && !Owner.Faulted);
    AckLink();
    CHECK(Stop() == STATUS_SUCCESS && Halted());
    Release();

    // A tail that never flushes: TX service retries it, then gives up at the
    // stock 512-attempt cap and disables the stuck source.
    Fresh();
    CHECK(Prepare() == STATUS_SUCCESS && Start() == STATUS_SUCCESS);
    Settle();
    Completed = S.Completions;
    S.FlushStuck = 1;
    Written = 0;
    WriteCommand((WDFREQUEST)(uintptr_t)403, &Written);
    CHECK(S.Completions == Completed + 1 && Written == 3 && VffUsed(1) == 2);
    Stalled = S.StallUs;
    for (unsigned Repeat = 1; Repeat < 512; ++Repeat) {
        CHECK(Asserted(1) && Interrupt() && !Owner.Faulted &&
              (REG(1, R_INT_EN) & 1) && Owner.Dma.TxRepeats == Repeat);
    }
    CHECK(Asserted(1) && Interrupt() && Owner.Faulted && S.WorkLine[1] == 1 &&
          Owner.Dma.TxRepeats == 512 && !(REG(1, R_INT_EN) & 1) && !(REG(1, R_FLAG) & 1) &&
          S.StallUs == Stalled);
    CHECK(!Interrupt());
    IrqConfigs[1].EvtInterruptWorkItem(IRQ_TX, DEVICE);
    CHECK(S.Failed == 1 && Stop() == STATUS_IO_DEVICE_ERROR && !S.Quiesced && Halted());
    Release();
    CHECK(S.EnablerDeletes == 1);
}

static void TestDmaChannels(void)
{
    // A channel stop that never completes: the clean D0 exit and the teardown
    // halt each give up after the stock 10 ms, BTIF stops requesting DMA, the
    // lease is released unquiesced and the VFF memory is kept until removal.
    Fresh();
    CHECK(Prepare() == STATUS_SUCCESS && Start() == STATUS_SUCCESS);
    Settle();
    S.StopStuck = DMA_BIT(1);
    S.MaxHoldStallUs = 0;
    CHECK(Stop() == STATUS_IO_TIMEOUT && !S.Token && !S.Quiesced && S.Releases == 1 && Owner.Faulted);
    CHECK(Owner.Dma.Live && !(REG(1, R_EN) & 1) && !(REG(2, R_EN) & 1) && !(REG(0, 0x4c) & 3));
    CHECK(!REG(1, R_INT_EN) && !REG(2, R_INT_EN));
    CHECK(S.MaxHoldStallUs == 2 * 10000);
    Release();
    CHECK(Owner.DmaEnabler == ENABLER && !S.EnablerDeletes && S.Unmaps == 3);
    CHECK(Prepare() == STATUS_INVALID_DEVICE_STATE && !Owner.Prepared && S.Maps == 3);

    // A channel found running at DMA start (here RX): the warm reset does not
    // clear EN, so after ten 100 us polls the stock hard reset recovers it.
    Fresh();
    CHECK(Prepare() == STATUS_SUCCESS);
    S.ArmRxEnable = 1;
    S.ResetStuck = DMA_BIT(2);
    S.LogOn = 1;
    CHECK(Start() == STATUS_SUCCESS && Owner.Dma.Running);
    S.LogOn = 0;
    unsigned Hard = FindLog(0, (TEST_WRITE){2, R_RST, 2});
    CHECK(Hard < S.LogCount && S.Log[Hard - 1].Value == 1 && S.Log[Hard + 1].Offset == R_RST &&
          S.Log[Hard + 1].Value == 0 && S.Log[Hard + 2].Offset == R_ADDR);
    CHECK(S.StallUs >= 10 * 100);
    Settle();
    CHECK(Stop() == STATUS_SUCCESS && Halted());
    Release();

    // If the hard reset does not stop it either, the VFF is never programmed:
    // D0 entry fails and the partial DMA start is stopped before release.
    Fresh();
    CHECK(Prepare() == STATUS_SUCCESS);
    S.ArmRxEnable = 1;
    S.ResetStuck = S.HardStuck = DMA_BIT(2);
    S.LogOn = 1;
    CHECK(Start() == STATUS_IO_TIMEOUT && !S.Token && S.Releases == 1 && S.Quiesced == 1);
    S.LogOn = 0;
    CHECK(FindLog(0, (TEST_WRITE){2, R_ADDR, (unsigned)S.La[1]}) == S.LogCount && Halted());
    for (unsigned Line = 0; Line < 3; ++Line) CHECK(!Isr(Line));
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
        BtifParentIoctl(PARENT_QUEUE, Request, sizeof(Degrees), 0, IOCTL_MTK_BTIF_TEMPERATURE);
        CHECK(S.CompletionStatuses[S.Completions-1] == STATUS_INVALID_DEVICE_REQUEST && !TempCount);
        RequestMode = KernelMode;
        BtifParentIoctl(PARENT_QUEUE, Request, 1, 0, IOCTL_MTK_BTIF_TEMPERATURE);
        CHECK(S.CompletionStatuses[S.Completions-1] == STATUS_INVALID_DEVICE_REQUEST && !TempCount);
        Owner.ThermalActive = TRUE;
        CHECK(BtifReadTemperature(&Owner, &Degrees) == STATUS_DEVICE_BUSY && !TempCount);
        Owner.ThermalActive = FALSE;
        BtifParentIoctl(PARENT_QUEUE, Request, sizeof(Degrees), 0, IOCTL_MTK_BTIF_TEMPERATURE);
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
    CHECK(Stop() == STATUS_IO_DEVICE_ERROR && !S.RadioWake);
    Release();
}

static void TestVendorStart(void)
{
    for (unsigned Variant = 0; Variant < 5; ++Variant) {
        Fresh();
        S.VendorAdie = Variant == 0 ? 0x6631U : 0x6635U;
        if (Variant == 1) {
            const UCHAR Existing[] = {2, 3, 4, 5, 6, 7};
            memcpy(S.BdAddress, Existing, sizeof(Existing));
            S.BdStored = TRUE;
        }
        if (Variant == 2 || Variant == 3) S.RejectVendor = 0xfc79;
        S.VendorCommandStatus = Variant == 3;
        if (Variant == 4) S.SilentVendor = 0xfc79;
        CHECK(Prepare() == STATUS_SUCCESS);
        if (Variant == 4) {
            CHECK(Start() == STATUS_IO_TIMEOUT && S.VendorCommands == 2 && !Owner.VendorReady);
            Recorded(MtkBtifStageVendor, STATUS_IO_TIMEOUT, 0xfc790000U);
            CHECK(S.VendorDiag.Result == MtkBtVendorTimeout && S.VendorDiag.Completed == 1);
        } else if (Variant >= 2) {
            CHECK(Start() == STATUS_DEVICE_DATA_ERROR && S.VendorCommands == 2 && !Owner.VendorReady);
            Recorded(MtkBtifStageVendor, STATUS_DEVICE_DATA_ERROR, 0xfc790001U);
            CHECK(S.VendorDiag.Result == MtkBtVendorRejected && S.VendorDiag.Completed == 1);
        } else {
            CHECK(Start() == STATUS_SUCCESS && Owner.VendorReady && S.VendorCommands == 6);
            CHECK(S.BdStored && MtkBtAddressValid(S.BdAddress) && S.RandomCalls == (Variant == 0));
            CHECK(S.VendorDiag.Completed == 6 && S.VendorDiag.Adie == S.VendorAdie);
            CHECK(S.VendorDiag.AddressSource == (Variant == 0 ? MtkBtAddressGenerated : MtkBtAddressStored));
            Settle();
            ULONGLONG Session = Owner.VendorSession;
            CHECK(Stop() == STATUS_SUCCESS && !Owner.VendorReady);
            CHECK(Start() == STATUS_SUCCESS && Owner.VendorSession == Session && S.VendorCommands == 6);
            Settle();
            CHECK(Stop() == STATUS_SUCCESS);
        }
        Release();
    }
}

static void TestQuietPeer(void)
{
    ULONG Written = 0;
    Fresh();
    CHECK(Prepare() == STATUS_SUCCESS && Start() == STATUS_SUCCESS);
    Settle();
    WriteCommand((WDFREQUEST)(uintptr_t)630, &Written);
    CHECK(Written == 3 && Owner.Mode.Link.TxLength && TimerDue);
    unsigned Frames = S.DataFrames;
    FireAckTimer();
    CHECK(S.DataFrames == Frames + 1 && TimerDue && !Owner.Faulted);
    AckLink();
    CHECK(!Owner.Mode.Link.TxLength);
    unsigned Access = S.Access;
    FireAckTimer();
    CHECK(!TimerDue && S.Access == Access && !Owner.Faulted);
    CHECK(Stop() == STATUS_SUCCESS);
    Release();

    Fresh();
    CHECK(Prepare() == STATUS_SUCCESS && Start() == STATUS_SUCCESS);
    Settle();
    WriteCommand((WDFREQUEST)(uintptr_t)631, &Written);
    for (unsigned Retry = 0; Retry < MTK_STP_FULL_RETRIES + 1U; ++Retry)
        FireAckTimer();
    CHECK(Owner.Faulted && S.Failed == 1 && !TimerDue);
    CHECK(Stop() == STATUS_IO_DEVICE_ERROR);
    Release();
    Access = S.Access;
    BtifRetryTimeout(TIMER);
    CHECK(S.Access == Access && !TimerDue);
}

static void TestDmaRepeats(void)
{
    ULONG Written = 0;
    // A TX flag that keeps returning while the VFF does not drain: each stale
    // flag is acknowledged without masking, until the stock limit of 512
    // continuous TX IRQs gives the line up and fails the device.
    Fresh();
    CHECK(Prepare() == STATUS_SUCCESS && Start() == STATUS_SUCCESS);
    Settle();
    S.TxHold = 1;
    WriteCommand((WDFREQUEST)(uintptr_t)601, &Written);
    CHECK(Written == 3 && VffUsed(1) == 10 && (REG(1, R_INT_EN) & 1) && !Asserted(1));
    for (unsigned Repeat = 1; Repeat < 512; ++Repeat) {
        REG(1, R_FLAG) |= 1;
        CHECK(Asserted(1) && Isr(1) && !Asserted(1) && (REG(1, R_INT_EN) & 1) && !Owner.Faulted);
    }
    REG(1, R_FLAG) |= 1;
    CHECK(Isr(1) && Owner.Faulted && S.WorkLine[1] == 1 && !Asserted(1) && !REG(1, R_INT_EN));
    IrqConfigs[1].EvtInterruptWorkItem(IRQ_TX, DEVICE);
    S.TxHold = 0;
    CHECK(S.Failed == 1 && Stop() == STATUS_IO_DEVICE_ERROR && Halted());
    Release();

    // The same for an RX flag that keeps returning with no data in the VFF.
    Fresh();
    CHECK(Prepare() == STATUS_SUCCESS && Start() == STATUS_SUCCESS);
    Settle();
    // The RX line delivered by Settle found its bytes already polled: one empty.
    CHECK(Owner.Dma.RxEmpty == 1);
    for (unsigned Repeat = 2; Repeat < 512; ++Repeat) {
        REG(2, R_FLAG) |= 2;
        CHECK(Asserted(2) && Isr(2) && REG(2, R_INT_EN) == 3 && !Owner.Faulted &&
              Owner.Dma.RxEmpty == Repeat);
    }
    REG(2, R_FLAG) |= 2;
    CHECK(Isr(2) && Owner.Faulted && S.WorkLine[2] == 1 && !Asserted(2) && !REG(2, R_INT_EN));
    IrqConfigs[2].EvtInterruptWorkItem(IRQ_RX, DEVICE);
    CHECK(S.Failed == 1 && Stop() == STATUS_IO_DEVICE_ERROR && Halted());
    Release();
    // Data in between resets the count.
    Fresh();
    CHECK(Prepare() == STATUS_SUCCESS && Start() == STATUS_SUCCESS);
    Settle();
    for (unsigned Repeat = 2; Repeat < 600; ++Repeat) {
        if (Repeat == 300) {
            static const UCHAR Partial[] = {0x80};
            ReceiveBytes(Partial, sizeof(Partial));
        } else {
            REG(2, R_FLAG) |= 1;
        }
        CHECK(Asserted(2) && Isr(2) && !Owner.Faulted);
    }
    CHECK(Owner.Mode.Link.HeaderUsed == 1 && Stop() == STATUS_IO_DEVICE_ERROR && Halted());
    Release();
}

// Start a device and send Events HCI events: four fill the HCI queue and the
// fifth pauses RX. Returns the link ACK count before the pause.
static unsigned PauseRx(unsigned Events)
{
    static const UCHAR Event[] = {HciPacketEvent, 0x0e, 1, 0};
    MTK_STP_FULL_LINK Peer;
    Fresh();
    CHECK(Prepare() == STATUS_SUCCESS && Start() == STATUS_SUCCESS);
    Settle();
    CHECK(MtkStpFullInit(&Peer, NULL, WritePeer) == MtkStpOk);
    Peer.TxNext = Owner.Mode.Link.RxNext;
    Peer.RxNext = Owner.Mode.Link.TxNext;
    for (unsigned Index = 0; Index < Events; ++Index) {
        CHECK(MtkStpFullTransmit(&Peer, MTK_BT_STP_CHANNEL, Event, sizeof(Event), S.NowMs) == MtkStpOk);
        // The driver's link ACKs reach the harness, not this peer: release its window.
        Peer.TxLength = 0;
        Peer.TxNext = (Peer.TxNext + 1U) & 7U;
    }
    unsigned Acks = S.Acks;
    // Every source, including both channel IERs, is masked and queued ACKs
    // are not sent.
    CHECK(Interrupt() && Owner.RxPaused && Owner.Dma.Masked && Owner.Hci.Events.Count == 4);
    CHECK(!REG(1, R_INT_EN) && !REG(2, R_INT_EN) && !S.Regs[0][1] && S.Acks == Acks && Owner.Fifo.Count);
    return Acks;
}

static void TestBackpressure(void)
{
    UCHAR ReadInput[1] = {HciPacketEvent};
    UCHAR ReadOutput[FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data) + 257U];
    const unsigned Events = 6;
    unsigned Acks = PauseRx(Events);
    static const UCHAR Stray[] = {0x80};
    ReceiveBytes(Stray, sizeof(Stray)); // a new arrival sets the RX flag behind the mask
    CHECK(!Interrupt());
    // Each completed read resumes RX; the request path then drains the VFF.
    for (unsigned Index = 0; Index < Events; ++Index) {
        WDFREQUEST Request = (WDFREQUEST)(uintptr_t)(500 + Index);
        unsigned Completed = S.Completions;
        MapRequestBuffers(Request, ReadInput, sizeof(ReadInput), ReadOutput, sizeof(ReadOutput));
        BtifParentIoctl(PARENT_QUEUE, Request, sizeof(ReadOutput), sizeof(ReadInput), IOCTL_BTHX_READ_HCI);
        CHECK(S.Completions == Completed + 1 && S.CompletionStatuses[Completed] == STATUS_SUCCESS);
        CHECK(((PBTHX_HCI_READ_WRITE_CONTEXT)ReadOutput)->DataLen == 3);
        if (Index == 1) {
            // The pending frames were delivered; masks restored, ACKs sent.
            CHECK(!Owner.RxPaused && !Owner.Dma.Masked && REG(2, R_INT_EN) == 3 && S.Acks > Acks);
        }
    }
    CHECK(Owner.Hci.Events.Count == 0 && !Owner.RxPaused && !S.Failed);
    // The stray byte is a partial header now in the link decoder.
    Settle();
    CHECK(Owner.Mode.Link.HeaderUsed == 1);
    CHECK(Stop() == STATUS_IO_DEVICE_ERROR && Halted());
    Release();

    // A paused pass reads the line but acknowledges nothing: the stray flag
    // must survive for the resume. An RX IER found enabled behind the pause
    // would hold GSIV 217 raised; the ISR fails, masks and claims it.
    (void)PauseRx(Events);
    ReceiveBytes(Stray, sizeof(Stray));
    unsigned Writes = S.Writes;
    CHECK(!Asserted(2) && !Isr(2) && S.Writes == Writes && (REG(2, R_FLAG) & 1) && !Owner.Faulted);
    REG(2, R_INT_EN) = 3;
    CHECK(Asserted(2) && Isr(2) && Owner.Faulted && S.WorkLine[2] == 1 && !REG(2, R_INT_EN));
    CHECK(!Interrupt());
    IrqConfigs[2].EvtInterruptWorkItem(IRQ_RX, DEVICE);
    CHECK(S.Failed == 1 && Stop() == STATUS_IO_DEVICE_ERROR && Halted());
    Release();
}

static void TestModeFailure(void)
{
    Fresh();
    S.Silent = 1;
    CHECK(Prepare() == STATUS_SUCCESS);
    S.FlushClearUs = 2500;
    unsigned FlushesBeforeMode = Reg.Flushes;
    CHECK(Start() == STATUS_IO_TIMEOUT);
    Recorded(MtkBtifStageMode, STATUS_IO_TIMEOUT, BtifModeDetail(&Owner));
    CHECK(Reg.Record[2] >> 24 == MtkWmtModeReadChipId);
    CHECK(Reg.WmtDiagPresent && Reg.WmtDiag.Version == MTK_BTIF_WMT_DIAG_VERSION &&
          Reg.WmtDiag.Size == sizeof(Reg.WmtDiag));
    CHECK(Reg.WmtDiag.CaptureStatus == STATUS_SUCCESS && Reg.WmtDiag.ModeStatus == (ULONG)STATUS_IO_TIMEOUT &&
          Reg.WmtDiag.ModeStage == MtkWmtModeReadChipId &&
          Reg.WmtDiag.ModeFailure == MtkWmtUncertain && Reg.WmtDiag.ModeReplyBytes == 0);
    CHECK(Reg.WmtDiag.ReadMask == MtkBtifWmtDiagAllReads && Reg.WmtDiag.Uptime100ns != 0 &&
          Reg.WmtDiag.WcnSession == S.Session);
    CHECK(S.WmtTailPending != 0 && S.WmtTailDrained == 1 && S.FlushClearUs == 0);
    CHECK((Reg.WmtDiag.BtifDmaEnable & 3) == 3 && Reg.WmtDiag.TxDmaEnable == 0 &&
          Reg.WmtDiag.RxDmaEnable == 1 && Reg.WmtDiag.RxWpt == Reg.WmtDiag.RxRpt &&
          Reg.WmtDiag.TxWpt == 26U && Reg.WmtDiag.TxRpt == 26U && Reg.WmtDiag.TxValid == 0 &&
          Reg.WmtDiag.TxValid + Reg.WmtDiag.TxLeft == VFF &&
          Reg.WmtDiag.RxValid + Reg.WmtDiag.RxLeft == VFF);
    // The record is covered by the existing stage and attempt-close flushes.
    CHECK(Reg.Flushes == FlushesBeforeMode + 5);
    NoMarker();
    CHECK(S.TxFrames == 1 && S.NowMs == MTK_WMT_MODE_TIMEOUT_MS && Owner.Faulted);
    CHECK(!S.Token && !Owner.ModeSession && S.Releases == 1 && !S.Quiesced && !S.Regs[0][1] && Halted());
    for (unsigned Line = 0; Line < 3; ++Line) CHECK(!Isr(Line));
    CHECK(Stop() == STATUS_SUCCESS && S.Releases == 1);
    Release();
    CHECK(S.EnablerDeletes == 1);

    // The actual 26-byte WMT request leaves the two-byte tail stalled. The
    // startup poll must stop at the stock 512 flush retries, without a busy wait.
    Fresh();
    S.Silent = 1;
    S.FlushStuck = 1;
    CHECK(Prepare() == STATUS_SUCCESS && Start() == STATUS_IO_TIMEOUT);
    CHECK(S.WmtTailPending >= 512 && S.WmtTailDrained == 0 && Owner.Dma.TxRepeats == 512 &&
          Owner.Faulted && Halted());
    CHECK(Stop() == STATUS_SUCCESS);
    Release();
    CHECK(S.EnablerDeletes == 1);

    Fresh();
    S.RejectMode = 1;
    CHECK(Prepare() == STATUS_SUCCESS && Start() == STATUS_DATA_ERROR);
    Recorded(MtkBtifStageMode, STATUS_DATA_ERROR, BtifModeDetail(&Owner));
    CHECK(Reg.Record[2] >> 24 == MtkWmtModeSetFull && (Reg.Record[2] & 0xffffU));
    NoMarker();
    CHECK(S.TxFrames == 5 && !Owner.ModeSession && !S.Quiesced && S.Releases == 1 && Halted());
    Release();

    /* Stock retries the A-die query once, and refuses startup after two failures. */
    Fresh();
    S.AdieRejectCount = 1;
    CHECK(Prepare() == STATUS_SUCCESS && Start() == STATUS_SUCCESS);
    CHECK(S.AdieFrames == 2 && Owner.Mode.AdieAttempts == 2 &&
          Owner.Mode.AdieReplyStatus == MtkWmtOk && Owner.RadioReady);
    CHECK(Stop() == STATUS_SUCCESS);
    Release();

    Fresh();
    S.AdieRejectCount = 2;
    CHECK(Prepare() == STATUS_SUCCESS && Start() == STATUS_DATA_ERROR);
    CHECK(S.AdieFrames == 2 && Owner.Mode.Failure == MtkWmtRejected &&
          Owner.Mode.Stage == MtkWmtModeQueryAdie && !Owner.RadioReady && Halted());
    Release();

    Fresh();
    S.RemoveDuringWait = 1;
    CHECK(Prepare() == STATUS_SUCCESS && Start() == STATUS_DEVICE_REMOVED);
    Recorded(MtkBtifStageMode, STATUS_DEVICE_REMOVED, BtifModeDetail(&Owner));
    NoMarker();
    // The first WMT frame left through DMA in the first pass, before the wait.
    CHECK(S.TxFrames == 1 && !Owner.ModeSession && !S.Token && !S.Quiesced && S.Releases == 1);
    CHECK(Halted());
    for (unsigned Line = 0; Line < 3; ++Line) CHECK(!Isr(Line));
    CHECK(S.Failed == 1 && Stop() == STATUS_SUCCESS);
    Release();
    CHECK(S.EnablerDeletes == 1);
}

static void TestWmtDmaSnapshotReadOnly(void)
{
    MTK_BTIF_WMT_DIAG Diag;
    Fresh();
    CHECK(Prepare() == STATUS_SUCCESS && Start() == STATUS_SUCCESS && Owner.Dma.Live);
    Owner.Mode.Stage = MtkWmtModeReadChipId;
    Owner.Mode.Failure = MtkWmtUncertain;
    Owner.Mode.ReplyBytes = 0;
    unsigned Reads = S.Reads, Writes = S.Writes;
    BOOLEAN Live = Owner.Dma.Live, Running = Owner.Dma.Running, Faulted = Owner.Dma.Faulted;
    BTIF_WMT_DIAG_CAPTURE Capture = {&Owner, &Diag, (ULONG)STATUS_IO_TIMEOUT,
                                      STATUS_PENDING, FALSE};
    WdfWaitLockAcquire(Owner.Lock, NULL);
    CHECK(Owner.Conn.Access(Owner.Conn.Header.Context, Owner.Token, BtifCaptureWmtDiag,
                            &Capture) == STATUS_SUCCESS && Capture.Captured);
    WdfWaitLockRelease(Owner.Lock);
    CHECK(S.Reads == Reads + 14 && S.Writes == Writes && Owner.Dma.Live == Live &&
          Owner.Dma.Running == Running && Owner.Dma.Faulted == Faulted);
    CHECK(Capture.SnapshotStatus == STATUS_SUCCESS);
    CHECK(Diag.Version == MTK_BTIF_WMT_DIAG_VERSION && Diag.Size == sizeof(Diag) &&
          Diag.ModeStatus == (ULONG)STATUS_IO_TIMEOUT && Diag.ModeStage == MtkWmtModeReadChipId &&
          Diag.ModeFailure == MtkWmtUncertain && Diag.ModeReplyBytes == 0 &&
          Diag.ReadMask == MtkBtifWmtDiagAllReads);

    ULONG SavedEnable = REG(1, R_INT_EN);
    REG(1, R_INT_EN) = MAXULONG;
    Reads = S.Reads;
    Writes = S.Writes;
    Capture.Captured = FALSE;
    WdfWaitLockAcquire(Owner.Lock, NULL);
    CHECK(Owner.Conn.Access(Owner.Conn.Header.Context, Owner.Token, BtifCaptureWmtDiag,
                            &Capture) == STATUS_SUCCESS && Capture.Captured);
    WdfWaitLockRelease(Owner.Lock);
    CHECK(S.Reads == Reads + 14 && S.Writes == Writes &&
          Capture.SnapshotStatus == STATUS_IO_DEVICE_ERROR &&
          !(Diag.ReadMask & MtkBtifWmtDiagTxInterruptEnable) &&
          Diag.TxInterruptEnable == MAXULONG && !Owner.Dma.Faulted);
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
        }
        // Case 2 exercises ReleaseHardware even if D0Exit was bypassed.
        Release();
        // Removal never runs the FIFO stop/restore and never uses the
        // withdrawn CONN path. The lease-held direct window masks the live
        // sources and halts both channels before the VFF memory is freed.
        CHECK(S.Access == Access && S.Regs[0][0x0c / 4] == 0 && !S.Regs[0][1] && Halted());
        CHECK(S.Unmaps == 3 && S.Releases == 1 && !S.Quiesced && S.Deletes == 1 && S.EnablerDeletes == 1);
    }
}

/* Distinct durable markers seen by the steps of a full start, in order. */
static const ULONG FullStart[] = {
    0x102,  // map the BTIF, APDMA TX and RX windows
    0x103,  // open the WCN0 BTIF interface
    0x104,  // GSIV 222/216/217 interrupts
    0x105,  // DMA enabler and VFF buffers
    0x106,  // WCN0 lease
    0x107,  // BTIF and APDMA start
    0x108,  // WCN0 session claim
    0x109,  // WMT mode handshake
    0x10b   // WMT BT function-on (HCI open has no hardware step)
};

/* A stale marker is recorded, and the new start owns a fresh attempt. */
static void Recovered(ULONG Detail)
{
    CHECK(Prepare() == STATUS_SUCCESS);
    Recorded(MtkBtifStageInterrupted, STATUS_REQUEST_ABORTED, Detail);
    NoMarker();
    CHECK(Start() == STATUS_SUCCESS && Owner.RadioReady);
    CHECK(Stop() == STATUS_SUCCESS);
    Release();
    NoMarker();
}

static void StartStop(void)
{
    CHECK(Prepare() == STATUS_SUCCESS && Start() == STATUS_SUCCESS && Owner.RadioReady);
    Recorded(MtkBtifStageStarted, STATUS_SUCCESS, 1);
    NoMarker();
    CHECK(Stop() == STATUS_SUCCESS);
    Release();
    NoMarker();
}

static void TestStartAttempt(void)
{
    // The marker is written and flushed before every stage, and deleted when
    // each attempt (PrepareHardware, power-up) returns.
    Fresh();
    Track = TRUE;
    SeenCount = 0;
    CHECK(Prepare() == STATUS_SUCCESS);
    NoMarker();
    CHECK(Reg.Flushes == 4 + 1);
    CHECK(Start() == STATUS_SUCCESS && Owner.RadioReady);
    Track = FALSE;
    NoMarker();
    CHECK(SeenCount == RTL_NUMBER_OF(FullStart) && !memcmp(Seen, FullStart, sizeof(FullStart)));
    CHECK(Reg.Flushes == 4 + 1 + 7 + 1);
    Recorded(MtkBtifStageStarted, STATUS_SUCCESS, 1);
    // Leaving D0 after a completed start writes nothing. A power-up on the
    // same MCU session skips the mode handshake.
    unsigned Writes = Reg.Writes;
    CHECK(Stop() == STATUS_SUCCESS && Reg.Writes == Writes);
    CHECK(Start() == STATUS_SUCCESS && Owner.RadioReady);
    Recorded(MtkBtifStageStarted, STATUS_SUCCESS, 0);
    NoMarker();
    CHECK(Reg.Flushes == 4 + 1 + 7 + 1 + 6 + 1);
    CHECK(Stop() == STATUS_SUCCESS);
    Release();

    // A peer that never answers WMT BT function-on fails the STP link: the
    // radio stage and the still-pending request are recorded.
    Fresh();
    S.RadioSilent = 1;
    CHECK(Prepare() == STATUS_SUCCESS && Start() == STATUS_IO_DEVICE_ERROR && Owner.Faulted);
    Recorded(MtkBtifStageRadio, STATUS_IO_DEVICE_ERROR, BtifRadioDetail(&Owner));
    CHECK(Reg.StartCleanupStatus == (ULONG)STATUS_IO_DEVICE_ERROR);
    CHECK((Reg.Record[2] & (1UL << 16)) && !(Reg.Record[2] & (1UL << 18)) && !(Reg.Record[2] & (1UL << 19)));
    NoMarker();
    CHECK(Stop() == STATUS_SUCCESS);
    Release();

    // KMDF could not connect the interrupts: D0Exit ends the attempt.
    Fresh();
    CHECK(Prepare() == STATUS_SUCCESS && BtifD0Entry(DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
    CHECK(Owner.Attempt && Durable() == (0x100U | MtkBtifStageConnect));
    CHECK(BtifD0Exit(DEVICE, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    Recorded(MtkBtifStageConnect, STATUS_REQUEST_ABORTED, WdfPowerDeviceD3Final);
    NoMarker();
    Release();

    // A reset inside any stage leaves that stage's marker. The next start
    // records it and begins a fresh attempt.
    for (ULONG Stage = MtkBtifStageResources; Stage <= MtkBtifStageConnect; ++Stage) {
        Fresh();
        CrashAt = 0x100U | Stage;
        CHECK(Prepare() == STATUS_SUCCESS && Start() == STATUS_SUCCESS && Stop() == STATUS_SUCCESS);
        Release();
        CHECK(Crashed);
        Fresh();
        Reg.Present = Reg.DurablePresent = CrashImage.DurablePresent;
        Reg.Marker = Reg.DurableMarker = CrashImage.DurableMarker;
        Reg.Type = REG_DWORD;
        Reg.Length = sizeof(ULONG);
        CrashAt = 0;
        Crashed = FALSE;
        Recovered(0x100U | Stage);
        Fresh();
        StartStop();
    }

    // Malformed markers remain diagnostic and do not block a new start.
    Fresh();
    Reg.Present = Reg.DurablePresent = TRUE;
    Reg.Type = REG_SZ;
    Reg.Length = sizeof(ULONG);
    Reg.Marker = 0x109U;
    Recovered(MAXULONG);
    Fresh();
    Reg.Present = Reg.DurablePresent = TRUE;
    Reg.Type = REG_DWORD;
    Reg.Length = 2 * sizeof(ULONG);
    Reg.Marker = 0x109U;
    Recovered(MAXULONG);
    Fresh();
    Reg.Present = Reg.DurablePresent = TRUE;
    Reg.Type = REG_DWORD;
    Reg.Length = sizeof(ULONG);
    Reg.Marker = 0;
    StartStop();

    // Registry failures never block a start.
    Fresh();
    KeyFail = TRUE;
    CHECK(Prepare() == STATUS_SUCCESS && Start() == STATUS_SUCCESS && Owner.RadioReady);
    CHECK(Stop() == STATUS_SUCCESS);
    Release();
    CHECK(!Reg.Writes && !Reg.Flushes && !Reg.Opens);
    Fresh();
    SetFail = TRUE;
    CHECK(Prepare() == STATUS_SUCCESS && Start() == STATUS_SUCCESS && Owner.RadioReady);
    CHECK(Stop() == STATUS_SUCCESS);
    Release();
    CHECK(!Reg.Writes && !Reg.Flushes && Reg.Opens && Reg.Opens == Reg.Closes);
    SetFail = FALSE;
    // Above PASSIVE_LEVEL the registry is never opened and nothing is refused.
    unsigned Opens = Reg.Opens;
    ULONG Previous = 1;
    TestIrql = 2;
    BtifAttemptStage(PDO, MtkBtifStageLease);
    BtifAttemptEnd(PDO);
    BtifRecordStart(PDO, MtkBtifStageLease, STATUS_IO_TIMEOUT, 0);
    CHECK(BtifAttemptBegin(PDO, &Previous) == STATUS_SUCCESS && !Previous);
    TestIrql = 0;
    CHECK(Reg.Opens == Opens);
}

int main(void)
{
    Fresh();
    TestQueueCancellation();
    TestHciOwnerQueues();
    Fresh();
    S.DriverStatus = STATUS_INSUFFICIENT_RESOURCES;
    CHECK(DriverEntry(NULL, NULL) == S.DriverStatus && DriverConfig.EvtDriverDeviceAdd == BtifDeviceAdd);
    S.DriverStatus = STATUS_SUCCESS;
    CHECK(DriverEntry(NULL, NULL) == STATUS_SUCCESS);
    S.CreateStatus = STATUS_INSUFFICIENT_RESOURCES;
    CHECK(BtifDeviceAdd(NULL, (void *)1) == S.CreateStatus && !S.Maps);
    S.CreateStatus = STATUS_SUCCESS;
    S.ChildCreateStatus = STATUS_INSUFFICIENT_RESOURCES;
    CHECK(BtifDeviceAdd(NULL, (void *)1) == STATUS_INSUFFICIENT_RESOURCES);
    CHECK(S.DeviceInitFrees == 1 && S.ChildAdds == 1);
    CHECK(Callbacks.EvtDevicePrepareHardware == BtifPrepare && Callbacks.EvtDeviceReleaseHardware == BtifRelease);
    CHECK(Callbacks.EvtDeviceD0Entry == BtifD0Entry && Callbacks.EvtDeviceD0Exit == BtifD0Exit);
    CHECK(Callbacks.EvtDeviceD0EntryPostInterruptsEnabled == BtifD0EntryPostInterruptsEnabled);
    TestResources();
    TestProviderFailures();
    TestDmaResources();
    TestInterrupt();
    TestFaults();
    TestDmaTx();
    TestDmaChannels();
    TestDmaRepeats();
    TestQuietPeer();
    TestVendorStart();
    TestThermal();
    TestSharedRadio();
    TestBackpressure();
    TestWmtDmaSnapshotReadOnly();
    TestModeFailure();
    TestRemoval();
    TestStartAttempt();
    printf("BTIF owner: %u checks passed (PnP, WCN0 access, WMT mode/radio gate and temperature, APDMA TX/RX IRQs, teardown, start attempt marker)\n", Checks);
    return 0;
}
