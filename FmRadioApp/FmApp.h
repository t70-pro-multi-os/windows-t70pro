// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef FM_APP_H
#define FM_APP_H
/*
 * Windows side of the FM radio app. Three threads:
 *  - the UI thread owns the window, the controller (FmCore), the settings
 *    and the endpoint list;
 *  - the device thread (FmDevice.c) owns the overlapped MtkFm handle, runs
 *    one request at a time with a deadline and keeps one WAIT_EVENT pending;
 *  - the audio thread (FmAudio.c) captures the FM endpoint and renders to
 *    the chosen output through a bounded ring.
 * The worker threads report to the UI thread with PostMessage only.
 */
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#define CINTERFACE
#define NOMINMAX
#include <windows.h>
#include <winioctl.h>
#include <commctrl.h>
#include <dbt.h>
#include <objbase.h>
#include <mmdeviceapi.h>
#include <Audioclient.h>
#include <audiopolicy.h>
#include <devicetopology.h>
#include <propsys.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <shellapi.h>
#include <cfgmgr32.h>
#include <avrt.h>
#include "FmCore.h"
#include "resource.h"

#define FM_APP_CLASS L"MtkFmRadioWindow"
#define FM_APP_MUTEX L"Local\\MtkFmRadio.App"
#define FM_APP_AUMID L"MtkFmRadio.App"
#define FM_APP_DIR L"FmRadio"
#define FM_APP_EXE L"FmRadio.exe"
#define FM_APP_UNINSTALL_KEY L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\MtkFmRadio"
#define FM_APP_VERSION L"1.0.0"

/* Worker to UI messages. wParam is the session the worker belongs to. */
#define WM_FM_RESULT (WM_APP + 1)    /* lParam: FmCommandResult *, HeapFree after use */
#define WM_FM_EVENT (WM_APP + 2)     /* lParam: MTK_FM_EVENT *, HeapFree after use */
#define WM_FM_DEVICE_LOST (WM_APP + 3) /* lParam: Win32 error of the event wait */
#define WM_FM_ENDPOINTS (WM_APP + 4) /* an audio endpoint changed */
#define WM_FM_AUDIO (WM_APP + 5)     /* LOWORD(lParam): FM_AUDIO_*; the HRESULT is kept by the worker */
#define WM_FM_AUDIO_EXITED (WM_APP + 6) /* a stream thread FmAudioStop gave up on has ended */

enum {
    FM_AUDIO_RUNNING = 1,
    FM_AUDIO_CAPTURE_FAILED,
    FM_AUDIO_RENDER_FAILED,
    FM_AUDIO_STALLED
};

extern HINSTANCE FmInstance;

/* FmGuids.c */
extern const GUID FmCLSID_MMDeviceEnumerator;
extern const GUID FmIID_IMMDeviceEnumerator;
extern const GUID FmIID_IMMNotificationClient;
extern const GUID FmIID_IMMEndpoint;
extern const GUID FmIID_IAudioClient;
extern const GUID FmIID_IAudioCaptureClient;
extern const GUID FmIID_IAudioRenderClient;
extern const GUID FmIID_ISimpleAudioVolume;
extern const GUID FmIID_IDeviceTopology;
extern const GUID FmIID_IPart;
extern const GUID FmIID_IKsJackDescription;
extern const GUID FmIID_IUnknown;
extern const GUID FmCLSID_ShellLink;
extern const GUID FmIID_IShellLinkW;
extern const GUID FmIID_IPersistFile;
extern const GUID FmIID_IPropertyStore;
extern const GUID FmFOLDERID_ProgramFiles;
extern const GUID FmFOLDERID_CommonPrograms;
extern const GUID FmFOLDERID_RoamingAppData;
extern const PROPERTYKEY FmPKEY_Device_FriendlyName;
extern const PROPERTYKEY FmPKEY_AudioEndpoint_FormFactor;
extern const PROPERTYKEY FmPKEY_AudioEndpoint_JackSubType;
extern const PROPERTYKEY FmPKEY_AppUserModel_ID;

/* FmDevice.c */
typedef struct FmDevice FmDevice;
/* Opens the first present MtkFm interface. *error: ERROR_FILE_NOT_FOUND
 * when there is none, ERROR_SHARING_VIOLATION when another app holds it. */
FmDevice *FmDeviceOpen(HWND window, UINT session, DWORD *error);
HANDLE FmDeviceHandle(FmDevice *device); /* for device notifications */
void FmDeviceSubmit(FmDevice *device, const FmCommand *command);
void FmDeviceCancel(FmDevice *device);
/* Cancels everything and closes the handle (which powers the receiver
 * down); waits a bounded time for the thread. */
void FmDeviceClose(FmDevice *device);

/* FmAudio.c */
#define FM_ENDPOINTS_MAX 32u
typedef struct FmAudio FmAudio;
HRESULT FmAudioInitialize(HWND window);  /* UI thread: enumerator and notifications */
void FmAudioShutdown(void);
UINT FmAudioEnumerate(FmEndpointInfo *endpoints, UINT capacity);
BOOL FmAudioDefaultRenderId(WCHAR *id, UINT capacity);
FmAudio *FmAudioStart(HWND window, UINT session, const WCHAR *captureId, const WCHAR *renderId, UINT volumePercent,
                      BOOL mute);
void FmAudioSetVolume(FmAudio *audio, UINT volumePercent, BOOL mute);
HRESULT FmAudioLastError(FmAudio *audio);
/* Bounded; the object is gone afterwards. FALSE when the stream thread
 * was still running at the bound: it posts WM_FM_AUDIO_EXITED when it ends. */
BOOL FmAudioStop(FmAudio *audio);

/* FmInstall.c */
int FmInstallMain(const WCHAR *verb, BOOL quiet); /* /install, /register, /uninstall */

/* FmApp.c helpers shared with the installer */
int FmLoadString(UINT id, WCHAR *buffer, int capacity);
BOOL FmMakeDirectory(const WCHAR *path);

#endif
