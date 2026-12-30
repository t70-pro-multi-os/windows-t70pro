/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "SensorModel.h"
#include "SensorInfo.h"

static const MTK_SENSOR_POWER_STEP Gc030aPower[] = GC030A_POWER_ON;

const MTK_SENSOR_DESC MtkSensorGc030a = {"gc030a", GC030A_SENSOR_ID, MTK_SENSOR_SLOT_AUX_REAR, MtkSensorIdGalaxyCore16, MtkSensorExposureGc030a, 1,
     GC030A_ADDRESSES, GC030A_ADDRESS_COUNT, GC030A_LANES, GC030A_BAYER,
     /* Init sets VGA; the stock preview table only opens the CSI output. */
     GC030A_POWER_STEPS, Gc030aPower, 0, &Gc030aInitTable, 0, 0, 0,
     &Gc030aStreamOnDerivedTable, &Gc030aStreamOffDerivedTable,
     GC030A_PREVIEW_WIDTH, GC030A_PREVIEW_HEIGHT, GC030A_PREVIEW_PCLK, GC030A_PREVIEW_LINE_LENGTH,
     GC030A_PREVIEW_FRAME_LENGTH, 0, LANE_MBPS(GC030A),
     /* set_shutter() floors at 6; set_dummy() never programs frame length.
      * Keep exposure within the frame budget for the advertised VGA mode. */
     GC030A_MARGIN, 6u, GC030A_PREVIEW_FRAME_LENGTH, 64u, GC030A_MAX_GAIN, GC030A_PREVIEW_FPS10,
     CCM_SHARED, 641u, 381u, MTK_SENSOR_CSI_RAW10};

MTK_SENSOR_STATUS MtkGc030aWriteExposure(MTK_SENSOR *S, uint32_t Lines, uint32_t Gain)
{
    static const uint16_t AnalogGain[] = {64, 91, 126, 178, 242};
    unsigned Stage = sizeof(AnalogGain) / sizeof(AnalogGain[0]) - 1u;
    uint32_t PreGain;
    MTK_SENSOR_STATUS R;

    while (Gain < AnalogGain[Stage]) --Stage;
    PreGain = 64u * Gain / AnalogGain[Stage];
    R = MtkSensorWriteRegister(S, 0xFE, 0x00);
    if (!R) R = MtkSensorWriteRegister(S, 0x04, (uint8_t)Lines);
    if (!R) R = MtkSensorWriteRegister(S, 0x03, (uint8_t)((Lines >> 8) & 0x0Fu));
    if (!R) R = MtkSensorWriteRegister(S, 0xB6, (uint8_t)Stage);
    if (!R) R = MtkSensorWriteRegister(S, 0xB1, (uint8_t)(PreGain >> 6));
    if (!R) R = MtkSensorWriteRegister(S, 0xB2, (uint8_t)((PreGain << 2) & 0xFCu));
    return R;
}
