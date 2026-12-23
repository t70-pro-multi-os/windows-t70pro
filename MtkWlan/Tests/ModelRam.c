/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "ModelFirmware.h"
#include <assert.h>
#include <string.h>

enum { RxD = 20, EventHeader = 12, TxD = 32, CommandHeader = 64 };

void ModelRamReset(CONN_MODEL *Model)
{
    static const uint8_t Mac[] = {0x02, 0x18, 0x42, 0x24, 0x07, 0x89};
    static const uint8_t Bssid[] = {0x02, 0x53, 0x36, 0x38, 0x07, 0x89};
    memcpy(Model->Mac, Mac, sizeof(Mac));
    memcpy(Model->ApBssid, Bssid, sizeof(Bssid));
    Model->ApChannel = 6;
    Model->ApWidth = 20;
    Model->ApCapability = 0x421;
}

void ModelQueueEvent(CONN_MODEL *Model, uint8_t Eid, uint8_t Seq, const void *Body, uint32_t Bytes)
{
    uint8_t Frame[MODEL_FRAME_BYTES] = {0};
    const uint32_t Size = RxD + EventHeader + Bytes;
    assert(Size <= sizeof(Frame));
    ModelPut32(Frame, 0xe0000000U | Size);
    ModelPut16(Frame + RxD, (uint16_t)(EventHeader + Bytes));
    ModelPut16(Frame + RxD + 2, 0xe000);
    Frame[RxD + 4] = Eid;
    Frame[RxD + 5] = Seq;
    if (Bytes)
        memcpy(Frame + RxD + EventHeader, Body, Bytes);
    ModelQueueRaw(Model, 1, Frame, Size, 0);
}

static void QueueManagement(CONN_MODEL *Model, const uint8_t *Frame, uint32_t Bytes, uint8_t Channel,
                            int8_t Rssi, uint16_t Flags)
{
    uint8_t Packet[MODEL_FRAME_BYTES] = {0};
    const unsigned Group3 = 24;
    const uint32_t Size = RxD + Group3 + Bytes;
    assert(Size <= sizeof(Packet) && Rssi >= -110 && Rssi <= 0);
    ModelPut32(Packet, 0xe0010000U | (4U << 25) | Size);
    Packet[5] = Channel;
    ModelPut16(Packet + 10, Flags);
    Packet[RxD + 12] = (uint8_t)(2 * (Rssi + 110));
    memcpy(Packet + RxD + Group3, Frame, Bytes);
    ModelQueueRaw(Model, 0, Packet, Size, 0);
}

static void ApFrame(const CONN_MODEL *Model, uint8_t *Frame, uint8_t Type)
{
    Frame[0] = Type;
    memcpy(Frame + 4, Model->Mac, 6);
    memcpy(Frame + 10, Model->ApBssid, 6);
    memcpy(Frame + 16, Model->ApBssid, 6);
}

static uint8_t *Rates(uint8_t *Out, uint8_t Channel)
{
    static const uint8_t Band2G[10] = {1, 8, 0x82, 0x84, 0x8b, 0x96, 12, 18, 24, 36};
    static const uint8_t Band5G[10] = {1, 8, 0x8c, 18, 0x98, 36, 0xb0, 72, 96, 108};
    memcpy(Out, Channel <= 14 ? Band2G : Band5G, 10);
    return Out + 10;
}

static uint8_t *AppendPhyIes(const CONN_MODEL *Model, uint8_t *Ie, uint8_t Channel)
{
    if (Model->ApHt) {
        *Ie++ = 45; *Ie++ = 26;
        memset(Ie, 0, 26);
        ModelPut16(Ie, 0x0002U);      /* HT channel width 20/40 */
        Ie[2] = 3;                    /* AMPDU parameters */
        Ie[3] = 0xff;                 /* MCS 0-7 on the first stream */
        Ie += 26;
        *Ie++ = 61; *Ie++ = 22;
        memset(Ie, 0, 22);
        Ie[0] = Channel;
        Ie[1] = Model->ApWidth >= 40 ? 5 : 0; /* secondary above when width permitted */
        ModelPut16(Ie + 2, 0);
        Ie += 22;
    }
    if (Model->ApVht) {
        *Ie++ = 191; *Ie++ = 12;
        memset(Ie, 0, 12);
        ModelPut16(Ie + 4, 0xfffcU);
        ModelPut16(Ie + 8, 0xfffcU);
        Ie += 12;
        *Ie++ = 192; *Ie++ = 5;
        Ie[0] = Model->ApWidth >= 80 ? 1 : 0;
        Ie[1] = Model->ApWidth >= 80 ? 42 : Channel;
        ModelPut16(Ie + 3, 0xfffcU);
        Ie += 5;
    }
    if (Model->ApWmm) {
        static const uint8_t Wmm[] = {
            221,24,0x00,0x50,0xf2,2,1,1,0x80,0,
            0x03,0x64,0,0, 0x27,0xa4,0,0,
            0x42,0x43,94,0, 0x62,0x32,47,0
        };
        memcpy(Ie, Wmm, sizeof(Wmm));
        Ie += sizeof(Wmm);
    }
    return Ie;
}

void ModelQueueBeacon(CONN_MODEL *Model, const uint8_t Bssid[6], const char *Ssid, uint8_t Channel,
                      bool Rsn, bool Probe)
{
    uint8_t Frame[256] = {0}, *Ie = Frame + 36;
    size_t SsidBytes = strlen(Ssid);
    assert(SsidBytes <= 32);
    ApFrame(Model, Frame, Probe ? 0x50 : 0x80);
    if (!Probe)
        memset(Frame + 4, 0xff, 6);
    memcpy(Frame + 10, Bssid, 6);
    memcpy(Frame + 16, Bssid, 6);
    Frame[24] = 1;
    ModelPut16(Frame + 32, 100);
    ModelPut16(Frame + 34, Model->ApCapability | (Rsn ? 0x10U : 0));
    *Ie++ = 0;
    *Ie++ = (uint8_t)SsidBytes;
    memcpy(Ie, Ssid, SsidBytes);
    Ie = Rates(Ie + SsidBytes, Channel);
    *Ie++ = 3;
    *Ie++ = 1;
    *Ie++ = Channel;
    if (!Probe) {
        static const uint8_t Tim[] = {5, 4, 0, 2, 0, 0};
        memcpy(Ie, Tim, sizeof(Tim));
        Ie += sizeof(Tim);
    }
    *Ie++ = 42;
    *Ie++ = 1;
    *Ie++ = Model->ApErp;
    if (Rsn) {
        static const uint8_t RsnIe[] = {
            48, 20, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 4,
            1, 0, 0, 0x0f, 0xac, 2, 0, 0
        };
        memcpy(Ie, RsnIe, sizeof(RsnIe));
        Ie += sizeof(RsnIe);
    }
    Ie = AppendPhyIes(Model, Ie, Channel);
    QueueManagement(Model, Frame, (uint32_t)(Ie - Frame), Channel, -58, 0);
}

/* The tags both images announce and the core reads. */
static void Capabilities(CONN_MODEL *Model, uint8_t Seq)
{
    uint8_t Body[38] = {0};
    ModelPut16(Body, 2);
    ModelPut32(Body + 4, 8);
    ModelPut32(Body + 8, 12);
    Body[12] = Model->HwHt;
    Body[13] = Model->HwVht;
    Body[14] = 1;                       /* 5 GHz */
    Body[15] = Model->MaxWidth;        /* CAP_PHY_MAX_BW80 */
    Body[16] = 1;                       /* one spatial stream */
    ModelPut32(Body + 24, 7);
    ModelPut32(Body + 28, 6);
    memcpy(Body + 32, Model->Mac, 6);
    ModelQueueEvent(Model, 0xec, Seq, Body, sizeof(Body));
}

static bool Zero(const uint8_t *Bytes, uint32_t Count)
{
    for (uint32_t Index = 0; Index < Count; ++Index)
        if (Bytes[Index])
            return false;
    return true;
}

/* struct CMD_SCAN_REQ_V2 as scnSendScanReqV2 fills it. */
static void CheckScan(CONN_MODEL *Model, const uint8_t *Body)
{
    const uint8_t Count = Body[159], Extended = Body[826];
    assert(Body[1] == 0 && Body[2] <= 1 && Body[5] == 0 && Body[6] == 2 && Body[7] == 1);
    assert(Body[158] == 4 && Count && Count <= 32 && (!Extended || Count == 32) && Extended <= 32);
    for (unsigned Index = 0; Index < Count + (unsigned)Extended; ++Index) {
        const uint8_t *Channel = Index < 32 ? Body + 160 + 2 * Index : Body + 830 + 2 * (Index - 32);
        assert((Channel[0] == 1 && Channel[1] <= 14) || (Channel[0] == 2 && Channel[1] >= 36));
    }
    assert(Body[2] ? Body[3] != 0 : Body[3] == 0);
    assert(ModelGet16(Body + 224) <= 600 && Body[1212] == 1);
    memcpy(Model->ScanBssid, Body + 1112, 6);
    Model->PassiveScans += !Body[2];
    Model->ScanChannels = Count + (uint32_t)Extended;
}

/* struct CMD_SET_DOMAIN_INFO, whose length the firmware asserts:
 * rlmDomainSendPassiveScanInfoCmd, then rlmDomainSendDomainInfoCmd with the
 * default tables of rlm_domain.c. */
static void CheckDomain(CONN_MODEL *Model, const uint8_t *Body, uint32_t Bytes)
{
    static const uint8_t Expected[2][56] = {
        {0, 0, 1, 0, 81, 1, 1, 1, 0, 0, 0, 0, 82, 1, 1, 14, 0, 0, 0, 0, 115, 2, 4, 36, 0, 0, 0, 0,
         118, 2, 4, 52, 4, 0, 0, 0, 121, 2, 4, 100, 12, 0, 0, 0, 125, 2, 4, 149, 0, 0, 0, 0, 1, 0, 0, 0},
        {0, 0, 0, 0, 81, 1, 1, 1, 13, 0, 0, 0, 115, 2, 4, 36, 4, 0, 0, 0, 118, 2, 4, 52, 4, 1, 0, 0,
         121, 2, 4, 100, 12, 1, 0, 0, 125, 2, 4, 149, 8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0},
    };
    assert(Model->DomainCommands < 2 && Bytes == sizeof(Expected[0]));
    uint8_t Actual[sizeof(Expected[0])];
    memcpy(Actual, Expected[Model->DomainCommands], sizeof(Actual));
    Actual[53] = !Model->HwHt || Model->MaxWidth == 0 ? 1 :
                 Model->HwVht && Model->MaxWidth == 2 ? 2 : 0;
    assert(!memcmp(Body, Actual, Bytes));
    ++Model->DomainCommands;
}

/* CMD_802_11_KEY: the WTBL entry follows privacy.c; cfg80211 names no peer
 * when it removes a group key. */
static void CheckKey(const CONN_MODEL *Model, const uint8_t *Body)
{
    const bool Pairwise = Body[2] != 0;
    assert(Body[0] <= 1 && !Body[10]);
    assert(Body[0] || Pairwise ? !memcmp(Body + 4, Model->ApBssid, 6) : Zero(Body + 4, 6));
    if (Pairwise)
        assert(Body[12] == 0 && Body[14] == 5);
    else if (!Body[14] || Body[11] == 6)        /* BIP */
        assert(Body[12] == 3 && !Body[14] && (!Body[0] || Body[11] == 6));
    else
        assert(Body[12] < 4 && (Body[14] == 4 || (Body[14] >= 6 && Body[14] < 10)));
    assert(Zero(Body + 48, 16));                /* aucKeyRsc is never filled */
}

static void QueueSaQuery(CONN_MODEL *Model, uint8_t Action, const uint8_t *Id, uint8_t Control, uint16_t Flags)
{
    uint8_t Frame[28] = {0};
    ApFrame(Model, Frame, 0xd0);
    Frame[1] = Control;
    Frame[24] = 8;
    Frame[25] = Action;
    memcpy(Frame + 26, Id, 2);
    QueueManagement(Model, Frame, sizeof(Frame), Model->ApChannel, -58, Flags);
}

static void TransmitManagement(CONN_MODEL *Model, const uint8_t *Txd, uint32_t Bytes)
{
    const uint8_t *Frame = Txd + TxD;
    const bool Protected = (Frame[1] & 0x40) != 0;
    Bytes -= TxD;
    assert(Bytes >= 24);
    uint8_t Response[512] = {0};
    assert(!memcmp(Frame + 4, Model->ApBssid, 6));
    assert(!memcmp(Frame + 10, Model->Mac, 6));
    /* MCU port, queue 0; a packet ID comes with the TX status for the MCU. */
    assert(Txd[3] == 0x80 && (Txd[21] & 2) == (Txd[20] ? 2 : 0) && ((Txd[12] & 2) != 0) == Protected);
    /* Forced past an absent BSS while joining (auth.c, assoc.c, ais_fsm.c),
     * and with RTS but for SA Query and external authentication. */
    const bool Joining = Frame[0] == 0xb0 || !(Frame[0] & 0xd0), Sae = Frame[0] == 0xb0 && Frame[24] == 3;
    assert(((Txd[12] & 0x10) != 0) == Joining && ((Txd[9] & 2) != 0) == (Frame[0] != 0xd0 && !Sae));
    if (Txd[20] && !Model->HoldTxStatus) {
        const uint8_t Done[16] = {Txd[20]};     /* EVENT_TX_DONE: sent */
        ModelQueueEvent(Model, 0x0f, 0, Done, sizeof(Done));
    }
    switch (Frame[0]) {
    case 0xb0: {
        assert(Bytes >= 30 && Bytes <= sizeof(Model->LastAuth));
        ++Model->AuthFrames;
        Model->LastAuthBytes = Bytes;
        memcpy(Model->LastAuth, Frame, Bytes);
        if (!Model->ApSilent) {
            ApFrame(Model, Response, 0xb0);
            ModelPut16(Response + 24, ModelGet16(Frame + 24));
            uint16_t Transaction = ModelGet16(Frame + 26);
            ModelPut16(Response + 26, ModelGet16(Frame + 24) ? Transaction : Transaction + 1U);
            ModelPut16(Response + 28, Model->AuthStatus);
            QueueManagement(Model, Response, 30, Model->ApChannel, -57, 0);
        }
        break;
    }
    case 0x00:
    case 0x20:
        assert(Bytes <= sizeof(Model->LastAssoc));
        memcpy(Model->LastAssoc, Frame, Bytes);
        Model->LastAssocBytes = Bytes;
        ++Model->AssocFrames;
        if (!Model->ApSilent && Model->AssocStatus != UINT16_MAX) {
            ApFrame(Model, Response, Frame[0] == 0x20 ? 0x30 : 0x10);
            ModelPut16(Response + 24, 0x421);
            ModelPut16(Response + 26, Model->AssocStatus);
            ModelPut16(Response + 28, 0xc002);
            Model->Associated = !Model->AssocStatus;
            uint8_t *Ie = Rates(Response + 30, Model->ApChannel);
            Ie = AppendPhyIes(Model, Ie, Model->ApChannel);
            QueueManagement(Model, Response, (uint32_t)(Ie - Response), Model->ApChannel, -59, 0);
        }
        break;
    case 0xc0:
        assert(Bytes >= 26);
        ++Model->DeauthFrames;
        Model->LastDeauthReason = ModelGet16(Frame + 24);
        Model->LastDeauthProtected = Protected;
        break;
    case 0xd0:
        assert(Bytes == 28 && Protected && Frame[24] == 8 && Frame[25] <= 1);
        Model->LastSaId = ModelGet16(Frame + 26);
        if (Frame[25]) {
            ++Model->SaResponses;
            break;
        }
        ++Model->SaQueries;
        if (!Model->ApDeaf)
            QueueSaQuery(Model, 1, Frame + 26, 0x40, 0);
        break;
    default:
        assert(!"unexpected management frame");
    }
}

void ModelRamCommand(CONN_MODEL *Model, const uint8_t *Frame, uint32_t Bytes)
{
    const uint32_t Wire = ModelGet16(Frame);
    assert(Wire >= TxD + 24 && ((Wire + 3U) & ~3U) == Bytes);
    Bytes = Wire;
    if (Bytes < CommandHeader || Frame[5] != 0xa0 || Frame[37] != 0xa0) {
        TransmitManagement(Model, Frame, Bytes);
        return;
    }
    const uint8_t Cid = Frame[36], Seq = Frame[39];
    const uint8_t *Body = Frame + CommandHeader;
    assert(Seq);                                /* 0 belongs to unsolicited events */
    if (Model->Commands < MODEL_LOG)
        Model->CommandLog[Model->Commands] = Cid;
    ++Model->Commands;
    Model->LastSeq = Seq;
    if (Cid == Model->DropCid)
        return;
    if (Cid == Model->UnknownCid) {
        ModelQueueEvent(Model, 0xfe, Seq, NULL, 0);
        return;
    }
    switch (Cid) {
    case 0x03:
        assert(Bytes == CommandHeader + 1240 && Model->BssActive);
        CheckScan(Model, Body);
        ++Model->ScanRequests;
        Model->LastScanSeq = Body[0];
        if (!Model->ScanHold) {
            ModelQueueBeacon(Model, Model->ApBssid, "wlan-model", Model->ApChannel,
                             Model->ApRsn, Body[2] != 0);
            ModelQueueEvent(Model, 0x0d, Seq, Body, 1);
        }
        break;
    case 0x04:
        ++Model->NicPowerOff;
        Model->Regs[0xc1140U / 4U] &= ~0x6U;
        Model->Fw = ModelOff;
        break;
    case 0x05:
        ++Model->PowerCommands;
        Model->PowerMode = Body[1];
        break;
    case 0x07:
        assert(Bytes == CommandHeader + 64 && Body[14] < 8);
        CheckKey(Model, Body);
        if (Body[0]) {
            ++Model->KeyCommands;
            Model->Keys[Body[14]] = Body[13] + 1U;
            if (Body[2] && !Model->HoldKeyDone)
                ModelKeyDone(Model);
        } else {
            Model->Keys[Body[14]] = 0;
        }
        break;
    case 0x0a:
        assert(Bytes == CommandHeader + 68 && Zero(Body + 4, 64));
        Model->RxFilter = ModelGet32(Body);
        break;
    case 0x0f:
        CheckDomain(Model, Body, Bytes - CommandHeader);
        break;
    case 0x48:
        assert(Bytes == CommandHeader + MTK_WLAN_NVRAM_BYTES);
        ++Model->NvramCommands;
        Model->NvramBytes = Bytes - CommandHeader;
        memcpy(Model->Nvram, Body, MTK_WLAN_NVRAM_BYTES);
        break;
    case 0xc1:
        assert(Bytes == CommandHeader + 200 && ModelGet32(Body) <= 32 && !Body[4]);
        Model->MulticastCount = ModelGet32(Body);
        break;
    case 0x11:
        assert(Bytes == CommandHeader + 12 && Body[10] == 4);
        /* The firmware refuses to activate an active BSS. */
        assert(Body[1] ? !Model->BssActive && !memcmp(Body + 4, Model->Mac, 6) : Zero(Body + 4, 6));
        Model->BssActive = Body[1] != 0;
        break;
    case 0x12:
        /* ucConnectionState 0 is connected: only once the AP accepted. */
        assert(Bytes == CommandHeader + 120 && Body[58] == 4 && Body[1] <= 1);
        assert(Body[1] ? Body[48] == 0xfe : Model->Associated && Body[48] == 0);
        assert(!memcmp(Body + 36, Model->ApBssid, 6) && Body[70] == Model->ApChannel);
        Model->BssPhy = Body[52];
        Model->BssPhySet = Body[55];
        Model->BssQos = Body[42];
        memcpy(Model->Rlm, Body + 68, sizeof(Model->Rlm));
        Model->BssConnected = !Body[1];
        Model->Associated = Model->BssConnected;
        break;
    case 0x13:
        /* STA_STATE_1 before the association, STA_STATE_3 after it; only the
         * latter asks for EVENT_ID_ACTIVATE_STA_REC. */
        assert(Bytes == CommandHeader + 172 && (Body[20] == 0 || Body[20] == 2));
        assert(Body[51] == (Body[20] == 2) && Body[54] == 5 && Body[55] == 0xff);
        assert(Body[20] == 0 || Model->BssConnected);
        Model->StaRecState = Body[20];
        Model->StaPhySet = Body[13];
        Model->StaQos = Body[18];
        Model->StaMcs = Body[21];
        Model->StaAmpdu = Body[48];
        if (Body[51]) {
            uint8_t StaEvent[8] = {0};
            memcpy(StaEvent, Body + 2, 6);
            StaEvent[6] = Body[0];
            StaEvent[7] = Body[12];
            ModelQueueEvent(Model, 0x0c, Seq, StaEvent, sizeof(StaEvent));
        }
        break;
    case 0x14:
        assert(Bytes == CommandHeader + 4 && Zero(Body, 4));
        ++Model->StaRecRemoves;
        Model->StaRecState = 0;
        break;
    case 0x19:
        /* CMD_SET_BSS_RLM_PARAM: channel and rates stay what they were. */
        assert(Bytes == CommandHeader + sizeof(Model->Rlm) && Model->BssConnected);
        assert(!memcmp(Body, Model->Rlm, 4) && !memcmp(Body + 16, Model->Rlm + 16, 6));
        memcpy(Model->Rlm, Body, sizeof(Model->Rlm));
        ++Model->RlmCommands;
        break;
    case 0x1d: {
        assert(Bytes == CommandHeader + 44 && Body[40] == 0 && Body[41] <= 1 && !Body[42] && !Body[43]);
        ++Model->WmmCommands;
        Model->BssQos = Body[41];
        for (unsigned Ac = 0; Ac < 4; ++Ac) {
            const uint8_t *Params = Body + 10 * Ac;
            for (unsigned Field = 0; Field < 4; ++Field)
                Model->Edca[Ac][Field] = ModelGet16(Params + 2 * Field);
        }
        break;
    }
    case 0x1b:
        ++Model->ScanCancels;
        ModelQueueEvent(Model, 0x0d, Seq, Body, 1);
        break;
    case 0x1c:
        assert(Bytes == CommandHeader + 24);
        if (!Body[2]) {
            ++Model->ChannelRequests;
            if (!Model->ChannelHold) {
                uint8_t Grant[16] = {0};
                memcpy(Grant, Body, 6);
                memcpy(Grant + 6, Body + 6, 2);
                memcpy(Grant + 12, Body + 12, 4);
                ModelQueueEvent(Model, 0x10, Seq, Grant, sizeof(Grant));
            }
        } else {
            ++Model->ChannelAborts;
        }
        break;
    case 0x8a:
        Capabilities(Model, Seq);
        break;
    case 0x16:
        assert(Bytes == CommandHeader + 12 && !Body[0] && Model->BssConnected);
        assert(ModelGet16(Body + 2) == 2 && ModelGet16(Body + 4) == 100);
        ++Model->PmConnected;
        Model->DtimPeriod = Body[1];
        break;
    case 0x17:
        ++Model->PmAborts;
        break;
    case 0x81: {
        uint8_t Quality[32] = {0};
        assert(Bytes == CommandHeader && Frame[38] == 0);
        ++Model->LinkQueries;
        Quality[0] = (uint8_t)-61;
        Quality[2] = 108;                       /* 54 Mb/s in 500 kb/s */
        Quality[5] = 1;
        ModelQueueEvent(Model, 0x02, Seq, Quality, sizeof(Quality));
        break;
    }
    case 0x02:
    case 0x28:
        break;
    default:
        ++Model->IgnoredCommands;
        break;
    }
}

static void ReportToken(CONN_MODEL *Model, uint16_t Token)
{
    uint8_t Report[12] = {0};
    ModelPut32(Report, (6U << 29) | (1U << 16) | sizeof(Report));
    ModelPut16(Report + 8, Token);
    ModelQueueRaw(Model, 0, Report, sizeof(Report), 0);
}

void ModelRamData(CONN_MODEL *Model, const uint8_t *Frame, uint32_t Bytes, uint64_t Bus)
{
    assert(Bytes >= 48);
    const uint16_t Size = ModelGet16(Frame + 44) & 0xfffU;
    const uint16_t Token = ModelGet16(Frame + 32) & 0x7fffU;
    assert(Size >= 14 && Size <= sizeof(Model->LastData));
    const uint64_t Address = ModelGet32(Frame + 40) | ((uint64_t)(ModelGet16(Frame + 44) & 0x7000U) << 20);
    assert(Address > Bus);
    ModelDmaRead(Model, Address, Model->LastData, Size);
    Model->LastDataBytes = Size;
    Model->LastDataProtected = (Frame[12] & 2U) != 0;
    Model->LastDataQueue = Frame[3] >> 2;
    Model->LastDataTid = (Frame[6] >> 5) & 7U;
    if (!Model->HoldTxReports) {
        ReportToken(Model, Token);
        return;
    }
    assert(Model->HeldCount < sizeof(Model->HeldTokens) / sizeof(Model->HeldTokens[0]));
    Model->HeldTokens[Model->HeldCount++] = Token;
}

void ModelReleaseTokens(CONN_MODEL *Model)
{
    for (uint32_t Index = 0; Index < Model->HeldCount; ++Index)
        ReportToken(Model, (uint16_t)Model->HeldTokens[Index]);
    Model->HeldCount = 0;
}

void ModelBeaconLoss(CONN_MODEL *Model, uint8_t Threshold)
{
    const uint8_t Body[4] = {0, 0, Threshold};
    ModelQueueEvent(Model, 0x13, 0, Body, sizeof(Body));
}

void ModelKeyDone(CONN_MODEL *Model)
{
    uint8_t Body[8] = {0};
    memcpy(Body + 2, Model->ApBssid, 6);
    ModelQueueEvent(Model, 0x24, 0, Body, sizeof(Body));
}

void ModelAbsence(CONN_MODEL *Model, bool Absent, uint8_t FreeQuota)
{
    const uint8_t Body[4] = {0, Absent, FreeQuota};
    ModelQueueEvent(Model, 0x11, 0, Body, sizeof(Body));
}

void ModelPeerLeave(CONN_MODEL *Model, uint8_t Type, uint16_t Reason, const MODEL_RX_INFO *Info)
{
    uint8_t Frame[26] = {0};
    ApFrame(Model, Frame, Type);
    Frame[1] = (uint8_t)(Info->Control >> 8);
    if (Info->Group)
        memset(Frame + 4, 0xff, 6);
    ModelPut16(Frame + 24, Reason);
    QueueManagement(Model, Frame, sizeof(Frame), Model->ApChannel, -58, Info->Flags);
}

void ModelPeerSaQuery(CONN_MODEL *Model, uint8_t Action, uint16_t Id, const MODEL_RX_INFO *Info)
{
    const uint8_t Bytes[] = {(uint8_t)Id, (uint8_t)(Id >> 8)};
    QueueSaQuery(Model, Action, Bytes, (uint8_t)(Info->Control >> 8), Info->Flags);
}

void ModelQueueData(CONN_MODEL *Model, const uint8_t *Payload, uint32_t Bytes, const MODEL_RX_INFO *Info)
{
    const bool Later = (Info->Sequence & 15) != 0;
    uint8_t Packet[RxD + 16 + 16 + 24 + 24 + 256] = {0}, *At = Packet + RxD;
    assert(Bytes <= 256);
    Packet[4] = (uint8_t)(Info->KeyId << 6 | (Info->Group ? 6 : 2));
    Packet[6] = Later ? 24 : 0x80 | 14;
    Packet[9] = (uint8_t)((Info->Security << 4) | (Info->Qos ? Info->Tid & 15U : 0));
    ModelPut16(Packet + 10, Info->Flags);
    if (!Later) {                       /* RX status group 4 */
        ModelPut16(At, Info->Control);
        memcpy(At + 2, Model->ApBssid, 6);
        ModelPut16(At + 8, Info->Sequence);
        At += 16;
    }
    if (Info->Number) {                 /* group 1 */
        ModelPut32(At, (uint32_t)Info->Number);
        ModelPut16(At + 4, (uint16_t)(Info->Number >> 32));
        At += 16;
    }
    if (Info->Rssi) {                   /* group 3 */
        At[12] = (uint8_t)(2 * (Info->Rssi + 110));
        At += 24;
    }
    if (Later) {
        ApFrame(Model, At, 0);
        ModelPut16(At, Info->Control);
        ModelPut16(At + 22, Info->Sequence);
        At += 24;
    } else {
        memcpy(At, Model->Mac, 6);
        if (Info->Group)
            memset(At, 0xff, 6);
        memcpy(At + 6, Model->ApBssid, 6);
        At += 12;
    }
    memcpy(At, Payload, Bytes);
    const uint32_t Size = (uint32_t)(At - Packet) + Bytes;
    ModelPut32(Packet, (2U << 29) | (Later ? 0 : 8U << 25) | (Info->Number ? 1U << 25 : 0) |
                       (Info->Rssi ? 4U << 25 : 0) | Size);
    ModelQueueRaw(Model, 0, Packet, Size, 0);
}
