/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Check the real provider dispatcher against synthetic PMIC operations. */
#include "PmicInterface.h"

__declspec(dllexport) ULONG MtkPmicServiceAssertionCount;
static ULONG Failure, Calls;
static PVOID Expected;
#define CHECK(Expression) do { ++MtkPmicServiceAssertionCount; if (!(Expression) && !Failure) Failure=__LINE__; } while (0)

MALI_RESULT MtkSpmPmicPrmRead16(uint32_t Address, uint16_t *Value) {
    CHECK(Address==0x28 && Value==Expected); ++Calls; *Value=0x1234; return MaliOk;
}
MALI_RESULT MtkSpmPmicPrmDrainKnownLock(void) { return MaliBusy; }
MALI_RESULT MtkSpmPmicPrmQueryKeyIrq(void) { ++Calls; return MaliOk; }
MALI_RESULT MtkSpmPmicPrmAcquireKeyIrqLease(uint64_t *Token) { (void)Token; return MaliBusy; }
MALI_RESULT MtkSpmPmicPrmReleaseKeyIrqLease(uint64_t Token) { (void)Token; return MaliBusy; }
MALI_RESULT MtkSpmPmicPrmReadKeyIrqSnapshot(uint64_t Token, MTK_PMIC_KEY_IRQ_SNAPSHOT *Snapshot) {
    (void)Token; (void)Snapshot; return MaliBusy;
}
MALI_RESULT MtkSpmPmicPrmAckKeyIrqSnapshot(const MTK_PMIC_KEY_IRQ_SNAPSHOT *Snapshot) {
    (void)Snapshot; return MaliBusy;
}
MALI_RESULT MtkSpmPmicPrmReadThermalSite(uint32_t Site, uint16_t *Raw, uint16_t *Trim) {
    (void)Site; (void)Raw; (void)Trim; return MaliBusy;
}
MALI_RESULT MtkSpmPmicPrmConfigureAccdet(uint8_t Enable, uint8_t *RestorePending) {
    (void)Enable; (void)RestorePending; return MaliBusy;
}
MALI_RESULT MtkSpmPmicPrmReadAccdetState(uint8_t *Value) { (void)Value; return MaliBusy; }
MALI_RESULT MtkSpmPmicPrmReadAccdetTrim(uint8_t *Value) { (void)Value; return MaliBusy; }
MALI_RESULT MtkSpmPmicPrmReadAccdetMv(uint16_t *Value) { (void)Value; return MaliBusy; }
MALI_RESULT MtkSpmPmicPrmReadBatteryVoltageMv(uint16_t *Value) { (void)Value; return MaliBusy; }
MALI_RESULT MtkSpmPmicPrmReadBatteryTemperatureDeciC(int32_t *Value) { (void)Value; return MaliBusy; }
MALI_RESULT MtkSpmPmicPrmReadBatteryCurrentStockUnits(int32_t *Value) { (void)Value; return MaliBusy; }
MALI_RESULT MtkSpmPmicPrmReadBatterySnapshotSeed(
    MTK_PMIC_BATTERY_SNAPSHOT *Snapshot, uint8_t *Invalid, uint8_t *VoltageOnly, uint8_t *Soc) {
    CHECK(Snapshot==Expected && Invalid && VoltageOnly && Soc);
    ++Calls; Snapshot->BatteryVoltageMv=3900; *Invalid=0; *VoltageOnly=0; *Soc=80; return MaliOk;
}
void MtkSpmPmicPrmReadBusyTrace(MTK_PMIC_BUSY_TRACE *Trace) { if (Trace) Trace->Total=7; }
MALI_RESULT MtkSpmRtcReadPmicEvents(MTK_RTC_PMIC_EVENTS *Events) {
    CHECK(Events==Expected); ++Calls; Events->Generation=77; return MaliOk;
}
MALI_RESULT MtkSpmRtcServicePmicAlarm(uint32_t Token, MTK_RTC_PMIC_EVENTS *Events) {
    (void)Token; (void)Events; return MaliBusy;
}
MALI_RESULT MtkSpmRtcClearPmicAlarm(uint32_t Generation, MTK_RTC_PMIC_EVENTS *Events) {
    (void)Generation; (void)Events; return MaliBusy;
}
MALI_RESULT MtkSpmRtcMarkAlarmWake(uint32_t Generation) { (void)Generation; return MaliBusy; }
MALI_RESULT MtkSpmRtcAcquireEventRoute(MTK_RTC_PMIC_EVENTS *Events) { (void)Events; return MaliBusy; }
MALI_RESULT MtkSpmRtcReleaseEventRoute(uint32_t Token, MTK_RTC_PMIC_EVENTS *Events) {
    (void)Token; (void)Events; return MaliBusy;
}
MALI_RESULT MtkSpmBatteryTripProgram(uint32_t *Token, uint32_t Low, uint32_t High) {
    (void)Token; (void)Low; (void)High; return MaliBusy;
}
MALI_RESULT MtkSpmBatteryTripRelease(uint32_t Token) { (void)Token; return MaliBusy; }
MALI_RESULT MtkSpmBatteryTripRead(MTK_PMIC_BATTERY_TRIP *Trip) { (void)Trip; return MaliBusy; }
MALI_RESULT MtkSpmBatteryTripService(MTK_PMIC_BATTERY_TRIP *Trip) { (void)Trip; return MaliBusy; }
MALI_RESULT MtkSpmBatteryTripAcknowledge(uint32_t Token, uint32_t Generation) {
    (void)Token; (void)Generation; return MaliBusy;
}
NTSTATUS MtkPmicLeaseProbeReady(VOID) { return STATUS_SUCCESS; }
NTSTATUS MtkPmicLeaseAcquire(MTK_PMIC_LEASE *Lease, MTK_PMIC_LEASE_KIND Kind, ULONG Flags) {
    CHECK(Lease==Expected && Kind==MtkPmicLeaseConnRails && Flags==MTK_PMIC_LEASE_TRY);
    ++Calls; Lease->Lease=42; return STATUS_SUCCESS;
}
NTSTATUS MtkPmicLeaseRelease(MTK_PMIC_LEASE *Lease) { (void)Lease; return STATUS_DEVICE_BUSY; }
NTSTATUS MtkPmicLeaseDrainModule(MTK_PMIC_LEASE *Lease) { (void)Lease; return STATUS_DEVICE_BUSY; }
NTSTATUS MtkPmicLeaseRead(MTK_PMIC_LEASE *Lease, ULONG Address, ULONG *Value) {
    CHECK(Lease==Expected && Address==0x1526 && Value); ++Calls; *Value=99; return STATUS_SUCCESS;
}
NTSTATUS MtkPmicLeaseWrite(MTK_PMIC_LEASE *Lease, ULONG Address, ULONG Mask, ULONG Data) {
    (void)Lease; (void)Address; (void)Mask; (void)Data; return STATUS_DEVICE_BUSY;
}

int TestMain(void) {
    uint16_t Value=0;
    uint8_t Invalid=1, VoltageOnly=1, Soc=0;
    MTK_PMIC_BATTERY_SNAPSHOT Snapshot={0};
    MTK_PMIC_LEASE Lease={0};
    ULONG Read=0;
    MTK_PMIC_REQUEST Request={.Operation=MtkPmicRead16,.Data.Read={0x28,&Value}};
    Expected=&Value;
    CHECK(MtkPmicDispatch(&Request)==MaliOk && Value==0x1234);
    Request=(MTK_PMIC_REQUEST){.Operation=MtkPmicBatterySnapshot,
        .Data.BatterySnapshot={&Snapshot,&Invalid,&VoltageOnly,&Soc}};
    Expected=&Snapshot;
    CHECK(MtkPmicDispatch(&Request)==MaliOk && Snapshot.BatteryVoltageMv==3900 &&
          !Invalid && !VoltageOnly && Soc==80);
    Request=(MTK_PMIC_REQUEST){.Operation=MtkPmicLeaseAcquireOp,
        .Data.Lease={.Lease=&Lease,.Kind=MtkPmicLeaseConnRails,.Flags=MTK_PMIC_LEASE_TRY}};
    Expected=&Lease;
    CHECK(MtkPmicDispatch(&Request)==MaliOk && Request.Status==STATUS_SUCCESS && Lease.Lease==42);
    Request=(MTK_PMIC_REQUEST){.Operation=MtkPmicLeaseReadOp,
        .Data.Lease={.Lease=&Lease,.Address=0x1526,.ReadValue=&Read}};
    CHECK(MtkPmicDispatch(&Request)==MaliOk && Request.Status==STATUS_SUCCESS && Read==99);
    Request.Operation=MtkPmicLeaseReleaseOp;
    CHECK(MtkPmicDispatch(&Request)==MaliOk && Request.Status==STATUS_DEVICE_BUSY);
    MTK_RTC_PMIC_EVENTS Events={0};
    Request=(MTK_PMIC_REQUEST){.Operation=MtkPmicRtcRead,.Data.Rtc={.Events=&Events}};
    Expected=&Events;
    CHECK(MtkPmicDispatch(&Request)==MaliOk && Events.Generation==77);
    Request.Operation=(MTK_PMIC_OPERATION)0xffff;
    CHECK(MtkPmicDispatch(&Request)==MaliInvalid && Calls==5);
    CHECK(MtkPmicDispatch(NULL)==MaliInvalid);
    return (int)Failure;
}
