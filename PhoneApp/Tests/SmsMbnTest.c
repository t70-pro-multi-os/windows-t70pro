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
#include <cfgmgr32.h>
#include "../SmsSim.h"
#include "../../MtkWwan/MdmPhoneIo.h"

#define GUI ((HWND)1)
#define BRIDGE ((HWND)2)
#define CHECK(x) do { if (!(x)) return __LINE__; } while (0)
#define VERIFY(x) do { if (!(x) && !failed) failed = __LINE__; } while (0)

static int failed, live, locked, posts, notices, arrivals, reads, sends, stops, accessed;
static int completions, bodyCount[SIM_COUNT], arrivalCount[SIM_COUNT], mbnOpens;
static HRESULT completion;
static ULONG lastIndex;
static unsigned lastSlot;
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
static unsigned char arena[12000000];
static size_t next;
static WCHAR pdu[370], line[512], lastBody[SIM_COUNT][200];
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

static DWORD lastError = ERROR_NO_MORE_ITEMS;
static BOOL enumDevice(DWORD i)
{
    lastError = ERROR_NO_MORE_ITEMS;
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
    ++mbnOpens;
    VERIFY(thread == 3 && !locked && IsEqualIID(iid, &IID_IMbnInterfaceManager));
    *out = &manager;
    return S_OK;
}

static BOOL post(HWND window, UINT message, WPARAM w, LPARAM l)
{
    VERIFY(window == BRIDGE && message == WM_APP + 1 && !w && !l);
    ++posts;
    return TRUE;
}

static void ui(HWND window, UINT message, WPARAM w, LPARAM l)
{
    VERIFY(thread == 1 && window == GUI && message == WM_APP + 4 && !locked && l && w <= 1);
    const SMS_DISPLAY *d = SmsDisplay(l);
    VERIFY(d && d->line == (PCWSTR)l && !SmsDisplay(0));
    VERIFY(d && d->slot < SIM_COUNT);
    lastSlot = d->slot;
    lastIndex = d->index;
    if (d->completed) {
        ++completions;
        completion = d->result;
    }
    if (d->body) {
        ++bodyCount[lastSlot];
        if (wcslen(d->body) < ARRAYSIZE(lastBody[lastSlot])) copy(lastBody[lastSlot], d->body);
    }
    if (w) ++arrivalCount[lastSlot];
    if (!notices && d->body && mbnOpens) {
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
#define GetLastError() lastError
#define GetCurrentThreadId() thread
#define GetWindowThreadProcessId(w,p) 1u
#define GetTickCount64() nowMs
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

#include "SmsFake.h"
#include "../SmsSim.c"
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
    VERIFY(p == &sms && thread == 3);
    info->flag = noIndex ? MBN_SMS_FLAG_NONE : MBN_SMS_FLAG_NEW_MESSAGE;
    info->messageIndex = noIndex ? 0 : 17;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE readSms(IMbnSms *p, MBN_SMS_FILTER *f, MBN_SMS_FORMAT format, ULONG *id)
{
    VERIFY(thread == 3 && p == &sms && format == MBN_SMS_FORMAT_PDU);
    lastRead = *f;
    *id = readNumber = (ULONG)(100 + ++reads);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE sendSms(IMbnSms *p, LPCWSTR data, BYTE bytes, ULONG *id)
{
    VERIFY(thread == 3 && p == &sms && !locked);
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

// One scheduler turn. Calls from the GUI only queue requests. No mocked
// IOCTL, PnP, or MBN operation is allowed to execute on the UI thread.
static void tick(void)
{
    if (!threadContext) return;
    thread = 3;
    SMS_SESSION *s = threadContext;
    if (running(s)) workerTick(s);
    else {
        threadContext = NULL;
        finishWorker(s);
    }
    thread = 1;
}

static void deliver(void)
{
    thread = 1;
    if (posts) {
        posts = 0;
        proc(BRIDGE, SMS_WAKE, 0, 0);
    }
    if (!active && threadContext) tick();
}

static void pump(void)
{
    tick();
    deliver();
}

static void stop(void)
{
    SmsStop();
    pump();
}

static HRESULT queueSend(const WCHAR *number, const WCHAR *text)
{
    HRESULT hr = SmsSend(number, text);
    pump();
    return hr;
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
    for (modems = 0; modems <= 2; ++modems) {
        deny = modems == 1;
        CHECK(SmsStart(GUI, WM_APP + 4) == S_OK && !subscription);
        pump();
        CHECK(!subscription && FAILED(active->lastError));
        stop();
        CHECK(!live);
    }
    modems = 1;
    deny = FALSE;
    notices = 0;
    CHECK(SmsStart(GUI, WM_APP + 4) == S_OK && active && !subscription);
    pump();
    CHECK(subscription && active->legacy);
    CHECK(FAILED(SmsStart(GUI, WM_APP + 4)) && !sends && !reads);
    CHECK(FAILED(SmsSendOn(1, L"1", L"X")) && !sends);
    CHECK(FAILED(SmsSendChecked(0, FALSE, 0, L"1", L"X")) && !sends);
    CHECK(FAILED(SmsSendChecked(0, TRUE, 17, L"1", L"X")) && !sends);
    CHECK(SmsRefresh() == S_OK && !reads);
    pump();
    CHECK(reads == 1 && lastRead.flag == MBN_SMS_FLAG_ALL);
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
    pump();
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
    CHECK(SmsSendChecked(0, TRUE, 0, L"+123", text) == S_OK);
    pump();
    CHECK(sends == 1);
    CHECK(submitted.total == 3 && submitted.part == 1 && submitted.dcs == 8);
    CHECK(FAILED(SmsSend(L"1", text)) && sends == 1);
    complete(sendNumber - 1, S_OK);
    CHECK(sends == 1 && notices == before);
    complete(sendNumber, S_OK);
    CHECK(sends == 2 && submitted.part == 2);
    complete(sendNumber, E_FAIL);
    CHECK(sends == 2 && !active->total && notices == before + 1 && arrivals == 2);
    rejectSend = TRUE;
    CHECK(queueSend(L"1", text) == S_OK && completion == E_FAIL && !active->total);
    ++before;
    rejectSend = FALSE;
    CHECK(queueSend(L"1", text) == S_OK && sends == 4);
    for (int i = 0; i < 3; ++i) complete(sendNumber, S_OK);
    CHECK(!active->total && sends == 6 && notices == before + 2 && arrivals == 2);

    CHECK(queueSend(L"1", text) == S_OK && sends == 7);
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
    pump();
    stopOnLine = TRUE;
    payload = L"0000038121F30000621210000000000141";
    page(&sms, readNumber, VARIANT_TRUE);
    page(&sms, readNumber, VARIANT_FALSE);
    pump();
    CHECK(notices == before + 3 && !active && !subscription && !live && !locked && stops == 2);

    // Upgrading the protocol after accepting a legacy command never
    // redirects that SIM1 send to whichever SIM then owns the data path.
    stopOnLine = FALSE;
    CHECK(SmsStart(GUI, WM_APP + 4) == S_OK);
    pump();
    CHECK(SmsSendChecked(0, TRUE, 0, L"1", text) == S_OK);
    probeError = 0;
    snapshot.Version = SIM_IO_VERSION;
    snapshot.DataSlot = 1;
    pump();
    CHECK(sends == 7 && FAILED(completion) && !active->sending);
    stop();
    CHECK(!live && !subscription);
    return failed;
}

// The second emulator entry point uses the production DeviceIoControl
// path above, with no modem, OS calls or actual COM server.
static void row(unsigned slot, unsigned offset, ULONG index, const WCHAR *hex)
{
    FAKE_SLOT *r = &radios[slot];
    SIM_SMS_REPLY *record = &r->rows[offset];
    record->Index = index;
    record->Status = 0;
    size_t n = wcslen(hex);
    VERIFY(!(n & 1) && n / 2 <= sizeof(record->Pdu));
    record->Bytes = (ULONG)(n / 2);
    for (unsigned i = 0; i < n; ++i) {
        WCHAR ch = hex[i];
        unsigned digit = ch >= L'A' ? ch - L'A' + 10 : ch - L'0';
        VERIFY(digit <= 15);
        if (i & 1) record->Pdu[i / 2] |= (BYTE)digit;
        else record->Pdu[i / 2] = (BYTE)(digit << 4);
    }
    r->count = offset + 1;
}

static void arrive(unsigned slot, ULONG index, const WCHAR *hex)
{
    row(slot, 0, index, hex);
    snapshot.Lines[slot].SmsIndex = index;
    ++snapshot.Lines[slot].Phone.SmsEvents;
}

int TestSim(void)
{
    snapshot.Version = SIM_IO_VERSION;
    snapshot.Flags = SIM_DUAL;
    for (unsigned i = 0; i < SIM_COUNT; ++i) {
        SIM_LINE *p = &snapshot.Lines[i];
        p->State = SIM_READY;
        p->Registered = TRUE;
        p->Phone.SmsReady = p->Phone.SmsStorageKnown = 1;
        p->Phone.SmsEvents = 10;
        p->Phone.Version = MDM_PHONE_VERSION;
        p->Generation = 10 + i;
    }
    // Probe failures, short buffers and access denied cannot select MBN.
    CHECK(SmsStart(GUI, WM_APP + 4) == S_OK && !probes);
    CHECK(FAILED(SmsSendOn(1, L"1", L"x")));
    ambiguous = TRUE;
    pump();
    CHECK(!probes && !oldChecks && !mbnOpens && FAILED(active->lastError));
    ambiguous = FALSE;
    openError = ERROR_ACCESS_DENIED;
    pump();
    CHECK(!probes && !oldChecks && !mbnOpens && active->lastError == E_ACCESSDENIED);
    openError = 0;
    probeError = ERROR_ACCESS_DENIED;
    pump();
    CHECK(!oldChecks && !mbnOpens && active->lastError == E_ACCESSDENIED);
    probeError = ERROR_NOT_READY;
    pump();
    CHECK(!oldChecks && !mbnOpens);
    probeError = ERROR_NOT_SUPPORTED;
    oldError = ERROR_ACCESS_DENIED;
    pump();
    CHECK(oldChecks == 1 && !mbnOpens && active->lastError == E_ACCESSDENIED);
    probeError = oldError = 0;
    shortStatus = TRUE;
    pump();
    CHECK(FAILED(active->lastError) && !active->legacy);
    shortStatus = FALSE;
    pump();
    CHECK(active->readyMask == 3 && !active->legacy && !arrivals);
    CHECK(SmsSendOn(2, L"1", L"x") == E_INVALIDARG);
    FAKE_SLOT *a = &radios[0], *b = &radios[1];
    const WCHAR *firstA = L"0040038121F30000621210000000000805000334020182";
    const WCHAR *lastB  = L"0040038121F30000621210000000000805000334020284";
    const WCHAR *firstC = L"0040038121F30000621210000000000805000334020186";
    const WCHAR *lastD  = L"0040038121F30000621210000000000805000334020288";
    const WCHAR *single = L"0000038121F30000621210000000000141";
    const WCHAR *otherSingle = L"0000038121F30000621210000000000142";
    // Same peer, reference and index on both SIMs, opposite part orders.
    arrive(0, 17, firstA);
    arrive(1, 18, lastD);
    pump();
    CHECK(a->request.Action == SIM_SMS_INDEX && a->request.Index == 17);
    CHECK(b->request.Action == SIM_SMS_INDEX && b->request.Index == 18);
    pump();
    CHECK(!arrivals && !bodyCount[0] && !bodyCount[1]);
    arrive(0, 18, lastB);
    arrive(1, 17, firstC);
    pump();
    pump();
    CHECK(arrivalCount[0] == 1 && arrivalCount[1] == 1 && lastIndex == 17);
    CHECK(!wcscmp(lastBody[0], L"AB") && !wcscmp(lastBody[1], L"CD"));
    arrive(1, 17, firstC);
    arrive(0, 18, lastB);
    pump();
    pump();
    CHECK(arrivals == 2);

    // Multiple arrivals without a retained single index. FETCH every offset
    // once. A duplicate row must not produce an extra notification.
    arrive(0, 20, single);
    row(0, 1, 21, single);
    row(0, 2, 21, single);
    ++snapshot.Lines[0].Phone.SmsEvents;
    a->wait = 1;
    pump();
    CHECK(a->request.Action == SIM_SMS_UNREAD && a->request.Index == 0);
    pump();
    CHECK(!a->offset);
    for (unsigned i = 0; i < 3; ++i) {
        pump();
        CHECK(a->request.Action == SIM_SMS_FETCH && a->request.Offset == i);
    }
    CHECK(arrivals == 4 && arrivalCount[0] == 3 && lastIndex == 21);
    arrive(0, 21, otherSingle);
    pump();
    pump();
    CHECK(arrivals == 5 && !wcscmp(lastBody[0], L"B"));
    arrive(1, UINT32_MAX, single);
    pump();
    CHECK(arrivals == 6 && lastSlot == 1 && !lastIndex);

    // A manual refresh covers both stores, permits showing history again
    // after clearing the UI and never raises an incoming notification.
    row(0, 0, 21, otherSingle);
    row(0, 1, 21, otherSingle);
    row(1, 0, 21, otherSingle);
    int old0 = bodyCount[0], old1 = bodyCount[1];
    CHECK(SmsRefresh() == S_OK && SmsRefresh() == S_FALSE && !a->calls[SIM_SMS_ALL]);
    pump();
    CHECK(a->request.Action == SIM_SMS_ALL && b->request.Action == SIM_SMS_ALL);
    pump();
    pump();
    CHECK(bodyCount[0] == old0 + 1 && bodyCount[1] == old1 + 1 && arrivals == 6);

    // No old-generation fragment, queued UI payload or in-flight ticket can
    // cross a card change. A new card can reuse the same record indices.
    arrive(0, 30, firstA);
    pump();
    pump();
    ++snapshot.Lines[0].Generation;
    pump();
    arrive(0, 31, lastD);
    pump();
    pump();
    CHECK(arrivals == 6);
    arrive(0, 30, firstC);
    pump();
    pump();
    CHECK(arrivals == 7 && !wcscmp(lastBody[0], L"CD") && lastIndex == 30);
    arrive(1, 24, single);
    tick();
    tick();
    CHECK(posts && arrivals == 7);
    ++snapshot.Lines[1].Generation;
    pump();
    CHECK(arrivals == 7);
    arrive(1, 24, single);
    pump();
    ULONG fetched = b->calls[SIM_SMS_FETCH];
    ++snapshot.Lines[1].Generation;
    pump();
    CHECK(b->calls[SIM_SMS_FETCH] == fetched && arrivals == 7);

    // The receive signal can race a history read already in progress.
    // One alert must survive even if the ALL result contains that index.
    row(0, 0, 55, single);
    row(1, 0, 56, otherSingle);
    CHECK(SmsRefresh() == S_OK);
    pump();
    arrive(0, 55, single);
    ULONG previous = a->calls[SIM_SMS_INDEX];
    pump();
    pump();
    CHECK(arrivals == 8 && a->calls[SIM_SMS_INDEX] == previous);
    arrive(0, 55, single);
    pump();
    pump();
    CHECK(arrivals == 8);

    // The caller selects SIM2 even while SIM1 owns data. Repeated polls
    // are FETCH only. Each subsequent part waits for confirmed DONE.
    WCHAR text[136] = {0};
    for (unsigned i = 0; i < 135; ++i) text[i] = L'한';
    b->wait = 2;
    const ULONG chosen = snapshot.Lines[1].Generation;
    CHECK(FAILED(SmsSendChecked(1, FALSE, chosen - 1, L"1", text)));
    CHECK(FAILED(SmsSendChecked(1, TRUE, chosen, L"1", text)));
    CHECK(FAILED(SmsSendChecked(2, FALSE, chosen, L"1", text)));
    CHECK(!active->sending && !a->calls[SIM_SMS_SEND] && !b->calls[SIM_SMS_SEND]);
    SMS_RESULT rejected;
    SIM_TARGET stale = {1, chosen - 1};
    SMS_SUBMIT unused = {0};
    CHECK(SmsSimStep(&active->sim, 1, &stale, &unused, &rejected) ==
          HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED));
    CHECK(rejected.action == SIM_SMS_SEND && !b->calls[SIM_SMS_SEND]);
    CHECK(SmsSendChecked(1, FALSE, chosen, L"+123", text) == S_OK && !b->calls[SIM_SMS_SEND]);
    CHECK(FAILED(SmsSendOn(0, L"1", L"x")));
    pump();
    CHECK(b->calls[SIM_SMS_SEND] == 1 && b->sent.total == 3 && b->sent.part == 1);
    CHECK(!wcscmp(b->sent.peer, L"+123") && b->sent.dcs == 8);
    pump();
    pump();
    CHECK(b->calls[SIM_SMS_SEND] == 1 && !completions);
    pump();
    pump();
    CHECK(b->calls[SIM_SMS_SEND] == 2 && b->sent.part == 2);
    pump();
    pump();
    CHECK(b->calls[SIM_SMS_SEND] == 3 && b->sent.part == 3);
    pump();
    CHECK(completions == 1 && completion == S_OK && lastSlot == 1 && !a->calls[SIM_SMS_SEND]);

    CHECK(SmsSendChecked(1, FALSE, chosen, L"1", text) == S_OK);
    ++snapshot.Lines[1].Generation; // changed while queued
    pump();
    CHECK(completions == 2 && FAILED(completion) && b->calls[SIM_SMS_SEND] == 3);
    CHECK(FAILED(SmsSendChecked(1, FALSE, chosen, L"1", text)));
    CHECK(SmsSendChecked(1, FALSE, chosen + 1, L"1", text) == S_OK);
    pump();
    pump();
    ++snapshot.Lines[1].Generation; // changed between segments
    pump();
    CHECK(completions == 3 && FAILED(completion) && b->calls[SIM_SMS_SEND] == 4);

    // Submission error, mismatched ticket, transport timeout, malformed
    // completion, modem failure and loss of registration all stop sends.
    for (unsigned reason = 0; reason < 6; ++reason) {
        CHECK(SmsSend(L"1", text) == S_OK);
        failIo = reason == 0;
        pump();
        failIo = FALSE;
        staleTicket = reason == 1;
        if (reason == 2) nowMs += 120001;
        shortReply = reason == 3;
        a->error = reason == 4;
        if (reason == 5) snapshot.Lines[0].Registered = 0;
        pump();
        staleTicket = shortReply = FALSE;
        snapshot.Lines[0].Registered = 1;
        a->error = 0;
        pump();
        CHECK(FAILED(completion) && completions == (int)reason + 4);
        CHECK(a->calls[SIM_SMS_SEND] == reason + 1 && !active->sending && !lastSlot);
    }
    CHECK(SmsSendOn(1, L"1", text) == S_OK);
    pump();
    snapshot.Flags |= SIM_SWITCHING;
    pump();
    CHECK(FAILED(completion) && !active->readyMask && FAILED(SmsSendOn(1, L"1", text)));
    snapshot.Flags = SIM_DUAL;
    snapshot.DataSlot = 1;
    snapshot.Lines[0].State = SIM_LOCKED;
    pump();
    CHECK(active->readyMask == 2 && FAILED(SmsSend(L"1", text)));
    CHECK(SmsSendOn(1, L"1", text) == S_OK);
    pump();
    probeError = ERROR_INVALID_FUNCTION;
    pump();
    pump();
    CHECK(FAILED(completion) && oldChecks == 1 && !mbnOpens && !active->readyMask);
    probeError = 0;
    pump();
    CHECK(!active->sending && !active->legacy && b->calls[SIM_SMS_SEND] == 6);
    CHECK(SmsSendOn(1, L"1", text) == S_OK);
    stop();
    CHECK(!live && !active && !threadContext && !locked && b->calls[SIM_SMS_SEND] == 6);
    return failed;
}
