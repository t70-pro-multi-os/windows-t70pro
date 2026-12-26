/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once
#include <windows.h>
#include "SpeechClient.h"

typedef struct {
    SPEECH_CLIENT Client;
    HANDLE Wave, Modem;
    ULONGLONG PinDue;
} SPEECH_DEVICE;

void SpeechDeviceUpdate(SPEECH_DEVICE *device, HANDLE modem, const MDM_PHONE_STATUS *phone,
                        LINK_COMMAND command, uint32_t sequence);
