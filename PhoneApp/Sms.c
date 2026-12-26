// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef COBJMACROS
#define COBJMACROS
#endif
#include "Sms.h"
#include "SmsPdu.h"
#include "SmsSim.h"
#include <devguid.h>
#include <setupapi.h>
#include <ocidl.h>
#include <mbnapi.h>
#include <strsafe.h>

// The MBN interfaces are intentionally used by this desktop COM application.
#ifdef _MSC_VER
#pragma warning(disable: 4995 4996)
#endif

enum { SMS_WAKE = WM_APP + 1, MAX_BATCH = 1024, MAX_EVENTS = 64 };
typedef enum { READ_RESULT, FLASH, SEND_RESULT, STORE_CHANGED } EVENT_KIND;

typedef struct SMS_EVENT {
    struct SMS_EVENT *next;
    EVENT_KIND kind;
    ULONG request, count;
    HRESULT result;
    BOOL more, skipped;
    SMS_PART parts[];
} SMS_EVENT;

// Only this owned copy is delivered to the GUI. No borrowed COM pointers,
// caller buffers or process addresses are placed in a posted message.
typedef struct SMS_NOTE {
    struct SMS_NOTE *next;
    SMS_DISPLAY data;
    BOOL incoming;
    uint32_t epoch;
    WCHAR peer[SMS_MAX_PEER];
    WCHAR line[];
} SMS_NOTE;

typedef struct {
    IMbnSmsEvents sink;
    LONG refs;
    WCHAR adapter[40]; // NetCfgInstanceId of the embedded adapter, immutable after Advise.

    // Short exchanges only. No I/O, COM calls, or synchronous notifications
    // under the lock. The GUI and the worker each own a reference.
    SRWLOCK lock;
    HWND bridge;
    HANDLE wake, worker;
    SMS_NOTE *notes, *last;
    unsigned noteCount;
    BOOL refresh, sending, legacy, lostCompletion, wakeMissed;
    unsigned launch;
    SIM_TARGET sendTarget;
    BOOL sendLegacy;
    uint32_t epoch[SIM_COUNT], generation[SIM_COUNT], sendEpoch, readyMask;
    SMS_EVENT *head, *tail;
    unsigned queued;
    BOOL lost, stopped, startingRead, reading;
    ULONG readId;

    // Only the GUI uses these fields.
    HWND window;
    UINT message;
    DWORD thread;
    BOOL dispatching;
    uint8_t reference;

    // The worker owns both transports. It initializes COM only on the
    // verified legacy path. The GUI never waits for a driver or COM call.
    SMS_SIM sim;
    HRESULT lastError;
    BOOL com;
    ULONGLONG sentAt;
    IMbnInterfaceManager *manager;
    IMbnSms *sms;
    IConnectionPoint *point;
    DWORD cookie;
    BOOL advised;
    BOOL wantAll, wantNew, seen, shown, incoming;
    ULONG currentIndex;
    MBN_SMS_FILTER pending;
    ULONG sendId;
    unsigned sent, total;
    SMS_INBOX inbox[SIM_COUNT];
    SMS_SUBMIT outgoing[SMS_MAX_PARTS];
    WCHAR line[SMS_MAX_TEXT + 64];
} SMS_SESSION;

static SMS_SESSION *active;
static SMS_DISPLAY display;

const SMS_DISPLAY *SmsDisplay(LPARAM borrowed)
{
    return borrowed && (PCWSTR)borrowed == display.line ? &display : NULL;
}
static const WCHAR bridgeClass[] = L"Cellular.MbnSms";

// The portable MBN capabilities do not identify an embedded modem. Match
// MtkWwan/MtkMdm.inf and use only that network device's NetCfgInstanceId.
static BOOL matchesModem(HDEVINFO devices, SP_DEVINFO_DATA *device)
{
    WCHAR service[64] = {0}, ids[512] = {0};
    DWORD type = 0;
    if (!SetupDiGetDeviceRegistryPropertyW(devices, device, SPDRP_SERVICE,
            &type, (BYTE *)service, sizeof(service) - sizeof(WCHAR), NULL) ||
        type != REG_SZ || lstrcmpiW(service, L"MtkMdm")) return FALSE;
    if (!SetupDiGetDeviceRegistryPropertyW(devices, device, SPDRP_HARDWAREID,
            &type, (BYTE *)ids, sizeof(ids) - 2 * sizeof(WCHAR), NULL) ||
        type != REG_MULTI_SZ) return FALSE;
    for (const WCHAR *id = ids; *id; id += wcslen(id) + 1)
        if (!lstrcmpiW(id, L"ACPI\\HANA67B8")) return TRUE;
    return FALSE;
}

static HRESULT findModem(SMS_SESSION *s)
{
    HDEVINFO devices = SetupDiGetClassDevsW(&GUID_DEVCLASS_NET, L"ACPI", NULL, DIGCF_PRESENT);
    if (devices == INVALID_HANDLE_VALUE) return HRESULT_FROM_WIN32(GetLastError());
    SP_DEVINFO_DATA device = {0};
    device.cbSize = sizeof(device);
    HRESULT hr = HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
    for (DWORD i = 0; ; ++i) {
        if (!SetupDiEnumDeviceInfo(devices, i, &device)) {
            DWORD e = GetLastError();
            if (e != ERROR_NO_MORE_ITEMS) hr = HRESULT_FROM_WIN32(e);
            break;
        }
        if (!matchesModem(devices, &device)) continue;
        if (SUCCEEDED(hr)) {
            hr = HRESULT_FROM_WIN32(ERROR_DUP_NAME);
            break;
        }
        HKEY key = SetupDiOpenDevRegKey(devices, &device, DICS_FLAG_GLOBAL, 0,
                                       DIREG_DRV, KEY_QUERY_VALUE);
        if (key == INVALID_HANDLE_VALUE) {
            hr = HRESULT_FROM_WIN32(GetLastError());
            break;
        }
        DWORD size = sizeof(s->adapter);
        LSTATUS status = RegGetValueW(key, NULL, L"NetCfgInstanceId", RRF_RT_REG_SZ,
                                      NULL, s->adapter, &size);
        RegCloseKey(key);
        hr = HRESULT_FROM_WIN32(status);
        if (FAILED(hr)) break;
        if (!s->adapter[0]) {
            hr = E_INVALIDARG;
            break;
        }
    }
    SetupDiDestroyDeviceInfoList(devices);
    return hr;
}

static HRESULT openModem(SMS_SESSION *s)
{
    HRESULT hr = findModem(s);
    if (FAILED(hr)) return hr;
    hr = CoCreateInstance(&CLSID_MbnInterfaceManager, NULL, CLSCTX_ALL,
                          &IID_IMbnInterfaceManager, (void **)&s->manager);
    if (FAILED(hr)) return hr;
    IMbnInterface *iface = NULL;
    hr = IMbnInterfaceManager_GetInterface(s->manager, s->adapter, &iface);
    if (FAILED(hr)) return hr;
    if (!iface) return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
    MBN_INTERFACE_CAPS caps = {0};
    hr = IMbnInterface_GetInterfaceCapability(iface, &caps);
    if (SUCCEEDED(hr)) {
        const ULONG needed = MBN_SMS_CAPS_PDU_SEND | MBN_SMS_CAPS_PDU_RECEIVE;
        if (!(caps.cellularClass & MBN_CELLULAR_CLASS_GSM) ||
            (caps.smsCaps & needed) != needed)
            hr = HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
        else
            hr = IMbnInterface_QueryInterface(iface, &IID_IMbnSms, (void **)&s->sms);
        SysFreeString(caps.customDataClass);
        SysFreeString(caps.customBandClass);
        SysFreeString(caps.deviceID); // Returned with caps. Never inspected.
        SysFreeString(caps.manufacturer);
        SysFreeString(caps.model);
        SysFreeString(caps.firmwareInfo);
    }
    IMbnInterface_Release(iface);
    return hr;
}

// Connection points on the manager report events for every modem. Compare
// interface IDs inside the callback apartment before accessing any messages.
static BOOL fromModem(SMS_SESSION *s, IMbnSms *source)
{
    IMbnInterface *iface = NULL;
    BSTR id = NULL;
    if (!source || FAILED(IMbnSms_QueryInterface(source, &IID_IMbnInterface, (void **)&iface)))
        return FALSE;
    HRESULT hr = IMbnInterface_get_InterfaceID(iface, &id);
    BOOL same = SUCCEEDED(hr) && id && !lstrcmpiW(id, s->adapter);
    SysFreeString(id);
    IMbnInterface_Release(iface);
    return same;
}

static ULONG STDMETHODCALLTYPE retain(IMbnSmsEvents *self)
{
    return (ULONG)InterlockedIncrement(&((SMS_SESSION *)self)->refs);
}

static ULONG STDMETHODCALLTYPE release(IMbnSmsEvents *self)
{
    SMS_SESSION *s = (SMS_SESSION *)self;
    ULONG refs = (ULONG)InterlockedDecrement(&s->refs);
    if (!refs) {
        if (s->wake) CloseHandle(s->wake);
        SecureZeroMemory(s, sizeof(*s));
        HeapFree(GetProcessHeap(), 0, s);
    }
    return refs;
}

static HRESULT STDMETHODCALLTYPE query(IMbnSmsEvents *self, REFIID iid, void **out)
{
    if (!out) return E_POINTER;
    *out = NULL;
    if (!IsEqualIID(iid, &IID_IUnknown) && !IsEqualIID(iid, &IID_IMbnSmsEvents))
        return E_NOINTERFACE;
    *out = self;
    retain(self);
    return S_OK;
}

static void freeEvent(SMS_EVENT *e)
{
    if (!e) return;
    SecureZeroMemory(e, sizeof(*e) + e->count * sizeof(SMS_PART));
    HeapFree(GetProcessHeap(), 0, e);
}

static void enqueue(SMS_SESSION *s, SMS_EVENT *e)
{
    AcquireSRWLockExclusive(&s->lock);
    if (s->bridge && !s->stopped) {
        if (!e || s->queued == MAX_EVENTS) s->lost = TRUE;
        else {
            ++s->queued;
            if (s->tail) s->tail->next = e;
            else s->head = e;
            s->tail = e;
            e = NULL;
        }
        SetEvent(s->wake);
    }
    ReleaseSRWLockExclusive(&s->lock);
    freeEvent(e);
}

static BOOL readPart(IUnknown *item, BOOL flash, SMS_PART *part)
{
    IMbnSmsReadMsgPdu *msg = NULL;
    if (!item || FAILED(IUnknown_QueryInterface(item, &IID_IMbnSmsReadMsgPdu, (void **)&msg)))
        return FALSE;
    BSTR hex = NULL;
    MBN_MSG_STATUS status = MBN_MSG_STATUS_NEW;
    if (!flash) IMbnSmsReadMsgPdu_get_Status(msg, &status);
    HRESULT hr = IMbnSmsReadMsgPdu_get_PduData(msg, &hex);
    BOOL ok = SUCCEEDED(hr) && hex && SmsPduDecode(hex, SysStringLen(hex), part);
    if (ok) {
        ULONG index = 0;
        part->draft = (status == MBN_MSG_STATUS_DRAFT);
        part->flash = (uint8_t)flash;
        if (!flash && SUCCEEDED(IMbnSmsReadMsgPdu_get_Index(msg, &index)))
            part->index = index;
    }
    if (hex) {
        SecureZeroMemory(hex, SysStringByteLen(hex));
        SysFreeString(hex);
    }
    IMbnSmsReadMsgPdu_Release(msg);
    return ok;
}

static HRESULT postEvent(IMbnSmsEvents *self, IMbnSms *source, EVENT_KIND kind,
                         ULONG request, HRESULT result, BOOL more,
                         MBN_SMS_FORMAT format, SAFEARRAY *messages)
{
    SMS_SESSION *s = (SMS_SESSION *)self;
    // Unadvise can race a callback. Do not fetch PDU data for a closed
    // session or another application's read. During SmsRead the service
    // may call us before it has returned the ID. Verify again on the STA.
    retain(self);
    AcquireSRWLockExclusive(&s->lock);
    BOOL accept = s->bridge && !s->stopped &&
        (kind != READ_RESULT || s->startingRead || (s->reading && request == s->readId));
    ReleaseSRWLockExclusive(&s->lock);
    if (!accept || !fromModem(s, source)) {
        release(self);
        return S_OK;
    }
    LONG lower = 0, upper = -1;
    ULONG count = 0;
    if (SUCCEEDED(result) && (kind == READ_RESULT || kind == FLASH)) {
        if (format != MBN_SMS_FORMAT_PDU) result = HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
        else if (messages) {
            if (SafeArrayGetDim(messages) != 1 ||
                SafeArrayGetElemsize(messages) != sizeof(IUnknown *) ||
                FAILED(SafeArrayGetLBound(messages, 1, &lower)) ||
                FAILED(SafeArrayGetUBound(messages, 1, &upper)) ||
                (int64_t)upper - lower + 1 > MAX_BATCH)
                result = E_INVALIDARG;
            else if (upper >= lower) count = (ULONG)(upper - lower + 1);
        }
    }
    SMS_EVENT *event = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                                  sizeof(*event) + count * sizeof(SMS_PART));
    if (event) {
        event->kind = kind;
        event->request = request;
        event->result = result;
        event->more = more;
        for (ULONG i = 0; i < count; ++i) {
            LONG index = lower + (LONG)i;
            IUnknown *item = NULL;
            if (SUCCEEDED(SafeArrayGetElement(messages, &index, &item)) &&
                readPart(item, kind == FLASH, &event->parts[event->count]))
                ++event->count;
            else event->skipped = TRUE;
            if (item) IUnknown_Release(item);
        }
    }
    enqueue(s, event);
    release(self);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE onRead(IMbnSmsEvents *self, IMbnSms *sms, MBN_SMS_FORMAT format,
                                        SAFEARRAY *messages, VARIANT_BOOL more,
                                        ULONG request, HRESULT status)
{
    return postEvent(self, sms, READ_RESULT, request, status, more != VARIANT_FALSE, format, messages);
}

static HRESULT STDMETHODCALLTYPE onFlash(IMbnSmsEvents *self, IMbnSms *sms, MBN_SMS_FORMAT format,
                                         SAFEARRAY *messages)
{
    return postEvent(self, sms, FLASH, 0, S_OK, FALSE, format, messages);
}

static HRESULT STDMETHODCALLTYPE onSent(IMbnSmsEvents *self, IMbnSms *sms,
                                        ULONG request, HRESULT status)
{
    return postEvent(self, sms, SEND_RESULT, request, status, FALSE, MBN_SMS_FORMAT_NONE, NULL);
}

static HRESULT STDMETHODCALLTYPE onChange(IMbnSmsEvents *self, IMbnSms *sms)
{
    return postEvent(self, sms, STORE_CHANGED, 0, S_OK, FALSE, MBN_SMS_FORMAT_NONE, NULL);
}

// We never set SMS configuration or delete messages.
static HRESULT STDMETHODCALLTYPE ignoreChange(IMbnSmsEvents *self, IMbnSms *sms)
{
    (void)self;
    (void)sms;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE ignoreResult(IMbnSmsEvents *self, IMbnSms *sms,
                                              ULONG request, HRESULT status)
{
    (void)request;
    (void)status;
    return ignoreChange(self, sms);
}

static IMbnSmsEventsVtbl events = {
    query, retain, release, ignoreChange, ignoreResult, onSent, onRead, onFlash,
    ignoreResult, onChange
};

static HRESULT subscribe(SMS_SESSION *s)
{
    IConnectionPointContainer *container = NULL;
    HRESULT hr = IMbnInterfaceManager_QueryInterface(s->manager,
        &IID_IConnectionPointContainer, (void **)&container);
    if (FAILED(hr)) return hr;
    hr = IConnectionPointContainer_FindConnectionPoint(container, &IID_IMbnSmsEvents, &s->point);
    IConnectionPointContainer_Release(container);
    if (FAILED(hr)) return hr;
    hr = IConnectionPoint_Advise(s->point, (IUnknown *)&s->sink, &s->cookie);
    s->advised = SUCCEEDED(hr);
    return hr;
}

static BOOL running(SMS_SESSION *s)
{
    AcquireSRWLockExclusive(&s->lock);
    BOOL alive = !s->stopped;
    ReleaseSRWLockExclusive(&s->lock);
    return alive;
}

static void freeNote(SMS_NOTE *note)
{
    if (!note) return;
    SecureZeroMemory(note, sizeof(*note) + (wcslen(note->line) + 1) * sizeof(WCHAR));
    HeapFree(GetProcessHeap(), 0, note);
}

static void present(SMS_SESSION *s, SMS_DISPLAY data, BOOL incoming)
{
    size_t bytes = (wcslen(data.line) + 1) * sizeof(WCHAR);
    SMS_NOTE *note = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*note) + bytes);
    if (note) {
        note->data = data;
        note->incoming = incoming;
        memcpy(note->line, data.line, bytes);
        note->data.line = note->line;
        if (data.peer) {
            StringCchCopyW(note->peer, ARRAYSIZE(note->peer), data.peer);
            note->data.peer = note->peer;
            note->data.body = note->line + (data.body - data.line);
        }
    }
    AcquireSRWLockExclusive(&s->lock);
    if (s->bridge && !s->stopped) {
        if (!note && data.completed) s->lostCompletion = TRUE;
        if (note && (s->noteCount < MAX_BATCH * SIM_COUNT || data.completed)) {
            note->epoch = s->epoch[data.slot];
            if (s->last) s->last->next = note;
            else s->notes = note;
            s->last = note;
            ++s->noteCount;
            note = NULL;
        }
        s->wakeMissed = !PostMessageW(s->bridge, SMS_WAKE, 0, 0);
    }
    ReleaseSRWLockExclusive(&s->lock);
    freeNote(note);
}

static void notifySlot(SMS_SESSION *s, unsigned slot, const WCHAR *line, HRESULT hr)
{
    present(s, (SMS_DISPLAY){.slot = slot, .line = line, .result = hr}, FALSE);
}

static void notify(SMS_SESSION *s, const WCHAR *line)
{
    notifySlot(s, 0, line, S_OK);
}

static void failureOn(SMS_SESSION *s, unsigned slot, const WCHAR *operation, HRESULT hr)
{
    WCHAR text[128];
    StringCchPrintfW(text, ARRAYSIZE(text), L"SIM%u %ls 실패 (0x%08lX)",
                     slot + 1, operation, (ULONG)hr);
    notifySlot(s, slot, text, hr);
}

static void failure(SMS_SESSION *s, const WCHAR *operation, HRESULT hr)
{
    failureOn(s, 0, operation, hr);
}

static HRESULT requestRead(SMS_SESSION *s, MBN_SMS_FILTER filter)
{
    if (s->reading) {
        // A pending refresh must not suppress a new-message alert.
        if (filter.flag == MBN_SMS_FLAG_ALL) s->wantAll = TRUE;
        else {
            // Closely spaced indications can expose the same latest index.
            // Fetch the other unread parts instead of repeating that index.
            if (s->wantNew || (s->currentIndex && filter.messageIndex == s->currentIndex))
                filter = (MBN_SMS_FILTER){MBN_SMS_FLAG_NEW, MBN_MESSAGE_INDEX_NONE};
            s->pending = filter;
            s->wantNew = TRUE;
        }
        return S_FALSE;
    }
    ULONG id = 0;
    AcquireSRWLockExclusive(&s->lock);
    s->startingRead = TRUE;
    ReleaseSRWLockExclusive(&s->lock);
    HRESULT hr = IMbnSms_SmsRead(s->sms, &filter, MBN_SMS_FORMAT_PDU, &id);
    AcquireSRWLockExclusive(&s->lock);
    s->startingRead = FALSE;
    s->readId = id;
    s->reading = SUCCEEDED(hr);
    ReleaseSRWLockExclusive(&s->lock);
    s->incoming = filter.flag != MBN_SMS_FLAG_ALL;
    s->currentIndex = filter.messageIndex;
    s->seen = s->shown = FALSE;
    return hr;
}

static void changed(SMS_SESSION *s)
{
    MBN_SMS_STATUS_INFO info = {0};
    HRESULT hr = IMbnSms_GetSmsStatus(s->sms, &info);
    if (!running(s)) return;
    if (FAILED(hr)) {
        failure(s, L"문자 상태 확인", hr);
        return;
    }
    if (info.flag & MBN_SMS_FLAG_MESSAGE_STORE_FULL)
        notify(s, L"문자 저장 공간이 가득 찼습니다.");
    // MtkMdm indicates an index but its later store status query reports
    // just full/none. Fall back to unread if the service lost the index.
    if (running(s)) {
        ULONG index = (info.flag & MBN_SMS_FLAG_NEW_MESSAGE) ? info.messageIndex : 0;
        MBN_SMS_FILTER filter = {index ? MBN_SMS_FLAG_INDEX : MBN_SMS_FLAG_NEW, index};
        hr = requestRead(s, filter);
        if (FAILED(hr)) failure(s, L"새 문자 조회", hr);
    }
}

static int showPart(SMS_SESSION *s, unsigned slot, const SMS_PART *part, BOOL incoming)
{
    const WCHAR *label = part->flash ? L"즉시 수신" : part->draft ? L"임시 저장" :
                         part->submit ? L"보낸 문자" : L"받은 문자";
    StringCchPrintfW(s->line, 64, L"%ls [%ls] ", label, part->peer);
    WCHAR *body = s->line + wcslen(s->line);
    uint32_t first = 0;
    int state = SmsPduJoinIndexed(&s->inbox[slot], part, GetTickCount64(), body, &first, &incoming);
    if (state > 0) {
        SMS_DISPLAY data = {.line = s->line, .peer = part->peer, .body = body,
            .sent = part->submit, .draft = part->draft, .alpha = part->alpha,
            .index = first, .slot = slot};
        present(s, data, !part->submit && !part->draft && incoming);
    }
    SecureZeroMemory(s->line, sizeof(s->line));
    return state;
}

static void showMessages(SMS_SESSION *s, SMS_EVENT *e)
{
    if (FAILED(e->result)) {
        failure(s, L"문자 읽기", e->result);
        return;
    }
    for (ULONG i = 0; running(s) && i < e->count; ++i) {
        int state = showPart(s, 0, &e->parts[i], e->kind == FLASH || s->incoming);
        if (state > 0 && e->kind == READ_RESULT) s->shown = TRUE;
        if (state < 0) e->skipped = TRUE;
    }
    if (e->skipped) notify(s, L"지원하지 않는 형식이거나 손상된 문자를 건너뛰었습니다.");
}

static void readResult(SMS_SESSION *s, SMS_EVENT *e)
{
    if (!s->reading || e->request != s->readId) return;
    showMessages(s, e);
    if (!running(s)) return;
    if (e->count) s->seen = TRUE;
    if (e->skipped) s->shown = TRUE;
    if (SUCCEEDED(e->result) && e->more) return;
    AcquireSRWLockExclusive(&s->lock);
    s->reading = FALSE;
    ReleaseSRWLockExclusive(&s->lock);
    if (SUCCEEDED(e->result) && !s->shown && !s->incoming)
        notify(s, s->seen ? L"분할 문자의 나머지 조각을 기다리고 있습니다." :
                            L"조회된 문자가 없습니다.");
    while (running(s) && !s->reading && (s->wantNew || s->wantAll)) {
        MBN_SMS_FILTER filter = {MBN_SMS_FLAG_ALL, MBN_MESSAGE_INDEX_NONE};
        if (s->wantNew) {
            s->wantNew = FALSE;
            filter = s->pending;
        } else s->wantAll = FALSE;
        HRESULT hr = requestRead(s, filter);
        if (FAILED(hr)) failure(s, L"문자 조회", hr);
    }
}

static void finishSend(SMS_SESSION *s, HRESULT hr)
{
    WCHAR line[128];
    if (FAILED(hr))
        StringCchPrintfW(line, ARRAYSIZE(line),
            L"SIM%u 문자 전송 중단 (%u/%u건 성공, 0x%08lX)",
            s->sendTarget.Slot + 1, s->sent, s->total, (ULONG)hr);
    else
        StringCchPrintfW(line, ARRAYSIZE(line), L"SIM%u 문자 전송 완료 (%u건)",
                         s->sendTarget.Slot + 1, s->sent);
    SecureZeroMemory(s->outgoing, sizeof(s->outgoing));
    s->sent = s->total = 0;
    present(s, (SMS_DISPLAY){.line = line, .slot = s->sendTarget.Slot, .completed = TRUE,
                              .result = hr}, FALSE);
}

static void submitMbn(SMS_SESSION *s)
{
    if (!running(s)) return;
    // MBN has no slot selector. Confirm that the old phone protocol is
    // still in force before submitting each segment on its single line.
    if (!s->sendLegacy || s->sendTarget.Slot || s->sendTarget.Generation ||
        SmsSimPoll(&s->sim) != S_FALSE) {
        SmsSimClose(&s->sim);
        finishSend(s, HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED));
        return;
    }
    if (!running(s)) return;
    SMS_SUBMIT *part = &s->outgoing[s->sent];
    s->sentAt = GetTickCount64();
    HRESULT hr = IMbnSms_SmsSendPdu(s->sms, part->hex, part->tpduBytes, &s->sendId);
    SecureZeroMemory(part, sizeof(*part));
    if (FAILED(hr)) finishSend(s, hr);
}

static void closeMbn(SMS_SESSION *s)
{
    if (s->advised) IConnectionPoint_Unadvise(s->point, s->cookie);
    if (s->point) IConnectionPoint_Release(s->point);
    if (s->sms) IMbnSms_Release(s->sms);
    if (s->manager) IMbnInterfaceManager_Release(s->manager);
    s->advised = FALSE;
    s->point = NULL;
    s->sms = NULL;
    s->manager = NULL;
}

static HRESULT startMbn(SMS_SESSION *s)
{
    if (!s->com) {
        HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
        if (FAILED(hr)) return hr;
        s->com = TRUE;
    }
    HRESULT hr = openModem(s);
    if (SUCCEEDED(hr) && running(s)) hr = subscribe(s);
    if (FAILED(hr)) closeMbn(s);
    return hr;
}

static void drainMbn(SMS_SESSION *s)
{
    AcquireSRWLockExclusive(&s->lock);
    SMS_EVENT *list = s->head;
    s->head = s->tail = NULL;
    BOOL lost = s->lost;
    s->queued = 0;
    if (lost) s->reading = FALSE;
    s->lost = FALSE;
    ReleaseSRWLockExclusive(&s->lock);
    if (lost) {
        if (s->total) finishSend(s, E_OUTOFMEMORY);
        s->wantAll = s->wantNew = FALSE;
        notify(s, L"문자 알림을 처리하지 못했습니다.");
    }
    while (list) {
        SMS_EVENT *e = list;
        list = list->next;
        if (running(s) && !lost) {
            switch (e->kind) {
            case READ_RESULT: readResult(s, e); break;
            case FLASH: showMessages(s, e); break;
            case STORE_CHANGED: changed(s); break;
            case SEND_RESULT:
                if (!s->total || s->sendId != e->request) break;
                if (FAILED(e->result) || ++s->sent == s->total) finishSend(s, e->result);
                else submitMbn(s);
                break;
            }
        }
        freeEvent(e);
    }
}

static DWORD stepSlot(SMS_SESSION *s, unsigned slot)
{
    SMS_SLOT *line = &s->sim.slots[slot];
    BOOL sending = s->total && s->sendTarget.Slot == slot;
    if (sending && (s->sendLegacy || s->sendEpoch != line->epoch ||
                    s->sendTarget.Generation != line->generation || !line->registered)) {
        // A pending read can share this slot with a queued send. Only
        // invalidate the in-flight send here. Never retarget its next part.
        if (line->op.action == SIM_SMS_SEND) line->op = (SMS_TRANSFER){0};
        finishSend(s, HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED));
        sending = FALSE;
    }
    if (!line->ready || !running(s)) return 1200;
    SMS_RESULT r;
    HRESULT hr = SmsSimStep(&s->sim, slot, sending ? &s->sendTarget : NULL,
                            sending ? &s->outgoing[s->sent] : NULL, &r);
    if (r.action == SIM_SMS_SEND) {
        // WAITING is a ticket, not permission to issue the segment twice.
        SecureZeroMemory(&s->outgoing[s->sent], sizeof(SMS_SUBMIT));
        if (FAILED(hr) || (hr == S_OK && ++s->sent == s->total)) finishSend(s, hr);
    } else if (FAILED(hr)) {
        failureOn(s, slot, L"문자 조회", hr);
    } else if (hr == S_OK) {
        if (r.empty && r.action == SIM_SMS_ALL)
            notifySlot(s, slot, slot ? L"SIM2에 저장된 문자가 없습니다." :
                                       L"SIM1에 저장된 문자가 없습니다.", S_OK);
        if (r.part.total && showPart(s, slot, &r.part, r.incoming) < 0)
            r.skipped = TRUE;
        if (r.skipped) notifySlot(s, slot, L"손상되었거나 지원하지 않는 문자를 건너뛰었습니다.",
                                  HRESULT_FROM_WIN32(ERROR_INVALID_DATA));
    }
    SecureZeroMemory(&r, sizeof(r));
    if (line->op.action) return line->op.count ? 0 : 100;
    if (line->index || line->unread || line->all || (s->total && s->sendTarget.Slot == slot)) return 0;
    return 1200;
}

// Take commands before polling. A send is pinned to the slot epoch observed
// by the GUI and is revalidated against fresh status before every segment.
static DWORD workerTick(SMS_SESSION *s)
{
    AcquireSRWLockExclusive(&s->lock);
    if (s->stopped) {
        ReleaseSRWLockExclusive(&s->lock);
        return 0;
    }
    BOOL refresh = s->refresh;
    s->refresh = FALSE;
    BOOL launching = s->launch != 0;
    if (launching) {
        s->total = s->launch;
        s->launch = 0;
    }
    ReleaseSRWLockExclusive(&s->lock);

    if (!s->legacy) {
        HRESULT hr = SmsSimPoll(&s->sim);
        BOOL legacy = hr == S_FALSE;
        if (legacy && running(s)) hr = startMbn(s);
        uint32_t mask = 0;
        for (unsigned i = 0; i < SIM_COUNT; ++i) {
            const SMS_SLOT *line = &s->sim.slots[i];
            if (s->epoch[i] != line->epoch)
                SecureZeroMemory(&s->inbox[i], sizeof(s->inbox[i]));
            if (line->registered) mask |= 1u << i;
        }
        AcquireSRWLockExclusive(&s->lock);
        for (unsigned i = 0; i < SIM_COUNT; ++i) {
            s->epoch[i] = s->sim.slots[i].epoch;
            s->generation[i] = s->sim.slots[i].generation;
        }
        s->legacy = legacy && SUCCEEDED(hr);
        s->readyMask = s->legacy ? 1 : mask;
        ReleaseSRWLockExclusive(&s->lock);
        if (FAILED(hr)) {
            if (s->total) finishSend(s, hr);
            if (s->lastError != hr || refresh) failure(s, L"문자 연결", hr);
            s->lastError = hr;
            return 3500;
        }
        s->lastError = S_OK;
    }
    if (s->legacy) {
        if (launching) submitMbn(s);
        if (refresh && running(s)) {
            MBN_SMS_FILTER filter = {MBN_SMS_FLAG_ALL, MBN_MESSAGE_INDEX_NONE};
            HRESULT hr = requestRead(s, filter);
            if (FAILED(hr)) failure(s, L"문자 조회", hr);
        }
        drainMbn(s);
        if (s->total && GetTickCount64() - s->sentAt > 120000)
            finishSend(s, HRESULT_FROM_WIN32(ERROR_TIMEOUT));
        return s->total ? 1000 : INFINITE;
    }
    DWORD delay = 1200;
    BOOL any = FALSE;
    for (unsigned i = 0; i < SIM_COUNT; ++i) {
        SMS_SLOT *line = &s->sim.slots[i];
        if (refresh && line->ready) line->all = TRUE;
        any |= line->ready;
        DWORD next = stepSlot(s, i);
        if (next < delay) delay = next;
    }
    if (refresh && !any) notify(s, L"문자를 조회할 수 있는 SIM이 없습니다.");
    return delay;
}

static void finishWorker(SMS_SESSION *s)
{
    AcquireSRWLockExclusive(&s->lock);
    BOOL normalStop = s->stopped;
    s->stopped = TRUE;
    s->readyMask = 0;
    if (!normalStop && s->bridge && s->sending && (s->launch || s->total)) {
        s->lostCompletion = TRUE;
        PostMessageW(s->bridge, SMS_WAKE, 0, 0);
    }
    ReleaseSRWLockExclusive(&s->lock);
    closeMbn(s);
    drainMbn(s);
    if (s->com) CoUninitialize();
    SmsSimClose(&s->sim);
    // On an unexpected wait failure the GUI may still be encoding a
    // message. The final reference release clears the entire allocation.
    if (normalStop) SecureZeroMemory(s->outgoing, sizeof(s->outgoing));
    SecureZeroMemory(s->inbox, sizeof(s->inbox));
    release(&s->sink);
}

static DWORD WINAPI monitor(void *context)
{
    SMS_SESSION *s = context;
    while (running(s)) {
        DWORD delay = workerTick(s);
        AcquireSRWLockExclusive(&s->lock);
        if (s->bridge && s->wakeMissed) {
            // Retry only the pointer-free UI wake if the GUI queue was full.
            s->wakeMissed = !PostMessageW(s->bridge, SMS_WAKE, 0, 0);
            if (s->wakeMissed && delay > 100) delay = 100;
        }
        ReleaseSRWLockExclusive(&s->lock);
        if (WaitForSingleObject(s->wake, delay) == WAIT_FAILED) break;
    }
    finishWorker(s);
    return 0;
}

// This is the only path that calls the dialog. The private window receives
// pointer-free wakes. Dropping a session or replacing a SIM invalidates queued
// content. A completion always releases the GUI's pending-send state.
static LRESULT CALLBACK dispatch(HWND hwnd, UINT message, WPARAM w, LPARAM l)
{
    if (message != SMS_WAKE) return DefWindowProcW(hwnd, message, w, l);
    SMS_SESSION *s = active;
    if (!s || s->bridge != hwnd || s->dispatching) return 0;
    retain(&s->sink);
    s->dispatching = TRUE;
    AcquireSRWLockExclusive(&s->lock);
    SMS_NOTE *list = s->notes;
    s->notes = s->last = NULL;
    s->noteCount = 0;
    s->wakeMissed = FALSE;
    BOOL lost = s->lostCompletion;
    s->lostCompletion = FALSE;
    ReleaseSRWLockExclusive(&s->lock);
    while (list) {
        SMS_NOTE *note = list;
        list = list->next;
        AcquireSRWLockExclusive(&s->lock);
        BOOL current = s->epoch[note->data.slot] == note->epoch;
        if (note->data.completed) s->sending = FALSE;
        ReleaseSRWLockExclusive(&s->lock);
        if (active == s && (current || note->data.completed)) {
            display = note->data;
            SendMessageW(s->window, s->message, note->incoming ? 1 : 0, (LPARAM)display.line);
            display = (SMS_DISPLAY){0};
        }
        freeNote(note);
    }
    if (active == s && lost) {
        AcquireSRWLockExclusive(&s->lock);
        s->sending = FALSE;
        ReleaseSRWLockExclusive(&s->lock);
        display = (SMS_DISPLAY){.line = L"전송 결과를 확인할 수 없습니다.", .slot = s->sendTarget.Slot,
                                .completed = TRUE, .result = E_OUTOFMEMORY};
        SendMessageW(s->window, s->message, 0, (LPARAM)display.line);
        display = (SMS_DISPLAY){0};
    }
    s->dispatching = FALSE;
    AcquireSRWLockExclusive(&s->lock);
    if (s->bridge && (s->notes || s->lostCompletion)) {
        s->wakeMissed = !PostMessageW(s->bridge, SMS_WAKE, 0, 0);
        if (s->wakeMissed) SetEvent(s->wake);
    }
    ReleaseSRWLockExclusive(&s->lock);
    release(&s->sink);
    return 0;
}

HRESULT SmsStart(HWND window, UINT message)
{
    if (!window || !message || GetWindowThreadProcessId(window, NULL) != GetCurrentThreadId())
        return E_INVALIDARG;
    if (active) return HRESULT_FROM_WIN32(ERROR_ALREADY_INITIALIZED);
    SMS_SESSION *s = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*s));
    if (!s) return E_OUTOFMEMORY;
    s->sink.lpVtbl = &events;
    s->refs = 1;
    InitializeSRWLock(&s->lock);
    s->window = window;
    s->message = message;
    s->thread = GetCurrentThreadId();
    s->reference = (uint8_t)GetTickCount64();

    WNDCLASSW wc = {0};
    wc.lpfnWndProc = dispatch;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = bridgeClass;
    if (!RegisterClassW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) goto fail;
    s->bridge = CreateWindowExW(0, bridgeClass, NULL, 0, 0, 0, 0, 0,
                                HWND_MESSAGE, NULL, wc.hInstance, NULL);
    if (!s->bridge) goto fail;
    s->wake = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!s->wake) goto fail;
    retain(&s->sink);
    s->worker = CreateThread(NULL, 0, monitor, s, 0, NULL);
    if (!s->worker) {
        release(&s->sink);
        goto fail;
    }
    active = s;
    return S_OK;
fail: {
        DWORD error = GetLastError();
        if (s->bridge) DestroyWindow(s->bridge);
        release(&s->sink);
        return error ? HRESULT_FROM_WIN32(error) : E_FAIL;
    }
}

void SmsStop(void)
{
    SMS_SESSION *s = active;
    if (!s || GetCurrentThreadId() != s->thread) return;
    active = NULL;
    AcquireSRWLockExclusive(&s->lock);
    s->stopped = TRUE;
    HWND bridge = s->bridge;
    s->bridge = NULL;
    SMS_NOTE *list = s->notes;
    s->notes = s->last = NULL;
    SetEvent(s->wake);
    ReleaseSRWLockExclusive(&s->lock);
    CancelSynchronousIo(s->worker);
    CloseHandle(s->worker);
    DestroyWindow(bridge);
    while (list) {
        SMS_NOTE *next = list->next;
        freeNote(list);
        list = next;
    }
    // The worker releases its own reference when outstanding I/O unwinds.
    release(&s->sink);
}

HRESULT SmsRefresh(void)
{
    SMS_SESSION *s = active;
    if (!s) return CO_E_NOTINITIALIZED;
    if (GetCurrentThreadId() != s->thread) return RPC_E_WRONG_THREAD;
    AcquireSRWLockExclusive(&s->lock);
    if (s->stopped) {
        ReleaseSRWLockExclusive(&s->lock);
        return E_ABORT;
    }
    HRESULT hr = s->refresh || s->reading ? S_FALSE : S_OK;
    s->refresh = TRUE;
    SetEvent(s->wake);
    ReleaseSRWLockExclusive(&s->lock);
    return hr;
}

static HRESULT queueText(unsigned slot, BOOL checked, BOOL legacy, ULONG generation,
                         const WCHAR *number, const WCHAR *text)
{
    SMS_SESSION *s = active;
    if (slot >= SIM_COUNT) return E_INVALIDARG;
    if (!s) return CO_E_NOTINITIALIZED;
    if (GetCurrentThreadId() != s->thread) return RPC_E_WRONG_THREAD;
    AcquireSRWLockExclusive(&s->lock);
    HRESULT hr = S_OK;
    if (s->sending) hr = HRESULT_FROM_WIN32(ERROR_BUSY);
    else if (slot && s->legacy) hr = HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
    else if (!(s->readyMask & (1u << slot))) hr = HRESULT_FROM_WIN32(ERROR_NOT_READY);
    else if (checked && (s->legacy != legacy || s->generation[slot] != generation))
        hr = HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED);
    if (!checked) {
        legacy = s->legacy;
        generation = s->generation[slot];
    }
    uint32_t epoch = s->epoch[slot];
    ReleaseSRWLockExclusive(&s->lock);
    if (FAILED(hr)) return hr;
    // Only this STA produces sends. No worker accesses the payload until
    // launch is published. Never hold the shared lock while encoding.
    unsigned count = SmsPduEncode(number, text, ++s->reference, s->outgoing);
    if (!count) return E_INVALIDARG;
    AcquireSRWLockExclusive(&s->lock);
    if (epoch != s->epoch[slot] || legacy != s->legacy || generation != s->generation[slot] ||
        !(s->readyMask & (1u << slot))) {
        hr = HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED);
    } else {
        s->sending = TRUE;
        s->sendTarget = (SIM_TARGET){slot, generation};
        s->sendLegacy = legacy;
        s->sendEpoch = epoch;
        s->launch = count;
        SetEvent(s->wake);
    }
    ReleaseSRWLockExclusive(&s->lock);
    if (FAILED(hr)) SecureZeroMemory(s->outgoing, sizeof(s->outgoing));
    return hr;
}

HRESULT SmsSendChecked(unsigned slot, BOOL legacy, ULONG generation,
                       const WCHAR *number, const WCHAR *text)
{
    return queueText(slot, TRUE, legacy, generation, number, text);
}

HRESULT SmsSendOn(unsigned slot, const WCHAR *number, const WCHAR *text)
{
    return queueText(slot, FALSE, FALSE, 0, number, text);
}

HRESULT SmsSend(const WCHAR *number, const WCHAR *text)
{
    return SmsSendOn(0, number, text);
}
