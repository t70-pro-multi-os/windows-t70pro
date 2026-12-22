/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_SPM_PMIC_PRM_H
#define MTK_SPM_PMIC_PRM_H
#include <stdint.h>
#include "Result.h"

typedef struct {
    uint16_t GroupStatus;
    uint16_t TopStatus;
} MTK_PMIC_KEY_SNAPSHOT;

/* Version 2 snapshot token. The two status words are exactly the values
   returned by the captured, read-only PMIC snapshot operation. */
typedef struct {
    uint64_t Generation;
    uint16_t GroupStatus;
    uint16_t TopStatus;
} MTK_PMIC_KEY_IRQ_SNAPSHOT;

/* Passive, non-replaying cleanup of a PRM module lock whose unlock did not
   complete. A job left in flight is settled by the next PMIC call, not here. */
MALI_RESULT MtkSpmPmicPrmDrainKnownLock(void);

MALI_RESULT MtkSpmPmicPrmRead16(uint32_t Address,uint16_t *Value);
MALI_RESULT MtkSpmPmicPrmWrite16(uint32_t Address,uint16_t Value);
MALI_RESULT MtkSpmPmicPrmSetModemBootRails(void);
/* Returns one brokered, read-only key-state snapshot. This does not W1C the
   PMIC status register or enable an OS wake source. Output commits only after
   the PRM metadata Ack and module Unlock both succeed. */
MALI_RESULT MtkSpmPmicPrmReadKeySnapshot(MTK_PMIC_KEY_SNAPSHOT *Snapshot);

/* Version 2 fixed-operation key IRQ interface. Query returns MaliUnsupported
   when firmware does not advertise both lease and captured-ack capabilities.
   Lease/snapshot outputs are committed only after wire metadata acknowledgement
   and exact PRM Unlock. Ack returns MaliBusy for a captured snapshot that has
   sibling status bits pending; the caller snapshot remains valid for retry; lease release remains blocked until the
   retained snapshot is acknowledged. These APIs never expose arbitrary PMIC addresses or writes. */
MALI_RESULT MtkSpmPmicPrmQueryKeyIrq(void);
MALI_RESULT MtkSpmPmicPrmAcquireKeyIrqLease(uint64_t *LeaseToken);
MALI_RESULT MtkSpmPmicPrmReleaseKeyIrqLease(uint64_t LeaseToken);
MALI_RESULT MtkSpmPmicPrmReadKeyIrqSnapshot(
    uint64_t LeaseToken, MTK_PMIC_KEY_IRQ_SNAPSHOT *Snapshot);
MALI_RESULT MtkSpmPmicPrmAckKeyIrqSnapshot(
    const MTK_PMIC_KEY_IRQ_SNAPSHOT *Snapshot);

/* Version 5 fixed-register gauge lease. It permits the stock FG_CTRL latch
   values and the three fixed AUXADC triggers/read-only outputs below. */
MALI_RESULT MtkSpmPmicPrmAcquireGaugeLease(uint64_t *LeaseToken);
MALI_RESULT MtkSpmPmicPrmReleaseGaugeLease(uint64_t LeaseToken);
MALI_RESULT MtkSpmPmicPrmGaugeRead16(uint64_t LeaseToken,uint32_t Address,uint16_t *Value);
MALI_RESULT MtkSpmPmicPrmGaugeWrite16(uint64_t LeaseToken,uint32_t Address,uint16_t Value);

typedef struct {
    uint16_t BatteryAdcRaw;
    uint16_t ChipTemperatureAdcRaw;
    uint16_t ThermistorAdcRaw;
    uint16_t BifAdcRaw;
    uint16_t CurrentRaw;
    uint16_t BatteryVoltageMv;
    int32_t BatteryCurrentStockUnits;
    int32_t BatteryTemperatureDeciC;
} MTK_PMIC_BATTERY_SNAPSHOT;

typedef enum {
    MtkPmicBatteryAdcVoltage,
    MtkPmicBatteryAdcTemperature,
    MtkPmicBatteryAdcChipTemperature,
    MtkPmicBatteryAdcBifVoltage
} MTK_PMIC_BATTERY_ADC_CHANNEL;

/* Site 0..3 in /mt6366_temp order. Fetch the six calibration words
 * once per provider, then pass NULL for Trim. Outputs commit after release. */
MALI_RESULT MtkSpmPmicPrmReadThermalSite(uint32_t Site,uint16_t *Raw,uint16_t *Trim);

/* Reads one stock AUXADC raw sample under the shared gauge/WACS lease.
   BIF conversion restores its original disable bit before lease release. Output
   changes only after a READY sample and confirmed restoration/release. */
MALI_RESULT MtkSpmPmicPrmReadBatteryAdcRaw(
    MTK_PMIC_BATTERY_ADC_CHANNEL Channel,uint16_t *Sample);
/* Begin with RestorePending=0. A retained 1 requires a successful stop
   before reattachment, including after a partially completed setup. */
MALI_RESULT MtkSpmPmicPrmConfigureAccdet(uint8_t Enable,uint8_t *RestorePending);
/* v9 read-only. Returns the two AB bits only when enabled and no EINT is pending. */
MALI_RESULT MtkSpmPmicPrmReadAccdetState(uint8_t *Ab);
/* MT6366 headset trim only. Output commits after clock and lease restoration. */
MALI_RESULT MtkSpmPmicPrmReadAccdetTrim(uint8_t *Trim);
/* ACCDET channel 9 (hardware ADC5), processed millivolts before the
   jack-specific eFuse correction. Only for a prepared ACCDET owner.
   No microphone bias, route or button state is changed by this read. */
MALI_RESULT MtkSpmPmicPrmReadAccdetMv(uint16_t *Millivolts);
/* Stock temperature result in signed tenths of a degree Celsius. All three
   PMIC samples use one exclusive gauge lease; output commits after release. */
MALI_RESULT MtkSpmPmicPrmReadBatteryTemperatureDeciC(int32_t *DeciCelsius);
/* Stock OTP/eFuse-trimmed battery voltage in mV. Fuse state is cached only
   after verified restoration and gauge-lease release. */
MALI_RESULT MtkSpmPmicPrmReadBatteryVoltageMv(uint16_t *Millivolts);
/* Collects calibrated voltage, signed deci-Celsius and stock current units
   under one gauge lease. Current units are not ACPI mA. Snapshot commits only
   on success. The optional TemperatureInvalid output identifies MaliInvalid
   caused solely by temperature conversion with a successful lease release. */
MALI_RESULT MtkSpmPmicPrmReadBatterySnapshot(
    MTK_PMIC_BATTERY_SNAPSHOT *Snapshot,uint8_t *TemperatureInvalid);
/* Opt-in degraded sample: a foreign FG latch was observed, but already
   sampled and calibrated voltage is valid after confirmed lease release.
   When VoltageOnly is set, current and temperature are not measurements. */
MALI_RESULT MtkSpmPmicPrmReadBatterySnapshotEx(
    MTK_PMIC_BATTERY_SNAPSHOT *Snapshot,uint8_t *TemperatureInvalid,uint8_t *VoltageOnly);
/* Optional cold anchor from stock-retained SOC; UINT8_MAX means absent.
   A voltage-only sample never attempts this read. */
MALI_RESULT MtkSpmPmicPrmReadBatterySnapshotSeed(
    MTK_PMIC_BATTERY_SNAPSHOT *Snapshot,uint8_t *TemperatureInvalid,uint8_t *VoltageOnly,
    uint8_t *StoredSocPercent);
/* One stock FG_CURRENT latch transaction; the result remains a raw sample. */
MALI_RESULT MtkSpmPmicPrmReadBatteryCurrentRaw(uint16_t *Raw);
/* Returns the stock gauge integer unit using MT6789 parser-scaled current calibration; not mA. */
MALI_RESULT MtkSpmPmicPrmReadBatteryCurrentStockUnits(int32_t *StockUnits);

/*
 * Busy boundary trace (diagnostic only). It records where a MaliBusy answer
 * came from, so that a held PRM module lock, a busy firmware broker and a
 * busy PMIC register can be told apart on the device.
 */
#define MTK_PMIC_BUSY_TRACE_MAGIC 0x59534250u
#define MTK_PMIC_BUSY_TRACE_VERSION 1u
enum {
    MtkPmicBusySourceOther=0,      /* no finer source; Detail is a site number or 0 */
    MtkPmicBusySourceLocalClient,  /* this image's own client gate is in use */
    MtkPmicBusySourceLocalBattery, /* this image's battery read gate is in use; Detail is the gate */
    MtkPmicBusySourcePrm,          /* prm.sys did not run the call; Detail is the raw NTSTATUS */
    MtkPmicBusySourceWire,         /* the firmware broker answered Busy */
    MtkPmicBusySourceWireResult,   /* the final broker result maps to Busy */
    MtkPmicBusySourceGauge,        /* gauge lease or gauge core in use; Detail is the site */
    MtkPmicBusySourceRegister,     /* a PMIC register says busy; Detail is (site<<16)|value */
    MtkPmicBusySourceCount
};
enum {
    MtkPmicBusyPhaseNone=0,
    MtkPmicBusyPhaseLock,      /* LockModule */
    MtkPmicBusyPhaseQuery,
    MtkPmicBusyPhaseAcquire,   /* Acquire lease and rail requests */
    MtkPmicBusyPhaseOperation, /* Begin, Step and Resume */
    MtkPmicBusyPhaseAck,
    MtkPmicBusyPhaseRelease,
    MtkPmicBusyPhaseUnlock,    /* UnlockModule */
    MtkPmicBusyPhaseCount
};
typedef struct {
    uint8_t Source;
    uint8_t Phase;
    uint8_t Operation; /* broker operation, 0xff when none */
    uint8_t Wire;      /* (State<<4)|Result of the reply, 0xff when none */
    uint32_t Detail;
} MTK_PMIC_BUSY_EVENT;
typedef struct {
    uint32_t Magic;
    uint16_t Version;
    uint16_t Size;
    uint32_t Total;
    uint32_t BySource[MtkPmicBusySourceCount];
    uint32_t ByPhase[MtkPmicBusyPhaseCount];
    MTK_PMIC_BUSY_EVENT First;
    MTK_PMIC_BUSY_EVENT Last;
    uint32_t LockOk;
    uint32_t LockRefused;
    uint32_t LastLockStatus;
    uint32_t UnlockOk;
    uint32_t UnlockRefused;
    uint32_t LastUnlockStatus;
    uint32_t InvokeNotRun; /* handler not run for a reason other than Busy */
    uint32_t LastInvokeStatus;
    uint32_t ClientState;
    uint32_t LockKept;
    uint32_t BatteryCalls; /* battery snapshot calls */
    uint32_t BatteryBusy;
    uint32_t BatteryBusyUnattributed;
    uint32_t BatteryLastResult;
    MTK_PMIC_BUSY_EVENT BatteryFirst; /* cause of the first Busy snapshot */
    MTK_PMIC_BUSY_EVENT BatteryLast;  /* cause of the latest Busy snapshot */
} MTK_PMIC_BUSY_TRACE;
typedef char MTK_PMIC_BUSY_TRACE_SIZE_IS_164[(sizeof(MTK_PMIC_BUSY_TRACE)==164)?1:-1];
void MtkSpmPmicPrmReadBusyTrace(MTK_PMIC_BUSY_TRACE *Trace);

#endif
