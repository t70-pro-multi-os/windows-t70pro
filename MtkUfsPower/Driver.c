/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <ntddk.h>
#define T70_TRACE_DRIVER "MtkUfsPower"
#include "../Tools/T70DriverTrace.h"
#include <ntddscsi.h>
#include <Library/MtkUfsPower.h>
#include "PrmClient.h"

#define UFS_POWER_DEVICE_SIGNATURE 0x50554637U
#define UFS_POWER_TAG '7FUM'
#define UFS_POWER_OPERATION_TIMEOUT_100NS 300000000ULL
#define UFS_POWER_IOCTL_TIMEOUT_SECONDS 10U
#define UFS_POWER_POLL_DELAY_100NS 10000LL
/* How long a PRM Busy (request refused, not run) is asked again. */
#define UFS_POWER_BUSY_RETRY_100NS 2500000ULL

typedef struct {
  SRB_IO_CONTROL Header;
  UCHAR RequestBytes[MTK_UFS_POWER_REQUEST_BYTES];
} UFS_POWER_WIRE_BUFFER;
C_ASSERT(sizeof(SRB_IO_CONTROL)==28);
C_ASSERT(sizeof(UFS_POWER_WIRE_BUFFER)==92);
C_ASSERT(FIELD_OFFSET(UFS_POWER_WIRE_BUFFER,RequestBytes)==28);

/* Offline System log record; identifiers and DWORD order are stable. */
typedef enum {
  UfsDiagLowerPower, UfsDiagMiniQuery, UfsDiagMiniOperation, UfsDiagPrm,
  UfsDiagPreflight, UfsDiagRollback, UfsDiagColdHost, UfsDiagCount
} UFS_DIAG_PHASE;
typedef struct {
  ULONG Status;
  ULONG Detail;
  ULONG Raw;
} UFS_DIAG_SLOT;
typedef struct {
  ULONG Magic, Version, Sequence, TargetState, Flags, Seen, Status;
  UFS_DIAG_SLOT Slot[UfsDiagCount];
} UFS_DIAG_RECORD;
#define UFS_DIAG_MAGIC 0x31445055UL /* UPD1 */
#define UFS_DIAG_EVENT ((NTSTATUS)0xe0ee0f70UL)
#define UFS_DIAG_BUDGET 8U
#define UFS_DIAG_ENTRY_SIZE (sizeof(IO_ERROR_LOG_PACKET)+sizeof(UFS_DIAG_RECORD))
C_ASSERT(UFS_DIAG_ENTRY_SIZE < ERROR_LOG_MAXIMUM_SIZE);
C_ASSERT(sizeof(UFS_DIAG_RECORD)==112);

typedef struct {
  ULONG Signature;
  PDEVICE_OBJECT Device;
  PDEVICE_OBJECT Pdo;
  PDEVICE_OBJECT Lower;
  IO_REMOVE_LOCK RemoveLock;
  KMUTEX UsageMutex;
  ULONG UsageCount[3];
  BOOLEAN LowerPowerPagable;
  volatile LONG Removing;
  volatile LONG PowerWorkActive;
  PIO_WORKITEM PowerWorkItem;
  PIRP PowerWorkIrp;
  KSPIN_LOCK MiniportLock;
  KEVENT MiniportDone,RemovalStarted;
  PIRP MiniportIrp;
  BOOLEAN MiniportAbandoned;
  UFS_POWER_WIRE_BUFFER MiniportBuffer;
  ULONG PrmState;
  DEVICE_POWER_STATE PowerState;
  BOOLEAN PowerFaulted;
  /* The last system set-power IRP through this filter was S4 (hibernation
   * or Fast Startup); storport requests its device IRP after it. */
  volatile LONG SystemHibernation;
  /* PowerState D3 came from such a D3, which kept the host powered. */
  BOOLEAN HibernateD3;
  /* Storport accepted D3 without a private miniport or PRM transition. */
  BOOLEAN PassThroughD3;
  /* Only the admitted device power worker owns these fields. */
  ULONG DiagSequence, DiagAttempts;
  UFS_DIAG_RECORD Diag;
} MTK_UFS_POWER_DEVICE;

static NTSTATUS MtkUfsForwardCompletion(PDEVICE_OBJECT Device,PIRP Irp,PVOID Context);

static NTSTATUS MtkUfsObserve(MTK_UFS_POWER_DEVICE *Device,UFS_DIAG_PHASE Phase,
                                    ULONG Detail,ULONG Raw,NTSTATUS Status) {
  ULONG Bit=1UL<<(ULONG)Phase;
  /* Preserve the first failure in each phase, even when rollback succeeds. */
  if(Status!=STATUS_SUCCESS && !(Device->Diag.Seen&Bit)) {
    Device->Diag.Slot[Phase]=(UFS_DIAG_SLOT){(ULONG)Status,Detail,Raw};
    Device->Diag.Seen|=Bit;
  }
  return Status;
}

static void MtkUfsPublish(MTK_UFS_POWER_DEVICE *Device,NTSTATUS Status) {
  PIO_ERROR_LOG_PACKET Packet;
  if((Status==STATUS_SUCCESS && !Device->Diag.Seen) ||
     Device->DiagAttempts>=UFS_DIAG_BUDGET || KeGetCurrentIrql()>DISPATCH_LEVEL)
    return;
  ++Device->DiagAttempts;
  /* Nonblocking, best-effort kernel queue. No file/registry I/O, waits, or
   * extra work item in the paging path. Existing remove lock protects lifetime. */
  Packet=IoAllocateErrorLogEntry(Device->Device,(UCHAR)UFS_DIAG_ENTRY_SIZE);
  if(!Packet) return;
  RtlZeroMemory(Packet,UFS_DIAG_ENTRY_SIZE);
  Packet->ErrorCode=UFS_DIAG_EVENT;
  Packet->FinalStatus=Status;
  Packet->SequenceNumber=Device->Diag.Sequence;
  Packet->DumpDataSize=(USHORT)sizeof(Device->Diag);
  Device->Diag.Status=(ULONG)Status;
  RtlCopyMemory(Packet->DumpData,&Device->Diag,sizeof(Device->Diag));
  IoWriteErrorLogEntry(Packet);
}

static NTSTATUS MtkUfsPowerTrace(PCSTR Phase,ULONG Detail,NTSTATUS Status) {
  DbgPrintEx(DPFLTR_IHVDRIVER_ID,Status==STATUS_SUCCESS?DPFLTR_INFO_LEVEL:DPFLTR_ERROR_LEVEL,
             "MtkUfsPower: %s detail %lu status 0x%08lx\n",Phase,Detail,(ULONG)Status);
  return Status;
}

static NTSTATUS MtkUfsPowerExactStatus(NTSTATUS Status) {
  return (Status!=STATUS_SUCCESS && NT_SUCCESS(Status))?STATUS_UNSUCCESSFUL:Status;
}

static NTSTATUS MtkUfsPowerMapResult(ULONG Result) {
  switch(Result) {
  case MtkUfsPowerSuccess: return STATUS_SUCCESS;
  case MtkUfsPowerInProgress: return STATUS_PENDING;
  case MtkUfsPowerInvalid: return STATUS_INVALID_PARAMETER;
  case MtkUfsPowerUnsupported: return STATUS_NOT_SUPPORTED;
  case MtkUfsPowerWrongState: return STATUS_INVALID_DEVICE_STATE;
  case MtkUfsPowerIoError: return STATUS_IO_DEVICE_ERROR;
  case MtkUfsPowerTimeout: return STATUS_IO_TIMEOUT;
  case MtkUfsPowerStaleGeneration: return STATUS_RETRY;
  case MtkUfsPowerBusy: return STATUS_DEVICE_BUSY;
  default: return STATUS_DATA_ERROR;
  }
}

enum { UfsSurpriseRemoved=1, UfsRemoveStarted };

static NTSTATUS MtkUfsPowerLive(MTK_UFS_POWER_DEVICE *Device) {
  return InterlockedCompareExchange(&Device->Removing,0,0)?STATUS_DEVICE_REMOVED:STATUS_SUCCESS;
}

static BOOLEAN MtkUfsPowerRequestReservedZero(const MTK_UFS_POWER_REQUEST *Request) {
  ULONG I;
  for(I=0;I<RTL_NUMBER_OF(Request->Reserved);I++) if(Request->Reserved[I]) return FALSE;
  return TRUE;
}

static NTSTATUS MtkUfsMiniportComplete(PDEVICE_OBJECT Target,PIRP Irp,PVOID Context) {
  MTK_UFS_POWER_DEVICE *Device=Context;
  PDEVICE_OBJECT Owner=Device->Device,Lower=Device->Lower;
  KIRQL Irql;
  BOOLEAN Abandoned;
  UNREFERENCED_PARAMETER(Target);
  KeAcquireSpinLock(&Device->MiniportLock,&Irql);
  Abandoned=Device->MiniportAbandoned;
  if(Abandoned) Device->MiniportIrp=NULL;
  else KeSetEvent(&Device->MiniportDone,IO_NO_INCREMENT,FALSE);
  KeReleaseSpinLock(&Device->MiniportLock,Irql);
  if(Abandoned) IoFreeIrp(Irp);
  ObDereferenceObject(Lower);
  ObDereferenceObject(Owner);
  return STATUS_MORE_PROCESSING_REQUIRED;
}

static NTSTATUS MtkUfsMiniportCall(MTK_UFS_POWER_DEVICE *Device,
                                   MTK_UFS_POWER_REQUEST *Request,ULONGLONG Started) {
  UFS_POWER_WIRE_BUFFER Wire;
  KIRQL Irql;
  IO_STATUS_BLOCK IoStatus;
  PIRP Irp;
  PIO_STACK_LOCATION Stack;
  NTSTATUS Status;
  LARGE_INTEGER DueTime;
  ULONG ReturnCode;
  USHORT InputOperation;
  if(!Device || !Device->Lower || !Request || KeGetCurrentIrql()!=PASSIVE_LEVEL)
    return STATUS_INVALID_PARAMETER;
  if(!NT_SUCCESS(MtkUfsPowerLive(Device))) return STATUS_DEVICE_REMOVED;
  if(KeQueryInterruptTime()-Started>=UFS_POWER_OPERATION_TIMEOUT_100NS) return STATUS_IO_TIMEOUT;
  // The power worker serializes calls. A late completion owns the previous
  // buffer until the lower stack returns it.
  KeAcquireSpinLock(&Device->MiniportLock,&Irql);
  BOOLEAN Busy=(BOOLEAN)(Device->MiniportIrp!=NULL);
  KeReleaseSpinLock(&Device->MiniportLock,Irql);
  if(Busy) return STATUS_DEVICE_NOT_READY;
  RtlZeroMemory(&Wire,sizeof(Wire));
  InputOperation=Request->Operation;
  Wire.Header.HeaderLength=sizeof(SRB_IO_CONTROL);
  RtlCopyMemory(Wire.Header.Signature,MTK_UFS_POWER_SRB_SIGNATURE,sizeof(Wire.Header.Signature));
  Wire.Header.Timeout=UFS_POWER_IOCTL_TIMEOUT_SECONDS;
  Wire.Header.ControlCode=MTK_UFS_POWER_SRB_CONTROL_CODE;
  Wire.Header.Length=sizeof(*Request);
  RtlCopyMemory(Wire.RequestBytes,Request,sizeof(*Request));
  Irp=IoAllocateIrp(Device->Lower->StackSize,FALSE);
  if(!Irp) return STATUS_INSUFFICIENT_RESOURCES;
  Irp->RequestorMode=KernelMode;
  Irp->Flags=IRP_BUFFERED_IO;
  Irp->AssociatedIrp.SystemBuffer=&Device->MiniportBuffer;
  Stack=IoGetNextIrpStackLocation(Irp);
  Stack->MajorFunction=IRP_MJ_DEVICE_CONTROL;
  Stack->Parameters.DeviceIoControl.IoControlCode=IOCTL_SCSI_MINIPORT;
  Stack->Parameters.DeviceIoControl.InputBufferLength=sizeof(Wire);
  Stack->Parameters.DeviceIoControl.OutputBufferLength=sizeof(Wire);
  Status=IoSetCompletionRoutineEx(Device->Device,Irp,MtkUfsMiniportComplete,Device,TRUE,TRUE,TRUE);
  if(Status!=STATUS_SUCCESS) {
    IoFreeIrp(Irp);
    return MtkUfsPowerExactStatus(Status);
  }

  // Keep the extension (including its wire buffer) and target alive across
  // cancellation or removal. The private completion drops both references.
  ObReferenceObject(Device->Device);
  ObReferenceObject(Device->Lower);
  KeAcquireSpinLock(&Device->MiniportLock,&Irql);
  Device->MiniportBuffer=Wire;
  Device->MiniportIrp=Irp;
  Device->MiniportAbandoned=FALSE;
  KeClearEvent(&Device->MiniportDone);
  KeReleaseSpinLock(&Device->MiniportLock,Irql);
  Status=IoCallDriver(Device->Lower,Irp);
  if(Status==STATUS_PENDING) {
    /* All progress polls share one deadline, including time in the lower driver. */
    PVOID Events[]={&Device->MiniportDone,&Device->RemovalStarted};
    ULONGLONG Elapsed=KeQueryInterruptTime()-Started;
    DueTime.QuadPart=Elapsed>=UFS_POWER_OPERATION_TIMEOUT_100NS?0:
      -(LONGLONG)(UFS_POWER_OPERATION_TIMEOUT_100NS-Elapsed);
    Status=KeWaitForMultipleObjects(RTL_NUMBER_OF(Events),Events,WaitAny,Executive,
                                    KernelMode,FALSE,&DueTime,NULL);
    if(Status==STATUS_WAIT_1) Status=STATUS_DEVICE_REMOVED;
    if(Status==STATUS_TIMEOUT) Status=STATUS_IO_TIMEOUT;
    /* Cancellation can complete inline. Keep ownership until it returns,
     * then hand an outstanding IRP to the completion under MiniportLock. */
    if(Status!=STATUS_SUCCESS && !KeReadStateEvent(&Device->MiniportDone))
      (void)IoCancelIrp(Irp);
  }

  KeAcquireSpinLock(&Device->MiniportLock,&Irql);
  if(!KeReadStateEvent(&Device->MiniportDone)) {
    Device->MiniportAbandoned=TRUE;
    KeReleaseSpinLock(&Device->MiniportLock,Irql);
    return Status==STATUS_SUCCESS?STATUS_IO_DEVICE_ERROR:MtkUfsPowerExactStatus(Status);
  }
  IoStatus=Irp->IoStatus;
  Wire=Device->MiniportBuffer;
  Device->MiniportIrp=NULL;
  KeReleaseSpinLock(&Device->MiniportLock,Irql);
  IoFreeIrp(Irp);
  if(Status!=STATUS_SUCCESS) return MtkUfsPowerExactStatus(Status);
  Status=MtkUfsPowerExactStatus(IoStatus.Status);
  if(Status!=STATUS_SUCCESS) return Status;
  RtlCopyMemory(Request,Wire.RequestBytes,sizeof(*Request));
  ReturnCode=Wire.Header.ReturnCode;
  if(IoStatus.Information!=sizeof(Wire) || Wire.Header.HeaderLength!=sizeof(SRB_IO_CONTROL) ||
     !RtlEqualMemory(Wire.Header.Signature,MTK_UFS_POWER_SRB_SIGNATURE,sizeof(Wire.Header.Signature)) ||
     Wire.Header.ControlCode!=MTK_UFS_POWER_SRB_CONTROL_CODE || Wire.Header.Length!=sizeof(*Request) ||
     ReturnCode!=Request->Result || Request->Size!=sizeof(*Request) ||
     Request->Version!=MTK_UFS_POWER_VERSION || Request->Operation!=InputOperation ||
     Request->Result>MtkUfsPowerBusy ||
     !MtkUfsPowerRequestReservedZero(Request) ||
     (Request->Flags&~MTK_UFS_POWER_DEVICE_DOWN_ACKED) ||
     (Request->Capabilities&~MTK_UFS_POWER_CAP_PROGRESS)) return STATUS_DATA_ERROR;
  return STATUS_SUCCESS;
}

static NTSTATUS MtkUfsMiniQuery(MTK_UFS_POWER_DEVICE *Device,
                                MTK_UFS_POWER_REQUEST *Request) {
  NTSTATUS Status;
  RtlZeroMemory(Request,sizeof(*Request));
  Request->Size=sizeof(*Request); Request->Version=MTK_UFS_POWER_VERSION;
  Request->Operation=MtkUfsMiniPowerQuery;
  Status=MtkUfsMiniportCall(Device,Request,KeQueryInterruptTime());
  if(!NT_SUCCESS(Status)) return MtkUfsObserve(Device,UfsDiagMiniQuery,0,MAXULONG,Status);
  Status=MtkUfsPowerMapResult(Request->Result);
  if(!NT_SUCCESS(Status)) return MtkUfsObserve(Device,UfsDiagMiniQuery,1,Request->Result,Status);
  if(!Request->Generation || Request->State<MtkUfsMiniPowerActive ||
     Request->State>MtkUfsMiniPowerFault ||
     !(Request->Capabilities&MTK_UFS_POWER_CAP_PROGRESS)) return MtkUfsObserve(Device,UfsDiagMiniQuery,2,Request->Result,STATUS_DATA_ERROR);
  return STATUS_SUCCESS;
}

/* The pause between PRM and miniport power steps. KeDelayExecutionThread
 * rounds 1 ms up to the clock tick (15.6 ms by default), longer than the
 * per-step hardware limits the PRM handler measures across calls (PMIC 10 ms,
 * Hibernate8 15 ms, reference clock 3 ms): a step the hardware had finished
 * was then reported as timed out, and D3 for shutdown, restart or hibernation
 * failed. A high-resolution timer (Windows 8.1, "High-Resolution Timers")
 * keeps the pause at 1 ms; KeDelayExecutionThread is only the fallback when
 * none can be allocated. PASSIVE_LEVEL. */
typedef struct {
  PEX_TIMER Timer;
  KEVENT Done;
} UFS_POWER_PAUSE;
static EXT_CALLBACK MtkUfsPauseDone;
static VOID MtkUfsPauseDone(PEX_TIMER Timer,PVOID Context) {
  UNREFERENCED_PARAMETER(Timer);
  KeSetEvent(&((UFS_POWER_PAUSE *)Context)->Done,IO_NO_INCREMENT,FALSE);
}
static VOID MtkUfsPauseOpen(UFS_POWER_PAUSE *Pause) {
  KeInitializeEvent(&Pause->Done,SynchronizationEvent,FALSE);
  Pause->Timer=ExAllocateTimer(MtkUfsPauseDone,Pause,EX_TIMER_HIGH_RESOLUTION);
}
static VOID MtkUfsPause(UFS_POWER_PAUSE *Pause) {
  LARGE_INTEGER Delay;
  if(Pause->Timer) {
    (void)ExSetTimer(Pause->Timer,-UFS_POWER_POLL_DELAY_100NS,0,NULL);
    (void)KeWaitForSingleObject(&Pause->Done,Executive,KernelMode,FALSE,NULL);
    return;
  }
  Delay.QuadPart=-UFS_POWER_POLL_DELAY_100NS;
  (void)KeDelayExecutionThread(KernelMode,FALSE,&Delay);
}
/* Waits for a callback still running before the stack event goes away. */
static VOID MtkUfsPauseClose(UFS_POWER_PAUSE *Pause) {
  if(Pause->Timer) (void)ExDeleteTimer(Pause->Timer,TRUE,TRUE,NULL);
  Pause->Timer=NULL;
}

static NTSTATUS MtkUfsMiniSteps(MTK_UFS_POWER_DEVICE *Device,UFS_POWER_PAUSE *Pause,
                                    MTK_UFS_POWER_REQUEST *Request,
                                    MTK_UFS_MINIPORT_POWER_OPERATION Operation,
                                    ULONGLONG Generation,
                                    MTK_UFS_MINIPORT_POWER_STATE ExpectedState,
                                    ULONG ExpectedFlags,PULONG Raw) {
  ULONGLONG Started=KeQueryInterruptTime();
  NTSTATUS Status;
  ULONG Iteration;
  for(Iteration=0;Iteration<31000;Iteration++) {
    Status=MtkUfsPowerLive(Device);
    if(!NT_SUCCESS(Status)) return Status;
    RtlZeroMemory(Request,sizeof(*Request));
    Request->Size=sizeof(*Request); Request->Version=MTK_UFS_POWER_VERSION;
    Request->Operation=(USHORT)Operation; Request->Generation=Generation;
    *Raw=MAXULONG;
    Status=MtkUfsMiniportCall(Device,Request,Started);
    if(!NT_SUCCESS(Status)) return Status;
    Status=MtkUfsPowerLive(Device);
    if(!NT_SUCCESS(Status)) return Status;
    *Raw=Request->Result;
    Status=MtkUfsPowerMapResult(Request->Result);
    if(Status==STATUS_PENDING) {
      if(!Request->Generation || Request->Generation<Generation ||
         KeQueryInterruptTime()-Started>=UFS_POWER_OPERATION_TIMEOUT_100NS) return STATUS_IO_TIMEOUT;
      Generation=Request->Generation;
      MtkUfsPause(Pause);
      continue;
    }
    if(!NT_SUCCESS(Status)) return Status;
    if(Request->Generation<Generation || Request->State!=ExpectedState ||
       Request->Flags!=ExpectedFlags) return STATUS_DATA_ERROR;
    return STATUS_SUCCESS;
  }
  return STATUS_IO_TIMEOUT;
}
static NTSTATUS MtkUfsMiniOperation(MTK_UFS_POWER_DEVICE *Device,
                                    MTK_UFS_POWER_REQUEST *Request,
                                    MTK_UFS_MINIPORT_POWER_OPERATION Operation,
                                    ULONGLONG Generation,
                                    MTK_UFS_MINIPORT_POWER_STATE ExpectedState,
                                    ULONG ExpectedFlags) {
  UFS_POWER_PAUSE Pause;
  NTSTATUS Status;
  MtkUfsPauseOpen(&Pause);
  ULONG Raw=MAXULONG;
  Status=MtkUfsMiniSteps(Device,&Pause,Request,Operation,Generation,ExpectedState,ExpectedFlags,&Raw);
  MtkUfsPauseClose(&Pause);
  return MtkUfsPowerTrace("miniport operation",(ULONG)Operation,
                          MtkUfsObserve(Device,UfsDiagMiniOperation,(ULONG)Operation,Raw,Status));
}

static NTSTATUS MtkUfsPrmStepsCore(MTK_UFS_POWER_DEVICE *Device,UFS_POWER_PAUSE *Pause,
                                     MTK_UFS_POWER_OPERATION Operation,
                                     ULONG Flags,ULONGLONG InputGeneration,
                                     ULONG ExpectedState,
                                     ULONGLONG *OutputGeneration,
                                     PBOOLEAN PreflightDeclined, PULONG Raw) {
  MTK_UFS_POWER_REQUEST Request;
  ULONGLONG Started=KeQueryInterruptTime(),Generation=InputGeneration,BusySince=0;
  BOOLEAN Busy=FALSE;
  NTSTATUS Status;
  ULONG Iteration;
  for(Iteration=0;Iteration<31000;Iteration++) {
    Status=MtkUfsPowerLive(Device);
    if(!NT_SUCCESS(Status)) return Status;
    RtlZeroMemory(&Request,sizeof(Request));
    Request.Size=sizeof(Request); Request.Version=MTK_UFS_POWER_VERSION;
    Request.Operation=(USHORT)Operation; Request.Flags=Flags;
    Request.Generation=(Operation==MtkUfsPowerQuery)?0:Generation;
    *Raw=MAXULONG;
    Status=MtkUfsPrmInvoke(&Request);
    if(!NT_SUCCESS(Status)) {
      /* Only the D3 preflight can decline ownership. Firmware replies below
       * may describe a stop/restore in progress or a faulted controller. */
      if(PreflightDeclined)
        *PreflightDeclined=(BOOLEAN)(Status==STATUS_DEVICE_NOT_READY ||
          Status==STATUS_DEVICE_BUSY || Status==STATUS_NOT_SUPPORTED);
      return Status;
    }
    Status=MtkUfsPowerLive(Device);
    if(!NT_SUCCESS(Status)) return Status;
    if(Request.Size!=sizeof(Request) || Request.Version!=MTK_UFS_POWER_VERSION ||
       Request.Operation!=(USHORT)Operation || Request.Flags!=Flags ||
       Request.Result>MtkUfsPowerBusy || !MtkUfsPowerRequestReservedZero(&Request) ||
       (Request.Capabilities&~(MTK_UFS_POWER_CAP_RETAINED_VEMC|
          MTK_UFS_POWER_CAP_LEAF_GATES|MTK_UFS_POWER_CAP_PROGRESS))) return STATUS_DATA_ERROR;
    *Raw=Request.Result;
    Status=MtkUfsPowerMapResult(Request.Result);
    if(Status==STATUS_DEVICE_BUSY) {
      /* Busy is a refusal, not a step: the handler did not run this request
         (another PRM caller holds the firmware power lock, or a PMIC broker
         job owns the WACS channel). Ask again with the same input; the
         handler resumes an operation by its transaction generation. */
      ULONGLONG Now=KeQueryInterruptTime();
      if(!Busy) { Busy=TRUE; BusySince=Now; }
      if(Now-BusySince>=UFS_POWER_BUSY_RETRY_100NS) return STATUS_DEVICE_BUSY;
      MtkUfsPause(Pause);
      continue;
    }
    Busy=FALSE;
    if(Status==STATUS_PENDING) {
      if(Operation!=MtkUfsPowerQuery) {
        if(!Request.Generation || Request.Generation<Generation) return STATUS_DATA_ERROR;
        Generation=Request.Generation;
      }
      if(KeQueryInterruptTime()-Started>=UFS_POWER_OPERATION_TIMEOUT_100NS) return STATUS_IO_TIMEOUT;
      MtkUfsPause(Pause);
      continue;
    }
    if(!NT_SUCCESS(Status)) return Status;
    if(Request.State> MtkUfsPowerFault ||
       (ExpectedState!=MAXULONG && Request.State!=ExpectedState))
      return STATUS_INVALID_DEVICE_STATE;
    if(Operation==MtkUfsPowerQuery && !Request.Generation) return STATUS_DATA_ERROR;
    if(Operation!=MtkUfsPowerQuery && Request.Generation<=InputGeneration) return STATUS_DATA_ERROR;
    Device->PrmState=Request.State;
    if(OutputGeneration) *OutputGeneration=Request.Generation;
    return STATUS_SUCCESS;
  }
  return STATUS_IO_TIMEOUT;
}
static NTSTATUS MtkUfsPrmSteps(MTK_UFS_POWER_DEVICE *Device,UFS_POWER_PAUSE *Pause,
                                     MTK_UFS_POWER_OPERATION Operation,ULONG Flags,
                                     ULONGLONG InputGeneration,ULONG ExpectedState,
                                     ULONGLONG *OutputGeneration,PBOOLEAN PreflightDeclined) {
  ULONG Raw=MAXULONG;
  NTSTATUS Status=MtkUfsPrmStepsCore(Device,Pause,Operation,Flags,InputGeneration,
                                   ExpectedState,OutputGeneration,PreflightDeclined,&Raw);
  return MtkUfsObserve(Device,UfsDiagPrm,(ULONG)Operation,Raw,Status);
}

static NTSTATUS MtkUfsPrmTransaction(MTK_UFS_POWER_DEVICE *Device,
                                     MTK_UFS_POWER_OPERATION Operation,
                                     ULONG Flags,ULONGLONG InputGeneration,
                                     ULONG ExpectedState,
                                     ULONGLONG *OutputGeneration) {
  UFS_POWER_PAUSE Pause;
  NTSTATUS Status;
  MtkUfsPauseOpen(&Pause);
  Status=MtkUfsPrmSteps(Device,&Pause,Operation,Flags,InputGeneration,ExpectedState,OutputGeneration,NULL);
  MtkUfsPauseClose(&Pause);
  return MtkUfsPowerTrace("PRM transaction",(ULONG)Operation,Status);
}

static NTSTATUS MtkUfsForwardPowerSync(MTK_UFS_POWER_DEVICE *Device,PIRP Irp) {
  KEVENT Event;
  NTSTATUS Status,WaitStatus;
  if(InterlockedCompareExchange(&Device->Removing,0,0)==UfsRemoveStarted) return MtkUfsObserve(Device,UfsDiagLowerPower,0,MAXULONG,STATUS_DEVICE_REMOVED);
  KeInitializeEvent(&Event,NotificationEvent,FALSE);
  IoCopyCurrentIrpStackLocationToNext(Irp);
  IoSetCompletionRoutine(Irp,MtkUfsForwardCompletion,&Event,TRUE,TRUE,TRUE);
  Status=PoCallDriver(Device->Lower,Irp);
  if(Status==STATUS_PENDING) {
    WaitStatus=KeWaitForSingleObject(&Event,Executive,KernelMode,FALSE,NULL);
    if(WaitStatus!=STATUS_SUCCESS) return MtkUfsObserve(Device,UfsDiagLowerPower,2,(ULONG)WaitStatus,MtkUfsPowerExactStatus(WaitStatus));
  } else {
    NTSTATUS Exact=MtkUfsPowerExactStatus(Status);
    if(Exact!=STATUS_SUCCESS) return MtkUfsObserve(Device,UfsDiagLowerPower,1,(ULONG)Status,Exact);
  }
  return MtkUfsObserve(Device,UfsDiagLowerPower,3,(ULONG)Irp->IoStatus.Status,
                       MtkUfsPowerExactStatus(Irp->IoStatus.Status));
}

static NTSTATUS MtkUfsForwardCompletion(PDEVICE_OBJECT Device,PIRP Irp,PVOID Context) {
  UNREFERENCED_PARAMETER(Device); UNREFERENCED_PARAMETER(Irp);
  KeSetEvent((PKEVENT)Context,IO_NO_INCREMENT,FALSE);
  return STATUS_MORE_PROCESSING_REQUIRED;
}

static NTSTATUS MtkUfsPrmQuery(MTK_UFS_POWER_DEVICE *Device,
                               ULONG Expected,
                               ULONGLONG *Generation) {
  return MtkUfsPrmTransaction(Device,MtkUfsPowerQuery,0,0,Expected,Generation);
}

/* Before PrepareDevice, a miniport in Active with no device-down ACK can
 * follow the ordinary Storport power path if PRM cannot take the request. */
static NTSTATUS MtkUfsD3Preflight(MTK_UFS_POWER_DEVICE *Device,
                                  MTK_UFS_POWER_REQUEST *Mini,
                                  ULONGLONG *PrmGeneration,PBOOLEAN Declined) {
  UFS_POWER_PAUSE Pause;
  NTSTATUS Status;
  *Declined=FALSE;
  Status=MtkUfsMiniQuery(Device,Mini);
  if(!NT_SUCCESS(Status)) return MtkUfsObserve(Device,UfsDiagPreflight,0,MAXULONG,Status);
  if(Mini->State!=MtkUfsMiniPowerActive)
    return MtkUfsObserve(Device,UfsDiagPreflight,1,Mini->State,STATUS_INVALID_DEVICE_STATE);
  MtkUfsPauseOpen(&Pause);
  Status=MtkUfsPrmSteps(Device,&Pause,MtkUfsPowerQuery,0,0,MtkUfsPowerActive,
                        PrmGeneration,Mini->Flags==0?Declined:NULL);
  MtkUfsPauseClose(&Pause);
  return MtkUfsObserve(Device,UfsDiagPreflight,2,(ULONG)*Declined,Status);
}

static NTSTATUS MtkUfsForwardUnmanagedPower(MTK_UFS_POWER_DEVICE *Device,PIRP Irp) {
  POWER_STATE State=IoGetCurrentIrpStackLocation(Irp)->Parameters.Power.State;
  POWER_STATE Previous;
  BOOLEAN GoingDown=(BOOLEAN)(State.DeviceState==PowerDeviceD3);
  NTSTATUS Status;

  Previous.DeviceState=Device->PowerState;
  if(GoingDown) Previous=PoSetPowerState(Device->Device,DevicePowerState,State);
  Status=MtkUfsForwardPowerSync(Device,Irp);
  if(!NT_SUCCESS(Status)) {
    if(GoingDown) (void)PoSetPowerState(Device->Device,DevicePowerState,Previous);
    return Status;
  }
  Device->PowerState=State.DeviceState;
  Device->PassThroughD3=GoingDown;
  if(!GoingDown) (void)PoSetPowerState(Device->Device,DevicePowerState,State);
  return STATUS_SUCCESS;
}

static NTSTATUS MtkUfsRestorePrmAndMini(MTK_UFS_POWER_DEVICE *Device,
                                        MTK_UFS_POWER_REQUEST *Mini) {
  NTSTATUS Status;
  ULONGLONG Generation=0;
  Status=MtkUfsMiniQuery(Device,Mini);
  if(!NT_SUCCESS(Status)) return Status;
  Status=MtkUfsPrmQuery(Device,MAXULONG,&Generation);
  if(!NT_SUCCESS(Status)) return Status;
  if(Mini->State==MtkUfsMiniPowerActive) {
    return Device->PrmState==MtkUfsPowerActive?STATUS_SUCCESS:STATUS_INVALID_DEVICE_STATE;
  }
  if(Mini->State==MtkUfsMiniPowerDevicePrepared) {
    if(Mini->Flags!=MTK_UFS_POWER_DEVICE_DOWN_ACKED) return STATUS_INVALID_DEVICE_STATE;
    if(Device->PrmState==MtkUfsPowerActive) {
      /* PRM never left Active, so the host is still live. Resume only the
       * device WLUN; stopping HCE here would make the Active query/rollback
       * impossible and would incorrectly require a second cold host start. */
      return MtkUfsMiniOperation(Device,Mini,MtkUfsMiniPowerRestartHost,Mini->Generation,
        MtkUfsMiniPowerActive,0);
    }
    if(Device->PrmState!=MtkUfsPowerStopPrepared) return STATUS_INVALID_DEVICE_STATE;
    Status=MtkUfsMiniOperation(Device,Mini,MtkUfsMiniPowerStopHost,Mini->Generation,
      MtkUfsMiniPowerHostStopped,MTK_UFS_POWER_DEVICE_DOWN_ACKED);
    if(!NT_SUCCESS(Status)) return Status;
  } else if(Mini->State!=MtkUfsMiniPowerHostStopped ||
            Mini->Flags!=MTK_UFS_POWER_DEVICE_DOWN_ACKED) {
    return STATUS_INVALID_DEVICE_STATE;
  }
  if(Device->PrmState==MtkUfsPowerStopPrepared || Device->PrmState==MtkUfsPowerReleased) {
    Status=MtkUfsPrmTransaction(Device,MtkUfsPowerRestore,0,Generation,MtkUfsPowerActive,&Generation);
    if(!NT_SUCCESS(Status)) return Status;
  } else if(Device->PrmState!=MtkUfsPowerActive || Mini->State==MtkUfsMiniPowerHostStopped) {
    return STATUS_INVALID_DEVICE_STATE;
  }
  if(Mini->State==MtkUfsMiniPowerHostStopped) {
    Status=MtkUfsMiniQuery(Device,Mini);
    if(!NT_SUCCESS(Status)) return Status;
    if(Mini->State!=MtkUfsMiniPowerHostStopped || Mini->Flags!=MTK_UFS_POWER_DEVICE_DOWN_ACKED)
      return STATUS_INVALID_DEVICE_STATE;
    Status=MtkUfsMiniOperation(Device,Mini,MtkUfsMiniPowerRestartHost,Mini->Generation,
      MtkUfsMiniPowerActive,0);
    if(!NT_SUCCESS(Status)) return Status;
  }
  return STATUS_SUCCESS;
}

static NTSTATUS MtkUfsRollbackD3(MTK_UFS_POWER_DEVICE *Device,
                                MTK_UFS_POWER_REQUEST *Mini) {
  NTSTATUS Status=MtkUfsRestorePrmAndMini(Device,Mini);
  return MtkUfsPowerTrace("D3 rollback",0,MtkUfsObserve(Device,UfsDiagRollback,0,MAXULONG,Status));
}

static NTSTATUS MtkUfsHandleD3(MTK_UFS_POWER_DEVICE *Device,PIRP Irp) {
    T70_TRACE_ENTRY();
  MTK_UFS_POWER_REQUEST Mini;
  ULONGLONG PrmGeneration=0;
  NTSTATUS Status,OriginalStatus;
  BOOLEAN Declined;
  if(Device->PowerFaulted) return (NTSTATUS)T70_TRACE_RESULT(STATUS_DEVICE_NOT_READY);
  if(Device->PowerState==PowerDeviceD3) return (NTSTATUS)T70_TRACE_RESULT(MtkUfsForwardPowerSync(Device,Irp));
  Status=MtkUfsD3Preflight(Device,&Mini,&PrmGeneration,&Declined);
  if(Declined) return (NTSTATUS)T70_TRACE_RESULT(MtkUfsForwardUnmanagedPower(Device,Irp));
  if(!NT_SUCCESS(Status)) return (NTSTATUS)T70_TRACE_RESULT(Status);
  Status=MtkUfsMiniOperation(Device,&Mini,MtkUfsMiniPowerPrepareDevice,Mini.Generation,
    MtkUfsMiniPowerDevicePrepared,MTK_UFS_POWER_DEVICE_DOWN_ACKED);
  if(!NT_SUCCESS(Status)) {
    if(MtkUfsMiniQuery(Device,&Mini)==STATUS_SUCCESS && Mini.State==MtkUfsMiniPowerActive) return (NTSTATUS)T70_TRACE_RESULT(Status);
    Device->PowerFaulted=TRUE; return (NTSTATUS)T70_TRACE_RESULT(Status);
  }
  Status=MtkUfsPrmTransaction(Device,MtkUfsPowerPrepareStop,
    MTK_UFS_POWER_DEVICE_DOWN_ACKED,PrmGeneration,MtkUfsPowerStopPrepared,&PrmGeneration);
  if(!NT_SUCCESS(Status)) {
    OriginalStatus=Status;
    if(!NT_SUCCESS(MtkUfsPowerLive(Device)) || !NT_SUCCESS(MtkUfsRollbackD3(Device,&Mini))) Device->PowerFaulted=TRUE;
    return (NTSTATUS)T70_TRACE_RESULT(OriginalStatus);
  }
  Status=MtkUfsPowerLive(Device);
  if(!NT_SUCCESS(Status)) { Device->PowerFaulted=TRUE; return (NTSTATUS)T70_TRACE_RESULT(Status); }
  Status=MtkUfsMiniQuery(Device,&Mini);
  if(!NT_SUCCESS(Status)) { Device->PowerFaulted=TRUE; return (NTSTATUS)T70_TRACE_RESULT(Status); }
  Status=MtkUfsMiniOperation(Device,&Mini,MtkUfsMiniPowerStopHost,Mini.Generation,
    MtkUfsMiniPowerHostStopped,MTK_UFS_POWER_DEVICE_DOWN_ACKED);
  if(!NT_SUCCESS(Status)) { Device->PowerFaulted=TRUE; return (NTSTATUS)T70_TRACE_RESULT(Status); }
  Status=MtkUfsPowerLive(Device);
  if(!NT_SUCCESS(Status)) { Device->PowerFaulted=TRUE; return (NTSTATUS)T70_TRACE_RESULT(Status); }
  Status=MtkUfsForwardPowerSync(Device,Irp);
  if(!NT_SUCCESS(Status)) {
    OriginalStatus=Status;
    if(!NT_SUCCESS(MtkUfsPowerLive(Device)) || !NT_SUCCESS(MtkUfsRollbackD3(Device,&Mini))) Device->PowerFaulted=TRUE;
    return (NTSTATUS)T70_TRACE_RESULT(OriginalStatus);
  }
  Status=MtkUfsPowerLive(Device);
  if(!NT_SUCCESS(Status)) { Device->PowerFaulted=TRUE; return (NTSTATUS)T70_TRACE_RESULT(Status); }
  Status=MtkUfsPrmTransaction(Device,MtkUfsPowerRelease,0,PrmGeneration,
    MtkUfsPowerReleased,&PrmGeneration);
  if(!NT_SUCCESS(Status)) { Device->PowerFaulted=TRUE; return (NTSTATUS)T70_TRACE_RESULT(Status); }
  Device->PowerState=PowerDeviceD3;
  (void)PoSetPowerState(Device->Device,DevicePowerState,
    IoGetCurrentIrpStackLocation(Irp)->Parameters.Power.State);
  return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

static NTSTATUS MtkUfsHandleD0(MTK_UFS_POWER_DEVICE *Device,PIRP Irp) {
    T70_TRACE_ENTRY();
  MTK_UFS_POWER_REQUEST Mini;
  ULONGLONG PrmGeneration=0;
  NTSTATUS Status,OriginalStatus;
  if(Device->PowerFaulted) return (NTSTATUS)T70_TRACE_RESULT(STATUS_DEVICE_NOT_READY);
  if(Device->PowerState==PowerDeviceD0) return (NTSTATUS)T70_TRACE_RESULT(MtkUfsForwardPowerSync(Device,Irp));
  if(Device->PassThroughD3) return (NTSTATUS)T70_TRACE_RESULT(MtkUfsForwardUnmanagedPower(Device,Irp));
  Status=MtkUfsPrmQuery(Device,MtkUfsPowerReleased,&PrmGeneration);
  if(!NT_SUCCESS(Status)) { Device->PowerFaulted=TRUE; return (NTSTATUS)T70_TRACE_RESULT(Status); }
  Status=MtkUfsPrmTransaction(Device,MtkUfsPowerRestore,0,PrmGeneration,
    MtkUfsPowerActive,&PrmGeneration);
  if(!NT_SUCCESS(Status)) { Device->PowerFaulted=TRUE; return (NTSTATUS)T70_TRACE_RESULT(Status); }
  Status=MtkUfsPowerLive(Device);
  if(!NT_SUCCESS(Status)) { Device->PowerFaulted=TRUE; return (NTSTATUS)T70_TRACE_RESULT(Status); }
  Status=MtkUfsForwardPowerSync(Device,Irp);
  if(!NT_SUCCESS(Status)) {
    OriginalStatus=Status;
    Device->PowerFaulted=TRUE;
    return (NTSTATUS)T70_TRACE_RESULT(OriginalStatus);
  }
  Status=MtkUfsMiniQuery(Device,&Mini);
  if(!NT_SUCCESS(Status) || Mini.State!=MtkUfsMiniPowerHostStopped ||
     !(Mini.Flags&MTK_UFS_POWER_DEVICE_DOWN_ACKED)) {
    Device->PowerFaulted=TRUE; return (NTSTATUS)T70_TRACE_RESULT(NT_SUCCESS(Status)?STATUS_INVALID_DEVICE_STATE:Status);
  }
  Status=MtkUfsMiniOperation(Device,&Mini,MtkUfsMiniPowerRestartHost,Mini.Generation,
    MtkUfsMiniPowerActive,0);
  if(!NT_SUCCESS(Status)) { Device->PowerFaulted=TRUE; return (NTSTATUS)T70_TRACE_RESULT(Status); }
  Device->PowerState=PowerDeviceD0;
  (void)PoSetPowerState(Device->Device,DevicePowerState,
    IoGetCurrentIrpStackLocation(Irp)->Parameters.Power.State);
  return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

/* From DevicePrepared to Active through a cold host, whatever ran the
 * controller since PrepareDevice: firmware and the boot manager after a
 * resume, the hibernation dump copy, or nothing after an abandoned
 * hibernation. PRM enters Hibernate8 on the live link (a PRM handler that
 * firmware started again is Dormant until this query finds the host live),
 * the miniport turns HCE off, also on a host storport detached, and PRM
 * Restore resets the controller and the device before RestartHost. That
 * reset loses no write: firmware gives the boot manager the internal disk
 * read-only, and PrepareDevice and the dump copy end with a cache flush. */
static NTSTATUS MtkUfsColdHostCore(MTK_UFS_POWER_DEVICE *Device,
                               MTK_UFS_POWER_REQUEST *Mini) {
  ULONGLONG Generation=0;
  NTSTATUS Status;
  Status=MtkUfsMiniQuery(Device,Mini);
  if(!NT_SUCCESS(Status)) return Status;
  if(Mini->State!=MtkUfsMiniPowerDevicePrepared || Mini->Flags!=MTK_UFS_POWER_DEVICE_DOWN_ACKED)
    return STATUS_INVALID_DEVICE_STATE;
  Status=MtkUfsPrmQuery(Device,MAXULONG,&Generation);
  if(!NT_SUCCESS(Status)) return Status;
  if(Device->PrmState==MtkUfsPowerActive) {
    Status=MtkUfsPrmTransaction(Device,MtkUfsPowerPrepareStop,MTK_UFS_POWER_DEVICE_DOWN_ACKED,
      Generation,MtkUfsPowerStopPrepared,&Generation);
    if(!NT_SUCCESS(Status)) return Status;
  } else if(Device->PrmState!=MtkUfsPowerStopPrepared) {
    return STATUS_INVALID_DEVICE_STATE;
  }
  Status=MtkUfsPowerLive(Device);
  if(!NT_SUCCESS(Status)) return Status;
  Status=MtkUfsMiniOperation(Device,Mini,MtkUfsMiniPowerStopHost,Mini->Generation,
    MtkUfsMiniPowerHostStopped,MTK_UFS_POWER_DEVICE_DOWN_ACKED);
  if(!NT_SUCCESS(Status)) return Status;
  Status=MtkUfsPowerLive(Device);
  if(!NT_SUCCESS(Status)) return Status;
  Status=MtkUfsPrmTransaction(Device,MtkUfsPowerRestore,0,Generation,MtkUfsPowerActive,&Generation);
  if(!NT_SUCCESS(Status)) return Status;
  Status=MtkUfsMiniQuery(Device,Mini);
  if(!NT_SUCCESS(Status)) return Status;
  if(Mini->State!=MtkUfsMiniPowerHostStopped || Mini->Flags!=MTK_UFS_POWER_DEVICE_DOWN_ACKED)
    return STATUS_INVALID_DEVICE_STATE;
  return MtkUfsMiniOperation(Device,Mini,MtkUfsMiniPowerRestartHost,Mini->Generation,
    MtkUfsMiniPowerActive,0);
}

static NTSTATUS MtkUfsColdHost(MTK_UFS_POWER_DEVICE *Device,MTK_UFS_POWER_REQUEST *Mini) {
  NTSTATUS Status=MtkUfsColdHostCore(Device,Mini);
  return MtkUfsObserve(Device,UfsDiagColdHost,0,MAXULONG,Status);
}

/* S4: the hibernation dump copy writes after this D3, so it leaves the host
 * powered and clocked. The device is powered down (PrepareDevice); PRM
 * PrepareStop, StopHost and Release are left out. */
static NTSTATUS MtkUfsHandleHibernateD3(MTK_UFS_POWER_DEVICE *Device,PIRP Irp) {
    T70_TRACE_ENTRY();
  MTK_UFS_POWER_REQUEST Mini;
  ULONGLONG PrmGeneration=0;
  NTSTATUS Status,OriginalStatus;
  BOOLEAN Declined;
  if(Device->PowerFaulted) return (NTSTATUS)T70_TRACE_RESULT(STATUS_DEVICE_NOT_READY);
  if(Device->PowerState==PowerDeviceD3) return (NTSTATUS)T70_TRACE_RESULT(MtkUfsForwardPowerSync(Device,Irp));
  Status=MtkUfsD3Preflight(Device,&Mini,&PrmGeneration,&Declined);
  if(Declined) return (NTSTATUS)T70_TRACE_RESULT(MtkUfsForwardUnmanagedPower(Device,Irp));
  if(!NT_SUCCESS(Status)) return (NTSTATUS)T70_TRACE_RESULT(Status);
  Status=MtkUfsMiniOperation(Device,&Mini,MtkUfsMiniPowerPrepareDevice,Mini.Generation,
    MtkUfsMiniPowerDevicePrepared,MTK_UFS_POWER_DEVICE_DOWN_ACKED);
  if(!NT_SUCCESS(Status)) {
    if(MtkUfsMiniQuery(Device,&Mini)==STATUS_SUCCESS && Mini.State==MtkUfsMiniPowerActive) return (NTSTATUS)T70_TRACE_RESULT(Status);
    Device->PowerFaulted=TRUE; return (NTSTATUS)T70_TRACE_RESULT(Status);
  }
  Status=MtkUfsPowerLive(Device);
  if(!NT_SUCCESS(Status)) { Device->PowerFaulted=TRUE; return (NTSTATUS)T70_TRACE_RESULT(Status); }
  Status=MtkUfsForwardPowerSync(Device,Irp);
  if(!NT_SUCCESS(Status)) {
    OriginalStatus=Status;
    if(!NT_SUCCESS(MtkUfsPowerLive(Device)) || !NT_SUCCESS(MtkUfsColdHost(Device,&Mini))) Device->PowerFaulted=TRUE;
    return (NTSTATUS)T70_TRACE_RESULT(OriginalStatus);
  }
  Device->HibernateD3=TRUE;
  Device->PowerState=PowerDeviceD3;
  (void)PoSetPowerState(Device->Device,DevicePowerState,
    IoGetCurrentIrpStackLocation(Irp)->Parameters.Power.State);
  return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

/* The D0 after a hibernation D3, on a resume or when the hibernation was
 * abandoned. Storport's ScsiRestartAdapter leaves the DevicePrepared host to
 * this filter, which brings it up cold once storport is in D0. */
static NTSTATUS MtkUfsHandleHibernateD0(MTK_UFS_POWER_DEVICE *Device,PIRP Irp) {
    T70_TRACE_ENTRY();
  MTK_UFS_POWER_REQUEST Mini;
  NTSTATUS Status;
  if(Device->PowerFaulted) return (NTSTATUS)T70_TRACE_RESULT(STATUS_DEVICE_NOT_READY);
  Status=MtkUfsForwardPowerSync(Device,Irp);
  if(!NT_SUCCESS(Status)) { Device->PowerFaulted=TRUE; return (NTSTATUS)T70_TRACE_RESULT(Status); }
  Status=MtkUfsPowerLive(Device);
  if(!NT_SUCCESS(Status)) { Device->PowerFaulted=TRUE; return (NTSTATUS)T70_TRACE_RESULT(Status); }
  Status=MtkUfsColdHost(Device,&Mini);
  if(!NT_SUCCESS(Status)) { Device->PowerFaulted=TRUE; return (NTSTATUS)T70_TRACE_RESULT(Status); }
  Device->HibernateD3=FALSE;
  Device->PowerState=PowerDeviceD0;
  (void)PoSetPowerState(Device->Device,DevicePowerState,
    IoGetCurrentIrpStackLocation(Irp)->Parameters.Power.State);
  return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

static VOID MtkUfsPowerWorker(PDEVICE_OBJECT DeviceObject,PVOID Context) {
  MTK_UFS_POWER_DEVICE *Device=Context;
  PIRP Irp=Device->PowerWorkIrp;
  PIO_STACK_LOCATION Stack=IoGetCurrentIrpStackLocation(Irp);
  DEVICE_POWER_STATE State=Stack->Parameters.Power.State.DeviceState;
  NTSTATUS Status;
  UNREFERENCED_PARAMETER(DeviceObject);
  RtlZeroMemory(&Device->Diag,sizeof(Device->Diag));
  Device->Diag.Magic=UFS_DIAG_MAGIC;
  Device->Diag.Version=1;
  Device->Diag.Sequence=++Device->DiagSequence;
  Device->Diag.TargetState=(ULONG)State;
  Device->Diag.Flags=(InterlockedCompareExchange(&Device->SystemHibernation,0,0)?1U:0U)|
      (Device->HibernateD3?2U:0U)|(Device->PassThroughD3?4U:0U);
  if(KeGetCurrentIrql()!=PASSIVE_LEVEL) Status=STATUS_INVALID_DEVICE_STATE;
  else if(InterlockedCompareExchange(&Device->Removing,0,0)) Status=MtkUfsForwardPowerSync(Device,Irp);
  else if(State==PowerDeviceD3)
    Status=InterlockedCompareExchange(&Device->SystemHibernation,0,0)?
      MtkUfsHandleHibernateD3(Device,Irp):MtkUfsHandleD3(Device,Irp);
  else if(State==PowerDeviceD0)
    Status=(Device->HibernateD3 && Device->PowerState==PowerDeviceD3)?
      MtkUfsHandleHibernateD0(Device,Irp):MtkUfsHandleD0(Device,Irp);
  else Status=STATUS_NOT_SUPPORTED;
  Irp->IoStatus.Status=MtkUfsPowerTrace("power worker complete",(ULONG)State,MtkUfsPowerExactStatus(Status));
  Irp->IoStatus.Information=0;
  if(Device->PowerFaulted) Device->Diag.Flags|=8U;
  MtkUfsPublish(Device,Irp->IoStatus.Status);
  Device->PowerWorkIrp=NULL;
  InterlockedExchange(&Device->PowerWorkActive,0);
  IoCompleteRequest(Irp,IO_NO_INCREMENT);
  IoReleaseRemoveLock(&Device->RemoveLock,Irp);
}

static NTSTATUS MtkUfsPassComplete(PDEVICE_OBJECT Device,PIRP Irp,PVOID Context) {
  MTK_UFS_POWER_DEVICE *Extension=Context;
  if(Irp->PendingReturned) IoMarkIrpPending(Irp);
  IoReleaseRemoveLock(&Extension->RemoveLock,Irp);
  UNREFERENCED_PARAMETER(Device);
  return STATUS_CONTINUE_COMPLETION;
}

static NTSTATUS MtkUfsCheckHardwareId(PDEVICE_OBJECT Pdo) {
  WCHAR Buffer[128];
  WCHAR ExpectedText[]=L"ACPI\\HANA678B";
  UNICODE_STRING Expected={sizeof(ExpectedText)-sizeof(WCHAR),sizeof(ExpectedText),ExpectedText};
  ULONG Bytes=0,Count,Offset;
  NTSTATUS Status=IoGetDeviceProperty(Pdo,DevicePropertyHardwareID,sizeof(Buffer),Buffer,&Bytes);
  if(Status!=STATUS_SUCCESS) return MtkUfsPowerExactStatus(Status);
  if(Bytes<2*sizeof(WCHAR) || Bytes>sizeof(Buffer) || (Bytes&1) ||
     Buffer[Bytes/sizeof(WCHAR)-1] || Buffer[Bytes/sizeof(WCHAR)-2]) return STATUS_DEVICE_CONFIGURATION_ERROR;
  Count=Bytes/sizeof(WCHAR); Offset=0;
  while(Offset<Count && Buffer[Offset]) {
    ULONG End=Offset;
    while(End<Count && Buffer[End]) End++;
    if(End<Count) {
      UNICODE_STRING Id={(USHORT)((End-Offset)*sizeof(WCHAR)),(USHORT)((End-Offset)*sizeof(WCHAR)),Buffer+Offset};
      if(RtlEqualUnicodeString(&Id,&Expected,TRUE)) return STATUS_SUCCESS;
    }
    Offset=End+1;
  }
  return STATUS_NO_SUCH_DEVICE;
}

static LONG MtkUfsUsageIndex(DEVICE_USAGE_NOTIFICATION_TYPE Type) {
  switch(Type) {
  case DeviceUsageTypePaging: return 0;
  case DeviceUsageTypeHibernation: return 1;
  case DeviceUsageTypeDumpFile: return 2;
  default: return -1;
  }
}

static ULONGLONG MtkUfsUsageTotal(const MTK_UFS_POWER_DEVICE *Device) {
  return (ULONGLONG)Device->UsageCount[0]+Device->UsageCount[1]+Device->UsageCount[2];
}

static NTSTATUS MtkUfsUsageComplete(PDEVICE_OBJECT Device,PIRP Irp,PVOID Context) {
  UNREFERENCED_PARAMETER(Device);
  if(Irp->PendingReturned) KeSetEvent((PKEVENT)Context,IO_NO_INCREMENT,FALSE);
  else KeSetEvent((PKEVENT)Context,IO_NO_INCREMENT,FALSE);
  return STATUS_MORE_PROCESSING_REQUIRED;
}

static NTSTATUS MtkUfsForwardUsageSynchronously(MTK_UFS_POWER_DEVICE *Device,PIRP Irp) {
  KEVENT Event;
  NTSTATUS Status;
  KeInitializeEvent(&Event,NotificationEvent,FALSE);
  IoCopyCurrentIrpStackLocationToNext(Irp);
  IoSetCompletionRoutine(Irp,MtkUfsUsageComplete,&Event,TRUE,TRUE,TRUE);
  Status=IoCallDriver(Device->Lower,Irp);
  if(Status==STATUS_PENDING)
    (void)KeWaitForSingleObject(&Event,Executive,KernelMode,FALSE,NULL);
  return Irp->IoStatus.Status;
}

static NTSTATUS MtkUfsUsageNotification(MTK_UFS_POWER_DEVICE *Device,PIRP Irp,
                                        PIO_STACK_LOCATION Stack) {
  LONG Index=MtkUfsUsageIndex(Stack->Parameters.UsageNotification.Type);
  BOOLEAN InPath=Stack->Parameters.UsageNotification.InPath;
  BOOLEAN WasPagable,SetPagable=FALSE;
  ULONGLONG Total;
  NTSTATUS Status;
  if(Index<0) {
    IoCopyCurrentIrpStackLocationToNext(Irp);
    IoSetCompletionRoutine(Irp,MtkUfsPassComplete,Device,TRUE,TRUE,TRUE);
    return IoCallDriver(Device->Lower,Irp);
  }
  if(KeGetCurrentIrql()!=PASSIVE_LEVEL) {
    Status=STATUS_INVALID_DEVICE_STATE;
    Irp->IoStatus.Status=Status;
    IoCompleteRequest(Irp,IO_NO_INCREMENT);
    IoReleaseRemoveLock(&Device->RemoveLock,Irp);
    return Status;
  }

  (void)KeWaitForSingleObject(&Device->UsageMutex,Executive,KernelMode,FALSE,NULL);
  Total=MtkUfsUsageTotal(Device);
  if((InPath && Device->UsageCount[Index]==MAXULONG) ||
     (!InPath && Device->UsageCount[Index]==0U)) {
    Status=InPath?STATUS_INSUFFICIENT_RESOURCES:STATUS_INVALID_DEVICE_STATE;
    (void)KeReleaseMutex(&Device->UsageMutex,FALSE);
    Irp->IoStatus.Status=Status;
    IoCompleteRequest(Irp,IO_NO_INCREMENT);
    IoReleaseRemoveLock(&Device->RemoveLock,Irp);
    return Status;
  }

  WasPagable=(BOOLEAN)((Device->Device->Flags&DO_POWER_PAGABLE)!=0);
  if(!InPath && Total==1U && Device->LowerPowerPagable &&
     !(Device->Device->Flags&DO_POWER_INRUSH)) {
    /* A pageable lower driver may restore this bit while completing the IRP.
     * Set ours first so an intervening power IRP still runs at PASSIVE_LEVEL. */
    Device->Device->Flags|=DO_POWER_PAGABLE;
    SetPagable=(BOOLEAN)!WasPagable;
  }

  Status=MtkUfsPowerExactStatus(MtkUfsForwardUsageSynchronously(Device,Irp));
  if(Status==STATUS_SUCCESS) {
    if(InPath) Device->UsageCount[Index]++;
    else Device->UsageCount[Index]--;
    Total=MtkUfsUsageTotal(Device);
    if(Total!=0U) {
      Device->Device->Flags&=~DO_POWER_PAGABLE;
    } else if(!(Device->Device->Flags&DO_POWER_INRUSH)) {
      Device->LowerPowerPagable=(BOOLEAN)(
          (Device->Lower->Flags&DO_POWER_PAGABLE)!=0);
      if(Device->LowerPowerPagable) Device->Device->Flags|=DO_POWER_PAGABLE;
      else Device->Device->Flags&=~DO_POWER_PAGABLE;
    }
  } else if(SetPagable) {
    Device->Device->Flags&=~DO_POWER_PAGABLE;
  }
  (void)KeReleaseMutex(&Device->UsageMutex,FALSE);
  Irp->IoStatus.Status=MtkUfsPowerTrace(InPath?"usage acquire":"usage release",(ULONG)Index,Status);
  IoCompleteRequest(Irp,IO_NO_INCREMENT);
  IoReleaseRemoveLock(&Device->RemoveLock,Irp);
  return Status;
}

static NTSTATUS MtkUfsPowerDispatch(PDEVICE_OBJECT DeviceObject,PIRP Irp) {
  MTK_UFS_POWER_DEVICE *Device=DeviceObject?DeviceObject->DeviceExtension:NULL;
  PIO_STACK_LOCATION Stack;
  NTSTATUS Status;
  LONG Removing;
  if(!Irp) return STATUS_INVALID_PARAMETER;
  if(!Device || Device->Signature!=UFS_POWER_DEVICE_SIGNATURE) {
    Irp->IoStatus.Status=STATUS_INVALID_PARAMETER; IoCompleteRequest(Irp,IO_NO_INCREMENT);
    return STATUS_INVALID_PARAMETER;
  }
  Stack=IoGetCurrentIrpStackLocation(Irp);
  if(!Stack) { Irp->IoStatus.Status=STATUS_INVALID_PARAMETER; IoCompleteRequest(Irp,IO_NO_INCREMENT); return STATUS_INVALID_PARAMETER; }
  Status=IoAcquireRemoveLock(&Device->RemoveLock,Irp);
  if(!NT_SUCCESS(Status)) { Irp->IoStatus.Status=Status; IoCompleteRequest(Irp,IO_NO_INCREMENT); return Status; }
  if(Stack->MajorFunction==IRP_MJ_PNP && Stack->MinorFunction==IRP_MN_REMOVE_DEVICE) {
    InterlockedExchange(&Device->Removing,UfsRemoveStarted);
    KeSetEvent(&Device->RemovalStarted,IO_NO_INCREMENT,FALSE);
    /* The lower stack may complete outstanding IRPs only on REMOVE. */
    IoSkipCurrentIrpStackLocation(Irp);
    Status=IoCallDriver(Device->Lower,Irp);
    IoReleaseRemoveLockAndWait(&Device->RemoveLock,Irp);
    MtkUfsPrmCleanup();
    IoDetachDevice(Device->Lower);
    if(Device->PowerWorkItem) {
      IoFreeWorkItem(Device->PowerWorkItem);
      Device->PowerWorkItem=NULL;
    }
    Device->Signature=0;
    IoDeleteDevice(DeviceObject);
    return Status;
  }
  if(Stack->MajorFunction==IRP_MJ_PNP && Stack->MinorFunction==IRP_MN_SURPRISE_REMOVAL) {
    InterlockedCompareExchange(&Device->Removing,UfsSurpriseRemoved,0);
    KeSetEvent(&Device->RemovalStarted,IO_NO_INCREMENT,FALSE);
  }
  Removing=InterlockedCompareExchange(&Device->Removing,0,0);
  if(Removing==UfsSurpriseRemoved &&
     (Stack->MajorFunction==IRP_MJ_PNP || Stack->MajorFunction==IRP_MJ_POWER ||
      Stack->MajorFunction==IRP_MJ_CLEANUP || Stack->MajorFunction==IRP_MJ_CLOSE)) goto Forward;
  if(Removing) {
    Irp->IoStatus.Status=STATUS_DEVICE_REMOVED; Irp->IoStatus.Information=0;
    IoCompleteRequest(Irp,IO_NO_INCREMENT);
    IoReleaseRemoveLock(&Device->RemoveLock,Irp);
    return STATUS_DEVICE_REMOVED;
  }
  if(Stack->MajorFunction==IRP_MJ_PNP && Stack->MinorFunction==IRP_MN_DEVICE_USAGE_NOTIFICATION)
    return MtkUfsUsageNotification(Device,Irp,Stack);
  if(Stack->MajorFunction==IRP_MJ_POWER && Stack->MinorFunction==IRP_MN_SET_POWER &&
     Stack->Parameters.Power.Type==SystemPowerState)
    InterlockedExchange(&Device->SystemHibernation,
      Stack->Parameters.Power.State.SystemState==PowerSystemHibernate);
  if(Stack->MajorFunction==IRP_MJ_POWER && Stack->MinorFunction==IRP_MN_SET_POWER &&
     Stack->Parameters.Power.Type==DevicePowerState &&
     Stack->Parameters.Power.State.DeviceState!=PowerDeviceD0 &&
     Stack->Parameters.Power.State.DeviceState!=PowerDeviceD3) {
    IoReleaseRemoveLock(&Device->RemoveLock,Irp);
    Irp->IoStatus.Status=STATUS_NOT_SUPPORTED; IoCompleteRequest(Irp,IO_NO_INCREMENT);
    return STATUS_NOT_SUPPORTED;
  }
  if(Stack->MajorFunction==IRP_MJ_POWER && Stack->MinorFunction==IRP_MN_SET_POWER &&
     Stack->Parameters.Power.Type==DevicePowerState &&
     (Stack->Parameters.Power.State.DeviceState==PowerDeviceD0 ||
      Stack->Parameters.Power.State.DeviceState==PowerDeviceD3)) {
    if(InterlockedCompareExchange(&Device->PowerWorkActive,1,0)!=0) {
      IoReleaseRemoveLock(&Device->RemoveLock,Irp);
      Irp->IoStatus.Status=STATUS_DEVICE_BUSY; IoCompleteRequest(Irp,IO_NO_INCREMENT); return STATUS_DEVICE_BUSY;
    }
    if(!Device->PowerWorkItem) {
      InterlockedExchange(&Device->PowerWorkActive,0);
      IoReleaseRemoveLock(&Device->RemoveLock,Irp);
      Irp->IoStatus.Status=STATUS_INSUFFICIENT_RESOURCES;
      IoCompleteRequest(Irp,IO_NO_INCREMENT);
      return STATUS_INSUFFICIENT_RESOURCES;
    }
    Device->PowerWorkIrp=Irp;
    IoMarkIrpPending(Irp);
    IoQueueWorkItem(Device->PowerWorkItem,MtkUfsPowerWorker,DelayedWorkQueue,Device);
    return STATUS_PENDING;
  }
Forward:
  IoCopyCurrentIrpStackLocationToNext(Irp);
  IoSetCompletionRoutine(Irp,MtkUfsPassComplete,Device,TRUE,TRUE,TRUE);
  if(Stack->MajorFunction==IRP_MJ_POWER) return PoCallDriver(Device->Lower,Irp);
  return IoCallDriver(Device->Lower,Irp);
}

static NTSTATUS MtkUfsPowerAddDevice(PDRIVER_OBJECT DriverObject,PDEVICE_OBJECT Pdo) {
    T70_TRACE_ENTRY();
  PDEVICE_OBJECT DeviceObject=NULL;
  MTK_UFS_POWER_DEVICE *Device;
  NTSTATUS Status;
  if(KeGetCurrentIrql()!=PASSIVE_LEVEL || !DriverObject || !Pdo) return (NTSTATUS)T70_TRACE_RESULT(STATUS_INVALID_PARAMETER);
  Status=MtkUfsCheckHardwareId(Pdo);
  if(!NT_SUCCESS(Status)) return (NTSTATUS)T70_TRACE_RESULT(MtkUfsPowerTrace("hardware ID",0,Status));
  Status=IoCreateDevice(DriverObject,sizeof(*Device),NULL,Pdo->DeviceType,FILE_DEVICE_SECURE_OPEN,FALSE,&DeviceObject);
  if(!NT_SUCCESS(Status)) return (NTSTATUS)T70_TRACE_RESULT(MtkUfsPowerTrace("create device",0,MtkUfsPowerExactStatus(Status)));
  Device=DeviceObject->DeviceExtension; RtlZeroMemory(Device,sizeof(*Device));
  Device->Signature=UFS_POWER_DEVICE_SIGNATURE; Device->Device=DeviceObject; Device->Pdo=Pdo;
  Device->PowerState=PowerDeviceD0;
  IoInitializeRemoveLock(&Device->RemoveLock,UFS_POWER_TAG,0,0);
  KeInitializeMutex(&Device->UsageMutex,0);
  KeInitializeSpinLock(&Device->MiniportLock);
  KeInitializeEvent(&Device->MiniportDone,NotificationEvent,FALSE);
  KeInitializeEvent(&Device->RemovalStarted,NotificationEvent,FALSE);
  Device->PowerWorkItem=IoAllocateWorkItem(DeviceObject);
  if(!Device->PowerWorkItem) { Status=MtkUfsPowerTrace("allocate power work item",0,STATUS_INSUFFICIENT_RESOURCES); goto Fail; }
  Status=IoAttachDeviceToDeviceStackSafe(DeviceObject,Pdo,&Device->Lower);
  if(!NT_SUCCESS(Status)) { Status=MtkUfsPowerTrace("attach lower stack",0,MtkUfsPowerExactStatus(Status)); goto Fail; }
  DeviceObject->Flags|=Device->Lower->Flags&(DO_BUFFERED_IO|DO_DIRECT_IO|DO_POWER_INRUSH|DO_POWER_PAGABLE);
  if(DeviceObject->Flags&DO_POWER_INRUSH) DeviceObject->Flags&=~DO_POWER_PAGABLE;
  Device->LowerPowerPagable=(BOOLEAN)((Device->Lower->Flags&DO_POWER_PAGABLE)!=0 &&
                                      !(DeviceObject->Flags&DO_POWER_INRUSH));
  if(DeviceObject->AlignmentRequirement<Device->Lower->AlignmentRequirement)
    DeviceObject->AlignmentRequirement=Device->Lower->AlignmentRequirement;
  DeviceObject->Flags&=~DO_DEVICE_INITIALIZING;
  return (NTSTATUS)T70_TRACE_RESULT(MtkUfsPowerTrace("add device complete",0,STATUS_SUCCESS));
Fail:
  if(Device->PowerWorkItem) {
    IoFreeWorkItem(Device->PowerWorkItem);
    Device->PowerWorkItem=NULL;
  }
  Device->Signature=0; IoDeleteDevice(DeviceObject); return (NTSTATUS)T70_TRACE_RESULT(Status);
}

static void MtkUfsPowerUnload(PDRIVER_OBJECT DriverObject) {
    T70_TRACE_ENTRY();
  UNREFERENCED_PARAMETER(DriverObject);
  MtkUfsPrmCleanup();
    T70_TRACE_DONE();
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject,PUNICODE_STRING RegistryPath) {
    T70_TRACE_ENTRY();
  ULONG I;
  UNREFERENCED_PARAMETER(RegistryPath);
  if(KeGetCurrentIrql()!=PASSIVE_LEVEL || !DriverObject || !DriverObject->DriverExtension || DriverObject->DeviceObject)
    return (NTSTATUS)T70_TRACE_RESULT(STATUS_INVALID_PARAMETER);
  for(I=0;I<=IRP_MJ_MAXIMUM_FUNCTION;I++) DriverObject->MajorFunction[I]=MtkUfsPowerDispatch;
  DriverObject->DriverExtension->AddDevice=MtkUfsPowerAddDevice;
  DriverObject->DriverUnload=MtkUfsPowerUnload;
  return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

#undef T70_TRACE_DRIVER
