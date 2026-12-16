/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <windows.h>
#include <shellapi.h>
#include "MtpCore.h"
#include "Transport.h"
#include "WinStore.h"

#define NO_TRANSACTION UINT64_MAX
#define MTP_EVENT_BYTES 24
#define MTP_EVENT_QUEUE 32

static const WCHAR ServiceName[] = L"T70UsbMtp";
static const WCHAR ParametersKey[] = L"SYSTEM\\CurrentControlSet\\Services\\T70UsbMtp\\Parameters";
static const GUID InterfaceGuid = {
    0x970af48d, 0x8898, 0x412f, {0xa0, 0xcf, 0xaa, 0xdf, 0x96, 0xf4, 0x36, 0x3a}
};

typedef struct {
    const WCHAR *directory;
    char serial[65];
    HANDLE stop, linkStop;
    SRWLOCK lock;
    SERVICE_STATUS_HANDLE status;
    bool writable;
} APP;

typedef struct {
    uint8_t data[MTP_EVENT_BYTES];
    DWORD length;
} MTP_EVENT;

typedef struct {
    MTK_USBFN_PORT *port;
    WIN_MTP_STORE *store;
    HANDLE stop, cancel, wake, eventWake, eventCancel;
    HANDLE bulk, events;
    SRWLOCK state;
    CRITICAL_SECTION protocol;
    bool configured, reset, processing, controlGate;
    uint64_t activeId, cancelId, epoch;
    uint64_t acknowledgedStatus; /* EP0 listener only */
    MTK_MTP_CORE core;
    MTP_EVENT notifications[MTP_EVENT_QUEUE];
    unsigned eventHead, eventCount;
    uint8_t bulkBuffer[MTK_MTP_IO_BYTES];
} LINK;

static APP App;

static void stopApp(APP *app)
{
    AcquireSRWLockShared(&app->lock);
    SetEvent(app->stop);
    if (app->linkStop) SetEvent(app->linkStop);
    ReleaseSRWLockShared(&app->lock);
}

static void closeHandle(HANDLE *h)
{
    if (*h) {
        CloseHandle(*h);
        *h = NULL;
    }
}

static bool isSet(HANDLE event)
{
    return WaitForSingleObject(event, 0) == WAIT_OBJECT_0;
}

static bool sendBulk(void *context, const uint8_t *data, size_t length, bool end)
{
    LINK *link = context;
    return length <= MAXDWORD &&
        MtkMtpTransportWriteBulk(link->port, data, (DWORD)length, end, link->cancel) == ERROR_SUCCESS;
}

static bool sendEvent(void *context, const uint8_t *data, size_t length)
{
    LINK *link = context;
    if (!length || length > MTP_EVENT_BYTES) return false;
    AcquireSRWLockExclusive(&link->state);
    bool queued = link->configured && !link->reset && link->eventCount < MTP_EVENT_QUEUE;
    if (queued) {
        MTP_EVENT *message = &link->notifications[(link->eventHead + link->eventCount) % MTP_EVENT_QUEUE];
        message->length = (DWORD)length;
        memcpy(message->data, data, length);
        ++link->eventCount;
        SetEvent(link->eventWake);
    }
    ReleaseSRWLockExclusive(&link->state);
    return queued;
}

static bool isCancelled(void *context, uint32_t transaction)
{
    LINK *link = context;
    AcquireSRWLockShared(&link->state);
    bool stop = link->cancelId == transaction || link->reset || !link->configured;
    ReleaseSRWLockShared(&link->state);
    return stop || isSet(link->stop);
}

static void transactionChanged(void *context, uint32_t transaction, bool active)
{
    LINK *link = context;
    AcquireSRWLockExclusive(&link->state);
    link->activeId = active ? transaction : NO_TRANSACTION;
    ReleaseSRWLockExclusive(&link->state);
}

/* USB bus resets retire the MTP session. PTP Device Reset has the same
 * protocol effect and leaves the USB configuration in place. */
static void resetSession(LINK *link, bool configured)
{
    AcquireSRWLockExclusive(&link->state);
    link->configured = configured;
    link->cancelId = NO_TRANSACTION;
    link->eventHead = link->eventCount = 0;
    SetEvent(link->eventCancel);
    link->reset = true;
    ++link->epoch;
    SetEvent(link->cancel);
    SetEvent(link->wake);
    ReleaseSRWLockExclusive(&link->state);
}

static void cancelTransaction(LINK *link, uint32_t transaction)
{
    AcquireSRWLockExclusive(&link->state);
    if (link->configured && !link->reset && link->activeId == transaction) {
        link->cancelId = transaction;
        ++link->epoch;
        SetEvent(link->cancel);
        SetEvent(link->wake);
    }
    ReleaseSRWLockExclusive(&link->state);
}

/* Keep the previous transaction intact until the class request's status
 * stage completes. A transaction that finishes during that stage wins the
 * race, and a stale Cancel must never abort the next transaction. */
static void gateControl(LINK *link, bool enable)
{
    AcquireSRWLockExclusive(&link->state);
    link->controlGate = enable;
    if (!enable) {
        SetEvent(link->wake);
        SetEvent(link->eventWake);
    }
    ReleaseSRWLockExclusive(&link->state);
}

static bool awaitControlAck(LINK *link, uint64_t epoch)
{
    HANDLE wake[] = {link->stop, link->wake};
    for (;;) {
        AcquireSRWLockShared(&link->state);
        bool valid = link->configured && link->epoch == epoch;
        bool waiting = link->controlGate;
        ReleaseSRWLockShared(&link->state);
        if (!valid || isSet(link->stop)) return false;
        if (!waiting) return true;
        (void)WaitForMultipleObjects(ARRAYSIZE(wake), wake, FALSE, INFINITE);
    }
}

/* Only the bulk worker clears Cancel after its overlapped I/O has completed.
 * EP0 can request another action while the worker applies this one. */
static bool applyPendingAction(LINK *link)
{
    AcquireSRWLockExclusive(&link->state);
    bool reset = link->reset;
    uint64_t cancel = link->cancelId;
    bool pending = reset || cancel != NO_TRANSACTION;
    if (pending) {
        link->reset = false;
        link->cancelId = NO_TRANSACTION;
        link->processing = true;
        ResetEvent(link->cancel);
    }
    ReleaseSRWLockExclusive(&link->state);
    if (!pending) return false;

    EnterCriticalSection(&link->protocol);
    if (reset) MtkMtpCoreReset(&link->core);
    else (void)MtkMtpCoreCancel(&link->core, (uint32_t)cancel);
    LeaveCriticalSection(&link->protocol);
    AcquireSRWLockExclusive(&link->state);
    link->processing = false;
    ReleaseSRWLockExclusive(&link->state);
    return true;
}

static DWORD WINAPI bulkWorker(void *context)
{
    LINK *link = context;
    HANDLE wake[] = {link->stop, link->wake};

    while (!isSet(link->stop)) {
        if (applyPendingAction(link)) continue;
        AcquireSRWLockShared(&link->state);
        bool configured = link->configured && !link->reset && !link->controlGate &&
                          link->cancelId == NO_TRANSACTION;
        uint64_t epoch = link->epoch;
        ReleaseSRWLockShared(&link->state);
        if (!configured) {
            (void)WaitForMultipleObjects(ARRAYSIZE(wake), wake, FALSE, INFINITE);
            continue;
        }

        DWORD bytes, status = MtkMtpTransportReadBulk(link->port, link->bulkBuffer,
            sizeof(link->bulkBuffer), &bytes, link->cancel);
        if (status == ERROR_OPERATION_ABORTED || status == ERROR_NOT_READY) {
            /* UFX may retire a transfer before the event thread receives
             * its reset or unconfigure notification. */
            (void)WaitForMultipleObjects(ARRAYSIZE(wake), wake, FALSE, 50);
            continue;
        }
        if (status != ERROR_SUCCESS) {
            SetEvent(link->stop);
            break;
        }

        if (!awaitControlAck(link, epoch)) continue;

        EnterCriticalSection(&link->protocol);
        MTK_MTP_RESULT result = MtkMtpCoreFeedUsbOut(&link->core, link->bulkBuffer, bytes);
        LeaveCriticalSection(&link->protocol);
        if (result == MtkMtpOk) continue;
        /* Reset and cancel can abort an overlapped write in Feed. Run the
         * corresponding state transition before accepting another packet. */
        if (applyPendingAction(link)) continue;
        if (result == MtkMtpCancelled) continue;
        SetEvent(link->stop);
        break;
    }
    return 0;
}

static DWORD WINAPI eventWorker(void *context)
{
    LINK *link = context;
    HANDLE wake[] = {link->stop, link->eventWake};
    while (!isSet(link->stop)) {
        MTP_EVENT message;
        bool haveEvent;
        AcquireSRWLockExclusive(&link->state);
        haveEvent = link->configured && !link->reset && !link->controlGate && link->eventCount != 0;
        if (haveEvent) {
            ResetEvent(link->eventCancel);
            message = link->notifications[link->eventHead];
            link->eventHead = (link->eventHead + 1) % MTP_EVENT_QUEUE;
            --link->eventCount;
        }
        ReleaseSRWLockExclusive(&link->state);
        if (haveEvent) {
            /* The host can leave this endpoint unpolled. Bulk completions
             * and EP0 cancellation run independently of this transfer. */
            (void)MtkMtpTransportWriteInterrupt(link->port, message.data, message.length, link->eventCancel);
        } else {
            (void)WaitForMultipleObjects(ARRAYSIZE(wake), wake, FALSE, INFINITE);
        }
    }
    return 0;
}

static DWORD deviceStatus(LINK *link, const USB_DEFAULT_PIPE_SETUP_PACKET *setup)
{
    const uint16_t busy = MtkMtpRcDeviceBusy;
    uint8_t data[4] = {4, 0, (uint8_t)busy, (uint8_t)(busy >> 8)};
    uint64_t token = 0;
    if (TryEnterCriticalSection(&link->protocol)) {
        AcquireSRWLockShared(&link->state);
        bool pending = link->reset || link->processing || link->cancelId != NO_TRANSACTION;
        ReleaseSRWLockShared(&link->state);
        if (link->acknowledgedStatus) {
            (void)MtkMtpCoreAcknowledgeDeviceStatus(&link->core, link->acknowledgedStatus);
            link->acknowledgedStatus = 0;
        }
        if (!pending) token = MtkMtpCorePeekDeviceStatus(&link->core, data);
        LeaveCriticalSection(&link->protocol);
    }
    DWORD status = MtkMtpTransportControlIn(link->port, setup, data, sizeof(data));
    if (status == ERROR_SUCCESS) status = MtkMtpTransportControlStatus(link->port, setup);
    if (status == ERROR_SUCCESS && token) link->acknowledgedStatus = token;
    return status;
}

static DWORD controlRequest(LINK *link, const USB_DEFAULT_PIPE_SETUP_PACKET *setup)
{
    if (setup->wValue.W || setup->wIndex.HiByte)
        return MtkMtpTransportControlStall(link->port, setup);

    if (setup->bmRequestType.B == 0x21 && setup->bRequest == 0x64 && setup->wLength == 6) {
        uint8_t data[6];
        USHORT bytes;
        gateControl(link, true);
        DWORD status = MtkMtpTransportControlOut(link->port, setup, data, sizeof(data), &bytes);
        if (status == ERROR_SUCCESS) {
            if (bytes != sizeof(data) || data[0] != 0x01 || data[1] != 0x40) {
                status = MtkMtpTransportControlStall(link->port, setup);
            } else {
                uint32_t transaction = (uint32_t)data[2] | ((uint32_t)data[3] << 8) |
                                       ((uint32_t)data[4] << 16) | ((uint32_t)data[5] << 24);
                status = MtkMtpTransportControlStatus(link->port, setup);
                if (status == ERROR_SUCCESS) cancelTransaction(link, transaction);
            }
        }
        gateControl(link, false);
        return status;
    }

    if (setup->bmRequestType.B == 0x21 && setup->bRequest == 0x66 && !setup->wLength) {
        gateControl(link, true);
        DWORD status = MtkMtpTransportControlStatus(link->port, setup);
        if (status == ERROR_SUCCESS) {
            AcquireSRWLockShared(&link->state);
            bool configured = link->configured;
            ReleaseSRWLockShared(&link->state);
            resetSession(link, configured);
        }
        gateControl(link, false);
        return status;
    }

    if (setup->bmRequestType.B == 0xa1 && setup->bRequest == 0x67 && setup->wLength >= 4)
        return deviceStatus(link, setup);

    return MtkMtpTransportControlStall(link->port, setup);
}

static DWORD listenBus(LINK *link)
{
    while (!isSet(link->stop)) {
        USBFN_NOTIFICATION event;
        DWORD status = MtkMtpTransportWaitEvent(link->port, &event);
        if (status != ERROR_SUCCESS) return status;
        switch (event.Event) {
        case UsbfnEventAttach:
        case UsbfnEventReset:
        case UsbfnEventDetach:
        case UsbfnEventUnConfigured:
            resetSession(link, false);
            break;
        case UsbfnEventBusTearDown:
            return ERROR_DEVICE_NOT_CONNECTED;
        case UsbfnEventConfigured:
            resetSession(link, true);
            break;
        case UsbfnEventSetupPacket:
            status = controlRequest(link, &event.u.SetupPacket);
            /* A new SETUP or bus reset can supersede the EP0 request. The
             * following bus event tells us what happened to the link. */
            if (status != ERROR_SUCCESS && status != ERROR_OPERATION_ABORTED) return status;
            break;
        default:
            break;
        }
    }
    return ERROR_OPERATION_ABORTED;
}

static DWORD runLink(APP *app)
{
    LINK *link = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*link));
    if (!link) return ERROR_NOT_ENOUGH_MEMORY;
    link->activeId = link->cancelId = NO_TRANSACTION;
    DWORD status;
    InitializeSRWLock(&link->state);
    InitializeCriticalSection(&link->protocol);
    link->stop = CreateEventW(NULL, TRUE, FALSE, NULL);
    link->cancel = CreateEventW(NULL, TRUE, FALSE, NULL);
    link->wake = CreateEventW(NULL, FALSE, FALSE, NULL);
    link->eventWake = CreateEventW(NULL, FALSE, FALSE, NULL);
    link->eventCancel = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!link->stop || !link->cancel || !link->wake || !link->eventWake || !link->eventCancel) {
        status = ERROR_NOT_ENOUGH_MEMORY;
        goto done;
    }

    AcquireSRWLockExclusive(&app->lock);
    app->linkStop = link->stop;
    if (isSet(app->stop)) SetEvent(link->stop);
    ReleaseSRWLockExclusive(&app->lock);
    if (isSet(link->stop)) {
        status = ERROR_OPERATION_ABORTED;
        goto done;
    }

    status = MtkMtpTransportOpen(&InterfaceGuid, link->stop, &link->port);
    if (status != ERROR_SUCCESS) goto done;
    if (WinMtpStoreOpen(app->directory, app->writable, link->cancel, &link->store) != WIN_MTP_STORE_OK) {
        status = ERROR_BAD_PATHNAME;
        goto done;
    }

    MTK_MTP_STORE store;
    WinMtpStoreCallbacks(link->store, &store);
    MTK_MTP_TRANSPORT io = {link, sendBulk, sendEvent, isCancelled, transactionChanged};
    MTK_MTP_IDENTITY identity = {
        .Manufacturer = "Teclast",
        .Model = "T70 Pro",
        .DeviceVersion = "1.0",
        .Serial = app->serial,
        .FriendlyName = "T70 Pro",
        .StorageDescription = "File transfer",
        .VolumeLabel = "T70 Pro",
    };
    if (MtkMtpCoreInitialize(&link->core, &store, &io, &identity) != MtkMtpOk) {
        status = ERROR_INVALID_STATE;
        goto done;
    }

    link->bulk = CreateThread(NULL, 0, bulkWorker, link, 0, NULL);
    link->events = CreateThread(NULL, 0, eventWorker, link, 0, NULL);
    if (!link->bulk || !link->events) {
        status = ERROR_NOT_ENOUGH_MEMORY;
        goto done;
    }
    status = MtkMtpTransportActivate(link->port);
    if (status == ERROR_SUCCESS) status = listenBus(link);

done:
    if (link->stop) SetEvent(link->stop);
    if (link->bulk) (void)WaitForSingleObject(link->bulk, INFINITE);
    if (link->events) (void)WaitForSingleObject(link->events, INFINITE);
    closeHandle(&link->bulk);
    closeHandle(&link->events);
    if (link->core.Initialized) MtkMtpCoreReset(&link->core);
    WinMtpStoreClose(link->store);
    if (link->port) MtkMtpTransportClose(link->port);

    AcquireSRWLockExclusive(&app->lock);
    app->linkStop = NULL;
    ReleaseSRWLockExclusive(&app->lock);
    closeHandle(&link->stop);
    closeHandle(&link->cancel);
    closeHandle(&link->wake);
    closeHandle(&link->eventWake);
    closeHandle(&link->eventCancel);
    DeleteCriticalSection(&link->protocol);
    HeapFree(GetProcessHeap(), 0, link);
    return status;
}

static DWORD run(APP *app)
{
    while (!isSet(app->stop)) {
        DWORD status = runLink(app);
        if (status == ERROR_BAD_PATHNAME || status == ERROR_NOT_ENOUGH_MEMORY ||
            status == ERROR_ACCESS_DENIED || status == ERROR_NOT_SUPPORTED)
            return status;
        if (WaitForSingleObject(app->stop, 1000) == WAIT_OBJECT_0) break;
    }
    return ERROR_SUCCESS;
}

static void serviceStatus(APP *app, DWORD state, DWORD code, DWORD checkpoint)
{
    if (!app->status) return;
    SERVICE_STATUS status = {
        .dwServiceType = SERVICE_WIN32_OWN_PROCESS,
        .dwCurrentState = state,
        .dwControlsAccepted = state == SERVICE_RUNNING ? SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN : 0,
        .dwWin32ExitCode = code,
        .dwCheckPoint = checkpoint,
        .dwWaitHint = checkpoint ? 5000 : 0,
    };
    (void)SetServiceStatus(app->status, &status);
}

static DWORD WINAPI serviceControl(DWORD control, DWORD type, void *event, void *context)
{
    (void)type;
    (void)event;
    APP *app = context;
    if (control == SERVICE_CONTROL_STOP || control == SERVICE_CONTROL_SHUTDOWN) {
        serviceStatus(app, SERVICE_STOP_PENDING, ERROR_SUCCESS, 1);
        stopApp(app);
        return ERROR_SUCCESS;
    }
    return control == SERVICE_CONTROL_INTERROGATE ? ERROR_SUCCESS : ERROR_CALL_NOT_IMPLEMENTED;
}

static bool readSerial(const WCHAR *value);

static bool validLocalDirectory(const WCHAR *path)
{
    if (wcslen(path) < 3 ||
        !(((path[0] >= L'A' && path[0] <= L'Z') || (path[0] >= L'a' && path[0] <= L'z')) &&
          path[1] == L':' && (path[2] == L'\\' || path[2] == L'/'))) return false;
    for (size_t i = 0; path[i]; ++i) {
        WCHAR ch = path[i];
        if (ch == L'"' || ch == L'<' || ch == L'>' || ch == L'|' ||
            ch == L'?' || ch == L'*' || (i >= 2 && ch == L':')) return false;
    }
    return true;
}

static DWORD readServiceParameters(APP *app, WCHAR **directory)
{
    HKEY key;
    DWORD status = RegOpenKeyExW(HKEY_LOCAL_MACHINE, ParametersKey, 0, KEY_QUERY_VALUE, &key);
    if (status != ERROR_SUCCESS) return status;
    DWORD bytes = 0;
    DWORD valueType = 0;
    const DWORD flags = RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ | RRF_NOEXPAND;
    WCHAR serial[ARRAYSIZE(app->serial)] = {0};
    DWORD serialBytes = sizeof(serial);
    DWORD readOnly = 0;
    DWORD readOnlyBytes = sizeof(readOnly);
    WCHAR *path = NULL;

    status = RegGetValueW(key, NULL, L"ExportDirectory", flags, &valueType, NULL, &bytes);
    if (status != ERROR_SUCCESS) goto done;
    if (bytes < 4 * sizeof(WCHAR) || bytes > 32764 * sizeof(WCHAR) || bytes % sizeof(WCHAR)) {
        status = ERROR_BAD_PATHNAME;
        goto done;
    }
    path = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, (size_t)bytes + sizeof(WCHAR));
    if (!path) {
        status = ERROR_NOT_ENOUGH_MEMORY;
        goto done;
    }
    DWORD actualType = 0;
    DWORD allocatedBytes = bytes;
    status = RegGetValueW(key, NULL, L"ExportDirectory", flags, &actualType, path, &bytes);
    if (status != ERROR_SUCCESS) goto done;
    if ((actualType != REG_SZ && actualType != REG_EXPAND_SZ) ||
        bytes == 0 || bytes > allocatedBytes || (bytes % sizeof(WCHAR)) != 0 ||
        bytes < 2 * sizeof(WCHAR) || path[bytes / sizeof(WCHAR) - 1] != L'\0') {
        status = ERROR_BAD_PATHNAME;
        goto done;
    }
    if (actualType == REG_EXPAND_SZ) {
        DWORD expandedChars = ExpandEnvironmentStringsW(path, NULL, 0);
        if (!expandedChars || expandedChars > 32764) {
            status = ERROR_BAD_PATHNAME;
            goto done;
        }
        WCHAR *expanded = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                                    (size_t)expandedChars * sizeof(WCHAR));
        if (!expanded) {
            status = ERROR_NOT_ENOUGH_MEMORY;
            goto done;
        }
        DWORD written = ExpandEnvironmentStringsW(path, expanded, expandedChars);
        if (!written || written > expandedChars) {
            HeapFree(GetProcessHeap(), 0, expanded);
            status = ERROR_BAD_PATHNAME;
            goto done;
        }
        HeapFree(GetProcessHeap(), 0, path);
        path = expanded;
    }
    if (!validLocalDirectory(path)) {
        status = ERROR_BAD_PATHNAME;
        goto done;
    }
    status = RegGetValueW(key, NULL, L"Serial", RRF_RT_REG_SZ | RRF_NOEXPAND,
                          NULL, serial, &serialBytes);
    if (status != ERROR_SUCCESS) goto done;
    if (!readSerial(serial)) {
        status = ERROR_INVALID_DATA;
        goto done;
    }
    status = RegGetValueW(key, NULL, L"ReadOnly", RRF_RT_REG_DWORD, NULL, &readOnly, &readOnlyBytes);
    if (status == ERROR_FILE_NOT_FOUND) status = ERROR_SUCCESS;
    if (status != ERROR_SUCCESS) goto done;
    if (readOnly > 1) {
        status = ERROR_INVALID_DATA;
        goto done;
    }
    app->writable = readOnly == 0;
    *directory = path;
    path = NULL;

done:
    if (path) HeapFree(GetProcessHeap(), 0, path);
    RegCloseKey(key);
    return status;
}

static void WINAPI serviceMain(DWORD argc, LPWSTR *argv)
{
    (void)argc;
    (void)argv;
    App.status = RegisterServiceCtrlHandlerExW(ServiceName, serviceControl, &App);
    if (!App.status) return;
    serviceStatus(&App, SERVICE_START_PENDING, ERROR_SUCCESS, 1);
    WCHAR *directory = NULL;
    DWORD status = readServiceParameters(&App, &directory);
    if (status == ERROR_SUCCESS && !isSet(App.stop)) {
        App.directory = directory;
        serviceStatus(&App, SERVICE_RUNNING, ERROR_SUCCESS, 0);
        status = run(&App);
    }
    if (directory) HeapFree(GetProcessHeap(), 0, directory);
    serviceStatus(&App, SERVICE_STOPPED, status, 0);
}

static BOOL WINAPI consoleControl(DWORD control)
{
    if (control != CTRL_C_EVENT && control != CTRL_BREAK_EVENT && control != CTRL_CLOSE_EVENT) return FALSE;
    stopApp(&App);
    return TRUE;
}

static void consoleText(const char *text)
{
    DWORD ignored;
    HANDLE err = GetStdHandle(STD_ERROR_HANDLE);
    if (err && err != INVALID_HANDLE_VALUE) (void)WriteFile(err, text, (DWORD)strlen(text), &ignored, NULL);
}

static bool readSerial(const WCHAR *value)
{
    size_t i = 0;
    while (i < sizeof(App.serial) - 1 && value[i]) {
        WCHAR ch = value[i];
        if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'z') ||
              (ch >= 'A' && ch <= 'Z') || ch == '-' || ch == '_')) return false;
        App.serial[i++] = (char)ch;
    }
    return i != 0 && !value[i];
}

static bool equal(const WCHAR *a, const WCHAR *b)
{
    return CompareStringOrdinal(a, -1, b, -1, FALSE) == CSTR_EQUAL;
}

static DWORD command(int argc, WCHAR **argv)
{
    App.stop = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!App.stop) return GetLastError();
    if (argc == 1) {
        SERVICE_TABLE_ENTRYW services[] = {{(LPWSTR)ServiceName, serviceMain}, {NULL, NULL}};
        if (!StartServiceCtrlDispatcherW(services)) return GetLastError();
        return ERROR_SUCCESS;
    }
    if (argc < 4 || argc > 5 || !equal(argv[1], L"--console") || !readSerial(argv[3]) ||
        (argc == 5 && !equal(argv[4], L"--read-only"))) return ERROR_INVALID_PARAMETER;
    App.directory = argv[2];
    App.writable = argc != 5;
    if (!SetConsoleCtrlHandler(consoleControl, TRUE)) return GetLastError();
    consoleText("T70 USB MTP waiting for the Windows USB function port.\r\n");
    DWORD status = run(&App);
    (void)SetConsoleCtrlHandler(consoleControl, FALSE);
    return status;
}

extern void __security_init_cookie(void);

__declspec(safebuffers) void WINAPI MtpEntry(void)
{
    __security_init_cookie();
    int argc = 0;
    WCHAR **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    DWORD code = argv ? command(argc, argv) : GetLastError();
    if (argv) LocalFree(argv);
    if (code == ERROR_INVALID_PARAMETER || code == ERROR_FAILED_SERVICE_CONTROLLER_CONNECT)
        consoleText("Usage: T70UsbMtp.exe --console DIR SERIAL [--read-only]\r\n");
    else if (code != ERROR_SUCCESS) {
        char text[512];
        if (FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                           NULL, code, 0, text, ARRAYSIZE(text), NULL)) consoleText(text);
    }
    ExitProcess(code);
}
