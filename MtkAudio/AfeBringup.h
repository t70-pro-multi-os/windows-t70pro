// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef T70_AFE_BRINGUP_H
#define T70_AFE_BRINGUP_H
#include "AfeFormatUpdate.h"
/* AFE-internal (0x11210000) stock sequences. Every external prerequisite
 * (audio MTCMOS, infra/topckgen clocks, APLL2, pinmux) must already have been
 * verified by T70AudioPlatformCheck: AFE MMIO is never touched before that.
 * Read-modify-writes write only when the value changes (regmap_update_bits).
 * First failure stops; earlier writes stay applied. Caller serializes.
 * Stock sources (kernel-reference mindone/modules/snd_soc_mt6789_afe):
 *  PowerOn  = mt6789_afe_enable_clock (CLK_AFE: AUDIO_TOP_CON0 bit 2, from
 *             clk_mt6789_audiosys.c) + mt6789_afe_runtime_resume (TOP_CON0
 *             bit 29, AFE_MEMIF_CON0 CPU_HD_ALIGN=0, CONN_24BIT/_1 all ones,
 *             AFE_DAC_CON0 AFE_ON) + IRQ0 target AP as in
 *             snd_soc_mtk_scp_ultra set_afe_dl_irq_target(0) (SCP_EN bit 0 off,
 *             AFE_IRQ_MCU_EN bit 0 on). AFE_ON and IRQ0 AP enable are read back.
 *  PowerOff = mt6789_afe_runtime_suspend (AFE_ON off, AFE_DAC_MON poll with 20 us
 *             steps, bounded here to 20 ms, IRQ clear twice, sine generator
 *             reset) + CLK_AFE gate. A poll timeout is reported, not fatal
 *             (stock only warns).
 *  SpeakerEnable(48000) = PLAYBACK1_TO_I2S3 mixer bits (AFE_CONN0 bit 5,
 *             AFE_CONN1 bit 6; I_DL1_CH1/CH2), mt6789-dai-i2s.c
 *             mtk_dai_i2s_config(I2S3, S32_LE fixup, rate code 10) on
 *             AFE_I2S_CON3 mask 0xffffeffe, then DAPM supplies in sequence:
 *             mt6789_apll2_enable AFE side (TOP_CON0 bits 9/18, APLL2 tuner
 *             0x434 + enable, HD_ENGEN 24M_ON), I2S3_HD_EN (CON3 bit 12),
 *             I2S3_EN (CON3 bit 0). MCLK is not enabled: the stock I2S3 pin
 *             group has no MCK pin and the topckgen divider is not ours.
 *  SpeakerDisable = reverse DAPM power-down order and mixer turnoff. */
typedef struct {
  uint32_t Step,Reads,Writes,Completed,TimedOut;
  int32_t Status;   /* transport error, or STATUS_DEVICE_NOT_READY on readback */
  uint32_t Offset,Value;
} T70_AFE_BRINGUP_RESULT;
T70_AFE_BRINGUP_RESULT T70AfePowerOn(const T70_AFE_FORMAT_IO *Io);
/* Stall is a bounded busy wait (microseconds) safe at the caller's IRQL. */
T70_AFE_BRINGUP_RESULT T70AfePowerOff(const T70_AFE_FORMAT_IO *Io,
                                      void (*Stall)(void *,uint32_t),void *StallContext);
/* Only the 48 kHz rate matching both AW88261 board profiles is accepted. */
T70_AFE_BRINGUP_RESULT T70AfeSpeakerEnable(const T70_AFE_FORMAT_IO *Io,uint32_t Rate);
T70_AFE_BRINGUP_RESULT T70AfeSpeakerDisable(const T70_AFE_FORMAT_IO *Io);
#endif
