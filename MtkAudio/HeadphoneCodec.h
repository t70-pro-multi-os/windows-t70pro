/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_HEADPHONE_CODEC_H
#define MTK_HEADPHONE_CODEC_H
#include "AudioCodecPower.h"

typedef struct _MTK_HEADPHONE_CODEC MTK_HEADPHONE_CODEC;

/* The caller serializes these calls at PASSIVE_LEVEL. Claim the codec
 * before modifying the shared AFE controls. Release after the digital
 * and analog downlinks are both stopped. */
NTSTATUS MtkHeadphoneCodecOpen(MTK_AUDIO_CODEC_POWER *Power,MTK_HEADPHONE_CODEC **Codec);
BOOLEAN MtkHeadphoneCodecShared(const MTK_HEADPHONE_CODEC *Codec);
NTSTATUS MtkHeadphoneCodecStart(MTK_HEADPHONE_CODEC *Codec);
NTSTATUS MtkHeadphoneCodecStop(MTK_HEADPHONE_CODEC *Codec);
BOOLEAN MtkHeadphoneCodecEnabled(const MTK_HEADPHONE_CODEC *Codec);
BOOLEAN MtkHeadphoneCodecQuiet(const MTK_HEADPHONE_CODEC *Codec);
NTSTATUS MtkHeadphoneCodecClose(MTK_HEADPHONE_CODEC *Codec);
#endif
