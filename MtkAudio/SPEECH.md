# MD1 speech and PCM2 routing

## Scope and admission

MtkAudio owns the AP half of one hostless MT6789 call. It connects the
analog microphone to MD1 through PCM2 and routes the first MD1 receive
channel to both sides of one output. It supplies no call signaling and
allocates no host stream, sample buffer or DMA interrupt for speech.

Start only after a trusted modem controller has **independently confirmed**
an active MD1 speech session with the bidirectional PCM2 link at 48 kHz,
mode B, 32 BCK cycles and the dual TX slots. Set
`MTK_SPEECH_MD1_PCM2_READY` only with that confirmation. Neither a call state
nor the network codec rate establishes the AP link configuration. The supplied
AFE driver has no independent MD readiness signal. Leave the flag clear when
that proof is missing. START then returns `STATUS_NOT_SUPPORTED` before any
hardware access. The request is a controller assertion, not a modem handshake.
Report success to the user only at the appropriate level. A successful IOCTL
establishes AP setup and register readback. It cannot establish voice quality,
received speech, carrier audio, DSP tuning or echo cancellation.

## Controller contract

Use [KSCATEGORY_RENDER](https://learn.microsoft.com/en-us/windows-hardware/drivers/install/kscategory-render)
(`{65E8773E-8F56-11D0-A3B9-00A0C9223196}`) with
`SetupDiGetClassDevsW` and `DIGCF_PRESENT | DIGCF_DEVICEINTERFACE`.
Enumerate interfaces and obtain the associated device with
`SetupDiGetDeviceInterfaceDetailW`. Require service `MtkAudio` and hardware
ID `ACPI\HANA67AD` in the device's hardware ID list. The INF publishes
`MtkWave` as the render interface on that adapter. Open its returned path
unchanged using `CreateFileW`, `GENERIC_READ | GENERIC_WRITE`,
`FILE_SHARE_READ | FILE_SHARE_WRITE`, `OPEN_EXISTING`. Use a synchronous
handle and one non-impersonating, elevated administrator or SYSTEM controller.
The driver requires a direct user-mode request from an unrestricted
[administrator token](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/ntifs/nf-ntifs-setokenisadmin).
Provide the user's call and microphone indicators in the controller. This
path runs without WASAPI and bypasses software session volume and mute.

The ABI is `SpeechIo.h`, with exactly 16 input bytes and no output. Keep the
same handle for the call. Before START and periodically while connected
(e.g. every 10 seconds), query
[KSPROPERTY_PIN_CTYPES](https://learn.microsoft.com/en-us/windows-hardware/drivers/stream/ksproperty-pin-ctypes)
on this handle to engage PortCls. The MtkWave filter has two pin factories.
The private IOCTL bypasses PortCls. The adapter's
[idle timer](https://learn.microsoft.com/en-us/windows-hardware/drivers/audio/audio-device-class-inactivity-timer-implementation)
is 30 seconds on battery. Follow each in-call property query with CHECK and
stop on any failure or lost modem confirmation. System sleep may still end
the route. Resume requires fresh confirmation and an explicit new START.

```cpp
#include <windows.h>
#include <winioctl.h>
#include <ks.h>
#include "SpeechIo.h"

bool WaveReady(HANDLE wave) {
    KSPROPERTY p{};
    p.Set = KSPROPSETID_Pin;
    p.Id = KSPROPERTY_PIN_CTYPES;
    p.Flags = KSPROPERTY_TYPE_GET;
    ULONG pins = 0;
    DWORD bytes = 0;
    return DeviceIoControl(wave, IOCTL_KS_PROPERTY, &p, sizeof p,
                           &pins, sizeof pins, &bytes, nullptr)
        && bytes == sizeof pins && pins == 2;
}

bool Speech(HANDLE wave, const MTK_SPEECH_REQUEST& input) {
    auto request = input;
    DWORD bytes = 0;
    return DeviceIoControl(wave, IOCTL_MTK_SPEECH, &request, sizeof request,
                           nullptr, 0, &bytes, nullptr) && bytes == 0;
}
```

| Action | PcmRate | Flags | Behavior |
| --- | --- | --- | --- |
| START | 48000 | MD1_PCM2_READY | Require wired output. Use its microphone when present, otherwise built-in. |
| START | 48000 | MD1_PCM2_READY plus SPEAKER | Require unplugged output and both profiled AW88261 targets. Use the built-in mic. |
| CHECK | 0 | 0 | Verify owner, live state, jack, clocks, source, PCM2 and mixer selections. |
| MUTE / UNMUTE | 0 | 0 | Disconnect / reconnect both TX slots. Receive stays on. |
| STOP | 0 | 0 | Disconnect and restore. Idempotent when already stopped in D0. Retry on failure. |

Use version `MTK_SPEECH_VERSION` and the `MTK_SPEECH_` constants for all
actions and flags. Honor user mute immediately. End with STOP **before**
releasing modem speech or closing the handle. If starting, checking or
changing mute fails, also request STOP. Never switch a private call to
the speaker on unplug. The worker checks jack sequence and flags and tears
down on changes. On final handle cleanup or close the driver makes the same
shutdown attempt. PnP stop withdraws admission before teardown. For
unrelated requests the adapter uses
[PcDispatchIrp](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/portcls/nf-portcls-pcdispatchirp).
The WDK and SDK 10.0.26100.0 headers define the KS GUIDs, CTL_CODE,
METHOD_BUFFERED and the PortCls and subject-context interfaces used here.

## Evidence and sequencing

The stock `vendor_dlkm_a/snd-soc-mt6789-afe.ko` inspected on the builder has
SHA256 `67f1ec09fc9d883d2d4933b8f4b062bf8c473f5bd4968761054914f703706ba8`.
The corresponding reference files are in
`kernel-reference/mindone/modules/snd_soc_mt6789_afe`. The implementation
uses register facts independently, without importing Linux driver code.

* `mt6789-dai-pcm.c` connects MD1 to PCM 2 Capture and PCM 2 Playback
  to MD1. `mt6789-dai-hostless.c` names both the ADDA and I2S3 receive
  routes and both ADC channels for transmit. `mt6789-dai-adda.c`,
  `mt6789-dai-i2s.c`, `mt6789-interconnection.h` and `mt6789-reg.h`
  give the controls and AFE-relative offsets.
* Stock `mt6789_rate_transform` at 0xf2d8 and 0xf388–0xf3a0 maps DAI
  0x21 at 48000 Hz to 3. `mtk_dai_pcm_hw_params` at 0x12614–0x1263c
  programs 0x53c with mask 0xfffffffe and 0x46 OR (rate code << 3).
  The separate PCM_2_EN supply controls bit 0. This yields 0x5e then
  0x5f. Inherited active PCM2 or unknown settings refuse admission.
* Stock mixer control relocations to .data confirm CONN17 bit 3 and
  CONN18 bit 4 at 0x460/0x464 (0x80c8/0x82f8). PCM_2_CAP_CH1 is bit 14
  of CONN0/1 at 0x20/0x24 (0x65f8/0x6ba8) or CONN3/4 at 0x2c/0x30
  (0x45b0/0x4d90). The two analog PGA inputs share the selected microphone.
* `mt6789-misc-control.c` stores `Speech_MD_Status` in a writable software
  property. `ccci_md_all/port/port_cfg.c` names `ccci_aud` for CCCI_PCM_TX/RX.
  Neither supplies a verified modem negotiation or response format.

The adapter requires power callbacks, D0, normal AFE access, a usable
microphone, a quiescent sink and no other active memif except FM. It
checks for stale PCM2 fan-out before powering endpoints. OutputLock guards
the session, the exclusive PMIC capture role protects the ADC, and each AFE
transaction uses the existing interrupt executor. CaptureUplink omits
VUL12 mixer operations for speech. Ordinary playback and capture are
refused until release. The output backend runs its normal 48 kHz power
sequence with DL1 inactive. Wired duplex requires shared codec power and
a headset mic requires the existing MICBIAS1 reference check. Speaker
requires the standard stock ACF, passed to MtkAudio/build.py with
`--stock-acf`. No parent build-list changes are needed.

The driver sets the DAI mode, connects both directions and enables PCM2
last. It verifies the fields and powers down on any failed check.
Disconnect clears PCM2 enable before dropping TX then RX, restores the
previous disabled mode and releases the ADC and output. A failed write
can have landed. The pending fields survive for retry and a failed enable
clear prevents a mode rewrite. Surprise removal seals AFE access and
allows only the separate codec shutdown. Cleanup cannot claim restoration
of inaccessible registers.

## Offline checks

Run `test-audio-config.py --linux-system-sanitizers` and
`test-audio-config.py --linux-system-thread-sanitizer` on the builder with
the optional stock ACF fixture. `SpeechPathTest` drives the actual output
sequences against modeled registers and injects transport and readback
failures. `AudioDuplexTest` exercises dispatch, authorization, route
ownership, microphone power, exclusion, jack change, rollback, sleep and
normal playback/capture after release. The WDK build checks compile and
link only. No device, line, modem command or real audio was used.
