/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once
#include <windows.h>
#include "CallLogic.h"
#include "SpeechClient.h"

typedef struct {
    MDM_PHONE_STATUS Status;
    AUDIO_VIEW Audio;
    DWORD Error, CommandError;
    BOOL CommandDone, Busy;
} PhoneView;
#define PHONE_UPDATE (WM_APP + 16)

BOOL PhoneStart(HWND window);
void PhoneStop(void);
BOOL PhoneSubmit(const MDM_PHONE_REQUEST *request);
BOOL PhoneVoice(LINK_COMMAND command, uint32_t sequence);
PhoneView PhoneRead(void);
