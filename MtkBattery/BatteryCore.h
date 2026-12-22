/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_WINDOWS_BATTERY_CORE_H
#define MTK_WINDOWS_BATTERY_CORE_H

#include <stdint.h>

/* Charger/AC evidence expires after two normal 10-second polls. */
#define MTK_BATTERY_AC_CACHE_MAX_AGE_100NS UINT64_C(200000000)
#define MTK_BATTERY_PROFILE_COUNT 6U
#define MTK_BATTERY_PROFILE_POINTS 100U
#define MTK_BATTERY_POWER_CHARGING 0x04U
#define MTK_BATTERY_POWER_DISCHARGING 0x02U
#define MTK_BATTERY_POWER_ONLINE 0x01U
#define MTK_BATTERY_POWER_CRITICAL 0x08U
/* BATTERY_UNKNOWN_RATE */
#define MTK_BATTERY_RATE_UNKNOWN INT32_MIN

typedef enum {
  MtkBatteryCoreSuccess = 0,
  MtkBatteryCoreInvalid,
  MtkBatteryCoreNotReady
} MTK_BATTERY_CORE_RESULT;

typedef struct {
  int32_t MahTenth;
  int32_t VoltageTenthMv;
  int32_t ResistanceTenthMilliohm;
} MTK_BATTERY_PROFILE_POINT;

typedef enum {
  MtkBatteryAcUnknown,
  MtkBatteryAcOffline,
  MtkBatteryAcOnline
} MTK_BATTERY_AC_STATE;

/* What the charger owner reports. Unknown: no charger owner, so the status
 * follows the AC adapter state and the current. */
typedef enum {
  MtkBatteryChargerUnknown = 0,
  MtkBatteryChargerOffline,     /* no input source */
  MtkBatteryChargerCharging,
  MtkBatteryChargerDone,        /* the charger terminated (CHG_STAT 3) */
  MtkBatteryChargerNotCharging  /* input present, charging stopped */
} MTK_BATTERY_CHARGER_STATE;

#define MTK_BATTERY_SAMPLE_CURRENT_VALID     0x01U
#define MTK_BATTERY_SAMPLE_TEMPERATURE_VALID 0x02U
#define MTK_BATTERY_SAMPLE_STORED_SOC        0x04U /* StoredSocPercent was read */

typedef struct {
  uint16_t VoltageMv;
  uint16_t SystemVoltageMv;     /* charger VSYS ADC, 0 when unknown */
  int32_t CurrentStockUnits;    /* MT6789 stock gauge unit: 0.1 mA, + charging */
  int32_t TemperatureDeciC;
  uint64_t Time100ns;
  MTK_BATTERY_AC_STATE AcState;
  MTK_BATTERY_CHARGER_STATE ChargerState;
  uint8_t StoredSocPercent;     /* the gauge SOC a stock kernel saved, 0 none */
  uint32_t Flags;               /* MTK_BATTERY_SAMPLE_* */
} MTK_BATTERY_SAMPLE;

/* No current: the charge is held, or comes from the voltage alone. */
#define MTK_BATTERY_STATE_DEGRADED            0x01U
#define MTK_BATTERY_STATE_TEMPERATURE_VALID   0x02U
#define MTK_BATTERY_STATE_LOW_VOLTAGE         0x04U
#define MTK_BATTERY_STATE_ANCHORED            0x08U /* the charge comes from this voltage */
#define MTK_BATTERY_STATE_DONE_CONFLICT       0x10U
#define MTK_BATTERY_STATE_SOC_SEED            0x20U /* a stock kernel ran since: StoredSocPercent changed */

typedef struct {
  int32_t FullMahTenth;
  int32_t RemainingMahTenth;
  int32_t StateOfCharge10000;   /* gauge */
  int32_t ShownHalves;          /* what is shown, in 0.5 % */
  int32_t ShownMahTenth;        /* the charge at its last step */
  int32_t EmptyMahTenth;        /* the charge at which it reaches 0 at the average load */
  int32_t UiPercent;            /* what is shown, 0..100 */
  int32_t FullCapacityMwh;
  int32_t RemainingCapacityMwh; /* FullCapacityMwh * UiPercent / 100 */
  int32_t VoltageMv;
  int32_t CurrentMa;
  int32_t RateMw;               /* MTK_BATTERY_RATE_UNKNOWN without current */
  int32_t TemperatureDeciC;
  uint32_t PowerState;
  uint32_t Flags;               /* MTK_BATTERY_STATE_* */
  uint32_t CycleCount;
} MTK_BATTERY_STATE;

typedef struct {
  int32_t RemainingMahTenth;
  int32_t AnchorLoad;           /* 0.1 mA at the voltage the charge comes from; 0: exact */
  int32_t CheckLoad;            /* the lightest load a charge held over a gap was checked at; 0: no gap */
  int32_t RestLoad;             /* the largest load since RestTime100ns */
  int32_t LastCurrentStockUnits;
  int64_t CoulombRemainder;     /* 0.1 mA x 100 ns */
  uint64_t DischargedMahTenth;  /* lifetime, for the cycle count */
  uint64_t LastSampleTime100ns; /* 0: none since the start or the resume */
  uint64_t LastCurrentTime100ns; /* counting continues from here; 0: from nowhere */
  uint64_t RestTime100ns;
  uint64_t LastKnownAcTime100ns;
  int64_t AverageSum;           /* since AverageTime100ns, 2 x 0.1 mA x 100 ns */
  uint64_t AverageTime100ns;
  int32_t AverageLoad;          /* 0.1 mA drawn in the last full minute; 0: charging or not known */
  uint64_t TrackTime100ns;      /* last step by time, or when steps by charge ended */
  uint64_t ShownTime100ns;      /* when the shown percentage last changed */
  uint64_t ZeroSince100ns;
  int32_t ShownHalves;          /* -1: not known yet */
  int32_t ShownMahTenth;
  int32_t AverageVoltageMv;
  uint8_t Initialized;
  uint8_t LowVoltageArmed;
  uint8_t StoredSocPercent;     /* as last read, 0 none */
  MTK_BATTERY_AC_STATE AcState; /* most recent ACST result */
  MTK_BATTERY_AC_STATE LastKnownAcState;
} MTK_BATTERY_CORE;

/* The gauge between two starts (registry). */
#define MTK_BATTERY_SAVED_VERSION 1U
typedef struct {
  uint32_t Version;
  int32_t RemainingMahTenth;
  int32_t AnchorLoad;
  int32_t ShownHalves;
  uint32_t StoredSocPercent;
} MTK_BATTERY_SAVED;

void MtkBatteryCoreInitialize(MTK_BATTERY_CORE *Core);
/* Nothing is counted from here to the next sample. */
void MtkBatteryCoreSuspend(MTK_BATTERY_CORE *Core);
/* 0: there is no charge to save yet. */
int MtkBatteryCoreSave(const MTK_BATTERY_CORE *Core, MTK_BATTERY_SAVED *Saved);
/* Continue from a saved charge. An implausible record changes nothing. */
void MtkBatteryCoreRestore(MTK_BATTERY_CORE *Core, const MTK_BATTERY_SAVED *Saved);
/* The lifetime discharge kept across boots (registry). */
void MtkBatteryCoreSetDischarged(MTK_BATTERY_CORE *Core, uint64_t DischargedMahTenth);
MTK_BATTERY_CORE_RESULT MtkBatteryCoreUpdate(
  MTK_BATTERY_CORE *Core,
  const MTK_BATTERY_SAMPLE *Sample,
  MTK_BATTERY_STATE *State);
int32_t MtkBatteryCoreDesignCapacityMwh(void);
int32_t MtkBatteryCoreFullMahTenth(void);
/* Gauge state of charge (0..10000) for an OCV; for tests and diagnostics. */
int32_t MtkBatteryCoreOcvSoc(int32_t VoltageMv, int32_t CurrentStockUnits,
                             int32_t TemperatureDeciC, uint8_t CurrentValid);
/* The BAT1 comparators are programmed relative to the raw CAR snapshot.
 * Convert Windows' strict mWh bounds into distances in tenths of a mAh.
 * The measured Windows status, not the comparator, decides notification. */
void MtkBatteryCoreTripDistances(
  const MTK_BATTERY_STATE *State,
  uint32_t LowCapacityMwh,
  uint32_t HighCapacityMwh,
  uint32_t *LowMahTenth,
  uint32_t *HighMahTenth
  );
int MtkBatteryCoreNotificationSatisfied(
  const MTK_BATTERY_STATE *State,
  uint32_t PowerStateMask,
  uint32_t LowCapacityMwh,
  uint32_t HighCapacityMwh
  );

#endif
