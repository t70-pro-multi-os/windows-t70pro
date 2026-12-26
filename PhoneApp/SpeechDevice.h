/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once
#include <windows.h>
#include "PhoneDevice.h"

typedef struct {
    SPEECH_CLIENT Client;
    PhoneLine Line; /* VOICE_END must use the original slot and generation */
    HANDLE Wave, Modem;
    ULONGLONG PinDue;
} SPEECH_DEVICE;

#ifdef __cplusplus
extern "C"
#endif
void SpeechDeviceUpdate(SPEECH_DEVICE *device, HANDLE modem, PhoneLine line,
                        const MDM_PHONE_STATUS *phone, LINK_COMMAND command, uint32_t sequence);
