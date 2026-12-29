// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

/* Read-only, counter-only snapshot on the T70 USB host interface. */
#define IOCTL_MTK_USB_READ_STATS CTL_CODE(FILE_DEVICE_UNKNOWN, 0x8B1, METHOD_BUFFERED, FILE_READ_ACCESS)
#define MTK_USB_STATS_VERSION 1U
typedef struct {
  ULONG Version, Size;
  ULONGLONG SampleUs;  /* monotonic interrupt time at the query */
  ULONGLONG Works, BusyUs, SpinUs, Packets;
  ULONG Interrupts, DpcRuns, PipeFaults, Reserved;
} MTK_USB_STATS;
