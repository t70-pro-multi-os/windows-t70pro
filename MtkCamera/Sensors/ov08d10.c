/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "SensorModel.h"
#include "SensorInfo.h"

#define CCM_OV08D10 {2416, -658, -734, -582, 2300, -694, -264, -722, 2010}

static const MTK_SENSOR_POWER_STEP Ov08d10Power[] = OV08D10_POWER_ON;

const MTK_SENSOR_DESC MtkSensorOv08d10 = {"ov08d10", OV08D10_SENSOR_ID, MTK_SENSOR_SLOT_FRONT, MtkSensorIdPaged16, MtkSensorExposureOv08d10, 1,
     OV08D10_ADDRESSES, OV08D10_ADDRESS_COUNT, OV08D10_LANES, OV08D10_BAYER,
     OV08D10_POWER_STEPS, Ov08d10Power, &Ov08d10OpenPreIdProbeTable, &Ov08d10InitTable, &Ov08d10PreviewTable, 0, 0,
     &Ov08d10StreamOnTable, &Ov08d10StreamOffTable,
     OV08D10_PREVIEW_WIDTH, OV08D10_PREVIEW_HEIGHT, OV08D10_PREVIEW_PCLK, OV08D10_PREVIEW_LINE_LENGTH,
     OV08D10_PREVIEW_FRAME_LENGTH, OV08D10_PREVIEW_VBLANK_CONVERT, LANE_MBPS(OV08D10),
     OV08D10_MARGIN, OV08D10_MIN_SHUTTER, OV08D10_MAX_FRAME_LENGTH, 64u, OV08D10_MAX_GAIN, OV08D10_PREVIEW_FPS10,
     CCM_OV08D10, 491u, 350u, MTK_SENSOR_CSI_RAW10};

MTK_SENSOR_STATUS MtkOv08d10WriteExposure(MTK_SENSOR *S, uint32_t Lines, uint32_t FrameLength, uint32_t Gain)
{
    /* The common exposure limits keep the stock long-exposure branch out
     * of this mode. The sensor takes half-line units for shutter and blanking. */
    uint32_t Blanking = ((FrameLength & ~1u) - S->Desc->VblankConvert) * 2u;
    uint32_t Shutter = Lines * 2u;
    MTK_SENSOR_STATUS R = MtkSensorWriteRegister(S, 0xFD, 0x01);
    if (!R) R = MtkSensorWriteRegister(S, 0x05, (uint8_t)((Blanking & 0x7F00u) >> 8));
    if (!R) R = MtkSensorWriteRegister(S, 0x06, (uint8_t)Blanking);
    if (!R) R = MtkSensorWriteRegister(S, 0x01, 0x01);
    if (!R) R = MtkSensorWriteRegister(S, 0xFD, 0x01);
    if (!R) R = MtkSensorWriteRegister(S, 0x02, (uint8_t)(Shutter >> 16));
    if (!R) R = MtkSensorWriteRegister(S, 0x03, (uint8_t)(Shutter >> 8));
    if (!R) R = MtkSensorWriteRegister(S, 0x04, (uint8_t)Shutter);
    if (!R) R = MtkSensorWriteRegister(S, 0x01, 0x01);
    if (!R) R = MtkSensorWriteRegister(S, 0xFD, 0x01);
    if (!R) R = MtkSensorWriteRegister(S, 0x24, (uint8_t)(Gain / 4u));
    if (!R) R = MtkSensorWriteRegister(S, 0x01, 0x01);
    return R;
}
