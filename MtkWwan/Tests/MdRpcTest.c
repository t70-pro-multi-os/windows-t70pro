/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "../CcifHif.h"
#include "../FsTransport.h"
#include "../MdRpc.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static uint8_t Request[128], Reply[MDM_RPC_REPLY_BYTES];

static uint32_t Send(MDM_FS_RESULT *Input, uint32_t Code)
{
    MdmFsPut32(Request + 4, Input->Bytes);
    MdmFsPut32(Request + 12, 1);
    MdmFsPut32(Request + 16, Code);
    MdmFsPut32(Request + 20, Input->Count);
    return MdmRpcReply(Request, Input->Bytes, Reply, NULL);
}

static void CheckEint(MDM_FS_RESULT *Input, int32_t Status, uint32_t Attribute)
{
    assert(Send(Input, 0x4005) == 40);
    assert(MdmFsGet32(Reply + 4) == 40 && MdmFsGet32(Reply + 8) == MTK_CCCI_RPC_TX);
    assert(MdmFsGet32(Reply + 12) == 1 && MdmFsGet32(Reply + 16) == UINT32_C(0xffff4005));
    assert(MdmFsGet32(Reply + 20) == 2 && MdmFsGet32(Reply + 24) == 4);
    assert(MdmFsGet32(Reply + 28) == (uint32_t)Status && MdmFsGet32(Reply + 32) == 4);
    assert(MdmFsGet32(Reply + 36) == (Status ? (uint32_t)Status : Attribute));
}

static MDM_FS_RESULT SimRequest(const char *Name, uint32_t NameBytes, uint32_t Type)
{
    MDM_FS_RESULT Data = {Request, 24, sizeof(Request), 0};
    assert(MdmFsAppend(&Data, Name, NameBytes));
    assert(MdmFsAppendWord(&Data, 0x1234)); /* stock handler ignores argument 1 */
    assert(MdmFsAppendWord(&Data, Type));
    return Data;
}

static bool TestRandom(uint32_t *Value)
{
    *Value = UINT32_C(0x6543abcd);
    return true;
}

int main(void)
{
    const char Sim1[] = "MD1_SIM1_HOT_PLUG_EINT";
    const char Sim2[] = "MD1_SIM2_HOT_PLUG_EINT";
    const uint32_t Slot1[] = {0, 10, 0, 0, 0, 0, 1};
    const uint32_t Slot2[] = {1, 10, 0, 0, 0, 0, 2};
    for (unsigned I = 0; I < 7; ++I) {
        MDM_FS_RESULT Input = SimRequest(Sim1, sizeof(Sim1) - 1, I);
        CheckEint(&Input, 0, Slot1[I]);
        Input = SimRequest(Sim2, sizeof(Sim2), I);
        CheckEint(&Input, 0, Slot2[I]);
    }

    MDM_FS_RESULT Invalid = SimRequest(Sim1, sizeof(Sim1) - 1, 7);
    CheckEint(&Invalid, -14, 0);
    Invalid = SimRequest(Sim1, sizeof(Sim1) - 2, 0);
    CheckEint(&Invalid, -15, 0);
    Invalid = SimRequest(Sim1, 0, 0);
    CheckEint(&Invalid, -2, 0);
    Invalid = SimRequest(Sim2, sizeof(Sim2), 0);
    --Invalid.Count;
    CheckEint(&Invalid, -2, 0);
    ++Invalid.Count;
    --Invalid.Bytes;
    CheckEint(&Invalid, -2, 0);
    MdmFsPut32(Request + 12, 2);
    assert(MdmRpcReply(Request, Invalid.Bytes, Reply, NULL) == 0);

    MDM_FS_RESULT Other = {Request, 24, sizeof(Request), 0};
    uint8_t Query[66] = {0};
    assert(MdmFsAppend(&Other, Query, sizeof(Query)));
    assert(Send(&Other, 0x400e) == 104 && MdmFsGet32(Reply + 32) == 68);
    for (unsigned I = 36; I < 104; ++I)
        assert(Reply[I] == 0x0f);
    Other = (MDM_FS_RESULT){Request, 24, sizeof(Request), 0};
    assert(MdmFsAppendWord(&Other, 0));
    assert(Send(&Other, 0x4012) == 40 && MdmFsGet32(Reply + 36) == UINT32_C(0xfffffffb));
    assert(MdmRpcReply(Request, Other.Bytes, Reply, TestRandom) == 40);
    assert(MdmFsGet32(Reply + 28) == 0 && MdmFsGet32(Reply + 36) == UINT32_C(0x6543abcd));
    puts("CCCI RPC packet tests passed");
    return 0;
}
