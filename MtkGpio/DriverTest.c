/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Execute production Driver.c ARM64 callbacks with WDF/GpioClx/ACPI/MMIO mocks.
 */
#include <ntddk.h>
ULONG TestReadRegister(PULONG Address);
VOID TestWriteRegister(PULONG Address,ULONG Value);
PVOID TestMap(PHYSICAL_ADDRESS Address,SIZE_T Length,ULONG Flags);
VOID TestUnmap(PVOID Base,SIZE_T Length);
VOID TestInitializeMutex(PKMUTEX Mutex,ULONG Level);
NTSTATUS TestWaitForSingleObject(PVOID Object,KWAIT_REASON Reason,KPROCESSOR_MODE Mode,
    BOOLEAN Alertable,PLARGE_INTEGER Timeout);
LONG TestReleaseMutex(PKMUTEX Mutex,BOOLEAN Wait);
LONG TestInterlockedCompareExchange(volatile LONG *Target,LONG Exchange,LONG Compare);
LONG TestInterlockedExchange(volatile LONG *Target,LONG Value);
LONG TestInterlockedIncrement(volatile LONG *Target);
LONG TestInterlockedDecrement(volatile LONG *Target);
VOID TestStallProcessor(ULONG Microseconds);
KIRQL TestCurrentIrql(void);
VOID TestInitializeSpinLock(PKSPIN_LOCK Lock);
VOID TestAcquireSpinLock(PKSPIN_LOCK Lock,PKIRQL OldIrql);
VOID TestReleaseSpinLock(PKSPIN_LOCK Lock,KIRQL OldIrql);
VOID TestEnterCriticalRegion(VOID);
VOID TestLeaveCriticalRegion(VOID);
VOID TestInitializeRundownProtection(PEX_RUNDOWN_REF Ref);
BOOLEAN TestAcquireRundownProtection(PEX_RUNDOWN_REF Ref);
VOID TestReleaseRundownProtection(PEX_RUNDOWN_REF Ref);
VOID TestWaitForRundownProtectionRelease(PEX_RUNDOWN_REF Ref);
VOID TestReInitializeRundownProtection(PEX_RUNDOWN_REF Ref);
NTSTATUS TestWriteRegistry(ULONG RelativeTo,PCWSTR Path,PCWSTR ValueName,ULONG ValueType,PVOID ValueData,ULONG ValueLength);
#undef RtlWriteRegistryValue
#define RtlWriteRegistryValue TestWriteRegistry
#undef KeGetCurrentIrql
#undef KeInitializeSpinLock
#undef KeAcquireSpinLock
#undef KeReleaseSpinLock
#define KeGetCurrentIrql TestCurrentIrql
#define KeInitializeSpinLock TestInitializeSpinLock
#define KeAcquireSpinLock TestAcquireSpinLock
#define KeReleaseSpinLock TestReleaseSpinLock
#define KeEnterCriticalRegion TestEnterCriticalRegion
#define KeLeaveCriticalRegion TestLeaveCriticalRegion
#define ExInitializeRundownProtection TestInitializeRundownProtection
#define ExAcquireRundownProtection TestAcquireRundownProtection
#define ExReleaseRundownProtection TestReleaseRundownProtection
#define ExWaitForRundownProtectionRelease TestWaitForRundownProtectionRelease
#define ExReInitializeRundownProtection TestReInitializeRundownProtection
#undef InterlockedCompareExchange
#undef InterlockedExchange
#undef InterlockedIncrement
#undef InterlockedDecrement
#undef KeStallExecutionProcessor
#define InterlockedCompareExchange TestInterlockedCompareExchange
#define InterlockedExchange TestInterlockedExchange
#define InterlockedIncrement TestInterlockedIncrement
#define InterlockedDecrement TestInterlockedDecrement
#define KeStallExecutionProcessor TestStallProcessor
#undef KeInitializeMutex
#undef KeWaitForSingleObject
#undef KeReleaseMutex
#define KeInitializeMutex TestInitializeMutex
#define KeWaitForSingleObject TestWaitForSingleObject
#define KeReleaseMutex TestReleaseMutex
#undef READ_REGISTER_ULONG
#undef WRITE_REGISTER_ULONG
#define READ_REGISTER_ULONG TestReadRegister
#define WRITE_REGISTER_ULONG TestWriteRegister
#define MmMapIoSpaceEx TestMap
#define MmUnmapIoSpace TestUnmap
static ULONG MockT70Debug(ULONG Component, ULONG Level, PCSTR Format, ...) {
    (void)Component; (void)Level; (void)Format;
    return 0;
}
#define DbgPrintEx MockT70Debug
#include "Driver.c"
#undef DbgPrintEx
static unsigned Failure,Checks,LockDepth,LockMask,LockCalls,InterfaceMutexDepth,Maps,Unmaps,MapFailure,AcpiVariant,Ioctls;
static unsigned MutexInitialized,ConfigurationMutexDepth,ConfigurationMutexAcquires;
static unsigned SpinDepth,FrameworkReferences,StopRemoveCalls,AddFailure,QueryCalls,DeviceInterfaceCalls;
static BOOLEAN Stoppable,HardwareAccessible;
static ULONG CheckOutputBit,ExpectedOutput;
static PFN_WDFDEVICE_WDM_IRP_PREPROCESS Preprocess,PreprocessSlot[IRP_MJ_MAXIMUM_FUNCTION+1];
static ULONG PreprocessMinorCount[IRP_MJ_MAXIMUM_FUNCTION+1];
static UCHAR PreprocessMinor[IRP_MJ_MAXIMUM_FUNCTION+1];
static unsigned PreprocessCalls,DispatchCalls,DrainDirqlOnStall,Stalls,PnpStateMask,PnpStateCalls;
static PFN_WDF_DEVICE_PNP_STATE_CHANGE_NOTIFICATION PnpStateCallback;
static KIRQL CurrentIrql,BankIrql[MG_BANKS];
static MG_INTERFACE_CONTEXT Lna;
static MTK_GPS_LNA_INTERFACE LnaInterface;
static MTK_HEADSET_PINS_INTERFACE HeadsetInterface;
static MTK_CONN_PINS_INTERFACE ConnPinsInterface;
static MTK_PMIC_IRQ_GATE_INTERFACE PmicGateInterface;
static MG_DEVICE *PublishedController;
static LONG PublishedRemoval;
static unsigned CriticalDepth,PmicRundownRefs,PmicDrainsWithCaller;
static BOOLEAN PmicRundownInitialized,PmicRundownClosed;
static BOOLEAN DetachOnPmicRelease,CompletePmicCallOnDrain;
static enum { PmicNoRace, PmicDisableBeforeBank, PmicCloseBeforeBank } PmicBankRace;
static unsigned PmicBankRaceOperations;
static ULONGLONG PmicTokenAtUnlock,PmicGenerationAtUnlock;
static unsigned RawCount,TranslatedCount;
static NTSTATUS AcpiStatus;
static const UCHAR *AeiResource;
static USHORT AeiResourceBytes;
static unsigned AeiIoctls;
static MG_DEVICE Device;
static MG_DIAG_TIMER_CONTEXT TimerContext;
static PFN_WDF_TIMER TimerCallback;
static unsigned TimerCreates,TimerStarts,TimerStops,DiagWrites;
static LONGLONG TimerDue;
static BOOLEAN TimerArmed,InTimerCallback;
static NTSTATUS TimerCreateStatus;
static MG_DIAG_RECORD LastDiag;
static CM_PARTIAL_RESOURCE_DESCRIPTOR RawResources[MG_SPACES+MG_BANKS],TranslatedResources[MG_SPACES+MG_BANKS];
static WDFFUNC Table[WdfFunctionTableNumEntries];
const WDFFUNC *WdfFunctions=Table;
PWDF_DRIVER_GLOBALS WdfDriverGlobals;
BOOLEAN WdfClientVersionHigherThanFramework;
ULONG WdfStructureCount;
WDF_STRUCT_INFO WdfStructures;
PGPIO_CLX_EXPORTED_INTERFACES GpioClxExportedInterfaces[GPIO_CLX_TOTAL_EXPORTS];
#define CHECK(X) do { Checks++; if (!(X) && !Failure) Failure=__LINE__; } while (0)
#include "TestMmio.h"
#pragma function(memcpy,memset)
void *memcpy(void *To,const void *From,size_t N) {
  volatile UCHAR *A=To; const volatile UCHAR *B=From; while (N--) *A++=*B++; return To;
}
void *memset(void *To,int V,size_t N) {
  volatile UCHAR *A=To; while (N--) *A++=(UCHAR)V; return To;
}
static BOOLEAN SameText(PCWSTR A,PCWSTR B) {
  if (!A || !B) return FALSE;
  while (*A && *A==*B) { A++; B++; }
  return *A==*B;
}
/* The record is written whole, at PASSIVE_LEVEL, outside every lock and gate. */
NTSTATUS TestWriteRegistry(ULONG RelativeTo,PCWSTR Path,PCWSTR ValueName,ULONG ValueType,PVOID ValueData,ULONG ValueLength) {
  CHECK(RelativeTo==RTL_REGISTRY_SERVICES && SameText(Path,L"MtkGpio") && SameText(ValueName,L"MtkGpioDiag"));
  CHECK(ValueType==REG_BINARY && ValueData && ValueLength==sizeof(MG_DIAG_RECORD) && CurrentIrql==PASSIVE_LEVEL);
  CHECK(!LockDepth && !SpinDepth && !InterfaceMutexDepth && !ConfigurationMutexDepth && !Device.ActiveDirql);
  if (ValueData && ValueLength==sizeof(LastDiag)) memcpy(&LastDiag,ValueData,sizeof(LastDiag));
  DiagWrites++;
  return STATUS_SUCCESS;
}
static NTSTATUS TimerCreate(PWDF_DRIVER_GLOBALS G,PWDF_TIMER_CONFIG Config,PWDF_OBJECT_ATTRIBUTES Attributes,WDFTIMER *Timer) {
  UNREFERENCED_PARAMETER(G);
  CHECK(CurrentIrql==PASSIVE_LEVEL && Config && Attributes && Timer);
  CHECK(Config->EvtTimerFunc==MgDiagTimer && Config->Period==0 && !Config->AutomaticSerialization);
  CHECK(Attributes->ParentObject==(WDFOBJECT)7 && Attributes->ExecutionLevel==WdfExecutionLevelPassive &&
        Attributes->ContextTypeInfo && Attributes->ContextTypeInfo->ContextSize==sizeof(TimerContext));
  TimerCreates++;
  if (!NT_SUCCESS(TimerCreateStatus)) return TimerCreateStatus;
  memset(&TimerContext,0,sizeof(TimerContext)); TimerCallback=Config->EvtTimerFunc;
  *Timer=(WDFTIMER)11; return STATUS_SUCCESS;
}
static BOOLEAN TimerStart(PWDF_DRIVER_GLOBALS G,WDFTIMER Timer,LONGLONG Due) {
  BOOLEAN Was=TimerArmed; UNREFERENCED_PARAMETER(G);
  CHECK(Timer==(WDFTIMER)11 && Due<0 && CurrentIrql==PASSIVE_LEVEL);
  TimerStarts++; TimerDue=Due; TimerArmed=TRUE; return Was;
}
static BOOLEAN TimerStop(PWDF_DRIVER_GLOBALS G,WDFTIMER Timer,BOOLEAN Wait) {
  BOOLEAN Was=TimerArmed; UNREFERENCED_PARAMETER(G);
  /* Waiting stop: PASSIVE_LEVEL, never from the callback, no spin lock or fast mutex held. */
  CHECK(Timer==(WDFTIMER)11 && Wait && CurrentIrql==PASSIVE_LEVEL && !InTimerCallback &&
        !LockDepth && !SpinDepth && !InterfaceMutexDepth);
  TimerStops++; TimerArmed=FALSE; return Was;
}
static void FireTimer(void) {
  CHECK(TimerArmed && TimerCallback);
  TimerArmed=FALSE; InTimerCallback=TRUE;
  if (TimerCallback) TimerCallback((WDFTIMER)11);
  InTimerCallback=FALSE;
}
static unsigned SpaceFor(PULONG Address,unsigned *Offset) {
  unsigned S;
  for (S=0;S<MG_SPACES;S++) if ((ULONG_PTR)Address>=(ULONG_PTR)Registers[S] &&
      (ULONG_PTR)Address<(ULONG_PTR)Registers[S]+MG_MMIO_LENGTH) {
    *Offset=(unsigned)((ULONG_PTR)Address-(ULONG_PTR)Registers[S]); return S;
  }
  CHECK(0); *Offset=0; return 0;
}
ULONG TestReadRegister(PULONG Address) {
  unsigned Offset,Space=SpaceFor(Address,&Offset); uint32_t Value=0;
  CHECK(HardwareAccessible);
  CHECK(FakeRead(NULL,Space,Offset,&Value)==MgOk); return Value;
}
VOID TestWriteRegister(PULONG Address,ULONG Value) {
  unsigned Offset,Space=SpaceFor(Address,&Offset);
  CHECK(HardwareAccessible);
  if (!Space && CheckOutputBit && Offset<0x60 && (Offset&15U)==4 && (Value&CheckOutputBit)) {
    CHECK((Registers[0][(0x100+Offset-4)/4]&CheckOutputBit)==ExpectedOutput);
    CheckOutputBit=0;
  }
  CHECK(FakeWrite(NULL,Space,Offset,Value)==MgOk);
}
PVOID TestMap(PHYSICAL_ADDRESS Address,SIZE_T Length,ULONG Flags) {
  Maps++; CHECK(Length==MG_MMIO_LENGTH && Flags==(PAGE_READWRITE|PAGE_NOCACHE));
  if (Maps==MapFailure) return NULL;
  const ULONGLONG Bases[MG_SPACES]={0x10005000,0x1000B000,0x11C30000,0x11D10000,0x11D40000,0x11E20000,0x11E60000,0x11EA0000};
  CHECK(Maps<=MG_SPACES && Address.QuadPart==Bases[Maps-1]);
  return Registers[Maps-1];
}
VOID TestUnmap(PVOID Base,SIZE_T Length) {
  unsigned I;
  CHECK(Length==MG_MMIO_LENGTH && !Lna.Controller && !PublishedController &&
        !PmicRundownRefs && !SpinDepth);
  for (I=0;I<MG_SPACES;I++) if (Base==Registers[I]) break;
  CHECK(I<MG_SPACES); Unmaps++;
}
VOID TestInitializeMutex(PKMUTEX Mutex,ULONG Level) {
  CHECK(Level==0 && CurrentIrql==PASSIVE_LEVEL);
  if (Mutex==&Lna.Gate) {
    CHECK(!InterfaceMutexDepth);
    MutexInitialized|=1U;
  } else {
    CHECK(Mutex==&Device.ConfigurationLock && !ConfigurationMutexDepth);
    MutexInitialized|=2U;
  }
}
NTSTATUS TestWaitForSingleObject(PVOID Object,KWAIT_REASON Reason,KPROCESSOR_MODE Mode,
    BOOLEAN Alertable,PLARGE_INTEGER Timeout) {
  CHECK(Reason==Executive && Mode==KernelMode && !Alertable && CurrentIrql==PASSIVE_LEVEL);
  CHECK(!Timeout && !CriticalDepth && !SpinDepth);
  if (Timeout) return STATUS_TIMEOUT;
  if (Object==&Lna.Gate) {
    CHECK((MutexInitialized&1U) && !InterfaceMutexDepth && !ConfigurationMutexDepth);
    InterfaceMutexDepth=1;
  } else {
    CHECK(Object==&Device.ConfigurationLock && (MutexInitialized&2U) && !ConfigurationMutexDepth);
    ConfigurationMutexDepth=1;
    ConfigurationMutexAcquires++;
  }
  return STATUS_SUCCESS;
}
LONG TestReleaseMutex(PKMUTEX Mutex,BOOLEAN Wait) {
  CHECK(!Wait && CurrentIrql==PASSIVE_LEVEL);
  if (Mutex==&Lna.Gate) {
    CHECK(InterfaceMutexDepth==1 && !ConfigurationMutexDepth);
    InterfaceMutexDepth=0;
  } else {
    CHECK(Mutex==&Device.ConfigurationLock && ConfigurationMutexDepth==1);
    ConfigurationMutexDepth=0;
  }
  return 0;
}
KIRQL TestCurrentIrql(void) { return CurrentIrql; }
VOID TestInitializeSpinLock(PKSPIN_LOCK Lock) {
  CHECK(Lock==&Lna.ReferenceLock && !SpinDepth);
  PublishedController=Lna.Controller;
  PublishedRemoval=Lna.SurpriseRemoved;
}
VOID TestAcquireSpinLock(PKSPIN_LOCK Lock,PKIRQL OldIrql) {
  CHECK(Lock==&Lna.ReferenceLock && !SpinDepth && CurrentIrql<=DISPATCH_LEVEL);
  CHECK(Lna.Controller==PublishedController && Lna.SurpriseRemoved==PublishedRemoval);
  *OldIrql=CurrentIrql; CurrentIrql=DISPATCH_LEVEL; SpinDepth++;
}
VOID TestReleaseSpinLock(PKSPIN_LOCK Lock,KIRQL OldIrql) {
  CHECK(Lock==&Lna.ReferenceLock && SpinDepth==1 && CurrentIrql==DISPATCH_LEVEL);
  if (Lna.Controller!=PublishedController)
    CHECK(InterfaceMutexDepth==1 && Device.PowerTransition && !PmicRundownRefs);
  PublishedController=Lna.Controller;
  PublishedRemoval=Lna.SurpriseRemoved;
  SpinDepth--; CurrentIrql=OldIrql;
}
VOID TestEnterCriticalRegion(VOID) {
  CHECK(CurrentIrql==PASSIVE_LEVEL && !SpinDepth && !LockDepth && !CriticalDepth);
  CriticalDepth++;
}
VOID TestLeaveCriticalRegion(VOID) {
  CHECK(CurrentIrql==PASSIVE_LEVEL && !SpinDepth && !LockDepth && CriticalDepth==1);
  CriticalDepth--;
}
VOID TestInitializeRundownProtection(PEX_RUNDOWN_REF Ref) {
  CHECK(Ref==&Lna.PmicGateRundown && CurrentIrql==PASSIVE_LEVEL && !PmicRundownRefs);
  PmicRundownInitialized=TRUE;
  PmicRundownClosed=FALSE;
}
BOOLEAN TestAcquireRundownProtection(PEX_RUNDOWN_REF Ref) {
  CHECK(Ref==&Lna.PmicGateRundown && PmicRundownInitialized &&
        CurrentIrql==DISPATCH_LEVEL && SpinDepth==1 && CriticalDepth==1);
  CHECK(Lna.Controller==&Device && Device.Registers[1] &&
        !Device.PowerTransition && !Lna.SurpriseRemoved);
  if (PmicRundownClosed) return FALSE;
  PmicRundownRefs++;
  return TRUE;
}
VOID TestReleaseRundownProtection(PEX_RUNDOWN_REF Ref) {
  CHECK(Ref==&Lna.PmicGateRundown && PmicRundownRefs==1 &&
        CurrentIrql==PASSIVE_LEVEL && CriticalDepth==1 && !SpinDepth && !LockDepth);
  CHECK(Device.Registers[1] && Device.PmicGateToken==PmicTokenAtUnlock &&
        Lna.PmicGateGeneration==PmicGenerationAtUnlock);
  if (DetachOnPmicRelease) {
    unsigned Before=Operations;
    NTSTATUS Status;
    /* Switch to teardown just after the gate handler drops the bank lock.
     * The handler's reference stays live until the mock wait schedules it. */
    DetachOnPmicRelease=FALSE;
    CompletePmicCallOnDrain=TRUE;
    CriticalDepth=0;
    HardwareAccessible=FALSE;
    Status=MgRelease((WDFDEVICE)7,&Device);
    CHECK(Status==STATUS_IO_DEVICE_ERROR && !CompletePmicCallOnDrain &&
          !PmicRundownRefs && !Lna.Controller && Unmaps==MG_SPACES && Operations==Before);
    CriticalDepth=1;
    return;
  }
  PmicRundownRefs--;
}
VOID TestWaitForRundownProtectionRelease(PEX_RUNDOWN_REF Ref) {
  CHECK(Ref==&Lna.PmicGateRundown && PmicRundownInitialized && !PmicRundownClosed &&
        CurrentIrql==PASSIVE_LEVEL && !SpinDepth && !LockDepth && !CriticalDepth &&
        ConfigurationMutexDepth==1 && Device.PowerTransition);
  PmicRundownClosed=TRUE;
  if (CompletePmicCallOnDrain) {
    ULONGLONG Token=MAXULONGLONG;
    unsigned Before=Operations,Locks=LockCalls;
    CHECK(PmicRundownRefs==1 && Lna.Controller==&Device && Device.Registers[1] && !Unmaps);
    CHECK(PmicGateInterface.Acquire(&Lna,&Token)==STATUS_DEVICE_NOT_READY && !Token &&
          Operations==Before && LockCalls==Locks && PmicRundownRefs==1);
    /* Resume the admitted caller's ExRelease before teardown can unmap. */
    PmicRundownRefs--;
    CompletePmicCallOnDrain=FALSE;
    PmicDrainsWithCaller++;
  }
  CHECK(!PmicRundownRefs);
}
VOID TestReInitializeRundownProtection(PEX_RUNDOWN_REF Ref) {
  CHECK(Ref==&Lna.PmicGateRundown && PmicRundownClosed && !PmicRundownRefs &&
        CurrentIrql==PASSIVE_LEVEL && !SpinDepth && Device.PowerTransition);
  PmicRundownClosed=FALSE;
}
LONG TestInterlockedCompareExchange(volatile LONG *Target,LONG Exchange,LONG Compare) {
  LONG Old=*Target; if (Old==Compare) *Target=Exchange; return Old;
}
LONG TestInterlockedExchange(volatile LONG *Target,LONG Value) {
  LONG Old=*Target; *Target=Value; return Old;
}
LONG TestInterlockedIncrement(volatile LONG *Target) { return ++*Target; }
LONG TestInterlockedDecrement(volatile LONG *Target) { return --*Target; }
VOID TestStallProcessor(ULONG Microseconds) {
  CHECK(Microseconds==1); Stalls++;
  if (DrainDirqlOnStall) {
    CHECK(Device.PowerTransition && Device.ActiveDirql==1);
    Device.ActiveDirql=0; DrainDirqlOnStall=0;
  }
}
static VOID Acquire(PVOID Context,BANK_ID Bank) {
  CHECK(Context==&Device && Bank<MG_BANKS && !(LockMask&(1U<<Bank)));
  CHECK(CurrentIrql==PASSIVE_LEVEL && !SpinDepth);
  if (CriticalDepth) {
    CHECK(Bank==MG_PMIC_IRQ_BANK && PmicRundownRefs==1 && Device.Registers[1]);
    if (PmicBankRace==PmicDisableBeforeBank) {
      GPIO_DISABLE_INTERRUPT_PARAMETERS Params={0};
      PmicBankRace=PmicNoRace;
      Params.BankId=MG_PMIC_IRQ_BANK;
      Params.PinNumber=MG_PMIC_IRQ_NUMBER;
      /* On the other CPU, disable takes bank 5 before the gate operation. */
      CriticalDepth=0;
      CHECK(MgInterruptDisable(&Device,&Params)==STATUS_SUCCESS);
      CriticalDepth=1;
      PmicBankRaceOperations=Operations;
    } else if (PmicBankRace==PmicCloseBeforeBank) {
      KIRQL Irql;
      PmicBankRace=PmicNoRace;
      /* Model a power transition closing admission before its rundown wait. */
      KeAcquireSpinLock(&Lna.ReferenceLock,&Irql);
      InterlockedExchange(&Device.PowerTransition,1);
      KeReleaseSpinLock(&Lna.ReferenceLock,Irql);
    }
  }
  BankIrql[Bank]=CurrentIrql; CurrentIrql=5;
  LockMask|=1U<<Bank; LockDepth++; LockCalls++;
}
static VOID Release(PVOID Context,BANK_ID Bank) {
  CHECK(Context==&Device && Bank<MG_BANKS && (LockMask&(1U<<Bank)) && LockDepth);
  if (Bank==MG_PMIC_IRQ_BANK) {
    PmicTokenAtUnlock=Device.PmicGateToken;
    PmicGenerationAtUnlock=Lna.PmicGateGeneration;
  }
  LockMask&=~(1U<<Bank); LockDepth--; CurrentIrql=BankIrql[Bank];
}
static ULONG ResourceCount(PWDF_DRIVER_GLOBALS G,WDFCMRESLIST List) {
  UNREFERENCED_PARAMETER(G); return List==(WDFCMRESLIST)1?RawCount:TranslatedCount;
}
static PCM_PARTIAL_RESOURCE_DESCRIPTOR Resource(PWDF_DRIVER_GLOBALS G,WDFCMRESLIST List,ULONG Index) {
  UNREFERENCED_PARAMETER(G); CHECK(Index<MG_SPACES+MG_BANKS); return List==(WDFCMRESLIST)1?&RawResources[Index]:&TranslatedResources[Index];
}
static WDFIOTARGET IoTarget(PWDF_DRIVER_GLOBALS G,WDFDEVICE D) {
  UNREFERENCED_PARAMETER(G); CHECK(D==(WDFDEVICE)7); return (WDFIOTARGET)8;
}
static NTSTATUS Ioctl(PWDF_DRIVER_GLOBALS G,WDFIOTARGET Target,WDFREQUEST Request,ULONG Code,
    PWDF_MEMORY_DESCRIPTOR In,PWDF_MEMORY_DESCRIPTOR Out,PWDF_REQUEST_SEND_OPTIONS Options,ULONG_PTR *Returned) {
  PACPI_EVAL_INPUT_BUFFER Input; PACPI_EVAL_OUTPUT_BUFFER Output;
  UNREFERENCED_PARAMETER(G); UNREFERENCED_PARAMETER(Request); CHECK(TestCurrentIrql()==PASSIVE_LEVEL);
  CHECK(Target==(WDFIOTARGET)8 && Code==IOCTL_ACPI_EVAL_METHOD && Options->Timeout==WDF_REL_TIMEOUT_IN_SEC(2));
  CHECK(In->Type==WdfMemoryDescriptorTypeBuffer && Out->Type==WdfMemoryDescriptorTypeBuffer);
  Input=In->u.BufferType.Buffer; Output=Out->u.BufferType.Buffer;
  CHECK(Input->Signature==ACPI_EVAL_INPUT_BUFFER_SIGNATURE);
  if (Input->MethodName[0]=='_' && Input->MethodName[1]=='A' &&
      Input->MethodName[2]=='E' && Input->MethodName[3]=='I') {
    AeiIoctls++;
    if (!AeiResource) return STATUS_OBJECT_NAME_NOT_FOUND;
    Output->Length=FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER,Argument[0].Data)+AeiResourceBytes;
    CHECK(Output->Length<=Out->u.BufferType.Length);
    Output->Signature=ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE;
    Output->Count=1;
    Output->Argument[0].Type=ACPI_METHOD_ARGUMENT_BUFFER;
    Output->Argument[0].DataLength=AeiResourceBytes;
    for (USHORT Index=0;Index<AeiResourceBytes;Index++)
      Output->Argument[0].Data[Index]=AeiResource[Index];
    *Returned=Output->Length;
    return STATUS_SUCCESS;
  }
  Ioctls++;
  CHECK(Input->MethodName[0]=='G' && Input->MethodName[1]=='R' &&
        Input->MethodName[2]=='D' && Input->MethodName[3]=='Y');
  if (!NT_SUCCESS(AcpiStatus)) return AcpiStatus;
  Output->Signature=ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE; Output->Count=1; Output->Length=sizeof(*Output);
  Output->Argument[0].Type=ACPI_METHOD_ARGUMENT_INTEGER;
  Output->Argument[0].DataLength=sizeof(ULONG); Output->Argument[0].Argument=1;
  *Returned=sizeof(*Output);
  switch (AcpiVariant) {
    case 1: Output->Argument[0].Argument=0; break;
    case 2: Output->Signature=0; break;
    case 3: Output->Count=2; break;
    case 4: Output->Length=1; break;
    case 5: *Returned=1; break;
    case 6: Output->Argument[0].DataLength=8; break;
    case 7: Output->Argument[0].Type=ACPI_METHOD_ARGUMENT_BUFFER; break;
    case 8: *Returned=Out->u.BufferType.Length+1; break;
    case 9:
      Output->Argument[0].DataLength=sizeof(ULONGLONG);
      Output->Length=FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER,Argument[0].Data)+sizeof(ULONGLONG);
      *Returned=Output->Length;
      break;
  }
  return STATUS_SUCCESS;
}
/* KMDF WdfDeviceInitAssignWdmIrpPreprocessCallback (fxdeviceinitapi.cpp):
 * one slot per major function; a second minor list for the same major
 * fails with STATUS_INVALID_DEVICE_REQUEST and keeps the first callback. */
static NTSTATUS AssignPreprocess(PWDF_DRIVER_GLOBALS G,PWDFDEVICE_INIT Init,
    PFN_WDFDEVICE_WDM_IRP_PREPROCESS Callback,UCHAR Major,PUCHAR Minor,ULONG Count) {
  UNREFERENCED_PARAMETER(G); PreprocessCalls++;
  CHECK(Init==(PWDFDEVICE_INIT)10 && Callback && Major<=IRP_MJ_MAXIMUM_FUNCTION && Count<=1);
  if (Count) {
    if (PreprocessMinorCount[Major]) return STATUS_INVALID_DEVICE_REQUEST;
    PreprocessMinorCount[Major]=Count; PreprocessMinor[Major]=Minor[0];
  }
  PreprocessSlot[Major]=Callback; return STATUS_SUCCESS;
}
static NTSTATUS ClxPreprocess(WDFDEVICE Device,PIRP Irp) {
  UNREFERENCED_PARAMETER(Device); UNREFERENCED_PARAMETER(Irp); return STATUS_SUCCESS;
}
/* The 24H2 msgpioclx.sys pre-create registers IRP_MJ_POWER (all minors) and
 * IRP_MJ_PNP {IRP_MN_QUERY_DEVICE_RELATIONS} on the client's DeviceInit. */
static NTSTATUS AddPre(WDFDRIVER Driver,PWDFDEVICE_INIT Init,PWDF_OBJECT_ATTRIBUTES Attributes) {
  UCHAR QueryRelations=IRP_MN_QUERY_DEVICE_RELATIONS;
  CHECK(Driver==(WDFDRIVER)9 && Init==(PWDFDEVICE_INIT)10);
  /* Each AddDevice receives a fresh WDFDEVICE_INIT. */
  memset(PreprocessSlot,0,sizeof(PreprocessSlot)); memset(PreprocessMinorCount,0,sizeof(PreprocessMinorCount));
  PreprocessCalls=PnpStateMask=PnpStateCalls=0; PnpStateCallback=NULL;
  WDF_OBJECT_ATTRIBUTES_INIT(Attributes);
  CHECK(AssignPreprocess(NULL,Init,ClxPreprocess,IRP_MJ_POWER,NULL,0)==STATUS_SUCCESS);
  CHECK(AssignPreprocess(NULL,Init,ClxPreprocess,IRP_MJ_PNP,&QueryRelations,1)==STATUS_SUCCESS);
  return AddFailure==1?STATUS_INSUFFICIENT_RESOURCES:STATUS_SUCCESS;
}
static NTSTATUS RegisterPnpState(PWDF_DRIVER_GLOBALS G,PWDFDEVICE_INIT Init,WDF_DEVICE_PNP_STATE State,
    PFN_WDF_DEVICE_PNP_STATE_CHANGE_NOTIFICATION Callback,ULONG Types) {
  ULONG Bit=1;
  UNREFERENCED_PARAMETER(G); PnpStateCalls++;
  switch (State) {
    case WdfDevStatePnpInitSurpriseRemoved: Bit=1; break;
    case WdfDevStatePnpSurpriseRemove: Bit=2; break;
    case WdfDevStatePnpQueriedSurpriseRemove: Bit=4; break;
    case WdfDevStatePnpSurpriseRemoveIoStarted: Bit=8; break;
    case WdfDevStatePnpFailedSurpriseRemoved: Bit=16; break;
    default: CHECK(FALSE); break;
  }
  CHECK(Init==(PWDFDEVICE_INIT)10 && Callback && Types==StateNotificationEnterState && !(PnpStateMask&Bit));
  if (AddFailure==6) return STATUS_INVALID_DEVICE_REQUEST;
  PnpStateMask|=Bit; PnpStateCallback=Callback; return STATUS_SUCCESS;
}
static void Notify(WDF_STATE_NOTIFICATION_TYPE Type,WDF_DEVICE_PNP_STATE State) {
  WDF_DEVICE_PNP_NOTIFICATION_DATA Data; memset(&Data,0,sizeof(Data));
  Data.Type=Type; Data.Data.EnterState.CurrentState=WdfDevStatePnpStarted; Data.Data.EnterState.NewState=State;
  CHECK(PnpStateCallback!=NULL); if (PnpStateCallback) PnpStateCallback((WDFDEVICE)7,&Data);
}
static void RemoveUnexpectedly(void) {
  /* Leave/post-process notifications are ignored; the entry notification
   * for the surprise-removal state marks removal before any power-down. */
  Notify(StateNotificationLeaveState,WdfDevStatePnpStarted);
  Notify(StateNotificationEnterState,WdfDevStatePnpSurpriseRemoveIoStarted);
  DispatchCalls++;
}
static NTSTATUS DeviceCreate(PWDF_DRIVER_GLOBALS G,PWDFDEVICE_INIT *Init,PWDF_OBJECT_ATTRIBUTES Attributes,WDFDEVICE *Out) {
  UNREFERENCED_PARAMETER(G);
  CHECK(*Init==(PWDFDEVICE_INIT)10 && Attributes->Size==sizeof(*Attributes));
  if (AddFailure==2) return STATUS_INSUFFICIENT_RESOURCES;
  *Init=NULL; *Out=(WDFDEVICE)7; return STATUS_SUCCESS;
}
static NTSTATUS AllocateContext(PWDF_DRIVER_GLOBALS G,WDFOBJECT Object,PWDF_OBJECT_ATTRIBUTES Attributes,PVOID *Out) {
  UNREFERENCED_PARAMETER(G);
  CHECK(Object==(WDFOBJECT)7 && Attributes->ContextTypeInfo->ContextSize==sizeof(Lna));
  if (AddFailure==3) return STATUS_INSUFFICIENT_RESOURCES;
  memset(&Lna,0,sizeof(Lna)); *Out=&Lna; return STATUS_SUCCESS;
}
static PVOID GetContext(PWDF_DRIVER_GLOBALS G,WDFOBJECT Object,PCWDF_OBJECT_CONTEXT_TYPE_INFO Type) {
  UNREFERENCED_PARAMETER(G);
  if (Object==(WDFOBJECT)11) { CHECK(Type->ContextSize==sizeof(TimerContext)); return &TimerContext; }
  CHECK(Object==(WDFOBJECT)7 && Type->ContextSize==sizeof(Lna)); return &Lna;
}
static NTSTATUS AddPost(WDFDRIVER Driver,WDFDEVICE D) {
  CHECK(Driver==(WDFDRIVER)9 && D==(WDFDEVICE)7 && Lna.Device==D && (MutexInitialized&1U));
  return AddFailure==4?STATUS_INSUFFICIENT_RESOURCES:STATUS_SUCCESS;
}
static NTSTATUS AddQuery(PWDF_DRIVER_GLOBALS G,WDFDEVICE D,PWDF_QUERY_INTERFACE_CONFIG Q) {
  UNREFERENCED_PARAMETER(G); QueryCalls++;
  CHECK(D==(WDFDEVICE)7 && Q->Size==sizeof(*Q) && !Q->ImportInterface && !Q->SendQueryToParentStack);
  if (QueryCalls==4) {
    MTK_PMIC_IRQ_GATE_INTERFACE *I=(MTK_PMIC_IRQ_GATE_INTERFACE *)Q->Interface;
    CHECK(!memcmp(Q->InterfaceType,&GUID_MTK_PMIC_IRQ_GATE_INTERFACE_V1,sizeof(GUID)) &&
          I->Header.Size==sizeof(*I) && I->Header.Version==1 && I->Header.Context==&Lna &&
          I->Header.InterfaceReference && I->Header.InterfaceDereference && I->Acquire && I->Release);
    PmicGateInterface=*I;
    return AddFailure==12?STATUS_INSUFFICIENT_RESOURCES:STATUS_SUCCESS;
  }
  if (QueryCalls==3) {
    MTK_HEADSET_PINS_INTERFACE *I=(MTK_HEADSET_PINS_INTERFACE *)Q->Interface;
    CHECK(Q->InterfaceType->Data1==GUID_MTK_HEADSET_PINS_V1.Data1 && I->Header.Size==sizeof(*I) &&
          I->Header.Version==1 && I->Header.Context==&Lna && I->Header.InterfaceReference &&
          I->Header.InterfaceDereference && I->Begin && I->SelectMic && I->Check && I->End);
    HeadsetInterface=*I;
    return AddFailure==10?STATUS_INSUFFICIENT_RESOURCES:STATUS_SUCCESS;
  }
  if (QueryCalls==2) {
    MTK_CONN_PINS_INTERFACE *I=(MTK_CONN_PINS_INTERFACE *)Q->Interface;
    CHECK(Q->InterfaceType->Data1==GUID_MTK_CONN_PINS_INTERFACE_V1.Data1 &&
          Q->InterfaceType->Data4[7]==GUID_MTK_CONN_PINS_INTERFACE_V1.Data4[7]);
    CHECK(I->Header.Size==sizeof(*I) && I->Header.Version==1 && I->Header.Context==&Lna &&
          I->Header.InterfaceReference && I->Header.InterfaceDereference && I->Acquire &&
          I->Read && I->Write && I->Release);
    ConnPinsInterface=*I;
    return AddFailure==7?STATUS_INSUFFICIENT_RESOURCES:STATUS_SUCCESS;
  }
  MTK_GPS_LNA_INTERFACE *I=(MTK_GPS_LNA_INTERFACE *)Q->Interface;
  CHECK(QueryCalls==1);
  CHECK(Q->InterfaceType->Data1==GUID_MTK_GPS_LNA_INTERFACE_V1.Data1 &&
        Q->InterfaceType->Data4[7]==GUID_MTK_GPS_LNA_INTERFACE_V1.Data4[7]);
  CHECK(I->Header.Size==sizeof(*I) && I->Header.Version==1 && I->Header.Context==&Lna &&
        I->Header.InterfaceReference && I->Header.InterfaceDereference && I->Acquire && I->Set && I->Release);
  LnaInterface=*I;
  return AddFailure==5?STATUS_INSUFFICIENT_RESOURCES:STATUS_SUCCESS;
}
static NTSTATUS AddDeviceInterface(PWDF_DRIVER_GLOBALS G,WDFDEVICE D,const GUID *Id,
    PCUNICODE_STRING Reference) {
  static const GUID OutputReady={0x0cb3bc82,0xca82,0x4684,{0xab,0x31,0xdd,0xca,0x49,0x82,0x4e,0x63}};
  UNREFERENCED_PARAMETER(G); DeviceInterfaceCalls++;
  CHECK(D==(WDFDEVICE)7 && QueryCalls==(DeviceInterfaceCalls<3?DeviceInterfaceCalls+1:4U) &&
        Reference==NULL && CurrentIrql==PASSIVE_LEVEL);
  if (DeviceInterfaceCalls==1) {
    CHECK(Id && !memcmp(Id,&GUID_DEVINTERFACE_MTK_CONN_PINS,sizeof(*Id)));
    return AddFailure==8?STATUS_INSUFFICIENT_RESOURCES:STATUS_SUCCESS;
  }
  if (DeviceInterfaceCalls==2) {
    CHECK(Id && !memcmp(Id,&GUID_DEVINTERFACE_MTK_HEADSET_PINS,sizeof(*Id)));
    return AddFailure==11?STATUS_INSUFFICIENT_RESOURCES:STATUS_SUCCESS;
  }
  if (Id && !memcmp(Id,&GUID_DEVINTERFACE_MTK_PMIC_IRQ_GATE,sizeof(*Id))) {
    CHECK(DeviceInterfaceCalls==3);
    return AddFailure==13?STATUS_INSUFFICIENT_RESOURCES:STATUS_SUCCESS;
  }
  CHECK(DeviceInterfaceCalls==(AddFailure==12?3U:4U) && Id && !memcmp(Id,&OutputReady,sizeof(*Id)));
  return AddFailure==9?STATUS_INSUFFICIENT_RESOURCES:STATUS_SUCCESS;
}
static VOID ObjectReference(PWDF_DRIVER_GLOBALS G,WDFOBJECT Object,PVOID Tag,LONG Line,PCCH File) {
  UNREFERENCED_PARAMETER(G); UNREFERENCED_PARAMETER(Tag); UNREFERENCED_PARAMETER(Line); UNREFERENCED_PARAMETER(File);
  CHECK(Object==(WDFOBJECT)7 && CurrentIrql<=DISPATCH_LEVEL && !LockDepth); FrameworkReferences++;
}
static VOID ObjectDereference(PWDF_DRIVER_GLOBALS G,WDFOBJECT Object,PVOID Tag,LONG Line,PCCH File) {
  UNREFERENCED_PARAMETER(G); UNREFERENCED_PARAMETER(Tag); UNREFERENCED_PARAMETER(Line); UNREFERENCED_PARAMETER(File);
  CHECK(Object==(WDFOBJECT)7 && FrameworkReferences && CurrentIrql<=DISPATCH_LEVEL && !LockDepth);
  FrameworkReferences--;
}
static VOID StopRemove(PWDF_DRIVER_GLOBALS G,WDFDEVICE D,BOOLEAN Allowed) {
  UNREFERENCED_PARAMETER(G);
  CHECK(D==(WDFDEVICE)7 && SpinDepth==1 && Stoppable!=Allowed); Stoppable=Allowed; StopRemoveCalls++;
}
static void Init(void) {
  unsigned I;
  CurrentIrql=PASSIVE_LEVEL; MutexInitialized=ConfigurationMutexDepth=SpinDepth=FrameworkReferences=StopRemoveCalls=AddFailure=QueryCalls=0;
  DeviceInterfaceCalls=0;
  CriticalDepth=PmicRundownRefs=PmicDrainsWithCaller=0;
  PmicRundownInitialized=PmicRundownClosed=DetachOnPmicRelease=CompletePmicCallOnDrain=FALSE;
  PmicBankRace=PmicNoRace; PmicBankRaceOperations=0;
  PmicTokenAtUnlock=PmicGenerationAtUnlock=0;
  TimerCreates=TimerStarts=TimerStops=DiagWrites=0; TimerDue=0; TimerArmed=InTimerCallback=FALSE;
  TimerCallback=NULL; TimerCreateStatus=STATUS_SUCCESS; memset(&LastDiag,0,sizeof(LastDiag));
  memset(&TimerContext,0,sizeof(TimerContext));
  HardwareAccessible=TRUE; Stoppable=TRUE; Preprocess=NULL; PreprocessCalls=DispatchCalls=DrainDirqlOnStall=Stalls=0;
  PnpStateMask=PnpStateCalls=0; PnpStateCallback=NULL; memset(PreprocessSlot,0,sizeof(PreprocessSlot));
  memset(PreprocessMinorCount,0,sizeof(PreprocessMinorCount)); memset(PreprocessMinor,0,sizeof(PreprocessMinor)); memset(&Lna,0,sizeof(Lna)); memset(&LnaInterface,0,sizeof(LnaInterface));
  memset(&Device,0,sizeof(Device)); memset(RawResources,0,sizeof(RawResources));
  memset(TranslatedResources,0,sizeof(TranslatedResources)); ResetRegisters();
  for (I=0;I<24;I++) Registers[0][0x300/4+I*4]=0;
  Maps=Unmaps=MapFailure=LockCalls=LockDepth=LockMask=InterfaceMutexDepth=Ioctls=AcpiVariant=0; RawCount=TranslatedCount=MG_SPACES+MG_BANKS; AcpiStatus=STATUS_SUCCESS;
  AeiIoctls=AeiResourceBytes=0; AeiResource=NULL;
  const ULONGLONG Bases[MG_SPACES]={0x10005000,0x1000B000,0x11C30000,0x11D10000,0x11D40000,0x11E20000,0x11E60000,0x11EA0000};
  for (I=0;I<MG_SPACES;I++) {
    RawResources[I].Type=CmResourceTypeMemory; RawResources[I].u.Memory.Start.QuadPart=Bases[I];
    RawResources[I].u.Memory.Length=MG_MMIO_LENGTH;
  }
  for (I=MG_SPACES;I<MG_SPACES+MG_BANKS;I++) {
    RawResources[I].Type=CmResourceTypeInterrupt; RawResources[I].u.Interrupt.Vector=276;
    RawResources[I].ShareDisposition=CmResourceShareShared;
  }
  CHECK(MgDeviceAdd((WDFDRIVER)9,(PWDFDEVICE_INIT)10)==STATUS_SUCCESS &&
        QueryCalls==4 && DeviceInterfaceCalls==4 && !Maps && !Ioctls && !Operations);
  /* GpioClx keeps its PnP/power preprocess slots; the driver adds only the
   * five surprise-removal state-entry notifications. */
  CHECK(PreprocessCalls==2 && PreprocessSlot[IRP_MJ_PNP]==ClxPreprocess &&
        PreprocessSlot[IRP_MJ_POWER]==ClxPreprocess && PreprocessMinorCount[IRP_MJ_PNP]==1 &&
        PreprocessMinor[IRP_MJ_PNP]==IRP_MN_QUERY_DEVICE_RELATIONS &&
        PnpStateMask==31 && PnpStateCalls==5 && PnpStateCallback==MgPnpStateChange);
  memcpy(TranslatedResources,RawResources,sizeof(RawResources));
  for (I=MG_SPACES;I<MG_SPACES+MG_BANKS;I++) TranslatedResources[I].u.Interrupt.Vector=0x1234;
}
static void Prepare(void) {
  HardwareAccessible=TRUE;
  CHECK(MgPrepare((WDFDEVICE)7,&Device,(WDFCMRESLIST)1,(WDFCMRESLIST)2)==STATUS_SUCCESS);
  CHECK(Maps==MG_SPACES && Writes==0);
}
static void Start(void) { Init(); Prepare(); CHECK(MgControllerStart(&Device,FALSE,WdfPowerDeviceD3Final)==STATUS_SUCCESS); LockCalls=0; }
/* GpioClx calls release only after hardware access has ended. */
static NTSTATUS ReleaseController(void) {
  unsigned Before=Operations; NTSTATUS S;
  HardwareAccessible=FALSE;
  S=MgRelease((WDFDEVICE)7,&Device);
  CHECK(Operations==Before);
  return S;
}
static NTSTATUS StopAndReleaseController(void) {
  NTSTATUS S=MgControllerStop(&Device,FALSE,WdfPowerDeviceD3Final);
  CHECK(S==STATUS_SUCCESS);
  return NT_SUCCESS(S)?ReleaseController():S;
}
static void ReleaseLifetimeMachineCode(void) {
  GPIO_CONNECT_IO_PINS_PARAMETERS Connect={0};
  GPIO_ENABLE_INTERRUPT_PARAMETERS Enable={0};
  GPIO_READ_PINS_MASK_PARAMETERS Read={0};
  PIN_NUMBER Pin=6; ULONG64 Values; ULONG Before,BeforeMaps,BeforeIoctls;
  NTSTATUS S; PVOID C; ULONGLONG A,B; unsigned I;
  /* A clean stop restores the pad before access ends, then release only unmaps. */
  Start(); Connect.PinNumberTable=&Pin; Connect.PinCount=1;
  Connect.ConnectMode=ConnectModeOutput;
  CHECK(MgConnectIo(&Device,&Connect)==STATUS_SUCCESS && Device.Core.Pin[6].Saved);
  CHECK(MgControllerStop(&Device,FALSE,WdfPowerDeviceD3Final)==STATUS_SUCCESS &&
        !Device.Core.Pin[6].Saved && !Device.SeenStart);
  Before=Operations;
  CHECK(ReleaseController()==STATUS_SUCCESS && Operations==Before &&
        Unmaps==MG_SPACES && !Lna.Controller && Device.PowerTransition);
  CHECK(ReleaseController()==STATUS_SUCCESS && Unmaps==MG_SPACES && Operations==Before);
  Maps=Unmaps=0; ResetRegisters(); Prepare();
  CHECK(MgControllerStart(&Device,FALSE,WdfPowerDeviceD3Final)==STATUS_SUCCESS);
  CHECK(StopAndReleaseController()==STATUS_SUCCESS);
  /* Missing stop, failed pad restore, suspended context, and failed virtual
   * PMIC cleanup must never trigger late hardware retries or erase the journal. */
  for (I=0;I<4;I++) {
    Start();
    if (I==3) {
      Enable.BankId=MG_PMIC_IRQ_BANK; Enable.PinNumber=MG_PMIC_IRQ_NUMBER;
      Enable.InterruptMode=LevelSensitive; Enable.Polarity=InterruptActiveHigh;
      CHECK(MgInterruptEnable(&Device,&Enable)==STATUS_SUCCESS && Device.Core.PmicInterrupt.Saved);
      DropEintWrite=1;
      CHECK(MgControllerStop(&Device,FALSE,WdfPowerDeviceD3Final)==STATUS_IO_DEVICE_ERROR &&
            Device.Core.PmicInterrupt.Saved);
    } else {
      Connect.PullConfiguration=1;
      CHECK(MgConnectIo(&Device,&Connect)==STATUS_SUCCESS && Device.Core.Pin[6].Saved);
      if (I==1) {
        DropPadWrite=1;
        CHECK(MgControllerStop(&Device,FALSE,WdfPowerDeviceD3Final)==STATUS_IO_DEVICE_ERROR &&
              Device.Core.Pin[6].Saved && Device.SeenStart);
      } else if (I==2) {
        MgAcquireConfigurationLock(&Device); BeginTransition(&Device);
        CHECK(MgSuspend(&Device.Core)==MgOk && Device.Core.Suspended &&
              Device.Core.Pin[6].ContextValid);
        MgReleaseConfigurationLock(&Device);
      }
    }
    Before=Operations; BeforeMaps=Maps; BeforeIoctls=Ioctls;
    S=ReleaseController();
    CHECK(S==STATUS_IO_DEVICE_ERROR && Operations==Before && Unmaps==MG_SPACES &&
          !Lna.Controller && !Device.Core.Active && !Device.SeenStart && Device.PowerTransition);
    if (S!=STATUS_IO_DEVICE_ERROR) return; /* Keep old-code failure reproduction bounded. */
    CHECK((I==3?Device.Core.PmicInterrupt.Saved:Device.Core.Pin[6].Saved)!=0);
    CHECK(ReleaseController()==STATUS_IO_DEVICE_ERROR && Unmaps==MG_SPACES && Operations==Before);
    CHECK(MgPrepare((WDFDEVICE)7,&Device,(WDFCMRESLIST)1,(WDFCMRESLIST)2)==STATUS_DEVICE_NOT_READY &&
          Maps==BeforeMaps && Operations==Before);
    CHECK(MgControllerStart(&Device,FALSE,WdfPowerDeviceD3Final)==STATUS_DEVICE_NOT_READY &&
          Ioctls==BeforeIoctls && Operations==Before);
    CHECK(MgControllerStop(&Device,FALSE,WdfPowerDeviceD3Final)==STATUS_DEVICE_NOT_READY &&
          Operations==Before);
    Read.PinValues=&Values;
    CHECK(MgReadPins(&Device,&Read)==STATUS_DEVICE_NOT_READY && Operations==Before);
  }
  /* Revoked LNA leases drop only their references after detach; saved pads
   * survive, stale tokens and retained interface callbacks cannot touch MMIO. */
  Start(); C=LnaInterface.Header.Context; LnaInterface.Header.InterfaceReference(C);
  CHECK(LnaInterface.Acquire(C,25,&A)==STATUS_SUCCESS && LnaInterface.Acquire(C,26,&B)==STATUS_SUCCESS);
  CHECK(Lna.References==3 && FrameworkReferences==3);
  Before=Operations;
  CHECK(ReleaseController()==STATUS_IO_DEVICE_ERROR && Operations==Before &&
        !Lna.Controller && !Device.LnaToken[0] && !Device.LnaToken[1] &&
        Device.Core.Pin[25].Saved && Device.Core.Pin[26].Saved &&
        Lna.References==1 && FrameworkReferences==1);
  CHECK(LnaInterface.Set(C,A,MtkGpsLnaOn)==STATUS_DEVICE_NOT_READY &&
        LnaInterface.Release(C,B)==STATUS_DEVICE_NOT_READY && Operations==Before);
  CHECK(ReleaseController()==STATUS_IO_DEVICE_ERROR && FrameworkReferences==1 && Unmaps==MG_SPACES);
  LnaInterface.Header.InterfaceDereference(C);
  CHECK(!Lna.References && !FrameworkReferences && Stoppable);
}
static unsigned TestRawField(const MG_FIELD *F) {
  return (Registers[F->Space][F->Offset/4U]>>F->Bit)&((1U<<F->Width)-1U);
}
/* Explicitly arm a wake line that was masked at runtime. The retained
 * resume must restore the original runtime mask and preserve pending edges. */
static void WakeMachineCode(void) {
  GPIO_ENABLE_INTERRUPT_PARAMETERS Enable={0};
  GPIO_MASK_INTERRUPT_PARAMETERS Mask={0};
  GPIO_QUERY_ACTIVE_INTERRUPTS_PARAMETERS Query={0};
  uint32_t Wake[MG_BANKS]={1,0,0,0,0,0}; unsigned Before;
  Start(); Enable.InterruptMode=LevelSensitive; Enable.Polarity=InterruptActiveHigh;
  CHECK(MgInterruptEnable(&Device,&Enable)==STATUS_SUCCESS);
  Enable.BankId=1; Enable.PinNumber=1;
  CHECK(MgInterruptEnable(&Device,&Enable)==STATUS_SUCCESS);
  Mask.PinMask=1; CHECK(MgInterruptMask(&Device,&Mask)==STATUS_SUCCESS);
  Registers[1][0]=1; Registers[1][1]=2;
  MgAcquireConfigurationLock(&Device); BeginTransition(&Device);
  CHECK(MgSuspendWake(&Device.Core,Wake)==MgOk);
  MgReleaseConfigurationLock(&Device);
  CHECK(!(Registers[1][0x80/4]&1) && (Registers[1][0x80/4+1]&2));
  Before=Operations; Query.EnabledMask=UINT32_MAX;
  CHECK(MgActiveInterrupts(&Device,&Query)==STATUS_DEVICE_NOT_READY && Operations==Before);
  {
    unsigned IoctlsBefore=Ioctls,WritesBefore=Writes;
    CHECK(MgControllerStart(&Device,TRUE,WdfPowerDeviceD3)==STATUS_SUCCESS &&
          !Device.Core.Suspended && Device.Core.Active && !Device.PowerTransition &&
          Ioctls==IoctlsBefore+1 && Writes==WritesBefore+2);
  }
  CHECK((Registers[1][0x80/4]&1) && !(Registers[1][0x80/4+1]&2));
  CHECK(Registers[1][0]==1 && Registers[1][1]==2);
  Query.BankId=1;
  CHECK(MgActiveInterrupts(&Device,&Query)==STATUS_SUCCESS && Query.ActiveMask==2);
  Enable.BankId=Enable.PinNumber=0;
  CHECK(MgInterruptUnmask(&Device,&Enable)==STATUS_SUCCESS);
  Query.BankId=0;
  CHECK(MgActiveInterrupts(&Device,&Query)==STATUS_SUCCESS && Query.ActiveMask==1);
  CHECK(StopAndReleaseController()==STATUS_SUCCESS);

  Start(); CHECK(MgInterruptEnable(&Device,&Enable)==STATUS_SUCCESS);
  Wake[0]=0; DropEintWrite=1;
  MgAcquireConfigurationLock(&Device); BeginTransition(&Device);
  CHECK(MgSuspendWake(&Device.Core,Wake)==MgIoError && Device.Core.Active && !Device.Core.Suspended);
  EndTransition(&Device); MgReleaseConfigurationLock(&Device);
  CHECK(!(Registers[1][0x80/4]&1) && !Device.Core.Pin[0].ContextValid);
  CHECK(StopAndReleaseController()==STATUS_SUCCESS);
}
static void AeiWakeMachineCode(void) {
  /* GPO0._AEI resource bytes for GPIO0 (lid) and GPIO12 (charger power). */
  static const UCHAR Resources[]={
    0x8c,0x20,0x00,0x01,0x00,0x01,0x00,0x15,0x00,0x00,0x00,0x00,
    0xe8,0x03,0x17,0x00,0x00,0x19,0x00,0x23,0x00,0x00,0x00,0x00,
    0x00,0x5c,0x5f,0x53,0x42,0x2e,0x47,0x50,0x4f,0x30,0x00,
    0x8c,0x20,0x00,0x01,0x00,0x01,0x00,0x13,0x00,0x00,0x00,0x00,
    0x00,0x00,0x17,0x00,0x00,0x19,0x00,0x23,0x00,0x00,0x00,0x0c,
    0x00,0x5c,0x5f,0x53,0x42,0x2e,0x47,0x50,0x4f,0x30,0x00,
    0x79,0x00,
  };
  const uint32_t Hall=1U,Charger=1U<<12,Touch=1U<<9;
  const uint32_t Lines=Hall|Charger|Touch;
  GPIO_ENABLE_INTERRUPT_PARAMETERS Enable={0};
  GPIO_MASK_INTERRUPT_PARAMETERS Mask={0};
  GPIO_QUERY_ACTIVE_INTERRUPTS_PARAMETERS Query={0};
  uint32_t Parsed[MG_BANKS]={0};
  UCHAR Modified[sizeof(Resources)];
  unsigned Before;

  CHECK(MgDecodeAeiWakePins(Resources,sizeof(Resources),Parsed) && Parsed[0]==(Hall|Charger));
  memcpy(Modified,Resources,sizeof(Modified));
  Modified[7]&=~0x10; // An exclusive GPIO interrupt without wake permission.
  CHECK(MgDecodeAeiWakePins(Modified,sizeof(Modified),Parsed) && Parsed[0]==Charger);
  Modified[7]|=0x18; // A shared connection does not arm ACPI wake.
  CHECK(MgDecodeAeiWakePins(Modified,sizeof(Modified),Parsed) && Parsed[0]==Charger);
  Modified[1]=0xff;
  CHECK(!MgDecodeAeiWakePins(Modified,sizeof(Modified),Parsed) && Parsed[0]==Charger);

  Init(); Prepare();
  AeiResource=Resources; AeiResourceBytes=sizeof(Resources);
  CHECK(MgControllerStart(&Device,FALSE,WdfPowerDeviceD3Final)==STATUS_SUCCESS &&
        AeiIoctls==1 && Device.AeiWakePins[0]==(Hall|Charger));
  Enable.InterruptMode=Latched; Enable.Polarity=InterruptActiveLow;
  CHECK(MgInterruptEnable(&Device,&Enable)==STATUS_SUCCESS);
  Enable.PinNumber=12;
  CHECK(MgInterruptEnable(&Device,&Enable)==STATUS_SUCCESS);
  Enable.PinNumber=9;
  CHECK(MgInterruptEnable(&Device,&Enable)==STATUS_SUCCESS);

  CHECK(MgControllerStop(&Device,TRUE,WdfPowerDeviceD3)==STATUS_SUCCESS &&
        (Registers[1][0x80/4]&Lines)==Touch && AeiIoctls==1);
  Registers[1][0]=Hall|Touch; // Latch the lid edge and an unrelated edge while suspended.
  CHECK(MgControllerStart(&Device,TRUE,WdfPowerDeviceD3)==STATUS_SUCCESS &&
        (Registers[1][0x80/4]&Lines)==0 && AeiIoctls==1);
  Query.BankId=0; Query.EnabledMask=Lines;
  CHECK(MgActiveInterrupts(&Device,&Query)==STATUS_SUCCESS && Query.ActiveMask==(Hall|Touch));

  Mask.PinMask=Charger;
  CHECK(MgInterruptMask(&Device,&Mask)==STATUS_SUCCESS && !Mask.FailedMask);
  CHECK(MgControllerStop(&Device,TRUE,WdfPowerDeviceD3)==STATUS_SUCCESS &&
        (Registers[1][0x80/4]&Lines)==(Touch|Charger));
  Registers[1][0x80/4]&=~Touch; // Unexpected non-wake line enabled after suspend.
  Before=Writes;
  CHECK(MgControllerStart(&Device,TRUE,WdfPowerDeviceD3)==STATUS_DEVICE_NOT_READY &&
        Device.Core.Suspended && Writes==Before);
  Registers[1][0x80/4]|=Touch;
  CHECK(MgControllerStart(&Device,TRUE,WdfPowerDeviceD3)==STATUS_SUCCESS &&
        (Registers[1][0x80/4]&Lines)==Charger);
  CHECK(StopAndReleaseController()==STATUS_SUCCESS);

  Init(); Prepare();
  AeiResource=Resources; AeiResourceBytes=sizeof(Resources)-1; // Truncated EndTag.
  CHECK(MgControllerStart(&Device,FALSE,WdfPowerDeviceD3Final)==STATUS_SUCCESS &&
        AeiIoctls==1 && Device.AeiWakePins[0]==0);
  Enable.PinNumber=0;
  CHECK(MgInterruptEnable(&Device,&Enable)==STATUS_SUCCESS);
  CHECK(MgControllerStop(&Device,TRUE,WdfPowerDeviceD3)==STATUS_SUCCESS &&
        (Registers[1][0x80/4]&Hall));
  CHECK(MgControllerStart(&Device,TRUE,WdfPowerDeviceD3)==STATUS_SUCCESS &&
        !(Registers[1][0x80/4]&Hall));
  CHECK(StopAndReleaseController()==STATUS_SUCCESS);
}

/* Exhaust the portable LNA core independently of the WDF interface below. */
static void LnaMachineCode(void) {
  static MG_CORE Core; static uint32_t Baseline[MG_SPACES][MG_MMIO_LENGTH/4];
  MG_IO Io={0,FakeRead,FakeWrite}; unsigned P,M,S,N,Count,Before,I; uint32_t Bit,V;
  for (P=25;P<=26;P++) for (M=0;M<8;M++) {
    ResetRegisters(); Bit=1U<<P;
    Registers[0][0x300/4+(P/8)*4]=(Registers[0][0x300/4+(P/8)*4]&~(7U<<((P%8)*4)))|(M<<((P%8)*4));
    memcpy(Baseline,Registers,sizeof(Registers));
    CHECK(MgInitialize(&Core,&Io)==MgOk && MgStart(&Core)==MgOk); Before=Writes;
    CHECK(MgGpsLnaAcquire(&Core,P)==MgOk && Writes==Before && Core.Pin[P].Saved);
    CHECK(MgConnect(&Core,P,2)==MgBusy && MgGpsLnaAcquire(&Core,P)==MgBusy);
    CHECK(MgWrite(&Core,0,Bit,0)==MgInvalid && MgDisconnect(&Core,P,1)==MgUnsupported);
    CHECK(MgRead(&Core,0,0,&V)==MgOk && V==0); Before=Operations;
    CHECK(MgSuspend(&Core)==MgUnsupported && Core.Active && Operations==Before);
    for (I=0;I<9;I++) {
      S=(I+M)%3; CHECK(MgGpsLnaSet(&Core,P,(MG_GPS_LNA_STATE)S)==MgOk);
      CHECK(((Registers[0][0x300/4+(P/8)*4]>>((P%8)*4))&7U)==(S==MgGpsLnaDsp?2U:0U));
      CHECK(!!(Registers[0][0]&Bit)==(S!=MgGpsLnaDsp));
      if (S!=MgGpsLnaDsp) CHECK(!!(Registers[0][0x100/4]&Bit)==(S==MgGpsLnaOn));
    }
    CHECK(MgStop(&Core)==MgOk && !Core.SharedCount && !Core.Pin[P].Saved);
    for (I=0;I<sizeof(Registers)/sizeof(uint32_t);I++)
      CHECK(((uint32_t *)Baseline)[I]==((uint32_t *)Registers)[I]);
    for (S=0;S<3;S++) {
      CHECK(MgStart(&Core)==MgOk && MgGpsLnaAcquire(&Core,P)==MgOk);
      Operations=0; CHECK(MgGpsLnaSet(&Core,P,(MG_GPS_LNA_STATE)S)==MgOk); Count=Operations;
      CHECK(MgStop(&Core)==MgOk);
      for (N=1;N<=Count;N++) {
        CHECK(MgStart(&Core)==MgOk && MgGpsLnaAcquire(&Core,P)==MgOk);
        Operations=0; FailOperation=N;
        CHECK(MgGpsLnaSet(&Core,P,(MG_GPS_LNA_STATE)S)==MgIoError && Core.Active && Core.Pin[P].Saved && Core.Pin[P].Faulted);
        Before=Operations; CHECK(MgGpsLnaSet(&Core,P,MgGpsLnaOff)==MgNotReady && Operations==Before);
        FailOperation=0; CHECK(MgStop(&Core)==MgOk && !Core.Pin[P].Saved);
        for (I=0;I<sizeof(Registers)/sizeof(uint32_t);I++)
          CHECK(((uint32_t *)Baseline)[I]==((uint32_t *)Registers)[I]);
      }
    }
  }
}
static void LnaInterfaceMachineCode(void) {
  ULONGLONG A=0,B=0,Old=0,Last=0; unsigned I,S,Before,Calls; PVOID C;
  GPIO_CONNECT_IO_PINS_PARAMETERS Connect={0}; PIN_NUMBER Pin=25;
  Init(); C=LnaInterface.Header.Context; LnaInterface.Header.InterfaceReference(C);
  CHECK(Lna.References==1 && FrameworkReferences==1 && !Stoppable && StopRemoveCalls==1);
  Before=Operations; CHECK(LnaInterface.Acquire(C,25,&A)==STATUS_DEVICE_NOT_READY && !A && Operations==Before);
  Prepare(); CHECK(LnaInterface.Acquire(C,25,&A)==STATUS_DEVICE_NOT_READY && !A);
  CHECK(MgControllerStart(&Device,FALSE,WdfPowerDeviceD3Final)==STATUS_SUCCESS);
  for (I=APC_LEVEL;I<=DISPATCH_LEVEL;I++) {
    CurrentIrql=(KIRQL)I; Before=Operations; A=123;
    CHECK(LnaInterface.Acquire(C,25,&A)==STATUS_INVALID_DEVICE_STATE && A==123);
    CHECK(LnaInterface.Set(C,123,MtkGpsLnaOn)==STATUS_INVALID_DEVICE_STATE);
    CHECK(LnaInterface.Release(C,123)==STATUS_INVALID_DEVICE_STATE && Operations==Before);
  }
  CurrentIrql=DISPATCH_LEVEL;
  LnaInterface.Header.InterfaceReference(C); LnaInterface.Header.InterfaceDereference(C);
  CHECK(Lna.References==1 && FrameworkReferences==1 && StopRemoveCalls==1);
  CurrentIrql=PASSIVE_LEVEL; Before=Operations;
  CHECK(LnaInterface.Acquire(NULL,25,&A)==STATUS_INVALID_PARAMETER && Operations==Before);
  CHECK(LnaInterface.Acquire(C,25,NULL)==STATUS_INVALID_PARAMETER && Operations==Before);
  CHECK(LnaInterface.Acquire(C,24,&A)==STATUS_INVALID_PARAMETER && !A && Operations==Before);
  CHECK(LnaInterface.Set(C,0,MtkGpsLnaOn)==STATUS_INVALID_PARAMETER && Operations==Before);
  CHECK(LnaInterface.Release(C,0)==STATUS_INVALID_PARAMETER && Operations==Before);
  Before=Writes; CHECK(LnaInterface.Acquire(C,25,&A)==STATUS_SUCCESS && A && Writes==Before);
  CHECK(Lna.References==2 && FrameworkReferences==2 && Device.LnaToken[0]==A && StopRemoveCalls==1);
  CHECK(LnaInterface.Acquire(C,25,&B)==STATUS_DEVICE_BUSY && !B);
  Connect.PinNumberTable=&Pin; Connect.PinCount=1; Connect.ConnectMode=ConnectModeOutput;
  CHECK(MgConnectIo(&Device,&Connect)==STATUS_INVALID_PARAMETER && Writes==Before);
  CHECK(LnaInterface.Acquire(C,26,&B)==STATUS_SUCCESS && B>A && Lna.References==3);
  for (I=0;I<2;I++) for (S=0;S<3;S++) {
    CHECK(LnaInterface.Set(C,I?B:A,(MTK_GPS_LNA_STATE)S)==STATUS_SUCCESS);
    CHECK(((Registers[0][0x300/4+3*4]>>((25+I)%8*4))&7U)==(S==MtkGpsLnaDsp?2U:0U));
    CHECK(!!(Registers[0][0]&(1U<<(25+I)))==(S!=MtkGpsLnaDsp));
  }
  Before=Operations; Calls=LockCalls;
  CHECK(LnaInterface.Set(C,A,(MTK_GPS_LNA_STATE)3)==STATUS_INVALID_PARAMETER && Operations==Before && LockCalls==Calls);
  CHECK(LnaInterface.Release(C,MAXULONGLONG)==STATUS_INVALID_PARAMETER && Operations==Before);
  CHECK(MgControllerStop(&Device,FALSE,WdfPowerDeviceD3Final)==STATUS_DEVICE_BUSY && !Device.PowerTransition && Operations==Before);
  Device.PowerTransition=1;
  CHECK(LnaInterface.Set(C,A,MtkGpsLnaOff)==STATUS_DEVICE_NOT_READY && Operations==Before);
  CHECK(LnaInterface.Release(C,A)==STATUS_DEVICE_NOT_READY && Operations==Before);
  CHECK(LnaInterface.Acquire(C,25,&Old)==STATUS_DEVICE_NOT_READY && !Old && Operations==Before);
  Device.PowerTransition=0;
  Old=A; CHECK(LnaInterface.Release(C,A)==STATUS_SUCCESS && !Device.LnaToken[0] && Lna.References==2);
  CHECK(LnaInterface.Acquire(C,25,&A)==STATUS_SUCCESS && A>B && A!=Old);
  Before=Operations; CHECK(LnaInterface.Set(C,Old,MtkGpsLnaOn)==STATUS_INVALID_PARAMETER && Operations==Before);
  CHECK(LnaInterface.Release(C,Old)==STATUS_INVALID_PARAMETER && Operations==Before);
  CHECK(LnaInterface.Release(C,A)==STATUS_SUCCESS && LnaInterface.Release(C,B)==STATUS_SUCCESS);
  Last=A; CHECK(Lna.References==1 && !Stoppable && StopRemoveCalls==1);
  CHECK(MgControllerStop(&Device,FALSE,WdfPowerDeviceD3Final)==STATUS_SUCCESS);
  CHECK(StopAndReleaseController()==STATUS_SUCCESS && !Lna.Controller && Unmaps==MG_SPACES);
  Before=Operations;
  CHECK(LnaInterface.Set(C,A,MtkGpsLnaOn)==STATUS_DEVICE_NOT_READY && Operations==Before);
  CHECK(LnaInterface.Release(C,A)==STATUS_DEVICE_NOT_READY && Operations==Before);
  /* Reprepare the same provider object; an old lease must not become valid. */
  Maps=Unmaps=0; ResetRegisters(); Prepare();
  CHECK(MgControllerStart(&Device,FALSE,WdfPowerDeviceD3Final)==STATUS_SUCCESS);
  CHECK(LnaInterface.Acquire(C,25,&A)==STATUS_SUCCESS && A>Last);
  Before=Operations; CHECK(LnaInterface.Set(C,Last,MtkGpsLnaOn)==STATUS_INVALID_PARAMETER && Operations==Before);
  CHECK(LnaInterface.Release(C,A)==STATUS_SUCCESS);
  Lna.NextToken=MAXULONGLONG; Before=Operations;
  CHECK(LnaInterface.Acquire(C,25,&A)==STATUS_INSUFFICIENT_RESOURCES && !A && Operations==Before);
  CHECK(StopAndReleaseController()==STATUS_SUCCESS);
  LnaInterface.Header.InterfaceDereference(C);
  CHECK(!FrameworkReferences && !Lna.References && Stoppable && StopRemoveCalls==2);

  Start(); C=LnaInterface.Header.Context; LnaInterface.Header.InterfaceReference(C);
  Registers[0][0]|=1U<<25;
  CHECK(LnaInterface.Acquire(C,25,&A)==STATUS_SUCCESS);
  DropGpioWrite=1;
  CHECK(LnaInterface.Set(C,A,MtkGpsLnaOff)==STATUS_IO_DEVICE_ERROR && Device.Core.Active && Device.Core.Pin[25].Faulted && Device.LnaToken[0]==A);
  Before=Operations;
  CHECK(LnaInterface.Set(C,A,MtkGpsLnaOn)==STATUS_DEVICE_NOT_READY && Operations==Before);
  DropGpioWrite=1;
  CHECK(LnaInterface.Release(C,A)==STATUS_IO_DEVICE_ERROR && Device.LnaToken[0]==A && Device.Core.Pin[25].Saved && Lna.References==2);
  CHECK(LnaInterface.Release(C,A)==STATUS_SUCCESS && !Device.LnaToken[0] && !Device.Core.Pin[25].Saved && Lna.References==1);
  CHECK(StopAndReleaseController()==STATUS_SUCCESS);
  LnaInterface.Header.InterfaceDereference(C);
  CHECK(!FrameworkReferences && Stoppable && StopRemoveCalls==2);
  /* A surprise-removal IRP drains calls, revokes both leases and is forwarded
   * exactly once. Stop/release must not touch powered-off or absent hardware. */
  for (I=0;I<3;I++) {
    if (!I) Init(); else if (I==1) { Init(); Prepare(); } else Start();
    C=LnaInterface.Header.Context; LnaInterface.Header.InterfaceReference(C);
    if (I==2) {
      CHECK(LnaInterface.Acquire(C,25,&A)==STATUS_SUCCESS && LnaInterface.Acquire(C,26,&B)==STATUS_SUCCESS);
      CHECK(LnaInterface.Set(C,A,MtkGpsLnaDsp)==STATUS_SUCCESS);
      Device.ActiveDirql=1; DrainDirqlOnStall=1;
    } else A=1;
    Before=Operations; RemoveUnexpectedly();
    CHECK(Stalls==(I==2) && !DrainDirqlOnStall);
    CHECK(Lna.SurpriseRemoved && Lna.References==1 && FrameworkReferences==1 && Operations==Before && DispatchCalls==1);
    CHECK(LnaInterface.Set(C,A,MtkGpsLnaOn)==STATUS_DEVICE_REMOVED && Operations==Before);
    CHECK(LnaInterface.Release(C,A)==STATUS_DEVICE_REMOVED && Operations==Before);
    CHECK(LnaInterface.Acquire(C,25,&A)==STATUS_DEVICE_REMOVED && !A && Operations==Before);
    RemoveUnexpectedly(); CHECK(Lna.References==1 && Operations==Before && DispatchCalls==2);
    if (I) {
      GPIO_ENABLE_INTERRUPT_PARAMETERS Enable={0}; GPIO_DISABLE_INTERRUPT_PARAMETERS Disable={0};
      GPIO_DISCONNECT_IO_PINS_PARAMETERS Disconnect={0};
      Connect.PinNumberTable=&Pin; Connect.PinCount=1; Connect.ConnectMode=ConnectModeOutput;
      Disconnect.PinNumberTable=&Pin; Disconnect.PinCount=1;
      CHECK(MgConnectIo(&Device,&Connect)==STATUS_DEVICE_REMOVED && Operations==Before);
      CHECK(MgDisconnectIo(&Device,&Disconnect)==STATUS_DEVICE_REMOVED && Operations==Before);
      Enable.InterruptMode=LevelSensitive; Enable.Polarity=InterruptActiveHigh;
      CHECK(MgInterruptEnable(&Device,&Enable)==STATUS_DEVICE_REMOVED && Operations==Before);
      CHECK(MgInterruptDisable(&Device,&Disable)==STATUS_DEVICE_REMOVED && Operations==Before);
      CHECK(MgControllerStop(&Device,FALSE,WdfPowerDeviceD3Final)==STATUS_SUCCESS && Operations==Before);
      CHECK(MgControllerStart(&Device,FALSE,WdfPowerDeviceD3Final)==STATUS_DEVICE_REMOVED && Operations==Before);
      CHECK(StopAndReleaseController()==STATUS_SUCCESS && Operations==Before && Unmaps==MG_SPACES);
    }
    CHECK(MgPrepare((WDFDEVICE)7,&Device,(WDFCMRESLIST)1,(WDFCMRESLIST)2)==STATUS_DEVICE_REMOVED && Operations==Before);
    LnaInterface.Header.InterfaceDereference(C);
    CHECK(!FrameworkReferences && !Lna.References && Stoppable && StopRemoveCalls==2);
  }
  Init(); RemoveUnexpectedly(); Before=Operations;
  CHECK(MgPrepare((WDFDEVICE)7,&Device,(WDFCMRESLIST)1,(WDFCMRESLIST)2)==STATUS_DEVICE_REMOVED);
  CHECK((MutexInitialized&2U) && ReleaseController()==STATUS_SUCCESS);
  CHECK(!Maps && !Unmaps && Operations==Before && !ConfigurationMutexDepth);
  const unsigned FailureQueryCalls[]={0,0,0,0,0,1,0,2,2,4,3,3};
  const unsigned FailureInterfaceCalls[]={0,0,0,0,0,0,0,0,1,4,1,2};
  for (I=1;I<RTL_NUMBER_OF(FailureQueryCalls);I++) {
    Init(); AddFailure=I; QueryCalls=DeviceInterfaceCalls=0;
    CHECK(MgDeviceAdd((WDFDRIVER)9,(PWDFDEVICE_INIT)10)==(I==6?STATUS_INVALID_DEVICE_REQUEST:STATUS_INSUFFICIENT_RESOURCES));
    CHECK(QueryCalls==FailureQueryCalls[I] && DeviceInterfaceCalls==FailureInterfaceCalls[I] &&
          Operations==0 && !FrameworkReferences);
  }
  for (I=12;I<=13;I++) {
    Init(); AddFailure=I; QueryCalls=DeviceInterfaceCalls=0;
    CHECK(MgDeviceAdd((WDFDRIVER)9,(PWDFDEVICE_INIT)10)==STATUS_SUCCESS && QueryCalls==4 &&
          DeviceInterfaceCalls==(I==12?3U:4U) && !Operations);
  }
  Init(); Prepare(); AcpiVariant=9;
  CHECK(MgControllerStart(&Device,FALSE,WdfPowerDeviceD3Final)==STATUS_SUCCESS && Device.SeenStart && Device.Core.Active);
  CHECK(StopAndReleaseController()==STATUS_SUCCESS && Unmaps==MG_SPACES);
}
static void HeadsetMachineCode(void) {
  MTK_HEADSET_PINS_INTERFACE *P=&HeadsetInterface;
  ULONGLONG Token=0,Other=0;
  Init();
  PVOID Q=P->Header.Context;
  P->Header.InterfaceReference(Q);
  CHECK(P->Begin(Q,&Token)==STATUS_DEVICE_NOT_READY && !Token);
  Prepare();
  CHECK(MgControllerStart(&Device,FALSE,WdfPowerDeviceD3Final)==STATUS_SUCCESS);
  CurrentIrql=DISPATCH_LEVEL;
  CHECK(P->Begin(Q,&Token)==STATUS_INVALID_DEVICE_STATE);
  CurrentIrql=PASSIVE_LEVEL;
  Registers[0][0x350/4]=1U<<28;
  CHECK(P->Begin(Q,&Token)==STATUS_DEVICE_BUSY && !Token);
  Registers[0][0x350/4]=0;
  Device.InitialOutput[46]=2;
  CHECK(P->Begin(Q,&Token)==STATUS_DEVICE_BUSY && !Token);
  Device.InitialOutput[46]=0;
  CHECK(MgConnect(&Device.Core,47,2)==MgOk);
  CHECK(P->Begin(Q,&Token)==STATUS_DEVICE_BUSY && !Token);
  CHECK(MgDisconnect(&Device.Core,47,0)==MgOk);
  ULONG Base=Registers[0][0x110/4]&~0xc000U;
  DropGpioWrite=5; /* lost LR enable */
  CHECK(P->Begin(Q,&Token)==STATUS_IO_DEVICE_ERROR && !Token && !Device.Core.Pin[46].Kind &&
        !Device.Core.Pin[47].Kind && Registers[0][0x110/4]==Base && Device.Core.Active);
  CHECK(P->Begin(Q,&Token)==STATUS_SUCCESS && Token);
  CHECK(Registers[0][0x110/4]==(Base|0x4000U) && (Registers[0][0x10/4]&0xc000U)==0xc000U);
  CHECK(P->Check(Q,Token)==STATUS_SUCCESS);
  CHECK(P->Begin(Q,&Other)==STATUS_DEVICE_BUSY && !Other);
  CHECK(MgConnect(&Device.Core,46,2)==MgBusy && MgWrite(&Device.Core,1,0,0x4000)==MgInvalid);
  CHECK(P->SelectMic(Q,Token+1,TRUE)==STATUS_INVALID_PARAMETER);
  CHECK(P->SelectMic(Q,Token,2)==STATUS_INVALID_PARAMETER);
  CHECK(P->SelectMic(Q,Token,TRUE)==STATUS_SUCCESS && Registers[0][0x110/4]==(Base|0xc000U));
  DropGpioWrite=1; /* lost first isolation write */
  CHECK(P->End(Q,Token)==STATUS_SUCCESS && Registers[0][0x110/4]==Base);
  CHECK(P->Begin(Q,&Other)==STATUS_SUCCESS && Other!=Token);
  CHECK(P->End(Q,Token)==STATUS_INVALID_PARAMETER);
  CHECK(MgControllerStop(&Device,TRUE,WdfPowerDeviceD3)==STATUS_SUCCESS && Registers[0][0x110/4]==Base);
  CHECK(MgControllerStart(&Device,TRUE,WdfPowerDeviceD3)==STATUS_SUCCESS);
  CHECK(P->Check(Q,Other)==STATUS_INVALID_PARAMETER);
  CHECK(P->SelectMic(Q,Other,TRUE)==STATUS_INVALID_PARAMETER);
  P->Header.InterfaceDereference(Q);
  CHECK(StopAndReleaseController()==STATUS_SUCCESS && !FrameworkReferences);
}

static void ConnPinsMachineCode(void) {
  static const struct {
    MTK_CONN_PIN_SPACE Space;
    ULONG Offset,Mask,Target;
  } Fields[] = {
    {MtkConnPinsGpio,0x380,0x000f0000,0},
    {MtkConnPinsGpio,0x020,0x00000010,0x10},
    {MtkConnPinsGpio,0x120,0x00000010,0x10},
    {MtkConnPinsGpio,0x460,0x77777770,0x11111110},
    {MtkConnPinsGpio,0x470,0x00000077,0x11},
    {MtkConnPinsIoCfg,0x010,0x3ffffff8,0x9048},
    {MtkConnPinsGpio,0x050,0x02000000,0x02000000},
    {MtkConnPinsGpio,0x150,0x02000000,0x02000000}
  };
  MTK_CONN_PINS_INTERFACE *P=&ConnPinsInterface;
  ULONGLONG Token=0,Other=0;
  ULONG Baseline[sizeof(Fields)/sizeof(Fields[0])],Value;
  PIN_NUMBER Pins[2]={16,17};
  GPIO_CONNECT_IO_PINS_PARAMETERS Connect={0};
  GPIO_DISCONNECT_IO_PINS_PARAMETERS Disconnect={0};
  GPIO_ENABLE_INTERRUPT_PARAMETERS Interrupt={0};
  unsigned Before;
  PVOID Context;

  Init();
  Context=P->Header.Context;
  P->Header.InterfaceReference(Context);
  CHECK(P->Acquire(Context,&Token)==STATUS_DEVICE_NOT_READY && !Token && !Operations);
  Prepare();
  CHECK(P->Acquire(Context,&Token)==STATUS_DEVICE_NOT_READY && !Token && !Operations);
  CHECK(MgControllerStart(&Device,FALSE,WdfPowerDeviceD3Final)==STATUS_SUCCESS);
  CurrentIrql=DISPATCH_LEVEL;
  Before=Operations;
  CHECK(P->Acquire(Context,&Token)==STATUS_INVALID_DEVICE_STATE && Operations==Before);
  CurrentIrql=PASSIVE_LEVEL;

  Connect.BankId=Disconnect.BankId=5;
  Connect.PinNumberTable=Disconnect.PinNumberTable=&Pins[1];
  Connect.PinCount=Disconnect.PinCount=1;
  Connect.ConnectMode=ConnectModeOutput;
  CHECK(MgConnectIo(&Device,&Connect)==STATUS_SUCCESS);
  Before=Operations;
  CHECK(P->Acquire(Context,&Token)==STATUS_DEVICE_BUSY && !Token && Operations==Before);
  CHECK(MgDisconnectIo(&Device,&Disconnect)==STATUS_SUCCESS);
  for (unsigned I=0;I<sizeof(Fields)/sizeof(Fields[0]);I++) {
    Baseline[I]=Registers[Fields[I].Space][Fields[I].Offset/4];
  }
  /* Exercise restoring a nonzero full GPIO68 mux field. */
  Baseline[0]|=0xb0000U;
  Registers[MtkConnPinsGpio][0x380/4]=Baseline[0];
  Before=Writes;
  CHECK(P->Acquire(Context,&Token)==STATUS_SUCCESS && Token && Writes==Before &&
        FrameworkReferences==2 && !Stoppable);
  Before=Operations;
  CHECK(P->Acquire(Context,&Other)==STATUS_DEVICE_BUSY && !Other && Operations==Before);
  Connect.PinNumberTable=Pins; Connect.PinCount=2;
  CHECK(MgConnectIo(&Device,&Connect)==STATUS_DEVICE_BUSY && Operations==Before &&
        !Device.Core.Pin[176].Saved && !Device.Core.Pin[177].Saved);
  Interrupt.BankId=2; Interrupt.PinNumber=4;
  Interrupt.InterruptMode=LevelSensitive; Interrupt.Polarity=InterruptActiveHigh;
  CHECK(MgInterruptEnable(&Device,&Interrupt)==STATUS_DEVICE_BUSY && Operations==Before);
  CHECK(P->Read(Context,Token,MtkConnPinsGpio,0x54,&Value)==STATUS_INVALID_PARAMETER);
  CHECK(P->Write(Context,Token,MtkConnPinsGpio,0x54,1)==STATUS_INVALID_PARAMETER);
  CHECK(P->Write(Context,Token,MtkConnPinsGpio,0x470,0x71)==STATUS_INVALID_PARAMETER);
  CHECK(P->Write(Context,Token,MtkConnPinsIoCfg,0x10,0x40009048)==STATUS_INVALID_PARAMETER);
  CHECK(P->Write(Context,Token,(MTK_CONN_PIN_SPACE)1,0x10,0)==STATUS_INVALID_PARAMETER &&
        Operations==Before);

  for (unsigned I=0;I<sizeof(Fields)/sizeof(Fields[0]);I++) {
    CHECK(P->Read(Context,Token,Fields[I].Space,Fields[I].Offset,&Value)==STATUS_SUCCESS &&
          Value==(Baseline[I]&Fields[I].Mask));
    ULONG Offset=Fields[I].Offset+(I>=6?4U:0U); /* Stock GPIO185 SET aliases. */
    CHECK(P->Write(Context,Token,Fields[I].Space,Offset,Fields[I].Target)==STATUS_SUCCESS);
    CHECK(Registers[Fields[I].Space][Fields[I].Offset/4]==
          ((Baseline[I]&~Fields[I].Mask)|Fields[I].Target));
  }
  DropGpioWrite=1;
  CHECK(P->Write(Context,Token,MtkConnPinsGpio,0x470,1)==STATUS_IO_DEVICE_ERROR &&
        Device.ConnPinsToken==Token && Device.Core.Active && FrameworkReferences==2);
  CHECK(P->Write(Context,Token,MtkConnPinsGpio,0x470,1)==STATUS_SUCCESS);
  CHECK(P->Release(Context,Token)==STATUS_DEVICE_BUSY && Device.ConnPinsToken==Token);
  Before=Operations;
  CHECK(MgControllerStop(&Device,FALSE,WdfPowerDeviceD3Final)==STATUS_DEVICE_BUSY &&
        Operations==Before && !Device.PowerTransition);
  CHECK(MgControllerStop(&Device,TRUE,WdfPowerDeviceD3)==STATUS_DEVICE_BUSY &&
        Operations==Before && !Device.PowerTransition);

  /* A neighboring pin may change during the lease. Restore only owned bits. */
  Baseline[3]^=3;
  Registers[MtkConnPinsGpio][0x460/4]^=3;
  for (unsigned I=sizeof(Fields)/sizeof(Fields[0]);I--;) {
    ULONG Saved=Baseline[I]&Fields[I].Mask;
    ULONG Offset=Fields[I].Offset+(I>=6?(Saved?4U:8U):0U);
    ULONG ValueToWrite=I>=6?Fields[I].Mask:Saved;
    CHECK(P->Write(Context,Token,Fields[I].Space,Offset,ValueToWrite)==STATUS_SUCCESS);
    CHECK(Registers[Fields[I].Space][Fields[I].Offset/4]==Baseline[I]);
  }
  CHECK(P->Release(Context,Token)==STATUS_SUCCESS && FrameworkReferences==1);
  Connect.PinNumberTable=&Pins[1]; Connect.PinCount=1;
  CHECK(MgConnectIo(&Device,&Connect)==STATUS_SUCCESS);
  CHECK(MgDisconnectIo(&Device,&Disconnect)==STATUS_SUCCESS);
  CHECK(P->Acquire(Context,&Other)==STATUS_SUCCESS && Other!=Token);
  Before=Operations;
  CHECK(P->Release(Context,Token)==STATUS_INVALID_PARAMETER && Operations==Before);
  CHECK(P->Write(Context,Other,MtkConnPinsGpio,0x470,0x11)==STATUS_SUCCESS);
  Before=Operations; HardwareAccessible=FALSE;
  RemoveUnexpectedly();
  CHECK(P->Read(Context,Other,MtkConnPinsGpio,0x470,&Value)==STATUS_DEVICE_REMOVED);
  CHECK(P->Release(Context,Other)==STATUS_DEVICE_REMOVED && !Device.ConnPinsToken &&
        Operations==Before && FrameworkReferences==1);
  CHECK(ReleaseController()==STATUS_SUCCESS && Unmaps==MG_SPACES && Operations==Before);
  P->Header.InterfaceDereference(Context);
  CHECK(!FrameworkReferences && Stoppable && StopRemoveCalls==2);

  Start();
  Context=P->Header.Context;
  P->Header.InterfaceReference(Context);
  CHECK(P->Acquire(Context,&Token)==STATUS_SUCCESS);
  CHECK(P->Write(Context,Token,MtkConnPinsGpio,0x470,0x11)==STATUS_SUCCESS);
  Before=Operations;
  CHECK(ReleaseController()==STATUS_IO_DEVICE_ERROR && Device.ReleaseFaulted &&
        Device.Core.ConnPinsOwned && !Device.ConnPinsToken && FrameworkReferences==1 &&
        Operations==Before && Unmaps==MG_SPACES);
  CHECK(P->Write(Context,Token,MtkConnPinsGpio,0x470,0)==STATUS_DEVICE_NOT_READY &&
        Operations==Before);
  P->Header.InterfaceDereference(Context);
  CHECK(!FrameworkReferences && Stoppable && StopRemoveCalls==2);
}
static void VirtualPmicRouteMachineCode(void) {
  GPIO_ENABLE_INTERRUPT_PARAMETERS Enable={0};
  GPIO_DISABLE_INTERRUPT_PARAMETERS Disable={0};
  GPIO_MASK_INTERRUPT_PARAMETERS Mask={0};
  GPIO_QUERY_ACTIVE_INTERRUPTS_PARAMETERS Active={0};
  GPIO_CLEAR_ACTIVE_INTERRUPTS_PARAMETERS Clear={0};
  GPIO_RECONFIGURE_INTERRUPTS_PARAMETERS Reconfigure={0};
  GPIO_CONNECT_IO_PINS_PARAMETERS Connect={0};
  GPIO_READ_PINS_MASK_PARAMETERS Read={0};
  GPIO_WRITE_PINS_MASK_PARAMETERS Write={0};
  PIN_NUMBER VirtualPin=MG_PMIC_IRQ_NUMBER;
  ULONG64 Values=~0ULL; unsigned Before; uint32_t Logical=1U<<MG_PMIC_IRQ_NUMBER;
  Start();
  Enable.BankId=MG_PMIC_IRQ_BANK; Enable.PinNumber=MG_PMIC_IRQ_NUMBER;
  Enable.InterruptMode=LevelSensitive; Enable.Polarity=InterruptActiveHigh;
  GpioOperations=0; Before=Writes;
  Enable.Polarity=InterruptActiveLow;
  CHECK(MgInterruptEnable(&Device,&Enable)==STATUS_NOT_SUPPORTED && Writes==Before && GpioOperations==0);
  Enable.Polarity=InterruptActiveHigh; Enable.InterruptMode=Latched;
  CHECK(MgInterruptEnable(&Device,&Enable)==STATUS_NOT_SUPPORTED && Writes==Before && GpioOperations==0);
  Enable.InterruptMode=LevelSensitive;
  CHECK(MgInterruptEnable(&Device,&Enable)==STATUS_SUCCESS && Device.Core.PmicInterrupt.Saved &&
        GpioOperations==0 && Device.Core.Pin[137].Saved==0 && Device.Core.Owned[4]==0);
  CHECK(Writes>Before && (Registers[1][0x80/4+MG_PMIC_EINT_BANK]&MG_PMIC_EINT_BIT)==0);
  Registers[1][MG_PMIC_EINT_BANK]|=MG_PMIC_EINT_BIT;
  Active.BankId=MG_PMIC_IRQ_BANK; Active.EnabledMask=(ULONG64)Logical;
  CHECK(MgActiveInterrupts(&Device,&Active)==STATUS_SUCCESS && Active.ActiveMask==Logical && GpioOperations==0);
  Mask.BankId=MG_PMIC_IRQ_BANK; Mask.PinMask=Logical;
  CHECK(MgInterruptMask(&Device,&Mask)==STATUS_SUCCESS && Mask.FailedMask==0 &&
        (Registers[1][0x80/4+MG_PMIC_EINT_BANK]&MG_PMIC_EINT_BIT));
  CHECK(MgActiveInterrupts(&Device,&Active)==STATUS_SUCCESS && Active.ActiveMask==0);
  CHECK(MgInterruptUnmask(&Device,&Enable)==STATUS_SUCCESS &&
        !(Registers[1][0x80/4+MG_PMIC_EINT_BANK]&MG_PMIC_EINT_BIT));
  Clear.BankId=MG_PMIC_IRQ_BANK; Clear.ClearActiveMask=Logical;
  CHECK(MgClearInterrupts(&Device,&Clear)==STATUS_SUCCESS && Clear.FailedClearMask==0 &&
        !(Registers[1][MG_PMIC_EINT_BANK]&MG_PMIC_EINT_BIT));
  Reconfigure.BankId=MG_PMIC_IRQ_BANK; Reconfigure.PinNumber=MG_PMIC_IRQ_NUMBER;
  Reconfigure.InterruptMode=LevelSensitive; Reconfigure.Polarity=InterruptActiveHigh;
  Before=Writes; CHECK(MgReconfigure(&Device,&Reconfigure)==STATUS_SUCCESS && Writes==Before);
  Reconfigure.Polarity=InterruptActiveLow;
  CHECK(MgReconfigure(&Device,&Reconfigure)==STATUS_NOT_SUPPORTED && Writes==Before);

  Connect.BankId=MG_PMIC_IRQ_BANK; Connect.PinNumberTable=&VirtualPin; Connect.PinCount=1;
  Connect.ConnectMode=ConnectModeInput; Before=Writes;
  CHECK(MgConnectIo(&Device,&Connect)==STATUS_INVALID_PARAMETER && Writes==Before && GpioOperations==0);
  Read.BankId=MG_PMIC_IRQ_BANK; Read.PinValues=&Values;
  Registers[0][0x200/4+MG_PMIC_IRQ_BANK]|=Logical;
  CHECK(MgReadPins(&Device,&Read)==STATUS_SUCCESS && Values==0 && GpioOperations==1);
  Write.BankId=MG_PMIC_IRQ_BANK; Write.SetMask=(ULONG64)Logical; Before=Writes;
  CHECK(MgWritePins(&Device,&Write)==STATUS_INVALID_PARAMETER && Writes==Before);

  /* Physical GPIO137 is not the PMIC route: its EINT trigger remains
   * unsupported and no mux/direction/data register is touched. */
  Enable.BankId=4; Enable.PinNumber=9; Before=Writes; GpioOperations=0;
  CHECK(MgInterruptEnable(&Device,&Enable)==STATUS_NOT_SUPPORTED && Writes==Before &&
        GpioOperations==0 && !Device.Core.Pin[137].Saved);
  Disable.BankId=MG_PMIC_IRQ_BANK; Disable.PinNumber=MG_PMIC_IRQ_NUMBER;
  GpioOperations=0;
  CHECK(MgInterruptDisable(&Device,&Disable)==STATUS_SUCCESS && !Device.Core.PmicInterrupt.Saved &&
        GpioOperations==0 && !Device.Core.Pin[137].Saved);
  CHECK(Registers[1][0x80/4+MG_PMIC_EINT_BANK]&MG_PMIC_EINT_BIT);
  CHECK(MgControllerStop(&Device,FALSE,WdfPowerDeviceD3Final)==STATUS_SUCCESS);
  CHECK(StopAndReleaseController()==STATUS_SUCCESS && Unmaps==MG_SPACES);

  /* GpioClx sees the faulted PMIC route masked while GPIO9 still delivers. */
  Start(); RtlZeroMemory(&Enable,sizeof(Enable));
  Enable.BankId=0; Enable.PinNumber=9; Enable.InterruptMode=LevelSensitive;
  Enable.Polarity=InterruptActiveHigh;
  CHECK(MgInterruptEnable(&Device,&Enable)==STATUS_SUCCESS);
  Enable.BankId=MG_PMIC_IRQ_BANK; Enable.PinNumber=MG_PMIC_IRQ_NUMBER;
  CHECK(MgInterruptEnable(&Device,&Enable)==STATUS_SUCCESS);
  Registers[1][0]|=1U<<9;
  Registers[1][0x300/4+MG_PMIC_EINT_BANK]&=~MG_PMIC_EINT_BIT;
  Active.BankId=MG_PMIC_IRQ_BANK; Active.EnabledMask=Logical; Active.ActiveMask=~0ULL;
  CHECK(MgActiveInterrupts(&Device,&Active)==STATUS_SUCCESS && !Active.ActiveMask &&
        Device.Core.Active && Device.Core.PmicInterrupt.TriggerFault &&
        (Registers[1][0x80/4+MG_PMIC_EINT_BANK]&MG_PMIC_EINT_BIT));
  Active.BankId=0; Active.EnabledMask=1U<<9; Active.ActiveMask=0;
  CHECK(MgActiveInterrupts(&Device,&Active)==STATUS_SUCCESS && Active.ActiveMask==(1U<<9));
  Mask.BankId=MG_PMIC_IRQ_BANK; Mask.PinMask=Logical; Mask.FailedMask=~0ULL;
  CHECK(MgInterruptMask(&Device,&Mask)==STATUS_SUCCESS && !Mask.FailedMask);
  CHECK(MgInterruptUnmask(&Device,&Enable)==STATUS_DEVICE_NOT_READY &&
        (Registers[1][0x80/4+MG_PMIC_EINT_BANK]&MG_PMIC_EINT_BIT));
  Disable.BankId=MG_PMIC_IRQ_BANK; Disable.PinNumber=MG_PMIC_IRQ_NUMBER;
  CHECK(MgInterruptDisable(&Device,&Disable)==STATUS_SUCCESS && !Device.Core.PmicInterrupt.TriggerFault);
  CHECK(MgControllerStop(&Device,FALSE,WdfPowerDeviceD3Final)==STATUS_SUCCESS);
  CHECK(StopAndReleaseController()==STATUS_SUCCESS && Unmaps==MG_SPACES);

  /* An unverified PMIC mask reports FailedMask and leaves GPIO9 alone. */
  Start(); RtlZeroMemory(&Enable,sizeof(Enable));
  Enable.BankId=0; Enable.PinNumber=9; Enable.InterruptMode=LevelSensitive;
  Enable.Polarity=InterruptActiveHigh;
  CHECK(MgInterruptEnable(&Device,&Enable)==STATUS_SUCCESS);
  Enable.BankId=MG_PMIC_IRQ_BANK; Enable.PinNumber=MG_PMIC_IRQ_NUMBER;
  CHECK(MgInterruptEnable(&Device,&Enable)==STATUS_SUCCESS);
  Registers[1][0x300/4+MG_PMIC_EINT_BANK]&=~MG_PMIC_EINT_BIT; DropEintWrite=1;
  Mask.BankId=MG_PMIC_IRQ_BANK; Mask.PinMask=Logical; Mask.FailedMask=0;
  CHECK(MgInterruptMask(&Device,&Mask)==STATUS_IO_DEVICE_ERROR && Mask.FailedMask==Logical &&
        Device.Core.Active && Device.Core.PmicInterrupt.TriggerFault &&
        !(Registers[1][0x80/4+MG_PMIC_EINT_BANK]&MG_PMIC_EINT_BIT) &&
        !(Registers[1][0x80/4]&(1U<<9)));
  Active.BankId=MG_PMIC_IRQ_BANK; Active.EnabledMask=Logical; Active.ActiveMask=~0ULL;
  CHECK(MgActiveInterrupts(&Device,&Active)==STATUS_SUCCESS && !Active.ActiveMask &&
        (Registers[1][0x80/4+MG_PMIC_EINT_BANK]&MG_PMIC_EINT_BIT));
  CHECK(MgControllerStop(&Device,FALSE,WdfPowerDeviceD3Final)==STATUS_SUCCESS);
  CHECK(StopAndReleaseController()==STATUS_SUCCESS && Unmaps==MG_SPACES);

  /* A failed GPIO9 ACK is explicitly masked; GPIO10 stays serviceable. */
  Start(); RtlZeroMemory(&Enable,sizeof(Enable));
  Enable.BankId=0; Enable.PinNumber=9; Enable.InterruptMode=LevelSensitive;
  Enable.Polarity=InterruptActiveHigh;
  CHECK(MgInterruptEnable(&Device,&Enable)==STATUS_SUCCESS);
  Enable.PinNumber=10; CHECK(MgInterruptEnable(&Device,&Enable)==STATUS_SUCCESS);
  /* Register writes are void in WDK; inject a failing core I/O backend to
   * verify the GpioClx error contract without fabricating a WDK return. */
  MG_IO OriginalIo=Device.Core.Io;
  Device.Core.Io=(MG_IO){NULL,FakeRead,FakeWrite};
  Registers[1][0]|=(1U<<9)|(1U<<10); FailOperation=Operations+1;
  Clear.BankId=0; Clear.ClearActiveMask=1U<<9; Clear.FailedClearMask=0;
  CHECK(MgClearInterrupts(&Device,&Clear)==STATUS_IO_DEVICE_ERROR &&
        Clear.FailedClearMask==(1U<<9) && Device.Core.Active &&
        Device.Core.FaultedIrq[0]==(1U<<9) && (Registers[1][0x80/4]&(1U<<9)) &&
        !(Registers[1][0x80/4]&(1U<<10)));
  FailOperation=0; Active.BankId=0; Active.EnabledMask=(1U<<9)|(1U<<10); Active.ActiveMask=0;
  CHECK(MgActiveInterrupts(&Device,&Active)==STATUS_SUCCESS && Active.ActiveMask==(1U<<10));
  Enable.PinNumber=9; CHECK(MgInterruptUnmask(&Device,&Enable)==STATUS_DEVICE_NOT_READY);
  Device.Core.Io=OriginalIo;
  Disable.BankId=0; Disable.PinNumber=9;
  CHECK(MgInterruptDisable(&Device,&Disable)==STATUS_SUCCESS && !Device.Core.FaultedIrq[0]);
  CHECK(MgControllerStop(&Device,FALSE,WdfPowerDeviceD3Final)==STATUS_SUCCESS);
  CHECK(StopAndReleaseController()==STATUS_SUCCESS && Unmaps==MG_SPACES);

  /* If the mask write fails, FailedMask remains set and the actual
   * unmasked line is not reported as safely isolated. */
  Start(); RtlZeroMemory(&Enable,sizeof(Enable));
  Enable.BankId=0; Enable.PinNumber=9; Enable.InterruptMode=LevelSensitive;
  Enable.Polarity=InterruptActiveHigh;
  CHECK(MgInterruptEnable(&Device,&Enable)==STATUS_SUCCESS);
  Enable.PinNumber=10; CHECK(MgInterruptEnable(&Device,&Enable)==STATUS_SUCCESS);
  OriginalIo=Device.Core.Io; Device.Core.Io=(MG_IO){NULL,FakeRead,FakeWrite};
  Registers[1][0]|=(1U<<9)|(1U<<10);
  Mask.BankId=0; Mask.PinMask=1U<<9; Mask.FailedMask=0;
  FailOperation=Operations+1; FailOperation2=Operations+2;
  CHECK(MgInterruptMask(&Device,&Mask)==STATUS_IO_DEVICE_ERROR && Mask.FailedMask==(1U<<9) &&
        Device.Core.Active && Device.Core.FaultedIrq[0]==(1U<<9) &&
        !(Registers[1][0x80/4]&((1U<<9)|(1U<<10))));
  FailOperation=FailOperation2=0;
  Active.BankId=0; Active.EnabledMask=(1U<<9)|(1U<<10); Active.ActiveMask=0;
  CHECK(MgActiveInterrupts(&Device,&Active)==STATUS_SUCCESS && Active.ActiveMask==(1U<<10) &&
        (Registers[1][0x80/4]&(1U<<9)) && !(Registers[1][0x80/4]&(1U<<10)));
  Device.Core.Io=OriginalIo;
  CHECK(MgControllerStop(&Device,FALSE,WdfPowerDeviceD3Final)==STATUS_SUCCESS);
  CHECK(StopAndReleaseController()==STATUS_SUCCESS && Unmaps==MG_SPACES);

  /* Mask and unmask failures report the named line while another still runs. */
  for (unsigned Phase=0;Phase<2;Phase++) {
    Start(); RtlZeroMemory(&Enable,sizeof(Enable));
    Enable.BankId=0; Enable.PinNumber=9; Enable.InterruptMode=LevelSensitive;
    Enable.Polarity=InterruptActiveHigh;
    CHECK(MgInterruptEnable(&Device,&Enable)==STATUS_SUCCESS);
    Enable.PinNumber=10; CHECK(MgInterruptEnable(&Device,&Enable)==STATUS_SUCCESS);
    Mask.BankId=0; Mask.PinMask=1U<<9; Mask.FailedMask=0;
    if (Phase) CHECK(MgInterruptMask(&Device,&Mask)==STATUS_SUCCESS);
    DropEintWrite=1; Enable.PinNumber=9;
    if (Phase) CHECK(MgInterruptUnmask(&Device,&Enable)==STATUS_IO_DEVICE_ERROR);
    else CHECK(MgInterruptMask(&Device,&Mask)==STATUS_IO_DEVICE_ERROR && Mask.FailedMask==(1U<<9));
    CHECK(Device.Core.Active && Device.Core.FaultedIrq[0]==(1U<<9) &&
          !!(Registers[1][0x80/4]&(1U<<9))==!!Phase && !(Registers[1][0x80/4]&(1U<<10)));
    Registers[1][0]|=(1U<<9)|(1U<<10);
    Active.BankId=0; Active.EnabledMask=(1U<<9)|(1U<<10); Active.ActiveMask=0;
    CHECK(MgActiveInterrupts(&Device,&Active)==STATUS_SUCCESS && Active.ActiveMask==(1U<<10) &&
          (Registers[1][0x80/4]&(1U<<9)));
    CHECK(MgControllerStop(&Device,FALSE,WdfPowerDeviceD3Final)==STATUS_SUCCESS);
    CHECK(StopAndReleaseController()==STATUS_SUCCESS && Unmaps==MG_SPACES);
  }

  Start(); Enable.BankId=MG_PMIC_IRQ_BANK; Enable.PinNumber=MG_PMIC_IRQ_NUMBER;
  Enable.InterruptMode=LevelSensitive; Enable.Polarity=InterruptActiveHigh;
  CHECK(MgInterruptEnable(&Device,&Enable)==STATUS_SUCCESS);
  DropEintWrite=1;
  CHECK(MgControllerStop(&Device,FALSE,WdfPowerDeviceD3Final)==STATUS_IO_DEVICE_ERROR &&
        Device.Core.PmicInterrupt.Saved && !Device.Core.Active && Device.SeenStart);
  CHECK(MgControllerStop(&Device,FALSE,WdfPowerDeviceD3Final)==STATUS_SUCCESS &&
        !Device.Core.PmicInterrupt.Saved && !Device.SeenStart &&
        (Registers[1][0x80/4+MG_PMIC_EINT_BANK]&MG_PMIC_EINT_BIT));
  CHECK(StopAndReleaseController()==STATUS_SUCCESS && Unmaps==MG_SPACES);
}
static void PmicGateMachineCode(void) {
  MTK_PMIC_IRQ_GATE_INTERFACE *Interface=&PmicGateInterface;
  GPIO_ENABLE_INTERRUPT_PARAMETERS Enable={0};
  GPIO_MASK_INTERRUPT_PARAMETERS Mask={0};
  const unsigned Bank=MG_PMIC_EINT_BANK;
  const uint32_t Bit=MG_PMIC_EINT_BIT;
  const uint32_t NeighborBit=1U<<8;
  ULONGLONG Token=0,Other=0,Previous;
  unsigned Before;
  PVOID Context;

  Init();
  Context=Interface->Header.Context;
  Interface->Header.InterfaceReference(Context);
  CHECK(Interface->Acquire(Context,&Token)==STATUS_DEVICE_NOT_READY && !Token && !Operations);
  Prepare();
  CHECK(MgControllerStart(&Device,FALSE,WdfPowerDeviceD3Final)==STATUS_SUCCESS);
  Enable.BankId=Mask.BankId=MG_PMIC_IRQ_BANK;
  Enable.PinNumber=MG_PMIC_IRQ_NUMBER;
  Enable.InterruptMode=LevelSensitive; Enable.Polarity=InterruptActiveHigh;
  Mask.PinMask=1UL<<MG_PMIC_IRQ_NUMBER;
  Before=Operations;
  CHECK(Interface->Acquire(Context,&Token)==STATUS_DEVICE_NOT_READY && !Token && Operations==Before);
  CHECK(MgInterruptEnable(&Device,&Enable)==STATUS_SUCCESS);
  Registers[1][0x80/4+Bank]&=~NeighborBit;
  Before=Operations;
  CurrentIrql=APC_LEVEL;
  CHECK(Interface->Acquire(Context,&Token)==STATUS_INVALID_DEVICE_STATE && Operations==Before);
  CurrentIrql=PASSIVE_LEVEL;
  /* Another thread holds both unrelated mutexes. Neither is on the gate path,
   * and exhausting the other interfaces' token space cannot block this one. */
  MgAcquireInterfaceLock(&Lna);
  MgAcquireConfigurationLock(&Device);
  Lna.NextToken=MAXULONGLONG;
  CHECK(Interface->Acquire(Context,&Token)==STATUS_SUCCESS && Token && Device.PmicGateToken==Token);
  CHECK(Interface->Release(Context,Token)==STATUS_SUCCESS && !Device.PmicGateToken);
  CHECK(InterfaceMutexDepth==1 && ConfigurationMutexDepth==1 && Lna.NextToken==MAXULONGLONG);
  MgReleaseConfigurationLock(&Device);
  KeReleaseMutex(&Lna.Gate,FALSE);
  CHECK(!LockDepth && !InterfaceMutexDepth && !ConfigurationMutexDepth);
  Previous=Token;
  CHECK(Interface->Acquire(Context,&Token)==STATUS_SUCCESS && Token>Previous && Device.PmicGateToken==Token);
  CHECK((Registers[1][0x80/4+Bank]&(Bit|NeighborBit))==Bit && !Device.Core.Pin[137].Saved);
  Before=Operations;
  CHECK(Interface->Acquire(Context,&Other)==STATUS_DEVICE_BUSY && !Other && Operations==Before);
  CHECK(Interface->Release(Context,Token+1)==STATUS_INVALID_PARAMETER && Operations==Before);
  CHECK(MgInterruptMask(&Device,&Mask)==STATUS_SUCCESS);
  Registers[1][0xa00/4+Bank]=Bit|NeighborBit;
  CHECK(Interface->Release(Context,Token)==STATUS_DEVICE_BUSY && Device.PmicGateToken==Token);
  CHECK(MgInterruptUnmask(&Device,&Enable)==STATUS_SUCCESS && (Registers[1][0x80/4+Bank]&Bit));
  CHECK(Interface->Release(Context,Token)==STATUS_DEVICE_BUSY && Device.PmicGateToken==Token);
  Registers[1][0xa00/4+Bank]=NeighborBit;
  CHECK(Interface->Release(Context,Token)==STATUS_SUCCESS && !Device.PmicGateToken);
  CHECK(!(Registers[1][0x80/4+Bank]&(Bit|NeighborBit)));
  Registers[1][0x80/4+Bank]|=NeighborBit;

  Previous=Token;
  CHECK(Interface->Acquire(Context,&Token)==STATUS_SUCCESS && Token>Previous);
  CHECK(MgControllerStop(&Device,TRUE,WdfPowerDeviceD3)==STATUS_SUCCESS && Device.PmicGateToken==Token);
  Before=Operations;
  CHECK(Interface->Release(Context,Token)==STATUS_DEVICE_NOT_READY && Operations==Before);
  CHECK(MgControllerStart(&Device,TRUE,WdfPowerDeviceD3)==STATUS_SUCCESS);
  CHECK(MgInterruptUnmask(&Device,&Enable)==STATUS_SUCCESS && (Registers[1][0x80/4+Bank]&Bit));
  PmicBankRace=PmicDisableBeforeBank;
  CHECK(Interface->Release(Context,Token)==STATUS_DEVICE_NOT_READY && PmicBankRace==PmicNoRace &&
        !Device.PmicGateToken && !Device.Core.PmicInterrupt.Saved && Operations==PmicBankRaceOperations);
  CHECK(MgInterruptEnable(&Device,&Enable)==STATUS_SUCCESS);
  CHECK(Interface->Acquire(Context,&Other)==STATUS_SUCCESS && Other>Token);
  Before=Operations;
  CHECK(Interface->Release(Context,Token)==STATUS_INVALID_PARAMETER && Operations==Before);
  CHECK(Interface->Release(Context,Other)==STATUS_SUCCESS);
  Before=Operations;
  PmicBankRace=PmicCloseBeforeBank;
  CHECK(Interface->Acquire(Context,&Token)==STATUS_DEVICE_NOT_READY && PmicBankRace==PmicNoRace &&
        !Token && !Device.PmicGateToken && Lna.PmicGateGeneration==Other && Operations==Before);
  CHECK(StopAndReleaseController()==STATUS_SUCCESS && Unmaps==MG_SPACES);
  Before=Operations;
  CHECK(Interface->Acquire(Context,&Token)==STATUS_DEVICE_NOT_READY && !Token && Operations==Before);

  Maps=Unmaps=0;
  ResetRegisters();
  Prepare();
  CHECK(MgControllerStart(&Device,FALSE,WdfPowerDeviceD3Final)==STATUS_SUCCESS);
  CHECK(MgInterruptEnable(&Device,&Enable)==STATUS_SUCCESS);
  CHECK(Interface->Acquire(Context,&Token)==STATUS_SUCCESS && Token>Other);
  Before=Operations;
  CHECK(Interface->Release(Context,Other)==STATUS_INVALID_PARAMETER && Operations==Before);
  CHECK(MgControllerStop(&Device,FALSE,WdfPowerDeviceD3Final)==STATUS_SUCCESS && !Device.PmicGateToken);
  CHECK(ReleaseController()==STATUS_SUCCESS);
  Interface->Header.InterfaceDereference(Context);
  CHECK(!FrameworkReferences && !Lna.References && !ConfigurationMutexDepth && CurrentIrql==PASSIVE_LEVEL);
}
static void PmicGateDetachFence(void) {
  MTK_PMIC_IRQ_GATE_INTERFACE *Interface=&PmicGateInterface;
  GPIO_ENABLE_INTERRUPT_PARAMETERS Enable={0};
  PVOID Context;
  ULONGLONG Token,Other;
  unsigned Before,Locks;
  Enable.BankId=MG_PMIC_IRQ_BANK;
  Enable.PinNumber=MG_PMIC_IRQ_NUMBER;
  Enable.InterruptMode=LevelSensitive;
  Enable.Polarity=InterruptActiveHigh;

  Start();
  Context=Interface->Header.Context;
  Interface->Header.InterfaceReference(Context);
  CHECK(MgInterruptEnable(&Device,&Enable)==STATUS_SUCCESS);
  DetachOnPmicRelease=TRUE;
  CHECK(Interface->Acquire(Context,&Token)==STATUS_SUCCESS && Token && PmicDrainsWithCaller==1 &&
        !PmicRundownRefs && !Lna.Controller && !Device.PmicGateToken && Unmaps==MG_SPACES);
  Before=Operations; Locks=LockCalls;
  CHECK(Interface->Release(Context,Token)==STATUS_DEVICE_NOT_READY &&
        Operations==Before && LockCalls==Locks);
  Interface->Header.InterfaceDereference(Context);

  Start();
  Context=Interface->Header.Context;
  Interface->Header.InterfaceReference(Context);
  CHECK(MgInterruptEnable(&Device,&Enable)==STATUS_SUCCESS);
  CHECK(Interface->Acquire(Context,&Token)==STATUS_SUCCESS);
  Before=Operations; Locks=LockCalls;
  RemoveUnexpectedly();
  CHECK(!Device.PmicGateToken && Interface->Release(Context,Token)==STATUS_DEVICE_REMOVED &&
        Interface->Acquire(Context,&Other)==STATUS_DEVICE_REMOVED && !Other &&
        Operations==Before && LockCalls==Locks);
  CHECK(StopAndReleaseController()==STATUS_SUCCESS);
  Interface->Header.InterfaceDereference(Context);
}
/* Every successful start arms the timer; stop and release disarm it with a
 * waiting WdfTimerStop outside the callback, and a late callback never re-arms. */
static void DiagTimerLifecycle(void) {
  GPIO_ENABLE_INTERRUPT_PARAMETERS Enable={0}; GPIO_QUERY_ACTIVE_INTERRUPTS_PARAMETERS Active={0};
  MG_DIAG_PIN_RECORD Slot; unsigned Before; uint32_t Logical=1U<<MG_PMIC_IRQ_NUMBER;
  const uint32_t Seen=MG_SNAPSHOT_PENDING|MG_SNAPSHOT_MASKED|MG_SNAPSHOT_LEVEL|MG_SNAPSHOT_HIGH|
                      MG_SNAPSHOT_INPUT|MG_SNAPSHOT_NO_PAD|MG_SNAPSHOT_VALID;
  Start(); CHECK(TimerArmed && TimerStarts==1 && Device.Diag.Run==1);
  FireTimer(); CHECK(Device.Diag.Ticks==1 && TimerArmed && TimerStarts==2);
  CHECK(MgControllerStop(&Device,TRUE,WdfPowerDeviceD3)==STATUS_SUCCESS && !TimerArmed && TimerStops==1 && Device.Diag.Run==0);
  Before=Operations; TimerCallback((WDFTIMER)11);
  CHECK(!TimerArmed && TimerStarts==2 && Operations==Before && DiagWrites==3 &&
        (LastDiag.Flags&(MG_DIAG_FLAG_TRANSITION|MG_DIAG_FLAG_SAMPLED|MG_DIAG_FLAG_TIMER))==MG_DIAG_FLAG_TRANSITION);
  /* A restore start re-arms the 2 s phase from tick 0. */
  CHECK(MgControllerStart(&Device,TRUE,WdfPowerDeviceD3)==STATUS_SUCCESS && TimerArmed && TimerStarts==3 &&
        TimerDue==WDF_REL_TIMEOUT_IN_SEC(2) && Device.Diag.Ticks==0);
  CHECK(LastDiag.Starts==2 && LastDiag.LastStartStatus==STATUS_SUCCESS && (LastDiag.Flags&MG_DIAG_FLAG_SAMPLED));
  /* Release without a stop disarms too. */
  CHECK(ReleaseController()==STATUS_IO_DEVICE_ERROR && TimerStops==2 && !TimerArmed && Device.Diag.Run==0);
  Start(); CHECK(StopAndReleaseController()==STATUS_SUCCESS && TimerStops==1 && !TimerArmed);
  /* Without a timer the start record is still written. */
  Init(); TimerCreateStatus=STATUS_INSUFFICIENT_RESOURCES; Prepare();
  CHECK(TimerCreates==1 && !Device.Diag.Timer);
  CHECK(MgControllerStart(&Device,FALSE,WdfPowerDeviceD3Final)==STATUS_SUCCESS && !TimerArmed && TimerStarts==0);
  CHECK(DiagWrites==1 && LastDiag.TimerStatus==STATUS_INSUFFICIENT_RESOURCES && !(LastDiag.Flags&MG_DIAG_FLAG_TIMER));
  CHECK(StopAndReleaseController()==STATUS_SUCCESS && TimerStops==0);
  /* The PMIC route is tracked under its logical pin and sampled without a pad read. */
  Start(); Enable.BankId=MG_PMIC_IRQ_BANK; Enable.PinNumber=MG_PMIC_IRQ_NUMBER;
  Enable.InterruptMode=LevelSensitive; Enable.Polarity=InterruptActiveHigh;
  CHECK(MgInterruptEnable(&Device,&Enable)==STATUS_SUCCESS && Device.Diag.Pins[0].Key==MG_PMIC_IRQ_PIN+1);
  Registers[1][MG_PMIC_EINT_BANK]|=MG_PMIC_EINT_BIT;
  Active.BankId=MG_PMIC_IRQ_BANK; Active.EnabledMask=(ULONG64)Logical;
  CHECK(MgActiveInterrupts(&Device,&Active)==STATUS_SUCCESS && Active.ActiveMask==Logical && Device.Diag.Pins[0].Hits==1);
  Before=Operations; GpioOperations=0; FireTimer(); Slot=LastDiag.Pins[0];
  CHECK(Slot.Pin==MG_PMIC_IRQ_PIN && Slot.Hits==1 && Operations==Before+6 && GpioOperations==0);
  CHECK(Slot.Samples==1 && Slot.PendingSamples==1 && Slot.DinHighSamples==0 && Slot.DinTransitions==0);
  CHECK((Slot.HwBits&Seen)==(MG_SNAPSHOT_PENDING|MG_SNAPSHOT_LEVEL|MG_SNAPSHOT_HIGH|MG_SNAPSHOT_NO_PAD|MG_SNAPSHOT_VALID));
  CHECK(StopAndReleaseController()==STATUS_SUCCESS && !TimerArmed);
  /* Eight slots: a ninth pin is only counted. */
  Start(); Enable.BankId=0; Enable.InterruptMode=Latched; Enable.Polarity=InterruptActiveLow;
  for (Before=0;Before<9;Before++) { Enable.PinNumber=Before; CHECK(MgInterruptEnable(&Device,&Enable)==STATUS_SUCCESS); }
  CHECK(Device.Diag.Pins[MG_DIAG_SLOTS-1].Key==MG_DIAG_SLOTS && Device.Diag.UntrackedEnables==1);
  FireTimer(); CHECK(LastDiag.UntrackedEnables==1 && LastDiag.Pins[MG_DIAG_SLOTS-1].Pin==MG_DIAG_SLOTS-1);
  CHECK(MgControllerStop(&Device,FALSE,WdfPowerDeviceD3Final)==STATUS_SUCCESS);
  CHECK(ReleaseController()==STATUS_SUCCESS);
}
/* GpioClx enables the emulated ActiveBoth cover line (EINT0, 10 ms debounce
 * emulated by GpioClx) as a level line and flips its polarity. The inherited
 * EINT0 debouncer is cleared for it, stays clear across flips, and comes back
 * on disable. The sampler sees the line go high and the pending status. */
static void CoverLine(void) {
  GPIO_ENABLE_INTERRUPT_PARAMETERS Enable={0}; GPIO_DISABLE_INTERRUPT_PARAMETERS Disable={0};
  GPIO_RECONFIGURE_INTERRUPTS_PARAMETERS Reconfigure={0}; GPIO_QUERY_ACTIVE_INTERRUPTS_PARAMETERS Active={0};
  MG_DIAG_PIN_RECORD Slot;
  Start(); Registers[1][0x500/4]=0x5171U; Registers[0][0x200/4]&=~1U; Registers[1][0]&=~1U;
  Enable.BankId=0; Enable.PinNumber=0; Enable.InterruptMode=LevelSensitive; Enable.Polarity=InterruptActiveHigh;
  Enable.PullConfiguration=GPIO_PIN_PULL_CONFIGURATION_DEFAULT; Enable.DebounceTimeout=1000;
  CHECK(MgInterruptEnable(&Device,&Enable)==STATUS_SUCCESS && Registers[1][0x500/4]==0x5100U);
  CHECK((Registers[1][0x140/4]&1U) && (Registers[1][0x300/4]&1U) && !(Registers[1][0x80/4]&1U));
  FireTimer(); Slot=LastDiag.Pins[0];
  CHECK(Slot.Pin==0 && !(Slot.HwBits&(MG_SNAPSHOT_DEBOUNCE|MG_SNAPSHOT_INPUT)) && (Slot.HwBits&MG_SNAPSHOT_VALID));
  CHECK(Slot.Samples==1 && Slot.DinHighSamples==0 && Slot.PendingSamples==0);
  /* Cover closes: the input goes high and the level line reports pending. */
  Registers[0][0x200/4]|=1U; Registers[1][0]|=1U;
  Active.BankId=0; Active.EnabledMask=1U;
  CHECK(MgActiveInterrupts(&Device,&Active)==STATUS_SUCCESS && Active.ActiveMask==1U);
  FireTimer(); Slot=LastDiag.Pins[0];
  CHECK(Slot.Hits==1 && Slot.Samples==2 && Slot.DinHighSamples==1 && Slot.DinTransitions==1 && Slot.PendingSamples==1);
  Reconfigure.BankId=0; Reconfigure.PinNumber=0; Reconfigure.InterruptMode=LevelSensitive;
  Reconfigure.Polarity=InterruptActiveLow;
  CHECK(MgReconfigure(&Device,&Reconfigure)==STATUS_SUCCESS && !(Registers[1][0x300/4]&1U));
  CHECK(Registers[1][0x500/4]==0x5100U);
  Disable.BankId=0; Disable.PinNumber=0;
  CHECK(MgInterruptDisable(&Device,&Disable)==STATUS_SUCCESS && Registers[1][0x500/4]==0x5171U && DebounceResets==1);
  CHECK(StopAndReleaseController()==STATUS_SUCCESS);
}
static uint32_t FunctionOriginal[MG_SPACES][MG_MMIO_LENGTH/4];
static void SetTestRawField(const MG_FIELD *F,unsigned V) {
  uint32_t Mask=((1U<<F->Width)-1U)<<F->Bit,*R=&Registers[F->Space][F->Offset/4U];
  *R=(*R&~Mask)|((V<<F->Bit)&Mask);
}
static unsigned TestMode(unsigned Pin) { return (Registers[0][0x300/4+(Pin/8)*4]>>((Pin%8)*4))&7U; }
/* MsftFunctionConfig through the actual GpioClx callbacks: GPIO128/129 camera
 * MCLK with a vendor drive byte, GPIO134/135 I2C2, GPIO138/139 I2C4, GPIO140/141 I2C5,
 * validation before MMIO,
 * ownership conflicts, rollback at every injected failure and stop restore. */
static void FunctionConfigMachineCode(void) {
  UCHAR Vendor=0x81; unsigned I,N,Count,Before,Calls; NTSTATUS S;
  GPIO_CONNECT_FUNCTION_CONFIG_PINS_PARAMETERS Connect={0};
  GPIO_DISCONNECT_FUNCTION_CONFIG_PINS_PARAMETERS Disconnect={0};
  GPIO_CONNECT_IO_PINS_PARAMETERS Io={0}; GPIO_DISCONNECT_IO_PINS_PARAMETERS IoDisconnect={0};
  PIN_NUMBER Mclk[2]={0,1},I2c[2]={10,11},Twice[2]={0,0},Shared=16,Conn=4,Wide[33]={0};
  Count=0;
  Start(); SetTestRawField(&MgPads[128].Drive,3); SetTestRawField(&MgPads[129].Drive,0);
  memcpy(FunctionOriginal,Registers,sizeof(Registers));
  Connect.BankId=4; Connect.PinNumberTable=Mclk; Connect.PinCount=2; Connect.FunctionNumber=1;
  Connect.PullConfiguration=GPIO_PIN_PULL_CONFIGURATION_NONE; Connect.VendorData=&Vendor; Connect.VendorDataLength=1;
  Calls=LockCalls;
  CHECK(MgConnectFunctionConfig(&Device,&Connect)==STATUS_SUCCESS && LockCalls==Calls+1 && !LockDepth);
  CHECK(Device.Core.Pin[128].Kind==MG_FUNCTION_KIND && Device.Core.Pin[129].Kind==MG_FUNCTION_KIND);
  CHECK(TestMode(128)==1 && TestMode(129)==1 && TestRawField(&MgPads[128].Drive)==1 && TestRawField(&MgPads[129].Drive)==1);
  CHECK(TestRawField(&MgPads[128].First)==0 && TestRawField(&MgPads[128].Second)==0 && TestRawField(&MgPads[128].Input)==1);
  /* GPIO and function connections exclude each other in both directions. */
  Io.BankId=4; Io.PinNumberTable=Mclk; Io.PinCount=1; Io.ConnectMode=ConnectModeOutput;
  IoDisconnect.BankId=4; IoDisconnect.PinNumberTable=Mclk; IoDisconnect.PinCount=1;
  Before=Operations;
  CHECK(MgConnectIo(&Device,&Io)==STATUS_INVALID_PARAMETER && MgDisconnectIo(&Device,&IoDisconnect)==STATUS_INVALID_PARAMETER);
  CHECK(MgConnectFunctionConfig(&Device,&Connect)==STATUS_DEVICE_BUSY && Operations==Before);
  Disconnect.BankId=4; Disconnect.PinNumberTable=Mclk; Disconnect.PinCount=2;
  CHECK(MgDisconnectFunctionConfig(&Device,&Disconnect)==STATUS_SUCCESS);
  CHECK(!Device.Core.Pin[128].Saved && !Device.Core.Pin[129].Saved && !memcmp(Registers,FunctionOriginal,sizeof(Registers)));
  Before=Operations; CHECK(MgDisconnectFunctionConfig(&Device,&Disconnect)==STATUS_INVALID_PARAMETER && Operations==Before);
  CHECK(MgConnectIo(&Device,&Io)==STATUS_SUCCESS);
  Connect.PinCount=1; Before=Operations;
  CHECK(MgConnectFunctionConfig(&Device,&Connect)==STATUS_DEVICE_BUSY && MgDisconnectFunctionConfig(&Device,&Disconnect)==STATUS_INVALID_PARAMETER);
  CHECK(Operations==Before && MgDisconnectIo(&Device,&IoDisconnect)==STATUS_SUCCESS);
  CHECK(!memcmp(Registers,FunctionOriginal,sizeof(Registers)));
  /* I2C4 SCL/SDA keep the inherited pulls and drive. */
  Connect.PinNumberTable=I2c; Connect.PinCount=2; Connect.PullConfiguration=GPIO_PIN_PULL_CONFIGURATION_DEFAULT;
  Connect.VendorData=NULL; Connect.VendorDataLength=0;
  CHECK(MgConnectFunctionConfig(&Device,&Connect)==STATUS_SUCCESS && TestMode(138)==1 && TestMode(139)==1);
  CHECK(!Device.Core.Pin[138].SavedDrive && TestRawField(&MgPads[138].First)==((FunctionOriginal[MgPads[138].First.Space][MgPads[138].First.Offset/4]>>MgPads[138].First.Bit)&1U));
  Disconnect.PinNumberTable=I2c; Disconnect.PinCount=2;
  CHECK(MgDisconnectFunctionConfig(&Device,&Disconnect)==STATUS_SUCCESS && !memcmp(Registers,FunctionOriginal,sizeof(Registers)));
  /* I2C2 is bank 4 pins 6/7 and must restore the inherited pad state. */
  I2c[0]=6; I2c[1]=7;
  CHECK(MgConnectFunctionConfig(&Device,&Connect)==STATUS_SUCCESS && TestMode(134)==1 && TestMode(135)==1);
  CHECK(!Device.Core.Pin[134].SavedDrive && !Device.Core.Pin[135].SavedDrive);
  CHECK(MgDisconnectFunctionConfig(&Device,&Disconnect)==STATUS_SUCCESS && !memcmp(Registers,FunctionOriginal,sizeof(Registers)));
  /* Display bridge on I2C5, bank 4 pins 12/13. I2C6 stays untouched. */
  unsigned Scl6=TestMode(142),Sda6=TestMode(143);
  I2c[0]=12; I2c[1]=13;
  CHECK(MgConnectFunctionConfig(&Device,&Connect)==STATUS_SUCCESS && TestMode(140)==1 && TestMode(141)==1);
  CHECK(!Device.Core.Pin[140].SavedDrive && !Device.Core.Pin[141].SavedDrive);
  CHECK(TestMode(142)==Scl6 && TestMode(143)==Sda6);
  CHECK(MgDisconnectFunctionConfig(&Device,&Disconnect)==STATUS_SUCCESS && !memcmp(Registers,FunctionOriginal,sizeof(Registers)));
  /* Every malformed request fails before MMIO. */
  Before=Operations; Calls=LockCalls;
  CHECK(MgConnectFunctionConfig(&Device,NULL)==STATUS_INVALID_PARAMETER && MgDisconnectFunctionConfig(&Device,NULL)==STATUS_INVALID_PARAMETER);
  Connect.PinNumberTable=Mclk; Connect.PinCount=1;
  for (I=0;I<12;I++) {
    GPIO_CONNECT_FUNCTION_CONFIG_PINS_PARAMETERS Bad=Connect; UCHAR Byte=0;
    NTSTATUS Expected=STATUS_NOT_SUPPORTED;
    switch (I) {
      case 0: Bad.FunctionNumber=0; break;
      case 1: Bad.FunctionNumber=8; break;
      case 2: Bad.PullConfiguration=4; break;
      case 3: Bad.ConnectFlags.AsULONG=1; break;
      case 4: Byte=0x81; Bad.VendorData=&Byte; Bad.VendorDataLength=2; break;
      case 5: Byte=0x01; Bad.VendorData=&Byte; Bad.VendorDataLength=1; break;
      case 6: Byte=0x88; Bad.VendorData=&Byte; Bad.VendorDataLength=1; break;
      case 7: Bad.VendorDataLength=1; Expected=STATUS_INVALID_PARAMETER; break;
      case 8: Bad.PinNumberTable=Twice; Bad.PinCount=2; Expected=STATUS_INVALID_PARAMETER; break;
      case 9: Bad.PinCount=0; Expected=STATUS_INVALID_PARAMETER; break;
      case 10: Bad.PinNumberTable=Wide; Bad.PinCount=33; Expected=STATUS_INVALID_PARAMETER; break;
      default: Bad.BankId=5; Bad.PinNumberTable=Mclk; Mclk[0]=28; Expected=STATUS_INVALID_PARAMETER; break;
    }
    CHECK(MgConnectFunctionConfig(&Device,&Bad)==Expected);
    Mclk[0]=0;
  }
  Disconnect.PinNumberTable=Mclk; Disconnect.PinCount=1; Disconnect.DisconnectFlags.AsULONG=1;
  CHECK(MgDisconnectFunctionConfig(&Device,&Disconnect)==STATUS_INVALID_PARAMETER);
  Disconnect.DisconnectFlags.AsULONG=0; Disconnect.BankId=6;
  CHECK(MgDisconnectFunctionConfig(&Device,&Disconnect)==STATUS_INVALID_PARAMETER && Operations==Before && !LockDepth);
  Disconnect.BankId=4;
  /* A shared drive field is refused by the core before any write. */
  Connect.BankId=0; Connect.PinNumberTable=&Shared; Connect.VendorData=&Vendor; Connect.VendorDataLength=1;
  Before=Writes; CHECK(MgConnectFunctionConfig(&Device,&Connect)==STATUS_NOT_SUPPORTED && Writes==Before && !Device.Core.Pin[16].Saved);
  /* A CONN lease keeps GPIO68. */
  CHECK(MgConnPinsAcquire(&Device.Core)==MgOk);
  Connect.BankId=2; Connect.PinNumberTable=&Conn; Connect.VendorData=NULL; Connect.VendorDataLength=0;
  Before=Operations; CHECK(MgConnectFunctionConfig(&Device,&Connect)==STATUS_DEVICE_BUSY && Operations==Before);
  CHECK(MgConnPinsRelease(&Device.Core)==MgOk);
  CHECK(StopAndReleaseController()==STATUS_SUCCESS);
  /* A dropped mux or pad write on either pin of a two-pin connect leaves no
   * pin connected and every register as inherited. */
  Connect.BankId=4; Connect.PinNumberTable=Mclk; Connect.PinCount=2; Connect.VendorData=&Vendor; Connect.VendorDataLength=1;
  Connect.PullConfiguration=GPIO_PIN_PULL_CONFIGURATION_PULLUP;
  for (N=0;N<=6;N++) {
    Start(); SetTestRawField(&MgPads[128].Drive,3); SetTestRawField(&MgPads[129].Drive,3);
    memcpy(FunctionOriginal,Registers,sizeof(Registers));
    if (N) DropGpioWrite=N; else DropPadWrite=1;
    S=MgConnectFunctionConfig(&Device,&Connect); DropGpioWrite=DropPadWrite=0;
    CHECK(!LockDepth);
    if (NT_SUCCESS(S)) {
      CHECK(TestMode(128)==1 && TestMode(129)==1 && Device.Core.Pin[128].Kind==MG_FUNCTION_KIND);
      Disconnect.PinNumberTable=Mclk; Disconnect.PinCount=2;
      CHECK(MgDisconnectFunctionConfig(&Device,&Disconnect)==STATUS_SUCCESS);
    } else {
      CHECK(S==STATUS_IO_DEVICE_ERROR && Device.Core.Active); Count++;
    }
    Disconnect.PinNumberTable=Mclk; Disconnect.PinCount=1;
    CHECK(!Device.Core.Pin[128].Saved && !Device.Core.Pin[129].Saved && !memcmp(Registers,FunctionOriginal,sizeof(Registers)));
    CHECK(StopAndReleaseController()==STATUS_SUCCESS);
  }
  CHECK(Count>=3);
  /* Controller stop restores connected function pins. */
  Start(); memcpy(FunctionOriginal,Registers,sizeof(Registers));
  CHECK(MgConnectFunctionConfig(&Device,&Connect)==STATUS_SUCCESS && Device.Core.Pin[129].Saved);
  CHECK(StopAndReleaseController()==STATUS_SUCCESS && !Device.Core.Pin[128].Saved && !Device.Core.Pin[129].Saved);
  CHECK(!memcmp(Registers,FunctionOriginal,sizeof(Registers)));
  /* Surprise removal refuses both callbacks without MMIO. */
  Start(); RemoveUnexpectedly(); Before=Operations;
  CHECK(MgConnectFunctionConfig(&Device,&Connect)==STATUS_DEVICE_REMOVED && Operations==Before);
  Disconnect.PinNumberTable=Mclk; Disconnect.PinCount=2;
  CHECK(MgDisconnectFunctionConfig(&Device,&Disconnect)==STATUS_DEVICE_REMOVED && Operations==Before);
  CHECK(StopAndReleaseController()==STATUS_SUCCESS);
}
/* GpioClx supplies the first level by mask before connecting the output. */
static void FirstOutputMachineCode(void) {
  static const unsigned Lines[]={157,158,159,156,19,20,17,16,154,48,86};
  GPIO_CONNECT_IO_PINS_PARAMETERS Connect={0};
  GPIO_DISCONNECT_IO_PINS_PARAMETERS Disconnect={0};
  GPIO_WRITE_PINS_MASK_PARAMETERS Write={0};
  PIN_NUMBER Pin;
  unsigned I,High,Before;
  Connect.PinNumberTable=Disconnect.PinNumberTable=&Pin;
  Connect.PinCount=Disconnect.PinCount=1;
  Connect.ConnectMode=ConnectModeOutput;
  Start();
  for (I=0;I<RTL_NUMBER_OF(Lines);I++) for (High=0;High<=1;High++) {
    unsigned Bank=Lines[I]/32U;
    Pin=(PIN_NUMBER)(Lines[I]%32U);
    ULONG Bit=1U<<Pin;
    Write.BankId=Connect.BankId=Disconnect.BankId=(BANK_ID)Bank;
    Connect.PullConfiguration=Lines[I]==48 || Lines[I]==86?
      GPIO_PIN_PULL_CONFIGURATION_DEFAULT:GPIO_PIN_PULL_CONFIGURATION_NONE;
    uint32_t *Latch=&Registers[0][0x100/4+Bank*4];
    *Latch=(*Latch&~Bit)|(High?0:Bit);
    ULONG Original=*Latch,Direction=Registers[0][Bank*4];
    Write.SetMask=High?Bit:0; Write.ClearMask=High?0:Bit;
    Before=Operations;
    Acquire(&Device,Write.BankId);
    NTSTATUS Status=MgWritePins(&Device,&Write);
    Release(&Device,Write.BankId);
    CHECK(Status==STATUS_SUCCESS && Operations==Before && !Device.Core.Pin[Lines[I]].Saved);
    CheckOutputBit=Bit; ExpectedOutput=High?Bit:0;
    CHECK(MgConnectIo(&Device,&Connect)==STATUS_SUCCESS && !CheckOutputBit);
    CHECK((*Latch&Bit)==ExpectedOutput && (Registers[0][Bank*4]&Bit));
    Write.SetMask=High?0:Bit; Write.ClearMask=High?Bit:0;
    CHECK(MgWritePins(&Device,&Write)==STATUS_SUCCESS && *Latch==Original);
    Write.SetMask=High?Bit:0; Write.ClearMask=High?0:Bit;
    CHECK(MgWritePins(&Device,&Write)==STATUS_SUCCESS && (*Latch&Bit)==ExpectedOutput);
    CHECK(MgDisconnectIo(&Device,&Disconnect)==STATUS_SUCCESS && *Latch==Original &&
          Registers[0][Bank*4]==Direction);
  }
  CHECK(StopAndReleaseController()==STATUS_SUCCESS);
}
static void InterleavedFirstOutputs(void) {
  GPIO_CONNECT_IO_PINS_PARAMETERS Connect={0};
  GPIO_WRITE_PINS_MASK_PARAMETERS Write={0};
  PIN_NUMBER Pin=31;
  const ULONG A=1U<<29,B=1U<<30,Existing=1U<<31,Input=1U<<28;
  uint32_t *Latch=&Registers[0][0x100/4+4*4];
  Connect.BankId=Write.BankId=4;
  Connect.PinNumberTable=&Pin; Connect.PinCount=1; Connect.ConnectMode=ConnectModeOutput;
  Start();
  *Latch=(*Latch&~(A|Existing))|B;
  CHECK(MgConnectIo(&Device,&Connect)==STATUS_SUCCESS);
  unsigned Before=Operations;
  Write.SetMask=A;
  CHECK(MgWritePins(&Device,&Write)==STATUS_SUCCESS && Operations==Before);
  Write.SetMask=0; Write.ClearMask=B;
  CHECK(MgWritePins(&Device,&Write)==STATUS_SUCCESS && Operations==Before);
  Write.SetMask=Existing; Write.ClearMask=0;
  CHECK(MgWritePins(&Device,&Write)==STATUS_SUCCESS && (*Latch&(A|B|Existing))==(B|Existing));
  Pin=28; Connect.ConnectMode=ConnectModeInput;
  CHECK(MgConnectIo(&Device,&Connect)==STATUS_SUCCESS);
  Before=Operations;
  Write.SetMask=Input; Write.ClearMask=Existing;
  CHECK(MgWritePins(&Device,&Write)==STATUS_INVALID_PARAMETER && Operations==Before);
  Write.SetMask=A; Write.ClearMask=A;
  CHECK(MgWritePins(&Device,&Write)==STATUS_INVALID_PARAMETER && Operations==Before);
  Write.SetMask=1ULL<<32; Write.ClearMask=0;
  CHECK(MgWritePins(&Device,&Write)==STATUS_INVALID_PARAMETER && Operations==Before);
  Pin=30; Connect.ConnectMode=ConnectModeOutput;
  CHECK(MgConnectIo(&Device,&Connect)==STATUS_SUCCESS && !(*Latch&B) && !(*Latch&A));
  Pin=29;
  CHECK(MgConnectIo(&Device,&Connect)==STATUS_SUCCESS && (*Latch&(A|B|Existing))==(A|Existing));
  CHECK(StopAndReleaseController()==STATUS_SUCCESS && (*Latch&(A|B|Existing))==B);

  /* A rejected connect consumes only its own initial level. */
  Start(); *Latch&=~(A|B); Write.SetMask=A|B;
  CHECK(MgWritePins(&Device,&Write)==STATUS_SUCCESS && !(*Latch&(A|B)));
  Connect.DriveStrength=1;
  CHECK(MgConnectIo(&Device,&Connect)==STATUS_NOT_SUPPORTED && !(*Latch&(A|B)));
  Connect.DriveStrength=0;
  CHECK(MgConnectIo(&Device,&Connect)==STATUS_SUCCESS && !(*Latch&A));
  Pin=30;
  CHECK(MgConnectIo(&Device,&Connect)==STATUS_SUCCESS && (*Latch&B));
  CHECK(StopAndReleaseController()==STATUS_SUCCESS);

  /* Lost latch write: fail the connection before enabling the output. */
  Start(); Pin=29; *Latch&=~A; Write.SetMask=A;
  Registers[0][4*4]&=~A;
  CHECK(MgWritePins(&Device,&Write)==STATUS_SUCCESS && !(*Latch&A));
  DropGpioWrite=3;
  CHECK(MgConnectIo(&Device,&Connect)==STATUS_IO_DEVICE_ERROR && !DropGpioWrite);
  CHECK(!(*Latch&A) && !(Registers[0][4*4]&A) && !Device.Core.Pin[157].Saved);
  CHECK(StopAndReleaseController()==STATUS_SUCCESS);
}

int TestMain(void) {
  unsigned I,Before; ULONG64 Values;
  CLIENT_CONTROLLER_BASIC_INFORMATION Info;
  GPIO_ENABLE_INTERRUPT_PARAMETERS Enable={0}; GPIO_DISABLE_INTERRUPT_PARAMETERS Disable={0};
  GPIO_MASK_INTERRUPT_PARAMETERS Mask={0}; GPIO_QUERY_ACTIVE_INTERRUPTS_PARAMETERS Active={0};
  GPIO_CLEAR_ACTIVE_INTERRUPTS_PARAMETERS Clear={0};
  GPIO_RECONFIGURE_INTERRUPTS_PARAMETERS Reconfigure={0};
  GPIO_CONNECT_IO_PINS_PARAMETERS Connect={0}; GPIO_DISCONNECT_IO_PINS_PARAMETERS Disconnect={0};
  GPIO_READ_PINS_MASK_PARAMETERS Read={0}; GPIO_WRITE_PINS_MASK_PARAMETERS Write={0}; PIN_NUMBER Pins[2]={24,25};
  Failure=Checks=0;
  {
    UCHAR Storage[sizeof(ACPI_METHOD_ARGUMENT)+sizeof(ULONGLONG)]={0};
    PACPI_METHOD_ARGUMENT A=(PACPI_METHOD_ARGUMENT)Storage;
    ULONG Small=0x89abcdef,Parsed;ULONGLONG Wide=MAXULONG;
    A->Type=ACPI_METHOD_ARGUMENT_INTEGER;A->DataLength=sizeof(Small);for(ULONG J=0;J<sizeof(Small);++J)A->Data[J]=((const UCHAR *)&Small)[J];
    CHECK(MgFirmwareInteger32(A,&Parsed)&&Parsed==Small);
    A->DataLength=sizeof(Wide);for(ULONG J=0;J<sizeof(Wide);++J)A->Data[J]=((const UCHAR *)&Wide)[J];
    CHECK(MgFirmwareInteger32(A,&Parsed)&&Parsed==MAXULONG);
    Wide=(ULONGLONG)MAXULONG+1;for(ULONG J=0;J<sizeof(Wide);++J)A->Data[J]=((const UCHAR *)&Wide)[J];
    CHECK(!MgFirmwareInteger32(A,&Parsed));A->DataLength=6;CHECK(!MgFirmwareInteger32(A,&Parsed));
    A->Type=ACPI_METHOD_ARGUMENT_BUFFER;A->DataLength=sizeof(Small);CHECK(!MgFirmwareInteger32(A,&Parsed));
  }
  Table[WdfDeviceInitAssignWdmIrpPreprocessCallbackTableIndex]=(WDFFUNC)AssignPreprocess;
  Table[WdfDeviceInitRegisterPnpStateChangeCallbackTableIndex]=(WDFFUNC)RegisterPnpState;
  Table[WdfDeviceCreateTableIndex]=(WDFFUNC)DeviceCreate;
  Table[WdfObjectAllocateContextTableIndex]=(WDFFUNC)AllocateContext;
  Table[WdfObjectGetTypedContextWorkerTableIndex]=(WDFFUNC)GetContext;
  Table[WdfDeviceAddQueryInterfaceTableIndex]=(WDFFUNC)AddQuery;
  Table[WdfDeviceCreateDeviceInterfaceTableIndex]=(WDFFUNC)AddDeviceInterface;
  Table[WdfObjectReferenceActualTableIndex]=(WDFFUNC)ObjectReference;
  Table[WdfObjectDereferenceActualTableIndex]=(WDFFUNC)ObjectDereference;
  Table[WdfDeviceSetStaticStopRemoveTableIndex]=(WDFFUNC)StopRemove;
  GpioClxExportedInterfaces[AddDevicePreDeviceCreateIndex]=(PGPIO_CLX_EXPORTED_INTERFACES)AddPre;
  GpioClxExportedInterfaces[AddDevicePostDeviceCreateIndex]=(PGPIO_CLX_EXPORTED_INTERFACES)AddPost;
  Table[WdfCmResourceListGetCountTableIndex]=(WDFFUNC)ResourceCount;
  Table[WdfCmResourceListGetDescriptorTableIndex]=(WDFFUNC)Resource;
  Table[WdfDeviceGetIoTargetTableIndex]=(WDFFUNC)IoTarget;
  Table[WdfIoTargetSendIoctlSynchronouslyTableIndex]=(WDFFUNC)Ioctl;
  Table[WdfTimerCreateTableIndex]=(WDFFUNC)TimerCreate;
  Table[WdfTimerStartTableIndex]=(WDFFUNC)TimerStart;
  Table[WdfTimerStopTableIndex]=(WDFFUNC)TimerStop;
  GpioClxExportedInterfaces[AcquireInterruptLockIndex]=(PGPIO_CLX_EXPORTED_INTERFACES)Acquire;
  GpioClxExportedInterfaces[ReleaseInterruptLockIndex]=(PGPIO_CLX_EXPORTED_INTERFACES)Release;
  CHECK(MgInformation(NULL,&Info)==STATUS_SUCCESS && Info.TotalPins==MG_TOTAL_PINS &&
        Info.NumberOfPinsPerBank==32 && MG_BANKS==6 && MG_PINS==188);
  CHECK(Info.Flags.MemoryMappedController && Info.Flags.FormatIoRequestsAsMasks && Info.Flags.EmulateActiveBoth && Info.Flags.EmulateDebouncing);
  CHECK(!Info.Flags.DeviceIdlePowerMgmtSupported && !Info.Flags.BankIdlePowerMgmtSupported);
  ReleaseLifetimeMachineCode();
  for (I=0;I<7;I++) {
    Init();
    switch (I) {
      case 0: RawResources[0].u.Memory.Start.QuadPart++; break;
      case 1: TranslatedResources[1].u.Memory.Length--; break;
      case 2: RawResources[MG_SPACES].u.Interrupt.Vector++; break;
      case 3: RawResources[MG_SPACES].Flags=CM_RESOURCE_INTERRUPT_LATCHED; break;
      case 4: TranslatedResources[MG_SPACES].ShareDisposition=CmResourceShareDeviceExclusive; break;
      case 5: RawCount--; break;
      case 6: TranslatedResources[MG_SPACES+MG_BANKS-1].Type=CmResourceTypeMemory; break;
    }
    CHECK(MgPrepare((WDFDEVICE)7,&Device,(WDFCMRESLIST)1,(WDFCMRESLIST)2)==STATUS_DEVICE_CONFIGURATION_ERROR && Maps==0 && Writes==0);
  }
  Init(); MapFailure=2; CHECK(MgPrepare((WDFDEVICE)7,&Device,(WDFCMRESLIST)1,(WDFCMRESLIST)2)==STATUS_INSUFFICIENT_RESOURCES);
  CHECK(Maps==2 && Unmaps==1 && !Device.Registers[0] && !Device.Registers[1]);
  for (I=1;I<=MG_SPACES;I++) {
    Init(); MapFailure=I;
    CHECK(MgPrepare((WDFDEVICE)7,&Device,(WDFCMRESLIST)1,(WDFCMRESLIST)2)==STATUS_INSUFFICIENT_RESOURCES);
    CHECK(Maps==I && Unmaps==I-1 && Writes==0);
  }
  for (I=1;I<=8;I++) {
    Init(); Prepare(); AcpiVariant=I;
    CHECK(!NT_SUCCESS(MgControllerStart(&Device,FALSE,WdfPowerDeviceD3Final)) && !Device.Core.Active && !Device.SeenStart && Writes==0);
    CHECK(StopAndReleaseController()==STATUS_SUCCESS && Unmaps==MG_SPACES);
  }
  Init(); Prepare(); AcpiStatus=STATUS_IO_TIMEOUT;
  CHECK(MgControllerStart(&Device,FALSE,WdfPowerDeviceD3Final)==STATUS_IO_TIMEOUT && Writes==0);
  /* A failed start is recorded, without MMIO sampling, and leaves the timer idle. */
  CHECK(TimerCreates==1 && DiagWrites==1 && LastDiag.Starts==1 && LastDiag.LastStartStatus==STATUS_IO_TIMEOUT);
  CHECK(LastDiag.Flags==MG_DIAG_FLAG_TRANSITION && !TimerArmed && TimerStarts==0);
  Start(); CHECK(Ioctls==1 && Device.SeenStart && Device.Core.Active);
  /* A successful start writes the record once and arms the 2 s passive timer. */
  CHECK(TimerCreates==1 && DiagWrites==1 && LastDiag.Version==MG_DIAG_VERSION && LastDiag.Size==sizeof(MG_DIAG_RECORD));
  CHECK(LastDiag.Size==560 && LastDiag.Writes==1 && LastDiag.Starts==1 && LastDiag.LastStartStatus==STATUS_SUCCESS);
  CHECK(LastDiag.SlotCount==MG_DIAG_SLOTS && LastDiag.TimerStatus==STATUS_SUCCESS && LastDiag.Ticks==0);
  CHECK(LastDiag.Flags==(MG_DIAG_FLAG_ACTIVE|MG_DIAG_FLAG_TIMER|MG_DIAG_FLAG_SAMPLED));
  CHECK(LastDiag.Pins[0].Pin==MAXULONG && LastDiag.Pins[MG_DIAG_SLOTS-1].Pin==MAXULONG && LastDiag.Pins[0].HwBits==0);
  CHECK(LastDiag.Pins[0].Samples==0 && LastDiag.Pins[0].DinTransitions==0);
  CHECK(TimerArmed && TimerStarts==1 && TimerDue==WDF_REL_TIMEOUT_IN_SEC(2) && TimerContext.Controller==&Device);
  Before=Writes; Mask.BankId=5; Clear.BankId=5;
  CHECK(MgInterruptMask(&Device,&Mask)==STATUS_SUCCESS && MgClearInterrupts(&Device,&Clear)==STATUS_SUCCESS && Writes==Before);
  Mask.BankId=Clear.BankId=0;
  Enable.PinNumber=9; Enable.InterruptMode=LevelSensitive; Enable.Polarity=InterruptActiveLow;
  CHECK(MgInterruptEnable(&Device,&Enable)==STATUS_SUCCESS && LockCalls==1 && LockDepth==0);
  CHECK(!(Registers[1][0x80/4]&(1U<<9)) && (Registers[1][0x140/4]&(1U<<9)) && !(Registers[1][0x300/4]&(1U<<9)));
  /* The first enable of a pin claims a diagnostic slot. */
  CHECK(Device.Diag.Pins[0].Key==10 && Device.Diag.Pins[1].Key==0 && Device.Diag.Pins[0].Enables==1);
  CHECK(Device.Diag.Pins[0].Mode==LevelSensitive && Device.Diag.Pins[0].Polarity==InterruptActiveLow &&
        Device.Diag.Pins[0].LastEnableStatus==STATUS_SUCCESS && DiagWrites==1);
  Registers[1][0]=(1U<<9)|(1U<<10); Active.EnabledMask=UINT32_MAX;
  CHECK(MgActiveInterrupts(&Device,&Active)==STATUS_SUCCESS && Active.ActiveMask==(1U<<9));
  CHECK(Device.Diag.ActiveQueries==1 && Device.Diag.ActiveQueriesWithBits==1 && Device.Diag.Pins[0].Hits==1);
  Mask.PinMask=1U<<9; CHECK(MgInterruptMask(&Device,&Mask)==STATUS_SUCCESS && !Mask.FailedMask);
  CHECK(MgActiveInterrupts(&Device,&Active)==STATUS_SUCCESS && Active.ActiveMask==0);
  CHECK(MgInterruptUnmask(&Device,&Enable)==STATUS_SUCCESS);
  Clear.ClearActiveMask=1U<<9; CHECK(MgClearInterrupts(&Device,&Clear)==STATUS_SUCCESS && !Clear.FailedClearMask && Registers[1][0]==(1U<<10));
  Reconfigure.PinNumber=9; Reconfigure.InterruptMode=Latched; Reconfigure.Polarity=InterruptActiveHigh;
  CHECK(MgReconfigure(&Device,&Reconfigure)==STATUS_SUCCESS && LockCalls==1);
  CHECK(!(Registers[1][0x140/4]&(1U<<9)) && (Registers[1][0x300/4]&(1U<<9)));
  /* The timer callback writes the counters and a read-only line snapshot, then re-arms. */
  {
    const uint32_t Seen=MG_SNAPSHOT_PENDING|MG_SNAPSHOT_MASKED|MG_SNAPSHOT_LEVEL|MG_SNAPSHOT_HIGH|
                        MG_SNAPSHOT_INPUT|MG_SNAPSHOT_NO_PAD|MG_SNAPSHOT_VALID;
    MG_DIAG_PIN_RECORD Slot; const MG_DIAG_PIN_RECORD *R=&Slot;
    unsigned OpsBefore=Operations,WritesBefore=Writes,Tick,Count;
    Registers[0][0x200/4]|=1U<<9;
    FireTimer(); Slot=LastDiag.Pins[0];
    /* One snapshot per slot: six EINT words, DIN, debounce, mux, PU, PD, IES. */
    CHECK(DiagWrites==2 && LastDiag.Writes==2 && LastDiag.Ticks==1 && Writes==WritesBefore && Operations==OpsBefore+12);
    CHECK(TimerArmed && TimerStarts==2 && TimerDue==WDF_REL_TIMEOUT_IN_SEC(2) && Device.Diag.Run==1);
    CHECK(R->Pin==9 && R->Mode==LevelSensitive && R->Polarity==InterruptActiveLow && R->Enables==1);
    CHECK(R->Hits==1 && R->Masks==1 && R->Unmasks==1 && R->Clears==1 && R->Reconfigures==1 && R->Disables==0);
    CHECK(R->LastEnableStatus==STATUS_SUCCESS && (R->HwBits&Seen)==(MG_SNAPSHOT_HIGH|MG_SNAPSHOT_INPUT|MG_SNAPSHOT_VALID));
    CHECK(LastDiag.ActiveQueries==2 && LastDiag.ActiveQueriesWithBits==1 && LastDiag.Pins[1].Pin==MAXULONG);
    /* The sampler counts what each tick saw. */
    CHECK(R->Samples==1 && R->DinHighSamples==1 && R->DinTransitions==0 && R->PendingSamples==0);
    Registers[0][0x200/4]&=~(1U<<9); FireTimer(); Slot=LastDiag.Pins[0];
    CHECK(R->Samples==2 && R->DinHighSamples==1 && R->DinTransitions==1 && R->PendingSamples==0);
    Registers[1][0]|=1U<<9; FireTimer(); Slot=LastDiag.Pins[0];
    CHECK(R->Samples==3 && R->DinHighSamples==1 && R->DinTransitions==1 && R->PendingSamples==1);
    CHECK((R->HwBits&(MG_SNAPSHOT_PENDING|MG_SNAPSHOT_INPUT))==MG_SNAPSHOT_PENDING);
    Registers[1][0]&=~(1U<<9); Registers[0][0x200/4]|=1U<<9;
    for (Tick=4;Tick<MG_DIAG_FAST_TICKS;Tick++) FireTimer();
    CHECK(Device.Diag.Ticks==MG_DIAG_FAST_TICKS-1 && TimerDue==WDF_REL_TIMEOUT_IN_SEC(2));
    FireTimer(); Slot=LastDiag.Pins[0];
    CHECK(Device.Diag.Ticks==MG_DIAG_FAST_TICKS && DiagWrites==1+MG_DIAG_FAST_TICKS && TimerStops==0);
    CHECK(R->Samples==MG_DIAG_FAST_TICKS && R->DinTransitions==2 && R->DinHighSamples==MG_DIAG_FAST_TICKS-2);
    /* After 120 s the sampler keeps its 2 s period; the record is written every 30 s. */
    for (Count=1;Count<MG_DIAG_SLOW_TICKS;Count++) {
      if (Count==7) Registers[0][0x200/4]&=~(1U<<9);
      FireTimer();
      CHECK(TimerArmed && TimerDue==WDF_REL_TIMEOUT_IN_SEC(2) && DiagWrites==1+MG_DIAG_FAST_TICKS);
    }
    FireTimer(); Slot=LastDiag.Pins[0];
    CHECK(Device.Diag.Ticks==MG_DIAG_FAST_TICKS+MG_DIAG_SLOW_TICKS && !(Device.Diag.Ticks%MG_DIAG_SLOW_TICKS));
    CHECK(DiagWrites==2+MG_DIAG_FAST_TICKS && LastDiag.Ticks==MG_DIAG_FAST_TICKS+MG_DIAG_SLOW_TICKS);
    CHECK(R->Samples==MG_DIAG_FAST_TICKS+MG_DIAG_SLOW_TICKS && R->DinTransitions==3);
    CHECK(R->DinHighSamples==MG_DIAG_FAST_TICKS-2+6 && TimerDue==WDF_REL_TIMEOUT_IN_SEC(2));
    /* Above PASSIVE_LEVEL the write is skipped, and so is the sample. */
    CurrentIrql=DISPATCH_LEVEL; MgDiagWrite(&Device); MgDiagUpdate(&Device,TRUE,TRUE); CurrentIrql=PASSIVE_LEVEL;
    CHECK(DiagWrites==2+MG_DIAG_FAST_TICKS && Device.Diag.Pins[0].Samples==MG_DIAG_FAST_TICKS+MG_DIAG_SLOW_TICKS);
    Registers[0][0x200/4]|=1U<<9;
  }
  Before=Writes; Enable.BankId=3; Enable.PinNumber=30;
  CHECK(MgInterruptEnable(&Device,&Enable)==STATUS_NOT_SUPPORTED && Writes==Before);
  Enable.BankId=0; Enable.PinNumber=9; Enable.Polarity=InterruptActiveBoth;
  CHECK(MgInterruptEnable(&Device,&Enable)==STATUS_NOT_SUPPORTED && Writes==Before);
  /* Refused enables are recorded with the requested trigger and the result. */
  CHECK(Device.Diag.Pins[1].Key==127 && Device.Diag.Pins[1].LastEnableStatus==STATUS_NOT_SUPPORTED);
  CHECK(Device.Diag.Pins[0].Enables==2 && Device.Diag.Pins[0].Polarity==InterruptActiveBoth &&
        Device.Diag.Pins[0].LastEnableStatus==STATUS_NOT_SUPPORTED);
  Mask.PinMask=1ULL<<32; CHECK(MgInterruptMask(&Device,&Mask)==STATUS_INVALID_PARAMETER && Mask.FailedMask==(1ULL<<32) && Writes==Before);
  Connect.BankId=4; Connect.PinNumberTable=Pins; Connect.PinCount=2; Connect.ConnectMode=ConnectModeOutput;
  CHECK(MgConnectIo(&Device,&Connect)==STATUS_SUCCESS && Device.Core.Pin[152].Kind==2 && Device.Core.Pin[153].Kind==2);
  Write.BankId=4; Write.SetMask=1U<<24; Write.ClearMask=1U<<25;
  CHECK(MgWritePins(&Device,&Write)==STATUS_SUCCESS);
  Read.BankId=4; Read.PinValues=&Values; Read.Flags.WriteConfiguredPins=1;
  CHECK(MgReadPins(&Device,&Read)==STATUS_SUCCESS && Values==(1U<<24));
  Before=Writes; Device.PowerTransition=1;
  CHECK(MgReadPins(&Device,&Read)==STATUS_DEVICE_NOT_READY && MgWritePins(&Device,&Write)==STATUS_DEVICE_NOT_READY && Writes==Before);
  Device.PowerTransition=0;
  Disconnect.BankId=4; Disconnect.PinNumberTable=Pins; Disconnect.PinCount=2;
  CHECK(MgDisconnectIo(&Device,&Disconnect)==STATUS_SUCCESS && !Device.Core.Pin[152].Saved);
  Before=Writes; Pins[1]=24;
  CHECK(MgConnectIo(&Device,&Connect)==STATUS_INVALID_PARAMETER && Writes==Before);
  Pins[1]=25; Connect.DriveStrength=100;
  CHECK(MgConnectIo(&Device,&Connect)==STATUS_NOT_SUPPORTED && Writes==Before);
  Disable.PinNumber=9; CHECK(MgInterruptDisable(&Device,&Disable)==STATUS_SUCCESS && !Device.Core.Owned[0]);
  CHECK(Registers[1][0x140/4]==0x55AA55AAU && Registers[1][0x300/4]==0xA55AA55AU);
  CHECK(MgControllerStop(&Device,FALSE,WdfPowerDeviceD3Final)==STATUS_SUCCESS && !Device.Core.Active);
  Before=Writes; CHECK(MgControllerStart(&Device,TRUE,WdfPowerDeviceD3)==STATUS_NOT_SUPPORTED && Writes==Before);
  CHECK(MgReadPins(&Device,&Read)==STATUS_DEVICE_NOT_READY && MgWritePins(&Device,&Write)==STATUS_DEVICE_NOT_READY);
  CHECK(StopAndReleaseController()==STATUS_SUCCESS && Unmaps==MG_SPACES && LockDepth==0 && InterfaceMutexDepth==0);
  {
    static const ULONG Strengths[]={1,12,13,25,50,100,MAXULONG};
    ULONG I; unsigned BaselineEh;
    Start(); memset(&Connect,0,sizeof(Connect));
    Pins[0]=15; Connect.BankId=0; Connect.PinNumberTable=Pins; Connect.PinCount=1;
    Connect.ConnectMode=ConnectModeOutput;
    BaselineEh=TestRawField(&MgPads[15].Eh);
    for (I=0;I<sizeof(Strengths)/sizeof(Strengths[0]);I++) {
      Connect.DriveStrength=Strengths[I];
      Before=Writes;
      CHECK(MgConnectIo(&Device,&Connect)==STATUS_NOT_SUPPORTED && Writes==Before &&
            !Device.Core.Pin[15].Saved && TestRawField(&MgPads[15].Eh)==BaselineEh);
    }
    Pins[0]=15; Pins[1]=25; Connect.PinCount=2; Connect.DriveStrength=25; Before=Writes;
    CHECK(MgConnectIo(&Device,&Connect)==STATUS_NOT_SUPPORTED && Writes==Before && !Device.Core.Pin[15].Saved);
    Pins[0]=2; Connect.BankId=4; Connect.PinCount=1; Connect.DriveStrength=25; Before=Writes;
    CHECK(MgConnectIo(&Device,&Connect)==STATUS_NOT_SUPPORTED && Writes==Before && !Device.Core.Pin[130].Saved);
    CHECK(MgControllerStop(&Device,FALSE,WdfPowerDeviceD3Final)==STATUS_SUCCESS &&
          TestRawField(&MgPads[15].Eh)==BaselineEh && !Device.Core.Pin[15].Saved);
    CHECK(StopAndReleaseController()==STATUS_SUCCESS);
  }
  Start(); memset(&Connect,0,sizeof(Connect)); Pins[0]=6;
  Connect.BankId=0; Connect.PinNumberTable=Pins; Connect.PinCount=1;
  Connect.ConnectMode=ConnectModeInput; Connect.PullConfiguration=1;
  CHECK(MgConnectIo(&Device,&Connect)==STATUS_SUCCESS);
  memset(&Enable,0,sizeof(Enable)); Enable.PinNumber=0;
  Enable.InterruptMode=LevelSensitive; Enable.Polarity=InterruptActiveHigh;
  CHECK(MgInterruptEnable(&Device,&Enable)==STATUS_SUCCESS);
  {
    unsigned IoctlsBefore=Ioctls,GpioBefore;
    Enable.BankId=MG_PMIC_IRQ_BANK; Enable.PinNumber=MG_PMIC_IRQ_NUMBER;
    CHECK(MgInterruptEnable(&Device,&Enable)==STATUS_SUCCESS);
    CHECK(MgControllerStop(&Device,TRUE,WdfPowerDeviceD3)==STATUS_SUCCESS &&
          Device.Core.Suspended && !Device.Core.Active && Device.SeenStart &&
          Device.PowerTransition && Ioctls==IoctlsBefore);
    CHECK((Registers[1][0x80/4]&1) && Device.Core.Pin[0].ContextValid &&
          (Registers[1][0x80/4+MG_PMIC_EINT_BANK]&MG_PMIC_EINT_BIT));
    memset(&Read,0,sizeof(Read)); Read.PinValues=&Values;
    CHECK(MgReadPins(&Device,&Read)==STATUS_DEVICE_NOT_READY);
    Before=Writes;
    AcpiStatus=STATUS_IO_TIMEOUT;
    CHECK(MgControllerStart(&Device,TRUE,WdfPowerDeviceD3)==STATUS_IO_TIMEOUT);
    AcpiStatus=STATUS_SUCCESS;
    Registers[1][0x400/4]^=1U;
    CHECK(MgControllerStart(&Device,TRUE,WdfPowerDeviceD3)==STATUS_DEVICE_NOT_READY);
    Registers[1][0x400/4]^=1U;
    Registers[0][0]^=1U<<6;
    CHECK(MgControllerStart(&Device,TRUE,WdfPowerDeviceD3)==STATUS_DEVICE_NOT_READY);
    Registers[0][0]^=1U<<6;
    Registers[1][0x140/4+MG_PMIC_EINT_BANK]^=MG_PMIC_EINT_BIT;
    CHECK(MgControllerStart(&Device,TRUE,WdfPowerDeviceD3)==STATUS_DEVICE_NOT_READY);
    Registers[1][0x140/4+MG_PMIC_EINT_BANK]^=MG_PMIC_EINT_BIT;
    CHECK(Writes==Before && Device.Core.Suspended && Device.Core.Pin[6].ContextValid);
    Registers[1][0]|=1U;
    Registers[1][MG_PMIC_EINT_BANK]|=MG_PMIC_EINT_BIT;
    GpioBefore=GpioOperations;
    DropEintWrite=1;
    CHECK(MgControllerStart(&Device,TRUE,WdfPowerDeviceD3)==STATUS_IO_DEVICE_ERROR &&
          Device.PowerTransition && Device.Core.Suspended && (Registers[1][0x80/4]&1U) &&
          (Registers[1][0x80/4+MG_PMIC_EINT_BANK]&MG_PMIC_EINT_BIT));
    Before=Writes;
    CHECK(MgControllerStart(&Device,TRUE,WdfPowerDeviceD3)==STATUS_SUCCESS &&
          !Device.PowerTransition && Device.Core.Active && !Device.Core.Suspended &&
          (Registers[1][0x80/4]&1U)==0 && Writes==Before+2 &&
          !(Registers[1][0x80/4+MG_PMIC_EINT_BANK]&MG_PMIC_EINT_BIT));
    CHECK((Registers[1][0]&1U) && (Registers[1][MG_PMIC_EINT_BANK]&MG_PMIC_EINT_BIT) &&
          GpioOperations>GpioBefore && !Device.Core.Pin[6].ContextValid);
    CHECK(MgReadPins(&Device,&Read)==STATUS_SUCCESS);
    CHECK(MgControllerStop(&Device,FALSE,WdfPowerDeviceD3Final)==STATUS_SUCCESS);
    CHECK(StopAndReleaseController()==STATUS_SUCCESS && Unmaps==MG_SPACES && InterfaceMutexDepth==0);
  }
  for (I=0;I<4;I++) {
    Start(); memset(&Enable,0,sizeof(Enable));
    Enable.BankId=1; Enable.PinNumber=22; Enable.InterruptMode=Latched; Enable.Polarity=InterruptActiveLow; Enable.PullConfiguration=(UCHAR)I;
    CHECK(MgInterruptEnable(&Device,&Enable)==STATUS_SUCCESS && Device.Core.Pin[54].Kind==3);
    Disable.BankId=1; Disable.PinNumber=22; CHECK(MgInterruptDisable(&Device,&Disable)==STATUS_SUCCESS);
    memset(&Connect,0,sizeof(Connect)); Pins[0]=6; Pins[1]=7;
    Connect.BankId=4; Connect.PinNumberTable=Pins; Connect.PinCount=2;
    Connect.ConnectMode=ConnectModeInput; Connect.PullConfiguration=(UCHAR)I;
    CHECK(MgConnectIo(&Device,&Connect)==STATUS_SUCCESS);
    CHECK(MgControllerStop(&Device,FALSE,WdfPowerDeviceD3Final)==STATUS_SUCCESS);
    CHECK(StopAndReleaseController()==STATUS_SUCCESS && Unmaps==MG_SPACES && LockDepth==0);
  }
  for (I=0;I<4;I++) {
    Start(); memset(&Enable,0,sizeof(Enable)); memset(&Disable,0,sizeof(Disable));
    memset(&Connect,0,sizeof(Connect)); memset(&Disconnect,0,sizeof(Disconnect)); memset(&Read,0,sizeof(Read));
    Pins[0]=0; Connect.PinNumberTable=Disconnect.PinNumberTable=Pins;
    Connect.PinCount=Disconnect.PinCount=1; Connect.ConnectMode=ConnectModeInput;
    Enable.InterruptMode=LevelSensitive; Enable.Polarity=InterruptActiveHigh;
    if (I&1) {
      CHECK(MgConnectIo(&Device,&Connect)==STATUS_SUCCESS);
      CHECK(MgInterruptEnable(&Device,&Enable)==STATUS_SUCCESS);
    } else {
      CHECK(MgInterruptEnable(&Device,&Enable)==STATUS_SUCCESS); Before=Writes;
      CHECK(MgConnectIo(&Device,&Connect)==STATUS_SUCCESS && Writes==Before);
    }
    CHECK(Device.Core.Pin[0].IoAlias && Device.Core.Owned[0]==1);
    Before=Writes; Connect.PullConfiguration=1;
    CHECK(MgConnectIo(&Device,&Connect)==STATUS_INVALID_PARAMETER && Writes==Before);
    Connect.PullConfiguration=0; Read.PinValues=&Values;
    Registers[0][0x200/4]=0; CHECK(MgReadPins(&Device,&Read)==STATUS_SUCCESS && Values==0);
    Registers[0][0x200/4]=1; CHECK(MgReadPins(&Device,&Read)==STATUS_SUCCESS && Values==1);
    if (I&2) {
      CHECK(MgInterruptDisable(&Device,&Disable)==STATUS_SUCCESS && Device.Core.Pin[0].Kind==1 && !Device.Core.Owned[0]);
      CHECK(MgReadPins(&Device,&Read)==STATUS_SUCCESS && Values==1);
      CHECK(MgDisconnectIo(&Device,&Disconnect)==STATUS_SUCCESS && !Device.Core.Pin[0].Saved);
    } else {
      CHECK(MgDisconnectIo(&Device,&Disconnect)==STATUS_SUCCESS && Writes==Before && Device.Core.Owned[0]==1);
      CHECK(MgInterruptDisable(&Device,&Disable)==STATUS_SUCCESS && !Device.Core.Pin[0].Saved);
    }
    CHECK(StopAndReleaseController()==STATUS_SUCCESS && Unmaps==MG_SPACES);
  }
  Start(); memset(&Connect,0,sizeof(Connect)); Pins[0]=0;
  Connect.PinNumberTable=Pins; Connect.PinCount=1; Connect.ConnectMode=ConnectModeInput; Connect.PullConfiguration=4;
  Before=Writes; CHECK(MgConnectIo(&Device,&Connect)==STATUS_NOT_SUPPORTED && Writes==Before);
  CHECK(StopAndReleaseController()==STATUS_SUCCESS);
  WakeMachineCode(); AeiWakeMachineCode(); VirtualPmicRouteMachineCode(); PmicGateMachineCode(); PmicGateDetachFence();
  LnaMachineCode(); LnaInterfaceMachineCode();
  HeadsetMachineCode();
  ConnPinsMachineCode(); DiagTimerLifecycle(); CoverLine(); FunctionConfigMachineCode();
  FirstOutputMachineCode(); InterleavedFirstOutputs();
  CHECK(LockDepth==0 && LockMask==0 && InterfaceMutexDepth==0);
  CHECK(ConfigurationMutexDepth==0);
  CHECK(ConfigurationMutexAcquires>0);
  CHECK(!SpinDepth && !CriticalDepth && !PmicRundownRefs);
  CHECK(CurrentIrql==PASSIVE_LEVEL);
  return Failure;
}
