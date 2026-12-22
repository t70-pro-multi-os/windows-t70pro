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

/* A gauge that goes on with a known charge (0.01 % of the table). */
static void
Continue (
  MTK_BATTERY_CORE *Core,
  int32_t Soc10000,
  int32_t ShownHalves
  )
{
  const MTK_BATTERY_SAVED Saved = {
    MTK_BATTERY_SAVED_VERSION,
    (int32_t)((int64_t)MtkBatteryCoreFullMahTenth() * Soc10000 / 10000), 0, ShownHalves, 0
  };

  MtkBatteryCoreInitialize(Core);
  MtkBatteryCoreRestore(Core, &Saved);
}

/* The terminal voltage at which a start takes this charge from the voltage. */
static uint16_t
VoltageAt (
  int32_t Soc10000,
  int32_t CurrentStockUnits
  )
{
  uint16_t Voltage = 3300;

  while (Voltage < 4500U && MtkBatteryCoreOcvSoc(Voltage, CurrentStockUnits, 250, 1) < Soc10000) {
    ++Voltage;
  }
  return Voltage;
}

/* The stock steps as continuous curves, in %. Falling: shown / (gauge - empty)
 * per unit of charge, times shown / gauge (2 at most) while it is above it. */
static double
Falling (
  double Gauge,
  double Shown,
  double Target,
  double Empty
  )
{
  for (; Gauge > Target; Gauge -= 0.001) {
    Shown -= 0.001 * Shown / (Gauge - Empty) *
      (Shown > 2 * Gauge ? 2 : Shown > Gauge ? Shown / Gauge : 1);
  }
  return Shown;
}

static double
Rising (
  double Gauge,
  double Shown,
  double Target
  )
{
  return Target >= 80 ? 100 : 100 - (100 - Shown) * (80 - Target) / (80 - Gauge);
}

static int
Near (
  const MTK_BATTERY_STATE *State,
  double Shown
  )
{
  const double Error = State->ShownHalves / 2.0 - Shown;
  return Error > -1.0 && Error < 1.0 && State->UiPercent == (State->ShownHalves + 1) / 2;
}

/* The shown percentage of the stock daemon. */
static int
TestShown (
  void
  )
{
  static const struct { int32_t Soc, Halves, Current, Target; } Runs[] = {
    {8000, 200, -500, 4000}, {8000, 200, -500, 2000}, {8000, 200, -10000, 3000},
    {8000, 200, -20000, 3000}, {10000, 200, -10000, 5000}, {6000, 80, -10000, 3000}, {2000, 160, -500, 1500},
    {3600, 90, 10000, 6000}, {4000, 80, 10000, 7900}, {5000, 160, 10000, 7000}, {3600, 90, 10000, 8010}
  };
  const int32_t Full = MtkBatteryCoreFullMahTenth();
  MTK_BATTERY_CORE Core;
  MTK_BATTERY_STATE State;
  MTK_BATTERY_SAMPLE Input;
  uint64_t Time;
  unsigned Index;
  int32_t Load;

  /* From a voltage: 100 % at 80 % of the table. */
  for (Index = 5; Index <= 100; Index += 5) {
    MtkBatteryCoreInitialize(&Core);
    CHECK(Run(&Core, Sample(VoltageAt((int32_t)Index * 100, 0), 0, 100 * SECOND,
                            MtkBatteryChargerNotCharging), &State));
    CHECK(Near(&State, Index >= 80 ? 100 : Index * 1.25) && State.EmptyMahTenth == 0);
  }
  /* Then by charge, towards the gauge going down and towards 80 % going up. */
  for (Index = 0; Index < sizeof(Runs) / sizeof(Runs[0]); ++Index) {
    const int Down = Runs[Index].Current < 0;
    Continue(&Core, Runs[Index].Soc, Runs[Index].Halves);
    Input = Sample(VoltageAt(Runs[Index].Soc, Runs[Index].Current), Runs[Index].Current, SECOND,
                   Down ? MtkBatteryChargerOffline : MtkBatteryChargerCharging);
    do {
      CHECK(Run(&Core, Input, &State) && !(State.Flags & MTK_BATTERY_STATE_ANCHORED));
      Input.Time100ns += 10 * SECOND;
    } while (Down ? State.StateOfCharge10000 > Runs[Index].Target
                  : State.StateOfCharge10000 < Runs[Index].Target);
    CHECK(Near(&State, Down ?
      Falling(Runs[Index].Soc / 100.0, Runs[Index].Halves / 2.0, Runs[Index].Target / 100.0,
              State.EmptyMahTenth * 100.0 / Full) :
      Rising(Runs[Index].Soc / 100.0, Runs[Index].Halves / 2.0, Runs[Index].Target / 100.0)));
    CHECK(Down ? State.EmptyMahTenth > 0 : State.EmptyMahTenth == 0);
  }

  /* Empty is where a minute's average load pulls the battery to 3530 mV. */
  for (Load = 1000; Load <= 40000; Load += 3000) {
    int32_t Depth, Voltage = 0;
    Continue(&Core, 7000, 140);
    for (Time = SECOND; Time <= 71 * SECOND; Time += 10 * SECOND) {
      CHECK(Run(&Core, Sample(VoltageAt(7000, -Load), -Load, Time, MtkBatteryChargerOffline), &State));
      CHECK((State.EmptyMahTenth != 0) == (Time >= 61 * SECOND));
    }
    Depth = Full - State.EmptyMahTenth;
    for (Index = 1; Index < MTK_BATTERY_PROFILE_POINTS; ++Index) {
      const MTK_BATTERY_PROFILE_POINT *Deeper = &MtkBatteryStockProfile[1][Index];
      if (Deeper->MahTenth >= Depth) {
        const double Part = (double)(Depth - Deeper[-1].MahTenth) / (Deeper->MahTenth - Deeper[-1].MahTenth);
        Voltage = (int32_t)(Deeper[-1].VoltageTenthMv +
          Part * (Deeper->VoltageTenthMv - Deeper[-1].VoltageTenthMv) - Load / 10000.0 *
          (100 + Deeper[-1].ResistanceTenthMilliohm +
           Part * (Deeper->ResistanceTenthMilliohm - Deeper[-1].ResistanceTenthMilliohm)));
        break;
      }
    }
    CHECK(Load >= 37000 ? State.EmptyMahTenth == Full / 2 && Voltage < 35300 :
          Voltage > 35290 && Voltage < 35310);
    /* No load, no such point; nor right after a gap. */
    if (Load & 1000) {
      MtkBatteryCoreSuspend(&Core);
      CHECK(Run(&Core, Sample(VoltageAt(7000, -Load), -Load, Time, MtkBatteryChargerOffline), &State));
    } else {
      for (Index = 0; Index < 7; ++Index, Time += 10 * SECOND) {
        CHECK(Run(&Core, Sample(4000, 20000, Time, MtkBatteryChargerCharging), &State));
      }
    }
    CHECK(State.EmptyMahTenth == 0);
  }
  CHECK(Load == 40000 + 3000);

  /* The voltage holds the last percents, 15 minutes or 1 % of the charge each. */
  for (Load = 1000; Load <= 10000; Load += 9000) {
    static const struct { uint16_t VoltageMv; int32_t Halves; } Floor[] = {
      {3600, 10}, {3590, 10}, {3589, 8}, {3570, 8}, {3569, 6}, {3540, 6}, {3539, 4}, {3450, 4}, {3449, 2}
    };
    const uint64_t Wait = (Load == 1000 ? 3726U : 900U) * SECOND;
    for (Index = 0; Index < sizeof(Floor) / sizeof(Floor[0]); ++Index) {
      Continue(&Core, 600, 12);
      Core.RemainingMahTenth = Core.ShownMahTenth = Full * 6 / 100;
      Time = SECOND;
      CHECK(Run(&Core, Sample(VoltageAt(600, -Load), -Load, Time, MtkBatteryChargerOffline), &State));
      Core.RemainingMahTenth = Full / 1000; /* nearly empty: far below any step */
      Time += SECOND;
      CHECK(Run(&Core, Sample(Floor[Index].VoltageMv, -Load, Time, MtkBatteryChargerOffline), &State));
      CHECK(State.ShownHalves == Floor[Index].Halves && State.RemainingMahTenth == State.ShownMahTenth);
    }
    Continue(&Core, 600, 10);
    CHECK(Run(&Core, Sample(VoltageAt(600, -Load), -Load, SECOND, MtkBatteryChargerOffline), &State));
    for (Time = 11 * SECOND; Time < Wait + 11 * SECOND; Time += 10 * SECOND) {
      CHECK(State.ShownHalves == 10);
      CHECK(Run(&Core, Sample(3650, -Load, Time, MtkBatteryChargerOffline), &State));
    }
    CHECK(State.ShownHalves == 8);
  }
  return 0;
}

/* The comparators wake 0.1 mAh after the charge at which the class' bound is
 * crossed, never before it. The state is what the core reported last. */
static int
TestTrips (
  void
  )
{
  static const struct { int32_t Soc, Halves, Load; } States[] = {
    {9500, 200, 0}, {8000, 200, 0}, {6000, 150, 0}, {6000, 150, 10000}, {4500, 90, 0}, {4500, 90, 20000},
    {4000, 60, 0}, {2000, 51, 5000}, {1000, 25, 0}, {800, 13, 10000}
  };
  const int32_t Full = MtkBatteryCoreFullMahTenth();
  MTK_BATTERY_CORE Core, Moved;
  MTK_BATTERY_STATE State, After;
  uint32_t Low, High, Percent;
  unsigned Index;

  for (Index = 0; Index < sizeof(States) / sizeof(States[0]); ++Index) {
    const uint64_t Time = 100 * SECOND;
    Continue(&Core, States[Index].Soc, States[Index].Halves);
    CHECK(Run(&Core, Sample(VoltageAt(States[Index].Soc, 0), 0, Time, MtkBatteryChargerOffline), &State));
    Core.AverageLoad = States[Index].Load;
    Core.RemainingMahTenth -= 7; /* on the way to the next step */
    CHECK(Run(&Core, Sample(3449, 0, Time + 1, MtkBatteryChargerOffline), &State));
    CHECK(State.ShownHalves == States[Index].Halves && State.ShownMahTenth == State.RemainingMahTenth + 7 &&
          (State.EmptyMahTenth != 0) == (States[Index].Load != 0));
    for (Percent = 1; Percent <= 100; ++Percent) {
      const uint32_t Bound = (uint32_t)State.FullCapacityMwh * Percent / 100U;
      const uint32_t Guarded = Bound > (uint32_t)State.FullCapacityMwh / 20U ? Bound :
        (uint32_t)State.FullCapacityMwh / 20U;
      MtkBatteryCoreTripDistances(&State, Bound, Bound, &Low, &High);
      if (Percent <= (uint32_t)State.UiPercent) {
        CHECK(Low > 1U && Low <= (uint32_t)State.RemainingMahTenth);
        Moved = Core;
        Moved.RemainingMahTenth -= (int32_t)Low - 2;
        CHECK(Run(&Moved, Sample(3449, 0, Time + 2, MtkBatteryChargerOffline), &After) &&
              (uint32_t)After.RemainingCapacityMwh >= Guarded);
        Moved = Core;
        Moved.RemainingMahTenth -= (int32_t)Low - 1;
        CHECK(Run(&Moved, Sample(3449, 0, Time + 2, MtkBatteryChargerOffline), &After) &&
              (uint32_t)After.RemainingCapacityMwh < Guarded);
      }
      if (Percent >= (uint32_t)State.UiPercent && Percent < 100U) {
        CHECK(High > 1U);
        Moved = Core;
        Moved.RemainingMahTenth += (int32_t)High - 2;
        CHECK(Run(&Moved, Sample(4000, 0, Time + 2, MtkBatteryChargerCharging), &After) &&
              (uint32_t)After.RemainingCapacityMwh <= Bound);
        if (Moved.RemainingMahTenth < Full) {
          Moved = Core;
          Moved.RemainingMahTenth += (int32_t)High - 1;
          CHECK(Run(&Moved, Sample(4000, 0, Time + 2, MtkBatteryChargerCharging), &After) &&
                (uint32_t)After.RemainingCapacityMwh > Bound);
        }
      } else {
        CHECK(High == 0U);
      }
    }
    /* Without a wait the default alert is watched, and only while discharging. */
    MtkBatteryCoreTripDistances(&State, 0, UINT32_MAX, &Low, &High);
    CHECK(Low > 0U && High == 0U);
    State.PowerState = MTK_BATTERY_POWER_ONLINE;
    MtkBatteryCoreTripDistances(&State, 0, UINT32_MAX, &Low, &High);
    CHECK(Low == 0U && High == 0U);
    State.PowerState = MTK_BATTERY_POWER_DISCHARGING | MTK_BATTERY_POWER_CRITICAL;
    MtkBatteryCoreTripDistances(&State, 0, UINT32_MAX, &Low, &High);
    CHECK(Low == 0U && High == 0U);
    State.PowerState = MTK_BATTERY_POWER_DISCHARGING;
    --State.RemainingCapacityMwh;
    MtkBatteryCoreTripDistances(&State, 1, UINT32_MAX, &Low, &High);
    CHECK(Low == 0U && High == 0U);
  }

  /* A step takes 0.1 % of the table at least, below 1 % of it always. */
  Continue(&Core, 90, 40);
  CHECK(Run(&Core, Sample(VoltageAt(90, 0), 0, 100 * SECOND, MtkBatteryChargerOffline), &State));
  MtkBatteryCoreTripDistances(&State, (uint32_t)State.RemainingCapacityMwh, UINT32_MAX, &Low, &High);
  CHECK(State.UiPercent == 20 && Low == 2U * (uint32_t)(Full / 1000) + 1U);

  /* At the last percent only the voltage decides: a look at it every 0.1 %. */
  Continue(&Core, 100, 2);
  CHECK(Run(&Core, Sample(VoltageAt(100, 0), 0, 100 * SECOND, MtkBatteryChargerOffline), &State));
  MtkBatteryCoreTripDistances(&State, (uint32_t)State.RemainingCapacityMwh, UINT32_MAX, &Low, &High);
  CHECK(State.UiPercent == 1 && Low > (uint32_t)Full / 1000U && High == 0U);
  return 0;
}

int
main (
  void
  )
{
  MTK_BATTERY_CORE Core;
  MTK_BATTERY_CORE Before;
  MTK_BATTERY_SAVED Saved;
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
  /* Charging raises the terminal voltage above the OCV, discharging lowers it:
   * at 1 A by 95 mV in the profile and the meter, by 200 mV at most at a stock
   * start. The middle is taken. */
  CHECK(MtkBatteryCoreOcvSoc(3900, 10000, 250, 1) < MtkBatteryCoreOcvSoc(3900, 0, 250, 1));
  CHECK(MtkBatteryCoreOcvSoc(3900, -10000, 250, 1) > MtkBatteryCoreOcvSoc(3900, 0, 250, 1));
  CHECK(MtkBatteryCoreOcvSoc(4000, -10000, 250, 1) > MtkBatteryCoreOcvSoc(4145, 0, 250, 1) &&
        MtkBatteryCoreOcvSoc(4000, -10000, 250, 1) < MtkBatteryCoreOcvSoc(4150, 0, 250, 1));
  CHECK(MtkBatteryCoreOcvSoc(4150, 10000, 250, 1) > MtkBatteryCoreOcvSoc(4000, 0, 250, 1) &&
        MtkBatteryCoreOcvSoc(4150, 10000, 250, 1) < MtkBatteryCoreOcvSoc(4005, 0, 250, 1));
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

  /* Shown 100 % says nothing about the charger: status turns full only when
   * it terminates. */
  MtkBatteryCoreInitialize(&Core);
  Time = 100 * SECOND;
  CHECK(Run(&Core, Sample(4430, 2000, Time, MtkBatteryChargerCharging), &State));
  CHECK(State.UiPercent == 100 && State.StateOfCharge10000 == 10000);
  CHECK(State.PowerState == (MTK_BATTERY_POWER_ONLINE | MTK_BATTERY_POWER_CHARGING));
  Time += 10 * SECOND;
  CHECK(Run(&Core, Sample(4400, 0, Time, MtkBatteryChargerDone), &State));
  CHECK(State.UiPercent == 100 && State.PowerState == MTK_BATTERY_POWER_ONLINE);
  CHECK(State.RemainingCapacityMwh == State.FullCapacityMwh);
  /* Unplugged, 100 % holds for the first percent (KEEP_100_PERCENT). */
  for (Step = 0; Step < 200; ++Step) {
    Time += 10 * SECOND;
    CHECK(Run(&Core, Sample(4300, -5000, Time, MtkBatteryChargerOffline), &State));
    CHECK(State.StateOfCharge10000 <= 9905 || State.UiPercent == 100);
    CHECK(State.StateOfCharge10000 >= 9895 || State.UiPercent < 100);
  }
  CHECK(State.StateOfCharge10000 < 9750 && State.UiPercent == 98);
  CHECK(State.PowerState == MTK_BATTERY_POWER_DISCHARGING);

  /* Done with the shown value below 100: it climbs 1 % per minute, but the
   * battery takes no current, so it does not report charging. */
  MtkBatteryCoreInitialize(&Core);
  Time = 100 * SECOND;
  CHECK(Run(&Core, Sample(4100, 10000, Time, MtkBatteryChargerCharging), &State));
  Previous = State.UiPercent;
  CHECK(Previous < 97);
  for (Step = 1; Step <= 18; ++Step) {
    Time += 10 * SECOND;
    CHECK(Run(&Core, Sample(4400, 0, Time, MtkBatteryChargerDone), &State));
    CHECK(State.UiPercent == Previous + Step / 6 && State.PowerState == MTK_BATTERY_POWER_ONLINE);
  }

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
  {
    /* The recharge threshold: 100 mV below the 4.4 V CV. */
    MTK_BATTERY_SAMPLE Input = Sample(4299, 0, 100 * SECOND, MtkBatteryChargerDone);
    MtkBatteryCoreInitialize(&Core);
    CHECK(Run(&Core, Input, &State));
    CHECK((State.Flags & MTK_BATTERY_STATE_DONE_CONFLICT) && State.StateOfCharge10000 < 10000);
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

  /* A charging phase without a net current is neither charging nor
   * discharging; without a current reading the phase decides. */
  MtkBatteryCoreInitialize(&Core);
  {
    MTK_BATTERY_SAMPLE Input = Sample(3900, 100, 100 * SECOND, MtkBatteryChargerCharging);
    CHECK(Run(&Core, Input, &State) && State.PowerState == MTK_BATTERY_POWER_ONLINE);
    Input.Flags = 0;
    Input.Time100ns += SECOND;
    CHECK(Run(&Core, Input, &State) &&
          State.PowerState == (MTK_BATTERY_POWER_ONLINE | MTK_BATTERY_POWER_CHARGING));
    Input = Sample(3900, -8560, Input.Time100ns + SECOND, MtkBatteryChargerCharging);
    CHECK(Run(&Core, Input, &State) &&
          State.PowerState == (MTK_BATTERY_POWER_ONLINE | MTK_BATTERY_POWER_DISCHARGING));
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

  /* Without a saved charge the voltage decides. Its error grows with the load,
   * and polarisation outlasts it: only half an hour of smaller loads corrects
   * the gauge. The shown percentage goes on from where it is. */
  MtkBatteryCoreInitialize(&Core);
  CHECK(!MtkBatteryCoreSave(&Core, &Saved));
  Time = 100 * SECOND;
  CHECK(Run(&Core, Sample(3700, -8560, Time, MtkBatteryChargerOffline), &State));
  CHECK((State.Flags & MTK_BATTERY_STATE_ANCHORED) != 0U &&
        State.StateOfCharge10000 == MtkBatteryCoreOcvSoc(3700, -8560, 250, 1));
  BeforeState = State;
  Time += 10 * SECOND;
  CHECK(Run(&Core, Sample(3650, -9000, Time, MtkBatteryChargerOffline), &State));
  CHECK((State.Flags & MTK_BATTERY_STATE_ANCHORED) == 0U &&
        State.RemainingMahTenth == BeforeState.RemainingMahTenth - 24);
  /* The first half hour has the 900 mA in it, the second is quiet. */
  for (Step = 2; Step < 384; ++Step) {
    Time += 10 * SECOND;
    CHECK(Run(&Core, Sample(3850, -900, Time, MtkBatteryChargerOffline), &State));
    CHECK((State.Flags & MTK_BATTERY_STATE_ANCHORED) == 0U && Core.AnchorLoad == 8560);
  }
  Previous = State.ShownHalves;
  Time += 10 * SECOND;
  CHECK(Run(&Core, Sample(3850, -900, Time, MtkBatteryChargerOffline), &State));
  CHECK((State.Flags & MTK_BATTERY_STATE_ANCHORED) != 0U && Core.AnchorLoad == 900 &&
        State.StateOfCharge10000 == MtkBatteryCoreOcvSoc(3850, -900, 250, 1) &&
        State.StateOfCharge10000 > BeforeState.StateOfCharge10000 + 500 &&
        State.ShownHalves == Previous && State.ShownMahTenth == State.RemainingMahTenth);
  BeforeState = State;
  Time += 10 * SECOND;
  CHECK(Run(&Core, Sample(3700, -8560, Time, MtkBatteryChargerOffline), &State));
  CHECK((State.Flags & MTK_BATTERY_STATE_ANCHORED) == 0U &&
        State.RemainingMahTenth == BeforeState.RemainingMahTenth - 13);
  /* Charge termination is exact. No voltage replaces it. */
  MtkBatteryCoreInitialize(&Core);
  Time = 100 * SECOND;
  CHECK(Run(&Core, Sample(4100, 10000, Time, MtkBatteryChargerCharging), &State));
  Time += 10 * SECOND;
  CHECK(Run(&Core, Sample(4400, 0, Time, MtkBatteryChargerDone), &State));
  CHECK(Core.AnchorLoad == 0 && (State.Flags & MTK_BATTERY_STATE_ANCHORED) == 0U);
  Time += 10 * SECOND;
  CHECK(Run(&Core, Sample(4300, 0, Time, MtkBatteryChargerOffline), &State));
  CHECK((State.Flags & MTK_BATTERY_STATE_ANCHORED) == 0U && State.StateOfCharge10000 == 10000);

  /* Nothing is counted over a suspend or a long gap: the charge is held and
   * checked against the voltage, closest at the lightest load. */
  for (unsigned Gap = 0; Gap <= 1; ++Gap) {
    static const struct { uint16_t VoltageMv; int32_t Current; uint8_t Agrees; } Held[] = {
      {3620, -9000, 1}, {3550, -9000, 0}, {3770, -9000, 0}, /* 48, 118 and -102 mV off, 88 mV allowed */
      {3980, 9000, 1}, {4050, 9000, 0}, {3830, 9000, 0},    /* -49, -119 and 101 mV */
      {3837, -100, 1}, {3842, -100, 0}, {3761, -100, 1}, {3756, -100, 0}
    };
    for (Step = 0; Step < (int)(sizeof(Held) / sizeof(Held[0])); ++Step) {
      MtkBatteryCoreInitialize(&Core);
      Time = 100 * SECOND;
      CHECK(Run(&Core, Sample(3800, 0, Time, MtkBatteryChargerCharging), &State));
      BeforeState = State;
      if (Gap) {
        Time += 301 * SECOND;
      } else {
        MtkBatteryCoreSuspend(&Core);
        Time += SECOND;
        CHECK(!Run(&Core, Sample(0, 0, Time, MtkBatteryChargerOffline), &State));
      }
      CHECK(Run(&Core, Sample(Held[Step].VoltageMv, Held[Step].Current, Time,
                              MtkBatteryChargerUnknown), &State));
      CHECK(((State.Flags & MTK_BATTERY_STATE_ANCHORED) == 0U) == Held[Step].Agrees);
      if (Held[Step].Agrees) {
        CHECK(State.RemainingMahTenth == BeforeState.RemainingMahTenth &&
              State.UiPercent == BeforeState.UiPercent);
      } else {
        CHECK(State.StateOfCharge10000 == MtkBatteryCoreOcvSoc(
                Held[Step].VoltageMv, Held[Step].Current, 250, 1) && Core.CheckLoad == 0 &&
              Near(&State, State.StateOfCharge10000 / 80.0));
      }
    }
    /* A charge that agreed under load is checked again at a lighter one. */
    MtkBatteryCoreInitialize(&Core);
    CHECK(Run(&Core, Sample(3800, 0, 100 * SECOND, MtkBatteryChargerCharging), &State));
    MtkBatteryCoreSuspend(&Core);
    CHECK(Run(&Core, Sample(3620, -9000, 200 * SECOND, MtkBatteryChargerOffline), &State));
    CHECK(Core.CheckLoad == 9000);
    CHECK(Run(&Core, Sample(3750, -9500, 210 * SECOND, MtkBatteryChargerOffline), &State));
    CHECK((State.Flags & MTK_BATTERY_STATE_ANCHORED) == 0U && Core.CheckLoad == 9000);
    for (Step = 22; Step <= 404; ++Step) {
      CHECK(Run(&Core, Sample(3740, -100, Step * 10 * SECOND, MtkBatteryChargerOffline), &State));
      CHECK(((State.Flags & MTK_BATTERY_STATE_ANCHORED) != 0U) == (Step == 404));
    }
    CHECK(Core.CheckLoad == 0 && Core.AnchorLoad == 100 &&
          State.StateOfCharge10000 == MtkBatteryCoreOcvSoc(3740, -100, 250, 1));
  }
  /* Right after half an hour at 500 mA the voltage is still low by more than
   * the present load explains. */
  MtkBatteryCoreInitialize(&Core);
  CHECK(Run(&Core, Sample(3800, 0, 100 * SECOND, MtkBatteryChargerCharging), &State));
  MtkBatteryCoreSuspend(&Core);
  CHECK(Run(&Core, Sample(3620, -9000, 200 * SECOND, MtkBatteryChargerOffline), &State));
  for (Step = 21; Step < 212; ++Step) {
    CHECK(Run(&Core, Sample(3720, -5000, Step * 10 * SECOND, MtkBatteryChargerOffline), &State));
  }
  CHECK(Run(&Core, Sample(3740, -100, 2120 * SECOND, MtkBatteryChargerOffline), &State));
  CHECK((State.Flags & MTK_BATTERY_STATE_ANCHORED) == 0U && Core.AnchorLoad == 0 &&
        Core.CheckLoad == 5000);
  /* A full battery on the charger reads above the table and stays full. */
  MtkBatteryCoreInitialize(&Core);
  CHECK(Run(&Core, Sample(4395, 0, 100 * SECOND, MtkBatteryChargerDone), &State));
  CHECK(State.UiPercent == 100);
  MtkBatteryCoreSuspend(&Core);
  CHECK(Run(&Core, Sample(4395, 10, 200 * SECOND, MtkBatteryChargerCharging), &State));
  CHECK((State.Flags & MTK_BATTERY_STATE_ANCHORED) == 0U && State.UiPercent == 100);

  /* A restart goes on with the saved charge and the shown percentage. */
  MtkBatteryCoreInitialize(&Core);
  {
    MTK_BATTERY_SAMPLE Input = Sample(3850, -900, 100 * SECOND, MtkBatteryChargerOffline);
    MTK_BATTERY_SAVED Bad;
    Input.Flags |= MTK_BATTERY_SAMPLE_STORED_SOC;
    Input.StoredSocPercent = 30;
    CHECK(Run(&Core, Input, &State)); /* of unknown age: not a start value */
    CHECK((State.Flags & (MTK_BATTERY_STATE_ANCHORED | MTK_BATTERY_STATE_SOC_SEED)) ==
          MTK_BATTERY_STATE_ANCHORED && State.UiPercent > 40 && Core.StoredSocPercent == 30);
    BeforeState = State;
    CHECK(MtkBatteryCoreSave(&Core, &Saved) && Saved.Version == MTK_BATTERY_SAVED_VERSION &&
          Saved.RemainingMahTenth == State.RemainingMahTenth && Saved.AnchorLoad == 900 &&
          Saved.ShownHalves == State.ShownHalves && Saved.StoredSocPercent == 30);

    MtkBatteryCoreInitialize(&Core);
    MtkBatteryCoreRestore(&Core, &Saved);
    Input.Time100ns = 5 * SECOND;
    Input.VoltageMv = 3700;
    Input.CurrentStockUnits = -8560;
    Before = Core;
    CHECK(Run(&Core, Input, &State));
    CHECK((State.Flags & (MTK_BATTERY_STATE_ANCHORED | MTK_BATTERY_STATE_SOC_SEED)) == 0U &&
          State.RemainingMahTenth == BeforeState.RemainingMahTenth &&
          State.ShownHalves == BeforeState.ShownHalves && Core.CheckLoad == 8560);
    /* A register that could not be read says nothing either. */
    Core = Before;
    Input.StoredSocPercent = 0;
    CHECK(Run(&Core, Input, &State) && State.RemainingMahTenth == BeforeState.RemainingMahTenth);

    /* It changed: a stock kernel went on from its own last value, so what it
     * counted is the difference; or its value is right by itself, after a full
     * charge or a start from the voltage. The voltage tells which. */
    {
      const int32_t Full = MtkBatteryCoreFullMahTenth();
      static const struct { uint16_t VoltageMv; uint8_t Old, New, Counted; } Stock[] = {
        {3700, 30, 25, 1}, {3900, 30, 70, 0}, {3700, 88, 47, 0}, {4080, 30, 71, 1}
      };
      for (Step = 0; Step < (int)(sizeof(Stock) / sizeof(Stock[0])); ++Step) {
        int32_t Expected = Stock[Step].Counted ?
          Saved.RemainingMahTenth + (Stock[Step].New - Stock[Step].Old) * Full / 100 :
          Stock[Step].New * Full / 100;
        Core = Before;
        Core.StoredSocPercent = Stock[Step].Old;
        Input.VoltageMv = Stock[Step].VoltageMv;
        Input.StoredSocPercent = Stock[Step].New;
        CHECK(Run(&Core, Input, &State));
        CHECK((State.Flags & (MTK_BATTERY_STATE_ANCHORED | MTK_BATTERY_STATE_SOC_SEED)) ==
              MTK_BATTERY_STATE_SOC_SEED && State.RemainingMahTenth == Expected);
        CHECK(Near(&State, Expected < Saved.RemainingMahTenth ?
          Falling(Saved.RemainingMahTenth * 100.0 / Full, Saved.ShownHalves / 2.0,
                  Expected * 100.0 / Full, 0) :
          Rising(Saved.RemainingMahTenth * 100.0 / Full, Saved.ShownHalves / 2.0,
                 Expected * 100.0 / Full)));
        CHECK(Core.StoredSocPercent == Stock[Step].New);
        Input.Time100ns += 10 * SECOND;
        CHECK(Run(&Core, Input, &State));
        CHECK((State.Flags & MTK_BATTERY_STATE_SOC_SEED) == 0U &&
              State.RemainingMahTenth == Expected - 23);
        Input.Time100ns -= 10 * SECOND;
      }
    }
    /* Neither agrees with the voltage. */
    Core = Before;
    Input.VoltageMv = 3850;
    Input.CurrentStockUnits = -900;
    Input.StoredSocPercent = 95;
    CHECK(Run(&Core, Input, &State));
    CHECK((State.Flags & MTK_BATTERY_STATE_ANCHORED) != 0U &&
          State.StateOfCharge10000 == MtkBatteryCoreOcvSoc(3850, -900, 250, 1) &&
          Near(&State, State.StateOfCharge10000 / 80.0));

    /* The first sample after a restart has no voltage average yet. */
    Bad = Saved;
    Bad.ShownHalves = 0;
    Bad.RemainingMahTenth = 0;
    MtkBatteryCoreInitialize(&Core);
    MtkBatteryCoreRestore(&Core, &Bad);
    CHECK(Run(&Core, Sample(3290, -10000, 5 * SECOND, MtkBatteryChargerOffline), &State));
    CHECK(Core.AverageVoltageMv == 3290 && (State.PowerState & MTK_BATTERY_POWER_CRITICAL) == 0U);
    CHECK(Run(&Core, Sample(3290, -10000, 15 * SECOND, MtkBatteryChargerOffline), &State));
    CHECK((State.PowerState & MTK_BATTERY_POWER_CRITICAL) != 0U);

    for (Step = 0; Step < 8; ++Step) {
      Bad = Saved;
      if (Step == 0) Bad.Version++;
      if (Step == 1) Bad.RemainingMahTenth = -1;
      if (Step == 2) Bad.RemainingMahTenth = MtkBatteryCoreFullMahTenth() + 1;
      if (Step == 3) Bad.AnchorLoad = -1;
      if (Step == 4) Bad.ShownHalves = -1;
      if (Step == 5) Bad.ShownHalves = 201;
      if (Step == 6) Bad.StoredSocPercent = 101;
      MtkBatteryCoreInitialize(&Core);
      MtkBatteryCoreRestore(&Core, &Bad);
      CHECK(Core.Initialized == (Step == 7) &&
            Core.RemainingMahTenth == (Step == 7 ? Saved.RemainingMahTenth : 0));
    }

    /* The shown percentage goes on from where it was, too. */
    Bad = Saved;
    Bad.ShownHalves += 6;
    MtkBatteryCoreInitialize(&Core);
    MtkBatteryCoreRestore(&Core, &Bad);
    CHECK(Run(&Core, Sample(3700, -8560, 5 * SECOND, MtkBatteryChargerOffline), &State));
    CHECK(State.ShownHalves == Bad.ShownHalves);
    CHECK(Run(&Core, Sample(3700, -8560, 15 * SECOND, MtkBatteryChargerOffline), &State));
    CHECK(State.ShownHalves == Bad.ShownHalves);
    /* A charge from a loaded voltage gives way to a start at a lighter load. */
    Bad = Saved;
    Bad.AnchorLoad = 8560;
    MtkBatteryCoreInitialize(&Core);
    MtkBatteryCoreRestore(&Core, &Bad);
    CHECK(Run(&Core, Sample(3840, -1200, 5 * SECOND, MtkBatteryChargerOffline), &State));
    CHECK((State.Flags & MTK_BATTERY_STATE_ANCHORED) != 0U && Core.AnchorLoad == 1200 &&
          State.ShownHalves == Bad.ShownHalves);
  }

  /* Bad samples change nothing. */
  MtkBatteryCoreInitialize(&Core);
  CHECK(Run(&Core, Sample(3800, 0, Time, MtkBatteryChargerCharging), &State));
  Before = Core;
  BeforeState = State;
  CHECK(!Run(&Core, Sample(1000, 0, Time + SECOND, MtkBatteryChargerCharging), &State));
  CHECK(!Run(&Core, Sample(3900, 0, Time - SECOND, MtkBatteryChargerCharging), &State));
  CHECK(!Run(&Core, Sample(3900, 200000, Time + SECOND, MtkBatteryChargerCharging), &State));
  CHECK(!Run(&Core, Sample(3900, 0, Time + SECOND, (MTK_BATTERY_CHARGER_STATE)9), &State));
  {
    MTK_BATTERY_SAMPLE Input = Sample(3900, 0, Time + SECOND, MtkBatteryChargerCharging);
    Input.StoredSocPercent = 101;
    CHECK(!Run(&Core, Input, &State));
  }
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

  /* A first sample without a current reads a loaded battery low. The first
   * current corrects both the gauge and the shown percentage at once. */
  {
    MTK_BATTERY_SAMPLE Input = Sample(3700, -8560, 100 * SECOND, MtkBatteryChargerCharging);
    Input.Flags = MTK_BATTERY_SAMPLE_TEMPERATURE_VALID;
    MtkBatteryCoreInitialize(&Core);
    CHECK(Run(&Core, Input, &State));
    Previous = State.UiPercent;
    CHECK(State.StateOfCharge10000 == MtkBatteryCoreOcvSoc(3700, 0, 250, 0));
    Input.Flags |= MTK_BATTERY_SAMPLE_CURRENT_VALID;
    Input.Time100ns += 2 * SECOND;
    CHECK(Run(&Core, Input, &State));
    CHECK((State.Flags & MTK_BATTERY_STATE_ANCHORED) != 0U && State.UiPercent > Previous + 10);
    CHECK(State.StateOfCharge10000 == MtkBatteryCoreOcvSoc(3700, -8560, 250, 1));

    /* Later samples without a current hold the charge, and the counting goes
     * on from the last current once it is back. */
    BeforeState = State;
    Input.Flags = 0;
    Input.VoltageMv = 3500;
    for (Step = 0; Step < 5; ++Step) {
      Input.Time100ns += 10 * SECOND;
      CHECK(Run(&Core, Input, &State));
      CHECK(State.RemainingMahTenth == BeforeState.RemainingMahTenth &&
            State.UiPercent == BeforeState.UiPercent &&
            (State.Flags & MTK_BATTERY_STATE_DEGRADED) != 0U);
    }
    Input = Sample(3700, -8560, Input.Time100ns + 10 * SECOND, MtkBatteryChargerCharging);
    CHECK(Run(&Core, Input, &State));
    CHECK(State.RemainingMahTenth == BeforeState.RemainingMahTenth - 8560 * 60 / 3600);

    /* After a resume it is checked once there is a current. */
    MtkBatteryCoreSuspend(&Core);
    BeforeState = State;
    Input.Flags = 0;
    Input.Time100ns += 3600 * SECOND;
    CHECK(Run(&Core, Input, &State) && State.RemainingMahTenth == BeforeState.RemainingMahTenth);
    Input = Sample(3950, -4000, Input.Time100ns + 10 * SECOND, MtkBatteryChargerOffline);
    CHECK(Run(&Core, Input, &State));
    CHECK((State.Flags & MTK_BATTERY_STATE_ANCHORED) != 0U &&
          State.StateOfCharge10000 == MtkBatteryCoreOcvSoc(3950, -4000, 250, 1));
  }

  Step = TestShown();
  if (Step == 0) {
    Step = TestTrips();
  }
  if (Step != 0) {
    return Step;
  }

  printf("MtkBatteryCoreTest passed, checks=%u\n", Checks);
  return 0;
}
