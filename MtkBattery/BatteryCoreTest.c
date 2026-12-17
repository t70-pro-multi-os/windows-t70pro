/* SPDX-License-Identifier: GPL-2.0-only */
#include "BatteryCore.h"
#include "StockProfile.h"
#include <stdio.h>

static unsigned Checks;

#define CHECK(Condition) do { \
  ++Checks; \
  if (!(Condition)) { \
    fprintf(stderr, "battery core check failed at line %d: %s\n", __LINE__, #Condition); \
    return __LINE__; \
  } \
} while (0)

#define SECOND UINT64_C(10000000)

static MTK_BATTERY_SAMPLE
Sample (
  uint16_t VoltageMv,
  int32_t CurrentStockUnits,
  uint64_t Time100ns,
  MTK_BATTERY_CHARGER_STATE Charger
  )
{
  MTK_BATTERY_SAMPLE Value = {0};
  Value.VoltageMv = VoltageMv;
  Value.CurrentStockUnits = CurrentStockUnits;
  Value.TemperatureDeciC = 250;
  Value.Time100ns = Time100ns;
  Value.AcState = MtkBatteryAcUnknown;
  Value.ChargerState = Charger;
  Value.Flags = MTK_BATTERY_SAMPLE_CURRENT_VALID | MTK_BATTERY_SAMPLE_TEMPERATURE_VALID;
  return Value;
}

static int
Run (
  MTK_BATTERY_CORE *Core,
  MTK_BATTERY_SAMPLE Input,
  MTK_BATTERY_STATE *State
  )
{
  return MtkBatteryCoreUpdate(Core, &Input, State) == MtkBatteryCoreSuccess;
}

int
main (
  void
  )
{
  MTK_BATTERY_CORE Core;
  MTK_BATTERY_CORE Before;
  MTK_BATTERY_STATE State;
  MTK_BATTERY_STATE BeforeState;
  uint64_t Time;
  int32_t Previous;
  int Voltage;
  int Step;

  /* Stock device-tree profile: six identical 100-point tables, the vboot cut. */
  CHECK(sizeof(MtkBatteryStockProfile) / sizeof(MtkBatteryStockProfile[0]) == 6U);
  CHECK(sizeof(MtkBatteryStockProfile[0]) / sizeof(MtkBatteryStockProfile[0][0]) == 100U);
  CHECK(MtkBatteryStockProfile[0][0].VoltageTenthMv == 43420);
  CHECK(MtkBatteryStockProfile[5][99].MahTenth == 105020);
  CHECK(MtkBatteryCoreFullMahTenth() > 103000 && MtkBatteryCoreFullMahTenth() < 104000);
  CHECK(MTK_BATTERY_PROFILE_NOMINAL_MV > 3880 && MTK_BATTERY_PROFILE_NOMINAL_MV < 3940);
  CHECK(MtkBatteryCoreDesignCapacityMwh() > 40000 && MtkBatteryCoreDesignCapacityMwh() < 41000);

  /* OCV mapping: monotonic, full at the top, empty at the vboot OCV. */
  CHECK(MtkBatteryCoreOcvSoc(4350, 0, 250, 1) == 10000);
  CHECK(MtkBatteryCoreOcvSoc(MTK_BATTERY_PROFILE_CUTOFF_TENTH_MV / 10 - 5, 0, 250, 1) == 0);
  Previous = -1;
  for (Voltage = 3300; Voltage <= 4400; Voltage += 10) {
    int32_t Soc = MtkBatteryCoreOcvSoc(Voltage, 0, 250, 1);
    CHECK(Soc >= Previous && Soc >= 0 && Soc <= 10000);
    Previous = Soc;
  }
  /* IR compensation: charging raises the terminal voltage above the OCV,
   * discharging lowers it. 1 A x ~95 mOhm is about 95 mV. */
  CHECK(MtkBatteryCoreOcvSoc(3900, 10000, 250, 1) < MtkBatteryCoreOcvSoc(3900, 0, 250, 1));
  CHECK(MtkBatteryCoreOcvSoc(3900, -10000, 250, 1) > MtkBatteryCoreOcvSoc(3900, 0, 250, 1));
  CHECK(MtkBatteryCoreOcvSoc(4000, -10000, 250, 1) > MtkBatteryCoreOcvSoc(4080, 0, 250, 1) &&
        MtkBatteryCoreOcvSoc(4000, -10000, 250, 1) < MtkBatteryCoreOcvSoc(4120, 0, 250, 1));
  CHECK(MtkBatteryCoreOcvSoc(3900, 10000, 250, 0) == MtkBatteryCoreOcvSoc(3900, 0, 250, 1));

  /* Coulomb counting: trapezoid over 100 ns, remainder kept below 1 s. */
  MtkBatteryCoreInitialize(&Core);
  Time = 100 * SECOND;
  CHECK(Run(&Core, Sample(3800, 0, Time, MtkBatteryChargerCharging), &State));
  CHECK((State.Flags & MTK_BATTERY_STATE_ANCHORED) != 0U);
  BeforeState = State;
  Time += 60 * SECOND;
  CHECK(Run(&Core, Sample(3800, 36000, Time, MtkBatteryChargerCharging), &State));
  CHECK(State.RemainingMahTenth == BeforeState.RemainingMahTenth + 300);
  Time += 60 * SECOND;
  CHECK(Run(&Core, Sample(3800, 36000, Time, MtkBatteryChargerCharging), &State));
  CHECK(State.RemainingMahTenth == BeforeState.RemainingMahTenth + 900);
  CHECK(State.CurrentMa == 3600 && State.RateMw == 3600 * 3800 / 1000);
  CHECK(State.PowerState == (MTK_BATTERY_POWER_ONLINE | MTK_BATTERY_POWER_CHARGING));
  BeforeState = State;
  for (Step = 0; Step < 10; ++Step) {
    Time += SECOND / 2;
    CHECK(Run(&Core, Sample(3800, 3600, Time, MtkBatteryChargerCharging), &State));
  }
  /* 3.6 A -> 0.36 A trapezoid over 0.5 s (0.275 mAh), then 0.36 A x 4.5 s. */
  CHECK(State.RemainingMahTenth == BeforeState.RemainingMahTenth + 7 && Core.CoulombRemainder > 0);

  /* Discharge counts toward the cycle count; stock reports cycles + 1. */
  MtkBatteryCoreInitialize(&Core);
  MtkBatteryCoreSetDischarged(&Core, (uint64_t)MtkBatteryCoreFullMahTenth() * 2U);
  Time = 100 * SECOND;
  CHECK(Run(&Core, Sample(3900, 0, Time, MtkBatteryChargerOffline), &State));
  CHECK(State.CycleCount == 3U);
  Time += 3600 * SECOND / 12;
  CHECK(Run(&Core, Sample(3900, -24000, Time, MtkBatteryChargerOffline), &State));
  CHECK(Core.DischargedMahTenth == (uint64_t)MtkBatteryCoreFullMahTenth() * 2U + 1000U);

  /* Offline with no measurable current is discharging, never "unknown". */
  CHECK(Run(&Core, Sample(3900, 0, Time + SECOND, MtkBatteryChargerOffline), &State));
  CHECK(State.PowerState == MTK_BATTERY_POWER_DISCHARGING);
  CHECK(MtkBatteryCoreNotificationSatisfied(&State, MTK_BATTERY_POWER_DISCHARGING, 0, UINT32_MAX));
  CHECK(!MtkBatteryCoreNotificationSatisfied(&State, MTK_BATTERY_POWER_ONLINE, 0, UINT32_MAX));
  CHECK(!MtkBatteryCoreNotificationSatisfied(&State, MTK_BATTERY_POWER_DISCHARGING,
                                             (uint32_t)State.RemainingCapacityMwh + 1U,
                                             UINT32_MAX));

  /* Charging: the gauge can be full, the shown value stops at 99 until the
   * charger terminates; then it climbs 1 % per 10 s and status turns full. */
  MtkBatteryCoreInitialize(&Core);
  Time = 100 * SECOND;
  CHECK(Run(&Core, Sample(4430, 2000, Time, MtkBatteryChargerCharging), &State));
  CHECK(State.UiPercent == 99 && State.StateOfCharge10000 == 10000);
  CHECK(State.PowerState == (MTK_BATTERY_POWER_ONLINE | MTK_BATTERY_POWER_CHARGING));
  Time += 10 * SECOND;
  CHECK(Run(&Core, Sample(4400, 0, Time, MtkBatteryChargerDone), &State));
  CHECK(State.UiPercent == 100 && State.PowerState == MTK_BATTERY_POWER_ONLINE);
  CHECK(State.RemainingCapacityMwh == State.FullCapacityMwh);
  /* Keep-100: unplugged, the shown 100 % holds while the gauge is above 98 %. */
  for (Step = 0; Step < 30; ++Step) {
    Time += 10 * SECOND;
    CHECK(Run(&Core, Sample(4300, -50000, Time, MtkBatteryChargerOffline), &State));
    if (State.StateOfCharge10000 >= 9850) {
      CHECK(State.UiPercent == 100);
    }
  }
  CHECK(State.StateOfCharge10000 < 9850 && State.UiPercent < 100);
  CHECK(State.PowerState == MTK_BATTERY_POWER_DISCHARGING);

  /* Done with the shown value below 100: still charging until it gets there. */
  MtkBatteryCoreInitialize(&Core);
  Time = 100 * SECOND;
  CHECK(Run(&Core, Sample(4100, 10000, Time, MtkBatteryChargerCharging), &State));
  Previous = State.UiPercent;
  CHECK(Previous < 99);
  Time += 10 * SECOND;
  CHECK(Run(&Core, Sample(4400, 0, Time, MtkBatteryChargerDone), &State));
  CHECK(State.UiPercent == Previous + 1);
  CHECK(State.PowerState == (MTK_BATTERY_POWER_ONLINE | MTK_BATTERY_POWER_CHARGING));
  Time += 5 * SECOND;
  CHECK(Run(&Core, Sample(4400, 0, Time, MtkBatteryChargerDone), &State));
  CHECK(State.UiPercent == Previous + 1);

  /* A stale completion cannot take a low battery to 100%, even when
   * the current sample is missing. The external supply can be present. */
  for (unsigned Valid = 0; Valid <= 1; ++Valid) {
    MTK_BATTERY_SAMPLE Input = Sample(3300, -10000, 100 * SECOND, MtkBatteryChargerDone);
    if (!Valid) Input.Flags &= ~MTK_BATTERY_SAMPLE_CURRENT_VALID;
    MtkBatteryCoreInitialize(&Core);
    CHECK(Run(&Core, Input, &State));
    CHECK(State.UiPercent == 0 && State.StateOfCharge10000 == 0);
    CHECK((State.Flags & MTK_BATTERY_STATE_DONE_CONFLICT) != 0);
    CHECK(State.PowerState == (MTK_BATTERY_POWER_ONLINE | (Valid ? MTK_BATTERY_POWER_DISCHARGING : 0)));
    Input.Time100ns += 40 * SECOND;
    CHECK(Run(&Core, Input, &State));
    CHECK((State.PowerState & MTK_BATTERY_POWER_CRITICAL) && State.UiPercent == 0);
  }
  for (unsigned Which = 0; Which < 2; ++Which) {
    uint16_t Cv = Which ? 4400 : 4288;
    MTK_BATTERY_SAMPLE Input = Sample((uint16_t)(Cv - 101), 0, 100 * SECOND, MtkBatteryChargerDone);
    Input.ChargeCvMv = Cv;
    MtkBatteryCoreInitialize(&Core);
    CHECK(Run(&Core, Input, &State));
    CHECK((State.Flags & MTK_BATTERY_STATE_DONE_CONFLICT) && State.UiPercent < 100);
    Input.VoltageMv++;
    Input.Time100ns += 10 * SECOND;
    CHECK(Run(&Core, Input, &State));
    CHECK(!(State.Flags & MTK_BATTERY_STATE_DONE_CONFLICT) && State.StateOfCharge10000 == 10000);
    Input.CurrentStockUnits = -10000;
    Input.Time100ns += 10 * SECOND;
    CHECK(Run(&Core, Input, &State));
    CHECK(State.StateOfCharge10000 < 10000 && (State.Flags & MTK_BATTERY_STATE_DONE_CONFLICT));
    CHECK(State.PowerState == (MTK_BATTERY_POWER_ONLINE | MTK_BATTERY_POWER_DISCHARGING));
    Input.VoltageMv = 3700;
    Input.CurrentStockUnits = 10000;
    Input.Time100ns += 10 * SECOND;
    CHECK(Run(&Core, Input, &State));
    CHECK((State.Flags & MTK_BATTERY_STATE_DONE_CONFLICT) && (State.PowerState & MTK_BATTERY_POWER_CHARGING));
  }

  /* 1 % is held while the voltage is fine. */
  MtkBatteryCoreInitialize(&Core);
  Time = 100 * SECOND;
  CHECK(Run(&Core, Sample(3460, -100, Time, MtkBatteryChargerOffline), &State));
  CHECK(State.StateOfCharge10000 == 0 && State.UiPercent == 1);
  for (Step = 0; Step < 10; ++Step) {
    Time += 10 * SECOND;
    CHECK(Run(&Core, Sample(3460, -100, Time, MtkBatteryChargerOffline), &State));
  }
  CHECK(State.UiPercent == 1 && (State.PowerState & MTK_BATTERY_POWER_CRITICAL) == 0U);

  /* Low-voltage sequence: -1 % per 10 s to 0 %, critical after 40 s at 0 %. */
  MtkBatteryCoreInitialize(&Core);
  Time = 100 * SECOND;
  CHECK(Run(&Core, Sample(3700, -10000, Time, MtkBatteryChargerOffline), &State));
  Previous = State.UiPercent;
  CHECK(Previous > 5);
  for (Step = 0; Step < Previous + 5; ++Step) {
    int32_t Last = State.UiPercent;
    Time += 10 * SECOND;
    CHECK(Run(&Core, Sample(3340, -10000, Time, MtkBatteryChargerOffline), &State));
    CHECK(State.UiPercent == Last || State.UiPercent == Last - 1);
    CHECK(Step < 5 || (State.Flags & MTK_BATTERY_STATE_LOW_VOLTAGE) != 0U);
  }
  CHECK(State.UiPercent == 0 && (State.PowerState & MTK_BATTERY_POWER_CRITICAL) == 0U);
  for (Step = 0; Step < 4; ++Step) {
    Time += 10 * SECOND;
    CHECK(Run(&Core, Sample(3340, -10000, Time, MtkBatteryChargerOffline), &State));
  }
  CHECK(State.UiPercent == 0 && (State.PowerState & MTK_BATTERY_POWER_CRITICAL) != 0U);
  /* A phase indication without measured recovery cannot clear critical. */
  {
    MTK_BATTERY_SAMPLE Input = Sample(3340, 0, Time + SECOND, MtkBatteryChargerCharging);
    Input.Flags = 0;
    CHECK(Run(&Core, Input, &State));
    CHECK((State.Flags & MTK_BATTERY_STATE_LOW_VOLTAGE) != 0U);
    CHECK(State.PowerState == (MTK_BATTERY_POWER_ONLINE | MTK_BATTERY_POWER_CRITICAL));
  }
  /* Plugged in and charging clears it. */
  Time += 10 * SECOND;
  CHECK(Run(&Core, Sample(3600, 15000, Time, MtkBatteryChargerCharging), &State));
  CHECK((State.PowerState & MTK_BATTERY_POWER_CRITICAL) == 0U);

  /* Voltage only (current unreadable): degraded, rate unknown. */
  MtkBatteryCoreInitialize(&Core);
  {
    MTK_BATTERY_SAMPLE Input = Sample(3900, 12345, 100 * SECOND, MtkBatteryChargerUnknown);
    Input.Flags = 0;
    Input.AcState = MtkBatteryAcOnline;
    CHECK(MtkBatteryCoreUpdate(&Core, &Input, &State) == MtkBatteryCoreSuccess);
    CHECK((State.Flags & MTK_BATTERY_STATE_DEGRADED) != 0U &&
          (State.Flags & MTK_BATTERY_STATE_TEMPERATURE_VALID) == 0U);
    CHECK(State.RateMw == MTK_BATTERY_RATE_UNKNOWN && State.CurrentMa == 0);
    CHECK(State.StateOfCharge10000 == MtkBatteryCoreOcvSoc(3900, 0, 250, 0));
    CHECK(State.PowerState == MTK_BATTERY_POWER_ONLINE);
  }

  /* Without a charger owner the AC state and current decide. */
  MtkBatteryCoreInitialize(&Core);
  {
    MTK_BATTERY_SAMPLE Input = Sample(3900, 10000, 100 * SECOND, MtkBatteryChargerUnknown);
    Input.AcState = MtkBatteryAcOnline;
    CHECK(MtkBatteryCoreUpdate(&Core, &Input, &State) == MtkBatteryCoreSuccess);
    CHECK(State.PowerState == (MTK_BATTERY_POWER_ONLINE | MTK_BATTERY_POWER_CHARGING));
    Input.AcState = MtkBatteryAcUnknown;
    Input.CurrentStockUnits = 0;
    Input.Time100ns += SECOND;
    CHECK(MtkBatteryCoreUpdate(&Core, &Input, &State) == MtkBatteryCoreSuccess);
    CHECK(State.PowerState == MTK_BATTERY_POWER_ONLINE);
    CHECK(Core.AcState == MtkBatteryAcUnknown);
    Input.Time100ns += 20 * SECOND;
    CHECK(MtkBatteryCoreUpdate(&Core, &Input, &State) == MtkBatteryCoreSuccess);
    CHECK(State.PowerState == 0);

    Input.AcState = MtkBatteryAcOffline;
    Input.CurrentStockUnits = 10000;
    Input.Time100ns += SECOND;
    CHECK(MtkBatteryCoreUpdate(&Core, &Input, &State) == MtkBatteryCoreSuccess);
    CHECK(State.PowerState == MTK_BATTERY_POWER_DISCHARGING);

    Input.AcState = MtkBatteryAcUnknown;
    Input.Flags &= ~MTK_BATTERY_SAMPLE_CURRENT_VALID;
    Input.Time100ns += SECOND;
    CHECK(MtkBatteryCoreUpdate(&Core, &Input, &State) == MtkBatteryCoreSuccess);
    CHECK(State.PowerState == MTK_BATTERY_POWER_DISCHARGING);

    Input.Flags |= MTK_BATTERY_SAMPLE_CURRENT_VALID;
    Input.Time100ns += SECOND;
    CHECK(MtkBatteryCoreUpdate(&Core, &Input, &State) == MtkBatteryCoreSuccess);
    CHECK(State.PowerState == (MTK_BATTERY_POWER_ONLINE | MTK_BATTERY_POWER_CHARGING));

    Input.CurrentStockUnits = 0;
    Input.Time100ns += SECOND;
    CHECK(MtkBatteryCoreUpdate(&Core, &Input, &State) == MtkBatteryCoreSuccess);
    CHECK(State.PowerState == 0);

    Input.AcState = MtkBatteryAcOnline;
    Input.Time100ns += SECOND;
    CHECK(MtkBatteryCoreUpdate(&Core, &Input, &State) == MtkBatteryCoreSuccess);
    MtkBatteryCoreSuspend(&Core);
    Input.AcState = MtkBatteryAcUnknown;
    Input.Time100ns += SECOND;
    CHECK(MtkBatteryCoreUpdate(&Core, &Input, &State) == MtkBatteryCoreSuccess);
    CHECK(State.PowerState == 0);
  }

  /* A charger reading can also carry AC state across a brief bus outage. */
  MtkBatteryCoreInitialize(&Core);
  {
    MTK_BATTERY_SAMPLE Input = Sample(3900, 0, 100 * SECOND, MtkBatteryChargerNotCharging);
    CHECK(Run(&Core, Input, &State) && State.PowerState == MTK_BATTERY_POWER_ONLINE);
    Input.ChargerState = MtkBatteryChargerUnknown;
    Input.Time100ns += 10 * SECOND;
    CHECK(Run(&Core, Input, &State) && State.PowerState == MTK_BATTERY_POWER_ONLINE);
    CHECK(Core.AcState == MtkBatteryAcUnknown);
    Input.Time100ns += 11 * SECOND;
    CHECK(Run(&Core, Input, &State) && State.PowerState == 0);

    Input.ChargerState = MtkBatteryChargerNotCharging;
    Input.Time100ns += SECOND;
    CHECK(Run(&Core, Input, &State) && State.PowerState == MTK_BATTERY_POWER_ONLINE);
    Input.ChargerState = MtkBatteryChargerUnknown;
    Input.AcState = MtkBatteryAcOffline;
    Input.Time100ns += SECOND;
    CHECK(Run(&Core, Input, &State) && State.PowerState == MTK_BATTERY_POWER_DISCHARGING);

    Input.ChargerState = MtkBatteryChargerOffline;
    Input.AcState = MtkBatteryAcOnline;
    Input.Time100ns += SECOND;
    CHECK(Run(&Core, Input, &State) && State.PowerState == MTK_BATTERY_POWER_DISCHARGING);
    Input.ChargerState = MtkBatteryChargerUnknown;
    Input.AcState = MtkBatteryAcUnknown;
    Input.Time100ns += SECOND;
    CHECK(Run(&Core, Input, &State) && State.PowerState == MTK_BATTERY_POWER_DISCHARGING);
    MtkBatteryCoreSuspend(&Core);
    Input.Time100ns += SECOND;
    CHECK(Run(&Core, Input, &State) && State.PowerState == 0);
  }

  /* Resume: offline the whole time, a higher relaxed voltage adds nothing;
   * with a charger it re-anchors to the voltage. */
  MtkBatteryCoreInitialize(&Core);
  Time = 100 * SECOND;
  CHECK(Run(&Core, Sample(3800, -5000, Time, MtkBatteryChargerOffline), &State));
  BeforeState = State;
  MtkBatteryCoreSuspend(&Core);
  CHECK(Core.ReanchorOnNextSample != 0);
  Time += 3600 * SECOND;
  CHECK(Run(&Core, Sample(3950, 0, Time, MtkBatteryChargerOffline), &State));
  CHECK(Core.ReanchorOnNextSample == 0 && State.RemainingMahTenth == BeforeState.RemainingMahTenth);
  MtkBatteryCoreSuspend(&Core);
  Time += 3600 * SECOND;
  CHECK(Run(&Core, Sample(3950, 0, Time, MtkBatteryChargerCharging), &State));
  CHECK(State.RemainingMahTenth > BeforeState.RemainingMahTenth);
  /* A long gap without suspend re-anchors too. */
  Before = Core;
  Time += 301 * SECOND;
  CHECK(Run(&Core, Sample(3700, 0, Time, MtkBatteryChargerCharging), &State));
  CHECK((State.Flags & MTK_BATTERY_STATE_ANCHORED) != 0U &&
        State.RemainingMahTenth < Before.RemainingMahTenth);

  /* Resume unplugged after suspending on AC. A later independent gap
   * must not promote a higher unloaded voltage to additional charge. */
  MtkBatteryCoreInitialize(&Core);
  Time = 100 * SECOND;
  CHECK(Run(&Core, Sample(3800, 0, Time, MtkBatteryChargerCharging), &State));
  MtkBatteryCoreSuspend(&Core);
  CHECK(Core.OnlineAtSuspend && Core.ReanchorOnNextSample);
  Time += 300 * SECOND;
  CHECK(!Run(&Core, Sample(0, 0, Time, MtkBatteryChargerOffline), &State));
  CHECK(Core.OnlineAtSuspend && Core.ReanchorOnNextSample);
  CHECK(Run(&Core, Sample(3800, 0, Time, MtkBatteryChargerOffline), &State));
  CHECK(!Core.OnlineAtSuspend && !Core.ReanchorOnNextSample && !Core.LastOnline);
  BeforeState = State;
  Time += 301 * SECOND;
  CHECK(Run(&Core, Sample(3950, 0, Time, MtkBatteryChargerOffline), &State));
  CHECK((State.Flags & MTK_BATTERY_STATE_ANCHORED) &&
        State.RemainingMahTenth == BeforeState.RemainingMahTenth &&
        State.UiPercent == BeforeState.UiPercent);
  Time += 301 * SECOND;
  CHECK(Run(&Core, Sample(3950, 0, Time, MtkBatteryChargerCharging), &State));
  CHECK(State.RemainingMahTenth > BeforeState.RemainingMahTenth);

  /* Bad samples change nothing. */
  Before = Core;
  BeforeState = State;
  CHECK(!Run(&Core, Sample(1000, 0, Time + SECOND, MtkBatteryChargerCharging), &State));
  CHECK(!Run(&Core, Sample(3900, 0, Time - SECOND, MtkBatteryChargerCharging), &State));
  CHECK(!Run(&Core, Sample(3900, 200000, Time + SECOND, MtkBatteryChargerCharging), &State));
  CHECK(!Run(&Core, Sample(3900, 0, Time + SECOND, (MTK_BATTERY_CHARGER_STATE)9), &State));
  CHECK(Core.RemainingMahTenth == Before.RemainingMahTenth &&
        Core.LastSampleTime100ns == Before.LastSampleTime100ns &&
        State.RemainingMahTenth == BeforeState.RemainingMahTenth);

  /* Notification masks. */
  {
    MTK_BATTERY_STATE Transition = {0};
    Transition.PowerState = MTK_BATTERY_POWER_DISCHARGING;
    CHECK(MtkBatteryCoreNotificationSatisfied(&Transition, MTK_BATTERY_POWER_DISCHARGING, 0,
                                              UINT32_MAX));
    Transition.PowerState |= MTK_BATTERY_POWER_CRITICAL;
    CHECK(!MtkBatteryCoreNotificationSatisfied(&Transition, MTK_BATTERY_POWER_DISCHARGING, 0,
                                               UINT32_MAX));
    Transition.PowerState = 0;
    CHECK(MtkBatteryCoreNotificationSatisfied(&Transition, 0, 0, UINT32_MAX));
  }

  /* Hardware wakes around a capacity crossing. Windows is notified
   * using the fresh estimate, including the strict boundary and UI rounding. */
  {
    MTK_BATTERY_STATE Transition = {
      .FullMahTenth = 20000, .RemainingMahTenth = 10000,
      .FullCapacityMwh = 6600, .RemainingCapacityMwh = 3300,
      .PowerState = MTK_BATTERY_POWER_ONLINE
    };
    uint32_t Low, High;
    MtkBatteryCoreTripDistances(&Transition, 3300, 3300, &Low, &High);
    CHECK(Low == 101 && High == 100);
    MtkBatteryCoreTripDistances(&Transition, 0, UINT32_MAX, &Low, &High);
    CHECK(Low == 0 && High == 0);
    Transition.PowerState = MTK_BATTERY_POWER_DISCHARGING;
    MtkBatteryCoreTripDistances(&Transition, 0, UINT32_MAX, &Low, &High);
    CHECK(Low == 9101 && High == 0);
    MtkBatteryCoreTripDistances(&Transition, 3500, 6600, &Low, &High);
    CHECK(Low == 9101 && High == 0);
    Transition.RemainingMahTenth = 9700; /* software UI is still at 50 % */
    MtkBatteryCoreTripDistances(&Transition, 3300, 0, &Low, &High);
    CHECK(Low == 1 && High == 0);
    Transition.RemainingCapacityMwh = 264;
    Transition.RemainingMahTenth = 800;
    MtkBatteryCoreTripDistances(&Transition, 0, UINT32_MAX, &Low, &High);
    CHECK(Low == 101 && High == 0);
    Transition.PowerState |= MTK_BATTERY_POWER_CRITICAL;
    MtkBatteryCoreTripDistances(&Transition, 0, UINT32_MAX, &Low, &High);
    CHECK(Low == 0 && High == 0);
  }

  {
    MTK_BATTERY_SAMPLE Input = Sample(3900, 0, SECOND, MtkBatteryChargerUnknown);
    Input.Flags |= MTK_BATTERY_SAMPLE_SOC_VALID;
    Input.SocPercent = 63;
    MtkBatteryCoreInitialize(&Core);
    CHECK(Run(&Core, Input, &State));
    CHECK((State.Flags & MTK_BATTERY_STATE_SOC_SEED) != 0U);
    CHECK(State.RemainingMahTenth ==
          (int32_t)((int64_t)63 * MTK_BATTERY_PROFILE_Q_MAH_TENTH / 100));
    CHECK(State.StateOfCharge10000 ==
          (int32_t)((int64_t)State.RemainingMahTenth * 10000 /
                    MTK_BATTERY_PROFILE_Q_MAH_TENTH));

    MtkBatteryCoreInitialize(&Core);
    Input.Flags &= ~MTK_BATTERY_SAMPLE_SOC_VALID;
    CHECK(Run(&Core, Input, &State));
    CHECK((State.Flags & MTK_BATTERY_STATE_SOC_SEED) == 0U);

  }

  printf("MtkBatteryCoreTest passed, checks=%u\n", Checks);
  return 0;
}
