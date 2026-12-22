/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_SPM_PMIC_INTERFACE_H
#define MTK_SPM_PMIC_INTERFACE_H

#include <ntddk.h>
#include "PmicPrm.h"
#include "PmicLease.h"
#include "RtcEventsPrm.h"

/* Query on the MtkSpm device found through GUID_DEVINTERFACE_MTK_CONN_POWER.
 * The reference returned by IRP_MN_QUERY_INTERFACE pins the provider until
 * InterfaceDereference. Execute is synchronous and requires PASSIVE_LEVEL. */
static const GUID GUID_MTK_PMIC_INTERFACE_V1 =
    {0x7e9b8c2f,0x8798,0x4d3c,{0xa9,0x38,0x0e,0x0d,0x4c,0x3d,0xb1,0x34}};
#define MTK_PMIC_INTERFACE_VERSION 1U

typedef enum {
    MtkPmicRead16,
    MtkPmicDrain,
    MtkPmicQueryKey,
    MtkPmicAcquireKey,
    MtkPmicReleaseKey,
    MtkPmicReadKey,
    MtkPmicAckKey,
    MtkPmicThermal,
    MtkPmicConfigureAccdet,
    MtkPmicReadAccdet,
    MtkPmicReadAccdetTrim,
    MtkPmicReadAccdetMv,
    MtkPmicBatteryVoltage,
    MtkPmicBatteryTemperature,
    MtkPmicBatteryCurrent,
    MtkPmicBatterySnapshot,
    MtkPmicReadTrace,
    MtkPmicLeaseProbe,
    MtkPmicLeaseAcquireOp,
    MtkPmicLeaseReleaseOp,
    MtkPmicLeaseDrainOp,
    MtkPmicLeaseReadOp,
    MtkPmicLeaseWriteOp,
    MtkPmicRtcRead,
    MtkPmicRtcService,
    MtkPmicRtcClear,
    MtkPmicRtcMarkWake,
    MtkPmicRtcAcquire,
    MtkPmicRtcRelease,
    MtkPmicTripProgram,
    MtkPmicTripRelease,
    MtkPmicTripRead,
    MtkPmicTripService,
    MtkPmicTripAcknowledge,
    MtkPmicWrite16,
    MtkPmicSetModemBootRails
} MTK_PMIC_OPERATION;

typedef struct {
    MTK_PMIC_OPERATION Operation;
    NTSTATUS Status;
    union {
        struct { uint32_t Address; uint16_t *Value; } Read;
        struct { uint32_t Address; uint16_t Value; } Write;
        struct { uint64_t *Token; } AcquireKey;
        struct { uint64_t Token; } ReleaseKey;
        struct { uint64_t Token; MTK_PMIC_KEY_IRQ_SNAPSHOT *Snapshot; } ReadKey;
        struct { const MTK_PMIC_KEY_IRQ_SNAPSHOT *Snapshot; } AckKey;
        struct { uint32_t Site; uint16_t *Raw; uint16_t *Trim; } Thermal;
        struct { uint8_t Enable; uint8_t *RestorePending; } ConfigureAccdet;
        struct { uint8_t *Value; } Byte;
        struct { uint16_t *Value; } Word;
        struct { int32_t *Value; } Signed;
        struct {
            MTK_PMIC_BATTERY_SNAPSHOT *Snapshot;
            uint8_t *TemperatureInvalid;
            uint8_t *VoltageOnly;
            uint8_t *StoredSocPercent;
        } BatterySnapshot;
        struct { MTK_PMIC_BUSY_TRACE *Trace; } Trace;
        struct {
            uint32_t Token, Generation, LowMahTenth, HighMahTenth;
            uint32_t *TokenOutput;
            MTK_RTC_PMIC_EVENTS *Events;
            MTK_PMIC_BATTERY_TRIP *Trip;
        } Rtc;
        struct {
            MTK_PMIC_LEASE *Lease;
            MTK_PMIC_LEASE_KIND Kind;
            ULONG Flags, Address, Mask, Value;
            PULONG ReadValue;
        } Lease;
    } Data;
} MTK_PMIC_REQUEST;

typedef MALI_RESULT (NTAPI MTK_PMIC_EXECUTE)(PVOID Context, MTK_PMIC_REQUEST *Request);

typedef struct {
    INTERFACE Header;
    MTK_PMIC_EXECUTE *Execute;
} MTK_PMIC_INTERFACE;

MALI_RESULT MtkPmicDispatch(MTK_PMIC_REQUEST *Request);
MALI_RESULT MtkPmicServiceExecute(MTK_PMIC_REQUEST *Request);
MALI_RESULT MtkPmicCall(MTK_PMIC_REQUEST *Request);

#endif
