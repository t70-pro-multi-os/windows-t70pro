/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Execute production Himax KMDF callbacks as ARM64 PE code under mocks.
 * This is not a Windows kernel or tablet test.
 */
#include <ntddk.h>
VOID HmTestInitializeSpinLock(PKSPIN_LOCK Lock);
VOID HmTestAcquireSpinLock(PKSPIN_LOCK Lock,PKIRQL OldIrql);
VOID HmTestReleaseSpinLock(PKSPIN_LOCK Lock,KIRQL OldIrql);
#undef KeAcquireSpinLock
#undef KeReleaseSpinLock
#define KeInitializeSpinLock(Lock) HmTestInitializeSpinLock(Lock)
#define KeAcquireSpinLock(Lock,OldIrql) HmTestAcquireSpinLock((Lock),(OldIrql))
#define KeReleaseSpinLock(Lock,OldIrql) HmTestReleaseSpinLock((Lock),(OldIrql))
NTSTATUS HmTestDelayExecutionThread(KPROCESSOR_MODE Mode,BOOLEAN Alertable,PLARGE_INTEGER Interval);
#define KeDelayExecutionThread HmTestDelayExecutionThread
VOID HmTestInitUnicodeString(PUNICODE_STRING Name,PCWSTR Text);
#define RtlInitUnicodeString HmTestInitUnicodeString
static ULONGLONG HmTestQueryInterruptTimePrecise(PULONG64 Qpc);
#undef KeQueryInterruptTimePrecise
#define KeQueryInterruptTimePrecise HmTestQueryInterruptTimePrecise
static NTSTATUS HmTestWriteRegistry(ULONG RelativeTo,PCWSTR Path,PCWSTR ValueName,ULONG ValueType,PVOID ValueData,ULONG ValueLength);
#undef RtlWriteRegistryValue
#define RtlWriteRegistryValue HmTestWriteRegistry
static KIRQL HmTestCurrentIrql(void);
#undef KeGetCurrentIrql
#define KeGetCurrentIrql HmTestCurrentIrql
/* T70DriverTrace.h logs passive callbacks; the emulator has no kernel debugger. */
static ULONG HmTestDbgPrintEx(ULONG Component,ULONG Level,PCSTR Format,...) {
  (void)Component; (void)Level; (void)Format;
  return 0;
}
#define DbgPrintEx HmTestDbgPrintEx
#include "Driver.c"
#undef DbgPrintEx
#undef KeGetCurrentIrql
#undef RtlWriteRegistryValue
#undef KeQueryInterruptTimePrecise
#undef RtlInitUnicodeString
#undef KeDelayExecutionThread
typedef SPB_TRANSFER_LIST_AND_ENTRIES(2) HM_SPB_SEQUENCE;

static unsigned Failure, IoctlCalls, SequenceCalls, DisableCalls, ZeroByteWriteFailures;
__declspec(dllexport) unsigned HimaxTouchAssertionCount;
#define Checks HimaxTouchAssertionCount
static BOOLEAN InterruptObjectAlive, ReleaseInProgress;
static unsigned FlushCalls, EnqueueCalls, SubmitCalls, AcceptedReports, DelayCalls;
static unsigned SyncReady, PacketValid, PacketX, PacketY, PacketPressure, AcpiReady, QueueOnSubmit;
static unsigned SelectedAddress, EventReads, SenseOnWrites, SystemResetWrites;
static ULONG AcpiResumeFlags, AcpiResumeCalls, LastAcpiSequence;
static BOOLEAN AcpiResumeEchoValid,AcpiWideInteger;
static BOOLEAN ChipIdValid,InterfaceValid,SenseOnRecovers;
static UCHAR FirmwareState,FirmwareStylus,FirmwarePenFormat,FirmwarePenRatio;
static ULONG PenRegisterFailure,PenRegisterReads,LastEventLength;
static BOOLEAN AllowLimitedPenProbe;
static unsigned PenProbeSequences;
static ULONGLONG PenProbeElapsedPerTransfer;
static LONGLONG LastPenProbeTimeout;
static unsigned TargetCloses,TargetDeletes,InterruptCreates;
static NTSTATUS TargetCreateStatus,TargetOpenStatus,InterruptCreateStatus;
static CM_PARTIAL_RESOURCE_DESCRIPTOR RawResources[2],TranslatedResources[2];
static ULONG RawCount=2,TranslatedCount=2;
static BOOLEAN MissingResource;
static NTSTATUS SubmitStatus;
static NTSTATUS EventSpbStatus=STATUS_SUCCESS;
static ULONGLONG TestInterruptTime=12345000ULL;
static HM_HID_REPORT Reports[8];
static HM_HID_PEN_REPORT PenReports[16];
static UCHAR SubmitIds[16];
/* Pen block of the mocked event read. PenTailMode 0: none (zero block);
 * 1: the block carries its own checksum and the finger report keeps its
 * 56-byte sum; 2: one checksum over the 68-byte event, in the finger
 * report's checksum byte. PenTailCorrupt flips a pen bit after the sums. */
static UCHAR PenTail[HM_PEN_BYTES];
static unsigned PenTailMode,PenTailCorrupt;
static HM_FRAME FrameOnSubmit;
static DEVICE_CONTEXT D;
static KIRQL TestIrql=PASSIVE_LEVEL;
static unsigned DiagWrites;
static HM_DIAG_RECORD LastDiag;
static WDFFUNC Table[WdfFunctionTableNumEntries];
const WDFFUNC *WdfFunctions=Table;
PWDF_DRIVER_GLOBALS WdfDriverGlobals;
BOOLEAN WdfClientVersionHigherThanFramework;
ULONG WdfStructureCount;
WDF_STRUCT_INFO WdfStructures;
#pragma function(memcpy,memset)

#define CHECK(X) do { Checks++; if (!(X) && !Failure) Failure=__LINE__; } while (0)

void *memcpy(void *To,const void *From,size_t N) {
  volatile UCHAR *A=To; const volatile UCHAR *B=From;
  while (N--) *A++=*B++;
  return To;
}
void *memset(void *To,int V,size_t N) {
  volatile UCHAR *A=To; while (N--) *A++=(UCHAR)V;
  return To;
}
VOID HmTestInitializeSpinLock(PKSPIN_LOCK Lock) { *Lock=0; }
VOID HmTestAcquireSpinLock(PKSPIN_LOCK Lock,PKIRQL OldIrql) {
  *OldIrql=PASSIVE_LEVEL; CHECK(*Lock==0); *Lock=1;
}
VOID HmTestReleaseSpinLock(PKSPIN_LOCK Lock,KIRQL OldIrql) {
  UNREFERENCED_PARAMETER(OldIrql); CHECK(*Lock==1); *Lock=0;
}
NTSTATUS HmTestDelayExecutionThread(KPROCESSOR_MODE Mode,BOOLEAN Alertable,PLARGE_INTEGER Interval) {
  DelayCalls++;
  CHECK(Mode==KernelMode&&!Alertable&&Interval&&(Interval->QuadPart==-200000 || Interval->QuadPart==-100000 || Interval->QuadPart==-10000));
  return STATUS_SUCCESS;
}

VOID HmTestInitUnicodeString(PUNICODE_STRING Name,PCWSTR Text) {
  USHORT Bytes=0;while(Text[Bytes/sizeof(WCHAR)])Bytes+=sizeof(WCHAR);
  Name->Buffer=(PWSTR)Text;Name->Length=Bytes;Name->MaximumLength=Bytes+sizeof(WCHAR);
}
static KIRQL HmTestCurrentIrql(void) { return TestIrql; }
static BOOLEAN SameText(PCWSTR A,PCWSTR B) {
  if (!A || !B) return FALSE;
  while (*A && *A==*B) { A++; B++; }
  return *A==*B;
}
/* The record is only ever written at PASSIVE_LEVEL, as a whole HM_DIAG_RECORD. */
static NTSTATUS HmTestWriteRegistry(ULONG RelativeTo,PCWSTR Path,PCWSTR ValueName,ULONG ValueType,PVOID ValueData,ULONG ValueLength) {
  CHECK(RelativeTo==RTL_REGISTRY_SERVICES && SameText(Path,L"HimaxTouch") && SameText(ValueName,L"HmDiag"));
  CHECK(ValueType==REG_BINARY && ValueData && ValueLength==sizeof(HM_DIAG_RECORD) && TestIrql==PASSIVE_LEVEL);
  if (ValueData && ValueLength==sizeof(LastDiag)) memcpy(&LastDiag,ValueData,sizeof(LastDiag));
  DiagWrites++;
  return STATUS_SUCCESS;
}
static ULONGLONG HmTestQueryInterruptTimePrecise(PULONG64 Qpc) {
  CHECK(Qpc!=NULL);
  if (Qpc) *Qpc=TestInterruptTime;
  return TestInterruptTime;
}
static NTSTATUS TargetCreate(PWDF_DRIVER_GLOBALS G,WDFDEVICE Device,PWDF_OBJECT_ATTRIBUTES Attributes,WDFIOTARGET *Target) {
  UNREFERENCED_PARAMETER(G);CHECK(Device==(WDFDEVICE)1 && Attributes->ParentObject==(WDFOBJECT)1);
  if(NT_SUCCESS(TargetCreateStatus))*Target=(WDFIOTARGET)4;return TargetCreateStatus;
}
static NTSTATUS TargetOpen(PWDF_DRIVER_GLOBALS G,WDFIOTARGET Target,PWDF_IO_TARGET_OPEN_PARAMS Params) {
  static const WCHAR Expected[]=L"\\Device\\RESOURCE_HUB\\0000567800001234";
  UNREFERENCED_PARAMETER(G);CHECK(Target==(WDFIOTARGET)4 && Params->Type==WdfIoTargetOpenByName);
  CHECK(Params->TargetDeviceName.Length==sizeof(Expected)-sizeof(WCHAR));
  if(Params->TargetDeviceName.Length==sizeof(Expected)-sizeof(WCHAR)) {
    for(unsigned I=0;I<RTL_NUMBER_OF(Expected)-1;I++)CHECK(Params->TargetDeviceName.Buffer[I]==Expected[I]);
  }
  return TargetOpenStatus;
}
static VOID TargetClose(PWDF_DRIVER_GLOBALS G,WDFIOTARGET Target) {
  UNREFERENCED_PARAMETER(G);CHECK(Target==(WDFIOTARGET)4);
  if(ReleaseInProgress) CHECK(!D.Active && !D.ReadyValidated && !D.Interrupt && FlushCalls>0);
  TargetCloses++;
}
static VOID ObjectDelete(PWDF_DRIVER_GLOBALS G,WDFOBJECT Object) {
  UNREFERENCED_PARAMETER(G);CHECK(Object==(WDFOBJECT)4);TargetDeletes++;
}
static NTSTATUS InterruptCreate(PWDF_DRIVER_GLOBALS G,WDFDEVICE Device,PWDF_INTERRUPT_CONFIG Config,PWDF_OBJECT_ATTRIBUTES Attributes,WDFINTERRUPT *Interrupt) {
  UNREFERENCED_PARAMETER(G);CHECK(Device==(WDFDEVICE)1);
  /* KMDF: a driver-specified parent needs AutomaticSerialization. */
  if(Attributes && Attributes->ParentObject && !Config->AutomaticSerialization) return (NTSTATUS)0xC020020FL;
  CHECK(Config->PassiveHandling && Config->EvtInterruptIsr==HmInterruptIsr && Config->InterruptRaw==&RawResources[1] && Config->InterruptTranslated==&TranslatedResources[1]);
  CHECK(Config->EvtInterruptEnable==HmInterruptEnable && Config->EvtInterruptDisable==HmInterruptDisable);
  CHECK(!InterruptObjectAlive);
  InterruptCreates++;
  if(NT_SUCCESS(InterruptCreateStatus)) { *Interrupt=(WDFINTERRUPT)2; InterruptObjectAlive=TRUE; }
  return InterruptCreateStatus;
}
static PVOID Context(PWDF_DRIVER_GLOBALS Globals,WDFOBJECT Object,
                     PCWDF_OBJECT_CONTEXT_TYPE_INFO TypeInfo) {
  UNREFERENCED_PARAMETER(Globals); UNREFERENCED_PARAMETER(Object); UNREFERENCED_PARAMETER(TypeInfo);
  return &D;
}
static WDFOBJECT WorkParent(PWDF_DRIVER_GLOBALS Globals,WDFWORKITEM Work) {
  UNREFERENCED_PARAMETER(Globals); UNREFERENCED_PARAMETER(Work); return (WDFOBJECT)1;
}
static VOID WorkEnqueue(PWDF_DRIVER_GLOBALS Globals,WDFWORKITEM Work) {
  UNREFERENCED_PARAMETER(Globals); UNREFERENCED_PARAMETER(Work); EnqueueCalls++;
}
static VOID WorkFlush(PWDF_DRIVER_GLOBALS Globals,WDFWORKITEM Work) {
  UNREFERENCED_PARAMETER(Globals); UNREFERENCED_PARAMETER(Work); FlushCalls++;
}
static VOID InterruptDisable(PWDF_DRIVER_GLOBALS Globals,WDFINTERRUPT Interrupt) {
  UNREFERENCED_PARAMETER(Globals); CHECK(InterruptObjectAlive && Interrupt==(WDFINTERRUPT)2); DisableCalls++;
}
static WDFDEVICE InterruptDevice(PWDF_DRIVER_GLOBALS Globals,WDFINTERRUPT Interrupt) {
  UNREFERENCED_PARAMETER(Globals); CHECK(InterruptObjectAlive && Interrupt==(WDFINTERRUPT)2); return (WDFDEVICE)1;
}
static WDFIOTARGET DeviceIoTarget(PWDF_DRIVER_GLOBALS Globals,WDFDEVICE Device) {
  UNREFERENCED_PARAMETER(Globals); UNREFERENCED_PARAMETER(Device); return (WDFIOTARGET)4;
}

static ULONG ResourceCount(PWDF_DRIVER_GLOBALS G,WDFCMRESLIST List) {
  UNREFERENCED_PARAMETER(G);
  return List==(WDFCMRESLIST)5?RawCount:TranslatedCount;
}
static PCM_PARTIAL_RESOURCE_DESCRIPTOR Resource(PWDF_DRIVER_GLOBALS G,WDFCMRESLIST List,ULONG I) {
  UNREFERENCED_PARAMETER(G);
  if (MissingResource || I>=2) return NULL;
  return List==(WDFCMRESLIST)5?&RawResources[I]:&TranslatedResources[I];
}
static VOID TestResources(void) {
  PCM_PARTIAL_RESOURCE_DESCRIPTOR A,B; ULONG Low=0xaaaa,High=0xbbbb;
  memset(RawResources,0,sizeof(RawResources));
  RawResources[0].Type=CmResourceTypeConnection;
  RawResources[0].u.Connection.Class=CM_RESOURCE_CONNECTION_CLASS_SERIAL;
  RawResources[0].u.Connection.Type=CM_RESOURCE_CONNECTION_TYPE_SERIAL_I2C;
  RawResources[0].u.Connection.IdLowPart=0x1234; RawResources[0].u.Connection.IdHighPart=0x5678;
  RawResources[1].Type=CmResourceTypeInterrupt;
  RawResources[1].ShareDisposition=CmResourceShareDeviceExclusive;
  RawResources[1].Flags=CM_RESOURCE_INTERRUPT_LATCHED;
  memcpy(TranslatedResources,RawResources,sizeof(RawResources));
  CHECK(HmResources((WDFCMRESLIST)5,(WDFCMRESLIST)6,&Low,&High,&A,&B)==STATUS_SUCCESS);
  CHECK(Low==0x1234&&High==0x5678&&A==&RawResources[1]&&B==&TranslatedResources[1]);
  for (ULONG Pass=0;Pass<2;Pass++) {
    CM_PARTIAL_RESOURCE_DESCRIPTOR *R=Pass?TranslatedResources:RawResources;
    UCHAR Old; USHORT Flags;
    { CM_PARTIAL_RESOURCE_DESCRIPTOR Saved=R[1];
      R[1]=R[0];
      CHECK(HmResources((WDFCMRESLIST)5,(WDFCMRESLIST)6,&Low,&High,&A,&B)==STATUS_DEVICE_CONFIGURATION_ERROR);
      R[1]=Saved; Saved=R[0]; R[0]=R[1];
      CHECK(HmResources((WDFCMRESLIST)5,(WDFCMRESLIST)6,&Low,&High,&A,&B)==STATUS_DEVICE_CONFIGURATION_ERROR);
      R[0]=Saved;
    }
    Old=R[0].Type; R[0].Type=CmResourceTypeMemory;
    CHECK(HmResources((WDFCMRESLIST)5,(WDFCMRESLIST)6,&Low,&High,&A,&B)==STATUS_DEVICE_CONFIGURATION_ERROR); R[0].Type=Old;
    Old=R[0].u.Connection.Type; R[0].u.Connection.Type=CM_RESOURCE_CONNECTION_TYPE_SERIAL_SPI;
    CHECK(HmResources((WDFCMRESLIST)5,(WDFCMRESLIST)6,&Low,&High,&A,&B)==STATUS_DEVICE_CONFIGURATION_ERROR); R[0].u.Connection.Type=Old;
    Old=R[1].ShareDisposition; R[1].ShareDisposition=CmResourceShareShared;
    CHECK(HmResources((WDFCMRESLIST)5,(WDFCMRESLIST)6,&Low,&High,&A,&B)==STATUS_NOT_SUPPORTED); R[1].ShareDisposition=Old;
    Flags=R[1].Flags; R[1].Flags=CM_RESOURCE_INTERRUPT_LEVEL_SENSITIVE;
    CHECK(HmResources((WDFCMRESLIST)5,(WDFCMRESLIST)6,&Low,&High,&A,&B)==STATUS_NOT_SUPPORTED);
    R[1].Flags=CM_RESOURCE_INTERRUPT_MESSAGE;
    CHECK(HmResources((WDFCMRESLIST)5,(WDFCMRESLIST)6,&Low,&High,&A,&B)==STATUS_NOT_SUPPORTED); R[1].Flags=Flags;
  }
  TranslatedResources[0].u.Connection.IdHighPart++;
  CHECK(HmResources((WDFCMRESLIST)5,(WDFCMRESLIST)6,&Low,&High,&A,&B)==STATUS_DEVICE_CONFIGURATION_ERROR);
  TranslatedResources[0].u.Connection.IdHighPart--;
  RawCount=1; CHECK(HmResources((WDFCMRESLIST)5,(WDFCMRESLIST)6,&Low,&High,&A,&B)==STATUS_DEVICE_CONFIGURATION_ERROR); RawCount=2;
  TranslatedCount=3; CHECK(HmResources((WDFCMRESLIST)5,(WDFCMRESLIST)6,&Low,&High,&A,&B)==STATUS_DEVICE_CONFIGURATION_ERROR); TranslatedCount=2;
  MissingResource=TRUE; CHECK(HmResources((WDFCMRESLIST)5,(WDFCMRESLIST)6,&Low,&High,&A,&B)==STATUS_DEVICE_CONFIGURATION_ERROR); MissingResource=FALSE;
  CHECK(HmResources(NULL,(WDFCMRESLIST)6,&Low,&High,&A,&B)==STATUS_DEVICE_CONFIGURATION_ERROR);
  D.ConnectionIdLow=0xaaaa; D.ConnectionIdHigh=0xbbbb; RawCount=3;
  CHECK(HmPrepare((WDFDEVICE)1,(WDFCMRESLIST)5,(WDFCMRESLIST)6)==STATUS_DEVICE_CONFIGURATION_ERROR);
  CHECK(!D.Spb&&!D.Interrupt&&!IoctlCalls&&D.ConnectionIdLow==0xaaaa&&D.ConnectionIdHigh==0xbbbb);
  RawCount=2;
}

static void MakePacket(UCHAR *Raw) {
  ULONG Sum=0,I;
  memset(Raw,0,EVENT_BYTES);
  if (PacketValid) {
    for (I=0;I<HM_MAX_CONTACTS;I++) {
      Raw[I*4]=Raw[I*4+1]=Raw[I*4+2]=Raw[I*4+3]=0xff;
    }
    Raw[0]=(UCHAR)(PacketX>>8); Raw[1]=(UCHAR)PacketX;
    Raw[2]=(UCHAR)(PacketY>>8); Raw[3]=(UCHAR)PacketY;
    Raw[40]=(UCHAR)PacketPressure; Raw[52]=1;
  }
  if (PenTailMode) memcpy(Raw+HM_REPORT_BYTES,PenTail,HM_PEN_BYTES);
  if (PenTailMode==1) {
    Raw[EVENT_BYTES-1]=0;
    for (I=HM_REPORT_BYTES;I<EVENT_BYTES;I++) Sum+=Raw[I];
    Raw[EVENT_BYTES-1]=(UCHAR)(0u-Sum); Sum=0;
    for (I=0;I<HM_REPORT_BYTES;I++) Sum+=Raw[I];
  } else {
    for (I=0;I<EVENT_BYTES;I++) Sum+=Raw[I];
  }
  Raw[55]=(UCHAR)(0u-Sum);
  if (PenTailCorrupt) Raw[HM_REPORT_BYTES+4]^=0x01;
  if (PenTailMode) memcpy(PenTail,Raw+HM_REPORT_BYTES,HM_PEN_BYTES);
}
/* Stock pen format 2 block: big-endian X, Y, pressure, tilt, flags, data. */
static void SetPenTail(unsigned X,unsigned Y,unsigned W,int TiltX,int TiltY,
                       unsigned Flags,unsigned D9,unsigned D10,unsigned Mode) {
  memset(PenTail,0,sizeof(PenTail));
  PenTail[0]=(UCHAR)(X>>8); PenTail[1]=(UCHAR)X; PenTail[2]=(UCHAR)(Y>>8); PenTail[3]=(UCHAR)Y;
  PenTail[4]=(UCHAR)(W>>8); PenTail[5]=(UCHAR)W;
  PenTail[6]=(UCHAR)(signed char)TiltX; PenTail[7]=(UCHAR)(signed char)TiltY;
  PenTail[8]=(UCHAR)Flags; PenTail[9]=(UCHAR)D9; PenTail[10]=(UCHAR)D10;
  PenTailMode=Mode; PenTailCorrupt=0;
}

static NTSTATUS SendIoctl(PWDF_DRIVER_GLOBALS Globals,WDFIOTARGET Target,
                          WDFREQUEST Request,ULONG Ioctl,
                          PWDF_MEMORY_DESCRIPTOR Input,
                          PWDF_MEMORY_DESCRIPTOR Output,
                          PWDF_REQUEST_SEND_OPTIONS Options,
                          ULONG_PTR *BytesReturned) {
  UNREFERENCED_PARAMETER(Globals); UNREFERENCED_PARAMETER(Target);
  UNREFERENCED_PARAMETER(Request); IoctlCalls++;
  if (Ioctl==IOCTL_RH_QUERY_CONNECTION_PROPERTIES) {
    CHECK(FALSE); return STATUS_INVALID_DEVICE_REQUEST;
  }
  if (Ioctl==IOCTL_SPB_EXECUTE_SEQUENCE) {
    HM_SPB_SEQUENCE *List; SPB_TRANSFER_LIST_ENTRY *Write,*Read=NULL;
    UCHAR *Bytes; ULONG Length; ULONG_PTR ExpectedBytes;
    CHECK(Input && Input->Type==WdfMemoryDescriptorTypeBuffer);
    CHECK(Input->u.BufferType.Length==sizeof(HM_SPB_SEQUENCE));
    CHECK(Options && Options->Timeout<0);
    if (Options && Options->Timeout!=WDF_REL_TIMEOUT_IN_MS(50)) {
      CHECK(AllowLimitedPenProbe&&Options->Timeout>=-(LONGLONG)HM_PEN_RETRY_BUDGET_100NS);
      PenProbeSequences++;
      LastPenProbeTimeout=Options->Timeout;
      TestInterruptTime+=PenProbeElapsedPerTransfer;
    }
    if (!Input || Input->Type!=WdfMemoryDescriptorTypeBuffer ||
        Input->u.BufferType.Length<sizeof(SPB_TRANSFER_LIST)) return STATUS_INVALID_PARAMETER;
    List=(HM_SPB_SEQUENCE *)Input->u.BufferType.Buffer;
    CHECK(List->List.Size==sizeof(SPB_TRANSFER_LIST));
    CHECK(List->List.Reserved==0 && (List->List.TransferCount==1||List->List.TransferCount==2));
    Write=&List->List.Transfers[0];
    CHECK(Write->Direction==SpbTransferDirectionToDevice&&Write->DelayInUs==0);
    CHECK(Write->Buffer.Format==SpbTransferBufferFormatSimple);
    Bytes=(UCHAR *)Write->Buffer.Simple.Buffer; Length=Write->Buffer.Simple.BufferCb;
    CHECK(Bytes!=NULL&&Length>=1&&Length<=HM_BUS_WRITE_MAX_BODY+1);
    if (List->List.TransferCount==2) {
      Read=&List->List.Transfers[1];
      CHECK(Read->Direction==SpbTransferDirectionFromDevice&&Read->DelayInUs==0);
      CHECK(Read->Buffer.Format==SpbTransferBufferFormatSimple);
      CHECK(Read->Buffer.Simple.BufferCb>=1&&Read->Buffer.Simple.BufferCb<=HM_BUS_READ_MAX_BYTES);
    }
    if (!Bytes || Length<1) return STATUS_INVALID_PARAMETER;
    if (Bytes[0]==HM_EVENT_COMMAND) {
      UCHAR Packet[EVENT_BYTES];
      CHECK(Length==1&&Read&&(Read->Buffer.Simple.BufferCb==EVENT_BYTES||
                             Read->Buffer.Simple.BufferCb==HM_REPORT_BYTES));
      if (!Read || (Read->Buffer.Simple.BufferCb!=EVENT_BYTES &&
                    Read->Buffer.Simple.BufferCb!=HM_REPORT_BYTES)) return STATUS_INVALID_PARAMETER;
      EventReads++;
      LastEventLength=Read->Buffer.Simple.BufferCb;
      if (!NT_SUCCESS(EventSpbStatus)) { SequenceCalls++; return EventSpbStatus; }
      MakePacket(Packet);
      memcpy(Read->Buffer.Simple.Buffer,Packet,LastEventLength);
    } else if (Bytes[0]==0x13 || Bytes[0]==0x0d) {
      UCHAR Value=Bytes[0]==0x13?0x31:0x10;
      if (Read) {
        CHECK(Length==1&&Read->Buffer.Simple.BufferCb==1);
        ((UCHAR *)Read->Buffer.Simple.Buffer)[0]=InterfaceValid?Value:0;
      } else CHECK(Length==2&&Bytes[1]==Value);
    }
    else if (Bytes[0]==0x00) {
      CHECK(!Read&&(Length==5||Length==9));
      if (Length<5) return STATUS_INVALID_PARAMETER;
      SelectedAddress=(ULONG)Bytes[1]|((ULONG)Bytes[2]<<8)|((ULONG)Bytes[3]<<16)|((ULONG)Bytes[4]<<24);
      if (Length==9 && SelectedAddress==0x9000005c)
        CHECK(Bytes[5]==0&&Bytes[6]==0&&Bytes[7]==0&&Bytes[8]==0);
      else if (Length==9 && SelectedAddress==0x90000018) {
        CHECK(Bytes[5]==0x55&&Bytes[6]==0&&Bytes[7]==0&&Bytes[8]==0);
        SystemResetWrites++;
      } else if (Length==9) CHECK(0);
    } else if (Bytes[0]==0x0c) CHECK(Length==2&&Bytes[1]==0&&!Read);
    else if (Bytes[0]==0x08) {
      CHECK(Length==1&&Read&&Read->Buffer.Simple.BufferCb==4);
      if (!Read || Read->Buffer.Simple.BufferCb!=4) return STATUS_INVALID_PARAMETER;
      UCHAR *Value=(UCHAR *)Read->Buffer.Simple.Buffer;
      if (SelectedAddress==0x1000059cU || SelectedAddress==0x100005fcU) {
        PenRegisterReads++;
        if (SelectedAddress==PenRegisterFailure) { SequenceCalls++; return STATUS_IO_DEVICE_ERROR; }
        memset(Value,0,4);
        if (SelectedAddress==0x1000059cU) Value[3]=FirmwareStylus;
        else { Value[2]=FirmwarePenFormat; Value[3]=FirmwarePenRatio; }
      } else {
        CHECK(SelectedAddress==0x900000a8 || SelectedAddress==0x900000d0);
        Value[0]=SelectedAddress==0x900000a8?FirmwareState:0x55;
        Value[1]=(UCHAR)(ChipIdValid?0x2c:0x2d);
        Value[2]=0x13;
        Value[3]=0x83;
      }
    } else if (Bytes[0]==0x31) {
      CHECK(Length==2&&Bytes[1]==0&&!Read);
      SenseOnWrites++;
      if (SenseOnRecovers) FirmwareState=5;
    }
    else CHECK(0);
    ExpectedBytes=Length+(Read?Read->Buffer.Simple.BufferCb:0);
    SequenceCalls++;
    if (!Read && ZeroByteWriteFailures) {
      ZeroByteWriteFailures--;
      if (BytesReturned) *BytesReturned=0;
      return STATUS_SUCCESS;
    }
    if (BytesReturned) *BytesReturned=ExpectedBytes;
    return STATUS_SUCCESS;
  }
  if (Ioctl==IOCTL_ACPI_EVAL_METHOD) {
    PACPI_EVAL_OUTPUT_BUFFER Out;
    ULONG_PTR ExpectedLength;
    CHECK(Input && Input->Type==WdfMemoryDescriptorTypeBuffer);
    CHECK(Options && Options->Timeout==WDF_REL_TIMEOUT_IN_SEC(1));
    CHECK(Output && Output->Type==WdfMemoryDescriptorTypeBuffer);
    if (!Input || !Output || !Output->u.BufferType.Buffer ||
        Output->u.BufferType.Length<sizeof(ACPI_EVAL_OUTPUT_BUFFER))
      return STATUS_INVALID_PARAMETER;
    Out=(PACPI_EVAL_OUTPUT_BUFFER)Output->u.BufferType.Buffer;
    memset(Output->u.BufferType.Buffer,0,Output->u.BufferType.Length);
    Out->Signature=ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE;
    Out->Length=Output->u.BufferType.Length; Out->Count=1;
    Out->Argument[0].Type=ACPI_METHOD_ARGUMENT_INTEGER;
    Out->Argument[0].DataLength=AcpiWideInteger?sizeof(ULONGLONG):sizeof(ULONG);
    if (Input->u.BufferType.Length==sizeof(ACPI_EVAL_INPUT_BUFFER_SIMPLE_INTEGER)) {
      PACPI_EVAL_INPUT_BUFFER_SIMPLE_INTEGER In=(PACPI_EVAL_INPUT_BUFFER_SIMPLE_INTEGER)Input->u.BufferType.Buffer;
      CHECK(In->Signature==ACPI_EVAL_INPUT_BUFFER_SIMPLE_INTEGER_SIGNATURE);
      CHECK(In->MethodName[0]=='H'&&In->MethodName[1]=='M'&&In->MethodName[2]=='R'&&In->MethodName[3]=='D');
      CHECK(In->IntegerArgument!=0 && In->IntegerArgument<=HM_RESUME_SEQUENCE_MASK);
      LastAcpiSequence=In->IntegerArgument; AcpiResumeCalls++;
      Out->Argument[0].Argument=(((ULONGLONG)(AcpiResumeEchoValid?In->IntegerArgument:In->IntegerArgument+1))<<8)|AcpiResumeFlags;
    } else {
      PACPI_EVAL_INPUT_BUFFER In=(PACPI_EVAL_INPUT_BUFFER)Input->u.BufferType.Buffer;
      CHECK(Input->u.BufferType.Length==sizeof(ACPI_EVAL_INPUT_BUFFER));
      CHECK(In->Signature==ACPI_EVAL_INPUT_BUFFER_SIGNATURE);
      CHECK(In->MethodName[0]=='H'&&In->MethodName[1]=='M'&&In->MethodName[2]=='X'&&In->MethodName[3]=='R');
      Out->Argument[0].Argument=AcpiReady?1:0;
      /* HMXR is a read-only board readiness query; it does not start firmware. */
    }
    ExpectedLength=Output->u.BufferType.Length;
    if (BytesReturned) *BytesReturned=ExpectedLength;
    return STATUS_SUCCESS;
  }
  CHECK(0); return STATUS_NOT_SUPPORTED;
}

NTSTATUS VhfReadReportSubmit(VHFHANDLE Vhf,PHID_XFER_PACKET Packet) {
  UNREFERENCED_PARAMETER(Vhf); SubmitCalls++;
  CHECK(Packet!=NULL);
  if (Packet) {
    CHECK((Packet->reportId==1 && Packet->reportBufferLen==sizeof(HM_HID_REPORT)) ||
          (Packet->reportId==HM_PEN_REPORT_ID && Packet->reportBufferLen==sizeof(HM_HID_PEN_REPORT)));
    CHECK(Packet->reportBuffer!=NULL);
    if (SubmitCalls<=RTL_NUMBER_OF(SubmitIds)) SubmitIds[SubmitCalls-1]=(UCHAR)Packet->reportId;
    if (Packet->reportId==1 && Packet->reportBuffer && Packet->reportBufferLen==sizeof(HM_HID_REPORT) &&
        SubmitCalls<=RTL_NUMBER_OF(Reports)) {
      HM_HID_REPORT *Report=(HM_HID_REPORT *)Packet->reportBuffer;
      CHECK(Report->ReportId==1);
      Reports[SubmitCalls-1]=*Report;
    }
    if (Packet->reportId==HM_PEN_REPORT_ID && Packet->reportBuffer &&
        Packet->reportBufferLen==sizeof(HM_HID_PEN_REPORT) && SubmitCalls<=RTL_NUMBER_OF(PenReports)) {
      HM_HID_PEN_REPORT *Report=(HM_HID_PEN_REPORT *)Packet->reportBuffer;
      CHECK(Report->ReportId==HM_PEN_REPORT_ID);
      PenReports[SubmitCalls-1]=*Report;
    }
  }
  if (SubmitStatus==STATUS_SUCCESS) AcceptedReports++;
  if (QueueOnSubmit) { QueueOnSubmit=0; HmQueueFrame(&D,&FrameOnSubmit); }
  if (SyncReady) { SyncReady=0; HmVhfReady(&D); }
  return SubmitStatus;
}
NTSTATUS VhfAsyncOperationComplete(VHFOPERATIONHANDLE Operation,NTSTATUS Status) {
  UNREFERENCED_PARAMETER(Operation); return Status;
}
NTSTATUS VhfCreate(PVHF_CONFIG Config,VHFHANDLE *Handle) {
  UNREFERENCED_PARAMETER(Config); *Handle=(VHFHANDLE)5; return STATUS_SUCCESS;
}
NTSTATUS VhfStart(VHFHANDLE Handle) { UNREFERENCED_PARAMETER(Handle); return STATUS_SUCCESS; }
VOID VhfDelete(VHFHANDLE Handle,BOOLEAN Wait) {
  UNREFERENCED_PARAMETER(Handle); UNREFERENCED_PARAMETER(Wait);
}

static void Init(void) {
  memset(&D,0,sizeof(D)); memset(Reports,0,sizeof(Reports));
  memset(PenReports,0,sizeof(PenReports)); memset(SubmitIds,0,sizeof(SubmitIds));
  memset(PenTail,0,sizeof(PenTail)); PenTailMode=PenTailCorrupt=0;
  memset(&LastDiag,0,sizeof(LastDiag)); DiagWrites=0; TestIrql=PASSIVE_LEVEL;
  D.Device=(WDFDEVICE)1; D.Spb=(WDFIOTARGET)4;
  D.Interrupt=(WDFINTERRUPT)2; D.Work=(WDFWORKITEM)3; D.Vhf=(VHFHANDLE)5;
  D.Address=0x48; D.Speed=400000; D.Active=1; D.ReadyValidated=1;
  D.PenMode=HmPenModeFormat2;
  D.HimaxIo.Context=&D; D.HimaxIo.Transfer=HmSpbTransfer; D.HimaxIo.Delay=HmTransportDelay;
  KeInitializeSpinLock(&D.FrameLock);
  IoctlCalls=SequenceCalls=DisableCalls=ZeroByteWriteFailures=0;
  FlushCalls=EnqueueCalls=SubmitCalls=AcceptedReports=DelayCalls=0;
  SyncReady=0; QueueOnSubmit=0; memset(&FrameOnSubmit,0,sizeof(FrameOnSubmit));
  SelectedAddress=0; EventReads=SenseOnWrites=SystemResetWrites=0; ChipIdValid=TRUE;
  PacketValid=1; PacketX=321; PacketY=456; PacketPressure=55;
  AcpiReady=1; AcpiResumeFlags=HM_RESUME_BOARD_READY; AcpiResumeCalls=0; FirmwareState=5;
  FirmwareStylus=1; FirmwarePenFormat=1; FirmwarePenRatio=10; SenseOnRecovers=FALSE;
  PenRegisterFailure=PenRegisterReads=LastEventLength=0;
  AllowLimitedPenProbe=FALSE; PenProbeSequences=0;
  PenProbeElapsedPerTransfer=0; LastPenProbeTimeout=0;
  AcpiWideInteger=FALSE;
  LastAcpiSequence=0; AcpiResumeEchoValid=TRUE; SubmitStatus=STATUS_SUCCESS;
  EventSpbStatus=STATUS_SUCCESS; TestInterruptTime=12345000ULL;
  InterfaceValid=TRUE; InterruptObjectAlive=TRUE; ReleaseInProgress=FALSE;
}
static HM_FRAME OneContact(unsigned X,unsigned Y,unsigned Pressure) {
  HM_FRAME F={0}; F.Count=1;
  F.Contacts[0]=(HM_CONTACT){(unsigned short)X,(unsigned short)Y,(unsigned char)Pressure,1};
  return F;
}
static void SetActiveState(unsigned X,unsigned Y) {
  D.HidState.ActiveMask=1;
  D.HidState.Last[0]=(HM_HID_CONTACT){1,3,(unsigned short)X,(unsigned short)Y,77};
}
static void QueuePending(unsigned X,unsigned Y) {
  D.PendingFrame=OneContact(X,Y,55); D.HasPendingFrame=1;
  D.VhfReady=1; D.WorkQueued=1;
}

static void TestFirmwarePenMode(void) {
  Init(); D.Active=0; D.ReadyValidated=0; FirmwareState=0x0c;
  CHECK(HmD0Entry((WDFDEVICE)1,WdfPowerDeviceD3)==STATUS_DEVICE_NOT_READY);
  CHECK(!D.Active&&!D.ReadyValidated&&!D.InitialEntryCompleted);
  CHECK(SenseOnWrites==1&&!EventReads&&!PenRegisterReads&&!SystemResetWrites);
  CHECK(LastDiag.LastEnterStatus==HmStateError);
  SenseOnRecovers=TRUE;
  CHECK(HmD0Entry((WDFDEVICE)1,WdfPowerDeviceD3)==STATUS_SUCCESS);
  CHECK(D.ReadyValidated&&EventReads==1&&PenRegisterReads==2&&D.PenMode==HmPenModeFormat2);

  /* A valid tail under the wrong live mode must not become a pen report.
   * The unknown-format cases exercise a touch report with only the full
   * event checksum. A known disabled firmware uses the short report. */
  for (unsigned Mode=0;Mode<6;Mode++) {
    Init(); D.Active=0; D.ReadyValidated=0;
    if (Mode==1) FirmwareStylus=0;
    if (Mode==2) FirmwarePenFormat=0;
    if (Mode==3) FirmwarePenRatio=5;
    if (Mode==4) PenRegisterFailure=0x1000059cU;
    if (Mode==5) PenRegisterFailure=0x100005fcU;
    SetPenTail(1000,2000,333,2,-5,6,52,0,Mode==1?1:2);
    CHECK(HmD0Entry((WDFDEVICE)1,WdfPowerDeviceD3)==STATUS_SUCCESS);
    CHECK(D.Active&&D.ReadyValidated&&D.FrameCount==1&&D.PenCount==(Mode==0?1:0));
    static const HM_PEN_MODE Modes[]={HmPenModeFormat2,HmPenModeTouchOnly,
      HmPenModeUnverified,HmPenModeUnverified,HmPenModeRetry,HmPenModeRetry};
    CHECK(D.PenMode==Modes[Mode]);
    CHECK(LastEventLength==(Mode==1?HM_REPORT_BYTES:EVENT_BYTES));
    CHECK(PenRegisterReads==(Mode==1?1:Mode==4?3:Mode==5?4:2));
    CHECK(!SystemResetWrites && D.Diag.PenPresent==(Mode==0?1:0));
    HmVhfReady(&D); HmReadWork((WDFWORKITEM)3);
    CHECK(AcceptedReports==1&&SubmitIds[0]==1&&Reports[0].Contacts[0].X==PacketX);
    HmVhfReady(&D); HmReadWork((WDFWORKITEM)3);
    CHECK(AcceptedReports==(Mode==0?2:1));
    if (Mode==0)
      CHECK(SubmitIds[1]==HM_PEN_REPORT_ID&&PenReports[1].Flags==
            (HM_PEN_IN_RANGE|HM_PEN_TIP|HM_PEN_BARREL|HM_PEN_BARREL2));
    CHECK(HmInterruptEnable((WDFINTERRUPT)2,(WDFDEVICE)1)==STATUS_SUCCESS);
    CHECK(HmInterruptIsr((WDFINTERRUPT)2,0));
    CHECK(LastEventLength==(Mode==1?HM_REPORT_BYTES:EVENT_BYTES)&&D.FrameCount==2);
    CHECK(D.PenCount==(Mode==0?2:0));
  }

  /* Recheck after D0 exit. A previously reported pen must leave range even
   * if resumed firmware no longer supplies the supported pen format. */
  Init(); D.Active=0; D.ReadyValidated=0;
  SetPenTail(1000,2000,333,2,-5,0,52,0,2);
  CHECK(HmD0Entry((WDFDEVICE)1,WdfPowerDeviceD3)==STATUS_SUCCESS);
  HmVhfReady(&D); HmReadWork((WDFWORKITEM)3);
  HmVhfReady(&D); HmReadWork((WDFWORKITEM)3);
  CHECK(D.PenState.InRange&&AcceptedReports==2);
  CHECK(HmD0Exit((WDFDEVICE)1,WdfPowerDeviceD3)==STATUS_SUCCESS&&D.PenLeavePending);
  FirmwarePenRatio=5;
  CHECK(HmD0Entry((WDFDEVICE)1,WdfPowerDeviceD3)==STATUS_SUCCESS);
  CHECK(D.PenMode==HmPenModeUnverified&&D.PenLeavePending&&!D.PenCount&&PenRegisterReads==4);
  HmVhfReady(&D); HmReadWork((WDFWORKITEM)3);
  if (SubmitIds[2]!=HM_PEN_REPORT_ID) { HmVhfReady(&D); HmReadWork((WDFWORKITEM)3); }
  unsigned Leave=SubmitIds[2]==HM_PEN_REPORT_ID?2:3;
  CHECK(SubmitIds[Leave]==HM_PEN_REPORT_ID&&!PenReports[Leave].Flags&&!D.PenState.InRange);
}

static void TestFirmwarePenModeRecoversInD0(void) {
  Init(); D.Active=0; D.ReadyValidated=0;
  PenRegisterFailure=HM_FW_STYLUS_FORMAT;
  SetPenTail(1000,2000,333,2,-5,0,52,0,2);
  CHECK(HmD0Entry((WDFDEVICE)1,WdfPowerDeviceD3)==STATUS_SUCCESS);
  CHECK(D.Active&&D.ReadyValidated&&D.FrameCount==1&&!D.PenCount&&D.PenMode==HmPenModeRetry);
  CHECK(PenRegisterReads==4&&LastEventLength==EVENT_BYTES);
  HmVhfReady(&D); HmReadWork((WDFWORKITEM)3);
  CHECK(AcceptedReports==1&&SubmitIds[0]==1);

  PenRegisterFailure=0;
  TestInterruptTime+=HM_PEN_RETRY_INTERVAL_100NS-1;
  CHECK(HmInterruptEnable((WDFINTERRUPT)2,(WDFDEVICE)1)==STATUS_SUCCESS);
  CHECK(D.PenMode==HmPenModeRetry&&D.FrameCount==1&&!D.PenCount&&PenRegisterReads==4);
  HmVhfReady(&D); HmReadWork((WDFWORKITEM)3);
  CHECK(AcceptedReports==2&&SubmitIds[1]==1);

  AllowLimitedPenProbe=TRUE; TestInterruptTime++;
  CHECK(HmInterruptIsr((WDFINTERRUPT)2,0));
  CHECK(D.PenMode==HmPenModeFormat2&&D.PenCount==1&&PenRegisterReads==6&&PenProbeSequences==10);
  HmVhfReady(&D); HmReadWork((WDFWORKITEM)3);
  HmVhfReady(&D); HmReadWork((WDFWORKITEM)3);
  CHECK(AcceptedReports==4&&SubmitIds[3]==HM_PEN_REPORT_ID&&
        (PenReports[3].Flags&HM_PEN_IN_RANGE)&&D.PenState.InRange);
  CHECK(D.Diag.D0Entries==1&&!D.Diag.D0Exits&&!D.InterruptFaulted&&!SystemResetWrites);

  /* Another failed probe leaves touch running and restarts the interval.
   * A completed probe for an unsupported ratio stops the retries. */
  Init(); D.Active=0; D.ReadyValidated=0;
  PenRegisterFailure=HM_FW_STYLUS_ENABLE;
  SetPenTail(1000,2000,333,2,-5,0,52,0,2);
  CHECK(HmD0Entry((WDFDEVICE)1,WdfPowerDeviceD3)==STATUS_SUCCESS&&PenRegisterReads==3);
  AllowLimitedPenProbe=TRUE; TestInterruptTime+=HM_PEN_RETRY_INTERVAL_100NS;
  unsigned DelaysBeforeProbe=DelayCalls;
  CHECK(HmInterruptIsr((WDFINTERRUPT)2,0));
  CHECK(D.PenMode==HmPenModeRetry&&D.FrameCount==2&&!D.PenCount&&PenRegisterReads==4);
  CHECK(PenProbeSequences==5&&DelayCalls==DelaysBeforeProbe);
  for (unsigned I=0;I<3;I++) CHECK(HmInterruptIsr((WDFINTERRUPT)2,0));
  CHECK(PenRegisterReads==4&&PenProbeSequences==5&&!D.InterruptFaulted);
  TestInterruptTime+=HM_PEN_RETRY_INTERVAL_100NS;
  PenRegisterFailure=0; FirmwarePenRatio=5;
  CHECK(HmInterruptIsr((WDFINTERRUPT)2,0));
  CHECK(D.PenMode==HmPenModeUnverified&&!D.PenCount&&PenRegisterReads==6);
  TestInterruptTime+=2*HM_PEN_RETRY_INTERVAL_100NS;
  CHECK(HmInterruptIsr((WDFINTERRUPT)2,0));
  CHECK(D.FrameCount&&!D.PenCount&&PenRegisterReads==6&&PenProbeSequences==15);

  /* Firmware register steps share a deadline. Exhausting it must leave
   * the regular event path available and allow another probe later. */
  Init(); D.Active=0; D.ReadyValidated=0;
  PenRegisterFailure=HM_FW_STYLUS_ENABLE;
  SetPenTail(1000,2000,333,2,-5,0,52,0,2);
  CHECK(HmD0Entry((WDFDEVICE)1,WdfPowerDeviceD3)==STATUS_SUCCESS&&PenRegisterReads==3);
  AllowLimitedPenProbe=TRUE; PenRegisterFailure=0;
  PenProbeElapsedPerTransfer=HM_PEN_RETRY_BUDGET_100NS/4;
  TestInterruptTime+=HM_PEN_RETRY_INTERVAL_100NS;
  CHECK(HmInterruptIsr((WDFINTERRUPT)2,0));
  CHECK(PenProbeSequences==4&&LastPenProbeTimeout==-(LONGLONG)PenProbeElapsedPerTransfer);
  CHECK(D.PenMode==HmPenModeRetry&&PenRegisterReads==3&&D.FrameCount==2&&!D.PenCount&&!D.InterruptFaulted);
  PenProbeElapsedPerTransfer=0; TestInterruptTime+=HM_PEN_RETRY_INTERVAL_100NS;
  CHECK(HmInterruptIsr((WDFINTERRUPT)2,0));
  CHECK(D.PenMode==HmPenModeFormat2&&D.PenCount==1&&PenRegisterReads==5&&PenProbeSequences==14);

  /* A recovered read may identify a touch-only controller. Choose the
   * short packet before the interrupt-enable drain reads its event. */
  Init(); D.Active=0; D.ReadyValidated=0;
  PenRegisterFailure=HM_FW_STYLUS_ENABLE; FirmwareStylus=0;
  CHECK(HmD0Entry((WDFDEVICE)1,WdfPowerDeviceD3)==STATUS_SUCCESS);
  CHECK(LastEventLength==EVENT_BYTES&&D.PenMode==HmPenModeRetry);
  AllowLimitedPenProbe=TRUE; PenRegisterFailure=0;
  TestInterruptTime+=HM_PEN_RETRY_INTERVAL_100NS;
  CHECK(HmInterruptEnable((WDFINTERRUPT)2,(WDFDEVICE)1)==STATUS_SUCCESS);
  CHECK(D.PenMode==HmPenModeTouchOnly&&LastEventLength==HM_REPORT_BYTES&&
        PenRegisterReads==4&&PenProbeSequences==5);

  Init(); D.Active=0; D.ReadyValidated=0;
  PenRegisterFailure=HM_FW_STYLUS_ENABLE;
  CHECK(HmD0Entry((WDFDEVICE)1,WdfPowerDeviceD3)==STATUS_SUCCESS);
  CHECK(HmD0Exit((WDFDEVICE)1,WdfPowerDeviceD3)==STATUS_SUCCESS);
  PenRegisterFailure=0; TestInterruptTime+=HM_PEN_RETRY_INTERVAL_100NS;
  CHECK(HmInterruptIsr((WDFINTERRUPT)2,0));
  CHECK(!D.Active&&PenRegisterReads==3&&EventReads==1);
}

static NTSTATUS FrameworkRelease(void) {
  unsigned OldFlush=FlushCalls;
  ReleaseInProgress=TRUE;
  NTSTATUS S=HmRelease((WDFDEVICE)1,(WDFCMRESLIST)6);
  CHECK(FlushCalls==OldFlush+1 && !D.Interrupt);
  InterruptObjectAlive=FALSE;
  ReleaseInProgress=FALSE;
  return S;
}

int TestMain(void) {
  HM_FRAME F;
  Failure=Checks=0;
  Table[WdfObjectGetTypedContextWorkerTableIndex]=(WDFFUNC)Context;
  Table[WdfWorkItemGetParentObjectTableIndex]=(WDFFUNC)WorkParent;
  Table[WdfWorkItemEnqueueTableIndex]=(WDFFUNC)WorkEnqueue;
  Table[WdfWorkItemFlushTableIndex]=(WDFFUNC)WorkFlush;
  Table[WdfInterruptDisableTableIndex]=(WDFFUNC)InterruptDisable;
  Table[WdfInterruptGetDeviceTableIndex]=(WDFFUNC)InterruptDevice;
  Table[WdfDeviceGetIoTargetTableIndex]=(WDFFUNC)DeviceIoTarget;
  Table[WdfIoTargetSendIoctlSynchronouslyTableIndex]=(WDFFUNC)SendIoctl;

  Table[WdfCmResourceListGetCountTableIndex]=(WDFFUNC)ResourceCount;
  Table[WdfCmResourceListGetDescriptorTableIndex]=(WDFFUNC)Resource;
  {
    UCHAR Storage[sizeof(ACPI_METHOD_ARGUMENT)+sizeof(ULONGLONG)]={0};
    PACPI_METHOD_ARGUMENT A=(PACPI_METHOD_ARGUMENT)Storage;
    ULONG Small=0x89abcdef,Parsed;ULONGLONG Wide=MAXULONG;
    A->Type=ACPI_METHOD_ARGUMENT_INTEGER;A->DataLength=sizeof(Small);for(ULONG J=0;J<sizeof(Small);++J)A->Data[J]=((const UCHAR *)&Small)[J];
    CHECK(HmFirmwareInteger32(A,&Parsed)&&Parsed==Small);
    A->DataLength=sizeof(Wide);for(ULONG J=0;J<sizeof(Wide);++J)A->Data[J]=((const UCHAR *)&Wide)[J];
    CHECK(HmFirmwareInteger32(A,&Parsed)&&Parsed==MAXULONG);
    Wide=(ULONGLONG)MAXULONG+1;for(ULONG J=0;J<sizeof(Wide);++J)A->Data[J]=((const UCHAR *)&Wide)[J];
    CHECK(!HmFirmwareInteger32(A,&Parsed));A->DataLength=6;CHECK(!HmFirmwareInteger32(A,&Parsed));
    A->Type=ACPI_METHOD_ARGUMENT_BUFFER;A->DataLength=sizeof(Small);CHECK(!HmFirmwareInteger32(A,&Parsed));
  }
  TestResources();
  TestFirmwarePenMode();
  TestFirmwarePenModeRecoversInD0();

  /* A successful SPB status with zero bytes is an incomplete write and retries. */
  Init();
  { const UCHAR Zero=0; ZeroByteWriteFailures=1;
    CHECK(HmBusWrite(&D.HimaxIo,0x0c,HM_BUS_WRITE_SENTINEL,&Zero,1)==HmOk);
    CHECK(!ZeroByteWriteFailures && SequenceCalls==2 && DelayCalls==1);
  }

  Table[WdfIoTargetCreateTableIndex]=(WDFFUNC)TargetCreate;
  Table[WdfIoTargetOpenTableIndex]=(WDFFUNC)TargetOpen;
  Table[WdfIoTargetCloseTableIndex]=(WDFFUNC)TargetClose;
  Table[WdfObjectDeleteTableIndex]=(WDFFUNC)ObjectDelete;
  Table[WdfInterruptCreateTableIndex]=(WDFFUNC)InterruptCreate;
  /* The opened Resource Hub target reparses to MtkI2c. Its TargetConnect
   * validates the ACPI descriptor; the SPB client must not query that target. */
  Init();D.Spb=NULL;D.Interrupt=NULL;InterruptObjectAlive=FALSE;D.ConnectionIdLow=0x1234;D.ConnectionIdHigh=0x5678;
  TargetCloses=TargetDeletes=InterruptCreates=0;
  CHECK(HmPrepare((WDFDEVICE)1,(WDFCMRESLIST)5,(WDFCMRESLIST)6)==STATUS_SUCCESS);
  CHECK(D.Spb==(WDFIOTARGET)4&&D.Interrupt==(WDFINTERRUPT)2&&InterruptCreates==1);
  CHECK(D.Address==0x48&&D.Speed==400000&&IoctlCalls==0);
  CHECK(FrameworkRelease()==STATUS_SUCCESS&&!D.Spb&&!D.Interrupt&&!InterruptObjectAlive);
  CHECK(TargetCloses==1&&TargetDeletes==1);
  CHECK(HmPrepare((WDFDEVICE)1,(WDFCMRESLIST)5,(WDFCMRESLIST)6)==STATUS_SUCCESS&&
        InterruptCreates==2&&D.Interrupt==(WDFINTERRUPT)2&&InterruptObjectAlive);
  /* Recreated interrupt/SPB objects re-sample HMXR/HMRD fresh: the board
   * pad gate still refuses D0 without ready pads (no SPB access), while a
   * ready board resumes the retained IC. */
  D.InitialEntryCompleted=TRUE;
  AcpiResumeFlags=0;
  CHECK(HmD0Entry((WDFDEVICE)1,WdfPowerDeviceD3)==STATUS_DEVICE_NOT_READY&&
        !D.Active&&SequenceCalls==0);
  AcpiResumeFlags=HM_RESUME_BOARD_READY;
  CHECK(HmD0Entry((WDFDEVICE)1,WdfPowerDeviceD3)==STATUS_SUCCESS&&D.Active&&
        AcpiResumeCalls>=2&&AcpiResumeCalls<=4);
  CHECK(HmD0Exit((WDFDEVICE)1,WdfPowerDeviceD3)==STATUS_SUCCESS);
  NTSTATUS Rls=FrameworkRelease();
  if (!Failure) {
    if (Rls!=STATUS_SUCCESS) Failure=701;
    else if (D.Spb) Failure=702;
    else if (D.Interrupt) Failure=703;
    else if (TargetCloses!=2) Failure=704;
    else if (TargetDeletes!=2) Failure=705;
    else if (InterruptObjectAlive) Failure=706;
  }
  for(unsigned Stage=0;Stage<3;Stage++) {
    Init();D.Spb=NULL;D.Interrupt=NULL;InterruptObjectAlive=FALSE;D.ConnectionIdLow=0x1234;D.ConnectionIdHigh=0x5678;
    TargetCloses=TargetDeletes=InterruptCreates=0;
    TargetCreateStatus=Stage==0?STATUS_UNSUCCESSFUL:STATUS_SUCCESS;
    TargetOpenStatus=Stage==1?STATUS_UNSUCCESSFUL:STATUS_SUCCESS;
    InterruptCreateStatus=Stage==2?STATUS_UNSUCCESSFUL:STATUS_SUCCESS;
    CHECK(!NT_SUCCESS(HmPrepare((WDFDEVICE)1,(WDFCMRESLIST)5,(WDFCMRESLIST)6)) && !D.Spb && !D.Interrupt);
    CHECK(TargetCloses==(Stage==2?1:0) && TargetDeletes==(Stage==0?0:1));
  }
  TargetCreateStatus=TargetOpenStatus=InterruptCreateStatus=STATUS_SUCCESS;
  /* A callback delivered synchronously from VhfReadReportSubmit must retain the next token. */
  Init(); QueuePending(321,456); SyncReady=1;
  HmReadWork((WDFWORKITEM)3);
  CHECK(SubmitCalls==1 && AcceptedReports==1);
  CHECK(Reports[0].ReportId==1 && Reports[0].ContactCount==1);
  CHECK(Reports[0].Contacts[0].X==321 && Reports[0].Contacts[0].Y==456);
  CHECK(D.HidState.ActiveMask==1 && D.HidState.Last[0].X==321);
  CHECK(D.VhfReady==1 && D.HasPendingFrame==0);

  /* Failed VHF submit consumes exactly one ready token and commits no HID state. */
  Init(); QueuePending(222,333); SubmitStatus=STATUS_UNSUCCESSFUL;
  HmReadWork((WDFWORKITEM)3);
  CHECK(SubmitCalls==1 && AcceptedReports==0);
  CHECK(D.VhfReady==0 && D.HasPendingFrame==1 && D.HidState.ActiveMask==0);
  CHECK(D.Diag.SubmitFailures==1 && D.Diag.LastSubmitStatus==STATUS_UNSUCCESSFUL && DiagWrites==0);
  SubmitStatus=STATUS_SUCCESS; HmVhfReady(&D);
  CHECK(D.VhfReady==1 && EnqueueCalls==1);
  /* The VHF ready callback counts but never writes the record. */
  CHECK(D.Diag.VhfReadyCallbacks==1 && DiagWrites==0);
  HmReadWork((WDFWORKITEM)3);
  CHECK(SubmitCalls==2 && D.HidState.ActiveMask==1 && D.HidState.Last[0].X==222);
  CHECK(D.HasPendingFrame==0);
  CHECK(DiagWrites==1 && LastDiag.ReportsSubmitted==1 && LastDiag.SubmitFailures==1);
  CHECK(LastDiag.LastSubmitStatus==STATUS_UNSUCCESSFUL && LastDiag.VhfReadyCallbacks==1);

  /* Initial handoff is sampled fresh until it succeeds; it never authorizes a
   * later D0 return. Failed gates do no I2C access. */
  Init(); D.Active=0; D.ReadyValidated=0; AcpiReady=0;
  CHECK(HmD0Entry((WDFDEVICE)1,WdfPowerDeviceD3)==STATUS_DEVICE_NOT_READY);
  CHECK(D.Active==0 && D.ReadyValidated==0 && SequenceCalls==0 && !D.InitialEntryCompleted);
  /* Every D0 entry return writes the record. */
  CHECK(DiagWrites==1 && LastDiag.Version==HM_DIAG_VERSION && LastDiag.Size==sizeof(HM_DIAG_RECORD));
  CHECK(LastDiag.Size==160 && LastDiag.Writes==1 && LastDiag.D0Entries==1 && LastDiag.D0Exits==0);
  CHECK(LastDiag.PenTails==0 && LastDiag.PenLastBattery==0 && LastDiag.PenInRange==0);
  CHECK(LastDiag.D0Step==HM_D0_STEP_FIRMWARE_READY && LastDiag.D0StepStatus==STATUS_DEVICE_NOT_READY);
  CHECK(LastDiag.LastEnterStatus==0xffffffffUL && LastDiag.IsrCalls==0 && LastDiag.ReportsSubmitted==0);
  AcpiReady=1; AcpiWideInteger=TRUE;
  CHECK(HmD0Entry((WDFDEVICE)1,WdfPowerDeviceD3)==STATUS_SUCCESS);
  CHECK(D.Active==1 && D.InitialEntryCompleted && IoctlCalls==37);
  CHECK(SequenceCalls==35&&EventReads==1&&SenseOnWrites==1&&SystemResetWrites==0&&DelayCalls==1);
  CHECK(D.PenMode==HmPenModeFormat2&&PenRegisterReads==2&&LastEventLength==EVENT_BYTES);
  CHECK(DiagWrites==2 && LastDiag.Writes==2 && LastDiag.D0Entries==2 && LastDiag.D0Step==HM_D0_STEP_DONE);
  CHECK(LastDiag.D0StepStatus==STATUS_SUCCESS && LastDiag.LastEnterStatus==HmOk && LastDiag.D0SnapshotFrames==1);
  CHECK(LastDiag.InterruptFaulted==0 && LastDiag.InterruptDisabled==0);
  HmVhfReady(&D);
  CHECK(DiagWrites==2 && D.Diag.VhfReadyCallbacks==1);
  HmReadWork((WDFWORKITEM)3);
  CHECK(AcceptedReports==1 && Reports[0].Contacts[0].X==PacketX);
  CHECK(DiagWrites==3 && LastDiag.ReportsSubmitted==1 && LastDiag.VhfReadyCallbacks==1);
  AcpiWideInteger=FALSE;
  Init(); D.Active=0; D.ReadyValidated=0; ChipIdValid=FALSE;
  CHECK(HmD0Entry((WDFDEVICE)1,WdfPowerDeviceD3)==STATUS_DEVICE_CONFIGURATION_ERROR);
  CHECK(D.Active==0&&D.ReadyValidated==0&&SequenceCalls==25&&SenseOnWrites==0&&SystemResetWrites==0&&DelayCalls==0);
  CHECK(DiagWrites==1 && LastDiag.D0Step==HM_D0_STEP_ENTER && LastDiag.LastEnterStatus==HmInvalid);
  CHECK(LastDiag.D0StepStatus==STATUS_DEVICE_CONFIGURATION_ERROR);
  /* An entry while already active is recorded and refused. */
  Init();
  CHECK(HmD0Entry((WDFDEVICE)1,WdfPowerDeviceD3)==STATUS_INVALID_DEVICE_STATE);
  CHECK(DiagWrites==1 && LastDiag.D0Step==HM_D0_STEP_ACTIVE && LastDiag.D0StepStatus==STATUS_INVALID_DEVICE_STATE);
  /* A write is skipped above PASSIVE_LEVEL; counters still move. */
  Init(); TestIrql=DISPATCH_LEVEL;
  CHECK(HmInterruptIsr((WDFINTERRUPT)2,0) && D.Diag.IsrCalls==1 && D.Diag.FramesOk==1 && DiagWrites==0);
  TestIrql=PASSIVE_LEVEL;
  /* The ISR writes when IsrCalls reaches 1, 2, 4, ... */
  CHECK(HmInterruptIsr((WDFINTERRUPT)2,0) && DiagWrites==1 && LastDiag.IsrCalls==2 && LastDiag.FramesOk==2);
  CHECK(HmInterruptIsr((WDFINTERRUPT)2,0) && DiagWrites==1 && D.Diag.IsrCalls==3);
  CHECK(HmInterruptIsr((WDFINTERRUPT)2,0) && DiagWrites==2 && LastDiag.IsrCalls==4 && LastDiag.FramesOk==4);
  /* An inactive device still counts the interrupt. */
  Init(); D.Active=0;
  CHECK(HmInterruptIsr((WDFINTERRUPT)2,0) && DiagWrites==1 && LastDiag.IsrCalls==1 && LastDiag.FramesOk==0);
  CHECK(LastDiag.BusFailures==0 && SequenceCalls==0);
  Init(); D.Active=0; D.ReadyValidated=0; InterfaceValid=FALSE;
  CHECK(HmD0Entry((WDFDEVICE)1,WdfPowerDeviceD3)==STATUS_SUCCESS);
  CHECK(D.Active&&D.ReadyValidated&&D.InitialEntryCompleted&&SequenceCalls==71&&SenseOnWrites==1&&SystemResetWrites==0&&DelayCalls==11);

  /* Board evidence gates SPB access. The live firmware state gates input. */
  Init(); D.Active=0; D.ReadyValidated=0;
  CHECK(HmD0Entry((WDFDEVICE)1,WdfPowerDeviceD3)==STATUS_SUCCESS);
  CHECK(HmD0Exit((WDFDEVICE)1,WdfPowerDeviceD3)==STATUS_SUCCESS);
  { unsigned BeforeIoctl=IoctlCalls,BeforeSpb=SequenceCalls,BeforeSense=SenseOnWrites;
    ULONG BeforeDelay=DelayCalls;
    AcpiResumeFlags=0;
    CHECK(HmD0Entry((WDFDEVICE)1,WdfPowerDeviceD3)==STATUS_DEVICE_NOT_READY);
    CHECK(AcpiResumeCalls==1&&D.D0Sequence==1&&SequenceCalls==BeforeSpb&&IoctlCalls==BeforeIoctl+1);
    CHECK(LastDiag.D0Entries==2 && LastDiag.D0Exits==1 && LastDiag.D0Step==HM_D0_STEP_RESUME_READY);
    CHECK(LastDiag.LastEnterStatus==0xffffffffUL && !NT_SUCCESS(LastDiag.D0StepStatus));
    AcpiResumeFlags=HM_RESUME_BOARD_READY; AcpiResumeEchoValid=FALSE;
    CHECK(HmD0Entry((WDFDEVICE)1,WdfPowerDeviceD3)==STATUS_DEVICE_NOT_READY);
    CHECK(AcpiResumeCalls==2&&D.D0Sequence==2&&SequenceCalls==BeforeSpb&&IoctlCalls==BeforeIoctl+2);
    AcpiResumeEchoValid=TRUE; FirmwareState=0x0c;
    /* SenseOn runs when the retained state fails. Its writes can succeed
     * while the firmware stays idle. Do not probe the pen or read events
     * until the second retained-state check succeeds. */
    unsigned BeforeEvents=EventReads,BeforePenReads=PenRegisterReads;
    CHECK(HmD0Entry((WDFDEVICE)1,WdfPowerDeviceD3)==STATUS_DEVICE_NOT_READY);
    CHECK(AcpiResumeCalls==3&&SequenceCalls==BeforeSpb+34&&!D.Active&&!D.ReadyValidated);
    CHECK(EventReads==BeforeEvents&&PenRegisterReads==BeforePenReads&&D.PenMode==HmPenModeUnverified);
    CHECK(LastDiag.D0Step==HM_D0_STEP_ENTER && LastDiag.LastEnterStatus==HmStateError && LastDiag.D0Entries==4);
    SenseOnRecovers=TRUE;
    CHECK(HmD0Entry((WDFDEVICE)1,WdfPowerDeviceD3)==STATUS_SUCCESS&&D.Active&&D.ReadyValidated);
    CHECK(AcpiResumeCalls==4&&SequenceCalls==BeforeSpb+79&&PenRegisterReads==BeforePenReads+2);
    CHECK(EventReads==BeforeEvents+1&&D.PenMode==HmPenModeFormat2);
    CHECK(LastDiag.D0Step==HM_D0_STEP_DONE && LastDiag.LastEnterStatus==HmOk && LastDiag.D0Entries==5);
    AcpiWideInteger=TRUE; PacketX=789;
    CHECK(HmD0Exit((WDFDEVICE)1,WdfPowerDeviceD3)==STATUS_SUCCESS);
    CHECK(HmD0Entry((WDFDEVICE)1,WdfPowerDeviceD3)==STATUS_SUCCESS);
    CHECK(AcpiResumeCalls==5&&D.D0Sequence==5&&LastAcpiSequence==5);
    AcpiWideInteger=FALSE;
    CHECK(SequenceCalls==BeforeSpb+100&&IoctlCalls==BeforeIoctl+107);
    CHECK(SenseOnWrites==BeforeSense+2&&DelayCalls==BeforeDelay+2&&SystemResetWrites==0);
    CHECK(D.Active&&D.ReadyValidated&&D.InitialEntryCompleted);
    HmVhfReady(&D);
    HmReadWork((WDFWORKITEM)3);
    CHECK(AcceptedReports==1 && Reports[0].Contacts[0].X==789);
  }

  Init();D.Active=0;D.ReadyValidated=0;PacketValid=0;
  CHECK(HmD0Entry((WDFDEVICE)1,WdfPowerDeviceD3)==STATUS_SUCCESS);
  CHECK(EventReads==1 && !D.FrameCount && !D.FailureCount && !D.InterruptFaulted);

  /* All-zero idle packets (HmEmpty) are non-fatal on HX83132 and must NEVER
     disable the WDF interrupt; after 3 empty packets while a contact is active,
     release the active contact cleanly and keep IRQ enabled. */
  Init(); SetActiveState(901,1002); D.VhfReady=1; PacketValid=0;
  CHECK(HmInterruptIsr((WDFINTERRUPT)2,0));
  CHECK(HmInterruptIsr((WDFINTERRUPT)2,0));
  CHECK(HmInterruptIsr((WDFINTERRUPT)2,0));
  CHECK(SequenceCalls==3 && D.FailureCount==0 && D.InterruptFaulted==0);
  CHECK(D.ReleasePending==1);
  CHECK(D.Diag.IsrCalls==3 && D.Diag.FramesEmpty==3 && DiagWrites==2 && LastDiag.FramesEmpty==2);
  HmReadWork((WDFWORKITEM)3);
  CHECK(DisableCalls==0 && AcceptedReports==1 && Reports[0].ScanTime==12345);
  CHECK(Reports[0].ContactCount==1 && Reports[0].Contacts[0].Flags==0);
  CHECK(D.HidState.ActiveMask==0 && D.ReleasePending==0);

  /* With nothing down, idle all-up frames and release requests send nothing:
     Contact Count 0 marks a continuation of the previous frame. The VHF token
     stays for the next real frame. */
  Init(); D.VhfReady=1;
  memset(&F,0,sizeof(F)); HmQueueFrame(&D,&F); HmQueueFrame(&D,&F);
  (VOID)HmRequestRelease(&D);
  D.WorkQueued=1; HmReadWork((WDFWORKITEM)3);
  CHECK(SubmitCalls==0 && D.VhfReady==1 && !D.ReleasePending && !D.HasPendingFrame && !D.FrameCount);
  F=OneContact(10,20,30); HmQueueFrame(&D,&F);
  memset(&F,0,sizeof(F)); HmQueueFrame(&D,&F);
  D.WorkQueued=1; HmReadWork((WDFWORKITEM)3);
  CHECK(SubmitCalls==1 && Reports[0].ContactCount==1 && Reports[0].Contacts[0].Flags==3 && D.VhfReady==0);
  CHECK(D.HasPendingFrame==1 && D.PendingFrame.Count==0);
  HmVhfReady(&D); HmReadWork((WDFWORKITEM)3);
  CHECK(SubmitCalls==2 && Reports[1].ContactCount==1 && Reports[1].Contacts[0].Flags==0);
  CHECK(D.HidState.ActiveMask==0 && !D.HasPendingFrame && D.VhfReady==0);

  /* A valid packet resets the I2C bus failure counter. */
  Init(); EventSpbStatus=STATUS_IO_DEVICE_ERROR;
  CHECK(HmInterruptIsr((WDFINTERRUPT)2,0) && D.FailureCount==1);
  CHECK(DiagWrites==1 && LastDiag.IsrCalls==1 && LastDiag.BusFailures==1 && LastDiag.FramesOk==0);
  EventSpbStatus=STATUS_SUCCESS; PacketValid=1;
  CHECK(HmInterruptIsr((WDFINTERRUPT)2,0));
  CHECK(D.FailureCount==0 && D.InterruptFaulted==0);
  CHECK(DiagWrites==2 && LastDiag.IsrCalls==2 && LastDiag.BusFailures==1 && LastDiag.FramesOk==1);

  /* Three consecutive I2C transport failures release active contacts and disable IRQ. */
  Init(); SetActiveState(901,1002); D.VhfReady=1; EventSpbStatus=STATUS_IO_DEVICE_ERROR;
  CHECK(HmInterruptIsr((WDFINTERRUPT)2,0));
  CHECK(HmInterruptIsr((WDFINTERRUPT)2,0));
  CHECK(HmInterruptIsr((WDFINTERRUPT)2,0));
  CHECK(D.FailureCount==3 && D.InterruptFaulted==1);
  CHECK(D.ReleasePending==1);
  HmReadWork((WDFWORKITEM)3);
  CHECK(DisableCalls==1 && AcceptedReports==1);
  CHECK(Reports[0].ContactCount==1 && Reports[0].Contacts[0].ContactId==1);
  CHECK(Reports[0].Contacts[0].Flags==0 && Reports[0].Contacts[0].Pressure==0);
  CHECK(Reports[0].Contacts[0].X==901 && Reports[0].Contacts[0].Y==1002);
  CHECK(D.HidState.ActiveMask==0 && D.ReleasePending==0 && D.VhfReady==0);
  CHECK(D.Diag.BusFailures==3 && DiagWrites==3 && LastDiag.ReportsSubmitted==1);
  CHECK(LastDiag.InterruptFaulted==1 && LastDiag.InterruptDisabled==1);
  /* A refused interrupt enable is recorded with the fault flags. */
  CHECK(HmInterruptEnable((WDFINTERRUPT)2,(WDFDEVICE)1)==STATUS_DEVICE_NOT_READY);
  CHECK(DiagWrites==4 && LastDiag.InterruptEnables==1 && LastDiag.EnableDrainFrames==0 && LastDiag.InterruptFaulted==1);

  /* HmInterruptEnable drains a latched frame so edge-triggered GPIO9 cannot deadlock. */
  Init(); PacketX=612; PacketY=734; D.VhfReady=1;
  CHECK(HmInterruptEnable((WDFINTERRUPT)2,(WDFDEVICE)1)==STATUS_SUCCESS);
  CHECK(EventReads==1 && D.FrameCount==1 && EnqueueCalls==1);
  CHECK(DiagWrites==1 && LastDiag.InterruptEnables==1 && LastDiag.EnableDrainFrames==1 && LastDiag.IsrCalls==0);
  HmReadWork((WDFWORKITEM)3);
  CHECK(AcceptedReports==1 && Reports[0].Contacts[0].X==612 && Reports[0].ScanTime==12345);
  CHECK(DiagWrites==2 && LastDiag.ReportsSubmitted==1);
  CHECK(Checks>70);

  /* A newer overflow generation cannot be cleared by an older in-flight lift submit. */
  Init(); SetActiveState(111,222); D.VhfReady=1;
  D.FailureEpoch=10; D.ReleasePending=10;
  F=OneContact(10,20,30);
  for (unsigned I=0;I<HM_FRAME_QUEUE_DEPTH;I++) HmQueueFrame(&D,&F);
  {
    HM_FRAME Empty={0}; HM_HID_REPORT Candidate; HM_HID_STATE NextState;
    CHECK(HmBuildHidReport(&Empty,HmOrientationPortrait,&D.HidState,&Candidate,&NextState));
    FrameOnSubmit=OneContact(777,888,90); QueueOnSubmit=1;
    CHECK(HmSubmitReport(&D,&Candidate,&NextState,TRUE,10)==STATUS_SUCCESS);
  }
  CHECK(D.FailureEpoch==11 && D.ReleasePending==11);
  CHECK(D.HidState.ActiveMask==0 && D.FrameCount==1);
  Init(); D.FailureEpoch=1; D.ReleasePending=1; D.VhfReady=1;
  F=OneContact(100,200,70);
  {
    HM_HID_REPORT Candidate; HM_HID_STATE NextState;
    CHECK(HmBuildHidReport(&F,HmOrientationPortrait,&D.HidState,&Candidate,&NextState));
    CHECK(HmSubmitReport(&D,&Candidate,&NextState,FALSE,0)==STATUS_DEVICE_NOT_READY);
  }
  CHECK(SubmitCalls==0 && D.VhfReady==1 && D.HidState.ActiveMask==0);

  /* Queue overflow emits all-up, then resumes with the newest contact on next VHF token. */
  Init(); SetActiveState(50,60);
  for (unsigned I=0;I<5;I++) { PacketX=400+I; PacketY=500+I; CHECK(HmInterruptIsr((WDFINTERRUPT)2,0)); }
  CHECK(D.ReleasePending==1 && D.FrameCount==1 && D.Frames[D.FrameHead].Contacts[0].X==404);
  D.VhfReady=1; HmReadWork((WDFWORKITEM)3);
  CHECK(AcceptedReports==1 && Reports[0].Contacts[0].Flags==0);
  CHECK(D.HidState.ActiveMask==0 && D.HasPendingFrame==1 && D.VhfReady==0);
  HmVhfReady(&D); HmReadWork((WDFWORKITEM)3);
  CHECK(AcceptedReports==2 && Reports[1].ContactCount==1);
  CHECK(Reports[1].Contacts[0].Flags==3 && Reports[1].Contacts[0].X==404);
  CHECK(Reports[1].Contacts[0].Y==504 && D.HidState.ActiveMask==1);

  /* A queued lift cannot be overwritten by a later down while VHF has no token. */
  Init();
  F=OneContact(101,201,70); HmQueueFrame(&D,&F);
  memset(&F,0,sizeof(F)); HmQueueFrame(&D,&F);
  F=OneContact(303,404,80); HmQueueFrame(&D,&F);
  D.VhfReady=1; D.WorkQueued=1; HmReadWork((WDFWORKITEM)3);
  CHECK(SubmitCalls==1 && Reports[0].Contacts[0].Flags==3);
  CHECK(D.HasPendingFrame==1 && D.PendingFrame.Count==0);
  CHECK(D.FrameCount==1 && D.Frames[D.FrameHead].Contacts[0].X==303 && D.VhfReady==0);
  CHECK(EnqueueCalls==0);
  HmVhfReady(&D); HmReadWork((WDFWORKITEM)3);
  CHECK(SubmitCalls==2 && Reports[1].ContactCount==1);
  CHECK(Reports[1].Contacts[0].Flags==0 && Reports[1].Contacts[0].X==101 && Reports[1].Contacts[0].Y==201);
  CHECK(D.HasPendingFrame==1 && D.PendingFrame.Contacts[0].X==303 && D.VhfReady==0);
  CHECK(EnqueueCalls==1);
  HmVhfReady(&D); HmReadWork((WDFWORKITEM)3);
  CHECK(SubmitCalls==3 && Reports[2].Contacts[0].Flags==3);
  CHECK(Reports[2].Contacts[0].X==303 && Reports[2].Contacts[0].Y==404 && D.HasPendingFrame==0);
  CHECK(EnqueueCalls==2);
  /* The work item writes after the 1st and 2nd accepted report, not the 3rd. */
  CHECK(D.Diag.ReportsSubmitted==3 && DiagWrites==2 && LastDiag.ReportsSubmitted==2);

  /* Power exit submits a lift while a VHF token is available; without one it retains it. */
  Init(); SetActiveState(700,800); D.VhfReady=1;
  CHECK(HmD0Exit((WDFDEVICE)1,WdfPowerDeviceD3)==STATUS_SUCCESS);
  CHECK(FlushCalls==1 && AcceptedReports==1 && D.HidState.ActiveMask==0);
  CHECK(Reports[0].Contacts[0].X==700 && Reports[0].Contacts[0].Y==800);
  CHECK(Reports[0].Contacts[0].Flags==0 && D.ReleasePending==0);
  CHECK(DiagWrites==1 && LastDiag.D0Exits==1 && LastDiag.ReportsSubmitted==1);
  Init(); SetActiveState(700,800);
  CHECK(HmD0Exit((WDFDEVICE)1,WdfPowerDeviceD3)==STATUS_SUCCESS);
  CHECK(FlushCalls==1 && AcceptedReports==0 && D.ReleasePending==1);
  CHECK(D.HidState.ActiveMask==1);

  /* Pen. A hover sample whose block has its own checksum, in an event without
   * fingers: the empty finger frame sends nothing (nothing is down) and the
   * pen goes out as input report 3. */
  Init(); D.VhfReady=1; PacketValid=0; SetPenTail(7000,11200,0,-12,33,0x01,87,0,1);
  CHECK(HmInterruptIsr((WDFINTERRUPT)2,0));
  CHECK(D.Diag.FramesOk==1 && D.Diag.FramesWholeChecksum==0 && D.Diag.PenTails==1);
  CHECK(D.Diag.PenPresent==1 && D.Diag.PenTipDown==0 && D.Diag.PenLastBattery==0x157);
  CHECK(D.FrameCount==1 && D.PenCount==1 && D.PenQueuedInRange==1 && EnqueueCalls==1);
  CHECK(DiagWrites==1 && LastDiag.PenTails==1 && !memcmp(LastDiag.LastTail,PenTail,HM_PEN_BYTES));
  HmReadWork((WDFWORKITEM)3);
  CHECK(SubmitCalls==1 && SubmitIds[0]==HM_PEN_REPORT_ID && D.VhfReady==0);
  CHECK(PenReports[0].Flags==HM_PEN_IN_RANGE && PenReports[0].X==7000 && PenReports[0].Y==11200);
  CHECK(PenReports[0].Pressure==0 && PenReports[0].TiltX==-1200 && PenReports[0].TiltY==3300);
  CHECK(PenReports[0].Serial==0 && PenReports[0].Serial2==0);
  CHECK(D.PenState.InRange && !D.HasPendingPen && D.Diag.PenReportsSubmitted==1);
  CHECK(DiagWrites==2 && LastDiag.PenReportsSubmitted==1 && LastDiag.PenInRange==1 && LastDiag.ReportsSubmitted==0);
  /* Tip down with the barrel button under one 68-byte checksum. */
  SetPenTail(7010,11210,1234,5,-6,0x02,87,0,2);
  CHECK(HmInterruptIsr((WDFINTERRUPT)2,0));
  CHECK(D.Diag.FramesOk==2 && D.Diag.FramesWholeChecksum==1 && D.Diag.PenTipDown==1);
  HmVhfReady(&D); HmReadWork((WDFWORKITEM)3);
  CHECK(SubmitCalls==2 && SubmitIds[1]==HM_PEN_REPORT_ID);
  CHECK(PenReports[1].Flags==(HM_PEN_IN_RANGE|HM_PEN_TIP|HM_PEN_BARREL) && PenReports[1].Pressure==1234);
  CHECK(PenReports[1].X==7010 && PenReports[1].Y==11210 && PenReports[1].TiltX==500 && PenReports[1].TiltY==-600);
  /* Tip up: the first hover report repeats the tip-down position. */
  SetPenTail(7300,11500,0,0,0,0x01,87,0,1);
  CHECK(HmInterruptIsr((WDFINTERRUPT)2,0));
  HmVhfReady(&D); HmReadWork((WDFWORKITEM)3);
  CHECK(SubmitCalls==3 && PenReports[2].Flags==HM_PEN_IN_RANGE && PenReports[2].X==7010 && PenReports[2].Y==11210);
  /* Coordinates past the stock range check: the pen left. One report at
   * the last reported position, then nothing for later frames without it. */
  SetPenTail(0xffff,0xffff,0,0,0,0,0,0,1);
  CHECK(HmInterruptIsr((WDFINTERRUPT)2,0));
  CHECK(D.PenCount==1 && D.PenQueuedInRange==0 && D.Diag.PenPresent==3);
  HmVhfReady(&D); HmReadWork((WDFWORKITEM)3);
  CHECK(SubmitCalls==4 && PenReports[3].Flags==0 && PenReports[3].X==7010 && PenReports[3].Y==11210);
  CHECK(PenReports[3].Pressure==0 && !D.PenState.InRange && D.VhfReady==0);
  CHECK(HmInterruptIsr((WDFINTERRUPT)2,0));
  CHECK(D.PenCount==0 && D.Diag.PenTails==5);
  PenTailMode=0;
  CHECK(HmInterruptIsr((WDFINTERRUPT)2,0));
  CHECK(D.PenCount==0 && D.Diag.PenTailsZero==1 && D.Diag.FramesEmpty==1);
  HmVhfReady(&D); HmReadWork((WDFWORKITEM)3);
  CHECK(SubmitCalls==4 && D.VhfReady==1);
  CHECK(D.Diag.PenReportsSubmitted==4 && LastDiag.PenReportsSubmitted==4 && LastDiag.PenInRange==0);

  /* Fingers and pen from one event: the finger report, then the pen report.
   * An all-zero pen block later takes the pen out of range. */
  Init(); D.VhfReady=1; SetPenTail(500,600,0,0,0,0x01,40,0,1);
  CHECK(HmInterruptIsr((WDFINTERRUPT)2,0));
  HmReadWork((WDFWORKITEM)3);
  CHECK(SubmitCalls==1 && SubmitIds[0]==1 && Reports[0].Contacts[0].X==321 && D.HasPendingPen);
  HmVhfReady(&D); HmReadWork((WDFWORKITEM)3);
  CHECK(SubmitCalls==2 && SubmitIds[1]==HM_PEN_REPORT_ID && PenReports[1].X==500 && D.PenState.InRange);
  PenTailMode=0;
  CHECK(HmInterruptIsr((WDFINTERRUPT)2,0));
  CHECK(D.Diag.PenTailsZero==1 && D.PenCount==1);
  HmVhfReady(&D); HmReadWork((WDFWORKITEM)3);
  HmVhfReady(&D); HmReadWork((WDFWORKITEM)3);
  CHECK(SubmitCalls==4 && SubmitIds[2]==1 && SubmitIds[3]==HM_PEN_REPORT_ID);
  CHECK(PenReports[3].Flags==0 && PenReports[3].X==500 && PenReports[3].Y==600 && !D.PenState.InRange);

  /* A pen block failing the 68-byte sum carries nothing; the third in a row
   * takes an in-range pen out. The finger report keeps its own sum. */
  Init(); D.VhfReady=1; D.PenState.InRange=1; D.PenState.X=900; D.PenState.Y=901; D.PenQueuedInRange=1;
  SetPenTail(950,951,0,0,0,0x01,40,0,1); PenTailCorrupt=1;
  CHECK(HmInterruptIsr((WDFINTERRUPT)2,0) && HmInterruptIsr((WDFINTERRUPT)2,0));
  CHECK(D.Diag.PenTailsChecksum==2 && D.Diag.FramesOk==2 && D.PenCount==0 && D.PenErrorCount==2);
  CHECK(!memcmp(D.Diag.LastTail,PenTail,HM_PEN_BYTES));
  CHECK(HmInterruptIsr((WDFINTERRUPT)2,0));
  CHECK(D.Diag.PenTailsChecksum==3 && D.PenCount==1 && D.PenErrorCount==0 && !D.PenQueuedInRange);
  HmReadWork((WDFWORKITEM)3); HmVhfReady(&D); HmReadWork((WDFWORKITEM)3);
  CHECK(SubmitCalls==2 && SubmitIds[1]==HM_PEN_REPORT_ID && PenReports[1].Flags==0 && PenReports[1].X==900);
  CHECK(!D.PenState.InRange);

  /* Pen ID frames: the fourth part completes and checks the ID, which then
   * names the pen in its reports; battery stays from frames without the flag. */
  Init(); PacketValid=0;
  {
    static const UCHAR Id[8]={0x67,0x45,0x23,0x01,0xef,0xcd,0xab,0x0a};
    for (unsigned I=0;I<4;I++) {
      SetPenTail(100,200,0,0,0,0x09|(I<<4),Id[I*2],Id[I*2+1],1);
      CHECK(HmInterruptIsr((WDFINTERRUPT)2,0));
      HmVhfReady(&D); HmReadWork((WDFWORKITEM)3);
    }
  }
  CHECK(SubmitCalls==4 && PenReports[3].Serial==0x01234567u && PenReports[3].Serial2==0x00abcdefu);
  CHECK(PenReports[2].Serial==0 && D.Diag.PenIdFrames==4 && D.Diag.PenLastBattery==0);
  CHECK(LastDiag.PenReportsSubmitted==4 && LastDiag.PenIdMatches==1 && LastDiag.PenIdMismatches==0);

  /* Interrupt fault with fingers down and the pen in range: the finger lift,
   * then the pen leaves on the next token; nothing more after that. */
  Init(); SetActiveState(901,1002); D.VhfReady=1;
  D.PenState.InRange=1; D.PenState.Tip=1; D.PenState.X=1000; D.PenState.Y=2000; D.PenQueuedInRange=1;
  EventSpbStatus=STATUS_IO_DEVICE_ERROR;
  CHECK(HmInterruptIsr((WDFINTERRUPT)2,0) && HmInterruptIsr((WDFINTERRUPT)2,0) && HmInterruptIsr((WDFINTERRUPT)2,0));
  CHECK(D.InterruptFaulted==1 && D.Diag.PenTails==0 && D.Diag.PenTailsChecksum==0);
  HmReadWork((WDFWORKITEM)3);
  CHECK(DisableCalls==1 && SubmitCalls==1 && SubmitIds[0]==1 && D.PenLeavePending==1 && D.PenState.InRange);
  HmVhfReady(&D); HmReadWork((WDFWORKITEM)3);
  CHECK(SubmitCalls==2 && SubmitIds[1]==HM_PEN_REPORT_ID && PenReports[1].Flags==0);
  CHECK(PenReports[1].X==1000 && PenReports[1].Y==2000 && !D.PenState.InRange && !D.PenLeavePending);
  HmVhfReady(&D); HmReadWork((WDFWORKITEM)3);
  CHECK(SubmitCalls==2 && D.VhfReady==1 && !D.PenLeavePending && DisableCalls==1);

  /* A full pen queue drops its oldest sample. */
  Init();
  {
    HM_PEN P={0}; P.Present=1; P.Hover=1; P.Y=50;
    for (unsigned I=0;I<HM_PEN_QUEUE_DEPTH+1;I++) { P.X=(unsigned short)(10+I); CHECK(HmQueuePen(&D,&P)); }
    CHECK(D.PenCount==HM_PEN_QUEUE_DEPTH && D.Diag.PenDropped==1 && D.Pens[D.PenHead].X==11);
    P.Present=0; CHECK(HmQueuePen(&D,&P) && D.Diag.PenDropped==2 && !D.PenQueuedInRange);
    CHECK(!HmQueuePen(&D,&P) && !HmQueuePen(&D,NULL));
  }
  D.VhfReady=1; D.WorkQueued=1; HmReadWork((WDFWORKITEM)3);
  CHECK(SubmitCalls==1 && PenReports[0].X==12 && PenReports[0].Flags==HM_PEN_IN_RANGE);

  /* If a leave precedes a new stroke and VHF has no token, a full queue
   * must not carry the previous pen's ID into the new stroke. */
  Init();
  {
    HM_PEN P={0}; P.Present=1; P.Y=400; P.Pressure=300;
    D.PenState.InRange=D.PenState.Tip=D.PenQueuedInRange=1;
    D.PenState.X=111; D.PenState.Y=222; D.PenState.Serial=0x12345678;
    D.PenHead=HM_PEN_QUEUE_DEPTH-2;
    CHECK(HmQueuePen(&D,NULL));
    for (unsigned I=0;I<2*HM_PEN_QUEUE_DEPTH;I++) {
      P.X=(unsigned short)(300+I); CHECK(HmQueuePen(&D,&P));
    }
    CHECK(D.PenCount==HM_PEN_QUEUE_DEPTH && D.Diag.PenDropped==HM_PEN_QUEUE_DEPTH+1);
    SubmitStatus=STATUS_UNSUCCESSFUL;
    D.VhfReady=1; D.WorkQueued=1; HmReadWork((WDFWORKITEM)3);
    CHECK(SubmitCalls==1 && PenReports[0].Flags==0 && PenReports[0].X==111 && PenReports[0].Serial==0x12345678);
    CHECK(!AcceptedReports && D.HasPendingPen && D.PenState.InRange && D.PenState.Serial==0x12345678);
    SubmitStatus=STATUS_SUCCESS;
    HmVhfReady(&D); HmReadWork((WDFWORKITEM)3);
    CHECK(SubmitCalls==2 && !memcmp(&PenReports[0],&PenReports[1],sizeof(PenReports[0])) && !D.PenState.InRange);
    HmVhfReady(&D); HmReadWork((WDFWORKITEM)3);
    CHECK(SubmitCalls==3 && PenReports[2].Flags==(HM_PEN_IN_RANGE|HM_PEN_TIP) &&
          PenReports[2].X>=300 && !PenReports[2].Serial);
  }

  /* Vary the ring start and the position of a single release. Repeated
   * contacts can be coalesced without losing the release or reordering. */
  Init();
  for (unsigned Head=0;Head<HM_PEN_QUEUE_DEPTH;Head++) {
    for (unsigned Edge=0;Edge<HM_PEN_QUEUE_DEPTH;Edge++) {
      for (unsigned Hover=0;Hover<=1;Hover++) {
        HM_PEN P={0},Out={0}; unsigned LastX=0,Seen=0;
        D.PenHead=(UCHAR)Head; D.PenQueuedInRange=1;
        for (unsigned I=0;I<=HM_PEN_QUEUE_DEPTH;I++) {
          P.X=(unsigned short)(100+I); P.Present=(UCHAR)(I!=Edge || Hover);
          P.Hover=(UCHAR)(I==Edge && Hover);
          CHECK(HmQueuePen(&D,&P));
        }
        CHECK(D.PenCount==HM_PEN_QUEUE_DEPTH);
        while (HmDequeuePen(&D,&Out)) {
          if (!Out.Present || Out.Hover) {
            CHECK(Out.Hover==Hover && Out.Present==Hover); Seen++;
          } else {
            CHECK(Out.X>LastX && ((Out.X>100+Edge)==(Seen!=0))); LastX=Out.X;
          }
        }
        CHECK(Seen==1 && LastX==100+HM_PEN_QUEUE_DEPTH);
      }
    }
  }

  /* Power exit takes the pen out of range with the token it has; when the
   * finger lift used the token, the next D0 entry reports it first. */
  Init(); D.VhfReady=1; D.PenState.InRange=1; D.PenState.X=31; D.PenState.Y=32;
  CHECK(HmD0Exit((WDFDEVICE)1,WdfPowerDeviceD3)==STATUS_SUCCESS);
  CHECK(SubmitCalls==1 && SubmitIds[0]==HM_PEN_REPORT_ID && PenReports[0].Flags==0 && PenReports[0].X==31);
  CHECK(!D.PenState.InRange && !D.PenLeavePending && LastDiag.PenReportsSubmitted==1 && LastDiag.PenInRange==0);
  Init(); SetActiveState(700,800); D.VhfReady=1;
  D.PenState.InRange=1; D.PenState.X=41; D.PenState.Y=42; D.PenCount=1; D.HasPendingPen=1;
  CHECK(HmD0Exit((WDFDEVICE)1,WdfPowerDeviceD3)==STATUS_SUCCESS);
  CHECK(SubmitCalls==1 && SubmitIds[0]==1 && D.PenLeavePending==1 && D.PenState.InRange);
  CHECK(!D.PenCount && !D.HasPendingPen);
  CHECK(HmD0Entry((WDFDEVICE)1,WdfPowerDeviceD3)==STATUS_SUCCESS && D.Active);
  CHECK(D.PenLeavePending==1 && D.FrameCount==1);
  HmVhfReady(&D); HmReadWork((WDFWORKITEM)3);
  CHECK(SubmitCalls==2 && SubmitIds[1]==HM_PEN_REPORT_ID && PenReports[1].Flags==0 && PenReports[1].X==41);
  HmVhfReady(&D); HmReadWork((WDFWORKITEM)3);
  CHECK(SubmitCalls==3 && SubmitIds[2]==1 && Reports[2].Contacts[0].X==PacketX && !D.PenState.InRange);

  /* Verify physical geometry (0.1 mm) and 100 us ScanTime units in HmReportDescriptorLandscape. */
  {
    const UCHAR PhysX[]={0x55,0x0e,0x65,0x11,0x35,0x00,0x46,0xc8,0x0b};
    const UCHAR PhysY[]={0x09,0x31,0x46,0x5d,0x07};
    const UCHAR ScanUnits[]={0x09,0x56,0x55,0x0c,0x66,0x01,0x10,0x35,0x00,0x47,0xff,0xff,0x00,0x00};
    unsigned FoundX=0,FoundY=0,FoundScan=0;
    for (unsigned I=0;I+sizeof(PhysX)<=sizeof(HmReportDescriptorLandscape);I++) {
      unsigned Match=1;
      for (unsigned J=0;J<sizeof(PhysX);J++) if (HmReportDescriptorLandscape[I+J]!=PhysX[J]) { Match=0; break; }
      if (Match) FoundX++;
    }
    for (unsigned I=0;I+sizeof(PhysY)<=sizeof(HmReportDescriptorLandscape);I++) {
      unsigned Match=1;
      for (unsigned J=0;J<sizeof(PhysY);J++) if (HmReportDescriptorLandscape[I+J]!=PhysY[J]) { Match=0; break; }
      if (Match) FoundY++;
    }
    for (unsigned I=0;I+sizeof(ScanUnits)<=sizeof(HmReportDescriptorLandscape);I++) {
      unsigned Match=1;
      for (unsigned J=0;J<sizeof(ScanUnits);J++) if (HmReportDescriptorLandscape[I+J]!=ScanUnits[J]) { Match=0; break; }
      if (Match) FoundScan++;
    }
    /* Ten fingers and the pen share the panel's physical size. */
    CHECK(FoundX==HM_MAX_CONTACTS+1 && FoundY==HM_MAX_CONTACTS+1 && FoundScan==1);
  }
  /* Landscape transforms map the raw portrait frame onto the 2240x1400 screen. */
  {
    HM_FRAME F; HM_HID_REPORT R; HM_HID_STATE Prev={0},Next;
    const UCHAR LogX[]={0x26,0xc0,0x08};
    const UCHAR LogY[]={0x26,0x78,0x05};
    const UCHAR PortraitPhysX[]={0x46,0x5d,0x07};
    unsigned FoundLogX=0,FoundLogY=0,FoundPortraitX=0;
    memset(&F,0,sizeof(F)); F.Count=1;
    F.Contacts[0].Active=1; F.Contacts[0].Pressure=5;
    F.Contacts[0].X=0; F.Contacts[0].Y=0;
    CHECK(HmBuildHidReport(&F,HmOrientationLandscapeXY,&Prev,&R,&Next));
    CHECK(R.Contacts[0].X==0 && R.Contacts[0].Y==0);
    F.Contacts[0].X=1399; F.Contacts[0].Y=0;
    CHECK(HmBuildHidReport(&F,HmOrientationLandscapeXY,&Prev,&R,&Next));
    CHECK(R.Contacts[0].X==0 && R.Contacts[0].Y==1399);
    F.Contacts[0].X=0; F.Contacts[0].Y=2239;
    CHECK(HmBuildHidReport(&F,HmOrientationLandscapeXY,&Prev,&R,&Next));
    CHECK(R.Contacts[0].X==2239 && R.Contacts[0].Y==0);
    F.Contacts[0].X=1399; F.Contacts[0].Y=2239;
    CHECK(HmBuildHidReport(&F,HmOrientationLandscapeXY,&Prev,&R,&Next));
    CHECK(R.Contacts[0].X==2239 && R.Contacts[0].Y==1399);
    F.Contacts[0].X=0; F.Contacts[0].Y=0;
    CHECK(HmBuildHidReport(&F,HmOrientationLandscapeXYFlipY,&Prev,&R,&Next));
    CHECK(R.Contacts[0].X==0 && R.Contacts[0].Y==1400);
    CHECK(HmBuildHidReport(&F,HmOrientationLandscapeXYFlipX,&Prev,&R,&Next));
    CHECK(R.Contacts[0].X==2240 && R.Contacts[0].Y==0);
    CHECK(HmBuildHidReport(&F,HmOrientationLandscapeXYFlipXY,&Prev,&R,&Next));
    CHECK(R.Contacts[0].X==2240 && R.Contacts[0].Y==1400);
    F.Contacts[0].X=1400; F.Contacts[0].Y=2240;
    CHECK(HmBuildHidReport(&F,HmOrientationLandscapeXYFlipXY,&Prev,&R,&Next));
    CHECK(R.Contacts[0].X==0 && R.Contacts[0].Y==0);
    F.Contacts[0].X=123; F.Contacts[0].Y=456;
    CHECK(HmBuildHidReport(&F,HmOrientationPortrait,&Prev,&R,&Next));
    CHECK(R.Contacts[0].X==123 && R.Contacts[0].Y==456);
    CHECK(!HmBuildHidReport(&F,(HM_ORIENTATION)5,&Prev,&R,&Next));
    for (unsigned I=0;I+3<=sizeof(HmReportDescriptorLandscape);I++) {
      unsigned MX=1,MY=1;
      for (unsigned J=0;J<3;J++) {
        if (HmReportDescriptorLandscape[I+J]!=LogX[J]) MX=0;
        if (HmReportDescriptorLandscape[I+J]!=LogY[J]) MY=0;
      }
      FoundLogX+=MX; FoundLogY+=MY;
    }
    for (unsigned I=0;I+3<=sizeof(HmReportDescriptorPortrait);I++) {
      unsigned M=1;
      for (unsigned J=0;J<3;J++) if (HmReportDescriptorPortrait[I+J]!=PortraitPhysX[J]) M=0;
      FoundPortraitX+=M;
    }
    CHECK(FoundLogX==HM_MAX_CONTACTS && FoundLogY==HM_MAX_CONTACTS);
    CHECK(FoundPortraitX==HM_MAX_CONTACTS+1);
  }
  CHECK(sizeof(HM_HID_REPORT)==74 && Checks>120);
  return Failure;
}
