/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "WlanInternal.h"
#include "ModelFirmware.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

/* This fixture ends at WIFI_START. Any post-boot command or data would
 * exercise a different firmware interface and is a test failure. */
void ModelRamCommand(CONN_MODEL *Model, const uint8_t *Frame, uint32_t Bytes) { abort(); }
void ModelRamData(CONN_MODEL *Model, const uint8_t *Frame, uint32_t Bytes, uint64_t Bus) { abort(); }
void ModelRamReset(CONN_MODEL *Model) { (void)Model; }

typedef struct {
    uint32_t Status;
    unsigned RingResetWrites;
} DMA_STOP_FIXTURE;

static uint32_t StopRead(void *Context, uint32_t Offset)
{
    DMA_STOP_FIXTURE *Fixture = Context;
    return Offset == WLAN_REG_GLO_CFG ? Fixture->Status : 0;
}

static void StopWrite(void *Context, uint32_t Offset, uint32_t Value)
{
    DMA_STOP_FIXTURE *Fixture = Context;
    if (Offset == WLAN_REG_RST_PTR) {
        assert(Value == UINT32_MAX);
        ++Fixture->RingResetWrites;
    }
}

static void CheckDmaStop(void)
{
    DMA_STOP_FIXTURE Fixture = {0};
    MTK_WLAN_CORE Core = {
        .Platform = {.Context = &Fixture, .Read32 = StopRead, .Write32 = StopWrite},
        .DmaRunning = true,
    };
    const uint32_t Unsafe[] = {WLAN_GLO_TX_DMA_EN, WLAN_GLO_RX_DMA_EN, WLAN_GLO_RX_DMA_BUSY,
                                0xdeadfeedU, UINT32_MAX};
    for (size_t Index = 0; Index < sizeof(Unsafe) / sizeof(Unsafe[0]); ++Index) {
        Fixture.Status = Unsafe[Index];
        assert(!WlanDmaDisable(&Core, false, false));
        assert(Core.DmaRunning && Fixture.RingResetWrites == 0);
    }
    Fixture.Status = 0;
    assert(WlanDmaDisable(&Core, false, false));
    assert(!Core.DmaRunning && Fixture.RingResetWrites == 1);
}

static void Exercise(const uint8_t *Image, size_t Bytes, unsigned Variant, unsigned Fault)
{
    CONN_MODEL *Model = calloc(1, sizeof(*Model));
    MTK_WLAN_CORE Core = {0};
    WLAN_FW_PLAN Plan;
    const uint32_t Start = 0x2f0000U, EmiBytes = 0x400000U - Start;
    const uint32_t DmaBytes = WlanLayout(&Core);
    uint8_t *Dma = calloc(1, DmaBytes), *Emi = calloc(1, EmiBytes);
    assert(Model && Dma && Emi);
    ModelInit(Model, Dma, 0x80000000U, DmaBytes, Emi, Start, EmiBytes);
    Model->Image = Image;
    Model->ImageBytes = Bytes;
    ModelFirmwareInit(Model);
    ModelPlatform(Model, &Core.Platform);
    Core.Dma = (MTK_WLAN_DMA_REGION){Dma, Model->DmaBus, DmaBytes};
    assert(WlanFirmwarePlan(Image, Bytes, Start, EmiBytes, &Plan) == MtkWlanOk);
    assert(Plan.Count == 5 && Plan.Entry == 0x77000);
    assert(WlanDriverOwn(&Core) == MtkWlanOk && WlanDmaInit(&Core) == MtkWlanOk);

    Model->BadInitSeq = Fault == 1;
    Model->InitStatusError = Fault == 2;
    Model->DropInitEvent = Fault == 3;
    Model->RevokeSetInterrupt = Fault == 4;
    Model->NeverReady = Fault == 5;
    uint32_t Stage = 0, Detail = 0;
    MTK_WLAN_STATUS Status = WlanFirmwareDownload(&Core, Image, &Plan, &Stage, &Detail);
    assert(!Model->OwnViolations && !Model->RangeViolations && !Model->DownloadErrors);
    assert(!Model->EmiOutOfRange && !(Model->Regs[0x4208U / 4] & (1U << 9)));
    if (!Fault) {
        assert(Status == MtkWlanOk && Stage == MtkWlanStageFirmwareReady);
        assert(Model->Fw == ModelRam && Model->Boots == 1 && Model->StartAddress == Plan.Entry);
        assert(Model->EmiWrites == 2 && Model->ScatterPackets == 8);
        assert(Model->ScatterBytes == (Variant == 0 ? 13840U : 14240U));
    } else if (Fault <= 3) {
        assert(Status == (Fault == 3 ? MtkWlanTimeout : MtkWlanFirmwareError));
        assert(Stage == MtkWlanStageFirmwareDownload && !Model->Boots && !Model->ScatterBytes);
    } else if (Fault == 4) {
        assert(Status == MtkWlanRemoved && !Model->Boots && !Model->EmiWrites);
    } else {
        assert(Status == MtkWlanTimeout && Stage == MtkWlanStageFirmwareReady && !Model->Boots);
    }
    assert(WlanDmaDisable(&Core, true, true));
    WlanFirmwareOwn(&Core);
    assert(Model->FwOwn);
    free(Emi);
    free(Dma);
    free(Model);
}

int main(int argc, char **argv)
{
    assert(argc == 3);
    CheckDmaStop();
    for (int Index = 1; Index <= 2; ++Index) {
        FILE *File = fopen(argv[Index], "rb");
        assert(File && fseek(File, 0, SEEK_END) == 0);
        long Size = ftell(File);
        assert(Size > 0 && Size < (1 << 20) && fseek(File, 0, SEEK_SET) == 0);
        uint8_t *Image = malloc((size_t)Size);
        assert(Image && fread(Image, 1, (size_t)Size, File) == (size_t)Size);
        assert(fclose(File) == 0);
        for (unsigned Fault = 0; Fault < 6; ++Fault)
            Exercise(Image, (size_t)Size, (unsigned)(Index - 1), Fault);
        free(Image);
    }
    puts("SOC2_1X1 ROM download: both stock images, three WPDMA regions, two EMI regions, WIFI_START, failure paths and verified DMA stop passed");
    return 0;
}
