/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <ntddk.h>
#define T70_TRACE_DRIVER "MtkPmicWake"
#define T70_TRACE_FAILURES_ONLY
#include "../Tools/T70DriverTrace.h"
#include <wdf.h>
#include "../MtkSpm/PmicWdfClient.h"
#include <acpiioct.h>
#include "../MtkButtons/PowerKeyInterface.h"
#include "../MtkBattery/PmicTripInterface.h"
#include "../MtkGpio/PmicGateInterface.h"
#include "../MtkSpm/PmicWakeDispatch.h"

#define PMIC_RETRY_MIN_MS 20U
#define PMIC_RETRY_MAX_MS 1000U

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD PmicWakeAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE PmicWakePrepare;
EVT_WDF_DEVICE_RELEASE_HARDWARE PmicWakeRelease;
EVT_WDF_DEVICE_D0_ENTRY PmicWakeD0Entry;
EVT_WDF_DEVICE_D0_ENTRY_POST_INTERRUPTS_ENABLED PmicWakeD0Ready;
EVT_WDF_DEVICE_D0_EXIT_PRE_INTERRUPTS_DISABLED PmicWakeD0Quiesce;
EVT_WDF_DEVICE_ARM_WAKE_FROM_S0 PmicWakeArm;
EVT_WDF_DEVICE_WAKE_FROM_S0_TRIGGERED PmicWakeS0Triggered;
EVT_WDF_DEVICE_DISARM_WAKE_FROM_S0 PmicWakeDisarm;
EVT_WDF_INTERRUPT_ISR PmicWakeIsr;
EVT_WDF_INTERRUPT_ENABLE PmicWakeEnable;
EVT_WDF_INTERRUPT_DISABLE PmicWakeDisable;
EVT_WDF_TIMER PmicWakeRecover;
EVT_WDF_IO_TARGET_QUERY_REMOVE ProviderQueryRemove;
EVT_WDF_IO_TARGET_REMOVE_CANCELED ProviderRemoveCanceled;
EVT_WDF_IO_TARGET_REMOVE_COMPLETE ProviderRemoveComplete;

/* Persisted ABI: append phases only and update the version if layout changes. */
typedef enum {
  WakeDiagPrepareResult, WakeDiagPrepareRtc, WakeDiagGpioProvider, WakeDiagKeyProvider,
  WakeDiagRegisterBattery, WakeDiagGateAcquire, WakeDiagGateRelease, WakeDiagRouteAcquire,
  WakeDiagRouteRelease, WakeDiagDispatch, WakeDiagBatteryRead, WakeDiagBatteryService,
  WakeDiagBatteryProvider, WakeDiagBatteryNotify, WakeDiagBatteryAck, WakeDiagAlarmNotify,
  WakeDiagAlarmMark, WakeDiagWakeRtc, WakeDiagD0Entry, WakeDiagArm, WakeDiagQuiesce,
  WakeDiagCloseBattery, WakeDiagUnregisterBattery, WakeDiagReleaseResult, WakeDiagKeyDrain, WakeDiagDispatchFlags,
  WakeDiagDispatchSummary, WakeDiagCount
} WAKE_DIAG_PHASE;
typedef struct {
  ULONG Version;
  ULONG Count;
  ULONGLONG Phase[WakeDiagCount]; /* bit 32 = observed, bits 31:0 = raw result */
} WAKE_DIAG_RECORD;
#define WAKE_DIAG_TIMER_LIMIT 16

typedef struct {
  WDFDEVICE Device;
  WDFINTERRUPT Interrupt;
  WDFTIMER RecoveryTimer;
  WDFWAITLOCK InterruptLock;
  /* Held for a call into BAT0; taken before InterruptLock. The provider
     interfaces change only under both. */
  WDFWAITLOCK ProviderLock;
  WDFIOTARGET GpioTarget, KeyTarget, BatteryTarget;
  PVOID BatteryNotifications;
  MTK_BATTERY_PMIC_TRIP_INTERFACE Battery;
  MTK_PMIC_BATTERY_TRIP PendingTrip;
  MTK_PMIC_IRQ_GATE_INTERFACE Gate;
  MTK_BUTTONS_POWER_KEY_INTERFACE Key;
  ULONGLONG GateToken;
  uint32_t RouteToken, PendingAlarm, NotifiedAlarm, WakeAlarm, WakeMarkPending;
  BOOLEAN AlarmWakeArmed;
  unsigned RetryDelay;
  BOOLEAN Online, Connected, WorkerEnabled, RetryDispatch, Notifying;
  BOOLEAN BatteryWire, BatteryProbePending, BatteryProbing;
  BOOLEAN TripNotifying, TripNotified;
  volatile LONG64 DiagPhase[WakeDiagCount];
  volatile LONG DiagPublishing, DiagTimerWrites;
  WAKE_DIAG_RECORD DiagPublished;
} PMIC_WAKE_DEVICE;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(PMIC_WAKE_DEVICE,PmicWakeGetDevice)
typedef struct { BOOLEAN Gone; } PMIC_PROVIDER;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(PMIC_PROVIDER,PmicProviderGet)

/* The ISR/locked paths only update fixed-size atomic slots, never the registry.
 * Only lifecycle callbacks and the passive worker publish after dropping the
 * wait lock. No lease tokens or input or battery event payloads are retained. */
static void ObserveWake(PMIC_WAKE_DEVICE *D,WAKE_DIAG_PHASE Phase,ULONG Result)
{
  InterlockedExchange64(&D->DiagPhase[Phase],(LONG64)(0x100000000ULL|Result));
}

static void PublishWake(PMIC_WAKE_DEVICE *D,BOOLEAN Timer)
{
  WAKE_DIAG_RECORD Snapshot={1,WakeDiagCount,{0}};
  HANDLE Key;
  UNICODE_STRING Name;
  if (KeGetCurrentIrql()!=PASSIVE_LEVEL ||
      InterlockedCompareExchange(&D->DiagPublishing,1,0)!=0)
    return;
  if (!Timer || D->DiagTimerWrites<WAKE_DIAG_TIMER_LIMIT) {
    for (unsigned Index=0;Index<WakeDiagCount;++Index)
      Snapshot.Phase[Index]=(ULONGLONG)InterlockedCompareExchange64(&D->DiagPhase[Index],0,0);
    if (RtlCompareMemory(&Snapshot,&D->DiagPublished,sizeof(Snapshot))!=sizeof(Snapshot)) {
      if (Timer) InterlockedIncrement(&D->DiagTimerWrites);
      if (NT_SUCCESS(IoOpenDeviceRegistryKey(WdfDeviceWdmGetPhysicalDevice(D->Device),
                  PLUGPLAY_REGKEY_DEVICE,KEY_SET_VALUE,&Key))) {
        RtlInitUnicodeString(&Name,L"MtkPmicWakeDiagV1");
        if (NT_SUCCESS(ZwSetValueKey(Key,&Name,0,REG_BINARY,&Snapshot,sizeof(Snapshot))))
          D->DiagPublished=Snapshot;
        ZwClose(Key);
      }
    }
  }
  InterlockedExchange(&D->DiagPublishing,0);
}

static NTSTATUS WakeResult(PMIC_WAKE_DEVICE *D, WAKE_DIAG_PHASE Phase, NTSTATUS Status)
{
  ObserveWake(D,Phase,(ULONG)Status);
  PublishWake(D,FALSE);
  return Status;
}

static MALI_RESULT FromNtStatus(NTSTATUS Status)
{
  switch (Status) {
  case STATUS_SUCCESS: return MaliOk;
  case STATUS_DEVICE_BUSY: return MaliBusy;
  case STATUS_NOT_SUPPORTED: return MaliUnsupported;
  case STATUS_DEVICE_NOT_READY:
  case STATUS_DEVICE_REMOVED: return MaliOffline;
  case STATUS_IO_TIMEOUT: return MaliTimeout;
  default: return MaliFault;
  }
}

static void ScheduleLocked(PMIC_WAKE_DEVICE *D,unsigned Delay);

static void LockProviders(PMIC_WAKE_DEVICE *D)
{
  WdfWaitLockAcquire(D->ProviderLock,NULL);
  WdfWaitLockAcquire(D->InterruptLock,NULL);
}

static void UnlockProviders(PMIC_WAKE_DEVICE *D)
{
  WdfWaitLockRelease(D->InterruptLock);
  WdfWaitLockRelease(D->ProviderLock);
}

/* Without a lock: closing the target waits for its callbacks below. */
static void CloseProvider(PMIC_WAKE_DEVICE *D,WDFIOTARGET *Target,PINTERFACE Interface,USHORT Size)
{
  LockProviders(D);
  const WDFIOTARGET Closing=*Target;
  const INTERFACE Header=*Interface;
  *Target=NULL;
  RtlZeroMemory(Interface,Size);
  UnlockProviders(D);
  if (Header.InterfaceDereference) Header.InterfaceDereference(Header.Context);
  if (Closing) {
    WdfIoTargetClose(Closing);
    WdfObjectDelete(Closing);
  }
}

/* MSDN "Using Driver-Defined Interfaces": the interface of another device is
 * released in the removal callbacks of its I/O target. */
static void ForgetProvider(PMIC_WAKE_DEVICE *D,WDFIOTARGET Target)
{
  INTERFACE Header={0};
  LockProviders(D);
  PmicProviderGet(Target)->Gone=TRUE;
  if (Target==D->BatteryTarget) {
    Header=D->Battery.Header;
    RtlZeroMemory(&D->Battery,sizeof(D->Battery));
    ObserveWake(D,WakeDiagBatteryProvider,(ULONG)STATUS_DEVICE_REMOVED);
  } else if (Target==D->KeyTarget) {
    Header=D->Key.Header;
    RtlZeroMemory(&D->Key,sizeof(D->Key));
    ObserveWake(D,WakeDiagKeyProvider,(ULONG)STATUS_DEVICE_REMOVED);
  } else if (Target==D->GpioTarget) {
    Header=D->Gate.Header;
    RtlZeroMemory(&D->Gate,sizeof(D->Gate));
    ObserveWake(D,WakeDiagGpioProvider,(ULONG)STATUS_DEVICE_REMOVED);
  }
  UnlockProviders(D);
  if (Header.InterfaceDereference) Header.InterfaceDereference(Header.Context);
}

NTSTATUS ProviderQueryRemove(WDFIOTARGET Target)
{
  PMIC_WAKE_DEVICE *D=PmicWakeGetDevice(WdfIoTargetGetDevice(Target));
  /* The line cannot be served without the GPIO gate and the power key. A
     new driver for either starts with the next boot. */
  if (Target==D->GpioTarget || Target==D->KeyTarget) return STATUS_UNSUCCESSFUL;
  ForgetProvider(D,Target);
  WdfIoTargetCloseForQueryRemove(Target);
  return STATUS_SUCCESS;
}

VOID ProviderRemoveCanceled(WDFIOTARGET Target)
{
  PMIC_WAKE_DEVICE *D=PmicWakeGetDevice(WdfIoTargetGetDevice(Target));
  WdfWaitLockAcquire(D->InterruptLock,NULL);
  if (Target==D->BatteryTarget) {
    D->BatteryProbePending=TRUE;
    ScheduleLocked(D,1);
  }
  WdfWaitLockRelease(D->InterruptLock);
}

VOID ProviderRemoveComplete(WDFIOTARGET Target)
{
  ForgetProvider(PmicWakeGetDevice(WdfIoTargetGetDevice(Target)),Target);
  WdfIoTargetClose(Target);
}

static NTSTATUS OpenProvider(PMIC_WAKE_DEVICE *D,const GUID *DeviceId,const GUID *QueryId,
                             PINTERFACE Interface,USHORT Size,WDFIOTARGET *Target)
{
  union {
    INTERFACE Header;
    MTK_PMIC_IRQ_GATE_INTERFACE Gate;
    MTK_BUTTONS_POWER_KEY_INTERFACE Key;
    MTK_BATTERY_PMIC_TRIP_INTERFACE Battery;
  } Api={0};
  WDF_IO_TARGET_OPEN_PARAMS Open;
  WDF_OBJECT_ATTRIBUTES Attributes;
  WCHAR *Links=NULL;
  UNICODE_STRING Link;
  WDFIOTARGET Candidate;
  NTSTATUS Status=IoGetDeviceInterfaces(DeviceId,NULL,0,&Links);
  if (!NT_SUCCESS(Status)) {
    if (Links) ExFreePool(Links);
    return Status;
  }
  if (!Links) return STATUS_DEVICE_NOT_READY;
  RtlInitUnicodeString(&Link,Links);
  if (!Link.Length || Links[Link.Length/sizeof(WCHAR)] ||
      Links[Link.Length/sizeof(WCHAR)+1]) {
    ExFreePool(Links);
    return STATUS_DEVICE_CONFIGURATION_ERROR;
  }
  WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attributes,PMIC_PROVIDER);
  Status=WdfIoTargetCreate(D->Device,&Attributes,&Candidate);
  if (!NT_SUCCESS(Status)) {
    ExFreePool(Links);
    return Status;
  }
  WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&Open,&Link,FILE_READ_DATA);
  Open.ShareAccess=FILE_SHARE_READ|FILE_SHARE_WRITE;
  Open.EvtIoTargetQueryRemove=ProviderQueryRemove;
  Open.EvtIoTargetRemoveCanceled=ProviderRemoveCanceled;
  Open.EvtIoTargetRemoveComplete=ProviderRemoveComplete;
  Status=WdfIoTargetOpen(Candidate,&Open);
  ExFreePool(Links);
  if (!NT_SUCCESS(Status)) {
    WdfObjectDelete(Candidate);
    return Status;
  }
  Status=WdfIoTargetQueryForInterface(Candidate,QueryId,&Api.Header,Size,1,NULL);
  if (!NT_SUCCESS(Status)) {
    RtlZeroMemory(&Api,sizeof(Api));
  } else if (Api.Header.Size!=Size || Api.Header.Version!=1 || !Api.Header.InterfaceDereference) {
    Status=STATUS_DEVICE_CONFIGURATION_ERROR;
  } else {
    LockProviders(D);
    if (PmicProviderGet(Candidate)->Gone) {
      Status=STATUS_DEVICE_REMOVED;
    } else {
      RtlCopyMemory(Interface,&Api,Size);
      *Target=Candidate;
    }
    UnlockProviders(D);
  }
  if (!NT_SUCCESS(Status)) CloseProvider(D,&Candidate,&Api.Header,sizeof(Api));
  return Status;
}

static void CloseProviders(PMIC_WAKE_DEVICE *D)
{
  CloseProvider(D,&D->KeyTarget,&D->Key.Header,sizeof(D->Key));
  CloseProvider(D,&D->GpioTarget,&D->Gate.Header,sizeof(D->Gate));
}

static NTSTATUS OpenProviders(PMIC_WAKE_DEVICE *D)
{
  static const GUID KeysDevice=GUID_DEVINTERFACE_MTK_BUTTONS_POWER_KEY;
  static const GUID KeysQuery=GUID_MTK_BUTTONS_POWER_KEY_QUERY_V1;
  NTSTATUS Status;

  Status=OpenProvider(D,&GUID_DEVINTERFACE_MTK_PMIC_IRQ_GATE,
                    &GUID_MTK_PMIC_IRQ_GATE_INTERFACE_V1,&D->Gate.Header,
                    sizeof(D->Gate),&D->GpioTarget);
  ObserveWake(D,WakeDiagGpioProvider,(ULONG)Status);
  if (!NT_SUCCESS(Status)) return Status;
  if (!D->Gate.Acquire || !D->Gate.Release) {
    ObserveWake(D,WakeDiagGpioProvider,(ULONG)STATUS_DEVICE_CONFIGURATION_ERROR);
    CloseProviders(D);
    return STATUS_DEVICE_CONFIGURATION_ERROR;
  }

  Status=OpenProvider(D,&KeysDevice,&KeysQuery,&D->Key.Header,
                    sizeof(D->Key),&D->KeyTarget);
  ObserveWake(D,WakeDiagKeyProvider,(ULONG)Status);
  if (!NT_SUCCESS(Status)) {
    CloseProviders(D);
    return Status;
  }
  if (!D->Key.DrainCapturedPowerKey) {
    ObserveWake(D,WakeDiagKeyProvider,(ULONG)STATUS_DEVICE_CONFIGURATION_ERROR);
    CloseProviders(D);
    return STATUS_DEVICE_CONFIGURATION_ERROR;
  }
  return STATUS_SUCCESS;
}

static NTSTATUS NTAPI BatteryInterfaceChanged(PVOID Payload,PVOID Context)
{
  PMIC_WAKE_DEVICE *D=Context;
  UNREFERENCED_PARAMETER(Payload);
  WdfWaitLockAcquire(D->InterruptLock,NULL);
  D->BatteryProbePending=TRUE;
  ScheduleLocked(D,1);
  WdfWaitLockRelease(D->InterruptLock);
  return STATUS_SUCCESS;
}

/* The battery provider can start after the interrupt owner and leave again.
 * Its target and its callbacks run outside the passive interrupt lock. */
static void ProbeBattery(PMIC_WAKE_DEVICE *D)
{
  MTK_PMIC_BATTERY_TRIP Events;
  MALI_RESULT Probe;
  NTSTATUS Status=STATUS_DEVICE_NOT_READY;

  WdfWaitLockAcquire(D->InterruptLock,NULL);
  if (!D->WorkerEnabled || !D->BatteryProbePending || D->BatteryProbing) {
    WdfWaitLockRelease(D->InterruptLock);
    return;
  }
  D->BatteryProbePending=FALSE;
  if (D->Battery.NotifyTrip) {
    WdfWaitLockRelease(D->InterruptLock);
    return;
  }
  D->BatteryProbing=TRUE;
  WdfWaitLockRelease(D->InterruptLock);

  /* The target of a provider that has left. */
  CloseProvider(D,&D->BatteryTarget,&D->Battery.Header,sizeof(D->Battery));
  Probe=MtkSpmBatteryTripRead(&Events);
  ObserveWake(D,WakeDiagBatteryRead,(ULONG)Probe);
  if (Probe==MaliOk) {
    Status=OpenProvider(D,&GUID_DEVINTERFACE_MTK_BATTERY_PMIC_TRIP,
        &GUID_MTK_BATTERY_PMIC_TRIP_INTERFACE_V1,&D->Battery.Header,sizeof(D->Battery),&D->BatteryTarget);
    if (NT_SUCCESS(Status)) {
      WdfWaitLockAcquire(D->ProviderLock,NULL);
      Status=D->Battery.SetReady?D->Battery.SetReady(D->Battery.Header.Context,TRUE):STATUS_DEVICE_REMOVED;
      WdfWaitLockRelease(D->ProviderLock);
      if (!NT_SUCCESS(Status)) ForgetProvider(D,D->BatteryTarget);
    }
    ObserveWake(D,WakeDiagBatteryProvider,(ULONG)Status);
  }

  WdfWaitLockAcquire(D->InterruptLock,NULL);
  if (Probe==MaliOk) D->BatteryWire=TRUE;
  if (Probe==MaliBusy || Probe==MaliTimeout) D->BatteryProbePending=TRUE;
  if (NT_SUCCESS(Status)) D->RetryDispatch=TRUE;
  D->BatteryProbing=FALSE;
  WdfWaitLockRelease(D->InterruptLock);
}

/* InterruptLock held. */
static BOOLEAN TripWaiting(const PMIC_WAKE_DEVICE *D)
{
  return D->Battery.NotifyTrip && D->PendingTrip.Event.Generation;
}

static BOOLEAN IsLevelInterrupt(PCM_PARTIAL_RESOURCE_DESCRIPTOR Resource)
{
  return Resource && Resource->Type==CmResourceTypeInterrupt &&
         (Resource->ShareDisposition==CmResourceShareDeviceExclusive ||
          Resource->ShareDisposition==CmResourceShareDriverExclusive) &&
         !(Resource->Flags&(CM_RESOURCE_INTERRUPT_LATCHED|CM_RESOURCE_INTERRUPT_MESSAGE));
}

NTSTATUS PmicWakePrepare(WDFDEVICE Device,WDFCMRESLIST Raw,WDFCMRESLIST Translated)
{
    T70_TRACE_ENTRY();
  PMIC_WAKE_DEVICE *D=PmicWakeGetDevice(Device);
  PCM_PARTIAL_RESOURCE_DESCRIPTOR RawIrq,Irq;
  MTK_RTC_PMIC_EVENTS Events;
  WDF_INTERRUPT_CONFIG Config;
  NTSTATUS Status;

  if (!Raw || !Translated || WdfCmResourceListGetCount(Raw)!=1 ||
      WdfCmResourceListGetCount(Translated)!=1)
    return (NTSTATUS)T70_TRACE_RESULT(WakeResult(D,WakeDiagPrepareResult,STATUS_DEVICE_CONFIGURATION_ERROR));
  RawIrq=WdfCmResourceListGetDescriptor(Raw,0);
  Irq=WdfCmResourceListGetDescriptor(Translated,0);
  if (!IsLevelInterrupt(RawIrq) || !IsLevelInterrupt(Irq))
    return (NTSTATUS)T70_TRACE_RESULT(WakeResult(D,WakeDiagPrepareResult,STATUS_DEVICE_CONFIGURATION_ERROR));
  if (D->Interrupt || D->GpioTarget || D->KeyTarget)
    return (NTSTATUS)T70_TRACE_RESULT(WakeResult(D,WakeDiagPrepareResult,STATUS_INVALID_DEVICE_STATE));

  MALI_RESULT Rtc=MtkSpmRtcReadPmicEvents(&Events);
  ObserveWake(D,WakeDiagPrepareRtc,(ULONG)Rtc);
  /* PRM may open only after Windows has started the boot devices, so any
     other failure is left to the worker. MSDN reserves STATUS_NOT_SUPPORTED. */
  if (Rtc==MaliUnsupported)
    return (NTSTATUS)T70_TRACE_RESULT(WakeResult(D,WakeDiagPrepareResult,STATUS_DEVICE_FEATURE_NOT_SUPPORTED));
  Status=OpenProviders(D);
  if (!NT_SUCCESS(Status)) return (NTSTATUS)T70_TRACE_RESULT(WakeResult(D,WakeDiagPrepareResult,Status));

  /* The GPIO connection is translated by Windows. Its assigned vector is
     separate from the EINT controller's parent GSIV. */
  WDF_INTERRUPT_CONFIG_INIT(&Config,PmicWakeIsr,NULL);
  Config.PassiveHandling=TRUE;
  Config.CanWakeDevice=TRUE;
  /* On ARM64 KMDF defaults ReportInactiveOnPowerDown to WdfTrue, masking via
     CLIENT_MaskInterrupts instead of CLIENT_DisableInterrupt on S4 D3. Keep
     WdfFalse so GpioClx always revokes any held PMIC gate lease on S4 D3. */
  Config.ReportInactiveOnPowerDown=WdfFalse;
  Config.WaitLock=D->InterruptLock;
  Config.AutomaticSerialization=FALSE;
  Config.InterruptRaw=RawIrq;
  Config.InterruptTranslated=Irq;
  Config.EvtInterruptEnable=PmicWakeEnable;
  Config.EvtInterruptDisable=PmicWakeDisable;
  Status=WdfInterruptCreate(Device,&Config,WDF_NO_OBJECT_ATTRIBUTES,&D->Interrupt);
  if (!NT_SUCCESS(Status)) {
    CloseProviders(D);
    return (NTSTATUS)T70_TRACE_RESULT(WakeResult(D,WakeDiagPrepareResult,Status));
  }
  /* Existing firmware and packages still provide RTC/key wake. Discover
     BAT0 separately, including when Windows starts it later in boot. */
  Status=IoRegisterPlugPlayNotification(EventCategoryDeviceInterfaceChange,
      PNPNOTIFY_DEVICE_INTERFACE_INCLUDE_EXISTING_INTERFACES,
      (PVOID)&GUID_DEVINTERFACE_MTK_BATTERY_PMIC_TRIP,
      WdfDriverWdmGetDriverObject(WdfDeviceGetDriver(Device)),
      BatteryInterfaceChanged,D,&D->BatteryNotifications);
  ObserveWake(D,WakeDiagRegisterBattery,(ULONG)Status);
  return (NTSTATUS)T70_TRACE_RESULT(WakeResult(D,WakeDiagPrepareResult,STATUS_SUCCESS));
}

static MALI_RESULT ServicePowerKeys(void *Context)
{
  PMIC_WAKE_DEVICE *D=Context;
  NTSTATUS Status=D->Key.DrainCapturedPowerKey?
      D->Key.DrainCapturedPowerKey(D->Key.Header.Context):STATUS_DEVICE_REMOVED;
  ObserveWake(D,WakeDiagKeyDrain,(ULONG)Status);
  return FromNtStatus(Status);
}

static MALI_RESULT SetQuarantine(void *Context,uint8_t Hold)
{
  PMIC_WAKE_DEVICE *D=Context;
  NTSTATUS Status;
  if (!D->Gate.Acquire) return MaliOffline;
  if (Hold) {
    ULONGLONG Token=0;
    Status=D->Gate.Acquire(D->Gate.Header.Context,&Token);
    ObserveWake(D,WakeDiagGateAcquire,(ULONG)(NT_SUCCESS(Status)&&!Token?STATUS_DEVICE_PROTOCOL_ERROR:Status));
    if (NT_SUCCESS(Status)) {
      if (!Token) return MaliFault;
      D->GateToken=Token;
    }
  } else {
    Status=D->Gate.Release(D->Gate.Header.Context,D->GateToken);
    ObserveWake(D,WakeDiagGateRelease,(ULONG)Status);
    if (NT_SUCCESS(Status)) D->GateToken=0;
  }
  return FromNtStatus(Status);
}

/* WDF holds this same passive lock for the ISR and enable/disable callbacks.
   Returns whether the PMIC is quiet or its line is held. */
static BOOLEAN DispatchLocked(PMIC_WAKE_DEVICE *D,BOOLEAN ConfirmWakeAlarm)
{
  MTK_PMIC_WAKE_REPORT Report={0};
  const MTK_PMIC_WAKE_OPERATIONS Ops={
    .Context=D,
    .RouteToken=D->RouteToken,
    .ServicePowerKeys=ServicePowerKeys,
    .SetQuarantine=SetQuarantine,
  };
  /* Hold the physical line before reading the PMIC. When the summary is
     quiet, release also verifies that EINT137 itself has deasserted. */
  MALI_RESULT GateResult=D->GateToken?MaliOk:SetQuarantine(D,1);
  if (ConfirmWakeAlarm && GateResult==MaliOk) {
    /* Require a fresh, isolated RTC cause in the D0 resume snapshot.
       The ordinary dispatch below still drains peers and resamples the line. */
    MTK_RTC_PMIC_EVENTS Events;
    MALI_RESULT WakeRtc=MtkSpmRtcServicePmicAlarm(D->RouteToken,&Events);
    ObserveWake(D,WakeDiagWakeRtc,(ULONG)WakeRtc);
    if (WakeRtc==MaliOk &&
        Events.Flags==(MTK_RTC_EVENT_PENDING|MTK_RTC_EVENT_SERVICED) &&
        !Events.Summary && Events.Generation && !(Events.Generation&MTK_RTC_ROUTE_TOKEN) &&
        Events.Generation!=D->NotifiedAlarm) {
      D->WakeAlarm=D->PendingAlarm=Events.Generation;
    }
  }
  MALI_RESULT BatteryResult=MaliOk;
  if (D->BatteryWire) {
    MTK_PMIC_BATTERY_TRIP Trip;
    BatteryResult=MtkSpmBatteryTripService(&Trip);
    ObserveWake(D,WakeDiagBatteryService,(ULONG)BatteryResult);
    if (BatteryResult==MaliOk && Trip.Event.Generation &&
        (Trip.Event.Token!=D->PendingTrip.Event.Token ||
         Trip.Event.Generation!=D->PendingTrip.Event.Generation)) {
      D->PendingTrip=Trip;
      D->TripNotified=FALSE;
    }
  }
  MALI_RESULT DispatchResult=MtkSpmDispatchPmicWake(&Ops,D->GateToken!=0,&Report);
  ObserveWake(D,WakeDiagDispatch,(ULONG)DispatchResult);
  if (D->RouteToken) ObserveWake(D,WakeDiagWakeRtc,(ULONG)Report.RtcResult);
  ObserveWake(D,WakeDiagDispatchFlags,(ULONG)((Report.SummaryKnown?1U:0U)|(Report.Quarantined?2U:0U)));
  ObserveWake(D,WakeDiagDispatchSummary,Report.SummaryKnown?Report.RemainingSummary:0U);
  D->RetryDispatch=GateResult!=MaliOk || DispatchResult!=MaliOk || BatteryResult!=MaliOk;
  if (Report.AlarmGeneration && Report.AlarmGeneration!=D->NotifiedAlarm) {
    D->PendingAlarm=Report.AlarmGeneration;
    if (D->WakeMarkPending!=D->PendingAlarm) D->WakeMarkPending=0;
  }
  return DispatchResult==MaliOk || D->GateToken;
}

static void ScheduleLocked(PMIC_WAKE_DEVICE *D,unsigned Delay)
{
  if (D->WorkerEnabled)
    WdfTimerStart(D->RecoveryTimer,WDF_REL_TIMEOUT_IN_MS(Delay));
}

/* GPIO188 is a level line. GpioClx unmasks it when this passive ISR returns
   and delivers it again at once while it is raised, so every pass services
   the PMIC or holds the line at the GPIO gate. That includes both windows
   in which WDF has the line connected without D->Connected: before
   EvtInterruptEnable, and between EvtInterruptDisable and the disconnect.
   The PMIC is on the retained bus, so an interrupt can be drained while the
   worker quiesces. */
BOOLEAN PmicWakeIsr(WDFINTERRUPT Interrupt,ULONG Message)
{
  PMIC_WAKE_DEVICE *D=PmicWakeGetDevice(WdfInterruptGetDevice(Interrupt));
  BOOLEAN Claimed;
  if (Message) return FALSE;
  Claimed=DispatchLocked(D,FALSE);
  if (D->RetryDispatch || D->PendingAlarm || TripWaiting(D))
    ScheduleLocked(D,1);
  /* After EvtInterruptDisable, the disconnect revokes any lease taken here,
     which keeps the line masked until then. Forget the token so that no
     later release presents a revoked one. */
  if (!D->Online && !D->Connected) D->GateToken=0;
  return Claimed;
}

NTSTATUS PmicWakeEnable(WDFINTERRUPT Interrupt,WDFDEVICE Device)
{
  UNREFERENCED_PARAMETER(Interrupt);
  PmicWakeGetDevice(Device)->Connected=TRUE;
  return STATUS_SUCCESS;
}

NTSTATUS PmicWakeDisable(WDFINTERRUPT Interrupt,WDFDEVICE Device)
{
  PMIC_WAKE_DEVICE *D=PmicWakeGetDevice(Device);
  UNREFERENCED_PARAMETER(Interrupt);
  /* GpioClx revokes the gate lease when it disables the connection. An
     armed S0 interrupt stays connected and does not call this callback. */
  D->Connected=FALSE;
  D->GateToken=0;
  return STATUS_SUCCESS;
}

static NTSTATUS NotifyAlarm(WDFDEVICE Device,uint32_t Generation)
{
  ACPI_EVAL_INPUT_BUFFER_SIMPLE_INTEGER In={0};
  union {
    ACPI_EVAL_OUTPUT_BUFFER Output;
    UCHAR Bytes[sizeof(ACPI_EVAL_OUTPUT_BUFFER)+sizeof(ULONGLONG)];
  } Reply={0};
  PACPI_EVAL_OUTPUT_BUFFER Out=&Reply.Output;
  WDF_MEMORY_DESCRIPTOR Input,Output;
  WDF_REQUEST_SEND_OPTIONS Options;
  ULONG_PTR Returned=0;
  const ULONG Start=FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER,Argument[0].Data);
  ULONGLONG Result=0;
  NTSTATUS Status;

  In.Signature=ACPI_EVAL_INPUT_BUFFER_SIMPLE_INTEGER_SIGNATURE;
  RtlCopyMemory(In.MethodName,"PNTF",4);
  In.IntegerArgument=Generation;
  WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&Input,&In,sizeof(In));
  WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&Output,&Reply,sizeof(Reply));
  WDF_REQUEST_SEND_OPTIONS_INIT(&Options,WDF_REQUEST_SEND_OPTION_TIMEOUT);
  WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&Options,WDF_REL_TIMEOUT_IN_MS(200));
  Status=WdfIoTargetSendIoctlSynchronously(WdfDeviceGetIoTarget(Device),NULL,
      IOCTL_ACPI_EVAL_METHOD,&Input,&Output,&Options,&Returned);
  if (!NT_SUCCESS(Status)) return Status;
  if (Returned<sizeof(*Out) || Returned>sizeof(Reply) ||
      Out->Signature!=ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE || Out->Count!=1 ||
      Out->Length>Returned || Out->Length<Start ||
      Out->Argument[0].Type!=ACPI_METHOD_ARGUMENT_INTEGER ||
      (Out->Argument[0].DataLength!=sizeof(ULONG) && Out->Argument[0].DataLength!=sizeof(ULONGLONG)) ||
      Out->Argument[0].DataLength>Out->Length-Start)
    return STATUS_DEVICE_PROTOCOL_ERROR;

  for (unsigned Index=0;Index<Out->Argument[0].DataLength;Index++)
    Result|=(ULONGLONG)Out->Argument[0].Data[Index]<<(8*Index);
  return Result==0?STATUS_SUCCESS:STATUS_DEVICE_NOT_READY;
}

VOID PmicWakeRecover(WDFTIMER Timer)
{
  PMIC_WAKE_DEVICE *D=PmicWakeGetDevice((WDFDEVICE)WdfTimerGetParentObject(Timer));
  uint32_t Generation=0;
  MTK_PMIC_BATTERY_TRIP Trip={0};
  BOOLEAN AlreadyNotified=FALSE,NewRoute=FALSE;
  NTSTATUS Status,TripStatus=STATUS_SUCCESS;

  WdfWaitLockAcquire(D->InterruptLock,NULL);
  if (!D->WorkerEnabled || !D->Online) {
    WdfWaitLockRelease(D->InterruptLock);
    return;
  }
  if (!D->RouteToken) {
    MTK_RTC_PMIC_EVENTS Events;
    MALI_RESULT Route=MtkSpmRtcAcquireEventRoute(&Events);
    ObserveWake(D,WakeDiagRouteAcquire,(ULONG)Route);
    D->RetryDispatch=TRUE;
    /* A refused RTC route costs the alarm only. The line still serves the
       power key and the battery, as mt6358-irq.c does without its RTC child. */
    if (Route==MaliOk) {
      D->RouteToken=Events.Generation;
      NewRoute=TRUE;
    } else if (Route==MaliOffline || Route==MaliBusy || Route==MaliTimeout) {
      ScheduleLocked(D,D->RetryDelay);
      D->RetryDelay=min(D->RetryDelay*2U,PMIC_RETRY_MAX_MS);
      WdfWaitLockRelease(D->InterruptLock);
      PublishWake(D,TRUE);
      return;
    }
  }
  WdfWaitLockRelease(D->InterruptLock);
  /* The firmware numbers its alarms from 1 at each start, while PNTF drops a
     number that is not above the last one, also after S4. Zero starts it over;
     older tables refuse it. */
  if (NewRoute) (void)NotifyAlarm(D->Device,0);
  ProbeBattery(D);
  WdfWaitLockAcquire(D->InterruptLock,NULL);
  if (!D->WorkerEnabled || !D->Online) {
    WdfWaitLockRelease(D->InterruptLock);
    return;
  }
  if (D->RetryDispatch) DispatchLocked(D,FALSE);
  if (D->PendingAlarm && D->PendingAlarm!=D->WakeAlarm && !D->Notifying) {
    Generation=D->PendingAlarm;
    if (D->WakeMarkPending==Generation) {
      MALI_RESULT Mark=MtkSpmRtcMarkAlarmWake(Generation);
      ObserveWake(D,WakeDiagAlarmMark,(ULONG)Mark);
      if (Mark==MaliBusy || Mark==MaliTimeout) Generation=0;
      else D->WakeMarkPending=0;
    }
    if (Generation) D->Notifying=TRUE;
  }
  if (TripWaiting(D) && !D->TripNotifying) {
    D->TripNotifying=TRUE;
    Trip=D->PendingTrip;
    AlreadyNotified=D->TripNotified;
  }
  WdfWaitLockRelease(D->InterruptLock);

  /* AML evaluation is deferred and never holds the passive interrupt lock.
     The firmware retains the status until an explicit clear/reprogram. */
  Status=Generation?NotifyAlarm(D->Device,Generation):STATUS_SUCCESS;
  if (Generation) ObserveWake(D,WakeDiagAlarmNotify,(ULONG)Status);
  if (Trip.Event.Generation && !AlreadyNotified) {
    WdfWaitLockAcquire(D->ProviderLock,NULL);
    TripStatus=D->Battery.NotifyTrip?
        D->Battery.NotifyTrip(D->Battery.Header.Context,Trip.Event.Causes):STATUS_DEVICE_REMOVED;
    WdfWaitLockRelease(D->ProviderLock);
    ObserveWake(D,WakeDiagBatteryNotify,(ULONG)TripStatus);
  }

  WdfWaitLockAcquire(D->InterruptLock,NULL);
  if (Generation) {
    D->Notifying=FALSE;
    if (NT_SUCCESS(Status)) {
      D->NotifiedAlarm=Generation;
      if (D->PendingAlarm==Generation) D->PendingAlarm=0;
    }
  }
  if (Trip.Event.Generation) {
    D->TripNotifying=FALSE;
    if (Trip.Event.Token==D->PendingTrip.Event.Token &&
        Trip.Event.Generation==D->PendingTrip.Event.Generation && NT_SUCCESS(TripStatus)) {
      D->TripNotified=TRUE;
      MALI_RESULT Ack=MtkSpmBatteryTripAcknowledge(Trip.Event.Token,Trip.Event.Generation);
      ObserveWake(D,WakeDiagBatteryAck,(ULONG)Ack);
      if (Ack==MaliOk || Ack==MaliInvalid) {
        D->PendingTrip=(MTK_PMIC_BATTERY_TRIP){0};
        D->TripNotified=FALSE;
        /* An acknowledgement can expose a second, already drained trip. */
        D->RetryDispatch=TRUE;
      }
    }
  }
  if (D->RetryDispatch || (D->PendingAlarm && D->PendingAlarm!=D->WakeAlarm) || D->BatteryProbePending ||
      TripWaiting(D)) {
    ScheduleLocked(D,D->RetryDelay);
    D->RetryDelay=min(D->RetryDelay*2U,PMIC_RETRY_MAX_MS);
  } else {
    D->RetryDelay=PMIC_RETRY_MIN_MS;
  }
  WdfWaitLockRelease(D->InterruptLock);
  PublishWake(D,TRUE);
}

NTSTATUS PmicWakeD0Entry(WDFDEVICE Device,WDF_POWER_DEVICE_STATE Previous)
{
    T70_TRACE_POWER(Previous);
  PMIC_WAKE_DEVICE *D=PmicWakeGetDevice(Device);

  InterlockedExchange(&D->DiagTimerWrites,0);
  WdfWaitLockAcquire(D->InterruptLock,NULL);
  BOOLEAN ArmedResume=D->AlarmWakeArmed && !D->Online && D->Connected &&
                       Previous==WdfPowerDeviceD3;
  D->AlarmWakeArmed=FALSE;
  D->WakeAlarm=0;
  if (!D->Connected) {
    /* Not a return from S0 idle, but the first start or the end of a system
       sleep (KMDF powerpolicystatemachine.cpp, SystemWakeDeviceWakeDisabled).
       The firmware of an S4 or Fast Startup resume holds no route and numbers
       its events from 1 again; one that kept running hands out the same route
       and its retained event once more. */
    D->RouteToken=D->PendingAlarm=D->NotifiedAlarm=D->WakeMarkPending=0;
    D->PendingTrip=(MTK_PMIC_BATTERY_TRIP){0};
    D->TripNotified=FALSE;
  }
  D->Online=TRUE;
  D->RetryDelay=PMIC_RETRY_MIN_MS;
  D->RetryDispatch=TRUE;
  if (ArmedResume) {
    MTK_RTC_PMIC_EVENTS Events;
    /* The wake callback and ISR can arrive in either order after D0Entry.
       Capture the cause here, then await the framework's wake indication. */
    MALI_RESULT Rtc=MtkSpmRtcReadPmicEvents(&Events);
    ObserveWake(D,WakeDiagWakeRtc,(ULONG)Rtc);
    if (Rtc==MaliOk && Events.Summary==PMIC_SCK_PENDING &&
        Events.Flags==MTK_RTC_EVENT_PENDING && !Events.Generation)
      DispatchLocked(D,TRUE);
  }
  WdfWaitLockRelease(D->InterruptLock);
  ObserveWake(D,WakeDiagD0Entry,(ULONG)Previous);
  PublishWake(D,FALSE);
  return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

NTSTATUS PmicWakeD0Ready(WDFDEVICE Device,WDF_POWER_DEVICE_STATE Previous)
{
    T70_TRACE_POWER(Previous);
  PMIC_WAKE_DEVICE *D=PmicWakeGetDevice(Device);
  UNREFERENCED_PARAMETER(Previous);
  WdfWaitLockAcquire(D->InterruptLock,NULL);
  D->WorkerEnabled=TRUE;
  if (!D->Battery.NotifyTrip) D->BatteryProbePending=TRUE;
  ScheduleLocked(D,1);
  WdfWaitLockRelease(D->InterruptLock);
  return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

static void QuiesceWorker(PMIC_WAKE_DEVICE *D,BOOLEAN RetainS0Arm)
{
  WdfWaitLockAcquire(D->InterruptLock,NULL);
  D->WorkerEnabled=D->Online=FALSE;
  if (!RetainS0Arm) D->AlarmWakeArmed=FALSE;
  D->WakeAlarm=0;
  WdfWaitLockRelease(D->InterruptLock);
  WdfTimerStop(D->RecoveryTimer,TRUE);
}

NTSTATUS PmicWakeD0Quiesce(WDFDEVICE Device,WDF_POWER_DEVICE_STATE Target)
{
    T70_TRACE_POWER(Target);
  PMIC_WAKE_DEVICE *D=PmicWakeGetDevice(Device);
  QuiesceWorker(D,Target==WdfPowerDeviceD3);
  ObserveWake(D,WakeDiagQuiesce,(ULONG)Target);
  PublishWake(D,FALSE);
  return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

NTSTATUS PmicWakeArm(WDFDEVICE Device)
{
    T70_TRACE_ENTRY();
  PMIC_WAKE_DEVICE *D=PmicWakeGetDevice(Device);
  NTSTATUS Status;
  WdfWaitLockAcquire(D->InterruptLock,NULL);
  Status=D->Online && D->Connected && !D->GateToken && !D->RetryDispatch && !TripWaiting(D)
      ?STATUS_SUCCESS:STATUS_DEVICE_BUSY;
  D->AlarmWakeArmed=FALSE;
  if (NT_SUCCESS(Status) && D->RouteToken && !D->PendingAlarm && !D->Notifying) {
    MTK_RTC_PMIC_EVENTS Events;
    /* Establish a quiet baseline for attribution. Failure only disables
       marking for this idle transition. */
    D->AlarmWakeArmed=MtkSpmRtcReadPmicEvents(&Events)==MaliOk &&
        !Events.Summary && !Events.Flags && !Events.Generation;
  }
  WdfWaitLockRelease(D->InterruptLock);
  return (NTSTATUS)T70_TRACE_RESULT(WakeResult(D,WakeDiagArm,Status));
}

static void CompleteS0Wake(WDFDEVICE Device,BOOLEAN Triggered)
{
  PMIC_WAKE_DEVICE *D=PmicWakeGetDevice(Device);
  WdfWaitLockAcquire(D->InterruptLock,NULL);
  if (Triggered && D->Online && D->WakeAlarm && D->WakeAlarm==D->PendingAlarm)
    D->WakeMarkPending=D->WakeAlarm;
  D->AlarmWakeArmed=FALSE;
  if (D->WakeAlarm) {
    D->WakeAlarm=0;
    if (D->PendingAlarm) ScheduleLocked(D,1);
  }
  WdfWaitLockRelease(D->InterruptLock);
}

VOID PmicWakeS0Triggered(WDFDEVICE Device)
{
  CompleteS0Wake(Device,TRUE);
}

VOID PmicWakeDisarm(WDFDEVICE Device)
{
  /* WDF disarms even if the wake indication was lost. Deliver the normal
     notification in that case with no command to mark the generation. */
  CompleteS0Wake(Device,FALSE);
}

NTSTATUS PmicWakeRelease(WDFDEVICE Device,WDFCMRESLIST Translated)
{
    T70_TRACE_ENTRY();
  PMIC_WAKE_DEVICE *D=PmicWakeGetDevice(Device);
  NTSTATUS Status=STATUS_SUCCESS;
  UNREFERENCED_PARAMETER(Translated);
  QuiesceWorker(D,FALSE);
  if (D->BatteryNotifications) {
    NTSTATUS Unregister=IoUnregisterPlugPlayNotificationEx(D->BatteryNotifications);
    ObserveWake(D,WakeDiagUnregisterBattery,(ULONG)Unregister);
    D->BatteryNotifications=NULL;
  }
  WdfWaitLockAcquire(D->ProviderLock,NULL);
  if (D->Battery.SetReady) Status=D->Battery.SetReady(D->Battery.Header.Context,FALSE);
  WdfWaitLockRelease(D->ProviderLock);
  ObserveWake(D,WakeDiagCloseBattery,(ULONG)Status);
  CloseProvider(D,&D->BatteryTarget,&D->Battery.Header,sizeof(D->Battery));
  if (D->RouteToken) {
    /* An unreleased lease stays with the firmware, which hands the same one
       to the next acquire. */
    MTK_RTC_PMIC_EVENTS Events;
    ObserveWake(D,WakeDiagRouteRelease,(ULONG)MtkSpmRtcReleaseEventRoute(D->RouteToken,&Events));
    D->RouteToken=0;
  }
  D->BatteryWire=D->BatteryProbePending=FALSE;
  D->Connected=FALSE;
  D->GateToken=0;
  D->Interrupt=NULL; /* WDF deletes the interrupt created in PrepareHardware. */
  CloseProviders(D);
  return (NTSTATUS)T70_TRACE_RESULT(WakeResult(D,WakeDiagReleaseResult,Status));
}

NTSTATUS PmicWakeAdd(WDFDRIVER Driver,PWDFDEVICE_INIT Init)
{
    T70_TRACE_ENTRY();
  WDF_PNPPOWER_EVENT_CALLBACKS Pnp;
  WDF_POWER_POLICY_EVENT_CALLBACKS Policy;
  WDF_DEVICE_POWER_POLICY_IDLE_SETTINGS Idle;
  WDF_OBJECT_ATTRIBUTES Attr;
  WDF_TIMER_CONFIG Timer;
  WDFDEVICE Device;
  PMIC_WAKE_DEVICE *D;
  NTSTATUS Status;
  UNREFERENCED_PARAMETER(Driver);

  WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&Pnp);
  Pnp.EvtDeviceSelfManagedIoInit = PmicClientIoInit;
  Pnp.EvtDeviceSelfManagedIoCleanup = PmicClientIoCleanup;
  Pnp.EvtDevicePrepareHardware=PmicWakePrepare;
  Pnp.EvtDeviceReleaseHardware=PmicWakeRelease;
  Pnp.EvtDeviceD0Entry=PmicWakeD0Entry;
  Pnp.EvtDeviceD0EntryPostInterruptsEnabled=PmicWakeD0Ready;
  Pnp.EvtDeviceD0ExitPreInterruptsDisabled=PmicWakeD0Quiesce;
  WdfDeviceInitSetPnpPowerEventCallbacks(Init,&Pnp);

  WDF_POWER_POLICY_EVENT_CALLBACKS_INIT(&Policy);
  Policy.EvtDeviceArmWakeFromS0=PmicWakeArm;
  Policy.EvtDeviceWakeFromS0Triggered=PmicWakeS0Triggered;
  Policy.EvtDeviceDisarmWakeFromS0=PmicWakeDisarm;
  WdfDeviceInitSetPowerPolicyEventCallbacks(Init,&Policy);
  WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attr,PMIC_WAKE_DEVICE);
  Status=WdfDeviceCreate(&Init,&Attr,&Device);
  if (!NT_SUCCESS(Status)) return (NTSTATUS)T70_TRACE_RESULT(Status);
  D=PmicWakeGetDevice(Device);
  D->Device=Device;

  WDF_OBJECT_ATTRIBUTES_INIT(&Attr);
  Attr.ParentObject=Device;
  Status=WdfWaitLockCreate(&Attr,&D->InterruptLock);
  if (!NT_SUCCESS(Status)) return (NTSTATUS)T70_TRACE_RESULT(Status);
  Status=WdfWaitLockCreate(&Attr,&D->ProviderLock);
  if (!NT_SUCCESS(Status)) return (NTSTATUS)T70_TRACE_RESULT(Status);

  WDF_TIMER_CONFIG_INIT(&Timer,PmicWakeRecover);
  Timer.AutomaticSerialization=FALSE;
  WDF_OBJECT_ATTRIBUTES_INIT(&Attr);
  Attr.ParentObject=Device;
  Attr.ExecutionLevel=WdfExecutionLevelPassive;
  Status=WdfTimerCreate(&Timer,&Attr,&D->RecoveryTimer);
  if (!NT_SUCCESS(Status)) return (NTSTATUS)T70_TRACE_RESULT(Status);

  WDF_DEVICE_POWER_POLICY_IDLE_SETTINGS_INIT(&Idle,IdleCanWakeFromS0);
  Idle.DxState=PowerDeviceD3;
  Idle.ExcludeD3Cold=WdfTrue;
  return (NTSTATUS)T70_TRACE_RESULT(WdfDeviceAssignS0IdleSettings(Device,&Idle));
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject,PUNICODE_STRING RegistryPath)
{
    T70_TRACE_ENTRY();
  WDF_DRIVER_CONFIG Config;
  WDF_DRIVER_CONFIG_INIT(&Config,PmicWakeAdd);
  return (NTSTATUS)T70_TRACE_RESULT(WdfDriverCreate(DriverObject,RegistryPath,WDF_NO_OBJECT_ATTRIBUTES,&Config,WDF_NO_HANDLE));
}

#undef T70_TRACE_FAILURES_ONLY
#undef T70_TRACE_DRIVER
