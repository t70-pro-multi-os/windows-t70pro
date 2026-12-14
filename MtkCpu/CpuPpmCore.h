// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_CPU_PPM_CORE_H
#define MTK_CPU_PPM_CORE_H
#include <stdint.h>

#define MTK_CPU_PPM_DOMAINS 2U
#define MTK_CPU_PPM_MAX_OPPS 32U

typedef struct {
  uint32_t Count;
  uint32_t FrequencyKhz[MTK_CPU_PPM_MAX_OPPS];
  uint32_t Performance[MTK_CPU_PPM_MAX_OPPS];
  uint32_t HighestPerformance,NominalPerformance;
  uint32_t LowestNonlinearPerformance,LowestPerformance;
} MTK_CPU_PPM_DOMAIN;

/* Capacities are stock capacity-dmips-mhz values from the effective DTB. */
int MtkCpuPpmBuild(const uint32_t *FrequenciesKhz, uint32_t Count,
  uint32_t CapacityDmipsMhz, MTK_CPU_PPM_DOMAIN *Output);
/* Select the closest supported state inside the requested min/max window. */
int MtkCpuPpmSelect(const MTK_CPU_PPM_DOMAIN *Domain,uint32_t Minimum,
  uint32_t Desired,uint32_t Maximum,uint32_t *FrequencyKhz);
/* ACPI0007 UID and the explicit CPU0..CPU7 namespace paths map to logical IDs. */
int MtkCpuPpmUidFromDeviceId(const uint16_t *DeviceId,uint32_t Characters,uint32_t *Uid);
#endif
