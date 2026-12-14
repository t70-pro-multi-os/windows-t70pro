/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Data and management frame paths.
 *
 * TX data (stock nicTxFillDesc/nic_txd_v1_compose, halWpdmaWriteMsdu,
 * halTxUpdateCutThroughDesc, fillTxDescAppendByHostV2): a token buffer holds
 * [32-byte TXD][32-byte CONNAC append][802.3 frame]; the ring descriptor
 * covers the first 64 bytes and the append points the hardware at the
 * frame. The firmware returns the token in an MSDU report.
 * TX management (nicTxSetMngPacket, nicTxProcessMngPacket, nicTxCmd,
 * halWpdmaWriteCmd): [32-byte TXD][802.11 frame] on the command ring, MCU
 * port, queue 1, fixed lowest rate, driver sequence number.
 * RX (nic_rxd_v1_fill_rfb, nicRxProcessPacketType): data arrives header
 * translated (802.3) with RX status group 4; management frames arrive as
 * SW-defined frames; events and MSDU reports are dispatched by packet type.
 */
#include "WlanInternal.h"

#define TXD_BYTES               32U
#define TXD_HEADROOM            64U       /* TXD + CONNAC append */
#define TXD_ETHER_OFFSET        8U        /* (12 + 4-byte PSE header) / 2 */
#define TXD_Q_AC1               (1U << 2) /* best effort: TC1 -> MAC queue AC1 */
#define TXD_PORT_MCU            0x80U
#define TXD_Q_MCU1              (1U << 2)
#define TXD_LONG                0x80U
#define TXD_HF_802_11           (2U << 5)
#define TXD_ETHERNET_II         0x10U
#define TXD_PKT_FT_CMD          2U
#define TXD_BA_DISABLE          0x20U
#define TXD_FIXED_RATE          0x80U
#define TXD_RETRY_30            0xf000U
#define TXD_PROTECTED           0x0002U
#define TXD_SN_VALID            0x8000U
#define TXD_MGMT_LIFETIME       0x3dU     /* 2000 ms in 32-TU units */
#define MSDU_ID_VALID           0x8000U
#define TXD_LEN_LAST            0x8000U

#define RX_TYPE_DATA            2U
#define RX_TYPE_MSDU_REPORT     6U
#define RX_TYPE_SW              7U
#define RX_SW_MASK              0xe00fU
#define RX_SW_EVENT             0xe000U
#define RX_SW_FRAME             0xe001U
#define RX_H_TRAN               0x80U     /* DW1 bit 23 */
#define RX_H_OFFSET             0x40U     /* DW1 bit 22: 2 bytes of padding */
#define RX_FLAG_ERRORS          0x03faU
#define RX_FLAG_CLASS_ERROR     0x0001U
#define RX_FLAG_FRAG            0x0800U
#define RX_FLAG_NULL            0x1000U
#define RX_FLAG_NON_DATA        0x2000U
#define ETHERTYPE_EAPOL         0x888eU

/* ---- Rates ------------------------------------------------------------- */

/* Lowest basic rate of the BSS as a TXD fixed-rate code
 * (nicTxUpdateBssDefaultRate; TX_MODE_CCK 0x00 / TX_MODE_OFDM 0x40). */
uint16_t WlanLowestRate(const uint8_t *Ies, uint16_t Bytes, uint8_t Band)
{
    static const struct { uint8_t Rate; uint16_t Code; } Table[] = {
        {2, 0x00}, {4, 0x01}, {11, 0x02}, {22, 0x03},
        {12, 0x4b}, {18, 0x4f}, {24, 0x4a}, {36, 0x4e},
        {48, 0x49}, {72, 0x4d}, {96, 0x48}, {108, 0x4c},
    };
    uint8_t Lowest = 0xff;
    for (uint32_t Offset = 0; Ies && Offset + 2 <= Bytes;) {
        const uint8_t Id = Ies[Offset], Length = Ies[Offset + 1];
        if (Offset + 2U + Length > Bytes)
            break;
        if (Id == 1 || Id == 50) {
            for (uint8_t Index = 0; Index < Length; ++Index) {
                const uint8_t Rate = Ies[Offset + 2 + Index];
                const uint8_t Value = Rate & 0x7f;
                if ((Rate & 0x80) && Value < Lowest && (Band != MtkWlanBand5G || Value >= 12)) {
                    for (size_t Entry = 0; Entry < sizeof(Table) / sizeof(Table[0]); ++Entry)
                        if (Table[Entry].Rate == Value)
                            Lowest = Value;
                }
            }
        }
        Offset += 2U + Length;
    }
    for (size_t Entry = 0; Entry < sizeof(Table) / sizeof(Table[0]); ++Entry)
        if (Table[Entry].Rate == Lowest)
            return Table[Entry].Code;
    return Band == MtkWlanBand5G ? 0x4b : 0x00;
}

/* ---- Management TX ------------------------------------------------------ */

MTK_WLAN_STATUS WlanTxManagement(MTK_WLAN_CORE *Core, uint8_t *Frame, uint32_t Bytes, bool Protect)
{
    uint8_t *Stage = Core->TxStage;
    if (Bytes < 24 || TXD_BYTES + Bytes > WLAN_CMD_BYTES)
        return MtkWlanInvalid;
    const uint16_t Sequence = Core->TxSeq;
    Core->TxSeq = (uint16_t)((Core->TxSeq + 1) & 0xfff);
    WlanPut16(Frame + 22, (uint16_t)(Sequence << 4));
    if (Protect)
        Frame[1] |= 0x40;
    memset(Stage, 0, TXD_BYTES);
    WlanPut16(Stage, (uint16_t)(TXD_BYTES + Bytes));
    Stage[2] = (4 + 24) >> 1;
    Stage[3] = TXD_PORT_MCU | TXD_Q_MCU1;
    Stage[4] = Core->WlanIdx;
    Stage[5] = TXD_LONG | TXD_HF_802_11 | (24 >> 1);
    Stage[7] = (uint8_t)((Core->OwnMacIdx << 2) | TXD_PKT_FT_CMD);
    Stage[8] = (uint8_t)((((Frame[0] >> 2) & 3) << 4) | (Frame[0] >> 4));
    Stage[10] = TXD_MGMT_LIFETIME;
    Stage[11] = TXD_FIXED_RATE;
    WlanPut16(Stage + 12, (uint16_t)(TXD_RETRY_30 | (Protect ? TXD_PROTECTED : 0)));
    WlanPut16(Stage + 14, (uint16_t)(TXD_SN_VALID | Sequence));
    WlanPut16(Stage + 26, Core->BasicRate);   /* fixed rate from the TXD, SPE index 0 */
    memcpy(Stage + TXD_BYTES, Frame, Bytes);
    return WlanTxPostCopy(Core, &Core->Rings[WlanRingTxCmd], Stage, TXD_BYTES + Bytes);
}

/* ---- Data TX ------------------------------------------------------------ */

static uint32_t TokenOffset(const MTK_WLAN_CORE *Core, uint32_t Token)
{
    return Core->TokenOffset + Token * WLAN_TOKEN_BYTES;
}

uint32_t MtkWlanTransmitSlots(const MTK_WLAN_CORE *Core)
{
    if (!Core || !Core->Started || Core->Faulted || Core->Link != WlanLinkConnected)
        return 0;
    const uint32_t Tokens = WLAN_TOKENS - Core->TokensBusy;
    const uint32_t Ring = WlanTxFree(&Core->Rings[WlanRingTxData]);
    return Tokens < Ring ? Tokens : Ring;
}

/* EAPOL-Key frames of the pairwise handshake, and every non-key EAPOL
 * frame, leave unprotected (gl_kal.c ENUM_PKT_NON_PROTECTED_1X). */
static bool EapolUnprotected(const uint8_t *Frame, uint32_t Bytes)
{
    if (Bytes < 14 + 4 || Frame[15] != 3)   /* EAPOL packet type 3: Key */
        return true;
    if (Bytes < 14 + 4 + 3)
        return true;
    return (WlanGet16(Frame + 19) & 0x0800) != 0 || (Frame[20] & 0x08) != 0;
}

MTK_WLAN_STATUS MtkWlanTransmit(MTK_WLAN_CORE *Core, const uint8_t *Frame, uint32_t Bytes,
                                uint32_t Flags, uint32_t Cookie)
{
    uint8_t Head[TXD_HEADROOM];
    if (!Core || !Frame || Bytes < 14 || Bytes > MTK_WLAN_MAX_ETH_FRAME)
        return MtkWlanInvalid;
    if (!Core->Started || Core->Faulted)
        return MtkWlanNotReady;
    if (Core->Link != WlanLinkConnected)
        return MtkWlanNotReady;
    const uint16_t EtherType = (uint16_t)((Frame[12] << 8) | Frame[13]);
    const bool Eapol = EtherType == ETHERTYPE_EAPOL;
    if (!Core->PortOpen && !(Flags & MTK_WLAN_TX_EXEMPT))
        return MtkWlanNotReady;
    WLAN_RING *Ring = &Core->Rings[WlanRingTxData];
    if (WlanTxFree(Ring) == 0) {
        const MTK_WLAN_STATUS Status = WlanTxReclaim(Core, Ring);
        if (Status != MtkWlanOk) {
            WlanFault(Core, Status, MtkWlanStageRunning, Ring->Register);
            return Status;
        }
    }
    uint32_t Token = 0;
    while (Token < WLAN_TOKENS && Core->Tokens[Token].Busy)
        ++Token;
    if (Token == WLAN_TOKENS || WlanTxFree(Ring) == 0)
        return MtkWlanBusy;

    /* Protection: keys installed, unless this is an exempt or a handshake
     * EAPOL frame (nic_txd_v1_compose / secIsProtectedFrame). */
    bool Protect = Core->PairwiseKey;
    if (Eapol && EapolUnprotected(Frame, Bytes))
        Protect = false;
    if ((Flags & MTK_WLAN_TX_EXEMPT) && !Eapol)
        Protect = false;

    const uint32_t Buffer = TokenOffset(Core, Token);
    const uint64_t PayloadBus = WlanBus(Core, Buffer + TXD_HEADROOM);
    memset(Head, 0, sizeof(Head));
    WlanPut16(Head, (uint16_t)(TXD_BYTES + Bytes));
    Head[2] = TXD_ETHER_OFFSET;
    Head[3] = TXD_Q_AC1;
    Head[4] = Core->WlanIdx;
    Head[5] = (uint8_t)(TXD_LONG | (EtherType >= 0x600 ? TXD_ETHERNET_II : 0));
    Head[7] = (uint8_t)(Core->OwnMacIdx << 2);
    if (Eapol) {
        /* 1X frames: lowest fixed rate, no aggregation (nicTxFillMsduInfo). */
        Head[11] = TXD_BA_DISABLE | TXD_FIXED_RATE;
        WlanPut16(Head + 26, Core->BasicRate);
    }
    WlanPut16(Head + 12, (uint16_t)(TXD_RETRY_30 | (Protect ? TXD_PROTECTED : 0)));
    WlanPut16(Head + 32, (uint16_t)(Token | MSDU_ID_VALID));
    WlanPut32(Head + 40, (uint32_t)PayloadBus);
    WlanPut16(Head + 44, (uint16_t)((Bytes & 0xfff) | ((PayloadBus >> 20) & 0x7000) | TXD_LEN_LAST));
    WlanDmaWrite(Core, Buffer, Head, sizeof(Head));
    WlanDmaWrite(Core, Buffer + TXD_HEADROOM, Frame, Bytes);
    const MTK_WLAN_STATUS Status = WlanTxPostBus(Core, Ring, WlanBus(Core, Buffer), TXD_HEADROOM);
    if (Status != MtkWlanOk)
        return Status;
    Core->Tokens[Token].Busy = true;
    Core->Tokens[Token].Cookie = Cookie;
    ++Core->TokensBusy;
    ++Core->Stats.TxFrames;
    return MtkWlanOk;
}

static void CompleteToken(MTK_WLAN_CORE *Core, uint32_t Token, MTK_WLAN_STATUS Status)
{
    if (Token >= WLAN_TOKENS || !Core->Tokens[Token].Busy) {
        ++Core->Stats.RxDropped;
        return;
    }
    Core->Tokens[Token].Busy = false;
    --Core->TokensBusy;
    Core->Events.TransmitComplete(Core->Events.Context, Core->Tokens[Token].Cookie, Status);
}

/* halRxProcessMsduReport. */
static void MsduReport(MTK_WLAN_CORE *Core, const uint8_t *Packet, uint32_t Bytes)
{
    if (Bytes < 8)
        return;
    const uint32_t Word0 = WlanGet32(Packet), Word1 = WlanGet32(Packet + 4);
    const uint32_t Version = (Word1 >> 16) & 7;
    const uint32_t Count = Version == 3 ? (Word0 >> 16) & 0x3ff : (Word0 >> 16) & 0x7f;
    ++Core->Stats.TxReports;
    for (uint32_t Index = 0, Done = 0; Done < Count; ++Index) {
        uint32_t Token;
        if (Version == 0) {
            if (8 + (Index >> 1) * 4 + 4 > Bytes)
                break;
            Token = WlanGet16(Packet + 8 + (Index >> 1) * 4 + (Index & 1) * 2);
        } else {
            if (8 + Index * 4 + 4 > Bytes)
                break;
            const uint32_t Entry = WlanGet32(Packet + 8 + Index * 4);
            if (Version == 1)
                Token = Entry & 0xffff;
            else if (Version == 2)
                Token = Entry & 0x7fff;
            else if (Entry & 0x80000000U)
                continue;           /* v3 rate entry (P1), not a token */
            else
                Token = (Entry >> 16) & 0x7fff;
        }
        ++Done;
        CompleteToken(Core, Token, MtkWlanOk);
    }
}

void WlanDataStop(MTK_WLAN_CORE *Core)
{
    for (uint32_t Token = 0; Token < WLAN_TOKENS; ++Token)
        if (Core->Tokens[Token].Busy)
            CompleteToken(Core, Token, MtkWlanRemoved);
    Core->TokensBusy = 0;
    Core->PortOpen = false;
    Core->PairwiseKey = false;
}

/* ---- RX ------------------------------------------------------------------ */

static int8_t RcpiToDbm(uint8_t Rcpi)
{
    if (Rcpi > 220)
        Rcpi = 220;
    return (int8_t)((Rcpi >> 1) - 110);
}

/* Offsets of the optional RX status groups (order 4, 1, 2, 3). */
static bool PayloadOffset(const uint8_t *Packet, uint32_t Bytes, uint32_t *Offset, int8_t *Rssi,
                          uint32_t *Group4)
{
    const uint32_t Groups = (WlanGet32(Packet) >> 25) & 0xf;
    uint32_t At = WLAN_RXD_BYTES;
    *Group4 = 0;
    *Rssi = -100;
    if (Groups & 8) {
        *Group4 = At;
        At += 16;
    }
    if (Groups & 1)
        At += 16;
    if (Groups & 2)
        At += 8;
    if (Groups & 4) {
        if (At + 24 <= Bytes)
            *Rssi = RcpiToDbm(Packet[At + 12]);
        At += 24;
    }
    if (Packet[6] & RX_H_OFFSET)
        At += 2;
    *Offset = At;
    return At <= Bytes;
}

static void Channel(const uint8_t *Packet, MTK_WLAN_CHANNEL *Channel)
{
    uint8_t Number = Packet[5];
    if (Number > 241)
        Number = (uint8_t)(Number - 241);
    Channel->Number = Number;
    Channel->Band = Number <= 14 ? MtkWlanBand2G : MtkWlanBand5G;
}

static void DataFrame(MTK_WLAN_CORE *Core, uint8_t *Packet, uint32_t Bytes)
{
    uint32_t Offset, Group4;
    int8_t Rssi;
    const uint16_t Flags = WlanGet16(Packet + 10);
    if (!PayloadOffset(Packet, Bytes, &Offset, &Rssi, &Group4) || Core->Link != WlanLinkConnected) {
        ++Core->Stats.RxDropped;
        return;
    }
    /* nic_rxd_v1_sanity_check: hardware errors, fragments, null and
     * non-data frames, class errors are not indicated. Only header
     * translated frames (with group 4) carry an 802.3 header. */
    if ((Flags & (RX_FLAG_ERRORS | RX_FLAG_CLASS_ERROR | RX_FLAG_FRAG | RX_FLAG_NULL |
                  RX_FLAG_NON_DATA)) || !(Packet[7 - 1] & RX_H_TRAN) || !Group4 ||
        Bytes - Offset < 14) {
        ++Core->Stats.RxDropped;
        return;
    }
    uint8_t *Frame = Packet + Offset;
    const uint32_t FrameBytes = Bytes - Offset;
    const uint16_t EtherType = (uint16_t)((Frame[12] << 8) | Frame[13]);
    const bool Unprotected = ((Packet[9] >> 4) & 0xf) == 0;
    uint32_t Indicate = 0;
    if (EtherType == ETHERTYPE_EAPOL)
        Indicate |= MTK_WLAN_RX_EAPOL;
    if (Unprotected)
        Indicate |= MTK_WLAN_RX_UNPROTECTED;
    /* Unprotected data after the key install (CFG_WIFI_SW_CIPHER_MISMATCH)
     * and anything but EAPOL before the port opens is dropped. */
    if (!(Indicate & MTK_WLAN_RX_EAPOL) && (!Core->PortOpen || (Core->PairwiseKey && Unprotected))) {
        ++Core->Stats.RxDropped;
        return;
    }
    ++Core->Stats.RxFrames;
    Core->LastRssi = Rssi;
    Core->Events.Receive(Core->Events.Context, Frame, FrameBytes, Indicate);
}

static void ManagementFrame(MTK_WLAN_CORE *Core, uint8_t *Packet, uint32_t Bytes)
{
    uint32_t Offset, Group4;
    int8_t Rssi;
    MTK_WLAN_CHANNEL Where;
    if (!PayloadOffset(Packet, Bytes, &Offset, &Rssi, &Group4) || Bytes - Offset < 24) {
        ++Core->Stats.RxDropped;
        return;
    }
    const uint16_t Flags = WlanGet16(Packet + 10);
    if (Flags & (RX_FLAG_ERRORS & ~0x0004U)) {
        ++Core->Stats.RxDropped;
        return;
    }
    Channel(Packet, &Where);
    WlanMlmeRxManagement(Core, Packet + Offset, Bytes - Offset, &Where, Rssi);
}

/* One received packet from either RX ring, already copied out of DMA. */
void WlanRxPacket(MTK_WLAN_CORE *Core, uint8_t *Packet, uint32_t Bytes)
{
    if (Bytes < 8) {
        ++Core->Stats.RxDropped;
        return;
    }
    const uint32_t Word0 = WlanGet32(Packet);
    const uint32_t Type = Word0 >> 29;
    if (Type == RX_TYPE_MSDU_REPORT) {
        const uint32_t Length = Word0 & 0xffff;
        MsduReport(Core, Packet, Length < Bytes ? Length : Bytes);
        return;
    }
    const uint32_t Length = Word0 & 0xffff;
    if (Bytes < WLAN_RXD_BYTES || Length < WLAN_RXD_BYTES || Length > Bytes) {
        ++Core->Stats.RxDropped;
        return;
    }
    if (Type == RX_TYPE_DATA) {
        DataFrame(Core, Packet, Length);
    } else if (Type == RX_TYPE_SW) {
        const uint16_t Sw = (uint16_t)((Word0 >> 16) & RX_SW_MASK);
        if (Sw == RX_SW_EVENT) {
            WlanEventPacket(Core, Packet, Length);
        } else if (Sw == RX_SW_FRAME) {
            /* Offloaded (EAPOL/ARP) or translated frames take the data path. */
            if ((WlanGet32(Packet + 12) & 0x3000) || (Packet[6] & RX_H_TRAN))
                DataFrame(Core, Packet, Length);
            else
                ManagementFrame(Core, Packet, Length);
        } else {
            ++Core->Stats.RxDropped;
        }
    } else {
        ++Core->Stats.RxDropped;
    }
}

/* Drains one RX ring; returns a device error for a broken ring. */
static MTK_WLAN_STATUS DrainRx(MTK_WLAN_CORE *Core, WLAN_RING *Ring, uint32_t Budget)
{
    while (Budget--) {
        uint32_t Buffer = 0, Bytes = 0;
        const MTK_WLAN_STATUS Status = WlanRxTake(Core, Ring, &Buffer, &Bytes);
        if (Status == MtkWlanPending)
            return MtkWlanOk;
        if (Status != MtkWlanOk)
            return Status;
        if (Bytes)
            WlanDmaRead(Core, Buffer, Core->RxStage, Bytes);
        WlanRxRelease(Core, Ring);
        if (Bytes)
            WlanRxPacket(Core, Core->RxStage, Bytes);
        if (!Core->Touched || Core->Faulted)
            return MtkWlanOk;
    }
    return MtkWlanOk;
}

MTK_WLAN_STATUS WlanServiceRings(MTK_WLAN_CORE *Core)
{
    static const unsigned TxRings[] = {WlanRingTxCmd, WlanRingTxData, WlanRingTxFwdl};
    MTK_WLAN_STATUS Status = DrainRx(Core, &Core->Rings[WlanRingRxEvent], WLAN_RX_EVENT_COUNT * 2);
    if (Status == MtkWlanOk && !Core->Faulted)
        Status = DrainRx(Core, &Core->Rings[WlanRingRxData], WLAN_RX_DATA_COUNT);
    if (Status == MtkWlanOk && !Core->Faulted)
        WlanScanDrain(Core);
    for (unsigned Index = 0; Status == MtkWlanOk && Index < sizeof(TxRings) / sizeof(TxRings[0]); ++Index)
        Status = WlanTxReclaim(Core, &Core->Rings[TxRings[Index]]);
    return Status;
}
