/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "SensorModel.h"
#include "SensorInfo.h"

static const MTK_SENSOR_POWER_STEP Ov8856Power[] = OV8856_POWER_ON;

const MTK_SENSOR_DESC MtkSensorOv8856 = {"ov8856", OV8856_SENSOR_ID, MTK_SENSOR_SLOT_FRONT, MtkSensorIdOmni16, MtkSensorExposureOv8856, 2,
     OV8856_ADDRESSES, OV8856_ADDRESS_COUNT, OV8856_LANES, OV8856_BAYER,
     OV8856_POWER_STEPS, Ov8856Power, 0, &Ov8856InitTable, &Ov8856PreviewTable, &Ov8856PreviewRmwTable,
     &Ov8856PreviewPostTable, &Ov8856StreamOnDerivedTable, &Ov8856StreamOffDerivedTable,
     OV8856_PREVIEW_WIDTH, OV8856_PREVIEW_HEIGHT, OV8856_PREVIEW_PCLK, OV8856_PREVIEW_LINE_LENGTH,
     OV8856_PREVIEW_FRAME_LENGTH, 0, LANE_MBPS(OV8856),
     /* set_gain() clamps to BASEGAIN..16 * BASEGAIN. */
     OV8856_MARGIN, OV8856_MIN_SHUTTER, OV8856_MAX_FRAME_LENGTH, 64u, 1024u, OV8856_PREVIEW_FPS10,
     CCM_SHARED, 483u, 408u, MTK_SENSOR_CSI_RAW10};

MTK_SENSOR_STATUS MtkOv8856WriteExposure(MTK_SENSOR *S, uint32_t Lines, uint32_t FrameLength, uint32_t Gain)
{
    FrameLength = ((FrameLength + 1u) >> 1) << 1;
    MTK_SENSOR_STATUS R = MtkSensorWriteRegister(S, 0x380E, (uint8_t)(FrameLength >> 8));
    if (!R) R = MtkSensorWriteRegister(S, 0x380F, (uint8_t)FrameLength);
    if (!R) R = MtkSensorWriteRegister(S, 0x3502, (uint8_t)(Lines << 4));
    if (!R) R = MtkSensorWriteRegister(S, 0x3501, (uint8_t)(Lines >> 4));
    if (!R) R = MtkSensorWriteRegister(S, 0x3500, (uint8_t)((Lines >> 12) & 0x0F));
    uint32_t RegisterGain = Gain * 2u;
    if (!R) R = MtkSensorWriteRegister(S, 0x3508, (uint8_t)(RegisterGain >> 8));
    if (!R) R = MtkSensorWriteRegister(S, 0x3509, (uint8_t)RegisterGain);
    return R;
}
