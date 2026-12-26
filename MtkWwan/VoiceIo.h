/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_VOICE_IO_H
#define MTK_VOICE_IO_H
#include <stdint.h>

/* Fixed-size buffered request/reply. A lease is local to one controller
 * process and one observed call. Nothing in this ABI accepts a raw frame. */
#define IOCTL_MDM_VOICE CTL_CODE(FILE_DEVICE_NETWORK, 0xBD2, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#define VOICE_VERSION 1U
#define VOICE_BEGIN 1U
#define VOICE_KEEP 2U
#define VOICE_END 3U
#define VOICE_WIRED 1U
#define VOICE_SPEAKER 2U
#define VOICE_RATE 48000U

#define VOICE_CLOSED 0U
#define VOICE_STARTING 1U
#define VOICE_ACCEPTED 2U
#define VOICE_STOPPING 3U
#define VOICE_FAILED 4U

#define VOICE_LOST_CALL 1U
#define VOICE_TIMED_OUT 2U
#define VOICE_EXPIRED 3U
#define VOICE_REJECTED 4U
#define VOICE_TRANSPORT 5U
#define VOICE_UNCERTAIN 6U

typedef struct {
    uint32_t Version, Action, Sequence, Route;
    uint64_t Lease;
} VOICE_REQUEST;
typedef struct {
    uint32_t Version, Phase, Route, Rate, Failure, Reserved;
    uint64_t Lease;
} VOICE_REPLY;
#endif
