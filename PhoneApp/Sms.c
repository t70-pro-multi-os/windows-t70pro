// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef COBJMACROS
#define COBJMACROS
#endif
#include "Sms.h"
#include "SmsPdu.h"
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

typedef struct {
    IMbnSmsEvents sink;
    LONG refs;
    WCHAR adapter[40]; // NetCfgInstanceId of the embedded adapter, immutable after Advise.

    // Only this queue crosses apartments. No COM or UI calls while holding
    // the lock except a nonblocking, pointer-free wakeup to the private HWND.
    SRWLOCK lock;
    HWND bridge;
    SMS_EVENT *head, *tail;
    unsigned queued;
    BOOL lost, stopped, startingRead, reading;
    ULONG readId;

    // Everything below runs on the application's STA.
    HWND window;
    UINT message;
    DWORD thread;
    IMbnInterfaceManager *manager;
    IMbnSms *sms;
    IConnectionPoint *point;
    DWORD cookie;
    BOOL advised, busy;
    BOOL wantAll, wantNew, seen, shown, incoming;
    ULONG currentIndex;
    MBN_SMS_FILTER pending;
    ULONG sendId;
    unsigned sent, total;
    uint8_t reference;
    SMS_INBOX inbox;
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
        PostMessageW(s->bridge, SMS_WAKE, 0, 0);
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

static void sendLine(SMS_SESSION *s, const WCHAR *line, BOOL incoming)
{
    if (active == s && GetCurrentThreadId() == s->thread) {
        display.line = line;
        SendMessageW(s->window, s->message, incoming ? 1 : 0, (LPARAM)line);
    }
    display = (SMS_DISPLAY){0};
}

static void notify(SMS_SESSION *s, const WCHAR *line)
{
    sendLine(s, line, FALSE);
}

static void failure(SMS_SESSION *s, const WCHAR *operation, HRESULT hr)
{
    WCHAR text[112];
    StringCchPrintfW(text, ARRAYSIZE(text), L"%ls 실패 (0x%08lX)", operation, (ULONG)hr);
    notify(s, text);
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
    if (active != s) return;
    if (FAILED(hr)) {
        failure(s, L"문자 상태 확인", hr);
        return;
    }
    if (info.flag & MBN_SMS_FLAG_MESSAGE_STORE_FULL)
        notify(s, L"문자 저장 공간이 가득 찼습니다.");
    // MtkMdm indicates an index but its later store status query reports
    // just full/none. Fall back to unread if the service lost the index.
    if (active == s) {
        ULONG index = (info.flag & MBN_SMS_FLAG_NEW_MESSAGE) ? info.messageIndex : 0;
        MBN_SMS_FILTER filter = {index ? MBN_SMS_FLAG_INDEX : MBN_SMS_FLAG_NEW, index};
        hr = requestRead(s, filter);
        if (FAILED(hr)) failure(s, L"새 문자 조회", hr);
    }
}

static void showMessages(SMS_SESSION *s, SMS_EVENT *e)
{
    if (FAILED(e->result)) {
        failure(s, L"문자 읽기", e->result);
        return;
    }
    for (ULONG i = 0; active == s && i < e->count; ++i) {
        const SMS_PART *part = &e->parts[i];
        const WCHAR *label = e->kind == FLASH ? L"즉시 수신" : part->draft ? L"임시 저장" :
                             part->submit ? L"보낸 문자" : L"받은 문자";
        StringCchPrintfW(s->line, 64, L"%ls [%ls] ", label, part->peer);
        WCHAR *body = s->line + wcslen(s->line);
        int state = SmsPduJoin(&s->inbox, part, GetTickCount64(), body);
        if (state > 0) {
            if (e->kind == READ_RESULT) s->shown = TRUE;
            display = (SMS_DISPLAY){.peer = part->peer, .body = body,
                .sent = part->submit, .draft = part->draft, .alpha = part->alpha, .index = part->index};
            sendLine(s, s->line, !part->submit && !part->draft &&
                     (e->kind == FLASH || s->incoming));
        }
        if (state < 0) e->skipped = TRUE;
        SecureZeroMemory(s->line, sizeof(s->line));
    }
    if (e->skipped) notify(s, L"지원하지 않는 형식이거나 손상된 문자를 건너뛰었습니다.");
}

static void readResult(SMS_SESSION *s, SMS_EVENT *e)
{
    if (!s->reading || e->request != s->readId) return;
    showMessages(s, e);
    if (active != s) return;
    if (e->count) s->seen = TRUE;
    if (e->skipped) s->shown = TRUE;
    if (SUCCEEDED(e->result) && e->more) return;
    AcquireSRWLockExclusive(&s->lock);
    s->reading = FALSE;
    ReleaseSRWLockExclusive(&s->lock);
    if (SUCCEEDED(e->result) && !s->shown && !s->incoming)
        notify(s, s->seen ? L"분할 문자의 나머지 조각을 기다리고 있습니다." :
                            L"조회된 문자가 없습니다.");
    while (active == s && !s->reading && (s->wantNew || s->wantAll)) {
        MBN_SMS_FILTER filter = {MBN_SMS_FLAG_ALL, MBN_MESSAGE_INDEX_NONE};
        if (s->wantNew) {
            s->wantNew = FALSE;
            filter = s->pending;
        } else s->wantAll = FALSE;
        HRESULT hr = requestRead(s, filter);
        if (FAILED(hr)) failure(s, L"문자 조회", hr);
    }
}

static HRESULT submitNext(SMS_SESSION *s)
{
    SMS_SUBMIT *part = &s->outgoing[s->sent];
    HRESULT hr = IMbnSms_SmsSendPdu(s->sms, part->hex, part->tpduBytes, &s->sendId);
    SecureZeroMemory(part, sizeof(*part));
    return hr;
}

static void clearSend(SMS_SESSION *s)
{
    SecureZeroMemory(s->outgoing, sizeof(s->outgoing));
    s->sent = s->total = 0;
}

static void sendResult(SMS_SESSION *s, const SMS_EVENT *e)
{
    if (!s->total || s->sendId != e->request) return;
    HRESULT hr = e->result;
    if (SUCCEEDED(hr) && ++s->sent < s->total) {
        hr = submitNext(s);
        if (SUCCEEDED(hr)) return;
    }
    WCHAR line[128];
    if (FAILED(hr))
        StringCchPrintfW(line, ARRAYSIZE(line),
            L"문자 전송 중단 (%u/%u건 성공, 0x%08lX)", s->sent, s->total, (ULONG)hr);
    else
        StringCchPrintfW(line, ARRAYSIZE(line), L"문자 전송 완료 (%u건)", s->sent);
    clearSend(s);
    display = (SMS_DISPLAY){.completed = TRUE, .result = hr};
    notify(s, line);
}

// All callers run on the GUI thread. COM can pump messages inside any call,
// including Advise. Delay destruction until the outermost operation returns.
static void closeSession(SMS_SESSION *s)
{
    AcquireSRWLockExclusive(&s->lock);
    HWND bridge = s->bridge;
    s->bridge = NULL;
    SMS_EVENT *pending = s->head;
    s->head = s->tail = NULL;
    ReleaseSRWLockExclusive(&s->lock);
    if (bridge) DestroyWindow(bridge);
    while (pending) {
        SMS_EVENT *next = pending->next;
        freeEvent(pending);
        pending = next;
    }
    clearSend(s);
    SecureZeroMemory(&s->inbox, sizeof(s->inbox));
    if (s->advised) IConnectionPoint_Unadvise(s->point, s->cookie);
    if (s->point) IConnectionPoint_Release(s->point);
    if (s->sms) IMbnSms_Release(s->sms);
    if (s->manager) IMbnInterfaceManager_Release(s->manager);
    release(&s->sink);
}

static void leave(SMS_SESSION *s)
{
    if (active != s) {
        closeSession(s);
        return;
    }
    s->busy = FALSE;
    // Recover a wake consumed by a nested STA message pump.
    AcquireSRWLockExclusive(&s->lock);
    if (s->head || s->lost) PostMessageW(s->bridge, SMS_WAKE, 0, 0);
    ReleaseSRWLockExclusive(&s->lock);
}

static LRESULT CALLBACK dispatch(HWND hwnd, UINT message, WPARAM w, LPARAM l)
{
    if (message != SMS_WAKE) return DefWindowProcW(hwnd, message, w, l);
    SMS_SESSION *s = active;
    if (!s || s->bridge != hwnd || s->busy) return 0;
    s->busy = TRUE;
    AcquireSRWLockExclusive(&s->lock);
    SMS_EVENT *list = s->head;
    s->head = s->tail = NULL;
    BOOL lost = s->lost;
    s->queued = 0;
    if (lost) s->reading = FALSE;
    s->lost = FALSE;
    ReleaseSRWLockExclusive(&s->lock);
    if (lost) {
        clearSend(s);
        s->wantAll = s->wantNew = FALSE;
        notify(s, L"문자 알림을 처리하지 못했습니다. 전송 결과를 확인할 수 없습니다.");
    }
    while (list) {
        SMS_EVENT *e = list;
        list = list->next;
        if (active == s && !lost) {
            switch (e->kind) {
            case READ_RESULT: readResult(s, e); break;
            case FLASH: showMessages(s, e); break;
            case STORE_CHANGED: changed(s); break;
            case SEND_RESULT: sendResult(s, e); break;
            }
        }
        freeEvent(e);
    }
    leave(s);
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
    s->busy = TRUE;
    active = s;

    WNDCLASSW wc = {0};
    wc.lpfnWndProc = dispatch;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = bridgeClass;
    HRESULT hr = S_OK;
    if (!RegisterClassW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
        hr = HRESULT_FROM_WIN32(GetLastError());
    if (SUCCEEDED(hr)) {
        s->bridge = CreateWindowExW(0, bridgeClass, NULL, 0, 0, 0, 0, 0,
                                    HWND_MESSAGE, NULL, wc.hInstance, NULL);
        if (!s->bridge) {
            DWORD error = GetLastError();
            hr = error ? HRESULT_FROM_WIN32(error) : E_FAIL;
        }
    }
    if (SUCCEEDED(hr)) hr = openModem(s);
    if (SUCCEEDED(hr) && active == s) hr = subscribe(s);
    if (active != s) hr = E_ABORT;
    else if (FAILED(hr)) active = NULL;
    leave(s);
    return hr;
}

void SmsStop(void)
{
    SMS_SESSION *s = active;
    if (!s || GetCurrentThreadId() != s->thread) return;
    active = NULL;
    AcquireSRWLockExclusive(&s->lock);
    s->stopped = TRUE;
    ReleaseSRWLockExclusive(&s->lock);
    if (!s->busy) closeSession(s);
}

HRESULT SmsRefresh(void)
{
    SMS_SESSION *s = active;
    if (!s) return CO_E_NOTINITIALIZED;
    if (GetCurrentThreadId() != s->thread) return RPC_E_WRONG_THREAD;
    if (s->busy) return HRESULT_FROM_WIN32(ERROR_BUSY);
    s->busy = TRUE;
    MBN_SMS_FILTER filter = {MBN_SMS_FLAG_ALL, MBN_MESSAGE_INDEX_NONE};
    HRESULT hr = requestRead(s, filter);
    leave(s);
    return hr;
}

HRESULT SmsSend(const WCHAR *number, const WCHAR *text)
{
    SMS_SESSION *s = active;
    if (!s) return CO_E_NOTINITIALIZED;
    if (GetCurrentThreadId() != s->thread) return RPC_E_WRONG_THREAD;
    if (s->busy || s->total) return HRESULT_FROM_WIN32(ERROR_BUSY);
    s->total = SmsPduEncode(number, text, ++s->reference, s->outgoing);
    if (!s->total) return E_INVALIDARG;
    s->busy = TRUE;
    HRESULT hr = submitNext(s);
    if (FAILED(hr)) clearSend(s);
    leave(s);
    return hr;
}
