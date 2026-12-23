/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * NIC capability V2, the default configuration of the stock start sequence
 * (wlanAdapterStart: wlanQueryNicCapabilityV2, wlanUpdateBasicConfig,
 * wlanLoadManufactureData: rlmDomainSendCmd; wlanOnPreNetRegister:
 * cnmInitDbdcSetting), and the adapter-wide set commands: address, radio,
 * power save profile, receive filter. The command layouts are the structures
 * of gen4m include/wsys_cmd_handler_fw.h and include/nic_cmd_event.h.
 */
#include "WlanInternal.h"

#define TAG_SW_VERSION          6U
#define TAG_MAC_ADDR            7U
#define TAG_PHY_CAP             8U
#define BASIC_CONFIG_BYTES      12U
#define DBDC_BYTES              36U
#define PS_PROFILE_BYTES        4U
#define DOMAIN_BYTES            56U
#define RX_FILTER_BYTES         68U
#define MULTICAST_BYTES         200U
#define CONFIG_BW_20_40M         0U
#define CONFIG_BW_20M            1U
#define CONFIG_BW_20_40_80M      2U

static const uint8_t Channels2G[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13};
static const uint8_t Channels5G[] = {36, 40, 44, 48, 52, 56, 60, 64, 100, 104, 108, 112, 116, 120,
                                     124, 128, 132, 136, 140, 144, 149, 153, 157, 161, 165};

/* nicCmdEventQueryNicCapabilityV2: u16 element count, 2 reserved bytes,
 * then {u32 tag, u32 length, body} elements without padding. */
static MTK_WLAN_STATUS ParseCapability(MTK_WLAN_CORE *Core, const uint8_t *Body, uint32_t Bytes)
{
    MTK_WLAN_CAPABILITIES *Caps = &Core->Caps;
    if (Bytes < 4)
        return MtkWlanFirmwareError;
    const uint32_t Count = WlanGet16(Body);
    uint32_t Offset = 4;
    bool Phy = false;
    Caps->MaxChannelWidth = 20;
    for (uint32_t Index = 0; Index < Count; ++Index) {
        if (Bytes - Offset < 8)
            return MtkWlanFirmwareError;
        const uint32_t Tag = WlanGet32(Body + Offset), Length = WlanGet32(Body + Offset + 4);
        const uint8_t *Value = Body + Offset + 8;
        if (Length > Bytes - Offset - 8)
            return MtkWlanFirmwareError;
        switch (Tag) {
        case TAG_MAC_ADDR:
            if (Length >= 6 && !(Value[0] & 1))
                memcpy(Caps->PermanentAddress, Value, 6);
            break;
        case TAG_SW_VERSION:
            if (Length >= 24) {
                Caps->FirmwareVersion = ((uint32_t)WlanGet16(Value) << 16) | WlanGet16(Value + 2);
                for (unsigned Char = 0; Char < 15 && Value[8 + Char] >= 0x20 && Value[8 + Char] < 0x7f; ++Char) {
                    Caps->FirmwareBuild[Char] = (char)Value[8 + Char];
                    Caps->FirmwareBuild[Char + 1] = 0;
                }
            }
            break;
        case TAG_PHY_CAP:
            if (Length >= 12) {
                Phy = true;
                Caps->Bands = (uint8_t)((1U << MtkWlanBand2G) | (Value[2] ? (1U << MtkWlanBand5G) : 0));
                /* CAP_PHY_CAP. This station drives one spatial stream. */
                Caps->SpatialStreams = 1;
                Caps->Ht = Value[0] == 1;
                Caps->Vht = Caps->Ht && Value[1] == 1 && Value[2] == 1;
                if (Value[3] <= 5 && Caps->Ht) {
                    if (Caps->Vht && Value[3] >= 2)
                        Caps->MaxChannelWidth = 80;
                    else if (Value[3] >= 1)
                        Caps->MaxChannelWidth = 40;
                }
            }
            break;
        default:
            break;
        }
        Offset += 8 + Length;
    }
    if (!Phy) {
        /* No PHY tag: what the 1x1 chip is built for. */
        Caps->Bands = (1U << MtkWlanBand2G) | (1U << MtkWlanBand5G);
        Caps->SpatialStreams = 1;
    }
    Caps->Sae = true;                       /* external SAE in the host */
    Caps->ManagementFrameProtection = true; /* CFG_SUPPORT_802_11W */
    Caps->Gcmp = false;
    Caps->MaxScanSsids = MTK_WLAN_MAX_SCAN_SSIDS;
    Caps->MaxScanIeBytes = WLAN_SCAN_IE_BYTES;
    Caps->ChannelCount = 0;
    for (unsigned Index = 0; Index < sizeof(Channels2G); ++Index)
        Caps->Channels[Caps->ChannelCount++] = (MTK_WLAN_CHANNEL){MtkWlanBand2G, Channels2G[Index]};
    if (Caps->Bands & (1U << MtkWlanBand5G))
        for (unsigned Index = 0; Index < sizeof(Channels5G); ++Index)
            Caps->Channels[Caps->ChannelCount++] = (MTK_WLAN_CHANNEL){MtkWlanBand5G, Channels5G[Index]};
    return MtkWlanOk;
}

MTK_WLAN_STATUS WlanConfigResponse(MTK_WLAN_CORE *Core, uint8_t Cid, uint8_t Eid,
                                   const uint8_t *Body, uint32_t Bytes)
{
    if (Cid == WLAN_CMD_GET_NIC_CAPABILITY_V2) {
        if (Eid != WLAN_EVENT_NIC_CAPABILITY_V2)
            return MtkWlanFirmwareError;
        return ParseCapability(Core, Body, Bytes);
    }
    return MtkWlanOk;
}

/* wlanQueryNicCapabilityV2: a query without payload, answered by
 * EVENT_ID_NIC_CAPABILITY_V2. Failure aborts the start, as in stock. */
MTK_WLAN_STATUS WlanQueryCapability(MTK_WLAN_CORE *Core)
{
    uint32_t Detail = 0;
    (void)WlanCommandPayload(Core, 0);
    return WlanCommandWait(Core, WLAN_CMD_GET_NIC_CAPABILITY_V2, false, 0, &Detail);
}

/* rlmDomainSendCmd without single SKU support (the firmware announces none):
 * the default tables of rlm_domain.c, first the channels to scan passively,
 * whose command leaves the DFS flag out, then the supported ones. Regulatory
 * class, band, channel span, first channel, channel count, DFS. */
static MTK_WLAN_STATUS DomainInfo(MTK_WLAN_CORE *Core, bool Passive, uint32_t *Detail)
{
    static const uint8_t Bands[2][6][6] = {
        {{81, 1, 1, 1, 13}, {115, 2, 4, 36, 4}, {118, 2, 4, 52, 4, 1},
         {121, 2, 4, 100, 12, 1}, {125, 2, 4, 149, 8}},
        {{81, 1, 1, 1}, {82, 1, 1, 14}, {115, 2, 4, 36}, {118, 2, 4, 52, 4},
         {121, 2, 4, 100, 12}, {125, 2, 4, 149}},
    };
    uint8_t *Payload = WlanCommandPayload(Core, DOMAIN_BYTES);
    Payload[2] = Passive;
    for (unsigned Index = 0; Index < 6; ++Index)
        memcpy(Payload + 4 + 8 * Index, Bands[Passive][Index], sizeof(Bands[Passive][Index]));
    Payload[52] = CONFIG_BW_20M;       /* 2.4 GHz stays at 20 MHz until OBSS coexistence is implemented */
    Payload[53] = Core->Caps.MaxChannelWidth >= 80 ? CONFIG_BW_20_40_80M :
                  Core->Caps.MaxChannelWidth >= 40 ? CONFIG_BW_20_40M : CONFIG_BW_20M;
    return WlanCommandPost(Core, WLAN_CMD_SET_DOMAIN_INFO, true, DOMAIN_BYTES, Detail);
}

static uint32_t FilterPayload(MTK_WLAN_CORE *Core, uint32_t Filter)
{
    WlanPut32(WlanCommandPayload(Core, RX_FILTER_BYTES), Filter);
    return RX_FILTER_BYTES;
}

static uint32_t MulticastPayload(MTK_WLAN_CORE *Core, const uint8_t *Addresses, uint32_t Count)
{
    uint8_t *Payload = WlanCommandPayload(Core, MULTICAST_BYTES);
    WlanPut32(Payload, Count);
    Payload[4] = WLAN_BSS_INDEX;
    if (Count)
        memcpy(Payload + 8, Addresses, Count * MTK_WLAN_ETH_ALEN);
    return MULTICAST_BYTES;
}

MTK_WLAN_STATUS WlanDefaultConfiguration(MTK_WLAN_CORE *Core)
{
    uint32_t Detail = 0;
    /* wlanUpdateBasicConfig: 802.3 host interface, no checksum offload. */
    (void)WlanCommandPayload(Core, BASIC_CONFIG_BYTES);
    MTK_WLAN_STATUS Status = WlanCommandPost(Core, WLAN_CMD_BASIC_CONFIG, true, BASIC_CONFIG_BYTES, &Detail);
    if (Status == MtkWlanOk)
        Status = DomainInfo(Core, true, &Detail);
    if (Status == MtkWlanOk)
        Status = DomainInfo(Core, false, &Detail);
    if (Status != MtkWlanOk)
        return Status;
    /* wlanLoadManufactureData sends the validated WIFI_CFG_PARAM_STRUCT
     * after domain information and before the remaining adapter setup. The
     * caller has already read and checked this tablet's NVRAM record. */
    if (Core->Platform.Nvram) {
        uint8_t *Nvram = WlanCommandPayload(Core, MTK_WLAN_NVRAM_BYTES);
        memcpy(Nvram, Core->Platform.Nvram, MTK_WLAN_NVRAM_BYTES);
        Status = WlanCommandPost(Core, WLAN_CMD_SET_NVRAM_SETTINGS, true,
                                 MTK_WLAN_NVRAM_BYTES, &Detail);
        if (Status != MtkWlanOk)
            return Status;
    }
    /* cnmUpdateDbdcSetting with DBDC disabled (1x1, ucDbdc 0). */
    uint8_t *Dbdc = WlanCommandPayload(Core, DBDC_BYTES);
    Dbdc[4] = 1;                        /* ucCmdVer */
    WlanPut16(Dbdc + 6, DBDC_BYTES);    /* u2CmdLen */
    Status = WlanCommandPost(Core, WLAN_CMD_SET_DBDC_PARMS, true, DBDC_BYTES, &Detail);
    /* wlanSetMulticastListWorkQueue: without a filter the firmware passes no
     * group frames. */
    if (Status == MtkWlanOk)
        Status = WlanCommandPost(Core, WLAN_CMD_SET_RX_FILTER, true,
                                 FilterPayload(Core, MTK_WLAN_FILTER_ALL_MULTICAST | MTK_WLAN_FILTER_BROADCAST),
                                 &Detail);
    if (Status == MtkWlanOk)
        Status = WlanCommandPost(Core, WLAN_CMD_MAC_MCAST_ADDR, true, MulticastPayload(Core, NULL, 0), &Detail);
    memcpy(Core->Address, Core->Caps.PermanentAddress, MTK_WLAN_ETH_ALEN);
    return Status;
}

static MTK_WLAN_STATUS Ready(const MTK_WLAN_CORE *Core)
{
    if (!Core)
        return MtkWlanInvalid;
    if (!Core->Started)
        return MtkWlanNotReady;
    return Core->Faulted ? MtkWlanDeviceError : MtkWlanOk;
}

MTK_WLAN_STATUS MtkWlanSetAddress(MTK_WLAN_CORE *Core, const uint8_t Address[MTK_WLAN_ETH_ALEN])
{
    MTK_WLAN_STATUS Status = Ready(Core);
    if (Status != MtkWlanOk)
        return Status;
    if (!Address || (Address[0] & 1))
        return MtkWlanInvalid;
    if (memcmp(Core->Address, Address, MTK_WLAN_ETH_ALEN) == 0)
        return MtkWlanOk;
    if (Core->Link != WlanLinkIdle || Core->Scanning)
        return MtkWlanBusy;
    /* The firmware takes the own address when it activates the BSS, which the
     * next scan or join does, and refuses to activate an active one. */
    Status = WlanIdle(Core);
    if (Status == MtkWlanOk)
        memcpy(Core->Address, Address, MTK_WLAN_ETH_ALEN);
    return Status;
}

/* nicConfigPowerSaveProfile. A BSS without TIM leaves no time to sleep. */
MTK_WLAN_STATUS WlanSendPowerMode(MTK_WLAN_CORE *Core)
{
    static const uint8_t Profile[] = {0 /* CAM */, 2 /* Fast_PSP */, 1 /* MAX_PSP */};
    const MTK_WLAN_POWER_MODE Mode = Core->Link == WlanLinkConnected && Core->PortOpen &&
                                   Core->PowerBssNotified && Core->Dtim ?
                                   Core->PowerMode : MtkWlanPowerActive;
    if (Mode == Core->AppliedPowerMode)
        return MtkWlanOk;
    uint8_t *Payload = WlanCommandPayload(Core, PS_PROFILE_BYTES);
    Payload[0] = WLAN_BSS_INDEX;
    Payload[1] = Profile[Mode];
    const MTK_WLAN_STATUS Status = WlanCommandSend(Core, WLAN_CMD_POWER_SAVE_MODE, true,
                                                 PS_PROFILE_BYTES, WlanWaitNone, NULL);
    if (Status == MtkWlanOk)
        Core->AppliedPowerMode = Mode;
    return Status;
}

MTK_WLAN_POWER_MODE MtkWlanCurrentPowerMode(const MTK_WLAN_CORE *Core)
{
    return Core && Core->Started ? Core->AppliedPowerMode : MtkWlanPowerActive;
}

MTK_WLAN_STATUS MtkWlanSetPowerMode(MTK_WLAN_CORE *Core, MTK_WLAN_POWER_MODE Mode)
{
    MTK_WLAN_STATUS Status = Ready(Core);
    if (Status != MtkWlanOk)
        return Status;
    if ((unsigned)Mode > MtkWlanPowerSaveMax)
        return MtkWlanInvalid;
    Core->PowerMode = Mode;
    /* Otherwise the first beacon of the next connection sends it. */
    return WlanSendPowerMode(Core);
}

/* There is no radio-off firmware command on the stock Linux path
 * (NIC_POWER_CTRL powers the whole function down). Radio off ends the scan
 * and the link, which leaves the BSS inactive, and refuses scan/connect. */
MTK_WLAN_STATUS MtkWlanSetRadio(MTK_WLAN_CORE *Core, bool On)
{
    MTK_WLAN_STATUS Status = Ready(Core);
    if (Status != MtkWlanOk)
        return Status;
    Core->RadioOn = On;
    if (On)
        return MtkWlanOk;
    (void)MtkWlanScanAbort(Core);
    Status = MtkWlanDisconnect(Core, 3);
    return Status == MtkWlanOk ? Ready(Core) : Status;
}

MTK_WLAN_STATUS MtkWlanSetReceiveFilter(MTK_WLAN_CORE *Core, uint32_t Filter)
{
    MTK_WLAN_STATUS Status = Ready(Core);
    if (Status != MtkWlanOk)
        return Status;
    const uint32_t Bytes = FilterPayload(Core, Filter & MTK_WLAN_FILTER_SUPPORTED);
    return WlanCommandSend(Core, WLAN_CMD_SET_RX_FILTER, true, Bytes, WlanWaitNone, NULL);
}

MTK_WLAN_STATUS MtkWlanSetMulticastList(MTK_WLAN_CORE *Core, const uint8_t *Addresses, uint32_t Count)
{
    MTK_WLAN_STATUS Status = Ready(Core);
    if (Status != MtkWlanOk)
        return Status;
    if (Count > MTK_WLAN_MAX_MULTICAST || (Count && !Addresses))
        return MtkWlanInvalid;
    const uint32_t Bytes = MulticastPayload(Core, Addresses, Count);
    return WlanCommandSend(Core, WLAN_CMD_MAC_MCAST_ADDR, true, Bytes, WlanWaitNone, NULL);
}
