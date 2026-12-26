// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <windows.h>
#include <winioctl.h>
#include "../MtkWwan/SimIo.h"
#include "SmsPdu.h"

// Private to the SMS worker. Keep tickets and receive history per physical
// slot. Epoch also changes on local disconnect, even if Generation repeats.
typedef struct {
    uint32_t action, index, ticket, offset, count;
    ULONGLONG started;
} SMS_TRANSFER;

typedef struct {
    uint64_t fingerprint;
    uint32_t index, scan;
} SMS_SEEN;

typedef struct {
    uint32_t generation, epoch, events;
    BOOL known, ready, registered;
    BOOL all, unread;
    uint32_t index;
    SMS_TRANSFER op;
    uint32_t scan, cursor;
    SMS_SEEN recent[128];
} SMS_SLOT;

typedef struct {
    HANDLE file;
    BOOL detected;
    uint32_t dataSlot;
    SMS_SLOT slots[SIM_COUNT];
} SMS_SIM;

typedef struct {
    uint32_t action;
    BOOL last, empty, skipped, incoming;
    SMS_PART part;
} SMS_RESULT;

// S_FALSE means an explicitly unsupported status control on a verified old
// phone interface. All other failures leave the driver path selected.
HRESULT SmsSimPoll(SMS_SIM *sim);
void SmsSimClose(SMS_SIM *sim);

// Advance at most one IOCTL on this slot. S_FALSE means idle or awaiting
// another FETCH. A send failure is terminal even if the outcome is unknown.
// original is the immutable target of a send, including all its FETCH calls.
HRESULT SmsSimStep(SMS_SIM *sim, unsigned slot, const SIM_TARGET *original,
                   const SMS_SUBMIT *send, SMS_RESULT *result);
