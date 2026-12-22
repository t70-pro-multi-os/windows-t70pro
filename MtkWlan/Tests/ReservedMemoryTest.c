/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The search for LK's Wi-Fi reservation, on device trees shaped like the one
 * LK hands over: allocated /reserved-memory children and the reference LK
 * writes into the mediatek,wifi node. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ReservedMemory.h"

#define CHECK(Condition) do { if (!(Condition)) { \
    fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #Condition); exit(1); } } while (0)

#define NODES 56U
#define NEED 0x80000U

static uint8_t Tree[2048], Names[256];
static uint32_t At, NameBytes;

static void Put32(uint8_t *P, uint32_t Value)
{
    P[0] = (uint8_t)(Value >> 24), P[1] = (uint8_t)(Value >> 16), P[2] = (uint8_t)(Value >> 8), P[3] = (uint8_t)Value;
}

static void Word(uint32_t Value)
{
    Put32(Tree + At, Value);
    At += 4;
}

static void Bytes(const void *Data, uint32_t Count)
{
    memcpy(Tree + At, Data, Count);
    At = (At + Count + 3) & ~3U;
}

static void Begin(const char *Name) { Word(1); Bytes(Name, (uint32_t)strlen(Name) + 1); }
static void End(void) { Word(2); }

static void Property(const char *Name, const void *Data, uint32_t Count)
{
    Word(3), Word(Count), Word(NameBytes);
    Bytes(Data, Count);
    memcpy(Names + NameBytes, Name, strlen(Name) + 1);
    NameBytes += (uint32_t)strlen(Name) + 1;
}

static void Cell(const char *Name, uint32_t Value)
{
    uint8_t Data[4];
    Put32(Data, Value);
    Property(Name, Data, 4);
}

static void Region(const char *Name, uint32_t Phandle, uint64_t Base, uint64_t Size, uint32_t RegBytes)
{
    uint8_t Reg[16];
    Put32(Reg, (uint32_t)(Base >> 32)), Put32(Reg + 4, (uint32_t)Base);
    Put32(Reg + 8, (uint32_t)(Size >> 32)), Put32(Reg + 12, (uint32_t)Size);
    Begin(Name);
    Property("reg", Reg, RegBytes);
    Cell("phandle", Phandle);
    End();
}

typedef struct {
    uint64_t Base, Size;
    uint32_t Reference, RegBytes;
    bool Outside;               /* the region is no /reserved-memory child */
} CASE;

static const CASE Good = {0x7f000000, 0x600000, 0x2f, 16, false};

static uint32_t Build(const CASE *Case)
{
    static const char Compatible[] = "mediatek,mt6789-wifi\0mediatek,wifi";
    memset(Tree, 0, sizeof(Tree));
    At = NODES, NameBytes = 0;
    Begin("");
    Begin("reserved-memory");
    Cell("#address-cells", 2);
    Region("consys-reserve-memory", 0x2e, 0x7e000000, 0x800000, 16);
    if (!Case->Outside)
        Region("mblock-9-shared-dma-pool_wifi-reserve-memory_dma", 0x2f, Case->Base, Case->Size, Case->RegBytes);
    End();
    Word(4);
    Begin("soc");
    if (Case->Outside)
        Region("wifi-reserve-memory", 0x2f, Case->Base, Case->Size, Case->RegBytes);
    Begin("consys@18002000");
    Property("compatible", "mediatek,mt6789-consys", 23);
    Cell("memory-region", 0x2e);
    End();
    Begin("wifi@18000000");
    Property("compatible", Compatible, sizeof(Compatible));
    if (Case->Reference)
        Cell("memory-region", Case->Reference);
    End();
    End();
    End();
    Word(9);
    const uint32_t Strings = At, Total = Strings + NameBytes;
    CHECK(Total <= sizeof(Tree));
    memcpy(Tree + Strings, Names, NameBytes);
    const uint32_t Header[] = {0xd00dfeed, Total, NODES, Strings, 40, 17, 16, 0, NameBytes, Strings - NODES};
    for (unsigned Index = 0; Index < 10; ++Index)
        Put32(Tree + 4 * Index, Header[Index]);
    return Total;
}

static WLAN_RESERVED_RESULT Find(CASE Case)
{
    uint64_t Base = 0, Size = 0;
    const uint32_t Total = Build(&Case);
    const WLAN_RESERVED_RESULT Result = WlanReservedFind(Tree, Total, NEED, &Base, &Size);
    if (Result == WlanReservedOk)
        CHECK(Base == Case.Base && Size == Case.Size);
    return Result;
}

/* An exact-size heap copy, so ASan sees any read behind the tree. */
static WLAN_RESERVED_RESULT Copied(uint32_t Count, uint32_t Total, uint32_t Flip)
{
    uint64_t Base, Size;
    uint8_t *Copy = malloc(Count ? Count : 1);
    CHECK(Copy);
    memcpy(Copy, Tree, Count);
    if (Count >= 8)
        Put32(Copy + 4, Total);
    if (Flip < Count)
        Copy[Flip] ^= 0xff;
    const WLAN_RESERVED_RESULT Result = WlanReservedFind(Copy, Count, NEED, &Base, &Size);
    free(Copy);
    return Result;
}

int main(void)
{
    CASE Case = Good;
    CHECK(Find(Case) == WlanReservedOk);
    Case.Reference = 0;
    CHECK(Find(Case) == WlanReservedNoReference);
    Case.Reference = 0x30;
    CHECK(Find(Case) == WlanReservedNoRegion);
    Case = Good, Case.Outside = true;
    CHECK(Find(Case) == WlanReservedNoRegion);
    Case = Good, Case.RegBytes = 8;
    CHECK(Find(Case) == WlanReservedNoRegion);
    Case = Good, Case.Size = NEED - 0x1000;
    CHECK(Find(Case) == WlanReservedRange);
    Case = Good, Case.Base += 0x800;
    CHECK(Find(Case) == WlanReservedRange);
    Case = Good, Case.Base = 0x3f000000;
    CHECK(Find(Case) == WlanReservedRange);
    Case = Good, Case.Base = UINT64_C(0x100000000);
    CHECK(Find(Case) == WlanReservedRange);
    Case = Good, Case.Base = 0xffc00000;
    CHECK(Find(Case) == WlanReservedRange);

    const uint32_t Total = Build(&Good);
    CHECK(Copied(Total, Total, Total) == WlanReservedOk);
    for (uint32_t Count = 0; Count < Total; ++Count) {
        CHECK(Copied(Count, Total, Count) != WlanReservedOk);
        CHECK(Copied(Count, Count, Count) != WlanReservedOk);
    }
    for (uint32_t Flip = 0; Flip < Total; ++Flip)
        (void)Copied(Total, Total, Flip);
    puts("Wi-Fi reservation search passed");
    return 0;
}
