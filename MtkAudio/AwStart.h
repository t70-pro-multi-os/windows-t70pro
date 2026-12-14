// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_AW_START_H
#define MTK_AW_START_H
#include <stddef.h>
#include <stdint.h>
/* AW88261 register programming for one already identified, exclusively owned
 * amplifier. PASSIVE-level synchronous callbacks; zero means complete success.
 * Delay sleeps (not spins) at least the given microseconds.
 *
 * ApplyProfile streams the selected ACF register bin in file order (stock
 * aw_dev_reg_fw_update loop, .text 0xfb38..0xfcd4) with the stock special
 * records: SYSCTRL 0x04 -> (v & 0xbefc) | 0x4103 (pwd/amppd/mute/uls_hmute
 * descriptors, REGISTER-POLICY-REVIEW.md), I2SCTRL3 0x08 TX bit 6 cleared
 * (descriptor +0x170..+0x17c, consumer 0xfd44..0xfd50). 0x05 (volume) and 0x14
 * are written as recorded. 0x50 (VSNTM1, factory voltage-sense trim) is not
 * written: stock lists it as special without a recovered transform, and
 * Awinic's public AW88261 driver skips it. The amplifier is left powered down
 * and muted. First failure stops (a failing write may have applied).
 *
 * PowerUp/PowerDown use the stock SYSCTRL descriptors (bit 0 pwd, bit 1 amppd,
 * bit 8 mute, bit 14 uls_hmute; set = active) and the stock PLL predicate on
 * SYSST 0x01 (mask 0x11, consumer 0x10fb8..0x10fe4). The order and delays are
 * Awinic's device start/stop: pwd off, 2 ms, PLL check, amppd off, 1 ms, SYSST
 * check, uls_hmute off, mute off; stop is mute, amppd, pwd. The SYSST check
 * requires 0x0211 (PLLS|CLKS|BSTS), the bits common to both stock expected
 * values 0x0211/0x0311. Each check retries at most 5 times, 2 ms apart (PASSIVE
 * only, about 25 ms worst case). A failed PowerUp powers the amplifier back
 * down before returning. I2S BCLK/LRCK must already be running. */
typedef struct {
  void *Context;
  int32_t (*Read)(void *Context,uint16_t Register,uint16_t *Value);
  int32_t (*Write)(void *Context,uint16_t Register,uint16_t Value);
  void (*Delay)(void *Context,uint32_t Microseconds);
} MTK_AW_START_IO;
typedef enum {
  AwStartDone=0,AwStartInvalid,AwStartBadProfile,AwStartIoFailed,
  AwStartPllUnlocked,AwStartStatusBad,AwStartResetFailed
} MTK_AW_START_CODE;
typedef struct {
  MTK_AW_START_CODE Code;
  int32_t Status;            /* transport status for IoFailed */
  uint32_t Records,Written,Skipped;
  uint16_t Register,Value;   /* last register touched / last status read */
} MTK_AW_START_RESULT;
/* Awinic's soft reset (mainline aw88261_dev_init before its first profile
 * load, and the forced aw88261_reg_update path): 0x55aa written to the ID
 * register 0x00 returns every register to its power-on default. The AW88261
 * is supplied from the battery rail, so it keeps whatever state an earlier
 * OS session, driver or firmware left across a warm restart (powered,
 * unmuted, another profile, registers outside profile 0). After the write,
 * waits 2 ms and requires the chip ID 0x2113 to read back (at most 5 reads,
 * 1 ms apart). Value holds the last ID read; ResetFailed means the ID never
 * matched, IoFailed a transport error (Register 0). */
MTK_AW_START_RESULT Aw88261SoftReset(const MTK_AW_START_IO *Io);
MTK_AW_START_RESULT Aw88261ApplyProfile(const MTK_AW_START_IO *Io,const void *Bin,size_t Bytes);
MTK_AW_START_RESULT Aw88261PowerUp(const MTK_AW_START_IO *Io);
/* Attempts all three steps; reports the first failure. */
MTK_AW_START_RESULT Aw88261PowerDown(const MTK_AW_START_IO *Io);
/* Profile record transform used by ApplyProfile; returns 0 to skip. */
int Aw88261ProfileRecord(uint16_t Register,uint16_t Value,uint16_t *Write);
#endif
