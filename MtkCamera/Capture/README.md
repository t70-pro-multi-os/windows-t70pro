# MtkCamera.sys: camera capture driver

`MtkCamera.sys` is the AVStream capture driver for `ACPI\HANA67A9` (CAM0,
rear), `ACPI\HANA67AA` (CAM1, front), and `ACPI\HANA67B1` (CAM2, rear
auxiliary). Firmware reports the panel with a zero rotation in `_PLD`. The rear and
front streams are corrected clockwise and counterclockwise by 90°,
respectively, inside the software ISP as it writes NV12 or YUY2. The INF writes
`FSSensorOrientation` as a DWORD zero on all three global interfaces, so
Frame Server does not rotate the already corrected output. Rotation uses two
existing RGB scanlines and writes directly to the destination planes.
The camera hub provides RAW10 frames and owns the sensors, capture path and
flash. `../CameraIsp.c` processes those frames in software.

| File | Role |
| --- | --- |
| `CaptureCore.h`, `CaptureCore.c` | Portable core: output sizes, layouts, pacing, timestamps, AE/AWB loop, still and flash state machine, hub client lifetime. No kernel dependencies. |
| `CaptureCoreTest.c` | Host test of sizes, layouts and the core against an emulated hub (ASan/UBSan). |
| `Capture.h` | Private declarations shared by the KS glue. |
| `Driver.c` | Device: hub discovery and attach, PnP notifications, frame worker thread, hub side of the core's ops. |
| `Filter.c` | KS objects: descriptors, format parsing and intersection, properties, pin queues. |
| `MtkCamera.inf` | Camera-class package for the three hardware IDs. |
| `build.py` | Capture and ISP host tests, kernel compile and link, image and INF checks, package output. |

## Build

```
python3 Windows/MtkCamera/Capture/build.py [--output-dir NEW_DIR]
```

The script runs the capture core and ISP host tests (both with
ASan/UBSan), compiles `Driver.c`, `Filter.c`, `CaptureCore.c` and
`../CameraIsp.c` with clang in cl mode (`/W4 /WX`, ARM64, `/kernel`)
through `../wdk.py`, links a WDM image against `ks.lib`
and `ksguid.lib` with `GsDriverEntry`, checks the PE flags and that the
image imports the AVStream, PnP and thread routines it relies on and nothing
from KMDF, and checks the INF against the package. With `--output-dir` the
directory receives `MtkCamera.sys`, `MtkCamera.inf` and `verification.json`
(imports, sizes, SHA-256). `../build.py` calls it the same way. The package
is unsigned; it is installed with test signing like the other drivers here.

## Formats

Formats come from the slot's streaming mode as the hub reports it
(`MTK_CAMERA_SENSOR_INFO`), so the filter factory is created only after the
first successful hub query. The rear and front outputs are landscape after
the ISP applies their mounting correction; the auxiliary endpoint remains
unrotated. The standard hub supplies the rear OV13855 as a 1536x1568
window at sensor X=288 with a 1920-byte RAW10 pitch. The 1176x1568 standard
crop starts at sensor X=468 and the 882x1568 widescreen crop at sensor
X=614. These output crops also work with the earlier 1280-column hub.
Sizes are listed in corrected output coordinates:

* the largest centred 4:3 window, read 1:1 after exchanging the render axes
  for a rotated stream (the 1632x1224 front mode publishes 1216x912);
* 1920x1080 when the centred 16:9 crop can supply it;
* 1280x960, 1280x720, 640x480 and 640x360 when their correctly oriented crop
  can supply them without upscaling;
* a largest native widescreen size when a rotated sensor cannot supply the
  standard 720p output.

The ISP maps each corrected output pixel directly to the Bayer crop and
writes into the caller's NV12 or YUY2 buffer. NV12 chroma is formed from the
correct destination 2x2 block. YUY2 chroma is formed from each pair of
corrected horizontal output pixels. No intermediate frame or stretch is used.

Each size is offered as NV12 and YUY2, first as `KS_DATARANGE_VIDEO`
(`KS_VIDEOINFOHEADER`), then as `KS_DATARANGE_VIDEO2`
(`KS_VIDEOINFOHEADER2`, progressive, picture aspect 4:3 or 16:9), the way
`usbvideo.sys` lists both. `biWidth`, `biHeight`, picture aspect,
`biSizeImage`, sample size, pitch and buffer layout describe the corrected
output. A connection format may set `rcTarget` at the origin and a wider
`biWidth`; then `biWidth` is the row pitch and the stride padding is left
untouched.

## Pins and streaming

The filter has a capture pin (`PINNAME_VIDEO_CAPTURE`, one instance,
required) and a still pin (`PINNAME_VIDEO_STILL`, one instance, optional),
both `KSPIN_FLAG_PROCESS_IN_RUN_STATE_ONLY`, with framing set to the format's
frame size as a preference only. Each pin kind is exclusive across filter
instances of the device.

Pins follow the clone pattern of the [avshws sample][avshws]
([KsStreamPointerClone][clone]): the pin's Process callback, which AVStream
serialises, clones each locked leading-edge frame into a small per-pin
queue and advances the leading edge; a system worker thread fills clones
and deletes them, which completes the frames. When the queue is full,
Process returns `STATUS_PENDING` and the worker calls
`KsPinAttemptProcessing` once it frees a slot. Buffers are mapped with
`KsStreamPointerGetMdl` and `MmGetSystemAddressForMdlSafe`
(`MdlMappingNoExecute`). Every completed frame carries `DataUsed`,
`PresentationTime`, `Duration` and, when the client's header has room for
it, `KS_FRAME_INFO` with the picture number and drop count
([KS_FRAME_INFO][frameinfo]). Leaving RUN, a reset and pin close return
held frames empty.

The hub's frame-ready callback arrives at `DISPATCH_LEVEL` from its DPC and
only sets an event. The worker then, at `PASSIVE_LEVEL`: acquires the newest
frame, computes statistics, runs AE (`SetExposure` when the exposure
changes) and AWB, converts into the next queued buffer of each running pin
honouring the KS stride, stamps it, and releases the frame. All of it is
integer arithmetic.

Timestamps come from the hub's `KeQueryPerformanceCounter` value at the
frame-done interrupt, converted to 100 ns and moved back one frame interval
to the start of exposure. With a reference clock on the pin
([KsPinGetReferenceClockInterface][clock]), the time is mapped onto that
clock by the age of the frame; without one, the QPC time is used as is,
the epoch Media Foundation uses for device timestamps.

The hub client is opened and started when the first pin leaves STOP,
stopped when the last pin returns to STOP, and closed when the last filter
closes. Device power-down stops it. On power-up, a still-active pin can
start once the hub enables its interrupt in D0; the hub then signals its
open clients and the frame worker starts the stream. The hub closes
streaming admission before disabling the interrupt. The last pin
stopping, suspension and hub removal cancel the deferred start.

## Stills, flash and torch

`PROPSETID_VIDCAP_VIDEOCONTROL` is a filter property set whose
`StreamIndex` is the pin id ([KSPROPERTY_VIDEOCONTROL_MODE][mode]). The
still pin reports `KS_VideoControlFlag_ExternalTriggerEnable` and
`KS_VideoControlFlag_Trigger`; setting `Trigger` latches one still, which
the next suitable frame fills on the still pin, the pull model described in
[Capturing Still Frames from a USB Camera][still].

On a slot the flash LED serves (`HasFlash`), the filter also implements
`KSPROPERTY_CAMERACONTROL_EXTENDED_FLASHMODE` (off, on, auto) and
`KSPROPERTY_CAMERACONTROL_EXTENDED_TORCHMODE` (off, on) at filter scope,
synchronously ([flash mode][flash], [torch mode][torch]); elsewhere they
are absent. A still with flash on, or with auto when the scene needs at
least 4x analog gain at the longest nominal exposure:

1. turns the LED on with `SetFlash(TRUE, FlashMaxMs)`; the hub turns it off
   after that pulse however the client behaves;
2. skips the two frames that may have rows exposed before the LED lit;
3. lets AE meter the lit frames and takes the first converged frame read
   out inside the pulse, or the last frame that still fits in it;
4. turns the LED off (or back to torch) and restores the exposure and white
   balance from before the flash.

A pulse too short to hold one lit frame is not used; a still whose buffer
arrives after the pulse is taken unlit once exposure recovers. Torch is
`SetFlash(TRUE, 0)` while the client runs; it is reapplied after each start
and goes off with Stop and Close.

## Colour near saturation

Both the binned and demosaiced paths feed white-balanced Q8 samples to
the same colour correction matrix. A saturated red or blue channel can
otherwise drive green down through the matrix's negative coefficients.
Clamp each product at the sensor white point before mixing channels.
For gains below one, the common near-white component approaches white
smoothly when all three source channels run out of headroom.

The host tests use the OV13855 and OV08D10 tuning and include a 20-level
exposure sweep, saturated white, actual magenta, gain changes, NV12 and
YUY2, and both YUV matrices.

### Colour at high-contrast edges

The unbinned path checks a five-row neighbourhood for an intensity
step on the same Bayer channel. When a red, green and blue measurement
support the same side of the step after white balance, it interpolates
from that side to avoid a false coloured fringe. At the crop boundary
it can check the next two rings for missing samples. Unmatched colours
keep their usual interpolation. Five cached rows are local to each
conversion. This correction targets colour introduced by demosaicing.
Calibrating a physical lens requires separate optical measurements.

### Front shadow bands

On the OV08D10 the two rotated CPU captures exhibited a repeating
20-column component in dark areas. Capture 0.1.0.9 estimates that
component on the corresponding sensor rows before demosaicing. It fits
one bias for each Bayer phase using low-contrast, dark runs after removing
the local brightness slope. Three of four quadrants must agree. It leaves
highlights intact, never changes the DMA data and keeps no correction or
image between frames. The test pattern at the 2048-byte pitch exercises
both the active window and the padding. Confirm the effect on real
scenes separately from the GPU's NV12-to-JPEG conversion.

## Hub connection and removal

`PostStart` registers for `GUID_DEVINTERFACE_MTK_CAMERA_HUB` arrivals with
existing interfaces included. Arrival only queues a work item, since
opening the device inside the callback can deadlock PnP ([device interface
change notification][ifnotify]). The work item opens the hub's interface,
sends `IRP_MN_QUERY_INTERFACE` for `GUID_MTK_CAMERA_HUB_INTERFACE_V1` to the
top of its stack ([IRP_MN_QUERY_INTERFACE][qi]), checks the returned
interface, queries the slot, registers for target device change
notification on the hub's file object, and then, holding the device mutex
as [KsCreateFilterFactory][factory] requires, creates the filter factory
under the reference string `GLOBAL` and enables its device classes.

Following [target device change notification][target]:

* `GUID_TARGET_DEVICE_QUERY_REMOVE` is refused while a pin is active;
  otherwise the driver stops and closes the hub client, dereferences the
  interface, closes the file object, keeps the registration and hides the
  filter.
* `GUID_TARGET_DEVICE_REMOVE_CANCELLED` drops the old registration and
  connects again.
* `GUID_TARGET_DEVICE_REMOVE_COMPLETE` (also sent after a surprise removal)
  disconnects, drops the registration and hides the filter.

While the hub is gone, pins keep their KS state but receive nothing, and
leaving STOP fails with `STATUS_DEVICE_NOT_CONNECTED`. A later arrival with
the same streaming mode brings the stream back; a different mode is refused,
because the published formats came from the old one.

## Locking

One `KMUTEX` per device serialises every call into the core and the hub.
A kernel mutex keeps the holder at `PASSIVE_LEVEL` with special kernel APCs
enabled, which the hub's synchronous I/O needs; a fast or guarded mutex
would not. AVStream's mutexes are always taken before it, never after: the
device mutex (held by AVStream around start, power and filter creation,
taken by the work item before the factory calls) and the filter control
mutex (held around pin and property callbacks) ([device mutex][devmutex]).
The worker thread takes only this mutex and the pin queue spin locks,
never an AVStream mutex, so a state change waiting in AVStream cannot
deadlock with it. Process takes only the pin queue spin lock.

## Host test

`CaptureCoreTest.c` drives the core against an emulated hub that renders
MIPI10 BGGR frames of flat, ramp and split scenes whose level follows the
programmed exposure two frames late, with an LED that lights frames fully
from the third after it turns on and honours its timeout. It checks:

* corrected landscape size lists for both rotation directions, crop bounds,
  the unchanged auxiliary sizes and malformed modes;
* NV12 and YUY2 rotation against directly rendered asymmetric frames,
  including chroma, padded pitches, buffer bounds and both Bayer scaling paths;
* layouts and strides, interval limits, QPC conversion, clock mapping,
  pacing;
* conversion byte for byte against a direct ISP conversion with stride
  padding untouched, and that crops keep the scene's layout and colour;
* AE convergence for dim, bright and too-dark scenes, request pacing, and
  that AWB brings grey to neutral;
* flash on, auto in bright and dark scenes, a pulse too short, a refused
  pulse, a late still, cancelling mid-flash, torch, and that exposure is
  restored afterwards;
* the order of Open, Start, Stop and Close, that no frame is held across
  Close or acquired outside Start and Stop, drop accounting, removal and
  return of the hub, and suspend and resume;
* hub failures: busy slot, refused start, acquire errors, a short frame,
  failing exposure writes, a buffer too small for the format.

## Not covered here

* Validation on the device; the KS glue is compiled and linked but has only
  been checked by review.
* Conversion is single-threaded; banding a frame across threads is not
  done.
* No digital gain, no metadata (`PINNAME_IMAGE`, photo sequence, frame
  metadata); the still pin is the UVC-style trigger only.
* Descriptors are built once; a hub that returns with a different streaming
  mode is refused rather than republished.

[yuv]: https://learn.microsoft.com/en-us/windows/win32/medfound/recommended-8-bit-yuv-formats-for-video-rendering
[avshws]: https://github.com/microsoft/Windows-driver-samples/tree/main/avstream/avshws
[clone]: https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/ks/nf-ks-ksstreampointerclone
[frameinfo]: https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/ksmedia/ns-ksmedia-tagks_frame_info
[clock]: https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/ks/nf-ks-kspingetreferenceclockinterface
[mode]: https://learn.microsoft.com/en-us/windows-hardware/drivers/stream/ksproperty-videocontrol-mode
[still]: https://learn.microsoft.com/en-us/windows-hardware/drivers/stream/capturing-still-frames-from-a-usb-camera
[flash]: https://learn.microsoft.com/en-us/windows-hardware/drivers/stream/ksproperty-cameracontrol-extended-flashmode
[torch]: https://learn.microsoft.com/en-us/windows-hardware/drivers/stream/ksproperty-cameracontrol-extended-torchmode
[ifnotify]: https://learn.microsoft.com/en-us/windows-hardware/drivers/kernel/using-pnp-device-interface-change-notification
[qi]: https://learn.microsoft.com/en-us/windows-hardware/drivers/kernel/irp-mn-query-interface
[factory]: https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/ks/nf-ks-kscreatefilterfactory
[target]: https://learn.microsoft.com/en-us/windows-hardware/drivers/kernel/using-pnp-target-device-change-notification
[devmutex]: https://learn.microsoft.com/en-us/windows-hardware/drivers/stream/device-mutex-in-avstream
