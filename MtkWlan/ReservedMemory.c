/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "ReservedMemory.h"

#define FDT_MAGIC 0xd00dfeedU
#define FDT_HEADER_BYTES 40U
#define FDT_BEGIN 1U
#define FDT_END 2U
#define FDT_PROP 3U
#define FDT_NOP 4U
#define FDT_FINISH 9U
#define DRAM_BASE UINT64_C(0x40000000)
#define BUS_LIMIT (UINT64_C(1) << 32)       /* WPDMA ring base registers */
#define PAGE_MASK UINT64_C(0xfff)

typedef struct {
    const uint8_t *Struct, *Strings;
    uint32_t StructBytes, StringsBytes;
} TREE;

typedef struct {
    uint32_t Phandle;           /* 0: look for the Wi-Fi node's reference */
    bool Wifi, Match;           /* of the node being read */
    uint32_t Reference;
    const uint8_t *Reg;
    bool InReserved;
    bool Found;
} SEARCH;

static uint32_t Be32(const uint8_t *P)
{
    return ((uint32_t)P[0] << 24) | ((uint32_t)P[1] << 16) | ((uint32_t)P[2] << 8) | P[3];
}

static uint64_t Be64(const uint8_t *P)
{
    return ((uint64_t)Be32(P) << 32) | Be32(P + 4);
}

/* Bytes of the string without its NUL, or Limit when there is none. */
static uint32_t Length(const uint8_t *Text, uint32_t Limit)
{
    uint32_t Count = 0;
    while (Count < Limit && Text[Count])
        ++Count;
    return Count;
}

static bool Equal(const uint8_t *Text, uint32_t Limit, const char *Name)
{
    uint32_t Index = 0;
    while (Index < Limit && Text[Index] && Text[Index] == (uint8_t)Name[Index])
        ++Index;
    return Index < Limit && !Text[Index] && !Name[Index];
}

static bool Listed(const uint8_t *Value, uint32_t Bytes, const char *Name)
{
    for (uint32_t Offset = 0; Offset < Bytes; Offset += Length(Value + Offset, Bytes - Offset) + 1U)
        if (Equal(Value + Offset, Bytes - Offset, Name))
            return true;
    return false;
}

static bool OpenTree(const uint8_t *Data, uint32_t Bytes, TREE *Tree)
{
    if (!Data || Bytes < FDT_HEADER_BYTES || Be32(Data) != FDT_MAGIC || Be32(Data + 20) < 17)
        return false;
    const uint32_t Total = Be32(Data + 4), Struct = Be32(Data + 8), Strings = Be32(Data + 12);
    Tree->StringsBytes = Be32(Data + 32);
    Tree->StructBytes = Be32(Data + 36);
    if (Total > Bytes || (Struct & 3) || Struct > Total || Tree->StructBytes > Total - Struct ||
        Strings > Total || Tree->StringsBytes > Total - Strings)
        return false;
    Tree->Struct = Data + Struct;
    Tree->Strings = Data + Strings;
    return true;
}

/* Properties come before subnodes: a node is complete at the next BEGIN or
 * END token. */
static void NodeDone(SEARCH *Search, unsigned Depth)
{
    if (!Search->Found && !Search->Phandle && Search->Wifi && Search->Reference)
        Search->Found = true;
    if (!Search->Found && Search->Phandle && Search->InReserved && Depth == 3 && Search->Match && Search->Reg)
        Search->Found = true;
    if (!Search->Found) {
        Search->Wifi = Search->Match = false;
        Search->Reference = 0;
        Search->Reg = 0;
    }
}

static void Property(SEARCH *Search, const uint8_t *Name, uint32_t NameLimit, const uint8_t *Value, uint32_t Bytes)
{
    if (Equal(Name, NameLimit, "compatible"))
        Search->Wifi = Listed(Value, Bytes, "mediatek,wifi");
    else if (Equal(Name, NameLimit, "memory-region") && Bytes >= 4)
        Search->Reference = Be32(Value);
    else if (Equal(Name, NameLimit, "phandle") && Bytes == 4)
        Search->Match = Search->Phandle && Be32(Value) == Search->Phandle;
    else if (Equal(Name, NameLimit, "reg") && Bytes == 16)
        Search->Reg = Value;
}

/* false: malformed structure block. Stops at the node searched for. */
static bool Walk(const TREE *Tree, SEARCH *Search)
{
    unsigned Depth = 0;
    for (uint32_t Offset = 0; Tree->StructBytes - Offset >= 4;) {
        const uint8_t *Data = Tree->Struct + Offset + 4;
        const uint32_t Token = Be32(Data - 4), Left = Tree->StructBytes - Offset - 4;
        uint32_t Used = 0;
        if (Token == FDT_BEGIN || Token == FDT_END || Token == FDT_FINISH) {
            NodeDone(Search, Depth);
            if (Search->Found)
                return true;
        }
        switch (Token) {
        case FDT_BEGIN: {
            const uint32_t Name = Length(Data, Left);
            if (Name == Left)
                return false;
            if (++Depth == 2)
                Search->InReserved = Equal(Data, Left, "reserved-memory");
            Used = Name + 1U;
            break;
        }
        case FDT_END:
            if (!Depth--)
                return false;
            break;
        case FDT_PROP: {
            if (Left < 8 || !Depth)
                return false;
            const uint32_t Bytes = Be32(Data), Name = Be32(Data + 4);
            if (Bytes > Left - 8 || Name >= Tree->StringsBytes)
                return false;
            Property(Search, Tree->Strings + Name, Tree->StringsBytes - Name, Data + 8, Bytes);
            Used = 8 + Bytes;
            break;
        }
        case FDT_NOP:
            break;
        case FDT_FINISH:
            return Depth == 0;
        default:
            return false;
        }
        Used = (Used + 3U) & ~3U;
        if (Used > Left)
            return false;
        Offset += 4 + Used;
    }
    return false;
}

WLAN_RESERVED_RESULT WlanReservedFind(const uint8_t *Data, uint32_t Bytes, uint32_t Need,
                                      uint64_t *Base, uint64_t *Size)
{
    TREE Tree;
    SEARCH Wifi = {0}, Region = {0};
    if (!OpenTree(Data, Bytes, &Tree) || !Walk(&Tree, &Wifi))
        return WlanReservedTree;
    if (!Wifi.Found)
        return WlanReservedNoReference;
    Region.Phandle = Wifi.Reference;
    if (!Walk(&Tree, &Region))
        return WlanReservedTree;
    if (!Region.Found)
        return WlanReservedNoRegion;
    /* #address-cells and #size-cells of /reserved-memory are 2. */
    *Base = Be64(Region.Reg);
    *Size = Be64(Region.Reg + 8);
    if (*Base < DRAM_BASE || *Base >= BUS_LIMIT || (*Base & PAGE_MASK) || (*Size & PAGE_MASK) ||
        *Size < Need || *Size > BUS_LIMIT - *Base)
        return WlanReservedRange;
    return WlanReservedOk;
}
