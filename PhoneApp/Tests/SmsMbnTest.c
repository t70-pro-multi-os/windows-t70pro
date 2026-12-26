// SPDX-License-Identifier: BSD-2-Clause-Patent
// ARM64-only offline test. The SDK provides the real vtable layout. Redirect
// calls before including the production TU, then trap all PE imports in Unicorn.
#define COBJMACROS
#include "../Sms.h"
#include "../SmsPdu.h"
#include <devguid.h>
#include <setupapi.h>
#include <ocidl.h>
#include <mbnapi.h>
#include <strsafe.h>

#define GUI ((HWND)1)
#define BRIDGE ((HWND)2)
#define CHECK(x) do { if (!(x)) return __LINE__; } while (0)
#define VERIFY(x) do { if (!(x) && !failed) failed = __LINE__; } while (0)

static int failed, live, locked, posts, notices, arrivals, reads, sends, stops, accessed;
static BOOL stopOnLine, deny, rejectSend, noIndex;
static DWORD thread = 1, modems = 1;
static MBN_SMS_FILTER lastRead;
static ULONG readNumber, sendNumber;
static WNDPROC proc;
static IMbnSmsEvents *subscription;
static IMbnSms sms, foreign;
static IMbnInterface iface, other;
static IMbnInterfaceManager manager;
static IConnectionPointContainer container;
static IConnectionPoint point;
static IMbnSmsReadMsgPdu msg;
static SMS_PART submitted;
static unsigned char arena[3000000];
static size_t next;
static WCHAR pdu[370], line[512];
static const WCHAR *payload = L"0000039121F300086212100000000006D55C000AAE00";

static void *allocate(size_t bytes)
{
    if (next + bytes > sizeof(arena)) return NULL;
    void *p = arena + next;
    next += (bytes + 15) & ~(size_t)15;
    ++live;
    return p;
}

static void copy(WCHAR *dst, const WCHAR *src)
{
    while ((*dst++ = *src++) != 0) {}
}

static BOOL enumDevice(DWORD i)
{
    return i < modems;
}

static BOOL property(DWORD key, DWORD *type, BYTE *dest)
{
    *type = key == SPDRP_SERVICE ? REG_SZ : REG_MULTI_SZ;
    copy((WCHAR *)dest, key == SPDRP_SERVICE ? L"MtkMdm" : L"ACPI\\HANA67B8");
    return TRUE;
}

static LSTATUS adapter(WCHAR *dest, DWORD *size)
{
    VERIFY(*size >= 8);
    copy(dest, L"SIM");
    return ERROR_SUCCESS;
}

static HRESULT make(REFIID iid, void **out)
{
    VERIFY(IsEqualIID(iid, &IID_IMbnInterfaceManager));
    *out = &manager;
    return S_OK;
}

static void post(HWND window, UINT message, WPARAM w, LPARAM l)
{
    VERIFY(window == BRIDGE && message == WM_APP + 1 && !w && !l);
    ++posts;
}

static void ui(HWND window, UINT message, WPARAM w, LPARAM l)
{
    VERIFY(thread == 1 && window == GUI && message == WM_APP + 4 && !locked && l && w <= 1);
    const SMS_DISPLAY *d = SmsDisplay(l);
    VERIFY(d && d->line == (PCWSTR)l && !SmsDisplay(0));
    if (!notices) {
        VERIFY(d && d->index == 17 && d->peer && d->body && !d->sent && !d->draft);
        VERIFY(!wcscmp(d->peer, L"+123") && !wcscmp(d->body, L"한 글"));
    }
    ++notices;
    if (w == 1) ++arrivals;
    if (wcslen((WCHAR *)l) < ARRAYSIZE(line)) copy(line, (WCHAR *)l);
    if (stopOnLine) SmsStop();
}

static HRESULT element(LONG index, IUnknown **out)
{
    VERIFY(index == 7);
    *out = (IUnknown *)&msg;
    return S_OK;
}

// No host APIs are needed to exercise the event loop or allocate fixtures.
#define HeapAlloc(h,f,n) allocate(n)
#define HeapFree(h,f,p) ((void)(p), --live)
#define SetupDiGetClassDevsW(a,b,c,d) ((HDEVINFO)1)
#define SetupDiEnumDeviceInfo(h,i,d) enumDevice(i)
#define SetupDiGetDeviceRegistryPropertyW(h,d,k,t,b,n,r) ((void)(h),(void)(d),property(k,t,b))
#define SetupDiOpenDevRegKey(a,b,c,d,e,f) ((HKEY)1)
#define RegGetValueW(a,b,c,d,e,v,z) adapter(v,z)
#define RegCloseKey(k) ((void)(k))
#define SetupDiDestroyDeviceInfoList(h) ((void)(h))
#define lstrcmpiW(a,b) wcscmp(a,b)
#define CoCreateInstance(clsid,outer,ctx,iid,o) make(iid,o)
#define SysFreeString(bstr) ((void)(bstr))
#define SysStringLen(bstr) ((UINT)wcslen(bstr))
#define SysStringByteLen(bstr) ((UINT)(sizeof(WCHAR) * wcslen(bstr)))
#define SafeArrayGetDim(a) ((UINT)1)
#define SafeArrayGetElemsize(a) sizeof(IUnknown *)
#define SafeArrayGetLBound(a,d,i) (*(i)=7,S_OK)
#define SafeArrayGetUBound(a,d,i) (*(i)=7,S_OK)
#define SafeArrayGetElement(a,i,e) element(*(i),e)
#define GetLastError() ERROR_NO_MORE_ITEMS
#define GetCurrentThreadId() thread
#define GetWindowThreadProcessId(w,p) 1u
#define GetTickCount64() 987654ull
#define RegisterClassW(c) (proc = (c)->lpfnWndProc, 1)
#define CreateWindowExW(...) ((void)bridgeClass,BRIDGE)
#define DestroyWindow(w) ((void)(w))
#define GetModuleHandleW(m) ((HINSTANCE)1)
#define PostMessageW(w,m,a,b) post(w,m,a,b)
#define SendMessageW(w,m,a,b) ui(w,m,a,b)
#define DefWindowProcW(h,m,w,l) ((void)(w),(void)(l),0)
#undef InitializeSRWLock
#undef AcquireSRWLockExclusive
#undef ReleaseSRWLockExclusive
#define InitializeSRWLock(l) ((void)(l))
#define AcquireSRWLockExclusive(l) VERIFY(++locked == 1)
#define ReleaseSRWLockExclusive(l) VERIFY(--locked == 0)

#include "../Sms.c"

#define RELEASE_STUB(type) static ULONG STDMETHODCALLTYPE drop##type(type *p) { (void)p; return 1; }
RELEASE_STUB(IMbnInterface)
RELEASE_STUB(IMbnInterfaceManager)
RELEASE_STUB(IMbnSms)
RELEASE_STUB(IMbnSmsReadMsgPdu)
RELEASE_STUB(IConnectionPoint)
RELEASE_STUB(IConnectionPointContainer)

static HRESULT STDMETHODCALLTYPE getInterface(IMbnInterfaceManager *p, LPCWSTR id, IMbnInterface **out)
{
    VERIFY(p == &manager && !wcscmp(id, L"SIM"));
    *out = &iface;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE managerQuery(IMbnInterfaceManager *p, REFIID iid, void **out)
{
    VERIFY(p == &manager && IsEqualIID(iid, &IID_IConnectionPointContainer));
    *out = &container;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE findPoint(IConnectionPointContainer *p, REFIID iid, IConnectionPoint **out)
{
    VERIFY(p == &container && IsEqualIID(iid, &IID_IMbnSmsEvents));
    *out = &point;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE advise(IConnectionPoint *p, IUnknown *unknown, DWORD *cookie)
{
    VERIFY(p == &point && !subscription);
    *cookie = 9;
    return IUnknown_QueryInterface(unknown, &IID_IMbnSmsEvents, (void **)&subscription);
}

static HRESULT STDMETHODCALLTYPE unadvise(IConnectionPoint *p, DWORD cookie)
{
    VERIFY(p == &point && subscription && cookie == 9);
    IMbnSmsEvents_Release(subscription);
    subscription = NULL;
    ++stops;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE caps(IMbnInterface *p, MBN_INTERFACE_CAPS *out)
{
    VERIFY(p == &iface);
    out->cellularClass = MBN_CELLULAR_CLASS_GSM;
    out->smsCaps = MBN_SMS_CAPS_PDU_RECEIVE | (deny ? 0 : MBN_SMS_CAPS_PDU_SEND);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE ifaceQuery(IMbnInterface *p, REFIID iid, void **out)
{
    VERIFY(p == &iface && IsEqualIID(iid, &IID_IMbnSms));
    *out = &sms;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE interfaceId(IMbnInterface *p, BSTR *out)
{
    *out = p == &iface ? L"SIM" : L"OTHER";
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE sourceQuery(IMbnSms *p, REFIID iid, void **out)
{
    VERIFY(IsEqualIID(iid, &IID_IMbnInterface));
    *out = p == &sms ? &iface : &other;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE status(IMbnSms *p, MBN_SMS_STATUS_INFO *info)
{
    VERIFY(p == &sms && thread == 1);
    info->flag = noIndex ? MBN_SMS_FLAG_NONE : MBN_SMS_FLAG_NEW_MESSAGE;
    info->messageIndex = noIndex ? 0 : 17;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE readSms(IMbnSms *p, MBN_SMS_FILTER *f, MBN_SMS_FORMAT format, ULONG *id)
{
    VERIFY(thread == 1 && p == &sms && format == MBN_SMS_FORMAT_PDU);
    lastRead = *f;
    *id = readNumber = (ULONG)(100 + ++reads);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE sendSms(IMbnSms *p, LPCWSTR data, BYTE bytes, ULONG *id)
{
    VERIFY(thread == 1 && p == &sms && !locked);
    VERIFY(wcslen(data) == 2u * (bytes + 1u));
    VERIFY(SmsPduDecode(data, wcslen(data), &submitted) && submitted.submit);
    *id = sendNumber = (ULONG)(200 + ++sends);
    return rejectSend ? E_FAIL : S_OK;
}

static HRESULT STDMETHODCALLTYPE messageQuery(IMbnSmsReadMsgPdu *p, REFIID iid, void **out)
{
    VERIFY(p == &msg && IsEqualIID(iid, &IID_IMbnSmsReadMsgPdu));
    *out = &msg;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE messageIndex(IMbnSmsReadMsgPdu *p, ULONG *out)
{
    VERIFY(p == &msg);
    *out = 17;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE messageStatus(IMbnSmsReadMsgPdu *p, MBN_MSG_STATUS *out)
{
    VERIFY(p == &msg);
    *out = MBN_MSG_STATUS_OLD;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE data(IMbnSmsReadMsgPdu *p, BSTR *out)
{
    VERIFY(p == &msg);
    ++accessed;
    copy(pdu, payload);
    *out = pdu;
    return S_OK;
}

static IMbnInterfaceManagerVtbl mgrOps = {
    .QueryInterface = managerQuery, .Release = dropIMbnInterfaceManager, .GetInterface = getInterface
};
static IMbnInterfaceVtbl ifaceOps = {
    .QueryInterface = ifaceQuery, .Release = dropIMbnInterface,
    .get_InterfaceID = interfaceId, .GetInterfaceCapability = caps
};
static IConnectionPointContainerVtbl containerOps = {
    .Release = dropIConnectionPointContainer, .FindConnectionPoint = findPoint
};
static IConnectionPointVtbl pointOps = {
    .Release = dropIConnectionPoint, .Advise = advise, .Unadvise = unadvise
};
static IMbnSmsVtbl smsOps = {
    .QueryInterface = sourceQuery, .Release = dropIMbnSms, .SmsRead = readSms,
    .SmsSendPdu = sendSms, .GetSmsStatus = status
};
static IMbnSmsReadMsgPduVtbl msgOps = {
    .QueryInterface = messageQuery, .Release = dropIMbnSmsReadMsgPdu,
    .get_Status = messageStatus, .get_Index = messageIndex, .get_PduData = data
};

static void pump(void)
{
    thread = 1;
    if (posts) {
        posts = 0;
        proc(BRIDGE, SMS_WAKE, 0, 0);
    }
}

static void page(IMbnSms *source, ULONG request, VARIANT_BOOL more)
{
    thread = 2;
    IMbnSmsEvents_OnSmsReadComplete(subscription, source, MBN_SMS_FORMAT_PDU, (SAFEARRAY *)1,
                                     more, request, S_OK);
}

static void complete(ULONG request, HRESULT hr)
{
    thread = 2;
    IMbnSmsEvents_OnSmsSendComplete(subscription, &sms, request, hr);
    pump();
}

int TestMain(void)
{
    manager.lpVtbl = &mgrOps;
    iface.lpVtbl = other.lpVtbl = &ifaceOps;
    point.lpVtbl = &pointOps;
    container.lpVtbl = &containerOps;
    sms.lpVtbl = foreign.lpVtbl = &smsOps;
    msg.lpVtbl = &msgOps;

    CHECK(FAILED(SmsRefresh()) && FAILED(SmsSend(L"1", L"A")));
    CHECK(SmsStart(NULL, WM_APP + 4) == E_INVALIDARG);
    modems = 0;
    CHECK(FAILED(SmsStart(GUI, WM_APP + 4)) && !active && !live);
    modems = 2;
    CHECK(FAILED(SmsStart(GUI, WM_APP + 4)) && !active && !live);
    modems = 1;
    deny = TRUE;
    CHECK(FAILED(SmsStart(GUI, WM_APP + 4)) && !active && !live);
    deny = FALSE;
    CHECK(SmsStart(GUI, WM_APP + 4) == S_OK && active && subscription);
    CHECK(FAILED(SmsStart(GUI, WM_APP + 4)) && !sends && !reads);
    CHECK(SmsRefresh() == S_OK && reads == 1 && lastRead.flag == MBN_SMS_FLAG_ALL);
    page(&foreign, readNumber, VARIANT_FALSE);
    CHECK(!accessed && !posts);
    page(&sms, readNumber + 1, VARIANT_FALSE);
    CHECK(!accessed && !posts);
    pump();
    CHECK(!notices && active->reading);

    page(&sms, readNumber, VARIANT_TRUE);
    IMbnSmsEvents_OnSmsStatusChange(subscription, &sms);
    CHECK(!notices && !pdu[0] && SmsRefresh() == RPC_E_WRONG_THREAD);
    pump();
    CHECK(notices == 1 && !arrivals && reads == 1 && active->reading);
    CHECK(!wcscmp(line, L"받은 문자 [+123] 한 글"));
    page(&sms, readNumber, VARIANT_FALSE);
    pump();
    CHECK(reads == 2 && lastRead.flag == MBN_SMS_FLAG_INDEX && lastRead.messageIndex == 17);
    CHECK(notices == 2 && !arrivals);
    page(&sms, readNumber, VARIANT_FALSE);
    pump();
    CHECK(notices == 3 && arrivals == 1 && !active->reading);
    thread = 2;
    IMbnSmsEvents_OnSmsNewClass0Message(subscription, &sms, MBN_SMS_FORMAT_PDU, (SAFEARRAY *)1);
    CHECK(notices == 3);
    pump();
    CHECK(notices == 4 && arrivals == 2 && !sends);
    CHECK(SmsRefresh() == S_OK);
    payload = L"0040038121F30000621210000000000805000334020284";
    page(&sms, readNumber, VARIANT_TRUE);
    payload = L"0040038121F30000621210000000000805000334020182";
    page(&sms, readNumber, VARIANT_FALSE);
    pump();
    CHECK(notices == 5 && arrivals == 2 && !wcscmp(line, L"받은 문자 [123] AB"));

    // Status re-query may no longer contain the index. A second indication
    // while that read is outstanding must take priority over a manual refresh.
    noIndex = TRUE;
    IMbnSmsEvents_OnSmsStatusChange(subscription, &sms);
    pump();
    CHECK(lastRead.flag == MBN_SMS_FLAG_NEW && active->reading);
    CHECK(SmsRefresh() == S_FALSE);
    noIndex = FALSE;
    IMbnSmsEvents_OnSmsStatusChange(subscription, &sms);
    IMbnSmsEvents_OnSmsReadComplete(subscription, &sms, MBN_SMS_FORMAT_PDU, NULL,
                                     VARIANT_FALSE, readNumber, S_OK);
    pump();
    CHECK(lastRead.flag == MBN_SMS_FLAG_INDEX && active->reading);
    IMbnSmsEvents_OnSmsStatusChange(subscription, &sms);
    IMbnSmsEvents_OnSmsReadComplete(subscription, &sms, MBN_SMS_FORMAT_PDU, NULL,
                                     VARIANT_FALSE, readNumber, S_OK);
    pump();
    CHECK(lastRead.flag == MBN_SMS_FLAG_NEW && active->reading);
    IMbnSmsEvents_OnSmsReadComplete(subscription, &sms, MBN_SMS_FORMAT_PDU, NULL,
                                     VARIANT_FALSE, readNumber, S_OK);
    pump();
    CHECK(lastRead.flag == MBN_SMS_FLAG_ALL && active->reading && notices == 5);
    IMbnSmsEvents_OnSmsReadComplete(subscription, &sms, MBN_SMS_FORMAT_PDU, NULL,
                                     VARIANT_FALSE, readNumber, E_ACCESSDENIED);
    pump();
    CHECK(!active->reading && notices == 6 && arrivals == 2);
    int before = notices;

    WCHAR text[136] = {0};
    for (int i = 0; i < 135; ++i) text[i] = L'한';
    CHECK(SmsSend(L"1#", text) == E_INVALIDARG && !sends);
    CHECK(SmsSend(L"+123", text) == S_OK && sends == 1);
    CHECK(submitted.total == 3 && submitted.part == 1 && submitted.dcs == 8);
    CHECK(FAILED(SmsSend(L"1", text)) && sends == 1);
    complete(sendNumber - 1, S_OK);
    CHECK(sends == 1 && notices == before);
    complete(sendNumber, S_OK);
    CHECK(sends == 2 && submitted.part == 2);
    complete(sendNumber, E_FAIL);
    CHECK(sends == 2 && !active->total && notices == before + 1 && arrivals == 2);
    rejectSend = TRUE;
    CHECK(SmsSend(L"1", text) == E_FAIL && !active->total);
    rejectSend = FALSE;
    CHECK(SmsSend(L"1", text) == S_OK && sends == 4);
    for (int i = 0; i < 3; ++i) complete(sendNumber, S_OK);
    CHECK(!active->total && sends == 6 && notices == before + 2 && arrivals == 2);

    CHECK(SmsSend(L"1", text) == S_OK && sends == 7);
    IMbnSmsEvents_OnSmsSendComplete(subscription, &sms, sendNumber, S_OK);
    IMbnSmsEvents *late = subscription;
    IMbnSmsEvents_AddRef(late);
    int oldAccess = accessed;
    SmsStop();
    pump();
    SmsStop();
    IMbnSmsEvents_OnSmsNewClass0Message(late, &sms, MBN_SMS_FORMAT_PDU, (SAFEARRAY *)1);
    CHECK(!posts && accessed == oldAccess);
    IMbnSmsEvents_Release(late);
    CHECK(!active && !subscription && !live && sends == 7 && stops == 1);
    CHECK(SmsStart(GUI, WM_APP + 4) == S_OK && SmsRefresh() == S_OK);
    stopOnLine = TRUE;
    payload = L"0000038121F30000621210000000000141";
    page(&sms, readNumber, VARIANT_TRUE);
    page(&sms, readNumber, VARIANT_FALSE);
    pump();
    CHECK(notices == before + 3 && !active && !subscription && !live && !locked && stops == 2);
    return failed;
}
