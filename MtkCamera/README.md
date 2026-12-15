# MT6789 cameras for Windows

The rear and front cameras and the rear flash LED, without the vendor HAL
or the MediaTek ISP: the sensors stream RAW10 over MIPI CSI-2, SENINF and a
CAMSV engine write the raw frames into memory, and a software ISP turns
them into NV12 or YUY2 for the Windows camera stack.

## Hardware (stock device tree, imgsensor sources and vendor HAL)

| Slot | Candidates (probe order) | I2C (7-bit) | CSI | Clock |
|---|---|---|---|---|
| rear (`cam0`) | OV13B10 (`0x36`, `0x10`), OV13855 (`0x10`, `0x36`) | bus at `0x11eb2000` | 4 lanes | MCLK on GPIO128, CAMTG3 |
| front (`cam1`) | OV8856 (`0x21`, `0x36`), OV08D10 (`0x36`, `0x10`) | bus at `0x11eb1000` | 2 lanes | MCLK on GPIO126, CAMTG1 |

The auxiliary slot in the stock tree uses I2C2 at `0x11eb0000`. MtkI2c
0.1.4.3 supports its controller and GPIO134/135. The DT lists GC6153
and GC030A candidates. Sensor population and CSI routing remain unverified,
so CAMS leaves the slot unpowered and exposes only the two endpoints above.

The supplies (AVDD, DVDD, DOVDD, AFVDD) are GPIO-switched and shared by
both slots; each slot has its own PDN and RST. The power, identification,
init, mode and stream sequences come from the stock imgsensor driver
sources: `Sensors/gen_sensor_tables.py` writes `sensors.json`,
`power_sequences.json` and `MtkSensorTables.c`, and `gen_sensor_info.py`
writes `SensorInfo.h`. The D65 colour matrix and white balance gain of each
sensor come from the stock 3A tuning libraries (`vendor/lib64/tuning`);
`Sensors/gen_tuning.py` prints them and with `--check` compares them with
`CameraSensor.c`. The flash is the CP2155 that stock
`flashlights-cp2155.ko` drives with one enable line, GPIO154; the LM3643
node in the device tree has no stock driver.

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

`MtkCameraHub.sys` (`Hub/`, KMDF, `ACPI\HANA67AB`, device `CAMS`) owns all
camera hardware. It maps camsys, larb13, SENINF, the cam sub-common, the
CSI PHY and CAMSV2..4, holds the SPM0 CAM power lease
(`Windows/MtkSpm/CamPowerInterface.h`), opens the sensor I2C targets, the
slot GPIO lines and the MCLK pin-mux connections, probes both slots and
keeps a ring of raw buffers. It publishes `GUID_DEVINTERFACE_MTK_CAMERA_HUB`
and serves `GUID_MTK_CAMERA_HUB_INTERFACE_V1` (`CameraHub.h`). One slot
streams at a time.

`MtkCamera.sys` (`Capture/`, AVStream, `ACPI\HANA67A9` rear and
`ACPI\HANA67AA` front) is the camera the Windows Camera app sees. It opens
its slot on the hub, converts each raw frame with the ISP core, runs auto
exposure and auto white balance, and drives the rear flash as torch and as
photo flash. The panel and rotation of each camera come from its ACPI
`_PLD`.

## Portable cores

All hardware logic is OS-independent C with host tests:

| File | Role |
|---|---|
| `CameraSoc.c` | CAM power domain and clocks over the lease, SENINF, CSI PHY, camera mux, CAMSV and IMGO, route signal check, interrupt decode |
| `CameraSensor.c` | sensor power sequences, ID probe, init, mode and stream tables, exposure and gain |
| `CameraHubCore.c` | slot ownership, start and stop, first-use calibration of CSI route, camera mux and IMGO layout, the raw buffer ring fed by SOF and DONE, exposure delay bookkeeping, flash line |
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

## Diagnostics

The hub writes REG_BINARY `MtkCameraHubDiag` under the CAMS device's
Device Parameters key, flushed before each start stage is entered, so a
hang leaves the stage it hung in:

    reg query "HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\HANA67AB\0\Device Parameters" /v MtkCameraHubDiag > camera.txt
    Platforms/Teclast/t70proPkg/Tools/decode-camera-diag.py camera.txt

## Confirmed only on the device

- which sensor each slot carries, and the front CSI half;
- the camera mux feeding CAMSV2 and the IMGO layout (found by the first
  start and kept in the hub record);
- the bit order of CAMSV packed RAW10 (`MtkIspRawPacked10` assumed);
- the CAMSV2 interrupt trigger mode;
- colour and exposure against stock, and the CP2155 on one enable line.

## Not done

User-selectable focus controls, the third `cam2` slot of the stock device
tree (GC6153 and GC030A candidates, absent from the stock HAL metadata),
OTP calibration, lens shading, full-resolution still modes, and the
MediaTek hardware ISP and JPEG paths.
