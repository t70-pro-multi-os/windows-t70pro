/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "../CcifHif.h"
#include "../FsTransport.h"
#include "../MdRpc.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static MDM_RPC Rpc;
static uint8_t Request[MDM_RPC_BYTES];
static MDM_FS_RESULT In;
static MDM_FS_ARG Got[8];
static uint32_t GotCount;

static bool Seed(uint32_t *Value) { *Value = UINT32_C(0x6543abcd); return true; }
static uint32_t Level(void *Context, uint32_t Pin) { assert(Context == &Rpc && Pin == 0x6f); return 1; }

static uint32_t Remaps, LastInterface, LastQueue;
static void Remap(void *Context, uint32_t Interface, uint32_t Queue)
{
    assert(Context == &Rpc);
    ++Remaps;
    LastInterface = Interface;
    LastQueue = Queue;
}

static void New(void) { In = (MDM_FS_RESULT){Request, 24, sizeof(Request), 0}; }
static uint32_t Send(uint32_t Code)
{
    MdmFsPut32(Request, 0x11223344);
    MdmFsPut32(Request + 4, In.Bytes);
    MdmFsPut32(Request + 8, 32);
    MdmFsPut32(Request + 16, Code);
    MdmFsPut32(Request + 20, In.Count);
    const uint32_t Bytes = MdmRpcReply(&Rpc, Request, In.Bytes);
    if (!Bytes)
        return 0;
    assert(MdmFsGet32(Rpc.Reply) == 0x11223344 && MdmFsGet32(Rpc.Reply + 4) == Bytes);
    assert(MdmFsGet32(Rpc.Reply + 8) == MTK_CCCI_RPC_TX && MdmFsGet32(Rpc.Reply + 12) == MdmFsGet32(Request + 12));
    assert(MdmFsGet32(Rpc.Reply + 16) == (Code | UINT32_C(0xffff0000)));
    GotCount = MdmFsGet32(Rpc.Reply + 20);
    uint32_t At = 24;
    for (uint32_t I = 0; I < GotCount; ++I) {
        Got[I] = (MDM_FS_ARG){Rpc.Reply + At + 4, MdmFsGet32(Rpc.Reply + At)};
        At += 4 + ((Got[I].Bytes + 3) & ~3U);
    }
    assert(At == Bytes);
    New();
    return Bytes;
}
static void Pair(uint32_t Code, int32_t First, int32_t Second)
{
    assert(Send(Code) == 40 && GotCount == 2 && Got[0].Bytes == 4 && Got[1].Bytes == 4);
    assert((int32_t)MdmFsGet32(Got[0].Data) == First && (int32_t)MdmFsGet32(Got[1].Data) == Second);
}

static void Eint(void)
{
    static const char *const Names[] = {"MD1_SIM1_HOT_PLUG_EINT", "MD1_SIM2_HOT_PLUG_EINT"};
    static const int32_t Attr[2][7] = {{0, 10, 0, 0, 0, 0, 1}, {1, 10, 0, 0, 0, 0, 2}};
    for (unsigned S = 0; S < 2; ++S)
        for (unsigned I = 0; I < 8; ++I) {
            assert(MdmFsAppend(&In, Names[S], 22 + S)); /* with and without NUL */
            assert(MdmFsAppendWord(&In, 0x1234) && MdmFsAppendWord(&In, I));
            Pair(0x4005, I < 7 ? 0 : -12, I < 7 ? Attr[S][I] : -12);
        }
    /* strncmp over the length of the argument, against both spellings. */
    static const char Tree[32] = "MD1-SIM2-HOT-PLUG-EINT", Third[] = "MD1_SIM3_HOT_PLUG_EINT";
    assert(MdmFsAppend(&In, Tree, sizeof(Tree)) && MdmFsAppendWord(&In, 0) && MdmFsAppendWord(&In, 6));
    Pair(0x4005, 0, 2);
    assert(MdmFsAppend(&In, Third, sizeof(Third)) && MdmFsAppendWord(&In, 0) && MdmFsAppendWord(&In, 0));
    Pair(0x4005, -11, -11);
    assert(MdmFsAppend(&In, Names[0], 22) && MdmFsAppendWord(&In, 0));
    Pair(0x4005, -2, -2);
}

static void Gpio(void)
{
    uint8_t V1[157] = {0}, V2[425] = {0};
    V1[0] = 0x33;
    V1[1] = 5;
    strcpy((char *)V1 + 2, "GPIO_FDD_Band_Support_Detection_1");
    strcpy((char *)V1 + 2 + 68, "GPIO_FDD_Band_Support_Detection_2"); /* no property */
    MdmFsPut32(V1 + 153, 16);
    assert(MdmFsAppend(&In, V1, sizeof(V1)));
    assert(Send(0x4009) && GotCount == 2 && MdmFsGet32(Got[0].Data) == 0 && Got[1].Bytes == 32);
    const uint8_t *R = Got[1].Data;
    assert(MdmFsGet32(R) == 0x6f && MdmFsGet32(R + 12) == 1);
    assert(MdmFsGet32(R + 4) == 0x0f0f0f0f && MdmFsGet32(R + 8) == 0x0f0f0f0f && MdmFsGet32(R + 20) == 0x0f0f0f0f);
    assert(MdmFsGet32(R + 24) == 0 && (int32_t)MdmFsGet32(R + 28) == -16); /* 16 failed samples */

    V2[0] = 2;       /* the level of a pin given by number is always 0 */
    V2[3] = 2;       /* pin 9 */
    MdmFsPut32(V2 + 344 + 36, 0x6f);
    assert(MdmFsAppend(&In, V2, sizeof(V2)));
    assert(Send(0x4009) && Got[1].Bytes == 88);
    R = Got[1].Data;
    assert(MdmFsGet32(R + 36) == 0x0f0f0f0f && MdmFsGet32(R + 76) == 0 && MdmFsGet32(R + 80) == 0x0f0f0f0f);
    assert(MdmFsAppend(&In, V2, 100));
    Pair(0x4009, -2, -2);
    Pair(0x4009, -2, -2);

    assert(MdmFsAppend(&In, "GPIO_SIM1_HOT_PLUG", 19) && MdmFsAppendWord(&In, 0));
    Pair(0x4002, 0x17, 0x17);
    assert(MdmFsAppend(&In, "GPIO_RF_PWREN_RST_PIN", 22) && MdmFsAppendWord(&In, 0));
    Pair(0x4002, -5, -5);
    assert(MdmFsAppend(&In, "x", 1));
    Pair(0x4002, -2, -2);
    assert(MdmFsAppend(&In, "x", 1) && MdmFsAppendWord(&In, 0));
    Pair(0x4003, 0, 0);
    assert(MdmFsAppend(&In, "x", 1) && MdmFsAppendWord(&In, 0));
    Pair(0x4001, -5, -5);
    assert(MdmFsAppendWord(&In, 0x6f));
    Pair(0x4006, 0, 0);
    assert(MdmFsAppendWord(&In, 0));
    Pair(0x4007, -1, -1);
    Pair(0x4007, -2, -2);
}

/* A two-pair request against a small image. */
static void Drdi(void)
{
    static uint8_t Image[0x20000], Shared[0x10000];
    uint8_t Ask[0xbc] = {0};
    for (unsigned I = 0; I < sizeof(Image); ++I)
        Image[I] = (uint8_t)(I * 7 + (I >> 8));
    Ask[0] = 1; Ask[1] = 9; Ask[4] = 3; Ask[5] = 2;
    MdmFsPut32(Ask + 8, 0x100); MdmFsPut32(Ask + 12, 0x200);
    MdmFsPut32(Ask + 16, 0x1f000); MdmFsPut32(Ask + 20, 0x1000);
    assert(MdmFsAppend(&In, Ask, sizeof(Ask)) && Send(0x4014)); /* no image */
    assert(GotCount == 2 && (int32_t)MdmFsGet32(Got[0].Data) == -1 && Got[1].Bytes == 8 && Got[1].Data[0] == 0xff);
    Rpc.Drdi = Image; Rpc.DrdiBytes = sizeof(Image);
    Rpc.DrdiShared = Shared; Rpc.DrdiSharedBytes = sizeof(Shared);
    assert(MdmFsAppend(&In, Ask, sizeof(Ask)) && Send(0x4014) && MdmFsGet32(Got[0].Data) == 0);
    assert(!memcmp(Got[1].Data, "\0\x09\0\0\x03\0\0", 8));
    MdmFsPut32(Ask + 20, 0x1001);
    assert(MdmFsAppend(&In, Ask, sizeof(Ask)) && Send(0x4014) && Got[1].Data[0] == 0xfe && Got[1].Data[6] == 0xff);
    MdmFsPut32(Ask + 20, 0x1000);
    assert(MdmFsAppend(&In, Ask, sizeof(Ask)) && Send(0x4014) && Got[1].Data[0] == 0);
    memset(Ask, 0, sizeof(Ask));
    Ask[0] = 2; Ask[4] = 1;
    MdmFsPut32(Ask + 8, 0x123); MdmFsPut32(Ask + 12, 0x40); MdmFsPut32(Ask + 16, 0x81);
    MdmFsPut32(Ask + 20, 0x1f000); MdmFsPut32(Ask + 24, 0xf000); MdmFsPut32(Ask + 28, 0x1000);
    assert(MdmFsAppend(&In, Ask, sizeof(Ask)) && Send(0x4014) && !MdmFsGet32(Got[0].Data) && !MdmFsGet32(Got[1].Data));
    assert(!memcmp(Shared + 0x40, Image + 0x123, 0x81) && !memcmp(Shared + 0xf000, Image + 0x1f000, 0x1000) &&
           Shared[0x3f] == 0 && Rpc.DrdiStatus == 1);
    /* Past the shared region, after a new INIT. */
    Rpc.DrdiStatus = 0;
    MdmFsPut32(Ask + 24, 0xf001);
    assert(MdmFsAppend(&In, Ask, sizeof(Ask)) && Send(0x4014) && Got[1].Data[0] == 0xff && Rpc.DrdiStatus == UINT32_MAX);
    assert(MdmFsAppendWord(&In, 1) && Send(0x4014) && (int32_t)MdmFsGet32(Got[0].Data) == -1 && Rpc.RefusedOp == 0x4014);
}

int main(void)
{
    Rpc.Context = &Rpc;
    Rpc.Random = Seed;
    Rpc.GpioInput = Level;
    New();
    Eint();
    Gpio();
    Drdi();

    assert(Send(0x4004) == 48 && GotCount == 3 && (int32_t)MdmFsGet32(Got[2].Data) == -5);
    uint8_t Name[66] = {0};
    assert(MdmFsAppend(&In, Name, sizeof(Name)) && Send(0x400e) == 104 && Got[1].Bytes == 68);
    for (unsigned I = 0; I < 68; ++I)
        assert(Got[1].Data[I] == 0x0f);
    assert(MdmFsAppendWord(&In, 0));
    Pair(0x4012, 0, 0x6543abcd);
    Pair(0x4012, -2, -2);
    Rpc.RemapQueue = Remap;
    Rpc.QueueContext = &Rpc;
    assert(MdmFsAppend(&In, "\1\0\0\0\2\0\0\0", 8));
    Pair(0x400d, 0, 0);
    assert(Remaps == 1 && LastInterface == 1 && LastQueue == MDM_LHIF_AP_UL_Q0);
    assert(MdmFsAppend(&In, "\5\0\0\0\3\0\0\0", 8));
    Pair(0x400d, 0, 0);
    assert(Remaps == 2 && LastInterface == 5 && LastQueue == MDM_LHIF_AP_UL_Q1);
    assert(MdmFsAppend(&In, "\1\0\0\0\4\0\0\0", 8));
    Pair(0x400d, 0, 0);
    assert(MdmFsAppend(&In, "\25\0\0\0\3\0\0\0", 8));
    Pair(0x400d, 0, 0);
    assert(MdmFsAppendWord(&In, 1));
    Pair(0x400d, -2, -2);
    assert(Remaps == 2);
    assert(MdmFsAppend(&In, Name, 60));
    Pair(0x4016, 0, 0);
    assert(MdmFsAppendWord(&In, 1));
    Pair(0x4017, 0, -1);
    assert(Rpc.RefusedOp == 0x4017);
    Pair(0x4017, 0, 0);
    assert(MdmFsAppend(&In, "abc", 3) && MdmFsAppendWord(&In, 7));
    assert(Send(0x4013) == 40 && GotCount == 2 && Got[0].Bytes == 3 && !memcmp(Got[0].Data, "abc", 3));
    assert(MdmFsAppend(&In, "ro.some.key", 12) && Send(0x400f) && GotCount == 2 && !MdmFsGet32(Got[0].Data) &&
           Got[1].Bytes == 1 && Got[1].Data[0] == 0);
    Pair(0x4010, 0, 0);
    assert(MdmFsAppend(&In, Name, 8));
    Pair(0x4015, -1, -1);
    Pair(0x4321, 1, 0xa5a5);
    assert(Send(0x4008) == 32 && GotCount == 1 && (int32_t)MdmFsGet32(Got[0].Data) == -1 && Rpc.RefusedOp == 0x4008);
    assert((Rpc.Operations & 0x1ff) == 0x1ff && Rpc.LastOp == 0x4008);

    /* Packets stock drops: request index above 2, a short argument, too many. */
    MdmFsPut32(Request + 12, 2);
    Pair(0x4321, 1, 0xa5a5);
    MdmFsPut32(Request + 12, 3);
    assert(!Send(0x4321));
    MdmFsPut32(Request + 12, 0);
    New();
    assert(MdmFsAppendWord(&In, 0));
    MdmFsPut32(Request + 24, 5);
    assert(!Send(0x4012));
    New();
    In.Count = 7;
    assert(!Send(0x4012));
    puts("CCCI RPC packet tests passed");
    return 0;
}
