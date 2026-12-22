/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * State of charge for the T70 Pro battery, following the stock MediaTek gauge:
 *  - capacity: the stock profile depth at vboot (QMAX_SEL=1), not the table
 *    depth and not the reference q_max placeholder;
 *  - start: the saved charge goes on, with what a stock kernel counted since
 *    when it left another value in its gauge SOC register. Without a saved
 *    charge, or when it does not agree with the voltage, the voltage decides;
 *  - voltage: the profile OCV with the stock IR compensation,
 *    OCV = V - I * (R_profile + com-fg-meter-resistance). Board, connector and
 *    polarisation are not in the profile. Stock allows for 200 mOhm in all when
 *    it compares voltages, so the middle is taken. A voltage at a smaller load
 *    replaces such a charge. Its load is the largest of the last half hour;
 *  - otherwise coulomb counting of the stock 0.1 mA current. A sample without a
 *    current holds the charge;
 *  - shown percentage: as the stock daemon moves it (libfgauge_gm30.so
 *    fg_update_fg_bat_int2_threshold(), daemon_fg_bat_int2_l_handler(),
 *    daemon_fg_bat_int2_h_handler(), fg_uisoc_init_update()). It follows the
 *    charge in steps of 0.5 %, up to 100 % at 80 % of the table (device tree
 *    g-fg-pseudo100) and down to 1 % where the battery cannot carry the average
 *    load any more. Falling, it closes in on the gauge. A corrected charge does
 *    not move it (UISOC_UPDATE_TYPE 0). The low-voltage sequence takes the last
 *    percent, and 0 % stays for 40 s before shutdown. Stock also holds 100 % on
 *    the charger until the gauge has lost 10 %. That is left out.
 * Integer arithmetic only: it also runs in the kernel driver.
 */
#include "BatteryCore.h"
#include <limits.h>
#include <stddef.h>

#include "StockProfile.h"

#define MTK_BATTERY_SOURCE_CURRENT_TO_MA 10
/* com-fg-meter-resistance; com-r-fg-value is 0. */
#define MTK_BATTERY_COMPENSATION_TENTH_MOHM 100
#define MTK_BATTERY_MAX_SAMPLE_GAP_100NS UINT64_C(3000000000)
#define MTK_BATTERY_COULOMB_DIVISOR INT64_C(72000000000) /* 2 x 3600 s in 100 ns */
/* When stock cannot tell whether the battery stayed, it keeps the saved charge
 * if its OCV is within 40 mV of the measured one (mtk_battery.h
 * HWOCV_OLDOCV_DIFF) or up to 100 mV above the voltage at the power-on current
 * of 500 mA (VBAT_OLDOCV_DIFF, POWERON_SYSTEM_IBOOT). Windows cannot read what
 * was used while it was off, so it applies that at every start. */
#define MTK_BATTERY_OCV_DIFF_TENTH_MV 400
#define MTK_BATTERY_LOADED_TENTH_MOHM 2000
/* At run time it takes a voltage for the OCV after 32 minutes at rest
 * (mt6358-gauge.c zcv_intr_threshold_set(), ZCV_SUSPEND_TIME). */
#define MTK_BATTERY_REST_100NS UINT64_C(19200000000)
/* The average load is that of a minute (mtk_battery_daemon.c fg_update_sw_iavg()). */
#define MTK_BATTERY_AVERAGE_100NS UINT64_C(600000000)
#define MTK_BATTERY_CURRENT_DEADBAND_MA 20
/* DIFF_SOC_SETTING: the shown percentage moves in steps of 0.5 %. */
#define MTK_BATTERY_SHOWN_FULL 200
#define MTK_BATTERY_SHOWN_LEAST 2
/* 1 % per DISCHARGE_TRACKING_TIME in the low-voltage sequence and per
 * CHARGE_TRACKING_TIME after charge termination. */
#define MTK_BATTERY_LOW_STEP_100NS UINT64_C(100000000)
#define MTK_BATTERY_DONE_STEP_100NS UINT64_C(600000000)
#define MTK_BATTERY_ZERO_HOLD_100NS UINT64_C(400000000)
/* From 5 % on, each percent lasts no longer than the average load needs for 1 %
 * of the charge, or 15 minutes if that is more (fg_ui_low_lim_time(),
 * mtk_battery.h UI_LOW_LIMIT_TIME). */
#define MTK_BATTERY_SHOWN_LOW 10
#define MTK_BATTERY_SHOWN_LOW_100NS UINT64_C(9000000000)
/* Stock low-battery sequence: armed below 3.45 V, the shown percentage then
 * falls 1 % per step while the system voltage averages below 3.36 V
 * (3.35 V below 5 C). */
#define MTK_BATTERY_LOW_ARM_MV 3450
#define MTK_BATTERY_LOW_DISARM_MV 3500
#define MTK_BATTERY_LOW_SYSTEM_MV 3360
#define MTK_BATTERY_LOW_SYSTEM_COLD_MV 3350
#define MTK_BATTERY_LOW_COLD_DECI_C 50
/* The charger's CV and its REG06 recharge threshold, 100 mV below the CV. */
#define MTK_BATTERY_RECHARGE_MV (4400 - 100)
/* Backstop below the stock sequence: nearly empty under any load. */
#define MTK_BATTERY_CRITICAL_AVERAGE_MV 3300

static int32_t
Interpolate (
  int32_t X1,
  int32_t Y1,
  int32_t X2,
  int32_t Y2,
  int32_t X
  )
{
  int64_t Denominator = (int64_t)X2 - X1;
  int64_t Value;

  if (Denominator == 0) {
    return Y2;
  }
  Value = ((int64_t)Y2 - Y1) * ((int64_t)X - X1);
  Value /= Denominator;
  Value += Y1;
  if (Value > INT32_MAX) {
    return INT32_MAX;
  }
  if (Value < INT32_MIN) {
    return INT32_MIN;
  }
  return (int32_t)Value;
}

typedef struct {
  int32_t Mah[MTK_BATTERY_PROFILE_POINTS];
  int32_t Ocv[MTK_BATTERY_PROFILE_POINTS];
  int32_t Resistance[MTK_BATTERY_PROFILE_POINTS];
} PROFILE;

static void
BuildProfile (
  int32_t TemperatureDeciC,
  PROFILE *Profile
  )
{
  unsigned High;
  unsigned Low;
  unsigned Index;

  if (TemperatureDeciC >= MtkBatteryProfileTemperatureC[0] * 10) {
    High = Low = 0;
  } else if (TemperatureDeciC <=
             MtkBatteryProfileTemperatureC[MTK_BATTERY_PROFILE_COUNT - 1] * 10) {
    High = Low = MTK_BATTERY_PROFILE_COUNT - 1;
  } else {
    for (Low = 1; Low < MTK_BATTERY_PROFILE_COUNT - 1; ++Low) {
      if (TemperatureDeciC >= MtkBatteryProfileTemperatureC[Low] * 10) {
        break;
      }
    }
    High = Low - 1;
  }

  for (Index = 0; Index < MTK_BATTERY_PROFILE_POINTS; ++Index) {
    const MTK_BATTERY_PROFILE_POINT *H = &MtkBatteryStockProfile[High][Index];
    const MTK_BATTERY_PROFILE_POINT *L = &MtkBatteryStockProfile[Low][Index];
    int32_t TH = MtkBatteryProfileTemperatureC[High] * 10;
    int32_t TL = MtkBatteryProfileTemperatureC[Low] * 10;

    if (High == Low) {
      Profile->Mah[Index] = H->MahTenth;
      Profile->Ocv[Index] = H->VoltageTenthMv;
      Profile->Resistance[Index] = H->ResistanceTenthMilliohm;
    } else {
      Profile->Mah[Index] = Interpolate(TH, H->MahTenth, TL, L->MahTenth, TemperatureDeciC);
      Profile->Ocv[Index] = Interpolate(TH, H->VoltageTenthMv, TL, L->VoltageTenthMv,
                                        TemperatureDeciC);
      Profile->Resistance[Index] = Interpolate(TH, H->ResistanceTenthMilliohm, TL,
                                               L->ResistanceTenthMilliohm, TemperatureDeciC);
    }
  }
}

/* Depth (0.1 mAh) at an OCV (0.1 mV). The OCV falls with depth. */
static int32_t
DepthAtOcv (
  const PROFILE *Profile,
  int32_t OcvTenthMv
  )
{
  unsigned Index;

  if (OcvTenthMv >= Profile->Ocv[0]) {
    return Profile->Mah[0];
  }
  for (Index = 1; Index < MTK_BATTERY_PROFILE_POINTS; ++Index) {
    if (Profile->Ocv[Index] <= OcvTenthMv) {
      return Interpolate(Profile->Ocv[Index - 1], Profile->Mah[Index - 1],
                         Profile->Ocv[Index], Profile->Mah[Index], OcvTenthMv);
    }
  }
  return Profile->Mah[MTK_BATTERY_PROFILE_POINTS - 1];
}

/* A profile column (Ocv or Resistance) at a depth. */
static int32_t
ValueAtDepth (
  const PROFILE *Profile,
  const int32_t *Column,
  int32_t Depth
  )
{
  unsigned Index;

  if (Depth <= Profile->Mah[0]) {
    return Column[0];
  }
  for (Index = 1; Index < MTK_BATTERY_PROFILE_POINTS; ++Index) {
    if (Profile->Mah[Index] >= Depth) {
      return Interpolate(Profile->Mah[Index - 1], Column[Index - 1],
                         Profile->Mah[Index], Column[Index], Depth);
    }
  }
  return Column[MTK_BATTERY_PROFILE_POINTS - 1];
}

static int32_t
ResistanceAtOcv (
  const PROFILE *Profile,
  int32_t OcvTenthMv
  )
{
  return MTK_BATTERY_COMPENSATION_TENTH_MOHM +
    ValueAtDepth(Profile, Profile->Resistance, DepthAtOcv(Profile, OcvTenthMv));
}

/* The OCV (0.1 mV) behind a terminal voltage. */
static int32_t
MeasuredOcv (
  const PROFILE *Profile,
  int32_t VoltageMv,
  int32_t CurrentStockUnits
  )
{
  int64_t Ocv = (int64_t)VoltageMv * 10;
  int Pass;

  /* 0.1 mA x 0.1 mOhm = 1e-5 mV. Two passes settle the resistance. */
  for (Pass = 0; Pass < 2; ++Pass) {
    Ocv = (int64_t)VoltageMv * 10 - (int64_t)CurrentStockUnits *
      (ResistanceAtOcv(Profile, (int32_t)Ocv) + MTK_BATTERY_LOADED_TENTH_MOHM) / 20000;
    if (Ocv < 0) {
      Ocv = 0;
    } else if (Ocv > INT32_MAX) {
      Ocv = INT32_MAX;
    }
  }
  return (int32_t)Ocv;
}

/* How far the OCV of the right charge can be from it at a load. */
static int32_t
OcvMargin (
  const PROFILE *Profile,
  int32_t OcvTenthMv,
  int32_t Load
  )
{
  return MTK_BATTERY_OCV_DIFF_TENTH_MV + (int32_t)((int64_t)Load *
    (MTK_BATTERY_LOADED_TENTH_MOHM - ResistanceAtOcv(Profile, OcvTenthMv)) / 20000);
}

/* Remaining charge (0.1 mAh, 0..Q) at an OCV. */
static int32_t
RemainingAtOcv (
  const PROFILE *Profile,
  int32_t OcvTenthMv
  )
{
  int32_t Depth = DepthAtOcv(Profile, OcvTenthMv);

  if (Depth >= MTK_BATTERY_PROFILE_Q_MAH_TENTH) {
    return 0;
  }
  if (Depth <= 0) {
    return MTK_BATTERY_PROFILE_Q_MAH_TENTH;
  }
  return MTK_BATTERY_PROFILE_Q_MAH_TENTH - Depth;
}

static int32_t
OcvAtRemaining (
  const PROFILE *Profile,
  int32_t Remaining
  )
{
  return ValueAtDepth(Profile, Profile->Ocv, MTK_BATTERY_PROFILE_Q_MAH_TENTH - Remaining);
}

/* The charge after a stock kernel ran, with its gauge SOC before and after. It
 * goes on from its own last value (fgr_dod_init(), mtk_battery_algo.c), which
 * lacks what was used here: then the difference counts. After a full charge or
 * a start from the voltage the new value itself is right. The one nearer to
 * the OCV is taken. */
static int32_t
RemainingAfterStock (
  const PROFILE *Profile,
  int32_t Held,
  int32_t OldPercent,
  int32_t NewPercent,
  int32_t OcvTenthMv
  )
{
  int32_t Own = (int32_t)((int64_t)NewPercent * MTK_BATTERY_PROFILE_Q_MAH_TENTH / 100);
  int32_t Counted = Held + (int32_t)((int64_t)(NewPercent - OldPercent) *
                                     MTK_BATTERY_PROFILE_Q_MAH_TENTH / 100);
  int32_t OwnError, CountedError;

  if (Counted < 0) {
    Counted = 0;
  } else if (Counted > MTK_BATTERY_PROFILE_Q_MAH_TENTH) {
    Counted = MTK_BATTERY_PROFILE_Q_MAH_TENTH;
  }
  OwnError = OcvAtRemaining(Profile, Own) - OcvTenthMv;
  CountedError = OcvAtRemaining(Profile, Counted) - OcvTenthMv;
  if (OwnError < 0) OwnError = -OwnError;
  if (CountedError < 0) CountedError = -CountedError;
  return OwnError < CountedError ? Own : Counted;
}

int32_t
MtkBatteryCoreFullMahTenth (
  void
  )
{
  return MTK_BATTERY_PROFILE_Q_MAH_TENTH;
}

int32_t
MtkBatteryCoreDesignCapacityMwh (
  void
  )
{
  return (int32_t)(((int64_t)MTK_BATTERY_PROFILE_Q_MAH_TENTH *
                    MTK_BATTERY_PROFILE_NOMINAL_MV) / 10000);
}

int32_t
MtkBatteryCoreOcvSoc (
  int32_t VoltageMv,
  int32_t CurrentStockUnits,
  int32_t TemperatureDeciC,
  uint8_t CurrentValid
  )
{
  PROFILE Profile;
  int32_t Ocv;

  BuildProfile(TemperatureDeciC, &Profile);
  Ocv = MeasuredOcv(&Profile, VoltageMv, CurrentValid ? CurrentStockUnits : 0);
  return (int32_t)(((int64_t)RemainingAtOcv(&Profile, Ocv) * 10000) /
                   MTK_BATTERY_PROFILE_Q_MAH_TENTH);
}

void
MtkBatteryCoreInitialize (
  MTK_BATTERY_CORE *Core
  )
{
  if (Core == NULL) {
    return;
  }
  *Core = (MTK_BATTERY_CORE){0};
  Core->ShownHalves = -1;
  Core->AcState = MtkBatteryAcUnknown;
}

void
MtkBatteryCoreSuspend (
  MTK_BATTERY_CORE *Core
  )
{
  if (Core == NULL) {
    return;
  }
  Core->LastKnownAcTime100ns = 0;
  Core->LastSampleTime100ns = 0;
  Core->LastCurrentTime100ns = 0;
}

int
MtkBatteryCoreSave (
  const MTK_BATTERY_CORE *Core,
  MTK_BATTERY_SAVED *Saved
  )
{
  if (Core == NULL || Saved == NULL || !Core->Initialized) {
    return 0;
  }
  Saved->Version = MTK_BATTERY_SAVED_VERSION;
  Saved->RemainingMahTenth = Core->RemainingMahTenth;
  Saved->AnchorLoad = Core->AnchorLoad;
  Saved->ShownHalves = Core->ShownHalves;
  Saved->StoredSocPercent = Core->StoredSocPercent;
  return 1;
}

void
MtkBatteryCoreRestore (
  MTK_BATTERY_CORE *Core,
  const MTK_BATTERY_SAVED *Saved
  )
{
  if (Core == NULL || Saved == NULL || Saved->Version != MTK_BATTERY_SAVED_VERSION ||
      Saved->RemainingMahTenth < 0 ||
      Saved->RemainingMahTenth > MTK_BATTERY_PROFILE_Q_MAH_TENTH || Saved->AnchorLoad < 0 ||
      Saved->ShownHalves < 0 || Saved->ShownHalves > MTK_BATTERY_SHOWN_FULL ||
      Saved->StoredSocPercent > 100U) {
    return;
  }
  Core->RemainingMahTenth = Saved->RemainingMahTenth;
  Core->ShownMahTenth = Saved->RemainingMahTenth;
  Core->AnchorLoad = Saved->AnchorLoad;
  Core->ShownHalves = Saved->ShownHalves;
  Core->StoredSocPercent = (uint8_t)Saved->StoredSocPercent;
  Core->Initialized = 1;
}

void
MtkBatteryCoreSetDischarged (
  MTK_BATTERY_CORE *Core,
  uint64_t DischargedMahTenth
  )
{
  if (Core != NULL) {
    Core->DischargedMahTenth = DischargedMahTenth;
  }
}

static int32_t
ClampRemaining (
  MTK_BATTERY_CORE *Core,
  int64_t Remaining
  )
{
  if (Remaining <= 0) {
    Core->CoulombRemainder = 0;
    return 0;
  }
  if (Remaining >= MTK_BATTERY_PROFILE_Q_MAH_TENTH) {
    Core->CoulombRemainder = 0;
    return MTK_BATTERY_PROFILE_Q_MAH_TENTH;
  }
  return (int32_t)Remaining;
}

/* Charge at which the shown percentage reaches 100 %. */
static int32_t
ShownFullCharge (
  int32_t FullMahTenth
  )
{
  return (int32_t)((int64_t)FullMahTenth * MTK_BATTERY_PROFILE_PSEUDO100 / 100);
}

/* The largest charge with which this load pulls the battery below the system
 * voltage, at most half (fg_loading_factor_compensate()). */
static int32_t
EmptyCharge (
  const PROFILE *Profile,
  int32_t Load
  )
{
  int32_t Depth = Profile->Mah[0];
  int32_t Margin, DeeperMargin = 0;
  unsigned Index;

  if (Load <= 0) {
    return 0;
  }
  for (Index = MTK_BATTERY_PROFILE_POINTS; Index-- > 0U;) {
    /* 0.1 mA x 0.1 mOhm = 1e-5 mV. */
    Margin = Profile->Ocv[Index] - MTK_BATTERY_PROFILE_SYSTEM_TENTH_MV - (int32_t)((int64_t)Load *
      (Profile->Resistance[Index] + MTK_BATTERY_COMPENSATION_TENTH_MOHM) / 10000);
    if (Margin > 0) {
      Depth = Index == MTK_BATTERY_PROFILE_POINTS - 1U ? Profile->Mah[Index] :
        Interpolate(Margin, Profile->Mah[Index], DeeperMargin, Profile->Mah[Index + 1U], 0);
      break;
    }
    DeeperMargin = Margin;
  }
  if (Depth >= MTK_BATTERY_PROFILE_Q_MAH_TENTH) {
    return 0;
  }
  return Depth < MTK_BATTERY_PROFILE_Q_MAH_TENTH / 2 ? MTK_BATTERY_PROFILE_Q_MAH_TENTH / 2 :
    MTK_BATTERY_PROFILE_Q_MAH_TENTH - Depth;
}

/* The count does not go below these while the battery voltage is there
 * (mtk_battery.h UI_LOW_LIMIT_SOC, UI_LOW_LIMIT_VTH). */
static int32_t
ShownFloor (
  int32_t VoltageMv
  )
{
  return VoltageMv >= 3590 ? MTK_BATTERY_SHOWN_LOW : VoltageMv >= 3570 ? 8 :
    VoltageMv >= 3540 ? 6 : VoltageMv >= 3450 ? 4 : MTK_BATTERY_SHOWN_LEAST;
}

/* Charge for the next step up or down: what is left to that end point, spread
 * evenly, at least 0.1 % of the capacity. A percentage above the gauge falls
 * faster by their ratio, at most twice as fast. */
static int32_t
StepCharge (
  int32_t FullMahTenth,
  int32_t EmptyMahTenth,
  int32_t ShownMahTenth,
  int32_t ShownHalves,
  int32_t Step
  )
{
  const int64_t Gauge = (int64_t)ShownMahTenth * MTK_BATTERY_SHOWN_FULL;
  const int64_t Shown = (int64_t)FullMahTenth * ShownHalves;
  int64_t Charge = Step > 0 ?
    ((int64_t)ShownFullCharge(FullMahTenth) - ShownMahTenth) / (MTK_BATTERY_SHOWN_FULL - ShownHalves) :
    ((int64_t)ShownMahTenth - EmptyMahTenth) / ShownHalves;

  if (Charge < FullMahTenth / 1000) {
    Charge = FullMahTenth / 1000;
  }
  if (Step < 0 && Shown > Gauge && ShownMahTenth >= FullMahTenth / 100) {
    Charge = 2 * Gauge > Shown ? Charge * Gauge / Shown : Charge / 2;
  }
  return (int32_t)Charge;
}

static void
StepShown (
  MTK_BATTERY_CORE *Core,
  int32_t EmptyMahTenth,
  int32_t Floor
  )
{
  for (;;) {
    int32_t Moved = Core->RemainingMahTenth - Core->ShownMahTenth;
    int32_t Step = Moved > 0 ? 1 : -1;
    int32_t Charge;

    if (Moved == 0 || (Step > 0 ? Core->ShownHalves >= MTK_BATTERY_SHOWN_FULL
                                : Core->ShownHalves <= Floor)) {
      Core->ShownMahTenth = Core->RemainingMahTenth;
      return;
    }
    Charge = Step * StepCharge(MTK_BATTERY_PROFILE_Q_MAH_TENTH, EmptyMahTenth,
                               Core->ShownMahTenth, Core->ShownHalves, Step);
    if (Step > 0 ? Moved < Charge : Moved > Charge) {
      return;
    }
    Core->ShownMahTenth += Charge;
    Core->ShownHalves += Step;
  }
}

MTK_BATTERY_CORE_RESULT
MtkBatteryCoreUpdate (
  MTK_BATTERY_CORE *Core,
  const MTK_BATTERY_SAMPLE *Sample,
  MTK_BATTERY_STATE *State
  )
{
  PROFILE Profile;
  MTK_BATTERY_CORE Next;
  MTK_BATTERY_STATE Out;
  MTK_BATTERY_AC_STATE AcState;
  uint8_t CurrentValid;
  uint8_t ChargingCurrent;
  uint8_t TemperatureValid;
  uint8_t ChargerKnown;
  uint8_t Discharging;
  uint8_t Online;
  uint8_t Done, DoneConflict;
  uint8_t First, Counting, Judge;
  uint8_t Seeded = 0;
  uint8_t Anchored = 0;
  uint8_t Low;
  int32_t Temperature;
  int32_t Ocv;
  int32_t Load;
  int32_t CurrentMa;
  int32_t SystemMv;
  int32_t Empty;
  int64_t Remaining;
  uint64_t Now;

  if (Core == NULL || Sample == NULL || State == NULL) {
    return MtkBatteryCoreInvalid;
  }
  CurrentValid = (uint8_t)((Sample->Flags & MTK_BATTERY_SAMPLE_CURRENT_VALID) != 0U);
  TemperatureValid = (uint8_t)((Sample->Flags & MTK_BATTERY_SAMPLE_TEMPERATURE_VALID) != 0U);
  Now = Sample->Time100ns;
  if (Sample->VoltageMv < 2500 || Sample->VoltageMv > 5000 || Now == 0 ||
      (CurrentValid && (Sample->CurrentStockUnits < -100000 ||
                        Sample->CurrentStockUnits > 100000)) ||
      (TemperatureValid && (Sample->TemperatureDeciC < -500 ||
                            Sample->TemperatureDeciC > 800)) ||
      Sample->StoredSocPercent > 100U ||
      (unsigned)Sample->AcState > MtkBatteryAcOnline ||
      (unsigned)Sample->ChargerState > MtkBatteryChargerNotCharging) {
    return MtkBatteryCoreInvalid;
  }
  if (Core->Initialized && Now < Core->LastSampleTime100ns) {
    return MtkBatteryCoreInvalid;
  }

  Next = *Core;
  Temperature = TemperatureValid ? Sample->TemperatureDeciC : 250;
  CurrentMa = CurrentValid ? Sample->CurrentStockUnits / MTK_BATTERY_SOURCE_CURRENT_TO_MA : 0;
  ChargingCurrent = (uint8_t)(CurrentValid && CurrentMa > MTK_BATTERY_CURRENT_DEADBAND_MA);
  Discharging = (uint8_t)(CurrentValid && CurrentMa < -MTK_BATTERY_CURRENT_DEADBAND_MA);
  ChargerKnown = (uint8_t)(Sample->ChargerState != MtkBatteryChargerUnknown);
  Done = (uint8_t)(Sample->ChargerState == MtkBatteryChargerDone);
  /* A latched CHG_STAT can outlive its power source. Never replace the gauge
   * with full below the recharge threshold or while draining. */
  DoneConflict = (uint8_t)(Done && (Sample->VoltageMv < MTK_BATTERY_RECHARGE_MV || Discharging));
  if (DoneConflict) Done = 0;
  Next.AcState = Sample->AcState;
  /* The charger is the preferred source. Cache its confirmed AC state too,
   * since an I2C failure can make both the charger and ACST unreadable. */
  AcState = Sample->AcState;
  if (Next.LastKnownAcTime100ns && (Now < Next.LastKnownAcTime100ns ||
      Now - Next.LastKnownAcTime100ns > MTK_BATTERY_AC_CACHE_MAX_AGE_100NS)) {
    Next.LastKnownAcTime100ns = 0;
  }
  if (ChargerKnown) {
    AcState = Sample->ChargerState == MtkBatteryChargerOffline ?
      MtkBatteryAcOffline : MtkBatteryAcOnline;
  }
  if (AcState != MtkBatteryAcUnknown) {
    Next.LastKnownAcState = AcState;
    Next.LastKnownAcTime100ns = Now;
  } else if (ChargingCurrent) {
    AcState = MtkBatteryAcOnline;
    if (Next.LastKnownAcState == MtkBatteryAcOffline) {
      Next.LastKnownAcTime100ns = 0;
    }
  } else if (Next.LastKnownAcTime100ns != 0) {
    AcState = Next.LastKnownAcState;
  }
  Online = (uint8_t)(AcState == MtkBatteryAcOnline);

  BuildProfile(Temperature, &Profile);
  Ocv = MeasuredOcv(&Profile, Sample->VoltageMv, CurrentValid ? Sample->CurrentStockUnits : 0);
  Load = !CurrentValid ? INT32_MAX :
    Sample->CurrentStockUnits < 0 ? -Sample->CurrentStockUnits : Sample->CurrentStockUnits;
  First = (uint8_t)(Next.LastSampleTime100ns == 0);
  Counting = (uint8_t)(CurrentValid && Next.LastCurrentTime100ns != 0 &&
                       Now - Next.LastCurrentTime100ns <= MTK_BATTERY_MAX_SAMPLE_GAP_100NS);
  if (Counting) {
    Next.AverageSum += ((int64_t)Sample->CurrentStockUnits + Next.LastCurrentStockUnits) *
      (int64_t)(Now - Next.LastCurrentTime100ns);
    if (Now - Next.AverageTime100ns >= MTK_BATTERY_AVERAGE_100NS) {
      Next.AverageLoad = Next.AverageSum >= 0 ? 0 :
        (int32_t)(-Next.AverageSum / (int64_t)(2U * (Now - Next.AverageTime100ns)));
      Next.AverageSum = 0;
      Next.AverageTime100ns = Now;
    }
  } else if (CurrentValid || Done) {
    Next.AverageLoad = 0;
    Next.AverageSum = 0;
    Next.AverageTime100ns = Now;
  }

  if (Sample->Flags & MTK_BATTERY_SAMPLE_STORED_SOC) {
    if (Next.Initialized && Next.StoredSocPercent != 0 && Sample->StoredSocPercent != 0 &&
        Sample->StoredSocPercent != Next.StoredSocPercent) {
      Next.RemainingMahTenth = RemainingAfterStock(&Profile, Next.RemainingMahTenth,
        Next.StoredSocPercent, Sample->StoredSocPercent, Ocv);
      Seeded = 1;
    }
    Next.StoredSocPercent = Sample->StoredSocPercent;
  }
  /* After a gap only the present load is known. */
  Judge = (uint8_t)(Seeded || (CurrentValid && !Counting));
  if (Judge) {
    Next.CheckLoad = INT32_MAX;
  } else if (CurrentValid) {
    if (Load < Next.RestLoad) {
      Load = Next.RestLoad;
    }
    Next.RestLoad = Load;
    Judge = (uint8_t)(Now - Next.RestTime100ns >= MTK_BATTERY_REST_100NS);
  }
  if (Judge) {
    Next.RestTime100ns = Now;
    Next.RestLoad = 0;
  }
  /* The lighter the load, the closer the check. A voltage beyond the table is
   * full or empty. */
  if (Judge && Load < Next.CheckLoad) {
    int32_t Margin = OcvMargin(&Profile, Ocv, Load);
    int32_t Difference = OcvAtRemaining(&Profile, Next.RemainingMahTenth) -
      OcvAtRemaining(&Profile, RemainingAtOcv(&Profile, Ocv));
    if (Difference < -Margin || Difference > Margin) {
      Next.AnchorLoad = INT32_MAX;
    }
    Next.CheckLoad = Load;
  }

  if (!Next.Initialized || (Judge && !Done && Load < Next.AnchorLoad)) {
    Remaining = RemainingAtOcv(&Profile, Ocv);
    if (Next.AnchorLoad == INT32_MAX) {
      Next.ShownHalves = -1;
    }
    Next.AnchorLoad = Load;
    Next.CheckLoad = 0;
    Anchored = 1;
  } else if (Seeded || !Counting) {
    Remaining = Next.RemainingMahTenth;
  } else {
    int64_t Sum = (int64_t)Sample->CurrentStockUnits + Next.LastCurrentStockUnits;
    int64_t Total = Sum * (int64_t)(Now - Next.LastCurrentTime100ns) + Next.CoulombRemainder;
    int64_t Delta = Total / MTK_BATTERY_COULOMB_DIVISOR;

    Next.CoulombRemainder = Total - Delta * MTK_BATTERY_COULOMB_DIVISOR;
    Remaining = (int64_t)Next.RemainingMahTenth + Delta;
    if (Delta < 0) {
      Next.DischargedMahTenth += (uint64_t)(-Delta);
    }
  }
  /* Charge termination is the stock full calibration point. */
  if (Done) {
    Remaining = MTK_BATTERY_PROFILE_Q_MAH_TENTH;
    Next.AnchorLoad = 0;
    Next.CheckLoad = 0;
  }
  Next.RemainingMahTenth = ClampRemaining(&Next, Remaining);
  Next.LastSampleTime100ns = Now;
  if (CurrentValid || Done) {
    Next.LastCurrentTime100ns = Now;
    Next.LastCurrentStockUnits = CurrentValid ? Sample->CurrentStockUnits : 0;
  }

  SystemMv = Sample->SystemVoltageMv != 0U ? Sample->SystemVoltageMv : Sample->VoltageMv;
  Next.AverageVoltageMv = First ? SystemMv : (Next.AverageVoltageMv + SystemMv) / 2;
  if (Sample->VoltageMv < MTK_BATTERY_LOW_ARM_MV) {
    Next.LowVoltageArmed = 1;
  } else if (Sample->VoltageMv >= MTK_BATTERY_LOW_DISARM_MV ||
             ChargingCurrent) {
    Next.LowVoltageArmed = 0;
  }
  Low = (uint8_t)(Next.LowVoltageArmed &&
                  Next.AverageVoltageMv < (Temperature < MTK_BATTERY_LOW_COLD_DECI_C ?
                                           MTK_BATTERY_LOW_SYSTEM_COLD_MV :
                                           MTK_BATTERY_LOW_SYSTEM_MV) &&
                  !ChargingCurrent);

  Empty = EmptyCharge(&Profile, Next.AverageLoad);
  if (First) {
    Next.TrackTime100ns = Now;
  }
  if (Anchored) {
    Next.ShownMahTenth = Next.RemainingMahTenth;
  }
  if (Next.ShownHalves < 0) {
    Next.ShownHalves = (int32_t)(((int64_t)Next.RemainingMahTenth - Empty) *
      MTK_BATTERY_SHOWN_FULL / (ShownFullCharge(MTK_BATTERY_PROFILE_Q_MAH_TENTH) - Empty));
  } else if (Low || Done) {
    if (Now - Next.TrackTime100ns >= (Low ? MTK_BATTERY_LOW_STEP_100NS :
                                            MTK_BATTERY_DONE_STEP_100NS)) {
      Next.ShownHalves += Low ? -2 : 2;
      Next.TrackTime100ns = Now;
    }
    Next.ShownMahTenth = Next.RemainingMahTenth;
  } else {
    StepShown(&Next, Empty, ShownFloor(Sample->VoltageMv));
    if (Next.ShownHalves <= MTK_BATTERY_SHOWN_LOW && Next.AverageLoad > 0 &&
        Now - Next.ShownTime100ns >= MTK_BATTERY_SHOWN_LOW_100NS &&
        Now - Next.ShownTime100ns >= MTK_BATTERY_PROFILE_Q_MAH_TENTH / 100 *
          UINT64_C(36000000000) / (uint32_t)Next.AverageLoad) {
      Next.ShownHalves -= 2;
    }
    Next.TrackTime100ns = Now;
  }
  if (Next.ShownHalves > MTK_BATTERY_SHOWN_FULL) {
    Next.ShownHalves = MTK_BATTERY_SHOWN_FULL;
  } else if (Next.ShownHalves < (Low ? 0 : MTK_BATTERY_SHOWN_LEAST)) {
    Next.ShownHalves = Low ? 0 : MTK_BATTERY_SHOWN_LEAST;
  }
  if (First || Next.ShownHalves != Core->ShownHalves) {
    Next.ShownTime100ns = Now;
  }
  if (Next.ShownHalves == 0) {
    if (Next.ZeroSince100ns == 0) {
      Next.ZeroSince100ns = Now;
    }
  } else {
    Next.ZeroSince100ns = 0;
  }
  Next.Initialized = 1;

  Out.FullMahTenth = MTK_BATTERY_PROFILE_Q_MAH_TENTH;
  Out.RemainingMahTenth = Next.RemainingMahTenth;
  Out.StateOfCharge10000 = (int32_t)(((int64_t)Next.RemainingMahTenth * 10000) /
                                     MTK_BATTERY_PROFILE_Q_MAH_TENTH);
  Out.ShownHalves = Next.ShownHalves;
  Out.ShownMahTenth = Next.ShownMahTenth;
  Out.EmptyMahTenth = Empty;
  Out.UiPercent = (Next.ShownHalves + 1) / 2;
  Out.FullCapacityMwh = MtkBatteryCoreDesignCapacityMwh();
  Out.RemainingCapacityMwh = (int32_t)(((int64_t)Out.FullCapacityMwh * Out.UiPercent) / 100);
  Out.VoltageMv = Sample->VoltageMv;
  Out.CurrentMa = CurrentMa;
  Out.RateMw = CurrentValid ? (int32_t)(((int64_t)CurrentMa * Sample->VoltageMv) / 1000)
                            : MTK_BATTERY_RATE_UNKNOWN;
  Out.TemperatureDeciC = Temperature;
  Out.Flags = (CurrentValid ? 0U : MTK_BATTERY_STATE_DEGRADED) |
    (TemperatureValid ? MTK_BATTERY_STATE_TEMPERATURE_VALID : 0U) |
    (Low ? MTK_BATTERY_STATE_LOW_VOLTAGE : 0U) |
    (Anchored ? MTK_BATTERY_STATE_ANCHORED : 0U) |
    (DoneConflict ? MTK_BATTERY_STATE_DONE_CONFLICT : 0U) |
    (Seeded ? MTK_BATTERY_STATE_SOC_SEED : 0U);
  Out.CycleCount = (uint32_t)(1U + Next.DischargedMahTenth /
                              (uint64_t)MTK_BATTERY_PROFILE_Q_MAH_TENTH);

  /* Charging and discharging are reported only while they happen: the
   * measured current decides, and the charger's phase only without one
   * (Microsoft "Battery and charging", Battery State). */
  Out.PowerState = 0;
  if (Online) {
    Out.PowerState = MTK_BATTERY_POWER_ONLINE;
    if (Discharging) {
      Out.PowerState |= MTK_BATTERY_POWER_DISCHARGING;
    } else if (ChargingCurrent || (!CurrentValid && !Low &&
                                   Sample->ChargerState == MtkBatteryChargerCharging)) {
      Out.PowerState |= MTK_BATTERY_POWER_CHARGING;
    }
  } else if (AcState == MtkBatteryAcOffline || Discharging) {
    Out.PowerState = MTK_BATTERY_POWER_DISCHARGING;
  }
  if ((Out.PowerState & MTK_BATTERY_POWER_CHARGING) == 0U &&
      ((Next.ShownHalves == 0 && Next.ZeroSince100ns != 0 &&
        Now - Next.ZeroSince100ns >= MTK_BATTERY_ZERO_HOLD_100NS) ||
       (!First && Next.AverageVoltageMv < MTK_BATTERY_CRITICAL_AVERAGE_MV))) {
    Out.PowerState |= MTK_BATTERY_POWER_CRITICAL;
  }

  *Core = Next;
  *State = Out;
  return MtkBatteryCoreSuccess;
}

/* The first percentage whose capacity is not below a bound. */
static int32_t
FirstPercent (const MTK_BATTERY_STATE *State, uint32_t CapacityMwh)
{
  return (int32_t)(((int64_t)CapacityMwh * 100 + State->FullCapacityMwh - 1) /
                   State->FullCapacityMwh);
}

/* Charge from now until ShownHalves has gone to another value, and 0.1 mAh for
 * the remainder of the count. */
static uint32_t
StepDistance (const MTK_BATTERY_STATE *State, int32_t Target)
{
  const int32_t Step = Target > State->ShownHalves ? 1 : -1;
  int32_t Shown = State->ShownMahTenth;
  int32_t Halves;
  int64_t Distance;

  for (Halves = State->ShownHalves; Halves != Target; Halves += Step) {
    Shown += Step * StepCharge(State->FullMahTenth, State->EmptyMahTenth, Shown, Halves, Step);
  }
  Distance = Step * ((int64_t)Shown - State->RemainingMahTenth) + 1;
  return Distance > 0 ? (uint32_t)Distance : 1U;
}

void
MtkBatteryCoreTripDistances (
  const MTK_BATTERY_STATE *State,
  uint32_t LowCapacityMwh,
  uint32_t HighCapacityMwh,
  uint32_t *LowMahTenth,
  uint32_t *HighMahTenth
  )
{
  *LowMahTenth = *HighMahTenth = 0;
  if (State == NULL || State->FullMahTenth <= 0 || State->FullCapacityMwh <= 0 ||
      State->RemainingMahTenth < 0 || State->RemainingMahTenth > State->FullMahTenth ||
      State->ShownHalves < 0 || State->ShownHalves > MTK_BATTERY_SHOWN_FULL ||
      State->UiPercent != (State->ShownHalves + 1) / 2 ||
      State->RemainingCapacityMwh != (int64_t)State->FullCapacityMwh * State->UiPercent / 100)
    return;

  const uint32_t Capacity = (uint32_t)State->RemainingCapacityMwh;
  const uint32_t FullCapacity = (uint32_t)State->FullCapacityMwh;
  const uint32_t Reserve = FullCapacity / 20U; /* BatteryInformation.DefaultAlert1 */
  /* The critical policy is watched even when the class has no wait armed. */
  if (LowCapacityMwh > Capacity)
    LowCapacityMwh = 0;
  if (((State->PowerState & MTK_BATTERY_POWER_ONLINE) == 0 ||
       (State->PowerState & MTK_BATTERY_POWER_DISCHARGING) != 0) &&
      (State->PowerState & MTK_BATTERY_POWER_CRITICAL) == 0) {
    uint32_t Guard = Capacity < Reserve ? Capacity : Reserve;
    if (LowCapacityMwh < Guard)
      LowCapacityMwh = Guard;
  }

  /* UiPercent is ShownHalves / 2, rounded up. The count does not go below 1 %:
   * there each step's charge is a wake to look at the voltage. */
  if (LowCapacityMwh) {
    *LowMahTenth = StepDistance(State, State->ShownHalves > MTK_BATTERY_SHOWN_LEAST ?
      2 * (FirstPercent(State, LowCapacityMwh) - 1) : State->ShownHalves - 1);
  }
  if (HighCapacityMwh && HighCapacityMwh < FullCapacity && Capacity <= HighCapacityMwh) {
    *HighMahTenth = StepDistance(State, 2 * FirstPercent(State, HighCapacityMwh + 1U) - 1);
  }
}

int
MtkBatteryCoreNotificationSatisfied (
  const MTK_BATTERY_STATE *State,
  uint32_t PowerStateMask,
  uint32_t LowCapacityMwh,
  uint32_t HighCapacityMwh
  )
{
  if (State == NULL) {
    return 0;
  }
  if (State->PowerState != PowerStateMask) {
    return 0;
  }
  if (LowCapacityMwh != 0 &&
      (uint32_t)State->RemainingCapacityMwh < LowCapacityMwh) {
    return 0;
  }
  if (HighCapacityMwh != 0 && HighCapacityMwh != UINT32_MAX &&
      (uint32_t)State->RemainingCapacityMwh > HighCapacityMwh) {
    return 0;
  }
  return 1;
}
