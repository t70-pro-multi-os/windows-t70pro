/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_BATTERY_DIAG_H
#define MTK_BATTERY_DIAG_H
/*
 * REG_BINARY MtkBatteryDiag under the BAT0 device's Device Parameters key.
 * Platforms/Teclast/t70proPkg/Tools/decode-battery-diag.py decodes it.
 * Little-endian; every field is 32 bits except Regs. New fields go at the end.
 */
#include <stdint.h>

#define MTK_BATTERY_DIAG_MAGIC   0x4454424DU /* "MBTD" */
#define MTK_BATTERY_DIAG_VERSION 1U
#define MTK_BATTERY_DIAG_PROBE_READS 6U

typedef enum {
  MtkBatteryDiagPrepare = 1,
  MtkBatteryDiagD0Entry,
  MtkBatteryDiagFirstFailure,
  MtkBatteryDiagProbe,              /* no longer written */
  MtkBatteryDiagValid,
  MtkBatteryDiagTagDropped,         /* no longer written */
  MtkBatteryDiagCharger,
  MtkBatteryDiagHeartbeat,
  MtkBatteryDiagD0Exit,
  MtkBatteryDiagRelease,
  MtkBatteryDiagPowerChanged
} MTK_BATTERY_DIAG_REASON;

#define MTK_BATTERY_DIAG_STATE_VALID      0x001U
#define MTK_BATTERY_DIAG_DEGRADED         0x002U
#define MTK_BATTERY_DIAG_CHARGER_RESOURCES 0x004U
#define MTK_BATTERY_DIAG_CHARGER_ACTIVE   0x008U
#define MTK_BATTERY_DIAG_CLIENT_BOUND     0x010U
#define MTK_BATTERY_DIAG_BOOST_ON         0x020U
#define MTK_BATTERY_DIAG_IN_D0            0x040U
#define MTK_BATTERY_DIAG_INPUT_VALID      0x080U
#define MTK_BATTERY_DIAG_BOARD_VALID      0x100U /* board thermistor read */

typedef struct {
  uint32_t Magic;
  uint32_t Version;
  uint32_t Size;
  uint32_t Sequence;
  uint32_t Reason;
  uint32_t Flags;
  uint32_t MsSinceBoot;
  uint32_t SamplesOk;
  uint32_t SamplesFailed;
  uint32_t ConsecutiveFailures;
  uint32_t TagDrops;                /* reserved, 0 */
  uint32_t DegradedSamples;
  uint32_t SnapshotResult;          /* MALI_RESULT of the last snapshot */
  uint32_t FirstFailureMs;
  uint32_t FirstFailureResult;
  /* A staged probe of each public PRM battery call: reserved, 0. */
  uint32_t ProbeMs;
  uint32_t ProbeVoltageResult;
  int32_t ProbeVoltageMv;
  uint32_t ProbeTemperatureResult;
  int32_t ProbeTemperatureDeciC;
  uint32_t ProbeCurrentRawResult;
  uint32_t ProbeCurrentRaw;
  uint32_t ProbeCurrentResult;
  int32_t ProbeCurrentUnits;
  uint32_t ProbeAdcResult[4];       /* voltage, temperature, chip temperature, BIF */
  uint32_t ProbeAdcRaw[4];
  uint32_t ProbeLeaseResult;
  uint32_t ProbeReleaseResult;
  uint32_t ProbeReadResult[MTK_BATTERY_DIAG_PROBE_READS];
  uint32_t ProbeReadValue[MTK_BATTERY_DIAG_PROBE_READS]; /* 0x0D0A 0x03A0 0x03A4 0x039A 0x0FA8 0x012A */
  /* Battery state as committed. */
  int32_t VoltageMv;
  int32_t CurrentMa;
  int32_t TemperatureDeciC;
  int32_t StateOfCharge10000;
  int32_t UiPercent;
  int32_t RemainingMahTenth;
  uint32_t PowerState;
  uint32_t StateFlags;
  uint32_t CycleCount;
  uint32_t AcState;
  /* Charger owner. */
  uint32_t ChargerState;            /* MTK_CHARGER_CORE_STATE */
  uint32_t ChargerResult;           /* MTK_CHARGER_CORE_RESULT of the last cycle */
  uint32_t Limits;
  uint32_t InputMa;
  uint32_t ChargeMa;
  uint32_t CvMv;
  uint32_t VindpmMv;
  uint32_t VbusMv;
  uint32_t VsysMv;
  uint32_t VbatMv;
  uint32_t ChargeAdcMa;
  uint8_t Regs[28];                 /* REG00-REG14, then Bc12, Fault0C, pin level, Bc12 tries */
  uint32_t Kicks;
  uint32_t Polls;
  uint32_t ReadFailures;
  uint32_t WriteFailures;
  uint32_t VerifyFailures;
  uint32_t Bc12Runs;
  uint32_t Input;                   /* Kind | Rp << 8 | Bc12 << 16 | Flags << 24 */
  uint32_t InputSequence;
  uint32_t InputVoltageMv;
  uint32_t InputCurrentMa;
  uint32_t Vbus;                    /* State | Reason << 8 | core state << 16 | core status << 24 */
  uint32_t VbusSequence;
  int32_t VbusStatus;
  uint32_t OtgMasks;                /* owned | restored << 8 */
  uint32_t PinSample;               /* BAT0.CPIN */
  uint32_t ClientBinds;
  int32_t LastBusStatus;
  int32_t WriteStatus;              /* status of the previous registry write */
  int32_t ClassStatus;              /* BatteryClassInitializeDevice */
} MTK_BATTERY_DIAG;

#endif
