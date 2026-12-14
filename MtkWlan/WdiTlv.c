/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "WdiTlv.h"

void WdiTlvReaderInit(WDI_TLV_READER *Reader, const uint8_t *Data, uint32_t Bytes)
{
    Reader->Data = Data;
    Reader->Bytes = Data ? Bytes : 0;
    Reader->Offset = 0;
}

WDI_TLV_RESULT WdiTlvNext(WDI_TLV_READER *Reader, WDI_TLV *Tlv)
{
    uint32_t Left = Reader->Bytes - Reader->Offset;
    if (Left == 0) {
        return WdiTlvAtEnd;
    }
    if (Left < WDI_TLV_HEADER_BYTES) {
        return WdiTlvMalformed;
    }
    const uint8_t *P = Reader->Data + Reader->Offset;
    uint16_t Length = WdiGet16(P + 2);
    if ((uint32_t)Length > Left - WDI_TLV_HEADER_BYTES) {
        return WdiTlvMalformed;
    }
    Tlv->Type = WdiGet16(P);
    Tlv->Length = Length;
    Tlv->Value = P + WDI_TLV_HEADER_BYTES;
    Reader->Offset += WDI_TLV_HEADER_BYTES + Length;
    return WdiTlvOk;
}

bool WdiTlvStreamValid(const uint8_t *Data, uint32_t Bytes)
{
    WDI_TLV_READER Reader;
    WDI_TLV Tlv;
    WDI_TLV_RESULT Result;
    WdiTlvReaderInit(&Reader, Data, Bytes);
    while ((Result = WdiTlvNext(&Reader, &Tlv)) == WdiTlvOk) {
    }
    return Result == WdiTlvAtEnd;
}

void WdiTlvWriterInit(WDI_TLV_WRITER *Writer, uint8_t *Data, uint32_t Capacity)
{
    Writer->Data = Data;
    Writer->Capacity = Data ? Capacity : 0;
    Writer->Used = 0;
    Writer->Overflow = false;
    Writer->Invalid = false;
    Writer->Depth = 0;
}

static void Store(WDI_TLV_WRITER *Writer, const void *Bytes, uint32_t Length)
{
    if (Length > UINT32_MAX - Writer->Used) {
        Writer->Invalid = true;
        return;
    }
    if (!Writer->Overflow && Length <= Writer->Capacity - Writer->Used) {
        const uint8_t *Source = Bytes;
        for (uint32_t Index = 0; Index < Length; ++Index) {
            Writer->Data[Writer->Used + Index] = Source ? Source[Index] : 0;
        }
    } else {
        Writer->Overflow = true;
    }
    Writer->Used += Length;
}

static void Header(WDI_TLV_WRITER *Writer, uint16_t Type, uint32_t Length)
{
    uint8_t Bytes[WDI_TLV_HEADER_BYTES];
    if (Length > 0xffffU) {
        Writer->Invalid = true;
        Length = 0;
    }
    WdiPut16(Bytes, Type);
    WdiPut16(Bytes + 2, (uint16_t)Length);
    Store(Writer, Bytes, sizeof(Bytes));
}

void WdiTlvPut(WDI_TLV_WRITER *Writer, uint16_t Type, const void *Value, uint32_t Length)
{
    Header(Writer, Type, Length);
    if (Length <= 0xffffU) {
        Store(Writer, Value, Length);
    }
}

void WdiTlvPutU8(WDI_TLV_WRITER *Writer, uint16_t Type, uint8_t Value)
{
    WdiTlvPut(Writer, Type, &Value, 1);
}

void WdiTlvPutU16(WDI_TLV_WRITER *Writer, uint16_t Type, uint16_t Value)
{
    uint8_t Bytes[2];
    WdiPut16(Bytes, Value);
    WdiTlvPut(Writer, Type, Bytes, sizeof(Bytes));
}

void WdiTlvPutU32(WDI_TLV_WRITER *Writer, uint16_t Type, uint32_t Value)
{
    uint8_t Bytes[4];
    WdiPut32(Bytes, Value);
    WdiTlvPut(Writer, Type, Bytes, sizeof(Bytes));
}

void WdiTlvRaw(WDI_TLV_WRITER *Writer, const void *Bytes, uint32_t Length)
{
    Store(Writer, Bytes, Length);
}

void WdiTlvRaw8(WDI_TLV_WRITER *Writer, uint8_t Value)
{
    Store(Writer, &Value, 1);
}

void WdiTlvRaw16(WDI_TLV_WRITER *Writer, uint16_t Value)
{
    uint8_t Bytes[2];
    WdiPut16(Bytes, Value);
    Store(Writer, Bytes, sizeof(Bytes));
}

void WdiTlvRaw32(WDI_TLV_WRITER *Writer, uint32_t Value)
{
    uint8_t Bytes[4];
    WdiPut32(Bytes, Value);
    Store(Writer, Bytes, sizeof(Bytes));
}

void WdiTlvRaw64(WDI_TLV_WRITER *Writer, uint64_t Value)
{
    WdiTlvRaw32(Writer, (uint32_t)Value);
    WdiTlvRaw32(Writer, (uint32_t)(Value >> 32));
}

void WdiTlvBegin(WDI_TLV_WRITER *Writer, uint16_t Type)
{
    if (Writer->Depth >= WDI_TLV_MAX_DEPTH) {
        Writer->Invalid = true;
        return;
    }
    Writer->Open[Writer->Depth++] = Writer->Used;
    Header(Writer, Type, 0);
}

void WdiTlvEnd(WDI_TLV_WRITER *Writer)
{
    if (!Writer->Depth) {
        Writer->Invalid = true;
        return;
    }
    uint32_t Start = Writer->Open[--Writer->Depth];
    uint32_t Length = Writer->Used - Start - WDI_TLV_HEADER_BYTES;
    if (Length > 0xffffU) {
        Writer->Invalid = true;
        return;
    }
    if (!Writer->Overflow) {
        WdiPut16(Writer->Data + Start + 2, (uint16_t)Length);
    }
}

bool WdiTlvWriterDone(const WDI_TLV_WRITER *Writer)
{
    return !Writer->Overflow && !Writer->Invalid && Writer->Depth == 0;
}
