// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "SdDma.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

#define CHECK(Condition) do { ++Checks; assert(Condition); } while (0)

static unsigned Checks;
static uint8_t Table[MTK_SD_DMA_TABLE_BYTES];

static uint32_t
Le32(const uint8_t *Bytes)
{
    return Bytes[0] | (uint32_t)Bytes[1] << 8 |
           (uint32_t)Bytes[2] << 16 | (uint32_t)Bytes[3] << 24;
}

static void
CheckDescriptor(const uint8_t *Bytes, uint32_t Flags, uint32_t Next,
                uint32_t Address, uint32_t Length)
{
    unsigned Sum = 0;
    for (unsigned Index = 0; Index < 16; ++Index) {
        Sum += Bytes[Index];
    }
    CHECK((Sum & 0xff) == 0xff);
    CHECK((Le32(Bytes) & ~0xff00U) == Flags);
    CHECK(Le32(Bytes + 4) == Next);
    CHECK(Le32(Bytes + 8) == Address);
    CHECK(Le32(Bytes + 12) == Length);
}

static void
CheckChain(void)
{
    const MTK_SD_DMA_SEGMENT Segments[] = {
        {0x40000, 0x10000}, {0x81000, 0x200}, {0xfffffe00, 0x200}
    };
    memset(Table, 0x5a, sizeof(Table));
    CHECK(MtkSdBuildDmaChain(Table, sizeof(Table), 0x12000, Segments, 3, 0x10400));
    CheckDescriptor(Table, 3, 0x1201c, 0x12038, 0);
    for (unsigned Index = 16; Index < 56; ++Index) {
        CHECK(Table[Index] == 0);
    }
    CheckDescriptor(Table + 56, 0, 0x12048, 0x40000, 0x10000);
    CheckDescriptor(Table + 72, 0, 0x12058, 0x81000, 0x200);
    CheckDescriptor(Table + 88, 1, 0, 0xfffffe00, 0x200);
    for (size_t Index = 104; Index < sizeof(Table); ++Index) {
        CHECK(Table[Index] == 0x5a);
    }

    const MTK_SD_DMA_SEGMENT Edge = {0x80000, 4};
    CHECK(MtkSdBuildDmaChain(Table, 72, 0xffffffb8, &Edge, 1, 4));
    CheckDescriptor(Table, 3, 0xffffffd4, 0xfffffff0, 0);
    CheckDescriptor(Table + 56, 1, 0, 0x80000, 4);

    const MTK_SD_DMA_SEGMENT Adjacent[] = {{0x10000 - 4, 4}, {0x10000 + 88, 4}};
    CHECK(MtkSdBuildDmaChain(Table, 88, 0x10000, Adjacent, 2, 8));
    CheckDescriptor(Table + 56, 0, 0x10048, 0xfffc, 4);
    CheckDescriptor(Table + 72, 1, 0, 0x10058, 4);

    /* One segment is one descriptor up to the 24-bit length field
     * (mtk-mmc.c:916-918, max_seg_size 4751-4752), never cut inside a block. */
    MTK_SD_DMA_SEGMENT Large = {0x10000000, 0xfffffc};
    CHECK(MtkSdBuildDmaChain(Table, 72, 0x10000, &Large, 1, Large.Length));
    CheckDescriptor(Table + 56, 1, 0, 0x10000000, 0xfffffc);
    Large.Length += 4;
    uint8_t Previous[sizeof(Table)];
    memcpy(Previous, Table, sizeof(Table));
    CHECK(!MtkSdBuildDmaChain(Table, sizeof(Table), 0x10000, &Large, 1, Large.Length));
    CHECK(memcmp(Previous, Table, sizeof(Table)) == 0);

    static MTK_SD_DMA_SEGMENT Pages[MTK_SD_DMA_MAX_DESCRIPTORS + 1];
    for (unsigned Index = 0; Index <= MTK_SD_DMA_MAX_DESCRIPTORS; ++Index) {
        Pages[Index] = (MTK_SD_DMA_SEGMENT){0x20000000 + Index * 0x2000, 0x1000};
    }
    CHECK(MtkSdBuildDmaChain(Table, sizeof(Table), 0x10000, Pages, 1024, 1024 * 0x1000));
    for (unsigned Index = 0; Index < 1024; ++Index) {
        uint32_t Offset = 56 + 16 * Index;
        bool Last = Index == 1023;
        CheckDescriptor(Table + Offset, Last, Last ? 0 : 0x10000 + Offset + 16,
                        0x20000000 + Index * 0x2000, 0x1000);
    }
    memcpy(Previous, Table, sizeof(Table));
    Pages[1023].Address = 0x10000 + 56 + 1024 * 16 - 1;
    CHECK(!MtkSdBuildDmaChain(Table, sizeof(Table), 0x10000, Pages, 1024, 1024 * 0x1000));
    CHECK(memcmp(Previous, Table, sizeof(Table)) == 0);
    CHECK(!MtkSdBuildDmaChain(Table, sizeof(Table), 0x10000, Pages, 1025, 1025 * 0x1000));
    CHECK(memcmp(Previous, Table, sizeof(Table)) == 0);
}

static void
CheckInvalidChain(void)
{
    const struct {
        uint64_t TableAddress;
        size_t TableBytes;
        uint64_t Address;
        uint32_t Length;
        uint32_t Expected;
    } Cases[] = {
        {0x10000, 71, 0x20000, 4, 4},
        {0x10001, 72, 0x20000, 4, 4},
        {0xfffffffbc, 72, 0x20000, 4, 4},
        {0x1000000000, 72, 0x20000, 4, 4},
        {0x10000, 72, 0x20001, 4, 4},
        {0x10000, 72, 0x20000, 0, 0},
        {0x10000, 72, 0x20000, 3, 3},
        {0x10000, 72, 0xffffffffc, 8, 8},
        {0x10000, 72, 0x1000000000, 4, 4},
        {0x10000, 72, 0x20000, 4, 0},
        {0x10000, 72, 0x20000, 4, 8},
        {0x10000, 72, 0x20000, 8, 4},
        {0x10000, 72, 0x10044, 4, 4},
        {0x10000, 72, 0xfffc, 8, 8},
        {0x10000, 72, 0x10000, 4, 4},
    };
    uint8_t Original[sizeof(Table)];
    memset(Table, 0x5a, sizeof(Table));
    memcpy(Original, Table, sizeof(Table));
    for (unsigned Index = 0; Index < sizeof(Cases) / sizeof(Cases[0]); ++Index) {
        MTK_SD_DMA_SEGMENT Segment = {Cases[Index].Address, Cases[Index].Length};
        CHECK(!MtkSdBuildDmaChain(Table, Cases[Index].TableBytes, Cases[Index].TableAddress,
                                     &Segment, 1, Cases[Index].Expected));
        CHECK(memcmp(Original, Table, sizeof(Table)) == 0);
    }
    const MTK_SD_DMA_SEGMENT Segment = {0x20000, 4};
    CHECK(!MtkSdBuildDmaChain(NULL, 72, 0x10000, &Segment, 1, 4));
    CHECK(!MtkSdBuildDmaChain(Table, 72, 0x10000, NULL, 1, 4));
    CHECK(!MtkSdBuildDmaChain(Table, 72, 0x10000, &Segment, 0, 4));
    CHECK(!MtkSdBuildDmaChain(Table, 72, 0x10000, &Segment, 1025, 4));
    const MTK_SD_DMA_SEGMENT BadSecond[] = {{0x20000, 4}, {0x30000, 0}};
    CHECK(!MtkSdBuildDmaChain(Table, 88, 0x10000, BadSecond, 2, 4));
    CHECK(memcmp(Original, Table, sizeof(Table)) == 0);
}

enum {
    Config = 0x000,
    Interrupt = 0x00c,
    AddressHigh = 0x08c,
    Address = 0x090,
    Control = 0x098,
    DmaConfig = 0x09c,
    Active = 1,
    Start = 1,
    Stop = 2,
    CommandIrq = 0x100,
    DataIrqs = 0xed000,
};

typedef struct {
    uint32_t Registers[40];
    unsigned Writes;
    unsigned Fences;
    unsigned Starts;
    unsigned Stops;
    uint32_t EventsOnInactive;
} MSDC_MOCK;

static uint32_t
ReadMock(void *Context, uint32_t Offset)
{
    MSDC_MOCK *Mock = Context;
    CHECK(Offset / 4 < 40);
    uint32_t Value = Mock->Registers[Offset / 4];
    if (Offset == DmaConfig && (Value & Active) == 0) {
        Mock->Registers[Interrupt / 4] |= Mock->EventsOnInactive;
        Mock->EventsOnInactive = 0;
    }
    return Value;
}

static void
WriteMock(void *Context, uint32_t Offset, uint32_t Value)
{
    MSDC_MOCK *Mock = Context;
    ++Mock->Writes;
    switch (Offset) {
    case Interrupt:
        CHECK((Value & ~DataIrqs) == 0);
        Mock->Registers[Interrupt / 4] &= ~Value;
        return;
    case Control:
        if (Value & Start) {
            CHECK((Mock->Registers[DmaConfig / 4] & Active) == 0);
            CHECK((Value & 0x7100) == 0x6100);
            CHECK(Mock->Fences > Mock->Starts);
            ++Mock->Starts;
            Mock->Registers[DmaConfig / 4] |= Active;
            Value &= ~Start;
        }
        Mock->Stops += (Value & Stop) != 0;
        break;
    case Config:
    case AddressHigh:
    case Address:
    case DmaConfig:
        break;
    default:
        CHECK(false);
    }
    Mock->Registers[Offset / 4] = Value;
}

static void
FenceMock(void *Context)
{
    MSDC_MOCK *Mock = Context;
    ++Mock->Fences;
}

static MTK_SD_DMA_RESULT
Arm(MTK_SD_DMA *Transfer, MSDC_MOCK *Mock)
{
    const MTK_SD_DMA_IO Io = {Mock, ReadMock, WriteMock, FenceMock};
    const MTK_SD_DMA_SEGMENT Segment = {0x40000, 512};
    return MtkSdArmDma(Transfer, &Io, Table, sizeof(Table), 0x12000, &Segment, 1, 512);
}

static void
CheckArming(void)
{
    MSDC_MOCK Mock = {0};
    MTK_SD_DMA Transfer = {0};
    CHECK(Arm(&Transfer, &Mock) == MtkSdDmaUnavailable);
    Mock.Registers[Config / 4] = 0xd;
    CHECK(Arm(&Transfer, &Mock) == MtkSdDmaUnavailable);
    Mock.Registers[Config / 4] = 0x40009;
    Mock.Registers[DmaConfig / 4] = Active;
    CHECK(Arm(&Transfer, &Mock) == MtkSdDmaUnavailable);
    Mock.Registers[DmaConfig / 4] = 0;
    Mock.Registers[Control / 4] = Stop;
    CHECK(Arm(&Transfer, &Mock) == MtkSdDmaUnavailable);
    CHECK(Mock.Writes == 0);

    Mock.Registers[DmaConfig / 4] = 1U << 13;
    Mock.Registers[Control / 4] = 0x8425;
    Mock.Registers[AddressHigh / 4] = 0x5f;
    Mock.Registers[Interrupt / 4] = CommandIrq | DataIrqs;
    CHECK(Arm(&Transfer, &Mock) == MtkSdDmaReady);
    CHECK(Transfer.Phase == MtkSdDmaArmed);
    CHECK(Mock.Registers[Config / 4] == 0x40001);
    CHECK(Mock.Registers[DmaConfig / 4] == 0x2002);
    CHECK(Mock.Registers[Control / 4] == 0xe520);
    CHECK(Mock.Registers[AddressHigh / 4] == 0x50);
    CHECK(Mock.Registers[Address / 4] == 0x12000);
    CHECK(Mock.Registers[Interrupt / 4] == CommandIrq);
    CHECK(Mock.Writes == 6 && Mock.Starts == 0 && Mock.Fences == 0);
    CHECK(Arm(&Transfer, &Mock) == MtkSdDmaUnavailable);
    CHECK(MtkSdUpdateDma(&Transfer, 0, (MTK_SD_DMA_STOP)-1) == MtkSdDmaInvalid);
    CHECK(MtkSdUpdateDma(&Transfer, 0, MtkSdDmaKeepRunning) == MtkSdDmaPending);
    CHECK(MtkSdUpdateDma(&Transfer, 0, MtkSdDmaCancel) == MtkSdDmaCanceled);
    CHECK(Transfer.Phase == MtkSdDmaIdle);
    CHECK(MtkSdUpdateDma(&Transfer, 0, MtkSdDmaKeepRunning) == MtkSdDmaReady);
    CHECK(MtkSdStartDma(&Transfer) == MtkSdDmaInvalid);
    CHECK(Mock.Writes == 6 && Mock.Starts == 0 && Mock.Stops == 0);
}

static void
CheckBeforeStart(void)
{
    MSDC_MOCK Mock = {0};
    MTK_SD_DMA Transfer = {0};
    Mock.Registers[Config / 4] = 1;

    CHECK(Arm(&Transfer, &Mock) == MtkSdDmaReady);
    Mock.Registers[Control / 4] = UINT32_MAX;
    CHECK(MtkSdStartDma(&Transfer) == MtkSdDmaUnavailable && Mock.Starts == 0);
    Mock.Registers[Interrupt / 4] = UINT32_MAX;
    CHECK(MtkSdUpdateDma(&Transfer, 0, MtkSdDmaKeepRunning) == MtkSdDmaUnavailable);
    CHECK(Transfer.Phase == MtkSdDmaIdle && Mock.Writes == 6);

    Mock.Registers[Control / 4] = 0;
    Mock.Registers[Interrupt / 4] = 0;
    CHECK(Arm(&Transfer, &Mock) == MtkSdDmaReady);
    Mock.Registers[Interrupt / 4] = MTK_SD_DMA_IRQ_COMPLETE | MTK_SD_DMA_IRQ_TIMEOUT;
    CHECK(MtkSdUpdateDma(&Transfer, 0, MtkSdDmaKeepRunning) == MtkSdDmaTimeout);
    CHECK(Transfer.Phase == MtkSdDmaIdle && Mock.Starts == 0 && Mock.Stops == 0);
}

static void
CheckStop(uint32_t Events, MTK_SD_DMA_STOP Reason, uint32_t LateEvents, MTK_SD_DMA_RESULT Expected)
{
    MSDC_MOCK Mock = {0};
    MTK_SD_DMA Transfer = {0};
    Mock.Registers[Config / 4] = 9;
    CHECK(Arm(&Transfer, &Mock) == MtkSdDmaReady);
    CHECK(MtkSdStartDma(&Transfer) == MtkSdDmaPending);
    CHECK(MtkSdUpdateDma(&Transfer, CommandIrq, MtkSdDmaKeepRunning) == MtkSdDmaPending);
    CHECK(Transfer.Phase == MtkSdDmaRunning && Mock.Stops == 0);
    Mock.Registers[Interrupt / 4] = CommandIrq;
    CHECK(MtkSdUpdateDma(&Transfer, Events, Reason) == MtkSdDmaPending);
    CHECK(Transfer.Phase == MtkSdDmaDraining && Mock.Stops == 1);
    CHECK(Mock.Registers[Interrupt / 4] == CommandIrq);
    CHECK(MtkSdStartDma(&Transfer) == MtkSdDmaInvalid);
    CHECK(Arm(&Transfer, &Mock) == MtkSdDmaUnavailable);

    Mock.Registers[DmaConfig / 4] &= ~Active;
    CHECK(MtkSdUpdateDma(&Transfer, 0, MtkSdDmaKeepRunning) == MtkSdDmaPending);
    CHECK(Mock.Fences == 1);
    Mock.Registers[Control / 4] &= ~Stop;
    Mock.Registers[DmaConfig / 4] |= Active;
    CHECK(MtkSdUpdateDma(&Transfer, 0, MtkSdDmaKeepRunning) == MtkSdDmaPending);
    Mock.Registers[DmaConfig / 4] &= ~Active;
    Mock.EventsOnInactive = LateEvents;
    CHECK(MtkSdUpdateDma(&Transfer, 0, MtkSdDmaKeepRunning) == Expected);
    CHECK(Transfer.Phase == MtkSdDmaIdle && Mock.Fences == 2 && Mock.Stops == 1);
    CHECK(Mock.Registers[Interrupt / 4] == CommandIrq);
    CHECK(MtkSdUpdateDma(&Transfer, Events, Reason) == MtkSdDmaReady);

    Mock.Registers[Interrupt / 4] |= 1U << 15;
    CHECK(Arm(&Transfer, &Mock) == MtkSdDmaReady);
    CHECK(MtkSdStartDma(&Transfer) == MtkSdDmaPending);
    CHECK(MtkSdUpdateDma(&Transfer, 0, MtkSdDmaKeepRunning) == MtkSdDmaPending);
    Mock.Registers[Interrupt / 4] |= 1U << 12;
    CHECK(MtkSdUpdateDma(&Transfer, 0, MtkSdDmaKeepRunning) == MtkSdDmaPending);
    Mock.Registers[DmaConfig / 4] &= ~Active;
    Mock.Registers[Control / 4] &= ~Stop;
    CHECK(MtkSdUpdateDma(&Transfer, 0, MtkSdDmaKeepRunning) == MtkSdDmaComplete);
    CHECK(Mock.Fences == 4 && Mock.Stops == 2 && Mock.Starts == 2);
}

static void
CheckCancelAfterComplete(void)
{
    MSDC_MOCK Mock = {0};
    MTK_SD_DMA Transfer = {0};
    Mock.Registers[Config / 4] = 1;
    CHECK(Arm(&Transfer, &Mock) == MtkSdDmaReady);
    CHECK(MtkSdStartDma(&Transfer) == MtkSdDmaPending);
    CHECK(MtkSdUpdateDma(&Transfer, 1U << 12, MtkSdDmaKeepRunning) == MtkSdDmaPending);
    CHECK(MtkSdUpdateDma(&Transfer, 0, MtkSdDmaCancel) == MtkSdDmaPending);
    Mock.Registers[DmaConfig / 4] &= ~Active;
    Mock.Registers[Control / 4] &= ~Stop;
    CHECK(MtkSdUpdateDma(&Transfer, 0, MtkSdDmaKeepRunning) == MtkSdDmaCanceled);
    CHECK(Mock.Stops == 1);
    CHECK(MtkSdUpdateDma(&Transfer, 0, MtkSdDmaCancel) == MtkSdDmaReady);
}

/* The largest dump transfer, 64 KiB from the middle of a page over pages
 * that are not adjacent, fits one dump descriptor buffer; so does one run. */
static void
CheckDumpChain(void)
{
    MTK_SD_DMA_SEGMENT Pages[MTK_SD_DUMP_BYTES / 0x1000U + 1U];
    const size_t Count = sizeof(Pages) / sizeof(Pages[0]);
    const MTK_SD_DMA_SEGMENT Run = {0x200000, MTK_SD_DUMP_BYTES};
    uint32_t Bytes = 0;

    for (size_t Index = 0; Index < Count; ++Index) {
        Pages[Index].Address = 0x800000 + Index * 0x3000U + (Index == 0 ? 0x200U : 0);
        Pages[Index].Length = Index == 0 ? 0xe00U : Index == Count - 1 ? 0x200U : 0x1000U;
        Bytes += Pages[Index].Length;
    }
    CHECK(Bytes == MTK_SD_DUMP_BYTES && Count == MTK_SD_DUMP_DESCRIPTORS);
    memset(Table, 0x5a, sizeof(Table));
    CHECK(MtkSdBuildDmaChain(Table, MTK_SD_DUMP_TABLE_BYTES, 0x40000000, Pages, Count, Bytes));
    CheckDescriptor(Table + 56 + 16 * (Count - 1), 1, 0, Pages[Count - 1].Address, 0x200);
    for (size_t Index = MTK_SD_DUMP_TABLE_BYTES; Index < sizeof(Table); ++Index) {
        CHECK(Table[Index] == 0x5a);
    }
    CHECK(MtkSdBuildDmaChain(Table, MTK_SD_DUMP_TABLE_BYTES, 0x40000000, &Run, 1, MTK_SD_DUMP_BYTES));
    CheckDescriptor(Table + 56, 1, 0, 0x200000, MTK_SD_DUMP_BYTES);
    /* A descriptor buffer smaller than the chain is refused untouched. */
    memset(Table, 0x5a, sizeof(Table));
    CHECK(!MtkSdBuildDmaChain(Table, 56 + 16 * (Count - 1), 0x40000000, Pages, Count, Bytes));
    CHECK(Table[0] == 0x5a && Table[56] == 0x5a);
}

/* MSDC FIFO model: RXDATA pops Rx, TXDATA appends to Tx (TxHeld bytes
 * already waiting), FIFOCS reports both counts. */
typedef struct {
    uint32_t Int;
    uint8_t Rx[512];
    uint32_t RxBytes, RxRead;
    uint8_t Tx[512];
    uint32_t TxBytes, TxHeld;
    unsigned Reads;
    bool Dead;
} FIFO_MOCK;

static uint32_t
ReadFifo(void *Context, uint32_t Offset)
{
    FIFO_MOCK *Mock = Context;
    ++Mock->Reads;
    if (Mock->Dead) {
        return UINT32_MAX;
    }
    if (Offset == Interrupt) {
        return Mock->Int;
    }
    if (Offset == MTK_SD_FIFO_STATUS) {
        uint32_t Rx = Mock->RxBytes - Mock->RxRead;
        return (Rx > MTK_SD_FIFO_BYTES ? MTK_SD_FIFO_BYTES : Rx) | (Mock->TxHeld << 16);
    }
    CHECK(Offset == MTK_SD_FIFO_RX && Mock->RxRead + 4 <= Mock->RxBytes);
    uint32_t Word = Le32(Mock->Rx + Mock->RxRead);
    Mock->RxRead += 4;
    return Word;
}

static void
WriteFifo(void *Context, uint32_t Offset, uint32_t Value)
{
    FIFO_MOCK *Mock = Context;
    if (Offset == Interrupt) {
        CHECK((Value & ~0xd000U) == 0);
        Mock->Int &= ~Value;
        return;
    }
    CHECK(Offset == MTK_SD_FIFO_TX && Mock->TxBytes + 4 <= sizeof(Mock->Tx));
    for (unsigned Index = 0; Index < 4; ++Index) {
        Mock->Tx[Mock->TxBytes + Index] = (uint8_t)(Value >> (8 * Index));
    }
    Mock->TxBytes += 4;
}

static void
CheckFifo(void)
{
    FIFO_MOCK Mock;
    const MTK_SD_DMA_IO Io = {&Mock, ReadFifo, WriteFifo, FenceMock};
    uint8_t Buffer[1 + 512 + 1];
    MTK_SD_FIFO Fifo;

    /* A 64-byte read whose completion comes before its last words. */
    memset(&Mock, 0, sizeof(Mock));
    for (unsigned Index = 0; Index < 64; ++Index) {
        Mock.Rx[Index] = (uint8_t)(Index * 7 + 1);
    }
    memset(Buffer, 0xcc, sizeof(Buffer));
    Fifo = (MTK_SD_FIFO){Buffer + 1, 64, 0, 0, false, false};
    CHECK(MtkSdServiceFifo(&Fifo, &Io) == MtkSdDmaPending && Fifo.Offset == 0);
    Mock.RxBytes = 30; // only whole words leave the FIFO
    Mock.Int = 1U << 12;
    CHECK(MtkSdServiceFifo(&Fifo, &Io) == MtkSdDmaPending && Fifo.Offset == 28 && Fifo.Complete);
    CHECK(Mock.Int == 0 && Fifo.DrainPolls == 1);
    Mock.RxBytes = 64;
    CHECK(MtkSdServiceFifo(&Fifo, &Io) == MtkSdDmaComplete && Fifo.Offset == 64);
    CHECK(memcmp(Buffer + 1, Mock.Rx, 64) == 0 && Buffer[0] == 0xcc && Buffer[65] == 0xcc);
    /* More bytes than the phase has left is a controller fault, not an overrun. */
    memset(&Mock, 0, sizeof(Mock));
    Mock.RxBytes = 12;
    Fifo = (MTK_SD_FIFO){Buffer + 1, 8, 0, 0, false, false};
    CHECK(MtkSdServiceFifo(&Fifo, &Io) == MtkSdDmaHardwareError && Fifo.Offset == 0 && Mock.RxRead == 0);
    /* Words that never come end the phase after the drain bound. */
    memset(&Mock, 0, sizeof(Mock));
    Mock.RxBytes = 4;
    Mock.Int = 1U << 12;
    Fifo = (MTK_SD_FIFO){Buffer + 1, 8, 0, 0, false, false};
    MTK_SD_DMA_RESULT Result = MtkSdDmaPending;
    unsigned Polls = 0;
    while (Result == MtkSdDmaPending && Polls < 2 * MTK_SD_FIFO_DRAIN_POLLS) {
        Result = MtkSdServiceFifo(&Fifo, &Io);
        ++Polls;
    }
    CHECK(Result == MtkSdDmaHardwareError && Polls == MTK_SD_FIFO_DRAIN_POLLS && Fifo.Offset == 4);
    /* Data timeout and CRC. */
    memset(&Mock, 0, sizeof(Mock));
    Mock.Int = (1U << 12) | (1U << 14);
    Fifo = (MTK_SD_FIFO){Buffer + 1, 8, 0, 0, false, false};
    CHECK(MtkSdServiceFifo(&Fifo, &Io) == MtkSdDmaTimeout && Mock.Int == 0);
    Mock.Int = 1U << 15;
    CHECK(MtkSdServiceFifo(&Fifo, &Io) == MtkSdDmaCrcError && Mock.Int == 0);
    Mock.Dead = true;
    CHECK(MtkSdServiceFifo(&Fifo, &Io) == MtkSdDmaUnavailable);

    /* A 512-byte write fills the free FIFO space, never past the payload. */
    memset(&Mock, 0, sizeof(Mock));
    for (unsigned Index = 0; Index < 512; ++Index) {
        Buffer[1 + Index] = (uint8_t)(Index ^ 0xa5);
    }
    Mock.TxHeld = 100;
    Fifo = (MTK_SD_FIFO){Buffer + 1, 512, 0, 0, true, false};
    CHECK(MtkSdServiceFifo(&Fifo, &Io) == MtkSdDmaPending && Mock.TxBytes == 28);
    Mock.TxHeld = MTK_SD_FIFO_BYTES;
    CHECK(MtkSdServiceFifo(&Fifo, &Io) == MtkSdDmaPending && Mock.TxBytes == 28);
    Mock.TxHeld = 0;
    for (unsigned Pass = 0; Pass < 4; ++Pass) {
        CHECK(MtkSdServiceFifo(&Fifo, &Io) == MtkSdDmaPending);
    }
    CHECK(Mock.TxBytes == 512 && Fifo.Offset == 512);
    Mock.Int = 1U << 12;
    CHECK(MtkSdServiceFifo(&Fifo, &Io) == MtkSdDmaComplete && memcmp(Mock.Tx, Buffer + 1, 512) == 0);

    /* Malformed phases are refused before any register access. */
    const unsigned Reads = Mock.Reads;
    Fifo = (MTK_SD_FIFO){Buffer + 1, 6, 0, 0, false, false};
    CHECK(MtkSdServiceFifo(&Fifo, &Io) == MtkSdDmaInvalid);
    Fifo = (MTK_SD_FIFO){Buffer + 1, 8, 12, 0, false, false};
    CHECK(MtkSdServiceFifo(&Fifo, &Io) == MtkSdDmaInvalid);
    Fifo = (MTK_SD_FIFO){NULL, 8, 0, 0, false, false};
    CHECK(MtkSdServiceFifo(&Fifo, &Io) == MtkSdDmaInvalid);
    CHECK(MtkSdServiceFifo(NULL, &Io) == MtkSdDmaInvalid && Mock.Reads == Reads);
}

int
main(void)
{
    CheckChain();
    CheckDumpChain();
    CheckFifo();
    CheckInvalidChain();
    CheckArming();
    CheckBeforeStart();
    CheckStop(1U << 12, MtkSdDmaKeepRunning, 0, MtkSdDmaComplete);
    CheckStop((1U << 12) | (1U << 15), MtkSdDmaKeepRunning, 0, MtkSdDmaCrcError);
    CheckStop(1U << 12, MtkSdDmaKeepRunning, 1U << 15, MtkSdDmaCrcError);
    CheckStop(1U << 14, MtkSdDmaKeepRunning, 0, MtkSdDmaTimeout);
    CheckStop(0, MtkSdDmaDeadline, 0, MtkSdDmaTimeout);
    CheckStop(0, MtkSdDmaCancel, 0, MtkSdDmaCanceled);
    CheckStop(1U << 17, MtkSdDmaKeepRunning, 0, MtkSdDmaHardwareError);
    CheckStop(1U << 18, MtkSdDmaKeepRunning, 0, MtkSdDmaHardwareError);
    CheckStop(1U << 19, MtkSdDmaKeepRunning, 0, MtkSdDmaHardwareError);
    CheckCancelAfterComplete();
    printf("MSDC DMA: %u checks passed\n", Checks);
    return 0;
}
