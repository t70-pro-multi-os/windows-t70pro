// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_CPU_PPM_CORE_H
#define MTK_CPU_PPM_CORE_H
#include <stdint.h>

#define MTK_CPU_PPM_DOMAINS 2U
#define MTK_CPU_PPM_MAX_OPPS 32U
#define MTK_CPU_PPM_DOMAIN_OF(Uid) ((Uid) < 6U ? 0U : 1U)

/* OPPs from the fastest to the slowest. Performance is MHz weighted with the
 * stock capacity-dmips-mhz: Windows wants one scale for both core types (MSDN,
 * Platform Performance Thresholds) and multiplies it by MHz in 32 bits. */
typedef struct {
  uint32_t Count;
  uint32_t FrequencyKhz[MTK_CPU_PPM_MAX_OPPS];
  uint32_t Performance[MTK_CPU_PPM_MAX_OPPS];
} MTK_CPU_PPM_DOMAIN;

int MtkCpuPpmBuild(const uint32_t *FrequenciesKhz, uint32_t Count,
  uint32_t CapacityDmipsMhz, MTK_CPU_PPM_DOMAIN *Output);
/* Index of the slowest OPP that reaches Desired within [Minimum, Maximum],
 * like the stock cpufreq_table_find_index_dl. MinimumPerformance is the
 * absolute floor (MSDN PEP_PPM_PERF_SET): when it exceeds the ceiling, the
 * floor wins. */
uint32_t MtkCpuPpmSelect(const MTK_CPU_PPM_DOMAIN *Domain, uint32_t Minimum,
                         uint32_t Desired, uint32_t Maximum);
/* ACPI0007 UID and the explicit CPU0..CPU7 namespace paths map to logical IDs. */
int MtkCpuPpmUidFromDeviceId(const uint16_t *DeviceId,uint32_t Characters,uint32_t *Uid);
#endif
