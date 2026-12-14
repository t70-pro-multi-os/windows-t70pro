// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_FORMAT_MAPPED_OBSERVE_H
#define MTK_FORMAT_MAPPED_OBSERVE_H
#include "AfeMapping.h"
#include "AfePrepare.h"
enum {MtkFormatMatchMono=1,MtkFormatMatchRate=2,MtkFormatMatchHd=4,
      MtkFormatMatchAlignment=8,MtkFormatMatchAll=15};
typedef struct {
 uint32_t Raw,Mono,RateCode,HdMode,AlignmentCode,MatchMask;
} MTK_AFE_FORMAT_OBSERVATION;
typedef enum {MtkFormatObserveInvalid,MtkFormatObserveBeginFailed,
 MtkFormatObserveReadFailed,MtkFormatObserveEndFailed,MtkFormatObserved}
 MTK_FORMAT_OBSERVE_CODE;
typedef struct {
 MTK_FORMAT_OBSERVE_CODE Code;NTSTATUS BeginStatus,EndStatus;
 int32_t ReadStatus;
 uint32_t BeginAttempted,ReadAttempted,EndAttempted,LeaseEnded;
} MTK_FORMAT_OBSERVE_RESULT;
/* Existing accessible AFE owner only. Validate the immutable numeric snapshot,
 * Begin, read configuration register 0x4c once, End on every normal read return.
 * Not a status/ready register: MatchMask reports independent field equality,
 * including partial matches; all four matching is NOT playback readiness.
 * Reserved HD/rate encodings are exposed as raw field values, not supported
 * formats. Out is published only when read and End succeed; otherwise unchanged.
 * Caller provides valid disjoint ordinary owner/snapshot/output storage outside
 * the mapping, and external serialization/lifetimes/accessibility throughout.
 * End failure leaves the lease unresolved; no retry or unmap. No writes, mapping,
 * power/start, hardware fault recovery or atomic concurrent publication. */
MTK_FORMAT_OBSERVE_RESULT MtkAfeObserveMappedFormat(MTK_AFE_MAPPING_OWNER *Owner,
 const MTK_AFE_PREPARED *Expected,MTK_AFE_FORMAT_OBSERVATION *Out);
#endif
