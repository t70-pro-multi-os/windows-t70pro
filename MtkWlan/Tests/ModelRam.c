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

void ModelQueueFrame(CONN_MODEL *Model, const uint8_t *Frame, uint32_t Bytes, uint8_t Channel,
                     int8_t Rssi)
{
    uint8_t Packet[MODEL_FRAME_BYTES] = {0};
    const unsigned Group3 = 24;
    const uint32_t Size = RxD + Group3 + Bytes;
    assert(Size <= sizeof(Packet) && Rssi >= -110 && Rssi <= 0);
    ModelPut32(Packet, 0xe0010000U | (4U << 25) | Size);
    Packet[5] = Channel;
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

static uint8_t *Rates(uint8_t *Out)
{
    static const uint8_t Element[] = {1, 8, 0x82, 0x84, 0x8b, 0x96, 12, 18, 24, 36};
    memcpy(Out, Element, sizeof(Element));
    return Out + sizeof(Element);
}

void ModelQueueBeacon(CONN_MODEL *Model, const uint8_t Bssid[6], const char *Ssid, uint8_t Channel,
                      bool Rsn, bool Probe)
{
    uint8_t Frame[128] = {0}, *Ie = Frame + 36;
    size_t SsidBytes = strlen(Ssid);
    assert(SsidBytes <= 32);
    ApFrame(Model, Frame, Probe ? 0x50 : 0x80);
    if (!Probe)
        memset(Frame + 4, 0xff, 6);
    memcpy(Frame + 10, Bssid, 6);
    memcpy(Frame + 16, Bssid, 6);
    Frame[24] = 1;
    ModelPut16(Frame + 32, 100);
    ModelPut16(Frame + 34, Rsn ? 0x431 : 0x421);
    *Ie++ = 0;
    *Ie++ = (uint8_t)SsidBytes;
    memcpy(Ie, Ssid, SsidBytes);
    Ie = Rates(Ie + SsidBytes);
    *Ie++ = 3;
    *Ie++ = 1;
    *Ie++ = Channel;
    if (Rsn) {
        static const uint8_t RsnIe[] = {
            48, 20, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 4,
            1, 0, 0, 0x0f, 0xac, 2, 0, 0
        };
        memcpy(Ie, RsnIe, sizeof(RsnIe));
        Ie += sizeof(RsnIe);
    }
    ModelQueueFrame(Model, Frame, (uint32_t)(Ie - Frame), Channel, -58);
}

static void Capabilities(CONN_MODEL *Model, uint8_t Seq)
{
    uint8_t Body[38] = {0};
    ModelPut16(Body, Model->CapabilityNoMac ? 1 : 2);
    ModelPut32(Body + 4, 8);
    ModelPut32(Body + 8, 12);
    Body[12] = Body[13] = Body[14] = Body[16] = 1;
    ModelPut32(Body + 24, 7);
    ModelPut32(Body + 28, 6);
    memcpy(Body + 32, Model->Mac, 6);
    ModelQueueEvent(Model, 0xec, Seq, Body, sizeof(Body));
}

static void TransmitManagement(CONN_MODEL *Model, const uint8_t *Frame, uint32_t Bytes)
{
    assert(Bytes >= 24);
    uint8_t Response[512] = {0};
    ++Model->MgmtFrames;
    assert(!memcmp(Frame + 4, Model->ApBssid, 6));
    assert(!memcmp(Frame + 10, Model->Mac, 6));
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
            ModelQueueFrame(Model, Response, 30, Model->ApChannel, -57);
        }
        break;
    }
    case 0x00:
    case 0x20:
        ++Model->AssocFrames;
        if (!Model->ApSilent) {
            ApFrame(Model, Response, Frame[0] == 0x20 ? 0x30 : 0x10);
            ModelPut16(Response + 24, 0x421);
            ModelPut16(Response + 26, Model->AssocStatus);
            ModelPut16(Response + 28, 0xc002);
            ModelQueueFrame(Model, Response, (uint32_t)(Rates(Response + 30) - Response),
                            Model->ApChannel, -59);
        }
        break;
    case 0xc0:
        assert(Bytes >= 26);
        ++Model->DeauthFrames;
        Model->LastDeauthReason = ModelGet16(Frame + 24);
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
        TransmitManagement(Model, Frame + TxD, Bytes - TxD);
        return;
    }
    const uint8_t Cid = Frame[36], Seq = Frame[39];
    const uint8_t ResponseSeq = Model->WrongSeq ? (uint8_t)(Seq + 1) : Seq;
    const uint8_t *Body = Frame + CommandHeader;
    if (Model->Commands < MODEL_LOG)
        Model->CommandLog[Model->Commands] = Cid;
    ++Model->Commands;
    Model->LastSeq = Seq;
    if (Model->DropCommands || Cid == Model->DropCid)
        return;
    switch (Cid) {
    case 0x03:
        assert(Bytes == CommandHeader + 1240 && Body[0x9f] <= 32 && Body[0x9e] == 4);
        if (!Body[2])
            assert(Body[5] == 0);
        ++Model->ScanRequests;
        Model->LastScanSeq = Body[0];
        if (!Model->ScanHold) {
            ModelQueueBeacon(Model, Model->ApBssid, "wlan-model", Model->ApChannel,
                             Model->ApRsn, Body[2] != 0);
            ModelQueueEvent(Model, 0x0d, ResponseSeq, Body, 1);
        }
        break;
    case 0x04:
        ++Model->NicPowerOff;
        if (!Model->ReadyAfterPowerOff) {
            Model->Regs[0xc1140U / 4U] &= ~0x6U;
            Model->Fw = ModelOff;
        }
        break;
    case 0x05:
        ++Model->PowerCommands;
        Model->PowerMode = Body[1];
        break;
    case 0x07:
        assert(Bytes == CommandHeader + 64 && Body[14] < 8);
        if (Body[0]) {
            ++Model->KeyCommands;
            Model->Keys[Body[14]] = Body[13] + 1U;
        } else {
            ++Model->KeyRemoves;
            Model->Keys[Body[14]] = 0;
        }
        break;
    case 0x0f:
        ++Model->CountryCommands;
        break;
    case 0x11:
        assert(Bytes == CommandHeader + 12);
        Model->BssActive = Body[1] != 0;
        break;
    case 0x12:
        assert(Bytes == CommandHeader + 120);
        break;
    case 0x13:
        assert(Bytes == CommandHeader + 172);
        Model->StaRecState = Body[20];
        Model->StaRecWlanIdx = Body[54];
        if (Body[51]) {
            uint8_t StaEvent[8] = {0};
            memcpy(StaEvent, Body + 2, 6);
            StaEvent[6] = Body[0];
            StaEvent[7] = Body[12];
            ModelQueueEvent(Model, 0x0c, ResponseSeq, StaEvent, sizeof(StaEvent));
        }
        break;
    case 0x14:
        ++Model->StaRecRemoves;
        Model->StaRecState = 0;
        break;
    case 0x1b:
        ++Model->ScanCancels;
        ModelQueueEvent(Model, 0x0d, ResponseSeq, Body, 1);
        break;
    case 0x1c:
        assert(Bytes == CommandHeader + 24);
        if (!Body[2]) {
            ++Model->ChannelRequests;
            if (!Model->ChannelHold) {
                uint8_t Grant[16] = {0};
                memcpy(Grant, Body, 6);
                ModelPut32(Grant + 12, 1000);
                ModelQueueEvent(Model, 0x10, ResponseSeq, Grant, sizeof(Grant));
            }
        } else {
            ++Model->ChannelAborts;
        }
        break;
    case 0x8a:
        Capabilities(Model, ResponseSeq);
        break;
    case 0x02:
    case 0x16:
    case 0x17:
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
    ++Model->DataFrames;
    if (Model->LastData[12] == 0x88 && Model->LastData[13] == 0x8e)
        ++Model->EapolFrames;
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

void ModelBeaconLoss(CONN_MODEL *Model)
{
    uint8_t Bss = 0;
    ModelQueueEvent(Model, 0x13, 0, &Bss, 1);
}

void ModelPeerDeauth(CONN_MODEL *Model, uint16_t Reason)
{
    uint8_t Frame[26] = {0};
    ApFrame(Model, Frame, 0xc0);
    ModelPut16(Frame + 24, Reason);
    ModelQueueFrame(Model, Frame, sizeof(Frame), Model->ApChannel, -58);
}

void ModelQueueEapol(CONN_MODEL *Model, const uint8_t *Payload, uint32_t Bytes)
{
    uint8_t Packet[RxD + 16 + 14 + 256] = {0};
    uint8_t *Ethernet = Packet + RxD + 16;
    assert(Bytes <= 256);
    uint32_t Size = RxD + 16 + 14 + Bytes;
    ModelPut32(Packet, (2U << 29) | (8U << 25) | Size);
    Packet[6] = 0x80;
    memcpy(Ethernet, Model->Mac, 6);
    memcpy(Ethernet + 6, Model->ApBssid, 6);
    Ethernet[12] = 0x88;
    Ethernet[13] = 0x8e;
    memcpy(Ethernet + 14, Payload, Bytes);
    ModelQueueRaw(Model, 0, Packet, Size, 0);
}
