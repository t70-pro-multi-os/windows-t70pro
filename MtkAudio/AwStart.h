// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef T70_AW_START_H
#define T70_AW_START_H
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
} T70_AW_START_IO;
typedef enum {
  T70AwStartDone=0,T70AwStartInvalid,T70AwStartBadProfile,T70AwStartIoFailed,
  T70AwStartPllUnlocked,T70AwStartStatusBad
} T70_AW_START_CODE;
typedef struct {
  T70_AW_START_CODE Code;
  int32_t Status;            /* transport status for IoFailed */
  uint32_t Records,Written,Skipped;
  uint16_t Register,Value;   /* last register touched / last status read */
} T70_AW_START_RESULT;
T70_AW_START_RESULT T70Aw88261ApplyProfile(const T70_AW_START_IO *Io,const void *Bin,size_t Bytes);
T70_AW_START_RESULT T70Aw88261PowerUp(const T70_AW_START_IO *Io);
/* Attempts all three steps; reports the first failure. */
T70_AW_START_RESULT T70Aw88261PowerDown(const T70_AW_START_IO *Io);
/* Profile record transform used by ApplyProfile; returns 0 to skip. */
int T70Aw88261ProfileRecord(uint16_t Register,uint16_t Value,uint16_t *Write);
#endif
