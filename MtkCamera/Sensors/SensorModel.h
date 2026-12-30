/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_CAMERA_SENSOR_MODEL_H
#define MTK_CAMERA_SENSOR_MODEL_H

#include "../CameraSensor.h"

#define LANE_MBPS(P) ((uint32_t)((uint64_t)((P##_PREVIEW_PIXEL_RATE) ? (P##_PREVIEW_PIXEL_RATE) : \
    (P##_PREVIEW_PCLK)) * (P##_RAW_BITS) / (P##_LANES) / 1000000u))

/* Stock D65 colour matrix (Q10) shared by OV13B10, OV13855, OV8856 and GC030A.
 * gen_tuning.py reads the matrix and per-sensor gains from the Android tuning. */
#define CCM_SHARED {1736, -726, 14, -50, 1248, -174, 194, -1028, 1858}

extern const MTK_SENSOR_DESC MtkSensorOv13b10;
extern const MTK_SENSOR_DESC MtkSensorOv13855;
extern const MTK_SENSOR_DESC MtkSensorOv8856;
extern const MTK_SENSOR_DESC MtkSensorOv08d10;
extern const MTK_SENSOR_DESC MtkSensorGc6153;
extern const MTK_SENSOR_DESC MtkSensorGc030a;

MTK_SENSOR_STATUS MtkSensorWriteRegister(MTK_SENSOR *S, uint16_t Register, uint8_t Value);
MTK_SENSOR_STATUS MtkSensorWriteOmniExposure(MTK_SENSOR *S, uint32_t FrameLength,
    uint32_t Shutter, uint32_t RegisterGain);

MTK_SENSOR_STATUS MtkOv13b10WriteExposure(MTK_SENSOR *S, uint32_t Lines, uint32_t FrameLength, uint32_t Gain);
MTK_SENSOR_STATUS MtkOv13855WriteExposure(MTK_SENSOR *S, uint32_t Lines, uint32_t FrameLength, uint32_t Gain);
MTK_SENSOR_STATUS MtkOv8856WriteExposure(MTK_SENSOR *S, uint32_t Lines, uint32_t FrameLength, uint32_t Gain);
MTK_SENSOR_STATUS MtkOv08d10WriteExposure(MTK_SENSOR *S, uint32_t Lines, uint32_t FrameLength, uint32_t Gain);
MTK_SENSOR_STATUS MtkGc030aWriteExposure(MTK_SENSOR *S, uint32_t Lines, uint32_t Gain);

#endif
