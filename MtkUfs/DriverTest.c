/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <ntddk.h>
#include <storport.h>
#include <stdarg.h>
ULONG TestInitialize(PVOID,PVOID,PHW_INITIALIZATION_DATA,PVOID);
PVOID TestMap(PVOID,INTERFACE_TYPE,ULONG,STOR_PHYSICAL_ADDRESS,ULONG,BOOLEAN);
VOID TestUnmap(PVOID,PVOID);
PVOID TestDma(PVOID,PPORT_CONFIGURATION_INFORMATION,ULONG);
STOR_PHYSICAL_ADDRESS TestPhysical(PVOID,PSCSI_REQUEST_BLOCK,PVOID,PULONG);
ULONG TestRead(PVOID,PULONG);
VOID TestWrite(PVOID,PULONG,ULONG);
VOID TestNotify(SCSI_NOTIFICATION_TYPE,PVOID,...);
VOID TestTime(PLARGE_INTEGER);
ULONG TestPerformanceCounter(PVOID,PLARGE_INTEGER,PLARGE_INTEGER);
VOID TestStall(ULONG);
BOOLEAN TestSynchronize(PVOID,PSTOR_SYNCHRONIZED_ACCESS,PVOID);
BOOLEAN TestEnablePassiveInitialization(PVOID,PHW_PASSIVE_INITIALIZE_ROUTINE);
VOID TestInitializeDpc(PVOID,PSTOR_DPC,PHW_DPC_ROUTINE);
BOOLEAN TestIssueDpc(PVOID,PSTOR_DPC,PVOID,PVOID);
VOID TestAcquireSpinLock(PVOID,STOR_SPINLOCK,PVOID,PSTOR_LOCK_HANDLE);
VOID TestReleaseSpinLock(PVOID,PSTOR_LOCK_HANDLE);
#if defined(__clang__) || defined(__GNUC__)
typedef __typeof__(&StorPortEnablePassiveInitialization) SDK_ENABLE_PASSIVE_INIT;
typedef __typeof__(&StorPortInitializeDpc) SDK_INITIALIZE_DPC;
typedef __typeof__(&StorPortIssueDpc) SDK_ISSUE_DPC;
typedef __typeof__(&StorPortAcquireSpinLock) SDK_ACQUIRE_SPIN_LOCK;
typedef __typeof__(&StorPortReleaseSpinLock) SDK_RELEASE_SPIN_LOCK;
typedef __typeof__(&StorPortSynchronizeAccess) SDK_SYNCHRONIZE_ACCESS;
typedef __typeof__(&StorPortQueryPerformanceCounter) SDK_PERFORMANCE_COUNTER;
_Static_assert(__builtin_types_compatible_p(__typeof__(&TestEnablePassiveInitialization),SDK_ENABLE_PASSIVE_INIT),
               "passive-init mock must match WDK StorPort signature");
_Static_assert(__builtin_types_compatible_p(__typeof__(&TestInitializeDpc),SDK_INITIALIZE_DPC),
               "DPC-init mock must match WDK StorPort signature");
_Static_assert(__builtin_types_compatible_p(__typeof__(&TestIssueDpc),SDK_ISSUE_DPC),
               "DPC-issue mock must match WDK StorPort signature");
_Static_assert(__builtin_types_compatible_p(__typeof__(&TestAcquireSpinLock),SDK_ACQUIRE_SPIN_LOCK),
               "lock-acquire mock must match WDK StorPort signature");
_Static_assert(__builtin_types_compatible_p(__typeof__(&TestReleaseSpinLock),SDK_RELEASE_SPIN_LOCK),
               "lock-release mock must match WDK StorPort signature");
_Static_assert(__builtin_types_compatible_p(__typeof__(&TestSynchronize),SDK_SYNCHRONIZE_ACCESS),
               "synchronize-access mock must match WDK StorPort signature");
_Static_assert(__builtin_types_compatible_p(__typeof__(&TestPerformanceCounter),SDK_PERFORMANCE_COUNTER),
               "performance-counter mock must match WDK StorPort signature");
#endif
#define StorPortInitialize TestInitialize
#define StorPortGetDeviceBase TestMap
#define StorPortFreeDeviceBase TestUnmap
#define StorPortGetUncachedExtension TestDma
#define StorPortGetPhysicalAddress TestPhysical
#undef StorPortReadRegisterUlong
#undef StorPortWriteRegisterUlong
#define StorPortReadRegisterUlong TestRead
#define StorPortWriteRegisterUlong TestWrite
#define StorPortNotification TestNotify
#define StorPortQuerySystemTime TestTime
#define StorPortQueryPerformanceCounter TestPerformanceCounter
#define StorPortStallExecution TestStall
#define StorPortSynchronizeAccess TestSynchronize
#undef StorPortEnablePassiveInitialization
#undef StorPortInitializeDpc
#undef StorPortIssueDpc
#undef StorPortAcquireSpinLock
#undef StorPortReleaseSpinLock
#define StorPortEnablePassiveInitialization TestEnablePassiveInitialization
#define StorPortInitializeDpc TestInitializeDpc
#define StorPortIssueDpc TestIssueDpc
#define StorPortAcquireSpinLock TestAcquireSpinLock
#define StorPortReleaseSpinLock TestReleaseSpinLock
PUCHAR TestRegistryBuffer(PVOID,PULONG);
BOOLEAN TestRegistryWrite(PVOID,PUCHAR,ULONG,ULONG,PUCHAR,ULONG);
VOID TestRegistryFree(PVOID,PUCHAR);
#define StorPortAllocateRegistryBuffer TestRegistryBuffer
#define StorPortRegistryWrite TestRegistryWrite
#define StorPortFreeRegistryBuffer TestRegistryFree
ULONG TestInitializeWorker(PVOID,PVOID *);
ULONG TestQueueWorkItem(PVOID,PHW_WORKITEM,PVOID,PVOID);
#define StorPortInitializeWorker TestInitializeWorker
#define StorPortQueueWorkItem TestQueueWorkItem
PSTOR_SCATTER_GATHER_LIST TestScatterGather(PVOID,PVOID);
#undef StorPortGetScatterGatherList
#define StorPortGetScatterGatherList TestScatterGather
static void TestCopyProbe(void *,ULONG,ULONG);
#define UFS_COPY_OUT_PROBE(Destination,Done,Total) TestCopyProbe((Destination),(Done),(Total))
#define UFS_DIRECT_TRANSFERS 1   /* off in the driver; its code is still tested here */
/* Dump mode: a hundred polls a second keeps its waits inside the emulator's
 * budget; hibernation is switched per test (off in the driver). */
#define UFS_DUMP_POLLS_PER_SECOND 100U
static BOOLEAN TestDumpHibernation;
#define UFS_DUMP_HIBERNATION TestDumpHibernation
/* T70DriverTrace.h: lifecycle traces at PASSIVE_LEVEL only, printed nowhere. */
#undef KeGetCurrentIrql
#define KeGetCurrentIrql() (PASSIVE_LEVEL)
static ULONG MockT70Debug(ULONG Component,ULONG Level,PCSTR Format,...) {
  UNREFERENCED_PARAMETER(Component); UNREFERENCED_PARAMETER(Level); UNREFERENCED_PARAMETER(Format);
  return 0;
}
#define DbgPrintEx MockT70Debug
#include "Driver.c"
#undef KeGetCurrentIrql
#undef DbgPrintEx
#pragma function(memcpy,memset)
static void MaybeInjectFatalDuringCopy(void *,size_t);
static BOOLEAN ShouldInjectFatalDuringCopy(void *,size_t);
void *memcpy(void *A,const void *B,size_t N) {
  volatile UCHAR *D=A; const volatile UCHAR *S=B; size_t I=0;
  if(ShouldInjectFatalDuringCopy(A,N)) {
    while(I+8<=N/2) {
      D[I]=S[I]; D[I+1]=S[I+1]; D[I+2]=S[I+2]; D[I+3]=S[I+3];
      D[I+4]=S[I+4]; D[I+5]=S[I+5]; D[I+6]=S[I+6]; D[I+7]=S[I+7]; I+=8;
    }
    while(I<N/2) { D[I]=S[I]; I++; }
    MaybeInjectFatalDuringCopy(A,I);
  }
  while(I+8<=N) {
    D[I]=S[I]; D[I+1]=S[I+1]; D[I+2]=S[I+2]; D[I+3]=S[I+3];
    D[I+4]=S[I+4]; D[I+5]=S[I+5]; D[I+6]=S[I+6]; D[I+7]=S[I+7]; I+=8;
  }
  while(I<N) { D[I]=S[I]; I++; }
  return A;
}
/* Eight bytes a store: Reset clears UFS_DEVICE (with its 128 KiB GptWrite)
 * about a hundred times within the emulator's instruction budget. */
void *memset(void *A,int C,size_t N) {
  volatile UCHAR *D=A; UCHAR V=(UCHAR)C; size_t I=0;
  ULONGLONG W=(ULONGLONG)V*0x0101010101010101ULL;
  while(I<N && ((ULONG_PTR)(D+I)&7U)) { D[I]=V; I++; }
  while(I+8<=N) { *(volatile ULONGLONG *)(D+I)=W; I+=8; }
  while(I<N) { D[I]=V; I++; }
  return A;
}
static ULONG Failure,Checks;
#define CHECK(X) do { Checks++; if(!(X) && !Failure) Failure=__LINE__; } while(0)
static UFS_DEVICE D;
static ULONG Reg[UFS_MMIO_BYTES/4],Handoff[4];
static __declspec(align(4096)) UCHAR Dma[MTK_UFS_DMA_BYTES*MTK_UFS_MAX_TRANSFER_SLOTS+4096];
static SCSI_REQUEST_BLOCK QueueRequest[MTK_UFS_MAX_TRANSFER_SLOTS+1];
static UCHAR QueueData[MTK_UFS_MAX_TRANSFER_SLOTS+1][MTK_UFS_BLOCK_BYTES];
static PORT_CONFIGURATION_INFORMATION Config;
static ACCESS_RANGE Ranges[2];
static SCSI_REQUEST_BLOCK S,Second;
static SCSI_POWER_REQUEST_BLOCK StorPowerSrb;
static UCHAR Data[MTK_UFS_DATA_BYTES],Sense[32];
typedef struct {
  SRB_IO_CONTROL Header;
  UCHAR Request[MTK_UFS_POWER_REQUEST_BYTES];
} UFS_POWER_TEST_BUFFER;
C_ASSERT(sizeof(UFS_POWER_TEST_BUFFER)==92);
C_ASSERT(FIELD_OFFSET(UFS_POWER_TEST_BUFFER,Request)==28);
static UFS_POWER_TEST_BUFFER PowerBuffer;
static MTK_UFS_POWER_REQUEST PowerRequest;
static UCHAR DmaPrefix[0x100];
static ULONG Maps,Unmaps,MapFail,DmaFail,PhysicalCalls,PhysicalBad,WriteCount,Completes,Timers,Stalls;
static ULONG TimerArmCount,TimerCancelCount,LastTimerInterval;
static ULONG CompletedStatus,CompletedBytes,LockDepth,SyncCalls;
static ULONG DpcDepth, DpcIssueCount, DpcDispatchCount, DpcInitCount, PassiveInitCount;
static ULONG AcquireCount, InjectFatalAcquireAt, LinkDownCount, BusChangeCount;
static BOOLEAN UicSilent, HceStuck, IeStuck, DpcQueued, PassiveInitAllowed, InjectFatalDuringCopy, TimerScheduled;
static BOOLEAN InjectStopDuringCopy, ReenterOnComplete, ReentrantStartResult, TimerOnComplete;
static SCSI_ADAPTER_CONTROL_STATUS StopDuringCopyStatus;
static ULONGLONG Clock,PerfClock,PerfFrequency;
static ULONG WallTimeCalls,PerfQueryStatus;
static ULONG ReadCount,DmaCalls,PerfCalls;
/* The device behind the dump copy (DumpRespond): it answers each command
 * its doorbell rings, after DumpDelay stalls, never (DumpHang) or with a
 * fatal host error (DumpFatal). */
static BOOLEAN DumpDevice,DumpHang,DumpFatal,H8ExitSilent,H8ExitBadPower;
static ULONG DumpDelay,DumpCountdown,DumpOpCount,DumpCheckCount,LiveDoorPolls;
static ULONG DumpWriteBytes,DumpWriteSum,DmeSetArg1,DmeSetValue,UicCount,UtrlClears,DumpLengths[64];
static ULONG DmeDelay,DmeCountdown,IrqStorm;
static BOOLEAN TransferReassert;
static UCHAR DumpOps[64],DumpLuns[64],DumpPower[64],DumpCheckKey,DumpCheckAsc,UicLog[8];
static void DumpRespond(void);
static HW_INITIALIZATION_DATA Registered;
static PHW_BUILDIO RegisteredBuildIo;
static PHW_PASSIVE_INITIALIZE_ROUTINE SavedPassiveInitialize;
static PHW_DPC_ROUTINE SavedDpcRoutine;
static PHW_STARTIO NativeStartIo=UfsStartIo;
static PHW_TIMER NativeTimer=UfsTimer;
static BOOLEAN ShouldInjectFatalDuringCopy(void *Destination,size_t Length) {
  return (BOOLEAN)(Destination==Data && Length==4096 &&
                   (InjectStopDuringCopy || InjectFatalDuringCopy));
}
/* The read copy out of the data area (UfsCopyOut), halfway through. */
static void TestCopyProbe(void *Destination,ULONG Done,ULONG Total) {
  if(ShouldInjectFatalDuringCopy(Destination,Total)) MaybeInjectFatalDuringCopy(Destination,Done);
}
static void MaybeInjectFatalDuringCopy(void *Destination,size_t Offset) {
  if(InjectStopDuringCopy && Destination==Data && Offset==4096/2) {
    InjectStopDuringCopy=FALSE; LockDepth++;
    StopDuringCopyStatus=UfsControl(&D,ScsiStopAdapter,NULL);
    LockDepth--;
  }
  if(InjectFatalDuringCopy && Destination==Data && Offset==4096/2) {
    InjectFatalDuringCopy=FALSE; Reg[0x20/4]|=MTK_UFS_ERROR_INTERRUPTS;
    LockDepth++; (void)UfsInterrupt(&D); LockDepth--;
  }
}
static UCHAR RegistryBuffer[512];
static UFS_FIND_RECORD LastRecord;
static UFS_INIT_RECORD LastInit;
static UFS_IO_RECORD LastIo;
static ULONG RegistryAllocs,RegistryWrites,RegistryFrees,InitAllocs,InitWrites,IoWrites;
/* The request's scatter/gather list as Storport hands it over (NULL: none,
 * which keeps every request on the data area, as all older tests expect). */
typedef struct { ULONG NumberOfElements; ULONG_PTR Reserved; STOR_SCATTER_GATHER_ELEMENT List[40]; } TEST_SG_LIST;
C_ASSERT(FIELD_OFFSET(TEST_SG_LIST,List)==FIELD_OFFSET(STOR_SCATTER_GATHER_LIST,List));
static TEST_SG_LIST SgStorage;
static PSTOR_SCATTER_GATHER_LIST SgList;
static ULONG SgCalls;
PSTOR_SCATTER_GATHER_LIST TestScatterGather(PVOID Extension,PVOID Request) {
  CHECK(Extension==&D && Request && !LockDepth); SgCalls++; return SgList;
}
static void SgSet(ULONG Count,const ULONGLONG *Address,const ULONG *Length) {
  ULONG I;
  RtlZeroMemory(&SgStorage,sizeof(SgStorage));
  SgStorage.NumberOfElements=Count;
  for(I=0;I<Count;I++) {
    SgStorage.List[I].PhysicalAddress.QuadPart=(LONGLONG)Address[I]; SgStorage.List[I].Length=Length[I];
  }
  SgList=(PSTOR_SCATTER_GATHER_LIST)&SgStorage;
}
static ULONG WorkerInits,WorkQueued,QueuedAtStop;
static BOOLEAN StopAtDpcExit;
static PHW_WORKITEM SavedWork;
static UCHAR WorkerToken;
ULONG TestInitializeWorker(PVOID Extension,PVOID *Worker) {
  CHECK(Extension==&D && Worker && !LockDepth && !DpcDepth);
  WorkerInits++; *Worker=&WorkerToken; return STOR_STATUS_SUCCESS;
}
ULONG TestQueueWorkItem(PVOID Extension,PHW_WORKITEM Callback,PVOID Worker,PVOID Context) {
  CHECK(Extension==&D && Callback==UfsRecordWork && Worker==&WorkerToken && !Context && !LockDepth && !SavedWork);
  WorkQueued++; SavedWork=Callback; return STOR_STATUS_SUCCESS;
}
static void RunWork(void) {
  PHW_WORKITEM Work=SavedWork;
  CHECK(!LockDepth && !DpcDepth);
  SavedWork=NULL; if(Work) Work(&D,NULL,&WorkerToken);
}
PUCHAR TestRegistryBuffer(PVOID Extension,PULONG Length) {
  CHECK(Extension==&D && Length && (*Length==sizeof(UFS_FIND_RECORD) || *Length==sizeof(UFS_INIT_RECORD) ||
        *Length==sizeof(UFS_IO_RECORD)));
  if(*Length==sizeof(UFS_INIT_RECORD) || *Length==sizeof(UFS_IO_RECORD)) {
    CHECK(!LockDepth && !DpcDepth); if(*Length==sizeof(UFS_INIT_RECORD)) InitAllocs++; return RegistryBuffer;
  }
  RegistryAllocs++; return RegistryBuffer;
}
BOOLEAN TestRegistryWrite(PVOID Extension,PUCHAR Name,ULONG Global,ULONG Type,PUCHAR Buffer,ULONG Length) {
  static const char Expected[]="MtkFindAdapter",ExpectedInit[]="MtkInit",ExpectedIo[]="MtkIo"; ULONG I;
  if(Length==sizeof(UFS_IO_RECORD)) {
    CHECK(Extension==&D && Global==1 && Type==REG_BINARY && Buffer==RegistryBuffer && !LockDepth && !DpcDepth);
    for(I=0;I<sizeof(ExpectedIo);I++) CHECK(Name[I]==(UCHAR)ExpectedIo[I]);
    RtlCopyMemory(&LastIo,Buffer,sizeof(LastIo)); IoWrites++; return TRUE;
  }
  if(Length==sizeof(UFS_INIT_RECORD)) {
    CHECK(Extension==&D && Global==1 && Type==REG_BINARY && Buffer==RegistryBuffer && !LockDepth && !DpcDepth);
    for(I=0;I<sizeof(ExpectedInit);I++) CHECK(Name[I]==(UCHAR)ExpectedInit[I]);
    RtlCopyMemory(&LastInit,Buffer,sizeof(LastInit)); InitWrites++; return TRUE;
  }
  CHECK(Extension==&D && Global==1 && Type==REG_BINARY && Buffer==RegistryBuffer && Length==sizeof(LastRecord));
  for(I=0;I<sizeof(Expected);I++) CHECK(Name[I]==(UCHAR)Expected[I]);
  RtlCopyMemory(&LastRecord,Buffer,sizeof(LastRecord)); RegistryWrites++; return TRUE;
}
VOID TestRegistryFree(PVOID Extension,PUCHAR Buffer) {
  CHECK(Extension==&D && Buffer==RegistryBuffer); RegistryFrees++;
}
static enum {LayoutWindows, LayoutFullWindows, LayoutAndroid, LayoutUbuntu, LayoutBadCrc, LayoutBadHeader,
             LayoutShort, LayoutCheckCondition} TestLayout;
static void Reset(void) {
  TestLayout=LayoutWindows;
  RegistryAllocs=RegistryWrites=RegistryFrees=0; RtlZeroMemory(&LastRecord,sizeof(LastRecord));
  StopAtDpcExit=FALSE; QueuedAtStop=0;
  InitAllocs=InitWrites=WorkerInits=WorkQueued=0; SavedWork=NULL; RtlZeroMemory(&LastInit,sizeof(LastInit));
  IoWrites=SgCalls=0; SgList=NULL; RtlZeroMemory(&LastIo,sizeof(LastIo));
  RtlZeroMemory(&D,sizeof(D)); RtlZeroMemory(Reg,sizeof(Reg)); RtlZeroMemory(&Config,sizeof(Config));
  RtlZeroMemory(Ranges,sizeof(Ranges)); RtlZeroMemory(&S,sizeof(S)); RtlZeroMemory(&Second,sizeof(Second));
  RtlFillMemory(Dma,MTK_UFS_DMA_BYTES+4096,0xa5); RtlFillMemory(Data,sizeof(Data),0x7a); RtlFillMemory(Sense,sizeof(Sense),0x7b);
  Reg[0]=0x01000000; Reg[2]=0x210; Reg[0x34/4]=1; Reg[0x30/4]=15;
  Reg[0x2240/4]=0x10450000;
  Handoff[0]=1; Handoff[1]=(ULONG)UFS_MMIO; Handoff[2]=2; Handoff[3]=1;
  Ranges[0].RangeStart.QuadPart=UFS_MMIO; Ranges[0].RangeLength=UFS_MMIO_BYTES; Ranges[0].RangeInMemory=TRUE;
  Ranges[1].RangeStart.QuadPart=UFS_HANDOFF; Ranges[1].RangeLength=16; Ranges[1].RangeInMemory=TRUE;
  Config.Length=sizeof(Config); Config.AdapterInterfaceType=ACPIBus; Config.NumberOfAccessRanges=2;
  Config.MultipleRequestPerLu=TRUE; /* Storport initializes this field. */
  Config.AccessRanges=(ACCESS_RANGE (*)[])Ranges; Config.BusInterruptVector=169; Config.InterruptMode=LevelSensitive;
  Maps=Unmaps=MapFail=DmaFail=PhysicalCalls=PhysicalBad=WriteCount=Completes=Timers=Stalls=0;
  TimerArmCount=TimerCancelCount=0; TimerScheduled=FALSE;
  LockDepth=SyncCalls=DpcDepth=DpcIssueCount=DpcDispatchCount=DpcInitCount=PassiveInitCount=0;
  AcquireCount=InjectFatalAcquireAt=LinkDownCount=BusChangeCount=0;
  DpcQueued=FALSE; PassiveInitAllowed=TRUE;
  ReadCount=DmaCalls=PerfCalls=0; TestDumpHibernation=TRUE;
  DumpDevice=DumpHang=DumpFatal=H8ExitSilent=H8ExitBadPower=FALSE;
  DumpDelay=DumpCountdown=DumpOpCount=DumpCheckCount=LiveDoorPolls=0;
  DumpWriteBytes=DumpWriteSum=DmeSetArg1=DmeSetValue=UicCount=UtrlClears=0;
  DmeDelay=DmeCountdown=IrqStorm=0; TransferReassert=FALSE;
  UicSilent=HceStuck=IeStuck=InjectFatalDuringCopy=InjectStopDuringCopy=FALSE;
  StopDuringCopyStatus=ScsiAdapterControlUnsuccessful;
  ReenterOnComplete=ReentrantStartResult=TimerOnComplete=FALSE;
  SavedPassiveInitialize=NULL; SavedDpcRoutine=NULL; Clock=100000000;
  PerfClock=100000000; PerfFrequency=10000000; WallTimeCalls=0; PerfQueryStatus=STOR_STATUS_SUCCESS;
}
ULONG TestInitialize(PVOID A,PVOID B,PHW_INITIALIZATION_DATA H,PVOID C) {
  UNREFERENCED_PARAMETER(A); UNREFERENCED_PARAMETER(B); CHECK(!C); Registered=*H; return 0;
}
PVOID TestMap(PVOID E,INTERFACE_TYPE Bus,ULONG Number,STOR_PHYSICAL_ADDRESS Address,ULONG Bytes,BOOLEAN Port) {
  CHECK(E==&D && Bus==ACPIBus && !Number && !Port); Maps++;
  if(MapFail==Maps) return NULL;
  if((ULONGLONG)Address.QuadPart==UFS_HANDOFF) { CHECK(Bytes==16); return Handoff; }
  CHECK((ULONGLONG)Address.QuadPart==UFS_MMIO && Bytes==UFS_MMIO_BYTES); return Reg;
}
VOID TestUnmap(PVOID E,PVOID Base) { CHECK(E==&D && (Base==Handoff||Base==Reg)); Unmaps++; }
PVOID TestDma(PVOID E,PPORT_CONFIGURATION_INFORMATION C,ULONG N) {
  DmaCalls++;
  CHECK(E==&D && C==&Config && N==D.DmaSlots*MTK_UFS_DMA_BYTES+1023);
  CHECK(C->Master && C->ScatterGather && C->MapBuffers==3 && C->DmaAddressWidth==36);
  CHECK(C->SynchronizationModel==StorSynchronizeFullDuplex && C->MaxNumberOfIO==D.DmaSlots && !C->VirtualDevice);
  if(DmaFail==1 || (DmaFail==2 && D.DmaSlots>1)) return NULL;
  return Dma;
}
STOR_PHYSICAL_ADDRESS TestPhysical(PVOID E,PSCSI_REQUEST_BLOCK Request,PVOID Buffer,PULONG Length) {
  STOR_PHYSICAL_ADDRESS P;
  CHECK(E==&D && !Request && (PUCHAR)Buffer>=Dma && (PUCHAR)Buffer<Dma+sizeof(Dma));
  PhysicalCalls++;
  P.QuadPart=0x80000000ULL+((PUCHAR)Buffer-Dma);
  if(PhysicalBad==1) *Length=16;
  if(PhysicalBad==2) P.QuadPart=0x1000000000ULL+((PUCHAR)Buffer-Dma);
  if(PhysicalBad==3 && PhysicalCalls==2) P.QuadPart+=1024;
  return P;
}
ULONG TestRead(PVOID E,PULONG Address) {
  CHECK(E==&D); ReadCount++;
  CHECK((Address>=Reg && Address<Reg+ARRAYSIZE(Reg)) || (Address>=Handoff && Address<Handoff+4));
  return *Address;
}
VOID TestWrite(PVOID E,PULONG Address,ULONG Value) {
  ULONG Offset=(ULONG)((PUCHAR)Address-(PUCHAR)Reg);
  CHECK(E==&D && Offset<sizeof(Reg) && !(Offset&3) &&
        (LockDepth==1 || DpcDepth==1 || (D.DumpMode && !LockDepth && !DpcDepth))); WriteCount++;
  if(Offset==0x20) {
    *Address&=~Value;
    if(TransferReassert && (Value&1U)) { *Address|=1U; TransferReassert=FALSE; }
  } else if(Offset==0x58) *Address|=Value;
  else if(Offset==0x24 && !Value && IeStuck) { }
  else if(Offset==0x34 && !Value) {
    if(!HceStuck) { *Address=0; Reg[0x58/4]=Reg[0x78/4]=0; }
  } else *Address=Value;
  /* No live UIC command is issued with InterruptLock held. */
  if(Offset==0x90) CHECK(D.DumpMode || !LockDepth);
  /* A DME_GET is answered at once, as the tablet link after the stock LK:
   * FAST/FAST, HS-G3 rate B, two lanes each way; or after DmeDelay polls. */
  if(Offset==0x90 && Value==1 && !UicSilent) {
    ULONG A=Reg[0x94/4]>>16;
    if(DmeDelay) DmeCountdown=DmeDelay; else { Reg[0x20/4]|=1U<<10; Reg[0x98/4]=0; }
    Reg[0x9c/4]=A==0x1571?0x11:A==0x1583||A==0x1568||A==0x1587?3:A==0x156a?2:2;
  }
  /* A source that is pending again whenever IE is unmasked (IrqStorm). */
  if(Offset==0x24 && Value==MTK_UFS_INTERRUPTS && IrqStorm) Reg[0x20/4]|=IrqStorm;
  if(Offset==0x90 && UicCount<ARRAYSIZE(UicLog)) UicLog[UicCount++]=(UCHAR)Value;
  /* DME_SET, and Hibernate8 exit: UHXS, UPMCRS PWR_LOCAL and the link probe up. */
  if(Offset==0x90 && Value==2 && !UicSilent) {
    DmeSetArg1=Reg[0x94/4]; DmeSetValue=Reg[0x9c/4]; Reg[0x20/4]|=1U<<10; Reg[0x98/4]=0;
  }
  if(Offset==0x90 && Value==0x18 && !UicSilent && !H8ExitSilent) {
    Reg[0x20/4]|=(1U<<10)|(1U<<5);
    Reg[0x30/4]=(Reg[0x30/4]&~0x700U)|(H8ExitBadPower?0x200U:0x100U);
    if(!H8ExitBadPower) Reg[0x22c8/4]=0x20000000;
  }
  /* UTRLCLR/UTMRLCLR: a 0 bit clears that doorbell slot. */
  if(Offset==0x5c) { Reg[0x58/4]&=Value; UtrlClears++; }
  if(Offset==0x7c) Reg[0x78/4]&=Value;
  if(Offset==0x58 && Value==1 && DumpDevice) {
    if(DumpFatal) Reg[0x20/4]|=1U<<16;
    else if(DumpDelay) DumpCountdown=DumpDelay;
    else if(!DumpHang) DumpRespond();
  }
}
VOID TestNotify(SCSI_NOTIFICATION_TYPE Type,PVOID E,...) {
  va_list A; CHECK(E==&D && LockDepth<=1 && DpcDepth<=1); va_start(A,E);
  if(Type==RequestComplete) {
    PSCSI_REQUEST_BLOCK Request=va_arg(A,PSCSI_REQUEST_BLOCK);
    BOOLEAN Queued=FALSE;
    for(ULONG I=0;I<RTL_NUMBER_OF(QueueRequest);I++) if(Request==&QueueRequest[I]) Queued=TRUE;
    CHECK((Queued || Request==&S || Request==&Second || Request==(PSCSI_REQUEST_BLOCK)&StorPowerSrb) &&
          ((LockDepth==1 && !DpcDepth) || (!LockDepth && DpcDepth==1) ||
          (D.DumpMode && !LockDepth && !DpcDepth))); Completes++;
    CompletedStatus=Request->SrbStatus; CompletedBytes=Request->DataTransferLength;
    if(TimerOnComplete && Request==&S) {
      CHECK(TimerScheduled && D.DpcRunning && !LockDepth);
      TimerOnComplete=TimerScheduled=FALSE;
      NativeTimer(&D);
    }
    if(ReenterOnComplete && Request==&S) {
      ReenterOnComplete=FALSE; ReentrantStartResult=NativeStartIo(&D,&Second);
    }
  } else if(Type==RequestTimerCall) {
    PHW_TIMER Timer=va_arg(A,PHW_TIMER); ULONG Interval=va_arg(A,ULONG);
    CHECK(Timer==NativeTimer && LockDepth==1);
    if(!Interval) { CHECK(!D.TimerArmed); TimerScheduled=FALSE; TimerCancelCount++; }
    else {
      CHECK(D.TimerArmed && Interval==((D.StopRetryPending ||
            (D.PendingShutdown && D.ShutdownPhase==UfsShutdownHibernate8) ||
            D.Transport.StopInProgress || D.DpcDeferred)?
            UFS_STOP_RETRY_US:UFS_TICK_US)); TimerScheduled=TRUE; TimerArmCount++;
      LastTimerInterval=Interval;
    }
    Timers++;
  } else if(Type==LinkDown) {
    CHECK(!LockDepth && DpcDepth==1); LinkDownCount++;
  } else if(Type==BusChangeDetected) {
    UCHAR PathId=(UCHAR)va_arg(A,int);
    CHECK(!PathId && !LockDepth && DpcDepth==1 && D.Stage==UfsReady); BusChangeCount++;
  } else CHECK(FALSE);
  va_end(A);
}
VOID TestTime(PLARGE_INTEGER T) { WallTimeCalls++; T->QuadPart=Clock; }
ULONG TestPerformanceCounter(PVOID E,PLARGE_INTEGER F,PLARGE_INTEGER C) {
  CHECK(E==&D && C!=NULL); PerfCalls++;
  if(F) F->QuadPart=(LONGLONG)PerfFrequency;
  C->QuadPart=(LONGLONG)PerfClock;
  return PerfQueryStatus;
}
/* Live polls run in the DPC and never under InterruptLock (DIRQL); the dump
 * copy polls from HwStartIo/HwInitialize, where it owns the processor. */
VOID TestStall(ULONG Us) {
  CHECK(Us==10 && !LockDepth && (D.DumpMode?!DpcDepth:DpcDepth==1)); Stalls++;
  if(DmeCountdown && !--DmeCountdown) { Reg[0x20/4]|=1U<<10; Reg[0x98/4]=0; }
  if(DumpCountdown && !--DumpCountdown && !DumpHang) DumpRespond();
  if(LiveDoorPolls && !--LiveDoorPolls) Reg[0x58/4]=0;
}
BOOLEAN TestSynchronize(PVOID E,PSTOR_SYNCHRONIZED_ACCESS Callback,PVOID Context) {
  BOOLEAN Result; CHECK(E==&D && LockDepth==0); LockDepth++; SyncCalls++;
  Result=Callback(E,Context); LockDepth--; return Result;
}
BOOLEAN TestEnablePassiveInitialization(PVOID E,PHW_PASSIVE_INITIALIZE_ROUTINE Callback) {
  CHECK(E==&D && Callback==UfsPassiveInitialize && !LockDepth && !DpcDepth);
  PassiveInitCount++; SavedPassiveInitialize=Callback; return PassiveInitAllowed;
}
VOID TestInitializeDpc(PVOID E,PSTOR_DPC Dpc,PHW_DPC_ROUTINE Callback) {
  CHECK(E==&D && Dpc==&D.Dpc && Callback==UfsDpc && !LockDepth && !DpcDepth);
  DpcInitCount++; SavedDpcRoutine=Callback;
}
BOOLEAN TestIssueDpc(PVOID E,PSTOR_DPC Dpc,PVOID Arg1,PVOID Arg2) {
  CHECK(E==&D && Dpc==&D.Dpc && !Arg1 && !Arg2 && LockDepth==1);
  DpcIssueCount++;
  if(DpcQueued) return FALSE;
  DpcQueued=TRUE; return TRUE;
}
VOID TestAcquireSpinLock(PVOID E,STOR_SPINLOCK LockType,PVOID Parameters,PSTOR_LOCK_HANDLE Handle) {
  CHECK(E==&D && LockType==InterruptLock && !Parameters && !LockDepth);
  LockDepth++; AcquireCount++;
  if(InjectFatalAcquireAt && AcquireCount==InjectFatalAcquireAt) {
    InjectFatalAcquireAt=0; Reg[0x20/4]|=MTK_UFS_ERROR_INTERRUPTS;
    CHECK(UfsInterrupt(&D));
  }
  UNREFERENCED_PARAMETER(Handle);
}
VOID TestReleaseSpinLock(PVOID E,PSTOR_LOCK_HANDLE Handle) {
  CHECK(E==&D && LockDepth==1); LockDepth--;
  if(StopAtDpcExit && DpcDepth && !D.DpcRunning) {
    StopAtDpcExit=FALSE;
    LockDepth++;
    CHECK(UfsControl(&D,ScsiStopAdapter,NULL)==ScsiAdapterControlSuccess);
    LockDepth--;
    QueuedAtStop=WorkQueued;
  }
  UNREFERENCED_PARAMETER(Handle);
}
static void RunDpcs(void) {
  ULONG I=0;
  CHECK(!LockDepth && !DpcDepth);
  while(DpcQueued && I++<16) {
    DpcQueued=FALSE; DpcDispatchCount++; DpcDepth++;
    SavedDpcRoutine(&D.Dpc,&D,NULL,NULL);
    DpcDepth--;
  }
  CHECK(!DpcQueued);
}
static BOOLEAN TestStartIo(PVOID E,PSCSI_REQUEST_BLOCK Request) {
  BOOLEAN Result=NativeStartIo(E,Request);
  RunDpcs(); return Result;
}
static void TestTick(PVOID E) {
  TimerScheduled=FALSE; NativeTimer(E); RunDpcs();
}
#define UfsStartIo TestStartIo
#define UfsTimer TestTick
static ULONG Find(void) { BOOLEAN Again=TRUE; ULONG R=UfsFind(&D,NULL,NULL,NULL,&Config,&Again); CHECK(!Again); return R; }
static BOOLEAN Initialize(void) {
  BOOLEAN R;
  CHECK(!LockDepth && !DpcDepth);
  R=UfsInitialize(&D);
  if(!R) return FALSE;
  CHECK(SavedPassiveInitialize==UfsPassiveInitialize && !LockDepth && !DpcDepth);
  if(!SavedPassiveInitialize(&D)) return FALSE;
  RunDpcs();
  return D.Stage==UfsNop && !D.DmaQuarantined;
}
static BOOLEAN InterruptOnly(void) {
  BOOLEAN R; CHECK(!LockDepth && !DpcDepth); LockDepth++; R=UfsInterrupt(&D); LockDepth--; return R;
}
static void CompleteLayout(void);
static BOOLEAN Interrupt(void) {
  BOOLEAN R=InterruptOnly();
  if(R) RunDpcs();
  if(D.Stage==UfsGptHeader) CompleteLayout();
  return R;
}
static void TickOnly(void) { CHECK(!LockDepth && !DpcDepth); TimerScheduled=FALSE; NativeTimer(&D); }
static void QueueWork(ULONG Work) {
  CHECK(!LockDepth && !DpcDepth); LockDepth++; UfsQueueDpcLocked(&D,Work); LockDepth--;
}
static SCSI_ADAPTER_CONTROL_STATUS Control(SCSI_ADAPTER_CONTROL_TYPE T,PVOID P) {
  SCSI_ADAPTER_CONTROL_STATUS R; CHECK(!LockDepth && !DpcDepth); LockDepth++; R=UfsControl(&D,T,P); LockDepth--; RunDpcs(); return R;
}
static SCSI_ADAPTER_CONTROL_STATUS ControlOnly(SCSI_ADAPTER_CONTROL_TYPE T,PVOID P) {
  SCSI_ADAPTER_CONTROL_STATUS R; CHECK(!LockDepth && !DpcDepth); LockDepth++; R=UfsControl(&D,T,P); LockDepth--; return R;
}
static void FinishSlot(ULONG Slot,BOOLEAN Nop) {
  UCHAR *P=Dma+Slot*MTK_UFS_DMA_BYTES+MTK_UFS_RESPONSE_OFFSET;
  RtlZeroMemory(P,64); P[0]=Nop?0x20:0x21; P[2]=Nop?0:D.Transport.Slot[Slot].Lun;
  P[3]=D.Transport.Slot[Slot].Tag;
  Dma[Slot*MTK_UFS_UTRD_BYTES+8]=0; Reg[0x58/4]&=~(1U<<Slot); Reg[0x20/4]|=1;
}
static void Finish(BOOLEAN Nop) { FinishSlot(0,Nop); }
static void CheckCondition(UCHAR SenseKey,UCHAR Asc) {
  UCHAR *Response=Dma+MTK_UFS_RESPONSE_OFFSET;
  Finish(FALSE);
  Response[7]=2;
  Response[11]=20;
  Response[33]=18;
  Response[34]=0x70;
  Response[36]=SenseKey;
  Response[46]=Asc;
}
static void FinishQuery(UCHAR Opcode,UCHAR Value) {
  UCHAR *P=Dma+MTK_UFS_RESPONSE_OFFSET;
  RtlZeroMemory(P,64); P[0]=0x36; P[3]=D.Transport.Slot[0].Tag;
  P[5]=Opcode==5?1:0x81; P[12]=Opcode; P[13]=4; P[23]=Value;
  Dma[8]=0; Reg[0x58/4]=0; Reg[0x20/4]|=1;
}
static void Capacity(void) {
  ULONGLONG Last=MTK_UFS_USER_BYTES/MTK_UFS_BLOCK_BYTES-1; ULONG I;
  UCHAR *P=Dma+MTK_UFS_DATA_OFFSET; RtlZeroMemory(P,32);
  for(I=0;I<8;I++) P[7-I]=(UCHAR)(Last>>(I*8)); P[10]=0x10;
}
static UCHAR GptHeader[4096],GptArray[128*128],GptShown[4096];
static void GptPut32(UCHAR *P,ULONG V) { ULONG I; for(I=0;I<4;I++) P[I]=(UCHAR)(V>>(8*I)); }
static void GptPut64(UCHAR *P,ULONGLONG V) { ULONG I; for(I=0;I<8;I++) P[I]=(UCHAR)(V>>(8*I)); }
static void MakeLayout(void) {
  static const UCHAR Basic[16]={0xa2,0xa0,0xd0,0xeb,0xe5,0xb9,0x33,0x44,0x87,0xc0,0x68,0xb6,0xb7,0x26,0x99,0xc7};
  static const char Windows[]="Basic data partition";
  const ULONGLONG Last=MTK_UFS_USER_BYTES/MTK_UFS_BLOCK_BYTES-1;
  ULONG I;
  RtlZeroMemory(GptHeader,sizeof(GptHeader)); RtlZeroMemory(GptArray,sizeof(GptArray));
  for(I=0;I<16;I++) GptArray[I]=GptArray[128+I]=GptArray[256+I]=Basic[I];
  GptArray[16]=1; GptArray[128+16]=2; GptArray[256+16]=3;
  GptArray[56]='b'; GptArray[58]='o'; GptArray[60]='o'; GptArray[62]='t';
  GptPut64(GptArray+32,200); GptPut64(GptArray+40,299);
  GptPut64(GptArray+128+32,300); GptPut64(GptArray+128+40,999);
  GptPut64(GptArray+256+32,1000); GptPut64(GptArray+256+40,1200);
  const char *Name=TestLayout==LayoutAndroid?"super":TestLayout==LayoutUbuntu?"userdata":"persist";
  for(I=0;Name[I];I++) GptArray[256+56+2*I]=(UCHAR)Name[I];
  for(I=0;Windows[I];I++) GptArray[128+56+2*I]=(UCHAR)Windows[I];
  RtlCopyMemory(GptHeader,"EFI PART",8); GptPut32(GptHeader+8,0x00010000); GptPut32(GptHeader+12,92);
  GptPut64(GptHeader+24,1); GptPut64(GptHeader+32,Last); GptPut64(GptHeader+40,6); GptPut64(GptHeader+48,Last-5);
  // Keep the full 128-entry disk for the storage checks. Repeated power
  // tests need only the three populated entries.
  ULONG Count=TestLayout==LayoutWindows?3:128;
  GptPut64(GptHeader+72,2); GptPut32(GptHeader+80,Count); GptPut32(GptHeader+84,128);
  GptPut32(GptHeader+88,MtkGptCrc32(GptArray,Count*MTK_GPT_ENTRY_BYTES));
  GptPut32(GptHeader+16,MtkGptCrc32(GptHeader,92));
  if(TestLayout==LayoutBadCrc) GptArray[56]^=1;
  if(TestLayout==LayoutBadHeader) GptHeader[8]^=1;
}
static void CompleteLayout(void) {
  UCHAR *Cdb=Dma+MTK_UFS_COMMAND_OFFSET+16;
  CHECK(D.Transport.Active && Cdb[0]==0x28 && Cdb[5]==1 && Cdb[8]==1);
  MakeLayout();
  RtlCopyMemory(Dma+MTK_UFS_DATA_OFFSET,GptHeader,sizeof(GptHeader));
  Finish(FALSE);
  CHECK(InterruptOnly()); RunDpcs();
  if(TestLayout==LayoutBadHeader) {
    CHECK(D.Stage==UfsReady && !D.Gpt.Writable);
    return;
  }
  CHECK(D.Stage==UfsGptEntries && Cdb[0]==0x28 && Cdb[5]==2 && Cdb[8]==(TestLayout==LayoutWindows?1:4));
  RtlCopyMemory(Dma+MTK_UFS_DATA_OFFSET,GptArray,sizeof(GptArray));
  Finish(FALSE);
  if(TestLayout==LayoutShort) {
    Dma[MTK_UFS_RESPONSE_OFFSET+1]=0x20;
    Dma[MTK_UFS_RESPONSE_OFFSET+15]=1;
  }
  if(TestLayout==LayoutCheckCondition) Dma[MTK_UFS_RESPONSE_OFFSET+7]=2;
  CHECK(InterruptOnly()); RunDpcs();
  CHECK(D.Stage==UfsReady && D.Gpt.Writable==(TestLayout<=LayoutUbuntu));
}

static void Ready(void) {
  CHECK(Find()==SP_RETURN_FOUND && !WriteCount);
  CHECK(Initialize() && D.Stage==UfsNop && Timers==1 && TimerArmCount==1);
  Finish(TRUE); CHECK(Interrupt() && D.Stage==UfsCapacity && D.Transport.Active);
  CHECK(Dma[MTK_UFS_COMMAND_OFFSET+16]==0x9e && Dma[MTK_UFS_COMMAND_OFFSET+2]==2);
  Capacity(); Finish(FALSE); CHECK(Interrupt() && D.Stage==UfsReady && !D.Transport.Active);
  /* Ready is reached after HwInitialize: Storport is asked to rescan BTL 0:0:0. */
  CHECK(BusChangeCount==1);
  UfsTimer(&D); CHECK(!D.TimerArmed && !TimerScheduled);
}
static void ReadRequest(void);
static void ShutdownToHibernate8(void) {
  ReadRequest(); S.Function=SRB_FUNCTION_SHUTDOWN; S.DataTransferLength=0; S.SrbFlags=0;
  CHECK(UfsStartIo(&D,&S) && D.Pending==&S && D.PendingShutdown &&
        D.ShutdownPhase==UfsShutdownCache && !Completes);
  CHECK(Dma[MTK_UFS_COMMAND_OFFSET+16]==0x35 && Dma[MTK_UFS_COMMAND_OFFSET+2]==MTK_UFS_USER_LUN);
  Finish(FALSE); CHECK(Interrupt() && D.Pending==&S && D.Transport.Active &&
        D.ShutdownPhase==UfsShutdownPowerDown && D.Transport.Slot[0].Lun==MTK_UFS_DEVICE_WLUN);
  CHECK(Dma[MTK_UFS_COMMAND_OFFSET+2]==MTK_UFS_DEVICE_WLUN &&
        Dma[MTK_UFS_COMMAND_OFFSET+16]==0x1b && Dma[MTK_UFS_COMMAND_OFFSET+20]==0x30 &&
        Reg[0x34/4]==1 && !Completes);
  Finish(FALSE); CHECK(Interrupt() && D.Pending==&S && !D.Transport.Active &&
        D.ShutdownPhase==UfsShutdownHibernate8 && D.Transport.UicPending);
  CHECK(Reg[0x90/4]==0x17 && !Reg[0x94/4] && !Reg[0x98/4] && !Reg[0x9c/4] &&
        Reg[0x34/4]==1 && !Completes);
}
static void ReadRequest(void) {
  RtlZeroMemory(&S,sizeof(S)); S.Length=sizeof(S); S.Function=SRB_FUNCTION_EXECUTE_SCSI;
  S.DataBuffer=Data; S.DataTransferLength=4096; S.SrbFlags=SRB_FLAGS_DATA_IN; S.TimeOutValue=1;
  S.CdbLength=10; S.Cdb[0]=0x28; S.Cdb[5]=1; S.Cdb[8]=1;
  S.SenseInfoBuffer=Sense; S.SenseInfoBufferLength=sizeof(Sense);
}
static void InitPowerRequest(USHORT Operation,ULONGLONG Generation) {
  RtlZeroMemory(&PowerBuffer,sizeof(PowerBuffer));
  RtlZeroMemory(&PowerRequest,sizeof(PowerRequest));
  PowerBuffer.Header.HeaderLength=sizeof(SRB_IO_CONTROL);
  RtlCopyMemory(PowerBuffer.Header.Signature,MTK_UFS_POWER_SRB_SIGNATURE,8);
  PowerBuffer.Header.ControlCode=MTK_UFS_POWER_SRB_CONTROL_CODE;
  PowerBuffer.Header.Length=sizeof(PowerRequest);
  PowerRequest.Size=sizeof(PowerRequest); PowerRequest.Version=MTK_UFS_POWER_VERSION;
  PowerRequest.Operation=Operation; PowerRequest.Generation=Generation;
  RtlCopyMemory(PowerBuffer.Request,&PowerRequest,sizeof(PowerRequest));
  RtlZeroMemory(&S,sizeof(S)); S.Length=sizeof(S); S.Function=SRB_FUNCTION_IO_CONTROL;
  S.DataBuffer=&PowerBuffer; S.DataTransferLength=sizeof(PowerBuffer);
}
static BOOLEAN SubmitPowerRequest(void) {
  BOOLEAN Result;
  RtlCopyMemory(PowerBuffer.Request,&PowerRequest,sizeof(PowerRequest));
  Result=NativeStartIo(&D,&S);
  RtlCopyMemory(&PowerRequest,PowerBuffer.Request,sizeof(PowerRequest));
  return Result;
}
static void CheckPowerEndpoint(void) {
  MTK_UFS_POWER_REQUEST *R=&PowerRequest;
  ULONG Before;
  ULONGLONG Generation;
  Reset(); Ready();

  InitPowerRequest(MtkUfsMiniPowerQuery,0); Before=Completes;
  CHECK(SubmitPowerRequest() && Completes==Before+1 && CompletedStatus==SRB_STATUS_SUCCESS &&
        CompletedBytes==sizeof(PowerBuffer) && PowerBuffer.Header.ReturnCode==MtkUfsPowerSuccess);
  CHECK(R->State==MtkUfsMiniPowerActive && R->Generation==1 && R->Result==MtkUfsPowerSuccess &&
        R->Capabilities==MTK_UFS_POWER_CAP_PROGRESS && !R->Flags);

  /* The private wire is rejected before state changes for malformed headers,
   * nonzero input-output fields, reserved input bytes, or truncated buffers. */
  Generation=D.MiniPowerGeneration;
  InitPowerRequest(MtkUfsMiniPowerPrepareDevice,Generation); PowerBuffer.Header.HeaderLength--;
  Before=Completes; CHECK(SubmitPowerRequest() && Completes==Before+1 &&
        CompletedStatus==SRB_STATUS_INVALID_REQUEST && D.MiniPowerGeneration==Generation && !D.MiniPowerActive);
  InitPowerRequest(MtkUfsMiniPowerPrepareDevice,Generation); PowerBuffer.Header.Signature[0]^=1;
  CHECK(SubmitPowerRequest() && CompletedStatus==SRB_STATUS_INVALID_REQUEST &&
        D.MiniPowerGeneration==Generation && !D.MiniPowerActive);
  InitPowerRequest(MtkUfsMiniPowerPrepareDevice,Generation); PowerBuffer.Header.ControlCode^=1;
  CHECK(SubmitPowerRequest() && CompletedStatus==SRB_STATUS_INVALID_REQUEST && D.MiniPowerGeneration==Generation);
  InitPowerRequest(MtkUfsMiniPowerPrepareDevice,Generation); PowerRequest.Capabilities=1;
  CHECK(SubmitPowerRequest() && CompletedStatus==SRB_STATUS_INVALID_REQUEST && D.MiniPowerGeneration==Generation);
  InitPowerRequest(MtkUfsMiniPowerPrepareDevice,Generation); PowerRequest.Reserved[2]=1;
  CHECK(SubmitPowerRequest() && CompletedStatus==SRB_STATUS_INVALID_REQUEST && D.MiniPowerGeneration==Generation);
  InitPowerRequest(MtkUfsMiniPowerPrepareDevice,Generation); S.DataTransferLength--;
  CHECK(SubmitPowerRequest() && CompletedStatus==SRB_STATUS_INVALID_REQUEST &&
        !CompletedBytes && D.MiniPowerGeneration==Generation);

  InitPowerRequest(0x7fff,Generation); Before=Completes;
  CHECK(SubmitPowerRequest() && Completes==Before+1 && CompletedStatus==SRB_STATUS_SUCCESS &&
        PowerBuffer.Header.ReturnCode==MtkUfsPowerUnsupported && R->Result==MtkUfsPowerUnsupported &&
        D.MiniPowerGeneration==Generation);
  InitPowerRequest(MtkUfsMiniPowerPrepareDevice,Generation+1);
  CHECK(SubmitPowerRequest() && PowerBuffer.Header.ReturnCode==MtkUfsPowerStaleGeneration &&
        D.MiniPowerGeneration==Generation && !D.MiniPowerActive);
  InitPowerRequest(MtkUfsMiniPowerStopHost,Generation);
  CHECK(SubmitPowerRequest() && PowerBuffer.Header.ReturnCode==MtkUfsPowerWrongState &&
        D.MiniPowerGeneration==Generation && !D.MiniPowerActive);

  InitPowerRequest(MtkUfsMiniPowerPrepareDevice,Generation); Before=Completes;
  CHECK(SubmitPowerRequest() && Completes==Before+1 && CompletedStatus==SRB_STATUS_SUCCESS &&
        PowerBuffer.Header.ReturnCode==MtkUfsPowerInProgress && R->Generation==Generation+1 &&
        R->State==MtkUfsMiniPowerDevicePreparing && D.MiniPowerActive && D.MiniPowerAdmissionClosed);
  Generation=R->Generation;
  InitPowerRequest(MtkUfsMiniPowerPrepareDevice,Generation); Before=D.MiniPowerGeneration;
  CHECK(SubmitPowerRequest() && PowerBuffer.Header.ReturnCode==MtkUfsPowerInProgress &&
        R->Generation==Generation && D.MiniPowerGeneration==Before && D.MiniPowerActive);
  InitPowerRequest(MtkUfsMiniPowerStopHost,Generation);
  CHECK(SubmitPowerRequest() && PowerBuffer.Header.ReturnCode==MtkUfsPowerBusy &&
        D.MiniPowerOperation==UfsPowerOpPrepareDevice && D.MiniPowerGeneration==Generation);
  RunDpcs(); CHECK(D.MiniPowerActive && D.MiniPowerPhase==UfsPowerPhaseReadBkops && D.Transport.Active);
  InitPowerRequest(MtkUfsMiniPowerQuery,0);
  CHECK(SubmitPowerRequest() && R->State==MtkUfsMiniPowerDevicePreparing &&
        R->Result==MtkUfsPowerSuccess && R->Generation==Generation);
  CHECK(Control(ScsiStopAdapter,NULL)==ScsiAdapterControlUnsuccessful && D.MiniPowerActive);

  /* Rollback before PRM PrepareStop keeps HCE and the transport live. It must
   * issue only WLUN ACTIVE, then READ CAPACITY; it must not send a second NOP. */
  Reset(); Ready(); D.MiniPowerState=MtkUfsMiniPowerDevicePrepared;
  D.MiniPowerFlags=MTK_UFS_POWER_DEVICE_DOWN_ACKED; D.MiniPowerAdmissionClosed=TRUE;
  D.MiniPowerOperation=UfsPowerOpNone; D.MiniPowerLastOperation=UfsPowerOpPrepareDevice;
  D.MiniPowerResult=MtkUfsPowerSuccess;
  Generation=D.MiniPowerGeneration;
  InitPowerRequest(MtkUfsMiniPowerRestartHost,Generation);
  CHECK(SubmitPowerRequest() && R->Result==MtkUfsPowerInProgress &&
        R->State==MtkUfsMiniPowerHostRestarting && R->Flags==MTK_UFS_POWER_DEVICE_DOWN_ACKED &&
        D.MiniPowerPhase==UfsPowerPhaseRestartLiveActive && D.Stage==UfsReady && D.Transport.Attached);
  RunDpcs();
  CHECK(D.MiniPowerPhase==UfsPowerPhaseRestartActive && D.Transport.Active &&
        Dma[MTK_UFS_COMMAND_OFFSET+16]==0x1b && Dma[MTK_UFS_COMMAND_OFFSET+20]==0x10 &&
        D.Stage==UfsReady && D.MiniPowerAdmissionClosed);
  Finish(FALSE); CHECK(Interrupt());
  CHECK(D.MiniPowerPhase==UfsPowerPhaseRestartCapacity && D.Transport.Active &&
        Dma[MTK_UFS_COMMAND_OFFSET+16]==0x9e && Dma[MTK_UFS_COMMAND_OFFSET+2]==MTK_UFS_USER_LUN &&
        D.Stage==UfsReady && D.MiniPowerAdmissionClosed);
  const ULONGLONG ResumeDeadline=D.MiniPowerStarted;
  CheckCondition(6,0);
  CHECK(Interrupt() && D.MiniPowerPhase==UfsPowerPhaseRestartCapacity &&
        D.Transport.Active && D.CapacityAttempts==2 && D.MiniPowerStarted==ResumeDeadline);
  CheckCondition(2,4);
  CHECK(Interrupt() && D.MiniPowerPhase==UfsPowerPhaseRestartCapacity &&
        D.Transport.Active && D.CapacityAttempts==3 && D.MiniPowerStarted==ResumeDeadline);
  Capacity(); Finish(FALSE); CHECK(Interrupt());
  CHECK(!D.MiniPowerActive && D.MiniPowerState==MtkUfsMiniPowerActive && !D.MiniPowerFlags &&
        D.MiniPowerResult==MtkUfsPowerSuccess && D.Stage==UfsReady && D.Transport.Attached && !D.Transport.Active);
  InitPowerRequest(MtkUfsMiniPowerQuery,0);
  CHECK(SubmitPowerRequest() && R->State==MtkUfsMiniPowerActive && !R->Flags &&
        R->Generation==Generation+1 && R->Result==MtkUfsPowerSuccess);

  /* After PRM restored a stopped host, the endpoint must relink through NOP,
   * then device ACTIVE and READ CAPACITY. This path is distinct from the
   * live-host rollback above and must not use the live-resume shortcut. */
  Reset(); Ready();
  D.MiniPowerState=MtkUfsMiniPowerDevicePrepared;
  D.MiniPowerFlags=MTK_UFS_POWER_DEVICE_DOWN_ACKED; D.MiniPowerAdmissionClosed=TRUE;
  InitPowerRequest(MtkUfsMiniPowerStopHost,D.MiniPowerGeneration);
  CHECK(SubmitPowerRequest() && D.MiniPowerActive);
  RunDpcs();
  for(ULONG Retry=0;Retry<4 && D.MiniPowerActive;Retry++) UfsTimer(&D);
  CHECK(!D.MiniPowerActive && D.MiniPowerState==MtkUfsMiniPowerHostStopped &&
        D.MiniPowerResult==MtkUfsPowerSuccess && D.Transport.Faulted &&
        !D.Transport.Attached && !D.Transport.Active && !D.Transport.StopInProgress);
  /* Model PRM's post-restore contract: HCE/link are live, while the miniport
   * has no UTRL/UTMRL run state, interrupt mask, doorbells, or stale bases. */
  Reg[0x34/4]=1; Reg[0x30/4]=0xf; Reg[0x24/4]=0;
  Reg[0x58/4]=Reg[0x78/4]=Reg[0x60/4]=Reg[0x80/4]=0;
  Reg[0x50/4]=Reg[0x54/4]=Reg[0x70/4]=Reg[0x74/4]=0;
  Reg[0x18/4]=0; Reg[0x20/4]=0;
  CHECK(D.Stage==UfsStopped && D.MiniPowerFlags==MTK_UFS_POWER_DEVICE_DOWN_ACKED &&
        D.MiniPowerAdmissionClosed && D.MiniPowerOperation==UfsPowerOpNone &&
        D.MiniPowerLastOperation==UfsPowerOpStopHost &&
        D.MiniPowerOperationGeneration==D.MiniPowerGeneration);
  /* A generic restart must not clear the fault latch, even after PRM restore. */
  { ULONG Writes=WriteCount;
    CHECK(!UfsStartTransport(&D,FALSE) && D.Transport.Faulted &&
          !D.Transport.Attached && WriteCount==Writes);
  }
  Generation=D.MiniPowerGeneration;
  InitPowerRequest(MtkUfsMiniPowerRestartHost,Generation);
  CHECK(SubmitPowerRequest() && R->Result==MtkUfsPowerInProgress &&
        D.MiniPowerPhase==UfsPowerPhaseRestartNop && D.Stage==UfsStopped &&
        D.MiniPowerAdmissionClosed && !D.Transport.Attached);
  /* Reject a foreign post-PRM layout before replacing the stopped transport
   * or touching descriptors. A refused preflight leaves the fault latch set. */
  { ULONG Writes=WriteCount;
    DpcDepth++;
    D.DmaQuarantined=TRUE;
    CHECK(!UfsStartTransport(&D,TRUE) && D.Transport.Faulted && WriteCount==Writes);
    D.DmaQuarantined=FALSE;
    Dma[0]=0xa5; Dma[MTK_UFS_DMA_BYTES-1]=0x5a;
    Reg[0x50/4]=0x50001000;
    CHECK(!UfsStartTransport(&D,TRUE) && D.Transport.Faulted &&
          !D.Transport.Attached && WriteCount==Writes &&
          Dma[0]==0xa5 && Dma[MTK_UFS_DMA_BYTES-1]==0x5a);
    Reg[0x50/4]=0; Reg[0x24/4]=MTK_UFS_INTERRUPTS;
    CHECK(!UfsStartTransport(&D,TRUE) && D.Transport.Faulted &&
          !D.Transport.Attached && WriteCount==Writes &&
          Dma[0]==0xa5 && Dma[MTK_UFS_DMA_BYTES-1]==0x5a);
    Reg[0x24/4]=0;
    DpcDepth--;
  }
  RunDpcs();
  CHECK(D.MiniPowerPhase==UfsPowerPhaseRestartNop && D.Stage==UfsNop && D.Transport.Attached &&
        D.Transport.Active && Dma[MTK_UFS_COMMAND_OFFSET]==0 &&
        Dma[MTK_UFS_COMMAND_OFFSET+2]==0);
  Finish(TRUE); CHECK(Interrupt());
  CHECK(D.MiniPowerPhase==UfsPowerPhaseRestartActive && D.Transport.Active &&
        Dma[MTK_UFS_COMMAND_OFFSET+16]==0x1b && Dma[MTK_UFS_COMMAND_OFFSET+20]==0x10);
  Finish(FALSE); CHECK(Interrupt());
  CHECK(D.MiniPowerPhase==UfsPowerPhaseRestartCapacity && D.Transport.Active &&
        Dma[MTK_UFS_COMMAND_OFFSET+16]==0x9e && Dma[MTK_UFS_COMMAND_OFFSET+2]==MTK_UFS_USER_LUN);
  Capacity(); Finish(FALSE); CHECK(Interrupt());
  CHECK(!D.MiniPowerActive && D.MiniPowerState==MtkUfsMiniPowerActive &&
        D.MiniPowerResult==MtkUfsPowerSuccess && !D.MiniPowerFlags &&
        D.Stage==UfsReady && D.Transport.Attached && !D.Transport.Active);

  /* Generation exhaustion never wraps to a token that could be replayed. */
  Reset(); Ready(); D.MiniPowerGeneration=MAXULONGLONG;
  InitPowerRequest(MtkUfsMiniPowerPrepareDevice,MAXULONGLONG);
  CHECK(SubmitPowerRequest() && PowerBuffer.Header.ReturnCode==MtkUfsPowerBusy &&
        D.MiniPowerGeneration==MAXULONGLONG && !D.MiniPowerActive);
}
static void CheckPowerPrepareFlush(void) {
  ULONG Bkops;
  for(Bkops=0;Bkops<=1;Bkops++) {
    Reset(); Ready();
    InitPowerRequest(MtkUfsMiniPowerPrepareDevice,D.MiniPowerGeneration);
    CHECK(SubmitPowerRequest() && D.MiniPowerActive);
    RunDpcs();
    CHECK(D.MiniPowerPhase==UfsPowerPhaseReadBkops && D.Transport.Active &&
          Dma[MTK_UFS_COMMAND_OFFSET]==0x16 && Dma[MTK_UFS_COMMAND_OFFSET+12]==5);
    FinishQuery(5,(UCHAR)Bkops); CHECK(Interrupt());
    if(Bkops) {
      CHECK(D.MiniPowerPhase==UfsPowerPhaseDisableBkops && D.Transport.Active &&
            Dma[MTK_UFS_COMMAND_OFFSET]==0x16 && Dma[MTK_UFS_COMMAND_OFFSET+12]==7);
      FinishQuery(7,0); CHECK(Interrupt());
      CHECK(D.MiniPowerPhase==UfsPowerPhaseVerifyBkops && D.Transport.Active &&
            Dma[MTK_UFS_COMMAND_OFFSET+12]==5);
      FinishQuery(5,0); CHECK(Interrupt());
    }
    CHECK(D.MiniPowerPhase==UfsPowerPhaseFlush && D.Transport.Active &&
          Dma[MTK_UFS_COMMAND_OFFSET+16]==0x35 && !Dma[MTK_UFS_COMMAND_OFFSET+1]);
    Finish(FALSE); CHECK(Interrupt());
    CHECK(D.MiniPowerPhase==UfsPowerPhasePowerDown && D.Transport.Active &&
          Dma[MTK_UFS_COMMAND_OFFSET+2]==MTK_UFS_DEVICE_WLUN &&
          Dma[MTK_UFS_COMMAND_OFFSET+16]==0x1b && Dma[MTK_UFS_COMMAND_OFFSET+20]==0x30);
    Finish(FALSE); CHECK(Interrupt());
    CHECK(!D.MiniPowerActive && D.MiniPowerState==MtkUfsMiniPowerDevicePrepared &&
          D.MiniPowerResult==MtkUfsPowerSuccess && D.Stage==UfsReady && D.Transport.Attached);
  }
}
static BOOLEAN DmaHasValue(UCHAR Value) {
  ULONG I;
  for(I=0;I<MTK_UFS_DMA_BYTES;I++) if(Dma[I]!=Value) return FALSE;
  return TRUE;
}
static void SaveDmaPrefix(void) {
  ULONG I;
  for(I=0;I<sizeof(DmaPrefix);I++) DmaPrefix[I]=Dma[I];
}
static BOOLEAN DmaPrefixUnchanged(void) {
  ULONG I;
  for(I=0;I<sizeof(DmaPrefix);I++) if(DmaPrefix[I]!=Dma[I]) return FALSE;
  return TRUE;
}
/* GptView.h: Android GPT entries are read back hidden; a layout write
 * (header and entries together) reaches the device unmasked while the
 * caller's buffer keeps the view; writes losing or overwriting the firmware
 * entry "boot" are refused as write protected; other writes pass as they are. */
static void GptRequest(UCHAR Lba,BOOLEAN Write) {
  ReadRequest(); S.Cdb[5]=Lba;
  if(Write) { S.Cdb[0]=0x2a; S.SrbFlags=SRB_FLAGS_DATA_OUT; }
}
static void GptLayoutWrite(void) {   /* header at LBA 1, entries at 2..5 */
  GptRequest(1,TRUE); S.Cdb[8]=5; S.DataTransferLength=5*4096;
  RtlCopyMemory(Data,GptHeader,4096); RtlCopyMemory(Data+4096,GptShown,4096);
  RtlCopyMemory(Data+8192,GptArray+4096,sizeof(GptArray)-4096);
}
static BOOLEAN GptRefused(ULONG Refused) {
  return UfsStartIo(&D,&S) && !D.Pending && CompletedStatus==(SRB_STATUS_ERROR|SRB_STATUS_AUTOSENSE_VALID) &&
         Sense[2]==7 && Sense[12]==0x27 && D.Gpt.Refused==Refused && D.GptRefusedNoted;
}
static ULONG DmaLe32(ULONG Offset) {
  return (ULONG)Dma[Offset]|((ULONG)Dma[Offset+1]<<8)|((ULONG)Dma[Offset+2]<<16)|((ULONG)Dma[Offset+3]<<24);
}
static void BlockRequest(UCHAR Opcode,UCHAR Lba,UCHAR Blocks) {
  ReadRequest(); S.Cdb[0]=Opcode; S.Cdb[5]=Lba; S.Cdb[8]=Blocks; S.DataTransferLength=Blocks*4096U;
  if(Opcode==0x2a) S.SrbFlags=SRB_FLAGS_DATA_OUT;
}
/* UNMAP as classpnp sends it: the parameter list is data-out. */
static void UnmapRequest(ULONG First,ULONG FirstBlocks,ULONG Next,ULONG NextBlocks) {
  ReadRequest(); S.SrbFlags=SRB_FLAGS_DATA_OUT; S.DataTransferLength=40;
  RtlZeroMemory(S.Cdb,16); S.Cdb[0]=0x42; S.Cdb[8]=40;
  RtlZeroMemory(Data,40); Data[1]=38; Data[3]=32;
  Data[14]=(UCHAR)(First>>8); Data[15]=(UCHAR)First; Data[19]=(UCHAR)FirstBlocks;
  Data[30]=(UCHAR)(Next>>8); Data[31]=(UCHAR)Next; Data[35]=(UCHAR)NextBlocks;
}
/* Block READ/WRITE straight to the caller's pages through Storport's
 * scatter/gather list; GPT blocks and lists the PRDT cannot take keep the
 * data area; the MtkIo record counts both, and the link read at Ready. */
static void CheckDirectIo(void) {
  static const ULONGLONG Address[3]={0x90000000ULL,0x90003000ULL,0x90007800ULL};
  static const ULONG Length[3]={4096,2048,2048};
  ULONG I;
  Reset(); Ready();
  CHECK(D.Io.LinkRead==0x1ff && D.Io.Link[0]==0x11 && D.Io.Link[1]==3 && D.Io.Link[2]==3 &&
        D.Io.Link[3]==2 && D.Io.Link[4]==2 && D.Io.Link[8]==3 && D.IoDirty && !(Reg[0x20/4]&(1U<<10)));
  CHECK(Config.AlignmentMask==3 && D.Transport.DmaLimit==0x1000000000ULL);
  /* No list: the data area, as before. */
  BlockRequest(0x28,100,2);
  CHECK(UfsStartIo(&D,&S) && !D.PendingDirect && SgCalls==1);
  RtlFillMemory(Dma+MTK_UFS_DATA_OFFSET,8192,0x3c); Finish(FALSE); CHECK(Interrupt() && CompletedStatus==SRB_STATUS_SUCCESS && Data[0]==0x3c && Data[8191]==0x3c);
  CHECK(D.Io.CopyReads==1 && !D.Io.DirectReads && D.Io.ByInterrupt==1);
  /* With a list: the PRDT holds the caller's pages, nothing is copied. */
  RtlFillMemory(Data,sizeof(Data),0x7a);
  BlockRequest(0x28,100,2); SgSet(3,Address,Length);
  CHECK(UfsStartIo(&D,&S) && D.Pending==&S && D.PendingDirect && D.PendingSegmentCount==3);
  CHECK(Dma[MTK_UFS_COMMAND_OFFSET+16]==0x28 && DmaLe32(0)==0x15000000 && DmaLe32(28)==((24U<<16)|3U));
  for(I=0;I<3;I++)
    CHECK(DmaLe32(MTK_UFS_PRD_OFFSET+16*I)==(ULONG)Address[I] && !DmaLe32(MTK_UFS_PRD_OFFSET+16*I+4) &&
          DmaLe32(MTK_UFS_PRD_OFFSET+16*I+12)==Length[I]-1);
  Finish(FALSE); CHECK(Interrupt() && CompletedStatus==SRB_STATUS_SUCCESS && CompletedBytes==8192);
  for(I=0;I<8192;I++) if(Data[I]!=0x7a) break;
  CHECK(I==8192 && D.Io.DirectReads==1 && D.Io.ReadBytes==16384 && D.Io.ByInterrupt==2 && !D.PendingDirect);
  /* Found only by the backup timer. */
  BlockRequest(0x28,100,2);
  CHECK(UfsStartIo(&D,&S) && D.PendingDirect && D.TimerArmed);
  Finish(FALSE); UfsTimer(&D);
  CHECK(CompletedStatus==SRB_STATUS_SUCCESS && D.Io.DirectReads==2 && D.Io.ByTimer==1 && !D.Pending);
  /* GPT blocks keep the data area, list or not. */
  ReadRequest(); CHECK(UfsStartIo(&D,&S) && !D.PendingDirect);
  Finish(FALSE); CHECK(Interrupt() && CompletedStatus==SRB_STATUS_SUCCESS && D.Io.CopyReads==2);
  /* Lists the PRDT cannot describe: misaligned, odd length, short, past the DMA limit. */
  for(I=0;I<4;I++) {
    ULONGLONG A[2]={0x90000000ULL,0x90002000ULL}; ULONG L[2]={4096,4096};
    if(I==0) A[0]+=2;
    if(I==1) { L[0]=4094; L[1]=4098; }
    if(I==2) L[1]=2048;
    if(I==3) A[1]=0xFFFFFF800ULL;
    BlockRequest(0x28,100,2); SgSet(2,A,L);
    CHECK(UfsStartIo(&D,&S) && !D.PendingDirect);
    Finish(FALSE); CHECK(Interrupt() && CompletedStatus==SRB_STATUS_SUCCESS);
  }
  CHECK(D.Io.CopyReads==6 && D.Io.DirectReads==2 && !D.Io.Errors);
  /* Write: data-out with the caller's pages, the data area untouched. */
  BlockRequest(0x2a,100,2); SgSet(3,Address,Length); RtlFillMemory(Dma+MTK_UFS_DATA_OFFSET,8192,0x3c);
  CHECK(UfsStartIo(&D,&S) && D.PendingDirect && D.PendingWrite && DmaLe32(0)==0x13000000 &&
        Dma[MTK_UFS_COMMAND_OFFSET+1]==0x20);
  for(I=0;I<8192;I++) if(Dma[MTK_UFS_DATA_OFFSET+I]!=0x3c) break;
  CHECK(I==8192);
  Finish(FALSE); CHECK(Interrupt() && CompletedStatus==SRB_STATUS_SUCCESS && D.Io.DirectWrites==1 && D.Io.WriteBytes==8192);
  /* A device error on a direct read counts as an error, nothing copied. */
  RtlFillMemory(Data,sizeof(Data),0x7a);
  BlockRequest(0x28,100,2); SgSet(3,Address,Length);
  CHECK(UfsStartIo(&D,&S) && D.PendingDirect);
  Finish(FALSE); Dma[MTK_UFS_RESPONSE_OFFSET+7]=2;
  CHECK(Interrupt() && CompletedStatus==SRB_STATUS_ERROR && D.Io.Errors==1 && Data[0]==0x7a);
  /* One worker run writes MtkIo with all of it. */
  CHECK(SavedWork==UfsRecordWork); RunWork();
  CHECK(IoWrites==1 && LastIo.Version==1 && LastIo.Writes==1 && LastIo.LinkRead==0x1ff &&
        LastIo.Link[0]==0x11 && LastIo.DirectReads==3 && LastIo.DirectWrites==1 && LastIo.CopyReads==6 &&
        LastIo.ByTimer==1 && LastIo.Errors==1 && LastIo.ReadBytes==D.Io.ReadBytes && !D.IoDirty);
  /* Normal reads after the initial snapshot only update the in-memory
   * counters. A failing read gets an early snapshot with all the totals. */
  PerfClock+=3*PerfFrequency;
  BlockRequest(0x28,100,2);
  CHECK(UfsStartIo(&D,&S)); Finish(FALSE);
  CHECK(Interrupt() && CompletedStatus==SRB_STATUS_SUCCESS && !SavedWork && !D.IoDirty);
  // Crossing minutes or hours of successful I/O must not enqueue a writer.
  for(I=0;I<4;I++) {
    PerfClock+=(I?3600:60)*PerfFrequency;
    BlockRequest((I&1)?0x2a:0x28,100,2);
    CHECK(UfsStartIo(&D,&S)); Finish(FALSE);
    CHECK(Interrupt() && CompletedStatus==SRB_STATUS_SUCCESS && !SavedWork && !D.IoDirty);
  }
  CHECK(IoWrites==1 && D.Io.ReadBytes>LastIo.ReadBytes && D.Io.WriteBytes>LastIo.WriteBytes);
  BlockRequest(0x28,100,2);
  CHECK(UfsStartIo(&D,&S)); Finish(FALSE);
  Dma[MTK_UFS_RESPONSE_OFFSET+7]=2;
  CHECK(Interrupt() && CompletedStatus==SRB_STATUS_ERROR && SavedWork==UfsRecordWork);
  RunWork();
  CHECK(IoWrites==2 && LastIo.Errors==2 && LastIo.ReadBytes==D.Io.ReadBytes);
  // Exercise the publication threshold without delaying the request timer.
  for(I=0;I<2;I++) {
    PerfClock+=PerfFrequency;
    BlockRequest(0x28,100,2);
    CHECK(UfsStartIo(&D,&S));
    D.IoStart=PerfClock-PerfFrequency;
    Finish(FALSE);
    CHECK(Interrupt() && CompletedStatus==SRB_STATUS_SUCCESS);
    if(!I) CHECK(!SavedWork && !D.IoDirty);
    else CHECK(SavedWork==UfsRecordWork);
  }
  RunWork();
  CHECK(IoWrites==3 && LastIo.MaxUs>=UFS_IO_SLOW_US && LastIo.Errors==2);
  // A broken performance clock must not turn repeated failures into writes.
  D.PerformanceFrequency=0;
  for(I=0;I<2;I++) {
    STOR_LOCK_HANDLE Lock;
    UfsLockInterrupt(&D,&Lock);
    UfsIoDoneLocked(&D,SRB_STATUS_ERROR,0);
    UfsUnlockInterrupt(&D,&Lock);
    UfsRecordFlush(&D);
    if(!I) CHECK(SavedWork==UfsRecordWork);
    else CHECK(!SavedWork && !D.IoDirty);
    RunWork();
  }
  CHECK(IoWrites==4 && D.Io.Errors==4);
  /* A link that does not answer leaves the attributes unread, not the disk. */
  Reset(); UicSilent=TRUE; Ready();
  CHECK(!D.Io.LinkRead && D.Io.Link[0]==MAXULONG && D.Stage==UfsReady);
}
static void CheckAndroidProtection(void) {
  ULONG Kind,Before;
  /* A valid Android GPT is writable for the explicit internal conversion;
   * firmware data ranges remain protected even while super/userdata exist. */
  for(Kind=LayoutAndroid;Kind<=LayoutUbuntu;Kind++) {
    Reset(); TestLayout=Kind; Ready();
    CHECK(D.Gpt.Writable);
    GptRequest(200,TRUE); CHECK(GptRefused(1) && !D.Transport.Active);
  }
  /* An incomplete or invalid GPT remains wholly read-only. */
  for(Kind=LayoutBadCrc;Kind<=LayoutCheckCondition;Kind++) {
    Reset(); TestLayout=Kind; Ready();
    CHECK(!D.Gpt.Writable);
    Before=WriteCount;
    GptRequest(1,TRUE); CHECK(GptRefused(1));
    GptRequest(100,TRUE); CHECK(GptRefused(2));
    UnmapRequest(128,16,1000,4); CHECK(GptRefused(3));
    CHECK(WriteCount==Before && !D.Transport.Active);
    GptRequest(100,FALSE); CHECK(UfsStartIo(&D,&S) && D.Pending==&S);
    Finish(FALSE); CHECK(Interrupt() && CompletedStatus==SRB_STATUS_SUCCESS);
    for(ULONG Form=0;Form<2;Form++) {
      ReadRequest(); RtlZeroMemory(S.Cdb,16); S.CdbLength=Form?10:6;
      S.Cdb[0]=Form?0x5a:0x1a; S.Cdb[Form?8:4]=8; S.DataTransferLength=8;
      CHECK(UfsStartIo(&D,&S) && D.Pending==&S);
      RtlZeroMemory(Dma+MTK_UFS_DATA_OFFSET,12); Dma[MTK_UFS_DATA_OFFSET+1]=Form?6:10;
      Finish(FALSE);
      CHECK(Interrupt() && CompletedStatus==SRB_STATUS_SUCCESS && Data[Form?3:2]==0x80);
    }
    ReadRequest(); S.SrbFlags=0; S.DataTransferLength=0; S.Function=SRB_FUNCTION_FLUSH;
    CHECK(UfsStartIo(&D,&S) && D.Pending==&S);
    Finish(FALSE); CHECK(Interrupt() && CompletedStatus==SRB_STATUS_SUCCESS);
  }
}
static void CheckGptView(void) {
  ULONG I; ULONGLONG A;
  Reset(); TestLayout=LayoutFullWindows; Ready();
  CHECK(D.Gpt.BlockBytes==4096 && D.Gpt.PrimaryKnown && D.Gpt.Writable && D.Gpt.KeptCount==2);
  /* The firmware ranges are protected before the first partmgr read. */
  GptRequest(250,TRUE); CHECK(GptRefused(1));
  D.Gpt.Refused=0;
  GptRequest(1,FALSE); CHECK(UfsStartIo(&D,&S) && D.Pending==&S);
  RtlCopyMemory(Dma+MTK_UFS_DATA_OFFSET,GptHeader,4096); Finish(FALSE);
  CHECK(Interrupt() && CompletedStatus==SRB_STATUS_SUCCESS && D.Gpt.PrimaryKnown && D.Gpt.Array[0].Known);
  for(I=0;I<4096;I++) CHECK(Data[I]==GptHeader[I]);
  GptRequest(2,FALSE); CHECK(UfsStartIo(&D,&S) && D.Pending==&S);
  RtlCopyMemory(Dma+MTK_UFS_DATA_OFFSET,GptArray,4096); Finish(FALSE);
  CHECK(Interrupt() && CompletedStatus==SRB_STATUS_SUCCESS && CompletedBytes==4096 && D.Gpt.Shown==2 && D.GptShownNoted);
  for(I=0,A=0;I<8;I++) A|=(ULONGLONG)Data[48+I]<<(8*I);
  CHECK(A==MtkGptViewMask[6]);
  for(I=0,A=0;I<8;I++) A|=(ULONGLONG)Data[256+48+I]<<(8*I);
  CHECK(A==MtkGptViewMask[6]);
  for(I=0;I<4096;I++) CHECK((I>=48 && I<56) || (I>=256+48 && I<256+56) || Data[I]==GptArray[I]);
  RtlCopyMemory(GptShown,Data,4096);
  CHECK(D.Gpt.KeptCount==2);
  /* The layout written back stores the original entries; the caller's data stays. */
  GptLayoutWrite(); CHECK(UfsStartIo(&D,&S) && D.Pending==&S && D.PendingWrite);
  for(I=0;I<4096;I++) CHECK(Dma[MTK_UFS_DATA_OFFSET+I]==GptHeader[I]);
  for(I=0;I<sizeof(GptArray);I++) CHECK(Dma[MTK_UFS_DATA_OFFSET+4096+I]==GptArray[I]);
  for(I=0,A=0;I<8;I++) A|=(ULONGLONG)Data[4096+48+I]<<(8*I);
  CHECK(A==MtkGptViewMask[6] && D.Gpt.Restored==2 && D.GptRestoredNoted);
  Finish(FALSE); CHECK(Interrupt() && CompletedStatus==SRB_STATUS_SUCCESS && CompletedBytes==5*4096 && !D.Pending);
  /* Refused: the entries alone, the layout without "boot", data into "boot". */
  GptRequest(2,TRUE); RtlCopyMemory(Data,GptShown,4096); CHECK(GptRefused(1));
  GptLayoutWrite(); RtlZeroMemory(Data+4096,128);
  GptPut32(Data+88,MtkGptCrc32(Data+4096,sizeof(GptArray))); GptPut32(Data+16,0); GptPut32(Data+16,MtkGptCrc32(Data,92));
  CHECK(GptRefused(2));
  GptRequest(250,TRUE); CHECK(GptRefused(3));
  GptRequest(100,TRUE); CHECK(UfsStartIo(&D,&S) && D.Pending==&S && D.PendingWrite);
  for(I=0;I<4096;I++) CHECK(Dma[MTK_UFS_DATA_OFFSET+I]==Data[I]);
  Finish(FALSE); CHECK(Interrupt() && CompletedStatus==SRB_STATUS_SUCCESS && D.Gpt.Restored==2 && D.Gpt.Refused==3);
  /* UNMAP: free blocks go to the device unchanged, any descriptor touching
   * "boot" or a GPT area refuses the command. */
  UnmapRequest(100,50,300,8); CHECK(UfsStartIo(&D,&S) && D.Pending==&S && D.PendingWrite);
  CHECK(Dma[MTK_UFS_COMMAND_OFFSET+16]==0x42 && Dma[MTK_UFS_COMMAND_OFFSET+24]==40);
  for(I=0;I<40;I++) CHECK(Dma[MTK_UFS_DATA_OFFSET+I]==Data[I]);
  Finish(FALSE); CHECK(Interrupt() && CompletedStatus==SRB_STATUS_SUCCESS && CompletedBytes==40 && D.Gpt.Refused==3);
  UnmapRequest(100,50,299,1); CHECK(GptRefused(4));
  UnmapRequest(5,1,300,8); CHECK(GptRefused(5));
  /* A read past the GPT areas is never changed. */
  GptRequest(100,FALSE); CHECK(UfsStartIo(&D,&S));
  RtlCopyMemory(Dma+MTK_UFS_DATA_OFFSET,GptArray,4096); Finish(FALSE);
  CHECK(Interrupt() && D.Gpt.Shown==2);
  for(I=0;I<4096;I++) CHECK(Data[I]==GptArray[I]);
}
/* The device behind the dump copy: NOP IN for a NOP OUT, otherwise a good
 * response with READ CAPACITY, INQUIRY and read data; or a CHECK CONDITION
 * while DumpCheckCount lasts. Records the opcode (0xff for NOP), LUN and
 * the power byte of each command. */
static BOOLEAN DumpBadCapacity;
static void DumpRespond(void) {
  UCHAR *C=Dma+MTK_UFS_COMMAND_OFFSET,*P=Dma+MTK_UFS_DATA_OFFSET;
  UCHAR Op=C[0]?C[16]:0xff;
  ULONG I,N=((ULONG)C[12]<<24)|((ULONG)C[13]<<16)|((ULONG)C[14]<<8)|C[15];
  if(DumpOpCount<ARRAYSIZE(DumpOps)) {
    DumpOps[DumpOpCount]=Op; DumpLuns[DumpOpCount]=C[2]; DumpPower[DumpOpCount]=C[20]; DumpLengths[DumpOpCount]=N;
  }
  DumpOpCount++;
  if(!C[0]) { Finish(TRUE); return; }
  if(DumpCheckCount) { DumpCheckCount--; CheckCondition(DumpCheckKey,DumpCheckAsc); return; }
  switch(Op) {
  case 0x9e: Capacity(); if(DumpBadCapacity) P[7]^=1; break;
  case 0x25: {
    ULONG Last=(ULONG)(MTK_UFS_USER_BYTES/MTK_UFS_BLOCK_BYTES-1);
    P[0]=(UCHAR)(Last>>24); P[1]=(UCHAR)(Last>>16); P[2]=(UCHAR)(Last>>8); P[3]=(UCHAR)Last;
    P[4]=0; P[5]=0; P[6]=0x10; P[7]=0; break;
  }
  case 0x12: RtlZeroMemory(P,36); P[2]=6; P[4]=31; P[8]='M'; break;
  case 0x28: case 0x88: for(I=0;I<N;I++) P[I]=(UCHAR)(I*7+1); break;
  case 0x2a: case 0x8a: DumpWriteSum=0; for(I=0;I<N;I++) DumpWriteSum+=P[I]; DumpWriteBytes=N; break;
  }
  Finish(FALSE);
}
static UFS_DEVICE Live;
/* The live extension as UfsFind left it, Ready with its lists running at
 * its own buffer and interrupts on; the link up. */
static void DumpSetup(void) {
  Reset(); RtlZeroMemory(&Live,FIELD_OFFSET(UFS_DEVICE,GptWrite));
  Live.DumpSignature=UFS_DUMP_SIGNATURE; Live.DumpBytes=sizeof(Live); Live.DumpSelf=&Live;
  Live.Registers=(PUCHAR)Reg; Live.Stage=UfsReady; Live.Transport.Attached=1;
  Live.MiniPowerState=MtkUfsMiniPowerActive; MtkGptViewInit(&Live.Gpt,MTK_UFS_BLOCK_BYTES);
  Live.Gpt.PrimaryKnown=1; Live.Gpt.Writable=1; Live.Gpt.FirstUsable=6;
  Live.Gpt.Alternate=MTK_UFS_USER_BYTES/MTK_UFS_BLOCK_BYTES-1;
  Live.Gpt.LastUsable=Live.Gpt.Alternate-5;
  Reg[0x50/4]=0x90000000; Reg[0x70/4]=0x90000400; Reg[0x60/4]=1; Reg[0x24/4]=MTK_UFS_INTERRUPTS;
  Reg[0x22c8/4]=0x20000000;
  DumpDevice=TRUE; DumpBadCapacity=FALSE;
}
/* What dumpstorport PrepareAdapter hands HwFindAdapter: the live
 * configuration with its dump mode, MiniportDumpData and DumpRegion. */
static void DumpConfig(UCHAR Mode) {
  Config.DumpMode=Mode; Config.MiniportDumpData=&Live;
  Config.DumpRegion.VirtualBase=Dma; Config.DumpRegion.PhysicalBase.QuadPart=0x80000000;
  Config.DumpRegion.Length=MTK_UFS_DMA_BYTES+1023;
}
static ULONG DumpFindNow(void) {
  BOOLEAN Again=TRUE; ULONG R=UfsFind(&D,NULL,NULL,"dump=1;",&Config,&Again); CHECK(!Again); return R;
}
static void DumpReady(void) {
  DumpSetup(); DumpConfig(DUMP_MODE_CRASH); CHECK(DumpFindNow()==SP_RETURN_FOUND && UfsInitialize(&D));
}
/* A request as dumpstorport builds it: no sense buffer, flags 0x2c and the
 * direction, ten seconds. */
static void DumpRequest(UCHAR Op,ULONG Lba,ULONG Blocks) {
  RtlZeroMemory(&S,sizeof(S)); S.Length=sizeof(S); S.Function=SRB_FUNCTION_EXECUTE_SCSI;
  S.CdbLength=10; S.Cdb[0]=Op; S.Cdb[2]=(UCHAR)(Lba>>24); S.Cdb[3]=(UCHAR)(Lba>>16);
  S.Cdb[4]=(UCHAR)(Lba>>8); S.Cdb[5]=(UCHAR)Lba; S.Cdb[7]=(UCHAR)(Blocks>>8); S.Cdb[8]=(UCHAR)Blocks;
  S.DataBuffer=Data; S.DataTransferLength=Blocks*MTK_UFS_BLOCK_BYTES; S.TimeOutValue=10;
  S.SrbFlags=0x2c|(Op==0x2a?SRB_FLAGS_DATA_OUT:Blocks?SRB_FLAGS_DATA_IN:0);
}
static void DumpCdb6(UCHAR Op,UCHAR B1,UCHAR B4,ULONG Bytes) {
  DumpRequest(Op,0,0); S.CdbLength=6; RtlZeroMemory(S.Cdb,16); S.Cdb[0]=Op; S.Cdb[1]=B1; S.Cdb[4]=B4;
  S.DataTransferLength=Bytes; S.SrbFlags=0x2c|(Bytes?SRB_FLAGS_DATA_IN:0);
}
static BOOLEAN DumpStart(void) { return NativeStartIo(&D,&S) && !LockDepth && !DpcDepth; }
/* dumpstorport InitializeScsiSrb sets Length 0x58. */
C_ASSERT(sizeof(SCSI_REQUEST_BLOCK)==0x58);
static void CheckDump(void) {
  ULONG I,Before,Writes,Reads;
  const ULONG Max=(ULONG)(MTK_UFS_USER_BYTES/MTK_UFS_BLOCK_BYTES);
  /* dumpstorport loads the copy with no driver object; its extension
   * (from a 64 KiB block) leaves out the GPT write copy. */
  Reset(); CHECK(DriverEntry(NULL,(PUNICODE_STRING)&S)==0 && Registered.DeviceExtensionSize==UFS_DUMP_EXTENSION_BYTES);
  CHECK(Registered.HwInitializationDataSize==0xd0 && !Registered.HwBuildIo &&
        !(Registered.FeatureSupport&STOR_FEATURE_VIRTUAL_MINIPORT) &&
        Registered.HwFindAdapter && Registered.HwInitialize && Registered.HwResetBus &&
        UFS_DUMP_EXTENSION_BYTES<=0x8000 && Registered.MapBuffers==STOR_MAP_ALL_BUFFERS_INCLUDING_READ_WRITE);
  CHECK(DriverEntry((PDRIVER_OBJECT)&D,(PUNICODE_STRING)&S)==0 && Registered.DeviceExtensionSize==sizeof(UFS_DEVICE));
  /* The live adapter names itself and asks storport for the dump DMA area. */
  Reset(); Ready();
  CHECK(Config.MiniportDumpData==&D && Config.RequestedDumpBufferSize==MTK_UFS_DMA_BYTES+1023 &&
        D.DumpSignature==UFS_DUMP_SIGNATURE && D.DumpSelf==&D && D.DumpBytes==sizeof(D) && !D.DumpMode &&
        UfsDumpLiveUsable(&D));
  /* An idle Stop keeps HCE and the link: still usable; HCE stopped is not. */
  CHECK(Control(ScsiStopAdapter,NULL)==ScsiAdapterControlSuccess && UfsDumpLiveUsable(&D));
  Reset(); Ready(); ReadRequest(); CHECK(UfsStartIo(&D,&S)); CHECK(!UfsReset(&D,0)); RunDpcs();
  CHECK(!UfsDumpLiveUsable(&D)); UfsTimer(&D); CHECK(D.Stage==UfsStopped && !UfsDumpLiveUsable(&D));
  /* HwFindAdapter of the copy reads no register, allocates nothing and
   * writes no registry: memory marking, resume, a missing or foreign live
   * extension, wrong ranges and a DumpRegion it cannot use are refused. */
  for(I=0;I<17;I++) {
    static const ULONG Expect[17]={SP_RETURN_NOT_FOUND,SP_RETURN_NOT_FOUND,SP_RETURN_NOT_FOUND,SP_RETURN_NOT_FOUND,
      SP_RETURN_NOT_FOUND,SP_RETURN_NOT_FOUND,SP_RETURN_NOT_FOUND,SP_RETURN_NOT_FOUND,SP_RETURN_BAD_CONFIG,
      SP_RETURN_BAD_CONFIG,SP_RETURN_BAD_CONFIG,SP_RETURN_ERROR,SP_RETURN_ERROR,SP_RETURN_ERROR,
      SP_RETURN_ERROR,SP_RETURN_ERROR,SP_RETURN_ERROR};
    DumpSetup(); DumpConfig(DUMP_MODE_CRASH);
    switch(I) {
    case 0: Config.DumpMode=DUMP_MODE_MARK_MEMORY; break;
    case 1: Config.DumpMode=DUMP_MODE_RESUME; break;
    case 2: Config.DumpMode=DUMP_MODE_HIBER; TestDumpHibernation=FALSE; break;
    case 3: Config.DumpMode=0; break;
    case 4: Config.MiniportDumpData=NULL; break;
    case 5: Live.DumpSignature^=1; break;
    case 6: Live.DumpSelf=NULL; break;
    case 7: Live.DumpBytes--; break;
    case 8: Config.Length=UFS_CONFIG_USED_BYTES-1; break;
    case 9: Ranges[0].RangeStart.QuadPart+=0x1000; break;
    case 10: Config.AccessRanges=NULL; break;
    case 11: Config.DumpRegion.VirtualBase=NULL; break;
    case 12: Config.DumpRegion.Length=MTK_UFS_DMA_BYTES-1; break;
    case 13: Config.DumpRegion.PhysicalBase.QuadPart=0x80000200; Config.DumpRegion.Length=MTK_UFS_DMA_BYTES+0x1ff; break;
    case 14: Config.DumpRegion.PhysicalBase.QuadPart=0x1000000000LL-0x10000; break;
    case 15: Config.DumpRegion.VirtualBase=Dma+4; Config.DumpRegion.PhysicalBase.QuadPart=0x80000000-0x200; break;
    default: MapFail=1; break;
    }
    CHECK(DumpFindNow()==Expect[I] && Maps==(I==16?1U:0U) && !ReadCount && !WriteCount && !RegistryAllocs &&
          !DmaCalls && !PhysicalCalls && !PerfCalls);
  }
  DumpSetup(); DumpConfig(DUMP_MODE_CRASH);
  CHECK(DumpFindNow()==SP_RETURN_FOUND && Maps==1 && !ReadCount && !WriteCount && !RegistryAllocs &&
        !DmaCalls && !PhysicalCalls && !PerfCalls);
  CHECK(D.DumpMode==DUMP_MODE_CRASH && D.DumpLive==&Live && D.Registers==(PUCHAR)Reg && D.Dma==Dma &&
        D.Physical==0x80000000 && !D.DumpReady && !D.DumpRecoveries);
  CHECK(Config.MapBuffers==STOR_MAP_ALL_BUFFERS_INCLUDING_READ_WRITE && Config.Master && Config.NeedPhysicalAddresses &&
        Config.MaxNumberOfIO==1 && Config.MaximumTransferLength==MTK_UFS_DATA_BYTES);
  /* An unaligned region is used from its first 1 KiB boundary. */
  DumpSetup(); DumpConfig(DUMP_MODE_HIBER); TestDumpHibernation=TRUE;
  Config.DumpRegion.PhysicalBase.QuadPart=0x80000200; Config.DumpRegion.Length=MTK_UFS_DMA_BYTES+0x200;
  CHECK(DumpFindNow()==SP_RETURN_FOUND && D.DumpMode==DUMP_MODE_HIBER && D.Dma==Dma+0x200 && D.Physical==0x80000400);
  /* The live state shows the host powered off or unowned: HwInitialize and
   * every request fail without a register access. */
  for(I=0;I<10;I++) {
    DumpSetup(); DumpConfig(DUMP_MODE_CRASH); CHECK(DumpFindNow()==SP_RETURN_FOUND);
    switch(I) {
    case 0: Live.MiniPowerState=MtkUfsMiniPowerHostStopped; break;   /* PRM may have released it */
    case 1: Live.MiniPowerState=MtkUfsMiniPowerHostStopping; break;
    case 2: Live.MiniPowerState=MtkUfsMiniPowerFault; break;
    case 3: Live.Transport.Faulted=1; break;
    case 4: Live.StopRequested=TRUE; break;
    case 5: Live.DmaQuarantined=TRUE; break;
    case 6: Live.Transport.Attached=0; Live.Stage=UfsStopped; break; /* HCE stopped */
    case 7: Live.Transport.UicPending=1; break;                      /* SHUTDOWN in Hibernate8 */
    case 8: Live.Registers=NULL; break;
    default: Live.DumpSignature=0; break;
    }
    CHECK(!UfsInitialize(&D) && D.DumpRefused && !ReadCount && !WriteCount && !Stalls);
    DumpRequest(0x2a,0x1000,1);
    CHECK(DumpStart() && Completes==1 && CompletedStatus==SRB_STATUS_NO_DEVICE && !ReadCount && !WriteCount);
  }
  /* HCE found off: refused after the reads, before any write. */
  DumpSetup(); DumpConfig(DUMP_MODE_CRASH); CHECK(DumpFindNow()==SP_RETURN_FOUND); Reg[0x34/4]=0;
  CHECK(!UfsInitialize(&D) && D.DumpRefused && ReadCount && !WriteCount);
  /* Taking the host over from the running live driver: interrupts masked,
   * its lists stopped and cleared, the DumpRegion attached, then NOP, device
   * ACTIVE and the LU2 capacity; no DPC, timer, lock, counter or registry. */
  DumpSetup(); DumpConfig(DUMP_MODE_CRASH); CHECK(DumpFindNow()==SP_RETURN_FOUND);
  CHECK(UfsInitialize(&D) && D.DumpReady && D.DumpRecoveries==1 && !D.DumpRefused);
  CHECK(DumpOpCount==3 && DumpOps[0]==0xff && DumpOps[1]==0x1b && DumpLuns[1]==MTK_UFS_DEVICE_WLUN &&
        DumpPower[1]==0x10 && DumpOps[2]==0x9e && DumpLuns[2]==MTK_UFS_USER_LUN);
  CHECK(!Reg[0x24/4] && Reg[0x50/4]==0x80000000 && !Reg[0x54/4] && Reg[0x70/4]==0x80000400 &&
        Reg[0x60/4]==1 && !Reg[0x80/4] && !UicCount && !UtrlClears);
  CHECK(!PerfCalls && !SyncCalls && !DpcIssueCount && !Timers && !RegistryAllocs && !InitAllocs && !DmaCalls &&
        !Completes && !PhysicalCalls && !WorkQueued);
  /* ControlStart: INQUIRY, ResetBus (then HwInterrupt), START UNIT, READ CAPACITY. */
  DumpCdb6(0x12,0,36,36);
  CHECK(DumpStart() && Completes==1 && CompletedStatus==SRB_STATUS_SUCCESS && CompletedBytes==36 &&
        Data[2]==6 && Data[8]=='M' && DumpOps[3]==0x12);
  /* A buffer above the allocation length: the reply is still complete. */
  DumpCdb6(0x12,0,36,64); Before=DumpOpCount;
  CHECK(DumpStart() && CompletedStatus==SRB_STATUS_SUCCESS && CompletedBytes==36 && DumpLengths[Before]==36);
  Reads=ReadCount; Writes=WriteCount;
  CHECK(UfsReset(&D,0) && !UfsInterrupt(&D) && ReadCount==Reads && WriteCount==Writes);
  CHECK(Control(ScsiStopAdapter,NULL)==ScsiAdapterControlUnsuccessful && WriteCount==Writes);
  DumpCdb6(0x1b,0,1,0); Before=DumpOpCount;
  CHECK(DumpStart() && CompletedStatus==SRB_STATUS_SUCCESS && DumpOpCount==Before && WriteCount==Writes);
  DumpRequest(0x25,0,0); S.DataTransferLength=8; S.SrbFlags=0x2c|SRB_FLAGS_DATA_IN;
  CHECK(DumpStart() && CompletedStatus==SRB_STATUS_SUCCESS && CompletedBytes==8 && Data[6]==0x10 &&
        Data[3]==(UCHAR)(Max-1));
  /* Polled READ(10): the reply arrives twenty polls later. */
  DumpRequest(0x28,0x1000,1); DumpDelay=20; Before=Stalls;
  CHECK(DumpStart() && CompletedStatus==SRB_STATUS_SUCCESS && CompletedBytes==4096 && Stalls-Before==20);
  for(I=0;I<4096;I++) CHECK(Data[I]==(UCHAR)(I*7+1));
  DumpDelay=0;
  /* WRITE(10) and WRITE(16): the data goes out through the DMA area. */
  DumpRequest(0x2a,0x2000,2); RtlFillMemory(Data,8192,0x3c);
  CHECK(DumpStart() && CompletedStatus==SRB_STATUS_SUCCESS && CompletedBytes==8192 &&
        DumpWriteBytes==8192 && DumpWriteSum==8192U*0x3c && DumpOps[DumpOpCount-1]==0x2a);
  DumpRequest(0x2a,0,16); S.CdbLength=16; RtlZeroMemory(S.Cdb,16); S.Cdb[0]=0x8a; S.Cdb[8]=0x30; S.Cdb[13]=16;
  RtlFillMemory(Data,65536,0x11);
  CHECK(DumpStart() && CompletedStatus==SRB_STATUS_SUCCESS && CompletedBytes==65536 &&
        DumpWriteBytes==65536 && DumpWriteSum==65536U*0x11 && DumpOps[DumpOpCount-1]==0x8a);
  /* SYNCHRONIZE CACHE and FLUSH are real non-IMMED cache flushes. */
  DumpRequest(0x35,0,0);
  CHECK(DumpStart() && CompletedStatus==SRB_STATUS_SUCCESS && DumpOps[DumpOpCount-1]==0x35 &&
        Dma[MTK_UFS_COMMAND_OFFSET+17]==0);
  DumpRequest(0,0,0); S.Function=SRB_FUNCTION_FLUSH; Before=DumpOpCount;
  CHECK(DumpStart() && CompletedStatus==SRB_STATUS_SUCCESS && DumpOpCount==Before+1 && DumpOps[Before]==0x35);
  /* TEST UNIT READY goes to the disk. */
  DumpCdb6(0x00,0,0,0); Before=DumpOpCount;
  CHECK(DumpStart() && CompletedStatus==SRB_STATUS_SUCCESS && DumpOpCount==Before+1 && !DumpOps[Before]);
  /* CHECK CONDITION: SCSI status 2 and no autosense without a buffer; the
   * REQUEST SENSE dumpstorport then sends gets that sense, once. */
  DumpCheckKey=3; DumpCheckAsc=0x11; DumpCheckCount=1; DumpRequest(0x28,0x1000,1);
  CHECK(DumpStart() && CompletedStatus==SRB_STATUS_ERROR && S.ScsiStatus==2 && !CompletedBytes);
  Before=DumpOpCount; DumpCdb6(0x03,0,18,18); S.SrbFlags=0x7c; RtlFillMemory(Data,32,0xee);
  CHECK(DumpStart() && CompletedStatus==SRB_STATUS_SUCCESS && CompletedBytes==18 && Data[0]==0x70 &&
        Data[2]==3 && Data[12]==0x11 && Data[18]==0xee && DumpOpCount==Before);
  DumpCdb6(0x03,0,18,18); S.SrbFlags=0x7c;
  CHECK(DumpStart() && CompletedStatus==SRB_STATUS_SUCCESS && Data[0]==0x70 && !Data[2] && !Data[12]);
  /* With a sense buffer the sense is also returned as autosense. */
  DumpCheckCount=1; DumpRequest(0x28,0x1000,1); S.SenseInfoBuffer=Sense; S.SenseInfoBufferLength=sizeof(Sense);
  CHECK(DumpStart() && CompletedStatus==(SRB_STATUS_ERROR|SRB_STATUS_AUTOSENSE_VALID) && Sense[2]==3 &&
        S.ScsiStatus==2 && D.DumpReady);
  /* Refused before the device: MODE SENSE, UNMAP, REPORT LUNS, LOEJ,
   * other functions and other LUNs. */
  Before=DumpOpCount;
  DumpCdb6(0x1a,0,8,8); CHECK(DumpStart() && CompletedStatus==SRB_STATUS_ERROR && S.ScsiStatus==2);
  DumpCdb6(0x03,0,18,18); S.SrbFlags=0x7c; CHECK(DumpStart() && Data[2]==5 && Data[12]==0x20);
  DumpRequest(0x42,0,0); S.DataTransferLength=24; S.Cdb[8]=24; S.SrbFlags=0x2c|SRB_FLAGS_DATA_OUT;
  CHECK(DumpStart() && CompletedStatus==SRB_STATUS_ERROR);
  DumpRequest(0xa0,0,0); S.CdbLength=12; S.Cdb[9]=16; S.DataTransferLength=16; S.SrbFlags=0x2c|SRB_FLAGS_DATA_IN;
  CHECK(DumpStart() && CompletedStatus==SRB_STATUS_ERROR);
  DumpCdb6(0x1b,0,3,0); CHECK(DumpStart() && CompletedStatus==SRB_STATUS_ERROR);
  DumpCdb6(0x03,0,18,18); S.SrbFlags=0x7c; CHECK(DumpStart() && Data[2]==5 && Data[12]==0x24);
  DumpRequest(0x28,0x1000,1); S.Function=SRB_FUNCTION_IO_CONTROL;
  CHECK(DumpStart() && CompletedStatus==SRB_STATUS_INVALID_REQUEST);
  DumpRequest(0x28,0x1000,1); S.Lun=1; CHECK(DumpStart() && CompletedStatus==SRB_STATUS_NO_DEVICE);
  DumpRequest(0x28,0x1000,1); S.SrbFlags=0x2c|SRB_FLAGS_DATA_OUT; CHECK(DumpStart() && CompletedStatus==SRB_STATUS_ERROR);
  CHECK(DumpOpCount==Before);
  /* SHUTDOWN comes in the SRB of the last write (dumpstorport
   * ControlCleanup), its length and buffer left in it: it flushes and powers
   * the device down once; the next request powers it up first. */
  DumpRequest(0x2a,0x2000,2); CHECK(DumpStart() && CompletedStatus==SRB_STATUS_SUCCESS && S.DataTransferLength==8192);
  S.Function=SRB_FUNCTION_SHUTDOWN; S.CdbLength=0; S.SrbFlags=0x2c; S.TimeOutValue=10; S.ScsiStatus=0;
  Before=DumpOpCount;
  CHECK(DumpStart() && CompletedStatus==SRB_STATUS_SUCCESS && !CompletedBytes && D.DumpPoweredDown &&
        DumpOpCount==Before+2 && !DumpLengths[Before] && !DumpLengths[Before+1] &&
        DumpOps[Before]==0x35 && DumpOps[Before+1]==0x1b && DumpLuns[Before+1]==MTK_UFS_DEVICE_WLUN &&
        DumpPower[Before+1]==0x30 && Reg[0x34/4]==1);
  DumpRequest(0,0,0); S.Function=SRB_FUNCTION_SHUTDOWN;
  CHECK(DumpStart() && CompletedStatus==SRB_STATUS_SUCCESS && DumpOpCount==Before+2);
  DumpCdb6(0x1b,0,0,0); CHECK(DumpStart() && CompletedStatus==SRB_STATUS_SUCCESS && DumpOpCount==Before+2);
  DumpRequest(0x28,0x1000,1);
  CHECK(DumpStart() && CompletedStatus==SRB_STATUS_SUCCESS && !D.DumpPoweredDown && DumpOpCount==Before+4 &&
        DumpOps[Before+2]==0x1b && DumpPower[Before+2]==0x10 && DumpOps[Before+3]==0x28);
  /* STOP UNIT to the disk: flush, then device power down. */
  DumpCdb6(0x1b,1,0,0);
  CHECK(DumpStart() && CompletedStatus==SRB_STATUS_SUCCESS && D.DumpPoweredDown && DumpOps[Before+4]==0x35 &&
        DumpPower[Before+5]==0x30);
  CHECK(!PerfCalls && !SyncCalls && !DpcIssueCount && !Timers && !RegistryAllocs && !WorkQueued);
  /* Time-out: SRB_STATUS_TIMEOUT after the request's own seconds of polls;
   * the next request takes the host over again and clears the stuck slot. */
  DumpReady(); DumpHang=TRUE; DumpRequest(0x28,0x1000,1); S.TimeOutValue=1; Before=Stalls;
  CHECK(DumpStart() && Completes==1 && CompletedStatus==SRB_STATUS_TIMEOUT && !CompletedBytes &&
        Stalls-Before==UFS_DUMP_POLLS_PER_SECOND && !D.DumpReady && Reg[0x58/4]==1);
  DumpHang=FALSE; Before=DumpOpCount; DumpRequest(0x28,0x1000,1);
  CHECK(DumpStart() && CompletedStatus==SRB_STATUS_SUCCESS && D.DumpReady && D.DumpRecoveries==2 &&
        UtrlClears==1 && !Reg[0x58/4] && DumpOps[Before]==0xff && DumpOps[Before+1]==0x1b &&
        DumpOps[Before+2]==0x9e && DumpOps[Before+3]==0x28);
  /* Recoveries are bounded: after another time-out, no register access. */
  DumpHang=TRUE; DumpRequest(0x28,0x1000,1); S.TimeOutValue=1;
  CHECK(DumpStart() && CompletedStatus==SRB_STATUS_TIMEOUT);
  DumpHang=FALSE; Reads=ReadCount; Writes=WriteCount; DumpRequest(0x28,0x1000,1);
  CHECK(DumpStart() && CompletedStatus==SRB_STATUS_NO_DEVICE && ReadCount==Reads && WriteCount==Writes);
  /* A fatal host error fails the request; the next one starts over. */
  DumpReady(); DumpFatal=TRUE; DumpRequest(0x2a,0x2000,1);
  CHECK(DumpStart() && CompletedStatus==SRB_STATUS_ERROR && !D.DumpReady && D.Transport.Faulted);
  DumpFatal=FALSE; DumpRequest(0x2a,0x2000,1);
  CHECK(DumpStart() && CompletedStatus==SRB_STATUS_SUCCESS && D.DumpRecoveries==2 && !(Reg[0x20/4]&(1U<<16)));
  /* Writes never reach block 0, the GPT areas or a firmware partition the
   * live GPT view has seen; DATA PROTECT, as the live driver. */
  DumpSetup(); DumpConfig(DUMP_MODE_CRASH); CHECK(DumpFindNow()==SP_RETURN_FOUND);
  Live.Gpt.PrimaryKnown=1; Live.Gpt.FirstUsable=6; Live.Gpt.LastUsable=Max-6; Live.Gpt.Alternate=Max-1;
  Live.Gpt.KeptCount=1; Live.Gpt.Kept[0].First=0x100; Live.Gpt.Kept[0].Last=0x1ff;
  CHECK(UfsInitialize(&D)); Before=DumpOpCount;
  {
    const ULONG Lba[6]={0,1,5,0x1ff,0xff,Max-3};
    const ULONG Count[6]={1,1,1,1,2,1};
    for(I=0;I<6;I++) {
      DumpRequest(0x2a,Lba[I],Count[I]);
      CHECK(DumpStart() && CompletedStatus==SRB_STATUS_ERROR && S.ScsiStatus==2);
      DumpCdb6(0x03,0,18,18); S.SrbFlags=0x7c; CHECK(DumpStart() && Data[2]==7 && Data[12]==0x27);
    }
  }
  CHECK(DumpOpCount==Before);
  DumpRequest(0x2a,6,1); CHECK(DumpStart() && CompletedStatus==SRB_STATUS_SUCCESS);
  DumpRequest(0x2a,0x200,1); CHECK(DumpStart() && CompletedStatus==SRB_STATUS_SUCCESS);
  DumpRequest(0x2a,Max-7,1); CHECK(DumpStart() && CompletedStatus==SRB_STATUS_SUCCESS);
  /* Unknown and Android layouts also refuse the very first dump write. */
  for(I=0;I<2;I++) {
    DumpSetup(); DumpConfig(DUMP_MODE_CRASH);
    Live.Gpt.Writable=0; Live.Gpt.PrimaryKnown=(UCHAR)I;
    CHECK(DumpFindNow()==SP_RETURN_FOUND);
    DumpRequest(0x2a,0x2000,1);
    CHECK(DumpStart() && S.ScsiStatus==2 && !DumpOpCount);
    CHECK(UfsInitialize(&D));
    Before=DumpOpCount;
    DumpRequest(0x2a,0x2000,1);
    CHECK(DumpStart() && S.ScsiStatus==2 && DumpOpCount==Before);
  }
  /* PRM PrepareStop put the link in Hibernate8 with UniPro powered down:
   * DME_SET VS_UNIPROPOWERDOWNCONTROL 0, then DME_HIBERNATE_EXIT. */
  DumpSetup(); Live.MiniPowerState=MtkUfsMiniPowerDevicePrepared; Reg[0x22c8/4]=0x30000000;
  DumpConfig(DUMP_MODE_CRASH); CHECK(DumpFindNow()==SP_RETURN_FOUND);
  CHECK(UfsInitialize(&D) && D.DumpReady && UicCount==2 && UicLog[0]==2 && UicLog[1]==0x18 &&
        DmeSetArg1==(0xD0A8U<<16) && !DmeSetValue && (Reg[0x22c8/4]>>28)==2 &&
        !(Reg[0x20/4]&((1U<<10)|(1U<<5))) && DumpOps[0]==0xff && DumpPower[1]==0x10);
  /* No exit completion, or a power mode other than PWR_LOCAL: bounded
   * failure, retried once by the next request, then no register access. */
  for(I=0;I<2;I++) {
    DumpSetup(); Live.MiniPowerState=MtkUfsMiniPowerDevicePrepared; Reg[0x22c8/4]=0x30000000;
    if(I) H8ExitBadPower=TRUE; else H8ExitSilent=TRUE;
    DumpConfig(DUMP_MODE_CRASH); CHECK(DumpFindNow()==SP_RETURN_FOUND);
    CHECK(!UfsInitialize(&D) && !D.DumpReady && !D.DumpRefused && !DumpOpCount && !D.Transport.Attached);
    DumpRequest(0x2a,0x2000,1); CHECK(DumpStart() && CompletedStatus==SRB_STATUS_NO_DEVICE && D.DumpRecoveries==2);
    Reads=ReadCount; DumpRequest(0x2a,0x2000,1);
    CHECK(DumpStart() && CompletedStatus==SRB_STATUS_NO_DEVICE && ReadCount==Reads);
  }
  /* A link neither up nor in Hibernate8 is not taken over. */
  DumpSetup(); Reg[0x22c8/4]=0x10000000; DumpConfig(DUMP_MODE_CRASH); CHECK(DumpFindNow()==SP_RETURN_FOUND);
  CHECK(!UfsInitialize(&D) && !UicCount && !D.Transport.Attached);
  /* Live lists detached by an idle ScsiStopAdapter, and a host PRM restored
   * for a RestartHost: both taken over. */
  for(I=0;I<2;I++) {
    DumpSetup(); Live.Transport.Attached=0; Live.Stage=UfsStopped;
    if(I) Live.MiniPowerState=MtkUfsMiniPowerHostRestarting; else Live.Restartable=TRUE;
    Reg[0x50/4]=Reg[0x70/4]=Reg[0x60/4]=Reg[0x24/4]=0;
    DumpConfig(DUMP_MODE_CRASH); CHECK(DumpFindNow()==SP_RETURN_FOUND && UfsInitialize(&D) && D.DumpReady);
  }
  /* A live command in flight finishes first; one that does not is cleared. */
  DumpSetup(); Reg[0x58/4]=0x0f; LiveDoorPolls=5; DumpConfig(DUMP_MODE_CRASH); CHECK(DumpFindNow()==SP_RETURN_FOUND);
  CHECK(UfsInitialize(&D) && D.DumpReady && !UtrlClears);
  DumpSetup(); Reg[0x58/4]=0x0f; DumpConfig(DUMP_MODE_CRASH); CHECK(DumpFindNow()==SP_RETURN_FOUND);
  CHECK(UfsInitialize(&D) && D.DumpReady && UtrlClears==1);
  /* Device ACTIVE is retried after UNIT ATTENTION (a live state before any
   * power request counts as Active). */
  DumpSetup(); DumpConfig(DUMP_MODE_CRASH); CHECK(DumpFindNow()==SP_RETURN_FOUND);
  Live.MiniPowerState=0; DumpCheckKey=6; DumpCheckAsc=0x29; DumpCheckCount=2;
  CHECK(UfsInitialize(&D) && DumpOpCount==5 && DumpOps[3]==0x1b && DumpOps[4]==0x9e);
  /* A capacity other than this LU2 is never written to: refused for good. */
  DumpSetup(); DumpConfig(DUMP_MODE_CRASH); CHECK(DumpFindNow()==SP_RETURN_FOUND); DumpBadCapacity=TRUE;
  CHECK(!UfsInitialize(&D) && D.DumpRefused && DumpOpCount==3);
  Reads=ReadCount; Writes=WriteCount; DumpRequest(0x2a,0x2000,1);
  CHECK(DumpStart() && CompletedStatus==SRB_STATUS_NO_DEVICE && ReadCount==Reads && WriteCount==Writes);
  /* Hibernation, when enabled, takes the same path. */
  DumpSetup(); TestDumpHibernation=TRUE; DumpConfig(DUMP_MODE_HIBER);
  CHECK(DumpFindNow()==SP_RETURN_FOUND && UfsInitialize(&D) && D.DumpMode==DUMP_MODE_HIBER);
  DumpRequest(0x2a,0x2000,1); CHECK(DumpStart() && CompletedStatus==SRB_STATUS_SUCCESS);
}
/* PrepareDevice run to its end on a Ready host: the device powered down. */
static void PrepareDevice(void) {
  InitPowerRequest(MtkUfsMiniPowerPrepareDevice,D.MiniPowerGeneration);
  CHECK(SubmitPowerRequest() && D.MiniPowerActive); RunDpcs();
  FinishQuery(5,0); CHECK(Interrupt());
  Finish(FALSE); CHECK(Interrupt());
  Finish(FALSE); CHECK(Interrupt());
  CHECK(!D.MiniPowerActive && D.MiniPowerState==MtkUfsMiniPowerDevicePrepared &&
        D.MiniPowerFlags==MTK_UFS_POWER_DEVICE_DOWN_ACKED && D.Stage==UfsReady && D.Transport.Attached);
}

static void InitStorPowerSrb(STOR_DEVICE_POWER_STATE State,STOR_POWER_ACTION Action) {
  RtlFillMemory(&StorPowerSrb,sizeof(StorPowerSrb),0xa5);
  StorPowerSrb.Length=sizeof(StorPowerSrb);
  StorPowerSrb.Function=SRB_FUNCTION_POWER;
  StorPowerSrb.SrbPowerFlags=SRB_POWER_FLAGS_ADAPTER_REQUEST;
  StorPowerSrb.DevicePowerState=State;
  StorPowerSrb.PowerAction=Action;
  StorPowerSrb.DataBuffer=Data;
  StorPowerSrb.SenseInfoBuffer=Sense;
}

static void CheckStorPowerSrb(UCHAR Status,BOOLEAN AtBuild) {
  SCSI_POWER_REQUEST_BLOCK Expected;
  PSCSI_REQUEST_BLOCK Srb=(PSCSI_REQUEST_BLOCK)&StorPowerSrb;
  ULONG I,Reads=ReadCount,Writes=WriteCount,Before=Completes,Sync=SyncCalls,Work=DpcIssueCount;
  ULONGLONG Generation=D.MiniPowerGeneration;
  UFS_STAGE Stage=D.Stage;
  ULONG State=D.MiniPowerState;
  ULONG Attached=D.Transport.Attached;
  BOOLEAN Closed=D.MiniPowerAdmissionClosed;

  RtlCopyMemory(&Expected,&StorPowerSrb,sizeof(Expected));
  Expected.SrbStatus=Status;
  if(AtBuild) CHECK(!RegisteredBuildIo(&D,Srb));
  else CHECK(NativeStartIo(&D,Srb));
  CHECK(CompletedStatus==Status && Completes==Before+1 && SyncCalls==Sync+1);
  for(I=0;I<sizeof(Expected) && ((PUCHAR)&Expected)[I]==((PUCHAR)&StorPowerSrb)[I];I++) {}
  CHECK(I==sizeof(Expected));
  for(I=0;I<sizeof(Sense) && Sense[I]==0x7b;I++) {}
  CHECK(I==sizeof(Sense));
  CHECK(ReadCount==Reads && WriteCount==Writes && DpcIssueCount==Work);
  CHECK(D.Stage==Stage && D.Transport.Attached==Attached && D.MiniPowerState==State &&
        D.MiniPowerGeneration==Generation && D.MiniPowerAdmissionClosed==Closed);
}

static void CheckStorportPowerRequests(void) {
  ULONGLONG Generation;
  ULONG Before;

  Reset(); Ready(); ReadRequest();
  CHECK(Config.SrbType==SRB_TYPE_SCSI_REQUEST_BLOCK && Config.AddressType==STORAGE_ADDRESS_TYPE_BTL8);
  Before=Completes;
  CHECK(RegisteredBuildIo(&D,&S) && Completes==Before && !D.Pending);
  InitStorPowerSrb(StorPowerDeviceD0,StorPowerActionNone);
  CheckStorPowerSrb(SRB_STATUS_SUCCESS,TRUE); /* Nonzero BTL is ignored for the adapter. */
  StorPowerSrb.Length--;
  CheckStorPowerSrb(SRB_STATUS_INVALID_REQUEST,TRUE);
  StorPowerSrb.Length++;
  StorPowerSrb.SrbPowerFlags=2U;
  CheckStorPowerSrb(SRB_STATUS_INVALID_REQUEST,TRUE);
  StorPowerSrb.SrbPowerFlags=0;
  CheckStorPowerSrb(SRB_STATUS_NO_DEVICE,TRUE);
  StorPowerSrb.PathId=StorPowerSrb.TargetId=StorPowerSrb.Lun=0;
  CheckStorPowerSrb(SRB_STATUS_SUCCESS,TRUE);
  StorPowerSrb.DevicePowerState=StorPowerDeviceD2;
  CheckStorPowerSrb(SRB_STATUS_INVALID_REQUEST,TRUE);

  /* The filter's read-only preflight can leave this cycle unmanaged. */
  Generation=D.MiniPowerGeneration;
  InitPowerRequest(MtkUfsMiniPowerQuery,0);
  CHECK(SubmitPowerRequest() && PowerRequest.State==MtkUfsMiniPowerActive &&
        D.MiniPowerGeneration==Generation && !D.MiniPowerAdmissionClosed);
  ReadRequest(); CHECK(UfsStartIo(&D,&S) && D.Pending==&S);
  InitStorPowerSrb(StorPowerDeviceD3,StorPowerActionSleep);
  CheckStorPowerSrb(SRB_STATUS_BUSY,TRUE);
  Finish(FALSE); CHECK(Interrupt() && !D.Pending);
  D.DmaQuarantined=TRUE;
  CheckStorPowerSrb(SRB_STATUS_ERROR,TRUE);
  D.DmaQuarantined=FALSE;
  CheckStorPowerSrb(SRB_STATUS_SUCCESS,FALSE); /* Direct delivery to StartIo. */
  CHECK(Control(ScsiStopAdapter,NULL)==ScsiAdapterControlSuccess && D.Restartable &&
        !D.Transport.Attached && Reg[0x34/4]==1);
  CheckStorPowerSrb(SRB_STATUS_SUCCESS,TRUE); /* Repeated D3 after idle detach. */
  InitStorPowerSrb(StorPowerDeviceD0,StorPowerActionNone);
  CheckStorPowerSrb(SRB_STATUS_SUCCESS,TRUE);
  CHECK(ControlOnly(ScsiRestartAdapter,NULL)==ScsiAdapterControlSuccess && D.RestartPending);
  CheckStorPowerSrb(SRB_STATUS_SUCCESS,TRUE);
  RunDpcs();
  Finish(TRUE); CHECK(Interrupt()); Capacity(); Finish(FALSE);
  CHECK(Interrupt() && D.Stage==UfsReady && D.Transport.Attached &&
        D.MiniPowerGeneration==Generation && !D.MiniPowerAdmissionClosed);

  Reset(); Ready(); PrepareDevice();
  InitStorPowerSrb(StorPowerDeviceD3,StorPowerActionSleep);
  CheckStorPowerSrb(SRB_STATUS_ERROR,TRUE); /* Ordinary D3 requires StopHost. */
  InitPowerRequest(MtkUfsMiniPowerStopHost,D.MiniPowerGeneration);
  CHECK(SubmitPowerRequest() && D.MiniPowerActive);
  CheckStorPowerSrb(SRB_STATUS_BUSY,TRUE);
  RunDpcs();
  for(ULONG I=0;I<4 && D.MiniPowerActive;I++) UfsTimer(&D);
  CHECK(D.MiniPowerState==MtkUfsMiniPowerHostStopped && !Reg[0x34/4] && !D.Transport.Attached);
  Generation=D.MiniPowerOperationGeneration;
  D.MiniPowerOperationGeneration--;
  CheckStorPowerSrb(SRB_STATUS_ERROR,TRUE);
  D.MiniPowerOperationGeneration=Generation;
  CheckStorPowerSrb(SRB_STATUS_SUCCESS,TRUE);
  StorPowerSrb.PowerAction=StorPowerActionHibernate;
  CheckStorPowerSrb(SRB_STATUS_ERROR,TRUE); /* A released host cannot write the S4 image. */
  CHECK(Control(ScsiStopAdapter,NULL)==ScsiAdapterControlSuccess);
  Reg[0x34/4]=1; Reg[0x30/4]=0xf; Reg[0x20/4]=0; /* PRM Restore fixture. */
  InitStorPowerSrb(StorPowerDeviceD0,StorPowerActionNone);
  CheckStorPowerSrb(SRB_STATUS_SUCCESS,TRUE);
  CHECK(Control(ScsiRestartAdapter,NULL)==ScsiAdapterControlSuccess && !D.RestartPending &&
        !D.Transport.Attached && D.MiniPowerAdmissionClosed);

  InitPowerRequest(MtkUfsMiniPowerRestartHost,D.MiniPowerGeneration);
  CHECK(SubmitPowerRequest() && D.MiniPowerActive && D.MiniPowerAdmissionClosed);
  RunDpcs();
  Finish(TRUE); CHECK(Interrupt() && D.MiniPowerAdmissionClosed);
  Finish(FALSE); CHECK(Interrupt() && D.MiniPowerAdmissionClosed);
  Capacity(); Finish(FALSE);
  CHECK(Interrupt() && D.Stage==UfsReady && D.Transport.Attached &&
        D.MiniPowerState==MtkUfsMiniPowerActive && !D.MiniPowerAdmissionClosed);
}

/* The S4 D3 of MtkUfsPower: PrepareDevice, then storport's ScsiStopAdapter.
 * The dump copy takes that host over; on the D0 ScsiRestartAdapter leaves
 * it to the filter, whose StopHost turns off the detached host whatever ran
 * it since, before PRM Restore and a cold RestartHost. */
static void CheckHibernationHost(void) {
  static UFS_DEVICE Saved;
  MTK_UFS_POWER_REQUEST *R=&PowerRequest;
  ULONG I,Writes;
  Reset(); Ready(); PrepareDevice();
  InitStorPowerSrb(StorPowerDeviceD3,StorPowerActionHibernate);
  CheckStorPowerSrb(SRB_STATUS_SUCCESS,TRUE);
  StorPowerSrb.PowerAction=StorPowerActionNone;
  CheckStorPowerSrb(SRB_STATUS_SUCCESS,TRUE);
  CHECK(Control(ScsiStopAdapter,NULL)==ScsiAdapterControlSuccess && D.Restartable && D.Stage==UfsStopped &&
        !D.Transport.Attached && Reg[0x34/4]==1 && !Reg[0x50/4] && !Reg[0x60/4] && !Reg[0x24/4] &&
        UfsDumpLiveUsable(&D));
  RtlCopyMemory(&Saved,&D,FIELD_OFFSET(UFS_DEVICE,GptWrite));
  /* Only the power filter can restart a prepared hibernation host. */
  Writes=WriteCount;
  CHECK(!UfsInitialize(&D) && D.Restartable && D.Stage==UfsStopped && WriteCount==Writes);
  /* The hibernation file write from that state: device ACTIVE first. */
  DumpSetup(); RtlCopyMemory(&Live,&Saved,FIELD_OFFSET(UFS_DEVICE,GptWrite));
  Live.DumpSelf=&Live; Live.Registers=(PUCHAR)Reg;
  Reg[0x50/4]=Reg[0x70/4]=Reg[0x60/4]=Reg[0x24/4]=0;
  DumpConfig(DUMP_MODE_HIBER);
  CHECK(DumpFindNow()==SP_RETURN_FOUND && UfsInitialize(&D) && D.DumpReady && D.DumpMode==DUMP_MODE_HIBER);
  for(I=0;I<DumpOpCount && DumpOps[I]!=0x1b;I++) {}
  CHECK(I<DumpOpCount && DumpLuns[I]==MTK_UFS_DEVICE_WLUN && DumpPower[I]==0x10);
  DumpRequest(0x2a,0x2000,1); CHECK(DumpStart() && CompletedStatus==SRB_STATUS_SUCCESS);
  /* Back in the live driver at D0: the host as the dump copy left it. */
  Reset(); Ready(); PrepareDevice();
  CHECK(Control(ScsiStopAdapter,NULL)==ScsiAdapterControlSuccess && D.Restartable);
  InitStorPowerSrb(StorPowerDeviceD0,StorPowerActionNone);
  CheckStorPowerSrb(SRB_STATUS_SUCCESS,TRUE);
  Writes=WriteCount;
  CHECK(Control(ScsiRestartAdapter,NULL)==ScsiAdapterControlSuccess && WriteCount==Writes &&
        !D.RestartPending && !D.WorkFlags && D.Stage==UfsStopped && !D.Transport.Attached &&
        D.MiniPowerState==MtkUfsMiniPowerDevicePrepared);
  Reg[0x50/4]=0x80000000; Reg[0x54/4]=0; Reg[0x70/4]=0x80000400; Reg[0x60/4]=1; Reg[0x80/4]=1;
  InitPowerRequest(MtkUfsMiniPowerStopHost,D.MiniPowerGeneration);
  CHECK(SubmitPowerRequest() && R->Result==MtkUfsPowerInProgress && R->State==MtkUfsMiniPowerHostStopping &&
        D.MiniPowerPhase==UfsPowerPhaseStopDetached && !D.Restartable);
  CHECK(Control(ScsiRestartAdapter,NULL)==ScsiAdapterControlUnsuccessful && !D.RestartPending);
  RunDpcs();
  for(I=0;I<4 && D.MiniPowerActive;I++) UfsTimer(&D);
  CHECK(!D.MiniPowerActive && D.MiniPowerState==MtkUfsMiniPowerHostStopped &&
        D.MiniPowerResult==MtkUfsPowerSuccess && D.MiniPowerLastOperation==UfsPowerOpStopHost &&
        !D.DmaQuarantined && !D.Restartable && D.Stage==UfsStopped && !D.Transport.Attached &&
        !Reg[0x34/4] && !Reg[0x24/4] && !Reg[0x60/4] && !Reg[0x80/4] &&
        !Reg[0x50/4] && !Reg[0x54/4] && !Reg[0x70/4] && !Reg[0x74/4]);
  /* PRM Restore: HCE and the link live, nothing else. */
  Reg[0x34/4]=1; Reg[0x30/4]=0xf; Reg[0x20/4]=0;
  InitPowerRequest(MtkUfsMiniPowerRestartHost,D.MiniPowerGeneration);
  CHECK(SubmitPowerRequest() && R->Result==MtkUfsPowerInProgress && D.MiniPowerPhase==UfsPowerPhaseRestartNop);
  RunDpcs();
  CHECK(D.Stage==UfsNop && D.Transport.Attached && D.Transport.Active);
  Finish(TRUE); CHECK(Interrupt());
  CHECK(D.MiniPowerPhase==UfsPowerPhaseRestartActive && Dma[MTK_UFS_COMMAND_OFFSET+20]==0x10);
  Finish(FALSE); CHECK(Interrupt());
  Capacity(); Finish(FALSE); CHECK(Interrupt());
  CHECK(!D.MiniPowerActive && D.MiniPowerState==MtkUfsMiniPowerActive && !D.MiniPowerFlags &&
        D.Stage==UfsReady && D.Transport.Attached && Reg[0x50/4]==0x80000000);
  /* HCE that does not go off: bounded, then the DMA area is quarantined. */
  Reset(); Ready(); PrepareDevice();
  CHECK(Control(ScsiStopAdapter,NULL)==ScsiAdapterControlSuccess);
  HceStuck=TRUE;
  InitPowerRequest(MtkUfsMiniPowerStopHost,D.MiniPowerGeneration);
  CHECK(SubmitPowerRequest() && D.MiniPowerPhase==UfsPowerPhaseStopDetached); RunDpcs();
  for(I=0;I<UFS_STOP_RETRY_MAX+2 && D.MiniPowerActive;I++) UfsTimer(&D);
  CHECK(!D.MiniPowerActive && D.MiniPowerState==MtkUfsMiniPowerFault &&
        D.MiniPowerResult==MtkUfsPowerTimeout && D.DmaQuarantined && Reg[0x34/4]==1);
  /* A detached host that a stop (not an idle ScsiStopAdapter) left: refused. */
  Reset(); Ready(); PrepareDevice();
  CHECK(Control(ScsiStopAdapter,NULL)==ScsiAdapterControlSuccess); D.Restartable=FALSE;
  Writes=WriteCount;
  InitPowerRequest(MtkUfsMiniPowerStopHost,D.MiniPowerGeneration);
  CHECK(SubmitPowerRequest() && R->Result==MtkUfsPowerWrongState && !D.MiniPowerActive && WriteCount==Writes);
}
static void CheckPowerStopFlush(void) {
  ULONG Before,Reads,Writes;
  Reset(); Ready(); PrepareDevice();
  for(ULONG Stopped=0;Stopped<2;Stopped++) {
    if(Stopped) {
      InitPowerRequest(MtkUfsMiniPowerStopHost,D.MiniPowerGeneration);
      CHECK(SubmitPowerRequest() && D.MiniPowerActive);
      RunDpcs();
      for(ULONG I=0;I<4 && D.MiniPowerActive;I++) UfsTimer(&D);
      CHECK(!D.MiniPowerActive && D.MiniPowerState==MtkUfsMiniPowerHostStopped);
    }
    Reads=ReadCount; Writes=WriteCount; Before=Completes;
    RtlZeroMemory(&S,sizeof(S)); S.Length=sizeof(S); S.Function=SRB_FUNCTION_FLUSH;
    CHECK(UfsStartIo(&D,&S) && CompletedStatus==SRB_STATUS_SUCCESS &&
          !CompletedBytes && Completes==Before+1 && !D.Pending && !DpcQueued);
    S.DataTransferLength=1;
    CHECK(UfsStartIo(&D,&S) && CompletedStatus!=SRB_STATUS_SUCCESS);
    S.DataTransferLength=0; S.Function=SRB_FUNCTION_SHUTDOWN;
    CHECK(UfsStartIo(&D,&S) && CompletedStatus!=SRB_STATUS_SUCCESS);
    S.Function=SRB_FUNCTION_FLUSH; D.MiniPowerFlags=0;
    CHECK(UfsStartIo(&D,&S) && CompletedStatus!=SRB_STATUS_SUCCESS);
    D.MiniPowerFlags=MTK_UFS_POWER_DEVICE_DOWN_ACKED;
    ReadRequest(); S.Cdb[0]=0x2a; S.SrbFlags=SRB_FLAGS_DATA_OUT;
    CHECK(UfsStartIo(&D,&S) && CompletedStatus!=SRB_STATUS_SUCCESS && !D.Pending);
    CHECK(ReadCount==Reads && WriteCount==Writes && Completes==Before+5);
    /* A bus reset leaves the host to PRM, and touches none without a clock. */
    CHECK(!UfsReset(&D,0)); RunDpcs();
    CHECK(!D.StopRequested && !D.DmaQuarantined && !LinkDownCount && WriteCount==Writes &&
          (!Stopped || ReadCount==Reads));
  }
}

static void CheckIdleRestart(void) {
  ULONG Writes;
  Reset(); Ready(); ReadRequest();
  CHECK(UfsStartIo(&D,&S) && D.TimerArmed);
  Finish(FALSE); CHECK(Interrupt() && Completes==1 && !D.Pending && !D.Transport.Active);
  /* Deliver the old watchdog immediately before the port stops the idle HBA. */
  TickOnly();
  CHECK(ControlOnly(ScsiStopAdapter,NULL)==ScsiAdapterControlSuccess);
  RunDpcs();
  CHECK(D.Restartable && !D.StopRequested && !DpcQueued && !D.TimerArmed &&
        !D.DmaQuarantined && Reg[0x34/4]==1 && !D.Transport.Attached);
  Writes=WriteCount;
  CHECK(Control(ScsiRestartAdapter,NULL)==ScsiAdapterControlSuccess &&
        WriteCount>Writes && D.Stage==UfsNop);
  Finish(TRUE); CHECK(Interrupt()); Capacity(); Finish(FALSE);
  CHECK(Interrupt() && D.Stage==UfsReady && Completes==1);

  /* A timer expiring inside completion is coalesced with the active DPC. */
  ReadRequest(); CHECK(UfsStartIo(&D,&S) && D.TimerArmed);
  TimerOnComplete=TRUE; Finish(FALSE);
  ULONG Before=DpcDispatchCount;
  CHECK(Interrupt() && !TimerOnComplete && DpcDispatchCount==Before+1 && !D.TimerArmed);
  CHECK(Control(ScsiStopAdapter,NULL)==ScsiAdapterControlSuccess && D.Restartable);
  /* A PnP start can reuse the extension and the existing DPC. */
  CHECK(Initialize() && D.Stage==UfsNop && DpcInitCount==1 && WorkerInits==1 && !D.Restartable);
  Finish(TRUE); CHECK(Interrupt()); Capacity(); Finish(FALSE); UicCount=0; UicSilent=TRUE;
  CHECK(Interrupt() && D.Stage==UfsReady);
  /* A silent UIC is given UFS_LINK_POLLS polls in the DPC, outside
   * InterruptLock, and no second command. */
  CHECK(!D.Io.LinkRead && D.Io.Link[0]==MAXULONG && D.Io.Link[8]==MAXULONG &&
        Stalls==UFS_LINK_POLLS && UicCount==1);

  /* Let StopAdapter acquire InterruptLock as soon as the DPC drops it. */
  Reset(); Ready(); RunWork(); ReadRequest();
  CHECK(UfsStartIo(&D,&S) && !SavedWork);
  D.IoStart=PerfClock-PerfFrequency; StopAtDpcExit=TRUE;
  Finish(FALSE); CHECK(Interrupt() && !StopAtDpcExit && D.Restartable);
  CHECK(QueuedAtStop==2 && QueuedAtStop==WorkQueued && !DpcQueued && !D.TimerArmed);
}

/* GSIV 169 is an exclusive level-triggered line: anything that asserts it is
 * silenced and claimed in every state, and no DPC chain or poll holds a
 * processor at raised IRQL. */
static void CheckInterruptLine(void) {
  const ULONG PrmStatus=UFS_IS_UCCS|UFS_IS_UHES|MTK_UFS_UIC_ERROR_INTERRUPT;
  ULONG I,Before,Reads,Writes;

  /* FOUND, before HwInitialize: firmware left IE on with status pending.
   * IE is masked and the interrupt claimed; IS stays for the attach gate. */
  Reset(); CHECK(Find()==SP_RETURN_FOUND && !WriteCount);
  Reg[0x24/4]=MTK_UFS_INTERRUPTS; Reg[0x20/4]=1|UFS_IS_UCCS;
  CHECK(InterruptOnly() && !Reg[0x24/4] && Reg[0x20/4]==(1|UFS_IS_UCCS) &&
        !DpcQueued && !D.WorkFlags && !D.LatchedInterrupts);
  CHECK(!InterruptOnly());
  CHECK(Initialize() && D.Transport.Attached && Reg[0x24/4]==MTK_UFS_INTERRUPTS);
  /* An IE that will not clear: the asserting status is acknowledged too. */
  Reset(); CHECK(Find()==SP_RETURN_FOUND); IeStuck=TRUE;
  Reg[0x24/4]=MTK_UFS_INTERRUPTS; Reg[0x20/4]=1U<<16;
  CHECK(InterruptOnly() && !Reg[0x20/4] && !DpcQueued && !D.LatchedInterrupts);

  /* Ready: status IE enabled beyond this driver's set (UTP task management)
   * is acknowledged and claimed; IE comes back as MTK_UFS_INTERRUPTS. */
  Reset(); Ready(); Reg[0x24/4]|=1U<<9; Reg[0x20/4]=1U<<9;
  CHECK(InterruptOnly() && !Reg[0x20/4] && !Reg[0x24/4] && DpcQueued && D.LatchedInterrupts==1U<<9);
  RunDpcs();
  CHECK(Reg[0x24/4]==MTK_UFS_INTERRUPTS && D.Stage==UfsReady && !D.StopRequested && !D.LatchedInterrupts);
  /* A UIC completion IE does not enable is left to the DME_GET polling it. */
  Reg[0x20/4]=UFS_IS_UCCS; CHECK(!InterruptOnly() && Reg[0x20/4]==UFS_IS_UCCS); Reg[0x20/4]=0;
  /* Error status is acknowledged in the ISR, IE masked until the DPC judged
   * it: a UIC lane error is logged and the host stays up... */
  Before=D.Transport.UicErrors; Reg[0x20/4]=MTK_UFS_UIC_ERROR_INTERRUPT; Reg[0x38/4]=0x80000001;
  CHECK(InterruptOnly() && !Reg[0x20/4] && !Reg[0x24/4]); RunDpcs();
  CHECK(D.Transport.UicErrors==Before+1 && D.Stage==UfsReady && !D.StopRequested &&
        Reg[0x24/4]==MTK_UFS_INTERRUPTS);
  /* ...a device fatal error stops the host with IE left off. */
  Reg[0x20/4]=1U<<11;
  CHECK(InterruptOnly() && !Reg[0x20/4] && !Reg[0x24/4]); RunDpcs();
  CHECK(D.StopRequested && D.Stage==UfsStopped && !Reg[0x34/4] && !Reg[0x24/4]);
  UfsTimer(&D); CHECK(!D.StopRequested && !Reg[0x24/4]);

  /* A source that is pending again whenever IE is unmasked: the DPC queues
   * itself at most UFS_DPC_CHAIN_MAX times, then leaves IE masked and the
   * work to the 1 ms timer; each timer pass is bounded the same way. */
  Reset(); Ready(); IrqStorm=1; Reg[0x20/4]=1; Before=DpcDispatchCount;
  CHECK(Interrupt());
  CHECK(DpcDispatchCount==Before+1+UFS_DPC_CHAIN_MAX && !DpcQueued && D.DpcDeferred &&
        D.DpcDeferrals==1 && (D.WorkFlags&UFS_DPC_WORK_INTERRUPT) && !Reg[0x24/4] && !Reg[0x20/4] &&
        D.TimerArmed && LastTimerInterval==UFS_STOP_RETRY_US && D.Stage==UfsReady && !D.StopRequested);
  TickOnly(); CHECK(DpcQueued); RunDpcs();
  CHECK(DpcDispatchCount==Before+2*(1+UFS_DPC_CHAIN_MAX) && D.DpcDeferred && D.DpcDeferrals==2 &&
        !Reg[0x24/4] && D.TimerArmed);
  IrqStorm=0; TickOnly(); RunDpcs();
  CHECK(!D.DpcDeferred && !D.WorkFlags && !D.TimerArmed && Reg[0x24/4]==MTK_UFS_INTERRUPTS &&
        D.Stage==UfsReady && !D.StopRequested);
  ReadRequest(); CHECK(UfsStartIo(&D,&S)); Finish(FALSE);
  CHECK(Interrupt() && CompletedStatus==SRB_STATUS_SUCCESS && !D.Pending);

  /* The link DME_GETs at Ready poll in the DPC, outside InterruptLock
   * (TestStall and TestWrite check it), and all nine are published. */
  Reset(); DmeDelay=3; Ready();
  CHECK(D.Io.LinkRead==0x1ff && Stalls==UFS_LINK_ATTRIBUTES*3);

  /* PrepareDevice parks the host for PRM: IE off, owned status and a late
   * UIC completion acknowledged. */
  Reset(); Ready(); Reg[0x20/4]|=UFS_IS_UCCS;
  InitPowerRequest(MtkUfsMiniPowerPrepareDevice,D.MiniPowerGeneration);
  CHECK(SubmitPowerRequest() && D.MiniPowerActive); RunDpcs();
  FinishQuery(5,0); CHECK(Interrupt() && D.MiniPowerPhase==UfsPowerPhaseFlush);
  Finish(FALSE); CHECK(Interrupt() && D.MiniPowerPhase==UfsPowerPhasePowerDown);
  Finish(FALSE); CHECK(Interrupt());
  CHECK(!D.MiniPowerActive && D.MiniPowerState==MtkUfsMiniPowerDevicePrepared &&
        D.MiniPowerResult==MtkUfsPowerSuccess && !Reg[0x24/4] && !Reg[0x20/4]);
  /* PRM's link work raises UIC status with IE off: not this driver's. */
  Reg[0x20/4]=PrmStatus;
  CHECK(!InterruptOnly() && Reg[0x20/4]==PrmStatus && !DpcQueued);
  /* An IE someone else set is masked; the status stays for PRM. */
  Reg[0x24/4]=MTK_UFS_UIC_ERROR_INTERRUPT;
  CHECK(InterruptOnly() && !Reg[0x24/4] && Reg[0x20/4]==PrmStatus && !DpcQueued && !D.LatchedInterrupts);
  /* A DPC while parked leaves IE off. */
  QueueWork(UFS_DPC_WORK_TIMER); RunDpcs();
  CHECK(!Reg[0x24/4] && Reg[0x20/4]==PrmStatus && !D.TimerArmed);
  /* StopHost acknowledges everything before HCE goes off. */
  InitPowerRequest(MtkUfsMiniPowerStopHost,D.MiniPowerGeneration);
  CHECK(SubmitPowerRequest() && D.MiniPowerActive); RunDpcs();
  for(I=0;I<4 && D.MiniPowerActive;I++) UfsTimer(&D);
  CHECK(!D.MiniPowerActive && D.MiniPowerState==MtkUfsMiniPowerHostStopped &&
        D.MiniPowerResult==MtkUfsPowerSuccess && !Reg[0x20/4] && !Reg[0x24/4] && !Reg[0x34/4]);
  /* PRM gates the clocks after StopHost: the ISR touches nothing. */
  Reg[0x20/4]=1; Reg[0x24/4]=1; Reads=ReadCount; Writes=WriteCount;
  CHECK(!InterruptOnly() && ReadCount==Reads && WriteCount==Writes);
}

static void ReadyWithQueue(ULONG HostSlots,UCHAR LuDepth,BOOLEAN ValidReply) {
  UCHAR *Response=Dma+MTK_UFS_RESPONSE_OFFSET;
  Reset();
  Reg[0]|=HostSlots-1;
  CHECK(Find()==SP_RETURN_FOUND && Config.MaxNumberOfIO==D.DmaSlots &&
        Config.InitialLunQueueDepth==D.DmaSlots && Config.MultipleRequestPerLu);
  CHECK(Initialize());
  Finish(TRUE); CHECK(Interrupt() && D.Stage==UfsCapacity);
  Capacity(); Finish(FALSE);
  CHECK(Interrupt() && D.Stage==UfsUnitDescriptor && Reg[0x58/4]==1);
  CHECK(Dma[MTK_UFS_COMMAND_OFFSET]==0x16 && Dma[MTK_UFS_COMMAND_OFFSET+12]==1 &&
        Dma[MTK_UFS_COMMAND_OFFSET+13]==2 && Dma[MTK_UFS_COMMAND_OFFSET+14]==2 &&
        Dma[MTK_UFS_COMMAND_OFFSET+19]==255);
  FinishSlot(0,FALSE);
  Response[0]=0x36; Response[5]=1;
  Response[12]=1; Response[13]=2; Response[14]=2;
  Response[11]=35; Response[32]=35; Response[33]=2;
  Response[34]=ValidReply?2:1; Response[35]=1; Response[38]=LuDepth;
  CHECK(Interrupt() && D.Stage==UfsReady && !D.Transport.Active);
}
static void QueueBlock(ULONG Index,UCHAR Lba,BOOLEAN Write) {
  PSCSI_REQUEST_BLOCK Request=&QueueRequest[Index];
  ReadRequest();
  *Request=S;
  Request->DataBuffer=QueueData[Index];
  Request->Cdb[5]=Lba;
  RtlFillMemory(QueueData[Index],MTK_UFS_BLOCK_BYTES,(UCHAR)(0x40+Index));
  if(Write) { Request->Cdb[0]=0x2a; Request->SrbFlags=SRB_FLAGS_DATA_OUT; }
  CHECK(NativeStartIo(&D,Request));
}
static void CheckQueuedIo(void) {
  ULONG I,Before;
  ReadyWithQueue(32,0,TRUE);
  CHECK(D.DataQueueDepth==4 && Config.MaxIOsPerLun==4);
  for(I=0;I<4;I++) QueueBlock(I,(UCHAR)(100+I),I==1);
  CHECK(D.BlockCount==4 && D.WaitingCount==4 && !Reg[0x58/4]);
  RunDpcs();
  CHECK(!D.WaitingCount && D.Transport.Active==0x0f && Reg[0x58/4]==0x0f);
  CHECK(Dma[MTK_UFS_DMA_BYTES+MTK_UFS_DATA_OFFSET]==0x41);
  /* Slots may finish out of order. A new completion reasserting UTRCS
   * during the acknowledgement must not be mistaken for a stuck IRQ. */
  RtlFillMemory(Dma+2*MTK_UFS_DMA_BYTES+MTK_UFS_DATA_OFFSET,MTK_UFS_BLOCK_BYTES,0x72);
  FinishSlot(2,FALSE); TransferReassert=TRUE;
  CHECK(Interrupt() && Completes==1 && D.Stage==UfsReady && D.BlockCount==3 && Reg[0x58/4]==0x0b);
  CHECK(QueueData[2][0]==0x72 && QueueData[2][4095]==0x72 &&
        QueueRequest[1].SrbStatus==SRB_STATUS_PENDING && D.Io.CopyReads==1);
  QueueBlock(4,110,FALSE); RunDpcs();
  CHECK(D.BlockCount==4 && D.Transport.Active==0x0f && D.Running[2].Request==&QueueRequest[4]);
  ReadRequest(); S.Function=SRB_FUNCTION_FLUSH; S.SrbFlags=0; S.DataTransferLength=0;
  CHECK(NativeStartIo(&D,&S) && D.Pending==&S);
  RunDpcs(); CHECK(D.PendingCommand && D.Transport.Active==0x0f);
  for(I=0;I<4;I++) FinishSlot(I,FALSE);
  CHECK(Interrupt() && D.BlockCount==0 && Reg[0x58/4]==1 && D.Transport.Exclusive &&
        Dma[MTK_UFS_COMMAND_OFFSET+16]==0x35 && S.SrbStatus==SRB_STATUS_PENDING);
  Finish(FALSE);
  CHECK(Interrupt() && S.SrbStatus==SRB_STATUS_SUCCESS && Completes==6 &&
        !D.Transport.Active && !D.TimerArmed && D.Io.CopyWrites==1);

  /* Reuse a slot without pre-clearing. A short or overflowing DMA
   * never copies bytes left from an earlier command into this request. */
  ReadyWithQueue(32,0,TRUE);
  RtlFillMemory(Dma+MTK_UFS_DATA_OFFSET,MTK_UFS_BLOCK_BYTES,0xaa);
  QueueBlock(0,100,FALSE); RunDpcs();
  CHECK(Dma[MTK_UFS_DATA_OFFSET]==0xaa && Dma[MTK_UFS_DATA_OFFSET+4095]==0xaa);
  FinishSlot(0,FALSE); Dma[MTK_UFS_RESPONSE_OFFSET+14]=8;
  CHECK(Interrupt() && QueueRequest[0].SrbStatus==SRB_STATUS_DATA_OVERRUN &&
        CompletedBytes==0 && QueueData[0][0]==0x40 && QueueData[0][4095]==0x40);
  QueueBlock(1,102,FALSE); RunDpcs(); FinishSlot(0,FALSE);
  Dma[MTK_UFS_RESPONSE_OFFSET+1]=0x40;
  CHECK(Interrupt() && QueueRequest[1].SrbStatus==SRB_STATUS_ERROR &&
        CompletedBytes==0 && QueueData[1][0]==0x41 && D.Stage==UfsReady);

  /* A read and a write may arrive while a flush waits for one old write.
   * They must remain behind it even when another hardware slot is free. */
  ReadyWithQueue(32,0,TRUE);
  QueueBlock(0,100,TRUE); RunDpcs();
  ReadRequest(); S.Function=SRB_FUNCTION_FLUSH; S.SrbFlags=0; S.DataTransferLength=0;
  Second=S;
  CHECK(NativeStartIo(&D,&Second) && D.Pending==&Second && D.BlocksBeforePending==1);
  QueueBlock(1,110,FALSE); QueueBlock(2,112,TRUE); RunDpcs();
  CHECK(D.BlockCount==3 && D.WaitingCount==2 && D.Transport.Active==1 && !D.Transport.Exclusive);
  CHECK(QueueRequest[1].SrbStatus==SRB_STATUS_PENDING && QueueRequest[2].SrbStatus==SRB_STATUS_PENDING);
  FinishSlot(0,FALSE);
  CHECK(Interrupt() && D.BlocksBeforePending==0 && D.Transport.Exclusive && D.Transport.Active==1 &&
        D.WaitingCount==2 && Dma[MTK_UFS_COMMAND_OFFSET+16]==0x35 && Completes==1);
  QueueBlock(3,114,FALSE); RunDpcs();
  CHECK(D.WaitingCount==3 && D.Transport.Active==1 && D.Transport.Exclusive);
  ULONGLONG FlushStart=D.Started;
  Finish(FALSE); Dma[8]=6;
  CHECK(Interrupt());
  CHECK(D.Pending==&Second);
  CHECK(!D.StopRequested);
  CHECK(D.FlushRetries==1);
  CHECK(D.Transport.Active==1);
  CHECK(D.Transport.Exclusive);
  CHECK(D.WaitingCount==3 && Completes==1);
  CHECK(D.Started==FlushStart);
  Finish(FALSE);
  CHECK(Interrupt() && Second.SrbStatus==SRB_STATUS_SUCCESS && !D.Pending && !D.PendingIsFlush &&
        D.Transport.Active==7 && !D.Transport.Exclusive && !D.WaitingCount && Completes==2);
  FinishSlot(0,FALSE); FinishSlot(1,FALSE); FinishSlot(2,FALSE);
  CHECK(Interrupt() && !D.BlockCount && !D.TimerArmed && Completes==5);

  ReadyWithQueue(32,0,TRUE);
  ReadRequest(); Second=S; Second.Function=SRB_FUNCTION_FLUSH; Second.SrbFlags=0; Second.DataTransferLength=0;
  CHECK(NativeStartIo(&D,&Second));
  QueueBlock(0,110,TRUE); RunDpcs();
  for(I=0;I<UFS_FLUSH_RETRIES;I++) {
    Finish(FALSE); Dma[MTK_UFS_RESPONSE_OFFSET+7]=SCSISTAT_BUSY;
    CHECK(Interrupt() && D.Pending==&Second && D.WaitingCount==1 && !Completes);
  }
  Finish(FALSE); Dma[MTK_UFS_RESPONSE_OFFSET+7]=SCSISTAT_QUEUE_FULL;
  CHECK(Interrupt() && Second.SrbStatus==SRB_STATUS_ERROR && !Second.ScsiStatus && !D.Pending && D.Transport.Active==1 &&
        !D.Transport.Exclusive && D.Running[0].Request==&QueueRequest[0] && Completes==1);
  FinishSlot(0,FALSE);
  CHECK(Interrupt() && !D.BlockCount && Completes==2);

  Reset(); Reg[0]|=31; DmaFail=2; Ready();
  CHECK(DmaCalls==2 && D.DmaSlots==1 && D.DataQueueDepth==1 && Config.MaxIOsPerLun==1);
  ReadyWithQueue(2,7,TRUE);
  CHECK(D.DataQueueDepth==2 && Config.MaxIOsPerLun==2);
  ReadyWithQueue(32,3,FALSE);
  CHECK(D.DataQueueDepth==1);
  ReadyWithQueue(32,2,TRUE);
  CHECK(D.DataQueueDepth==2);
  QueueBlock(0,100,TRUE); QueueBlock(1,100,FALSE); QueueBlock(2,101,FALSE);
  RunDpcs();
  CHECK(Reg[0x58/4]==3 && D.WaitingCount==1 && !D.Transport.Exclusive &&
        D.Running[1].Request==&QueueRequest[2]);
  FinishSlot(1,FALSE); Reg[0x20/4]=0;
  UfsTimer(&D);
  CHECK(QueueRequest[2].SrbStatus==SRB_STATUS_SUCCESS && D.Io.ByTimer==1 &&
        D.BlockCount==2 && D.WaitingCount==1 && Reg[0x58/4]==1);
  FinishSlot(0,FALSE);
  CHECK(Interrupt() && Reg[0x58/4]==1 && !D.WaitingCount &&
        D.Running[0].Request==&QueueRequest[1]);
  Before=Completes;
  QueueBlock(3,100,TRUE); RunDpcs();
  CHECK(D.BlockCount==2 && D.WaitingCount==1 && Reg[0x58/4]==1);
  CHECK(!UfsReset(&D,0)); RunDpcs();
  CHECK(D.StopRequested && D.DmaQuarantined && Completes==Before && !Reg[0x58/4]);
  UfsTimer(&D);
  CHECK(!D.StopRequested && !D.DmaQuarantined && !D.BlockCount &&
        QueueRequest[1].SrbStatus==SRB_STATUS_BUS_RESET && QueueRequest[3].SrbStatus==SRB_STATUS_BUS_RESET &&
        Completes==Before+2);

  /* A read cannot pass a queued write just because it can run beside the
   * active read that blocks the write. An unrelated request still can. */
  ReadyWithQueue(32,3,TRUE);
  QueueBlock(0,100,FALSE); QueueBlock(1,100,TRUE);
  QueueBlock(2,100,FALSE); QueueBlock(3,110,FALSE); RunDpcs();
  CHECK(D.WaitingCount==2 && Reg[0x58/4]==3 && D.Running[1].Request==&QueueRequest[3]);
  FinishSlot(0,FALSE);
  CHECK(Interrupt() && D.WaitingCount==1 && D.Running[0].Request==&QueueRequest[1]);
  FinishSlot(0,FALSE);
  CHECK(Interrupt() && !D.WaitingCount && D.Running[0].Request==&QueueRequest[2]);
  FinishSlot(0,FALSE); FinishSlot(1,FALSE);
  CHECK(Interrupt() && !D.BlockCount && Completes==4);

  /* The timer can complete one request while timing out another slot. */
  ReadyWithQueue(32,2,TRUE);
  QueueBlock(0,100,FALSE); QueueBlock(1,110,FALSE); RunDpcs();
  FinishSlot(1,FALSE); Reg[0x20/4]=0; PerfClock+=PerfFrequency;
  UfsTimer(&D);
  CHECK(D.StopRequested && D.DmaQuarantined && QueueRequest[1].SrbStatus==SRB_STATUS_SUCCESS);
  UfsTimer(&D);
  CHECK(!D.StopRequested && !D.BlockCount && QueueRequest[0].SrbStatus==SRB_STATUS_TIMEOUT);

  ReadyWithQueue(32,2,TRUE);
  QueueBlock(0,100,TRUE); QueueBlock(1,110,FALSE); RunDpcs();
  CHECK(Reg[0x58/4]==3);
  InitPowerRequest(MtkUfsMiniPowerPrepareDevice,D.MiniPowerGeneration);
  CHECK(SubmitPowerRequest()); RunDpcs();
  CHECK(D.MiniPowerPhase==UfsPowerPhaseWaitDrain && Reg[0x58/4]==3);
  FinishSlot(1,FALSE); CHECK(Interrupt() && D.MiniPowerPhase==UfsPowerPhaseWaitDrain);
  FinishSlot(0,FALSE); CHECK(Interrupt() && !D.BlockCount && D.Transport.Exclusive &&
    D.MiniPowerPhase==UfsPowerPhaseReadBkops && Dma[MTK_UFS_COMMAND_OFFSET+12]==5);
  FinishQuery(5,0); CHECK(Interrupt() && D.MiniPowerPhase==UfsPowerPhaseFlush);
  Finish(FALSE); CHECK(Interrupt() && D.MiniPowerPhase==UfsPowerPhasePowerDown);
  Finish(FALSE); CHECK(Interrupt() && D.MiniPowerState==MtkUfsMiniPowerDevicePrepared &&
    !D.Transport.Active && !Reg[0x24/4]);
}

ULONG TestMain(void) {
  ULONG I,Before,WritesBefore;
  Reset(); CHECK(DriverEntry(NULL,NULL)==STATUS_NOT_SUPPORTED);
  CHECK(DriverEntry((PDRIVER_OBJECT)&D,(PUNICODE_STRING)&S)==0);
  CHECK(Registered.HwFindAdapter==(PVOID)UfsFind && Registered.HwStartIo==NativeStartIo);
  CHECK(Registered.HwInitialize==UfsInitialize && Registered.HwInterrupt==UfsInterrupt && Registered.HwResetBus==UfsReset);
  CHECK(Registered.AdapterInterfaceType==ACPIBus && Registered.SrbExtensionSize==16 && Registered.NumberOfAccessRanges==2);
  CHECK(Registered.TaggedQueuing && Registered.MultipleRequestPerLu);
  CHECK(Registered.SrbTypeFlags==SRB_TYPE_FLAG_SCSI_REQUEST_BLOCK && Registered.HwBuildIo==UfsBuildIo &&
        !Registered.HwFreeAdapterResources);
  RegisteredBuildIo=Registered.HwBuildIo;
  CheckStorportPowerRequests();
  for(I=0;I<13;I++) {
    static const ULONG Reason[13]={UfsFindConfig,UfsFindNoHandoff,UfsFindRanges,UfsFindRanges,UfsFindNoHandoff,
      UfsFindNotMemory,UfsFindUnknownRange,UfsFindUnknownRange,UfsFindUnknownRange,UfsFindUnknownRange,
      UfsFindUnknownRange,UfsFindNotMemory,UfsFindNoRegisters};
    Reset();
    switch(I) {
    case 0: Config.Length=UFS_CONFIG_USED_BYTES-1; break; case 1: Config.NumberOfAccessRanges=1; break;
    case 2: Config.AccessRanges=NULL; break; case 3: Config.NumberOfAccessRanges=0; break;
    case 4: Ranges[1].RangeLength=0; break; case 5: Ranges[0].RangeInMemory=FALSE; break;
    case 6: Ranges[0].RangeLength=0x2000; break; case 7: Ranges[1]=Ranges[0]; break;
    case 8: Ranges[1].RangeStart.QuadPart++; break;
    case 9: Ranges[1].RangeLength=15; break; case 10: Ranges[0].RangeStart.QuadPart++; break;
    case 11: Ranges[1].RangeInMemory=FALSE; break; case 12: Ranges[0].RangeLength=0; break;
    }
    CHECK(Find()==SP_RETURN_BAD_CONFIG && !Maps && !WriteCount);
    CHECK(RegistryAllocs==1 && RegistryWrites==1 && RegistryFrees==1 && LastRecord.Version==2 && LastRecord.Reason==Reason[I]);
    /* Refused before the handoff and the registers were read. */
    CHECK(!LastRecord.Handoff[0] && !LastRecord.Hce && LastRecord.BootMs==10000U);
  }
  /* Storport owns the interrupt: the legacy interrupt fields, a longer
   * structure, page-rounded or reordered ranges and extra slots are accepted. */
  for(I=0;I<6;I++) {
    Reset();
    switch(I) {
    case 0: Config.InterruptMode=Latched; break;
    case 1: Config.BusInterruptVector=0; Config.BusInterruptLevel=0; break;
    case 2: Config.Length=UFS_CONFIG_USED_BYTES; break;
    case 3: Ranges[0].RangeLength=0x3000; Ranges[1].RangeLength=0x1000; break;
    case 4: { ACCESS_RANGE T=Ranges[0]; Ranges[0]=Ranges[1]; Ranges[1]=T; } break;
    case 5: Config.NumberOfAccessRanges=3; break;
    }
    CHECK(Find()==SP_RETURN_FOUND);
    /* What storport.sys checks after FOUND before it accepts the adapter. */
    CHECK(Config.NeedPhysicalAddresses && Config.TaggedQueuing && Config.ScatterGather && Config.Master);
    CHECK(Config.MaxNumberOfIO==1 && Config.MaxIOsPerLun==1 && Config.InitialLunQueueDepth==1);
    CHECK(RegistryWrites==1 && LastRecord.Reason==UfsFindOk && LastRecord.Vector==Config.BusInterruptVector &&
          LastRecord.Mode==(ULONG)Config.InterruptMode && LastRecord.Length==Config.Length);
    /* The handoff words and the host as first seen: enabled, all ready bits. */
    CHECK(LastRecord.Handoff[0]==1 && LastRecord.Handoff[1]==(ULONG)UFS_MMIO && LastRecord.Handoff[2]==2 &&
          LastRecord.Handoff[3]==1 && LastRecord.Hce==1 && LastRecord.Hcs==15 && !LastRecord.Is &&
          !LastRecord.UtrlBase && LastRecord.BootMs==10000U);
  }
  /* A host the firmware left disabled is still FOUND; the record shows it. */
  Reset(); Reg[0x34/4]=0; Reg[0x30/4]=0; CHECK(Find()==SP_RETURN_FOUND && !LastRecord.Hce && !LastRecord.Hcs);
  /* A dump copy without a dump mode (or any of its inputs) is not this adapter. */
  Reset(); { BOOLEAN Again=TRUE; CHECK(UfsFind(&D,NULL,NULL,"dump=1",&Config,&Again)==SP_RETURN_NOT_FOUND &&
                                       !Maps && !WriteCount && !ReadCount && !RegistryAllocs); }
  for(I=0;I<4;I++) { Reset(); Handoff[I]^=3; CHECK(Find()==SP_RETURN_NOT_FOUND && Unmaps==1 && Maps==1 && !WriteCount); }
  for(I=1;I<3;I++) { Reset(); MapFail=I; CHECK(Find()==SP_RETURN_ERROR && Unmaps==I-1 && !WriteCount); }
  Reset(); DmaFail=1; CHECK(Find()==SP_RETURN_ERROR && Unmaps==2 && !WriteCount);
  for(I=1;I<4;I++) { Reset(); PhysicalBad=I; CHECK(Find()==SP_RETURN_ERROR && Unmaps==2 && !WriteCount); }
  /* Passive registration and DPC setup fail closed before any controller or DMA write. */
  Reset(); CHECK(Find()==SP_RETURN_FOUND); PassiveInitAllowed=FALSE;
  CHECK(!Initialize() && D.Stage==UfsStopped && !DpcInitCount && !WriteCount && !DpcQueued);
  Reset(); CHECK(Find()==SP_RETURN_FOUND);
  CHECK(Initialize() && DpcInitCount==1 && D.Stage==UfsNop && D.Transport.Active);
  /* Storport retries the same boot read when the host is still starting. */
  Reset(); CHECK(Find()==SP_RETURN_FOUND && UfsInitialize(&D) && D.Stage==UfsStarting);
  ReadRequest();
  CHECK(UfsStartIo(&D,&S) && D.Stage==UfsStarting && !D.Pending &&
        Completes==1 && CompletedStatus==SRB_STATUS_BUSY && !WriteCount);
  CHECK(CompletedBytes==MTK_UFS_BLOCK_BYTES && S.DataTransferLength==MTK_UFS_BLOCK_BYTES);
  CHECK(SavedPassiveInitialize(&D) && D.Stage==UfsStarting && DpcQueued);
  RunDpcs(); CHECK(D.Stage==UfsNop && D.Transport.Attached && D.Transport.Active);
  Finish(TRUE); CHECK(Interrupt() && D.Stage==UfsCapacity && !BusChangeCount);
  Capacity(); Finish(FALSE); CHECK(Interrupt() && D.Stage==UfsReady && BusChangeCount==1);
  CHECK(UfsStartIo(&D,&S) && D.Pending==&S && D.Transport.Active && Completes==1);
  CHECK(Dma[MTK_UFS_COMMAND_OFFSET+16]==0x28 && Dma[MTK_UFS_COMMAND_OFFSET+21]==1);
  RtlFillMemory(Dma+MTK_UFS_DATA_OFFSET,MTK_UFS_BLOCK_BYTES,0x31);
  Finish(FALSE); CHECK(Interrupt() && Completes==2 && CompletedStatus==SRB_STATUS_SUCCESS &&
                       CompletedBytes==MTK_UFS_BLOCK_BYTES && Data[0]==0x31 && Data[4095]==0x31);
  /* IssueDpc(FALSE) means the callback is already queued; the owner drains it. */
  Reset(); CHECK(Find()==SP_RETURN_FOUND && UfsInitialize(&D)); DpcQueued=TRUE;
  CHECK(SavedPassiveInitialize(&D) && D.DpcScheduled && D.WorkFlags==UFS_DPC_WORK_INITIALIZE);
  RunDpcs(); CHECK(D.Stage==UfsNop && D.Transport.Active && DpcDispatchCount==1 && !DpcQueued);
  /* A valid handoff is only a hint: powered-off HCI is rejected before DMA/MMIO writes. */
  Reset(); CHECK(Find()==SP_RETURN_FOUND && !WriteCount);
  Reg[0x34/4]=0; RtlFillMemory(Dma,MTK_UFS_DMA_BYTES,0x5a); Before=WriteCount;
  CHECK(!Initialize() && D.Stage==UfsStopped && !D.Transport.Attached && !D.Transport.Active);
  CHECK(Handoff[0]==1 && Handoff[1]==(ULONG)UFS_MMIO && Handoff[2]==2 && Handoff[3]==1);
  CHECK(WriteCount==Before && DmaHasValue(0x5a) && !D.Restartable);
  Reset(); Reg[0x50/4]=0x1234; CHECK(Find()==SP_RETURN_FOUND && !WriteCount);
  CHECK(!Initialize() && !WriteCount && !D.Transport.Attached);
  Reset(); Ready(); CHECK(SyncCalls>=2 && PassiveInitCount==1 && DpcInitCount==1 &&
                             DpcDispatchCount==5 && DpcIssueCount==5); /* init, NOP, capacity, GPT header and array */
  /* Work arriving while a DPC owns the device is coalesced and reissued at its tail. */
  Before=DpcIssueCount; D.DpcRunning=TRUE;
  QueueWork(UFS_DPC_WORK_INTERRUPT);
  CHECK(!DpcQueued && !D.DpcScheduled && D.WorkFlags==UFS_DPC_WORK_INTERRUPT &&
        DpcIssueCount==Before);
  UfsFinishDpc(&D);
  CHECK(DpcQueued && D.DpcScheduled && DpcIssueCount==Before+1);
  RunDpcs(); CHECK(!DpcQueued && !D.DpcScheduled && !D.WorkFlags && !D.DpcRunning);
  Reset(); Ready();
  ReadRequest(); Before=WriteCount;
  CHECK(NativeStartIo(&D,&S) && D.Pending==&S && !D.Transport.Active && DpcQueued &&
        !Completes && S.SrbStatus==SRB_STATUS_PENDING && WriteCount==Before);
  RunDpcs(); CHECK(D.Transport.Active && Dma[MTK_UFS_COMMAND_OFFSET+16]==0x28);
  Second=S; Second.Cdb[5]=10;  /* retry a data block, outside the GPT view */
  CHECK(UfsStartIo(&D,&Second) && Completes==1 && CompletedStatus==SRB_STATUS_BUSY && D.Pending==&S);
  CHECK(CompletedBytes==MTK_UFS_BLOCK_BYTES && Second.DataTransferLength==MTK_UFS_BLOCK_BYTES);
  for(I=0;I<4096;I++) Dma[MTK_UFS_DATA_OFFSET+I]=(UCHAR)I;
  Finish(FALSE); Before=Completes;
  CHECK(InterruptOnly() && D.Transport.Active && D.Pending==&S && DpcQueued && Completes==Before && Data[0]==0x7a);
  RunDpcs(); CHECK(Completes==2 && CompletedStatus==SRB_STATUS_SUCCESS && CompletedBytes==4096 && !D.Pending);
  for(I=0;I<4096;I++) CHECK(Data[I]==(UCHAR)I);
  CHECK(Data[4096]==0x7a && Dma[MTK_UFS_DMA_BYTES]==0xa5);
  CHECK(!Interrupt()); UfsTimer(&D); CHECK(Completes==2 && !D.TimerArmed);
  CHECK(UfsStartIo(&D,&Second) && D.Pending==&Second && D.Transport.Active &&
        Dma[MTK_UFS_COMMAND_OFFSET+21]==10);
  RtlFillMemory(Dma+MTK_UFS_DATA_OFFSET,MTK_UFS_BLOCK_BYTES,0x32);
  Finish(FALSE); CHECK(Interrupt() && Completes==3 && CompletedStatus==SRB_STATUS_SUCCESS &&
                       CompletedBytes==MTK_UFS_BLOCK_BYTES && Data[0]==0x32 && Data[4095]==0x32);
  /* Wall-clock jumps do not expire or extend a request; only QPC elapsed time does. */
  Reset(); Ready(); ReadRequest(); CHECK(UfsStartIo(&D,&S)); Before=Completes;
  Clock=0; UfsTimer(&D);
  CHECK(D.Pending==&S && !D.StopRequested && Completes==Before);
  Clock=MAXULONGLONG; UfsTimer(&D);
  CHECK(D.Pending==&S && !D.StopRequested && Completes==Before && WallTimeCalls==0);
  PerfClock+=10000000; UfsTimer(&D);
  CHECK(D.StopRequested && D.Pending==&S && Completes==Before);
  UfsTimer(&D); CHECK(CompletedStatus==SRB_STATUS_TIMEOUT && !D.Pending && !D.DmaQuarantined);
  /* A broken performance-counter provider fails closed instead of hanging an I/O. */
  Reset(); Ready(); ReadRequest(); CHECK(UfsStartIo(&D,&S)); PerfQueryStatus=STOR_STATUS_UNSUCCESSFUL;
  UfsTimer(&D); CHECK(D.StopRequested && D.Pending==&S);
  UfsTimer(&D); CHECK(CompletedStatus==SRB_STATUS_TIMEOUT && !D.Pending);
  /* Timer callbacks only mark work; timeout polling and Stop start in the DPC. */
  Reset(); Ready();
  ReadRequest(); CHECK(UfsStartIo(&D,&S)); PerfClock+=10000000;
  Before=Completes; TickOnly();
  CHECK(D.Pending==&S && !D.StopRequested && DpcQueued && Completes==Before);
  RunDpcs(); CHECK(D.StopRequested && D.Pending==&S && Completes==Before);
  UfsTimer(&D); CHECK(CompletedStatus==SRB_STATUS_TIMEOUT && !D.Pending && !D.DmaQuarantined);
  /* A fatal interrupt injected halfway through the DPC copy cannot complete the read successfully. */
  Reset(); Ready(); ReadRequest(); CHECK(UfsStartIo(&D,&S));
  for(I=0;I<4096;I++) Dma[MTK_UFS_DATA_OFFSET+I]=(UCHAR)I;
  Finish(FALSE); Before=Completes; InjectFatalDuringCopy=TRUE;
  CHECK(InterruptOnly() && DpcQueued && Completes==Before);
  RunDpcs(); CHECK(!InjectFatalDuringCopy && Completes==Before+1 &&
                    CompletedStatus==SRB_STATUS_ERROR && !CompletedBytes && !D.Pending &&
                    D.Stage==UfsStopped && !D.DmaQuarantined && !D.Transport.Attached);
  /* StopAdapter may preempt the copy; the DPC retains SRB ownership and drains the stop. */
  Reset(); Ready(); ReadRequest(); CHECK(UfsStartIo(&D,&S));
  for(I=0;I<4096;I++) Dma[MTK_UFS_DATA_OFFSET+I]=(UCHAR)I;
  Finish(FALSE); Before=Completes; InjectStopDuringCopy=TRUE;
  CHECK(InterruptOnly()); RunDpcs();
  CHECK(!InjectStopDuringCopy && StopDuringCopyStatus==ScsiAdapterControlUnsuccessful &&
        D.Pending==&S && D.StopRequested && Completes==Before && TimerScheduled);
  UfsTimer(&D);
  CHECK(
        Completes==Before+1 && CompletedStatus==SRB_STATUS_ABORTED && !CompletedBytes &&
        !D.Pending && D.Stage==UfsStopped && !D.DmaQuarantined && !D.Transport.Attached);
  /* The completion claim rechecks a fatal ISR that arrives immediately before notification. */
  Reset(); Ready(); ReadRequest(); CHECK(UfsStartIo(&D,&S)); Finish(FALSE);
  Before=Completes; InjectFatalAcquireAt=AcquireCount+2;
  CHECK(InterruptOnly()); RunDpcs();
  CHECK(!InjectFatalAcquireAt && Completes==Before+1 && CompletedStatus==SRB_STATUS_ERROR &&
        !D.Pending && D.Stage==UfsStopped && !D.DmaQuarantined);
  /* Reentrant StartIo from completion is queued for a second DPC after owner state is released. */
  Reset(); Ready(); ReadRequest(); CHECK(UfsStartIo(&D,&S)); Second=S; Finish(FALSE);
  Before=Completes; ReenterOnComplete=TRUE;
  CHECK(Interrupt() && !ReenterOnComplete && ReentrantStartResult && D.Pending==&Second &&
        D.Transport.Active && Completes==Before+1 && DpcDispatchCount>=5);
  Finish(FALSE); CHECK(Interrupt() && Completes==Before+2 && !D.Pending);
  /* Actual WRITE(10) takes a bounded data snapshot; caller memory is never DMA. */
  BlockRequest(0x2a,100,1);
  CHECK(UfsStartIo(&D,&S) && D.Pending==&S && D.PendingWrite && S.SrbStatus==SRB_STATUS_PENDING);
  CHECK(Dma[MTK_UFS_COMMAND_OFFSET+1]==0x20 && Dma[3]==0x13);
  for(I=0;I<4096;I++) CHECK(Dma[MTK_UFS_DATA_OFFSET+I]==Data[I]);
  Dma[MTK_UFS_DATA_OFFSET]=0xa9; Finish(FALSE); CHECK(Interrupt() && CompletedStatus==SRB_STATUS_SUCCESS && CompletedBytes==4096);
  CHECK(Data[0]==0 && !D.Pending);
  Before=WriteCount; ReadRequest(); S.SrbFlags=SRB_FLAGS_DATA_OUT; S.Cdb[0]=0x42;
  CHECK(UfsStartIo(&D,&S) && !D.Pending && (CompletedStatus&SRB_STATUS_AUTOSENSE_VALID));
  CHECK(Sense[2]==5 && Sense[12]==0x24 && !CompletedBytes && WriteCount==Before);
  ReadRequest(); S.Lun=1; CHECK(UfsStartIo(&D,&S) && CompletedStatus==SRB_STATUS_NO_DEVICE && WriteCount==Before);
  ReadRequest(); S.DataBuffer=NULL; CHECK(UfsStartIo(&D,&S) && !D.Pending && WriteCount==Before);
  ReadRequest(); S.Cdb[0]=0xff; CHECK(UfsStartIo(&D,&S) && Sense[2]==5 && Sense[12]==0x20 && WriteCount==Before);
  /* A short transfer reports exact bytes; untouched tail is not copied. */
  ReadRequest(); CHECK(UfsStartIo(&D,&S)); RtlFillMemory(Dma+MTK_UFS_DATA_OFFSET,4096,0x45);
  Finish(FALSE); Dma[MTK_UFS_RESPONSE_OFFSET+1]=0x20; Dma[MTK_UFS_RESPONSE_OFFSET+14]=8;
  CHECK(Interrupt() && CompletedStatus==SRB_STATUS_DATA_OVERRUN && CompletedBytes==2048 && Data[2048]!=(UCHAR)0x45);
  /* Linux ufshcd_transfer_rsp_status: a residual without UNDERFLOW (devices
   * that set neither flag) is a short transfer, as classpnp's VPD INQUIRYs
   * with 0xFF allocation get right after the bus rescan. */
  ReadRequest(); S.CdbLength=6; RtlZeroMemory(S.Cdb,16); S.Cdb[0]=0x12; S.Cdb[1]=1; S.Cdb[2]=0xb0;
  S.Cdb[4]=0xff; S.DataTransferLength=0x100;   /* its ARM64 buffer is rounded up */
  CHECK(UfsStartIo(&D,&S) && D.PendingBytes==0xff && Dma[MTK_UFS_COMMAND_OFFSET+20]==0xff &&
        Dma[MTK_UFS_COMMAND_OFFSET+15]==0xff);
  Finish(FALSE); Dma[MTK_UFS_RESPONSE_OFFSET+15]=0xff-0x40;
  CHECK(Interrupt() && CompletedStatus==SRB_STATUS_DATA_OVERRUN && CompletedBytes==0x40 &&
        D.Stage==UfsReady && Reg[0x34/4]==1 && !D.Pending);
  /* READ CAPACITY(16) from ClassReadCapacity16 on ARM64: 32 bytes into a
   * rounded-up buffer. The whole reply is a success with its length. */
  ReadRequest(); S.CdbLength=16; RtlZeroMemory(S.Cdb,16); S.Cdb[0]=0x9e; S.Cdb[1]=0x10; S.Cdb[13]=32;
  S.DataTransferLength=0x80; Data[32]=0x7a;
  CHECK(UfsStartIo(&D,&S) && D.PendingBytes==32 && Dma[MTK_UFS_COMMAND_OFFSET+15]==32);
  Capacity(); Finish(FALSE);
  CHECK(Interrupt() && CompletedStatus==SRB_STATUS_SUCCESS && CompletedBytes==32 && Data[10]==0x10 &&
        Data[32]==0x7a && !D.Pending);
  /* A buffer below the allocation length bounds the command as well. */
  ReadRequest(); S.CdbLength=6; RtlZeroMemory(S.Cdb,16); S.Cdb[0]=0x12; S.Cdb[4]=0xff; S.DataTransferLength=36;
  CHECK(UfsStartIo(&D,&S) && D.PendingBytes==36 && Dma[MTK_UFS_COMMAND_OFFSET+20]==36 &&
        Dma[MTK_UFS_COMMAND_OFFSET+15]==36 && S.Cdb[4]==0xff);
  Finish(FALSE); CHECK(Interrupt() && CompletedStatus==SRB_STATUS_SUCCESS && CompletedBytes==36);
  /* A unit reset while a request hangs is unsupported, not BUSY; the request
   * stays the device's until HwResetBus. */
  ReadRequest(); CHECK(UfsStartIo(&D,&S)); Before=Completes;
  RtlZeroMemory(&Second,sizeof(Second)); Second.Function=SRB_FUNCTION_RESET_LOGICAL_UNIT;
  CHECK(UfsStartIo(&D,&Second) && Completes==Before+1 && CompletedStatus==SRB_STATUS_INVALID_REQUEST &&
        D.Pending==&S && D.Transport.Active);
  Finish(FALSE); CHECK(Interrupt() && CompletedStatus==SRB_STATUS_SUCCESS && CompletedBytes==4096 && !D.Pending);
  /* A failed OCS completes only that request (DID_ERROR, or DID_REQUEUE for
   * aborted/invalid); the host stays up for the next one. */
  ReadRequest(); CHECK(UfsStartIo(&D,&S)); Finish(FALSE); Dma[8]=5;
  CHECK(Interrupt() && CompletedStatus==SRB_STATUS_ERROR && !CompletedBytes &&
        D.Stage==UfsReady && Reg[0x34/4]==1 && !D.Transport.Faulted && !D.Pending);
  ReadRequest(); CHECK(UfsStartIo(&D,&S)); Finish(FALSE); Dma[8]=6;
  CHECK(Interrupt() && CompletedStatus==SRB_STATUS_BUSY && D.Stage==UfsReady && !D.Pending);
  ReadRequest(); CHECK(UfsStartIo(&D,&S)); Finish(FALSE); Dma[MTK_UFS_RESPONSE_OFFSET+3]++;
  CHECK(Interrupt() && CompletedStatus==SRB_STATUS_ERROR && D.Stage==UfsReady && !D.Pending);
  /* A UIC lane error is logged and the request completes; a DL PA_INIT
   * error needs a host reset and stops the host. */
  ReadRequest(); CHECK(UfsStartIo(&D,&S)); Finish(FALSE); Reg[0x20/4]|=4; Reg[0x38/4]=0x80000001;
  Before=D.Transport.UicErrors;
  CHECK(Interrupt() && CompletedStatus==SRB_STATUS_SUCCESS && CompletedBytes==4096 &&
        D.Stage==UfsReady && D.Transport.UicErrors==Before+1 && D.Transport.Uec[0]==0x80000001);
  /* DEVICE CHECK CONDITION returns sense, zero bytes, no stale bounce copy. */
  ReadRequest(); CHECK(UfsStartIo(&D,&S)); Finish(FALSE); Dma[MTK_UFS_RESPONSE_OFFSET+7]=2;
  Dma[MTK_UFS_RESPONSE_OFFSET+11]=20; Dma[MTK_UFS_RESPONSE_OFFSET+33]=18;
  Dma[MTK_UFS_RESPONSE_OFFSET+34]=0x70; Dma[MTK_UFS_RESPONSE_OFFSET+36]=3;
  CHECK(Interrupt() && !CompletedBytes && Sense[2]==3 && S.ScsiStatus==2 && (S.SrbStatus&SRB_STATUS_AUTOSENSE_VALID));
  /* MODE SENSE(6) goes to the device as MODE SENSE(10) with DBD (UFS has no
   * 6-byte form; Linux use_10_for_ms); the 6-byte header keeps the device's
   * write-protect flag and the pages follow it. */
  ReadRequest(); S.CdbLength=6; RtlZeroMemory(S.Cdb,16); S.Cdb[0]=0x1a; S.Cdb[2]=0x08; S.Cdb[4]=8; S.DataTransferLength=8;
  CHECK(UfsStartIo(&D,&S) && D.PendingModeSense6 && D.PendingBytes==12);
  CHECK(Dma[MTK_UFS_COMMAND_OFFSET+16]==0x5a && Dma[MTK_UFS_COMMAND_OFFSET+17]==0x08 &&
        Dma[MTK_UFS_COMMAND_OFFSET+18]==0x08 && Dma[MTK_UFS_COMMAND_OFFSET+23]==0 &&
        Dma[MTK_UFS_COMMAND_OFFSET+24]==12 && Dma[MTK_UFS_COMMAND_OFFSET+15]==12);
  Dma[MTK_UFS_DATA_OFFSET+1]=10; Dma[MTK_UFS_DATA_OFFSET+3]=0x80; Dma[MTK_UFS_DATA_OFFSET+7]=0;
  Dma[MTK_UFS_DATA_OFFSET+8]=0x08; Dma[MTK_UFS_DATA_OFFSET+9]=0x12; Dma[MTK_UFS_DATA_OFFSET+10]=0x04;
  Finish(FALSE);
  CHECK(Interrupt() && CompletedStatus==SRB_STATUS_SUCCESS && CompletedBytes==8 &&
        Data[0]==7 && Data[1]==0 && Data[2]==0x80 && Data[3]==0 &&
        Data[4]==0x08 && Data[5]==0x12 && Data[6]==0x04 && !D.Pending);
  /* Its allocation length, not the larger buffer, bounds the reply. */
  ReadRequest(); S.CdbLength=6; RtlZeroMemory(S.Cdb,16); S.Cdb[0]=0x1a; S.Cdb[2]=0x08; S.Cdb[4]=6; S.DataTransferLength=64;
  RtlFillMemory(Data,64,0x7a);
  CHECK(UfsStartIo(&D,&S) && D.PendingModeSense6 && D.PendingBytes==10 && Dma[MTK_UFS_COMMAND_OFFSET+24]==10);
  Dma[MTK_UFS_DATA_OFFSET+1]=26; Dma[MTK_UFS_DATA_OFFSET+8]=0x08; Dma[MTK_UFS_DATA_OFFSET+9]=0x12; Finish(FALSE);
  CHECK(Interrupt() && CompletedStatus==SRB_STATUS_SUCCESS && CompletedBytes==6 && Data[0]==23 &&
        Data[4]==0x08 && Data[5]==0x12 && Data[6]==0x7a);
  /* A reply without a full 8-byte header fails the command, not the host. */
  ReadRequest(); S.CdbLength=6; RtlZeroMemory(S.Cdb,16); S.Cdb[0]=0x1a; S.Cdb[4]=8; S.DataTransferLength=8;
  CHECK(UfsStartIo(&D,&S)); Finish(FALSE); Dma[MTK_UFS_RESPONSE_OFFSET+1]=0x20; Dma[MTK_UFS_RESPONSE_OFFSET+15]=6;
  CHECK(Interrupt() && CompletedStatus==SRB_STATUS_ERROR && !CompletedBytes && D.Stage==UfsReady);
  /* MODE SENSE(10) from the class driver: DBD set and LLBAA cleared as
   * scsi_mode_sense does for UFS (set_dbd_for_ms); the rest is unchanged. */
  ReadRequest(); S.CdbLength=10; RtlZeroMemory(S.Cdb,16); S.Cdb[0]=0x5a; S.Cdb[1]=0x10; S.Cdb[2]=0x3f;
  S.Cdb[3]=0x00; S.Cdb[8]=0xc0; S.DataTransferLength=0xc0;
  CHECK(UfsStartIo(&D,&S) && !D.PendingModeSense6 && D.PendingBytes==0xc0 && D.PendingCdb[1]==0x08 &&
        S.Cdb[1]==0x10);
  CHECK(Dma[MTK_UFS_COMMAND_OFFSET+16]==0x5a && Dma[MTK_UFS_COMMAND_OFFSET+17]==0x08 &&
        Dma[MTK_UFS_COMMAND_OFFSET+18]==0x3f && Dma[MTK_UFS_COMMAND_OFFSET+24]==0xc0);
  Dma[MTK_UFS_DATA_OFFSET+1]=6; Finish(FALSE);
  CHECK(Interrupt() && CompletedStatus==SRB_STATUS_SUCCESS && CompletedBytes==0xc0 && !D.Pending);
  ReadRequest(); S.CdbLength=12; RtlZeroMemory(S.Cdb,16); S.Cdb[0]=0xa0; S.Cdb[9]=16; S.DataTransferLength=16;
  Before=WriteCount; CHECK(UfsStartIo(&D,&S) && CompletedBytes==16 && Data[3]==8 && Data[9]==0 && WriteCount==Before);
  ReadRequest(); S.CdbLength=12; RtlZeroMemory(S.Cdb,16); S.Cdb[0]=0xa0; S.Cdb[9]=16; S.DataTransferLength=64;
  CHECK(UfsStartIo(&D,&S) && CompletedStatus==SRB_STATUS_SUCCESS && CompletedBytes==16 && Data[3]==8);
  /* FLUSH becomes a real non-IMMED SYNCHRONIZE CACHE; completion waits for reply. */
  ReadRequest(); S.Function=SRB_FUNCTION_FLUSH; S.DataTransferLength=0; S.SrbFlags=0;
  Before=Completes; CHECK(UfsStartIo(&D,&S) && D.Pending==&S && Completes==Before);
  CHECK(Dma[MTK_UFS_COMMAND_OFFSET+16]==0x35 && !Dma[MTK_UFS_COMMAND_OFFSET+1]);
  Finish(FALSE); CHECK(Interrupt() && CompletedStatus==SRB_STATUS_SUCCESS && !CompletedBytes &&
                       D.Stage==UfsReady && Reg[0x34/4]==1 && !D.PendingShutdown &&
                       Reg[0x90/4]!=0x17); /* no Hibernate8: the only UIC commands are Ready's DME_GETs */
  /* Idle stop/restart preserves link, clears all old DMA bases, then NOP/capacity revalidates. */
  CHECK(Control(ScsiStopAdapter,NULL)==ScsiAdapterControlSuccess && D.Restartable && Reg[0x34/4]==1 && !Reg[0x50/4]);
  CHECK(!D.TimerArmed && Control(ScsiStopAdapter,NULL)==ScsiAdapterControlSuccess && D.Restartable);
  CHECK(Control(ScsiRestartAdapter,NULL)==ScsiAdapterControlSuccess && D.Stage==UfsNop);
  Finish(TRUE); CHECK(Interrupt()); Capacity(); Finish(FALSE); CHECK(Interrupt() && D.Stage==UfsReady);
  /* Stop/restart is allowed only while every inherited HCI gate remains live. */
  for(I=0;I<13;I++) {
    Reset(); Ready();
    CHECK(Control(ScsiStopAdapter,NULL)==ScsiAdapterControlSuccess && D.Restartable);
    RtlFillMemory(Dma,MTK_UFS_DMA_BYTES,0x5a);
    switch(I) {
    case 0: Reg[0x34/4]=0; break;                 /* HCE lost */
    case 1: Reg[0x30/4]=7; break;                 /* HCS not ready */
    case 2: Reg[0]=MAXULONG; break;                /* powered-off/all-ones read */
    case 3: Reg[0x58/4]=1; break;                 /* UTRL doorbell */
    case 4: Reg[0x78/4]=1; break;                 /* UTMRL doorbell */
    case 5: Reg[0x60/4]=1; break;                 /* UTRL run/stop */
    case 6: Reg[0x80/4]=1; break;                 /* UTMRL run/stop */
    case 7: Reg[0x50/4]=1; break;                 /* UTRL base low */
    case 8: Reg[0x54/4]=1; break;                 /* UTRL base high */
    case 9: Reg[0x70/4]=1; break;                 /* UTMRL base low */
    case 10: Reg[0x74/4]=1; break;                /* UTMRL base high */
    case 11: Reg[0x20/4]=MTK_UFS_ERROR_INTERRUPTS; break; /* IS error */
    default: Reg[0x24/4]=1; break;                /* IE still enabled */
    }
    Before=WriteCount;
    CHECK(Control(ScsiRestartAdapter,NULL)==ScsiAdapterControlSuccess);
    CHECK(WriteCount==Before && DmaHasValue(0x5a));
    CHECK(D.Stage==UfsStopped && !D.Restartable && !D.Transport.Attached &&
          !D.Transport.Active && !D.DmaQuarantined);
    CHECK(Control(ScsiRestartAdapter,NULL)==ScsiAdapterControlUnsuccessful &&
          WriteCount==Before && DmaHasValue(0x5a));
  }
  /* Active Stop aborts once, stops DMA, and leaves the caller's read buffer intact. */
  Reset(); Ready(); ReadRequest(); CHECK(UfsStartIo(&D,&S) && D.Pending==&S);
  Before=Completes; SaveDmaPrefix();
  CHECK(ControlOnly(ScsiStopAdapter,NULL)==ScsiAdapterControlUnsuccessful);
  CHECK(Completes==Before && D.Pending==&S && D.StopRequested && D.DmaQuarantined &&
        Reg[0x34/4] && DpcQueued);
  RunDpcs(); CHECK(!Reg[0x34/4] && D.Pending==&S && Completes==Before);
  UfsTimer(&D);
  CHECK(Completes==Before+1 && CompletedStatus==SRB_STATUS_ABORTED && !CompletedBytes);
  CHECK(!D.Pending && D.Stage==UfsStopped && !D.Transport.Attached && !D.Transport.Active &&
        !D.DmaQuarantined && !D.Restartable && DmaPrefixUnchanged() && !D.TimerArmed &&
        !TimerScheduled && TimerCancelCount>=1);
  Before=Completes; TickOnly(); CHECK(!DpcQueued && Completes==Before);
  for(I=0;I<4096;I++) CHECK(Data[I]==0x7a);
  CHECK(Control(ScsiRestartAdapter,NULL)==ScsiAdapterControlUnsuccessful);
  Second=S; WritesBefore=WriteCount; Before=Completes;
  CHECK(UfsStartIo(&D,&Second) && CompletedStatus==SRB_STATUS_NO_DEVICE &&
        Completes==Before+1 && WriteCount==WritesBefore && DmaPrefixUnchanged());
  for(I=0;I<4096;I++) CHECK(Data[I]==0x7a);
  /* An un-stoppable active HCI quarantines DMA and cannot be restarted or reused. */
  Reset(); Ready(); ReadRequest(); CHECK(UfsStartIo(&D,&S) && D.Pending==&S);
  SaveDmaPrefix(); HceStuck=TRUE; Before=Completes;
  CHECK(Control(ScsiStopAdapter,NULL)==ScsiAdapterControlUnsuccessful);
  CHECK(Completes==Before && D.Pending==&S && D.StopAttempts==1);
  for(I=0;I<99;I++) UfsTimer(&D);
  CHECK(Completes==Before+1 && CompletedStatus==SRB_STATUS_ERROR && !CompletedBytes);
  CHECK(D.DmaQuarantined && D.Transport.Attached && D.Transport.Active && D.Transport.Faulted &&
        D.Stage==UfsStopped && !D.Restartable && D.StopAttempts==100 && !Stalls &&
        D.LastHce==1 && DmaPrefixUnchanged());
  for(I=0;I<4096;I++) CHECK(Data[I]==0x7a);
  WritesBefore=WriteCount;
  CHECK(Control(ScsiRestartAdapter,NULL)==ScsiAdapterControlUnsuccessful && WriteCount==WritesBefore);
  Second=S; Before=Completes;
  CHECK(UfsStartIo(&D,&Second) && CompletedStatus==SRB_STATUS_NO_DEVICE &&
        Completes==Before+1 && WriteCount==WritesBefore && DmaPrefixUnchanged());
  Reset(); Ready();
  /* Time-out stops DMA before completing once; later ISR/timer cannot reuse it. */
  ReadRequest(); CHECK(UfsStartIo(&D,&S)); PerfClock+=10000000; UfsTimer(&D);
  CHECK(D.StopRequested && D.Pending==&S && !Completes);
  UfsTimer(&D);
  CHECK(D.Stage==UfsStopped && CompletedStatus==SRB_STATUS_TIMEOUT && !D.Pending && !Reg[0x34/4]);
  Before=Completes; UfsTimer(&D); CHECK(!Interrupt() && Completes==Before && !Initialize());
  Reset(); Ready(); ReadRequest(); CHECK(UfsStartIo(&D,&S)); HceStuck=TRUE; PerfClock+=10000000; UfsTimer(&D);
  CHECK(D.DmaQuarantined && D.Transport.Attached && D.StopAttempts==1 && !Completes);
  for(I=0;I<99;I++) UfsTimer(&D);
  CHECK(D.StopPermanent && D.StopAttempts==100 && CompletedStatus==SRB_STATUS_ERROR);
  Before=WriteCount; ReadRequest(); CHECK(UfsStartIo(&D,&S) && CompletedStatus==SRB_STATUS_NO_DEVICE && WriteCount==Before);
  CHECK(Control(ScsiRestartAdapter,NULL)==ScsiAdapterControlUnsuccessful);
  /* A stopped controller acknowledges only owned pending status and does not queue service. */
  DpcDispatchCount=Before=0; Reg[0x20/4]=1;
  CHECK(InterruptOnly() && !DpcQueued && DpcDispatchCount==Before);
  CHECK(!InterruptOnly() && !DpcQueued);
  /* All-ones ISR status is not claimed; the DPC later detects inaccessible owned MMIO and stops. */
  Reset(); Ready(); Reg[0x20/4]=MAXULONG;
  CHECK(!InterruptOnly() && !DpcQueued && !D.StopRequested);
  QueueWork(UFS_DPC_WORK_TIMER); CHECK(DpcQueued && !D.StopRequested); RunDpcs();
  CHECK(D.Stage==UfsStopped && D.StopRequested && D.DmaQuarantined && D.Transport.StopInProgress);
  UfsTimer(&D);
  CHECK(!D.StopRequested && !D.DmaQuarantined &&
        !Reg[0x34/4] && !Reg[0x24/4] && LinkDownCount==1);
  /* Failure to mask IE is bounded and quarantines DMA instead of leaving a hot level source. */
  Reset(); Ready(); ReadRequest(); CHECK(UfsStartIo(&D,&S)); SaveDmaPrefix(); IeStuck=TRUE; Reg[0x20/4]=1;
  Before=Completes; CHECK(InterruptOnly() && DpcQueued); RunDpcs();
  CHECK(D.StopRequested && D.DmaQuarantined && D.Pending==&S && !Completes);
  for(I=0;I<100 && !D.StopPermanent;I++) UfsTimer(&D);
  CHECK(D.StopPermanent && D.StopAttempts==UFS_STOP_RETRY_MAX && D.DmaQuarantined &&
        D.Transport.Attached && D.Pending==NULL && Completes==Before+1 &&
        CompletedStatus==SRB_STATUS_ERROR && Reg[0x24/4]==MTK_UFS_INTERRUPTS &&
        D.LastIe==MTK_UFS_INTERRUPTS && DmaPrefixUnchanged());
  Before=WriteCount; CHECK(Control(ScsiRestartAdapter,NULL)==ScsiAdapterControlUnsuccessful &&
                            WriteCount==Before);
  Reset(); Ready(); Reg[0x20/4]=1<<16; CHECK(Interrupt() && D.Stage==UfsStopped && !Reg[0x34/4] && D.StopRequested);
  UfsTimer(&D); CHECK(!D.StopRequested && !D.DmaQuarantined);
  Reset(); Ready(); ReadRequest(); CHECK(UfsStartIo(&D,&S));
  CHECK(!UfsReset(&D,0)); RunDpcs(); CHECK(D.StopRequested && !Completes);
  UfsTimer(&D); CHECK(CompletedStatus==SRB_STATUS_BUS_RESET && !D.Pending);
  /* Capacity mismatch must never expose the disk. */
  Reset(); CHECK(Find()==SP_RETURN_FOUND && Initialize()); Finish(TRUE); CHECK(Interrupt());
  Capacity(); Dma[MTK_UFS_DATA_OFFSET+7]^=1; Finish(FALSE); CHECK(Interrupt() && D.Stage==UfsStopped);
  /* A bounded UNIT ATTENTION retry is issued as another read-only command. */
  Reset(); CHECK(Find()==SP_RETURN_FOUND && Initialize()); Finish(TRUE); CHECK(Interrupt());
  Finish(FALSE); Dma[MTK_UFS_RESPONSE_OFFSET+7]=2; Dma[MTK_UFS_RESPONSE_OFFSET+11]=20;
  Dma[MTK_UFS_RESPONSE_OFFSET+33]=18; Dma[MTK_UFS_RESPONSE_OFFSET+34]=0x70; Dma[MTK_UFS_RESPONSE_OFFSET+36]=6;
  CHECK(Interrupt() && D.Stage==UfsCapacity && D.CapacityAttempts==2 && D.Transport.Active);
  Capacity(); Finish(FALSE); CHECK(Interrupt() && D.Stage==UfsReady);
  /* SHUTDOWN flushes LU2, powers down only the device WLUN, enters Hibern8,
   * validates the tablet link probe, then stops HCE before completing once. */
  Reset(); Ready(); Before=Completes; ShutdownToHibernate8();
  Reg[0x20/4]|=1U<<10; Reg[0x98/4]=0; Reg[0x22c8/4]=0x20000000;
  UfsTimer(&D); CHECK(D.Pending==&S && D.ShutdownPhase==UfsShutdownHibernate8 &&
                      Completes==Before && Reg[0x34/4]==1);
  Reg[0x22c8/4]=0x30000000; UfsTimer(&D);
  CHECK(Completes==Before && D.Pending==&S && D.StopRequested && !Reg[0x34/4]);
  UfsTimer(&D);
  CHECK(Completes==Before+1 && CompletedStatus==SRB_STATUS_SUCCESS && !CompletedBytes &&
        !D.Pending && !D.PendingShutdown && D.Stage==UfsStopped && !Reg[0x34/4] &&
        !Reg[0x24/4] && !Reg[0x58/4] && !Reg[0x78/4] &&
        !Reg[0x50/4] && !Reg[0x54/4] && !Reg[0x70/4] && !Reg[0x74/4] && !D.DmaQuarantined);
  Before=Completes; CHECK(!Interrupt()); UfsTimer(&D); CHECK(Completes==Before);
  /* A failed cache flush or device-WLUN powerdown stops the controller and
   * returns device sense exactly once; it never begins Hibern8. */
  for(I=0;I<2;I++) {
    Reset(); Ready(); Before=Completes;
    ReadRequest(); S.Function=SRB_FUNCTION_SHUTDOWN; S.DataTransferLength=0; S.SrbFlags=0;
    CHECK(UfsStartIo(&D,&S) && D.Pending==&S);
    if(I==1) { Finish(FALSE); CHECK(Interrupt() && D.Transport.Slot[0].Lun==MTK_UFS_DEVICE_WLUN); }
    Finish(FALSE); Dma[MTK_UFS_RESPONSE_OFFSET+7]=2;
    Dma[MTK_UFS_RESPONSE_OFFSET+11]=20; Dma[MTK_UFS_RESPONSE_OFFSET+33]=18;
    Dma[MTK_UFS_RESPONSE_OFFSET+34]=0x70; Dma[MTK_UFS_RESPONSE_OFFSET+36]=3;
    CHECK(Interrupt() && Completes==Before && D.Pending==&S && D.StopRequested &&
          (S.SrbStatus==SRB_STATUS_PENDING));
    UfsTimer(&D);
    CHECK(Completes==Before+1 && CompletedStatus==(SRB_STATUS_ERROR|SRB_STATUS_AUTOSENSE_VALID) &&
          !D.Pending && D.Stage==UfsStopped && !D.DmaQuarantined && !Reg[0x34/4] &&
          !D.Transport.UicPending && Reg[0x90/4]!=0x17 && Sense[2]==3);
    Before=Completes; UfsTimer(&D); CHECK(Completes==Before);
  }
  /* A stuck HCE after a SHUTDOWN sense result keeps autosense and SCSI status. */
  Reset(); Ready(); Before=Completes; ReadRequest(); S.Function=SRB_FUNCTION_SHUTDOWN;
  S.DataTransferLength=0; S.SrbFlags=0; HceStuck=TRUE;
  CHECK(UfsStartIo(&D,&S) && D.Pending==&S);
  Finish(FALSE); Dma[MTK_UFS_RESPONSE_OFFSET+7]=2; Dma[MTK_UFS_RESPONSE_OFFSET+11]=20;
  Dma[MTK_UFS_RESPONSE_OFFSET+33]=18; Dma[MTK_UFS_RESPONSE_OFFSET+34]=0x70; Dma[MTK_UFS_RESPONSE_OFFSET+36]=3;
  CHECK(Interrupt() && D.Pending==&S && D.StopRequested && !Completes);
  for(I=0;I<100;I++) UfsTimer(&D);
  CHECK(Completes==Before+1 && CompletedStatus==(SRB_STATUS_ERROR|SRB_STATUS_AUTOSENSE_VALID) &&
        S.ScsiStatus==2 && Sense[2]==3 && !D.Pending && D.StopPermanent && D.DmaQuarantined);
  /* Invalid UIC completion and a link probe that never reaches Hibern8 both
   * fail the shutdown without exposing a false successful power transition. */
  Reset(); Ready(); Before=Completes; ShutdownToHibernate8();
  Reg[0x20/4]|=1U<<10; Reg[0x98/4]=1; UfsTimer(&D);
  CHECK(Completes==Before && D.StopRequested);
  UfsTimer(&D);
  CHECK(Completes==Before+1 && CompletedStatus==SRB_STATUS_ERROR && D.Stage==UfsStopped && !D.DmaQuarantined);
  Reset(); Ready(); Before=Completes; ShutdownToHibernate8();
  Reg[0x20/4]|=1U<<10; Reg[0x98/4]=0; Reg[0x22c8/4]=0;
  UfsTimer(&D); CHECK(Completes==Before);
  PerfClock+=UFS_HIBERN8_TIMEOUT_100NS; UfsTimer(&D);
  CHECK(Completes==Before && D.StopRequested);
  UfsTimer(&D);
  CHECK(Completes==Before+1 && CompletedStatus==SRB_STATUS_TIMEOUT && D.Stage==UfsStopped && !D.DmaQuarantined);
  /* If HCE will not stop after the link transition, report failure and keep
   * the attached DMA transport quarantined for the adapter lifetime. */
  Reset(); Ready(); Before=Completes; ShutdownToHibernate8();
  Reg[0x20/4]|=1U<<10; Reg[0x98/4]=0; Reg[0x22c8/4]=0x30000000; HceStuck=TRUE;
  UfsTimer(&D);
  CHECK(Completes==Before && D.StopRequested && D.StopAttempts==1);
  for(I=0;I<99;I++) UfsTimer(&D);
  CHECK(Completes==Before+1 && CompletedStatus==SRB_STATUS_ERROR && D.DmaQuarantined &&
        D.Transport.Attached && D.Transport.Faulted && D.Stage==UfsStopped && D.StopAttempts==100 && !Stalls);
  Before=Completes; UfsTimer(&D); CHECK(Completes==Before && !Initialize());
  /* A device write error does not copy DMA data into the write source. */
  Reset(); Ready(); BlockRequest(0x2a,100,1);
  CHECK(UfsStartIo(&D,&S)); Finish(FALSE); Dma[MTK_UFS_RESPONSE_OFFSET+7]=2;
  CHECK(Interrupt() && CompletedStatus==SRB_STATUS_ERROR && !CompletedBytes && Data[0]==0x7a);
  CheckIdleRestart();
  CheckInterruptLine();
  CheckPowerStopFlush();
  CheckPowerEndpoint(); CheckPowerPrepareFlush();
  CheckAndroidProtection();
  CheckGptView();
  CheckDirectIo();
  CheckQueuedIo();
  CheckDump();
  CheckHibernationHost();
  /* MtkInit: initialization events reach the registry from one PASSIVE
   * worker, outside the interrupt lock and the DPC. */
  Reset(); Ready();
  CHECK(WorkerInits==1 && WorkQueued==1 && SavedWork==UfsRecordWork && D.RecordQueued==1 && !InitWrites);
  RunWork();
  /* The link read at Ready went out with it as MtkIo. */
  CHECK(InitAllocs==1 && InitWrites==1 && !D.RecordQueued && !D.RecordDirty && RegistryFrees==3 &&
        IoWrites==1 && LastIo.LinkRead==0x1ff && !D.IoDirty);
  CHECK(LastInit.Version==1 && LastInit.Writes==1 && LastInit.Count>=5 && !LastInit.Busy && !LastInit.NoDevice);
  CHECK(LastInit.Notes[(LastInit.Count-1)%UFS_NOTE_SLOTS].Stage==UfsReady &&
        LastInit.Notes[(LastInit.Count-1)%UFS_NOTE_SLOTS].Value==MTK_UFS_USER_BYTES/MTK_UFS_BLOCK_BYTES-1);
  CHECK(LastInit.Regs[0]==Reg[0] && LastInit.Regs[1]==0x210 && LastInit.Regs[6]==1);
  /* Later events queue the worker again; nothing is written while it is queued. */
  UfsReset(&D,0); RunDpcs();
  CHECK(D.StopRequested || D.Stage==UfsStopped);
  CHECK(WorkQueued==2 && SavedWork==UfsRecordWork); RunWork();
  CHECK(InitWrites==2 && LastInit.Writes==2 && LastInit.Count>=7);
  /* An attach refused for a stale list base is recorded with the registers it saw. */
  Reset(); CHECK(Find()==SP_RETURN_FOUND); Reg[0x50/4]=0x1000;
  CHECK(!Initialize() && D.Stage==UfsStopped && !D.Transport.Attached && LinkDownCount==1);
  CHECK(WorkQueued==1); RunWork();
  CHECK(InitWrites==1 && LastInit.Regs[12]==0x1000 && LastInit.Regs[6]==1);
  { ULONG N,Found=0;
    for(N=0;N<LastInit.Count && N<UFS_NOTE_SLOTS;N++)
      if(LastInit.Notes[N].Status==MtkUfsIoNotReady && LastInit.Notes[N].Stage==UfsStarting) Found++;
    CHECK(Found==1); }
  /* Requests refused before Ready are counted, not noted one by one. */
  Reset(); CHECK(Find()==SP_RETURN_FOUND && UfsInitialize(&D)); ReadRequest();
  CHECK(UfsStartIo(&D,&S) && CompletedStatus==SRB_STATUS_BUSY && D.Record.Busy==1 && !D.Record.NoDevice);
  return Failure;
}
