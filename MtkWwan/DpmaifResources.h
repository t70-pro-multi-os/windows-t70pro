/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef MTK_DPMAIF_RESOURCES_H
#define MTK_DPMAIF_RESOURCES_H

#include <stddef.h>
#include <stdint.h>

typedef enum {
  MtkDpmaifResourceMemory = 0,
  MtkDpmaifResourceInterrupt = 1
} MTK_DPMAIF_RESOURCE_TYPE;

typedef enum {
  MtkDpmaifResourceSuccess = 0,
  MtkDpmaifResourceInvalid,
  MtkDpmaifResourceMismatch
} MTK_DPMAIF_RESOURCE_STATUS;

typedef struct {
  MTK_DPMAIF_RESOURCE_TYPE Type;
  uint64_t Start;
  uint32_t Length;
  uint8_t LevelTriggered;
  uint8_t ActiveHigh;
  uint8_t Shared;
} MTK_DPMAIF_RESOURCE;

typedef struct {
  uint64_t AoUlBase;
  uint64_t PdUlBase;
  uint64_t PdMdMiscBase;
  uint64_t PdSramBase;
  uint64_t CcciHandoffBase;
  uint32_t CcciHandoffLength;
  uint32_t Interrupt;
} MTK_DPMAIF_RESOURCE_MAP;

/* Normalized HANA6797 resource list from the tablet ACPI _CRS. */
MTK_DPMAIF_RESOURCE_STATUS MtkDpmaifMapResources(
  const MTK_DPMAIF_RESOURCE *Resources,
  size_t ResourceCount,
  MTK_DPMAIF_RESOURCE_MAP *Map
  );

#endif
