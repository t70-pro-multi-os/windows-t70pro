/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Check the real provider dispatcher against synthetic PMIC operations. */
#include "PmicInterface.h"
#include "PrmSession.h"

/* Version 1 client packages already use these operation numbers. */
C_ASSERT(MtkPmicRead16==0 && MtkPmicDrain==1 && MtkPmicQueryKey==2);
C_ASSERT(MtkPmicLeaseProbe==17 && MtkPmicLeaseAcquireOp==18 && MtkPmicLeaseWriteOp==22);
C_ASSERT(MtkPmicRtcRead==23 && MtkPmicTripAcknowledge==33 && MtkPmicWrite16==34);
C_ASSERT(sizeof(MTK_PMIC_REQUEST)==48 && FIELD_OFFSET(MTK_PMIC_REQUEST,Data)==8);
__declspec(dllexport) ULONG MtkPmicServiceAssertionCount;
static ULONG Failure, Calls, SessionRuns;
static MTK_PRM_STAGE SessionStage;
static NTSTATUS SessionStatus;
static PVOID Expected;
NTSTATUS MtkPrmRun(MTK_PRM_SESSION_BODY *Body, PVOID Context, MTK_PRM_STAGE *Stage) {
    ++SessionRuns;
    *Stage=SessionStage;
    return SessionStage==PrmStageNone?Body(Context):SessionStatus;
}
NTSTATUS MtkPrmProbe(void) { return SessionStatus; }
NTSTATUS MtkPrmDrain(void) { return SessionStatus; }
void MtkPrmReadStats(MTK_PRM_OWNER_STATS *Stats) {
    *Stats=(MTK_PRM_OWNER_STATS){4,2,0xC0EE0204,3,1,0xC0EE0202,1};
}
NTSTATUS MtkPrmScopedInterface(ULONG Version, PPRM_INTERFACE Interface) {
    if(Version!=PRM_INTERFACE_V1 || !Interface)return STATUS_INVALID_PARAMETER;
    Interface->Version=Version;
    return STATUS_SUCCESS;
}
#define CHECK(Expression) do { ++MtkPmicServiceAssertionCount; if (!(Expression) && !Failure) Failure=__LINE__; } while (0)

MALI_RESULT MtkSpmPmicPrmRead16(uint32_t Address, uint16_t *Value) {
    CHECK(Address==0x28 && Value==Expected); ++Calls; *Value=0x1234; return MaliOk;
}
MALI_RESULT MtkSpmPmicPrmWrite16(uint32_t Address, uint16_t Value) {
    (void)Address; (void)Value; return MaliBusy;
}
MALI_RESULT MtkSpmPmicPrmSetModemBootRails(void) { ++Calls; return MaliOk; }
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
NTSTATUS MtkPmicLeaseAcquire(MTK_PMIC_LEASE *Lease, MTK_PMIC_LEASE_KIND Kind, ULONG Flags) {
    CHECK(Lease==Expected && Kind==MtkPmicLeaseConnRails && Flags==MTK_PMIC_LEASE_TRY);
    ++Calls; Lease->Lease=42; return STATUS_SUCCESS;
}
NTSTATUS MtkPmicLeaseRelease(MTK_PMIC_LEASE *Lease) { (void)Lease; return STATUS_DEVICE_BUSY; }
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
    Request=(MTK_PMIC_REQUEST){.Operation=MtkPmicSetModemBootRails};
    CHECK(MtkPmicDispatch(&Request)==MaliOk && Calls==6);
    CHECK(MtkPmicDispatch(NULL)==MaliInvalid);

    /* Every lease operation gets this run's callbacks, not the stored ones. */
    const MTK_PMIC_REQUEST Acquire={.Operation=MtkPmicLeaseAcquireOp,
        .Data.Lease={.Lease=&Lease,.Kind=MtkPmicLeaseConnRails,.Flags=MTK_PMIC_LEASE_TRY}};
    const MTK_PMIC_REQUEST Release={.Operation=MtkPmicLeaseReleaseOp,.Data.Lease={.Lease=&Lease}};
    Lease=(MTK_PMIC_LEASE){0};
    Expected=&Lease;
    Request=Acquire;
    CHECK(MtkPmicServiceExecute(&Request)==MaliOk && Request.Status==STATUS_SUCCESS &&
          Lease.Lease==42 && Lease.Interface.Version==PRM_INTERFACE_V1 && SessionRuns==1);
    /* The run ended before the operation. Busy is what the consumers wait on;
       a closed PRM is the early-boot deferral only while nothing is held. */
    static const struct { MTK_PRM_STAGE Stage; NTSTATUS Status, Lease; MALI_RESULT Result; } Stops[]={
        {PrmStageLock,STATUS_PRM_MODULE_LOCKED,STATUS_DEVICE_BUSY,MaliBusy},
        {PrmStageLock,STATUS_PRM_CONCURRENT_OPERATION,STATUS_DEVICE_BUSY,MaliBusy},
        {PrmStageLock,STATUS_PRM_INTERFACE_INACCESSIBLE,STATUS_PRM_INTERFACE_INACCESSIBLE,MaliOffline},
        {PrmStageLock,STATUS_PRM_HANDLER_NOT_FOUND,STATUS_PRM_HANDLER_NOT_FOUND,MaliUnsupported},
        {PrmStageInterface,STATUS_NOT_SUPPORTED,STATUS_NOT_SUPPORTED,MaliUnsupported},
        {PrmStageInterface,STATUS_INVALID_DEVICE_STATE,STATUS_INVALID_DEVICE_STATE,MaliFault},
    };
    ULONG Before=Calls;
    for(ULONG Index=0;Index<RTL_NUMBER_OF(Stops);++Index) {
        const BOOLEAN AtLock=Stops[Index].Stage==PrmStageLock;
        SessionStage=Stops[Index].Stage;
        SessionStatus=Stops[Index].Status;
        Lease=(MTK_PMIC_LEASE){0};
        Request=Acquire;
        CHECK(MtkPmicServiceExecute(&Request)==MaliOk && Request.Status==Stops[Index].Lease && !Lease.Lease);
        CHECK(Lease.LastAcquireStep==(AtLock?MtkPmicLeaseStepLockModule:MtkPmicLeaseStepGetInterface) &&
              Lease.LastAcquireFailure==Stops[Index].Lease &&
              Lease.LastAcquireLockRaw==(AtLock?SessionStatus:STATUS_SUCCESS));
        Lease.Lease=42;
        Request=Release;
        CHECK(MtkPmicServiceExecute(&Request)==MaliOk && Lease.Lease==42 &&
              Request.Status==(SessionStatus==STATUS_PRM_INTERFACE_INACCESSIBLE?
                               STATUS_DEVICE_NOT_READY:Stops[Index].Lease));
        Request=(MTK_PMIC_REQUEST){.Operation=MtkPmicRtcRead,.Data.Rtc={.Events=&Events}};
        CHECK(MtkPmicServiceExecute(&Request)==Stops[Index].Result);
    }
    CHECK(Calls==Before && MtkPmicServiceExecute(NULL)==MaliInvalid);
    /* The probe and the drain take the lock themselves, not a run. */
    Before=SessionRuns;
    static const struct { NTSTATUS Status, Probe; MALI_RESULT Drain; } Locks[]={
        {STATUS_SUCCESS,STATUS_SUCCESS,MaliOk},
        {STATUS_PRM_MODULE_LOCKED,STATUS_PRM_CONCURRENT_OPERATION,MaliBusy},
        {STATUS_PRM_CONCURRENT_OPERATION,STATUS_PRM_CONCURRENT_OPERATION,MaliBusy},
        {STATUS_PRM_INTERFACE_INACCESSIBLE,STATUS_PRM_INTERFACE_INACCESSIBLE,MaliOffline},
    };
    for(ULONG Index=0;Index<RTL_NUMBER_OF(Locks);++Index) {
        SessionStatus=Locks[Index].Status;
        Request=(MTK_PMIC_REQUEST){.Operation=MtkPmicLeaseProbe};
        CHECK(MtkPmicServiceExecute(&Request)==MaliOk && Request.Status==Locks[Index].Probe);
        Request=(MTK_PMIC_REQUEST){.Operation=MtkPmicDrain};
        CHECK(MtkPmicServiceExecute(&Request)==Locks[Index].Drain);
    }
    CHECK(SessionRuns==Before);
    /* A client built for the earlier provider can still ask for a lease drain. */
    SessionStage=PrmStageNone;
    Request=(MTK_PMIC_REQUEST){.Operation=MtkPmicLeaseDrainOp,.Data.Lease={.Lease=&Lease}};
    CHECK(MtkPmicServiceExecute(&Request)==MaliOk && Request.Status==STATUS_SUCCESS && Lease.Lease==42);
    MTK_PMIC_BUSY_TRACE Trace={0};
    Request=(MTK_PMIC_REQUEST){.Operation=MtkPmicReadTrace,.Data.Trace={.Trace=&Trace}};
    CHECK(MtkPmicServiceExecute(&Request)==MaliOk && Trace.Total==7 &&
          Trace.LockOk==4 && Trace.LockRefused==2 && Trace.LastLockStatus==0xC0EE0204 &&
          Trace.UnlockOk==3 && Trace.UnlockRefused==1 && Trace.LastUnlockStatus==0xC0EE0202 &&
          Trace.LockKept==1);
    return (int)Failure;
}
