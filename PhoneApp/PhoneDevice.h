/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once
#include <windows.h>
#ifdef __cplusplus
extern "C" {
#endif
#include "CallLogic.h"
#include "SpeechClient.h"
#include "../MtkWwan/SimIo.h"

/* Keep the protocol as part of the address. A new SIM1 with generation
 * zero and a legacy controller are still different command destinations. */
typedef struct {
    SIM_TARGET Target;
    BOOL Legacy;
} PhoneLine;

/* A valid legacy snapshot has only Lines[0].Phone. SIM state, registration
 * and data mapping are unavailable there. On query error neither line is
 * usable. PhoneRead consumes CommandDone, which reports IOCTL acceptance.
 * Actual call, audio and data progress comes from Sims and Audio. */
typedef struct {
    SIM_STATUS Sims;
    AUDIO_VIEW Audio;
    DWORD Error, CommandError;
    BOOL Legacy, CommandDone, DataCommand, Busy;
    unsigned CommandSlot;
} PhoneView;
#define PHONE_UPDATE (WM_APP + 16)

static inline PhoneLine PhoneLineAt(const PhoneView *v, unsigned slot)
{
    PhoneLine line = {{slot, slot < SIM_COUNT ? v->Sims.Lines[slot].Generation : 0}, v->Legacy};
    return line;
}

static inline BOOL SameLine(PhoneLine a, PhoneLine b)
{
    return a.Target.Slot == b.Target.Slot && a.Target.Generation == b.Target.Generation &&
           a.Legacy == b.Legacy;
}

/* Capture PhoneLine and the phone Sequence together when prompting. Use
 * PhoneActive for answer, hangup and voice, never the outgoing preference.
 * The current conversation takes priority over a second ringing line. */
unsigned PhoneActive(const PhoneView *v); /* SIM_COUNT when idle */
BOOL PhonePending(const PhoneView *v);
BOOL PhoneReady(const PhoneView *v, unsigned slot);
BOOL PhoneCanSwitch(const PhoneView *v, unsigned slot);
BOOL PhoneStart(HWND window);
void PhoneStop(void);
BOOL PhoneSubmit(PhoneLine line, const MDM_PHONE_REQUEST *request);
BOOL PhoneVoice(PhoneLine line, LINK_COMMAND command, uint32_t sequence);
BOOL PhoneData(PhoneLine line);
PhoneView PhoneRead(void);
#ifdef __cplusplus
}
#endif
