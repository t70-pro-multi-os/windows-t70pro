// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_SPEECH_IO_H
#define MTK_SPEECH_IO_H
/* Include windows.h and winioctl.h or the WDK before expanding the IOCTL.
 * One read/write handle to the adapter's KSCATEGORY_RENDER filter (MtkWave).
 * Fixed input, no output. START needs independent confirmation of MD1 speech
 * at 48 kHz on PCM2. A connected call alone does not establish that fact.
 * Success covers the AP audio path only. CHECK verifies the path again. */
#include <stdint.h>
#define IOCTL_MTK_SPEECH CTL_CODE(FILE_DEVICE_KS,0xB70,METHOD_BUFFERED,FILE_READ_ACCESS|FILE_WRITE_ACCESS)
#define MTK_SPEECH_VERSION 1u
#define MTK_SPEECH_START 1u
#define MTK_SPEECH_CHECK 2u
#define MTK_SPEECH_MUTE 3u
#define MTK_SPEECH_UNMUTE 4u
#define MTK_SPEECH_STOP 5u
#define MTK_SPEECH_PROBE 6u /* route flag only; no reservation or register write */
#define MTK_SPEECH_MD1_PCM2_READY 1u
#define MTK_SPEECH_SPEAKER 2u /* Explicit consent for the public speaker route. */
typedef struct {
 uint32_t Version,Action;
 uint32_t PcmRate,Flags; /* Rate only for START. PROBE takes only the route. */
} MTK_SPEECH_REQUEST;
#endif
