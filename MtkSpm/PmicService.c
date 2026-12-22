/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "PmicInterface.h"
#include "PrmSession.h"

/* The host serializes calls to this dispatcher. PMIC results and output
 * parameters have the same meaning as the underlying PRM client. */
MALI_RESULT MtkPmicDispatch(MTK_PMIC_REQUEST *Request)
{
    if (!Request) return MaliInvalid;
    switch (Request->Operation) {
    case MtkPmicRead16:
        return MtkSpmPmicPrmRead16(Request->Data.Read.Address, Request->Data.Read.Value);
    case MtkPmicWrite16:
        return MtkSpmPmicPrmWrite16(Request->Data.Write.Address, Request->Data.Write.Value);
    case MtkPmicSetModemBootRails:
        return MtkSpmPmicPrmSetModemBootRails();
    case MtkPmicDrain:
        return MtkSpmPmicPrmDrainKnownLock();
    case MtkPmicQueryKey:
        return MtkSpmPmicPrmQueryKeyIrq();
    case MtkPmicAcquireKey:
        return MtkSpmPmicPrmAcquireKeyIrqLease(Request->Data.AcquireKey.Token);
    case MtkPmicReleaseKey:
        return MtkSpmPmicPrmReleaseKeyIrqLease(Request->Data.ReleaseKey.Token);
    case MtkPmicReadKey:
        return MtkSpmPmicPrmReadKeyIrqSnapshot(Request->Data.ReadKey.Token,
                                                Request->Data.ReadKey.Snapshot);
    case MtkPmicAckKey:
        return MtkSpmPmicPrmAckKeyIrqSnapshot(Request->Data.AckKey.Snapshot);
    case MtkPmicThermal:
        return MtkSpmPmicPrmReadThermalSite(Request->Data.Thermal.Site,
                                             Request->Data.Thermal.Raw,
                                             Request->Data.Thermal.Trim);
    case MtkPmicConfigureAccdet:
        return MtkSpmPmicPrmConfigureAccdet(Request->Data.ConfigureAccdet.Enable,
                                             Request->Data.ConfigureAccdet.RestorePending);
    case MtkPmicReadAccdet:
        return MtkSpmPmicPrmReadAccdetState(Request->Data.Byte.Value);
    case MtkPmicReadAccdetTrim:
        return MtkSpmPmicPrmReadAccdetTrim(Request->Data.Byte.Value);
    case MtkPmicReadAccdetMv:
        return MtkSpmPmicPrmReadAccdetMv(Request->Data.Word.Value);
    case MtkPmicBatteryVoltage:
        return MtkSpmPmicPrmReadBatteryVoltageMv(Request->Data.Word.Value);
    case MtkPmicBatteryTemperature:
        return MtkSpmPmicPrmReadBatteryTemperatureDeciC(Request->Data.Signed.Value);
    case MtkPmicBatteryCurrent:
        return MtkSpmPmicPrmReadBatteryCurrentStockUnits(Request->Data.Signed.Value);
    case MtkPmicBatterySnapshot:
        return MtkSpmPmicPrmReadBatterySnapshotSeed(
            Request->Data.BatterySnapshot.Snapshot,
            Request->Data.BatterySnapshot.TemperatureInvalid,
            Request->Data.BatterySnapshot.VoltageOnly,
            Request->Data.BatterySnapshot.StoredSocPercent);
    case MtkPmicReadTrace:
        MtkSpmPmicPrmReadBusyTrace(Request->Data.Trace.Trace);
        return MaliOk;
    case MtkPmicRtcRead:
        return MtkSpmRtcReadPmicEvents(Request->Data.Rtc.Events);
    case MtkPmicRtcService:
        return MtkSpmRtcServicePmicAlarm(Request->Data.Rtc.Token, Request->Data.Rtc.Events);
    case MtkPmicRtcClear:
        return MtkSpmRtcClearPmicAlarm(Request->Data.Rtc.Generation, Request->Data.Rtc.Events);
    case MtkPmicRtcMarkWake:
        return MtkSpmRtcMarkAlarmWake(Request->Data.Rtc.Generation);
    case MtkPmicRtcAcquire:
        return MtkSpmRtcAcquireEventRoute(Request->Data.Rtc.Events);
    case MtkPmicRtcRelease:
        return MtkSpmRtcReleaseEventRoute(Request->Data.Rtc.Token, Request->Data.Rtc.Events);
    case MtkPmicTripProgram:
        return MtkSpmBatteryTripProgram(Request->Data.Rtc.TokenOutput,
            Request->Data.Rtc.LowMahTenth, Request->Data.Rtc.HighMahTenth);
    case MtkPmicTripRelease:
        return MtkSpmBatteryTripRelease(Request->Data.Rtc.Token);
    case MtkPmicTripRead:
        return MtkSpmBatteryTripRead(Request->Data.Rtc.Trip);
    case MtkPmicTripService:
        return MtkSpmBatteryTripService(Request->Data.Rtc.Trip);
    case MtkPmicTripAcknowledge:
        return MtkSpmBatteryTripAcknowledge(Request->Data.Rtc.Token, Request->Data.Rtc.Generation);
    case MtkPmicLeaseProbe:
        Request->Status = MtkPmicLeaseProbeReady();
        return MaliOk;
    case MtkPmicLeaseAcquireOp:
        Request->Status = MtkPmicLeaseAcquire(Request->Data.Lease.Lease,
            Request->Data.Lease.Kind, Request->Data.Lease.Flags);
        return MaliOk;
    case MtkPmicLeaseReleaseOp:
        Request->Status = MtkPmicLeaseRelease(Request->Data.Lease.Lease);
        return MaliOk;
    case MtkPmicLeaseDrainOp:
        Request->Status = MtkPmicLeaseDrainModule(Request->Data.Lease.Lease);
        return MaliOk;
    case MtkPmicLeaseReadOp:
        Request->Status = MtkPmicLeaseRead(Request->Data.Lease.Lease,
            Request->Data.Lease.Address, Request->Data.Lease.ReadValue);
        return MaliOk;
    case MtkPmicLeaseWriteOp:
        Request->Status = MtkPmicLeaseWrite(Request->Data.Lease.Lease,
            Request->Data.Lease.Address, Request->Data.Lease.Mask,
            Request->Data.Lease.Value);
        return MaliOk;
    default:
        return MaliInvalid;
    }
}


static BOOLEAN IsLeaseOperation(MTK_PMIC_OPERATION Operation)
{
    return Operation >= MtkPmicLeaseAcquireOp && Operation <= MtkPmicLeaseWriteOp;
}

static NTSTATUS ServiceBody(PVOID Context)
{
    MTK_PMIC_REQUEST *Request = Context;
    if (IsLeaseOperation(Request->Operation) && Request->Data.Lease.Lease) {
        /* A lease can outlive a provider restart. Refresh the scoped
         * callbacks before using its stored interface. */
        NTSTATUS Status = MtkPrmScopedInterface(PRM_INTERFACE_V1,
                                               &Request->Data.Lease.Lease->Interface);
        if (Status != STATUS_SUCCESS) {
            Request->Status = Status;
            return (NTSTATUS)MaliOk;
        }
    }
    return (NTSTATUS)MtkPmicDispatch(Request);
}

static MALI_RESULT TransportResult(NTSTATUS Status)
{
    if (Status == STATUS_SUCCESS) return MaliOk;
    if (Status == STATUS_PRM_INTERFACE_INACCESSIBLE || Status == STATUS_DEVICE_NOT_READY)
        return MaliOffline;
    if (Status == STATUS_PRM_CONCURRENT_OPERATION || Status == STATUS_PRM_MODULE_ALREADY_LOCKED ||
        Status == STATUS_DEVICE_BUSY)
        return MaliBusy;
    if (Status == STATUS_NOT_SUPPORTED || Status == STATUS_NOT_FOUND) return MaliUnsupported;
    return MaliFault;
}

MALI_RESULT MtkPmicServiceExecute(MTK_PMIC_REQUEST *Request)
{
    if (!Request) return MaliInvalid;
    if (Request->Operation == MtkPmicReadTrace) {
        MALI_RESULT Result = MtkPmicDispatch(Request);
        MTK_PRM_OWNER_STATS Stats;
        MTK_PMIC_BUSY_TRACE *Trace = Request->Data.Trace.Trace;
        if (Result == MaliOk && Trace && MtkPrmReadStats(&Stats) == STATUS_SUCCESS) {
            Trace->LockOk = Stats.LockOk;
            Trace->LockRefused = Stats.LockRefused;
            Trace->LastLockStatus = Stats.LastLockStatus;
            Trace->UnlockOk = Stats.UnlockOk;
            Trace->UnlockRefused = Stats.UnlockRefused;
            Trace->LastUnlockStatus = Stats.LastUnlockStatus;
            Trace->LockKept = Stats.LockKept;
        }
        return Result;
    }
    if (Request->Operation == MtkPmicLeaseProbe) {
        NTSTATUS Status = MtkPrmProbe();
        Request->Status = Status == STATUS_PRM_MODULE_ALREADY_LOCKED ?
            STATUS_PRM_CONCURRENT_OPERATION : Status;
        return MaliOk;
    }
    if (Request->Operation == MtkPmicDrain) return TransportResult(MtkPrmDrain());
    BOOLEAN Invoked = FALSE;
    MTK_PRM_STAGE Stage = PrmStageNone;
    NTSTATUS Status = MtkPrmRun(ServiceBody, Request, &Invoked, &Stage);
    if (Invoked) return (MALI_RESULT)Status;
    if (IsLeaseOperation(Request->Operation)) {
        MTK_PMIC_LEASE *Lease = Request->Data.Lease.Lease;
        if (Status == STATUS_PRM_MODULE_ALREADY_LOCKED || Status == STATUS_PRM_CONCURRENT_OPERATION)
            Request->Status = STATUS_DEVICE_BUSY;
        else if (Status == STATUS_PRM_INTERFACE_INACCESSIBLE && Lease &&
                 (Lease->Lease || Lease->Outstanding || Lease->ModuleLocked))
            Request->Status = STATUS_DEVICE_NOT_READY;
        else
            Request->Status = Status;
        if (Request->Operation == MtkPmicLeaseAcquireOp && Lease) {
            Lease->LastAcquireStep = Stage == PrmStageDrain ? MtkPmicLeaseStepDrainModule :
                Stage == PrmStageLock ? MtkPmicLeaseStepLockModule :
                Stage == PrmStageInterface ? MtkPmicLeaseStepGetInterface : MtkPmicLeaseStepNone;
            Lease->LastAcquireFailure = Request->Status;
            Lease->LastAcquireLockRaw = Stage == PrmStageLock ? Status : STATUS_SUCCESS;
            Lease->LastAcquireUnlock = Stage == PrmStageDrain ? Status : STATUS_SUCCESS;
        }
        return MaliOk;
    }
    return TransportResult(Status);
}
