/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "PhoneDevice.h"
#include "SpeechDevice.h"
#include <cfgmgr32.h>
#include <winioctl.h>
#include <wchar.h>
#include "../MtkWwan/MdmPhoneIo.h"

/* A single instance per process. Keep all PnP and driver I/O off the
 * dialog thread. Never replay a command after a failed IOCTL or reopen. */
static SRWLOCK Lock = SRWLOCK_INIT;
static HANDLE Stop, Wake, Worker;
static PhoneView View;
static MDM_PHONE_REQUEST Next;
static LINK_COMMAND NextVoice;
static uint32_t VoiceSequence;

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

static DWORD Query(HANDLE file, MDM_PHONE_STATUS *status)
{
    DWORD size = 0;
    if (!DeviceIoControl(file, IOCTL_MDM_PHONE_STATUS, NULL, 0, status, sizeof(*status), &size, NULL))
        return GetLastError();
    if (size != sizeof(*status) || status->Version != MDM_PHONE_VERSION || status->State > Ending ||
        status->Number[sizeof(status->Number) - 1])
        return ERROR_INVALID_DATA;
    return ERROR_SUCCESS;
}

static DWORD WINAPI Monitor(void *parameter)
{
    HWND window = parameter;
    HANDLE wait[2] = {Stop, Wake};
    SPEECH_DEVICE speech = {0};
    DWORD delay = 0;
    for (;;) {
        DWORD event = WaitForMultipleObjects(2, wait, FALSE, delay);
        if (event == WAIT_OBJECT_0 || event == WAIT_FAILED) {
            if (speech.Client.Open) {
                HANDLE file;
                OpenPhone(&file);
                SpeechDeviceUpdate(&speech, file, NULL, LinkStop, 0);
                if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
            }
            return 0;
        }
        MDM_PHONE_REQUEST request;
        AcquireSRWLockExclusive(&Lock);
        request = Next;
        const LINK_COMMAND voice = NextVoice;
        const uint32_t sequence = VoiceSequence;
        NextVoice = LinkPoll;
        VoiceSequence = 0;
        SecureZeroMemory(&Next, sizeof(Next));
        ReleaseSRWLockExclusive(&Lock);

        MDM_PHONE_STATUS status = {0};
        HANDLE file;
        DWORD error = OpenPhone(&file);
        DWORD actionError = error;
        if (!error) {
            if (request.Action && WaitForSingleObject(Stop, 0) == WAIT_TIMEOUT) {
                if (request.Action == MDM_PHONE_ACTION_HANGUP)
                    SpeechDeviceUpdate(&speech, file, NULL, LinkStop, 0);
                DWORD size;
                if (!DeviceIoControl(file, IOCTL_MDM_PHONE_REQUEST, &request, sizeof(request),
                                     NULL, 0, &size, NULL))
                    actionError = GetLastError();
            }
            error = Query(file, &status);
        }
        if (error) SecureZeroMemory(&status, sizeof(status));
        BOOL stopping = WaitForSingleObject(Stop, 0) != WAIT_TIMEOUT;
        SpeechDeviceUpdate(&speech, file, error || stopping ? NULL : &status,
                           stopping ? LinkStop : voice, sequence);
        if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
        AcquireSRWLockExclusive(&Lock);
        BOOL notify = !delay || request.Action || voice != LinkPoll || View.Error != error ||
                      memcmp(&View.Audio, &speech.Client.View, sizeof(View.Audio)) ||
                      memcmp(&View.Status, &status, sizeof(status));
        View.Audio = speech.Client.View;
        if (voice != LinkPoll) View.Busy = FALSE;
        View.Status = status;
        View.Error = error;
        if (request.Action) {
            View.CommandDone = TRUE;
            View.CommandError = actionError;
            View.Busy = FALSE;
        }
        ReleaseSRWLockExclusive(&Lock);
        delay = error ? 3500 : speech.Client.View.Phase == AudioWaiting ? 75 :
                speech.Client.Open ? 200 : status.State || status.Pending ? 400 : 1200;
        SecureZeroMemory(&request, sizeof(request));
        SecureZeroMemory(&status, sizeof(status));
        if (notify) PostMessageW(window, PHONE_UPDATE, 0, 0);
    }
}

BOOL PhoneStart(HWND window)
{
    Stop = CreateEventW(NULL, TRUE, FALSE, NULL);
    Wake = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (Stop && Wake)
        Worker = CreateThread(NULL, 0, Monitor, window, 0, NULL);
    return Worker != NULL;
}

BOOL PhoneSubmit(const MDM_PHONE_REQUEST *request)
{
    if (!Worker) return FALSE;
    AcquireSRWLockExclusive(&Lock);
    BOOL ok = !View.Error && !View.Busy && !View.CommandDone &&
              request->Sequence == View.Status.Sequence &&
              CallAvailable(&View.Status, request->Action);
    if (ok) {
        Next = *request;
        View.Busy = TRUE;
        SetEvent(Wake);
    }
    ReleaseSRWLockExclusive(&Lock);
    return ok;
}

BOOL PhoneVoice(LINK_COMMAND command, uint32_t sequence)
{
    if (!Worker || command < LinkWired || command > LinkStop) return FALSE;
    AcquireSRWLockExclusive(&Lock);
    BOOL ok = !View.Error && !View.Busy && !View.CommandDone &&
              View.Status.State == Talking && !View.Status.Pending && View.Status.Sequence == sequence;
    if (ok) {
        NextVoice = command;
        VoiceSequence = sequence;
        View.Busy = TRUE;
        SetEvent(Wake);
    }
    ReleaseSRWLockExclusive(&Lock);
    return ok;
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
    SecureZeroMemory(&View, sizeof(View));
    SecureZeroMemory(&Next, sizeof(Next));
}
