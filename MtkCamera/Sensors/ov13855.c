/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "SensorModel.h"
#include "SensorInfo.h"

static const MTK_SENSOR_POWER_STEP Ov13855Power[] = OV13855_POWER_ON;

const MTK_SENSOR_DESC MtkSensorOv13855 = {"ov13855", OV13855_SENSOR_ID, MTK_SENSOR_SLOT_REAR, MtkSensorIdOmni16, MtkSensorExposureOv13855, 2,
     OV13855_ADDRESSES, OV13855_ADDRESS_COUNT, OV13855_LANES, OV13855_BAYER,
     OV13855_POWER_STEPS, Ov13855Power, 0, &Ov13855InitTable, &Ov13855PreviewTable, &Ov13855PreviewRmwTable, 0,
     &Ov13855StreamOnTable, &Ov13855StreamOffTable,
     OV13855_PREVIEW_WIDTH, OV13855_PREVIEW_HEIGHT, OV13855_PREVIEW_PCLK, OV13855_PREVIEW_LINE_LENGTH,
     OV13855_PREVIEW_FRAME_LENGTH, 0, LANE_MBPS(OV13855),
     /* gain2reg() caps the register at 0x7c0 (15.5x). */
     OV13855_MARGIN, OV13855_MIN_SHUTTER, OV13855_MAX_FRAME_LENGTH, 64u, 992u, OV13855_PREVIEW_FPS10,
     CCM_SHARED, 641u, 381u, MTK_SENSOR_CSI_RAW10};

MTK_SENSOR_STATUS MtkOv13855WriteExposure(MTK_SENSOR *S, uint32_t Lines, uint32_t FrameLength, uint32_t Gain)
{
    uint32_t RegisterGain = Gain * 2u;
    if (RegisterGain > 0x7C0u) RegisterGain = 0x7C0u;
    return MtkSensorWriteOmniExposure(S, FrameLength & ~1u, ((Lines & ~1u) << 4) & 0xFFFFFu, RegisterGain);
}
