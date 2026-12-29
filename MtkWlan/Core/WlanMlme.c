/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Station management: BSS and STA records, channel privilege, authentication,
 * association, keys. The command layouts are the structures of gen4m
 * include/wsys_cmd_handler_fw.h; the values follow nicUpdateBssEx and
 * nicActivateNetworkEx (nic/nic.c), cnmStaSendUpdateCmd (mgmt/cnm_mem.c),
 * cnmChMngrRequestPrivilege (mgmt/cnm.c), saa_fsm.c, ais_fsm.c, rsn.c,
 * rlm.c and wlanoidSetAddKey / wlanSetRemoveKeyImpl (common/wlan_oid.c).
 */
#include "WlanInternal.h"

#define CMD_ADD_REMOVE_KEY 0x07U
#define CMD_BSS_ACTIVATE 0x11U
#define CMD_SET_BSS 0x12U
#define CMD_UPDATE_STA 0x13U
#define CMD_REMOVE_STA 0x14U
#define CMD_PM_CONNECTED 0x16U
#define CMD_PM_ABORT 0x17U
#define CMD_SET_BSS_RLM 0x19U
#define CMD_CHANNEL 0x1cU
#define EVENT_ACTIVATE_STA 0x0cU
#define EVENT_RX_ADDBA 0x0aU
#define EVENT_RX_DELBA 0x0bU
#define EVENT_TX_DONE 0x0fU
#define EVENT_CHANNEL 0x10U
#define EVENT_ABSENCE_PRESENCE 0x11U
#define EVENT_BEACON_TIMEOUT 0x13U
#define EVENT_ADD_PKEY_DONE 0x24U

#define BSS_BYTES 120U
#define BSS_RLM 68U                     /* CMD_SET_BSS_RLM_PARAM in it */
#define BSS_RLM_BYTES 22U
#define STA_BYTES 172U
#define KEY_BYTES 64U
#define STA_INDEX 0U
#define STA_INDEX_NOT_FOUND 0xfeU       /* STA_REC_INDEX_NOT_FOUND */
#define BAND_AUTO 4U                    /* ENUM_BAND_AUTO */
/* WTBL entries as privacy.c assigns them: 0 belongs to BIP, 4 is the first
 * one and goes to the BSS, 5 to the AP, 6 to a second group key. */
#define BIP_WTBL 0U
#define BIP_KEY_ID 3U                   /* CFG_WIFI_IGTK_GTK_SEPARATE */
#define BROADCAST_WTBL 4U
#define UNICAST_WTBL 5U
#define GROUP_WTBL_FIRST 6U
/* cnmStaRecChangeState: STA_STATE_1 and STA_STATE_3 (mac.h). */
#define STA_STATE_1 0U
#define STA_STATE_3 2U
#define BA_WINDOW_FRAMES 64U          /* WLAN_LEGACY_MAX_BA_SIZE */
#define RTS_POLICY_LEGACY 3U
#define JOIN_INTERVAL_MS 4000U          /* AIS_JOIN_CH_REQUEST_INTERVAL */
#define JOIN_MARGIN_MS 10U              /* AIS_JOIN_CH_GRANT_THRESHOLD */
#define SEND_LIMIT 2U                   /* TX_AUTH_ASSOCI_RETRY_LIMIT */
#define QUALITY_PERIOD_US UINT64_C(10000000) /* host-side link-quality refresh */
#define RESPONSE_US (512U * UINT64_C(1024)) /* DOT11_AUTHENTICATION/ASSOCIATION_RESPONSE_TIMEOUT_TU */
#define EXTERNAL_AUTH_US (1500U * UINT64_C(1024)) /* EXTERNAL_AUTHENTICATION_TIMEOUT_TU */
/* AIS_STATE_DISCONNECTING: a scan can keep the station off the channel. */
#define DEAUTH_US UINT64_C(100000)
#define DEAUTH_AWAY_US UINT64_C(1000000)
/* A beacon timeout does not count while data arrives and both signals are
 * above these RCPI values (RCPI_FOR_DONT_ROAM, RCPI_FOR_DONT_BTO). */
#define BEACON_FILTER_US UINT64_C(2000000)  /* CFG_BEACON_TIMEOUT_FILTER_DURATION_DEFAULT_VALUE */
#define BEACON_FILTER_RCPI 60U
#define DATA_FILTER_RCPI 68U
#define SA_QUERY_US (501U * UINT64_C(1024))     /* SA_QUERY_TIMEOUT */
#define SA_QUERY_CATEGORY 8U
#define SA_QUERY_REQUEST 0U
#define SA_QUERY_RESPONSE 1U
#define REASON_PREV_AUTH_INVALID 2U
/* RATE_SET_HR_DSSS, RATE_SET_OFDM and ENUM_PHY_TYPE_INDEX bits. */
#define RATES_CCK 0x000fU
#define RATES_OFDM 0x3fc0U
#define PHY_HR_DSSS 0x01U
#define PHY_ERP 0x02U
#define PHY_OFDM 0x08U
#define PHY_HT 0x10U
#define PHY_VHT 0x20U
/* MTK_WLAN_CORE.Erp */
#define ERP_PROTECT 0x1U
#define ERP_SHORT_PREAMBLE 0x2U
#define ERP_SHORT_SLOT 0x4U

static bool SameAddress(const uint8_t *A, const uint8_t *B)
{
    return memcmp(A, B, MTK_WLAN_ETH_ALEN) == 0;
}

static bool AddressValid(const uint8_t *Address)
{
    static const uint8_t Zero[6];
    return !(Address[0] & 1) && !SameAddress(Address, Zero);
}

static uint8_t Rcpi(int8_t Rssi)
{
    return (uint8_t)(Rssi < -110 ? 0 : 2 * (Rssi + 110));
}

static bool IesValid(const uint8_t *Ies, uint16_t Bytes)
{
    if (!Ies && Bytes)
        return false;
    while (Bytes) {
        if (Bytes < 2 || Ies[1] > Bytes - 2)
            return false;
        uint16_t Item = (uint16_t)(2U + Ies[1]);
        Ies += Item;
        Bytes = (uint16_t)(Bytes - Item);
    }
    return true;
}

static uint8_t Cipher(uint32_t Value)
{
    switch (Value) {
    case MTK_WLAN_CIPHER_CCMP: return 4;
    case MTK_WLAN_CIPHER_GCMP: return 11;
    case MTK_WLAN_CIPHER_BIP_CMAC: return 6;
    default: return 0;
    }
}

static MTK_WLAN_STATUS Command(MTK_WLAN_CORE *Core, uint8_t Id, uint32_t Bytes)
{
    return WlanCommandSend(Core, Id, true, Bytes, WlanWaitNone, NULL);
}

MTK_WLAN_STATUS WlanActivateBss(MTK_WLAN_CORE *Core, bool Active)
{
    uint8_t *Payload = WlanCommandPayload(Core, 12);
    Payload[0] = WLAN_BSS_INDEX;
    Payload[1] = Active ? 1 : 0;
    Payload[3] = Core->OwnMacIdx;
    if (Active)
        memcpy(Payload + 4, Core->Address, MTK_WLAN_ETH_ALEN);
    Payload[10] = BROADCAST_WTBL;
    MTK_WLAN_STATUS Status = Command(Core, CMD_BSS_ACTIVATE, 12);
    if (Status == MtkWlanOk)
        Core->BssActive = Active;
    return Status;
}

/* AIS_STATE_IDLE: without a scan, a join or a link the BSS is inactive. */
MTK_WLAN_STATUS WlanIdle(MTK_WLAN_CORE *Core)
{
    return Core->BssActive && !Core->Scanning && Core->Link == WlanLinkIdle ? WlanActivateBss(Core, false) : MtkWlanOk;
}

static MTK_WLAN_STATUS ChannelPrivilege(MTK_WLAN_CORE *Core, bool Release)
{
    uint8_t *Payload = WlanCommandPayload(Core, 24);
    Payload[0] = WLAN_BSS_INDEX;
    Payload[1] = Core->TokenId;
    Payload[2] = Release ? 1 : 0;
    Payload[10] = BAND_AUTO;
    if (!Release) {
        Payload[3] = Core->Channel.Number;
        Payload[4] = Core->Phy.Secondary;
        Payload[5] = (uint8_t)(1U + Core->Channel.Band);
        Payload[6] = Core->Phy.Width == 80;
        Payload[7] = Core->Phy.Center;
        WlanPut32(Payload + 12, JOIN_INTERVAL_MS);
    }
    MTK_WLAN_STATUS Status = Command(Core, CMD_CHANNEL, 24);
    if (Status == MtkWlanOk)
        Core->ChannelRequested = !Release;
    return Status;
}

static MTK_WLAN_STATUS ReleaseChannel(MTK_WLAN_CORE *Core)
{
    Core->JoinDeadlineUs = 0;
    return Core->ChannelRequested ? ChannelPrivilege(Core, true) : MtkWlanOk;
}

static void ReadRates(MTK_WLAN_CORE *Core)
{
    static const uint8_t Rates[] = {2,4,11,22,0,0,12,18,24,36,48,72,96,108};
    uint16_t Operational = 0, Basic = 0;
    const uint8_t *Ies = Core->Connect.BssIes;
    for (uint16_t Offset = 0; Offset < Core->Connect.BssIeBytes;) {
        const uint8_t *Ie = Ies + Offset;
        if (Ie[0] == 1 || Ie[0] == 50) {
            for (uint8_t Index = 0; Index < Ie[1]; ++Index) {
                uint8_t Rate = Ie[2 + Index];
                for (unsigned Slot = 0; Slot < sizeof(Rates); ++Slot) {
                    if (Rates[Slot] && (Rate & 0x7fU) == Rates[Slot] &&
                        (Core->Channel.Band == MtkWlanBand2G || Slot >= 6)) {
                        Operational |= (uint16_t)(1U << Slot);
                        if (Rate & 0x80U)
                            Basic |= (uint16_t)(1U << Slot);
                    }
                }
            }
        }
        Offset = (uint16_t)(Offset + 2 + Ie[1]);
    }
    if (!Operational)
        Operational = Core->Channel.Band == MtkWlanBand2G ? 0x3fcfU : 0x3fc0U;
    if (!Basic)
        Basic = (uint16_t)(Operational & (uint16_t)(0U - Operational));
    Core->OperationalRates = Operational;
    Core->BasicRates = Basic;
    Core->BasicRate = WlanLowestRate(Ies, Core->Connect.BssIeBytes, Core->Channel.Band);
}

/* scanAddToBssDesc, "PHY type setting". */
static uint8_t PhySet(const MTK_WLAN_CORE *Core)
{
    uint8_t Bits = PHY_OFDM;
    if (Core->Channel.Band == MtkWlanBand2G)
        Bits = (uint8_t)(((Core->OperationalRates & RATES_OFDM) ? PHY_ERP : 0) |
                         (!(Core->BasicRates & RATES_OFDM) && (Core->OperationalRates & RATES_CCK) ? PHY_HR_DSSS : 0));
    if (Core->Phy.Type >= MtkWlanPhyHt)
        Bits |= PHY_HT;
    if (Core->Phy.Type == MtkWlanPhyVht)
        Bits |= PHY_VHT;
    return Bits;
}

/* rlmRecBcnInfoForClient, rlmRecIeInfoForClient: the slot time follows each
 * beacon, protection and Barker preamble its ERP element. */
static uint8_t ReadErp(const MTK_WLAN_CORE *Core, uint16_t Capability, const uint8_t *Ies, uint32_t Bytes)
{
    const bool Band2G = Core->Channel.Band == MtkWlanBand2G;
    unsigned Erp = (Core->Erp & ERP_PROTECT) | ((Core->Connect.Capability & 0x0020U) ? ERP_SHORT_PREAMBLE : 0) |
                   ((Capability & 0x0400U) || !Band2G ? ERP_SHORT_SLOT : 0);
    for (uint32_t Offset = 0; Offset + 2 <= Bytes && Offset + 2 + Ies[Offset + 1] <= Bytes;
         Offset += 2U + Ies[Offset + 1])
        if (Ies[Offset] == 42 && Ies[Offset + 1] == 1 && Band2G) {
            const uint8_t Info = Ies[Offset + 2];
            Erp = (Erp & ~((Info & 4U) ? ERP_PROTECT | ERP_SHORT_PREAMBLE : ERP_PROTECT)) |
                  ((Info & 2U) ? ERP_PROTECT : 0);
        }
    return (uint8_t)Erp;
}

/* rlmFillSyncCmdParam with the negotiated channel geometry and one stream. */
static void PutRlm(const MTK_WLAN_CORE *Core, uint8_t *Rlm)
{
    const WLAN_ASSOC_PHY *Phy = &Core->Phy;
    Rlm[0] = WLAN_BSS_INDEX;
    Rlm[1] = (uint8_t)(1U + Core->Channel.Band);
    Rlm[2] = Core->Channel.Number;
    Rlm[3] = Phy->Secondary;
    Rlm[4] = (Core->Erp & ERP_PROTECT) != 0;
    Rlm[5] = (uint8_t)(Phy->HtOp2 & 3U);
    Rlm[6] = (Phy->HtOp2 & 4U) != 0;
    WlanPut16(Rlm + 8, Phy->HtOp3);
    WlanPut16(Rlm + 10, Phy->HtOp2);
    Rlm[12] = Phy->HtOp1;
    Rlm[13] = (Core->Erp & ERP_SHORT_PREAMBLE) != 0;
    Rlm[14] = (Core->Erp & ERP_SHORT_SLOT) != 0;
    Rlm[15] = Phy->Width == 80;
    Rlm[16] = Phy->Center;                  /* center channel */
    WlanPut16(Rlm + 18, Core->BasicRates);
    Rlm[20] = 1;                            /* TX and RX streams */
    Rlm[21] = 1;
}

static MTK_WLAN_STATUS UpdateBss(MTK_WLAN_CORE *Core, bool Connected)
{
    const MTK_WLAN_CONNECT_REQUEST *Join = &Core->Connect;
    const uint8_t Phy = PhySet(Core);
    uint8_t *Payload = WlanCommandPayload(Core, BSS_BYTES);
    Payload[0] = WLAN_BSS_INDEX;
    Payload[1] = Connected ? 0 : 1;
    Payload[3] = Join->Ssid.Length;
    memcpy(Payload + 4, Join->Ssid.Bytes, Join->Ssid.Length);
    memcpy(Payload + 36, Core->Bssid, MTK_WLAN_ETH_ALEN);
    Payload[42] = Core->Phy.Qos;
    WlanPut16(Payload + 44, Core->OperationalRates);
    WlanPut16(Payload + 46, Core->BasicRates);
    Payload[48] = Connected ? STA_INDEX : STA_INDEX_NOT_FOUND;
    WlanPut16(Payload + 50, Core->BasicRate);
    /* bssCreateStaRecFromBssDesc: PHY_TYPE_ERP_INDEX, _OFDM_INDEX, _HR_DSSS_INDEX. */
    Payload[52] = (Phy & PHY_ERP) ? 1 : (Phy & PHY_OFDM) ? 3 : 0;
    /* AUTH_MODE_WPA3_SAE, AUTH_MODE_WPA2_PSK; ENUM_ENCRYPTION3_ENABLED. */
    Payload[53] = Join->Akm == MTK_WLAN_AKM_SAE ? 11 : Join->PairwiseCipher ? 7 : 0;
    Payload[54] = Join->PairwiseCipher ? 6 : 1;
    Payload[55] = Phy;
    Payload[58] = BROADCAST_WTBL;
    PutRlm(Core, Payload + BSS_RLM);
    Payload[90] = BAND_AUTO;
    Payload[93] = 1;                        /* ucNss */
    return Command(Core, CMD_SET_BSS, BSS_BYTES);
}

static MTK_WLAN_STATUS UpdateStation(MTK_WLAN_CORE *Core, uint8_t State)
{
    /* cnmStaRecChangeState asks for the answer only in STA_STATE_3. */
    const bool Confirm = State == STA_STATE_3;
    uint8_t *Payload = WlanCommandPayload(Core, STA_BYTES);
    Payload[0] = STA_INDEX;
    Payload[1] = 0x41; // STA_TYPE_LEGACY_AP
    memcpy(Payload + 2, Core->Bssid, MTK_WLAN_ETH_ALEN);
    WlanPut16(Payload + 8, Core->Aid);
    WlanPut16(Payload + 10, Core->Connect.ListenInterval ? Core->Connect.ListenInterval : 10);
    Payload[12] = WLAN_BSS_INDEX;
    Payload[13] = PhySet(Core);
    WlanPut16(Payload + 14, Core->OperationalRates);
    WlanPut16(Payload + 16, Core->BasicRates);
    Payload[18] = Core->Phy.Qos;
    Payload[20] = State;
    if (Core->Phy.Type >= MtkWlanPhyHt) {
        Payload[21] = Core->Phy.HtMcs;
        Payload[24] = Core->Phy.HtMcs;     /* aucRxMcsBitmask, one stream */
        WlanPut16(Payload + 40, Core->Phy.HtCap & 2U);
        Payload[48] = Core->Phy.HtAmpdu;
        Payload[76] = 1;                  /* ucTxAmpdu */
        Payload[77] = 1;                  /* ucRxAmpdu */
        Payload[92] = Payload[93] = BA_WINDOW_FRAMES; /* HT/VHT BA size */
    }
    if (Core->Phy.Type == MtkWlanPhyVht) {
        WlanPut32(Payload + 56, Core->Phy.VhtCap & 3U); /* peer's max MPDU */
        WlanPut16(Payload + 60, Core->Phy.VhtRxMcs);
        WlanPut16(Payload + 64, Core->Phy.VhtTxMcs);
        Payload[69] = Core->Phy.Width == 80 ? 2 : Core->Phy.Width == 40 ? 1 : 0;
    }
    Payload[50] = Rcpi(Core->LastRssi);
    Payload[51] = Confirm ? 1 : 0;
    Payload[54] = Core->WlanIdx;
    Payload[55] = 0xffU;                    /* WTBL_RESERVED_ENTRY */
    Payload[68] = RTS_POLICY_LEGACY;
    WlanPut16(Payload + 74, Core->BasicRate);
    MTK_WLAN_STATUS Status = WlanCommandSend(Core, CMD_UPDATE_STA, true, STA_BYTES,
                                             Confirm ? WlanWaitJoin : WlanWaitNone, NULL);
    if (Status == MtkWlanOk)
        Core->StaInstalled = true;
    return Status;
}

static MTK_WLAN_STATUS RemoveStation(MTK_WLAN_CORE *Core)
{
    MTK_WLAN_STATUS Status = MtkWlanOk;
    if (Core->StaInstalled) {
        uint8_t *Payload = WlanCommandPayload(Core, 4);
        Payload[0] = 0;                     /* STA_REC_CMD_ACTION_STA */
        Payload[1] = STA_INDEX;
        Payload[2] = WLAN_BSS_INDEX;
        Status = Command(Core, CMD_REMOVE_STA, 4);
        Core->StaInstalled = false;
    }
    return Status;
}

static void FrameHeader(const MTK_WLAN_CORE *Core, uint8_t Type, uint8_t *Frame)
{
    memset(Frame, 0, 24);
    Frame[0] = Type;
    memcpy(Frame + 4, Core->Bssid, MTK_WLAN_ETH_ALEN);
    memcpy(Frame + 10, Core->Address, MTK_WLAN_ETH_ALEN);
    memcpy(Frame + 16, Core->Bssid, MTK_WLAN_ETH_ALEN);
}

static void PutSuite(uint8_t *Buffer, uint32_t Value)
{
    Buffer[0] = (uint8_t)(Value >> 24);
    Buffer[1] = (uint8_t)(Value >> 16);
    Buffer[2] = (uint8_t)(Value >> 8);
    Buffer[3] = (uint8_t)Value;
}

static uint16_t WriteRsn(const MTK_WLAN_CONNECT_REQUEST *Join, uint8_t *Out)
{
    Out[0] = 48;
    WlanPut16(Out + 2, 1);
    PutSuite(Out + 4, Join->GroupCipher);
    WlanPut16(Out + 8, 1);
    PutSuite(Out + 10, Join->PairwiseCipher);
    WlanPut16(Out + 14, 1);
    PutSuite(Out + 16, Join->Akm);
    WlanPut16(Out + 20, Join->ManagementFrameProtection ?
              (Join->Akm == MTK_WLAN_AKM_SAE ? 0xc0U : 0x80U) : 0);
    uint16_t Length = 20;
    if (Join->HavePmkid || Join->ManagementFrameProtection) {
        WlanPut16(Out + 2 + Length, Join->HavePmkid ? 1 : 0);
        Length += 2;
        if (Join->HavePmkid) {
            memcpy(Out + 2 + Length, Join->Pmkid, sizeof(Join->Pmkid));
            Length += sizeof(Join->Pmkid);
        }
    }
    if (Join->ManagementFrameProtection) {
        PutSuite(Out + 2 + Length,
                 Join->GroupManagementCipher ? Join->GroupManagementCipher : MTK_WLAN_CIPHER_BIP_CMAC);
        Length += 4;
    }
    Out[1] = (uint8_t)Length;
    return (uint16_t)(2U + Length);
}

static uint16_t WriteRates(const MTK_WLAN_CORE *Core, uint8_t *Out)
{
    static const uint8_t Rates[] = {2,4,11,22,0,0,12,18,24,36,48,72,96,108};
    uint8_t Selected[12];
    uint8_t Count = 0;
    for (unsigned Index = 0; Index < sizeof(Rates); ++Index) {
        if (Rates[Index] && (Core->OperationalRates & (1U << Index)))
            Selected[Count++] = (uint8_t)(Rates[Index] | ((Core->BasicRates & (1U << Index)) ? 0x80U : 0));
    }
    uint8_t Main = Count > 8 ? 8 : Count;
    Out[0] = 1;
    Out[1] = Main;
    memcpy(Out + 2, Selected, Main);
    if (Count > Main) {
        Out[2 + Main] = 50;
        Out[3 + Main] = (uint8_t)(Count - Main);
        memcpy(Out + 4 + Main, Selected + Main, Count - Main);
        return (uint16_t)(4 + Count);
    }
    return (uint16_t)(2 + Count);
}

static void FinishJoin(MTK_WLAN_CORE *Core, MTK_WLAN_STATUS Status,
                       MTK_WLAN_PHASE Phase, uint16_t Code, const uint8_t *Frame, uint16_t Bytes)
{
    MTK_WLAN_ASSOC_RESULT Result = {
        .Status = Status, .FailedPhase = Phase, .StatusCode = Code, .AssociationId = Core->Aid,
        .Phy = Core->Phy.Type, .ChannelWidth = Core->Phy.Width, .Qos = Core->Phy.Qos,
        .RequestFrame = Core->AssocRequest, .RequestBytes = Core->AssocRequestBytes,
        .ResponseFrame = Frame, .ResponseBytes = Bytes,
    };
    memcpy(Result.Bssid, Core->Bssid, MTK_WLAN_ETH_ALEN);
    Core->Link = Status == MtkWlanOk ? WlanLinkConnected : WlanLinkIdle;
    Core->PortOpen = Status == MtkWlanOk && !Core->Connect.PairwiseCipher;
    Core->WaitingSta = false;
    Core->LinkDeadlineUs = 0;
    Core->PowerSyncPending = Status == MtkWlanOk;
    Core->PowerBssNotified = false;
    if (Status != MtkWlanOk || Core->PortOpen)
        (void)ReleaseChannel(Core);
    if (Status != MtkWlanOk) {
        (void)RemoveStation(Core);
        (void)WlanIdle(Core);
        Core->Aid = 0;
    }
    Core->Events.AssociationComplete(Core->Events.Context, &Result);
}

static MTK_WLAN_STATUS Authentication(MTK_WLAN_CORE *Core, uint16_t Algorithm,
                                      uint16_t Transaction, uint16_t Code,
                                      const uint8_t *Body, uint16_t Bytes)
{
    uint8_t *Frame = Core->ManagementFrame;
    FrameHeader(Core, 0xb0, Frame);
    WlanPut16(Frame + 24, Algorithm);
    WlanPut16(Frame + 26, Transaction);
    WlanPut16(Frame + 28, Code);
    if (Bytes)
        memcpy(Frame + 30, Body, Bytes);
    /* authSendAuthFrame; wpa_supplicant's SAE frames come without RTS. */
    return WlanTxManagement(Core, Frame, 30U + Bytes,
                            WLAN_TX_FORCE | (Algorithm == MTK_WLAN_AUTH_OPEN ? WLAN_TX_RTS : 0));
}

static MTK_WLAN_STATUS OpenAuthentication(MTK_WLAN_CORE *Core)
{
    MTK_WLAN_STATUS Status = Authentication(Core, MTK_WLAN_AUTH_OPEN, 1, 0, NULL, 0);
    if (Status == MtkWlanOk) {
        ++Core->Sends;
        Core->LinkDeadlineUs = WlanNow(Core) + RESPONSE_US;
    }
    return Status;
}

static MTK_WLAN_STATUS SendAssociation(MTK_WLAN_CORE *Core)
{
    MTK_WLAN_STATUS Status = WlanTxManagement(Core, Core->AssocRequest, Core->AssocRequestBytes,
                                              WLAN_TX_RTS | WLAN_TX_FORCE);
    if (Status == MtkWlanOk) {
        ++Core->Sends;
        Core->LinkDeadlineUs = WlanNow(Core) + RESPONSE_US;
    }
    return Status;
}

MTK_WLAN_STATUS MtkWlanConnect(MTK_WLAN_CORE *Core, const MTK_WLAN_CONNECT_REQUEST *Join)
{
    if (!Core || !Join || !AddressValid(Join->Bssid) || !Join->Ssid.Length ||
        Join->Ssid.Length > MTK_WLAN_MAX_SSID || Join->BssIeBytes > sizeof(Core->ConnectBssIes) ||
        Join->AssocIeBytes > sizeof(Core->ConnectAssocIes) || !IesValid(Join->BssIes, Join->BssIeBytes) ||
        !IesValid(Join->AssocIes, Join->AssocIeBytes) || !WlanChannelSupported(Core, Join->Channel))
        return MtkWlanInvalid;
    if (!Core->Started || Core->Faulted || !Core->RadioOn)
        return MtkWlanNotReady;
    if (Core->Link != WlanLinkIdle || Core->Scanning)
        return MtkWlanBusy;
    if ((Join->AuthAlgorithm != MTK_WLAN_AUTH_OPEN && Join->AuthAlgorithm != MTK_WLAN_AUTH_SAE) ||
        (Join->Akm == MTK_WLAN_AKM_SAE &&
         (!Core->Caps.Sae || !Join->ManagementFrameProtection ||
          (Join->AuthAlgorithm == MTK_WLAN_AUTH_OPEN && !Join->HavePmkid))) ||
        (Join->AuthAlgorithm == MTK_WLAN_AUTH_SAE &&
         (Join->Akm != MTK_WLAN_AKM_SAE || Join->HavePmkid)) ||
        (Join->AuthAlgorithm == MTK_WLAN_AUTH_OPEN && Join->PairwiseCipher &&
         Join->Akm != MTK_WLAN_AKM_PSK && Join->Akm != MTK_WLAN_AKM_SAE) ||
        (Join->PairwiseCipher && (!Cipher(Join->PairwiseCipher) || !Cipher(Join->GroupCipher))) ||
        (!Join->PairwiseCipher && (Join->Akm || Join->GroupCipher ||
                                  Join->ManagementFrameProtection || Join->HavePmkid)))
        return MtkWlanUnsupported;

    WlanRxBaReset(Core);
    Core->Connect = *Join;
    if (Join->BssIeBytes)
        memcpy(Core->ConnectBssIes, Join->BssIes, Join->BssIeBytes);
    if (Join->AssocIeBytes)
        memcpy(Core->ConnectAssocIes, Join->AssocIes, Join->AssocIeBytes);
    Core->Connect.BssIes = Core->ConnectBssIes;
    Core->Connect.AssocIes = Core->ConnectAssocIes;
    memcpy(Core->Bssid, Join->Bssid, MTK_WLAN_ETH_ALEN);
    Core->Channel = Join->Channel;
    Core->Aid = 0;
    Core->QualityDueUs = 0;
    Core->AssocRequestBytes = 0;
    Core->AssocResponseBytes = 0;
    Core->Sends = 0;
    Core->WlanIdx = UNICAST_WTBL;
    Core->ExternalAuth = Join->AuthAlgorithm == MTK_WLAN_AUTH_SAE;
    Core->PairwiseKey = Core->PortOpen = Core->PowerSyncPending = Core->EapolProtected = false;
    Core->PowerBssNotified = false;
    Core->TxKeyReady = Core->KeyWait = Core->Absent = false;
    Core->Igtk = 0;
    memset(Core->GroupWtbl, 0, sizeof(Core->GroupWtbl));
    memset(Core->RxSequence, 0xff, sizeof(Core->RxSequence)); /* cnmStaRecAlloc */
    Core->FragmentBytes = 0;
    Core->SaQueries = Core->Dtim = Core->Erp = 0;
    Core->LastRssi = Core->BeaconRssi = Join->RssiDbm;
    Core->LastRxUs = 0;
    ReadRates(Core);
    if (!WlanSelectAssociationPhy(Core, Core->Connect.BssIes, Join->BssIeBytes, false))
        return MtkWlanUnsupported;
    Core->Erp = ReadErp(Core, Join->Capability, Core->Connect.BssIes, Join->BssIeBytes);
    /* Stock sends SET_BSS_INFO only once the BSS accepted the association. */
    MTK_WLAN_STATUS Status = Core->BssActive ? MtkWlanOk : WlanActivateBss(Core, true);
    if (Status == MtkWlanOk)
        Status = WlanSendPowerMode(Core);
    if (Status == MtkWlanOk)
        Status = UpdateStation(Core, STA_STATE_1);
    if (Status == MtkWlanOk) {
        ++Core->TokenId;
        Status = ChannelPrivilege(Core, false);
    }
    if (Status != MtkWlanOk) {
        (void)RemoveStation(Core);
        (void)WlanIdle(Core);
        return Status;
    }
    /* The firmware grants the channel in its own time (no stock timeout);
     * the join timer starts with the grant. */
    Core->Link = WlanLinkJoining;
    return MtkWlanPending;
}

MTK_WLAN_STATUS MtkWlanAssociate(MTK_WLAN_CORE *Core)
{
    if (!Core || Core->Link != WlanLinkAuthenticating)
        return MtkWlanNotReady;
    uint8_t *Frame = Core->AssocRequest;
    const MTK_WLAN_CONNECT_REQUEST *Join = &Core->Connect;
    FrameHeader(Core, Join->HavePmkid ? 0x20 : 0, Frame);
    uint16_t Capability = 1U | (Join->Capability & 0x0420U);
    if (Join->PairwiseCipher)
        Capability |= 0x0010U;
    WlanPut16(Frame + 24, Capability);
    WlanPut16(Frame + 26, Join->ListenInterval ? Join->ListenInterval : 10);
    uint16_t SsidOffset = 28;
    if (Join->HavePmkid) {
        memcpy(Frame + SsidOffset,
               AddressValid(Join->CurrentAp) ? Join->CurrentAp : Join->Bssid,
               MTK_WLAN_ETH_ALEN);
        SsidOffset += MTK_WLAN_ETH_ALEN;
    }
    Frame[SsidOffset] = 0;
    Frame[SsidOffset + 1] = Join->Ssid.Length;
    memcpy(Frame + SsidOffset + 2, Join->Ssid.Bytes, Join->Ssid.Length);
    uint16_t Bytes = (uint16_t)(SsidOffset + 2 + Join->Ssid.Length);
    Bytes = (uint16_t)(Bytes + WriteRates(Core, Frame + Bytes));
    if (Join->PairwiseCipher)
        Bytes = (uint16_t)(Bytes + WriteRsn(Join, Frame + Bytes));
    Bytes = (uint16_t)(Bytes + WlanWriteAssociationPhy(Core, Frame + Bytes));
    /* Host-supplied association IEs: keep supplemental IEs, and ensure
     * station-owned SSID/rates/RSN elements cannot be duplicated. */
    for (uint16_t Offset = 0; Offset < Join->AssocIeBytes;) {
        const uint8_t *Ie = Join->AssocIes + Offset;
        const uint16_t Next = (uint16_t)(2U + Ie[1]);
        if (Ie[0] != 0 && Ie[0] != 1 && Ie[0] != 48 && Ie[0] != 50 && !WlanOwnsAssociationIe(Ie)) {
            if (Next > sizeof(Core->AssocRequest) - Bytes)
                return MtkWlanInvalid;
            memcpy(Frame + Bytes, Ie, Next);
            Bytes = (uint16_t)(Bytes + Next);
        }
        Offset = (uint16_t)(Offset + Next);
    }
    Core->AssocRequestBytes = Bytes;
    Core->Sends = 0;
    MTK_WLAN_STATUS Status = SendAssociation(Core);
    if (Status != MtkWlanOk)
        return Status;
    Core->Link = WlanLinkAssociating;
    return MtkWlanPending;
}

MTK_WLAN_STATUS MtkWlanSendAuthentication(MTK_WLAN_CORE *Core, uint16_t Algorithm,
                                          uint16_t Transaction, uint16_t StatusCode,
                                          const uint8_t *Body, uint16_t Bytes)
{
    if (!Core || Bytes > sizeof(Core->ManagementFrame) - 30 || (Bytes && !Body) ||
        Algorithm != MTK_WLAN_AUTH_SAE || (Transaction != 1 && Transaction != 2))
        return MtkWlanInvalid;
    if (Core->Link != WlanLinkAuthenticating || !Core->ExternalAuth)
        return MtkWlanNotReady;
    return Authentication(Core, Algorithm, Transaction, StatusCode, Body, Bytes);
}

/* Stock order (aisFsmDisconnect): PM abort, SET_BSS_INFO disconnected, STA
 * record; cfg80211 then removes the group keys and the IGTK. The pairwise key
 * goes with the STA record (wlanSetRemoveKeyImpl sends nothing without one). */
static void LinkLost(MTK_WLAN_CORE *Core, uint16_t Reason, bool Local, const uint8_t *Frame, uint32_t Bytes)
{
    Core->PowerSyncPending = false;
    Core->PowerBssNotified = false;
    WlanRxBaReset(Core);
    Core->SaQueries = 0;
    (void)WlanCommandPayload(Core, 4);      /* ucBssIndex 0 */
    uint32_t Step = CMD_PM_ABORT;
    MTK_WLAN_STATUS Status = Command(Core, CMD_PM_ABORT, 4);
    if (Status == MtkWlanOk) {
        Step = CMD_CHANNEL;
        Status = ReleaseChannel(Core);
    }
    if (Status == MtkWlanOk) {
        Step = CMD_SET_BSS;
        Status = UpdateBss(Core, false);
    }
    if (Status == MtkWlanOk) {
        Step = CMD_REMOVE_STA;
        Status = RemoveStation(Core);
    }
    for (uint8_t Index = 0; Status == MtkWlanOk && Index < MTK_WLAN_GROUP_KEYS; ++Index) {
        Step = CMD_ADD_REMOVE_KEY;
        if (Core->GroupWtbl[Index])
            Status = MtkWlanDeleteKey(Core, MtkWlanKeyGroup, Index, NULL);
    }
    if (Status == MtkWlanOk && Core->Igtk)
        Status = MtkWlanDeleteKey(Core, MtkWlanKeyIgtk, Core->Igtk, NULL);
    Core->Link = WlanLinkIdle;
    if (Status == MtkWlanOk) {
        Step = CMD_BSS_ACTIVATE;
        Status = WlanIdle(Core);
    }
    Core->PortOpen = Core->PairwiseKey = false;
    Core->Aid = 0;
    Core->LinkDeadlineUs = 0;
    Core->Events.Disconnected(Core->Events.Context, Reason, Local, Frame, (uint16_t)Bytes);
    if (Status != MtkWlanOk)
        WlanFault(Core, Status, MtkWlanStageRunning, Step);
}

/* Management frames to and from the AP are protected. */
static bool MfpLink(const MTK_WLAN_CORE *Core)
{
    return Core->PairwiseKey && Core->Connect.ManagementFrameProtection;
}

static void SendDeauthentication(MTK_WLAN_CORE *Core)
{
    uint8_t *Frame = Core->ManagementFrame;
    FrameHeader(Core, 0xc0, Frame);
    WlanPut16(Frame + 24, Core->LeaveReason ? Core->LeaveReason : 3);
    (void)WlanTxManagement(Core, Frame, 26, WLAN_TX_RTS | WLAN_TX_STATUS | (MfpLink(Core) ? WLAN_TX_PROTECT : 0));
}

MTK_WLAN_STATUS MtkWlanDisconnect(MTK_WLAN_CORE *Core, uint16_t ReasonCode)
{
    if (!Core)
        return MtkWlanInvalid;
    if (Core->Link == WlanLinkIdle)
        return MtkWlanOk;
    if (Core->Link == WlanLinkDisconnecting)
        return MtkWlanPending;
    if (Core->Link != WlanLinkConnected) {
        FinishJoin(Core, MtkWlanRemoved, MtkWlanPhaseNone, 0, NULL, 0);
        return MtkWlanOk;
    }
    /* AIS_STATE_DISCONNECTING: the link ends with the TX status of the
     * deauthentication, or with the timer, sent or not. */
    Core->LeaveReason = ReasonCode;
    Core->Link = WlanLinkDisconnecting;
    Core->LinkDeadlineUs = WlanNow(Core) + (Core->Scanning || Core->Absent ? DEAUTH_AWAY_US : DEAUTH_US);
    Core->LeaveHeld = Core->Absent;         /* qmGetFrameAction queues the frame then */
    if (!Core->LeaveHeld)
        SendDeauthentication(Core);
    return MtkWlanPending;
}

/* secPrivacySeekForBcEntry: the first group key takes the BSS entry over,
 * another key ID gets the next free one. */
static uint8_t FreeGroupWtbl(const MTK_WLAN_CORE *Core)
{
    for (uint8_t Entry = BROADCAST_WTBL;; Entry = Entry == BROADCAST_WTBL ? GROUP_WTBL_FIRST : (uint8_t)(Entry + 1)) {
        bool Used = false;
        for (unsigned Index = 0; Index < MTK_WLAN_GROUP_KEYS; ++Index)
            Used |= Core->GroupWtbl[Index] == Entry;
        if (!Used)
            return Entry;
    }
}

static MTK_WLAN_STATUS KeyCommand(MTK_WLAN_CORE *Core, const MTK_WLAN_KEY *Key, bool Add)
{
    if (!Core || !Key || (unsigned)Key->Type > MtkWlanKeyIgtk ||
        (Key->Type == MtkWlanKeyPairwise && Key->Index != 0) ||
        (Key->Type == MtkWlanKeyGroup && Key->Index >= MTK_WLAN_GROUP_KEYS) ||
        (Key->Type == MtkWlanKeyIgtk && (Key->Index < 4 || Key->Index > 5)))
        return MtkWlanInvalid;
    if (Core->Link < WlanLinkConnected)
        return MtkWlanNotReady;
    if (Key->Type == MtkWlanKeyPairwise && !SameAddress(Key->Peer, Core->Bssid))
        return MtkWlanInvalid;
    uint32_t Expected = Key->Type == MtkWlanKeyPairwise ? Core->Connect.PairwiseCipher :
                        Key->Type == MtkWlanKeyIgtk ? MTK_WLAN_CIPHER_BIP_CMAC : Core->Connect.GroupCipher;
    uint8_t Algorithm = Cipher(Expected);
    if (!Algorithm || (Add && (Key->Cipher != Expected || Key->KeyBytes != 16)) ||
        (Key->Type == MtkWlanKeyIgtk && !Core->Connect.ManagementFrameProtection))
        return MtkWlanUnsupported;

    const bool Pairwise = Key->Type == MtkWlanKeyPairwise;
    uint8_t Entry = Pairwise ? Core->WlanIdx : BIP_WTBL;
    if (Key->Type == MtkWlanKeyGroup)
        Entry = Core->GroupWtbl[Key->Index] || !Add ? Core->GroupWtbl[Key->Index] : FreeGroupWtbl(Core);
    /* wlanSetRemoveKeyImpl sends nothing for a key that is not installed. */
    if (!Add && (Key->Type == MtkWlanKeyIgtk ? Key->Index != Core->Igtk : Entry == BIP_WTBL))
        return MtkWlanOk;

    /* The key RSC stays zero: stock never fills aucKeyRsc. */
    uint8_t *Payload = WlanCommandPayload(Core, KEY_BYTES);
    Payload[0] = Add ? 1 : 0;
    Payload[1] = Pairwise && Add;
    Payload[2] = Pairwise;
    if (Add || Pairwise)
        memcpy(Payload + 4, Core->Bssid, MTK_WLAN_ETH_ALEN);
    Payload[10] = WLAN_BSS_INDEX;
    Payload[12] = Key->Type == MtkWlanKeyIgtk ? BIP_KEY_ID : Key->Index;
    Payload[14] = Entry;
    if (Add) {
        Payload[11] = Algorithm;
        Payload[13] = Key->KeyBytes;
        Payload[15] = Pairwise && Core->Connect.ManagementFrameProtection;
        memcpy(Payload + 16, Key->Key, Key->KeyBytes);
    }
    MTK_WLAN_STATUS Status = Command(Core, CMD_ADD_REMOVE_KEY, KEY_BYTES);
    volatile uint8_t *Material = Payload + 16;
    for (unsigned Index = 0; Index < 32; ++Index)
        Material[Index] = 0;
    if (Status == MtkWlanOk) {
        if (Pairwise) {
            Core->PairwiseKey = Add;
            if (!Add)
                Core->PortOpen = Core->TxKeyReady = false;
        } else if (Key->Type == MtkWlanKeyGroup) {
            Core->GroupWtbl[Key->Index] = Add ? Entry : 0;
            Core->GroupPn[Key->Index] = 0;
        } else {
            Core->Igtk = Add ? Key->Index : 0;
        }
    }
    return Status;
}

MTK_WLAN_STATUS MtkWlanSetKey(MTK_WLAN_CORE *Core, const MTK_WLAN_KEY *Key)
{
    return KeyCommand(Core, Key, true);
}

MTK_WLAN_STATUS MtkWlanDeleteKey(MTK_WLAN_CORE *Core, MTK_WLAN_KEY_TYPE Type,
                                 uint8_t Index, const uint8_t Peer[MTK_WLAN_ETH_ALEN])
{
    MTK_WLAN_KEY Key = {.Type = Type, .Index = Index};
    if (Peer)
        memcpy(Key.Peer, Peer, MTK_WLAN_ETH_ALEN);
    return KeyCommand(Core, &Key, false);
}

MTK_WLAN_STATUS MtkWlanSetPortOpen(MTK_WLAN_CORE *Core, bool Open)
{
    if (!Core)
        return MtkWlanInvalid;
    if (Open && (Core->Link != WlanLinkConnected || (Core->Connect.PairwiseCipher && !Core->PairwiseKey)))
        return MtkWlanNotReady;
    Core->PortOpen = Open;
    /* The join, key handshake included, is what the channel was held for. */
    MTK_WLAN_STATUS Status = Open ? ReleaseChannel(Core) : MtkWlanOk;
    if (Status == MtkWlanOk)
        Status = WlanSendPowerMode(Core);
    return Status;
}

static void ChannelGrant(MTK_WLAN_CORE *Core, const uint8_t *Body, uint32_t Bytes)
{
    if (Bytes < 16 || Core->Link != WlanLinkJoining || Body[0] != WLAN_BSS_INDEX ||
        Body[1] != Core->TokenId)
        return;
    if (Body[2] || Body[3] != Core->Channel.Number || Body[5] != 1U + Core->Channel.Band) {
        FinishJoin(Core, MtkWlanDeviceError, MtkWlanPhaseJoin, 0, NULL, 0);
        return;
    }
    if (Core->Phy.Width > 20) {
        const unsigned Width = Body[6] == 1 ? 80 : Body[4] == 1 || Body[4] == 3 ? 40 : 20;
        const bool SecondaryMatches = Body[4] == Core->Phy.Secondary;
        if (!SecondaryMatches || Width < Core->Phy.Width ||
            (Core->Phy.Width == 80 && Body[7] != Core->Phy.Center)) {
            const bool CanUse40 = Width >= 40 && SecondaryMatches;
            Core->Phy.Width = CanUse40 ? 40 : 20;
            Core->Phy.Center = (uint8_t)(Core->Channel.Number +
                (CanUse40 ? (Core->Phy.Secondary == 1 ? 2 : -2) : 0));
            if (Core->Phy.Width == 20) {
                Core->Phy.Secondary = 0;
                Core->Phy.HtOp1 &= (uint8_t)~7U;
            }
        }
    }
    /* aisFsmRunEventChGrant: the join timer covers the granted interval. */
    const uint32_t Milliseconds = WlanGet32(Body + 12);
    const uint64_t Now = WlanNow(Core);
    Core->Link = WlanLinkAuthenticating;
    Core->JoinDeadlineUs = Now + (Milliseconds > JOIN_MARGIN_MS ? Milliseconds - JOIN_MARGIN_MS : 0) *
                           UINT64_C(1000);
    if (Core->ExternalAuth) {
        Core->LinkDeadlineUs = Now + EXTERNAL_AUTH_US;
    } else {
        MTK_WLAN_STATUS Status = OpenAuthentication(Core);
        if (Status != MtkWlanOk)
            FinishJoin(Core, Status, MtkWlanPhaseAuthentication, 0, NULL, 0);
    }
}

/* scanProcessBeaconAndProbeResp: the first beacon of the BSS after the port
 * was authorized carries the DTIM period, and only then may the firmware
 * start power save. */
static void SyncPowerSave(MTK_WLAN_CORE *Core, const uint8_t *Frame, uint32_t Bytes)
{
    if (!Core->PowerSyncPending || !Core->PortOpen)
        return;
    if (!Core->PowerBssNotified) {
        Core->Dtim = 0;
        for (uint32_t Offset = 36; Offset + 2 <= Bytes && Offset + 2 + Frame[Offset + 1] <= Bytes;
             Offset += 2U + Frame[Offset + 1])
            if (Frame[Offset] == 5 && Frame[Offset + 1] >= 4)
                Core->Dtim = Frame[Offset + 3];

        if (!Core->Dtim)
            return;
        uint8_t *Payload = WlanCommandPayload(Core, 12);
        Payload[0] = WLAN_BSS_INDEX;
        Payload[1] = Core->Dtim;
        WlanPut16(Payload + 2, Core->Aid);
        WlanPut16(Payload + 4, Core->Connect.BeaconInterval);
        if (Command(Core, CMD_PM_CONNECTED, 12) != MtkWlanOk)
            return;
        Core->PowerBssNotified = true;
    }
    /* A full command ring leaves only the pending command for the next beacon. */
    Core->PowerSyncPending = WlanSendPowerMode(Core) != MtkWlanOk;
}

/* rlmProcessBcn: tell the firmware what the BSS changed. */
static void SyncErp(MTK_WLAN_CORE *Core, const uint8_t *Frame, uint32_t Bytes)
{
    const uint8_t Old = Core->Erp;
    Core->Erp = ReadErp(Core, WlanGet16(Frame + 34), Frame + 36, Bytes - 36);
    if (Core->Erp == Old)
        return;
    PutRlm(Core, WlanCommandPayload(Core, BSS_RLM_BYTES));
    if (Command(Core, CMD_SET_BSS_RLM, BSS_RLM_BYTES) != MtkWlanOk)
        Core->Erp = Old;                    /* the next beacon tries again */
}

static MTK_WLAN_STATUS SendSaQuery(MTK_WLAN_CORE *Core, uint8_t Action, uint16_t Id)
{
    uint8_t *Frame = Core->ManagementFrame;
    FrameHeader(Core, 0xd0, Frame);
    Frame[24] = SA_QUERY_CATEGORY;
    Frame[25] = Action;
    WlanPut16(Frame + 26, Id);
    return WlanTxManagement(Core, Frame, 28, WLAN_TX_PROTECT);
}

/* rsnStartSaQueryTimer: the AP that sent an unprotected deauthentication
 * gets a request every SA_QUERY_TIMEOUT. The link ends when it answered none
 * of them for SA_QUERY_RETRY_TIMEOUT. */
static void SaQuery(MTK_WLAN_CORE *Core, uint64_t Now)
{
    if (Core->SaQueries == WLAN_SA_QUERIES) {
        LinkLost(Core, Core->SaQueryReason, false, NULL, 0);
        return;
    }
    const uint16_t Id = (uint16_t)(Now >> 10);  /* another one each time */
    Core->SaQueryIds[Core->SaQueries++] = Id;
    Core->SaQueryDueUs = Now + SA_QUERY_US;
    (void)SendSaQuery(Core, SA_QUERY_REQUEST, Id);
}

/* wlanoidQueryRssi: EVENT_LINK_QUALITY, one {rssi, quality, u16 TX speed in
 * 500 kb/s, busy, ready} entry per BSS (nicUpdateLinkQuality). */
static void QueryQuality(MTK_WLAN_CORE *Core, uint64_t Now)
{
    if (!Core->PortOpen || Now < Core->QualityDueUs)
        return;
    Core->QualityDueUs = Now + QUALITY_PERIOD_US;
    (void)WlanCommandPayload(Core, 0);
    (void)WlanCommandSend(Core, WLAN_CMD_GET_LINK_QUALITY, false, 0, WlanWaitLinkQuality, NULL);
}

static void QualityDone(MTK_WLAN_CORE *Core, uint8_t Eid, const uint8_t *Body, uint32_t Bytes)
{
    const uint8_t *Entry = Body + 8U * WLAN_BSS_INDEX;
    if (Eid == WLAN_EVENT_LINK_QUALITY && Bytes >= 8U * (WLAN_BSS_INDEX + 1U) && Entry[5] &&
        Core->Link == WlanLinkConnected) {
        Core->BeaconRssi = (int8_t)Entry[0];
        Core->Events.LinkQuality(Core->Events.Context, Core->BeaconRssi, WlanGet16(Entry + 2) * 500U);
    }
}

/* nicBeaconTimeoutFilterPolicy, aisBeaconTimeoutFilterPolicy */
static bool StillReceiving(MTK_WLAN_CORE *Core, uint8_t Threshold)
{
    return Core->LastRxUs && WlanNow(Core) - Core->LastRxUs < BEACON_FILTER_US &&
           Rcpi(Core->BeaconRssi) > BEACON_FILTER_RCPI &&
           Rcpi(Core->LastRssi) > (Threshold ? Threshold : DATA_FILTER_RCPI);
}

bool WlanMlmeEvent(MTK_WLAN_CORE *Core, uint8_t Eid, const uint8_t *Body, uint32_t Bytes)
{
    if (WlanScanEvent(Core, Eid, Body, Bytes))
        return true;
    switch (Eid) {
    case EVENT_RX_ADDBA:
        if (Bytes >= 8 && Body[0] == STA_INDEX && Core->Phy.Type >= MtkWlanPhyHt &&
            (Core->Link == WlanLinkConnected || Core->WaitingSta)) {
            const uint16_t Parameters = WlanGet16(Body + 2);
            WlanRxBaAdd(Core, (uint8_t)((Parameters >> 2) & 15U),
                        WlanGet16(Body + 6) >> 4, Parameters >> 6);
        }
        return true;
    case EVENT_RX_DELBA:
        if (Bytes >= 4 && Body[0] == STA_INDEX)
            WlanRxBaDelete(Core, Body[1]);
        return true;
    case EVENT_TX_DONE:
        if (Bytes && Body[0] == WLAN_PACKET_ID && Core->Link == WlanLinkDisconnecting)
            LinkLost(Core, Core->LeaveReason, true, NULL, 0);
        return true;
    case EVENT_CHANNEL:
        ChannelGrant(Core, Body, Bytes);
        return true;
    case EVENT_ABSENCE_PRESENCE:
        if (Bytes < 3 || Body[0] != WLAN_BSS_INDEX)
            return true;
        Core->Absent = Body[1] != 0;
        Core->FreeQuota = Body[2];
        if (!Core->Absent && Core->LeaveHeld && Core->Link == WlanLinkDisconnecting) {
            Core->LeaveHeld = false;
            SendDeauthentication(Core);
        }
        return true;
    case EVENT_BEACON_TIMEOUT:
        if (Bytes >= 3 && Body[0] == WLAN_BSS_INDEX && Core->Link == WlanLinkConnected &&
            !StillReceiving(Core, Body[2]))
            LinkLost(Core, 4, false, NULL, 0);
        return true;
    case EVENT_ADD_PKEY_DONE:
        if (Bytes >= 8 && Body[0] == WLAN_BSS_INDEX && Core->PairwiseKey && SameAddress(Body + 2, Core->Bssid))
            Core->TxKeyReady = true;
        return true;
    default:
        return false;
    }
}

void WlanMlmeCommandDone(MTK_WLAN_CORE *Core, const WLAN_PENDING_CMD *Done,
                         MTK_WLAN_STATUS Status, uint8_t Eid, const uint8_t *Body, uint32_t Bytes)
{
    if (Done->Wait == WlanWaitLinkQuality) {
        if (Status == MtkWlanOk)
            QualityDone(Core, Eid, Body, Bytes);
        return;
    }
    if (Done->Wait != WlanWaitJoin || !Core->WaitingSta)
        return;
    if (Status == MtkWlanOk && Eid == EVENT_ACTIVATE_STA && Bytes >= 8 &&
        Body[6] == STA_INDEX && Body[7] == WLAN_BSS_INDEX && SameAddress(Body, Core->Bssid))
        FinishJoin(Core, MtkWlanOk, MtkWlanPhaseNone, 0, Core->AssocResponse, Core->AssocResponseBytes);
    else
        FinishJoin(Core, Status == MtkWlanOk ? MtkWlanFirmwareError : Status,
                   MtkWlanPhaseAssociation, 0, Core->AssocResponse, Core->AssocResponseBytes);
}

void WlanMlmeRxManagement(MTK_WLAN_CORE *Core, const uint8_t *Frame, uint32_t Bytes,
                           const MTK_WLAN_CHANNEL *Channel, int8_t Rssi, bool Mismatch)
{
    if (Bytes < 24 || (Frame[0] & 0x0fU) != 0)
        return;
    const uint8_t Subtype = Frame[0] & 0xf0U;
    const bool Leave = (Subtype == 0xa0 || Subtype == 0xc0) && Bytes >= 26, Group = (Frame[4] & 1U) != 0;
    /* IS_INCORRECT_SEC_RX_FRAME */
    const bool Insecure = Mismatch || (!Group && !(Frame[1] & 0x40U));
    if (Subtype == 0x80 || Subtype == 0x50) {
        WlanScanReport(Core, Frame, Bytes, Channel, Rssi);
        if (Subtype == 0x80 && Bytes >= 36 && Core->Link == WlanLinkConnected &&
            SameAddress(Frame + 16, Core->Bssid)) {
            SyncPowerSave(Core, Frame, Bytes);
            SyncErp(Core, Frame, Bytes);
        }
        return;
    }
    if (Core->Link == WlanLinkIdle || !(SameAddress(Frame + 4, Core->Address) || (Leave && Group)) ||
        !SameAddress(Frame + 10, Core->Bssid) || !SameAddress(Frame + 16, Core->Bssid) ||
        Channel->Band != Core->Channel.Band || Channel->Number != Core->Channel.Number)
        return;
    if (Subtype == 0xb0 && Bytes >= 30 && Core->Link == WlanLinkAuthenticating) {
        const uint16_t Algorithm = WlanGet16(Frame + 24);
        const uint16_t Transaction = WlanGet16(Frame + 26);
        const uint16_t Code = WlanGet16(Frame + 28);
        if (Core->ExternalAuth) {
            if (Algorithm == MTK_WLAN_AUTH_SAE && (Transaction == 1 || Transaction == 2) &&
                Core->Events.AuthenticationReceived)
                Core->Events.AuthenticationReceived(Core->Events.Context, Frame, (uint16_t)Bytes);
        } else if (Algorithm == MTK_WLAN_AUTH_OPEN && Transaction == 2) {
            MTK_WLAN_STATUS Status = Code ? MtkWlanDeviceError : MtkWlanAssociate(Core);
            if (Status != MtkWlanPending)
                FinishJoin(Core, Status, MtkWlanPhaseAuthentication, Code, Code ? Frame : NULL,
                           Code ? (uint16_t)Bytes : 0);
        }
    } else if (Subtype == (Core->Connect.HavePmkid ? 0x30 : 0x10) &&
               Bytes >= 30 && Core->Link == WlanLinkAssociating && !Core->WaitingSta) {
        const uint16_t Code = WlanGet16(Frame + 26);
        Core->Aid = (uint16_t)(WlanGet16(Frame + 28) & 0x3fffU);
        if (Code || !Core->Aid || Core->Aid > 2007 || Bytes > sizeof(Core->AssocResponse) ||
            !IesValid(Frame + 30, (uint16_t)(Bytes - 30))) {
            FinishJoin(Core, MtkWlanDeviceError, MtkWlanPhaseAssociation, Code, Frame, (uint16_t)Bytes);
            return;
        }
        memcpy(Core->AssocResponse, Frame, Bytes);
        Core->AssocResponseBytes = (uint16_t)Bytes;
        Core->LastRssi = Rssi;
        MTK_WLAN_STATUS Status = MtkWlanUnsupported;
        if (WlanSelectAssociationPhy(Core, Frame + 30, (uint16_t)(Bytes - 30), true))
            Status = UpdateBss(Core, true);
        /* aisUpdateBssInfoForJOIN: send BSS information before enabling EDCA. */
        if (Status == MtkWlanOk && Core->Phy.Qos)
            Status = WlanUpdateEdca(Core);
        if (Status == MtkWlanOk)
            Status = UpdateStation(Core, STA_STATE_3);
        if (Status != MtkWlanOk) {
            FinishJoin(Core, Status, MtkWlanPhaseAssociation, 0, Frame, (uint16_t)Bytes);
            return;
        }
        /* EVENT_ID_ACTIVATE_STA_REC answers; WlanCommandTick bounds the wait. */
        Core->WaitingSta = true;
        Core->LinkDeadlineUs = 0;
    } else if (Leave && Core->Link == WlanLinkAssociating) {
        /* saaFsmStaState2HandleRxDeauth; after the association response the
         * station is in STA_STATE_3 and every reason counts. */
        if (Core->WaitingSta || (Subtype == 0xc0 && WlanGet16(Frame + 24) == REASON_PREV_AUTH_INVALID))
            FinishJoin(Core, MtkWlanDeviceError, MtkWlanPhaseAssociation, 0, NULL, 0);
    } else if (Leave && Core->Link == WlanLinkConnected) {
        /* saaChkDeauthfrmParamHandler */
        if (!MfpLink(Core) || !Insecure) {
            LinkLost(Core, WlanGet16(Frame + 24), false, Frame, Bytes);
        } else if (!Group && !Core->SaQueries) {
            Core->SaQueryReason = WlanGet16(Frame + 24);
            SaQuery(Core, WlanNow(Core));
        }
    } else if (Subtype == 0xd0 && Bytes >= 28 && Frame[24] == SA_QUERY_CATEGORY &&
               Core->Link == WlanLinkConnected && MfpLink(Core) && !Insecure) {
        /* rsnSaQueryAction */
        const uint16_t Id = WlanGet16(Frame + 26);
        if (Frame[25] == SA_QUERY_REQUEST)
            (void)SendSaQuery(Core, SA_QUERY_RESPONSE, Id);
        for (unsigned Index = 0; Frame[25] == SA_QUERY_RESPONSE && Index < Core->SaQueries; ++Index)
            if (Core->SaQueryIds[Index] == Id)
                Core->SaQueries = 0;
    }
}

void WlanMlmeTick(MTK_WLAN_CORE *Core, uint64_t Now)
{
    WlanScanTick(Core, Now);
    const bool JoinOver = Core->JoinDeadlineUs && Now >= Core->JoinDeadlineUs;
    if (Core->Link == WlanLinkConnected) {
        /* aisFsmRunEventJoinTimeout: the channel request ends with the grant. */
        if (JoinOver)
            (void)ReleaseChannel(Core);
        if (Core->SaQueries && Now >= Core->SaQueryDueUs)
            SaQuery(Core, Now);
        QueryQuality(Core, Now);
        return;
    }
    if (Core->Link == WlanLinkDisconnecting) {
        if (Now >= Core->LinkDeadlineUs)
            LinkLost(Core, Core->LeaveReason, true, NULL, 0);
        return;
    }
    if (!JoinOver && (!Core->LinkDeadlineUs || Now < Core->LinkDeadlineUs))
        return;
    if (!JoinOver && Core->Sends < SEND_LIMIT) {
        if (Core->Link == WlanLinkAuthenticating && !Core->ExternalAuth && OpenAuthentication(Core) == MtkWlanOk)
            return;
        if (Core->Link == WlanLinkAssociating && SendAssociation(Core) == MtkWlanOk)
            return;
    }
    FinishJoin(Core, MtkWlanTimeout, Core->Link == WlanLinkAuthenticating ? MtkWlanPhaseAuthentication :
               MtkWlanPhaseAssociation, 0, Core->AssocResponse, Core->AssocResponseBytes);
}

void WlanMlmeStop(MTK_WLAN_CORE *Core)
{
    WlanRxBaReset(Core);
    Core->BssActive = false;                /* it goes with the firmware */
    WlanScanStop(Core);
    if (Core->Link != WlanLinkIdle) {
        if (Core->Link >= WlanLinkConnected) {
            Core->Link = WlanLinkIdle;
            Core->Events.Disconnected(Core->Events.Context, 3, true, NULL, 0);
        } else {
            Core->Link = WlanLinkIdle;
            MTK_WLAN_ASSOC_RESULT Result = {.Status = MtkWlanRemoved};
            memcpy(Result.Bssid, Core->Bssid, MTK_WLAN_ETH_ALEN);
            Core->Events.AssociationComplete(Core->Events.Context, &Result);
        }
    }
    Core->WaitingSta = Core->StaInstalled = Core->ChannelRequested = false;
    Core->PairwiseKey = Core->PortOpen = Core->PowerSyncPending = false;
    Core->SaQueries = 0;
    Core->LinkDeadlineUs = Core->JoinDeadlineUs = 0;
    memset(Core->GroupWtbl, 0, sizeof(Core->GroupWtbl));
}
