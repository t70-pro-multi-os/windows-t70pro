// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_CAPTURE_UPLINK_H
#define MTK_CAPTURE_UPLINK_H
#include <stdint.h>
/* MT6789 AFE + MT6366 codec uplink for the built-in analog microphone, in
 * the order the stock ALSA card powers it (kernel-reference, mindone/modules):
 *
 *  - hw_params, before DAPM: snd_soc_mt6789_afe/mt6789-dai-adda.c
 *    mtk_dai_adda_hw_params capture branch (35 Hz IIR at 48 kHz, voice mode
 *    3, IIR on, internal ADC, MTKAIF RX not DMIC).
 *  - DAPM power-up: supplies in subsequence order (mt6358.h SUPPLY_SEQ_*,
 *    mt6789-dai-adda.c SUPPLY_SEQ_ADDA_*), then AIF1TX PRE
 *    (mt6358.c capture_gpio_set), then the "Mic Type Mux" PRE
 *    (mt6358_amic_enable for ACC mic type, PGA L = R = AIN0, MICBIAS0
 *    1.9 V, mic gain 4 = 24 dB), then the UL1 (VUL12) interconnect.
 *  - DAPM power-down: the reverse, with every POST/PRE_PMD event
 *    (mt6358_amic_disable, capture_gpio_reset, ADC supply POST_PMD).
 *
 * The device tree fixes the analog ACC mic (mediatek,mic-type 1); the stock
 * HAL routes PGA L and R both to AIN0 (audio_device.xml builtin_Mic_Mic1,
 * SingleMic) with ul_gain index 32 = PGA register 4. Not reproduced: the
 * HAL software AGC, VOW, DCC/DMIC paths, and the MTKAIF data-pin pinctrl
 * toggle (firmware leaves the pins in their "on" state). */
typedef struct {
  void *Context;
  /* AFE (0x11210000) register: replace Mask bits with Value, write only when
   * that changes the register, then require (readback & Verify) to equal
   * (Value & Verify). Synchronized with the AFE ISR and every other AFE
   * read-modify-write. Zero means success. */
  int32_t (*AfeUpdate)(void *Context,uint32_t Offset,uint32_t Mask,uint32_t Value,uint32_t Verify);
  /* MT6366 register through the PMIC audio lease: the same masked update,
   * the broker verifies the masked bits. Zero means success. */
  int32_t (*PmicUpdate)(void *Context,uint32_t Address,uint32_t Mask,uint32_t Value);
  int32_t (*PmicRead)(void *Context,uint32_t Address,uint32_t *Value);
  /* Waits at least Microseconds at PASSIVE_LEVEL. */
  void (*Sleep)(void *Context,uint32_t Microseconds);
} MTK_CAPTURE_UPLINK_IO;
typedef enum {
  MtkCaptureInputBuiltIn=0,
  MtkCaptureInputHeadset=1
} MTK_CAPTURE_INPUT;
typedef enum {
  MtkCaptureUplinkOk=0,
  MtkCaptureUplinkInvalid,
  MtkCaptureUplinkAfeFailed,
  MtkCaptureUplinkPmicFailed
} MTK_CAPTURE_UPLINK_CODE;
#define MTK_CAPTURE_UPLINK_AFE 0x10000u   /* Location: AFE offset */
#define MTK_CAPTURE_UPLINK_PMIC 0x20000u  /* Location: PMIC address */
typedef struct {
  MTK_CAPTURE_UPLINK_CODE Code;
  int32_t Status;        /* first failing transport status */
  uint32_t Step;         /* index of the first failing operation, else count */
  uint32_t Location;     /* MTK_CAPTURE_UPLINK_AFE/PMIC | register */
  uint32_t Value;        /* value requested there */
  uint32_t Rc;           /* AUDENC_ANA_CON12 after ADC power-up (last read) */
  uint32_t Retoggled;    /* the RC status asked for the ADC re-toggle */
} MTK_CAPTURE_UPLINK_RESULT;
/* The board's stock headset_mic_input route selects AIN1 on both PGAs;
 * built-in capture selects AIN0. Power-up stops on failure; use the same
 * input for its matching power-down. */
MTK_CAPTURE_UPLINK_RESULT MtkCaptureUplinkPowerUpForInput(
    const MTK_CAPTURE_UPLINK_IO *Io,MTK_CAPTURE_INPUT Input);
/* Runs every step even after a failure (mic bias and ADC off first) and
 * reports the first failure. */
MTK_CAPTURE_UPLINK_RESULT MtkCaptureUplinkPowerDownForInput(
    const MTK_CAPTURE_UPLINK_IO *Io,MTK_CAPTURE_INPUT Input);
/* Power the same analog input for PCM2 without routing any samples to VUL12. */
MTK_CAPTURE_UPLINK_RESULT MtkSpeechUplinkPower(
    const MTK_CAPTURE_UPLINK_IO *Io,MTK_CAPTURE_INPUT Input,int Enable);
/* Legacy entry points preserve the stock built-in AIN0/MICBIAS0 sequence.
 * Power-up stops at the first failure; the caller then runs PowerDown. */
MTK_CAPTURE_UPLINK_RESULT MtkCaptureUplinkPowerUp(const MTK_CAPTURE_UPLINK_IO *Io);
/* Runs every step even after a failure and reports the first failure. */
MTK_CAPTURE_UPLINK_RESULT MtkCaptureUplinkPowerDown(const MTK_CAPTURE_UPLINK_IO *Io);
/* Stock mic PGA gain register value used for both channels (24 dB). */
#define MTK_CAPTURE_UPLINK_PGA_GAIN 4u
#endif
