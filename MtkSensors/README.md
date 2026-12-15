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
5. The mailbox 2 interrupt, level high, handled at passive level.

## Operation

- Prepare: READY handshake, ring headers, `SHARE_MEMORY` (two frames, as
  stock), `TIMESYNC`, sensor list, stored calibration (`CONFIG`), then one
  SensorsCx sensor per listed hub type.
- Start/stop: `ENABLE` with the report interval (decimated above the
  hub's slowest useful rate) and no batching; `DISABLE`.
- Interrupt: drains the data ring up to the notified write position,
  converts and filters samples (interval and change sensitivity) and hands
  them to SensorsCx outside the device lock. A READY while running means
  the SCP restarted: memory, time, calibration and enables are restored.
- D0 exit disables enabled sensors, sends `MASK_NOTIFY` and stores the
  calibration; D0 entry unmasks and re-enables started sensors. Only an
  acknowledged unmask or enable counts: a refused or unanswered one, or a
  restart whose `SHARE_MEMORY`/`TIMESYNC` failed, is retried at the next D0
  entry or SCP restart, and its status is kept in the diagnostic record.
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

## Diagnostics

`MtkSensorsDiag` (REG_BINARY, `Diagnostics.h`) records the stage reached,
the first failure and counters; it is flushed at every stage. Decode it
with `Platforms/Teclast/t70proPkg/Tools/decode-sensors-diag.py`.

## Build and tests

`python3 Windows/MtkSensors/build.py [--output-dir DIR]` on the builder:

- host ASan/UBSan tests of the protocol core (`ScpHubTest.c`) and the
  conversion and report filter (`SensorReportTest.c`);
- the ARM64 DLL, checked for `WdfMinimumVersionRequired == 33`;
- `DriverTest.c`: the production callbacks in ARM64 Unicorn
  (`Windows/test-request.py`) against modelled WDF, SensorsCx, registry,
  clock and SCP firmware.

The package is unsigned; install with test signing.
