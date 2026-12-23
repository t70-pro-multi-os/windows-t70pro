/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "WlanInternal.h"

/* IEEE HT/VHT elements and the WMM STA information and parameter elements.
 * Firmware consumes the resulting link mode through the channel request,
 * CMD_SET_BSS_INFO, CMD_UPDATE_STA_RECORD and CMD_UPDATE_WMM_PARMS. */
#define IE_HT_CAP 45U
#define IE_HT_OP 61U
#define IE_VHT_CAP 191U
#define IE_VHT_OP 192U
#define IE_VENDOR 221U
#define HT_CAP_BYTES 26U
#define HT_OP_BYTES 22U
#define VHT_CAP_BYTES 12U
#define VHT_OP_BYTES 5U
#define HT_CAP_WIDTH_40 0x0002U
#define HT_CAP_40_INTOLERANT 0x4000U
#define HT_OP_WIDTH_ANY 4U
#define HT_AMPDU_LENGTH_64K 3U
#define VHT_AMPDU_LENGTH_64K (3U << 23)
#define VHT_MCS_ONE_STREAM 0xfffcU   /* MCS 0-7 on stream 1 */
#define CMD_UPDATE_WMM_PARMS 0x1dU
#define AC_QUE_PARMS_BYTES 10U

static const uint8_t WmmPrefix[] = {0x00, 0x50, 0xf2, 2};
/* IEEE EDCA defaults (BE, BK, VI, VO), used when the AP omits parameters. */
static const uint8_t EdcaDefault[4][4] = {
    {0x03, 0xa4, 0, 0}, {0x27, 0xa4, 0, 0},
    {0x42, 0x34, 94, 0}, {0x62, 0x23, 47, 0}
};

static bool WmmIe(const uint8_t *Ie)
{
    return Ie[0] == IE_VENDOR && Ie[1] >= sizeof(WmmPrefix) &&
           !memcmp(Ie + 2, WmmPrefix, sizeof(WmmPrefix));
}

bool WlanOwnsAssociationIe(const uint8_t *Ie)
{
    return Ie[0] == IE_HT_CAP || Ie[0] == IE_HT_OP ||
           Ie[0] == IE_VHT_CAP || Ie[0] == IE_VHT_OP || WmmIe(Ie);
}

static bool ChannelAllowed(const MTK_WLAN_CORE *Core, int Number)
{
    if (Number <= 0 || Number > UINT8_MAX)
        return false;
    const MTK_WLAN_CHANNEL Channel = {Core->Channel.Band, (uint8_t)Number};
    return WlanChannelSupported(Core, Channel);
}

static bool Center80Allowed(const MTK_WLAN_CORE *Core, uint8_t Center)
{
    /* The permitted 80 MHz blocks in the driver's 5 GHz channel plan. */
    static const uint8_t Centers[] = {42, 58, 106, 122, 138, 155};
    bool Known = false;
    for (size_t Index = 0; Index < sizeof(Centers); ++Index)
        Known |= Centers[Index] == Center;
    if (!Known)
        return false;
    bool IncludesPrimary = false;
    for (int Offset = -6; Offset <= 6; Offset += 4) {
        if (!ChannelAllowed(Core, Center + Offset))
            return false;
        IncludesPrimary |= Core->Channel.Number == Center + Offset;
    }
    return IncludesPrimary;
}

static void ReadEdca(WLAN_ASSOC_PHY *Phy, const uint8_t *Parameters)
{
    uint8_t Seen = 0;
    for (unsigned Index = 0; Index < 4; ++Index) {
        const uint8_t *Ac = Parameters + 4 * Index;
        const unsigned Aci = (Ac[0] >> 5) & 3U;
        if ((Seen & (1U << Aci)) || (Ac[0] & 15U) < 2 || (Ac[1] & 15U) > (Ac[1] >> 4))
            return;
        Seen |= 1U << Aci;
    }
    for (unsigned Index = 0; Index < 4; ++Index) {
        const uint8_t *Ac = Parameters + 4 * Index;
        memcpy(Phy->Edca[(Ac[0] >> 5) & 3U], Ac, 4);
    }
}

bool WlanSelectAssociationPhy(MTK_WLAN_CORE *Core, const uint8_t *Ies, uint16_t Bytes, bool Response)
{
    const WLAN_ASSOC_PHY Offered = Core->Phy;
    WLAN_ASSOC_PHY Phy = {.Type = Core->Channel.Band == MtkWlanBand5G ? MtkWlanPhyOfdm :
                                  (Core->OperationalRates & 0x3fc0U) ? MtkWlanPhyErp : MtkWlanPhyDsss,
                          .Width = 20, .Center = Core->Channel.Number};
    const uint8_t *Ht = NULL, *HtOp = NULL, *Vht = NULL, *VhtOp = NULL, *Edca = NULL;
    const unsigned Allowed = Core->Connect.AllowedPhys ? Core->Connect.AllowedPhys : UINT8_MAX;
    const bool HighRateCipher = !Core->Connect.PairwiseCipher ||
        Core->Connect.PairwiseCipher == MTK_WLAN_CIPHER_CCMP ||
        Core->Connect.PairwiseCipher == MTK_WLAN_CIPHER_GCMP;
    memcpy(Phy.Edca, Response ? Offered.Edca : EdcaDefault, sizeof(Phy.Edca));
    for (uint32_t Offset = 0; Offset + 2U <= Bytes;) {
        const uint8_t *Ie = Ies + Offset;
        const uint8_t Length = Ie[1];
        if (Offset + 2U + Length > Bytes)
            return false;
        if (Ie[0] == IE_HT_CAP && Length == HT_CAP_BYTES)
            Ht = Ie + 2;
        else if (Ie[0] == IE_HT_OP && Length == HT_OP_BYTES)
            HtOp = Ie + 2;
        else if (Ie[0] == IE_VHT_CAP && Length == VHT_CAP_BYTES)
            Vht = Ie + 2;
        else if (Ie[0] == IE_VHT_OP && Length == VHT_OP_BYTES)
            VhtOp = Ie + 2;
        else if (WmmIe(Ie) && Length >= 7 && Ie[7] == 1) {
            Phy.Qos = Phy.Qos || Ie[6] == 0 || Ie[6] == 1;
            if (Ie[6] == 1 && Length == 24)
                Edca = Ie + 10;
        }
        Offset += 2U + Length;
    }
    if (Edca)
        ReadEdca(&Phy, Edca);

    const unsigned MaxWidth = Response && Offered.Width < Core->Caps.MaxChannelWidth ?
                              Offered.Width : Core->Caps.MaxChannelWidth;
    if (Core->Caps.Ht && HighRateCipher && (Allowed & (MtkWlanPhyHt | MtkWlanPhyVht)) &&
        (!Response || Offered.Type >= MtkWlanPhyHt) && Ht && Ht[3] && HtOp &&
        HtOp[0] == Core->Channel.Number) {
        /* mqmProcessAssocRsp also recognizes QoS from a valid HT capability. */
        Phy.Type = MtkWlanPhyHt;
        Phy.Qos = true;
        Phy.HtCap = WlanGet16(Ht);
        Phy.HtAmpdu = Ht[2];
        Phy.HtMcs = Ht[3];
        Phy.HtOp1 = HtOp[1];
        Phy.HtOp2 = WlanGet16(HtOp + 2);
        Phy.HtOp3 = WlanGet16(HtOp + 4);
        const unsigned Secondary = HtOp[1] & 3U;
        /* Keep 2.4 GHz at 20 MHz. Wide operation there also needs OBSS
         * coexistence scans and the 20/40 BSS coexistence procedure. */
        const int Offset = Secondary == 1 ? 4 : -4;
        if (Core->Channel.Band == MtkWlanBand5G && MaxWidth >= 40 &&
            (Phy.HtCap & HT_CAP_WIDTH_40) && !(Phy.HtCap & HT_CAP_40_INTOLERANT) &&
            (HtOp[1] & HT_OP_WIDTH_ANY) && (Secondary == 1 || Secondary == 3) &&
            ChannelAllowed(Core, Core->Channel.Number + Offset)) {
            Phy.Width = 40;
            Phy.Secondary = (uint8_t)Secondary;
            Phy.Center = (uint8_t)(Core->Channel.Number + Offset / 2);
        }
        if (Core->Caps.Vht && (Allowed & MtkWlanPhyVht) && Core->Channel.Band == MtkWlanBand5G &&
            (!Response || Offered.Type == MtkWlanPhyVht) && Vht && VhtOp &&
            (Vht[4] & 3U) != 3U && (Vht[8] & 3U) != 3U) {
            Phy.Type = MtkWlanPhyVht;
            Phy.VhtCap = WlanGet32(Vht);
            /* Program only the rates this station also announced. */
            Phy.VhtRxMcs = Phy.VhtTxMcs = VHT_MCS_ONE_STREAM;
            if (Phy.Width == 40 && MaxWidth >= 80 && VhtOp[0] == 1 &&
                Center80Allowed(Core, VhtOp[1])) {
                Phy.Width = 80;
                Phy.Center = VhtOp[1];
            }
        }
        if (Phy.Width == 20) {
            Phy.HtCap &= (uint16_t)~HT_CAP_WIDTH_40;
            Phy.HtOp1 &= (uint8_t)~7U;
        }
    }
    if (Response)
        Phy.Qos = Phy.Qos && Offered.Qos;
    if (!(Allowed & Phy.Type))
        return false;
    Core->Phy = Phy;
    return true;
}

unsigned WlanWriteAssociationPhy(const MTK_WLAN_CORE *Core, uint8_t *Out)
{
    const WLAN_ASSOC_PHY *Phy = &Core->Phy;
    unsigned Bytes = 0;
    if (Phy->Type >= MtkWlanPhyHt) {
        Out[0] = IE_HT_CAP;
        Out[1] = HT_CAP_BYTES;
        memset(Out + 2, 0, HT_CAP_BYTES);
        WlanPut16(Out + 2, Phy->Width >= 40 ? HT_CAP_WIDTH_40 : 0);
        Out[4] = HT_AMPDU_LENGTH_64K;             /* gen4m AMPDU_PARAM_MAX_AMPDU_LEN_64K */
        Out[5] = 0xff;                            /* one stream, MCS 0-7 */
        Bytes += 2 + HT_CAP_BYTES;
    }
    if (Phy->Type == MtkWlanPhyVht) {
        uint8_t *Ie = Out + Bytes;
        Ie[0] = IE_VHT_CAP;
        Ie[1] = VHT_CAP_BYTES;
        memset(Ie + 2, 0, VHT_CAP_BYTES);          /* up to 80 MHz */
        WlanPut32(Ie + 2, VHT_AMPDU_LENGTH_64K);   /* bounded like the RX reorder window */
        WlanPut16(Ie + 6, VHT_MCS_ONE_STREAM);
        WlanPut16(Ie + 10, VHT_MCS_ONE_STREAM);
        Bytes += 2 + VHT_CAP_BYTES;
    }
    if (Phy->Qos) {
        static const uint8_t WmmSta[] = {IE_VENDOR, 7, 0, 0x50, 0xf2, 2, 0, 1, 0};
        memcpy(Out + Bytes, WmmSta, sizeof(WmmSta));
        Bytes += sizeof(WmmSta);
    }
    return Bytes;
}

MTK_WLAN_STATUS WlanUpdateEdca(MTK_WLAN_CORE *Core)
{
    const unsigned Bytes = 4 * AC_QUE_PARMS_BYTES + 4;
    uint8_t *Payload = WlanCommandPayload(Core, Bytes);
    for (unsigned Aci = 0; Aci < 4; ++Aci) {
        const uint8_t *Ac = Core->Phy.Edca[Aci];
        uint8_t *Params = Payload + Aci * AC_QUE_PARMS_BYTES;
        WlanPut16(Params, (uint16_t)((1U << (Ac[1] & 15U)) - 1U));
        WlanPut16(Params + 2, (uint16_t)((1U << (Ac[1] >> 4)) - 1U));
        WlanPut16(Params + 4, WlanGet16(Ac + 2));
        WlanPut16(Params + 6, Ac[0] & 15U);
        Params[9] = (Ac[0] >> 4) & 1U;
    }
    Payload[Bytes - 4] = WLAN_BSS_INDEX;
    Payload[Bytes - 3] = Core->Phy.Qos;
    return WlanCommandSend(Core, CMD_UPDATE_WMM_PARMS, true, Bytes, WlanWaitNone, NULL);
}
