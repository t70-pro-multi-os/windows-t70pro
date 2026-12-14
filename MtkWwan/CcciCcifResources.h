/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef MTK_CCCI_CCIF_RESOURCES_H
#define MTK_CCCI_CCIF_RESOURCES_H

#include <stddef.h>
#include <stdint.h>

typedef enum {
  MtkCcciCcifResourceMemory = 0,
  MtkCcciCcifResourceInterrupt = 1
} MTK_CCCI_CCIF_RESOURCE_TYPE;

typedef enum {
  MtkCcciCcifResourceSuccess = 0,
  MtkCcciCcifResourceInvalid,
  MtkCcciCcifResourceMismatch
} MTK_CCCI_CCIF_RESOURCE_STATUS;

typedef struct {
  MTK_CCCI_CCIF_RESOURCE_TYPE Type;
  uint64_t Start;
  uint32_t Length;
  uint8_t LevelTriggered;
  uint8_t ActiveHigh;
  uint8_t Shared;
} MTK_CCCI_CCIF_RESOURCE;

typedef struct {
  uint64_t ApBase;
  uint64_t ModemBase;
  uint32_t DataInterrupt;
  uint32_t ExceptionInterrupt;
} MTK_CCCI_CCIF_RESOURCE_MAP;

/* Raw ACPI HANA6798 CCF0 _CRS, matched against the tablet CCIF DT order. */
MTK_CCCI_CCIF_RESOURCE_STATUS MtkCcciCcifMapResources(
  const MTK_CCCI_CCIF_RESOURCE *Resources,
  size_t ResourceCount,
  MTK_CCCI_CCIF_RESOURCE_MAP *Map
  );

#endif
