/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "WlanInternal.h"

#define CMD_ADD_REMOVE_KEY 0x07U
#define CMD_BSS_ACTIVATE 0x11U
#define CMD_SET_BSS 0x12U
#define CMD_UPDATE_STA 0x13U
#define CMD_REMOVE_STA 0x14U
#define CMD_PM_CONNECTED 0x16U
#define CMD_PM_ABORT 0x17U
#define CMD_CHANNEL 0x1cU
#define EVENT_LINK_QUALITY 0x02U
#define EVENT_ACTIVATE_STA 0x0cU
#define EVENT_CHANNEL 0x10U
#define EVENT_BEACON_TIMEOUT 0x13U

#define BSS_BYTES 120U
#define STA_BYTES 172U
#define KEY_BYTES 64U
#define STA_INDEX 0U
#define UNICAST_WTBL 1U
#define BROADCAST_WTBL 0U
#define GROUP_WTBL_FIRST 2U
#define JOIN_INTERVAL_MS 5000U
#define RESPONSE_US UINT64_C(850000)
#define CHANNEL_US UINT64_C(2000000)
#define AUTH_RETRIES 2U

static bool SameAddress(const uint8_t *A, const uint8_t *B)
{
    return memcmp(A, B, MTK_WLAN_ETH_ALEN) == 0;
}

static bool AddressValid(const uint8_t *Address)
{
    static const uint8_t Zero[6];
    return !(Address[0] & 1) && !SameAddress(Address, Zero);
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
    return WlanCommandSend(Core, Id, true, Bytes, WlanWaitNone, 0, NULL);
}

MTK_WLAN_STATUS WlanActivateBss(MTK_WLAN_CORE *Core, bool Active)
{
    uint8_t *Payload = WlanCommandPayload(Core, 12);
    Payload[0] = WLAN_BSS_INDEX;
    Payload[1] = Active ? 1 : 0;
    Payload[3] = Core->OwnMacIdx;
    memcpy(Payload + 4, Core->Address, MTK_WLAN_ETH_ALEN);
    Payload[10] = BROADCAST_WTBL;
    MTK_WLAN_STATUS Status = Command(Core, CMD_BSS_ACTIVATE, 12);
    if (Status == MtkWlanOk)
        Core->BssActive = Active;
    return Status;
}

static MTK_WLAN_STATUS ChannelPrivilege(MTK_WLAN_CORE *Core, bool Release)
{
    uint8_t *Payload = WlanCommandPayload(Core, 24);
    Payload[0] = WLAN_BSS_INDEX;
    Payload[1] = Core->TokenId;
    Payload[2] = Release ? 1 : 0;
    Payload[3] = Core->Channel.Number;
    Payload[5] = (uint8_t)(1U + Core->Channel.Band);
    Payload[10] = 4; // ENUM_BAND_AUTO
    if (!Release)
        WlanPut32(Payload + 12, JOIN_INTERVAL_MS);
    MTK_WLAN_STATUS Status = Command(Core, CMD_CHANNEL, 24);
    if (Status == MtkWlanOk)
        Core->ChannelRequested = !Release;
    return Status;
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

static uint8_t NonHtPhy(const MTK_WLAN_CORE *Core)
{
    return Core->Channel.Band == MtkWlanBand5G ? 2U : (Core->OperationalRates & 0x3fc0U) ? 1U : 0U;
}

static MTK_WLAN_STATUS UpdateBss(MTK_WLAN_CORE *Core, bool Connected)
{
    const MTK_WLAN_CONNECT_REQUEST *Join = &Core->Connect;
    uint8_t *Payload = WlanCommandPayload(Core, BSS_BYTES);
    Payload[0] = WLAN_BSS_INDEX;
    Payload[1] = Connected ? 0 : 1;
    Payload[3] = Join->Ssid.Length;
    memcpy(Payload + 4, Join->Ssid.Bytes, Join->Ssid.Length);
    memcpy(Payload + 36, Core->Bssid, MTK_WLAN_ETH_ALEN);
    WlanPut16(Payload + 44, Core->OperationalRates);
    WlanPut16(Payload + 46, Core->BasicRates);
    Payload[48] = Connected ? STA_INDEX : 0xffU;
    WlanPut16(Payload + 50, Core->BasicRate);
    Payload[52] = NonHtPhy(Core);
    Payload[53] = Join->Akm == MTK_WLAN_AKM_SAE ? 11 : Join->PairwiseCipher ? 7 : 0;
    Payload[54] = Join->PairwiseCipher ? (Core->PairwiseKey ? 6 : 7) : 1;
    Payload[55] = (uint8_t)(1U << NonHtPhy(Core));
    Payload[58] = BROADCAST_WTBL;
    Payload[68] = WLAN_BSS_INDEX;
    Payload[69] = (uint8_t)(1U + Core->Channel.Band);
    Payload[70] = Core->Channel.Number;
    Payload[81] = (Join->Capability & 0x0020U) != 0;
    Payload[82] = (Join->Capability & 0x0400U) != 0;
    Payload[88] = 1;
    Payload[89] = 1;
    Payload[92] = 4;
    Payload[95] = 1;
    return Command(Core, CMD_SET_BSS, BSS_BYTES);
}

static MTK_WLAN_STATUS UpdateStation(MTK_WLAN_CORE *Core, unsigned State, bool Confirm)
{
    uint8_t *Payload = WlanCommandPayload(Core, STA_BYTES);
    Payload[0] = STA_INDEX;
    Payload[1] = 0x41; // STA_TYPE_LEGACY_AP
    memcpy(Payload + 2, Core->Bssid, MTK_WLAN_ETH_ALEN);
    WlanPut16(Payload + 8, Core->Aid);
    WlanPut16(Payload + 10, Core->Connect.ListenInterval ? Core->Connect.ListenInterval : 10);
    Payload[12] = WLAN_BSS_INDEX;
    Payload[13] = (uint8_t)(1U << NonHtPhy(Core));
    WlanPut16(Payload + 14, Core->OperationalRates);
    WlanPut16(Payload + 16, Core->BasicRates);
    Payload[20] = (uint8_t)State;
    Payload[50] = (uint8_t)(Core->LastRssi < -110 ? 0 : 2 * (Core->LastRssi + 110));
    Payload[51] = Confirm ? 1 : 0;
    Payload[54] = Core->WlanIdx;
    Payload[55] = 0xffU;
    WlanPut16(Payload + 74, Core->BasicRate);
    MTK_WLAN_STATUS Status = WlanCommandSend(Core, CMD_UPDATE_STA, true, STA_BYTES,
                                             Confirm ? WlanWaitJoin : WlanWaitNone, 0, NULL);
    if (Status == MtkWlanOk)
        Core->StaInstalled = true;
    return Status;
}

static void RemoveStation(MTK_WLAN_CORE *Core)
{
    if (Core->StaInstalled) {
        uint8_t *Payload = WlanCommandPayload(Core, 4);
        Payload[0] = 1; // STA_REC_CMD_ACTION_REMOVE_STA
        Payload[1] = STA_INDEX;
        Payload[2] = WLAN_BSS_INDEX;
        (void)Command(Core, CMD_REMOVE_STA, 4);
        Core->StaInstalled = false;
    }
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
        .RequestFrame = Core->AssocRequest, .RequestBytes = Core->AssocRequestBytes,
        .ResponseFrame = Frame, .ResponseBytes = Bytes,
    };
    memcpy(Result.Bssid, Core->Bssid, MTK_WLAN_ETH_ALEN);
    Core->Link = Status == MtkWlanOk ? WlanLinkConnected : WlanLinkIdle;
    Core->PortOpen = Status == MtkWlanOk && !Core->Connect.PairwiseCipher;
    Core->WaitingSta = false;
    Core->LinkDeadlineUs = 0;
    if (Core->ChannelRequested)
        (void)ChannelPrivilege(Core, true);
    if (Status != MtkWlanOk) {
        RemoveStation(Core);
        Core->PortOpen = false;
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
    return WlanTxManagement(Core, Frame, 30U + Bytes, false);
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
    Core->AssocRequestBytes = 0;
    Core->AssocResponseBytes = 0;
    Core->AuthRetries = 0;
    Core->WlanIdx = UNICAST_WTBL;
    Core->ExternalAuth = Join->AuthAlgorithm == MTK_WLAN_AUTH_SAE;
    Core->PairwiseKey = Core->PortOpen = false;
    Core->GroupKeys = 0;
    Core->LastRssi = -75;
    ReadRates(Core);
    MTK_WLAN_STATUS Status = Core->BssActive ? MtkWlanOk : WlanActivateBss(Core, true);
    if (Status == MtkWlanOk)
        Status = UpdateBss(Core, false);
    if (Status == MtkWlanOk)
        Status = UpdateStation(Core, 1, false);
    if (Status == MtkWlanOk) {
        ++Core->TokenId;
        Status = ChannelPrivilege(Core, false);
    }
    if (Status != MtkWlanOk) {
        RemoveStation(Core);
        return Status;
    }
    Core->Link = WlanLinkJoining;
    Core->LinkDeadlineUs = WlanNow(Core) + CHANNEL_US;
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
    /* Host-supplied association IEs: keep supplemental IEs, and ensure
     * station-owned SSID/rates/RSN elements cannot be duplicated. */
    for (uint16_t Offset = 0; Offset < Join->AssocIeBytes;) {
        const uint8_t *Ie = Join->AssocIes + Offset;
        const uint16_t Next = (uint16_t)(2U + Ie[1]);
        if (Ie[0] != 0 && Ie[0] != 1 && Ie[0] != 48 && Ie[0] != 50 &&
            Ie[0] != 45 && Ie[0] != 191) {
            if (Next > sizeof(Core->AssocRequest) - Bytes)
                return MtkWlanInvalid;
            memcpy(Frame + Bytes, Ie, Next);
            Bytes = (uint16_t)(Bytes + Next);
        }
        Offset = (uint16_t)(Offset + Next);
    }
    MTK_WLAN_STATUS Status = UpdateStation(Core, 2, false);
    if (Status == MtkWlanOk)
        Status = WlanTxManagement(Core, Frame, Bytes, false);
    if (Status == MtkWlanOk) {
        Core->AssocRequestBytes = Bytes;
        Core->Link = WlanLinkAssociating;
        Core->LinkDeadlineUs = WlanNow(Core) + RESPONSE_US;
        return MtkWlanPending;
    }
    return Status;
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

static void LinkLost(MTK_WLAN_CORE *Core, uint16_t Reason, bool Local)
{
    Core->PortOpen = false;
    MTK_WLAN_STATUS Status = MtkWlanOk;
    if (Core->PairwiseKey)
        Status = MtkWlanDeleteKey(Core, MtkWlanKeyPairwise, 0, Core->Bssid);
    for (uint8_t Index = 0; Index < 6; ++Index) {
        if (!(Core->GroupKeys & (1U << Index)))
            continue;
        MTK_WLAN_STATUS Removed = MtkWlanDeleteKey(Core, Index < 4 ? MtkWlanKeyGroup : MtkWlanKeyIgtk,
                                                   Index, NULL);
        if (Status == MtkWlanOk)
            Status = Removed;
    }
    if (Status != MtkWlanOk && Core->Started && !Core->Faulted)
        WlanFault(Core, Status, MtkWlanStageRunning, CMD_ADD_REMOVE_KEY);
    Core->Link = WlanLinkIdle;
    Core->PortOpen = Core->PairwiseKey = false;
    Core->GroupKeys = 0;
    Core->Aid = 0;
    Core->LinkDeadlineUs = 0;
    (void)WlanCommandPayload(Core, 4);
    (void)Command(Core, CMD_PM_ABORT, 4);
    RemoveStation(Core);
    (void)UpdateBss(Core, false);
    WlanDataStop(Core);
    Core->Events.Disconnected(Core->Events.Context, Reason, Local);
}

MTK_WLAN_STATUS MtkWlanDisconnect(MTK_WLAN_CORE *Core, uint16_t ReasonCode)
{
    if (!Core)
        return MtkWlanInvalid;
    if (Core->Link == WlanLinkIdle)
        return MtkWlanOk;
    if (Core->Link != WlanLinkConnected) {
        FinishJoin(Core, MtkWlanRemoved, MtkWlanPhaseNone, 0, NULL, 0);
        return MtkWlanOk;
    }
    uint8_t *Frame = Core->ManagementFrame;
    FrameHeader(Core, 0xc0, Frame);
    WlanPut16(Frame + 24, ReasonCode ? ReasonCode : 3);
    (void)WlanTxManagement(Core, Frame, 26, Core->PairwiseKey && Core->Connect.ManagementFrameProtection);
    LinkLost(Core, ReasonCode, true);
    return MtkWlanOk;
}

static MTK_WLAN_STATUS KeyCommand(MTK_WLAN_CORE *Core, const MTK_WLAN_KEY *Key, bool Add)
{
    if (!Core || !Key || (unsigned)Key->Type > MtkWlanKeyIgtk ||
        (Key->Type == MtkWlanKeyPairwise && Key->Index != 0) ||
        (Key->Type == MtkWlanKeyGroup && Key->Index > 3) ||
        (Key->Type == MtkWlanKeyIgtk && (Key->Index < 4 || Key->Index > 5)))
        return MtkWlanInvalid;
    if (Core->Link != WlanLinkConnected)
        return MtkWlanNotReady;
    if (Key->Type == MtkWlanKeyPairwise && !SameAddress(Key->Peer, Core->Bssid))
        return MtkWlanInvalid;
    uint32_t Expected = Key->Type == MtkWlanKeyPairwise ? Core->Connect.PairwiseCipher :
                        Key->Type == MtkWlanKeyIgtk ? MTK_WLAN_CIPHER_BIP_CMAC : Core->Connect.GroupCipher;
    uint8_t Algorithm = Cipher(Expected);
    if (!Algorithm || (Add && (Key->Cipher != Expected || Key->KeyBytes != 16)) ||
        (Key->Type == MtkWlanKeyIgtk && !Core->Connect.ManagementFrameProtection))
        return MtkWlanUnsupported;

    uint8_t *Payload = WlanCommandPayload(Core, KEY_BYTES);
    Payload[0] = Add ? 1 : 0;
    Payload[1] = Key->Type == MtkWlanKeyPairwise && Add;
    Payload[2] = Key->Type == MtkWlanKeyPairwise;
    memcpy(Payload + 4, Core->Bssid, MTK_WLAN_ETH_ALEN);
    Payload[10] = WLAN_BSS_INDEX;
    Payload[11] = Algorithm;
    Payload[12] = Key->Type == MtkWlanKeyIgtk ? 3 : Key->Index;
    Payload[13] = Add ? Key->KeyBytes : 0;
    Payload[14] = Key->Type == MtkWlanKeyPairwise ? Core->WlanIdx :
                  Key->Type == MtkWlanKeyIgtk ? BROADCAST_WTBL : (uint8_t)(GROUP_WTBL_FIRST + Key->Index);
    Payload[15] = Core->Connect.ManagementFrameProtection;
    if (Add) {
        memcpy(Payload + 16, Key->Key, Key->KeyBytes);
        WlanPut32(Payload + 48, (uint32_t)Key->ReceiveSequence);
        WlanPut32(Payload + 52, (uint32_t)(Key->ReceiveSequence >> 32));
    }
    MTK_WLAN_STATUS Status = Command(Core, CMD_ADD_REMOVE_KEY, KEY_BYTES);
    volatile uint8_t *Material = Payload + 16;
    for (unsigned Index = 0; Index < 32; ++Index)
        Material[Index] = 0;
    if (Status == MtkWlanOk) {
        if (Key->Type == MtkWlanKeyPairwise) {
            Core->PairwiseKey = Add;
            if (!Add)
                Core->PortOpen = false;
        } else {
            uint8_t Bit = (uint8_t)(1U << Key->Index);
            Core->GroupKeys = Add ? (uint8_t)(Core->GroupKeys | Bit) : (uint8_t)(Core->GroupKeys & ~Bit);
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
    return MtkWlanOk;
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
    Core->Link = WlanLinkAuthenticating;
    uint32_t Milliseconds = WlanGet32(Body + 12);
    if (Milliseconds > JOIN_INTERVAL_MS)
        Milliseconds = JOIN_INTERVAL_MS;
    Core->LinkDeadlineUs = WlanNow(Core) + (uint64_t)Milliseconds * 1000U;
    if (!Core->ExternalAuth) {
        MTK_WLAN_STATUS Status = Authentication(Core, MTK_WLAN_AUTH_OPEN, 1, 0, NULL, 0);
        if (Status != MtkWlanOk)
            FinishJoin(Core, Status, MtkWlanPhaseAuthentication, 0, NULL, 0);
        else
            Core->LinkDeadlineUs = WlanNow(Core) + RESPONSE_US;
    }
}

static void StationActivated(MTK_WLAN_CORE *Core, const uint8_t *Body, uint32_t Bytes)
{
    if (Bytes < 8 || !Core->WaitingSta || Body[6] != STA_INDEX || Body[7] != WLAN_BSS_INDEX ||
        !SameAddress(Body, Core->Bssid))
        return;
    uint8_t *Payload = WlanCommandPayload(Core, 12);
    WlanPut16(Payload + 2, Core->Aid);
    WlanPut16(Payload + 4, Core->Connect.BeaconInterval);
    MTK_WLAN_STATUS Status = Command(Core, CMD_PM_CONNECTED, 12);
    FinishJoin(Core, Status, Status == MtkWlanOk ? MtkWlanPhaseNone : MtkWlanPhaseAssociation, 0,
               Core->AssocResponse, Core->AssocResponseBytes);
}

bool WlanMlmeEvent(MTK_WLAN_CORE *Core, uint8_t Eid, uint8_t Seq,
                    const uint8_t *Body, uint32_t Bytes)
{
    (void)Seq;
    if (WlanScanEvent(Core, Eid, Body, Bytes))
        return true;
    switch (Eid) {
    case EVENT_CHANNEL:
        ChannelGrant(Core, Body, Bytes);
        return true;
    case EVENT_BEACON_TIMEOUT:
        if (Bytes && Body[0] == WLAN_BSS_INDEX && Core->Link == WlanLinkConnected)
            LinkLost(Core, 4, false);
        return true;
    case EVENT_LINK_QUALITY:
        if (Bytes && Core->Link == WlanLinkConnected && Core->Events.LinkQuality)
            Core->Events.LinkQuality(Core->Events.Context, (int8_t)Body[0], 0);
        return true;
    default:
        return false;
    }
}

void WlanMlmeCommandDone(MTK_WLAN_CORE *Core, const WLAN_PENDING_CMD *Done,
                         MTK_WLAN_STATUS Status, uint8_t Eid, const uint8_t *Body, uint32_t Bytes)
{
    if (Done->Wait != WlanWaitJoin || !Core->WaitingSta)
        return;
    if (Status == MtkWlanOk && Eid == EVENT_ACTIVATE_STA && Bytes >= 8 &&
        Body[6] == STA_INDEX && Body[7] == WLAN_BSS_INDEX && SameAddress(Body, Core->Bssid))
        StationActivated(Core, Body, Bytes);
    else
        FinishJoin(Core, Status == MtkWlanOk ? MtkWlanFirmwareError : Status,
                   MtkWlanPhaseAssociation, 0, Core->AssocResponse, Core->AssocResponseBytes);
}

void WlanMlmeRxManagement(MTK_WLAN_CORE *Core, const uint8_t *Frame, uint32_t Bytes,
                           const MTK_WLAN_CHANNEL *Channel, int8_t Rssi)
{
    if (Bytes < 24 || (Frame[0] & 0x0fU) != 0)
        return;
    uint8_t Subtype = Frame[0] & 0xf0U;
    if (Subtype == 0x80 || Subtype == 0x50) {
        WlanScanReport(Core, Frame, Bytes, Channel, Rssi);
        return;
    }
    if (Core->Link == WlanLinkIdle || !SameAddress(Frame + 4, Core->Address) ||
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
                FinishJoin(Core, Status, MtkWlanPhaseAuthentication, Code, NULL, 0);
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
        MTK_WLAN_STATUS Status = UpdateBss(Core, true);
        if (Status == MtkWlanOk)
            Status = UpdateStation(Core, 3, true);
        if (Status != MtkWlanOk) {
            FinishJoin(Core, Status, MtkWlanPhaseAssociation, 0, Frame, (uint16_t)Bytes);
            return;
        }
        Core->WaitingSta = true;
        Core->LinkDeadlineUs = WlanNow(Core) + RESPONSE_US;
    } else if ((Subtype == 0xa0 || Subtype == 0xc0) && Bytes >= 26 && Core->Link == WlanLinkConnected) {
        if (!Core->PairwiseKey || !Core->Connect.ManagementFrameProtection || (Frame[1] & 0x40U))
            LinkLost(Core, WlanGet16(Frame + 24), false);
    }
}

void WlanMlmeTick(MTK_WLAN_CORE *Core, uint64_t Now)
{
    WlanScanTick(Core, Now);
    if (!Core->LinkDeadlineUs || Now < Core->LinkDeadlineUs)
        return;
    if (Core->Link == WlanLinkAuthenticating && !Core->ExternalAuth && Core->AuthRetries < AUTH_RETRIES) {
        ++Core->AuthRetries;
        if (Authentication(Core, MTK_WLAN_AUTH_OPEN, 1, 0, NULL, 0) == MtkWlanOk) {
            Core->LinkDeadlineUs = Now + RESPONSE_US;
            return;
        }
    }
    MTK_WLAN_PHASE Phase = Core->Link == WlanLinkJoining ? MtkWlanPhaseJoin :
        Core->Link == WlanLinkAuthenticating ? MtkWlanPhaseAuthentication : MtkWlanPhaseAssociation;
    FinishJoin(Core, MtkWlanTimeout, Phase, 0, Core->AssocResponse, Core->AssocResponseBytes);
}

void WlanMlmeStop(MTK_WLAN_CORE *Core)
{
    WlanScanStop(Core);
    if (Core->Link != WlanLinkIdle) {
        if (Core->Link == WlanLinkConnected) {
            Core->Link = WlanLinkIdle;
            Core->Events.Disconnected(Core->Events.Context, 3, true);
        } else {
            Core->Link = WlanLinkIdle;
            MTK_WLAN_ASSOC_RESULT Result = {.Status = MtkWlanRemoved};
            memcpy(Result.Bssid, Core->Bssid, MTK_WLAN_ETH_ALEN);
            Core->Events.AssociationComplete(Core->Events.Context, &Result);
        }
    }
    Core->WaitingSta = Core->StaInstalled = Core->ChannelRequested = Core->BssActive = false;
    Core->PairwiseKey = Core->PortOpen = false;
    Core->LinkDeadlineUs = 0;
    Core->GroupKeys = 0;
}
