// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_CAPTURE_MEMIF_H
#define MTK_CAPTURE_MEMIF_H
#include "AfeFormatUpdate.h"
/* VUL12 ("UL1" capture DAI) trigger on IRQ13, from snd_soc_mt6789_afe
 * mt6789-afe-pcm.c mt6789_fe_trigger and irq_data[MT6789_IRQ_13]:
 *   START: memif enable (AFE_AGENT_ON_SET 0x1b04, VUL12_ON bit 31), udelay(300)
 *          for periods up to 10 ms, IRQ13 count (AFE_IRQ_MCU_CNT13 0x608
 *          [17:0]), IRQ13 rate (AFE_IRQ_MCU_CON2 0x2e8 [23:20], 48 kHz = 10),
 *          IRQ13 on (AFE_IRQ_MCU_CON0 0x3a0 bit 13);
 *   STOP:  memif disable (AFE_AGENT_ON_CLR 0x1b08), IRQ13 off, clear IRQ13
 *          status (AFE_IRQ_MCU_CLR 0x3a8 bit 13).
 * Enable additionally routes IRQ13 to the AP (AFE_IRQ_MCU_SCP_EN 0x3d4 off,
 * AFE_IRQ_MCU_EN 0x3b4 on), as the render path does for IRQ0, because no SCP
 * firmware owns the uplink here. The SET/CLR aliases receive only bit 31, and
 * AFE_AGENT_ON (0x1b00) is read back to confirm the agent state.
 * Each call is one transaction under the AFE interrupt lock; the caller
 * waits the stock 300 us at PASSIVE_LEVEL between Enable and StartIrq.
 * VUL12 addresses and format must already be programmed (AfeCapture.h). */
typedef struct {
  uint32_t Completed;   /* every access returned and every check held */
  uint32_t Offset;      /* register of the first failed access or check */
  uint32_t Value;       /* value read or written there */
  int32_t Status;       /* transport status, or nonzero for a failed check */
} MTK_CAPTURE_MEMIF_RESULT;
#define MTK_CAPTURE_IRQ13 (UINT32_C(1) << 13)
#define MTK_CAPTURE_VUL12_ON (UINT32_C(1) << 31)
MTK_CAPTURE_MEMIF_RESULT MtkCaptureMemifEnable(const MTK_AFE_FORMAT_IO *Io);
/* PeriodFrames: 1..0x3ffff frames per IRQ13. */
MTK_CAPTURE_MEMIF_RESULT MtkCaptureMemifStartIrq(const MTK_AFE_FORMAT_IO *Io,uint32_t PeriodFrames);
/* Safe to repeat; verifies the VUL12 agent bit is clear afterwards. */
MTK_CAPTURE_MEMIF_RESULT MtkCaptureMemifStop(const MTK_AFE_FORMAT_IO *Io);
#endif
