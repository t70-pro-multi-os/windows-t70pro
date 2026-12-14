/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "MdRpc.h"
#include "CcifHif.h"
#include "FsTransport.h"
#include <string.h>

enum {
    RpcSimEint = 0x4005,
    RpcGpioAdc = 0x400d,
    RpcDtsiQuery = 0x400e,
    RpcTrng = 0x4012,
    RpcMaxArgs = 6,
    RpcHeaderBytes = 24
};

static int32_t SimEint(const MDM_FS_ARG *Args, uint32_t Count, uint32_t *Value)
{
    if (Count < 3 || !Args[0].Bytes || Args[2].Bytes != sizeof(uint32_t))
        return -2; /* FS_PARAM_ERROR */

    /* Attribute order is enum sim_hot_plug_eint_queryType in port_rpc.h.
       DT interrupt type 8 is active-low level. Stock RPC reports microseconds
       of debounce in milliseconds and uses src_pin's second cell, not a GPIO. */
    static const struct {
        char Name[sizeof("MD1_SIM1_HOT_PLUG_EINT")];
        uint32_t Attr[7];
    } Slots[] = {
        {"MD1_SIM1_HOT_PLUG_EINT", {0, 10, 0, 0, 0, 0, 1}},
        {"MD1_SIM2_HOT_PLUG_EINT", {1, 10, 0, 0, 0, 0, 2}}
    };
    const uint32_t Type = MdmFsGet32(Args[2].Data);
    if (Type >= sizeof(Slots[0].Attr) / sizeof(Slots[0].Attr[0]))
        return -14; /* ERR_SIM_HOT_PLUG_QUERY_TYPE */

    uint32_t NameBytes = Args[0].Bytes;
    if (Args[0].Data[NameBytes - 1] == 0)
        --NameBytes;
    for (unsigned Slot = 0; Slot < sizeof(Slots) / sizeof(Slots[0]); ++Slot) {
        if (NameBytes == sizeof(Slots[Slot].Name) - 1 &&
            memcmp(Args[0].Data, Slots[Slot].Name, NameBytes) == 0) {
            *Value = Slots[Slot].Attr[Type];
            return 0;
        }
    }
    return -15; /* ERR_SIM_HOT_PLUG_QUERY_STRING */
}

uint32_t MdmRpcReply(const uint8_t *Request, uint32_t Bytes,
    uint8_t Reply[MDM_RPC_REPLY_BYTES], bool (*Random)(uint32_t *Value))
{
    if (Bytes < RpcHeaderBytes || Bytes > 2048 || MdmFsGet32(Request + 4) != Bytes)
        return 0;
    const uint32_t Reserved = MdmFsGet32(Request + 12);
    if (Reserved >= 2)
        return 0;
    const uint32_t Code = MdmFsGet32(Request + 16);
    const uint32_t Count = MdmFsGet32(Request + 20);
    uint32_t Offset = RpcHeaderBytes;
    MDM_FS_ARG Args[RpcMaxArgs];
    bool Valid = Count <= RpcMaxArgs;
    for (uint32_t I = 0; Valid && I < Count; ++I) {
        if (Bytes - Offset < 4) {
            Valid = false;
            break;
        }
        const uint32_t Length = MdmFsGet32(Request + Offset);
        Offset += 4;
        if (Length > Bytes - Offset) {
            Valid = false;
            break;
        }
        const uint32_t Padded = (Length + 3U) & ~3U;
        if (Padded > Bytes - Offset) {
            Valid = false;
            break;
        }
        Args[I] = (MDM_FS_ARG){Request + Offset, Length};
        Offset += Padded;
    }
    Valid &= Offset == Bytes;

    MDM_FS_RESULT Out = {Reply, RpcHeaderBytes, MDM_RPC_REPLY_BYTES, 0};
    if (Code == RpcSimEint) {
        uint32_t Attribute = 0;
        const int32_t Status = Valid ? SimEint(Args, Count, &Attribute) : -2;
        (void)MdmFsAppendWord(&Out, (uint32_t)Status);
        (void)MdmFsAppendWord(&Out, Status ? (uint32_t)Status : Attribute);
    } else if (Valid && Count == 1 && Code == RpcTrng) {
        uint32_t Value = 0;
        const uint32_t Status = Random && Random(&Value) ? 0 : UINT32_C(0xfffffffb);
        (void)MdmFsAppendWord(&Out, Status);
        (void)MdmFsAppendWord(&Out, Status ? Status : Value);
    } else if (Valid && Count == 1 && Code == RpcDtsiQuery && Args[0].Bytes == 66) {
        // The stock tablet DT has no mediatek,md_attr_node.
        uint8_t Missing[68];
        memset(Missing, 0x0f, sizeof(Missing));
        (void)MdmFsAppendWord(&Out, 0);
        (void)MdmFsAppend(&Out, Missing, sizeof(Missing));
    } else {
        const uint32_t Error = Valid ? UINT32_MAX : UINT32_C(0xfffffffe);
        (void)MdmFsAppendWord(&Out, Error);
        if (Code == RpcDtsiQuery || Code == RpcGpioAdc || Code == RpcTrng)
            (void)MdmFsAppendWord(&Out, Error);
    }

    MdmFsPut32(Reply, 0);
    MdmFsPut32(Reply + 4, Out.Bytes);
    MdmFsPut32(Reply + 8, MTK_CCCI_RPC_TX);
    MdmFsPut32(Reply + 12, Reserved);
    MdmFsPut32(Reply + 16, Code | 0xffff0000U);
    MdmFsPut32(Reply + 20, Out.Count);
    return Out.Bytes;
}
