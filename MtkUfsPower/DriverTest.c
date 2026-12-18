/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <ntddk.h>
#include <ntddscsi.h>
#include <prminterface.h>
#include <Library/MtkUfsPower.h>

#define TRACE_MINI_PREPARE 1001U
#define TRACE_MINI_STOP 1002U
#define TRACE_MINI_RESTART 1003U
#define TRACE_PRM_PREPARE 2001U
#define TRACE_PRM_RELEASE 2002U
#define TRACE_PRM_RESTORE 2003U
#define TRACE_LOWER_POWER 3001U

__declspec(dllexport) volatile ULONG MtkUfsPowerAssertionCount;

static PIO_STACK_LOCATION TestGetStack(PIRP Irp);
static NTSTATUS TestIoCreateDevice(PDRIVER_OBJECT,ULONG,PUNICODE_STRING,DEVICE_TYPE,ULONG,BOOLEAN,PDEVICE_OBJECT *);
static NTSTATUS TestIoAttachDeviceToDeviceStackSafe(PDEVICE_OBJECT,PDEVICE_OBJECT,PDEVICE_OBJECT *);
static NTSTATUS TestIoGetDeviceProperty(PDEVICE_OBJECT,DEVICE_REGISTRY_PROPERTY,ULONG,PVOID,PULONG);
static VOID TestIoDeleteDevice(PDEVICE_OBJECT);
static VOID TestIoDetachDevice(PDEVICE_OBJECT);
static NTSTATUS TestIoAcquireRemoveLock(PIO_REMOVE_LOCK,PVOID);
static VOID TestIoInitializeRemoveLock(PIO_REMOVE_LOCK,ULONG,ULONG,ULONG);
static VOID TestIoReleaseRemoveLock(PIO_REMOVE_LOCK,PVOID);
static VOID TestIoReleaseRemoveLockAndWait(PIO_REMOVE_LOCK,PVOID);
static PVOID TestExAllocatePool2(POOL_FLAGS,SIZE_T,ULONG);
static VOID TestExFreePoolWithTag(PVOID,ULONG);
static PIO_WORKITEM TestIoAllocateWorkItem(PDEVICE_OBJECT);
static VOID TestIoFreeWorkItem(PIO_WORKITEM);
static VOID TestIoQueueWorkItem(PIO_WORKITEM,PIO_WORKITEM_ROUTINE,WORK_QUEUE_TYPE,PVOID);
static PIRP TestIoAllocateIrp(CCHAR,BOOLEAN);
static VOID TestIoFreeIrp(PIRP);
static VOID TestIoSkipCurrentIrpStackLocation(PIRP);
static NTSTATUS TestIoCallDriver(PDEVICE_OBJECT,PIRP);
static BOOLEAN TestIoCancelIrp(PIRP);
static NTSTATUS TestPoCallDriver(PDEVICE_OBJECT,PIRP);
static VOID TestIoCopyCurrentIrpStackLocationToNext(PIRP);
static VOID TestIoSetCompletionRoutine(PIRP,PIO_COMPLETION_ROUTINE,PVOID,BOOLEAN,BOOLEAN,BOOLEAN);
static NTSTATUS TestIoSetCompletionRoutineEx(PDEVICE_OBJECT,PIRP,PIO_COMPLETION_ROUTINE,PVOID,BOOLEAN,BOOLEAN,BOOLEAN);
static VOID TestObReference(PVOID);
static VOID TestObDereference(PVOID);
static VOID TestKeInitializeSpinLock(PKSPIN_LOCK);
static VOID TestKeAcquireSpinLock(PKSPIN_LOCK,PKIRQL);
static VOID TestKeReleaseSpinLock(PKSPIN_LOCK,KIRQL);
static VOID TestKeClearEvent(PKEVENT);
static LONG TestKeReadStateEvent(PKEVENT);
static ULONG TestKeGetCurrentIrql(VOID);
static VOID TestKeInitializeEvent(PKEVENT,EVENT_TYPE,BOOLEAN);
static VOID TestKeInitializeMutex(PRKMUTEX,ULONG);
static LONG TestKeReleaseMutex(PRKMUTEX,BOOLEAN);
static LONG TestKeSetEvent(PRKEVENT,KPRIORITY,BOOLEAN);
static NTSTATUS TestKeWaitForSingleObject(PVOID,KWAIT_REASON,KPROCESSOR_MODE,BOOLEAN,PLARGE_INTEGER);
static NTSTATUS TestKeWaitForMultipleObjects(ULONG,PVOID *,WAIT_TYPE,KWAIT_REASON,
                                              KPROCESSOR_MODE,BOOLEAN,PLARGE_INTEGER,PKWAIT_BLOCK);
static NTSTATUS TestKeDelayExecutionThread(KPROCESSOR_MODE,BOOLEAN,PLARGE_INTEGER);
static PEX_TIMER TestExAllocateTimer(PEXT_CALLBACK,PVOID,ULONG);
static BOOLEAN TestExSetTimer(PEX_TIMER,LONGLONG,LONGLONG,PEXT_SET_PARAMETERS);
static BOOLEAN TestExDeleteTimer(PEX_TIMER,BOOLEAN,BOOLEAN,PEXT_DELETE_PARAMETERS);
static ULONGLONG TestKeQueryInterruptTime(VOID);
static ULONGLONG TestKeQueryInterruptTimePrecise(PULONG64);
static VOID TestIoCompleteRequest(PIRP,CCHAR);
static VOID TestIoMarkIrpPending(PIRP);
static POWER_STATE TestPoSetPowerState(PDEVICE_OBJECT,POWER_STATE_TYPE,POWER_STATE);
static NTSTATUS TestExGetPrmInterface(ULONG,PPRM_INTERFACE);
static NTSTATUS TestPrmTryUpdate(VOID);
static VOID CompleteMiniportIrp(VOID);
static BOOLEAN TestRtlEqualUnicodeString(PCUNICODE_STRING,PCUNICODE_STRING,BOOLEAN);

#undef IoCreateDevice
#undef IoAttachDeviceToDeviceStackSafe
#undef IoGetDeviceProperty
#undef IoDeleteDevice
#undef IoDetachDevice
#undef IoAcquireRemoveLock
#undef IoInitializeRemoveLock
#undef IoReleaseRemoveLock
#undef IoReleaseRemoveLockAndWait
#undef ExAllocatePool2
#undef ExFreePoolWithTag
#undef IoAllocateWorkItem
#undef IoFreeWorkItem
#undef IoQueueWorkItem
#undef IoAllocateIrp
#undef IoFreeIrp
#undef IoSkipCurrentIrpStackLocation
#undef IoCallDriver
#undef IoCancelIrp
#undef PoCallDriver
#undef IoCopyCurrentIrpStackLocationToNext
#undef IoSetCompletionRoutine
#undef IoSetCompletionRoutineEx
#undef ObReferenceObject
#undef ObDereferenceObject
#undef KeInitializeSpinLock
#undef KeAcquireSpinLock
#undef KeReleaseSpinLock
#undef KeClearEvent
#undef KeReadStateEvent
#undef IoGetCurrentIrpStackLocation
#undef KeGetCurrentIrql
#undef KeInitializeEvent
#undef KeInitializeMutex
#undef KeReleaseMutex
#undef KeSetEvent
#undef KeWaitForSingleObject
#undef KeWaitForMultipleObjects
#undef KeDelayExecutionThread
#undef KeQueryInterruptTime
#undef IoCompleteRequest
#undef IoMarkIrpPending
#undef PoSetPowerState
#undef ExGetPrmInterface
#undef RtlEqualUnicodeString

#define IoCreateDevice TestIoCreateDevice
#define IoAttachDeviceToDeviceStackSafe TestIoAttachDeviceToDeviceStackSafe
#define IoGetDeviceProperty TestIoGetDeviceProperty
#define IoDeleteDevice TestIoDeleteDevice
#define IoDetachDevice TestIoDetachDevice
#define IoAcquireRemoveLock TestIoAcquireRemoveLock
#define IoInitializeRemoveLock TestIoInitializeRemoveLock
#define IoReleaseRemoveLock TestIoReleaseRemoveLock
#define IoReleaseRemoveLockAndWait TestIoReleaseRemoveLockAndWait
#define ExAllocatePool2 TestExAllocatePool2
#define ExFreePoolWithTag TestExFreePoolWithTag
#define IoAllocateWorkItem TestIoAllocateWorkItem
#define IoFreeWorkItem TestIoFreeWorkItem
#define IoQueueWorkItem TestIoQueueWorkItem
#define IoAllocateIrp TestIoAllocateIrp
#define IoFreeIrp TestIoFreeIrp
#define IoSkipCurrentIrpStackLocation TestIoSkipCurrentIrpStackLocation
#define IoCallDriver TestIoCallDriver
#define IoCancelIrp TestIoCancelIrp
#define PoCallDriver TestPoCallDriver
#define IoCopyCurrentIrpStackLocationToNext TestIoCopyCurrentIrpStackLocationToNext
#define IoSetCompletionRoutine TestIoSetCompletionRoutine
#define IoSetCompletionRoutineEx TestIoSetCompletionRoutineEx
#define ObReferenceObject TestObReference
#define ObDereferenceObject TestObDereference
#define KeInitializeSpinLock TestKeInitializeSpinLock
#define KeAcquireSpinLock TestKeAcquireSpinLock
#define KeReleaseSpinLock TestKeReleaseSpinLock
#define KeClearEvent TestKeClearEvent
#define KeReadStateEvent TestKeReadStateEvent
#define IoGetCurrentIrpStackLocation TestGetStack
#define KeGetCurrentIrql TestKeGetCurrentIrql
#define KeInitializeEvent TestKeInitializeEvent
#define KeInitializeMutex TestKeInitializeMutex
#define KeReleaseMutex TestKeReleaseMutex
#define KeSetEvent TestKeSetEvent
#define KeWaitForSingleObject TestKeWaitForSingleObject
#define KeWaitForMultipleObjects TestKeWaitForMultipleObjects
#define KeDelayExecutionThread TestKeDelayExecutionThread
#undef ExAllocateTimer
#undef ExSetTimer
#undef ExDeleteTimer
#define ExAllocateTimer TestExAllocateTimer
#define ExSetTimer TestExSetTimer
#define ExDeleteTimer TestExDeleteTimer
#define KeQueryInterruptTime TestKeQueryInterruptTime
#undef KeQueryInterruptTimePrecise
#define KeQueryInterruptTimePrecise TestKeQueryInterruptTimePrecise
#define IoCompleteRequest TestIoCompleteRequest
#define IoMarkIrpPending TestIoMarkIrpPending
#define PoSetPowerState TestPoSetPowerState
#define ExGetPrmInterface TestExGetPrmInterface
#define RtlEqualUnicodeString TestRtlEqualUnicodeString

static PVOID TestAllocateError(PVOID,UCHAR);
static VOID TestWriteError(PVOID);
#undef IoAllocateErrorLogEntry
#undef IoWriteErrorLogEntry
#define IoAllocateErrorLogEntry TestAllocateError
#define IoWriteErrorLogEntry TestWriteError

static ULONG MockLifecycleDebug(ULONG Component,ULONG Level,PCSTR Format,...) {
    (void)Component; (void)Level; (void)Format;
    return 0;
}
#define DbgPrintEx MockLifecycleDebug
#include "Driver.c"
#undef DbgPrintEx
#include "PrmClient.c"

static ULONG FailureLine,Checks,MiniCallCount,MiniPrepareCount,MiniStopCount,MiniRestartCount,MiniNopCount,MiniLiveResumeCount;
static ULONG PrmCallCount,PrmPrepareCount,PrmReleaseCount,PrmRestoreCount;
static ULONG PrmGetCount,PrmLockCount,PrmQueryHandlerCount,PrmUnlockCount,PrmUpdateCount;
static LONG PrmModuleLockDepth;
static ULONG WorkQueued,WorkFreed,CompleteCount,RemoveAcquires,RemoveReleases;
static ULONG LowerSetPowerCalls,PowerPublishCalls;
static DEVICE_POWER_STATE PublishedPower,PowerAtLowerCall;
static ULONG TraceCount,Trace[512],MalformedMiniResponse;
#define TRACE_PUSH(Event) do { if(TraceCount<RTL_NUMBER_OF(Trace)) Trace[TraceCount++]=(Event); } while(0)
static LONG CurrentIrql=PASSIVE_LEVEL;
static ULONGLONG FakeTime=1;
static UCHAR TimerToken;
static PEXT_CALLBACK TimerCallback;
static PVOID TimerContext;
static ULONG TimersAllocated,TimersDeleted,TimerSets,Delays;
static BOOLEAN TimerAllocFail;
static NTSTATUS LowerPowerStatus=STATUS_SUCCESS,LowerPowerReturnStatus=STATUS_SUCCESS;
static NTSTATUS PrmApiFailure=STATUS_SUCCESS,PrmLockFailure=STATUS_SUCCESS;
static NTSTATUS PrmQueryFailure=STATUS_SUCCESS,PrmInvokeFailure=STATUS_SUCCESS,PrmUnlockFailure=STATUS_SUCCESS;
static BOOLEAN PrmUnlockDropped;
static NTSTATUS IoctlReturnStatus=STATUS_SUCCESS,IoctlCompletionStatus=STATUS_SUCCESS;
static ULONG PrmFailureOperation=MAXULONG,MiniFailureOperation=MAXULONG;
static BOOLEAN PrmFound=TRUE,PrmEfiFailure,PrmMissingInvoke,PrmReenter,WorkPending,Deleted,Detached;
static NTSTATUS PrmReenterStatus=STATUS_SUCCESS;
static BOOLEAN MiniPending,MiniOperationAccepted,MiniPendingLiveResume,MiniHceLive,PrmPending,MiniTimeoutStop;
static ULONG PrmState=MtkUfsPowerActive,PrmPendingOperation;
static ULONGLONG PrmGeneration=1;
/* Busy replies before the handler runs: firmware power lock or broker job. */
static ULONG PrmBusyReplies; static BOOLEAN PrmBusyForever;
/* PRM answers that did not run, PrmRefuseStatus (the PRM interface closed,
   or another caller in the module), before a call reaches the model
   (MAXULONG: always); refused calls are not counted, run or traced. */
static ULONG PrmRefuseGet,PrmRefuseLock,PrmRefuseQuery,PrmRefuseInvoke,PrmRefuseUnlock,PrmRefusals;
static NTSTATUS PrmRefuseStatus=STATUS_PRM_INTERFACE_INACCESSIBLE;
static LONGLONG LastDelay;
static ULONG MiniState=MtkUfsMiniPowerActive,MiniFlags;
static ULONGLONG MiniGeneration=1;
static USHORT MiniPendingOperation;
static UCHAR HardwareIdValid=TRUE;
static PIO_WORKITEM_ROUTINE QueuedWorkRoutine;
static PVOID QueuedWorkContext;
static PDEVICE_OBJECT QueuedWorkDevice;
static PIO_COMPLETION_ROUTINE SavedCompletion;
static PVOID SavedCompletionContext;
static BOOLEAN IoctlOwned,IoctlDone,IoctlTimeout,IoctlCompletionDelayed,RemoveForwarded,RemovePending;
static NTSTATUS UsageCompletionStatus,UsageReturnStatus;
static BOOLEAN UsageModifyLowerFlags,UsageSawLastRemovalPageable;
static ULONG UsageForwardCount;
static ULONG IoctlFrees,IoctlCancels,FilterReferences,LowerReferences;
static BOOLEAN IoctlDispatched,MiniportLockHeld;
static BOOLEAN RemoveWhileWaiting,CompleteOnCancel,SlowMiniport;
static NTSTATUS IoctlRegistrationStatus;
static PIRP WaitWakeIrp;
static PIO_COMPLETION_ROUTINE WaitWakeCompletion;
static PVOID WaitWakeContext;
static PIRP WorkerIrp;
static BOOLEAN WorkerCompleted;
static ULONG MalformedMiniInformation;
static ULONG MockPoolState;
static BOOLEAN PoolAllocationFails,WorkItemAllocationFails;
static __declspec(align(16)) UCHAR MockPool[256];
static __declspec(align(16)) UCHAR DeviceExtensionBuffer[512];
static DEVICE_OBJECT FilterDevice,PhysicalDevice,LowerDevice;
static DRIVER_OBJECT DriverObject;
static DRIVER_EXTENSION DriverExtension;
static __declspec(align(16)) UCHAR DummyWorkItemBuffer[128];
static IRP IoctlIrp;
static IO_STACK_LOCATION IoctlStack;

#define CHECK(Expression) do { MtkUfsPowerAssertionCount++; Checks++; if(!(Expression) && !FailureLine) FailureLine=__LINE__; } while(0)

static ULONG ErrorAttempts,ErrorWrites;
static BOOLEAN ErrorAllocFail;
__declspec(align(8)) static UCHAR ErrorBuffer[UFS_DIAG_ENTRY_SIZE];
static UFS_DIAG_RECORD LastError;
static PVOID TestAllocateError(PVOID Object,UCHAR Size) {
  CHECK(Object==&FilterDevice && Size==sizeof(ErrorBuffer) && !MiniportLockHeld && !PrmModuleLockDepth);
  ++ErrorAttempts;
  return ErrorAllocFail?NULL:ErrorBuffer;
}
static VOID TestWriteError(PVOID Entry) {
  PIO_ERROR_LOG_PACKET Packet=Entry;
  CHECK(Entry==ErrorBuffer && !MiniportLockHeld && !PrmModuleLockDepth &&
        Packet->ErrorCode==UFS_DIAG_EVENT && Packet->DumpDataSize==sizeof(LastError));
  RtlCopyMemory(&LastError,Packet->DumpData,sizeof(LastError));
  CHECK(LastError.Magic==UFS_DIAG_MAGIC && LastError.Version==1 &&
        LastError.Sequence==Packet->SequenceNumber && LastError.Status==(ULONG)Packet->FinalStatus);
  ++ErrorWrites;
}
static VOID ResetModel(VOID) {
  /* Test-only isolation; production has no PRM session reset or unlock path. */
  RtlZeroMemory(&mInterface,sizeof(mInterface));
  mClientState=MtkUfsPrmClientUninitialized;
  mLockState=MtkUfsPrmLockNone;
  PrmUnlockDropped=FALSE;
  InterlockedExchange(&mClientBusy,0);
  RtlZeroMemory(&FilterDevice,sizeof(FilterDevice));
  RtlZeroMemory(&PhysicalDevice,sizeof(PhysicalDevice));
  RtlZeroMemory(&LowerDevice,sizeof(LowerDevice));
  RtlZeroMemory(&DriverObject,sizeof(DriverObject));
  RtlZeroMemory(&DriverExtension,sizeof(DriverExtension));
  RtlZeroMemory(DeviceExtensionBuffer,sizeof(DeviceExtensionBuffer));
  RtlZeroMemory(DummyWorkItemBuffer,sizeof(DummyWorkItemBuffer));
  RtlZeroMemory(&IoctlIrp,sizeof(IoctlIrp));
  RtlZeroMemory(&IoctlStack,sizeof(IoctlStack));
  DriverObject.DriverExtension=&DriverExtension;
  PhysicalDevice.DeviceType=FILE_DEVICE_DISK;
  LowerDevice.DeviceType=FILE_DEVICE_DISK;
  LowerDevice.StackSize=1;
  ErrorAttempts=ErrorWrites=0; ErrorAllocFail=FALSE;
  CurrentIrql=PASSIVE_LEVEL; FakeTime=1; LowerPowerStatus=LowerPowerReturnStatus=STATUS_SUCCESS;
  PrmApiFailure=STATUS_SUCCESS; PrmFailureOperation=MAXULONG; MiniFailureOperation=MAXULONG;
  PrmLockFailure=PrmQueryFailure=PrmInvokeFailure=PrmUnlockFailure=STATUS_SUCCESS;
  IoctlReturnStatus=IoctlCompletionStatus=STATUS_SUCCESS; MiniTimeoutStop=FALSE;
  UsageCompletionStatus=UsageReturnStatus=STATUS_SUCCESS;UsageModifyLowerFlags=FALSE;
  UsageSawLastRemovalPageable=FALSE;UsageForwardCount=0;
  PrmFound=TRUE; PrmEfiFailure=FALSE; PrmMissingInvoke=FALSE; PrmReenter=FALSE;
  PrmReenterStatus=STATUS_SUCCESS; WorkPending=FALSE; Deleted=FALSE; Detached=FALSE;
  MiniPending=FALSE; MiniOperationAccepted=FALSE; MiniPendingLiveResume=FALSE; MiniHceLive=TRUE;
  MiniPendingOperation=0; PrmPending=FALSE; PrmPendingOperation=MAXULONG;
  PrmState=MtkUfsPowerActive; PrmGeneration=1; PrmBusyReplies=0; PrmBusyForever=FALSE;
  PrmRefuseGet=PrmRefuseLock=PrmRefuseQuery=PrmRefuseInvoke=PrmRefuseUnlock=PrmRefusals=0; LastDelay=0;
  PrmRefuseStatus=STATUS_PRM_INTERFACE_INACCESSIBLE;
  MiniState=MtkUfsMiniPowerActive; MiniFlags=0; MiniGeneration=1;
  MiniCallCount=MiniPrepareCount=MiniStopCount=MiniRestartCount=MiniNopCount=MiniLiveResumeCount=0;
  PrmCallCount=PrmPrepareCount=PrmReleaseCount=PrmRestoreCount=0;
  PrmGetCount=PrmLockCount=PrmQueryHandlerCount=PrmUnlockCount=PrmUpdateCount=0;
  PrmModuleLockDepth=0;
  WorkQueued=WorkFreed=CompleteCount=RemoveAcquires=RemoveReleases=0;
  LowerSetPowerCalls=PowerPublishCalls=0;
  PublishedPower=PowerDeviceD0; PowerAtLowerCall=PowerDeviceUnspecified;
  TraceCount=0; RtlZeroMemory(Trace,sizeof(Trace)); MalformedMiniResponse=0;
  QueuedWorkRoutine=NULL; QueuedWorkContext=NULL; QueuedWorkDevice=NULL;
  SavedCompletion=NULL; SavedCompletionContext=NULL;
  IoctlOwned=IoctlDone=IoctlTimeout=IoctlCompletionDelayed=RemoveForwarded=RemovePending=FALSE;
  IoctlFrees=IoctlCancels=FilterReferences=LowerReferences=0;
  IoctlDispatched=MiniportLockHeld=FALSE;
  RemoveWhileWaiting=CompleteOnCancel=SlowMiniport=FALSE;
  IoctlRegistrationStatus=STATUS_SUCCESS;
  WaitWakeIrp=NULL; WaitWakeCompletion=NULL; WaitWakeContext=NULL;
  WorkerIrp=NULL; WorkerCompleted=FALSE;
  MalformedMiniInformation=0;
  MockPoolState=0; PoolAllocationFails=WorkItemAllocationFails=FALSE; HardwareIdValid=TRUE;
}

static VOID InitIrp(PIRP Irp,PIO_STACK_LOCATION Stack,UCHAR Major,UCHAR Minor) {
  RtlZeroMemory(Irp,sizeof(*Irp)); RtlZeroMemory(Stack,sizeof(*Stack));
  Stack->MajorFunction=Major; Stack->MinorFunction=Minor;
  Irp->Tail.Overlay.CurrentStackLocation=Stack;
  Irp->IoStatus.Status=STATUS_SUCCESS;
}

static PIO_STACK_LOCATION TestGetStack(PIRP Irp) {
  return Irp?Irp->Tail.Overlay.CurrentStackLocation:NULL;
}

static VOID AddFilter(VOID) {
  NTSTATUS Status;
  CHECK(DriverEntry(&DriverObject,NULL)==STATUS_SUCCESS);
  CHECK(DriverExtension.AddDevice==MtkUfsPowerAddDevice);
  Status=DriverExtension.AddDevice(&DriverObject,&PhysicalDevice);
  CHECK(Status==STATUS_SUCCESS && !Deleted);
  CHECK(((MTK_UFS_POWER_DEVICE *)FilterDevice.DeviceExtension)->Lower==&LowerDevice);
  CHECK(((MTK_UFS_POWER_DEVICE *)FilterDevice.DeviceExtension)->PowerState==PowerDeviceD0);
}

static VOID RunQueuedWork(VOID) {
  PIO_WORKITEM_ROUTINE Routine=QueuedWorkRoutine;
  PVOID Context=QueuedWorkContext;
  PDEVICE_OBJECT Device=QueuedWorkDevice;
  CHECK(WorkPending && Routine && Device==&FilterDevice && CurrentIrql==PASSIVE_LEVEL);
  WorkPending=FALSE; QueuedWorkRoutine=NULL; QueuedWorkContext=NULL; QueuedWorkDevice=NULL;
  Routine(Device,Context);
}

static NTSTATUS PowerIrp(PDEVICE_OBJECT Device,DEVICE_POWER_STATE Target) {
  IRP Irp; IO_STACK_LOCATION Stack; NTSTATUS Status;
  InitIrp(&Irp,&Stack,IRP_MJ_POWER,IRP_MN_SET_POWER);
  Stack.Parameters.Power.Type=DevicePowerState;
  Stack.Parameters.Power.State.DeviceState=Target;
  Status=MtkUfsPowerDispatch(Device,&Irp);
  if(Status==STATUS_PENDING) RunQueuedWork();
  return Status==STATUS_PENDING?Irp.IoStatus.Status:Status;
}

static VOID SystemIrp(SYSTEM_POWER_STATE Target) {
  IRP Irp; IO_STACK_LOCATION Stack;
  InitIrp(&Irp,&Stack,IRP_MJ_POWER,IRP_MN_SET_POWER);
  Stack.Parameters.Power.Type=SystemPowerState;
  Stack.Parameters.Power.State.SystemState=Target;
  CHECK(MtkUfsPowerDispatch(&FilterDevice,&Irp)==STATUS_SUCCESS && !WorkPending);
}

static ULONG TraceIndex(ULONG From,ULONG Event) {
  ULONG I;
  for(I=From;I<TraceCount;I++) if(Trace[I]==Event) return I;
  return MAXULONG;
}

static VOID TestPrmClient(VOID) {
  MTK_UFS_POWER_REQUEST Request;
  NTSTATUS Status;
  RtlZeroMemory(&Request,sizeof(Request));
  Request.Size=sizeof(Request); Request.Version=MTK_UFS_POWER_VERSION;
  Request.Operation=MtkUfsPowerQuery;

  CurrentIrql=DISPATCH_LEVEL;
  CHECK(MtkUfsPrmInvoke(&Request)==STATUS_INVALID_PARAMETER && PrmGetCount==0);
  CurrentIrql=PASSIVE_LEVEL;
  Request.Size--;
  CHECK(MtkUfsPrmInvoke(&Request)==STATUS_INVALID_PARAMETER && PrmGetCount==0);
  Request.Size=sizeof(Request);

  PrmApiFailure=STATUS_PENDING;
  CHECK(MtkUfsPrmInvoke(&Request)==STATUS_UNSUCCESSFUL && PrmGetCount==1 &&
        PrmLockCount==0 && PrmUnlockCount==0 && PrmModuleLockDepth==0);
  PrmApiFailure=STATUS_DEVICE_BUSY;
  CHECK(MtkUfsPrmInvoke(&Request)==STATUS_DEVICE_BUSY && PrmGetCount==2 &&
        PrmLockCount==0 && PrmUnlockCount==0 && PrmModuleLockDepth==0);
  PrmApiFailure=STATUS_SUCCESS; PrmMissingInvoke=TRUE;
  CHECK(MtkUfsPrmInvoke(&Request)==STATUS_NOT_SUPPORTED && PrmGetCount==3 &&
        PrmLockCount==0 && PrmUnlockCount==0);
  PrmMissingInvoke=FALSE;

  PrmLockFailure=STATUS_TIMEOUT;
  CHECK(MtkUfsPrmInvoke(&Request)==STATUS_UNSUCCESSFUL && PrmLockCount==1 &&
        PrmQueryHandlerCount==0 && PrmUnlockCount==0 && PrmModuleLockDepth==0);
  PrmLockFailure=STATUS_PENDING;
  CHECK(MtkUfsPrmInvoke(&Request)==STATUS_UNSUCCESSFUL && PrmLockCount==2 &&
        PrmQueryHandlerCount==0 && PrmUnlockCount==0 && PrmModuleLockDepth==0);
  PrmLockFailure=STATUS_DEVICE_BUSY;
  CHECK(MtkUfsPrmInvoke(&Request)==STATUS_DEVICE_BUSY && PrmLockCount==3 &&
        PrmQueryHandlerCount==0 && PrmUnlockCount==0 && PrmModuleLockDepth==0);
  PrmLockFailure=STATUS_SUCCESS;

  PrmQueryFailure=STATUS_TIMEOUT;
  CHECK(MtkUfsPrmInvoke(&Request)==STATUS_UNSUCCESSFUL && PrmLockCount==4 &&
        PrmQueryHandlerCount==1 && PrmUnlockCount==1 && PrmModuleLockDepth==0);
  CHECK(TestPrmTryUpdate()==STATUS_SUCCESS);
  PrmQueryFailure=STATUS_PENDING;
  CHECK(MtkUfsPrmInvoke(&Request)==STATUS_UNSUCCESSFUL && PrmLockCount==5 &&
        PrmQueryHandlerCount==2 && PrmUnlockCount==2 && PrmModuleLockDepth==0);
  PrmQueryFailure=STATUS_DEVICE_BUSY;
  CHECK(MtkUfsPrmInvoke(&Request)==STATUS_DEVICE_BUSY && PrmLockCount==6 &&
        PrmQueryHandlerCount==3 && PrmUnlockCount==3 && PrmModuleLockDepth==0);
  PrmQueryFailure=STATUS_SUCCESS;
  PrmFound=FALSE;
  CHECK(MtkUfsPrmInvoke(&Request)==STATUS_NOT_SUPPORTED && PrmLockCount==7 &&
        PrmQueryHandlerCount==4 && PrmUnlockCount==4 && PrmModuleLockDepth==0);
  CHECK(TestPrmTryUpdate()==STATUS_SUCCESS);
  PrmFound=TRUE;

  Status=MtkUfsPrmInvoke(&Request);
  CHECK(Status==STATUS_SUCCESS && Request.Result==MtkUfsPowerSuccess && Request.State==PrmState);
  CHECK(PrmCallCount==1 && PrmGetCount==4 && PrmLockCount==8 &&
        PrmQueryHandlerCount==5 && PrmUnlockCount==5 && PrmModuleLockDepth==0);
  CHECK(TestPrmTryUpdate()==STATUS_SUCCESS && PrmUpdateCount==3);

  RtlZeroMemory(&Request,sizeof(Request));
  Request.Size=sizeof(Request); Request.Version=MTK_UFS_POWER_VERSION;
  Request.Operation=MtkUfsPowerQuery;
  CHECK(MtkUfsPrmInvoke(&Request)==STATUS_SUCCESS && PrmCallCount==2 &&
        PrmGetCount==4 && PrmLockCount==9 && PrmQueryHandlerCount==6 &&
        PrmUnlockCount==6 && PrmModuleLockDepth==0);
  RtlZeroMemory(&Request,sizeof(Request));
  Request.Size=sizeof(Request); Request.Version=MTK_UFS_POWER_VERSION;
  Request.Operation=MtkUfsPowerQuery;
  PrmReenter=TRUE;
  CHECK(MtkUfsPrmInvoke(&Request)==STATUS_SUCCESS && PrmReenterStatus==STATUS_DEVICE_BUSY &&
        PrmCallCount==3 && PrmLockCount==10 && PrmQueryHandlerCount==7 && PrmUnlockCount==7 &&
        PrmModuleLockDepth==0);
}

static VOID TestPrmUnlockFailureQuarantine(NTSTATUS UnlockFailure,NTSTATUS ExpectedStatus) {
  MTK_UFS_POWER_REQUEST Request;
  ULONG Gets,Locks,Queries,Invokes,Unlocks;
  RtlZeroMemory(&Request,sizeof(Request));
  Request.Size=sizeof(Request); Request.Version=MTK_UFS_POWER_VERSION;
  Request.Operation=MtkUfsPowerQuery;
  PrmQueryFailure=STATUS_TIMEOUT; PrmUnlockFailure=UnlockFailure;
  CHECK(MtkUfsPrmInvoke(&Request)==ExpectedStatus &&
        mClientState==MtkUfsPrmClientQuarantined && PrmModuleLockDepth==1 &&
        PrmGetCount==1 && PrmLockCount==1 && PrmQueryHandlerCount==1 &&
        PrmCallCount==0 && PrmUnlockCount==1);
  Gets=PrmGetCount; Locks=PrmLockCount; Queries=PrmQueryHandlerCount;
  Invokes=PrmCallCount; Unlocks=PrmUnlockCount;
  CHECK(MtkUfsPrmInvoke(&Request)==STATUS_DEVICE_NOT_READY &&
        PrmGetCount==Gets && PrmLockCount==Locks && PrmQueryHandlerCount==Queries &&
        PrmCallCount==Invokes && PrmUnlockCount==Unlocks &&
        TestPrmTryUpdate()==STATUS_DEVICE_BUSY);
}

static VOID TestPrmInvokeQuarantine(NTSTATUS InjectedStatus,BOOLEAN EfiFailure) {
  MTK_UFS_POWER_REQUEST Request;
  NTSTATUS ExpectedStatus;
  ULONG Gets,Locks,Queries,Invokes,Unlocks;
  RtlZeroMemory(&Request,sizeof(Request));
  Request.Size=sizeof(Request); Request.Version=MTK_UFS_POWER_VERSION;
  Request.Operation=MtkUfsPowerPrepareStop;
  Request.Flags=MTK_UFS_POWER_DEVICE_DOWN_ACKED;
  Request.Generation=PrmGeneration;
  PrmInvokeFailure=InjectedStatus; PrmEfiFailure=EfiFailure;
  ExpectedStatus=NT_SUCCESS(InjectedStatus)?STATUS_UNSUCCESSFUL:InjectedStatus;
  CHECK(MtkUfsPrmInvoke(&Request)==ExpectedStatus &&
        PrmPending && PrmState==MtkUfsPowerStopPreparing && PrmGeneration>1 &&
        mClientState==MtkUfsPrmClientQuarantined && PrmModuleLockDepth==0 &&
        PrmLockCount==1 && PrmQueryHandlerCount==1 && PrmUnlockCount==1);
  Gets=PrmGetCount; Locks=PrmLockCount; Queries=PrmQueryHandlerCount;
  Invokes=PrmCallCount; Unlocks=PrmUnlockCount;
  PrmInvokeFailure=STATUS_SUCCESS; PrmEfiFailure=FALSE;
  CHECK(MtkUfsPrmInvoke(&Request)==STATUS_DEVICE_NOT_READY &&
        PrmGetCount==Gets && PrmLockCount==Locks && PrmQueryHandlerCount==Queries &&
        PrmCallCount==Invokes && PrmUnlockCount==Unlocks &&
        TestPrmTryUpdate()==STATUS_SUCCESS);
}

static VOID TestPowerTransitions(VOID) {
  MTK_UFS_POWER_DEVICE *Device;
  ULONG I,PrepareIndex=MAXULONG,StopIndex=MAXULONG,LowerIndex=MAXULONG,ReleaseIndex=MAXULONG;
  AddFilter(); Device=FilterDevice.DeviceExtension;
  CHECK(PowerIrp(&FilterDevice,PowerDeviceD1)==STATUS_NOT_SUPPORTED && !WorkQueued && !MiniCallCount);
  CHECK(PowerIrp(&FilterDevice,PowerDeviceD2)==STATUS_NOT_SUPPORTED && !WorkQueued && !MiniCallCount);
  CHECK(PowerIrp(&FilterDevice,PowerDeviceD3)==STATUS_SUCCESS);
  CHECK(Device->PowerState==PowerDeviceD3 && !Device->PowerFaulted &&
        MiniState==MtkUfsMiniPowerHostStopped && MiniFlags==MTK_UFS_POWER_DEVICE_DOWN_ACKED &&
        PrmState==MtkUfsPowerReleased && !MiniHceLive);
  CHECK(PrmLockCount==PrmCallCount && PrmQueryHandlerCount==PrmCallCount &&
        PrmUnlockCount==PrmCallCount && PrmModuleLockDepth==0 &&
        TestPrmTryUpdate()==STATUS_SUCCESS);
  CHECK(WorkQueued==1 && WorkFreed==0 && !Device->PowerWorkActive &&
        RemoveAcquires==3 && RemoveReleases==3 && CompleteCount==3);
  for(I=0;I<TraceCount;I++) {
    if(Trace[I]==TRACE_MINI_PREPARE) PrepareIndex=I;
    if(Trace[I]==TRACE_MINI_STOP) StopIndex=I;
    if(Trace[I]==TRACE_LOWER_POWER) LowerIndex=I;
    if(Trace[I]==TRACE_PRM_RELEASE) ReleaseIndex=I;
  }
  for(I=0;I<TraceCount;I++) if(Trace[I]==TRACE_PRM_PREPARE) break;
  CHECK(PrepareIndex<I && I<StopIndex && StopIndex<LowerIndex && LowerIndex<ReleaseIndex);
  CHECK(PowerIrp(&FilterDevice,PowerDeviceD0)==STATUS_SUCCESS);
  CHECK(Device->PowerState==PowerDeviceD0 && !Device->PowerFaulted &&
        MiniState==MtkUfsMiniPowerActive && MiniFlags==0 && PrmState==MtkUfsPowerActive && MiniHceLive);
  CHECK(PrmLockCount==PrmCallCount && PrmQueryHandlerCount==PrmCallCount &&
        PrmUnlockCount==PrmCallCount && PrmModuleLockDepth==0 &&
        TestPrmTryUpdate()==STATUS_SUCCESS);
  CHECK(WorkQueued==2 && WorkFreed==0 && !Device->PowerWorkActive &&
        RemoveAcquires==4 && RemoveReleases==4 && CompleteCount==4);
  CHECK(MiniPrepareCount==1 && MiniStopCount==1 && MiniRestartCount==1 && MiniNopCount==1 &&
        PrmPrepareCount==1 && PrmReleaseCount==1 && PrmRestoreCount==1);
}

/* The cold bring-up after a hibernation D3: storport goes to D0 first, then
   PRM Hibernate8 entry, StopHost, PRM Restore and a cold RestartHost. */
static VOID CheckColdD0(ULONG From) {
  ULONG Lower=TraceIndex(From,TRACE_LOWER_POWER),Prepare=TraceIndex(From,TRACE_PRM_PREPARE);
  ULONG Stop=TraceIndex(From,TRACE_MINI_STOP),Restore=TraceIndex(From,TRACE_PRM_RESTORE);
  ULONG Restart=TraceIndex(From,TRACE_MINI_RESTART);
  CHECK(Lower<Prepare && Prepare<Stop && Stop<Restore && Restore<Restart && Restart!=MAXULONG &&
        TraceIndex(From,TRACE_PRM_RELEASE)==MAXULONG);
  CHECK(MiniState==MtkUfsMiniPowerActive && !MiniFlags && PrmState==MtkUfsPowerActive && MiniHceLive &&
        MiniNopCount==1 && !MiniLiveResumeCount);
}

static VOID TestHibernation(VOID) {
  MTK_UFS_POWER_DEVICE *Device;
  ULONG I,From;
  /* S4 (hibernation or Fast Startup): PrepareDevice only, so the host stays
   * powered for the dump copy. */
  for(I=0;I<2;I++) {
    ResetModel(); AddFilter(); Device=FilterDevice.DeviceExtension;
    SystemIrp(PowerSystemHibernate); From=TraceCount;
    CHECK(Device->SystemHibernation && !MiniCallCount && !PrmCallCount);
    CHECK(PowerIrp(&FilterDevice,PowerDeviceD3)==STATUS_SUCCESS);
    CHECK(Device->PowerState==PowerDeviceD3 && Device->HibernateD3 && !Device->PowerFaulted &&
          MiniState==MtkUfsMiniPowerDevicePrepared && MiniFlags==MTK_UFS_POWER_DEVICE_DOWN_ACKED &&
          PrmState==MtkUfsPowerActive && MiniHceLive && MiniPrepareCount==1 && !MiniStopCount &&
          !PrmPrepareCount && !PrmReleaseCount && !PrmRestoreCount);
    CHECK(TraceIndex(From,TRACE_MINI_PREPARE)<TraceIndex(From,TRACE_LOWER_POWER) &&
          TraceIndex(From,TRACE_LOWER_POWER)!=MAXULONG);
    /* I==0: a resume. Firmware booted again: a live host and a Dormant PRM
     * handler at its first generation. I==1: the hibernation was abandoned
     * with everything as this D3 left it. */
    if(!I) { PrmState=MtkUfsPowerDormant; PrmGeneration=1; }
    SystemIrp(PowerSystemWorking);
    CHECK(!Device->SystemHibernation);
    From=TraceCount;
    CHECK(PowerIrp(&FilterDevice,PowerDeviceD0)==STATUS_SUCCESS);
    CHECK(Device->PowerState==PowerDeviceD0 && !Device->HibernateD3 && !Device->PowerFaulted);
    CheckColdD0(From);
    CHECK(MiniStopCount==1 && PrmPrepareCount==1 && PrmRestoreCount==1 && MiniRestartCount==1 &&
          !PrmReleaseCount && PrmLockCount==PrmUnlockCount && PrmModuleLockDepth==0);
    /* The next D3 in S0 is a full one again. */
    CHECK(PowerIrp(&FilterDevice,PowerDeviceD3)==STATUS_SUCCESS);
    CHECK(Device->PowerState==PowerDeviceD3 && !Device->HibernateD3 &&
          MiniState==MtkUfsMiniPowerHostStopped && PrmState==MtkUfsPowerReleased && PrmReleaseCount==1);
  }
  /* S5 and every other system state keep the full D3, and S0 after an S4
   * that never reached D3 does too. */
  for(I=0;I<3;I++) {
    static const SYSTEM_POWER_STATE States[3]={PowerSystemShutdown,PowerSystemSleeping3,PowerSystemWorking};
    ResetModel(); AddFilter(); Device=FilterDevice.DeviceExtension;
    if(I==2) SystemIrp(PowerSystemHibernate);
    SystemIrp(States[I]);
    CHECK(!Device->SystemHibernation);
    CHECK(PowerIrp(&FilterDevice,PowerDeviceD3)==STATUS_SUCCESS);
    CHECK(Device->PowerState==PowerDeviceD3 && !Device->HibernateD3 &&
          MiniState==MtkUfsMiniPowerHostStopped && PrmState==MtkUfsPowerReleased &&
          MiniStopCount==1 && PrmPrepareCount==1 && PrmReleaseCount==1);
    CHECK(PowerIrp(&FilterDevice,PowerDeviceD0)==STATUS_SUCCESS);
    CHECK(Device->PowerState==PowerDeviceD0 && MiniState==MtkUfsMiniPowerActive &&
          PrmState==MtkUfsPowerActive && PrmRestoreCount==1 && PrmPrepareCount==1);
  }
  /* Storport refuses the S4 D3: the host comes back through the same cold
   * path and stays in D0. */
  ResetModel(); AddFilter(); Device=FilterDevice.DeviceExtension;
  SystemIrp(PowerSystemHibernate); From=TraceCount; LowerPowerStatus=STATUS_UNSUCCESSFUL;
  CHECK(PowerIrp(&FilterDevice,PowerDeviceD3)==STATUS_UNSUCCESSFUL);
  CHECK(Device->PowerState==PowerDeviceD0 && !Device->HibernateD3 && !Device->PowerFaulted);
  CheckColdD0(From);
  /* PrepareDevice refused: still Active, nothing else asked, not faulted. */
  ResetModel(); AddFilter(); Device=FilterDevice.DeviceExtension;
  SystemIrp(PowerSystemHibernate); From=TraceCount; MiniState=MtkUfsMiniPowerDevicePrepared;
  MiniFlags=MTK_UFS_POWER_DEVICE_DOWN_ACKED;
  CHECK(PowerIrp(&FilterDevice,PowerDeviceD3)==STATUS_INVALID_DEVICE_STATE);
  CHECK(Device->PowerState==PowerDeviceD0 && !Device->HibernateD3 && !Device->PowerFaulted &&
        !PrmCallCount && TraceIndex(From,TRACE_LOWER_POWER)==MAXULONG);
  /* A resume onto a host firmware left off: the PRM query finds it not
   * live, nothing is written and the D0 fails without a second try. */
  ResetModel(); AddFilter(); Device=FilterDevice.DeviceExtension;
  SystemIrp(PowerSystemHibernate);
  CHECK(PowerIrp(&FilterDevice,PowerDeviceD3)==STATUS_SUCCESS);
  PrmState=MtkUfsPowerDormant; PrmGeneration=1; MiniHceLive=FALSE;
  SystemIrp(PowerSystemWorking);
  CHECK(PowerIrp(&FilterDevice,PowerDeviceD0)==STATUS_INVALID_DEVICE_STATE);
  CHECK(Device->PowerFaulted && Device->PowerState==PowerDeviceD3 && !PrmPrepareCount &&
        !MiniStopCount && !PrmRestoreCount && !MiniRestartCount);
  CHECK(PowerIrp(&FilterDevice,PowerDeviceD0)==STATUS_DEVICE_NOT_READY);
  /* The cold bring-up stopping halfway faults, with every later step left out. */
  for(I=0;I<3;I++) {
    static const ULONG Fail[3]={MtkUfsPowerPrepareStop,MtkUfsMiniPowerStopHost,MtkUfsPowerRestore};
    ResetModel(); AddFilter(); Device=FilterDevice.DeviceExtension;
    SystemIrp(PowerSystemHibernate);
    CHECK(PowerIrp(&FilterDevice,PowerDeviceD3)==STATUS_SUCCESS);
    SystemIrp(PowerSystemWorking);
    if(I==1) MiniFailureOperation=Fail[I]; else PrmFailureOperation=Fail[I];
    CHECK(!NT_SUCCESS(PowerIrp(&FilterDevice,PowerDeviceD0)));
    CHECK(Device->PowerFaulted && Device->PowerState==PowerDeviceD3 && !MiniRestartCount &&
          (I<1 || PrmPrepareCount==1) && (I<2 || MiniStopCount==1) && !PrmRestoreCount);
  }
}

static VOID TestFailureBoundaries(VOID) {
  MTK_UFS_POWER_DEVICE *Device;
  AddFilter(); Device=FilterDevice.DeviceExtension;
  LowerPowerStatus=STATUS_UNSUCCESSFUL;
  CHECK(PowerIrp(&FilterDevice,PowerDeviceD3)==STATUS_UNSUCCESSFUL);
  CHECK(!Device->PowerFaulted && Device->PowerState==PowerDeviceD0 &&
        MiniState==MtkUfsMiniPowerActive && PrmState==MtkUfsPowerActive &&
        MiniRestartCount==1 && PrmRestoreCount==1);

  ResetModel(); AddFilter(); Device=FilterDevice.DeviceExtension;
  LowerPowerStatus=STATUS_TIMEOUT;
  CHECK(PowerIrp(&FilterDevice,PowerDeviceD3)==STATUS_UNSUCCESSFUL);
  CHECK(!Device->PowerFaulted && Device->PowerState==PowerDeviceD0 &&
        MiniState==MtkUfsMiniPowerActive && PrmState==MtkUfsPowerActive && PrmReleaseCount==0);

  ResetModel(); AddFilter(); Device=FilterDevice.DeviceExtension;
  PrmFailureOperation=MtkUfsPowerPrepareStop;
  CHECK(!NT_SUCCESS(PowerIrp(&FilterDevice,PowerDeviceD3)));
  CHECK(!Device->PowerFaulted && MiniState==MtkUfsMiniPowerActive && PrmState==MtkUfsPowerActive &&
        MiniStopCount==0 && MiniRestartCount==1 && MiniLiveResumeCount==1 &&
        MiniNopCount==0 && MiniHceLive && MiniOperationAccepted);
  CHECK(mClientState==MtkUfsPrmClientReady && PrmModuleLockDepth==0 &&
        PrmLockCount==PrmUnlockCount && TestPrmTryUpdate()==STATUS_SUCCESS);

  ResetModel(); AddFilter(); Device=FilterDevice.DeviceExtension;
  MiniFailureOperation=MtkUfsMiniPowerStopHost;
  CHECK(!NT_SUCCESS(PowerIrp(&FilterDevice,PowerDeviceD3)));
  CHECK(Device->PowerFaulted && MiniState==MtkUfsMiniPowerFault && PrmState==MtkUfsPowerStopPrepared);
  CHECK(mClientState==MtkUfsPrmClientReady && PrmModuleLockDepth==0 && PrmLockCount==PrmUnlockCount);

  ResetModel(); AddFilter(); Device=FilterDevice.DeviceExtension;
  MiniTimeoutStop=TRUE;
  CHECK(!NT_SUCCESS(PowerIrp(&FilterDevice,PowerDeviceD3)));
  CHECK(Device->PowerFaulted && MiniState==MtkUfsMiniPowerHostStopped &&
        PrmState==MtkUfsPowerStopPrepared && PrmReleaseCount==0 && MiniStopCount==1);

  ResetModel(); AddFilter(); Device=FilterDevice.DeviceExtension;
  CHECK(PowerIrp(&FilterDevice,PowerDeviceD3)==STATUS_SUCCESS);
  LowerPowerReturnStatus=STATUS_PENDING; LowerPowerStatus=STATUS_TIMEOUT;
  {
    ULONG Calls=MiniCallCount;
    ULONGLONG Generation=MiniGeneration;
    CHECK(PowerIrp(&FilterDevice,PowerDeviceD0)==STATUS_UNSUCCESSFUL);
    CHECK(Device->PowerFaulted && Device->PowerState==PowerDeviceD3 &&
          PrmState==MtkUfsPowerActive && MiniState==MtkUfsMiniPowerHostStopped &&
          MiniFlags==MTK_UFS_POWER_DEVICE_DOWN_ACKED && !MiniRestartCount && MiniHceLive);
    CHECK(PowerIrp(&FilterDevice,PowerDeviceD0)==STATUS_DEVICE_NOT_READY && !MiniRestartCount &&
          MiniCallCount==Calls && MiniGeneration==Generation);
  }
}

/* A Busy reply means the PRM handler refused the request without running it.
   Short refusals are asked again; a persistent one still fails, unchanged. */
static VOID TestPrmBusyRetried(VOID) {
  MTK_UFS_POWER_DEVICE *Device;
  AddFilter(); Device=FilterDevice.DeviceExtension;
  PrmBusyReplies=3;
  CHECK(PowerIrp(&FilterDevice,PowerDeviceD3)==STATUS_SUCCESS);
  CHECK(Device->PowerState==PowerDeviceD3 && !Device->PowerFaulted &&
        PrmState==MtkUfsPowerReleased && !PrmBusyReplies &&
        PrmPrepareCount==1 && PrmReleaseCount==1);
  PrmBusyReplies=2;
  CHECK(PowerIrp(&FilterDevice,PowerDeviceD0)==STATUS_SUCCESS);
  CHECK(Device->PowerState==PowerDeviceD0 && !Device->PowerFaulted &&
        PrmState==MtkUfsPowerActive && MiniHceLive && !PrmBusyReplies && PrmRestoreCount==1);

  ResetModel(); AddFilter(); Device=FilterDevice.DeviceExtension;
  PrmBusyForever=TRUE;
  {
    ULONGLONG Before=FakeTime;
    CHECK(!NT_SUCCESS(PowerIrp(&FilterDevice,PowerDeviceD3)));
    CHECK(FakeTime-Before>=UFS_POWER_BUSY_RETRY_100NS &&
          FakeTime-Before<UFS_POWER_BUSY_RETRY_100NS*4);
  }
  CHECK(!Device->PowerFaulted && Device->PowerState==PowerDeviceD0 && !Device->PassThroughD3 &&
        PrmState==MtkUfsPowerActive && MiniState==MtkUfsMiniPowerActive && !PrmPrepareCount &&
        MiniPrepareCount==1 && !LowerSetPowerCalls);
}

static VOID TestD3PassThrough(VOID) {
  MTK_UFS_POWER_DEVICE *Device;
  for(ULONG Case=0;Case<3;Case++) {
    ResetModel(); AddFilter(); Device=FilterDevice.DeviceExtension;
    if(Case==0) {
      PrmRefuseLock=1;
    } else if(Case==1) {
      SystemIrp(PowerSystemHibernate);
      PrmFound=FALSE;
      LowerPowerReturnStatus=STATUS_PENDING;
    } else {
      PrmRefuseStatus=STATUS_PRM_CONCURRENT_OPERATION;
      PrmRefuseLock=MAXULONG;
    }

    CHECK(PowerIrp(&FilterDevice,PowerDeviceD3)==STATUS_SUCCESS);
    CHECK(Device->PowerState==PowerDeviceD3 && Device->PassThroughD3 &&
          !Device->HibernateD3 && !Device->PowerFaulted);
    CHECK(LowerSetPowerCalls==1 && PowerPublishCalls==1 &&
          PowerAtLowerCall==PowerDeviceD3 && PublishedPower==PowerDeviceD3);
    CHECK(MiniCallCount==1 && !PrmCallCount && MiniGeneration==1 && PrmGeneration==1 &&
          MiniState==MtkUfsMiniPowerActive && !MiniFlags && MiniHceLive &&
          PrmState==MtkUfsPowerActive && PrmModuleLockDepth==0);

    /* PRM is available again, but Storport already owns this D3 cycle. */
    PrmFound=TRUE; PrmRefuseLock=0;
    if(Case==1) {
      LowerPowerReturnStatus=STATUS_SUCCESS;
      SystemIrp(PowerSystemWorking);
      LowerPowerReturnStatus=STATUS_PENDING;
    }
    CHECK(PowerIrp(&FilterDevice,PowerDeviceD3)==STATUS_SUCCESS);
    CHECK(Device->PassThroughD3 && LowerSetPowerCalls==2 && PowerPublishCalls==1);
    LowerPowerStatus=STATUS_IO_DEVICE_ERROR;
    CHECK(PowerIrp(&FilterDevice,PowerDeviceD0)==STATUS_IO_DEVICE_ERROR);
    CHECK(Device->PowerState==PowerDeviceD3 && Device->PassThroughD3 && !Device->PowerFaulted &&
          LowerSetPowerCalls==3 && PowerPublishCalls==1 && PublishedPower==PowerDeviceD3);

    LowerPowerStatus=STATUS_SUCCESS;
    CHECK(PowerIrp(&FilterDevice,PowerDeviceD0)==STATUS_SUCCESS);
    CHECK(Device->PowerState==PowerDeviceD0 && !Device->PassThroughD3 && !Device->PowerFaulted &&
          LowerSetPowerCalls==4 && PowerPublishCalls==2 &&
          PowerAtLowerCall==PowerDeviceD3 && PublishedPower==PowerDeviceD0);
    CHECK(MiniCallCount==1 && !PrmCallCount && MiniGeneration==1 && PrmGeneration==1 &&
          RemoveAcquires==RemoveReleases && !WorkPending);

    CHECK(PowerIrp(&FilterDevice,PowerDeviceD3)==STATUS_SUCCESS);
    CHECK(Device->PowerState==PowerDeviceD3 && !Device->PassThroughD3 &&
          LowerSetPowerCalls==5 && MiniPrepareCount==1 && PrmReleaseCount==1);
  }

  ResetModel(); AddFilter(); Device=FilterDevice.DeviceExtension;
  PrmRefuseLock=1;
  LowerPowerStatus=LowerPowerReturnStatus=STATUS_UNSUCCESSFUL;
  CHECK(PowerIrp(&FilterDevice,PowerDeviceD3)==STATUS_UNSUCCESSFUL);
  CHECK(Device->PowerState==PowerDeviceD0 && !Device->PassThroughD3 && !Device->PowerFaulted &&
        LowerSetPowerCalls==1 && PowerPublishCalls==2 &&
        PowerAtLowerCall==PowerDeviceD3 && PublishedPower==PowerDeviceD0 &&
        MiniCallCount==1 && !PrmCallCount && RemoveAcquires==RemoveReleases);
  LowerPowerStatus=LowerPowerReturnStatus=STATUS_SUCCESS;
  CHECK(PowerIrp(&FilterDevice,PowerDeviceD3)==STATUS_SUCCESS);
  CHECK(Device->PowerState==PowerDeviceD3 && !Device->PassThroughD3 &&
        LowerSetPowerCalls==2 && MiniPrepareCount==1 && PrmReleaseCount==1);

  /* A firmware report that the clocks are already released is a hard state
   * mismatch, before PrepareDevice can safely start. */
  ResetModel(); AddFilter(); Device=FilterDevice.DeviceExtension;
  PrmState=MtkUfsPowerReleased;
  CHECK(PowerIrp(&FilterDevice,PowerDeviceD3)==STATUS_INVALID_DEVICE_STATE);
  CHECK(Device->PowerState==PowerDeviceD0 && !Device->PassThroughD3 &&
        MiniCallCount==1 && PrmCallCount==1 && !MiniPrepareCount &&
        !LowerSetPowerCalls && !PowerPublishCalls);
}

/* STATUS_PRM_INTERFACE_INACCESSIBLE (the PRM interface not open, during
   boot until after IoInitSystem) and STATUS_PRM_CONCURRENT_OPERATION
   (another caller inside the module) mean the call did not run: not ready,
   or 1 ms pauses at PASSIVE_LEVEL for up to 50 ms and then busy. Neither
   quarantines the client; nothing waits for the interface to open. */
static VOID PrmQueryRequest(MTK_UFS_POWER_REQUEST *Request) {
  RtlZeroMemory(Request,sizeof(*Request));
  Request->Size=sizeof(*Request); Request->Version=MTK_UFS_POWER_VERSION;
  Request->Operation=MtkUfsPowerQuery;
}
static VOID TestPrmNotRun(VOID) {
  MTK_UFS_POWER_REQUEST Request;
  ULONGLONG Since=MAXULONGLONG,Before;

  /* The interface closed: LockModule not run, not ready at once. */
  PrmQueryRequest(&Request); Delays=0; Before=FakeTime;
  PrmRefuseLock=1;
  CHECK(MtkUfsPrmInvoke(&Request)==STATUS_DEVICE_NOT_READY && mClientState==MtkUfsPrmClientReady &&
        PrmModuleLockDepth==0 && mLockState==MtkUfsPrmLockNone && !Delays && FakeTime==Before && PrmGetCount==1 && !PrmCallCount);
  CHECK(MtkUfsPrmInvoke(&Request)==STATUS_SUCCESS && mClientState==MtkUfsPrmClientReady &&
        Request.Result==MtkUfsPowerSuccess && PrmCallCount==1 && PrmModuleLockDepth==0 &&
        PrmLockCount==1 && PrmUnlockCount==1);
  /* ExGetPrmInterface: the same. */
  ResetModel(); PrmQueryRequest(&Request);
  PrmRefuseGet=1;
  CHECK(MtkUfsPrmInvoke(&Request)==STATUS_DEVICE_NOT_READY && mClientState==MtkUfsPrmClientUninitialized &&
        !PrmLockCount);
  /* QueryHandler not run: unlocks cleanly on exit; next request locks and succeeds. */
  ResetModel(); PrmQueryRequest(&Request);
  PrmRefuseQuery=1;
  CHECK(MtkUfsPrmInvoke(&Request)==STATUS_DEVICE_NOT_READY && mClientState==MtkUfsPrmClientReady &&
        PrmModuleLockDepth==0 && mLockState==MtkUfsPrmLockNone && PrmLockCount==1 && PrmUnlockCount==1 && !PrmCallCount);
  CHECK(MtkUfsPrmInvoke(&Request)==STATUS_SUCCESS && mClientState==MtkUfsPrmClientReady &&
        PrmGetCount==1 && PrmLockCount==2 && PrmQueryHandlerCount==1 && PrmCallCount==1 &&
        PrmUnlockCount==2 && PrmModuleLockDepth==0);
  /* The invocation not run: no quarantine, module unlocked cleanly. */
  ResetModel(); PrmQueryRequest(&Request);
  PrmRefuseInvoke=1;
  CHECK(MtkUfsPrmInvoke(&Request)==STATUS_DEVICE_NOT_READY && mClientState==MtkUfsPrmClientReady &&
        PrmModuleLockDepth==0 && PrmUnlockCount==1 && !PrmCallCount &&
        Request.Operation==MtkUfsPowerQuery && !Request.Generation);
  CHECK(MtkUfsPrmInvoke(&Request)==STATUS_SUCCESS && PrmCallCount==1 &&
        Request.Result==MtkUfsPowerSuccess && PrmModuleLockDepth==0);
  /* An unlock not run after a failed query is released before fresh acquire. */
  ResetModel(); PrmQueryRequest(&Request);
  PrmQueryFailure=STATUS_TIMEOUT; PrmRefuseUnlock=1;
  CHECK(MtkUfsPrmInvoke(&Request)==STATUS_UNSUCCESSFUL && mClientState==MtkUfsPrmClientReady &&
        PrmModuleLockDepth==1 && mLockState==MtkUfsPrmLockOwned && !PrmUnlockCount);
  PrmQueryFailure=STATUS_SUCCESS;
  CHECK(MtkUfsPrmInvoke(&Request)==STATUS_SUCCESS && mClientState==MtkUfsPrmClientReady &&
        PrmLockCount==2 && PrmQueryHandlerCount==2 && PrmUnlockCount==2 &&
        PrmModuleLockDepth==0 && mLockState==MtkUfsPrmLockNone);

  /* Contention (STATUS_PRM_CONCURRENT_OPERATION): 1 ms pauses, then on and unlocked. */
  ResetModel(); PrmQueryRequest(&Request); Delays=0; Before=FakeTime;
  PrmRefuseStatus=STATUS_PRM_CONCURRENT_OPERATION;
  PrmRefuseLock=PrmRefuseQuery=PrmRefuseInvoke=PrmRefuseUnlock=2;
  CHECK(MtkUfsPrmInvoke(&Request)==STATUS_SUCCESS && Request.Result==MtkUfsPowerSuccess &&
        Request.State==PrmState && mClientState==MtkUfsPrmClientReady && PrmCallCount==1 &&
        PrmModuleLockDepth==0 && mLockState==MtkUfsPrmLockNone);
  CHECK(Delays==8 && LastDelay==-MTK_UFS_PRM_CONTENDED_PAUSE_100NS &&
        FakeTime-Before==8*MTK_UFS_PRM_CONTENDED_PAUSE_100NS);
  /* Contention (STATUS_PRM_MODULE_ALREADY_LOCKED from sibling driver): 1 ms pauses, then succeeds. */
  ResetModel(); PrmQueryRequest(&Request); Delays=0; Before=FakeTime;
  PrmRefuseStatus=STATUS_PRM_MODULE_ALREADY_LOCKED; PrmRefuseLock=3;
  CHECK(MtkUfsPrmInvoke(&Request)==STATUS_SUCCESS && Request.Result==MtkUfsPowerSuccess &&
        Delays==3 && PrmModuleLockDepth==0 && PrmLockCount==1 && PrmUnlockCount==1 &&
        FakeTime-Before==3*MTK_UFS_PRM_CONTENDED_PAUSE_100NS);
  /* Persistent STATUS_PRM_MODULE_ALREADY_LOCKED: up to 50 ms, then busy, nothing pinned. */
  ResetModel(); PrmQueryRequest(&Request); Delays=0; Before=FakeTime;
  PrmRefuseStatus=STATUS_PRM_MODULE_ALREADY_LOCKED; PrmRefuseLock=MAXULONG;
  CHECK(MtkUfsPrmInvoke(&Request)==STATUS_DEVICE_BUSY && mClientState==MtkUfsPrmClientReady &&
        PrmModuleLockDepth==0 && Delays==50 && PrmRefusals==51 &&
        FakeTime-Before==MTK_UFS_PRM_CONTENDED_LIMIT_100NS);
  /* For up to 50 ms on CONCURRENT_OPERATION, then busy: nothing pinned or quarantined. */
  ResetModel(); PrmQueryRequest(&Request); Delays=0; Before=FakeTime;
  PrmRefuseStatus=STATUS_PRM_CONCURRENT_OPERATION; PrmRefuseLock=MAXULONG;
  CHECK(MtkUfsPrmInvoke(&Request)==STATUS_DEVICE_BUSY && mClientState==MtkUfsPrmClientReady &&
        PrmModuleLockDepth==0 && Delays==50 && PrmRefusals==51 &&
        FakeTime-Before==MTK_UFS_PRM_CONTENDED_LIMIT_100NS);
  ResetModel(); PrmQueryRequest(&Request);
  CHECK(MtkUfsPrmInvoke(&Request)==STATUS_SUCCESS && PrmModuleLockDepth==0);
  PrmQueryRequest(&Request);
  PrmRefuseStatus=STATUS_PRM_CONCURRENT_OPERATION; PrmRefuseInvoke=MAXULONG; Delays=0;
  CHECK(MtkUfsPrmInvoke(&Request)==STATUS_DEVICE_BUSY && mClientState==MtkUfsPrmClientReady &&
        PrmModuleLockDepth==0 && Delays==50 && PrmCallCount==1 && Request.Operation==MtkUfsPowerQuery);
  PrmRefuseInvoke=0; PrmQueryRequest(&Request);
  CHECK(MtkUfsPrmInvoke(&Request)==STATUS_SUCCESS && PrmCallCount==2 && PrmModuleLockDepth==0);

  /* No pause above PASSIVE_LEVEL, after 50 ms or for another status. */
  ResetModel(); Delays=0;
  CurrentIrql=APC_LEVEL;
  CHECK(!MtkUfsPrmContended(STATUS_PRM_CONCURRENT_OPERATION,&Since) && Since==MAXULONGLONG);
  CHECK(!MtkUfsPrmContended(STATUS_PRM_MODULE_ALREADY_LOCKED,&Since) && Since==MAXULONGLONG);
  CurrentIrql=PASSIVE_LEVEL;
  CHECK(!MtkUfsPrmContended(STATUS_PRM_INTERFACE_INACCESSIBLE,&Since) &&
        !MtkUfsPrmContended(STATUS_DEVICE_BUSY,&Since) && !MtkUfsPrmContended(STATUS_SUCCESS,&Since));
  FakeTime=MTK_UFS_PRM_CONTENDED_LIMIT_100NS+1; Since=1;
  CHECK(!MtkUfsPrmContended(STATUS_PRM_CONCURRENT_OPERATION,&Since) && !Delays);
  CHECK(!MtkUfsPrmContended(STATUS_PRM_MODULE_ALREADY_LOCKED,&Since) && !Delays);
  PrmQueryRequest(&Request); PrmLockFailure=STATUS_DEVICE_BUSY;
  CHECK(MtkUfsPrmInvoke(&Request)==STATUS_DEVICE_BUSY && PrmLockCount==1 && !Delays);
}

static VOID TestPowerWorkAdmission(VOID) {
  IRP First,Second; IO_STACK_LOCATION FirstStack,SecondStack; NTSTATUS Status;
  MTK_UFS_POWER_DEVICE *Device;
  AddFilter(); Device=FilterDevice.DeviceExtension;
  InitIrp(&First,&FirstStack,IRP_MJ_POWER,IRP_MN_SET_POWER);
  FirstStack.Parameters.Power.Type=DevicePowerState;
  FirstStack.Parameters.Power.State.DeviceState=PowerDeviceD3;
  Status=MtkUfsPowerDispatch(&FilterDevice,&First);
  CHECK(Status==STATUS_PENDING && First.PendingReturned && WorkPending && WorkQueued==1 && Device->PowerWorkActive==1);
  InitIrp(&Second,&SecondStack,IRP_MJ_POWER,IRP_MN_SET_POWER);
  SecondStack.Parameters.Power.Type=DevicePowerState;
  SecondStack.Parameters.Power.State.DeviceState=PowerDeviceD0;
  Status=MtkUfsPowerDispatch(&FilterDevice,&Second);
  CHECK(Status==STATUS_DEVICE_BUSY && Second.IoStatus.Status==STATUS_DEVICE_BUSY &&
        WorkPending && WorkQueued==1 && WorkFreed==0 && Device->PowerWorkActive==1 &&
        RemoveAcquires==2 && RemoveReleases==1);
  RunQueuedWork();
  CHECK(First.IoStatus.Status==STATUS_SUCCESS && Device->PowerState==PowerDeviceD3 &&
        !Device->PowerWorkActive && WorkQueued==1 && WorkFreed==0 &&
        RemoveAcquires==2 && RemoveReleases==2 && CompleteCount==2);
}

static VOID TestPowerWorkAllocationFailures(VOID) {
  ResetModel();
  WorkItemAllocationFails=TRUE;
  CHECK(DriverEntry(&DriverObject,NULL)==STATUS_SUCCESS);
  CHECK(DriverExtension.AddDevice(&DriverObject,&PhysicalDevice)==STATUS_INSUFFICIENT_RESOURCES);
  CHECK(Deleted && !Detached && WorkQueued==0U && WorkFreed==0U &&
        MockPoolState==0U);

  ResetModel(); AddFilter();
  MTK_UFS_POWER_DEVICE *Device=FilterDevice.DeviceExtension;
  PoolAllocationFails=TRUE;
  CHECK(PowerIrp(&FilterDevice,PowerDeviceD3)==STATUS_SUCCESS);
  CHECK(!Device->PowerWorkActive && WorkQueued==1U && WorkFreed==0U &&
        MockPoolState==0U);
}

static VOID TestMalformedEndpointReplies(VOID) {
  MTK_UFS_POWER_DEVICE *Device;
  MTK_UFS_POWER_REQUEST Request;
  ULONG Mode;
  AddFilter(); Device=FilterDevice.DeviceExtension;
  for(Mode=1;Mode<=4;Mode++) {
    RtlZeroMemory(&Request,sizeof(Request));
    Request.Size=sizeof(Request); Request.Version=MTK_UFS_POWER_VERSION;
    Request.Operation=MtkUfsMiniPowerQuery;
    MalformedMiniResponse=Mode;
    CHECK(MtkUfsMiniportCall(Device,&Request,FakeTime)==STATUS_DATA_ERROR && MalformedMiniResponse==0);
  }
  RtlZeroMemory(&Request,sizeof(Request));
  Request.Size=sizeof(Request); Request.Version=MTK_UFS_POWER_VERSION;
  Request.Operation=MtkUfsMiniPowerQuery;
  MalformedMiniResponse=5; /* out-of-range state */
  CHECK(MtkUfsMiniQuery(Device,&Request)==STATUS_DATA_ERROR && MalformedMiniResponse==0);
  RtlZeroMemory(&Request,sizeof(Request));
  Request.Size=sizeof(Request); Request.Version=MTK_UFS_POWER_VERSION;
  Request.Operation=MtkUfsMiniPowerQuery;
  MalformedMiniInformation=1;
  CHECK(MtkUfsMiniportCall(Device,&Request,FakeTime)==STATUS_DATA_ERROR && !MalformedMiniInformation);
  IoctlReturnStatus=STATUS_TIMEOUT;
  CHECK(MtkUfsMiniQuery(Device,&Request)==STATUS_UNSUCCESSFUL && IoctlReturnStatus==STATUS_SUCCESS);
  IoctlCompletionStatus=STATUS_TIMEOUT;
  CHECK(MtkUfsMiniQuery(Device,&Request)==STATUS_UNSUCCESSFUL && IoctlCompletionStatus==STATUS_SUCCESS);
  IoctlReturnStatus=STATUS_PENDING; IoctlCompletionStatus=STATUS_TIMEOUT;
  CHECK(MtkUfsMiniQuery(Device,&Request)==STATUS_UNSUCCESSFUL &&
        IoctlReturnStatus==STATUS_SUCCESS && IoctlCompletionStatus==STATUS_SUCCESS);
  ULONG PreviousFrees=IoctlFrees;
  IoctlReturnStatus=STATUS_PENDING; IoctlTimeout=TRUE;
  CHECK(MtkUfsMiniQuery(Device,&Request)==STATUS_IO_TIMEOUT &&
        !IoctlCancels && IoctlFrees==PreviousFrees+1 && !IoctlOwned);
  PreviousFrees=IoctlFrees;
  ULONG PreviousCalls=MiniCallCount;
  IoctlRegistrationStatus=STATUS_INSUFFICIENT_RESOURCES;
  CHECK(MtkUfsMiniQuery(Device,&Request)==STATUS_INSUFFICIENT_RESOURCES &&
        IoctlFrees==PreviousFrees+1 && MiniCallCount==PreviousCalls &&
        !IoctlOwned && !FilterReferences && !LowerReferences);
  IoctlRegistrationStatus=STATUS_SUCCESS;
  CHECK(MtkUfsMiniQuery(Device,&Request)==STATUS_SUCCESS && !IoctlOwned);
}

static VOID TestMiniportDeadline(VOID) {
  MTK_UFS_POWER_REQUEST Request;
  ResetModel(); AddFilter(); SlowMiniport=TRUE;
  ULONGLONG Start=FakeTime;
  CHECK(MtkUfsMiniOperation(FilterDevice.DeviceExtension,&Request,MtkUfsMiniPowerPrepareDevice,
        MiniGeneration,MtkUfsMiniPowerDevicePrepared,MTK_UFS_POWER_DEVICE_DOWN_ACKED)==STATUS_IO_TIMEOUT);
  CHECK(FakeTime-Start==UFS_POWER_OPERATION_TIMEOUT_100NS && MiniCallCount==2 &&
        IoctlFrees==2 && !IoctlOwned && !FilterReferences && !LowerReferences);
}

static VOID TestRemoveDuringWait(VOID) {
  for(ULONG Inline=0;Inline<=1;Inline++) {
    IRP Remove; IO_STACK_LOCATION Stack;
    ResetModel(); AddFilter();
    IoctlReturnStatus=STATUS_PENDING; RemoveWhileWaiting=TRUE;
    CompleteOnCancel=(BOOLEAN)Inline;
    ULONGLONG Start=FakeTime;
    CHECK(PowerIrp(&FilterDevice,PowerDeviceD3)==STATUS_DEVICE_REMOVED);
    CHECK(FakeTime==Start && IoctlCancels==1 && IoctlFrees==Inline && !PrmCallCount &&
          FilterReferences==1-Inline && LowerReferences==1-Inline);
    InitIrp(&Remove,&Stack,IRP_MJ_PNP,IRP_MN_REMOVE_DEVICE);
    CHECK(MtkUfsPowerDispatch(&FilterDevice,&Remove)==STATUS_SUCCESS && Detached && Deleted);
    if(IoctlOwned) {
      IoctlIrp.IoStatus.Status=STATUS_CANCELLED;
      CompleteMiniportIrp();
    }
    CHECK(!IoctlOwned && IoctlFrees==1 && !FilterReferences && !LowerReferences);
  }
}

static VOID TestLateMiniportTimeout(VOID) {
  for(ULONG Remove=0;Remove<2;++Remove) {
    ULONG Calls;
    ResetModel(); AddFilter();
    IoctlReturnStatus=STATUS_PENDING;
    IoctlTimeout=IoctlCompletionDelayed=TRUE;
    CHECK(PowerIrp(&FilterDevice,PowerDeviceD3)==STATUS_IO_TIMEOUT);
    CHECK(IoctlOwned && !IoctlDone && !IoctlFrees && IoctlCancels==1);
    CHECK(FilterReferences==1 && LowerReferences==1);
    CHECK(RemoveAcquires==RemoveReleases && !WorkPending);
    if(!IoctlOwned) return;

    Calls=MiniCallCount;
    CHECK(PowerIrp(&FilterDevice,PowerDeviceD3)==STATUS_DEVICE_NOT_READY);
    CHECK(MiniCallCount==Calls && IoctlOwned && !IoctlDone && IoctlCancels==1);
    if(Remove) {
      IRP Irp;
      IO_STACK_LOCATION Stack;
      InitIrp(&Irp,&Stack,IRP_MJ_PNP,IRP_MN_REMOVE_DEVICE);
      CHECK(MtkUfsPowerDispatch(&FilterDevice,&Irp)==STATUS_SUCCESS &&
            Detached && Deleted && IoctlOwned && FilterReferences==1 && LowerReferences==1);
    }
    IoctlIrp.IoStatus.Status=STATUS_CANCELLED;
    CurrentIrql=DISPATCH_LEVEL;
    CompleteMiniportIrp();
    CurrentIrql=PASSIVE_LEVEL;
    CHECK(!IoctlOwned && IoctlFrees==1 && !FilterReferences && !LowerReferences);
    if(!Remove) {
      CHECK(PowerIrp(&FilterDevice,PowerDeviceD3)==STATUS_SUCCESS);
      CHECK(!IoctlOwned && MiniCallCount>Calls && IoctlCancels==1);
    }
  }
}

static NTSTATUS SendUsageNotification(DEVICE_USAGE_NOTIFICATION_TYPE Type,BOOLEAN InPath) {
  IRP Irp; IO_STACK_LOCATION Stack;
  InitIrp(&Irp,&Stack,IRP_MJ_PNP,IRP_MN_DEVICE_USAGE_NOTIFICATION);
  Stack.Parameters.UsageNotification.Type=Type;
  Stack.Parameters.UsageNotification.InPath=InPath;
  return MtkUfsPowerDispatch(&FilterDevice,&Irp);
}

static VOID TestUsageNotificationPowerFlags(VOID) {
  MTK_UFS_POWER_DEVICE *Device;
  ResetModel();
  LowerDevice.Flags=DO_POWER_PAGABLE;
  AddFilter(); Device=FilterDevice.DeviceExtension;
  CHECK(Device->LowerPowerPagable && (FilterDevice.Flags&DO_POWER_PAGABLE));
  UsageReturnStatus=STATUS_PENDING;UsageModifyLowerFlags=TRUE;
  CHECK(SendUsageNotification(DeviceUsageTypePaging,TRUE)==STATUS_SUCCESS);
  CHECK(Device->UsageCount[0]==1U && UsageForwardCount==1U &&
        !(FilterDevice.Flags&DO_POWER_PAGABLE) && !(LowerDevice.Flags&DO_POWER_PAGABLE));
  CHECK(SendUsageNotification(DeviceUsageTypeHibernation,TRUE)==STATUS_SUCCESS);
  CHECK(Device->UsageCount[1]==1U && UsageForwardCount==2U && !(FilterDevice.Flags&DO_POWER_PAGABLE));
  CHECK(SendUsageNotification(DeviceUsageTypePaging,FALSE)==STATUS_SUCCESS);
  CHECK(Device->UsageCount[0]==0U && Device->UsageCount[1]==1U && !(FilterDevice.Flags&DO_POWER_PAGABLE));
  CHECK(SendUsageNotification(DeviceUsageTypeHibernation,FALSE)==STATUS_SUCCESS);
  CHECK(Device->UsageCount[1]==0U && Device->UsageCount[2]==0U &&
        (FilterDevice.Flags&DO_POWER_PAGABLE) && (LowerDevice.Flags&DO_POWER_PAGABLE) &&
        UsageSawLastRemovalPageable);

  ResetModel();LowerDevice.Flags=DO_POWER_PAGABLE;AddFilter();Device=FilterDevice.DeviceExtension;
  UsageCompletionStatus=STATUS_TIMEOUT;
  CHECK(SendUsageNotification(DeviceUsageTypeDumpFile,TRUE)==STATUS_UNSUCCESSFUL);
  CHECK(!Device->UsageCount[2] && (FilterDevice.Flags&DO_POWER_PAGABLE));
  UsageCompletionStatus=STATUS_UNSUCCESSFUL;UsageModifyLowerFlags=TRUE;
  CHECK(SendUsageNotification(DeviceUsageTypeDumpFile,TRUE)==STATUS_UNSUCCESSFUL);
  CHECK(Device->UsageCount[2]==0U && (FilterDevice.Flags&DO_POWER_PAGABLE) &&
        (LowerDevice.Flags&DO_POWER_PAGABLE));

  UsageCompletionStatus=STATUS_SUCCESS;UsageReturnStatus=STATUS_SUCCESS;UsageModifyLowerFlags=TRUE;
  CHECK(SendUsageNotification(DeviceUsageTypePaging,TRUE)==STATUS_SUCCESS);
  CHECK(!(FilterDevice.Flags&DO_POWER_PAGABLE) && Device->UsageCount[0]==1U);
  UsageCompletionStatus=STATUS_UNSUCCESSFUL;UsageModifyLowerFlags=FALSE;
  UsageSawLastRemovalPageable=FALSE;
  CHECK(SendUsageNotification(DeviceUsageTypePaging,FALSE)==STATUS_UNSUCCESSFUL);
  CHECK(UsageSawLastRemovalPageable && Device->UsageCount[0]==1U &&
        !(FilterDevice.Flags&DO_POWER_PAGABLE));

  ResetModel();LowerDevice.Flags=DO_POWER_PAGABLE;AddFilter();Device=FilterDevice.DeviceExtension;
  UsageModifyLowerFlags=FALSE;
  CHECK(SendUsageNotification(DeviceUsageTypePaging,TRUE)==STATUS_SUCCESS);
  LowerDevice.Flags&=~DO_POWER_PAGABLE;
  CHECK(SendUsageNotification(DeviceUsageTypePaging,FALSE)==STATUS_SUCCESS);
  CHECK(!Device->LowerPowerPagable && !(FilterDevice.Flags&DO_POWER_PAGABLE));

  ULONG ForwardedBefore=UsageForwardCount;
  CHECK(SendUsageNotification(DeviceUsageTypeBoot,TRUE)==STATUS_SUCCESS);
  CHECK(UsageForwardCount==ForwardedBefore+1U && Device->UsageCount[0]==0U &&
        Device->UsageCount[1]==0U && Device->UsageCount[2]==0U);
  ResetModel();
}

/* The lower driver holds WAIT_WAKE until it receives REMOVE_DEVICE. */
static VOID TestRemoveDrainsLower(VOID) {
  IRP Wake,Remove;
  IO_STACK_LOCATION WakeStack,RemoveStack;
  ResetModel(); AddFilter();
  InitIrp(&Wake,&WakeStack,IRP_MJ_POWER,IRP_MN_WAIT_WAKE);
  CHECK(MtkUfsPowerDispatch(&FilterDevice,&Wake)==STATUS_PENDING);
  CHECK(WaitWakeIrp==&Wake && RemoveAcquires==1 && !RemoveReleases);
  InitIrp(&Remove,&RemoveStack,IRP_MJ_PNP,IRP_MN_REMOVE_DEVICE);
  CHECK(MtkUfsPowerDispatch(&FilterDevice,&Remove)==STATUS_SUCCESS);
  CHECK(!WaitWakeCompletion && RemoveForwarded && Detached && Deleted && !WaitWakeIrp &&
        Wake.IoStatus.Status==STATUS_CANCELLED && RemoveAcquires==RemoveReleases);
}

static VOID TestRetainedUnlockCleanup(VOID) {
  MTK_UFS_POWER_REQUEST Req;
  IRP Remove; IO_STACK_LOCATION Stack;
  ULONG Before;

  /* Known refusal after a completed operation: report its result, then
   * fail a new entry without reusing the retained lock. */
  ResetModel(); PrmQueryRequest(&Req); PrmRefuseUnlock=2;
  CHECK(MtkUfsPrmInvoke(&Req)==STATUS_SUCCESS && Req.Result==MtkUfsPowerSuccess &&
        mLockState==MtkUfsPrmLockOwned && PrmModuleLockDepth==1 && PrmCallCount==1);
  PrmQueryRequest(&Req);
  CHECK(MtkUfsPrmInvoke(&Req)==STATUS_DEVICE_NOT_READY &&
        PrmLockCount==1 && PrmCallCount==1 && PrmModuleLockDepth==1);
  CHECK(MtkUfsPrmInvoke(&Req)==STATUS_SUCCESS &&
        PrmLockCount==2 && PrmCallCount==2 && PrmUnlockCount==2 && PrmModuleLockDepth==0);

  /* Failed operation quarantines the client; a known retained lock still
   * gets cleaned, not reused, even though no new invocation is allowed. */
  ResetModel(); PrmQueryRequest(&Req);
  PrmInvokeFailure=STATUS_TIMEOUT; PrmRefuseUnlock=1;
  CHECK(MtkUfsPrmInvoke(&Req)==STATUS_UNSUCCESSFUL &&
        mClientState==MtkUfsPrmClientQuarantined && mLockState==MtkUfsPrmLockOwned);
  CHECK(MtkUfsPrmInvoke(&Req)==STATUS_DEVICE_NOT_READY &&
        mLockState==MtkUfsPrmLockNone && !PrmModuleLockDepth &&
        PrmLockCount==1 && PrmCallCount==1 && PrmUnlockCount==1);

  /* REMOVE drains the per-device worker first, then releases only the known
   * retained shared lock; an ordinary unload must not unlock again. */
  ResetModel(); AddFilter(); PrmQueryRequest(&Req); PrmRefuseUnlock=1;
  CHECK(MtkUfsPrmInvoke(&Req)==STATUS_SUCCESS && PrmModuleLockDepth==1);
  InitIrp(&Remove,&Stack,IRP_MJ_PNP,IRP_MN_REMOVE_DEVICE);
  CHECK(MtkUfsPowerDispatch(&FilterDevice,&Remove)==STATUS_SUCCESS &&
        Detached && Deleted && !PrmModuleLockDepth && PrmCallCount==1 && PrmUnlockCount==1);
  MtkUfsPowerUnload(&DriverObject);
  CHECK(PrmUnlockCount==1);

  /* Unload also drains when prior cleanup could not run. Busy cleanup is
   * finite and must not advance the handler while a lock is retained. */
  ResetModel(); PrmQueryRequest(&Req); PrmRefuseUnlock=1;
  CHECK(MtkUfsPrmInvoke(&Req)==STATUS_SUCCESS && PrmModuleLockDepth==1);
  PrmRefuseStatus=STATUS_PRM_CONCURRENT_OPERATION; PrmRefuseUnlock=MAXULONG;
  Before=Delays;
  MtkUfsPrmCleanup();
  CHECK(Delays-Before==50 && PrmModuleLockDepth==1 && PrmCallCount==1 && !PrmUnlockCount);
  PrmRefuseUnlock=0;
  MtkUfsPowerUnload(&DriverObject);
  CHECK(!PrmModuleLockDepth && PrmUnlockCount==1 && PrmCallCount==1);

  /* The unlock may have run even though its status was set to failure.
   * Original firmware reply survives; never unlock a later sibling owner. */
  ResetModel(); AddFilter(); PrmQueryRequest(&Req);
  PrmUnlockDropped=TRUE; PrmUnlockFailure=STATUS_TIMEOUT;
  CHECK(MtkUfsPrmInvoke(&Req)==STATUS_SUCCESS && Req.Result==MtkUfsPowerSuccess &&
        mClientState==MtkUfsPrmClientQuarantined && mLockState==MtkUfsPrmLockUnknown &&
        !PrmModuleLockDepth && PrmUnlockCount==1);
  PrmModuleLockDepth=1; /* sibling acquired after our ambiguous unlock */
  PrmUnlockFailure=STATUS_SUCCESS;
  CHECK(MtkUfsPrmInvoke(&Req)==STATUS_DEVICE_NOT_READY && PrmModuleLockDepth==1);
  InitIrp(&Remove,&Stack,IRP_MJ_PNP,IRP_MN_REMOVE_DEVICE);
  CHECK(MtkUfsPowerDispatch(&FilterDevice,&Remove)==STATUS_SUCCESS);
  MtkUfsPowerUnload(&DriverObject);
  CHECK(PrmModuleLockDepth==1 && PrmUnlockCount==1 && PrmCallCount==1);
  ResetModel();
}

static VOID TestRemoveQueuedPower(VOID) {
  IRP Power,Remove;
  IO_STACK_LOCATION PowerStack,RemoveStack;
  ResetModel(); AddFilter();
  InitIrp(&Power,&PowerStack,IRP_MJ_POWER,IRP_MN_SET_POWER);
  PowerStack.Parameters.Power.Type=DevicePowerState;
  PowerStack.Parameters.Power.State.DeviceState=PowerDeviceD3;
  CHECK(MtkUfsPowerDispatch(&FilterDevice,&Power)==STATUS_PENDING && WorkPending);
  WorkerIrp=&Power;
  InitIrp(&Remove,&RemoveStack,IRP_MJ_PNP,IRP_MN_REMOVE_DEVICE);
  CHECK(MtkUfsPowerDispatch(&FilterDevice,&Remove)==STATUS_SUCCESS);
  CHECK(WorkerCompleted && Power.IoStatus.Status==STATUS_DEVICE_REMOVED &&
        !TraceCount && WorkFreed==1 && !WorkPending && Detached && Deleted);
  WorkerIrp=NULL;
}

static VOID TestPnpLifecycle(VOID) {
  IRP PowerRequest,Irp; IO_STACK_LOCATION PowerStack,Stack; NTSTATUS Status;
  TestUsageNotificationPowerFlags();
  HardwareIdValid=FALSE;
  CHECK(DriverEntry(&DriverObject,NULL)==STATUS_SUCCESS);
  CHECK(DriverExtension.AddDevice(&DriverObject,&PhysicalDevice)==STATUS_NO_SUCH_DEVICE && !FilterDevice.DeviceExtension);
  HardwareIdValid=TRUE; LowerDevice.Flags=DO_POWER_INRUSH; AddFilter();
  CHECK((FilterDevice.Flags&(DO_POWER_INRUSH|DO_POWER_PAGABLE))==DO_POWER_INRUSH);
  InitIrp(&PowerRequest,&PowerStack,IRP_MJ_POWER,IRP_MN_SET_POWER);
  PowerStack.Parameters.Power.Type=DevicePowerState;
  PowerStack.Parameters.Power.State.DeviceState=PowerDeviceD3;
  CHECK(MtkUfsPowerDispatch(&FilterDevice,&PowerRequest)==STATUS_PENDING && WorkPending);
  InitIrp(&Irp,&Stack,IRP_MJ_PNP,IRP_MN_SURPRISE_REMOVAL);
  Status=MtkUfsPowerDispatch(&FilterDevice,&Irp);
  CHECK(Status==STATUS_SUCCESS && ((MTK_UFS_POWER_DEVICE *)FilterDevice.DeviceExtension)->Removing &&
        RemoveAcquires==2 && RemoveReleases==1);
  WorkerIrp=&PowerRequest;
  RunQueuedWork();
  CHECK(PowerRequest.IoStatus.Status==STATUS_SUCCESS && WorkerCompleted && !MiniCallCount && !WorkPending &&
        WorkQueued==1 && WorkFreed==0 && RemoveAcquires==2 && RemoveReleases==2 && CompleteCount==1);
  WorkerIrp=NULL;
  CHECK(PowerIrp(&FilterDevice,PowerDeviceD3)==STATUS_SUCCESS &&
        WorkQueued==1 && WorkFreed==0 && !WorkPending && !MiniCallCount && CompleteCount==1 &&
        RemoveAcquires==3 && RemoveReleases==3 && TraceCount==2);
  InitIrp(&Irp,&Stack,IRP_MJ_PNP,IRP_MN_REMOVE_DEVICE);
  RemovePending=TRUE;
  Status=MtkUfsPowerDispatch(&FilterDevice,&Irp);
  CHECK(Status==STATUS_PENDING && Detached && Deleted && WorkFreed==1U &&
        RemoveAcquires==RemoveReleases);

  ResetModel(); AddFilter();
  CHECK(PowerIrp(&FilterDevice,PowerDeviceD3)==STATUS_SUCCESS &&
        mClientState==MtkUfsPrmClientReady && PrmModuleLockDepth==0 && PrmLockCount==PrmUnlockCount);
  CHECK(TestPrmTryUpdate()==STATUS_SUCCESS);
  InitIrp(&Irp,&Stack,IRP_MJ_PNP,IRP_MN_SURPRISE_REMOVAL);
  Status=MtkUfsPowerDispatch(&FilterDevice,&Irp);
  CHECK(Status==STATUS_SUCCESS && ((MTK_UFS_POWER_DEVICE *)FilterDevice.DeviceExtension)->Removing &&
        mClientState==MtkUfsPrmClientReady && PrmModuleLockDepth==0 && PrmLockCount==PrmUnlockCount);
  InitIrp(&Irp,&Stack,IRP_MJ_CLEANUP,0);
  CHECK(MtkUfsPowerDispatch(&FilterDevice,&Irp)==STATUS_SUCCESS);
  InitIrp(&Irp,&Stack,IRP_MJ_CLOSE,0);
  CHECK(MtkUfsPowerDispatch(&FilterDevice,&Irp)==STATUS_SUCCESS);
  InitIrp(&Irp,&Stack,IRP_MJ_PNP,IRP_MN_REMOVE_DEVICE);
  Status=MtkUfsPowerDispatch(&FilterDevice,&Irp);
  CHECK(Status==STATUS_SUCCESS && Detached && Deleted && mClientState==MtkUfsPrmClientReady &&
        PrmModuleLockDepth==0 && PrmLockCount==PrmUnlockCount && TestPrmTryUpdate()==STATUS_SUCCESS);
}

static VOID TestOfflinePowerDiagnostics(VOID) {
  ResetModel(); AddFilter();
  CHECK(PowerIrp(&FilterDevice,PowerDeviceD3)==STATUS_SUCCESS && ErrorWrites==0);
  LowerPowerStatus=STATUS_IO_DEVICE_ERROR;
  CHECK(PowerIrp(&FilterDevice,PowerDeviceD0)==STATUS_IO_DEVICE_ERROR && ErrorWrites==1 &&
        LastError.Sequence==2 && LastError.TargetState==PowerDeviceD0 && (LastError.Flags&8) &&
        (LastError.Seen&(1U<<UfsDiagLowerPower)) &&
        LastError.Slot[UfsDiagLowerPower].Detail==3 &&
        LastError.Slot[UfsDiagLowerPower].Raw==(ULONG)STATUS_IO_DEVICE_ERROR);
  for(ULONG N=0;N<UFS_DIAG_BUDGET+2;++N)
    CHECK(PowerIrp(&FilterDevice,PowerDeviceD0)==STATUS_DEVICE_NOT_READY);
  CHECK(ErrorAttempts==UFS_DIAG_BUDGET && ErrorWrites==UFS_DIAG_BUDGET);
  ResetModel(); AddFilter();
  PrmEfiFailure=TRUE;
  CHECK(PowerIrp(&FilterDevice,PowerDeviceD3)!=STATUS_SUCCESS && ErrorWrites==1 &&
        (LastError.Seen&(1U<<UfsDiagPrm)) &&
        LastError.Slot[UfsDiagPrm].Raw==MAXULONG &&
        LastError.Slot[UfsDiagPrm].Detail==MtkUfsPowerQuery);
  ResetModel(); AddFilter();
  ErrorAllocFail=TRUE;
  LowerPowerStatus=STATUS_IO_DEVICE_ERROR;
  CHECK(PowerIrp(&FilterDevice,PowerDeviceD3)==STATUS_IO_DEVICE_ERROR && ErrorAttempts==1 && !ErrorWrites);
}

ULONG TestMain(VOID) {
  MtkUfsPowerAssertionCount=0; Checks=0; FailureLine=0;
  TestOfflinePowerDiagnostics();
  TestRemoveDrainsLower();
  TestRemoveQueuedPower();
  TestRetainedUnlockCleanup();
  TestMiniportDeadline();
  TestRemoveDuringWait();
  ResetModel(); TestPrmClient();
  ResetModel(); TimersAllocated=TimersDeleted=TimerSets=Delays=0; TestPowerTransitions();
  /* Every pause between power steps was a high-resolution 1 ms timer, each
   * allocated timer was deleted, and the tick-rounded delay was not used. */
  CHECK(TimerSets>0 && TimersAllocated>0 && TimersAllocated==TimersDeleted && !Delays);
  /* No high-resolution timer: the same transitions on KeDelayExecutionThread. */
  ResetModel(); TimerAllocFail=TRUE; TimersAllocated=TimersDeleted=TimerSets=Delays=0; TestPowerTransitions();
  CHECK(!TimerSets && !TimersAllocated && !TimersDeleted && Delays>0);
  TimerAllocFail=FALSE;
  ResetModel(); TestFailureBoundaries();
  TestHibernation();
  ResetModel(); TestPrmBusyRetried();
  ResetModel(); TestPrmNotRun();
  TestD3PassThrough();
  ResetModel(); TestPowerWorkAdmission();
  ResetModel(); TestPowerWorkAllocationFailures();
  ResetModel(); TestMalformedEndpointReplies();
  TestLateMiniportTimeout();
  ResetModel(); TestPnpLifecycle();
  ResetModel(); TestPrmUnlockFailureQuarantine(STATUS_PENDING,STATUS_UNSUCCESSFUL);
  ResetModel(); TestPrmUnlockFailureQuarantine(STATUS_DEVICE_BUSY,STATUS_DEVICE_BUSY);
  ResetModel(); TestPrmInvokeQuarantine(STATUS_DEVICE_BUSY,FALSE);
  ResetModel(); TestPrmInvokeQuarantine(STATUS_RETRY,FALSE);
  ResetModel(); TestPrmInvokeQuarantine(STATUS_TIMEOUT,FALSE);
  ResetModel(); TestPrmInvokeQuarantine(STATUS_PENDING,FALSE);
  ResetModel(); TestPrmInvokeQuarantine(STATUS_SUCCESS,TRUE);
  return FailureLine;
}

static NTSTATUS TestIoCreateDevice(PDRIVER_OBJECT Driver,ULONG ExtensionSize,PUNICODE_STRING Name,
                                   DEVICE_TYPE Type,ULONG Characteristics,BOOLEAN Exclusive,
                                   PDEVICE_OBJECT *DeviceObject) {
  CHECK(Driver==&DriverObject && ExtensionSize<=sizeof(DeviceExtensionBuffer) &&
        Name==NULL && Type==PhysicalDevice.DeviceType && (Characteristics&FILE_DEVICE_SECURE_OPEN) && !Exclusive);
  RtlZeroMemory(&FilterDevice,sizeof(FilterDevice));
  RtlZeroMemory(DeviceExtensionBuffer,sizeof(DeviceExtensionBuffer));
  FilterDevice.DeviceType=Type; FilterDevice.DeviceExtension=DeviceExtensionBuffer;
  *DeviceObject=&FilterDevice; return STATUS_SUCCESS;
}

static NTSTATUS TestIoAttachDeviceToDeviceStackSafe(PDEVICE_OBJECT Source,PDEVICE_OBJECT Target,
                                                    PDEVICE_OBJECT *AttachedTo) {
  CHECK(Source==&FilterDevice && Target==&PhysicalDevice);
  *AttachedTo=&LowerDevice; return STATUS_SUCCESS;
}

static NTSTATUS TestIoGetDeviceProperty(PDEVICE_OBJECT Pdo,DEVICE_REGISTRY_PROPERTY Property,
                                        ULONG Length,PVOID Buffer,PULONG Bytes) {
  static const WCHAR ValidId[]=L"ACPI\\HANA678B\0";
  static const WCHAR OtherId[]=L"ACPI\\OTHER0000\0";
  const WCHAR *Id=HardwareIdValid?ValidId:OtherId;
  ULONG Size=(ULONG)(HardwareIdValid?sizeof(ValidId):sizeof(OtherId));
  CHECK(Pdo==&PhysicalDevice && Property==DevicePropertyHardwareID && Length>=Size);
  RtlCopyMemory(Buffer,Id,Size); *Bytes=Size; return STATUS_SUCCESS;
}

static VOID TestIoDeleteDevice(PDEVICE_OBJECT Device) {
  MTK_UFS_POWER_DEVICE *Extension=Device?Device->DeviceExtension:NULL;
  CHECK(Device==&FilterDevice && CurrentIrql==PASSIVE_LEVEL &&
        (Detached || (Extension && Extension->Lower==NULL)));
  Deleted=TRUE;
}
static VOID TestIoDetachDevice(PDEVICE_OBJECT Lower) {
  CHECK(Lower==&LowerDevice && CurrentIrql==PASSIVE_LEVEL && RemoveForwarded);
  CHECK(!SavedCompletion || (IoctlOwned && !IoctlDone));
  Detached=TRUE;
}
static NTSTATUS TestIoAcquireRemoveLock(PIO_REMOVE_LOCK Lock,PVOID Tag) {
  UNREFERENCED_PARAMETER(Lock); UNREFERENCED_PARAMETER(Tag); RemoveAcquires++; return STATUS_SUCCESS;
}
static VOID TestIoInitializeRemoveLock(PIO_REMOVE_LOCK Lock,ULONG Tag,ULONG MaxLockedMinutes,ULONG HighWatermark) {
  CHECK(Lock!=NULL && Tag==UFS_POWER_TAG && !MaxLockedMinutes && !HighWatermark);
}
static VOID TestIoReleaseRemoveLock(PIO_REMOVE_LOCK Lock,PVOID Tag) {
  UNREFERENCED_PARAMETER(Lock);
  if(Tag==WorkerIrp) CHECK(WorkerCompleted);
  RemoveReleases++;
}
static VOID TestIoReleaseRemoveLockAndWait(PIO_REMOVE_LOCK Lock,PVOID Tag) {
  UNREFERENCED_PARAMETER(Lock); UNREFERENCED_PARAMETER(Tag);
  /* A real wait here could never finish if REMOVE is still above the port. */
  CHECK(RemoveForwarded && !WaitWakeIrp && !Detached && !Deleted);
  if(WorkPending) RunQueuedWork();
  RemoveReleases++;
  CHECK(RemoveAcquires==RemoveReleases);
}
static PVOID TestExAllocatePool2(POOL_FLAGS Flags,SIZE_T Bytes,ULONG Tag) {
  CHECK(Flags==POOL_FLAG_NON_PAGED && Bytes<=sizeof(MockPool) && Tag==UFS_POWER_TAG);
  if(PoolAllocationFails) return NULL;
  if(MockPoolState) return NULL; MockPoolState=1; RtlZeroMemory(MockPool,sizeof(MockPool)); return MockPool;
}
static VOID TestExFreePoolWithTag(PVOID Pool,ULONG Tag) {
  CHECK(Pool==MockPool && Tag==UFS_POWER_TAG); MockPoolState=0;
}
static PIO_WORKITEM TestIoAllocateWorkItem(PDEVICE_OBJECT Device) {
  CHECK(Device==&FilterDevice);
  if(WorkItemAllocationFails) return NULL;
  return (PIO_WORKITEM)DummyWorkItemBuffer;
}
static VOID TestIoFreeWorkItem(PIO_WORKITEM WorkItem) { CHECK(WorkItem==(PIO_WORKITEM)DummyWorkItemBuffer); WorkFreed++; }
static VOID TestIoQueueWorkItem(PIO_WORKITEM WorkItem,PIO_WORKITEM_ROUTINE Routine,
                               WORK_QUEUE_TYPE QueueType,PVOID Context) {
  CHECK(WorkItem==(PIO_WORKITEM)DummyWorkItemBuffer && Routine==MtkUfsPowerWorker && QueueType==DelayedWorkQueue && Context==FilterDevice.DeviceExtension && !WorkPending);
  WorkPending=TRUE; WorkQueued++; QueuedWorkRoutine=Routine; QueuedWorkContext=Context;
  QueuedWorkDevice=&FilterDevice;
}
static PIRP TestIoAllocateIrp(CCHAR StackSize,BOOLEAN ChargeQuota) {
  CHECK(StackSize==LowerDevice.StackSize && StackSize==1 && !ChargeQuota && !IoctlOwned);
  RtlZeroMemory(&IoctlIrp,sizeof(IoctlIrp)); RtlZeroMemory(&IoctlStack,sizeof(IoctlStack));
  IoctlIrp.Tail.Overlay.CurrentStackLocation=&IoctlStack+1;
  IoctlOwned=TRUE; IoctlDone=IoctlDispatched=FALSE;
  return &IoctlIrp;
}

static VOID TestIoFreeIrp(PIRP Irp) {
  CHECK(Irp==&IoctlIrp && IoctlOwned && (IoctlDone || !IoctlDispatched) && !SavedCompletion);
  IoctlOwned=FALSE;
  IoctlFrees++;
}

static VOID TestIoSkipCurrentIrpStackLocation(PIRP Irp) {
  CHECK(TestGetStack(Irp)->MajorFunction==IRP_MJ_PNP &&
        TestGetStack(Irp)->MinorFunction==IRP_MN_REMOVE_DEVICE);
  CHECK(!SavedCompletion || (IoctlOwned && !IoctlDone));
}

static VOID SetMiniResponse(UFS_POWER_WIRE_BUFFER *Wire,MTK_UFS_POWER_REQUEST *Request,ULONG Result) {
  Request->Result=Result; Request->State=MiniState; Request->Generation=MiniGeneration;
  Request->Flags=MiniFlags; Request->Capabilities=MTK_UFS_POWER_CAP_PROGRESS;
  Wire->Header.ReturnCode=Result;
}

static VOID ProcessMiniRequest(UFS_POWER_WIRE_BUFFER *Wire) {
  MTK_UFS_POWER_REQUEST Request;
  ULONG Result=MtkUfsPowerSuccess;
  RtlCopyMemory(&Request,Wire->RequestBytes,sizeof(Request));
  MiniCallCount++; TRACE_PUSH(10+Request.Operation);
  if(Request.Operation==MtkUfsMiniPowerQuery) {
    if(Request.Generation) Result=MtkUfsPowerInvalid;
    else if(MiniFailureOperation==MtkUfsMiniPowerQuery) Result=MtkUfsPowerIoError;
    SetMiniResponse(Wire,&Request,Result);
  } else if(Request.Operation==MtkUfsMiniPowerPrepareDevice ||
            Request.Operation==MtkUfsMiniPowerStopHost ||
            Request.Operation==MtkUfsMiniPowerRestartHost) {
    if(Request.Operation==MiniFailureOperation) {
      MiniPending=FALSE; MiniState=MtkUfsMiniPowerFault;
      Request.Result=MtkUfsPowerIoError; Request.State=MtkUfsMiniPowerFault;
      Request.Generation=MiniGeneration; Request.Flags=MiniFlags;
      Request.Capabilities=MTK_UFS_POWER_CAP_PROGRESS; Wire->Header.ReturnCode=Request.Result;
    } else if(MiniPending && Request.Operation==MiniPendingOperation &&
              Request.Generation==MiniGeneration) {
      MiniPending=FALSE;
      if(Request.Operation==MtkUfsMiniPowerPrepareDevice) {
        MiniState=MtkUfsMiniPowerDevicePrepared; MiniFlags=MTK_UFS_POWER_DEVICE_DOWN_ACKED;
        MiniPrepareCount++; TRACE_PUSH(TRACE_MINI_PREPARE);
      } else if(Request.Operation==MtkUfsMiniPowerStopHost) {
        MiniState=MtkUfsMiniPowerHostStopped; MiniHceLive=FALSE;
        MiniStopCount++; TRACE_PUSH(TRACE_MINI_STOP);
        if(MiniTimeoutStop) { MiniTimeoutStop=FALSE; IoctlCompletionStatus=STATUS_TIMEOUT; }
      } else {
        MiniState=MtkUfsMiniPowerActive; MiniFlags=0; MiniHceLive=TRUE;
        MiniRestartCount++; TRACE_PUSH(TRACE_MINI_RESTART);
      }
      SetMiniResponse(Wire,&Request,MtkUfsPowerSuccess);
    } else if(!MiniPending && Request.Generation==MiniGeneration) {
      if((Request.Operation==MtkUfsMiniPowerPrepareDevice && MiniState!=MtkUfsMiniPowerActive) ||
         (Request.Operation==MtkUfsMiniPowerStopHost &&
          (MiniState!=MtkUfsMiniPowerDevicePrepared || MiniFlags!=MTK_UFS_POWER_DEVICE_DOWN_ACKED)) ||
         (Request.Operation==MtkUfsMiniPowerRestartHost &&
          !((MiniState==MtkUfsMiniPowerHostStopped && MiniHceLive &&
             PrmState==MtkUfsPowerActive && MiniFlags==MTK_UFS_POWER_DEVICE_DOWN_ACKED) ||
            (MiniState==MtkUfsMiniPowerDevicePrepared && MiniHceLive &&
             PrmState==MtkUfsPowerActive && MiniFlags==MTK_UFS_POWER_DEVICE_DOWN_ACKED)))) {
        SetMiniResponse(Wire,&Request,MtkUfsPowerWrongState);
      } else {
        MiniPending=TRUE; MiniPendingOperation=Request.Operation; MiniOperationAccepted=TRUE;
        MiniPendingLiveResume=(BOOLEAN)(Request.Operation==MtkUfsMiniPowerRestartHost &&
          MiniState==MtkUfsMiniPowerDevicePrepared && MiniHceLive);
        if(Request.Operation==MtkUfsMiniPowerRestartHost) {
          if(MiniPendingLiveResume) MiniLiveResumeCount++; else MiniNopCount++;
        }
        MiniGeneration++;
        MiniState=Request.Operation==MtkUfsMiniPowerPrepareDevice?MtkUfsMiniPowerDevicePreparing:
          (Request.Operation==MtkUfsMiniPowerStopHost?MtkUfsMiniPowerHostStopping:MtkUfsMiniPowerHostRestarting);
        Request.Generation=MiniGeneration;
        Request.State=MiniState; Request.Flags=MiniFlags;
        Request.Capabilities=MTK_UFS_POWER_CAP_PROGRESS; Request.Result=MtkUfsPowerInProgress;
        Wire->Header.ReturnCode=Request.Result;
      }
    } else {
      SetMiniResponse(Wire,&Request,Request.Generation!=MiniGeneration?
        MtkUfsPowerStaleGeneration:MtkUfsPowerBusy);
    }
  } else {
    SetMiniResponse(Wire,&Request,MtkUfsPowerUnsupported);
  }
  if(MalformedMiniResponse) {
    switch(MalformedMiniResponse) {
    case 1: Wire->Header.ReturnCode^=1; break;
    case 2: Request.Operation++; RtlCopyMemory(Wire->RequestBytes,&Request,sizeof(Request)); break;
    case 3: Request.Reserved[0]=1; RtlCopyMemory(Wire->RequestBytes,&Request,sizeof(Request)); break;
    case 4: Request.Flags|=0x80000000U; RtlCopyMemory(Wire->RequestBytes,&Request,sizeof(Request)); break;
    case 5: Request.State=0; RtlCopyMemory(Wire->RequestBytes,&Request,sizeof(Request)); break;
    default: break;
    }
    MalformedMiniResponse=0;
  } else RtlCopyMemory(Wire->RequestBytes,&Request,sizeof(Request));
}

static VOID CompleteMiniportIrp(VOID) {
  PIO_COMPLETION_ROUTINE Routine=SavedCompletion;
  PVOID Context=SavedCompletionContext;
  CHECK(IoctlOwned && !IoctlDone && IoctlDispatched && Routine==MtkUfsMiniportComplete);
  SavedCompletion=NULL; SavedCompletionContext=NULL;
  IoctlDone=TRUE;
  if(Routine) CHECK(Routine(&LowerDevice,&IoctlIrp,Context)==STATUS_MORE_PROCESSING_REQUIRED);
}

static NTSTATUS TestIoCallDriver(PDEVICE_OBJECT Device,PIRP Irp) {
  CHECK(Device==&LowerDevice);
  if(Irp==&IoctlIrp) {
    UFS_POWER_WIRE_BUFFER *Wire=Irp->AssociatedIrp.SystemBuffer;
    NTSTATUS ReturnStatus=SlowMiniport?STATUS_PENDING:IoctlReturnStatus;
    MTK_UFS_POWER_DEVICE *Extension=FilterDevice.DeviceExtension;
    CHECK(IoctlOwned && !IoctlDispatched && Wire==&Extension->MiniportBuffer &&
          Extension->MiniportIrp==Irp && FilterReferences>=1 && LowerReferences>=1 &&
          !Irp->Tail.Overlay.Thread && Irp->Flags==IRP_BUFFERED_IO);
    IoctlDispatched=TRUE;
    CHECK(IoctlStack.MajorFunction==IRP_MJ_DEVICE_CONTROL &&
          IoctlStack.Parameters.DeviceIoControl.IoControlCode==IOCTL_SCSI_MINIPORT &&
          IoctlStack.Parameters.DeviceIoControl.InputBufferLength==sizeof(*Wire) &&
          IoctlStack.Parameters.DeviceIoControl.OutputBufferLength==sizeof(*Wire));
    ProcessMiniRequest(Wire);
    Irp->IoStatus.Status=IoctlCompletionStatus; Irp->IoStatus.Information=sizeof(*Wire);
    if(MalformedMiniInformation) {
      Irp->IoStatus.Information--; MalformedMiniInformation=0;
    }
    IoctlReturnStatus=IoctlCompletionStatus=STATUS_SUCCESS;
    if(ReturnStatus!=STATUS_PENDING) CompleteMiniportIrp();
    return ReturnStatus;
  }
  if(TestGetStack(Irp)->MinorFunction==IRP_MN_REMOVE_DEVICE) {
    CHECK(CurrentIrql==PASSIVE_LEVEL && !Detached && !Deleted);
    CHECK(!SavedCompletion || (IoctlOwned && !IoctlDone));
    RemoveForwarded=TRUE;
    if(WaitWakeIrp) {
      WaitWakeIrp->IoStatus.Status=STATUS_CANCELLED;
      CHECK(WaitWakeCompletion(Device,WaitWakeIrp,WaitWakeContext)==STATUS_CONTINUE_COMPLETION);
      WaitWakeIrp=NULL; WaitWakeCompletion=NULL; WaitWakeContext=NULL;
    }
    return RemovePending?STATUS_PENDING:STATUS_SUCCESS;
  }
  if(TestGetStack(Irp)->MajorFunction==IRP_MJ_PNP &&
     TestGetStack(Irp)->MinorFunction==IRP_MN_DEVICE_USAGE_NOTIFICATION) {
    PIO_STACK_LOCATION Stack=TestGetStack(Irp);
    CHECK(CurrentIrql==PASSIVE_LEVEL && SavedCompletion!=NULL && !Deleted);
    CHECK((Stack->Parameters.UsageNotification.Type>=DeviceUsageTypePaging &&
           Stack->Parameters.UsageNotification.Type<=DeviceUsageTypeDumpFile) ||
          Stack->Parameters.UsageNotification.Type==DeviceUsageTypeBoot);
    if(!Stack->Parameters.UsageNotification.InPath &&
       MtkUfsUsageTotal((MTK_UFS_POWER_DEVICE *)FilterDevice.DeviceExtension)==1U &&
       ((MTK_UFS_POWER_DEVICE *)FilterDevice.DeviceExtension)->LowerPowerPagable) {
      CHECK((FilterDevice.Flags&DO_POWER_PAGABLE)!=0);
      UsageSawLastRemovalPageable=TRUE;
    }
    if(NT_SUCCESS(UsageCompletionStatus) && UsageModifyLowerFlags) {
      if(Stack->Parameters.UsageNotification.InPath) LowerDevice.Flags&=~DO_POWER_PAGABLE;
      else LowerDevice.Flags|=DO_POWER_PAGABLE;
    }
    Irp->IoStatus.Status=UsageCompletionStatus;
    if(UsageReturnStatus==STATUS_PENDING) Irp->PendingReturned=TRUE;
    PIO_COMPLETION_ROUTINE Routine=SavedCompletion;PVOID Context=SavedCompletionContext;
    SavedCompletion=NULL;SavedCompletionContext=NULL;
    NTSTATUS CompletionStatus=Routine(Device,Irp,Context);
    CHECK(CompletionStatus==(Stack->Parameters.UsageNotification.Type==DeviceUsageTypeBoot?
          STATUS_CONTINUE_COMPLETION:STATUS_MORE_PROCESSING_REQUIRED));
    UsageForwardCount++;
    return UsageReturnStatus;
  }
  Irp->IoStatus.Status=STATUS_SUCCESS;
  if(SavedCompletion) {
    PIO_COMPLETION_ROUTINE Routine=SavedCompletion; PVOID Context=SavedCompletionContext;
    SavedCompletion=NULL; SavedCompletionContext=NULL;
    (void)Routine(Device,Irp,Context);
  }
  return STATUS_SUCCESS;
}
static BOOLEAN TestIoCancelIrp(PIRP Irp) {
  CHECK(Irp==&IoctlIrp && IoctlOwned && !IoctlDone && !MiniportLockHeld);
  IoctlCancels++;
  if(CompleteOnCancel) {
    Irp->IoStatus.Status=STATUS_CANCELLED;
    CompleteMiniportIrp();
    return TRUE;
  }
  return FALSE;
}

static NTSTATUS TestPoCallDriver(PDEVICE_OBJECT Device,PIRP Irp) {
  PIO_STACK_LOCATION Stack=TestGetStack(Irp);
  CHECK(Device==&LowerDevice && !RemoveForwarded);
  if(Stack->MinorFunction==IRP_MN_SET_POWER && Stack->Parameters.Power.Type==DevicePowerState) {
    LowerSetPowerCalls++;
    PowerAtLowerCall=PublishedPower;
  }
  if(Stack->MinorFunction==IRP_MN_WAIT_WAKE) {
    WaitWakeIrp=Irp; WaitWakeCompletion=SavedCompletion; WaitWakeContext=SavedCompletionContext;
    SavedCompletion=NULL; SavedCompletionContext=NULL;
    Irp->PendingReturned=TRUE;
    return STATUS_PENDING;
  }
  TRACE_PUSH(TRACE_LOWER_POWER);
  Irp->IoStatus.Status=LowerPowerStatus;
  if(SavedCompletion) {
    PIO_COMPLETION_ROUTINE Routine=SavedCompletion; PVOID Context=SavedCompletionContext;
    SavedCompletion=NULL; SavedCompletionContext=NULL;
    (void)Routine(Device,Irp,Context);
  }
  return LowerPowerReturnStatus;
}

static VOID TestIoCopyCurrentIrpStackLocationToNext(PIRP Irp) { CHECK(Irp!=NULL); }
static VOID TestIoSetCompletionRoutine(PIRP Irp,PIO_COMPLETION_ROUTINE Routine,PVOID Context,
                                       BOOLEAN Success,BOOLEAN Error,BOOLEAN Cancel) {
  CHECK(Irp && Routine && Success && Error && Cancel && !SavedCompletion);
  SavedCompletion=Routine; SavedCompletionContext=Context;
}
static NTSTATUS TestIoSetCompletionRoutineEx(PDEVICE_OBJECT Owner,PIRP Irp,PIO_COMPLETION_ROUTINE Routine,
                                             PVOID Context,BOOLEAN Success,BOOLEAN Error,BOOLEAN Cancel) {
  CHECK(Owner==&FilterDevice && Irp==&IoctlIrp && Routine==MtkUfsMiniportComplete &&
        Context==FilterDevice.DeviceExtension);
  if(IoctlRegistrationStatus==STATUS_SUCCESS)
    TestIoSetCompletionRoutine(Irp,Routine,Context,Success,Error,Cancel);
  return IoctlRegistrationStatus;
}
static VOID TestObReference(PVOID Object) {
  CHECK(Object==&FilterDevice || Object==&LowerDevice);
  if(Object==&FilterDevice) FilterReferences++;
  if(Object==&LowerDevice) LowerReferences++;
}
static VOID TestObDereference(PVOID Object) {
  CHECK(Object==&FilterDevice || Object==&LowerDevice);
  if(Object==&FilterDevice) { CHECK(FilterReferences!=0); FilterReferences--; }
  if(Object==&LowerDevice) { CHECK(LowerReferences!=0); LowerReferences--; }
}
static ULONG TestKeGetCurrentIrql(VOID) { return (ULONG)CurrentIrql; }
static VOID TestKeInitializeSpinLock(PKSPIN_LOCK Lock) { CHECK(Lock!=NULL && !MiniportLockHeld); }
static VOID TestKeAcquireSpinLock(PKSPIN_LOCK Lock,PKIRQL Irql) {
  CHECK(Lock!=NULL && Irql!=NULL && !MiniportLockHeld && CurrentIrql<=DISPATCH_LEVEL);
  *Irql=(KIRQL)CurrentIrql; CurrentIrql=DISPATCH_LEVEL; MiniportLockHeld=TRUE;
}
static VOID TestKeReleaseSpinLock(PKSPIN_LOCK Lock,KIRQL Irql) {
  CHECK(Lock!=NULL && MiniportLockHeld && CurrentIrql==DISPATCH_LEVEL);
  MiniportLockHeld=FALSE; CurrentIrql=Irql;
}
static VOID TestKeInitializeEvent(PKEVENT Event,EVENT_TYPE Type,BOOLEAN State) {
  UNREFERENCED_PARAMETER(Type); Event->Header.SignalState=State;
}
static VOID TestKeClearEvent(PKEVENT Event) { Event->Header.SignalState=0; }
static LONG TestKeReadStateEvent(PKEVENT Event) { return Event->Header.SignalState; }
static VOID TestKeInitializeMutex(PRKMUTEX Mutex,ULONG Level) {
  CHECK(Mutex!=NULL && Level==0);
}
static LONG TestKeReleaseMutex(PRKMUTEX Mutex,BOOLEAN Wait) {
  CHECK(Mutex!=NULL && !Wait);return 0;
}
static LONG TestKeSetEvent(PRKEVENT Event,KPRIORITY Increment,BOOLEAN Wait) {
  UNREFERENCED_PARAMETER(Increment); CHECK(!Wait);
  Event->Header.SignalState=1;
  return 1;
}
static NTSTATUS TestKeWaitForSingleObject(PVOID Object,KWAIT_REASON Reason,KPROCESSOR_MODE Mode,
                                          BOOLEAN Alertable,PLARGE_INTEGER Timeout) {
  CHECK(Object && Reason==Executive && Mode==KernelMode && !Alertable && CurrentIrql==PASSIVE_LEVEL);
  CHECK(!Timeout);
  return STATUS_SUCCESS;
}
static NTSTATUS TestKeWaitForMultipleObjects(ULONG Count,PVOID *Objects,WAIT_TYPE Type,
    KWAIT_REASON Reason,KPROCESSOR_MODE Mode,BOOLEAN Alertable,PLARGE_INTEGER Timeout,PKWAIT_BLOCK Blocks) {
  MTK_UFS_POWER_DEVICE *Device=FilterDevice.DeviceExtension;
  CHECK(Count==2 && Type==WaitAny && Reason==Executive && Mode==KernelMode &&
        !Alertable && CurrentIrql==PASSIVE_LEVEL && !Blocks && IoctlOwned && !IoctlDone);
  CHECK(Objects[0]==&Device->MiniportDone && Objects[1]==&Device->RemovalStarted);
  CHECK(Timeout && Timeout->QuadPart<0);
  if(RemoveWhileWaiting) {
    IRP Surprise; IO_STACK_LOCATION Stack;
    PIO_COMPLETION_ROUTINE Saved=SavedCompletion;
    PVOID Context=SavedCompletionContext;
    SavedCompletion=NULL; SavedCompletionContext=NULL;
    InitIrp(&Surprise,&Stack,IRP_MJ_PNP,IRP_MN_SURPRISE_REMOVAL);
    CHECK(MtkUfsPowerDispatch(&FilterDevice,&Surprise)==STATUS_SUCCESS);
    SavedCompletion=Saved; SavedCompletionContext=Context;
    CHECK(KeReadStateEvent(Objects[1]) && !KeReadStateEvent(Objects[0]));
    return STATUS_WAIT_1;
  }
  if(SlowMiniport) {
    ULONGLONG Delay=200000000ULL;
    BOOLEAN Expired=(BOOLEAN)((ULONGLONG)-Timeout->QuadPart<Delay);
    FakeTime+=Expired?(ULONGLONG)-Timeout->QuadPart:Delay;
    CompleteMiniportIrp();
    return Expired?STATUS_TIMEOUT:STATUS_SUCCESS;
  }
  if(IoctlTimeout) {
    IoctlTimeout=FALSE;
    if(!IoctlCompletionDelayed) CompleteMiniportIrp();
    return STATUS_TIMEOUT;
  }
  CompleteMiniportIrp();
  return STATUS_SUCCESS;
}
/* The 1 ms pause between power steps: a high-resolution timer whose
 * callback runs at once and advances the fake clock by exactly the pause;
 * TimerAllocFail exercises the KeDelayExecutionThread fallback. */
static PEX_TIMER TestExAllocateTimer(PEXT_CALLBACK Callback,PVOID Context,ULONG Attributes) {
  CHECK(Callback && Context && Attributes==EX_TIMER_HIGH_RESOLUTION && CurrentIrql==PASSIVE_LEVEL);
  if(TimerAllocFail) return NULL;
  TimerCallback=Callback; TimerContext=Context; TimersAllocated++;
  return (PEX_TIMER)&TimerToken;
}
static BOOLEAN TestExSetTimer(PEX_TIMER Timer,LONGLONG DueTime,LONGLONG Period,PEXT_SET_PARAMETERS Parameters) {
  CHECK(Timer==(PEX_TIMER)&TimerToken && DueTime==-10000 && !Period && !Parameters);
  TimerSets++; FakeTime+=(ULONGLONG)(-DueTime);
  TimerCallback(Timer,TimerContext);
  return FALSE;
}
static BOOLEAN TestExDeleteTimer(PEX_TIMER Timer,BOOLEAN Cancel,BOOLEAN Wait,PEXT_DELETE_PARAMETERS Parameters) {
  CHECK(Timer==(PEX_TIMER)&TimerToken && Cancel && Wait && !Parameters && CurrentIrql==PASSIVE_LEVEL);
  TimersDeleted++;
  return FALSE;
}
static NTSTATUS TestKeDelayExecutionThread(KPROCESSOR_MODE Mode,BOOLEAN Alertable,PLARGE_INTEGER Interval) {
  Delays++;
  CHECK(Mode==KernelMode && !Alertable && CurrentIrql<=APC_LEVEL);
  if(Interval) LastDelay=Interval->QuadPart;
  if(Interval && Interval->QuadPart<0) FakeTime+=(ULONGLONG)(-Interval->QuadPart);
  return STATUS_SUCCESS;
}
static ULONGLONG TestKeQueryInterruptTime(VOID) { return FakeTime; }
static ULONGLONG TestKeQueryInterruptTimePrecise(PULONG64 Counter) {
  CHECK(Counter!=NULL);
  if(Counter) *Counter=FakeTime;
  return FakeTime;
}
static VOID TestIoCompleteRequest(PIRP Irp,CCHAR PriorityBoost) {
  UNREFERENCED_PARAMETER(PriorityBoost); CHECK(Irp!=NULL); CompleteCount++;
  if(Irp==WorkerIrp) WorkerCompleted=TRUE;
}
static VOID TestIoMarkIrpPending(PIRP Irp) { CHECK(Irp!=NULL); Irp->PendingReturned=TRUE; }
static POWER_STATE TestPoSetPowerState(PDEVICE_OBJECT Device,POWER_STATE_TYPE Type,POWER_STATE State) {
  POWER_STATE Previous;
  CHECK(Device==&FilterDevice && Type==DevicePowerState);
  Previous.DeviceState=PublishedPower;
  PublishedPower=State.DeviceState;
  PowerPublishCalls++;
  return Previous;
}

static BOOLEAN PrmRefuse(ULONG *Count) {
  if(!*Count) return FALSE;
  if(*Count!=MAXULONG) (*Count)--;
  PrmRefusals++;
  return TRUE;
}
static NTSTATUS TestPrmLock(LPGUID Guid) {
  if(PrmRefuse(&PrmRefuseLock)) return PrmRefuseStatus;
  UNREFERENCED_PARAMETER(Guid); TRACE_PUSH(1); PrmLockCount++;
  if(PrmLockFailure!=STATUS_SUCCESS) return PrmLockFailure;
  if(PrmModuleLockDepth!=0) return STATUS_DEVICE_BUSY;
  PrmModuleLockDepth=1; return STATUS_SUCCESS;
}
static NTSTATUS TestPrmUnlock(LPGUID Guid) {
  if(PrmRefuse(&PrmRefuseUnlock)) return PrmRefuseStatus;
  UNREFERENCED_PARAMETER(Guid); TRACE_PUSH(4); PrmUnlockCount++;
  if(PrmUnlockFailure!=STATUS_SUCCESS) {
    if(PrmUnlockDropped) PrmModuleLockDepth=0;
    return PrmUnlockFailure;
  }
  if(PrmModuleLockDepth!=1) return STATUS_INVALID_DEVICE_STATE;
  PrmModuleLockDepth=0; return STATUS_SUCCESS;
}
static NTSTATUS TestPrmQueryHandler(LPGUID Guid,PBOOLEAN Found) {
  if(PrmRefuse(&PrmRefuseQuery)) return PrmRefuseStatus;
  UNREFERENCED_PARAMETER(Guid); TRACE_PUSH(2); PrmQueryHandlerCount++;
  *Found=PrmFound; return PrmQueryFailure;
}
static NTSTATUS TestPrmInvokeHandler(LPGUID Guid,PVOID Buffer,ULONG Reserved,PULONG64 EfiStatus) {
  MTK_UFS_POWER_REQUEST *Request=Buffer;
  UNREFERENCED_PARAMETER(Guid); CHECK(Reserved==0 && Request!=NULL);
  if(PrmRefuse(&PrmRefuseInvoke)) {
    /* Not run. The buffer is left scribbled: the client sends its own copy
       of the request again, never this one. */
    Request->Operation^=0x40; Request->Generation^=1;
    return PrmRefuseStatus;
  }
  /* Refused before running: no trace entry (the trace holds 64 events). */
  if(Request->Operation!=MtkUfsPowerQuery && (PrmBusyForever || PrmBusyReplies)) {
    if(PrmBusyReplies) PrmBusyReplies--;
    Request->Result=MtkUfsPowerBusy; Request->State=0; Request->Generation=0;
    Request->Capabilities=0; *EfiStatus=0; return STATUS_SUCCESS;
  }
  TRACE_PUSH(3); PrmCallCount++;
  if(PrmReenter) {
    MTK_UFS_POWER_REQUEST Nested;
    PrmReenter=FALSE;
    RtlZeroMemory(&Nested,sizeof(Nested));
    Nested.Size=sizeof(Nested); Nested.Version=MTK_UFS_POWER_VERSION;
    Nested.Operation=MtkUfsPowerQuery;
    PrmReenterStatus=MtkUfsPrmInvoke(&Nested);
  }
  if(Request->Operation==MtkUfsPowerQuery) {
    /* A handler that firmware started again is Dormant until a query finds
       the host live. */
    if(PrmState==MtkUfsPowerDormant && MiniHceLive) PrmState=MtkUfsPowerActive;
    Request->Result=((PrmState==MtkUfsPowerActive || PrmState==MtkUfsPowerDormant) && !MiniHceLive)?
      MtkUfsPowerWrongState:MtkUfsPowerSuccess;
    Request->State=PrmState; Request->Generation=PrmGeneration;
  } else if(Request->Operation==PrmFailureOperation) {
    Request->Result=MtkUfsPowerWrongState; Request->State=PrmState; Request->Generation=PrmGeneration;
  }
  else if(PrmPending) {
    if(Request->Operation!=PrmPendingOperation || Request->Generation!=PrmGeneration) {
      Request->Result=Request->Generation!=PrmGeneration?MtkUfsPowerStaleGeneration:MtkUfsPowerBusy;
    } else {
      PrmPending=FALSE;
      if(Request->Operation==MtkUfsPowerPrepareStop) {
        PrmState=MtkUfsPowerStopPrepared; Request->State=MtkUfsPowerStopPrepared;
        PrmPrepareCount++; TRACE_PUSH(TRACE_PRM_PREPARE);
      } else if(Request->Operation==MtkUfsPowerRelease) {
        PrmState=MtkUfsPowerReleased; Request->State=MtkUfsPowerReleased;
        PrmReleaseCount++; TRACE_PUSH(TRACE_PRM_RELEASE);
      } else {
        PrmState=MtkUfsPowerActive; MiniHceLive=TRUE; Request->State=MtkUfsPowerActive;
        PrmRestoreCount++; TRACE_PUSH(TRACE_PRM_RESTORE);
      }
      Request->Generation=PrmGeneration; Request->Result=MtkUfsPowerSuccess;
    }
  } else if(Request->Generation!=PrmGeneration) {
    Request->Result=MtkUfsPowerStaleGeneration;
  } else if(Request->Operation==MtkUfsPowerPrepareStop && PrmState==MtkUfsPowerActive &&
            Request->Flags==MTK_UFS_POWER_DEVICE_DOWN_ACKED) {
    PrmPending=TRUE; PrmPendingOperation=Request->Operation; PrmGeneration++;
    PrmState=MtkUfsPowerStopPreparing; Request->Generation=PrmGeneration;
    Request->State=MtkUfsPowerStopPreparing; Request->Result=MtkUfsPowerInProgress;
  } else if(Request->Operation==MtkUfsPowerRelease && PrmState==MtkUfsPowerStopPrepared && !Request->Flags) {
    PrmPending=TRUE; PrmPendingOperation=Request->Operation; PrmGeneration++;
    Request->Generation=PrmGeneration; Request->State=PrmState; Request->Result=MtkUfsPowerInProgress;
  } else if(Request->Operation==MtkUfsPowerRestore &&
            (PrmState==MtkUfsPowerReleased || PrmState==MtkUfsPowerStopPrepared) && !Request->Flags) {
    PrmPending=TRUE; PrmPendingOperation=Request->Operation; PrmGeneration++;
    PrmState=MtkUfsPowerRestorePreparing; Request->Generation=PrmGeneration;
    Request->State=MtkUfsPowerRestorePreparing; Request->Result=MtkUfsPowerInProgress;
  } else {
    Request->Result=MtkUfsPowerWrongState; Request->State=PrmState; Request->Generation=PrmGeneration;
  }
  Request->Capabilities=MTK_UFS_POWER_CAP_RETAINED_VEMC|MTK_UFS_POWER_CAP_LEAF_GATES|MTK_UFS_POWER_CAP_PROGRESS;
  *EfiStatus=PrmEfiFailure?1:0; return PrmInvokeFailure;
}

static NTSTATUS TestExGetPrmInterface(ULONG Version,PPRM_INTERFACE Interface) {
  if(PrmRefuse(&PrmRefuseGet)) return PrmRefuseStatus;
  PrmGetCount++;
  CHECK(Version==PRM_INTERFACE_V1 && Interface);
  if(PrmApiFailure!=STATUS_SUCCESS) return PrmApiFailure;
  Interface->Version=PRM_INTERFACE_V1; Interface->LockModule=TestPrmLock;
  Interface->UnlockModule=TestPrmUnlock; Interface->QueryHandler=TestPrmQueryHandler;
  Interface->InvokeHandler=PrmMissingInvoke?NULL:TestPrmInvokeHandler; return STATUS_SUCCESS;
}

static NTSTATUS TestPrmTryUpdate(VOID) {
  PrmUpdateCount++;
  return PrmModuleLockDepth?STATUS_DEVICE_BUSY:STATUS_SUCCESS;
}

static BOOLEAN TestRtlEqualUnicodeString(PCUNICODE_STRING A,PCUNICODE_STRING B,BOOLEAN CaseInsensitive) {
  USHORT I;
  if(!A || !B || A->Length!=B->Length) return FALSE;
  for(I=0;I<A->Length/sizeof(WCHAR);I++) {
    WCHAR X=A->Buffer[I],Y=B->Buffer[I];
    if(CaseInsensitive) {
      if(X>='a' && X<='z') X=(WCHAR)(X-('a'-'A'));
      if(Y>='a' && Y<='z') Y=(WCHAR)(Y-('a'-'A'));
    }
    if(X!=Y) return FALSE;
  }
  return TRUE;
}
