# T70 Pro full-package diagnostic verification

Scope: the 32 INF packages in the signed full Windows kit, not the
eight-package update. Microsoft TPM is tracked separately. An entry below
is not a completion mark. Capturing package identity and PnP status is not a
substitute for a driver's first failing phase and exact return status.

Acceptance for each package: pin installed INF/SYS (or DLL/EXE and service
identity); trigger one success and one controlled failure; show the first
failure, raw status and cleanup status in a bounded, read-only report for the
same boot. Distinguish absent, unsupported, unhealthy and stale rather than
printing all four as missing. Do not write registry telemetry at elevated
IRQL or under device locks; never export frame, file, packet, key, or identity
payloads. Keep storage boot paths and HAL initialization non-blocking.

| Package | Evidence path or verified gap |
|---|---|
| EmuTpmNv | ACPI HANA67C0 NV sync metadata; do not read slot contents. Test save/refuse/error without touching the TPM device. |
| HimaxTouch | Service HmDiag frame/timing counters; decode and verify poll resume and repeated-I/O failure. |
| MtkAudio | WDM phase/scalar and MtkRenderDiag; check render, capture, codec and amp rollback separately. |
| MtkBattery | BAT0 sample and Busy records; OTP=1 reproduced. Small Busy record is an older snapshot than some sample counters. |
| MtkBtif | BTIF stage/vendor bytes plus CONN acquire denial reason in .18; need same-boot failure capture. |
| MtkButtons | Buttons blob; verify sample/retry/IRQ source and sleep wake results. |
| MtkCamera | Capture lifecycle trace; offline first DMA/stop failure and cleanup not yet demonstrated. |
| MtkCameraHub | Hub record; validate record and per-sensor source against a controlled child start failure. |
| MtkConn | Attempt guard plus PMIC stage and .18 radio lease denial; guard A/B reproduced. Need physical cold boot. |
| MtkCpu | DeepIdle policy/guard values and pages, and DvfsRecord; separately capture observed HAL state where supported. |
| MtkFm | UMDF debugger and persisted fields (`MtkFm` below Device Parameters, collected as "FM, GNSS and sensor driver records"); verify physical tuner startup failure/route, not just audio endpoint visibility. |
| MtkGnss | UMDF debugger and persisted fields (`MtkGnss`, same section); verify a fabricated framework request failure, no location payload. |
| MtkGpio | Service MtkGpioDiag counter record; validate boot timestamp, interrupt masking and resume path. |
| MtkI2c | 0.1.4.5 separate per-instance D0 entry/exit success/failure records, including raw IRDY/IRCK/IRRS status and clock. Confirm on target. |
| MtkMdm | Detailed DPMAIF/boot stage, SMEM reason only in new modem candidate; verify failed mapping versus modem boot. |
| MtkPmicWake | 0.1.0.4 bounded arm/ack/quarantine/provider records, including release and remaining mask; unobserved slots omitted, no timestamps. Confirm on target. |
| MtkSd | Service init, slot and I/O records; verify failure during boot and restore with active storage. |
| MtkSensors | UMDF debugger and `MtkSensorsDiag` (`MtkSensors`, same section, without the calibration values); verify readiness, worker shutdown and preservation through suspend. |
| MtkSpm | SoC power record; verify PRM acquisition, operation and cleanup status separately. |
| MtkSystTimer | HAL extension registration and DLL; boot-sequenced SIDG raw timer evidence is not exported by ordinary service enumeration. |
| MtkThermal | 0.1.6.2 AUXADC and LVTS D0 transitions, original ACPI failure and cleanup status; failed I/O sampling after successful D0 is separate and not captured here. |
| MtkUfs | StorPort adapter MtkFindAdapter, MtkInit, MtkIo; confirm actual Windows path and decoding without extra I/O. |
| MtkUfsPower | 0.2.6.3 System event preserves first failed lower IRP, miniport, PRM, preflight/rollback and restore phases per operation; verify event persistence on target. |
| MtkUsb | MtkUsb service boot/power and bounded Type-C diagnostics; no payloads. Verify loaded host alias. |
| MtkUsbConnector | Separately built SYS from host source; own service diagnostics and role state. |
| MtkUsbFunction | UFX lifecycle debugger; needs offline lease, peer-ready mask, core init and release outcomes. |
| MtkUsbMtp | T70UsbMtp Win32 service, not a kernel service; needs bounded offline open/setup/teardown without files or paths. |
| MtkUsbRole | URS role records for route, park, drain, and D0 transition/cleanup with separate success/failure keys. Offline collector marks records potentially stale; verify Windows target. |
| MtkUsbUrsHost | Same SYS as MtkUsb in archived kit; same diagnostic path, separate INF and service identity. |
| MtkWlan | WLAN front stage/blob plus CONN acquire denial in .18; local early refusal remains distinct. |
| maliwddm | External WDDM probe journal and 16 KiB Mt6789Record; archived SYS provenance is not proof of installed execution. |
| mtkvcu | External VCU 16 KiB Mt6789Record; verify active binary and initialization/IOMMU stage from actual report. |

Microsoft TPM: collect its PnP status and TPM/TPM-WMI events; HANA67C0 is a
different device. A successful NV snapshot does not prove CRB command startup.

`Setup/WoaUpdate/Collect-T70Debug.ps1` and `T70-Collect-WoA-Full-Diagnostics.cmd`
export every value named `Mtk*` except identities, so a new record in a device
key needs no change there. A new service key goes into the full collector's
`$serviceDiagnostics`. `test-collect-records.py [path to pwsh]` runs both on a
mocked registry with the value names of the driver sources.

Offline collector coverage is not yet a 32/32 runtime result. Pin and validate
collected records with controlled tests and a Windows report before closing
a row. Preserve the separate known-good EFI and do not require test signing or
driver installation merely to run a read-only collector.

## T70 runtime checks on Windows

Build the standalone diagnostics on the Linux builder from the Windows checkout.
The SDK and static CRT come from `prepare-toolchain.py`.

```sh
python3 -B Tools/build-checks.py --output-dir "$HOME/out/t70-tpm" --emulated
```

Open `T70DeviceCheck.exe` and select 새로 고침 for a summary of device
problem codes and driver versions. The window shows SD removal policy and
latency, CPU parking and load, board and chip temperatures, and D3D11 and
Direct2D device creation. Temperature reads require an administrator token
when the thermal driver's device ACL restricts access. 결과 복사 copies the
displayed report. The optional `--report PATH` writes a new UTF-8 text file
and returns exit code 2 if the file already exists.

Select **잔랙 15초 측정** and repeat the action that stutters. The program
samples the Windows volume four times per second for 15 seconds.
Compare the largest 250 ms interval average with the one-second average
and the DWM, CPU, DPC, interrupt, available RAM and page-read columns
on the same row. A peak represents an interval average. A star indicates
a missing sample. An idle interval is reported separately from a failed
counter read. The SD driver record is a saved snapshot. From MtkSd
0.2.15.18, it includes the number of writes taking at least one second and
the longest successful write completed without recovery. Its setup, DMA,
automatic stop and DAT0 busy times refer to that single transfer. They
include host scheduling time and do not establish a fault in the card.
See [SD timing](../MtkSd/README.md) for the record layout.

With MtkUsb 0.3.14.23 or later the check also reads host counters at
both ends of the measurement. Worker time includes waits. A missing
controller, access denial or incompatible driver leaves the other
measurements usable. No packet contents are requested.

The GUI keeps results in memory until the next measurement or exit.
Use 결과 복사 to copy them. The optional command
`T70DeviceCheck.exe --stutter-report PATH` creates a new UTF-8 file.
Both modes stop automatically. No tracing service is installed.

Run `Check-T70.cmd` from the output folder on the local Windows desktop.
It runs all four programs and records their exit codes, selected GPU settings
and the disk roles in `T70Checks.txt`. The script exits with 1 if any check
is unconfirmed. Each program writes a separate report next to the executable.
Use a writable folder on the SD card. No driver installation, TPM provisioning, firmware update or
registry edits are part of these checks. `Checks.sha256` covers the files of each diagnostic release. The CPU,
display and media launchers are separate optional tools. The CPU and display
collectors may ask for elevation to read the driver counters.

### Rear camera preference

On the T70 Pro, run `Diagnostics\Set-T70RearCamera.cmd` as administrator to
set `HANA67A9` as the default video camera interface. The tool requires exactly
one active rear interface served by MtkCamera. It uses Windows SetupAPI and
reads the default back from a new device information set. For a status check
run `T70CameraPreference.exe --status`. Use `--front` to select the integrated
front camera again. Apps that store or explicitly select a camera use their
own settings, including the Change Camera control in Windows Camera.

[Windows device interface preference](https://learn.microsoft.com/en-us/windows/win32/api/setupapi/nf-setupapi-setupdisetdeviceinterfacedefault)

`T70Checks.txt` includes `SDBootAndReadOnlyUFS` and the result of
[Win32_Tpm.IsReadyInformation](https://learn.microsoft.com/en-us/windows/win32/secprov/win32-tpm-isreadyinformation).
The readiness query requires local administrator rights. Without them the
script may report readiness as unavailable, even with a successful TBS query.
Consult the individual report before interpreting the result. No call to
clear or initialize the TPM is made.

* `T70TpmCheck.exe` checks `MSFT0101` and `HANA67C0`, their problem codes,
  resource ranges, TPM2 and PRMT entries, NV save counters and a public TPM
  manufacturer query through TBS. The emulated manufacturer is `0x454D5520`.
  Neither the key material nor the NV files are collected. `T70CheckMask`
  sums the failed checks. Bit values 1, 4 and 8 indicate a TBS/manufacturer,
  TPM2 or PRMT failure respectively. Values 16 and 32 identify a missing or
  stopped TPM device or NV helper, 64 an unknown or unsuccessful save state.
  Exit code 2 means the report could not be written.
* `T70GraphicsCheck.exe` tests native ARM64. With `--emulated` the build also
  produces `T70GraphicsCheck-x64.exe` and `T70GraphicsCheck-x86.exe`. Run all
  three from the tablet's local Windows desktop. Each process architecture has
  its own Mali DLL and a separate report. A remote session or system service
  does not establish that the local display uses the Mali driver.
* `Collect-T70Display.ps1` records `RamMb`, `FwGpuSegment` and `SegmentMb`
  from the miniport trace when available. Firmware choice 0 leaves the
  registry setting in control, 1 requests automatic sizing and 1024, 1536
  or 2048 specify a limit in MiB. The active limit and DXGI shared system
  memory describe different quantities.

Each graphics API runs in a fresh process. The check uses off-screen surfaces
and a window of 32 by 32 pixels, which is on the desktop for a moment where a
program's window is tested. It records HRESULTs, loaded DLLs, exported adapter
entry points, and mismatch counts for a 32 by 32 red target with a blue square.
`UnconfirmedMask` adds the bits for the paths that could not be confirmed.

The `draw` lines are that same picture made in the ways programs draw it. A
line that does not end in `ok` names the step, the HRESULT or the first wrong
pixel. The expected pixels are those of Microsoft's software renderer
(`Tests/VirtualPc/verify-graphics.py`), but for the YUY2 conversion, which it
does not offer: BT.601 in studio range. On the Mali a step that is not offered
counts as unconfirmed.

Unlock the desktop first. While it is locked (`desktopLocked=1`), Windows
itself refuses a DirectDraw surface and a Direct3D 9 device, and the report
looks like that of a broken driver.

| Bit | Path | Required evidence |
|---|---|---|
| 1 | DirectDraw 7 | Driver BLT capability, two video-memory surfaces and a matching copy; color fill, color key, stretch and a copy to a window; Direct3D 7 in the x86 check |
| 2 | Direct3D 9 | HAL device with hardware vertex processing and matching render-target readback; drawing with fixed function and shaders 2.0 and 3.0, textures, dynamic buffers, depth, stencil, blending, multisampling, YUY2, an occlusion query and Present; surfaces shared between Direct3D 9Ex and 11, and 9Ex flips |
| 4 | Direct2D | D3D11 hardware device, D2D hardware target and matching DXGI texture readback |
| 8 | Direct3D 12 | Hardware device that is still there after the last step; clears, triangles, vertex and index buffers, a texture from a copy queue, depth, stencil, blending, 4x multisampling, a compute shader, an indirect draw with an occlusion query and Present; textures shared with Direct3D 11 in both directions |

All four paths also require the corresponding Mali DLL and the appropriate
adapter entry point. A software adapter can produce correct pixels. This test
does not count physical GPU jobs or prove that every operation ran in hardware.
A missing report, an application failure, or a timeout needs investigation.

### CPU sampling

Run `Collect-T70Cpu.cmd` on the local desktop. The signed CPFM and NTC0
interfaces require administrator read access. The collector samples parking,
the selected frequency for each cluster, the board thermistor and the peak
SoC temperature once a second. A separate worker uses one language-neutral
[PDH query](https://learn.microsoft.com/en-us/windows/win32/api/pdh/nf-pdh-pdhaddenglishcounterw)
for processor time, utility, Windows-reported frequency, limits, interrupts
and DPC time. The PDH timestamp is recorded separately. Missing counters
are printed as `?`. They do not stall the controller and thermal samples.

### Protected video in Microsoft Edge

`Test-T70Media.cmd` runs the opt-in `-PlaySamples` mode. It opens a local
Edge test window and uses Shaka Player 4.16.12 with a pinned integrity
digest from Google's CDN. The player requests temporary playback sessions
for the public [Shaka demo](https://github.com/shaka-project/shaka-player/blob/main/demo/common/assets.js)
and Microsoft [PlayReady CENC](https://learn.microsoft.com/en-us/playready/advanced/testcontent/playready-2x-test-content)
and [CBCS](https://learn.microsoft.com/en-us/playready/advanced/testcontent/playready-4x-test-content)
streams. It requests only the video tracks. AAC is a capability check.
Leave the window visible until all tests finish. There is no Netflix sign-in
or account access. The browser's CDM handles licensing directly with the
demo providers. Local reports contain no media samples, license messages
or DRM identifiers. Running the PowerShell file without `-PlaySamples` limits
the test to platform and browser capabilities.

Pass a JSON configuration path to `Test-T70Media.cmd` to play an
authorized encrypted DASH video through Edge's CDM. PowerShell callers
can use `Test-T70Media.ps1 -PlaybackConfig <path>`. The configuration contains the
manifest and license URLs, the requested key system and the video MIME type.

```json
{
  "manifestUri": "https://media.example.com/video.mpd",
  "licenseUri": "https://license.example.com/playready",
  "keySystem": "PlayReady",
  "videoContentType": "video/mp4; codecs=\"avc1.640028\"",
  "encryptionScheme": "cenc",
  "requireHardware": true
}
```

Use `PlayReady` or `Widevine`. The optional encryption scheme is `cenc`
or `cbcs`. If DASH segments use another HTTPS origin, list it in the
optional `mediaOrigins` array. The player sends license requests directly
to the configured endpoint using the requested CDM. It reports an encrypted
stream with usable keys and presented video frames. The report omits URLs,
license messages and key identifiers.

`requireHardware` requests PlayReady SL3000 or Widevine HW_SECURE_ALL.
If the selected browser and device cannot offer that mode, the preflight
ends before requesting a license. With that field omitted, the content
provider's license policy determines the acceptable protection level.

A sample pass requires an active encrypted stream at the selected track width, an
updated session for the expected DRM system, attached MediaKeys, at least
six seconds of playback and at least 30 presented frames. Edge may report a
different display width due to pixel aspect ratio. A usable license by itself
does not prove that a frame was decoded. Exit 1 means partial success, 2 means
no successful playback or an incomplete browser test. `Mali.CI3002` counts
Code Integrity page-hash errors for the Mali Direct3D DLLs in the test window.
An unavailable log is not equivalent to a zero count.

Widevine, software PlayReady and hardware PlayReady have distinct requirements.
The Windows driver does not claim a hardware-protected decoder, SL3000 or
certification. The results describe these samples only. A streaming service
selects its own DRM system, codec, resolution and output protection policy.

For the Windows interfaces see [DirectDraw capabilities](https://learn.microsoft.com/en-us/windows/win32/api/ddraw/nf-ddraw-idirectdraw7-getcaps)
and [Direct3D 9 readback](https://learn.microsoft.com/en-us/windows/win32/api/d3d9/nf-d3d9-idirect3ddevice9-getrendertargetdata).
