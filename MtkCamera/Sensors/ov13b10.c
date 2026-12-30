/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "SensorModel.h"
#include "SensorInfo.h"

static const MTK_SENSOR_POWER_STEP Ov13b10Power[] = OV13B10_POWER_ON;

const MTK_SENSOR_DESC MtkSensorOv13b10 = {"ov13b10", OV13B10_SENSOR_ID, MTK_SENSOR_SLOT_REAR, MtkSensorIdOmni24, MtkSensorExposureOv13b10, 2,
     OV13B10_ADDRESSES, OV13B10_ADDRESS_COUNT, OV13B10_LANES, OV13B10_BAYER,
     OV13B10_POWER_STEPS, Ov13b10Power, 0, &Ov13b10InitTable, &Ov13b10PreviewTable, 0, 0,
     &Ov13b10StreamOnTable, &Ov13b10StreamOffTable,
     OV13B10_PREVIEW_WIDTH, OV13B10_PREVIEW_HEIGHT, OV13B10_PREVIEW_PCLK, OV13B10_PREVIEW_LINE_LENGTH,
     OV13B10_PREVIEW_FRAME_LENGTH, 0, LANE_MBPS(OV13B10),
     OV13B10_MARGIN, OV13B10_MIN_SHUTTER, OV13B10_MAX_FRAME_LENGTH, 64u, OV13B10_MAX_GAIN, OV13B10_PREVIEW_FPS10,
     CCM_SHARED, 511u, 344u, MTK_SENSOR_CSI_RAW10};

MTK_SENSOR_STATUS MtkOv13b10WriteExposure(MTK_SENSOR *S, uint32_t Lines, uint32_t FrameLength, uint32_t Gain)
{
    uint32_t RegisterGain = Gain * 256u / 64u;
    if (RegisterGain < 0x100u) RegisterGain = 0x100u;
    if (RegisterGain > 0xF80u) RegisterGain = 0xF80u;
    return MtkSensorWriteOmniExposure(S, FrameLength & ~1u, Lines & ~1u, RegisterGain);
}
