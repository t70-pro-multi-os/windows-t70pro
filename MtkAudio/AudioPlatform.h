// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_AUDIO_PLATFORM_H
#define MTK_AUDIO_PLATFORM_H
#include <stdint.h>
/* Read-only check of the stock MT6789 audio prerequisites that live in blocks
 * owned by other devices (SPM, INFRACFG_AO, TOPCKGEN, APMIXEDSYS: MtkMali SoC
 * provider; GPIO: MtkGpio). No provider exposes audio power/clock/pinmux
 * writes, so this driver never writes them: it only proves the state that the
 * stock driver would have produced, before any AFE register is touched.
 *
 * Stock sources (kernel-reference, mindone/modules):
 *  - mtk_scpsys/mtk-scpsys-mt6789.c MT6789_POWER_DOMAIN_AUDIO: ctl 0x358,
 *    sta BIT(22) in 0x16c/0x170, SRAM pdn bit 8 / ack bit 12, bus protect
 *    INFRA en 0x710 BIT(4); mtk-scpsys-common.c scpsys_power_on end state.
 *  - clk_mt6789_bus/clk_mt6789_bus.c ifrao_audio (sta 0x94 bit 25),
 *    ifrao_audio26m (sta 0xac bit 4); set bit = gated.
 *  - clk_mt6789/clk-mt6789.c audio_sel CLK_CFG_7 [25:24] pdn 31,
 *    aud_intbus_sel CLK_CFG_8 [1:0] pdn 7, aud_engen2_sel CLK_CFG_12 [9:8]
 *    pdn 15, aud_2_sel CLK_CFG_13 [8] pdn 15, APLL2 CON0..CON4 at 0x32c.
 *  - snd_soc_mt6789_afe/mt6789-afe-clk.c mt6789_afe_enable_clock (audio and
 *    intbus parents 26M; intbus also mainpll_d4_d4 during copies),
 *    apll2_mux_setting (aud_2=apll2_ck, aud_engen2=apll2_d8), APLL2 196608000.
 *  - dts/mt6789-pinctrl.dtsi aud_gpio_i2s3_on: GPIO50/51/52 function 2.
 * 48 kHz-family I2S3 low-jitter mode only (stock default i2s_low_power_mask 0
 * routes I2S3_HD_EN to the APLL2 widget for rate % 8000 == 0).
 */
typedef enum {
  MtkAudioSpm, MtkAudioInfra, MtkAudioTopck, MtkAudioApmixed, MtkAudioGpio, MtkAudioRegions
} MTK_AUDIO_REGION;
#define MTK_AUDIO_REGION_BASE(R) ((R)==MtkAudioSpm?UINT64_C(0x10006000):(R)==MtkAudioInfra?UINT64_C(0x10001000): \
  (R)==MtkAudioTopck?UINT64_C(0x10000000):(R)==MtkAudioApmixed?UINT64_C(0x1000c000):UINT64_C(0x10005000))
#define MTK_AUDIO_REGION_BYTES 0x1000u
typedef struct {
  void *Context;
  /* One 32-bit read inside the 4 KiB region; zero means complete success. */
  int32_t (*Read32)(void *Context,MTK_AUDIO_REGION Region,uint32_t Offset,uint32_t *Value);
} MTK_AUDIO_PLATFORM_IO;
typedef enum {
  MtkAudioPlatformReady=0,
  MtkAudioPlatformInvalid,
  MtkAudioPlatformReadFailed,
  MtkAudioPlatformDomainOff,       /* SPM PWR_STATUS/PWR_STATUS_2ND bit 22 */
  MtkAudioPlatformDomainControl,   /* AUDIO_PWR_CON not in scpsys "on" state */
  MtkAudioPlatformBusProtected,    /* INFRA TOP_AXI_PROT_EN_2 bit 4 */
  MtkAudioPlatformInfraAudioGate,  /* CLK_IFRAO_AUDIO gated */
  MtkAudioPlatformInfra26mGate,    /* CLK_IFRAO_AUDIO_26M_BCLK gated */
  MtkAudioPlatformAudioMux,        /* audio_sel gated or parent not 26M */
  MtkAudioPlatformIntbusMux,       /* aud_intbus_sel gated or unknown parent */
  MtkAudioPlatformApll2Off,        /* APLL2 not enabled/powered */
  MtkAudioPlatformApll2Rate,       /* APLL2 not 196.608 MHz (+-100 ppm) */
  MtkAudioPlatformAud2Mux,         /* aud_2_sel gated or not apll2_ck */
  MtkAudioPlatformEngen2Mux,       /* aud_engen2_sel gated or not apll2_d8 */
  MtkAudioPlatformPinmux,          /* GPIO50/51/52 not I2S3 DO/BCK/LRCK */
  MtkAudioPlatformCodes
} MTK_AUDIO_PLATFORM_CODE;
typedef struct {
  MTK_AUDIO_PLATFORM_CODE Code;
  int32_t Status;           /* transport status for ReadFailed */
  uint32_t Region,Offset;   /* register that failed the check */
  uint32_t Value;           /* raw value read there, or zero on ReadFailed */
  uint32_t Reads;
} MTK_AUDIO_PLATFORM_RESULT;
/* Reads only, in the order above; stops at the first unmet prerequisite.
 * Ready means every listed stock state was observed, not that it stays so:
 * the owners must keep it (no provider exists to pin it). */
MTK_AUDIO_PLATFORM_RESULT MtkAudioPlatformCheck(const MTK_AUDIO_PLATFORM_IO *Io);
/* Stock mtk_pll_recalc_rate for APLL1/2: fin 26 MHz, 32-bit pcw with 8 integer
 * bits, postdiv code at CON1[26:24]. */
uint64_t MtkAudioApllRate(uint32_t Con1,uint32_t Con2);
#endif
