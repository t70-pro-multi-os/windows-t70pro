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
 * port, queue 0 (TC4 in arTcResourceControl), fixed lowest rate, driver
 * sequence number.
 * RX (nic_rxd_v1_fill_rfb, nicRxProcessPacketType): data arrives header
 * translated (802.3) with RX status group 4, fragments but the first as
 * 802.11 frames; management frames arrive as SW-defined frames; events and
 * MSDU reports are dispatched by packet type.
 */
#include "WlanInternal.h"

#define TXD_BYTES               32U
#define TXD_HEADROOM            64U       /* TXD + CONNAC append */
#define TXD_ETHER_OFFSET        8U        /* (12 + 4-byte PSE header) / 2 */
#define TXD_QUEUE_SHIFT         2U        /* TX_DESC_QUEUE_INDEX_OFFSET */
#define TXD_TID_SHIFT           5U        /* TX_DESC_TID_OFFSET */
#define NON_QOS_SEQUENCE        8U
#define TXD_PORT_MCU            0x80U
#define TXD_LONG                0x80U
#define TXD_HF_802_11           (2U << 5)
#define TXD_ETHERNET_II         0x10U
#define TXD_PKT_FT_CMD          2U
#define TXD_FORCE_RTS           0x02U
#define TXD_BA_DISABLE          0x20U
#define TXD_FIXED_RATE          0x80U
#define TXD_RETRY_30            0xf000U
#define TXD_PROTECTED           0x0002U
#define TXD_FORCE_TX            0x0010U   /* software field: MSDU_CONTROL_FLAG_FORCE_TX */
#define TXD_SN_VALID            0x8000U
#define TXD_STATUS_TO_MCU       0x02U
#define TXD_MGMT_LIFETIME       0x3dU     /* 2000 ms in 32-TU units */
#define MSDU_ID_VALID           0x8000U
#define TXD_LEN_LAST            0x8000U

#define RX_TYPE_DATA            2U
#define RX_TYPE_MSDU_REPORT     6U
#define RX_TYPE_SW              7U
#define RX_SW_MASK              0xe00fU
#define RX_SW_EVENT             0xe000U
#define RX_SW_FRAME             0xe001U
#define RX_GROUP                0x04U     /* DW1 bit 2: broadcast or multicast */
#define RX_H_TRAN               0x80U     /* DW1 bit 23 */
#define RX_H_OFFSET             0x40U     /* DW1 bit 22: 2 bytes of padding */
#define RX_H_LENGTH             0x3fU     /* DW1 bits 16-21 */
#define RX_SECURITY_CCMP        4U        /* CIPHER_SUITE_CCMP */
#define RX_FLAG_ERRORS          0x03faU   /* RXS_DW2_RX_nERR_BITMAP */
#define RX_FLAG_CLASS_ERROR     0x0001U
#define RX_FLAG_MISMATCH        0x0004U   /* cipher mismatch */
#define RX_FLAG_ICV_ERROR       0x0010U
#define RX_FLAG_FRAG            0x0800U
#define RX_FLAG_NULL            0x1000U
#define RX_FLAG_NON_DATA        0x2000U
#define FC_MORE_FRAGMENTS       0x0400U
#define FC_RETRY                0x0800U
#define FC_PROTECTED            0x4000U
#define ETHERTYPE_EAPOL         0x888eU
#define RECEIVE_LIFETIME_US     (4096U * UINT64_C(1024)) /* DOT11_RECEIVE_LIFETIME_TU_DEFAULT */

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

MTK_WLAN_STATUS WlanTxManagement(MTK_WLAN_CORE *Core, uint8_t *Frame, uint32_t Bytes, unsigned Options)
{
    uint8_t *Stage = Core->TxStage;
    if (Bytes < 24 || TXD_BYTES + Bytes > WLAN_CMD_BYTES)
        return MtkWlanInvalid;
    const uint16_t Sequence = Core->TxSeq;
    Core->TxSeq = (uint16_t)((Core->TxSeq + 1) & 0xfff);
    WlanPut16(Frame + 22, (uint16_t)(Sequence << 4));
    if (Options & WLAN_TX_PROTECT)
        Frame[1] |= 0x40;
    memset(Stage, 0, TXD_BYTES);
    WlanPut16(Stage, (uint16_t)(TXD_BYTES + Bytes));
    Stage[2] = (4 + 24) >> 1;
    Stage[3] = TXD_PORT_MCU;
    Stage[4] = Core->WlanIdx;
    Stage[5] = TXD_LONG | TXD_HF_802_11 | (24 >> 1);
    Stage[7] = (uint8_t)((Core->OwnMacIdx << 2) | TXD_PKT_FT_CMD);
    Stage[8] = (uint8_t)((((Frame[0] >> 2) & 3) << 4) | (Frame[0] >> 4));
    Stage[9] = (Options & WLAN_TX_RTS) ? TXD_FORCE_RTS : 0;
    Stage[10] = TXD_MGMT_LIFETIME;
    Stage[11] = TXD_FIXED_RATE;
    WlanPut16(Stage + 12, (uint16_t)(TXD_RETRY_30 | ((Options & WLAN_TX_PROTECT) ? TXD_PROTECTED : 0) |
                                     ((Options & WLAN_TX_FORCE) ? TXD_FORCE_TX : 0)));
    WlanPut16(Stage + 14, (uint16_t)(TXD_SN_VALID | Sequence));
    if (Options & WLAN_TX_STATUS) {
        Stage[20] = WLAN_PACKET_ID;
        Stage[21] = TXD_STATUS_TO_MCU;
    }
    WlanPut16(Stage + 26, Core->BasicRate);   /* fixed rate from the TXD, SPE index 0 */
    memcpy(Stage + TXD_BYTES, Frame, Bytes);
    return WlanTxPostCopy(Core, &Core->Rings[WlanRingTxCmd], Stage, TXD_BYTES + Bytes);
}

/* ---- Data TX ------------------------------------------------------------ */

static uint32_t TokenOffset(const MTK_WLAN_CORE *Core, uint32_t Token)
{
    return Core->TokenOffset + Token * WLAN_TOKEN_BYTES;
}

/* qmUpdateStaRec: protected frames go once the firmware reported the pairwise
 * key. qmDequeueTxPacketsFromPerStaQueues: an absent BSS takes no more than
 * its quota. */
uint32_t MtkWlanTransmitSlots(const MTK_WLAN_CORE *Core)
{
    if (!Core || !Core->Started || Core->Faulted || Core->Link != WlanLinkConnected ||
        (Core->KeyWait && Core->PairwiseKey && !Core->TxKeyReady))
        return 0;
    uint32_t Slots = WlanTxFree(&Core->Rings[WlanRingTxData]);
    if (WLAN_TOKENS - Core->TokensBusy < Slots)
        Slots = WLAN_TOKENS - Core->TokensBusy;
    return Core->Absent && Core->FreeQuota < Slots ? Core->FreeQuota : Slots;
}

/* EAPOL-Key frames of the pairwise handshake, and every non-key EAPOL
 * frame, leave unprotected unless the AP itself encrypts its EAPOL frames,
 * as it does to renew the pairwise key (gl_kal.c ENUM_PKT_NON_PROTECTED_1X,
 * fgIsEapEncrypt). */
static bool EapolUnprotected(const uint8_t *Frame, uint32_t Bytes)
{
    if (Bytes < 14 + 4 || Frame[15] != 3)   /* EAPOL packet type 3: Key */
        return true;
    if (Bytes < 14 + 4 + 3)
        return true;
    return (Frame[20] & 0x08) != 0;         /* key type: pairwise */
}

/* aucTid2ACI and aucACI2TxQIdx from gen4m que_mgt.c. */
static const uint8_t TidToAc[] = {0, 1, 1, 0, 2, 2, 3, 3};
static const uint8_t AcToQueue[] = {1, 0, 2, 3};

static uint8_t AdmittedTid(const MTK_WLAN_CORE *Core, uint8_t Tid)
{
    /* The station does not create admitted traffic streams. Use the next
     * lower access category without admission control. */
    static const uint8_t LowerTid[] = {1, NON_QOS_SEQUENCE, 0, 4};
    while (Tid < NON_QOS_SEQUENCE && (Core->Phy.Edca[TidToAc[Tid]][0] & 0x10U))
        Tid = LowerTid[TidToAc[Tid]];
    return Tid;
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
    const uint8_t Tid = Core->Phy.Qos && !Eapol ?
        AdmittedTid(Core, (uint8_t)((Flags & MTK_WLAN_TID_MASK) >> MTK_WLAN_TID_SHIFT)) : 0;
    if (Tid == NON_QOS_SEQUENCE)
        return MtkWlanUnsupported;
    if (!Core->PortOpen && !(Flags & MTK_WLAN_TX_EXEMPT))
        return MtkWlanNotReady;
    /* Protection: keys installed, unless this is an exempt or a handshake
     * EAPOL frame (nic_txd_v1_compose / secIsProtectedFrame). */
    bool Protect = Core->PairwiseKey;
    if (Eapol && !Core->EapolProtected && EapolUnprotected(Frame, Bytes))
        Protect = false;
    if ((Flags & MTK_WLAN_TX_EXEMPT) && !Eapol)
        Protect = false;
    Core->KeyWait = Protect && !Core->TxKeyReady;
    if (Core->KeyWait || (Core->Absent && !Core->FreeQuota))
        return MtkWlanBusy;
    WLAN_RING *Ring = &Core->Rings[WlanRingTxData];
    if (WlanTxFree(Ring) == 0) {
        const MTK_WLAN_STATUS Status = WlanTxReclaim(Core, Ring);
        if (Status != MtkWlanOk) {
            WlanFault(Core, Status, MtkWlanStageRunning, Ring->Register);
            return Status;
        }
    }
    if (Core->TokensBusy >= WLAN_TOKENS || WlanTxFree(Ring) == 0)
        return MtkWlanBusy;
    /* Token remains on the free-index stack until the descriptor post below
     * succeeds. Returned reports can then push any index back out of order. */
    const uint32_t Token = Core->TokenStack[WLAN_TOKENS - 1U - Core->TokensBusy];
    if (Token >= WLAN_TOKENS || Core->Tokens[Token].Busy) {
        WlanFault(Core, MtkWlanDeviceError, MtkWlanStageRunning, Token);
        return MtkWlanDeviceError;
    }

    const uint32_t Buffer = TokenOffset(Core, Token);
    const uint64_t PayloadBus = WlanBus(Core, Buffer + TXD_HEADROOM);
    memset(Head, 0, sizeof(Head));
    WlanPut16(Head, (uint16_t)(TXD_BYTES + Bytes));
    Head[2] = TXD_ETHER_OFFSET;
    Head[3] = (uint8_t)(AcToQueue[TidToAc[Tid]] << TXD_QUEUE_SHIFT);
    Head[4] = Core->WlanIdx;
    Head[5] = (uint8_t)(TXD_LONG | (EtherType >= 0x600 ? TXD_ETHERNET_II : 0));
    Head[6] = (uint8_t)(Tid << TXD_TID_SHIFT);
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
    if (Core->Absent)
        --Core->FreeQuota;
    return MtkWlanOk;
}

static void CompleteToken(MTK_WLAN_CORE *Core, uint32_t Token, MTK_WLAN_STATUS Status)
{
    if (Token >= WLAN_TOKENS || !Core->Tokens[Token].Busy || !Core->TokensBusy ||
        Core->TokensBusy > WLAN_TOKENS) {
        ++Core->Stats.RxDropped;
        return;
    }
    Core->Tokens[Token].Busy = false;
    Core->TokenStack[WLAN_TOKENS - Core->TokensBusy] = (uint8_t)Token;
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

/* halUninitMsduTokenInfo: only the stop takes the tokens back. The frames of
 * a lost link stay with the firmware until it reports them. */
void WlanDataStop(MTK_WLAN_CORE *Core)
{
    WlanRxBaReset(Core);
    for (uint32_t Token = 0; Token < WLAN_TOKENS; ++Token)
        if (Core->Tokens[Token].Busy)
            CompleteToken(Core, Token, MtkWlanRemoved);
}

/* ---- RX ------------------------------------------------------------------ */

static int8_t RcpiToDbm(uint8_t Rcpi)
{
    if (Rcpi > 220)
        Rcpi = 220;
    return (int8_t)((Rcpi >> 1) - 110);
}

/* RX status groups in front of the frame, in the order 4, 1, 2, 3. */
typedef struct {
    const uint8_t *Header;      /* group 4: frame control, TA, sequence control */
    const uint8_t *Number;      /* group 1: packet number, lowest byte first */
    uint32_t Offset;            /* of the frame */
    int8_t Rssi;
} RX_STATUS;

static bool ReadStatus(const uint8_t *Packet, uint32_t Bytes, RX_STATUS *Rx)
{
    const uint32_t Groups = (WlanGet32(Packet) >> 25) & 0xf;
    uint32_t At = WLAN_RXD_BYTES;
    *Rx = (RX_STATUS){.Rssi = -100};
    if (Groups & 8) {
        Rx->Header = Packet + At;
        At += 16;
    }
    if (Groups & 1) {
        Rx->Number = Packet + At;
        At += 16;
    }
    if (Groups & 2)
        At += 8;
    if (Groups & 4) {
        if (At + 24 <= Bytes)
            Rx->Rssi = RcpiToDbm(Packet[At + 12]);
        At += 24;
    }
    if (Packet[6] & RX_H_OFFSET)
        At += 2;
    Rx->Offset = At;
    return At <= Bytes;
}

static uint64_t PacketNumber(const uint8_t *Number)
{
    return WlanGet32(Number) | (uint64_t)WlanGet16(Number + 4) << 32;
}

static void Channel(const uint8_t *Packet, MTK_WLAN_CHANNEL *Channel)
{
    uint8_t Number = Packet[5];
    if (Number > 241)
        Number = (uint8_t)(Number - 241);
    Channel->Number = Number;
    Channel->Band = Number <= 14 ? MtkWlanBand2G : MtkWlanBand5G;
}

/* nicRxIsDuplicateFrame: a retry matches within its sequence space. */
static bool Duplicate(MTK_WLAN_CORE *Core, uint16_t Control, uint16_t Sequence, uint8_t Tid)
{
    const bool Same = (Control & FC_RETRY) && Sequence == Core->RxSequence[Tid];
    Core->RxSequence[Tid] = Sequence;
    return Same;
}

/* nicRxDefragMPDU for one MSDU at a time: consecutive fragment and packet
 * numbers under one security mode. Only the first fragment is header
 * translated (mainline mt7615/mac.c, mt7615_mac_fill_rx); of the others the
 * payload is appended. True when Fragment holds the whole MSDU. */
static bool Reassemble(MTK_WLAN_CORE *Core, const uint8_t *Packet, const RX_STATUS *Rx,
                       uint32_t Bytes, uint16_t Control, uint16_t Sequence, uint8_t Tid)
{
    const bool First = (Sequence & 0xfU) == 0;
    const uint32_t Held = First ? 0 : Core->FragmentBytes;
    const uint32_t Skip = Rx->Offset + (First ? 0 : Packet[6] & RX_H_LENGTH);
    const uint64_t Number = Rx->Number ? PacketNumber(Rx->Number) : 0, Now = WlanNow(Core);
    const uint8_t Security = Packet[9] >> 4;
    Core->FragmentBytes = 0;
    if (First ? !(Packet[6] & RX_H_TRAN) :
        !Held || Sequence != Core->FragmentSequence || Security != Core->FragmentSecurity ||
        Tid != Core->FragmentTid || Number != Core->FragmentPn || Now >= Core->FragmentDeadlineUs)
        return false;
    if (Skip > Bytes || Bytes - Skip > sizeof(Core->Fragment) - Held)
        return false;
    memcpy(Core->Fragment + Held, Packet + Skip, Bytes - Skip);
    Core->FragmentBytes = Held + Bytes - Skip;
    Core->FragmentSequence = (uint16_t)(Sequence + 1);
    Core->FragmentSecurity = Security;
    Core->FragmentTid = Tid;
    Core->FragmentPn = Rx->Number ? Number + 1 : 0;
    if (First)
        Core->FragmentDeadlineUs = Now + RECEIVE_LIFETIME_US;
    return !(Control & FC_MORE_FRAGMENTS);
}

/* qmHandleRxReplay, for each group key on its own. */
static bool Replayed(MTK_WLAN_CORE *Core, uint8_t Key, uint64_t Number)
{
    if (Number < Core->GroupPn[Key])
        return true;
    Core->GroupPn[Key] = Number + 1;
    return false;
}

static WLAN_RX_BA_SLOT *RxBaSlot(WLAN_RX_BA *Ba, uint16_t Sequence)
{
    return &Ba->Slots[Sequence & (WLAN_RX_BA_WINDOW_MAX - 1U)];
}

/* Called with the core serialized. Packet bytes are inaccessible after each
 * validity bit is cleared, so a teardown never wipes hundreds of KiB under
 * the core lock. Reused slots are fully overwritten before becoming valid. */
static void RxBaClear(WLAN_RX_BA *Ba)
{
    Ba->Active = Ba->Closing = false;
    Ba->Count = 0;
    Ba->Start = Ba->Window = 0;
    Ba->GapDeadlineUs = 0;
    for (unsigned Index = 0; Index < WLAN_RX_BA_WINDOW_MAX; ++Index)
        Ba->Slots[Index].Valid = false;
}

static void RxBaDeliver(MTK_WLAN_CORE *Core, uint8_t Tid, WLAN_RX_BA_SLOT *Slot)
{
    const bool Eapol = (Slot->Flags & MTK_WLAN_RX_EAPOL) != 0;
    if (Core->Link != WlanLinkConnected ||
        (!Eapol && (!Core->PortOpen ||
                    (Core->PairwiseKey && (Slot->Flags & MTK_WLAN_RX_UNPROTECTED))))) {
        ++Core->Stats.RxDropped;
        return;
    }
    if (Slot->Flags & MTK_WLAN_RX_EAPOL)
        Core->EapolProtected = Slot->EapolProtected;
    Core->RxSequence[Tid] = (uint16_t)(Slot->Sequence << 4);
    ++Core->Stats.RxFrames;
    Core->LastRssi = Slot->RssiDbm;
    Core->LastRxUs = WlanNow(Core);
    Core->Events.Receive(Core->Events.Context, Slot->Frame, Slot->Bytes, Slot->Flags);
}

static unsigned RxBaNext(const WLAN_RX_BA *Ba)
{
    if (!Ba->Count)
        return WLAN_RX_BA_WINDOW_MAX;
    unsigned Next = WLAN_RX_BA_WINDOW_MAX;
    for (unsigned Index = 0; Index < Ba->Window; ++Index) {
        const uint16_t Sequence = (uint16_t)((Ba->Start + Index) & 0x0fffU);
        const WLAN_RX_BA_SLOT *Slot = &Ba->Slots[Sequence & (WLAN_RX_BA_WINDOW_MAX - 1U)];
        if (Slot->Valid && Slot->Sequence == Sequence) {
            Next = Index;
            break;
        }
    }
    return Next;
}

/* Drain consecutive MPDUs in receive order. A missing sequence starts the
 * stock 200 ms reorder timer. DELBA and timer expiry move to the next held
 * sequence and release from there. A full upper RX ring keeps the slot owned. */
static void RxBaDrainTid(MTK_WLAN_CORE *Core, uint8_t Tid, uint64_t NowUs)
{
    WLAN_RX_BA *Ba = &Core->RxBa[Tid];
    if (!Ba->Active)
        return;
    for (;;) {
        WLAN_RX_BA_SLOT *Slot = RxBaSlot(Ba, Ba->Start);
        if (Slot->Valid && Slot->Sequence == Ba->Start) {
            if (Core->Events.ReceiveFull(Core->Events.Context)) {
                Core->RxHeld = true;
                return;
            }
            RxBaDeliver(Core, Tid, Slot);
            Slot->Valid = false;
            --Ba->Count;
            Ba->Start = (uint16_t)((Ba->Start + 1U) & 0x0fffU);
            Ba->GapDeadlineUs = 0;
            continue;
        }

        const unsigned Next = RxBaNext(Ba);
        if (Next == WLAN_RX_BA_WINDOW_MAX) {
            Ba->GapDeadlineUs = 0;
            if (Ba->Closing)
                RxBaClear(Ba);
            return;
        }
        if (Ba->Closing || (Ba->GapDeadlineUs && NowUs >= Ba->GapDeadlineUs)) {
            Ba->Start = (uint16_t)((Ba->Start + Next) & 0x0fffU);
            Ba->GapDeadlineUs = 0;
            continue;
        }
        if (!Ba->GapDeadlineUs)
            Ba->GapDeadlineUs = NowUs + WLAN_RX_BA_MISS_TIMEOUT_US;
        return;
    }
}

void WlanRxBaReset(MTK_WLAN_CORE *Core)
{
    if (!Core)
        return;
    for (unsigned Tid = 0; Tid < WLAN_RX_BA_TIDS; ++Tid)
        RxBaClear(&Core->RxBa[Tid]);
}

void WlanRxBaAdd(MTK_WLAN_CORE *Core, uint8_t Tid, uint16_t StartSequence, uint16_t WindowSize)
{
    if (!Core || Tid >= WLAN_RX_BA_TIDS)
        return;
    WLAN_RX_BA *Ba = &Core->RxBa[Tid];
    RxBaClear(Ba);
    Ba->Window = WindowSize ? (WindowSize > WLAN_RX_BA_WINDOW_MAX ? WLAN_RX_BA_WINDOW_MAX : WindowSize) :
                              WLAN_RX_BA_WINDOW_MAX;
    Ba->Start = StartSequence & 0x0fffU;
    Ba->Active = true;
    Core->RxSequence[Tid] = 0xffffU;
}

void WlanRxBaDelete(MTK_WLAN_CORE *Core, uint8_t Tid)
{
    if (!Core || Tid >= WLAN_RX_BA_TIDS || !Core->RxBa[Tid].Active)
        return;
    Core->RxBa[Tid].Closing = true;
    Core->RxBa[Tid].GapDeadlineUs = 0;
    RxBaDrainTid(Core, Tid, WlanNow(Core));
}

void WlanRxBaDrain(MTK_WLAN_CORE *Core, uint64_t NowUs)
{
    if (!Core)
        return;
    for (uint8_t Tid = 0; Tid < WLAN_RX_BA_TIDS; ++Tid)
        RxBaDrainTid(Core, Tid, NowUs);
}

bool WlanRxBaQueue(MTK_WLAN_CORE *Core, uint8_t Tid, uint16_t Sequence,
                   const uint8_t *Frame, uint16_t Bytes, uint32_t Flags,
                   bool EapolProtected, int8_t RssiDbm, uint64_t NowUs)
{
    if (!Core || Tid >= WLAN_RX_BA_TIDS || !Core->RxBa[Tid].Active || Core->RxBa[Tid].Closing)
        return false;
    WLAN_RX_BA *Ba = &Core->RxBa[Tid];
    Sequence &= 0x0fffU;
    if (!Frame || !Bytes || Bytes > MTK_WLAN_MAX_ETH_FRAME) {
        ++Core->Stats.RxDropped;
        return true;
    }

    unsigned Distance = (Sequence - Ba->Start) & 0x0fffU;
    if (Distance >= 0x0800U) {
        /* The sequence is behind the receive window, including a duplicate. */
        ++Core->Stats.RxDropped;
        return true;
    }
    if (Distance >= Ba->Window)
        Ba->GapDeadlineUs = 0;
    /* Advance through buffered MPDUs only. A large sequence jump can skip
     * the empty part of the window directly (gen4m's fall-ahead handling). */
    while (Distance >= Ba->Window && Ba->Count) {
        WLAN_RX_BA_SLOT *Head = RxBaSlot(Ba, Ba->Start);
        if (Head->Valid && Head->Sequence == Ba->Start) {
            if (Core->Events.ReceiveFull(Core->Events.Context)) {
                Core->RxHeld = true;
                ++Core->Stats.RxDropped;
                return true;
            }
            RxBaDeliver(Core, Tid, Head);
            Head->Valid = false;
            --Ba->Count;
        }
        Ba->Start = (uint16_t)((Ba->Start + 1U) & 0x0fffU);
        --Distance;
    }
    if (Distance >= Ba->Window)
        Ba->Start = (uint16_t)((Sequence + 1U - Ba->Window) & 0x0fffU);

    WLAN_RX_BA_SLOT *Slot = RxBaSlot(Ba, Sequence);
    if (Slot->Valid) {
        ++Core->Stats.RxDropped;
        return true;
    }
    Slot->Sequence = Sequence;
    Slot->Bytes = Bytes;
    Slot->Flags = Flags;
    Slot->EapolProtected = EapolProtected;
    Slot->RssiDbm = RssiDbm;
    memcpy(Slot->Frame, Frame, Bytes);
    Slot->Valid = true;
    ++Ba->Count;
    RxBaDrainTid(Core, Tid, NowUs);
    return true;
}

/* False for a dropped frame. */
static bool DataFrame(MTK_WLAN_CORE *Core, uint8_t *Packet, uint32_t Bytes)
{
    RX_STATUS Rx;
    const uint16_t Flags = WlanGet16(Packet + 10);
    const uint8_t Security = Packet[9] >> 4;
    const bool Group = (Packet[4] & RX_GROUP) != 0, Translated = (Packet[6] & RX_H_TRAN) != 0;
    const bool Unprotected = !Security || (Flags & RX_FLAG_MISMATCH);
    /* nic_rxd_v1_sanity_check, secCheckClassError: no frames with hardware or
     * class errors, null or non-data frames, group fragments. */
    if (Core->Link != WlanLinkConnected || !ReadStatus(Packet, Bytes, &Rx) ||
        (Flags & (RX_FLAG_ERRORS | RX_FLAG_CLASS_ERROR | RX_FLAG_NULL | RX_FLAG_NON_DATA)) ||
        (Group ? (Flags & RX_FLAG_FRAG) != 0 : Translated && !Rx.Header) ||
        Bytes - Rx.Offset < (Translated ? 14U : 24U))
        return false;
    uint8_t *Frame = Packet + Rx.Offset;
    uint32_t FrameBytes = Bytes - Rx.Offset;
    const uint16_t Control = !Translated ? WlanGet16(Frame) :
                             Rx.Header ? WlanGet16(Rx.Header) : 0;
    const uint8_t RxTid = Packet[9] & 15U;
    const uint8_t Tid = (Control & 0x0080U) && RxTid < 8 ? RxTid : NON_QOS_SEQUENCE;
    const bool BaActive = Tid < WLAN_RX_BA_TIDS && Core->RxBa[Tid].Active && !Group;
    if (BaActive && (Flags & RX_FLAG_FRAG)) {
        /* Fragmentation and block acknowledgement share no TX/RX reorder
         * sequence policy in 802.11n. Never deliver a fragment around BA. */
        ++Core->Stats.RxDropped;
        return true;
    }
    const bool UseReorder = BaActive && !Core->RxBa[Tid].Closing;
    uint16_t Sequence = 0;
    if (!Group) {
        Sequence = WlanGet16(Translated ? Rx.Header + 8 : Frame + 22);
        if (!UseReorder && Duplicate(Core, Control, Sequence, Tid))
            return false;
    }
    if (Flags & RX_FLAG_FRAG) {
        if (!Reassemble(Core, Packet, &Rx, Bytes, Control, Sequence, Tid))
            return Core->FragmentBytes != 0;
        Frame = Core->Fragment;
        FrameBytes = Core->FragmentBytes;
        Core->FragmentBytes = 0;
    } else if (!Translated) {
        return false;
    }
    uint32_t Indicate = Unprotected ? MTK_WLAN_RX_UNPROTECTED : 0;
    if (Tid < NON_QOS_SEQUENCE)
        Indicate |= MTK_WLAN_RX_QOS | ((uint32_t)Tid << MTK_WLAN_TID_SHIFT);
    if (((Frame[12] << 8) | Frame[13]) == ETHERTYPE_EAPOL) {
        Indicate |= MTK_WLAN_RX_EAPOL;
    } else if (!Core->PortOpen || (Core->PairwiseKey && Unprotected)) {
        /* Nothing but EAPOL before the port opens, and no unprotected data
         * after the key install (CFG_WIFI_SW_CIPHER_MISMATCH). */
        return false;
    }
    const bool EapolProtected = (Control & FC_PROTECTED) != 0;
    if (UseReorder) {
        if (FrameBytes > MTK_WLAN_MAX_ETH_FRAME) {
            ++Core->Stats.RxDropped;
            return true;
        }
        return WlanRxBaQueue(Core, Tid, Sequence >> 4, Frame, (uint16_t)FrameBytes, Indicate,
                             EapolProtected, Rx.Rssi, WlanNow(Core));
    }
    if (Group && Security == RX_SECURITY_CCMP && Rx.Number &&
        Replayed(Core, Packet[4] >> 6, PacketNumber(Rx.Number)))
        return false;
    if (Indicate & MTK_WLAN_RX_EAPOL)
        Core->EapolProtected = EapolProtected;   /* secCheckRxEapolPacketEncryption */
    ++Core->Stats.RxFrames;
    Core->LastRssi = Rx.Rssi;
    Core->LastRxUs = WlanNow(Core);
    Core->Events.Receive(Core->Events.Context, Frame, FrameBytes, Indicate);
    return true;
}

static bool ManagementFrame(MTK_WLAN_CORE *Core, const uint8_t *Packet, uint32_t Bytes)
{
    RX_STATUS Rx;
    MTK_WLAN_CHANNEL Where;
    const uint16_t Flags = WlanGet16(Packet + 10);
    /* nicRxProcessMgmtPacket drops a frame for an ICV error only. */
    if (!ReadStatus(Packet, Bytes, &Rx) || Bytes - Rx.Offset < 24 || (Flags & RX_FLAG_ICV_ERROR))
        return false;
    Channel(Packet, &Where);
    WlanMlmeRxManagement(Core, Packet + Rx.Offset, Bytes - Rx.Offset, &Where, Rx.Rssi,
                         (Flags & RX_FLAG_MISMATCH) != 0);
    return true;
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
    const uint32_t Sw = Type == RX_TYPE_SW ? (Word0 >> 16) & RX_SW_MASK : 0;
    bool Taken = false;
    if (Sw == RX_SW_EVENT) {
        WlanEventPacket(Core, Packet, Length);
        return;
    }
    /* Offloaded (EAPOL/ARP) or translated software frames take the data path. */
    if (Type == RX_TYPE_DATA ||
        (Sw == RX_SW_FRAME && ((WlanGet32(Packet + 12) & 0x3000) || (Packet[6] & RX_H_TRAN))))
        Taken = DataFrame(Core, Packet, Length);
    else if (Sw == RX_SW_FRAME)
        Taken = ManagementFrame(Core, Packet, Length);
    if (!Taken)
        ++Core->Stats.RxDropped;
}

/* Drains one RX ring; returns a device error for a broken ring. */
static MTK_WLAN_STATUS DrainRx(MTK_WLAN_CORE *Core, WLAN_RING *Ring, uint32_t Budget)
{
    while (Budget--) {
        uint32_t Buffer = 0, Bytes = 0;
        if (Ring == &Core->Rings[WlanRingRxData]) {
            Core->RxHeld = Core->Events.ReceiveFull(Core->Events.Context);
            if (Core->RxHeld)
                return MtkWlanOk;
        }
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
        WlanRxBaDrain(Core, WlanNow(Core));
    if (Status == MtkWlanOk && !Core->Faulted)
        Status = DrainRx(Core, &Core->Rings[WlanRingRxData], WLAN_RX_DATA_COUNT);
    if (Status == MtkWlanOk && !Core->Faulted)
        WlanRxBaDrain(Core, WlanNow(Core));
    if (Status == MtkWlanOk && !Core->Faulted)
        WlanScanDrain(Core);
    for (unsigned Index = 0; Status == MtkWlanOk && Index < sizeof(TxRings) / sizeof(TxRings[0]); ++Index)
        Status = WlanTxReclaim(Core, &Core->Rings[TxRings[Index]]);
    return Status;
}
