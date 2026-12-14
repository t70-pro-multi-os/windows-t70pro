/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * ROM download agent of the model: init commands and PDA scatter packets on
 * TX ring 3, init events on RX ring 1, WIFI_START and the SW_SYNC0 ready
 * bits. The expected download plan is read from the stock image with its
 * own tailer walk, independent of the core's parser, and every scatter byte
 * and EMI byte is compared with the image.
 */
#include "ModelFirmware.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SYNC0 (0xc1140U / 4U)

static void Violation(CONN_MODEL *Model, const char *What, uint32_t Value)
{
    ++Model->DownloadErrors;
    if (getenv("WLAN_MODEL_VERBOSE"))
        fprintf(stderr, "model rom: %s (%#x)\n", What, Value);
}

/* Builds the expected region list from the image tailers. */
static void LoadPlan(CONN_MODEL *Model)
{
    Model->RegionCount = 0;
    Model->ExpectEntry = 0;
    if (!Model->Image || Model->ImageBytes < 36)
        return;
    const uint8_t *Tail = Model->Image + Model->ImageBytes - 36;
    const uint32_t Count = Tail[2];
    uint32_t Offset = 0;
    if (Count > 8 || Count * 40U > Model->ImageBytes - 36U) return;
    for (uint32_t Index = 0; Index < Count; ++Index) {
        const uint8_t *Region = Tail - 40U * (Count - Index);
        MODEL_REGION *Expect = &Model->Regions[Index];
        memset(Expect, 0, sizeof(*Expect));
        Expect->Address = ModelGet32(Region + 16);
        Expect->Length = ModelGet32(Region + 20);
        Expect->Features = Region[24];
        if (Expect->Length > Model->ImageBytes - 36U - Count * 40U - Offset) {
            Model->RegionCount = 0;
            return;
        }
        Expect->ImageOffset = Offset;
        Offset += Expect->Length;
        if ((Expect->Features & 0x20) && !Model->ExpectEntry)
            Model->ExpectEntry = Expect->Address;
        Model->RegionCount = Index + 1;
    }
}

void ModelFirmwareInit(CONN_MODEL *Model)
{
    Model->Fw = ModelRom;
    Model->CurrentRegion = UINT32_MAX;
    Model->Regs[SYNC0] = 0;
    LoadPlan(Model);
    ModelRamReset(Model);
}

static void InitEvent(CONN_MODEL *Model, uint8_t Seq, uint8_t Status, uint8_t Cid)
{
    uint8_t Frame[20 + 8 + 4];
    memset(Frame, 0, sizeof(Frame));
    ModelPut16(Frame, sizeof(Frame));
    ModelPut16(Frame + 2, 0xe000);
    ModelPut16(Frame + 20, 12);
    ModelPut16(Frame + 22, 0xe000);
    Frame[24] = Model->BadInitEvent ? 0x02 : 0x01;   /* INIT_EVENT_ID_CMD_RESULT */
    Frame[25] = Model->BadInitSeq ? (uint8_t)(Seq + 1) : Seq;
    Frame[28] = Model->InitStatusError ? 1 : Status;
    Frame[29] = Cid;
    if (!Model->DropInitEvent)
        ModelQueueRaw(Model, 1, Frame, sizeof(Frame), 0);
}

static bool EmiMatches(CONN_MODEL *Model, const MODEL_REGION *Region)
{
    const uint32_t Offset = Region->Address & 0xffffffU;
    if (Offset < Model->EmiOffset || Offset - Model->EmiOffset + Region->Length > Model->EmiBytes)
        return false;
    return memcmp(Model->Emi + (Offset - Model->EmiOffset), Model->Image + Region->ImageOffset,
                  Region->Length) == 0;
}

static void DownloadConfig(CONN_MODEL *Model, const uint8_t *Payload, uint32_t Bytes, uint8_t Seq)
{
    if (Bytes < 12) {
        Violation(Model, "short DOWNLOAD_CONFIG", Bytes);
        return;
    }
    const uint32_t Address = ModelGet32(Payload), Length = ModelGet32(Payload + 4);
    const uint32_t Mode = ModelGet32(Payload + 8);
    if (Model->InRegion)
        Violation(Model, "DOWNLOAD_CONFIG before the previous region finished", Model->CurrentRegion);
    /* Next region in image order that the ROM downloads. */
    uint32_t Next = Model->CurrentRegion == UINT32_MAX ? 0 : Model->CurrentRegion + 1;
    while (Next < Model->RegionCount && (Model->Regions[Next].Features & 0xc0))
        ++Next;
    if (Next >= Model->RegionCount) {
        Violation(Model, "DOWNLOAD_CONFIG for no region", Address);
        InitEvent(Model, Seq, 1, 1);
        return;
    }
    MODEL_REGION *Region = &Model->Regions[Next];
    /* wlanGetDataMode: encrypted regions with key and reset, always ACK. */
    uint32_t Expect = 0x80000000U;
    if (Region->Features & 0x01)
        Expect |= 0x8U | (Region->Features & 0x6U) | 0x1U | ((Region->Features & 0x10) ? 0x40U : 0);
    if (Address != Region->Address || Length != Region->Length || Mode != Expect) {
        Violation(Model, "DOWNLOAD_CONFIG does not match the image", Address);
        InitEvent(Model, Seq, 1, 1);
        return;
    }
    Model->CurrentRegion = Next;
    Model->InRegion = true;
    Region->Received = 0;
    Region->Mode = Mode;
    InitEvent(Model, Seq, 0, 1);
}

static void Scatter(CONN_MODEL *Model, const uint8_t *Payload, uint32_t Bytes)
{
    ++Model->ScatterPackets;
    if (!Model->InRegion) {
        Violation(Model, "scatter outside a region", Bytes);
        return;
    }
    MODEL_REGION *Region = &Model->Regions[Model->CurrentRegion];
    if (Bytes == 0 || Bytes > 2048 || Region->Received + Bytes > Region->Length) {
        Violation(Model, "scatter size", Bytes);
        return;
    }
    if (Bytes != 2048 && Region->Received + Bytes != Region->Length)
        Violation(Model, "short scatter before the end of a region", Bytes);
    if (memcmp(Payload, Model->Image + Region->ImageOffset + Region->Received, Bytes) != 0)
        Violation(Model, "scatter bytes differ from the image", Region->Received);
    Region->Received += Bytes;
    Model->ScatterBytes += Bytes;
    if (Region->Received == Region->Length) {
        Region->Done = true;
        Model->InRegion = false;
    }
}

static void WifiStart(CONN_MODEL *Model, const uint8_t *Payload, uint32_t Bytes, uint8_t Seq)
{
    bool Ok = Bytes >= 8 && ModelGet32(Payload) == 0x1 && ModelGet32(Payload + 4) == Model->ExpectEntry;
    for (uint32_t Index = 0; Ok && Index < Model->RegionCount; ++Index) {
        const MODEL_REGION *Region = &Model->Regions[Index];
        if (Region->Features & 0x40)
            continue;
        Ok = (Region->Features & 0x80) ? EmiMatches(Model, Region) : Region->Done;
    }
    Model->StartOverride = Bytes >= 8 ? ModelGet32(Payload) : 0;
    Model->StartAddress = Bytes >= 8 ? ModelGet32(Payload + 4) : 0;
    if (!Ok) {
        Violation(Model, "WIFI_START before a complete download", Model->StartAddress);
        InitEvent(Model, Seq, 1, 2);
        return;
    }
    InitEvent(Model, Seq, 0, 2);
    if (!Model->NeverReady) {
        Model->Fw = ModelRam;
        Model->Regs[SYNC0] |= 0x6;
        ModelRamReset(Model);
        ++Model->Boots;
    }
}

static void RomTx(CONN_MODEL *Model, const uint8_t *Frame, uint32_t Bytes)
{
    if (Bytes < 64 || (Bytes & 3)) {
        Violation(Model, "init frame length", Bytes);
        return;
    }
    const uint16_t Total = ModelGet16(Frame);
    const uint8_t Cid = Frame[36], Seq = Frame[39];
    if (Total < 64 || Total > Bytes || ((Total + 3U) & ~3U) != Bytes)
        Violation(Model, "init byte count", Total);
    if (ModelGet16(Frame + 32) != Total - 32)
        Violation(Model, "init inner byte count", ModelGet16(Frame + 32));
    if (Frame[5] != 0xa0 || Frame[37] != 0xa0)
        Violation(Model, "init packet type", Frame[5]);
    if (ModelGet16(Frame + 2) != (Cid ? 0x8000 : 0xf800) || (Frame[7] & 3) != (Cid ? 2 : 3))
        Violation(Model, "init queue or packet format", ModelGet16(Frame + 2));
    const uint8_t *Payload = Frame + 64;
    const uint32_t PayloadBytes = Total >= 64 ? Total - 64U : 0;
    Model->LastInitSeq = Seq;
    switch (Cid) {
    case 0:
        Scatter(Model, Payload, PayloadBytes);
        break;
    case 1:
        DownloadConfig(Model, Payload, PayloadBytes, Seq);
        break;
    case 2:
        WifiStart(Model, Payload, PayloadBytes, Seq);
        break;
    default:
        Violation(Model, "unexpected init command", Cid);
        InitEvent(Model, Seq, 1, Cid);
        break;
    }
}

void ModelFirmwareTx(CONN_MODEL *Model, uint32_t Ring, const uint8_t *Frame, uint32_t Bytes,
                     uint64_t Bus)
{
    (void)Bus;
    if (Ring == 3) {
        if ((Model->Regs[0x4208 / 4] & (1U << 9)) == 0)
            Violation(Model, "ring 3 used without the download bypass", Bytes);
        if (Model->Fw == ModelRom)
            RomTx(Model, Frame, Bytes);
        else
            ++Model->IgnoredInit;   /* RAM code does not listen on ring 3 */
        return;
    }
    if (Ring == 15) {
        if (Model->Fw == ModelRam)
            ModelRamCommand(Model, Frame, Bytes);
        else
            ++Model->IgnoredCommands;
        return;
    }
    if (Ring == 0 || Ring == 1) {
        if (Model->Fw == ModelRam)
            ModelRamData(Model, Frame, Bytes, Bus);
        return;
    }
    Violation(Model, "TX on an unused ring", Ring);
}

void ModelRomRestart(CONN_MODEL *Model)
{
    Model->Fw = ModelRom;
    Model->Regs[SYNC0] &= ~0x6U;
    Model->CurrentRegion = UINT32_MAX;
    Model->InRegion = false;
    for (uint32_t Index = 0; Index < Model->RegionCount; ++Index) {
        Model->Regions[Index].Done = false;
        Model->Regions[Index].Received = 0;
    }
}
