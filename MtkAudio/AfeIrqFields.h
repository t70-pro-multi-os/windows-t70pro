// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_AFE_IRQ_FIELDS_H
#define MTK_AFE_IRQ_FIELDS_H
#include "AfeIrqCount.h"
#include "AfeFormatUpdate.h"
typedef struct {uint32_t Id,CountOffset,CountShift,CountMask,RateOffset,RateShift,RateMask;} MTK_AFE_IRQ_DESCRIPTOR;
typedef enum {MtkAfeIrqFieldsInvalid,MtkAfeIrqFieldsReadFailed,MtkAfeIrqFieldsWriteFailed,MtkAfeIrqFieldsCompleted} MTK_AFE_IRQ_FIELDS_CODE;
typedef struct {MTK_AFE_IRQ_FIELDS_CODE Code;int32_t TransportStatus;uint32_t FailedField,ReadsAttempted,WritesAttempted,WritesCompleted;} MTK_AFE_IRQ_FIELDS_RESULT;
/* Exact stock descriptor whitelist, not an IRQ allocator/ownership proof.
 * Caller must own the assigned IRQ and serialize shared-register RMWs across
 * ALL users, with quiescent DMA and valid ordered provider access. This call
 * does not establish those facts. Count then rate only; no enable/ack/start.
 * Stock trigger enables memif BEFORE this subset: this is NOT that trigger or
 * evidence that a pre-start configuration sequence is hardware validated.
 * Zero callback result means complete success. First error stops; failed write
 * may have applied, completed writes remain. No rollback/retry/readback claim.
 * Inputs immutable, context alive/serialized, no retained pointers/allocation.
 * Invalid snapshot/descriptor/callback causes zero I/O. */
MTK_AFE_IRQ_FIELDS_RESULT MtkAfeDl1UpdateIrqFields(const MTK_AFE_PREPARED *Prepared,
 const MTK_AFE_IRQ_DESCRIPTOR *Descriptor,const MTK_AFE_FORMAT_IO *Io);
#endif
