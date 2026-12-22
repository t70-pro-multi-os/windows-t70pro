/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "MdRpc.h"
#include "CcifHif.h"
#include "FsTransport.h"
#include <string.h>

enum { /* enum RPC_OP_ID */
    RpcTddEintNumber = 0x4001,
    RpcGpioNumber = 0x4002,
    RpcAdcNumber = 0x4003,
    RpcEmiClockType = 0x4004,
    RpcEintAttribute = 0x4005,
    RpcGpioValue = 0x4006,
    RpcAdcValue = 0x4007,
    RpcGpioAdc = 0x4009,
    RpcLhifMapping = 0x400d,
    RpcDtsiQuery = 0x400e,
    RpcSystemProperty = 0x400f,
    RpcSarTableIndex = 0x4010,
    RpcTrng = 0x4012,
    RpcCardType = 0x4013,
    RpcAmmsDrdi = 0x4014,
    RpcSaveCapabilityId = 0x4015,
    RpcEcidData = 0x4016,
    RpcUfsIoBlock = 0x4017,
    RpcIntegrationTest = 0x4321,
    RpcMaxArgs = 6,
    RpcHeaderBytes = 24,
    RpcParamError = -2,
    RpcFunctionFail = -5,
    /* ccci_auxadc.c on this tablet: no stock image has mt6577_auxadc.ko, so
     * its probe is deferred for good and leaves channel 0 and sample -1. */
    AdcChannel = 0,
    AdcSample = -1
};

/* get_eint_attr_DTSVal. */
static int32_t SimEint(const MDM_FS_ARG *Args, uint32_t Count, uint32_t *Value)
{
    if (Count < 3 || !Args[0].Bytes || Args[2].Bytes < sizeof(uint32_t))
        return RpcParamError;

    /* Attribute order is enum sim_hot_plug_eint_queryType in port_rpc.h.
       DT interrupt type 8 is active-low level. Stock RPC reports microseconds
       of debounce in milliseconds and uses src_pin's second cell, not a GPIO. */
    static const struct {
        char Modem[sizeof("MD1_SIM1_HOT_PLUG_EINT")], Tree[sizeof("MD1-SIM1-HOT-PLUG-EINT")];
        uint32_t Attr[7];
    } Slots[] = {
        {"MD1_SIM1_HOT_PLUG_EINT", "MD1-SIM1-HOT-PLUG-EINT", {0, 10, 0, 0, 0, 0, 1}},
        {"MD1_SIM2_HOT_PLUG_EINT", "MD1-SIM2-HOT-PLUG-EINT", {1, 10, 0, 0, 0, 0, 2}}
    };
    const char *Name = (const char *)Args[0].Data;
    const uint32_t Type = MdmFsGet32(Args[2].Data);
    if (Type >= sizeof(Slots[0].Attr) / sizeof(Slots[0].Attr[0]))
        return -12; /* ERR_SIM_HOT_PLUG_QUERY_TYPE */
    for (unsigned Slot = 0; Slot < sizeof(Slots) / sizeof(Slots[0]); ++Slot) {
        if (!strncmp(Name, Slots[Slot].Modem, Args[0].Bytes) || !strncmp(Name, Slots[Slot].Tree, Args[0].Bytes)) {
            *Value = Slots[Slot].Attr[Type];
            return 0;
        }
    }
    return -11; /* ERR_SIM_HOT_PLUG_QUERY_STRING */
}

/* gpio_mapping_table of port_rpc.c with the pins of the stock DT node
 * gpio_usage_mapping (pin and modem number are equal there); 0 = no property. */
static const struct {
    char Modem[34], Tree[37];
    uint8_t Pin;
} Gpios[] = {
#define FDD(Digit, Ordinal, Pin) \
    {"GPIO_FDD_Band_Support_Detection_" Digit, "GPIO_FDD_BAND_SUPPORT_DETECT_" Ordinal "_PIN", Pin}
#define SAME(Name, Pin) {Name, Name, Pin}
    FDD("1", "1ST", 0x6f), FDD("2", "2ND", 0), FDD("3", "3RD", 0), FDD("4", "4TH", 0), FDD("5", "5TH", 0),
    FDD("6", "6TH", 0), FDD("7", "7TH", 0), FDD("8", "8TH", 0), FDD("9", "9TH", 0), FDD("A", "ATH", 0),
    SAME("GPIO_RF_PWREN_RST_PIN", 0),
    SAME("GPIO_SIM1_HOT_PLUG", 0x17), SAME("GPIO_SIM2_HOT_PLUG", 0x18),
    SAME("GPIO_SIM2_SCLK", 0x50), SAME("GPIO_SIM2_SRST", 0x51), SAME("GPIO_SIM2_SIO", 0x52),
    SAME("GPIO_SIM1_SIO", 0x4f), SAME("GPIO_SIM1_SRST", 0x4e), SAME("GPIO_SIM1_SCLK", 0x4d),
#undef SAME
#undef FDD
};

static uint32_t NameLength(const uint8_t *Name, uint32_t Bytes)
{
    const uint8_t *End = memchr(Name, 0, Bytes);
    return End ? (uint32_t)(End - Name) : Bytes;
}

/* get_md_gpio_info: the first modem name equal over the given length, else
 * the request as a property name. */
static int32_t GpioNumber(const uint8_t *Name, uint32_t Bytes)
{
    const uint32_t Length = NameLength(Name, Bytes);
    unsigned Index;
    for (Index = 0; Index < sizeof(Gpios) / sizeof(Gpios[0]); ++Index)
        if (!strncmp((const char *)Name, Gpios[Index].Modem, Bytes)) {
            if (Gpios[Index].Pin)
                return Gpios[Index].Pin;
            break;
        }
    for (Index = 0; Index < sizeof(Gpios) / sizeof(Gpios[0]); ++Index)
        if (Gpios[Index].Pin && strlen(Gpios[Index].Tree) == Length && !memcmp(Name, Gpios[Index].Tree, Length))
            return Gpios[Index].Pin;
    return -1;
}

/* ccci_rpc_get_gpio_adc and its v2: the packed request holds the masks, the
 * pin names, the pin numbers, the ADC name, channel and sample count. A level
 * asked for by number is 0: gpio_get_value finds no chip for a pin number of
 * the modem, because chips start at GPIO_DYNAMIC_BASE (512). */
static bool GpioAdc(MDM_RPC *Rpc, const MDM_FS_ARG *Arg, MDM_FS_RESULT *Out)
{
    enum { NameBytes = 34, AdcNameBytes = 33, WantPin = 1, WantValue = 2, WantAdcPin = 0x10, WantAdcValue = 0x20 };
    const bool V2 = Arg->Bytes == 425;
    if (!V2 && Arg->Bytes != 157)
        return false;
    const uint32_t Pins = V2 ? 10 : 3, Masks = V2 ? 4 : 2;
    const uint8_t *In = Arg->Data, *Count = In + Masks + Pins * (NameBytes + 4) + AdcNameBytes + 4;
    const uint32_t Want = V2 ? (uint32_t)(In[0] | In[1] << 8) : In[0];
    const uint32_t Valid = V2 ? (uint32_t)(In[2] | In[3] << 8) : In[1];
    uint8_t Reply[88];
    const uint32_t ReplyBytes = Pins * 8 + 8;
    memset(Reply, 0x0f, sizeof(Reply)); /* 0xF for failure */
    for (uint32_t Pin = 0; Pin < Pins; ++Pin) {
        uint32_t Value = 0;
        if (!(Valid & (1U << Pin)))
            continue;
        if (Want & WantPin) {
            const uint8_t *Name = In + Masks + Pin * NameBytes;
            const int32_t Number = GpioNumber(Name, NameLength(Name, NameBytes));
            if (Number < 0)
                continue;
            MdmFsPut32(Reply + Pin * 4, (uint32_t)Number);
            Value = Rpc->GpioInput(Rpc->Context, (uint32_t)Number);
        }
        if (Want & WantValue)
            MdmFsPut32(Reply + (Pins + Pin) * 4, Value);
    }
    if (Want & WantAdcPin)
        MdmFsPut32(Reply + Pins * 8, AdcChannel);
    if (Want & WantAdcValue) /* the sum of the samples */
        MdmFsPut32(Reply + Pins * 8 + 4, (uint32_t)AdcSample * MdmFsGet32(Count));
    (void)MdmFsAppendWord(Out, 0);
    (void)MdmFsAppend(Out, Reply, ReplyBytes);
    return true;
}

/* ccci_rpcd AMMS_DRDI_CONTROL, a 188-byte request: 1 checks the image pairs
 * the modem was built for, 2 copies pieces of the md1drdi image into the
 * AMMS DRDI shared memory. */
static int32_t AmmsDrdi(MDM_RPC *Rpc, const MDM_FS_ARG *Arg, uint8_t Reply[8])
{
    const uint8_t *In = Arg->Data;
    if (Arg->Bytes != 0xbc)
        return -1;
    Reply[1] = In[1];
    if (In[0] == 1) {
        Rpc->DrdiStatus = UINT32_MAX;
        Reply[4] = 3;
        if (!Rpc->Drdi || In[4] != 3 || In[5] > MDM_RPC_DRDI_PAIRS) {
            Reply[0] = Reply[6] = 0xff;
            return -1;
        }
        Rpc->DrdiPairs = In[5];
        for (uint32_t Pair = 0; Pair < Rpc->DrdiPairs; ++Pair)
            if ((uint64_t)MdmFsGet32(In + 8 + 8 * Pair) + MdmFsGet32(In + 12 + 8 * Pair) > Rpc->DrdiBytes) {
                Reply[0] = 0xfe;
                Reply[6] = 0xff;
                return -1;
            }
        Rpc->DrdiStatus = 0;
        return 0;
    }
    if (In[0] != 2) {
        Reply[0] = 0xff;
        return -1;
    }
    if (Rpc->DrdiStatus == 1)
        return 0;
    for (uint32_t Pair = 0; Pair < Rpc->DrdiPairs; ++Pair) {
        const uint32_t Source = MdmFsGet32(In + 8 + 12 * Pair), Target = MdmFsGet32(In + 12 + 12 * Pair);
        const uint32_t Bytes = MdmFsGet32(In + 16 + 12 * Pair);
        if (!Bytes)
            continue;
        if (Bytes > Rpc->DrdiSharedBytes || Target > Rpc->DrdiSharedBytes - Bytes ||
            (uint64_t)Source + Bytes > Rpc->DrdiBytes) {
            Rpc->DrdiStatus = UINT32_MAX;
            Reply[0] = 0xff;
            return -1;
        }
        memcpy(Rpc->DrdiShared + Target, Rpc->Drdi + Source, Bytes);
    }
    Reply[4] = In[4] == 1 ? 0 : 0xff;
    Rpc->DrdiStatus = In[4] == 1;
    return 0;
}

static bool OneArgument(uint32_t Code)
{
    return Code == RpcGpioValue || Code == RpcAdcValue || Code == RpcGpioAdc || Code == RpcLhifMapping ||
           Code == RpcDtsiQuery || Code == RpcTrng || Code == RpcEcidData;
}

uint32_t MdmRpcReply(MDM_RPC *Rpc, const uint8_t *Request, uint32_t Bytes)
{
    if (Bytes < RpcHeaderBytes || Bytes > MDM_RPC_BYTES || MdmFsGet32(Request + 12) > 2 ||
        MdmFsGet32(Request + 20) > RpcMaxArgs)
        return 0;
    const uint32_t Code = MdmFsGet32(Request + 16), Count = MdmFsGet32(Request + 20);
    MDM_FS_ARG Args[RpcMaxArgs];
    uint32_t Offset = RpcHeaderBytes;
    for (uint32_t I = 0; I < Count; ++I) {
        if (Bytes - Offset < 4 || MdmFsGet32(Request + Offset) > Bytes - Offset - 4)
            return 0;
        Args[I] = (MDM_FS_ARG){Request + Offset + 4, MdmFsGet32(Request + Offset)};
        Offset += 4 + ((Args[I].Bytes + 3U) & ~3U);
        if (Offset > Bytes)
            Offset = Bytes;
    }

    MDM_FS_RESULT Out = {Rpc->Reply, RpcHeaderBytes, sizeof(Rpc->Reply), 0};
    int32_t Pair[2] = {0, 0};
    uint32_t Words = 2;
    bool Refused = false;
    if (Code - RpcTddEintNumber < 32U)
        Rpc->Operations |= 1U << (Code - RpcTddEintNumber);
    Rpc->LastOp = Code;
    if (OneArgument(Code) && Count != 1) {
        Pair[0] = Pair[1] = RpcParamError;
        Refused = true;
    } else switch (Code) {
    case RpcTddEintNumber:
    case RpcGpioNumber:
    case RpcAdcNumber:
        Pair[1] = Count < 2 || !Args[0].Bytes ? RpcParamError :
                  Code == RpcAdcNumber ? AdcChannel :
                  Code == RpcGpioNumber ? GpioNumber(Args[0].Data, Args[0].Bytes) : -1;
        if (Pair[1] == -1)
            Pair[1] = RpcFunctionFail;
        Pair[0] = Pair[1];
        break;
    case RpcEmiClockType: /* get_dram_type_clk fails */
        Pair[0] = Pair[1] = Count ? RpcParamError : RpcFunctionFail;
        (void)MdmFsAppendWord(&Out, (uint32_t)Pair[0]);
        break;
    case RpcEintAttribute: {
        uint32_t Attribute = 0;
        Pair[0] = SimEint(Args, Count, &Attribute);
        Pair[1] = Pair[0] ? Pair[0] : (int32_t)Attribute;
        break;
    }
    case RpcAdcValue:
        Pair[0] = Pair[1] = AdcSample;
        break;
    case RpcGpioAdc:
        Refused = !GpioAdc(Rpc, &Args[0], &Out);
        Words = Refused ? 2 : 0;
        Pair[0] = Pair[1] = RpcParamError;
        break;
    case RpcLhifMapping: {
        /* port_rpc.c: ccci_rpc_remap_queue runs before the two-word reply.
         * Unsupported channels and queue IDs leave the current mapping alone. */
        if (Args[0].Bytes < 8) {
            Pair[0] = Pair[1] = RpcParamError;
            Refused = true;
            break;
        }
        const uint32_t Interface = MdmFsGet32(Args[0].Data);
        const uint32_t Queue = MdmFsGet32(Args[0].Data + 4);
        if (Interface < MDM_CCMNI_INTERFACES &&
            (Queue == MDM_LHIF_AP_UL_Q0 || Queue == MDM_LHIF_AP_UL_Q1) && Rpc->RemapQueue)
            Rpc->RemapQueue(Rpc->QueueContext, Interface, Queue);
        break;
    }
    case RpcGpioValue:   /* by number; see GpioAdc */
    case RpcEcidData:
        break;
    case RpcDtsiQuery: { /* LK gives both values of mediatek,md_attr_node as 0x0f0f0f0f too */
        uint8_t Missing[68];
        memset(Missing, 0x0f, sizeof(Missing));
        (void)MdmFsAppendWord(&Out, 0);
        (void)MdmFsAppend(&Out, Missing, sizeof(Missing));
        Words = 0;
        break;
    }
    case RpcTrng: {
        uint32_t Seed = 0;
        Refused = !Rpc->Random || !Rpc->Random(&Seed);
        Pair[0] = Refused ? RpcFunctionFail : 0;
        Pair[1] = (int32_t)Seed;
        break;
    }
    case RpcUfsIoBlock:
        /* ccci_ufs_io_operate gives 0 only once ufs_mtk_cali_hold or its
         * release worked; nothing here can hold the disk for the modem. */
        Refused = Count == 1;
        Pair[1] = Refused ? -1 : 0;
        break;
    case RpcCardType: /* the request comes back as it is */
        memcpy(Rpc->Reply, Request, Bytes);
        Out.Bytes = Bytes;
        Out.Count = Count;
        Words = 0;
        break;
    case RpcSystemProperty: /* an unset property: length 0 and "" */
        (void)MdmFsAppendWord(&Out, 0);
        (void)MdmFsAppend(&Out, "", 1);
        Words = 0;
        break;
    case RpcSarTableIndex:
        break;
    case RpcAmmsDrdi: {
        uint8_t Reply[8] = {0};
        MDM_FS_ARG None = {0};
        const int32_t Status = AmmsDrdi(Rpc, Count ? &Args[0] : &None, Reply);
        (void)MdmFsAppendWord(&Out, (uint32_t)Status);
        (void)MdmFsAppend(&Out, Reply, sizeof(Reply));
        Refused = Status != 0;
        Words = 0;
        break;
    }
    case RpcSaveCapabilityId: /* the para partition is not written from here */
        Pair[0] = Pair[1] = -1;
        Refused = true;
        break;
    case RpcIntegrationTest:
        Pair[0] = 1;
        Pair[1] = 0xa5a5;
        break;
    default: /* FS_NO_OP */
        Pair[0] = -1;
        Words = 1;
        Refused = true;
        break;
    }
    for (uint32_t I = 0; I < Words; ++I)
        (void)MdmFsAppendWord(&Out, (uint32_t)Pair[I]);
    if (Refused)
        Rpc->RefusedOp = Code;

    memcpy(Rpc->Reply, Request, 16);
    MdmFsPut32(Rpc->Reply + 4, Out.Bytes);
    MdmFsPut32(Rpc->Reply + 8, MTK_CCCI_RPC_TX);
    MdmFsPut32(Rpc->Reply + 16, Code | 0xffff0000U);
    MdmFsPut32(Rpc->Reply + 20, Out.Count);
    return Out.Bytes;
}
