// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_BTIF_THERMAL_H
#define MTK_BTIF_THERMAL_H
/* Private kernel client. FILE_DEVICE_UNKNOWN, function 0x841, buffered,
 * FILE_READ_ACCESS. No input, one signed LONG in whole degrees Celsius. */
#define IOCTL_MTK_BTIF_TEMPERATURE 0x00226104U
static const GUID MtkBtifTemperatureInterface = {
    0x9a49de9b, 0x3bad, 0x4d08, {0x97,0xb1,0xb6,0xa0,0x72,0x9b,0x41,0x38}
};
#endif
