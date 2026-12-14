// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_CPU_IO_H
#define MTK_CPU_IO_H

// Input is one ULONG domain index. Frequencies in the reply are in kHz.
DEFINE_GUID(GUID_DEVINTERFACE_MTK_CPU, 0xa07d9c40, 0xe66a, 0x498c,
    0x9a, 0xf5, 0x48, 0x76, 0x72, 0xe5, 0x79, 0x39);

#define IOCTL_MTK_CPU_QUERY_DOMAIN CTL_CODE(FILE_DEVICE_UNKNOWN, 0x800, METHOD_BUFFERED, FILE_READ_ACCESS)
/* Input is a domain and an exact table frequency in kHz. Success means the
 * controller accepted the request. There is no output buffer. */
#define IOCTL_MTK_CPU_SET_OPP CTL_CODE(FILE_DEVICE_UNKNOWN, 0x801, METHOD_BUFFERED, FILE_WRITE_ACCESS)

typedef struct {
    ULONG Domain;
    ULONG FrequencyKhz;
} MTK_CPU_TARGET;
#define MTK_CPU_DOMAIN_COUNT 2
#define MTK_CPU_MAX_OPPS 32

typedef struct {
    ULONG ControllerValue;
    ULONG RequestedKhz;
    ULONG FrequencyCount;
    ULONG FrequenciesKhz[MTK_CPU_MAX_OPPS];
} MTK_CPU_READING;
#endif
