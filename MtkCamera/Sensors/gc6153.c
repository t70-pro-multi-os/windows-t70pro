/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "SensorModel.h"
#include "SensorInfo.h"

static const MTK_SENSOR_POWER_STEP Gc6153Power[] = GC6153_POWER_ON;

/* The shipping GC6153 table sets a 1600x1200 window although the part
 * and mode declaration are QVGA. This descriptor exposes the probe only. */
const MTK_SENSOR_DESC MtkSensorGc6153 = {.Name = "gc6153", .Id = GC6153_SENSOR_ID, .Slot = MTK_SENSOR_SLOT_AUX_REAR,
     .IdKind = MtkSensorIdGalaxyCore16, .ExposureKind = MtkSensorExposureUnsupported,
     .RegisterBytes = 1, .Addresses = GC6153_ADDRESSES, .AddressCount = GC6153_ADDRESS_COUNT,
     .PowerSteps = GC6153_POWER_STEPS, .Power = Gc6153Power};
