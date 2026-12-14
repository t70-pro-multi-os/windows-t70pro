// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_AUDIO_INSPECT_H
#define MTK_AUDIO_INSPECT_H
#include "AfePrepare.h"
#include "AwPairInspect.h"
typedef struct {
  MTK_AFE_PREPARED Dl1Values; /* validated input COPY, NOT an AFE observation */
  MTK_AW_PAIR_INSPECTION Amplifiers; /* sequential reads + borrowed ACF views */
} MTK_AUDIO_INSPECTION;
typedef enum {MtkAudioInspectInvalid,MtkAudioInspectAmplifiersFailed,
              MtkAudioInspectCollected} MTK_AUDIO_INSPECT_CODE;
typedef struct {
  MTK_AUDIO_INSPECT_CODE Code;
  uint32_t AmplifiersStarted;
  MTK_AW_INSPECT_RESULT Amplifiers; /* valid only when Started is nonzero */
} MTK_AUDIO_INSPECT_RESULT;
/* Read-only consumer boundary: reject an invalid DL1 snapshot before ANY amp
 * read, then collect the existing pair inspection. Publish both only on success.
 * Deliberately does NOT call MtkAfeDl1Configure: that function writes hardware.
 * No AFE read, write, setup or route/format compatibility verdict. Collected is
 * NOT configured/ready and cannot authorize start; these are independent facts.
 * Caller owns immutable snapshot/endpoints and verified serialized read targets.
 * Output must be disjoint from inputs/contexts. ACF must remain alive/immutable
 * for borrowed view lifetime. Failure preserves output, although earlier amp
 * reads may have occurred. No allocation, retry or internal retained pointers. */
MTK_AUDIO_INSPECT_RESULT MtkAudioInspect(const MTK_AFE_PREPARED *Dl1,
 const void *Acf,size_t Bytes,const MTK_AW_PROBE_ENDPOINT *First,
 const MTK_AW_PROBE_ENDPOINT *Second,uint16_t Profile,MTK_AUDIO_INSPECTION *Out);
#endif
