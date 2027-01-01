# MT6789 cameras for Windows

The rear, front and GC030A auxiliary sensors stream RAW10 over MIPI CSI-2.
SENINF and CAMSV write the raw frames into memory, and a software ISP turns
them into NV12 or YUY2 for the Windows camera stack.

## Hardware (stock device tree, imgsensor sources and vendor HAL)

| Slot | Candidates (probe order) | I2C (7-bit) | CSI | Clock |
|---|---|---|---|---|
| rear (`cam0`) | OV13B10 (`0x36`, `0x10`), OV13855 (`0x10`, `0x36`) | bus at `0x11eb2000` | port 1, 4 lanes | MCLK on GPIO128, CAMTG3 |
| front (`cam1`) | OV8856 (`0x21`, `0x36`), OV08D10 (`0x36`, `0x10`) | bus at `0x11eb1000` | port 0, 2 lanes | MCLK on GPIO126, CAMTG1 |
| rear auxiliary (`cam2`) | read GC6153 (`0x40`) and GC030A (`0x21`) chip IDs; GC030A streams VGA | I2C2 at `0x11eb0000` | port 2, one lane | GPIO129, CAMTG4 |

MtkCameraHub 0.2.0.2 binds the expanded CAMS resources under `ACPI\HANA67AF` and
supports the earlier `ACPI\HANA67AB` layout. The hub reads the two chip ID
registers, powers the sensor down again, and publishes `ACPI\HANA67B1` by
calling `C2PR` after probing a supported sensor and validating its mode.
The shipping GC6153-labeled initialization programs a 1600×1200 window and
leaves the MIPI data type and word count unspecified. The hub records the
GC6153 chip ID in diagnostics. A verified GC6153 streaming mode is still needed.

The primary cameras share AVDD, DVDD, DOVDD and AFVDD. The auxiliary camera
uses GPIO150 AVDD, GPIO151 DVDD and the common GPIO159 DOVDD. Each slot has
its own PDN and RST. The hub holds inactive sensors in power-down.

The power, identification, init, mode and stream sequences come from the
stock imgsensor sources. `Sensors/gen_sensor_tables.py` writes `sensors.json`,
`power_sequences.json` and one `<sensor>_tables.c` per sensor.
`gen_sensor_info.py` writes `SensorInfo.h`. Each `Sensors/<sensor>.c`
holds the model descriptor, power profile and exposure register writes.
`Sensors/gen_tuning.py --check` compares the D65 colour matrix and white
balance gains with the stock 3A tuning in `vendor/lib64/mt6789`. The flash
is the CP2155 that stock
`flashlights-cp2155.ko` drives with one enable line, GPIO154; the LM3643
node in the device tree has no stock driver.

## Capture path

A sensor owns its whole CSI port in D-PHY mode (`getCustomConfig` in
`libcameracustom.so`). Port n feeds SENINF and SENINF mux 2n. On updated
firmware camera mux 7 feeds CAMSV4 on IRQ 393, using the stock larger IMGO
FIFO for the four-lane rear stream. Firmware with IRQ 391 and the original
register window continues to use camera mux 5 and CAMSV2. IMGO writes
packed RAW10 to memory. The register values and their order come from the vendor libraries `libcam.halsensor.so`
(receiver) and `libimageio_plat_drv.so` (CAMSV); `CameraSoc.c` names the
function at each step. The sensor stays in standby while the receiver
resets its packet filters, loads PHY settings and attaches the checked route.
The hub clocks and resets CAMSV with interrupts and the viewfinder disabled.
It writes and reads back the raw geometry, resets the frame-buffer controller
and checks that the queue is empty. It programs the first image and header
addresses, commits the register bank and verifies both addresses. The queue
must still be empty when the hub issues the first submission command. Only a consistent controller state permits the viewfinder to open.
The sensor sends packets after that. The OV08D10 uses the board table's reset
writes and delays. Failed sensor stops retain rail and clock state for cleanup
before another slot may use the shared rails.

SENINF runs at 208 MHz (univpll_d6_d2). The stock preloader selects
286 MHz (npupll_ck), so the settle and trail counts are converted to
the same times. MtkCameraHub 0.1.3.7 reads three CSI termination trim
words from the firmware's CAMS.CTRM method before starting the PHY.
The method returns only the camera trim words from LK devinfo. Missing
or invalid calibration keeps the vendor defaults. Hub diagnostic event
14 reports the ACPI result and which CSI ports have a trim.

### CAM A/B

The stock G3D1 Android V1.08 Pass1 route goes through `NormalPipe`,
`CamIOPipe` and `CamPathPass1`. The paired Windows profile starts a
rear or auxiliary sensor on CAM A and the front sensor on CAM B. Each
engine has its own CSI route, CQ, interrupts and packed Bayer10 buffers.
The front and rear AVStream endpoints can run concurrently. The common
CAM parent and sensor supplies stay on while either engine needs them.
The sensor register tables remain in `Sensors/ov13855.c`,
`Sensors/ov08d10.c` and the other sensor-named files.

Firmware built with `T70_CAMERA_MAIN_ISP=1` assigns the RAW windows and
GSIV384/385 to `CAMS` under HID `HANA67D1`. Build its matching hub with
`python3 build.py --main-isp`. The paired hub INF uses version
`0.0.0.5` and is generated from the checked-in INF. The paired firmware
depends on `SPM0` for the V2 raw power lease and on `VCU0` for the camera
IOMMU lease. VCU owns the bank-2 page tables. The hub configures the
selected CAM LARB's IMGO and CQI ports and pins the frame and CQ pages
until DMA retirement and IOMMU invalidation have completed. The hub
identifies the sensors during PnP. It acquires the IOMMU lease and prepares
both engines' DMA buffers when the first stream starts, then reuses them.
The CAMSV profile also waits for the first stream to initialize buffers
when the firmware-reserved pool can hold the largest detected mode.

The default hub profile uses HANA67AB/HANA67AF. In that profile CISP
reserves the primary ISP resources and CAMS.CIRS describes them. In the
paired profile the same CIRS template is checked against the assigned
resources before any RAW register access. Event 20 records the
resource validation and the two interrupt numbers.

The front sensor delivers 1632×1224 with 2040 packed bytes in a line and
a 2048-byte pitch. The rear sensor delivers 2112×1568 with 2640 packed
bytes in a line and a 2688-byte pitch. TG uses pixels and lines. IMGO
uses a byte width and an independent pitch. CQ0 establishes the
initial register bank with the viewfinder closed. The hub publishes
a buffer only after an attributed start, Pass1 completion, IMGO
completion and an empty FBC. Uncertain DMA ownership requires a reset
before the backing memory can be released.

The host tests start the two sensors in both orders, receive frames
from both engines, and keep one stream running through a failed start,
stop and reset retry on the other. The tests also check that the two DMA
rings and command queues have disjoint backing. The capture tests apply
the front and rear mounts and all four client roll angles to the full RAW
geometry while the video and still pins are running.

### CAMSV DMA buffer lifetime

Hub 0.1.3.12 asked Windows for its ring at the first stream request.
After an R9 boot, both OV13855 and OV08D10 failed before the receiver
started. Event 10 recorded zero allocations, 2,510,848 bytes per buffer
and STATUS_INSUFFICIENT_RESOURCES on both slots. The allocator needs
physically contiguous memory below 4 GiB.

Hub 0.1.3.13 attempts the reservation during hardware preparation,
using the largest mode among the sensors it detected. One ring serves
all slots and stays allocated while the device is prepared, including
across idle D0 transitions and camera app exits. Each allocation covers
the image and its CAMSV frame header, rounded up to a page. Five buffers
are preferred. Four cover the active, armed, ready and
client-owned frames. An incomplete reservation is released without
failing device preparation. The first stream request still attempts
an allocation for the requested slot if no ring fits. Event 10 records
the requested bytes per buffer, slot and number allocated.

A stopped client can reuse a compatible ring. A larger mode waits for
client-held frames to be released, returning STATUS_DEVICE_BUSY on a
premature start. Close and D0 exit detach an idle ring allocated during
stream start under its spin lock, then free the pages outside the lock.
ReleaseHardware frees the reservation. A client-held frame survives Stop.
The DMA fence and frame cache maintenance remain in the capture path.

Hub 0.1.3.14 uses a firmware reservation when CAMS exposes the CDMA
method. The camera firmware allocates 16 MiB below 4 GiB as EFI reserved
memory, exposes it through the mainboard reservation device CDMR,
and returns the same fixed-memory resource from CDMA. The hub
checks the descriptor and rejects any intersection with physical
memory available to Windows before opening its cached mapping. This
gives the camera DMA a dedicated range throughout the boot. It sizes
the individual buffers for the detected modes, including space for
their frame headers. The standard hub's 1536×1568 rear and 1536×1224
front modes share a ring with five buffers of 3,014,656 bytes each.
A ring for the larger OV13B10 mode fits four buffers.

Event 15 records whether the hub mapped the firmware reservation and
how many bytes it mapped. Event 10 reports the ring. Older firmware
and invalid or unavailable reservations use the early and per-stream
Windows allocation paths. When hardware is released the driver unmaps
the region. Its physical pages belong to the firmware reservation.
Windows-allocated pages are returned only after CAMSV reset and writer
readback or both CAM power-off acknowledgements establish DMA retirement.

### Front RAW10 window

The OV08D10 and OV8856 modes transmit 1632×1224. Windows takes the
centred 1536 columns before packing to get 1920 bytes for both the
image row and the DMA pitch. The 48-column offset is Bayer-aligned.
The resulting 4:3 and wide Windows formats retain the same centre and
visible sensor crop after software rotation.

The supplied 1216×684 JPEG has a 10-column periodic stripe. A host
fixture reproduces that period when a reader uses a 2048-byte pitch for
2040-byte packed RAW10 rows. The same fixture with a 1920-byte image row
and pitch has zero periodic luma spread. The equal-pitch mode removes
this mismatch mechanism. The JPEG alone does not identify which stage
introduced the physical fault.

### Rear preview and orientation

On the G3D1 tablet, OV13855 still timed out on a first frame with hub
0.1.3.8, IRQ 393 and the larger FIFO selected. Both the SENINF and camera
mux measured 2112×1568. The programmed IMGO line was 2640 bytes and the
IMGO error interrupt had been gated. The snapshot alone does not identify
the internal hardware condition behind that fault.

Hub 0.1.3.9 retains the stock 2112×1568 sensor mode. CAMSV grabs columns
[416, 1696) before RAW10 packing. The 1280×1568 output has a 1600-byte
pitch. The maximal 1176×1568 and 882×1568 crops start at sensor X=468 and
614 as before. The raw image shrinks from 4,139,520 to 2,508,800 bytes,
and each buffer still reserves its own 64-byte header. Other modules keep
their sensor widths. The stock reference for the grab is MT6789
`libimageio_plat_drv.so`, SHA-256
`e28ed6e947005f31222a3faa4417d98494ba6084f22ddc264846f6056c6c56c2`,
`NORMALSV_TG_CTRL::_config` at 0x109f0c and `DMAO_NORMALSV_B::_config`
at 0x10ccd0. The narrower window is a Windows choice.

Testing 0.1.3.9 on the tablet still gave 11 completed, 11 discarded
and zero published OV13855 frames. The recorded mux size was 2112×1568,
the CSI packet counts were both 1569 and the timing generator measured
2112×1569. On hardware hub 0.1.3.10 still reported IMGO errors. Its
two-pixel path left the mux checker in four-pixel mode, reporting 4224
pixels instead of 2112. The one-line shift stalled the frame counter.

Hub 0.1.3.12 sets the checker to the same pixel mode as the receiver and
crops the full-width input at the SENINF mux before it reaches CAMSV.
The sensor window is unchanged. The stock
`libcam.halsensor.so` (SHA-256
`dad410bb820f4c18fce2dcac190a87a8f7c6d53dcb91cebb35bc215b8a1c140d`)
uses inclusive eight-pixel groups in setSeninfMuxCrop (0x5acc0)
and matches the checker mode in setCamMuxChkPixelMode (0x5b510).
For the OV13855 the mux takes groups 52 through 211. CAMSV receives
1280 columns and starts at column zero. Both the two-pixel path and
the existing single four-pixel retry start at row zero. A successful
mode is reused until reprobe. Every error-bearing frame is discarded.
On R9 the preserved two- and four-pixel snapshots show 1280×1568 at
both muxes and 1280×1569 at the timing generator. The later power-on
test failed earlier, at DMA allocation. A rear stream still needs
physical first-frame validation after the buffer change.

The current standard hub crops the OV13855 to [288, 1824) in SENINF.
CAMSV writes 1920-byte rows with a 1920-byte pitch in either pixel-clock
mode. The driver checks the crop after mux reset and reads back the DMA
geometry after committing the buffered registers, before submitting the
first frame. The sensor mode and public centered crops retain their
dimensions.

Testing 0.2.0.1 on the tablet still reported `SV_IMGO_ERR` on the rear with
`STATUS_TIMEOUT`. The snapshot showed the new 1920-byte layout applied with
1568 mux rows, both packet counters at 1569 and the timing generator at
1536x1569: the sensor delivers one leader line more than the 1568-row grab.
Hub 0.2.0.2 keeps the bus mode and the output geometry on that measured skew
and shifts the vertical grab to start on the second line through the existing
fenced restart. The shift is claimed only when the packet counters, the mux
raster and the timing generator all agree on Height + 1. A failed shifted
attempt restores row zero and the next open alternates the pixel mode as
before. A working shift is reused until reprobe, and every frame of a failed
start is still discarded.

The capture ISP corrects the sensor's installed angle when it builds the
YUV frame. ACPI records the front and back panel positions with zero
rotation, and the INF declares zero additional Frame Server rotation.
Windows Camera can use those panel positions, the device orientation
sensor and the current display angle for preview and capture orientation.
See [Windows camera orientation](https://learn.microsoft.com/windows-hardware/drivers/stream/camera-device-orientation)
and [MediaCapture orientation](https://learn.microsoft.com/windows/uwp/audio-video-camera/handle-device-orientation-with-mediacapture).

The AVStream filter also exposes CAMERACONTROL_ROLL for clients that
request output rotation directly. Its default is zero, with 90-degree
steps from -180 through +180. A request composes with the installed
angle and applies to both preview and stills. A running pin keeps its
negotiated dimensions and byte stride. A quarter-turn uses a centred
crop matching the output aspect, and a half-turn preserves the crop.

### CAMSV interrupt and frame recovery

On the T70 Pro tested in December 2026 the front sensor was OV08D10 and
the rear sensor OV13855. The watchdog dump for build 0.1.3.5 interrupted
the read of CAMSV2 INT_STATUS at 0x1c. The returned value was 0x10000
(SV_IMGO_ERR). This establishes the output fault at the interrupt, but
does not identify what caused the first failed DMA.

The ISR captures CAMSV status once, together with a timestamp and the
frame-buffer controller register. A FIFO passes those ordered records
to the DPC. A submitted address is tied to RCNT, and WCNT identifies
when it has retired. A frame reaches the client after the DPC can match
its address, retirement and clean software DONE. Refills are submitted
at the end of the ordered drain. Unresolved progress starts recovery.
A client-held frame retains its owner through stream shutdown.

On a level-triggered fault the ISR gates the affected bits. SOF and DONE
remain enabled, and a clean SOF restores the gated sources. Stop masks
the interrupt, fences the ISR and drains the frame DPC before resetting
CAMSV. The same retirement path handles a partially programmed start.

A clean frame cancels recovery. After 400 ms without a frame following
an IMGO output fault the hub may restart once at startup or once during
an active stream. Only the passive worker waits. A second stall ends the
stream with a timeout, and a new start has a fresh recovery budget. Event
13 identifies the error bits, with detail 0 at stop, 1 for startup retry
and 2 for live recovery. Event 18 identifies FIFO overflow, an unstable
hardware sample, an interrupt failure or unresolved DMA progress.
Event 19 records FBC after reset, before and after the first submit
command, and immediately before the viewfinder opens. Its four points
show where the hardware's submitted, retired and queued counts change.
First-start markers are tracked for each slot.
These paths have host coverage. Check live preview and switching after
installing the signed update and restarting Windows.

## Rear autofocus

MtkCameraHub 0.1.2.0 monitors rear focus from the PASSIVE_LEVEL capture
worker. It compares same-colour RAW10 sites in the centre of the frame, waits
two captured frames after each move, then selects the best of seven positions.
After a 30-frame hold, eight consecutive nonzero scores below 75% of the
reference trigger another scan. The original position is restored unless
the best score improves by more than 10%. A timed flash pauses movement.
A missing target or a failed move leaves image capture available and stops
further scanning for that stream. This is contrast-based reacquisition.
The thresholds are software choices pending optical tests on both modules.
The hub parks a used lens at code 128 before the sensor powers down.
MtkCameraHubDiag event 11 records the selected code or the failed move.

The vendor HAL's LensList_main maps sensor 0x560d42 to DW9714AF and 0xd855
to CN3969PAF. The stock mainaf.ko selects I2C8 addresses 0x0c and 0x0e
respectively. The stock image sensor power sequence owns AFVDD on GPIO156.
The board-specific identities come from these inputs:

- libcameracustom.lens.so SHA256 dc9858ca96a684c56020e5c3da191569cfc44f040b0998632f2cbd28acf9c870
- mainaf.ko SHA256 388d5a9dd4ea6fe08cb24ebec5dc1749c93b4a208567e53473f1c64b290ba254

Stage MtkCameraHub 0.1.1.2 before the seven-connection CAMS firmware.
The hub also accepts the five original connections for fixed-focus use.
Actuator population, mechanical range, settling time and optical results
require board validation.

## Drivers

Microsoft's camera driver model for a device without its own ISP driver is
an AVStream camera minidriver per camera, optionally followed by a Device
MFT. The MIPI camera model (separate sensor and ISP drivers joined by the
platform's ISP framework) needs the vendor ISP stack, which Windows does not
have here, so processing happens in the capture driver.

`MtkCameraHub.sys` (`Hub/`, KMDF, device `CAMS`) owns all
camera hardware. It maps camsys, larb13, SENINF, the cam sub-common, the
CSI PHY and the selected CAMSV port, holds the SPM0 CAM power lease
(`Windows/MtkSpm/CamPowerInterface.h`), opens the sensor I2C targets, the
slot GPIO lines and the MCLK pin-mux connections, probes the fitted slots and
keeps a ring of raw buffers. It publishes `GUID_DEVINTERFACE_MTK_CAMERA_HUB`
and serves `GUID_MTK_CAMERA_HUB_INTERFACE_V1` (`CameraHub.h`). One slot
streams at a time.

`MtkCamera.sys` (`Capture/`, AVStream) exposes the rear, front and auxiliary
endpoints to Windows Camera. It opens
its slot on the hub, converts each raw frame with the ISP core, runs auto
exposure and auto white balance, and drives the rear flash as torch and as
photo flash. ACPI `_PLD` identifies the panel. The capture driver corrects
the installation angle of the two main cameras.

## Portable cores

All hardware logic is OS-independent C with host tests:

| File | Role |
|---|---|
| `CameraSoc.c` | CAM power domain and clocks over the lease, CSI PHY, SENINF, camera mux, CAMSV and its buffer queue, interrupt decode, register snapshot |
| `CameraSensor.c` | sensor probe, power and stream sequencing, exposure limits and retry |
| `Sensors/<sensor>.c` | model descriptor, power profile and exposure register writes |
| `Sensors/<sensor>_tables.c` | stock-derived init, mode and stream register tables |
| `CameraHubCore.c` | slot ownership, start and stop, the raw buffer ring that follows the frame and buffer counters of CAMSV, exposure delay bookkeeping, flash line |
| `CameraIsp.c` | black level, white balance, colour matrix, gamma, binning or demosaic, NV12 and YUY2 |
| `Capture/CaptureCore.c` | output formats and sizes, frame pacing, AE and AWB loop, stills and flash sequencing |

`CameraSocModel.h` is the emulated register model the SoC and hub driver
tests share; `Hub/Tests/` runs `Hub/Driver.c` against stand-ins for KMDF,
the Resource Hub targets and the SPM lease.

## Build and test

    python3 Windows/MtkCamera/build.py [--output-dir ~/out/woa-drivers-camera]

runs the ISP, SoC, sensor, hub core and hub driver host tests (ASan and
UBSan), checks that `SensorInfo.h` regenerates unchanged and that the
record decoder matches `Hub/HubDiag.h`, then compiles and links the hub as
a KMDF 1.33 driver against the pinned WDK and checks its PE flags, imports
and framework bind information. `Capture/build.py` does the same for the
capture driver. With `--output-dir`, each driver's INF-listed files go to
`<output-dir>/<Driver>/`, unsigned, with `verification.json`.

### Synthetic camera-to-JPEG test

The ARM64 Windows guest checks the OV08D10 software pipeline with an
artificial BGGR scene. It uses the camera ISP source, the two Direct3D
DLLs from the graphics ZIP and a separate WARP control. All image data
stays in memory. No tablet, camera access or driver installation is
needed.

On the builder, use the ARM64 toolchain prepared for the graphics
repository (see its `RECOVERY.md`). Keep test binaries under its output
directory.

    python3 -B Windows/MtkCamera/Tests/verify-photo.py build \
        --toolchain "$HOME/work/mesa-umd/toolchain" --out "$HOME/out/mesa-umd/tests"

On the Mac, use the base made by [VirtualPc](../Tests/VirtualPc/README.md).
Set `out` to the mounted builder output directory, `base` to the original
`base.qcow2` and `kit` to the signed graphics ZIP. The test writes only
to a disposable overlay and verifies the two DLLs against the ZIP index.

    python3 -B Windows/MtkCamera/Tests/verify-photo.py run \
        --base "$base" --probe "$out/mesa-umd/tests/CameraPhoto.dll" --kit "$kit"

The first pass leaves a known 20-row shadow ripple uncorrected. The next
two apply the correction and upload the same 1216x684 NV12 data with
a padded source pitch, first with no box, then with an explicit full
destination box. The test checks every Y and UV byte before compression
and measures brightness variation, edge colour, contrast and green
samples after decoding the in-memory JPEG. Graphics 124 loses all 415872
UV bytes in the boxed pass. Graphics 128 matches WARP in all three passes.
The guest cannot verify sensor timing, optical quality or physical Mali
rendering.

### Front RAW and output brightness measurement

Capture 0.1.0.10 accepts `MtkCameraRawLumaDiagEnable=1` (REG_DWORD) under
the front camera's Device Parameters key. The next successful front
stream consumes the opt-in. When an OV08D10 crop maps sensor rows to
the output at one-to-one scale, it compares the 20- and 10-position RAW
and output luma components in source-row order at any rotation on up
to six frames. The
latest report is the REG_BINARY value `MtkCameraRawLumaDiagData` in that
key. It contains numeric components, geometry and exposure metadata,
with no image data. Leave preview active long enough to produce at
least three samples. Use one scene with steady illumination and a
covered-lens sample to distinguish lighting modulation from a fixed
sensor or readout pattern.

    decode-camera-diag.py --raw-luma front.txt

Here `front.txt` holds the report as hex or the output of querying
that one registry value. The two amplitudes are in their respective
RAW and luma code units. Compare the period and phase across frames
and conditions.

## Diagnostics

The hub writes REG_BINARY `MtkCameraHubDiag` under the CAMS device's
Device Parameters key at lifecycle and start-stage boundaries. Each stage
record is written before its hardware access. The registry persists the
records through its normal lazy writer:

    reg query "HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\HANA67AF\0\Device Parameters" /v MtkCameraHubDiag > camera.txt
    Platforms/Teclast/t70proPkg/Tools/decode-camera-diag.py camera.txt

The decoder accepts the original two-slot records from HANA67AB as well.

A start that fails with the camera powered also leaves REG_BINARY
`MtkCameraHubRegisters` in the same key: the capture registers before power
down as physical address/value pairs (`MtkCamSocSnapshot`). The original
58 pairs stay in place. Hub 0.1.3.12 appends the mux crop, checker,
VC/DT and two TG status registers. Each snapshot has 63 pairs. An
unsuccessful restart preserves the initial attempt after the final
snapshot in the same value. Check the first half for the most recent
registers. Successful frames generate no register snapshots.

`MtkCameraHubDmaFault` records the first IMGO interrupt of each failed
first-frame attempt. It stores timing and buffer-control registers from
the first fault, so a repeated assertion near shutdown cannot replace
the original values. The record contains two attempts in chronological
order, a boot-relative timestamp and the start count. Event 16 records
the two measured sizes on the first good stream of each slot, so the
timing-generator line count can be compared with a stream that works.
For OV13855, event 17 reports changes to a marker in the unused DMA
padding after the image and frame header. It checks for an out-of-span
write after a failed attempt and hardware stop. The marker and its
counter contain no pixel values. The raw interrupt
status comes from the same read that acknowledged the interrupt.

## Physical checks

- which sensor each slot carries;
- the bit order of packed RAW10: low bits first, as MediaTek documents it for
  its ISP (`pixfmt-mtisp-sbggr10.rst`, linux-media, 19 December 2019), but not
  yet seen from CAMSV;
- the CAMSV interrupt trigger mode, and when its frame counter and buffer
  count move (the host tests cover both ends of a frame);
- colour and exposure against stock, and the CP2155 on one enable line.

## Not done

GC6153 stream format, auxiliary module population and rotation, user-selectable
focus controls, OTP calibration, lens shading,
full-resolution still modes, and the MediaTek hardware ISP and JPEG paths
require further work.
