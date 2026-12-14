/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_WLAN_FIRMWARE_H
#define MTK_WLAN_FIRMWARE_H

#include <stddef.h>
#include <stdint.h>

#define MTK_WLAN_RAM_MAX_REGIONS 8U

typedef enum {
    MtkWlanRamCommandDma,
    MtkWlanRamEmiCopy
} MTK_WLAN_RAM_ROUTE;

typedef struct {
    size_t ImageOffset;
    uint32_t Length;
    uint32_t Destination;
    uint8_t Features;
    MTK_WLAN_RAM_ROUTE Route;
} MTK_WLAN_RAM_REGION;

typedef struct {
    MTK_WLAN_RAM_REGION Regions[MTK_WLAN_RAM_MAX_REGIONS];
    uint32_t EntryAddress;
    size_t PayloadBytes;
    uint8_t RegionCount;
} MTK_WLAN_RAM_PLAN;

typedef enum {
    MtkWlanRamOk,
    MtkWlanRamInvalid,
    MtkWlanRamUnsupported,
    MtkWlanRamInvalidRange
} MTK_WLAN_RAM_STATUS;

/* Decode the tablet CONNAC v2 WLAN RAM file into command and EMI transfers.
 * Command destinations are firmware addresses; EMI destinations are offsets
 * into the CONN reservation. The caller must independently authenticate the
 * image and acquire the WLAN hardware lease before using the plan for I/O. */
MTK_WLAN_RAM_STATUS MtkWlanRamPlan(
    const uint8_t *Image, size_t ImageBytes, MTK_WLAN_RAM_PLAN *Plan);

#endif
