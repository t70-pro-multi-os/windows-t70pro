// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_AW_TX_FIELD_H
#define MTK_AW_TX_FIELD_H
#include <stdint.h>
#define MTK_AW88261_TX_REGISTER UINT16_C(0x08)
#define MTK_AW88261_TX_PRESERVE_MASK UINT16_C(0xffbf)
/* Pure value composition for the stock 2113 TX descriptor. Enabled must be
 * exactly 0 or 1. Set bit 6 means enabled; all other bits are retained.
 * Invalid input leaves output unchanged. No hardware I/O or state change;
 * this does not determine when TX should be enabled or identify register 0x13. */
int Aw88261ComposeTxField(uint16_t Existing,unsigned Enabled,uint16_t *Result);
#endif
