// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_AFE_CONFIGURE_H
#define MTK_AFE_CONFIGURE_H
#include "AfeAddress.h"
#include "AfeFormatUpdate.h"
typedef enum {MtkAfeConfigInvalid,MtkAfeConfigAddressFailed,
              MtkAfeConfigFormatFailed,MtkAfeConfigCallbacksCompleted} MTK_AFE_CONFIG_CODE;
typedef struct {
  MTK_AFE_CONFIG_CODE Code;
  /* A false Started flag means the corresponding result is not applicable. */
  uint32_t AddressStarted,FormatStarted;
  MTK_AFE_ADDRESS_RESULT Address;
  MTK_AFE_FIELDS_RESULT Format;
} MTK_AFE_CONFIG_RESULT;
/* Validate the complete snapshot and both callbacks before any I/O. Same target
 * and context throughout: address writes, then mono/rate/HD/alignment RMWs.
 * Caller must establish quiescence, exclusive ownership and provider ordering
 * for the entire call, and retain the DMA allocation through failure recovery.
 * Prepared/IO immutable; context alive and serialized. No pointers retained.
 * First error stops later operations. Sub-results retain exact error and counts;
 * a failing write may have applied and previous writes remain. No rollback or
 * retry, no enable, power, IRQ or buffer clearing. CallbacksCompleted means only
 * callbacks succeeded, NOT hardware readiness, verification or playback.
 * This is the register subset of stock hw_params, not the whole operation.
 */
MTK_AFE_CONFIG_RESULT MtkAfeDl1Configure(const MTK_AFE_PREPARED *Prepared,
                                        const MTK_AFE_FORMAT_IO *Io);
#endif
