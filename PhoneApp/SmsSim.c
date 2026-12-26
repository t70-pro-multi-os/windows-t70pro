// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "SmsSim.h"
#include "../MtkWwan/MdmPhoneIo.h"
#include <cfgmgr32.h>
#include <wchar.h>

C_ASSERT(SMS_MAX_PDU <= SIM_SMS_BYTES);

static HRESULT ioError(DWORD error)
{
    // A failed submission has an unknown outcome even if a driver omitted
    // the error code. It must never be treated as a successful segment.
    return error ? HRESULT_FROM_WIN32(error) : E_FAIL;
}

static HRESULT openPhone(HANDLE *file)
{
    GUID id = MdmPhoneInterface;
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        ULONG count = 0;
        CONFIGRET cr = CM_Get_Device_Interface_List_SizeW(&count, &id, NULL,
                                                          CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
        if (cr != CR_SUCCESS) return HRESULT_FROM_WIN32(CM_MapCrToWin32Err(cr, ERROR_GEN_FAILURE));
        if (count < 2 || count > 32768) return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
        WCHAR *names = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, count * sizeof(WCHAR));
        if (!names) return E_OUTOFMEMORY;
        cr = CM_Get_Device_Interface_ListW(&id, NULL, names, count, CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
        HRESULT hr = HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
        if (cr == CR_SUCCESS && *names) {
            size_t end = wcsnlen(names, count) + 1;
            if (end >= count || names[end]) hr = HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
            else {
                HANDLE h = CreateFileW(names, GENERIC_READ | GENERIC_WRITE,
                                       FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
                if (h == INVALID_HANDLE_VALUE) hr = ioError(GetLastError());
                else {
                    *file = h;
                    hr = S_OK;
                }
            }
        } else if (cr != CR_SUCCESS)
            hr = HRESULT_FROM_WIN32(CM_MapCrToWin32Err(cr, ERROR_GEN_FAILURE));
        HeapFree(GetProcessHeap(), 0, names);
        if (cr != CR_BUFFER_SMALL) return hr;
    }
    return HRESULT_FROM_WIN32(ERROR_RETRY);
}

static void invalidate(SMS_SLOT *line)
{
    uint32_t next = line->epoch + 1;
    SecureZeroMemory(line, sizeof(*line));
    line->epoch = next;
}

void SmsSimClose(SMS_SIM *sim)
{
    if (sim->file) CloseHandle(sim->file);
    sim->file = NULL;
    for (unsigned i = 0; i < SIM_COUNT; ++i)
        if (sim->slots[i].known) invalidate(&sim->slots[i]);
    // Once this session has seen the new ABI, never downgrade on a reopen.
}

static void observe(SMS_SLOT *line, const SIM_LINE *info, BOOL available, BOOL remapped)
{
    BOOL ready = available && info->State == SIM_READY && info->Phone.SmsReady;
    if (line->known && (remapped || line->generation != info->Generation ||
                        (line->ready && !ready)))
        invalidate(line);
    if (!line->known) {
        line->known = TRUE;
        line->generation = info->Generation;
        line->events = info->Phone.SmsEvents; // baseline, not a new arrival
    }
    line->ready = ready;
    line->registered = ready && info->Registered;
    uint32_t delta = info->Phone.SmsEvents - line->events;
    if (!ready || !delta) return;
    line->events = info->Phone.SmsEvents;
    // The snapshot contains only the last index. A jump needs an unread
    // query too. A flash PDU is retrievable only by its special index.
    if (delta > 1 || !info->SmsIndex || line->index ||
        (line->op.action == SIM_SMS_INDEX && info->SmsIndex == line->op.index))
        line->unread = TRUE;
    if (info->SmsIndex == UINT32_MAX || (!line->unread && !line->index))
        line->index = info->SmsIndex;
}

HRESULT SmsSimPoll(SMS_SIM *sim)
{
    HRESULT hr = sim->file ? S_OK : openPhone(&sim->file);
    if (FAILED(hr)) return hr;
    SIM_STATUS status = {0};
    DWORD bytes = 0;
    if (!DeviceIoControl(sim->file, IOCTL_MDM_SIM_STATUS, NULL, 0, &status, sizeof(status), &bytes, NULL)) {
        DWORD error = GetLastError();
        hr = ioError(error);
        if (!sim->detected && (error == ERROR_INVALID_FUNCTION || error == ERROR_NOT_SUPPORTED)) {
            // Positively verify the old ABI and its caller check. Missing
            // devices, malformed replies and permission failures never qualify.
            MDM_PHONE_STATUS old = {0};
            if (!DeviceIoControl(sim->file, IOCTL_MDM_PHONE_STATUS, NULL, 0, &old, sizeof(old), &bytes, NULL))
                hr = ioError(GetLastError());
            else hr = bytes == sizeof(old) && old.Version == MDM_PHONE_VERSION ?
                      S_FALSE : HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
            SecureZeroMemory(&old, sizeof(old));
        }
    } else {
        sim->detected = TRUE;
        if (bytes != sizeof(status) || status.Version != SIM_IO_VERSION || status.DataSlot >= SIM_COUNT ||
            (status.Flags & ~(SIM_DUAL | SIM_SWITCHING | SIM_CONNECTED)))
            hr = HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
        for (unsigned i = 0; i < SIM_COUNT; ++i) {
            const SIM_LINE *line = &status.Lines[i];
            if (line->State > SIM_ERROR ||
                (line->State == SIM_READY && line->Phone.Version != MDM_PHONE_VERSION))
                hr = HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
        }
        if (SUCCEEDED(hr)) {
            for (unsigned i = 0; i < SIM_COUNT; ++i) {
                BOOL available = !(status.Flags & SIM_SWITCHING) &&
                                 ((status.Flags & SIM_DUAL) || i == status.DataSlot);
                observe(&sim->slots[i], &status.Lines[i], available, sim->dataSlot != status.DataSlot);
            }
            sim->dataSlot = status.DataSlot;
        }
    }
    SecureZeroMemory(&status, sizeof(status));
    if (hr != S_OK) SmsSimClose(sim);
    return hr;
}

// Suppress repeated indications and repeated rows within a scan. Index
// reuse with different PDU data is legitimate. Keep no raw PDU history.
static BOOL duplicate(SMS_SLOT *line, const SIM_SMS_REPLY *reply, BOOL history)
{
    uint64_t fingerprint = UINT64_C(14695981039346656037);
    for (unsigned i = 0; i < reply->Bytes; ++i)
        fingerprint = (fingerprint ^ reply->Pdu[i]) * UINT64_C(1099511628211);
    for (unsigned i = 0; i < ARRAYSIZE(line->recent); ++i) {
        SMS_SEEN *old = &line->recent[i];
        if (old->index == reply->Index && old->fingerprint == fingerprint) {
            if (!history || old->scan == line->scan) return TRUE;
            old->scan = line->scan;
            return FALSE;
        }
    }
    SMS_SEEN *entry = &line->recent[line->cursor++ % ARRAYSIZE(line->recent)];
    *entry = (SMS_SEEN){fingerprint, reply->Index, history ? line->scan : 0};
    return FALSE;
}

static HRESULT advance(SMS_SLOT *line, const SIM_SMS_REPLY *reply, SMS_RESULT *out)
{
    SMS_TRANSFER *op = &line->op;
    const HRESULT invalid = HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    if (!reply->Ticket || (op->ticket && op->ticket != reply->Ticket)) return invalid;
    BOOL first = !op->ticket;
    op->ticket = reply->Ticket;
    if (reply->State == SIM_SMS_ERROR || reply->Error) return E_FAIL;
    if (reply->State == SIM_SMS_WAITING)
        return (op->count || reply->Count || reply->Bytes) ? invalid : S_FALSE;
    if (reply->State != SIM_SMS_DONE) return invalid;
    out->last = TRUE;
    if (op->action == SIM_SMS_SEND) return (reply->Count || reply->Bytes) ? invalid : S_OK;
    if (reply->Count > 1024 || (op->count && op->count != reply->Count)) return invalid;
    if (!reply->Count) {
        if (reply->Bytes) return invalid;
        out->empty = TRUE;
        return S_OK;
    }
    op->count = reply->Count;
    // Some submissions complete immediately and supply only a ticket.
    if (first && !reply->Bytes) return S_FALSE;
    if (op->offset >= op->count || !reply->Index ||
        (op->action == SIM_SMS_INDEX && (op->count != 1 || reply->Index != op->index)))
        return invalid;
    out->last = ++op->offset == op->count;
    // A pending arrival can be returned by ALL first. Preserve its alert
    // even if that history request also marked the record as read.
    out->incoming = op->action != SIM_SMS_ALL || line->index == reply->Index ||
                    (line->unread && reply->Status == 0);
    if (reply->Status > 3 || !SmsPduDecodeBytes(reply->Pdu, reply->Bytes, &out->part))
        out->skipped = TRUE;
    else if (duplicate(line, reply, !out->incoming))
        SecureZeroMemory(&out->part, sizeof(out->part));
    else {
        if (line->index == reply->Index) line->index = 0;
        out->part.draft = reply->Status == 2; // MBIM_SMS_STATUS_DRAFT
        out->part.flash = reply->Index == UINT32_MAX;
        out->part.index = out->part.flash ? 0 : reply->Index;
    }
    return S_OK;
}

HRESULT SmsSimStep(SMS_SIM *sim, unsigned slot, const SIM_TARGET *original,
                   const SMS_SUBMIT *send, SMS_RESULT *out)
{
    *out = (SMS_RESULT){0};
    if (slot >= SIM_COUNT) return E_INVALIDARG;
    SMS_SLOT *line = &sim->slots[slot];
    SMS_TRANSFER *op = &line->op;
    if ((send || op->action == SIM_SMS_SEND) &&
        (!original || original->Slot != slot || original->Generation != line->generation ||
         !sim->file || !line->ready || !line->registered)) {
        out->action = SIM_SMS_SEND;
        if (op->action == SIM_SMS_SEND) *op = (SMS_TRANSFER){0};
        return HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED);
    }
    if (!sim->file || !line->ready) return S_FALSE;
    if (!op->action) {
        if (send) op->action = SIM_SMS_SEND;
        else if (line->index) {
            op->action = SIM_SMS_INDEX;
            op->index = line->index;
            line->index = 0;
        } else if (line->unread) {
            op->action = SIM_SMS_UNREAD;
            line->unread = FALSE;
        } else if (line->all) {
            op->action = SIM_SMS_ALL;
            line->all = FALSE;
            ++line->scan;
        } else return S_FALSE;
        op->started = GetTickCount64();
    }
    out->action = op->action;
    SIM_SMS_REQUEST request = {0};
    SIM_SMS_REPLY reply = {0};
    request.Target = op->action == SIM_SMS_SEND ? *original : (SIM_TARGET){slot, line->generation};
    request.Action = op->ticket ? SIM_SMS_FETCH : op->action;
    request.Ticket = op->ticket;
    request.Offset = op->offset;
    if (request.Action == SIM_SMS_INDEX) request.Index = op->index;
    DWORD bytes = 0;
    HRESULT hr;
    if (GetTickCount64() - op->started >= 120000)
        hr = HRESULT_FROM_WIN32(ERROR_TIMEOUT);
    else if (request.Action == SIM_SMS_SEND &&
             !(request.Bytes = SmsPduToBytes(send, request.Pdu)))
        hr = E_INVALIDARG;
    else if (!DeviceIoControl(sim->file, IOCTL_MDM_SIM_SMS, &request, sizeof(request),
                              &reply, sizeof(reply), &bytes, NULL))
        hr = ioError(GetLastError());
    else if (bytes != sizeof(reply)) hr = HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    else hr = advance(line, &reply, out);
    SecureZeroMemory(&request, sizeof(request));
    SecureZeroMemory(&reply, sizeof(reply));
    if (FAILED(hr) || (hr == S_OK && out->last)) {
        if (op->action == SIM_SMS_INDEX && op->index != UINT32_MAX && (FAILED(hr) || out->empty))
            line->unread = TRUE;
        *op = (SMS_TRANSFER){0};
    }
    return hr;
}
