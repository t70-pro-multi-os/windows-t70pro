/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "WlanFirmware.h"
#include <Library/MtkConnPower.h>

/* TAILER_COMMON_FORMAT_T and TAILER_REGION_FORMAT_T in stock fw_dl.h.
 * The SOC2_1X1 download uses wlanConnacFormatDownload. The tablet ships
 * both ADIE flavors with this format and separate Wi-Fi RAM EMI lanes. */
#define COMMON_TAIL_BYTES 36U
#define REGION_TAIL_BYTES 40U
#define FEATURE_COMPRESSED (1U << 3)
#define FEATURE_ENTRY (1U << 5)
#define FEATURE_SKIP (1U << 6)
#define FEATURE_EMI (1U << 7)
#define WLAN_EMI_PREFIX UINT32_C(0xf0000000)
#define WLAN_EMI_OFFSET_MASK UINT32_C(0x00ffffff)
/* Wi-Fi runtime region starts after the separate CONN ROM staging areas. */
#define WLAN_EMI_RUNTIME_START UINT32_C(0x2f0000)
/* gen4m os/linux/plat/mt6789/plat_priv.c: Wi-Fi occupies [0x2a0000, 0x400000). */
#define WLAN_EMI_END UINT32_C(0x400000)
_Static_assert(WLAN_EMI_END <= MTK_CONN_EMI_SIZE, "Wi-Fi must fit in the CONN reservation");

static uint32_t Read32(const uint8_t *Bytes)
{
    return (uint32_t)Bytes[0] | ((uint32_t)Bytes[1] << 8) |
           ((uint32_t)Bytes[2] << 16) | ((uint32_t)Bytes[3] << 24);
}

MTK_WLAN_RAM_STATUS MtkWlanRamPlan(
    const uint8_t *Image, size_t ImageBytes, MTK_WLAN_RAM_PLAN *Plan)
{
    MTK_WLAN_RAM_PLAN Result = {0};
    if (!Image || !Plan || ImageBytes < COMMON_TAIL_BYTES)
        return MtkWlanRamInvalid;
    const size_t CommonOffset = ImageBytes - COMMON_TAIL_BYTES;
    const uint8_t *Common = Image + CommonOffset;
    const unsigned Count = Common[2];
    if (Common[0] != 0x0e || Common[1] != 0 || Common[3] != 2 || Common[4] != 1)
        return MtkWlanRamUnsupported;
    if (Count == 0 || Count > MTK_WLAN_RAM_MAX_REGIONS ||
        Count > CommonOffset / REGION_TAIL_BYTES)
        return MtkWlanRamInvalid;

    const size_t TailOffset = CommonOffset - Count * REGION_TAIL_BYTES;
    for (unsigned Index = 0; Index < Count; ++Index) {
        const uint8_t *Tail = Image + TailOffset + Index * REGION_TAIL_BYTES;
        const uint32_t Address = Read32(Tail + 16);
        const uint32_t Length = Read32(Tail + 20);
        const uint8_t Features = Tail[24];
        MTK_WLAN_RAM_REGION *Region = &Result.Regions[Index];

        if ((Features & (FEATURE_SKIP | FEATURE_COMPRESSED)) != 0)
            return MtkWlanRamUnsupported;
        if (Length == 0 || Length > TailOffset - Result.PayloadBytes ||
            (uint64_t)Address + Length > (UINT64_C(1) << 32))
            return MtkWlanRamInvalidRange;

        Region->ImageOffset = Result.PayloadBytes;
        Region->Length = Length;
        Region->Features = Features;
        Region->Destination = Address;
        Region->Route = MtkWlanRamCommandDma;
        if ((Features & FEATURE_EMI) != 0) {
            const uint32_t Offset = Address & WLAN_EMI_OFFSET_MASK;
            if ((Address & ~WLAN_EMI_OFFSET_MASK) != WLAN_EMI_PREFIX ||
                (Features & FEATURE_ENTRY) != 0 || Offset < WLAN_EMI_RUNTIME_START ||
                Offset >= WLAN_EMI_END || Length > WLAN_EMI_END - Offset)
                return MtkWlanRamInvalidRange;
            Region->Destination = Offset;
            Region->Route = MtkWlanRamEmiCopy;
        }
        if ((Features & FEATURE_ENTRY) != 0) {
            if (Address == 0 || Result.EntryAddress != 0)
                return MtkWlanRamInvalid;
            Result.EntryAddress = Address;
        }
        for (unsigned Earlier = 0; Earlier < Index; ++Earlier) {
            const MTK_WLAN_RAM_REGION *Other = &Result.Regions[Earlier];
            if (Region->Route == Other->Route &&
                (uint64_t)Region->Destination < (uint64_t)Other->Destination + Other->Length &&
                (uint64_t)Other->Destination < (uint64_t)Region->Destination + Region->Length)
                return MtkWlanRamInvalidRange;
        }
        Result.PayloadBytes += Length;
    }
    if (Result.EntryAddress == 0)
        return MtkWlanRamInvalid;
    Result.RegionCount = (uint8_t)Count;
    *Plan = Result;
    return MtkWlanRamOk;
}
