/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_AUDIO_CODEC_POWER_H
#define MTK_AUDIO_CODEC_POWER_H
#include <ntddk.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct _MTK_AUDIO_CODEC_POWER MTK_AUDIO_CODEC_POWER;
typedef enum { MtkCodecCapture=0, MtkCodecHeadphone=1 } MTK_CODEC_ROLE;
typedef enum { MtkCodecAddaRead, MtkCodecAddaOn, MtkCodecAddaOff } MTK_CODEC_ADDA_ACTION;

/* The adapter implements the ADDA_AFE_ON update in its AFE register
 * executor. Codec lock precedes the executor. All calls are PASSIVE_LEVEL. */
typedef NTSTATUS (*MTK_CODEC_ADDA_IO)(void *Context,MTK_CODEC_ADDA_ACTION Action,BOOLEAN *On);
NTSTATUS MtkAudioCodecPowerCreate(MTK_AUDIO_CODEC_POWER **Owner,MTK_CODEC_ADDA_IO Adda,void *Context);
NTSTATUS MtkAudioCodecPowerDestroy(MTK_AUDIO_CODEC_POWER *Owner);

/* A retained result must be released even on failure. On a v12 firmware
 * both directions share one PRM lease. v6/v11 retain exclusive ownership. */
NTSTATUS MtkAudioCodecAcquire(MTK_AUDIO_CODEC_POWER *Owner,MTK_CODEC_ROLE Role,
                              BOOLEAN *Retained,BOOLEAN *Shared);
NTSTATUS MtkAudioCodecRelease(MTK_AUDIO_CODEC_POWER *Owner,MTK_CODEC_ROLE Role);
NTSTATUS MtkAudioCodecUpdate(MTK_AUDIO_CODEC_POWER *Owner,MTK_CODEC_ROLE Role,
                             ULONG Address,ULONG Mask,ULONG Value);
NTSTATUS MtkAudioCodecRead(MTK_AUDIO_CODEC_POWER *Owner,MTK_CODEC_ROLE Role,
                           ULONG Address,ULONG *Value);

/* Surprise removal seals AFE access. The separately brokered PMIC may
 * still be powered down. The unreachable ADDA bit is left to bus reset. */
void MtkAudioCodecSealAfe(MTK_AUDIO_CODEC_POWER *Owner);
#ifdef __cplusplus
}
#endif
#endif
