# BAT0 driver diagnostics

The existing T70 WoA collector reads the added BAT0 Device Parameters values.
The MtkBatteryDiag binary record remains V1 with the original size and layout.

- MtkBatteryFirstFailureStage/Status/DetailMs and LastFailureStage/Status/DetailMs
  track terminal failures seen by the sampling worker in this driver instance.
  Stage 1 means the snapshot/fallback sample failed; its status is the original
  public PRM MALI_RESULT. Stage 2 means the battery core rejected the sample;
  its status is NTSTATUS. Stage 0 means no terminal failure was recorded.
  The times are milliseconds since boot.
- MtkBatteryFallbackVoltageResult, FallbackTemperatureResult and
  FallbackCurrentResult are existing fallback calls' MALI_RESULT, or 0xFF
  when that call did not run. This snapshot can be newer than LastFailure.
- MtkBatteryTripReleaseResult reports the wake-trip teardown path's MALI_RESULT
  (including success without an active token); MtkBatteryChargerStopStatus
  is the charger stop NTSTATUS. These are distinct from a snapshot's internal
  lease release, which BAT0 cannot observe through the public snapshot API.
- MtkBatteryD0EntryPreviousState and MtkBatteryD0ExitTargetState record the
  KMDF power states across suspend/resume. D0 exit returns charger stop's
  NTSTATUS. D0 entry success means the timer was armed and a sample requested,
  not that the gauge yielded a valid reading.
- MtkBatteryTraceFlags bits 0 to 3 indicate the trip-release path, charger stop,
  sampler and D0 entry respectively were observed by this instance.

The registry is best effort and shares the existing passive-level write/flush.
Continuous Busy writes at most once per ten seconds and never starts the
existing staged probe. Busy does not identify a holder. Live IHVDRIVER
debugger output includes the record sequence, original sample and cleanup
statuses, probe timestamp, fallback and registry write/flush outcome.
