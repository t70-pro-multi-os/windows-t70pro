/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_MDM_PHONE_IO_H
#define MTK_MDM_PHONE_IO_H
/* Include ntifs.h or windows.h and winioctl.h first. The contract has no
 * pointers, native handles, arbitrary AT strings or user-supplied lengths. */
#include "MdmPhone.h"
static const GUID MdmPhoneInterface = {
    0xb872ebf5, 0xdcc5, 0x4698, {0x9c, 0x27, 0xec, 0x6b, 0xf9, 0x40, 0xb5, 0xc9}
};
#define MDM_PHONE_REFERENCE L"CellularPhone"
#define IOCTL_MDM_PHONE_STATUS CTL_CODE(FILE_DEVICE_NETWORK, 0xBD0, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_MDM_PHONE_REQUEST CTL_CODE(FILE_DEVICE_NETWORK, 0xBD1, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
C_ASSERT(sizeof(MDM_PHONE_STATUS) == 68);
C_ASSERT(sizeof(MDM_PHONE_REQUEST) == 44);
#endif
