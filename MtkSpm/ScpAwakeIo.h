/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_SCP_AWAKE_IO_H
#define MTK_SCP_AWAKE_IO_H

#include <devioctl.h>

/* SPM0 owns INFRACFG_AO. The sensor driver can only acquire or release
 * the SCP A awake vote through this interface. There is no I/O buffer. */
static const GUID GUID_DEVINTERFACE_MTK_SCP_AWAKE =
    {0xa8e3c385, 0xffc2, 0x4382, {0xb8, 0x77, 0xa0, 0x14, 0xdd, 0x96, 0x6e, 0x2d}};
#define MTK_SCP_AWAKE_REFERENCE L"ScpAwake"
#define IOCTL_MTK_SCP_AWAKE_ACQUIRE CTL_CODE(FILE_DEVICE_UNKNOWN, 0x8A1, METHOD_BUFFERED, FILE_WRITE_ACCESS)
#define IOCTL_MTK_SCP_AWAKE_RELEASE CTL_CODE(FILE_DEVICE_UNKNOWN, 0x8A2, METHOD_BUFFERED, FILE_WRITE_ACCESS)

#endif
