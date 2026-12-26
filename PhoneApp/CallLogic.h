/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include "../MtkWwan/MdmPhone.h"

enum { Dial = MDM_PHONE_ACTION_DIAL, Answer = MDM_PHONE_ACTION_ANSWER,
       Hangup = MDM_PHONE_ACTION_HANGUP, Refresh = MDM_PHONE_ACTION_REFRESH };
enum { Idle = MDM_PHONE_STATE_IDLE, Ringing = MDM_PHONE_STATE_RINGING,
       Dialing = MDM_PHONE_STATE_DIALING, Talking = MDM_PHONE_STATE_ACTIVE, Ending = MDM_PHONE_STATE_ENDING };

bool CallNumber(const wchar_t *text, char out[32]);
bool CallAvailable(const MDM_PHONE_STATUS *status, unsigned action);
bool CallRequest(const MDM_PHONE_STATUS *status, unsigned action,
                 const wchar_t *number, MDM_PHONE_REQUEST *request);
