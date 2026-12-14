// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * Audio endpoints and the FM audio path.
 *
 * The UI thread enumerates the endpoints (state, flow, name, form factor,
 * jack subtype, the adapter they belong to and the jack descriptions) and
 * gets endpoint notifications. FmLogic picks the FM capture endpoint and
 * decides whether a wired headset is plugged in.
 *
 * The audio thread captures the FM endpoint in shared mode at its mix
 * format and renders the same format to the chosen output; the audio
 * engine converts rate and channels for the output. A ring of at most
 * 150 ms between the two keeps the delay bounded when the two device
 * clocks drift. The listening volume is the render session volume.
 */
#include "FmApp.h"

#define FM_CAPTURE_BUFFER_HNS 200000   /* 20 ms */
#define FM_RENDER_BUFFER_HNS 400000    /* 40 ms */
#define FM_RING_TARGET_MS 30u
#define FM_RING_HIGH_MS 150u
#define FM_RING_CAPACITY_MS 250u
#define FM_AUDIO_WAIT_MS 200u
#define FM_AUDIO_STALL_MS 2000u
#define FM_AUDIO_STOP_WAIT_MS 3000u
enum { FM_THREAD_RUNNING = 0, FM_THREAD_EXITED, FM_THREAD_ABANDONED };

struct FmAudio {
    volatile LONG Refs;
    HWND Window;
    UINT Session;
    HANDLE Thread;
    HANDLE StopEvent;
    volatile LONG Volume;
    volatile LONG Mute;
    volatile LONG VolumeSequence;
    volatile LONG LastError;
    volatile LONG ThreadState; /* FM_THREAD_* */
    WCHAR CaptureId[FM_ENDPOINT_ID_CHARS];
    WCHAR RenderId[FM_ENDPOINT_ID_CHARS];
};

/* ---- endpoint enumeration and notifications (UI thread) ---- */

static IMMDeviceEnumerator *FmEnumerator;
static HWND FmNotifyWindow;
static volatile LONG FmNotifyQueued;
static BOOL FmNotifyRegistered;

static void FmNotifyChange(void)
{
    /* Bursts of notifications collapse into one message; the UI thread
     * clears the flag when it handles it. */
    if (FmNotifyWindow && !InterlockedExchange(&FmNotifyQueued, 1))
        PostMessageW(FmNotifyWindow, WM_FM_ENDPOINTS, 0, 0);
}

static HRESULT STDMETHODCALLTYPE FmNcQueryInterface(IMMNotificationClient *self, REFIID riid, void **out)
{
    if (IsEqualIID(riid, &FmIID_IUnknown) || IsEqualIID(riid, &FmIID_IMMNotificationClient)) {
        *out = self;
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE FmNcAddRef(IMMNotificationClient *self)
{
    (void)self;
    return 2; /* static object */
}

static ULONG STDMETHODCALLTYPE FmNcRelease(IMMNotificationClient *self)
{
    (void)self;
    return 1;
}

static HRESULT STDMETHODCALLTYPE FmNcStateChanged(IMMNotificationClient *self, LPCWSTR id, DWORD state)
{
    (void)self, (void)id, (void)state;
    FmNotifyChange();
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE FmNcAdded(IMMNotificationClient *self, LPCWSTR id)
{
    (void)self, (void)id;
    FmNotifyChange();
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE FmNcDefaultChanged(IMMNotificationClient *self, EDataFlow flow, ERole role, LPCWSTR id)
{
    (void)self, (void)id;
    if (flow == eRender && role == eMultimedia)
        FmNotifyChange();
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE FmNcPropertyChanged(IMMNotificationClient *self, LPCWSTR id, const PROPERTYKEY key)
{
    (void)self, (void)id;
    /* Names, form factor, jack information. */
    if (IsEqualGUID(&key.fmtid, &FmPKEY_AudioEndpoint_JackSubType.fmtid) ||
        IsEqualGUID(&key.fmtid, &FmPKEY_Device_FriendlyName.fmtid))
        FmNotifyChange();
    return S_OK;
}

static IMMNotificationClientVtbl FmNcVtbl = {
    FmNcQueryInterface, FmNcAddRef, FmNcRelease, FmNcStateChanged, FmNcAdded, FmNcAdded, FmNcDefaultChanged,
    FmNcPropertyChanged};
static IMMNotificationClient FmNc = {&FmNcVtbl};

HRESULT FmAudioInitialize(HWND window)
{
    HRESULT hr = CoCreateInstance(&FmCLSID_MMDeviceEnumerator, NULL, CLSCTX_INPROC_SERVER, &FmIID_IMMDeviceEnumerator,
                                  (void **)&FmEnumerator);
    if (FAILED(hr)) {
        FmEnumerator = NULL;
        return hr;
    }
    FmNotifyWindow = window;
    FmNotifyRegistered = SUCCEEDED(IMMDeviceEnumerator_RegisterEndpointNotificationCallback(FmEnumerator, &FmNc));
    return S_OK;
}

void FmAudioShutdown(void)
{
    if (!FmEnumerator)
        return;
    if (FmNotifyRegistered)
        IMMDeviceEnumerator_UnregisterEndpointNotificationCallback(FmEnumerator, &FmNc);
    FmNotifyRegistered = FALSE;
    FmNotifyWindow = NULL;
    IMMDeviceEnumerator_Release(FmEnumerator);
    FmEnumerator = NULL;
}

static void FmReadTopology(IMMDevice *device, FmEndpointInfo *ep)
{
    IDeviceTopology *topology = NULL;
    IConnector *connector = NULL, *other = NULL;
    IPart *part = NULL;
    IKsJackDescription *jacks = NULL;
    LPWSTR connectedId = NULL;
    UINT count = 0, i;

    if (FAILED(IMMDevice_Activate(device, &FmIID_IDeviceTopology, CLSCTX_INPROC_SERVER, NULL, (void **)&topology)))
        return;
    if (FAILED(IDeviceTopology_GetConnector(topology, 0, &connector)))
        goto done;
    /* The device interface of the adapter's filter, for the adapter rule. */
    if (SUCCEEDED(IConnector_GetDeviceIdConnectedTo(connector, &connectedId)) && connectedId) {
        FmAdapterFromConnectedId(ep->Adapter, FM_ADAPTER_CHARS, connectedId);
        CoTaskMemFree(connectedId);
    }
    if (FAILED(IConnector_GetConnectedTo(connector, &other)) ||
        FAILED(IConnector_QueryInterface(other, &FmIID_IPart, (void **)&part)) ||
        FAILED(IPart_Activate(part, CLSCTX_INPROC_SERVER, &FmIID_IKsJackDescription, (void **)&jacks)) ||
        FAILED(IKsJackDescription_GetJackCount(jacks, &count)))
        goto done;
    ep->JackInfoValid = 1;
    for (i = 0; i < count && ep->JackCount < FM_JACKS_MAX; i++) {
        KSJACK_DESCRIPTION d;
        FmZero(&d, sizeof d);
        if (FAILED(IKsJackDescription_GetJackDescription(jacks, i, &d)))
            continue;
        ep->Jacks[ep->JackCount].ConnectionType = (uint32_t)d.ConnectionType;
        ep->Jacks[ep->JackCount].PortConnection = (uint32_t)d.PortConnection;
        ep->Jacks[ep->JackCount].IsConnected = d.IsConnected ? 1 : 0;
        ep->JackCount++;
    }
done:
    if (jacks)
        IKsJackDescription_Release(jacks);
    if (part)
        IPart_Release(part);
    if (other)
        IConnector_Release(other);
    if (connector)
        IConnector_Release(connector);
    IDeviceTopology_Release(topology);
}

static BOOL FmReadEndpoint(IMMDevice *device, FmEndpointInfo *ep)
{
    LPWSTR id = NULL;
    IMMEndpoint *endpoint = NULL;
    IPropertyStore *store = NULL;
    EDataFlow flow;
    DWORD state;
    PROPVARIANT v;
    HRESULT hr;

    if (FAILED(IMMDevice_GetId(device, &id)) || !id)
        return FALSE;
    if (FmStrLen(id) >= FM_ENDPOINT_ID_CHARS) {
        CoTaskMemFree(id);
        return FALSE;
    }
    FmStrCopy(ep->Id, FM_ENDPOINT_ID_CHARS, id);
    CoTaskMemFree(id);
    if (FAILED(IMMDevice_GetState(device, &state)))
        return FALSE;
    ep->State = state;
    if (FAILED(IMMDevice_QueryInterface(device, &FmIID_IMMEndpoint, (void **)&endpoint)))
        return FALSE;
    hr = IMMEndpoint_GetDataFlow(endpoint, &flow);
    IMMEndpoint_Release(endpoint);
    if (FAILED(hr))
        return FALSE;
    ep->Flow = flow == eCapture ? FM_FLOW_CAPTURE : FM_FLOW_RENDER;

    if (SUCCEEDED(IMMDevice_OpenPropertyStore(device, STGM_READ, &store))) {
        PropVariantInit(&v);
        if (SUCCEEDED(IPropertyStore_GetValue(store, &FmPKEY_Device_FriendlyName, &v)) && v.vt == VT_LPWSTR &&
            v.pwszVal)
            FmCleanName(ep->Name, FM_NAME_MAX, v.pwszVal);
        PropVariantClear(&v);
        if (SUCCEEDED(IPropertyStore_GetValue(store, &FmPKEY_AudioEndpoint_FormFactor, &v)) && v.vt == VT_UI4)
            ep->FormFactor = v.ulVal;
        PropVariantClear(&v);
        if (SUCCEEDED(IPropertyStore_GetValue(store, &FmPKEY_AudioEndpoint_JackSubType, &v)) && v.vt == VT_LPWSTR &&
            v.pwszVal) {
            GUID g;
            if (SUCCEEDED(CLSIDFromString(v.pwszVal, &g))) {
                FmCopy(ep->JackSubType, &g, sizeof g);
                ep->HasJackSubType = 1;
            }
        }
        PropVariantClear(&v);
        IPropertyStore_Release(store);
    }
    if (state & (DEVICE_STATE_ACTIVE | DEVICE_STATE_UNPLUGGED))
        FmReadTopology(device, ep);
    return TRUE;
}

UINT FmAudioEnumerate(FmEndpointInfo *endpoints, UINT capacity)
{
    IMMDeviceCollection *collection = NULL;
    UINT count = 0, i, n = 0;
    InterlockedExchange(&FmNotifyQueued, 0);
    if (!FmEnumerator ||
        FAILED(IMMDeviceEnumerator_EnumAudioEndpoints(
            FmEnumerator, eAll, DEVICE_STATE_ACTIVE | DEVICE_STATE_DISABLED | DEVICE_STATE_UNPLUGGED, &collection)))
        return 0;
    if (FAILED(IMMDeviceCollection_GetCount(collection, &count)))
        count = 0;
    for (i = 0; i < count && n < capacity; i++) {
        IMMDevice *device = NULL;
        if (FAILED(IMMDeviceCollection_Item(collection, i, &device)))
            continue;
        FmZero(&endpoints[n], sizeof endpoints[n]);
        if (FmReadEndpoint(device, &endpoints[n]))
            n++;
        IMMDevice_Release(device);
    }
    IMMDeviceCollection_Release(collection);
    return n;
}

BOOL FmAudioDefaultRenderId(WCHAR *out, UINT capacity)
{
    IMMDevice *device = NULL;
    LPWSTR id = NULL;
    BOOL ok = FALSE;
    out[0] = 0;
    if (!FmEnumerator || FAILED(IMMDeviceEnumerator_GetDefaultAudioEndpoint(FmEnumerator, eRender, eMultimedia, &device)))
        return FALSE;
    if (SUCCEEDED(IMMDevice_GetId(device, &id)) && id) {
        ok = FmStrLen(id) < capacity;
        if (ok)
            FmStrCopy(out, capacity, id);
        CoTaskMemFree(id);
    }
    IMMDevice_Release(device);
    return ok;
}

/* ---- the audio thread ---- */

static void FmAudioRelease(FmAudio *a)
{
    if (InterlockedDecrement(&a->Refs) == 0) {
        if (a->StopEvent)
            CloseHandle(a->StopEvent);
        HeapFree(GetProcessHeap(), 0, a);
    }
}

static void FmAudioReport(FmAudio *a, UINT what, HRESULT hr)
{
    InterlockedExchange(&a->LastError, hr);
    PostMessageW(a->Window, WM_FM_AUDIO, a->Session, what);
}

static HRESULT FmActivate(IMMDeviceEnumerator *e, const WCHAR *id, IAudioClient **client)
{
    IMMDevice *device = NULL;
    HRESULT hr = IMMDeviceEnumerator_GetDevice(e, id, &device);
    if (FAILED(hr))
        return hr;
    hr = IMMDevice_Activate(device, &FmIID_IAudioClient, CLSCTX_INPROC_SERVER, NULL, (void **)client);
    IMMDevice_Release(device);
    return hr;
}

static DWORD WINAPI FmAudioThread(void *param)
{
    FmAudio *a = (FmAudio *)param;
    IMMDeviceEnumerator *e = NULL;
    IAudioClient *capture = NULL, *render = NULL;
    IAudioCaptureClient *captureClient = NULL;
    IAudioRenderClient *renderClient = NULL;
    ISimpleAudioVolume *volume = NULL;
    WAVEFORMATEX *format = NULL;
    HANDLE captureEvent = CreateEventW(NULL, FALSE, FALSE, NULL);
    HANDLE renderEvent = CreateEventW(NULL, FALSE, FALSE, NULL);
    HANDLE mmcss = NULL;
    DWORD task = 0, lastCapture, appliedSequence = (DWORD)-1;
    UINT32 renderFrames = 0, rate, frameBytes;
    FmRing ring;
    void *storage = NULL;
    BYTE *data;
    HRESULT hr;
    UINT failure = FM_AUDIO_CAPTURE_FAILED;
    BOOL started = FALSE, com = FALSE;

    hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (FAILED(hr))
        goto fail;
    com = TRUE;
    if (!captureEvent || !renderEvent) {
        hr = E_OUTOFMEMORY;
        goto fail;
    }
    hr = CoCreateInstance(&FmCLSID_MMDeviceEnumerator, NULL, CLSCTX_INPROC_SERVER, &FmIID_IMMDeviceEnumerator,
                          (void **)&e);
    if (FAILED(hr))
        goto fail;

    /* Capture side: the FM endpoint at its own mix format. */
    hr = FmActivate(e, a->CaptureId, &capture);
    if (SUCCEEDED(hr))
        hr = IAudioClient_GetMixFormat(capture, &format);
    if (SUCCEEDED(hr) && (!format->nBlockAlign || !format->nSamplesPerSec))
        hr = E_UNEXPECTED;
    if (SUCCEEDED(hr))
        hr = IAudioClient_Initialize(capture, AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                     FM_CAPTURE_BUFFER_HNS, 0, format, NULL);
    if (SUCCEEDED(hr))
        hr = IAudioClient_SetEventHandle(capture, captureEvent);
    if (SUCCEEDED(hr))
        hr = IAudioClient_GetService(capture, &FmIID_IAudioCaptureClient, (void **)&captureClient);
    if (FAILED(hr))
        goto fail;

    /* Render side: same format, converted by the engine. */
    failure = FM_AUDIO_RENDER_FAILED;
    hr = FmActivate(e, a->RenderId, &render);
    if (SUCCEEDED(hr))
        hr = IAudioClient_Initialize(render, AUDCLNT_SHAREMODE_SHARED,
                                     AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                                         AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                     FM_RENDER_BUFFER_HNS, 0, format, NULL);
    if (SUCCEEDED(hr))
        hr = IAudioClient_SetEventHandle(render, renderEvent);
    if (SUCCEEDED(hr))
        hr = IAudioClient_GetBufferSize(render, &renderFrames);
    if (SUCCEEDED(hr))
        hr = IAudioClient_GetService(render, &FmIID_IAudioRenderClient, (void **)&renderClient);
    if (SUCCEEDED(hr) && FAILED(IAudioClient_GetService(render, &FmIID_ISimpleAudioVolume, (void **)&volume)))
        volume = NULL;
    if (FAILED(hr))
        goto fail;

    rate = format->nSamplesPerSec;
    frameBytes = format->nBlockAlign;
    storage = HeapAlloc(GetProcessHeap(), 0, (SIZE_T)rate * FM_RING_CAPACITY_MS / 1000u * frameBytes);
    if (!storage ||
        !FmRingInit(&ring, storage, rate * FM_RING_CAPACITY_MS / 1000u * frameBytes, frameBytes,
                    rate * FM_RING_TARGET_MS / 1000u, rate * FM_RING_HIGH_MS / 1000u)) {
        hr = E_OUTOFMEMORY;
        goto fail;
    }

    /* Start with a silent render buffer so the first period is not short. */
    hr = IAudioRenderClient_GetBuffer(renderClient, renderFrames, &data);
    if (SUCCEEDED(hr))
        hr = IAudioRenderClient_ReleaseBuffer(renderClient, renderFrames, AUDCLNT_BUFFERFLAGS_SILENT);
    if (FAILED(hr))
        goto fail;

    mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task);
    /* Stopped while setting up: never start capture after the UI may have
     * sent a POWER request or closed the receiver. */
    if (WaitForSingleObject(a->StopEvent, 0) == WAIT_OBJECT_0) {
        hr = S_OK;
        goto cleanup;
    }
    failure = FM_AUDIO_CAPTURE_FAILED;
    hr = IAudioClient_Start(capture);
    if (FAILED(hr))
        goto fail;
    failure = FM_AUDIO_RENDER_FAILED;
    hr = IAudioClient_Start(render);
    if (FAILED(hr))
        goto fail;
    started = TRUE;
    FmAudioReport(a, FM_AUDIO_RUNNING, S_OK);
    lastCapture = GetTickCount();

    for (;;) {
        HANDLE handles[3] = {a->StopEvent, captureEvent, renderEvent};
        DWORD w = WaitForMultipleObjects(3, handles, FALSE, FM_AUDIO_WAIT_MS), now, sequence;
        UINT32 packet = 0, padding = 0;
        if (w == WAIT_OBJECT_0 || w == WAIT_FAILED)
            break;
        now = GetTickCount();

        failure = FM_AUDIO_CAPTURE_FAILED;
        for (;;) {
            UINT32 frames = 0;
            DWORD flags = 0;
            hr = IAudioCaptureClient_GetNextPacketSize(captureClient, &packet);
            if (FAILED(hr) || !packet)
                break;
            hr = IAudioCaptureClient_GetBuffer(captureClient, &data, &frames, &flags, NULL, NULL);
            if (FAILED(hr))
                break;
            if (hr == AUDCLNT_S_BUFFER_EMPTY)
                break;
            FmRingWrite(&ring, (flags & AUDCLNT_BUFFERFLAGS_SILENT) ? NULL : data, frames);
            hr = IAudioCaptureClient_ReleaseBuffer(captureClient, frames);
            if (FAILED(hr))
                break;
            lastCapture = now;
        }
        if (FAILED(hr))
            goto fail;
        if (now - lastCapture > FM_AUDIO_STALL_MS) {
            failure = FM_AUDIO_STALLED;
            hr = S_FALSE;
            goto fail;
        }

        failure = FM_AUDIO_RENDER_FAILED;
        hr = IAudioClient_GetCurrentPadding(render, &padding);
        if (SUCCEEDED(hr) && padding < renderFrames) {
            UINT32 room = renderFrames - padding, got;
            hr = IAudioRenderClient_GetBuffer(renderClient, room, &data);
            if (SUCCEEDED(hr)) {
                got = FmRingRead(&ring, data, room);
                if (got < room)
                    FmZero(data + (SIZE_T)got * frameBytes, (SIZE_T)(room - got) * frameBytes);
                hr = IAudioRenderClient_ReleaseBuffer(renderClient, room, 0);
            }
        }
        if (FAILED(hr))
            goto fail;

        /* Interlocked reads are full barriers: the values are at least as
         * new as the sequence. */
        sequence = (DWORD)InterlockedCompareExchange(&a->VolumeSequence, 0, 0);
        if (volume && sequence != appliedSequence) {
            appliedSequence = sequence;
            ISimpleAudioVolume_SetMasterVolume(
                volume, (float)InterlockedCompareExchange(&a->Volume, 0, 0) / 100.0f, NULL);
            ISimpleAudioVolume_SetMute(volume, InterlockedCompareExchange(&a->Mute, 0, 0) ? TRUE : FALSE, NULL);
        }
    }
    hr = S_OK;
    goto cleanup;

fail:
    FmAudioReport(a, failure, hr);
cleanup:
    if (started) {
        IAudioClient_Stop(render);
        IAudioClient_Stop(capture);
    } else if (capture) {
        IAudioClient_Stop(capture);
    }
    if (mmcss)
        AvRevertMmThreadCharacteristics(mmcss);
    if (volume)
        ISimpleAudioVolume_Release(volume);
    if (renderClient)
        IAudioRenderClient_Release(renderClient);
    if (captureClient)
        IAudioCaptureClient_Release(captureClient);
    if (render)
        IAudioClient_Release(render);
    if (capture)
        IAudioClient_Release(capture);
    if (format)
        CoTaskMemFree(format);
    if (e)
        IMMDeviceEnumerator_Release(e);
    if (storage)
        HeapFree(GetProcessHeap(), 0, storage);
    if (captureEvent)
        CloseHandle(captureEvent);
    if (renderEvent)
        CloseHandle(renderEvent);
    if (com)
        CoUninitialize();
    if (InterlockedCompareExchange(&a->ThreadState, FM_THREAD_EXITED, FM_THREAD_RUNNING) == FM_THREAD_ABANDONED)
        PostMessageW(a->Window, WM_FM_AUDIO_EXITED, a->Session, 0);
    FmAudioRelease(a);
    return 0;
}

FmAudio *FmAudioStart(HWND window, UINT session, const WCHAR *captureId, const WCHAR *renderId, UINT volumePercent,
                      BOOL mute)
{
    FmAudio *a = (FmAudio *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof *a);
    if (!a)
        return NULL;
    a->Window = window;
    a->Session = session;
    a->Volume = (LONG)(volumePercent > 100 ? 100 : volumePercent);
    a->Mute = mute ? 1 : 0;
    FmStrCopy(a->CaptureId, FM_ENDPOINT_ID_CHARS, captureId);
    FmStrCopy(a->RenderId, FM_ENDPOINT_ID_CHARS, renderId);
    a->Refs = 2;
    a->StopEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    a->Thread = a->StopEvent ? CreateThread(NULL, 0, FmAudioThread, a, 0, NULL) : NULL;
    if (!a->Thread) {
        a->Refs = 1;
        FmAudioRelease(a);
        return NULL;
    }
    return a;
}

void FmAudioSetVolume(FmAudio *a, UINT volumePercent, BOOL mute)
{
    if (!a)
        return;
    InterlockedExchange(&a->Volume, (LONG)(volumePercent > 100 ? 100 : volumePercent));
    InterlockedExchange(&a->Mute, mute ? 1 : 0);
    InterlockedIncrement(&a->VolumeSequence);
}

HRESULT FmAudioLastError(FmAudio *a)
{
    return a ? (HRESULT)a->LastError : S_OK;
}

BOOL FmAudioStop(FmAudio *a)
{
    BOOL exited;
    if (!a)
        return TRUE;
    SetEvent(a->StopEvent);
    /* Stopping the streams is quick; a thread stuck in the audio stack is
     * left behind instead of blocking the UI, and says when it ends. */
    exited = WaitForSingleObject(a->Thread, FM_AUDIO_STOP_WAIT_MS) == WAIT_OBJECT_0 ||
             InterlockedCompareExchange(&a->ThreadState, FM_THREAD_ABANDONED, FM_THREAD_RUNNING) != FM_THREAD_RUNNING;
    CloseHandle(a->Thread);
    FmAudioRelease(a);
    return exited;
}
