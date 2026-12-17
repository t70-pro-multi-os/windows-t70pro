/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * State of charge for the T70 Pro battery, following the stock MediaTek gauge:
 *  - capacity: the stock profile depth at vboot (QMAX_SEL=1), not the table
 *    depth and not the reference q_max placeholder;
 *  - anchor: the profile OCV with the stock IR compensation,
 *    OCV = V - I * (R_profile + fg-meter-resistance + r-fg-value);
 *  - between anchors: coulomb counting of the stock 0.1 mA current;
 *  - shown percentage: the stock UI rules (1 % steps toward the gauge, 100 %
 *    only at charge termination, 100 % kept for the first 1 %, 1 % held until
 *    the low-voltage sequence, then 0 % for 40 s before shutdown).
 * Integer arithmetic only: it also runs in the kernel driver.
 */
#include "BatteryCore.h"
#include <limits.h>
#include <stddef.h>

#include "StockProfile.h"

#define MTK_BATTERY_SOURCE_CURRENT_TO_MA 10
/* fg-meter-resistance 70 (7 mOhm) + r-fg-value 5 mOhm, in 0.1 mOhm. */
#define MTK_BATTERY_COMPENSATION_TENTH_MOHM 120
#define MTK_BATTERY_MAX_SAMPLE_GAP_100NS UINT64_C(3000000000)
#define MTK_BATTERY_COULOMB_DIVISOR INT64_C(72000000000) /* 2 x 3600 s in 100 ns */
#define MTK_BATTERY_CURRENT_DEADBAND_MA 20
#define MTK_BATTERY_UI_STEP_100NS UINT64_C(100000000)
#define MTK_BATTERY_ZERO_HOLD_100NS UINT64_C(400000000)
/* Stock low-battery sequence: armed below 3.45 V, the shown percentage then
 * falls 1 % per step while the system voltage averages below 3.36 V
 * (3.35 V below 5 C). */
#define MTK_BATTERY_LOW_ARM_MV 3450
#define MTK_BATTERY_LOW_DISARM_MV 3500
#define MTK_BATTERY_LOW_SYSTEM_MV 3360
#define MTK_BATTERY_LOW_SYSTEM_COLD_MV 3350
#define MTK_BATTERY_LOW_COLD_DECI_C 50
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

static int32_t
ResistanceAtDepth (
  const PROFILE *Profile,
  int32_t Depth
  )
{
  unsigned Index;

  if (Depth <= Profile->Mah[0]) {
    return Profile->Resistance[0];
  }
  for (Index = 1; Index < MTK_BATTERY_PROFILE_POINTS; ++Index) {
    if (Profile->Mah[Index] >= Depth) {
      return Interpolate(Profile->Mah[Index - 1], Profile->Resistance[Index - 1],
                         Profile->Mah[Index], Profile->Resistance[Index], Depth);
    }
  }
  return Profile->Resistance[MTK_BATTERY_PROFILE_POINTS - 1];
}

/* Remaining charge (0.1 mAh, 0..Q) that the voltage indicates. */
static int32_t
EstimateRemaining (
  const PROFILE *Profile,
  int32_t VoltageMv,
  int32_t CurrentStockUnits,
  uint8_t CurrentValid
  )
{
  int32_t Voltage = VoltageMv * 10;
  int32_t Depth = DepthAtOcv(Profile, Voltage);
  int Pass;

  if (CurrentValid) {
    /* 0.1 mA x 0.1 mOhm = 1e-5 mV. Two passes settle the resistance. */
    for (Pass = 0; Pass < 2; ++Pass) {
      int64_t Resistance = (int64_t)ResistanceAtDepth(Profile, Depth) +
        MTK_BATTERY_COMPENSATION_TENTH_MOHM;
      int64_t Ocv = (int64_t)Voltage - ((int64_t)CurrentStockUnits * Resistance) / 10000;
      if (Ocv < 0) {
        Ocv = 0;
      } else if (Ocv > INT32_MAX) {
        Ocv = INT32_MAX;
      }
      Depth = DepthAtOcv(Profile, (int32_t)Ocv);
    }
  }
  if (Depth >= MTK_BATTERY_PROFILE_Q_MAH_TENTH) {
    return 0;
  }
  if (Depth <= 0) {
    return MTK_BATTERY_PROFILE_Q_MAH_TENTH;
  }
  return MTK_BATTERY_PROFILE_Q_MAH_TENTH - Depth;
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

  BuildProfile(TemperatureDeciC, &Profile);
  return (int32_t)(((int64_t)EstimateRemaining(&Profile, VoltageMv, CurrentStockUnits,
                                               CurrentValid) * 10000) /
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
  Core->UiPercent = -1;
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
  Core->CoulombRemainder = 0;
  Core->LastCurrentValid = 0;
  Core->LastKnownAcTime100ns = 0;
  Core->OnlineAtSuspend = Core->LastOnline;
  Core->ReanchorOnNextSample = 1;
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
  uint8_t Online;
  uint8_t Done, DoneConflict;
  uint8_t Anchored = 0;
  uint8_t Low;
  uint8_t SocSeedValid;
  uint8_t SocSeeded = 0;
  int32_t Temperature;
  int32_t Estimate;
  int32_t CurrentMa;
  int32_t Target;
  int32_t SystemMv;
  int64_t Remaining;
  uint64_t Now;

  if (Core == NULL || Sample == NULL || State == NULL) {
    return MtkBatteryCoreInvalid;
  }
  CurrentValid = (uint8_t)((Sample->Flags & MTK_BATTERY_SAMPLE_CURRENT_VALID) != 0U);
  TemperatureValid = (uint8_t)((Sample->Flags & MTK_BATTERY_SAMPLE_TEMPERATURE_VALID) != 0U);
  SocSeedValid = (uint8_t)((Sample->Flags & MTK_BATTERY_SAMPLE_SOC_VALID) != 0U);
  Now = Sample->Time100ns;
  if (Sample->VoltageMv < 2500 || Sample->VoltageMv > 5000 || Now == 0 ||
      (CurrentValid && (Sample->CurrentStockUnits < -100000 ||
                        Sample->CurrentStockUnits > 100000)) ||
      (TemperatureValid && (Sample->TemperatureDeciC < -500 ||
                            Sample->TemperatureDeciC > 800)) ||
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
  ChargerKnown = (uint8_t)(Sample->ChargerState != MtkBatteryChargerUnknown);
  Done = (uint8_t)(Sample->ChargerState == MtkBatteryChargerDone);
  /* A latched CHG_STAT can outlive its power source. REG06 selects
   * recharge 100 mV below the target (4400 or JEITA 4288 mV). Never
   * replace the gauge with full while below that window or draining.
   * With no verified target use the lower of the two supported CVs. */
  int32_t Cv = Sample->ChargeCvMv == 4400U ? 4400 : 4288;
  DoneConflict = (uint8_t)(Done && (Sample->VoltageMv < Cv - 100 ||
    (CurrentValid && CurrentMa < -MTK_BATTERY_CURRENT_DEADBAND_MA)));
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
  Estimate = EstimateRemaining(&Profile, Sample->VoltageMv, Sample->CurrentStockUnits,
                               CurrentValid);

  if (!Next.Initialized) {
    Remaining = Estimate;
    if (SocSeedValid) {
      /* The stock driver seeds its estimate from the FG_AL SOC. */
      Remaining = (int64_t)Sample->SocPercent * MTK_BATTERY_PROFILE_Q_MAH_TENTH / 100;
      SocSeeded = 1;
    }
    Anchored = 1;
  } else if (Next.ReanchorOnNextSample || Next.LastSampleTime100ns == 0 ||
             Now - Next.LastSampleTime100ns > MTK_BATTERY_MAX_SAMPLE_GAP_100NS) {
    /* Nothing was counted over the gap. Without a charger during it the
     * battery cannot have gained charge, whatever the voltage says. */
    Remaining = Estimate;
    if (SocSeedValid) {
      Remaining = (int64_t)Sample->SocPercent * MTK_BATTERY_PROFILE_Q_MAH_TENTH / 100;
      SocSeeded = 1;
    } else if (!Online && !Next.OnlineAtSuspend && !Next.LastOnline &&
        Estimate > Next.RemainingMahTenth) {
      Remaining = Next.RemainingMahTenth;
    }
    Next.CoulombRemainder = 0;
    Anchored = 1;
  } else if (!CurrentValid) {
    Remaining = Estimate;
  } else {
    int64_t Sum = (int64_t)Sample->CurrentStockUnits +
      (Next.LastCurrentValid ? Next.LastCurrentStockUnits : Sample->CurrentStockUnits);
    int64_t Total = Sum * (int64_t)(Now - Next.LastSampleTime100ns) + Next.CoulombRemainder;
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
  }
  Next.RemainingMahTenth = ClampRemaining(&Next, Remaining);
  Next.LastSampleTime100ns = Now;
  Next.LastCurrentStockUnits = Sample->CurrentStockUnits;
  Next.LastCurrentValid = CurrentValid;
  Next.ReanchorOnNextSample = 0;
  /* The suspend-time source belongs to exactly one gap. A subsequent
   * missed poll while unplugged must not inherit it as charging evidence. */
  Next.OnlineAtSuspend = 0;
  Next.LastOnline = Online;

  SystemMv = Sample->SystemVoltageMv != 0U ? Sample->SystemVoltageMv : Sample->VoltageMv;
  Next.AverageVoltageMv = (!Next.Initialized || Anchored) ? SystemMv
                                                          : (Next.AverageVoltageMv + SystemMv) / 2;
  if (Sample->VoltageMv < MTK_BATTERY_LOW_ARM_MV) {
    Next.LowVoltageArmed = 1;
  } else if (Sample->VoltageMv >= MTK_BATTERY_LOW_DISARM_MV ||
             (CurrentValid && CurrentMa > MTK_BATTERY_CURRENT_DEADBAND_MA)) {
    Next.LowVoltageArmed = 0;
  }
  Low = (uint8_t)(Next.LowVoltageArmed &&
                  Next.AverageVoltageMv < (Temperature < MTK_BATTERY_LOW_COLD_DECI_C ?
                                           MTK_BATTERY_LOW_SYSTEM_COLD_MV :
                                           MTK_BATTERY_LOW_SYSTEM_MV) &&
                  !(CurrentValid && CurrentMa > MTK_BATTERY_CURRENT_DEADBAND_MA));

  Target = (int32_t)(((int64_t)Next.RemainingMahTenth * 100 +
                      MTK_BATTERY_PROFILE_Q_MAH_TENTH / 2) / MTK_BATTERY_PROFILE_Q_MAH_TENTH);
  if (Done) {
    Target = 100;
  } else if (ChargerKnown && Target > 99) {
    Target = 99;
  }
  if (Next.UiPercent < 0) {
    Next.UiPercent = Target;
    if (!Low && Next.UiPercent < 1) {
      Next.UiPercent = 1;
    }
    Next.UiStepTime100ns = Now;
  } else if (Now - Next.UiStepTime100ns >= MTK_BATTERY_UI_STEP_100NS) {
    uint8_t Up = (uint8_t)(!Low &&
      (Done || (Online && (!CurrentValid || CurrentMa >= -MTK_BATTERY_CURRENT_DEADBAND_MA)) ||
       (CurrentValid && CurrentMa > MTK_BATTERY_CURRENT_DEADBAND_MA)));
    uint8_t Down = (uint8_t)(Low ||
      (!Done && (CurrentValid ? CurrentMa <= MTK_BATTERY_CURRENT_DEADBAND_MA : !Online)));

    if (Low) {
      if (Next.UiPercent > 0) {
        Next.UiPercent--;
      }
    } else if (Target > Next.UiPercent && Up) {
      Next.UiPercent++;
    } else if (Target < Next.UiPercent && Down &&
               !(Next.UiPercent == 100 && Target > 98)) {
      Next.UiPercent--;
    }
    if (!Low && Next.UiPercent < 1) {
      Next.UiPercent = 1;
    }
    Next.UiStepTime100ns = Now;
  }
  if (Next.UiPercent == 0) {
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
  Out.UiPercent = Next.UiPercent;
  Out.FullCapacityMwh = MtkBatteryCoreDesignCapacityMwh();
  Out.RemainingCapacityMwh = (int32_t)(((int64_t)Out.FullCapacityMwh * Next.UiPercent) / 100);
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
    (SocSeeded ? MTK_BATTERY_STATE_SOC_SEED : 0U);
  Out.CycleCount = (uint32_t)(1U + Next.DischargedMahTenth /
                              (uint64_t)MTK_BATTERY_PROFILE_Q_MAH_TENTH);

  Out.PowerState = 0;
  if (ChargerKnown) {
    switch (Sample->ChargerState) {
    case MtkBatteryChargerOffline:
      Out.PowerState = MTK_BATTERY_POWER_DISCHARGING;
      break;
    case MtkBatteryChargerCharging:
    case MtkBatteryChargerDone:
      Out.PowerState = MTK_BATTERY_POWER_ONLINE;
      if (CurrentValid && CurrentMa < -MTK_BATTERY_CURRENT_DEADBAND_MA) {
        Out.PowerState |= MTK_BATTERY_POWER_DISCHARGING;
      } else if (!Low && (!DoneConflict || ChargingCurrent) && (!Done || Next.UiPercent < 100)) {
        /* A charger phase alone cannot mask a low system voltage when
         * net charging current is absent or unavailable. */
        Out.PowerState |= MTK_BATTERY_POWER_CHARGING;
      }
      break;
    default:
      Out.PowerState = MTK_BATTERY_POWER_ONLINE;
      if (CurrentValid && CurrentMa < -MTK_BATTERY_CURRENT_DEADBAND_MA) {
        Out.PowerState |= MTK_BATTERY_POWER_DISCHARGING;
      }
      break;
    }
  } else if (Online) {
    Out.PowerState = MTK_BATTERY_POWER_ONLINE;
    if (ChargingCurrent) {
      Out.PowerState |= MTK_BATTERY_POWER_CHARGING;
    } else if (CurrentValid && CurrentMa < -MTK_BATTERY_CURRENT_DEADBAND_MA) {
      Out.PowerState |= MTK_BATTERY_POWER_DISCHARGING;
    }
  } else if (AcState == MtkBatteryAcOffline ||
             (CurrentValid && CurrentMa < -MTK_BATTERY_CURRENT_DEADBAND_MA)) {
    Out.PowerState = MTK_BATTERY_POWER_DISCHARGING;
  }
  if ((Out.PowerState & MTK_BATTERY_POWER_CHARGING) == 0U &&
      ((Next.UiPercent == 0 && Next.ZeroSince100ns != 0 &&
        Now - Next.ZeroSince100ns >= MTK_BATTERY_ZERO_HOLD_100NS) ||
       (!Anchored && Next.AverageVoltageMv < MTK_BATTERY_CRITICAL_AVERAGE_MV &&
        !(CurrentValid && CurrentMa > MTK_BATTERY_CURRENT_DEADBAND_MA)))) {
    Out.PowerState |= MTK_BATTERY_POWER_CRITICAL;
  }

  *Core = Next;
  *State = Out;
  return MtkBatteryCoreSuccess;
}

/* The UI rounds remaining charge to an integer percent, then truncates
 * that percentage's capacity in mWh. Invert those two rounding steps. */
static int64_t
FirstChargeForCapacity (const MTK_BATTERY_STATE *State, uint32_t CapacityMwh)
{
  const int64_t Energy = State->FullCapacityMwh;
  const int64_t Charge = State->FullMahTenth;
  const int64_t Percent = ((int64_t)CapacityMwh * 100 + Energy - 1) / Energy;
  return (Percent * Charge - Charge / 2 + 99) / 100;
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
      State->RemainingCapacityMwh < 0 || State->RemainingCapacityMwh > State->FullCapacityMwh)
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

  if (LowCapacityMwh) {
    int64_t Boundary = FirstChargeForCapacity(State, LowCapacityMwh) - 1;
    int64_t Distance = State->RemainingMahTenth - Boundary;
    *LowMahTenth = Distance > 0 ? (uint32_t)Distance : 1U;
  }
  if (HighCapacityMwh && HighCapacityMwh < FullCapacity && Capacity <= HighCapacityMwh) {
    int64_t Boundary = FirstChargeForCapacity(State, HighCapacityMwh + 1U);
    int64_t Distance = Boundary - State->RemainingMahTenth;
    *HighMahTenth = Distance > 0 ? (uint32_t)Distance : 1U;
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
