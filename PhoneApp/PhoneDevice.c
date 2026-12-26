/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "PhoneDevice.h"
#include "SpeechDevice.h"
#include <cfgmgr32.h>
#include <winioctl.h>
#include <wchar.h>
#include "../MtkWwan/MdmPhoneIo.h"

C_ASSERT(sizeof(SIM_STATUS) == 184);
C_ASSERT(sizeof(SIM_CALL) == 52);
C_ASSERT(sizeof(SIM_TARGET) == 8);

/* A single instance per process. Keep all PnP and driver I/O off the
 * window thread. Never replay a command after a failed IOCTL or reopen. */
static SRWLOCK Lock = SRWLOCK_INIT;
static HANDLE Stop, Wake, Worker;
static PhoneView View;
typedef struct {
    PhoneLine Line;
    MDM_PHONE_REQUEST Request;
    LINK_COMMAND Voice;
    BOOL Data;
} PhoneCommand;
static PhoneCommand Next;

static DWORD OpenPhone(HANDLE *file)
{
    ULONG count;
    GUID id = MdmPhoneInterface;
    *file = INVALID_HANDLE_VALUE;
    CONFIGRET cr = CM_Get_Device_Interface_List_SizeW(&count, &id, NULL, CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
    if (cr != CR_SUCCESS || count < 2 || count > 32768)
        return ERROR_NOT_FOUND;
    WCHAR *names = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, (size_t)count * sizeof(WCHAR));
    if (!names) return ERROR_OUTOFMEMORY;
    cr = CM_Get_Device_Interface_ListW(&id, NULL, names, count, CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
    DWORD error = ERROR_NOT_FOUND;
    if (cr == CR_SUCCESS && names[0]) {
        /* Do not choose an arbitrary radio if a second device is present. */
        size_t end = wcsnlen(names, count) + 1;
        if (end < count && !names[end]) {
            *file = CreateFileW(names, GENERIC_READ | GENERIC_WRITE,
                                FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
            error = *file == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
        } else error = ERROR_INVALID_DATA;
    }
    HeapFree(GetProcessHeap(), 0, names);
    return error;
}

static BOOL ValidPhone(const MDM_PHONE_STATUS *s)
{
    return s->Version == MDM_PHONE_VERSION && s->State <= Ending &&
           s->Pending <= Refresh && s->Ims <= MDM_PHONE_IMS_REGISTERED &&
           !s->Number[sizeof(s->Number) - 1];
}

static BOOL ValidSims(const SIM_STATUS *s)
{
    if (s->Version != SIM_IO_VERSION || s->DataSlot >= SIM_COUNT ||
        (s->Flags & ~(SIM_DUAL | SIM_SWITCHING | SIM_CONNECTED))) return FALSE;
    unsigned established = 0;
    for (unsigned i = 0; i < SIM_COUNT; ++i) {
        const SIM_LINE *line = &s->Lines[i];
        if (line->State > SIM_ERROR) return FALSE;
        /* A missing slot may have an entirely empty phone structure. */
        if (!line->Phone.Version && line->State != SIM_READY) {
            const MDM_PHONE_STATUS empty = {0};
            if (memcmp(&line->Phone, &empty, sizeof(empty))) return FALSE;
        } else if (!ValidPhone(&line->Phone)) return FALSE;
        if (line->Phone.State != Idle) {
            if (i != s->DataSlot && !(s->Flags & SIM_DUAL)) return FALSE;
            if (line->Phone.State != Ringing && ++established > 1) return FALSE;
        }
    }
    return TRUE;
}

static DWORD Query(HANDLE file, PhoneView *v, BOOL *detected)
{
    DWORD size = 0;
    v->Legacy = FALSE;
    SecureZeroMemory(&v->Sims, sizeof(v->Sims));
    if (DeviceIoControl(file, IOCTL_MDM_SIM_STATUS, NULL, 0, &v->Sims, sizeof(v->Sims), &size, NULL)) {
        *detected = TRUE;
        return size == sizeof(v->Sims) && ValidSims(&v->Sims) ? ERROR_SUCCESS : ERROR_INVALID_DATA;
    }
    const DWORD error = GetLastError();
    if (*detected || (error != ERROR_INVALID_FUNCTION && error != ERROR_NOT_SUPPORTED))
        return error ? error : ERROR_INVALID_DATA;

    /* Only an unrecognized status control permits legacy discovery. Never
     * retry a call, data or voice command using the other protocol. */
    SecureZeroMemory(&v->Sims, sizeof(v->Sims));
    MDM_PHONE_STATUS *s = &v->Sims.Lines[0].Phone;
    if (!DeviceIoControl(file, IOCTL_MDM_PHONE_STATUS, NULL, 0, s, sizeof(*s), &size, NULL)) {
        const DWORD failure = GetLastError();
        return failure ? failure : ERROR_INVALID_DATA;
    }
    if (size != sizeof(*s) || !ValidPhone(s)) return ERROR_INVALID_DATA;
    v->Sims.Version = SIM_IO_VERSION;
    v->Legacy = TRUE;
    return ERROR_SUCCESS;
}

unsigned PhoneActive(const PhoneView *v)
{
    unsigned ringing = SIM_COUNT;
    if (v->Error || v->Sims.Version != SIM_IO_VERSION) return SIM_COUNT;
    for (unsigned i = 0; i < SIM_COUNT; ++i) {
        unsigned state = v->Sims.Lines[i].Phone.State;
        if (state == Idle) continue;
        if (state != Ringing) return i;
        if (ringing == SIM_COUNT) ringing = i;
    }
    return ringing;
}

BOOL PhonePending(const PhoneView *v)
{
    for (unsigned i = 0; i < SIM_COUNT; ++i)
        if (v->Sims.Lines[i].Phone.Pending) return TRUE;
    return FALSE;
}

BOOL PhoneReady(const PhoneView *v, unsigned slot)
{
    if (slot >= SIM_COUNT || v->Error || v->Sims.Version != SIM_IO_VERSION) return FALSE;
    if (v->Legacy) return slot == 0;
    return (slot == v->Sims.DataSlot || (v->Sims.Flags & SIM_DUAL)) && v->Sims.Lines[slot].State == SIM_READY;
}

BOOL PhoneCanSwitch(const PhoneView *v, unsigned slot)
{
    return PhoneReady(v, slot) && !v->Legacy && (v->Sims.Flags & SIM_DUAL) &&
           !(v->Sims.Flags & (SIM_CONNECTED | SIM_SWITCHING)) && slot != v->Sims.DataSlot &&
           !v->Busy && !PhonePending(v) && PhoneActive(v) == SIM_COUNT;
}

/* Check both the snapshot used by the dialog and a new one on the handle
 * that will execute the request. A queued SIM2 command is immutable. */
static BOOL Allowed(const PhoneView *v, const PhoneCommand *c)
{
    const unsigned slot = c->Line.Target.Slot;
    if (!PhoneReady(v, slot) || !SameLine(c->Line, PhoneLineAt(v, slot))) return FALSE;
    if (c->Data) return PhoneCanSwitch(v, slot);
    const MDM_PHONE_STATUS *s = &v->Sims.Lines[slot].Phone;
    if (s->Sequence != c->Request.Sequence || s->Pending) return FALSE;
    const unsigned active = PhoneActive(v);
    if (c->Voice != LinkPoll)
        return active == slot && s->State == Talking && !(v->Sims.Flags & SIM_SWITCHING);
    if (c->Request.Version != MDM_PHONE_VERSION || !CallAvailable(s, c->Request.Action)) return FALSE;
    if (c->Request.Action == Hangup) return active == slot;
    if (PhonePending(v) || (v->Sims.Flags & SIM_SWITCHING)) return FALSE;
    return c->Request.Action == Answer ? active == slot : active == SIM_COUNT;
}

static DWORD Dispatch(HANDLE file, const PhoneView *v, const PhoneCommand *c)
{
    if (!Allowed(v, c) || c->Voice != LinkPoll) return ERROR_INVALID_STATE;
    SIM_CALL call = {c->Line.Target, c->Request};
    DWORD size = 0;
    BOOL ok;
    if (c->Data)
        ok = DeviceIoControl(file, IOCTL_MDM_SIM_DATA, &call.Target, sizeof(call.Target),
                             NULL, 0, &size, NULL);
    else if (c->Line.Legacy)
        ok = DeviceIoControl(file, IOCTL_MDM_PHONE_REQUEST, &call.Request, sizeof(call.Request),
                             NULL, 0, &size, NULL);
    else
        ok = DeviceIoControl(file, IOCTL_MDM_SIM_CALL, &call, sizeof(call), NULL, 0, &size, NULL);
    DWORD error = ok ? (size ? ERROR_INVALID_DATA : ERROR_SUCCESS) : GetLastError();
    SecureZeroMemory(&call, sizeof(call));
    return !ok && !error ? ERROR_INVALID_DATA : error;
}

static void CloseSpeech(SPEECH_DEVICE *speech, HANDLE file)
{
    SpeechDeviceUpdate(speech, file, speech->Line, NULL, LinkStop, 0);
}

static void UpdateSpeech(SPEECH_DEVICE *speech, HANDLE file, const PhoneView *v,
                         const PhoneCommand *c)
{
    const unsigned active = PhoneActive(v);
    if (!PhoneReady(v, active) || (v->Sims.Flags & SIM_SWITCHING)) {
        CloseSpeech(speech, file);
        return;
    }
    if (c->Voice != LinkPoll && !Allowed(v, c)) {
        /* A stale unmute must never become an unmute of a new call. */
        CloseSpeech(speech, file);
        if (!speech->Client.View.Error) speech->Client.View.Error = LinkStale;
        return;
    }
    SpeechDeviceUpdate(speech, file, PhoneLineAt(v, active), &v->Sims.Lines[active].Phone,
                       c->Voice, c->Request.Sequence);
}

static DWORD WINAPI Monitor(void *parameter)
{
    HWND window = parameter;
    HANDLE wait[2] = {Stop, Wake};
    SPEECH_DEVICE speech = {0};
    BOOL detected = FALSE; /* never downgrade this session after a SIM response */
    DWORD delay = 0;
    for (;;) {
        DWORD event = WaitForMultipleObjects(2, wait, FALSE, delay);
        if (event == WAIT_OBJECT_0 || event == WAIT_FAILED) {
            if (speech.Client.Open || speech.Client.Lease) {
                HANDLE file;
                OpenPhone(&file);
                CloseSpeech(&speech, file);
                if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
            }
            return 0;
        }
        AcquireSRWLockExclusive(&Lock);
        PhoneCommand c = Next;
        SecureZeroMemory(&Next, sizeof(Next));
        ReleaseSRWLockExclusive(&Lock);

        PhoneView v = {0};
        HANDLE file;
        v.Error = OpenPhone(&file);
        if (!v.Error) v.Error = Query(file, &v, &detected);
        const BOOL command = c.Data || c.Request.Action;
        DWORD actionError = v.Error;
        if (!v.Error && command) {
            /* Honor the user's local mic-off intent even if a new sequence
             * has invalidated the remote hangup. Never resume automatically. */
            if (c.Request.Action == Hangup) CloseSpeech(&speech, file);
            if (WaitForSingleObject(Stop, 0) != WAIT_TIMEOUT) actionError = ERROR_OPERATION_ABORTED;
            else {
                actionError = Dispatch(file, &v, &c);
                v.Error = Query(file, &v, &detected);
            }
        }
        if (v.Error) SecureZeroMemory(&v.Sims, sizeof(v.Sims));
        if (WaitForSingleObject(Stop, 0) != WAIT_TIMEOUT) CloseSpeech(&speech, file);
        else UpdateSpeech(&speech, file, &v, &c);
        if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
        AcquireSRWLockExclusive(&Lock);
        BOOL notify = !delay || command || c.Voice != LinkPoll || View.Error != v.Error ||
                      View.Legacy != v.Legacy || memcmp(&View.Audio, &speech.Client.View, sizeof(View.Audio)) ||
                      memcmp(&View.Sims, &v.Sims, sizeof(v.Sims));
        View.Audio = speech.Client.View;
        View.Sims = v.Sims;
        View.Legacy = v.Legacy;
        View.Error = v.Error;
        if (command || c.Voice != LinkPoll) View.Busy = FALSE;
        if (command) {
            View.CommandDone = TRUE;
            View.CommandError = actionError;
            View.CommandSlot = c.Line.Target.Slot;
            View.DataCommand = c.Data;
        }
        ReleaseSRWLockExclusive(&Lock);
        const BOOL changing = PhoneActive(&v) < SIM_COUNT || PhonePending(&v) ||
                              (v.Sims.Flags & SIM_SWITCHING);
        delay = v.Error ? 3500 : speech.Client.View.Phase == AudioWaiting ? 75 :
                speech.Client.Open ? 200 : changing ? 400 : 1200;
        SecureZeroMemory(&c, sizeof(c));
        SecureZeroMemory(&v, sizeof(v));
        if (notify) PostMessageW(window, PHONE_UPDATE, 0, 0);
    }
}

BOOL PhoneStart(HWND window)
{
    if (Worker) return FALSE;
    Stop = CreateEventW(NULL, TRUE, FALSE, NULL);
    Wake = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (Stop && Wake)
        Worker = CreateThread(NULL, 0, Monitor, window, 0, NULL);
    if (!Worker) PhoneStop();
    return Worker != NULL;
}

static BOOL Enqueue(const PhoneCommand *c)
{
    if (!Worker) return FALSE;
    AcquireSRWLockExclusive(&Lock);
    BOOL ok = !View.Busy && !View.CommandDone && Allowed(&View, c);
    if (ok) {
        Next = *c;
        ok = SetEvent(Wake);
        if (ok) View.Busy = TRUE;
        else SecureZeroMemory(&Next, sizeof(Next));
    }
    ReleaseSRWLockExclusive(&Lock);
    return ok;
}

BOOL PhoneSubmit(PhoneLine line, const MDM_PHONE_REQUEST *request)
{
    if (!request) return FALSE;
    PhoneCommand c = {.Line = line, .Request = *request};
    BOOL ok = Enqueue(&c);
    SecureZeroMemory(&c, sizeof(c));
    return ok;
}

BOOL PhoneVoice(PhoneLine line, LINK_COMMAND command, uint32_t sequence)
{
    if (command < LinkWired || command > LinkStop) return FALSE;
    PhoneCommand c = {.Line = line, .Request = {.Sequence = sequence}, .Voice = command};
    return Enqueue(&c);
}

BOOL PhoneData(PhoneLine line)
{
    PhoneCommand c = {.Line = line, .Data = TRUE};
    return Enqueue(&c);
}

PhoneView PhoneRead(void)
{
    AcquireSRWLockExclusive(&Lock);
    PhoneView view = View;
    View.CommandDone = FALSE;
    ReleaseSRWLockExclusive(&Lock);
    return view;
}

void PhoneStop(void)
{
    if (Worker) {
        SetEvent(Stop);
        CancelSynchronousIo(Worker);
        /* All worker buffers have static/thread lifetime. A stuck PnP
         * operation cannot hold the application open indefinitely. */
        if (WaitForSingleObject(Worker, 3000) != WAIT_OBJECT_0) return;
        CloseHandle(Worker);
    }
    if (Wake) CloseHandle(Wake);
    if (Stop) CloseHandle(Stop);
    Worker = Wake = Stop = NULL;
    SecureZeroMemory(&View, sizeof(View));
    SecureZeroMemory(&Next, sizeof(Next));
}
