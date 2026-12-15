/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_HEADSET_PRESENCE_H
#define MTK_HEADSET_PRESENCE_H
#include "AudioHardware.h"
#include <stdint.h>
#define MTK_AUDIO_JACK_OUTPUT 1U
#define MTK_AUDIO_JACK_MIC 2U
typedef struct {
  uint32_t Sequence,Flags;
} MTK_AUDIO_JACK_STATE;
#ifdef __cplusplus
extern "C" {
#endif
/* A missing KPD0 provider returns a detached state. A present provider
 * supplies one synchronous snapshot while its query reference is held. */
NTSTATUS MtkAudioHeadsetQuery(MTK_AUDIO_AMPLIFIERS *Amplifiers,MTK_AUDIO_JACK_STATE *State);
#ifdef __cplusplus
}
#endif
#endif
