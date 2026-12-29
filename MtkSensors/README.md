# MT6789 SCP sensor hub (Windows)

`MtkSensors.dll` is a UMDF 2.33 SensorsCx driver for ACPI `HANA67A0`
(`\_SB.SNS0`). Every sensor of the stock build runs on the SCP (the
tinysys sensor hub): accelerometer and gyroscope, magnetometer, ambient
light and proximity, and the hub's fusion and step outputs. The AP only
speaks the stock sensorhub protocol; it never touches the sensor buses.

Firmware (`Platforms/Teclast/t70proPkg/Drivers/ScpBootDxe`) starts the SCP
the way stock Linux does and publishes a handoff record; `SNS0._STA` reports
the device only when that record is complete.

## Display rotation diagnostics

Run the current `Collect-T70Display.cmd` from the update directory or
`Windows/Tools` and turn the tablet during the sample. The collector
subscribes to OrientationChanged once and samples the latest event alongside
the graphics counters. A direction of `pending` means no event has arrived
in this window. The collector can still sample graphics and hub counters
while the direction is pending. The report combines
Windows [auto-rotation state](https://learn.microsoft.com/en-us/windows/win32/api/winuser/ne-winuser-ar_state),
the integrated simple orientation sensor, HANA67A0 PnP state, SCP list and
stream bits, and the GPU's rotation counters. It leaves rotation settings
unchanged. A locked display and an absent orientation sensor can coexist.

On firmware with T7SC, the report also includes the stage, signed status,
flags, READY time and first logged SMC result from ScpBootDxe. This works
even when the firmware could not start the hub and SNS0 is absent. Older
firmware has no T7SC. A successful firmware start still requires working
SensorsCx enumeration and reports. Check the sensor list for hub types 1
and 27 before interpreting the start and enable masks.

## G3D1 optical pair and message order

The stock V1.08 sensor firmware has one STK3x1x probe for both light
and proximity. Its board table puts the optical device on SCP bus 2 at
0x48 and the QMC6308 magnetometer on the same bus at 0x2c. The optical
probe reads the ID register 0x3e before installing the two descriptors.
Local kinds 5 and 6 map to wire types 5 and 8, each with gain 1.
The board table describes firmware configuration. A working magnetometer
alone cannot confirm power or a valid device ID at the optical address.

Starting in 0.2.4.23 the AP uses one 8-bit sequence for control and
notification requests. The firmware READY frame establishes sequence zero.
After two SHARE_MEMORY frames and one TIMESYNC, the first LIST must carry
4. A frame that never reaches the mailbox consumes no number. A posted
request consumes its number even if the reply times out. The driver only
uses a LIST reply during its matching wait, with the same sequence and type
zero. Unsolicited DATA notifications have their own handling.

The stock receive paths at RV55_A 0x1d338 and 0x1d516 both exchange the
last host sequence at 0xa79dc before checking the byte difference. The
Android module uses sensor_comm_sequence for both paths. The test below
executes the standard RISC-V prefixes up to the vendor-specific branches.
Its remaining checks cover static layout and instruction locations. The
ARM64 driver harness models the branch outcomes and delayed replies.

Run on the builder with the original G3D1 V1.08 image and module.

```sh
../.venv/bin/python -B Windows/MtkSensors/test-stock-wire.py "$SCP_IMG" \
    ../analysis/stock-binaries/vendor_dlkm_a/sensorhub.ko
```

Compare ListRequests, ListReplies, ListMask and RegistrationFailed after
the two late checks. If both optical bits remain absent across successful
replies, inspect the early SCP optical probe before changing SensorsCx.
Never create synthetic light or proximity devices from the static table.

## Resources (SNS0 `_CRS`, in this order)

1. SCP cfgreg page (`0x10724000`, 4 KiB); `+0x94` is written for every
   received mailbox message before its pin is cleared (`mtk_mbox_isr`).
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

MtkSensors uses the SCP A awake interface from MtkSpm. Version 0.2.4.22
keeps the vote until the control acknowledgement, LIST reply or READY
reply arrives, or the bounded wait ends. A busy mailbox or a failed
transaction also releases the vote. The current firmware gives SPM0 ownership of
the INFRACFG_AO page. SPM0 performs the two fixed requests and releases
a vote if the UMDF host closes the target. Starting with MtkSpm 0.1.2.22,
the awake interface has its own file namespace in the SPM function driver.
The UMDF host opens it with GENERIC_WRITE under the device ACL. Use
MtkSpm 0.1.2.23 for the FILE_READ_ATTRIBUTES access that CreateFile
also requests. MtkSensors 0.2.4.17 accepts the sensor READY reply
recorded by firmware in T7SC. On older firmware the driver sends READY
and retains the SCP awake vote until the reply or the startup timeout.
Sensor diagnostics version 5 includes the target open result, the awake
vote results and the READY transmit and receive mailbox status.

- Prepare: one READY and up to five seconds for the answer (`ready.c`),
  ring headers, `SHARE_MEMORY` (two frames, as stock), `TIMESYNC`, sensor
  list (up to four 100 ms replies, `sensor_list.c`), stored calibration
  (`CONFIG`), then one SensorsCx object per confirmed type. PnP proceeds on
  the first usable list. A registration failure is recorded by type and
  retried independently when other sensors can run.
- In D0, up to three 500 ms refreshes merge late entries across the entire
  catalog. If light or proximity is absent, two existing 10 s time sync
  ticks can each request one more list. There is no permanent polling for
  absent components. Each SCP restart rechecks the list before restoring
  subscriptions. Existing Windows objects retain their identifiers. Only
  types confirmed by the current SCP receive enables or calibration.
- Removing a device can leave notifications masked in the still-running
  SCP. A new UMDF instance explicitly unmasks at its first D0 entry, before
  restoring streams. The next service timer retries a failed unmask once.
  A successful LIST and ENABLE alone cannot demonstrate sample delivery.
- While startup is pending, D0 schedules up to two additional READY
  requests one second after the initial attempt and each failed retry.
  A late READY interrupt also continues startup. This handles late
  publication of the SPM interface and the UMDF timeout 0x80070079. The
  retry uses a valid firmware READY handoff when available.
- A D0 return from hibernation or fast startup meets a new SCP started by
  the firmware: READY, shared memory, calibration and enables are sent
  again.
- The time sync repeats every 10 s in D0 and runs again after a D0 return
  and after an SCP restart (`timesync.c`, `transceiver.c`).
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
- A sample's time is the notification's host time less its age on the SCP
  clock and the time the notification took, measured on the 13 MHz counter
  that both sides read (`timesync_filter_set`).
- Interrupt: drains both the 36-byte ordinary and 76-byte extended rings
  to their own notified write positions. The mapped sensor fields consume
  at most the first six value words of each record. The driver skips the
  remaining ten extended words when advancing. It then
  converts and filters samples (interval and change sensitivity) and hands
  them to SensorsCx outside the device lock. A READY while running means
  the SCP restarted: memory, time, calibration and enables are restored.
- S0 idle keeps only the sensor streams requested through SensorsCx wake
  callbacks. The SCP acknowledges `MASK_NOTIFY` before arming, matching
  the stock sensor hub's suspend protocol. D0 sends `UNMASK_NOTIFY` and the
  time sync, then restores the ordinary streams. The wake ISR can deliver a
  retained report when the sensor has a wake request without a data
  subscription. Ordinary subscribers hold a D0 reference.
- Mailbox 2 carries both control replies and notifications. Since
  0.2.4.24, the control waiter reads both pins while it owns the lock
  needed by the passive interrupt. It snapshots pending frames before
  clearing the shared wake latch and pins. A queued worker handles
  samples after the lock is released. READY cancels an old request.
- The general control budget is eleven attempts of 100 ms each
  (`sensor_comm.c`, `ipi_comm.c`). After a time sync timeout the next
  tick sends a fresh clock pair. An in-D0 DISABLE gets one immediate
  retry. If its outcome is unknown, a successful time sync can retry one
  pending stop in round-robin order. A successful enable cancels the
  pending stop. Only listed types with no subscription or wake request
  are eligible for deferred shutdown. Final power-down retains the full
  retry budget.
  A restart whose `SHARE_MEMORY` failed is recorded and runs again at
  the next READY.
- Calibration (bias/cali/temperature items) is kept as `CalNN` REG_BINARY
  values under `Device Parameters\MtkSensors`; proximity starts from the
  stock HAL thresholds when nothing is stored. A work item of its own
  writes them and `MtkSensorsDiag`: a hive flush blocks registry writes
  until it completes (MSDN, `RegFlushKey`).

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

Vendor types 55 through 57 get the named interpretation only for models in
the shipping HAL. Unrecognized models after discovery and additional valid
hub IDs from 1 through 68 use distinct custom subtypes ending in `43xx` and
persistent IDs ending in `42xx`, where `xx` is the hub type in hex. They
carry the six gain-scaled hub words. Only an explicit subscription enables
a stream.

The offline platform test Tests/test-stock-sensor-catalog.py accepts a
vendor lib64 directory and sensorhub.ko. It runs the two pinned ARM64
libraries with simulated inputs, compares their catalog with the driver
and checks the diagnostic mask order. No Android services are started.


Reports require an acknowledged enable in the current session. The
S0 wake path covers proximity, significant motion, step detection, wake
and glance gestures, pick-up, stationary detection and motion detection.
These are stock transceiver wake types, exposed only when the running
hub lists them. A repeated trigger with the same value is still
delivered.

The pedometer drops negative counts, negative timestamps and samples older
than the last processed step record in the same session. These records leave
the step duration untouched. A new stream can start on a new SCP time base.

## Reporting work in 0.2.4.25

For paced reports the driver checks the timestamp before scaling the input
or converting a rotation vector. The existing one-eighth interval tolerance
and change thresholds still apply. The ARM64 build uses hardware square root
for normalization and angle checks. Raw proximity and screen quadrants still
report changes immediately. The pedometer processes step resets and elapsed
time even between reports. Trigger sensors retain consecutive equal events.

Repeated start and wake requests can return under the device lock when the
requested state, hardware enable and idle reference already agree. A pending
restart, timing update or stop takes the normal path. New requests still
wait for D0 outside the lock. Fixed scalar list sizes are computed once
with SensorsUtils, so a size-only request does not read live thresholds.
After hibernation a successful clock sync before LIST also covers the
following unmask. Ordinary S0 resume and a failed first sync still send
a clock update after unmasking.

## Diagnostics

`MtkSensorsDiag` (REG_BINARY, `Diagnostics.h`) records the stage reached,
the first failure and counters. Version 6 adds list attempts and replies,
types seen with zero gain, Windows objects created, samples delivered by
type, pending registration failures and the last registration error.
Starting with 0.2.4.22 normal interrupt, DATA and report totals stay in
memory between event snapshots. A first report per type, control or power
transitions, and error thresholds still update the record. The time sync
worker also schedules a save when calibration has changed. The Writes
counter counts requested snapshots. Version 0.2.4.23 retains the first
armed idle cycle and samples later successful returns at powers of two.
The worker still records power failures, wake mask changes and updated
calibration. It may combine several requests into
one registry write. Check TickMs before interpreting saved counters.

AckTimeouts counts posted attempts that did not receive a matching
reply by the deadline. One operation can account for multiple timeouts.
LastCommand records the latest control, which can change after a timeout.
Compare changes in Acks, AckTimeouts, AwakeTransactions, DataNotifies,
Reports, StartedMask and EnabledMask across fresh TickMs snapshots.
The 0.2.4.24 mailbox fix keeps the v6 layout and adds no logging timer.
The display report includes the saved tick, successful replies and latest
control type and command. Two snapshots with the same tick and write
count may refer to the very same saved record.

For a missing light sensor, compare wire type 5 in ListMask, CreatedByType,
RegistrationFailed and ReportedByType. Confirm Windows enumeration with
LightSensor.GetDeviceSelector and DeviceInformation.FindAllAsync. A zero
list bit means the accepted SCP replies did not advertise that type.
A zero reported bit alone may mean no client has subscribed.

Decode versions 1 through 6 with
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
