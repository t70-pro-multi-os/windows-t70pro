# MT6789 SCP sensor hub (Windows)

`MtkSensors.dll` is a UMDF 2.33 SensorsCx driver for ACPI `HANA67A0`
(`\_SB.SNS0`). Every sensor of the stock build runs on the SCP (the
tinysys sensor hub): accelerometer and gyroscope, magnetometer, ambient
light and proximity, and the hub's fusion and step outputs. The AP only
speaks the stock sensorhub protocol; it never touches the sensor buses.

Firmware (`Platforms/Teclast/t70proPkg/Drivers/ScpBootDxe`) starts the SCP
the way stock Linux does and publishes a handoff record; `SNS0._STA` reports
the device only when that record is complete.

## Resources (SNS0 `_CRS`, in this order)

1. SCP cfgreg page (`0x10724000`, 4 KiB); `+0x94` is written after every
   received mailbox message, as the stock mailbox driver does.
2. Mailbox 2 (`0x107FD000`, `0x110` bytes): control out pin 0, notify out
   pin 8, acknowledgement in pin 13, notify in pin 14, set `+0x100`,
   clear `+0x10C`.
3. The data ring (scp_share payload 2, 1 MiB).
4. The auxiliary payloads (scp_share 8..12: super data, list, debug,
   custom write, custom read).
5. The mailbox 2 interrupt, GSIV502 level high. SNS0 describes the
   interrupt as exclusive and wake-capable for S0 idle. The driver also
   accepts earlier firmware's ordinary interrupt resource.

## Operation

- Prepare: READY handshake (up to three sends within one five-second
  window, without resetting the shared SCP), ring headers, `SHARE_MEMORY` (two frames, as
  stock), `TIMESYNC`, sensor list, stored calibration (`CONFIG`), then one
  SensorsCx sensor per listed hub type. The driver combines partial list
  replies from the same boot or restart. It preserves the first accepted
  identity and gain for each type during that discovery window.
- A busy or silent SCP during the first handshake leaves the mapped device ready for a bounded D0 retry. A READY received on that mapping during recovery satisfies the readiness stage. The driver still completes the shared-memory acknowledgements, time sync and catalog validation before registering SensorsCx objects. A READY arriving after the timer attempts can also trigger discovery. A catalog retry creates a fresh sensor object if SensorsCx initialization failed on the previous attempt.
- Start/stop: `ENABLE` with the report interval (decimated above the
  hub's slowest useful rate); `DISABLE`.
- Accelerometer batching is opt-in via SensorsCx. The stock ENABLE frame
  carries the sample period and batch latency as two little-endian 64-bit
  nanosecond values. The driver advertises at most 861 samples, bounded
  by the smaller shared event ring and the stock accelerometer FIFO
  declaration. It reports zero reserved samples. Accelerometer batching runs in D0.
  Live changes preserve the stream and request a best-effort flush
  when a batch may be buffered. Batches keep sample timestamps. D0
  resume and SCP restart restore the selected policy.
- Interrupt: drains both the 36-byte ordinary and 76-byte extended rings
  to their own notified write positions. The mapped sensor fields consume
  at most the first six value words of each record. The driver skips the
  remaining ten extended words when advancing. It then
  converts and filters samples (interval and change sensitivity) and hands
  them to SensorsCx outside the device lock. A READY while running means
  the SCP restarted: memory, time, calibration and enables are restored.
- S0 idle keeps only the sensor streams requested through SensorsCx wake
  callbacks. The SCP acknowledges `MASK_NOTIFY` before arming, matching
  the stock sensor hub's suspend protocol. D0 restores ordinary
  streams and acknowledges `UNMASK_NOTIFY`. The wake ISR can deliver a
  retained report when the sensor has a wake request without a data
  subscription. Ordinary subscribers hold a D0 reference.
- A refused or unanswered command, or a restart whose
  `SHARE_MEMORY`/`TIMESYNC` failed, schedules up to four one-shot retries in
  D0 after 250 ms, 1 s, 5 s and 15 s. D0 entry and READY renew that budget.
  Exit and release stop the timer before the hardware is unmapped.
- If the boot or restart list contains only a subset of supported sensors,
  version 0.2.4.3 uses the same four bounded retries to request the list
  asynchronously in D0. A later valid reply can register a new SensorsCx
  object without a second READY. Only client-started streams are enabled.
  Existing gains and active streams are preserved. A model rejected by the
  vendor checks or a sensor missing from every reply stays unavailable.
  A stable subset is valid and does not cause continuous polling.
- Every control waits at most four 100 ms attempts, whatever else arrives on
  the acknowledgement pin meanwhile.
- Calibration (bias/cali/temperature items) is kept as `CalNN` REG_BINARY
  values under `Device Parameters\MtkSensors`; proximity starts from the
  stock HAL thresholds when nothing is stored.

The hub reports in the Android natural-landscape frame. Windows uses the
portrait panel frame: `Xw = -Ya, Yw = Xa, Zw = Za`; acceleration is also
negated and expressed in g. Rotation vectors become
`qw = qa * (cos 45, 0, 0, -sin 45)`. Ranges and resolutions are the
stock HAL's.

| Windows sensor | Hub type |
| --- | --- |
| Accelerometer3D, GravityVector, LinearAccelerometer | 1, 9, 10 |
| Gyrometer3D | 4 |
| Magnetometer3D | 2 |
| AmbientLight (auto-brightness preferred) | 5 |
| Proximity (near/far object detection) | 8 |
| Pedometer | 19 |
| Orientation, RelativeOrientation, GeomagneticOrientation | 11, 15, 20 |
| SimpleDeviceOrientation (display auto-rotation) | 27 |
| Barometer (hPa converted to bars) | 6 |
| HingeAngle (degrees, default threshold 10 degrees) | 36 |

These are conditional capabilities. The stock sensor HAL contains 69
candidate records, including multiple component variants and an Android
wake-up step detector alias (218). Its 29 distinct in-range hub types are
mapped only when the running SCP lists them with nonzero gain. The list
does not establish whether a particular tablet contains a pressure or
hinge sensor. The hall cover switch is separate from the hinge sensor.


## Additional SCP reports

The following SensorsCx custom sensors use the vendor subtype
`{5C1E0D3A-8F42-4B6E-9A71-3D2C6B8E41xx}`, with the hub type in the
last byte (hexadecimal). Read the timestamp and the indicated
`PKEY_SensorData_CustomValue0` through `CustomValue5` fields as applicable.
Each field is VT_R4, scaled by the gain from the hub list, in the original
SCP frame. This preserves the uncalibrated axes and their bias values.

| Report | Hub type | Number of values |
| --- | --- | --- |
| Euler angles | 3 | 3 |
| Uncalibrated magnetic field, gyroscope, acceleration | 14, 16, 35 | 6 |
| Significant motion, step detector, tilt, wake gesture | 17, 18, 22, 23 | 1 |
| Glance, pick-up, stationary detection, motion detection | 24, 25, 29, 30 | 1 |
| RGBW, gyroscope temperature report, SAR proximity report | 55, 56, 57 | 6 |

For vendor types 55 through 57 the driver also checks the reported model
against the shipping HAL. The public kernel reference assigns other uses
to those numbers. All six vendor values are preserved with hub scaling.
No specific interpretation is assumed for the extra words.

The offline platform test Tests/test-stock-sensor-catalog.py accepts a
vendor lib64 directory and sensorhub.ko. It runs the two pinned ARM64
libraries with simulated inputs, compares their catalog with the driver
and checks the diagnostic mask order. No Android services are started.


Reports require an acknowledged enable in the current session. The
S0 wake path covers proximity, significant motion, step detection, wake
and glance gestures, pick-up, stationary detection and motion detection.
These are stock transceiver wake types, exposed only when the running
hub lists them. A repeated trigger with the same value is still
delivered. Enumeration uses up to three list requests, keeps the most
complete usable reply and fails if no recognized sensor responds. An SCP
restart refreshes the list and registers newly available sensor types.

The pedometer drops negative counts, negative timestamps and samples older
than the last processed step record in the same session. These records leave
the step duration untouched. A new stream can start on a new SCP time base.

## Diagnostics

`MtkSensorsDiag` (REG_BINARY, `Diagnostics.h`) records the stage reached,
the first failure and counters. Version 2 adds the requested and armed
wake sensor masks, the last arm status and the WDF wake signal count.
Decode either version with
`Platforms/Teclast/t70proPkg/Tools/decode-sensors-diag.py`.

## Build and tests

`python3 Windows/MtkSensors/build.py [--output-dir DIR]` on the builder:

- host ASan/UBSan tests of the protocol core (`ScpHubTest.c`) and the
  conversion and report filter (`SensorReportTest.c`);
- the ARM64 DLL, checked for `WdfMinimumVersionRequired == 33`;
- `DriverTest.c`: the production callbacks in ARM64 Unicorn
  (`Windows/test-request.py`) against modelled WDF, SensorsCx, registry,
  clock and SCP firmware.

The package is unsigned; install with test signing.
