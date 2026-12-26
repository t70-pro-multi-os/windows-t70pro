/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "PhoneDevice.h"
#include "Sms.h"

#define TEXT_MESSAGE (WM_APP + 17)
#define EXPORT __declspec(dllexport)
C_ASSERT(PHONE_UPDATE == 0x8010 && TEXT_MESSAGE == 0x8011);
C_ASSERT(SIM_COUNT == 2);

/* P/Invoke boundary. Keep driver layouts, pointers and bitfields out of
 * device snapshots. The matching sequential structures live in PhoneInterop.cs. */
typedef struct {
    uint32_t State, Ims, CallState, Pending, Result, Registered, Generation, Sequence;
    WCHAR Number[32];
} BRIDGE_LINE;

typedef struct {
    BRIDGE_LINE Lines[SIM_COUNT];
    uint32_t Active, DataSlot, Flags, AudioPhase, AudioRoute, AudioError, CommandSlot;
    uint32_t Error, CommandError, SwitchError, Busy, Legacy, CommandDone, DataCommand, Session;
} BRIDGE_STATE;

typedef struct {
    uint32_t Session, Slot, Legacy, Generation, Sequence;
} BRIDGE_TARGET;

typedef struct {
    const WCHAR *Line, *Peer, *Body;
    uint32_t Slot, Sent, Draft, Alpha, Completed, Index;
    int32_t Result;
} BRIDGE_TEXT;

C_ASSERT(sizeof(BRIDGE_LINE) == 96);
C_ASSERT(sizeof(BRIDGE_STATE) == 252);
C_ASSERT(sizeof(BRIDGE_TARGET) == 20);
C_ASSERT(sizeof(BRIDGE_TEXT) == 56);

static HWND Window;
static DWORD Owner;
static uint32_t Session;
static BOOL Subscribed;
static unsigned SendingSlot = SIM_COUNT;

/* PhoneRead consumes CommandDone. Preserve a completion seen while checking a
 * command until the window actually reads it. Keep no copy of either number. */
static struct {
    BOOL Done, Data;
    unsigned Slot;
    DWORD Error;
} Completion;

static BOOL onOwner(void)
{
    return Window && Owner == GetCurrentThreadId();
}

static HRESULT subscribe(void)
{
    if (Subscribed) return S_OK;
    HRESULT hr = SmsStart(Window, TEXT_MESSAGE);
    Subscribed = SUCCEEDED(hr);
    return hr;
}

EXPORT BOOL WINAPI CellularStart(HWND window)
{
    DWORD thread = GetCurrentThreadId();
    if (!window || GetWindowThreadProcessId(window, NULL) != thread) return FALSE;
    if (Window) {
        if (Window != window || thread != Owner) return FALSE;
    } else {
        if (!PhoneStart(window)) return FALSE;
        Owner = thread;
        Window = window;
        if (!++Session) ++Session;
    }
    /* A missing SMS session must not disable calls. Refresh and an explicit
     * send can try starting it again without resubmitting any command. */
    (void)subscribe();
    return TRUE;
}

EXPORT void WINAPI CellularStop(void)
{
    if (!onOwner()) return;
    Window = NULL;
    Owner = 0;
    if (Subscribed) SmsStop();
    Subscribed = FALSE;
    SendingSlot = SIM_COUNT;
    PhoneStop();
    SecureZeroMemory(&Completion, sizeof(Completion));
}

static void numberToWide(WCHAR out[32], const char in[32])
{
    unsigned i = 0;
    for (; i < 31 && in[i]; ++i) out[i] = (WCHAR)(unsigned char)in[i];
    out[i] = 0;
}

EXPORT BOOL WINAPI CellularRead(BRIDGE_STATE *state, uint32_t size)
{
    if (!state || size != sizeof(*state)) return FALSE;
    *state = (BRIDGE_STATE){0};
    if (!onOwner()) return FALSE;
    PhoneView v = PhoneRead();
    state->Session = Session;
    state->Active = PhoneActive(&v);
    state->DataSlot = v.Sims.DataSlot;
    state->Flags = v.Sims.Flags;
    state->AudioPhase = v.Audio.Phase;
    state->AudioRoute = v.Audio.Route;
    state->AudioError = v.Audio.Error;
    state->Error = v.Error;
    if (!v.Error && v.Sims.Version != SIM_IO_VERSION) state->Error = ERROR_NOT_READY;
    state->SwitchError = v.Sims.SwitchError;
    state->Busy = v.Busy;
    state->Legacy = v.Legacy;
    state->CommandDone = Completion.Done || v.CommandDone;
    state->CommandSlot = Completion.Done ? Completion.Slot : v.CommandSlot;
    state->CommandError = Completion.Done ? Completion.Error : v.CommandError;
    state->DataCommand = Completion.Done ? Completion.Data : v.DataCommand;
    SecureZeroMemory(&Completion, sizeof(Completion));
    if (!state->Error) {
        for (unsigned i = 0; i < SIM_COUNT; ++i) {
            const SIM_LINE *line = &v.Sims.Lines[i];
            BRIDGE_LINE *out = &state->Lines[i];
            out->State = line->State;
            out->Ims = line->Phone.Ims;
            out->CallState = line->Phone.State;
            out->Pending = line->Phone.Pending;
            out->Result = line->Phone.Result;
            out->Registered = line->Registered;
            out->Generation = line->Generation;
            out->Sequence = line->Phone.Sequence;
            numberToWide(out->Number, line->Phone.Number);
        }
    }
    SecureZeroMemory(&v, sizeof(v));
    return TRUE;
}

/* Pass the original address through to the controller, even after checking
 * the current view. The controller validates it again on its I/O thread. */
static HRESULT targetView(const BRIDGE_TARGET *target, BOOL checkSequence,
                          PhoneLine *line, PhoneView *view)
{
    if (!onOwner()) return RPC_E_WRONG_THREAD;
    if (!target || target->Slot >= SIM_COUNT || target->Legacy > 1) return E_INVALIDARG;
    if (target->Session != Session) return HRESULT_FROM_WIN32(ERROR_INVALID_STATE);
    if (Completion.Done) return HRESULT_FROM_WIN32(ERROR_BUSY);
    unsigned slot = target->Slot;
    *line = (PhoneLine){{slot, target->Generation}, (BOOL)target->Legacy};
    *view = PhoneRead();
    if (view->CommandDone) {
        Completion.Done = TRUE;
        Completion.Data = view->DataCommand;
        Completion.Error = view->CommandError;
        Completion.Slot = view->CommandSlot;
    }
    if (view->Busy || view->CommandDone) return HRESULT_FROM_WIN32(ERROR_BUSY);
    if (view->Error) return HRESULT_FROM_WIN32(view->Error);
    if (!PhoneReady(view, slot) || !SameLine(*line, PhoneLineAt(view, slot)) ||
        (checkSequence && target->Sequence != view->Sims.Lines[slot].Phone.Sequence))
        return HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED);
    return S_OK;
}

EXPORT BOOL WINAPI CellularCall(const BRIDGE_TARGET *target, uint32_t action, const WCHAR *number)
{
    PhoneView v = {0};
    PhoneLine line;
    MDM_PHONE_REQUEST request = {0};
    BOOL ok = (action != Dial || number) && SUCCEEDED(targetView(target, TRUE, &line, &v)) &&
              CallRequest(&v.Sims.Lines[line.Target.Slot].Phone, action, number, &request) &&
              PhoneSubmit(line, &request);
    SecureZeroMemory(&request, sizeof(request));
    SecureZeroMemory(&v, sizeof(v));
    return ok;
}

EXPORT BOOL WINAPI CellularAudio(const BRIDGE_TARGET *target, uint32_t command)
{
    PhoneView v = {0};
    PhoneLine line;
    BOOL ok = command >= LinkWired && command <= LinkStop &&
              SUCCEEDED(targetView(target, TRUE, &line, &v)) &&
              PhoneVoice(line, (LINK_COMMAND)command, target->Sequence);
    SecureZeroMemory(&v, sizeof(v));
    return ok;
}

EXPORT BOOL WINAPI CellularData(const BRIDGE_TARGET *target)
{
    PhoneView v = {0};
    PhoneLine line;
    BOOL ok = SUCCEEDED(targetView(target, FALSE, &line, &v)) && SendingSlot == SIM_COUNT &&
              PhoneCanSwitch(&v, line.Target.Slot) && PhoneData(line);
    SecureZeroMemory(&v, sizeof(v));
    return ok;
}

EXPORT HRESULT WINAPI CellularSend(const BRIDGE_TARGET *target, const WCHAR *number, const WCHAR *text)
{
    if (!number || !text || !*text) return E_INVALIDARG;
    PhoneView v = {0};
    PhoneLine line;
    HRESULT hr = targetView(target, FALSE, &line, &v);
    if (SUCCEEDED(hr) && (SendingSlot != SIM_COUNT || (v.Sims.Flags & SIM_SWITCHING) ||
                          PhonePending(&v) || PhoneActive(&v) != SIM_COUNT))
        hr = HRESULT_FROM_WIN32(ERROR_BUSY);
    SecureZeroMemory(&v, sizeof(v));
    if (FAILED(hr)) return hr;
    char digits[32];
    WCHAR normalized[32];
    if (!CallNumber(number, digits)) hr = E_INVALIDARG;
    else {
        numberToWide(normalized, digits);
        hr = subscribe();
        if (SUCCEEDED(hr)) {
            hr = SmsSendChecked(line.Target.Slot, line.Legacy, line.Target.Generation, normalized, text);
            if (SUCCEEDED(hr)) SendingSlot = line.Target.Slot;
        }
    }
    SecureZeroMemory(digits, sizeof(digits));
    SecureZeroMemory(normalized, sizeof(normalized));
    return hr;
}

EXPORT HRESULT WINAPI CellularRefresh(void)
{
    if (!onOwner()) return RPC_E_WRONG_THREAD;
    HRESULT hr = subscribe();
    if (FAILED(hr)) return hr;
    hr = SmsRefresh();
    /* Do not detach a pending completion, even on a worker failure. */
    if (SendingSlot == SIM_COUNT && (hr == E_ABORT || hr == CO_E_NOTINITIALIZED)) {
        SmsStop();
        Subscribed = FALSE;
        hr = subscribe();
        if (SUCCEEDED(hr)) hr = SmsRefresh();
    }
    return hr;
}

/* The SMS backend validates the opaque LPARAM. Its three strings remain
 * borrowed only within SendMessageW. The managed hook copies them inline. */
EXPORT BOOL WINAPI CellularReceive(LPARAM borrowed, BRIDGE_TEXT *out, uint32_t size)
{
    if (!onOwner() || !Subscribed || !borrowed || !out || size != sizeof(*out)) return FALSE;
    const SMS_DISPLAY *message = SmsDisplay(borrowed);
    if (!message || message->slot >= SIM_COUNT || message->line != (const WCHAR *)borrowed)
        return FALSE;
    *out = (BRIDGE_TEXT){message->line, message->peer, message->body, message->slot,
                         message->sent, message->draft, message->alpha, message->completed,
                         message->index, message->result};
    if (message->completed && SendingSlot == message->slot) SendingSlot = SIM_COUNT;
    return TRUE;
}
