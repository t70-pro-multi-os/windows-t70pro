/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Exercise the actual ARM64 KMDF owner and dispatch with mocked providers. */
#include <ntddk.h>
#include <wdf.h>
#include <acpiioct.h>

static NTSTATUS TestLinks(const GUID *,PDEVICE_OBJECT,ULONG,PWSTR *);
static void TestFree(PVOID);
static void TestUnicode(PUNICODE_STRING,PCWSTR);
static NTSTATUS TestDelay(KPROCESSOR_MODE,BOOLEAN,PLARGE_INTEGER);
static NTSTATUS TestRegisterNotify(IO_NOTIFICATION_EVENT_CATEGORY,ULONG,PVOID,PDRIVER_OBJECT,
    PDRIVER_NOTIFICATION_CALLBACK_ROUTINE,PVOID,PVOID *);
static NTSTATUS TestUnregisterNotify(PVOID);
static SIZE_T TestCompareMemory(const VOID *,const VOID *,SIZE_T);
static PDEVICE_OBJECT TestPhysicalDevice(WDFDEVICE);
static NTSTATUS TestOpenKey(PDEVICE_OBJECT,ULONG,ACCESS_MASK,PHANDLE);
static NTSTATUS TestSetKey(HANDLE,PUNICODE_STRING,ULONG,ULONG,PVOID,ULONG);
static NTSTATUS TestCloseKey(HANDLE);
#undef WdfDeviceWdmGetPhysicalDevice
#undef IoOpenDeviceRegistryKey
#undef ZwSetValueKey
#undef ZwClose
#define WdfDeviceWdmGetPhysicalDevice TestPhysicalDevice
#define IoOpenDeviceRegistryKey TestOpenKey
#define ZwSetValueKey TestSetKey
#define ZwClose TestCloseKey
#undef IoRegisterPlugPlayNotification
#undef IoUnregisterPlugPlayNotificationEx
#undef RtlCompareMemory
#define IoRegisterPlugPlayNotification TestRegisterNotify
#define IoUnregisterPlugPlayNotificationEx TestUnregisterNotify
#define RtlCompareMemory TestCompareMemory
#undef IoGetDeviceInterfaces
#undef ExFreePool
#undef RtlInitUnicodeString
#undef KeDelayExecutionThread
#define IoGetDeviceInterfaces TestLinks
#define ExFreePool TestFree
#define RtlInitUnicodeString TestUnicode
#define KeDelayExecutionThread TestDelay
#undef KeGetCurrentIrql
#define KeGetCurrentIrql() (PASSIVE_LEVEL)
static ULONG MockT70Debug(ULONG Component, ULONG Level, PCSTR Format, ...) {
    (void)Component; (void)Level; (void)Format;
    return 0;
}
#define DbgPrintEx MockT70Debug
#include "Driver.c"
#undef KeGetCurrentIrql
#undef DbgPrintEx

#define DEV ((WDFDEVICE)0x10)
#define DRIVER ((WDFDRIVER)0x11)
#define INIT ((PWDFDEVICE_INIT)0x12)
#define RAW ((WDFCMRESLIST)0x15)
#define TRANS ((WDFCMRESLIST)0x16)
#define LOCK ((WDFWAITLOCK)0x20)
#define TIMER ((WDFTIMER)0x21)
#define IRQ ((WDFINTERRUPT)0x22)
#define GATE ((WDFIOTARGET)0x25)
#define KEYS ((WDFIOTARGET)0x26)
#define PDO ((WDFIOTARGET)0x27)
#define BAT ((WDFIOTARGET)0x28)
#define DRIVER_OBJECT ((PDRIVER_OBJECT)0x2A)
#define REGISTRATION ((PVOID)0x2B)
#define ROUTE ((uint32_t)(MTK_RTC_ROUTE_TOKEN|123U))
#define CHECK(C) do { ++MtkPmicWakeAssertionCount; if (!(C) && !Failure) Failure=__LINE__; } while (0)

static PMIC_WAKE_DEVICE Device;
static WDF_PNPPOWER_EVENT_CALLBACKS Pnp;
static WDF_POWER_POLICY_EVENT_CALLBACKS Policy;
static WDF_INTERRUPT_CONFIG Interrupt;
static CM_PARTIAL_RESOURCE_DESCRIPTOR Raw,Translated;
static WDFFUNC Functions[WdfFunctionTableNumEntries];
const WDFFUNC *WdfFunctions=Functions;
PWDF_DRIVER_GLOBALS WdfDriverGlobals;
BOOLEAN WdfClientVersionHigherThanFramework;
ULONG WdfStructureCount;
WDF_STRUCT_INFO WdfStructures;
__declspec(dllexport) volatile ULONG MtkPmicWakeAssertionCount;

static unsigned Failure,TargetCalls,OpenCalls,CloseCalls,Deletes,References,ReadCalls,ServiceCalls;
static unsigned AcquireCalls,ReleaseCalls,DelayCalls,KeyCalls,HoldCalls,UnholdCalls,NotifyCalls;
static unsigned TimerStarts,TimerStops,RouteBusy,ReleaseBusy,NotifyBusy,TranslatedCount;
static unsigned DeviceFailureCalls;
static ULONG DeviceFailureAction;
static MALI_RESULT RouteResult=MaliOk;
static uint32_t Root,LatchedAlarm,NextAlarm;
static uint32_t LastNotification,LastMarked;
static unsigned MarkCalls,MarkBusy;
static MALI_RESULT MarkResult=MaliOk;
static uint16_t Keys;
static BOOLEAN Locked,TimerQueued,LineAsserted,MultipleGate,NoKey,KeyBusy,MaskHeld;
static unsigned GateNotReady;
static BOOLEAN MalformedNotify;
static MALI_RESULT ReadResult;
static BOOLEAN BatterySupported,BatteryAvailable,BatteryEnabled,BatteryIrq;
static unsigned BatteryReadies,BatteryCloses,BatterySignals,BatteryAcks,BatteryAckBusy;
static BOOLEAN BatteryFollowUp;
static uint32_t BatteryGeneration;
static PDRIVER_NOTIFICATION_CALLBACK_ROUTINE BatteryPnp;
static PVOID BatteryPnpContext;

static WAKE_DIAG_RECORD PublishedWake;
static unsigned WakeWrites;
static PDEVICE_OBJECT TestPhysicalDevice(WDFDEVICE Dev)
{
  CHECK(Dev==DEV && !Locked);
  return (PDEVICE_OBJECT)PDO;
}
static NTSTATUS TestOpenKey(PDEVICE_OBJECT Pdo,ULONG Type,ACCESS_MASK Access,PHANDLE Key)
{
  CHECK(Pdo==(PDEVICE_OBJECT)PDO && Type==PLUGPLAY_REGKEY_DEVICE && Access==KEY_SET_VALUE && !Locked);
  *Key=(HANDLE)0x51;
  return STATUS_SUCCESS;
}
static NTSTATUS TestSetKey(HANDLE Key,PUNICODE_STRING Name,ULONG Index,ULONG Kind,PVOID Data,ULONG Bytes)
{
  const WCHAR Expected[]=L"MtkPmicWakeDiagV1";
  const WAKE_DIAG_RECORD *Value=Data;
  CHECK(Key==(HANDLE)0x51 && Index==0 && Kind==REG_BINARY && !Locked &&
        Name->Length==sizeof(Expected)-sizeof(WCHAR) &&
        TestCompareMemory(Name->Buffer,Expected,Name->Length)==Name->Length &&
        Bytes==sizeof(PublishedWake) && Value->Version==1 && Value->Count==WakeDiagCount);
  PublishedWake=*Value;
  ++WakeWrites;
  return STATUS_SUCCESS;
}
static NTSTATUS TestCloseKey(HANDLE Key)
{
  CHECK(Key==(HANDLE)0x51 && !Locked);
  return STATUS_SUCCESS;
}
static BOOLEAN WakeObserved(WAKE_DIAG_PHASE Phase,ULONG Code)
{
  return PublishedWake.Phase[Phase]==(0x100000000ULL|Code);
}

static NTSTATUS TestLinks(const GUID *Guid,PDEVICE_OBJECT Pdo,ULONG Flags,PWSTR *Links)
{
  static const GUID KeyDevice=GUID_DEVINTERFACE_MTK_BUTTONS_POWER_KEY;
  static WCHAR GateLinks[]={L'G',0,0};
  static WCHAR TwoGates[]={L'G',0,L'g',0,0};
  static WCHAR KeyLinks[]={L'K',0,0};
  static WCHAR NoKeys[]={0};
  static WCHAR BatteryLinks[]={L'B',0,0};
  CHECK(!Pdo && !Flags);
  if (Guid->Data1==GUID_DEVINTERFACE_MTK_PMIC_IRQ_GATE.Data1)
    *Links=MultipleGate?TwoGates:GateLinks;
  else if (Guid->Data1==GUID_DEVINTERFACE_MTK_BATTERY_PMIC_TRIP.Data1)
    *Links=BatteryAvailable?BatteryLinks:NoKeys;
  else {
    CHECK(Guid->Data1==KeyDevice.Data1);
    *Links=NoKey?NoKeys:KeyLinks;
  }
  return STATUS_SUCCESS;
}

static NTSTATUS TestRegisterNotify(IO_NOTIFICATION_EVENT_CATEGORY Category,ULONG Flags,PVOID Data,
    PDRIVER_OBJECT DriverObject,PDRIVER_NOTIFICATION_CALLBACK_ROUTINE Callback,
    PVOID CallbackContext,PVOID *Entry)
{
  CHECK(Category==EventCategoryDeviceInterfaceChange &&
      Flags==PNPNOTIFY_DEVICE_INTERFACE_INCLUDE_EXISTING_INTERFACES &&
      Data==(PVOID)&GUID_DEVINTERFACE_MTK_BATTERY_PMIC_TRIP && DriverObject==DRIVER_OBJECT &&
      Callback && CallbackContext==&Device && !BatteryPnp && !Locked);
  BatteryPnp=Callback;
  BatteryPnpContext=CallbackContext;
  *Entry=REGISTRATION;
  return STATUS_SUCCESS;
}

static NTSTATUS TestUnregisterNotify(PVOID Entry)
{
  CHECK(Entry==REGISTRATION && BatteryPnp && !Locked && !Device.WorkerEnabled);
  BatteryPnp=NULL;
  return STATUS_SUCCESS;
}

static SIZE_T TestCompareMemory(const VOID *Left,const VOID *Right,SIZE_T Length)
{
  const UCHAR *A=Left,*B=Right;
  SIZE_T Equal=0;
  for (; Equal<Length && A[Equal]==B[Equal]; ++Equal) {}
  return Equal;
}

static void TestFree(PVOID Buffer) { CHECK(Buffer!=NULL); }

static void TestUnicode(PUNICODE_STRING Link,PCWSTR Buffer)
{
  USHORT Length=0;
  while (Buffer[Length]) ++Length;
  Link->Length=Length*sizeof(WCHAR);
  Link->MaximumLength=Link->Length+sizeof(WCHAR);
  Link->Buffer=(PWSTR)Buffer;
}

static NTSTATUS TestDelay(KPROCESSOR_MODE Mode,BOOLEAN Alertable,PLARGE_INTEGER Delay)
{
  CHECK(Mode==KernelMode && !Alertable && Delay->QuadPart==WDF_REL_TIMEOUT_IN_MS(5));
  ++DelayCalls;
  return STATUS_SUCCESS;
}

MALI_RESULT MtkSpmRtcReadPmicEvents(MTK_RTC_PMIC_EVENTS *Events)
{
  ++ReadCalls;
  if (ReadResult!=MaliOk) return ReadResult;
  BOOLEAN Pending=(Root&PMIC_SCK_PENDING) && NextAlarm;
  *Events=(MTK_RTC_PMIC_EVENTS){.Summary=Root,.RtcStatus=Pending?1:0,.KeyStatus=Keys,
    .Flags=(Pending || LatchedAlarm)?MTK_RTC_EVENT_PENDING:0,.Generation=LatchedAlarm};
  return MaliOk;
}

MALI_RESULT MtkSpmRtcMarkAlarmWake(uint32_t Generation)
{
  CHECK(Locked && Device.Online && Generation && !Device.Notifying);
  ++MarkCalls;
  LastMarked=Generation;
  if (MarkBusy) { --MarkBusy; return MaliBusy; }
  return Generation==LatchedAlarm?MarkResult:MaliInvalid;
}

MALI_RESULT MtkSpmRtcAcquireEventRoute(MTK_RTC_PMIC_EVENTS *Events)
{
  CHECK(Locked);
  ++AcquireCalls;
  if (RouteResult!=MaliOk) return RouteResult;
  if (RouteBusy) { --RouteBusy; return MaliBusy; }
  *Events=(MTK_RTC_PMIC_EVENTS){.Generation=ROUTE};
  return MaliOk;
}

MALI_RESULT MtkSpmRtcReleaseEventRoute(uint32_t Token,MTK_RTC_PMIC_EVENTS *Events)
{
  CHECK(Token==ROUTE && !Locked && !Device.Online && !TimerQueued);
  ++ReleaseCalls;
  if (ReleaseBusy) { --ReleaseBusy; return MaliBusy; }
  *Events=(MTK_RTC_PMIC_EVENTS){.Generation=ROUTE};
  return MaliOk;
}

MALI_RESULT MtkSpmRtcServicePmicAlarm(uint32_t Token,MTK_RTC_PMIC_EVENTS *Events)
{
  CHECK(Token==ROUTE && Locked && MaskHeld);
  ++ServiceCalls;
  uint32_t Flags=0;
  if (NextAlarm) {
    LatchedAlarm=NextAlarm;
    NextAlarm=0;
    Root&=~PMIC_SCK_PENDING;
    Flags=MTK_RTC_EVENT_SERVICED;
  }
  if (LatchedAlarm) Flags|=MTK_RTC_EVENT_PENDING;
  *Events=(MTK_RTC_PMIC_EVENTS){.Summary=Root,.KeyStatus=Keys,.Flags=Flags,.Generation=LatchedAlarm};
  return MaliOk;
}

static NTSTATUS NTAPI HoldGate(PVOID Context,PULONGLONG Token)
{
  CHECK(Context==(PVOID)GATE && Locked && !MaskHeld);
  if (GateNotReady) { --GateNotReady; return STATUS_DEVICE_NOT_READY; }
  *Token=++HoldCalls;
  MaskHeld=TRUE;
  return STATUS_SUCCESS;
}

static NTSTATUS NTAPI UnholdGate(PVOID Context,ULONGLONG Token)
{
  CHECK(Context==(PVOID)GATE && Locked && MaskHeld && Token==HoldCalls);
  ++UnholdCalls;
  if (LineAsserted) return STATUS_DEVICE_BUSY;
  MaskHeld=FALSE;
  return STATUS_SUCCESS;
}

static NTSTATUS NTAPI DrainKey(PVOID Context)
{
  CHECK(Context==(PVOID)KEYS && MaskHeld && Locked && Keys==5);
  ++KeyCalls;
  if (KeyBusy) return STATUS_DEVICE_BUSY;
  Keys=0;
  Root&=~PMIC_PSC_PENDING;
  return STATUS_SUCCESS;
}

MALI_RESULT MtkSpmBatteryTripRead(MTK_PMIC_BATTERY_TRIP *Trip)
{
  CHECK(!Locked);
  if (!BatterySupported) return MaliUnsupported;
  *Trip=(MTK_PMIC_BATTERY_TRIP){0};
  return MaliOk;
}

MALI_RESULT MtkSpmBatteryTripService(MTK_PMIC_BATTERY_TRIP *Trip)
{
  CHECK(Locked && BatterySupported);
  if (BatteryIrq) {
    Root&=~PMIC_BM_PENDING;
    BatteryIrq=FALSE;
    BatteryGeneration=77;
  }
  ULONG Causes=0;
  if (BatteryGeneration==77) Causes=MTK_BATTERY_TRIP_LOW;
  if (BatteryGeneration==78) Causes=MTK_BATTERY_TRIP_HIGH;
  *Trip=(MTK_PMIC_BATTERY_TRIP){.Event={.Token=12,.Generation=BatteryGeneration,
    .Causes=Causes,.Summary=Root}};
  return MaliOk;
}

MALI_RESULT MtkSpmBatteryTripAcknowledge(uint32_t Token,uint32_t Generation)
{
  CHECK(Locked && Token==12 && (Generation==77 || Generation==78) &&
        BatteryGeneration==Generation && !BatteryIrq &&
        BatterySignals==(Generation==78?2U:1U));
  ++BatteryAcks;
  if (BatteryAckBusy) { --BatteryAckBusy; return MaliBusy; }
  BatteryGeneration=BatteryFollowUp?78:0;
  BatteryFollowUp=FALSE;
  return MaliOk;
}

static NTSTATUS NTAPI EnableBattery(PVOID Context,BOOLEAN Ready)
{
  CHECK(Context==(PVOID)BAT && !Locked && BatteryEnabled!=Ready);
  BatteryEnabled=Ready;
  if (Ready) ++BatteryReadies;
  else ++BatteryCloses;
  return STATUS_SUCCESS;
}

static NTSTATUS NTAPI SignalBattery(PVOID Context,ULONG Causes)
{
  CHECK(Context==(PVOID)BAT && !Locked && BatteryEnabled && Causes==(BatteryGeneration==78?MTK_BATTERY_TRIP_HIGH:MTK_BATTERY_TRIP_LOW));
  ++BatterySignals;
  return STATUS_SUCCESS;
}

static void DropReference(PVOID Context)
{
  CHECK((Context==(PVOID)GATE || Context==(PVOID)KEYS || Context==(PVOID)BAT) && References && !Locked);
  --References;
}

static PVOID Context(PWDF_DRIVER_GLOBALS G,WDFOBJECT Object,PCWDF_OBJECT_CONTEXT_TYPE_INFO Type)
{
  UNREFERENCED_PARAMETER(G);
  CHECK(Object==(WDFOBJECT)DEV && Type->ContextSize==sizeof(Device));
  return &Device;
}

static void RegisterPnp(PWDF_DRIVER_GLOBALS G,PWDFDEVICE_INIT Init,PWDF_PNPPOWER_EVENT_CALLBACKS C)
{
  UNREFERENCED_PARAMETER(G);
  CHECK(Init==INIT);
  Pnp=*C;
}

static void RegisterPolicy(PWDF_DRIVER_GLOBALS G,PWDFDEVICE_INIT Init,PWDF_POWER_POLICY_EVENT_CALLBACKS C)
{
  UNREFERENCED_PARAMETER(G);
  CHECK(Init==INIT);
  Policy=*C;
}

static NTSTATUS CreateDevice(PWDF_DRIVER_GLOBALS G,PWDFDEVICE_INIT *Init,
    PWDF_OBJECT_ATTRIBUTES Attributes,WDFDEVICE *Output)
{
  UNREFERENCED_PARAMETER(G);
  CHECK(*Init==INIT && Attributes->ContextTypeInfo->ContextSize==sizeof(Device));
  *Output=DEV;
  return STATUS_SUCCESS;
}

static NTSTATUS IdleSettings(PWDF_DRIVER_GLOBALS G,WDFDEVICE WdfDevice,
    PWDF_DEVICE_POWER_POLICY_IDLE_SETTINGS Settings)
{
  UNREFERENCED_PARAMETER(G);
  CHECK(WdfDevice==DEV && Settings->IdleCaps==IdleCanWakeFromS0 &&
        Settings->DxState==PowerDeviceD3 && Settings->ExcludeD3Cold==WdfTrue);
  return STATUS_SUCCESS;
}

static NTSTATUS CreateLock(PWDF_DRIVER_GLOBALS G,PWDF_OBJECT_ATTRIBUTES Attr,WDFWAITLOCK *Out)
{
  UNREFERENCED_PARAMETER(G);
  CHECK(Attr->ParentObject==(WDFOBJECT)DEV);
  *Out=LOCK;
  return STATUS_SUCCESS;
}

static NTSTATUS TakeLock(PWDF_DRIVER_GLOBALS G,WDFWAITLOCK Handle,LONGLONG *Timeout)
{
  UNREFERENCED_PARAMETER(G);
  CHECK(Handle==LOCK && !Timeout && !Locked);
  Locked=TRUE;
  return STATUS_SUCCESS;
}

static VOID DropLock(PWDF_DRIVER_GLOBALS G,WDFWAITLOCK Handle)
{
  UNREFERENCED_PARAMETER(G);
  CHECK(Handle==LOCK && Locked);
  Locked=FALSE;
}

static NTSTATUS CreateTimer(PWDF_DRIVER_GLOBALS G,PWDF_TIMER_CONFIG Config,
                            PWDF_OBJECT_ATTRIBUTES Attr,WDFTIMER *Out)
{
  UNREFERENCED_PARAMETER(G);
  CHECK(Config->EvtTimerFunc==PmicWakeRecover && !Config->Period && !Config->AutomaticSerialization);
  CHECK(Attr->ExecutionLevel==WdfExecutionLevelPassive && Attr->ParentObject==(WDFOBJECT)DEV);
  *Out=TIMER;
  return STATUS_SUCCESS;
}

static BOOLEAN StartTimer(PWDF_DRIVER_GLOBALS G,WDFTIMER Handle,LONGLONG Delay)
{
  UNREFERENCED_PARAMETER(G);
  CHECK(Handle==TIMER && Locked && Delay<0 && Delay>=WDF_REL_TIMEOUT_IN_MS(PMIC_RETRY_MAX_MS));
  CHECK(Device.WorkerEnabled && Device.Online);
  ++TimerStarts;
  TimerQueued=TRUE;
  return FALSE;
}

static BOOLEAN StopTimer(PWDF_DRIVER_GLOBALS G,WDFTIMER Handle,BOOLEAN Wait)
{
  UNREFERENCED_PARAMETER(G);
  CHECK(Handle==TIMER && Wait && !Locked && !Device.Online && !Device.WorkerEnabled);
  ++TimerStops;
  TimerQueued=FALSE;
  return TRUE;
}

static WDFOBJECT TimerParent(PWDF_DRIVER_GLOBALS G,WDFTIMER Handle)
{
  UNREFERENCED_PARAMETER(G);
  CHECK(Handle==TIMER);
  return (WDFOBJECT)DEV;
}

static ULONG Count(PWDF_DRIVER_GLOBALS G,WDFCMRESLIST List)
{
  UNREFERENCED_PARAMETER(G);
  CHECK(List==RAW || List==TRANS);
  return List==RAW?1:TranslatedCount;
}

static PCM_PARTIAL_RESOURCE_DESCRIPTOR Descriptor(PWDF_DRIVER_GLOBALS G,WDFCMRESLIST List,ULONG Index)
{
  UNREFERENCED_PARAMETER(G);
  CHECK(!Index && (List==RAW || List==TRANS));
  return List==RAW?&Raw:&Translated;
}

static NTSTATUS CreateInterrupt(PWDF_DRIVER_GLOBALS G,WDFDEVICE WdfDevice,
    PWDF_INTERRUPT_CONFIG Config,PWDF_OBJECT_ATTRIBUTES Attr,WDFINTERRUPT *Out)
{
  UNREFERENCED_PARAMETER(G);
  CHECK(WdfDevice==DEV && !Attr && References==2 && ReadCalls);
  CHECK(Config->PassiveHandling && Config->CanWakeDevice && !Config->AutomaticSerialization);
  CHECK(Config->InterruptRaw==&Raw && Config->InterruptTranslated==&Translated && Config->WaitLock==LOCK);
  Interrupt=*Config;
  *Out=IRQ;
  return STATUS_SUCCESS;
}

static WDFDEVICE InterruptDevice(PWDF_DRIVER_GLOBALS G,WDFINTERRUPT Handle)
{
  UNREFERENCED_PARAMETER(G);
  CHECK(Handle==IRQ);
  return DEV;
}

static WDFDRIVER TestDeviceDriver(PWDF_DRIVER_GLOBALS G,WDFDEVICE WdfDevice)
{
  UNREFERENCED_PARAMETER(G);
  CHECK(WdfDevice==DEV);
  return DRIVER;
}

static PDRIVER_OBJECT TestDriverObject(PWDF_DRIVER_GLOBALS G,WDFDRIVER WdfDriver)
{
  UNREFERENCED_PARAMETER(G);
  CHECK(WdfDriver==DRIVER);
  return DRIVER_OBJECT;
}

static NTSTATUS CreateTarget(PWDF_DRIVER_GLOBALS G,WDFDEVICE WdfDevice,
    PWDF_OBJECT_ATTRIBUTES Attr,WDFIOTARGET *Out)
{
  UNREFERENCED_PARAMETER(G);
  CHECK(WdfDevice==DEV && !Attr && TargetCalls<=2);
  *Out=TargetCalls==0?GATE:(TargetCalls==1?KEYS:BAT);
  ++TargetCalls;
  return STATUS_SUCCESS;
}

static NTSTATUS OpenTarget(PWDF_DRIVER_GLOBALS G,WDFIOTARGET T,PWDF_IO_TARGET_OPEN_PARAMS Params)
{
  UNREFERENCED_PARAMETER(G);
  CHECK(Params->Type==WdfIoTargetOpenByName && Params->TargetDeviceName.Length==sizeof(WCHAR));
  CHECK((T==GATE && Params->TargetDeviceName.Buffer[0]==L'G') ||
        (T==KEYS && Params->TargetDeviceName.Buffer[0]==L'K') ||
        (T==BAT && Params->TargetDeviceName.Buffer[0]==L'B'));
  ++OpenCalls;
  return STATUS_SUCCESS;
}

static NTSTATUS QueryTarget(PWDF_DRIVER_GLOBALS G,WDFIOTARGET T,const GUID *Query,
    PINTERFACE Header,USHORT Size,USHORT Version,PVOID Data)
{
  static const GUID KeyQuery=GUID_MTK_BUTTONS_POWER_KEY_QUERY_V1;
  UNREFERENCED_PARAMETER(G);
  CHECK(!Data && Version==1 && (T==GATE || T==KEYS || T==BAT));
  Header->Size=Size;
  Header->Version=Version;
  Header->Context=(PVOID)T;
  Header->InterfaceDereference=DropReference;
  if (T==GATE) {
    MTK_PMIC_IRQ_GATE_INTERFACE *Interface=(MTK_PMIC_IRQ_GATE_INTERFACE *)Header;
    CHECK(Query->Data1==GUID_MTK_PMIC_IRQ_GATE_INTERFACE_V1.Data1 && Size==sizeof(*Interface));
    Interface->Acquire=HoldGate;
    Interface->Release=UnholdGate;
  } else if (T==BAT) {
    MTK_BATTERY_PMIC_TRIP_INTERFACE *Interface=(MTK_BATTERY_PMIC_TRIP_INTERFACE *)Header;
    CHECK(Query->Data1==GUID_MTK_BATTERY_PMIC_TRIP_INTERFACE_V1.Data1 && Size==sizeof(*Interface));
    Interface->SetReady=EnableBattery;
    Interface->NotifyTrip=SignalBattery;
  } else {
    MTK_BUTTONS_POWER_KEY_INTERFACE *Interface=(MTK_BUTTONS_POWER_KEY_INTERFACE *)Header;
    CHECK(Query->Data1==KeyQuery.Data1 && Size==sizeof(*Interface));
    Interface->DrainCapturedPowerKey=DrainKey;
  }
  ++References;
  return STATUS_SUCCESS;
}

static void CloseTarget(PWDF_DRIVER_GLOBALS G,WDFIOTARGET T)
{
  UNREFERENCED_PARAMETER(G);
  CHECK(T==GATE || T==KEYS || T==BAT);
  ++CloseCalls;
}

static void DeleteObject(PWDF_DRIVER_GLOBALS G,WDFOBJECT T)
{
  UNREFERENCED_PARAMETER(G);
  CHECK(T==(WDFOBJECT)GATE || T==(WDFOBJECT)KEYS || T==(WDFOBJECT)BAT);
  ++Deletes;
}

static WDFIOTARGET LocalTarget(PWDF_DRIVER_GLOBALS G,WDFDEVICE WdfDevice)
{
  UNREFERENCED_PARAMETER(G);
  CHECK(WdfDevice==DEV && !Locked);
  return PDO;
}

static NTSTATUS Notify(PWDF_DRIVER_GLOBALS G,WDFIOTARGET Target,WDFREQUEST Request,ULONG Code,
    PWDF_MEMORY_DESCRIPTOR Input,PWDF_MEMORY_DESCRIPTOR Output,
    PWDF_REQUEST_SEND_OPTIONS Options,PULONG_PTR Returned)
{
  UNREFERENCED_PARAMETER(G);
  CHECK(Target==PDO && !Request && Code==IOCTL_ACPI_EVAL_METHOD && !Locked && Device.Notifying);
  CHECK(Input->Type==WdfMemoryDescriptorTypeBuffer && Output->Type==WdfMemoryDescriptorTypeBuffer);
  ACPI_EVAL_INPUT_BUFFER_SIMPLE_INTEGER *In=Input->u.BufferType.Buffer;
  PACPI_EVAL_OUTPUT_BUFFER Out=Output->u.BufferType.Buffer;
  CHECK(In->Signature==ACPI_EVAL_INPUT_BUFFER_SIMPLE_INTEGER_SIGNATURE);
  CHECK(In->MethodName[0]=='P' && In->MethodName[1]=='N' && In->MethodName[2]=='T' && In->MethodName[3]=='F');
  CHECK(In->IntegerArgument==LatchedAlarm && Input->u.BufferType.Length==sizeof(*In));
  CHECK(Options->Timeout==WDF_REL_TIMEOUT_IN_MS(200) && (Options->Flags&WDF_REQUEST_SEND_OPTION_TIMEOUT));
  ++NotifyCalls;
  if (NotifyBusy) { --NotifyBusy; return STATUS_IO_TIMEOUT; }
  LastNotification=In->IntegerArgument;
  Out->Signature=ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE;
  Out->Length=sizeof(*Out);
  Out->Count=1;
  Out->Argument[0].Type=ACPI_METHOD_ARGUMENT_INTEGER;
  Out->Argument[0].DataLength=MalformedNotify?5:sizeof(ULONG);
  Out->Argument[0].Argument=0;
  *Returned=Out->Length;
  return STATUS_SUCCESS;
}

static VOID FailDevice(PWDF_DRIVER_GLOBALS Globals,WDFDEVICE Handle,ULONG Action)
{
  UNREFERENCED_PARAMETER(Globals);
  CHECK(Handle==DEV && Action==WdfDeviceFailedNoRestart && !Locked);
  ++DeviceFailureCalls;
  DeviceFailureAction=Action;
}

static void SetupFunctions(void)
{
  Functions[WdfObjectGetTypedContextWorkerTableIndex]=(WDFFUNC)Context;
  Functions[WdfDeviceInitSetPnpPowerEventCallbacksTableIndex]=(WDFFUNC)RegisterPnp;
  Functions[WdfDeviceInitSetPowerPolicyEventCallbacksTableIndex]=(WDFFUNC)RegisterPolicy;
  Functions[WdfDeviceCreateTableIndex]=(WDFFUNC)CreateDevice;
  Functions[WdfDeviceAssignS0IdleSettingsTableIndex]=(WDFFUNC)IdleSettings;
  Functions[WdfDeviceSetFailedTableIndex]=(WDFFUNC)FailDevice;
  Functions[WdfWaitLockCreateTableIndex]=(WDFFUNC)CreateLock;
  Functions[WdfWaitLockAcquireTableIndex]=(WDFFUNC)TakeLock;
  Functions[WdfWaitLockReleaseTableIndex]=(WDFFUNC)DropLock;
  Functions[WdfTimerCreateTableIndex]=(WDFFUNC)CreateTimer;
  Functions[WdfTimerStartTableIndex]=(WDFFUNC)StartTimer;
  Functions[WdfTimerStopTableIndex]=(WDFFUNC)StopTimer;
  Functions[WdfTimerGetParentObjectTableIndex]=(WDFFUNC)TimerParent;
  Functions[WdfCmResourceListGetCountTableIndex]=(WDFFUNC)Count;
  Functions[WdfCmResourceListGetDescriptorTableIndex]=(WDFFUNC)Descriptor;
  Functions[WdfInterruptCreateTableIndex]=(WDFFUNC)CreateInterrupt;
  Functions[WdfInterruptGetDeviceTableIndex]=(WDFFUNC)InterruptDevice;
  Functions[WdfIoTargetCreateTableIndex]=(WDFFUNC)CreateTarget;
  Functions[WdfIoTargetOpenTableIndex]=(WDFFUNC)OpenTarget;
  Functions[WdfIoTargetQueryForInterfaceTableIndex]=(WDFFUNC)QueryTarget;
  Functions[WdfIoTargetCloseTableIndex]=(WDFFUNC)CloseTarget;
  Functions[WdfObjectDeleteTableIndex]=(WDFFUNC)DeleteObject;
  Functions[WdfDeviceGetIoTargetTableIndex]=(WDFFUNC)LocalTarget;
  Functions[WdfDeviceGetDriverTableIndex]=(WDFFUNC)TestDeviceDriver;
  Functions[WdfDriverWdmGetDriverObjectTableIndex]=(WDFFUNC)TestDriverObject;
  Functions[WdfIoTargetSendIoctlSynchronouslyTableIndex]=(WDFFUNC)Notify;
}

static void RunTimer(void)
{
  CHECK(TimerQueued);
  TimerQueued=FALSE;
  PmicWakeRecover(TIMER);
}

static BOOLEAN RunIsr(void)
{
  CHECK(!Locked);
  Locked=TRUE;
  BOOLEAN Claimed=Interrupt.EvtInterruptIsr(IRQ,0);
  Locked=FALSE;
  return Claimed;
}

static void CheckAlarmWakeAttribution(void)
{
  static const struct {
    uint32_t RootAtWake, AlarmAtWake, LaterAlarm;
    BOOLEAN Triggered, ReadyFirst, CallbackFirst, BusyOnce;
    MALI_RESULT Result;
    uint32_t ExpectedMark;
  } Cases[]={
    {PMIC_SCK_PENDING,46,0,TRUE,TRUE,FALSE,FALSE,MaliUnsupported,46},
    {PMIC_SCK_PENDING,47,0,FALSE,TRUE,FALSE,FALSE,MaliOk,0},
    {PMIC_PSC_PENDING,0,48,TRUE,FALSE,FALSE,FALSE,MaliOk,0},
    {PMIC_BM_PENDING,0,0,TRUE,FALSE,FALSE,FALSE,MaliOk,0},
    {PMIC_PSC_PENDING|PMIC_SCK_PENDING,49,0,TRUE,FALSE,FALSE,FALSE,MaliOk,0},
    {0,0,50,TRUE,FALSE,FALSE,FALSE,MaliOk,0},
    {PMIC_SCK_PENDING,51,52,TRUE,FALSE,FALSE,FALSE,MaliOk,0},
    {PMIC_SCK_PENDING,53,0,TRUE,FALSE,TRUE,TRUE,MaliOk,53},
  };

  for (unsigned I=0;I<RTL_NUMBER_OF(Cases);I++) {
    unsigned BeforeMark=MarkCalls, BeforeNotify=NotifyCalls;
    uint32_t ExpectedAlarm=Cases[I].LaterAlarm?Cases[I].LaterAlarm:Cases[I].AlarmAtWake;
    LatchedAlarm=0; /* Clearing/reprogramming through AML ends retention. */
    MarkResult=Cases[I].Result;
    MarkBusy=Cases[I].BusyOnce;
    CHECK(!Root && !Device.PendingAlarm && !TimerQueued);
    CHECK(Policy.EvtDeviceArmWakeFromS0(DEV)==STATUS_SUCCESS);
    CHECK(Pnp.EvtDeviceD0ExitPreInterruptsDisabled(DEV,WdfPowerDeviceD3)==STATUS_SUCCESS);
    Root=Cases[I].RootAtWake;
    NextAlarm=Cases[I].AlarmAtWake;
    if (Root&PMIC_PSC_PENDING) Keys=5;
    if (Root&PMIC_BM_PENDING) {
      BatteryIrq=TRUE;
      BatterySignals=BatteryAcks=0;
    }
    CHECK(Pnp.EvtDeviceD0Entry(DEV,WdfPowerDeviceD3)==STATUS_SUCCESS);
    if (Cases[I].RootAtWake && !Cases[I].CallbackFirst) CHECK(RunIsr());
    if (Cases[I].LaterAlarm) {
      LatchedAlarm=0;
      NextAlarm=Cases[I].LaterAlarm;
      Root=PMIC_SCK_PENDING;
      CHECK(RunIsr());
    }
    if (Cases[I].ReadyFirst) {
      CHECK(Pnp.EvtDeviceD0EntryPostInterruptsEnabled(DEV,WdfPowerDeviceD3)==STATUS_SUCCESS);
      RunTimer();
      CHECK(NotifyCalls==BeforeNotify && !TimerQueued && Device.PendingAlarm==ExpectedAlarm);
    }
    if (Cases[I].Triggered) Policy.EvtDeviceWakeFromS0Triggered(DEV);
    if (Cases[I].CallbackFirst) CHECK(RunIsr());
    Policy.EvtDeviceDisarmWakeFromS0(DEV);
    CHECK(MarkCalls==BeforeMark && NotifyCalls==BeforeNotify);
    if (!Cases[I].ReadyFirst)
      CHECK(Pnp.EvtDeviceD0EntryPostInterruptsEnabled(DEV,WdfPowerDeviceD3)==STATUS_SUCCESS);
    if (Cases[I].BusyOnce) {
      RunTimer();
      CHECK(MarkCalls==BeforeMark+1 && NotifyCalls==BeforeNotify && TimerQueued);
    }
    RunTimer();
    if (Cases[I].RootAtWake&PMIC_BM_PENDING) RunTimer();
    CHECK(MarkCalls==BeforeMark+!!Cases[I].ExpectedMark+Cases[I].BusyOnce);
    if (Cases[I].ExpectedMark) CHECK(LastMarked==Cases[I].ExpectedMark);
    CHECK(NotifyCalls==BeforeNotify+!!ExpectedAlarm && !Device.PendingAlarm && !TimerQueued);
    if (ExpectedAlarm) CHECK(LastNotification==ExpectedAlarm);
  }
}

int TestMain(void)
{
  SetupFunctions();
  Raw.Type=Translated.Type=CmResourceTypeInterrupt;
  Raw.ShareDisposition=CmResourceShareDeviceExclusive;
  Translated.ShareDisposition=CmResourceShareDriverExclusive;
  CHECK(PmicWakeAdd(DRIVER,INIT)==STATUS_SUCCESS && Pnp.EvtDevicePrepareHardware &&
        Policy.EvtDeviceArmWakeFromS0==PmicWakeArm && !Policy.EvtDeviceArmWakeFromSx &&
        Policy.EvtDeviceWakeFromS0Triggered==PmicWakeS0Triggered &&
        Policy.EvtDeviceDisarmWakeFromS0==PmicWakeDisarm);
  CHECK(Pnp.EvtDevicePrepareHardware(DEV,RAW,TRANS)==STATUS_DEVICE_CONFIGURATION_ERROR);
  TranslatedCount=1;
  Raw.Flags=CM_RESOURCE_INTERRUPT_LATCHED;
  CHECK(Pnp.EvtDevicePrepareHardware(DEV,RAW,TRANS)==STATUS_DEVICE_CONFIGURATION_ERROR && !ReadCalls);
  Raw.Flags=0;
  Translated.Flags=CM_RESOURCE_INTERRUPT_MESSAGE;
  CHECK(Pnp.EvtDevicePrepareHardware(DEV,RAW,TRANS)==STATUS_DEVICE_CONFIGURATION_ERROR && !TargetCalls);
  Translated.Flags=CM_RESOURCE_INTERRUPT_WAKE_HINT;

  ReadResult=MaliUnsupported;
  CHECK(Pnp.EvtDevicePrepareHardware(DEV,RAW,TRANS)==STATUS_NOT_SUPPORTED && !TargetCalls);
  CHECK(WakeObserved(WakeDiagPrepareRtc,MaliUnsupported) &&
        WakeObserved(WakeDiagPrepareResult,(ULONG)STATUS_NOT_SUPPORTED));
  ReadResult=MaliOk;
  MultipleGate=TRUE;
  CHECK(Pnp.EvtDevicePrepareHardware(DEV,RAW,TRANS)==STATUS_DEVICE_CONFIGURATION_ERROR && !TargetCalls);
  MultipleGate=FALSE;
  NoKey=TRUE;
  CHECK(Pnp.EvtDevicePrepareHardware(DEV,RAW,TRANS)==STATUS_DEVICE_CONFIGURATION_ERROR &&
        TargetCalls==1 && CloseCalls==1 && Deletes==1 && !References);
  TargetCalls=0;
  NoKey=FALSE;
  CHECK(Pnp.EvtDevicePrepareHardware(DEV,RAW,TRANS)==STATUS_SUCCESS && TargetCalls==2 && Device.Interrupt==IRQ);
  /* GpioClx refuses the gate while the line is not connected: nothing to hold. */
  GateNotReady=1;
  CHECK(!RunIsr() && !ServiceCalls && !GateNotReady && !MaskHeld && !Device.GateToken);

  RouteBusy=1;
  CHECK(Pnp.EvtDeviceD0Entry(DEV,WdfPowerDeviceD3)==STATUS_SUCCESS && AcquireCalls==0 &&
        !Device.RouteToken && Device.Online);
  /* WDF connects the line before EvtInterruptEnable. A raised line in that
     window takes the gate and is claimed; enable keeps that lease. */
  CHECK(RunIsr() && !Device.Connected && Device.GateToken && MaskHeld && !ServiceCalls &&
        !TimerQueued && HoldCalls==1);
  Locked=TRUE;
  CHECK(Interrupt.EvtInterruptEnable(IRQ,DEV)==STATUS_SUCCESS && Device.Connected &&
        Device.GateToken && MaskHeld && HoldCalls==1);
  Locked=FALSE;
  CHECK(Policy.EvtDeviceArmWakeFromS0(DEV)==STATUS_DEVICE_BUSY);
  CHECK(Pnp.EvtDeviceD0EntryPostInterruptsEnabled(DEV,WdfPowerDeviceD3)==STATUS_SUCCESS);
  RunTimer();
  CHECK(AcquireCalls==2 && DelayCalls==1 && Device.RouteToken==ROUTE &&
        !Device.GateToken && !MaskHeld);
  CHECK(Policy.EvtDeviceArmWakeFromS0(DEV)==STATUS_SUCCESS && !MaskHeld && !TimerQueued &&
        HoldCalls==1 && UnholdCalls==1 && !NotifyCalls);

  Root=PMIC_PSC_PENDING;
  Keys=5;
  KeyBusy=TRUE;
  NotifyBusy=1;
  NextAlarm=42;
  CHECK(RunIsr() && KeyCalls==1 && Device.RetryDispatch && Device.GateToken && MaskHeld && TimerQueued);
  CHECK(Policy.EvtDeviceArmWakeFromS0(DEV)==STATUS_DEVICE_BUSY && !NotifyCalls && Device.PendingAlarm==42);
  RunTimer();
  CHECK(NotifyCalls==1 && Device.PendingAlarm==42 && MaskHeld && TimerQueued && Keys==5);
  KeyBusy=FALSE;
  LineAsserted=TRUE;
  RunTimer();
  CHECK(NotifyCalls==2 && LastNotification==42 && !Device.PendingAlarm &&
        Device.RetryDispatch && Device.GateToken && MaskHeld && !Keys && TimerQueued);
  LineAsserted=FALSE;
  RunTimer();
  CHECK(!MaskHeld && !Device.GateToken && !Device.RetryDispatch && !TimerQueued && NotifyCalls==2);
  CHECK(RunIsr() && !TimerQueued && NotifyCalls==2);

  NextAlarm=43;
  MalformedNotify=TRUE;
  CHECK(RunIsr() && TimerQueued);
  RunTimer();
  CHECK(Device.PendingAlarm==43 && TimerQueued && Device.NotifiedAlarm==42);
  MalformedNotify=FALSE;
  RunTimer();
  CHECK(Device.NotifiedAlarm==43 && !Device.PendingAlarm && !TimerQueued && NotifyCalls==4);

  CHECK(Pnp.EvtDeviceD0ExitPreInterruptsDisabled(DEV,WdfPowerDeviceD3)==STATUS_SUCCESS && !Device.Online);
  unsigned Before=TimerStarts;
  NextAlarm=44;
  CHECK(RunIsr() && TimerStarts==Before && Device.PendingAlarm==44);
  Locked=TRUE;
  CHECK(Interrupt.EvtInterruptDisable(IRQ,DEV)==STATUS_SUCCESS && !Device.Connected);
  Locked=FALSE;
  /* GpioClx still delivers the line until the disconnect. It is serviced
     through the retained route and claimed; a quiet PMIC releases the gate. */
  CHECK(RunIsr() && TimerStarts==Before && !MaskHeld && !Device.GateToken);
  {
    /* A raised line that cannot be drained yet stays masked by the lease
       until the disconnect revokes it; the driver forgets that token. */
    unsigned BeforeKeys=KeyCalls,BeforeHolds=HoldCalls;
    Root=PMIC_PSC_PENDING;
    Keys=5;
    KeyBusy=TRUE;
    LineAsserted=TRUE;
    CHECK(RunIsr() && KeyCalls==BeforeKeys+1 && HoldCalls==BeforeHolds+1 && MaskHeld &&
          !Device.GateToken && TimerStarts==Before);
    MaskHeld=FALSE; /* the disconnect revokes the lease */
    KeyBusy=FALSE;
    LineAsserted=FALSE;
  }
  CHECK(Pnp.EvtDeviceD0Entry(DEV,WdfPowerDeviceD3)==STATUS_SUCCESS && AcquireCalls==2);
  Locked=TRUE;
  CHECK(Interrupt.EvtInterruptEnable(IRQ,DEV)==STATUS_SUCCESS);
  Locked=FALSE;
  CHECK(Pnp.EvtDeviceD0EntryPostInterruptsEnabled(DEV,WdfPowerDeviceD3)==STATUS_SUCCESS);
  RunTimer();
  CHECK(Device.NotifiedAlarm==44 && NotifyCalls==5 && !TimerQueued);

  /* A wake-capable interrupt stays connected during S0 idle. WDF restores
     D0 before invoking the wake ISR, and runs D0Ready afterwards. */
  LatchedAlarm=0;
  CHECK(Policy.EvtDeviceArmWakeFromS0(DEV)==STATUS_SUCCESS);
  CHECK(Pnp.EvtDeviceD0ExitPreInterruptsDisabled(DEV,WdfPowerDeviceD3)==STATUS_SUCCESS && Device.Connected);
  Before=TimerStarts;
  NextAlarm=45;
  Root=PMIC_SCK_PENDING;
  CHECK(Pnp.EvtDeviceD0Entry(DEV,WdfPowerDeviceD3)==STATUS_SUCCESS && AcquireCalls==2);
  CHECK(RunIsr() && TimerStarts==Before && Device.PendingAlarm==45 && !MarkCalls);
  Policy.EvtDeviceWakeFromS0Triggered(DEV);
  CHECK(!MarkCalls && Device.WakeMarkPending==45 && NotifyCalls==5);
  Policy.EvtDeviceDisarmWakeFromS0(DEV);
  CHECK(Pnp.EvtDeviceD0EntryPostInterruptsEnabled(DEV,WdfPowerDeviceD3)==STATUS_SUCCESS);
  RunTimer();
  CHECK(Device.NotifiedAlarm==45 && NotifyCalls==6 && !TimerQueued && MarkCalls==1 && LastMarked==45);

  CHECK(Pnp.EvtDeviceD0ExitPreInterruptsDisabled(DEV,WdfPowerDeviceD3Final)==STATUS_SUCCESS);
  Locked=TRUE;
  CHECK(Interrupt.EvtInterruptDisable(IRQ,DEV)==STATUS_SUCCESS);
  Locked=FALSE;
  ReleaseBusy=1;
  CHECK(Pnp.EvtDeviceReleaseHardware(DEV,TRANS)==STATUS_SUCCESS && ReleaseCalls==2 &&
        DelayCalls==2 && !Device.RouteToken && !Device.Interrupt && !References);
  CHECK(OpenCalls==3 && CloseCalls==3 && Deletes==3 && TimerStops==4 && !Locked);

  TargetCalls=0;
  BatterySupported=TRUE;
  CHECK(Pnp.EvtDevicePrepareHardware(DEV,RAW,TRANS)==STATUS_SUCCESS);
  CHECK(Pnp.EvtDeviceD0Entry(DEV,WdfPowerDeviceD3Final)==STATUS_SUCCESS);
  Locked=TRUE;
  CHECK(Interrupt.EvtInterruptEnable(IRQ,DEV)==STATUS_SUCCESS);
  Locked=FALSE;
  CHECK(Pnp.EvtDeviceD0EntryPostInterruptsEnabled(DEV,WdfPowerDeviceD3Final)==STATUS_SUCCESS);
  RunTimer();
  CHECK(!BatteryEnabled && !BatterySignals && TargetCalls==2);

  /* A later BAT0 start attaches without restarting or masking the other
     users. A lost firmware acknowledgement does not submit the trip twice. */
  BatteryAvailable=TRUE;
  DEVICE_INTERFACE_CHANGE_NOTIFICATION Arrival={0};
  Arrival.Event.Data1=0xcb3a4004;
  CHECK(BatteryPnp(&Arrival,BatteryPnpContext)==STATUS_SUCCESS && TimerQueued);
  RunTimer();
  CHECK(BatteryEnabled && BatteryReadies==1 && TargetCalls==3 && References==3);
  Root=PMIC_PSC_PENDING|PMIC_BM_PENDING;
  Keys=5;
  BatteryIrq=TRUE;
  BatteryAckBusy=1;
  BatteryFollowUp=TRUE;
  unsigned BeforeKeys=KeyCalls;
  CHECK(RunIsr() && KeyCalls==BeforeKeys+1 && !Root && !BatteryIrq && !BatterySignals && !MaskHeld);
  RunTimer();
  CHECK(BatterySignals==1 && BatteryAcks==1 && BatteryGeneration==77 && TimerQueued);
  RunTimer();
  CHECK(BatterySignals==1 && BatteryAcks==2 && BatteryGeneration==78 && TimerQueued);
  /* The firmware has drained the second IRQ; only the deferred read sees it. */
  CHECK(!Root && !BatteryIrq);
  RunTimer();
  CHECK(BatterySignals==2 && BatteryAcks==3 && !BatteryGeneration && TimerQueued);
  RunTimer();
  CHECK(BatterySignals==2 && BatteryAcks==3 && !TimerQueued);

  CheckAlarmWakeAttribution();

  CHECK(Pnp.EvtDeviceD0ExitPreInterruptsDisabled(DEV,WdfPowerDeviceD3Final)==STATUS_SUCCESS);
  Locked=TRUE;
  CHECK(Interrupt.EvtInterruptDisable(IRQ,DEV)==STATUS_SUCCESS);
  Locked=FALSE;
  CHECK(Pnp.EvtDeviceReleaseHardware(DEV,TRANS)==STATUS_SUCCESS &&
        !BatteryEnabled && BatteryCloses==1 && !References && !BatteryPnp);

  /* The boot-start PRM interface may not exist during PrepareHardware or
     the first D0 entry. The device still starts with GPIO188 quarantined,
     retries from the passive worker and resumes delivery when PRM appears. */
  Root=PMIC_PSC_PENDING; LatchedAlarm=NextAlarm=0; Keys=5;
  BatterySupported=FALSE; BatteryAvailable=FALSE; TargetCalls=0;
  ReadResult=MaliOffline; RouteResult=MaliOffline;
  CHECK(Pnp.EvtDevicePrepareHardware(DEV,RAW,TRANS)==STATUS_SUCCESS);
  ReadResult=MaliOk;
  unsigned BeforeAcquire=AcquireCalls,BeforeFailed=DeviceFailureCalls,BeforeDeferredKeys=KeyCalls;
  CHECK(Pnp.EvtDeviceD0Entry(DEV,WdfPowerDeviceD3Final)==STATUS_SUCCESS &&
        Device.Online && !Device.RouteToken && AcquireCalls==BeforeAcquire);
  unsigned BeforeGateDelay=DelayCalls;
  GateNotReady=1;
  Locked=TRUE;
  CHECK(Interrupt.EvtInterruptEnable(IRQ,DEV)==STATUS_SUCCESS && Device.Connected &&
        Device.GateToken && MaskHeld);
  Locked=FALSE;
  CHECK(DelayCalls==BeforeGateDelay+1);
  CHECK(Pnp.EvtDeviceD0EntryPostInterruptsEnabled(DEV,WdfPowerDeviceD3Final)==STATUS_SUCCESS &&
        TimerQueued);
  RunTimer();
  CHECK(AcquireCalls==BeforeAcquire+1 && !Device.RouteToken && Device.GateToken &&
        MaskHeld && TimerQueued && DeviceFailureCalls==BeforeFailed &&
        Root==PMIC_PSC_PENDING && Keys==5 && KeyCalls==BeforeDeferredKeys);
  RouteResult=MaliOk;
  RunTimer();
  CHECK(Device.RouteToken==ROUTE && !Device.GateToken && !MaskHeld && !TimerQueued &&
        DeviceFailureCalls==BeforeFailed && Root==0 && Keys==0 && KeyCalls==BeforeDeferredKeys+1);
  CHECK(Pnp.EvtDeviceD0ExitPreInterruptsDisabled(DEV,WdfPowerDeviceD3Final)==STATUS_SUCCESS);
  Locked=TRUE; CHECK(Interrupt.EvtInterruptDisable(IRQ,DEV)==STATUS_SUCCESS); Locked=FALSE;
  MaskHeld=FALSE; /* GpioClx revokes the gate lease on disable. */
  CHECK(Pnp.EvtDeviceReleaseHardware(DEV,TRANS)==STATUS_SUCCESS && !Device.RouteToken &&
        !Device.Interrupt && !References);

  /* A handler that remains unsupported after the deferred probe is terminal. */
  TargetCalls=0; ReadResult=MaliOffline; RouteResult=MaliOffline;
  CHECK(Pnp.EvtDevicePrepareHardware(DEV,RAW,TRANS)==STATUS_SUCCESS);
  ReadResult=MaliOk;
  CHECK(Pnp.EvtDeviceD0Entry(DEV,WdfPowerDeviceD3Final)==STATUS_SUCCESS);
  Locked=TRUE; CHECK(Interrupt.EvtInterruptEnable(IRQ,DEV)==STATUS_SUCCESS && MaskHeld); Locked=FALSE;
  CHECK(Pnp.EvtDeviceD0EntryPostInterruptsEnabled(DEV,WdfPowerDeviceD3Final)==STATUS_SUCCESS);
  RouteResult=MaliUnsupported; RunTimer();
  CHECK(WakeObserved(WakeDiagRouteAcquire,MaliUnsupported));
  CHECK(DeviceFailureCalls==BeforeFailed+1 && DeviceFailureAction==WdfDeviceFailedNoRestart &&
        !Device.Online && !Device.WorkerEnabled && !TimerQueued && MaskHeld);
  CHECK(Pnp.EvtDeviceD0ExitPreInterruptsDisabled(DEV,WdfPowerDeviceD3Final)==STATUS_SUCCESS);
  Locked=TRUE; CHECK(Interrupt.EvtInterruptDisable(IRQ,DEV)==STATUS_SUCCESS); Locked=FALSE;
  MaskHeld=FALSE;
  CHECK(Pnp.EvtDeviceReleaseHardware(DEV,TRANS)==STATUS_SUCCESS && !Device.RouteToken &&
        !Device.Interrupt && !References);
  CHECK(WakeObserved(WakeDiagUnregisterBattery,STATUS_SUCCESS) &&
        WakeObserved(WakeDiagReleaseResult,STATUS_SUCCESS));
  InterlockedExchange(&Device.DiagTimerWrites,0);
  unsigned BeforeWrites=WakeWrites;
  PublishWake(&Device,TRUE);
  CHECK(WakeWrites==BeforeWrites); /* duplicate snapshot never writes */
  for (unsigned N=1;N<=WAKE_DIAG_TIMER_LIMIT+2;++N) {
    ObserveWake(&Device,WakeDiagAlarmNotify,N);
    PublishWake(&Device,TRUE);
  }
  CHECK(WakeWrites==BeforeWrites+WAKE_DIAG_TIMER_LIMIT &&
        WakeObserved(WakeDiagAlarmNotify,WAKE_DIAG_TIMER_LIMIT));
  PublishWake(&Device,FALSE); /* final lifecycle publication is not suppressed */
  CHECK(WakeWrites==BeforeWrites+WAKE_DIAG_TIMER_LIMIT+1 &&
        WakeObserved(WakeDiagAlarmNotify,WAKE_DIAG_TIMER_LIMIT+2));
  return (int)Failure;
}
