/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "ModelFirmware.h"
#include "../Core/WlanInternal.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    unsigned Bss, Scans, Joins, Left, Rx, Tx, Faults, Sae, Quality;
    unsigned RxLimit;                       /* room for this many, 0: always */
    bool PmkidSeen, ExpectPmkid;
    uint8_t Ies[256];
    MTK_WLAN_BSS_REPORT Ap;
    MTK_WLAN_STATUS ScanStatus, JoinStatus;
    MTK_WLAN_PHASE JoinPhase;
    uint16_t Reason, Aid, Code;
    uint8_t LeaveFrame;                     /* frame control of what ended the link, 0 without one */
    uint32_t TxCookie, RxBytes, RxFlags;
    MTK_WLAN_PHY Phy;
    uint8_t ChannelWidth;
    bool Qos, RequestHt, RequestVht, RequestWmm;
    uint8_t RxFrame[600];
} OBSERVED;

static void Bss(void *Context, const MTK_WLAN_BSS_REPORT *Report)
{
    OBSERVED *Seen = Context;
    assert(Report->FrameBytes >= 36 && Report->IeBytes <= sizeof(Seen->Ies));
    assert(Report->RssiDbm == -58);
    Seen->Ap = *Report;
    memcpy(Seen->Ies, Report->Ies, Report->IeBytes);
    Seen->Ap.Ies = Seen->Ies;
    ++Seen->Bss;
}

static void Scan(void *Context, MTK_WLAN_STATUS Status)
{
    OBSERVED *Seen = Context;
    Seen->ScanStatus = Status;
    ++Seen->Scans;
}

static void Sae(void *Context, const uint8_t *Frame, uint16_t Bytes)
{
    OBSERVED *Seen = Context;
    assert(Bytes >= 30 && Frame[24] == 3);
    ++Seen->Sae;
}

static void Joined(void *Context, const MTK_WLAN_ASSOC_RESULT *Result)
{
    OBSERVED *Seen = Context;
    Seen->JoinStatus = Result->Status;
    Seen->JoinPhase = Result->FailedPhase;
    Seen->Aid = Result->AssociationId;
    Seen->Code = Result->StatusCode;
    Seen->Phy = Result->Phy;
    Seen->ChannelWidth = Result->ChannelWidth;
    Seen->Qos = Result->Qos;
    if (Result->StatusCode)                 /* the peer's refusal */
        assert(Result->ResponseBytes >= 30 && Result->ResponseFrame[0] ==
               (Result->FailedPhase == MtkWlanPhaseAuthentication ? 0xb0 : Seen->ExpectPmkid ? 0x30 : 0x10));
    if (Result->Status == MtkWlanOk) {
        assert(Result->RequestBytes >= 28 && Result->RequestFrame[0] == (Seen->ExpectPmkid ? 0x20 : 0));
        assert(Result->ResponseBytes >= 30 && Result->ResponseFrame[0] == (Seen->ExpectPmkid ? 0x30 : 0x10));
        if (Seen->ExpectPmkid)
            assert(!memcmp(Result->RequestFrame + 28, Seen->Ap.Bssid, MTK_WLAN_ETH_ALEN));
        for (uint16_t Offset = Seen->ExpectPmkid ? 34 : 28; Offset + 2 <= Result->RequestBytes;) {
            const uint8_t *Ie = Result->RequestFrame + Offset;
            uint16_t Next = (uint16_t)(2U + Ie[1]);
            if (Next > Result->RequestBytes - Offset) break;
            Seen->RequestHt |= Ie[0] == 45;
            Seen->RequestVht |= Ie[0] == 191;
            Seen->RequestWmm |= Ie[0] == 221 && Ie[1] >= 7 && Ie[5] == 2;
            if (Ie[0] == 48 && Ie[1] == 42 && Ie[22] == 1 && Ie[23] == 0) {
                uint8_t Expected[16];
                memset(Expected, 0x5a, sizeof(Expected));
                Seen->PmkidSeen = !memcmp(Ie + 24, Expected, sizeof(Expected));
            }
            Offset += Next;
        }
    }
    ++Seen->Joins;
}

static void Left(void *Context, uint16_t Reason, bool Local, const uint8_t *Frame, uint16_t Bytes)
{
    OBSERVED *Seen = Context;
    assert(Frame ? !Local && Bytes >= 26 && Frame[24] == (uint8_t)Reason : !Bytes);
    Seen->LeaveFrame = Frame ? Frame[0] : 0;
    Seen->Reason = Reason;
    ++Seen->Left;
}

static void Receive(void *Context, const uint8_t *Frame, uint32_t Bytes, uint32_t Flags)
{
    OBSERVED *Seen = Context;
    assert(Bytes >= 14 && Bytes <= sizeof(Seen->RxFrame));
    memcpy(Seen->RxFrame, Frame, Bytes);
    Seen->RxBytes = Bytes;
    Seen->RxFlags = Flags;
    ++Seen->Rx;
}

static bool ReceiveFull(void *Context)
{
    const OBSERVED *Seen = Context;
    return Seen->RxLimit && Seen->Rx == Seen->RxLimit;
}

static void Transmitted(void *Context, uint32_t Cookie, MTK_WLAN_STATUS Status)
{
    OBSERVED *Seen = Context;
    assert(Status == MtkWlanOk);
    Seen->TxCookie = Cookie;
    ++Seen->Tx;
}

static void Quality(void *Context, int8_t Rssi, uint32_t Rate)
{
    assert(Rssi == -61 && Rate == 54000);
    ++((OBSERVED *)Context)->Quality;
}

static void Fault(void *Context, MTK_WLAN_STATUS Status, uint32_t Stage, uint32_t Detail)
{
    OBSERVED *Seen = Context;
    fprintf(stderr, "WLAN model fault %u, stage %u, detail %#x\n", Status, Stage, Detail);
    ++Seen->Faults;
}

/* WPDMA_INT_MSK as the core arms it (stock asicPdmaIntMaskConfig): RX 0/1,
 * TX done of rings 0, 1, 3 and 15, MCU2HOST_SW. */
#define ARMED 0x200800b3U
#define INT_MSK(Model) ((Model)->Regs[0x4204 / 4])

/* Each claimed GSIV 441 leaves WPDMA_INT_MSK clear: without the core's
 * re-arm no later interrupt would arrive and every flow below would stall. */
static void Service(CONN_MODEL *Model, MTK_WLAN_CORE *Core)
{
    for (unsigned Round = 0; Round < 10; ++Round) {
        const uint32_t Claims = Model->IsrClaims;
        const uint32_t Status = ModelTakeInterrupt(Model);
        if (Model->IsrClaims != Claims) {
            assert(!INT_MSK(Model) && !ModelLineAsserted(Model));
            assert(MtkWlanCoreService(Core, Status) == MtkWlanOk);
            assert(INT_MSK(Model) == ARMED);
        }
        ModelAdvance(Model, 1000);
        MtkWlanCoreTick(Core);
    }
}

typedef struct {
    CONN_MODEL *Model;
    MTK_WLAN_CORE *Core;
    uint8_t *Dma, *Emi;
    MTK_WLAN_CAPABILITIES Caps;
    OBSERVED Seen;
} FIXTURE;

static void OpenWithNvram(FIXTURE *F, const uint8_t *Image, size_t Bytes, const uint8_t *Nvram)
{
    const uint32_t DmaBytes = MtkWlanCoreDmaBytes(), EmiOffset = 0x2f0000U;
    /* mt6789.dts /soc/wifi emi-size = 0x600000. */
    assert(DmaBytes == 0x7f000U && DmaBytes <= 0x600000U);
    memset(F, 0, sizeof(*F));
    F->Model = calloc(1, sizeof(*F->Model));
    F->Core = calloc(1, MtkWlanCoreBytes());
    F->Dma = aligned_alloc(4096, (DmaBytes + 4095U) & ~4095U);
    F->Emi = calloc(1, 0x400000 - EmiOffset);
    assert(F->Model && F->Core && F->Dma && F->Emi);
    memset(F->Dma, 0, DmaBytes);
    ModelInit(F->Model, F->Dma, 0x80000000U, DmaBytes, F->Emi, EmiOffset, 0x400000 - EmiOffset);
    F->Model->Image = Image;
    F->Model->ImageBytes = Bytes;
    ModelFirmwareInit(F->Model);
    MTK_WLAN_PLATFORM Platform;
    ModelPlatform(F->Model, &Platform);
    Platform.Nvram = Nvram;
    MTK_WLAN_DMA_REGION Region = {F->Dma, F->Model->DmaBus, DmaBytes};
    MTK_WLAN_EVENTS Events = {&F->Seen, Bss, Scan, Sae, Joined, Left, Receive, ReceiveFull,
                              Transmitted, Quality, Fault};
    assert(MtkWlanCoreInit(F->Core, &Platform, &Events, &Region) == MtkWlanOk);
}

static void Open(FIXTURE *F, const uint8_t *Image, size_t Bytes)
{
    OpenWithNvram(F, Image, Bytes, NULL);
}

static void Close(FIXTURE *F)
{
    free(F->Dma);
    free(F->Emi);
    free(F->Core);
    free(F->Model);
}

/* Nothing but time passes, in steps of the front end's 100 ms tick. */
static void Idle(CONN_MODEL *Model, MTK_WLAN_CORE *Core, unsigned Ticks)
{
    while (Ticks--) {
        ModelAdvance(Model, 100000);
        Service(Model, Core);
    }
}

/* What the AP sends: data from the distribution system. */
#define FC_DATA 0x0208U
#define FC_MORE 0x0400U
#define FC_RETRY 0x0800U
#define FC_PROTECTED 0x4000U
#define FLAG_MISMATCH 0x0004U
#define FLAG_FRAGMENT 0x0800U
static const MODEL_RX_INFO Open802 = {.Control = FC_DATA, .Sequence = 0x10};
static const uint8_t Eapol[] = {0x88, 0x8e, 2, 0, 0, 0};

static void Exercise(const uint8_t *Image, size_t Bytes, uint32_t Adie)
{
    FIXTURE F;
    Open(&F, Image, Bytes);
    CONN_MODEL *Model = F.Model;
    MTK_WLAN_CORE *Core = F.Core;
#define Seen F.Seen
    MTK_WLAN_CAPABILITIES Caps;
    uint32_t Stage = UINT32_MAX, Detail = UINT32_MAX;
    assert(MtkWlanCoreStart(Core, Adie, Image, Bytes, &Caps, &Stage, &Detail) == MtkWlanOk);
    assert(Detail != UINT32_MAX);
    assert(Stage == MtkWlanStageRunning && !memcmp(Caps.PermanentAddress, Model->Mac, 6));
    /* Stock full-PM hands ownership back only after outstanding RX is drained. */
    const WLAN_RING *Rx = &Core->Rings[WlanRingRxEvent];
    const uint32_t RxDidxIndex = (Rx->Register + WLAN_RING_DIDX) / 4U;
    const uint32_t SavedRxDidx = Model->RxDidx[WLAN_HW_RX_EVENT];
    const uint32_t NextRx = Rx->Cpu + 1U == Rx->Count ? 0U : Rx->Cpu + 1U;
    assert(SavedRxDidx == NextRx);
    Model->RxDidx[WLAN_HW_RX_EVENT] = (NextRx + 1U) % Rx->Count;
    Model->Regs[RxDidxIndex] = Model->RxDidx[WLAN_HW_RX_EVENT];
    assert(MtkWlanCoreRelease(Core) == MtkWlanPending && Core->DriverOwn && !Model->FwOwn);
    Model->RxDidx[WLAN_HW_RX_EVENT] = SavedRxDidx;
    Model->Regs[RxDidxIndex] = SavedRxDidx;
    assert(MtkWlanCoreRelease(Core) == MtkWlanOk && !Core->DriverOwn && Model->FwOwn);
    assert(MtkWlanCoreAcquire(Core) == MtkWlanOk && Core->DriverOwn && !Model->FwOwn);
    /* wlanAdapterStart and wlanOnPreNetRegister, in stock order. */
    static const uint8_t StartCommands[] = {0x8a, 0x02, 0x0f, 0x0f, 0x28, 0x0a, 0xc1};
    assert(Model->NvramCommands == 0 && Model->NvramBytes == 0);
    assert(Model->Commands == sizeof(StartCommands) && !MtkWlanCoreResetRequested(Core));
    for (unsigned Index = 0; Index < sizeof(StartCommands); ++Index)
        assert(Model->CommandLog[Index] == StartCommands[Index]);
    assert(Model->RxFilter == (MTK_WLAN_FILTER_ALL_MULTICAST | MTK_WLAN_FILTER_BROADCAST));
    assert(MtkWlanSetReceiveFilter(Core, 0x2bU) == MtkWlanOk && Model->RxFilter == 0xbU);
    static const uint8_t Groups[33][6] = {{1, 0, 0x5e, 0, 0, 1}};
    assert(MtkWlanSetMulticastList(Core, Groups[0], 32) == MtkWlanOk && Model->MulticastCount == 32);
    assert(MtkWlanSetMulticastList(Core, Groups[0], 33) == MtkWlanInvalid);
    assert(MtkWlanSetMulticastList(Core, NULL, 0) == MtkWlanOk && !Model->MulticastCount);
    assert(MtkWlanSetAddress(Core, Model->Mac) == MtkWlanOk);

    MTK_WLAN_SCAN_REQUEST Search = {.ChannelCount = 1, .Channels = {{MtkWlanBand2G, 6}}};
    memset(Search.Bssid, 0xff, sizeof(Search.Bssid));
    Model->ScanHold = true;
    assert(MtkWlanScan(Core, &Search) == MtkWlanPending);
    uint8_t Old = (uint8_t)(Model->LastScanSeq - 1);
    ModelQueueEvent(Model, 0x0d, 0, &Old, 1);
    Service(Model, Core);
    assert(!Seen.Scans);
    assert(MtkWlanScan(Core, &Search) == MtkWlanBusy);
    /* scnFsmMsgAbort finishes the request at once; the SCAN_DONE that still
     * arrives has an old sequence number. Radio off needs no second pass. */
    assert(MtkWlanSetRadio(Core, false) == MtkWlanOk && !Model->BssActive);
    assert(Seen.Scans == 1 && Seen.ScanStatus == MtkWlanRemoved && Model->ScanCancels == 1);
    Service(Model, Core);
    assert(Seen.Scans == 1 && MtkWlanScanAbort(Core) == MtkWlanOk && Model->ScanCancels == 1);
    assert(MtkWlanScan(Core, &Search) == MtkWlanNotReady);
    assert(MtkWlanSetRadio(Core, true) == MtkWlanOk);
    Search.Channels[0].Number = 15;
    assert(MtkWlanScan(Core, &Search) == MtkWlanInvalid);
    Search.Channels[0].Number = 6;
    /* A scan the firmware never finishes ends after the stock 15 s. */
    assert(MtkWlanScan(Core, &Search) == MtkWlanPending);
    Idle(Model, Core, 130);
    assert(Seen.Scans == 1);
    Idle(Model, Core, 15);
    assert(Seen.Scans == 2 && Seen.ScanStatus == MtkWlanTimeout && Model->ScanCancels == 2);
    /* All channels, passively: beacons only, the 33rd channel onwards goes
     * into the extension list. */
    Model->ScanHold = false;
    MTK_WLAN_SCAN_REQUEST Listen = {.Passive = true};
    memset(Listen.Bssid, 0xff, sizeof(Listen.Bssid));
    assert(MtkWlanScan(Core, &Listen) == MtkWlanPending);
    Service(Model, Core);
    static const uint8_t Any[6];
    assert(Seen.Scans == 3 && Seen.Bss == 1 && !Seen.Ap.ProbeResponse && !memcmp(Model->ScanBssid, Any, 6));
    assert(Model->PassiveScans == 1 && Model->ScanChannels == Caps.ChannelCount && Caps.ChannelCount == 38);
    /* The firmware learns a new address when the BSS is activated again,
     * and an idle station (AIS_STATE_IDLE) keeps none active. */
    Model->Mac[5] ^= 1;
    assert(!Model->BssActive && MtkWlanSetAddress(Core, Model->Mac) == MtkWlanOk);
    Model->ApRsn = true;
    memcpy(Search.Bssid, Model->ApBssid, 6);
    assert(MtkWlanScan(Core, &Search) == MtkWlanPending && Model->BssActive);
    Service(Model, Core);
    assert(Seen.Scans == 4 && Seen.ScanStatus == MtkWlanOk && Seen.Bss == 2 && Seen.Ap.ProbeResponse);
    assert(!Model->BssActive && !memcmp(Model->ScanBssid, Model->ApBssid, 6));
    assert(Seen.Ap.Channel.Number == 6 && !memcmp(Seen.Ap.Bssid, Model->ApBssid, 6));

    MTK_WLAN_CONNECT_REQUEST Connect = {
        .Channel = Seen.Ap.Channel, .Ssid = {10, "wlan-model"}, .BeaconInterval = Seen.Ap.BeaconInterval,
        .Capability = Seen.Ap.Capability, .BssIes = Seen.Ies, .BssIeBytes = Seen.Ap.IeBytes,
        .AuthAlgorithm = MTK_WLAN_AUTH_OPEN, .GroupCipher = MTK_WLAN_CIPHER_CCMP,
        .PairwiseCipher = MTK_WLAN_CIPHER_CCMP, .Akm = MTK_WLAN_AKM_PSK,
    };
    memcpy(Connect.Bssid, Model->ApBssid, 6);
    Model->AuthStatus = 13;
    assert(MtkWlanConnect(Core, &Connect) == MtkWlanPending);
    Service(Model, Core);
    assert(Seen.Joins == 1 && Seen.JoinStatus != MtkWlanOk &&
           Seen.JoinPhase == MtkWlanPhaseAuthentication && !Model->AssocFrames);
    assert(Model->ChannelAborts == 1 && Model->StaRecRemoves == 1 && !Model->BssActive);

    /* A silent AP gets the frame twice, 512 TU apart (saa_fsm). */
    Model->ApSilent = true;
    assert(MtkWlanConnect(Core, &Connect) == MtkWlanPending);
    Idle(Model, Core, 4);
    assert(Model->AuthFrames == 2 && Seen.Joins == 1);
    Idle(Model, Core, 4);
    assert(Model->AuthFrames == 3 && Seen.Joins == 1);
    Idle(Model, Core, 4);
    assert(Model->AuthFrames == 3 && Seen.Joins == 2 && Seen.JoinStatus == MtkWlanTimeout &&
           Seen.JoinPhase == MtkWlanPhaseAuthentication && Model->ChannelAborts == 2);
    Model->ApSilent = false;

    Model->AuthStatus = 0;
    assert(MtkWlanConnect(Core, &Connect) == MtkWlanPending);
    Service(Model, Core);
    assert(Seen.Joins == 3 && Seen.JoinStatus == MtkWlanOk && Seen.Aid == 2);
    assert(Model->AuthFrames == 4 && Model->AssocFrames == 1 && Model->StaRecState == 2 && Model->BssConnected);
    /* The channel is held for the key handshake, and no scan leaves it. */
    assert(Model->ChannelAborts == 2 && MtkWlanScan(Core, &Search) == MtkWlanBusy);
    assert(MtkWlanSetPortOpen(Core, true) == MtkWlanNotReady);

    uint8_t Data[60] = {0}, Handshake[] = {2, 0, 0, 0};
    memcpy(Data, Model->ApBssid, 6);
    memcpy(Data + 6, Model->Mac, 6);
    Data[12] = 8;
    assert(MtkWlanTransmit(Core, Data, sizeof(Data), 0, 30) == MtkWlanNotReady);
    Data[12] = 0x88;
    Data[13] = 0x8e;
    memcpy(Data + 14, Handshake, sizeof(Handshake));
    assert(MtkWlanTransmit(Core, Data, 18, MTK_WLAN_TX_EXEMPT, 31) == MtkWlanOk);
    ModelQueueData(Model, Eapol, sizeof(Eapol), &Open802);
    Service(Model, Core);
    assert(Seen.Rx == 1 && Seen.RxBytes == 18 && Seen.RxFlags == (MTK_WLAN_RX_EAPOL | MTK_WLAN_RX_UNPROTECTED));
    assert(Seen.Tx == 1 && Seen.TxCookie == 31 && !Model->LastDataProtected);

    MTK_WLAN_KEY Ptk = {.Type = MtkWlanKeyPairwise, .Cipher = MTK_WLAN_CIPHER_CCMP, .KeyBytes = 16};
    memcpy(Ptk.Peer, Model->ApBssid, 6);
    memset(Ptk.Key, 0x31, Ptk.KeyBytes);
    assert(MtkWlanSetKey(Core, &Ptk) == MtkWlanOk);
    MTK_WLAN_KEY Gtk = {.Type = MtkWlanKeyGroup, .Index = 1,
                         .Cipher = MTK_WLAN_CIPHER_CCMP, .KeyBytes = 16};
    memset(Gtk.Key, 0x72, Gtk.KeyBytes);
    assert(MtkWlanSetKey(Core, &Gtk) == MtkWlanOk && Model->KeyCommands == 2);
    assert(Model->Keys[5] && Model->Keys[4]);
    /* A rekey takes another key ID and with it another WTBL entry. */
    Gtk.Index = 2;
    assert(MtkWlanSetKey(Core, &Gtk) == MtkWlanOk && Model->Keys[4] && Model->Keys[6]);
    /* Power save starts with the first beacon behind the authorized port. */
    ModelQueueBeacon(Model, Model->ApBssid, "wlan-model", 6, true, false);
    Service(Model, Core);
    assert(!Model->PmConnected && !Model->PowerCommands);
    assert(MtkWlanSetPortOpen(Core, true) == MtkWlanOk && Model->ChannelAborts == 3);
    ModelQueueBeacon(Model, Model->ApBssid, "wlan-model", 6, true, false);
    ModelQueueBeacon(Model, Model->ApBssid, "wlan-model", 6, true, false);
    Service(Model, Core);
    assert(Model->PmConnected == 1 && Model->DtimPeriod == 2 && Model->PowerMode == 2);
    /* MAX_PSP is the supported low-idle profile and keeps the DTIM-gated
     * association active. The driver must not invent a profile ID. */
    unsigned PowerCommands = Model->PowerCommands;
    assert(MtkWlanSetPowerMode(Core, MtkWlanPowerSaveMax) == MtkWlanOk &&
           MtkWlanCurrentPowerMode(Core) == MtkWlanPowerSaveMax && Model->PowerMode == 1 &&
           Model->PowerCommands == PowerCommands + 1);
    assert(MtkWlanSetPowerMode(Core, MtkWlanPowerSaveMax) == MtkWlanOk &&
           Model->PowerCommands == PowerCommands + 1);
    assert(MtkWlanSetPowerMode(Core, MtkWlanPowerSaveFast) == MtkWlanOk &&
           MtkWlanCurrentPowerMode(Core) == MtkWlanPowerSaveFast && Model->PowerMode == 2);
    /* Link quality is a host-side refresh, so it should not poll each second. */
    Idle(Model, Core, 105);
    assert(Model->LinkQueries >= 1 && Model->LinkQueries <= 2 && Seen.Quality == Model->LinkQueries);
    Data[12] = 8;
    Data[13] = 0;
    Model->HoldTxReports = true;
    assert(MtkWlanTransmit(Core, Data, sizeof(Data), 0, 32) == MtkWlanOk);
    Service(Model, Core);
    assert(Seen.Tx == 1 && Model->LastDataProtected && Model->LastDataBytes == sizeof(Data));
    ModelReleaseTokens(Model);
    Service(Model, Core);
    assert(Seen.Tx == 2 && Seen.TxCookie == 32);
    ModelPeerLeave(Model, 0xc0, 8, &Open802);
    Service(Model, Core);
    assert(Seen.Left == 1 && Seen.Reason == 8 && !MtkWlanTransmitSlots(Core));
    assert(!Model->Keys[4] && !Model->Keys[6] && Model->PmAborts == 1 && !Model->BssConnected);

    // Windows generates the SAE commit/confirm values. This fixture checks
    // that the driver forwards both transactions and waits for host success.
    Connect.AuthAlgorithm = MTK_WLAN_AUTH_SAE;
    Connect.Akm = MTK_WLAN_AKM_SAE;
    assert(MtkWlanConnect(Core, &Connect) == MtkWlanUnsupported);
    Connect.ManagementFrameProtection = true;
    Connect.GroupManagementCipher = MTK_WLAN_CIPHER_BIP_CMAC;
    assert(MtkWlanConnect(Core, &Connect) == MtkWlanPending);
    Service(Model, Core);
    assert(Seen.Joins == 3 && !Seen.Sae && Model->AuthFrames == 4);
    const uint8_t Commit[] = {19, 0, 0x31, 0x32, 0x33};
    const uint8_t Confirm[] = {1, 0, 0x41, 0x42, 0x43};
    assert(MtkWlanSendAuthentication(Core, MTK_WLAN_AUTH_SAE, 1, 0, Commit, sizeof(Commit)) == MtkWlanOk);
    Service(Model, Core);
    assert(Seen.Sae == 1 && Model->LastAuth[26] == 1 && Model->LastAuthBytes == 30 + sizeof(Commit));
    assert(!memcmp(Model->LastAuth + 30, Commit, sizeof(Commit)) && Model->AssocFrames == 1);
    assert(MtkWlanSendAuthentication(Core, MTK_WLAN_AUTH_SAE, 2, 0, Confirm, sizeof(Confirm)) == MtkWlanOk);
    Service(Model, Core);
    assert(Seen.Sae == 2 && Model->LastAuth[26] == 2 && Model->AssocFrames == 1);
    assert(MtkWlanAssociate(Core) == MtkWlanPending);
    Service(Model, Core);
    assert(Seen.Joins == 4 && Seen.JoinStatus == MtkWlanOk && Model->AssocFrames == 2);
    MTK_WLAN_KEY Igtk = {.Type = MtkWlanKeyIgtk, .Index = 4,
                         .Cipher = MTK_WLAN_CIPHER_BIP_CMAC, .KeyBytes = 16};
    memset(Igtk.Key, 0x55, Igtk.KeyBytes);
    assert(MtkWlanSetKey(Core, &Ptk) == MtkWlanOk && MtkWlanSetKey(Core, &Igtk) == MtkWlanOk);
    assert(Model->Keys[0] && Model->Keys[5] && MtkWlanSetPortOpen(Core, true) == MtkWlanOk);
    assert(MtkWlanDisconnect(Core, 3) == MtkWlanPending && Seen.Left == 1 && Model->BssConnected);
    Service(Model, Core);
    assert(Seen.Left == 2 && Seen.Reason == 3 && Model->DeauthFrames == 1 && Model->LastDeauthProtected);
    assert(!Model->BssConnected && Model->StaRecState == 0 && !Model->Keys[0] && !Model->BssActive);

    /* A cached SAE PMKID uses Open authentication and carries the identifier
     * in RSN, while retaining the SAE AKM and protected-management policy. */
    Connect.AuthAlgorithm = MTK_WLAN_AUTH_OPEN;
    Connect.HavePmkid = true;
    Seen.ExpectPmkid = true;
    memset(Connect.Pmkid, 0x5a, sizeof(Connect.Pmkid));
    assert(MtkWlanConnect(Core, &Connect) == MtkWlanPending);
    Service(Model, Core);
    assert(Seen.Joins == 5 && Seen.JoinStatus == MtkWlanOk && Seen.PmkidSeen);
    assert(Model->LastAuth[24] == 0 && Model->LastAuth[25] == 0);
    /* Radio off ends the link first and is called again after that. */
    assert(MtkWlanSetRadio(Core, false) == MtkWlanPending && Seen.Left == 2);
    Service(Model, Core);
    assert(Seen.Left == 3 && !Model->LastDeauthProtected && !Model->BssActive);
    assert(MtkWlanSetRadio(Core, false) == MtkWlanOk);

    assert(MtkWlanCoreRelease(Core) == MtkWlanOk && Model->FwOwn);
    assert(MtkWlanCoreStop(Core) == MtkWlanOk && MtkWlanCoreDmaQuiesced(Core) && Model->FwOwn);
    assert(!Model->InterruptEnabled && !Model->DownloadErrors && !Model->OwnViolations &&
           !Model->RangeViolations && !Model->IgnoredCommands && !Seen.Faults);
    assert(Model->IsrClaims && !Model->DisabledArmed && !INT_MSK(Model) && !MtkWlanCoreResetRequested(Core));
    Close(&F);
#undef Seen
}

static void ExerciseOwnTimeout(const uint8_t *Image, size_t Bytes, uint32_t Adie)
{
    FIXTURE F;
    Open(&F, Image, Bytes);
    uint32_t Stage = UINT32_MAX, Detail = UINT32_MAX;
    assert(MtkWlanCoreStart(F.Core, Adie, Image, Bytes, &F.Caps, &Stage, &Detail) == MtkWlanOk);

    MTK_WLAN_SCAN_REQUEST Search = {.ChannelCount = 1, .Channels = {{MtkWlanBand2G, 6}}};
    memset(Search.Bssid, 0xff, sizeof(Search.Bssid));
    F.Model->ScanHold = true;
    assert(MtkWlanScan(F.Core, &Search) == MtkWlanPending);
    assert(MtkWlanCoreRelease(F.Core) == MtkWlanOk && F.Model->FwOwn);

    F.Model->OwnStuck = true;
    assert(MtkWlanCoreAcquire(F.Core) == MtkWlanTimeout);
    const uint32_t Commands = F.Model->Commands;
    assert(MtkWlanCoreStop(F.Core) == MtkWlanTimeout);
    assert(F.Model->Commands == Commands && F.Model->FwOwn && !F.Model->OwnViolations);
    assert(MtkWlanCoreResetRequested(F.Core));
    assert(!F.Model->InterruptEnabled && F.Seen.Faults == 1 && F.Seen.Scans == 1);
    assert(F.Seen.ScanStatus == MtkWlanRemoved && !MtkWlanCoreDmaQuiesced(F.Core));
    assert(!F.Core->Started && F.Core->FirmwareRunning && F.Core->DmaRunning);

    F.Model->OwnStuck = false;
    assert(MtkWlanCoreStop(F.Core) == MtkWlanOk && MtkWlanCoreDmaQuiesced(F.Core));
    Close(&F);
}

static MTK_WLAN_STATUS StartCore(FIXTURE *F, uint32_t Adie, uint32_t *Stage)
{
    uint32_t Detail;
    return MtkWlanCoreStart(F->Core, Adie, F->Model->Image, F->Model->ImageBytes, &F->Caps, Stage, &Detail);
}

/* Scans and joins the AP; Protect asks for management frame protection. */
static void Join(FIXTURE *F, bool Protect)
{
    OBSERVED *Seen = &F->Seen;
    MTK_WLAN_SCAN_REQUEST Search = {0};
    memset(Search.Bssid, 0xff, sizeof(Search.Bssid));
    F->Model->ApRsn = true;
    assert(MtkWlanScan(F->Core, &Search) == MtkWlanPending);
    Service(F->Model, F->Core);
    MTK_WLAN_CONNECT_REQUEST Connect = {
        .Channel = Seen->Ap.Channel, .Ssid = {10, "wlan-model"}, .BeaconInterval = Seen->Ap.BeaconInterval,
        .Capability = Seen->Ap.Capability, .BssIes = Seen->Ies, .BssIeBytes = Seen->Ap.IeBytes,
        .RssiDbm = Seen->Ap.RssiDbm,
        .GroupCipher = MTK_WLAN_CIPHER_CCMP, .PairwiseCipher = MTK_WLAN_CIPHER_CCMP, .Akm = MTK_WLAN_AKM_PSK,
        .ManagementFrameProtection = Protect,
    };
    memcpy(Connect.Bssid, F->Model->ApBssid, 6);
    assert(MtkWlanConnect(F->Core, &Connect) == MtkWlanPending);
    Service(F->Model, F->Core);
}

static void SetGroupKey(FIXTURE *F, uint8_t Index)
{
    const MTK_WLAN_KEY Key = {.Type = MtkWlanKeyGroup, .Index = Index, .Cipher = MTK_WLAN_CIPHER_CCMP, .KeyBytes = 16};
    assert(MtkWlanSetKey(F->Core, &Key) == MtkWlanOk);
}

static void Secure(FIXTURE *F)
{
    MTK_WLAN_KEY Key = {.Type = MtkWlanKeyPairwise, .Cipher = MTK_WLAN_CIPHER_CCMP, .KeyBytes = 16};
    memcpy(Key.Peer, F->Model->ApBssid, 6);
    assert(F->Seen.JoinStatus == MtkWlanOk && MtkWlanSetKey(F->Core, &Key) == MtkWlanOk);
    SetGroupKey(F, 1);
    assert(MtkWlanSetPortOpen(F->Core, true) == MtkWlanOk);
}

static void Beacon(FIXTURE *F)
{
    ModelQueueBeacon(F->Model, F->Model->ApBssid, "wlan-model", F->Model->ApChannel, true, false);
    Service(F->Model, F->Core);
}

/* CAP_PHY_CAP and AP IEs independently gate legacy, HT and VHT negotiation. */
static void ExercisePhyMode(const uint8_t *Image, size_t Bytes, uint32_t Adie,
                            bool HwHt, bool HwVht, uint8_t Channel, uint8_t ApWidth,
                            bool ApHt, bool ApVht, bool ApWmm,
                            MTK_WLAN_PHY ExpectedPhy, uint8_t ExpectedWidth)
{
    FIXTURE F;
    uint32_t Stage = 0;
    Open(&F, Image, Bytes);
    CONN_MODEL *Model = F.Model;
    Model->HwHt = HwHt;
    Model->HwVht = HwVht;
    Model->MaxWidth = HwVht ? 2 : HwHt ? 1 : 0;
    assert(StartCore(&F, Adie, &Stage) == MtkWlanOk && Stage == MtkWlanStageRunning);
    const uint8_t Width = HwVht ? 80 : HwHt ? 40 : 20;
    assert(F.Caps.Ht == HwHt && F.Caps.Vht == HwVht && F.Caps.MaxChannelWidth == Width);
    Model->ApChannel = Channel;
    Model->ApWidth = ApWidth;
    Model->ApHt = ApHt;
    Model->ApVht = ApVht;
    Model->ApWmm = ApWmm;
    Join(&F, false);
    assert(F.Seen.JoinStatus == MtkWlanOk && F.Seen.Phy == ExpectedPhy &&
           F.Seen.ChannelWidth == ExpectedWidth && F.Seen.Qos == ApWmm);
    assert(F.Seen.RequestHt == (ExpectedPhy >= MtkWlanPhyHt));
    assert(F.Seen.RequestVht == (ExpectedPhy == MtkWlanPhyVht));
    assert(F.Seen.RequestWmm == ApWmm);
    if (ApHt && ExpectedPhy >= MtkWlanPhyHt) {
        assert(Model->StaMcs == 0xff && Model->StaAmpdu == 3);
        assert(Model->Rlm[15] == (ExpectedWidth == 80));
    }
    if (ApWmm) {
        const uint16_t VoiceEdca[] = {3, 7, 47, 2};
        assert(Model->WmmCommands == 1 && Model->BssQos == 1 && Model->StaQos == 1);
        assert(!memcmp(Model->Edca[3], VoiceEdca, sizeof(VoiceEdca)));
    } else {
        assert(!Model->WmmCommands && !Model->BssQos && !Model->StaQos);
    }
    if (ApWmm && ExpectedPhy == MtkWlanPhyVht && ExpectedWidth == 80) {
        static const uint8_t Eapol[] = {0x88,0x8e,2,0,0,0};
        Secure(&F);
        const unsigned PowerCommands = Model->PowerCommands;
        assert(MtkWlanSetPowerMode(F.Core, MtkWlanPowerSaveFast) == MtkWlanOk);
        assert(MtkWlanCurrentPowerMode(F.Core) == MtkWlanPowerActive &&
               Model->PowerMode == 0 && Model->PowerCommands == PowerCommands);
        Beacon(&F);
        assert(Model->PmConnected == 1 && Model->DtimPeriod == 2 && Model->PowerMode == 2 &&
               MtkWlanCurrentPowerMode(F.Core) == MtkWlanPowerSaveFast);
        uint8_t Packet[60] = {0};
        Packet[12] = 0x08; Packet[13] = 0x00;
        assert(MtkWlanTransmit(F.Core, Packet, sizeof(Packet), 6U << MTK_WLAN_TID_SHIFT, 70) == MtkWlanOk);
        Service(Model, F.Core);
        assert(Model->LastDataTid == 6 && Model->LastDataQueue == 3);

        MODEL_RX_INFO Rx = {.Control = 0x4288, .Sequence = 0x50, .Qos = true,
                            .Tid = 6, .Security = 4, .Number = 1, .Rssi = -50};
        ModelQueueData(Model, Eapol, sizeof(Eapol), &Rx);
        Service(Model, F.Core);
        assert(F.Seen.RxFlags & MTK_WLAN_RX_EAPOL);
        Rx.Sequence = 0x60; Rx.Number = 2;
        const uint8_t Ip[60] = {[12] = 8};
        ModelQueueData(Model, Ip, sizeof(Ip), &Rx);
        Service(Model, F.Core);
        assert((F.Seen.RxFlags & MTK_WLAN_RX_QOS) &&
               ((F.Seen.RxFlags & MTK_WLAN_TID_MASK) >> MTK_WLAN_TID_SHIFT) == 6);
        const uint32_t QosFlags = MTK_WLAN_RX_QOS | (6U << MTK_WLAN_TID_SHIFT);
        const uint64_t Now = WlanNow(F.Core);
        const unsigned Received = F.Seen.Rx;
        WlanRxBaAdd(F.Core, 6, 100, 64);
        assert(WlanRxBaQueue(F.Core, 6, 102, Ip, sizeof(Ip), QosFlags, false, -50, Now));
        assert(F.Seen.Rx == Received);
        assert(WlanRxBaQueue(F.Core, 6, 100, Ip, sizeof(Ip), QosFlags, false, -50, Now));
        assert(F.Seen.Rx == Received + 1);
        assert(WlanRxBaQueue(F.Core, 6, 101, Ip, sizeof(Ip), QosFlags, false, -50, Now));
        assert(F.Seen.Rx == Received + 3 && F.Core->RxBa[6].Start == 103);
        assert(WlanRxBaQueue(F.Core, 6, 102, Ip, sizeof(Ip), QosFlags, false, -50, Now));
        assert(F.Seen.Rx == Received + 3);

        WlanRxBaAdd(F.Core, 6, 100, 64);
        assert(WlanRxBaQueue(F.Core, 6, 1900, Ip, sizeof(Ip), QosFlags, false, -50, Now));
        assert(F.Core->RxBa[6].Start == 1837 && F.Core->RxBa[6].Count == 1);
        WlanRxBaDrain(F.Core, Now + WLAN_RX_BA_MISS_TIMEOUT_US);
        assert(F.Seen.Rx == Received + 4 && F.Core->RxBa[6].Start == 1901);
        WlanRxBaDelete(F.Core, 6);
        assert(!F.Core->RxBa[6].Active);
        assert(MtkWlanSetPowerMode(F.Core, MtkWlanPowerActive) == MtkWlanOk &&
               Model->PowerMode == 0 && MtkWlanCurrentPowerMode(F.Core) == MtkWlanPowerActive);
    }
    assert(MtkWlanCoreStop(F.Core) == MtkWlanOk);
    Close(&F);
}

/* The number of frames the front end got for one from the AP. */
static unsigned Arrives(FIXTURE *F, const uint8_t *Payload, uint32_t Bytes, MODEL_RX_INFO Info)
{
    const unsigned Before = F->Seen.Rx;
    ModelQueueData(F->Model, Payload, Bytes, &Info);
    Service(F->Model, F->Core);
    return F->Seen.Rx - Before;
}

/* The payload in an 802.3 frame to the AP, flagged like StationTransmit does. */
static MTK_WLAN_STATUS Send(FIXTURE *F, const uint8_t *Payload, uint32_t Bytes)
{
    uint8_t Frame[64];
    memcpy(Frame, F->Model->ApBssid, 6);
    memcpy(Frame + 6, F->Model->Mac, 6);
    memcpy(Frame + 12, Payload, Bytes);
    return MtkWlanTransmit(F->Core, Frame, 12 + Bytes, Payload[0] == 0x88 ? MTK_WLAN_TX_EXEMPT : 0, 40);
}

static unsigned Leaves(FIXTURE *F, uint8_t Type, MODEL_RX_INFO Info)
{
    const unsigned Before = F->Seen.Left;
    ModelPeerLeave(F->Model, Type, 6, &Info);
    Service(F->Model, F->Core);
    assert(F->Seen.Left == Before || (F->Seen.Reason == 6 && F->Seen.LeaveFrame == Type));
    return F->Seen.Left - Before;
}

static const uint8_t Ip[] = {8, 0, 1, 2, 3, 4};
/* EAPOL-Key with the key type bit: pairwise. */
static const uint8_t Handshake[] = {0x88, 0x8e, 2, 3, 0, 3, 2, 0, 0x08};

/* qmUpdateStaRec, qmDequeueTxPacketsFromPerStaQueues: data waits for the
 * firmware's word on the pairwise key and for the radio on the channel, a
 * handshake frame for the channel only. */
static void CheckHold(FIXTURE *F)
{
    ModelAbsence(F->Model, true, 0);
    Service(F->Model, F->Core);
    assert(Send(F, Handshake, sizeof(Handshake)) == MtkWlanBusy && !MtkWlanTransmitSlots(F->Core));
    ModelAbsence(F->Model, false, 0);
    Service(F->Model, F->Core);
    assert(MtkWlanTransmitSlots(F->Core) && Send(F, Handshake, sizeof(Handshake)) == MtkWlanOk);
    F->Model->HoldKeyDone = true;
    Secure(F);
    Service(F->Model, F->Core);
    assert(Send(F, Ip, sizeof(Ip)) == MtkWlanBusy && !MtkWlanTransmitSlots(F->Core));
    assert(Send(F, Handshake, sizeof(Handshake)) == MtkWlanOk);
    assert(Send(F, Ip, sizeof(Ip)) == MtkWlanBusy);
    F->Model->HoldKeyDone = false;
    ModelKeyDone(F->Model);
    Service(F->Model, F->Core);
    const uint32_t Slots = MtkWlanTransmitSlots(F->Core);
    assert(Slots > 2 && Send(F, Ip, sizeof(Ip)) == MtkWlanOk);
    ModelAbsence(F->Model, true, 2);
    Service(F->Model, F->Core);
    assert(MtkWlanTransmitSlots(F->Core) == 2);
    assert(Send(F, Ip, sizeof(Ip)) == MtkWlanOk && Send(F, Handshake, sizeof(Handshake)) == MtkWlanOk);
    Service(F->Model, F->Core);
    assert(!MtkWlanTransmitSlots(F->Core) && Send(F, Ip, sizeof(Ip)) == MtkWlanBusy);
    ModelAbsence(F->Model, false, 0);
    Service(F->Model, F->Core);
    assert(MtkWlanTransmitSlots(F->Core) == Slots && Send(F, Ip, sizeof(Ip)) == MtkWlanOk);
    Service(F->Model, F->Core);
}

/* nic_rxd_v1_sanity_check, nicRxIsDuplicateFrame, nicRxDefragMPDU,
 * qmHandleRxReplay and secCheckRxEapolPacketEncryption. */
static void CheckReceive(FIXTURE *F)
{
    static const uint8_t More[] = {5, 6, 7}, Last[] = {8};
    static const uint8_t Whole[] = {8, 0, 1, 2, 3, 4, 5, 6, 7, 8};
    MODEL_RX_INFO Data = {.Control = FC_DATA | FC_PROTECTED, .Sequence = 0x20, .Security = 4, .Number = 9};
    assert(Arrives(F, Ip, sizeof(Ip), Data) == 1 && F->Seen.RxBytes == 18 && !F->Seen.RxFlags);
    Data.Control |= FC_RETRY;
    assert(!Arrives(F, Ip, sizeof(Ip), Data));
    Data.Sequence = 0x30;
    assert(Arrives(F, Ip, sizeof(Ip), Data) == 1 && !Arrives(F, Ip, sizeof(Ip), Data));
    Data.Control &= ~FC_RETRY;

    /* In the clear once the keys are there: EAPOL only. */
    Data.Sequence = 0x40;
    Data.Flags = FLAG_MISMATCH;
    assert(!Arrives(F, Ip, sizeof(Ip), Data) && Arrives(F, Eapol, sizeof(Eapol), Data) == 1);
    assert(!Arrives(F, Ip, sizeof(Ip), Open802) && Arrives(F, Eapol, sizeof(Eapol), Open802) == 1);
    static const uint16_t Refused[] = {0x0001, 0x0002, 0x0010, 0x0200, 0x1000, 0x2000};
    for (unsigned Index = 0; Index < sizeof(Refused) / sizeof(Refused[0]); ++Index) {
        Data.Flags = Refused[Index];
        assert(!Arrives(F, Ip, sizeof(Ip), Data));
    }

    /* The AP renews the pairwise key under the old one, and so does the
     * station (fgIsEapEncrypt). */
    assert(Send(F, Handshake, sizeof(Handshake)) == MtkWlanOk && !F->Model->LastDataProtected);
    Data.Flags = 0;
    assert(Arrives(F, Eapol, sizeof(Eapol), Data) == 1);
    assert(Send(F, Handshake, sizeof(Handshake)) == MtkWlanOk && F->Model->LastDataProtected);

    /* Three fragments; then one with a packet number missing, one that
     * comes too late, and a group fragment. */
    for (unsigned Case = 0; Case < 4; ++Case) {
        Data = (MODEL_RX_INFO){.Control = FC_DATA | FC_PROTECTED | FC_MORE, .Sequence = (uint16_t)(0x50 + 16 * Case),
                               .Flags = FLAG_FRAGMENT, .Security = 4, .Number = 100, .Group = Case == 3};
        assert(!Arrives(F, Ip, sizeof(Ip), Data));
        if (Case == 3)
            break;
        ++Data.Sequence;
        Data.Number += Case == 1 ? 2 : 1;
        assert(!Arrives(F, More, sizeof(More), Data));
        if (Case == 2)
            ModelAdvance(F->Model, UINT64_C(4096) * 1024);
        ++Data.Sequence;
        ++Data.Number;
        Data.Control &= ~FC_MORE;
        assert(Arrives(F, Last, sizeof(Last), Data) == (Case == 0));
        if (Case == 0)
            assert(F->Seen.RxBytes == 12 + sizeof(Whole) && !memcmp(F->Seen.RxFrame + 12, Whole, sizeof(Whole)));
    }

    /* Group frames: the packet number of each key only grows. */
    Data = (MODEL_RX_INFO){.Control = FC_DATA | FC_PROTECTED, .Security = 4, .KeyId = 1, .Number = 0x100000005, .Group = true};
    assert(Arrives(F, Ip, sizeof(Ip), Data) == 1 && !Arrives(F, Ip, sizeof(Ip), Data));
    Data.Number = 6;
    assert(!Arrives(F, Ip, sizeof(Ip), Data));
    Data.KeyId = 2;
    assert(Arrives(F, Ip, sizeof(Ip), Data) == 1);
    SetGroupKey(F, 1);
    Data.KeyId = 1;
    assert(Arrives(F, Ip, sizeof(Ip), Data) == 1);
}

/* halRxReceiveRFBs: what finds no room stays in the ring, and a scan ends
 * only after the beacon that waits there. Events have a ring of their own. */
static void CheckRoom(FIXTURE *F)
{
    OBSERVED *Seen = &F->Seen;
    MODEL_RX_INFO Data = {.Control = FC_DATA | FC_PROTECTED, .Sequence = 0x400, .Security = 4, .Number = 1};
    MTK_WLAN_SCAN_REQUEST Search = {.ChannelCount = 1, .Channels = {{MtkWlanBand2G, 6}}};
    memset(Search.Bssid, 0xff, sizeof(Search.Bssid));
    const unsigned Rx = Seen->Rx, Bss = Seen->Bss, Scans = Seen->Scans, Quality = Seen->Quality;
    Seen->RxLimit = Rx + 32;
    for (unsigned Index = 0; Index < 60; ++Index, Data.Sequence += 16)
        ModelQueueData(F->Model, Ip, sizeof(Ip), &Data);
    Idle(F->Model, F->Core, 110);
    assert(Seen->Rx == Rx + 32 && Seen->Quality > Quality);
    assert(MtkWlanScan(F->Core, &Search) == MtkWlanPending);
    Service(F->Model, F->Core);
    assert(Seen->Rx == Rx + 32 && Seen->Bss == Bss && Seen->Scans == Scans);
    Seen->RxLimit = 0;
    assert(MtkWlanCoreService(F->Core, 0) == MtkWlanOk);
    assert(Seen->Rx == Rx + 60 && Seen->Bss == Bss + 1 && Seen->Scans == Scans + 1);
}

static void ExerciseLink(const uint8_t *Image, size_t Bytes, uint32_t Adie)
{
    FIXTURE F;
    uint32_t Stage = 0;
    /* The firmware does not know a command: event 0xfe. */
    Open(&F, Image, Bytes);
    F.Model->UnknownCid = 0x8a;
    assert(StartCore(&F, Adie, &Stage) == MtkWlanUnsupported && Stage == MtkWlanStageCapability);
    Close(&F);
    Open(&F, Image, Bytes);
    CONN_MODEL *Model = F.Model;
    MTK_WLAN_CORE *Core = F.Core;
#define Seen F.Seen
    Model->OwnStuck = true;
    const uint64_t Before = Model->NowUs;
    assert(StartCore(&F, Adie, &Stage) == MtkWlanTimeout && Stage == MtkWlanStageDriverOwn);
    assert(MtkWlanCoreResetRequested(Core) && Model->NowUs - Before >= 2000000);
    Model->OwnStuck = false;
    assert(StartCore(&F, Adie, &Stage) == MtkWlanOk);

    /* 5 GHz: OFDM PHY and short slots whatever the capability says. */
    Model->ApChannel = 36;
    Model->ApCapability = 0x0001;
    Join(&F, false);
    assert(Seen.JoinStatus == MtkWlanOk && Model->Rlm[1] == 2 && Model->Rlm[2] == 36 && Model->Rlm[14] == 1);
    assert(Model->BssPhy == 3 && Model->BssPhySet == 8 && Model->StaPhySet == 8 && !Model->Rlm[4] && !Model->Rlm[13]);
    assert(Leaves(&F, 0xa0, Open802) == 1);

    /* 2.4 GHz: protection and Barker preamble while old stations are near;
     * a beacon that changes this reaches the firmware once. */
    Model->ApChannel = 6;
    Model->ApCapability = 0x0421;
    Model->ApErp = 0x06;
    Join(&F, false);
    assert(Model->BssPhy == 1 && Model->BssPhySet == 3 && Model->StaPhySet == 3);
    assert(Model->Rlm[1] == 1 && Model->Rlm[4] == 1 && !Model->Rlm[13] && Model->Rlm[14] == 1);
    /* The wanted power mode waits for the first beacon after the port. */
    assert(MtkWlanSetPowerMode(Core, MtkWlanPowerActive) == MtkWlanOk);
    CheckHold(&F);
    assert(!Model->PowerCommands);
    Beacon(&F);
    assert(Model->PmConnected == 1 && !Model->PowerCommands && Model->PowerMode == 0 && !Model->RlmCommands);
    assert(MtkWlanSetPowerMode(Core, MtkWlanPowerSaveFast) == MtkWlanOk && Model->PowerMode == 2);
    assert(MtkWlanSetPowerMode(Core, MtkWlanPowerSaveFast) == MtkWlanOk && Model->PowerCommands == 1);
    Model->ApErp = 0;
    Beacon(&F);
    assert(Model->RlmCommands == 1 && !Model->Rlm[4] && Model->Rlm[13] == 1 && Model->Rlm[14] == 1);
    Model->ApCapability = 0x0021;
    Beacon(&F);
    Beacon(&F);
    assert(Model->RlmCommands == 2 && Model->Rlm[13] == 1 && !Model->Rlm[14]);

    CheckReceive(&F);
    CheckRoom(&F);

    /* Unanswered commands fail alone; three in a row mean a dead chip. */
    Model->DropCid = 0x81;
    Idle(Model, Core, 130);
    Model->DropCid = 0;
    const unsigned Answers = Seen.Quality;
    Idle(Model, Core, 100);
    assert(!Seen.Faults && Seen.Quality > Answers);

    /* nicRxProcessMgmtPacket: an ICV error is the only bad flag. */
    assert(!Leaves(&F, 0xc0, (MODEL_RX_INFO){.Flags = 0x0010}));
    assert(Leaves(&F, 0xc0, (MODEL_RX_INFO){.Flags = 0x0208, .Group = true}) == 1);

    /* saaFsmStaState2HandleRxDeauth: while the association request is out,
     * only reason 2 counts, afterwards every one. */
    unsigned Joins = Seen.Joins;
    Model->AssocStatus = UINT16_MAX;            /* no response */
    Join(&F, false);
    assert(!Leaves(&F, 0xc0, Open802) && Seen.Joins == Joins);
    ModelPeerLeave(Model, 0xc0, 2, &Open802);
    Service(Model, Core);
    assert(Seen.Joins == Joins + 1 && Seen.JoinStatus == MtkWlanDeviceError && Seen.JoinPhase == MtkWlanPhaseAssociation);
    Model->AssocStatus = 30;
    Join(&F, false);
    assert(Seen.Joins == Joins + 2 && Seen.JoinStatus != MtkWlanOk && Seen.Code == 30);
    Model->AssocStatus = 0;
    Model->DropCid = 0x13;                      /* no EVENT_ID_ACTIVATE_STA_REC */
    Join(&F, false);
    assert(Seen.Joins == Joins + 2 && !Leaves(&F, 0xa0, Open802) && Seen.Joins == Joins + 3);
    Join(&F, false);
    Idle(Model, Core, 17);
    assert(Seen.Joins == Joins + 3);
    Idle(Model, Core, 3);
    assert(Seen.Joins == Joins + 4 && Seen.JoinStatus == MtkWlanTimeout && !Seen.Faults);
    Model->DropCid = 0;

    /* Protected management frames: an unprotected deauthentication starts an
     * SA Query (rsnStartSaQuery), a group one without its MIC is nothing. */
    Join(&F, true);
    Secure(&F);
    const MODEL_RX_INFO Secured = {.Control = FC_PROTECTED};
    assert(!Leaves(&F, 0xc0, Open802) && Model->SaQueries == 1);
    Idle(Model, Core, 40);
    assert(Model->SaQueries == 1 && MtkWlanTransmitSlots(Core));
    assert(!Leaves(&F, 0xa0, (MODEL_RX_INFO){.Flags = FLAG_MISMATCH, .Group = true}) && Model->SaQueries == 1);
    ModelPeerSaQuery(Model, 0, 0x1234, &Open802);
    Service(Model, Core);
    assert(!Model->SaResponses);
    ModelPeerSaQuery(Model, 0, 0x1234, &Secured);
    Service(Model, Core);
    assert(Model->SaResponses == 1 && Model->LastSaId == 0x1234);
    /* An answer in the clear is none. */
    Model->ApDeaf = true;
    const unsigned Left = Seen.Left;
    assert(!Leaves(&F, 0xc0, Open802) && Model->SaQueries == 2);
    ModelPeerSaQuery(Model, 1, Model->LastSaId, &Open802);
    Idle(Model, Core, 27);
    assert(Seen.Left == Left);
    Idle(Model, Core, 7);
    assert(Seen.Left == Left + 1 && Seen.Reason == 6 && !Seen.LeaveFrame && Model->SaQueries == 7);
    Model->ApDeaf = false;
    Join(&F, true);
    Secure(&F);
    assert(Leaves(&F, 0xc0, Secured) == 1);

    /* nicBeaconTimeoutFilterPolicy: lost beacons alone do not count while
     * data arrived in the last 2 s, more than -76 dBm strong or whatever the
     * firmware asks for. */
    static const struct { int8_t Rssi; uint8_t Threshold; unsigned Ticks; bool Lost; } Losses[] = {
        {-75, 0, 17, false}, {-76, 0, 0, true}, {-60, 100, 0, true}, {-61, 97, 0, false}, {-60, 0, 20, true},
    };
    for (unsigned Case = 0; Case < sizeof(Losses) / sizeof(Losses[0]); ++Case) {
        Join(&F, false);
        const unsigned Gone = Seen.Left;
        assert(Arrives(&F, Eapol, sizeof(Eapol),
                       (MODEL_RX_INFO){.Control = FC_DATA, .Sequence = 0x10, .Rssi = Losses[Case].Rssi}) == 1);
        Idle(Model, Core, Losses[Case].Ticks);
        ModelBeaconLoss(Model, Losses[Case].Threshold);
        Service(Model, Core);
        assert(Seen.Left == Gone + Losses[Case].Lost && Model->BssConnected == !Losses[Case].Lost);
        assert(!Losses[Case].Lost || (Seen.Reason == 4 && !Seen.LeaveFrame));
        assert(Losses[Case].Lost || Leaves(&F, 0xc0, Open802) == 1);
    }

    /* halProcessToken: the firmware keeps the token of a frame until its MSDU
     * report, the link it was sent on or not. */
    const unsigned Reported = Seen.Tx;
    Model->HoldTxReports = true;
    for (unsigned Link = 0; Link < 2; ++Link) {
        Join(&F, false);
        Secure(&F);
        Service(Model, Core);
        assert(Send(&F, Ip, sizeof(Ip)) == MtkWlanOk);
        Service(Model, Core);
        assert(Link || Leaves(&F, 0xc0, Open802) == 1);
    }
    assert(Seen.Tx == Reported && Model->HeldCount == 2 && Model->HeldTokens[0] != Model->HeldTokens[1]);
    Model->HoldTxReports = false;
    ModelReleaseTokens(Model);
    Service(Model, Core);
    assert(Seen.Tx == Reported + 2 && Leaves(&F, 0xc0, Open802) == 1);

    /* AIS_STATE_DISCONNECTING: the frame waits for the channel. */
    Join(&F, false);
    ModelAbsence(Model, true, 4);
    Service(Model, Core);
    const unsigned Sent = Model->DeauthFrames, Stayed = Seen.Left;
    assert(MtkWlanDisconnect(Core, 3) == MtkWlanPending);
    Idle(Model, Core, 5);
    assert(Model->DeauthFrames == Sent && Seen.Left == Stayed);
    ModelAbsence(Model, false, 0);
    Service(Model, Core);
    assert(Model->DeauthFrames == Sent + 1 && Seen.Left == Stayed + 1);
    /* 100 ms for the TX status, 1 s during a scan. */
    for (unsigned Scanning = 0; Scanning < 2; ++Scanning) {
        Join(&F, false);
        Secure(&F);
        Model->HoldTxStatus = Model->ScanHold = true;
        MTK_WLAN_SCAN_REQUEST Search = {0};
        assert(!Scanning || MtkWlanScan(Core, &Search) == MtkWlanPending);
        const unsigned Gone = Seen.Left;
        assert(MtkWlanDisconnect(Core, 3) == MtkWlanPending && MtkWlanDisconnect(Core, 3) == MtkWlanPending);
        Service(Model, Core);
        assert(Seen.Left == Gone && !MtkWlanTransmitSlots(Core) && MtkWlanScan(Core, &Search) == MtkWlanBusy);
        Idle(Model, Core, Scanning ? 8 : 1);
        assert(Seen.Left == Gone + !Scanning);
        Idle(Model, Core, 2);
        assert(Seen.Left == Gone + 1 && Seen.Reason == 3 && !Seen.LeaveFrame);
        assert(MtkWlanScanAbort(Core) == MtkWlanOk);
        Model->HoldTxStatus = Model->ScanHold = false;
    }

    Join(&F, false);
    Secure(&F);
    Model->DropCid = 0x81;
    for (unsigned Tick = 0; Tick < 350 && !Seen.Faults; ++Tick) {
        ModelAdvance(Model, 100000);
        MtkWlanCoreTick(Core);
    }
    assert(Seen.Faults == 1 && MtkWlanCoreResetRequested(Core));
    assert(MtkWlanCoreStop(Core) == MtkWlanOk && !Model->OwnViolations && !Model->RangeViolations);
    assert(Model->ScatterPackets + Model->Commands > 256);      /* the sequence number wrapped */
    Close(&F);
#undef Seen
}

/* kalWaitRxDmaDone: the DONE bit may follow the ring index late. What the
 * service does not wait for is left to the tick, as no interrupt follows,
 * and after three seconds the chip is reset (RST_WFDMA_RX_TIMEOUT). */
static void ExerciseLateDescriptor(const uint8_t *Image, size_t Bytes, uint32_t Adie)
{
    static const uint32_t Lags[] = {30, 5000, UINT32_MAX};
    const MTK_WLAN_SCAN_REQUEST Search = {0};
    FIXTURE F;
    uint32_t Stage = 0;
    Open(&F, Image, Bytes);
    assert(StartCore(&F, Adie, &Stage) == MtkWlanOk);
    for (unsigned Case = 0; Case < 3; ++Case) {
        F.Seen.Bss = F.Seen.Scans = 0;
        F.Model->DoneLagUs = Lags[Case];                        /* the beacon's */
        assert(MtkWlanScan(F.Core, &Search) == MtkWlanPending);
        assert(MtkWlanCoreService(F.Core, ModelTakeInterrupt(F.Model)) == MtkWlanOk);
        assert(F.Seen.Bss == !Case && F.Seen.Scans == !Case && (!Case || !ModelLineAsserted(F.Model)));
        ModelAdvance(F.Model, 100000);
        MtkWlanCoreTick(F.Core);
        assert(F.Seen.Bss == (Case < 2) && F.Seen.Scans == (Case < 2));
    }
    for (unsigned Tick = 0; Tick < 40 && !F.Seen.Faults; ++Tick) {
        assert(Tick < 30);
        ModelAdvance(F.Model, 100000);
        MtkWlanCoreTick(F.Core);
        assert(!F.Seen.Faults || Tick > 26);
    }
    assert(F.Seen.Faults == 1 && MtkWlanCoreResetRequested(F.Core));
    /* The stop ends the scan and sends nothing but the power-off. */
    const uint32_t Commands = F.Model->Commands;
    assert(MtkWlanCoreStop(F.Core) == MtkWlanOk && F.Seen.Scans == 1);
    assert(F.Model->Commands == Commands + 1 && F.Model->NicPowerOff == 1);
    Close(&F);
}

/* GSIV 441 protocol with MtkConn: its ISR masks WPDMA_INT_MSK and acks
 * WPDMA_INT_STA; the core clears MCU2HOST_SW_INT_STA, services the rings and
 * re-arms, but never while it is not started or after a fault; the stop masks
 * before it asks the owner to disconnect. */
static void ExerciseInterruptProtocol(const uint8_t *Image, size_t Bytes, uint32_t Adie)
{
    FIXTURE F;
    Open(&F, Image, Bytes);
    CONN_MODEL *Model = F.Model;
    MTK_WLAN_CORE *Core = F.Core;

    // Not started: a service touches nothing and arms nothing.
    assert(MtkWlanCoreService(Core, 1) == MtkWlanNotReady && !INT_MSK(Model));

    MTK_WLAN_CAPABILITIES Caps;
    uint32_t Stage = UINT32_MAX, Detail = UINT32_MAX;
    assert(MtkWlanCoreStart(Core, Adie, Image, Bytes, &Caps, &Stage, &Detail) == MtkWlanOk);
    assert(Detail != UINT32_MAX);
    assert(Model->InterruptEnabled && INT_MSK(Model) == ARMED);
    // A completion latched while the front end is not yet running: the ISR
    // masks, and the line stays low until the first service.
    Model->InterruptPending |= 1U;
    assert(ModelLineAsserted(Model));
    uint32_t Status = ModelTakeInterrupt(Model);
    assert(Status && Model->IsrClaims == 1 && !INT_MSK(Model) && !ModelLineAsserted(Model));
    // Masked, the line stays low however long the service takes.
    assert(!ModelTakeInterrupt(Model) && Model->IsrClaims == 1);
    assert(MtkWlanCoreService(Core, Status) == MtkWlanOk && INT_MSK(Model) == ARMED);
    assert(!ModelLineAsserted(Model));

    // A claim that latched no status bit is serviced and re-armed too.
    INT_MSK(Model) = 0;
    assert(MtkWlanCoreService(Core, 0) == MtkWlanOk && INT_MSK(Model) == ARMED);

    // Firmware error report (SER): MCU2HOST_SW_INT_STA holds WPDMA_INT_STA
    // bit 29, so acking WPDMA_INT_STA alone cannot drop the line.
    Model->SoftwareStatus = 0x4;
    assert(ModelLineAsserted(Model));
    Status = ModelTakeInterrupt(Model);
    assert((Status & (1U << 29)) && !INT_MSK(Model) && !ModelLineAsserted(Model));
    assert(!ModelTakeInterrupt(Model) && Model->IsrClaims == 2);
    assert(MtkWlanCoreService(Core, Status) == MtkWlanDeviceError && F.Seen.Faults == 1);
    // The core cleared the source but stays masked while faulted.
    assert(!Model->SoftwareStatus && !INT_MSK(Model) && !ModelLineAsserted(Model));
    assert(MtkWlanCoreService(Core, Status) == MtkWlanDeviceError && !INT_MSK(Model));

    // The stop masks at WFDMA before it disconnects GSIV 441.
    INT_MSK(Model) = ARMED;
    assert(MtkWlanCoreStop(Core) == MtkWlanOk && MtkWlanCoreDmaQuiesced(Core));
    assert(!Model->InterruptEnabled && !Model->DisabledArmed && !INT_MSK(Model));
    assert(!Model->OwnViolations && !Model->RangeViolations && F.Seen.Faults == 1);
    assert(MtkWlanCoreResetRequested(Core));
    Close(&F);
}

static void ExerciseNvram(const uint8_t *Image, size_t Bytes, uint32_t Adie)
{
    uint8_t Nvram[MTK_WLAN_NVRAM_BYTES];
    for (uint32_t Index = 0; Index < sizeof(Nvram); ++Index)
        Nvram[Index] = (uint8_t)(Index * 29U + 11U);
    FIXTURE F;
    OpenWithNvram(&F, Image, Bytes, Nvram);
    MTK_WLAN_CORE *Core = F.Core;
    CONN_MODEL *Model = F.Model;
    MTK_WLAN_CAPABILITIES Caps;
    uint32_t Stage = UINT32_MAX, Detail = UINT32_MAX;
    assert(MtkWlanCoreStart(Core, Adie, Image, Bytes, &Caps, &Stage, &Detail) == MtkWlanOk);
    static const uint8_t StartCommands[] = {0x8a, 0x02, 0x0f, 0x0f, 0x48, 0x28, 0x0a, 0xc1};
    assert(Model->Commands == sizeof(StartCommands) && Model->NvramCommands == 1 &&
           Model->NvramBytes == MTK_WLAN_NVRAM_BYTES &&
           !memcmp(Model->Nvram, Nvram, sizeof(Nvram)));
    for (unsigned Index = 0; Index < sizeof(StartCommands); ++Index)
        assert(Model->CommandLog[Index] == StartCommands[Index]);
    assert(MtkWlanCoreStop(Core) == MtkWlanOk && MtkWlanCoreDmaQuiesced(Core));
    Close(&F);
}

static void ExerciseFwdlFailureDiag(const uint8_t *Image, size_t Bytes, uint32_t Adie)
{
    FIXTURE F;
    Open(&F, Image, Bytes);
    CONN_MODEL *Model = F.Model;
    MTK_WLAN_CORE *Core = F.Core;
    Model->DropInitEvent = true;

    MTK_WLAN_CAPABILITIES Caps;
    uint32_t Stage = UINT32_MAX, Detail = UINT32_MAX;
    assert(MtkWlanCoreStart(Core, Adie, Image, Bytes, &Caps, &Stage, &Detail) == MtkWlanTimeout);
    assert(Stage == MtkWlanStageFirmwareDownload && Detail == 1U);
    assert(Model->FwdlFailureDiagCalls == 1U);
    const MTK_WLAN_FWDL_DIAG *Diag = &Model->FwdlFailureDiag;
    assert(Diag->Magic == MTK_WLAN_FWDL_DIAG_MAGIC &&
           Diag->Version == MTK_WLAN_FWDL_DIAG_VERSION && Diag->Bytes == sizeof(*Diag) &&
           Diag->Valid == 1U && Diag->Stage == Stage && Diag->Status == MtkWlanTimeout &&
           Diag->Detail == Detail && Diag->DmaRunning == 1U && Diag->DriverOwn == 1U &&
           Diag->InterruptOn == 0U);
    assert(Diag->TxCount > 1U && Diag->RxCount > 1U &&
           Diag->TxDescValid == 1U && Diag->TxDescIndex < Diag->TxCount &&
           Diag->RxDescValid == 1U && Diag->RxDescIndex == Diag->RxNext &&
           Diag->CapturedUs != 0);
    /* The snapshot retained the active DMA state across CoreStart's unwind. */
    assert(Diag->DmaRunning == 1U);

    /* The engine that reports busy forever is stopped by the resets, and a
     * failed download has the chip reset (GL_DEFAULT_RESET_TRIGGER). */
    assert(MtkWlanCoreResetRequested(Core) && MtkWlanCoreDmaQuiesced(Core));
    Model->DmaStuckBusy = true;
    assert(MtkWlanCoreStart(Core, Adie, Image, Bytes, &Caps, &Stage, &Detail) == MtkWlanTimeout);
    assert(Stage == MtkWlanStageFirmwareDownload && MtkWlanCoreDmaQuiesced(Core));

    /* Without AXI sleep protection stock pulses the HIF reset, too, and then
     * resets the chip: the rings are never programmed. */
    const unsigned HifResets = Model->HifResetWrites;
    assert(HifResets != 0);
    Model->SleepProtectStuck = true;
    assert(MtkWlanCoreStart(Core, Adie, Image, Bytes, &Caps, &Stage, &Detail) == MtkWlanDeviceError);
    assert(Stage == MtkWlanStageDmaInit && Model->HifResetWrites > HifResets);
    assert(MtkWlanCoreResetRequested(Core) && MtkWlanCoreDmaQuiesced(Core));
    Close(&F);
}

static void ExerciseNextTickSchedule(const uint8_t *Image, size_t Bytes, uint32_t Adie)
{
    FIXTURE F;
    Open(&F, Image, Bytes);
    MTK_WLAN_CAPABILITIES Caps;
    uint32_t Stage = 0, Detail = 0;
    assert(MtkWlanCoreStart(F.Core, Adie, Image, Bytes, &Caps, &Stage, &Detail) == MtkWlanOk);
    MTK_WLAN_CORE *Core = F.Core;
    CONN_MODEL *Model = F.Model;
    const uint64_t Now = Model->NowUs;
    assert(MtkWlanCoreNextTickDueUs(Core) == 0U);

    Core->Pending[0].Busy = true;
    Core->Pending[0].DeadlineUs = Now + UINT64_C(1234567);
    assert(MtkWlanCoreNextTickDueUs(Core) == Now + UINT64_C(1234567));
    Core->Pending[0].Busy = false;

    Core->Scanning = true;
    Core->ScanDeadlineUs = Now + UINT64_C(1500000);
    assert(MtkWlanCoreNextTickDueUs(Core) == Now + UINT64_C(1500000));
    Core->Scanning = false;
    Core->ScanDeadlineUs = 0;

    Core->Link = WlanLinkConnected;
    Core->PortOpen = true;
    Core->QualityDueUs = Now + UINT64_C(999999);
    assert(MtkWlanCoreNextTickDueUs(Core) == Now + UINT64_C(999999));
    Core->QualityDueUs = 0;
    assert(MtkWlanCoreNextTickDueUs(Core) == Now);

    Core->PortOpen = false;
    Core->Link = WlanLinkIdle;
    Core->SaQueries = 1U;
    Core->SaQueryDueUs = Now + UINT64_C(512345);
    assert(MtkWlanCoreNextTickDueUs(Core) == Now + UINT64_C(512345));
    Core->SaQueries = 0U;
    Core->SaQueryDueUs = 0;

    Core->RxBa[0].Active = true;
    Core->RxBa[0].GapDeadlineUs = Now + UINT64_C(199999);
    assert(MtkWlanCoreNextTickDueUs(Core) == Now + UINT64_C(199999));
    Core->RxBa[0].Active = false;
    Core->RxBa[0].GapDeadlineUs = 0;

    Core->Rings[WlanRingRxData].LateUs = 1U;
    assert(MtkWlanCoreNextTickDueUs(Core) == Now + UINT64_C(100000));
    Core->Rings[WlanRingRxData].LateUs = 0U;
    assert(MtkWlanCoreNextTickDueUs(Core) == 0U);
    assert(MtkWlanCoreStop(Core) == MtkWlanOk);
    Close(&F);
}

int main(int Argc, char **Argv)
{
    assert(Argc == 3);
    for (int Index = 1; Index < Argc; ++Index) {
        FILE *File = fopen(Argv[Index], "rb");
        assert(File && fseek(File, 0, SEEK_END) == 0);
        long Bytes = ftell(File);
        assert(Bytes > 0 && fseek(File, 0, SEEK_SET) == 0);
        uint8_t *Image = malloc((size_t)Bytes);
        assert(Image && fread(Image, 1, (size_t)Bytes, File) == (size_t)Bytes);
        fclose(File);
        Exercise(Image, (size_t)Bytes, Index == 1 ? 0x6631 : 0x6635);
        ExerciseOwnTimeout(Image, (size_t)Bytes, Index == 1 ? 0x6631 : 0x6635);
        ExerciseNvram(Image, (size_t)Bytes, Index == 1 ? 0x6631 : 0x6635);
        ExerciseLink(Image, (size_t)Bytes, Index == 1 ? 0x6631 : 0x6635);
        ExerciseLateDescriptor(Image, (size_t)Bytes, Index == 1 ? 0x6631 : 0x6635);
        ExerciseFwdlFailureDiag(Image, (size_t)Bytes, Index == 1 ? 0x6631 : 0x6635);
        ExerciseInterruptProtocol(Image, (size_t)Bytes, Index == 1 ? 0x6631 : 0x6635);
        ExerciseNextTickSchedule(Image, (size_t)Bytes, Index == 1 ? 0x6631 : 0x6635);
        const uint32_t Adie = Index == 1 ? 0x6631 : 0x6635;
        ExercisePhyMode(Image, (size_t)Bytes, Adie, false, false, 1, 20,
                        false, false, false, MtkWlanPhyErp, 20);
        ExercisePhyMode(Image, (size_t)Bytes, Adie, true, true, 6, 40,
                        true, false, true, MtkWlanPhyHt, 20);
        ExercisePhyMode(Image, (size_t)Bytes, Adie, true, false, 36, 40,
                        true, false, true, MtkWlanPhyHt, 40);
        ExercisePhyMode(Image, (size_t)Bytes, Adie, true, true, 36, 80,
                        true, true, true, MtkWlanPhyVht, 80);
        free(Image);
    }
    puts("MtkWlan station: both firmware images, start commands, scan and its timeout, radio off, join retries, WPA2/EAPOL, WPA3 SAE forwarding/PMF, key cleanup, and TX passed");
    puts("MtkWlan link: 5 GHz and ERP parameters, power mode, held data, duplicates, replays, fragments, EAPOL protection, refused joins, SA Query, beacon loss, deauthentication status, command timeouts and late descriptors passed");
    puts("MtkWlan Wi-Fi 5: legacy fallback, HT20/40, VHT80, WMM, block ack, large sequence gaps, and DTIM gating passed");
    puts("MtkWlan NVRAM: optional CID 0x48 in stock order, exact synthetic payload, no command when input is absent, and 0x7f000 DMA layout within 6 MiB passed");
    puts("MtkWlan ownership: failed LPCTL acquire completes software requests without touching firmware-owned registers passed");
    puts("MtkWlan GSIV 441: owner ISR masks WPDMA_INT_MSK, service re-arms, SER fault and stop stay masked passed");
    return 0;
}
