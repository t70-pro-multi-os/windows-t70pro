/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "PmicInterface.h"

/* The host serializes calls to this dispatcher. PMIC results and output
 * parameters have the same meaning as the underlying PRM client. */
MALI_RESULT MtkPmicDispatch(MTK_PMIC_REQUEST *Request)
{
    if (!Request) return MaliInvalid;
    switch (Request->Operation) {
    case MtkPmicRead16:
        return MtkSpmPmicPrmRead16(Request->Data.Read.Address, Request->Data.Read.Value);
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
