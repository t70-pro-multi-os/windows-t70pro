/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_CAMERA_MAIN_POWER_H
#define MTK_CAMERA_MAIN_POWER_H

#include "CameraMainIsp.h"

typedef enum {
    MtkCamMainSpm,
    MtkCamMainRawClock,
    MtkCamMainSmiCommon,
    MtkCamMainLarb
} MTK_CAM_MAIN_POWER_REGION;

typedef struct {
    void *Context;
    int (*Read)(void *Context, MTK_CAM_MAIN_POWER_REGION Region, uint32_t Offset, uint32_t *Value);
    int (*Write)(void *Context, MTK_CAM_MAIN_POWER_REGION Region, uint32_t Offset, uint32_t Value);
    int (*WriteDomain)(void *Context, MTK_CAM_MAIN_ENGINE Engine, uint32_t Value);
    void (*DelayUs)(void *Context, unsigned Microseconds);
} MTK_CAM_MAIN_POWER_IO;

typedef struct {
    MTK_CAM_MAIN_POWER_IO Io;
    MTK_CAM_MAIN_ENGINE Engine;
    uint8_t Owned;
    uint8_t ClockTouched;
    uint8_t Online;
    uint8_t PortsModified;
    uint32_t OriginalPorts[2];
} MTK_CAM_MAIN_POWER;

/* Use the selected engine's RAW clock and SMI common windows. The
 * caller serializes access and retains the upstream CAM power lease
 * until both raw power acknowledgements have gone low. */
MTK_CAM_STATUS MtkCamMainPowerInitialize(MTK_CAM_MAIN_POWER *Power, MTK_CAM_MAIN_ENGINE Engine,
    const MTK_CAM_MAIN_POWER_IO *Io);
MTK_CAM_STATUS MtkCamMainPowerOn(MTK_CAM_MAIN_POWER *Power);
/* Bind the selected RAW larb's IMGO and CQI ports to IOMMU bank 2.
 * The owner already holds a valid bank-2 mapping and has fenced CAM. */
MTK_CAM_STATUS MtkCamMainRouteDma(MTK_CAM_MAIN_POWER *Power);
MTK_CAM_STATUS MtkCamMainPowerOff(MTK_CAM_MAIN_POWER *Power, int DmaRetired);

#endif
