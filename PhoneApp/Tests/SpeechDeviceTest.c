/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Windows ARM64 ABI test. No request leaves the emulator. */
#include "../SpeechDevice.h"
#include "../../MtkWwan/MdmVoice.h"
#include <winioctl.h>
#include <cfgmgr32.h>
#include "../../MtkWwan/MdmPhoneIo.h"
#include <setupapi.h>
#include <ks.h>
#include <wchar.h>

#define MODEM ((HANDLE)4)
#define WAVE ((HANDLE)5)
#define VERIFY(x) do { if (!(x) && !failed) failed = __LINE__; } while (0)
#define CHECK(x) do { if (!(x)) return __LINE__; } while (0)

static MDM_VOICE voice;
static ULONGLONG FakeClock = 100;
static int failed, pins, live, holds, count = 1, opened, closed, wrong, canceled;
static DWORD last;
static BOOL badPins;
static union { DWORD align; WCHAR data[256]; } path;

static BOOL Enum(DWORD index)
{
    if (index < (DWORD)count) return TRUE;
    last = ERROR_NO_MORE_ITEMS;
    return FALSE;
}
static BOOL Property(DWORD prop, DWORD *type, BYTE *buffer)
{
    *type = prop == SPDRP_SERVICE ? REG_SZ : REG_MULTI_SZ;
    const WCHAR *s = prop == SPDRP_SERVICE ? (wrong ? L"Other" : L"MtkAudio") : L"ACPI\\HANA67AD";
    memcpy(buffer, s, (wcslen(s) + 1) * sizeof(WCHAR));
    return TRUE;
}
static BOOL Detail(SP_DEVICE_INTERFACE_DETAIL_DATA_W *d, DWORD *bytes)
{
    if (!d) {
        *bytes = sizeof(path);
        last = ERROR_INSUFFICIENT_BUFFER;
        return FALSE;
    }
    VERIFY(d->cbSize == sizeof(*d));
    memcpy(d->DevicePath, L"opaque", sizeof(L"opaque"));
    return TRUE;
}
static HANDLE Open(const WCHAR *name, DWORD access)
{
    VERIFY(access == (GENERIC_READ | GENERIC_WRITE));
    if (!wcscmp(name, L"radio")) return MODEM;
    VERIFY(!wcscmp(name, L"opaque"));
    ++opened;
    return WAVE;
}
static void Close(HANDLE h)
{
    if (h == MODEM) return;
    VERIFY(h == WAVE && !live);
    ++closed;
}
static VOICE_WRITE Post(void *context, uint8_t *frame, uint32_t n)
{
    VERIFY(!context && frame[8] == 5 && (n == 150 || n == 16));
    if (n == 16) { VERIFY(!live); ++canceled; }
    return VoicePosted;
}

static SIM_STATUS snapshot;
static SIM_TARGET expected;
static DWORD statusError, commandError;
static BOOL shortStatus, shortVoice, oldVoice = TRUE;
static unsigned queries, oldQueries, calls, oldCalls, switches, speechOps;
static unsigned waits, wakes, notices;
static DWORD lastAction;

static BOOL CheckTarget(SIM_TARGET target)
{
    return target.Slot == expected.Slot && target.Generation == expected.Generation;
}

static BOOL ModemControl(DWORD code, void *in, DWORD n, void *out, DWORD size, DWORD *done)
{
    if (code == IOCTL_MDM_SIM_STATUS || code == IOCTL_MDM_PHONE_STATUS) {
        VERIFY(!in && !n && out);
        if (code == IOCTL_MDM_SIM_STATUS) {
            ++queries;
            if (statusError) { last = statusError; return FALSE; }
            VERIFY(size == sizeof(SIM_STATUS));
            *(SIM_STATUS *)out = snapshot;
        } else {
            ++oldQueries;
            VERIFY(size == sizeof(MDM_PHONE_STATUS));
            *(MDM_PHONE_STATUS *)out = snapshot.Lines[0].Phone;
        }
        *done = size - (shortStatus ? 1U : 0U);
        return TRUE;
    }
    if (code == IOCTL_MDM_SIM_CALL || code == IOCTL_MDM_PHONE_REQUEST || code == IOCTL_MDM_SIM_DATA) {
        VERIFY(in && !out && !size);
        if (code == IOCTL_MDM_SIM_DATA) {
            VERIFY(n == sizeof(SIM_TARGET) && CheckTarget(*(SIM_TARGET *)in));
            ++switches;
            if (!commandError) snapshot.Flags |= SIM_SWITCHING;
        } else if (code == IOCTL_MDM_SIM_CALL) {
            SIM_CALL *call = in;
            VERIFY(n == sizeof(*call) && CheckTarget(call->Target));
            VERIFY(call->Request.Version == MDM_PHONE_VERSION && call->Request.Sequence == 17);
            lastAction = call->Request.Action;
            ++calls;
        } else {
            VERIFY(n == sizeof(MDM_PHONE_REQUEST));
            ++oldCalls;
        }
        if (commandError) { last = commandError; return FALSE; }
        return TRUE;
    }
    VOICE_REQUEST *request = in;
    if (oldVoice) {
        VERIFY(code == IOCTL_MDM_VOICE && n == sizeof(*request));
    } else {
        if (code != IOCTL_MDM_SIM_VOICE || n != sizeof(SIM_VOICE)) {
            VERIFY(FALSE);
            return FALSE;
        }
        SIM_VOICE *r = in;
        VERIFY(CheckTarget(r->Target));
        request = &r->Request;
    }
    VERIFY(size == sizeof(VOICE_REPLY));
    if (request->Action == VOICE_END) VERIFY(!live);
    ++speechOps;
    if (commandError) { last = commandError; return FALSE; }
    BOOL ok = MdmVoiceRequest(&voice, 1, 17, 10, request, out, FakeClock);
    MdmVoiceService(&voice, 1, FakeClock, Post, NULL);
    if (ok) *done = shortVoice ? size - 1U : size;
    return ok;
}

static BOOL Control(HANDLE h, DWORD code, void *in, DWORD n, void *out, DWORD size, DWORD *done)
{
    *done = 0;
    if (h == MODEM) return ModemControl(code, in, n, out, size, done);
    VERIFY(h == WAVE && opened == closed + 1);
    if (code == IOCTL_KS_PROPERTY) {
        KSPROPERTY *p = in;
        VERIFY(n == sizeof(*p) && p->Flags == KSPROPERTY_TYPE_GET &&
               p->Set.Data1 == 0x8c134960 && p->Id == KSPROPERTY_PIN_CTYPES && size == 4);
        *(ULONG *)out = badPins ? 1 : 2;
        *done = 4;
        ++pins;
        return TRUE;
    }
    VERIFY(code == IOCTL_MTK_SPEECH && n == 16 && !out && !size);
    const MTK_SPEECH_REQUEST *r = in;
    if (r->Action == MTK_SPEECH_PROBE) VERIFY(!live && !r->PcmRate && r->Flags == 2);
    else if (r->Action == MTK_SPEECH_START) {
        VERIFY(voice.Step == VoiceRunning && pins >= 2 && !live && r->PcmRate == 48000 && r->Flags == 3);
        live = 1;
    } else if (r->Action == MTK_SPEECH_STOP) live = 0;
    else { VERIFY(live && !r->Flags && !r->PcmRate); ++holds; }
    return TRUE;
}

#define SetupDiGetClassDevsW(a,b,c,d) ((void)(a), (HDEVINFO)2)
#define SetupDiEnumDeviceInterfaces(a,b,c,d,e) ((void)(e),Enum(d))
#define SetupDiGetDeviceInterfaceDetailW(a,b,c,d,e,f) Detail(c,e)
#define SetupDiGetDeviceRegistryPropertyW(a,b,c,d,e,f,g) ((void)(a),(void)(b),Property(c,d,e))
#define SetupDiDestroyDeviceInfoList(a) ((void)(a))
#define CreateFileW(a,b,c,d,e,f,g) Open(a,b)
#define CloseHandle(a) Close(a)
#define GetLastError() last
#define HeapAlloc(h,f,n) ((void)(n), (void *)&path)
#define HeapFree(h,f,p) ((void)(p))
#define GetTickCount64() FakeClock
#define lstrcmpiW(a,b) wcscmp(a,b)
#define DeviceIoControl(a,b,c,d,e,f,g,h) Control(a,b,c,d,e,f,g)
#include "../SpeechDevice.c"

/* Run the actual controller queue synchronously. Each Monitor call takes
 * one queued command and a second, unsolicited polling pass before stop. */
static DWORD WaitStep(HANDLE *events)
{
    VERIFY(events != NULL);
    return waits++ < 2 ? WAIT_TIMEOUT : WAIT_OBJECT_0;
}

static CONFIGRET RadioList(WCHAR *buffer, ULONG length)
{
    static const WCHAR names[] = L"radio\0";
    VERIFY(length == sizeof(names) / sizeof(names[0]));
    memcpy(buffer, names, sizeof(names));
    return CR_SUCCESS;
}

#define CM_Get_Device_Interface_List_SizeW(a,b,c,d) ((void)(b),*(a)=7U,CR_SUCCESS)
#define CM_Get_Device_Interface_ListW(a,b,c,d,e) ((void)(a),RadioList(c,d))
#define WaitForMultipleObjects(a,b,c,d) ((void)(d),WaitStep(b))
#define WaitForSingleObject(a,b) ((void)(a),WAIT_TIMEOUT)
#define PostMessageW(a,b,c,d) ((void)(a),++notices)
#define SetEvent(a) ((void)(a),++wakes,TRUE)
#define AcquireSRWLockExclusive(a) ((void)(a))
#define ReleaseSRWLockExclusive(a) ((void)(a))
#include "../CallLogic.c"
#include "../PhoneDevice.c"

static SIM_STATUS TwoLines(void)
{
    SIM_STATUS s = {.Version = SIM_IO_VERSION, .Flags = SIM_DUAL};
    for (unsigned i = 0; i < SIM_COUNT; ++i) {
        SIM_LINE *line = &s.Lines[i];
        line->State = SIM_READY;
        line->Registered = 1;
        line->Generation = 29 + i;
        line->Phone = (MDM_PHONE_STATUS){.Version = MDM_PHONE_VERSION, .Sequence = 17,
                                       .Ims = MDM_PHONE_IMS_REGISTERED};
    }
    return s;
}

static PhoneView Drain(void)
{
    waits = 0;
    unsigned before = notices;
    Monitor(NULL);
    VERIFY(waits == 3 && notices > before && !Next.Data && !Next.Request.Action && Next.Voice == LinkPoll);
    PhoneView v = PhoneRead();
    VERIFY(!v.Busy && !PhoneRead().CommandDone);
    return v;
}

static int TestRouting(void)
{
    snapshot = TwoLines();
    BOOL detected = FALSE;
    PhoneView v = {0};
    const DWORD errors[] = {ERROR_ACCESS_DENIED, ERROR_DEVICE_NOT_CONNECTED,
                            ERROR_INVALID_DATA, ERROR_INVALID_PARAMETER, ERROR_BUSY};
    for (unsigned i = 0; i < sizeof(errors) / sizeof(errors[0]); ++i) {
        statusError = errors[i];
        CHECK(Query(MODEM, &v, &detected) == statusError && !v.Legacy && !oldQueries);
    }
    statusError = ERROR_INVALID_FUNCTION;
    shortStatus = TRUE;
    CHECK(Query(MODEM, &v, &detected) == ERROR_INVALID_DATA && !v.Legacy);
    shortStatus = FALSE;
    CHECK(!Query(MODEM, &v, &detected) && v.Legacy && oldQueries == 2);
    CHECK(PhoneReady(&v, 0) && !PhoneReady(&v, 1) && !PhoneCanSwitch(&v, 1));
    PhoneCommand c = {.Line = PhoneLineAt(&v, 1)};
    CHECK(CallRequest(&v.Sims.Lines[0].Phone, Refresh, L"", &c.Request));
    CHECK(Dispatch(MODEM, &v, &c) == ERROR_INVALID_STATE && !oldCalls);
    c.Line = PhoneLineAt(&v, 0);
    CHECK(!Dispatch(MODEM, &v, &c) && oldCalls == 1);
    statusError = ERROR_NOT_SUPPORTED;
    CHECK(!Query(MODEM, &v, &detected) && v.Legacy && oldQueries == 3);
    statusError = 0;
    shortStatus = TRUE;
    CHECK(Query(MODEM, &v, &detected) == ERROR_INVALID_DATA && detected && !v.Legacy);
    shortStatus = FALSE;
    statusError = ERROR_INVALID_FUNCTION;
    CHECK(Query(MODEM, &v, &detected) == statusError && oldQueries == 3);
    statusError = 0;
    snapshot.DataSlot = SIM_COUNT;
    CHECK(Query(MODEM, &v, &detected) == ERROR_INVALID_DATA);
    snapshot = TwoLines();
    snapshot.Lines[1].Phone.Number[31] = 'x';
    CHECK(Query(MODEM, &v, &detected) == ERROR_INVALID_DATA);
    snapshot = TwoLines();
    snapshot.Lines[0].Phone.State = snapshot.Lines[1].Phone.State = Talking;
    CHECK(Query(MODEM, &v, &detected) == ERROR_INVALID_DATA && oldQueries == 3);
    snapshot = TwoLines();
    CHECK(!Query(MODEM, &v, &detected) && !v.Legacy && PhoneActive(&v) == SIM_COUNT);
    CHECK(Dispatch(MODEM, &v, &c) == ERROR_INVALID_STATE && !calls && oldCalls == 1);
    CHECK(!PhoneReady(&v, SIM_COUNT));
    for (unsigned state = SIM_UNKNOWN; state <= SIM_ERROR; ++state) {
        v.Sims.Lines[1].State = state;
        CHECK(!!PhoneReady(&v, 1) == (state == SIM_READY));
        CHECK(!!PhoneCanSwitch(&v, 1) == (state == SIM_READY));
    }
    v.Sims = TwoLines();
    v.Sims.Flags = 0;
    v.Sims.DataSlot = 1;
    CHECK(PhoneReady(&v, 1) && !PhoneReady(&v, 0) && !PhoneCanSwitch(&v, 0));
    Worker = (HANDLE)8;
    for (unsigned slot = 0; slot < SIM_COUNT; ++slot) {
        snapshot = TwoLines();
        CHECK(!Query(MODEM, &View, &detected));
        PhoneLine line = PhoneLineAt(&View, slot);
        expected = line.Target;
        MDM_PHONE_REQUEST request;
        CHECK(CallRequest(&View.Sims.Lines[slot].Phone, Dial, L"555", &request));
        CHECK(PhoneSubmit(line, &request) && !PhoneSubmit(line, &request));
        unsigned before = calls;
        v = Drain();
        CHECK(v.CommandDone && !v.CommandError && v.CommandSlot == slot && !v.DataCommand);
        CHECK(calls == before + 1 && lastAction == Dial);
        CHECK(PhoneSubmit(line, &request));
        ++snapshot.Lines[slot].Generation;
        v = Drain();
        CHECK(v.CommandError == ERROR_INVALID_STATE && calls == before + 1);
        CHECK(!PhoneSubmit(line, &request));
        --snapshot.Lines[slot].Generation;
        CHECK(!Query(MODEM, &View, &detected));
        CHECK(PhoneSubmit(line, &request));
        ++snapshot.Lines[slot].Phone.Sequence;
        v = Drain();
        CHECK(v.CommandError == ERROR_INVALID_STATE && calls == before + 1);
        --snapshot.Lines[slot].Phone.Sequence;
        snapshot.Lines[slot].Phone.State = Ringing;
        CHECK(!Query(MODEM, &View, &detected) && PhoneActive(&View) == slot);
        CHECK(!PhoneSubmit(PhoneLineAt(&View, 1 - slot), &request));
        CHECK(CallRequest(&View.Sims.Lines[slot].Phone, Answer, L"", &request));
        CHECK(PhoneSubmit(line, &request));
        v = Drain();
        CHECK(!v.CommandError && lastAction == Answer && calls == before + 2);
        snapshot.Lines[slot].Phone.State = Talking;
        snapshot.Lines[1 - slot].Phone.State = Ringing;
        CHECK(!Query(MODEM, &View, &detected) && PhoneActive(&View) == slot);
        CHECK(!PhoneSubmit(PhoneLineAt(&View, 1 - slot), &request));
        CHECK(!PhoneVoice(PhoneLineAt(&View, 1 - slot), LinkSpeaker, 17));
        CHECK(CallRequest(&View.Sims.Lines[slot].Phone, Hangup, L"", &request));
        CHECK(PhoneSubmit(line, &request));
        commandError = ERROR_NOT_SUPPORTED;
        v = Drain();
        CHECK(v.CommandError == commandError && calls == before + 3 && lastAction == Hangup && oldCalls == 1);
        commandError = 0;
        snapshot = TwoLines();
        snapshot.DataSlot = 1 - slot;
        CHECK(!Query(MODEM, &View, &detected));
        CHECK(!PhoneCanSwitch(&View, 1 - slot) && PhoneCanSwitch(&View, slot));
        View.Sims.Lines[1 - slot].Phone.Pending = Refresh;
        CHECK(PhonePending(&View) && !PhoneData(line));
        View.Sims.Lines[1 - slot].Phone.Pending = 0;
        View.Sims.Lines[1 - slot].Phone.State = Talking;
        CHECK(!PhoneData(line));
        View.Sims.Lines[1 - slot].Phone.State = Idle;
        View.Sims.Flags |= SIM_CONNECTED;
        CHECK(!PhoneData(line));
        View.Sims.Flags = SIM_DUAL;
        CHECK(PhoneData(line));
        snapshot.Flags |= SIM_CONNECTED; /* connected between confirmation and IOCTL */
        before = switches;
        v = Drain();
        CHECK(v.DataCommand && v.CommandError == ERROR_INVALID_STATE && switches == before);
        snapshot.Flags = SIM_DUAL;
        CHECK(!Query(MODEM, &View, &detected) && PhoneData(line));
        commandError = ERROR_ACCESS_DENIED;
        v = Drain();
        CHECK(v.CommandError == commandError && switches == before + 1 && oldCalls == 1);
        commandError = 0;
        CHECK(PhoneData(line));
        v = Drain();
        CHECK(v.CommandDone && !v.CommandError && v.DataCommand && v.CommandSlot == slot);
        CHECK(switches == before + 2 && (v.Sims.Flags & SIM_SWITCHING) && !PhoneData(line));
    }
    /* A protocol change on the newly opened handle must not turn a SIM2
     * request into a SIM1 command, even with an identical sequence. */
    snapshot = TwoLines();
    CHECK(!Query(MODEM, &View, &detected));
    c.Line = PhoneLineAt(&View, 1);
    CHECK(PhoneSubmit(c.Line, &c.Request));
    unsigned before = calls;
    statusError = ERROR_INVALID_FUNCTION;
    v = Drain();
    CHECK(v.Legacy && v.CommandError == ERROR_INVALID_STATE && oldCalls == 1 && calls == before);
    statusError = 0;
    Worker = NULL;
    return failed;
}

static int TestSpeechLines(const uint8_t *ack)
{
    oldVoice = FALSE;
    for (unsigned slot = 0; slot < SIM_COUNT; ++slot) {
        for (unsigned change = 0; change < 7; ++change) {
            MdmVoiceReset(&voice);
            SPEECH_DEVICE d = {0};
            PhoneView v = {.Sims = TwoLines()};
            v.Sims.Lines[slot].Phone.State = Talking;
            PhoneCommand c = {.Line = PhoneLineAt(&v, slot), .Voice = LinkSpeaker, .Request = {.Sequence = 17}};
            PhoneCommand poll = {0};
            expected = c.Line.Target;
            unsigned before = speechOps;
            if (change == 4) {
                commandError = ERROR_NOT_SUPPORTED;
                UpdateSpeech(&d, MODEM, &v, &c);
                commandError = 0;
                UpdateSpeech(&d, MODEM, &v, &poll);
                CHECK(!live && !d.Client.Open && opened == closed && speechOps == before + 1);
                continue;
            }
            UpdateSpeech(&d, MODEM, &v, &c);
            CHECK(!live && d.Client.View.Phase == AudioWaiting && speechOps == before + 1);
            MdmVoiceReceive(&voice, ack, 16, ++FakeClock);
            if (change == 5) {
                /* The modem acknowledged the old SIM just before removal. */
                ++v.Sims.Lines[slot].Generation;
                UpdateSpeech(&d, MODEM, &v, &poll);
                CHECK(!live && !d.Client.Open && voice.Step == VoiceWaitOff && speechOps == before + 2);
                continue;
            }
            UpdateSpeech(&d, MODEM, &v, &poll);
            CHECK(live && d.Client.View.Phase == AudioLive && speechOps == before + 2);
            c.Voice = LinkMute;
            UpdateSpeech(&d, MODEM, &v, &c);
            CHECK(d.Client.View.Phase == AudioMuted);
            if (change == 0) {
                v.Sims.Lines[slot].Phone.State = Idle;
                v.Sims.Lines[1 - slot].Phone.State = Talking;
            } else if (change == 1) {
                ++v.Sims.Lines[slot].Generation;
            } else if (change == 2) {
                shortVoice = TRUE;
            } else if (change == 3) {
                v.Error = ERROR_ACCESS_DENIED;
            } else {
                ++v.Sims.Lines[slot].Phone.Sequence;
                c.Voice = LinkUnmute;
            }
            UpdateSpeech(&d, MODEM, &v, change == 6 ? &c : &poll);
            shortVoice = FALSE;
            CHECK(!live && !d.Client.Open && !d.Client.Lease && opened == closed);
            CHECK(voice.Step == VoiceWaitOff && speechOps == before + (change == 2 ? 5 : 4));
            before = speechOps;
            UpdateSpeech(&d, MODEM, &v, &poll);
            CHECK(!live && speechOps == before);
        }
    }
    return failed;
}

int TestMain(void)
{
    SPEECH_DEVICE d = {0};
    PhoneLine first = {.Legacy = TRUE};
    MDM_PHONE_STATUS s = {.Version = 1, .State = 3, .Sequence = 17};
    const uint8_t ack[16] = {255,255,255,255,0,0,0x20,0xaf,4};
    wrong = 1;
    SpeechDeviceUpdate(&d, MODEM, first, &s, LinkSpeaker, 17);
    CHECK(!opened && !live && d.Client.View.Error == LinkNoOutput);
    wrong = 0; count = 2;
    SpeechDeviceUpdate(&d, MODEM, first, &s, LinkSpeaker, 17);
    CHECK(!live && opened == closed && !voice.Step);
    count = 1; badPins = TRUE;
    SpeechDeviceUpdate(&d, MODEM, first, &s, LinkSpeaker, 17);
    CHECK(!live && opened == closed && !voice.Step);
    badPins = FALSE; pins = 0;
    SpeechDeviceUpdate(&d, MODEM, first, &s, LinkSpeaker, 17);
    CHECK(pins == 1 && !live && voice.Step == VoiceWaitOn);
    MdmVoiceReceive(&voice, ack, 16, ++FakeClock);
    SpeechDeviceUpdate(&d, MODEM, first, &s, LinkPoll, 0);
    CHECK(live && pins == 2 && holds == 1);
    for (int i = 0; i < 51; ++i) {
        FakeClock += 200;
        SpeechDeviceUpdate(&d, MODEM, first, &s, LinkPoll, 0);
    }
    CHECK(live && pins == 3 && holds == 52);
    SpeechDeviceUpdate(&d, MODEM, first, &s, LinkMute, 17);
    CHECK(d.Client.View.Phase == AudioMuted);
    SpeechDeviceUpdate(&d, MODEM, first, NULL, LinkStop, 0);
    CHECK(!live && opened == closed && canceled == 1 && voice.Step == VoiceWaitOff);
    int line = TestRouting();
    if (line) return line;
    return TestSpeechLines(ack);
}
