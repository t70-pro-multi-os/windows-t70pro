/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_MDM_VOICE_H
#define MTK_MDM_VOICE_H
#include <stdbool.h>
#include "VoiceIo.h"
#define MD_VOICE_RX 4U
#define MD_VOICE_TX 5U
#define MD_VOICE_QUEUE 0U
#define MD_VOICE_ON_BYTES 150U
#define MD_VOICE_OFF_BYTES 16U

typedef enum {
    VoiceIdle, VoicePostOn, VoiceWaitOn, VoiceRunning,
    VoicePostOff, VoiceWaitOff, VoiceQuarantined
} VOICE_STEP;
typedef struct {
    VOICE_STEP Step;
    uint32_t Call, Owner, Route, Failure;
    uint64_t Lease, Expires, Due, RetryAt;
} MDM_VOICE;
typedef enum { VoicePosted, VoiceNoSpace, VoiceIoFailed } VOICE_WRITE;
typedef VOICE_WRITE (*VOICE_TRANSMIT)(void *context, uint8_t *frame, uint32_t bytes);

/* ControlLock owns the controller. Only the modem thread drains and posts
 * frames. 'call' is a confirmed call epoch, or zero when it is unsafe. */
bool MdmVoiceRequest(MDM_VOICE *v, uint32_t call, uint32_t sequence, uint32_t owner,
                     const VOICE_REQUEST *request, VOICE_REPLY *reply, uint64_t now);
void MdmVoiceService(MDM_VOICE *v, uint32_t call, uint64_t now, VOICE_TRANSMIT send, void *context);
void MdmVoiceReceive(MDM_VOICE *v, const uint8_t *frame, uint32_t bytes, uint64_t now);
uint64_t MdmVoiceDeadline(const MDM_VOICE *v);
void MdmVoiceReset(MDM_VOICE *v);

#endif
