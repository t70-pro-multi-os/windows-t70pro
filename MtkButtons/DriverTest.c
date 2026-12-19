/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Execute production KMDF callbacks as ARM64 PE code with OS/WDF/MMIO/PMIC
 * boundaries mocked. This is not a Windows kernel or physical-button test.
 */
#include <ntddk.h>
#include <wdf.h>
#include "../MtkSpm/PmicPrm.h"

static PVOID TestMapIoSpace(PHYSICAL_ADDRESS Address, SIZE_T Length, ULONG Protect);
static VOID TestUnmapIoSpace(PVOID Base, SIZE_T Length);
static USHORT TestReadRegisterUshort(volatile USHORT *Address);
static VOID TestWriteRegisterUshort(volatile USHORT *Address, USHORT Value);
static NTSTATUS TestGetDeviceInterfaces(LPGUID InterfaceClassGuid,
                                        PDEVICE_OBJECT PhysicalDeviceObject,
                                        ULONG Flags, PWSTR *SymbolicLinkList);
static VOID TestFreePool(PVOID Buffer);
static LONG TestInterlockedCompareExchange(volatile LONG *Target,
                                           LONG Exchange, LONG Comparand);
static LONG TestInterlockedExchange(volatile LONG *Target, LONG Value);
static LONG TestInterlockedIncrement(volatile LONG *Target);
static VOID TestZeroMemory(PVOID Buffer, SIZE_T Length);
static ULONG64 TestQueryInterruptTime(void);
static KIRQL TestGetCurrentIrql(void);
static NTSTATUS TestOpenDeviceRegistryKey(PDEVICE_OBJECT DeviceObject, ULONG KeyType,
                                          ACCESS_MASK Access, PHANDLE Key);
static NTSTATUS TestSetValueKey(HANDLE Key, PUNICODE_STRING Name, ULONG TitleIndex,
                                ULONG Type, PVOID Data, ULONG Size);
static NTSTATUS TestFlushKey(HANDLE Key);
static NTSTATUS TestClose(HANDLE Handle);
static MALI_RESULT TestPmicRead16(uint32_t Address, uint16_t *Value);
static MALI_RESULT TestPmicQueryKeyIrq(void);
static MALI_RESULT TestPmicAcquireKeyIrqLease(uint64_t *LeaseToken);
static MALI_RESULT TestPmicReleaseKeyIrqLease(uint64_t LeaseToken);
static MALI_RESULT TestPmicReadKeyIrqSnapshot(
  uint64_t LeaseToken, MTK_PMIC_KEY_IRQ_SNAPSHOT *Snapshot);
static MALI_RESULT TestPmicAckKeyIrqSnapshot(
  const MTK_PMIC_KEY_IRQ_SNAPSHOT *Snapshot);

#undef MmMapIoSpaceEx
#undef MmUnmapIoSpace
#undef READ_REGISTER_USHORT
#undef WRITE_REGISTER_USHORT
#undef IoGetDeviceInterfaces
#undef ExFreePool
#undef InterlockedCompareExchange
#undef InterlockedExchange
#undef InterlockedIncrement
#undef RtlZeroMemory
#undef KeQueryInterruptTime
#undef KeGetCurrentIrql
#define MmMapIoSpaceEx TestMapIoSpace
#define MmUnmapIoSpace TestUnmapIoSpace
#define READ_REGISTER_USHORT TestReadRegisterUshort
#define WRITE_REGISTER_USHORT TestWriteRegisterUshort
#define IoGetDeviceInterfaces TestGetDeviceInterfaces
#define ExFreePool TestFreePool
#define InterlockedCompareExchange TestInterlockedCompareExchange
#define InterlockedExchange TestInterlockedExchange
#define InterlockedIncrement TestInterlockedIncrement
#define RtlZeroMemory(Destination, Length) TestZeroMemory((Destination), (Length))
#define KeQueryInterruptTime() TestQueryInterruptTime()
#define KeGetCurrentIrql TestGetCurrentIrql
#define IoOpenDeviceRegistryKey TestOpenDeviceRegistryKey
#define ZwSetValueKey TestSetValueKey
#define ZwFlushKey TestFlushKey
#define ZwClose TestClose
static MALI_RESULT TestAccdetConfigure(uint8_t Enable,uint8_t *RestorePending);
#define MtkSpmPmicPrmConfigureAccdet TestAccdetConfigure
static MALI_RESULT TestAccdetState(uint8_t *Ab);
#define MtkSpmPmicPrmReadAccdetState TestAccdetState
static MALI_RESULT TestAccdetTrim(uint8_t *Trim);
#define MtkSpmPmicPrmReadAccdetTrim TestAccdetTrim
static MALI_RESULT TestAccdetMv(uint16_t *Mv);
#define MtkSpmPmicPrmReadAccdetMv TestAccdetMv
#define MtkSpmPmicPrmRead16 TestPmicRead16
#define MtkSpmPmicPrmQueryKeyIrq TestPmicQueryKeyIrq
#define MtkSpmPmicPrmAcquireKeyIrqLease TestPmicAcquireKeyIrqLease
#define MtkSpmPmicPrmReleaseKeyIrqLease TestPmicReleaseKeyIrqLease
#define MtkSpmPmicPrmReadKeyIrqSnapshot TestPmicReadKeyIrqSnapshot
#define MtkSpmPmicPrmAckKeyIrqSnapshot TestPmicAckKeyIrqSnapshot
/* T70DriverTrace.h (fb4be06c) prints through DbgPrintEx; keep the emulated
   run off the real kernel import, as the MtkThermal and MtkBattery tests do. */
static ULONG TestButtonsDebug(ULONG Component, ULONG Level, PCSTR Format, ...) {
  UNREFERENCED_PARAMETER(Component); UNREFERENCED_PARAMETER(Level); UNREFERENCED_PARAMETER(Format);
  return 0;
}
#define DbgPrintEx TestButtonsDebug

#include "Driver.c"

__declspec(dllexport) uint32_t MtkButtonsAssertionCount;
/* Last record the driver wrote; the test runner decodes it with the
   offline decoder to check the ARM64 layout end to end. */
__declspec(dllexport) MTK_BUTTONS_DIAG_RECORD MtkButtonsDiagCapture;

#define TEST_DEVICE ((WDFDEVICE)(ULONG_PTR)0x1001)
#define TEST_DRIVER ((WDFDRIVER)(ULONG_PTR)0x1002)
#define TEST_PINS ((WDFIOTARGET)(ULONG_PTR)0x1031)
static BOOLEAN PinsPresent, PinsOpen, PinsSwap, PinsActive;
static BOOLEAN ColdAccdet, AccdetRunning, ConfigDetach;
static ULONG ConfigStarts, ConfigStops, ConfigStopBusy;
static MALI_RESULT ConfigResult;
static ULONG PinsRefs, PinsSelections;
#define TEST_PORT ((WDFIOTARGET)(ULONG_PTR)0x1029)
static WCHAR PortPath[] = L"USB0\0";
static BOOLEAN PortPresent, PortOpen, PortRace;
static ULONG PortRefs, StateReads, StateFail;
static uint8_t PortAb;
static MTK_TYPEC_ACCESSORY_STATE PortState;
#define TEST_TARGET ((WDFIOTARGET)(ULONG_PTR)0x1003)
#define TEST_WORK ((WDFWORKITEM)(ULONG_PTR)0x1004)
#define TEST_TIMER ((WDFTIMER)(ULONG_PTR)0x1005)
#define TEST_INTERRUPT ((WDFINTERRUPT)(ULONG_PTR)0x1006)
#define TEST_LOCK ((WDFWAITLOCK)(ULONG_PTR)0x1007)
#define TEST_RAW_LIST ((WDFCMRESLIST)(ULONG_PTR)0x1101)
#define TEST_TRANSLATED_LIST ((WDFCMRESLIST)(ULONG_PTR)0x1102)
#define TEST_INIT ((PWDFDEVICE_INIT)(ULONG_PTR)0x1201)
#define TEST_PDO ((PDEVICE_OBJECT)(ULONG_PTR)0x1401)
#define TEST_KEY ((HANDLE)(ULONG_PTR)0x1501)
#define TEST_REG_BYTES 0x1000U
#define TEST_LOG 256U

#define REG(Offset) (((volatile USHORT *)mRegisterBytes)[(Offset) / sizeof(USHORT)])

static uint32_t mFailureLine;
static WDFFUNC mWdfTable[WdfFunctionTableNumEntries];
const WDFFUNC *WdfFunctions = mWdfTable;
PWDF_DRIVER_GLOBALS WdfDriverGlobals;
BOOLEAN WdfClientVersionHigherThanFramework;
ULONG WdfStructureCount;
WDF_STRUCT_INFO WdfStructures;

static BUTTONS_DEVICE mDevice;
static MTK_BUTTONS_POWER_KEY_INTERFACE PowerKey;
static UCHAR mRegisterBytes[TEST_REG_BYTES];
static CM_PARTIAL_RESOURCE_DESCRIPTOR mRawDescriptors[3];
static CM_PARTIAL_RESOURCE_DESCRIPTOR mTranslatedDescriptors[3];
static ULONG mRawCount, mTranslatedCount;
static WDF_INTERRUPT_CONFIG mInterruptConfig;
static WDF_PNPPOWER_EVENT_CALLBACKS mPnpCallbacks;
static EVT_WDF_DRIVER_DEVICE_ADD *mDeviceAdd;
static WCHAR mNotifyList[128];
static ULONG mNotifyChars;
static uint32_t mNowMs;
static KIRQL mIrql;
static BOOLEAN mLockHeld, mWorkPending, mInterruptAlive, mTimerRunning;
static BOOLEAN mKpdIgnoreWrites, mMapFailure, mInterruptNoHandle;
static NTSTATUS mDeviceCreateStatus, mLockCreateStatus, mTargetCreateStatus;
static NTSTATUS PowerKeyQueryStatus, PowerKeyPublishStatus;
static ULONG PowerKeyPublications;
static NTSTATUS mWorkCreateStatus, mTimerCreateStatus, mInterruptCreateStatus;
static ULONG mMapCalls, mUnmapCalls, mInterruptCreates, mInterruptDisables, mDpcQueues;
static ULONG mWorkEnqueues, mWorkFlushes, mTimerStarts, mTimerWaitStops;
static ULONG mKpdReads, mKpdWrites, mKpdWriteOffset[TEST_LOG], mKpdWriteValue[TEST_LOG];
static BOOLEAN mKpdReadOffsets[TEST_REG_BYTES / 2U];

/* Injection interface and inbox model (msgpiowin32, BTN0 without GpioInt
   or _DSM): power is press-only, volume toggles. */
static ULONG mInterfaceCount;       /* interfaces reported */
static NTSTATUS mInterfaceStatus;
static ULONG mInterfaceQueries, mInterfaceFrees;
static BOOLEAN mTargetOpen;
static NTSTATUS mTargetOpenStatus, mReopenStatus;
static ULONG mTargetOpens, mTargetReopens, mTargetCloses, mTargetQueryRemoveCloses;
static ULONG mWriteFailuresLeft;
static NTSTATUS mWriteFailStatus;
static ULONG mWrites, mWriteAttempts;
static UCHAR mWriteLog[TEST_LOG];
static LONGLONG mWriteTimeout[TEST_LOG];
static UCHAR mInbox[5];
static ULONG mPowerReports;

/* PMIC client model. */
static uint16_t mTopStatus;
static MALI_RESULT mRead16Status;
static ULONG mRead16Calls;
static MALI_RESULT mQueryStatus, mAcquireStatus, mReleaseStatus, mSnapshotStatus;
static MALI_RESULT mAckStatus;
static ULONG mQueries, mAcquires, mReleases, mSnapshotReads, mAcks;
static uint64_t mToken, mGeneration;
static uint16_t mGroupStatus;
static BOOLEAN mLeaseHeld, mClientSnapshotValid;
static MTK_PMIC_KEY_IRQ_SNAPSHOT mClientSnapshot;
static BOOLEAN mInterruptDuringPmicRead, mD0ExitDuringWrite;

/* Registry model. */
static NTSTATUS mRegOpenStatus, mRegSetStatus;
static ULONG mRegOpens, mRegSets, mRegFlushes, mRegCloses;
static MTK_BUTTONS_DIAG_RECORD mLastRecord;

#define CHECK(Condition) do { \
  ++MtkButtonsAssertionCount; \
  if (!(Condition) && mFailureLine == 0) mFailureLine = (uint32_t)__LINE__; \
} while (0)

static VOID TestZeroMemory(PVOID Buffer, SIZE_T Length) {
  volatile UCHAR *Bytes = (volatile UCHAR *)Buffer;
  SIZE_T Index;
  for (Index = 0; Index < Length; ++Index) Bytes[Index] = 0;
}

static VOID TestCopyBytes(PVOID Destination, const VOID *Source, SIZE_T Length) {
  volatile UCHAR *To = (volatile UCHAR *)Destination;
  const volatile UCHAR *From = (const volatile UCHAR *)Source;
  SIZE_T Index;
  for (Index = 0; Index < Length; ++Index) To[Index] = From[Index];
}

static ULONG64 TestQueryInterruptTime(void) { return (ULONG64)mNowMs * 10000ULL; }
static KIRQL TestGetCurrentIrql(void) { return mIrql; }

static LONG TestInterlockedCompareExchange(volatile LONG *Target, LONG Exchange,
                                           LONG Comparand) {
  LONG Old = *Target;
  if (Old == Comparand) *Target = Exchange;
  return Old;
}

static LONG TestInterlockedExchange(volatile LONG *Target, LONG Value) {
  LONG Old = *Target;
  *Target = Value;
  return Old;
}

static LONG TestInterlockedIncrement(volatile LONG *Target) {
  *Target = *Target + 1;
  return *Target;
}

/* ---- WDF ---------------------------------------------------------------- */

static NTSTATUS TestDriverCreate(PWDF_DRIVER_GLOBALS Globals, PDRIVER_OBJECT DriverObject,
                                 PCUNICODE_STRING RegistryPath,
                                 PWDF_OBJECT_ATTRIBUTES Attributes,
                                 PWDF_DRIVER_CONFIG Config, WDFDRIVER *Driver) {
  UNREFERENCED_PARAMETER(Globals);
  CHECK(DriverObject == (PDRIVER_OBJECT)(ULONG_PTR)0x1301);
  CHECK(RegistryPath == (PCUNICODE_STRING)(ULONG_PTR)0x1302);
  CHECK(Attributes == WDF_NO_OBJECT_ATTRIBUTES);
  CHECK(Config != NULL && Config->EvtDriverDeviceAdd == ButtonsDeviceAdd);
  if (Driver != NULL) *Driver = TEST_DRIVER;
  mDeviceAdd = Config != NULL ? Config->EvtDriverDeviceAdd : NULL;
  return STATUS_SUCCESS;
}

static VOID TestSetPnpCallbacks(PWDF_DRIVER_GLOBALS Globals, PWDFDEVICE_INIT Init,
                                PWDF_PNPPOWER_EVENT_CALLBACKS Callbacks) {
  UNREFERENCED_PARAMETER(Globals);
  CHECK(Init == TEST_INIT && Callbacks != NULL);
  if (Callbacks != NULL) mPnpCallbacks = *Callbacks;
}

static NTSTATUS TestDeviceCreate(PWDF_DRIVER_GLOBALS Globals, PWDFDEVICE_INIT *Init,
                                 PWDF_OBJECT_ATTRIBUTES Attributes, WDFDEVICE *Device) {
  UNREFERENCED_PARAMETER(Globals);
  CHECK(Init != NULL && *Init == TEST_INIT && Attributes != NULL &&
        Attributes->SynchronizationScope == WdfSynchronizationScopeNone);
  if (!NT_SUCCESS(mDeviceCreateStatus)) return mDeviceCreateStatus;
  TestZeroMemory(&mDevice, sizeof(mDevice));
  if (Init != NULL) *Init = NULL;
  if (Device != NULL) *Device = TEST_DEVICE;
  return STATUS_SUCCESS;
}

static PVOID TestGetContext(PWDF_DRIVER_GLOBALS Globals, WDFOBJECT Object,
                            PCWDF_OBJECT_CONTEXT_TYPE_INFO TypeInfo) {
  UNREFERENCED_PARAMETER(Globals);
  UNREFERENCED_PARAMETER(TypeInfo);
  CHECK(Object == TEST_DEVICE);
  return &mDevice;
}

static NTSTATUS TestLockCreate(PWDF_DRIVER_GLOBALS Globals,
                               PWDF_OBJECT_ATTRIBUTES Attributes, WDFWAITLOCK *Lock) {
  UNREFERENCED_PARAMETER(Globals);
  CHECK(Attributes != NULL && Attributes->ParentObject == TEST_DEVICE && Lock != NULL);
  if (NT_SUCCESS(mLockCreateStatus) && Lock != NULL) *Lock = TEST_LOCK;
  return mLockCreateStatus;
}

static NTSTATUS TestLockAcquire(PWDF_DRIVER_GLOBALS Globals, WDFWAITLOCK Lock,
                                PLONGLONG Timeout) {
  UNREFERENCED_PARAMETER(Globals);
  CHECK(Lock == TEST_LOCK && mIrql == PASSIVE_LEVEL);
  if (Timeout != NULL) {
    CHECK(*Timeout == 0);
    if (mLockHeld) return STATUS_TIMEOUT;
  } else {
    CHECK(!mLockHeld);
  }
  mLockHeld = TRUE;
  return STATUS_SUCCESS;
}

static VOID TestLockRelease(PWDF_DRIVER_GLOBALS Globals, WDFWAITLOCK Lock) {
  UNREFERENCED_PARAMETER(Globals);
  CHECK(Lock == TEST_LOCK && mLockHeld);
  mLockHeld = FALSE;
}

static NTSTATUS TestTargetCreate(PWDF_DRIVER_GLOBALS Globals, WDFDEVICE Device,
                                 PWDF_OBJECT_ATTRIBUTES Attributes, WDFIOTARGET *Target) {
  UNREFERENCED_PARAMETER(Globals);
  CHECK(Device == TEST_DEVICE && Attributes != NULL &&
        Attributes->ParentObject == TEST_DEVICE);
  if (NT_SUCCESS(mTargetCreateStatus) && Target != NULL) *Target = Target==&mDevice.PinsTarget ? TEST_PINS : mDevice.Target ? TEST_PORT : TEST_TARGET;
  return mTargetCreateStatus;
}

static NTSTATUS TestWorkCreate(PWDF_DRIVER_GLOBALS Globals, PWDF_WORKITEM_CONFIG Config,
                               PWDF_OBJECT_ATTRIBUTES Attributes, WDFWORKITEM *Work) {
  UNREFERENCED_PARAMETER(Globals);
  CHECK(Config != NULL && Config->EvtWorkItemFunc == ButtonsWork &&
        Config->AutomaticSerialization == FALSE);
  CHECK(Attributes != NULL && Attributes->ParentObject == TEST_DEVICE);
  if (NT_SUCCESS(mWorkCreateStatus) && Work != NULL) *Work = TEST_WORK;
  return mWorkCreateStatus;
}

static NTSTATUS TestTimerCreate(PWDF_DRIVER_GLOBALS Globals, PWDF_TIMER_CONFIG Config,
                                PWDF_OBJECT_ATTRIBUTES Attributes, WDFTIMER *Timer) {
  UNREFERENCED_PARAMETER(Globals);
  CHECK(Config != NULL && Config->EvtTimerFunc == ButtonsTimer &&
        Config->Period == BUTTONS_POLL_MS && Config->AutomaticSerialization == FALSE);
  CHECK(Attributes != NULL && Attributes->ParentObject == TEST_DEVICE);
  if (NT_SUCCESS(mTimerCreateStatus) && Timer != NULL) *Timer = TEST_TIMER;
  return mTimerCreateStatus;
}

static NTSTATUS TestInterruptCreate(PWDF_DRIVER_GLOBALS Globals, WDFDEVICE Device,
                                    PWDF_INTERRUPT_CONFIG Config,
                                    PWDF_OBJECT_ATTRIBUTES Attributes,
                                    WDFINTERRUPT *Interrupt) {
  UNREFERENCED_PARAMETER(Globals);
  CHECK(Device == TEST_DEVICE && Config != NULL && Attributes == NULL);
  CHECK(Config != NULL && !Config->PassiveHandling && !Config->AutomaticSerialization &&
        !Config->CanWakeDevice && Config->EvtInterruptIsr == ButtonsInterruptIsr &&
        Config->EvtInterruptDpc == ButtonsInterruptDpc &&
        Config->EvtInterruptEnable == NULL && Config->EvtInterruptDisable == NULL &&
        Config->EvtInterruptWorkItem == NULL);
  CHECK(!mInterruptAlive);
  ++mInterruptCreates;
  if (Config != NULL) mInterruptConfig = *Config;
  if (NT_SUCCESS(mInterruptCreateStatus) && Interrupt != NULL && !mInterruptNoHandle) {
    *Interrupt = TEST_INTERRUPT;
    mInterruptAlive = TRUE;
  }
  return mInterruptCreateStatus;
}

static VOID TestInterruptGetInfo(PWDF_DRIVER_GLOBALS Globals, WDFINTERRUPT Interrupt,
                                 PWDF_INTERRUPT_INFO Info) {
  UNREFERENCED_PARAMETER(Globals);
  CHECK(mInterruptAlive && Interrupt == TEST_INTERRUPT && Info != NULL);
  if (Info == NULL) return;
  Info->Vector = mInterruptConfig.InterruptTranslated != NULL
               ? mInterruptConfig.InterruptTranslated->u.Interrupt.Vector : 0;
  Info->Mode = Latched;
  Info->Polarity = WdfInterruptPolarityUnknown;
  Info->ShareDisposition = CmResourceShareDeviceExclusive;
}

static BOOLEAN TestQueueDpc(PWDF_DRIVER_GLOBALS Globals, WDFINTERRUPT Interrupt) {
  UNREFERENCED_PARAMETER(Globals);
  CHECK(mInterruptAlive && Interrupt == TEST_INTERRUPT);
  ++mDpcQueues;
  return TRUE;
}

static WDFDEVICE TestInterruptGetDevice(PWDF_DRIVER_GLOBALS Globals,
                                        WDFINTERRUPT Interrupt) {
  UNREFERENCED_PARAMETER(Globals);
  CHECK(mInterruptAlive && Interrupt == TEST_INTERRUPT);
  return TEST_DEVICE;
}

static VOID TestInterruptDisable(PWDF_DRIVER_GLOBALS Globals, WDFINTERRUPT Interrupt) {
  UNREFERENCED_PARAMETER(Globals);
  CHECK(mInterruptAlive && Interrupt == TEST_INTERRUPT && mIrql == PASSIVE_LEVEL);
  ++mInterruptDisables;
}

static WDFOBJECT TestWorkParent(PWDF_DRIVER_GLOBALS Globals, WDFWORKITEM Work) {
  UNREFERENCED_PARAMETER(Globals);
  CHECK(Work == TEST_WORK);
  return TEST_DEVICE;
}

static WDFOBJECT TestTimerParent(PWDF_DRIVER_GLOBALS Globals, WDFTIMER Timer) {
  UNREFERENCED_PARAMETER(Globals);
  CHECK(Timer == TEST_TIMER);
  return TEST_DEVICE;
}

static ULONG TestResourceCount(PWDF_DRIVER_GLOBALS Globals, WDFCMRESLIST List) {
  UNREFERENCED_PARAMETER(Globals);
  if (List == TEST_RAW_LIST) return mRawCount;
  if (List == TEST_TRANSLATED_LIST) return mTranslatedCount;
  CHECK(FALSE);
  return 0;
}

static PCM_PARTIAL_RESOURCE_DESCRIPTOR TestResource(PWDF_DRIVER_GLOBALS Globals,
                                                    WDFCMRESLIST List, ULONG Index) {
  UNREFERENCED_PARAMETER(Globals);
  if (List == TEST_RAW_LIST && Index < mRawCount) return &mRawDescriptors[Index];
  if (List == TEST_TRANSLATED_LIST && Index < mTranslatedCount)
    return &mTranslatedDescriptors[Index];
  CHECK(FALSE);
  return NULL;
}

static VOID TestWorkEnqueue(PWDF_DRIVER_GLOBALS Globals, WDFWORKITEM Work) {
  UNREFERENCED_PARAMETER(Globals);
  CHECK(Work == TEST_WORK && !mWorkPending);
  ++mWorkEnqueues;
  mWorkPending = TRUE;
}

static void RunPendingWork(void) {
  ULONG Rounds = 0;
  KIRQL Saved = mIrql;
  while (mWorkPending && Rounds++ < 16U) {
    mWorkPending = FALSE;
    mIrql = PASSIVE_LEVEL;
    ButtonsWork(TEST_WORK);
    CHECK(!mLockHeld);
  }
  mIrql = Saved;
}

static VOID TestWorkFlush(PWDF_DRIVER_GLOBALS Globals, WDFWORKITEM Work) {
  UNREFERENCED_PARAMETER(Globals);
  CHECK(Work == TEST_WORK && !mLockHeld);
  ++mWorkFlushes;
  RunPendingWork();
}

static VOID TestTimerStart(PWDF_DRIVER_GLOBALS Globals, WDFTIMER Timer,
                           LARGE_INTEGER DueTime) {
  UNREFERENCED_PARAMETER(Globals);
  CHECK(Timer == TEST_TIMER && DueTime.QuadPart == -(LONGLONG)BUTTONS_POLL_MS * 10000LL);
  ++mTimerStarts;
  mTimerRunning = TRUE;
}

static BOOLEAN TestTimerStop(PWDF_DRIVER_GLOBALS Globals, WDFTIMER Timer, BOOLEAN Wait) {
  UNREFERENCED_PARAMETER(Globals);
  CHECK(Timer == TEST_TIMER && Wait == TRUE && !mLockHeld);
  ++mTimerWaitStops;
  mTimerRunning = FALSE;
  return TRUE;
}

static NTSTATUS TestTargetOpen(PWDF_DRIVER_GLOBALS Globals, WDFIOTARGET Target,
                               PWDF_IO_TARGET_OPEN_PARAMS Open) {
  UNREFERENCED_PARAMETER(Globals);
  if (Target == TEST_PINS) {
    CHECK(!PinsOpen && Open->DesiredAccess==FILE_READ_ATTRIBUTES);
    PinsOpen=TRUE;
    return STATUS_SUCCESS;
  }
  if (Target == TEST_PORT) {
    CHECK(!PortOpen && Open->DesiredAccess==FILE_READ_ATTRIBUTES &&
          Open->EvtIoTargetQueryRemove==ButtonsPortQueryRemove && Open->EvtIoTargetRemoveComplete==ButtonsPortRemoved);
    PortOpen=TRUE;
    return STATUS_SUCCESS;
  }
  CHECK(Target == TEST_TARGET && Open != NULL && !mTargetOpen);
  if (Open == NULL) return STATUS_INVALID_PARAMETER;
  if (Open->Type == WdfIoTargetOpenReopen) {
    ++mTargetReopens;
    if (NT_SUCCESS(mReopenStatus)) mTargetOpen = TRUE;
    return mReopenStatus;
  }
  CHECK(Open->Type == WdfIoTargetOpenByName && Open->DesiredAccess == FILE_WRITE_DATA &&
        Open->ShareAccess == 0 && Open->FileAttributes == FILE_ATTRIBUTE_NORMAL &&
        Open->EvtIoTargetQueryRemove == ButtonsTargetQueryRemove &&
        Open->EvtIoTargetRemoveCanceled == ButtonsTargetRemoveCanceled &&
        Open->EvtIoTargetRemoveComplete == ButtonsTargetRemoveComplete);
  CHECK(Open->TargetDeviceName.Buffer == mNotifyList &&
        Open->TargetDeviceName.Length == mNotifyChars * sizeof(WCHAR));
  ++mTargetOpens;
  if (NT_SUCCESS(mTargetOpenStatus)) mTargetOpen = TRUE;
  return mTargetOpenStatus;
}

static VOID TestTargetClose(PWDF_DRIVER_GLOBALS Globals, WDFIOTARGET Target) {
  UNREFERENCED_PARAMETER(Globals);
  if (Target==TEST_PINS) { CHECK(!PinsRefs && !PinsActive); PinsOpen=FALSE; return; }
  if (Target==TEST_PORT) { CHECK(!PortRefs); PortOpen=FALSE; return; }
  CHECK(Target == TEST_TARGET);
  ++mTargetCloses;
  mTargetOpen = FALSE;
}

static VOID TestTargetCloseForQueryRemove(PWDF_DRIVER_GLOBALS Globals, WDFIOTARGET Target) {
  UNREFERENCED_PARAMETER(Globals);
  if (Target==TEST_PINS) { CHECK(!PinsRefs && PinsOpen); PinsOpen=FALSE; return; }
  if (Target==TEST_PORT) { CHECK(!PortRefs && PortOpen); PortOpen=FALSE; return; }
  CHECK(Target == TEST_TARGET && mTargetOpen);
  ++mTargetQueryRemoveCloses;
  mTargetOpen = FALSE;
}

static WDFDEVICE TestTargetGetDevice(PWDF_DRIVER_GLOBALS Globals, WDFIOTARGET Target) {
  UNREFERENCED_PARAMETER(Globals);
  CHECK(Target == TEST_TARGET || Target==TEST_PORT || Target==TEST_PINS);
  return TEST_DEVICE;
}

static PDEVICE_OBJECT TestGetPdo(PWDF_DRIVER_GLOBALS Globals, WDFDEVICE Device) {
  UNREFERENCED_PARAMETER(Globals);
  CHECK(Device == TEST_DEVICE);
  return TEST_PDO;
}

static NTSTATUS TestTargetWrite(PWDF_DRIVER_GLOBALS Globals, WDFIOTARGET Target,
                                WDFREQUEST Request, PWDF_MEMORY_DESCRIPTOR Buffer,
                                PLONGLONG DeviceOffset, PWDF_REQUEST_SEND_OPTIONS Options,
                                PULONG_PTR BytesWritten) {
  UCHAR Button;
  UNREFERENCED_PARAMETER(Globals);
  CHECK(Target == TEST_TARGET && Request == NULL && DeviceOffset == NULL && mTargetOpen);
  CHECK(mLockHeld && mIrql == PASSIVE_LEVEL);
  CHECK(Options != NULL && (Options->Flags & WDF_REQUEST_SEND_OPTION_TIMEOUT) != 0 &&
        Options->Timeout < 0);
  if (BytesWritten != NULL) *BytesWritten = 0;
  ++mWriteAttempts;
  /* msgpiowin32 EvtIoWrite: exactly one byte, value below 5. */
  if (Buffer == NULL || Buffer->Type != WdfMemoryDescriptorTypeBuffer ||
      Buffer->u.BufferType.Buffer == NULL || Buffer->u.BufferType.Length != 1U) {
    CHECK(FALSE);
    return (NTSTATUS)0xC0000206L;
  }
  Button = *(const UCHAR *)Buffer->u.BufferType.Buffer;
  if (Button >= 5U) {
    CHECK(FALSE);
    return STATUS_INVALID_PARAMETER;
  }
  if (mD0ExitDuringWrite) {
    /* D0ExitPreInterruptsDisabled on another thread: Active is cleared and
       it waits on the lock until this pass ends. */
    mD0ExitDuringWrite = FALSE;
    mDevice.Active = 0;
  }
  if (mWriteFailuresLeft != 0) {
    --mWriteFailuresLeft;
    return mWriteFailStatus;
  }
  if (mWrites < TEST_LOG) {
    mWriteLog[mWrites] = Button;
    mWriteTimeout[mWrites] = Options != NULL ? Options->Timeout : 0;
  }
  ++mWrites;
  if (Button == MtkButtonPower) ++mPowerReports;
  else mInbox[Button] ^= 1U;
  if (BytesWritten != NULL) *BytesWritten = 1;
  return STATUS_SUCCESS;
}

/* ---- Kernel, MMIO, registry -------------------------------------------- */

static PVOID TestMapIoSpace(PHYSICAL_ADDRESS Address, SIZE_T Length, ULONG Protect) {
  ++mMapCalls;
  CHECK(Address.QuadPart == BUTTONS_KPD_PHYSICAL && Length == BUTTONS_KPD_LENGTH &&
        Protect == ((mDevice.KpdWritable ? PAGE_READWRITE : PAGE_READONLY) | PAGE_NOCACHE));
  return mMapFailure ? NULL : mRegisterBytes;
}

static VOID TestUnmapIoSpace(PVOID Base, SIZE_T Length) {
  CHECK(Base == mRegisterBytes && Length == BUTTONS_KPD_LENGTH);
  ++mUnmapCalls;
}

static ULONG RegOffset(volatile USHORT *Address) {
  ULONG_PTR Base = (ULONG_PTR)mRegisterBytes, Current = (ULONG_PTR)Address;
  CHECK(Current >= Base && Current + sizeof(USHORT) <= Base + sizeof(mRegisterBytes) &&
        ((Current - Base) & 1U) == 0);
  if (Current < Base || Current + sizeof(USHORT) > Base + sizeof(mRegisterBytes)) return 0;
  return (ULONG)(Current - Base);
}

static BOOLEAN mTapDuringRead;
static void Interrupt(void);
static void SetKeys(uint8_t Pressed);

static USHORT TestReadRegisterUshort(volatile USHORT *Address) {
  ULONG Offset = RegOffset(Address);
  /* The stock driver never reads KP_STA; only MEM1-5, DEBOUNCE, SEL, EN. */
  CHECK(Offset == 0x04U || Offset == 0x08U || Offset == 0x0cU || Offset == 0x10U ||
        Offset == 0x14U || Offset == 0x18U || Offset == 0x20U || Offset == 0x24U);
  CHECK(mDevice.Registers == mRegisterBytes);
  if (mIrql == HIGH_LEVEL) {
    CHECK(mDevice.Active && mInterruptAlive && Offset >= 4U && Offset <= 0x14U && !(Offset & 3U));
  } else {
    CHECK(mLockHeld && mIrql == PASSIVE_LEVEL);
  }
  mKpdReadOffsets[Offset / 2U] = TRUE;
  ++mKpdReads;
  if (mTapDuringRead && mIrql == PASSIVE_LEVEL && Offset == 0x08U) {
    mTapDuringRead = FALSE;
    SetKeys(MTK_BUTTON_STATE_VOLUME_DOWN);
    Interrupt();
    mNowMs += 50;
    SetKeys(0);
    Interrupt();
  }
  return REG(Offset);
}

/* Only KP_DEBOUNCE = 1024 and KP_EN = 1 are written, as by the stock probe. */
static VOID TestWriteRegisterUshort(volatile USHORT *Address, USHORT Value) {
  ULONG Offset = RegOffset(Address);
  CHECK((Offset == 0x18U && Value == 1024U) || (Offset == 0x24U && Value == 1U));
  CHECK(mLockHeld && mIrql == PASSIVE_LEVEL);
  if (mKpdWrites < TEST_LOG) {
    mKpdWriteOffset[mKpdWrites] = Offset;
    mKpdWriteValue[mKpdWrites] = Value;
  }
  ++mKpdWrites;
  if (!mKpdIgnoreWrites) REG(Offset) = Value;
}

static NTSTATUS TestGetDeviceInterfaces(LPGUID Guid, PDEVICE_OBJECT Physical,
                                        ULONG Flags, PWSTR *List) {
  static const WCHAR Name[] = L"\\??\\GPIOBUTTONS#BTN0";
  static const UCHAR Data4[8] = { 0x9f, 0xc5, 0xa2, 0x6c, 0x7f, 0xd1, 0xdf, 0x4a };
  ULONG Index, Position = 0, Entry;
  if (Guid && Guid->Data1==0x14380749) {
    *List=PinsPresent?PortPath:NULL;
    return PinsPresent?STATUS_SUCCESS:STATUS_NOT_FOUND;
  }
  if (Guid && Guid->Data1==0x0fe983f9) {
    *List=PortPresent?PortPath:NULL;
    return PortPresent?STATUS_SUCCESS:STATUS_NOT_FOUND;
  }
  CHECK(Guid != NULL && Guid->Data1 == 0x30ebfbf8U && Guid->Data2 == 0xdf5fU &&
        Guid->Data3 == 0x4d4dU && Physical == NULL && Flags == 0 && List != NULL);
  for (Index = 0; Guid != NULL && Index < 8U; ++Index) CHECK(Guid->Data4[Index] == Data4[Index]);
  CHECK(mIrql == PASSIVE_LEVEL);
  ++mInterfaceQueries;
  if (List == NULL) return STATUS_INVALID_PARAMETER;
  *List = NULL;
  if (!NT_SUCCESS(mInterfaceStatus)) return mInterfaceStatus;
  TestZeroMemory(mNotifyList, sizeof(mNotifyList));
  mNotifyChars = RTL_NUMBER_OF(Name) - 1U;
  /* An empty list (just the terminator) when nothing is registered. */
  for (Entry = 0; Entry < mInterfaceCount; ++Entry) {
    for (Index = 0; Index < mNotifyChars; ++Index) mNotifyList[Position++] = Name[Index];
    mNotifyList[Position - 1U] = (WCHAR)(L'0' + Entry);
    mNotifyList[Position++] = L'\0';
  }
  mNotifyList[Position] = L'\0';
  *List = mNotifyList;
  return STATUS_SUCCESS;
}

static VOID TestFreePool(PVOID Buffer) {
  if (Buffer==PortPath) return;
  CHECK(Buffer == mNotifyList);
  ++mInterfaceFrees;
}

static NTSTATUS TestOpenDeviceRegistryKey(PDEVICE_OBJECT DeviceObject, ULONG KeyType,
                                          ACCESS_MASK Access, PHANDLE Key) {
  CHECK(DeviceObject == TEST_PDO && KeyType == PLUGPLAY_REGKEY_DEVICE &&
        Access == KEY_SET_VALUE && Key != NULL && mIrql == PASSIVE_LEVEL && mLockHeld);
  ++mRegOpens;
  if (!NT_SUCCESS(mRegOpenStatus)) return mRegOpenStatus;
  if (Key != NULL) *Key = TEST_KEY;
  return STATUS_SUCCESS;
}

static NTSTATUS TestSetValueKey(HANDLE Key, PUNICODE_STRING Name, ULONG TitleIndex,
                                ULONG Type, PVOID Data, ULONG Size) {
  static const WCHAR Expected[] = L"MtkButtonsDiag";
  ULONG Index;
  CHECK(Key == TEST_KEY && Name != NULL && TitleIndex == 0 && Type == REG_BINARY &&
        Data != NULL && Size == sizeof(MTK_BUTTONS_DIAG_RECORD) && mIrql == PASSIVE_LEVEL);
  CHECK(Name != NULL && Name->Length == sizeof(Expected) - sizeof(WCHAR) &&
        Name->MaximumLength >= Name->Length);
  for (Index = 0; Name != NULL && Index < RTL_NUMBER_OF(Expected) - 1U; ++Index) {
    CHECK(Name->Buffer[Index] == Expected[Index]);
  }
  ++mRegSets;
  if (Data != NULL && Size == sizeof(mLastRecord)) {
    TestCopyBytes(&mLastRecord, Data, Size);
    TestCopyBytes(&MtkButtonsDiagCapture, Data, Size);
  }
  return mRegSetStatus;
}

static NTSTATUS TestFlushKey(HANDLE Key) {
  CHECK(Key == TEST_KEY);
  ++mRegFlushes;
  return STATUS_SUCCESS;
}

static NTSTATUS TestClose(HANDLE Handle) {
  CHECK(Handle == TEST_KEY);
  ++mRegCloses;
  return STATUS_SUCCESS;
}

/* ---- PMIC client ------------------------------------------------------- */

static MALI_RESULT TestPmicRead16(uint32_t Address, uint16_t *Value) {
  CHECK(Address == 0x28U && Value != NULL && mLockHeld);
  ++mRead16Calls;
  if (mInterruptDuringPmicRead) {
    mInterruptDuringPmicRead = FALSE;
    Interrupt();
  }
  if (mRead16Status == MaliOk && Value != NULL) *Value = mTopStatus;
  return mRead16Status;
}

static MALI_RESULT TestPmicQueryKeyIrq(void) {
  ++mQueries;
  return mQueryStatus;
}

static MALI_RESULT TestPmicAcquireKeyIrqLease(uint64_t *LeaseToken) {
  CHECK(LeaseToken != NULL && !mLeaseHeld);
  ++mAcquires;
  if (mAcquireStatus != MaliOk) return mAcquireStatus;
  mLeaseHeld = TRUE;
  if (LeaseToken != NULL) *LeaseToken = mToken;
  return MaliOk;
}

static MALI_RESULT TestPmicReleaseKeyIrqLease(uint64_t LeaseToken) {
  CHECK(LeaseToken == mToken && mLeaseHeld);
  /* The client refuses to release while a snapshot is outstanding. */
  CHECK(!mClientSnapshotValid);
  ++mReleases;
  if (mReleaseStatus == MaliOk) mLeaseHeld = FALSE;
  return mReleaseStatus;
}

static MALI_RESULT TestPmicReadKeyIrqSnapshot(uint64_t LeaseToken,
                                              MTK_PMIC_KEY_IRQ_SNAPSHOT *Snapshot) {
  CHECK(LeaseToken == mToken && mLeaseHeld && Snapshot != NULL);
  ++mSnapshotReads;
  if (mClientSnapshotValid) return MaliBusy;
  if (mSnapshotStatus != MaliOk) return mSnapshotStatus;
  mClientSnapshot.Generation = ++mGeneration;
  mClientSnapshot.GroupStatus = mGroupStatus;
  mClientSnapshot.TopStatus = mTopStatus;
  mClientSnapshotValid = TRUE;
  if (Snapshot != NULL) *Snapshot = mClientSnapshot;
  return MaliOk;
}

static MALI_RESULT TestPmicAckKeyIrqSnapshot(const MTK_PMIC_KEY_IRQ_SNAPSHOT *Snapshot) {
  CHECK(Snapshot != NULL && mClientSnapshotValid &&
        Snapshot->Generation == mClientSnapshot.Generation &&
        Snapshot->GroupStatus == mClientSnapshot.GroupStatus &&
        Snapshot->TopStatus == mClientSnapshot.TopStatus);
  ++mAcks;
  if (mAckStatus == MaliInvalid) {
    mClientSnapshotValid = FALSE;
    return MaliInvalid;
  }
  if (mAckStatus != MaliOk) return mAckStatus;
  /* Broker: other PSC causes pending means the shared register is left alone. */
  if ((mGroupStatus & ~MTK_BUTTON_POWER_EVENT_MASK) != 0) return MaliBusy;
  mGroupStatus &= (uint16_t)~(mClientSnapshot.GroupStatus & MTK_BUTTON_POWER_EVENT_MASK);
  mClientSnapshotValid = FALSE;
  return MaliOk;
}

static unsigned MediaCreates, MediaStarts, MediaDeletes, MediaAccepted, MediaAttempts;
static BOOLEAN FailMediaCreate, FailMediaStart, FailMediaSubmit;
static UCHAR MediaReports[32];
#define TEST_MEDIA ((VHFHANDLE)(ULONG_PTR)0x8123)
NTSTATUS VhfCreate(PVHF_CONFIG Config, VHFHANDLE *Handle) {
  static const UCHAR Expected[] = {
    5,12,9,1,0xa1,1,0x85,1,0x15,0,0x25,1,0x75,1,0x95,1,
    9,0xcd,0x81,2,0x95,7,0x81,3,0xc0
  };
  CHECK(mIrql==PASSIVE_LEVEL && Config->DeviceObject==TEST_PDO &&
        Config->ReportDescriptorLength==sizeof(Expected) && !Config->EvtVhfReadyForNextReadReport);
  for (unsigned I=0; I<sizeof(Expected); I++) CHECK(Config->ReportDescriptor[I]==Expected[I]);
  ++MediaCreates;
  if (FailMediaCreate) return STATUS_NOT_SUPPORTED;
  *Handle=TEST_MEDIA;
  return STATUS_SUCCESS;
}
NTSTATUS VhfStart(VHFHANDLE Handle) {
  CHECK(Handle==TEST_MEDIA && mIrql==PASSIVE_LEVEL);
  ++MediaStarts;
  return FailMediaStart ? STATUS_DEVICE_NOT_READY : STATUS_SUCCESS;
}
VOID VhfDelete(VHFHANDLE Handle, BOOLEAN Wait) {
  CHECK(Handle==TEST_MEDIA && Wait && mIrql==PASSIVE_LEVEL);
  ++MediaDeletes;
}
NTSTATUS VhfReadReportSubmit(VHFHANDLE Handle, PHID_XFER_PACKET Packet) {
  CHECK(Handle==TEST_MEDIA && mLockHeld && mIrql==PASSIVE_LEVEL);
  CHECK(Packet && Packet->reportId==1 && Packet->reportBufferLen==2 &&
        Packet->reportBuffer[0]==1 && Packet->reportBuffer[1]<=1);
  ++MediaAttempts;
  if (FailMediaSubmit) return STATUS_UNSUCCESSFUL;
  CHECK(MediaAccepted<sizeof(MediaReports));
  if (MediaAccepted<sizeof(MediaReports)) MediaReports[MediaAccepted++]=Packet->reportBuffer[1];
  return STATUS_SUCCESS;
}

static MTK_HEADSET_KEYS_INTERFACE Headset;
static MTK_HEADSET_ROUTE_INTERFACE HeadsetRoute;
static MTK_HEADSET_ROUTE_NOTIFY_INTERFACE HeadsetRouteNotify;
static NTSTATUS HeadsetQueryStatus, HeadsetRouteQueryStatus;
static NTSTATUS HeadsetRouteNotifyQueryStatus;
static unsigned HeadsetPublications, HeadsetRoutePublications, HeadsetRefs;
static ULONG HeadsetRouteNotifyCount;
static MTK_HEADSET_ROUTE_STATE HeadsetRouteNotifyStates[16];
static VOID NTAPI TestHeadsetRouteChanged(
    PVOID Context,const MTK_HEADSET_ROUTE_STATE *State) {
  CHECK(Context==&HeadsetRouteNotifyCount && mLockHeld && mIrql==PASSIVE_LEVEL);
  CHECK(State && State->Size==sizeof(*State) && State->Sequence && !State->Reserved);
  if (State && HeadsetRouteNotifyCount<RTL_NUMBER_OF(HeadsetRouteNotifyStates))
    HeadsetRouteNotifyStates[HeadsetRouteNotifyCount]=*State;
  ++HeadsetRouteNotifyCount;
}
static VOID PortRef(PVOID C) { CHECK(C==&PortState); ++PortRefs; }
static VOID PortDeref(PVOID C) { CHECK(C==&PortState && PortRefs==1); --PortRefs; }
static NTSTATUS NTAPI PortQuery(PVOID C, MTK_TYPEC_ACCESSORY_STATE *S) {
  CHECK(C==&PortState && PortRefs && PortOpen && S->Size==sizeof(*S));
  *S=PortState;
  return STATUS_SUCCESS;
}
static VOID PinsRef(PVOID C) { CHECK(C==&PinsActive); ++PinsRefs; }
static VOID PinsDeref(PVOID C) { CHECK(C==&PinsActive && PinsRefs==1); --PinsRefs; }
static NTSTATUS NTAPI PinsBegin(PVOID C, PULONGLONG T) {
  CHECK(C==&PinsActive && PinsRefs && !PinsActive && mLockHeld && PortState.Kind==MtkTypecAccessoryAudio);
  PinsActive=TRUE; PinsSwap=FALSE; *T=11;
  return STATUS_SUCCESS;
}
static NTSTATUS NTAPI PinsSelect(PVOID C, ULONGLONG T, BOOLEAN Swap) {
  CHECK(C==&PinsActive && PinsRefs && PinsActive && T==11 && mLockHeld);
  PinsSwap=Swap;
  ++PinsSelections;
  return STATUS_SUCCESS;
}
static NTSTATUS NTAPI PinsCheck(PVOID C, ULONGLONG T) {
  CHECK(C==&PinsActive && PinsRefs && T==11 && mLockHeld);
  return PinsActive?STATUS_SUCCESS:STATUS_INVALID_PARAMETER;
}
static NTSTATUS NTAPI PinsEnd(PVOID C, ULONGLONG T) {
  CHECK(C==&PinsActive && PinsRefs && T==11 && mLockHeld);
  if (!PinsActive) return STATUS_INVALID_PARAMETER;
  PinsActive=PinsSwap=FALSE;
  return STATUS_SUCCESS;
}
static NTSTATUS NTAPI TestPortInterface(PWDF_DRIVER_GLOBALS G,WDFIOTARGET Target,
    LPCGUID Id,PINTERFACE Header,USHORT Size,USHORT Version,PVOID Extra) {
  UNREFERENCED_PARAMETER(G);
  MTK_TYPEC_ACCESSORY_INTERFACE *I=(MTK_TYPEC_ACCESSORY_INTERFACE *)Header;
  if (Target==TEST_PINS) {
    MTK_HEADSET_PINS_INTERFACE *P=(MTK_HEADSET_PINS_INTERFACE *)Header;
    CHECK(PinsOpen && Id->Data1==0x4574fe87 && Size==sizeof(*P) && Version==1 && !Extra);
    Header->Size=Size; Header->Version=Version; Header->Context=&PinsActive;
    Header->InterfaceReference=PinsRef; Header->InterfaceDereference=PinsDeref;
    PinsRef(&PinsActive);
    P->Begin=PinsBegin; P->End=PinsEnd; P->Check=PinsCheck; P->SelectMic=PinsSelect;
    return STATUS_SUCCESS;
  }
  CHECK(PortOpen && Target==TEST_PORT && Id->Data1==0x17fb2b52 && Size==sizeof(*I) && Version==1 && !Extra);
  Header->Size=Size; Header->Version=Version; Header->Context=&PortState;
  Header->InterfaceReference=PortRef; Header->InterfaceDereference=PortDeref;
  PortRef(&PortState);
  I->QueryState=PortQuery;
  return STATUS_SUCCESS;
}
static NTSTATUS TestHeadsetQuery(PWDF_DRIVER_GLOBALS G, WDFDEVICE Device, PWDF_QUERY_INTERFACE_CONFIG Q) {
  static const GUID KeysGuid = MTK_HEADSET_KEYS_QUERY_GUID;
  static const GUID RouteGuid = MTK_HEADSET_ROUTE_QUERY_GUID;
  static const GUID RouteNotifyGuid = MTK_HEADSET_ROUTE_NOTIFY_QUERY_GUID;
  static const GUID PowerKeyGuid = GUID_MTK_BUTTONS_POWER_KEY_QUERY_V1;
  UNREFERENCED_PARAMETER(G);
  CHECK(Device==TEST_DEVICE && Q && Q->Interface && Q->InterfaceType && !Q->ImportInterface);
  if (!Q || !Q->Interface || !Q->InterfaceType) return STATUS_INVALID_PARAMETER;
  if (Q->InterfaceType->Data1==PowerKeyGuid.Data1) {
    if (PowerKeyQueryStatus != STATUS_SUCCESS) return PowerKeyQueryStatus;
    PowerKey = *(MTK_BUTTONS_POWER_KEY_INTERFACE *)Q->Interface;
    CHECK(PowerKey.Header.Size==sizeof(PowerKey) &&
          PowerKey.Header.Version==MTK_BUTTONS_POWER_KEY_INTERFACE_VERSION);
    CHECK(PowerKey.Header.Context==&mDevice && PowerKey.DrainCapturedPowerKey &&
          PowerKey.Header.InterfaceReference && PowerKey.Header.InterfaceDereference);
    return STATUS_SUCCESS;
  }
  if (Q->InterfaceType->Data1==KeysGuid.Data1) {
    if (HeadsetQueryStatus != STATUS_SUCCESS) return HeadsetQueryStatus;
    Headset = *(MTK_HEADSET_KEYS_INTERFACE *)Q->Interface;
    CHECK(Headset.Header.Size==sizeof(Headset) && Headset.Header.Version==MTK_HEADSET_KEYS_VERSION);
    CHECK(Headset.Header.Context==&mDevice && Headset.Begin && Headset.Report && Headset.End);
    return STATUS_SUCCESS;
  }
  if (Q->InterfaceType->Data1==RouteGuid.Data1) {
    if (HeadsetRouteQueryStatus != STATUS_SUCCESS) return HeadsetRouteQueryStatus;
    HeadsetRoute = *(MTK_HEADSET_ROUTE_INTERFACE *)Q->Interface;
    CHECK(HeadsetRoute.Header.Size==sizeof(HeadsetRoute) &&
          HeadsetRoute.Header.Version==MTK_HEADSET_ROUTE_VERSION);
    CHECK(HeadsetRoute.Header.Context==&mDevice && HeadsetRoute.Query);
    return STATUS_SUCCESS;
  }
  if (Q->InterfaceType->Data1==RouteNotifyGuid.Data1) {
    if (HeadsetRouteNotifyQueryStatus != STATUS_SUCCESS)
      return HeadsetRouteNotifyQueryStatus;
    HeadsetRouteNotify=*(MTK_HEADSET_ROUTE_NOTIFY_INTERFACE *)Q->Interface;
    CHECK(HeadsetRouteNotify.Header.Size==sizeof(HeadsetRouteNotify) &&
          HeadsetRouteNotify.Header.Version==MTK_HEADSET_ROUTE_NOTIFY_VERSION);
    CHECK(HeadsetRouteNotify.Header.Context==&mDevice &&
          HeadsetRouteNotify.Subscribe && HeadsetRouteNotify.Unsubscribe);
    return STATUS_SUCCESS;
  }
  CHECK(FALSE);
  return STATUS_NOT_SUPPORTED;
}
static NTSTATUS TestHeadsetPublish(PWDF_DRIVER_GLOBALS G, WDFDEVICE Device, CONST GUID *Id, PCUNICODE_STRING Name) {
  static const GUID KeysGuid = MTK_HEADSET_KEYS_DEVICE_GUID;
  static const GUID RouteGuid = MTK_HEADSET_ROUTE_DEVICE_GUID;
  static const GUID PowerKeyGuid = GUID_DEVINTERFACE_MTK_BUTTONS_POWER_KEY;
  UNREFERENCED_PARAMETER(G);
  CHECK(Device==TEST_DEVICE && Id && !Name);
  if (Id && Id->Data1==PowerKeyGuid.Data1) {
    ++PowerKeyPublications;
    return PowerKeyPublishStatus;
  }
  if (Id && Id->Data1==RouteGuid.Data1) {
    HeadsetRoutePublications++;
    return STATUS_SUCCESS;
  }
  CHECK(Id && Id->Data1==KeysGuid.Data1);
  HeadsetPublications++;
  return STATUS_SUCCESS;
}
static VOID TestHeadsetRef(PWDF_DRIVER_GLOBALS G, WDFOBJECT Obj, PVOID Tag, LONG Line, PCCH File) {
  (void)G; (void)Tag; (void)Line; (void)File; CHECK(Obj==(WDFOBJECT)TEST_DEVICE); ++HeadsetRefs;
}
static VOID TestHeadsetDeref(PWDF_DRIVER_GLOBALS G, WDFOBJECT Obj, PVOID Tag, LONG Line, PCCH File) {
  (void)G; (void)Tag; (void)Line; (void)File; CHECK(Obj==(WDFOBJECT)TEST_DEVICE && HeadsetRefs); --HeadsetRefs;
}

static void TestInstallWdfFunctions(void) {
  TestZeroMemory(mWdfTable, sizeof(mWdfTable));
  mWdfTable[WdfDeviceAddQueryInterfaceTableIndex] = (WDFFUNC)TestHeadsetQuery;
  mWdfTable[WdfDeviceCreateDeviceInterfaceTableIndex] = (WDFFUNC)TestHeadsetPublish;
  mWdfTable[WdfObjectReferenceActualTableIndex] = (WDFFUNC)TestHeadsetRef;
  mWdfTable[WdfObjectDereferenceActualTableIndex] = (WDFFUNC)TestHeadsetDeref;
  mWdfTable[WdfDriverCreateTableIndex] = (WDFFUNC)TestDriverCreate;
  mWdfTable[WdfDeviceInitSetPnpPowerEventCallbacksTableIndex] = (WDFFUNC)TestSetPnpCallbacks;
  mWdfTable[WdfDeviceCreateTableIndex] = (WDFFUNC)TestDeviceCreate;
  mWdfTable[WdfObjectGetTypedContextWorkerTableIndex] = (WDFFUNC)TestGetContext;
  mWdfTable[WdfWaitLockCreateTableIndex] = (WDFFUNC)TestLockCreate;
  mWdfTable[WdfWaitLockAcquireTableIndex] = (WDFFUNC)TestLockAcquire;
  mWdfTable[WdfWaitLockReleaseTableIndex] = (WDFFUNC)TestLockRelease;
  mWdfTable[WdfIoTargetQueryForInterfaceTableIndex]=(WDFFUNC)TestPortInterface;
  mWdfTable[WdfIoTargetCreateTableIndex] = (WDFFUNC)TestTargetCreate;
  mWdfTable[WdfIoTargetOpenTableIndex] = (WDFFUNC)TestTargetOpen;
  mWdfTable[WdfIoTargetCloseTableIndex] = (WDFFUNC)TestTargetClose;
  mWdfTable[WdfIoTargetCloseForQueryRemoveTableIndex] = (WDFFUNC)TestTargetCloseForQueryRemove;
  mWdfTable[WdfIoTargetGetDeviceTableIndex] = (WDFFUNC)TestTargetGetDevice;
  mWdfTable[WdfIoTargetSendWriteSynchronouslyTableIndex] = (WDFFUNC)TestTargetWrite;
  mWdfTable[WdfDeviceWdmGetDeviceObjectTableIndex] = (WDFFUNC)TestGetPdo;
  mWdfTable[WdfDeviceWdmGetPhysicalDeviceTableIndex] = (WDFFUNC)TestGetPdo;
  mWdfTable[WdfWorkItemCreateTableIndex] = (WDFFUNC)TestWorkCreate;
  mWdfTable[WdfWorkItemGetParentObjectTableIndex] = (WDFFUNC)TestWorkParent;
  mWdfTable[WdfWorkItemEnqueueTableIndex] = (WDFFUNC)TestWorkEnqueue;
  mWdfTable[WdfWorkItemFlushTableIndex] = (WDFFUNC)TestWorkFlush;
  mWdfTable[WdfTimerCreateTableIndex] = (WDFFUNC)TestTimerCreate;
  mWdfTable[WdfTimerGetParentObjectTableIndex] = (WDFFUNC)TestTimerParent;
  mWdfTable[WdfTimerStartTableIndex] = (WDFFUNC)TestTimerStart;
  mWdfTable[WdfTimerStopTableIndex] = (WDFFUNC)TestTimerStop;
  mWdfTable[WdfCmResourceListGetCountTableIndex] = (WDFFUNC)TestResourceCount;
  mWdfTable[WdfCmResourceListGetDescriptorTableIndex] = (WDFFUNC)TestResource;
  mWdfTable[WdfInterruptCreateTableIndex] = (WDFFUNC)TestInterruptCreate;
  mWdfTable[WdfInterruptGetInfoTableIndex] = (WDFFUNC)TestInterruptGetInfo;
  mWdfTable[WdfInterruptQueueDpcForIsrTableIndex] = (WDFFUNC)TestQueueDpc;
  mWdfTable[WdfInterruptGetDeviceTableIndex] = (WDFFUNC)TestInterruptGetDevice;
  mWdfTable[WdfInterruptDisableTableIndex] = (WDFFUNC)TestInterruptDisable;
}

/* ---- Scenario helpers ---------------------------------------------------- */

static void SetKeys(uint8_t Pressed) {
  REG(0x04U) = 0xffffU;
  REG(0x08U) = 0xffffU;
  REG(0x0cU) = 0xffffU;
  REG(0x10U) = 0xffffU;
  REG(0x14U) = 0x00ffU;
  if (Pressed & MTK_BUTTON_STATE_VOLUME_UP) REG(0x04U) &= (USHORT)~0x0001U;
  if (Pressed & MTK_BUTTON_STATE_VOLUME_DOWN) REG(0x04U) &= (USHORT)~0x0002U;
  mTopStatus = (Pressed & MTK_BUTTON_STATE_POWER) ? 0xfffdU : 0xffffU;
}

static void SetResources(BOOLEAN WithInterrupt) {
  TestZeroMemory(mRawDescriptors, sizeof(mRawDescriptors));
  TestZeroMemory(mTranslatedDescriptors, sizeof(mTranslatedDescriptors));
  mRawDescriptors[0].Type = CmResourceTypeMemory;
  mRawDescriptors[0].Flags = CM_RESOURCE_MEMORY_READ_WRITE;
  mRawDescriptors[0].u.Memory.Start.QuadPart = BUTTONS_KPD_PHYSICAL;
  mRawDescriptors[0].u.Memory.Length = BUTTONS_KPD_LENGTH;
  mTranslatedDescriptors[0] = mRawDescriptors[0];
  mRawCount = mTranslatedCount = 1;
  if (WithInterrupt) {
    mRawDescriptors[1].Type = CmResourceTypeInterrupt;
    mRawDescriptors[1].ShareDisposition = CmResourceShareDeviceExclusive;
    mRawDescriptors[1].Flags = CM_RESOURCE_INTERRUPT_LATCHED;
    mRawDescriptors[1].u.Interrupt.Vector = BUTTONS_KPD_GSIV;
    mTranslatedDescriptors[1] = mRawDescriptors[1];
    mTranslatedDescriptors[1].u.Interrupt.Vector = 0x2a5U; /* HAL-assigned */
    mRawCount = mTranslatedCount = 2;
  }
}

static void TestReset(void) {
  TestZeroMemory(&mDevice, sizeof(mDevice));
  TestZeroMemory(&PowerKey, sizeof(PowerKey));
  TestZeroMemory(&HeadsetRoute, sizeof(HeadsetRoute));
  TestZeroMemory(&HeadsetRouteNotify, sizeof(HeadsetRouteNotify));
  TestZeroMemory(HeadsetRouteNotifyStates, sizeof(HeadsetRouteNotifyStates));
  TestZeroMemory(mRegisterBytes, sizeof(mRegisterBytes));
  TestZeroMemory(&mInterruptConfig, sizeof(mInterruptConfig));
  TestZeroMemory(&mPnpCallbacks, sizeof(mPnpCallbacks));
  TestZeroMemory(mKpdReadOffsets, sizeof(mKpdReadOffsets));
  TestZeroMemory(mWriteLog, sizeof(mWriteLog));
  TestZeroMemory(mWriteTimeout, sizeof(mWriteTimeout));
  TestZeroMemory(mInbox, sizeof(mInbox));
  TestZeroMemory(&mLastRecord, sizeof(mLastRecord));
  TestZeroMemory(&mClientSnapshot, sizeof(mClientSnapshot));
  mDeviceAdd = NULL;
  mNowMs = 100000U;
  mIrql = PASSIVE_LEVEL;
  mLockHeld = mWorkPending = mInterruptAlive = mTimerRunning = FALSE;
  mKpdIgnoreWrites = mMapFailure = mInterruptNoHandle = FALSE;
  mDeviceCreateStatus = mLockCreateStatus = mTargetCreateStatus = STATUS_SUCCESS;
  PowerKeyQueryStatus = PowerKeyPublishStatus = STATUS_SUCCESS;
  HeadsetRouteNotifyQueryStatus = STATUS_SUCCESS;
  HeadsetRouteNotifyCount = 0;
  PowerKeyPublications = 0;
  mWorkCreateStatus = mTimerCreateStatus = mInterruptCreateStatus = STATUS_SUCCESS;
  mMapCalls = mUnmapCalls = mInterruptCreates = mInterruptDisables = mDpcQueues = 0;
  mWorkEnqueues = mWorkFlushes = mTimerStarts = mTimerWaitStops = 0;
  mKpdReads = mKpdWrites = 0;
  mInterfaceCount = 1;
  mInterfaceStatus = STATUS_SUCCESS;
  mInterfaceQueries = mInterfaceFrees = 0;
  mTargetOpen = FALSE;
  mTargetOpenStatus = mReopenStatus = STATUS_SUCCESS;
  mTargetOpens = mTargetReopens = mTargetCloses = mTargetQueryRemoveCloses = 0;
  mWriteFailuresLeft = 0;
  mWriteFailStatus = STATUS_IO_TIMEOUT;
  mWrites = mWriteAttempts = mPowerReports = 0;
  mTopStatus = 0xffffU;
  mRead16Status = MaliOk;
  mRead16Calls = 0;
  mQueryStatus = MaliUnsupported;
  mAcquireStatus = mReleaseStatus = mSnapshotStatus = mAckStatus = MaliOk;
  mQueries = mAcquires = mReleases = mSnapshotReads = mAcks = 0;
  mToken = 0x5151U;
  mGeneration = 10;
  mGroupStatus = 0;
  mLeaseHeld = mClientSnapshotValid = FALSE;
  mInterruptDuringPmicRead = mD0ExitDuringWrite = FALSE;
  mRegOpenStatus = mRegSetStatus = STATUS_SUCCESS;
  mRegOpens = mRegSets = mRegFlushes = mRegCloses = 0;
  SetKeys(0);
  SetResources(FALSE);
}

static NTSTATUS CreateDevice(void) {
  NTSTATUS Status = DriverEntry((PDRIVER_OBJECT)(ULONG_PTR)0x1301,
                                (PUNICODE_STRING)(ULONG_PTR)0x1302);
  CHECK(Status == STATUS_SUCCESS && mDeviceAdd == ButtonsDeviceAdd);
  if (!NT_SUCCESS(Status) || mDeviceAdd == NULL) return STATUS_UNSUCCESSFUL;
  return mDeviceAdd(TEST_DRIVER, TEST_INIT);
}

static NTSTATUS Prepare(void) {
  return ButtonsPrepareHardware(TEST_DEVICE, TEST_RAW_LIST, TEST_TRANSLATED_LIST);
}

static void Interrupt(void) {
  KIRQL Saved = mIrql;
  mIrql = HIGH_LEVEL;
  CHECK(ButtonsInterruptIsr(TEST_INTERRUPT, 0) == TRUE);
  mIrql = DISPATCH_LEVEL;
  ButtonsInterruptDpc(TEST_INTERRUPT, TEST_DEVICE);
  mIrql = Saved;
}

/* One 20 ms timer period, then the queued work item. */
static void Tick(void) {
  mNowMs += BUTTONS_POLL_MS;
  if (mTimerRunning) {
    mIrql = DISPATCH_LEVEL;
    ButtonsTimer(TEST_TIMER);
    mIrql = PASSIVE_LEVEL;
  }
  RunPendingWork();
}

static void Run(uint32_t Ms) {
  uint32_t Done;
  for (Done = 0; Done < Ms; Done += BUTTONS_POLL_MS) Tick();
}

static void Release(void) {
  BOOLEAN Had = mDevice.Interrupt != NULL;
  CHECK(ButtonsReleaseHardware(TEST_DEVICE, TEST_TRANSLATED_LIST) == STATUS_SUCCESS);
  if (Had) mInterruptAlive = FALSE; /* WDF deletes it after release */
}

static void ExitD0(void) {
  CHECK(ButtonsD0ExitPreInterruptsDisabled(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
  CHECK(ButtonsD0Exit(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
  CHECK(!mTimerRunning && !mLockHeld);
}

static void Start(BOOLEAN WithInterrupt, MALI_RESULT Query) {
  TestReset();
  mQueryStatus = Query;
  SetResources(WithInterrupt);
  CHECK(CreateDevice() == STATUS_SUCCESS);
  CHECK(Prepare() == STATUS_SUCCESS);
  CHECK(ButtonsD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
  RunPendingWork();
}

static MTK_HEADSET_ROUTE_STATE ReadHeadsetRoute(void) {
  MTK_HEADSET_ROUTE_STATE State={sizeof(State),0,0,0};
  CHECK(HeadsetRoute.Query!=NULL);
  if (HeadsetRoute.Query) {
    CHECK(HeadsetRoute.Query(HeadsetRoute.Header.Context,&State)==STATUS_SUCCESS);
    CHECK(State.Size==sizeof(State) && State.Sequence && !State.Reserved &&
          !(State.Flags&~(MTK_HEADSET_ROUTE_OUTPUT|MTK_HEADSET_ROUTE_MIC)) &&
          (!(State.Flags&MTK_HEADSET_ROUTE_MIC) || (State.Flags&MTK_HEADSET_ROUTE_OUTPUT)));
  }
  return State;
}

static ULONG CountEvents(UCHAR Kind, UCHAR Detail, BOOLEAN AnyDetail) {
  ULONG Index, Count = 0, Total = mDevice.Diag.EventCount;
  ULONG Kept = Total < MTK_BUTTONS_DIAG_EVENTS ? Total : MTK_BUTTONS_DIAG_EVENTS;
  for (Index = Total - Kept; Index < Total; ++Index) {
    const MTK_BUTTONS_DIAG_EVENT *E = &mDevice.Diag.Events[Index % MTK_BUTTONS_DIAG_EVENTS];
    if (E->Kind == Kind && (AnyDetail || E->Detail == Detail)) ++Count;
  }
  return Count;
}

/* ---- Tests --------------------------------------------------------------- */

static void TestDeviceAddAndFailures(void) {
  TestReset();
  CHECK(CreateDevice() == STATUS_SUCCESS);
  CHECK(mDevice.Device == TEST_DEVICE && mDevice.Lock == TEST_LOCK &&
        mDevice.Target == TEST_TARGET && mDevice.Work == TEST_WORK &&
        mDevice.Timer == TEST_TIMER && mDevice.Core.Signature != 0);
  CHECK(PowerKeyPublications == 1 &&
        PowerKey.Header.Version == MTK_BUTTONS_POWER_KEY_INTERFACE_VERSION &&
        PowerKey.DrainCapturedPowerKey != NULL);
  CHECK(mPnpCallbacks.EvtDevicePrepareHardware == ButtonsPrepareHardware &&
        mPnpCallbacks.EvtDeviceReleaseHardware == ButtonsReleaseHardware &&
        mPnpCallbacks.EvtDeviceD0Entry == ButtonsD0Entry &&
        mPnpCallbacks.EvtDeviceD0ExitPreInterruptsDisabled ==
          ButtonsD0ExitPreInterruptsDisabled &&
        mPnpCallbacks.EvtDeviceD0Exit == ButtonsD0Exit);
  CHECK((mDevice.Diag.StageMask & (1U << MtkButtonsStageDeviceAdd)) != 0);
  CHECK(mRegSets == 1 && mRegFlushes == 1 && mLastRecord.Reason == MtkButtonsDiagDeviceAdd &&
        mLastRecord.Sequence == 1 && mLastRecord.MsSinceD0 == MTK_BUTTONS_DIAG_NO_TIME &&
        mLastRecord.StageMask == (1U << MtkButtonsStageDeviceAdd) && mInterfaceQueries == 0);

  TestReset(); mDeviceCreateStatus = STATUS_INSUFFICIENT_RESOURCES;
  CHECK(CreateDevice() == STATUS_INSUFFICIENT_RESOURCES);
  TestReset(); mLockCreateStatus = STATUS_INSUFFICIENT_RESOURCES;
  CHECK(CreateDevice() == STATUS_INSUFFICIENT_RESOURCES);
  TestReset(); mTargetCreateStatus = STATUS_INSUFFICIENT_RESOURCES;
  CHECK(CreateDevice() == STATUS_INSUFFICIENT_RESOURCES);
  TestReset(); mWorkCreateStatus = STATUS_INSUFFICIENT_RESOURCES;
  CHECK(CreateDevice() == STATUS_INSUFFICIENT_RESOURCES);
  TestReset(); mTimerCreateStatus = STATUS_INSUFFICIENT_RESOURCES;
  CHECK(CreateDevice() == STATUS_INSUFFICIENT_RESOURCES);
  TestReset(); PowerKeyQueryStatus = STATUS_INSUFFICIENT_RESOURCES;
  CHECK(CreateDevice() == STATUS_SUCCESS && PowerKeyPublications == 0);
  TestReset(); PowerKeyPublishStatus = STATUS_INSUFFICIENT_RESOURCES;
  CHECK(CreateDevice() == STATUS_SUCCESS && PowerKeyPublications == 1);
}

static void ExpectPrepareRejected(ULONG Line) {
  ULONG Maps = mMapCalls, Sets = mRegSets;
  NTSTATUS Status = Prepare();
  if (Status != STATUS_DEVICE_CONFIGURATION_ERROR && mFailureLine == 0) mFailureLine = Line;
  CHECK(mMapCalls == Maps && !mDevice.Prepared && mDevice.Registers == NULL);
  CHECK(mRegSets == Sets + 1U && mLastRecord.Reason == MtkButtonsDiagPrepareFailed &&
        mLastRecord.FailStage == MtkButtonsStageResources &&
        mLastRecord.FailStatus == (uint32_t)STATUS_DEVICE_CONFIGURATION_ERROR &&
        mRegFlushes == mRegSets);
}

static void TestResourceValidation(void) {
  TestReset();
  CHECK(CreateDevice() == STATUS_SUCCESS);
  mRawCount = mTranslatedCount = 0; ExpectPrepareRejected(__LINE__);
  SetResources(TRUE); mRawCount = mTranslatedCount = 3;
  mRawDescriptors[2] = mRawDescriptors[1]; mTranslatedDescriptors[2] = mTranslatedDescriptors[1];
  ExpectPrepareRejected(__LINE__);
  SetResources(FALSE); mRawDescriptors[0].u.Memory.Start.QuadPart += 0x1000;
  ExpectPrepareRejected(__LINE__);
  SetResources(FALSE); mTranslatedDescriptors[0].u.Memory.Length = 0x2000;
  ExpectPrepareRejected(__LINE__);
  SetResources(FALSE); mRawDescriptors[0].Flags = CM_RESOURCE_MEMORY_WRITE_ONLY;
  ExpectPrepareRejected(__LINE__);
  SetResources(FALSE); mRawCount = mTranslatedCount = 2;
  mRawDescriptors[1] = mRawDescriptors[0]; mTranslatedDescriptors[1] = mTranslatedDescriptors[0];
  ExpectPrepareRejected(__LINE__);
  SetResources(TRUE); mRawDescriptors[1].u.Interrupt.Vector = 139;
  ExpectPrepareRejected(__LINE__);
  CHECK(mLastRecord.InterruptVector == 139U);
  SetResources(TRUE); mRawDescriptors[1].Flags = CM_RESOURCE_INTERRUPT_LEVEL_SENSITIVE;
  ExpectPrepareRejected(__LINE__);
  SetResources(TRUE); mTranslatedDescriptors[1].Flags |= CM_RESOURCE_INTERRUPT_MESSAGE;
  ExpectPrepareRejected(__LINE__);
  SetResources(TRUE); mRawDescriptors[1].ShareDisposition = CmResourceShareShared;
  ExpectPrepareRejected(__LINE__);
  SetResources(TRUE); mTranslatedCount = 1;
  ExpectPrepareRejected(__LINE__);
  SetResources(TRUE); mTranslatedDescriptors[1].Type = CmResourceTypePort;
  ExpectPrepareRejected(__LINE__);

  SetResources(TRUE); mMapFailure = TRUE;
  CHECK(Prepare() == STATUS_INSUFFICIENT_RESOURCES && mDevice.Registers == NULL &&
        mLastRecord.FailStage == MtkButtonsStageMapped);
  mMapFailure = FALSE; mInterruptCreateStatus = STATUS_INSUFFICIENT_RESOURCES;
  CHECK(Prepare() == STATUS_INSUFFICIENT_RESOURCES && mDevice.Registers == NULL &&
        mUnmapCalls == 1 && mLastRecord.FailStage == MtkButtonsStageInterrupt);
  mInterruptCreateStatus = STATUS_SUCCESS; mInterruptNoHandle = TRUE;
  CHECK(Prepare() == STATUS_DEVICE_CONFIGURATION_ERROR && mUnmapCalls == 2);
  mInterruptNoHandle = FALSE;

  /* Read-only window accepted, interrupt optional. */
  SetResources(FALSE); mRawDescriptors[0].Flags = CM_RESOURCE_MEMORY_READ_ONLY;
  mTranslatedDescriptors[0].Flags = CM_RESOURCE_MEMORY_READ_ONLY;
  CHECK(Prepare() == STATUS_SUCCESS && mDevice.Prepared && !mDevice.InterruptPresent);
  CHECK(mLastRecord.Reason == MtkButtonsDiagPrepare &&
        (mLastRecord.Flags & MTK_BUTTONS_DIAG_PREPARED) != 0 &&
        mLastRecord.MemoryStart == 0x10010000U && mLastRecord.MemoryLength == 0x1000U);
  CHECK(Prepare() == STATUS_DEVICE_CONFIGURATION_ERROR); /* already prepared */
  CHECK(!mDevice.KpdWritable);
  REG(0x18U) = 0;
  REG(0x24U) = 0;
  CHECK(ButtonsD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
  RunPendingWork();
  Run(BUTTONS_KPD_REPROGRAM_MS + BUTTONS_POLL_MS);
  CHECK(!mKpdWrites && !mDevice.Diag.KpdReprograms && !REG(0x24U));
  ExitD0();
  Release();
  CHECK(!mDevice.Prepared && mDevice.Registers == NULL && mUnmapCalls == 3 &&
        mLastRecord.Reason == MtkButtonsDiagRelease);

  SetResources(TRUE);
  CHECK(Prepare() == STATUS_SUCCESS && mDevice.InterruptPresent &&
        mDevice.Interrupt == TEST_INTERRUPT && mInterruptAlive);
  CHECK(mInterruptConfig.InterruptRaw == &mRawDescriptors[1] &&
        mInterruptConfig.InterruptTranslated == &mTranslatedDescriptors[1]);
  CHECK(mLastRecord.InterruptVector == BUTTONS_KPD_GSIV &&
        mLastRecord.TranslatedVector == 0x2a5U &&
        (mLastRecord.StageMask & (1U << MtkButtonsStageInterrupt)) != 0);
  CHECK(ButtonsD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
  CHECK(mLastRecord.InterruptInfo == ((uint32_t)Latched | (1U << 24) |
                                      ((uint32_t)CmResourceShareDeviceExclusive << 16)));
  RunPendingWork();
  ExitD0();
  Release();
  CHECK(mDevice.Interrupt == NULL && !mDevice.InterruptPresent && mUnmapCalls == 4);
  /* PrepareHardware again after a release works. */
  CHECK(Prepare() == STATUS_SUCCESS && mDevice.Interrupt == TEST_INTERRUPT);
  Release();
  /* D0Entry without hardware is refused (cannot happen under WDF). */
  CHECK(ButtonsD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_DEVICE_NOT_READY &&
        !mTimerRunning && !mWorkPending);
}

static void TestD0ProgramsKpdLikeStock(void) {
  ULONG Index;
  TestReset();
  CHECK(CreateDevice() == STATUS_SUCCESS);
  CHECK(Prepare() == STATUS_SUCCESS);
  /* Left unprogrammed before Windows: KP_EN 0, debounce 0, SEL 0. */
  REG(0x18U) = 0; REG(0x24U) = 0; REG(0x20U) = 0;
  CHECK(ButtonsD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
  CHECK(mKpdWrites == 2 && mKpdWriteOffset[0] == 0x18U && mKpdWriteValue[0] == 1024U &&
        mKpdWriteOffset[1] == 0x24U && mKpdWriteValue[1] == 1U);
  CHECK(REG(0x18U) == 1024U && REG(0x24U) == 1U && REG(0x20U) == 0);
  CHECK(mDevice.Diag.KpdFound.Enable == 0 && mDevice.Diag.KpdFound.Debounce == 0 &&
        mDevice.Diag.KpdFound.Valid == 1 && mDevice.Diag.KpdFound.Mem[0] == 0xffffU);
  CHECK(mDevice.Diag.KpdProgrammed.Enable == 1 && mDevice.Diag.KpdProgrammed.Debounce == 1024U);
  CHECK(mLastRecord.Reason == MtkButtonsDiagD0Entry &&
        (mLastRecord.StageMask & (1U << MtkButtonsStageKpdProgrammed)) != 0 &&
        (mLastRecord.StageMask & (1U << MtkButtonsStagePolling)) != 0 &&
        (mLastRecord.Flags & MTK_BUTTONS_DIAG_IN_D0) != 0 && mLastRecord.MsSinceD0 == 0);
  CHECK(mTimerStarts == 1 && mTimerRunning && mWorkPending && mWorkEnqueues == 1);
  RunPendingWork();
  Run(2000);
  CHECK(mKpdWrites == 2); /* matching readback: no further writes */
  CHECK(!mKpdReadOffsets[0]);
  for (Index = 0x04U; Index <= 0x14U; Index += 4U) CHECK(mKpdReadOffsets[Index / 2U]);
  ExitD0();

  /* Something resets the block in D0: reprogrammed at most once a second,
     with keys still sampled meanwhile. */
  CHECK(ButtonsD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
  RunPendingWork();
  Run(100);
  mKpdIgnoreWrites = TRUE;
  REG(0x24U) = 0;
  Index = mKpdWrites;
  Run(BUTTONS_KPD_REPROGRAM_MS * 3U - BUTTONS_POLL_MS);
  CHECK(mKpdWrites - Index >= 4U && mKpdWrites - Index <= 6U);
  CHECK(mDevice.Diag.KpdReprograms == (mKpdWrites - Index) / 2U);
  CHECK(CountEvents(MtkButtonsEventKpdProgram, 0, TRUE) == 1); /* same finding: one event */
  SetKeys(MTK_BUTTON_STATE_VOLUME_UP);
  Run(40);
  CHECK(mWrites == 1 && mWriteLog[0] == MtkButtonVolumeUp && mInbox[MtkButtonVolumeUp] == 1);
  mKpdIgnoreWrites = FALSE;
  Run(BUTTONS_KPD_REPROGRAM_MS);
  Index = mKpdWrites;
  Run(BUTTONS_KPD_REPROGRAM_MS * 2U);
  CHECK(mKpdWrites == Index && REG(0x24U) == 1U);
  SetKeys(0);
  Run(40);
  CHECK(mInbox[MtkButtonVolumeUp] == 0);
  ExitD0();
  Release();
}

static void TestVolumeKeysThroughDriver(void) {
  Start(FALSE, MaliUnsupported);
  CHECK(mTargetOpen && mTargetOpens == 1 && mDevice.TargetOpen);
  CHECK(CountEvents(MtkButtonsEventTarget, MTK_BUTTONS_TARGET_OPENED, FALSE) == 1);
  SetKeys(MTK_BUTTON_STATE_VOLUME_UP);
  Tick();
  CHECK(mWrites == 1 && mWriteLog[0] == MtkButtonVolumeUp && mInbox[MtkButtonVolumeUp] == 1);
  CHECK(mWriteTimeout[0] == -(LONGLONG)BUTTONS_WRITE_TIMEOUT_MS * 10000LL);
  CHECK(mDevice.Diag.KpdLastEvent.Mem[0] == 0xfffeU &&
        CountEvents(MtkButtonsEventKey, 0, TRUE) == 1);
  Run(500);
  CHECK(mWrites == 1);
  SetKeys(0);
  Tick();
  CHECK(mWrites == 2 && mInbox[MtkButtonVolumeUp] == 0);
  SetKeys(MTK_BUTTON_STATE_VOLUME_DOWN);
  Tick();
  SetKeys(0);
  Tick();
  CHECK(mWrites == 4 && mWriteLog[2] == MtkButtonVolumeDown &&
        mWriteLog[3] == MtkButtonVolumeDown && mInbox[MtkButtonVolumeDown] == 0);
  /* Both pressed in one sample, then both released: up first on press,
     down first on release. */
  SetKeys(MTK_BUTTON_STATE_VOLUME);
  Tick();
  SetKeys(0);
  Tick();
  CHECK(mWrites == 8 && mWriteLog[4] == MtkButtonVolumeUp &&
        mWriteLog[5] == MtkButtonVolumeDown && mWriteLog[6] == MtkButtonVolumeDown &&
        mWriteLog[7] == MtkButtonVolumeUp);
  CHECK(mInbox[MtkButtonVolumeUp] == 0 && mInbox[MtkButtonVolumeDown] == 0 &&
        mPowerReports == 0);
  CHECK(mDevice.Core.Presses[MTK_BUTTON_KEY_VOLUME_UP] == 2 &&
        mDevice.Core.Delivered[MTK_BUTTON_KEY_VOLUME_DOWN] == 4);
  /* Unmapped matrix bits are ignored. */
  REG(0x04U) = 0xfff3U; REG(0x0cU) = 0x0000U;
  Run(100);
  CHECK(mWrites == 8);
  ExitD0();
  Release();
}

/* Modeled ACCDET samples enter the same queue the real worker drains.
 * No PMIC/USB headset input provider is assumed by this fixture. */
static void TestHeadsetVolumeThroughDriver(void) {
  MTK_HEADSET_SAMPLE S = {1, 1, 0, 1, 100};
  Start(FALSE, MaliUnsupported);
  PVOID C = Headset.Header.Context;
  ULONGLONG Token=0, Next=0;
  UCHAR Key=0;
  CHECK(HeadsetPublications && Headset.Header.Context==&mDevice);
  Headset.Header.InterfaceReference(C);
  CHECK(HeadsetRefs==1);
  mIrql=DISPATCH_LEVEL;
  CHECK(Headset.Begin(C,&Token)==STATUS_INVALID_DEVICE_STATE);
  mIrql=PASSIVE_LEVEL;
  CHECK(Headset.Begin(C,&Token)==STATUS_SUCCESS && Token);
  CHECK(Headset.Begin(C,&Next)==STATUS_DEVICE_BUSY && !Next);
  CHECK(Headset.Report(C,Token,&S,&Key)==STATUS_SUCCESS && !Key);
  S.Ab=0;
  CHECK(Headset.Report(C,Token,&S,&Key)==STATUS_SUCCESS && !Key);
  Run(20);
  CHECK(!mWrites && Headset.Report(C,Token,&S,&Key)==STATUS_SUCCESS && Key==MtkHeadsetUp);
  RunPendingWork();
  CHECK(mWrites==1 && mInbox[MtkButtonVolumeUp]);
  SetKeys(MTK_BUTTON_STATE_VOLUME_UP);
  Tick();
  CHECK(Headset.End(C,Token)==STATUS_SUCCESS);
  Tick();
  CHECK(mWrites==1 && mInbox[MtkButtonVolumeUp]);
  SetKeys(0);
  Tick();
  CHECK(mWrites==2 && !mInbox[MtkButtonVolumeUp]);
  CHECK(Headset.Begin(C,&Next)==STATUS_SUCCESS && Next!=Token);
  CHECK(Headset.Report(C,Token,&S,&Key)==STATUS_INVALID_PARAMETER);
  S.Ab=1; S.Millivolts=220;
  CHECK(Headset.Report(C,Next,&S,&Key)==STATUS_SUCCESS);
  S.Ab=0;
  CHECK(Headset.Report(C,Next,&S,&Key)==STATUS_SUCCESS);
  Run(20);
  CHECK(Headset.Report(C,Next,&S,&Key)==STATUS_SUCCESS && Key==MtkHeadsetDown);
  RunPendingWork();
  CHECK(mInbox[MtkButtonVolumeDown] && !mPowerReports);
  ExitD0();
  CHECK(!mInbox[MtkButtonVolumeDown] && !mDevice.Core.HeadsetKey && !mDevice.Core.HeadsetArmed);
  CHECK(Headset.Report(C,Next,&S,&Key)==STATUS_DEVICE_NOT_READY);
  CHECK(ButtonsD0Entry(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_SUCCESS);
  RunPendingWork();
  CHECK(Headset.Report(C,Next,&S,&Key)==STATUS_INVALID_PARAMETER);
  Headset.Header.InterfaceDereference(C);
  CHECK(!HeadsetRefs);
  ExitD0();
  Release();
  unsigned Prior=HeadsetPublications;
  HeadsetQueryStatus=STATUS_NOT_SUPPORTED;
  Start(FALSE,MaliUnsupported);
  CHECK(HeadsetPublications==Prior);
  SetKeys(MTK_BUTTON_STATE_VOLUME_UP); Tick();
  CHECK(mInbox[MtkButtonVolumeUp]);
  ExitD0();
  HeadsetQueryStatus=STATUS_SUCCESS;
  Release();

  unsigned PriorKeys=HeadsetPublications,PriorRoutes=HeadsetRoutePublications;
  HeadsetRouteQueryStatus=STATUS_NOT_SUPPORTED;
  Start(FALSE,MaliUnsupported);
  CHECK(HeadsetPublications==PriorKeys+1 && HeadsetRoutePublications==PriorRoutes);
  SetKeys(MTK_BUTTON_STATE_VOLUME_UP); Tick();
  CHECK(mInbox[MtkButtonVolumeUp]);
  ExitD0();
  HeadsetRouteQueryStatus=STATUS_SUCCESS;
  Release();
}

static MALI_RESULT TestAccdetConfigure(uint8_t Enable,uint8_t *RestorePending) {
  CHECK(mIrql==PASSIVE_LEVEL && mLockHeld && ColdAccdet && RestorePending);
  if (Enable) {
    CHECK(!AccdetRunning && !*RestorePending && !PinsActive && PortOpen);
    ++ConfigStarts;
    if (ConfigResult != MaliOk) return ConfigResult;
    AccdetRunning=TRUE;
    *RestorePending=1;
    if (ConfigDetach) { PortState.Kind=MtkTypecAccessoryNone; ++PortState.Sequence; }
  } else {
    CHECK(AccdetRunning && *RestorePending);
    if (ConfigStopBusy) {
      --ConfigStopBusy;
      return MaliBusy;
    }
    ++ConfigStops;
    AccdetRunning=FALSE;
    *RestorePending=0;
  }
  return MaliOk;
}

static MALI_RESULT TestAccdetState(uint8_t *Ab) {
  CHECK(mIrql==PASSIVE_LEVEL && mLockHeld && PortOpen);
  if (++StateReads==StateFail || (ColdAccdet && !AccdetRunning)) return MaliOffline;
  *Ab=PortAb;
  return MaliOk;
}
static unsigned TrimReads;
static MALI_RESULT TrimStatus;
static MALI_RESULT TestAccdetTrim(uint8_t *Trim) {
  CHECK(mIrql==PASSIVE_LEVEL && mLockHeld);
  ++TrimReads;
  if (TrimStatus==MaliOk) *Trim=10;
  return TrimStatus;
}
static USHORT AccdetSample;
static unsigned AccdetReads;
static MALI_RESULT AccdetResult;
static MALI_RESULT TestAccdetMv(uint16_t *Mv) {
  CHECK(mIrql==PASSIVE_LEVEL && mLockHeld);
  if (PortRace) ++PortState.Sequence;
  ++AccdetReads;
  if (AccdetResult==MaliOk) *Mv=AccdetSample;
  return AccdetResult;
}

static void TestPortPolling(void) {
  PortPresent=TRUE;
  PortState.Size=sizeof(PortState); PortState.Sequence=1;
  PortState.Kind=MtkTypecAccessoryDebug;
  TrimStatus=AccdetResult=MaliOk; AccdetSample=105;
  StateReads=AccdetReads=0;
  Start(FALSE,MaliUnsupported);
  Tick();
  CHECK(PortRefs==1 && !StateReads && !mWrites);
  PortState.Kind=MtkTypecAccessoryAudio; ++PortState.Sequence;
  StateFail=1; Tick(); Tick(); Tick();
  CHECK(StateReads==1 && !mWrites && !mDevice.PortPolling);
  PortState.Kind=MtkTypecAccessoryAudio; ++PortState.Sequence;
  PortAb=0; Tick(); Tick();
  CHECK(StateReads && !AccdetReads && !mWrites);
  PortAb=1; Tick();
  CHECK(mDevice.PortPolling && mDevice.Core.HeadsetArmed);
  PortAb=0; Tick();
  CHECK(AccdetReads==1 && !mWrites);
  StateFail=StateReads+2;
  Tick(); Tick();
  CHECK(!mWrites && !mDevice.PortPolling);
  PortAb=1; Tick();
  PortAb=0; Tick(); PortRace=TRUE; Tick(); PortRace=FALSE;
  CHECK(!mWrites && !mDevice.PortPolling);
  PortAb=1; Tick(); PortAb=0; Tick(); Tick();
  CHECK(mWrites==1 && mInbox[MtkButtonVolumeUp]);
  PortState.Flags=MTK_TYPEC_ACCESSORY_STOPPED;
  Tick();
  CHECK(mWrites==2 && !mInbox[MtkButtonVolumeUp] && !mDevice.PortPolling);
  PortState.Flags=MTK_TYPEC_ACCESSORY_VBUS; ++PortState.Sequence;
  PortAb=1; Tick(); PortAb=0; Tick(); Tick();
  CHECK(mWrites==3 && mInbox[MtkButtonVolumeUp]);
  CHECK(ButtonsPortQueryRemove(TEST_PORT)==STATUS_SUCCESS && !PortRefs);
  Tick();
  CHECK(mWrites==4 && !mInbox[MtkButtonVolumeUp]);
  ButtonsPortRemoved(TEST_PORT); Tick();
  CHECK(PortRefs==1 && !mDevice.PortPolling);
  ExitD0(); Release();
  CHECK(!PortRefs && !PortOpen);
  PortPresent=FALSE;
}

static void TestPortRoute(void) {
  MTK_HEADSET_ROUTE_STATE Route;
  uint32_t RouteSequence;
  ULONGLONG NotifyToken=0,NextNotifyToken=0;
  PVOID RouteContext,NotifyContext;
  PortPresent=PinsPresent=TRUE;
  PortState.Size=sizeof(PortState); PortState.Sequence=100;
  PortState.Kind=MtkTypecAccessoryAudio; PortState.Flags=0;
  PortAb=0; TrimStatus=AccdetResult=MaliOk; AccdetSample=404;
  PinsSelections=StateReads=StateFail=AccdetReads=0;
  Start(FALSE,MaliUnsupported);
  CHECK(HeadsetRoutePublications && HeadsetRoute.Header.Version==MTK_HEADSET_ROUTE_VERSION);
  CHECK(HeadsetRouteNotify.Header.Version==MTK_HEADSET_ROUTE_NOTIFY_VERSION);
  RouteContext=HeadsetRoute.Header.Context;
  NotifyContext=HeadsetRouteNotify.Header.Context;
  HeadsetRoute.Header.InterfaceReference(RouteContext);
  HeadsetRouteNotify.Header.InterfaceReference(NotifyContext);
  CHECK(HeadsetRefs==2);
  MTK_HEADSET_ROUTE_STATE NotifyState={sizeof(NotifyState),0,0,0};
  ULONG NotifyBase=HeadsetRouteNotifyCount;
  CHECK(HeadsetRouteNotify.Subscribe(NotifyContext,TestHeadsetRouteChanged,
      &HeadsetRouteNotifyCount,&NotifyToken,&NotifyState)==STATUS_SUCCESS);
  CHECK(NotifyToken && NotifyState.Flags==0 &&
        HeadsetRouteNotifyCount==NotifyBase);
  MTK_HEADSET_ROUTE_STATE BusyState={sizeof(BusyState),0,0,0};
  CHECK(HeadsetRouteNotify.Subscribe(NotifyContext,TestHeadsetRouteChanged,
      &HeadsetRouteNotifyCount,&NextNotifyToken,&BusyState)==STATUS_DEVICE_BUSY);
  CHECK(HeadsetRouteNotify.Unsubscribe(NotifyContext,NotifyToken+1)==STATUS_INVALID_PARAMETER);
  MTK_HEADSET_ROUTE_STATE BadIrql={sizeof(BadIrql),0,0,0};
  mIrql=DISPATCH_LEVEL;
  CHECK(HeadsetRoute.Query(RouteContext,&BadIrql)==STATUS_INVALID_DEVICE_STATE);
  mIrql=PASSIVE_LEVEL;
  BadIrql.Reserved=1;
  CHECK(HeadsetRoute.Query(RouteContext,&BadIrql)==STATUS_INVALID_PARAMETER);
  BadIrql.Reserved=0; BadIrql.Size=0;
  CHECK(HeadsetRoute.Query(RouteContext,&BadIrql)==STATUS_INVALID_PARAMETER);
  CHECK(PinsActive && !PinsSelections && !AccdetReads && !mDevice.Core.HeadsetArmed);
  Tick();
  CHECK(PinsActive && PinsSwap && PinsSelections==1 && !mDevice.Core.HeadsetArmed);
  CHECK(HeadsetRouteNotifyCount==NotifyBase+1 &&
        HeadsetRouteNotifyStates[NotifyBase].Flags==MTK_HEADSET_ROUTE_OUTPUT);
  Tick();
  CHECK(!mDevice.Core.HeadsetArmed && !mDevice.AccdetMicSeen);
  CHECK(HeadsetRouteNotifyCount==NotifyBase+1);
  PortAb=1; Tick();
  CHECK(mDevice.Core.HeadsetArmed && mDevice.AccdetMicSeen);
  Route=ReadHeadsetRoute();
  CHECK(Route.Flags==(MTK_HEADSET_ROUTE_OUTPUT|MTK_HEADSET_ROUTE_MIC));
  CHECK(HeadsetRouteNotifyCount==NotifyBase+2 &&
        HeadsetRouteNotifyStates[NotifyBase+1].Flags==Route.Flags);
  RouteSequence=Route.Sequence;
  AccdetSample=105; PortAb=0; Tick(); Tick();
  CHECK(PinsSelections==1 && mInbox[MtkButtonVolumeUp]);
  PortState.Flags=MTK_TYPEC_ACCESSORY_VBUS; ++PortState.Sequence; Tick();
  Route=ReadHeadsetRoute();
  CHECK(Route.Flags==(MTK_HEADSET_ROUTE_OUTPUT|MTK_HEADSET_ROUTE_MIC) &&
        Route.Sequence==RouteSequence &&
        HeadsetRouteNotifyCount==NotifyBase+2);
  PortState.Kind=MtkTypecAccessoryNone; ++PortState.Sequence; Tick();
  Route=ReadHeadsetRoute();
  CHECK(Route.Flags==0 && Route.Sequence>RouteSequence);
  CHECK(HeadsetRouteNotifyCount==NotifyBase+3 &&
        HeadsetRouteNotifyStates[NotifyBase+2].Flags==0);
  CHECK(!PinsActive && !PinsOpen && !PinsRefs && !mInbox[MtkButtonVolumeUp]);
  CHECK(HeadsetRouteNotify.Unsubscribe(NotifyContext,NotifyToken)==STATUS_SUCCESS);
  ULONG UnsubscribedCount=HeadsetRouteNotifyCount;
  PortState.Kind=MtkTypecAccessoryAudio; ++PortState.Sequence; AccdetSample=405;
  PortAb=1; Tick(); Tick();
  CHECK(PinsActive && !PinsSwap && PinsSelections==2);
  CHECK(HeadsetRouteNotifyCount==UnsubscribedCount);
  CHECK(ButtonsPortQueryRemove(TEST_PINS)==STATUS_SUCCESS && !PinsActive && !PinsRefs);
  ButtonsPortRemoved(TEST_PINS);
  ++PortState.Sequence; Tick(); PortRace=TRUE; Tick(); PortRace=FALSE;
  CHECK(!PinsActive && PinsSelections==2);
  Tick(); Tick();
  CHECK(PinsActive && !PinsSwap && PinsSelections==3);
  Tick(); CHECK(mDevice.Core.HeadsetArmed && mDevice.AccdetMicSeen);
  Route=ReadHeadsetRoute();
  CHECK(Route.Flags==(MTK_HEADSET_ROUTE_OUTPUT|MTK_HEADSET_ROUTE_MIC));
  RouteSequence=Route.Sequence;
  NotifyState.Size=sizeof(NotifyState);
  NotifyState.Reserved=0;
  NotifyState.Sequence=0;
  NotifyState.Flags=0;
  CHECK(HeadsetRouteNotify.Subscribe(NotifyContext,TestHeadsetRouteChanged,
      &HeadsetRouteNotifyCount,&NotifyToken,&NotifyState)==STATUS_SUCCESS);
  CHECK(NotifyToken && NotifyState.Flags==Route.Flags &&
        HeadsetRouteNotifyCount==UnsubscribedCount);
  PinsActive=FALSE; /* GPIO alone cycled through D3 and invalidated its lease. */
  Route=ReadHeadsetRoute();
  CHECK(Route.Flags==0 && Route.Sequence>RouteSequence);
  Tick();
  CHECK(HeadsetRouteNotifyCount==UnsubscribedCount+1 &&
        HeadsetRouteNotifyStates[UnsubscribedCount].Flags==0);
  CHECK(!mDevice.PinsToken && !mDevice.Core.HeadsetArmed && !mDevice.PortPolling);
  Run(320);
  CHECK(PinsActive && !PinsSwap && PinsSelections==4);
  Route=ReadHeadsetRoute();
  CHECK(Route.Flags==(MTK_HEADSET_ROUTE_OUTPUT|MTK_HEADSET_ROUTE_MIC));
  CHECK(HeadsetRouteNotifyCount==UnsubscribedCount+3 &&
        HeadsetRouteNotifyStates[UnsubscribedCount+1].Flags==MTK_HEADSET_ROUTE_OUTPUT &&
        HeadsetRouteNotifyStates[UnsubscribedCount+2].Flags==Route.Flags);
  ULONG BeforeD0Notify=HeadsetRouteNotifyCount;
  ExitD0();
  CHECK(HeadsetRouteNotifyCount==BeforeD0Notify+1 &&
        HeadsetRouteNotifyStates[BeforeD0Notify].Flags==0);
  Route=ReadHeadsetRoute();
  CHECK(Route.Flags==0);
  CHECK(HeadsetRouteNotify.Unsubscribe(NotifyContext,NotifyToken)==STATUS_SUCCESS);
  HeadsetRouteNotify.Header.InterfaceDereference(NotifyContext);
  HeadsetRoute.Header.InterfaceDereference(RouteContext);
  CHECK(!HeadsetRefs);
  Release();
  CHECK(!PinsActive && !PinsOpen && !PinsRefs && !PortRefs);
  PortPresent=PinsPresent=FALSE;
}

static void TestPortColdAccdet(void) {
  MTK_HEADSET_ROUTE_STATE Route;
  uint32_t OutputSequence,MicSequence;
  PVOID RouteContext;
  PortPresent=PinsPresent=ColdAccdet=TRUE;
  PortState.Size=sizeof(PortState); PortState.Sequence=200;
  PortState.Kind=MtkTypecAccessoryAudio; PortState.Flags=0;
  TrimStatus=AccdetResult=ConfigResult=MaliOk; AccdetSample=600; PortAb=0;
  ConfigStarts=ConfigStops=ConfigStopBusy=StateFail=0;
  Start(FALSE,MaliUnsupported);
  CHECK(HeadsetRoutePublications && HeadsetRoute.Query);
  RouteContext=HeadsetRoute.Header.Context;
  HeadsetRoute.Header.InterfaceReference(RouteContext);
  CHECK(HeadsetRefs==1);
  Route=ReadHeadsetRoute();
  CHECK(Route.Flags==0);
  CHECK(AccdetRunning && PinsActive && ConfigStarts==1 && !ConfigStops);
  Tick(); Tick();
  CHECK(mDevice.PinsReady && !PinsSwap && !mDevice.Core.HeadsetArmed);
  Route=ReadHeadsetRoute();
  CHECK(Route.Flags==MTK_HEADSET_ROUTE_OUTPUT);
  OutputSequence=Route.Sequence;
  Run(6100);
  CHECK(!AccdetRunning && PinsActive && mDevice.AccdetDormant && ConfigStops==1 && !mWrites);
  Route=ReadHeadsetRoute();
  CHECK(Route.Flags==MTK_HEADSET_ROUTE_OUTPUT && Route.Sequence==OutputSequence);
  PortState.Flags=MTK_TYPEC_ACCESSORY_VBUS; ++PortState.Sequence; Tick();
  CHECK(!AccdetRunning && PinsActive && mDevice.AccdetDormant && ConfigStops==1);
  Route=ReadHeadsetRoute();
  CHECK(Route.Flags==MTK_HEADSET_ROUTE_OUTPUT && Route.Sequence==OutputSequence);
  Run(100);
  CHECK(ConfigStarts==1);
  PortState.Kind=MtkTypecAccessoryNone; ++PortState.Sequence;
  Route=ReadHeadsetRoute();
  CHECK(Route.Flags==0 && Route.Sequence>OutputSequence);
  Tick();
  CHECK(!PinsActive && !mDevice.AccdetDormant && ConfigStops==1);
  PortState.Kind=MtkTypecAccessoryAudio; ++PortState.Sequence;
  ConfigDetach=TRUE; Tick(); ConfigDetach=FALSE;
  CHECK(!AccdetRunning && !PinsActive && ConfigStarts==2 && ConfigStops==2 && !mWrites);
  PortState.Kind=MtkTypecAccessoryAudio; ++PortState.Sequence; ConfigResult=MaliUnsupported;
  Tick();
  CHECK(!AccdetRunning && !PinsActive && ConfigStarts==3 && ConfigStops==2);
  Tick(); CHECK(ConfigStarts==3);
  ++PortState.Sequence; ConfigResult=MaliOk; PortAb=1; AccdetSample=105;
  Tick(); Tick(); Tick();
  CHECK(AccdetRunning && PinsActive && ConfigStarts==4 && mDevice.AccdetMicSeen);
  Route=ReadHeadsetRoute();
  CHECK(Route.Flags==(MTK_HEADSET_ROUTE_OUTPUT|MTK_HEADSET_ROUTE_MIC));
  MicSequence=Route.Sequence;
  Run(6100);
  CHECK(AccdetRunning && PinsActive && ConfigStarts==4 && ConfigStops==2);
  PortState.Flags=0; ++PortState.Sequence; Tick();
  CHECK(AccdetRunning && PinsActive && ConfigStarts==4 && ConfigStops==2 && mDevice.Core.HeadsetArmed);
  PortAb=0; Tick(); Tick();
  CHECK(mInbox[MtkButtonVolumeUp]);
  ConfigStopBusy=4;
  ExitD0();
  Route=ReadHeadsetRoute();
  CHECK(Route.Flags==0 && Route.Sequence>MicSequence);
  CHECK(AccdetRunning && mDevice.AccdetRestorePending && !PinsActive && ConfigStops==2);
  HeadsetRoute.Header.InterfaceDereference(RouteContext);
  CHECK(!HeadsetRefs);
  Release();
  CHECK(!AccdetRunning && !PinsActive && !mDevice.AccdetRestorePending && ConfigStops==3 &&
        !mInbox[MtkButtonVolumeUp]);
  PortPresent=PinsPresent=ColdAccdet=FALSE;
}

static void TestHeadsetMeasurement(void) {
  Start(FALSE,MaliUnsupported);
  PVOID C=Headset.Header.Context;
  ULONGLONG Token=0;
  USHORT Mv=0xdead;
  CHECK(Headset.ReadMillivolts && Headset.Begin(C,&Token)==STATUS_SUCCESS);
  AccdetReads=0;
  CHECK(Headset.ReadMillivolts(C,Token+1,0,&Mv)==STATUS_INVALID_PARAMETER);
  CHECK(Headset.ReadMillivolts(C,Token,256,&Mv)==STATUS_INVALID_PARAMETER);
  mIrql=DISPATCH_LEVEL;
  CHECK(Headset.ReadMillivolts(C,Token,0,&Mv)==STATUS_INVALID_DEVICE_STATE);
  mIrql=PASSIVE_LEVEL;
  CHECK(!AccdetReads && Mv==0xdead);
  AccdetResult=MaliUnsupported;
  CHECK(Headset.ReadMillivolts(C,Token,0,&Mv)==STATUS_NOT_SUPPORTED && Mv==0xdead);
  AccdetResult=MaliBusy;
  CHECK(Headset.ReadMillivolts(C,Token,0,&Mv)==STATUS_DEVICE_BUSY && Mv==0xdead);
  AccdetResult=MaliTimeout;
  CHECK(Headset.ReadMillivolts(C,Token,0,&Mv)==STATUS_IO_TIMEOUT && Mv==0xdead);
  AccdetResult=MaliOk;
  AccdetSample=100;
  for (USHORT T=0; T<256; ++T) {
    LONG Signed=T>128 ? (LONG)T-256 : T;
    LONG Offset=Signed>=0 ? Signed/2 : -((-Signed+1)/2);
    CHECK(Headset.ReadMillivolts(C,Token,T,&Mv)==STATUS_SUCCESS && Mv==100-Offset);
  }
  AccdetSample=12;
  CHECK(Headset.ReadMillivolts(C,Token,128,&Mv)==STATUS_SUCCESS && !Mv);
  UCHAR Key=0;
  MTK_HEADSET_SAMPLE S={1,1,0,0,0};
  CHECK(Headset.Report(C,Token,&S,&Key)==STATUS_SUCCESS);
  S.Ab=0; S.VoltageValid=1;
  AccdetSample=85;
  TrimReads=AccdetReads=0; Mv=0xdead; TrimStatus=MaliUnsupported;
  CHECK(Headset.ReadMillivolts(C,Token,MTK_HEADSET_TRIM_AUTO,&Mv)==STATUS_NOT_SUPPORTED &&
        Mv==0xdead && !AccdetReads && !mDevice.AccdetTrimValid);
  TrimStatus=MaliBusy;
  CHECK(Headset.ReadMillivolts(C,Token,MTK_HEADSET_TRIM_AUTO,&Mv)==STATUS_DEVICE_BUSY &&
        Mv==0xdead && !AccdetReads && !mDevice.AccdetTrimValid);
  TrimStatus=MaliOk;
  for(unsigned I=0;I<2;++I) {
    CHECK(Headset.ReadMillivolts(C,Token,MTK_HEADSET_TRIM_AUTO,&Mv)==STATUS_SUCCESS && Mv==80);
    CHECK(TrimReads==3 && mDevice.AccdetTrimValid && mDevice.AccdetTrim==10);
    S.Millivolts=Mv;
    CHECK(Headset.Report(C,Token,&S,&Key)==STATUS_SUCCESS);
    Tick();
  }
  CHECK(mInbox[MtkButtonVolumeUp] && Key==MtkHeadsetUp);
  CHECK(Headset.End(C,Token)==STATUS_SUCCESS);
  Tick();
  CHECK(!mInbox[MtkButtonVolumeUp] && Headset.ReadMillivolts(C,Token,10,&Mv)==STATUS_INVALID_PARAMETER);
  ExitD0();
  CHECK(Headset.ReadMillivolts(C,Token,0,&Mv)==STATUS_DEVICE_NOT_READY);
  Release();
  CHECK(!mDevice.AccdetTrimValid && !mDevice.AccdetTrim);
}

static void TestHeadsetMedia(void) {
  MTK_HEADSET_SAMPLE S = {1,1,0,1,79};
  UCHAR Key=0;
  ULONGLONG Token=0;
  MediaCreates=MediaStarts=MediaDeletes=MediaAccepted=MediaAttempts=0;
  Start(FALSE,MaliUnsupported);
  CHECK(!MediaCreates);
  PVOID C=Headset.Header.Context;
  CHECK(Headset.Begin(C,&Token)==STATUS_SUCCESS && MediaCreates==1 && MediaStarts==1);
  CHECK(Headset.Report(C,Token,&S,&Key)==STATUS_SUCCESS && !Key);
  S.Ab=0;
  CHECK(Headset.Report(C,Token,&S,&Key)==STATUS_SUCCESS && !MediaAttempts);
  Run(20);
  CHECK(Headset.Report(C,Token,&S,&Key)==STATUS_SUCCESS && Key==MtkHeadsetPlayPause);
  Run(100);
  CHECK(MediaAccepted==1 && MediaReports[0]==1 && !mWrites && !mPowerReports);
  FailMediaSubmit=TRUE;
  CHECK(Headset.End(C,Token)==STATUS_SUCCESS && mDevice.MediaReleasePending);
  CHECK(MediaAccepted==1 && mDevice.MediaDown);
  FailMediaSubmit=FALSE;
  Tick();
  CHECK(MediaAccepted==2 && !MediaReports[1] && !mDevice.MediaDown && !mDevice.MediaReleasePending);
  CHECK(Headset.Begin(C,&Token)==STATUS_SUCCESS && MediaCreates==1);
  S.Ab=1;
  CHECK(Headset.Report(C,Token,&S,&Key)==STATUS_SUCCESS);
  S.Ab=0;
  CHECK(Headset.Report(C,Token,&S,&Key)==STATUS_SUCCESS);
  Run(20);
  FailMediaSubmit=TRUE;
  CHECK(Headset.Report(C,Token,&S,&Key)==STATUS_SUCCESS && !mDevice.MediaDown);
  FailMediaSubmit=FALSE;
  Tick();
  CHECK(MediaAccepted==3 && MediaReports[2]);
  FailMediaSubmit=TRUE;
  ExitD0();
  CHECK(mDevice.MediaReleasePending);
  FailMediaSubmit=FALSE;
  CHECK(ButtonsD0Entry(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_SUCCESS);
  RunPendingWork();
  CHECK(MediaAccepted==4 && !MediaReports[3] && !mWrites && !mPowerReports);
  ExitD0();Release();
  CHECK(MediaDeletes==1 && !mDevice.Media);

  /* With VHF unavailable, headset volume and physical keys still work. */
  for (unsigned I=0; I<2; I++) {
    Start(FALSE,MaliUnsupported);
    C=Headset.Header.Context;
    FailMediaCreate=I==0; FailMediaStart=I==1;
    CHECK(Headset.Begin(C,&Token)==STATUS_SUCCESS && !mDevice.Media);
    S.Ab=1; S.Millivolts=80;
    CHECK(Headset.Report(C,Token,&S,&Key)==STATUS_SUCCESS);
    S.Ab=0;
    CHECK(Headset.Report(C,Token,&S,&Key)==STATUS_SUCCESS);
    Run(20);
    CHECK(Headset.Report(C,Token,&S,&Key)==STATUS_SUCCESS);
    RunPendingWork();
    CHECK(mInbox[MtkButtonVolumeUp] && !mPowerReports);
    ExitD0();Release();
    CHECK(!mInbox[MtkButtonVolumeUp]);
  }
  FailMediaCreate=FailMediaStart=FALSE;
  CHECK(MediaCreates==3 && MediaStarts==2 && MediaDeletes==2 && MediaAccepted==4);
}

static void TestPowerLevelOneWritePerPress(void) {
  uint32_t Reads;
  Start(FALSE, MaliUnsupported);
  CHECK(mQueries == 1 && mDevice.PmicMode == ButtonsPmicLevel && mAcquires == 0);
  CHECK(mDevice.Diag.PmicFirst.Source == MTK_BUTTONS_PMIC_SOURCE_LEVEL &&
        mDevice.Diag.PmicFirst.TopStatus == 0xffffU);
  SetKeys(MTK_BUTTON_STATE_POWER);
  Tick();
  CHECK(mWrites == 1 && mWriteLog[0] == MtkButtonPower && mPowerReports == 1);
  CHECK(mDevice.Diag.PmicLastEvent.TopStatus == 0xfffdU);
  Run(3000);
  SetKeys(0);
  Tick();
  CHECK(mWrites == 1 && mPowerReports == 1);
  SetKeys(MTK_BUTTON_STATE_POWER);
  Tick();
  SetKeys(0);
  Tick();
  CHECK(mWrites == 2 && mPowerReports == 2);
  CHECK(mDevice.Core.Presses[MTK_BUTTON_KEY_POWER] == 2 &&
        mDevice.Core.Releases[MTK_BUTTON_KEY_POWER] == 2);

  /* Read failures: no key change, recorded once, then recovered. */
  mRead16Status = MaliOffline;
  Reads = mDevice.Diag.PmicFailures;
  Run(200);
  CHECK(mDevice.PmicFailing && mDevice.Diag.PmicFailures - Reads == 10U &&
        CountEvents(MtkButtonsEventPmic, MTK_BUTTONS_PMIC_LEVEL, FALSE) == 1);
  CHECK((mLastRecord.Flags & MTK_BUTTONS_DIAG_PMIC_FAILING) != 0);
  mRead16Status = MaliOk;
  SetKeys(MTK_BUTTON_STATE_POWER);
  Tick();
  CHECK(!mDevice.PmicFailing && mPowerReports == 3);
  SetKeys(0);
  Tick();
  /* Volume keys keep working while the PMIC client faults. */
  mRead16Status = MaliFault;
  SetKeys(MTK_BUTTON_STATE_VOLUME_DOWN);
  Tick();
  SetKeys(0);
  Tick();
  CHECK(mInbox[MtkButtonVolumeDown] == 0 && mWrites == 5);
  mRead16Status = MaliOk;
  ExitD0();
  CHECK(mReleases == 0);
  Release();
}

static void TestPowerSnapshotPaths(void) {
  uint32_t Writes;
  Start(FALSE, MaliOk);
  CHECK(mQueries == 1 && mAcquires == 1 && mDevice.LeaseHeld && mDevice.LeaseToken == mToken);
  CHECK(mSnapshotReads == 1 && mAcks == 1 && !mDevice.SnapshotPending && mDevice.EventsClean);
  CHECK(mDevice.Diag.PmicFirst.Source == MTK_BUTTONS_PMIC_SOURCE_SNAPSHOT);
  /* A tap between two samples: up at both samples, press captured. */
  mGroupStatus = MTK_BUTTON_POWER_EVENT_MASK;
  Tick();
  CHECK(mWrites == 1 && mPowerReports == 1 && mDevice.Core.PowerTaps == 1 && mGroupStatus == 0);
  CHECK(CountEvents(MtkButtonsEventPowerTap, 0, TRUE) == 1);
  /* A level press with its capture: one press only. */
  mGroupStatus = MTK_BUTTON_POWER_EVENT_PRESSED;
  SetKeys(MTK_BUTTON_STATE_POWER);
  Tick();
  mGroupStatus = MTK_BUTTON_POWER_EVENT_RELEASED;
  SetKeys(0);
  Tick();
  CHECK(mPowerReports == 2 && mDevice.Core.PowerTaps == 1);

  /* Another PSC cause pending: the acknowledgement is refused, power is
     read from TOPSTATUS meanwhile and nothing is counted twice. */
  mGroupStatus = 0x0002U;
  Tick();
  CHECK(mDevice.SnapshotPending && !mDevice.EventsClean && mDevice.Diag.SnapshotAckBusy == 1);
  SetKeys(MTK_BUTTON_STATE_POWER);
  mGroupStatus |= MTK_BUTTON_POWER_EVENT_PRESSED;
  Tick();
  CHECK(mPowerReports == 3);
  SetKeys(0);
  mGroupStatus |= MTK_BUTTON_POWER_EVENT_RELEASED;
  Run(200);
  CHECK(mPowerReports == 3 && mDevice.SnapshotPending);
  mGroupStatus &= (uint16_t)~0x0002U;   /* sibling handled by its owner */
  /* Acknowledged on retry; the level press above is still captured, so the
     next snapshot is not trusted and it is not counted again. */
  Run(BUTTONS_ACK_RETRY_MS + 40U);
  CHECK(!mDevice.SnapshotPending && mGroupStatus == 0 && mDevice.EventsClean &&
        mPowerReports == 3 && mDevice.Core.PowerTaps == 1);
  CHECK(CountEvents(MtkButtonsEventPmic, MTK_BUTTONS_PMIC_ACK, FALSE) == 2); /* Busy, then Ok */
  mGroupStatus = MTK_BUTTON_POWER_EVENT_MASK;
  Tick();
  CHECK(mPowerReports == 4);

  /* Snapshot reads unavailable: TOPSTATUS fallback. */
  mSnapshotStatus = MaliOffline;
  SetKeys(MTK_BUTTON_STATE_POWER);
  Tick();
  SetKeys(0);
  Tick();
  CHECK(mPowerReports == 5 && !mDevice.EventsClean);
  mSnapshotStatus = MaliOk;
  Run(100);
  CHECK(mDevice.EventsClean && mPowerReports == 5);

  /* Ack reports Invalid: nothing left to acknowledge, reads continue. */
  mAckStatus = MaliInvalid;
  Tick();
  CHECK(!mDevice.SnapshotPending && mDevice.Diag.SnapshotAckFailures == 1);
  mAckStatus = MaliOk;
  Run(100);
  CHECK(mDevice.EventsClean);
  /* Ack fault: kept pending and retried, never two snapshots at once. */
  mAckStatus = MaliFault;
  Writes = mAcks;
  Run(BUTTONS_ACK_RETRY_MS * 2U);
  CHECK(mDevice.SnapshotPending && mAcks - Writes >= 2U && mAcks - Writes <= 4U);
  mAckStatus = MaliOk;
  Run(BUTTONS_ACK_RETRY_MS + 40U);
  CHECK(!mDevice.SnapshotPending);

  /* D0 exit with a pending acknowledgement: tried once, lease kept, D0Exit
     still succeeds; release retries both. */
  mAckStatus = MaliFault;
  Tick();
  CHECK(mDevice.SnapshotPending);
  ExitD0();
  CHECK(mDevice.LeaseHeld && mReleases == 0 && mDevice.Diag.D0Exits >= 1);
  mAckStatus = MaliOk;
  Release();
  CHECK(!mDevice.LeaseHeld && mReleases == 1 && !mLeaseHeld && !mClientSnapshotValid);

  /* Normal D0 exit releases the lease and the next D0 acquires again. */
  Start(FALSE, MaliOk);
  ExitD0();
  CHECK(!mDevice.LeaseHeld && mReleases == 1 && mDevice.Diag.LeaseReleaseResult == MaliOk);
  CHECK(ButtonsD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
  RunPendingWork();
  CHECK(mDevice.LeaseHeld && mAcquires == 2 && mQueries == 1);
  mReleaseStatus = MaliBusy;
  ExitD0();
  CHECK(mDevice.LeaseHeld && mDevice.Diag.LeaseReleaseResult == MaliBusy);
  mReleaseStatus = MaliOk;
  Release();
  CHECK(!mDevice.LeaseHeld && !mLeaseHeld);

  /* Query busy: retried after a second; lease busy: retried; lease fault:
     retried 1, 2, 4, 8, 16 and 32 s later with TOPSTATUS reads meanwhile,
     then TOPSTATUS reads for good. */
  Start(FALSE, MaliBusy);
  CHECK(mDevice.PmicMode == ButtonsPmicUnknown && mRead16Calls == 1);
  SetKeys(MTK_BUTTON_STATE_POWER);
  Tick();
  SetKeys(0);
  Tick();
  CHECK(mPowerReports == 1 && mQueries == 1);
  mQueryStatus = MaliOk;
  mAcquireStatus = MaliBusy;
  Run(BUTTONS_PMIC_RETRY_MS);
  CHECK(mQueries == 2 && mAcquires == 1 && !mDevice.LeaseHeld);
  mAcquireStatus = MaliFault;
  for (uint32_t I = 0; I < 100U && mAcquires == 1; ++I) Tick();
  CHECK(mAcquires == 2 && mDevice.PmicMode == ButtonsPmicSnapshot && !mDevice.LeaseHeld &&
        mDevice.LeaseFaults == 1);
  SetKeys(MTK_BUTTON_STATE_POWER);
  Tick();
  SetKeys(0);
  Tick();
  CHECK(mPowerReports == 2);
  Run(BUTTONS_PMIC_RETRY_MS - 3U * BUTTONS_POLL_MS);
  CHECK(mAcquires == 2);
  Tick();
  CHECK(mAcquires == 3 && mDevice.LeaseFaults == 2);
  /* A grant ends the count. */
  mAcquireStatus = MaliOk;
  Run(2U * BUTTONS_PMIC_RETRY_MS - BUTTONS_POLL_MS);
  CHECK(mAcquires == 3);
  Tick();
  CHECK(mAcquires == 4 && mDevice.LeaseHeld && !mDevice.LeaseFaults);
  /* A later fault gets the whole schedule again. */
  ExitD0();
  CHECK(!mDevice.LeaseHeld);
  mAcquireStatus = MaliFault;
  CHECK(ButtonsD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
  RunPendingWork();
  CHECK(mAcquires == 5 && !mDevice.LeaseHeld && mDevice.LeaseFaults == 1);
  for (uint32_t Retry = 0; Retry < BUTTONS_LEASE_FAULT_RETRIES; ++Retry) {
    CHECK(mDevice.PmicMode == ButtonsPmicSnapshot);
    Run((BUTTONS_PMIC_RETRY_MS << Retry) - BUTTONS_POLL_MS);
    CHECK(mAcquires == 5U + Retry);
    Tick();
    CHECK(mAcquires == 6U + Retry);
  }
  CHECK(mDevice.PmicMode == ButtonsPmicLevel);
  Run(BUTTONS_PMIC_RETRY_MS << BUTTONS_LEASE_FAULT_RETRIES);
  CHECK(mAcquires == 5U + BUTTONS_LEASE_FAULT_RETRIES && mQueries == 2);
  SetKeys(MTK_BUTTON_STATE_POWER);
  Tick();
  CHECK(mPowerReports == 3);
  SetKeys(0);
  /* Level mode from spent faults is not final: the next D0 entry queries
     again, and a query fault follows the same schedule. */
  ExitD0();
  mQueryStatus = MaliFault;
  mAcquireStatus = MaliOk;
  CHECK(ButtonsD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
  RunPendingWork();
  CHECK(mQueries == 3 && mDevice.PmicMode == ButtonsPmicUnknown && mDevice.LeaseFaults == 1);
  Run(BUTTONS_PMIC_RETRY_MS - BUTTONS_POLL_MS);
  CHECK(mQueries == 3);
  mQueryStatus = MaliOk;
  Tick();
  CHECK(mQueries == 4 && mDevice.PmicMode == ButtonsPmicSnapshot && mDevice.LeaseHeld &&
        mAcquires == 6U + BUTTONS_LEASE_FAULT_RETRIES && !mDevice.LeaseFaults);
  ExitD0();
  Release();

  /* Level mode for an unsupported answer stays across D0. */
  Start(FALSE, MaliUnsupported);
  CHECK(mDevice.PmicMode == ButtonsPmicLevel && mQueries == 1);
  ExitD0();
  mQueryStatus = MaliOk;
  CHECK(ButtonsD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
  RunPendingWork();
  Run(BUTTONS_PMIC_RETRY_MS);
  CHECK(mDevice.PmicMode == ButtonsPmicLevel && mQueries == 1 && !mAcquires);
  ExitD0();
  Release();
}

static void TestPowerKeyDrainInterface(void) {
  ULONG Reads, Acks, Enqueues, Writes, Reports;
  NTSTATUS Status;

  /* Active lease: capture/ACK stays in the owner; normal delivery is queued. */
  Start(FALSE, MaliOk);
  CHECK(PowerKeyPublications == 1 && PowerKey.DrainCapturedPowerKey != NULL &&
        mDevice.InD0 && mDevice.LeaseHeld);
  Reads = mSnapshotReads; Acks = mAcks; Enqueues = mWorkEnqueues;
  mIrql = DISPATCH_LEVEL;
  Status = PowerKey.DrainCapturedPowerKey(PowerKey.Header.Context);
  mIrql = PASSIVE_LEVEL;
  CHECK(Status == STATUS_INVALID_DEVICE_STATE && mSnapshotReads == Reads &&
        mAcks == Acks && mWorkEnqueues == Enqueues);
  Writes = mWrites; Reports = mPowerReports;
  mGroupStatus = MTK_BUTTON_POWER_EVENT_MASK;
  Status = PowerKey.DrainCapturedPowerKey(PowerKey.Header.Context);
  CHECK(Status == STATUS_SUCCESS && mSnapshotReads == Reads + 1U &&
        mAcks == Acks + 1U && mGroupStatus == 0 && !mDevice.SnapshotPending);
  CHECK(mDevice.Core.PowerTaps == 1 && mWrites == Writes &&
        mPowerReports == Reports && mWorkPending &&
        mWorkEnqueues == Enqueues + 1U && !mLockHeld);
  RunPendingWork();
  CHECK(mPowerReports == Reports + 1U && !mWorkPending && !mLockHeld);
  ExitD0();
  Release();

  /* Inactive D0 state refuses before touching the retained PMIC client. */
  Start(FALSE, MaliOk);
  ExitD0();
  Reads = mSnapshotReads; Acks = mAcks; Enqueues = mWorkEnqueues;
  Status = PowerKey.DrainCapturedPowerKey(PowerKey.Header.Context);
  CHECK(Status == STATUS_DEVICE_NOT_READY && mSnapshotReads == Reads &&
        mAcks == Acks && mWorkEnqueues == Enqueues && !mWorkPending);
  Release();

  /* Active device without the existing key lease refuses without sampling. */
  TestReset();
  mQueryStatus = MaliOk;
  mAcquireStatus = MaliOffline;
  SetResources(FALSE);
  CHECK(CreateDevice() == STATUS_SUCCESS && Prepare() == STATUS_SUCCESS);
  CHECK(ButtonsD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
  RunPendingWork();
  CHECK(mDevice.Active && mDevice.InD0 && !mDevice.LeaseHeld &&
        mDevice.PmicMode == ButtonsPmicSnapshot);
  Reads = mSnapshotReads; Acks = mAcks; Enqueues = mWorkEnqueues;
  Status = PowerKey.DrainCapturedPowerKey(PowerKey.Header.Context);
  CHECK(Status == STATUS_DEVICE_NOT_READY && mSnapshotReads == Reads &&
        mAcks == Acks && mWorkEnqueues == Enqueues && !mWorkPending);
  ExitD0();
  Release();

  /* A zero-timeout wait-lock attempt reports busy and makes no PMIC calls. */
  Start(FALSE, MaliOk);
  Reads = mSnapshotReads; Acks = mAcks; Enqueues = mWorkEnqueues;
  mLockHeld = TRUE;
  Status = PowerKey.DrainCapturedPowerKey(PowerKey.Header.Context);
  CHECK(Status == STATUS_DEVICE_BUSY && mLockHeld &&
        mSnapshotReads == Reads && mAcks == Acks &&
        mWorkEnqueues == Enqueues && !mWorkPending);
  mLockHeld = FALSE;
  ExitD0();
  Release();

  /* A sibling status makes ACK busy; the owner's retry clears only its bits. */
  Start(FALSE, MaliOk);
  mGroupStatus = (uint16_t)(0x0002U | MTK_BUTTON_POWER_EVENT_PRESSED);
  Status = PowerKey.DrainCapturedPowerKey(PowerKey.Header.Context);
  CHECK(Status == STATUS_DEVICE_BUSY && mDevice.SnapshotPending &&
        mClientSnapshotValid &&
        mGroupStatus == (uint16_t)(0x0002U | MTK_BUTTON_POWER_EVENT_PRESSED));
  mGroupStatus &= (uint16_t)~0x0002U; /* sibling owner handled its cause */
  Status = PowerKey.DrainCapturedPowerKey(PowerKey.Header.Context);
  CHECK(Status == STATUS_SUCCESS && !mDevice.SnapshotPending &&
        !mClientSnapshotValid && mGroupStatus == 0);
  RunPendingWork();
  ExitD0();
  Release();
}

static void TestTargetLifecycle(void) {
  uint32_t Queries;
  /* Interface missing at start: queries are throttled, presses wait. */
  TestReset();
  mInterfaceCount = 0;
  CHECK(CreateDevice() == STATUS_SUCCESS && Prepare() == STATUS_SUCCESS);
  CHECK(ButtonsD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
  RunPendingWork();
  CHECK(mInterfaceQueries == 1 && mInterfaceFrees == 1 && !mTargetOpen);
  CHECK(CountEvents(MtkButtonsEventTarget, MTK_BUTTONS_TARGET_NO_INTERFACE, FALSE) == 1);
  Run(BUTTONS_OPEN_RETRY_MS * 4U);
  CHECK(mInterfaceQueries >= 4U && mInterfaceQueries <= 5U && mInterfaceFrees == mInterfaceQueries);
  CHECK(CountEvents(MtkButtonsEventTarget, MTK_BUTTONS_TARGET_NO_INTERFACE, FALSE) == 1);
  SetKeys(MTK_BUTTON_STATE_VOLUME_UP);
  Tick();
  CHECK(mWrites == 0 && mDevice.Core.Count == 1);
  mInterfaceCount = 1;
  Run(BUTTONS_OPEN_RETRY_MS);
  CHECK(mTargetOpen && mWrites == 1 && mInbox[MtkButtonVolumeUp] == 1);
  SetKeys(0);
  Tick();
  CHECK(mWrites == 2 && mInbox[MtkButtonVolumeUp] == 0);

  /* A write the inbox driver did not take: target closed, reopened later
     and the same write delivered once. */
  mWriteFailuresLeft = 1;
  SetKeys(MTK_BUTTON_STATE_POWER);
  Tick();
  CHECK(!mTargetOpen && mDevice.Diag.WriteFailures == 1 &&
        mDevice.Diag.Keys[MTK_BUTTON_KEY_POWER].WriteFailures == 1 && mPowerReports == 0);
  CHECK(CountEvents(MtkButtonsEventTarget, MTK_BUTTONS_TARGET_CLOSED, FALSE) == 1);
  Run(BUTTONS_OPEN_RETRY_MS);
  CHECK(mTargetOpen && mPowerReports == 1 && mWriteAttempts == 4);
  Run(400);
  CHECK(mPowerReports == 1);
  SetKeys(0);
  Tick();

  /* Target gone for longer than the write age limit: dropped, never late. */
  mWriteFailuresLeft = 1000;
  SetKeys(MTK_BUTTON_STATE_POWER);
  Tick();
  SetKeys(0);
  Run(MTK_BUTTON_ACTION_MAX_AGE_MS + 600U);
  mWriteFailuresLeft = 0;
  Run(BUTTONS_OPEN_RETRY_MS + 100U);
  CHECK(mPowerReports == 1 && mDevice.Core.StaleDropped >= 1 && mDevice.Core.Count == 0);
  CHECK(CountEvents(MtkButtonsEventDropped, 0, TRUE) >= 1);
  ExitD0();
  Release();

  /* Several interfaces: none chosen, reported once, retried. */
  TestReset();
  mInterfaceCount = 2;
  CHECK(CreateDevice() == STATUS_SUCCESS && Prepare() == STATUS_SUCCESS);
  CHECK(ButtonsD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
  RunPendingWork();
  Run(BUTTONS_OPEN_RETRY_MS * 2U);
  CHECK(!mTargetOpen && mTargetOpens == 0 && mDevice.Diag.InterfaceCount == 2 &&
        CountEvents(MtkButtonsEventTarget, MTK_BUTTONS_TARGET_MANY, FALSE) == 1);
  /* Open refused (another writer holds it): retried, recorded once. */
  mInterfaceCount = 1;
  mTargetOpenStatus = STATUS_SHARING_VIOLATION;
  Run(BUTTONS_OPEN_RETRY_MS * 3U);
  CHECK(!mTargetOpen && mTargetOpens >= 2U &&
        mDevice.Diag.TargetOpenLastStatus == (uint32_t)STATUS_SHARING_VIOLATION &&
        CountEvents(MtkButtonsEventTarget, MTK_BUTTONS_TARGET_OPEN_FAILED, FALSE) == 1);
  mTargetOpenStatus = STATUS_SUCCESS;
  Run(BUTTONS_OPEN_RETRY_MS);
  CHECK(mTargetOpen);
  /* Failed interface query is just retried. */
  ExitD0();
  CHECK(!mTargetOpen && mTargetCloses >= 1);
  mInterfaceStatus = STATUS_INSUFFICIENT_RESOURCES;
  CHECK(ButtonsD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
  RunPendingWork();
  Queries = mInterfaceQueries;
  Run(BUTTONS_OPEN_RETRY_MS);
  CHECK(!mTargetOpen && mInterfaceQueries > Queries && mInterfaceFrees < mInterfaceQueries);
  mInterfaceStatus = STATUS_SUCCESS;
  Run(BUTTONS_OPEN_RETRY_MS);
  CHECK(mTargetOpen);
  ExitD0();
  Release();
}

static void TestTargetRemoval(void) {
  uint32_t Opens;
  Start(FALSE, MaliUnsupported);
  CHECK(mTargetOpen);
  /* Query remove, then cancelled: reopened with the stored settings. */
  CHECK(ButtonsTargetQueryRemove(TEST_TARGET) == STATUS_SUCCESS);
  CHECK(!mTargetOpen && mTargetQueryRemoveCloses == 1 && !mDevice.TargetOpen &&
        mDevice.TargetRemovalPending && mLastRecord.Reason == MtkButtonsDiagTarget);
  Opens = mInterfaceQueries;
  SetKeys(MTK_BUTTON_STATE_VOLUME_DOWN);
  Run(BUTTONS_OPEN_RETRY_MS * 2U);
  CHECK(mInterfaceQueries == Opens && mWrites == 0); /* no open while pending */
  ButtonsTargetRemoveCanceled(TEST_TARGET);
  CHECK(mTargetOpen && mTargetReopens == 1 && mDevice.TargetOpen && !mDevice.TargetRemovalPending);
  Tick();
  CHECK(mWrites == 1 && mInbox[MtkButtonVolumeDown] == 1);
  SetKeys(0);
  Tick();
  /* Query remove, then removed: opened again by interface once it returns. */
  CHECK(ButtonsTargetQueryRemove(TEST_TARGET) == STATUS_SUCCESS);
  mInterfaceCount = 0;
  ButtonsTargetRemoveComplete(TEST_TARGET);
  CHECK(!mTargetOpen && !mDevice.TargetRemovalPending && mDevice.Diag.TargetRemovals == 3);
  CHECK(CountEvents(MtkButtonsEventTarget, MTK_BUTTONS_TARGET_REMOVED, FALSE) == 1);
  Run(BUTTONS_OPEN_RETRY_MS);
  CHECK(!mTargetOpen);
  mInterfaceCount = 1;
  Opens = mTargetOpens;
  Run(BUTTONS_OPEN_RETRY_MS + 40U);
  CHECK(mTargetOpen && mTargetOpens == Opens + 1U);
  /* Reopen fails after a cancelled removal: closed, opened by name later. */
  CHECK(ButtonsTargetQueryRemove(TEST_TARGET) == STATUS_SUCCESS);
  mReopenStatus = STATUS_NO_SUCH_DEVICE;
  ButtonsTargetRemoveCanceled(TEST_TARGET);
  CHECK(!mTargetOpen && !mDevice.TargetOpen && !mDevice.TargetRemovalPending);
  Run(BUTTONS_OPEN_RETRY_MS + 40U);
  CHECK(mTargetOpen);
  ExitD0();
  Release();
}

static void TestKeypadRace(void) {
  Start(TRUE, MaliUnsupported);
  mTapDuringRead = TRUE;
  Tick();
  CHECK(!mTapDuringRead && mWrites == 2 && !mInbox[MtkButtonVolumeDown]);
  CHECK(mWriteLog[0] == MtkButtonVolumeDown && mWriteLog[1] == MtkButtonVolumeDown);
  Tick();
  CHECK(mWrites == 2 && mDevice.EdgeRead == mDevice.EdgeWrite);
  ExitD0();
  Release();
  for (unsigned Which = 0; Which < 2; ++Which) {
    TestReset();
    mQueryStatus = MaliUnsupported;
    SetResources(TRUE);
    if (Which) mRawDescriptors[0].Flags = CM_RESOURCE_MEMORY_READ_ONLY;
    else mTranslatedDescriptors[0].Flags = CM_RESOURCE_MEMORY_READ_ONLY;
    CHECK(CreateDevice() == STATUS_SUCCESS && Prepare() == STATUS_SUCCESS && !mDevice.KpdWritable);
    CHECK(ButtonsD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
    RunPendingWork();
    SetKeys(MTK_BUTTON_STATE_VOLUME_UP);
    Interrupt();
    mNowMs += 60;
    SetKeys(0);
    Interrupt();
    RunPendingWork();
    CHECK(!mKpdWrites && mWrites == 2 && !mInbox[MtkButtonVolumeUp]);
    ExitD0();
    Release();
  }
}

static void TestShortVolumeTap(void) {
  Start(TRUE, MaliUnsupported);
  SetKeys(MTK_BUTTON_STATE_VOLUME_UP);
  Interrupt();
  mNowMs += 60;
  SetKeys(0);
  Interrupt();
  CHECK(mWorkPending && !mWrites);
  RunPendingWork();
  CHECK(mWrites == 2 && mWriteLog[0] == MtkButtonVolumeUp &&
        mWriteLog[1] == MtkButtonVolumeUp && !mInbox[MtkButtonVolumeUp]);
  ExitD0();
  Release();
}

static void TestBufferedKeyEdges(void) {
  Start(TRUE, MaliUnsupported);
  /* Exercise ring wrap and identical edges within a single worker pass. */
  for (unsigned Tap = 0; Tap < 20; ++Tap) {
    SetKeys(MTK_BUTTON_STATE_VOLUME_DOWN);
    Interrupt(); Interrupt();
    mNowMs += 55;
    SetKeys(0);
    Interrupt();
    RunPendingWork();
    CHECK(mWrites == (Tap+1)*2 && !mInbox[MtkButtonVolumeDown]);
  }
  /* During overflow a previously delivered press must still be released. */
  SetKeys(MTK_BUTTON_STATE_VOLUME_UP);
  Interrupt();
  RunPendingWork();
  CHECK(mInbox[MtkButtonVolumeUp]);
  SetKeys(0);
  for (unsigned I = 0; I < BUTTONS_EDGE_SLOTS + 3; ++I) Interrupt();
  RunPendingWork();
  CHECK(!mInbox[MtkButtonVolumeUp] && mWrites == 42 && mDevice.Core.QueueOverflows == 1);
  /* Never replay taps after the driver's age limit. */
  SetKeys(MTK_BUTTON_STATE_VOLUME_DOWN);
  Interrupt();
  SetKeys(0);
  Interrupt();
  mNowMs += MTK_BUTTON_ACTION_MAX_AGE_MS + 1;
  RunPendingWork();
  CHECK(mWrites == 42 && !mInbox[MtkButtonVolumeDown] && mDevice.Core.StaleDropped >= 2);
  ExitD0();
  Release();

  /* A tap after D0 entry but before the first worker is real input. */
  TestReset();
  mQueryStatus = MaliUnsupported;
  SetResources(TRUE);
  CHECK(CreateDevice() == STATUS_SUCCESS && Prepare() == STATUS_SUCCESS);
  CHECK(ButtonsD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
  SetKeys(MTK_BUTTON_STATE_VOLUME_UP);
  Interrupt();
  mNowMs += 60;
  SetKeys(0);
  Interrupt();
  RunPendingWork();
  CHECK(mWrites == 2 && !mInbox[MtkButtonVolumeUp]);
  SetKeys(MTK_BUTTON_STATE_VOLUME_DOWN);
  Interrupt();
  ExitD0();
  SetKeys(0);
  CHECK(ButtonsD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
  RunPendingWork();
  CHECK(mWrites == 2 && !mInbox[MtkButtonVolumeDown]);
  ExitD0();
  Release();
}

static void TestInterruptCoalescingAndStorm(void) {
  uint32_t Runs, Enqueues;
  Start(TRUE, MaliUnsupported);
  CHECK(mDevice.InterruptPresent && mInterruptAlive);
  /* A key edge interrupt samples at once without waiting for the timer. */
  SetKeys(MTK_BUTTON_STATE_VOLUME_UP);
  Interrupt();
  CHECK(mDpcQueues == 1 && mWorkPending);
  RunPendingWork();
  CHECK(mWrites == 1 && mInbox[MtkButtonVolumeUp] == 1);
  SetKeys(0);
  /* Interrupts while the work item is queued or running coalesce. */
  Enqueues = mWorkEnqueues;
  Interrupt(); Interrupt(); Interrupt();
  CHECK(mWorkEnqueues == Enqueues + 1U);
  Runs = mDevice.Diag.WorkRuns;
  mInterruptDuringPmicRead = TRUE;
  RunPendingWork();
  CHECK(mDevice.Diag.WorkRuns == Runs + 2U && mWorkEnqueues == Enqueues + 1U);
  CHECK(mWrites == 2 && mInbox[MtkButtonVolumeUp] == 0);
  /* Storm: more than the limit in one window disables the interrupt; the
     keys keep working by polling. */
  {
    uint32_t Index;
    for (Index = 0; Index < BUTTONS_STORM_LIMIT + 50U; ++Index) {
      Interrupt();
      if ((Index & 31U) == 0) RunPendingWork();
    }
  }
  Run(BUTTONS_STORM_WINDOW_MS + 40U);
  CHECK(mInterruptDisables == 1 && mDevice.IrqDisabled && mDevice.Diag.IrqStormDisables == 1);
  CHECK(CountEvents(MtkButtonsEventIrqStorm, 0, TRUE) == 1);
  CHECK((mLastRecord.Flags & MTK_BUTTONS_DIAG_IRQ_DISABLED) != 0);
  Run(BUTTONS_STORM_WINDOW_MS * 2U);
  CHECK(mInterruptDisables == 1);
  SetKeys(MTK_BUTTON_STATE_VOLUME_DOWN);
  Tick();
  SetKeys(0);
  Tick();
  CHECK(mWrites == 4 && mInbox[MtkButtonVolumeDown] == 0);
  /* WDF keeps it disconnected across D0; polling carries on. A new
     interrupt object at the next PrepareHardware starts enabled. */
  ExitD0();
  CHECK(ButtonsD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
  RunPendingWork();
  CHECK(mDevice.IrqDisabled && (mLastRecord.Flags & MTK_BUTTONS_DIAG_IRQ_DISABLED) != 0);
  SetKeys(MTK_BUTTON_STATE_VOLUME_UP);
  Tick();
  SetKeys(0);
  Tick();
  CHECK(mWrites == 6 && mInbox[MtkButtonVolumeUp] == 0 && mInterruptDisables == 1);
  ExitD0();
  Release();
  CHECK(!mDevice.IrqDisabled && !mInterruptAlive);
  CHECK(Prepare() == STATUS_SUCCESS && mInterruptAlive);
  CHECK(ButtonsD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
  RunPendingWork();
  CHECK(!mDevice.IrqDisabled);
  /* Ordinary rates never trip it. */
  {
    uint32_t Index;
    for (Index = 0; Index < 200U; ++Index) { Interrupt(); Tick(); }
  }
  CHECK(mInterruptDisables == 1);
  /* After D0ExitPreInterruptsDisabled the ISR claims but queues nothing. */
  CHECK(ButtonsD0ExitPreInterruptsDisabled(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
  Enqueues = mWorkEnqueues;
  Runs = mDpcQueues;
  Interrupt();
  mIrql = DISPATCH_LEVEL;
  ButtonsTimer(TEST_TIMER);
  mIrql = PASSIVE_LEVEL;
  CHECK(mWorkEnqueues == Enqueues && mDpcQueues == Runs);
  CHECK(ButtonsD0Exit(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
  Release();
}

static void TestStuckAndDeadKeys(void) {
  Start(FALSE, MaliUnsupported);
  /* Volume held past the limit: released for Windows, then ignored until
     it is physically released. */
  SetKeys(MTK_BUTTON_STATE_VOLUME_UP);
  Tick();
  Run(MTK_BUTTON_VOLUME_HOLD_LIMIT_MS + 100U);
  CHECK(mWrites == 2 && mInbox[MtkButtonVolumeUp] == 0 &&
        mDevice.Core.HoldLimitReleases == 1 && CountEvents(MtkButtonsEventHoldLimit, 0, TRUE) == 1);
  Run(5000);
  CHECK(mWrites == 2);
  SetKeys(0);
  Tick();
  CHECK(mWrites == 2);
  SetKeys(MTK_BUTTON_STATE_VOLUME_UP);
  Tick();
  CHECK(mWrites == 3 && mInbox[MtkButtonVolumeUp] == 1);
  SetKeys(0);
  Tick();
  /* Power held for a long time: one press. */
  SetKeys(MTK_BUTTON_STATE_POWER);
  Run(MTK_BUTTON_VOLUME_HOLD_LIMIT_MS * 2U);
  CHECK(mPowerReports == 1);
  SetKeys(0);
  Tick();
  /* Matrix reads as all zero (block unclocked): no volume events, the
     power key still works, held volume released at the limit. */
  SetKeys(MTK_BUTTON_STATE_VOLUME_DOWN);
  Tick();
  CHECK(mInbox[MtkButtonVolumeDown] == 1);
  REG(0x04U) = REG(0x08U) = REG(0x0cU) = REG(0x10U) = REG(0x14U) = 0;
  Run(200);
  CHECK(mDevice.KpdInvalid && (mLastRecord.Flags & MTK_BUTTONS_DIAG_KPD_INVALID) != 0 &&
        mInbox[MtkButtonVolumeDown] == 1);
  mTopStatus = 0xfffdU;
  Tick();
  mTopStatus = 0xffffU;
  Tick();
  CHECK(mPowerReports == 2);
  Run(MTK_BUTTON_VOLUME_HOLD_LIMIT_MS);
  CHECK(mInbox[MtkButtonVolumeDown] == 0);
  SetKeys(0);
  Tick();
  CHECK(!mDevice.KpdInvalid);
  ExitD0();
  Release();
}

static void TestD0ExitAndReentry(void) {
  uint32_t Writes;
  /* Held volume released at D0 exit with the short timeout. */
  Start(FALSE, MaliUnsupported);
  SetKeys(MTK_BUTTON_STATE_VOLUME_UP | MTK_BUTTON_STATE_VOLUME_DOWN);
  Tick();
  CHECK(mInbox[MtkButtonVolumeUp] == 1 && mInbox[MtkButtonVolumeDown] == 1);
  ExitD0();
  CHECK(mWrites == 4 && mInbox[MtkButtonVolumeUp] == 0 && mInbox[MtkButtonVolumeDown] == 0);
  CHECK(mWriteTimeout[2] == -(LONGLONG)BUTTONS_EXIT_WRITE_TIMEOUT_MS * 10000LL);
  CHECK(mDevice.Diag.D0ExitDelivered == 2 && mDevice.Diag.D0ExitUndelivered == 0);
  CHECK(!mTargetOpen && mLastRecord.Reason == MtkButtonsDiagD0Exit &&
        (mLastRecord.Flags & MTK_BUTTONS_DIAG_IN_D0) == 0);
  /* Still held at the next D0: ignored until released. */
  CHECK(ButtonsD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
  RunPendingWork();
  Run(200);
  CHECK(mWrites == 4 && mDevice.Core.SuppressedAtBaseline == 2);
  SetKeys(0);
  Tick();
  SetKeys(MTK_BUTTON_STATE_VOLUME_UP);
  Tick();
  CHECK(mWrites == 5 && mInbox[MtkButtonVolumeUp] == 1);

  /* The release cannot be delivered at D0 exit: D0Exit still succeeds and
     the next D0 releases it in Windows as soon as the target opens. */
  mWriteFailuresLeft = 1;
  ExitD0();
  CHECK(mDevice.Diag.D0ExitUndelivered == 1 && mInbox[MtkButtonVolumeUp] == 1);
  SetKeys(0);
  CHECK(ButtonsD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
  RunPendingWork();
  Run(100);
  CHECK(mInbox[MtkButtonVolumeUp] == 0 && mDevice.Core.Resyncs >= 1 && mWrites == 6);

  /* D0 exit while a write is on its way: the worker stops after it. */
  SetKeys(MTK_BUTTON_STATE_VOLUME_DOWN);
  mD0ExitDuringWrite = TRUE;
  Tick();
  CHECK(mWrites == 7 && mDevice.Active == 0 && !mWorkPending);
  Writes = mWrites;
  CHECK(ButtonsD0ExitPreInterruptsDisabled(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
  CHECK(ButtonsD0Exit(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
  CHECK(mWrites == Writes + 1U && mInbox[MtkButtonVolumeDown] == 0);
  /* Release without D0 exit (surprise removal path) still cleans up. */
  SetKeys(0);
  CHECK(ButtonsD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
  RunPendingWork();
  CHECK(ButtonsD0ExitPreInterruptsDisabled(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
  Release();
  CHECK(!mTargetOpen && !mDevice.InD0 && mDevice.Registers == NULL &&
        mLastRecord.Reason == MtkButtonsDiagRelease);
}

static void TestDiagnosticRecord(void) {
  uint32_t Sets, Flushes, Index;
  Start(FALSE, MaliOk);
  CHECK(mLastRecord.Magic == MTK_BUTTONS_DIAG_MAGIC &&
        mLastRecord.Version == MTK_BUTTONS_DIAG_VERSION &&
        mLastRecord.Size == sizeof(MTK_BUTTONS_DIAG_RECORD));
  CHECK(mRegOpens == mRegCloses && mRegSets == mRegOpens);
  /* Heartbeats: every 2 s during the first 20 s, then every 60 s. */
  Run(BUTTONS_DIAG_FAST_UNTIL_MS);
  Sets = mRegSets;
  Flushes = mRegFlushes;
  Run(BUTTONS_DIAG_SLOW_MS);
  CHECK(mRegSets == Sets + 1U && mRegFlushes == Flushes &&
        mLastRecord.Reason == MtkButtonsDiagHeartbeat);
  CHECK(mLastRecord.TimerTicks > 3000U && mLastRecord.WorkRuns == mLastRecord.TimerTicks + 1U);
  CHECK(mLastRecord.MsSinceD0 > BUTTONS_DIAG_SLOW_MS + BUTTONS_DIAG_FAST_UNTIL_MS - 2100U &&
        mLastRecord.MsSinceD0 <= BUTTONS_DIAG_SLOW_MS + BUTTONS_DIAG_FAST_UNTIL_MS);
  /* A key event is written at once and flushed at most once a second. */
  Sets = mRegSets;
  SetKeys(MTK_BUTTON_STATE_POWER);
  Tick();
  CHECK(mRegSets == Sets + 1U && mRegFlushes == Flushes + 1U &&
        mLastRecord.Reason == MtkButtonsDiagEvent);
  CHECK(mLastRecord.Keys[MTK_BUTTON_KEY_POWER].Presses == 1 &&
        mLastRecord.Keys[MTK_BUTTON_KEY_POWER].Delivered == 1 &&
        mLastRecord.Writes == 1 && mLastRecord.LastWrite == ((uint32_t)MtkButtonPower |
        (1U << 8) | (1U << 24)) && mLastRecord.PmicLastEvent.TopStatus == 0xfffdU &&
        (mLastRecord.StageMask & (1U << MtkButtonsStageWrite)) != 0);
  {
    const MTK_BUTTONS_DIAG_EVENT *E =
      &mLastRecord.Events[(mLastRecord.EventCount - 1U) % MTK_BUTTONS_DIAG_EVENTS];
    CHECK(E->Kind == MtkButtonsEventWrite && E->Button == MtkButtonPower &&
          E->Status == STATUS_SUCCESS && E->TopStatus == 0xfffdU);
  }
  SetKeys(0);
  Tick();
  CHECK(mRegSets == Sets + 2U && mRegFlushes == Flushes + 1U && mDevice.DiagFlushPending);
  Run(BUTTONS_DIAG_FLUSH_MS - 40U);
  CHECK(mRegSets == Sets + 2U && mRegFlushes == Flushes + 1U);
  Run(40U);
  CHECK(mRegSets == Sets + 3U && mRegFlushes == Flushes + 2U && !mDevice.DiagFlushPending);
  Run(5000);
  CHECK(mRegSets == Sets + 3U);
  /* Ring wraps; count keeps going. */
  for (Index = 0; Index < 12U; ++Index) {
    SetKeys(MTK_BUTTON_STATE_VOLUME_UP);
    Tick();
    SetKeys(0);
    Tick();
  }
  CHECK(mLastRecord.EventCount > MTK_BUTTONS_DIAG_EVENTS &&
        mLastRecord.Keys[MTK_BUTTON_KEY_VOLUME_UP].Presses == 12 &&
        mLastRecord.Keys[MTK_BUTTON_KEY_VOLUME_UP].Delivered == 24);
  /* Never written above PASSIVE_LEVEL. */
  Sets = mRegSets;
  mIrql = DISPATCH_LEVEL;
  mLockHeld = TRUE;
  ButtonsDiagWrite(&mDevice, MtkButtonsDiagHeartbeat, TRUE);
  mLockHeld = FALSE;
  mIrql = PASSIVE_LEVEL;
  CHECK(mRegSets == Sets);
  /* Registry failures are recorded and change nothing else. */
  mRegOpenStatus = STATUS_ACCESS_DENIED;
  SetKeys(MTK_BUTTON_STATE_VOLUME_DOWN);
  Tick();
  CHECK(mDevice.Diag.DiagWriteStatus == (uint32_t)STATUS_ACCESS_DENIED &&
        mInbox[MtkButtonVolumeDown] == 1);
  mRegOpenStatus = STATUS_SUCCESS;
  SetKeys(0);
  Tick();
  CHECK(mLastRecord.DiagWriteStatus == (uint32_t)STATUS_ACCESS_DENIED &&
        mDevice.Diag.DiagWriteStatus == STATUS_SUCCESS);
  CHECK(mRegOpens == mRegCloses + 1U);
  ExitD0();
  Release();
  CHECK(mLastRecord.Prepares == 1 && mLastRecord.D0Entries == 1 && mLastRecord.D0Exits == 1 &&
        mLastRecord.Releases == 1 && mLastRecord.LeaseAcquires == 1 &&
        mLastRecord.LeaseReleaseResult == MaliOk);
}

/* Leaves a record covering every section for the offline decoder check. */
static void TestDecoderCapture(void) {
  Start(TRUE, MaliOk);
  SetKeys(MTK_BUTTON_STATE_VOLUME_UP);
  Interrupt();
  RunPendingWork();
  mGroupStatus = MTK_BUTTON_POWER_EVENT_MASK;
  SetKeys(0);
  Tick();
  SetKeys(MTK_BUTTON_STATE_VOLUME_DOWN | MTK_BUTTON_STATE_POWER);
  Tick();
  CHECK(mLastRecord.Reason == MtkButtonsDiagEvent &&
        mLastRecord.Keys[MTK_BUTTON_KEY_VOLUME_UP].Delivered == 2 &&
        mLastRecord.Keys[MTK_BUTTON_KEY_VOLUME_DOWN].Delivered == 1 &&
        mLastRecord.Keys[MTK_BUTTON_KEY_POWER].Delivered == 2 && mLastRecord.PowerTaps == 1 &&
        mLastRecord.IsrCalls == 1 && mLastRecord.InterruptVector == BUTTONS_KPD_GSIV &&
        (mLastRecord.Flags & (MTK_BUTTONS_DIAG_IN_D0 | MTK_BUTTONS_DIAG_TARGET_OPEN |
                              MTK_BUTTONS_DIAG_PMIC_SNAPSHOT | MTK_BUTTONS_DIAG_INTERRUPT)) ==
        (MTK_BUTTONS_DIAG_IN_D0 | MTK_BUTTONS_DIAG_TARGET_OPEN |
         MTK_BUTTONS_DIAG_PMIC_SNAPSHOT | MTK_BUTTONS_DIAG_INTERRUPT));
  CHECK(MtkButtonsDiagCapture.Magic == MTK_BUTTONS_DIAG_MAGIC &&
        MtkButtonsDiagCapture.Sequence == mLastRecord.Sequence);
}

int TestMain(void) {
  TestInstallWdfFunctions();
  TestDeviceAddAndFailures();
  TestResourceValidation();
  TestD0ProgramsKpdLikeStock();
  TestVolumeKeysThroughDriver();
  TestHeadsetVolumeThroughDriver();
  TestHeadsetMedia();
  TestPortColdAccdet();
  TestPortRoute();
  TestPortPolling();
  TestHeadsetMeasurement();
  TestPowerLevelOneWritePerPress();
  TestPowerSnapshotPaths();
  TestPowerKeyDrainInterface();
  TestTargetLifecycle();
  TestTargetRemoval();
  TestKeypadRace();
  TestShortVolumeTap();
  TestBufferedKeyEdges();
  TestInterruptCoalescingAndStorm();
  TestStuckAndDeadKeys();
  TestD0ExitAndReentry();
  TestDiagnosticRecord();
  TestDecoderCapture();
  return (int)mFailureLine;
}
