# BAT0 driver diagnostics

The existing T70 WoA collector reads the added BAT0 Device Parameters values.
The MtkBatteryDiag binary record remains V1 with the original size and layout.

- A failed sample changes neither the battery tag nor the reported state, so
  TagDrops stays 0. SamplesFailed counts the failures; a series of them writes
  the record at its first failure (reason 3) and with the 10-minute heartbeat.
- MtkBatteryFirstFailureStage/Status/DetailMs and LastFailureStage/Status/DetailMs
  track terminal failures seen by the sampling worker in this driver instance.
  Stage 1 means the snapshot/fallback sample failed; its status is the original
  public PRM MALI_RESULT. Stage 2 means the battery core rejected the sample;
  its status is NTSTATUS. Stage 0 means no terminal failure was recorded.
  The times are milliseconds since boot.
- MtkBatteryFallbackVoltageResult, FallbackTemperatureResult and
  FallbackCurrentResult are existing fallback calls' MALI_RESULT, or 0xFF
  when that call did not run. This snapshot can be newer than LastFailure.
- MtkBatteryTripProgramResult is the MALI_RESULT of the last programming of the
  wake trip, or of the token read before it; 0: accepted, or none needed yet.
  MtkBatteryTripReleaseResult reports the wake-trip teardown path's MALI_RESULT
  (including success without an active token); MtkBatteryChargerStopStatus
  is the charger stop NTSTATUS. These are distinct from a snapshot's internal
  lease release, which BAT0 cannot observe through the public snapshot API.
- MtkBatteryD0EntryPreviousState and MtkBatteryD0ExitTargetState record the
  KMDF power states across suspend/resume. D0 exit always succeeds; the charger
  stop's result is only in MtkBatteryChargerStopStatus. D0 entry success means
  the timer was armed and a sample requested, not that the gauge yielded a
  valid reading.
- Flag 0x100 of the record: MtkThermal's board thermistor was read for the last
  charging cycle. Limit 0x2000: it caps the charge at 2.5 A (from 67 C) or stops
  it (from 82 C), as the vendor's thermal daemon does. Without a reading the last
  limit stays.
- MtkBatteryTraceFlags bits 0 to 3 indicate the trip-release path, charger stop,
  sampler and D0 entry respectively were observed by this instance.

MtkBatteryCharge (REG_BINARY, 20 bytes) is the gauge between two starts, five
little-endian 32-bit fields:

    Version            1
    RemainingMahTenth  charge in 0.1 mAh
    AnchorLoad         load in 0.1 mA at the voltage the charge comes from (the
                       voltage after half an hour of lighter loads replaces it);
                       0: a full charge, 0x7FFFFFFF: a voltage without a current
    ShownHalves        percentage shown, in 0.5 %; not that of the charge:
                       100 % is shown from 80 % of the table on
    StoredSocPercent   the gauge SOC register (PMIC 0x0D9A[15:9]) as last read,
                       0: none

It is written every 100 mAh, with each 0.5 % shown and at D0 exit.
At the next start the charge goes on from it. If the register then holds
another percentage, a stock kernel ran since (state flag 0x20): what it counted
is added, or its value is taken, whichever is nearer to the voltage. A charge
that does not agree with the voltage is replaced by it (state flag 0x08).

The registry is best effort. The system writes key changes to disk every few
seconds, so a sudden power loss can cost the last ones. Busy does not identify
a holder. Live IHVDRIVER debugger output includes the record sequence, original
sample and cleanup statuses, fallback and registry write outcome.
