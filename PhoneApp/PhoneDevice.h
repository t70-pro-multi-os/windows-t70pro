/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once
#include <windows.h>
#include "CallLogic.h"

typedef struct {
    MDM_PHONE_STATUS Status;
    DWORD Error, CommandError;
    BOOL CommandDone, Busy;
} PhoneView;
#define PHONE_UPDATE (WM_APP + 16)

BOOL PhoneStart(HWND window);
void PhoneStop(void);
BOOL PhoneSubmit(const MDM_PHONE_REQUEST *request);
PhoneView PhoneRead(void);
