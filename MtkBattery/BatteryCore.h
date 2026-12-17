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
#define MTK_BATTERY_SAMPLE_SOC_VALID         0x04U

typedef struct {
  uint16_t VoltageMv;
  uint16_t SystemVoltageMv;     /* charger VSYS ADC, 0 when unknown */
  uint16_t ChargeCvMv;          /* programmed terminal voltage, 0 when unknown */
  int32_t CurrentStockUnits;    /* MT6789 stock gauge unit: 0.1 mA, + charging */
  int32_t TemperatureDeciC;
  uint64_t Time100ns;
  MTK_BATTERY_AC_STATE AcState;
  MTK_BATTERY_CHARGER_STATE ChargerState;
  uint8_t SocPercent;           /* stock-retained SOC, not live, with SOC_VALID */
  uint32_t Flags;               /* MTK_BATTERY_SAMPLE_* */
} MTK_BATTERY_SAMPLE;

/* Current or temperature missing: the state comes from the voltage alone. */
#define MTK_BATTERY_STATE_DEGRADED            0x01U
#define MTK_BATTERY_STATE_TEMPERATURE_VALID   0x02U
#define MTK_BATTERY_STATE_LOW_VOLTAGE         0x04U
#define MTK_BATTERY_STATE_ANCHORED            0x08U
#define MTK_BATTERY_STATE_DONE_CONFLICT       0x10U
#define MTK_BATTERY_STATE_SOC_SEED            0x20U

typedef struct {
  int32_t FullMahTenth;
  int32_t RemainingMahTenth;
  int32_t StateOfCharge10000;   /* gauge */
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
  int32_t LastCurrentStockUnits;
  int64_t CoulombRemainder;     /* 0.1 mA x 100 ns */
  int64_t DischargeRemainder;
  uint64_t DischargedMahTenth;  /* lifetime, for the cycle count */
  uint64_t LastSampleTime100ns;
  uint64_t LastKnownAcTime100ns;
  uint64_t UiStepTime100ns;
  uint64_t ZeroSince100ns;
  int32_t UiPercent;
  int32_t AverageVoltageMv;
  uint8_t Initialized;
  uint8_t ReanchorOnNextSample;
  uint8_t LastCurrentValid;
  uint8_t LowVoltageArmed;
  uint8_t OnlineAtSuspend;
  uint8_t LastOnline;
  uint8_t Reserved[2];
  MTK_BATTERY_AC_STATE AcState; /* most recent ACST result */
  MTK_BATTERY_AC_STATE LastKnownAcState;
} MTK_BATTERY_CORE;

void MtkBatteryCoreInitialize(MTK_BATTERY_CORE *Core);
void MtkBatteryCoreSuspend(MTK_BATTERY_CORE *Core);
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
