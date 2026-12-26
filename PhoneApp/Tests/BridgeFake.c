/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "../PhoneDevice.h"
#include "../Sms.h"
#include <string.h>

/* Test-only native controllers. All addresses, counters and text are synthetic. */
static PhoneView Current;
static DWORD Thread = 1;
static unsigned Starts, Stops, Subscriptions, Refreshes, Sends, Calls, Audio, Data, Unsubscribes;
static int FailRefresh;
static SMS_DISPLAY Borrowed;
static WCHAR Line[40], Peer[12], Body[20];

DWORD GetCurrentThreadId(void) { return Thread; }
DWORD GetWindowThreadProcessId(HWND w, DWORD *process)
{
    (void)process;
    return w == (HWND)7 ? 2 : 1;
}

void BridgeScenario(unsigned scenario)
{
    Thread = scenario == 12 ? 2 : 1;
    Current = (PhoneView){0};
    Current.Sims.Version = SIM_IO_VERSION;
    Current.Sims.Flags = SIM_DUAL;
    for (unsigned i = 0; i < SIM_COUNT; ++i) {
        SIM_LINE *line = &Current.Sims.Lines[i];
        line->State = SIM_READY;
        line->Phone.Version = MDM_PHONE_VERSION;
        line->Phone.Ims = MDM_PHONE_IMS_REGISTERED;
        line->Registered = 1;
        line->Generation = i ? 0xf0000022u : 0;
        line->Phone.Sequence = 0x80000001u + i;
    }
    Current.Audio = (AUDIO_VIEW){AudioMuted, LinkLost, VOICE_SPEAKER};
    Current.Sims.SwitchError = 0xf0010002u;
    SIM_LINE *second = &Current.Sims.Lines[1];
    memcpy(second->Phone.Number, "+123", 5);
    second->Phone.Result = 11;
    switch (scenario) {
    case 1: ++second->Generation; break;
    case 2: ++second->Phone.Sequence; break;
    case 3: Current.Legacy = TRUE; Current.Sims.Flags = 0; *second = (SIM_LINE){0}; break;
    case 4:
        Current.CommandDone = TRUE;
        Current.CommandSlot = 1;
        Current.CommandError = 0xf0020003u;
        Current.DataCommand = TRUE;
        break;
    case 5: second->Phone.State = Talking; break;
    case 6: Current.Busy = TRUE; break;
    case 7: Current.Sims.Flags |= SIM_SWITCHING; break;
    case 8: Current.Error = 0xf0030004u; break;
    case 9: second->State = SIM_LOCKED; break;
    case 10: second->Phone.State = Ringing; break;
    case 11: second->Phone.Pending = Refresh; break;
    case 13: FailRefresh = 1; break;
    case 14: Current.Sims.DataSlot = 1; break;
    }
}

unsigned BridgeCount(unsigned which)
{
    const unsigned counts[] = {Starts, Stops, Subscriptions, Unsubscribes, Refreshes, Calls, Audio, Data, Sends};
    return which < sizeof(counts) / sizeof(counts[0]) ? counts[which] : 0;
}

BOOL PhoneStart(HWND w) { ++Starts; return w == (HWND)1; }
void PhoneStop(void) { ++Stops; }
PhoneView PhoneRead(void)
{
    PhoneView copy = Current;
    Current.CommandDone = FALSE;
    return copy;
}

unsigned PhoneActive(const PhoneView *v)
{
    if (!v->Error) {
        for (unsigned i = 0; i < SIM_COUNT; ++i)
            if (v->Sims.Lines[i].Phone.State) return i;
    }
    return SIM_COUNT;
}

BOOL PhonePending(const PhoneView *v)
{
    return v->Sims.Lines[0].Phone.Pending || v->Sims.Lines[1].Phone.Pending;
}

BOOL PhoneReady(const PhoneView *v, unsigned slot)
{
    return !v->Error && slot < SIM_COUNT &&
           (v->Legacy ? !slot : v->Sims.Lines[slot].State == SIM_READY);
}

BOOL PhoneCanSwitch(const PhoneView *v, unsigned slot)
{
    return PhoneReady(v, slot) && !v->Legacy && slot != v->Sims.DataSlot &&
           !(v->Sims.Flags & SIM_SWITCHING) && !PhonePending(v) && PhoneActive(v) == SIM_COUNT;
}

BOOL PhoneSubmit(PhoneLine line, const MDM_PHONE_REQUEST *req)
{
    ++Calls;
    return SameLine(line, PhoneLineAt(&Current, line.Target.Slot)) &&
           req->Sequence == Current.Sims.Lines[line.Target.Slot].Phone.Sequence &&
           (req->Action == Dial ? !strcmp(req->Number, "+123") : !req->Number[0]);
}

BOOL PhoneVoice(PhoneLine line, LINK_COMMAND command, uint32_t sequence)
{
    ++Audio;
    return SameLine(line, PhoneLineAt(&Current, 1)) && command == LinkMute &&
           sequence == Current.Sims.Lines[1].Phone.Sequence && PhoneActive(&Current) == 1;
}

BOOL PhoneData(PhoneLine line)
{
    ++Data;
    return SameLine(line, PhoneLineAt(&Current, 1));
}

HRESULT SmsStart(HWND w, UINT message)
{
    ++Subscriptions;
    if (w != (HWND)1 || message != 0x8011 || PHONE_UPDATE != 0x8010) return E_INVALIDARG;
    return Subscriptions == 1 ? E_ABORT : S_OK;
}

void SmsStop(void) { ++Unsubscribes; }

HRESULT SmsRefresh(void)
{
    ++Refreshes;
    if (!FailRefresh) return S_OK;
    FailRefresh = 0;
    return E_ABORT;
}

static BOOL equal(const WCHAR *a, const WCHAR *b)
{
    while (*a && *a == *b) { ++a; ++b; }
    return *a == *b;
}

HRESULT SmsSendChecked(unsigned slot, BOOL legacy, ULONG generation,
                       const WCHAR *number, const WCHAR *text)
{
    ++Sends;
    if (legacy != Current.Legacy || slot != 1 || generation != Current.Sims.Lines[1].Generation ||
        !equal(number, L"+123") || !equal(text, L"가나다")) return E_INVALIDARG;
    return S_OK;
}

LPARAM BridgeBorrow(unsigned kind)
{
    SecureZeroMemory(&Borrowed, sizeof(Borrowed));
    SecureZeroMemory(Line, sizeof(Line));
    SecureZeroMemory(Peer, sizeof(Peer));
    SecureZeroMemory(Body, sizeof(Body));
    if (!kind) return 0;
    memcpy(Line, L"합성 알림", sizeof(L"합성 알림"));
    Borrowed.line = Line;
    Borrowed.slot = kind == 3 ? 2 : kind == 5 ? 0 : 1;
    if (kind == 2 || kind == 5) {
        Borrowed.completed = TRUE;
        Borrowed.result = E_ABORT;
    } else {
        memcpy(Peer, L"TEST", sizeof(L"TEST"));
        memcpy(Body, L"가나다", sizeof(L"가나다"));
        Borrowed.peer = Peer;
        Borrowed.body = Body;
        Borrowed.alpha = TRUE;
        Borrowed.sent = Borrowed.draft = kind == 4;
        Borrowed.index = 0xf0000005u;
    }
    return (LPARAM)Line;
}

const SMS_DISPLAY *SmsDisplay(LPARAM borrowed)
{
    return borrowed && borrowed == (LPARAM)Borrowed.line ? &Borrowed : NULL;
}
