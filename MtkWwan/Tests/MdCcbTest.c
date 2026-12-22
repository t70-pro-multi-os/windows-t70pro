/* SPDX-License-Identifier: GPL-2.0-only */
/* CCB control blocks, CCB user layout and the DBM region, checked with the
 * rules of the modem's own init (md1rom 0xe8440, ccci_shm_bm.c) and with the
 * region table of the T70's LK. */
#include "../MdCcb.h"
#include "../MdRuntime.h"
#include "../../MtkSpm/MdDirect.h"
#include <stdio.h>
#include <string.h>

static unsigned Checks;
#define CHECK(X) do { ++Checks; if (!(X)) { printf("MdCcbTest.c:%d: %s\n", __LINE__, #X); return 1; } } while (0)

static void Put(uint8_t *P, uint64_t Value, unsigned Bytes)
{
    while (Bytes--) {
        *P++ = (uint8_t)Value;
        Value >>= 8;
    }
}

static uint8_t Block[8192];
static uint32_t Used, Tags;

/* struct ccci_tag of LK: 64-byte name, data offset, data size, next offset. */
static void Tag(const char *Name, const void *Data, uint32_t Bytes)
{
    uint32_t Next = (Used + 76U + Bytes + 7U) & ~7U;
    strcpy((char *)Block + Used, Name);
    Put(Block + Used + 64, Used + 76U, 4);
    Put(Block + Used + 68, Bytes, 4);
    Put(Block + Used + 72, Next, 4);
    memcpy(Block + Used + 76, Data, Bytes);
    Used = Next;
    ++Tags;
}

static void Tag32(const char *Name, uint32_t Value)
{
    uint8_t Bytes[4];
    Put(Bytes, Value, 4);
    Tag(Name, Bytes, 4);
}

typedef struct { uint32_t Id, Offset, Size, Flags; } ROW;

static void Table(const char *Name, const ROW *Rows, uint32_t Count, uint64_t Base, uint32_t MdOffset)
{
    uint8_t Bytes[25 * 40] = {0};
    for (uint32_t I = 0; I < Count; ++I) {
        uint8_t *P = Bytes + I * 40;
        Put(P, Base + Rows[I].Offset, 8);
        Put(P + 16, Rows[I].Id, 4);
        Put(P + 20, Rows[I].Offset, 4);
        Put(P + 24, Rows[I].Size, 4);
        Put(P + 32, Rows[I].Flags, 4);
        Put(P + 36, MdOffset + Rows[I].Offset, 4);
    }
    Tag(Name, Bytes, Count * 40);
}

static int LayoutTest(void)
{
    /* The T70's LK table; flag 4 marks the padding rows. */
    static const ROW Nc[] = {
        {10, 0, 0x800000, 9}, {12, 0x800000, 0x800, 1}, {13, 0x800800, 0x2800, 1}, {18, 0x803000, 0xB800, 1},
        {14, 0x80E800, 0x1000, 1}, {15, 0x80F800, 0x400, 1}, {18, 0x80FC00, 0x350, 1}, {0, 0x80FF50, 0xB0, 4},
        {0, 0x810000, 0xB0, 1}, {16, 0x8100B0, 0x3F50, 4}, {16, 0x814000, 0x8000, 1}, {4, 0x81C000, 0x1000, 1},
        {7, 0x81D000, 0x3000, 4}, {7, 0x820000, 0x1000, 1}, {8, 0x821000, 0x3000, 4}, {8, 0x824000, 0x1000, 1},
        {9, 0x825000, 0x3000, 4}, {9, 0x828000, 0xD000, 1}, {19, 0x835000, 0x3000, 4}, {19, 0x838000, 0xB4400, 1},
        {20, 0x8EC400, 0x1E400, 1}, {41, 0x90A800, 0x1800, 4}, {41, 0x90C000, 0, 1}, {42, 0x90C000, 0x500000, 1},
        {23, 0xE0C000, 0, 9}};
    static const ROW C[] = {{1, 0, 0x1600000, 2}, {22, 0x1600000, 0x2B00000, 0x4A}, {24, 0x4100000, 0x60000, 2}};
    uint8_t Bytes[40] = {0};
    static MTK_LK_TAGS View;
    static MTK_MD_SMEM_LAYOUT Layout;
    MTK_MD_SMEM_PARAMS Params = {6295, 6789, 0xA0000000U, 0x0C000000U, MTK_SMEM_CCB_CTRL_2M};

    Tag32("hdr_count", 1);
    Put(Bytes, 0xA0000000U, 8);
    Put(Bytes + 8, 0x0C000000U, 4);
    Put(Bytes + 16, 6, 4);
    Put(Bytes + 20, 6, 4);
    Tag("hdr_tbl_inf", Bytes, 24);
    memset(Bytes, 0, sizeof(Bytes));
    Tag32("md_generation", 6295);
    Put(Bytes, 0x8E000000U, 8);
    Put(Bytes + 12, 0xE0C000U, 4);
    Put(Bytes + 32, 0xE0C000U, 4);
    Tag("smem_layout", Bytes, 40);
    Tag32("nc_smem_layout_num", sizeof(Nc) / sizeof(Nc[0]));
    Tag32("c_smem_layout_num", sizeof(C) / sizeof(C[0]));
    Table("nc_smem_layout", Nc, sizeof(Nc) / sizeof(Nc[0]), 0x8E000000U, 0);
    Table("c_smem_layout", C, sizeof(C) / sizeof(C[0]), 0x90000000U, 0x8000000U);

    CHECK(MtkLkTagsInit(&View, Block, Used, 3, Tags) == MtkLkTagsOk);
    CHECK(MtkMdSmemInit(&Layout, &View, &Params) == MtkMdSmemOk);
    /* No cache reservation in this first tag set, even though row 22
     * exists. The firmware publishes md1_bank4_cache_info separately. */
    CHECK(!MtkSpmDirectRegion(&Layout));
    memset(Bytes, 0, sizeof(Bytes));
    Put(Bytes, 0x90000000U, 8);
    Put(Bytes + 12, 0x4160000U, 4);
    Tag("md1_bank4_cache_info", Bytes, 24);
    CHECK(MtkLkTagsInit(&View, Block, Used, 3, Tags) == MtkLkTagsOk);
    CHECK(MtkMdSmemInit(&Layout, &View, &Params) == MtkMdSmemOk);
    MTK_MD_SMEM_REGION *Direct = (MTK_MD_SMEM_REGION *)MtkMdSmemFind(&Layout, MTK_SMEM_USER_RAW_MD_CONSYS);
    CHECK(Direct && !Direct->Mapped && Direct->Size == 0x2B00000U);
    CHECK(MtkSpmDirectRegion(&Layout) == 0x91600000U && Direct->MdView == 0x49600000U);
    MTK_MD_SMEM_REGION Saved = *Direct;
    Direct->Size = 0;
    CHECK(!MtkSpmDirectRegion(&Layout));
    *Direct = Saved;
    Direct->ApPhys += 0x10000;
    CHECK(!MtkSpmDirectRegion(&Layout));
    *Direct = Saved;
    Direct->ApPhys++;
    Direct->MdView++;
    CHECK(!MtkSpmDirectRegion(&Layout));
    *Direct = Saved;
    Direct->Size += 0x60001;
    CHECK(!MtkSpmDirectRegion(&Layout));
    *Direct = Saved;
    Layout.CTotal.Size -= 0x60001;
    CHECK(!MtkSpmDirectRegion(&Layout));
    Layout.CTotal.Size += 0x60001;
    Direct->Present = 0;
    CHECK(!MtkSpmDirectRegion(&Layout));
    *Direct = Saved;
    const MTK_MD_SMEM_REGION *Control = MtkMdSmemFind(&Layout, MTK_SMEM_USER_RAW_CCB_CTRL);
    CHECK(Control && Control->Mapped && Control->Size == 0x1000 && Control->MdView == 0x4081C000U);

    /* The addresses and sizes the stock ccci_md_all.ko computes from this table. */
    static const struct { uint32_t Id, Offset, Size; } Expected[] = {
        {MTK_SMEM_USER_CCB_DHL, 0, 0x70000}, {MTK_SMEM_USER_CCB_MD_MONITOR, 0x70000, 0x8000},
        {MTK_SMEM_USER_CCB_META, 0x78000, 0x104000}, {MTK_SMEM_USER_RAW_DHL, 0x200000, 0x1400000},
        {MTK_SMEM_USER_RAW_MDM, 0x200000, 0x1400000}};
    for (unsigned I = 0; I < sizeof(Expected) / sizeof(Expected[0]); ++I) {
        const MTK_MD_SMEM_REGION *R = MtkMdSmemFind(&Layout, Expected[I].Id);
        CHECK(R && R->Mapped && R->Size == Expected[I].Size);
        CHECK(R->MdView == 0x48000000U + Expected[I].Offset);
        CHECK(R->ApPhys == 0x90000000U + Expected[I].Offset && R->ApAccess == R->ApPhys);
    }

    /* Runtime record 15 of the stock kernel: 4081C000 00001000 48000000 0017C000.
     * The query is the modem's own: feature 0 must be there, 1..49 are optional. */
    static uint8_t Out[MTK_MD_RT_AP_AREA_BYTES];
    static MTK_MD_BOOT_ENV Env;
    static MTK_MD_RT_RESULT Result;
    MTK_MD_HS1 Hs1 = {MTK_MD_RT_MD_QUERY_PATTERN, MTK_MD_RT_MD_QUERY_PATTERN, {MTK_MD_FEATURE_MUST_SUPPORT}};
    for (unsigned I = 1; I < 50; ++I)
        Hs1.Feature[I] = MTK_MD_FEATURE_OPTIONAL_SUPPORT;
    MtkMdBootEnvDefaults(&Env);
    CHECK(MtkMdRuntimeBuild(&Layout, &Env, &Hs1, Out, sizeof(Out), &Result) == MtkMdRtOk);
    static const uint32_t Expected15[4] = {0x4081C000U, 0x1000U, 0x48000000U, 0x17C000U};
    unsigned Seen = 0;
    for (uint32_t At = 0; At + 8U <= Result.Bytes;) {
        uint32_t Bytes15 = Out[At + 4] | (uint32_t)Out[At + 5] << 8;
        if (Out[At] == MTK_MD_RT_CCB_SHARE_MEMORY) {
            uint8_t Wanted[16];
            for (unsigned I = 0; I < 4; ++I)
                Put(Wanted + I * 4, Expected15[I], 4);
            CHECK(Bytes15 == 16 && memcmp(Out + At + 8, Wanted, 16) == 0);
            ++Seen;
        }
        /* ccci_get_adc_mV is -1 on this tablet: boot_attributes 0. */
        if (Out[At] == MTK_MD_RT_BOOT_INFO)
            CHECK(Bytes15 == 16 && Out[At + 16] == 0);
        At += 8U + Bytes15;
    }
    CHECK(Seen == 1);

    /* RAW_DBM before handshake 2: guards, and init_md1_section_level over the
     * transmit-power steps in the stock mtk_mdpm.ko. The first two numbers are
     * the words of enum share_mem_mapping for steps 1-6 and 7-12. */
    static const uint8_t Steps[5][14] = {
        {104, 115, 31, 29, 27, 25, 23, 21, 19, 17, 15, 13, 9, 0},  /* 2G */
        {105, 116, 23, 21, 20, 19, 18, 17, 15, 14, 11, 7, 1, 0},   /* 3G */
        {106, 117, 23, 21, 20, 19, 18, 17, 15, 14, 11, 7, 1, 0},   /* 4G */
        {119, 123, 23, 21, 20, 19, 18, 17, 15, 14, 11, 7, 1, 0},   /* 3G TDD */
        {120, 122, 24, 23, 22, 21, 20, 19, 18, 16, 13, 10, 4, 0}}; /* C2K */
    uint32_t Words[44] = {0x44444444U, 0x44444444U, [42] = 0x44444444U, 0x44444444U};
    uint8_t Dbm[MTK_MD_RT_DBM_BYTES], Wanted[MTK_MD_RT_DBM_BYTES];
    uint64_t Where;
    for (unsigned I = 0; I < 5; ++I)
        for (unsigned Step = 0; Step < 12; ++Step)
            Words[Steps[I][Step / 6] - 84 + 2] |= (uint32_t)Steps[I][2 + Step] << (Step % 6 * 5);
    Words[118 - 84 + 2] = 0x1001; /* M_VERSION_CHECK */
    for (unsigned I = 0; I < 44; ++I)
        Put(Wanted + I * 4, Words[I], 4);
    CHECK(MtkMdRuntimeBuildDbm(&Layout, Dbm, sizeof(Dbm), &Where) == MtkMdRtOk && Where == 0x8E810000U);
    CHECK(memcmp(Dbm, Wanted, sizeof(Dbm)) == 0);

    /* Without a CCB area nothing is invented. */
    Params.CcbCtrlSize = MTK_SMEM_CCB_CTRL_1M;
    CHECK(MtkMdSmemInit(&Layout, &View, &Params) == MtkMdSmemOk);
    CHECK(MtkMdSmemFind(&Layout, MTK_SMEM_USER_CCB_META)->Size == MTK_SMEM_CCB_CTRL_1M);
    return 0;
}

static int ControlTest(void)
{
    static uint32_t Area[1024];
    /* ccb_configs_table_2M: download page, upload page, download bytes, upload bytes. */
    static const uint32_t First[6][4] = {
        {1024, 1024, 32768, 32768}, {20480, 128, 122880, 128}, {512, 1024, 36864, 32768},
        {512, 128, 32768, 128}, {512, 128, 32768, 128}, {512, 128, 131072, 128}};
    static const uint32_t Last[3][4] = {
        {128, 128, 640, 128}, {512, 1024, 16384, 16384}, {66560, 66560, 532480, 532480}};
    uint32_t Sum = 0;

    memset(Area, 0xA5, sizeof(Area));
    CHECK(MtkMdCcbWriteControl(NULL, sizeof(Area)) == -1);
    CHECK(MtkMdCcbWriteControl(Area, MTK_MD_CCB_CONTROL_BYTES - 1U) == -1);
    for (unsigned I = 0; I < 1024; ++I)
        CHECK(Area[I] == 0xA5A5A5A5U);
    CHECK(MtkMdCcbWriteControl(Area, sizeof(Area)) == 0);
    for (unsigned I = MTK_MD_CCB_CONTROL_BYTES / 4U; I < 1024; ++I)
        CHECK(Area[I] == 0xA5A5A5A5U);
    for (unsigned I = 0; I < MTK_MD_CCB_BUFFERS; ++I) {
        const uint32_t *Row = I < 6 ? First[I] : I < 17 ? (const uint32_t[4]){128, 128, 128, 128} : Last[I - 17];
        for (unsigned Up = 0; Up < 2; ++Up) {
            const uint32_t *Half = Area + I * 16 + Up * 8;
            for (unsigned Word = 0; Word < 5; ++Word)
                CHECK(Half[Word] == 0);
            CHECK(Half[5] == Row[Up] && Half[6] == Row[2 + Up] && Half[7] == 0xEEFF0011U);
            /* ccci_shm_bm.c:594, :595, :598, :601 */
            CHECK(Half[5] != 0 && Half[5] % 32 == 0 && Half[6] != 0 && Half[6] % Half[5] == 0);
            Sum += Half[6];
        }
    }
    CHECK(MtkMdCcbUserBytes(MTK_SMEM_USER_CCB_DHL) == 0x70000);
    CHECK(MtkMdCcbUserBytes(MTK_SMEM_USER_CCB_MD_MONITOR) == 0x8000);
    CHECK(MtkMdCcbUserBytes(MTK_SMEM_USER_CCB_META) == 0x104000);
    CHECK(MtkMdCcbUserBytes(MTK_SMEM_USER_RAW_DHL) == 0);
    CHECK(Sum == 0x17C000);
    return 0;
}

int main(void)
{
    if (ControlTest() || LayoutTest())
        return 1;
    printf("PASS: CCB control blocks, user layout and DBM region, %u checks\n", Checks);
    return 0;
}
