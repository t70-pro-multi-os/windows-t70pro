/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "../WlanFirmware.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

static void Put32(uint8_t *Bytes, uint32_t Value)
{
    for (unsigned Index = 0; Index < 4; ++Index)
        Bytes[Index] = (uint8_t)(Value >> (Index * 8));
}

static void CheckPlanRules(void)
{
    uint8_t Fixture[8 + 40 * 2 + 36] = {0};
    uint8_t *Dma = Fixture + 8;
    uint8_t *Emi = Dma + 40;
    uint8_t *Common = Emi + 40;
    MTK_WLAN_RAM_PLAN Plan;

    Common[0] = 0x0e;
    Common[2] = 2;
    Common[3] = 2;
    Common[4] = 1;
    Put32(Dma + 16, 0x77000);
    Put32(Dma + 20, 4);
    Dma[24] = 0x27;
    Put32(Emi + 16, 0xf02f0000);
    Put32(Emi + 20, 4);
    Emi[24] = 0x80;
    assert(MtkWlanRamPlan(Fixture, sizeof(Fixture), &Plan) == MtkWlanRamOk);
    assert(Plan.RegionCount == 2 && Plan.PayloadBytes == 8 && Plan.EntryAddress == 0x77000);
    assert(Plan.Regions[0].ImageOffset == 0 && Plan.Regions[0].Route == MtkWlanRamCommandDma);
    assert(Plan.Regions[1].ImageOffset == 4 && Plan.Regions[1].Route == MtkWlanRamEmiCopy &&
           Plan.Regions[1].Destination == 0x2f0000);

    Common[2] = 0xff;
    assert(MtkWlanRamPlan(Fixture, sizeof(Fixture), &Plan) == MtkWlanRamInvalid);
    Common[2] = 2;
    assert(MtkWlanRamPlan(Fixture + 1, sizeof(Fixture) - 1, &Plan) == MtkWlanRamInvalidRange);
    Put32(Dma + 20, UINT32_MAX);
    assert(MtkWlanRamPlan(Fixture, sizeof(Fixture), &Plan) == MtkWlanRamInvalidRange);
    Put32(Dma + 20, 4);
    Put32(Emi + 16, 0xf02a0000);
    assert(MtkWlanRamPlan(Fixture, sizeof(Fixture), &Plan) == MtkWlanRamInvalidRange);
    MTK_WLAN_RAM_PLAN Boundary;
    Put32(Emi + 16, 0xf03ffffc);
    assert(MtkWlanRamPlan(Fixture, sizeof(Fixture), &Boundary) == MtkWlanRamOk &&
           Boundary.Regions[1].Destination == 0x3ffffc);
    Put32(Emi + 16, 0xf03ffffd);
    assert(MtkWlanRamPlan(Fixture, sizeof(Fixture), &Plan) == MtkWlanRamInvalidRange);
    Put32(Emi + 16, 0xf04ffffe);
    assert(MtkWlanRamPlan(Fixture, sizeof(Fixture), &Plan) == MtkWlanRamInvalidRange);
    Put32(Emi + 16, 0xf02f0000);
    Emi[24] = 0x88;
    assert(MtkWlanRamPlan(Fixture, sizeof(Fixture), &Plan) == MtkWlanRamUnsupported);
    Emi[24] = 0;
    Put32(Emi + 16, 0x77003);
    assert(MtkWlanRamPlan(Fixture, sizeof(Fixture), &Plan) == MtkWlanRamInvalidRange);
    assert(Plan.RegionCount == 2 && Plan.Regions[1].Destination == 0x2f0000);
}

static void CheckStockImage(const char *Path, unsigned Variant)
{
    static const uint32_t Lengths[2][5] = {
        {3744, 272, 9824, 531344, 166416},
        {3744, 272, 10224, 527712, 164592}
    };
    const uint32_t Destinations[] = {0x77000, 0x02013400, 0x40100000, 0x2f0000, 0x386000};
    const uint8_t Features[] = {0x27, 7, 7, 0x80, 0x80};
    FILE *File = fopen(Path, "rb");
    assert(File && fseek(File, 0, SEEK_END) == 0);
    const long FileBytes = ftell(File);
    assert(FileBytes > 0 && FileBytes <= (1L << 20) && fseek(File, 0, SEEK_SET) == 0);
    uint8_t *Bytes = malloc((size_t)FileBytes);
    assert(Bytes && fread(Bytes, 1, (size_t)FileBytes, File) == (size_t)FileBytes);
    assert(fclose(File) == 0);

    MTK_WLAN_RAM_PLAN Plan;
    assert(MtkWlanRamPlan(Bytes, (size_t)FileBytes, &Plan) == MtkWlanRamOk);
    assert(Plan.RegionCount == 5 && Plan.EntryAddress == 0x77000);
    size_t Offset = 0;
    for (unsigned Index = 0; Index < Plan.RegionCount; ++Index) {
        const MTK_WLAN_RAM_REGION *Region = &Plan.Regions[Index];
        assert(Region->ImageOffset == Offset && Region->Length == Lengths[Variant][Index] &&
               Region->Destination == Destinations[Index] && Region->Features == Features[Index]);
        assert(Region->Route == (Index < 3 ? MtkWlanRamCommandDma : MtkWlanRamEmiCopy));
        Offset += Region->Length;
    }
    assert(Plan.PayloadBytes == Offset && (size_t)FileBytes - Offset == 136 + 5 * 40 + 36);
    free(Bytes);
}

int main(int argc, char **argv)
{
    CheckPlanRules();
    assert(argc == 1 || argc == 3);
    if (argc == 3) {
        CheckStockImage(argv[1], 0);
        CheckStockImage(argv[2], 1);
        puts("WLAN stock 1d and 1e: command/EMI region plans match");
    }
    puts("WLAN RAM plan: region bounds, entry point and failure checks passed");
    return 0;
}
