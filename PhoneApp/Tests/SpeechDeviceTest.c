/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Windows ARM64 ABI test. No request leaves the emulator. */
#include "../SpeechDevice.h"
#include "../../MtkWwan/MdmVoice.h"
#include <winioctl.h>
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
    VERIFY(!wcscmp(name, L"opaque") && access == (GENERIC_READ | GENERIC_WRITE));
    ++opened;
    return WAVE;
}
static void Close(HANDLE h)
{
    VERIFY(h == WAVE && !live);
    ++closed;
}
static VOICE_WRITE Post(void *context, uint8_t *frame, uint32_t n)
{
    VERIFY(!context && frame[8] == 5 && (n == 150 || n == 16));
    if (n == 16) { VERIFY(!live); ++canceled; }
    return VoicePosted;
}

static BOOL Control(HANDLE h, DWORD code, void *in, DWORD n, void *out, DWORD size, DWORD *done)
{
    *done = 0;
    if (h == MODEM) {
        VERIFY(n == 24 && size == 32 && code == IOCTL_MDM_VOICE);
        BOOL ok = MdmVoiceRequest(&voice, 1, 17, 10, in, out, FakeClock);
        MdmVoiceService(&voice, 1, FakeClock, Post, NULL);
        if (ok) *done = 32;
        return ok;
    }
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

int TestMain(void)
{
    SPEECH_DEVICE d = {0};
    MDM_PHONE_STATUS s = {.Version = 1, .State = 3, .Sequence = 17};
    const uint8_t ack[16] = {255,255,255,255,0,0,0x20,0xaf,4};
    wrong = 1;
    SpeechDeviceUpdate(&d, MODEM, &s, LinkSpeaker, 17);
    CHECK(!opened && !live && d.Client.View.Error == LinkNoOutput);
    wrong = 0; count = 2;
    SpeechDeviceUpdate(&d, MODEM, &s, LinkSpeaker, 17);
    CHECK(!live && opened == closed && !voice.Step);
    count = 1; badPins = TRUE;
    SpeechDeviceUpdate(&d, MODEM, &s, LinkSpeaker, 17);
    CHECK(!live && opened == closed && !voice.Step);
    badPins = FALSE; pins = 0;
    SpeechDeviceUpdate(&d, MODEM, &s, LinkSpeaker, 17);
    CHECK(pins == 1 && !live && voice.Step == VoiceWaitOn);
    MdmVoiceReceive(&voice, ack, 16, ++FakeClock);
    SpeechDeviceUpdate(&d, MODEM, &s, LinkPoll, 0);
    CHECK(live && pins == 2 && holds == 1);
    for (int i = 0; i < 51; ++i) {
        FakeClock += 200;
        SpeechDeviceUpdate(&d, MODEM, &s, LinkPoll, 0);
    }
    CHECK(live && pins == 3 && holds == 52);
    SpeechDeviceUpdate(&d, MODEM, &s, LinkMute, 17);
    CHECK(d.Client.View.Phase == AudioMuted);
    SpeechDeviceUpdate(&d, MODEM, NULL, LinkStop, 0);
    CHECK(!live && opened == closed && canceled == 1 && voice.Step == VoiceWaitOff);
    return failed;
}
