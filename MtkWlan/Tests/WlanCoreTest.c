/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "ModelFirmware.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    unsigned Bss, Scans, Joins, Left, Rx, Tx, Faults, Sae;
    bool PmkidSeen, ExpectPmkid;
    uint8_t Ies[256];
    MTK_WLAN_BSS_REPORT Ap;
    MTK_WLAN_STATUS ScanStatus, JoinStatus;
    MTK_WLAN_PHASE JoinPhase;
    uint16_t Reason, Aid;
    uint32_t TxCookie;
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
    if (Result->Status == MtkWlanOk) {
        assert(Result->RequestBytes >= 28 && Result->RequestFrame[0] == (Seen->ExpectPmkid ? 0x20 : 0));
        assert(Result->ResponseBytes >= 30 && Result->ResponseFrame[0] == (Seen->ExpectPmkid ? 0x30 : 0x10));
        if (Seen->ExpectPmkid)
            assert(!memcmp(Result->RequestFrame + 28, Seen->Ap.Bssid, MTK_WLAN_ETH_ALEN));
        for (uint16_t Offset = Seen->ExpectPmkid ? 34 : 28; Offset + 2 <= Result->RequestBytes;) {
            const uint8_t *Ie = Result->RequestFrame + Offset;
            uint16_t Next = (uint16_t)(2U + Ie[1]);
            if (Next > Result->RequestBytes - Offset) break;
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

static void Left(void *Context, uint16_t Reason, bool Local)
{
    OBSERVED *Seen = Context;
    Seen->Reason = Reason;
    ++Seen->Left;
}

static void Receive(void *Context, const uint8_t *Frame, uint32_t Bytes, uint32_t Flags)
{
    OBSERVED *Seen = Context;
    assert(Bytes == 18 && Frame[12] == 0x88 && Frame[13] == 0x8e);
    assert(Flags == (MTK_WLAN_RX_EAPOL | MTK_WLAN_RX_UNPROTECTED));
    ++Seen->Rx;
}

static void Transmitted(void *Context, uint32_t Cookie, MTK_WLAN_STATUS Status)
{
    OBSERVED *Seen = Context;
    assert(Status == MtkWlanOk);
    Seen->TxCookie = Cookie;
    ++Seen->Tx;
}

static void Quality(void *Context, int8_t Rssi, uint32_t Rate) {}

static void Fault(void *Context, MTK_WLAN_STATUS Status, uint32_t Stage, uint32_t Detail)
{
    OBSERVED *Seen = Context;
    fprintf(stderr, "WLAN model fault %u, stage %u, detail %#x\n", Status, Stage, Detail);
    ++Seen->Faults;
}

static void Service(CONN_MODEL *Model, MTK_WLAN_CORE *Core)
{
    for (unsigned Round = 0; Round < 10; ++Round) {
        const uint32_t Status = ModelTakeInterrupt(Model);
        if (Status)
            assert(MtkWlanCoreService(Core, Status) == MtkWlanOk);
        ModelAdvance(Model, 1000);
        MtkWlanCoreTick(Core);
    }
}

static void Exercise(const uint8_t *Image, size_t Bytes, uint32_t Adie)
{
    CONN_MODEL *Model = calloc(1, sizeof(*Model));
    MTK_WLAN_CORE *Core = calloc(1, MtkWlanCoreBytes());
    const uint32_t DmaBytes = MtkWlanCoreDmaBytes(), EmiOffset = 0x2f0000U;
    uint8_t *Dma = aligned_alloc(4096, (DmaBytes + 4095U) & ~4095U);
    uint8_t *Emi = calloc(1, 0x400000 - EmiOffset);
    assert(Model && Core && Dma && Emi);
    memset(Dma, 0, DmaBytes);
    ModelInit(Model, Dma, 0x80000000U, DmaBytes, Emi, EmiOffset, 0x400000 - EmiOffset);
    Model->Image = Image;
    Model->ImageBytes = Bytes;
    ModelFirmwareInit(Model);
    MTK_WLAN_PLATFORM Platform;
    ModelPlatform(Model, &Platform);
    MTK_WLAN_DMA_REGION Region = {Dma, Model->DmaBus, DmaBytes};
    OBSERVED Seen = {0};
    MTK_WLAN_EVENTS Events = {&Seen, Bss, Scan, Sae, Joined, Left, Receive, Transmitted, Quality, Fault};
    assert(MtkWlanCoreInit(Core, &Platform, &Events, &Region) == MtkWlanOk);
    MTK_WLAN_CAPABILITIES Caps;
    uint32_t Stage = UINT32_MAX;
    assert(MtkWlanCoreStart(Core, Adie, Image, Bytes, &Caps, &Stage) == MtkWlanOk);
    assert(Stage == MtkWlanStageRunning && !memcmp(Caps.PermanentAddress, Model->Mac, 6));
    assert(MtkWlanSetAddress(Core, Model->Mac) == MtkWlanOk);

    MTK_WLAN_SCAN_REQUEST Search = {.ChannelCount = 1, .Channels = {{MtkWlanBand2G, 6}}};
    memset(Search.Bssid, 0xff, sizeof(Search.Bssid));
    Model->ScanHold = true;
    assert(MtkWlanScan(Core, &Search) == MtkWlanPending);
    uint8_t Old = (uint8_t)(Model->LastScanSeq - 1);
    ModelQueueEvent(Model, 0x0d, 0, &Old, 1);
    Service(Model, Core);
    assert(!Seen.Scans);
    // A WiFiCx radio-off task must stay pending until this scan abort drains;
    // BSS teardown is part of the second, synchronous radio-off pass.
    assert(MtkWlanSetRadio(Core, false) == MtkWlanPending);
    assert(MtkWlanScanAbort(Core) == MtkWlanPending && Model->BssActive);
    assert(MtkWlanScan(Core, &Search) == MtkWlanBusy);
    Service(Model, Core);
    assert(Seen.Scans == 1 && Seen.ScanStatus == MtkWlanRemoved && Model->ScanCancels == 1);
    assert(MtkWlanScanAbort(Core) == MtkWlanOk && Model->BssActive);
    assert(MtkWlanSetRadio(Core, false) == MtkWlanOk && !Model->BssActive);
    assert(MtkWlanScan(Core, &Search) == MtkWlanNotReady);
    assert(MtkWlanSetRadio(Core, true) == MtkWlanOk);
    Search.Channels[0].Number = 15;
    assert(MtkWlanScan(Core, &Search) == MtkWlanInvalid);
    Search.Channels[0].Number = 6;
    Model->ScanHold = false;
    Model->ApRsn = true;
    assert(MtkWlanScan(Core, &Search) == MtkWlanPending);
    Service(Model, Core);
    assert(Seen.Scans == 2 && Seen.ScanStatus == MtkWlanOk && Seen.Bss == 1 && Seen.Ap.ProbeResponse);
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

    Model->AuthStatus = 0;
    assert(MtkWlanConnect(Core, &Connect) == MtkWlanPending);
    Service(Model, Core);
    assert(Seen.Joins == 2 && Seen.JoinStatus == MtkWlanOk && Seen.Aid == 2);
    assert(Model->AuthFrames == 2 && Model->AssocFrames == 1 && Model->StaRecState == 3);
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
    ModelQueueEapol(Model, Handshake, sizeof(Handshake));
    Service(Model, Core);
    assert(Seen.Rx == 1 && Seen.Tx == 1 && Seen.TxCookie == 31 && !Model->LastDataProtected);

    MTK_WLAN_KEY Ptk = {.Type = MtkWlanKeyPairwise, .Cipher = MTK_WLAN_CIPHER_CCMP, .KeyBytes = 16};
    memcpy(Ptk.Peer, Model->ApBssid, 6);
    memset(Ptk.Key, 0x31, Ptk.KeyBytes);
    assert(MtkWlanSetKey(Core, &Ptk) == MtkWlanOk);
    MTK_WLAN_KEY Gtk = {.Type = MtkWlanKeyGroup, .Index = 1,
                         .Cipher = MTK_WLAN_CIPHER_CCMP, .KeyBytes = 16};
    memset(Gtk.Key, 0x72, Gtk.KeyBytes);
    assert(MtkWlanSetKey(Core, &Gtk) == MtkWlanOk && Model->KeyCommands == 2);
    assert(MtkWlanSetPortOpen(Core, true) == MtkWlanOk);
    Data[12] = 8;
    Data[13] = 0;
    Model->HoldTxReports = true;
    assert(MtkWlanTransmit(Core, Data, sizeof(Data), 0, 32) == MtkWlanOk);
    Service(Model, Core);
    assert(Seen.Tx == 1 && Model->LastDataProtected && Model->LastDataBytes == sizeof(Data));
    ModelReleaseTokens(Model);
    Service(Model, Core);
    assert(Seen.Tx == 2 && Seen.TxCookie == 32);
    ModelPeerDeauth(Model, 8);
    Service(Model, Core);
    assert(Seen.Left == 1 && Seen.Reason == 8 && !MtkWlanTransmitSlots(Core));
    assert(!Model->Keys[3]);

    // Windows generates the SAE commit/confirm values. This fixture checks
    // that the driver forwards both transactions and waits for host success.
    Connect.AuthAlgorithm = MTK_WLAN_AUTH_SAE;
    Connect.Akm = MTK_WLAN_AKM_SAE;
    assert(MtkWlanConnect(Core, &Connect) == MtkWlanUnsupported);
    Connect.ManagementFrameProtection = true;
    Connect.GroupManagementCipher = MTK_WLAN_CIPHER_BIP_CMAC;
    assert(MtkWlanConnect(Core, &Connect) == MtkWlanPending);
    Service(Model, Core);
    assert(Seen.Joins == 2 && !Seen.Sae && Model->AuthFrames == 2);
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
    assert(Seen.Joins == 3 && Seen.JoinStatus == MtkWlanOk && Model->AssocFrames == 2);
    MTK_WLAN_KEY Igtk = {.Type = MtkWlanKeyIgtk, .Index = 4,
                         .Cipher = MTK_WLAN_CIPHER_BIP_CMAC, .KeyBytes = 16};
    memset(Igtk.Key, 0x55, Igtk.KeyBytes);
    assert(MtkWlanSetKey(Core, &Ptk) == MtkWlanOk && MtkWlanSetKey(Core, &Igtk) == MtkWlanOk);
    assert(Model->Keys[0] && Model->Keys[1] && MtkWlanSetPortOpen(Core, true) == MtkWlanOk);
    ModelPeerDeauth(Model, 6);
    Service(Model, Core);
    assert(Seen.Left == 1 && MtkWlanTransmitSlots(Core));
    assert(MtkWlanDisconnect(Core, 3) == MtkWlanOk);
    Service(Model, Core);
    assert(Seen.Left == 2 && Seen.Reason == 3 && Model->DeauthFrames == 1);
    assert(!Model->Keys[0] && !Model->Keys[1]);

    /* A cached SAE PMKID uses Open authentication and carries the identifier
     * in RSN, while retaining the SAE AKM and protected-management policy. */
    Connect.AuthAlgorithm = MTK_WLAN_AUTH_OPEN;
    Connect.HavePmkid = true;
    Seen.ExpectPmkid = true;
    memset(Connect.Pmkid, 0x5a, sizeof(Connect.Pmkid));
    assert(MtkWlanConnect(Core, &Connect) == MtkWlanPending);
    Service(Model, Core);
    assert(Seen.Joins == 4 && Seen.JoinStatus == MtkWlanOk && Seen.PmkidSeen);
    assert(Model->LastAuth[24] == 0 && Model->LastAuth[25] == 0);
    assert(MtkWlanDisconnect(Core, 3) == MtkWlanOk);
    Service(Model, Core);

    assert(MtkWlanCoreStop(Core) == MtkWlanOk && MtkWlanCoreDmaQuiesced(Core));
    assert(!Model->InterruptEnabled && !Model->DownloadErrors && !Model->OwnViolations &&
           !Model->RangeViolations && !Model->IgnoredCommands && !Seen.Faults);
    free(Dma);
    free(Emi);
    free(Core);
    free(Model);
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
        free(Image);
    }
    puts("MtkWlan station: both firmware images, radio-off scan drain, scan, WPA2/EAPOL, WPA3 SAE forwarding/PMF, key cleanup, and TX passed");
    return 0;
}
