/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Fixed MT6789 registers the stock modem driver maps itself, outside the
 * MDM0 resources and the power owner's lease. */
#ifndef MTK_MDM_PLATFORM_H
#define MTK_MDM_PLATFORM_H
#include <ntddk.h>
#include <stdint.h>

typedef struct {
    uint8_t *Pages[8];
} MDM_PLATFORM;

NTSTATUS MdmPlatformMap(MDM_PLATFORM *Platform);
void MdmPlatformUnmap(MDM_PLATFORM *Platform);
/* Nonzero for an address outside the mapped registers. */
int MdmPlatformRead(const MDM_PLATFORM *Platform, uint64_t Address, uint32_t *Value);
int MdmPlatformWrite(const MDM_PLATFORM *Platform, uint64_t Address, uint32_t Value);
uint32_t MdmPlatformGpioInput(const MDM_PLATFORM *Platform, uint32_t Pin);
#endif
