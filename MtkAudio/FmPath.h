// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_FM_PATH_H
#define MTK_FM_PATH_H
#include "AfeFormatUpdate.h"
#include "AfeCapture.h"
/* FM receive path in the AFE, from snd_soc_mt6789_afe (mt6789-dai-i2s.c
 * CONNSYS_I2S hw_params/trigger, mt6789-afe-pcm.c memif_data[VUL2] and
 * irq_data[MT6789_IRQ_14], mt6789-afe-control interconnect UL3 <- I34/I35):
 *
 *   receiver I2S (master, 32 kHz, connsys pad) -> AFE_CONNSYS_I2S (slave)
 *   -> ASRC 2CH (32 kHz in, 48 kHz out) -> I34/I35 -> O32/O33 -> VUL2 (UL3)
 *   -> DRAM ring, IRQ14 per period.
 *
 * Start (each call one transaction under the AFE interrupt lock):
 *   ClockOn, Configure, Connsys, Route(1), MemifEnable, >= 300 us outside the
 *   lock, StartIrq, Trigger.
 * Stop, also the rollback of a failed start from the failed step back:
 *   MemifStop, ConnsysStop, Route(0), ClockOff.
 * The memif (front end) is triggered before CONNSYS I2S (back end) on start
 * and on stop, as the stock DPCM order PRE does for this capture path.
 * MemifEnable also routes IRQ14 to the AP (AFE_IRQ_MCU_SCP_EN 0x3d4 off,
 * AFE_IRQ_MCU_EN 0x3b4 on) and MemifStop unroutes it again, so outside a
 * running stream an IRQ14 status bit is never seen by the AFE ISR. Every
 * expect is a single readback; nothing polls. */
typedef struct {
  uint32_t Completed;   /* every access returned and every check held */
  uint32_t Offset;      /* register of the first failed access or check */
  uint32_t Value;       /* value read or written there */
  int32_t Status;       /* transport status, or nonzero for a failed check */
} MTK_FM_PATH_RESULT;
#define MTK_FM_IRQ14 (UINT32_C(1) << 14)
#define MTK_FM_VUL2_ON (UINT32_C(1) << 19)
#define MTK_FM_ASRC_GATE (UINT32_C(1) << 12) /* AUDIO_TOP_CON1 PDN_CONNSYS_I2S_ASRC */
/* AUDIO_TOP_CON1 (0x004) bit 12 gates the ASRC clock (parent audio_ck). Stock
 * never enables it and runs with its boot state. ClockOn clears it only when
 * it is set and then reports *Cleared = 1 (also when that write failed, so the
 * rollback restores it); it expects the bit clear. ClockOff sets it again
 * only when Cleared, and expects it set. */
MTK_FM_PATH_RESULT MtkFmPathClockOn(const MTK_AFE_FORMAT_IO *Io,uint32_t *Cleared);
MTK_FM_PATH_RESULT MtkFmPathClockOff(const MTK_AFE_FORMAT_IO *Io,uint32_t Cleared);
/* The stopped VUL2 memif: ring base/end and format 48 kHz stereo S16 (MODE
 * 10, MONO 0, HALIGN 0, HD_MODE 0). Bit 15 of AFE_VUL2_CON0 is a command and
 * is never written back. Requires VUL2_ON clear before and after. */
MTK_FM_PATH_RESULT MtkFmPathConfigure(const MTK_AFE_CAPTURE_BUFFER *Buffer,const MTK_AFE_FORMAT_IO *Io);
/* CONNSYS I2S slave, I2S format, 16-bit, connsys pad, I2S_MODE 48 kHz, ASRC
 * used (BYPSRC 0); ASRC 2CH 32 kHz in, 48 kHz out, stereo, calibration
 * values; every enable bit still 0. */
MTK_FM_PATH_RESULT MtkFmPathConnsys(const MTK_AFE_FORMAT_IO *Io);
/* UL3_CH1 <- CONNSYS_I2S_CH1 (AFE_CONN32_1 0x980 bit 2), UL3_CH2 <-
 * CONNSYS_I2S_CH2 (AFE_CONN33_1 0x984 bit 3). */
MTK_FM_PATH_RESULT MtkFmPathRoute(const MTK_AFE_FORMAT_IO *Io,uint32_t On);
/* IRQ14 routed to the AP, then VUL2_ON via the SET alias. */
MTK_FM_PATH_RESULT MtkFmPathMemifEnable(const MTK_AFE_FORMAT_IO *Io);
/* PeriodFrames: 1..0x3ffff frames per IRQ14. Count, mode 48 kHz, IRQ14 on. */
MTK_FM_PATH_RESULT MtkFmPathStartIrq(const MTK_AFE_FORMAT_IO *Io,uint32_t PeriodFrames);
/* Back end: I2S_EN, ASRC CALI_EN, CHSET_STR_CLR, ASM_ON. */
MTK_FM_PATH_RESULT MtkFmPathTrigger(const MTK_AFE_FORMAT_IO *Io);
/* VUL2_ON via the CLR alias, IRQ14 off, IRQ14 unrouted, IRQ14 status
 * cleared; expects VUL2_ON clear. Safe to repeat. */
MTK_FM_PATH_RESULT MtkFmPathMemifStop(const MTK_AFE_FORMAT_IO *Io);
/* ASM_ON 0, CALI_EN 0, I2S_EN 0, BYPSRC 1. Safe to repeat. */
MTK_FM_PATH_RESULT MtkFmPathConnsysStop(const MTK_AFE_FORMAT_IO *Io);
/* The running VUL2 write position inside this ring (cursor high, low, high;
 * three attempts). Requires VUL2_ON set. */
MTK_FM_PATH_RESULT MtkFmPathPosition(const MTK_AFE_CAPTURE_BUFFER *Buffer,const MTK_AFE_FORMAT_IO *Io,
  uint32_t *ByteOffset);
#endif
