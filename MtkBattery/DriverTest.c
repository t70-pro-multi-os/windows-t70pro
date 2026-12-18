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
static MALI_RESULT TestCurrentRaw(uint16_t *Raw);
static MALI_RESULT TestCurrent(int32_t *Units);
static MALI_RESULT TestAdc(MTK_PMIC_BATTERY_ADC_CHANNEL Channel, uint16_t *Sample);
static MALI_RESULT TestLease(uint64_t *Lease);
static MALI_RESULT TestGaugeRead(uint64_t Lease, uint32_t Address, uint16_t *Value);
static MALI_RESULT TestRelease(uint64_t Lease);
static ULONGLONG TestQueryInterruptTime(void);
static KIRQL TestGetCurrentIrql(void);
static NTSTATUS TestTripDelay(KPROCESSOR_MODE Mode, BOOLEAN Alertable, PLARGE_INTEGER Delay);
static NTSTATUS TestOpenKey(PDEVICE_OBJECT Pdo, ULONG Type, ACCESS_MASK Access, PHANDLE Key);
static NTSTATUS TestSetValueKey(HANDLE Key, PUNICODE_STRING Name, ULONG TitleIndex,
                                ULONG Type, PVOID Data, ULONG Size);
static NTSTATUS TestFlushKey(HANDLE Key);
static ULONG TestDebugPrint(ULONG Component, ULONG Level, PCSTR Format, ...);
static NTSTATUS TestClose(HANDLE Key);
static VOID TestCoreSuspend(MTK_BATTERY_CORE *Core);
static LONG TestInterlockedExchange(volatile LONG *Target, LONG Value);
static LONG TestInterlockedCompareExchange(volatile LONG *Target, LONG Value, LONG Compare);
static void TestBusyTrace(MTK_PMIC_BUSY_TRACE *Trace);
#define BATTERYCLASS
#define MtkSpmPmicPrmReadBatterySnapshotSeed TestSnapshot
#define MtkSpmPmicPrmReadBatteryVoltageMv TestVoltage
#define MtkSpmPmicPrmReadBatteryTemperatureDeciC TestTemperature
#define MtkSpmPmicPrmReadBatteryCurrentRaw TestCurrentRaw
#define MtkSpmPmicPrmReadBatteryCurrentStockUnits TestCurrent
#define MtkSpmPmicPrmReadBatteryAdcRaw TestAdc
#define MtkSpmPmicPrmAcquireGaugeLease TestLease
#define MtkSpmPmicPrmGaugeRead16 TestGaugeRead
#define MtkSpmPmicPrmReleaseGaugeLease TestRelease
static MALI_RESULT TestDrainKnownLock(void) { return MaliOk; }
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
#undef KeDelayExecutionThread
#define KeDelayExecutionThread TestTripDelay
#define IoOpenDeviceRegistryKey TestOpenKey
#define ZwSetValueKey TestSetValueKey
#define ZwFlushKey TestFlushKey
#define ZwClose TestClose
#define DbgPrintEx TestDebugPrint
#undef InterlockedExchange
#undef InterlockedCompareExchange
#define InterlockedExchange TestInterlockedExchange
#define InterlockedCompareExchange TestInterlockedCompareExchange
#include "Driver.c"
#undef MtkBatteryCoreSuspend

__declspec(dllexport) unsigned MtkBatteryAssertionCount;
/* The last diagnostic record the driver wrote. */
__declspec(dllexport) MTK_BATTERY_DIAG MtkBatteryDiagCapture;
static unsigned Failure, TimerStops, WorkFlushes, Suspends, ClassNotifications;
static unsigned HeldState, HeldSample, HeldClass;
static unsigned SnapshotCalls, VoltageCalls, TemperatureCalls, CurrentCalls;
static unsigned LeaseCalls, ReadCalls, ReleaseCalls, AcpiCalls;
static unsigned DiagWrites, DischargedWrites, Flushes, OpenKeys, ChargerPolls, ChargerStops;
static unsigned ChargerReasonWrites, FollowupQueued, InjectCooling;
static LONG LastChargerTemp;
static ULONGLONG DischargedValue;
static ULONGLONG TestTime = 100000000U;
static ULONG AcState;
static NTSTATUS AcStatus;
static NTSTATUS DiagWriteStatus;
static ULONG TraceValues[RTL_NUMBER_OF(mTraceNames)];
static MALI_RESULT SnapshotResult = MaliOk, VoltageResult = MaliOk, TemperatureResult = MaliOk;
static MALI_RESULT CurrentResult = MaliOk;
static unsigned TripPrograms, TripReads, TripReleases, TripReadBusy, TripBackoffs;
static uint32_t TripHardwareToken, TripLow, TripHigh;
static BOOLEAN DropTripReply, TripFirmwarePending;
static uint8_t SnapshotTemperatureInvalid, SnapshotVoltageOnly;
static MTK_PMIC_BATTERY_SNAPSHOT Pmic;
static uint16_t VoltageMv = 3900;
static BOOLEAN ChargerChanged;
static MTK_BATTERY_CHARGER_STATE ChargerReport = MtkBatteryChargerUnknown;
static USHORT ChargerSystemMv;
static unsigned CheckColdPoll;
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
static NTSTATUS TestEvalAcpi(PWDF_DRIVER_GLOBALS Globals, WDFIOTARGET Target,
    WDFREQUEST Request, ULONG Code, PWDF_MEMORY_DESCRIPTOR Input, PWDF_MEMORY_DESCRIPTOR Output,
    PWDF_REQUEST_SEND_OPTIONS Options, PULONG_PTR Bytes) {
  UNREFERENCED_PARAMETER(Globals);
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
  if (StoredSocPercent) *StoredSocPercent = UINT8_MAX;
  IO_LOCKS(); SnapshotCalls++;
  if (TemperatureInvalid) *TemperatureInvalid = 0;
  if (VoltageOnly) *VoltageOnly = SnapshotVoltageOnly;
  if (!Snapshot) return MaliInvalid;
  if (SnapshotResult == MaliInvalid && TemperatureInvalid) {
    *TemperatureInvalid = SnapshotTemperatureInvalid;
  }
  if (SnapshotResult != MaliOk) return SnapshotResult;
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
static MALI_RESULT TestCurrentRaw(uint16_t *Raw) {
  IO_LOCKS(); if (CurrentResult == MaliOk) *Raw = 0x1234; return CurrentResult;
}
static MALI_RESULT TestCurrent(int32_t *Units) {
  IO_LOCKS(); CurrentCalls++;
  if (CurrentResult == MaliOk) *Units = -5000;
  return CurrentResult;
}
static MALI_RESULT TestAdc(MTK_PMIC_BATTERY_ADC_CHANNEL Channel, uint16_t *Sample) {
  IO_LOCKS(); *Sample = (uint16_t)(0x100 + Channel); return Channel == MtkPmicBatteryAdcBifVoltage ? MaliTimeout : MaliOk;
}
static MALI_RESULT TestLease(uint64_t *Lease) {
  IO_LOCKS(); LeaseCalls++; *Lease = 0x55; return MaliOk;
}
static MALI_RESULT TestGaugeRead(uint64_t Lease, uint32_t Address, uint16_t *Value) {
  IO_LOCKS(); CHECK(Lease == 0x55); ReadCalls++;
  *Value = (uint16_t)Address; return Address == 0x0FA8 ? MaliFault : MaliOk;
}
static MALI_RESULT TestRelease(uint64_t Lease) {
  IO_LOCKS(); CHECK(Lease == 0x55); ReleaseCalls++; return MaliOk;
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
  CHECK(Pdo == TEST_PDO && Type == PLUGPLAY_REGKEY_DEVICE && Access == KEY_SET_VALUE);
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
  } else {
    ULONG Index;
    for (Index = 0; Index < RTL_NUMBER_OF(mTraceNames); ++Index) {
      if (Name == &mTraceNames[Index]) {
        CHECK(Type == REG_DWORD && Size == sizeof(ULONG));
        memcpy(&TraceValues[Index], Data, sizeof(ULONG));
        break;
      }
    }
    CHECK(Index < RTL_NUMBER_OF(mTraceNames));
  }
  return STATUS_SUCCESS;
}
static BOOLEAN TestHasPrefix(PCSTR Text, PCSTR Prefix) {
  if (Text == NULL) return FALSE;
  while (*Prefix) { if (*Text++ == *Prefix++) continue; return FALSE; }
  return TRUE;
}
static ULONG DebugMessages, LifecycleTraces;
/* Two classes only: the driver's own lines at ERROR or INFO, and the
   T70DriverTrace.h lifecycle lines, which that header emits at TRACE. */
static ULONG TestDebugPrint(ULONG Component, ULONG Level, PCSTR Format, ...) {
  CHECK(Component == DPFLTR_IHVDRIVER_ID && Format != NULL);
  if (TestHasPrefix(Format, "[T70/%s] ")) {
    CHECK(Level == DPFLTR_TRACE_LEVEL);
    LifecycleTraces++;
  } else {
    CHECK((Level == DPFLTR_ERROR_LEVEL || Level == DPFLTR_INFO_LEVEL) &&
          TestHasPrefix(Format, "MtkBattery: "));
    DebugMessages++;
  }
  return 0;
}
static NTSTATUS TestFlushKey(HANDLE Key) { CHECK(Key == TEST_KEY); Flushes++; return STATUS_SUCCESS; }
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
    CHECK((Device.StateValid && !Device.Core.ReanchorOnNextSample && !Device.ConsecutiveFailures) == (Battery != NULL));
  }
  LastChargerTemp = Battery ? Battery->TemperatureDeciC : -999;
  if (InjectCooling) {
    InjectCooling = 0;
    BatteryChargerRequestPoll(&Device);
    BatteryChargerRequestPoll(&Device);
  }
  ChargerPolls++; *State = ChargerReport; *SystemMv = ChargerSystemMv; return ChargerChanged;
}
BOOLEAN TestChargerWantsFastPoll(MTK_BATTERY_CHARGER *C) { UNREFERENCED_PARAMETER(C); return FALSE; }
VOID TestChargerDiag(MTK_BATTERY_CHARGER *C, MTK_BATTERY_DIAG *R) {
  IO_LOCKS(); CHECK(C == &Device.Charger); R->ChargerState = 0xC0DE;
}

MALI_RESULT MtkSpmBatteryTripProgram(uint32_t *Token, uint32_t Low, uint32_t High) {
  IO_LOCKS();
  CHECK(Token && (Low || High) && (!*Token || *Token == TripHardwareToken));
  TripPrograms++;
  TripHardwareToken = 17;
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

static NTSTATUS TestTripDelay(KPROCESSOR_MODE Mode, BOOLEAN Alertable, PLARGE_INTEGER Delay) {
  IO_LOCKS();
  CHECK(Mode == KernelMode && !Alertable && Delay->QuadPart == WDF_REL_TIMEOUT_IN_MS(5));
  TripBackoffs++;
  return STATUS_SUCCESS;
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
  CHECK(Token && Token == TripHardwareToken);
  if (TripFirmwarePending) return MaliBusy;
  TripReleases++;
  TripHardwareToken = TripLow = TripHigh = 0;
  return MaliOk;
}

static BOOLEAN TestTimerStart(PWDF_DRIVER_GLOBALS Globals, WDFTIMER Timer, LONGLONG Due) {
  UNREFERENCED_PARAMETER(Globals);
  CHECK(Timer == TEST_TIMER && Due == WDF_REL_TIMEOUT_IN_MS(MTK_BATTERY_TIMER_TICK_MS));
  CHECK(Device.Active && !HeldState && !HeldSample);
  return TRUE;
}

static VOID ResetDevice(void) {
  RtlZeroMemory(&TestTrace, sizeof(TestTrace)); BusyWriteStatus = STATUS_SUCCESS;
  mBusyBaselineDone = TRUE; mBusyWrites = mBusyTotal = mBusyBattery = 0; mBusyTime100ns = 0;
  RtlZeroMemory(&Device, sizeof(Device)); MtkBatteryCoreInitialize(&Device.Core);
  Device.Device = TEST_DEVICE; Device.StateLock = TEST_STATE_LOCK;
  Device.SampleLock = TEST_SAMPLE_LOCK; Device.ClassLock = TEST_CLASS_LOCK;
  Device.PollTimer = TEST_TIMER; Device.SampleWorkItem = TEST_WORK;
  Device.ClassHandle = (PVOID)(ULONG_PTR)0x2001; Device.Active = 1;
  Device.ChargerState = MtkBatteryChargerUnknown;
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
  (void)BatteryReadAndUpdate(&Device, TRUE, TRUE, &After);
  CHECK(BusyWrites == 1 && BusyCapture.Writes == 1 &&
        BusyCapture.Trace.Total == 0 &&
        BusyCapture.MsSinceBoot == (uint32_t)(Start / 10000U) &&
        !Device.StateValid && OpenKeys == 0);
  /* Unchanged counters write nothing. */
  TestTime += 100000000U;
  (void)BatteryReadAndUpdate(&Device, TRUE, TRUE, &After);
  CHECK(BusyWrites == 1);
  /* The first Busy is saved at once. */
  TestTrace.Total = 1; TestTrace.BatteryBusy = 1; TestTrace.BatteryCalls = 3;
  TestTime += 10000U;
  (void)BatteryReadAndUpdate(&Device, TRUE, TRUE, &After);
  CHECK(BusyWrites == 2 && BusyCapture.Writes == 2 &&
        BusyCapture.Trace.BatteryBusy == 1 &&
        BusyCapture.Trace.BatteryCalls == 3);
  /* More Busy waits for the interval, then gets one record. */
  TestTrace.Total = 2; TestTrace.BatteryBusy = 2;
  TestTime += 10000U;
  (void)BatteryReadAndUpdate(&Device, TRUE, TRUE, &After);
  CHECK(BusyWrites == 2);
  TestTime += 100000000U;
  (void)BatteryReadAndUpdate(&Device, TRUE, TRUE, &After);
  CHECK(BusyWrites == 3 && BusyCapture.Trace.Total == 2);
  /* A failed write is tried again on the next sample. */
  TestTrace.Total = 3;
  TestTime += 100000000U;
  BusyWriteStatus = STATUS_UNSUCCESSFUL;
  (void)BatteryReadAndUpdate(&Device, TRUE, TRUE, &After);
  CHECK(BusyWrites == 3);
  BusyWriteStatus = STATUS_SUCCESS;
  (void)BatteryReadAndUpdate(&Device, TRUE, TRUE, &After);
  CHECK(BusyWrites == 4 && BusyCapture.Writes == 4 &&
        BusyCapture.Trace.Total == 3 && OpenKeys == 0);
  SnapshotResult = MaliOk;
  ResetDevice();
}

static void TestTripWake(void) {
  ResetDevice();
  StopResult = STATUS_SUCCESS;
  TripPrograms = TripReads = TripReleases = TripHardwareToken = TripLow = TripHigh = 0;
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
  Device.Core.UiPercent = 1; /* Authoritative new sample crosses the class range. */
  BatterySampleWorkItem(TEST_WORK);
  CHECK(ClassNotifications == Notified + 1 && !Device.NotifyArmed && !TripHigh && TripPrograms > Before);
  CHECK(BatterySetTripReady(&Device, FALSE) == STATUS_SUCCESS && TripReleases == 1 &&
        !Device.TripToken && !TripHardwareToken);
  CHECK(BatteryTripNotify(&Device, MTK_BATTERY_TRIP_LOW) == STATUS_DEVICE_NOT_READY);

  ResetDevice();
  TripReads = TripReleases = 0;
  DropTripReply = TRUE;
  CHECK(BatterySetTripReady(&Device, TRUE) == STATUS_SUCCESS);
  BatterySampleWorkItem(TEST_WORK);
  CHECK(!Device.TripToken && Device.TripMayExist && TripHardwareToken);
  TripReadBusy = 1;
  CHECK(BatterySetTripReady(&Device, FALSE) == STATUS_SUCCESS);
  CHECK(!Device.TripMayExist && !TripHardwareToken && TripReads == 2 &&
        TripBackoffs == 1 && TripReleases == 1);

  CHECK(BatterySetTripReady(&Device, TRUE) == STATUS_SUCCESS);
  BatterySampleWorkItem(TEST_WORK);
  CHECK(Device.TripToken && TripHardwareToken);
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

int TestMain(void) {
  MTK_BATTERY_STATE Committed, Queried, After;
  MTK_BATTERY_CORE CoreBefore;
  ULONGLONG CacheBefore;
  BATTERY_STATUS Status;
  ULONG Tag, Value, Returned;

  WdfTable[WdfObjectGetTypedContextWorkerTableIndex] = (WDFFUNC)TestContext;
  WdfTable[WdfWaitLockAcquireTableIndex] = (WDFFUNC)TestLockAcquire;
  WdfTable[WdfWaitLockReleaseTableIndex] = (WDFFUNC)TestLockRelease;
  WdfTable[WdfTimerStopTableIndex] = (WDFFUNC)TestTimerStop;
  WdfTable[WdfTimerStartTableIndex] = (WDFFUNC)TestTimerStart;
  WdfTable[WdfWorkItemEnqueueTableIndex] = (WDFFUNC)TestWorkEnqueue;
  WdfTable[WdfWorkItemFlushTableIndex] = (WDFFUNC)TestWorkFlush;
  WdfTable[WdfWorkItemGetParentObjectTableIndex] = (WDFFUNC)TestWorkParent;
  WdfTable[WdfDeviceGetIoTargetTableIndex] = (WDFFUNC)TestIoTarget;
  WdfTable[WdfIoTargetSendIoctlSynchronouslyTableIndex] = (WDFFUNC)TestEvalAcpi;
  WdfTable[WdfDeviceWdmGetPhysicalDeviceTableIndex] = (WDFFUNC)TestPdo;

  ResetDevice();
  Pmic.BatteryVoltageMv = 3900; Pmic.BatteryCurrentStockUnits = 10000;
  Pmic.BatteryTemperatureDeciC = 250;

  /* Closed PRM records once without probing or manufacturing a battery. */
  SnapshotResult = MaliOffline;
  Tag = 99; RtlZeroMemory(&Status, sizeof(Status));
  CHECK(BatteryQueryTag(&Device, &Tag) == STATUS_NO_SUCH_DEVICE && Tag == BATTERY_TAG_INVALID);
  CHECK(BatteryQueryStatus(&Device, MTK_BATTERY_TAG, &Status) == STATUS_NO_SUCH_DEVICE);
  CHECK(BatteryReadAndUpdate(&Device, TRUE, TRUE, &Committed) == STATUS_DEVICE_NOT_READY);
  CHECK(!Device.StateValid && Device.BatteryTag == BATTERY_TAG_INVALID && ClassNotifications == 0);
  CHECK(LeaseCalls == 0 && VoltageCalls == 0 && DiagWrites == 1 && Device.Diag.SamplesFailed == 1 &&
        Flushes == 1 && MtkBatteryDiagCapture.FirstFailureResult == MaliOffline &&
        MtkBatteryDiagCapture.SnapshotResult == MaliOffline &&
        MtkBatteryDiagCapture.Reason == MtkBatteryDiagFirstFailure);
  CHECK(BatteryReadAndUpdate(&Device, TRUE, TRUE, &Committed) == STATUS_DEVICE_NOT_READY &&
        DiagWrites == 1 && LeaseCalls == 0 && VoltageCalls == 0);
  TestTime += MTK_BATTERY_DIAG_INTERVAL_100NS;

  /* A failing snapshot is diagnosed once with each PRM call on its own, and
   * the voltage alone keeps the battery present (degraded). */
  SnapshotResult = MaliFault; TemperatureResult = MaliFault; CurrentResult = MaliFault;
  CHECK(BatteryReadAndUpdate(&Device, TRUE, TRUE, &Committed) == STATUS_SUCCESS && Device.StateValid);
  CHECK((Committed.Flags & MTK_BATTERY_STATE_DEGRADED) != 0 &&
        (Committed.Flags & MTK_BATTERY_STATE_TEMPERATURE_VALID) == 0 && Committed.VoltageMv == 3900);
  CHECK(LeaseCalls == 1 && ReadCalls == MTK_BATTERY_DIAG_PROBE_READS && ReleaseCalls == 1);
  CHECK(ClassNotifications == 1 && Device.BatteryTag == MTK_BATTERY_TAG && DiagWrites == 3);
  CHECK(MtkBatteryDiagCapture.Reason == MtkBatteryDiagValid && MtkBatteryDiagCapture.Sequence == 3);
  CHECK(MtkBatteryDiagCapture.FirstFailureResult == MaliOffline &&
        MtkBatteryDiagCapture.SnapshotResult == MaliFault &&
        MtkBatteryDiagCapture.ProbeVoltageResult == MaliOk && MtkBatteryDiagCapture.ProbeVoltageMv == 3900 &&
        MtkBatteryDiagCapture.ProbeTemperatureResult == MaliFault &&
        MtkBatteryDiagCapture.ProbeCurrentResult == MaliFault &&
        MtkBatteryDiagCapture.ProbeAdcResult[3] == MaliTimeout && MtkBatteryDiagCapture.ProbeAdcRaw[1] == 0x101 &&
        MtkBatteryDiagCapture.ProbeLeaseResult == MaliOk && MtkBatteryDiagCapture.ProbeReleaseResult == MaliOk &&
        MtkBatteryDiagCapture.ProbeReadValue[0] == 0x0D0A && MtkBatteryDiagCapture.ProbeReadResult[0] == MaliOk &&
        MtkBatteryDiagCapture.ProbeReadResult[4] == MaliFault);
  CHECK((MtkBatteryDiagCapture.Flags & (MTK_BATTERY_DIAG_STATE_VALID | MTK_BATTERY_DIAG_DEGRADED |
        MTK_BATTERY_DIAG_IN_D0)) == (MTK_BATTERY_DIAG_STATE_VALID | MTK_BATTERY_DIAG_DEGRADED |
        MTK_BATTERY_DIAG_IN_D0) && MtkBatteryDiagCapture.ChargerState == 0xC0DE &&
        MtkBatteryDiagCapture.DegradedSamples == 1 && MtkBatteryDiagCapture.SamplesOk == 1);
  CHECK(TraceValues[0] == BatteryFailureSnapshot && TraceValues[1] == MaliOffline &&
        TraceValues[3] == BatteryFailureSnapshot && TraceValues[4] == MaliOffline);
  CHECK(Flushes == DiagWrites && OpenKeys == 0);
  Tag = 0;
  CHECK(BatteryQueryTag(&Device, &Tag) == STATUS_SUCCESS && Tag == MTK_BATTERY_TAG);
  Returned = 0; Value = 0;
  CHECK(BatteryQueryInformation(&Device, MTK_BATTERY_TAG, BatteryTemperature, 0,
      &Value, sizeof(Value), &Returned) == STATUS_INVALID_DEVICE_REQUEST && Returned == 0);

  /* The probe repeats at most once a minute while the snapshot keeps failing. */
  TestTime += 200000000U;
  CHECK(BatteryReadAndUpdate(&Device, TRUE, TRUE, &After) == STATUS_SUCCESS && LeaseCalls == 1);
  TestTime += 500000000U;
  CHECK(BatteryReadAndUpdate(&Device, TRUE, TRUE, &After) == STATUS_SUCCESS && LeaseCalls == 2);
  /* The probe record is written before the sample it belongs to counts. */
  CHECK(DiagWrites == 4 && MtkBatteryDiagCapture.Reason == MtkBatteryDiagProbe &&
        MtkBatteryDiagCapture.DegradedSamples == 2 && Device.Diag.DegradedSamples == 3);

  /* The snapshot recovers: full sample with temperature. */
  SnapshotResult = MaliOk; TemperatureResult = MaliOk; CurrentResult = MaliOk;
  TestTime += 20000000U;
  CHECK(BatteryReadAndUpdate(&Device, TRUE, TRUE, &Committed) == STATUS_SUCCESS);
  CHECK((Committed.Flags & MTK_BATTERY_STATE_DEGRADED) == 0 &&
        (Committed.Flags & MTK_BATTERY_STATE_TEMPERATURE_VALID) != 0 && LeaseCalls == 2);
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

  /* A query without NotifyClass samples but does not commit. */
  CoreBefore = Device.Core; CacheBefore = Device.CacheTime100ns; Committed = Device.State;
  Pmic.BatteryVoltageMv = 3800; TestTime += 600000000U;
  CHECK(BatteryReadAndUpdate(&Device, TRUE, FALSE, &Queried) == STATUS_SUCCESS);
  CHECK(memcmp(&Device.Core, &CoreBefore, sizeof(CoreBefore)) == 0 &&
        memcmp(&Device.State, &Committed, sizeof(Committed)) == 0 && Device.CacheTime100ns == CacheBefore);
  CHECK(BatteryReadAndUpdate(&Device, TRUE, TRUE, &After) == STATUS_SUCCESS &&
        Device.Core.LastSampleTime100ns == TestTime && memcmp(&Device.State, &After, sizeof(After)) == 0 &&
        ClassNotifications == 1 && !HeldState && !HeldSample && !HeldClass);

  /* ACAD is asked only while the charger owner has no state. */
  Pmic.BatteryCurrentStockUnits = 0; AcState = 1; AcpiCalls = 0;
  CHECK(BatteryReadAndUpdate(&Device, TRUE, TRUE, &After) == STATUS_SUCCESS && AcpiCalls == 1);
  CHECK(BatteryQueryStatus(&Device, MTK_BATTERY_TAG, &Status) == STATUS_SUCCESS &&
        Status.PowerState == BATTERY_POWER_ON_LINE && Status.Rate == 0);
  AcState = 0;
  CHECK(BatteryReadAndUpdate(&Device, TRUE, TRUE, &After) == STATUS_SUCCESS &&
        After.PowerState == BATTERY_DISCHARGING && AcpiCalls == 2);
  AcStatus = STATUS_IO_TIMEOUT;
  CHECK(BatteryReadAndUpdate(&Device, TRUE, TRUE, &After) == STATUS_SUCCESS && AcpiCalls == 3);
  AcStatus = STATUS_SUCCESS;
  Device.ChargerTime100ns = TestTime;
  Device.ChargerState = MtkBatteryChargerCharging; Pmic.BatteryCurrentStockUnits = 10000;
  CHECK(BatteryReadAndUpdate(&Device, TRUE, TRUE, &After) == STATUS_SUCCESS && AcpiCalls == 3 &&
        After.PowerState == (BATTERY_POWER_ON_LINE | BATTERY_CHARGING));
  Device.ChargerState = MtkBatteryChargerOffline;
  CHECK(BatteryReadAndUpdate(&Device, TRUE, TRUE, &After) == STATUS_SUCCESS && AcpiCalls == 3 &&
        After.PowerState == BATTERY_DISCHARGING);
  Device.ChargerState = MtkBatteryChargerUnknown;

  /* Contention reuses the cached sample. A fault with no voltage either drops
   * the tag, records why and notifies battc so PopBatteryWorker cannot spin. */
  TestTime += 200000000U;
  SnapshotResult = MaliBusy;
  CHECK(BatteryQueryStatus(&Device, MTK_BATTERY_TAG, &Status) == STATUS_SUCCESS &&
        Status.Voltage == After.VoltageMv);
  SnapshotResult = MaliFault; VoltageResult = MaliFault; ClassNotifications = 0;
  CHECK(BatteryReadAndUpdate(&Device, TRUE, TRUE, &After) == STATUS_DEVICE_HARDWARE_ERROR);
  Tag = 99;
  CHECK(!Device.StateValid && Device.BatteryTag == BATTERY_TAG_INVALID &&
        ClassNotifications == 1 && Device.FaultBackoffFlag == 1);
  CHECK(MtkBatteryDiagCapture.Reason == MtkBatteryDiagTagDropped && MtkBatteryDiagCapture.TagDrops == 1 &&
        (MtkBatteryDiagCapture.Flags & MTK_BATTERY_DIAG_STATE_VALID) == 0);
  CHECK(BatteryQueryTag(&Device, &Tag) == STATUS_NO_SUCH_DEVICE && Tag == BATTERY_TAG_INVALID);
  CHECK(BatteryQueryStatus(&Device, MTK_BATTERY_TAG, &Status) == STATUS_NO_SUCH_DEVICE);
  SnapshotResult = MaliOk; VoltageResult = MaliOk;

  /* The work item: a charger cycle first, then the battery because the
   * charger state changed; the change is recorded. */
  TestTime += 200000000U;
  Device.WorkQueued = 1; Device.BatteryDue = 0;
  ChargerChanged = TRUE; ChargerReport = MtkBatteryChargerCharging; ChargerSystemMv = 3950;
  ClassNotifications = 0; SnapshotCalls = 0; AcpiCalls = 0;
  BatterySampleWorkItem(TEST_WORK);
  CHECK(AcpiCalls == 1);
  CHECK(ChargerPolls == 2 && Device.ChargerState == MtkBatteryChargerCharging && Device.SystemMv == 3950);
  CHECK(SnapshotCalls == 1 && Device.StateValid && Device.BatteryTag == MTK_BATTERY_TAG + 1 &&
        ClassNotifications == 1 && Device.WorkQueued == 0 && ChargerReasonWrites == 1);
  /* Nothing changed and the battery is not due: the charger cycle only. */
  ChargerChanged = FALSE; Device.WorkQueued = 1;
  BatterySampleWorkItem(TEST_WORK);
  CHECK(ChargerPolls == 3 && SnapshotCalls == 1 && Device.WorkQueued == 0 && AcpiCalls == 1);
  Device.BatteryDue = 1; Device.WorkQueued = 1;
  BatterySampleWorkItem(TEST_WORK);
  CHECK(ChargerPolls == 4 && SnapshotCalls == 2 && Device.BatteryDue == 0);

  /* A new cap during the I/O must queue one follow-up, even if several
   * requests coalesced while the charger worker was already running. */
  Device.WorkQueued = 1;
  FollowupQueued = 0;
  InjectCooling = 1;
  BatterySampleWorkItem(TEST_WORK);
  CHECK(ChargerPolls == 5 && FollowupQueued == 1 && Device.ChargerDue && Device.WorkQueued);
  BatterySampleWorkItem(TEST_WORK);
  CHECK(ChargerPolls == 6 && FollowupQueued == 1 && !Device.ChargerDue && !Device.WorkQueued);

  /* No extra timer tick to apply a new temperature or drop a stale one. */
  Pmic.BatteryTemperatureDeciC = 605;
  Device.WorkQueued = Device.BatteryDue = 1;
  BatterySampleWorkItem(TEST_WORK);
  CHECK(LastChargerTemp == 605 && ChargerPolls == 8 && !Device.WorkQueued);
  SnapshotResult = MaliBusy;
  VoltageResult = MaliBusy;
  Device.WorkQueued = Device.BatteryDue = 1;
  BatterySampleWorkItem(TEST_WORK);
  CHECK(LastChargerTemp == -999 && Device.ConsecutiveFailures == 1 && Device.StateValid);
  SnapshotResult = VoltageResult = MaliOk;
  Pmic.BatteryTemperatureDeciC = 250;
  Device.WorkQueued = Device.BatteryDue = 1;
  BatterySampleWorkItem(TEST_WORK);
  CHECK(LastChargerTemp == 250 && !Device.ConsecutiveFailures && !Device.WorkQueued);

  /* D0 exit: stop sampling, stop the charger, save the discharge count and
   * the record, and re-anchor on the next sample. */
  Device.Core.DischargedMahTenth = 1234; Device.SavedDischarged = 0;
  Device.WorkQueued = 1; DiagWrites = 0;
  CHECK(BatteryD0Exit(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
  CHECK(Device.Active == 0 && Device.WorkQueued == 0 && TimerStops == 1 && WorkFlushes == 1 &&
        ChargerStops == 1 && Suspends == 1 && Device.Core.ReanchorOnNextSample && !Device.CacheTime100ns &&
        Device.ChargerState == MtkBatteryChargerUnknown);
  CHECK(DischargedWrites == 1 && DischargedValue == 1234 && Device.SavedDischarged == 1234 &&
        DiagWrites == 1 && MtkBatteryDiagCapture.Reason == MtkBatteryDiagD0Exit &&
        (MtkBatteryDiagCapture.Flags & MTK_BATTERY_DIAG_IN_D0) == 0);
  CHECK(!HeldState && !HeldSample && !HeldClass && OpenKeys == 0);

  /* A class query can beat the first charger poll after D0 entry. The
   * pre-sleep 3950 mV VSYS must not conceal a low live PMIC voltage. */
  Device.Active = 1;
  Pmic.BatteryVoltageMv = 3280;
  Pmic.BatteryCurrentStockUnits = -5000;
  AcState = 0;
  CHECK(BatteryReadAndUpdate(&Device, FALSE, FALSE, &After) == STATUS_SUCCESS);
  CHECK(After.Flags & MTK_BATTERY_STATE_LOW_VOLTAGE);
  CHECK(!Device.SystemMv);
  CHECK(Device.Core.ReanchorOnNextSample && !Device.CacheTime100ns);
  Pmic.BatteryVoltageMv = 3900;
  Pmic.BatteryCurrentStockUnits = 10000;
  /* The first resumed charger poll must wait for a new temperature. */
  Device.BatteryDue = 1;
  TestTime += 100000000U;
  BatterySampleWorkItem(TEST_WORK);
  CHECK(!Device.Core.ReanchorOnNextSample && Device.CacheTime100ns == TestTime);

  /* Re-reading the same charger sample must not give it a new lifetime.
   * After two normal polls the PMIC and ACST are authoritative again. */
  {
    ULONGLONG Stamp = TestTime;
    ULONG Calls = AcpiCalls;
    TestTime += 200000000U;
    CHECK(BatteryReadAndUpdate(&Device, TRUE, TRUE, &After) == STATUS_SUCCESS);
    CHECK(AcpiCalls == Calls && Device.Core.LastKnownAcTime100ns == Stamp);
    CHECK(Device.Core.AverageVoltageMv == 3950);
    TestTime++;
    Pmic.BatteryVoltageMv = 3750;
    Pmic.BatteryCurrentStockUnits = 0;
    AcStatus = STATUS_IO_TIMEOUT;
    SnapshotResult = VoltageResult = MaliBusy;
    CHECK(BatteryReadAndUpdate(&Device, FALSE, FALSE, &After) == STATUS_DEVICE_NOT_READY);
    SnapshotResult = VoltageResult = MaliOk;
    CHECK(BatteryReadAndUpdate(&Device, FALSE, FALSE, &After) == STATUS_SUCCESS);
    CHECK(AcpiCalls == Calls + 1 && !(After.PowerState & BATTERY_POWER_ON_LINE));
    CHECK(BatteryReadAndUpdate(&Device, TRUE, TRUE, &After) == STATUS_SUCCESS);
    CHECK(AcpiCalls == Calls + 2 && !(After.PowerState & BATTERY_POWER_ON_LINE));
    CHECK(Device.Core.AverageVoltageMv == 3850 && !Device.Core.LastKnownAcTime100ns);
    /* This new offline sample is reusable until the ordinary cache expires. */
    CHECK(BatteryReadAndUpdate(&Device, FALSE, FALSE, &After) == STATUS_SUCCESS);
    CHECK(AcpiCalls == Calls + 2);
    AcStatus = STATUS_SUCCESS;
    Pmic.BatteryVoltageMv = 3900;
  }

  /* If the worker was delayed, never authorize the first poll from an
   * old temperature. Refresh once even on a charger-only wake. */
  TestTime += 200000001U;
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
  CHECK(BatteryReadAndUpdate(&Device, TRUE, TRUE, &After) == STATUS_SUCCESS &&
        After.PowerState == BATTERY_POWER_ON_LINE);
  ClassNotifications = 0;
  DiagWrites = 0;
  TestTime += 100000000U;
  AcState = 0;
  CHECK(BatteryReadAndUpdate(&Device, TRUE, TRUE, &After) == STATUS_SUCCESS &&
        After.PowerState == BATTERY_DISCHARGING);
  CHECK(!Device.NotifyArmed && ClassNotifications == 1);
  CHECK(DiagWrites == 1 && MtkBatteryDiagCapture.Reason == MtkBatteryDiagPowerChanged &&
        MtkBatteryDiagCapture.AcState == MtkBatteryAcOffline &&
        MtkBatteryDiagCapture.PowerState == BATTERY_DISCHARGING);

  TestTime += 100000000U;
  AcState = 2;
  Pmic.BatteryCurrentStockUnits = 10000;
  CHECK(BatteryReadAndUpdate(&Device, TRUE, TRUE, &After) == STATUS_SUCCESS &&
        After.PowerState == (BATTERY_POWER_ON_LINE | BATTERY_CHARGING));
  CHECK(ClassNotifications == 2 && DiagWrites == 2 &&
        MtkBatteryDiagCapture.AcState == MtkBatteryAcUnknown &&
        MtkBatteryDiagCapture.PowerState == (BATTERY_POWER_ON_LINE | BATTERY_CHARGING));

  TestTime += 100000000U;
  CHECK(BatteryReadAndUpdate(&Device, TRUE, TRUE, &After) == STATUS_SUCCESS &&
        ClassNotifications == 2 && DiagWrites == 2);

  /* Getting a valid ACST result can change the record alone. */
  TestTime += 100000000U;
  AcState = 1;
  CHECK(BatteryReadAndUpdate(&Device, TRUE, TRUE, &After) == STATUS_SUCCESS &&
        ClassNotifications == 2 && DiagWrites == 3 &&
        MtkBatteryDiagCapture.AcState == MtkBatteryAcOnline);

  /* A failed write is retried at the diagnostic interval with the previous
   * write status. The battery class still sees the power change once. */
  TestTime += 100000000U;
  AcState = 0;
  DiagWriteStatus = STATUS_UNSUCCESSFUL;
  CHECK(BatteryReadAndUpdate(&Device, TRUE, TRUE, &After) == STATUS_SUCCESS &&
        ClassNotifications == 3 && DiagWrites == 3);
  DiagWriteStatus = STATUS_SUCCESS;
  TestTime += 50000000U;
  CHECK(BatteryReadAndUpdate(&Device, TRUE, TRUE, &After) == STATUS_SUCCESS && DiagWrites == 3);
  TestTime += 50000000U;
  CHECK(BatteryReadAndUpdate(&Device, TRUE, TRUE, &After) == STATUS_SUCCESS &&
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
  VoltageCalls = TemperatureCalls = CurrentCalls = LeaseCalls = 0;
  CHECK(BatteryReadAndUpdate(&Device, TRUE, TRUE, &After) == STATUS_SUCCESS && Device.StateValid);
  CHECK(After.VoltageMv == 3804 && (After.Flags & MTK_BATTERY_STATE_DEGRADED) &&
        !(After.Flags & MTK_BATTERY_STATE_TEMPERATURE_VALID) &&
        After.RateMw == MTK_BATTERY_RATE_UNKNOWN);
  CHECK(!VoltageCalls && !TemperatureCalls && !CurrentCalls && !LeaseCalls &&
        MtkBatteryDiagCapture.DegradedSamples == 1);
  SnapshotVoltageOnly = 0;
  /* A released snapshot with invalid temperature can report verified voltage. */
  ResetDevice();
  SnapshotResult = MaliInvalid;
  SnapshotTemperatureInvalid = 1;
  VoltageResult = MaliOk;
  VoltageMv = 3900;
  VoltageCalls = TemperatureCalls = CurrentCalls = LeaseCalls = 0;
  ClassNotifications = 0;
  CHECK(BatteryReadAndUpdate(&Device, TRUE, TRUE, &After) == STATUS_SUCCESS && Device.StateValid);
  CHECK(After.VoltageMv == 3900 && (After.Flags & MTK_BATTERY_STATE_DEGRADED) &&
        !(After.Flags & MTK_BATTERY_STATE_TEMPERATURE_VALID));
  CHECK(VoltageCalls == 1 && TemperatureCalls == 0 && CurrentCalls == 0 && LeaseCalls == 0);
  CHECK(MtkBatteryDiagCapture.SnapshotResult == MaliInvalid && MtkBatteryDiagCapture.DegradedSamples == 1);
  CHECK(BatteryQueryTag(&Device, &Tag) == STATUS_SUCCESS && Tag == MTK_BATTERY_TAG &&
        ClassNotifications == 1);
  CHECK(BatteryQueryInformation(&Device, Tag, BatteryTemperature, 0,
       &Value, sizeof(Value), &Returned) == STATUS_INVALID_DEVICE_REQUEST);

  /* A failed independent voltage read cannot create a battery tag. */
  ResetDevice();
  VoltageResult = MaliFault;
  ClassNotifications = 0;
  CHECK(BatteryReadAndUpdate(&Device, TRUE, TRUE, &After) == STATUS_DEVICE_HARDWARE_ERROR);
  CHECK(BatteryQueryTag(&Device, &Tag) == STATUS_NO_SUCH_DEVICE && Tag == BATTERY_TAG_INVALID &&
        !Device.StateValid && ClassNotifications == 0);
  CHECK(VoltageCalls == 2 && TemperatureCalls == 0 && CurrentCalls == 0 && LeaseCalls == 0);

  /* An unclassified invalid result or a busy lease must skip voltage entirely. */
  SnapshotTemperatureInvalid = 0;
  VoltageResult = MaliOk;
  CHECK(BatteryReadAndUpdate(&Device, TRUE, TRUE, &After) == STATUS_DEVICE_HARDWARE_ERROR &&
        !Device.StateValid && VoltageCalls == 2);
  SnapshotResult = MaliBusy;
  CHECK(BatteryReadAndUpdate(&Device, TRUE, TRUE, &After) == STATUS_DEVICE_NOT_READY &&
        !Device.StateValid && VoltageCalls == 2 && ClassNotifications == 0);
  ResetDevice();
  /* Exercise the class path with the actual CV copied from the owner. */
  SnapshotResult = MaliOk;
  Pmic.BatteryTemperatureDeciC = 250;
  Pmic.BatteryVoltageMv = 4230;
  Pmic.BatteryCurrentStockUnits = 0;
  Device.ChargerTime100ns = TestTime;
  Device.ChargerState = MtkBatteryChargerDone;
  Device.Charger.Core.Target.CvMv = 4400;
  CHECK(BatteryReadAndUpdate(&Device, TRUE, TRUE, &After) == STATUS_SUCCESS);
  CHECK(After.UiPercent < 100 && (After.Flags & MTK_BATTERY_STATE_DONE_CONFLICT));
  CHECK(After.PowerState == BATTERY_POWER_ON_LINE);
  Device.Charger.Core.Target.CvMv = 4288;
  TestTime += 100000000U;
  CHECK(BatteryReadAndUpdate(&Device, TRUE, TRUE, &After) == STATUS_SUCCESS);
  CHECK(After.StateOfCharge10000 == 10000 && !(After.Flags & MTK_BATTERY_STATE_DONE_CONFLICT));
  /* A verified unplug is published even when the gauge cannot run or
   * the work item only polls the charger. Never renew the gauge age. */
  ResetDevice();
  AcState = 1;
  AcStatus = STATUS_SUCCESS;
  SnapshotResult = MaliOk;
  Pmic.BatteryVoltageMv = 3850;
  Pmic.BatteryCurrentStockUnits = 10000;
  Device.ChargerState = MtkBatteryChargerCharging;
  Device.ChargerTime100ns = ++TestTime;
  CHECK(BatteryReadAndUpdate(&Device, TRUE, TRUE, &After) == STATUS_SUCCESS &&
        (After.PowerState & BATTERY_CHARGING) && After.RateMw > 0);
  ULONGLONG OldGaugeTime = Device.CacheTime100ns;
  ULONG OldTag = Device.BatteryTag;
  unsigned BeforeNotify = ClassNotifications;
  unsigned BeforeLease = LeaseCalls, BeforeVoltage = VoltageCalls, BeforeDiag = DiagWrites;
  SnapshotResult = MaliBusy;
  ChargerReport = MtkBatteryChargerOffline;
  ChargerChanged = TRUE;
  BatterySampleWorkItem(TEST_WORK);
  CHECK(BatteryQueryStatus(&Device, OldTag, &Status) == STATUS_SUCCESS &&
        !(Status.PowerState & (BATTERY_POWER_ON_LINE | BATTERY_CHARGING | BATTERY_DISCHARGING)) &&
        Status.Rate == BATTERY_UNKNOWN_RATE && Status.Voltage == 3850 &&
        Device.State.CurrentMa == After.CurrentMa &&
        Device.CacheTime100ns == OldGaugeTime && Device.Core.LastSampleTime100ns == OldGaugeTime &&
        ClassNotifications == BeforeNotify + 1 && Device.BatteryTag == OldTag);
  CHECK(LeaseCalls == BeforeLease && VoltageCalls == BeforeVoltage &&
        DiagWrites == BeforeDiag + 1 && MtkBatteryDiagCapture.FirstFailureResult == MaliBusy);
  CHECK(BatteryReadAndUpdate(&Device, TRUE, TRUE, &After) == STATUS_DEVICE_NOT_READY &&
        DiagWrites == BeforeDiag + 1 && LeaseCalls == BeforeLease && VoltageCalls == BeforeVoltage);

  /* ACST, not an unknown charger status or old positive current, supplies
   * the detach evidence on a gauge-only/failed-charger sample. */
  ResetDevice();
  SnapshotResult = MaliOk;
  AcState = 1;
  CHECK(BatteryReadAndUpdate(&Device, TRUE, TRUE, &After) == STATUS_SUCCESS &&
        (After.PowerState & BATTERY_CHARGING));
  BeforeNotify = ClassNotifications;
  OldGaugeTime = Device.CacheTime100ns;
  OldTag = Device.BatteryTag;
  AcStatus = STATUS_IO_TIMEOUT;
  ChargerChanged = FALSE;
  ChargerReport = MtkBatteryChargerUnknown;
  SnapshotResult = MaliOffline;
  BatterySampleWorkItem(TEST_WORK);
  CHECK((Device.State.PowerState & BATTERY_CHARGING) &&
        ClassNotifications == BeforeNotify && Device.CacheTime100ns == OldGaugeTime);
  AcStatus = STATUS_SUCCESS;
  AcState = 0;
  BatterySampleWorkItem(TEST_WORK);
  CHECK(BatteryQueryStatus(&Device, OldTag, &Status) == STATUS_SUCCESS &&
        !(Status.PowerState & (BATTERY_POWER_ON_LINE | BATTERY_CHARGING)) &&
        Status.Rate == BATTERY_UNKNOWN_RATE && Device.CacheTime100ns == OldGaugeTime &&
        ClassNotifications == BeforeNotify + 1);
  ULONGLONG OfflineEvidence = Device.ConfirmedOfflineTime100ns;
  TestTime++;
  SnapshotResult = MaliOk;
  AcStatus = STATUS_IO_TIMEOUT;
  CHECK(BatteryReadAndUpdate(&Device, TRUE, TRUE, &After) == STATUS_SUCCESS &&
        !(After.PowerState & (BATTERY_POWER_ON_LINE | BATTERY_CHARGING)) &&
        Device.Core.LastKnownAcTime100ns == OfflineEvidence);
  AcStatus = STATUS_SUCCESS;
  AcState = 1;
  CHECK(BatteryReadAndUpdate(&Device, TRUE, TRUE, &After) == STATUS_SUCCESS &&
        (After.PowerState & BATTERY_CHARGING) && !Device.ConfirmedOfflineTime100ns);

  /* A failed hive flush is retried at the normal cadence without probing. */
  ResetDevice();
  SnapshotResult = MaliBusy;
  BeforeDiag = DiagWrites;
  BeforeLease = LeaseCalls;
  FlushStatus = STATUS_UNSUCCESSFUL;
  CHECK(BatteryReadAndUpdate(&Device, TRUE, TRUE, &After) == STATUS_DEVICE_NOT_READY &&
        Device.Diag.WriteStatus == STATUS_UNSUCCESSFUL &&
        Device.DiagPending == MtkBatteryDiagFirstFailure && DiagWrites == BeforeDiag + 1);
  FlushStatus = STATUS_SUCCESS;
  CHECK(BatteryReadAndUpdate(&Device, TRUE, TRUE, &After) == STATUS_DEVICE_NOT_READY &&
        DiagWrites == BeforeDiag + 1 && !Device.StateValid);
  TestTime += MTK_BATTERY_DIAG_INTERVAL_100NS;
  CHECK(BatteryReadAndUpdate(&Device, TRUE, TRUE, &After) == STATUS_DEVICE_NOT_READY &&
        DiagWrites == BeforeDiag + 2 && !Device.DiagPending && LeaseCalls == BeforeLease &&
        MtkBatteryDiagCapture.WriteStatus == STATUS_UNSUCCESSFUL &&
        MtkBatteryDiagCapture.FirstFailureResult == MaliBusy && !Device.StateValid);

  ResetDevice();
  StopResult = STATUS_DEVICE_HARDWARE_ERROR;
  CHECK(BatteryD0Exit(TEST_DEVICE, WdfPowerDeviceD3) == StopResult);
  CHECK(!Device.Active && !HeldState && !HeldSample && OpenKeys == 0);
  CHECK(TraceValues[7] == (ULONG)StopResult && (TraceValues[8] & MTK_BATTERY_TRACE_CHARGER_STOP));
  ResetDevice();
  SnapshotResult = MaliBusy;
  unsigned PriorWrites = DiagWrites, PriorLeases = LeaseCalls, PriorVolts = VoltageCalls;
  CHECK(BatteryReadAndUpdate(&Device, TRUE, TRUE, &After) == STATUS_DEVICE_NOT_READY);
  CHECK(DiagWrites == PriorWrites + 1 && LeaseCalls == PriorLeases && VoltageCalls == PriorVolts);
  CHECK(TraceValues[0] == BatteryFailureSnapshot && TraceValues[1] == MaliBusy &&
        TraceValues[3] == BatteryFailureSnapshot && TraceValues[4] == MaliBusy);
  CHECK(TraceValues[9] == MTK_BATTERY_RESULT_NOT_RUN &&
        TraceValues[10] == MTK_BATTERY_RESULT_NOT_RUN &&
        TraceValues[11] == MTK_BATTERY_RESULT_NOT_RUN);
  CHECK(BatteryReadAndUpdate(&Device, TRUE, TRUE, &After) == STATUS_DEVICE_NOT_READY);
  CHECK(DiagWrites == PriorWrites + 1 && LeaseCalls == PriorLeases && VoltageCalls == PriorVolts);
  TestBusyTraceRecord();
  TestTripWake();
  CHECK(DebugMessages != 0 && LifecycleTraces != 0);
  return (int)Failure;
}
