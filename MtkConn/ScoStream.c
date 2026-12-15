// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "ScoStream.h"
#include "ScoPacket.h"
#include <string.h>

#define SCO_RX_POINTER 0x50140U
#define SCO_TX_POINTER 0x50144U
#define SCO_CONTROL 0x50148U
#define SCO_SRAM 0x80000U
#define SCO_ASLEEP UINT32_C(0xdeadfeed)
#define SCO_INTERRUPT UINT32_C(0x80000000)
#define SCO_PROFILE UINT32_C(0x001c0000)
#define SCO_UNDERFLOW UINT32_C(0x00800000)
#define SCO_CLEAR UINT32_C(0x81600000)
#define SCO_BATCH_BYTES 180U

bool MtkScoStreamStart(MTK_SCO_STREAM *Stream, unsigned Directions, unsigned Codec)
{
    if (!Stream || Stream->Directions || !Directions || (Directions & ~(MTK_SCO_RX | MTK_SCO_TX)) ||
        (Codec != MTK_SCO_CVSD && Codec != MTK_SCO_MSBC))
        return false;
    Stream->Directions = Directions;
    Stream->Codec = Codec;
    Stream->TxHead = Stream->TxCount = Stream->RxHead = Stream->RxCount = 0;
    Stream->TxBytesCopied = 0;
    Stream->RxEpoch = 0;
    Stream->FirstRx = true;
    return true;
}

void MtkScoStreamStop(MTK_SCO_STREAM *Stream)
{
    if (!Stream) return;
    Stream->Directions = Stream->Codec = 0;
    Stream->TxHead = Stream->TxCount = Stream->RxHead = Stream->RxCount = 0;
    Stream->TxBytesCopied = 0;
    Stream->FirstRx = false;
}

void MtkScoStreamResetDirections(MTK_SCO_STREAM *Stream, unsigned Directions)
{
    if (Directions & MTK_SCO_TX) Stream->TxHead = Stream->TxCount = 0;
    if (Directions & MTK_SCO_RX) {
        Stream->RxHead = Stream->RxCount = 0;
        ++Stream->RxEpoch;
        Stream->FirstRx = true;
    }
}

bool MtkScoStreamQueueTx(MTK_SCO_STREAM *Stream, const uint8_t *Blocks, unsigned Count)
{
    if (!Stream || !(Stream->Directions & MTK_SCO_TX) || !Blocks || !Count ||
        Count > MTK_SCO_TX_QUEUE - Stream->TxCount)
        return false;

    for (unsigned Index = 0; Index < Count; ++Index) {
        unsigned Slot = (Stream->TxHead + Stream->TxCount + Index) % MTK_SCO_TX_QUEUE;
        memcpy(Stream->Tx[Slot], Blocks + Index * MTK_SCO_TX_BYTES, MTK_SCO_TX_BYTES);
    }
    Stream->TxCount += Count;
    return true;
}

unsigned MtkScoStreamReadRx(MTK_SCO_STREAM *Stream, MTK_SCO_RX_BLOCK *Blocks,
                            uint32_t *Epochs, unsigned Capacity)
{
    if (!Stream || !(Stream->Directions & MTK_SCO_RX) || !Blocks) return 0;

    unsigned Count = Capacity < Stream->RxCount ? Capacity : Stream->RxCount;
    for (unsigned Index = 0; Index < Count; ++Index) {
        unsigned Slot = (Stream->RxHead + Index) % MTK_SCO_RX_QUEUE;
        Blocks[Index] = Stream->Rx[Slot];
        if (Epochs) Epochs[Index] = Stream->RxBlockEpoch[Slot];
    }
    Stream->RxHead = (Stream->RxHead + Count) % MTK_SCO_RX_QUEUE;
    Stream->RxCount -= Count;
    return Count;
}

static bool ReadControl(const MTK_SCO_STREAM_IO *Io, uint32_t *Control)
{
    return Io->Read(Io->Context, SCO_CONTROL, 4, Control) &&
           *Control != UINT32_MAX && *Control != SCO_ASLEEP;
}

static bool SameInterrupt(uint32_t Initial, uint32_t Current)
{
    return !((Initial ^ Current) & (SCO_INTERRUPT | SCO_PROFILE));
}

static bool CodecMatches(const MTK_SCO_STREAM *Stream, uint32_t Control)
{
    unsigned Codec = (Control >> 25) & 3U;
    return !Codec || Codec == Stream->Codec;
}

static bool Transfer(const MTK_SCO_STREAM_IO *Io, const MTK_SCO_PACKET *Packet,
                     uint16_t Offset, uint8_t *Bytes, bool Transmit)
{
    unsigned Width = Packet->PayloadBytes == Packet->SramStride ? 4 : 2;
    for (unsigned Slot = 0; Slot < Packet->SlotCount; ++Slot) {
        uint32_t Address = SCO_SRAM + Offset + Slot * Packet->SramStride;
        for (unsigned Byte = 0; Byte < Packet->PayloadBytes; Byte += Width) {
            uint32_t Word = 0;
            if (Transmit) {
                for (unsigned Index = 0; Index < Width; ++Index)
                    Word |= (uint32_t)Bytes[Index] << (8 * Index);
                if (!Io->Write(Io->Context, Address + Byte, Width, Word)) return false;
            } else {
                if (!Io->Read(Io->Context, Address + Byte, Width, &Word)) return false;
                for (unsigned Index = 0; Index < Width; ++Index)
                    Bytes[Index] = (uint8_t)(Word >> (8 * Index));
            }
            Bytes += Width;
        }
    }
    return true;
}

static bool Receive(MTK_SCO_STREAM *Stream, const MTK_SCO_STREAM_IO *Io,
                    const MTK_SCO_PACKET *Packet, uint32_t Control, uint8_t *Batch)
{
    uint32_t Pointer;
    uint16_t Offset;
    if (!(Stream->Directions & MTK_SCO_RX)) return true;
    if (Stream->FirstRx) {
        Stream->FirstRx = false;
        return true;
    }
    if (Packet->RxBlocks > MTK_SCO_RX_QUEUE - Stream->RxCount) {
        ++Stream->RxEpoch;
        return true;
    }
    if (!Io->Read(Io->Context, SCO_RX_POINTER, 4, &Pointer)) return false;
    if (!MtkScoSramOffset(Control, Pointer, &Offset)) {
        ++Stream->RxEpoch;
        return true;
    }
    if (!Transfer(Io, Packet, Offset, Batch, false)) return false;

    for (unsigned Index = 0; Index < Packet->RxBlocks; ++Index) {
        unsigned Slot = (Stream->RxHead + Stream->RxCount + Index) % MTK_SCO_RX_QUEUE;
        MTK_SCO_RX_BLOCK *Block = &Stream->Rx[Slot];
        memcpy(Block->Data, Batch + Index * MTK_SCO_RX_BYTES, MTK_SCO_RX_BYTES);
        Block->Valid = (uint16_t)((Packet->ValidRxBlocks >> Index) & 1U);
        Stream->RxBlockEpoch[Slot] = Stream->RxEpoch;
    }
    Stream->RxCount += Packet->RxBlocks;
    return true;
}

static bool Transmit(MTK_SCO_STREAM *Stream, const MTK_SCO_STREAM_IO *Io,
                     const MTK_SCO_PACKET *Packet, uint32_t Control, uint8_t *Batch, bool *Written)
{
    uint32_t Pointer, Live;
    uint16_t Offset;
    if (!(Stream->Directions & MTK_SCO_TX) || Stream->TxCount < Packet->TxBlocks) return true;
    if (!Io->Read(Io->Context, SCO_TX_POINTER, 4, &Pointer)) return false;
    if (!MtkScoSramOffset(Control, Pointer, &Offset)) return true;
    if (!ReadControl(Io, &Live) || !SameInterrupt(Control, Live)) return false;
    if (!CodecMatches(Stream, Live)) return true;

    for (unsigned Index = 0; Index < Packet->TxBlocks; ++Index) {
        unsigned Slot = (Stream->TxHead + Index) % MTK_SCO_TX_QUEUE;
        memcpy(Batch + Index * MTK_SCO_TX_BYTES, Stream->Tx[Slot], MTK_SCO_TX_BYTES);
    }
    if (!Transfer(Io, Packet, Offset, Batch, true)) return false;
    Stream->TxHead = (Stream->TxHead + Packet->TxBlocks) % MTK_SCO_TX_QUEUE;
    Stream->TxCount -= Packet->TxBlocks;
    const uint64_t Copied = Packet->TxBlocks * MTK_SCO_TX_BYTES;
    if (Stream->TxBytesCopied > UINT64_MAX - Copied)
        Stream->TxBytesCopied = UINT64_MAX;
    else
        Stream->TxBytesCopied += Copied;
    *Written = true;
    return true;
}

static bool Acknowledge(const MTK_SCO_STREAM_IO *Io, uint32_t Initial, bool Valid, bool Written)
{
    uint32_t Current;
    if (!ReadControl(Io, &Current) || !SameInterrupt(Initial, Current)) return false;
    if (!Valid) {
        // Stock rejects a malformed profile with underflow before status clear.
        if (!Io->Write(Io->Context, SCO_CONTROL, 4, Current | SCO_UNDERFLOW) ||
            !ReadControl(Io, &Current) || !SameInterrupt(Initial, Current)) return false;
    }
    if (!Io->Write(Io->Context, SCO_CONTROL, 4, Current & ~SCO_CLEAR) ||
        !ReadControl(Io, &Current) || (Current & SCO_INTERRUPT)) return false;
    return !Valid || Written || Io->Write(Io->Context, SCO_CONTROL, 4, Current | SCO_UNDERFLOW);
}

MTK_SCO_INTERRUPT_RESULT MtkScoStreamInterrupt(MTK_SCO_STREAM *Stream, const MTK_SCO_STREAM_IO *Io)
{
    uint32_t Control;
    if (!Stream || !Stream->Directions || !Io || !Io->Read || !Io->Write ||
        !ReadControl(Io, &Control)) return MtkScoInterruptFault;
    if (!(Control & SCO_INTERRUPT)) return MtkScoInterruptNone;

    MTK_SCO_PACKET Packet;
    bool Written = false;
    bool Valid = MtkScoDecodePacket(Control, &Packet);
    if (Valid && CodecMatches(Stream, Control)) {
        uint8_t Batch[SCO_BATCH_BYTES];
        const unsigned Bytes = Packet.PayloadBytes * Packet.SlotCount;
        if (Bytes > sizeof(Batch) || Packet.RxBlocks * MTK_SCO_RX_BYTES != Bytes ||
            Packet.TxBlocks * MTK_SCO_TX_BYTES != Bytes ||
            !Receive(Stream, Io, &Packet, Control, Batch) ||
            !Transmit(Stream, Io, &Packet, Control, Batch, &Written))
            return MtkScoInterruptFault;
    } else if ((Stream->Directions & MTK_SCO_RX) && !Stream->FirstRx) {
        ++Stream->RxEpoch;
    }
    return Acknowledge(Io, Control, Valid, Written) ? MtkScoInterruptReleased : MtkScoInterruptFault;
}
