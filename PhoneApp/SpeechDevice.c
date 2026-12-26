/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "SpeechDevice.h"
#include <winioctl.h>
#include <setupapi.h>
#include <ks.h>
#include <wchar.h>

C_ASSERT(sizeof(SIM_VOICE) == 32);
C_ASSERT(sizeof(VOICE_REPLY) == 32);

/* SDK STATIC_* macros expand to a flat list. Preserve the GUID.Data4 array. */
#define KS_GUID_PARTS(a,b,c,...) {a,b,c,{__VA_ARGS__}}
#define KS_GUID(value) KS_GUID_PARTS(value)

/* The adapter publishes exactly one render interface on this ACPI device.
 * Treat the PnP path as opaque. Never open an unrelated default endpoint. */
static BOOL Match(HDEVINFO set, SP_DEVINFO_DATA *dev)
{
    WCHAR service[64] = {0}, ids[512] = {0};
    DWORD type;
    if (!SetupDiGetDeviceRegistryPropertyW(set, dev, SPDRP_SERVICE, &type, (BYTE *)service,
                                           sizeof(service) - sizeof(WCHAR), NULL) ||
        type != REG_SZ || lstrcmpiW(service, L"MtkAudio")) return FALSE;
    if (!SetupDiGetDeviceRegistryPropertyW(set, dev, SPDRP_HARDWAREID, &type, (BYTE *)ids,
                                           sizeof(ids) - 2 * sizeof(WCHAR), NULL) ||
        type != REG_MULTI_SZ) return FALSE;
    for (PCWSTR p = ids; *p; p += wcslen(p) + 1)
        if (!lstrcmpiW(p, L"ACPI\\HANA67AD")) return TRUE;
    return FALSE;
}

static bool WaveOpen(void *context)
{
    SPEECH_DEVICE *d = context;
    const GUID category = KS_GUID(STATIC_KSCATEGORY_RENDER);
    HDEVINFO set = SetupDiGetClassDevsW(&category, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (set == INVALID_HANDLE_VALUE) return false;
    HANDLE match = INVALID_HANDLE_VALUE;
    BOOL complete = FALSE;
    for (DWORD i = 0; ; ++i) {
        SP_DEVICE_INTERFACE_DATA iface = {0};
        iface.cbSize = sizeof(iface);
        if (!SetupDiEnumDeviceInterfaces(set, NULL, &category, i, &iface)) {
            complete = GetLastError() == ERROR_NO_MORE_ITEMS;
            break;
        }
        SP_DEVINFO_DATA dev = {0};
        dev.cbSize = sizeof(dev);
        DWORD bytes = 0;
        SetupDiGetDeviceInterfaceDetailW(set, &iface, NULL, 0, &bytes, &dev);
        if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || bytes < sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W) ||
            bytes > 65536) break;
        if (!Match(set, &dev)) continue;
        if (match != INVALID_HANDLE_VALUE) break;
        SP_DEVICE_INTERFACE_DETAIL_DATA_W *info = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, bytes);
        if (!info) break;
        info->cbSize = sizeof(*info);
        if (SetupDiGetDeviceInterfaceDetailW(set, &iface, info, bytes, NULL, &dev) && Match(set, &dev))
            match = CreateFileW(info->DevicePath, GENERIC_READ | GENERIC_WRITE,
                                FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
        HeapFree(GetProcessHeap(), 0, info);
        if (match == INVALID_HANDLE_VALUE) break;
    }
    SetupDiDestroyDeviceInfoList(set);
    if (!complete || match == INVALID_HANDLE_VALUE) {
        if (match != INVALID_HANDLE_VALUE) CloseHandle(match);
        return false;
    }
    d->Wave = match;
    d->PinDue = 0;
    return true;
}

static void WaveClose(void *context)
{
    SPEECH_DEVICE *d = context;
    CloseHandle(d->Wave);
    d->Wave = NULL;
}

static bool WaveControl(void *context, const MTK_SPEECH_REQUEST *input)
{
    SPEECH_DEVICE *d = context;
    DWORD bytes = 0;
    ULONGLONG now = GetTickCount64();
    if (input->Action != MTK_SPEECH_STOP && (now >= d->PinDue || input->Action == MTK_SPEECH_START)) {
        const GUID pins = KS_GUID(STATIC_KSPROPSETID_Pin);
        KSPROPERTY property = {0};
        property.Set = pins;
        property.Id = KSPROPERTY_PIN_CTYPES;
        property.Flags = KSPROPERTY_TYPE_GET;
        ULONG count = 0;
        if (!DeviceIoControl(d->Wave, IOCTL_KS_PROPERTY, &property, sizeof(property),
                             &count, sizeof(count), &bytes, NULL) || bytes != sizeof(count) || count != 2)
            return false;
        d->PinDue = now + 10000U;
    }
    MTK_SPEECH_REQUEST request = *input;
    return DeviceIoControl(d->Wave, IOCTL_MTK_SPEECH, &request, sizeof(request),
                           NULL, 0, &bytes, NULL) && !bytes;
}

static bool Exchange(void *context, const VOICE_REQUEST *input, VOICE_REPLY *reply)
{
    SPEECH_DEVICE *d = context;
    if (d->Modem == INVALID_HANDLE_VALUE || d->Line.Target.Slot >= SIM_COUNT) return false;
    SIM_VOICE request = {d->Line.Target, *input};
    DWORD bytes = 0;
    if (d->Line.Legacy) {
        return !request.Target.Slot &&
               DeviceIoControl(d->Modem, IOCTL_MDM_VOICE, &request.Request, sizeof(request.Request),
                               reply, sizeof(*reply), &bytes, NULL) && bytes == sizeof(*reply);
    }
    return DeviceIoControl(d->Modem, IOCTL_MDM_SIM_VOICE, &request, sizeof(request),
                           reply, sizeof(*reply), &bytes, NULL) && bytes == sizeof(*reply);
}

void SpeechDeviceUpdate(SPEECH_DEVICE *d, HANDLE modem, PhoneLine line,
                        const MDM_PHONE_STATUS *phone, LINK_COMMAND command, uint32_t sequence)
{
    SPEECH_PORT io = {d, WaveOpen, Exchange, WaveControl, WaveClose};
    d->Modem = modem;
    const bool attached = d->Client.Open || d->Client.Lease;
    if (!phone || modem == INVALID_HANDLE_VALUE || line.Target.Slot >= SIM_COUNT ||
        (line.Legacy && line.Target.Slot) || (attached && !SameLine(d->Line, line))) {
        /* Close the actual microphone first, even when a new call has the
         * same public sequence. Never start a route on the replacement. */
        SpeechClientStep(&d->Client, &io, NULL, LinkStop, 0, GetTickCount64());
        if (phone && !d->Client.View.Error) d->Client.View.Error = LinkStale;
    } else {
        if (!attached) d->Line = line;
        SpeechClientStep(&d->Client, &io, phone, command, sequence, GetTickCount64());
    }
    d->Modem = INVALID_HANDLE_VALUE;
}
