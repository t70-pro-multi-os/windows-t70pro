/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_GPIO_OUTPUT_READY_INTERFACE_H
#define MTK_GPIO_OUTPUT_READY_INTERFACE_H
#include <guiddef.h>

/* An enabled interface on the controller signals support for the first
 * output write before ConnectIoPins. Match the resource provider and
 * enumerate active interfaces only. No file open or IOCTL is required.
 * Include <initguid.h> before this header in one translation unit per driver. */
DEFINE_GUID(GUID_DEVINTERFACE_MTK_GPIO_OUTPUT_READY,
    0x0cb3bc82, 0xca82, 0x4684, 0xab, 0x31, 0xdd, 0xca, 0x49, 0x82, 0x4e, 0x63);

#endif
