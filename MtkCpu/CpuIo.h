// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_CPU_IO_H
#define MTK_CPU_IO_H

/* Stock mediatek-cpufreq-hw_main.c: cpufreq_mtk_offsets (lines 65-72), the
 * state bits and their 300 ms (30-33) and the MHz field of a table entry,
 * wider in table version 2 (27-28). */
#define CPU_LUT 0x00
#define CPU_ENABLE 0x84
#define CPU_PERFORMANCE 0x88
#define CPU_STATE 0x8c
#define CPU_STATE_CPUFREQ 1u
#define CPU_STATE_SVS 2u
#define CPU_STATE_TIMEOUT_MS 300
#define CPU_LUT_MHZ 0xfffu
#define CPU_LUT_MHZ_V2 0x3fffu
#endif
