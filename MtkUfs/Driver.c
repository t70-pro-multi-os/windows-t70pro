/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <ntddk.h>
#include <ntddscsi.h>
#include <storport.h>
#include <Library/MtkUfsTransport.h>
#include <Library/MtkUfsCore.h>
#include <Library/MtkUfsPower.h>
/* Initial-D0, legacy UFSHCI transport. No PCI/SMC guesses, clock/power/reset,
 * RPMB, boot LUs, firmware updates, OS hibernation or crash-dump resume support.
 * LU2 is presented as the sole Windows disk (BTL 0:0:0). No installation is authorized. */
#define UFS_MMIO 0x11270000ULL
#define UFS_MMIO_BYTES 0x2300U
#define UFS_HANDOFF 0x43f7f0b0ULL
#define UFS_TICK_US 10000U
#define UFS_INIT_TIMEOUT_100NS 10000000ULL
#define UFS_MAX_TIMEOUT_100NS 300000000ULL
#define UFS_HIBERN8_TIMEOUT_100NS 150000ULL
#define UFS_HIBERN8_POLL_US 1000U
#define UFS_STOP_RETRY_US 1000U
#define UFS_STOP_RETRY_MAX 100U
#define UFS_DPC_WORK_START 0x00000001U
#define UFS_DPC_WORK_INTERRUPT 0x00000002U
#define UFS_DPC_WORK_TIMER 0x00000004U
#define UFS_DPC_WORK_STOP 0x00000008U
#define UFS_DPC_WORK_RESTART 0x00000010U
#define UFS_DPC_WORK_INITIALIZE 0x00000020U
#define UFS_DPC_WORK_POWER 0x00000040U
#define UFS_POWER_TIMEOUT_100NS 50000000ULL
typedef struct {
  SRB_IO_CONTROL Header;
  UCHAR Request[MTK_UFS_POWER_REQUEST_BYTES];
} UFS_POWER_WIRE_BUFFER;
C_ASSERT(sizeof(SRB_IO_CONTROL)==28);
C_ASSERT(sizeof(UFS_POWER_WIRE_BUFFER)==92);
C_ASSERT(FIELD_OFFSET(UFS_POWER_WIRE_BUFFER,Request)==28);
C_ASSERT(sizeof(MTK_UFS_POWER_SRB_SIGNATURE)==RTL_FIELD_SIZE(SRB_IO_CONTROL,Signature)+1);

typedef enum {
  UfsPowerOpNone,
  UfsPowerOpPrepareDevice,
  UfsPowerOpStopHost,
  UfsPowerOpRestartHost
} UFS_POWER_OP;
typedef enum {
  UfsPowerPhaseIdle,
  UfsPowerPhaseWaitDrain,
  UfsPowerPhaseReadBkops,
  UfsPowerPhaseDisableBkops,
  UfsPowerPhaseVerifyBkops,
  UfsPowerPhaseFlush,
  UfsPowerPhasePowerDown,
  UfsPowerPhaseStopHost,
  UfsPowerPhaseStopPoll,
  UfsPowerPhaseRestartNop,
  UfsPowerPhaseRestartActive,
  UfsPowerPhaseRestartLiveActive,
  UfsPowerPhaseRestartCapacity
} UFS_POWER_PHASE;

typedef enum { UfsStopped, UfsStarting, UfsNop, UfsCapacity, UfsReady } UFS_STAGE;
typedef enum { UfsShutdownNone, UfsShutdownCache, UfsShutdownPowerDown, UfsShutdownHibernate8 } UFS_SHUTDOWN_PHASE;
typedef enum { UfsStopNone, UfsStopDisableHce, UfsStopDetachLists } UFS_STOP_MODE;
/* Initialization and stop events, kept like T70FindAdapter under
 * Services\MtkUfs\Parameters\Device as REG_BINARY T70Init, so a started
 * adapter without a disk can be explained from WinPE with reg query. Line is
 * the Driver.c source line of the event; Regs is the host controller at the
 * newest event; Busy and NoDevice count requests refused before Ready. */
#define UFS_NOTE_SLOTS 16U
#define UFS_RECORD_WRITES 64U
typedef struct {
  USHORT Line; UCHAR Stage, Status;
  ULONG Value, Ms;
} UFS_NOTE;
typedef struct {
  ULONG Version, Count, Writes, Busy, NoDevice, Reserved;
  ULONG Regs[20];
  UFS_NOTE Notes[UFS_NOTE_SLOTS];
} UFS_INIT_RECORD;
C_ASSERT(sizeof(UFS_NOTE)==12);
C_ASSERT(sizeof(UFS_INIT_RECORD)==24+80+12*UFS_NOTE_SLOTS);
typedef struct {
  STOR_DPC Dpc;
  PUCHAR Registers;
  PVOID Allocation;
  ULONGLONG Physical;
  volatile UCHAR *Dma;
  MTK_UFS_TRANSPORT Transport;
  PSCSI_REQUEST_BLOCK Pending;
  ULONGLONG Started, Timeout, PerformanceFrequency;
  UFS_STAGE Stage;
  BOOLEAN TimerArmed, DmaQuarantined, InitializationAttempted, Restartable;
  UCHAR CapacityAttempts;
  BOOLEAN PendingWrite, PendingShutdown, PendingModeSense6;
  UFS_SHUTDOWN_PHASE ShutdownPhase;
  BOOLEAN DpcInitialized, DpcScheduled, DpcRunning, TimerExpired;
  BOOLEAN StopRequested, StopRetryPending, StopPermanent, StopLinkDownSent;
  BOOLEAN IrqMaskUnverified;
  BOOLEAN StopRestartable, StopCompletePending;
  BOOLEAN RestartPending;
  UFS_STOP_MODE StopMode;
  UCHAR StopStatus;
  ULONG WorkFlags, LatchedInterrupts, StopAttempts;
  ULONG LastIs, LastIe, LastHce, LastRun, LastDoor;
  ULONG LastUtrlBaseLow, LastUtrlBaseHigh, LastUtmrlBaseLow, LastUtmrlBaseHigh;
  BOOLEAN PendingCommand;
  UCHAR PendingCdb[16];
  ULONG PendingCdbLength, PendingBytes;
  ULONGLONG MiniPowerGeneration;
  ULONGLONG MiniPowerOperationGeneration;
  ULONG MiniPowerState, MiniPowerResult;
  ULONG MiniPowerCapabilities, MiniPowerFlags;
  UFS_POWER_OP MiniPowerOperation, MiniPowerLastOperation;
  UFS_POWER_PHASE MiniPowerPhase;
  BOOLEAN MiniPowerActive, MiniPowerAdmissionClosed;
  ULONGLONG MiniPowerStarted;
  ULONG MiniPowerPolls;
  UFS_INIT_RECORD Record;
  ULONG FindHandoff[4], FindRegs[5];
  ULONGLONG RecordStart;
  PVOID RecordWorker;
  volatile LONG RecordQueued;
  BOOLEAN RecordDirty;
  BOOLEAN RegsFrozen;
} UFS_DEVICE;
HW_FIND_ADAPTER UfsFind;
HW_INITIALIZE UfsInitialize;
HW_STARTIO UfsStartIo;
HW_INTERRUPT UfsInterrupt;
HW_TIMER UfsTimer;
HW_RESET_BUS UfsReset;
HW_ADAPTER_CONTROL UfsControl;
DRIVER_INITIALIZE DriverEntry;
HW_PASSIVE_INITIALIZE_ROUTINE UfsPassiveInitialize;
HW_DPC_ROUTINE UfsDpc;

static uint32_t UfsRead(void *Context,uint32_t Offset) {
  UFS_DEVICE *D=Context;
  return StorPortReadRegisterUlong(D,(PULONG)(D->Registers+Offset));
}
static void UfsWrite(void *Context,uint32_t Offset,uint32_t Value) {
  UFS_DEVICE *D=Context;
  StorPortWriteRegisterUlong(D,(PULONG)(D->Registers+Offset),Value);
}
static void UfsFence(void *Context) { UNREFERENCED_PARAMETER(Context); KeMemoryBarrier(); }
static void UfsStall(void *Context,uint32_t Us) { UNREFERENCED_PARAMETER(Context); StorPortStallExecution(Us); }
static ULONGLONG UfsNow(UFS_DEVICE *D) {
  LARGE_INTEGER Counter;
  if(!D || !D->PerformanceFrequency ||
     StorPortQueryPerformanceCounter(D,NULL,&Counter)!=STOR_STATUS_SUCCESS || Counter.QuadPart<0)
    return MAXULONGLONG;
  return (ULONGLONG)Counter.QuadPart;
}
/* Milliseconds since boot from the performance counter; MAXULONG if unknown. */
static ULONG UfsBootMs(UFS_DEVICE *D) {
  LARGE_INTEGER Frequency,Counter;
  if(StorPortQueryPerformanceCounter(D,&Frequency,&Counter)!=STOR_STATUS_SUCCESS ||
     Frequency.QuadPart<=0 || Counter.QuadPart<0) return MAXULONG;
  return (ULONG)(((ULONGLONG)Counter.QuadPart/(ULONGLONG)Frequency.QuadPart)*1000ULL+
                 ((ULONGLONG)Counter.QuadPart%(ULONGLONG)Frequency.QuadPart)*1000ULL/
                 (ULONGLONG)Frequency.QuadPart);
}
static const USHORT UfsNoteRegs[20]={0x00,0x08,0x18,0x20,0x24,0x30,0x34,0x38,0x3c,0x40,
  0x44,0x48,0x50,0x54,0x58,0x60,0x70,0x74,0x78,0x80};
/* Any IRQL. Reads the controller only while its clocks are on: the same
 * registers the stop path already reads. The UIC error code slots hold the
 * transport's last read of those read-to-clear registers. */
static void UfsNoteAt(UFS_DEVICE *D,ULONG Line,ULONG Status,ULONG Value) {
  UFS_NOTE *N; ULONGLONG Now,Elapsed; ULONG I;
  if(!D) return;
  N=&D->Record.Notes[D->Record.Count%UFS_NOTE_SLOTS];
  N->Line=(USHORT)Line; N->Stage=(UCHAR)D->Stage; N->Status=(UCHAR)Status; N->Value=Value;
  /* Milliseconds since boot, comparable with the MtkSd T70Slot record. */
  Now=UfsNow(D);
  if(Now==MAXULONGLONG || !D->PerformanceFrequency) N->Ms=MAXULONG;
  else {
    Elapsed=Now;
    N->Ms=(ULONG)((Elapsed/D->PerformanceFrequency)*1000ULL+
                  (Elapsed%D->PerformanceFrequency)*1000ULL/D->PerformanceFrequency);
  }
  /* After a transport fault the snapshot keeps the registers of that moment
   * (the UIC error codes clear when read); the stop path must not replace it. */
  if(D->Registers && !D->RegsFrozen && D->MiniPowerState!=MtkUfsMiniPowerHostStopped)
    for(I=0;I<RTL_NUMBER_OF(UfsNoteRegs);I++)
      D->Record.Regs[I]=(UfsNoteRegs[I]>=0x38 && UfsNoteRegs[I]<=0x48)?
        D->Transport.Uec[(UfsNoteRegs[I]-0x38)/4]:UfsRead(D,UfsNoteRegs[I]);
  D->Record.Count++; D->RecordDirty=TRUE;
}
#define UfsNote(D,Status,Value) UfsNoteAt((D),__LINE__,(ULONG)(Status),(ULONG)(Value))
static BOOLEAN UfsTimedOut(UFS_DEVICE *D,ULONGLONG Started,ULONGLONG Timeout100ns) {
  ULONGLONG Now,Seconds,Remainder,Limit,Frequency;
  if(Started==MAXULONGLONG || !D || !(Frequency=D->PerformanceFrequency)) return TRUE;
  Now=UfsNow(D);
  if(Now==MAXULONGLONG || Now<Started) return TRUE;
  Seconds=Timeout100ns/10000000ULL; Remainder=Timeout100ns%10000000ULL;
  if((Seconds && Frequency>MAXULONGLONG/Seconds) ||
     (Remainder && Frequency>MAXULONGLONG/Remainder)) return TRUE;
  Limit=Seconds*Frequency;
  Remainder=(Remainder*Frequency)/10000000ULL;
  if(Remainder>MAXULONGLONG-Limit) return TRUE;
  Limit+=Remainder;
  return (BOOLEAN)(Now-Started>=Limit);
}
static void UfsLockInterrupt(UFS_DEVICE *D,PSTOR_LOCK_HANDLE H) {
  StorPortAcquireSpinLock(D,InterruptLock,NULL,H);
}
static void UfsUnlockInterrupt(UFS_DEVICE *D,PSTOR_LOCK_HANDLE H) {
  StorPortReleaseSpinLock(D,H);
}
static void UfsQueueDpcLocked(UFS_DEVICE *D,ULONG Work) {
  D->WorkFlags|=Work;
  if(D->DpcInitialized && !D->DpcScheduled && !D->DpcRunning) {
    D->DpcScheduled=TRUE;
    /* FALSE means this DPC object is already queued, not a queue failure. */
    (void)StorPortIssueDpc(D,&D->Dpc,NULL,NULL);
  }
}
static void UfsArmLocked(UFS_DEVICE *D) {
  if(!D->TimerArmed &&
     ((D->Stage!=UfsStopped && D->Transport.Active) || D->StopRetryPending ||
      D->MiniPowerActive ||
      (D->PendingShutdown && D->ShutdownPhase==UfsShutdownHibernate8))) {
    D->TimerArmed=TRUE;
    StorPortNotification(RequestTimerCall,D,UfsTimer,
      (D->StopRetryPending || (D->PendingShutdown && D->ShutdownPhase==UfsShutdownHibernate8) ||
       D->Transport.StopInProgress)?
      UFS_STOP_RETRY_US:UFS_TICK_US);
  }
}
static void UfsCancelTimerLocked(UFS_DEVICE *D) {
  if(D->TimerArmed) {
    D->TimerArmed=FALSE;
    StorPortNotification(RequestTimerCall,D,UfsTimer,0);
  }
}
static void UfsComplete(UFS_DEVICE *D,PSCSI_REQUEST_BLOCK S,UCHAR Status,ULONG Bytes) {
  S->SrbStatus=Status;
  // Storport resubmits a busy SRB with the original transfer parameters.
  if(Status!=SRB_STATUS_BUSY) S->DataTransferLength=Bytes;
  StorPortNotification(RequestComplete,D,S);
}
static void UfsSense(UFS_DEVICE *D,PSCSI_REQUEST_BLOCK S,UCHAR Key,UCHAR Asc) {
  UCHAR Sense[18]={0x70,0,0,0,0,0,0,10}; ULONG N;
  Sense[2]=Key; Sense[12]=Asc; S->ScsiStatus=2;
  N=S->SenseInfoBufferLength<sizeof(Sense)?S->SenseInfoBufferLength:(ULONG)sizeof(Sense);
  if(N && S->SenseInfoBuffer) {
    RtlCopyMemory(S->SenseInfoBuffer,Sense,N);
    S->SenseInfoBufferLength=(UCHAR)N;
    UfsComplete(D,S,SRB_STATUS_ERROR|SRB_STATUS_AUTOSENSE_VALID,0);
  } else UfsComplete(D,S,SRB_STATUS_ERROR,0);
}
static void UfsRequestStopLockedAt(UFS_DEVICE *D,UCHAR Status,UFS_STOP_MODE Mode,ULONG Line);
#define UfsRequestStopLocked(D,S,M) UfsRequestStopLockedAt((D),(S),(M),__LINE__)
static void UfsPowerService(UFS_DEVICE *D);
static BOOLEAN UfsQueueInitialWorkLocked(PVOID Extension,PVOID Context) {
  UFS_DEVICE *D=Extension;
  UNREFERENCED_PARAMETER(Context);
  if(!D || !D->DpcInitialized || D->DmaQuarantined || D->Stage!=UfsStarting ||
     D->StopRequested || D->DpcRunning || D->DpcScheduled) return FALSE;
  UfsQueueDpcLocked(D,UFS_DPC_WORK_INITIALIZE);
  return TRUE;
}
static BOOLEAN UfsMarkInitFailedLocked(PVOID Extension,PVOID Context) {
  UFS_DEVICE *D=Extension;
  UNREFERENCED_PARAMETER(Context);
  if(D && D->Stage==UfsStarting && !D->Transport.Attached) D->Stage=UfsStopped;
  return TRUE;
}
/* Linux ufshcd_check_errors on the bits the ISR latched: fatal interrupts and
 * a DL PA_INIT error need a host reset; other UIC errors (lane errors,
 * LINERESET, NL/TL/DME) are logged and the bit is consumed. */
static BOOLEAN UfsLatchedErrorsFatal(UFS_DEVICE *D) {
  ULONG Latched=D->LatchedInterrupts&MTK_UFS_ERROR_INTERRUPTS;
  if(!Latched) return FALSE;
  if(MtkUfsTransportErrorsFatal(&D->Transport,Latched)) return TRUE;
  D->LatchedInterrupts&=~MTK_UFS_UIC_ERROR_INTERRUPT;
  return FALSE;
}
static BOOLEAN UfsCompletePending(UFS_DEVICE *D,PSCSI_REQUEST_BLOCK S,UCHAR Status,ULONG Bytes) {
  STOR_LOCK_HANDLE Lock;
  UfsLockInterrupt(D,&Lock);
  if(UfsLatchedErrorsFatal(D) || D->IrqMaskUnverified) {
    UfsRequestStopLocked(D,SRB_STATUS_ERROR,UfsStopDisableHce);
    UfsUnlockInterrupt(D,&Lock);
    return FALSE;
  }
  if(D->Pending!=S || D->StopRequested) {
    UfsUnlockInterrupt(D,&Lock);
    return FALSE;
  }
  D->Pending=NULL; D->PendingCommand=FALSE; D->PendingWrite=FALSE;
  D->PendingShutdown=FALSE; D->ShutdownPhase=UfsShutdownNone;
  UfsUnlockInterrupt(D,&Lock);
  UfsComplete(D,S,Status,Bytes);
  return TRUE;
}
static void UfsRequestStopLockedAt(UFS_DEVICE *D,UCHAR Status,UFS_STOP_MODE Mode,ULONG Line) {
  if(!D->StopRequested) {
    UfsNoteAt(D,Line,Status,(ULONG)Mode);
    D->StopRequested=TRUE; D->StopMode=Mode; D->StopStatus=Status;
    D->StopAttempts=0; D->StopPermanent=FALSE; D->StopRetryPending=TRUE;
    D->Stage=UfsStopped; D->Restartable=FALSE; D->DmaQuarantined=TRUE;
    D->PendingCommand=FALSE; D->PendingShutdown=FALSE; D->ShutdownPhase=UfsShutdownNone;
    D->StopCompletePending=(BOOLEAN)(D->Pending!=NULL);
    UfsCancelTimerLocked(D);
  } else if(Status!=SRB_STATUS_SUCCESS) {
    D->StopStatus=Status;
  }
  if(!D->DpcRunning) UfsQueueDpcLocked(D,UFS_DPC_WORK_STOP);
}
static void UfsStopAt(UFS_DEVICE *D,UCHAR Status,ULONG Line) {
  STOR_LOCK_HANDLE Lock;
  UfsLockInterrupt(D,&Lock);
  UfsRequestStopLockedAt(D,Status,UfsStopDisableHce,Line);
  UfsUnlockInterrupt(D,&Lock);
}
#define UfsStop(D,S) UfsStopAt((D),(S),__LINE__)
static void UfsShutdownStopAndComplete(UFS_DEVICE *D,PSCSI_REQUEST_BLOCK S,UCHAR Status) {
  if(D->Pending!=S) return;
  UfsStop(D,Status);
}
static BOOLEAN UfsDumpRequested(PCHAR Arguments) {
  static const CHAR Pattern[]="dump=1";
  PCHAR P;
  if(!Arguments) return FALSE;
  for(P=Arguments;*P;P++) {
    const CHAR *A=P,*B=Pattern;
    while(*A && *B && *A==*B) { A++; B++; }
    if(!*B) return TRUE;
  }
  return FALSE;
}
/* What HwFindAdapter saw, kept under Services\MtkUfs\Parameters\Device as
 * REG_BINARY T70FindAdapter: no screen output, readable from WinPE with
 * reg query. Reason 0 is FOUND; the other values name the refusing check. */
#ifndef REG_BINARY
#define REG_BINARY 3
#endif
enum { UfsFindOk, UfsFindConfig, UfsFindRanges, UfsFindNotMemory, UfsFindUnknownRange,
  UfsFindNoRegisters, UfsFindNoHandoff, UfsFindDump, UfsFindHandoffRecord, UfsFindMapHandoff,
  UfsFindMapRegisters, UfsFindDma };
/* Version 2 adds the handoff record words and the host controller as
 * HwFindAdapter first saw them (HCE, HCS, IS, AHIT, UTRLBA), and the time
 * since boot in milliseconds, so a controller found disabled can be told
 * apart from one disabled later. */
typedef struct {
  ULONG Version,Reason,Length,Ranges,Mode,Level,Vector,Interface;
  struct { ULONGLONG Start; ULONG Length,InMemory; } Range[2];
  ULONG Handoff[4];
  ULONG Hce,Hcs,Is,Ahit,UtrlBase,BootMs;
} UFS_FIND_RECORD;
/* The fields read below lie inside every PORT_CONFIGURATION_INFORMATION. */
#define UFS_CONFIG_HEAD_BYTES RTL_SIZEOF_THROUGH_FIELD(PORT_CONFIGURATION_INFORMATION,AccessRanges)
/* The fields this miniport sets; a shorter structure is refused. */
#define UFS_CONFIG_USED_BYTES RTL_SIZEOF_THROUGH_FIELD(PORT_CONFIGURATION_INFORMATION,InitialLunQueueDepth)
static ULONG UfsFindRecord(PVOID Extension,PPORT_CONFIGURATION_INFORMATION Config,ULONG Reason,ULONG Return) {
  UFS_FIND_RECORD R; ULONG I,Bytes=sizeof(R); PUCHAR Buffer;
  RtlZeroMemory(&R,sizeof(R)); R.Version=2; R.Reason=Reason;
  if(Extension) {
    UFS_DEVICE *D=Extension;
    RtlCopyMemory(R.Handoff,D->FindHandoff,sizeof(R.Handoff));
    R.Hce=D->FindRegs[0]; R.Hcs=D->FindRegs[1]; R.Is=D->FindRegs[2];
    R.Ahit=D->FindRegs[3]; R.UtrlBase=D->FindRegs[4];
    R.BootMs=UfsBootMs(D);
  }
  if(Config && Config->Length>=UFS_CONFIG_HEAD_BYTES) {
    R.Length=Config->Length; R.Ranges=Config->NumberOfAccessRanges; R.Mode=(ULONG)Config->InterruptMode;
    R.Level=Config->BusInterruptLevel; R.Vector=Config->BusInterruptVector;
    R.Interface=(ULONG)Config->AdapterInterfaceType;
    if(Config->AccessRanges) for(I=0;I<Config->NumberOfAccessRanges && I<2;I++) {
      R.Range[I].Start=(ULONGLONG)(*Config->AccessRanges)[I].RangeStart.QuadPart;
      R.Range[I].Length=(*Config->AccessRanges)[I].RangeLength;
      R.Range[I].InMemory=(*Config->AccessRanges)[I].RangeInMemory;
    }
  }
  Buffer=StorPortAllocateRegistryBuffer(Extension,&Bytes);
  if(Buffer) {
    if(Bytes>=sizeof(R)) {
      RtlCopyMemory(Buffer,&R,sizeof(R));
      (VOID)StorPortRegistryWrite(Extension,(PUCHAR)"T70FindAdapter",1,REG_BINARY,Buffer,sizeof(R));
    }
    StorPortFreeRegistryBuffer(Extension,Buffer);
  }
  return Return;
}
static BOOLEAN UfsRecordCopyLocked(PVOID Extension,PVOID Context) {
  UFS_DEVICE *D=Extension;
  D->Record.Writes++;
  RtlCopyMemory(Context,&D->Record,sizeof(D->Record));
  D->RecordDirty=FALSE;
  return TRUE;
}
/* PASSIVE_LEVEL system worker: StorPortRegistryWrite refuses any higher IRQL.
 * The queued item holds the adapter device object, so the driver cannot
 * unload under it. */
HW_WORKITEM UfsRecordWork;
VOID UfsRecordWork(PVOID Extension,PVOID Context,PVOID Worker) {
  UFS_DEVICE *D=Extension;
  UFS_INIT_RECORD R;
  PUCHAR Buffer;
  ULONG Bytes,Round;
  UNREFERENCED_PARAMETER(Context); UNREFERENCED_PARAMETER(Worker);
  for(Round=0;Round<4 && D->RecordDirty && D->Record.Writes<UFS_RECORD_WRITES;Round++) {
    if(!StorPortSynchronizeAccess(D,UfsRecordCopyLocked,&R)) break;
    Bytes=sizeof(R); Buffer=StorPortAllocateRegistryBuffer(D,&Bytes);
    if(!Buffer) break;
    if(Bytes>=sizeof(R)) {
      RtlCopyMemory(Buffer,&R,sizeof(R));
      (VOID)StorPortRegistryWrite(D,(PUCHAR)"T70Init",1,REG_BINARY,Buffer,sizeof(R));
    }
    StorPortFreeRegistryBuffer(D,Buffer);
  }
  InterlockedExchange(&D->RecordQueued,0);
}
/* DISPATCH_LEVEL or lower, never with the interrupt lock held. */
static void UfsRecordFlush(UFS_DEVICE *D) {
  if(!D->RecordDirty || !D->RecordWorker || D->Record.Writes>=UFS_RECORD_WRITES) return;
  if(InterlockedCompareExchange(&D->RecordQueued,1,0)!=0) return;
  if(StorPortQueueWorkItem(D,UfsRecordWork,D->RecordWorker,NULL)!=STOR_STATUS_SUCCESS)
    InterlockedExchange(&D->RecordQueued,0);
}
ULONG UfsFind(PVOID Extension,PVOID Context,PVOID BusInfo,PCHAR Arguments,
  PPORT_CONFIGURATION_INFORMATION Config,PBOOLEAN Again) {
  UFS_DEVICE *D=Extension;
  PACCESS_RANGE Ranges;
  volatile ULONG *Handoff=NULL;
  STOR_PHYSICAL_ADDRESS Address,Physical,AlignedPhysical;
  ULONG I,RegIndex=MAXULONG,HandIndex=MAXULONG,Contiguous,Offset;
  UNREFERENCED_PARAMETER(Context); UNREFERENCED_PARAMETER(BusInfo);
  if(!D || !Again) return SP_RETURN_BAD_CONFIG;
  *Again=FALSE;
  if(UfsDumpRequested(Arguments)) return UfsFindRecord(D,Config,UfsFindDump,SP_RETURN_BAD_CONFIG);
  /* Storport connects the _CRS interrupt itself; the legacy InterruptMode and
   * BusInterruptLevel/Vector fields are not this miniport's to check (on the
   * T70 they failed START with 0xC0000182 although _CRS was exact). */
  if(!Config || Config->Length<UFS_CONFIG_USED_BYTES)
    return UfsFindRecord(D,Config,UfsFindConfig,SP_RETURN_BAD_CONFIG);
  if(!Config->AccessRanges || !Config->NumberOfAccessRanges)
    return UfsFindRecord(D,Config,UfsFindRanges,SP_RETURN_BAD_CONFIG);
  Ranges=*Config->AccessRanges;
  /* HW_INITIALIZATION_DATA asks for two ranges; an empty slot is unused. */
  for(I=0;I<Config->NumberOfAccessRanges && I<2;I++) {
    ULONGLONG Start=(ULONGLONG)Ranges[I].RangeStart.QuadPart;
    if(!Ranges[I].RangeLength) continue;
    if(!Ranges[I].RangeInMemory) return UfsFindRecord(D,Config,UfsFindNotMemory,SP_RETURN_BAD_CONFIG);
    if(Start==UFS_MMIO && RegIndex==MAXULONG && Ranges[I].RangeLength>=UFS_MMIO_BYTES) RegIndex=I;
    else if(Start==UFS_HANDOFF && HandIndex==MAXULONG && Ranges[I].RangeLength>=16) HandIndex=I;
    else return UfsFindRecord(D,Config,UfsFindUnknownRange,SP_RETURN_BAD_CONFIG);
  }
  if(RegIndex==MAXULONG) return UfsFindRecord(D,Config,UfsFindNoRegisters,SP_RETURN_BAD_CONFIG);
  if(HandIndex==MAXULONG) return UfsFindRecord(D,Config,UfsFindNoHandoff,SP_RETURN_BAD_CONFIG);
  RtlZeroMemory(D,sizeof(*D));
  Address.QuadPart=UFS_HANDOFF;
  Handoff=StorPortGetDeviceBase(D,Config->AdapterInterfaceType,Config->SystemIoBusNumber,Address,16,FALSE);
  if(!Handoff) return UfsFindRecord(D,Config,UfsFindMapHandoff,SP_RETURN_ERROR);
  { ULONG I;
    for(I=0;I<4;I++) D->FindHandoff[I]=StorPortReadRegisterUlong(D,(PULONG)(Handoff+I)); }
  if(StorPortReadRegisterUlong(D,(PULONG)Handoff)!=1 ||
     StorPortReadRegisterUlong(D,(PULONG)(Handoff+1))!=(ULONG)UFS_MMIO ||
     StorPortReadRegisterUlong(D,(PULONG)(Handoff+2))!=MTK_UFS_USER_LUN ||
     StorPortReadRegisterUlong(D,(PULONG)(Handoff+3))!=1 ||
     StorPortReadRegisterUlong(D,(PULONG)Handoff)!=1) {
    StorPortFreeDeviceBase(D,(PVOID)Handoff);
    return UfsFindRecord(D,Config,UfsFindHandoffRecord,SP_RETURN_NOT_FOUND);
  }
  StorPortFreeDeviceBase(D,(PVOID)Handoff);
  Address.QuadPart=UFS_MMIO;
  D->Registers=StorPortGetDeviceBase(D,Config->AdapterInterfaceType,Config->SystemIoBusNumber,Address,UFS_MMIO_BYTES,FALSE);
  if(!D->Registers) return UfsFindRecord(D,Config,UfsFindMapRegisters,SP_RETURN_ERROR);
  D->FindRegs[0]=UfsRead(D,0x34); D->FindRegs[1]=UfsRead(D,0x30); D->FindRegs[2]=UfsRead(D,0x20);
  D->FindRegs[3]=UfsRead(D,0x18); D->FindRegs[4]=UfsRead(D,0x50);
  Config->NumberOfBuses=1; Config->MaximumNumberOfTargets=1; Config->MaximumNumberOfLogicalUnits=1;
  Config->InitiatorBusId[0]=0xff;
  Config->MaximumTransferLength=MTK_UFS_DATA_BYTES; Config->NumberOfPhysicalBreaks=33;
  Config->ScatterGather=TRUE; Config->Master=TRUE;
  Config->MapBuffers=STOR_MAP_ALL_BUFFERS_INCLUDING_READ_WRITE;
  /* Storport fails START with STATUS_DEVICE_CONFIGURATION_ERROR (0xC0000182)
   * after HwFindAdapter returns FOUND unless NeedPhysicalAddresses,
   * TaggedQueuing, ScatterGather and Master are all TRUE (WinPE 26100
   * storport.sys). One request at a time still holds: MaxNumberOfIO,
   * MaxIOsPerLun and InitialLunQueueDepth are 1. */
  Config->NeedPhysicalAddresses=TRUE; Config->TaggedQueuing=TRUE;
  Config->AutoRequestSense=TRUE; Config->MultipleRequestPerLu=FALSE;
  Config->SynchronizationModel=StorSynchronizeFullDuplex; Config->VirtualDevice=FALSE;
  Config->Dma64BitAddresses=SCSI_DMA64_MINIPORT_FULL64BIT_SUPPORTED; Config->DmaAddressWidth=36;
  Config->MaxNumberOfIO=1; Config->MaxIOsPerLun=1; Config->InitialLunQueueDepth=1;
  Config->SrbType=SRB_TYPE_SCSI_REQUEST_BLOCK; Config->AddressType=STORAGE_ADDRESS_TYPE_BTL8;
  D->Allocation=StorPortGetUncachedExtension(D,Config,MTK_UFS_DMA_BYTES+1023);
  if(!D->Allocation) goto Fail;
  Contiguous=MTK_UFS_DMA_BYTES+1023;
  Physical=StorPortGetPhysicalAddress(D,NULL,D->Allocation,&Contiguous);
  Offset=(ULONG)((0-(ULONGLONG)Physical.QuadPart)&1023U);
  if(Contiguous<MTK_UFS_DMA_BYTES+Offset || (ULONGLONG)Physical.QuadPart>MAXULONGLONG-Offset) goto Fail;
  D->Dma=(volatile UCHAR *)D->Allocation+Offset;
  Contiguous=MTK_UFS_DMA_BYTES;
  AlignedPhysical=StorPortGetPhysicalAddress(D,NULL,(PVOID)D->Dma,&Contiguous);
  if(Contiguous<MTK_UFS_DMA_BYTES || AlignedPhysical.QuadPart!=Physical.QuadPart+Offset ||
     ((ULONGLONG)AlignedPhysical.QuadPart&1023U) || ((ULONG_PTR)D->Dma&7U) ||
     (ULONGLONG)AlignedPhysical.QuadPart>=0x1000000000ULL ||
     MTK_UFS_DMA_BYTES>0x1000000000ULL-(ULONGLONG)AlignedPhysical.QuadPart) goto Fail;
  D->Physical=(ULONGLONG)AlignedPhysical.QuadPart;
  return UfsFindRecord(D,Config,UfsFindOk,SP_RETURN_FOUND);
Fail:
  if(D->Transport.Attached) UfsStop(D,SRB_STATUS_ERROR);
  if(!D->DmaQuarantined) { StorPortFreeDeviceBase(D,D->Registers); D->Registers=NULL; }
  return UfsFindRecord(D,Config,UfsFindDma,SP_RETURN_ERROR);
}
BOOLEAN UfsInitialize(PVOID Extension) {
  UFS_DEVICE *D=Extension;
  LARGE_INTEGER Frequency,Counter;
  BOOLEAN Enabled;
  if(!D || !D->Registers || !D->Dma || D->DmaQuarantined || D->InitializationAttempted) return FALSE;
  if(StorPortQueryPerformanceCounter(D,&Frequency,&Counter)!=STOR_STATUS_SUCCESS ||
     Frequency.QuadPart<=0 || Counter.QuadPart<0) return FALSE;
  D->PerformanceFrequency=(ULONGLONG)Frequency.QuadPart;
  D->InitializationAttempted=TRUE; D->TimerArmed=FALSE; D->Stage=UfsStarting;
  D->Record.Version=1; D->RecordStart=UfsNow(D);
  Enabled=StorPortEnablePassiveInitialization(D,UfsPassiveInitialize);
  if(!Enabled) D->Stage=UfsStopped;
  UfsNote(D,Enabled,0);
  return Enabled;
}
static BOOLEAN UfsStartTransport(UFS_DEVICE *D,BOOLEAN RestartStopped) {
  MTK_UFS_TRANSPORT_IO Io={D,UfsRead,UfsWrite,UfsFence,UfsStall};
  MTK_UFS_TRANSPORT Fresh={0},*Transport=&D->Transport;
  STOR_LOCK_HANDLE Lock;
  BOOLEAN Enabled;
  MTK_UFS_IO_STATUS Status;
  if(RestartStopped) {
    /* Only the generation-checked private resume may replace a completely
     * stopped transport. Keep the fault latch for generic/error restarts. */
    if(!D->MiniPowerActive || D->MiniPowerOperation!=UfsPowerOpRestartHost ||
       D->MiniPowerPhase!=UfsPowerPhaseRestartNop ||
       D->MiniPowerState!=MtkUfsMiniPowerHostRestarting ||
       D->MiniPowerLastOperation!=UfsPowerOpStopHost ||
       D->MiniPowerFlags!=MTK_UFS_POWER_DEVICE_DOWN_ACKED ||
       !D->MiniPowerAdmissionClosed || D->Stage!=UfsStopped || D->DmaQuarantined ||
       D->Transport.Attached || D->Transport.Active || D->Transport.StopInProgress ||
       D->Transport.UicPending || D->Transport.Hibernate8CommandDone) return FALSE;
    Transport=&Fresh;
  }
  /* Attach validates PRM's fresh live-HCE/idle-list contract before writes.
   * If a write partially acquires ownership, publish it even on failure so
   * the existing stop/quarantine path retains the DMA allocation. */
  Status=MtkUfsTransportAttach(Transport,&Io,D->Dma,MTK_UFS_DMA_BYTES,D->Physical);
  UfsNote(D,Status,RestartStopped);
  if(RestartStopped && Fresh.Attached) D->Transport=Fresh;
  if(Status!=MtkUfsIoSuccess) {
    D->Stage=UfsStopped;
    if(D->Transport.Attached) UfsStop(D,SRB_STATUS_ERROR);
    return FALSE;
  }
  Status=MtkUfsTransportNop(&D->Transport);
  if(Status!=MtkUfsIoSuccess) { UfsNote(D,Status,0); UfsStop(D,SRB_STATUS_ERROR); return FALSE; }
  D->Stage=UfsNop; D->CapacityAttempts=1; D->Started=UfsNow(D); D->Timeout=UFS_INIT_TIMEOUT_100NS;
  UfsLockInterrupt(D,&Lock);
  UfsWrite(D,0x24,MTK_UFS_INTERRUPTS); UfsFence(D);
  Enabled=(BOOLEAN)(UfsRead(D,0x24)==MTK_UFS_INTERRUPTS);
  UfsUnlockInterrupt(D,&Lock);
  if(!Enabled) { UfsStop(D,SRB_STATUS_ERROR); return FALSE; }
  UfsNote(D,0,0);
  return TRUE;
}
static ULONG UfsMiniResult(ULONG Result) {
  return Result<=MtkUfsPowerBusy?Result:MtkUfsPowerIoError;
}
static BOOLEAN UfsPowerInputZero(const MTK_UFS_POWER_REQUEST *R) {
  ULONG I;
  if(R->Flags || R->State || R->Result || R->Capabilities) return FALSE;
  for(I=0;I<RTL_NUMBER_OF(R->Reserved);I++) if(R->Reserved[I]) return FALSE;
  return TRUE;
}
static void UfsMiniportControlRequest(UFS_DEVICE *D,PSCSI_REQUEST_BLOCK S) {
  PSRB_IO_CONTROL C;
  MTK_UFS_POWER_REQUEST *R;
  MTK_UFS_POWER_REQUEST LocalRequest;
  ULONG Result=MtkUfsPowerInvalid;
  ULONG Bytes=sizeof(SRB_IO_CONTROL)+sizeof(MTK_UFS_POWER_REQUEST);
  ULONG I;
  ULONGLONG InputGeneration;
  USHORT InputOperation;
  UFS_POWER_OP Op;
  BOOLEAN LiveResume=FALSE;
  if(!S->DataBuffer || S->DataTransferLength!=Bytes) {
    S->SrbStatus=SRB_STATUS_INVALID_REQUEST; S->DataTransferLength=0;
    StorPortNotification(RequestComplete,D,S); return;
  }
  C=(PSRB_IO_CONTROL)S->DataBuffer; R=&LocalRequest;
  RtlCopyMemory(R,(PUCHAR)S->DataBuffer+sizeof(*C),sizeof(*R));
  if(C->HeaderLength!=sizeof(*C) || C->ControlCode!=MTK_UFS_POWER_SRB_CONTROL_CODE ||
     C->ReturnCode || C->Length!=sizeof(*R) || R->Size!=sizeof(*R) || R->Version!=MTK_UFS_POWER_VERSION ||
     !UfsPowerInputZero(R)) {
    C->ReturnCode=MtkUfsPowerInvalid; S->SrbStatus=SRB_STATUS_INVALID_REQUEST;
    S->DataTransferLength=Bytes; StorPortNotification(RequestComplete,D,S); return;
  }
  for(I=0;I<sizeof(C->Signature);I++) {
    /* Eight signature bytes plus the literal's NUL; only the first eight are compared. */
    static const UCHAR Signature[sizeof(MTK_UFS_POWER_SRB_SIGNATURE)]=MTK_UFS_POWER_SRB_SIGNATURE;
    if(C->Signature[I]!=Signature[I]) break;
  }
  if(I!=sizeof(C->Signature)) {
    C->ReturnCode=MtkUfsPowerInvalid; S->SrbStatus=SRB_STATUS_INVALID_REQUEST;
    S->DataTransferLength=Bytes; StorPortNotification(RequestComplete,D,S); return;
  }
  InputGeneration=R->Generation; InputOperation=R->Operation;
  Op=InputOperation==MtkUfsMiniPowerPrepareDevice?UfsPowerOpPrepareDevice:
     InputOperation==MtkUfsMiniPowerStopHost?UfsPowerOpStopHost:
     InputOperation==MtkUfsMiniPowerRestartHost?UfsPowerOpRestartHost:UfsPowerOpNone;
  LiveResume=(BOOLEAN)(Op==UfsPowerOpRestartHost &&
    D->MiniPowerState==MtkUfsMiniPowerDevicePrepared &&
    D->MiniPowerFlags==MTK_UFS_POWER_DEVICE_DOWN_ACKED && D->Stage==UfsReady &&
    D->Transport.Attached && !D->Transport.Active && !D->Transport.UicPending &&
    !D->Transport.Hibernate8CommandDone && !D->Transport.StopInProgress);
  if(InputOperation==MtkUfsMiniPowerQuery) {
    Result=InputGeneration!=0?MtkUfsPowerInvalid:
      (D->MiniPowerState==0?MtkUfsPowerBusy:MtkUfsPowerSuccess);
  } else if(Op==UfsPowerOpNone) {
    Result=MtkUfsPowerUnsupported;
  } else if(D->MiniPowerActive) {
    Result=(Op==D->MiniPowerOperation && InputGeneration==D->MiniPowerOperationGeneration)?
      MtkUfsPowerInProgress:
      (InputGeneration!=D->MiniPowerGeneration?MtkUfsPowerStaleGeneration:MtkUfsPowerBusy);
  } else if(Op==D->MiniPowerLastOperation && InputGeneration==D->MiniPowerOperationGeneration) {
    Result=D->MiniPowerResult;
  } else if(InputGeneration!=D->MiniPowerGeneration) {
    Result=MtkUfsPowerStaleGeneration;
  } else if(D->MiniPowerGeneration==MAXULONGLONG) {
    Result=MtkUfsPowerBusy;
  } else if((Op==UfsPowerOpPrepareDevice && D->MiniPowerState!=MtkUfsMiniPowerActive) ||
            (Op==UfsPowerOpStopHost && D->MiniPowerState!=MtkUfsMiniPowerDevicePrepared) ||
            (Op==UfsPowerOpRestartHost && D->MiniPowerState!=MtkUfsMiniPowerHostStopped && !LiveResume)) {
    Result=MtkUfsPowerWrongState;
  } else if((Op==UfsPowerOpPrepareDevice && (D->Stage!=UfsReady || !D->Transport.Attached)) ||
            (Op==UfsPowerOpStopHost && (D->Stage!=UfsReady || !D->Transport.Attached ||
              D->Transport.Active || !(D->MiniPowerFlags&MTK_UFS_POWER_DEVICE_DOWN_ACKED)))) {
    Result=MtkUfsPowerWrongState;
  } else if(Op==UfsPowerOpRestartHost &&
            ((!LiveResume && (D->Stage!=UfsStopped || D->Transport.Attached)) ||
             (LiveResume && (D->Stage!=UfsReady || !D->Transport.Attached || D->Transport.Active ||
              D->Transport.UicPending || D->Transport.Hibernate8CommandDone ||
              D->Transport.StopInProgress || D->DmaQuarantined)))) {
    Result=MtkUfsPowerWrongState;
  } else if(!D->Registers || !D->Dma || D->DmaQuarantined) {
    Result=MtkUfsPowerIoError;
  } else {
    D->MiniPowerGeneration++;
    D->MiniPowerOperationGeneration=D->MiniPowerGeneration;
    D->MiniPowerOperation=Op; D->MiniPowerActive=TRUE;
    D->MiniPowerStarted=UfsNow(D); D->MiniPowerResult=MtkUfsPowerInProgress;
    D->MiniPowerPhase=(Op==UfsPowerOpPrepareDevice)?UfsPowerPhaseWaitDrain:
      (Op==UfsPowerOpStopHost)?UfsPowerPhaseStopHost:
      (LiveResume?UfsPowerPhaseRestartLiveActive:UfsPowerPhaseRestartNop);
    D->MiniPowerState=(Op==UfsPowerOpPrepareDevice)?MtkUfsMiniPowerDevicePreparing:
      (Op==UfsPowerOpStopHost)?MtkUfsMiniPowerHostStopping:MtkUfsMiniPowerHostRestarting;
    D->MiniPowerAdmissionClosed=TRUE;
    if(Op!=UfsPowerOpPrepareDevice && !LiveResume) D->Stage=UfsStopped;
    if(Op==UfsPowerOpPrepareDevice) D->MiniPowerFlags=0;
    Result=MtkUfsPowerInProgress;
    UfsQueueDpcLocked(D,UFS_DPC_WORK_POWER);
  }
  R->Flags=D->MiniPowerFlags; R->State=D->MiniPowerState;
  R->Generation=D->MiniPowerGeneration; R->Result=UfsMiniResult(Result);
  R->Capabilities=D->MiniPowerCapabilities;
  RtlCopyMemory((PUCHAR)S->DataBuffer+sizeof(*C),R,sizeof(*R));
  C->ReturnCode=R->Result; S->SrbStatus=SRB_STATUS_SUCCESS; S->DataTransferLength=Bytes;
  StorPortNotification(RequestComplete,D,S);
}
BOOLEAN UfsPassiveInitialize(PVOID Extension) {
  UFS_DEVICE *D=Extension;
  if(!D || !D->Registers || !D->Dma || D->DmaQuarantined || D->DpcInitialized || D->Stage!=UfsStarting) return FALSE;
  StorPortInitializeDpc(D,&D->Dpc,UfsDpc);
  D->DpcInitialized=TRUE;
  if(!D->RecordWorker && StorPortInitializeWorker(D,&D->RecordWorker)!=STOR_STATUS_SUCCESS) D->RecordWorker=NULL;
  UfsNote(D,D->RecordWorker!=NULL,0);
  if(!StorPortSynchronizeAccess(D,UfsQueueInitialWorkLocked,NULL)) {
    (void)StorPortSynchronizeAccess(D,UfsMarkInitFailedLocked,NULL);
    UfsNote(D,0,0);
    UfsRecordFlush(D);
    return FALSE;
  }
  UfsRecordFlush(D);
  return TRUE;
}
/* Sense key, ASC and ASCQ of a fixed-format sense, for the event record. */
static ULONG UfsSenseCode(const MTK_UFS_IO_RESULT *Result) {
  if(Result->SenseLength<14) return 0;
  return ((ULONG)(Result->Sense[2]&15U)<<16)|((ULONG)Result->Sense[12]<<8)|Result->Sense[13];
}
static BOOLEAN UfsCapacityRetryable(const MTK_UFS_IO_RESULT *Result) {
  if(Result->ScsiStatus!=2 || Result->SenseLength<14 ||
     (Result->Sense[0]&0x7eU)!=0x70) return FALSE;
  return (BOOLEAN)((Result->Sense[2]&15U)==6U ||
    ((Result->Sense[2]&15U)==2U && Result->Sense[12]==4U));
}

/* A transport fault: why MtkUfsTransport refused the completion or the
 * submission (MTK_UFS_FAULT_*), the command, the interrupt status and the
 * response UPIU as the device wrote it. The first note's register snapshot
 * (including the read-to-clear UIC error codes) is kept. */
static void UfsNoteFault(UFS_DEVICE *D,ULONG Status) {
  const MTK_UFS_TRANSPORT *T=&D->Transport;
  ULONG I;
  UfsNote(D,Status,((ULONG)T->FaultReason<<24)|((ULONG)D->PendingCdb[0]<<16)|
                   ((ULONG)T->FaultOcs<<8)|(D->Pending?1U:0U));
  D->RegsFrozen=TRUE;
  UfsNote(D,T->FaultReason,T->FaultIs);
  UfsNote(D,T->FaultReason,T->FaultDoor);
  for(I=0;I<4;I++)
    UfsNote(D,I,(ULONG)T->FaultResponse[4*I]|((ULONG)T->FaultResponse[4*I+1]<<8)|
                ((ULONG)T->FaultResponse[4*I+2]<<16)|((ULONG)T->FaultResponse[4*I+3]<<24));
  UfsNote(D,D->PendingCdbLength,D->PendingBytes);
}
/* MODE SENSE(10) data as MODE SENSE(6) data: the 8-byte header becomes the
 * 4-byte one, the block descriptors and pages follow unchanged. MAXULONG when
 * the reply cannot be expressed in the 6-byte form. */
static ULONG UfsModeSense10To6(UFS_DEVICE *D,PSCSI_REQUEST_BLOCK S,ULONG Got) {
  const volatile UCHAR *M=D->Dma+MTK_UFS_DATA_OFFSET;
  PUCHAR Out=S->DataBuffer;
  UCHAR Header[4];
  ULONG Length,Blocks,N,I;
  if(Got<8 || (S->DataTransferLength && !Out)) return MAXULONG;
  Length=((ULONG)M[0]<<8)|M[1]; Blocks=((ULONG)M[6]<<8)|M[7];
  if(Blocks>255) return MAXULONG;
  Length=Length>=3?Length-3:0;
  Header[0]=(UCHAR)(Length>255?255:Length); Header[1]=M[2]; Header[2]=M[3]; Header[3]=(UCHAR)Blocks;
  N=4+(Got-8);
  if(N>S->DataTransferLength) N=S->DataTransferLength;
  for(I=0;I<N;I++) Out[I]=I<4?Header[I]:M[8+I-4];
  return N;
}
/* The slot completed but the controller or the device failed the command
 * (OCS, unexpected response UPIU). Linux completes such a command with
 * DID_ERROR, or DID_REQUEUE for an aborted/invalid OCS, and keeps the host;
 * so does this driver. Initialization commands are retried. */
static void UfsCommandFailed(UFS_DEVICE *D,const MTK_UFS_IO_RESULT *Result) {
  PSCSI_REQUEST_BLOCK S;
  MTK_UFS_IO_STATUS Status;
  UCHAR Cdb[16]={0x9e,0x10,0,0,0,0,0,0,0,0,0,0,0,32};
  UfsNote(D,MtkUfsIoCommandError,((ULONG)Result->Reason<<24)|((ULONG)D->PendingCdb[0]<<16)|
                                 ((ULONG)Result->Ocs<<8)|Result->Requeue);
  UfsNote(D,Result->Reason,(ULONG)Result->Sense[0]|((ULONG)Result->Sense[1]<<8)|
                           ((ULONG)Result->Sense[2]<<16)|((ULONG)Result->Sense[3]<<24));
  UfsNote(D,Result->Reason,(ULONG)Result->Sense[12]|((ULONG)Result->Sense[13]<<8)|
                           ((ULONG)Result->Sense[14]<<16)|((ULONG)Result->Sense[15]<<24));
  if(D->Stage==UfsNop || D->Stage==UfsCapacity) {
    if(D->CapacityAttempts<3 && !UfsTimedOut(D,D->Started,D->Timeout)) {
      D->CapacityAttempts++;
      Status=D->Stage==UfsNop?MtkUfsTransportNop(&D->Transport):
                              MtkUfsTransportScsi(&D->Transport,Cdb,16,32);
      if(Status!=MtkUfsIoSuccess) { UfsNoteFault(D,Status); UfsStop(D,SRB_STATUS_ERROR); }
      return;
    }
    UfsStop(D,SRB_STATUS_ERROR); return;
  }
  S=D->Pending;
  if(!S) { UfsStop(D,SRB_STATUS_ERROR); return; }
  if(D->PendingShutdown) { UfsShutdownStopAndComplete(D,S,SRB_STATUS_ERROR); return; }
  S->ScsiStatus=0;
  UfsCompletePending(D,S,Result->Requeue?SRB_STATUS_BUSY:SRB_STATUS_ERROR,0);
}
static void UfsService(UFS_DEVICE *D) {
  MTK_UFS_IO_RESULT Result;
  MTK_UFS_IO_STATUS Status;
  uint64_t Last;
  uint32_t Block;
  PSCSI_REQUEST_BLOCK S;
  UCHAR Cdb[16]={0x9e,0x10,0,0,0,0,0,0,0,0,0,0,0,32};
  if(D->MiniPowerActive && !D->Pending) return;
  if(D->Stage==UfsStopped) return;
  if(D->PendingShutdown && D->ShutdownPhase==UfsShutdownHibernate8) {
    S=D->Pending;
    if(UfsTimedOut(D,D->Started,D->Timeout)) {
      UfsShutdownStopAndComplete(D,S,SRB_STATUS_TIMEOUT);
      return;
    }
    Status=MtkUfsTransportPollHibernate8(&D->Transport);
    if(Status==MtkUfsIoPending) return;
    UfsShutdownStopAndComplete(D,S,Status==MtkUfsIoSuccess?SRB_STATUS_SUCCESS:SRB_STATUS_ERROR);
    return;
  }
  if(!D->Transport.Active) return;
  Status=MtkUfsTransportPoll(&D->Transport,&Result);
  if(Status==MtkUfsIoPending) {
    if(UfsTimedOut(D,D->Started,D->Timeout)) UfsStop(D,SRB_STATUS_TIMEOUT);
    return;
  }
  if(Status==MtkUfsIoCommandError) { UfsCommandFailed(D,&Result); return; }
  if(Status!=MtkUfsIoSuccess) { UfsNoteFault(D,Status); UfsStop(D,SRB_STATUS_ERROR); return; }
  if(D->Stage==UfsNop) {
    Status=MtkUfsTransportScsi(&D->Transport,Cdb,16,32);
    if(Status!=MtkUfsIoSuccess) { UfsNoteFault(D,Status); UfsStop(D,SRB_STATUS_ERROR); return; }
    D->Stage=UfsCapacity; D->CapacityAttempts=1; D->Started=UfsNow(D); UfsNote(D,0,0); return;
  }
  if(D->Stage==UfsCapacity) {
    UCHAR Capacity[32]; ULONG I;
    Last=0; Block=0;
    UfsNote(D,Result.ScsiStatus,UfsSenseCode(&Result));
    if(UfsCapacityRetryable(&Result) && D->CapacityAttempts<3 &&
       !UfsTimedOut(D,D->Started,D->Timeout)) {
      D->CapacityAttempts++;
      Status=MtkUfsTransportScsi(&D->Transport,Cdb,16,32);
      if(Status!=MtkUfsIoSuccess) { UfsNoteFault(D,Status); UfsStop(D,SRB_STATUS_ERROR); }
      return;
    }
    for(I=0;I<sizeof(Capacity);I++) Capacity[I]=D->Dma[MTK_UFS_DATA_OFFSET+I];
    if(Result.ScsiStatus || Result.Transferred!=32 ||
       MtkUfsDecodeReadCapacity16(Capacity,sizeof(Capacity),&Last,&Block)!=MtkUfsCoreSuccess ||
       Block!=MTK_UFS_BLOCK_BYTES || !MtkUfsCapacityMatches(Last,Block,MTK_UFS_USER_BYTES)) {
      UfsNote(D,Result.Transferred,Block); UfsNote(D,(ULONG)(Last>>32),(ULONG)Last);
      UfsStop(D,SRB_STATUS_ERROR); return;
    }
    {
      STOR_LOCK_HANDLE Lock;
      UfsLockInterrupt(D,&Lock);
      D->Stage=UfsReady;
      if(D->MiniPowerGeneration==0) D->MiniPowerGeneration=1;
      D->MiniPowerState=MtkUfsMiniPowerActive;
      D->MiniPowerCapabilities=MTK_UFS_POWER_CAP_PROGRESS;
      D->MiniPowerFlags=0; D->MiniPowerAdmissionClosed=FALSE;
      UfsUnlockInterrupt(D,&Lock);
    }
    /* Initialization finishes in this DPC, after HwInitialize returned. A
     * bus scan that arrived earlier saw SRB_STATUS_BUSY for BTL 0:0:0; ask
     * Storport to rescan now that the LU accepts commands, so the boot disk
     * cannot stay unenumerated. A rescan of an already present LU is a no-op. */
    UfsNote(D,0,(ULONG)Last);
    StorPortNotification(BusChangeDetected,D,0);
    return;
  }
  S=D->Pending;
  if(!S) { UfsStop(D,SRB_STATUS_ERROR); return; }
  S->ScsiStatus=Result.ScsiStatus;
  if(Result.ScsiStatus) {
    ULONG N=Result.SenseLength;
    UfsNote(D,Result.ScsiStatus,((ULONG)D->PendingCdb[0]<<24)|(UfsSenseCode(&Result)&0xffffffU));
    UCHAR SrbStatus=SRB_STATUS_ERROR;
    if(N>S->SenseInfoBufferLength) N=S->SenseInfoBufferLength;
    if(N && S->SenseInfoBuffer) {
      RtlCopyMemory(S->SenseInfoBuffer,Result.Sense,N); S->SenseInfoBufferLength=(UCHAR)N;
      SrbStatus|=SRB_STATUS_AUTOSENSE_VALID;
    }
    if(D->PendingShutdown) {
      UfsShutdownStopAndComplete(D,S,SrbStatus);
      return;
    }
    UfsCompletePending(D,S,SrbStatus,0); return;
  }
  if(D->PendingModeSense6) {
    ULONG N=UfsModeSense10To6(D,S,Result.Transferred);
    if(N==MAXULONG) { UfsCompletePending(D,S,SRB_STATUS_ERROR,0); return; }
    UfsCompletePending(D,S,N==S->DataTransferLength?SRB_STATUS_SUCCESS:SRB_STATUS_DATA_OVERRUN,N);
    return;
  }
  if(Result.Transferred>S->DataTransferLength || (Result.Transferred && !S->DataBuffer)) {
    UfsStop(D,SRB_STATUS_ERROR); return;
  }
  if(D->PendingShutdown && D->ShutdownPhase==UfsShutdownCache) {
    if(Result.Transferred || MtkUfsTransportPowerDown(&D->Transport)!=MtkUfsIoSuccess) {
      UfsShutdownStopAndComplete(D,S,SRB_STATUS_ERROR);
      return;
    }
    D->ShutdownPhase=UfsShutdownPowerDown; D->Started=UfsNow(D);
    return;
  }
  if(D->PendingShutdown && D->ShutdownPhase==UfsShutdownPowerDown) {
    if(Result.Transferred || MtkUfsTransportBeginHibernate8(&D->Transport)!=MtkUfsIoSuccess) {
      UfsShutdownStopAndComplete(D,S,SRB_STATUS_ERROR);
      return;
    }
    D->ShutdownPhase=UfsShutdownHibernate8; D->Started=UfsNow(D);
    D->Timeout=UFS_HIBERN8_TIMEOUT_100NS;
    return;
  }
  if(Result.Transferred && !D->PendingWrite) {
    RtlCopyMemory(S->DataBuffer,(PVOID)(D->Dma+MTK_UFS_DATA_OFFSET),Result.Transferred);
  }
  if(D->PendingShutdown) {
    UfsShutdownStopAndComplete(D,S,SRB_STATUS_SUCCESS);
    return;
  }
  UfsCompletePending(D,S,Result.Transferred==S->DataTransferLength?SRB_STATUS_SUCCESS:SRB_STATUS_DATA_OVERRUN,Result.Transferred);
}
static void UfsRecordStopEvidence(UFS_DEVICE *D) {
  if(!D->Registers) {
    D->LastIs=D->LastIe=D->LastHce=D->LastRun=D->LastDoor=UINT32_MAX;
    D->LastUtrlBaseLow=D->LastUtrlBaseHigh=D->LastUtmrlBaseLow=D->LastUtmrlBaseHigh=UINT32_MAX;
    return;
  }
  D->LastIs=UfsRead(D,0x20); D->LastIe=UfsRead(D,0x24); D->LastHce=UfsRead(D,0x34);
  D->LastRun=UfsRead(D,0x60)|UfsRead(D,0x80); D->LastDoor=UfsRead(D,0x58)|UfsRead(D,0x78);
  D->LastUtrlBaseLow=UfsRead(D,0x50); D->LastUtrlBaseHigh=UfsRead(D,0x54);
  D->LastUtmrlBaseLow=UfsRead(D,0x70); D->LastUtmrlBaseHigh=UfsRead(D,0x74);
}
static void UfsNotifyLinkDownOnce(UFS_DEVICE *D) {
  if(!D->StopLinkDownSent) {
    D->StopLinkDownSent=TRUE;
    UfsNote(D,D->StopRequested,0);
    StorPortNotification(LinkDown,D);
  }
}
static void UfsStopStep(UFS_DEVICE *D) {
  MTK_UFS_IO_STATUS Status;
  PSCSI_REQUEST_BLOCK S=NULL;
  UCHAR Completion=SRB_STATUS_ERROR;
  STOR_LOCK_HANDLE Lock;
  if(!D->StopRequested || D->StopPermanent) return;
  UfsNotifyLinkDownOnce(D);
  if(!D->Transport.Attached) Status=MtkUfsIoSuccess;
  else if(D->Transport.StopInProgress) Status=MtkUfsTransportPollStop(&D->Transport);
  else Status=MtkUfsTransportBeginStop(&D->Transport);
  D->StopAttempts++;
  UfsRecordStopEvidence(D);
  if(Status==MtkUfsIoPending) {
    if(D->StopAttempts<UFS_STOP_RETRY_MAX) D->StopRetryPending=TRUE;
    else Status=MtkUfsIoUnsafeDma;
  }
  if(Status==MtkUfsIoSuccess) {
    UfsLockInterrupt(D,&Lock);
    D->DmaQuarantined=FALSE; D->StopRetryPending=FALSE; D->StopRequested=FALSE;
    D->StopPermanent=FALSE; D->StopMode=UfsStopNone; D->StopAttempts=0;
    UfsCancelTimerLocked(D);
    if(D->StopCompletePending) {
      S=D->Pending; D->Pending=NULL; D->StopCompletePending=FALSE;
      Completion=D->StopStatus;
    }
    UfsUnlockInterrupt(D,&Lock);
    if(S) UfsComplete(D,S,Completion,0);
    return;
  }
  if(Status==MtkUfsIoUnsafeDma || Status==MtkUfsIoError || Status==MtkUfsIoNotReady) {
    UfsLockInterrupt(D,&Lock);
    D->StopRetryPending=FALSE; D->StopPermanent=TRUE; D->DmaQuarantined=TRUE;
    Completion=(UCHAR)((D->StopStatus&SRB_STATUS_AUTOSENSE_VALID)|SRB_STATUS_ERROR);
    UfsCancelTimerLocked(D);
    if(D->StopCompletePending) {
      S=D->Pending; D->Pending=NULL; D->StopCompletePending=FALSE;
    }
    UfsUnlockInterrupt(D,&Lock);
    if(S) UfsComplete(D,S,Completion,0);
    return;
  }
  UfsLockInterrupt(D,&Lock);
  UfsArmLocked(D);
  UfsUnlockInterrupt(D,&Lock);
}
static void UfsSubmitPending(UFS_DEVICE *D) {
  PSCSI_REQUEST_BLOCK S=D->Pending;
  MTK_UFS_IO_STATUS Status;
  if(!D->PendingCommand) return;
  if(!S) { UfsStop(D,SRB_STATUS_ERROR); return; }
  if(D->PendingWrite)
    Status=MtkUfsTransportWriteScsi(&D->Transport,D->PendingCdb,D->PendingCdbLength,
                                    D->PendingBytes,S->DataBuffer);
  else Status=MtkUfsTransportScsi(&D->Transport,D->PendingCdb,D->PendingCdbLength,D->PendingBytes);
  if(Status!=MtkUfsIoSuccess) { UfsNoteFault(D,Status); UfsStop(D,SRB_STATUS_ERROR); return; }
  D->PendingCommand=FALSE; D->Started=UfsNow(D);
}
static void UfsPowerFinish(UFS_DEVICE *D,ULONG Result,ULONG State) {
  STOR_LOCK_HANDLE Lock;
  UfsLockInterrupt(D,&Lock);
  D->MiniPowerLastOperation=D->MiniPowerOperation;
  D->MiniPowerOperation=UfsPowerOpNone; D->MiniPowerActive=FALSE;
  D->MiniPowerPhase=UfsPowerPhaseIdle; D->MiniPowerResult=Result;
  D->MiniPowerState=State; D->MiniPowerOperationGeneration=D->MiniPowerGeneration;
  D->MiniPowerAdmissionClosed=(BOOLEAN)(State!=MtkUfsMiniPowerActive);
  if(State==MtkUfsMiniPowerDevicePrepared) D->MiniPowerFlags=MTK_UFS_POWER_DEVICE_DOWN_ACKED;
  else if(State==MtkUfsMiniPowerActive) D->MiniPowerFlags=0;
  if(State==MtkUfsMiniPowerFault) {
    D->Stage=UfsStopped; D->Restartable=FALSE; D->DmaQuarantined=TRUE;
  } else if(State==MtkUfsMiniPowerHostStopped) {
    D->Stage=UfsStopped; D->Restartable=FALSE; D->DmaQuarantined=FALSE;
  } else if(State==MtkUfsMiniPowerActive) {
    D->Stage=UfsReady; D->Restartable=FALSE; D->DmaQuarantined=FALSE;
  }
  UfsUnlockInterrupt(D,&Lock);
}
static void UfsPowerFail(UFS_DEVICE *D,ULONG Result) {
  BOOLEAN Stop=(BOOLEAN)D->Transport.Attached;
  UfsPowerFinish(D,Result,MtkUfsMiniPowerFault);
  if(Stop) UfsStop(D,Result==MtkUfsPowerTimeout?SRB_STATUS_TIMEOUT:SRB_STATUS_ERROR);
}
static BOOLEAN UfsPowerExpired(UFS_DEVICE *D) {
  if(!UfsTimedOut(D,D->MiniPowerStarted,UFS_POWER_TIMEOUT_100NS)) return FALSE;
  UfsPowerFail(D,MtkUfsPowerTimeout);
  return TRUE;
}
static BOOLEAN UfsPowerBeginScsi(UFS_DEVICE *D,MTK_UFS_IO_STATUS Status,UFS_POWER_PHASE Phase) {
  if(Status!=MtkUfsIoSuccess) { UfsPowerFail(D,MtkUfsPowerIoError); return FALSE; }
  if(D->MiniPowerPhase!=Phase) D->MiniPowerStarted=UfsNow(D);
  D->MiniPowerPhase=Phase; return TRUE;
}
static void UfsPowerService(UFS_DEVICE *D) {
  MTK_UFS_IO_RESULT Result;
  MTK_UFS_IO_STATUS Status;
  UCHAR Capacity[32];
  UCHAR ReadCapacityCdb[16]={0x9e,0x10,0,0,0,0,0,0,0,0,0,0,0,32};
  ULONGLONG Last;
  uint32_t Block;
  ULONG I;
  if(!D->MiniPowerActive) return;
  if(D->MiniPowerOperation==UfsPowerOpPrepareDevice) {
    if(D->MiniPowerPhase==UfsPowerPhaseWaitDrain) {
      if(UfsPowerExpired(D)) return;
      if(D->Pending) return;
      if(!D->Transport.Attached || D->Transport.Active || D->Transport.UicPending ||
         D->Transport.Hibernate8CommandDone || D->DmaQuarantined) {
        UfsPowerFail(D,MtkUfsPowerWrongState); return;
      }
      if(UfsPowerBeginScsi(D,MtkUfsTransportReadAutoBkops(&D->Transport),UfsPowerPhaseReadBkops))
        return;
      return;
    }
    if(UfsPowerExpired(D)) return;
    Status=MtkUfsTransportPoll(&D->Transport,&Result);
    if(Status==MtkUfsIoPending) return;
    if(Status!=MtkUfsIoSuccess || Result.ScsiStatus!=0) {
      UfsPowerFail(D,MtkUfsPowerIoError); return;
    }
    if(D->MiniPowerPhase==UfsPowerPhaseReadBkops) {
      if(!Result.QueryFlagValid || Result.QueryFlagValue>1) {
        UfsPowerFail(D,MtkUfsPowerIoError); return;
      }
      if(Result.QueryFlagValue) {
        (void)UfsPowerBeginScsi(D,MtkUfsTransportDisableAutoBkops(&D->Transport),UfsPowerPhaseDisableBkops);
      } else {
        static const UCHAR FlushCdb[10]={0x35};
        (void)UfsPowerBeginScsi(D,MtkUfsTransportWriteScsi(&D->Transport,FlushCdb,sizeof(FlushCdb),0,NULL),UfsPowerPhaseFlush);
      }
      return;
    }
    if(D->MiniPowerPhase==UfsPowerPhaseDisableBkops) {
      if(Result.Transferred) { UfsPowerFail(D,MtkUfsPowerIoError); return; }
      (void)UfsPowerBeginScsi(D,MtkUfsTransportReadAutoBkops(&D->Transport),UfsPowerPhaseVerifyBkops);
      return;
    }
    if(D->MiniPowerPhase==UfsPowerPhaseVerifyBkops) {
      if(!Result.QueryFlagValid || Result.QueryFlagValue!=0) {
        UfsPowerFail(D,MtkUfsPowerIoError); return;
      }
      {
        static const UCHAR FlushCdb[10]={0x35};
        (void)UfsPowerBeginScsi(D,MtkUfsTransportWriteScsi(&D->Transport,FlushCdb,sizeof(FlushCdb),0,NULL),UfsPowerPhaseFlush);
      }
      return;
    }
    if(D->MiniPowerPhase==UfsPowerPhaseFlush) {
      if(Result.Transferred) { UfsPowerFail(D,MtkUfsPowerIoError); return; }
      (void)UfsPowerBeginScsi(D,MtkUfsTransportPowerDown(&D->Transport),UfsPowerPhasePowerDown);
      return;
    }
    if(D->MiniPowerPhase==UfsPowerPhasePowerDown) {
      if(Result.Transferred) { UfsPowerFail(D,MtkUfsPowerIoError); return; }
      UfsPowerFinish(D,MtkUfsPowerSuccess,MtkUfsMiniPowerDevicePrepared);
      return;
    }
    UfsPowerFail(D,MtkUfsPowerIoError); return;
  }
  if(D->MiniPowerOperation==UfsPowerOpStopHost) {
    if(D->MiniPowerPhase==UfsPowerPhaseStopHost) {
      Status=MtkUfsTransportBeginStop(&D->Transport);
      if(Status==MtkUfsIoSuccess) {
        UfsPowerFinish(D,MtkUfsPowerSuccess,MtkUfsMiniPowerHostStopped); return;
      }
      if(Status==MtkUfsIoPending) { D->MiniPowerPhase=UfsPowerPhaseStopPoll; D->MiniPowerPolls=0; return; }
      UfsPowerFail(D,MtkUfsPowerIoError); return;
    }
    if(D->MiniPowerPhase==UfsPowerPhaseStopPoll) {
      Status=MtkUfsTransportPollStop(&D->Transport);
      if(Status==MtkUfsIoPending) {
        if(++D->MiniPowerPolls<UFS_STOP_RETRY_MAX) return;
        D->DmaQuarantined=TRUE; UfsPowerFail(D,MtkUfsPowerTimeout); return;
      }
      if(Status!=MtkUfsIoSuccess) {
        D->DmaQuarantined=TRUE; UfsPowerFail(D,MtkUfsPowerIoError); return;
      }
      UfsPowerFinish(D,MtkUfsPowerSuccess,MtkUfsMiniPowerHostStopped); return;
    }
    UfsPowerFail(D,MtkUfsPowerIoError); return;
  }
  if(D->MiniPowerOperation==UfsPowerOpRestartHost) {
    if(D->MiniPowerPhase==UfsPowerPhaseRestartNop && !D->Transport.Attached) {
      if(!UfsStartTransport(D,TRUE)) { UfsPowerFail(D,MtkUfsPowerIoError); return; }
      D->MiniPowerStarted=UfsNow(D); return;
    }
    if(UfsPowerExpired(D)) return;
    if(D->MiniPowerPhase==UfsPowerPhaseRestartLiveActive) {
      (void)UfsPowerBeginScsi(D,MtkUfsTransportPowerActive(&D->Transport),UfsPowerPhaseRestartActive);
      return;
    }
    Status=MtkUfsTransportPoll(&D->Transport,&Result);
    if(Status==MtkUfsIoPending) return;
    if(Status==MtkUfsIoSuccess && D->MiniPowerPhase==UfsPowerPhaseRestartCapacity &&
       D->CapacityAttempts<3 && UfsCapacityRetryable(&Result)) {
      D->CapacityAttempts++;
      (void)UfsPowerBeginScsi(D,MtkUfsTransportScsi(&D->Transport,ReadCapacityCdb,sizeof(ReadCapacityCdb),32),
                              UfsPowerPhaseRestartCapacity);
      return;
    }
    if(Status!=MtkUfsIoSuccess || Result.ScsiStatus!=0) {
      UfsPowerFail(D,MtkUfsPowerIoError); return;
    }
    if(D->MiniPowerPhase==UfsPowerPhaseRestartNop) {
      if(Result.Transferred) { UfsPowerFail(D,MtkUfsPowerIoError); return; }
      (void)UfsPowerBeginScsi(D,MtkUfsTransportPowerActive(&D->Transport),UfsPowerPhaseRestartActive);
      return;
    }
    if(D->MiniPowerPhase==UfsPowerPhaseRestartActive) {
      if(Result.Transferred) { UfsPowerFail(D,MtkUfsPowerIoError); return; }
      D->CapacityAttempts=1;
      (void)UfsPowerBeginScsi(D,MtkUfsTransportScsi(&D->Transport,ReadCapacityCdb,sizeof(ReadCapacityCdb),32),
                              UfsPowerPhaseRestartCapacity);
      return;
    }
    if(D->MiniPowerPhase==UfsPowerPhaseRestartCapacity) {
      for(I=0;I<sizeof(Capacity);I++) Capacity[I]=D->Dma[MTK_UFS_DATA_OFFSET+I];
      if(Result.Transferred!=sizeof(Capacity) ||
         MtkUfsDecodeReadCapacity16(Capacity,sizeof(Capacity),&Last,&Block)!=MtkUfsCoreSuccess ||
         Block!=MTK_UFS_BLOCK_BYTES || !MtkUfsCapacityMatches(Last,Block,MTK_UFS_USER_BYTES)) {
        UfsPowerFail(D,MtkUfsPowerIoError); return;
      }
      D->StopLinkDownSent=FALSE;
      UfsPowerFinish(D,MtkUfsPowerSuccess,MtkUfsMiniPowerActive); return;
    }
    UfsPowerFail(D,MtkUfsPowerIoError); return;
  }
  UfsPowerFail(D,MtkUfsPowerIoError);
}
static void UfsEnableInterruptsAndCheck(UFS_DEVICE *D) {
  STOR_LOCK_HANDLE Lock;
  ULONG Is,Ie;
  UfsLockInterrupt(D,&Lock);
  if(!D->StopRequested && !D->StopPermanent && D->Stage!=UfsStopped && D->Transport.Attached) {
    if(UfsLatchedErrorsFatal(D) || D->IrqMaskUnverified) {
      UfsRequestStopLocked(D,SRB_STATUS_ERROR,UfsStopDisableHce);
    } else {
      UfsWrite(D,0x24,MTK_UFS_INTERRUPTS); UfsFence(D);
      Ie=UfsRead(D,0x24); Is=UfsRead(D,0x20);
      D->LastIe=Ie; D->LastIs=Is;
      if(Ie!=MTK_UFS_INTERRUPTS || Is==UINT32_MAX) {
        UfsRequestStopLocked(D,SRB_STATUS_ERROR,UfsStopDisableHce);
      } else if(Is&MTK_UFS_INTERRUPTS) {
        UfsWrite(D,0x24,0); UfsWrite(D,0x20,Is&MTK_UFS_INTERRUPTS); UfsFence(D);
        D->LatchedInterrupts|=Is&MTK_UFS_INTERRUPTS;
        D->IrqMaskUnverified=(BOOLEAN)(UfsRead(D,0x24)!=0 ||
           (UfsRead(D,0x20)&(Is&MTK_UFS_INTERRUPTS))!=0);
        UfsQueueDpcLocked(D,UFS_DPC_WORK_INTERRUPT);
      } else D->IrqMaskUnverified=FALSE;
    }
  }
  UfsUnlockInterrupt(D,&Lock);
}
static void UfsFinishDpc(UFS_DEVICE *D) {
  STOR_LOCK_HANDLE Lock;
  UfsEnableInterruptsAndCheck(D);
  UfsLockInterrupt(D,&Lock);
  UfsArmLocked(D);
  D->DpcRunning=FALSE;
  if(D->StopRequested && !D->StopPermanent && !D->Transport.StopInProgress && !D->DpcScheduled)
    UfsQueueDpcLocked(D,UFS_DPC_WORK_STOP);
  else if(D->WorkFlags && !D->DpcScheduled) UfsQueueDpcLocked(D,0);
  UfsUnlockInterrupt(D,&Lock);
  UfsRecordFlush(D);
}
VOID UfsDpc(PSTOR_DPC Dpc,PVOID Extension,PVOID SystemArgument1,PVOID SystemArgument2) {
  UFS_DEVICE *D=Extension;
  STOR_LOCK_HANDLE Lock;
  ULONG Work,Owned;
  BOOLEAN IrqFault;
  UNREFERENCED_PARAMETER(Dpc); UNREFERENCED_PARAMETER(SystemArgument1); UNREFERENCED_PARAMETER(SystemArgument2);
  if(!D || !D->Registers) return;
  UfsLockInterrupt(D,&Lock);
  D->DpcScheduled=FALSE; D->DpcRunning=TRUE;
  Work=D->WorkFlags; D->WorkFlags=0;
  Owned=D->LatchedInterrupts; D->LatchedInterrupts=0;
  IrqFault=D->IrqMaskUnverified;
  D->TimerExpired=FALSE;
  UfsUnlockInterrupt(D,&Lock);
  if(D->StopRequested) {
    if(D->MiniPowerActive) UfsPowerFinish(D,MtkUfsPowerIoError,MtkUfsMiniPowerFault);
    UfsStopStep(D); UfsFinishDpc(D); return;
  }
  if(IrqFault || ((Owned&MTK_UFS_ERROR_INTERRUPTS) &&
                   MtkUfsTransportErrorsFatal(&D->Transport,Owned&MTK_UFS_ERROR_INTERRUPTS))) {
    UfsNote(D,IrqFault,Owned);
    if(D->MiniPowerActive) UfsPowerFinish(D,MtkUfsPowerIoError,MtkUfsMiniPowerFault);
    UfsStop(D,SRB_STATUS_ERROR); UfsStopStep(D); UfsFinishDpc(D); return;
  }
  if(Owned&MTK_UFS_UIC_ERROR_INTERRUPT)
    UfsNote(D,D->Transport.UicErrors,D->Transport.Uec[0]^D->Transport.Uec[1]);
  if(Work&UFS_DPC_WORK_RESTART) {
    D->RestartPending=FALSE;
    if(!UfsStartTransport(D,FALSE)) {
      if(D->StopRequested) UfsStopStep(D);
      else UfsNotifyLinkDownOnce(D);
      UfsFinishDpc(D); return;
    }
    D->StopLinkDownSent=FALSE;
    Work|=UFS_DPC_WORK_INTERRUPT;
  }
  if(Work&UFS_DPC_WORK_INITIALIZE) {
    if(!UfsStartTransport(D,FALSE)) {
      if(D->StopRequested) UfsStopStep(D);
      else UfsNotifyLinkDownOnce(D);
      UfsFinishDpc(D); return;
    }
    D->StopLinkDownSent=FALSE;
    Work|=UFS_DPC_WORK_INTERRUPT;
  }
  if(Work&UFS_DPC_WORK_START) UfsSubmitPending(D);
  if(D->StopRequested) {
    UfsStopStep(D); UfsFinishDpc(D); return;
  }
  if((Work&(UFS_DPC_WORK_INTERRUPT|UFS_DPC_WORK_TIMER|UFS_DPC_WORK_POWER)) &&
     (D->Transport.Active || D->Transport.StopInProgress || D->MiniPowerActive ||
      (D->PendingShutdown && D->ShutdownPhase==UfsShutdownHibernate8))) {
    UfsService(D);
    if(D->MiniPowerActive && !D->Pending && !D->StopRequested) UfsPowerService(D);
  }
  if(D->StopRequested) UfsStopStep(D);
  UfsFinishDpc(D);
}
BOOLEAN UfsInterrupt(PVOID Extension) {
  UFS_DEVICE *D=Extension; ULONG Is,Owned,Ie;
  if(!D || !D->Registers) return FALSE;
  if(D->Stage==UfsStopped && !D->Transport.Attached && !D->StopRequested) return FALSE;
  Is=UfsRead(D,0x20);
  if(Is==UINT32_MAX) return FALSE;
  Owned=Is&MTK_UFS_INTERRUPTS;
  if(!Owned) return FALSE;
  Ie=UfsRead(D,0x24);
  D->LastIs=Is; D->LastIe=Ie;
  UfsWrite(D,0x24,0); UfsWrite(D,0x20,Owned); UfsFence(D);
  Ie=UfsRead(D,0x24); Is=UfsRead(D,0x20);
  D->LastIe=Ie; D->LastIs=Is;
  D->IrqMaskUnverified=(BOOLEAN)(Ie!=0 || Is==UINT32_MAX || (Is&Owned)!=0);
  D->LatchedInterrupts|=Owned;
  if(D->Stage!=UfsStopped && !D->StopRequested)
    UfsQueueDpcLocked(D,UFS_DPC_WORK_INTERRUPT);
  else if(D->StopRetryPending && !D->StopPermanent)
    UfsQueueDpcLocked(D,UFS_DPC_WORK_STOP);
  return TRUE;
}
static BOOLEAN UfsTimerLocked(PVOID Extension,PVOID Context) {
  UNREFERENCED_PARAMETER(Context);
  UFS_DEVICE *D=Extension;
  if(!D->TimerArmed) return TRUE;
  D->TimerArmed=FALSE; D->TimerExpired=TRUE;
  UfsQueueDpcLocked(D,UFS_DPC_WORK_TIMER);
  return TRUE;
}
VOID UfsTimer(PVOID Extension) {
  StorPortSynchronizeAccess(Extension,UfsTimerLocked,NULL);
}
static BOOLEAN UfsStartLocked(PVOID Extension,PVOID Request) {
  PSCSI_REQUEST_BLOCK S=Request;
  UFS_DEVICE *D=Extension; ULONG N; ULONGLONG Timeout;
  BOOLEAN Write,Flush;
  UCHAR FlushCdb[10]={0x35};
  UCHAR ModeCdb[10]={0x5a};
  const UCHAR *Cdb;
  ULONG CdbLength,Bytes;
  BOOLEAN ModeSense6=FALSE;
  if(!D || !S) return FALSE;
  if(S->Length<sizeof(*S) || S->PathId || S->TargetId || S->Lun) {
    UfsComplete(D,S,SRB_STATUS_NO_DEVICE,0); return TRUE;
  }
  if(S->Function==SRB_FUNCTION_IO_CONTROL) {
    UfsMiniportControlRequest(D,S); return TRUE;
  }
  if(D->Pending) { UfsComplete(D,S,SRB_STATUS_BUSY,0); return TRUE; }
  if(D->Stage!=UfsReady) {
    if(D->Stage==UfsStopped) D->Record.NoDevice++; else D->Record.Busy++;
    UfsComplete(D,S,D->Stage==UfsStopped?SRB_STATUS_NO_DEVICE:SRB_STATUS_BUSY,0); return TRUE;
  }
  if(D->MiniPowerAdmissionClosed) {
    UfsComplete(D,S,SRB_STATUS_BUSY,0); return TRUE;
  }
  Flush=(BOOLEAN)(S->Function==SRB_FUNCTION_FLUSH || S->Function==SRB_FUNCTION_SHUTDOWN);
  if((S->Function!=SRB_FUNCTION_EXECUTE_SCSI && !Flush) ||
     (!Flush && (!S->CdbLength || S->CdbLength>16)) ||
     S->DataTransferLength>MTK_UFS_DATA_BYTES ||
     (S->DataTransferLength && !S->DataBuffer) || (Flush && S->DataTransferLength)) {
    UfsSense(D,S,5,0x24); return TRUE;
  }
  Cdb=Flush?FlushCdb:S->Cdb; CdbLength=Flush?10:S->CdbLength;
  Write=(BOOLEAN)MtkUfsTransportWriteCdb(Cdb,CdbLength,S->DataTransferLength);
  if(((S->SrbFlags&SRB_FLAGS_DATA_OUT) && (!Write || (S->SrbFlags&SRB_FLAGS_DATA_IN))) ||
     (S->DataTransferLength && !(S->SrbFlags&(Write?SRB_FLAGS_DATA_OUT:SRB_FLAGS_DATA_IN)))) {
    UfsSense(D,S,5,0x24); return TRUE;
  }
  /* Present one public LU; neither boot LUs nor RPMB are enumerated. */
  if(!Flush && S->Cdb[0]==0xa0) {
    const UCHAR *C=S->Cdb;
    ULONG Allocation=((ULONG)C[6]<<24)|((ULONG)C[7]<<16)|((ULONG)C[8]<<8)|C[9];
    if(S->CdbLength!=12 || C[1] || C[2] || C[3] || C[4] || C[5] || C[10] || C[11] ||
       Allocation<16 || Allocation!=S->DataTransferLength) { UfsSense(D,S,5,0x24); return TRUE; }
    N=S->DataTransferLength<16?S->DataTransferLength:16;
    RtlZeroMemory(S->DataBuffer,N); ((PUCHAR)S->DataBuffer)[3]=8;
    S->ScsiStatus=0; UfsComplete(D,S,N==S->DataTransferLength?SRB_STATUS_SUCCESS:SRB_STATUS_DATA_OVERRUN,N); return TRUE;
  }
  Bytes=S->DataTransferLength;
  /* UFS implements MODE SENSE(10) only (Linux use_10_for_ms, set_dbd_for_ms):
   * send the 10-byte form with DBD and rebuild the 6-byte header on completion. */
  if(!Flush && !Write && S->Cdb[0]==0x1a && MtkUfsTransportReadCdb(Cdb,CdbLength,Bytes)) {
    Bytes+=4;
    ModeCdb[1]=0x08; ModeCdb[2]=S->Cdb[2]; ModeCdb[7]=(UCHAR)(Bytes>>8); ModeCdb[8]=(UCHAR)Bytes;
    Cdb=ModeCdb; CdbLength=10; ModeSense6=TRUE;
  } else if(!Flush && !Write && S->Cdb[0]==0x5a && S->CdbLength==10) {
    /* scsi_mode_sense: cmd[1]=dbd&0x18 with dbd=8 for UFS, so DBD set and
     * LLBAA clear. The 11-29 device answered DBD=0 with 05/24/00. */
    RtlCopyMemory(ModeCdb,S->Cdb,10); ModeCdb[1]=0x08;
    Cdb=ModeCdb;
  }
  if(!Write && !MtkUfsTransportReadCdb(Cdb,CdbLength,Bytes)) { UfsSense(D,S,5,0x20); return TRUE; }
  S->SrbStatus=SRB_STATUS_PENDING; D->Pending=S;
  D->PendingWrite=Write; D->PendingShutdown=(BOOLEAN)(S->Function==SRB_FUNCTION_SHUTDOWN);
  D->PendingModeSense6=ModeSense6;
  D->ShutdownPhase=D->PendingShutdown?UfsShutdownCache:UfsShutdownNone;
  D->PendingCdbLength=CdbLength; D->PendingBytes=Bytes;
  RtlZeroMemory(D->PendingCdb,sizeof(D->PendingCdb));
  RtlCopyMemory(D->PendingCdb,Cdb,CdbLength);
  D->PendingCommand=TRUE;
  Timeout=(ULONGLONG)S->TimeOutValue*10000000ULL;
  D->Timeout=(!Timeout||Timeout>UFS_MAX_TIMEOUT_100NS)?UFS_MAX_TIMEOUT_100NS:Timeout;
  D->Started=UfsNow(D); UfsQueueDpcLocked(D,UFS_DPC_WORK_START); return TRUE;
}
BOOLEAN UfsStartIo(PVOID Extension,PSCSI_REQUEST_BLOCK S) {
  return StorPortSynchronizeAccess(Extension,UfsStartLocked,S);
}
static BOOLEAN UfsResetLocked(PVOID Extension,PVOID Context) {
  ULONG PathId=(ULONG)(ULONG_PTR)Context;
  UFS_DEVICE *D=Extension;
  if(D) UfsNote(D,PathId,D->MiniPowerActive);
  if(D && !PathId && D->MiniPowerActive) return FALSE;
  if(D && !PathId) UfsRequestStopLocked(D,SRB_STATUS_BUS_RESET,UfsStopDisableHce);
  /* No false recovery claim: a fresh firmware handoff is required after HCE off. */
  return FALSE;
}
BOOLEAN UfsReset(PVOID Extension,ULONG PathId) {
  return StorPortSynchronizeAccess(Extension,UfsResetLocked,(PVOID)(ULONG_PTR)PathId);
}
SCSI_ADAPTER_CONTROL_STATUS UfsControl(PVOID Extension,SCSI_ADAPTER_CONTROL_TYPE Type,PVOID Parameters) {
  UFS_DEVICE *D=Extension;
  if(Type==ScsiQuerySupportedControlTypes && Parameters) {
    PSCSI_SUPPORTED_CONTROL_TYPE_LIST L=Parameters;
    ULONG I;
    for(I=0;I<L->MaxControlType;I++) L->SupportedTypeList[I]=FALSE;
    if(L->MaxControlType>ScsiStopAdapter) L->SupportedTypeList[ScsiStopAdapter]=TRUE;
    if(L->MaxControlType>ScsiRestartAdapter) L->SupportedTypeList[ScsiRestartAdapter]=TRUE;
    return ScsiAdapterControlSuccess;
  }
  /* Storport invokes Stop/Restart with InterruptLock already held. */
  if(D && (Type==ScsiStopAdapter || Type==ScsiRestartAdapter)) UfsNote(D,Type,D->Restartable);
  if(Type==ScsiStopAdapter && D) {
    if(D->MiniPowerActive) return ScsiAdapterControlUnsuccessful;
    if(D->Stage==UfsStopped && !D->Transport.Attached && !D->DmaQuarantined) return ScsiAdapterControlSuccess;
    D->Restartable=FALSE;
    if(!D->Pending && !D->Transport.Active && !D->DpcRunning && !D->DpcScheduled && !D->WorkFlags &&
       MtkUfsTransportDetach(&D->Transport)==MtkUfsIoSuccess) {
      D->Stage=UfsStopped; UfsCancelTimerLocked(D);
      D->Restartable=TRUE; D->InitializationAttempted=FALSE;
      return ScsiAdapterControlSuccess;
    }
    UfsRequestStopLocked(D,SRB_STATUS_ABORTED,UfsStopDisableHce);
    return ScsiAdapterControlUnsuccessful;
  }
  if(Type==ScsiRestartAdapter && D && D->Restartable && !D->MiniPowerActive) {
    D->Restartable=FALSE; D->RestartPending=TRUE; D->Stage=UfsStarting;
    UfsQueueDpcLocked(D,UFS_DPC_WORK_RESTART);
    return ScsiAdapterControlSuccess;
  }
  if(Type==ScsiRestartAdapter && D && !D->MiniPowerActive &&
     D->MiniPowerState==MtkUfsMiniPowerHostStopped && D->MiniPowerAdmissionClosed &&
     D->Stage==UfsStopped && !D->Transport.Attached && !D->DmaQuarantined) {
    /* D0 handoff restored board clocks first; the upper filter owns the later
       private RestartHost request that powers the device back up. */
    return ScsiAdapterControlSuccess;
  }
  return ScsiAdapterControlUnsuccessful;
}
NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject,PUNICODE_STRING RegistryPath) {
  HW_INITIALIZATION_DATA H;
  if(!DriverObject || !RegistryPath) return STATUS_NOT_SUPPORTED;
  RtlZeroMemory(&H,sizeof(H));
  // The controller is enumerated by ACPI (HANA678B).
  H.HwInitializationDataSize=sizeof(H); H.AdapterInterfaceType=ACPIBus;
  H.HwFindAdapter=UfsFind; H.HwInitialize=UfsInitialize; H.HwStartIo=UfsStartIo;
  H.HwInterrupt=UfsInterrupt; H.HwResetBus=UfsReset; H.HwAdapterControl=UfsControl;
  H.DeviceExtensionSize=sizeof(UFS_DEVICE); H.SrbExtensionSize=16; H.NumberOfAccessRanges=2;
  H.MapBuffers=STOR_MAP_ALL_BUFFERS_INCLUDING_READ_WRITE; H.NeedPhysicalAddresses=TRUE;
  H.AutoRequestSense=TRUE; H.SrbTypeFlags=SRB_TYPE_FLAG_SCSI_REQUEST_BLOCK;
  H.AddressTypeFlags=ADDRESS_TYPE_FLAG_BTL8;
  H.FeatureSupport=STOR_FEATURE_ADAPTER_NOT_REQUIRE_IO_PORT;
  return (NTSTATUS)StorPortInitialize(DriverObject,RegistryPath,&H,NULL);
}
