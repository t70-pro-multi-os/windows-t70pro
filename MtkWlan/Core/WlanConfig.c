/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * NIC capability V2, the default configuration of the stock start sequence
 * (wlanAdapterStart: wlanQueryNicCapabilityV2, wlanUpdateBasicConfig;
 * wlanOnPreNetRegister: cnmInitDbdcSetting), and the adapter-wide set
 * commands: address, radio, power save profile, country.
 *
 * Source-derived: CMD/EVENT numbers and the DBDC and DOMAIN_INFO_V2 payloads
 * come from the reconstructed mindone_wsys_cmd.h of the reference tree;
 * WIFI_CMD, CMD_BASIC_CONFIG, CMD_PS_PROFILE, CMD_SET_DOMAIN_INFO and the
 * capability TLV structures are original MediaTek definitions.
 */
#include "WlanInternal.h"

#define TAG_SINGLE_SKU          3U
#define TAG_HW_VERSION          5U
#define TAG_SW_VERSION          6U
#define TAG_MAC_ADDR            7U
#define TAG_PHY_CAP             8U
#define BASIC_CONFIG_BYTES      12U
#define DBDC_BYTES              36U
#define PS_PROFILE_BYTES        4U

static const uint8_t Channels2G[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13};
static const uint8_t Channels5G[] = {36, 40, 44, 48, 52, 56, 60, 64, 100, 104, 108, 112, 116, 120,
                                     124, 128, 132, 136, 140, 144, 149, 153, 157, 161, 165};

static bool Dfs(uint8_t Channel)
{
    return Channel >= 52 && Channel <= 144;
}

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
                Caps->Ht = Value[0] != 0;
                Caps->Vht = Value[1] != 0;
                Caps->Bands = (uint8_t)((1U << MtkWlanBand2G) | (Value[2] ? (1U << MtkWlanBand5G) : 0));
                Caps->SpatialStreams = Value[4] ? Value[4] : 1;
                Core->RxLdpc = Value[7] != 0;
            }
            break;
        case TAG_SINGLE_SKU:
            Core->SingleSku = true;
            break;
        default:
            break;
        }
        Offset += 8 + Length;
    }
    if (!Phy) {
        /* No PHY tag: what the 1x1 chip is built for. */
        Caps->Ht = true;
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
MTK_WLAN_STATUS WlanQueryCapability(MTK_WLAN_CORE *Core, MTK_WLAN_CAPABILITIES *Caps)
{
    uint32_t Detail = 0;
    (void)Caps;
    (void)WlanCommandPayload(Core, 0);
    return WlanCommandWait(Core, WLAN_CMD_GET_NIC_CAPABILITY_V2, false, 0, &Detail);
}

MTK_WLAN_STATUS WlanDefaultConfiguration(MTK_WLAN_CORE *Core)
{
    uint32_t Detail = 0;
    /* wlanUpdateBasicConfig: 802.3 host interface, no checksum offload. */
    (void)WlanCommandPayload(Core, BASIC_CONFIG_BYTES);
    MTK_WLAN_STATUS Status = WlanCommandPost(Core, WLAN_CMD_BASIC_CONFIG, true, BASIC_CONFIG_BYTES, &Detail);
    if (Status != MtkWlanOk)
        return Status;
    /* cnmUpdateDbdcSetting with DBDC disabled (1x1, ucDbdc 0). */
    uint8_t *Dbdc = WlanCommandPayload(Core, DBDC_BYTES);
    Dbdc[4] = 1;                        /* ucCmdVer */
    WlanPut16(Dbdc + 6, DBDC_BYTES);    /* u2CmdLen */
    Status = WlanCommandPost(Core, WLAN_CMD_SET_DBDC_PARMS, true, DBDC_BYTES, &Detail);
    if (Status != MtkWlanOk)
        return Status;
    memcpy(Core->Address, Core->Caps.PermanentAddress, MTK_WLAN_ETH_ALEN);
    Core->Country[0] = '0';
    Core->Country[1] = '0';
    return MtkWlanOk;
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
    if (Core->Link != WlanLinkIdle || Core->Scanning)
        return MtkWlanBusy;
    memcpy(Core->Address, Address, MTK_WLAN_ETH_ALEN);
    /* The firmware learns the own address only from BSS_ACTIVATE_CTRL. */
    return Core->BssActive ? WlanActivateBss(Core, true) : MtkWlanOk;
}

MTK_WLAN_STATUS MtkWlanSetPowerMode(MTK_WLAN_CORE *Core, MTK_WLAN_POWER_MODE Mode)
{
    static const uint8_t Profile[] = {0 /* CAM */, 2 /* Fast_PSP */, 1 /* MAX_PSP */};
    MTK_WLAN_STATUS Status = Ready(Core);
    if (Status != MtkWlanOk)
        return Status;
    if ((unsigned)Mode > MtkWlanPowerSaveMax)
        return MtkWlanInvalid;
    uint8_t *Payload = WlanCommandPayload(Core, PS_PROFILE_BYTES);
    Payload[0] = WLAN_BSS_INDEX;
    Payload[1] = Profile[Mode];
    Status = WlanCommandSend(Core, WLAN_CMD_POWER_SAVE_MODE, true, PS_PROFILE_BYTES, WlanWaitNone, 0, NULL);
    if (Status == MtkWlanOk)
        Core->PowerMode = Mode;
    return Status;
}

/* There is no radio-off firmware command on the stock Linux path
 * (NIC_POWER_CTRL powers the whole function down). Radio off ends the scan
 * and the link, deactivates the BSS and refuses scan/connect until on. */
MTK_WLAN_STATUS MtkWlanSetRadio(MTK_WLAN_CORE *Core, bool On)
{
    MTK_WLAN_STATUS Status = Ready(Core);
    if (Status != MtkWlanOk)
        return Status;
    if (On) {
        Core->RadioOn = true;
        return MtkWlanOk;
    }
    if (Core->Scanning) {
        // Keep the BSS available while the firmware drain is pending.
        Status = MtkWlanScanAbort(Core);
        if (Status != MtkWlanOk)
            return Status;
    }
    if (Core->Link != WlanLinkIdle) {
        Status = MtkWlanDisconnect(Core, 3);
        if (Status != MtkWlanOk)
            return Status;
    }
    if (Core->Faulted)
        return MtkWlanDeviceError;
    if (Core->BssActive) {
        Status = WlanActivateBss(Core, false);
        if (Status != MtkWlanOk)
            return Status;
    }
    Core->RadioOn = false;
    return MtkWlanOk;
}

/* rlmDomainSendDomainInfoCmd: V2 (channel list) when the firmware reported
 * the single-SKU capability, the legacy sub-band form otherwise. */
MTK_WLAN_STATUS MtkWlanSetCountry(MTK_WLAN_CORE *Core, const char Code[2])
{
    MTK_WLAN_STATUS Status = Ready(Core);
    if (Status != MtkWlanOk)
        return Status;
    if (!Code || Code[0] < '0' || Code[0] > 'Z' || Code[1] < '0' || Code[1] > 'Z')
        return MtkWlanInvalid;
    const bool FiveG = (Core->Caps.Bands & (1U << MtkWlanBand5G)) != 0;
    uint32_t Bytes;
    if (Core->SingleSku) {
        const uint32_t Count = sizeof(Channels2G) + (FiveG ? sizeof(Channels5G) : 0);
        Bytes = 12 + 8 * Count;
        uint8_t *Payload = WlanCommandPayload(Core, Bytes);
        Payload[0] = (uint8_t)Code[0];
        Payload[1] = (uint8_t)Code[1];
        Payload[6] = 2;                 /* uc6GBandwidth: CONFIG_BW_20_40_80M */
        Payload[8] = sizeof(Channels2G);
        Payload[9] = FiveG ? sizeof(Channels5G) : 0;
        uint8_t *Entry = Payload + 12;
        for (unsigned Index = 0; Index < sizeof(Channels2G); ++Index, Entry += 8)
            WlanPut16(Entry, Channels2G[Index]);
        for (unsigned Index = 0; FiveG && Index < sizeof(Channels5G); ++Index, Entry += 8) {
            WlanPut16(Entry, Channels5G[Index]);
            /* Linux channel flags: NO_IR | RADAR on DFS channels. */
            WlanPut32(Entry + 4, Dfs(Channels5G[Index]) ? 0x0aU : 0);
        }
    } else {
        static const uint8_t SubBands[][5] = {
            /* class, band, span, first, count */
            {81, 1, 5, 1, 13}, {115, 2, 20, 36, 4}, {118, 2, 20, 52, 4},
            {121, 2, 20, 100, 12}, {125, 2, 20, 149, 5},
        };
        Bytes = 56;
        uint8_t *Payload = WlanCommandPayload(Core, Bytes);
        WlanPut16(Payload, (uint16_t)(((uint8_t)Code[0] << 8) | (uint8_t)Code[1]));
        for (unsigned Index = 0; Index < (FiveG ? 5U : 1U); ++Index)
            memcpy(Payload + 4 + 8 * Index, SubBands[Index], 5);
    }
    Status = WlanCommandSend(Core, WLAN_CMD_SET_DOMAIN_INFO, true, Bytes, WlanWaitNone, 0, NULL);
    if (Status == MtkWlanOk) {
        Core->Country[0] = Code[0];
        Core->Country[1] = Code[1];
    }
    return Status;
}
