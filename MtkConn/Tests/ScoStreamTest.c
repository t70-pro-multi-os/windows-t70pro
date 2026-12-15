// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../ScoStream.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

#define RX_REGISTER 0x50140U
#define TX_REGISTER 0x50144U
#define CONTROL 0x50148U
#define SRAM 0x80000U
#define SCO_ASLEEP UINT32_C(0xdeadfeed)
#define RX_BUFFER 0x200U
#define TX_BUFFER 0x500U
#define IRQ UINT32_C(0x80000000)
#define UNDERFLOW UINT32_C(0x00800000)

static struct {
    uint8_t Sram[0x10000];
    uint32_t Control, RxPointer, TxPointer, Commands[2];
    unsigned Width, Reads, Writes, CommandCount;
    bool StuckIrq, ChangeCodec, BadRead;
} Hw;
static MTK_SCO_STREAM Stream;
static unsigned Checks;
#define CHECK(Condition) do { Checks++; assert(Condition); } while (0)

static bool Read(void *Context, uint32_t Address, unsigned Width, uint32_t *Value)
{
    CHECK(Context == &Hw);
    *Value = 0;
    switch (Address) {
    case CONTROL:
        CHECK(Width == 4);
        *Value = Hw.Control;
        return true;
    case RX_REGISTER:
        CHECK(Width == 4);
        *Value = Hw.RxPointer;
        return true;
    case TX_REGISTER:
        CHECK(Width == 4);
        *Value = Hw.TxPointer;
        if (Hw.ChangeCodec)
            Hw.Control = (Hw.Control & ~(3U << 25)) | (2U << 25);
        return true;
    default:
        CHECK(Address >= SRAM && Address <= SRAM + sizeof(Hw.Sram) - Width);
        CHECK(Width == Hw.Width && !(Address % Width));
        Hw.Reads++;
        if (Hw.BadRead) return false;
        for (unsigned Index = 0; Index < Width; Index++)
            *Value |= (uint32_t)Hw.Sram[Address - SRAM + Index] << (8 * Index);
        return true;
    }
}

static bool Write(void *Context, uint32_t Address, unsigned Width, uint32_t Value)
{
    CHECK(Context == &Hw);
    if (Address == CONTROL) {
        CHECK(Width == 4 && Hw.CommandCount < 2);
        Hw.Control = Value | (Hw.StuckIrq ? IRQ : 0);
        Hw.Commands[Hw.CommandCount++] = Value;
    } else {
        CHECK(Address >= SRAM && Address <= SRAM + sizeof(Hw.Sram) - Width);
        CHECK(Width == Hw.Width && !(Address % Width));
        Hw.Writes++;
        for (unsigned Index = 0; Index < Width; Index++)
            Hw.Sram[Address - SRAM + Index] = (uint8_t)(Value >> (8 * Index));
    }
    return true;
}

static const MTK_SCO_STREAM_IO Io = {&Hw, Read, Write};

static void Prepare(unsigned Directions, unsigned Codec, unsigned Width)
{
    memset(&Hw, 0, sizeof(Hw));
    Hw.Width = Width;
    Hw.RxPointer = 0x18080000U | RX_BUFFER;
    Hw.TxPointer = 0x18080000U | TX_BUFFER;
    MtkScoStreamStop(&Stream);
    CHECK(MtkScoStreamStart(&Stream, Directions, Codec));
}

static void Packet(unsigned Profile, uint32_t Bits)
{
    Hw.Control = IRQ | (Profile << 18) | Bits;
    Hw.CommandCount = 0;
}

static void TestProfiles(void)
{
    static const unsigned Payloads[] = {30, 60, 90, 120, 10, 20};
    static const unsigned Slots[] = {6, 3, 2, 1, 18, 9};
    uint8_t Tx[3 * MTK_SCO_TX_BYTES];
    MTK_SCO_RX_BLOCK Rx[6];

    for (unsigned Profile = 0; Profile < 6; Profile++) {
        const unsigned Payload = Payloads[Profile], SlotCount = Slots[Profile];
        const unsigned Size = Payload * SlotCount, Stride = (Payload + 3U) & ~3U;
        const unsigned Width = Payload == Stride ? 4 : 2;
        Prepare(MTK_SCO_RX | MTK_SCO_TX, MTK_SCO_CVSD, Width);
        memset(Hw.Sram + TX_BUFFER, 0xa7, SlotCount * Stride);
        for (unsigned Index = 0; Index < Size; Index++) {
            Tx[Index] = (uint8_t)(Index + 0x13);
            Hw.Sram[RX_BUFFER + Index / Payload * Stride + Index % Payload] = (uint8_t)(Index + 0x21);
        }
        CHECK(MtkScoStreamQueueTx(&Stream, Tx, Size / MTK_SCO_TX_BYTES));
        Packet(Profile, 0x0263ffffU);
        CHECK(MtkScoStreamInterrupt(&Stream, &Io) == MtkScoInterruptReleased);
        CHECK(!Hw.Reads && Hw.Writes == Size / Width && Hw.CommandCount == 1);
        CHECK(Hw.Control == 0x0203ffffU + (Profile << 18));
        CHECK(MtkScoStreamReadRx(&Stream, Rx, NULL, 6) == 0);
        for (unsigned Slot = 0; Slot < SlotCount; Slot++) {
            CHECK(!memcmp(Hw.Sram + TX_BUFFER + Slot * Stride, Tx + Slot * Payload, Payload));
            for (unsigned Pad = Payload; Pad < Stride; Pad++)
                CHECK(Hw.Sram[TX_BUFFER + Slot * Stride + Pad] == 0xa7);
        }

        Packet(Profile, 0x0203ffffU);
        CHECK(MtkScoStreamInterrupt(&Stream, &Io) == MtkScoInterruptReleased);
        CHECK(Hw.Reads == Size / Width && Hw.Writes == Size / Width && Hw.CommandCount == 2);
        CHECK(!(Hw.Commands[0] & (IRQ | UNDERFLOW)) && (Hw.Commands[1] & UNDERFLOW));
        CHECK(MtkScoStreamReadRx(&Stream, Rx, NULL, 6) == Size / MTK_SCO_RX_BYTES);
        for (unsigned Index = 0; Index < Size; Index++) {
            CHECK(Rx[Index / MTK_SCO_RX_BYTES].Valid == 1);
            CHECK(Rx[Index / MTK_SCO_RX_BYTES].Data[Index % MTK_SCO_RX_BYTES] == (uint8_t)(Index + 0x21));
        }
    }
}

static void TestInvalidAndSleeping(void)
{
    uint8_t Tx[3 * MTK_SCO_TX_BYTES] = {0};
    MTK_SCO_RX_BLOCK Rx[6];
    Prepare(MTK_SCO_RX | MTK_SCO_TX, MTK_SCO_CVSD, 4);
    CHECK(MtkScoStreamInterrupt(&Stream, &Io) == MtkScoInterruptNone && !Hw.CommandCount);
    Hw.Control = SCO_ASLEEP;
    CHECK(MtkScoStreamInterrupt(&Stream, &Io) == MtkScoInterruptFault && !Hw.CommandCount);
    Packet(7,0x11600000U);
    CHECK(MtkScoStreamInterrupt(&Stream, &Io) == MtkScoInterruptReleased &&
          !Hw.Reads && !Hw.Writes && Hw.CommandCount == 2);
    CHECK((Hw.Commands[0] & (IRQ | UNDERFLOW)) == (IRQ | UNDERFLOW));
    CHECK(!(Hw.Commands[1] & IRQ) && (Hw.Commands[1] & UNDERFLOW));

    CHECK(MtkScoStreamQueueTx(&Stream, Tx, 3));
    Packet(1, 2U << 25); // A different air codec leaves our buffers alone.
    CHECK(MtkScoStreamInterrupt(&Stream, &Io) == MtkScoInterruptReleased &&
          !Hw.Reads && !Hw.Writes && Stream.TxCount == 3);

    Hw.RxPointer = SCO_ASLEEP;
    Hw.ChangeCodec = true; // Firmware changed codec between the header and TX.
    Packet(1, 1U << 25);
    CHECK(MtkScoStreamInterrupt(&Stream, &Io) == MtkScoInterruptReleased &&
          !Hw.Reads && !Hw.Writes && Stream.TxCount == 3);
    Hw.ChangeCodec = false;
    Packet(1, 1U << 25);
    CHECK(MtkScoStreamInterrupt(&Stream, &Io) == MtkScoInterruptReleased &&
          !Hw.Reads && Hw.Writes == 45 && !Stream.TxCount);

    Hw.RxPointer = RX_BUFFER;
    Hw.TxPointer = 0xfffcU; // The batch would cross the SRAM window.
    CHECK(MtkScoStreamQueueTx(&Stream, Tx, 3));
    Packet(1, (1U << 25) | 3U);
    CHECK(MtkScoStreamInterrupt(&Stream, &Io) == MtkScoInterruptReleased &&
          Hw.Reads == 45 && Hw.Writes == 45 && Stream.TxCount == 3);
    CHECK(MtkScoStreamReadRx(&Stream, Rx, NULL, 6) == 6);
    CHECK(Rx[0].Valid && Rx[1].Valid && Rx[2].Valid && Rx[3].Valid && !Rx[4].Valid && !Rx[5].Valid);

    Packet(1, 1U << 25);
    Hw.BadRead = true;
    CHECK(MtkScoStreamInterrupt(&Stream, &Io) == MtkScoInterruptFault && !Hw.CommandCount);
    Hw.BadRead = false;
    Hw.StuckIrq = true;
    Packet(1, 1U << 25);
    CHECK(MtkScoStreamInterrupt(&Stream, &Io) == MtkScoInterruptFault && Hw.CommandCount == 1);
    MtkScoStreamStop(&Stream); // owner masks the source and withdraws the lease
    CHECK(MtkScoStreamReadRx(&Stream, Rx, NULL, 6) == 0);
    CHECK(!MtkScoStreamQueueTx(&Stream, Tx, 3));
}

static void TestQueueWrap(void)
{
    uint8_t Tx[MTK_SCO_TX_QUEUE * MTK_SCO_TX_BYTES];
    MTK_SCO_RX_BLOCK Rx[MTK_SCO_RX_QUEUE];
    Prepare(MTK_SCO_RX | MTK_SCO_TX, MTK_SCO_MSBC, 4);
    for (unsigned Index = 0; Index < MTK_SCO_TX_QUEUE; ++Index)
        memset(Tx + Index * MTK_SCO_TX_BYTES, (int)(Index + 1), MTK_SCO_TX_BYTES);
    CHECK(MtkScoStreamQueueTx(&Stream, Tx, MTK_SCO_TX_QUEUE));
    CHECK(!MtkScoStreamQueueTx(&Stream, Tx, 1));

    for (unsigned Cycle = 0; Cycle < 7; Cycle++) {
        Packet(1, (2U << 25) | 7U);
        CHECK(MtkScoStreamInterrupt(&Stream, &Io) == MtkScoInterruptReleased);
        for (unsigned Index = 0; Index < 3; Index++)
            CHECK(Hw.Sram[TX_BUFFER + Index * MTK_SCO_TX_BYTES] == (Cycle * 3 + Index) % 18 + 1);
        if (Cycle == 0) CHECK(MtkScoStreamQueueTx(&Stream, Tx, 3));
    }
    CHECK(!Stream.TxCount && Stream.RxCount == 36);
    for (unsigned Cycle = 0; Cycle < 5; Cycle++) {
        Packet(1, (2U << 25) | 7U);
        CHECK(MtkScoStreamInterrupt(&Stream, &Io) == MtkScoInterruptReleased);
    }
    CHECK(Stream.RxCount == 60);
    CHECK(MtkScoStreamReadRx(&Stream, Rx, NULL, 18) == 18);
    Packet(1, (2U << 25) | 7U);
    CHECK(MtkScoStreamInterrupt(&Stream, &Io) == MtkScoInterruptReleased);
    uint32_t Epochs[MTK_SCO_RX_QUEUE];
    CHECK(MtkScoStreamReadRx(&Stream, Rx, Epochs, MTK_SCO_RX_QUEUE) == 48);
    for (unsigned Index = 0; Index < 48; ++Index)
        CHECK(Epochs[Index] == (Index < 42 ? 0U : 1U));
    CHECK(MtkScoStreamReadRx(&Stream, Rx, NULL, 1) == 0);
}

int main(void)
{
    CHECK(!MtkScoStreamStart(&Stream, 0, MTK_SCO_CVSD));
    CHECK(!MtkScoStreamStart(&Stream, MTK_SCO_RX, 3));
    TestProfiles();
    TestInvalidAndSleeping();
    TestQueueWrap();
    printf("SCO stream: %u checks passed (mocked SRAM, codec, queues and IRQ)\n", Checks);
}
