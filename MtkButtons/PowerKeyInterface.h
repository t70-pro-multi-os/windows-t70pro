/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_BUTTONS_POWER_KEY_INTERFACE_H
#define MTK_BUTTONS_POWER_KEY_INTERFACE_H

#include <wdm.h>

#define MTK_BUTTONS_POWER_KEY_INTERFACE_VERSION 1U
#define GUID_DEVINTERFACE_MTK_BUTTONS_POWER_KEY \
  {0x6bbec3b2,0x3907,0x4c60,{0x9b,0xe3,0xdc,0x6a,0x38,0x22,0x1f,0x8d}}
#define GUID_MTK_BUTTONS_POWER_KEY_QUERY_V1 \
  {0x0d1baad3,0x6063,0x4a4b,{0x98,0x8f,0x79,0x2c,0x76,0x98,0xd3,0x55}}

/*
 * Private WDF query interface exported by the HANA6790 MtkButtons device.
 * Discover the device with GUID_DEVINTERFACE_MTK_BUTTONS_POWER_KEY, then
 * query GUID_MTK_BUTTONS_POWER_KEY_QUERY_V1.
 *
 * Keep the queried interface referenced while calling
 * DrainCapturedPowerKey(Header.Context) at PASSIVE_LEVEL. The call makes
 * a zero-timeout attempt on the owner's work lock, reads and acknowledges
 * only MtkButtons' retained snapshot through its existing PMIC key lease, and
 * queues normal key delivery after releasing that lock. It exposes no
 * register or write operation.
 *
 * STATUS_SUCCESS means the snapshot was acknowledged; key delivery remains
 * asynchronous. STATUS_DEVICE_NOT_READY means MtkButtons is inactive or has
 * no key lease. STATUS_DEVICE_BUSY means the lock was unavailable immediately
 * or the PMIC owner refused ACK while another cause remains. Other NTSTATUS
 * values report IRQL, argument, or PMIC failures. The parent must resample its
 * PMIC root before unmasking and keep its source quarantined on any failure.
 */
typedef struct {
  INTERFACE Header;
  NTSTATUS (NTAPI *DrainCapturedPowerKey)(PVOID Context);
} MTK_BUTTONS_POWER_KEY_INTERFACE;

#endif
