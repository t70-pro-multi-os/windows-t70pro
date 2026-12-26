// SPDX-License-Identifier: BSD-2-Clause-Patent
// In-memory phone interface and deterministic thread scheduler for Unicorn.
// The harness imports the SDK declarations before redirecting system calls.
static DWORD openError, probeError = ERROR_INVALID_FUNCTION, oldError;
static BOOL shortStatus, ambiguous, failIo, staleTicket, shortReply;
static ULONG probes, oldChecks, nowMs = 1000;
static SIM_STATUS snapshot;
static void *threadContext;
static HANDLE device = (HANDLE)4;

typedef struct {
    SIM_SMS_REQUEST request;
    SIM_SMS_REPLY rows[4];
    ULONG ticket, count, action, calls[6], wait, error, offset;
    SMS_PART sent;
} FAKE_SLOT;
static FAKE_SLOT radios[SIM_COUNT];

static CONFIGRET interfaceSize(ULONG *n, GUID *id)
{
    VERIFY(thread == 3 && !locked && IsEqualGUID(id, &MdmPhoneInterface));
    *n = 16;
    return CR_SUCCESS;
}

static CONFIGRET interfaces(WCHAR *names, ULONG count)
{
    VERIFY(thread == 3 && !locked && count == 16);
    copy(names, L"mock");
    if (ambiguous) copy(names + 5, L"other");
    return CR_SUCCESS;
}

static HANDLE openFake(const WCHAR *name, DWORD access, DWORD sharing)
{
    VERIFY(thread == 3 && !locked && !wcscmp(name, L"mock"));
    VERIFY(access == (GENERIC_READ | GENERIC_WRITE));
    VERIFY(sharing == (FILE_SHARE_READ | FILE_SHARE_WRITE));
    lastError = openError;
    return openError ? INVALID_HANDLE_VALUE : device;
}

static BOOL ioctlFake(HANDLE file, DWORD code, void *input, DWORD inSize,
                      void *output, DWORD size, DWORD *bytes)
{
    VERIFY(thread == 3 && file == device && !locked && output && bytes);
    *bytes = size;
    if (code == IOCTL_MDM_SIM_STATUS) {
        ++probes;
        VERIFY(!input && !inSize && size == sizeof(snapshot));
        *bytes -= shortStatus ? 1 : 0;
        *(SIM_STATUS *)output = snapshot;
        lastError = probeError;
        return !probeError;
    }
    if (code == IOCTL_MDM_PHONE_STATUS) {
        ++oldChecks;
        VERIFY(!input && !inSize && size == sizeof(MDM_PHONE_STATUS));
        ((MDM_PHONE_STATUS *)output)->Version = MDM_PHONE_VERSION;
        lastError = oldError;
        return !oldError;
    }
    VERIFY(code == IOCTL_MDM_SIM_SMS && inSize == sizeof(SIM_SMS_REQUEST) &&
           size == sizeof(SIM_SMS_REPLY) && input);
    const SIM_SMS_REQUEST *req = input;
    SIM_SMS_REPLY *reply = output;
    unsigned slot = req->Target.Slot;
    VERIFY(slot < SIM_COUNT && req->Target.Generation == snapshot.Lines[slot].Generation);
    VERIFY(req->Action >= SIM_SMS_ALL && req->Action <= SIM_SMS_FETCH);
    FAKE_SLOT *r = &radios[slot];
    r->request = *req;
    ++r->calls[req->Action];
    if (failIo) {
        lastError = ERROR_BUSY;
        return FALSE;
    }
    if (shortReply) --*bytes;
    if (req->Action != SIM_SMS_FETCH) {
        VERIFY(!req->Ticket && !req->Offset);
        VERIFY((req->Action == SIM_SMS_INDEX) == !!req->Index);
        VERIFY((req->Action == SIM_SMS_SEND) == !!req->Bytes);
        r->action = req->Action;
        if (req->Action == SIM_SMS_SEND) {
            VERIFY(req->Bytes >= 3 && !req->Pdu[0]);
            VERIFY(SmsPduDecodeBytes(req->Pdu, req->Bytes, &r->sent) && r->sent.submit);
        }
        r->offset = 0;
        reply->Ticket = ++r->ticket;
        reply->State = SIM_SMS_WAITING;
        if (req->Index == UINT32_MAX && r->count) {
            *reply = r->rows[0];
            reply->State = SIM_SMS_DONE;
            reply->Ticket = r->ticket;
            reply->Count = 1;
        }
        return TRUE;
    }
    VERIFY(req->Ticket == r->ticket && req->Offset == r->offset && !req->Index && !req->Bytes);
    for (unsigned i = 0; i < sizeof(req->Pdu); ++i) VERIFY(!req->Pdu[i]);
    if (r->wait) {
        --r->wait;
        reply->State = SIM_SMS_WAITING;
    } else if (r->error) {
        reply->State = SIM_SMS_ERROR;
        reply->Error = r->error;
    } else {
        if (r->action != SIM_SMS_SEND && r->count) {
            VERIFY(r->offset < r->count && r->count <= ARRAYSIZE(r->rows));
            *reply = r->rows[r->offset++];
            reply->Count = r->count;
        }
        reply->State = SIM_SMS_DONE;
    }
    reply->Ticket = r->ticket + (staleTicket ? 1 : 0);
    return TRUE;
}

static HANDLE schedule(LPTHREAD_START_ROUTINE fn, void *context)
{
    VERIFY(thread == 1 && !threadContext && fn && context);
    threadContext = context;
    return (HANDLE)5;
}

static HRESULT initializeCom(DWORD mode)
{
    VERIFY(thread == 3 && mode == COINIT_MULTITHREADED);
    return S_OK;
}

#define CM_Get_Device_Interface_List_SizeW(n,id,d,flags) interfaceSize(n,id)
#define CM_Get_Device_Interface_ListW(id,d,n,c,flags) interfaces(n,c)
#define CM_MapCrToWin32Err(code,def) (def)
#define CreateFileW(n,a,s,b,c,d,e) openFake(n,a,s)
#define DeviceIoControl(f,c,i,n,o,m,b,ov) ioctlFake(f,c,i,n,o,m,b)
#define CoInitializeEx(p,m) initializeCom(m)
#define CoUninitialize() VERIFY(thread == 3)
#define CreateEventW(a,b,c,d) ((HANDLE)6)
#define SetEvent(h) VERIFY((h) == (HANDLE)6)
#define CreateThread(a,b,f,p,c,d) schedule(f,p)
#define WaitForSingleObject(h,d) ((void)(h),(void)(d),WAIT_FAILED)
#define CancelSynchronousIo(h) VERIFY((h) == (HANDLE)5 && thread == 1)
#define CloseHandle(h) ((void)(h))
