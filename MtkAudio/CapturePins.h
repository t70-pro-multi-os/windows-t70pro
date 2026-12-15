// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_CAPTURE_PINS_H
#define MTK_CAPTURE_PINS_H
#include "AudioPlatform.h"
/* Read-only check of the four MTKAIF pins between the SoC and the MT6366
 * codec: GPIO169/173/175/176 in function 1 (AUD_CLK_MOSI, AUD_CLK_MISO,
 * AUD_DAT_MISO0, AUD_DAT_MISO1) and inputs, the stock pinctrl states
 * aud_clk_mosi_on, aud_clk_miso_on, aud_dat_miso0_on, aud_dat_miso1_on
 * (pinctrl-mt6789.c: mode 0x300 + (pin / 8) * 0x10, 3-bit field at
 * (pin % 8) * 4; DIR 0x050 holds pins 160-191). UEFI AudioPowerDxe sets them;
 * the GPIO block belongs to MtkGpio, so this driver only reads. */
typedef enum {
  MtkCapturePinsReady=0,
  MtkCapturePinsInvalid,
  MtkCapturePinsReadFailed,
  MtkCapturePinsMode,
  MtkCapturePinsDirection
} MTK_CAPTURE_PINS_CODE;
typedef struct {
  MTK_CAPTURE_PINS_CODE Code;
  int32_t Status;
  uint32_t Pin,Offset,Value;
} MTK_CAPTURE_PINS_RESULT;
MTK_CAPTURE_PINS_RESULT MtkCapturePinsCheck(const MTK_AUDIO_PLATFORM_IO *Io);
MTK_CAPTURE_PINS_RESULT MtkPlaybackPinsCheck(const MTK_AUDIO_PLATFORM_IO *Io);
#endif
