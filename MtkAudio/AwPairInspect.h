// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_AW_PAIR_INSPECT_H
#define MTK_AW_PAIR_INSPECT_H
#include "AwPairProfile.h"
#include "AwPairProbe.h"
typedef struct {
  MTK_AW_PAIR_PROFILE_VIEW Profiles;
  MTK_AW_PAIR_SNAPSHOT Observations;
} MTK_AW_PAIR_INSPECTION;
typedef enum {AwInspectInvalid,AwInspectProfileFailed,
              AwInspectProbeFailed,AwInspectObserved} MTK_AW_INSPECT_CODE;
typedef struct {
  MTK_AW_INSPECT_CODE Code;
  uint32_t ProbeStarted;
  MTK_AW_PAIR_RESULT Probe; /* applicable only when ProbeStarted is nonzero */
} MTK_AW_INSPECT_RESULT;
/* Consumer of explicit caller-owned endpoints: validate profile catalog first,
 * then perform the existing sequential read-only pair probe. Publish profile
 * views AND observations together only on success. No resource creation, writes,
 * profile application or readiness claim. Observed means read callbacks returned
 * observations, not that the amplifiers are configured or usable for playback.
 * Caller provides verified routing, target lifetime and serialization. ACF must
 * stay alive/immutable for the borrowed views; endpoint descriptors immutable
 * during call, all inputs/output/contexts disjoint. No pointers retained by core.
 * Failure leaves output entirely unchanged, but prior reads may have occurred.
 * No retry, power/reset or allocation. Missing providers are not fabricated. */
MTK_AW_INSPECT_RESULT Aw88261InspectPair(const void *Acf,size_t Bytes,
 const MTK_AW_PROBE_ENDPOINT *First,const MTK_AW_PROBE_ENDPOINT *Second,
 uint16_t Profile,MTK_AW_PAIR_INSPECTION *Inspection);
#endif
