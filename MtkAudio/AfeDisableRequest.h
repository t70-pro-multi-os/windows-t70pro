// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_AFE_DISABLE_REQUEST_H
#define MTK_AFE_DISABLE_REQUEST_H
#include "AfeFormatUpdate.h"
typedef enum {MtkDisableInvalid,MtkDisableReadFailed,MtkDisableAliasUnresolved,
 MtkDisableAlreadySetObserved,MtkDisableWriteFailed,MtkDisableWriteReturned} MTK_AFE_DISABLE_CODE;
typedef struct {
 MTK_AFE_DISABLE_CODE Code;
 int32_t TransportStatus;
 uint32_t ReadAttempted,WriteAttempted,AliasValue;
} MTK_AFE_DISABLE_RESULT;
/* DL1 disable REQUEST only. Verified MT6789 exclusive accessible AFE callbacks,
 * ordered accesses, immutable Io and caller-owned context required throughout.
 * Read 0x1b08, then write bit 4 only when readback is zero. A readback of
 * 0x10 returns AlreadySetObserved without writing (not stopped proof). Bits 31
 * (VUL12_ON, microphone) and 19 (VUL2_ON, FM), owned by the capture memifs,
 * are ignored in that decision and AliasValue keeps the raw readback. Refuse any other readback bit: never
 * replay unknown clear-alias bits to hardware.
 * This restrictive policy may reject a legitimate readback; it is NOT a claim
 * about alias read semantics. No IRQ clear/disable, poll, address reset, power,
 * memory release or lease End. WriteReturned is NOT idle/drained/stopped proof.
 * Failed writes may apply. Caller retains allocations/leases on EVERY result;
 * no automatic retry and no authorization to free/restart. No I/O if invalid.
 */
MTK_AFE_DISABLE_RESULT MtkAfeDl1RequestDisable(const MTK_AFE_FORMAT_IO *Io);
#endif
