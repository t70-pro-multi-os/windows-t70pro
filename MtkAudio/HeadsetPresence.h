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
typedef struct _MTK_AUDIO_JACK_MONITOR MTK_AUDIO_JACK_MONITOR;
#ifdef __cplusplus
extern "C" {
#endif
/* A missing KPD0 provider returns a detached state. A present provider
 * supplies one synchronous snapshot while its query reference is held. */
NTSTATUS MtkAudioHeadsetQuery(MTK_AUDIO_AMPLIFIERS *Amplifiers,MTK_AUDIO_JACK_STATE *State);
/* Opens an optional notification watcher. If route notifications are
 * unavailable, the monitor remains detached and does not poll the codec. */
NTSTATUS MtkAudioJackMonitorOpen(MTK_AUDIO_AMPLIFIERS *Amplifiers,
  PDEVICE_OBJECT DeviceObject,void (*Signal)(void *),void *SignalContext,
  MTK_AUDIO_JACK_MONITOR **Monitor);
/* Called by the adapter's system thread after the monitor signals or during
 * its active polling cycle. With no v2 route provider, returns detached. */
void MtkAudioJackMonitorRead(MTK_AUDIO_JACK_MONITOR *Monitor,
  MTK_AUDIO_JACK_STATE *State);
/* Stops notifications and synchronously drains provider callbacks. */
NTSTATUS MtkAudioJackMonitorClose(MTK_AUDIO_JACK_MONITOR *Monitor);
#ifdef __cplusplus
}
#endif
#endif