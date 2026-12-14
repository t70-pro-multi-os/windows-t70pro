// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * The MtkFm handle and its I/O thread. One request at a time, each with
 * the deadline the controller gave it: past the deadline the request is
 * cancelled, and if the driver does not complete it within a grace period
 * the request is reported as timed out and its buffers are abandoned
 * rather than reused. One WAIT_EVENT stays pending while the handle is
 * open. Results and events go to the UI thread with PostMessage.
 */
#include "FmApp.h"

#define FM_CANCEL_GRACE_MS 2000u
#define FM_EVENT_RETRY_MIN_MS 500u
#define FM_EVENT_RETRY_MAX_MS 10000u
#define FM_IDLE_WAIT_MS 5000u
#define FM_CLOSE_WAIT_MS 6000u

typedef struct {
    OVERLAPPED Ov;
    FmCommand Command;
    FmCommandResult Result; /* the driver writes into Result.Out */
    MTK_FM_EVENT Event;
} FmIo;

struct FmDevice {
    volatile LONG Refs;
    HANDLE File;
    HWND Window;
    UINT Session;
    HANDLE Thread;
    HANDLE Wake;
    CRITICAL_SECTION Lock;
    FmCommand Pending;
    BOOL HavePending;
    BOOL CancelRequested;
    BOOL StopRequested;
};

static void *FmAlloc(SIZE_T bytes)
{
    return HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, bytes);
}

static void FmFree(void *p)
{
    if (p)
        HeapFree(GetProcessHeap(), 0, p);
}

static void FmDeviceRelease(FmDevice *d)
{
    if (InterlockedDecrement(&d->Refs) == 0) {
        DeleteCriticalSection(&d->Lock);
        if (d->Wake)
            CloseHandle(d->Wake);
        FmFree(d);
    }
}

static FmIo *FmIoNew(void)
{
    FmIo *io = (FmIo *)FmAlloc(sizeof *io);
    if (!io)
        return NULL;
    io->Ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!io->Ov.hEvent) {
        FmFree(io);
        return NULL;
    }
    return io;
}

static void FmIoFree(FmIo *io)
{
    if (!io)
        return;
    CloseHandle(io->Ov.hEvent);
    FmFree(io);
}

static void FmIoRearm(FmIo *io)
{
    HANDLE e = io->Ov.hEvent;
    FmZero(&io->Ov, sizeof io->Ov);
    io->Ov.hEvent = e;
    ResetEvent(e);
}

static void FmPostResult(FmDevice *d, const FmIo *io, DWORD error, DWORD bytes, BOOL deadlinePassed)
{
    FmCommandResult *r = (FmCommandResult *)FmAlloc(sizeof *r);
    if (!r)
        return;
    *r = io->Result;
    r->Type = io->Command.Type;
    r->Epoch = io->Command.Epoch;
    r->Win32Error = error;
    r->Bytes = error ? 0 : bytes;
    r->Result = FmResultFromWin32(error, deadlinePassed);
    if (!PostMessageW(d->Window, WM_FM_RESULT, d->Session, (LPARAM)r))
        FmFree(r);
}

static FmIo *FmStartCommand(FmDevice *d, const FmCommand *c, BOOL *completedNow)
{
    FmIo *io = FmIoNew();
    *completedNow = FALSE;
    if (!io) {
        FmIo stub;
        FmZero(&stub, sizeof stub);
        stub.Command = *c;
        FmPostResult(d, &stub, ERROR_NOT_ENOUGH_MEMORY, 0, FALSE);
        *completedNow = TRUE;
        return NULL;
    }
    io->Command = *c;
    if (!DeviceIoControl(d->File, c->Ioctl, c->InBytes ? &io->Command.In : NULL, c->InBytes,
                         c->OutBytes ? &io->Result.Out : NULL, c->OutBytes, NULL, &io->Ov)) {
        DWORD e = GetLastError();
        if (e != ERROR_IO_PENDING) {
            FmPostResult(d, io, e, 0, FALSE);
            FmIoFree(io);
            *completedNow = TRUE;
            return NULL;
        }
    }
    return io;
}

/* 0: pending, otherwise the error that ended the wait at once. */
static DWORD FmStartEventWait(FmDevice *d, FmIo *io)
{
    FmIoRearm(io);
    FmZero(&io->Event, sizeof io->Event);
    if (!DeviceIoControl(d->File, IOCTL_MTK_FM_WAIT_EVENT, NULL, 0, &io->Event, sizeof io->Event, NULL, &io->Ov)) {
        DWORD e = GetLastError();
        if (e != ERROR_IO_PENDING)
            return e ? e : ERROR_GEN_FAILURE;
    }
    return 0;
}

static DWORD FmTimeLeft(DWORD now, DWORD at)
{
    LONG left = (LONG)(at - now);
    return left > 0 ? (DWORD)left : 0;
}

/* Waits a bounded time for an I/O the thread no longer wants. TRUE when it
 * completed and its buffers may be freed. */
static BOOL FmDrain(FmDevice *d, FmIo *io)
{
    DWORD bytes;
    if (HasOverlappedIoCompleted(&io->Ov))
        return TRUE;
    CancelIoEx(d->File, &io->Ov);
    if (GetOverlappedResultEx(d->File, &io->Ov, &bytes, FM_CANCEL_GRACE_MS, FALSE))
        return TRUE;
    /* Whatever ended the wait, the buffers are free only once the I/O is. */
    return HasOverlappedIoCompleted(&io->Ov);
}

static DWORD WINAPI FmDeviceThread(void *param)
{
    FmDevice *d = (FmDevice *)param;
    FmIo *cmd = NULL, *ev = FmIoNew();
    BOOL cmdCancelSent = FALSE, cmdDeadlinePassed = FALSE, evPending = FALSE, evDead = (ev == NULL), evRetry = FALSE;
    DWORD cmdDeadline = 0, graceEnd = 0, evRetryAt = 0, evBackoff = 0;

    for (;;) {
        HANDLE handles[3];
        DWORD count = 0, wait = FM_IDLE_WAIT_MS, now = GetTickCount(), w;
        BOOL stop;

        /* Keep one event wait pending. */
        if (ev && !evPending && !evDead && (!evRetry || FmTimeLeft(now, evRetryAt) == 0)) {
            DWORD e = FmStartEventWait(d, ev);
            evRetry = FALSE;
            if (!e) {
                evPending = TRUE;
            } else if (FmResultFromWin32(e, 0) == FM_RES_GONE) {
                evDead = TRUE;
                PostMessageW(d->Window, WM_FM_DEVICE_LOST, d->Session, e);
            } else {
                evBackoff = evBackoff ? evBackoff * 2 : FM_EVENT_RETRY_MIN_MS;
                if (evBackoff > FM_EVENT_RETRY_MAX_MS)
                    evBackoff = FM_EVENT_RETRY_MAX_MS;
                evRetryAt = now + evBackoff;
                evRetry = TRUE;
            }
        }

        EnterCriticalSection(&d->Lock);
        stop = d->StopRequested;
        if (!stop && !cmd && d->HavePending) {
            FmCommand c = d->Pending;
            BOOL failedAtOnce;
            d->HavePending = FALSE;
            LeaveCriticalSection(&d->Lock);
            cmd = FmStartCommand(d, &c, &failedAtOnce);
            cmdCancelSent = FALSE;
            cmdDeadlinePassed = FALSE;
            cmdDeadline = GetTickCount() + c.TimeoutMs;
            EnterCriticalSection(&d->Lock);
        }
        if (cmd && d->CancelRequested && !cmdCancelSent) {
            CancelIoEx(d->File, &cmd->Ov);
            cmdCancelSent = TRUE;
        }
        d->CancelRequested = FALSE;
        LeaveCriticalSection(&d->Lock);
        if (stop)
            break;

        handles[count++] = d->Wake;
        now = GetTickCount();
        if (cmd) {
            handles[count++] = cmd->Ov.hEvent;
            wait = FmTimeLeft(now, cmdDeadlinePassed ? graceEnd : cmdDeadline);
        }
        if (ev && evPending)
            handles[count++] = ev->Ov.hEvent;
        else if (ev && !evDead && evRetry) {
            DWORD left = FmTimeLeft(now, evRetryAt);
            if (left < wait)
                wait = left;
        }
        w = WaitForMultipleObjects(count, handles, FALSE, wait);
        if (w == WAIT_FAILED)
            Sleep(50); /* never spin */
        now = GetTickCount();

        if (cmd && HasOverlappedIoCompleted(&cmd->Ov)) {
            DWORD bytes = 0, e = 0;
            if (!GetOverlappedResult(d->File, &cmd->Ov, &bytes, FALSE))
                e = GetLastError();
            FmPostResult(d, cmd, e, bytes, cmdDeadlinePassed);
            FmIoFree(cmd);
            cmd = NULL;
        } else if (cmd && !cmdDeadlinePassed && FmTimeLeft(now, cmdDeadline) == 0) {
            CancelIoEx(d->File, &cmd->Ov);
            cmdDeadlinePassed = TRUE;
            graceEnd = now + FM_CANCEL_GRACE_MS;
        } else if (cmd && cmdDeadlinePassed && FmTimeLeft(now, graceEnd) == 0) {
            /* The driver kept the request past its deadline and the cancel:
             * report it and leave its buffers to the driver. */
            FmPostResult(d, cmd, ERROR_TIMEOUT, 0, TRUE);
            cmd = NULL;
        }

        if (ev && evPending && HasOverlappedIoCompleted(&ev->Ov)) {
            DWORD bytes = 0, e = 0;
            evPending = FALSE;
            if (!GetOverlappedResult(d->File, &ev->Ov, &bytes, FALSE))
                e = GetLastError();
            if (!e && bytes >= sizeof(MTK_FM_EVENT) && ev->Event.Size >= sizeof(MTK_FM_EVENT)) {
                MTK_FM_EVENT *copy = (MTK_FM_EVENT *)FmAlloc(sizeof *copy);
                evBackoff = 0;
                if (copy) {
                    *copy = ev->Event;
                    if (!PostMessageW(d->Window, WM_FM_EVENT, d->Session, (LPARAM)copy))
                        FmFree(copy);
                }
            } else if (e && FmResultFromWin32(e, 0) == FM_RES_GONE) {
                evDead = TRUE;
                PostMessageW(d->Window, WM_FM_DEVICE_LOST, d->Session, e);
            } else {
                evBackoff = evBackoff ? evBackoff * 2 : FM_EVENT_RETRY_MIN_MS;
                if (evBackoff > FM_EVENT_RETRY_MAX_MS)
                    evBackoff = FM_EVENT_RETRY_MAX_MS;
                evRetryAt = now + evBackoff;
                evRetry = TRUE;
            }
        }
    }

    if (cmd && FmDrain(d, cmd))
        FmIoFree(cmd);
    if (ev && (!evPending || FmDrain(d, ev)))
        FmIoFree(ev);
    /* Closing the handle powers the receiver down. */
    CloseHandle(d->File);
    d->File = INVALID_HANDLE_VALUE;
    FmDeviceRelease(d);
    return 0;
}

static WCHAR *FmFindInterface(void)
{
    UINT attempt;
    for (attempt = 0; attempt < 4; attempt++) {
        ULONG length = 0;
        WCHAR *list;
        CONFIGRET cr = CM_Get_Device_Interface_List_SizeW(&length, (LPGUID)&GUID_DEVINTERFACE_MTK_FM_RADIO, NULL,
                                                          CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
        if (cr != CR_SUCCESS || length <= 1)
            return NULL;
        list = (WCHAR *)FmAlloc((SIZE_T)length * sizeof(WCHAR));
        if (!list)
            return NULL;
        cr = CM_Get_Device_Interface_ListW((LPGUID)&GUID_DEVINTERFACE_MTK_FM_RADIO, NULL, list, length,
                                           CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
        if (cr == CR_SUCCESS && list[0])
            return list; /* the first interface; the string list starts with it */
        FmFree(list);
        if (cr != CR_BUFFER_SMALL)
            return NULL;
    }
    return NULL;
}

FmDevice *FmDeviceOpen(HWND window, UINT session, DWORD *error)
{
    WCHAR *path = FmFindInterface();
    HANDLE file;
    FmDevice *d;
    if (!path) {
        *error = ERROR_FILE_NOT_FOUND;
        return NULL;
    }
    file = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
                       FILE_FLAG_OVERLAPPED, NULL);
    *error = file == INVALID_HANDLE_VALUE ? GetLastError() : 0;
    FmFree(path);
    if (file == INVALID_HANDLE_VALUE)
        return NULL;
    d = (FmDevice *)FmAlloc(sizeof *d);
    if (!d) {
        CloseHandle(file);
        *error = ERROR_NOT_ENOUGH_MEMORY;
        return NULL;
    }
    InitializeCriticalSection(&d->Lock);
    d->File = file;
    d->Window = window;
    d->Session = session;
    d->Refs = 2; /* the caller and the thread */
    d->Wake = CreateEventW(NULL, FALSE, FALSE, NULL);
    d->Thread = d->Wake ? CreateThread(NULL, 0, FmDeviceThread, d, 0, NULL) : NULL;
    if (!d->Thread) {
        *error = GetLastError() ? GetLastError() : ERROR_GEN_FAILURE;
        CloseHandle(file);
        d->Refs = 1;
        FmDeviceRelease(d);
        return NULL;
    }
    return d;
}

HANDLE FmDeviceHandle(FmDevice *d)
{
    return d->File;
}

void FmDeviceSubmit(FmDevice *d, const FmCommand *c)
{
    EnterCriticalSection(&d->Lock);
    d->Pending = *c;
    d->HavePending = TRUE;
    d->CancelRequested = FALSE; /* a cancel from now on is for this request */
    LeaveCriticalSection(&d->Lock);
    SetEvent(d->Wake);
}

void FmDeviceCancel(FmDevice *d)
{
    EnterCriticalSection(&d->Lock);
    d->CancelRequested = TRUE;
    LeaveCriticalSection(&d->Lock);
    SetEvent(d->Wake);
}

void FmDeviceClose(FmDevice *d)
{
    if (!d)
        return;
    EnterCriticalSection(&d->Lock);
    d->StopRequested = TRUE;
    d->HavePending = FALSE;
    LeaveCriticalSection(&d->Lock);
    SetEvent(d->Wake);
    /* The thread cancels its I/O, waits for it a bounded time and closes
     * the handle. If the driver holds it longer, the thread is left to
     * finish on its own. */
    WaitForSingleObject(d->Thread, FM_CLOSE_WAIT_MS);
    CloseHandle(d->Thread);
    FmDeviceRelease(d);
}
