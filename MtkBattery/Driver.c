/* SPDX-License-Identifier: GPL-2.0-only */
#include <ntddk.h>
#define T70_TRACE_DRIVER "MtkBattery"
#include "../Tools/T70DriverTrace.h"
#include <wdf.h>
#include <batclass.h>
#include <acpiioct.h>
#include <wmilib.h>
#include <wmistr.h>
#include "BatteryCore.h"
#include "BatteryDiag.h"
#include "Charger.h"
#include "PmicTripInterface.h"
#include "../MtkSpm/PmicPrm.h"
#include "../MtkSpm/RtcEventsPrm.h"

#define MTK_BATTERY_TAG 1U
#define MTK_BATTERY_POLL_TICKS_NORMAL 5L
#define MTK_BATTERY_POLL_TICKS_FAULT 15L
#define MTK_BATTERY_FAILURE_LIMIT 3U
#define MTK_BATTERY_CACHE_MAX_AGE_100NS UINT64_C(100000000)
#define MTK_BATTERY_STALE_FALLBACK_100NS UINT64_C(600000000)
/* Staged PRM probe after a failed snapshot: at most once a minute. */
#define MTK_BATTERY_PROBE_INTERVAL_100NS UINT64_C(600000000)
/* Registry record: at most every 10 s, and every 10 minutes regardless. */
#define MTK_BATTERY_DIAG_INTERVAL_100NS UINT64_C(100000000)
#define MTK_BATTERY_DIAG_HEARTBEAT_100NS UINT64_C(6000000000)
/* Lifetime discharge is saved every 100 mAh. */
#define MTK_BATTERY_DISCHARGE_SAVE_STEP 1000U

EVT_WDF_DRIVER_DEVICE_ADD BatteryDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE BatteryPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE BatteryReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY BatteryD0Entry;
EVT_WDF_DEVICE_D0_EXIT BatteryD0Exit;
EVT_WDF_TIMER BatteryPollTimer;
EVT_WDF_WORKITEM BatterySampleWorkItem;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL BatteryUnsupportedIoctl;
EVT_WDFDEVICE_WDM_IRP_PREPROCESS BatteryPreprocessDeviceControl;
EVT_WDFDEVICE_WDM_IRP_PREPROCESS BatteryPreprocessSystemControl;
WMI_QUERY_REGINFO_CALLBACK BatteryQueryWmiRegInfo;
WMI_QUERY_DATABLOCK_CALLBACK BatteryQueryWmiDataBlock;

BCLASS_QUERY_TAG_CALLBACK BatteryQueryTag;
BCLASS_QUERY_INFORMATION_CALLBACK BatteryQueryInformation;
BCLASS_SET_INFORMATION_CALLBACK BatterySetInformation;
BCLASS_QUERY_STATUS_CALLBACK BatteryQueryStatus;
BCLASS_SET_STATUS_NOTIFY_CALLBACK BatterySetStatusNotify;
BCLASS_DISABLE_STATUS_NOTIFY_CALLBACK BatteryDisableStatusNotify;

typedef struct {
  WDFDEVICE Device;
  WDFWAITLOCK StateLock;         /* committed state; never held across I/O */
  WDFWAITLOCK SampleLock;        /* PRM, ACPI and charger I/O, the record */
  WDFWAITLOCK ClassLock;
  WDFWORKITEM SampleWorkItem;
  WDFTIMER PollTimer;
  PVOID ClassHandle;
  WMILIB_CONTEXT Wmi;
  MTK_BATTERY_CORE Core;
  MTK_BATTERY_STATE State;
  uint64_t CacheTime100ns;
  ULONG BatteryTag;
  ULONG NextTag;
  ULONG ConsecutiveFailures;
  volatile LONG Active;
  volatile LONG WorkQueued;
  volatile LONG BatteryDue;
  volatile LONG ChargerDue;
  volatile LONG StateValidFlag;
  volatile LONG FaultBackoffFlag;
  volatile LONG PollTicks;
  volatile LONG TripReady;
  BOOLEAN StateValid;
  BOOLEAN WmiRegistered;
  BOOLEAN NotifyArmed;
  BOOLEAN NotifyNeedsInitialCheck;
  BATTERY_NOTIFY Notify;
  /* SampleLock */
  uint32_t TripToken;
  BOOLEAN TripMayExist;
  MTK_BATTERY_CHARGER_STATE ChargerState;
  USHORT SystemMv;
  uint64_t ChargerTime100ns;
  BOOLEAN FailureSeen;          /* staged probe eligibility */
  ULONG FirstFailureStage;
  ULONG FirstFailureStatus;
  ULONG FirstFailureMs;
  ULONG LastFailureStage;
  ULONG LastFailureStatus;
  ULONG LastFailureMs;
  ULONG TripReleaseResult;
  NTSTATUS ChargerStopStatus;
  ULONG TraceFlags;
  ULONG FallbackVoltageResult;
  ULONG FallbackTemperatureResult;
  ULONG FallbackCurrentResult;
  ULONG D0EntryPreviousState;
  ULONG D0ExitTargetState;
  ULONG DiagPending;
  uint64_t DiagTime100ns;
  uint64_t ProbeTime100ns;
  uint64_t SavedDischarged;
  MTK_BATTERY_DIAG Diag;
  MTK_BATTERY_CHARGER Charger;
} MTK_BATTERY_DEVICE;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(MTK_BATTERY_DEVICE, BatteryContext)

static UNICODE_STRING mBatteryRegistryPath;
static const uint32_t mProbeAddresses[MTK_BATTERY_DIAG_PROBE_READS] = {
  0x0D0A, /* FG_CTRL */
  0x03A0, 0x03A4, 0x039A, /* OTP trim rows */
  0x0FA8, /* AUXADC BIF control */
  0x012A
};

#define MTK_BATTERY_TRACE_TRIP_RELEASE 0x01U
#define MTK_BATTERY_TRACE_CHARGER_STOP 0x02U
#define MTK_BATTERY_TRACE_SNAPSHOT     0x04U
#define MTK_BATTERY_TRACE_D0_ENTRY     0x08U
#define MTK_BATTERY_RESULT_NOT_RUN    0xffU

static VOID BatteryQueueSample(MTK_BATTERY_DEVICE *Device);

static MALI_RESULT
BatteryReleaseTripLocked (MTK_BATTERY_DEVICE *Device, BOOLEAN Closing)
{
  MALI_RESULT Status;
  Device->TraceFlags |= MTK_BATTERY_TRACE_TRIP_RELEASE;
  if (!Device->TripToken && Device->TripMayExist) {
    MTK_PMIC_BATTERY_TRIP Trip;
    Status = MtkSpmBatteryTripRead(&Trip);
    if (Status != MaliOk) {
      Device->TripReleaseResult = (ULONG)Status;
      return Status;
    }
    Device->TripToken = Trip.Event.Token;
  }
  Status = Device->TripToken ? MtkSpmBatteryTripRelease(Device->TripToken) : MaliOk;
  for (unsigned Retry = 0; Closing && Status == MaliBusy && Device->TripToken && Retry < 2; ++Retry) {
    MTK_PMIC_BATTERY_TRIP Trip;
    /* The GPIO interrupt may already be disconnected. Drain the two BAT1
     * comparators before dropping the lease. */
    if (MtkSpmBatteryTripService(&Trip) != MaliOk || Trip.Event.Token != Device->TripToken ||
        !Trip.Event.Generation || MtkSpmBatteryTripAcknowledge(Trip.Event.Token, Trip.Event.Generation) != MaliOk)
      break;
    Status = MtkSpmBatteryTripRelease(Device->TripToken);
  }
  if (Status == MaliOk) {
    Device->TripToken = 0;
    Device->TripMayExist = FALSE;
  }
  Device->TripReleaseResult = (ULONG)Status;
  return Status;
}

/* Program only from the committed sample. Hardware wakes the system near
 * the threshold; BatteryReadAndUpdate verifies the actual class condition. */
static VOID
BatteryRefreshTripLocked (MTK_BATTERY_DEVICE *Device, uint64_t Now)
{
  MTK_BATTERY_STATE State;
  uint32_t Low, High, LowDelta, HighDelta;
  BOOLEAN Fresh;

  if (!InterlockedCompareExchange(&Device->TripReady, 0, 0)) return;
  WdfWaitLockAcquire(Device->StateLock, NULL);
  Fresh = (BOOLEAN)(Device->StateValid && !Device->ConsecutiveFailures &&
      !Device->Core.ReanchorOnNextSample && Device->CacheTime100ns &&
      Now >= Device->CacheTime100ns &&
      Now - Device->CacheTime100ns <= MTK_BATTERY_CACHE_MAX_AGE_100NS);
  State = Device->State;
  Low = Device->NotifyArmed ? Device->Notify.LowCapacity : 0;
  High = Device->NotifyArmed ? Device->Notify.HighCapacity : 0;
  WdfWaitLockRelease(Device->StateLock);

  if (!Fresh) return;
  MtkBatteryCoreTripDistances(&State, Low, High, &LowDelta, &HighDelta);
  if (LowDelta || HighDelta) {
    /* A lost PRM reply may leave the comparator programmed. Read its
     * token before replacing the earlier arm or accepting new limits. */
    if (!Device->TripToken && Device->TripMayExist) {
      MTK_PMIC_BATTERY_TRIP Trip;
      if (MtkSpmBatteryTripRead(&Trip) != MaliOk) return;
      Device->TripToken = Trip.Event.Token;
    }
    Device->TripMayExist = TRUE;
    (void)MtkSpmBatteryTripProgram(&Device->TripToken, LowDelta, HighDelta);
  } else {
    (void)BatteryReleaseTripLocked(Device, FALSE);
  }
}

static NTSTATUS NTAPI
BatterySetTripReady (PVOID Context, BOOLEAN Ready)
{
  MTK_BATTERY_DEVICE *Device = Context;
  MALI_RESULT Status = MaliOk;
  if (!Device) return STATUS_INVALID_PARAMETER;

  WdfWaitLockAcquire(Device->SampleLock, NULL);
  InterlockedExchange(&Device->TripReady, Ready != FALSE);
  if (!Ready) {
    for (ULONG Attempt = 0; Attempt < 4; ++Attempt) {
      Status = BatteryReleaseTripLocked(Device, TRUE);
      if ((Status != MaliBusy && Status != MaliTimeout) || Attempt == 3) break;
      LARGE_INTEGER Delay;
      Delay.QuadPart = WDF_REL_TIMEOUT_IN_MS(5);
      (void)KeDelayExecutionThread(KernelMode, FALSE, &Delay);
    }
  }
  WdfWaitLockRelease(Device->SampleLock);
  if (Ready) BatteryQueueSample(Device);
  if (Status == MaliOk || Status == MaliUnsupported) return STATUS_SUCCESS;
  return Status == MaliBusy ? STATUS_DEVICE_BUSY : STATUS_IO_DEVICE_ERROR;
}

static NTSTATUS NTAPI
BatteryTripNotify (PVOID Context, ULONG Causes)
{
  MTK_BATTERY_DEVICE *Device = Context;
  if (!Device || !Causes || (Causes & ~(MTK_BATTERY_TRIP_LOW | MTK_BATTERY_TRIP_HIGH)))
    return STATUS_INVALID_PARAMETER;
  if (!InterlockedCompareExchange(&Device->TripReady, 0, 0)) return STATUS_DEVICE_NOT_READY;
  /* D0 entry always queues a fresh reading if the device is still resuming. */
  BatteryQueueSample(Device);
  return STATUS_SUCCESS;
}

static VOID
BatteryTripReference (PVOID Context)
{
  MTK_BATTERY_DEVICE *Device = Context;
  WdfObjectReference(Device->Device);
}

static VOID
BatteryTripDereference (PVOID Context)
{
  MTK_BATTERY_DEVICE *Device = Context;
  WdfObjectDereference(Device->Device);
}

static VOID
BatteryPublishTrip (MTK_BATTERY_DEVICE *Device)
{
  MTK_BATTERY_PMIC_TRIP_INTERFACE Interface = {0};
  WDF_QUERY_INTERFACE_CONFIG Config;
  Interface.Header.Size = sizeof(Interface);
  Interface.Header.Version = 1;
  Interface.Header.Context = Device;
  Interface.Header.InterfaceReference = BatteryTripReference;
  Interface.Header.InterfaceDereference = BatteryTripDereference;
  Interface.SetReady = BatterySetTripReady;
  Interface.NotifyTrip = BatteryTripNotify;
  WDF_QUERY_INTERFACE_CONFIG_INIT(&Config, (PINTERFACE)&Interface,
      &GUID_MTK_BATTERY_PMIC_TRIP_INTERFACE_V1, NULL);
  if (NT_SUCCESS(WdfDeviceAddQueryInterface(Device->Device, &Config)))
    (void)WdfDeviceCreateDeviceInterface(Device->Device, &GUID_DEVINTERFACE_MTK_BATTERY_PMIC_TRIP, NULL);
}

static BOOLEAN
BatteryNotifySatisfied (
  const BATTERY_NOTIFY *Notify,
  const MTK_BATTERY_STATE *State
  )
{
  return (BOOLEAN)MtkBatteryCoreNotificationSatisfied(
    State, Notify->PowerState, Notify->LowCapacity, Notify->HighCapacity);
}

static BOOLEAN
BatteryTagValidLocked (
  const MTK_BATTERY_DEVICE *Device,
  ULONG BatteryTag
  )
{
  return Device != NULL && Device->StateValid &&
    Device->BatteryTag != BATTERY_TAG_INVALID &&
    BatteryTag == Device->BatteryTag;
}

static VOID
BatteryNotifyClassDriver (
  MTK_BATTERY_DEVICE *Device
  )
{
  PVOID ClassHandle;

  WdfWaitLockAcquire(Device->ClassLock, NULL);
  ClassHandle = Device->ClassHandle;
  WdfWaitLockRelease(Device->ClassLock);
  if (ClassHandle != NULL) {
    (void)BatteryClassStatusNotify(ClassHandle);
  }
}

static MTK_BATTERY_AC_STATE
BatteryReadAcState (WDFDEVICE Device)
{
  ACPI_EVAL_INPUT_BUFFER In = {0};
  UCHAR Storage[sizeof(ACPI_EVAL_OUTPUT_BUFFER) + sizeof(ULONGLONG)] = {0};
  PACPI_EVAL_OUTPUT_BUFFER Out = (PACPI_EVAL_OUTPUT_BUFFER)Storage;
  WDF_MEMORY_DESCRIPTOR Input, Output;
  WDF_REQUEST_SEND_OPTIONS Options;
  ULONG_PTR Returned = 0;
  ULONGLONG Value = 0;
  In.Signature = ACPI_EVAL_INPUT_BUFFER_SIGNATURE;
  RtlCopyMemory(In.MethodName, "ACST", 4);
  WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&Input, &In, sizeof(In));
  WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&Output, Storage, sizeof(Storage));
  WDF_REQUEST_SEND_OPTIONS_INIT(&Options, WDF_REQUEST_SEND_OPTION_TIMEOUT);
  WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&Options, WDF_REL_TIMEOUT_IN_SEC(2));
  NTSTATUS Status = WdfIoTargetSendIoctlSynchronously(WdfDeviceGetIoTarget(Device), NULL,
      IOCTL_ACPI_EVAL_METHOD, &Input, &Output, &Options, &Returned);
  if (Status != STATUS_SUCCESS || Returned < sizeof(*Out) || Returned > sizeof(Storage) ||
      Out->Signature != ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE || Out->Count != 1 ||
      Out->Length < sizeof(*Out) || Out->Length > Returned ||
      Out->Argument[0].Type != ACPI_METHOD_ARGUMENT_INTEGER) {
    return MtkBatteryAcUnknown;
  }
  USHORT Bytes = Out->Argument[0].DataLength;
  if ((Bytes != sizeof(ULONG) && Bytes != sizeof(ULONGLONG)) ||
      Out->Length < FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER, Argument[0].Data) + Bytes) {
    return MtkBatteryAcUnknown;
  }
  RtlCopyMemory(&Value, Storage + FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER, Argument[0].Data), Bytes);
  if (Value == 0) return MtkBatteryAcOffline;
  if (Value == 1) return MtkBatteryAcOnline;
  return MtkBatteryAcUnknown;
}

/* Device Parameters values. The record survives a crash: decode it from the
 * SYSTEM hive with Platforms/Teclast/t70proPkg/Tools/decode-battery-diag.py. */
#define MTK_BATTERY_VALUE_NAME(Text) { sizeof(Text) - sizeof(WCHAR), sizeof(Text), (PWCH)(Text) }
static UNICODE_STRING mDiagValueName = MTK_BATTERY_VALUE_NAME(L"MtkBatteryDiag");
static UNICODE_STRING mTraceNames[] = {
  MTK_BATTERY_VALUE_NAME(L"MtkBatteryFirstFailureStage"),
  MTK_BATTERY_VALUE_NAME(L"MtkBatteryFirstFailureStatus"),
  MTK_BATTERY_VALUE_NAME(L"MtkBatteryFirstFailureDetailMs"),
  MTK_BATTERY_VALUE_NAME(L"MtkBatteryLastFailureStage"),
  MTK_BATTERY_VALUE_NAME(L"MtkBatteryLastFailureStatus"),
  MTK_BATTERY_VALUE_NAME(L"MtkBatteryLastFailureDetailMs"),
  MTK_BATTERY_VALUE_NAME(L"MtkBatteryTripReleaseResult"),
  MTK_BATTERY_VALUE_NAME(L"MtkBatteryChargerStopStatus"),
  MTK_BATTERY_VALUE_NAME(L"MtkBatteryTraceFlags"),
  MTK_BATTERY_VALUE_NAME(L"MtkBatteryFallbackVoltageResult"),
  MTK_BATTERY_VALUE_NAME(L"MtkBatteryFallbackTemperatureResult"),
  MTK_BATTERY_VALUE_NAME(L"MtkBatteryFallbackCurrentResult"),
  MTK_BATTERY_VALUE_NAME(L"MtkBatteryD0EntryPreviousState"),
  MTK_BATTERY_VALUE_NAME(L"MtkBatteryD0ExitTargetState")
};
enum {
  BatteryFailureSnapshot = 1,   /* public PRM MALI_RESULT, backend owner unknown */
  BatteryFailureStateUpdate     /* NTSTATUS */
};

static UNICODE_STRING mDischargedValueName = MTK_BATTERY_VALUE_NAME(L"MtkBatteryDischarged");
static UNICODE_STRING mBusyValueName = MTK_BATTERY_VALUE_NAME(L"MtkBatteryPmicBusy");

/* MtkBatteryPmicBusy: the PMIC busy trace of this driver image and when it
 * was saved. Decode it with
 * Platforms/Teclast/t70proPkg/Tools/decode-pmic-busy.py. */
#define MTK_BATTERY_BUSY_FAST_WRITES 8U
typedef struct {
  MTK_PMIC_BUSY_TRACE Trace;
  uint32_t MsSinceBoot;
  uint32_t Writes;
} MTK_BATTERY_BUSY_RECORD;
typedef char MTK_BATTERY_BUSY_RECORD_SIZE_IS_172[
  (sizeof(MTK_BATTERY_BUSY_RECORD) == 172) ? 1 : -1];
static BOOLEAN mBusyBaselineDone;
static uint32_t mBusyWrites, mBusyTotal, mBusyBattery;
static ULONGLONG mBusyTime100ns;

static NTSTATUS
BatteryRegistryWrite (
  MTK_BATTERY_DEVICE *Device,
  PUNICODE_STRING Name,
  ULONG Type,
  PVOID Data,
  ULONG Size
  )
{
  HANDLE Key;
  NTSTATUS Status;
  PDEVICE_OBJECT Pdo = WdfDeviceWdmGetPhysicalDevice(Device->Device);

  if (Pdo == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL) {
    return STATUS_INVALID_DEVICE_STATE;
  }
  Status = IoOpenDeviceRegistryKey(Pdo, PLUGPLAY_REGKEY_DEVICE, KEY_SET_VALUE, &Key);
  if (NT_SUCCESS(Status)) {
    Status = ZwSetValueKey(Key, Name, 0, Type, Data, Size);
    if (NT_SUCCESS(Status)) {
      NTSTATUS TraceStatus = STATUS_SUCCESS;
      if (Name == &mDiagValueName) {
        ULONG Values[] = {Device->FirstFailureStage, Device->FirstFailureStatus, Device->FirstFailureMs,
                          Device->LastFailureStage, Device->LastFailureStatus, Device->LastFailureMs,
                          Device->TripReleaseResult, (ULONG)Device->ChargerStopStatus,
                          Device->TraceFlags, Device->FallbackVoltageResult,
                          Device->FallbackTemperatureResult, Device->FallbackCurrentResult,
                          Device->D0EntryPreviousState, Device->D0ExitTargetState};
        _Static_assert(RTL_NUMBER_OF(mTraceNames) == RTL_NUMBER_OF(Values), "battery trace schema");
        for (ULONG Index = 0; Index < RTL_NUMBER_OF(Values); ++Index) {
          NTSTATUS Write = ZwSetValueKey(Key, &mTraceNames[Index], 0, REG_DWORD,
                                         &Values[Index], sizeof(Values[Index]));
          if (!NT_SUCCESS(Write) && NT_SUCCESS(TraceStatus)) TraceStatus = Write;
        }
      }
      NTSTATUS Flush = ZwFlushKey(Key);
      if (Name == &mDiagValueName) {
        Status = NT_SUCCESS(TraceStatus) ? Flush : TraceStatus;
      }
    }
    ZwClose(Key);
  }
  return Status;
}

static NTSTATUS
BatteryRegistryReadQword (
  MTK_BATTERY_DEVICE *Device,
  PUNICODE_STRING Name,
  ULONGLONG *Value
  )
{
  UCHAR Buffer[FIELD_OFFSET(KEY_VALUE_PARTIAL_INFORMATION, Data) + sizeof(ULONGLONG)];
  PKEY_VALUE_PARTIAL_INFORMATION Info = (PKEY_VALUE_PARTIAL_INFORMATION)Buffer;
  HANDLE Key;
  ULONG Length = 0;
  NTSTATUS Status;
  PDEVICE_OBJECT Pdo = WdfDeviceWdmGetPhysicalDevice(Device->Device);

  if (Pdo == NULL) {
    return STATUS_INVALID_DEVICE_STATE;
  }
  Status = IoOpenDeviceRegistryKey(Pdo, PLUGPLAY_REGKEY_DEVICE, KEY_QUERY_VALUE, &Key);
  if (!NT_SUCCESS(Status)) {
    return Status;
  }
  Status = ZwQueryValueKey(Key, Name, KeyValuePartialInformation, Info, sizeof(Buffer), &Length);
  ZwClose(Key);
  if (!NT_SUCCESS(Status)) {
    return Status;
  }
  if (Info->Type != REG_QWORD || Info->DataLength != sizeof(ULONGLONG)) {
    return STATUS_OBJECT_TYPE_MISMATCH;
  }
  RtlCopyMemory(Value, Info->Data, sizeof(ULONGLONG));
  return STATUS_SUCCESS;
}

/* Caller holds SampleLock. Saves the PMIC busy trace with no need for a
 * good sample: once when the driver first samples, at once when Busy is
 * first counted, then while the counters grow at most every 10 s for the
 * first records and every 10 minutes after that. */
static VOID
BatteryBusyTraceCommit (
  MTK_BATTERY_DEVICE *Device,
  ULONGLONG Now
  )
{
  MTK_BATTERY_BUSY_RECORD Record;
  ULONGLONG Interval;

  MtkSpmPmicPrmReadBusyTrace(&Record.Trace);
  if (mBusyBaselineDone) {
    if (Record.Trace.Total == mBusyTotal &&
        Record.Trace.BatteryBusy == mBusyBattery) {
      return;
    }
    Interval = mBusyWrites <= MTK_BATTERY_BUSY_FAST_WRITES ?
               MTK_BATTERY_DIAG_INTERVAL_100NS :
               MTK_BATTERY_DIAG_HEARTBEAT_100NS;
    if ((mBusyTotal != 0 || mBusyBattery != 0) &&
        Now - mBusyTime100ns < Interval) {
      return;
    }
  }
  Record.MsSinceBoot = (uint32_t)(Now / 10000U);
  Record.Writes = mBusyWrites + 1U;
  if (!NT_SUCCESS(BatteryRegistryWrite(Device, &mBusyValueName, REG_BINARY,
                                       &Record, sizeof(Record)))) {
    return;
  }
  mBusyBaselineDone = TRUE;
  mBusyWrites++;
  mBusyTotal = Record.Trace.Total;
  mBusyBattery = Record.Trace.BatteryBusy;
  mBusyTime100ns = Now;
}

/* Caller holds SampleLock. */
static VOID
BatteryDiagCommit (
  MTK_BATTERY_DEVICE *Device,
  ULONG Reason,
  BOOLEAN Force
  )
{
  MTK_BATTERY_DIAG *R = &Device->Diag;
  ULONGLONG Now = KeQueryInterruptTime();
  NTSTATUS Status;

  if (!Force && R->Sequence != 0 && Now >= Device->DiagTime100ns &&
      Now - Device->DiagTime100ns < MTK_BATTERY_DIAG_INTERVAL_100NS) {
    if (Device->DiagPending == 0) {
      Device->DiagPending = Reason;
    }
    return;
  }
  R->Magic = MTK_BATTERY_DIAG_MAGIC;
  R->Version = MTK_BATTERY_DIAG_VERSION;
  R->Size = sizeof(*R);
  R->Sequence++;
  R->Reason = Reason;
  R->MsSinceBoot = (uint32_t)(Now / 10000U);
  R->Flags = 0;
  WdfWaitLockAcquire(Device->StateLock, NULL);
  if (Device->StateValid) {
    R->Flags |= MTK_BATTERY_DIAG_STATE_VALID;
  }
  if ((Device->State.Flags & MTK_BATTERY_STATE_DEGRADED) != 0) {
    R->Flags |= MTK_BATTERY_DIAG_DEGRADED;
  }
  R->VoltageMv = Device->State.VoltageMv;
  R->CurrentMa = Device->State.CurrentMa;
  R->TemperatureDeciC = Device->State.TemperatureDeciC;
  R->StateOfCharge10000 = Device->State.StateOfCharge10000;
  R->UiPercent = Device->State.UiPercent;
  R->RemainingMahTenth = Device->State.RemainingMahTenth;
  R->PowerState = Device->State.PowerState;
  R->StateFlags = Device->State.Flags;
  R->CycleCount = Device->State.CycleCount;
  R->AcState = Device->Core.AcState;
  R->ConsecutiveFailures = Device->ConsecutiveFailures;
  WdfWaitLockRelease(Device->StateLock);
  if (InterlockedCompareExchange(&Device->Active, 0, 0) != 0) {
    R->Flags |= MTK_BATTERY_DIAG_IN_D0;
  }
  BatteryChargerDiag(&Device->Charger, R);
  Status = BatteryRegistryWrite(Device, &mDiagValueName, REG_BINARY, R, sizeof(*R));
  DbgPrintEx(DPFLTR_IHVDRIVER_ID, NT_SUCCESS(Status) ? DPFLTR_INFO_LEVEL : DPFLTR_ERROR_LEVEL,
             "MtkBattery: seq %lu reason %lu snapshot 0x%08lx first(%lu,0x%08lx) last(%lu,0x%08lx) probe-ms %lu lease 0x%08lx release 0x%08lx trip 0x%08lx charger-stop 0x%08lx save 0x%08lx\n",
             (ULONG)R->Sequence, Reason, (ULONG)R->SnapshotResult, Device->FirstFailureStage,
             Device->FirstFailureStatus, Device->LastFailureStage, Device->LastFailureStatus,
             (ULONG)R->ProbeMs, (ULONG)R->ProbeLeaseResult, (ULONG)R->ProbeReleaseResult, Device->TripReleaseResult,
             (ULONG)Device->ChargerStopStatus, (ULONG)Status);
  if (Device->FallbackVoltageResult != MTK_BATTERY_RESULT_NOT_RUN &&
      (Device->TraceFlags & MTK_BATTERY_TRACE_SNAPSHOT) != 0) {
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL,
               "MtkBattery: seq %lu fallback voltage/temperature/current 0x%08lx/0x%08lx/0x%08lx\n",
               (ULONG)R->Sequence, Device->FallbackVoltageResult,
               Device->FallbackTemperatureResult, Device->FallbackCurrentResult);
  }
  R->WriteStatus = Status;
  Device->DiagTime100ns = Now;
  Device->DiagPending = NT_SUCCESS(Status) ? 0 : Reason;
}

/* Caller holds SampleLock, but not StateLock. */
static VOID
BatteryTraceSampleFailure(MTK_BATTERY_DEVICE *Device, ULONG Stage, ULONG Status, ULONGLONG Now)
{
  ULONG Ms = (ULONG)(Now / 10000U);
  if (Device->FirstFailureStage == 0) {
    Device->FirstFailureStage = Stage;
    Device->FirstFailureStatus = Status;
    Device->FirstFailureMs = Ms;
  }
  Device->LastFailureStage = Stage;
  Device->LastFailureStatus = Status;
  Device->LastFailureMs = Ms;
}

static VOID
BatterySaveDischarged (
  MTK_BATTERY_DEVICE *Device,
  BOOLEAN Force
  )
{
  ULONGLONG Discharged;

  WdfWaitLockAcquire(Device->StateLock, NULL);
  Discharged = Device->Core.DischargedMahTenth;
  WdfWaitLockRelease(Device->StateLock);
  if (Discharged > Device->SavedDischarged &&
      (Force || Discharged - Device->SavedDischarged >= MTK_BATTERY_DISCHARGE_SAVE_STEP) &&
      NT_SUCCESS(BatteryRegistryWrite(Device, &mDischargedValueName, REG_QWORD,
                                      &Discharged, sizeof(Discharged)))) {
    Device->SavedDischarged = Discharged;
  }
}

/* Each public PRM battery call on its own, then the gauge lease with plain
 * reads of the registers the snapshot depends on. Caller holds SampleLock. */
static VOID
BatteryProbe (
  MTK_BATTERY_DEVICE *Device,
  ULONGLONG Now
  )
{
  MTK_BATTERY_DIAG *R = &Device->Diag;
  uint16_t Value16 = 0;
  int32_t Value32 = 0;
  uint64_t Lease = 0;
  ULONG Index;

  Device->ProbeTime100ns = Now;
  R->ProbeMs = (uint32_t)(Now / 10000U);
  R->ProbeVoltageResult = MtkSpmPmicPrmReadBatteryVoltageMv(&Value16);
  R->ProbeVoltageMv = Value16;
  R->ProbeTemperatureResult = MtkSpmPmicPrmReadBatteryTemperatureDeciC(&Value32);
  R->ProbeTemperatureDeciC = Value32;
  Value16 = 0;
  R->ProbeCurrentRawResult = MtkSpmPmicPrmReadBatteryCurrentRaw(&Value16);
  R->ProbeCurrentRaw = Value16;
  Value32 = 0;
  R->ProbeCurrentResult = MtkSpmPmicPrmReadBatteryCurrentStockUnits(&Value32);
  R->ProbeCurrentUnits = Value32;
  for (Index = 0; Index < 4; ++Index) {
    Value16 = 0;
    R->ProbeAdcResult[Index] =
      MtkSpmPmicPrmReadBatteryAdcRaw((MTK_PMIC_BATTERY_ADC_CHANNEL)Index, &Value16);
    R->ProbeAdcRaw[Index] = Value16;
  }
  R->ProbeLeaseResult = MtkSpmPmicPrmAcquireGaugeLease(&Lease);
  for (Index = 0; Index < MTK_BATTERY_DIAG_PROBE_READS; ++Index) {
    R->ProbeReadResult[Index] = 0xFF;
    R->ProbeReadValue[Index] = 0;
    if (R->ProbeLeaseResult == MaliOk) {
      Value16 = 0;
      R->ProbeReadResult[Index] =
        MtkSpmPmicPrmGaugeRead16(Lease, mProbeAddresses[Index], &Value16);
      R->ProbeReadValue[Index] = Value16;
    }
  }
  R->ProbeReleaseResult = R->ProbeLeaseResult == MaliOk ?
    MtkSpmPmicPrmReleaseGaugeLease(Lease) : 0xFF;
}

/* One battery sample. A failed temperature conversion permits a fresh
 * voltage-only sample after the snapshot released its gauge lease. Other
 * eligible failures retry the individual measurements. Caller holds
 * SampleLock. */
static MALI_RESULT
BatterySample (
  MTK_BATTERY_DEVICE *Device,
  ULONGLONG Now,
  BOOLEAN Diagnose,
  MTK_BATTERY_SAMPLE *Sample
  )
{
  MTK_PMIC_BATTERY_SNAPSHOT Pmic;
  MALI_RESULT Snapshot;
  uint8_t TemperatureInvalid = 0, VoltageOnly = 0;
  uint16_t VoltageMv = 0;
  int32_t Value = 0;
  uint8_t SocPercent = UINT8_MAX;
  BOOLEAN ColdAnchor;

  RtlZeroMemory(Sample, sizeof(*Sample));
  Sample->Time100ns = Now;
  RtlZeroMemory(&Pmic, sizeof(Pmic));
  WdfWaitLockAcquire(Device->StateLock, NULL);
  ColdAnchor = !Device->Core.Initialized;
  WdfWaitLockRelease(Device->StateLock);
  Snapshot = MtkSpmPmicPrmReadBatterySnapshotSeed(
    &Pmic, &TemperatureInvalid, &VoltageOnly, ColdAnchor ? &SocPercent : NULL);
  BatteryBusyTraceCommit(Device, Now);
  if (Diagnose) {
    Device->Diag.SnapshotResult = Snapshot;
    Device->TraceFlags |= MTK_BATTERY_TRACE_SNAPSHOT;
    Device->FallbackVoltageResult = MTK_BATTERY_RESULT_NOT_RUN;
    Device->FallbackTemperatureResult = MTK_BATTERY_RESULT_NOT_RUN;
    Device->FallbackCurrentResult = MTK_BATTERY_RESULT_NOT_RUN;
  }
  if (Snapshot == MaliOk) {
    Sample->VoltageMv = Pmic.BatteryVoltageMv;
    if (VoltageOnly) {
      if (Diagnose) Device->Diag.DegradedSamples++;
      return MaliOk;
    }
    Sample->CurrentStockUnits = Pmic.BatteryCurrentStockUnits;
    Sample->TemperatureDeciC = Pmic.BatteryTemperatureDeciC;
    Sample->Flags = MTK_BATTERY_SAMPLE_CURRENT_VALID | MTK_BATTERY_SAMPLE_TEMPERATURE_VALID;
    if (SocPercent != UINT8_MAX) {
      Sample->SocPercent = SocPercent;
      Sample->Flags |= MTK_BATTERY_SAMPLE_SOC_VALID;
    }
    return MaliOk;
  }
  if (Snapshot == MaliOffline || Snapshot == MaliBusy ||
      (Snapshot == MaliInvalid && !TemperatureInvalid)) {
    return Snapshot;
  }
  /* For a known conversion failure, skip the probe and read only voltage. */
  if (Diagnose && !TemperatureInvalid) {
    if (!Device->ProbeSeen) {
      BOOLEAN First = !Device->FirstFailureSeen;
      Device->ProbeSeen = TRUE;
      if (First) {
        Device->FirstFailureSeen = TRUE;
        Device->Diag.FirstFailureMs = (uint32_t)(Now / 10000U);
        Device->Diag.FirstFailureResult = Snapshot;
      }
      BatteryProbe(Device, Now);
      BatteryDiagCommit(Device, First ? MtkBatteryDiagFirstFailure : MtkBatteryDiagProbe, First);
    } else if (Now - Device->ProbeTime100ns >= MTK_BATTERY_PROBE_INTERVAL_100NS) {
      BatteryProbe(Device, Now);
      BatteryDiagCommit(Device, MtkBatteryDiagProbe, FALSE);
    }
  }
  MALI_RESULT Fallback = MtkSpmPmicPrmReadBatteryVoltageMv(&VoltageMv);
  if (Diagnose) Device->FallbackVoltageResult = (ULONG)Fallback;
  if (Fallback != MaliOk) {
    return Snapshot;
  }
  Sample->VoltageMv = VoltageMv;
  if (!TemperatureInvalid) {
    Fallback = MtkSpmPmicPrmReadBatteryTemperatureDeciC(&Value);
    if (Diagnose) Device->FallbackTemperatureResult = (ULONG)Fallback;
    if (Fallback == MaliOk) {
      Sample->TemperatureDeciC = Value;
      Sample->Flags |= MTK_BATTERY_SAMPLE_TEMPERATURE_VALID;
    }
    Value = 0;
    Fallback = MtkSpmPmicPrmReadBatteryCurrentStockUnits(&Value);
    if (Diagnose) Device->FallbackCurrentResult = (ULONG)Fallback;
    if (Fallback == MaliOk) {
      Sample->CurrentStockUnits = Value;
      Sample->Flags |= MTK_BATTERY_SAMPLE_CURRENT_VALID;
    }
  }
  if (Diagnose) {
    Device->Diag.DegradedSamples++;
  }
  return MaliOk;
}

static BOOLEAN
BatteryDropTagLocked (
  MTK_BATTERY_DEVICE *Device
  )
{
  if (!Device->StateValid) {
    return FALSE;
  }
  Device->StateValid = FALSE;
  Device->BatteryTag = BATTERY_TAG_INVALID;
  Device->NotifyArmed = FALSE;
  Device->NotifyNeedsInitialCheck = FALSE;
  InterlockedExchange(&Device->StateValidFlag, 0);
  return TRUE;
}

static BOOLEAN
BatteryPowerFresh (ULONGLONG Now, ULONGLONG Stamp)
{
  return (BOOLEAN)(Stamp != 0 && Now >= Stamp &&
                   Now - Stamp <= MTK_BATTERY_AC_CACHE_MAX_AGE_100NS);
}

/* SampleLock held. A class query can arrive before the first D0 poll. */
static VOID
BatteryForgetChargerSample (MTK_BATTERY_DEVICE *Device)
{
  Device->ChargerState = MtkBatteryChargerUnknown;
  Device->SystemMv = 0;
  Device->ChargerTime100ns = 0;
}

static NTSTATUS
BatteryReadAndUpdate (
  MTK_BATTERY_DEVICE *Device,
  BOOLEAN Force,
  BOOLEAN NotifyClass,
  MTK_BATTERY_STATE *State
  )
{
  MTK_BATTERY_SAMPLE Sample;
  MTK_BATTERY_CORE NextCore;
  MTK_BATTERY_STATE Next;
  MALI_RESULT PmicStatus;
  ULONGLONG Now;
  ULONGLONG AcEvidenceStamp = 0;
  BOOLEAN NotifyClassDriver = FALSE;
  BOOLEAN DropTag = FALSE;
  BOOLEAN WasValid;
  BOOLEAN PowerChanged;
  BOOLEAN AcChanged;
  NTSTATUS Status;

  if (Device == NULL || State == NULL) {
    return STATUS_INVALID_PARAMETER;
  }
  Now = KeQueryInterruptTime();
  WdfWaitLockAcquire(Device->StateLock, NULL);
  if (InterlockedCompareExchange(&Device->Active, 0, 0) == 0 ||
      (!Force && Device->StateValid && Device->CacheTime100ns != 0 &&
       Now >= Device->CacheTime100ns &&
       (!Device->Core.LastKnownAcTime100ns || BatteryPowerFresh(Now, Device->Core.LastKnownAcTime100ns)) &&
       Now - Device->CacheTime100ns <= MTK_BATTERY_CACHE_MAX_AGE_100NS)) {
    Status = Device->StateValid ? STATUS_SUCCESS : STATUS_NO_SUCH_DEVICE;
    if (Device->StateValid) {
      *State = Device->State;
    }
    WdfWaitLockRelease(Device->StateLock);
    return Status;
  }
  WdfWaitLockRelease(Device->StateLock);

  WdfWaitLockAcquire(Device->SampleLock, NULL);
  if (InterlockedCompareExchange(&Device->Active, 0, 0) == 0) {
    WdfWaitLockRelease(Device->SampleLock);
    return BatteryReadAndUpdate(Device, FALSE, FALSE, State);
  }
  /* Do not timestamp a sample before waiting for a concurrent charger poll. */
  Now = KeQueryInterruptTime();
  PmicStatus = BatterySample(Device, Now, NotifyClass, &Sample);
  if (PmicStatus != MaliOk) {
    WdfWaitLockAcquire(Device->StateLock, NULL);
    InterlockedExchange(&Device->FaultBackoffFlag, PmicStatus == MaliFault ? 1 : 0);
    if (!Force && Device->StateValid &&
        (PmicStatus == MaliBusy || PmicStatus == MaliTimeout) &&
        Device->CacheTime100ns != 0 && Now >= Device->CacheTime100ns &&
        (!Device->Core.LastKnownAcTime100ns || BatteryPowerFresh(Now, Device->Core.LastKnownAcTime100ns)) &&
        Now - Device->CacheTime100ns <= MTK_BATTERY_STALE_FALLBACK_100NS) {
      *State = Device->State;
      WdfWaitLockRelease(Device->StateLock);
      WdfWaitLockRelease(Device->SampleLock);
      return STATUS_SUCCESS;
    }
    if (NotifyClass) {
      if (Device->ConsecutiveFailures < MTK_BATTERY_FAILURE_LIMIT) {
        Device->ConsecutiveFailures++;
      }
      if (PmicStatus == MaliFault || PmicStatus == MaliOffline ||
          Device->ConsecutiveFailures >= MTK_BATTERY_FAILURE_LIMIT) {
        DropTag = BatteryDropTagLocked(Device);
      }
    }
    WdfWaitLockRelease(Device->StateLock);
    if (NotifyClass) {
      Device->Diag.SamplesFailed++;
      BatteryTraceSampleFailure(Device, BatteryFailureSnapshot, (ULONG)PmicStatus, Now);
      if (DropTag) {
        Device->Diag.TagDrops++;
        BatteryDiagCommit(Device, MtkBatteryDiagTagDropped, TRUE);
      } else if (PmicStatus == MaliBusy &&
                 (Device->DiagTime100ns == 0 ||
                  Now - Device->DiagTime100ns >= MTK_BATTERY_DIAG_INTERVAL_100NS)) {
        /* No staged probe on Busy; persist only already-observed results. */
        BatteryDiagCommit(Device, MtkBatteryDiagHeartbeat, FALSE);
      }
    }
    WdfWaitLockRelease(Device->SampleLock);
    if (DropTag) {
      BatteryNotifyClassDriver(Device);
    }
    return PmicStatus == MaliBusy || PmicStatus == MaliOffline ||
      PmicStatus == MaliTimeout ? STATUS_DEVICE_NOT_READY :
      STATUS_DEVICE_HARDWARE_ERROR;
  }

  /* The charger owner knows more than ACAD; ask ACPI only without it. */
  if (!BatteryPowerFresh(Now, Device->ChargerTime100ns)) {
    BatteryForgetChargerSample(Device);
  }
  Sample.ChargerState = Device->ChargerState;
  /* Only BatteryChargerPoll commits Target, under this same SampleLock. */
  if (Sample.ChargerState == MtkBatteryChargerDone)
    Sample.ChargeCvMv = (uint16_t)Device->Charger.Core.Target.CvMv;
  Sample.SystemVoltageMv = Device->SystemMv;
  Sample.AcState = Sample.ChargerState == MtkBatteryChargerUnknown ?
    BatteryReadAcState(Device->Device) : MtkBatteryAcUnknown;
  if (Sample.ChargerState == MtkBatteryChargerUnknown && Sample.AcState == MtkBatteryAcUnknown &&
      BatteryPowerFresh(Now, Device->ConfirmedOfflineTime100ns)) {
    /* A bus error cannot undo a confirmed detach because the gauge current
     * is still positive. Preserve the evidence timestamp, not gauge time. */
    Sample.AcState = MtkBatteryAcOffline;
    AcEvidenceStamp = Device->ConfirmedOfflineTime100ns;
  } else if (Sample.AcState == MtkBatteryAcOnline ||
             (Sample.ChargerState != MtkBatteryChargerUnknown &&
              Sample.ChargerState != MtkBatteryChargerOffline)) {
    Device->ConfirmedOfflineTime100ns = 0;
  }

  WdfWaitLockAcquire(Device->StateLock, NULL);
  NextCore = Device->Core;
  Status = MtkBatteryCoreUpdate(&NextCore, &Sample, &Next) ==
      MtkBatteryCoreSuccess ? STATUS_SUCCESS : STATUS_DEVICE_DATA_ERROR;
  if (!NT_SUCCESS(Status)) {
    if (NotifyClass) {
      if (Device->ConsecutiveFailures < MTK_BATTERY_FAILURE_LIMIT) {
        Device->ConsecutiveFailures++;
      }
      if (Device->ConsecutiveFailures >= MTK_BATTERY_FAILURE_LIMIT) {
        DropTag = BatteryDropTagLocked(Device);
      }
    }
    WdfWaitLockRelease(Device->StateLock);
    if (NotifyClass) {
      Device->Diag.SamplesFailed++;
      BatteryTraceSampleFailure(Device, BatteryFailureStateUpdate, (ULONG)Status, Now);
      if (DropTag) {
        Device->Diag.TagDrops++;
        BatteryDiagCommit(Device, MtkBatteryDiagTagDropped, TRUE);
      }
    }
    WdfWaitLockRelease(Device->SampleLock);
    if (DropTag) {
      BatteryNotifyClassDriver(Device);
    }
    return Status;
  }

  /* Reusing a charger reading for another PMIC sample does not make
   * the AC evidence any younger. Keep the owner's actual acquisition time. */
  if (Sample.ChargerState != MtkBatteryChargerUnknown) {
    NextCore.LastKnownAcTime100ns = Device->ChargerTime100ns;
  } else if (AcEvidenceStamp != 0) {
    NextCore.LastKnownAcTime100ns = AcEvidenceStamp;
  }
  WasValid = Device->StateValid;
  PowerChanged = WasValid && Device->State.PowerState != Next.PowerState;
  AcChanged = WasValid && Device->Core.AcState != NextCore.AcState;
  if (NotifyClass && Device->NotifyArmed) {
    BOOLEAN Satisfied = BatteryNotifySatisfied(&Device->Notify, &Next);
    if (Device->NotifyNeedsInitialCheck) {
      NotifyClassDriver = !Satisfied;
      Device->NotifyNeedsInitialCheck = FALSE;
    } else if (Device->StateValid &&
               BatteryNotifySatisfied(&Device->Notify, &Device->State) &&
               !Satisfied) {
      NotifyClassDriver = TRUE;
    }
    if (NotifyClassDriver) {
      Device->NotifyArmed = FALSE;
    }
  }
  if (NotifyClass) {
    NotifyClassDriver = (BOOLEAN)(NotifyClassDriver || PowerChanged);
    Device->Core = NextCore;
    Device->State = Next;
    Device->CacheTime100ns = Now;
    Device->ConsecutiveFailures = 0;
    InterlockedExchange(&Device->FaultBackoffFlag, 0);
    if (!WasValid || Device->BatteryTag == BATTERY_TAG_INVALID) {
      Device->NextTag++;
      if (Device->NextTag == BATTERY_TAG_INVALID) {
        Device->NextTag = MTK_BATTERY_TAG;
      }
      Device->BatteryTag = Device->NextTag;
      NotifyClassDriver = TRUE;
    }
    Device->StateValid = TRUE;
    InterlockedExchange(&Device->StateValidFlag, 1);
  }
  *State = Next;
  WdfWaitLockRelease(Device->StateLock);

  if (NotifyClass) {
    BatteryRefreshTripLocked(Device, Now);
    Device->Diag.SamplesOk++;
    if (!WasValid) {
      BatteryDiagCommit(Device, MtkBatteryDiagValid, TRUE);
    } else if (PowerChanged || AcChanged) {
      BatteryDiagCommit(Device, MtkBatteryDiagPowerChanged, FALSE);
    } else if (Device->DiagPending != 0) {
      BatteryDiagCommit(Device, Device->DiagPending, FALSE);
    } else if (Now - Device->DiagTime100ns >= MTK_BATTERY_DIAG_HEARTBEAT_100NS) {
      BatteryDiagCommit(Device, MtkBatteryDiagHeartbeat, FALSE);
    }
    BatterySaveDischarged(Device, FALSE);
  }
  WdfWaitLockRelease(Device->SampleLock);

  if (NotifyClassDriver) {
    BatteryNotifyClassDriver(Device);
  }
  return STATUS_SUCCESS;
}

static VOID
BatteryQueueWork (
  MTK_BATTERY_DEVICE *Device,
  BOOLEAN Battery
  )
{
  if (Device == NULL ||
      InterlockedCompareExchange(&Device->Active, 0, 0) == 0) {
    return;
  }
  if (Battery) {
    InterlockedExchange(&Device->BatteryDue, 1);
  }
  if (InterlockedCompareExchange(&Device->WorkQueued, 1, 0) == 0) {
    if (InterlockedCompareExchange(&Device->Active, 0, 0) != 0) {
      WdfWorkItemEnqueue(Device->SampleWorkItem);
    } else {
      InterlockedExchange(&Device->WorkQueued, 0);
    }
  }
}

static VOID
BatteryQueueSample (
  MTK_BATTERY_DEVICE *Device
  )
{
  BatteryQueueWork(Device, TRUE);
}

/* A port report or passive cooling change may arrive during a cycle. */
static VOID
BatteryChargerRequestPoll (
  PVOID Context
  )
{
  MTK_BATTERY_DEVICE *Device = Context;
  InterlockedExchange(&Device->ChargerDue, 1);
  BatteryQueueWork(Device, FALSE);
}

VOID
BatteryPollTimer (
  WDFTIMER Timer
  )
{
  WDFDEVICE Device = (WDFDEVICE)WdfTimerGetParentObject(Timer);
  MTK_BATTERY_DEVICE *Context = BatteryContext(Device);
  LONG Ticks;
  LONG NeededTicks;

  if (Context == NULL) {
    return;
  }
  if (InterlockedCompareExchange(&Context->FaultBackoffFlag, 0, 0) != 0) {
    NeededTicks = MTK_BATTERY_POLL_TICKS_FAULT;
  } else if (InterlockedCompareExchange(&Context->StateValidFlag, 0, 0) != 0) {
    NeededTicks = MTK_BATTERY_POLL_TICKS_NORMAL;
  } else {
    NeededTicks = 1L;
  }
  Ticks = InterlockedCompareExchange(&Context->PollTicks, 0, 0) + 1L;
  if (Ticks >= NeededTicks) {
    InterlockedExchange(&Context->PollTicks, 0);
    BatteryQueueWork(Context, TRUE);
  } else {
    InterlockedExchange(&Context->PollTicks, Ticks);
    /* The charger cycle (and its watchdog kick) keeps the normal period
     * while the battery backs off. */
    if (BatteryChargerWantsFastPoll(&Context->Charger) ||
        Ticks % MTK_BATTERY_POLL_TICKS_NORMAL == 0) {
      BatteryQueueWork(Context, FALSE);
    }
  }
}

/* An independent input reading can invalidate charging status, not refresh
 * the age of, or create, a gauge sample. Preserve an already verified
 * discharge/critical flag; do not manufacture discharge or current. */
static BOOLEAN
BatteryPublishOffline (MTK_BATTERY_DEVICE *Context, ULONGLONG Now, BOOLEAN FromAcpi)
{
  BOOLEAN Changed = FALSE;
  WdfWaitLockAcquire(Context->StateLock, NULL);
  Context->Core.LastKnownAcState = MtkBatteryAcOffline;
  Context->Core.LastKnownAcTime100ns = Now;
  if (FromAcpi) Context->Core.AcState = MtkBatteryAcOffline;
  if (Context->StateValid) {
    ULONG Old = Context->State.PowerState;
    Context->State.PowerState &= ~(MTK_BATTERY_POWER_ONLINE | MTK_BATTERY_POWER_CHARGING);
    if (Context->State.RateMw > 0) Context->State.RateMw = MTK_BATTERY_RATE_UNKNOWN;
    Changed = (BOOLEAN)(Old != Context->State.PowerState);
    if (Changed && Context->NotifyArmed &&
        !BatteryNotifySatisfied(&Context->Notify, &Context->State)) {
      Context->NotifyArmed = FALSE;
      Context->NotifyNeedsInitialCheck = FALSE;
    }
  }
  WdfWaitLockRelease(Context->StateLock);
  return Changed;
}

/* Poll the charger under its existing serialization. No caller holds the
 * state lock while the charger uses the bus. */
static BOOLEAN
BatteryApplyCharger (
  MTK_BATTERY_DEVICE *Context,
  const MTK_BATTERY_STATE *Sample
  )
{
  WDFDEVICE Device = Context->Device;
  MTK_BATTERY_CHARGER_STATE ChargerState;
  USHORT SystemMv;
  BOOLEAN Changed;
  BOOLEAN WasOnline;
  BOOLEAN PowerChanged = FALSE;
  MTK_BATTERY_AC_STATE Ac = MtkBatteryAcUnknown;

  WdfWaitLockAcquire(Context->SampleLock, NULL);
  Changed = BatteryChargerPoll(&Context->Charger, Sample,
                               &ChargerState, &SystemMv);
  Context->ChargerTime100ns = KeQueryInterruptTime();
  WdfWaitLockAcquire(Context->StateLock, NULL);
  WasOnline = Context->StateValid && (Context->State.PowerState &
               (MTK_BATTERY_POWER_ONLINE | MTK_BATTERY_POWER_CHARGING)) != 0;
  WdfWaitLockRelease(Context->StateLock);
  // ACAD relies on ACST polling if the optional GPIO wake pin is absent.
  // A successful charger read otherwise bypasses ACST in BatteryReadAndUpdate.
  if ((ChargerState != MtkBatteryChargerUnknown && ChargerState != Context->ChargerState) ||
      (ChargerState == MtkBatteryChargerUnknown && WasOnline)) {
    Ac = BatteryReadAcState(Device);
  }
  /* A verified charger result is authoritative; ACST is an independent
   * fallback only when the charger owner could not confirm input. */
  if (ChargerState == MtkBatteryChargerOffline ||
      (ChargerState == MtkBatteryChargerUnknown && Ac == MtkBatteryAcOffline)) {
    Context->ConfirmedOfflineTime100ns = KeQueryInterruptTime();
    PowerChanged = BatteryPublishOffline(Context, Context->ConfirmedOfflineTime100ns,
                                         ChargerState == MtkBatteryChargerUnknown);
  } else if (ChargerState != MtkBatteryChargerUnknown || Ac == MtkBatteryAcOnline) {
    Context->ConfirmedOfflineTime100ns = 0;
  }
  Changed = (BOOLEAN)(Changed || ChargerState != Context->ChargerState);
  Context->ChargerState = ChargerState;
  Context->SystemMv = SystemMv;
  if (PowerChanged) {
    BatteryDiagCommit(Context, MtkBatteryDiagPowerChanged, FALSE);
  } else if (Changed) {
    BatteryDiagCommit(Context, MtkBatteryDiagCharger, FALSE);
  }
  WdfWaitLockRelease(Context->SampleLock);
  if (PowerChanged) BatteryNotifyClassDriver(Context);
  return Changed;
}

/* The charging cycle first (with the battery as last committed), then the
 * battery when it is due or the charger state changed. */
VOID
BatterySampleWorkItem (
  WDFWORKITEM WorkItem
  )
{
  WDFDEVICE Device = (WDFDEVICE)WdfWorkItemGetParentObject(WorkItem);
  MTK_BATTERY_DEVICE *Context = BatteryContext(Device);
  MTK_BATTERY_STATE State;
  BOOLEAN BatteryValid;
  BOOLEAN Changed = FALSE;

  if (InterlockedCompareExchange(&Context->Active, 0, 0) != 0) {
    BOOLEAN Due = InterlockedExchange(&Context->BatteryDue, 0) != 0;
    InterlockedExchange(&Context->ChargerDue, 0);
    WdfWaitLockAcquire(Context->StateLock, NULL);
    // A delayed worker must not authorize charging from an old temperature.
    // Keep the existing fault backoff when a previous sample failed.
    BatteryValid = (BOOLEAN)(Context->StateValid && !Context->Core.ReanchorOnNextSample &&
                             !Context->ConsecutiveFailures);
    if (BatteryValid && !BatteryPowerFresh(KeQueryInterruptTime(), Context->CacheTime100ns)) {
      BatteryValid = FALSE;
      Due = TRUE;
    }
    State = Context->State;
    WdfWaitLockRelease(Context->StateLock);
    Changed = BatteryApplyCharger(Context, BatteryValid ? &State : NULL);
    if (Due || Changed) {
      MTK_BATTERY_STATE Fresh;
      NTSTATUS Status = BatteryReadAndUpdate(Context, TRUE, TRUE, &Fresh);
      /* A newly hot battery or a lost temperature must affect this cycle,
       * including when the previous cached reading is still valid for UI.
       * Reapply at most once. Do not recursively resample the gauge. */
      if (InterlockedCompareExchange(&Context->Active, 0, 0) != 0) {
        if (!NT_SUCCESS(Status)) {
          if (BatteryValid) (void)BatteryApplyCharger(Context, NULL);
        } else if (!BatteryValid ||
                   ((Fresh.Flags ^ State.Flags) & MTK_BATTERY_STATE_TEMPERATURE_VALID) ||
                   Fresh.TemperatureDeciC != State.TemperatureDeciC ||
                   (Fresh.UiPercent >= 90) != (State.UiPercent >= 90)) {
          (void)BatteryApplyCharger(Context, &Fresh);
        }
      }
    }
  }
  InterlockedExchange(&Context->WorkQueued, 0);
  /* Recheck after dropping ownership. A concurrent callback either queues
   * its own pass or leaves this flag for us. Never poll in the callback. */
  if (InterlockedCompareExchange(&Context->ChargerDue, 0, 0) != 0 ||
      InterlockedCompareExchange(&Context->BatteryDue, 0, 0) != 0) {
    BatteryQueueWork(Context, FALSE);
  }
}

NTSTATUS
BatteryD0Entry (
  WDFDEVICE Device,
  WDF_POWER_DEVICE_STATE PreviousState
  )
{
    T70_TRACE_POWER(PreviousState);
  MTK_BATTERY_DEVICE *Context = BatteryContext(Device);
  InterlockedExchange(&Context->PollTicks, 0);
  InterlockedExchange(&Context->Active, 1);
  BatteryChargerStart(&Context->Charger);
  WdfWaitLockAcquire(Context->SampleLock, NULL);
  Context->D0EntryPreviousState = (ULONG)PreviousState;
  Context->TraceFlags |= MTK_BATTERY_TRACE_D0_ENTRY;
  BatteryDiagCommit(Context, MtkBatteryDiagD0Entry, TRUE);
  WdfWaitLockRelease(Context->SampleLock);
  WdfTimerStart(Context->PollTimer, WDF_REL_TIMEOUT_IN_MS(MTK_BATTERY_TIMER_TICK_MS));
  BatteryQueueSample(Context);
  DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL,
             "MtkBattery: D0 entry from %lu; poll armed and sample requested\n", (ULONG)PreviousState);
  return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

NTSTATUS
BatteryD0Exit (
  WDFDEVICE Device,
  WDF_POWER_DEVICE_STATE TargetState
  )
{
    T70_TRACE_POWER(TargetState);
  MTK_BATTERY_DEVICE *Context = BatteryContext(Device);

  InterlockedExchange(&Context->Active, 0);
  WdfTimerStop(Context->PollTimer, TRUE);
  WdfWorkItemFlush(Context->SampleWorkItem);
  NTSTATUS StopStatus = BatteryChargerStop(&Context->Charger);
  WdfWaitLockAcquire(Context->SampleLock, NULL);
  Context->ChargerStopStatus = StopStatus;
  Context->D0ExitTargetState = (ULONG)TargetState;
  Context->TraceFlags |= MTK_BATTERY_TRACE_CHARGER_STOP;
  if (TargetState == WdfPowerDeviceD3Final)
    (void)BatteryReleaseTripLocked(Context, TRUE);
  else
    BatteryRefreshTripLocked(Context, KeQueryInterruptTime());
  BatteryForgetChargerSample(Context);
  Context->ConfirmedOfflineTime100ns = 0;
  BatterySaveDischarged(Context, TRUE);
  BatteryDiagCommit(Context, MtkBatteryDiagD0Exit, TRUE);
  WdfWaitLockRelease(Context->SampleLock);
  WdfWaitLockAcquire(Context->StateLock, NULL);
  Context->CacheTime100ns = 0;
  MtkBatteryCoreSuspend(&Context->Core);
  WdfWaitLockRelease(Context->StateLock);
  /* Polling was stopped and all device locks have been dropped. This only
     retries a known, previously refused module release, never gauge I/O. */
  MALI_RESULT Drain = MtkSpmPmicPrmDrainKnownLock();
  T70_TRACE_STAGE(1, Drain, TargetState);
  DbgPrintEx(DPFLTR_IHVDRIVER_ID, NT_SUCCESS(StopStatus) ? DPFLTR_INFO_LEVEL : DPFLTR_ERROR_LEVEL,
             "MtkBattery: D0 exit to %lu charger stop 0x%08lx\n", (ULONG)TargetState, (ULONG)StopStatus);
  return (NTSTATUS)T70_TRACE_RESULT(StopStatus);
}

NTSTATUS
BatteryPrepareHardware (
  WDFDEVICE Device,
  WDFCMRESLIST ResourcesRaw,
  WDFCMRESLIST ResourcesTranslated
  )
{
    T70_TRACE_ENTRY();
  MTK_BATTERY_DEVICE *Context = BatteryContext(Device);
  BATTERY_MINIPORT_INFO_V1_1 Info;
  NTSTATUS Status;
  PDEVICE_OBJECT DeviceObject;
  ULONGLONG Discharged = 0;

  UNREFERENCED_PARAMETER(ResourcesRaw);
  PAGED_CODE();

  /* Charger resources are optional: without them the driver is a gauge. */
  (void)BatteryChargerPrepare(&Context->Charger, ResourcesTranslated);
  if (NT_SUCCESS(BatteryRegistryReadQword(Context, &mDischargedValueName, &Discharged))) {
    WdfWaitLockAcquire(Context->StateLock, NULL);
    MtkBatteryCoreSetDischarged(&Context->Core, Discharged);
    WdfWaitLockRelease(Context->StateLock);
    Context->SavedDischarged = Discharged;
  }

  RtlZeroMemory(&Info, sizeof(Info));
  Info.MajorVersion = BATTERY_CLASS_MAJOR_VERSION;
  Info.MinorVersion = BATTERY_CLASS_MINOR_VERSION_1;
  Info.Context = Context;
  Info.QueryTag = BatteryQueryTag;
  Info.QueryInformation = BatteryQueryInformation;
  Info.SetInformation = BatterySetInformation;
  Info.QueryStatus = BatteryQueryStatus;
  Info.SetStatusNotify = BatterySetStatusNotify;
  Info.DisableStatusNotify = BatteryDisableStatusNotify;
  Info.Pdo = WdfDeviceWdmGetPhysicalDevice(Device);
  Info.DeviceName = NULL;
  Info.Fdo = WdfDeviceWdmGetDeviceObject(Device);

  WdfWaitLockAcquire(Context->ClassLock, NULL);
  if (Context->ClassHandle == NULL) {
    Status = BatteryClassInitializeDevice(
      (PBATTERY_MINIPORT_INFO)&Info, &Context->ClassHandle);
  } else {
    Status = STATUS_SUCCESS;
  }
  WdfWaitLockRelease(Context->ClassLock);
  WdfWaitLockAcquire(Context->SampleLock, NULL);
  Context->Diag.ClassStatus = Status;
  BatteryDiagCommit(Context, MtkBatteryDiagPrepare, TRUE);
  WdfWaitLockRelease(Context->SampleLock);
  if (!NT_SUCCESS(Status)) {
    return (NTSTATUS)T70_TRACE_RESULT(Status);
  }

  Context->Wmi.GuidCount = 0;
  Context->Wmi.GuidList = NULL;
  Context->Wmi.QueryWmiRegInfo = BatteryQueryWmiRegInfo;
  Context->Wmi.QueryWmiDataBlock = BatteryQueryWmiDataBlock;
  Context->Wmi.SetWmiDataBlock = NULL;
  Context->Wmi.SetWmiDataItem = NULL;
  Context->Wmi.ExecuteWmiMethod = NULL;
  Context->Wmi.WmiFunctionControl = NULL;
  DeviceObject = WdfDeviceWdmGetDeviceObject(Device);
  Status = IoWMIRegistrationControl(DeviceObject, WMIREG_ACTION_REGISTER);
  if (NT_SUCCESS(Status)) {
    Context->WmiRegistered = TRUE;
  } else {
    /* Battery IOCTLs and class registration remain usable without WMI. */
    Status = STATUS_SUCCESS;
  }
  return (NTSTATUS)T70_TRACE_RESULT(Status);
}

NTSTATUS
BatteryReleaseHardware (
  WDFDEVICE Device,
  WDFCMRESLIST ResourcesTranslated
  )
{
    T70_TRACE_ENTRY();
  MTK_BATTERY_DEVICE *Context = BatteryContext(Device);
  NTSTATUS Status = STATUS_SUCCESS;
  NTSTATUS WmiStatus;

  UNREFERENCED_PARAMETER(ResourcesTranslated);
  PAGED_CODE();

  InterlockedExchange(&Context->Active, 0);
  WdfTimerStop(Context->PollTimer, TRUE);
  WdfWorkItemFlush(Context->SampleWorkItem);
  Status = BatterySetTripReady(Context, FALSE);
  BatteryChargerRelease(&Context->Charger);
  WdfWaitLockAcquire(Context->SampleLock, NULL);
  BatteryForgetChargerSample(Context);
  BatteryDiagCommit(Context, MtkBatteryDiagRelease, TRUE);
  WdfWaitLockRelease(Context->SampleLock);
  WdfWaitLockAcquire(Context->StateLock, NULL);
  (void)BatteryDropTagLocked(Context);
  WdfWaitLockRelease(Context->StateLock);

  if (Context->WmiRegistered) {
    WmiStatus = IoWMIRegistrationControl(
      WdfDeviceWdmGetDeviceObject(Device), WMIREG_ACTION_DEREGISTER);
    Context->WmiRegistered = FALSE;
    if (!NT_SUCCESS(WmiStatus)) {
      Status = WmiStatus;
    }
  }

  WdfWaitLockAcquire(Context->ClassLock, NULL);
  if (Context->ClassHandle != NULL) {
    NTSTATUS UnloadStatus = BatteryClassUnload(Context->ClassHandle);
    Context->ClassHandle = NULL;
    if (NT_SUCCESS(Status) && !NT_SUCCESS(UnloadStatus)) {
      Status = UnloadStatus;
    }
  }
  WdfWaitLockRelease(Context->ClassLock);
  MALI_RESULT Drain = MtkSpmPmicPrmDrainKnownLock();
  T70_TRACE_STAGE(2, Drain, 0);
  return (NTSTATUS)T70_TRACE_RESULT(Status);
}

NTSTATUS
BatteryDeviceAdd (
  WDFDRIVER Driver,
  PWDFDEVICE_INIT DeviceInit
  )
{
    T70_TRACE_ENTRY();
  WDF_OBJECT_ATTRIBUTES DeviceAttributes;
  WDF_OBJECT_ATTRIBUTES ChildAttributes;
  WDF_OBJECT_ATTRIBUTES LockAttributes;
  WDF_OBJECT_ATTRIBUTES TimerAttributes;
  WDF_OBJECT_ATTRIBUTES WorkAttributes;
  WDF_PNPPOWER_EVENT_CALLBACKS PnpCallbacks;
  WDF_IO_QUEUE_CONFIG QueueConfig;
  WDF_WORKITEM_CONFIG WorkConfig;
  WDF_TIMER_CONFIG TimerConfig;
  WDFDEVICE Device;
  WDFQUEUE Queue;
  MTK_BATTERY_DEVICE *Context;
  NTSTATUS Status;

  PAGED_CODE();

  RtlInitUnicodeString(
    &mBatteryRegistryPath, WdfDriverGetRegistryPath(Driver));

  WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&PnpCallbacks);
  PnpCallbacks.EvtDevicePrepareHardware = BatteryPrepareHardware;
  PnpCallbacks.EvtDeviceReleaseHardware = BatteryReleaseHardware;
  PnpCallbacks.EvtDeviceD0Entry = BatteryD0Entry;
  PnpCallbacks.EvtDeviceD0Exit = BatteryD0Exit;
  WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &PnpCallbacks);

  Status = WdfDeviceInitAssignWdmIrpPreprocessCallback(
    DeviceInit, BatteryPreprocessDeviceControl, IRP_MJ_DEVICE_CONTROL, NULL, 0);
  if (!NT_SUCCESS(Status)) {
    return (NTSTATUS)T70_TRACE_RESULT(Status);
  }
  Status = WdfDeviceInitAssignWdmIrpPreprocessCallback(
    DeviceInit, BatteryPreprocessSystemControl, IRP_MJ_SYSTEM_CONTROL, NULL, 0);
  if (!NT_SUCCESS(Status)) {
    return (NTSTATUS)T70_TRACE_RESULT(Status);
  }

  WDF_OBJECT_ATTRIBUTES_INIT(&DeviceAttributes);
  WDF_OBJECT_ATTRIBUTES_SET_CONTEXT_TYPE(&DeviceAttributes, MTK_BATTERY_DEVICE);
  Status = WdfDeviceCreate(&DeviceInit, &DeviceAttributes, &Device);
  if (!NT_SUCCESS(Status)) {
    return (NTSTATUS)T70_TRACE_RESULT(Status);
  }

  Context = BatteryContext(Device);
  Context->Device = Device;
  Context->ChargerState = MtkBatteryChargerUnknown;
  MtkBatteryCoreInitialize(&Context->Core);

  WDF_OBJECT_ATTRIBUTES_INIT(&LockAttributes);
  LockAttributes.ParentObject = Device;
  Status = WdfWaitLockCreate(&LockAttributes, &Context->StateLock);
  if (NT_SUCCESS(Status)) {
    Status = WdfWaitLockCreate(&LockAttributes, &Context->SampleLock);
  }
  if (NT_SUCCESS(Status)) {
    Status = WdfWaitLockCreate(&LockAttributes, &Context->ClassLock);
  }
  if (!NT_SUCCESS(Status)) {
    return (NTSTATUS)T70_TRACE_RESULT(Status);
  }

  WDF_WORKITEM_CONFIG_INIT(&WorkConfig, BatterySampleWorkItem);
  WDF_OBJECT_ATTRIBUTES_INIT(&WorkAttributes);
  WorkAttributes.ParentObject = Device;
  Status = WdfWorkItemCreate(
    &WorkConfig, &WorkAttributes, &Context->SampleWorkItem);
  if (!NT_SUCCESS(Status)) {
    return (NTSTATUS)T70_TRACE_RESULT(Status);
  }

  WDF_TIMER_CONFIG_INIT_PERIODIC(
    &TimerConfig, BatteryPollTimer, MTK_BATTERY_TIMER_TICK_MS);
  WDF_OBJECT_ATTRIBUTES_INIT(&TimerAttributes);
  TimerAttributes.ParentObject = Device;
  Status = WdfTimerCreate(
    &TimerConfig, &TimerAttributes, &Context->PollTimer);
  if (!NT_SUCCESS(Status)) {
    return (NTSTATUS)T70_TRACE_RESULT(Status);
  }

  /* The charger interface for MtkUsb (query interface and device interface). */
  Status = BatteryChargerCreate(Device, &Context->Charger, BatteryChargerRequestPoll, Context);
  if (!NT_SUCCESS(Status)) {
    return (NTSTATUS)T70_TRACE_RESULT(Status);
  }

  WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(
    &QueueConfig, WdfIoQueueDispatchSequential);
  QueueConfig.EvtIoDeviceControl = BatteryUnsupportedIoctl;
  WDF_OBJECT_ATTRIBUTES_INIT(&ChildAttributes);
  ChildAttributes.ParentObject = Device;
  Status = WdfIoQueueCreate(Device, &QueueConfig, &ChildAttributes, &Queue);
  if (NT_SUCCESS(Status)) BatteryPublishTrip(Context);
  return (NTSTATUS)T70_TRACE_RESULT(Status);
}

VOID
BatteryUnsupportedIoctl (
  WDFQUEUE Queue,
  WDFREQUEST Request,
  size_t OutputBufferLength,
  size_t InputBufferLength,
  ULONG IoControlCode
  )
{
  UNREFERENCED_PARAMETER(Queue);
  UNREFERENCED_PARAMETER(OutputBufferLength);
  UNREFERENCED_PARAMETER(InputBufferLength);
  UNREFERENCED_PARAMETER(IoControlCode);
  WdfRequestComplete(Request, STATUS_NOT_SUPPORTED);
}

NTSTATUS
BatteryPreprocessDeviceControl (
  WDFDEVICE Device,
  PIRP Irp
  )
{
  MTK_BATTERY_DEVICE *Context = BatteryContext(Device);
  NTSTATUS Status = STATUS_NOT_SUPPORTED;

  PAGED_CODE();
  WdfWaitLockAcquire(Context->ClassLock, NULL);
  if (Context->ClassHandle != NULL) {
    Status = BatteryClassIoctl(Context->ClassHandle, Irp);
  }
  WdfWaitLockRelease(Context->ClassLock);
  if (Status == STATUS_NOT_SUPPORTED) {
    IoSkipCurrentIrpStackLocation(Irp);
    Status = WdfDeviceWdmDispatchPreprocessedIrp(Device, Irp);
  }
  return Status;
}

NTSTATUS
BatteryPreprocessSystemControl (
  WDFDEVICE Device,
  PIRP Irp
  )
{
  MTK_BATTERY_DEVICE *Context = BatteryContext(Device);
  PDEVICE_OBJECT DeviceObject = WdfDeviceWdmGetDeviceObject(Device);
  SYSCTL_IRP_DISPOSITION Disposition = IrpForward;
  NTSTATUS Status = STATUS_NOT_IMPLEMENTED;

  PAGED_CODE();
  WdfWaitLockAcquire(Context->ClassLock, NULL);
  if (Context->ClassHandle != NULL) {
    Status = BatteryClassSystemControl(
      Context->ClassHandle, &Context->Wmi, DeviceObject, Irp, &Disposition);
  }
  WdfWaitLockRelease(Context->ClassLock);

  switch (Disposition) {
  case IrpProcessed:
    return Status;
  case IrpNotCompleted:
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return Status;
  case IrpForward:
  case IrpNotWmi:
  default:
    IoSkipCurrentIrpStackLocation(Irp);
    return WdfDeviceWdmDispatchPreprocessedIrp(Device, Irp);
  }
}

NTSTATUS
BatteryQueryWmiRegInfo (
  PDEVICE_OBJECT DeviceObject,
  PULONG RegFlags,
  PUNICODE_STRING InstanceName,
  PUNICODE_STRING *RegistryPath,
  PUNICODE_STRING MofResourceName,
  PDEVICE_OBJECT *Pdo
  )
{
  WDFDEVICE Device = WdfWdmDeviceGetWdfDeviceHandle(DeviceObject);
  UNREFERENCED_PARAMETER(InstanceName);
  UNREFERENCED_PARAMETER(MofResourceName);
  PAGED_CODE();

  *RegFlags = WMIREG_FLAG_INSTANCE_PDO;
  *RegistryPath = &mBatteryRegistryPath;
  *Pdo = WdfDeviceWdmGetPhysicalDevice(Device);
  return STATUS_SUCCESS;
}

NTSTATUS
BatteryQueryWmiDataBlock (
  PDEVICE_OBJECT DeviceObject,
  PIRP Irp,
  ULONG GuidIndex,
  ULONG InstanceIndex,
  ULONG InstanceCount,
  PULONG InstanceLengthArray,
  ULONG BufferAvail,
  PUCHAR Buffer
  )
{
  WDFDEVICE Device = WdfWdmDeviceGetWdfDeviceHandle(DeviceObject);
  MTK_BATTERY_DEVICE *Context = BatteryContext(Device);
  NTSTATUS Status;

  PAGED_CODE();
  if (InstanceIndex != 0 || InstanceCount != 1) {
    return WmiCompleteRequest(
      DeviceObject, Irp, STATUS_INVALID_PARAMETER, 0, IO_NO_INCREMENT);
  }
  if (InstanceLengthArray == NULL) {
    return WmiCompleteRequest(
      DeviceObject, Irp, STATUS_BUFFER_TOO_SMALL, 0, IO_NO_INCREMENT);
  }

  Status = BatteryClassQueryWmiDataBlock(
    Context->ClassHandle, DeviceObject, Irp, GuidIndex,
    InstanceLengthArray, BufferAvail, Buffer);
  if (Status == STATUS_WMI_GUID_NOT_FOUND) {
    Status = WmiCompleteRequest(
      DeviceObject, Irp, STATUS_WMI_GUID_NOT_FOUND, 0, IO_NO_INCREMENT);
  }
  return Status;
}

NTSTATUS
BatteryQueryTag (
  PVOID Context,
  PULONG BatteryTag
  )
{
  MTK_BATTERY_DEVICE *Device = (MTK_BATTERY_DEVICE *)Context;

  if (Device == NULL || BatteryTag == NULL) {
    return STATUS_INVALID_PARAMETER;
  }
  WdfWaitLockAcquire(Device->StateLock, NULL);
  if (Device->StateValid && Device->BatteryTag != BATTERY_TAG_INVALID) {
    *BatteryTag = Device->BatteryTag;
    WdfWaitLockRelease(Device->StateLock);
    return STATUS_SUCCESS;
  }
  WdfWaitLockRelease(Device->StateLock);
  *BatteryTag = BATTERY_TAG_INVALID;
  return STATUS_NO_SUCH_DEVICE;
}

static NTSTATUS
BatteryGetInformation (
  MTK_BATTERY_DEVICE *Context,
  BATTERY_QUERY_INFORMATION_LEVEL Level,
  PVOID Buffer,
  ULONG BufferLength,
  PULONG ReturnedLength
  )
{
  MTK_BATTERY_STATE State;
  NTSTATUS Status;

  if (ReturnedLength == NULL) {
    return STATUS_INVALID_PARAMETER;
  }
  *ReturnedLength = 0;

  switch (Level) {
  case BatteryInformation:
    *ReturnedLength = sizeof(BATTERY_INFORMATION);
    if (Buffer == NULL || BufferLength < sizeof(BATTERY_INFORMATION)) {
      return STATUS_BUFFER_TOO_SMALL;
    }
    {
      BATTERY_INFORMATION Info;
      RtlZeroMemory(&Info, sizeof(Info));
      Info.Capabilities = BATTERY_SYSTEM_BATTERY | BATTERY_SEALED;
      Info.Technology = 1;
      Info.Chemistry[0] = 'L';
      Info.Chemistry[1] = 'I';
      Info.Chemistry[2] = 'O';
      Info.Chemistry[3] = 'N';
      /* The stock gauge capacity: profile depth at vboot x mean OCV. */
      Info.DesignedCapacity = (ULONG)MtkBatteryCoreDesignCapacityMwh();
      Info.FullChargedCapacity = Info.DesignedCapacity;
      /* Android low (20 %) and critical (5 %) map to WDK Alert2 and Alert1. */
      Info.DefaultAlert1 = Info.DesignedCapacity / 20U;
      Info.DefaultAlert2 = Info.DesignedCapacity / 5U;
      Info.CriticalBias = 0;
      WdfWaitLockAcquire(Context->StateLock, NULL);
      Info.CycleCount = Context->StateValid ? Context->State.CycleCount : 0;
      WdfWaitLockRelease(Context->StateLock);
      RtlCopyMemory(Buffer, &Info, sizeof(Info));
      *ReturnedLength = sizeof(Info);
      return STATUS_SUCCESS;
    }

  case BatteryTemperature:
    *ReturnedLength = sizeof(ULONG);
    if (Buffer == NULL || BufferLength < sizeof(ULONG)) {
      return STATUS_BUFFER_TOO_SMALL;
    }
    Status = BatteryReadAndUpdate(Context, FALSE, FALSE, &State);
    if (!NT_SUCCESS(Status)) {
      return STATUS_NO_SUCH_DEVICE;
    }
    if ((State.Flags & MTK_BATTERY_STATE_TEMPERATURE_VALID) == 0) {
      *ReturnedLength = 0;
      return STATUS_INVALID_DEVICE_REQUEST;
    }
    {
      ULONG TemperatureKelvinTenth =
        (ULONG)(State.TemperatureDeciC + 2731);
      RtlCopyMemory(Buffer, &TemperatureKelvinTenth, sizeof(TemperatureKelvinTenth));
      *ReturnedLength = sizeof(TemperatureKelvinTenth);
      return STATUS_SUCCESS;
    }

  case BatteryEstimatedTime:
    *ReturnedLength = sizeof(ULONG);
    if (Buffer == NULL || BufferLength < sizeof(ULONG)) {
      return STATUS_BUFFER_TOO_SMALL;
    }
    Status = BatteryReadAndUpdate(Context, FALSE, FALSE, &State);
    if (!NT_SUCCESS(Status)) {
      return STATUS_NO_SUCH_DEVICE;
    }
    {
      ULONG Seconds = BATTERY_UNKNOWN_TIME;
      if (State.RateMw != MTK_BATTERY_RATE_UNKNOWN && State.RateMw < 0 &&
          State.RemainingCapacityMwh > 0) {
        uint64_t Estimate =
          ((uint64_t)State.RemainingCapacityMwh * 3600U) /
          (uint32_t)(-State.RateMw);
        Seconds = Estimate > MAXULONG ? MAXULONG : (ULONG)Estimate;
      }
      RtlCopyMemory(Buffer, &Seconds, sizeof(Seconds));
      *ReturnedLength = sizeof(Seconds);
      return STATUS_SUCCESS;
    }

  case BatteryDeviceName:
  case BatteryManufactureName:
  case BatteryUniqueID:
    {
      static const WCHAR Name[] = L"Internal Battery";
      static const WCHAR Manufacturer[] = L"Teclast";
      static const WCHAR UniqueId[] = L"MT6789-MT6366-0";
      const WCHAR *Text;
      ULONG Bytes;

      if (Level == BatteryDeviceName) {
        Text = Name;
        Bytes = sizeof(Name);
      } else if (Level == BatteryManufactureName) {
        Text = Manufacturer;
        Bytes = sizeof(Manufacturer);
      } else {
        Text = UniqueId;
        Bytes = sizeof(UniqueId);
      }
      if (Buffer == NULL || BufferLength < Bytes) {
        *ReturnedLength = Bytes;
        return STATUS_BUFFER_TOO_SMALL;
      }
      RtlCopyMemory(Buffer, Text, Bytes);
      *ReturnedLength = Bytes;
      return STATUS_SUCCESS;
    }

  case BatteryGranularityInformation:
    *ReturnedLength = sizeof(BATTERY_REPORTING_SCALE);
    if (Buffer == NULL || BufferLength < sizeof(BATTERY_REPORTING_SCALE)) {
      return STATUS_BUFFER_TOO_SMALL;
    }
    {
      BATTERY_REPORTING_SCALE Scale;
      /* The shown capacity moves in 1 % steps. */
      Scale.Granularity = (ULONG)MtkBatteryCoreDesignCapacityMwh() / 100U;
      Scale.Capacity = (ULONG)MtkBatteryCoreDesignCapacityMwh();
      RtlCopyMemory(Buffer, &Scale, sizeof(Scale));
      *ReturnedLength = sizeof(Scale);
      return STATUS_SUCCESS;
    }

  case BatteryManufactureDate:
  case BatterySerialNumber:
  default:
    return STATUS_INVALID_DEVICE_REQUEST;
  }
}

NTSTATUS
BatteryQueryInformation (
  PVOID Context,
  ULONG BatteryTag,
  BATTERY_QUERY_INFORMATION_LEVEL Level,
  LONG AtRate,
  PVOID Buffer,
  ULONG BufferLength,
  PULONG ReturnedLength
  )
{
  MTK_BATTERY_DEVICE *Device = (MTK_BATTERY_DEVICE *)Context;
  BOOLEAN ValidTag;

  UNREFERENCED_PARAMETER(AtRate);
  if (Device == NULL) {
    return STATUS_NO_SUCH_DEVICE;
  }
  WdfWaitLockAcquire(Device->StateLock, NULL);
  ValidTag = BatteryTagValidLocked(Device, BatteryTag);
  WdfWaitLockRelease(Device->StateLock);
  if (!ValidTag) {
    return STATUS_NO_SUCH_DEVICE;
  }
  return BatteryGetInformation(
    Device, Level, Buffer, BufferLength, ReturnedLength);
}

NTSTATUS
BatterySetInformation (
  PVOID Context,
  ULONG BatteryTag,
  BATTERY_SET_INFORMATION_LEVEL Level,
  PVOID Buffer
  )
{
  MTK_BATTERY_DEVICE *Device = (MTK_BATTERY_DEVICE *)Context;
  BOOLEAN ValidTag;

  UNREFERENCED_PARAMETER(Level);
  UNREFERENCED_PARAMETER(Buffer);
  if (Device == NULL) {
    return STATUS_NO_SUCH_DEVICE;
  }
  WdfWaitLockAcquire(Device->StateLock, NULL);
  ValidTag = BatteryTagValidLocked(Device, BatteryTag);
  WdfWaitLockRelease(Device->StateLock);
  if (!ValidTag) {
    return STATUS_NO_SUCH_DEVICE;
  }
  return STATUS_NOT_SUPPORTED;
}

NTSTATUS
BatteryQueryStatus (
  PVOID Context,
  ULONG BatteryTag,
  PBATTERY_STATUS BatteryStatus
  )
{
  MTK_BATTERY_DEVICE *Device = (MTK_BATTERY_DEVICE *)Context;
  MTK_BATTERY_STATE State;
  BOOLEAN ValidTag;
  NTSTATUS Status;

  if (Device == NULL || BatteryStatus == NULL) {
    return STATUS_INVALID_PARAMETER;
  }
  WdfWaitLockAcquire(Device->StateLock, NULL);
  ValidTag = BatteryTagValidLocked(Device, BatteryTag);
  WdfWaitLockRelease(Device->StateLock);
  if (!ValidTag) {
    return STATUS_NO_SUCH_DEVICE;
  }
  Status = BatteryReadAndUpdate(Device, FALSE, FALSE, &State);
  if (!NT_SUCCESS(Status)) {
    /* Return STATUS_NO_SUCH_DEVICE so battc invalidates the tag instead of
       tight-looping IOCTL_BATTERY_QUERY_STATUS in PopBatteryWorker. */
    return STATUS_NO_SUCH_DEVICE;
  }

  BatteryStatus->PowerState = State.PowerState;
  BatteryStatus->Capacity = (ULONG)State.RemainingCapacityMwh;
  BatteryStatus->Voltage = (ULONG)State.VoltageMv;
  /* MTK_BATTERY_RATE_UNKNOWN is BATTERY_UNKNOWN_RATE. */
  BatteryStatus->Rate = State.RateMw;
  return STATUS_SUCCESS;
}

NTSTATUS
BatterySetStatusNotify (
  PVOID Context,
  ULONG BatteryTag,
  PBATTERY_NOTIFY BatteryNotify
  )
{
  MTK_BATTERY_DEVICE *Device = (MTK_BATTERY_DEVICE *)Context;
  const ULONG AllowedPowerState = BATTERY_POWER_ON_LINE |
      BATTERY_DISCHARGING | BATTERY_CHARGING | BATTERY_CRITICAL;

  if (Device == NULL) {
    return STATUS_NO_SUCH_DEVICE;
  }
  if (BatteryNotify == NULL) {
    return STATUS_INVALID_PARAMETER;
  }
  if ((BatteryNotify->PowerState & ~AllowedPowerState) != 0 ||
      (BatteryNotify->LowCapacity != 0 &&
       BatteryNotify->HighCapacity != 0 &&
       BatteryNotify->HighCapacity != BATTERY_UNKNOWN_CAPACITY &&
       BatteryNotify->LowCapacity > BatteryNotify->HighCapacity)) {
    return STATUS_NOT_SUPPORTED;
  }

  WdfWaitLockAcquire(Device->StateLock, NULL);
  if (!BatteryTagValidLocked(Device, BatteryTag)) {
    WdfWaitLockRelease(Device->StateLock);
    return STATUS_NO_SUCH_DEVICE;
  }
  Device->Notify = *BatteryNotify;
  Device->NotifyArmed = TRUE;
  Device->NotifyNeedsInitialCheck = TRUE;
  WdfWaitLockRelease(Device->StateLock);
  BatteryQueueSample(Device);
  return STATUS_SUCCESS;
}

NTSTATUS
BatteryDisableStatusNotify (
  PVOID Context
  )
{
  MTK_BATTERY_DEVICE *Device = (MTK_BATTERY_DEVICE *)Context;
  if (Device == NULL) {
    return STATUS_INVALID_PARAMETER;
  }
  WdfWaitLockAcquire(Device->StateLock, NULL);
  Device->NotifyArmed = FALSE;
  Device->NotifyNeedsInitialCheck = FALSE;
  RtlZeroMemory(&Device->Notify, sizeof(Device->Notify));
  WdfWaitLockRelease(Device->StateLock);
  if (InterlockedCompareExchange(&Device->TripReady, 0, 0)) BatteryQueueSample(Device);
  return STATUS_SUCCESS;
}

NTSTATUS
DriverEntry (
  PDRIVER_OBJECT DriverObject,
  PUNICODE_STRING RegistryPath
  )
{
    T70_TRACE_ENTRY();
  WDF_DRIVER_CONFIG Config;
  WDF_OBJECT_ATTRIBUTES Attributes;
  WDFDRIVER Driver;
  NTSTATUS Status;

  UNREFERENCED_PARAMETER(RegistryPath);
  WDF_DRIVER_CONFIG_INIT(&Config, BatteryDeviceAdd);
  WDF_OBJECT_ATTRIBUTES_INIT(&Attributes);
  Status = WdfDriverCreate(
    DriverObject, RegistryPath, &Attributes, &Config, &Driver);
  if (NT_SUCCESS(Status)) {
    RtlInitUnicodeString(
      &mBatteryRegistryPath, WdfDriverGetRegistryPath(Driver));
  }
  return (NTSTATUS)T70_TRACE_RESULT(Status);
}

#undef T70_TRACE_DRIVER
