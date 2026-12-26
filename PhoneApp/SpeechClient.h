/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "../MtkWwan/MdmPhone.h"
#include "../MtkWwan/VoiceIo.h"
#include "../MtkAudio/SpeechIo.h"

typedef enum { LinkPoll, LinkWired, LinkSpeaker, LinkMute, LinkUnmute, LinkStop } LINK_COMMAND;
typedef enum { AudioOff, AudioWaiting, AudioLive, AudioMuted } LINK_PHASE;
typedef enum { LinkOk, LinkStale, LinkNoOutput, LinkNoModem, LinkUnsupported,
               LinkLost, LinkTimeout, LinkNoAudio, LinkRelease } LINK_ERROR;

typedef struct {
    LINK_PHASE Phase;
    LINK_ERROR Error;
    uint32_t Route;
} AUDIO_VIEW;

typedef struct {
    AUDIO_VIEW View;
    uint64_t Lease, WaitUntil;
    bool Open, Started;
} SPEECH_CLIENT;

/* All callbacks run on the phone I/O thread. A successful OPEN only checks
 * the output filter. It must not power the mic. */
typedef struct {
    void *Context;
    bool (*Open)(void *);
    bool (*Modem)(void *, const VOICE_REQUEST *, VOICE_REPLY *);
    bool (*Audio)(void *, const MTK_SPEECH_REQUEST *);
    void (*Close)(void *);
} SPEECH_PORT;

void SpeechClientStep(SPEECH_CLIENT *s, const SPEECH_PORT *io,
                      const MDM_PHONE_STATUS *phone, LINK_COMMAND command,
                      uint32_t sequence, uint64_t now);
