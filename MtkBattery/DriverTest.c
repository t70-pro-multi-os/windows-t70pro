// SPDX-License-Identifier: BSD-2-Clause-Patent
/* Execute the production battery sampling, diagnosis record, class callbacks
 * and D0 exit as ARM64 code with WDF, kernel, PRM and charger mocks. */
#include <ntddk.h>
#include <wdf.h>
#include <string.h>
#include "BatteryCore.h"
#include "../MtkSpm/PmicPrm.h"

static MALI_RESULT TestSnapshot(MTK_PMIC_BATTERY_SNAPSHOT *Snapshot, uint8_t *TemperatureInvalid, uint8_t *VoltageOnly, uint8_t *StoredSocPercent);
static MALI_RESULT TestVoltage(uint16_t *Millivolts);
static MALI_RESULT TestTemperature(int32_t *DeciC);
static MALI_RESULT TestCurrent(int32_t *Units);
static ULONGLONG TestQueryInterruptTime(void);
static KIRQL TestGetCurrentIrql(void);
static NTSTATUS TestOpenKey(PDEVICE_OBJECT Pdo, ULONG Type, ACCESS_MASK Access, PHANDLE Key);
static NTSTATUS TestSetValueKey(HANDLE Key, PUNICODE_STRING Name, ULONG TitleIndex,
                                ULONG Type, PVOID Data, ULONG Size);
static NTSTATUS TestQueryValueKey(HANDLE Key, PUNICODE_STRING Name, KEY_VALUE_INFORMATION_CLASS Class,
                                  PVOID Data, ULONG Size, PULONG Returned);
static VOID TestOpenRundown(PEX_RUNDOWN_REF Ref);
static VOID TestReopenRundown(PEX_RUNDOWN_REF Ref);
static VOID TestCloseRundown(PEX_RUNDOWN_REF Ref);
static BOOLEAN TestAcquireRundown(PEX_RUNDOWN_REF Ref);
static VOID TestReleaseRundown(PEX_RUNDOWN_REF Ref);
static ULONG TestDebugPrint(ULONG Component, ULONG Level, PCSTR Format, ...);
static NTSTATUS TestClose(HANDLE Key);
static VOID TestCoreSuspend(MTK_BATTERY_CORE *Core);
static NTSTATUS TestGetInterfaces(const GUID *Guid, PDEVICE_OBJECT Physical, ULONG Flags, PZZWSTR *List);
static VOID TestFreePool(PVOID Buffer);
static VOID TestInitString(PUNICODE_STRING Name, PCWSTR Text);
static LONG TestInterlockedExchange(volatile LONG *Target, LONG Value);
static LONG TestInterlockedCompareExchange(volatile LONG *Target, LONG Value, LONG Compare);
static void TestBusyTrace(MTK_PMIC_BUSY_TRACE *Trace);
#define BATTERYCLASS
#define MtkSpmPmicPrmReadBatterySnapshotSeed TestSnapshot
#define MtkSpmPmicPrmReadBatteryVoltageMv TestVoltage
#define MtkSpmPmicPrmReadBatteryTemperatureDeciC TestTemperature
#define MtkSpmPmicPrmReadBatteryCurrentStockUnits TestCurrent
static MALI_RESULT DrainResult = MaliOk;
static MALI_RESULT TestDrainKnownLock(void) { return DrainResult; }
#define MtkSpmPmicPrmDrainKnownLock TestDrainKnownLock
#define MtkSpmPmicPrmReadBusyTrace TestBusyTrace
#define MtkBatteryCoreSuspend TestCoreSuspend
#define BatteryChargerCreate TestChargerCreate
#define BatteryChargerPrepare TestChargerPrepare
#define BatteryChargerRelease TestChargerRelease
#define BatteryChargerStart TestChargerStart
#define BatteryChargerStop TestChargerStop
#define BatteryChargerPoll TestChargerPoll
#define BatteryChargerWantsFastPoll TestChargerWantsFastPoll
#define BatteryChargerDiag TestChargerDiag
#undef KeQueryInterruptTime
#define KeQueryInterruptTime TestQueryInterruptTime
#undef KeGetCurrentIrql
#define KeGetCurrentIrql TestGetCurrentIrql
#define IoOpenDeviceRegistryKey TestOpenKey
#define ZwSetValueKey TestSetValueKey
#define ZwQueryValueKey TestQueryValueKey
#define ExInitializeRundownProtection TestOpenRundown
#define ExReInitializeRundownProtection TestReopenRundown
#define ExWaitForRundownProtectionRelease TestCloseRundown
#define ExAcquireRundownProtection TestAcquireRundown
#define ExReleaseRundownProtection TestReleaseRundown
#define ZwClose TestClose
#undef IoGetDeviceInterfaces
#undef ExFreePool
#define IoGetDeviceInterfaces TestGetInterfaces
#define ExFreePool TestFreePool
#define RtlInitUnicodeString TestInitString
#define DbgPrintEx TestDebugPrint
#undef InterlockedExchange
#undef InterlockedCompareExchange
#define InterlockedExchange TestInterlockedExchange
#define InterlockedCompareExchange TestInterlockedCompareExchange
#include "Driver.c"

VOID MtkPmicClientAttach(PDRIVER_OBJECT Driver) { (void)Driver; }
VOID MtkPmicClientDetach(VOID) {}

#undef MtkBatteryCoreSuspend

__declspec(dllexport) unsigned MtkBatteryAssertionCount;
/* The last diagnostic record the driver wrote. */
__declspec(dllexport) MTK_BATTERY_DIAG MtkBatteryDiagCapture;
static unsigned Failure, TimerStops, WorkFlushes, Suspends, ClassNotifications;
static unsigned HeldState, HeldSample, HeldClass;
static unsigned SnapshotCalls, VoltageCalls, TemperatureCalls, CurrentCalls;
static unsigned AcpiCalls;
static unsigned DiagWrites, DischargedWrites, ChargeWrites, OpenKeys, ChargerPolls, ChargerStops;
static MTK_BATTERY_SAVED ChargeValue;
static ULONG ChargeBytes;            /* 0: the value does not exist */
static ULONG ChargeType = REG_BINARY;
static uint8_t StoredSoc = UINT8_MAX;
static unsigned StoredSocReads, RundownRefs;
static BOOLEAN RundownOpen;
static unsigned ChargerReasonWrites, FollowupQueued, InjectRequest;
static LONG LastChargerTemp;
static ULONGLONG DischargedValue;
static ULONGLONG TestTime = 100000000U;
static ULONG AcState;
static NTSTATUS AcStatus;
static NTSTATUS DiagWriteStatus;
static ULONG TraceValues[RTL_NUMBER_OF(mTraceNames)];
static unsigned TraceWrites;
static BOOLEAN RefuseTrace;
static MALI_RESULT SnapshotResult = MaliOk, VoltageResult = MaliOk, TemperatureResult = MaliOk;
static MALI_RESULT CurrentResult = MaliOk;
static unsigned TripPrograms, TripReads, TripReleases, TripReadBusy;
static uint32_t TripHardwareToken, TripNextToken, TripLow, TripHigh;
static BOOLEAN DropTripReply, TripFirmwarePending;
static uint8_t SnapshotTemperatureInvalid, SnapshotVoltageOnly;
static MTK_PMIC_BATTERY_SNAPSHOT Pmic;
static uint16_t VoltageMv = 3900;
static BOOLEAN ChargerChanged;
static MTK_BATTERY_CHARGER_STATE ChargerReport = MtkBatteryChargerUnknown;
static USHORT ChargerSystemMv;
static unsigned CheckColdPoll;
static WCHAR BoardPath[16];           /* empty: NTC0 has not registered */
static WDF_IO_TARGET_STATE BoardState;
static BOOLEAN BoardOpen;
static NTSTATUS BoardOpenStatus, BoardReadStatus;
static ULONG BoardBytes = sizeof(MTK_NTC_READING);
static unsigned BoardLists, BoardOpens, BoardReads;
static LONG PolledBoard;              /* what the charger cycle got, 0 none */
static MTK_BATTERY_DEVICE Device;
static WDFFUNC WdfTable[WdfFunctionTableNumEntries];
const WDFFUNC *WdfFunctions = WdfTable;
PWDF_DRIVER_GLOBALS WdfDriverGlobals;
BOOLEAN WdfClientVersionHigherThanFramework;
ULONG WdfStructureCount;
WDF_STRUCT_INFO WdfStructures;
#define TEST_DEVICE ((WDFDEVICE)(ULONG_PTR)0x1001)
#define TEST_STATE_LOCK ((WDFWAITLOCK)(ULONG_PTR)0x1002)
#define TEST_TIMER ((WDFTIMER)(ULONG_PTR)0x1003)
#define TEST_WORK ((WDFWORKITEM)(ULONG_PTR)0x1004)
#define TEST_CLASS_LOCK ((WDFWAITLOCK)(ULONG_PTR)0x1005)
#define TEST_TARGET ((WDFIOTARGET)(ULONG_PTR)0x1006)
#define TEST_SAMPLE_LOCK ((WDFWAITLOCK)(ULONG_PTR)0x1007)
#define TEST_BOARD ((WDFIOTARGET)(ULONG_PTR)0x1008)
#define TEST_PDO ((PDEVICE_OBJECT)(ULONG_PTR)0x3001)
#define TEST_KEY ((HANDLE)(ULONG_PTR)0x3002)
#define CHECK(X) do { MtkBatteryAssertionCount++; if (!(X) && !Failure) Failure = __LINE__; } while (0)
/* PRM, ACPI, charger and registry I/O run under SampleLock, never StateLock. */
#define IO_LOCKS() CHECK(HeldSample && !HeldState && !HeldClass)

static PVOID TestContext(PWDF_DRIVER_GLOBALS Globals, WDFOBJECT Object,
                         PCWDF_OBJECT_CONTEXT_TYPE_INFO Info) {
  UNREFERENCED_PARAMETER(Globals); UNREFERENCED_PARAMETER(Info);
  CHECK(Object == TEST_DEVICE); return &Device;
}
static VOID TestLockAcquire(PWDF_DRIVER_GLOBALS Globals, WDFWAITLOCK Lock, PLONGLONG Timeout) {
  UNREFERENCED_PARAMETER(Globals);
  CHECK(Timeout == NULL);
  if (Lock == TEST_STATE_LOCK) { CHECK(!HeldState && !HeldClass); HeldState = 1; }
  else if (Lock == TEST_SAMPLE_LOCK) { CHECK(!HeldSample && !HeldState && !HeldClass); HeldSample = 1; }
  else if (Lock == TEST_CLASS_LOCK) { CHECK(!HeldState && !HeldSample && !HeldClass); HeldClass = 1; }
  else CHECK(0);
}
static VOID TestLockRelease(PWDF_DRIVER_GLOBALS Globals, WDFWAITLOCK Lock) {
  UNREFERENCED_PARAMETER(Globals);
  if (Lock == TEST_STATE_LOCK) { CHECK(HeldState); HeldState = 0; }
  else if (Lock == TEST_SAMPLE_LOCK) { CHECK(HeldSample); HeldSample = 0; }
  else if (Lock == TEST_CLASS_LOCK) { CHECK(HeldClass); HeldClass = 0; }
  else CHECK(0);
}
static BOOLEAN TestTimerStop(PWDF_DRIVER_GLOBALS Globals, WDFTIMER Timer, BOOLEAN Wait) {
  UNREFERENCED_PARAMETER(Globals);
  CHECK(Timer == TEST_TIMER && Wait && !HeldState && !HeldSample && Device.Active == 0);
  /* A queued expiration and charger callback race the synchronous stop. */
  BatteryPollTimer(TEST_TIMER);
  BatteryAdvanceTimer(&Device);
  TimerStops++; return TRUE;
}
static VOID TestWorkEnqueue(PWDF_DRIVER_GLOBALS Globals, WDFWORKITEM Work) {
  UNREFERENCED_PARAMETER(Globals);
  CHECK(Work == TEST_WORK && Device.Active && Device.WorkQueued && !HeldSample);
  FollowupQueued++;
}
static VOID TestWorkFlush(PWDF_DRIVER_GLOBALS Globals, WDFWORKITEM Work) {
  UNREFERENCED_PARAMETER(Globals);
  CHECK(Work == TEST_WORK && !HeldState && !HeldSample && Device.Active == 0);
  WorkFlushes++; Device.WorkQueued = 0;
}
static WDFOBJECT TestWorkParent(PWDF_DRIVER_GLOBALS Globals, WDFWORKITEM Work) {
  UNREFERENCED_PARAMETER(Globals); CHECK(Work == TEST_WORK); return TEST_DEVICE;
}
static PDEVICE_OBJECT TestPdo(PWDF_DRIVER_GLOBALS Globals, WDFDEVICE Handle) {
  UNREFERENCED_PARAMETER(Globals); CHECK(Handle == TEST_DEVICE); return TEST_PDO;
}
static LONG TestInterlockedExchange(volatile LONG *Target, LONG Value) {
  LONG Old = *Target; *Target = Value; return Old;
}
static LONG TestInterlockedCompareExchange(volatile LONG *Target, LONG Value, LONG Compare) {
  LONG Old = *Target; if (Old == Compare) *Target = Value; return Old;
}
static WDFIOTARGET TestIoTarget(PWDF_DRIVER_GLOBALS Globals, WDFDEVICE Handle) {
  UNREFERENCED_PARAMETER(Globals); CHECK(Handle == TEST_DEVICE); return TEST_TARGET;
}
static NTSTATUS TestGetInterfaces(const GUID *Guid, PDEVICE_OBJECT Physical, ULONG Flags, PZZWSTR *List) {
  CHECK(Guid == &GUID_DEVINTERFACE_MTK_NTC && !Physical && !Flags);
  BoardLists++; *List = BoardPath; return STATUS_SUCCESS;
}
static VOID TestFreePool(PVOID Buffer) { CHECK(Buffer == BoardPath && BoardLists); BoardLists--; }
static VOID TestInitString(PUNICODE_STRING Name, PCWSTR Text) {
  USHORT Length = 0;
  while (Text[Length]) ++Length;
  Name->Buffer = (PWCH)Text;
  Name->Length = (USHORT)(Length * sizeof(WCHAR)); Name->MaximumLength = (USHORT)(Name->Length + sizeof(WCHAR));
}
static WDF_IO_TARGET_STATE TestTargetState(PWDF_DRIVER_GLOBALS Globals, WDFIOTARGET Target) {
  UNREFERENCED_PARAMETER(Globals); CHECK(Target == TEST_BOARD); return BoardState;
}
/* As in KMDF, a target that was never opened reports WdfIoTargetStarted. */
static NTSTATUS TestTargetCreate(PWDF_DRIVER_GLOBALS Globals, WDFDEVICE Parent, PWDF_OBJECT_ATTRIBUTES Attributes,
    WDFIOTARGET *Target) {
  UNREFERENCED_PARAMETER(Globals); CHECK(Parent == TEST_DEVICE && !Attributes && !Device.Board && !BoardOpen);
  *Target = TEST_BOARD; BoardState = WdfIoTargetStarted; return STATUS_SUCCESS;
}
static VOID TestObjectDelete(PWDF_DRIVER_GLOBALS Globals, WDFOBJECT Object) {
  UNREFERENCED_PARAMETER(Globals); CHECK(Object == TEST_BOARD); BoardOpen = FALSE;
}
static NTSTATUS TestTargetOpen(PWDF_DRIVER_GLOBALS Globals, WDFIOTARGET Target, PWDF_IO_TARGET_OPEN_PARAMS Params) {
  UNREFERENCED_PARAMETER(Globals);
  CHECK(Target == TEST_BOARD && !BoardOpen && !HeldState && !HeldSample && !HeldClass);
  CHECK(Params->Type == WdfIoTargetOpenByName && Params->TargetDeviceName.Buffer == BoardPath &&
        Params->TargetDeviceName.Length == 8 * sizeof(WCHAR) && Params->DesiredAccess == FILE_READ_DATA && !Params->EvtIoTargetQueryRemove &&
        !Params->EvtIoTargetRemoveCanceled && !Params->EvtIoTargetRemoveComplete);
  BoardOpens++;
  BoardOpen = (BOOLEAN)NT_SUCCESS(BoardOpenStatus);
  return BoardOpenStatus;
}
static NTSTATUS TestReadBoard(ULONG Code, PWDF_MEMORY_DESCRIPTOR Input, PWDF_MEMORY_DESCRIPTOR Output,
    PWDF_REQUEST_SEND_OPTIONS Options, PULONG_PTR Bytes) {
  CHECK(BoardOpen && BoardState == WdfIoTargetStarted && !HeldState && !HeldSample && !HeldClass);
  CHECK(Code == IOCTL_MTK_READ_NTC && Input->u.BufferType.Length == sizeof(ULONG) &&
        !*(ULONG *)Input->u.BufferType.Buffer && Output->u.BufferType.Length == sizeof(MTK_NTC_READING) &&
        Options->Timeout == WDF_REL_TIMEOUT_IN_SEC(1));
  BoardReads++;
  if (BoardReadStatus != STATUS_SUCCESS) return BoardReadStatus;
  *(MTK_NTC_READING *)Output->u.BufferType.Buffer = (MTK_NTC_READING){900, 45123, 3183};
  *Bytes = BoardBytes;
  return STATUS_SUCCESS;
}
static NTSTATUS TestEvalAcpi(PWDF_DRIVER_GLOBALS Globals, WDFIOTARGET Target,
    WDFREQUEST Request, ULONG Code, PWDF_MEMORY_DESCRIPTOR Input, PWDF_MEMORY_DESCRIPTOR Output,
    PWDF_REQUEST_SEND_OPTIONS Options, PULONG_PTR Bytes) {
  UNREFERENCED_PARAMETER(Globals);
  if (Target == TEST_BOARD) return TestReadBoard(Code, Input, Output, Options, Bytes);
  const ACPI_EVAL_INPUT_BUFFER *In = Input->u.BufferType.Buffer;
  ACPI_EVAL_OUTPUT_BUFFER *Out = Output->u.BufferType.Buffer;
  CHECK(Target == TEST_TARGET && !Request && Code == IOCTL_ACPI_EVAL_METHOD);
  CHECK(In->Signature == ACPI_EVAL_INPUT_BUFFER_SIGNATURE && !memcmp(In->MethodName, "ACST", 4));
  CHECK(Options->Timeout == WDF_REL_TIMEOUT_IN_SEC(2));
  IO_LOCKS();
  AcpiCalls++;
  if (AcStatus != STATUS_SUCCESS) return AcStatus;
  Out->Signature = ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE;
  Out->Count = 1; Out->Length = sizeof(*Out);
  Out->Argument[0].Type = ACPI_METHOD_ARGUMENT_INTEGER;
  Out->Argument[0].DataLength = sizeof(ULONG);
  Out->Argument[0].Argument = AcState;
  *Bytes = Out->Length;
  return STATUS_SUCCESS;
}
static MALI_RESULT TestSnapshot(MTK_PMIC_BATTERY_SNAPSHOT *Snapshot, uint8_t *TemperatureInvalid, uint8_t *VoltageOnly, uint8_t *StoredSocPercent) {
  CHECK((StoredSocPercent != NULL) == (Device.StoredSocDue != FALSE));
  if (StoredSocPercent) *StoredSocPercent = UINT8_MAX;
  IO_LOCKS(); SnapshotCalls++;
  if (TemperatureInvalid) *TemperatureInvalid = 0;
  if (VoltageOnly) *VoltageOnly = SnapshotVoltageOnly;
  if (!Snapshot) return MaliInvalid;
  if (SnapshotResult == MaliInvalid && TemperatureInvalid) {
    *TemperatureInvalid = SnapshotTemperatureInvalid;
  }
  if (SnapshotResult != MaliOk) return SnapshotResult;
  if (StoredSocPercent && !SnapshotVoltageOnly) { *StoredSocPercent = StoredSoc; StoredSocReads++; }
  *Snapshot = Pmic; return MaliOk;
}
static MALI_RESULT TestVoltage(uint16_t *Millivolts) {
  IO_LOCKS(); VoltageCalls++;
  if (VoltageResult == MaliOk) *Millivolts = VoltageMv;
  return VoltageResult;
}
static MALI_RESULT TestTemperature(int32_t *DeciC) {
  IO_LOCKS(); TemperatureCalls++;
  if (TemperatureResult == MaliOk) *DeciC = 300;
  return TemperatureResult;
}
static MALI_RESULT TestCurrent(int32_t *Units) {
  IO_LOCKS(); CurrentCalls++;
  if (CurrentResult == MaliOk) *Units = -5000;
  return CurrentResult;
}
static MTK_PMIC_BUSY_TRACE TestTrace;
static MTK_BATTERY_BUSY_RECORD BusyCapture;
static unsigned BusyWrites;
static NTSTATUS BusyWriteStatus;
static void TestBusyTrace(MTK_PMIC_BUSY_TRACE *Trace) { IO_LOCKS(); *Trace = TestTrace; }
static ULONGLONG TestQueryInterruptTime(void) { return TestTime; }
static KIRQL TestGetCurrentIrql(void) { return PASSIVE_LEVEL; }
static BOOLEAN TestNameIs(PUNICODE_STRING Name, PCWSTR Text) {
  USHORT Index = 0;
  for (; Text[Index] != 0; ++Index) {
    if (Index * sizeof(WCHAR) >= Name->Length || Name->Buffer[Index] != Text[Index]) return FALSE;
  }
  return (BOOLEAN)(Index * sizeof(WCHAR) == Name->Length);
}
static NTSTATUS TestOpenKey(PDEVICE_OBJECT Pdo, ULONG Type, ACCESS_MASK Access, PHANDLE Key) {
  IO_LOCKS();
  CHECK(Pdo == TEST_PDO && Type == PLUGPLAY_REGKEY_DEVICE &&
        (Access == KEY_SET_VALUE || Access == KEY_QUERY_VALUE));
  OpenKeys++; *Key = TEST_KEY; return STATUS_SUCCESS;
}
static NTSTATUS TestSetValueKey(HANDLE Key, PUNICODE_STRING Name, ULONG TitleIndex,
                                ULONG Type, PVOID Data, ULONG Size) {
  IO_LOCKS(); CHECK(Key == TEST_KEY && TitleIndex == 0);
  if (TestNameIs(Name, L"MtkBatteryDiag")) {
    CHECK(Type == REG_BINARY && Size == sizeof(MtkBatteryDiagCapture));
    if (DiagWriteStatus != STATUS_SUCCESS) return DiagWriteStatus;
    memcpy(&MtkBatteryDiagCapture, Data, sizeof(MtkBatteryDiagCapture));
    CHECK(MtkBatteryDiagCapture.Magic == MTK_BATTERY_DIAG_MAGIC &&
          MtkBatteryDiagCapture.Size == sizeof(MtkBatteryDiagCapture));
    DiagWrites++;
    if (MtkBatteryDiagCapture.Reason == MtkBatteryDiagCharger) ChargerReasonWrites++;
  } else if (TestNameIs(Name, L"MtkBatteryPmicBusy")) {
    CHECK(Type == REG_BINARY && Size == sizeof(BusyCapture));
    if (BusyWriteStatus != STATUS_SUCCESS) return BusyWriteStatus;
    memcpy(&BusyCapture, Data, sizeof(BusyCapture)); BusyWrites++;
  } else if (TestNameIs(Name, L"MtkBatteryDischarged")) {
    CHECK(Type == REG_QWORD && Size == sizeof(ULONGLONG));
    memcpy(&DischargedValue, Data, sizeof(DischargedValue)); DischargedWrites++;
  } else if (TestNameIs(Name, L"MtkBatteryCharge")) {
    CHECK(Type == REG_BINARY && Size == sizeof(ChargeValue) && Size == 20);
    memcpy(&ChargeValue, Data, sizeof(ChargeValue)); ChargeBytes = Size; ChargeWrites++;
  } else {
    ULONG Index;
    for (Index = 0; Index < RTL_NUMBER_OF(mTraceNames); ++Index) {
      if (Name == &mTraceNames[Index]) {
        CHECK(Type == REG_DWORD && Size == sizeof(ULONG));
        if (RefuseTrace) return STATUS_UNSUCCESSFUL;
        TraceWrites++;
        memcpy(&TraceValues[Index], Data, sizeof(ULONG));
        break;
      }
    }
    CHECK(Index < RTL_NUMBER_OF(mTraceNames));
  }
  return STATUS_SUCCESS;
}
static NTSTATUS TestQueryValueKey(HANDLE Key, PUNICODE_STRING Name, KEY_VALUE_INFORMATION_CLASS Class,
                                  PVOID Data, ULONG Size, PULONG Returned) {
  KEY_VALUE_PARTIAL_INFORMATION *Info = Data;
  BOOLEAN Charge = TestNameIs(Name, L"MtkBatteryCharge");
  ULONG Bytes = Charge ? ChargeBytes : sizeof(DischargedValue);
  IO_LOCKS(); CHECK(Key == TEST_KEY && Class == KeyValuePartialInformation);
  CHECK(Charge || TestNameIs(Name, L"MtkBatteryDischarged"));
  if (!Bytes) return STATUS_OBJECT_NAME_NOT_FOUND;
  *Returned = FIELD_OFFSET(KEY_VALUE_PARTIAL_INFORMATION, Data) + Bytes;
  if (*Returned > Size) return STATUS_BUFFER_OVERFLOW;
  Info->TitleIndex = 0; Info->Type = Charge ? ChargeType : REG_QWORD; Info->DataLength = Bytes;
  memcpy(Info->Data, Charge ? (PVOID)&ChargeValue : (PVOID)&DischargedValue, Bytes);
  return STATUS_SUCCESS;
}
static VOID TestOpenRundown(PEX_RUNDOWN_REF Ref) {
  CHECK(Ref == &Device.TripRundown); RundownOpen = TRUE; RundownRefs = 0;
}
static VOID TestReopenRundown(PEX_RUNDOWN_REF Ref) {
  CHECK(Ref == &Device.TripRundown && !RundownOpen && !RundownRefs); RundownOpen = TRUE;
}
static VOID TestCloseRundown(PEX_RUNDOWN_REF Ref) {
  CHECK(Ref == &Device.TripRundown && RundownOpen && !RundownRefs && !HeldState && !HeldSample);
  RundownOpen = FALSE;
}
static BOOLEAN TestAcquireRundown(PEX_RUNDOWN_REF Ref) {
  CHECK(Ref == &Device.TripRundown && !HeldState && !HeldSample);
  if (RundownOpen) RundownRefs++;
  return RundownOpen;
}
static VOID TestReleaseRundown(PEX_RUNDOWN_REF Ref) {
  CHECK(Ref == &Device.TripRundown && RundownRefs == 1 && !HeldState && !HeldSample); RundownRefs--;
}
static BOOLEAN TestHasPrefix(PCSTR Text, PCSTR Prefix) {
  if (Text == NULL) return FALSE;
  while (*Prefix) { if (*Text++ == *Prefix++) continue; return FALSE; }
  return TRUE;
}
static ULONG DebugMessages, LifecycleTraces;
/* Normal power changes are already in the device snapshot. */
static ULONG TestDebugPrint(ULONG Component, ULONG Level, PCSTR Format, ...) {
  CHECK(Component == DPFLTR_IHVDRIVER_ID && Format != NULL);
  if (TestHasPrefix(Format, "[T70/%s] ")) {
    CHECK(Level == DPFLTR_ERROR_LEVEL || Level == DPFLTR_WARNING_LEVEL);
    LifecycleTraces++;
  } else {
    CHECK(Level == DPFLTR_ERROR_LEVEL &&
          TestHasPrefix(Format, "MtkBattery: "));
    DebugMessages++;
  }
  return 0;
}
static NTSTATUS TestClose(HANDLE Key) { CHECK(Key == TEST_KEY); OpenKeys--; return STATUS_SUCCESS; }

NTSTATUS BatteryClassInitializeDevice(PBATTERY_MINIPORT_INFO Info, PVOID *Handle) {
  UNREFERENCED_PARAMETER(Info); UNREFERENCED_PARAMETER(Handle); return STATUS_NOT_SUPPORTED;
}
NTSTATUS BatteryClassUnload(PVOID Handle) { UNREFERENCED_PARAMETER(Handle); return STATUS_SUCCESS; }
NTSTATUS BatteryClassIoctl(PVOID Handle, PIRP Irp) {
  UNREFERENCED_PARAMETER(Handle); UNREFERENCED_PARAMETER(Irp); return STATUS_NOT_SUPPORTED;
}
NTSTATUS BatteryClassSystemControl(PVOID Handle, PVOID WmiContext, PDEVICE_OBJECT DeviceObject,
                                   PIRP Irp, PVOID Disposition) {
  UNREFERENCED_PARAMETER(Handle); UNREFERENCED_PARAMETER(WmiContext);
  UNREFERENCED_PARAMETER(DeviceObject); UNREFERENCED_PARAMETER(Irp);
  UNREFERENCED_PARAMETER(Disposition); return STATUS_NOT_SUPPORTED;
}
NTSTATUS BatteryClassQueryWmiDataBlock(PVOID Handle, PDEVICE_OBJECT DeviceObject, PIRP Irp,
    ULONG GuidIndex, PULONG Lengths, ULONG BufferSize, PUCHAR Buffer) {
  UNREFERENCED_PARAMETER(Handle); UNREFERENCED_PARAMETER(DeviceObject); UNREFERENCED_PARAMETER(Irp);
  UNREFERENCED_PARAMETER(GuidIndex); UNREFERENCED_PARAMETER(Lengths);
  UNREFERENCED_PARAMETER(BufferSize); UNREFERENCED_PARAMETER(Buffer); return STATUS_NOT_SUPPORTED;
}
NTSTATUS BatteryClassStatusNotify(PVOID Handle) {
  UNREFERENCED_PARAMETER(Handle); CHECK(!HeldClass && !HeldState && !HeldSample);
  ClassNotifications++; return STATUS_SUCCESS;
}
static VOID TestCoreSuspend(MTK_BATTERY_CORE *Core) {
  CHECK(HeldState); Suspends++; MtkBatteryCoreSuspend(Core);
}

/* Charger owner (Charger.c) is not part of this image. */
NTSTATUS TestChargerCreate(WDFDEVICE D, MTK_BATTERY_CHARGER *C, VOID (*R)(PVOID), PVOID X) {
  UNREFERENCED_PARAMETER(D); UNREFERENCED_PARAMETER(C); UNREFERENCED_PARAMETER(R);
  UNREFERENCED_PARAMETER(X); return STATUS_SUCCESS;
}
NTSTATUS TestChargerPrepare(MTK_BATTERY_CHARGER *C, WDFCMRESLIST L) {
  UNREFERENCED_PARAMETER(C); UNREFERENCED_PARAMETER(L); return STATUS_SUCCESS;
}
VOID TestChargerRelease(MTK_BATTERY_CHARGER *C) { UNREFERENCED_PARAMETER(C); }
VOID TestChargerStart(MTK_BATTERY_CHARGER *C) { UNREFERENCED_PARAMETER(C); }
static NTSTATUS StopResult = STATUS_SUCCESS;
NTSTATUS TestChargerStop(MTK_BATTERY_CHARGER *C) {
  CHECK(C == &Device.Charger && !HeldState && !HeldSample && Device.Active == 0); ChargerStops++;
  return StopResult;
}
BOOLEAN TestChargerPoll(MTK_BATTERY_CHARGER *C, const MTK_BATTERY_STATE *Battery,
                        MTK_BATTERY_CHARGER_STATE *State, USHORT *SystemMv) {
  IO_LOCKS(); CHECK(C == &Device.Charger);
  if (CheckColdPoll) {
    CHECK(Battery == NULL);
    CheckColdPoll = 0;
  } else {
    CHECK((Device.TemperatureTime100ns != 0 &&
           TestTime - Device.TemperatureTime100ns <= MTK_BATTERY_TEMPERATURE_MAX_AGE_100NS) == (Battery != NULL));
    CHECK(Battery == NULL || (Battery->Flags & MTK_BATTERY_STATE_TEMPERATURE_VALID));
  }
  LastChargerTemp = Battery ? Battery->TemperatureDeciC : -999;
  PolledBoard = C->BoardValid ? C->BoardMilliC : 0;
  if (InjectRequest) {
    InjectRequest = 0;
    BatteryChargerRequestPoll(&Device);
    BatteryChargerRequestPoll(&Device);
  }
  ChargerPolls++; *State = ChargerReport; *SystemMv = ChargerSystemMv; return ChargerChanged;
}
BOOLEAN TestChargerWantsFastPoll(MTK_BATTERY_CHARGER *C) {
  if (!C->Fast) return FALSE;
  --C->Fast;
  return TRUE;
}
VOID TestChargerDiag(MTK_BATTERY_CHARGER *C, MTK_BATTERY_DIAG *R) {
  IO_LOCKS(); CHECK(C == &Device.Charger); R->ChargerState = 0xC0DE;
}

/* As ../MtkSpm/RtcEventsPrm.c: a token that restarted firmware does not hold
 * programs a new lease, and its release succeeds. */
MALI_RESULT MtkSpmBatteryTripProgram(uint32_t *Token, uint32_t Low, uint32_t High) {
  IO_LOCKS();
  CHECK(Token && (Low || High) && Low <= MTK_BATTERY_TRIP_MAX_MAH_TENTH &&
        High <= MTK_BATTERY_TRIP_MAX_MAH_TENTH && (!TripHardwareToken || *Token == TripHardwareToken));
  TripPrograms++;
  if (!TripHardwareToken) TripHardwareToken = TripNextToken++;
  TripLow = Low;
  TripHigh = High;
  if (DropTripReply) {
    DropTripReply = FALSE;
    return MaliTimeout;
  }
  *Token = TripHardwareToken;
  return MaliOk;
}

MALI_RESULT MtkSpmBatteryTripRead(MTK_PMIC_BATTERY_TRIP *Trip) {
  IO_LOCKS();
  TripReads++;
  if (TripReadBusy) {
    --TripReadBusy;
    return MaliBusy;
  }
  *Trip = (MTK_PMIC_BATTERY_TRIP){.Event = {.Token = TripHardwareToken}};
  return MaliOk;
}

MALI_RESULT MtkSpmBatteryTripService(MTK_PMIC_BATTERY_TRIP *Trip) {
  IO_LOCKS();
  CHECK(TripFirmwarePending && TripHardwareToken);
  *Trip = (MTK_PMIC_BATTERY_TRIP){.Event = {
    .Token = TripHardwareToken, .Generation = 90, .Causes = MTK_BATTERY_TRIP_LOW
  }};
  return MaliOk;
}

MALI_RESULT MtkSpmBatteryTripAcknowledge(uint32_t Token, uint32_t Generation) {
  IO_LOCKS();
  CHECK(TripFirmwarePending && Token == TripHardwareToken && Generation == 90);
  TripFirmwarePending = FALSE;
  return MaliOk;
}

MALI_RESULT MtkSpmBatteryTripRelease(uint32_t Token) {
  IO_LOCKS();
  CHECK(Token && (!TripHardwareToken || Token == TripHardwareToken));
  if (!TripHardwareToken) return MaliOk;
  if (TripFirmwarePending) return MaliBusy;
  TripReleases++;
  TripHardwareToken = TripLow = TripHigh = 0;
  return MaliOk;
}

static unsigned PollHeld, TimerStarts;
static LONGLONG LastDelay;
static VOID TestSpinAcquire(PWDF_DRIVER_GLOBALS Globals, WDFSPINLOCK Lock) {
  UNREFERENCED_PARAMETER(Globals);
  CHECK(Lock == Device.PollLock && !PollHeld);
  PollHeld = 1;
}
static VOID TestSpinRelease(PWDF_DRIVER_GLOBALS Globals, WDFSPINLOCK Lock) {
  UNREFERENCED_PARAMETER(Globals);
  CHECK(Lock == Device.PollLock && PollHeld);
  PollHeld = 0;
}
static BOOLEAN TestTimerStart(PWDF_DRIVER_GLOBALS Globals, WDFTIMER Timer, LONGLONG Due) {
  UNREFERENCED_PARAMETER(Globals);
  CHECK(Timer == TEST_TIMER && Due < 0 && PollHeld && Device.Active);
  LastDelay = Due;
  TimerStarts++;
  return TRUE;
}

static WDFOBJECT TestTimerParent(PWDF_DRIVER_GLOBALS Globals, WDFTIMER Timer) {
  UNREFERENCED_PARAMETER(Globals); CHECK(Timer == TEST_TIMER); return TEST_DEVICE;
}

static VOID ResetDevice(void) {
  RtlZeroMemory(&TestTrace, sizeof(TestTrace)); BusyWriteStatus = STATUS_SUCCESS;
  mBusyBaselineDone = TRUE; mBusyWrites = mBusyTotal = mBusyBattery = mBusyLockRefused = mBusyUnlockRefused = 0; mBusyTime100ns = 0;
  RtlZeroMemory(&Device, sizeof(Device)); MtkBatteryCoreInitialize(&Device.Core);
  Device.Device = TEST_DEVICE; Device.StateLock = TEST_STATE_LOCK;
  Device.SampleLock = TEST_SAMPLE_LOCK; Device.ClassLock = TEST_CLASS_LOCK;
  Device.PollTimer = TEST_TIMER; Device.SampleWorkItem = TEST_WORK;
  Device.ClassHandle = (PVOID)(ULONG_PTR)0x2001; Device.Active = 1;
  Device.ChargerState = MtkBatteryChargerUnknown;
  RundownOpen = TRUE; RundownRefs = 0;
}

/* The battery half of a work item pass. TRUE: the sample was committed. */
static BOOLEAN Poll(MTK_BATTERY_STATE *After) {
  BatteryReadAndUpdate(&Device);
  CHECK(!HeldState && !HeldSample && !HeldClass && OpenKeys == 0);
  CHECK((Device.SampleGood != 0) == (Device.ConsecutiveFailures == 0));
  *After = Device.State;
  return (BOOLEAN)(Device.SampleGood != 0);
}

/* The PMIC busy trace is saved with no good sample: once when the driver
 * first samples, at once on the first Busy, then rate limited. */
static void TestBusyTraceRecord(void) {
  MTK_BATTERY_STATE After;
  ULONGLONG Start;

  ResetDevice();
  SnapshotResult = MaliBusy;
  BusyWrites = 0;
  mBusyBaselineDone = FALSE;
  Start = TestTime;
  (void)Poll(&After);
  CHECK(BusyWrites == 1 && BusyCapture.Writes == 1 &&
        BusyCapture.Trace.Total == 0 &&
        BusyCapture.MsSinceBoot == (uint32_t)(Start / 10000U) &&
        !Device.StateValid && OpenKeys == 0);
  /* Unchanged counters write nothing. */
  TestTime += 100000000U;
  (void)Poll(&After);
  CHECK(BusyWrites == 1);
  /* The first Busy is saved at once. */
  TestTrace.Total = 1; TestTrace.BatteryBusy = 1; TestTrace.BatteryCalls = 3;
  TestTime += 10000U;
  (void)Poll(&After);
  CHECK(BusyWrites == 2 && BusyCapture.Writes == 2 &&
        BusyCapture.Trace.BatteryBusy == 1 &&
        BusyCapture.Trace.BatteryCalls == 3);
  /* More Busy waits for the interval, then gets one record. */
  TestTrace.Total = 2; TestTrace.BatteryBusy = 2;
  TestTime += 10000U;
  (void)Poll(&After);
  CHECK(BusyWrites == 2);
  TestTime += 100000000U;
  (void)Poll(&After);
  CHECK(BusyWrites == 3 && BusyCapture.Trace.Total == 2);
  /* A failed write is tried again on the next sample. */
  TestTrace.Total = 3;
  TestTime += 100000000U;
  BusyWriteStatus = STATUS_UNSUCCESSFUL;
  (void)Poll(&After);
  CHECK(BusyWrites == 3);
  BusyWriteStatus = STATUS_SUCCESS;
  (void)Poll(&After);
  CHECK(BusyWrites == 4 && BusyCapture.Writes == 4 &&
        BusyCapture.Trace.Total == 3 && OpenKeys == 0);
  SnapshotResult = MaliOk;
  ResetDevice();
}

static void TestTripWake(void) {
  ResetDevice();
  StopResult = STATUS_SUCCESS;
  TripPrograms = TripReads = TripReleases = TripHardwareToken = TripLow = TripHigh = 0;
  TripNextToken = 17;
  AcState = 0;
  AcStatus = STATUS_SUCCESS;
  SnapshotResult = MaliOk;
  Pmic.BatteryVoltageMv = 3900;
  Pmic.BatteryCurrentStockUnits = -10000;
  Pmic.BatteryTemperatureDeciC = 250;
  TestTime += 100000000U;
  CHECK(BatterySetTripReady(&Device, TRUE) == STATUS_SUCCESS && Device.BatteryDue);
  BatterySampleWorkItem(TEST_WORK);
  CHECK(Device.TripToken == 17 && TripPrograms == 1 && TripLow && !TripHigh);

  BATTERY_NOTIFY Request = {
    .PowerState = Device.State.PowerState,
    .LowCapacity = (ULONG)Device.State.RemainingCapacityMwh - 1000U,
    .HighCapacity = (ULONG)Device.State.RemainingCapacityMwh + 1000U,
  };
  CHECK(BatterySetStatusNotify(&Device, Device.BatteryTag, &Request) == STATUS_SUCCESS);
  BatterySampleWorkItem(TEST_WORK);
  CHECK(Device.NotifyArmed && TripPrograms == 2 && TripLow && TripHigh);

  unsigned Notified = ClassNotifications;
  CHECK(BatteryTripNotify(&Device, 4U) == STATUS_INVALID_PARAMETER);
  CHECK(BatteryTripNotify(&Device, MTK_BATTERY_TRIP_LOW) == STATUS_SUCCESS);
  CHECK(ClassNotifications == Notified && Device.BatteryDue);
  BatterySampleWorkItem(TEST_WORK);
  CHECK(ClassNotifications == Notified && Device.NotifyArmed);
  CHECK(BatteryD0Exit(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS && !Device.Active && Device.TripToken);
  unsigned Before = TripPrograms;
  CHECK(BatteryTripNotify(&Device, MTK_BATTERY_TRIP_LOW) == STATUS_SUCCESS && TripPrograms == Before);
  CHECK(TraceValues[13] == WdfPowerDeviceD3);
  CHECK(BatteryD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS && Device.BatteryDue);
  CHECK(TraceValues[12] == WdfPowerDeviceD3 && (TraceValues[8] & MTK_BATTERY_TRACE_D0_ENTRY));
  TestTime += 100000000U;
  Device.Core.ShownHalves = 2; /* Authoritative new sample crosses the class range. */
  BatterySampleWorkItem(TEST_WORK);
  CHECK(ClassNotifications == Notified + 1 && !Device.NotifyArmed && !TripHigh && TripPrograms > Before);
  CHECK(BatterySetTripReady(&Device, FALSE) == STATUS_SUCCESS && TripReleases == 1 &&
        !Device.TripToken && !TripHardwareToken);
  CHECK(BatteryTripNotify(&Device, MTK_BATTERY_TRIP_LOW) == STATUS_DEVICE_NOT_READY);

  /* Hibernation restarts the firmware, and the lease is gone. */
  for (unsigned Resume = 0; Resume <= 1; ++Resume) {
    ResetDevice();
    CHECK(BatterySetTripReady(&Device, TRUE) == STATUS_SUCCESS);
    BatterySampleWorkItem(TEST_WORK);
    CHECK(BatteryD0Exit(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
    uint32_t Old = Device.TripToken;
    CHECK(Old && Old == TripHardwareToken);
    TripHardwareToken = TripLow = TripHigh = 0;
    if (Resume) {
      TestTime += 100000000U;
      CHECK(BatteryD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
      BatterySampleWorkItem(TEST_WORK);
      CHECK(TripHardwareToken && Device.TripToken == TripHardwareToken && Device.TripToken != Old && TripLow &&
            Device.TripProgramResult == MaliOk);
    }
    CHECK(BatterySetTripReady(&Device, FALSE) == STATUS_SUCCESS && !Device.TripToken &&
          !Device.TripMayExist && !TripHardwareToken);
  }

  ResetDevice();
  TripReads = TripReleases = 0;
  DropTripReply = TRUE;
  CHECK(BatterySetTripReady(&Device, TRUE) == STATUS_SUCCESS);
  BatterySampleWorkItem(TEST_WORK);
  CHECK(!Device.TripToken && Device.TripMayExist && TripHardwareToken && TraceValues[14] == MaliTimeout);
  /* The PRM client already waits for a busy handler; the refusal is reported. */
  TripReadBusy = 1;
  CHECK(BatterySetTripReady(&Device, FALSE) == STATUS_DEVICE_BUSY &&
        Device.TripMayExist && Device.TripReleaseResult == MaliBusy);
  CHECK(BatterySetTripReady(&Device, FALSE) == STATUS_SUCCESS);
  CHECK(!Device.TripMayExist && !TripHardwareToken && TripReads == 2 && TripReleases == 1);

  CHECK(BatterySetTripReady(&Device, TRUE) == STATUS_SUCCESS);
  BatterySampleWorkItem(TEST_WORK);
  CHECK(Device.TripToken && TripHardwareToken && Device.TripProgramResult == MaliOk);
  /* A crossing concurrent with final power-down must not leave a PMIC
   * interrupt owned by an operating system that is shutting down. */
  TripFirmwarePending = TRUE;
  unsigned BeforeRelease = TripReleases;
  CHECK(BatteryD0Exit(TEST_DEVICE, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
  CHECK(TraceValues[13] == WdfPowerDeviceD3Final &&
        (TraceValues[8] & MTK_BATTERY_TRACE_TRIP_RELEASE));
  CHECK(!TripFirmwarePending && !Device.TripToken && !TripHardwareToken &&
        TripReleases == BeforeRelease + 1);
}

/* The charge goes on over a restart, unless a stock kernel saved another
 * gauge SOC since. */
static void TestSavedCharge(void) {
  MTK_BATTERY_STATE After;
  MTK_BATTERY_SAVED Kept;
  int32_t Held;

  /* The first start: nothing saved, the voltage decides. A partial sample
   * does not read the register, the first complete one reads it once. */
  ResetDevice();
  ChargeBytes = 0; ChargeWrites = StoredSocReads = 0; DischargedValue = 4321;
  BatteryLoadGauge(&Device);
  CHECK(!Device.Core.Initialized && Device.Core.DischargedMahTenth == 4321 &&
        Device.SavedDischarged == 4321 && !HeldSample && OpenKeys == 0);
  AcState = 0; AcStatus = STATUS_SUCCESS; SnapshotResult = MaliOk; StoredSoc = 40;
  Pmic.BatteryVoltageMv = 3850; Pmic.BatteryCurrentStockUnits = -900; Pmic.BatteryTemperatureDeciC = 250;
  CHECK(BatteryD0Entry(TEST_DEVICE, WdfPowerDeviceD3Final) == STATUS_SUCCESS && Device.StoredSocDue);
  SnapshotVoltageOnly = 1;
  CHECK(Poll(&After) && Device.StoredSocDue && StoredSocReads == 0);
  SnapshotVoltageOnly = 0;
  TestTime += 100000000U;
  CHECK(Poll(&After) && !Device.StoredSocDue && StoredSocReads == 1);
  CHECK((After.Flags & (MTK_BATTERY_STATE_ANCHORED | MTK_BATTERY_STATE_SOC_SEED)) ==
        MTK_BATTERY_STATE_ANCHORED && Device.Core.StoredSocPercent == 40);
  CHECK(ChargeWrites == 2 && ChargeValue.RemainingMahTenth == After.RemainingMahTenth &&
        ChargeValue.ShownHalves == After.ShownHalves && ChargeValue.StoredSocPercent == 40 &&
        ChargeValue.AnchorLoad == 900);
  /* A small move waits for D0 exit, 100 mAh or a step of the percentage do not. */
  TestTime += 100000000U;
  CHECK(Poll(&After) && StoredSocReads == 1 && ChargeWrites == 2 &&
        ChargeValue.RemainingMahTenth != After.RemainingMahTenth);
  Device.Core.RemainingMahTenth -= 1000;
  CHECK(Poll(&After) && ChargeWrites == 3 && ChargeValue.RemainingMahTenth == After.RemainingMahTenth);
  Device.Core.ShownHalves--;
  CHECK(Poll(&After) && ChargeWrites == 4 && ChargeValue.ShownHalves == After.ShownHalves);
  for (unsigned Step = 0; Step < 3; ++Step) {
    TestTime += 100000000U;
    CHECK(Poll(&After));
  }
  CHECK(BatteryD0Exit(TEST_DEVICE, WdfPowerDeviceD3Final) == STATUS_SUCCESS &&
        ChargeValue.RemainingMahTenth == After.RemainingMahTenth);
  Kept = ChargeValue;
  Held = Kept.RemainingMahTenth;

  /* A restart under load with the same register: the same charge. */
  ResetDevice();
  BatteryLoadGauge(&Device);
  Pmic.BatteryVoltageMv = 3700; Pmic.BatteryCurrentStockUnits = -9000;
  CHECK(BatteryD0Entry(TEST_DEVICE, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
  ChargeWrites = 0;
  CHECK(Poll(&After) && After.RemainingMahTenth == Held && After.ShownHalves == Kept.ShownHalves &&
        !(After.Flags & (MTK_BATTERY_STATE_ANCHORED | MTK_BATTERY_STATE_SOC_SEED)) && ChargeWrites == 0);

  /* Another register: a stock kernel used 5 % since. */
  ResetDevice();
  BatteryLoadGauge(&Device);
  Device.StoredSocDue = TRUE;
  StoredSoc = 35;
  CHECK(Poll(&After) && (After.Flags & MTK_BATTERY_STATE_SOC_SEED) &&
        After.RemainingMahTenth == Held - 5 * MtkBatteryCoreFullMahTenth() / 100 &&
        ChargeWrites == 1 && ChargeValue.StoredSocPercent == 35);
  Kept = ChargeValue;

  /* An unreadable register is none, asked for once, so that a later start
   * does not take the old value for a new one. */
  ResetDevice();
  BatteryLoadGauge(&Device);
  Device.StoredSocDue = TRUE;
  StoredSoc = UINT8_MAX;
  CHECK(Poll(&After) && !Device.StoredSocDue && ChargeValue.StoredSocPercent == 0 &&
        After.RemainingMahTenth == Kept.RemainingMahTenth && After.ShownHalves == Kept.ShownHalves);

  /* Not our record. */
  ChargeType = REG_DWORD;
  ResetDevice(); BatteryLoadGauge(&Device);
  CHECK(!Device.Core.Initialized);
  ChargeType = REG_BINARY; ChargeBytes = 8;
  ResetDevice(); BatteryLoadGauge(&Device);
  CHECK(!Device.Core.Initialized);
  ChargeBytes = 0;
  ResetDevice();
}

/* Every 10 s, and at the next 2 s tick until a sample succeeds. */
static void TestPollPeriod(void) {
  ResetDevice();
  Device.SampleGood = 1;
  Device.SampleDue = TestTime + BATTERY_PERIOD;
  TimerStarts = 0;
  BatteryAdvanceTimer(&Device);
  CHECK(TimerStarts == 1 && LastDelay == WDF_REL_TIMEOUT_IN_SEC(10));
  TestTime += BATTERY_PERIOD;
  BatteryPollTimer(TEST_TIMER);
  CHECK(Device.BatteryDue && TimerStarts == 2 && LastDelay == WDF_REL_TIMEOUT_IN_SEC(10));
  Device.WorkQueued = Device.BatteryDue = 0;
  TestTime += BATTERY_TICK / 2;
  Device.Charger.Fast = 1;
  BatteryAdvanceTimer(&Device);
  BatteryAdvanceTimer(&Device);
  CHECK(TimerStarts == 3 && LastDelay == WDF_REL_TIMEOUT_IN_SEC(1));
  TestTime += BATTERY_TICK / 2;
  BatteryPollTimer(TEST_TIMER);
  CHECK(Device.WorkQueued && !Device.BatteryDue && LastDelay == WDF_REL_TIMEOUT_IN_SEC(8));
  Device.WorkQueued = 0;
  Device.SampleGood = 0;
  BatteryAdvanceTimer(&Device);
  CHECK(LastDelay == WDF_REL_TIMEOUT_IN_SEC(2));
  TestTime += BATTERY_TICK;
  BatteryPollTimer(TEST_TIMER);
  CHECK(Device.BatteryDue && LastDelay == WDF_REL_TIMEOUT_IN_SEC(2));
  Device.SampleGood = 1;
  Device.WorkQueued = Device.BatteryDue = 0;
  TestTime += BATTERY_TICK;
  BatteryPollTimer(TEST_TIMER);
  CHECK(!Device.WorkQueued && LastDelay == WDF_REL_TIMEOUT_IN_SEC(8));
  Device.Active = 0;
  TimerStarts = 0;
  BatteryAdvanceTimer(&Device);
  BatteryPollTimer(TEST_TIMER);
  CHECK(!TimerStarts && !Device.WorkQueued && !PollHeld);
}

/* The wake owner's interface reference outlives the locks. */
static void TestRelease(void) {
  MTK_BATTERY_STATE After;
  ULONG Tag;
  ResetDevice();
  CHECK(Poll(&After) && BatteryQueryTag(&Device, &Tag) == STATUS_SUCCESS);
  CHECK(BatterySetTripReady(&Device, TRUE) == STATUS_SUCCESS);
  Device.Active = 0;
  CHECK(BatteryReleaseHardware(TEST_DEVICE, NULL) == STATUS_SUCCESS);
  CHECK(!RundownOpen && !Device.TripReady && !Device.ClassHandle &&
        BatteryQueryTag(&Device, &Tag) == STATUS_NO_SUCH_DEVICE && Tag == BATTERY_TAG_INVALID);
  Device.SampleLock = Device.StateLock = NULL;
  CHECK(BatterySetTripReady(&Device, TRUE) == STATUS_DEVICE_NOT_READY);
  CHECK(BatterySetTripReady(&Device, FALSE) == STATUS_SUCCESS);
  CHECK(BatteryTripNotify(&Device, MTK_BATTERY_TRIP_LOW) == STATUS_DEVICE_NOT_READY);
  CHECK(!RundownRefs);
}

/* NTC0 is opened once it has registered, read before each charger cycle and
 * opened again after it was removed. */
static VOID TestBoard(void) {
  static const WCHAR Path[] = L"\\??\\NTC0";

  ResetDevice();
#define PASS() (Device.WorkQueued = 1, BatterySampleWorkItem(TEST_WORK), PolledBoard)
  CHECK(!PASS() && !BoardOpens && !BoardLists);
  memcpy(BoardPath, Path, sizeof(Path));
  BoardOpenStatus = STATUS_NO_SUCH_DEVICE;
  CHECK(!PASS() && BoardOpens == 1 && !BoardReads && !BoardLists);
  BoardOpenStatus = STATUS_SUCCESS;
  CHECK(PASS() == 45123 && PASS() == 45123 && BoardOpens == 2 && BoardReads == 2);
  BoardReadStatus = STATUS_IO_TIMEOUT;
  CHECK(!PASS() && BoardReads == 3);
  BoardReadStatus = STATUS_SUCCESS; BoardBytes = 4;
  CHECK(!PASS() && BoardReads == 4);
  BoardBytes = sizeof(MTK_NTC_READING);
  BoardState = WdfIoTargetClosedForQueryRemove;
  CHECK(!PASS() && BoardOpens == 2 && BoardReads == 4);
  BoardState = WdfIoTargetClosed;
  CHECK(PASS() == 45123 && BoardOpens == 3 && !BoardLists);
#undef PASS
  BoardOpen = FALSE; BoardPath[0] = 0;
}

int TestMain(void) {
  MTK_BATTERY_STATE Committed, After;
  MTK_BATTERY_CORE CoreBefore;
  BATTERY_STATUS Status;
  ULONG Tag, Value, Returned;

  WdfTable[WdfObjectGetTypedContextWorkerTableIndex] = (WDFFUNC)TestContext;
  WdfTable[WdfWaitLockAcquireTableIndex] = (WDFFUNC)TestLockAcquire;
  WdfTable[WdfWaitLockReleaseTableIndex] = (WDFFUNC)TestLockRelease;
  WdfTable[WdfTimerStopTableIndex] = (WDFFUNC)TestTimerStop;
  WdfTable[WdfSpinLockAcquireTableIndex] = (WDFFUNC)TestSpinAcquire;
  WdfTable[WdfSpinLockReleaseTableIndex] = (WDFFUNC)TestSpinRelease;
  WdfTable[WdfTimerStartTableIndex] = (WDFFUNC)TestTimerStart;
  WdfTable[WdfTimerGetParentObjectTableIndex] = (WDFFUNC)TestTimerParent;
  WdfTable[WdfWorkItemEnqueueTableIndex] = (WDFFUNC)TestWorkEnqueue;
  WdfTable[WdfWorkItemFlushTableIndex] = (WDFFUNC)TestWorkFlush;
  WdfTable[WdfWorkItemGetParentObjectTableIndex] = (WDFFUNC)TestWorkParent;
  WdfTable[WdfDeviceGetIoTargetTableIndex] = (WDFFUNC)TestIoTarget;
  WdfTable[WdfIoTargetSendIoctlSynchronouslyTableIndex] = (WDFFUNC)TestEvalAcpi;
  WdfTable[WdfIoTargetGetStateTableIndex] = (WDFFUNC)TestTargetState;
  WdfTable[WdfIoTargetOpenTableIndex] = (WDFFUNC)TestTargetOpen;
  WdfTable[WdfIoTargetCreateTableIndex] = (WDFFUNC)TestTargetCreate;
  WdfTable[WdfObjectDeleteTableIndex] = (WDFFUNC)TestObjectDelete;
  WdfTable[WdfDeviceWdmGetPhysicalDeviceTableIndex] = (WDFFUNC)TestPdo;

  ResetDevice();
  Pmic.BatteryVoltageMv = 3900; Pmic.BatteryCurrentStockUnits = 10000;
  Pmic.BatteryTemperatureDeciC = 250;

  /* PRM not reachable yet: no battery, no tag. The failure is recorded. */
  SnapshotResult = MaliOffline;
  Tag = 99; RtlZeroMemory(&Status, sizeof(Status));
  CHECK(BatteryQueryTag(&Device, &Tag) == STATUS_NO_SUCH_DEVICE && Tag == BATTERY_TAG_INVALID);
  CHECK(BatteryQueryStatus(&Device, MTK_BATTERY_TAG, &Status) == STATUS_NO_SUCH_DEVICE);
  CHECK(!Poll(&Committed));
  CHECK(!Device.StateValid && Device.BatteryTag == BATTERY_TAG_INVALID && ClassNotifications == 0);
  CHECK(VoltageCalls == 0 && DiagWrites == 1 && Device.Diag.SamplesFailed == 1 &&
        MtkBatteryDiagCapture.Reason == MtkBatteryDiagFirstFailure);

  /* Diagnostic recording adds no PMIC traffic. The live voltage reading
   * alone keeps the battery present while its temperature is unavailable. */
  SnapshotResult = MaliFault; TemperatureResult = MaliFault; CurrentResult = MaliFault;
  CHECK(Poll(&Committed) && Device.StateValid);
  CHECK((Committed.Flags & MTK_BATTERY_STATE_DEGRADED) != 0 &&
        (Committed.Flags & MTK_BATTERY_STATE_TEMPERATURE_VALID) == 0 && Committed.VoltageMv == 3900);
  CHECK(VoltageCalls == 1);
  CHECK(ClassNotifications == 1 && Device.BatteryTag == MTK_BATTERY_TAG && DiagWrites == 3);
  CHECK(MtkBatteryDiagCapture.Reason == MtkBatteryDiagValid && MtkBatteryDiagCapture.Sequence == 3);
  CHECK(MtkBatteryDiagCapture.FirstFailureResult == MaliFault &&
        MtkBatteryDiagCapture.SnapshotResult == MaliFault &&
        MtkBatteryDiagCapture.ProbeMs == 0);
  CHECK((MtkBatteryDiagCapture.Flags & (MTK_BATTERY_DIAG_STATE_VALID | MTK_BATTERY_DIAG_DEGRADED |
        MTK_BATTERY_DIAG_IN_D0)) == (MTK_BATTERY_DIAG_STATE_VALID | MTK_BATTERY_DIAG_DEGRADED |
        MTK_BATTERY_DIAG_IN_D0) && MtkBatteryDiagCapture.ChargerState == 0xC0DE &&
        MtkBatteryDiagCapture.DegradedSamples == 1 && MtkBatteryDiagCapture.SamplesOk == 1);
  CHECK(TraceValues[0] == BatteryFailureSnapshot && TraceValues[1] == MaliOffline &&
        TraceValues[3] == BatteryFailureSnapshot && TraceValues[4] == MaliOffline);
  Tag = 0;
  CHECK(BatteryQueryTag(&Device, &Tag) == STATUS_SUCCESS && Tag == MTK_BATTERY_TAG);
  Returned = 0; Value = 0;
  CHECK(BatteryQueryInformation(&Device, MTK_BATTERY_TAG, BatteryTemperature, 0,
      &Value, sizeof(Value), &Returned) == STATUS_INVALID_DEVICE_REQUEST && Returned == 0);

  /* Repeated snapshot failures do not acquire a diagnostic gauge lease. */
  TestTime += 200000000U;
  CHECK(Poll(&After));
  TestTime += 500000000U;
  CHECK(Poll(&After));
  CHECK(Device.Diag.DegradedSamples == 3 && MtkBatteryDiagCapture.ProbeMs == 0);

  /* The snapshot recovers: full sample with temperature. */
  SnapshotResult = MaliOk; TemperatureResult = MaliOk; CurrentResult = MaliOk;
  TestTime += 20000000U;
  CHECK(Poll(&Committed));
  CHECK((Committed.Flags & MTK_BATTERY_STATE_DEGRADED) == 0 &&
        (Committed.Flags & MTK_BATTERY_STATE_TEMPERATURE_VALID) != 0);
  Returned = 0; Value = 0;
  CHECK(BatteryQueryInformation(&Device, MTK_BATTERY_TAG, BatteryTemperature, 0,
      &Value, sizeof(Value), &Returned) == STATUS_SUCCESS && Value == 2981 && Returned == sizeof(Value));
  {
    BATTERY_INFORMATION Information; ULONG Design = (ULONG)MtkBatteryCoreDesignCapacityMwh();
    RtlZeroMemory(&Information, sizeof(Information)); Returned = 0;
    CHECK(BatteryQueryInformation(&Device, MTK_BATTERY_TAG, BatteryInformation, 0,
        &Information, sizeof(Information), &Returned) == STATUS_SUCCESS && Returned == sizeof(Information));
    CHECK(Design > 40000 && Design < 41000 && Information.DesignedCapacity == Design &&
          Information.FullChargedCapacity == Design && Information.DefaultAlert1 == Design / 20 &&
          Information.DefaultAlert2 == Design / 5 && Information.DefaultAlert2 > Information.DefaultAlert1 &&
          Information.CycleCount == Device.State.CycleCount &&
          Information.CycleCount >= 1);
  }

  /* Class queries read the committed state and do no I/O. */
  CoreBefore = Device.Core; Committed = Device.State;
  Pmic.BatteryVoltageMv = 3800; TestTime += 600000000U; SnapshotCalls = AcpiCalls = 0;
  CHECK(BatteryQueryStatus(&Device, MTK_BATTERY_TAG, &Status) == STATUS_SUCCESS &&
        Status.Voltage == (ULONG)Committed.VoltageMv && Status.Rate == Committed.RateMw &&
        Status.Capacity == (ULONG)Committed.RemainingCapacityMwh);
  CHECK(BatteryQueryInformation(&Device, MTK_BATTERY_TAG, BatteryTemperature, 0,
      &Value, sizeof(Value), &Returned) == STATUS_SUCCESS && Value == 2981);
  CHECK(BatteryQueryStatus(&Device, MTK_BATTERY_TAG + 1, &Status) == STATUS_NO_SUCH_DEVICE &&
        BatterySetInformation(&Device, MTK_BATTERY_TAG, BatteryCharge, NULL) == STATUS_NOT_SUPPORTED &&
        BatterySetInformation(&Device, MTK_BATTERY_TAG + 1, BatteryCharge, NULL) == STATUS_NO_SUCH_DEVICE);
  CHECK(SnapshotCalls == 0 && AcpiCalls == 0 && memcmp(&Device.Core, &CoreBefore, sizeof(CoreBefore)) == 0 &&
        memcmp(&Device.State, &Committed, sizeof(Committed)) == 0);
  CHECK(Poll(&After) && After.VoltageMv == 3800 && Device.Core.LastSampleTime100ns == TestTime &&
        ClassNotifications == 1);

  /* ACAD is asked only while the charger owner has no state. */
  Pmic.BatteryCurrentStockUnits = 0; AcState = 1; AcpiCalls = 0;
  CHECK(Poll(&After) && AcpiCalls == 1);
  CHECK(BatteryQueryStatus(&Device, MTK_BATTERY_TAG, &Status) == STATUS_SUCCESS &&
        Status.PowerState == BATTERY_POWER_ON_LINE && Status.Rate == 0);
  AcState = 0;
  CHECK(Poll(&After) &&
        After.PowerState == BATTERY_DISCHARGING && AcpiCalls == 2);
  AcStatus = STATUS_IO_TIMEOUT;
  CHECK(Poll(&After) && AcpiCalls == 3);
  AcStatus = STATUS_SUCCESS;
  Device.ChargerTime100ns = TestTime;
  Device.ChargerState = MtkBatteryChargerCharging; Pmic.BatteryCurrentStockUnits = 10000;
  CHECK(Poll(&After) && AcpiCalls == 3 &&
        After.PowerState == (BATTERY_POWER_ON_LINE | BATTERY_CHARGING));
  Device.ChargerState = MtkBatteryChargerOffline;
  CHECK(Poll(&After) && AcpiCalls == 3 &&
        After.PowerState == BATTERY_DISCHARGING);
  Device.ChargerState = MtkBatteryChargerUnknown;

  /* The run time of the charge, not of the shown percentage, at the present
   * drain rate or at the caller's. */
  Pmic.BatteryCurrentStockUnits = -10000;
  CHECK(Poll(&After) && After.RateMw < 0);
  {
    static const LONG AtRate[] = {0, -1000, 1000, (LONG)BATTERY_UNKNOWN_RATE};
    ULONG Index;
    for (Index = 0; Index < RTL_NUMBER_OF(AtRate); ++Index) {
      ULONG Rate = Index == 0 ? (ULONG)-After.RateMw : 1000U;
      ULONG Expected = Index > 1 ? BATTERY_UNKNOWN_TIME :
        (ULONG)((ULONGLONG)After.FullCapacityMwh * (ULONG)After.StateOfCharge10000 / 10000U * 3600U / Rate);
      Value = 0;
      CHECK(BatteryQueryInformation(&Device, MTK_BATTERY_TAG, BatteryEstimatedTime, AtRate[Index],
          &Value, sizeof(Value), &Returned) == STATUS_SUCCESS && Value == Expected &&
          Returned == sizeof(Value));
    }
  }

  /* However often the read fails, the battery stays with its last state. The
   * first failure of the series is recorded. */
  TestTime += 200000000U;
  SnapshotResult = MaliFault; VoltageResult = MaliFault; ClassNotifications = 0;
  CoreBefore = Device.Core; Committed = Device.State;
  DiagWrites = 0;
  for (Value = 1; Value <= 6; ++Value) {
    CHECK(!Poll(&After) && Device.ConsecutiveFailures == Value);
    TestTime += 20000000U;
  }
  CHECK(DiagWrites == 1 && MtkBatteryDiagCapture.Reason == MtkBatteryDiagFirstFailure &&
        (MtkBatteryDiagCapture.Flags & MTK_BATTERY_DIAG_STATE_VALID) &&
        TraceValues[3] == BatteryFailureSnapshot && TraceValues[4] == MaliFault);
  Tag = 99;
  CHECK(BatteryQueryTag(&Device, &Tag) == STATUS_SUCCESS && Tag == MTK_BATTERY_TAG &&
        ClassNotifications == 0 && memcmp(&Device.Core, &CoreBefore, sizeof(CoreBefore)) == 0 &&
        memcmp(&Device.State, &Committed, sizeof(Committed)) == 0);
  CHECK(BatteryQueryStatus(&Device, MTK_BATTERY_TAG, &Status) == STATUS_SUCCESS &&
        Status.Voltage == (ULONG)Committed.VoltageMv);
  TestTime += MTK_BATTERY_DIAG_HEARTBEAT_100NS;
  CHECK(!Poll(&After) && DiagWrites == 2 && MtkBatteryDiagCapture.Reason == MtkBatteryDiagHeartbeat &&
        MtkBatteryDiagCapture.ConsecutiveFailures == 7);
  SnapshotResult = MaliOk; VoltageResult = MaliOk;
  CHECK(Poll(&After) && Device.BatteryTag == MTK_BATTERY_TAG);
  Pmic.BatteryCurrentStockUnits = 10000;

  /* The work item: a charger cycle first, with the temperature from before
   * the fault, then the battery because the charger state changed; the change
   * is recorded. */
  TestTime += 200000000U;
  Device.WorkQueued = 1; Device.BatteryDue = 0;
  ChargerChanged = TRUE; ChargerReport = MtkBatteryChargerCharging; ChargerSystemMv = 3950;
  ClassNotifications = 0; SnapshotCalls = 0; AcpiCalls = 0;
  BatterySampleWorkItem(TEST_WORK);
  CHECK(AcpiCalls == 1);
  CHECK(ChargerPolls == 1 && Device.ChargerState == MtkBatteryChargerCharging && Device.SystemMv == 3950);
  CHECK(SnapshotCalls == 1 && Device.StateValid && Device.BatteryTag == MTK_BATTERY_TAG &&
        ClassNotifications == 1 && Device.WorkQueued == 0 && ChargerReasonWrites == 1);
  /* Nothing changed and the battery is not due: the charger cycle only. */
  ChargerChanged = FALSE; Device.WorkQueued = 1;
  BatterySampleWorkItem(TEST_WORK);
  CHECK(ChargerPolls == 2 && SnapshotCalls == 1 && Device.WorkQueued == 0 && AcpiCalls == 1);
  Device.BatteryDue = 1; Device.WorkQueued = 1;
  BatterySampleWorkItem(TEST_WORK);
  CHECK(ChargerPolls == 3 && SnapshotCalls == 2 && Device.BatteryDue == 0);

  /* A new request during the I/O must queue one follow-up, even if several
   * requests coalesced while the charger worker was already running. */
  Device.WorkQueued = 1;
  FollowupQueued = 0;
  InjectRequest = 1;
  BatterySampleWorkItem(TEST_WORK);
  CHECK(ChargerPolls == 4 && FollowupQueued == 1 && Device.ChargerDue && Device.WorkQueued);
  BatterySampleWorkItem(TEST_WORK);
  CHECK(ChargerPolls == 5 && FollowupQueued == 1 && !Device.ChargerDue && !Device.WorkQueued);

  /* No extra timer tick to apply a new temperature or drop a stale one. */
  Pmic.BatteryTemperatureDeciC = 605;
  Device.WorkQueued = Device.BatteryDue = 1;
  BatterySampleWorkItem(TEST_WORK);
  CHECK(LastChargerTemp == 605 && ChargerPolls == 7 && !Device.WorkQueued);
  SnapshotResult = MaliBusy;
  VoltageResult = MaliBusy;
  Device.WorkQueued = Device.BatteryDue = 1;
  BatterySampleWorkItem(TEST_WORK);
  /* One failed sample does not take the temperature from the charger. */
  CHECK(LastChargerTemp == 605 && Device.ConsecutiveFailures == 1 && Device.StateValid);
  SnapshotResult = VoltageResult = MaliOk;
  Pmic.BatteryTemperatureDeciC = 250;
  Device.WorkQueued = Device.BatteryDue = 1;
  BatterySampleWorkItem(TEST_WORK);
  CHECK(LastChargerTemp == 250 && !Device.ConsecutiveFailures && !Device.WorkQueued);
  /* A voltage-only sample keeps it too, for a minute. */
  SnapshotVoltageOnly = 1;
  TestTime += 100000000U;
  Device.WorkQueued = Device.BatteryDue = 1;
  BatterySampleWorkItem(TEST_WORK);
  CHECK(LastChargerTemp == 250 && !(Device.State.Flags & MTK_BATTERY_STATE_TEMPERATURE_VALID));
  TestTime += 500000001U;
  Device.WorkQueued = Device.BatteryDue = 1;
  BatterySampleWorkItem(TEST_WORK);
  CHECK(LastChargerTemp == -999);
  SnapshotVoltageOnly = 0;
  TestTime += 100000000U;
  Device.WorkQueued = Device.BatteryDue = 1;
  BatterySampleWorkItem(TEST_WORK);
  CHECK(LastChargerTemp == 250 && !Device.WorkQueued);

  /* D0 exit: stop sampling, stop the charger, save the counters and the
   * record, and count on from the next sample. */
  Device.Core.DischargedMahTenth = 1234; Device.SavedDischarged = 0;
  Device.WorkQueued = 1; DiagWrites = 0;
  CHECK(BatteryD0Exit(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
  CHECK(Device.Active == 0 && Device.WorkQueued == 0 && TimerStops == 1 && WorkFlushes == 1 &&
        ChargerStops == 1 && Suspends == 1 && !Device.Core.LastSampleTime100ns && !Device.CacheTime100ns &&
        Device.ChargerState == MtkBatteryChargerUnknown);
  CHECK(DischargedWrites == 1 && DischargedValue == 1234 && Device.SavedDischarged == 1234 &&
        DiagWrites == 1 && MtkBatteryDiagCapture.Reason == MtkBatteryDiagD0Exit &&
        (MtkBatteryDiagCapture.Flags & MTK_BATTERY_DIAG_IN_D0) == 0);
  CHECK(!HeldState && !HeldSample && !HeldClass && OpenKeys == 0);

  /* The first sample after D0 entry can come before the charger answers. The
   * pre-sleep 3950 mV VSYS must not conceal a low live PMIC voltage. */
  Device.Active = 1;
  Pmic.BatteryVoltageMv = 3280;
  Pmic.BatteryCurrentStockUnits = -5000;
  AcState = 0;
  TestTime += 100000000U;
  CHECK(!Device.SystemMv && Poll(&After) && (After.Flags & MTK_BATTERY_STATE_LOW_VOLTAGE));
  Pmic.BatteryVoltageMv = 3900;
  Pmic.BatteryCurrentStockUnits = 10000;
  Device.BatteryDue = 1;
  TestTime += 100000000U;
  BatterySampleWorkItem(TEST_WORK);
  CHECK(Device.CacheTime100ns == TestTime && Device.SystemMv == 3950);

  /* Re-reading the same charger sample must not give it a new lifetime.
   * After two normal polls the PMIC and ACST are authoritative again. */
  {
    ULONGLONG Stamp = TestTime;
    ULONG Calls = AcpiCalls;
    TestTime += 200000000U;
    CHECK(Poll(&After));
    CHECK(AcpiCalls == Calls && Device.Core.LastKnownAcTime100ns == Stamp);
    CHECK((After.PowerState & BATTERY_POWER_ON_LINE) && Device.SystemMv == 3950);
    TestTime++;
    Pmic.BatteryCurrentStockUnits = 0;
    AcStatus = STATUS_IO_TIMEOUT;
    CHECK(Poll(&After));
    CHECK(AcpiCalls == Calls + 1 && !(After.PowerState & BATTERY_POWER_ON_LINE));
    CHECK(!Device.SystemMv && !Device.Core.LastKnownAcTime100ns);
    AcStatus = STATUS_SUCCESS;
  }

  /* If the worker was delayed over a minute, never authorize the first poll
   * from the old temperature. Refresh once even on a charger-only wake. */
  TestTime += 600000001U;
  CheckColdPoll = 1;
  SnapshotCalls = 0;
  Device.WorkQueued = Device.ChargerDue = 1;
  Device.BatteryDue = 0;
  Pmic.BatteryTemperatureDeciC = 605;
  BatterySampleWorkItem(TEST_WORK);
  CHECK(!CheckColdPoll && SnapshotCalls == 1 && LastChargerTemp == 605 && !Device.WorkQueued);
  Pmic.BatteryTemperatureDeciC = 250;

  /* No pending threshold request: a power change still wakes the class and
   * records the returned ACST value. */
  ResetDevice();
  AcState = 1;
  Pmic.BatteryCurrentStockUnits = 0;
  CHECK(Poll(&After) &&
        After.PowerState == BATTERY_POWER_ON_LINE);
  ClassNotifications = 0;
  DiagWrites = 0;
  TestTime += 100000000U;
  AcState = 0;
  CHECK(Poll(&After) &&
        After.PowerState == BATTERY_DISCHARGING);
  CHECK(!Device.NotifyArmed && ClassNotifications == 1);
  CHECK(DiagWrites == 1 && MtkBatteryDiagCapture.Reason == MtkBatteryDiagPowerChanged &&
        MtkBatteryDiagCapture.AcState == MtkBatteryAcOffline &&
        MtkBatteryDiagCapture.PowerState == BATTERY_DISCHARGING);

  TestTime += 100000000U;
  AcState = 2;
  Pmic.BatteryCurrentStockUnits = 10000;
  CHECK(Poll(&After) &&
        After.PowerState == (BATTERY_POWER_ON_LINE | BATTERY_CHARGING));
  CHECK(ClassNotifications == 2 && DiagWrites == 2 &&
        MtkBatteryDiagCapture.AcState == MtkBatteryAcUnknown &&
        MtkBatteryDiagCapture.PowerState == (BATTERY_POWER_ON_LINE | BATTERY_CHARGING));

  TestTime += 100000000U;
  CHECK(Poll(&After) &&
        ClassNotifications == 2 && DiagWrites == 2);

  /* Getting a valid ACST result can change the record alone. */
  TestTime += 100000000U;
  AcState = 1;
  CHECK(Poll(&After) &&
        ClassNotifications == 2 && DiagWrites == 3 &&
        MtkBatteryDiagCapture.AcState == MtkBatteryAcOnline);

  /* A failed write is retried at the diagnostic interval with the previous
   * write status. The battery class still sees the power change once. */
  TestTime += 100000000U;
  AcState = 0;
  DiagWriteStatus = STATUS_UNSUCCESSFUL;
  CHECK(Poll(&After) &&
        ClassNotifications == 3 && DiagWrites == 3);
  DiagWriteStatus = STATUS_SUCCESS;
  TestTime += 50000000U;
  CHECK(Poll(&After) && DiagWrites == 3);
  TestTime += 50000000U;
  CHECK(Poll(&After) &&
        ClassNotifications == 3 && DiagWrites == 4 &&
        MtkBatteryDiagCapture.WriteStatus == (uint32_t)STATUS_UNSUCCESSFUL &&
        MtkBatteryDiagCapture.AcState == MtkBatteryAcOffline);
  /* A released same-lease voltage-only sample does not take another lease
   * or turn a missing current/temperature into a valid zero. */
  ResetDevice();
  SnapshotResult = MaliOk;
  SnapshotVoltageOnly = 1;
  Pmic.BatteryVoltageMv = 3804;
  Pmic.BatteryTemperatureDeciC = 250;
  Pmic.BatteryCurrentStockUnits = 9000;
  VoltageCalls = TemperatureCalls = CurrentCalls = 0;
  CHECK(Poll(&After) && Device.StateValid);
  CHECK(After.VoltageMv == 3804 && (After.Flags & MTK_BATTERY_STATE_DEGRADED) &&
        !(After.Flags & MTK_BATTERY_STATE_TEMPERATURE_VALID) &&
        After.RateMw == MTK_BATTERY_RATE_UNKNOWN);
  CHECK(!VoltageCalls && !TemperatureCalls && !CurrentCalls &&
        MtkBatteryDiagCapture.DegradedSamples == 1);
  SnapshotVoltageOnly = 0;
  /* A released snapshot with invalid temperature can report verified voltage. */
  ResetDevice();
  SnapshotResult = MaliInvalid;
  SnapshotTemperatureInvalid = 1;
  VoltageResult = MaliOk;
  VoltageMv = 3900;
  VoltageCalls = TemperatureCalls = CurrentCalls = 0;
  ClassNotifications = 0;
  CHECK(Poll(&After) && Device.StateValid);
  CHECK(After.VoltageMv == 3900 && (After.Flags & MTK_BATTERY_STATE_DEGRADED) &&
        !(After.Flags & MTK_BATTERY_STATE_TEMPERATURE_VALID));
  CHECK(VoltageCalls == 1 && TemperatureCalls == 0 && CurrentCalls == 0);
  CHECK(MtkBatteryDiagCapture.SnapshotResult == MaliInvalid && MtkBatteryDiagCapture.DegradedSamples == 1);
  CHECK(BatteryQueryTag(&Device, &Tag) == STATUS_SUCCESS && Tag == MTK_BATTERY_TAG &&
        ClassNotifications == 1);
  CHECK(BatteryQueryInformation(&Device, Tag, BatteryTemperature, 0,
       &Value, sizeof(Value), &Returned) == STATUS_INVALID_DEVICE_REQUEST);

  /* A failed independent voltage read cannot create a battery tag. */
  ResetDevice();
  VoltageResult = MaliFault;
  ClassNotifications = 0;
  CHECK(!Poll(&After));
  CHECK(BatteryQueryTag(&Device, &Tag) == STATUS_NO_SUCH_DEVICE && Tag == BATTERY_TAG_INVALID &&
        !Device.StateValid && ClassNotifications == 0);
  CHECK(VoltageCalls == 2 && TemperatureCalls == 0 && CurrentCalls == 0);

  /* An unclassified invalid result or a busy lease must skip voltage entirely. */
  SnapshotTemperatureInvalid = 0;
  VoltageResult = MaliOk;
  CHECK(!Poll(&After) &&
        !Device.StateValid && VoltageCalls == 2);
  SnapshotResult = MaliBusy;
  CHECK(!Poll(&After) &&
        !Device.StateValid && VoltageCalls == 2 && ClassNotifications == 0);
  ResetDevice();
  /* Charge termination counts as full only above the recharge threshold. */
  SnapshotResult = MaliOk;
  Pmic.BatteryTemperatureDeciC = 250;
  Pmic.BatteryVoltageMv = 4230;
  Pmic.BatteryCurrentStockUnits = 0;
  Device.ChargerTime100ns = TestTime;
  Device.ChargerState = MtkBatteryChargerDone;
  CHECK(Poll(&After));
  CHECK(After.StateOfCharge10000 < 10000 && (After.Flags & MTK_BATTERY_STATE_DONE_CONFLICT));
  CHECK(After.PowerState == BATTERY_POWER_ON_LINE);
  Pmic.BatteryVoltageMv = 4380;
  TestTime += 100000000U;
  CHECK(Poll(&After));
  CHECK(After.StateOfCharge10000 == 10000 && !(After.Flags & MTK_BATTERY_STATE_DONE_CONFLICT));
  ResetDevice();
  StopResult = STATUS_DEVICE_HARDWARE_ERROR;
  DrainResult = MaliBusy;
  unsigned BeforeDrain = LifecycleTraces;
  /* Recorded, not returned: the framework would fail the whole device. */
  CHECK(BatteryD0Exit(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
  CHECK(!Device.Active && !HeldState && !HeldSample && OpenKeys == 0);
  CHECK(TraceValues[7] == (ULONG)StopResult && (TraceValues[8] & MTK_BATTERY_TRACE_CHARGER_STOP));
  CHECK(LifecycleTraces == BeforeDrain + 1);
  DrainResult = MaliOk;
  ResetDevice();
  SnapshotResult = MaliBusy;
  unsigned PriorWrites = DiagWrites, PriorVolts = VoltageCalls;
  CHECK(!Poll(&After));
  CHECK(DiagWrites == PriorWrites + 1 && VoltageCalls == PriorVolts);
  CHECK(TraceValues[0] == BatteryFailureSnapshot && TraceValues[1] == MaliBusy &&
        TraceValues[3] == BatteryFailureSnapshot && TraceValues[4] == MaliBusy);
  CHECK(TraceValues[9] == MTK_BATTERY_RESULT_NOT_RUN &&
        TraceValues[10] == MTK_BATTERY_RESULT_NOT_RUN &&
        TraceValues[11] == MTK_BATTERY_RESULT_NOT_RUN);
  CHECK(!Poll(&After));
  CHECK(DiagWrites == PriorWrites + 1 && VoltageCalls == PriorVolts);
  /* The binary record still advances. Unchanged DWORDs and success
   * messages stay quiet. A failed field must be retried. */
  WdfWaitLockAcquire(Device.SampleLock, NULL);
  unsigned Published = TraceWrites;
  unsigned Messages = DebugMessages;
  BatteryDiagCommit(&Device, MtkBatteryDiagHeartbeat, TRUE);
  CHECK(TraceWrites == Published && DebugMessages == Messages);
  Device.TraceFlags ^= MTK_BATTERY_TRACE_SNAPSHOT;
  BatteryDiagCommit(&Device, MtkBatteryDiagHeartbeat, TRUE);
  CHECK(TraceWrites == Published + 1 && TraceValues[8] == Device.TraceFlags);
  Device.TraceFlags ^= MTK_BATTERY_TRACE_SNAPSHOT;
  RefuseTrace = TRUE;
  BatteryDiagCommit(&Device, MtkBatteryDiagHeartbeat, TRUE);
  CHECK(!Device.TraceValid && Device.DiagPending && TraceValues[8] != Device.TraceFlags);
  RefuseTrace = FALSE;
  BatteryDiagCommit(&Device, MtkBatteryDiagHeartbeat, TRUE);
  CHECK(Device.TraceValid && !Device.DiagPending && TraceValues[8] == Device.TraceFlags);
  WdfWaitLockRelease(Device.SampleLock);
  TestBusyTraceRecord();
  TestTripWake();
  TestSavedCharge();
  TestPollPeriod();
  TestBoard();
  TestRelease();
  CHECK(DebugMessages != 0 && LifecycleTraces != 0);
  return (int)Failure;
}
