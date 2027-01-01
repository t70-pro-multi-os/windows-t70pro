/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Execute production UCX/KMDF callbacks from Driver.c as ARM64 PE code.
 * WDF, UCX, kernel objects/MMIO, and USB transfers are mocked. Root-port
 * suspend and resume scenarios also execute the actual MusbHostCore code.
 */
#include <ntifs.h>
#include <wdf.h>
#include <initguid.h>
#include <usbiodef.h>
#include <ucxclass.h>
#include <acpiioct.h>
#include <spb.h>
#include <Library/MtkUsbPhyCore.h>

static UCHAR UsbTestRead8(volatile UCHAR *Address);
static USHORT UsbTestRead16(volatile USHORT *Address);
static ULONG UsbTestRead32(PULONG Address);
static VOID UsbTestWrite8(volatile UCHAR *Address,UCHAR Value);
static VOID UsbTestWrite16(volatile USHORT *Address,USHORT Value);
static VOID UsbTestWrite32(PULONG Address,ULONG Value);
static PVOID UsbTestMapIoSpace(PHYSICAL_ADDRESS Address,SIZE_T Length,ULONG Flags);
static VOID UsbTestUnmapIoSpace(PVOID Base,SIZE_T Length);
static PVOID UsbTestMdlMap(PMDL Mdl,ULONG Priority);
static PVOID UsbTestPoolAlloc(POOL_FLAGS Flags,SIZE_T Bytes,ULONG Tag);
static VOID UsbTestPoolFree(PVOID Buffer,ULONG Tag);
static VOID UsbTestYield(VOID);
static NTSTATUS NTAPI UsbTestGetInterfaces(const GUID *Class,PDEVICE_OBJECT Physical,ULONG Flags,PZZWSTR *Paths);
static VOID UsbTestFreeInterfaces(PVOID Buffer);
static ULONGLONG UsbTestQueryTime(PULONGLONG Time);
static VOID UsbTestStall(ULONG Microseconds);
static ULONG UsbTestActiveProcessors(USHORT Group);
static NTSTATUS UsbTestDelayThread(KPROCESSOR_MODE Mode,BOOLEAN Alertable,PLARGE_INTEGER Interval);
static VOID UsbTestInitializeEvent(PRKEVENT Event,EVENT_TYPE Type,BOOLEAN State);
static LONG UsbTestSetEvent(PRKEVENT Event,KPRIORITY Priority,BOOLEAN Wait);
static VOID UsbTestClearEvent(PRKEVENT Event);
static NTSTATUS UsbTestWaitEvent(PVOID Object,KWAIT_REASON Reason,KPROCESSOR_MODE Mode,BOOLEAN Alertable,PLARGE_INTEGER Timeout);
static KIRQL UsbTestGetIrql(VOID);
static VOID UsbTestRaiseIrql(KIRQL NewIrql,PKIRQL OldIrql);
static VOID UsbTestLowerIrql(KIRQL NewIrql);
static PETHREAD UsbTestGetCurrentThread(VOID);
static BOOLEAN UsbTestIsSystemThread(PETHREAD Thread);
static VOID UsbTestInitializeSpinLock(PKSPIN_LOCK Lock);
static VOID UsbTestInitializeDpc(PRKDPC Dpc,PKDEFERRED_ROUTINE Routine,PVOID Context);
static VOID UsbTestAcquireSpinLock(PKSPIN_LOCK Lock,PKIRQL OldIrql);
static VOID UsbTestReleaseSpinLock(PKSPIN_LOCK Lock,KIRQL OldIrql);
static VOID UsbTestAcquireSpinLockAtDpc(PKSPIN_LOCK Lock);
static VOID UsbTestReleaseSpinLockFromDpc(PKSPIN_LOCK Lock);
static BOOLEAN UsbTestInsertQueueDpc(PKDPC Dpc,PVOID Arg1,PVOID Arg2);
static VOID UsbTestFlushDpcs(VOID);
static VOID UsbTestInitializeTimer(PKTIMER Timer);
static PEX_TIMER UsbTestAllocateTimer(PEXT_CALLBACK Callback,PVOID Context,ULONG Attributes);
static BOOLEAN UsbTestSetTimer(PEX_TIMER Timer,LONGLONG Due,LONGLONG Period,PEXT_SET_PARAMETERS Parameters);
static BOOLEAN UsbTestDeleteTimer(PEX_TIMER Timer,BOOLEAN Cancel,BOOLEAN Wait,PEXT_DELETE_PARAMETERS Parameters);
static LONG UsbTestCompareExchange(volatile LONG *Target,LONG Exchange,LONG Compare);
static LONG UsbTestExchange(volatile LONG *Target,LONG Value);
static LONG UsbTestIncrement(volatile LONG *Target);
static LONG UsbTestDecrement(volatile LONG *Target);
static NTSTATUS UsbTestCreateRegistryKey(ULONG Root,PWSTR Path);
static NTSTATUS UsbTestWriteRegistryValue(ULONG Root,PCWSTR Path,PCWSTR Name,ULONG Type,PVOID Data,ULONG Bytes);
static NTSTATUS UsbTestOpenKey(PHANDLE Key,ACCESS_MASK Access,POBJECT_ATTRIBUTES Attributes);
static NTSTATUS UsbTestCloseKey(HANDLE Key);
static NTSTATUS UsbTestQueryValueKey(HANDLE Key,PUNICODE_STRING Name,KEY_VALUE_INFORMATION_CLASS Class,
    PVOID Buffer,ULONG Length,PULONG Result);
static VOID UsbTestInitUnicodeString(PUNICODE_STRING String,PCWSTR Source);
static MTK_USB_PHY_STATUS UsbTestMtkUsbPhyCoreSetUsbMode(
    MTK_USB_PHY_CORE *Core,MTK_USB_PHY_USB_MODE Mode,
    const MTK_USB_PHY_HOST_TUNING *HostTuning);

#undef READ_REGISTER_UCHAR
#undef READ_REGISTER_USHORT
#undef READ_REGISTER_ULONG
#undef WRITE_REGISTER_UCHAR
#undef WRITE_REGISTER_USHORT
#undef WRITE_REGISTER_ULONG
#undef MmMapIoSpaceEx
#undef MmUnmapIoSpace
#undef MmGetSystemAddressForMdlSafe
#undef ExAllocatePool2
#undef ExFreePoolWithTag
#undef IoGetDeviceInterfaces
#undef ExFreePool
#undef KeQueryInterruptTimePrecise
#undef KeStallExecutionProcessor
#undef KeDelayExecutionThread
#undef KeInitializeEvent
#undef KeSetEvent
#undef KeClearEvent
#undef KeWaitForSingleObject
#undef KeGetCurrentIrql
#undef KeRaiseIrql
#undef KeLowerIrql
#undef KeInitializeSpinLock
#undef KeInitializeDpc
#undef KeAcquireSpinLock
#undef KeReleaseSpinLock
#undef KeAcquireSpinLockAtDpcLevel
#undef KeReleaseSpinLockFromDpcLevel
#undef KeInsertQueueDpc
#undef KeFlushQueuedDpcs
#undef ExAllocateTimer
#undef ExSetTimer
#undef ExDeleteTimer
#undef PsGetCurrentThread
#undef PsIsSystemThread
#undef YieldProcessor
#undef InterlockedCompareExchange
#undef InterlockedExchange
#undef InterlockedIncrement
#undef InterlockedDecrement
#undef RtlZeroMemory
#undef RtlCopyMemory
#define READ_REGISTER_UCHAR UsbTestRead8
#define READ_REGISTER_USHORT UsbTestRead16
#define READ_REGISTER_ULONG UsbTestRead32
#define WRITE_REGISTER_UCHAR UsbTestWrite8
#define WRITE_REGISTER_USHORT UsbTestWrite16
#define WRITE_REGISTER_ULONG UsbTestWrite32
#define MmMapIoSpaceEx UsbTestMapIoSpace
#define MmUnmapIoSpace UsbTestUnmapIoSpace
#define MmGetSystemAddressForMdlSafe(M,F) UsbTestMdlMap((M),(ULONG)(F))
#define ExAllocatePool2 UsbTestPoolAlloc
#define ExFreePoolWithTag UsbTestPoolFree
#define IoGetDeviceInterfaces UsbTestGetInterfaces
#define ExFreePool UsbTestFreeInterfaces
#define KeQueryInterruptTimePrecise UsbTestQueryTime
#define KeStallExecutionProcessor UsbTestStall
#define KeQueryActiveProcessorCountEx UsbTestActiveProcessors
#define KeDelayExecutionThread UsbTestDelayThread
#define KeInitializeEvent UsbTestInitializeEvent
#define KeSetEvent UsbTestSetEvent
#define KeClearEvent UsbTestClearEvent
#define KeWaitForSingleObject UsbTestWaitEvent
#define KeGetCurrentIrql UsbTestGetIrql
#define RtlCreateRegistryKey UsbTestCreateRegistryKey
#define RtlWriteRegistryValue UsbTestWriteRegistryValue
#define ZwOpenKey UsbTestOpenKey
#define ZwClose UsbTestCloseKey
#define ZwQueryValueKey UsbTestQueryValueKey
#define RtlInitUnicodeString UsbTestInitUnicodeString
#define KeRaiseIrql UsbTestRaiseIrql
#define KeLowerIrql UsbTestLowerIrql
#define KeInitializeSpinLock UsbTestInitializeSpinLock
#define KeInitializeDpc UsbTestInitializeDpc
#define KeAcquireSpinLock UsbTestAcquireSpinLock
#define KeReleaseSpinLock UsbTestReleaseSpinLock
#define KeAcquireSpinLockAtDpcLevel UsbTestAcquireSpinLockAtDpc
#define KeReleaseSpinLockFromDpcLevel UsbTestReleaseSpinLockFromDpc
#define KeInsertQueueDpc UsbTestInsertQueueDpc
#define KeFlushQueuedDpcs UsbTestFlushDpcs
#define ExAllocateTimer UsbTestAllocateTimer
#define ExSetTimer UsbTestSetTimer
#define ExDeleteTimer UsbTestDeleteTimer
#define PsGetCurrentThread UsbTestGetCurrentThread
#define PsIsSystemThread UsbTestIsSystemThread
#define YieldProcessor UsbTestYield
#define InterlockedCompareExchange UsbTestCompareExchange
#define InterlockedExchange UsbTestExchange
#define InterlockedIncrement UsbTestIncrement
#define InterlockedDecrement UsbTestDecrement
#define RtlZeroMemory(D,N) memset((D),0,(N))
#define RtlCopyMemory(D,S,N) memcpy((D),(S),(N))

#define MtkMusbPlatformCheckQuiescent UsbTestPlatformIdle
#define MtkMusbPlatformVerifyHostFifo UsbTestPlatformFifo
#define MtkMusbPlatformRestoreRetainedHostFifo UsbTestRestoreFifo
#define MtkMusbPlatformTakeOverHost UsbTestTakeOver
#define MtkMusbPlatformAcknowledgeIdleInterrupts UsbTestPlatformAck
#define MusbHostInitialize UsbTestMusbHostInitialize
#define MusbHostAdoptPortState UsbTestMusbHostAdoptPortState
#define MusbHostSetState UsbTestMusbHostSetState
#define MusbHostGetPortStatus UsbTestMusbHostGetPortStatus
#define MusbHostSetPortFeature UsbTestMusbHostSetPortFeature
#define MusbHostClearPortFeature UsbTestMusbHostClearPortFeature
#define MusbHostControlStart UsbTestMusbHostControlStart
#define MusbHostControlContinue UsbTestMusbHostControlContinue
#define MusbHostControlAbort UsbTestMusbHostControlAbort
#define MusbHostDataTransferRouted UsbTestMusbHostDataTransferRouted
#define MusbHostIsoOpen UsbTestMusbHostIsoOpen
#define MusbHostIsoArm UsbTestMusbHostIsoArm
#define MusbHostIsoArmTimed UsbTestMusbHostIsoArmTimed
#define MusbHostIsoResult UsbTestMusbHostIsoResult
#define MusbHostIsoStop UsbTestMusbHostIsoStop
#define MtkUsbPhyCoreSetUsbMode UsbTestMtkUsbPhyCoreSetUsbMode

#define MTK_USB_CONNECTOR_TEST 1
#define MTK_USB_CONNECTOR_TEST 1
static ULONG UsbTestDbgPrintEx(ULONG Component,ULONG Level,const char *Format,...) {
  UNREFERENCED_PARAMETER(Component);
  UNREFERENCED_PARAMETER(Level);
  UNREFERENCED_PARAMETER(Format);
  return 0;
}
#define DbgPrintEx UsbTestDbgPrintEx
#include "Driver.c"
#undef DbgPrintEx

int UsbIsochronousTestMain(void);
int UsbIsoSofTestMain(void);

#undef MusbHostGetPortStatus
#undef MusbHostSetPortFeature
#undef MusbHostClearPortFeature
#undef MusbHostControlStart
#undef MusbHostControlContinue
#undef MusbHostControlAbort
#undef MusbHostDataTransferRouted
#undef MusbHostInitialize
#undef MtkUsbPhyCoreSetUsbMode
MUSB_STATUS MusbHostInitialize(MUSB_HOST *,const MUSB_HOST_IO *,const MUSB_HOST_CONFIG *);
MUSB_STATUS MusbHostDataTransferRouted(MUSB_HOST *,uint8_t,uint8_t,uint8_t,uint8_t,uint16_t,uint8_t,void *,uint32_t,uint8_t *,uint32_t,const MUSB_HOST_ROUTE *,uint32_t *);
MUSB_STATUS MusbHostControlStart(MUSB_HOST *,MUSB_HOST_CONTROL *);
MUSB_STATUS MusbHostControlContinue(MUSB_HOST *,MUSB_HOST_CONTROL *);
MUSB_STATUS MusbHostControlAbort(MUSB_HOST *);
MUSB_STATUS MusbHostGetPortStatus(MUSB_HOST *,uint8_t,uint16_t *,uint16_t *);
MUSB_STATUS MusbHostSetPortFeature(MUSB_HOST *,uint8_t,uint8_t);
MUSB_STATUS MusbHostClearPortFeature(MUSB_HOST *,uint8_t,uint8_t);
MTK_USB_PHY_STATUS MtkUsbPhyCoreSetUsbMode(
    MTK_USB_PHY_CORE *,MTK_USB_PHY_USB_MODE,const MTK_USB_PHY_HOST_TUNING *);

static unsigned UsbTestFailure,UsbTestChecks;
static struct {
  const MUSB_HOST_ISO_PIPE *Pipe;
  ULONG Arms,Stops,StopFailures;
  ULONGLONG LastSof;
  USHORT Length,Reply;
  UCHAR Out[USB_ISO_MAX_INTERVAL_BYTES];
  BOOLEAN Armed,Ready;
} UsbTestIso;
static BOOLEAN UsbTestUseRealPort,UsbTestUseRealCoreData;
static MUSB_STATUS UsbTestRealCoreStatus;
static ULONG UsbTestRealCoreBytes;
static BOOLEAN UsbTestFailColdMode,UsbTestColdModeFailureObserved;
#define CHECK(X) do { UsbTestChecks++; if (!(X) && !UsbTestFailure) UsbTestFailure=__LINE__; } while (0)

static MTK_USB_PHY_STATUS UsbTestMtkUsbPhyCoreSetUsbMode(
    MTK_USB_PHY_CORE *Core,MTK_USB_PHY_USB_MODE Mode,
    const MTK_USB_PHY_HOST_TUNING *HostTuning) {
  if(UsbTestFailColdMode) {
    UsbTestColdModeFailureObserved=TRUE;
    CHECK(MtkUsbPhyCoreIsPowered(Core)&&Mode==MtkUsbPhyModeOtg&&HostTuning==NULL);
    return MtkUsbPhyIoError;
  }
  return MtkUsbPhyCoreSetUsbMode(Core,Mode,HostTuning);
}

#define TEST_DEVICE ((WDFDEVICE)(ULONG_PTR)0x101)
#define TEST_UCX ((UCXCONTROLLER)(ULONG_PTR)0x102)
#define TEST_ROOTHUB ((UCXROOTHUB)(ULONG_PTR)0x103)
#define TEST_WORKER ((WDFWORKITEM)(ULONG_PTR)0x104)
#define TEST_TIMER ((WDFTIMER)(ULONG_PTR)0x105)
#define TEST_TARGET ((WDFIOTARGET)(ULONG_PTR)0x106)
#define TEST_ENDPOINT ((UCXENDPOINT)(ULONG_PTR)0x107)
#define TEST_USBDEVICE ((UCXUSBDEVICE)(ULONG_PTR)0x108)
#define TEST_TT_HUB ((UCXUSBDEVICE)(ULONG_PTR)0x109)
#define TEST_MANAGEMENT ((WDFQUEUE)(ULONG_PTR)0x10a)
#define TEST_ROOT_INTERRUPT ((WDFQUEUE)(ULONG_PTR)0x10b)
#define TEST_RAW_RESOURCES ((WDFCMRESLIST)(ULONG_PTR)0x10c)
#define TEST_TRANSLATED_RESOURCES ((WDFCMRESLIST)(ULONG_PTR)0x10d)
#define TEST_TCPC_TARGET ((WDFIOTARGET)(ULONG_PTR)0x10e)
#define TEST_INTERRUPT ((WDFINTERRUPT)(ULONG_PTR)0x10f)
#define TEST_TC_WORKER ((WDFWORKITEM)(ULONG_PTR)0x110)
#define TEST_TC_TIMER ((WDFTIMER)(ULONG_PTR)0x111)
#define TEST_UCM_CONNECTOR ((UCMCONNECTOR)(ULONG_PTR)0x112)
#define TEST_BOARD_TARGETS 8
#define TEST_BOARD_TARGET_BASE ((ULONG_PTR)0x120)
#define TEST_BOARD_TARGET(N) ((WDFIOTARGET)(TEST_BOARD_TARGET_BASE+(N)))
#define TEST_BOARD_CONNECTION(N) (0x0000004200000010ULL+(N))
#define TEST_USB_DIRQL (DISPATCH_LEVEL+1)
#define TEST_REQUEST_BASE ((ULONG_PTR)0x2000)
#define TEST_CONTEXTS 64
#define TEST_QUEUES 16
#define TEST_REQUESTS 40
#define TEST_QUEUE_DEPTH 16
#define TEST_STOP_CALLBACKS 8

typedef struct { WDFOBJECT Handle; PVOID Context; } TEST_CONTEXT_MAP;
typedef struct {
  WDFREQUEST Handle;
  PVOID Argument;
  WDFQUEUE OriginQueue;
  USB_REQUEST Context;
  PFN_WDF_REQUEST_CANCEL Cancel;
  NTSTATUS CompletionStatus;
  ULONG_PTR CompletionInformation;
  ULONG CompletionCount;
  ULONG References;
  /* IrpCancelled: the I/O manager cancelled the IRP while the driver owned the
   * request and had not marked it cancelable. */
  BOOLEAN Allocated,Cancelled,IrpCancelled;
} TEST_REQUEST_SLOT;
typedef struct {
  WDFQUEUE Handle;
  USB_QUEUE Context;
  WDFREQUEST Requests[TEST_QUEUE_DEPTH];
  ULONG Count;
  BOOLEAN Started;
  EVT_WDF_IO_QUEUE_STATE *StopCallback;
  WDFCONTEXT StopContext;
} TEST_QUEUE_SLOT;
typedef struct {
  WDFQUEUE Queue;
  EVT_WDF_IO_QUEUE_STATE *Callback;
  WDFCONTEXT Context;
} TEST_STOP_SLOT;

static USB_CONTROLLER UsbTestController;
static USB_DEVICE UsbTestDevice,UsbTestHub;
static USB_ENDPOINT UsbTestEndpoint;
static USB_OBJECT UsbTestUcxObject,UsbTestRootObject,UsbTestWorkObject,UsbTestTimerObject;
static USB_OBJECT UsbTestTcWorkObject,UsbTestTcTimerObject;
static USB_QUEUE UsbTestManagementContext,UsbTestRootInterruptContext;
static TEST_CONTEXT_MAP UsbTestContexts[TEST_CONTEXTS];
static TEST_QUEUE_SLOT UsbTestQueues[TEST_QUEUES];
static TEST_REQUEST_SLOT UsbTestRequests[TEST_REQUESTS];
static TEST_STOP_SLOT UsbTestStops[TEST_STOP_CALLBACKS];
static ULONG UsbTestContextCount,UsbTestQueueCount,UsbTestRequestCount,UsbTestStopCount;
static ULONG UsbTestQueueCreates,UsbTestQueueCreateFailAt;
static ULONG UsbTestAddActive,UsbTestInterfaceCalls,UsbTestUcxCreates,UsbTestRootCreates,UsbTestDefaultQueues;
static NTSTATUS UsbTestInterfaceStatus;
/* The accessory interface as UsbAdd exposed it, and its client calls. */
static MTK_TYPEC_ACCESSORY_INTERFACE UsbTestAccInterface;
static const WCHAR UsbTestLegacyHardwareIds[]=L"ACPI\\HANA67AC\0";
static const WCHAR UsbTestUrsHardwareIds[]=L"URS\\hana67b3&host\0";
static PCWSTR UsbTestHardwareIds;
static size_t UsbTestHardwareIdBytes;
#define TEST_HARDWARE_IDS ((WDFMEMORY)(ULONG_PTR)0x63a)
static struct {
  NTSTATUS QueryStatus,AcquireStatus,ReadStatus;
  ULONG Queries,Refs,Acquires,Reads,Releases,PowerPath,Sample;
  BOOLEAN BadVersion,Clean;
  ULONGLONG Token;
  MTK_USB_ROLE_HOST_KICK *Kick;
  PVOID Context;
} UsbTestHost;
static MTK_TYPEC_DEVICE_PORT_INTERFACE UsbTestDevicePortInterface;
static ULONG UsbTestDevicePortQueries;
static NTSTATUS UsbTestDevicePortQueryStatus;
static MTK_TYPEC_ROLE_PORT_INTERFACE UsbTestRolePort;
static MTK_TYPEC_ROLE_PORT_STATE UsbTestRolePublished;
static ULONG UsbTestRolePortQueries,UsbTestRoleUpdates;
static ULONG UsbTestAccQueries,UsbTestAccWaits,UsbTestAccCallbacks;
static NTSTATUS UsbTestAccQueryStatus;
static LONGLONG UsbTestAccWaitedTimeout;
static MTK_TYPEC_ACCESSORY_STATE UsbTestAccSeen;
static ULONG UsbTestAccCallbackUs;
static ULONG UsbTestIoctlCalls;
static BOOLEAN UsbTestIoctlHandled;
static ULONG UsbTestDeviceCreates,UsbTestDeviceCallbacks;
static ULONG UsbTestIdleAssignments,UsbTestCompletionWaits;
static NTSTATUS UsbTestDeviceCreateStatus;
static WDF_PNPPOWER_EVENT_CALLBACKS UsbTestPowerCallbacks;
static NTSTATUS UsbTestQueueCreateStatus;
static WDFFUNC UsbTestWdfTable[WdfFunctionTableNumEntries];
const WDFFUNC *WdfFunctions=UsbTestWdfTable;
PWDF_DRIVER_GLOBALS WdfDriverGlobals;
BOOLEAN WdfClientVersionHigherThanFramework;
ULONG WdfStructureCount;
WDF_STRUCT_INFO WdfStructures;
PFN_UCXFUNC UcxFunctions[UcxFunctionTableNumEntries];
PUCX_DRIVER_GLOBALS UcxDriverGlobals;
UCMFUNC UcmFunctions[UcmFunctionTableNumEntries];
PUCM_DRIVER_GLOBALS UcmDriverGlobals;
static USB_OBJECT UsbTestUcmObject;
static struct {
  UCM_TYPEC_PARTNER Partner;
  UCM_TYPEC_CURRENT Current;
  ULONG Initializes,Creates,Attaches,Detaches,Directions,Powers,Contracts;
  ULONG SourceCaps,Rdo,SwapFailures,PowerSwapFailures;
  UCM_DATA_ROLE DataRole;
  UCM_POWER_ROLE PowerRole;
  BOOLEAN Created;
} UsbTestUcm;

static union {
  UCHAR Bytes[USB_BYTES];
  volatile ULONGLONG Words[USB_BYTES/sizeof(ULONGLONG)];
} UsbTestRegisterPage;
#define UsbTestRegisters (UsbTestRegisterPage.Bytes)
static ULONG UsbTestHandoff[16];
static ULONG UsbTestPhy[MTK_MUSB_PLATFORM_PHY_BYTES/sizeof(ULONG)];
static CM_PARTIAL_RESOURCE_DESCRIPTOR UsbTestRaw[8],UsbTestTranslated[8];
static struct {
  NTSTATUS OpenStatus,LockStatus,UnlockStatus,ReadStatus;
  ULONG Create,Open,Close,Delete,Locks,Unlocks,Reads,ReadStep,FailAt,ShortAt;
  ULONG FirstState,SecondState;
  BOOLEAN Created,Opened,Locked,WrongIdentity,Safe0V;
} UsbTestTcpc;
/* USB-C source board behind USB0's connections: HUSB311 registers with CC
 * and VBUS derived from the partner, SC8989x registers, and the GPIO48/86
 * output latches. NowMs is board time; VBUS needs DischargeMs to fall to
 * safe0V. */
enum { BoardNone, BoardSink1, BoardSink2, BoardCharger1, BoardCable2, BoardAma1 };
static struct {
  BOOLEAN Active,VbusOn,BoostFault,LoseGpioBeforeBoost;
  UCHAR Tcpc[256],Sc[256];
  UCHAR Pin48,Pin86,Mode48,Mode86,ChargerRp;
  ULONG Partner,NowMs,VbusOffAt,DischargeMs;
  ULONG FailTcpc,FailCharger,FailPin,FailMotp,FailRx,ScKey;
  BOOLEAN DetachOnDpdmWrite;
  ULONG Transfers,ChargerWrites,PinWrites,BoostPinWrites,MotpCalls;
  /* PD: transmissions (no partner answers them) and the last transmit buffer. */
  ULONG PdTransmits,PdHardResets;
  UCHAR PdTx[32];
  BOOLEAN PdAck;
  struct { UCHAR Device,Register,Value; } Log[128];
  ULONG LogCount;
  struct { BOOLEAN Created,Opened; ULONG Device; } Targets[TEST_BOARD_TARGETS];
  ULONG Opens[4],Closes[4];
  NTSTATUS OpenStatus[4];
} UsbTestBoard;
enum { GpioOne, GpioAbsent, GpioMultiple, GpioFailure, GpioNull };
static ULONG UsbTestGpioMode,UsbTestGpioQueries;
static BOOLEAN UsbTestNonSystem;
static PWSTR UsbTestGpioList;
/* Exercise the BAT0 implementation and the TCPC-only USB0 together against
 * the same SPB, GPIO and ACPI model. A recursive provider call would deadlock
 * in the kernel, so the mock explicitly refuses recursive acquisition. */
static BOOLEAN UsbTestChgLocked,UsbTestChgInputLocked;
/* UsbTestChgPollHolds: a BAT0 charger poll on another thread holds the
 * owner lock. A caller that would wait for it fails the test; a zero
 * timeout is refused, as WdfWaitLockAcquire does. */
static BOOLEAN UsbTestChgPollHolds;
static ULONG UsbTestChgRefusals;
static NTSTATUS UsbTestChgAcquire(const LONGLONG *Timeout) {
  if(UsbTestChgPollHolds && Timeout && !*Timeout) {
    UsbTestChgRefusals++;
    return STATUS_TIMEOUT;
  }
  CHECK(!UsbTestChgPollHolds && !UsbTestChgLocked);
  UsbTestChgLocked=TRUE;
  return STATUS_SUCCESS;
}
#undef KeQueryInterruptTime
#define KeQueryInterruptTime() UsbTestQueryTime(NULL)
#define WdfWaitLockAcquire(L,T) UsbTestChgAcquire(T)
#define WdfWaitLockRelease(L) do { CHECK(UsbTestChgLocked);UsbTestChgLocked=FALSE; } while(0)
#define WdfSpinLockAcquire(L) do { (void)(L);CHECK(!UsbTestChgInputLocked);UsbTestChgInputLocked=TRUE; } while(0)
#define WdfSpinLockRelease(L) do { CHECK(UsbTestChgInputLocked);UsbTestChgInputLocked=FALSE; } while(0)
#include "../MtkBattery/Charger.c"
static NTSTATUS UsbTestRestoreSink(MTK_BATTERY_CHARGER *Battery) {
  WdfWaitLockAcquire(Battery->Lock,NULL);
  NTSTATUS Status=ChgRestoreSinkLocked(Battery);
  WdfWaitLockRelease(Battery->Lock);
  return Status;
}
#undef WdfSpinLockRelease
#undef WdfSpinLockAcquire
#undef WdfWaitLockRelease
#undef WdfWaitLockAcquire
#undef KeQueryInterruptTime
static MTK_BATTERY_CHARGER UsbTestBat;
#define TEST_CHARGER_TARGET ((WDFIOTARGET)(ULONG_PTR)0x360)
static struct {
  USB_CHARGER_TARGET Object;
  MTK_CHARGER_CLIENT Client;
  MTK_CHARGER_INPUT Input;
  WDF_IO_TARGET_OPEN_PARAMS Callbacks;
  BOOLEAN Present,Created,Open,Bound,BadVersion,FailQuery,RejectEnable,Real;
  ULONG References,Binds,Unbinds,Reports,Ons,Offs;
} UsbTestCharger;

static ULONG UsbTestTcEnqueues,UsbTestTcFlushes,UsbTestTcTimerStarts,UsbTestTcTimerStops;
static LONGLONG UsbTestTcDue,UsbTestTimerDue;
static struct {
  WDF_INTERRUPT_CONFIG Config;
  NTSTATUS CreateStatus;
  ULONG Create,Delete,Pending;
  BOOLEAN Created,Connected,DropMaskWrite,DropL1Write;
  /* LiveCommon: L1INTS bit 2 follows INTRUSB & INTRUSBE, as on the
   * controller; CommonStuck keeps it asserted regardless. */
  BOOLEAN LiveCommon,CommonStuck;
} UsbTestInterrupt;
static ULONG UsbTestRawCount,UsbTestTranslatedCount,UsbTestMapCalls,UsbTestUnmapCalls,UsbTestMapFailAt;
static ULONG UsbTestMmioReads,UsbTestMmioWrites,UsbTestLastWriteOffset;
static BOOLEAN UsbTestDropPowerWrite,UsbTestDropSessionWrite;
static ULONG UsbTestDevctlWrites;
static ULONG UsbTestPhyWriteCount,UsbTestDropPhyWriteAt,UsbTestLoseHostAt;
static ULONG UsbTestPhyWriteOffsets[ARRAYSIZE(UsbPhyTuningFields)];
/* EP0 keeps its buffer while other endpoints allocate and free theirs. */
static UCHAR UsbTestPool[USB_MAX_TRANSFER],UsbTestPool2[65536];
static ULONG UsbTestPoolInUse; // bit 0 UsbTestPool, bit 1 UsbTestPool2
static ULONG UsbTestYieldCalls;
static PMDL UsbTestMdlMapFail;
static ULONG UsbTestMdlMapCalls,UsbTestExpectedProbeMaps;
static ULONG UsbTestClock,UsbTestWdfLockDepth,UsbTestIrql,UsbTestDpcQueued,UsbTestDpcFlushes;
static ULONG UsbTestTimerArms,UsbTestCompletionUs;
static VOID UsbTestRunDpc(VOID);
static WDFREQUEST UsbTestResubmitOnDpcComplete;
static ULONG UsbTestStallCalls,UsbTestDelayCalls;
static LONGLONG UsbTestDelayInterval;
static BOOLEAN UsbTestEndpointLockHeld;
static PETHREAD UsbTestThread=(PETHREAD)(ULONG_PTR)0x707;
static ULONG UsbTestWorkEnqueues,UsbTestWorkFlushes,UsbTestTimerStarts,UsbTestTimerStops;
static ULONG UsbTestQueueStarts,UsbTestQueuePurges,UsbTestForwardCalls,UsbTestRequeueCalls;
static WDFREQUEST UsbTestQueueStartDispatchRequest,UsbTestReentrantDisableRequest;
static ULONG UsbTestQueueStartDispatchCode,UsbTestQueueStartDispatches;
static BOOLEAN UsbTestReenterD0ExitOnQueueStart,UsbTestReenterD0ExitOnQueueStop,UsbTestReenterControllerResetOnQueueStart;
static BOOLEAN UsbTestReenterDisableOnRequestComplete;
static NTSTATUS UsbTestReentrantD0ExitStatus;
static BOOLEAN UsbTestReenterWorker;
static ULONG UsbTestResetCompleteCalls,UsbTestResetSequence,UsbTestResetFailedOrder,UsbTestResetCompleteOrder;
/* UcxControllerResetComplete calls with UcxCoordinated FALSE, and the power
 * action WdfDeviceGetSystemPowerAction reports to the power callbacks. */
static ULONG UsbTestStateLostCalls;
static POWER_ACTION UsbTestPowerAction;
typedef enum {
  ResetPogo, ResetTypecLostFifo, ResetNoClock, ResetNoRoute, ResetChangedCc, ResetBusyDma,
  ResetClockLost, ResetVbusLost, ResetStopping, ResetReentrantPower, ResetWaitingForVbus
} TEST_RESET_CASE;
static TEST_RESET_CASE UsbTestResetCase;
static ULONG UsbTestSwResetWrites,UsbTestResetWaits;
static BOOLEAN UsbTestResetCanDrain;
static ULONG UsbTestMarkCalls,UsbTestUnmarkCalls,UsbTestReferenceCalls,UsbTestDereferenceCalls;
static LONG UsbTestEndpointReferences,UsbTestDeviceReferences;
static ULONG UsbTestMdlMapsAtCore,UsbTestCoreInitCalls,UsbTestCoreAdoptCalls,UsbTestCoreStateCalls;
static ULONG UsbTestPortCalls,UsbTestPortFeatureCalls,UsbTestControlCalls,UsbTestDataCalls,UsbTestRealDataCalls;
static ULONG UsbTestLastTransferType;
static ULONG UsbTestUcxRootChanged,UsbTestUcxPurgeDoneCount,UsbTestUcxAbortDoneCount;
static ULONG UsbTestUcxEndpointCreateCalls,UsbTestUcxQueueBindCalls,UsbTestEndpointCallbacks;
static ULONG UsbTestPurgeCalls,UsbTestDirectCompletes,UsbTestDpcCompletes;
static ULONG UsbTestAcpiCalls,UsbTestAcpiVariant;
static ULONG UsbTestTypecCalls,UsbTestTypecSample;
static NTSTATUS UsbTestTypecStatus;
static ULONG UsbTestRouteCalls,UsbTestRouteArgument,UsbTestRouteReply;
static BOOLEAN UsbTestRoutePerPath;
static ULONG UsbTestRouteReplies[4];
static NTSTATUS UsbTestRouteStatus;
static BOOLEAN UsbTestTypecBadReply;
static ULONG UsbTestClockCalls,UsbTestClockIdentity,UsbTestAckCalls;
static NTSTATUS UsbTestClockStatus,UsbTestGateStatus;
static ULONG UsbTestGateCalls,UsbTestGateArgument,UsbTestGateReply;
static BOOLEAN UsbTestGateLatches,UsbTestGateBadReply;
static MTK_MUSB_PLATFORM_STATUS UsbTestTakeOverResult;
static ULONG UsbTestTakeOverCalls;
static ULONG UsbTestIdleCalls,UsbTestFifoCalls,UsbTestFifoRestores,UsbTestControllerFailed;
static MTK_MUSB_PLATFORM_STATUS UsbTestIdleResult,UsbTestFifoResult,UsbTestFifoRestoreResult;
static ULONG UsbTestExpectedCoreFlags;
static UCHAR UsbTestDevctlAfterFifo;
static BOOLEAN UsbTestDropVbusOnAck;
static ULONG UsbTestExpectedPortStatus,UsbTestExpectedPortChange;
static ULONG UsbTestExpectedRoute,UsbTestExpectedHubAddress,UsbTestExpectedHubPort,UsbTestExpectedMultiTt;
static ULONG UsbTestExpectedTransferLength,UsbTestExpectedTimeout,UsbTestExpectedEndpointAddress;
static UCHAR UsbTestExpectedOut[64],UsbTestLastSetup[8],UsbTestLastControlAddress;
static MUSB_STATUS UsbTestCoreResult,UsbTestCoreInitResult,UsbTestCoreStateResult;
static ULONG UsbTestCoreDone,UsbTestCancelInCore,UsbTestCancelAtUnmark,UsbTestExpectCoreData;
/* What another thread does while the worker is in the core: UCX resets the
 * endpoint of the EP1 slice; the I/O manager cancels the IRP of the EP0 step. */
static WDFREQUEST UsbTestResetInCore;
static BOOLEAN UsbTestCancelIrpInCore;
static ULONG UsbTestExpectedAdoptStatus,UsbTestExpectedAdoptChange;
static PFN_WDF_REQUEST_CANCEL UsbTestCurrentCancel;
static UCX_ENDPOINT_EVENT_CALLBACKS UsbTestEndpointEvents;
static BOOLEAN UsbTestEndpointEventsSeen;
static UCX_DEFAULT_ENDPOINT_EVENT_CALLBACKS UsbTestDefaultEndpointEvents;
static BOOLEAN UsbTestDefaultEndpointEventsSeen;
static USB_REQUEST *UsbTestLastAllocatedRequest;
static ULONG_PTR UsbTestLastRequestHandle;
static ULONG UsbTestLastEndpointQueueMode;

#pragma function(memcpy,memset)
void *memcpy(void *To,const void *From,size_t Length) {
  volatile UCHAR *D=To;const volatile UCHAR *S=From;
  while(Length--) *D++=*S++;
  return To;
}
void *memset(void *To,int Value,size_t Length) {
  volatile UCHAR *D=To;
  // By words where possible: clearing the mocks is a large part of a run.
  if(!((ULONG_PTR)To&7U)) for(;Length>=8U;Length-=8U,D+=8)
    *(volatile ULONGLONG *)D=(UCHAR)Value*0x0101010101010101ULL;
  while(Length--) *D++=(UCHAR)Value;
  return To;
}

static VOID UsbTestAddContext(WDFOBJECT Handle,PVOID Context) {
  ULONG I;
  for(I=0;I<UsbTestContextCount;I++) if(UsbTestContexts[I].Handle==Handle) {
    UsbTestContexts[I].Context=Context;return;
  }
  CHECK(UsbTestContextCount<TEST_CONTEXTS);
  if(UsbTestContextCount<TEST_CONTEXTS) {
    UsbTestContexts[UsbTestContextCount].Handle=Handle;
    UsbTestContexts[UsbTestContextCount].Context=Context;
    UsbTestContextCount++;
  }
}
static TEST_REQUEST_SLOT *UsbTestFindRequest(WDFREQUEST Handle) {
  ULONG I;
  for(I=0;I<UsbTestRequestCount;I++) if(UsbTestRequests[I].Handle==Handle) return &UsbTestRequests[I];
  return NULL;
}
static TEST_QUEUE_SLOT *UsbTestFindQueue(WDFQUEUE Handle) {
  ULONG I;
  for(I=0;I<UsbTestQueueCount;I++) if(UsbTestQueues[I].Handle==Handle) return &UsbTestQueues[I];
  return NULL;
}
static BOOLEAN UsbTestRemoveQueuedRequest(WDFQUEUE Handle,WDFREQUEST Request) {
  TEST_QUEUE_SLOT *Q=UsbTestFindQueue(Handle);ULONG I,J;
  if(!Q)return FALSE;
  for(I=0;I<Q->Count;I++)if(Q->Requests[I]==Request) {
    for(J=I+1;J<Q->Count;J++)Q->Requests[J-1]=Q->Requests[J];
    Q->Count--;return TRUE;
  }
  return FALSE;
}
static PVOID UsbTestContext(PWDF_DRIVER_GLOBALS Globals,WDFOBJECT Handle,PCWDF_OBJECT_CONTEXT_TYPE_INFO TypeInfo) {
  ULONG I;UNREFERENCED_PARAMETER(Globals);UNREFERENCED_PARAMETER(TypeInfo);
  for(I=0;I<UsbTestContextCount;I++) if(UsbTestContexts[I].Handle==Handle) return UsbTestContexts[I].Context;
  {
    TEST_REQUEST_SLOT *R=UsbTestFindRequest((WDFREQUEST)Handle);
    if(R&&R->Allocated)return &R->Context;
  }
  CHECK(0);return NULL;
}
static TEST_QUEUE_SLOT *UsbTestMakeQueue(WDFQUEUE Handle,USB_QUEUE *Context) {
  TEST_QUEUE_SLOT *Q;
  CHECK(UsbTestQueueCount<TEST_QUEUES);if(UsbTestQueueCount>=TEST_QUEUES)return NULL;
  Q=&UsbTestQueues[UsbTestQueueCount++];memset(Q,0,sizeof(*Q));Q->Handle=Handle;
  if(Context)Q->Context=*Context;
  UsbTestAddContext((WDFOBJECT)Handle,&Q->Context);return Q;
}
static WDFREQUEST UsbTestNewRequest(ULONG Index,PVOID Argument) {
  TEST_REQUEST_SLOT *R;
  CHECK(Index<TEST_REQUESTS);if(Index>=TEST_REQUESTS)return NULL;
  R=&UsbTestRequests[Index];memset(R,0,sizeof(*R));
  R->Handle=(WDFREQUEST)(TEST_REQUEST_BASE+((ULONG_PTR)Index*0x10));R->Argument=Argument;
  if(UsbTestRequestCount<=Index)UsbTestRequestCount=Index+1;
  return R->Handle;
}
/* A timed MUSB host model for the scheduling tests (UsbTestModel). It keeps
 * the indexed endpoint registers of EP1..EP8, their RX FIFOs and RXTOG, and
 * plays the devices behind them: an armed RX endpoint (REQPKT) receives its
 * device's next packet once the device has one and the endpoint's poll is
 * due (interrupt: RXINTERVAL frames from arming; bulk: at once; bulk with a
 * NAK limit ends with DATAERROR). Every MMIO access costs TEST_MMIO_NS of
 * simulated time and busy waits (stall, delay) cost theirs, so the clock
 * the driver reads measures its own work. TX packets complete at once. EP0
 * has one device behind it, which takes a SETUP packet at once and answers
 * any other token NakUs after it was issued. */
#define TEST_MMIO_NS 150U
#define TEST_MODEL_EPS 9U
#define TEST_MODEL_SOURCES 4U
typedef struct {
  USHORT RxCsr,RxMaxP,RxCount,TxCsr,TxMaxP;
  UCHAR RxType,RxInterval,TxType,TxInterval,Toggle;
  UCHAR TxToggle;     // TXTOG bit; flips with every packet sent
  ULONG TxPackets,TxData1; // packets sent, and bit n set: packet n went out as DATA1
  UCHAR TxFifoSize,RxFifoSize;
  USHORT TxFifoAddress,RxFifoAddress;
  UCHAR Fifo[512];
  ULONG FifoRead;
  ULONGLONG ArmedAt,ArmedUs; // RX request time, and total time with REQPKT set
  ULONG Requests,Packets;
} TEST_MODEL_EP;
typedef struct {
  UCHAR Address,Endpoint;   // device address and IN endpoint number
  USHORT Length;            // bytes per packet (short last packet: Last)
  USHORT Last;
  ULONG Pending;            // packets the device holds
  ULONGLONG ReadyAt;        // first packet available from this time
  ULONG Sent;
  UCHAR Seed;
} TEST_MODEL_SOURCE;
static BOOLEAN UsbTestModel,UsbTestDropFifoWrites;
/* Endpoint objects beyond TEST_ENDPOINT, for tests with several endpoints. */
static WDFOBJECT UsbTestExtraObjects[8];
static LONG UsbTestExtraRefs[8];
static ULONG UsbTestExtraCount;
static LONG *UsbTestExtraRef(WDFOBJECT Object) {
  for(ULONG I=0;I<UsbTestExtraCount;I++) if(UsbTestExtraObjects[I]==Object) return &UsbTestExtraRefs[I];
  return NULL;
}
static TEST_MODEL_EP UsbTestModelEp[TEST_MODEL_EPS];
static TEST_MODEL_SOURCE UsbTestModelSource[TEST_MODEL_SOURCES];
static struct {
  USHORT Csr,Length;          // Length: bytes the device has for an IN data stage
  UCHAR Count,Read;
  BOOLEAN Stall;
  ULONG Sent,Setups,OutLength;
  UCHAR Out[256],Address[8];  // SETUP and OUT bytes; the address of each SETUP
  ULONGLONG TokenAt,NakUs;
} UsbTestModelEp0;
static ULONG UsbTestModelNs,UsbTestStallUs;
static VOID UsbTestModelReset(VOID) {
  memset(UsbTestModelEp,0,sizeof(UsbTestModelEp));memset(UsbTestModelSource,0,sizeof(UsbTestModelSource));
  memset(&UsbTestModelEp0,0,sizeof(UsbTestModelEp0));
  UsbTestModelNs=0;UsbTestStallUs=0;UsbTestDropFifoWrites=FALSE;
}
static VOID UsbTestModelTick(VOID) {
  if(!UsbTestModel) return;
  UsbTestModelNs+=TEST_MMIO_NS;
  while(UsbTestModelNs>=1000U) {UsbTestModelNs-=1000U;UsbTestClock++;}
}
static TEST_MODEL_EP *UsbTestModelSelected(VOID) {
  UCHAR Index=UsbTestRegisters[0x0e];
  return (Index>=1&&Index<TEST_MODEL_EPS)?&UsbTestModelEp[Index]:NULL;
}
static TEST_MODEL_SOURCE *UsbTestModelSourceFor(ULONG Index) {
  USHORT Address=*(USHORT *)(UsbTestRegisters+0x484+8U*Index);
  UCHAR Endpoint=UsbTestModelEp[Index].RxType&0x0fU;
  for(ULONG I=0;I<TEST_MODEL_SOURCES;I++) {
    TEST_MODEL_SOURCE *S=&UsbTestModelSource[I];
    if(S->Endpoint && S->Endpoint==Endpoint && S->Address==(Address&0x7fU)) return S;
  }
  return NULL;
}
static VOID UsbTestModelDisarm(TEST_MODEL_EP *M) {
  if(M->RxCsr&0x0020U) {M->ArmedUs+=UsbTestClock-M->ArmedAt;M->RxCsr&=(USHORT)~0x0020U;}
}
/* Deliver what the device of an armed RX endpoint has by now. */
static VOID UsbTestModelAdvance(ULONG Index) {
  TEST_MODEL_EP *M=&UsbTestModelEp[Index];TEST_MODEL_SOURCE *S;ULONGLONG Due;
  UCHAR Type=(UCHAR)((M->RxType>>4)&3U);
  if(!(M->RxCsr&0x0020U) || (M->RxCsr&0x0001U)) return;
  S=UsbTestModelSourceFor(Index);
  // Interrupt: polled every RXINTERVAL frames (full/low speed) from arming.
  Due=M->ArmedAt;
  if(S && S->Pending && S->ReadyAt>Due) {
    if(Type==3U) {
      ULONGLONG Period=(ULONGLONG)(M->RxInterval?M->RxInterval:1U)*1000U;
      Due=M->ArmedAt+((S->ReadyAt-M->ArmedAt+Period-1U)/Period)*Period;
    } else Due=S->ReadyAt;
  }
  if(S && S->Pending && UsbTestClock>=Due) {
    USHORT Length=S->Pending==1U&&S->Last?S->Last:S->Length;
    for(ULONG I=0;I<Length&&I<sizeof(M->Fifo);I++) M->Fifo[I]=(UCHAR)(S->Seed+S->Sent+I);
    M->RxCount=Length;M->FifoRead=0;UsbTestModelDisarm(M);
    M->RxCsr|=0x0001U;M->Toggle^=1U;M->Packets++;S->Pending--;S->Sent++;
    return;
  }
  if(Type==2U && M->RxInterval>=2U &&
      UsbTestClock>=M->ArmedAt+((ULONGLONG)125U<<(M->RxInterval-1U))) {
    UsbTestModelDisarm(M);M->RxCsr|=0x0008U; // NAK limit: DATAERROR
  }
}
static ULONG UsbTestModelEp0Read(ULONG Offset,ULONG Width) {
  USHORT Csr=UsbTestModelEp0.Csr;ULONG Value=0,Left;
  if(Offset==0x20U) {
    for(ULONG I=0;I<Width;I++) {
      CHECK(UsbTestModelEp0.Read<UsbTestModelEp0.Count);
      Value|=(ULONG)(UCHAR)(0x30U+UsbTestModelEp0.Sent+UsbTestModelEp0.Read++)<<(8U*I);
    }
    return Value;
  }
  if((Csr&0x0022U)&&((Csr&0x0008U)||UsbTestClock-UsbTestModelEp0.TokenAt>=UsbTestModelEp0.NakUs)) {
    if(UsbTestModelEp0.Stall&&!(Csr&0x0008U)) Csr=0x0004U;
    else if(!(Csr&0x0020U)) Csr&=(USHORT)~0x080aU; // SETUP or OUT packet taken
    else {
      Left=UsbTestModelEp0.Length-UsbTestModelEp0.Sent;
      if(!(Csr&0x0040U)) UsbTestModelEp0.Count=(UCHAR)(Left<64U?Left:64U);
      Csr=(USHORT)((Csr&0x0040U)|0x0001U);
    }
    UsbTestModelEp0.Csr=Csr;
  }
  return Offset==0x12U?Csr:Offset==0x18U?UsbTestModelEp0.Count:0U;
}
static VOID UsbTestModelEp0Write(ULONG Offset,ULONG Width,ULONG Value) {
  if(Offset==0x20U) for(ULONG I=0;I<Width;I++) {
    CHECK(UsbTestModelEp0.OutLength<sizeof(UsbTestModelEp0.Out));
    UsbTestModelEp0.Out[UsbTestModelEp0.OutLength++%sizeof(UsbTestModelEp0.Out)]=(UCHAR)(Value>>(8U*I));
  }
  if(Offset==0x20U) return;
  UsbTestModelEp0.Csr=(USHORT)((Value&0x0100U)?0U:Value); // FLUSHFIFO
  if(!(Value&0x0122U)) return;
  UsbTestModelEp0.TokenAt=UsbTestClock;
  UsbTestModelEp0.Sent+=UsbTestModelEp0.Count;UsbTestModelEp0.Count=UsbTestModelEp0.Read=0;
  if(Value&0x0008U) {
    UsbTestModelEp0.Sent=0;UsbTestModelEp0.Address[UsbTestModelEp0.Setups++%8U]=UsbTestRegisters[0x480];
  }
}
static BOOLEAN UsbTestModelRead(ULONG Offset,ULONG Width,ULONG *Value) {
  TEST_MODEL_EP *M;
  if(!UsbTestModel) return FALSE;
  UsbTestModelTick();
  if(Offset>=0x10U&&Offset<0x20U) {
    ULONG Index=UsbTestRegisters[0x0e];M=UsbTestModelSelected();
    if(!M && Offset!=0x12U && Offset!=0x18U) return FALSE; // the plain register page
    if(!M) {*Value=UsbTestModelEp0Read(Offset,Width);return TRUE;}
    UsbTestModelAdvance(Index);
    switch(Offset) {
    case 0x10:*Value=M->TxMaxP;return TRUE;
    case 0x12:*Value=M->TxCsr;return TRUE;
    case 0x14:*Value=M->RxMaxP;return TRUE;
    case 0x16:*Value=M->RxCsr;return TRUE;
    case 0x18:*Value=M->RxCount;return TRUE;
    case 0x1a:*Value=M->TxType;return TRUE;
    case 0x1b:*Value=M->TxInterval;return TRUE;
    case 0x1c:*Value=M->RxType;return TRUE;
    case 0x1d:*Value=M->RxInterval;return TRUE;
    default:*Value=0;return TRUE;
    }
  }
  if(Offset>=0x62U&&Offset<=0x66U) {
    M=UsbTestModelSelected();
    if(!M) return FALSE;
    switch(Offset) {
    case 0x62:*Value=M->TxFifoSize;return TRUE;
    case 0x63:*Value=M->RxFifoSize;return TRUE;
    case 0x64:*Value=M->TxFifoAddress;return TRUE;
    case 0x66:*Value=M->RxFifoAddress;return TRUE;
    }
  }
  if(Offset==0x20U) {*Value=UsbTestModelEp0Read(Offset,Width);return TRUE;}
  if(Offset>=0x24U&&Offset<0x20U+4U*TEST_MODEL_EPS) {
    M=&UsbTestModelEp[(Offset-0x20U)/4U];*Value=0;
    for(ULONG I=0;I<Width;I++) {
      CHECK(M->FifoRead<M->RxCount);
      if(M->FifoRead<sizeof(M->Fifo)) *Value|=(ULONG)M->Fifo[M->FifoRead]<<(8U*I);
      M->FifoRead++;
    }
    return TRUE;
  }
  if(Offset==0x80U) {
    *Value=0;
    for(ULONG I=1;I<TEST_MODEL_EPS;I++) *Value|=(ULONG)UsbTestModelEp[I].Toggle<<I;
    return TRUE;
  }
  return FALSE;
}
static BOOLEAN UsbTestModelWrite(ULONG Offset,ULONG Width,ULONG Value) {
  TEST_MODEL_EP *M;
  if(!UsbTestModel) return FALSE;
  UsbTestModelTick();
  if(Offset==0x20U||(Offset==0x12U&&!UsbTestModelSelected())) {
    UsbTestModelEp0Write(Offset,Width,Value);return TRUE;
  }
  if(Offset>=0x10U&&Offset<0x20U) {
    M=UsbTestModelSelected();
    if(!M) return FALSE;
    switch(Offset) {
    case 0x10:M->TxMaxP=(USHORT)Value;return TRUE;
    case 0x12:
      if(Value&0x0001U) { // TXPKTRDY: the packet is sent and acknowledged
        if(M->TxToggle&&M->TxPackets<32U) M->TxData1|=1UL<<M->TxPackets;
        M->TxPackets++;M->TxToggle^=1U;
      }
      M->TxCsr=(USHORT)(Value&~0x00afU);return TRUE; // FIFO empty
    case 0x14:M->RxMaxP=(USHORT)Value;return TRUE;
    case 0x16: {
      USHORT Old=M->RxCsr,New;
      // RXPKTRDY, ERROR, DATAERROR and RXSTALL clear when written as zero.
      New=(USHORT)((Old&0x004dU&Value)|(Value&~0x005dU));
      if(Value&0x0010U) {New&=(USHORT)~0x0001U;M->RxCount=0;M->FifoRead=0;} // FLUSHFIFO
      if((New&0x0020U)&&!(Old&0x0020U)) {M->ArmedAt=UsbTestClock;M->Requests++;}
      if(!(New&0x0020U)&&(Old&0x0020U)) M->ArmedUs+=UsbTestClock-M->ArmedAt;
      M->RxCsr=New;
      return TRUE;
    }
    case 0x1a:M->TxType=(UCHAR)Value;return TRUE;
    case 0x1b:M->TxInterval=(UCHAR)Value;return TRUE;
    case 0x1c:M->RxType=(UCHAR)Value;return TRUE;
    case 0x1d:M->RxInterval=(UCHAR)Value;return TRUE;
    default:return TRUE;
    }
  }
  if(Offset>=0x62U&&Offset<=0x66U) {
    M=UsbTestModelSelected();
    if(!M) return FALSE;
    switch(Offset) {
    case 0x62:if(!UsbTestDropFifoWrites) M->TxFifoSize=(UCHAR)Value;return TRUE;
    case 0x63:if(!UsbTestDropFifoWrites) M->RxFifoSize=(UCHAR)Value;return TRUE;
    case 0x64:if(!UsbTestDropFifoWrites) M->TxFifoAddress=(USHORT)Value;return TRUE;
    case 0x66:if(!UsbTestDropFifoWrites) M->RxFifoAddress=(USHORT)Value;return TRUE;
    }
  }
  if(Offset>=0x20U&&Offset<0x20U+4U*TEST_MODEL_EPS) return TRUE; // TX FIFO data
  if(Offset==0x80U) {
    for(ULONG I=1;I<TEST_MODEL_EPS;I++)
      if(Value&(1UL<<(I+16U))) UsbTestModelEp[I].Toggle=(UCHAR)((Value>>I)&1U);
    return TRUE;
  }
  if(Offset==0x84U) {
    for(ULONG I=1;I<TEST_MODEL_EPS;I++)
      if(Value&(1UL<<(I+16U))) UsbTestModelEp[I].TxToggle=(UCHAR)((Value>>I)&1U);
    return TRUE;
  }
  return FALSE;
}
/* Total time each RX endpoint spent with a request outstanding, now. */
static ULONGLONG UsbTestModelArmedUs(ULONG Index) {
  TEST_MODEL_EP *M=&UsbTestModelEp[Index];
  return M->ArmedUs+((M->RxCsr&0x0020U)?UsbTestClock-M->ArmedAt:0U);
}

static VOID UsbTestInitController(VOID) {
  memset(&UsbTestController,0,sizeof(UsbTestController));
  KeInitializeEvent(&UsbTestController.Charger.Gate,SynchronizationEvent,TRUE);
  memset(&UsbTestDevice,0,sizeof(UsbTestDevice));memset(&UsbTestHub,0,sizeof(UsbTestHub));
  memset(&UsbTestEndpoint,0,sizeof(UsbTestEndpoint));memset(&UsbTestUcxObject,0,sizeof(UsbTestUcxObject));
  memset(&UsbTestRootObject,0,sizeof(UsbTestRootObject));memset(&UsbTestWorkObject,0,sizeof(UsbTestWorkObject));
  memset(&UsbTestTimerObject,0,sizeof(UsbTestTimerObject));memset(&UsbTestManagementContext,0,sizeof(UsbTestManagementContext));
  memset(&UsbTestRootInterruptContext,0,sizeof(UsbTestRootInterruptContext));
  memset(UsbTestContexts,0,sizeof(UsbTestContexts));memset(UsbTestQueues,0,sizeof(UsbTestQueues));
  memset(UsbTestRequests,0,sizeof(UsbTestRequests));memset(UsbTestStops,0,sizeof(UsbTestStops));
  UsbTestContextCount=UsbTestQueueCount=UsbTestRequestCount=UsbTestStopCount=0;
  UsbTestQueueCreates=UsbTestQueueCreateFailAt=0;UsbTestQueueCreateStatus=STATUS_INSUFFICIENT_RESOURCES;
  UsbTestAddActive=UsbTestInterfaceCalls=UsbTestUcxCreates=UsbTestRootCreates=UsbTestDefaultQueues=0;
  UsbTestInterfaceStatus=STATUS_SUCCESS;
  UsbTestAccQueries=UsbTestAccWaits=UsbTestAccCallbacks=UsbTestAccCallbackUs=0;
  UsbTestAccQueryStatus=STATUS_SUCCESS;UsbTestAccWaitedTimeout=0;
  UsbTestHardwareIds=UsbTestLegacyHardwareIds;
  UsbTestHardwareIdBytes=sizeof(UsbTestLegacyHardwareIds);
  memset(&UsbTestHost,0,sizeof(UsbTestHost));
  UsbTestHost.PowerPath=MTK_MUSB_PLATFORM_POWER_PATH_ID_LOW_HUB;
  UsbTestDevicePortQueryStatus=STATUS_SUCCESS;UsbTestDevicePortQueries=0;
  UsbTestRolePortQueries=UsbTestRoleUpdates=0;
  memset(&UsbTestRolePort,0,sizeof(UsbTestRolePort));
  memset(&UsbTestRolePublished,0,sizeof(UsbTestRolePublished));
  memset(&UsbTestUcm,0,sizeof(UsbTestUcm));memset(&UsbTestUcmObject,0,sizeof(UsbTestUcmObject));
  memset(&UsbTestDevicePortInterface,0,sizeof(UsbTestDevicePortInterface));
  memset(&UsbTestAccInterface,0,sizeof(UsbTestAccInterface));memset(&UsbTestAccSeen,0,sizeof(UsbTestAccSeen));UsbTestIoctlCalls=0;UsbTestIoctlHandled=FALSE;
  UsbTestDeviceCreates=UsbTestDeviceCallbacks=0;UsbTestDeviceCreateStatus=STATUS_SUCCESS;
  UsbTestIdleAssignments=UsbTestCompletionWaits=0;
  memset(&UsbTestPowerCallbacks,0,sizeof(UsbTestPowerCallbacks));
  // Reset the whole aperture without a 64 KiB byte loop for every test case.
  for(ULONG I=0;I<ARRAYSIZE(UsbTestRegisterPage.Words);++I) UsbTestRegisterPage.Words[I]=0;
  memset(UsbTestHandoff,0,sizeof(UsbTestHandoff));
  memset(UsbTestRaw,0,sizeof(UsbTestRaw));memset(UsbTestTranslated,0,sizeof(UsbTestTranslated));
  UsbTestRawCount=UsbTestTranslatedCount=UsbTestMapCalls=UsbTestUnmapCalls=UsbTestMapFailAt=0;
  UsbTestMmioReads=UsbTestMmioWrites=UsbTestLastWriteOffset=0;
  UsbTestDropPowerWrite=UsbTestDropSessionWrite=FALSE;UsbTestUseRealPort=UsbTestUseRealCoreData=FALSE;
  UsbTestFailColdMode=UsbTestColdModeFailureObserved=FALSE;
  UsbTestDevctlWrites=0;
  UsbTestPhyWriteCount=UsbTestDropPhyWriteAt=UsbTestLoseHostAt=0;
  UsbTestPoolInUse=UsbTestYieldCalls=0;UsbTestMdlMapFail=NULL;UsbTestMdlMapCalls=UsbTestExpectedProbeMaps=0;
  UsbTestClock=100000;UsbTestWdfLockDepth=UsbTestIrql=UsbTestDpcQueued=UsbTestDpcFlushes=0;UsbTestEndpointLockHeld=FALSE;
  UsbTestTimerArms=0;UsbTestCompletionUs=0;UsbTestResubmitOnDpcComplete=NULL;
  UsbTestWorkEnqueues=UsbTestWorkFlushes=UsbTestTimerStarts=UsbTestTimerStops=0;
  UsbTestQueueStarts=UsbTestQueuePurges=UsbTestForwardCalls=UsbTestRequeueCalls=0;
  UsbTestQueueStartDispatchRequest=UsbTestReentrantDisableRequest=NULL;
  UsbTestQueueStartDispatchCode=UsbTestQueueStartDispatches=0;
  UsbTestReenterD0ExitOnQueueStart=UsbTestReenterD0ExitOnQueueStop=UsbTestReenterControllerResetOnQueueStart=FALSE;
  UsbTestReenterDisableOnRequestComplete=FALSE;
  UsbTestReentrantD0ExitStatus=STATUS_UNSUCCESSFUL;
  UsbTestReenterWorker=FALSE;
  UsbTestResetCompleteCalls=UsbTestResetSequence=UsbTestResetFailedOrder=UsbTestResetCompleteOrder=0;
  UsbTestStateLostCalls=0;UsbTestPowerAction=PowerActionNone;
  UsbTestResetCase=ResetPogo;UsbTestSwResetWrites=UsbTestResetWaits=0;
  UsbTestResetCanDrain=FALSE;
  UsbTestMarkCalls=UsbTestUnmarkCalls=UsbTestReferenceCalls=UsbTestDereferenceCalls=0;
  UsbTestEndpointReferences=UsbTestDeviceReferences=0;UsbTestMdlMapsAtCore=UsbTestCoreInitCalls=UsbTestCoreAdoptCalls=UsbTestCoreStateCalls=0;
  UsbTestPortCalls=UsbTestPortFeatureCalls=UsbTestControlCalls=UsbTestDataCalls=UsbTestRealDataCalls=0;
  UsbTestRealCoreStatus=MusbOk;
  UsbTestRealCoreBytes=0;
  UsbTestLastTransferType=0U;
  UsbTestStallCalls=UsbTestDelayCalls=0;UsbTestDelayInterval=0;
  UsbTestModel=FALSE;UsbTestModelReset();UsbTestExtraCount=0;
  UsbTestUcxRootChanged=UsbTestUcxPurgeDoneCount=UsbTestUcxAbortDoneCount=0;
  UsbTestUcxEndpointCreateCalls=UsbTestUcxQueueBindCalls=UsbTestEndpointCallbacks=0;
  UsbTestPurgeCalls=UsbTestDirectCompletes=UsbTestDpcCompletes=0;
  UsbTestAcpiCalls=UsbTestAcpiVariant=0;
  UsbTestTypecCalls=UsbTestTypecSample=0;
  memset(&UsbTestTcpc,0,sizeof(UsbTestTcpc));
  memset(&UsbTestInterrupt,0,sizeof(UsbTestInterrupt));
  UsbTestTcpc.FirstState=UsbTestTcpc.SecondState=0x05020c;
  UsbTestTypecStatus=STATUS_OBJECT_NAME_NOT_FOUND;
  UsbTestRouteCalls=UsbTestRouteArgument=UsbTestRouteReply=0;
  UsbTestRoutePerPath=FALSE;
  memset(UsbTestRouteReplies,0,sizeof(UsbTestRouteReplies));
  UsbTestRouteStatus=STATUS_OBJECT_NAME_NOT_FOUND;
  UsbTestTypecBadReply=FALSE;
  UsbTestClockCalls=UsbTestAckCalls=0;
  UsbTestClockIdentity=199682;
  UsbTestClockStatus=STATUS_SUCCESS;
  UsbTestGateStatus=STATUS_OBJECT_NAME_NOT_FOUND;
  UsbTestGateCalls=UsbTestGateArgument=UsbTestGateReply=0;
  UsbTestGateLatches=UsbTestGateBadReply=FALSE;
  UsbTestIdleCalls=UsbTestFifoCalls=UsbTestFifoRestores=UsbTestControllerFailed=0;
  UsbTestTakeOverCalls=0;UsbTestTakeOverResult=MtkMusbPlatformSuccess;
  UsbTestFifoRestoreResult=MtkMusbPlatformIoError;
  UsbTestIdleResult=UsbTestFifoResult=MtkMusbPlatformSuccess;UsbTestExpectedCoreFlags=MUSB_READY_REQUIRED;
  UsbTestDevctlAfterFifo=0;
  UsbTestDropVbusOnAck=FALSE;
  UsbTestExpectedPortStatus=UsbTestExpectedPortChange=0;
  UsbTestExpectedRoute=UsbTestExpectedHubAddress=UsbTestExpectedHubPort=UsbTestExpectedMultiTt=0;
  UsbTestExpectedTransferLength=UsbTestExpectedTimeout=UsbTestExpectedEndpointAddress=0;
  memset(UsbTestExpectedOut,0,sizeof(UsbTestExpectedOut));
  memset(UsbTestLastSetup,0,sizeof(UsbTestLastSetup));UsbTestLastControlAddress=0;
  UsbTestCoreResult=MusbOk;UsbTestCoreInitResult=MusbOk;UsbTestCoreStateResult=MusbOk;
  UsbTestCoreDone=UsbTestCancelInCore=UsbTestCancelAtUnmark=UsbTestExpectCoreData=0;
  UsbTestResetInCore=NULL;UsbTestCancelIrpInCore=FALSE;
  UsbTestExpectedAdoptStatus=UsbTestExpectedAdoptChange=0;
  UsbTestCurrentCancel=NULL;UsbTestEndpointEventsSeen=UsbTestDefaultEndpointEventsSeen=FALSE;
  memset(&UsbTestEndpointEvents,0,sizeof(UsbTestEndpointEvents));
  memset(&UsbTestDefaultEndpointEvents,0,sizeof(UsbTestDefaultEndpointEvents));
  UsbTestLastAllocatedRequest=NULL;UsbTestLastRequestHandle=0;UsbTestLastEndpointQueueMode=0;
  UsbTestController.Device=TEST_DEVICE;UsbTestController.Ucx=TEST_UCX;UsbTestController.RootHub=TEST_ROOTHUB;
  UsbTestController.Worker=TEST_WORKER;UsbTestController.Timer=TEST_TIMER;
  UsbTestController.Management=TEST_MANAGEMENT;UsbTestController.RootInterrupt=TEST_ROOT_INTERRUPT;
  UsbTestController.EndpointLock=(WDFSPINLOCK)(ULONG_PTR)0x303;
  UsbTestController.Online=1;UsbTestController.Stopping=0;
  KeInitializeEvent(&UsbTestController.QueueStartsDrained,NotificationEvent,TRUE);
  KeInitializeEvent(&UsbTestController.CompletionDrained,NotificationEvent,TRUE);
  KeInitializeEvent(&UsbTestController.ResetDrained,NotificationEvent,TRUE);
  InitializeListHead(&UsbTestController.Endpoints);InitializeListHead(&UsbTestController.QueueStartingEndpoints);
  InitializeListHead(&UsbTestController.Completions);
  UsbTestInitializeSpinLock(&UsbTestController.CompletionLock);
  memset(&UsbTestIso,0,sizeof(UsbTestIso));
  UsbTestUcxObject.Controller=&UsbTestController;UsbTestRootObject.Controller=&UsbTestController;
  UsbTestWorkObject.Controller=&UsbTestController;UsbTestTimerObject.Controller=&UsbTestController;
  UsbTestManagementContext.Controller=&UsbTestController;UsbTestRootInterruptContext.Controller=&UsbTestController;
  UsbTestAddContext((WDFOBJECT)TEST_DEVICE,&UsbTestController);
  UsbTestAddContext((WDFOBJECT)TEST_UCX,&UsbTestUcxObject);
  UsbTestAddContext((WDFOBJECT)TEST_ROOTHUB,&UsbTestRootObject);
  UsbTestAddContext((WDFOBJECT)TEST_WORKER,&UsbTestWorkObject);
  UsbTestAddContext((WDFOBJECT)TEST_TIMER,&UsbTestTimerObject);
  UsbTestTcWorkObject.Controller=UsbTestTcTimerObject.Controller=&UsbTestController;
  UsbTestAddContext((WDFOBJECT)TEST_TC_WORKER,&UsbTestTcWorkObject);
  UsbTestAddContext((WDFOBJECT)TEST_TC_TIMER,&UsbTestTcTimerObject);
  UsbTestController.TcWorker=TEST_TC_WORKER;UsbTestController.TcTimer=TEST_TC_TIMER;
  memset(&UsbTestBoard,0,sizeof(UsbTestBoard));
  UsbTestTcEnqueues=UsbTestTcFlushes=UsbTestTcTimerStarts=UsbTestTcTimerStops=0;UsbTestTcDue=0;
  UsbTestMakeQueue(TEST_MANAGEMENT,&UsbTestManagementContext)->Started=TRUE;
  UsbTestMakeQueue(TEST_ROOT_INTERRUPT,&UsbTestRootInterruptContext)->Started=TRUE;
}
static VOID UsbTestInitEndpoint(UCHAR Type,UCHAR Address,USHORT Packet,UCHAR Interval) {
  memset(&UsbTestDevice,0,sizeof(UsbTestDevice));memset(&UsbTestHub,0,sizeof(UsbTestHub));
  UsbTestDevice.Controller=&UsbTestController;UsbTestDevice.Handle=TEST_USBDEVICE;
  UsbTestDevice.Speed=UsbFullSpeed;UsbTestDevice.Enabled=1;
  UsbTestDevice.Path.PortPathDepth=2;UsbTestDevice.Path.TTHubDepth=1;
  UsbTestDevice.Path.PortPath[0]=1;UsbTestDevice.Path.PortPath[1]=3;
  UsbTestHub.Controller=&UsbTestController;UsbTestHub.Handle=TEST_TT_HUB;
  UsbTestHub.Address=5;UsbTestHub.Speed=UsbHighSpeed;UsbTestHub.MultiTt=TRUE;
  UsbTestAddContext((WDFOBJECT)TEST_USBDEVICE,&UsbTestDevice);
  UsbTestAddContext((WDFOBJECT)TEST_TT_HUB,&UsbTestHub);
  UsbTestController.Stopping=0;UsbTestController.Online=1;
  UsbTestEndpoint.Controller=&UsbTestController;UsbTestEndpoint.Device=&UsbTestDevice;
  UsbTestEndpoint.Handle=TEST_ENDPOINT;UsbTestEndpoint.Address=Address;UsbTestEndpoint.Type=Type;
  UsbTestEndpoint.MaximumPacket=Packet;UsbTestEndpoint.Interval=Interval;
  UsbTestEndpoint.PollUs=UsbTestDevice.Speed==UsbHighSpeed?(125ULL<<(Interval-1)):(ULONGLONG)Interval*1000;
  UsbTestEndpoint.Stopped=0;
  InitializeListHead(&UsbTestEndpoint.StartLink);
  UsbTestAddContext((WDFOBJECT)TEST_ENDPOINT,&UsbTestEndpoint);
}

static UCHAR UsbTestRead8(volatile UCHAR *Address) {
  ULONG_PTR A=(ULONG_PTR)Address,B=(ULONG_PTR)UsbTestRegisters;ULONG V;
  CHECK(A>=B&&A<B+sizeof(UsbTestRegisters));UsbTestMmioReads++;
  if(UsbTestModelRead((ULONG)(A-B),1,&V)) return (UCHAR)V;
  return *Address;
}
static USHORT UsbTestRead16(volatile USHORT *Address) {
  ULONG_PTR A=(ULONG_PTR)Address,B=(ULONG_PTR)UsbTestRegisters;ULONG V;
  if(A==B+0x0c) CHECK(UsbTestEndpointLockHeld ||
      (UsbTestIrql==TEST_USB_DIRQL && UsbTestController.IsoPipeCount));
  CHECK(A>=B&&A+sizeof(*Address)<=B+sizeof(UsbTestRegisters));UsbTestMmioReads++;
  if(UsbTestModelRead((ULONG)(A-B),2,&V)) return (USHORT)V;
  return *Address;
}
static ULONG UsbTestRead32(PULONG Address) {
  ULONG_PTR A=(ULONG_PTR)Address,B=(ULONG_PTR)UsbTestHandoff;
  if(A>=B&&A+sizeof(*Address)<=B+sizeof(UsbTestHandoff)){UsbTestMmioReads++;return *Address;}
  B=(ULONG_PTR)UsbTestPhy;
  if(A>=B&&A+sizeof(*Address)<=B+sizeof(UsbTestPhy)){UsbTestMmioReads++;return *Address;}
  B=(ULONG_PTR)UsbTestRegisters;CHECK(A>=B&&A+sizeof(*Address)<=B+sizeof(UsbTestRegisters));
  UsbTestMmioReads++;
  {ULONG V;if(UsbTestModelRead((ULONG)(A-B),4,&V)) return V;}
  if(A-B==USB_REG_L1INTS && UsbTestInterrupt.LiveCommon) {
    ULONG Status=*Address&~USB_L1_COMMON;
    if((UsbTestRegisters[USB_REG_INTRUSB]&UsbTestRegisters[USB_REG_INTRUSBE]) ||
        UsbTestInterrupt.CommonStuck) Status|=USB_L1_COMMON;
    if(*(PUSHORT)(UsbTestRegisters+USB_REG_INTRTX)&*(PUSHORT)(UsbTestRegisters+USB_REG_INTRTXE))
      Status|=USB_L1_TX;
    if(*(PUSHORT)(UsbTestRegisters+USB_REG_INTRRX)&*(PUSHORT)(UsbTestRegisters+USB_REG_INTRRXE))
      Status|=USB_L1_RX;
    return Status;
  }
  return *Address;
}
static VOID UsbTestWrite8(volatile UCHAR *Address,UCHAR Value) {
  ULONG_PTR A=(ULONG_PTR)Address,B=(ULONG_PTR)UsbTestRegisters;
  CHECK(A>=B&&A<B+sizeof(UsbTestRegisters));UsbTestMmioWrites++;UsbTestLastWriteOffset=(ULONG)(A-B);
  if(UsbTestModelWrite(UsbTestLastWriteOffset,1,Value)) return;
  if(UsbTestLastWriteOffset==USB_REG_POWER) {
    CHECK(UsbTestController.CoreLock);
    CHECK((UsbTestController.Stopping&&!UsbTestController.Online) ||
          (UsbTestUseRealPort&&UsbTestController.WorkerThread&&!UsbTestController.Stopping));
    if(UsbTestDropPowerWrite) return;
  }
  if(UsbTestLastWriteOffset==USB_DEVCTL_REGISTER) {
    USB_CONTROLLER *D=&UsbTestController;
    CHECK(D->CoreLock && D->Core.State==MUSB_HOST_STATE_HALTED);
    CHECK(!D->Online || (D->WorkerThread && D->WaitingForVbus &&
        !D->InterruptUnmasked &&
        (!D->ColdStartPending || D->InterruptOwned)) ||
        (D->ColdStartOwned&&D->Stopping&&!D->InterruptUnmasked));
    CHECK(((*Address^Value)==USB_DEVCTL_SESSION) ||
          ((D->ColdStartPending||D->ColdStartOwned)&&*Address==Value));
    UsbTestDevctlWrites++;
    if(UsbTestDropSessionWrite) return;
  }
  if(UsbTestLastWriteOffset==0x0a) {
    CHECK(UsbTestIrql==PASSIVE_LEVEL ||
          (UsbTestIrql==TEST_USB_DIRQL && Value==USB_SOF_IRQ && UsbTestController.IsoPipeCount));
    *Address&=(UCHAR)~Value; // INTRUSB is write-one-to-clear on this controller.
    return;
  }
  if(UsbTestLastWriteOffset==0x0b && UsbTestIrql==TEST_USB_DIRQL &&
      !Value && UsbTestInterrupt.DropMaskWrite) return;
  *Address=Value;
}
static VOID UsbTestWrite16(volatile USHORT *Address,USHORT Value) {
  ULONG_PTR A=(ULONG_PTR)Address,B=(ULONG_PTR)UsbTestRegisters;
  CHECK(A>=B&&A+sizeof(*Address)<=B+sizeof(UsbTestRegisters));
  UsbTestMmioWrites++;UsbTestLastWriteOffset=(ULONG)(A-B);
  if(UsbTestModelWrite(UsbTestLastWriteOffset,2,Value)) return;
  if(A==B+USB_REG_INTRTX || A==B+USB_REG_INTRRX) {
    *Address&=(USHORT)~Value;
    return;
  }
  if(UsbTestUseRealCoreData&&A==B+0x12) {
    *Address=0; // Model a completed PIO packet and an empty FIFO.
    return;
  }
  *Address=Value;
  if(A==B+0x74) {
    BOOLEAN ColdWorker=UsbTestController.ColdStartPending&&
        UsbTestController.ColdStartOwned&&UsbTestController.WaitingForVbus&&
        UsbTestController.WorkerThread==UsbTestThread&&!UsbTestController.Stopping;
    UsbTestSwResetWrites++;
    CHECK((ColdWorker?Value==3U:Value==0x610b)&&UsbTestController.CoreLock&&
        UsbTestController.Core.State==MUSB_HOST_STATE_HALTED&&
        ((UsbTestController.ResetThread&&UsbTestController.Stopping&&
          !UsbTestController.Online)||ColdWorker));
    CHECK(!(*(PULONG)(UsbTestRegisters+USB_REG_L1INTM)&USB_L1_IRQ_GROUPS));
    if(UsbTestResetCase==ResetTypecLostFifo) {
      UsbTestFifoResult=MtkMusbPlatformProfileMismatch;
      UsbTestFifoRestoreResult=MtkMusbPlatformSuccess;
      UsbTestRegisters[USB_REG_POWER]=0;
    }
  }
}
static VOID UsbTestWrite32(PULONG Address,ULONG Value) {
  ULONG_PTR A=(ULONG_PTR)Address,B=(ULONG_PTR)UsbTestPhy;
  if(A>=B&&A+sizeof(*Address)<=B+sizeof(UsbTestPhy)) {
    BOOLEAN ColdWorker=UsbTestController.ColdStartOwned&&
        UsbTestController.Core.State==MUSB_HOST_STATE_HALTED&&
        UsbTestIrql==PASSIVE_LEVEL&&
        ((UsbTestController.ColdStartPending&&UsbTestController.WaitingForVbus&&
          UsbTestController.WorkerThread==UsbTestThread&&!UsbTestController.Stopping)||
         UsbTestController.Stopping);
    if(ColdWorker) {
      *Address=Value;
    } else {
      CHECK(UsbTestController.CoreLock&&UsbTestController.Stopping&&!UsbTestController.Online);
      CHECK(UsbTestPhyWriteCount<ARRAYSIZE(UsbTestPhyWriteOffsets));
      UsbTestPhyWriteOffsets[UsbTestPhyWriteCount++]=(ULONG)(A-B);
      if(UsbTestPhyWriteCount!=UsbTestDropPhyWriteAt)*Address=Value;
      if(UsbTestPhyWriteCount==UsbTestLoseHostAt)UsbTestRegisters[0x60]=0x99;
    }
    return;
  }
  B=(ULONG_PTR)UsbTestRegisters;
  CHECK(A>=B&&A+sizeof(*Address)<=B+sizeof(UsbTestRegisters));
  UsbTestMmioWrites++;UsbTestLastWriteOffset=(ULONG)(A-B);
  if(UsbTestModelWrite(UsbTestLastWriteOffset,4,Value)) return;
  // A level-1 mask the controller ignores (clock gated, or a group that a
  // write cannot clear).
  if(UsbTestLastWriteOffset==USB_REG_L1INTM && UsbTestInterrupt.DropL1Write) return;
  *Address=Value;
}
static PVOID UsbTestMapIoSpace(PHYSICAL_ADDRESS Address,SIZE_T Length,ULONG Flags) {
  UsbTestMapCalls++;if(UsbTestMapCalls==UsbTestMapFailAt)return NULL;
  if(Address.QuadPart==USB_BASE){CHECK(Length==USB_BYTES&&Flags==(PAGE_READWRITE|PAGE_NOCACHE));return UsbTestRegisters;}
  if(Address.QuadPart==MTK_MUSB_PLATFORM_PHY_BASE) {
    CHECK((Length==MTK_MUSB_PLATFORM_PHY_BYTES&&Flags==(PAGE_READONLY|PAGE_NOCACHE)) ||
          (Length==MTK_MUSB_PLATFORM_PHY_REG_BYTES&&Flags==(PAGE_READWRITE|PAGE_NOCACHE)));
    return UsbTestPhy;
  }
  CHECK(Address.QuadPart==USB_HANDOFF&&Length==USB_HANDOFF_BYTES&&Flags==(PAGE_READONLY|PAGE_NOCACHE));
  return UsbTestHandoff;
}
static VOID UsbTestUnmapIoSpace(PVOID Base,SIZE_T Length) {
  CHECK((Base==UsbTestRegisters&&Length==USB_BYTES)||(Base==UsbTestHandoff&&Length==USB_HANDOFF_BYTES)||
        (Base==UsbTestPhy&&(Length==MTK_MUSB_PLATFORM_PHY_BYTES||Length==MTK_MUSB_PLATFORM_PHY_REG_BYTES)));
  UsbTestUnmapCalls++;
}
static PVOID UsbTestMdlMap(PMDL Mdl,ULONG Priority) {
  UNREFERENCED_PARAMETER(Priority);UsbTestMdlMapCalls++;
  if(Mdl==UsbTestMdlMapFail)return NULL;return Mdl?Mdl->MappedSystemVa:NULL;
}
static PVOID UsbTestPoolAlloc(POOL_FLAGS Flags,SIZE_T Bytes,ULONG Tag) {
  const ULONG Bit=(UsbTestPoolInUse&1U)?2U:1U;const SIZE_T Room=Bit==1U?sizeof(UsbTestPool):sizeof(UsbTestPool2);
  PUCHAR Buffer=Bit==1U?UsbTestPool:UsbTestPool2;
  CHECK(Flags==POOL_FLAG_NON_PAGED&&Tag==USB_TAG&&Bytes<=Room&&!(UsbTestPoolInUse&Bit));
  if(Bytes>Room||(UsbTestPoolInUse&Bit))return NULL;
  UsbTestPoolInUse|=Bit;memset(Buffer,0,Bytes);return Buffer;
}
static VOID UsbTestPoolFree(PVOID Buffer,ULONG Tag) {
  const ULONG Bit=Buffer==UsbTestPool?1U:2U;
  CHECK((Buffer==UsbTestPool||Buffer==UsbTestPool2)&&Tag==USB_TAG&&(UsbTestPoolInUse&Bit));UsbTestPoolInUse&=~Bit;
}
/* The ISO DPC on another processor finishes its packet at the third look. */
static VOID UsbTestYield(VOID) {
  CHECK(UsbTestController.CoreLock==2&&UsbTestIrql==PASSIVE_LEVEL);
  if(++UsbTestYieldCalls%3U==0) UsbTestController.CoreLock=0;
}
static NTSTATUS NTAPI UsbTestGetInterfaces(const GUID *Class,PDEVICE_OBJECT Physical,ULONG Flags,PZZWSTR *Paths) {
  static WCHAR Empty[]=L"",One[]=L"provider\0",Two[]=L"first\0second\0";
  CHECK(UsbTestIrql==PASSIVE_LEVEL && !UsbTestEndpointLockHeld);
  if(Class==&GUID_DEVINTERFACE_MTK_CHARGER) {
    CHECK(!UsbTestNonSystem && !UsbTestGpioList && !Physical && !Flags && Paths);
    *Paths=UsbTestGpioList=UsbTestCharger.Present?One:Empty;
    return STATUS_SUCCESS;
  }
  CHECK(!UsbTestNonSystem && Class==&GUID_DEVINTERFACE_MTK_GPIO_OUTPUT_READY && !Physical && !Flags && Paths);
  CHECK(!UsbTestGpioList);
  UsbTestGpioQueries++;
  *Paths=NULL;
  if(UsbTestGpioMode==GpioFailure) return STATUS_INSUFFICIENT_RESOURCES;
  if(UsbTestGpioMode!=GpioNull) {
    UsbTestGpioList=UsbTestGpioMode==GpioOne?One:UsbTestGpioMode==GpioAbsent?Empty:Two;
    *Paths=UsbTestGpioList;
  }
  return STATUS_SUCCESS;
}
static VOID UsbTestFreeInterfaces(PVOID Buffer) {
  CHECK(UsbTestIrql==PASSIVE_LEVEL && Buffer && Buffer==UsbTestGpioList);
  UsbTestGpioList=NULL;
}
static ULONGLONG UsbTestQueryTime(PULONGLONG Time) {
  ULONGLONG T=(ULONGLONG)UsbTestClock*10U;if(Time)*Time=T;return T;
}
static VOID UsbTestStall(ULONG Microseconds) {
  CHECK(Microseconds<=50);++UsbTestStallCalls;UsbTestStallUs+=Microseconds;
  if(UsbTestModel) UsbTestClock+=Microseconds;
}
static NTSTATUS UsbTestDelayThread(KPROCESSOR_MODE Mode,BOOLEAN Alertable,PLARGE_INTEGER Interval) {
  CHECK(Mode==KernelMode&&!Alertable&&Interval->QuadPart<0);
  CHECK(UsbTestIrql==PASSIVE_LEVEL&&!UsbTestEndpointLockHeld);
  ++UsbTestDelayCalls;
  UsbTestDelayInterval=Interval->QuadPart;
  if(UsbTestBoard.Active) UsbTestBoard.NowMs+=(ULONG)(-Interval->QuadPart/10000);
  if(UsbTestModel) UsbTestClock+=(ULONG)(-Interval->QuadPart/10);
  if(UsbTestController.ResetThread) {
    CHECK(Interval->QuadPart==-30000 && !UsbTestController.CoreLock &&
          UsbTestController.ResetDrained.Header.SignalState==0);
    if(UsbTestResetCase==ResetClockLost) UsbTestClockIdentity=0;
    if(UsbTestResetCase==ResetVbusLost) UsbTestRegisters[USB_DEVCTL_REGISTER]&=(UCHAR)~0x18;
    if(UsbTestResetCase==ResetStopping) {
      WdfSpinLockAcquire(UsbTestController.EndpointLock);
      UsbTestController.LeavingD0=TRUE;
      WdfSpinLockRelease(UsbTestController.EndpointLock);
    }
    if(UsbTestResetCase==ResetReentrantPower)
      UsbTestReentrantD0ExitStatus=UsbD0Exit(TEST_DEVICE,WdfPowerDeviceD3);
  }
  return STATUS_SUCCESS;
}
static VOID UsbTestInitializeEvent(PRKEVENT Event,EVENT_TYPE Type,BOOLEAN State) {
  memset(Event,0,sizeof(*Event));Event->Header.Type=(UCHAR)Type;Event->Header.SignalState=State?1:0;
}
static LONG UsbTestSetEvent(PRKEVENT Event,KPRIORITY Priority,BOOLEAN Wait) {
  LONG Old=Event->Header.SignalState;UNREFERENCED_PARAMETER(Priority);UNREFERENCED_PARAMETER(Wait);
  Event->Header.SignalState=1;return Old;
}
static VOID UsbTestClearEvent(PRKEVENT Event) { Event->Header.SignalState=0; }
static NTSTATUS UsbTestWaitEvent(PVOID Object,KWAIT_REASON Reason,KPROCESSOR_MODE Mode,BOOLEAN Alertable,PLARGE_INTEGER Timeout) {
  PRKEVENT Event=(PRKEVENT)Object;
  if(Event==&UsbTestController.AccIdle) {
    // The accessory Unregister: a bounded wait at PASSIVE_LEVEL, no lock held.
    CHECK(Reason==Executive&&Mode==KernelMode&&!Alertable&&Timeout&&Timeout->QuadPart<0);
    CHECK(UsbTestIrql==PASSIVE_LEVEL&&UsbTestController.AccLock==0);
    UsbTestAccWaits++;UsbTestAccWaitedTimeout=Timeout->QuadPart;
    return Event->Header.SignalState?STATUS_SUCCESS:STATUS_TIMEOUT;
  }
  CHECK(Reason==Executive&&Mode==KernelMode&&!Alertable&&!Timeout);
  if(Event==&UsbTestController.Charger.Gate) {
    CHECK(Event->Header.SignalState==1 && UsbTestIrql==PASSIVE_LEVEL);
    Event->Header.SignalState=0;
    return STATUS_SUCCESS;
  }
  if(Event==&UsbTestController.CompletionDrained && !Event->Header.SignalState) {
    CHECK(UsbTestIrql==PASSIVE_LEVEL&&!UsbTestEndpointLockHeld);
    UsbTestCompletionWaits++;
    for(ULONG I=0;I<8 && UsbTestDpcQueued;I++) UsbTestRunDpc();
  }
  if(Event==&UsbTestController.ResetDrained && UsbTestResetCanDrain) {
    CHECK(!UsbTestEndpointLockHeld && UsbTestIrql==PASSIVE_LEVEL && !Event->Header.SignalState);
    CHECK(UsbTestController.ResetThread && UsbTestController.LeavingD0 &&
          UsbTestController.Stopping && UsbTestController.InterruptReady);
    // Let the simulated reset thread release its pin while PnP waits.
    UsbTestResetWaits++;
    UsbTestController.ResetThread=NULL;
    UsbTestSetEvent(Event,IO_NO_INCREMENT,FALSE);
  }
  CHECK(Event->Header.SignalState==1);
  return Event->Header.SignalState?STATUS_SUCCESS:STATUS_TIMEOUT;
}
static BOOLEAN UsbTestSameName(PCWSTR A,PCWSTR B);
static BOOLEAN UsbTestDiagKeyMissing;
static ULONG UsbTestKeyCreates;
static NTSTATUS UsbTestCreateRegistryKey(ULONG Root,PWSTR Path) {
  CHECK(Root==RTL_REGISTRY_SERVICES && Path && UsbTestIrql==PASSIVE_LEVEL);
  ++UsbTestKeyCreates;
  if(Path && UsbTestSameName(Path,L"MtkUsb\\Parameters\\Diag"))
    UsbTestDiagKeyMissing=FALSE;
  return STATUS_SUCCESS;
}
/* Values visible to readers of the diagnostic key. */
typedef struct { WCHAR Name[32]; ULONG Value; } USB_TEST_VALUE;
static USB_TEST_VALUE UsbTestDiag[160];
static ULONG UsbTestDiagCount,UsbTestDiagWrites;
static ULONG UsbTestKeyOpens,UsbTestKeyCloses;
#define USB_TEST_DIAG_KEY ((HANDLE)(ULONG_PTR)0xd1a6)
/* Markers already published when the next step starts. */
static ULONG UsbTestStageAtTakeOver,UsbTestStageAtCore,UsbTestTcStageAtBoost;
static BOOLEAN UsbTestSameName(PCWSTR A,PCWSTR B) {
  while(*A && *A==*B) {A++;B++;}
  return *A==*B;
}
static BOOLEAN UsbTestDiagValue(PCWSTR Name,ULONG *Value) {
  for(ULONG I=0;I<UsbTestDiagCount;I++)
    if(UsbTestSameName(UsbTestDiag[I].Name,Name)) {*Value=UsbTestDiag[I].Value;return TRUE;}
  return FALSE;
}
static ULONG UsbTestStageValue(PCWSTR Name) {
  ULONG Value=0;
  (void)UsbTestDiagValue(Name,&Value);
  return Value;
}
static VOID UsbTestRegistryReset(VOID) {
  UsbTestDiagCount=0;UsbTestDiagKeyMissing=TRUE;
  UsbTestKeyOpens=UsbTestKeyCloses=UsbTestKeyCreates=0;
}
static NTSTATUS UsbTestOpenKey(PHANDLE Key,ACCESS_MASK Access,POBJECT_ATTRIBUTES Attributes) {
  static const WCHAR Path[]=L"\\Registry\\Machine\\System\\CurrentControlSet\\Services\\MtkUsb\\Parameters\\Diag";
  CHECK(Key && Attributes && Attributes->ObjectName && !Attributes->RootDirectory &&
        (Attributes->Attributes&OBJ_KERNEL_HANDLE));
  CHECK(Attributes->ObjectName->Length==sizeof(Path)-sizeof(WCHAR) &&
        !memcmp(Attributes->ObjectName->Buffer,Path,sizeof(Path)-sizeof(WCHAR)));
  CHECK(Access==KEY_QUERY_VALUE && UsbTestIrql==PASSIVE_LEVEL);
  if(UsbTestDiagKeyMissing) return STATUS_OBJECT_NAME_NOT_FOUND;
  *Key=USB_TEST_DIAG_KEY;UsbTestKeyOpens++;
  return STATUS_SUCCESS;
}
static NTSTATUS UsbTestCloseKey(HANDLE Key) {
  CHECK(Key==USB_TEST_DIAG_KEY && UsbTestKeyCloses<UsbTestKeyOpens);
  UsbTestKeyCloses++;
  return STATUS_SUCCESS;
}
static NTSTATUS UsbTestQueryValueKey(HANDLE Key,PUNICODE_STRING Name,KEY_VALUE_INFORMATION_CLASS Class,
    PVOID Buffer,ULONG Length,PULONG Result) {
  PKEY_VALUE_PARTIAL_INFORMATION Info=(PKEY_VALUE_PARTIAL_INFORMATION)Buffer;
  ULONG I,J,N;
  CHECK(Key==USB_TEST_DIAG_KEY && Class==KeyValuePartialInformation && Name && Buffer && Result);
  CHECK(Length>=FIELD_OFFSET(KEY_VALUE_PARTIAL_INFORMATION,Data)+sizeof(ULONG));
  N=Name->Length/sizeof(WCHAR);
  for(I=0;I<UsbTestDiagCount;I++) {
    for(J=0;J<N && UsbTestDiag[I].Name[J]==Name->Buffer[J];J++) {}
    if(J==N && !UsbTestDiag[I].Name[N]) break;
  }
  if(I==UsbTestDiagCount) return STATUS_OBJECT_NAME_NOT_FOUND;
  Info->TitleIndex=0;Info->Type=REG_DWORD;Info->DataLength=sizeof(ULONG);
  memcpy(Info->Data,&UsbTestDiag[I].Value,sizeof(ULONG));
  *Result=FIELD_OFFSET(KEY_VALUE_PARTIAL_INFORMATION,Data)+sizeof(ULONG);
  return STATUS_SUCCESS;
}
static VOID UsbTestInitUnicodeString(PUNICODE_STRING String,PCWSTR Source) {
  USHORT N=0;
  while(Source[N]) N++;
  String->Buffer=(PWSTR)Source;String->Length=(USHORT)(N*sizeof(WCHAR));
  String->MaximumLength=(USHORT)(String->Length+sizeof(WCHAR));
}
static NTSTATUS UsbTestWriteRegistryValue(ULONG Root,PCWSTR Path,PCWSTR Name,ULONG Type,PVOID Data,ULONG Bytes) {
  ULONG I;
  UNREFERENCED_PARAMETER(Root);UNREFERENCED_PARAMETER(Path);
  if(Type!=REG_DWORD||Bytes!=sizeof(ULONG)||!Name) return STATUS_SUCCESS;
  if(UsbTestDiagKeyMissing) return STATUS_OBJECT_PATH_NOT_FOUND;
  for(I=0;I<UsbTestDiagCount && !UsbTestSameName(UsbTestDiag[I].Name,Name);I++) {}
  if(I==UsbTestDiagCount) {
    ULONG N=0;
    CHECK(I<ARRAYSIZE(UsbTestDiag));
    if(I>=ARRAYSIZE(UsbTestDiag)) return STATUS_SUCCESS;
    while(Name[N] && N+1<ARRAYSIZE(UsbTestDiag[I].Name)) {UsbTestDiag[I].Name[N]=Name[N];N++;}
    UsbTestDiag[I].Name[N]=0;UsbTestDiagCount++;
  }
  UsbTestDiagWrites++;
  UsbTestDiag[I].Value=*(ULONG *)Data;
  return STATUS_SUCCESS;
}
static ULONG UsbTestActiveProcessors(USHORT Group) {
  CHECK(Group==ALL_PROCESSOR_GROUPS);return 8U;
}
static KIRQL UsbTestGetIrql(VOID) { return (KIRQL)UsbTestIrql; }
static VOID UsbTestRaiseIrql(KIRQL NewIrql,PKIRQL OldIrql) { *OldIrql=(KIRQL)UsbTestIrql;UsbTestIrql=NewIrql; }
static VOID UsbTestLowerIrql(KIRQL NewIrql) { UsbTestIrql=NewIrql; }
static PETHREAD UsbTestGetCurrentThread(VOID) { return UsbTestThread; }
static BOOLEAN UsbTestIsSystemThread(PETHREAD Thread) {
  CHECK(UsbTestIrql==PASSIVE_LEVEL && Thread==UsbTestThread);
  return (BOOLEAN)!UsbTestNonSystem;
}
static VOID UsbTestInitializeSpinLock(PKSPIN_LOCK Lock) { *Lock=0; }
static VOID UsbTestInitializeDpc(PRKDPC Dpc,PKDEFERRED_ROUTINE Routine,PVOID Context) {
  CHECK(Routine==UsbCompletionDpc&&Context==&UsbTestController);memset(Dpc,0,sizeof(*Dpc));
}
static VOID UsbTestAcquireSpinLock(PKSPIN_LOCK Lock,PKIRQL OldIrql) {
  *OldIrql=(KIRQL)UsbTestIrql;CHECK(*Lock==0);*Lock=1;UsbTestIrql=DISPATCH_LEVEL;
}
static VOID UsbTestReleaseSpinLock(PKSPIN_LOCK Lock,KIRQL OldIrql) {
  CHECK(*Lock==1);*Lock=0;UsbTestIrql=OldIrql;
}
static VOID UsbTestAcquireSpinLockAtDpc(PKSPIN_LOCK Lock) { CHECK(*Lock==0);*Lock=1; }
static VOID UsbTestReleaseSpinLockFromDpc(PKSPIN_LOCK Lock) { CHECK(*Lock==1);*Lock=0; }
static BOOLEAN UsbTestInsertQueueDpc(PKDPC Dpc,PVOID Arg1,PVOID Arg2) {
  UNREFERENCED_PARAMETER(Dpc);UNREFERENCED_PARAMETER(Arg1);UNREFERENCED_PARAMETER(Arg2);
  UsbTestDpcQueued++;return TRUE;
}
static VOID UsbTestFlushDpcs(VOID) { UsbTestDpcFlushes++; }
#define TEST_COMPLETION_TIMER ((PEX_TIMER)(ULONG_PTR)0x7e0)
static PEX_TIMER UsbTestAllocateTimer(PEXT_CALLBACK Callback,PVOID Context,ULONG Attributes) {
  CHECK(Callback==UsbCompletionTimer&&Context==&UsbTestController&&Attributes==EX_TIMER_HIGH_RESOLUTION);
  return TEST_COMPLETION_TIMER;
}
/* The deferred completion round: model the timer expiry as a queued DPC. */
static BOOLEAN UsbTestSetTimer(PEX_TIMER Timer,LONGLONG Due,LONGLONG Period,PEXT_SET_PARAMETERS Parameters) {
  CHECK(Timer==UsbTestController.CompletionTimer&&Due==-10000&&!Period&&!Parameters&&UsbTestIrql==DISPATCH_LEVEL);
  UsbTestTimerArms++;UsbTestDpcQueued++;return FALSE;
}
static BOOLEAN UsbTestDeleteTimer(PEX_TIMER Timer,BOOLEAN Cancel,BOOLEAN Wait,PEXT_DELETE_PARAMETERS Parameters) {
  CHECK(Timer==TEST_COMPLETION_TIMER&&Cancel&&Wait&&!Parameters&&UsbTestIrql==PASSIVE_LEVEL);return FALSE;
}
static LONG UsbTestCompareExchange(volatile LONG *Target,LONG Exchange,LONG Compare) {
  LONG Old=*Target;if(Old==Compare)*Target=Exchange;return Old;
}
static LONG UsbTestExchange(volatile LONG *Target,LONG Value) { LONG Old=*Target;*Target=Value;return Old; }
static LONG UsbTestIncrement(volatile LONG *Target) { return ++(*Target); }
static LONG UsbTestDecrement(volatile LONG *Target) { return --(*Target); }

MUSB_STATUS UsbTestMusbHostInitialize(MUSB_HOST *Host,const MUSB_HOST_IO *Io,const MUSB_HOST_CONFIG *Config) {
  ULONG Enqueues=UsbTestWorkEnqueues;
  UsbTestCoreInitCalls++;CHECK(Host==&UsbTestController.Core&&Io&&Config);
  UsbTestStageAtCore=UsbTestStageValue(L"Stage");
  if(UsbTestController.Online)
    CHECK(UsbTestController.WaitingForVbus&&UsbTestController.WorkerThread&&!Io->Cancelled(Io->Context));
  else
    CHECK(Io->Cancelled(Io->Context));
  UsbTimer(TEST_TIMER);
  CHECK(UsbTestWorkEnqueues==Enqueues);
  CHECK(Config->Revision==1&&Config->Flags==UsbTestExpectedCoreFlags&&Config->ControllerLength==USB_BYTES);
  CHECK(Config->PhyLength==USB_BYTES&&Config->InterruptVector==USB_GSIV&&Config->EndpointCount==16);
  CHECK(Config->PortCount==1&&Config->FifoProfile==MUSB_HOST_FIFO_PROFILE&&Config->InterruptMask==(MUSB_HOST_CONNECT_DISCONNECT_MASK|MUSB_HOST_RESUME_MASK));
  if(UsbTestCoreInitResult!=MusbOk)return UsbTestCoreInitResult;
  Host->Io=*Io;Host->Config=*Config;Host->Initialized=1;Host->State=MUSB_HOST_STATE_HALTED;return MusbOk;
}
MUSB_STATUS UsbTestMusbHostAdoptPortState(MUSB_HOST *Host,uint16_t Status,uint16_t Change) {
  UsbTestCoreAdoptCalls++;CHECK(Host==&UsbTestController.Core);
  CHECK(Status==UsbTestExpectedAdoptStatus&&Change==UsbTestExpectedAdoptChange);
  Host->PortStatus=Status;Host->PortChangeStatus=Change;return MusbOk;
}
MUSB_STATUS UsbTestMusbHostSetState(MUSB_HOST *Host,uint8_t State) {
  UsbTestCoreStateCalls++;CHECK(Host==&UsbTestController.Core);
  CHECK(State==MUSB_HOST_STATE_OPERATIONAL||State==MUSB_HOST_STATE_HALTED);
  if(State==MUSB_HOST_STATE_OPERATIONAL)
    CHECK(!UsbTestController.Online ||
          (UsbTestController.WaitingForVbus && UsbTestController.WorkerThread));
  if(UsbTestCoreStateResult!=MusbOk)return UsbTestCoreStateResult;
  Host->State=State;return MusbOk;
}
MUSB_STATUS UsbTestMusbHostGetPortStatus(MUSB_HOST *Host,uint8_t Port,uint16_t *Status,uint16_t *Change) {
  UsbTestPortCalls++;CHECK(Host==&UsbTestController.Core&&Port==0&&Status&&Change);
  if(UsbTestReenterWorker) {
    PETHREAD OriginalThread=UsbTestThread;
    UsbTestReenterWorker=FALSE;
    UsbTimer(TEST_TIMER);
    UsbTestThread=(PETHREAD)(ULONG_PTR)0x708;
    UsbWork(TEST_WORKER);
    UsbTestThread=OriginalThread;
    UsbTestReentrantD0ExitStatus=UsbD0Exit(TEST_DEVICE,WdfPowerDeviceD3);
  }
  if(UsbTestUseRealPort) return MusbHostGetPortStatus(Host,Port,Status,Change);
  *Status=(uint16_t)UsbTestExpectedPortStatus;*Change=(uint16_t)UsbTestExpectedPortChange;return UsbTestCoreResult;
}
MUSB_STATUS UsbTestMusbHostSetPortFeature(MUSB_HOST *Host,uint8_t Port,uint8_t Feature) {
  UsbTestPortFeatureCalls++;CHECK(Host==&UsbTestController.Core&&Port==0);
  if(UsbTestUseRealPort) return MusbHostSetPortFeature(Host,Port,Feature);
  CHECK(Feature==MUSB_PORT_FEATURE_RESET);
  if(UsbTestCoreResult==MusbOk&&Host->Io.DelayUs) Host->Io.DelayUs(Host->Io.Context,50000U);
  return UsbTestCoreResult;
}
MUSB_STATUS UsbTestMusbHostClearPortFeature(MUSB_HOST *Host,uint8_t Port,uint8_t Feature) {
  UsbTestPortFeatureCalls++;CHECK(Host==&UsbTestController.Core&&Port==0);
  if(UsbTestUseRealPort) return MusbHostClearPortFeature(Host,Port,Feature);
  return UsbTestCoreResult;
}
/* Without the real core a control transfer ends at its first step. */
MUSB_STATUS UsbTestMusbHostControlStart(MUSB_HOST *Host,MUSB_HOST_CONTROL *Control) {
  const USB_CONTROL *C=&UsbTestController.Control;
  UsbTestControlCalls++;CHECK(Host==&UsbTestController.Core&&Control==&C->Transfer&&C->Request);
  if(UsbTestUseRealCoreData) return MusbHostControlStart(Host,Control);
  memcpy(UsbTestLastSetup,Control->Setup,8);UsbTestLastControlAddress=Control->DeviceAddress;
  CHECK(Control->DeviceAddress<=127&&Control->DeviceSpeed<=MUSB_SPEED_HIGH&&Control->MaximumPacketLength!=0);
  CHECK(!UsbTestExpectedTimeout||C->Deadline==C->Started+UsbTestExpectedTimeout*1000ULL);
  if(UsbTestExpectedRoute) {
    CHECK(Control->Route.HubAddress==UsbTestExpectedHubAddress&&Control->Route.HubPort==UsbTestExpectedHubPort);
    CHECK(Control->Route.MultiTt==UsbTestExpectedMultiTt&&Control->Route.Reserved==0);
  }
  if(Control->Data)memset(Control->Data,0x5a,Control->DataCapacity);
  return MusbOk;
}
MUSB_STATUS UsbTestMusbHostControlContinue(MUSB_HOST *Host,MUSB_HOST_CONTROL *Control) {
  const USB_CONTROL *C=&UsbTestController.Control;
  CHECK(Host==&UsbTestController.Core&&Control==&C->Transfer);
  CHECK(UsbTestController.ActiveEndpoint==C->Owner&&!UsbTestController.Active);
  if(UsbTestCancelIrpInCore) {
    UsbTestCancelIrpInCore=FALSE;UsbTestFindRequest(C->Request->Request)->IrpCancelled=TRUE;
  }
  if(UsbTestUseRealCoreData) return MusbHostControlContinue(Host,Control);
  Control->Packets++;Control->Actual=UsbTestCoreDone;return UsbTestCoreResult;
}
MUSB_STATUS UsbTestMusbHostControlAbort(MUSB_HOST *Host) {
  CHECK(Host==&UsbTestController.Core&&UsbTestUseRealCoreData);
  return MusbHostControlAbort(Host);
}
MUSB_STATUS UsbTestMusbHostDataTransferRouted(MUSB_HOST *Host,uint8_t Type,uint8_t Address,uint8_t Endpoint,
    uint8_t Speed,uint16_t Packet,uint8_t Interval,void *Data,uint32_t Length,uint8_t *Toggle,
    uint32_t Timeout,const MUSB_HOST_ROUTE *Route,uint32_t *Done) {
  ULONG I;UsbTestDataCalls++;UsbTestMdlMapsAtCore=UsbTestMdlMapCalls;
  CHECK(Host==&UsbTestController.Core&&Route&&Done&&Toggle);
  if(UsbTestUseRealCoreData) {
    UsbTestRealDataCalls++;
    UsbTestRealCoreStatus=MusbHostDataTransferRouted(Host,Type,Address,Endpoint,Speed,Packet,
        Interval,Data,Length,Toggle,Timeout,Route,Done);
    if(Done)UsbTestRealCoreBytes=*Done;
    if(UsbTestResetInCore) {
      WDFREQUEST Reset=UsbTestResetInCore;UsbTestResetInCore=NULL;
      UsbEndpointReset(TEST_UCX,UsbTestController.ActiveEndpoint->Handle,Reset);
    }
    return UsbTestRealCoreStatus;
  }
  USB_ENDPOINT *Active=UsbTestController.ActiveEndpoint;
  CHECK(Active!=NULL);
  if(Active) {
    BOOLEAN In=(Endpoint&USB_ENDPOINT_DIRECTION_MASK)!=0U;
    UCHAR ExpectedType=(Active->Type==USB_ENDPOINT_TYPE_INTERRUPT && In) ?
        MUSB_TRANSFER_INTERRUPT_POLL :
        (Active->Type==USB_ENDPOINT_TYPE_BULK && In) ? MUSB_TRANSFER_BULK_NAK_YIELD :
        (UCHAR)Active->Type;
    CHECK(Type==ExpectedType);
    CHECK(Type!=MUSB_TRANSFER_BULK_NAK_YIELD ||
          Interval==(Active->Device->Speed==UsbHighSpeed?6U:3U));
  }
  UsbTestLastTransferType=Type;
  CHECK(Address<=127&&Endpoint==UsbTestExpectedEndpointAddress&&Speed<=MUSB_SPEED_HIGH);
  CHECK(Packet>0&&Length==UsbTestExpectedTransferLength&&Timeout==UsbTestExpectedTimeout);
  /* Interrupt IN polls are paced in software; the controller polls each frame. */
  CHECK(Type!=MUSB_TRANSFER_INTERRUPT_POLL||Interval==1);
  if(UsbTestExpectedRoute) {
    CHECK(Route->HubAddress==UsbTestExpectedHubAddress&&Route->HubPort==UsbTestExpectedHubPort);
    CHECK(Route->MultiTt==UsbTestExpectedMultiTt&&Route->Reserved==0);
  }
  if(UsbTestExpectCoreData) {
    CHECK(UsbTestMdlMapsAtCore>=UsbTestExpectedProbeMaps);CHECK(Data!=NULL);
    if(Data)for(I=0;I<Length&&I<sizeof(UsbTestExpectedOut);I++)CHECK(((UCHAR *)Data)[I]==UsbTestExpectedOut[I]);
  }
  if(UsbTestCoreResult==MusbOk&&Data&&Length&&(Endpoint&USB_ENDPOINT_DIRECTION_MASK))
    for(I=0;I<Length;I++)((UCHAR *)Data)[I]=(UCHAR)(0x40U+I);
  if(UsbTestCancelInCore&&UsbTestCurrentCancel) {
    UsbTestCancelInCore=0;UsbTestCurrentCancel((WDFREQUEST)UsbTestLastRequestHandle);
  }
  *Done=UsbTestCoreDone;return UsbTestCoreResult;
}

static VOID UsbTestUcxPortChanged(PUCX_DRIVER_GLOBALS Globals,UCXROOTHUB RootHub);
static VOID UsbTestUcxPurgeComplete(PUCX_DRIVER_GLOBALS Globals,UCXENDPOINT Endpoint);
static VOID UsbTestUcxAbortComplete(PUCX_DRIVER_GLOBALS Globals,UCXENDPOINT Endpoint);
static NTSTATUS UsbTestUcxEndpointCreate(PUCX_DRIVER_GLOBALS Globals,UCXUSBDEVICE Device,
    PUCXENDPOINT_INIT *Init,PWDF_OBJECT_ATTRIBUTES Attributes,UCXENDPOINT *Endpoint);
static VOID UsbTestUcxEndpointCallbacks(PUCX_DRIVER_GLOBALS Globals,PUCXENDPOINT_INIT Init,PUCX_ENDPOINT_EVENT_CALLBACKS Callbacks);
static VOID UsbTestUcxDefaultEndpointCallbacks(PUCX_DRIVER_GLOBALS Globals,PUCXENDPOINT_INIT Init,PUCX_DEFAULT_ENDPOINT_EVENT_CALLBACKS Callbacks);
static VOID UsbTestUcxEndpointSetQueue(PUCX_DRIVER_GLOBALS Globals,UCXENDPOINT Endpoint,WDFQUEUE Queue);

static PVOID UsbTestWdfContext(PWDF_DRIVER_GLOBALS Globals,WDFOBJECT Object,PCWDF_OBJECT_CONTEXT_TYPE_INFO Info) {
  if(Object==(WDFOBJECT)TEST_CHARGER_TARGET) return &UsbTestCharger.Object;
  if(Object==(WDFOBJECT)TEST_UCM_CONNECTOR) return &UsbTestUcmObject;
  return UsbTestContext(Globals,Object,Info);
}
static NTSTATUS UsbTestObjectAllocateContext(PWDF_DRIVER_GLOBALS Globals,WDFOBJECT Object,
    PWDF_OBJECT_ATTRIBUTES Attributes,PVOID *Context) {
  TEST_REQUEST_SLOT *R=UsbTestFindRequest((WDFREQUEST)Object);
  UNREFERENCED_PARAMETER(Globals);UNREFERENCED_PARAMETER(Attributes);
  if(!R||!Context)return STATUS_INVALID_PARAMETER;
  *Context=&R->Context;UsbTestLastAllocatedRequest=&R->Context;UsbTestLastRequestHandle=(ULONG_PTR)Object;
  if(R->Allocated)return STATUS_OBJECT_NAME_EXISTS;
  R->Allocated=TRUE;return STATUS_SUCCESS;
}
static VOID UsbTestRequestGetParameters(PWDF_DRIVER_GLOBALS Globals,WDFREQUEST Request,PWDF_REQUEST_PARAMETERS Parameters) {
  TEST_REQUEST_SLOT *R=UsbTestFindRequest(Request);UNREFERENCED_PARAMETER(Globals);
  CHECK(R&&Parameters);
  if(R&&Parameters){memset(Parameters,0,sizeof(*Parameters));Parameters->Parameters.Others.Arg1=R->Argument;}
}
static VOID UsbTestRequestComplete(PWDF_DRIVER_GLOBALS Globals,WDFREQUEST Request,NTSTATUS Status) {
  TEST_REQUEST_SLOT *R=UsbTestFindRequest(Request);UNREFERENCED_PARAMETER(Globals);
  UsbTestDirectCompletes++;CHECK(R&&R->CompletionCount==0);
  if(R){R->CompletionCount++;R->CompletionStatus=Status;}
  if(UsbTestReenterDisableOnRequestComplete) {
    UsbTestReenterDisableOnRequestComplete=FALSE;
    CHECK(!UsbTestEndpointLockHeld&&UsbTestReentrantDisableRequest!=NULL);
    if(UsbTestReentrantDisableRequest)UsbDisable(TEST_UCX,UsbTestReentrantDisableRequest);
  }
}
static MTK_USB_STATS UsbTestStats;
static NTSTATUS UsbTestOutputBuffer(PWDF_DRIVER_GLOBALS Globals,WDFREQUEST Request,size_t Minimum,
                                   PVOID *Buffer,size_t *Length) {
  TEST_REQUEST_SLOT *R=UsbTestFindRequest(Request);
  UNREFERENCED_PARAMETER(Globals);
  CHECK(R&&Minimum==sizeof(UsbTestStats)&&!Length);
  if(!R || R->Argument!=&UsbTestStats) return STATUS_BUFFER_TOO_SMALL;
  *Buffer=R->Argument;
  return STATUS_SUCCESS;
}
static VOID UsbTestRequestCompleteWithInformation(PWDF_DRIVER_GLOBALS Globals,WDFREQUEST Request,NTSTATUS Status,ULONG_PTR Information) {
  TEST_REQUEST_SLOT *R=UsbTestFindRequest(Request);UNREFERENCED_PARAMETER(Globals);
  if(R && R->Argument==&UsbTestStats) {
    CHECK(!R->CompletionCount && Information==sizeof(UsbTestStats) && !UsbTestEndpointLockHeld);
    R->CompletionCount++;R->CompletionStatus=Status;R->CompletionInformation=Information;
    return;
  }
  UsbTestDpcCompletes++;CHECK(R&&R->CompletionCount==0&&UsbTestIrql==DISPATCH_LEVEL);
  UsbTestClock+=UsbTestCompletionUs;
  if(R){R->CompletionCount++;R->CompletionStatus=Status;R->CompletionInformation=Information;}
  if(UsbTestResubmitOnDpcComplete) {
    // A client resubmitting from its completion routine, refused at admission.
    WDFREQUEST Next=UsbTestResubmitOnDpcComplete;UsbTestResubmitOnDpcComplete=NULL;
    UsbRootControl(TEST_ROOTHUB,Next);
  }
}
static NTSTATUS UsbTestRequestForward(PWDF_DRIVER_GLOBALS Globals,WDFREQUEST Request,WDFQUEUE Queue) {
  TEST_QUEUE_SLOT *Q=UsbTestFindQueue(Queue);UNREFERENCED_PARAMETER(Globals);
  UsbTestForwardCalls++;CHECK(Q&&Q->Count<TEST_QUEUE_DEPTH);
  if(!Q||Q->Count>=TEST_QUEUE_DEPTH)return STATUS_INSUFFICIENT_RESOURCES;
  Q->Requests[Q->Count++]=Request;return STATUS_SUCCESS;
}
static NTSTATUS UsbTestQueueRetrieve(PWDF_DRIVER_GLOBALS Globals,WDFQUEUE Queue,WDFREQUEST *Request) {
  TEST_QUEUE_SLOT *Q=UsbTestFindQueue(Queue);UNREFERENCED_PARAMETER(Globals);
  if(!Q||!Request||!Q->Started||!Q->Count)return STATUS_NO_MORE_ENTRIES;
  *Request=Q->Requests[0];for(ULONG I=1;I<Q->Count;I++)Q->Requests[I-1]=Q->Requests[I];Q->Count--;
  {TEST_REQUEST_SLOT *R=UsbTestFindRequest(*Request);if(R)R->OriginQueue=Queue;}
  return STATUS_SUCCESS;
}
static NTSTATUS UsbTestRequestMarkCancelable(PWDF_DRIVER_GLOBALS Globals,WDFREQUEST Request,PFN_WDF_REQUEST_CANCEL Cancel) {
  TEST_REQUEST_SLOT *R=UsbTestFindRequest(Request);UNREFERENCED_PARAMETER(Globals);
  UsbTestMarkCalls++;CHECK(R&&Cancel);if(!R)return STATUS_INVALID_PARAMETER;
  if(R->IrpCancelled)return STATUS_CANCELLED; // MSDN WdfRequestMarkCancelableEx
  R->Cancel=Cancel;UsbTestCurrentCancel=Cancel;return STATUS_SUCCESS;
}
static NTSTATUS UsbTestRequestUnmarkCancelable(PWDF_DRIVER_GLOBALS Globals,WDFREQUEST Request) {
  TEST_REQUEST_SLOT *R=UsbTestFindRequest(Request);UNREFERENCED_PARAMETER(Globals);
  UsbTestUnmarkCalls++;CHECK(R!=NULL);if(!R)return STATUS_INVALID_PARAMETER;
  if(UsbTestCancelAtUnmark&&R->Cancel) {UsbTestCancelAtUnmark=0;R->Cancel(Request);return STATUS_CANCELLED;}
  if(R->Cancelled||R->Context.Cancelled)return STATUS_CANCELLED;return STATUS_SUCCESS;
}
static NTSTATUS UsbTestRequestRequeue(PWDF_DRIVER_GLOBALS Globals,WDFREQUEST Request) {
  TEST_REQUEST_SLOT *R=UsbTestFindRequest(Request);TEST_QUEUE_SLOT *Q;UNREFERENCED_PARAMETER(Globals);
  UsbTestRequeueCalls++;CHECK(R&&R->OriginQueue&&R->Allocated);
  CHECK(R->Context.Endpoint||(R->Context.Job==JobAddress&&R->OriginQueue==TEST_MANAGEMENT));
  if(!R||!R->OriginQueue)return STATUS_INVALID_DEVICE_STATE;
  /* WDF FxIoQueue::Requeue: a request whose IRP is already cancelled is not
   * queued; the call succeeds and EvtIoCanceledOnQueue runs (CancelForQueue,
   * then DispatchEvents on this thread). */
  if(R->IrpCancelled) {
    CHECK(!UsbTestEndpointLockHeld&&UsbTestIrql==PASSIVE_LEVEL);
    UsbQueuedCancel(R->OriginQueue,Request);return STATUS_SUCCESS;
  }
  Q=UsbTestFindQueue(R->OriginQueue);CHECK(Q&&Q->Count<TEST_QUEUE_DEPTH);
  if(!Q||Q->Count>=TEST_QUEUE_DEPTH)return STATUS_INSUFFICIENT_RESOURCES;
  for(ULONG I=Q->Count;I;--I)Q->Requests[I]=Q->Requests[I-1];
  Q->Requests[0]=Request;Q->Count++;return STATUS_SUCCESS;
}
static VOID UsbTestObjectReference(PWDF_DRIVER_GLOBALS Globals,WDFOBJECT Object,PVOID Tag,LONG Line,PCCH File) {
  TEST_REQUEST_SLOT *R;
  UNREFERENCED_PARAMETER(Globals);UNREFERENCED_PARAMETER(Tag);UNREFERENCED_PARAMETER(Line);UNREFERENCED_PARAMETER(File);
  UsbTestReferenceCalls++;
  if(UsbTestExtraRef(Object))(*UsbTestExtraRef(Object))++;
  else if(Object==(WDFOBJECT)TEST_ENDPOINT)UsbTestEndpointReferences++;
  else if(Object==(WDFOBJECT)TEST_DEVICE)UsbTestDeviceReferences++;
  else {R=UsbTestFindRequest((WDFREQUEST)Object);CHECK(R!=NULL);if(R)R->References++;}
}
static VOID UsbTestObjectDereference(PWDF_DRIVER_GLOBALS Globals,WDFOBJECT Object,PVOID Tag,LONG Line,PCCH File) {
  TEST_REQUEST_SLOT *R;
  UNREFERENCED_PARAMETER(Globals);UNREFERENCED_PARAMETER(Tag);UNREFERENCED_PARAMETER(Line);UNREFERENCED_PARAMETER(File);
  UsbTestDereferenceCalls++;
  if(UsbTestExtraRef(Object)){(*UsbTestExtraRef(Object))--;CHECK(*UsbTestExtraRef(Object)>=0);}
  else if(Object==(WDFOBJECT)TEST_ENDPOINT){UsbTestEndpointReferences--;CHECK(UsbTestEndpointReferences>=0);}
  else if(Object==(WDFOBJECT)TEST_DEVICE){UsbTestDeviceReferences--;CHECK(UsbTestDeviceReferences>=0);}
  else {R=UsbTestFindRequest((WDFREQUEST)Object);CHECK(R&&R->References>0);if(R&&R->References)R->References--;}
}
static VOID UsbTestCheckStartReferencesDrained(VOID) {
  CHECK(UsbTestDeviceReferences==0);
  CHECK(UsbTestController.QueueStartsActive==0);
  CHECK(IsListEmpty(&UsbTestController.QueueStartingEndpoints));
}
static VOID UsbTestSpinAcquire(PWDF_DRIVER_GLOBALS Globals,WDFSPINLOCK Lock) {
  UNREFERENCED_PARAMETER(Globals);CHECK(Lock==(WDFSPINLOCK)(ULONG_PTR)0x303&&UsbTestWdfLockDepth==0&&!UsbTestEndpointLockHeld);
  UsbTestEndpointLockHeld=TRUE;UsbTestWdfLockDepth++;
}
static VOID UsbTestSpinRelease(PWDF_DRIVER_GLOBALS Globals,WDFSPINLOCK Lock) {
  UNREFERENCED_PARAMETER(Globals);CHECK(Lock==(WDFSPINLOCK)(ULONG_PTR)0x303&&UsbTestWdfLockDepth==1&&UsbTestEndpointLockHeld);
  UsbTestEndpointLockHeld=FALSE;UsbTestWdfLockDepth--;
}
static VOID UsbTestWorkEnqueue(PWDF_DRIVER_GLOBALS Globals,WDFWORKITEM Work) {
  UNREFERENCED_PARAMETER(Globals);
  if(Work==TEST_TC_WORKER) {UsbTestTcEnqueues++;return;}
  // MSDN WdfWorkItemEnqueue: IRQL <= DISPATCH_LEVEL; queued once.
  CHECK(Work==TEST_WORKER);UsbTestWorkEnqueues++;
}
static VOID UsbTestWorkFlush(PWDF_DRIVER_GLOBALS Globals,WDFWORKITEM Work) {
  UNREFERENCED_PARAMETER(Globals);
  if(Work==TEST_TC_WORKER) {CHECK(UsbTestIrql==PASSIVE_LEVEL);UsbTestTcFlushes++;return;}
  CHECK(Work==TEST_WORKER);UsbTestWorkFlushes++;
  if(UsbTestController.ResetThread && UsbTestController.WorkerScheduled) UsbWork(Work);
}
static BOOLEAN UsbTestTimerStart(PWDF_DRIVER_GLOBALS Globals,WDFTIMER Timer,LONGLONG DueTime) {
  UNREFERENCED_PARAMETER(Globals);
  if(Timer==TEST_TC_TIMER) {CHECK(DueTime<0);UsbTestTcTimerStarts++;UsbTestTcDue=DueTime;return FALSE;}
  CHECK(Timer==TEST_TIMER&&DueTime<0);UsbTestTimerStarts++;UsbTestTimerDue=DueTime;return TRUE;
}
static BOOLEAN UsbTestTimerStop(PWDF_DRIVER_GLOBALS Globals,WDFTIMER Timer,BOOLEAN Wait) {
  UNREFERENCED_PARAMETER(Globals);
  if(Timer==TEST_TC_TIMER) {CHECK(Wait&&UsbTestIrql==PASSIVE_LEVEL);UsbTestTcTimerStops++;return TRUE;}
  CHECK(Timer==TEST_TIMER&&Wait);UsbTestTimerStops++;return TRUE;
}
static VOID UsbTestQueueStart(PWDF_DRIVER_GLOBALS Globals,WDFQUEUE Queue) {
  TEST_QUEUE_SLOT *Q=UsbTestFindQueue(Queue);UNREFERENCED_PARAMETER(Globals);
  CHECK(Q!=NULL);if(Q){Q->Started=TRUE;UsbTestQueueStarts++;}
  if(Queue==UsbTestEndpoint.Incoming)CHECK(UsbTestDeviceReferences==1);
  if(Queue==UsbTestEndpoint.Incoming && UsbTestReenterD0ExitOnQueueStart) {
    UsbTestReenterD0ExitOnQueueStart=FALSE;
    CHECK(UsbTestDeviceReferences==1);
    UsbTestReentrantD0ExitStatus=UsbD0Exit(TEST_DEVICE,WdfPowerDeviceD3);
  }
  if(Queue==UsbTestEndpoint.Incoming && UsbTestReenterControllerResetOnQueueStart) {
    UsbTestReenterControllerResetOnQueueStart=FALSE;
    CHECK(UsbTestDeviceReferences==1);
    UsbControllerReset(TEST_UCX);
  }
  if(Queue==UsbTestEndpoint.Incoming && UsbTestQueueStartDispatchRequest) {
    WDFREQUEST Request=UsbTestQueueStartDispatchRequest;ULONG Code=UsbTestQueueStartDispatchCode;
    UsbTestQueueStartDispatchRequest=NULL;
    CHECK(UsbTestDeviceReferences==1);
    CHECK(!UsbTestEndpointLockHeld);
    if(!UsbTestEndpointLockHeld) {UsbTestQueueStartDispatches++;UsbSubmit(Queue,Request,0,0,Code);}
  }
}
static VOID UsbTestQueuePurgeSync(PWDF_DRIVER_GLOBALS Globals,WDFQUEUE Queue) {
  TEST_QUEUE_SLOT *Q=UsbTestFindQueue(Queue);UNREFERENCED_PARAMETER(Globals);
  CHECK(Q!=NULL);
  if(Q) {
    if(UsbTestController.ResetThread) {
      while(Q->Count) UsbQueuedCancel(Queue,Q->Requests[--Q->Count]);
    }
    Q->Count=0;Q->Started=FALSE;UsbTestQueuePurges++;
  }
}
static VOID UsbTestQueueStopAndPurge(PWDF_DRIVER_GLOBALS Globals,WDFQUEUE Queue,EVT_WDF_IO_QUEUE_STATE *Callback,WDFCONTEXT Context) {
  TEST_QUEUE_SLOT *Q=UsbTestFindQueue(Queue);UNREFERENCED_PARAMETER(Globals);
  CHECK(Q&&Callback&&Q->StopCallback==NULL&&UsbTestStopCount<TEST_STOP_CALLBACKS);
  if(!Q||!Callback||UsbTestStopCount>=TEST_STOP_CALLBACKS)return;
  Q->Started=FALSE;Q->StopCallback=Callback;Q->StopContext=Context;
  UsbTestStops[UsbTestStopCount].Queue=Queue;UsbTestStops[UsbTestStopCount].Callback=Callback;
  UsbTestStops[UsbTestStopCount].Context=Context;UsbTestStopCount++;
  if(Queue==UsbTestEndpoint.Incoming && UsbTestReenterD0ExitOnQueueStop) {
    UsbTestReenterD0ExitOnQueueStop=FALSE;
    if(UsbTestEndpoint.QueueStartActive)CHECK(UsbTestDeviceReferences==1);
    CHECK(!UsbTestEndpointLockHeld);
    UsbTestReentrantD0ExitStatus=UsbD0Exit(TEST_DEVICE,WdfPowerDeviceD3);
  }
}
static NTSTATUS UsbTestQueueCreate(PWDF_DRIVER_GLOBALS Globals,WDFDEVICE Device,
    PWDF_IO_QUEUE_CONFIG Config,PWDF_OBJECT_ATTRIBUTES Attributes,WDFQUEUE *Queue) {
  TEST_QUEUE_SLOT *Q;WDFQUEUE Handle;UNREFERENCED_PARAMETER(Globals);
  UsbTestQueueCreates++;CHECK(Device==TEST_DEVICE&&Config);
  if(UsbTestQueueCreateFailAt&&UsbTestQueueCreates==UsbTestQueueCreateFailAt)return UsbTestQueueCreateStatus;
  if(UsbTestAddActive) {
    if(Config->DefaultQueue) {
      CHECK(!Attributes&&!Queue&&Config->DispatchType==WdfIoQueueDispatchParallel);
      CHECK(Config->PowerManaged==WdfFalse&&Config->EvtIoDeviceControl==UsbIoControl);
      UsbTestDefaultQueues++;return STATUS_SUCCESS;
    }
    CHECK(Attributes&&Queue&&Attributes->ParentObject==TEST_DEVICE);
    CHECK(Config->DispatchType==WdfIoQueueDispatchManual&&Config->EvtIoCanceledOnQueue==UsbQueuedCancel);
    CHECK(Config->PowerManaged==WdfFalse);
    Handle=(WDFQUEUE)(ULONG_PTR)(0x600+UsbTestQueueCreates);Q=UsbTestMakeQueue(Handle,NULL);
    if(!Q)return STATUS_INSUFFICIENT_RESOURCES;*Queue=Handle;return STATUS_SUCCESS;
  }
  CHECK(Attributes&&Queue&&Attributes->ParentObject==(WDFOBJECT)TEST_ENDPOINT);
  if(Config->DispatchType==WdfIoQueueDispatchParallel) {
    CHECK(Config->PowerManaged==WdfFalse&&Config->EvtIoInternalDeviceControl==UsbSubmit);UsbTestLastEndpointQueueMode=1;
  } else {
    CHECK(Config->DispatchType==WdfIoQueueDispatchManual&&Config->PowerManaged==WdfFalse);
    CHECK(Config->EvtIoCanceledOnQueue==UsbQueuedCancel);UsbTestLastEndpointQueueMode=2;
  }
  CHECK(UsbTestQueueCount<TEST_QUEUES);if(UsbTestQueueCount>=TEST_QUEUES)return STATUS_INSUFFICIENT_RESOURCES;
  Handle=(WDFQUEUE)(ULONG_PTR)(0x500+UsbTestQueueCount);Q=UsbTestMakeQueue(Handle,NULL);
  if(!Q)return STATUS_INSUFFICIENT_RESOURCES;*Queue=Handle;return STATUS_SUCCESS;
}
static WDFDEVICE UsbTestQueueGetDevice(PWDF_DRIVER_GLOBALS Globals,WDFQUEUE Queue) {
  UNREFERENCED_PARAMETER(Globals);UNREFERENCED_PARAMETER(Queue);return TEST_DEVICE;
}
static ULONG UsbTestResourceCount(PWDF_DRIVER_GLOBALS Globals,WDFCMRESLIST List) {
  UNREFERENCED_PARAMETER(Globals);return List==TEST_RAW_RESOURCES?UsbTestRawCount:UsbTestTranslatedCount;
}
static PCM_PARTIAL_RESOURCE_DESCRIPTOR UsbTestResourceDescriptor(PWDF_DRIVER_GLOBALS Globals,WDFCMRESLIST List,ULONG Index) {
  UNREFERENCED_PARAMETER(Globals);
  if(List==TEST_RAW_RESOURCES)return Index<UsbTestRawCount?&UsbTestRaw[Index]:NULL;
  return Index<UsbTestTranslatedCount?&UsbTestTranslated[Index]:NULL;
}
static WDFIOTARGET UsbTestDeviceGetIoTarget(PWDF_DRIVER_GLOBALS Globals,WDFDEVICE Device) {
  UNREFERENCED_PARAMETER(Globals);CHECK(Device==TEST_DEVICE);return TEST_TARGET;
}
static VOID UsbTestBoardLog(ULONG Device,UCHAR Register,UCHAR Value) {
  ULONG Slot=UsbTestBoard.LogCount++%ARRAYSIZE(UsbTestBoard.Log);
  UsbTestBoard.Log[Slot].Device=(UCHAR)Device;
  UsbTestBoard.Log[Slot].Register=Register;
  UsbTestBoard.Log[Slot].Value=Value;
}
// The most recent board write; Device 0xff before any.
static VOID UsbTestBoardLast(UCHAR *Device,UCHAR *Register,UCHAR *Value) {
  ULONG Slot=(UsbTestBoard.LogCount-1)%ARRAYSIZE(UsbTestBoard.Log);
  *Device=UsbTestBoard.LogCount?UsbTestBoard.Log[Slot].Device:0xff;
  *Register=UsbTestBoard.Log[Slot].Register;*Value=UsbTestBoard.Log[Slot].Value;
}
static ULONG UsbTestBoardField(ULONG Pin) {
  return (Pin==1?UsbTestBoard.Tcpc[0x1a]:(ULONG)UsbTestBoard.Tcpc[0x1a]>>2)&3U;
}
static BOOLEAN UsbTestBoardVbus(VOID) {
  // The boost needs OTG_CONFIG and the OTG pin. A charger needs our Rd.
  BOOLEAN On=(BOOLEAN)(((UsbTestBoard.Sc[3]&0x20) && UsbTestBoard.Pin86 && !UsbTestBoard.BoostFault) ||
      (UsbTestBoard.Partner==BoardCharger1 && UsbTestBoardField(1)==2));
  if(On) UsbTestBoard.VbusOn=TRUE;
  else if(UsbTestBoard.VbusOn) {UsbTestBoard.VbusOn=FALSE;UsbTestBoard.VbusOffAt=UsbTestBoard.NowMs;}
  return On;
}
static UCHAR UsbTestBoardTcpcRead(UCHAR Register) {
  BOOLEAN On=UsbTestBoardVbus();
  if(Register==0x1d) {
    ULONG Cc1=UsbTestBoardField(1),Cc2=UsbTestBoardField(2);
    // Rp/Rp reports SRC.Rd where a sink terminates; Rd/Rd sets ConnectResult.
    if(Cc1==1 && Cc2==1) {
      if(UsbTestBoard.Partner==BoardCable2) return 0x04;
      if(UsbTestBoard.Partner==BoardAma1) return 0x06;
      return UsbTestBoard.Partner==BoardSink1?0x02:UsbTestBoard.Partner==BoardSink2?0x08:0;
    }
    if(Cc1==1 && Cc2==3 && UsbTestBoard.Partner==BoardAma1) return 0x02;
    if(Cc1==2 && Cc2==2) return (UCHAR)(0x10|(UsbTestBoard.Partner==BoardCharger1?
        (UsbTestBoard.ChargerRp?UsbTestBoard.ChargerRp:1):0));
    return 0;
  }
  if(Register==0x1e) return (UCHAR)(0x08|(On?0x04:0));
  if(Register==0x97)
    return (UCHAR)((!On && UsbTestBoard.NowMs-UsbTestBoard.VbusOffAt>=UsbTestBoard.DischargeMs)?0x02:0);
  return UsbTestBoard.Tcpc[Register];
}
static ULONG UsbTestBoardPinByte(UCHAR Level,UCHAR Mode) {
  return ((ULONG)Mode<<4)|(1U<<1)|((ULONG)Level<<2)|Level;
}
static ULONG UsbTestBoardPins(VOID) {
  return USB_TC_PIN_SAMPLE|(UsbTestBoardPinByte(UsbTestBoard.Pin86,UsbTestBoard.Mode86)<<8)|
         UsbTestBoardPinByte(UsbTestBoard.Pin48,UsbTestBoard.Mode48);
}
static LONG UsbTestBoardSlot(WDFIOTARGET Target) {
  ULONG_PTR Value=(ULONG_PTR)Target;
  if(!UsbTestBoard.Active || Value<TEST_BOARD_TARGET_BASE || Value>=TEST_BOARD_TARGET_BASE+TEST_BOARD_TARGETS)
    return -1;
  return (LONG)(Value-TEST_BOARD_TARGET_BASE);
}
static ULONG UsbTestHubName(ULONGLONG Id,WCHAR *Name) {
  static const WCHAR Prefix[]=RESOURCE_HUB_DEVICE_NAME_PREFIX;
  ULONG I,N=0;
  for(I=0;I+1<ARRAYSIZE(Prefix);I++) Name[N++]=Prefix[I];
  for(I=0;I<16;I++) Name[N++]=L"0123456789abcdef"[(Id>>((15-I)*4))&0xf];
  Name[N]=0;
  return N*sizeof(WCHAR);
}
static NTSTATUS UsbTestBoardI2c(ULONG Device,PWDF_MEMORY_DESCRIPTOR Input,ULONG_PTR *Returned) {
  BOOLEAN Tcpc=(BOOLEAN)(Device==USB_TC_TCPC);
  PSPB_TRANSFER_LIST List;
  PUCHAR Out;
  UCHAR Register;
  CHECK(Input && Returned && Input->Type==WdfMemoryDescriptorTypeBuffer);
  if(!Input || !Returned) return STATUS_INVALID_PARAMETER;
  List=Input->u.BufferType.Buffer;
  UsbTestBoard.Transfers++;
  if(Tcpc && UsbTestBoard.FailTcpc) {UsbTestBoard.FailTcpc--;return STATUS_IO_TIMEOUT;}
  if(!Tcpc && UsbTestBoard.FailCharger) {UsbTestBoard.FailCharger--;return STATUS_IO_TIMEOUT;}
  CHECK(List->Size==sizeof(*List) && List->Transfers[0].Direction==SpbTransferDirectionToDevice);
  CHECK(List->Transfers[0].Buffer.Format==SpbTransferBufferFormatSimple && !List->Transfers[0].DelayInUs);
  Out=List->Transfers[0].Buffer.Simple.Buffer;Register=Out[0];
  if(List->TransferCount==2) {
    PUCHAR Data=List->Transfers[1].Buffer.Simple.Buffer;
    ULONG Length=List->Transfers[1].Buffer.Simple.BufferCb,I;
    CHECK(Input->u.BufferType.Length==sizeof(*List)+sizeof(List->Transfers[0]));
    CHECK(List->Transfers[0].Buffer.Simple.BufferCb==1 && !List->Transfers[1].DelayInUs &&
          List->Transfers[1].Direction==SpbTransferDirectionFromDevice);
    // Only the PD receive buffer is read in longer blocks.
    CHECK(Length>=1 && Register+Length<=256 &&
          (Length<=6 || (Tcpc && (Register==0x30 || Register==0x34) && Length<=28)));
    if(Length<1 || Length>28) return STATUS_INVALID_PARAMETER;
    if(Tcpc && Register==0x2f && Length==1 && UsbTestBoard.FailRx) {
      UsbTestBoard.FailRx--;
      return STATUS_IO_TIMEOUT;
    }
    for(I=0;I<Length;I++)
      Data[I]=Tcpc?UsbTestBoardTcpcRead((UCHAR)(Register+I)):UsbTestBoard.Sc[(UCHAR)(Register+I)];
    *Returned=1+Length;
    return STATUS_SUCCESS;
  }
  CHECK(List->TransferCount==1 && Input->u.BufferType.Length==sizeof(*List));
  if(Tcpc && List->Transfers[0].Buffer.Simple.BufferCb!=2) {
    // PD block writes: the transmit buffer, or the PD alert bits to clear.
    ULONG Cb=List->Transfers[0].Buffer.Simple.BufferCb,I;
    if(Register==0x51) {
      CHECK(Cb>=4 && Cb<=32 && Out[1]==Cb-2);
      RtlCopyMemory(UsbTestBoard.PdTx,Out+1,Cb-1);
    } else {
      CHECK(Register==0x10 && Cb==3 && !(((ULONG)Out[1]|((ULONG)Out[2]<<8))&~0x047CU));
      for(I=0;I<2;I++) {
        UCHAR Unset=(UCHAR)(Out[1+I]&~UsbTestBoard.Tcpc[0x10+I]);
        if (I==1 && (Out[1]&4U)) Unset&=(UCHAR)~4U;
        CHECK(!Unset); // HUSB311 pairs RX_STATUS and RX_OVERFLOW clears.
        UsbTestBoard.Tcpc[0x10+I]&=(UCHAR)~Out[1+I];
      }
    }
    *Returned=Cb;
    return STATUS_SUCCESS;
  }
  CHECK(List->Transfers[0].Buffer.Simple.BufferCb==2);
  if(Tcpc) {
    UCHAR Value=Out[1];
    switch(Register) {
    case 0x1a: case 0x2e: case 0x2f: // the role, header and RX detection
      UsbTestBoard.Tcpc[Register]=Value;break;
    case 0x10: case 0x11: case 0x1f: case 0x98: // write one to clear what is latched
      CHECK(Value && !(Value&~UsbTestBoardTcpcRead(Register)));
      UsbTestBoard.Tcpc[Register]&=(UCHAR)~Value;break;
    // The stock start-up: run values, VCONN and BIST off, VBUS detection on.
    case 0x19:
      CHECK(!(Value&2) && (Value&0xfc)==(UsbTestBoard.Tcpc[0x19]&0xfc));
      if((Value^UsbTestBoard.Tcpc[0x19])&1) CHECK(!(UsbTestBoard.Tcpc[0x1c]&1));
      UsbTestBoard.Tcpc[Register]=Value;break;
    case 0x1c:
      CHECK((Value&0xfe)==(UsbTestBoard.Tcpc[0x1c]&0xfe));
      if(Value&1) {
        CHECK(UsbTestBoard.Partner==BoardAma1 && UsbTestBoard.Tcpc[0x1a]==0x0d);
        CHECK(!(UsbTestBoard.Tcpc[0x19]&1) && !UsbTestBoardVbus());
      }
      UsbTestBoard.Tcpc[Register]=Value;break;
    // TRANSMIT completes when the paired test has a PD partner.
    case 0x50:
      UsbTestBoard.PdTransmits++;
      if((Value&7)==5) {UsbTestBoard.PdHardResets++;UsbTestBoard.Tcpc[0x10]|=0x40;UsbTestBoard.Tcpc[0x2f]=0;}
      else UsbTestBoard.Tcpc[0x10]|=UsbTestBoard.PdAck?0x40:0x10;
      break;
    case 0x23: CHECK(Value==0x33);break;
    case 0x90: CHECK(Value==0x07);UsbTestBoard.Tcpc[Register]=Value;break;
    case 0x95: CHECK(Value==0x01);UsbTestBoard.Tcpc[Register]=Value;break;
    case 0x9b:
      CHECK(Value==0x38 || (Value==0x30 && (UsbTestBoard.Tcpc[0x1c]&1)));
      UsbTestBoard.Tcpc[Register]=Value;break;
    case 0xa1: CHECK(Value==0x0f);UsbTestBoard.Tcpc[Register]=Value;break;
    case 0xaf: CHECK(Value<=1);UsbTestBoard.Tcpc[Register]=Value;break; // receiver dead zone
    case 0x93: CHECK(Value==(UsbTestBoard.Tcpc[0xaf]?0x80:0x81));UsbTestBoard.Tcpc[Register]=Value;break;
    default: CHECK(!"TCPC register outside the source and start-up sets");
    }
  } else {
    CHECK(Register==0x00 || Register==0x03 || Register==0x0a ||
          (UsbTestCharger.Real && UsbTestChgLocked && (Register==1 || Register==2 ||
           (Register>=4 && Register<=8) || Register==0x0d || Register==0x7d ||
           (UsbTestBoard.Sc[0x7d] && (Register==0x82 || Register==0x85 || Register==0x88)))));
    if(Register==0x7d) { // stock sc8989x key: each full sequence toggles the lock
      static const UCHAR Key[]={0x48,0x54,0x53,0x38};
      CHECK(Out[1]==Key[UsbTestBoard.ScKey]);
      UsbTestBoard.ScKey=(UsbTestBoard.ScKey+1)&3;
      if(!UsbTestBoard.ScKey) UsbTestBoard.Sc[0x7d]^=1;
      *Returned=2;return STATUS_SUCCESS;
    }
    if(Register==1) {
      CHECK(Out[1]==(UsbTestBoard.Sc[1]&3U));
      if(UsbTestBoard.DetachOnDpdmWrite) {
        UsbTestBoard.DetachOnDpdmWrite=FALSE;
        UsbTestBoard.Partner=BoardNone;
      }
    }
    if(Register==0x03 && (Out[1]&0x20) && !(UsbTestBoard.Sc[3]&0x20)) {
      UsbTestTcStageAtBoost=UsbTestStageValue(L"TcStage");
    }
    UsbTestBoard.Sc[Register]=Register==3?(UCHAR)(Out[1]&~0x40U):Out[1];UsbTestBoard.ChargerWrites++;
    if(UsbTestBoard.LoseGpioBeforeBoost && Register==3 && !(Out[1]&0x30) && UsbTestBoard.Pin48)
      UsbTestGpioMode=GpioAbsent;
  }
  UsbTestBoardLog(Device,Register,Out[1]);
  (void)UsbTestBoardVbus();
  *Returned=2;
  return STATUS_SUCCESS;
}
static NTSTATUS UsbTestBoardGpio(ULONG Device,ULONG Code,PWDF_MEMORY_DESCRIPTOR Input,
    PWDF_MEMORY_DESCRIPTOR Output,ULONG_PTR *Returned) {
  PUCHAR Data;
  CHECK(Code==IOCTL_GPIO_WRITE_PINS && Input && Output && !Returned);
  if(!Input || !Output) return STATUS_INVALID_PARAMETER;
  CHECK(Input->Type==WdfMemoryDescriptorTypeBuffer && Output->Type==WdfMemoryDescriptorTypeBuffer);
  CHECK(Input->u.BufferType.Length==1 && Output->u.BufferType.Length==1 &&
        Input->u.BufferType.Buffer==Output->u.BufferType.Buffer);
  if(UsbTestBoard.FailPin) {UsbTestBoard.FailPin--;return STATUS_IO_TIMEOUT;}
  Data=Input->u.BufferType.Buffer;CHECK(*Data<=1);
  if(Device==USB_TC_PIN48) UsbTestBoard.Pin48=*Data;
  else {UsbTestBoard.Pin86=*Data;UsbTestBoard.BoostPinWrites++;}
  UsbTestBoard.PinWrites++;UsbTestBoardLog(Device,0,*Data);
  (void)UsbTestBoardVbus();
  return STATUS_SUCCESS;
}
static VOID NTAPI UsbTestSupplyRef(PVOID C) {
  CHECK((C==&UsbTestCharger || C==&UsbTestBat) && !UsbTestCharger.References);
  UsbTestCharger.References++;
}
static VOID NTAPI UsbTestSupplyDrop(PVOID C) {
  CHECK((C==&UsbTestCharger || C==&UsbTestBat) && !UsbTestCharger.Bound &&
        !UsbTestBat.ClientBound && UsbTestCharger.References==1);
  UsbTestCharger.References--;
}
static NTSTATUS NTAPI UsbTestSupplyBind(PVOID C,const MTK_CHARGER_CLIENT *Client,PULONGLONG Token) {
  CHECK(C==&UsbTestCharger && !UsbTestCharger.Bound && UsbTestCharger.References);
  CHECK(Client->Size==sizeof(*Client) && Client->ReadTcpc && Client->ConfirmVbusOn);
  UsbTestCharger.Bound=TRUE;UsbTestCharger.Binds++;
  UsbTestCharger.Client=*Client;*Token=0x123400005678ULL;
  return STATUS_SUCCESS;
}
static NTSTATUS NTAPI UsbTestSupplyUnbind(PVOID C,ULONGLONG Token,ULONG Budget) {
  CHECK(C==&UsbTestCharger && Token==0x123400005678ULL && Budget && UsbTestCharger.Bound);
  UsbTestCharger.Unbinds++;UsbTestCharger.Bound=FALSE;
  UsbTestBoard.Pin48=UsbTestBoard.Pin86=0;
  UsbTestBoard.Sc[3]=0x1a;
  return STATUS_SUCCESS;
}
static NTSTATUS NTAPI UsbTestSupplyReport(PVOID C,ULONGLONG Token,const MTK_CHARGER_INPUT *Input) {
  CHECK(C==&UsbTestCharger && Token==0x123400005678ULL && UsbTestCharger.Bound);
  CHECK(Input->Size==sizeof(*Input) && (Input->Flags&MTK_CHARGER_INPUT_DATA_ACTIVE));
  CHECK(Input->Sequence>UsbTestCharger.Input.Sequence);
  UsbTestCharger.Input=*Input;UsbTestCharger.Reports++;
  return STATUS_SUCCESS;
}
static NTSTATUS NTAPI UsbTestSupplyQuery(PVOID C,ULONGLONG Token,MTK_CHARGER_VBUS_RESULT *R) {
  CHECK(C==&UsbTestCharger && Token==0x123400005678ULL && UsbTestCharger.Bound);
  CHECK(UsbTestIrql==PASSIVE_LEVEL && R->Size==sizeof(*R));
  if(UsbTestCharger.FailQuery) return STATUS_DEVICE_NOT_READY;
  R->ScReg03=UsbTestBoard.Sc[3];
  R->Gpio48=(UCHAR)UsbTestBoardPins();R->Gpio86=(UCHAR)(UsbTestBoardPins()>>8);
  R->State=UsbTestBoard.Pin86?MtkChargerVbusOn:MtkChargerVbusOff;
  return STATUS_SUCCESS;
}
static NTSTATUS NTAPI UsbTestSupplySet(PVOID C,ULONGLONG Token,BOOLEAN Enable,ULONG Budget,MTK_CHARGER_VBUS_RESULT *R) {
  CHECK(C==&UsbTestCharger && Token==0x123400005678ULL && UsbTestCharger.Bound && Budget);
  CHECK(UsbTestIrql==PASSIVE_LEVEL && R->Size==sizeof(*R));
  if(Enable) {
    MTK_CHARGER_CLIENT *Client=&UsbTestCharger.Client;
    MTK_CHARGER_TCPC_EVIDENCE E;
    CHECK(UsbTestGpioMode==GpioOne && UsbTestCharger.Input.Kind==MtkChargerInputNone);
    if(!UsbTestBoard.Pin86) {
      CHECK(!Client->ReadTcpc(Client->Context,&E) && E.VendorId==0x2e99 && E.DeviceId==0x0311);
      CHECK(Client->ConfirmVbusOn(Client->Context,E.CcStatus^1,E.RoleControl)!=0);
      CHECK(!Client->ConfirmVbusOn(Client->Context,E.CcStatus,E.RoleControl));
    }
    if(UsbTestCharger.RejectEnable) return STATUS_DEVICE_NOT_READY;
    UsbTestCharger.Ons++;
  } else UsbTestCharger.Offs++;
  UsbTestBoard.Pin48=UsbTestBoard.Pin86=Enable;
  UsbTestBoard.Sc[3]=Enable?0x2a:0x1a;
  (void)UsbTestBoardVbus();
  return UsbTestSupplyQuery(C,Token,R);
}
static NTSTATUS NTAPI UsbTestQueryCharger(PWDF_DRIVER_GLOBALS Globals,WDFIOTARGET Target,
    LPCGUID Id,PINTERFACE Header,USHORT Size,USHORT Version,PVOID Extra) {
  MTK_CHARGER_INTERFACE *I=(MTK_CHARGER_INTERFACE *)Header;
  UNREFERENCED_PARAMETER(Globals);
  CHECK(UsbTestCharger.Open && Target==TEST_CHARGER_TARGET && !Extra && Id==&GUID_MTK_CHARGER_INTERFACE);
  CHECK(Size==sizeof(*I) && Version==MTK_CHARGER_INTERFACE_VERSION);
  I->Header.Size=Size;I->Header.Version=UsbTestCharger.BadVersion?0:Version;
  I->Header.Context=&UsbTestCharger;
  I->Header.InterfaceReference=UsbTestSupplyRef;I->Header.InterfaceDereference=UsbTestSupplyDrop;
  I->Bind=UsbTestSupplyBind;I->Unbind=UsbTestSupplyUnbind;
  I->ReportInput=UsbTestSupplyReport;I->SetVbusSource=UsbTestSupplySet;I->QueryVbusSource=UsbTestSupplyQuery;
  if(UsbTestCharger.Real) {
    I->Header.Context=&UsbTestBat;
    I->Bind=ChgBind;I->Unbind=ChgUnbind;I->ReportInput=ChgReportInput;
    I->SetVbusSource=ChgSetVbusSource;I->QueryVbusSource=ChgQueryVbusSource;
    I->QuerySinkPolicy=ChgQuerySinkPolicy;
  }
  UsbTestSupplyRef(I->Header.Context);
  return STATUS_SUCCESS;
}
static NTSTATUS UsbTestTcpcCreate(PWDF_DRIVER_GLOBALS Globals,WDFDEVICE Device,
    PWDF_OBJECT_ATTRIBUTES Attributes,WDFIOTARGET *Target) {
  UNREFERENCED_PARAMETER(Globals);
  if(Attributes && Attributes->ContextTypeInfo==WDF_GET_CONTEXT_TYPE_INFO(USB_CHARGER_TARGET)) {
    CHECK(Device==TEST_DEVICE && !UsbTestCharger.Created);
    memset(&UsbTestCharger.Object,0,sizeof(UsbTestCharger.Object));
    UsbTestCharger.Created=TRUE;*Target=TEST_CHARGER_TARGET;return STATUS_SUCCESS;
  }
  if(UsbTestBoard.Active) {
    ULONG N;
    CHECK(Device==TEST_DEVICE && !Attributes && Target && UsbTestIrql==PASSIVE_LEVEL && !UsbTestEndpointLockHeld);
    for(N=0;N<TEST_BOARD_TARGETS && UsbTestBoard.Targets[N].Created;N++) {}
    CHECK(N<TEST_BOARD_TARGETS);
    if(N>=TEST_BOARD_TARGETS) return STATUS_INSUFFICIENT_RESOURCES;
    UsbTestBoard.Targets[N].Created=TRUE;UsbTestBoard.Targets[N].Opened=FALSE;
    *Target=TEST_BOARD_TARGET(N);
    return STATUS_SUCCESS;
  }
  CHECK(Device==TEST_DEVICE && !Attributes && Target);
  CHECK(UsbTestIrql==PASSIVE_LEVEL && !UsbTestTcpc.Created && !UsbTestEndpointLockHeld);
  UsbTestTcpc.Created=TRUE;
  UsbTestTcpc.Create++;
  *Target=TEST_TCPC_TARGET;
  return STATUS_SUCCESS;
}
static NTSTATUS UsbTestTcpcOpen(PWDF_DRIVER_GLOBALS Globals,WDFIOTARGET Target,
    PWDF_IO_TARGET_OPEN_PARAMS Params) {
  static const WCHAR Expected[]=L"\\Device\\RESOURCE_HUB\\0123456789abcdef";
  LONG Slot=UsbTestBoardSlot(Target);
  UNREFERENCED_PARAMETER(Globals);
  if(Target==TEST_CHARGER_TARGET) {
    CHECK(UsbTestCharger.Created && !UsbTestCharger.Open && Params->DesiredAccess==FILE_READ_ATTRIBUTES);
    UsbTestCharger.Open=TRUE;UsbTestCharger.Callbacks=*Params;return STATUS_SUCCESS;
  }
  if(Slot>=0) {
    WCHAR Name[RESOURCE_HUB_PATH_CHARS];
    ULONG Device,Bytes=0;
    CHECK(UsbTestBoard.Targets[Slot].Created && !UsbTestBoard.Targets[Slot].Opened);
    CHECK(UsbTestIrql==PASSIVE_LEVEL && !UsbTestEndpointLockHeld);
    CHECK(Params->Type==WdfIoTargetOpenByName && Params->CreateDisposition==FILE_OPEN);
    for(Device=0;Device<USB_TC_TARGETS;Device++) {
      Bytes=UsbTestHubName(TEST_BOARD_CONNECTION(Device),Name);
      if(Params->TargetDeviceName.Length==Bytes && !memcmp(Params->TargetDeviceName.Buffer,Name,Bytes)) break;
    }
    CHECK(Device<USB_TC_TARGETS);
    if(Device>=USB_TC_TARGETS) return STATUS_OBJECT_NAME_NOT_FOUND;
    // The I2C devices are shared with Acpi.sys; GPIO outputs open write-only.
    if(Device<USB_TC_PIN48)
      CHECK(Params->DesiredAccess==(GENERIC_READ|GENERIC_WRITE) &&
            Params->ShareAccess==(FILE_SHARE_READ|FILE_SHARE_WRITE));
    else {
      CHECK(UsbTestGpioMode==GpioOne && !UsbTestGpioList);
      CHECK(Params->DesiredAccess==GENERIC_WRITE && !Params->ShareAccess);
    }
    UsbTestBoard.Opens[Device]++;
    if(UsbTestBoard.OpenStatus[Device]!=STATUS_SUCCESS) return UsbTestBoard.OpenStatus[Device];
    UsbTestBoard.Targets[Slot].Opened=TRUE;UsbTestBoard.Targets[Slot].Device=Device;
    return STATUS_SUCCESS;
  }
  CHECK(Target==TEST_TCPC_TARGET && UsbTestTcpc.Created && !UsbTestTcpc.Opened);
  CHECK(UsbTestIrql==PASSIVE_LEVEL && !UsbTestEndpointLockHeld);
  CHECK(Params->Type==WdfIoTargetOpenByName && Params->CreateDisposition==FILE_OPEN);
  CHECK(Params->ShareAccess==(FILE_SHARE_READ|FILE_SHARE_WRITE));
  CHECK(Params->DesiredAccess==(GENERIC_READ|GENERIC_WRITE));
  CHECK(Params->TargetDeviceName.Length==sizeof(Expected)-sizeof(WCHAR));
  CHECK(Params->TargetDeviceName.MaximumLength==sizeof(Expected));
  CHECK(!memcmp(Params->TargetDeviceName.Buffer,Expected,sizeof(Expected)));
  UsbTestTcpc.Open++;
  if(UsbTestTcpc.OpenStatus==STATUS_SUCCESS)UsbTestTcpc.Opened=TRUE;
  return UsbTestTcpc.OpenStatus;
}
static VOID UsbTestTcpcClose(PWDF_DRIVER_GLOBALS Globals,WDFIOTARGET Target) {
  LONG Slot=UsbTestBoardSlot(Target);
  UNREFERENCED_PARAMETER(Globals);
  if(Target==TEST_CHARGER_TARGET) {
    CHECK(UsbTestCharger.Created && !UsbTestCharger.Bound && !UsbTestCharger.References);
    UsbTestCharger.Open=FALSE;return;
  }
  if(Slot>=0) {
    CHECK(UsbTestBoard.Targets[Slot].Opened && UsbTestIrql==PASSIVE_LEVEL);
    UsbTestBoard.Targets[Slot].Opened=FALSE;
    UsbTestBoard.Closes[UsbTestBoard.Targets[Slot].Device]++;
    return;
  }
  CHECK(Target==TEST_TCPC_TARGET && UsbTestTcpc.Created && UsbTestTcpc.Opened);
  CHECK(UsbTestIrql==PASSIVE_LEVEL && !UsbTestEndpointLockHeld);
  UsbTestTcpc.Opened=UsbTestTcpc.Locked=FALSE;
  UsbTestTcpc.Close++;
}
static VOID UsbTestObjectDelete(PWDF_DRIVER_GLOBALS Globals,WDFOBJECT Object) {
  LONG Slot=UsbTestBoardSlot((WDFIOTARGET)Object);
  UNREFERENCED_PARAMETER(Globals);
  if(Object==(WDFOBJECT)TEST_HARDWARE_IDS) return;
  if(Object==(WDFOBJECT)TEST_CHARGER_TARGET) {
    CHECK(UsbTestCharger.Created && !UsbTestCharger.Open);
    UsbTestCharger.Created=FALSE;return;
  }
  if(Slot>=0) {
    CHECK(UsbTestBoard.Targets[Slot].Created && !UsbTestBoard.Targets[Slot].Opened);
    UsbTestBoard.Targets[Slot].Created=FALSE;
    return;
  }
  if(Object==(WDFOBJECT)TEST_UCM_CONNECTOR) {
    CHECK(UsbTestUcm.Created && UsbTestUcm.Partner==UcmTypeCPartnerInvalid);
    UsbTestUcm.Created=FALSE;
    return;
  }
  if(Object==(WDFOBJECT)TEST_INTERRUPT) {
    CHECK(FALSE); // KMDF owns the interrupt created in PrepareHardware.
    return;
  }
  CHECK(Object==(WDFOBJECT)TEST_TCPC_TARGET && UsbTestTcpc.Created && !UsbTestTcpc.Opened && !UsbTestTcpc.Locked);
  UsbTestTcpc.Created=FALSE;
  UsbTestTcpc.Delete++;
}
static NTSTATUS UsbTestTcpcIoctl(ULONG Code,PWDF_MEMORY_DESCRIPTOR Input,
    PWDF_MEMORY_DESCRIPTOR Output,PWDF_REQUEST_SEND_OPTIONS Options,ULONG_PTR *Returned) {
  static const UCHAR Registers[]={0,0x19,0x97,0x19,0x97};
  static const ULONG Lengths[]={4,6,1,6,1};
  CHECK(UsbTestIrql==PASSIVE_LEVEL && !UsbTestEndpointLockHeld && !UsbTestController.CoreLock);
  CHECK(UsbTestTcpc.Opened && !Output && Options &&
        Options->Flags==WDF_REQUEST_SEND_OPTION_TIMEOUT && Options->Timeout==WDF_REL_TIMEOUT_IN_MS(50));
  if(Code==IOCTL_SPB_LOCK_CONNECTION) {
    CHECK(!UsbTestTcpc.Locked && !Input && !Returned);
    UsbTestTcpc.Locks++;
    UsbTestTcpc.ReadStep=0;
    if(UsbTestTcpc.LockStatus==STATUS_SUCCESS)UsbTestTcpc.Locked=TRUE;
    return UsbTestTcpc.LockStatus;
  }
  if(Code==IOCTL_SPB_UNLOCK_CONNECTION) {
    CHECK(UsbTestTcpc.Locked && !Input && !Returned);
    UsbTestTcpc.Unlocks++;
    if(UsbTestTcpc.UnlockStatus==STATUS_SUCCESS)UsbTestTcpc.Locked=FALSE;
    return UsbTestTcpc.UnlockStatus;
  }
  CHECK(Code==IOCTL_SPB_EXECUTE_SEQUENCE && UsbTestTcpc.Locked && Input && Returned);
  if(!Input || !Returned)return STATUS_INVALID_PARAMETER;
  PSPB_TRANSFER_LIST List=Input->u.BufferType.Buffer;
  CHECK(Input->Type==WdfMemoryDescriptorTypeBuffer &&
        Input->u.BufferType.Length==sizeof(*List)+sizeof(List->Transfers[0]));
  CHECK(List->Size==sizeof(*List) && List->TransferCount==2);
  SPB_TRANSFER_LIST_ENTRY *Write=&List->Transfers[0],*Read=&List->Transfers[1];
  CHECK(Write->Direction==SpbTransferDirectionToDevice && Read->Direction==SpbTransferDirectionFromDevice);
  CHECK(Write->Buffer.Format==SpbTransferBufferFormatSimple && Read->Buffer.Format==SpbTransferBufferFormatSimple);
  CHECK(!Write->DelayInUs && !Read->DelayInUs && Write->Buffer.Simple.BufferCb==1);
  ULONG Step=UsbTestTcpc.ReadStep++;
  CHECK(Step<ARRAYSIZE(Registers));
  if(Step>=ARRAYSIZE(Registers))return STATUS_INVALID_PARAMETER;
  PUCHAR Data=Read->Buffer.Simple.Buffer;
  CHECK(*(PUCHAR)Write->Buffer.Simple.Buffer==Registers[Step] && Read->Buffer.Simple.BufferCb==Lengths[Step]);
  UsbTestTcpc.Reads++;
  if(UsbTestTcpc.FailAt==Step+1)return UsbTestTcpc.ReadStatus;
  if(Step==0) {
    const UCHAR Id[]={UsbTestTcpc.WrongIdentity?0x98:0x99,0x2e,0x11,0x03};
    memcpy(Data,Id,sizeof(Id));
  } else if(Step==1 || Step==3) {
    // State: the sample layout; bits 25 to 27 are VCONN, orientation and BIST.
    ULONG State=Step==1?UsbTestTcpc.FirstState:UsbTestTcpc.SecondState;
    memset(Data,0,6);
    Data[0]=(UCHAR)(((State>>26)&1U)|(((State>>27)&1U)<<1));
    Data[1]=(UCHAR)(State>>16);Data[3]=(UCHAR)((State>>25)&1U);
    Data[4]=(UCHAR)(State>>8);Data[5]=(UCHAR)State;
  } else {
    Data[0]=UsbTestTcpc.Safe0V?0x82:0x80;
  }
  *Returned=Lengths[Step]+(UsbTestTcpc.ShortAt!=Step+1);
  return STATUS_SUCCESS;
}
static NTSTATUS UsbTestSendIoctl(PWDF_DRIVER_GLOBALS Globals,WDFIOTARGET Target,WDFREQUEST Request,
    ULONG Code,PWDF_MEMORY_DESCRIPTOR Input,PWDF_MEMORY_DESCRIPTOR Output,
    PWDF_REQUEST_SEND_OPTIONS Options,ULONG_PTR *Returned) {
  PACPI_EVAL_INPUT_BUFFER In;PACPI_EVAL_OUTPUT_BUFFER Out;
  BOOLEAN Clock,Gate,Typec,Route,Motp;
  LONG Slot=UsbTestBoardSlot(Target);
  UNREFERENCED_PARAMETER(Globals);UNREFERENCED_PARAMETER(Request);
  if(Target==TEST_TCPC_TARGET)return UsbTestTcpcIoctl(Code,Input,Output,Options,Returned);
  if(Slot>=0) {
    ULONG Device=UsbTestBoard.Targets[Slot].Device;
    CHECK(UsbTestBoard.Targets[Slot].Opened && UsbTestIrql==PASSIVE_LEVEL && !UsbTestEndpointLockHeld);
    CHECK(Options && Options->Flags==WDF_REQUEST_SEND_OPTION_TIMEOUT && Options->Timeout==WDF_REL_TIMEOUT_IN_MS(50));
    if(Device<USB_TC_PIN48) {
      CHECK(Code==IOCTL_SPB_EXECUTE_SEQUENCE && !Output);
      return UsbTestBoardI2c(Device,Input,Returned);
    }
    return UsbTestBoardGpio(Device,Code,Input,Output,Returned);
  }
  CHECK(Target==TEST_TARGET&&Code==IOCTL_ACPI_EVAL_METHOD&&Input&&Output&&Options&&Returned);
  CHECK(!UsbTestEndpointLockHeld);
  In=Input->u.BufferType.Buffer;Out=Output->u.BufferType.Buffer;
  CHECK(Options->Timeout==(!memcmp(In->MethodName,"CPIN",4)?WDF_REL_TIMEOUT_IN_MS(500):WDF_REL_TIMEOUT_IN_SEC(1)));
  CHECK(Input->Type==WdfMemoryDescriptorTypeBuffer&&Output->Type==WdfMemoryDescriptorTypeBuffer);
  Clock=memcmp(In->MethodName,"MCLK",4)==0;
  Gate=memcmp(In->MethodName,"MGON",4)==0;
  Typec=memcmp(In->MethodName,"MTCV",4)==0;
  Route=memcmp(In->MethodName,"MROU",4)==0;
  Motp=memcmp(In->MethodName,"MOTP",4)==0 || memcmp(In->MethodName,"CPIN",4)==0;
  if(Motp) {
    CHECK(In->Signature==ACPI_EVAL_INPUT_BUFFER_SIGNATURE && UsbTestIrql==PASSIVE_LEVEL && UsbTestBoard.Active);
    UsbTestBoard.MotpCalls++;
    if(UsbTestBoard.FailMotp) {UsbTestBoard.FailMotp--;return STATUS_IO_TIMEOUT;}
  } else if(Gate) {
    PACPI_EVAL_INPUT_BUFFER_SIMPLE_INTEGER Arg=Input->u.BufferType.Buffer;
    CHECK(Input->u.BufferType.Length==sizeof(*Arg));
    CHECK(Arg->Signature==ACPI_EVAL_INPUT_BUFFER_SIMPLE_INTEGER_SIGNATURE);
    UsbTestGateCalls++;
    UsbTestGateArgument=Arg->IntegerArgument;
    if(!NT_SUCCESS(UsbTestGateStatus))return UsbTestGateStatus;
    if(UsbTestGateLatches)UsbTestClockIdentity=UsbTestGateReply;
  } else if(Clock) {
    CHECK(In->Signature==ACPI_EVAL_INPUT_BUFFER_SIGNATURE);
    UsbTestClockCalls++;
    if(!NT_SUCCESS(UsbTestClockStatus))return UsbTestClockStatus;
  } else if(Typec) {
    CHECK(In->Signature==ACPI_EVAL_INPUT_BUFFER_SIGNATURE);
    CHECK(UsbTestIrql==PASSIVE_LEVEL);
    UsbTestTypecCalls++;
    if(!NT_SUCCESS(UsbTestTypecStatus))return UsbTestTypecStatus;
  } else if(Route) {
    PACPI_EVAL_INPUT_BUFFER_SIMPLE_INTEGER Arg=Input->u.BufferType.Buffer;
    CHECK(Input->u.BufferType.Length==sizeof(*Arg));
    CHECK(Arg->Signature==ACPI_EVAL_INPUT_BUFFER_SIMPLE_INTEGER_SIGNATURE);
    CHECK(UsbTestIrql==PASSIVE_LEVEL && !UsbTestController.CoreLock);
    UsbTestRouteCalls++;
    UsbTestRouteArgument=Arg->IntegerArgument;
    if(!NT_SUCCESS(UsbTestRouteStatus))return UsbTestRouteStatus;
  } else {
    CHECK(In->Signature==ACPI_EVAL_INPUT_BUFFER_SIGNATURE);
    CHECK(memcmp(In->MethodName,"MHRD",4)==0);
    UsbTestAcpiCalls++;
    if(UsbTestAcpiVariant==1)return STATUS_IO_TIMEOUT;
  }
  memset((PVOID)Out,0,Output->u.BufferType.Length);
  Out->Signature=ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE;Out->Count=1;Out->Length=sizeof(*Out);
  Out->Argument[0].Type=ACPI_METHOD_ARGUMENT_INTEGER;Out->Argument[0].DataLength=sizeof(ULONG);
  Out->Argument[0].Argument=Clock?UsbTestClockIdentity:1;*Returned=sizeof(*Out);
  if(Clock)return STATUS_SUCCESS;
  if(Motp) {
    Out->Argument[0].Argument=UsbTestBoardPins();
    return STATUS_SUCCESS;
  }
  if(Route) {
    Out->Argument[0].Argument=(UsbTestRoutePerPath && UsbTestRouteArgument<4U)?
        UsbTestRouteReplies[UsbTestRouteArgument]:UsbTestRouteReply;
    return STATUS_SUCCESS;
  }
  if(Typec) {
    Out->Argument[0].Argument=UsbTestTypecSample;
    if(UsbTestTypecBadReply)Out->Argument[0].DataLength=0;
    return STATUS_SUCCESS;
  }
  if(Gate) {
    Out->Argument[0].Argument=UsbTestGateReply;
    if(UsbTestGateBadReply)Out->Argument[0].DataLength=0;
    return STATUS_SUCCESS;
  }
  switch(UsbTestAcpiVariant) {
    case 2:Out->Signature=0;break;
    case 3:Out->Count=2;break;
    case 4:Out->Length=1;break;
    case 5:Out->Argument[0].Type=ACPI_METHOD_ARGUMENT_BUFFER;break;
    case 6:Out->Argument[0].DataLength=8;break;
    case 7:Out->Argument[0].Argument=0;break;
    case 8:*Returned=Output->u.BufferType.Length+1;break;
    case 9:UsbTestHandoff[0]=0;break;
  }
  return STATUS_SUCCESS;
}
static VOID UsbTestFireQueueStop(WDFQUEUE Queue) {
  TEST_QUEUE_SLOT *Q=UsbTestFindQueue(Queue);CHECK(Q&&Q->StopCallback&&Q->StopContext);
  if(Q&&Q->StopCallback) {
    EVT_WDF_IO_QUEUE_STATE *Callback=Q->StopCallback;WDFCONTEXT Context=Q->StopContext;
    Q->StopCallback=NULL;Q->StopContext=NULL;
    while(Q->Count) {
      WDFREQUEST Request=Q->Requests[0];
      for(ULONG I=1;I<Q->Count;I++)Q->Requests[I-1]=Q->Requests[I];
      Q->Count--;UsbQueuedCancel(Queue,Request);
    }
    Callback(Queue,Context);
  }
}
static VOID UsbTestRunDpc(VOID) {
  if(UsbTestDpcQueued){
    ULONG Old=UsbTestIrql;UsbTestDpcQueued=0;UsbTestIrql=DISPATCH_LEVEL;
    UsbCompletionDpc(&UsbTestController.CompletionDpc,&UsbTestController,NULL,NULL);UsbTestIrql=Old;
  }
}
MTK_MUSB_PLATFORM_STATUS UsbTestPlatformIdle(const MTK_MUSB_PLATFORM_IO *Io,uint32_t SessionClear) {
  UsbTestIdleCalls++;CHECK(Io&&Io->Context==&UsbTestController&&Io->ControllerLength==USB_BYTES);
  CHECK(!SessionClear&&Io->Read8&&Io->Read16&&Io->Read32&&Io->Write8&&Io->TryLock&&Io->Unlock);
  return UsbTestIdleResult;
}
MTK_MUSB_PLATFORM_STATUS UsbTestPlatformFifo(const MTK_MUSB_PLATFORM_IO *Io) {
  UsbTestFifoCalls++;CHECK(Io&&Io->Context==&UsbTestController);
  if(UsbTestDevctlAfterFifo) { UsbTestRegisters[0x60]=UsbTestDevctlAfterFifo;UsbTestDevctlAfterFifo=0; }
  return UsbTestFifoResult;
}
MTK_MUSB_PLATFORM_STATUS UsbTestPlatformAck(const MTK_MUSB_PLATFORM_IO *Io) {
  UsbTestAckCalls++;CHECK(Io&&Io->Context==&UsbTestController&&Io->ControllerLength==USB_BYTES);
  CHECK((!UsbTestController.Online && UsbTestController.Stopping) ||
        (UsbTestController.WaitingForVbus && UsbTestController.WorkerThread));
  if(UsbTestDropVbusOnAck) {
    UsbTestRegisters[USB_DEVCTL_REGISTER]&=(UCHAR)~0x18U; // DEVCTL VBUS[4:3]
    UsbTestDropVbusOnAck=FALSE;
  }
  return UsbTestIdleResult;
}
/* The portable core test covers the register sequence. Here the previous
 * owner's endpoints and DMA stop and the host POWER bits are installed. */
MTK_MUSB_PLATFORM_STATUS UsbTestTakeOver(const MTK_MUSB_PLATFORM_IO *Io) {
  UsbTestTakeOverCalls++;
  UsbTestStageAtTakeOver=UsbTestStageValue(L"Stage");
  CHECK(Io&&Io->Context==&UsbTestController&&Io->ControllerLength==USB_BYTES);
  CHECK(UsbTestIrql==PASSIVE_LEVEL && !UsbTestController.CoreLock);
  CHECK(UsbTestController.Core.State==MUSB_HOST_STATE_HALTED);
  if(UsbTestTakeOverResult==MtkMusbPlatformSuccess) {
    UsbTestRegisters[USB_REG_INTRUSBE]=0;UsbTestRegisters[0x214]=0;
    UsbTestRegisters[USB_REG_POWER]=(UCHAR)((UsbTestRegisters[USB_REG_POWER]&~0x4eU)|0x21U);
    UsbTestIdleResult=MtkMusbPlatformSuccess;
  }
  return UsbTestTakeOverResult;
}
MTK_MUSB_PLATFORM_STATUS UsbTestRestoreFifo(const MTK_MUSB_PLATFORM_IO *Io) {
  UsbTestFifoRestores++;
  CHECK(Io&&Io->Context==&UsbTestController&&Io->ControllerLength==USB_BYTES);
  CHECK(UsbTestAckCalls && ((!UsbTestController.Online && UsbTestController.Stopping) ||
        (UsbTestController.WaitingForVbus && UsbTestController.WorkerThread)));
  CHECK(UsbTestController.Core.State==MUSB_HOST_STATE_HALTED);
  return UsbTestFifoRestoreResult;
}
static VOID UsbTestUcxFailed(PUCX_DRIVER_GLOBALS Globals,UCXCONTROLLER C) {
  UNREFERENCED_PARAMETER(Globals);CHECK(C==TEST_UCX);UsbTestControllerFailed++;
  UsbTestResetFailedOrder=++UsbTestResetSequence;
}
static VOID UsbTestUcxResetComplete(PUCX_DRIVER_GLOBALS Globals,UCXCONTROLLER C,PUCX_CONTROLLER_RESET_COMPLETE_INFO Info) {
  USB_CONTROLLER *D=&UsbTestController;
  UNREFERENCED_PARAMETER(Globals);
  CHECK(C==TEST_UCX && Info && Info->Size==sizeof(*Info) &&
        Info->UcxControllerState==UcxControllerStateLost);
  CHECK(!D->ResetThread && D->ResetDrained.Header.SignalState==1);
  if(Info->UcxCoordinated) {
    UsbTestResetCompleteCalls++;UsbTestResetCompleteOrder=++UsbTestResetSequence;
    return;
  }
  /* A reset UCX took no part in: it has not prepared the endpoints, so it
   * purges each one now and the call returns when all have answered (ucx01000
   * controller state machine). The driver holds no lock and can block. */
  CHECK(UsbTestIrql==PASSIVE_LEVEL && !UsbTestEndpointLockHeld && !D->CoreLock && !D->WorkerThread);
  CHECK(D->Online && !D->Stopping && D->SeenD0);
  UsbTestStateLostCalls++;
  if(!IsListEmpty(&D->Endpoints)) {
    ULONG Done=UsbTestUcxPurgeDoneCount;
    CHECK(UsbTestEndpoint.Stopped && !UsbTestDevice.Enabled && !UsbTestDevice.Address);
    UsbEndpointPurge(TEST_UCX,TEST_ENDPOINT);
    // The queues were purged at D0 exit and hold nothing: WDF answers at once.
    UsbTestFireQueueStop(UsbTestEndpoint.Incoming);UsbTestFireQueueStop(UsbTestEndpoint.Pending);
    CHECK(UsbTestUcxPurgeDoneCount==Done+1);
  }
}
static POWER_ACTION UsbTestGetSystemPowerAction(PWDF_DRIVER_GLOBALS Globals,WDFDEVICE Device) {
  UNREFERENCED_PARAMETER(Globals);
  CHECK(Device==TEST_DEVICE && UsbTestIrql==PASSIVE_LEVEL);
  return UsbTestPowerAction;
}
static NTSTATUS UsbTestUcxInit(PUCX_DRIVER_GLOBALS Globals,PWDFDEVICE_INIT Init) {
  UNREFERENCED_PARAMETER(Globals);CHECK(Init==(PWDFDEVICE_INIT)(ULONG_PTR)0x400);return STATUS_SUCCESS;
}
static VOID UsbTestSetPowerCallbacks(PWDF_DRIVER_GLOBALS Globals,PWDFDEVICE_INIT Init,PWDF_PNPPOWER_EVENT_CALLBACKS Callbacks) {
  UNREFERENCED_PARAMETER(Globals);CHECK(Init==(PWDFDEVICE_INIT)(ULONG_PTR)0x400&&Callbacks);
  UsbTestPowerCallbacks=*Callbacks;
}
static NTSTATUS UsbTestInterruptCreate(PWDF_DRIVER_GLOBALS Globals,WDFDEVICE Device,
    PWDF_INTERRUPT_CONFIG Config,PWDF_OBJECT_ATTRIBUTES Attributes,WDFINTERRUPT *Interrupt) {
  ULONG Index;
  UNREFERENCED_PARAMETER(Globals);
  CHECK(Device==TEST_DEVICE && !Attributes && Config && Config->Size==sizeof(*Config));
  for(Index=0;Index<UsbTestRawCount;Index++) if(UsbTestRaw[Index].Type==CmResourceTypeInterrupt) break;
  CHECK(Index<UsbTestRawCount && Config->InterruptRaw==&UsbTestRaw[Index] &&
        Config->InterruptTranslated==&UsbTestTranslated[Index]);
  CHECK(Config->EvtInterruptIsr && Config->EvtInterruptDpc && Config->EvtInterruptDisable);
  CHECK(!Config->PassiveHandling && !Config->AutomaticSerialization);
  CHECK(!UsbTestInterrupt.Created);
  UsbTestInterrupt.Create++;
  if(!NT_SUCCESS(UsbTestInterrupt.CreateStatus)) return UsbTestInterrupt.CreateStatus;
  UsbTestInterrupt.Config=*Config;
  UsbTestInterrupt.Created=TRUE;
  *Interrupt=TEST_INTERRUPT;
  return STATUS_SUCCESS;
}
static WDFDEVICE UsbTestInterruptGetDevice(PWDF_DRIVER_GLOBALS Globals,WDFINTERRUPT Interrupt) {
  UNREFERENCED_PARAMETER(Globals);
  CHECK(Interrupt==TEST_INTERRUPT && UsbTestIrql==TEST_USB_DIRQL && UsbTestInterrupt.Connected);
  return TEST_DEVICE;
}
static BOOLEAN UsbTestInterruptSynchronize(PWDF_DRIVER_GLOBALS Globals,WDFINTERRUPT Interrupt,
    PFN_WDF_INTERRUPT_SYNCHRONIZE Callback,WDFCONTEXT Context) {
  BOOLEAN Result;
  ULONG Previous=UsbTestIrql;
  UNREFERENCED_PARAMETER(Globals);
  CHECK(Interrupt==TEST_INTERRUPT && UsbTestInterrupt.Connected && UsbTestEndpointLockHeld &&
        UsbTestIrql<=DISPATCH_LEVEL && Callback);
  UsbTestIrql=TEST_USB_DIRQL;
  Result=Callback(Interrupt,Context);
  UsbTestIrql=Previous;
  return Result;
}
static BOOLEAN UsbTestInterruptQueueDpc(PWDF_DRIVER_GLOBALS Globals,WDFINTERRUPT Interrupt) {
  UNREFERENCED_PARAMETER(Globals);
  CHECK(Interrupt==TEST_INTERRUPT && UsbTestInterrupt.Connected && UsbTestIrql==TEST_USB_DIRQL);
  if(UsbTestInterrupt.Pending) return FALSE;
  UsbTestInterrupt.Pending=1;
  return TRUE;
}
static BOOLEAN UsbTestRunPortIsr(VOID) {
  BOOLEAN Result;
  CHECK(UsbTestInterrupt.Connected && UsbTestIrql==PASSIVE_LEVEL && !UsbTestEndpointLockHeld);
  if(!UsbTestInterrupt.Config.EvtInterruptIsr) return FALSE;
  UsbTestIrql=TEST_USB_DIRQL;
  Result=UsbTestInterrupt.Config.EvtInterruptIsr(TEST_INTERRUPT,0);
  UsbTestIrql=PASSIVE_LEVEL;
  return Result;
}
static VOID UsbTestRunPortDpc(VOID) {
  CHECK(UsbTestInterrupt.Pending && UsbTestIrql==PASSIVE_LEVEL);
  if(!UsbTestInterrupt.Pending) return;
  UsbTestInterrupt.Pending=0;
  UsbTestIrql=DISPATCH_LEVEL;
  UsbTestInterrupt.Config.EvtInterruptDpc(TEST_INTERRUPT,(WDFOBJECT)TEST_DEVICE);
  UsbTestIrql=PASSIVE_LEVEL;
}
static VOID UsbTestStartPortInterrupt(WDF_POWER_DEVICE_STATE Previous) {
  CHECK(UsbTestInterrupt.Created && !UsbTestInterrupt.Connected);
  UsbTestInterrupt.Connected=TRUE;
  CHECK(UsbD0PostInterruptsEnabled(TEST_DEVICE,Previous)==STATUS_SUCCESS);
}
static VOID UsbTestStopPortInterrupt(WDF_POWER_DEVICE_STATE Target) {
  CHECK(UsbTestInterrupt.Connected);
  CHECK(UsbD0PreInterruptsDisabled(TEST_DEVICE,Target)==STATUS_SUCCESS);
  if(UsbTestInterrupt.Pending) UsbTestRunPortDpc();
  if(UsbTestInterrupt.Config.EvtInterruptDisable) {
    UsbTestIrql=TEST_USB_DIRQL;
    CHECK(UsbTestInterrupt.Config.EvtInterruptDisable(TEST_INTERRUPT,TEST_DEVICE)==STATUS_SUCCESS);
    UsbTestIrql=PASSIVE_LEVEL;
  }
  UsbTestInterrupt.Connected=FALSE;
}
static VOID UsbTestPnpRelease(VOID) {
  CHECK(UsbTestInterrupt.Created && !UsbTestInterrupt.Connected && !UsbTestInterrupt.Pending);
  CHECK(UsbRelease(TEST_DEVICE,TEST_TRANSLATED_RESOURCES)==STATUS_SUCCESS);
  CHECK(!UsbTestController.Registers && !UsbTestController.Interrupt);
  UsbTestInterrupt.Created=FALSE;
  UsbTestInterrupt.Delete++; // Framework cleanup follows the driver callback.
}
static NTSTATUS UsbTestAssignIdle(PWDF_DRIVER_GLOBALS Globals,WDFDEVICE Device,
    PWDF_DEVICE_POWER_POLICY_IDLE_SETTINGS Settings) {
  UNREFERENCED_PARAMETER(Globals);
  UNREFERENCED_PARAMETER(Device);UNREFERENCED_PARAMETER(Settings);
  UsbTestIdleAssignments++;
  return STATUS_NOT_SUPPORTED;
}
static NTSTATUS UsbTestCreateDevice(PWDF_DRIVER_GLOBALS Globals,PWDFDEVICE_INIT *Init,PWDF_OBJECT_ATTRIBUTES Attributes,WDFDEVICE *Device) {
  UNREFERENCED_PARAMETER(Globals);CHECK(Init&&*Init==(PWDFDEVICE_INIT)(ULONG_PTR)0x400&&Attributes&&Device);
  CHECK(Attributes->SynchronizationScope==WdfSynchronizationScopeNone&&
        Attributes->EvtCleanupCallback==(UsbTestAddActive==2?NULL:UsbCleanup));
  CHECK(Attributes->ExecutionLevel==WdfExecutionLevelPassive);
  *Init=NULL;*Device=TEST_DEVICE;return STATUS_SUCCESS;
}
static NTSTATUS UsbTestCreateSpinLock(PWDF_DRIVER_GLOBALS Globals,PWDF_OBJECT_ATTRIBUTES Attributes,WDFSPINLOCK *Lock) {
  UNREFERENCED_PARAMETER(Globals);CHECK(Attributes&&Attributes->ParentObject==TEST_DEVICE&&Lock);
  *Lock=(WDFSPINLOCK)(ULONG_PTR)0x303;return STATUS_SUCCESS;
}
static NTSTATUS UsbTestCreateWorkItem(PWDF_DRIVER_GLOBALS Globals,PWDF_WORKITEM_CONFIG Config,PWDF_OBJECT_ATTRIBUTES Attributes,WDFWORKITEM *Work) {
  UNREFERENCED_PARAMETER(Globals);CHECK(Config&&Attributes&&Work);
  CHECK((Config->EvtWorkItemFunc==UsbWork||Config->EvtWorkItemFunc==UsbTcWork)&&
        !Config->AutomaticSerialization&&Attributes->ParentObject==TEST_DEVICE);
  *Work=Config->EvtWorkItemFunc==UsbTcWork?TEST_TC_WORKER:TEST_WORKER;
  return STATUS_SUCCESS;
}
static NTSTATUS UsbTestCreateTimer(PWDF_DRIVER_GLOBALS Globals,PWDF_TIMER_CONFIG Config,PWDF_OBJECT_ATTRIBUTES Attributes,WDFTIMER *Timer) {
  UNREFERENCED_PARAMETER(Globals);CHECK(Config&&Attributes&&Timer);
  if(Config&&Config->EvtTimerFunc==UsbTcTimer) {
    // One-shot: every USB-C step picks its own next delay.
    CHECK(!Config->Period&&!Config->AutomaticSerialization&&
          Config->TolerableDelay==0&&Config->UseHighResolutionTimer==WdfTrue);
    CHECK(Attributes->ParentObject==TEST_DEVICE&&Attributes->ExecutionLevel==WdfExecutionLevelDispatch);
    *Timer=TEST_TC_TIMER;return STATUS_SUCCESS;
  }
  CHECK(Config->EvtTimerFunc==UsbTimer&&!Config->Period&&!Config->AutomaticSerialization&&
        Config->TolerableDelay==0&&Config->UseHighResolutionTimer==WdfTrue&&Attributes->ParentObject==TEST_DEVICE);
  CHECK(Attributes->ExecutionLevel==WdfExecutionLevelDispatch);
  *Timer=TEST_TIMER;return STATUS_SUCCESS;
}
static NTSTATUS UsbTestCreateController(PUCX_DRIVER_GLOBALS Globals,WDFDEVICE Device,PUCX_CONTROLLER_CONFIG Config,PWDF_OBJECT_ATTRIBUTES Attributes,UCXCONTROLLER *Controller) {
  UNREFERENCED_PARAMETER(Globals);CHECK(Device==TEST_DEVICE&&Config&&Attributes&&Controller);
  CHECK(Config->EvtControllerUsbDeviceAdd==UsbDeviceAdd&&Config->EvtControllerReset==UsbControllerReset);
  CHECK(Config->EvtControllerGetCurrentFrameNumber==UsbFrame&&Config->EvtControllerQueryUsbCapability==UsbCapability);
  UsbTestUcxCreates++;*Controller=TEST_UCX;return STATUS_SUCCESS;
}
static NTSTATUS UsbTestCreateRoot(PUCX_DRIVER_GLOBALS Globals,UCXCONTROLLER Controller,PUCX_ROOTHUB_CONFIG Config,PWDF_OBJECT_ATTRIBUTES Attributes,UCXROOTHUB *Root) {
  UNREFERENCED_PARAMETER(Globals);CHECK(Controller==TEST_UCX&&Config&&Attributes&&Root);
  CHECK(Config->EvtRootHubClearHubFeature==UsbRootControl&&Config->EvtRootHubClearPortFeature==UsbRootControl);
  CHECK(Config->EvtRootHubGetHubStatus==UsbRootControl&&Config->EvtRootHubGetPortStatus==UsbRootControl);
  CHECK(Config->EvtRootHubSetHubFeature==UsbRootControl&&Config->EvtRootHubSetPortFeature==UsbRootControl);
  CHECK(Config->EvtRootHubGetPortErrorCount==UsbRootControl&&Config->EvtRootHubInterruptTx==UsbRootInterrupt);
  CHECK(Config->EvtRootHubControlUrb==NULL);
  UsbTestRootCreates++;*Root=TEST_ROOTHUB;return STATUS_SUCCESS;
}
static NTSTATUS UsbTestCreateInterface(PWDF_DRIVER_GLOBALS Globals,WDFDEVICE Device,CONST GUID *Guid,PCUNICODE_STRING Reference) {
  static const UCHAR Tail[8]={0x8a,0x92,0x1e,0x68,0x61,0xe6,0xaf,0x27};ULONG I;
  UNREFERENCED_PARAMETER(Globals);CHECK(Device==TEST_DEVICE&&Guid&&!Reference);
  if(UsbTestAddActive==2) {
    CHECK(!UsbTestDefaultQueues&&!UsbTestUcxCreates&&!UsbTestRootCreates);
  } else {
    CHECK(UsbTestDefaultQueues==1&&UsbTestUcxCreates==1&&UsbTestRootCreates==1);
  }
  // The accessory device interface first, after its query interface.
  if(UsbTestInterfaceCalls==0 && !UsbTestController.UrsHost) {
    CHECK(UsbTestAccQueries==1&&!memcmp(Guid,&GUID_DEVINTERFACE_MTK_TYPEC_ACCESSORY,sizeof(*Guid)));
    UsbTestInterfaceCalls++;return UsbTestInterfaceStatus;
  }
  if(!memcmp(Guid,&GUID_DEVINTERFACE_MTK_TYPEC_DEVICE_PORT,sizeof(*Guid))) {
    CHECK(UsbTestInterfaceCalls==1&&UsbTestDevicePortQueries==1);
    UsbTestInterfaceCalls++;return UsbTestInterfaceStatus;
  }
  if(!memcmp(Guid,&GUID_DEVINTERFACE_MTK_TYPEC_ROLE_PORT,sizeof(*Guid))) {
    CHECK(UsbTestAddActive==2&&UsbTestInterfaceCalls==2&&UsbTestRolePortQueries==1);
    UsbTestInterfaceCalls++;
    return UsbTestInterfaceStatus;
  }
  CHECK(Guid->Data1==0x3abf6f2d&&Guid->Data2==0x71c4&&Guid->Data3==0x462a);
  for(I=0;I<8;I++)CHECK(Guid->Data4[I]==Tail[I]);
  UsbTestInterfaceCalls++;return UsbTestInterfaceStatus;
}
static NTSTATUS UsbTestUcmInitialize(PUCM_DRIVER_GLOBALS Globals,WDFDEVICE Device,PUCM_MANAGER_CONFIG Config) {
  UNREFERENCED_PARAMETER(Globals);
  CHECK(Device==TEST_DEVICE && Config && Config->Size==sizeof(*Config));
  UsbTestUcm.Initializes++;
  return STATUS_SUCCESS;
}
static NTSTATUS UsbTestUcmCreate(PUCM_DRIVER_GLOBALS Globals,WDFDEVICE Device,PUCM_CONNECTOR_CONFIG Config,
                                PWDF_OBJECT_ATTRIBUTES Attributes,UCMCONNECTOR *Connector) {
  UNREFERENCED_PARAMETER(Globals);
  CHECK(Device==TEST_DEVICE && Attributes && Connector && !UsbTestUcm.Created);
  CHECK(Config->ConnectorId==0 && Config->TypeCConfig->SupportedOperatingModes==UcmTypeCOperatingModeDrp);
  CHECK(Config->TypeCConfig->EvtSetDataRole==UsbConnectorSetDataRole &&
        Config->PdConfig->EvtSetPowerRole==UsbConnectorSetPowerRole);
  UsbTestUcm.Created=TRUE;UsbTestUcm.Creates++;*Connector=TEST_UCM_CONNECTOR;
  return STATUS_SUCCESS;
}
static NTSTATUS UsbTestUcmAttach(PUCM_DRIVER_GLOBALS Globals,UCMCONNECTOR Connector,
                               PUCM_CONNECTOR_TYPEC_ATTACH_PARAMS Params) {
  UNREFERENCED_PARAMETER(Globals);
  CHECK(UsbTestIrql==PASSIVE_LEVEL && Connector==TEST_UCM_CONNECTOR && UsbTestUcm.Created);
  CHECK(UsbTestUcm.Partner==UcmTypeCPartnerInvalid && Params->Partner!=UcmTypeCPartnerInvalid);
  UsbTestUcm.Partner=Params->Partner;UsbTestUcm.Current=Params->CurrentAdvertisement;UsbTestUcm.Attaches++;
  return STATUS_SUCCESS;
}
static NTSTATUS UsbTestUcmDetach(PUCM_DRIVER_GLOBALS Globals,UCMCONNECTOR Connector) {
  UNREFERENCED_PARAMETER(Globals);
  CHECK(UsbTestIrql==PASSIVE_LEVEL && Connector==TEST_UCM_CONNECTOR &&
        UsbTestUcm.Partner!=UcmTypeCPartnerInvalid);
  UsbTestUcm.Partner=UcmTypeCPartnerInvalid;UsbTestUcm.Detaches++;
  return STATUS_SUCCESS;
}
static NTSTATUS UsbTestUcmCurrent(PUCM_DRIVER_GLOBALS Globals,UCMCONNECTOR Connector,UCM_TYPEC_CURRENT Current) {
  UNREFERENCED_PARAMETER(Globals);
  CHECK(Connector==TEST_UCM_CONNECTOR && Current!=UcmTypeCCurrentInvalid);
  UsbTestUcm.Current=Current;
  return STATUS_SUCCESS;
}
static NTSTATUS UsbTestUcmCaps(PUCM_DRIVER_GLOBALS Globals,UCMCONNECTOR Connector,
                              UCM_PD_POWER_DATA_OBJECT Pdos[],UCHAR Count) {
  UNREFERENCED_PARAMETER(Globals);
  CHECK(Connector==TEST_UCM_CONNECTOR && Pdos && Count>0 && Count<=USB_PD_MAX_OBJECTS);
  UsbTestUcm.SourceCaps+=Count;
  return STATUS_SUCCESS;
}
static NTSTATUS UsbTestUcmContract(PUCM_DRIVER_GLOBALS Globals,UCMCONNECTOR Connector,
                                  PUCM_CONNECTOR_PD_CONN_STATE_CHANGED_PARAMS Params) {
  UNREFERENCED_PARAMETER(Globals);
  CHECK(Connector==TEST_UCM_CONNECTOR && Params->PdConnState==UcmPdConnStateNegotiationSucceeded);
  UsbTestUcm.Rdo=Params->Rdo.Ul;UsbTestUcm.Contracts++;
  return STATUS_SUCCESS;
}
static VOID UsbTestUcmDirection(PUCM_DRIVER_GLOBALS Globals,UCMCONNECTOR Connector,BOOLEAN Success,UCM_DATA_ROLE Role) {
  UNREFERENCED_PARAMETER(Globals);
  CHECK(Connector==TEST_UCM_CONNECTOR && UsbTestIrql==PASSIVE_LEVEL &&
        UsbTestUcm.Partner!=UcmTypeCPartnerInvalid && Role!=UcmDataRoleInvalid);
  UsbTestUcm.DataRole=Role;
  if(!Success) UsbTestUcm.SwapFailures++;
  UsbTestUcm.Directions++;
}
static VOID UsbTestUcmPower(PUCM_DRIVER_GLOBALS Globals,UCMCONNECTOR Connector,BOOLEAN Success,UCM_POWER_ROLE Role) {
  UNREFERENCED_PARAMETER(Globals);
  CHECK(Connector==TEST_UCM_CONNECTOR && UsbTestIrql==PASSIVE_LEVEL &&
        UsbTestUcm.Partner!=UcmTypeCPartnerInvalid && Role!=UcmPowerRoleInvalid);
  UsbTestUcm.PowerRole=Role;
  if(!Success) UsbTestUcm.PowerSwapFailures++;
  UsbTestUcm.Powers++;
}

static ULONG UsbTestReportPolls;
static VOID UsbTestReportPoll(PVOID Context) {
  CHECK(Context == &UsbTestBat && !UsbTestChgLocked);
  ++UsbTestReportPolls;
}
static NTSTATUS UsbTestAddQueryInterface(PWDF_DRIVER_GLOBALS Globals,WDFDEVICE Device,PWDF_QUERY_INTERFACE_CONFIG Config) {
  MTK_TYPEC_ACCESSORY_INTERFACE *I;
  UNREFERENCED_PARAMETER(Globals);
  CHECK(Device==TEST_DEVICE&&Config&&Config->Size==sizeof(*Config)&&Config->Interface&&Config->InterfaceType);
  CHECK(!Config->ImportInterface&&!Config->SendQueryToParentStack&&!Config->EvtDeviceProcessQueryInterfaceRequest);
  if(!memcmp(Config->InterfaceType,&GUID_MTK_TYPEC_DEVICE_PORT_INTERFACE,sizeof(GUID))) {
    const MTK_TYPEC_DEVICE_PORT_INTERFACE *P=(const MTK_TYPEC_DEVICE_PORT_INTERFACE *)Config->Interface;
    CHECK(P->Header.Size==sizeof(*P)&&P->Header.Version==MTK_TYPEC_DEVICE_PORT_INTERFACE_VERSION&&
          P->Header.Context==&UsbTestController&&P->Header.InterfaceReference&&P->Header.InterfaceDereference);
    CHECK(P->Query&&P->Confirm);
    UsbTestDevicePortInterface=*P;UsbTestDevicePortQueries++;
    return UsbTestDevicePortQueryStatus;
  }
  if(!memcmp(Config->InterfaceType,&GUID_MTK_TYPEC_ROLE_PORT_INTERFACE,sizeof(GUID))) {
    const MTK_TYPEC_ROLE_PORT_INTERFACE *P=(const MTK_TYPEC_ROLE_PORT_INTERFACE *)Config->Interface;
    CHECK(UsbTestAddActive==2&&P->Header.Size==sizeof(*P)&&P->Header.Version==MTK_TYPEC_ROLE_PORT_VERSION&&
          P->Header.Context==&UsbTestController&&P->Header.InterfaceReference&&P->Header.InterfaceDereference);
    CHECK(P->Subscribe&&P->Unsubscribe&&P->GetState&&P->ConfirmFunction);
    UsbTestRolePort=*P;
    UsbTestRolePortQueries++;
    return STATUS_SUCCESS;
  }
  CHECK(!memcmp(Config->InterfaceType,&GUID_MTK_TYPEC_ACCESSORY_INTERFACE,sizeof(GUID)));
  I=(MTK_TYPEC_ACCESSORY_INTERFACE *)Config->Interface;
  CHECK(I->Header.Size==sizeof(*I)&&I->Header.Version==MTK_TYPEC_ACCESSORY_INTERFACE_VERSION);
  CHECK(I->Header.Context==&UsbTestController&&I->Header.InterfaceReference&&I->Header.InterfaceDereference);
  CHECK(I->Register&&I->Unregister&&I->QueryState);
  // The framework keeps a copy; the driver's structure is on its stack.
  UsbTestAccInterface=*I;UsbTestAccQueries++;
  return UsbTestAccQueryStatus;
}
static BOOLEAN UsbTestUcxIoctl(PUCX_DRIVER_GLOBALS Globals,WDFDEVICE Device,WDFREQUEST Request,size_t Out,size_t In,ULONG Code) {
  UNREFERENCED_PARAMETER(Globals);CHECK(Device==TEST_DEVICE&&UsbTestFindRequest(Request));
  CHECK(Out==64&&In==8&&Code==IOCTL_USB_GET_ROOT_HUB_NAME);UsbTestIoctlCalls++;return UsbTestIoctlHandled;
}
static VOID UsbTestDeviceEventCallbacks(PUCX_DRIVER_GLOBALS Globals,PUCXUSBDEVICE_INIT Init,PUCX_USBDEVICE_EVENT_CALLBACKS Events) {
  UNREFERENCED_PARAMETER(Globals);CHECK(Init==(PUCXUSBDEVICE_INIT)(ULONG_PTR)0x430&&Events);
  CHECK(Events->EvtUsbDeviceEndpointsConfigure==UsbConfigure&&Events->EvtUsbDeviceEnable==UsbEnable);
  CHECK(Events->EvtUsbDeviceDisable==UsbDisable&&Events->EvtUsbDeviceReset==UsbResetDevice);
  CHECK(Events->EvtUsbDeviceAddress==UsbAddressDevice&&Events->EvtUsbDeviceUpdate==UsbUpdateDevice);
  CHECK(Events->EvtUsbDeviceHubInfo==UsbHubInfo&&Events->EvtUsbDeviceDefaultEndpointAdd==UsbDefaultEndpointAdd);
  CHECK(Events->EvtUsbDeviceEndpointAdd==UsbEndpointAdd);UsbTestDeviceCallbacks++;
}
static NTSTATUS UsbTestCreateUsbDevice(PUCX_DRIVER_GLOBALS Globals,UCXCONTROLLER Controller,PUCXUSBDEVICE_INIT *Init,PWDF_OBJECT_ATTRIBUTES Attributes,UCXUSBDEVICE *Device) {
  UNREFERENCED_PARAMETER(Globals);CHECK(Controller==TEST_UCX&&Init&&*Init==(PUCXUSBDEVICE_INIT)(ULONG_PTR)0x430&&Attributes&&Device);
  UsbTestDeviceCreates++;if(!NT_SUCCESS(UsbTestDeviceCreateStatus))return UsbTestDeviceCreateStatus;
  memset(&UsbTestDevice,0,sizeof(UsbTestDevice));UsbTestAddContext(TEST_USBDEVICE,&UsbTestDevice);
  *Device=TEST_USBDEVICE;*Init=NULL;return STATUS_SUCCESS;
}
static NTSTATUS UsbTestGetHardwareIds(PWDF_DRIVER_GLOBALS Globals,PWDFDEVICE_INIT Init,
    DEVICE_REGISTRY_PROPERTY Property,POOL_TYPE Pool,PWDF_OBJECT_ATTRIBUTES Attributes,WDFMEMORY *Memory) {
  UNREFERENCED_PARAMETER(Globals);
  CHECK(Init==(PWDFDEVICE_INIT)(ULONG_PTR)0x400 && Property==DevicePropertyHardwareID &&
        Pool==NonPagedPoolNx && !Attributes);
  *Memory=TEST_HARDWARE_IDS;
  return STATUS_SUCCESS;
}
static PVOID UsbTestMemoryGetBuffer(PWDF_DRIVER_GLOBALS Globals,WDFMEMORY Memory,size_t *Bytes) {
  UNREFERENCED_PARAMETER(Globals);
  CHECK(Memory==TEST_HARDWARE_IDS);
  *Bytes=UsbTestHardwareIdBytes;
  return (PVOID)UsbTestHardwareIds;
}
static VOID NTAPI UsbTestHostRef(PVOID Context) {
  CHECK(Context==&UsbTestHost);
  ++UsbTestHost.Refs;
}
static VOID NTAPI UsbTestHostDeref(PVOID Context) {
  CHECK(Context==&UsbTestHost && UsbTestHost.Refs==1 && !UsbTestHost.Token);
  --UsbTestHost.Refs;
}
static NTSTATUS NTAPI UsbTestHostAcquire(PVOID Context,MTK_USB_ROLE_HOST_KICK *Kick,PVOID KickContext,
    MTK_USB_ROLE_HOST_LEASE *Lease) {
  CHECK(Context==&UsbTestHost && Kick && KickContext==&UsbTestController && Lease &&
        UsbTestIrql==PASSIVE_LEVEL && UsbTestHost.Refs==1 && !UsbTestHost.Token);
  ++UsbTestHost.Acquires;
  if(UsbTestHost.AcquireStatus!=STATUS_SUCCESS) return UsbTestHost.AcquireStatus;
  UsbTestHost.Token=UsbTestHost.Acquires;
  UsbTestHost.Kick=Kick;
  UsbTestHost.Context=KickContext;
  *Lease=(MTK_USB_ROLE_HOST_LEASE){UsbTestHost.Token,UsbTestHost.PowerPath,UsbTestHost.Sample};
  return STATUS_SUCCESS;
}
static NTSTATUS NTAPI UsbTestHostRead(PVOID Context,ULONGLONG Token,MTK_USB_ROLE_HOST_LEASE *Lease) {
  CHECK(Context==&UsbTestHost && Token && Token==UsbTestHost.Token && Lease &&
        UsbTestIrql<=DISPATCH_LEVEL && !UsbTestEndpointLockHeld);
  ++UsbTestHost.Reads;
  if(UsbTestHost.ReadStatus!=STATUS_SUCCESS) return UsbTestHost.ReadStatus;
  *Lease=(MTK_USB_ROLE_HOST_LEASE){Token,UsbTestHost.PowerPath,UsbTestHost.Sample};
  return STATUS_SUCCESS;
}
static VOID NTAPI UsbTestHostRelease(PVOID Context,ULONGLONG Token,BOOLEAN Clean) {
  CHECK(Context==&UsbTestHost && Token && Token==UsbTestHost.Token && UsbTestHost.Refs==1);
  CHECK(UsbTestIrql==PASSIVE_LEVEL && !UsbTestEndpointLockHeld && !UsbTestInterrupt.Connected &&
        !UsbTestInterrupt.Pending && UsbTestWorkFlushes && UsbTestTimerStops && UsbTestDpcFlushes);
  CHECK(!UsbTestDpcQueued && UsbTestController.CompletionDrained.Header.SignalState &&
        !UsbTestController.Online && !UsbTestController.InterruptReady);
  CHECK(!UsbTestRegisters[USB_REG_INTRUSBE] &&
        !(UsbTestRegisters[USB_REG_L1INTM]&USB_L1_IRQ_GROUPS));
  ++UsbTestHost.Releases;
  UsbTestHost.Clean=Clean;
  UsbTestHost.Token=0;
  UsbTestHost.Kick=NULL;
}
static NTSTATUS UsbTestQueryHostPeer(PWDF_DRIVER_GLOBALS Globals,WDFDEVICE Device,const GUID *Guid,
    PINTERFACE Interface,USHORT Size,USHORT Version,PVOID Data) {
  MTK_USB_ROLE_HOST_PEER *Peer=(MTK_USB_ROLE_HOST_PEER *)Interface;
  UNREFERENCED_PARAMETER(Globals);
  CHECK(Device==TEST_DEVICE && !Data && UsbTestController.UrsHost &&
        Size==sizeof(*Peer) && Version==MTK_USB_ROLE_HOST_PEER_VERSION &&
        !memcmp(Guid,&GUID_MTK_USB_ROLE_HOST_PEER,sizeof(GUID)));
  ++UsbTestHost.Queries;
  if(UsbTestHost.QueryStatus!=STATUS_SUCCESS) return UsbTestHost.QueryStatus;
  Peer->Header=(INTERFACE){sizeof(*Peer),
      UsbTestHost.BadVersion?Version+1:Version,&UsbTestHost,UsbTestHostRef,UsbTestHostDeref};
  Peer->Acquire=UsbTestHostAcquire;Peer->Read=UsbTestHostRead;Peer->Release=UsbTestHostRelease;
  Peer->Header.InterfaceReference(Peer->Header.Context);
  return STATUS_SUCCESS;
}

static VOID UsbTestInstallMocks(VOID) {
  memset(UsbTestWdfTable,0,sizeof(UsbTestWdfTable));
  UcmFunctions[UcmInitializeDeviceTableIndex]=(UCMFUNC)UsbTestUcmInitialize;
  UcmFunctions[UcmConnectorCreateTableIndex]=(UCMFUNC)UsbTestUcmCreate;
  UcmFunctions[UcmConnectorTypeCAttachTableIndex]=(UCMFUNC)UsbTestUcmAttach;
  UcmFunctions[UcmConnectorTypeCDetachTableIndex]=(UCMFUNC)UsbTestUcmDetach;
  UcmFunctions[UcmConnectorTypeCCurrentAdChangedTableIndex]=(UCMFUNC)UsbTestUcmCurrent;
  UcmFunctions[UcmConnectorPdSourceCapsTableIndex]=(UCMFUNC)UsbTestUcmCaps;
  UcmFunctions[UcmConnectorPdPartnerSourceCapsTableIndex]=(UCMFUNC)UsbTestUcmCaps;
  UcmFunctions[UcmConnectorPdConnectionStateChangedTableIndex]=(UCMFUNC)UsbTestUcmContract;
  UcmFunctions[UcmConnectorDataDirectionChangedTableIndex]=(UCMFUNC)UsbTestUcmDirection;
  UcmFunctions[UcmConnectorPowerDirectionChangedTableIndex]=(UCMFUNC)UsbTestUcmPower;
  UsbTestWdfTable[WdfFdoInitAllocAndQueryPropertyTableIndex]=(WDFFUNC)UsbTestGetHardwareIds;
  UsbTestWdfTable[WdfDeviceGetSystemPowerActionTableIndex]=(WDFFUNC)UsbTestGetSystemPowerAction;
  UsbTestWdfTable[WdfMemoryGetBufferTableIndex]=(WDFFUNC)UsbTestMemoryGetBuffer;
  UsbTestWdfTable[WdfFdoQueryForInterfaceTableIndex]=(WDFFUNC)UsbTestQueryHostPeer;
  UsbTestWdfTable[WdfDeviceInitSetPnpPowerEventCallbacksTableIndex]=(WDFFUNC)UsbTestSetPowerCallbacks;
  UsbTestWdfTable[WdfDeviceCreateTableIndex]=(WDFFUNC)UsbTestCreateDevice;
  UsbTestWdfTable[WdfDeviceAssignS0IdleSettingsTableIndex]=(WDFFUNC)UsbTestAssignIdle;
  UsbTestWdfTable[WdfDeviceCreateDeviceInterfaceTableIndex]=(WDFFUNC)UsbTestCreateInterface;
  UsbTestWdfTable[WdfDeviceAddQueryInterfaceTableIndex]=(WDFFUNC)UsbTestAddQueryInterface;
  UsbTestWdfTable[WdfSpinLockCreateTableIndex]=(WDFFUNC)UsbTestCreateSpinLock;
  UsbTestWdfTable[WdfWorkItemCreateTableIndex]=(WDFFUNC)UsbTestCreateWorkItem;
  UsbTestWdfTable[WdfTimerCreateTableIndex]=(WDFFUNC)UsbTestCreateTimer;
  UsbTestWdfTable[WdfInterruptCreateTableIndex]=(WDFFUNC)UsbTestInterruptCreate;
  UsbTestWdfTable[WdfInterruptGetDeviceTableIndex]=(WDFFUNC)UsbTestInterruptGetDevice;
  UsbTestWdfTable[WdfInterruptSynchronizeTableIndex]=(WDFFUNC)UsbTestInterruptSynchronize;
  UsbTestWdfTable[WdfInterruptQueueDpcForIsrTableIndex]=(WDFFUNC)UsbTestInterruptQueueDpc;
  UsbTestWdfTable[WdfObjectGetTypedContextWorkerTableIndex]=(WDFFUNC)UsbTestWdfContext;
  UsbTestWdfTable[WdfObjectAllocateContextTableIndex]=(WDFFUNC)UsbTestObjectAllocateContext;
  UsbTestWdfTable[WdfRequestGetParametersTableIndex]=(WDFFUNC)UsbTestRequestGetParameters;
  UsbTestWdfTable[WdfRequestCompleteTableIndex]=(WDFFUNC)UsbTestRequestComplete;
  UsbTestWdfTable[WdfRequestRetrieveOutputBufferTableIndex]=(WDFFUNC)UsbTestOutputBuffer;
  UsbTestWdfTable[WdfRequestCompleteWithInformationTableIndex]=(WDFFUNC)UsbTestRequestCompleteWithInformation;
  UsbTestWdfTable[WdfRequestForwardToIoQueueTableIndex]=(WDFFUNC)UsbTestRequestForward;
  UsbTestWdfTable[WdfIoQueueRetrieveNextRequestTableIndex]=(WDFFUNC)UsbTestQueueRetrieve;
  UsbTestWdfTable[WdfRequestMarkCancelableExTableIndex]=(WDFFUNC)UsbTestRequestMarkCancelable;
  UsbTestWdfTable[WdfRequestUnmarkCancelableTableIndex]=(WDFFUNC)UsbTestRequestUnmarkCancelable;
  UsbTestWdfTable[WdfRequestRequeueTableIndex]=(WDFFUNC)UsbTestRequestRequeue;
  UsbTestWdfTable[WdfObjectReferenceActualTableIndex]=(WDFFUNC)UsbTestObjectReference;
  UsbTestWdfTable[WdfObjectDereferenceActualTableIndex]=(WDFFUNC)UsbTestObjectDereference;
  UsbTestWdfTable[WdfSpinLockAcquireTableIndex]=(WDFFUNC)UsbTestSpinAcquire;
  UsbTestWdfTable[WdfSpinLockReleaseTableIndex]=(WDFFUNC)UsbTestSpinRelease;
  UsbTestWdfTable[WdfWorkItemEnqueueTableIndex]=(WDFFUNC)UsbTestWorkEnqueue;
  UsbTestWdfTable[WdfWorkItemFlushTableIndex]=(WDFFUNC)UsbTestWorkFlush;
  UsbTestWdfTable[WdfTimerStartTableIndex]=(WDFFUNC)UsbTestTimerStart;
  UsbTestWdfTable[WdfTimerStopTableIndex]=(WDFFUNC)UsbTestTimerStop;
  UsbTestWdfTable[WdfIoQueueStartTableIndex]=(WDFFUNC)UsbTestQueueStart;
  UsbTestWdfTable[WdfIoQueuePurgeSynchronouslyTableIndex]=(WDFFUNC)UsbTestQueuePurgeSync;
  UsbTestWdfTable[WdfIoQueueStopAndPurgeTableIndex]=(WDFFUNC)UsbTestQueueStopAndPurge;
  UsbTestWdfTable[WdfIoQueueCreateTableIndex]=(WDFFUNC)UsbTestQueueCreate;
  UsbTestWdfTable[WdfIoQueueGetDeviceTableIndex]=(WDFFUNC)UsbTestQueueGetDevice;
  UsbTestWdfTable[WdfCmResourceListGetCountTableIndex]=(WDFFUNC)UsbTestResourceCount;
  UsbTestWdfTable[WdfCmResourceListGetDescriptorTableIndex]=(WDFFUNC)UsbTestResourceDescriptor;
  UsbTestWdfTable[WdfDeviceGetIoTargetTableIndex]=(WDFFUNC)UsbTestDeviceGetIoTarget;
  UsbTestWdfTable[WdfIoTargetCreateTableIndex]=(WDFFUNC)UsbTestTcpcCreate;
  UsbTestWdfTable[WdfIoTargetOpenTableIndex]=(WDFFUNC)UsbTestTcpcOpen;
  UsbTestWdfTable[WdfIoTargetCloseTableIndex]=(WDFFUNC)UsbTestTcpcClose;
  UsbTestWdfTable[WdfIoTargetCloseForQueryRemoveTableIndex]=(WDFFUNC)UsbTestTcpcClose;
  UsbTestWdfTable[WdfIoTargetQueryForInterfaceTableIndex]=(WDFFUNC)UsbTestQueryCharger;
  UsbTestWdfTable[WdfObjectDeleteTableIndex]=(WDFFUNC)UsbTestObjectDelete;
  UsbTestWdfTable[WdfIoTargetSendIoctlSynchronouslyTableIndex]=(WDFFUNC)UsbTestSendIoctl;
  memset(UcxFunctions,0,sizeof(UcxFunctions));
  UcxFunctions[UcxInitializeDeviceInitTableIndex]=(PFN_UCXFUNC)UsbTestUcxInit;
  UcxFunctions[UcxIoDeviceControlTableIndex]=(PFN_UCXFUNC)UsbTestUcxIoctl;
  UcxFunctions[UcxControllerCreateTableIndex]=(PFN_UCXFUNC)UsbTestCreateController;
  UcxFunctions[UcxRootHubCreateTableIndex]=(PFN_UCXFUNC)UsbTestCreateRoot;
  UcxFunctions[UcxUsbDeviceInitSetEventCallbacksTableIndex]=(PFN_UCXFUNC)UsbTestDeviceEventCallbacks;
  UcxFunctions[UcxUsbDeviceCreateTableIndex]=(PFN_UCXFUNC)UsbTestCreateUsbDevice;
  UcxFunctions[UcxControllerSetFailedTableIndex]=(PFN_UCXFUNC)UsbTestUcxFailed;
  UcxFunctions[UcxControllerResetCompleteTableIndex]=(PFN_UCXFUNC)UsbTestUcxResetComplete;
  UcxFunctions[UcxRootHubPortChangedTableIndex]=(PFN_UCXFUNC)UsbTestUcxPortChanged;
  UcxFunctions[UcxEndpointPurgeCompleteTableIndex]=(PFN_UCXFUNC)UsbTestUcxPurgeComplete;
  UcxFunctions[UcxEndpointAbortCompleteTableIndex]=(PFN_UCXFUNC)UsbTestUcxAbortComplete;
  UcxFunctions[UcxEndpointCreateTableIndex]=(PFN_UCXFUNC)UsbTestUcxEndpointCreate;
  UcxFunctions[UcxEndpointInitSetEventCallbacksTableIndex]=(PFN_UCXFUNC)UsbTestUcxEndpointCallbacks;
  UcxFunctions[UcxDefaultEndpointInitSetEventCallbacksTableIndex]=(PFN_UCXFUNC)UsbTestUcxDefaultEndpointCallbacks;
  UcxFunctions[UcxEndpointSetWdfIoQueueTableIndex]=(PFN_UCXFUNC)UsbTestUcxEndpointSetQueue;
}
static VOID UsbTestUcxPortChanged(PUCX_DRIVER_GLOBALS Globals,UCXROOTHUB RootHub) {
  UNREFERENCED_PARAMETER(Globals);CHECK(RootHub==TEST_ROOTHUB);UsbTestUcxRootChanged++;
}
static VOID UsbTestUcxPurgeComplete(PUCX_DRIVER_GLOBALS Globals,UCXENDPOINT Endpoint) {
  UNREFERENCED_PARAMETER(Globals);CHECK(Endpoint==TEST_ENDPOINT);UsbTestUcxPurgeDoneCount++;
}
static VOID UsbTestUcxAbortComplete(PUCX_DRIVER_GLOBALS Globals,UCXENDPOINT Endpoint) {
  UNREFERENCED_PARAMETER(Globals);CHECK(Endpoint==TEST_ENDPOINT);UsbTestUcxAbortDoneCount++;
}
static NTSTATUS UsbTestUcxEndpointCreate(PUCX_DRIVER_GLOBALS Globals,UCXUSBDEVICE Device,
    PUCXENDPOINT_INIT *Init,PWDF_OBJECT_ATTRIBUTES Attributes,UCXENDPOINT *Endpoint) {
  UNREFERENCED_PARAMETER(Globals);UsbTestUcxEndpointCreateCalls++;
  CHECK(Device==TEST_USBDEVICE&&Init&&*Init&&Attributes&&Endpoint&&Attributes->EvtCleanupCallback==UsbEndpointCleanup);
  memset(&UsbTestEndpoint,0,sizeof(UsbTestEndpoint));UsbTestAddContext((WDFOBJECT)TEST_ENDPOINT,&UsbTestEndpoint);
  *Endpoint=TEST_ENDPOINT;return STATUS_SUCCESS;
}
static VOID UsbTestUcxEndpointCallbacks(PUCX_DRIVER_GLOBALS Globals,PUCXENDPOINT_INIT Init,PUCX_ENDPOINT_EVENT_CALLBACKS Callbacks) {
  UNREFERENCED_PARAMETER(Globals);
  CHECK(Init&&Callbacks&&Callbacks->EvtEndpointPurge==UsbEndpointPurge);
  CHECK(Callbacks->EvtEndpointStart==UsbEndpointStart&&Callbacks->EvtEndpointAbort==UsbEndpointAbort);
  CHECK(Callbacks->EvtEndpointReset==UsbEndpointReset&&Callbacks->EvtEndpointOkToCancelTransfers==UsbOkToCancel);
  UsbTestEndpointEvents=*Callbacks;UsbTestEndpointEventsSeen=TRUE;UsbTestEndpointCallbacks++;
}
static VOID UsbTestUcxDefaultEndpointCallbacks(PUCX_DRIVER_GLOBALS Globals,PUCXENDPOINT_INIT Init,PUCX_DEFAULT_ENDPOINT_EVENT_CALLBACKS Callbacks) {
  UNREFERENCED_PARAMETER(Globals);
  CHECK(Init&&Callbacks&&Callbacks->EvtEndpointPurge==UsbEndpointPurge);
  CHECK(Callbacks->EvtEndpointStart==UsbEndpointStart&&Callbacks->EvtEndpointAbort==UsbEndpointAbort);
  CHECK(Callbacks->EvtEndpointOkToCancelTransfers==UsbOkToCancel&&Callbacks->EvtDefaultEndpointUpdate==UsbDefaultUpdate);
  UsbTestDefaultEndpointEvents=*Callbacks;UsbTestDefaultEndpointEventsSeen=TRUE;
}
static VOID UsbTestUcxEndpointSetQueue(PUCX_DRIVER_GLOBALS Globals,UCXENDPOINT Endpoint,WDFQUEUE Queue) {
  UNREFERENCED_PARAMETER(Globals);CHECK(Endpoint==TEST_ENDPOINT&&Queue==UsbTestEndpoint.Incoming);
  UsbTestUcxQueueBindCalls++;
}

/* Root hub callbacks verify the Windows port-1 to MUSB port-0 translation. */
static VOID UsbTestRootHubAndPortZero(VOID) {
  ROOTHUB_INFO Info={0};ROOTHUB_20PORTS_INFO Info20={0};ROOTHUB_20PORT_INFO Port={0};
  PROOTHUB_20PORT_INFO Ports[1]={&Port};ROOTHUB_30PORTS_INFO Info30={0};
  TEST_REQUEST_SLOT *Slot;WDFREQUEST Request;URB Urb;UCHAR Setup[8]={0xa3,0,0,0,1,0,4,0};UCHAR Data[4]={0};
  UsbTestInitController();
  Info.Size=sizeof(Info);Request=UsbTestNewRequest(0,&Info);UsbRootInfo(TEST_ROOTHUB,Request);
  Slot=UsbTestFindRequest(Request);CHECK(Slot&&Slot->CompletionCount==1&&Slot->CompletionStatus==STATUS_SUCCESS);
  CHECK(Info.NumberOf20Ports==1&&Info.NumberOf30Ports==0&&Info.ControllerType==ControllerTypeSoftXhci);
  Info20.Size=sizeof(Info20);Info20.NumberOfPorts=1;Info20.PortInfoSize=sizeof(Port);Info20.PortInfoArray=Ports;
  Request=UsbTestNewRequest(1,&Info20);UsbRoot20Info(TEST_ROOTHUB,Request);
  Slot=UsbTestFindRequest(Request);CHECK(Slot&&Slot->CompletionCount==1&&Slot->CompletionStatus==STATUS_SUCCESS);
  CHECK(Port.PortNumber==1&&Port.Removable==TriStateTrue&&Port.HubDepth==0);
  Info30.Size=sizeof(Info30);Info30.NumberOfPorts=0;Request=UsbTestNewRequest(2,&Info30);
  UsbRoot30Info(TEST_ROOTHUB,Request);Slot=UsbTestFindRequest(Request);
  CHECK(Slot&&Slot->CompletionCount==1&&Slot->CompletionStatus==STATUS_SUCCESS);
  memset(&Info,0,sizeof(Info));Request=UsbTestNewRequest(3,&Info);UsbRootInfo(TEST_ROOTHUB,Request);
  Slot=UsbTestFindRequest(Request);CHECK(Slot&&Slot->CompletionStatus==STATUS_INVALID_PARAMETER);
  UsbTestExpectedPortStatus=0x0101;UsbTestExpectedPortChange=0x0005;
  memset(&Urb,0,sizeof(Urb));Urb.UrbHeader.Function=URB_FUNCTION_CONTROL_TRANSFER_EX;
  Urb.UrbHeader.Length=sizeof(struct _URB_CONTROL_TRANSFER_EX);
  Urb.UrbControlTransferEx.TransferBuffer=Data;Urb.UrbControlTransferEx.TransferBufferLength=sizeof(Data);
  memcpy(Urb.UrbControlTransferEx.SetupPacket,Setup,8);Urb.UrbControlTransferEx.Timeout=100;
  Request=UsbTestNewRequest(4,&Urb);UsbRootControl(TEST_ROOTHUB,Request);UsbWork(TEST_WORKER);
  Slot=UsbTestFindRequest(Request);CHECK(Slot&&Slot->Context.Urb==&Urb&&Slot->CompletionCount==0);
  CHECK(UsbTestPortCalls==2&&Data[0]==1&&Data[1]==1&&Data[2]==5&&Data[3]==0);
  CHECK(UsbTestUcxRootChanged==1&&UsbTestDpcQueued==1);
  UsbTestRunDpc();CHECK(Slot->CompletionCount==1&&Slot->CompletionStatus==STATUS_SUCCESS);
  CHECK(Urb.UrbHeader.Status==USBD_STATUS_SUCCESS&&Urb.UrbControlTransferEx.TransferBufferLength==4);
  {
    URB ResetPort;UCHAR ResetSetup[8]={0x23,3,MUSB_PORT_FEATURE_RESET,0,1,0,0,0};
    memset(&ResetPort,0,sizeof(ResetPort));ResetPort.UrbHeader.Function=URB_FUNCTION_CONTROL_TRANSFER_EX;
    ResetPort.UrbHeader.Length=sizeof(struct _URB_CONTROL_TRANSFER_EX);
    memcpy(ResetPort.UrbControlTransferEx.SetupPacket,ResetSetup,8);ResetPort.UrbControlTransferEx.TransferBufferLength=0;
    ResetPort.UrbControlTransferEx.Timeout=100;
    UsbTestController.Core.Io.DelayUs=UsbDelay;
    UsbDelay(NULL,50);
    CHECK(UsbTestStallCalls==1&&!UsbTestDelayCalls);
    Request=UsbTestNewRequest(7,&ResetPort);UsbRootControl(TEST_ROOTHUB,Request);UsbWork(TEST_WORKER);
    Slot=UsbTestFindRequest(Request);CHECK(UsbTestPortFeatureCalls==1&&Slot->Context.Completed==1);
    CHECK(UsbTestStallCalls==1&&UsbTestDelayCalls==1&&UsbTestDelayInterval==-500000LL);
    CHECK(Slot->Context.Status==STATUS_SUCCESS);UsbTestRunDpc();
    CHECK(Slot->CompletionCount==1&&Slot->CompletionStatus==STATUS_SUCCESS);
  }
  {
    URB InterruptUrb;UCHAR Bitmap=0;memset(&InterruptUrb,0,sizeof(InterruptUrb));
    InterruptUrb.UrbHeader.Function=URB_FUNCTION_BULK_OR_INTERRUPT_TRANSFER;
    InterruptUrb.UrbHeader.Length=sizeof(struct _URB_BULK_OR_INTERRUPT_TRANSFER);
    InterruptUrb.UrbBulkOrInterruptTransfer.TransferBuffer=&Bitmap;
    InterruptUrb.UrbBulkOrInterruptTransfer.TransferBufferLength=1;
    InterruptUrb.UrbBulkOrInterruptTransfer.TransferFlags=USBD_SHORT_TRANSFER_OK;
    UsbTestExpectedPortChange=1;Request=UsbTestNewRequest(5,&InterruptUrb);
    UsbRootInterrupt(TEST_ROOTHUB,Request);UsbWork(TEST_WORKER);
    Slot=UsbTestFindRequest(Request);CHECK(Slot&&Slot->Context.Job==JobRootInterrupt);
    /* Removing an already reported change bit does not create a port event. */
    CHECK(Bitmap==2&&UsbTestUcxRootChanged==1);
    UsbTestRunDpc();CHECK(Slot->CompletionCount==1&&Slot->CompletionStatus==STATUS_SUCCESS);
  }
  {
    URB PendingInterrupt;UCHAR Bitmap=0;memset(&PendingInterrupt,0,sizeof(PendingInterrupt));
    PendingInterrupt.UrbHeader.Function=URB_FUNCTION_BULK_OR_INTERRUPT_TRANSFER;
    PendingInterrupt.UrbHeader.Length=sizeof(struct _URB_BULK_OR_INTERRUPT_TRANSFER);
    PendingInterrupt.UrbBulkOrInterruptTransfer.TransferBuffer=&Bitmap;
    PendingInterrupt.UrbBulkOrInterruptTransfer.TransferBufferLength=1;
    Request=UsbTestNewRequest(6,&PendingInterrupt);UsbRootInterrupt(TEST_ROOTHUB,Request);
    Slot=UsbTestFindRequest(Request);
    CHECK(UsbTestFindQueue(TEST_ROOT_INTERRUPT)->Count==1&&Slot->Context.Job==JobRootInterrupt);
    CHECK(UsbTestRemoveQueuedRequest(TEST_ROOT_INTERRUPT,Request));
    UsbQueuedCancel(TEST_ROOT_INTERRUPT,Request);
    CHECK(Slot->Context.Completed==1&&UsbTestDpcQueued==1);
    UsbTestRunDpc();
    CHECK(Slot->CompletionCount==1&&Slot->CompletionStatus==STATUS_CANCELLED);
  }
}

static VOID UsbTestRootRepeatedChange(VOID) {
  URB Urb={0}; WDFREQUEST Request; TEST_REQUEST_SLOT *Slot;
  const UCHAR Clear[8]={0x23,1,MUSB_PORT_FEATURE_CHANGE_CONNECTION,0,1,0,0,0};
  UsbTestInitController();
  UsbTestExpectedPortChange=MUSB_PORT_CHANGE_CONNECTION|MUSB_PORT_CHANGE_ENABLE;
  UsbWork(TEST_WORKER);
  CHECK(UsbTestUcxRootChanged==1);

  /* Another bit disappearing does not make the pending connection bit new. */
  UsbTestExpectedPortChange=MUSB_PORT_CHANGE_CONNECTION;
  UsbWork(TEST_WORKER);
  CHECK(UsbTestUcxRootChanged==1);

  Urb.UrbHeader.Function=URB_FUNCTION_CONTROL_TRANSFER_EX;
  Urb.UrbHeader.Length=sizeof(struct _URB_CONTROL_TRANSFER_EX);
  memcpy(Urb.UrbControlTransferEx.SetupPacket,Clear,sizeof(Clear));
  Request=UsbTestNewRequest(0,&Urb);
  UsbRootControl(TEST_ROOTHUB,Request);
  /* The core clears the old event and a new one latches before the same
   * worker reads the bitmap. Both reads of the bitmap are identical. */
  UsbWork(TEST_WORKER);
  UsbTestRunDpc();
  Slot=UsbTestFindRequest(Request);
  CHECK(UsbTestPortFeatureCalls==1&&Slot->CompletionCount==1&&Slot->CompletionStatus==STATUS_SUCCESS);
  CHECK(UsbTestUcxRootChanged==2);
  UsbWork(TEST_WORKER);
  CHECK(UsbTestUcxRootChanged==2);
}

/* Endpoint descriptor and TT routing execute through production callbacks.
 * The two MDL segments must both map before the MUSB transfer mock is entered. */
static VOID UsbTestActualMusbHostCoreBulkOut(VOID) {
  URB Urb={0};UCHAR Data[4]={0x11,0x22,0x33,0x44};
  WDFREQUEST Request;USB_REQUEST *Transfer=NULL;TEST_REQUEST_SLOT *Slot;
  MUSB_HOST_IO Io={0};MUSB_HOST_CONFIG Config={0};USB_CONTROLLER *D=&UsbTestController;
  UsbTestInitController();UsbTestInitEndpoint(USB_ENDPOINT_TYPE_BULK,0x01,64,0);
  D->Registers=UsbTestRegisters;D->Phy=(PUCHAR)UsbTestPhy;
  D->PhyBytes=MTK_MUSB_PLATFORM_PHY_BYTES;D->Prepared=TRUE;D->Online=TRUE;
  UsbTestRegisters[USB_DEVCTL_REGISTER]=0x5d;UsbTestRegisters[USB_REG_POWER]=0x21;
  Io.Context=D;Io.ControllerLength=USB_BYTES;Io.Read8=UsbRead8;Io.Read16=UsbRead16;
  Io.Read32=UsbRead32;Io.Write8=UsbWrite8;Io.Write16=UsbWrite16;Io.Write32=UsbWrite32;
  Io.NowUs=UsbNow;Io.DelayUs=UsbDelay;Io.TryLock=UsbLock;Io.Unlock=UsbUnlock;Io.Cancelled=UsbCancelled;
  Config.Revision=MUSB_HOST_CORE_REVISION;Config.Flags=MUSB_READY_REQUIRED;
  Config.ControllerLength=USB_BYTES;Config.PhyLength=MTK_MUSB_PLATFORM_PHY_BYTES;
  Config.InterruptVector=USB_GSIV;Config.EndpointCount=MUSB_HOST_MAX_ENDPOINTS;
  Config.PortCount=MUSB_HOST_PORT_COUNT;Config.FifoProfile=MUSB_HOST_FIFO_PROFILE;
  Config.InterruptMask=(UCHAR)(MUSB_HOST_CONNECT_DISCONNECT_MASK|MUSB_HOST_RESUME_MASK);
  CHECK(MusbHostInitialize(&D->Core,&Io,&Config)==MusbOk);
  D->Core.PortStatus=MUSB_PORT_POWER|MUSB_PORT_CONNECTION|MUSB_PORT_ENABLE;
  D->Core.State=MUSB_HOST_STATE_OPERATIONAL;
  UsbTestDevice.Address=7;UsbTestDevice.Enabled=TRUE;UsbTestUseRealCoreData=TRUE;
  Urb.UrbHeader.Function=URB_FUNCTION_BULK_OR_INTERRUPT_TRANSFER;
  Urb.UrbHeader.Length=sizeof(struct _URB_BULK_OR_INTERRUPT_TRANSFER);
  Urb.UrbBulkOrInterruptTransfer.TransferBuffer=Data;
  Urb.UrbBulkOrInterruptTransfer.TransferBufferLength=sizeof(Data);
  Request=UsbTestNewRequest(0,&Urb);Slot=UsbTestFindRequest(Request);
  CHECK(UsbNewRequest(D,&UsbTestEndpoint,Request,JobTransfer,&Urb,&Transfer)==STATUS_SUCCESS);
  CHECK(UsbTestUseRealCoreData);
  UsbRunTransfer(D,&UsbTestEndpoint,Transfer);
  CHECK(UsbTestDataCalls==1);
  CHECK(UsbTestUseRealCoreData);
  CHECK(UsbTestRealDataCalls==1);
  CHECK(UsbTestRealCoreStatus==MusbOk);
  CHECK(UsbTestMmioWrites>0);
  CHECK(UsbTestRealCoreStatus==MusbOk);
  CHECK(UsbTestRealCoreBytes==sizeof(Data));
  CHECK(D->CoreLock==0&&D->Core.State==MUSB_HOST_STATE_OPERATIONAL&&UsbTestEndpoint.Toggle==1U);
  CHECK(*(PULONG)(UsbTestRegisters+0x24)==0x44332211U);
  UsbTestRunDpc();
  CHECK(Slot->CompletionCount==1&&Slot->CompletionStatus==STATUS_SUCCESS&&
      Slot->CompletionInformation==0);
  CHECK(Urb.UrbHeader.Status==USBD_STATUS_SUCCESS&&
      Urb.UrbBulkOrInterruptTransfer.TransferBufferLength==sizeof(Data));
}

MUSB_STATUS UsbTestMusbHostIsoOpen(MUSB_HOST *Host,const MUSB_HOST_ISO_PIPE *Pipe) {
  CHECK(Host==&UsbTestController.Core && !UsbTestIso.Pipe && Pipe->HardwareEndpoint>=2 &&
        Pipe->DeviceAddress==7 && Pipe->Interval==UsbTestEndpoint.Interval &&
        Pipe->MaximumPacket==UsbTestEndpoint.MaximumPacket &&
        Pipe->Transactions==UsbTestEndpoint.IsoTransactions);
  CHECK((Pipe->FifoBytes!=0)==(UsbTestEndpoint.IsoIntervalBytes>MUSB_HOST_DATA_FIFO_BYTES));
  UsbTestIso.Pipe=Pipe;
  return MusbOk;
}

MUSB_STATUS UsbTestMusbHostIsoArm(MUSB_HOST *Host,const MUSB_HOST_ISO_PIPE *Pipe,
                                const void *Tx,uint16_t Length) {
  CHECK(Host==&UsbTestController.Core && Pipe==UsbTestIso.Pipe && !UsbTestIso.Armed);
  CHECK(Length<=sizeof(UsbTestIso.Out) && (!Length || Tx));
  if(Length && Tx && Length<=sizeof(UsbTestIso.Out)) memcpy(UsbTestIso.Out,Tx,Length);
  UsbTestIso.Length=Length;UsbTestIso.Arms++;UsbTestIso.Armed=TRUE;
  return MusbOk;
}

MUSB_STATUS UsbTestMusbHostIsoArmTimed(MUSB_HOST *Host,const MUSB_HOST_ISO_PIPE *Pipe,
    const void *Tx,uint16_t Length,uint16_t RawFrame,uint64_t DeadlineUs) {
  CHECK(UsbTestIrql==DISPATCH_LEVEL && UsbTestEndpointLockHeld && UsbTestClock<DeadlineUs);
  CHECK(RawFrame==(*(PUSHORT)(UsbTestRegisters+0x0c)&0x7ff));
  return UsbTestMusbHostIsoArm(Host,Pipe,Tx,Length);
}

MUSB_STATUS UsbTestMusbHostIsoResult(MUSB_HOST *Host,const MUSB_HOST_ISO_PIPE *Pipe,
                                  void *Rx,uint16_t Capacity,uint16_t *Actual) {
  CHECK(Host==&UsbTestController.Core && Pipe==UsbTestIso.Pipe && UsbTestIso.Armed && Actual);
  if(!UsbTestIso.Ready) return MusbBusy;
  UsbTestIso.Ready=UsbTestIso.Armed=FALSE;
  *Actual=Rx?UsbTestIso.Reply:UsbTestIso.Length;
  CHECK(!Rx || *Actual<=Capacity);
  if(Rx && *Actual<=Capacity) memset(Rx,0x74,*Actual);
  return MusbOk;
}

MUSB_STATUS UsbTestMusbHostIsoStop(MUSB_HOST *Host,const MUSB_HOST_ISO_PIPE *Pipe) {
  CHECK(Host==&UsbTestController.Core && (!UsbTestIso.Pipe || Pipe==UsbTestIso.Pipe));
  if(!UsbTestIso.Pipe) return MusbOk;
  ++UsbTestIso.Stops;
  if(UsbTestIso.StopFailures) {--UsbTestIso.StopFailures;return MusbBusy;}
  UsbTestIso.Pipe=NULL;UsbTestIso.Armed=UsbTestIso.Ready=FALSE;
  return MusbOk;
}

static void UsbTestIsoFrame(USHORT Frame,ULONG ElapsedUs) {
  *(PUSHORT)(UsbTestRegisters+0x0c)=Frame;
  UsbTestClock+=ElapsedUs;
  UsbWork(TEST_WORKER);
}

static void UsbTestIsoFifoLayout(BOOLEAN Verify) {
  USHORT Address=8; // EP0 occupies the initial 64 bytes.
  for(ULONG N=1;N<TEST_MODEL_EPS;++N) {
    TEST_MODEL_EP *E=&UsbTestModelEp[N];
    UCHAR RxSize=N==8?3U:6U;
    if(Verify) {
      CHECK(E->TxFifoSize==6 && E->RxFifoSize==RxSize &&
            E->TxFifoAddress==Address && E->RxFifoAddress==Address+64U);
    } else {
      E->TxFifoSize=6;E->RxFifoSize=RxSize;
      E->TxFifoAddress=Address;E->RxFifoAddress=(USHORT)(Address+64U);
    }
    Address+=(USHORT)(64U+(1U<<RxSize));
  }
}

static void UsbTestIsoEndpoint(UCHAR Address,USB_DEVICE_SPEED Speed,UCHAR Interval,
                               USHORT MaxPacketDescriptor) {
  USB_ENDPOINT_DESCRIPTOR Desc={0};
  PUCXENDPOINT_INIT Init=(PUCXENDPOINT_INIT)(ULONG_PTR)0x937;
  UsbTestInitController();
  UsbTestInitEndpoint(USB_ENDPOINT_TYPE_ISOCHRONOUS,Address,8,Interval);
  UsbTestDevice.Speed=Speed;
  UsbTestController.Registers=UsbTestRegisters;
  UsbTestRegisters[USB_DEVCTL_REGISTER]=USB_DEVCTL_HOST_READY_VALUE;
  UsbTestController.Core.Initialized=1;
  UsbTestController.Core.State=MUSB_HOST_STATE_OPERATIONAL;
  UsbTestExpectedPortStatus=MUSB_PORT_CONNECTION|MUSB_PORT_ENABLE|MUSB_PORT_POWER;
  UsbTestController.Core.PortStatus=UsbTestExpectedPortStatus;
  UsbTestDevice.Address=7;
  Desc.bLength=sizeof(Desc);Desc.bDescriptorType=USB_ENDPOINT_DESCRIPTOR_TYPE;
  Desc.bEndpointAddress=Address;Desc.bmAttributes=USB_ENDPOINT_TYPE_ISOCHRONOUS;
  Desc.wMaxPacketSize=MaxPacketDescriptor;Desc.bInterval=Interval;
  CHECK(UsbEndpointAdd(TEST_UCX,TEST_USBDEVICE,&Desc,sizeof(Desc),NULL,Init)==STATUS_SUCCESS);
  if(UsbTestEndpoint.IsoIntervalBytes<=MUSB_HOST_DATA_FIFO_BYTES) {
    UsbEndpointStart(TEST_UCX,TEST_ENDPOINT);
  } else {
    USB_CONTROLLER *D=&UsbTestController;
    D->Core.Io=(MUSB_HOST_IO){.Context=D,.ControllerLength=USB_BYTES,.Read8=UsbRead8,
        .Read16=UsbRead16,.Write8=UsbWrite8,.Write16=UsbWrite16,.TryLock=UsbLock,.Unlock=UsbUnlock};
    D->Core.Config.EndpointCount=MUSB_HOST_MAX_ENDPOINTS;
    UsbTestModel=TRUE;
    UsbTestIsoFifoLayout(FALSE);
    UsbTestRegisters[0x0e]=5;
  }
}

static void UsbTestConfigureIso(ULONG RequestSlot,NTSTATUS Expected) {
  UCXENDPOINT Endpoint=TEST_ENDPOINT;
  ENDPOINTS_CONFIGURE Configure={0};
  Configure.Size=sizeof(Configure);Configure.UsbDevice=TEST_USBDEVICE;
  Configure.EndpointsToEnableCount=1;Configure.EndpointsToEnable=&Endpoint;
  WDFREQUEST Request=UsbTestNewRequest(RequestSlot,&Configure);
  TEST_REQUEST_SLOT *Slot=UsbTestFindRequest(Request);
  UsbConfigure(TEST_UCX,Request);
  UsbWork(TEST_WORKER);UsbTestRunDpc();
  CHECK(Slot->CompletionCount==1 && Slot->CompletionStatus==Expected &&
        Configure.FailureFlags.InsufficientHardwareResourcesForEndpoints==(Expected==STATUS_INSUFFICIENT_RESOURCES));
}

static void UsbTestIsoDataPath(void) {
  union { URB Aligned; UCHAR Bytes[sizeof(URB)+3*sizeof(USBD_ISO_PACKET_DESCRIPTOR)]; } Store;
  PURB Urb=&Store.Aligned;
  struct _URB_ISOCH_TRANSFER *Iso=&Urb->UrbIsochronousTransfer;
  PUSBD_ISO_PACKET_DESCRIPTOR Packets=(PUSBD_ISO_PACKET_DESCRIPTOR)
      (Store.Bytes+FIELD_OFFSET(struct _URB_ISOCH_TRANSFER,IsoPacket));
  WDFREQUEST Request;
  TEST_REQUEST_SLOT *Slot;
  UCHAR Data[16]={1,2,3,4,5,6,7};
  UsbTestIsoEndpoint(0x02,UsbFullSpeed,1,8);
  memset(&Store,0,sizeof(Store));
  Iso->Hdr.Function=URB_FUNCTION_ISOCH_TRANSFER;
  Iso->Hdr.Length=FIELD_OFFSET(struct _URB_ISOCH_TRANSFER,IsoPacket)+3*sizeof(*Packets);
  Iso->TransferFlags=USBD_START_ISO_TRANSFER_ASAP;
  Iso->TransferBuffer=Data;Iso->TransferBufferLength=7;Iso->NumberOfPackets=3;
  Packets[1].Offset=Packets[2].Offset=4;
  Request=UsbTestNewRequest(0,Urb);Slot=UsbTestFindRequest(Request);
  UsbSubmit(UsbTestEndpoint.Incoming,Request,0,0,IOCTL_INTERNAL_USB_SUBMIT_URB);

  UsbTestIsoFrame(2046,0);
  CHECK(UsbTestIso.Pipe && !UsbTestIso.Arms && !Slot->CompletionCount);
  UsbTestIsoFrame(2047,1000);
  CHECK(!UsbTestIso.Arms);
  UsbTestIsoFrame(0,1000);
  CHECK(UsbTestIso.Arms==1 && UsbTestIso.Length==4 && !memcmp(Data,UsbTestIso.Out,4));
  UsbTestIso.Ready=TRUE;
  UsbTestIsoFrame(1,1000);
  CHECK(UsbTestIso.Arms==2 && !UsbTestIso.Length && Packets[0].Status==USBD_STATUS_SUCCESS);
  UsbTestIso.Ready=TRUE;
  UsbTestIsoFrame(3,2000);
  UsbTestRunDpc();
  CHECK(UsbTestIso.Arms==2 && Slot->CompletionCount==1 && Slot->CompletionStatus==STATUS_SUCCESS);
  CHECK(Iso->Hdr.Status==USBD_STATUS_SUCCESS && Iso->StartFrame==2048 &&
        Iso->TransferBufferLength==4 && Iso->ErrorCount==1 &&
        Packets[1].Status==USBD_STATUS_SUCCESS && Packets[2].Status==USBD_STATUS_ISO_NOT_ACCESSED_LATE);
  UsbTestIsoFrame(4,1000);
  CHECK(!UsbTestIso.Pipe && !UsbTestEndpointReferences);

  UsbTestIsoEndpoint(0x82,UsbFullSpeed,1,8);
  memset(&Store,0,sizeof(Store));memset(Data,0,sizeof(Data));
  Iso->Hdr.Function=URB_FUNCTION_ISOCH_TRANSFER;
  Iso->Hdr.Length=FIELD_OFFSET(struct _URB_ISOCH_TRANSFER,IsoPacket)+2*sizeof(*Packets);
  Iso->TransferFlags=USBD_TRANSFER_DIRECTION_IN;Iso->StartFrame=101;
  Iso->TransferBuffer=Data;Iso->TransferBufferLength=sizeof(Data);Iso->NumberOfPackets=2;
  Packets[1].Offset=8;
  Request=UsbTestNewRequest(0,Urb);Slot=UsbTestFindRequest(Request);
  UsbSubmit(UsbTestEndpoint.Incoming,Request,0,0,IOCTL_INTERNAL_USB_SUBMIT_URB);
  UsbTestIsoFrame(100,0);
  CHECK(UsbTestIso.Pipe && !UsbTestIso.Arms);
  UsbTestIsoFrame(101,1000);
  CHECK(UsbTestIso.Arms==1 && !UsbTestIso.Length);
  UsbTestIso.Ready=TRUE;UsbTestIso.Reply=3;
  UsbTestIsoFrame(102,1000);
  CHECK(UsbTestIso.Arms==2 && Packets[0].Length==3 && Packets[0].Status==USBD_STATUS_SUCCESS);
  CHECK(Data[0]==0x74 && Data[2]==0x74 && !Data[3]);
  UsbEndpointAbort(TEST_UCX,TEST_ENDPOINT);
  UsbTestFireQueueStop(UsbTestEndpoint.Incoming);
  UsbTestFireQueueStop(UsbTestEndpoint.Pending);
  UsbTestRunDpc();
  CHECK(Slot->CompletionCount==1 && Slot->CompletionStatus==STATUS_CANCELLED &&
        Iso->Hdr.Status==USBD_STATUS_CANCELED && Packets[1].Status==USBD_STATUS_CANCELED &&
        Iso->ErrorCount==1 && Iso->TransferBufferLength==3);
  CHECK(UsbTestIso.Pipe && !UsbTestUcxAbortDoneCount);
  UsbTestIso.StopFailures=1;
  UsbTestIsoFrame(103,1000);
  CHECK(UsbTestIso.Pipe && !UsbTestUcxAbortDoneCount);
  UsbTestIsoFrame(124,21000);
  CHECK(!UsbTestIso.Pipe && UsbTestUcxAbortDoneCount==1 && !UsbTestEndpointReferences);
}

static VOID UsbTestIsoSofInterrupt(VOID) {
  UsbTestInitController();
  UsbTestController.Registers=UsbTestRegisters;
  UsbTestController.Interrupt=TEST_INTERRUPT;
  UsbTestController.InterruptReady=TRUE;
  UsbTestController.InterruptUnmasked=TRUE;
  UsbTestController.IsoPipeCount=1;
  UsbTestInterrupt.Connected=TRUE;
  UsbTestInterrupt.LiveCommon=TRUE;
  UsbTestInterrupt.Config.EvtInterruptIsr=UsbPortIsr;
  UsbTestInterrupt.Config.EvtInterruptDpc=UsbPortDpc;
  *(PULONG)(UsbTestRegisters+USB_REG_L1INTM)=USB_L1_COMMON;
  UsbTestRegisters[USB_REG_INTRUSBE]=USB_PORT_IRQ_MASK|USB_SOF_IRQ;
  *(PUSHORT)(UsbTestRegisters+0x0c)=7;
  UsbTestRegisters[USB_REG_INTRUSB]=USB_SOF_IRQ;
  CHECK(UsbTestRunPortIsr() && UsbTestInterrupt.Pending &&
        !UsbTestRegisters[USB_REG_INTRUSB] &&
        UsbTestRegisters[USB_REG_INTRUSBE]==(USB_PORT_IRQ_MASK|USB_SOF_IRQ));
  UsbTestRunPortDpc();
  // A high-speed bus can signal SOF again inside the same USB frame.
  UsbTestRegisters[USB_REG_INTRUSB]=USB_SOF_IRQ;
  CHECK(UsbTestRunPortIsr() && !UsbTestInterrupt.Pending && !UsbTestRegisters[USB_REG_INTRUSB]);
  *(PUSHORT)(UsbTestRegisters+0x0c)=8;
  UsbTestRegisters[USB_REG_INTRUSB]=USB_SOF_IRQ|MUSB_HOST_CONNECT_DISCONNECT_MASK;
  CHECK(UsbTestRunPortIsr() && UsbTestInterrupt.Pending &&
        UsbTestRegisters[USB_REG_INTRUSB]==MUSB_HOST_CONNECT_DISCONNECT_MASK &&
        !UsbTestRegisters[USB_REG_INTRUSBE]);
  UsbTestRunPortDpc();
}

static void UsbTestFastSofAfter(USHORT Frame,ULONG Distance) {
  if(!UsbTestIso.LastSof) UsbTestIso.LastSof=UsbTestClock;
  UsbTestIso.LastSof+=Distance;
  if(UsbTestClock<UsbTestIso.LastSof) UsbTestClock=UsbTestIso.LastSof;
  *(PUSHORT)(UsbTestRegisters+0x0c)=Frame;
  UsbTestRegisters[USB_REG_INTRUSB]|=USB_SOF_IRQ;
  CHECK(UsbTestRunPortIsr() && UsbTestInterrupt.Pending);
  if(UsbTestInterrupt.Pending) UsbTestRunPortDpc();
}

static void UsbTestFastSof(USHORT Frame) {
  UsbTestFastSofAfter(Frame,USB_ISO_SOF_PERIOD_US);
}

static void UsbTestFastComplete(USHORT Reply) {
  CHECK(UsbTestIso.Armed && !UsbTestIso.Ready && UsbTestIso.Pipe);
  if(!UsbTestIso.Pipe) return;
  BOOLEAN In=(UsbTestIso.Pipe->EndpointAddress&USB_ENDPOINT_DIRECTION_MASK)!=0;
  PUSHORT Pending=(PUSHORT)(UsbTestRegisters+(In?USB_REG_INTRRX:USB_REG_INTRTX));
  USHORT Bit=(USHORT)(1U<<UsbTestIso.Pipe->HardwareEndpoint);
  if(UsbTestClock<UsbTestIso.LastSof+55U) UsbTestClock=UsbTestIso.LastSof+55U;
  UsbTestIso.Reply=Reply;UsbTestIso.Ready=TRUE;*Pending|=Bit;
  CHECK(UsbTestRunPortIsr() && UsbTestInterrupt.Pending && !(*Pending&Bit));
  if(UsbTestInterrupt.Pending) UsbTestRunPortDpc();
}

static void UsbTestFastIsoPath(BOOLEAN Cancel,BOOLEAN Gap,USHORT Descriptor,ULONG IntervalBytes) {
  union { URB Aligned; UCHAR Bytes[sizeof(URB)+8*sizeof(USBD_ISO_PACKET_DESCRIPTOR)]; } Store;
  PURB Urb=&Store.Aligned;
  struct _URB_ISOCH_TRANSFER *Iso=&Urb->UrbIsochronousTransfer;
  PUSBD_ISO_PACKET_DESCRIPTOR Packets=(PUSBD_ISO_PACKET_DESCRIPTOR)
      (Store.Bytes+FIELD_OFFSET(struct _URB_ISOCH_TRANSFER,IsoPacket));
  static UCHAR Data[8*USB_ISO_MAX_INTERVAL_BYTES];
  USHORT Reply=(USHORT)(IntervalBytes>8?IntervalBytes-1U:3U);
  WDFREQUEST Request;
  TEST_REQUEST_SLOT *Slot;
  UsbTestIsoEndpoint(0x82,UsbHighSpeed,1,Descriptor);
  if(IntervalBytes>MUSB_HOST_DATA_FIFO_BYTES) {
    UsbTestRegisters[0x1f]=MUSB_HOST_ISO_CAP_DYNAMIC_FIFO|MUSB_HOST_ISO_CAP_HB_IN;
    UsbTestConfigureIso(4,STATUS_SUCCESS);
  }
  UsbTestController.Interrupt=TEST_INTERRUPT;
  UsbTestController.InterruptReady=TRUE;
  UsbTestInterrupt.Connected=TRUE;
  UsbTestInterrupt.LiveCommon=TRUE;
  UsbTestInterrupt.Config.EvtInterruptIsr=UsbPortIsr;
  UsbTestInterrupt.Config.EvtInterruptDpc=UsbPortDpc;
  memset(&Store,0,sizeof(Store));
  Iso->Hdr.Function=URB_FUNCTION_ISOCH_TRANSFER;
  Iso->Hdr.Length=FIELD_OFFSET(struct _URB_ISOCH_TRANSFER,IsoPacket)+8*sizeof(*Packets);
  Iso->TransferFlags=USBD_TRANSFER_DIRECTION_IN|USBD_START_ISO_TRANSFER_ASAP;
  memset(Data,0,sizeof(Data));
  Iso->TransferBuffer=Data;Iso->TransferBufferLength=8U*IntervalBytes;Iso->NumberOfPackets=8;
  for(ULONG I=0;I<8;++I) Packets[I].Offset=I*IntervalBytes;
  Request=UsbTestNewRequest(0,Urb);Slot=UsbTestFindRequest(Request);
  UsbSubmit(UsbTestEndpoint.Incoming,Request,0,0,IOCTL_INTERNAL_USB_SUBMIT_URB);
  UsbTestIsoFrame(100,0);
  CHECK(UsbTestIso.Pipe && !UsbTestIso.Arms && Slot->References==1 &&
        (UsbTestRegisters[USB_REG_INTRUSBE]&USB_SOF_IRQ));

  for(USHORT Frame=100;Frame<103;++Frame)
    for(ULONG Phase=0;Phase<8;++Phase) UsbTestFastSof(Frame);
  CHECK(UsbTestIso.Arms==1); // phase 7 prepared the first slot of frame 103
  UsbTestFastSof(103);
  CHECK(UsbTestIso.Arms==1);
  if(Cancel) {
    UsbEndpointAbort(TEST_UCX,TEST_ENDPOINT);
    UsbTestFireQueueStop(UsbTestEndpoint.Incoming);
    UsbTestFireQueueStop(UsbTestEndpoint.Pending);
    UsbTestRunDpc();
    CHECK(Slot->CompletionCount==1 && Slot->CompletionStatus==STATUS_CANCELLED &&
          !UsbTestUcxAbortDoneCount && Slot->References==1);
    UsbTestIso.Ready=TRUE;
    UsbTestFastSof(103);
    CHECK(UsbTestIso.Arms==1);
    UsbTestIsoFrame(104,875);
    CHECK(!Slot->References && !UsbTestIso.Pipe && UsbTestUcxAbortDoneCount==1);
    return;
  }
  if(Gap) {
    UsbTestIso.Ready=TRUE;UsbTestIso.Reply=3;
    UsbTestFastSofAfter(103,2U*USB_ISO_SOF_PERIOD_US); // No observation for phase 1.
    for(ULONG Phase=3;Phase<8;++Phase) UsbTestFastSof(103);
    CHECK(UsbTestIso.Arms==1 && !Slot->CompletionCount);
    UsbTestFastSof(104);
    UsbTestIsoFrame(104,0);
    UsbTestRunDpc();
    CHECK(Slot->CompletionCount==1 && Slot->CompletionStatus==STATUS_SUCCESS && !Slot->References);
    CHECK(Iso->ErrorCount==7 && Iso->TransferBufferLength==3 && Packets[0].Status==USBD_STATUS_SUCCESS);
    for(ULONG I=1;I<8;++I) CHECK(Packets[I].Status==USBD_STATUS_ISO_NOT_ACCESSED_LATE);
    return;
  }
  for(ULONG Phase=0;Phase<8;++Phase) {
    if(Phase) UsbTestFastSof(103);
    CHECK(UsbTestIso.Arms==Phase+1 && !Slot->CompletionCount);
    UsbTestFastComplete(Reply);
  }
  UsbTestFastSof(104);
  CHECK(UsbTestIso.Arms==8 && !Slot->CompletionCount);
  UsbTestIsoFrame(104,0);
  UsbTestRunDpc();
  CHECK(Slot->CompletionCount==1 && Slot->CompletionStatus==STATUS_SUCCESS && !Slot->References);
  CHECK(Iso->Hdr.Status==USBD_STATUS_SUCCESS && Iso->StartFrame==103 &&
        Iso->TransferBufferLength==8U*Reply && !Iso->ErrorCount);
  for(ULONG I=0;I<8;++I) {
    ULONG Offset=I*IntervalBytes;
    CHECK(Packets[I].Status==USBD_STATUS_SUCCESS && Packets[I].Length==Reply);
    CHECK(Data[Offset]==0x74 && Data[Offset+Reply-1U]==0x74 && !Data[Offset+Reply]);
  }
  if(IntervalBytes>MUSB_HOST_DATA_FIFO_BYTES) {
    CHECK(!UsbTestController.IsoFifoMask && !UsbTestEndpoint.Pipe && !UsbTestPoolInUse);
    UsbTestIsoFifoLayout(TRUE);
  }
}

static void UsbTestFastIsoContinuity(USHORT Descriptor,ULONG IntervalBytes) {
  union { URB Aligned; UCHAR Bytes[sizeof(URB)+24*sizeof(USBD_ISO_PACKET_DESCRIPTOR)]; } Store[2];
  static UCHAR Data[2][24*USB_ISO_MAX_INTERVAL_BYTES];
  TEST_REQUEST_SLOT *Slots[2];
  const ULONG Counts[2]={24,8};

  UsbTestIsoEndpoint(0x02,UsbHighSpeed,1,Descriptor);
  if(IntervalBytes>MUSB_HOST_DATA_FIFO_BYTES) {
    UsbTestRegisters[0x1f]=MUSB_HOST_ISO_CAP_DYNAMIC_FIFO|MUSB_HOST_ISO_CAP_HB_IN;
    UsbTestConfigureIso(4,STATUS_INSUFFICIENT_RESOURCES);
    CHECK(UsbTestEndpoint.Stopped && UsbTestRegisters[0x0e]==5);
    UsbTestRegisters[0x1f]|=MUSB_HOST_ISO_CAP_HB_OUT;
    UsbTestConfigureIso(5,STATUS_SUCCESS);
    CHECK(!UsbTestEndpoint.Stopped && UsbTestRegisters[0x0e]==5);
  }
  UsbTestController.Interrupt=TEST_INTERRUPT;
  UsbTestController.InterruptReady=TRUE;
  UsbTestInterrupt.Connected=TRUE;
  UsbTestInterrupt.LiveCommon=TRUE;
  UsbTestInterrupt.Config.EvtInterruptIsr=UsbPortIsr;
  UsbTestInterrupt.Config.EvtInterruptDpc=UsbPortDpc;
  memset(Store,0,sizeof(Store));
  for(ULONG N=0;N<2;++N) {
    PURB Urb=&Store[N].Aligned;
    struct _URB_ISOCH_TRANSFER *Iso=&Urb->UrbIsochronousTransfer;
    PUSBD_ISO_PACKET_DESCRIPTOR Packets=(PUSBD_ISO_PACKET_DESCRIPTOR)
        (Store[N].Bytes+FIELD_OFFSET(struct _URB_ISOCH_TRANSFER,IsoPacket));
    Iso->Hdr.Function=URB_FUNCTION_ISOCH_TRANSFER;
    Iso->Hdr.Length=FIELD_OFFSET(struct _URB_ISOCH_TRANSFER,IsoPacket)+Counts[N]*sizeof(*Packets);
    Iso->TransferFlags=USBD_START_ISO_TRANSFER_ASAP;
    Iso->TransferBuffer=Data[N];Iso->TransferBufferLength=Counts[N]*IntervalBytes;Iso->NumberOfPackets=Counts[N];
    for(ULONG I=0;I<Counts[N];++I) {
      ULONG Offset=I*IntervalBytes;
      Packets[I].Offset=Offset;
      Data[N][Offset]=(UCHAR)(N*24U+I+1U);
      Data[N][Offset+IntervalBytes-1U]=(UCHAR)(N*24U+I+33U);
    }
    WDFREQUEST Request=UsbTestNewRequest(N,Urb);
    Slots[N]=UsbTestFindRequest(Request);
    UsbSubmit(UsbTestEndpoint.Incoming,Request,0,0,IOCTL_INTERNAL_USB_SUBMIT_URB);
  }

  UsbTestIsoFrame(100,0);
  if(IntervalBytes>MUSB_HOST_DATA_FIFO_BYTES) {
    UCHAR N=UsbTestEndpoint.Pipe;
    CHECK(N>=MUSB_HOST_PIPE_FIRST_ENDPOINT && N<=MUSB_HOST_PIPE_LAST_ENDPOINT);
    if(N>=MUSB_HOST_PIPE_FIRST_ENDPOINT && N<=MUSB_HOST_PIPE_LAST_ENDPOINT) {
      ULONG Mask=UsbTestController.IsoFifoMask;
      CHECK((Mask&(1UL<<N)) && Mask!=(1UL<<N) &&
            (8U<<UsbTestModelEp[N].TxFifoSize)>=IntervalBytes &&
            UsbTestController.IsoPipes[N].Pipe.Transactions==3 &&
            UsbTestController.IsoPipes[N].Fast->IntervalBytes==IntervalBytes &&
            UsbTestModelEp[1].TxFifoAddress==8 && UsbTestRegisters[0x0e]==5);
    }
  }
  for(USHORT Frame=100;Frame<103;++Frame)
    for(ULONG Phase=0;Phase<8;++Phase) UsbTestFastSof(Frame);
  CHECK(UsbTestIso.Arms==1);
  for(ULONG I=0;I<32;++I) {
    USHORT Frame=(USHORT)(103U+I/8U);
    UsbTestFastSof(Frame);
    CHECK(UsbTestIso.Arms==I+1 && UsbTestIso.Length==IntervalBytes &&
          UsbTestIso.Out[0]==I+1 && UsbTestIso.Out[IntervalBytes-1U]==I+33U);
    UsbTestFastComplete(0);
    // Collect one full batch while later packets continue in the DPC.
    if(I==15 || I==23) {
      UsbTestIsoFrame(Frame,0);
      UsbTestRunDpc();
    }
  }
  UsbTestFastSof(107);
  UsbTestIsoFrame(107,0);
  UsbTestRunDpc();
  for(ULONG N=0;N<2;++N) {
    struct _URB_ISOCH_TRANSFER *Iso=&Store[N].Aligned.UrbIsochronousTransfer;
    CHECK(Slots[N]->CompletionCount==1 && Slots[N]->CompletionStatus==STATUS_SUCCESS &&
          !Slots[N]->References && !Iso->ErrorCount && Iso->TransferBufferLength==Counts[N]*IntervalBytes &&
          Iso->StartFrame==103U+N*3U);
  }
  if(IntervalBytes>MUSB_HOST_DATA_FIFO_BYTES) {
    CHECK(!UsbTestController.IsoFifoMask && !UsbTestEndpoint.Pipe && !UsbTestPoolInUse);
    UsbTestIsoFifoLayout(TRUE);
  }
}

static void UsbTestIsoLeaseRetire(void) {
  USB_CONTROLLER *D=&UsbTestController;
  USB_ISO_PIPE *Pipe=NULL;
  UsbTestIsoEndpoint(0x82,UsbFullSpeed,1,1023);
  UsbTestRegisters[0x1f]=MUSB_HOST_ISO_CAP_DYNAMIC_FIFO;
  UsbTestConfigureIso(4,STATUS_SUCCESS);
  CHECK(UsbOpenIsoPipe(D,&UsbTestEndpoint,&Pipe)==MusbOk && Pipe);
  if(!Pipe) return;
  ULONG Mask=D->IsoFifoMask;
  CHECK(Mask && Pipe->Fifo.Dirty && Pipe->Pipe.Transactions==1 && Pipe->Pipe.FifoBytes==1024);
  UsbTestDropFifoWrites=TRUE;
  UsbReleaseIsoPipe(D,Pipe,TRUE);
  CHECK(D->IsoFifoMask==Mask && Pipe->Faulted && Pipe->Owner==&UsbTestEndpoint &&
        UsbTestEndpoint.Pipe && !UsbTestIso.Pipe);
  UsbTestDropFifoWrites=FALSE;
  UsbTestIsoFrame(21,21000);
  CHECK(!D->IsoFifoMask && !UsbTestEndpoint.Pipe && !UsbTestEndpointReferences &&
        UsbTestRegisters[0x0e]==5);
  UsbTestIsoFifoLayout(TRUE);
}

static VOID UsbTestEndpointDescriptorRouteAndMdl(VOID) {
  USB_ENDPOINT_DESCRIPTOR Desc={0};PUCXENDPOINT_INIT Init=(PUCXENDPOINT_INIT)(ULONG_PTR)0x900;
  WDFREQUEST Request;TEST_REQUEST_SLOT *Slot;URB Urb;MDL M1,M2;UCHAR Part1[2]={0x11,0x22},Part2[2]={0x33,0x44};
  UsbTestInitController();UsbTestInitEndpoint(USB_ENDPOINT_TYPE_BULK,0x01,64,0);
  Desc.bLength=sizeof(Desc);Desc.bDescriptorType=USB_ENDPOINT_DESCRIPTOR_TYPE;
  Desc.bEndpointAddress=0x01;Desc.bmAttributes=USB_ENDPOINT_TYPE_BULK;Desc.wMaxPacketSize=64;
  CHECK(UsbEndpointAdd(TEST_UCX,TEST_USBDEVICE,&Desc,sizeof(Desc),NULL,Init)==STATUS_SUCCESS);
  CHECK(UsbTestEndpoint.Stopped==1&&UsbTestEndpoint.Listed&&UsbTestController.EndpointCount==1);
  CHECK(UsbTestUcxEndpointCreateCalls==1&&UsbTestEndpointCallbacks==1&&UsbTestUcxQueueBindCalls==1);
  CHECK(UsbTestEndpoint.Incoming!=NULL&&UsbTestEndpoint.Pending!=NULL);
  UsbEndpointStart(TEST_UCX,TEST_ENDPOINT);
  UsbTestCheckStartReferencesDrained();
  CHECK(!UsbTestEndpoint.Stopped&&UsbTestQueueStarts==2);
  UsbTestDevice.Address=9;UsbTestDevice.TtHub=TEST_TT_HUB;
  memset(&M1,0,sizeof(M1));memset(&M2,0,sizeof(M2));
  M1.MdlFlags=MDL_MAPPED_TO_SYSTEM_VA;M1.MappedSystemVa=Part1;M1.ByteCount=sizeof(Part1);M1.Next=&M2;
  M2.MdlFlags=MDL_MAPPED_TO_SYSTEM_VA;M2.MappedSystemVa=Part2;M2.ByteCount=sizeof(Part2);
  memset(&Urb,0,sizeof(Urb));Urb.UrbHeader.Function=URB_FUNCTION_BULK_OR_INTERRUPT_TRANSFER;
  Urb.UrbHeader.Length=sizeof(struct _URB_BULK_OR_INTERRUPT_TRANSFER);
  Urb.UrbBulkOrInterruptTransfer.TransferBufferMDL=&M1;Urb.UrbBulkOrInterruptTransfer.TransferBufferLength=4;
  UsbTestExpectedRoute=1;UsbTestExpectedHubAddress=5;UsbTestExpectedHubPort=3;UsbTestExpectedMultiTt=1;
  UsbTestExpectedEndpointAddress=0x01;UsbTestExpectedTransferLength=4;UsbTestExpectedTimeout=USB_DATA_OUT_SLICE_MS;
  UsbTestExpectedProbeMaps=2;UsbTestExpectedOut[0]=0x11;UsbTestExpectedOut[1]=0x22;
  UsbTestExpectedOut[2]=0x33;UsbTestExpectedOut[3]=0x44;UsbTestExpectCoreData=1;
  Request=UsbTestNewRequest(0,&Urb);UsbSubmit(UsbTestEndpoint.Incoming,Request,0,0,IOCTL_INTERNAL_USB_SUBMIT_URB);
  Slot=UsbTestFindRequest(Request);CHECK(Slot&&Slot->Context.Endpoint==&UsbTestEndpoint&&UsbTestEndpoint.Inflight==1);
  CHECK(UsbTestFindQueue(UsbTestEndpoint.Pending)->Count==1&&UsbTestForwardCalls==1);
  UsbTestCoreDone=4;UsbTestClock+=1000;UsbWork(TEST_WORKER);
  CHECK(UsbTestDataCalls==1&&UsbTestMdlMapsAtCore>=2);
  CHECK(Slot->Context.Endpoint==&UsbTestEndpoint&&UsbTestEndpoint.Inflight==1);
  CHECK(UsbTestDpcQueued==1&&Slot->CompletionCount==0);
  UsbTestRunDpc();CHECK(Slot->CompletionCount==1&&Slot->CompletionStatus==STATUS_SUCCESS);
  CHECK(Slot->Context.Endpoint==NULL&&UsbTestEndpoint.Inflight==0);
  CHECK(UsbTestDeviceReferences==0);
  CHECK(Urb.UrbHeader.Status==USBD_STATUS_SUCCESS&&Urb.UrbBulkOrInterruptTransfer.TransferBufferLength==4);
  CHECK(UsbTestEndpointReferences==0&&UsbTestPoolInUse==FALSE);
  {
    ULONG CoreBefore=UsbTestDataCalls;MDL Short={0};UCHAR ShortBytes[3]={0};
    Short.MappedSystemVa=ShortBytes;Short.ByteCount=sizeof(ShortBytes);Short.MdlFlags=MDL_MAPPED_TO_SYSTEM_VA;
    memset(&Urb,0,sizeof(Urb));Urb.UrbHeader.Function=URB_FUNCTION_BULK_OR_INTERRUPT_TRANSFER;
    Urb.UrbHeader.Length=sizeof(struct _URB_BULK_OR_INTERRUPT_TRANSFER);
    Urb.UrbBulkOrInterruptTransfer.TransferBufferMDL=&Short;Urb.UrbBulkOrInterruptTransfer.TransferBufferLength=4;
    UsbTestExpectedRoute=0;UsbTestExpectedProbeMaps=1;UsbTestExpectedTransferLength=4;
    Request=UsbTestNewRequest(1,&Urb);UsbSubmit(UsbTestEndpoint.Incoming,Request,0,0,IOCTL_INTERNAL_USB_SUBMIT_URB);
    UsbTestClock+=1000;UsbWork(TEST_WORKER);Slot=UsbTestFindRequest(Request);
    CHECK(UsbTestDataCalls==CoreBefore&&Slot->Context.Status==STATUS_INVALID_BUFFER_SIZE);
    UsbTestRunDpc();CHECK(Slot->CompletionCount==1);
  }
  {
    ULONG CoreBefore=UsbTestDataCalls;MDL Bad={0};UCHAR BadBytes[4]={0};
    Bad.MappedSystemVa=BadBytes;Bad.ByteCount=sizeof(BadBytes);Bad.MdlFlags=MDL_MAPPED_TO_SYSTEM_VA;
    UsbTestMdlMapFail=&Bad;UsbTestMdlMapCalls=0;
    memset(&Urb,0,sizeof(Urb));Urb.UrbHeader.Function=URB_FUNCTION_BULK_OR_INTERRUPT_TRANSFER;
    Urb.UrbHeader.Length=sizeof(struct _URB_BULK_OR_INTERRUPT_TRANSFER);
    Urb.UrbBulkOrInterruptTransfer.TransferBufferMDL=&Bad;Urb.UrbBulkOrInterruptTransfer.TransferBufferLength=4;
    UsbTestExpectedRoute=0;UsbTestExpectedProbeMaps=1;UsbTestExpectedTransferLength=4;
    Request=UsbTestNewRequest(2,&Urb);UsbSubmit(UsbTestEndpoint.Incoming,Request,0,0,IOCTL_INTERNAL_USB_SUBMIT_URB);
    UsbTestClock+=1000;UsbWork(TEST_WORKER);Slot=UsbTestFindRequest(Request);
    CHECK(UsbTestDataCalls==CoreBefore&&Slot->Context.Status==STATUS_INSUFFICIENT_RESOURCES);
    UsbTestRunDpc();CHECK(Slot->CompletionCount==1);UsbTestMdlMapFail=NULL;
  }
  {
    ULONG CreateBefore=UsbTestUcxEndpointCreateCalls;USB_ENDPOINT_DESCRIPTOR Invalid=Desc;
    Invalid.bEndpointAddress=0x11;
    CHECK(UsbEndpointAdd(TEST_UCX,TEST_USBDEVICE,&Invalid,sizeof(Invalid),NULL,Init)==STATUS_INVALID_PARAMETER);
    Invalid=Desc;Invalid.bmAttributes=USB_ENDPOINT_TYPE_ISOCHRONOUS;
    CHECK(UsbEndpointAdd(TEST_UCX,TEST_USBDEVICE,&Invalid,sizeof(Invalid),NULL,Init)==STATUS_NOT_SUPPORTED);
    CHECK(UsbTestUcxEndpointCreateCalls==CreateBefore);
  }
}

/* NAK retry retains the original endpoint/request references on requeue.
 * A cancel invoked during a mock transfer is retired once via the real DPC. */
static VOID UsbTestNakRetryAndCancel(VOID) {
  USB_ENDPOINT_DESCRIPTOR Desc={0};PUCXENDPOINT_INIT Init=(PUCXENDPOINT_INIT)(ULONG_PTR)0x901;
  WDFREQUEST Request;TEST_REQUEST_SLOT *Slot;URB Urb;UCHAR Data[16]={0};USB_REQUEST *RaceRequest=NULL;
  UsbTestInitController();UsbTestInitEndpoint(USB_ENDPOINT_TYPE_INTERRUPT,0x81,8,1);
  Desc.bLength=sizeof(Desc);Desc.bDescriptorType=USB_ENDPOINT_DESCRIPTOR_TYPE;
  Desc.bEndpointAddress=0x81;Desc.bmAttributes=USB_ENDPOINT_TYPE_INTERRUPT;Desc.wMaxPacketSize=8;Desc.bInterval=1;
  CHECK(UsbEndpointAdd(TEST_UCX,TEST_USBDEVICE,&Desc,sizeof(Desc),NULL,Init)==STATUS_SUCCESS);
  UsbEndpointStart(TEST_UCX,TEST_ENDPOINT);
  UsbTestCheckStartReferencesDrained();
  UsbTestExpectedRoute=0;UsbTestExpectedEndpointAddress=0x81;
  UsbTestExpectedTransferLength=sizeof(Data);UsbTestExpectedTimeout=3;UsbTestExpectedProbeMaps=0;
  memset(&Urb,0,sizeof(Urb));Urb.UrbHeader.Function=URB_FUNCTION_BULK_OR_INTERRUPT_TRANSFER;
  Urb.UrbHeader.Length=sizeof(struct _URB_BULK_OR_INTERRUPT_TRANSFER);
  Urb.UrbBulkOrInterruptTransfer.TransferBuffer=Data;Urb.UrbBulkOrInterruptTransfer.TransferBufferLength=sizeof(Data);
  Urb.UrbBulkOrInterruptTransfer.TransferFlags=USBD_TRANSFER_DIRECTION_IN;
  UsbTestCoreResult=MusbTimeout;UsbTestCoreDone=0;Request=UsbTestNewRequest(0,&Urb);
  UsbSubmit(UsbTestEndpoint.Incoming,Request,0,0,IOCTL_INTERNAL_USB_SUBMIT_URB);
  UsbTestClock+=2000;UsbWork(TEST_WORKER);Slot=UsbTestFindRequest(Request);
  CHECK(UsbTestDataCalls==1&&UsbTestRequeueCalls==1&&Slot->CompletionCount==0);
  CHECK(Slot->Context.Endpoint==&UsbTestEndpoint&&UsbTestEndpoint.Inflight==1);
  CHECK(UsbTestFindQueue(UsbTestEndpoint.Pending)->Count==1);
  UsbTestCoreResult=MusbOk;UsbTestCoreDone=sizeof(Data);UsbTestClock+=5000;UsbWork(TEST_WORKER);
  CHECK(UsbTestDataCalls==2&&Slot->Context.Endpoint==&UsbTestEndpoint&&UsbTestEndpoint.Inflight==1);
  UsbTestRunDpc();CHECK(Slot->CompletionCount==1&&Slot->CompletionStatus==STATUS_SUCCESS);
  CHECK(UsbTestEndpoint.Inflight==0&&UsbTestEndpointReferences==0);

  /* A multi-packet interrupt URB advances one full packet per scheduled poll. */
  UsbTestInitController();UsbTestInitEndpoint(USB_ENDPOINT_TYPE_INTERRUPT,0x81,8,4);
  Desc.bLength=sizeof(Desc);Desc.bDescriptorType=USB_ENDPOINT_DESCRIPTOR_TYPE;
  Desc.bEndpointAddress=0x81;Desc.bmAttributes=USB_ENDPOINT_TYPE_INTERRUPT;Desc.wMaxPacketSize=8;Desc.bInterval=4;
  CHECK(UsbEndpointAdd(TEST_UCX,TEST_USBDEVICE,&Desc,sizeof(Desc),NULL,Init)==STATUS_SUCCESS);
  UsbEndpointStart(TEST_UCX,TEST_ENDPOINT);UsbTestCheckStartReferencesDrained();
  UsbTestDevice.Enabled=1;UsbTestDevice.Address=7;UsbTestExpectedRoute=0;
  UsbTestExpectedEndpointAddress=0x81;UsbTestExpectedTransferLength=sizeof(Data);UsbTestExpectedTimeout=3;
  UsbTestCoreResult=MusbOk;UsbTestCoreDone=8;
  memset(Data,0,sizeof(Data));memset(&Urb,0,sizeof(Urb));
  Urb.UrbHeader.Function=URB_FUNCTION_BULK_OR_INTERRUPT_TRANSFER;
  Urb.UrbHeader.Length=sizeof(struct _URB_BULK_OR_INTERRUPT_TRANSFER);
  Urb.UrbBulkOrInterruptTransfer.TransferBuffer=Data;Urb.UrbBulkOrInterruptTransfer.TransferBufferLength=sizeof(Data);
  Urb.UrbBulkOrInterruptTransfer.TransferFlags=USBD_TRANSFER_DIRECTION_IN|USBD_SHORT_TRANSFER_OK;
  Request=UsbTestNewRequest(0,&Urb);Slot=UsbTestFindRequest(Request);
  UsbSubmit(UsbTestEndpoint.Incoming,Request,0,0,IOCTL_INTERNAL_USB_SUBMIT_URB);
  UsbTestClock+=UsbTestEndpoint.PollUs;UsbWork(TEST_WORKER);
  CHECK(UsbTestDataCalls==1&&UsbTestRequeueCalls==1&&Slot->CompletionCount==0&&Slot->Context.Bytes==8);
  CHECK(UsbTestFindQueue(UsbTestEndpoint.Pending)->Count==1&&Data[0]==0x40&&Data[7]==0x47);
  CHECK(UsbTestRemoveQueuedRequest(UsbTestEndpoint.Pending,Request));
  UsbTestExpectedTransferLength=8;UsbTestExpectedTimeout=3;UsbTestClock+=UsbTestEndpoint.PollUs;
  UsbRunTransfer(&UsbTestController,&UsbTestEndpoint,&Slot->Context);
  CHECK(UsbTestDataCalls==2&&UsbTestRequeueCalls==1&&Slot->CompletionCount==0&&Slot->Context.Bytes==16);
  UsbTestRunDpc();CHECK(Slot->CompletionCount==1&&Slot->CompletionStatus==STATUS_SUCCESS&&
      Slot->CompletionInformation==0&&Urb.UrbBulkOrInterruptTransfer.TransferBufferLength==16);
  CHECK(Data[0]==0x40&&Data[7]==0x47&&Data[8]==0x40&&Data[15]==0x47);
  CHECK(UsbTestEndpoint.Inflight==0&&UsbTestEndpointReferences==0);

  UsbTestEndpoint.PollUs=5000000U;UsbTestExpectedRoute=0;
  UsbTestExpectedEndpointAddress=0x81;UsbTestExpectedTransferLength=8;UsbTestExpectedTimeout=3;
  UsbTestCoreResult=MusbTimeout;UsbTestCoreDone=0;
  memset(&Urb,0,sizeof(Urb));Urb.UrbHeader.Function=URB_FUNCTION_BULK_OR_INTERRUPT_TRANSFER;
  Urb.UrbHeader.Length=sizeof(struct _URB_BULK_OR_INTERRUPT_TRANSFER);
  Urb.UrbBulkOrInterruptTransfer.TransferBuffer=Data;Urb.UrbBulkOrInterruptTransfer.TransferBufferLength=8;
  Urb.UrbBulkOrInterruptTransfer.TransferFlags=USBD_TRANSFER_DIRECTION_IN;
  Request=UsbTestNewRequest(1,&Urb);Slot=UsbTestFindRequest(Request);
  UsbSubmit(UsbTestEndpoint.Incoming,Request,0,0,IOCTL_INTERNAL_USB_SUBMIT_URB);
  UsbTestClock+=UsbTestEndpoint.PollUs;UsbWork(TEST_WORKER);
  CHECK(UsbTestDataCalls==3&&UsbTestExpectedTimeout==3&&UsbTestRequeueCalls==2&&Slot->CompletionCount==0);
  CHECK(UsbTestFindQueue(UsbTestEndpoint.Pending)->Count==1);
  CHECK(UsbTestRemoveQueuedRequest(UsbTestEndpoint.Pending,Request));
  UsbQueuedCancel(UsbTestEndpoint.Pending,Request);UsbTestRunDpc();
  CHECK(Slot->CompletionCount==1&&Slot->CompletionStatus==STATUS_CANCELLED);

  UsbTestInitController();UsbTestInitEndpoint(USB_ENDPOINT_TYPE_INTERRUPT,0x81,8,1);
  UsbTestEndpoint.Stopped=0;UsbTestDevice.Enabled=1;UsbTestDevice.Address=7;
  UsbTestExpectedEndpointAddress=0x81;UsbTestExpectedTransferLength=sizeof(Data);UsbTestExpectedTimeout=3;
  UsbTestCoreResult=MusbTimeout;UsbTestCoreDone=0;
  memset(&Urb,0,sizeof(Urb));Urb.UrbHeader.Function=URB_FUNCTION_BULK_OR_INTERRUPT_TRANSFER;
  Urb.UrbHeader.Length=sizeof(struct _URB_BULK_OR_INTERRUPT_TRANSFER);
  Urb.UrbBulkOrInterruptTransfer.TransferBuffer=Data;Urb.UrbBulkOrInterruptTransfer.TransferBufferLength=sizeof(Data);
  Urb.UrbBulkOrInterruptTransfer.TransferFlags=USBD_TRANSFER_DIRECTION_IN;
  Request=UsbTestNewRequest(0,&Urb);Slot=UsbTestFindRequest(Request);
  CHECK(UsbNewRequest(&UsbTestController,&UsbTestEndpoint,Request,JobTransfer,&Urb,&RaceRequest)==STATUS_SUCCESS);
  UsbTestLastRequestHandle=(ULONG_PTR)Request;UsbTestCancelAtUnmark=1;
  UsbRunTransfer(&UsbTestController,&UsbTestEndpoint,RaceRequest);
  CHECK(UsbTestRequeueCalls==0&&RaceRequest->Cancelled&&RaceRequest->Completed==1);
  CHECK(RaceRequest->Status==STATUS_CANCELLED&&RaceRequest->CancelDone.Header.SignalState==1);
  UsbTestRunDpc();CHECK(Slot->CompletionCount==1&&Slot->CompletionStatus==STATUS_CANCELLED);
  CHECK(UsbTestEndpoint.Inflight==0&&UsbTestEndpointReferences==0);

  UsbTestInitController();UsbTestInitEndpoint(USB_ENDPOINT_TYPE_BULK,0x01,64,0);
  UsbTestEndpoint.Stopped=0;UsbTestDevice.Enabled=1;UsbTestDevice.Address=7;
  UsbTestExpectedEndpointAddress=0x01;UsbTestExpectedTransferLength=4;UsbTestExpectedTimeout=USB_DATA_OUT_SLICE_MS;
  UsbTestExpectedRoute=0;UsbTestExpectedProbeMaps=0;UsbTestExpectCoreData=0;
  UsbTestCoreResult=MusbOk;UsbTestCoreDone=4;UsbTestCancelInCore=1;
  memset(&Urb,0,sizeof(Urb));Urb.UrbHeader.Function=URB_FUNCTION_BULK_OR_INTERRUPT_TRANSFER;
  Urb.UrbHeader.Length=sizeof(struct _URB_BULK_OR_INTERRUPT_TRANSFER);
  Urb.UrbBulkOrInterruptTransfer.TransferBuffer=Data;Urb.UrbBulkOrInterruptTransfer.TransferBufferLength=4;
  Request=UsbTestNewRequest(0,&Urb);Slot=UsbTestFindRequest(Request);
  USB_REQUEST *R=NULL;CHECK(UsbNewRequest(&UsbTestController,&UsbTestEndpoint,Request,JobTransfer,&Urb,&R)==STATUS_SUCCESS);
  UsbTestLastRequestHandle=(ULONG_PTR)Request;UsbRunTransfer(&UsbTestController,&UsbTestEndpoint,R);
  CHECK(Slot->Context.Cancelled&&Slot->Context.Completed==1&&Slot->CompletionCount==0);
  CHECK(Slot->Context.Status==STATUS_CANCELLED&&Slot->Context.CancelDone.Header.SignalState==1);
  UsbTestRunDpc();CHECK(Slot->CompletionCount==1&&Slot->CompletionStatus==STATUS_CANCELLED);
  UsbQueuedCancel(UsbTestEndpoint.Pending,Request);UsbTestRunDpc();
  CHECK(Slot->CompletionCount==1&&UsbTestDpcCompletes==1&&UsbTestEndpoint.Inflight==0);

  {
    USB_ENDPOINT_DESCRIPTOR QueuedDesc={0};PUCXENDPOINT_INIT QueuedInit=(PUCXENDPOINT_INIT)(ULONG_PTR)0x902;
    UsbTestInitController();UsbTestInitEndpoint(USB_ENDPOINT_TYPE_BULK,0x01,64,0);
    QueuedDesc.bLength=sizeof(QueuedDesc);QueuedDesc.bDescriptorType=USB_ENDPOINT_DESCRIPTOR_TYPE;
    QueuedDesc.bEndpointAddress=0x01;QueuedDesc.bmAttributes=USB_ENDPOINT_TYPE_BULK;QueuedDesc.wMaxPacketSize=64;
    CHECK(UsbEndpointAdd(TEST_UCX,TEST_USBDEVICE,&QueuedDesc,sizeof(QueuedDesc),NULL,QueuedInit)==STATUS_SUCCESS);
    UsbEndpointStart(TEST_UCX,TEST_ENDPOINT);
    UsbTestCheckStartReferencesDrained();
    memset(&Urb,0,sizeof(Urb));Urb.UrbHeader.Function=URB_FUNCTION_BULK_OR_INTERRUPT_TRANSFER;
    Urb.UrbHeader.Length=sizeof(struct _URB_BULK_OR_INTERRUPT_TRANSFER);
    Urb.UrbBulkOrInterruptTransfer.TransferBuffer=Data;Urb.UrbBulkOrInterruptTransfer.TransferBufferLength=4;
    Request=UsbTestNewRequest(0,&Urb);UsbSubmit(UsbTestEndpoint.Incoming,Request,0,0,IOCTL_INTERNAL_USB_SUBMIT_URB);
    Slot=UsbTestFindRequest(Request);
    CHECK(UsbTestFindQueue(UsbTestEndpoint.Pending)->Count==1&&UsbTestEndpoint.Inflight==1);
    CHECK(UsbTestRemoveQueuedRequest(UsbTestEndpoint.Pending,Request));
    UsbQueuedCancel(UsbTestEndpoint.Pending,Request);
    CHECK(Slot->Context.Completed==1&&UsbTestEndpoint.Inflight==1&&UsbTestDpcQueued==1);
    UsbTestRunDpc();CHECK(Slot->CompletionCount==1&&Slot->CompletionStatus==STATUS_CANCELLED);
    CHECK(UsbTestEndpoint.Inflight==0&&UsbTestEndpointReferences==0);
  }
}

static VOID UsbTestColdFailureRetainsCleanupClock(VOID) {
  USB_CONTROLLER *D=&UsbTestController;
  UsbTestInitController();
  D->ResumeClock=0x3456U;
  D->ColdStartPending=TRUE;
  D->ColdStartOwned=TRUE;
  D->ColdPhyBound=TRUE;
  D->ColdHost.Signature=0x4d555342U;
  CHECK(UsbD0Failed(D,STATUS_DEVICE_NOT_READY)==STATUS_DEVICE_NOT_READY);
  CHECK(D->ResumeClock==0x3456U && D->ColdStartPending &&
        D->ColdStartOwned && D->ColdPhyBound &&
        D->ColdHost.Signature==0x4d555342U);
  for(ULONG Kind=0;Kind<4U;++Kind) {
    UsbTestInitController();
    D->ResumeClock=0x3456U;
    if(Kind==0U)D->ColdStartPending=TRUE;
    if(Kind==1U)D->ColdStartOwned=TRUE;
    if(Kind==2U)D->ColdPhyBound=TRUE;
    if(Kind==3U)D->ColdHost.Signature=0x4d555342U;
    UsbWaitForVbus(D,UsbVbusWaitResume);
    UsbFinishVbusWait(D);
    CHECK(!D->WaitingForVbus && D->ResumeClock==0x3456U);
    D->ColdStartPending=D->ColdStartOwned=D->ColdPhyBound=FALSE;
    D->ColdHost.Signature=0U;D->ResumeClock=0x6789U;
    UsbFinishVbusWait(D);
    CHECK(D->ResumeClock==0U);
  }
}

static VOID UsbTestColdHaltFailureStillClosesTcpc(VOID) {
  USB_CONTROLLER *D=&UsbTestController;ULONG Value=0;
  UsbTestInitController();
  D->ColdStartPending=TRUE;D->ColdStartOwned=TRUE;
  D->Core.Initialized=TRUE;D->Core.State=MUSB_HOST_STATE_OPERATIONAL;
  D->TcpcTarget=TEST_TCPC_TARGET;
  UsbTestTcpc.Created=TRUE;UsbTestTcpc.Opened=TRUE;
  UsbTestCoreStateResult=MusbIoError;
  /* MSDN EvtDeviceD0Exit: an error status reports a failed device. The
   * power goes anyway, so the exit succeeds and the next D0 entry starts
   * the controller as it finds it. */
  CHECK(UsbD0Exit(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_SUCCESS);
  CHECK(UsbTestTcpc.Close==1U && UsbTestTcpc.Delete==1U &&
        !UsbTestTcpc.Opened && !UsbTestTcpc.Created);
  CHECK(D->HardwareLost && !D->Online);
  CHECK(UsbTestDiagValue(L"D0ExitFailed",&Value) && Value==(ULONG)STATUS_IO_DEVICE_ERROR);
  CHECK(UsbTestDiagValue(L"Stage",&Value) && Value==(((ULONG)UsbStageD0Off<<24)|0xc000U|WdfPowerDeviceD3));
}

static VOID UsbTestColdPhyModeFailureAfterPowerOn(VOID) {
  USB_CONTROLLER *D=&UsbTestController;
  UsbTestInitController();
  D->ColdStartPending=TRUE;D->ColdStartOwned=TRUE;D->WaitingForVbus=TRUE;
  D->WorkerThread=UsbTestThread;
  D->Registers=UsbTestRegisters;D->Phy=(PUCHAR)UsbTestPhy;
  D->PhyBytes=MTK_MUSB_PLATFORM_PHY_REG_BYTES;
  D->ResumeClock=UsbTestClockIdentity;D->ResumeTuningValid=TRUE;
  D->ResumeTuning.Values[0]=0x00007000U;
  D->ResumeTuning.Values[1]=0x00984400U;
  D->ResumeTuning.Values[2]=0x50100075U;
  UsbTestFailColdMode=TRUE;
  NTSTATUS Status=UsbColdPhyPrepare(D);
  if(Status!=STATUS_IO_DEVICE_ERROR) {
    switch(Status) {
      case STATUS_DEVICE_NOT_READY: CHECK(0); break;
      case STATUS_NOT_SUPPORTED: CHECK(0); break;
      case STATUS_INVALID_PARAMETER: CHECK(0); break;
      case STATUS_DEVICE_CONFIGURATION_ERROR: CHECK(0); break;
      case STATUS_INSUFFICIENT_RESOURCES: CHECK(0); break;
      default: CHECK(0); break;
    }
  }
  CHECK(Status==STATUS_IO_DEVICE_ERROR);
  CHECK(UsbTestColdModeFailureObserved && D->ColdPhyBound &&
        MtkUsbPhyCoreIsPowered(&D->ColdPhy) &&
        D->ColdPhyMode==MTK_MUSB_PLATFORM_PHY_USB_MODE_UNKNOWN);
  UsbTestFailColdMode=FALSE;
  CHECK(UsbColdPhyRelease(D)==STATUS_SUCCESS && !D->ColdPhyBound &&
        !MtkUsbPhyCoreIsPowered(&D->ColdPhy));
}

static VOID UsbTestInterruptOutTimeoutAndBulkZlp(VOID) {
  URB Urb={0};
  UCHAR Data[8]={0};
  WDFREQUEST Request;
  TEST_REQUEST_SLOT *Slot;
  USB_REQUEST *Transfer=NULL;

  UsbTestInitController();
  UsbTestInitEndpoint(USB_ENDPOINT_TYPE_INTERRUPT,0x01,8,4);
  UsbTestEndpoint.Stopped=0;UsbTestDevice.Enabled=1;UsbTestDevice.Address=7;
  UsbTestExpectedEndpointAddress=0x01;
  UsbTestExpectedTransferLength=sizeof(Data);
  UsbTestExpectedTimeout=USB_DATA_OUT_SLICE_MS;
  UsbTestCoreResult=MusbTimeout;UsbTestCoreDone=0;
  Urb.UrbHeader.Function=URB_FUNCTION_BULK_OR_INTERRUPT_TRANSFER;
  Urb.UrbHeader.Length=sizeof(struct _URB_BULK_OR_INTERRUPT_TRANSFER);
  Urb.UrbBulkOrInterruptTransfer.TransferBuffer=Data;
  Urb.UrbBulkOrInterruptTransfer.TransferBufferLength=sizeof(Data);
  Request=UsbTestNewRequest(0,&Urb);Slot=UsbTestFindRequest(Request);
  CHECK(UsbNewRequest(&UsbTestController,&UsbTestEndpoint,Request,
      JobTransfer,&Urb,&Transfer)==STATUS_SUCCESS);
  UsbTestEndpoint.Pending=TEST_ROOT_INTERRUPT;Slot->OriginQueue=TEST_ROOT_INTERRUPT;
  UsbRunTransfer(&UsbTestController,&UsbTestEndpoint,Transfer);
  CHECK(UsbTestDataCalls==1U && UsbTestLastTransferType==MUSB_TRANSFER_INTERRUPT);
  /* Interrupt OUT has no fixed timeout: the NAKed slice is carried to the
   * next poll interval and the class driver cancels the URB if it must. */
  CHECK(UsbTestRequeueCalls==1U && Slot->CompletionCount==0U && Transfer->Bytes==0U);
  CHECK(UsbTestEndpoint.NextPoll==UsbTestClock+UsbTestEndpoint.PollUs);
  UsbTestRunDpc();
  CHECK(Slot->CompletionCount==0U);
  UsbTestCoreResult=MusbOk;UsbTestCoreDone=sizeof(Data);
  UsbRunTransfer(&UsbTestController,&UsbTestEndpoint,Transfer);
  UsbTestRunDpc();
  CHECK(Slot->CompletionCount==1U && Slot->CompletionStatus==STATUS_SUCCESS && UsbTestRequeueCalls==1U);

  /* At a 1 ms interval a NAKed slice waits for two polls (3 ms with the
   * margin), less than a bulk slice, and the URB waits for the next poll. */
  UsbTestInitController();
  UsbTestInitEndpoint(USB_ENDPOINT_TYPE_INTERRUPT,0x01,8,1);
  UsbTestEndpoint.Stopped=0;UsbTestDevice.Enabled=1;UsbTestDevice.Address=7;
  UsbTestExpectedEndpointAddress=0x01;
  UsbTestExpectedTransferLength=sizeof(Data);
  UsbTestExpectedTimeout=3U;
  CHECK(UsbTestExpectedTimeout<USB_DATA_OUT_SLICE_MS);
  UsbTestCoreResult=MusbTimeout;UsbTestCoreDone=0;
  memset(&Urb,0,sizeof(Urb));
  Urb.UrbHeader.Function=URB_FUNCTION_BULK_OR_INTERRUPT_TRANSFER;
  Urb.UrbHeader.Length=sizeof(struct _URB_BULK_OR_INTERRUPT_TRANSFER);
  Urb.UrbBulkOrInterruptTransfer.TransferBuffer=Data;
  Urb.UrbBulkOrInterruptTransfer.TransferBufferLength=sizeof(Data);
  Request=UsbTestNewRequest(0,&Urb);Slot=UsbTestFindRequest(Request);
  Transfer=NULL;
  CHECK(UsbNewRequest(&UsbTestController,&UsbTestEndpoint,Request,
      JobTransfer,&Urb,&Transfer)==STATUS_SUCCESS);
  UsbTestEndpoint.Pending=TEST_ROOT_INTERRUPT;Slot->OriginQueue=TEST_ROOT_INTERRUPT;
  UsbRunTransfer(&UsbTestController,&UsbTestEndpoint,Transfer);
  CHECK(UsbTestDataCalls==1U && UsbTestLastTransferType==MUSB_TRANSFER_INTERRUPT);
  CHECK(UsbTestRequeueCalls==1U && Slot->CompletionCount==0U && Transfer->Bytes==0U);
  CHECK(UsbTestEndpoint.NextPoll==UsbTestClock+UsbTestEndpoint.PollUs);
  UsbTestCoreResult=MusbOk;UsbTestCoreDone=sizeof(Data);
  UsbRunTransfer(&UsbTestController,&UsbTestEndpoint,Transfer);
  UsbTestRunDpc();
  CHECK(Slot->CompletionCount==1U && Slot->CompletionStatus==STATUS_SUCCESS);

  UsbTestInitController();
  UsbTestInitEndpoint(USB_ENDPOINT_TYPE_BULK,0x01,64,0);
  UsbTestEndpoint.Stopped=0;UsbTestDevice.Enabled=1;UsbTestDevice.Address=7;
  UsbTestExpectedEndpointAddress=0x01;
  UsbTestExpectedTransferLength=0U;UsbTestExpectedTimeout=USB_DATA_OUT_SLICE_MS;
  UsbTestCoreResult=MusbOk;UsbTestCoreDone=0U;
  memset(&Urb,0,sizeof(Urb));
  Urb.UrbHeader.Function=URB_FUNCTION_BULK_OR_INTERRUPT_TRANSFER;
  Urb.UrbHeader.Length=sizeof(struct _URB_BULK_OR_INTERRUPT_TRANSFER);
  Urb.UrbBulkOrInterruptTransfer.TransferBuffer=NULL;
  Urb.UrbBulkOrInterruptTransfer.TransferBufferLength=0U;
  Request=UsbTestNewRequest(1,&Urb);Slot=UsbTestFindRequest(Request);
  Transfer=NULL;
  CHECK(UsbNewRequest(&UsbTestController,&UsbTestEndpoint,Request,
      JobTransfer,&Urb,&Transfer)==STATUS_SUCCESS);
  UsbTestEndpoint.Pending=TEST_ROOT_INTERRUPT;Slot->OriginQueue=TEST_ROOT_INTERRUPT;
  /* A NAKed zero-length bulk OUT is no timeout either: it waits for its
   * packet like a URB with data. */
  UsbTestCoreResult=MusbTimeout;
  UsbRunTransfer(&UsbTestController,&UsbTestEndpoint,Transfer);
  CHECK(UsbTestDataCalls==1U && UsbTestLastTransferType==MUSB_TRANSFER_BULK);
  CHECK(UsbTestRequeueCalls==1U && Slot->CompletionCount==0U && Transfer->Bytes==0U);
  UsbTestRunDpc();
  CHECK(Slot->CompletionCount==0U);
  UsbTestCoreResult=MusbOk;
  UsbRunTransfer(&UsbTestController,&UsbTestEndpoint,Transfer);
  CHECK(UsbTestDataCalls==2U && UsbTestRequeueCalls==1U);
  UsbTestRunDpc();
  CHECK(Slot->CompletionCount==1U && Slot->CompletionStatus==STATUS_SUCCESS &&
        Slot->CompletionInformation==0U);
}

/* Bulk URBs have no fixed timeout. The worker serves them in packet-budget
 * slices; a bulk IN slice ends at the NAK limit and is paced, and the rest of
 * the URB continues at its offset on the next pass. */
static UCHAR UsbTestSliceBuffer[20000];
static VOID UsbTestBulkSlices(VOID) {
  URB Urb={0};
  WDFREQUEST Request;
  TEST_REQUEST_SLOT *Slot;
  USB_REQUEST *Transfer=NULL;
  MDL M1,M2;
  static UCHAR Part1[3000],Part2[2000];
  ULONG I;

  UsbTestInitController();
  UsbTestInitEndpoint(USB_ENDPOINT_TYPE_BULK,0x81,512,0);
  UsbTestDevice.Speed=UsbHighSpeed;UsbTestDevice.TtHub=NULL;UsbTestDevice.Address=7;
  UsbTestEndpoint.Pending=TEST_ROOT_INTERRUPT;UsbTestEndpoint.NextPoll=0;UsbTestEndpoint.Toggle=0;
  UsbTestExpectedEndpointAddress=0x81;UsbTestExpectedTimeout=USB_BULK_IN_FAULT_MS;
  memset(UsbTestSliceBuffer,0,sizeof(UsbTestSliceBuffer));
  Urb.UrbHeader.Function=URB_FUNCTION_BULK_OR_INTERRUPT_TRANSFER;
  Urb.UrbHeader.Length=sizeof(struct _URB_BULK_OR_INTERRUPT_TRANSFER);
  Urb.UrbBulkOrInterruptTransfer.TransferBuffer=UsbTestSliceBuffer;
  Urb.UrbBulkOrInterruptTransfer.TransferBufferLength=sizeof(UsbTestSliceBuffer);
  Urb.UrbBulkOrInterruptTransfer.TransferFlags=USBD_TRANSFER_DIRECTION_IN|USBD_SHORT_TRANSFER_OK;
  Request=UsbTestNewRequest(0,&Urb);Slot=UsbTestFindRequest(Request);
  CHECK(UsbNewRequest(&UsbTestController,&UsbTestEndpoint,Request,JobTransfer,&Urb,&Transfer)==STATUS_SUCCESS);
  Slot->OriginQueue=TEST_ROOT_INTERRUPT;

  UsbTestExpectedTransferLength=512U*USB_DATA_SLICE_PACKETS;
  UsbTestCoreResult=MusbOk;UsbTestCoreDone=512U*USB_DATA_SLICE_PACKETS;
  UsbRunTransfer(&UsbTestController,&UsbTestEndpoint,Transfer);
  CHECK(UsbTestLastTransferType==MUSB_TRANSFER_BULK_NAK_YIELD&&UsbTestRequeueCalls==1);
  CHECK(Transfer->Bytes==512U*USB_DATA_SLICE_PACKETS&&UsbTestEndpoint.NextPoll==0);
  CHECK(UsbTestSliceBuffer[0]==0x40&&UsbTestSliceBuffer[1]==0x41);

  UsbTestExpectedTransferLength=sizeof(UsbTestSliceBuffer)-512U*USB_DATA_SLICE_PACKETS;
  UsbTestCoreResult=MusbTimeout;UsbTestCoreDone=0;
  UsbRunTransfer(&UsbTestController,&UsbTestEndpoint,Transfer);
  CHECK(UsbTestRequeueCalls==2&&Transfer->Bytes==512U*USB_DATA_SLICE_PACKETS);
  CHECK(UsbTestEndpoint.NextPoll==UsbTestClock+USB_BULK_IDLE_US);
  UsbTestRunDpc();CHECK(Slot->CompletionCount==0);

  UsbTestCoreResult=MusbOk;UsbTestCoreDone=100;
  UsbRunTransfer(&UsbTestController,&UsbTestEndpoint,Transfer);
  UsbTestRunDpc();
  CHECK(UsbTestRequeueCalls==2&&Slot->CompletionCount==1&&Slot->CompletionStatus==STATUS_SUCCESS);
  CHECK(Urb.UrbBulkOrInterruptTransfer.TransferBufferLength==512U*USB_DATA_SLICE_PACKETS+100U);
  CHECK(UsbTestSliceBuffer[512U*USB_DATA_SLICE_PACKETS]==0x40&&
        UsbTestSliceBuffer[512U*USB_DATA_SLICE_PACKETS+99U]==(UCHAR)(0x40+99)&&
        UsbTestSliceBuffer[512U*USB_DATA_SLICE_PACKETS+100U]==0);

  /* Bulk OUT through an MDL chain: the second slice starts inside M2. */
  UsbTestInitController();
  UsbTestInitEndpoint(USB_ENDPOINT_TYPE_BULK,0x01,64,0);
  UsbTestDevice.Address=7;UsbTestEndpoint.Pending=TEST_ROOT_INTERRUPT;UsbTestEndpoint.NextPoll=0;
  for(I=0;I<sizeof(Part1);I++)Part1[I]=(UCHAR)I;
  for(I=0;I<sizeof(Part2);I++)Part2[I]=(UCHAR)(0x80U+I);
  memset(&M1,0,sizeof(M1));memset(&M2,0,sizeof(M2));
  M1.MdlFlags=MDL_MAPPED_TO_SYSTEM_VA;M1.MappedSystemVa=Part1;M1.ByteCount=sizeof(Part1);M1.Next=&M2;
  M2.MdlFlags=MDL_MAPPED_TO_SYSTEM_VA;M2.MappedSystemVa=Part2;M2.ByteCount=sizeof(Part2);
  memset(&Urb,0,sizeof(Urb));
  Urb.UrbHeader.Function=URB_FUNCTION_BULK_OR_INTERRUPT_TRANSFER;
  Urb.UrbHeader.Length=sizeof(struct _URB_BULK_OR_INTERRUPT_TRANSFER);
  Urb.UrbBulkOrInterruptTransfer.TransferBufferMDL=&M1;
  Urb.UrbBulkOrInterruptTransfer.TransferBufferLength=sizeof(Part1)+sizeof(Part2);
  Request=UsbTestNewRequest(1,&Urb);Slot=UsbTestFindRequest(Request);Transfer=NULL;
  CHECK(UsbNewRequest(&UsbTestController,&UsbTestEndpoint,Request,JobTransfer,&Urb,&Transfer)==STATUS_SUCCESS);
  Slot->OriginQueue=TEST_ROOT_INTERRUPT;
  UsbTestExpectedEndpointAddress=0x01;UsbTestExpectedTimeout=USB_DATA_OUT_SLICE_MS;
  UsbTestExpectCoreData=1;UsbTestExpectedProbeMaps=0;
  UsbTestExpectedTransferLength=64U*USB_DATA_SLICE_PACKETS;
  for(I=0;I<sizeof(UsbTestExpectedOut);I++)UsbTestExpectedOut[I]=(UCHAR)I;
  /* Two whole packets are acknowledged before the slice runs out of time. */
  UsbTestCoreResult=MusbTimeout;UsbTestCoreDone=128;
  UsbRunTransfer(&UsbTestController,&UsbTestEndpoint,Transfer);
  CHECK(UsbTestLastTransferType==MUSB_TRANSFER_BULK&&UsbTestRequeueCalls==1&&Transfer->Bytes==128);
  CHECK(UsbTestEndpoint.NextPoll==0);
  UsbTestExpectedTransferLength=64U*USB_DATA_SLICE_PACKETS;
  for(I=0;I<sizeof(UsbTestExpectedOut);I++)UsbTestExpectedOut[I]=(UCHAR)(128U+I);
  UsbTestCoreResult=MusbOk;UsbTestCoreDone=64U*USB_DATA_SLICE_PACKETS;
  UsbRunTransfer(&UsbTestController,&UsbTestEndpoint,Transfer);
  CHECK(UsbTestRequeueCalls==2&&Transfer->Bytes==128U+64U*USB_DATA_SLICE_PACKETS);
  /* Offset 2176 is inside Part1; this slice crosses into M2. */
  for(I=0;I<sizeof(UsbTestExpectedOut);I++) {
    ULONG At=128U+64U*USB_DATA_SLICE_PACKETS+I;
    UsbTestExpectedOut[I]=At<sizeof(Part1)?(UCHAR)At:(UCHAR)(0x80U+At-sizeof(Part1));
  }
  UsbRunTransfer(&UsbTestController,&UsbTestEndpoint,Transfer);
  CHECK(UsbTestRequeueCalls==3&&Transfer->Bytes==128U+2U*64U*USB_DATA_SLICE_PACKETS);
  UsbTestExpectedTransferLength=sizeof(Part1)+sizeof(Part2)-(128U+2U*64U*USB_DATA_SLICE_PACKETS);
  for(I=0;I<sizeof(UsbTestExpectedOut);I++) {
    ULONG At=128U+2U*64U*USB_DATA_SLICE_PACKETS+I;
    UsbTestExpectedOut[I]=(UCHAR)(0x80U+At-sizeof(Part1));
  }
  UsbTestCoreDone=UsbTestExpectedTransferLength;
  UsbRunTransfer(&UsbTestController,&UsbTestEndpoint,Transfer);
  UsbTestRunDpc();
  CHECK(UsbTestRequeueCalls==3&&Slot->CompletionCount==1&&Slot->CompletionStatus==STATUS_SUCCESS);
  CHECK(Urb.UrbBulkOrInterruptTransfer.TransferBufferLength==sizeof(Part1)+sizeof(Part2));
  UsbTestExpectCoreData=0;
  /* MSDN: bulk URBs carry up to 4 MB, whatever the host works off per pass. */
  for(I=0;I<2;I++) {
    memset(&Urb,0,sizeof(Urb));
    Urb.UrbHeader.Function=URB_FUNCTION_BULK_OR_INTERRUPT_TRANSFER;
    Urb.UrbHeader.Length=sizeof(struct _URB_BULK_OR_INTERRUPT_TRANSFER);
    Urb.UrbBulkOrInterruptTransfer.TransferBuffer=UsbTestSliceBuffer;
    Urb.UrbBulkOrInterruptTransfer.TransferBufferLength=4U*1024U*1024U+I;
    Request=UsbTestNewRequest(2U+I,&Urb);Slot=UsbTestFindRequest(Request);Transfer=NULL;
    CHECK(UsbNewRequest(&UsbTestController,&UsbTestEndpoint,Request,JobTransfer,&Urb,&Transfer)==STATUS_SUCCESS);
    Slot->OriginQueue=TEST_ROOT_INTERRUPT;
    UsbTestExpectedTransferLength=UsbTestCoreDone=64U*USB_DATA_SLICE_PACKETS;
    UsbRunTransfer(&UsbTestController,&UsbTestEndpoint,Transfer);
    if(!I) CHECK(UsbTestRequeueCalls==4&&Transfer->Bytes==UsbTestCoreDone);
    else {
      UsbTestRunDpc();
      CHECK(UsbTestRequeueCalls==4&&Slot->CompletionCount==1&&
            Urb.UrbHeader.Status==USBD_STATUS_INVALID_PARAMETER);
    }
  }
}

/* Two queue purge callbacks and the active request must drain before both UCX
 * completion callbacks run and the endpoint reference is released. */
static VOID UsbTestPurgeAbortFence(VOID) {
  WDFREQUEST Request;USB_REQUEST *R=NULL;TEST_REQUEST_SLOT *Slot;
  UsbTestInitController();UsbTestInitEndpoint(USB_ENDPOINT_TYPE_BULK,0x01,64,0);
  UsbTestEndpoint.Incoming=TEST_MANAGEMENT;UsbTestEndpoint.Pending=TEST_ROOT_INTERRUPT;
  Request=UsbTestNewRequest(0,NULL);
  CHECK(UsbNewRequest(&UsbTestController,&UsbTestEndpoint,Request,JobTransfer,NULL,&R)==STATUS_SUCCESS);
  Slot=UsbTestFindRequest(Request);CHECK(UsbTestEndpoint.Inflight==1&&UsbTestEndpointReferences==1);
  UsbEndpointPurge(TEST_UCX,TEST_ENDPOINT);UsbEndpointAbort(TEST_UCX,TEST_ENDPOINT);
  CHECK(UsbTestEndpoint.Stopped&&UsbTestEndpoint.StopKind==3&&UsbTestEndpoint.Purges==2);
  CHECK(UsbTestStopCount==2&&UsbTestUcxPurgeDoneCount==0&&UsbTestUcxAbortDoneCount==0);
  UsbTestFireQueueStop(UsbTestEndpoint.Incoming);
  CHECK(UsbTestEndpoint.Purges==1&&UsbTestUcxPurgeDoneCount==0&&UsbTestUcxAbortDoneCount==0);
  UsbTestFireQueueStop(UsbTestEndpoint.Pending);
  CHECK(UsbTestEndpoint.Purges==0&&UsbTestEndpoint.Inflight==1);
  CHECK(UsbTestUcxPurgeDoneCount==0&&UsbTestUcxAbortDoneCount==0);
  UsbFinish(R,STATUS_CANCELLED,USBD_STATUS_CANCELED,0);
  CHECK(Slot->Context.Completed==1&&UsbTestUcxPurgeDoneCount==0);
  UsbTestRunDpc();
  CHECK(Slot->CompletionCount==1&&UsbTestEndpoint.Inflight==0);
  CHECK(UsbTestUcxPurgeDoneCount==1&&UsbTestUcxAbortDoneCount==1&&UsbTestEndpoint.StopKind==0);
  CHECK(UsbTestEndpointReferences==0);
  UsbEndpointStart(TEST_UCX,TEST_ENDPOINT);UsbTestCheckStartReferencesDrained();
  CHECK(!UsbTestEndpoint.Stopped&&UsbTestQueueStarts==2);
}

/* Exact resource identity, read-only handoff, fresh MHRD response and live
 * DEVCTL gate must pass before D0 starts. The snapshot is adopted pre-operational. */
static VOID UsbTestFillResources(VOID) {
  UsbTestController.Online=0;UsbTestController.Stopping=1;
  UsbTestRawCount=UsbTestTranslatedCount=3;
  UsbTestRaw[0].Type=UsbTestTranslated[0].Type=CmResourceTypeMemory;
  UsbTestRaw[0].u.Memory.Start.QuadPart=UsbTestTranslated[0].u.Memory.Start.QuadPart=USB_BASE;
  UsbTestRaw[0].u.Memory.Length=UsbTestTranslated[0].u.Memory.Length=USB_BYTES;
  UsbTestRaw[1].Type=UsbTestTranslated[1].Type=CmResourceTypeMemory;
  UsbTestRaw[1].u.Memory.Start.QuadPart=UsbTestTranslated[1].u.Memory.Start.QuadPart=USB_HANDOFF;
  UsbTestRaw[1].u.Memory.Length=UsbTestTranslated[1].u.Memory.Length=USB_HANDOFF_BYTES;
  UsbTestTranslated[1].Flags=CM_RESOURCE_MEMORY_READ_ONLY;
  UsbTestRaw[2].Type=UsbTestTranslated[2].Type=CmResourceTypeInterrupt;
  UsbTestRaw[2].u.Interrupt.Vector=UsbTestTranslated[2].u.Interrupt.Vector=USB_GSIV;
}
static VOID UsbTestFillHandoff(VOID) {
  UsbTestHandoff[0]=1;UsbTestHandoff[1]=1;UsbTestHandoff[2]=MUSB_READY_REQUIRED;
  UsbTestHandoff[3]=(ULONG)USB_BASE;UsbTestHandoff[4]=USB_BYTES;
  UsbTestHandoff[5]=0x11f40000;UsbTestHandoff[6]=USB_BYTES;UsbTestHandoff[7]=USB_GSIV;
  UsbTestHandoff[8]=16;UsbTestHandoff[9]=1;UsbTestHandoff[10]=MUSB_HOST_FIFO_PROFILE;
  UsbTestHandoff[11]=MUSB_HOST_CONNECT_DISCONNECT_MASK;
  UsbTestHandoff[12]=MUSB_PORT_POWER;UsbTestHandoff[13]=0;UsbTestHandoff[14]=1;UsbTestHandoff[15]=0;
  UsbTestExpectedAdoptStatus=UsbTestHandoff[12];UsbTestExpectedAdoptChange=UsbTestHandoff[13];
}
static VOID UsbTestUrsResources(BOOLEAN Handoff) {
  UsbTestFillResources();
  if(Handoff) {
    UsbTestRaw[1].Flags=CM_RESOURCE_MEMORY_READ_ONLY;
    UsbTestRawCount=UsbTestTranslatedCount=4;
  } else {
    UsbTestRaw[1]=UsbTestRaw[2];
    UsbTestTranslated[1]=UsbTestTranslated[2];
  }
  UsbTestRaw[Handoff?3:2]=UsbTestRaw[0];
  UsbTestTranslated[Handoff?3:2]=UsbTestTranslated[0];
  UsbTestRaw[0].u.Memory.Start.QuadPart=UsbTestTranslated[0].u.Memory.Start.QuadPart=MTK_MUSB_PLATFORM_PHY_BASE;
  UsbTestRaw[0].u.Memory.Length=UsbTestTranslated[0].u.Memory.Length=MTK_MUSB_PLATFORM_PHY_REG_BYTES;
}

static VOID UsbTestUrsHost(VOID) {
  static const WCHAR NearMatch[]=L"URS\\HANA67B3&HOSTX\0URS\\HANA67B3&FUNCTION\0";
  static const WCHAR MultipleIds[]=L"ACPI\\HANA67AC\0URS\\HANA67B3&HOST\0";
  USB_CONTROLLER *D=&UsbTestController;
  PULONG L1Status=(PULONG)(UsbTestRegisters+USB_REG_L1INTS);
  PULONG L1Mask=(PULONG)(UsbTestRegisters+USB_REG_L1INTM);
  ULONG Frame,Writes;
  CHECK(UsbIsUrsHostId(MultipleIds,sizeof(MultipleIds)) &&
        !UsbIsUrsHostId(NearMatch,sizeof(NearMatch)) &&
        !UsbIsUrsHostId(UsbTestUrsHardwareIds,sizeof(UsbTestUrsHardwareIds)-sizeof(WCHAR)));
  UsbTestInitController();memset(D,0,sizeof(*D));UsbTestAddActive=1;
  UsbTestHardwareIds=NearMatch;UsbTestHardwareIdBytes=sizeof(NearMatch);
  CHECK(UsbAdd(NULL,(PWDFDEVICE_INIT)(ULONG_PTR)0x400)==STATUS_SUCCESS && !D->UrsHost);
  UsbTestFillResources();
  CHECK(UsbPrepare(TEST_DEVICE,TEST_RAW_RESOURCES,TEST_TRANSLATED_RESOURCES)==STATUS_SUCCESS &&
        !UsbTestHost.Queries);
  UsbTestPnpRelease();

  UsbTestInitController();memset(D,0,sizeof(*D));UsbTestAddActive=1;
  UsbTestHardwareIds=UsbTestUrsHardwareIds;UsbTestHardwareIdBytes=sizeof(UsbTestUrsHardwareIds);
  CHECK(UsbAdd(NULL,(PWDFDEVICE_INIT)(ULONG_PTR)0x400)==STATUS_SUCCESS && D->UrsHost);
  CHECK(UsbTestInterfaceCalls==1 && !UsbTestAccQueries && !UsbTestDevicePortQueries);
  UsbTestUrsResources(FALSE);
  ++UsbTestTranslated[0].u.Memory.Length;
  CHECK(UsbPrepare(TEST_DEVICE,TEST_RAW_RESOURCES,TEST_TRANSLATED_RESOURCES)==STATUS_DEVICE_CONFIGURATION_ERROR &&
        !UsbTestHost.Queries && !UsbTestMapCalls);
  --UsbTestTranslated[0].u.Memory.Length;
  UsbTestHost.QueryStatus=STATUS_NOT_SUPPORTED;
  CHECK(UsbPrepare(TEST_DEVICE,TEST_RAW_RESOURCES,TEST_TRANSLATED_RESOURCES)==STATUS_NOT_SUPPORTED &&
        !UsbTestMapCalls && !UsbTestHost.Refs);
  UsbTestHost.QueryStatus=STATUS_SUCCESS;UsbTestHost.BadVersion=TRUE;
  CHECK(UsbPrepare(TEST_DEVICE,TEST_RAW_RESOURCES,TEST_TRANSLATED_RESOURCES)==STATUS_NOINTERFACE &&
        !UsbTestHost.Refs && !UsbTestMapCalls);
  UsbTestHost.BadVersion=FALSE;
  UsbTestMapFailAt=2;
  CHECK(UsbPrepare(TEST_DEVICE,TEST_RAW_RESOURCES,TEST_TRANSLATED_RESOURCES)==STATUS_INSUFFICIENT_RESOURCES &&
        !UsbTestHost.Refs && UsbTestUnmapCalls==1);
  UsbTestMapFailAt=0;
  CHECK(UsbPrepare(TEST_DEVICE,TEST_RAW_RESOURCES,TEST_TRANSLATED_RESOURCES)==STATUS_SUCCESS &&
        UsbTestHost.Refs==1 && !D->Handoff && !D->TcEnabled && !UsbTestMmioReads);
  UsbTestHost.AcquireStatus=STATUS_DEVICE_NOT_READY;
  CHECK(UsbD0Entry(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_DEVICE_NOT_READY &&
        !UsbTestMmioReads && !UsbTestTakeOverCalls && !UsbTestHost.Releases);
  UsbTestPnpRelease();
  CHECK(!UsbTestHost.Refs);

  for(ULONG Route=0;Route<3;Route++) {
    UsbTestInitController();
    D->UrsHost=TRUE;
    UsbTestUrsResources(Route!=0);
    if(Route) {
      // An extra memory resource doesn't let the URS child acquire TCPC I2C.
      UsbTestRawCount=UsbTestTranslatedCount=5;
      UsbTestRaw[4].Type=UsbTestTranslated[4].Type=CmResourceTypeConnection;
      CHECK(UsbPrepare(TEST_DEVICE,TEST_RAW_RESOURCES,TEST_TRANSLATED_RESOURCES)==STATUS_DEVICE_CONFIGURATION_ERROR &&
            !UsbTestHost.Queries && !UsbTestMapCalls);
      UsbTestRawCount=UsbTestTranslatedCount=4;
      UsbTestHost.PowerPath=MTK_MUSB_PLATFORM_POWER_PATH_TYPEC_ONLY;
      UsbTestHost.Sample=Route==2?MTK_USB_HOST_EXTERNAL_CC2:USB_TYPEC_POWER_SAMPLE|0x0005020cU;
    } else UsbTestExpectedCoreFlags=MUSB_READY_ID_LOW_REQUIRED;
    CHECK(UsbPrepare(TEST_DEVICE,TEST_RAW_RESOURCES,TEST_TRANSLATED_RESOURCES)==STATUS_SUCCESS &&
          UsbTestMapCalls==2 && UsbTestHost.Refs==1 && !D->Handoff);
    UsbTestPhy[MTK_MUSB_PLATFORM_PHY_ACR1/4]=0x009c4400;
    UsbTestPhy[MTK_MUSB_PLATFORM_PHY_ACR6/4]=0x50100475;
    UsbTestPhy[MTK_MUSB_PLATFORM_PHY_DTM0/4]=0x02000000;
    UsbTestPhy[MTK_MUSB_PLATFORM_PHY_DTM1/4]=0x00003f2d;
    UsbTestRegisters[USB_DEVCTL_REGISTER]=0x3d;
    CHECK(UsbD0Entry(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_SUCCESS && D->Online &&
          UsbTestCoreInitCalls==1 && !UsbTestCoreAdoptCalls && D->TypecCc==Route);
    CHECK(!UsbTestAcpiCalls && !UsbTestTypecCalls && !UsbTestRouteCalls && !UsbTestTcpc.Open);
    UsbTestStartPortInterrupt(WdfPowerDeviceD3);
    if(Route==1) {
      // Keep the lease and recover from a real VBUS/CC loss using its sample.
      D->Core.PortStatus=MUSB_PORT_CONNECTION|MUSB_PORT_ENABLE|MUSB_PORT_POWER;
      UsbTestHost.Sample&=~MTK_MUSB_PLATFORM_HUSB311_VBUS_PRESENT;
      UsbTestClock+=USB_TYPEC_POLL_US;
      UsbWork(TEST_WORKER);
      CHECK(D->WaitingForVbus && D->Core.State==MUSB_HOST_STATE_HALTED && !UsbTestHost.Releases);
      UsbTestHost.Sample|=MTK_MUSB_PLATFORM_HUSB311_VBUS_PRESENT;
      UsbTestClock+=USB_TYPEC_POLL_US;
      UsbWork(TEST_WORKER);
      CHECK(!D->WaitingForVbus && D->Core.State==MUSB_HOST_STATE_OPERATIONAL &&
            UsbTestFifoCalls && !UsbTestAcpiCalls && !UsbTestRouteCalls && !UsbTestTypecCalls);
    }
    UsbTestStopPortInterrupt(WdfPowerDeviceD3);
    // Route 2 hibernates here: UCX hears once that the controller state is gone.
    if(Route==2) UsbTestPowerAction=PowerActionHibernate;
    CHECK(UsbD0Exit(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_SUCCESS && UsbTestHost.Releases==1 &&
          UsbTestHost.Clean && !D->HostLease.Token && UsbTestHost.Refs==1);
    CHECK(D->HardwareLost==(Route==2) && !UsbTestStateLostCalls);
    UsbTestPowerAction=PowerActionNone;
    CHECK(UsbD0Entry(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_SUCCESS && UsbTestHost.Acquires==2 &&
          D->HostLease.Token==2 && !UsbTestCoreAdoptCalls && !UsbTestAcpiCalls);
    CHECK(UsbTestStateLostCalls==(Route==2?1U:0U) && !D->HardwareLost && !UsbTestResetCompleteCalls &&
          !UsbTestRegisters[USB_REG_INTRUSBE] && !D->InterruptUnmasked);
    UsbTestStartPortInterrupt(WdfPowerDeviceD3);
    UsbTestRegisters[USB_REG_L1INTM]=USB_L1_COMMON;
    UsbTestRegisters[USB_REG_INTRUSBE]=USB_PORT_IRQ_MASK;
    UsbTestInterrupt.Pending=1;
    UsbTestIrql=DISPATCH_LEVEL;
    UsbTestHost.Kick(UsbTestHost.Context);
    UsbTestIrql=PASSIVE_LEVEL;
    CHECK(D->Stopping && D->HostRevoked && UsbTestHost.Releases==1 &&
          UsbFrame(TEST_UCX,&Frame)==STATUS_DEVICE_NOT_READY);
    UsbWork(TEST_WORKER);
    CHECK(!UsbTestRegisters[USB_REG_INTRUSBE] && UsbTestHost.Releases==1 && UsbTestInterrupt.Pending);
    /* Revoked while the line is still connected: an enabled group that
     * asserts is masked and claimed, with no DPC. With nothing enabled
     * pending and nothing masked the interrupt is not this line's. */
    *L1Mask=USB_L1_COMMON;*L1Status=USB_L1_COMMON;
    CHECK(UsbTestRunPortIsr() && !*L1Mask && UsbTestInterrupt.Pending);
    Writes=UsbTestMmioWrites;
    CHECK(!UsbTestRunPortIsr() && UsbTestMmioWrites==Writes);
    *L1Status=0;
    UsbTestStopPortInterrupt(WdfPowerDeviceD3Final);
    CHECK(UsbD0Exit(TEST_DEVICE,WdfPowerDeviceD3Final)==STATUS_SUCCESS && UsbTestHost.Releases==2 &&
          UsbTestHost.Clean && !UsbTestHost.Token);
    UsbTestPnpRelease();
    CHECK(!UsbTestHost.Refs && UsbTestHost.Releases==2 && !UsbTestAcpiCalls);
  }

  // A failed D0 start never received an interrupt, but must still yield
  // the parent's lease through ReleaseHardware after draining.
  UsbTestInitController();
  D->UrsHost=TRUE;UsbTestUrsResources(FALSE);
  CHECK(UsbPrepare(TEST_DEVICE,TEST_RAW_RESOURCES,TEST_TRANSLATED_RESOURCES)==STATUS_SUCCESS);
  UsbTestHost.ReadStatus=STATUS_DEVICE_NOT_READY;
  CHECK(UsbD0Entry(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_DEVICE_NOT_READY &&
        D->HostLease.Token && D->HostRevoked && !UsbTestTakeOverCalls && !UsbTestMmioReads);
  UsbTestPnpRelease();
  CHECK(UsbTestHost.Releases==1 && !UsbTestHost.Refs && !UsbTestHost.Token);
}

static VOID UsbTestHandoffPowerPathValidation(VOID) {
  static CONST struct { ULONG Revision,Flags,Path; BOOLEAN Valid; } Cases[]={
    {USB_HANDOFF_REVISION_LEGACY,USB_HANDOFF_FLAGS_TYPEC_SOURCE,USB_HANDOFF_PATH_LEGACY,TRUE},
    {USB_HANDOFF_REVISION_POWER_PATH,USB_HANDOFF_FLAGS_TYPEC_SOURCE,USB_HANDOFF_PATH_TYPEC_SOURCE,TRUE},
    {USB_HANDOFF_REVISION_POWER_PATH,USB_HANDOFF_FLAGS_TYPEC_SOURCE,USB_HANDOFF_PATH_TYPEC_ONLY,TRUE},
    {USB_HANDOFF_REVISION_POWER_PATH,USB_HANDOFF_FLAGS_ID_LOW_HUB_POWER,USB_HANDOFF_PATH_ID_LOW_HUB_POWER,TRUE},
    {USB_HANDOFF_REVISION_LEGACY,USB_HANDOFF_FLAGS_ID_LOW_HUB_POWER,USB_HANDOFF_PATH_ID_LOW_HUB_POWER,FALSE},
    {USB_HANDOFF_REVISION_LEGACY,USB_HANDOFF_FLAGS_TYPEC_SOURCE,USB_HANDOFF_PATH_TYPEC_SOURCE,FALSE},
    {USB_HANDOFF_REVISION_POWER_PATH,USB_HANDOFF_FLAGS_COMMON,USB_HANDOFF_PATH_ID_LOW_HUB_POWER,FALSE},
    {USB_HANDOFF_REVISION_POWER_PATH,0xffU,USB_HANDOFF_PATH_ID_LOW_HUB_POWER,FALSE},
    {USB_HANDOFF_REVISION_POWER_PATH,USB_HANDOFF_FLAGS_TYPEC_SOURCE,USB_HANDOFF_PATH_LEGACY,FALSE},
    {USB_HANDOFF_REVISION_POWER_PATH,USB_HANDOFF_FLAGS_TYPEC_SOURCE,USB_HANDOFF_PATH_ID_LOW_HUB_POWER,FALSE},
    {USB_HANDOFF_REVISION_POWER_PATH,USB_HANDOFF_FLAGS_COMMON,USB_HANDOFF_PATH_TYPEC_ONLY,FALSE},
    {USB_HANDOFF_REVISION_POWER_PATH,USB_HANDOFF_FLAGS_ID_LOW_HUB_POWER,USB_HANDOFF_PATH_TYPEC_SOURCE,FALSE},
    {USB_HANDOFF_REVISION_POWER_PATH,USB_HANDOFF_FLAGS_ID_LOW_HUB_POWER,3U,FALSE},
    {USB_HANDOFF_REVISION_POWER_PATH,USB_HANDOFF_FLAGS_TYPEC_SOURCE|0x100U,USB_HANDOFF_PATH_TYPEC_SOURCE,FALSE},
    {3U,USB_HANDOFF_FLAGS_TYPEC_SOURCE,USB_HANDOFF_PATH_TYPEC_SOURCE,FALSE}
  };
  for(ULONG I=0;I<ARRAYSIZE(Cases);I++) {
    USB_HANDOFF_STATE State={0xaaaaaaaaU,0xffffU,0xffffU};
    UsbTestInitController();UsbTestFillHandoff();UsbTestController.Handoff=UsbTestHandoff;
    UsbTestHandoff[1]=Cases[I].Revision;UsbTestHandoff[2]=Cases[I].Flags;UsbTestHandoff[15]=Cases[I].Path;
    CHECK(UsbValidHandoff(&UsbTestController,&State)==Cases[I].Valid);
    CHECK(State.Flags==(Cases[I].Valid?Cases[I].Flags:0U));
    CHECK(State.PortStatus==(Cases[I].Valid?MUSB_PORT_POWER:0U)&&State.PortChange==0U);
    CHECK(UsbTestMmioWrites==0);
  }
}
static VOID UsbTestResourcesAndD0Gate(VOID) {
  NTSTATUS S;UsbTestInitController();UsbTestFillResources();
  UsbTestRaw[0].u.Memory.Start.QuadPart++;
  S=UsbPrepare(TEST_DEVICE,TEST_RAW_RESOURCES,TEST_TRANSLATED_RESOURCES);
  CHECK(S==STATUS_DEVICE_CONFIGURATION_ERROR&&UsbTestMapCalls==0&&UsbTestMmioWrites==0);
  UsbTestInitController();UsbTestFillResources();UsbTestTranslated[1].Flags=0;
  CHECK(UsbPrepare(TEST_DEVICE,TEST_RAW_RESOURCES,TEST_TRANSLATED_RESOURCES)==STATUS_DEVICE_CONFIGURATION_ERROR&&UsbTestMapCalls==0);
  UsbTestInitController();UsbTestFillResources();UsbTestRaw[2].u.Interrupt.Vector++;
  CHECK(UsbPrepare(TEST_DEVICE,TEST_RAW_RESOURCES,TEST_TRANSLATED_RESOURCES)==STATUS_DEVICE_CONFIGURATION_ERROR&&UsbTestMapCalls==0);
  UsbTestInitController();UsbTestFillResources();UsbTestRawCount--;
  CHECK(UsbPrepare(TEST_DEVICE,TEST_RAW_RESOURCES,TEST_TRANSLATED_RESOURCES)==STATUS_DEVICE_CONFIGURATION_ERROR&&UsbTestMapCalls==0);

  UsbTestInitController();UsbTestFillResources();UsbTestMapFailAt=2;
  S=UsbPrepare(TEST_DEVICE,TEST_RAW_RESOURCES,TEST_TRANSLATED_RESOURCES);
  CHECK(S==STATUS_INSUFFICIENT_RESOURCES&&UsbTestMapCalls==2&&UsbTestUnmapCalls==1);
  CHECK(UsbTestController.Registers==NULL&&UsbTestController.Handoff==NULL&&!UsbTestController.Prepared);

  UsbTestInitController();UsbTestFillResources();
  UsbTestTranslated[2].u.Interrupt.Vector=0x90;
  CHECK(UsbPrepare(TEST_DEVICE,TEST_RAW_RESOURCES,TEST_TRANSLATED_RESOURCES)==STATUS_SUCCESS);
  CHECK(UsbTestController.Prepared&&UsbTestController.Registers==UsbTestRegisters&&UsbTestController.Handoff==UsbTestHandoff);
  // No record and no live clock: the controller may be unpowered. No MMIO.
  UsbTestClockIdentity=0;
  CHECK(UsbD0Entry(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_DEVICE_NOT_READY);
  CHECK(UsbTestTakeOverCalls==0&&UsbTestCoreInitCalls==0&&UsbTestMmioWrites==0);
  UsbTestFillHandoff();
  UsbTestTakeOverResult=MtkMusbPlatformIoError;UsbTestRegisters[0x60]=0x1d;
  CHECK(UsbD0Entry(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_DEVICE_NOT_READY);
  CHECK(UsbTestTakeOverCalls==1&&UsbTestCoreInitCalls==0);
  UsbTestTakeOverResult=MtkMusbPlatformSuccess;
  UsbTestExpectedCoreFlags=USB_HANDOFF_FLAGS_ID_LOW_HUB_POWER;
  UsbTestHandoff[1]=USB_HANDOFF_REVISION_POWER_PATH;
  UsbTestHandoff[2]=UsbTestExpectedCoreFlags;
  UsbTestHandoff[15]=USB_HANDOFF_PATH_ID_LOW_HUB_POWER;
  /* Firmware can leave the endpoints busy and the FIFO layout unknown, and the
   * sideband clock, route and Type-C readers can all fail. */
  UsbTestIdleResult=MtkMusbPlatformQuiescenceFailed;
  UsbTestFifoResult=MtkMusbPlatformProfileMismatch;
  UsbTestClockStatus=STATUS_IO_TIMEOUT;UsbTestRouteStatus=STATUS_IO_TIMEOUT;
  UsbTestTypecStatus=STATUS_IO_TIMEOUT;
  CHECK(UsbD0Entry(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_SUCCESS);
  CHECK(UsbTestTakeOverCalls==2&&UsbTestCoreInitCalls==1&&UsbTestCoreAdoptCalls==1&&UsbTestCoreStateCalls==1);
  CHECK(UsbTestController.Core.PortStatus==MUSB_PORT_POWER&&UsbTestController.Core.PortChangeStatus==0);
  CHECK(UsbTestController.Online&&!UsbTestController.Stopping&&UsbTestController.SeenD0);
  CHECK(UsbTestQueueStarts==2&&UsbTestTimerStarts==1);
  UsbTestCheckStartReferencesDrained();
  CHECK(UsbD0Exit(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_SUCCESS);
  UsbTestCheckStartReferencesDrained();
  CHECK(!UsbTestController.Online&&UsbTestController.Stopping);
  CHECK(UsbTestCoreStateCalls==2&&UsbTestController.Core.State==MUSB_HOST_STATE_HALTED);
  CHECK(UsbTestWorkFlushes==1&&UsbTestTimerStops==1&&UsbTestDpcFlushes==1);
}
static VOID UsbTestDemandTimer(VOID) {
  USB_CONTROLLER *D=&UsbTestController;
  USB_ENDPOINT *E=&UsbTestEndpoint;
  ULONGLONG Now=500000;
  ULONG Writes;
  UsbTestInitController();
  UsbWork(TEST_WORKER);
  CHECK(UsbTestTimerDue==-(LONGLONG)USB_TYPEC_POLL_US*10);
  Writes=UsbTestDiagWrites;
  for(ULONG I=0;I<600;I++) {
    UsbTestClock+=USB_TYPEC_POLL_US;
    UsbTimer(TEST_TIMER);
    UsbWork(TEST_WORKER);
    CHECK(UsbTestTimerDue==-(LONGLONG)USB_TYPEC_POLL_US*10);
  }
  CHECK(UsbTestDiagWrites==Writes && D->Published.Works==601);
  D->IsrHoldoffUntil=Now+USB_ISR_HOLDOFF_US;
  CHECK(UsbServiceDelayLocked(D,Now)==USB_ISR_HOLDOFF_US);
  D->TypecProbe=TRUE;D->NextVbusProbe=Now+7000;
  CHECK(UsbServiceDelayLocked(D,Now)==7000);
  D->SessionRestart=TRUE;D->SessionDeadline=Now+2000;
  CHECK(UsbServiceDelayLocked(D,Now)==2000);
  D->SessionRestart=FALSE;D->TypecProbe=FALSE;D->IsrHoldoffUntil=0;
  D->ColdStartPending=TRUE;
  CHECK(UsbServiceDelayLocked(D,Now)==USB_SERVICE_US);
  D->ColdStartPending=FALSE;
  UsbTestInitEndpoint(USB_ENDPOINT_TYPE_INTERRUPT,0x81,8,8);
  InsertTailList(&D->Endpoints,&E->Link);D->EndpointCount=1;E->Inflight=1;
  {
    static USB_ENDPOINT Idle[USB_EP_BUDGET];
    for(ULONG I=0;I<USB_EP_BUDGET;I++) InsertHeadList(&D->Endpoints,&Idle[I].Link);
    E->Inflight=0;
    CHECK(UsbServiceDelayLocked(D,Now)==USB_TYPEC_POLL_US);
    E->Inflight=1;
    CHECK(UsbServiceDelayLocked(D,Now)==USB_SERVICE_US);
    for(ULONG I=0;I<USB_EP_BUDGET;I++) RemoveEntryList(&Idle[I].Link);
  }
  E->Pipe=2;
  CHECK(UsbServiceDelayLocked(D,Now)==8000);
  E->Pipe=0;E->NextPoll=Now+4500;
  CHECK(UsbServiceDelayLocked(D,Now)==4500);
  E->Type=USB_ENDPOINT_TYPE_BULK;
  CHECK(UsbServiceDelayLocked(D,Now)==USB_SERVICE_US);
  E->Type=USB_ENDPOINT_TYPE_ISOCHRONOUS;
  CHECK(UsbServiceDelayLocked(D,Now)==USB_SERVICE_US);
  D->Core.PortStatus|=MUSB_PORT_SUSPEND;
  CHECK(UsbServiceDelayLocked(D,Now)==USB_TYPEC_POLL_US);
  D->Core.PortStatus=0;E->Completing=1;
  CHECK(UsbServiceDelayLocked(D,Now)==USB_TYPEC_POLL_US);
  D->WorkerThread=PsGetCurrentThread();D->WorkerScheduled=TRUE;
  UsbScheduleLocked(D);
  CHECK(UsbServiceDelayLocked(D,Now)==USB_SERVICE_US);
  D->Stopping=1;
  CHECK(!UsbServiceDelayLocked(D,Now));
  D->Stopping=0;D->LeavingD0=TRUE;
  CHECK(!UsbServiceDelayLocked(D,Now));
  D->LeavingD0=FALSE;D->HostRevoked=TRUE;
  CHECK(!UsbServiceDelayLocked(D,Now));
  UsbTestInitController();
  UsbTcDiag(D);
  Writes=UsbTestDiagWrites;D->Tc.Probes++;D->TcStepPeakUs+=1000;
  UsbTestClock+=USB_DIAG_WINDOW_US;
  UsbTcDiag(D);
  CHECK(UsbTestDiagWrites==Writes);
  D->Tc.Faults++;UsbTcDiag(D);
  CHECK(UsbTestDiagWrites>Writes);
}

static VOID UsbTestWorkSerialization(VOID) {
  UsbTestInitController();
  UsbTestReenterWorker=TRUE;

  UsbTimer(TEST_TIMER);
  UsbTimer(TEST_TIMER);
  CHECK(UsbTestWorkEnqueues==1);
  UsbWork(TEST_WORKER);
  CHECK(UsbTestPortCalls==1&&UsbTestWorkEnqueues==1);
  CHECK(UsbTestReentrantD0ExitStatus==STATUS_DEVICE_BUSY);
  CHECK(UsbTestController.Online&&!UsbTestController.Stopping&&UsbTestWorkFlushes==0);

  UsbTimer(TEST_TIMER);
  CHECK(UsbTestWorkEnqueues==2);
  CHECK(UsbD0Exit(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_SUCCESS);
  UsbWork(TEST_WORKER);
  UsbTimer(TEST_TIMER);
  CHECK(UsbTestPortCalls==1&&UsbTestWorkEnqueues==2&&UsbTestWorkFlushes==1);
}

static VOID UsbTestFrameAdmission(VOID) {
  ULONG Frame=0;
  UsbTestInitController();
  UsbTestController.Registers=UsbTestRegisters;
  UsbTestRegisters[0x0c]=0x23;
  UsbTestRegisters[0x0d]=0xf9;
  CHECK(UsbFrame(TEST_UCX,&Frame)==STATUS_SUCCESS&&Frame==0x123);
  CHECK(UsbTestMmioReads==1&&!UsbTestEndpointLockHeld);

  Frame=0;
  UsbTestController.Stopping=1;
  CHECK(UsbFrame(TEST_UCX,&Frame)==STATUS_DEVICE_NOT_READY&&Frame==0);
  UsbTestController.Stopping=0;
  UsbTestController.Online=0;
  CHECK(UsbFrame(TEST_UCX,&Frame)==STATUS_DEVICE_NOT_READY&&Frame==0);
  CHECK(UsbTestMmioReads==1&&!UsbTestEndpointLockHeld);
}

static VOID UsbTestPhyResourcesAndState(VOID) {
  static const ULONG Values[]={0x009c4400,0x50100475,0x02000000,0x00003f2d};
  static const ULONG Offsets[]={
    MTK_MUSB_PLATFORM_PHY_ACR1,MTK_MUSB_PLATFORM_PHY_ACR6,
    MTK_MUSB_PLATFORM_PHY_DTM0,MTK_MUSB_PLATFORM_PHY_DTM1
  };

  UsbTestInitController();UsbTestFillResources();
  UsbTestRawCount=UsbTestTranslatedCount=4;
  UsbTestRaw[3]=UsbTestTranslated[3]=UsbTestRaw[2];
  UsbTestRaw[2].Type=UsbTestTranslated[2].Type=CmResourceTypeMemory;
  UsbTestRaw[2].u.Memory.Start.QuadPart=UsbTestTranslated[2].u.Memory.Start.QuadPart=MTK_MUSB_PLATFORM_PHY_BASE;
  UsbTestRaw[2].u.Memory.Length=UsbTestTranslated[2].u.Memory.Length=MTK_MUSB_PLATFORM_PHY_BYTES;
  CHECK(UsbPrepare(TEST_DEVICE,TEST_RAW_RESOURCES,TEST_TRANSLATED_RESOURCES)==STATUS_DEVICE_CONFIGURATION_ERROR);
  UsbTestTranslated[2].Flags=CM_RESOURCE_MEMORY_READ_ONLY;
  ++UsbTestTranslated[2].u.Memory.Start.QuadPart;
  CHECK(UsbPrepare(TEST_DEVICE,TEST_RAW_RESOURCES,TEST_TRANSLATED_RESOURCES)==STATUS_DEVICE_CONFIGURATION_ERROR);
  --UsbTestTranslated[2].u.Memory.Start.QuadPart;
  CHECK(UsbTestMapCalls==0);

  UsbTestMapFailAt=3;
  CHECK(UsbPrepare(TEST_DEVICE,TEST_RAW_RESOURCES,TEST_TRANSLATED_RESOURCES)==STATUS_INSUFFICIENT_RESOURCES);
  CHECK(UsbTestUnmapCalls==2&&!UsbTestController.Registers&&!UsbTestController.Handoff&&!UsbTestController.Phy);
  UsbTestMapFailAt=0;
  CHECK(UsbPrepare(TEST_DEVICE,TEST_RAW_RESOURCES,TEST_TRANSLATED_RESOURCES)==STATUS_SUCCESS);
  CHECK(UsbTestController.Phy==(PUCHAR)UsbTestPhy);

  UsbTestFillHandoff();UsbTestRegisters[0x60]=0x1d;
  for(ULONG I=0;I<ARRAYSIZE(Values);++I) UsbTestPhy[Offsets[I]/sizeof(ULONG)]=Values[I];
  {
    ULONG Reads=UsbTestMmioReads;
    UsbTestHandoff[0]=0;UsbTestClockIdentity=0;
    CHECK(UsbD0Entry(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_DEVICE_NOT_READY);
    CHECK(UsbTestTakeOverCalls==0&&UsbTestMmioWrites==0&&UsbTestMmioReads>Reads);
    UsbTestHandoff[0]=1;
    CHECK(!UsbTestController.Online&&UsbTestIdleCalls==0&&UsbTestCoreInitCalls==0);
    UsbTestClockStatus=STATUS_SUCCESS;UsbTestClockIdentity=199682;
  }
  UsbTestFillHandoff();
  CHECK(UsbD0Entry(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_SUCCESS);
  CHECK(UsbTestCoreInitCalls==1&&UsbTestCoreAdoptCalls==1&&UsbTestTakeOverCalls==1);
  CHECK(UsbD0Exit(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_SUCCESS);
  CHECK(UsbRelease(TEST_DEVICE,TEST_TRANSLATED_RESOURCES)==STATUS_SUCCESS);
  CHECK(UsbTestUnmapCalls==5&&!UsbTestController.Phy&&!UsbTestController.Prepared);
}

static VOID UsbTestRetainedPower(VOID) {
  static const struct {
    WDF_POWER_DEVICE_STATE Target, Previous;
    NTSTATUS Result;
  } Cases[]={
    {WdfPowerDeviceD3,WdfPowerDeviceD3,STATUS_SUCCESS},
    {WdfPowerDeviceD1,WdfPowerDeviceD1,STATUS_SUCCESS},
    {WdfPowerDeviceD2,WdfPowerDeviceD2,STATUS_SUCCESS},
    {WdfPowerDeviceD3,WdfPowerDeviceD3,STATUS_DEVICE_NOT_READY}, // clock gone
    {WdfPowerDeviceD3,WdfPowerDeviceD3,STATUS_DEVICE_NOT_READY}, // changed parent
    {WdfPowerDeviceD3,WdfPowerDeviceD3,STATUS_DEVICE_NOT_READY}, // clock timeout
    {WdfPowerDeviceD3,WdfPowerDeviceD3,STATUS_DEVICE_NOT_READY}, // role became peripheral
    {WdfPowerDeviceD3,WdfPowerDeviceD3,STATUS_DEVICE_NOT_READY}, // PHY lost
    {WdfPowerDeviceD3,WdfPowerDeviceD3,STATUS_DEVICE_NOT_READY}, // controller held in reset
    {WdfPowerDeviceD3,WdfPowerDeviceD3,STATUS_DEVICE_NOT_READY}, // reset FIFO geometry
    {WdfPowerDeviceD3,WdfPowerDeviceD3,STATUS_DEVICE_NOT_READY}, // owned DMA/FIFO not idle
    {WdfPowerDeviceD3,WdfPowerDeviceD3,STATUS_DEVICE_NOT_READY}, // port poll failure
    {WdfPowerDeviceD3,WdfPowerDeviceD3,STATUS_DEVICE_NOT_READY}, // core not operational
    {WdfPowerDeviceD3,WdfPowerDeviceD2,STATUS_NOT_SUPPORTED},
    {WdfPowerDeviceD3Final,WdfPowerDeviceD3Final,STATUS_NOT_SUPPORTED},
    {WdfPowerDeviceD3,WdfPowerDeviceD3,STATUS_NOT_SUPPORTED}, // older DSDT
    {WdfPowerDeviceD3,WdfPowerDeviceD3,STATUS_NOT_SUPPORTED}, // UCX reported controller failed
    {WdfPowerDeviceD3,WdfPowerDeviceD3,STATUS_DEVICE_NOT_READY}, // unmapped
    {WdfPowerDeviceD3,WdfPowerDeviceD3,STATUS_NOT_SUPPORTED}, // no PHY resource
    {WdfPowerDeviceD3,WdfPowerDeviceD3,STATUS_SUCCESS}, // rebuild a lost FIFO layout
    {WdfPowerDeviceD3,WdfPowerDeviceD3,STATUS_DEVICE_NOT_READY}, // FIFO loss with active DMA
    {WdfPowerDeviceD3,WdfPowerDeviceD3,STATUS_DEVICE_NOT_READY}, // role lost during FIFO check
  };
  for(ULONG I=0;I<ARRAYSIZE(Cases);++I) {
    ULONG Reads,ClockCalls,Starts;
    UsbTestInitController();UsbTestFillResources();
    CHECK(UsbPrepare(TEST_DEVICE,TEST_RAW_RESOURCES,TEST_TRANSLATED_RESOURCES)==STATUS_SUCCESS);
    if(I!=18) {
      UsbTestController.Phy=(PUCHAR)UsbTestPhy;
      UsbTestController.PhyBytes=MTK_MUSB_PLATFORM_PHY_BYTES;
    }
    UsbTestPhy[MTK_MUSB_PLATFORM_PHY_ACR1/4]=0x009c4400;
    UsbTestPhy[MTK_MUSB_PLATFORM_PHY_ACR6/4]=0x50100475;
    UsbTestPhy[MTK_MUSB_PLATFORM_PHY_DTM0/4]=0x02000000;
    UsbTestPhy[MTK_MUSB_PLATFORM_PHY_DTM1/4]=0x00003f2d;
    UsbTestFillHandoff();UsbTestRegisters[0x60]=0x3d;
    UsbTestHandoff[12]=UsbTestExpectedAdoptStatus=MUSB_PORT_POWER|MUSB_PORT_ENABLE|MUSB_PORT_CONNECTION;
    UsbTestClockIdentity=199682;
    CHECK(UsbD0Entry(TEST_DEVICE,WdfPowerDeviceD3Final)==STATUS_SUCCESS);
    if(I==15)UsbTestClockIdentity=0;
    CHECK(UsbD0Exit(TEST_DEVICE,Cases[I].Target)==STATUS_SUCCESS);
    CHECK(!UsbTestController.Online&&UsbTestController.Stopping);
    CHECK(UsbTestQueuePurges==2&&UsbTestTimerStops==1);
    UsbTestHandoff[0]=0; // Runtime resume must not re-read the boot-only record.
    switch(I) {
      case 3: UsbTestClockIdentity=0;break;
      case 4: UsbTestClockIdentity++;break;
      case 5: UsbTestClockStatus=STATUS_IO_TIMEOUT;break;
      case 6: UsbTestRegisters[0x60]=0x99;break;
      case 7: UsbTestPhy[MTK_MUSB_PLATFORM_PHY_DTM1/4]^=0x200;break;
      case 8: UsbTestRegisters[1]=0x08;break;
      case 9: UsbTestFifoResult=MtkMusbPlatformProfileMismatch;break;
      case 10: UsbTestIdleResult=MtkMusbPlatformQuiescenceFailed;break;
      case 11: UsbTestCoreResult=MusbTimeout;break;
      case 12: UsbTestCoreStateResult=MusbTimeout;break;
      case 16: UsbControllerReset(TEST_UCX);break;
      case 17: CHECK(UsbRelease(TEST_DEVICE,TEST_TRANSLATED_RESOURCES)==STATUS_SUCCESS);break;
      case 19: UsbTestFifoResult=MtkMusbPlatformProfileMismatch;
        UsbTestFifoRestoreResult=MtkMusbPlatformSuccess;break;
      case 20: UsbTestFifoResult=MtkMusbPlatformProfileMismatch;
        UsbTestIdleResult=MtkMusbPlatformQuiescenceFailed;break;
      case 21: UsbTestFifoResult=MtkMusbPlatformProfileMismatch;
        UsbTestDevctlAfterFifo=0x99;break;
    }
    Reads=UsbTestMmioReads;ClockCalls=UsbTestClockCalls;Starts=UsbTestQueueStarts;
    CHECK(UsbD0Entry(TEST_DEVICE,Cases[I].Previous)==Cases[I].Result);
    CHECK(UsbTestCoreInitCalls==1&&UsbTestCoreAdoptCalls==1&&UsbTestAcpiCalls==0);
    if(I>=3&&I<=5)CHECK(UsbTestMmioReads==Reads&&UsbTestClockCalls==ClockCalls+1);
    if(I>=13&&I<=18)CHECK(UsbTestMmioReads==Reads&&UsbTestClockCalls==ClockCalls);
    CHECK(UsbTestGateCalls==(I==3?1U:0U));
    CHECK(UsbTestFifoRestores==((I==9||I==19)?1U:0U));
    if(NT_SUCCESS(Cases[I].Result)) {
      CHECK(UsbTestController.Online&&!UsbTestController.Stopping);
      CHECK(UsbTestQueueStarts==Starts+2&&UsbTestTimerStarts==2);
      CHECK(UsbTestPortCalls==1&&UsbTestAckCalls==1&&UsbTestControllerFailed==0);
      CHECK(UsbTestController.Core.PortStatus==UsbTestExpectedAdoptStatus);
      UsbTestFifoResult=MtkMusbPlatformSuccess;
      CHECK(UsbD0Exit(TEST_DEVICE,Cases[I].Target)==STATUS_SUCCESS);
      CHECK(UsbD0Entry(TEST_DEVICE,Cases[I].Previous)==STATUS_SUCCESS);
      CHECK(UsbTestCoreInitCalls==1&&UsbTestCoreAdoptCalls==1&&UsbTestAckCalls==2);
    } else {
      CHECK(!UsbTestController.Online&&UsbTestController.Stopping);
      CHECK(UsbTestQueueStarts==Starts&&UsbTestTimerStarts==1);
      CHECK(UsbTestControllerFailed==(I==16?2:1));
      CHECK(UsbTestAckCalls==((I>=9&&I<=12)||I==20?1U:0U));
    }
    UsbTestCheckStartReferencesDrained();
  }
}

static void UsbTestResumePortRequest(ULONG Index,UCHAR Type,UCHAR Code,UCHAR Feature,
                                    UCHAR *Data,ULONG Bytes,NTSTATUS Result) {
  URB Urb={0};
  WDFREQUEST Request;
  TEST_REQUEST_SLOT *Slot;
  Urb.UrbHeader.Function=URB_FUNCTION_CONTROL_TRANSFER_EX;
  Urb.UrbHeader.Length=sizeof(struct _URB_CONTROL_TRANSFER_EX);
  Urb.UrbControlTransferEx.TransferBuffer=Data;
  Urb.UrbControlTransferEx.TransferBufferLength=Bytes;
  Urb.UrbControlTransferEx.SetupPacket[0]=Type;
  Urb.UrbControlTransferEx.SetupPacket[1]=Code;
  Urb.UrbControlTransferEx.SetupPacket[2]=Feature;
  Urb.UrbControlTransferEx.SetupPacket[4]=1;
  Urb.UrbControlTransferEx.SetupPacket[6]=(UCHAR)Bytes;
  Request=UsbTestNewRequest(Index,&Urb);
  UsbRootControl(TEST_ROOTHUB,Request);
  UsbWork(TEST_WORKER);UsbTestRunDpc();
  Slot=UsbTestFindRequest(Request);
  CHECK(Slot->CompletionCount==1 && Slot->CompletionStatus==Result);
}


static void UsbTestVbusBulkRequest(ULONG Index,NTSTATUS Result) {
  URB Urb={0};
  UCHAR Data[4]={0};
  WDFREQUEST Request;
  TEST_REQUEST_SLOT *Slot;
  ULONG Calls=UsbTestDataCalls;
  Urb.UrbHeader.Function=URB_FUNCTION_BULK_OR_INTERRUPT_TRANSFER;
  Urb.UrbHeader.Length=sizeof(struct _URB_BULK_OR_INTERRUPT_TRANSFER);
  Urb.UrbBulkOrInterruptTransfer.TransferBuffer=Data;
  Urb.UrbBulkOrInterruptTransfer.TransferBufferLength=sizeof(Data);
  UsbTestExpectedEndpointAddress=0x01;UsbTestExpectedTransferLength=sizeof(Data);UsbTestExpectedTimeout=USB_DATA_OUT_SLICE_MS;
  UsbTestCoreDone=sizeof(Data);
  Request=UsbTestNewRequest(Index,&Urb);
  UsbSubmit(UsbTestEndpoint.Incoming,Request,0,0,IOCTL_INTERNAL_USB_SUBMIT_URB);
  UsbWork(TEST_WORKER);UsbTestRunDpc();
  Slot=UsbTestFindRequest(Request);
  CHECK(Slot->CompletionCount==1 && Slot->CompletionStatus==Result);
  if(!UsbTestUseRealCoreData) CHECK(UsbTestDataCalls==Calls+(Result==STATUS_SUCCESS));
}




static void UsbTestAddTcpcResource(void) {
  CM_PARTIAL_RESOURCE_DESCRIPTOR Connection={0};
  Connection.Type=CmResourceTypeConnection;
  Connection.u.Connection.Class=CM_RESOURCE_CONNECTION_CLASS_SERIAL;
  Connection.u.Connection.Type=CM_RESOURCE_CONNECTION_TYPE_SERIAL_I2C;
  Connection.u.Connection.IdHighPart=0x01234567;
  Connection.u.Connection.IdLowPart=0x89abcdef;
  UsbTestRaw[UsbTestRawCount++]=Connection;
  UsbTestTranslated[UsbTestTranslatedCount++]=Connection;
}






static void UsbTestRetainedVbusLoss(void) {
  for(ULONG Case=0;Case<7;++Case) {
    USB_CONTROLLER *D=&UsbTestController;
    UCHAR Data[4]={0};
    ULONG Frame=0x11223344, Writes, Changes;
    UsbTestInitController();UsbTestFillResources();
    CHECK(UsbPrepare(TEST_DEVICE,TEST_RAW_RESOURCES,TEST_TRANSLATED_RESOURCES)==STATUS_SUCCESS);
    D->Phy=(PUCHAR)UsbTestPhy;D->PhyBytes=MTK_MUSB_PLATFORM_PHY_BYTES;
    UsbTestPhy[MTK_MUSB_PLATFORM_PHY_ACR1/4]=0x009c4400;
    UsbTestPhy[MTK_MUSB_PLATFORM_PHY_ACR6/4]=0x50100475;
    UsbTestPhy[MTK_MUSB_PLATFORM_PHY_DTM0/4]=0x02000000;
    UsbTestPhy[MTK_MUSB_PLATFORM_PHY_DTM1/4]=0x00003f2d;
    UsbTestFillHandoff();
    UsbTestHandoff[12]=UsbTestExpectedAdoptStatus=MUSB_PORT_POWER|MUSB_PORT_ENABLE|MUSB_PORT_CONNECTION;
    UsbTestRegisters[USB_DEVCTL_REGISTER]=0x5d;
    UsbTestRegisters[USB_REG_POWER]=0x21;
    UsbTestUseRealPort=TRUE;
    CHECK(UsbD0Entry(TEST_DEVICE,WdfPowerDeviceD3Final)==STATUS_SUCCESS);
    if(Case==1 || Case==6) {
      UsbTestResumePortRequest(0,0x23,3,MUSB_PORT_FEATURE_SUSPEND,NULL,0,STATUS_SUCCESS);
      UsbTestRegisters[USB_DEVCTL_REGISTER]=0x45;
    }
    if(Case==6) {
      USHORT Status,Change;
      // Poll during D0 before power returns, when SUSPENDM is still asserted.
      CHECK(MusbHostGetPortStatus(&D->Core,0,&Status,&Change)==MusbOk);
      CHECK(!Status && (Change&MUSB_PORT_CHANGE_CONNECTION) && D->Core.PortPowerLost);
      CHECK(UsbTestRegisters[USB_REG_POWER]==0x23);
      UsbTestRegisters[USB_DEVCTL_REGISTER]=0x5d;
    }
    CHECK(UsbD0Exit(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_SUCCESS);
    if(Case==6) {
      CHECK(D->WaitingForVbus && D->ResumeClock);
      CHECK(UsbD0Entry(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_SUCCESS);
      CHECK(D->Online && !D->WaitingForVbus && D->Core.PortPowerLost);
      CHECK(UsbTestRegisters[USB_REG_POWER]==0x21);
      UsbTestResumePortRequest(1,0xa3,0,0,Data,sizeof(Data),STATUS_SUCCESS);
      CHECK(Data[0]==0 && Data[1]==1 && (Data[2]&MUSB_PORT_CHANGE_CONNECTION));
      UsbTestResumePortRequest(2,0x23,1,MUSB_PORT_FEATURE_CHANGE_CONNECTION,NULL,0,STATUS_SUCCESS);
      UsbTestResumePortRequest(3,0x23,3,MUSB_PORT_FEATURE_RESET,NULL,0,STATUS_SUCCESS);
      CHECK((D->Core.PortStatus&MUSB_PORT_ENABLE) && !D->Core.PortPowerLost);
      CHECK(UsbD0Exit(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_SUCCESS);
      continue;
    }
    UsbTestHandoff[0]=0;
    UsbTestRegisters[USB_DEVCTL_REGISTER]=0x45;
    Writes=UsbTestMmioWrites;
    CHECK(UsbD0Entry(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_SUCCESS);
    CHECK(D->WaitingForVbus && D->Online && D->Core.State==MUSB_HOST_STATE_HALTED);
    CHECK(UsbTestControllerFailed==0 && UsbTestAckCalls==0 && UsbTestMmioWrites==Writes);
    CHECK(UsbFrame(TEST_UCX,&Frame)==STATUS_DEVICE_NOT_READY && Frame==0x11223344);
    UsbTestResumePortRequest(1,0xa3,0,0,Data,sizeof(Data),STATUS_SUCCESS);
    CHECK(Data[0]==0 && Data[1]==0 &&
          Data[2]==(MUSB_PORT_CHANGE_CONNECTION|MUSB_PORT_CHANGE_ENABLE) && Data[3]==0);
    CHECK(UsbTestUcxRootChanged==1);
    UsbTestResumePortRequest(2,0x23,3,MUSB_PORT_FEATURE_RESET,NULL,0,STATUS_DEVICE_NOT_READY);
    CHECK(UsbTestMmioWrites==Writes && UsbTestPortFeatureCalls==(Case==1?1:0));
    if(Case==0) {
      USB_ENDPOINT_DESCRIPTOR Desc={0};
      ULONG Reads=UsbTestMmioReads, PollReads;
      UsbWork(TEST_WORKER);UsbTestRunDpc();
      PollReads=UsbTestMmioReads-Reads;
      Reads=UsbTestMmioReads;
      UsbTestResumePortRequest(8,0x23,1,MUSB_PORT_FEATURE_CHANGE_ENABLE,NULL,0,STATUS_SUCCESS);
      CHECK(D->Core.PortChangeStatus==MUSB_PORT_CHANGE_CONNECTION &&
            D->LastPortChange==MUSB_PORT_CHANGE_CONNECTION && UsbTestUcxRootChanged==1);
      CHECK(!UsbTestPortFeatureCalls && UsbTestMmioReads==Reads+PollReads && UsbTestMmioWrites==Writes);
      UsbTestInitEndpoint(USB_ENDPOINT_TYPE_BULK,0x01,64,0);
      Desc.bLength=sizeof(Desc);Desc.bDescriptorType=USB_ENDPOINT_DESCRIPTOR_TYPE;
      Desc.bEndpointAddress=0x01;Desc.bmAttributes=USB_ENDPOINT_TYPE_BULK;Desc.wMaxPacketSize=64;
      CHECK(UsbEndpointAdd(TEST_UCX,TEST_USBDEVICE,&Desc,sizeof(Desc),NULL,
            (PUCXENDPOINT_INIT)(ULONG_PTR)0x900)==STATUS_SUCCESS);
      UsbTestDevice.Address=9;
      UsbEndpointStart(TEST_UCX,TEST_ENDPOINT);
      UsbTestVbusBulkRequest(7,STATUS_DEVICE_NOT_CONNECTED);
      CHECK(UsbTestMmioWrites==Writes);
    }

    if(Case==2) {
      CHECK(UsbD0Exit(TEST_DEVICE,WdfPowerDeviceD2)==STATUS_SUCCESS);
      CHECK(UsbD0Entry(TEST_DEVICE,WdfPowerDeviceD2)==STATUS_SUCCESS);
      CHECK(D->WaitingForVbus && UsbTestMmioWrites==Writes);
      UsbWork(TEST_WORKER);
      CHECK(UsbTestUcxRootChanged==2);
    }
    if(Case==3) {
      CHECK(UsbRelease(TEST_DEVICE,TEST_TRANSLATED_RESOURCES)==STATUS_SUCCESS);
      UsbWork(TEST_WORKER);
      CHECK(!D->WaitingForVbus && !D->Online && !D->Prepared && !D->Core.Initialized);
      CHECK(UsbTestMmioWrites==Writes && UsbTestControllerFailed==0);
      continue;
    }
    if(Case>=4) {
      if(Case==4) UsbTestRegisters[USB_DEVCTL_REGISTER]=0x99;
      else {
        UsbTestRegisters[USB_DEVCTL_REGISTER]=0x5d;
        ++UsbTestClockIdentity;
      }
      UsbWork(TEST_WORKER);
      CHECK(UsbTestControllerFailed==1 && !D->Online && !D->WaitingForVbus);
      CHECK(UsbTestMmioWrites==Writes && UsbTestAckCalls==0);
      CHECK(UsbRelease(TEST_DEVICE,TEST_TRANSLATED_RESOURCES)==STATUS_SUCCESS);
      continue;
    }

    Changes=UsbTestUcxRootChanged;
    UsbTestRegisters[USB_DEVCTL_REGISTER]=0x5d;
    UsbWork(TEST_WORKER);
    CHECK(D->Online && !D->WaitingForVbus && D->Core.State==MUSB_HOST_STATE_OPERATIONAL);
    CHECK(UsbTestAckCalls==1 && UsbTestUcxRootChanged==Changes && UsbTestControllerFailed==0);
    CHECK(UsbTestRegisters[USB_REG_POWER]==0x21 && UsbTestMmioWrites==Writes+(Case==1));
    UsbTestResumePortRequest(3,0xa3,0,0,Data,sizeof(Data),STATUS_SUCCESS);
    CHECK(Data[0]==0 && Data[1]==1 && (Data[2]&MUSB_PORT_CHANGE_CONNECTION));
    UsbTestResumePortRequest(4,0x23,1,MUSB_PORT_FEATURE_CHANGE_CONNECTION,NULL,0,STATUS_SUCCESS);
    CHECK(UsbTestUcxRootChanged==Changes+1);
    UsbTestResumePortRequest(5,0xa3,0,0,Data,sizeof(Data),STATUS_SUCCESS);
    CHECK(Data[0]==MUSB_PORT_CONNECTION && Data[1]==1 && D->Core.PortPowerLost);
    if(Case==0) UsbTestVbusBulkRequest(8,STATUS_DEVICE_NOT_CONNECTED);
    UsbTestResumePortRequest(6,0x23,3,MUSB_PORT_FEATURE_RESET,NULL,0,STATUS_SUCCESS);
    CHECK((D->Core.PortStatus&MUSB_PORT_ENABLE) && !D->Core.PortPowerLost);
    if(Case==0) UsbTestVbusBulkRequest(9,STATUS_SUCCESS);
    CHECK(UsbTestRegisters[USB_DEVCTL_REGISTER]==0x5d);
    CHECK(UsbD0Exit(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_SUCCESS);
  }
}

static VOID UsbTestPortInterruptLifecycle(VOID) {
  USB_CONTROLLER *D=&UsbTestController;
  PULONG L1Status=(PULONG)(UsbTestRegisters+0xa0);
  PULONG L1Mask=(PULONG)(UsbTestRegisters+0xa4);
  ULONG Enqueues,Reads,Value;

  UsbTestInitController();UsbTestFillResources();
  UsbTestInterrupt.CreateStatus=STATUS_INSUFFICIENT_RESOURCES;
  CHECK(UsbPrepare(TEST_DEVICE,TEST_RAW_RESOURCES,TEST_TRANSLATED_RESOURCES)==STATUS_INSUFFICIENT_RESOURCES);
  CHECK(UsbTestInterrupt.Create==1 && !UsbTestInterrupt.Delete && !D->Interrupt &&
        !D->Prepared && !D->Registers && !D->Handoff && UsbTestUnmapCalls==2);
  CHECK(UsbTestDiagValue(L"MtkUsbPrepareStage",&Value) && Value==UsbPrepareInterruptCreate);
  CHECK(UsbTestDiagValue(L"MtkUsbPrepareStatus",&Value) && Value==(ULONG)STATUS_INSUFFICIENT_RESOURCES);

  UsbTestInitController();UsbTestFillResources();
  UsbTestTranslated[2].Flags=CM_RESOURCE_INTERRUPT_LATCHED;
  CHECK(UsbPrepare(TEST_DEVICE,TEST_RAW_RESOURCES,TEST_TRANSLATED_RESOURCES)==STATUS_DEVICE_CONFIGURATION_ERROR);
  CHECK(!UsbTestInterrupt.Create && !UsbTestMapCalls);
  CHECK(UsbTestDiagValue(L"MtkUsbPrepareStage",&Value) && Value==UsbPrepareInterrupt);
  CHECK(UsbTestDiagValue(L"MtkUsbPrepareDetail",&Value) && Value==2);
  UsbTestTranslated[2].Flags=CM_RESOURCE_INTERRUPT_LEVEL_SENSITIVE;
  UsbTestTranslated[2].u.Interrupt.Vector=0x90;
  CHECK(UsbPrepare(TEST_DEVICE,TEST_RAW_RESOURCES,TEST_TRANSLATED_RESOURCES)==STATUS_SUCCESS);
  CHECK(UsbTestInterrupt.Create==1 && D->Interrupt==TEST_INTERRUPT && !UsbTestMmioWrites);
  CHECK(UsbTestDiagValue(L"MtkUsbPrepareStage",&Value) && Value==UsbPrepareReady);
  CHECK(UsbTestDiagValue(L"MtkUsbPrepareStatus",&Value) && Value==(ULONG)STATUS_SUCCESS);
  D->Phy=(PUCHAR)UsbTestPhy;D->PhyBytes=MTK_MUSB_PLATFORM_PHY_BYTES;
  UsbTestPhy[MTK_MUSB_PLATFORM_PHY_ACR1/4]=0x009c4400;
  UsbTestPhy[MTK_MUSB_PLATFORM_PHY_ACR6/4]=0x50100475;
  UsbTestPhy[MTK_MUSB_PLATFORM_PHY_DTM0/4]=0x02000000;
  UsbTestPhy[MTK_MUSB_PLATFORM_PHY_DTM1/4]=0x00003f2d;
  UsbTestFillHandoff();
  UsbTestHandoff[12]=UsbTestExpectedAdoptStatus=MUSB_PORT_POWER|MUSB_PORT_ENABLE|MUSB_PORT_CONNECTION;
  UsbTestRegisters[0x60]=0x5d;
  UsbTestRegisters[USB_REG_POWER]=0x21;
  *L1Mask=0xa00f;
  UsbTestUseRealPort=TRUE;
  UsbTestInterrupt.LiveCommon=TRUE;
  UsbTestRegisters[0x0b]=0x06; // The MUSB reset default RESET/BABBLE|RESUME.
  CHECK(UsbD0Entry(TEST_DEVICE,WdfPowerDeviceD3Final)==STATUS_SUCCESS);
  /* Everything firmware left enabled is masked before the line is connected;
   * the groups it had are restored when the driver lets go. */
  CHECK(UsbTestRegisters[0x0b]==0 && *L1Mask==0 && D->InterruptOwned && D->SavedInterruptGroups==0x0f);
  UsbWork(TEST_WORKER);
  CHECK(UsbTestRegisters[0x0b]==0 && *L1Mask==0);
  UsbTestStartPortInterrupt(WdfPowerDeviceD3Final);
  CHECK(UsbTestWorkEnqueues==1);
  /* The stock LK USB init leaves the QMU group (bit 5) enabled. An asserted
   * source that no owner acknowledges is masked and claimed, owned or not. */
  *L1Mask=0xa02f;*L1Status=0x20;
  CHECK(UsbTestRunPortIsr() && !UsbTestInterrupt.Pending && *L1Mask==0xa00f && !D->InterruptUnmasked);
  CHECK(!UsbTestRunPortIsr() && UsbTestWorkEnqueues==1);
  CHECK(D->IsrClaims==1 && D->IsrForeign==1 && D->IsrUnclaimed==1 && !D->IsrMaskFailures);
  /* USB common events enabled by a previous owner (the MUSB reset default
   * RESET/BABBLE|RESUME) before the worker arms the port: masked and claimed
   * once, without a DPC. INTRUSB is left for the worker to acknowledge. */
  *L1Status=0x04;UsbTestRegisters[0x0b]=0x06;UsbTestRegisters[0x0a]=0x04;
  CHECK(UsbTestRunPortIsr() && !UsbTestInterrupt.Pending && UsbTestRegisters[0x0b]==0 &&
        UsbTestRegisters[0x0a]==0x04 && *L1Mask==0xa00f && !D->InterruptUnmasked);
  *L1Status=0; // INTRUSB & INTRUSBE is empty now: the common group deasserts.
  CHECK(!UsbTestRunPortIsr() && UsbTestWorkEnqueues==1 && !D->IsrSpurious);
  UsbTestRegisters[0x0a]=0;
  *L1Status=0;
  UsbWork(TEST_WORKER);
  CHECK(UsbTestRegisters[0x0b]==0x32 && *L1Mask==0x0004 && D->InterruptUnmasked);

  *L1Status=0x0b; // TX, RX and DMA groups, not enabled any more.
  CHECK(!UsbTestRunPortIsr() && !UsbTestInterrupt.Pending);
  /* The common group asserting with no enabled event (SOF is not enabled):
   * the group itself is masked and claimed, and the worker leaves it masked
   * for the holdoff while it polls the port. */
  UsbTestInterrupt.CommonStuck=TRUE;
  UsbTestRegisters[0x0a]=0x08;
  CHECK(UsbTestRunPortIsr() && UsbTestInterrupt.Pending && *L1Mask==0 && !D->InterruptUnmasked);
  UsbTestRunPortDpc();
  CHECK(!UsbTestRunPortIsr() && D->IsrSpurious==1 && UsbTestRegisters[0x0b]==0x32);
  UsbTestInterrupt.CommonStuck=FALSE;
  UsbWork(TEST_WORKER);
  CHECK(*L1Mask==0 && !D->InterruptUnmasked);
  UsbTestClock+=USB_ISR_HOLDOFF_US;
  UsbWork(TEST_WORKER);
  CHECK(*L1Mask==0x0004 && D->InterruptUnmasked);
  UsbTestRegisters[0x0a]=0;
  *L1Mask|=0x20;*L1Status=0x20; // QMU asserting while the port IRQ is owned.
  CHECK(UsbTestRunPortIsr() && !UsbTestInterrupt.Pending && *L1Mask==0x0004 && D->InterruptUnmasked);
  *L1Status=4;

  UsbTestResumePortRequest(0,0x23,3,MUSB_PORT_FEATURE_SUSPEND,NULL,0,STATUS_SUCCESS);
  UsbTestRegisters[USB_REG_POWER]=0x25; // Interrupt plus hardware resume signaling.
  UsbTestRegisters[0x0a]=0x0a;
  Enqueues=UsbTestWorkEnqueues;
  CHECK(UsbTestRunPortIsr() && !UsbTestRunPortIsr());
  CHECK(UsbTestRegisters[0x0a]==0x0a && UsbTestRegisters[0x0b]==0 &&
        UsbTestUcxRootChanged==0 && UsbTestWorkEnqueues==Enqueues);
  UsbTestRunPortDpc();
  CHECK(UsbTestWorkEnqueues==Enqueues+1);
  UsbWork(TEST_WORKER);
  CHECK(UsbTestRegisters[0x0a]==0x08 && UsbTestRegisters[0x0b]==0x32);
  CHECK(!(D->Core.PortStatus&MUSB_PORT_SUSPEND) && UsbTestUcxRootChanged==1);

  UsbTestRegisters[0x0a]=0x20;
  UsbTestRegisters[0x60]=0x1d; // Power stays available while the device disconnects.
  UsbTestInterrupt.DropMaskWrite=TRUE;
  CHECK(UsbTestRunPortIsr() && UsbTestRegisters[0x0a]==0x20 && *L1Mask==0x0000);
  UsbTestRunPortDpc();
  UsbWork(TEST_WORKER);
  CHECK(UsbTestRegisters[0x0a]==0 && *L1Mask==0 && !D->InterruptUnmasked);
  CHECK(D->Core.PortStatus==MUSB_PORT_POWER && UsbTestUcxRootChanged==2);
  UsbTestInterrupt.DropMaskWrite=FALSE;
  UsbWork(TEST_WORKER);
  CHECK(UsbTestRegisters[0x0a]==0 && UsbTestRegisters[0x0b]==0x32 && *L1Mask==0x0004);
  CHECK(D->Core.PortStatus==MUSB_PORT_POWER && UsbTestUcxRootChanged==2);
  UsbWork(TEST_WORKER);
  CHECK(UsbTestUcxRootChanged==2);

  UsbTestResumePortRequest(1,0x23,1,MUSB_PORT_FEATURE_CHANGE_CONNECTION,NULL,0,STATUS_SUCCESS);
  UsbTestRegisters[0x0a]=0x10;
  UsbTestRegisters[0x60]=0x5d;
  Enqueues=UsbTestWorkEnqueues;
  CHECK(UsbTestRunPortIsr());
  UsbTestRunPortDpc();
  CHECK(UsbTestWorkEnqueues==Enqueues+1);
  UsbWork(TEST_WORKER);
  CHECK(UsbTestUcxRootChanged==3 && (D->Core.PortStatus&MUSB_PORT_CONNECTION));
  CHECK(!D->IsrMaskFailures && !D->IsrQuiesces);

  UsbTestRegisters[0x0a]=0x10;
  CHECK(UsbTestRunPortIsr());
  *L1Mask|=0x10000; // A foreign group enabled while the IRQ is owned is dropped on release.
  Enqueues=UsbTestWorkEnqueues;
  UsbTestStopPortInterrupt(WdfPowerDeviceD3);
  CHECK(UsbTestWorkEnqueues==Enqueues && UsbTestRegisters[0x0b]==0 &&
        *L1Mask==0x000f && !D->InterruptUnmasked);
  CHECK(UsbD0Exit(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_SUCCESS);
  CHECK(UsbD0Entry(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_SUCCESS);
  CHECK(UsbTestRegisters[0x0b]==0 && *L1Mask==0x000f && !D->InterruptOwned);
  UsbTestStartPortInterrupt(WdfPowerDeviceD3);
  UsbWork(TEST_WORKER);
  CHECK(UsbTestRegisters[0x0b]==0x32 && *L1Mask==0x0004 && (D->Core.PortStatus&MUSB_PORT_CONNECTION));
  UsbTestStopPortInterrupt(WdfPowerDeviceD3Final);
  CHECK(UsbD0Exit(TEST_DEVICE,WdfPowerDeviceD3Final)==STATUS_SUCCESS);
  UsbTestPnpRelease();
  CHECK(UsbTestInterrupt.Delete==1 && UsbTestUnmapCalls==3 && !D->Registers && !D->Interrupt);
  Reads=UsbTestMmioReads;
  UsbWork(TEST_WORKER);
  CHECK(UsbTestMmioReads==Reads);

  // A new resource assignment gets a new framework interrupt object.
  UsbTestTranslated[2].u.Interrupt.Vector=0x91;
  CHECK(UsbPrepare(TEST_DEVICE,TEST_RAW_RESOURCES,TEST_TRANSLATED_RESOURCES)==STATUS_SUCCESS);
  CHECK(UsbTestInterrupt.Create==2 && UsbTestInterrupt.Created && !D->InterruptReady);
  UsbTestPnpRelease();
  CHECK(UsbTestInterrupt.Delete==2 && UsbTestUnmapCalls==5);
}

static VOID UsbTestHostFirstFinish(VOID);
/* Whether the level line is asserted in the model: an enabled level-1 group
 * with its status set, the common group following INTRUSB & INTRUSBE. */
static BOOLEAN UsbTestLineAsserted(VOID) {
  ULONG Status=*(PULONG)(UsbTestRegisters+USB_REG_L1INTS)&~USB_L1_COMMON;
  if((UsbTestRegisters[USB_REG_INTRUSB]&UsbTestRegisters[USB_REG_INTRUSBE]) || UsbTestInterrupt.CommonStuck)
    Status|=USB_L1_COMMON;
  return (Status&*(PULONG)(UsbTestRegisters+USB_REG_L1INTM))!=0;
}
/* Run the ISR for as long as the line stays asserted; the count is bounded. */
static ULONG UsbTestDrainLine(VOID) {
  ULONG Calls=0;
  while(UsbTestLineAsserted() && Calls<4) {
    CHECK(UsbTestRunPortIsr());
    Calls++;
  }
  CHECK(!UsbTestLineAsserted());
  return Calls;
}
static VOID UsbTestPreparePortInterrupt(VOID) {
  USB_CONTROLLER *D=&UsbTestController;
  UsbTestInitController();UsbTestFillResources();
  CHECK(UsbPrepare(TEST_DEVICE,TEST_RAW_RESOURCES,TEST_TRANSLATED_RESOURCES)==STATUS_SUCCESS);
  D->Phy=(PUCHAR)UsbTestPhy;D->PhyBytes=MTK_MUSB_PLATFORM_PHY_BYTES;
  UsbTestPhy[MTK_MUSB_PLATFORM_PHY_ACR1/4]=0x009c4400;
  UsbTestPhy[MTK_MUSB_PLATFORM_PHY_ACR6/4]=0x50100475;
  UsbTestPhy[MTK_MUSB_PLATFORM_PHY_DTM0/4]=0x02000000;
  UsbTestPhy[MTK_MUSB_PLATFORM_PHY_DTM1/4]=0x00003f2d;
  UsbTestFillHandoff();
  UsbTestHandoff[12]=UsbTestExpectedAdoptStatus=MUSB_PORT_POWER|MUSB_PORT_ENABLE|MUSB_PORT_CONNECTION;
  UsbTestRegisters[USB_DEVCTL_REGISTER]=0x5d;UsbTestRegisters[USB_REG_POWER]=0x21;
  UsbTestUseRealPort=TRUE;UsbTestInterrupt.LiveCommon=TRUE;
}

static VOID UsbTestStartMaskFailure(VOID) {
  USB_CONTROLLER *D=&UsbTestController;
  ULONG Failures;
  UsbTestPreparePortInterrupt();
  *(PULONG)(UsbTestRegisters+USB_REG_L1INTM)=0x20;
  *(PULONG)(UsbTestRegisters+USB_REG_L1INTS)=0x20;
  UsbTestInterrupt.DropL1Write=TRUE;
  CHECK(UsbD0Entry(TEST_DEVICE,WdfPowerDeviceD3Final)==STATUS_DEVICE_NOT_READY);
  CHECK(D->InterruptMaskFault && D->IsrMaskFailures==1 &&
        !D->InterruptReady && !D->SeenD0 && !UsbTestInterrupt.Connected);
  CHECK(UsbTestLineAsserted() && !UsbTestWorkEnqueues);
  CHECK(UsbTestDiagValue(L"IsrMaskFailures",&Failures) && Failures==1);
  UsbTestPnpRelease();
}

/* The interrupt bounds for the adopted boot state (dock enumerated by the
 * firmware, its enables left on) and for a controller that misbehaves. */
static VOID UsbTestIsrBounds(VOID) {
  USB_CONTROLLER *D=&UsbTestController;
  PULONG L1Status=(PULONG)(UsbTestRegisters+USB_REG_L1INTS);
  PULONG L1Mask=(PULONG)(UsbTestRegisters+USB_REG_L1INTM);
  ULONG I,Claims,Calls,Unclaimed,Writes;
  UsbTestPreparePortInterrupt();
  /* The firmware ran the dock: QMU and TX groups enabled and asserting, a
   * connect event latched. Masked before the line is connected. */
  *L1Mask=0x2f;*L1Status=0x21;UsbTestRegisters[USB_REG_INTRUSB]=0x10;
  CHECK(UsbD0Entry(TEST_DEVICE,WdfPowerDeviceD3Final)==STATUS_SUCCESS);
  CHECK(*L1Mask==0 && !UsbTestRegisters[USB_REG_INTRUSBE] && D->InterruptOwned && D->SavedInterruptGroups==0x0f);
  CHECK(UsbTestDiagValue(L"Stage",&I) && I==(((ULONG)UsbStageMasked<<24)|0x2f00U));
  UsbTestStartPortInterrupt(WdfPowerDeviceD3Final);
  CHECK(UsbTestDiagValue(L"Stage",&I) && I==((ULONG)UsbStageConnected<<24));
  CHECK(!UsbTestLineAsserted());
  *L1Status=0;
  UsbWork(TEST_WORKER);
  CHECK(D->InterruptUnmasked && *L1Mask==USB_L1_COMMON && !D->IsrClaims && !D->IsrUnclaimed);

  /* A source that L1INTS does not show keeps the line up: unclaimed, and a
   * run of them masks every group and the common enables. The interrupt
   * that masks is claimed: the GIC re-delivers a refused level line at once.
   * After that nothing is pending and nothing is masked: unclaimed again. */
  for(I=0;I+1<USB_ISR_UNCLAIMED_LIMIT;I++) CHECK(!UsbTestRunPortIsr());
  CHECK(D->InterruptUnmasked && *L1Mask==USB_L1_COMMON && !D->IsrQuiesces);
  CHECK(UsbTestRunPortIsr() && UsbTestInterrupt.Pending);
  UsbTestRunPortDpc();
  CHECK(D->IsrUnclaimed==USB_ISR_UNCLAIMED_LIMIT && D->IsrQuiesces==1 && !D->IsrClaims);
  CHECK(*L1Mask==0 && !UsbTestRegisters[USB_REG_INTRUSBE] && !D->InterruptUnmasked);
  CHECK(!UsbTestRunPortIsr() && D->IsrUnclaimedRun==1 && D->IsrQuiesces==1 && *L1Mask==0);
  UsbWork(TEST_WORKER);
  CHECK(!D->InterruptUnmasked && UsbTestTimerDue==-(LONGLONG)USB_ISR_HOLDOFF_US*10);
  UsbTestClock+=USB_ISR_HOLDOFF_US;
  UsbWork(TEST_WORKER);
  CHECK(D->InterruptUnmasked && *L1Mask==USB_L1_COMMON);

  /* The common group asserted for a whole second with nothing enabled
   * pending: at most one claimed interrupt per holdoff, the port is polled. */
  UsbTestInterrupt.CommonStuck=TRUE;
  Claims=D->IsrClaims;Unclaimed=D->IsrUnclaimed;Calls=0;
  for(I=0;I<1000;I++) {
    UsbTestClock+=1000;
    UsbWork(TEST_WORKER);
    Calls+=UsbTestDrainLine();
    if(UsbTestInterrupt.Pending) UsbTestRunPortDpc();
  }
  CHECK(Calls==D->IsrClaims-Claims && Calls>=2 && Calls<=1000000/USB_ISR_HOLDOFF_US+1);
  CHECK(D->IsrSpurious==Calls && D->IsrUnclaimed==Unclaimed && !D->IsrMaskFailures);
  UsbTestInterrupt.CommonStuck=FALSE;
  UsbTestClock+=USB_ISR_HOLDOFF_US;
  UsbWork(TEST_WORKER);
  CHECK(D->InterruptUnmasked);

  /* Port events: one claim each, the DPC runs the worker. */
  UsbTestRegisters[USB_REG_INTRUSB]=0x20;UsbTestRegisters[USB_DEVCTL_REGISTER]=0x5d;
  CHECK(UsbTestDrainLine()==1 && UsbTestInterrupt.Pending);
  UsbTestRunPortDpc();
  UsbWork(TEST_WORKER);
  CHECK(!UsbTestRegisters[USB_REG_INTRUSB] && D->InterruptUnmasked);

  /* A foreign source with stuck L1 enables can keep the model line high.
   * Each retry is bounded, and the worker must not rearm the port IRQ. */
  UsbTestInterrupt.DropL1Write=TRUE;
  *L1Mask|=0x20;*L1Status=0x20;
  CHECK(UsbTestRunPortIsr() && D->IsrMaskFailures==1 &&
        D->InterruptMaskFault && !D->InterruptUnmasked);
  Writes=UsbTestMmioWrites;
  CHECK(UsbTestRunPortIsr() && UsbTestLineAsserted() &&
        UsbTestMmioWrites-Writes==2 && !UsbTestInterrupt.Pending);
  UsbTestInterrupt.DropL1Write=FALSE;
  UsbTestClock+=USB_ISR_HOLDOFF_US;
  UsbWork(TEST_WORKER);
  CHECK((*L1Mask&0x20) && !D->InterruptUnmasked);
  CHECK(UsbTestRunPortIsr() && !UsbTestLineAsserted() && D->InterruptMaskFault);
  UsbWork(TEST_WORKER);
  CHECK(*L1Mask==0 && !UsbTestRegisters[USB_REG_INTRUSBE] && !D->InterruptUnmasked);

  UsbTestStopPortInterrupt(WdfPowerDeviceD3);
  CHECK(*L1Mask==0 && D->InterruptMaskFault); // Do not restore saved enables.
  CHECK(UsbD0Exit(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_SUCCESS);
  *L1Status=0;
  CHECK(UsbD0Entry(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_SUCCESS);
  CHECK(*L1Mask==0 && !D->InterruptMaskFault && !D->InterruptUnmasked);
  UsbTestStartPortInterrupt(WdfPowerDeviceD3);
  UsbWork(TEST_WORKER);
  CHECK(D->InterruptUnmasked && *L1Mask==USB_L1_COMMON);

  /* Both masks can fail for a pending common event. Keep the event for
   * polling, even when a write later succeeds and the level drops. */
  UsbTestInterrupt.DropL1Write=TRUE;
  UsbTestInterrupt.DropMaskWrite=TRUE;
  UsbTestRegisters[USB_REG_INTRUSB]=0x20;
  CHECK(UsbTestRunPortIsr() && UsbTestLineAsserted() &&
        D->InterruptMaskFault && !UsbTestInterrupt.Pending);
  UsbTestInterrupt.DropL1Write=FALSE;
  UsbTestInterrupt.DropMaskWrite=FALSE;
  CHECK(UsbTestRunPortIsr() && !UsbTestLineAsserted() &&
        UsbTestRegisters[USB_REG_INTRUSB]==0x20);
  UsbWork(TEST_WORKER);
  CHECK(!UsbTestRegisters[USB_REG_INTRUSB] && !D->InterruptUnmasked);
  UsbTestHostFirstFinish();
}

static VOID UsbTestRootPortSleep(BOOLEAN RemoteWake) {
  URB Root={0},Bulk={0}; UCHAR Data[4]={0};
  WDFREQUEST Request; TEST_REQUEST_SLOT *Transfer;
  USB_CONTROLLER *D=&UsbTestController;
  const UCHAR Suspend[8]={0x23,3,MUSB_PORT_FEATURE_SUSPEND,0,1,0,0,0};
  ULONG Writes;

  UsbTestInitController();UsbTestFillResources();
  CHECK(UsbPrepare(TEST_DEVICE,TEST_RAW_RESOURCES,TEST_TRANSLATED_RESOURCES)==STATUS_SUCCESS);
  D->Phy=(PUCHAR)UsbTestPhy;D->PhyBytes=MTK_MUSB_PLATFORM_PHY_BYTES;
  UsbTestPhy[MTK_MUSB_PLATFORM_PHY_ACR1/4]=0x009c4400;
  UsbTestPhy[MTK_MUSB_PLATFORM_PHY_ACR6/4]=0x50100475;
  UsbTestPhy[MTK_MUSB_PLATFORM_PHY_DTM0/4]=0x02000000;
  UsbTestPhy[MTK_MUSB_PLATFORM_PHY_DTM1/4]=0x00003f2d;
  UsbTestFillHandoff();
  UsbTestHandoff[12]=UsbTestExpectedAdoptStatus=MUSB_PORT_POWER|MUSB_PORT_ENABLE|MUSB_PORT_CONNECTION;
  UsbTestRegisters[0x60]=0x5d;
  UsbTestRegisters[USB_REG_POWER]=0x21;
  UsbTestUseRealPort=TRUE;
  CHECK(UsbD0Entry(TEST_DEVICE,WdfPowerDeviceD3Final)==STATUS_SUCCESS);

  Root.UrbHeader.Function=URB_FUNCTION_CONTROL_TRANSFER_EX;
  Root.UrbHeader.Length=sizeof(struct _URB_CONTROL_TRANSFER_EX);
  memcpy(Root.UrbControlTransferEx.SetupPacket,Suspend,sizeof(Suspend));
  Request=UsbTestNewRequest(0,&Root);UsbRootControl(TEST_ROOTHUB,Request);
  UsbWork(TEST_WORKER);UsbTestRunDpc();
  CHECK(UsbTestFindRequest(Request)->CompletionStatus==STATUS_SUCCESS);
  CHECK(UsbTestDelayCalls==1&&UsbTestDelayInterval==-30000);
  CHECK(UsbTestRegisters[USB_REG_POWER]==0x23&&D->Core.PortStatus&MUSB_PORT_SUSPEND);

  Writes=UsbTestMmioWrites;
  CHECK(UsbD0Exit(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_SUCCESS);
  CHECK(UsbD0Entry(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_SUCCESS);
  CHECK(UsbTestMmioWrites==Writes&&UsbTestRegisters[USB_REG_POWER]==0x23);
  CHECK(D->Core.PortStatus&MUSB_PORT_SUSPEND);

  UsbTestInitEndpoint(USB_ENDPOINT_TYPE_BULK,0x01,64,0);
  {
    USB_ENDPOINT_DESCRIPTOR Desc={0};
    Desc.bLength=sizeof(Desc);Desc.bDescriptorType=USB_ENDPOINT_DESCRIPTOR_TYPE;
    Desc.bEndpointAddress=0x01;Desc.bmAttributes=USB_ENDPOINT_TYPE_BULK;Desc.wMaxPacketSize=64;
    CHECK(UsbEndpointAdd(TEST_UCX,TEST_USBDEVICE,&Desc,sizeof(Desc),NULL,
        (PUCXENDPOINT_INIT)(ULONG_PTR)0x900)==STATUS_SUCCESS);
  }
  UsbEndpointStart(TEST_UCX,TEST_ENDPOINT);
  UsbTestDevice.Address=9;
  UsbTestExpectedEndpointAddress=0x01;
  UsbTestExpectedTransferLength=sizeof(Data);UsbTestExpectedTimeout=USB_DATA_OUT_SLICE_MS;
  Bulk.UrbHeader.Function=URB_FUNCTION_BULK_OR_INTERRUPT_TRANSFER;
  Bulk.UrbHeader.Length=sizeof(struct _URB_BULK_OR_INTERRUPT_TRANSFER);
  Bulk.UrbBulkOrInterruptTransfer.TransferBuffer=Data;
  Bulk.UrbBulkOrInterruptTransfer.TransferBufferLength=sizeof(Data);
  Request=UsbTestNewRequest(1,&Bulk);
  UsbSubmit(UsbTestEndpoint.Incoming,Request,0,0,IOCTL_INTERNAL_USB_SUBMIT_URB);
  Transfer=UsbTestFindRequest(Request);UsbTestCoreDone=sizeof(Data);
  UsbWork(TEST_WORKER);
  CHECK(UsbTestFindQueue(UsbTestEndpoint.Pending)->Count==1);
  CHECK(UsbTestDataCalls==0&&Transfer->CompletionCount==0);

  if(RemoteWake) {
    ULONG Delays=UsbTestDelayCalls;
    // Stale interrupt without live RESUME must leave the port suspended.
    UsbTestRegisters[0x0a]=0x0a; // RESUME plus unrelated SOF
    UsbWork(TEST_WORKER);
    CHECK(UsbTestDelayCalls==Delays&&D->Core.PortStatus&MUSB_PORT_SUSPEND);
    CHECK(!UsbTestDataCalls&&!UsbTestUcxRootChanged);

    // The hardware takes over signaling and raises RESUME when the device wakes.
    UsbTestRegisters[0x0a]|=0x02;
    UsbTestRegisters[USB_REG_POWER]=0x25;
    UsbTestDropPowerWrite=TRUE;
    UsbWork(TEST_WORKER);
    CHECK(UsbTestDelayCalls==Delays+1&&UsbTestDelayInterval==-200000);
    CHECK(UsbTestRegisters[USB_REG_POWER]==0x25&&D->Core.PortStatus&MUSB_PORT_SUSPEND);
    CHECK(!UsbTestDataCalls&&!UsbTestUcxRootChanged&&UsbTestRegisters[0x0a]==0x08);

    // A later poll must finish an active signal even after W1C retired the event.
    Writes=UsbTestMmioWrites;
    UsbTestDropPowerWrite=FALSE;
    UsbWork(TEST_WORKER);UsbTestRunDpc();
    CHECK(UsbTestMmioWrites==Writes+1&&UsbTestLastWriteOffset==USB_REG_POWER);
    CHECK(UsbTestDelayCalls==Delays+3&&UsbTestDelayInterval==-100000);
    UsbWork(TEST_WORKER);UsbTestRunDpc();
    CHECK(UsbTestDelayCalls==Delays+3);
    Root.UrbControlTransferEx.SetupPacket[1]=1;
  } else {
    Root.UrbControlTransferEx.SetupPacket[1]=1;
    Request=UsbTestNewRequest(2,&Root);UsbRootControl(TEST_ROOTHUB,Request);
    UsbWork(TEST_WORKER);UsbTestRunDpc();
    CHECK(UsbTestFindRequest(Request)->CompletionStatus==STATUS_SUCCESS);
    CHECK(UsbTestDelayCalls==3&&UsbTestDelayInterval==-100000);
  }
  CHECK(UsbTestRegisters[USB_REG_POWER]==0x21&&!(D->Core.PortStatus&MUSB_PORT_SUSPEND));
  CHECK(D->Core.PortChangeStatus==MUSB_PORT_CHANGE_SUSPEND&&UsbTestUcxRootChanged==1);
  CHECK(UsbTestDataCalls==1&&Transfer->CompletionCount==1&&Transfer->CompletionStatus==STATUS_SUCCESS);

  Root.UrbControlTransferEx.SetupPacket[2]=MUSB_PORT_FEATURE_CHANGE_SUSPEND;
  Request=UsbTestNewRequest(3,&Root);UsbRootControl(TEST_ROOTHUB,Request);
  UsbWork(TEST_WORKER);UsbTestRunDpc();
  CHECK(UsbTestFindRequest(Request)->CompletionStatus==STATUS_SUCCESS);
  CHECK(D->Core.PortChangeStatus==0&&UsbTestUcxRootChanged==1);

  if(RemoteWake) {
    ULONG Delays=UsbTestDelayCalls;
    UsbTestResumePortRequest(4,0x23,3,MUSB_PORT_FEATURE_SUSPEND,NULL,0,STATUS_SUCCESS);
    CHECK(UsbTestDelayCalls==Delays+1);
    UsbTestRegisters[0x60]=0x45; // FSDEV, host session, VBUS lost.
    UsbTestRegisters[0x0a]=0x22; // DISCONNECT plus RESUME.
    UsbTestRegisters[USB_REG_POWER]=0x25;
    UsbWork(TEST_WORKER);UsbTestRunDpc();
    CHECK(UsbTestDelayCalls==Delays+1&&UsbTestRegisters[USB_REG_POWER]==0x25);
    CHECK(!D->Core.PortStatus&&UsbTestRegisters[0x0a]==0);
    CHECK(D->Core.PortChangeStatus==(MUSB_PORT_CHANGE_CONNECTION|MUSB_PORT_CHANGE_ENABLE));
    CHECK(UsbTestUcxRootChanged==2&&Transfer->CompletionCount==1);
    CHECK(UsbRelease(TEST_DEVICE,TEST_TRANSLATED_RESOURCES)==STATUS_SUCCESS);
    return;
  }

  UsbTestRegisters[USB_REG_POWER]=0x23; // SUSPENDM without software ownership.
  CHECK(UsbD0Exit(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_SUCCESS);
  CHECK(UsbD0Entry(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_NOT_SUPPORTED);
  CHECK(!D->Online&&D->Stopping);
  ULONG ResumeDiag;
  CHECK(UsbTestDiagValue(L"MtkUsbResumeStage",&ResumeDiag) && ResumeDiag==UsbResumeNoContext);
  CHECK(UsbTestDiagValue(L"MtkUsbResumeStatus",&ResumeDiag) && ResumeDiag==(ULONG)STATUS_NOT_SUPPORTED);
}

static VOID UsbTestRetainedGateRecovery(VOID) {
  const ULONG Clock=0xF000007EU;
  static const struct {
    NTSTATUS MethodStatus;
    ULONG Reply;
    BOOLEAN Latches,BadReply,RoleLost,Resumes;
  } Cases[]={
    {STATUS_SUCCESS,0xF000007EU,TRUE,FALSE,FALSE,TRUE},
    {STATUS_OBJECT_NAME_NOT_FOUND,0,FALSE,FALSE,FALSE,FALSE},
    {STATUS_IO_TIMEOUT,0,FALSE,FALSE,FALSE,FALSE},
    {STATUS_SUCCESS,0,FALSE,FALSE,FALSE,FALSE}, // Gate or clock validation failed in AML.
    {STATUS_SUCCESS,0xF000007FU,TRUE,FALSE,FALSE,FALSE}, // Unexpected clock identity.
    {STATUS_SUCCESS,0xF000007EU,TRUE,TRUE,FALSE,FALSE}, // Malformed response.
    {STATUS_SUCCESS,0xF000007EU,FALSE,FALSE,FALSE,FALSE}, // Read-back of MCLK still fails.
    {STATUS_SUCCESS,0xF000007EU,TRUE,FALSE,TRUE,FALSE}, // Host lost after clock came back.
  };

  for(ULONG I=0;I<ARRAYSIZE(Cases);++I) {
    UsbTestInitController();UsbTestFillResources();
    CHECK(UsbPrepare(TEST_DEVICE,TEST_RAW_RESOURCES,TEST_TRANSLATED_RESOURCES)==STATUS_SUCCESS);
    UsbTestController.Phy=(PUCHAR)UsbTestPhy;
    UsbTestController.PhyBytes=MTK_MUSB_PLATFORM_PHY_BYTES;
    UsbTestPhy[MTK_MUSB_PLATFORM_PHY_ACR1/4]=0x009c4400;
    UsbTestPhy[MTK_MUSB_PLATFORM_PHY_ACR6/4]=0x50100475;
    UsbTestPhy[MTK_MUSB_PLATFORM_PHY_DTM0/4]=0x02000000;
    UsbTestPhy[MTK_MUSB_PLATFORM_PHY_DTM1/4]=0x00003f2d;
    UsbTestFillHandoff();UsbTestRegisters[0x60]=0x3d;UsbTestClockIdentity=Clock;
    CHECK(UsbD0Entry(TEST_DEVICE,WdfPowerDeviceD3Final)==STATUS_SUCCESS);
    CHECK(UsbD0Exit(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_SUCCESS);
    UsbTestHandoff[0]=0;
    UsbTestClockIdentity=0;
    UsbTestGateStatus=Cases[I].MethodStatus;
    UsbTestGateReply=Cases[I].Reply;
    UsbTestGateLatches=Cases[I].Latches;
    UsbTestGateBadReply=Cases[I].BadReply;
    if(Cases[I].RoleLost)UsbTestRegisters[0x60]=0x99;

    ULONG Reads=UsbTestMmioReads,Writes=UsbTestMmioWrites,Starts=UsbTestQueueStarts;
    CHECK(UsbD0Entry(TEST_DEVICE,WdfPowerDeviceD3)==(Cases[I].Resumes?STATUS_SUCCESS:STATUS_DEVICE_NOT_READY));
    CHECK(UsbTestGateCalls==1&&UsbTestGateArgument==Clock);
    CHECK(UsbTestController.Online==Cases[I].Resumes);
    CHECK(UsbTestCoreInitCalls==1&&UsbTestCoreAdoptCalls==1&&UsbTestAcpiCalls==0);
    if(Cases[I].Resumes) {
      CHECK(UsbTestQueueStarts==Starts+2&&UsbTestAckCalls==1&&UsbTestControllerFailed==0);
    } else {
      CHECK(UsbTestQueueStarts==Starts&&UsbTestAckCalls==0&&UsbTestControllerFailed==1);
      CHECK(UsbTestMmioWrites==Writes);
      if(!Cases[I].RoleLost)CHECK(UsbTestMmioReads==Reads);
    }
    UsbTestCheckStartReferencesDrained();
  }
}

static VOID UsbTestRetainedHostMode(VOID) {
  static const struct {
    UCHAR Saved,Live,Expected;
    BOOLEAN DropWrite,Write,Resume;
  } Cases[]={
    {0x31,0xb1,0xb1,FALSE,FALSE,TRUE},
    {0x31,0x90,0xb1,FALSE,TRUE,TRUE},
    {0x20,0xa1,0xa1,FALSE,FALSE,TRUE}, // Takeover installs ENSUSPEND with HSENAB.
    {0x31,0x90,0x90,TRUE,TRUE,FALSE},
    {0x31,0x98,0x98,FALSE,FALSE,FALSE},
  };
  for(ULONG I=0;I<ARRAYSIZE(Cases);++I) {
    ULONG Writes,Starts;
    UsbTestInitController();UsbTestFillResources();
    CHECK(UsbPrepare(TEST_DEVICE,TEST_RAW_RESOURCES,TEST_TRANSLATED_RESOURCES)==STATUS_SUCCESS);
    UsbTestController.Phy=(PUCHAR)UsbTestPhy;
    UsbTestController.PhyBytes=MTK_MUSB_PLATFORM_PHY_BYTES;
    UsbTestPhy[MTK_MUSB_PLATFORM_PHY_ACR1/4]=0x009c4400;
    UsbTestPhy[MTK_MUSB_PLATFORM_PHY_ACR6/4]=0x50100475;
    UsbTestPhy[MTK_MUSB_PLATFORM_PHY_DTM0/4]=0x02000000;
    UsbTestPhy[MTK_MUSB_PLATFORM_PHY_DTM1/4]=0x00003f2d;
    UsbTestFillHandoff();UsbTestRegisters[0x60]=0x3d;UsbTestClockIdentity=0x1000007e;
    UsbTestRegisters[USB_REG_POWER]=Cases[I].Saved;
    CHECK(UsbD0Entry(TEST_DEVICE,WdfPowerDeviceD3Final)==STATUS_SUCCESS);
    CHECK(UsbD0Exit(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_SUCCESS);
    UsbTestRegisters[USB_REG_POWER]=Cases[I].Live;
    UsbTestDropPowerWrite=Cases[I].DropWrite;
    Writes=UsbTestMmioWrites;Starts=UsbTestQueueStarts;
    CHECK(UsbD0Entry(TEST_DEVICE,WdfPowerDeviceD3)==
          (Cases[I].Resume?STATUS_SUCCESS:STATUS_DEVICE_NOT_READY));
    CHECK(UsbTestRegisters[USB_REG_POWER]==Cases[I].Expected&&UsbTestRegisters[0x60]==0x3d);
    CHECK(UsbTestMmioWrites==Writes+(Cases[I].Write?1U:0U));
    if(Cases[I].Write)CHECK(UsbTestLastWriteOffset==USB_REG_POWER);
    CHECK(UsbTestController.Online==Cases[I].Resume&&!UsbTestController.CoreLock);
    CHECK(UsbTestQueueStarts==Starts+(Cases[I].Resume?2U:0U));
    UsbTestCheckStartReferencesDrained();
    CHECK(UsbRelease(TEST_DEVICE,TEST_TRANSLATED_RESOURCES)==STATUS_SUCCESS);
  }
}

static VOID UsbTestRetainedPhyTuning(VOID) {
  enum {
    Retained,AnalogLost,AnalogAndFifoLost,RoleLost,PhySignalingLost,
    CalibrationBusy,DmaBusy,WriteDropped,RoleLostDuringWrite,UnsafeAtExit
  };
  static const ULONG Original[]={0x02007006,0x009c4400,0x50100475};
  static const ULONG Changed[]={0x00000004,0x01040000,0x00100800};
  for(ULONG Test=Retained;Test<=UnsafeAtExit;++Test) {
    ULONG Starts;
    BOOLEAN Expected=Test<=AnalogAndFifoLost;
    UsbTestInitController();UsbTestFillResources();
    UsbTestRawCount=UsbTestTranslatedCount=4;
    UsbTestRaw[3]=UsbTestTranslated[3]=UsbTestRaw[2];
    UsbTestRaw[2].Type=UsbTestTranslated[2].Type=CmResourceTypeMemory;
    UsbTestRaw[2].u.Memory.Start.QuadPart=UsbTestTranslated[2].u.Memory.Start.QuadPart=MTK_MUSB_PLATFORM_PHY_BASE;
    UsbTestRaw[2].u.Memory.Length=UsbTestTranslated[2].u.Memory.Length=MTK_MUSB_PLATFORM_PHY_REG_BYTES;
    UsbTestTranslated[2].Flags=CM_RESOURCE_MEMORY_READ_WRITE;
    if(Test==Retained) {
      UsbTestRaw[2].Flags=CM_RESOURCE_MEMORY_READ_ONLY;
      CHECK(UsbPrepare(TEST_DEVICE,TEST_RAW_RESOURCES,TEST_TRANSLATED_RESOURCES)==STATUS_DEVICE_CONFIGURATION_ERROR);
      CHECK(UsbTestMapCalls==0);
    }
    UsbTestRaw[2].Flags=CM_RESOURCE_MEMORY_READ_WRITE;
    CHECK(UsbPrepare(TEST_DEVICE,TEST_RAW_RESOURCES,TEST_TRANSLATED_RESOURCES)==STATUS_SUCCESS);
    CHECK(UsbTestController.PhyBytes==MTK_MUSB_PLATFORM_PHY_REG_BYTES);
    for(ULONG I=0;I<ARRAYSIZE(Original);++I)
      UsbTestPhy[UsbPhyTuningFields[I].Offset/4]=Original[I];
    UsbTestPhy[MTK_MUSB_PLATFORM_PHY_DTM0/4]=0x02000000;
    UsbTestPhy[MTK_MUSB_PLATFORM_PHY_DTM1/4]=0x00003f2d;
    UsbTestFillHandoff();UsbTestRegisters[0x60]=0x3d;UsbTestClockIdentity=0x1000007e;
    CHECK(UsbD0Entry(TEST_DEVICE,WdfPowerDeviceD3Final)==STATUS_SUCCESS);
    if(Test==UnsafeAtExit)UsbTestPhy[USB_PHY_ACR5/4]|=USB_PHY_CALIBRATING;
    CHECK(UsbD0Exit(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_SUCCESS);
    if(Test!=Retained) {
      for(ULONG I=0;I<ARRAYSIZE(Original);++I)
        UsbTestPhy[UsbPhyTuningFields[I].Offset/4]=Changed[I];
    }
    switch(Test) {
      case AnalogAndFifoLost:
        UsbTestFifoResult=MtkMusbPlatformProfileMismatch;
        UsbTestFifoRestoreResult=MtkMusbPlatformSuccess;
        break;
      case RoleLost: UsbTestRegisters[0x60]=0x99;break;
      case PhySignalingLost: UsbTestPhy[MTK_MUSB_PLATFORM_PHY_DTM1/4]^=0x200;break;
      case CalibrationBusy: UsbTestPhy[USB_PHY_ACR5/4]|=USB_PHY_CALIBRATING;break;
      case DmaBusy: UsbTestIdleResult=MtkMusbPlatformQuiescenceFailed;break;
      case WriteDropped: UsbTestDropPhyWriteAt=2;break;
      case RoleLostDuringWrite: UsbTestLoseHostAt=1;break;
    }
    Starts=UsbTestQueueStarts;
    CHECK(UsbD0Entry(TEST_DEVICE,WdfPowerDeviceD3)==
          (Expected?STATUS_SUCCESS:Test==UnsafeAtExit?STATUS_NOT_SUPPORTED:STATUS_DEVICE_NOT_READY));
    CHECK(UsbTestController.Online==Expected);
    CHECK(UsbTestQueueStarts==Starts+(Expected?2U:0U));
    CHECK(UsbTestCoreInitCalls==1&&UsbTestControllerFailed==(Expected?0U:1U));
    CHECK(UsbTestPhyWriteCount==(Test==WriteDropped?2U:Test==RoleLostDuringWrite?1U:
          Test==AnalogLost||Test==AnalogAndFifoLost?3U:0U));
    CHECK(UsbTestFifoRestores==(Test==AnalogAndFifoLost?1U:0U));
    for(ULONG I=0;I<UsbTestPhyWriteCount;++I)
      CHECK(UsbTestPhyWriteOffsets[I]==UsbPhyTuningFields[I].Offset);
    if(Test==AnalogLost||Test==AnalogAndFifoLost) {
      for(ULONG I=0;I<ARRAYSIZE(Original);++I) {
        ULONG Mask=UsbPhyTuningFields[I].Mask;
        CHECK(UsbTestPhy[UsbPhyTuningFields[I].Offset/4]==((Original[I]&Mask)|(Changed[I]&~Mask)));
      }
      CHECK(UsbTestPhy[MTK_MUSB_PLATFORM_PHY_DTM0/4]==0x02000000&&
            UsbTestPhy[MTK_MUSB_PLATFORM_PHY_DTM1/4]==0x00003f2d&&UsbTestRegisters[0x60]==0x3d);
      CHECK(UsbD0Exit(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_SUCCESS);
      UsbTestFifoResult=MtkMusbPlatformSuccess;
      CHECK(UsbD0Entry(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_SUCCESS&&UsbTestPhyWriteCount==3);
    }
    CHECK(UsbRelease(TEST_DEVICE,TEST_TRANSLATED_RESOURCES)==STATUS_SUCCESS);
    CHECK(!UsbTestController.PhyBytes&&UsbTestUnmapCalls==3);
  }
}

static VOID UsbTestD0CoreFailureClosesAdmission(VOID) {
  UsbTestInitController();UsbTestFillResources();
  CHECK(UsbPrepare(TEST_DEVICE,TEST_RAW_RESOURCES,TEST_TRANSLATED_RESOURCES)==STATUS_SUCCESS);
  UsbTestFillHandoff();UsbTestRegisters[0x60]=0x1d;UsbTestCoreStateResult=MusbTimeout;
  CHECK(UsbD0Entry(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_DEVICE_NOT_READY);
  CHECK(UsbTestController.Stopping&&!UsbTestController.Online&&UsbTestControllerFailed==1);
  UsbTestCheckStartReferencesDrained();
  CHECK(!UsbTestEndpointLockHeld&&UsbTestWdfLockDepth==0);
}

/* SET_ADDRESS must reach device address zero before updating UCX state.
 * Configure/disable and timer paths exercise the same production management queue. */
static VOID UsbTestAddressAndConfigure(VOID) {
  USBDEVICE_ENABLE Enable={0},EarlyEnable={0};USBDEVICE_ADDRESS Address={0};USBDEVICE_DISABLE Disable={0},DuplicateDisable={0};
  ENDPOINTS_CONFIGURE Configure={0};UCXENDPOINT Endpoints[1]={TEST_ENDPOINT};
  PUCXENDPOINT_INIT Init=(PUCXENDPOINT_INIT)(ULONG_PTR)0x903;
  WDFREQUEST Request;TEST_REQUEST_SLOT *Slot;ULONG Before,ControlCalls;
  UsbTestInitController();UsbTestInitEndpoint(USB_ENDPOINT_TYPE_CONTROL,0,8,0);
  UsbTestDevice.Enabled=0;
  CHECK(UsbDefaultEndpointAdd(TEST_UCX,TEST_USBDEVICE,8,Init)==STATUS_SUCCESS);
  CHECK(UsbTestDefaultEndpointEventsSeen&&UsbTestEndpoint.Stopped);
  Enable.Size=sizeof(Enable);Enable.UsbDevice=TEST_USBDEVICE;Enable.DefaultEndpoint=TEST_ENDPOINT;
  Request=UsbTestNewRequest(0,&Enable);UsbEnable(TEST_UCX,Request);
  Slot=UsbTestFindRequest(Request);CHECK(Slot->CompletionStatus==STATUS_SUCCESS&&UsbTestDevice.Enabled&&!UsbTestEndpoint.Stopped);
  UsbTestCheckStartReferencesDrained();
  Address.Size=sizeof(Address);Address.UsbDevice=TEST_USBDEVICE;
  UsbTestExpectedTimeout=5000;Request=UsbTestNewRequest(1,&Address);
  UsbAddressDevice(TEST_UCX,Request);UsbTimer(TEST_TIMER);UsbWork(TEST_WORKER);
  Slot=UsbTestFindRequest(Request);
  CHECK(UsbTestControlCalls==1&&UsbTestLastControlAddress==0);
  CHECK(UsbTestLastSetup[0]==0&&UsbTestLastSetup[1]==5&&UsbTestLastSetup[2]==1);
  CHECK(!UsbTestLastSetup[3]&&!UsbTestLastSetup[4]&&!UsbTestLastSetup[5]&&!UsbTestLastSetup[6]&&!UsbTestLastSetup[7]);
  CHECK(Address.Address==1&&UsbTestDevice.Address==1&&Slot->Context.Status==STATUS_SUCCESS&&Slot->CompletionCount==0);
  CHECK(!UsbTestStallCalls&&UsbTestDelayCalls==1&&UsbTestDelayInterval==-20000LL);
  UsbTestRunDpc();CHECK(Slot->CompletionCount==1&&Slot->CompletionStatus==STATUS_SUCCESS);
  UsbTestCoreResult=MusbStall;
  Request=UsbTestNewRequest(2,&Address);UsbAddressDevice(TEST_UCX,Request);UsbWork(TEST_WORKER);
  Slot=UsbTestFindRequest(Request);CHECK(UsbTestControlCalls==2&&!Address.Address&&UsbTestDevice.Address==1);
  UsbTestRunDpc();CHECK(Slot->CompletionCount==1&&!NT_SUCCESS(Slot->CompletionStatus));
  UsbTestCoreResult=MusbOk;Configure.Size=sizeof(Configure);Configure.UsbDevice=TEST_USBDEVICE;
  Configure.EndpointsToDisableCount=1;Configure.EndpointsToDisable=Endpoints;
  Before=UsbTestQueuePurges;Request=UsbTestNewRequest(3,&Configure);UsbConfigure(TEST_UCX,Request);UsbWork(TEST_WORKER);
  Slot=UsbTestFindRequest(Request);CHECK(UsbTestEndpoint.Stopped&&UsbTestQueuePurges==Before+2);
  UsbTestRunDpc();CHECK(Slot->CompletionCount==1&&Slot->CompletionStatus==STATUS_SUCCESS);
  Configure.EndpointsToDisableCount=0;Configure.EndpointsToEnableCount=1;Configure.EndpointsToEnable=Endpoints;
  UsbTestEndpoint.Toggle=1;Request=UsbTestNewRequest(4,&Configure);UsbConfigure(TEST_UCX,Request);UsbWork(TEST_WORKER);
  Slot=UsbTestFindRequest(Request);CHECK(!UsbTestEndpoint.Stopped&&UsbTestEndpoint.Toggle==0);
  UsbTestCheckStartReferencesDrained();
  UsbTestRunDpc();CHECK(Slot->CompletionCount==1&&Slot->CompletionStatus==STATUS_SUCCESS);
  /* USB 2.0 9.2.6.1: a request may take up to five seconds. */
  {
    URB ControlUrb={0};
    ControlUrb.UrbHeader.Function=URB_FUNCTION_CONTROL_TRANSFER;
    ControlUrb.UrbHeader.Length=sizeof(struct _URB_CONTROL_TRANSFER);
    ControlUrb.UrbControlTransfer.SetupPacket[0]=0x80;
    ControlUrb.UrbControlTransfer.SetupPacket[1]=6;
    Request=UsbTestNewRequest(6,&ControlUrb);ControlCalls=UsbTestControlCalls;
    UsbSubmit(UsbTestEndpoint.Incoming,Request,0,0,IOCTL_INTERNAL_USB_SUBMIT_URB);
    UsbWork(TEST_WORKER);UsbTestRunDpc();Slot=UsbTestFindRequest(Request);
    CHECK(UsbTestControlCalls==ControlCalls+1&&UsbTestLastSetup[0]==0x80);
    CHECK(Slot->CompletionCount==1&&Slot->CompletionStatus==STATUS_SUCCESS&&
          ControlUrb.UrbHeader.Status==USBD_STATUS_SUCCESS);
  }
  {
    URB ControlUrb={0};UCHAR Setup[8]={0x80,6,0,1,0,0,0,0};
    ControlUrb.UrbHeader.Function=URB_FUNCTION_CONTROL_TRANSFER;
    ControlUrb.UrbHeader.Length=sizeof(struct _URB_CONTROL_TRANSFER);
    ControlUrb.UrbControlTransfer.TransferBufferLength=0;
    RtlCopyMemory(ControlUrb.UrbControlTransfer.SetupPacket,Setup,sizeof(Setup));
    Request=UsbTestNewRequest(6,&ControlUrb);ControlCalls=UsbTestControlCalls;
    UsbSubmit(UsbTestEndpoint.Incoming,Request,0,0,IOCTL_INTERNAL_USB_SUBMIT_URB);
    CHECK(UsbTestFindQueue(UsbTestEndpoint.Pending)->Count==1&&UsbTestEndpoint.Inflight==1);
    Disable.Size=sizeof(Disable);Disable.UsbDevice=TEST_USBDEVICE;Disable.DefaultEndpoint=TEST_ENDPOINT;
    Request=UsbTestNewRequest(5,&Disable);Slot=UsbTestFindRequest(Request);UsbDisable(TEST_UCX,Request);
    CHECK(!UsbTestDevice.Enabled&&!UsbTestDevice.Address&&UsbTestEndpoint.Stopped);
    CHECK(UsbTestDevice.DisableRequest==Request&&Slot->CompletionCount==0&&Slot->References==1);
    CHECK(UsbTestControlCalls==ControlCalls&&UsbTestStopCount==2);
    DuplicateDisable=Disable;Request=UsbTestNewRequest(7,&DuplicateDisable);Slot=UsbTestFindRequest(Request);
    UsbDisable(TEST_UCX,Request);
    CHECK(Slot->CompletionCount==1&&Slot->CompletionStatus==STATUS_DEVICE_BUSY&&Slot->References==0);
    EarlyEnable.Size=sizeof(EarlyEnable);EarlyEnable.UsbDevice=TEST_USBDEVICE;EarlyEnable.DefaultEndpoint=TEST_ENDPOINT;
    Request=UsbTestNewRequest(7,&EarlyEnable);Slot=UsbTestFindRequest(Request);UsbEnable(TEST_UCX,Request);
    CHECK(Slot->CompletionCount==1&&Slot->CompletionStatus==STATUS_DEVICE_BUSY&&!UsbTestDevice.Enabled);
    CHECK(UsbTestDeviceReferences==0);
    UsbTestFireQueueStop(UsbTestEndpoint.Incoming);
    CHECK(UsbTestEndpoint.Inflight==1&&!UsbTestRequests[6].Context.Completed&&
        UsbTestFindQueue(UsbTestEndpoint.Pending)->Count==1&&UsbTestEndpointReferences==2);
    CHECK(UsbTestRequests[5].CompletionCount==0);
    UsbTestFireQueueStop(UsbTestEndpoint.Pending);
    CHECK(UsbTestEndpoint.Inflight==1&&UsbTestRequests[6].Context.Completed==1&&
        UsbTestRequests[6].CompletionCount==0&&UsbTestRequests[5].CompletionCount==0&&UsbTestEndpointReferences==2);
    UsbTestRunDpc();
    CHECK(UsbTestEndpoint.Inflight==0&&UsbTestDevice.DisableRequest==NULL);
    CHECK(UsbTestRequests[6].CompletionCount==1&&UsbTestRequests[6].CompletionStatus==STATUS_CANCELLED);
    CHECK(UsbTestRequests[5].CompletionCount==1&&UsbTestRequests[5].CompletionStatus==STATUS_SUCCESS);
    CHECK(UsbTestRequests[5].References==0&&UsbTestEndpoint.StopKind==0&&UsbTestEndpointReferences==0);
  }
  Enable.Size=sizeof(Enable);Enable.UsbDevice=TEST_USBDEVICE;Enable.DefaultEndpoint=TEST_ENDPOINT;
  Request=UsbTestNewRequest(5,&Enable);UsbEnable(TEST_UCX,Request);Slot=UsbTestFindRequest(Request);
  CHECK(Slot->CompletionCount==1&&Slot->CompletionStatus==STATUS_SUCCESS&&UsbTestDevice.Enabled&&!UsbTestEndpoint.Stopped);
  UsbTestCheckStartReferencesDrained();
  CHECK(UsbReserveAddress(&UsbTestHub)==2);
  UsbDeviceCleanup((WDFOBJECT)TEST_USBDEVICE);
  UsbDeviceCleanup((WDFOBJECT)TEST_TT_HUB);
  CHECK(UsbReserveAddress(&UsbTestHub)==1);
  UsbDeviceCleanup((WDFOBJECT)TEST_TT_HUB);
}

static VOID UsbTestEnableRejectsUnavailableEndpoint(VOID) {
  USBDEVICE_ENABLE Enable={0};WDFREQUEST Request;TEST_REQUEST_SLOT *Slot;
  PUCXENDPOINT_INIT Init=(PUCXENDPOINT_INIT)(ULONG_PTR)0x905;ULONG Starts;
  UsbTestInitController();UsbTestInitEndpoint(USB_ENDPOINT_TYPE_CONTROL,0,8,0);
  CHECK(UsbDefaultEndpointAdd(TEST_UCX,TEST_USBDEVICE,8,Init)==STATUS_SUCCESS);
  UsbTestDevice.Enabled=0;Starts=UsbTestQueueStarts;
  CHECK(UsbD0Exit(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_SUCCESS);
  CHECK(UsbTestController.Stopping&&!UsbTestController.Online);
  Enable.Size=sizeof(Enable);Enable.UsbDevice=TEST_USBDEVICE;Enable.DefaultEndpoint=TEST_ENDPOINT;
  Request=UsbTestNewRequest(0,&Enable);Slot=UsbTestFindRequest(Request);UsbEnable(TEST_UCX,Request);
  CHECK(Slot->CompletionCount==1&&Slot->CompletionStatus==STATUS_DEVICE_NOT_READY);
  CHECK(!UsbTestDevice.Enabled&&UsbTestEndpoint.Stopped&&UsbTestQueueStarts==Starts);

  UsbTestInitController();UsbTestInitEndpoint(USB_ENDPOINT_TYPE_CONTROL,0,8,0);
  CHECK(UsbDefaultEndpointAdd(TEST_UCX,TEST_USBDEVICE,8,Init)==STATUS_SUCCESS);
  UsbTestDevice.Enabled=0;UsbTestEndpoint.Dead=1;Starts=UsbTestQueueStarts;
  Request=UsbTestNewRequest(0,&Enable);Slot=UsbTestFindRequest(Request);UsbEnable(TEST_UCX,Request);
  CHECK(Slot->CompletionCount==1&&Slot->CompletionStatus==STATUS_DEVICE_NOT_READY);
  CHECK(!UsbTestDevice.Enabled&&UsbTestEndpoint.Stopped&&UsbTestQueueStarts==Starts);
  UsbEndpointCleanup((WDFOBJECT)TEST_ENDPOINT);
  UsbTestCheckStartReferencesDrained();
  Request=UsbTestNewRequest(1,&Enable);Slot=UsbTestFindRequest(Request);UsbEnable(TEST_UCX,Request);
  CHECK(Slot->CompletionCount==1&&Slot->CompletionStatus==STATUS_INVALID_PARAMETER);
  CHECK(!UsbTestDevice.Enabled&&UsbTestEndpoint.Stopped&&UsbTestQueueStarts==Starts);
  UsbTestCheckStartReferencesDrained();
}

/* QueueStart dispatch is permitted to run UsbSubmit inline. A synchronous
 * completion may reenter Disable, and its purge callbacks may reenter D0Exit.
 * The start owner must remain identifiable through both external calls. */
static VOID UsbTestInlineQueueStartDisableAndD0Exit(VOID) {
  USBDEVICE_ENABLE Enable={0};USBDEVICE_DISABLE Disable={0};
  WDFREQUEST EnableRequest,InlineRequest,DisableRequest;TEST_REQUEST_SLOT *EnableSlot,*InlineSlot,*DisableSlot;
  PUCXENDPOINT_INIT Init=(PUCXENDPOINT_INIT)(ULONG_PTR)0x906;
  UsbTestInitController();UsbTestInitEndpoint(USB_ENDPOINT_TYPE_CONTROL,0,8,0);
  CHECK(UsbDefaultEndpointAdd(TEST_UCX,TEST_USBDEVICE,8,Init)==STATUS_SUCCESS);
  UsbTestDevice.Enabled=0;
  Enable.Size=sizeof(Enable);Enable.UsbDevice=TEST_USBDEVICE;Enable.DefaultEndpoint=TEST_ENDPOINT;
  Disable.Size=sizeof(Disable);Disable.UsbDevice=TEST_USBDEVICE;Disable.DefaultEndpoint=TEST_ENDPOINT;
  EnableRequest=UsbTestNewRequest(0,&Enable);EnableSlot=UsbTestFindRequest(EnableRequest);
  InlineRequest=UsbTestNewRequest(1,NULL);InlineSlot=UsbTestFindRequest(InlineRequest);
  DisableRequest=UsbTestNewRequest(2,&Disable);DisableSlot=UsbTestFindRequest(DisableRequest);
  UsbTestQueueStartDispatchRequest=InlineRequest;
  UsbTestQueueStartDispatchCode=IOCTL_INTERNAL_USB_SUBMIT_URB;
  UsbTestReentrantDisableRequest=DisableRequest;
  UsbTestReenterDisableOnRequestComplete=TRUE;
  UsbTestReenterD0ExitOnQueueStop=TRUE;
  UsbEnable(TEST_UCX,EnableRequest);
  UsbTestCheckStartReferencesDrained();

  CHECK(UsbTestQueueStartDispatches==1&&!UsbTestEndpointLockHeld);
  CHECK(InlineSlot->CompletionCount==1&&InlineSlot->CompletionStatus==STATUS_NOT_SUPPORTED);
  CHECK(!UsbTestDevice.Enabled&&UsbTestEndpoint.Stopped&&UsbTestEndpoint.StopKind==USB_STOP_DEVICE_DISABLE);
  CHECK(UsbTestEndpoint.QueueStopIssued&&UsbTestEndpoint.Purges==2&&UsbTestEndpoint.Inflight==0);
  CHECK(EnableSlot->CompletionCount==1&&EnableSlot->CompletionStatus==STATUS_DEVICE_BUSY);
  CHECK(DisableSlot->CompletionCount==0&&DisableSlot->References==1);
  CHECK(UsbTestReentrantD0ExitStatus==STATUS_DEVICE_BUSY);
  CHECK(UsbTestController.Online&&!UsbTestController.Stopping);
  CHECK(UsbTestTimerStops==0&&UsbTestWorkFlushes==0&&UsbTestQueuePurges==0&&UsbTestDpcFlushes==0);
  CHECK(UsbTestController.QueueStartsActive==0&&UsbTestController.QueueStartsDrained.Header.SignalState==1);

  UsbTestFireQueueStop(UsbTestEndpoint.Incoming);
  CHECK(DisableSlot->CompletionCount==0&&UsbTestEndpoint.Purges==1);
  UsbTestFireQueueStop(UsbTestEndpoint.Pending);
  CHECK(DisableSlot->CompletionCount==1&&DisableSlot->CompletionStatus==STATUS_SUCCESS);
  CHECK(DisableSlot->References==0&&UsbTestEndpoint.StopKind==0&&!UsbTestEndpoint.QueueStopIssued);
  CHECK(UsbTestEndpoint.Stopped&&UsbTestEndpointReferences==0);
  UsbTestCheckStartReferencesDrained();
  CHECK(UsbD0Exit(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_SUCCESS);
  UsbTestCheckStartReferencesDrained();
  CHECK(!UsbTestController.Online&&UsbTestController.Stopping);
  CHECK(UsbTestTimerStops==1&&UsbTestWorkFlushes==1&&UsbTestDpcFlushes==1);
}

static VOID UsbTestControllerResetKeepsActiveStartForLaterDrain(VOID) {
  PUCXENDPOINT_INIT Init=(PUCXENDPOINT_INIT)(ULONG_PTR)0x908;
  UsbTestInitController();UsbTestInitEndpoint(USB_ENDPOINT_TYPE_CONTROL,0,8,0);
  CHECK(UsbDefaultEndpointAdd(TEST_UCX,TEST_USBDEVICE,8,Init)==STATUS_SUCCESS);
  UsbTestReenterControllerResetOnQueueStart=TRUE;
  UsbEndpointStart(TEST_UCX,TEST_ENDPOINT);
  UsbTestCheckStartReferencesDrained();
  CHECK(UsbTestControllerFailed==1&&UsbTestResetCompleteCalls==1);
  CHECK(UsbTestResetFailedOrder!=0&&UsbTestResetFailedOrder<UsbTestResetCompleteOrder);
  CHECK(UsbTestController.Stopping&&!UsbTestController.Online);
  CHECK(UsbTestController.QueueStartsActive==0&&UsbTestController.QueueStartsDrained.Header.SignalState==1);
  CHECK(!UsbTestEndpoint.StartListed&&!UsbTestEndpoint.QueueStartActive&&UsbTestEndpointReferences==0);
  CHECK(UsbTestTimerStops==0&&UsbTestWorkFlushes==0&&UsbTestQueuePurges==0&&UsbTestDpcFlushes==0);

  /* The reentrant callback left admission closed and ownership intact; normal
   * PnP teardown can drain queues after the active start unwinds. */
  CHECK(UsbD0Exit(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_SUCCESS);
  UsbTestCheckStartReferencesDrained();
  CHECK(UsbTestTimerStops==1&&UsbTestWorkFlushes==1&&UsbTestQueuePurges==4&&UsbTestDpcFlushes==1);
}

static VOID UsbTestD0ExitDrainsDelayedCompletionTimer(VOID) {
  USB_CONTROLLER *D=&UsbTestController;
  ULONG Waits;
  UsbTestInitController();
  D->Stopping=1;D->Online=0;
  for(ULONG I=0;I<USB_COMPLETION_BATCH+8U;I++) UsbRootControl(TEST_ROOTHUB,UsbTestNewRequest(I,NULL));
  CHECK(UsbTestDpcQueued==1&&!D->CompletionDrained.Header.SignalState);
  UsbTestRunDpc();
  CHECK(D->CompletionScheduled&&!D->CompletionDrained.Header.SignalState&&
        UsbTestTimerArms==1&&UsbTestDpcQueued==1);
  Waits=UsbTestCompletionWaits;
  CHECK(UsbD0Exit(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_SUCCESS);
  CHECK(UsbTestCompletionWaits==Waits+1&&D->CompletionDrained.Header.SignalState&&
        !D->CompletionCount&&!UsbTestDpcQueued);
  for(ULONG I=0;I<USB_COMPLETION_BATCH+8U;I++) CHECK(UsbTestRequests[I].CompletionCount==1);
}
static VOID UsbTestCompletionDpcBound(VOID) {
  USB_CONTROLLER *D=&UsbTestController;
  WDFREQUEST First,Second;
  UsbTestInitController();
  D->Stopping=1;D->Online=0; // Admission refuses every request.
  First=UsbTestNewRequest(0,NULL);Second=UsbTestNewRequest(1,NULL);
  UsbRootControl(TEST_ROOTHUB,First);
  CHECK(UsbTestDpcQueued==1&&!UsbTestFindRequest(First)->CompletionCount);
  UsbTestResubmitOnDpcComplete=Second;
  UsbTestRunDpc();
  // The resubmission is not completed in the same DPC; a timer round follows.
  CHECK(UsbTestFindRequest(First)->CompletionCount==1&&!UsbTestFindRequest(Second)->CompletionCount);
  CHECK(UsbTestTimerArms==1&&UsbTestDpcQueued==1&&D->CompletionScheduled);
  UsbTestRunDpc();
  CHECK(UsbTestFindRequest(Second)->CompletionCount==1&&UsbTestTimerArms==1&&UsbTestDpcQueued==0);
  CHECK(UsbTestFindRequest(Second)->CompletionStatus==STATUS_DEVICE_NOT_READY);

  /* A long queue (a network adapter refused with all its receives queued)
   * is completed USB_COMPLETION_BATCH at a time, a timer tick apart. */
  UsbTestInitController();
  D->Stopping=1;D->Online=0;
  for(ULONG I=0;I<USB_COMPLETION_BATCH+8U;I++) UsbRootControl(TEST_ROOTHUB,UsbTestNewRequest(I,NULL));
  CHECK(UsbTestDpcQueued==1&&!UsbTestTimerArms);
  UsbTestRunDpc();
  for(ULONG I=0;I<USB_COMPLETION_BATCH+8U;I++)
    CHECK(UsbTestRequests[I].CompletionCount==(I<USB_COMPLETION_BATCH?1U:0U));
  CHECK(UsbTestTimerArms==1&&UsbTestDpcQueued==1&&D->CompletionScheduled);
  UsbTestRunDpc();
  for(ULONG I=0;I<USB_COMPLETION_BATCH+8U;I++) CHECK(UsbTestRequests[I].CompletionCount==1);
  CHECK(UsbTestTimerArms==1&&!UsbTestDpcQueued&&!D->CompletionCount);

  // A new arrival must not bypass a timer dispatched for a previous refusal.
  UsbTestInitController();
  D->Stopping=1;D->Online=0;
  First=UsbTestNewRequest(0,NULL);Second=UsbTestNewRequest(1,NULL);
  UsbRootControl(TEST_ROOTHUB,First);
  UsbTestResubmitOnDpcComplete=Second;
  UsbTestRunDpc();
  UsbRootControl(TEST_ROOTHUB,UsbTestNewRequest(2,NULL));
  CHECK(UsbTestDpcQueued==1&&UsbTestTimerArms==1&&D->CompletionCount==2);
  UsbTestRunDpc();
  CHECK(!D->CompletionCount&&!UsbTestDpcQueued&&UsbTestDpcCompletes==3);

  // Simulate expensive client completions. Budget exhaustion preserves the
  // rest of the detached batch ahead of a nested submission.
  UsbTestInitController();
  D->Stopping=1;D->Online=0;
  UsbTestCompletionUs=45;
  for(ULONG I=0;I<5;I++) UsbRootControl(TEST_ROOTHUB,UsbTestNewRequest(I,NULL));
  UsbTestResubmitOnDpcComplete=UsbTestNewRequest(5,NULL);
  UsbTestRunDpc();
  CHECK(UsbTestDpcCompletes==2&&D->CompletionCount==4&&UsbTestTimerArms==1);
  CHECK(UsbTestRequests[0].CompletionCount&&UsbTestRequests[1].CompletionCount);
  CHECK(!UsbTestRequests[2].CompletionCount&&!UsbTestRequests[5].CompletionCount);
  UsbTestRunDpc();
  CHECK(UsbTestDpcCompletes==4&&D->CompletionCount==2&&UsbTestTimerArms==2);
  CHECK(UsbTestRequests[2].CompletionCount&&UsbTestRequests[3].CompletionCount);
  CHECK(!UsbTestRequests[4].CompletionCount&&!UsbTestRequests[5].CompletionCount);
  UsbTestRunDpc();
  CHECK(UsbTestDpcCompletes==6&&!D->CompletionCount&&!UsbTestDpcQueued);
  UsbRootControl(TEST_ROOTHUB,UsbTestNewRequest(6,NULL));
  CHECK(UsbTestDpcQueued==1);
  UsbTestRunDpc();
  CHECK(UsbTestDpcCompletes==7&&!D->CompletionCount&&!UsbTestDpcQueued);
  CHECK(!D->CompletionScheduled&&D->DpcRuns==4&&D->DpcBudgetYields==2&&D->DpcMaxUs==90);
  // Cleanup can arrive while the next batch is pending on a timer.
  UsbTestInitController();
  D->Stopping=1;D->Online=0;
  for(ULONG I=0;I<USB_COMPLETION_BATCH+1U;I++) UsbRootControl(TEST_ROOTHUB,UsbTestNewRequest(I,NULL));
  UsbTestRunDpc();
  CHECK(D->CompletionScheduled&&!D->CompletionDrained.Header.SignalState);
  UsbCleanup((WDFOBJECT)TEST_DEVICE);
  CHECK(!D->CompletionScheduled&&D->CompletionDrained.Header.SignalState==1);
  CHECK(!UsbTestDpcQueued&&!D->CompletionCount&&UsbTestDpcCompletes==USB_COMPLETION_BATCH+1U);
}

static VOID UsbTestRetainedControllerReset(VOID) {
  USB_CONTROLLER *D=&UsbTestController;
  PULONG L1Mask=(PULONG)(UsbTestRegisters+USB_REG_L1INTM);
  PUCXENDPOINT_INIT Init=(PUCXENDPOINT_INIT)(ULONG_PTR)0x90a;

  for(TEST_RESET_CASE Case=ResetPogo;Case<=ResetWaitingForVbus;++Case) {
    BOOLEAN Typec=Case==ResetTypecLostFifo || Case==ResetChangedCc;
    /* Only the live controller decides. A sideband route, clock or CC sample
     * that is unavailable or different does not prevent the recovery. */
    BOOLEAN Recovered=Case!=ResetVbusLost && Case!=ResetStopping && Case!=ResetWaitingForVbus;
    BOOLEAN ResetWritten=Case!=ResetWaitingForVbus;
    WDFREQUEST OldTransfer,OldRoot;

    UsbTestInitController();UsbTestFillResources();
    UsbTestResetCase=Case;
    CHECK(UsbPrepare(TEST_DEVICE,TEST_RAW_RESOURCES,TEST_TRANSLATED_RESOURCES)==STATUS_SUCCESS);
    D->Phy=(PUCHAR)UsbTestPhy;D->PhyBytes=MTK_MUSB_PLATFORM_PHY_BYTES;
    UsbTestPhy[MTK_MUSB_PLATFORM_PHY_ACR1/4]=0x009c4400;
    UsbTestPhy[MTK_MUSB_PLATFORM_PHY_ACR6/4]=0x50100475;
    UsbTestPhy[MTK_MUSB_PLATFORM_PHY_DTM0/4]=0x02000000;
    UsbTestPhy[MTK_MUSB_PLATFORM_PHY_DTM1/4]=0x00003f2d;
    UsbTestFillHandoff();
    UsbTestHandoff[1]=USB_HANDOFF_REVISION_POWER_PATH;
    UsbTestHandoff[2]=Typec?USB_HANDOFF_FLAGS_TYPEC_SOURCE:USB_HANDOFF_FLAGS_ID_LOW_HUB_POWER;
    UsbTestExpectedCoreFlags=UsbTestHandoff[2];
    UsbTestHandoff[12]=UsbTestExpectedAdoptStatus=MUSB_PORT_POWER|MUSB_PORT_ENABLE|MUSB_PORT_CONNECTION;
    UsbTestHandoff[15]=Typec?USB_HANDOFF_PATH_TYPEC_SOURCE:USB_HANDOFF_PATH_ID_LOW_HUB_POWER;
    UsbTestRouteStatus=STATUS_SUCCESS;UsbTestRouteReply=1;
    UsbTestTypecStatus=STATUS_SUCCESS;UsbTestTypecSample=0x0105020c;
    UsbTestUseRealPort=TRUE;
    UsbTestRegisters[USB_DEVCTL_REGISTER]=0x5d;
    UsbTestRegisters[USB_REG_POWER]=0x21;
    UsbTestRegisters[0x74]=0x08;UsbTestRegisters[0x75]=0x61;
    *L1Mask=0xa00f;
    CHECK(UsbD0Entry(TEST_DEVICE,WdfPowerDeviceD3Final)==STATUS_SUCCESS);
    UsbTestStartPortInterrupt(WdfPowerDeviceD3Final);
    UsbWork(TEST_WORKER);
    CHECK(D->InterruptUnmasked && *L1Mask==0x0004);

    UsbTestInitEndpoint(USB_ENDPOINT_TYPE_CONTROL,0,8,0);
    CHECK(UsbDefaultEndpointAdd(TEST_UCX,TEST_USBDEVICE,8,Init)==STATUS_SUCCESS);
    UsbEndpointStart(TEST_UCX,TEST_ENDPOINT);
    UsbTestDevice.Address=11;UsbTestEndpoint.Toggle=1;
    OldTransfer=UsbTestNewRequest(0,NULL);
    UsbEnqueue(D,&UsbTestEndpoint,OldTransfer,JobTransfer,NULL,UsbTestEndpoint.Pending);
    OldRoot=UsbTestNewRequest(1,NULL);UsbRootInterrupt(TEST_ROOTHUB,OldRoot);
    CHECK(!UsbTestFindRequest(OldTransfer)->CompletionCount && !UsbTestFindRequest(OldRoot)->CompletionCount);

    if(Case==ResetNoClock) UsbTestClockIdentity=0;
    if(Case==ResetNoRoute) UsbTestRouteReply=0;
    if(Case==ResetChangedCc) UsbTestTypecSample=0x0105080c;
    if(Case==ResetBusyDma) UsbTestRegisters[0x214]=1;
    if(Case==ResetWaitingForVbus) D->WaitingForVbus=TRUE;
    UsbControllerReset(TEST_UCX);
    UsbTestRunDpc();
    CHECK(UsbTestFindRequest(OldTransfer)->CompletionCount==1 &&
          UsbTestFindRequest(OldTransfer)->CompletionStatus==STATUS_CANCELLED &&
          UsbTestFindRequest(OldRoot)->CompletionCount==1 &&
          UsbTestFindRequest(OldRoot)->CompletionStatus==STATUS_CANCELLED);
    CHECK(UsbTestSwResetWrites==ResetWritten && UsbTestDelayCalls==ResetWritten &&
          UsbTestDevctlWrites==0);
    CHECK(UsbTestResetCompleteCalls==1 && UsbTestControllerFailed==!Recovered);
    CHECK(D->Online==Recovered && D->Stopping==!Recovered && !D->WaitingForVbus);
    CHECK(!UsbTestFindQueue(UsbTestEndpoint.Pending)->Started &&
          !UsbTestFindQueue(UsbTestEndpoint.Incoming)->Started);
    CHECK(UsbTestFindQueue(D->RootInterrupt)->Started==Recovered &&
          UsbTestFindQueue(D->Management)->Started==Recovered);
    if(Case==ResetReentrantPower) CHECK(UsbTestReentrantD0ExitStatus==STATUS_DEVICE_BUSY);
    if(Recovered) {
      CHECK(!UsbTestDevice.Address && !UsbTestDevice.Enabled && UsbTestEndpoint.Stopped && !UsbTestEndpoint.Toggle);
      CHECK(UsbTestRegisters[USB_REG_POWER]==0x21 && D->Core.State==MUSB_HOST_STATE_OPERATIONAL);
      CHECK(D->Core.PortPowerLost && D->Core.PortChangeStatus&MUSB_PORT_CHANGE_CONNECTION);
      CHECK(*L1Mask==0x0000 && !D->InterruptUnmasked);
      UsbTimer(TEST_TIMER);UsbWork(TEST_WORKER);
      CHECK(D->InterruptUnmasked && *L1Mask==0x0004);
      CHECK(D->Core.PortStatus==MUSB_PORT_POWER && UsbTestUcxRootChanged==1);
      UsbWork(TEST_WORKER);
      CHECK(UsbTestUcxRootChanged==1);
    } else {
      CHECK(UsbTestResetFailedOrder<UsbTestResetCompleteOrder);
    }
    UsbTestStopPortInterrupt(WdfPowerDeviceD3Final);
    CHECK(UsbD0Exit(TEST_DEVICE,WdfPowerDeviceD3Final)==STATUS_SUCCESS);
    UsbTestPnpRelease();
    CHECK(!D->Interrupt && !D->Registers);
  }
}

static VOID UsbTestPowerDownWaitsForReset(VOID) {
  USB_CONTROLLER *D=&UsbTestController;
  UsbTestInitController();
  D->ResetThread=UsbTestThread;KeClearEvent(&D->ResetDrained);D->InterruptReady=TRUE;
  CHECK(UsbD0PreInterruptsDisabled(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_DEVICE_BUSY);
  CHECK(D->InterruptReady && !D->LeavingD0 && !D->Stopping);
  D->ResetThread=(PETHREAD)(ULONG_PTR)0x708;
  UsbTestResetCanDrain=TRUE;
  CHECK(UsbD0PreInterruptsDisabled(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_SUCCESS);
  CHECK(UsbTestResetWaits==1 && !D->InterruptReady && D->LeavingD0 && D->Stopping);
}

/* UCX reports that a device reset already occurred. The callback only mirrors
 * address/toggle state; it must not enable a disabled device or claim MMIO. */
static VOID UsbTestResetDeviceAdmissionAndState(VOID) {
  USBDEVICE_RESET Reset={0};WDFREQUEST Request;TEST_REQUEST_SLOT *Slot;ULONG Writes,CoreStates;
  PUCXENDPOINT_INIT Init=(PUCXENDPOINT_INIT)(ULONG_PTR)0x907;
  UsbTestInitController();UsbTestInitEndpoint(USB_ENDPOINT_TYPE_CONTROL,0,8,0);
  CHECK(UsbDefaultEndpointAdd(TEST_UCX,TEST_USBDEVICE,8,Init)==STATUS_SUCCESS);
  Reset.Size=sizeof(Reset);Reset.UsbDevice=TEST_USBDEVICE;
  Writes=UsbTestMmioWrites;CoreStates=UsbTestCoreStateCalls;

  UsbTestDevice.Enabled=0;UsbTestDevice.Address=0;UsbTestEndpoint.Stopped=1;UsbTestEndpoint.Toggle=1;
  Request=UsbTestNewRequest(0,&Reset);Slot=UsbTestFindRequest(Request);UsbResetDevice(TEST_UCX,Request);
  CHECK(Slot->CompletionCount==1&&Slot->CompletionStatus==STATUS_SUCCESS);
  CHECK(!UsbTestDevice.Enabled&&UsbTestEndpoint.Stopped&&!UsbTestEndpoint.Toggle);
  CHECK(UsbTestMmioWrites==Writes&&UsbTestCoreStateCalls==CoreStates);

  UsbTestDevice.Enabled=1;UsbTestDevice.Address=23;UsbTestEndpoint.Stopped=0;UsbTestEndpoint.Toggle=1;
  Request=UsbTestNewRequest(1,&Reset);Slot=UsbTestFindRequest(Request);UsbResetDevice(TEST_UCX,Request);
  CHECK(Slot->CompletionCount==1&&Slot->CompletionStatus==STATUS_SUCCESS);
  CHECK(UsbTestDevice.Enabled&&UsbTestDevice.Address==0&&!UsbTestEndpoint.Stopped&&!UsbTestEndpoint.Toggle);
  CHECK(UsbTestMmioWrites==Writes&&UsbTestCoreStateCalls==CoreStates);

  UsbTestDevice.Address=31;UsbTestEndpoint.Toggle=1;UsbTestEndpoint.Inflight=1;
  Request=UsbTestNewRequest(2,&Reset);Slot=UsbTestFindRequest(Request);UsbResetDevice(TEST_UCX,Request);
  CHECK(Slot->CompletionCount==1&&Slot->CompletionStatus==STATUS_DEVICE_BUSY);
  CHECK(UsbTestDevice.Address==31&&UsbTestDevice.Enabled&&UsbTestEndpoint.Toggle==1);
  UsbTestEndpoint.Inflight=0;UsbTestDevice.DisableRequest=(WDFREQUEST)(ULONG_PTR)0xdead;
  Request=UsbTestNewRequest(3,&Reset);Slot=UsbTestFindRequest(Request);UsbResetDevice(TEST_UCX,Request);
  CHECK(Slot->CompletionCount==1&&Slot->CompletionStatus==STATUS_DEVICE_BUSY);
  CHECK(UsbTestDevice.Address==31&&UsbTestDevice.Enabled&&UsbTestEndpoint.Toggle==1);
  UsbTestDevice.DisableRequest=NULL;UsbTestController.Stopping=1;UsbTestController.Online=0;
  Request=UsbTestNewRequest(4,&Reset);Slot=UsbTestFindRequest(Request);UsbResetDevice(TEST_UCX,Request);
  CHECK(Slot->CompletionCount==1&&Slot->CompletionStatus==STATUS_DEVICE_NOT_READY);
  CHECK(UsbTestDevice.Address==31&&UsbTestDevice.Enabled&&UsbTestEndpoint.Toggle==1);
  Request=UsbTestNewRequest(5,&Reset);Slot=UsbTestFindRequest(Request);UsbResetDevice((UCXCONTROLLER)(ULONG_PTR)0x999,Request);
  CHECK(Slot->CompletionCount==1&&Slot->CompletionStatus==STATUS_INVALID_PARAMETER);
  CHECK(UsbTestDevice.Address==31&&UsbTestDevice.Enabled&&UsbTestEndpoint.Toggle==1);
  CHECK(UsbTestMmioWrites==Writes&&UsbTestCoreStateCalls==CoreStates);
}

static VOID UsbTestCleanupBeforeLockCreate(VOID) {
  UsbTestInitController();UsbTestController.EndpointLock=NULL;
  UsbCleanup((WDFOBJECT)TEST_DEVICE);
  CHECK(UsbTestController.Stopping&&!UsbTestController.Online&&UsbTestDpcFlushes==1);
  CHECK(UsbTestDeviceReferences==0);
}

static VOID UsbTestDisableRejectsWrongEndpoint(VOID) {
  USBDEVICE_DISABLE Disable={0};WDFREQUEST Request;TEST_REQUEST_SLOT *Slot;
  UsbTestInitController();UsbTestInitEndpoint(USB_ENDPOINT_TYPE_CONTROL,0,8,0);
  Disable.Size=sizeof(Disable);Disable.UsbDevice=TEST_USBDEVICE;Disable.DefaultEndpoint=TEST_ENDPOINT;
  UsbTestEndpoint.Incoming=TEST_MANAGEMENT;UsbTestEndpoint.Pending=TEST_ROOT_INTERRUPT;
  UsbTestDevice.DefaultEndpoint=NULL;
  Request=UsbTestNewRequest(0,&Disable);Slot=UsbTestFindRequest(Request);UsbDisable(TEST_UCX,Request);
  CHECK(Slot->CompletionCount==1&&Slot->CompletionStatus==STATUS_INVALID_PARAMETER);
  CHECK(UsbTestDevice.Enabled&&UsbTestEndpoint.Inflight==0&&UsbTestStopCount==0);
  Disable.UsbDevice=TEST_TT_HUB;UsbTestHub.Controller=&UsbTestController;UsbTestHub.Handle=TEST_TT_HUB;
  Request=UsbTestNewRequest(1,&Disable);Slot=UsbTestFindRequest(Request);UsbDisable(TEST_UCX,Request);
  CHECK(Slot->CompletionCount==1&&Slot->CompletionStatus==STATUS_INVALID_PARAMETER);
  CHECK(UsbTestDevice.Enabled&&UsbTestStopCount==0);
}

static VOID UsbTestDisableWaitsForInflight(VOID) {
  USBDEVICE_DISABLE Disable={0};URB Urb={0};UCHAR Setup[8]={0x80,6,0,1,0,0,0,0};
  WDFREQUEST Transfer,DisableRequest;USB_REQUEST *Active=NULL;TEST_REQUEST_SLOT *DisableSlot;
  PUCXENDPOINT_INIT Init=(PUCXENDPOINT_INIT)(ULONG_PTR)0x904;
  UsbTestInitController();UsbTestInitEndpoint(USB_ENDPOINT_TYPE_CONTROL,0,8,0);
  CHECK(UsbDefaultEndpointAdd(TEST_UCX,TEST_USBDEVICE,8,Init)==STATUS_SUCCESS);
  UsbEndpointStart(TEST_UCX,TEST_ENDPOINT);
  UsbTestCheckStartReferencesDrained();
  Urb.UrbHeader.Function=URB_FUNCTION_CONTROL_TRANSFER;Urb.UrbHeader.Length=sizeof(struct _URB_CONTROL_TRANSFER);
  RtlCopyMemory(Urb.UrbControlTransfer.SetupPacket,Setup,sizeof(Setup));
  Transfer=UsbTestNewRequest(0,&Urb);
  CHECK(UsbNewRequest(&UsbTestController,&UsbTestEndpoint,Transfer,JobTransfer,&Urb,&Active)==STATUS_SUCCESS);
  UsbTestController.Active=Active;UsbTestController.ActiveEndpoint=&UsbTestEndpoint;
  Disable.Size=sizeof(Disable);Disable.UsbDevice=TEST_USBDEVICE;Disable.DefaultEndpoint=TEST_ENDPOINT;
  DisableRequest=UsbTestNewRequest(1,&Disable);DisableSlot=UsbTestFindRequest(DisableRequest);
  UsbDisable(TEST_UCX,DisableRequest);
  CHECK(UsbCancelled(&UsbTestController)&&DisableSlot->CompletionCount==0);
  UsbTestFireQueueStop(UsbTestEndpoint.Incoming);UsbTestFireQueueStop(UsbTestEndpoint.Pending);
  CHECK(DisableSlot->CompletionCount==0&&UsbTestEndpoint.Inflight==1);
  UsbTestController.Active=NULL;UsbTestController.ActiveEndpoint=NULL;
  UsbFinish(Active,STATUS_CANCELLED,USBD_STATUS_CANCELED,0);
  CHECK(DisableSlot->CompletionCount==0);
  UsbTestRunDpc();
  CHECK(DisableSlot->CompletionCount==1&&DisableSlot->CompletionStatus==STATUS_SUCCESS);
  CHECK(UsbTestEndpoint.Inflight==0&&UsbTestEndpointReferences==0&&DisableSlot->References==0);
}

static VOID UsbTestDeviceEnumeration(VOID) {
  UCXUSBDEVICE_INFO Info;ULONG Speed;PUCXUSBDEVICE_INIT Init=(PUCXUSBDEVICE_INIT)(ULONG_PTR)0x430;
  UsbTestInitController();memset(&Info,0,sizeof(Info));Info.Size=sizeof(Info);
  Info.PortPath.Size=sizeof(Info.PortPath);Info.PortPath.PortPathDepth=2;
  Info.PortPath.TTHubDepth=1;Info.PortPath.PortPath[0]=1;Info.PortPath.PortPath[1]=3;Info.TtHub=TEST_TT_HUB;
  for(Speed=UsbLowSpeed;Speed<=UsbHighSpeed;Speed++) {
    Info.DeviceSpeed=(USB_DEVICE_SPEED)Speed;
    CHECK(UsbDeviceAdd(TEST_UCX,&Info,Init)==STATUS_SUCCESS);
    CHECK(UsbTestDevice.Controller==&UsbTestController&&UsbTestDevice.Handle==TEST_USBDEVICE);
    CHECK(UsbTestDevice.Speed==Info.DeviceSpeed&&UsbTestDevice.TtHub==TEST_TT_HUB&&!UsbTestDevice.Enabled);
    CHECK(UsbTestDevice.Path.PortPathDepth==2&&UsbTestDevice.Path.TTHubDepth==1&&UsbTestDevice.Path.PortPath[1]==3);
  }
  CHECK(UsbTestDeviceCreates==3&&UsbTestDeviceCallbacks==3);
  Info.DeviceSpeed=UsbSuperSpeed;CHECK(UsbDeviceAdd(TEST_UCX,&Info,Init)==STATUS_NOT_SUPPORTED);
  Info.DeviceSpeed=UsbFullSpeed;Info.PortPath.PortPath[0]=2;
  CHECK(UsbDeviceAdd(TEST_UCX,&Info,Init)==STATUS_NOT_SUPPORTED);
  Info.PortPath.PortPath[0]=1;Info.PortPath.PortPathDepth=0;
  CHECK(UsbDeviceAdd(TEST_UCX,&Info,Init)==STATUS_NOT_SUPPORTED);
  Info.PortPath.PortPathDepth=MAX_USB_DEVICE_DEPTH+1;
  CHECK(UsbDeviceAdd(TEST_UCX,&Info,Init)==STATUS_NOT_SUPPORTED);
  Info.PortPath.PortPathDepth=2;CHECK(UsbDeviceAdd(TEST_UCX,&Info,NULL)==STATUS_NOT_SUPPORTED);
  CHECK(UsbTestDeviceCreates==3&&UsbTestDeviceCallbacks==3);
  UsbTestDeviceCreateStatus=STATUS_INSUFFICIENT_RESOURCES;
  CHECK(UsbDeviceAdd(TEST_UCX,&Info,Init)==STATUS_INSUFFICIENT_RESOURCES);
  CHECK(UsbTestDeviceCreates==4&&UsbTestDeviceCallbacks==4);
}
static VOID UsbTestHostIoctls(VOID) {
  WDFREQUEST Request;TEST_REQUEST_SLOT *Slot;
  UsbTestInitController();Request=UsbTestNewRequest(0,NULL);Slot=UsbTestFindRequest(Request);
  UsbTestIoctlHandled=TRUE;UsbIoControl(TEST_MANAGEMENT,Request,64,8,IOCTL_USB_GET_ROOT_HUB_NAME);
  CHECK(UsbTestIoctlCalls==1&&Slot->CompletionCount==0);
  Request=UsbTestNewRequest(1,NULL);Slot=UsbTestFindRequest(Request);UsbTestIoctlHandled=FALSE;
  UsbIoControl(TEST_MANAGEMENT,Request,64,8,IOCTL_USB_GET_ROOT_HUB_NAME);
  CHECK(UsbTestIoctlCalls==2&&Slot->CompletionCount==1&&Slot->CompletionStatus==STATUS_NOT_SUPPORTED);
  ULONG Writes=UsbTestDiagWrites,Reads=UsbTestMmioReads;
  UsbTestController.Published.Works=0x100000005ULL;
  UsbTestController.Published.BusyUs=210;
  UsbTestController.Published.SpinUs=110;
  UsbTestController.IsrClaims=12;
  for(ULONG I=0;I<4;I++) {
    Request=UsbTestNewRequest(I+2,I==2?NULL:&UsbTestStats);
    Slot=UsbTestFindRequest(Request);
    UsbIoControl(TEST_MANAGEMENT,Request,I?sizeof(UsbTestStats):4,I==1?8:0,IOCTL_MTK_USB_READ_STATS);
    CHECK(Slot->CompletionCount==1);
    CHECK(Slot->CompletionStatus==(I==1?STATUS_INVALID_PARAMETER:I==3?STATUS_SUCCESS:STATUS_BUFFER_TOO_SMALL));
    CHECK(Slot->CompletionInformation==(I==3?sizeof(UsbTestStats):0));
  }
  CHECK(UsbTestStats.Version==MTK_USB_STATS_VERSION && UsbTestStats.Size==64 && !UsbTestStats.Reserved);
  CHECK(UsbTestStats.Works==0x100000005ULL && UsbTestStats.BusyUs==210 && UsbTestStats.SpinUs==110);
  CHECK(UsbTestStats.Interrupts==12 && UsbTestIoctlCalls==2 && Reads==UsbTestMmioReads &&
        Writes==UsbTestDiagWrites && !UsbTestWorkEnqueues);
}
static VOID UsbTestAddAndInterface(VOID) {
  NTSTATUS Status;ULONG Fail;
  UsbTestInitController();memset(&UsbTestController,0,sizeof(UsbTestController));UsbTestAddActive=1;
  Status=UsbAdd(NULL,(PWDFDEVICE_INIT)(ULONG_PTR)0x400);
  CHECK(Status==STATUS_SUCCESS&&UsbTestIdleAssignments==0&&UsbTestInterfaceCalls==3&&
        UsbTestQueueCreates==3&&UsbTestAccQueries==1&&UsbTestDevicePortQueries==1);
  MTK_TYPEC_DEVICE_PORT_STATE Port={sizeof(Port)};
  CHECK(UsbTestDevicePortInterface.Query(UsbTestDevicePortInterface.Header.Context,&Port)==STATUS_DEVICE_NOT_READY);
  CHECK(UsbTestPowerCallbacks.EvtDevicePrepareHardware==UsbPrepare&&UsbTestPowerCallbacks.EvtDeviceReleaseHardware==UsbRelease);
  CHECK(UsbTestPowerCallbacks.EvtDeviceD0Entry==UsbD0Entry&&UsbTestPowerCallbacks.EvtDeviceD0Exit==UsbD0Exit);
  CHECK(UsbTestPowerCallbacks.EvtDeviceD0EntryPostInterruptsEnabled==UsbD0PostInterruptsEnabled &&
        UsbTestPowerCallbacks.EvtDeviceD0ExitPreInterruptsDisabled==UsbD0PreInterruptsDisabled);
  CHECK(UsbTestController.Stopping&&!UsbTestController.Online);
  UsbTestInitController();memset(&UsbTestController,0,sizeof(UsbTestController));UsbTestAddActive=1;UsbTestInterfaceStatus=STATUS_ACCESS_DENIED;
  CHECK(UsbAdd(NULL,(PWDFDEVICE_INIT)(ULONG_PTR)0x400)==STATUS_ACCESS_DENIED&&UsbTestInterfaceCalls==1);
  UsbTestInitController();memset(&UsbTestController,0,sizeof(UsbTestController));UsbTestAddActive=1;
  UsbTestAccQueryStatus=STATUS_INSUFFICIENT_RESOURCES;
  CHECK(UsbAdd(NULL,(PWDFDEVICE_INIT)(ULONG_PTR)0x400)==STATUS_INSUFFICIENT_RESOURCES&&
        UsbTestAccQueries==1&&UsbTestInterfaceCalls==0);
  UsbTestInitController();memset(&UsbTestController,0,sizeof(UsbTestController));UsbTestAddActive=1;
  UsbTestDevicePortQueryStatus=STATUS_INSUFFICIENT_RESOURCES;
  CHECK(UsbAdd(NULL,(PWDFDEVICE_INIT)(ULONG_PTR)0x400)==STATUS_SUCCESS&&UsbTestDevicePortQueries==1&&
        UsbTestInterfaceCalls==2);
  for(Fail=1;Fail<=3;Fail++) {
    UsbTestInitController();memset(&UsbTestController,0,sizeof(UsbTestController));UsbTestAddActive=1;UsbTestQueueCreateFailAt=Fail;
    CHECK(UsbAdd(NULL,(PWDFDEVICE_INIT)(ULONG_PTR)0x400)==STATUS_INSUFFICIENT_RESOURCES);
    CHECK(UsbTestQueueCreates==Fail&&UsbTestInterfaceCalls==0);
  }
}
static VOID UsbTestAccClientCallback(PVOID Context,const MTK_TYPEC_ACCESSORY_STATE *State) {
  CHECK(Context==&UsbTestAccSeen&&State&&State->Size==sizeof(*State));
  // PASSIVE_LEVEL, no MtkUsb lock held, and Unregister would wait for it.
  CHECK(UsbTestIrql==PASSIVE_LEVEL&&UsbTestController.AccLock==0&&UsbTestController.AccBusy);
  CHECK(!UsbTestController.AccIdle.Header.SignalState);
  CHECK(State->Sequence==UsbTestAccSeen.Sequence+1U);
  UsbTestAccSeen=*State;UsbTestAccCallbacks++;UsbTestClock+=UsbTestAccCallbackUs;
}
static VOID UsbTestAccessoryInterface(VOID) {
  MTK_TYPEC_ACCESSORY_CLIENT Client;MTK_TYPEC_ACCESSORY_STATE State;
  MTK_TYPEC_ACCESSORY_INTERFACE *I=&UsbTestAccInterface;ULONGLONG Token=0,Other=0;PVOID C;LONG Refs;
  USB_CONTROLLER *D=&UsbTestController;
  UsbTestInitController();memset(&UsbTestController,0,sizeof(UsbTestController));UsbTestAddActive=1;
  CHECK(UsbAdd(NULL,(PWDFDEVICE_INIT)(ULONG_PTR)0x400)==STATUS_SUCCESS&&UsbTestAccQueries==1);
  C=I->Header.Context;
  // Before the port runs: None, stopped, sequence 1.
  memset(&State,0,sizeof(State));State.Size=sizeof(State);
  CHECK(I->QueryState(C,&State)==STATUS_SUCCESS&&State.Size==sizeof(State)&&State.Sequence==1&&
        State.Kind==MtkTypecAccessoryNone&&State.Flags==MTK_TYPEC_ACCESSORY_STOPPED);
  State.Size=sizeof(State)-1U;CHECK(I->QueryState(C,&State)==STATUS_INVALID_PARAMETER);
  Refs=UsbTestDeviceReferences;I->Header.InterfaceReference(C);CHECK(UsbTestDeviceReferences==Refs+1);
  I->Header.InterfaceDereference(C);CHECK(UsbTestDeviceReferences==Refs);
  // Register: checked arguments, PASSIVE_LEVEL, one client, the current state.
  memset(&Client,0,sizeof(Client));Client.Size=sizeof(Client);Client.Context=&UsbTestAccSeen;
  State.Size=sizeof(State);
  CHECK(I->Register(C,&Client,&Token,&State)==STATUS_INVALID_PARAMETER);
  Client.StateChanged=UsbTestAccClientCallback;
  State.Size=0;CHECK(I->Register(C,&Client,&Token,&State)==STATUS_INVALID_PARAMETER);
  State.Size=sizeof(State);
  UsbTestIrql=DISPATCH_LEVEL;
  CHECK(I->Register(C,&Client,&Token,&State)==STATUS_INVALID_DEVICE_STATE);
  CHECK(I->Unregister(C,1,10)==STATUS_INVALID_DEVICE_STATE);
  UsbTestIrql=PASSIVE_LEVEL;
  CHECK(I->Register(C,&Client,&Token,&State)==STATUS_SUCCESS&&Token!=0);
  CHECK(State.Sequence==1&&State.Flags==MTK_TYPEC_ACCESSORY_STOPPED);
  UsbTestAccSeen=State;
  CHECK(I->Register(C,&Client,&Other,&State)==STATUS_DEVICE_BUSY&&Other==0);
  // The port starts: None without STOPPED.
  D->TcRunning=1;D->Tc.State=UsbTcIdle;UsbAccPublish(D);
  CHECK(UsbTestAccCallbacks==1&&UsbTestAccSeen.Sequence==2&&UsbTestAccSeen.Kind==MtkTypecAccessoryNone&&
        UsbTestAccSeen.Flags==0);
  CHECK(D->AccIdle.Header.SignalState==1&&!D->AccBusy&&D->AccCalls==1&&D->AccOverruns==0);
  UsbAccPublish(D);CHECK(UsbTestAccCallbacks==1);
  // An audio accessory, then VBUS from it; a CC change alone is no change.
  D->Tc.State=UsbTcAccessory;D->Tc.Port=USB_TC_PORT(0x05U,0x05U,0U,0U);UsbAccPublish(D);
  CHECK(UsbTestAccCallbacks==2&&UsbTestAccSeen.Kind==MtkTypecAccessoryAudio&&
        UsbTestAccSeen.Orientation==MtkTypecOrientationUnknown&&UsbTestAccSeen.Flags==0&&
        UsbTestAccSeen.CcStatus==0x05U&&UsbTestAccSeen.Sequence==3);
  D->Tc.Port=USB_TC_PORT(0x05U,0x09U,0U,0U);UsbAccPublish(D);CHECK(UsbTestAccCallbacks==2);
  D->Tc.AccessoryVbus=1;UsbAccPublish(D);
  CHECK(UsbTestAccCallbacks==3&&UsbTestAccSeen.Flags==MTK_TYPEC_ACCESSORY_VBUS&&UsbTestAccSeen.CcStatus==0x09U);
  // A debug accessory the port sources; a callback over its time is counted.
  D->Tc.AccessoryVbus=0;D->Tc.State=UsbTcSourcing;D->Tc.Husb.Partner=MTK_HUSB311_TYPEC_PARTNER_DEBUG;
  D->Tc.Port=USB_TC_PORT(0x05U,0x0aU,0U,0x04U);
  UsbTestAccCallbackUs=(MTK_TYPEC_ACCESSORY_CALLBACK_MS+1U)*1000U;UsbAccPublish(D);UsbTestAccCallbackUs=0;
  CHECK(UsbTestAccCallbacks==4&&UsbTestAccSeen.Kind==MtkTypecAccessoryDebug&&UsbTestAccSeen.Flags==0&&
        UsbTestAccSeen.CcStatus==0x0aU&&D->AccOverruns==1&&D->AccCalls==4);
  // A source left by firmware is not an accessory the port attached.
  D->Tc.Adopted=1;UsbAccPublish(D);CHECK(UsbTestAccCallbacks==5&&UsbTestAccSeen.Kind==MtkTypecAccessoryNone);
  D->Tc.Adopted=0;D->Tc.Husb.Partner=MTK_HUSB311_TYPEC_PARTNER_NONE;
  // Unregister: a wrong token, then a callback still running, then done.
  CHECK(I->Unregister(C,Token+1U,10)==STATUS_INVALID_PARAMETER&&UsbTestAccWaits==0);
  D->AccBusy=TRUE;KeClearEvent(&D->AccIdle);
  CHECK(I->Unregister(C,Token,10)==STATUS_TIMEOUT&&UsbTestAccWaits==1&&UsbTestAccWaitedTimeout==-100000);
  // Nothing new starts meanwhile; the token stays taken until it is done.
  D->TcRunning=0;D->Tc.State=UsbTcStopped;UsbAccPublish(D);CHECK(UsbTestAccCallbacks==5&&D->AccState.Sequence==7);
  CHECK(I->Register(C,&Client,&Other,&State)==STATUS_DEVICE_BUSY);
  D->AccBusy=FALSE;KeSetEvent(&D->AccIdle,IO_NO_INCREMENT,FALSE);
  CHECK(I->Unregister(C,Token,10)==STATUS_SUCCESS&&UsbTestAccWaits==2);
  CHECK(I->Unregister(C,Token,10)==STATUS_INVALID_PARAMETER);
  // A new client gets a new token and the state as it is now.
  CHECK(I->Register(C,&Client,&Other,&State)==STATUS_SUCCESS&&Other!=Token);
  CHECK(State.Sequence==7&&State.Kind==MtkTypecAccessoryNone&&State.Flags==MTK_TYPEC_ACCESSORY_STOPPED);
  CHECK(I->Unregister(C,Other,10)==STATUS_SUCCESS);
  // Sequence and registration token zero are reserved.
  D->AccTokens=(ULONGLONG)-1;D->AccState.Sequence=(ULONG)-1;
  D->TcRunning=1;D->Tc.State=UsbTcAccessory;D->Tc.AccessoryVbus=1;
  UsbAccPublish(D);
  CHECK(I->Register(C,&Client,&Other,&State)==STATUS_SUCCESS&&Other&&State.Sequence==1);
  UsbTestAccSeen=State;D->TcRunning=0;
  UsbAccPublish(D);UsbAccPublish(D);
  CHECK(UsbTestAccCallbacks==6&&UsbTestAccSeen.Kind==MtkTypecAccessoryNone&&
        UsbTestAccSeen.Flags==MTK_TYPEC_ACCESSORY_STOPPED&&!UsbTestAccSeen.CcStatus);
  CHECK(I->Unregister(C,Other,10)==STATUS_SUCCESS);
}
static VOID UsbTestControlFlags(VOID) {
  URB Urb={0};
  UCHAR Buffer[32]={0};
  WDFREQUEST Request;
  TEST_REQUEST_SLOT *Slot;

  // Control IN without USBD_TRANSFER_DIRECTION_IN and with an oversized transfer buffer.
  UsbTestInitController();
  UsbTestInitEndpoint(USB_ENDPOINT_TYPE_CONTROL,0,8,0);
  CHECK(UsbDefaultEndpointAdd(TEST_UCX,TEST_USBDEVICE,8,(PUCXENDPOINT_INIT)(ULONG_PTR)0x905)==STATUS_SUCCESS);
  {
    USBDEVICE_ENABLE Enable={0};
    Enable.Size=sizeof(Enable);Enable.UsbDevice=TEST_USBDEVICE;Enable.DefaultEndpoint=TEST_ENDPOINT;
    Request=UsbTestNewRequest(4,&Enable);UsbEnable(TEST_UCX,Request);
    CHECK(UsbTestFindRequest(Request)->CompletionStatus==STATUS_SUCCESS);
  }
  UsbTestDevice.Address=3;UsbTestDevice.Enabled=1;
  UsbTestCoreResult=MusbOk;UsbTestCoreDone=8;
  UsbTestExpectedTransferLength=8;
  Urb.UrbHeader.Function=URB_FUNCTION_CONTROL_TRANSFER_EX;
  Urb.UrbHeader.Length=sizeof(struct _URB_CONTROL_TRANSFER_EX);
  Urb.UrbControlTransferEx.TransferFlags=USBD_SHORT_TRANSFER_OK; // no USBD_TRANSFER_DIRECTION_IN
  Urb.UrbControlTransferEx.TransferBuffer=Buffer;
  Urb.UrbControlTransferEx.TransferBufferLength=sizeof(Buffer); // 32 > wLength(8)
  Urb.UrbControlTransferEx.SetupPacket[0]=0x81; // HID class/interface IN
  Urb.UrbControlTransferEx.SetupPacket[1]=0x06; // GET_DESCRIPTOR
  Urb.UrbControlTransferEx.SetupPacket[6]=8;
  Request=UsbTestNewRequest(0,&Urb);
  UsbSubmit(UsbTestEndpoint.Incoming,Request,0,0,IOCTL_INTERNAL_USB_SUBMIT_URB);
  UsbWork(TEST_WORKER);UsbTestRunDpc();
  Slot=UsbTestFindRequest(Request);
  CHECK(Slot && Slot->CompletionCount==1 && Slot->CompletionStatus==STATUS_SUCCESS &&
        Urb.UrbHeader.Status==USBD_STATUS_SUCCESS &&
        Urb.UrbControlTransferEx.TransferBufferLength==8);

  // Undersized TransferBufferLength (< wLength) and contradictory IN flag on OUT must fail.
  Urb.UrbControlTransferEx.TransferBufferLength=4;
  Request=UsbTestNewRequest(1,&Urb);
  UsbSubmit(UsbTestEndpoint.Incoming,Request,0,0,IOCTL_INTERNAL_USB_SUBMIT_URB);
  UsbWork(TEST_WORKER);UsbTestRunDpc();
  Slot=UsbTestFindRequest(Request);
  CHECK(Slot && Slot->CompletionStatus==STATUS_INVALID_PARAMETER);

  Urb.UrbControlTransferEx.TransferBufferLength=8;
  Urb.UrbControlTransferEx.SetupPacket[0]=0x21; // Host-to-device OUT
  Urb.UrbControlTransferEx.TransferFlags=USBD_TRANSFER_DIRECTION_IN;
  Request=UsbTestNewRequest(2,&Urb);
  UsbSubmit(UsbTestEndpoint.Incoming,Request,0,0,IOCTL_INTERNAL_USB_SUBMIT_URB);
  UsbWork(TEST_WORKER);UsbTestRunDpc();
  Slot=UsbTestFindRequest(Request);
  CHECK(Slot && Slot->CompletionStatus==STATUS_INVALID_PARAMETER);

}




/* Host-first (MusbHandoffDxe SetHostPowerPath, MtkUsb 0.2.7.0+): the firmware
 * keeps the onboard-hub host running whatever the Type-C port, the pogo dock
 * or the board route report, and the hub serves both connectors. The driver
 * adopts the controller at once and never samples, waits for or detaches on
 * those sidebands. These tests replace the earlier connector-gated ones. */
static VOID UsbTestHostFirstAdopt(ULONG Path,BOOLEAN Tcpc) {
  USB_CONTROLLER *D=&UsbTestController;
  UsbTestInitController();UsbTestFillResources();
  if(Tcpc) UsbTestAddTcpcResource();
  if(Tcpc && Path==USB_HANDOFF_PATH_ID_LOW_HUB_POWER) {
    UsbTestTcpc.OpenStatus=STATUS_DEVICE_NOT_READY;
    UsbTestTypecStatus=STATUS_DEVICE_NOT_READY;
  }
  CHECK(UsbPrepare(TEST_DEVICE,TEST_RAW_RESOURCES,TEST_TRANSLATED_RESOURCES)==STATUS_SUCCESS);
  D->Phy=(PUCHAR)UsbTestPhy;D->PhyBytes=MTK_MUSB_PLATFORM_PHY_BYTES;
  UsbTestPhy[MTK_MUSB_PLATFORM_PHY_ACR1/4]=0x009c4400;
  UsbTestPhy[MTK_MUSB_PLATFORM_PHY_ACR6/4]=0x50100475;
  UsbTestPhy[MTK_MUSB_PLATFORM_PHY_DTM0/4]=0x02000000;
  UsbTestPhy[MTK_MUSB_PLATFORM_PHY_DTM1/4]=0x00003f2d;
  UsbTestFillHandoff();
  if(Path!=USB_HANDOFF_PATH_LEGACY) {
    UsbTestHandoff[1]=USB_HANDOFF_REVISION_POWER_PATH;
    UsbTestHandoff[2]=UsbTestExpectedCoreFlags=Path==USB_HANDOFF_PATH_ID_LOW_HUB_POWER?
        USB_HANDOFF_FLAGS_ID_LOW_HUB_POWER:USB_HANDOFF_FLAGS_TYPEC_SOURCE;
    UsbTestHandoff[15]=Path;
  }
  UsbTestHandoff[12]=UsbTestExpectedAdoptStatus=MUSB_PORT_POWER|MUSB_PORT_ENABLE|MUSB_PORT_CONNECTION;
  UsbTestRegisters[USB_DEVCTL_REGISTER]=0x5d;
  UsbTestRegisters[USB_REG_POWER]=0x21;
  UsbTestUseRealPort=TRUE;
  CHECK(UsbD0Entry(TEST_DEVICE,WdfPowerDeviceD3Final)==STATUS_SUCCESS);
  CHECK(D->Online&&!D->WaitingForVbus&&D->Core.Initialized&&
        D->Core.State==MUSB_HOST_STATE_OPERATIONAL);
  CHECK(UsbTestTakeOverCalls==1&&!UsbTestControllerFailed&&D->SessionRetries==USB_SESSION_RETRIES);
  UsbTestStartPortInterrupt(WdfPowerDeviceD3Final);
  UsbWork(TEST_WORKER);
  CHECK(D->InterruptUnmasked&&(D->Core.PortStatus&MUSB_PORT_CONNECTION));
}
static VOID UsbTestHostFirstIgnoresSideband(VOID) {
  USB_CONTROLLER *D=&UsbTestController;
  for(ULONG I=0;I<4;I++) { UsbTestClock+=USB_TYPEC_POLL_US;UsbWork(TEST_WORKER); }
  CHECK(D->Online&&!D->WaitingForVbus&&D->InterruptUnmasked&&
        D->Core.State==MUSB_HOST_STATE_OPERATIONAL&&(D->Core.PortStatus&MUSB_PORT_CONNECTION));
  CHECK(!UsbTestTypecCalls&&!UsbTestRouteCalls&&!UsbTestTcpc.Create&&!UsbTestTcpc.Open&&
        !UsbTestTcpc.Reads&&!D->TypecProbe&&!D->RouteProbe);
  CHECK(!UsbTestDevctlWrites&&!UsbTestControllerFailed&&!D->SessionRestart);
}
static VOID UsbTestHostFirstFinish(VOID) {
  UsbTestStopPortInterrupt(WdfPowerDeviceD3Final);
  CHECK(UsbD0Exit(TEST_DEVICE,WdfPowerDeviceD3Final)==STATUS_SUCCESS);
  UsbTestPnpRelease();
}
static VOID UsbTestHostFirstD3Cycle(VOID) {
  USB_CONTROLLER *D=&UsbTestController;
  UsbTestStopPortInterrupt(WdfPowerDeviceD3);
  CHECK(UsbD0Exit(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_SUCCESS);
  CHECK(UsbD0Entry(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_SUCCESS);
  UsbTestStartPortInterrupt(WdfPowerDeviceD3);
  UsbWork(TEST_WORKER);
  CHECK(D->Online&&!D->WaitingForVbus&&D->InterruptUnmasked&&!UsbTestControllerFailed);
}

/* Hibernation (MSDN System Power States, S4): no hardware context is kept.
 * Firmware starts the host again, with its own addresses and interrupt
 * enables, or the hibernation is abandoned and the hardware is as D0 exit
 * left it. Either way UCX hears before D0 entry returns that what it
 * programmed is gone (MSDN UCX_CONTROLLER_RESET_COMPLETE_INFO, UcxCoordinated
 * FALSE). A D3 while the system stays in S0 keeps the retained resume. */
static VOID UsbTestHibernateResume(VOID) {
  enum {FirmwareHost,Abandoned,PlainD3};
  USB_CONTROLLER *D=&UsbTestController;
  PULONG L1Mask=(PULONG)(UsbTestRegisters+USB_REG_L1INTM);
  PUCXENDPOINT_INIT Init=(PUCXENDPOINT_INIT)(ULONG_PTR)0x90a;
  for(ULONG Case=FirmwareHost;Case<=PlainD3;++Case) {
    BOOLEAN Lost=Case!=PlainD3;
    ULONG Changes,TakeOvers,Value=0;
    UsbTestHostFirstAdopt(USB_HANDOFF_PATH_ID_LOW_HUB_POWER,FALSE);
    // One configured device at address 11 whose endpoint expects DATA1.
    UsbTestInitEndpoint(USB_ENDPOINT_TYPE_CONTROL,0,8,0);
    CHECK(UsbDefaultEndpointAdd(TEST_UCX,TEST_USBDEVICE,8,Init)==STATUS_SUCCESS);
    UsbEndpointStart(TEST_UCX,TEST_ENDPOINT);
    UsbTestDevice.Address=11;UsbTestEndpoint.Toggle=1;
    CHECK(UsbTestDevice.Enabled && !UsbTestEndpoint.Stopped);

    UsbTestPowerAction=Lost?PowerActionHibernate:PowerActionNone;
    UsbTestStopPortInterrupt(WdfPowerDeviceD3);
    CHECK(UsbD0Exit(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_SUCCESS);
    CHECK(D->HardwareLost==Lost && !UsbTestStateLostCalls);
    CHECK(UsbTestDiagValue(L"Stage",&Value) &&
          Value==(((ULONG)UsbStageD0Off<<24)|(Lost?0x4000U:0U)|WdfPowerDeviceD3));
    if(Case==FirmwareHost) {
      /* Firmware reset the bus and enumerated, and left the stock enables
       * (musb_start: INTRUSBE 0xF7; LK USB init: L1INTM 0x2f). */
      UsbTestRegisters[USB_REG_INTRUSBE]=0xf7;*L1Mask=0x2f;
      UsbTestRegisters[USB_REG_POWER]=0x61;
    }
    // After a wait or a loss only the live port describes the connection.
    if(Lost) UsbTestExpectedAdoptStatus=MUSB_PORT_POWER;
    Changes=UsbTestUcxRootChanged;TakeOvers=UsbTestTakeOverCalls;
    CHECK(UsbD0Entry(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_SUCCESS);
    CHECK(UsbTestStateLostCalls==(Lost?1U:0U) && !UsbTestResetCompleteCalls && !UsbTestControllerFailed);
    CHECK(!D->HardwareLost && D->Online && !D->Stopping);
    if(Lost) {
      // The whole first start, and nothing can assert the line when it connects.
      CHECK(UsbTestTakeOverCalls==TakeOvers+1 && UsbTestCoreInitCalls==2 && UsbTestCoreAdoptCalls==2);
      CHECK(!UsbTestRegisters[USB_REG_INTRUSBE] && !*L1Mask && !D->InterruptUnmasked);
      CHECK(UsbTestDiagValue(L"Stage",&Value) && (Value>>24)==UsbStageMasked);
      // No transfer can go to the old address or continue the old toggle.
      CHECK(!UsbTestDevice.Address && !UsbTestDevice.Enabled && UsbTestEndpoint.Stopped && !UsbTestEndpoint.Toggle);
      CHECK(!UsbTestFindQueue(UsbTestEndpoint.Pending)->Started &&
            !UsbTestFindQueue(UsbTestEndpoint.Incoming)->Started);
    } else {
      CHECK(UsbTestTakeOverCalls==TakeOvers && UsbTestCoreInitCalls==1 && UsbTestCoreAdoptCalls==1);
      CHECK(UsbTestDevice.Address==11 && UsbTestDevice.Enabled && UsbTestEndpoint.Toggle==1 && !UsbTestEndpoint.Stopped);
    }
    UsbTestStartPortInterrupt(WdfPowerDeviceD3);
    UsbWork(TEST_WORKER);
    CHECK(D->Online && !D->WaitingForVbus && D->InterruptUnmasked && !UsbTestControllerFailed);
    CHECK(D->Core.PortStatus&MUSB_PORT_CONNECTION);
    if(Lost) {
      // The hub driver finds the live port as a new connection.
      CHECK((D->Core.PortChangeStatus&MUSB_PORT_CHANGE_CONNECTION) && !(D->Core.PortStatus&MUSB_PORT_ENABLE));
      CHECK(UsbTestUcxRootChanged==Changes+1);
    } else {
      CHECK(!D->Core.PortChangeStatus && UsbTestUcxRootChanged==Changes);
    }
    // Exactly once: a later D3 in S0 is a retained resume again.
    UsbTestPowerAction=PowerActionNone;
    UsbTestHostFirstD3Cycle();
    CHECK(UsbTestStateLostCalls==(Lost?1U:0U) && UsbTestCoreInitCalls==(Lost?2U:1U));
    UsbTestHostFirstFinish();
  }
}

/* MSDN EvtDeviceD0Exit: a failure status reports a failed device, and the
 * power goes all the same. A host the controller refuses to halt, or an
 * isochronous endpoint it does not stop, is recorded. The Type-C engine stops
 * as on every exit, and the next D0 entry starts the controller as it finds
 * it and tells UCX once that the state is gone. */
static VOID UsbTestD0ExitNeverFails(VOID) {
  enum {HaltRefused,IsoNotStopped};
  USB_CONTROLLER *D=&UsbTestController;
  USB_ISO_PIPE *Iso=&D->IsoPipes[MUSB_HOST_PIPE_FIRST_ENDPOINT];
  for(ULONG Case=HaltRefused;Case<=IsoNotStopped;++Case) {
    ULONG Value=0,Stops,TakeOvers;
    UsbTestHostFirstAdopt(USB_HANDOFF_PATH_TYPEC_SOURCE,TRUE);
    CHECK(D->TcEnabled && D->TcRunning && D->Tc.Supply==&D->Charger.Supply);
    if(Case==HaltRefused) UsbTestCoreStateResult=MusbIoError;
    else {
      // A leased FIFO whose endpoint the controller keeps busy.
      Iso->Faulted=TRUE;Iso->Fifo.Mask=1UL<<MUSB_HOST_PIPE_FIRST_ENDPOINT;
      D->IsoFifoMask=Iso->Fifo.Mask;
      UsbTestIso.Pipe=&Iso->Pipe;UsbTestIso.StopFailures=4;
    }
    Stops=UsbTestTcTimerStops;
    UsbTestStopPortInterrupt(WdfPowerDeviceD3);
    CHECK(UsbD0Exit(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_SUCCESS);
    CHECK(D->HardwareLost && !D->Online && !D->WaitingForVbus && !D->ResumeClock);
    CHECK(!D->TcRunning && UsbTestTcTimerStops>Stops);
    CHECK(UsbTestDiagValue(L"D0ExitFailed",&Value) &&
          Value==(ULONG)(Case==HaltRefused?STATUS_IO_DEVICE_ERROR:STATUS_DEVICE_NOT_READY));
    CHECK(UsbTestDiagValue(L"Stage",&Value) &&
          Value==(((ULONG)UsbStageD0Off<<24)|0xc000U|WdfPowerDeviceD3));
    UsbTestCoreStateResult=MusbOk;UsbTestIso.StopFailures=0;
    // What a Type-C stop that ran out of time leaves (UsbTestTypecAfterHibernation).
    D->Tc.State=UsbTcFaulted;
    UsbTestExpectedAdoptStatus=MUSB_PORT_POWER;
    TakeOvers=UsbTestTakeOverCalls;
    CHECK(UsbD0Entry(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_SUCCESS);
    CHECK(UsbTestStateLostCalls==1 && UsbTestTakeOverCalls==TakeOvers+1 && !UsbTestControllerFailed);
    CHECK(!D->HardwareLost && D->Online && !D->IsoFifoMask && !Iso->Faulted);
    // The engine begins again, bound as PrepareHardware bound it.
    CHECK(D->TcRunning && D->Tc.State==UsbTcInit && D->Tc.Supply==&D->Charger.Supply);
    UsbTestIso.Pipe=NULL;
    UsbTestStartPortInterrupt(WdfPowerDeviceD3);
    UsbWork(TEST_WORKER);
    CHECK(D->Online && !D->WaitingForVbus && D->InterruptUnmasked &&
          (D->Core.PortStatus&MUSB_PORT_CONNECTION));
    UsbTestHostFirstFinish();
  }
}

/* Firmware that hands over without a USB host has powered the PHY off and
 * gated what it enabled (MusbHandoffDxe StopBoardHost). After hibernation
 * that is no reason to lose the controller (MSDN EvtDeviceD0Entry: an error
 * starts a surprise removal, and the Type-C engine goes with it): D0 entry
 * succeeds, the root hub shows no device, and the worker starts the host cold
 * once the board supplies the port. Only a clock that cannot be proven is an
 * error, and no controller register is read before that proof. */
static VOID UsbTestHibernateWithoutHost(VOID) {
  enum {SourceLater,SourceReady,Peripheral,HeldInReset,ClockLost,OldAperture};
  static const ULONG Tuning[]={0x02007006,0x009c4400,0x50100475};
  const ULONG Clock=0x1000007e;
  USB_CONTROLLER *D=&UsbTestController;
  for(ULONG Case=SourceLater;Case<=OldAperture;++Case) {
    ULONG Reads,Value=0,Waits;
    UsbTestInitController();UsbTestFillResources();
    UsbTestRawCount=UsbTestTranslatedCount=4;
    UsbTestRaw[3]=UsbTestTranslated[3]=UsbTestRaw[2];
    UsbTestRaw[2].Type=UsbTestTranslated[2].Type=CmResourceTypeMemory;
    UsbTestRaw[2].u.Memory.Start.QuadPart=UsbTestTranslated[2].u.Memory.Start.QuadPart=MTK_MUSB_PLATFORM_PHY_BASE;
    UsbTestRaw[2].u.Memory.Length=UsbTestTranslated[2].u.Memory.Length=
        Case==OldAperture?MTK_MUSB_PLATFORM_PHY_BYTES:MTK_MUSB_PLATFORM_PHY_REG_BYTES;
    UsbTestRaw[2].Flags=UsbTestTranslated[2].Flags=
        Case==OldAperture?CM_RESOURCE_MEMORY_READ_ONLY:CM_RESOURCE_MEMORY_READ_WRITE;
    CHECK(UsbPrepare(TEST_DEVICE,TEST_RAW_RESOURCES,TEST_TRANSLATED_RESOURCES)==STATUS_SUCCESS);
    for(ULONG I=0;I<ARRAYSIZE(Tuning);++I) UsbTestPhy[UsbPhyTuningFields[I].Offset/4]=Tuning[I];
    UsbTestPhy[MTK_MUSB_PLATFORM_PHY_DTM0/4]=0x02000000;
    UsbTestPhy[MTK_MUSB_PLATFORM_PHY_DTM1/4]=0x00003f2d;
    UsbTestFillHandoff();
    UsbTestHandoff[1]=USB_HANDOFF_REVISION_POWER_PATH;
    UsbTestHandoff[2]=UsbTestExpectedCoreFlags=USB_HANDOFF_FLAGS_ID_LOW_HUB_POWER;
    UsbTestHandoff[15]=USB_HANDOFF_PATH_ID_LOW_HUB_POWER;
    UsbTestRegisters[USB_DEVCTL_REGISTER]=0x3d;UsbTestRegisters[USB_REG_POWER]=0x21;
    UsbTestClockIdentity=Clock;
    CHECK(UsbD0Entry(TEST_DEVICE,WdfPowerDeviceD3Final)==STATUS_SUCCESS);
    UsbTestPowerAction=PowerActionHibernate;
    CHECK(UsbD0Exit(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_SUCCESS);
    CHECK(D->HardwareLost && D->ResumeClock==Clock && D->ResumeTuningValid);

    // The resume boot published no record, gated the clock and left no host.
    UsbTestHandoff[0]=0;UsbTestClockIdentity=0;
    UsbTestGateStatus=STATUS_SUCCESS;UsbTestGateReply=Clock;UsbTestGateLatches=Case!=ClockLost;
    UsbTestRegisters[USB_DEVCTL_REGISTER]=Case==Peripheral?0x99:0x00;
    UsbTestRegisters[USB_REG_POWER]=Case==HeldInReset?0x08:0x20;
    UsbTestPhy[MTK_MUSB_PLATFORM_PHY_DTM1/4]^=0x200;
    UsbTestRouteStatus=STATUS_SUCCESS;UsbTestRouteReply=Case==SourceLater?0U:1U;
    Reads=UsbTestMmioReads;Waits=D->VbusWaits;
    if(Case==ClockLost) {
      CHECK(UsbD0Entry(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_DEVICE_NOT_READY);
      CHECK(UsbTestGateCalls==1 && UsbTestMmioReads==Reads && UsbTestControllerFailed==1 && !D->Online);
      CHECK(!UsbTestStateLostCalls && UsbTestTakeOverCalls==1);
      UsbTestPnpRelease();
      continue;
    }
    if(Case==OldAperture) {
      /* A table without the writable PHY aperture cannot start a host cold:
       * the first start path keeps the root hub and waits for a session. */
      UsbTestExpectedAdoptStatus=MUSB_PORT_POWER;
      CHECK(UsbD0Entry(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_SUCCESS);
      CHECK(D->Online && D->WaitingForVbus && !D->HostAbsent && !D->ColdStartPending && !D->Core.Initialized);
      CHECK(UsbTestTakeOverCalls==2 && UsbTestStateLostCalls==1 && !UsbTestControllerFailed);
      CHECK(UsbD0Exit(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_SUCCESS);
      UsbTestPnpRelease();
      continue;
    }
    CHECK(UsbD0Entry(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_SUCCESS);
    CHECK(UsbTestGateCalls==1 && UsbTestGateArgument==Clock && UsbTestMmioReads>Reads);
    CHECK(D->Online && D->WaitingForVbus && !UsbTestControllerFailed && UsbTestStateLostCalls==1);
    CHECK(UsbTestTakeOverCalls==1 && UsbTestCoreInitCalls==1 && !D->Core.PortStatus);
    // The cold start begins at once only when the board supplies the port.
    CHECK(D->ColdStartPending==(Case==SourceReady) && D->HostAbsent==(Case!=SourceReady));
    if(Case!=SourceReady) {
      CHECK(D->VbusWaits==Waits+1 && UsbTestDiagValue(L"VbusWait",&Value) &&
            (Value>>24)==UsbVbusWaitHostAbsent);
      UsbTestStartPortInterrupt(WdfPowerDeviceD3);
      for(ULONG I=0;I<3;I++) {UsbTestClock+=USB_TYPEC_POLL_US;UsbTimer(TEST_TIMER);UsbWork(TEST_WORKER);}
      CHECK(D->Online && D->HostAbsent && !D->ColdStartPending && !UsbTestControllerFailed);
      // The source appears, the peripheral session ends, the reset is released.
      UsbTestRouteReply=1;
      UsbTestRegisters[USB_DEVCTL_REGISTER]=0x00;UsbTestRegisters[USB_REG_POWER]=0x20;
      UsbTestClock+=USB_TYPEC_POLL_US;UsbTimer(TEST_TIMER);UsbWork(TEST_WORKER);
      CHECK(!D->HostAbsent && D->ColdStartPending && D->ColdStartOwned && D->ColdGeneration==1);
      CHECK(D->Online && D->WaitingForVbus && !UsbTestControllerFailed);
      UsbTestStopPortInterrupt(WdfPowerDeviceD3);
    } else {
      CHECK(D->ColdStartOwned && D->ColdGeneration==1 && D->RouteProbe);
    }
    // A stop before the cold start has finished leaves nothing bound.
    UsbTestPowerAction=PowerActionNone;
    CHECK(UsbD0Exit(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_SUCCESS);
    CHECK(!D->ColdStartPending && !D->ColdStartOwned && !D->HardwareLost);
    UsbTestPnpRelease();
  }
}

/* Was: the first D0 waited for a live Type-C VBUS sample. */
static VOID UsbTestTypecVbusGate(VOID) {
  static const struct { ULONG Path,Sample; NTSTATUS AcpiStatus; BOOLEAN BadReply; } Cases[]={
    {USB_HANDOFF_PATH_TYPEC_SOURCE,0x0105020c,STATUS_SUCCESS,FALSE},
    {USB_HANDOFF_PATH_TYPEC_ONLY,0x0105080c,STATUS_SUCCESS,FALSE},
    {USB_HANDOFF_PATH_TYPEC_SOURCE,0,STATUS_OBJECT_NAME_NOT_FOUND,FALSE},
    {USB_HANDOFF_PATH_ID_LOW_HUB_POWER,0,STATUS_IO_TIMEOUT,FALSE},
    {USB_HANDOFF_PATH_LEGACY,0x0105020c,STATUS_SUCCESS,FALSE},
    {USB_HANDOFF_PATH_TYPEC_SOURCE,0,STATUS_SUCCESS,FALSE},          // no VBUS
    {USB_HANDOFF_PATH_TYPEC_SOURCE,0x01050208,STATUS_SUCCESS,FALSE}, // VBUS gone
    {USB_HANDOFF_PATH_TYPEC_SOURCE,0x0105024c,STATUS_SUCCESS,FALSE}, // TCPC initializing
    {USB_HANDOFF_PATH_TYPEC_SOURCE,0x0105020c,STATUS_SUCCESS,TRUE},  // malformed AML reply
    {USB_HANDOFF_PATH_TYPEC_SOURCE,0x0105020c,STATUS_IO_TIMEOUT,FALSE}
  };
  for(ULONG I=0;I<ARRAYSIZE(Cases);++I) {
    UsbTestTypecSample=Cases[I].Sample;UsbTestTypecStatus=Cases[I].AcpiStatus;
    UsbTestTypecBadReply=Cases[I].BadReply;
    UsbTestHostFirstAdopt(Cases[I].Path,FALSE);
    UsbTestHostFirstIgnoresSideband();
    UsbTestHostFirstFinish();
  }
}

/* Was: Type-C VBUS loss and return reattached the host across D3. */
static VOID UsbTestTypecVbusRecovery(VOID) {
  UsbTestTypecStatus=STATUS_SUCCESS;UsbTestTypecSample=0x0105020c;
  UsbTestHostFirstAdopt(USB_HANDOFF_PATH_TYPEC_SOURCE,FALSE);
  UsbTestTypecSample=0x0105000c; // Both CC pins open while source VBUS decays.
  UsbTestHostFirstIgnoresSideband();
  UsbTestTypecSample=0;
  UsbTestHostFirstD3Cycle();
  UsbTestTypecSample=0x0105080c;
  UsbTestHostFirstIgnoresSideband();
  UsbTestHostFirstFinish();
}

/* Was: a live native-TCPC VBUS loss detached the host. */
static VOID UsbTestLiveTypecLoss(VOID) {
  UsbTestHostFirstAdopt(USB_HANDOFF_PATH_TYPEC_SOURCE,TRUE);
  UsbTestTcpc.FirstState=UsbTestTcpc.SecondState=0x050208;
  UsbTestTcpc.Safe0V=TRUE;
  UsbTestHostFirstIgnoresSideband();
  UsbTestTcpc.Safe0V=FALSE;
  UsbTestHostFirstFinish();
}

/* The native sample of a source with VCONN: TCPC_CONTROL rides along, and
 * the attached pin is the one that kept Rp. */
static VOID UsbTestVconnSample(VOID) {
  static const struct { ULONG State; USB_SOURCE_STATE Source; UCHAR Cc; } Cases[]={
    {0x0005020cU,UsbSourceReady,1},  // a sink on CC1, no VCONN
    {0x0607090cU,UsbSourceReady,2},  // VCONN on CC1 (orientation set), Rd on CC2
    {0x0607080cU,UsbSourceReady,2},  // the same with the VCONN pin reading open
    {0x020d060cU,UsbSourceReady,1},  // VCONN on CC2, Rd on CC1
    {0x0207090cU,UsbSourceAbsent,0}, // VCONN on the Rd pin
    {0x0a0d060cU,UsbSourceAbsent,0}, // BIST
    {0x000d060cU,UsbSourceAbsent,0}, // the VCONN role without VCONN
    {0x020d040cU,UsbSourceAbsent,0}, // the adapter left
    {0x020d0608U,UsbSourceAbsent,0}, // no VBUS
  };
  USB_CONTROLLER *D=&UsbTestController;
  ULONG Sample;
  UCHAR Cc;
  UsbTestInitController();UsbTestFillResources();UsbTestAddTcpcResource();
  CHECK(UsbPrepare(TEST_DEVICE,TEST_RAW_RESOURCES,TEST_TRANSLATED_RESOURCES)==STATUS_SUCCESS);
  for(ULONG I=0;I<ARRAYSIZE(Cases);I++) {
    UsbTestTcpc.FirstState=UsbTestTcpc.SecondState=Cases[I].State;
    CHECK(UsbReadTypecSourceRaw(D,TRUE,&Cc,&Sample)==Cases[I].Source && Cc==Cases[I].Cc);
    CHECK(Sample==(Cases[I].Source==UsbSourceReady?(USB_TYPEC_POWER_SAMPLE|Cases[I].State):0U));
    if(Cases[I].Source==UsbSourceReady) CHECK(UsbSampleSourceAttached(Sample));
  }
  // Two samples that disagree are no sample.
  UsbTestTcpc.FirstState=0x0607090cU;UsbTestTcpc.SecondState=0x0007090cU;
  CHECK(UsbReadTypecSourceRaw(D,TRUE,&Cc,&Sample)==UsbSourceUnknown && !Cc && !Sample);
  UsbTestPnpRelease();
}

/* Was: losing the pogo/hub board route detached the host. */
static void UsbTestBoardRouteLoss(void) {
  UsbTestRouteStatus=STATUS_SUCCESS;UsbTestRouteReply=1;
  UsbTestHostFirstAdopt(USB_HANDOFF_PATH_ID_LOW_HUB_POWER,FALSE);
  UsbTestRouteReply=0;
  UsbTestHostFirstIgnoresSideband();
  UsbTestRouteReply=2; // Disagreeing GPIO observations.
  UsbTestHostFirstIgnoresSideband();
  UsbTestHostFirstFinish();
}

/* A VBUS error ends the A-device session. Like stock musb_session_restart
 * the worker re-arms SESSION, the hub sees a detach, then a new session. */
static void UsbTestLostRetainedSession(void) {
  USB_CONTROLLER *D=&UsbTestController;
  UCHAR Port[4]={0};
  ULONG Changes;
  UsbTestHostFirstAdopt(USB_HANDOFF_PATH_TYPEC_SOURCE,FALSE);
  Changes=UsbTestUcxRootChanged;
  UsbTestRegisters[USB_DEVCTL_REGISTER]=0x1c; // HOSTMODE and VBUS valid, SESSION ended.
  UsbWork(TEST_WORKER);
  CHECK(D->SessionRestart&&D->WaitingForVbus&&D->Core.State==MUSB_HOST_STATE_HALTED);
  CHECK(!D->InterruptUnmasked&&!D->InterruptOwned&&D->Core.PortPowerLost);
  CHECK(UsbTestDevctlWrites==1&&UsbTestRegisters[USB_DEVCTL_REGISTER]==0x1d);
  CHECK(D->SessionRetries==USB_SESSION_RETRIES-1U);
  UsbTestResumePortRequest(0,0xa3,0,0,Port,sizeof(Port),STATUS_SUCCESS);
  CHECK(!(Port[0]&MUSB_PORT_CONNECTION)&&(Port[2]&MUSB_PORT_CHANGE_CONNECTION));
  // Transfers are refused while the session is down.
  UsbWork(TEST_WORKER); // SESSION, HOSTMODE and VBUS valid again.
  CHECK(!D->SessionRestart&&!D->WaitingForVbus&&D->Core.State==MUSB_HOST_STATE_OPERATIONAL);
  CHECK(D->InterruptUnmasked&&(D->Core.PortStatus&MUSB_PORT_POWER)&&UsbTestDevctlWrites==1);
  CHECK(UsbTestUcxRootChanged>Changes&&!UsbTestControllerFailed);
  // A root port reset that works restores the stock retry budget.
  UsbTestRegisters[USB_DEVCTL_REGISTER]=0x5d; // The device attaches again.
  UsbTestResumePortRequest(1,0x23,1,MUSB_PORT_FEATURE_CHANGE_CONNECTION,NULL,0,STATUS_SUCCESS);
  UsbWork(TEST_WORKER);
  CHECK(D->Core.PortStatus&MUSB_PORT_CONNECTION);
  UsbTestResumePortRequest(2,0x23,3,MUSB_PORT_FEATURE_RESET,NULL,0,STATUS_SUCCESS);
  CHECK(D->SessionRetries==USB_SESSION_RETRIES);
  UsbTestHostFirstFinish();
}

static void UsbTestPendingSessionD3Resume(void) {
  USB_CONTROLLER *D=&UsbTestController;
  const ULONG Clock=0xF000007EU;
  typedef enum { ResumeGatedClock, ResumeRoleLost, ResumeClockChanged } TEST_RESUME_CASE;

  for(TEST_RESUME_CASE Case=ResumeGatedClock;Case<=ResumeClockChanged;++Case) {
    UsbTestHostFirstAdopt(USB_HANDOFF_PATH_ID_LOW_HUB_POWER,FALSE);
    UsbTestClockIdentity=Clock;
    UCHAR PowerMode=UsbTestRegisters[USB_REG_POWER]&USB_POWER_MODE_MASK;
    UsbTestRegisters[USB_DEVCTL_REGISTER]=0x04; // VBUS and SESSION are down.
    UsbWork(TEST_WORKER);
    CHECK(D->SessionRestart&&D->WaitingForVbus&&D->Core.State==MUSB_HOST_STATE_HALTED);
    UsbTestRegisters[USB_DEVCTL_REGISTER]=0x04; // Hardware dropped the re-armed SESSION.
    UsbTestStopPortInterrupt(WdfPowerDeviceD3);
    CHECK(UsbD0Exit(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_SUCCESS);

    ULONG Writes=UsbTestDevctlWrites;
    if(Case==ResumeRoleLost) UsbTestRegisters[USB_DEVCTL_REGISTER]=USB_DEVCTL_BDEVICE;
    if(Case==ResumeClockChanged) UsbTestClockIdentity=Clock+1;
    if(Case!=ResumeGatedClock) {
      CHECK(UsbD0Entry(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_DEVICE_NOT_READY);
      CHECK(!D->Online&&!D->InterruptUnmasked&&UsbTestControllerFailed);
      CHECK(UsbTestDevctlWrites==Writes);
      UsbTestPnpRelease();
      continue;
    }

    UsbTestClockIdentity=0;
    UsbTestGateStatus=STATUS_SUCCESS;UsbTestGateReply=Clock;UsbTestGateLatches=TRUE;
    UsbTestRegisters[USB_REG_POWER]&=(UCHAR)~USB_POWER_MODE_MASK;
    CHECK(UsbD0Entry(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_SUCCESS);
    CHECK(UsbTestGateCalls==1&&UsbTestGateArgument==Clock);
    UsbTestStartPortInterrupt(WdfPowerDeviceD3);
    CHECK(D->SessionRestart&&D->WaitingForVbus&&D->Core.State==MUSB_HOST_STATE_HALTED);
    CHECK(!D->InterruptUnmasked&&!UsbTestControllerFailed);
    UsbWork(TEST_WORKER);
    CHECK(D->SessionRestart&&!D->InterruptUnmasked&&UsbTestRegisters[USB_DEVCTL_REGISTER]==0x05);
    CHECK(UsbTestDevctlWrites==Writes+1U);

    UsbTestRegisters[USB_DEVCTL_REGISTER]=0x5d; // The shared 5 V rail recovered.
    UsbWork(TEST_WORKER);
    CHECK(D->Online&&D->InterruptUnmasked&&!D->WaitingForVbus&&!D->SessionRestart);
    CHECK(!UsbTestControllerFailed&&D->Core.State==MUSB_HOST_STATE_OPERATIONAL);
    CHECK((UsbTestRegisters[USB_REG_POWER]&USB_POWER_MODE_MASK)==PowerMode);
    UsbTestHostFirstFinish();
  }
}

/* A UCX controller reset finds the session ended and re-arms it before the
 * stock controller reset, instead of failing the controller. */
static void UsbTestResetRestoresSession(void) {
  USB_CONTROLLER *D=&UsbTestController;
  UsbTestHostFirstAdopt(USB_HANDOFF_PATH_TYPEC_SOURCE,FALSE);
  UsbTestRegisters[0x74]=0x08;UsbTestRegisters[0x75]=0x61;
  UsbTestRegisters[USB_DEVCTL_REGISTER]=0x1c;
  UsbWork(TEST_WORKER);
  CHECK(D->SessionRestart&&UsbTestDevctlWrites==1);
  UsbTestRegisters[USB_DEVCTL_REGISTER]=0x1c; // The re-armed session did not start.
  UsbControllerReset(TEST_UCX);
  UsbTestRunDpc();
  CHECK(UsbTestResetCompleteCalls==1&&!UsbTestControllerFailed&&UsbTestSwResetWrites==1);
  CHECK(UsbTestDevctlWrites==2&&UsbTestRegisters[USB_DEVCTL_REGISTER]==0x1d);
  CHECK(D->Online&&!D->Stopping&&!D->WaitingForVbus&&!D->SessionRestart&&
        D->Core.State==MUSB_HOST_STATE_OPERATIONAL&&D->SessionRetries==USB_SESSION_RETRIES);
  UsbTimer(TEST_TIMER);UsbWork(TEST_WORKER);
  CHECK(D->InterruptUnmasked);
  UsbTestHostFirstFinish();
}

/* The session stays down while VBUS is absent. After the stock retry count
 * the port reports over-current once, keeps retrying slowly, and comes back
 * when VBUS returns. */
static void UsbTestLostSessionWithDelayedVbus(void) {
  USB_CONTROLLER *D=&UsbTestController;
  UCHAR Port[4]={0};
  UsbTestHostFirstAdopt(USB_HANDOFF_PATH_ID_LOW_HUB_POWER,FALSE);
  UsbTestRegisters[USB_DEVCTL_REGISTER]=0x04; // HOSTMODE, no VBUS, SESSION ended.
  UsbWork(TEST_WORKER);
  CHECK(D->SessionRestart&&UsbTestDevctlWrites==1&&UsbTestRegisters[USB_DEVCTL_REGISTER]==0x05);
  UsbTestClock+=USB_SESSION_SETTLE_US/2U;
  UsbWork(TEST_WORKER);
  CHECK(UsbTestDevctlWrites==1); // Still settling.
  for(ULONG Retry=1;Retry<USB_SESSION_RETRIES;++Retry) {
    UsbTestClock+=USB_SESSION_SETTLE_US;
    UsbWork(TEST_WORKER);
    CHECK(UsbTestDevctlWrites==1U+2U*Retry&&UsbTestRegisters[USB_DEVCTL_REGISTER]==0x05);
    CHECK(!D->SessionOvercurrent);
  }
  CHECK(D->SessionRetries==0U);
  UsbTestClock+=USB_SESSION_SETTLE_US;
  UsbWork(TEST_WORKER);
  CHECK(D->SessionOvercurrent&&(D->Core.PortChangeStatus&MUSB_PORT_CHANGE_OVERCURRENT));
  UsbTestResumePortRequest(0,0xa3,0,0,Port,sizeof(Port),STATUS_SUCCESS);
  CHECK((Port[0]&MUSB_PORT_OVERCURRENT)&&(Port[2]&MUSB_PORT_CHANGE_OVERCURRENT));
  UsbTestResumePortRequest(1,0x23,1,MUSB_PORT_FEATURE_CHANGE_OVERCURRENT,NULL,0,STATUS_SUCCESS);
  CHECK(!(D->Core.PortChangeStatus&MUSB_PORT_CHANGE_OVERCURRENT));
  ULONG Writes=UsbTestDevctlWrites;
  UsbTestClock+=USB_SESSION_SETTLE_US;
  UsbWork(TEST_WORKER);
  CHECK(UsbTestDevctlWrites==Writes); // Slow retry only after a second.
  UsbTestClock+=USB_SESSION_SLOW_US;
  UsbWork(TEST_WORKER);
  CHECK(UsbTestDevctlWrites==Writes+2U&&D->SessionRestart&&D->Online&&!UsbTestControllerFailed);
  UsbTestRegisters[USB_DEVCTL_REGISTER]=0x5d; // VBUS is back.
  UsbWork(TEST_WORKER);
  CHECK(!D->SessionRestart&&!D->WaitingForVbus&&!D->SessionOvercurrent&&
        !(D->Core.PortStatus&MUSB_PORT_OVERCURRENT)&&D->InterruptUnmasked);
  UsbTestHostFirstFinish();
}

/* Was: the native TCPC gated the first D0 and was sampled on every poll. */
static void UsbTestNativeTcpcAdmission(void) {
  UsbTestTcpc.OpenStatus=STATUS_DEVICE_NOT_READY;
  UsbTestHostFirstAdopt(USB_HANDOFF_PATH_TYPEC_SOURCE,TRUE);
  UsbTestHostFirstIgnoresSideband();
  UsbTestHostFirstFinish();
  CHECK(!UsbTestTcpc.Create&&!UsbTestTcpc.Close&&!UsbTestTcpc.Delete);
}

/* The session may come up after D0: the driver keeps the root hub, retries the
 * takeover from the worker and adopts the live port once host mode is ready. */
static void UsbTestFirstD0VbusSettles(void) {
  USB_CONTROLLER *D=&UsbTestController;
  UCHAR Port[4]={0};
  for(ULONG Case=0;Case<3;++Case) {
    UsbTestInitController();UsbTestFillResources();
    CHECK(UsbPrepare(TEST_DEVICE,TEST_RAW_RESOURCES,TEST_TRANSLATED_RESOURCES)==STATUS_SUCCESS);
    UsbTestFillHandoff();
    UsbTestHandoff[12]=MUSB_PORT_POWER|MUSB_PORT_CONNECTION|MUSB_PORT_ENABLE;
    if(Case==2) { UsbTestHandoff[0]=0;UsbTestClockIdentity=0; } // No record, no clock.
    UsbTestRegisters[USB_DEVCTL_REGISTER]=Case==1?0x0c:0x0d; // No VBUS yet.
    UsbTestRegisters[USB_REG_POWER]=0x21;
    UsbTestUseRealPort=TRUE;
    if(Case==2) {
      CHECK(UsbD0Entry(TEST_DEVICE,WdfPowerDeviceD3Final)==STATUS_DEVICE_NOT_READY);
      CHECK(!D->Online&&UsbTestControllerFailed==1&&!UsbTestTakeOverCalls&&!UsbTestMmioWrites);
      UsbTestPnpRelease();
      continue;
    }
    CHECK(UsbD0Entry(TEST_DEVICE,WdfPowerDeviceD3Final)==STATUS_SUCCESS);
    CHECK(D->Online&&D->WaitingForVbus&&!D->Core.Initialized&&UsbTestTakeOverCalls==1);
    // SESSION is requested once, as an A-device, under the controller lock.
    CHECK(UsbTestDevctlWrites==(Case==1)&&(UsbTestRegisters[USB_DEVCTL_REGISTER]&USB_DEVCTL_SESSION));
    UsbTestStartPortInterrupt(WdfPowerDeviceD3Final);
    UsbWork(TEST_WORKER);
    CHECK(!D->InterruptUnmasked);
    UsbTestResumePortRequest(0,0xa3,0,0,Port,sizeof(Port),STATUS_SUCCESS);
    CHECK(!Port[0]&&!Port[1]&&!Port[2]&&!Port[3]);
    UsbTestClock+=USB_TYPEC_POLL_US;
    UsbWork(TEST_WORKER);
    CHECK(D->WaitingForVbus&&UsbTestTakeOverCalls==2&&!UsbTestCoreInitCalls);
    UsbTestRegisters[USB_DEVCTL_REGISTER]=0x5d;
    UsbTestExpectedAdoptStatus=MUSB_PORT_POWER;
    UsbTestClock+=USB_TYPEC_POLL_US;
    UsbWork(TEST_WORKER);
    CHECK(D->Online&&!D->WaitingForVbus&&D->Core.Initialized&&D->InterruptUnmasked);
    CHECK(UsbTestCoreInitCalls==1&&UsbTestCoreAdoptCalls==1&&!UsbTestControllerFailed);
    CHECK((D->Core.PortStatus&MUSB_PORT_CONNECTION)&&UsbTestUcxRootChanged==1);
    CHECK(!UsbTestTypecCalls&&!UsbTestRouteCalls);
    UsbTestHostFirstFinish();
  }
}

/* Was: a native-TCPC detach dropped the host and D3 resume waited for Type-C. */
static void UsbTestNativeTcpcDetachAndResume(void) {
  UsbTestHostFirstAdopt(USB_HANDOFF_PATH_TYPEC_SOURCE,TRUE);
  UsbTestTcpc.FirstState=UsbTestTcpc.SecondState=0x050208;
  UsbTestHostFirstIgnoresSideband();
  UsbTestHostFirstD3Cycle();
  UsbTestHostFirstIgnoresSideband();
  UsbTestHostFirstFinish();
}

/* Was: a failed board-route read during attach kept the host waiting. */
static VOID UsbTestAttachedRouteReadFailure(VOID) {
  UsbTestRouteStatus=STATUS_IO_TIMEOUT;
  UsbTestHostFirstAdopt(USB_HANDOFF_PATH_ID_LOW_HUB_POWER,FALSE);
  UsbTestHostFirstIgnoresSideband();
  UsbTestRouteStatus=STATUS_SUCCESS;UsbTestRouteReply=0;
  UsbTestHostFirstIgnoresSideband();
  UsbTestHostFirstFinish();
}

/* Connector hotplug happens behind the onboard hub: the root port keeps its
 * connection and the hub driver sees the new device. */
static VOID UsbTestOtgFirstPogoHotplug(VOID) {
  UsbTestTypecStatus=STATUS_SUCCESS;UsbTestTypecSample=0x0105020c; // Type-C OTG device.
  UsbTestRouteStatus=STATUS_SUCCESS;UsbTestRouteReply=0;
  UsbTestHostFirstAdopt(USB_HANDOFF_PATH_TYPEC_SOURCE,FALSE);
  UsbTestRouteReply=1; // Pogo dock arrives.
  UsbTestHostFirstIgnoresSideband();
  UsbTestTypecSample=0; // Type-C device leaves.
  UsbTestHostFirstIgnoresSideband();
  UsbTestHostFirstFinish();
}

/* Was: the first D0 waited for I2C and the TCPC to start. */
static VOID UsbTestTypecHandoffWithI2cStarting(VOID) {
  UsbTestTcpc.OpenStatus=STATUS_DEVICE_NOT_READY;
  UsbTestTypecStatus=STATUS_DEVICE_NOT_READY;
  UsbTestHostFirstAdopt(USB_HANDOFF_PATH_TYPEC_SOURCE,TRUE);
  UsbTestHostFirstIgnoresSideband();
  UsbTestHostFirstFinish();
}

static VOID UsbTestPogoFirstOtgHotplug(VOID) {
  UsbTestRouteStatus=STATUS_SUCCESS;UsbTestRouteReply=1; // Pogo dock.
  UsbTestTypecStatus=STATUS_SUCCESS;UsbTestTypecSample=0;
  UsbTestHostFirstAdopt(USB_HANDOFF_PATH_ID_LOW_HUB_POWER,FALSE);
  UsbTestTypecSample=0x0105080c; // Type-C OTG device arrives on CC2.
  UsbTestHostFirstIgnoresSideband();
  UsbTestRouteReply=0; // Pogo dock leaves.
  UsbTestHostFirstIgnoresSideband();
  UsbTestHostFirstFinish();
}

/* ---- IN pipes and scheduling, on the timed MUSB model ----
 * The tablet keyboard cover: a high-speed hub (address 5, one TT) with the
 * stick (05e3:0751, high speed, address 6) on port 1 and the keyboard
 * (1a86:1305, full speed through the TT, address 7) on port 2. */
#define RXCSR_RXPKTRDY 0x0001U
#define RXCSR_H_REQPKT 0x0020U
#define RXCSR_H_RXSTALL 0x0040U
#define RXCSR_DISNYET 0x1000U
#define TEST_KBD_IN ((UCXENDPOINT)(ULONG_PTR)0x7101)
#define TEST_STICK_IN ((UCXENDPOINT)(ULONG_PTR)0x7102)
#define TEST_STICK_OUT ((UCXENDPOINT)(ULONG_PTR)0x7103)
#define TEST_EXTRA_IN ((UCXENDPOINT)(ULONG_PTR)0x7104)
#define TEST_KBD_QUEUE ((WDFQUEUE)(ULONG_PTR)0x7201)
#define TEST_STICK_IN_QUEUE ((WDFQUEUE)(ULONG_PTR)0x7202)
#define TEST_STICK_OUT_QUEUE ((WDFQUEUE)(ULONG_PTR)0x7203)
#define TEST_EXTRA_QUEUE ((WDFQUEUE)(ULONG_PTR)0x7204)
static USB_DEVICE UsbTestKbd,UsbTestStick,UsbTestFiller;
static USB_ENDPOINT UsbTestKbdIn,UsbTestStickIn,UsbTestStickOut,UsbTestExtraIn,UsbTestFillerEp[7];
static UCHAR UsbTestStickBuffer[65536];

static VOID UsbTestModelEndpoint(USB_ENDPOINT *E,UCXENDPOINT Handle,WDFQUEUE Queue,USB_DEVICE *U,
    UCHAR Address,UCHAR Type,USHORT Packet,UCHAR Interval) {
  USB_QUEUE Context;TEST_QUEUE_SLOT *Q;
  memset(E,0,sizeof(*E));
  E->Controller=&UsbTestController;E->Device=U;E->Handle=Handle;E->Address=Address;E->Type=Type;
  E->MaximumPacket=Packet;E->Interval=Interval;
  E->PollUs=U->Speed==UsbHighSpeed?(125ULL<<(Interval?Interval-1:0)):(ULONGLONG)Interval*1000U;
  InitializeListHead(&E->StartLink);
  Context.Controller=&UsbTestController;Context.Endpoint=E;
  Q=UsbTestMakeQueue(Queue,&Context);if(Q)Q->Started=TRUE;
  E->Pending=E->Incoming=Queue;
  CHECK(UsbTestExtraCount<ARRAYSIZE(UsbTestExtraObjects));
  UsbTestExtraObjects[UsbTestExtraCount]=(WDFOBJECT)Handle;UsbTestExtraRefs[UsbTestExtraCount++]=0;
  UsbTestAddContext((WDFOBJECT)Handle,E);
  InsertTailList(&UsbTestController.Endpoints,&E->Link);E->Listed=TRUE;UsbTestController.EndpointCount++;
}
/* The real MusbHostCore on the model, port enabled at high speed. */
static VOID UsbTestModelController(VOID) {
  MUSB_HOST_IO Io={0};MUSB_HOST_CONFIG Config={0};USB_CONTROLLER *D=&UsbTestController;
  UsbTestInitController();
  D->Registers=UsbTestRegisters;D->Phy=(PUCHAR)UsbTestPhy;
  D->PhyBytes=MTK_MUSB_PLATFORM_PHY_BYTES;D->Prepared=TRUE;D->Online=TRUE;
  UsbTestRegisters[USB_DEVCTL_REGISTER]=0x5d;UsbTestRegisters[USB_REG_POWER]=0x31; // HSMODE
  Io.Context=D;Io.ControllerLength=USB_BYTES;Io.Read8=UsbRead8;Io.Read16=UsbRead16;
  Io.Read32=UsbRead32;Io.Write8=UsbWrite8;Io.Write16=UsbWrite16;Io.Write32=UsbWrite32;
  Io.NowUs=UsbNow;Io.DelayUs=UsbDelay;Io.TryLock=UsbLock;Io.Unlock=UsbUnlock;Io.Cancelled=UsbCancelled;
  Config.Revision=MUSB_HOST_CORE_REVISION;Config.Flags=MUSB_READY_REQUIRED;
  Config.ControllerLength=USB_BYTES;Config.PhyLength=MTK_MUSB_PLATFORM_PHY_BYTES;
  Config.InterruptVector=USB_GSIV;Config.EndpointCount=MUSB_HOST_MAX_ENDPOINTS;
  Config.PortCount=MUSB_HOST_PORT_COUNT;Config.FifoProfile=MUSB_HOST_FIFO_PROFILE;
  Config.InterruptMask=(UCHAR)(MUSB_HOST_CONNECT_DISCONNECT_MASK|MUSB_HOST_RESUME_MASK);
  CHECK(MusbHostInitialize(&D->Core,&Io,&Config)==MusbOk);
  D->Core.PortStatus=MUSB_PORT_POWER|MUSB_PORT_CONNECTION|MUSB_PORT_ENABLE|MUSB_PORT_HIGH_SPEED;
  D->Core.State=MUSB_HOST_STATE_OPERATIONAL;
  UsbTestUseRealPort=UsbTestUseRealCoreData=TRUE;UsbTestModel=TRUE;UsbTestDiagCount=0;
  memset(&UsbTestHub,0,sizeof(UsbTestHub));memset(&UsbTestKbd,0,sizeof(UsbTestKbd));memset(&UsbTestStick,0,sizeof(UsbTestStick));
  UsbTestHub.Controller=&UsbTestController;UsbTestHub.Handle=TEST_TT_HUB;
  UsbTestHub.Address=5;UsbTestHub.Speed=UsbHighSpeed;UsbTestHub.Enabled=1;
  UsbTestAddContext((WDFOBJECT)TEST_TT_HUB,&UsbTestHub);
  UsbTestKbd.Controller=&UsbTestController;UsbTestKbd.Speed=UsbFullSpeed;UsbTestKbd.Address=7;
  UsbTestKbd.Enabled=1;UsbTestKbd.TtHub=TEST_TT_HUB;
  UsbTestKbd.Path.PortPathDepth=2;UsbTestKbd.Path.TTHubDepth=1;
  UsbTestKbd.Path.PortPath[0]=1;UsbTestKbd.Path.PortPath[1]=2;
  UsbTestStick.Controller=&UsbTestController;UsbTestStick.Speed=UsbHighSpeed;UsbTestStick.Address=6;
  UsbTestStick.Enabled=1;UsbTestStick.Path.PortPathDepth=2;
  UsbTestStick.Path.PortPath[0]=1;UsbTestStick.Path.PortPath[1]=1;
  UsbTestModelEndpoint(&UsbTestKbdIn,TEST_KBD_IN,TEST_KBD_QUEUE,&UsbTestKbd,0x81,USB_ENDPOINT_TYPE_INTERRUPT,8,1);
  UsbTestModelEndpoint(&UsbTestStickIn,TEST_STICK_IN,TEST_STICK_IN_QUEUE,&UsbTestStick,0x81,USB_ENDPOINT_TYPE_BULK,512,0);
  UsbTestModelEndpoint(&UsbTestStickOut,TEST_STICK_OUT,TEST_STICK_OUT_QUEUE,&UsbTestStick,0x02,USB_ENDPOINT_TYPE_BULK,512,0);
  // The model's devices: keyboard EP1 (8-byte reports), stick EP1 IN.
  UsbTestModelSource[0].Address=7;UsbTestModelSource[0].Endpoint=1;UsbTestModelSource[0].Length=8;
  UsbTestModelSource[0].Seed=0x10;
  UsbTestModelSource[1].Address=6;UsbTestModelSource[1].Endpoint=1;UsbTestModelSource[1].Length=512;
  UsbTestModelSource[1].Seed=0x80;
}
static WDFREQUEST UsbTestSubmitIn(ULONG Slot,USB_ENDPOINT *E,URB *Urb,PVOID Buffer,ULONG Length) {
  WDFREQUEST Request;
  memset(Urb,0,sizeof(*Urb));Urb->UrbHeader.Function=URB_FUNCTION_BULK_OR_INTERRUPT_TRANSFER;
  Urb->UrbHeader.Length=sizeof(struct _URB_BULK_OR_INTERRUPT_TRANSFER);
  Urb->UrbBulkOrInterruptTransfer.TransferBuffer=Buffer;
  Urb->UrbBulkOrInterruptTransfer.TransferBufferLength=Length;
  Urb->UrbBulkOrInterruptTransfer.TransferFlags=USBD_TRANSFER_DIRECTION_IN|USBD_SHORT_TRANSFER_OK;
  Request=UsbTestNewRequest(Slot,Urb);
  UsbEnqueue(&UsbTestController,E,Request,JobTransfer,Urb,E->Pending);
  return Request;
}
/* One timer tick: the work item as the system worker would run it. */
static VOID UsbTestTick(ULONG Microseconds) {
  UsbTestClock+=Microseconds;
  UsbTestController.WorkerScheduled=FALSE;
  UsbWork(TEST_WORKER);
}
static ULONG UsbTestRxCsr(ULONG Index) { return UsbTestModelEp[Index].RxCsr; }

/* MusbHostInPipe* register programming and states on their own. */
static VOID UsbTestPipeCore(VOID) {
  USB_CONTROLLER *D=&UsbTestController;MUSB_HOST_IN_PIPE Pipe={0},Bad;
  UCHAR Buffer[1600];uint32_t Done;uint8_t Toggle,Ended,State,Landed;
  UsbTestModelController();
  // Keyboard on EP8 through the TT, as UsbPipeFor programs it.
  Pipe.HwEndpoint=8;Pipe.TransferType=MUSB_TRANSFER_INTERRUPT;Pipe.DeviceAddress=7;
  Pipe.EndpointAddress=0x81;Pipe.DeviceSpeed=MUSB_SPEED_FULL;Pipe.Interval=10;
  Pipe.MaximumPacketLength=8;Pipe.Route.HubAddress=5;Pipe.Route.HubPort=2;
  Bad=Pipe;Bad.HwEndpoint=1;CHECK(MusbHostInPipeOpen(&D->Core,&Bad,0)==MusbInvalid);
  Bad=Pipe;Bad.HwEndpoint=9;CHECK(MusbHostInPipeOpen(&D->Core,&Bad,0)==MusbInvalid);
  Bad=Pipe;Bad.MaximumPacketLength=65;Bad.DeviceSpeed=MUSB_SPEED_HIGH;CHECK(MusbHostInPipeOpen(&D->Core,&Bad,0)==MusbInvalid);
  Bad=Pipe;Bad.EndpointAddress=0x01;CHECK(MusbHostInPipeOpen(&D->Core,&Bad,0)==MusbInvalid);
  Bad=Pipe;Bad.Interval=0;CHECK(MusbHostInPipeOpen(&D->Core,&Bad,0)==MusbInvalid);
  Bad=Pipe;Bad.DeviceSpeed=MUSB_SPEED_HIGH;Bad.Interval=17;Bad.Route.HubAddress=Bad.Route.HubPort=0;
  CHECK(MusbHostInPipeOpen(&D->Core,&Bad,0)==MusbInvalid);
  Bad=Pipe;Bad.TransferType=MUSB_TRANSFER_BULK;Bad.DeviceSpeed=MUSB_SPEED_LOW;CHECK(MusbHostInPipeOpen(&D->Core,&Bad,0)==MusbInvalid);
  CHECK(MusbHostInPipeOpen(&D->Core,&Pipe,1)==MusbOk&&D->CoreLock==0);
  CHECK(UsbTestModelEp[8].RxType==0xb1&&UsbTestModelEp[8].RxInterval==10&&UsbTestModelEp[8].RxMaxP==8);
  CHECK(*(USHORT *)(UsbTestRegisters+0x484+8*8)==7&&*(USHORT *)(UsbTestRegisters+0x486+8*8)==0x0205);
  CHECK(UsbTestModelEp[8].Toggle==1&&UsbTestRxCsr(8)==RXCSR_DISNYET);
  CHECK(MusbHostInPipeState(&D->Core,&Pipe,&State)==MusbOk&&State==MUSB_PIPE_IDLE);
  CHECK(MusbHostInPipeArm(&D->Core,&Pipe)==MusbOk&&(UsbTestRxCsr(8)&RXCSR_H_REQPKT));
  CHECK(MusbHostInPipeArm(&D->Core,&Pipe)==MusbOk&&UsbTestModelEp[8].Requests==1);
  CHECK(MusbHostInPipeState(&D->Core,&Pipe,&State)==MusbOk&&State==MUSB_PIPE_ARMED);
  // Nothing waiting: Receive says so and leaves the request armed.
  CHECK(MusbHostInPipeReceive(&D->Core,&Pipe,Buffer,8,1,&Done,&Toggle,&Ended)==MusbTimeout&&Done==0);
  CHECK(UsbTestRxCsr(8)&RXCSR_H_REQPKT);
  // A report 25 ms later arrives at the third 10 ms poll after arming.
  UsbTestModelSource[0].Pending=1;UsbTestModelSource[0].ReadyAt=UsbTestClock+25000;
  UsbTestClock+=29000;
  CHECK(MusbHostInPipeState(&D->Core,&Pipe,&State)==MusbOk&&State==MUSB_PIPE_ARMED);
  UsbTestClock+=1500;
  CHECK(MusbHostInPipeState(&D->Core,&Pipe,&State)==MusbOk&&State==MUSB_PIPE_READY);
  CHECK(MusbHostInPipeReceive(&D->Core,&Pipe,Buffer,16,4,&Done,&Toggle,&Ended)==MusbOk);
  // An interrupt pipe reads one packet and does not ask for the next.
  CHECK(Done==8&&Toggle==0&&!Ended&&Buffer[0]==0x10&&Buffer[7]==0x17);
  CHECK(!(UsbTestRxCsr(8)&(RXCSR_H_REQPKT|RXCSR_RXPKTRDY)));
  // STALL: reported once, cleared, the endpoint still programmed.
  CHECK(MusbHostInPipeArm(&D->Core,&Pipe)==MusbOk);
  UsbTestModelEp[8].RxCsr|=RXCSR_H_RXSTALL;
  CHECK(MusbHostInPipeState(&D->Core,&Pipe,&State)==MusbOk&&State==MUSB_PIPE_FAULT);
  CHECK(MusbHostInPipeArm(&D->Core,&Pipe)==MusbOk&&UsbTestModelEp[8].Requests==2);
  CHECK(MusbHostInPipeReceive(&D->Core,&Pipe,Buffer,8,1,&Done,&Toggle,&Ended)==MusbStall&&Done==0);
  CHECK(UsbTestRxCsr(8)==RXCSR_DISNYET&&UsbTestModelEp[8].RxType==0xb1&&UsbTestModelEp[8].RxInterval==10);
  // A packet that lands while stopping stays for the next Receive.
  CHECK(MusbHostInPipeArm(&D->Core,&Pipe)==MusbOk);
  UsbTestModelSource[0].Pending=1;UsbTestModelSource[0].ReadyAt=UsbTestClock;UsbTestClock+=10000;
  CHECK(MusbHostInPipeStop(&D->Core,&Pipe,USB_PIPE_SETTLE_FS_US,&Toggle,&Landed)==MusbOk&&Landed&&Toggle==1);
  CHECK(MusbHostInPipeReceive(&D->Core,&Pipe,Buffer,8,1,&Done,&Toggle,&Ended)==MusbOk&&Done==8&&Buffer[0]==0x11);
  // Stopping an idle request waits out the settle time, then nothing pends.
  UsbTestStallUs=0;
  CHECK(MusbHostInPipeArm(&D->Core,&Pipe)==MusbOk);
  CHECK(MusbHostInPipeStop(&D->Core,&Pipe,USB_PIPE_SETTLE_FS_US,&Toggle,&Landed)==MusbOk&&!Landed);
  CHECK(UsbTestStallUs>=USB_PIPE_SETTLE_FS_US&&!(UsbTestRxCsr(8)&RXCSR_H_REQPKT));
  CHECK(MusbHostInPipeClose(&D->Core,&Pipe,&Toggle)==MusbOk&&UsbTestModelEp[8].RxInterval==0&&
        !(UsbTestRxCsr(8)&(RXCSR_RXPKTRDY|RXCSR_H_REQPKT)));
  // Bulk on EP2: no NAK limit, and one Receive follows a burst of packets.
  memset(&Pipe,0,sizeof(Pipe));
  Pipe.HwEndpoint=2;Pipe.TransferType=MUSB_TRANSFER_BULK;Pipe.DeviceAddress=6;
  Pipe.EndpointAddress=0x81;Pipe.DeviceSpeed=MUSB_SPEED_HIGH;Pipe.MaximumPacketLength=512;
  CHECK(MusbHostInPipeOpen(&D->Core,&Pipe,0)==MusbOk);
  CHECK(UsbTestModelEp[2].RxType==0x61&&UsbTestModelEp[2].RxInterval==0&&UsbTestRxCsr(2)==0);
  CHECK(*(USHORT *)(UsbTestRegisters+0x484+8*2)==6&&*(USHORT *)(UsbTestRegisters+0x486+8*2)==0);
  UsbTestModelSource[1].Pending=3;UsbTestModelSource[1].Last=100;UsbTestModelSource[1].ReadyAt=0;
  CHECK(MusbHostInPipeArm(&D->Core,&Pipe)==MusbOk);
  CHECK(MusbHostInPipeReceive(&D->Core,&Pipe,Buffer,sizeof(Buffer),8,&Done,&Toggle,&Ended)==MusbOk);
  CHECK(Done==1124&&Ended&&Toggle==1&&Buffer[0]==0x80&&Buffer[512]==0x81&&Buffer[1024]==0x82);
  CHECK(UsbTestModelEp[2].Packets==3&&!(UsbTestRxCsr(2)&RXCSR_H_REQPKT));
  // More data than room: the packet is dropped and the transfer fails.
  UsbTestModelSource[1].Pending=1;UsbTestModelSource[1].Last=0;
  CHECK(MusbHostInPipeArm(&D->Core,&Pipe)==MusbOk);
  CHECK(MusbHostInPipeReceive(&D->Core,&Pipe,Buffer,100,8,&Done,&Toggle,&Ended)==MusbBufferOverflow&&Done==0);
  CHECK(UsbTestRxCsr(2)==0&&UsbTestModelEp[2].RxType==0x61);
  CHECK(MusbHostInPipeClose(&D->Core,&Pipe,&Toggle)==MusbOk&&D->CoreLock==0);
  // A halted controller still lets pipes be stopped and closed, not armed.
  D->Core.State=MUSB_HOST_STATE_HALTED;
  CHECK(MusbHostInPipeArm(&D->Core,&Pipe)==MusbNotReady);
  CHECK(MusbHostInPipeStop(&D->Core,&Pipe,0,&Toggle,&Landed)==MusbOk);
  CHECK(MusbHostInPipeClose(&D->Core,&Pipe,NULL)==MusbOk);
  UsbTestModel=FALSE;
}

/* Why the keyboard cover was slow and dropped keys, and what pipes change.
 * The figures are model time: MMIO TEST_MMIO_NS each, busy waits as spent. */
static VOID UsbTestPipeScheduling(VOID) {
  USB_CONTROLLER *D=&UsbTestController;URB KbdUrb,StickUrb,NextUrb;UCHAR Report[8];
  WDFREQUEST Kbd,Stick,Next;TEST_REQUEST_SLOT *Slot;USB_REQUEST *R=NULL;
  ULONGLONG Start,Elapsed,Armed;ULONG Ticks,Value;

  /* Before: an idle keyboard interrupt IN on the shared EP1 path. One
   * software poll holds the worker in busy waiting for the 3 ms slice and
   * the 1.25 ms TT settle, and the endpoint is polled only inside it. */
  UsbTestModelController();
  memset(&KbdUrb,0,sizeof(KbdUrb));KbdUrb.UrbHeader.Function=URB_FUNCTION_BULK_OR_INTERRUPT_TRANSFER;
  KbdUrb.UrbHeader.Length=sizeof(struct _URB_BULK_OR_INTERRUPT_TRANSFER);
  KbdUrb.UrbBulkOrInterruptTransfer.TransferBuffer=Report;KbdUrb.UrbBulkOrInterruptTransfer.TransferBufferLength=8;
  KbdUrb.UrbBulkOrInterruptTransfer.TransferFlags=USBD_TRANSFER_DIRECTION_IN;
  Kbd=UsbTestNewRequest(0,&KbdUrb);Slot=UsbTestFindRequest(Kbd);
  CHECK(UsbNewRequest(D,&UsbTestKbdIn,Kbd,JobTransfer,&KbdUrb,&R)==STATUS_SUCCESS);
  Slot->OriginQueue=TEST_KBD_QUEUE;
  Start=UsbTestClock;UsbTestStallUs=0;
  UsbRunTransfer(D,&UsbTestKbdIn,R);
  Elapsed=UsbTestClock-Start;
  CHECK(UsbTestRealCoreStatus==MusbTimeout&&UsbTestRequeueCalls==1&&Slot->CompletionCount==0);
  CHECK(UsbTestStallUs>=4000U);
  CHECK(Elapsed>=4000U&&Elapsed<=6000U);
  CHECK(UsbTestModelArmedUs(1)<=USB_INTERRUPT_POLL_SLICE_MS*1000U+100U);
  CHECK(UsbTestModelArmedUs(1)*100U<Elapsed*75U);
  // Three such interfaces (1a86:1305 MI_00..02) at bInterval 1 are due every
  // pass: 3 x 4.25 ms of busy waiting per worker pass. A bulk IN pass on EP1
  // moves at most USB_DATA_SLICE_PACKETS packets (16 KiB).
  CHECK(USB_DATA_SLICE_PACKETS*512U==16384U);

  /* After: pipes. The keyboard waits on EP8 armed in hardware, the stick
   * reads 64 KiB on EP2, all in one work item without busy waiting. */
  UsbTestModelController();
  UsbTestModelSource[1].Pending=128;UsbTestModelSource[1].ReadyAt=0;
  Kbd=UsbTestSubmitIn(0,&UsbTestKbdIn,&KbdUrb,Report,8);
  Stick=UsbTestSubmitIn(1,&UsbTestStickIn,&StickUrb,UsbTestStickBuffer,sizeof(UsbTestStickBuffer));
  Start=UsbTestClock;UsbTestStallUs=0;
  UsbTestTick(0);
  Elapsed=UsbTestClock-Start;
  CHECK(UsbTestKbdIn.Pipe==8&&UsbTestStickIn.Pipe==2&&UsbTestStickOut.Pipe==0);
  CHECK(UsbTestModelEp[8].RxType==0xb1&&UsbTestModelEp[8].RxInterval==1&&(UsbTestRxCsr(8)&RXCSR_H_REQPKT));
  CHECK(*(USHORT *)(UsbTestRegisters+0x486+8*8)==0x0205);
  CHECK(UsbTestStallUs==0&&UsbTestRealDataCalls==0);
  UsbTestRunDpc();
  Slot=UsbTestFindRequest(Stick);
  CHECK(Slot->CompletionCount==1&&Slot->CompletionStatus==STATUS_SUCCESS);
  CHECK(StickUrb.UrbBulkOrInterruptTransfer.TransferBufferLength==sizeof(UsbTestStickBuffer));
  CHECK(UsbTestStickBuffer[0]==0x80&&UsbTestStickBuffer[512]==0x81&&UsbTestStickBuffer[65535]==(UCHAR)(0x80+127+511));
  CHECK(UsbTestModelEp[2].Packets==128&&UsbTestStickIn.Toggle==0);
  // 128 packets of 512 bytes by PIO in this model's time, under the budget.
  CHECK(Elapsed<USB_WORK_BUDGET_US&&UsbTestController.Stats.InBytes==65536U);
  CHECK(UsbTestFindRequest(Kbd)->CompletionCount==0&&UsbTestKbdIn.Inflight==1);

  /* The stick is busy (NAKs) for 3 ms with a CSW read pending; a key goes
   * down at +2.3 ms. Timer ticks of 1 ms: no busy waiting, the keyboard is
   * polled by the controller the whole time, its report is read at the
   * first tick after it arrives, and the CSW one tick after the stick. */
  Stick=UsbTestSubmitIn(1,&UsbTestStickIn,&StickUrb,UsbTestStickBuffer,13);
  UsbTestModelSource[1].Pending=1;UsbTestModelSource[1].Last=13;UsbTestModelSource[1].ReadyAt=UsbTestClock+3000;
  UsbTestModelSource[0].Pending=1;UsbTestModelSource[0].ReadyAt=UsbTestClock+2300;
  Start=UsbTestClock;Armed=UsbTestModelArmedUs(8);UsbTestStallUs=0;
  for(Ticks=0;Ticks<8&&(UsbTestFindRequest(Kbd)->CompletionCount==0||UsbTestFindRequest(Stick)->CompletionCount==0);Ticks++) {
    UsbTestTick(1000);UsbTestRunDpc();
  }
  CHECK(UsbTestStallUs==0);
  CHECK(UsbTestFindRequest(Kbd)->CompletionCount==1&&Report[0]==0x10&&
        KbdUrb.UrbBulkOrInterruptTransfer.TransferBufferLength==8&&UsbTestKbdIn.Toggle==1);
  CHECK(UsbTestFindRequest(Stick)->CompletionCount==1&&StickUrb.UrbBulkOrInterruptTransfer.TransferBufferLength==13);
  CHECK(Ticks<=5);
  // The keyboard endpoint had an IN request outstanding until its report:
  // the controller polled it every frame, whatever the stick was doing.
  CHECK((UsbTestModelArmedUs(8)-Armed)*100U>=(UsbTestClock-Start)*95U);

  /* HIDUSB resubmits; the pipe is armed again on the next pass. */
  Next=UsbTestSubmitIn(2,&UsbTestKbdIn,&NextUrb,Report,8);
  UsbTestTick(1000);
  CHECK((UsbTestRxCsr(8)&RXCSR_H_REQPKT)&&UsbTestFindRequest(Next)->CompletionCount==0);

  // A full window with real traffic stays in RAM. Only a new fault persists.
  ULONG Writes=UsbTestDiagWrites;
  UsbTestTick((ULONG)USB_DIAG_WINDOW_US);
  CHECK(UsbTestDiagWrites==Writes);
  CHECK(D->Published.Packets>=128 && D->Published.Works==D->Stats.Works);
  D->Stats.PipeFaults++;
  UsbTestTick((ULONG)USB_DIAG_WINDOW_US);
  CHECK(UsbTestDiagWrites>Writes);
  CHECK(UsbTestDiagValue(L"Pipes",&Value)&&Value==((1UL<<2)|(1UL<<8)));
  CHECK(UsbTestDiagValue(L"PipeOpens",&Value)&&Value==2);
  CHECK(UsbTestDiagValue(L"PipeRefusals",&Value)&&Value==0);
  CHECK(UsbTestDiagValue(L"SpinPermille",&Value)&&Value==0);
  CHECK(UsbTestDiagValue(L"InKiB",&Value)&&Value==64);
  CHECK(UsbTestDiagValue(L"Processors",&Value)&&Value==8);
  CHECK(UsbTestDiagValue(L"MaxGapUs",&Value));

  /* Cancelling the last keyboard URB stops the polling (Linux leaves an
   * hw_ep idle without a URB); a new URB arms it again. */
  CHECK(UsbTestRemoveQueuedRequest(TEST_KBD_QUEUE,Next));
  UsbQueuedCancel(TEST_KBD_QUEUE,Next);UsbTestRunDpc();
  CHECK(UsbTestKbdIn.Inflight==0);
  UsbTestTick(1000);
  CHECK(!(UsbTestRxCsr(8)&RXCSR_H_REQPKT)&&UsbTestKbdIn.Pipe==8);
  Next=UsbTestSubmitIn(3,&UsbTestKbdIn,&NextUrb,Report,8);
  UsbTestTick(1000);
  CHECK(UsbTestRxCsr(8)&RXCSR_H_REQPKT);
  CHECK(UsbTestRemoveQueuedRequest(TEST_KBD_QUEUE,Next));
  UsbQueuedCancel(TEST_KBD_QUEUE,Next);UsbTestRunDpc();

  /* A pipe ends with its endpoint: an endpoint reset (toggle to DATA0)
   * releases the stick pipe and keeps the reset toggle; a stop without a
   * reset keeps the hardware toggle. Both endpoints let go of the hardware. */
  {
    ENDPOINT_RESET Reset={0};
    Reset.Size=sizeof(Reset);Reset.Endpoint=TEST_STICK_IN;
    UsbTestStickIn.Toggle=1;
    UsbEndpointReset(TEST_UCX,TEST_STICK_IN,UsbTestNewRequest(5,&Reset));
    CHECK(UsbTestRequests[5].CompletionCount==1&&UsbTestRequests[5].CompletionStatus==STATUS_SUCCESS);
  }
  UsbTestKbdIn.Stopped=1;
  UsbTestTick(1000);
  CHECK(UsbTestStickIn.Pipe==0&&UsbTestKbdIn.Pipe==0&&D->Stats.PipeMask==0);
  CHECK(UsbTestStickIn.Toggle==0&&UsbTestKbdIn.Toggle==UsbTestModelEp[8].Toggle);
  CHECK(UsbTestModelEp[2].RxInterval==0&&UsbTestModelEp[8].RxInterval==0&&UsbTestRxCsr(2)==0&&
        !(UsbTestRxCsr(8)&(RXCSR_H_REQPKT|RXCSR_RXPKTRDY)));
  CHECK(UsbTestExtraRefs[0]==0&&UsbTestExtraRefs[1]==0);
  UsbTestModel=FALSE;
}

/* D0 exit leaves every RX endpoint idle for the platform idle checks; seven
 * pipes in use leave the next IN endpoint on the EP1 path. */
static VOID UsbTestPipeQuiesceAndExhaustion(VOID) {
  USB_CONTROLLER *D=&UsbTestController;URB KbdUrb,ExtraUrb;UCHAR Report[8],Extra[8];
  WDFREQUEST Kbd,More;ULONG I;

  UsbTestModelController();
  Kbd=UsbTestSubmitIn(0,&UsbTestKbdIn,&KbdUrb,Report,8);
  UsbTestTick(0);
  CHECK(UsbTestKbdIn.Pipe==8&&(UsbTestRxCsr(8)&RXCSR_H_REQPKT)&&UsbTestExtraRefs[0]==1+1);
  CHECK(UsbQuiesce(D,TRUE,NULL)==STATUS_SUCCESS);
  CHECK(UsbTestKbdIn.Pipe==0&&D->PipeGeneration==1&&!(UsbTestRxCsr(8)&(RXCSR_H_REQPKT|RXCSR_RXPKTRDY)));
  CHECK(UsbTestModelEp[8].RxInterval==0);
  UNREFERENCED_PARAMETER(Kbd);

  /* Seven devices already hold EP2..EP8 (a filler keyboard each). */
  UsbTestModelController();
  memset(&UsbTestFiller,0,sizeof(UsbTestFiller));
  UsbTestFiller.Controller=D;UsbTestFiller.Speed=UsbHighSpeed;UsbTestFiller.Address=9;UsbTestFiller.Enabled=1;
  for(I=0;I<7;I++) {
    USB_PIPE *P=&D->Pipes[MUSB_HOST_PIPE_FIRST_ENDPOINT+I];
    memset(&UsbTestFillerEp[I],0,sizeof(UsbTestFillerEp[I]));
    UsbTestFillerEp[I].Device=&UsbTestFiller;UsbTestFillerEp[I].Controller=D;
    P->Owner=&UsbTestFillerEp[I];P->Pipe.DeviceAddress=9;P->Pipe.HwEndpoint=(uint8_t)(MUSB_HOST_PIPE_FIRST_ENDPOINT+I);
  }
  memset(&UsbTestExtraIn,0,sizeof(UsbTestExtraIn));
  UsbTestModelEndpoint(&UsbTestExtraIn,TEST_EXTRA_IN,TEST_EXTRA_QUEUE,&UsbTestKbd,0x82,USB_ENDPOINT_TYPE_INTERRUPT,8,1);
  More=UsbTestSubmitIn(1,&UsbTestExtraIn,&ExtraUrb,Extra,8);
  UsbTestStallUs=0;
  UsbTestTick(0);
  CHECK(UsbTestExtraIn.Pipe==0&&D->Stats.PipeRefusals==1&&UsbTestRealDataCalls==1);
  // The EP1 path still serves it, at its old price.
  CHECK(UsbTestStallUs>=USB_INTERRUPT_POLL_SLICE_MS*1000U);
  CHECK(UsbTestFindRequest(More)->CompletionCount==0);
  for(I=0;I<7;I++) D->Pipes[MUSB_HOST_PIPE_FIRST_ENDPOINT+I].Owner=NULL;
  UsbTestModel=FALSE;
}

/* ---- Control transfers, on the same model ----
 * The default endpoints of the stick (address 6) and the keyboard (address 7)
 * share EP0. */
#define TEST_STICK_EP0 ((UCXENDPOINT)(ULONG_PTR)0x7105)
#define TEST_KBD_EP0 ((UCXENDPOINT)(ULONG_PTR)0x7106)
#define TEST_STICK_EP0_QUEUE ((WDFQUEUE)(ULONG_PTR)0x7205)
#define TEST_KBD_EP0_QUEUE ((WDFQUEUE)(ULONG_PTR)0x7206)
#define TEST_PLAIN_URB MAXULONG // URB_FUNCTION_CONTROL_TRANSFER, which has no timeout field
static USB_ENDPOINT UsbTestStickEp0,UsbTestKbdEp0;

static VOID UsbTestControlController(VOID) {
  UsbTestModelController();
  UsbTestModelEndpoint(&UsbTestStickEp0,TEST_STICK_EP0,TEST_STICK_EP0_QUEUE,&UsbTestStick,0,USB_ENDPOINT_TYPE_CONTROL,64,0);
  UsbTestModelEndpoint(&UsbTestKbdEp0,TEST_KBD_EP0,TEST_KBD_EP0_QUEUE,&UsbTestKbd,0,USB_ENDPOINT_TYPE_CONTROL,64,0);
  UsbTestStick.DefaultEndpoint=&UsbTestStickEp0;UsbTestKbd.DefaultEndpoint=&UsbTestKbdEp0;
}
static WDFREQUEST UsbTestSubmitControl(ULONG Slot,USB_ENDPOINT *E,URB *Urb,UCHAR Type,PVOID Buffer,USHORT Length,ULONG Timeout) {
  UCHAR Setup[8]={Type,6,0,1,0,0,(UCHAR)Length,(UCHAR)(Length>>8)};
  WDFREQUEST Request=UsbTestNewRequest(Slot,Urb);
  memset(Urb,0,sizeof(*Urb));
  if(Timeout==TEST_PLAIN_URB) {
    Urb->UrbHeader.Function=URB_FUNCTION_CONTROL_TRANSFER;Urb->UrbHeader.Length=sizeof(struct _URB_CONTROL_TRANSFER);
    Urb->UrbControlTransfer.TransferBuffer=Buffer;Urb->UrbControlTransfer.TransferBufferLength=Length;
    memcpy(Urb->UrbControlTransfer.SetupPacket,Setup,sizeof(Setup));
  } else {
    Urb->UrbHeader.Function=URB_FUNCTION_CONTROL_TRANSFER_EX;Urb->UrbHeader.Length=sizeof(struct _URB_CONTROL_TRANSFER_EX);
    Urb->UrbControlTransferEx.TransferBuffer=Buffer;Urb->UrbControlTransferEx.TransferBufferLength=Length;
    Urb->UrbControlTransferEx.Timeout=Timeout;
    memcpy(Urb->UrbControlTransferEx.SetupPacket,Setup,sizeof(Setup));
  }
  UsbEnqueue(&UsbTestController,E,Request,JobTransfer,Urb,E->Pending);
  return Request;
}
/* R was completed once with this status and nothing refers to it any more. */
#define CONTROL_ENDED(R,U,S,Us) do { \
    UsbTestRunDpc(); \
    CHECK(UsbTestFindRequest(R)->CompletionCount==1 && UsbTestFindRequest(R)->CompletionStatus==(S) && \
          (U).UrbHeader.Status==(Us) && !UsbTestFindRequest(R)->References); \
  } while(0)
#define EP0_IDLE() CHECK(!UsbTestController.Control.Request && !UsbTestModelEp0.Csr && !UsbTestPoolInUse && \
    !UsbTestExtraRefs[3] && !UsbTestExtraRefs[4])

/* A device that takes 20 ms for each answer holds neither the worker nor the
 * other endpoints: the work items stay short without busy waiting, a key and
 * a stick read are served as if EP0 were idle. */
static VOID UsbTestControlBesideOthers(VOID) {
  USB_CONTROLLER *D=&UsbTestController;URB SlowUrb,KbdUrb,StickUrb;UCHAR Report[8],Descriptor[18];
  WDFREQUEST Slow,Kbd,Stick;ULONGLONG Start;ULONG Ticks;
  UsbTestControlController();
  UsbTestModelEp0.Length=sizeof(Descriptor);UsbTestModelEp0.NakUs=20000;
  Slow=UsbTestSubmitControl(0,&UsbTestStickEp0,&SlowUrb,0x80,Descriptor,sizeof(Descriptor),TEST_PLAIN_URB);
  Kbd=UsbTestSubmitIn(1,&UsbTestKbdIn,&KbdUrb,Report,8);
  Start=UsbTestClock;UsbTestStallUs=0;
  UsbTestTick(0);
  // The SETUP packet was taken; the IN token stays out. The request waits,
  // cancelable, at the head of its queue.
  CHECK(UsbTestModelEp0.Setups==1&&UsbTestModelEp0.Address[0]==6&&UsbTestModelEp0.Csr==0x0020U);
  CHECK(D->Control.Request==&UsbTestFindRequest(Slow)->Context&&D->Control.Owner==&UsbTestStickEp0);
  CHECK(UsbTestFindQueue(TEST_STICK_EP0_QUEUE)->Count==1&&!UsbTestMarkCalls);
  CHECK(UsbTestFindRequest(Slow)->References==1&&UsbTestExtraRefs[3]==1+1);
  CHECK(UsbTestKbdIn.Pipe==8);
  UsbTestModelSource[0].Pending=1;UsbTestModelSource[0].ReadyAt=UsbTestClock+2300;
  Stick=UsbTestSubmitIn(2,&UsbTestStickIn,&StickUrb,UsbTestStickBuffer,13);
  UsbTestModelSource[1].Pending=1;UsbTestModelSource[1].Last=13;UsbTestModelSource[1].ReadyAt=UsbTestClock+3000;
  for(Ticks=0;Ticks<5;Ticks++) {UsbTestTick(1000);UsbTestRunDpc();}
  CHECK(UsbTestFindRequest(Kbd)->CompletionCount==1&&Report[0]==0x10);
  CHECK(UsbTestFindRequest(Stick)->CompletionCount==1&&UsbTestFindRequest(Slow)->CompletionCount==0);
  for(;Ticks<60&&!UsbTestFindRequest(Slow)->CompletionCount;Ticks++) {UsbTestTick(1000);UsbTestRunDpc();}
  // The data and the status stage took 20 ms each.
  CHECK(UsbTestClock-Start>=40000U&&UsbTestClock-Start<=44000U);
  CONTROL_ENDED(Slow,SlowUrb,STATUS_SUCCESS,USBD_STATUS_SUCCESS);
  CHECK(SlowUrb.UrbControlTransfer.TransferBufferLength==sizeof(Descriptor)&&Descriptor[0]==0x30&&Descriptor[17]==0x41);
  CHECK(UsbTestModelEp0.Setups==1&&UsbTestStallUs==0&&D->Stats.MaxWorkUs<1000U);
  // Recorded as the longest transfer: address 6, EP0, no error.
  CHECK(D->Stats.MaxXferUs>=40000U&&D->Stats.MaxXferId==0x00060000U);
  EP0_IDLE();
  UsbTestModel=FALSE;
}

/* A URB without a timeout field gets the five seconds of USB 2.0 9.2.6.1. The
 * _EX URB gives milliseconds, and 0 for none (MSDN _URB_CONTROL_TRANSFER_EX). */
static VOID UsbTestControlTimeouts(VOID) {
  static const struct { ULONG Timeout,Us; } Cases[]={{TEST_PLAIN_URB,5000000},{20,20000},{7000,7000000},{0,0}};
  USB_CONTROLLER *D=&UsbTestController;URB Urb;UCHAR Buffer[8];WDFREQUEST Request;
  UsbTestControlController();
  UsbTestModelEp0.Length=sizeof(Buffer);
  for(ULONG I=0;I<ARRAYSIZE(Cases);I++) {
    UsbTestModelEp0.NakUs=MAXULONGLONG;
    Request=UsbTestSubmitControl(0,&UsbTestStickEp0,&Urb,0x80,Buffer,sizeof(Buffer),Cases[I].Timeout);
    UsbTestTick(0);
    if(!Cases[I].Us) {
      UsbTestTick(600000000U);
      CHECK(D->Control.Request&&!UsbTestFindRequest(Request)->CompletionCount);
      UsbTestModelEp0.NakUs=0;
      UsbTestTick(1000);
      CONTROL_ENDED(Request,Urb,STATUS_SUCCESS,USBD_STATUS_SUCCESS);
    } else {
      UsbTestTick((ULONG)(D->Control.Started+Cases[I].Us-UsbTestClock)-1000U);
      CHECK(D->Control.Request&&!UsbTestFindRequest(Request)->CompletionCount);
      UsbTestTick(1000);
      CONTROL_ENDED(Request,Urb,STATUS_IO_TIMEOUT,USBD_STATUS_TIMEOUT);
      if(!I) CHECK(D->Stats.MaxXferUs>=5000000U&&D->Stats.MaxXferId==(((ULONG)MusbTimeout<<24)|0x00060000U));
    }
    CHECK(UsbTestModelEp0.Setups==I+1U);
    EP0_IDLE();
  }
  // An answer that is in counts, even when the worker comes after the deadline.
  UsbTestModelEp0.NakUs=8000;
  Request=UsbTestSubmitControl(0,&UsbTestStickEp0,&Urb,0x80,Buffer,sizeof(Buffer),20);
  UsbTestTick(0);UsbTestTick(9000);
  CHECK(UsbTestModelEp0.Csr==0x0042U);
  UsbTestTick(30000);
  CONTROL_ENDED(Request,Urb,STATUS_SUCCESS,USBD_STATUS_SUCCESS);
  EP0_IDLE();
  UsbTestModel=FALSE;
}

/* EP0 lets go of a transfer whose request, endpoint, device or port is gone,
 * and its SETUP packet is never sent a second time. */
static VOID UsbTestControlEndings(VOID) {
  enum { Cancel,CancelBetweenLooks,CancelAtRequeue,StopEndpoint,DisableDevice,NewAddress,PortDisabled,BadUrb,Stall,LeaveD0,Endings };
  USB_CONTROLLER *D=&UsbTestController;URB Urb,NextUrb;UCHAR Buffer[18],NextBuffer[18];
  UsbTestControlController();
  UsbTestModelEp0.Length=sizeof(Buffer);
  for(ULONG Case=0;Case<Endings;Case++) {
    WDFREQUEST Request,Next;TEST_REQUEST_SLOT *Slot;const ULONG Setups=UsbTestModelEp0.Setups;
    UsbTestModelEp0.NakUs=Case==Stall?2000:MAXULONGLONG;UsbTestModelEp0.Stall=Case==Stall;
    Request=UsbTestSubmitControl(0,&UsbTestStickEp0,&Urb,0x80,Buffer,sizeof(Buffer),TEST_PLAIN_URB);
    Slot=UsbTestFindRequest(Request);
    UsbTestTick(0);
    CHECK(D->Control.Request==&Slot->Context&&UsbTestModelEp0.Csr==0x0020U);
    if(Case==Cancel || Case==CancelBetweenLooks) {
      CHECK(UsbTestRemoveQueuedRequest(TEST_STICK_EP0_QUEUE,Request));
      UsbQueuedCancel(TEST_STICK_EP0_QUEUE,Request);UsbTestRunDpc();
      // Completed at once; EP0 still refers to it until the worker comes.
      CHECK(Slot->CompletionStatus==STATUS_CANCELLED&&Urb.UrbHeader.Status==USBD_STATUS_CANCELED&&Slot->References==1);
    }
    switch(Case) {
    case CancelAtRequeue:
      /* The IRP is cancelled while the worker has the request for a step:
       * WdfRequestRequeue succeeds and EvtIoCanceledOnQueue runs inside it. */
      UsbTestCancelIrpInCore=TRUE;
      UsbTestTick(1000);UsbTestRunDpc();
      CHECK(Slot->CompletionCount==1&&Slot->CompletionStatus==STATUS_CANCELLED&&
            Urb.UrbHeader.Status==USBD_STATUS_CANCELED&&!UsbTestFindQueue(TEST_STICK_EP0_QUEUE)->Count);
      break;
    case CancelBetweenLooks: // in the same pass the queue returns the next request
      Next=UsbTestSubmitControl(1,&UsbTestStickEp0,&NextUrb,0x80,NextBuffer,sizeof(NextBuffer),TEST_PLAIN_URB);
      UsbTestModelEp0.NakUs=0;
      UsbServiceControl(D,&UsbTestStickEp0);
      CONTROL_ENDED(Next,NextUrb,STATUS_SUCCESS,USBD_STATUS_SUCCESS);
      CHECK(UsbTestModelEp0.Setups==Setups+2U&&NextBuffer[17]==0x41);
      break;
    case StopEndpoint:UsbTestStickEp0.Stopped=1;break;
    case DisableDevice:UsbTestStick.Enabled=0;break;
    case NewAddress:UsbTestStick.Address=9;break;
    case PortDisabled:D->Core.PortStatus&=(uint16_t)~MUSB_PORT_ENABLE;break;
    case LeaveD0:
      CHECK(UsbQuiesce(D,TRUE,NULL)==STATUS_SUCCESS);
      CHECK(!D->Control.Request&&!UsbTestModelEp0.Csr);
      UsbTestModel=FALSE;
      return;
    case BadUrb:Urb.UrbHeader.Length=0;break;
    }
    UsbTestTick(1000);
    if(Case==StopEndpoint) CHECK(!UsbTestDpcQueued&&!Slot->References&&!D->Control.Request&&!UsbTestModelEp0.Csr);
    UsbTestStickEp0.Stopped=0;UsbTestStick.Enabled=1;D->Core.PortStatus|=MUSB_PORT_ENABLE;
    UsbTestTick(1000);
    if(Case==BadUrb) CONTROL_ENDED(Request,Urb,STATUS_INVALID_PARAMETER,USBD_STATUS_INVALID_PARAMETER);
    else if(Case==Stall) CONTROL_ENDED(Request,Urb,STATUS_UNSUCCESSFUL,USBD_STATUS_STALL_PID);
    else if(Case==CancelAtRequeue) CONTROL_ENDED(Request,Urb,STATUS_CANCELLED,USBD_STATUS_CANCELED);
    else if(Case!=Cancel && Case!=CancelBetweenLooks)
      CONTROL_ENDED(Request,Urb,STATUS_DEVICE_NOT_CONNECTED,USBD_STATUS_DEVICE_GONE);
    CHECK(UsbTestModelEp0.Setups==Setups+1U+(Case==CancelBetweenLooks));
    EP0_IDLE();
    // EP0 serves the next transfer.
    UsbTestModelEp0.NakUs=0;UsbTestModelEp0.Stall=FALSE;
    Next=UsbTestSubmitControl(2,&UsbTestStickEp0,&NextUrb,0x80,NextBuffer,sizeof(NextBuffer),TEST_PLAIN_URB);
    UsbTestTick(1000);
    CONTROL_ENDED(Next,NextUrb,STATUS_SUCCESS,USBD_STATUS_SUCCESS);
    EP0_IDLE();
  }
}

/* EP0 takes one transfer at a time; SET_ADDRESS is the next after the one
 * under way. */
static VOID UsbTestControlOrder(VOID) {
  USB_CONTROLLER *D=&UsbTestController;URB FirstUrb,SecondUrb,KbdUrb;UCHAR First[18],Second[18],Third[18];
  USBDEVICE_ADDRESS Address={0};WDFREQUEST Requests[4];TEST_REQUEST_SLOT *Slot;ULONG Ticks;
  UsbTestControlController();
  UsbTestModelEp0.Length=sizeof(First);UsbTestModelEp0.NakUs=3000;
  UsbTestKbd.Handle=TEST_USBDEVICE;UsbTestAddContext((WDFOBJECT)TEST_USBDEVICE,&UsbTestKbd);
  Requests[0]=UsbTestSubmitControl(0,&UsbTestStickEp0,&FirstUrb,0x80,First,sizeof(First),TEST_PLAIN_URB);
  UsbTestTick(0);
  Requests[1]=UsbTestSubmitControl(1,&UsbTestStickEp0,&SecondUrb,0x80,Second,sizeof(Second),TEST_PLAIN_URB);
  Requests[2]=UsbTestSubmitControl(2,&UsbTestKbdEp0,&KbdUrb,0x80,Third,sizeof(Third),TEST_PLAIN_URB);
  UsbTestKbd.Address=0;
  Address.Size=sizeof(Address);Address.UsbDevice=TEST_USBDEVICE;
  Requests[3]=UsbTestNewRequest(3,&Address);UsbAddressDevice(TEST_UCX,Requests[3]);
  Slot=UsbTestFindRequest(Requests[3]);
  UsbTestTick(1000);
  CHECK(D->AddressWaiting&&UsbTestModelEp0.Setups==1&&UsbTestFindQueue(TEST_MANAGEMENT)->Count==1);
  for(Ticks=0;Ticks<12&&!Slot->CompletionCount;Ticks++) {UsbTestTick(1000);UsbTestRunDpc();}
  CONTROL_ENDED(Requests[0],FirstUrb,STATUS_SUCCESS,USBD_STATUS_SUCCESS);
  CHECK(Slot->CompletionStatus==STATUS_SUCCESS&&!Slot->References&&Address.Address==1&&UsbTestKbd.Address==1);
  CHECK(UsbTestModelEp0.Address[1]==0&&UsbTestModelEp0.Out[9]==5&&UsbTestModelEp0.Out[10]==1);
  CHECK(UsbTestDelayCalls==1&&UsbTestDelayInterval==-20000LL);
  CHECK(UsbTestFindRequest(Requests[1])->CompletionCount==0&&UsbTestFindRequest(Requests[2])->CompletionCount==0);
  for(Ticks=0;Ticks<20;Ticks++) {UsbTestTick(1000);UsbTestRunDpc();}
  CONTROL_ENDED(Requests[1],SecondUrb,STATUS_SUCCESS,USBD_STATUS_SUCCESS);
  CONTROL_ENDED(Requests[2],KbdUrb,STATUS_SUCCESS,USBD_STATUS_SUCCESS);
  CHECK(UsbTestModelEp0.Setups==4&&UsbTestModelEp0.Address[2]+UsbTestModelEp0.Address[3]==6+1);
  EP0_IDLE();

  // A device that never answers SET_ADDRESS: 5 s, then a failure without an address.
  UsbTestKbd.Address=0;UsbTestModelEp0.NakUs=MAXULONGLONG;Address.Address=77;
  Requests[3]=UsbTestNewRequest(3,&Address);UsbAddressDevice(TEST_UCX,Requests[3]);
  Slot=UsbTestFindRequest(Requests[3]);
  UsbTestTick(0);
  CHECK(D->Control.Request&&!D->Control.Owner&&!UsbTestModelEp0.Address[4]);
  UsbTestTick(4998000);CHECK(!UsbTestDpcQueued);
  UsbTestTick(3000);UsbTestRunDpc();
  CHECK(Slot->CompletionStatus==STATUS_IO_TIMEOUT&&!Slot->References&&!Address.Address&&!UsbTestKbd.Address);
  EP0_IDLE();
  // The port is lost meanwhile: failed, and the SETUP packet not repeated.
  Requests[3]=UsbTestNewRequest(3,&Address);UsbAddressDevice(TEST_UCX,Requests[3]);
  Slot=UsbTestFindRequest(Requests[3]);
  UsbTestTick(0);
  D->Core.PortStatus&=(uint16_t)~MUSB_PORT_ENABLE;
  UsbTestTick(1000);UsbTestRunDpc();
  CHECK(Slot->CompletionCount==1&&Slot->CompletionStatus==STATUS_DEVICE_NOT_READY&&!Slot->References&&!UsbTestKbd.Address);
  CHECK(UsbTestModelEp0.Setups==6&&!D->AddressWaiting);
  EP0_IDLE();
  D->Core.PortStatus|=MUSB_PORT_ENABLE;

  /* SET_ADDRESS cancelled (UCX gives up on the device): 0 while it waits for
   * the transfer on EP0, 1 in the queue with its own transfer on EP0, 2 by an
   * IRP cancelled during its step. EP0 is free at the next work item and the
   * device keeps address 0. */
  for(ULONG Case=0;Case<3;Case++) {
    const ULONG Setups=UsbTestModelEp0.Setups;
    UsbTestKbd.Address=0;UsbTestModelEp0.NakUs=MAXULONGLONG;
    if(!Case) {
      Requests[0]=UsbTestSubmitControl(0,&UsbTestStickEp0,&FirstUrb,0x80,First,sizeof(First),TEST_PLAIN_URB);
      UsbTestTick(0);
    }
    Requests[3]=UsbTestNewRequest(3,&Address);UsbAddressDevice(TEST_UCX,Requests[3]);
    Slot=UsbTestFindRequest(Requests[3]);
    UsbTestTick(1000);
    CHECK(D->AddressWaiting&&UsbTestFindQueue(TEST_MANAGEMENT)->Count==1&&UsbTestModelEp0.Setups==Setups+1U);
    CHECK(Case?D->Control.Request==&Slot->Context:D->Control.Owner==&UsbTestStickEp0);
    if(Case==2) {UsbTestCancelIrpInCore=TRUE;UsbTestTick(1000);}
    else {
      CHECK(UsbTestRemoveQueuedRequest(TEST_MANAGEMENT,Requests[3]));
      UsbQueuedCancel(TEST_MANAGEMENT,Requests[3]);
    }
    UsbTestRunDpc();
    CHECK(Slot->CompletionCount==1&&Slot->CompletionStatus==STATUS_CANCELLED&&!UsbTestKbd.Address);
    CHECK(!UsbTestFindQueue(TEST_MANAGEMENT)->Count);
    UsbTestModelEp0.NakUs=0;
    UsbTestTick(1000);UsbTestTick(1000);
    if(!Case) CONTROL_ENDED(Requests[0],FirstUrb,STATUS_SUCCESS,USBD_STATUS_SUCCESS);
    CHECK(!Slot->References&&!D->AddressWaiting&&UsbTestModelEp0.Setups==Setups+1U&&!UsbTestKbd.Address);
    EP0_IDLE();
  }
  UsbTestModel=FALSE;
}

/* Data stages of several packets, straight and through an MDL, in one work
 * item when the device answers at once. */
static VOID UsbTestControlData(VOID) {
  URB Urb;UCHAR Data[200];WDFREQUEST Request;MDL Mdl={0};
  UsbTestControlController();
  for(ULONG Case=0;Case<4;Case++) {
    const BOOLEAN In=Case<2,Mapped=(Case&1U)!=0;const USHORT Length=In?200:130;
    UsbTestModelEp0.Length=Length;UsbTestModelEp0.OutLength=0;
    for(ULONG I=0;I<sizeof(Data);I++) Data[I]=In?0:(UCHAR)(0x90U+I);
    Request=UsbTestSubmitControl(0,&UsbTestStickEp0,&Urb,In?0x80:0,Data,Length,1000);
    if(Mapped) {
      Mdl.MappedSystemVa=Data;Mdl.ByteCount=Length;
      Urb.UrbControlTransferEx.TransferBuffer=NULL;Urb.UrbControlTransferEx.TransferBufferMDL=&Mdl;
    }
    UsbTestTick(0);
    CONTROL_ENDED(Request,Urb,STATUS_SUCCESS,USBD_STATUS_SUCCESS);
    CHECK(Urb.UrbControlTransferEx.TransferBufferLength==Length&&!UsbTestRequeueCalls);
    for(ULONG I=0;I<Length;I++)
      CHECK(In?Data[I]==(UCHAR)(0x30U+I):UsbTestModelEp0.Out[8+I]==(UCHAR)(0x90U+I));
    CHECK(UsbTestModelEp0.OutLength==(In?8U:138U));
    EP0_IDLE();
  }
  // Fewer bytes than asked for: an error unless the client allows it.
  for(ULONG Case=0;Case<2;Case++) {
    UsbTestModelEp0.Length=70;
    Request=UsbTestSubmitControl(0,&UsbTestStickEp0,&Urb,0x80,Data,200,1000);
    Urb.UrbControlTransferEx.TransferFlags=Case?USBD_SHORT_TRANSFER_OK:0;
    UsbTestTick(1000);
    if(Case) CONTROL_ENDED(Request,Urb,STATUS_SUCCESS,USBD_STATUS_SUCCESS);
    else CONTROL_ENDED(Request,Urb,STATUS_DEVICE_DATA_ERROR,USBD_STATUS_ERROR_SHORT_TRANSFER);
    CHECK(Urb.UrbControlTransferEx.TransferBufferLength==70);
    EP0_IDLE();
  }
  UsbTestModel=FALSE;
}

/* An endpoint reset is the data toggle (MSDN EVT_UCX_ENDPOINT_RESET; Linux
 * usb_hcd_reset_endpoint, hcd.c:1983-1999, musb has no endpoint_reset). UCX
 * sends it to a running endpoint, after the device took
 * CLEAR_FEATURE(ENDPOINT_HALT) and went back to DATA0 (USB 2.0 9.4.5). */
static VOID UsbTestEndpointResets(VOID) {
  URB Urb;ENDPOINT_RESET Reset={0};
  TEST_MODEL_EP *Tx=&UsbTestModelEp[MUSB_HOST_PIO_ENDPOINT];TEST_REQUEST_SLOT *Slot;
  WDFREQUEST Request;ULONG Epoch;
#define SEND_OUT(Length) do { \
    Request=UsbTestSubmitIn(0,&UsbTestStickOut,&Urb,UsbTestStickBuffer,(Length)); \
    Urb.UrbBulkOrInterruptTransfer.TransferFlags=0; \
    UsbTestTick(1000);UsbTestRunDpc(); \
    CHECK(UsbTestFindRequest(Request)->CompletionCount==1&&UsbTestFindRequest(Request)->CompletionStatus==STATUS_SUCCESS); \
  } while(0)
#define RESET_PIPE(E,Ucx,S) do { \
    Slot=UsbTestFindRequest(UsbTestNewRequest(1,&Reset)); \
    UsbEndpointReset(TEST_UCX,(Ucx),Slot->Handle); \
    CHECK(Slot->CompletionCount==1&&Slot->CompletionStatus==(S)&&!(E).Stopped); \
  } while(0)
  UsbTestModelController();
  Reset.Size=sizeof(Reset);Reset.Endpoint=TEST_STICK_OUT;
  SEND_OUT(1536); // DATA0, DATA1, DATA0
  CHECK(Tx->TxPackets==3&&Tx->TxData1==2U&&UsbTestStickOut.Toggle==1);
  Epoch=UsbTestStickOut.PipeEpoch;
  RESET_PIPE(UsbTestStickOut,TEST_STICK_OUT,STATUS_SUCCESS);
  CHECK(UsbTestStickOut.Toggle==0&&UsbTestStickOut.PipeEpoch==Epoch+1U);
  SEND_OUT(512);
  CHECK(Tx->TxPackets==4&&!(Tx->TxData1&(1U<<3))&&UsbTestStickOut.Toggle==1);
  // xHCI 4.6.8 Transfer State Preserve: the toggle stays.
  Reset.Flags=FlagEndpointResetPreserveTransferState;
  RESET_PIPE(UsbTestStickOut,TEST_STICK_OUT,STATUS_SUCCESS);
  CHECK(UsbTestStickOut.Toggle==1&&UsbTestStickOut.PipeEpoch==Epoch+1U);
  SEND_OUT(512);
  CHECK(Tx->TxPackets==5&&(Tx->TxData1&(1U<<4))&&UsbTestStickOut.Toggle==0);
  SEND_OUT(512);
  // A request that is not for this endpoint changes nothing.
  Reset.Flags=0;Reset.Size=sizeof(Reset)-1U;
  RESET_PIPE(UsbTestStickOut,TEST_STICK_OUT,STATUS_INVALID_PARAMETER);
  Reset.Size=sizeof(Reset);Reset.Endpoint=TEST_STICK_IN;
  RESET_PIPE(UsbTestStickOut,TEST_STICK_OUT,STATUS_INVALID_PARAMETER);
  CHECK(UsbTestStickOut.Toggle==1&&UsbTestStickOut.PipeEpoch==Epoch+1U&&!UsbTestStickIn.PipeEpoch);
  // A reset while the worker sends a slice wins over the toggle of the slice.
  Reset.Endpoint=TEST_STICK_OUT;
  Slot=UsbTestFindRequest(UsbTestNewRequest(1,&Reset));UsbTestResetInCore=Slot->Handle;
  SEND_OUT(1024); // DATA1, DATA0: the core returns DATA1 for the next packet
  CHECK(Slot->CompletionStatus==STATUS_SUCCESS&&!UsbTestResetInCore&&Tx->TxPackets==8);
  CHECK(UsbTestStickOut.Toggle==0&&UsbTestStickOut.PipeEpoch==Epoch+2U);
  SEND_OUT(512);
  CHECK(Tx->TxPackets==9&&!(Tx->TxData1&(1U<<8))&&UsbTestStickOut.Toggle==1);

  /* An IN pipe: the reset releases it and it is programmed again with DATA0,
   * with and without a URB waiting; the URB stays. */
  Reset.Endpoint=TEST_STICK_IN;
  for(ULONG Waiting=0;Waiting<2;Waiting++) {
    // One packet from DATA0, or two from DATA1: DATA1 is next.
    Request=UsbTestSubmitIn(0,&UsbTestStickIn,&Urb,UsbTestStickBuffer,Waiting?1536:512);
    UsbTestModelSource[1].Pending=Waiting?2:1;UsbTestModelSource[1].Last=0;UsbTestModelSource[1].ReadyAt=UsbTestClock;
    UsbTestTick(1000);UsbTestRunDpc();
    CHECK(UsbTestStickIn.Pipe==2&&UsbTestModelEp[2].Toggle==1&&UsbTestStickIn.Toggle==1);
    CHECK(UsbTestFindRequest(Request)->CompletionCount==(Waiting?0U:1U));
    Epoch=UsbTestStickIn.PipeEpoch;
    RESET_PIPE(UsbTestStickIn,TEST_STICK_IN,STATUS_SUCCESS);
    CHECK(UsbTestStickIn.Toggle==0&&UsbTestStickIn.PipeEpoch==Epoch+1U);
    UsbTestTick(1000);
    if(!Waiting) {
      CHECK(UsbTestStickIn.Pipe==0&&UsbTestStickIn.Toggle==0&&!(UsbTestRxCsr(2)&RXCSR_H_REQPKT));
      Request=UsbTestSubmitIn(0,&UsbTestStickIn,&Urb,UsbTestStickBuffer,512);
      UsbTestTick(1000);
    }
    CHECK(UsbTestStickIn.Pipe==2&&UsbTestModelEp[2].Toggle==0&&(UsbTestRxCsr(2)&RXCSR_H_REQPKT));
    CHECK(UsbTestFindRequest(Request)->CompletionCount==0);
    UsbTestModelSource[1].Pending=1;UsbTestModelSource[1].Last=13;UsbTestModelSource[1].ReadyAt=UsbTestClock;
    UsbTestTick(1000);UsbTestRunDpc();
    CHECK(UsbTestFindRequest(Request)->CompletionCount==1&&UsbTestFindRequest(Request)->CompletionStatus==STATUS_SUCCESS);
    CHECK(Urb.UrbBulkOrInterruptTransfer.TransferBufferLength==(Waiting?1037U:13U)&&UsbTestStickIn.Toggle==1);
  }
#undef SEND_OUT
#undef RESET_PIPE
  UsbTestModel=FALSE;
}

/* The worker waits for the packet of the ISO DPC. The DPC never waits. */
static VOID UsbTestCoreLockOwners(VOID) {
  USB_CONTROLLER *D=&UsbTestController;
  UsbTestInitController();
  CHECK(UsbLock(D)&&D->CoreLock==1&&!UsbLock(D)&&!UsbTestYieldCalls);
  UsbTestIrql=DISPATCH_LEVEL;CHECK(!UsbLock(D)&&D->CoreLock==1);
  UsbUnlock(D);CHECK(UsbLock(D)&&D->CoreLock==2&&!UsbLock(D)&&!UsbTestYieldCalls);
  UsbTestIrql=PASSIVE_LEVEL;CHECK(UsbLock(D)&&D->CoreLock==1&&UsbTestYieldCalls==3);
  UsbUnlock(D);CHECK(!D->CoreLock);
}

/* USB-C source: the real TypecSource and firmware cores run through the
 * driver's I2C, GPIO and USB0.MOTP glue against the board model. */
static VOID UsbTestBoardReset(VOID) {
  CHECK(!UsbTestGpioList);
  UsbTestGpioMode=GpioOne;UsbTestGpioQueries=0;
  memset(&UsbTestBoard,0,sizeof(UsbTestBoard));
  UsbTestBoard.Active=TRUE;
  UsbTestBoard.Tcpc[0]=0x99;UsbTestBoard.Tcpc[1]=0x2e;UsbTestBoard.Tcpc[2]=0x11;UsbTestBoard.Tcpc[3]=0x03;
  UsbTestBoard.Tcpc[0x1a]=0x0a;  // Rd on both CC pins, as the firmware leaves it
  UsbTestBoard.Tcpc[0x2e]=0x06;UsbTestBoard.Tcpc[0x2f]=0x07;
  UsbTestBoard.Sc[0x00]=0x25;UsbTestBoard.Sc[0x03]=0x1a;UsbTestBoard.Sc[0x0a]=0x73;UsbTestBoard.Sc[0x14]=0x10;
  UsbTestBoard.NowMs=1000;UsbTestBoard.DischargeMs=40;
}
static VOID UsbTestTcAddConnections(ULONG I2c,ULONG Gpio) {
  ULONG I;
  for(I=0;I<I2c+Gpio;I++) {
    CM_PARTIAL_RESOURCE_DESCRIPTOR C={0};
    BOOLEAN Serial=(BOOLEAN)(I<I2c);
    ULONGLONG Id=TEST_BOARD_CONNECTION(Serial?I:USB_TC_PIN48+I-I2c);
    C.Type=CmResourceTypeConnection;
    C.u.Connection.Class=Serial?CM_RESOURCE_CONNECTION_CLASS_SERIAL:CM_RESOURCE_CONNECTION_CLASS_GPIO;
    C.u.Connection.Type=Serial?CM_RESOURCE_CONNECTION_TYPE_SERIAL_I2C:CM_RESOURCE_CONNECTION_TYPE_GPIO_IO;
    C.u.Connection.IdLowPart=(ULONG)Id;C.u.Connection.IdHighPart=(ULONG)(Id>>32);
    UsbTestRaw[UsbTestRawCount++]=C;UsbTestTranslated[UsbTestTranslatedCount++]=C;
  }
}
static USB_CONTROLLER *UsbTestTcSetup(VOID) {
  USB_CONTROLLER *D=&UsbTestController;
  UsbTestInitController();UsbTestFillResources();UsbTestBoardReset();
  UsbTestTcAddConnections(2,2);
  CHECK(UsbPrepare(TEST_DEVICE,TEST_RAW_RESOURCES,TEST_TRANSLATED_RESOURCES)==STATUS_SUCCESS);
  CHECK(D->TcEnabled && !D->TcpcConnection && D->Tc.State==UsbTcStopped);
  CHECK(D->TcConnections[USB_TC_TCPC]==TEST_BOARD_CONNECTION(USB_TC_TCPC) &&
        D->TcConnections[USB_TC_PIN86]==TEST_BOARD_CONNECTION(USB_TC_PIN86));
  return D;
}
/* One timer expiry: the DPC queues the worker, which steps and re-arms. */
static VOID UsbTestTcTick(USB_CONTROLLER *D) {
  ULONG Enqueues=UsbTestTcEnqueues,Starts=UsbTestTcTimerStarts;
  UsbTestIrql=DISPATCH_LEVEL;UsbTcTimer(TEST_TC_TIMER);UsbTestIrql=PASSIVE_LEVEL;
  CHECK(UsbTestTcEnqueues==Enqueues+1);
  UsbTcWork(TEST_TC_WORKER);
  CHECK(UsbTestTcTimerStarts==Starts+(D->TcRunning?1:0) && UsbTestTcDue<0);
  UsbTestBoard.NowMs+=(ULONG)(-UsbTestTcDue/10000);
  // The driver's clock moves with the board (the PD engine reads it).
  UsbTestClock+=(ULONGLONG)(-UsbTestTcDue/10);
}
static VOID UsbTestTcRun(USB_CONTROLLER *D,ULONG Ms) {
  ULONG End=UsbTestBoard.NowMs+Ms,Ticks=0;
  while((LONG)(End-UsbTestBoard.NowMs)>0 && Ticks++<20000) UsbTestTcTick(D);
  CHECK(Ticks<20000);
}
/* A PD sink asks BAT0 again once the port is quiet (UsbTcPdTalking). */
static VOID UsbTestTcQuiet(USB_CONTROLLER *D) {
  ULONG End=UsbTestBoard.NowMs+(ULONG)(USB_TC_PD_DEFER_MAX_US/1000U);
  while(UsbTcPdTalking(D,UsbNow(NULL)) && (LONG)(End-UsbTestBoard.NowMs)>0) UsbTestTcTick(D);
  CHECK(!UsbTcPdTalking(D,UsbNow(NULL)));
  UsbTestTcTick(D);
}
static VOID UsbTestBoardPdReceive(UCHAR Id,UCHAR Type,UCHAR Count,const ULONG *Objects) {
  USHORT Header=(USHORT)((Count<<12)|(Id<<9)|0x1a0U|Type);
  CHECK(!(UsbTestBoard.Tcpc[0x10]&0x04) && Count<=7);
  UsbTestBoard.Tcpc[0x10]|=0x04;
  UsbTestBoard.Tcpc[0x30]=(UCHAR)(3+4*Count);
  UsbTestBoard.Tcpc[0x31]=0;
  UsbTestBoard.Tcpc[0x32]=(UCHAR)Header;
  UsbTestBoard.Tcpc[0x33]=(UCHAR)(Header>>8);
  for(UCHAR I=0;I<Count;I++) {
    for(UCHAR J=0;J<4;J++) UsbTestBoard.Tcpc[0x34+4*I+J]=(UCHAR)(Objects[I]>>(8*J));
  }
}
/* This dock remains UFP through both power roles. */
static VOID UsbTestDockReceive(UCHAR Id,UCHAR Type,UCHAR Count,const ULONG *Objects,BOOLEAN Source) {
  UsbTestBoardPdReceive(Id,Type,Count,Objects);
  UsbTestBoard.Tcpc[0x32]&=(UCHAR)~0x20U;
  if(!Source) UsbTestBoard.Tcpc[0x33]&=(UCHAR)~1U;
}
static VOID UsbTestWaitPd(USB_CONTROLLER *D,USB_PD_STATE State,ULONG Ms) {
  ULONG End=UsbTestBoard.NowMs+Ms;
  while(D->Tc.Pd.State!=State && (LONG)(End-UsbTestBoard.NowMs)>0) UsbTestTcTick(D);
  CHECK(D->Tc.Pd.State==State);
}
/* Run until the machine reaches State, for at most Ms of board time. */
// A device on the Type-C port that Windows has configured.
static USB_DEVICE UsbTestSinkDevice;
static USB_ENDPOINT UsbTestSinkEndpoint;
static VOID UsbTestSinkConfigured(USB_CONTROLLER *D) {
  RtlZeroMemory(&UsbTestSinkDevice,sizeof(UsbTestSinkDevice));
  RtlZeroMemory(&UsbTestSinkEndpoint,sizeof(UsbTestSinkEndpoint));
  UsbTestSinkDevice.Path.PortPathDepth=2;
  UsbTestSinkDevice.Path.PortPath[0]=UsbTestSinkDevice.Path.PortPath[1]=1;
  UsbTestSinkDevice.Enabled=TRUE;UsbTestSinkDevice.Address=6;
  UsbTestSinkEndpoint.Device=&UsbTestSinkDevice;UsbTestSinkEndpoint.Address=0x81;
  InsertTailList(&D->Endpoints,&UsbTestSinkEndpoint.Link);
}
static BOOLEAN UsbTestTcRunUntil(USB_CONTROLLER *D,USB_TC_STATE State,ULONG Ms) {
  ULONG End=UsbTestBoard.NowMs+Ms,Ticks=0;
  do {
    UsbTestTcTick(D);
    if(D->Tc.State==State) return TRUE;
  } while((LONG)(End-UsbTestBoard.NowMs)>0 && Ticks++<20000);
  return FALSE;
}
static BOOLEAN UsbTestBoardSinkPresentation(VOID) {
  return UsbTestBoard.Tcpc[0x1a]==0x0a && (UsbTestBoard.Tcpc[0x2e]&0x09)==0;
}
static BOOLEAN UsbTestBoardCharging(VOID) {
  return !UsbTestBoard.Pin48 && !UsbTestBoard.Pin86 && UsbTestBoard.Sc[3]==0x1a &&
         UsbTestBoard.Sc[0]==0x25 && UsbTestBoard.Sc[0x0a]==0x73;
}
static BOOLEAN UsbTestBoardSourcing(VOID) {
  return UsbTestBoardVbus() && UsbTestBoard.Pin48==1 && UsbTestBoard.Pin86==1 &&
         (UsbTestBoard.Sc[3]&0x30)==0x20 && (UsbTestBoard.Sc[0x0a]&0xf7)==0xc3 &&
         UsbTestBoard.Tcpc[0x1a]==0x05 && (UsbTestBoard.Tcpc[0x2e]&0x09)==0x09 &&
         // The PD engine receives SOP and Hard Reset, and Hard Reset alone once
         // no PD sink answered (no contract: Rp stays default).
         (!UsbTestBoard.Tcpc[0x2f] || UsbTestBoard.Tcpc[0x2f]==0x21 || UsbTestBoard.Tcpc[0x2f]==0x20);
}
static VOID UsbTestTypecSourceResources(VOID) {
  static const struct { ULONG I2c,Gpio; BOOLEAN Valid,Source; } Cases[]={
    {0,0,TRUE,FALSE},{1,0,TRUE,TRUE},{2,2,TRUE,TRUE},
    {2,0,FALSE,FALSE},{1,1,FALSE,FALSE},{2,1,FALSE,FALSE},{0,2,FALSE,FALSE},{3,0,FALSE,FALSE},{2,3,FALSE,FALSE}
  };
  for(ULONG I=0;I<ARRAYSIZE(Cases);I++) {
    USB_CONTROLLER *D=&UsbTestController;
    NTSTATUS Status;
    UsbTestInitController();UsbTestFillResources();UsbTestBoardReset();
    UsbTestTcAddConnections(Cases[I].I2c,Cases[I].Gpio);
    Status=UsbPrepare(TEST_DEVICE,TEST_RAW_RESOURCES,TEST_TRANSLATED_RESOURCES);
    CHECK(Status==(Cases[I].Valid?STATUS_SUCCESS:STATUS_DEVICE_CONFIGURATION_ERROR));
    CHECK(D->TcEnabled==Cases[I].Source && !UsbTestMapCalls==!Cases[I].Valid);
    // A lone TCPC keeps the D0 sample on SPB; the source set leaves it on MTCV.
    CHECK(D->TcpcConnection==((Cases[I].Valid && Cases[I].I2c==1)?TEST_BOARD_CONNECTION(0):0));
    CHECK(D->Tc.PdCapable==(Cases[I].Valid && Cases[I].I2c==1));
    if(Status==STATUS_SUCCESS) {
      UsbUnmap(D);
      CHECK(!D->TcEnabled && !D->TcConnections[USB_TC_TCPC] && !D->TcpcConnection);
    }
    // Opening happens on first use, never in PrepareHardware.
    CHECK(!UsbTestBoard.Opens[0] && !UsbTestBoard.Opens[2]);
  }
  // A plain D0 without the source set never touches the timer.
  UsbTestInitController();
  UsbTcPowerUp(&UsbTestController);UsbTcPowerDown(&UsbTestController);
  CHECK(!UsbTestTcTimerStarts && !UsbTestTcTimerStops && !UsbTestTcFlushes);
}
static VOID UsbTestChargerOwner(VOID) {
  USB_CONTROLLER *D=&UsbTestController;
  ULONG Reports;
  UsbTestInitController();UsbTestFillResources();UsbTestBoardReset();
  memset(&UsbTestCharger,0,sizeof(UsbTestCharger));
  UsbTestTcAddConnections(1,0);
  CHECK(UsbPrepare(TEST_DEVICE,TEST_RAW_RESOURCES,TEST_TRANSLATED_RESOURCES)==STATUS_SUCCESS);
  CHECK(D->TcEnabled && D->Tc.Supply && !D->TcConnections[USB_TC_CHARGER]);
  UsbTcPowerUp(D);
  UsbTestTcTick(D); // no provider yet, no probe or power changes
  CHECK(!UsbTestCharger.Created && !UsbTestBoard.Transfers);
  UsbTestCharger.Present=UsbTestCharger.BadVersion=TRUE;
  UsbTestTcTick(D);
  CHECK(!UsbTestCharger.Created && !UsbTestCharger.References && !UsbTestCharger.Binds);
  UsbTestCharger.BadVersion=FALSE;UsbTestCharger.FailQuery=TRUE;
  UsbTestTcTick(D);
  CHECK(UsbTestCharger.Bound && !UsbTestBoard.Transfers && !UsbTestCharger.Reports);
  UsbTestCharger.FailQuery=FALSE;UsbTestBoard.Partner=BoardCharger1;
  UsbTestGpioMode=GpioAbsent;UsbTestTcTick(D);
  CHECK(UsbTestCharger.Input.Kind==MtkChargerInputTypec && UsbTestCharger.Input.Rp==MtkChargerRpDefault);
  CHECK(UsbTestCharger.Input.CurrentMa==500 && !UsbTestCharger.Ons && !UsbTestBoard.ChargerWrites);
  Reports=UsbTestCharger.Reports;UsbTestTcTick(D);
  CHECK(Reports==UsbTestCharger.Reports);
  UsbTestBoard.Partner=BoardSink2;UsbTestTcTick(D);
  // VBUS has fallen but the discharge window has not reached vSafe0V.
  CHECK(UsbTestCharger.Input.Kind==MtkChargerInputVbusOnly && !UsbTestCharger.Ons);
  UsbTestTcTick(D);
  CHECK(UsbTestCharger.Input.Kind==MtkChargerInputNone && !UsbTestCharger.Ons);
  UsbTestGpioMode=GpioOne;
  CHECK(UsbTestTcRunUntil(D,UsbTcSourcing,4000));
  CHECK(UsbTestCharger.Ons==1 && UsbTestBoardVbus() && (UsbTestCharger.Input.Flags&MTK_CHARGER_INPUT_SOURCING));
  CHECK(D->Tc.PdOn && (UsbTestBoard.Tcpc[0x19]&1) && !(UsbTestBoard.Tcpc[0x1c]&1));
  UsbTestBoard.Partner=BoardNone;
  CHECK(UsbTestTcRunUntil(D,UsbTcIdle,2500));
  CHECK(UsbTestCharger.Offs && !UsbTestBoardVbus() && UsbTestBoardSinkPresentation());
  CHECK(!D->Tc.PdOn && !(UsbTestBoard.Tcpc[0x19]&1));
  CHECK(!UsbTestBoard.Opens[1] && !UsbTestBoard.Opens[2] && !UsbTestBoard.Opens[3]);
  CHECK(!UsbTestBoard.ChargerWrites && !UsbTestBoard.PinWrites && !UsbTestBoard.MotpCalls);
  CHECK(UsbTestCharger.Callbacks.EvtIoTargetQueryRemove(TEST_CHARGER_TARGET)==STATUS_SUCCESS);
  CHECK(!UsbTestCharger.Bound && !UsbTestCharger.References);
  UsbTestCharger.Callbacks.EvtIoTargetRemoveCanceled(TEST_CHARGER_TARGET);
  UsbTestTcTick(D);
  CHECK(UsbTestCharger.Bound && UsbTestCharger.Binds==2);
  UsbTestBoard.Partner=BoardSink1;
  CHECK(UsbTestTcRunUntil(D,UsbTcSourcing,4000) && UsbTestBoardVbus());
  UsbTestCharger.Present=FALSE;
  UsbTestCharger.Callbacks.EvtIoTargetRemoveComplete(TEST_CHARGER_TARGET);
  CHECK(!UsbTestCharger.Created && !UsbTestCharger.References && !UsbTestCharger.Bound);
  CHECK(UsbTestTcRunUntil(D,UsbTcIdle,3000));
  CHECK(!UsbTestBoardVbus() && UsbTestBoardSinkPresentation());
  UsbTestCharger.Present=TRUE;
  UsbTestTcTick(D);UsbTcPowerDown(D);UsbUnmap(D);
  CHECK(!UsbTestCharger.Created && !UsbTestCharger.References && !UsbTestCharger.Bound);
  CHECK(UsbTestCharger.Binds==UsbTestCharger.Unbinds);
  UsbTestBoard.Active=FALSE;
}
static VOID UsbTestFunctionPort(USB_CONTROLLER *D,MTK_BATTERY_CHARGER *B) {
  MTK_TYPEC_DEVICE_PORT_STATE Offer={sizeof(Offer)}, Stale;
  USB_PD *Pd=&D->Tc.Pd;
  USB_PD_STATE SavedState=Pd->State;
  ULONG Source=Pd->SourcePdos[0], Before=UsbTestBoard.ChargerWrites;
  UCHAR SavedStatus=UsbTestBoard.Sc[0x0b], ContractValid=Pd->Contract.Valid;
  CHECK(SavedState==UsbPdSnkReady && ContractValid && Pd->SourceCount);
  Offer.Size=0;
  CHECK(UsbDevicePortQuery(D,&Offer)==STATUS_INVALID_PARAMETER);
  Offer.Size=sizeof(Offer);
  CHECK(UsbDevicePortQuery(D,&Offer)==STATUS_DEVICE_NOT_READY);
  Pd->SourcePdos[0]|=USB_PD_SOURCE_USB_COMMUNICATIONS_CAPABLE;
  UsbTestBoard.Sc[0x0b]=0x74; /* DCP classification cannot release the lines. */
  CHECK(UsbDevicePortQuery(D,&Offer)==STATUS_DEVICE_NOT_READY);
  UsbTestBoard.Sc[0x0b]=0x34;
  CHECK(UsbDevicePortQuery(D,&Offer)==STATUS_SUCCESS &&
        Offer.Partner==MtkTypecDevicePartnerPd && Offer.Orientation==1 && Offer.Attachment!=0);
  CHECK(UsbTestBoard.ChargerWrites==Before);
  Stale=Offer;Stale.Attachment++;
  CHECK(UsbDevicePortConfirm(D,&Stale)==STATUS_DEVICE_NOT_READY);
  Pd->DataRole=USB_PD_ROLE_DFP;
  CHECK(UsbDevicePortConfirm(D,&Offer)==STATUS_DEVICE_NOT_READY);
  Pd->DataRole=USB_PD_ROLE_UFP;
  Pd->Reply=UsbPdReplyDrSwap;
  CHECK(UsbDevicePortConfirm(D,&Offer)==STATUS_DEVICE_NOT_READY);
  Pd->Reply=UsbPdReplyNone;
  ++Pd->HardResetsReceived;
  CHECK(UsbDevicePortConfirm(D,&Offer)==STATUS_DEVICE_NOT_READY);
  --Pd->HardResetsReceived;
  UsbTestBoard.FailTcpc=5;
  CHECK(UsbDevicePortConfirm(D,&Offer)==STATUS_IO_DEVICE_ERROR);
  CHECK(!UsbTestBoard.FailTcpc && !D->TcTargets[USB_TC_TCPC]);
  UsbTestTcTick(D);
  CHECK(D->TcTargets[USB_TC_TCPC]);
  CHECK(UsbDevicePortConfirm(D,&Offer)==STATUS_DEVICE_NOT_READY);
  CHECK(UsbDevicePortQuery(D,&Offer)==STATUS_SUCCESS);
  UsbTestBoard.Pin86=1;
  CHECK(UsbDevicePortConfirm(D,&Offer)==STATUS_DEVICE_NOT_READY);
  UsbTestBoard.Pin86=0;
  UsbTestBoard.Sc[2]|=0x02; /* No data release while a forced detection runs. */
  CHECK(UsbDevicePortConfirm(D,&Offer)==STATUS_DEVICE_NOT_READY);
  UsbTestBoard.Sc[2]&=~0x02;
  CHECK(UsbTestBoard.ChargerWrites==Before);

  UsbTestBoard.Sc[1]=0xfd;
  UsbTestBoard.Sc[2]|=0x89;
  UsbTestBoard.Sc[3]|=0x80;
  CHECK(UsbDevicePortConfirm(D,&Offer)==STATUS_SUCCESS);
  CHECK(UsbTestBoard.Sc[1]==1 && !(UsbTestBoard.Sc[2]&0x8b) && !(UsbTestBoard.Sc[3]&0xa0) &&
        B->Input.Kind==MtkChargerInputPdFixed && B->Input.VoltageMv==9000);
  CHECK((B->Input.Flags&MTK_CHARGER_INPUT_CONFIRM_DATA_LINES) &&
        !(D->Charger.Last.Flags&MTK_CHARGER_INPUT_CONFIRM_DATA_LINES));
  CHECK(UsbTestBoard.ChargerWrites==Before+3);

  Pd->State=UsbPdSnkDisabled;Pd->Contract.Valid=0;
  CHECK(UsbDevicePortQuery(D,&Offer)==STATUS_SUCCESS && Offer.Partner==MtkTypecDevicePartnerSdp);
  UsbTestBoard.Sc[0x0b]=0x54;
  CHECK(UsbDevicePortConfirm(D,&Offer)==STATUS_DEVICE_NOT_READY);
  CHECK(UsbDevicePortQuery(D,&Offer)==STATUS_SUCCESS && Offer.Partner==MtkTypecDevicePartnerCdp);
  UsbTestBoard.Sc[0x0b]=0x04;
  CHECK(UsbDevicePortQuery(D,&Offer)==STATUS_DEVICE_NOT_READY);
  Pd->State=SavedState;Pd->Contract.Valid=ContractValid;
  UsbTestBoard.Sc[0x0b]=0x34;
  CHECK(UsbDevicePortQuery(D,&Offer)==STATUS_SUCCESS);
  UsbTestBoard.Sc[1]=0xfd;
  UsbTestBoard.DetachOnDpdmWrite=TRUE;
  CHECK(UsbDevicePortConfirm(D,&Offer)==STATUS_DEVICE_NOT_READY);
  CHECK(!UsbTestBoard.DetachOnDpdmWrite && UsbTestBoard.Partner==BoardNone);
  /* Restore the fixture for the existing power tests. */
  UsbTestBoard.Partner=BoardCharger1;
  Pd->SourcePdos[0]=Source;
  UsbTestBoard.Sc[0x0b]=SavedStatus;
}
static VOID NTAPI UsbTestRoleChanged(PVOID Context,const MTK_TYPEC_ROLE_PORT_STATE *State) {
  CHECK(Context==&UsbTestRolePublished&&UsbTestIrql==DISPATCH_LEVEL);
  CHECK(State->Size==sizeof(*State)&&State->Generation>UsbTestRolePublished.Generation);
  UsbTestRolePublished=*State;
  UsbTestRoleUpdates++;
}

static VOID UsbTestRoleData(USB_CONTROLLER *D) {
  MTK_TYPEC_ROLE_PORT_STATE Old={sizeof(Old)},Next={sizeof(Next)};
  ULONG Pdo=D->Tc.Pd.SourcePdos[0];
  UCHAR Charger=UsbTestBoard.Sc[0x0b];

  CHECK(UsbTestRolePort.GetState(D,&Old)==STATUS_SUCCESS&&Old.Role!=MtkTypecRoleFunction);
  D->Tc.Pd.SourcePdos[0]=Pdo|USB_PD_SOURCE_USB_COMMUNICATIONS_CAPABLE;
  UsbTestBoard.Sc[0x0b]=0x34;
  UsbTestTcTick(D);
  CHECK(UsbTestRolePort.GetState(D,&Old)==STATUS_SUCCESS&&Old.Role==MtkTypecRoleFunction);
  CHECK(Old.Attachment&&Old.Device.Attachment==Old.Attachment&&Old.Device.Partner==MtkTypecDevicePartnerPd);
  CHECK(!memcmp(&Old,&UsbTestRolePublished,sizeof(Old)));
  CHECK(UsbTestRolePort.ConfirmFunction(D,&Old)==STATUS_SUCCESS);
  ULONG Updates=UsbTestRoleUpdates;
  UsbTestTcTick(D);
  CHECK(UsbTestRoleUpdates==Updates);
  UsbTestBoard.Sc[0x0b]=0x74;
  UsbTestTcTick(D);
  CHECK(UsbTestRolePort.GetState(D,&Next)==STATUS_SUCCESS&&Next.Role==MtkTypecRoleUnavailable);
  CHECK(Next.Generation>Old.Generation&&UsbTestRolePort.ConfirmFunction(D,&Old)==STATUS_DEVICE_NOT_READY);
  UsbTestBoard.Sc[0x0b]=0x34;
  UsbTestTcTick(D);
  CHECK(UsbTestRolePort.GetState(D,&Next)==STATUS_SUCCESS&&Next.Role==MtkTypecRoleFunction);
  CHECK(Next.Generation>Old.Generation&&Next.Attachment==Old.Attachment);
  UsbTestBoard.Sc[1]=0xfd;
  UsbTestBoard.DetachOnDpdmWrite=TRUE;
  CHECK(UsbTestRolePort.ConfirmFunction(D,&Next)==STATUS_DEVICE_NOT_READY);
  CHECK(!UsbTestBoard.DetachOnDpdmWrite&&UsbTestBoard.Partner==BoardNone);
  CHECK(UsbTestRolePort.GetState(D,&Next)==STATUS_SUCCESS&&Next.Role==MtkTypecRoleUnavailable);
  CHECK(UsbTestRolePublished.Role==MtkTypecRoleUnavailable);
  UsbTestBoard.Partner=BoardCharger1;
  UsbTestBoard.Sc[0x0b]=Charger;
  D->Tc.Pd.SourcePdos[0]=Pdo;
}

static VOID UsbTestConnectorDataSwap(USB_CONTROLLER *D,MTK_BATTERY_CHARGER *B) {
  ULONG Source=D->Tc.Pd.SourcePdos[0],Directions=UsbTestUcm.Directions;
  ULONG Boosts=UsbTestBoard.BoostPinWrites,Contracts=D->Tc.Pd.Contracts;
  UCHAR Charger=UsbTestBoard.Sc[0x0b];
  MTK_TYPEC_ROLE_PORT_STATE Port={sizeof(Port)};
  CHECK(UsbConnectorSetDataRole(TEST_UCM_CONNECTOR,UcmDataRoleDfp)==STATUS_NOT_SUPPORTED);
  D->Tc.Pd.SourcePdos[0]|=USB_PD_SOURCE_USB_COMMUNICATIONS_CAPABLE;
  UsbTestBoard.Sc[0x0b]=0x34;
  UsbTestTcTick(D);
  CHECK(UsbTestRolePublished.Role==MtkTypecRoleFunction);
  CHECK(UsbConnectorSetDataRole(TEST_UCM_CONNECTOR,UcmDataRoleDfp)==STATUS_SUCCESS);
  CHECK(UsbConnectorSetDataRole(TEST_UCM_CONNECTOR,UcmDataRoleDfp)==STATUS_DEVICE_BUSY);
  ULONG Tx=UsbTestBoard.PdTransmits;
  UsbTestTcTick(D);
  CHECK(UsbTestBoard.PdTransmits==Tx && UsbTestUcm.Directions==Directions);
  UsbTestBoard.ChargerRp=3;
  UsbTestTcTick(D);
  CHECK(UsbTestBoard.PdTransmits==Tx+1 && (UsbTestBoard.PdTx[1]&0x1f)==9 &&
        UsbTestUcm.Directions==Directions && D->Tc.Pd.DataRole==USB_PD_ROLE_UFP);

  // The peer accepts, but the host lease must wait until BAT0 releases DP/DM.
  UsbTestBoard.Sc[2]|=0x02;
  UsbTestBoardPdReceive(3,3,0,NULL);
  UsbTestTcTick(D);
  CHECK(UsbTestUcm.Directions==Directions+1 && UsbTestUcm.DataRole==UcmDataRoleDfp &&
        !UsbTestUcm.SwapFailures && !D->ConnectorSwap.Attachment);
  CHECK(UsbTestRolePublished.Role==MtkTypecRoleUnavailable && D->Tc.Pd.PowerRole==USB_PD_ROLE_SINK);
  UsbTestBoard.Sc[2]&=~0x02;
  // As the new DFP the port discovers the partner first. BAT0 is asked again
  // once the port has been quiet, within USB_TC_PD_DEFER_MAX_US.
  UsbTestTcTick(D);
  CHECK(UsbTestRolePublished.Role==MtkTypecRoleUnavailable);
  UsbTestTcQuiet(D);
  CHECK(UsbTestRolePort.GetState(D,&Port)==STATUS_SUCCESS && Port.Role==MtkTypecRoleHost &&
        Port.HostPowerSample==MTK_USB_HOST_EXTERNAL_CC1 && Port.Attachment==D->Tc.Token);
  CHECK(B->Input.Kind==MtkChargerInputPdFixed && B->Input.VoltageMv==9000 &&
        B->Input.CurrentMa==2000 && D->Tc.Pd.Contracts==Contracts &&
        !B->ClientAskedBoost && UsbTestBoard.BoostPinWrites==Boosts &&
        !UsbTestBoard.Pin86 && UsbTestUcm.Powers==0);

  CHECK(UsbConnectorSetDataRole(TEST_UCM_CONNECTOR,UcmDataRoleUfp)==STATUS_SUCCESS);
  UsbTestTcTick(D);
  CHECK((UsbTestBoard.PdTx[1]&0x1f)==9);
  UsbTestBoardPdReceive(4,4,0,NULL);
  UsbTestBoard.Tcpc[0x32]&=(UCHAR)~0x20U; // the dock is UFP
  UsbTestTcTick(D);
  CHECK(UsbTestUcm.Directions==Directions+2 && UsbTestUcm.SwapFailures==1 &&
        UsbTestUcm.DataRole==UcmDataRoleDfp);
  // The role publication asks BAT0, so it waits for a quiet port.
  UsbTestTcQuiet(D);
  CHECK(UsbTestRolePublished.Role==MtkTypecRoleHost);
  CHECK(UsbConnectorSetDataRole(TEST_UCM_CONNECTOR,UcmDataRoleUfp)==STATUS_SUCCESS);
  UsbTestTcTick(D);
  CHECK((UsbTestBoard.PdTx[1]&0x1f)==9);
  UsbTestBoardPdReceive(5,3,0,NULL);
  UsbTestBoard.Tcpc[0x32]&=(UCHAR)~0x20U;
  UsbTestTcTick(D);
  CHECK(UsbTestUcm.Directions==Directions+3 && UsbTestUcm.SwapFailures==1 &&
        UsbTestUcm.DataRole==UcmDataRoleUfp);
  UsbTestTcQuiet(D);
  CHECK(UsbTestRolePublished.Role==MtkTypecRoleFunction);
  CHECK(B->Input.Kind==MtkChargerInputPdFixed && B->Input.VoltageMv==9000 &&
        B->Input.CurrentMa==2000 && UsbTestBoard.BoostPinWrites==Boosts);

  UsbTestBoard.ChargerRp=0;
  UsbTestBoard.Sc[0x0b]=Charger;
  D->Tc.Pd.SourcePdos[0]=Source;
  UsbTestTcTick(D);
}

static VOID UsbTestBatteryAndUsb(BOOLEAN UsbFirst,BOOLEAN Connector) {
  USB_CONTROLLER *D=&UsbTestController;
  MTK_BATTERY_CHARGER *B=&UsbTestBat;
  ULONGLONG RoleToken=0;
  UsbTestInitController();UsbTestFillResources();UsbTestBoardReset();
  memset(&UsbTestCharger,0,sizeof(UsbTestCharger));
  memset(B,0,sizeof(*B));
  UsbTestCharger.Present=UsbTestCharger.Real=TRUE;
  if(Connector) {
    memset(D,0,sizeof(*D));
    UsbTestAddActive=2;
    CHECK(UsbConnectorAdd(NULL,(PWDFDEVICE_INIT)(ULONG_PTR)0x400)==STATUS_SUCCESS&&
          UsbTestIdleAssignments==0);
    UsbTestTranslatedCount=UsbTestRawCount=0;
    UsbTestTcAddConnections(1,0);
    CHECK(UsbTestPowerCallbacks.EvtDevicePrepareHardware(TEST_DEVICE,TEST_RAW_RESOURCES,
          TEST_TRANSLATED_RESOURCES)==STATUS_SUCCESS);
    CHECK(!D->Ucx&&!D->Registers&&UsbTestUcm.Initializes==1&&UsbTestUcm.Creates==1);
    MTK_TYPEC_ROLE_PORT_STATE Initial={sizeof(Initial)};
    ULONGLONG Duplicate=0;
    CHECK(UsbTestRolePort.Subscribe(D,UsbTestRoleChanged,&UsbTestRolePublished,&RoleToken,&Initial)==STATUS_SUCCESS);
    CHECK(RoleToken&&Initial.Role==MtkTypecRoleUnavailable&&Initial.Generation==1);
    CHECK(UsbTestRolePort.Subscribe(D,UsbTestRoleChanged,&UsbTestRolePublished,&Duplicate,&Initial)==STATUS_DEVICE_BUSY);
    CHECK(!Duplicate&&UsbTestRolePort.Unsubscribe(D,RoleToken+1)==STATUS_INVALID_PARAMETER);
  } else {
    UsbTestTcAddConnections(1,0);
    CHECK(UsbPrepare(TEST_DEVICE,TEST_RAW_RESOURCES,TEST_TRANSLATED_RESOURCES)==STATUS_SUCCESS);
  }
  // BAT0 gets the remaining three connection IDs, in _CRS order.
  UsbTestRawCount=UsbTestTranslatedCount=0;
  UsbTestTcAddConnections(2,2);
  UsbTestTranslated[0].Type=CmResourceTypeNull;
  B->Device=TEST_DEVICE;MtkChargerCoreInitialize(&B->Core);
  CM_PARTIAL_RESOURCE_DESCRIPTOR Saved=UsbTestTranslated[3];
  UsbTestTranslated[3]=UsbTestTranslated[2];
  CHECK(BatteryChargerPrepare(B,TEST_TRANSLATED_RESOURCES)==STATUS_SUCCESS && !B->Resources);
  UsbTestTranslated[3]=Saved;
  CHECK(BatteryChargerPrepare(B,TEST_TRANSLATED_RESOURCES)==STATUS_SUCCESS && B->Resources && B->OtgReady);
  BatteryChargerStart(B);
  UsbTestBoard.Partner=BoardSink1;
  UsbTestBoard.Mode86=1;
  CHECK(ChgWritePin(B,MTK_SC8989X_OTG_GPIO_OTG_PIN,1)!=0 && !UsbTestBoard.Opens[USB_TC_PIN86]);
  UsbTestBoard.Mode86=0;
  UsbTestGpioMode=GpioAbsent;
  CHECK(ChgWritePin(B,MTK_SC8989X_OTG_GPIO_ENABLE_PIN,0)!=0 && !UsbTestBoard.Opens[USB_TC_PIN48]);
  if(Connector) CHECK(UsbTestPowerCallbacks.EvtDeviceD0Entry(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_SUCCESS);
  else UsbTcPowerUp(D);
  UsbTestTcTick(D);
  CHECK(B->ClientBound && B->InputValid && !UsbTestBoard.PinWrites && !UsbTestBoard.ChargerWrites);
  UsbTestGpioMode=GpioOne;
  CHECK(UsbTestTcRunUntil(D,UsbTcSourcing,4000));
  CHECK(UsbTestBoardSourcing() && B->ClientAskedBoost && B->VbusState==MtkChargerVbusOn);
  if(Connector) {
    CHECK(UsbTestUcm.Attaches==1&&UsbTestUcm.Partner==UcmTypeCPartnerUfp&&
          UsbTestUcm.Current==UcmTypeCCurrentDefaultUsb);
    CHECK(UsbConnectorSetDataRole(TEST_UCM_CONNECTOR,UcmDataRoleUfp)==STATUS_NOT_SUPPORTED);
    CHECK(UsbConnectorSetDataRole(TEST_UCM_CONNECTOR,UcmDataRoleDfp)==STATUS_SUCCESS);
    CHECK(UsbTestRolePublished.Role==MtkTypecRoleHost&&UsbTestRolePublished.Attachment);
    CHECK((UsbTestRolePublished.HostPowerSample&USB_TYPEC_SAMPLE_MARKER_MASK)==USB_TYPEC_POWER_SAMPLE);
  }
  MTK_CHARGER_INPUT Suspend={0};
  Suspend.Size=sizeof(Suspend);
  Suspend.Flags=MTK_CHARGER_INPUT_DATA_ACTIVE|MTK_CHARGER_INPUT_SUSPEND_SINK;
  CHECK(ChgReportInput(B,B->Token,&Suspend)==STATUS_DEVICE_NOT_READY);
  UsbTestTcRun(D, 220);
  CHECK(D->Tc.PdOn && UsbTestBoard.PdTransmits && !UsbTestBoard.PdHardResets);
  CHECK(UsbTestBoard.PdTx[0]==6 && (UsbTestBoard.PdTx[1]&0x1f)==1);
  CHECK(((ULONG)UsbTestBoard.PdTx[3] | ((ULONG)UsbTestBoard.PdTx[4]<<8) |
         ((ULONG)UsbTestBoard.PdTx[5]<<16) | ((ULONG)UsbTestBoard.PdTx[6]<<24))==0x24019032U);
  CHECK((B->Input.Flags&MTK_CHARGER_INPUT_SOURCING) && UsbTestBoard.PinWrites && UsbTestBoard.ChargerWrites);
  CHECK(D->TcTargets[USB_TC_TCPC] && !D->TcTargets[USB_TC_CHARGER] &&
        !D->TcTargets[USB_TC_PIN48] && !D->TcTargets[USB_TC_PIN86]);
  CHECK(B->I2c && B->Pin[0] && B->Pin[1]);
  /* The charger clears OTG_CONFIG (a VBUS over-voltage, the thermal shutdown):
   * BAT0 gives its boost up and the port turns it on again. */
  UsbTestBoard.Sc[3]&=(UCHAR)~0x20U;
  CHECK(!UsbTestBoardVbus());
  UsbTestTcRun(D,2*USB_TC_SOURCE_CHECK_MS);
  CHECK(UsbTestBoardSourcing() && B->ClientAskedBoost && B->VbusState==MtkChargerVbusOn);
  CHECK(D->Tc.State==UsbTcSourcing && D->Tc.Attaches==1 && !D->Tc.Detaches && !D->Tc.Faults &&
        (D->Tc.LastError>>24)==UsbTcAtBoostLost);
  MTK_BATTERY_CHARGER_STATE State;
  USHORT SystemMv;
  UsbTestBoard.Sc[0x11]=0x98; // the VBUS ADC sees our own boost
  (void)BatteryChargerPoll(B,NULL,&State,&SystemMv);
  CHECK(B->Core.State==MtkChargerCoreBoosting && State==MtkBatteryChargerOffline);
  UsbTestBoard.Sc[0x11]=0;
  UsbTestBoard.Partner=BoardNone;
  CHECK(UsbTestTcRunUntil(D,UsbTcIdle,3000));
  CHECK(!UsbTestBoardVbus() && UsbTestBoardSinkPresentation() && !B->ClientAskedBoost);
  UsbTestGpioMode=GpioAbsent;
  ULONG EarlyBoostWrites=UsbTestBoard.BoostPinWrites;
  UsbTestBoard.Partner=BoardCharger1;
  UsbTestTcTick(D);
  CHECK(D->Tc.State==UsbTcSinking && D->Tc.EarlySink && !D->Tc.Pd.Caps);
  CHECK(B->Input.Kind==MtkChargerInputTypec && B->Input.Rp==MtkChargerRpDefault);
  UsbTestBoard.Sc[0x0b]=4;UsbTestBoard.Sc[0x11]=0x98;
  (void)BatteryChargerPoll(B,NULL,&State,&SystemMv);
  CHECK(State==MtkBatteryChargerNotCharging && B->Core.Target.InputMa==500 && !B->Core.Bc12Runs);
  UsbTestBoard.Sc[0x0b]=0x14;
  (void)BatteryChargerPoll(B,NULL,&State,&SystemMv);
  CHECK(State==MtkBatteryChargerCharging);
  // 9 V fixed PD goes through the actual BAT0 policy and input API.
  UsbTestBoard.PdAck=TRUE;
  UsbTestTcRun(D,45);
  CHECK(D->Tc.Pd.State==UsbPdSnkWaitCaps);
  // From the capabilities to PS_RDY the worker answers alone. BAT0 holds
  // its lock through a poll, longer than tSenderResponse: no query, no report.
  B->Fast=0;
  ULONG Defers=D->TcOwnerDefers;
  const ULONG SourceCaps[]={0x0001912cU,0x0802d0c8U};
  UsbTestBoardPdReceive(0,1,2,SourceCaps);
  UsbTestTcRun(D,10);
  CHECK(D->Tc.Pd.State==UsbPdSnkSelectCap && D->Tc.Pd.RequestMv==9000 && D->Tc.Pd.RequestMa==2000);
  CHECK(B->Input.Kind==MtkChargerInputTypec);
  UsbTestBoardPdReceive(1,3,0,NULL);
  UsbTestTcRun(D,5);
  CHECK(D->Tc.Pd.State==UsbPdSnkTransition && B->Input.Kind==MtkChargerInputTypec);
  UsbTestBoard.Sc[0x11]=0xc0; // 9 V in the charger VBUS ADC.
  UsbTestBoardPdReceive(2,6,0,NULL);
  UsbTestTcRun(D,10);
  CHECK(D->Tc.Pd.Contract.Valid && D->Tc.Pd.State==UsbPdSnkReady);
  CHECK(!B->Fast && B->Input.Kind==MtkChargerInputTypec && D->TcOwnerDefers>Defers);
  // The partner may go on (Get_Source_Cap, then the extended one): BAT0
  // hears of the contract once the port has been quiet.
  UsbTestTcQuiet(D);
  CHECK(B->Fast && D->Tc.Pd.Contract.Valid && B->Input.Kind==MtkChargerInputPdFixed);
  CHECK(B->Input.VoltageMv==9000 && B->Input.CurrentMa==2000);
  {
    // A BAT0 charger poll on another thread holds the owner; the mock fails
    // any caller that would wait for it. The port does not wait: its query is
    // refused at once and it steps on its last sample, still answering PD.
    ULONG Busy=D->TcOwnerBusy,Refused=UsbTestChgRefusals,Sent=UsbTestBoard.PdTransmits;
    LONG Kept=B->ReportsKept;
    MTK_CHARGER_INPUT Report;
    UsbTestChgPollHolds=TRUE;
    UsbTestTcTick(D);
    CHECK(D->TcOwnerBusy==Busy+1 && UsbTestChgRefusals==Refused+1 && D->Tc.Pd.State==UsbPdSnkReady);
    // Get_Sink_Cap, with a MessageID the later sequences of this attachment
    // do not use (a repeated ID is dropped as a retransmission).
    UsbTestBoardPdReceive(7,8,0,NULL);
    UsbTestTcTick(D);
    CHECK(UsbTestBoard.PdTransmits==Sent+1 && (UsbTestBoard.PdTx[1]&0x1f)==4);
    // A plain report is kept for the poll and recorded when it ends.
    UsbTcInput(&D->Tc,&Report);
    Report.CurrentMa=1500;
    CHECK(UsbChargerSendReport(&D->Charger,&Report,FALSE)==STATUS_SUCCESS);
    CHECK(B->PendingValid && B->ReportsKept==Kept+1 && B->Input.CurrentMa==2000);
    UsbTestChgPollHolds=FALSE;
    (void)BatteryChargerPoll(B,NULL,&State,&SystemMv);
    CHECK(!B->PendingValid && B->Input.CurrentMa==1500 && !(B->Input.Flags&MTK_CHARGER_INPUT_NO_WAIT));
    // The next full step reports the port as it is.
    UsbTestTcQuiet(D);
    CHECK(B->Input.CurrentMa==2000 && D->Charger.Last.CurrentMa==2000 && !UsbTestChgLocked);
  }
  CHECK(UsbTestGpioMode==GpioAbsent && D->Tc.EarlySink);
  CHECK(UsbTestBoard.BoostPinWrites==EarlyBoostWrites && !UsbTestBoard.Pin86);
  CHECK(B->VbusState==MtkChargerVbusOff && !(UsbTestBoard.Sc[3]&MTK_SC8989X_OTG_REG03_BOOST_MASK));
  ULONG ContractCount=D->Tc.Pd.Contracts;
  UsbTestGpioMode=GpioOne;
  UsbTestTcRun(D,USB_TC_SOURCE_CHECK_MS+100);
  CHECK(!D->Tc.EarlySink && D->Tc.Pd.Contract.Valid && D->Tc.Pd.Contracts==ContractCount &&
        ((D->Tc.Pd.Caps&USB_PD_CAN_DR_TO_DFP)!=0)==!Connector);
  if(Connector)
    CHECK(UsbTestUcm.Attaches==2&&UsbTestUcm.Detaches==1&&UsbTestUcm.Partner==UcmTypeCPartnerDfp&&
          UsbTestUcm.Contracts==1&&UsbTestUcm.SourceCaps==2&&UsbTestUcm.Rdo==D->Tc.Pd.Contract.Rdo);
  CHECK((B->Input.Flags&(MTK_CHARGER_INPUT_DATA_ACTIVE|MTK_CHARGER_INPUT_UNCONSTRAINED))==
        (MTK_CHARGER_INPUT_DATA_ACTIVE|MTK_CHARGER_INPUT_UNCONSTRAINED));
  (void)BatteryChargerPoll(B,NULL,&State,&SystemMv);
  CHECK(B->Core.Target.InputMa==500); // An unknown battery temperature still limits input.
  MTK_BATTERY_STATE Battery={0};
  Battery.Flags=MTK_BATTERY_STATE_TEMPERATURE_VALID;
  Battery.TemperatureDeciC=250;
  Battery.VoltageMv=3900;
  Battery.UiPercent=42;
  (void)BatteryChargerPoll(B,&Battery,&State,&SystemMv);
  CHECK(B->Core.Target.InputMa==2000 && !B->Core.Bc12Runs && !B->ClientAskedBoost);
  B->RequestPoll=UsbTestReportPoll;
  B->RequestContext=B;
  UsbTestReportPolls=0;
  /* A measured battery over-temperature stops charging independently of
   * the live PD input contract. */
  Battery.TemperatureDeciC=600;
  (void)BatteryChargerPoll(B,&Battery,&State,&SystemMv);
  CHECK(!B->Core.Target.ChargeEnable && !(UsbTestBoard.Sc[3]&0x10) && B->Core.Target.InputMa==2000);
  CHECK(UsbTestBoard.Pin48 && !UsbTestBoard.Pin86);
  ULONG StopPins=UsbTestBoard.PinWrites;
  MTK_CHARGER_INPUT Prior=B->Input;
  CHECK(Prior.Kind==MtkChargerInputPdFixed && Prior.VoltageMv==9000 && D->Charger.Reported);
  CHECK(BatteryChargerStop(B)==STATUS_SUCCESS);
  CHECK(!B->InputValid && !B->Core.HaveTarget && B->Input.VoltageMv==0);
  CHECK(ChgReportInput(B,B->Token,&Prior)==STATUS_DEVICE_NOT_READY && !B->InputValid);
  BatteryChargerStart(B);
  /* A report prepared just before stop cannot cross the owner transition. */
  CHECK(ChgReportInput(B,B->Token,&Prior)==STATUS_DEVICE_NOT_READY && !B->InputValid);
  CHECK(UsbTestBoard.Pin48 && UsbTestBoard.PinWrites==StopPins && B->VbusState==MtkChargerVbusOff);
  /* Another sleep before the first poll must not pulse charge enable. */
  CHECK(BatteryChargerStop(B)==STATUS_SUCCESS);
  BatteryChargerStart(B);
  CHECK(UsbTestBoard.Pin48 && UsbTestBoard.PinWrites==StopPins && B->VbusState==MtkChargerVbusOff);
  MTK_CHARGER_VBUS_RESULT Refresh={0};
  Refresh.Size=sizeof(Refresh);
  UsbTestBoard.FailMotp=1;
  CHECK(ChgQueryVbusSource(B,B->Token,&Refresh)!=STATUS_SUCCESS);
  CHECK(ChgReportInput(B,B->Token,&Prior)==STATUS_DEVICE_NOT_READY && !B->InputValid);
  CHECK(ChgSetVbusSource(B,B->Token,TRUE,1000,NULL)==STATUS_DEVICE_NOT_READY);
  CHECK(UsbTestBoard.PinWrites==StopPins && !UsbTestBoard.Pin86);
  UsbTestBoard.Sc[0x0f]=0x50; /* old 3904 mV VSYS */
  (void)BatteryChargerPoll(B,NULL,&State,&SystemMv);
  CHECK(SystemMv==0 && B->Core.VsysWaiting);
  CHECK(UsbTestBoard.Pin48 && !B->Core.Target.ChargeEnable && !(UsbTestBoard.Sc[3]&0x10));
  Battery.TemperatureDeciC=250;
  (void)BatteryChargerPoll(B,&Battery,&State,&SystemMv);
  CHECK(B->Core.Target.ChargeEnable && B->Core.Target.InputMa==500 && B->Core.Target.VindpmMv<=4600);
  CHECK(!(B->Core.Target.Limits&MTK_CHARGER_LIMIT_PD) && UsbTestReportPolls==0);
  CHECK(!SystemMv); /* the immediate thermal recheck cannot bypass the wait */
  /* USB stayed awake. Even an unchanged contract must be sampled and
   * published once after BAT0 resumes, then duplicate suppression resumes. */
  UsbTestTcTick(D);
  CHECK(B->InputValid && B->Input.Sequence==Prior.Sequence+1 && B->Input.VoltageMv==9000);
  CHECK(UsbTestReportPolls==1);
  UsbTestTcTick(D);
  CHECK(B->Input.Sequence==Prior.Sequence+1 && UsbTestReportPolls==1);
  (void)BatteryChargerPoll(B,&Battery,&State,&SystemMv);
  CHECK(B->Core.Target.ChargeEnable && B->Core.Target.ChargeMa==3600 && B->Core.Target.InputMa==2000);
  /* One failed charger or TCPC read says nothing about the source: the
   * contract and the last report stand. */
  UsbTestTcQuiet(D);
  ULONG Errors=D->TcOwnerErrors,Detaches=D->Tc.Detaches,Contracts=D->Tc.Pd.Contracts;
  UsbTestBoard.FailCharger=1;
  UsbTestTcTick(D);
  CHECK(!UsbTestBoard.FailCharger && D->TcOwnerErrors==Errors+1);
  UsbTestBoard.FailTcpc=5;
  UsbTestTcTick(D);
  CHECK(!UsbTestBoard.FailTcpc);
  UsbTestTcTick(D);
  CHECK(D->Tc.State==UsbTcSinking && D->Tc.Pd.State==UsbPdSnkReady);
  CHECK(D->Tc.Detaches==Detaches && D->Tc.Pd.Contracts==Contracts && D->TcOwnerErrors==Errors+1);
  CHECK(B->Input.Sequence==Prior.Sequence+1 && B->Input.VoltageMv==9000);
  B->RequestPoll=NULL;
  B->RequestContext=NULL;
  /* A failed BAT0 register snapshot can hide a cable change. A high VBUS
   * on the next poll is insufficient to recover the old fixed contract. */
  UsbTestBoard.FailCharger=1;
  (void)BatteryChargerPoll(B,&Battery,&State,&SystemMv);
  CHECK(State==MtkBatteryChargerUnknown && !B->InputValid && !B->Core.HaveTarget);
  UsbTestBoard.Sc[0x11]=0x98;
  (void)BatteryChargerPoll(B,&Battery,&State,&SystemMv);
  CHECK(B->Core.Target.InputMa==500 && B->Core.Target.VindpmMv<=4600);
  UsbTestTcTick(D);
  (void)BatteryChargerPoll(B,&Battery,&State,&SystemMv);
  CHECK(B->InputValid && B->Input.VoltageMv==9000 && B->Input.Sequence==Prior.Sequence+2);
  CHECK(B->Core.Target.InputMa==500 && B->Core.Target.VindpmMv<=4600);
  UsbTestBoard.Sc[0x11]=0xc0;
  (void)BatteryChargerPoll(B,&Battery,&State,&SystemMv);
  CHECK(B->Core.Target.InputMa==2000 && B->Core.Target.VindpmMv==7800);
  if(Connector) UsbTestRoleData(D);
  UsbTestFunctionPort(D,B);
  if(Connector) UsbTestConnectorDataSwap(D,B);
  MTK_CHARGER_INPUT Contract=D->Charger.Last;
  MTK_CHARGER_INPUT Confirm=Contract;
  CHECK(D->Charger.Supply.Sink.Features&MTK_CHARGER_SINK_POLICY_CONFIRM_DATA_LINES);
  Confirm.Sequence++;
  Confirm.Flags|=MTK_CHARGER_INPUT_CONFIRM_DATA_LINES;
  ULONG BeforeDataPins=UsbTestBoard.PinWrites;
  ULONG BeforeDataWrites=UsbTestBoard.ChargerWrites;
  UsbTestBoard.Sc[0x0b]=0x74; /* DCP: DSEL may still select the charger. */
  CHECK(D->Charger.Api.ReportInput(B,B->Token,&Confirm)==STATUS_DEVICE_NOT_READY);
  UsbTestBoard.Sc[0x0b]=0x34;
  UsbTestBoard.Sc[2]|=0x02;
  CHECK(D->Charger.Api.ReportInput(B,B->Token,&Confirm)==STATUS_DEVICE_NOT_READY);
  UsbTestBoard.Sc[2]&=~0x02;
  Confirm.Flags&=~MTK_CHARGER_INPUT_DATA_ACTIVE;
  CHECK(D->Charger.Api.ReportInput(B,B->Token,&Confirm)==STATUS_INVALID_PARAMETER);
  Confirm.Flags|=MTK_CHARGER_INPUT_DATA_ACTIVE;
  UsbTestBoard.Pin86=1;
  CHECK(D->Charger.Api.ReportInput(B,B->Token,&Confirm)==STATUS_DEVICE_NOT_READY);
  UsbTestBoard.Pin86=0;
  CHECK(B->Input.Sequence==Contract.Sequence && UsbTestBoard.ChargerWrites==BeforeDataWrites);
  UsbTestBoard.Sc[1]=0xfd;
  UsbTestBoard.Sc[2]|=0x89;
  UsbTestBoard.Sc[3]|=0x80;
  CHECK(D->Charger.Api.ReportInput(B,B->Token,&Confirm)==STATUS_SUCCESS);
  CHECK(B->Input.Sequence==Confirm.Sequence && UsbTestBoard.Sc[1]==1 &&
        !(UsbTestBoard.Sc[2]&0x8b) && !(UsbTestBoard.Sc[3]&0xa0));
  CHECK(UsbTestBoard.PinWrites==BeforeDataPins && UsbTestBoard.ChargerWrites==BeforeDataWrites+3);
  (void)BatteryChargerPoll(B,&Battery,&State,&SystemMv);
  CHECK(B->Core.Target.InputMa==2000 && !B->Core.Bc12Runs);
  /* The worker may miss the entire detach between two charger polls.
   * Keep the SC sample high to exercise the port report path alone. */
  MTK_CHARGER_INPUT Detach={0}, Pending=Contract;
  Detach.Size=sizeof(Detach);
  Detach.Flags=MTK_CHARGER_INPUT_DATA_ACTIVE;
  Pending.Flags|=MTK_CHARGER_INPUT_REQUESTING;
  CHECK(ChgReportInput(B,B->Token,&Pending)==STATUS_SUCCESS);
  (void)BatteryChargerPoll(B,&Battery,&State,&SystemMv);
  CHECK(B->Core.Target.InputMa==2000 && (B->Core.Target.Limits&MTK_CHARGER_LIMIT_HELD));
  CHECK(ChgReportInput(B,B->Token,&Detach)==STATUS_SUCCESS && !B->Core.HaveTarget);
  CHECK(ChgReportInput(B,B->Token,&Pending)==STATUS_SUCCESS);
  (void)BatteryChargerPoll(B,&Battery,&State,&SystemMv);
  CHECK(B->Core.Target.InputMa==500 && !(B->Core.Target.Limits&MTK_CHARGER_LIMIT_HELD));
  CHECK(ChgReportInput(B,B->Token,&Contract)==STATUS_SUCCESS);
  (void)BatteryChargerPoll(B,&Battery,&State,&SystemMv);
  CHECK(B->Core.Target.InputMa==2000 && !B->Core.Bc12Runs);
  CHECK(ChgReportInput(B,B->Token+1,&Suspend)==STATUS_INVALID_PARAMETER);
  ULONG Pins=UsbTestBoard.PinWrites;
  CHECK(ChgReportInput(B,B->Token,&Suspend)==STATUS_SUCCESS && (UsbTestBoard.Sc[0]&0x80));
  UsbTestBoard.Sc[0]&=0x7f; // Even after the chip drops Hi-Z, a poll holds the isolation.
  (void)BatteryChargerPoll(B,&Battery,&State,&SystemMv);
  CHECK((UsbTestBoard.Sc[0]&0x80) && UsbTestBoard.PinWrites==Pins && !B->Core.Bc12Runs);
  // Unknown or high boost pin: keep isolation until a fresh low sample.
  ULONG BeforeRestore=UsbTestBoard.ChargerWrites;
  UsbTestBoard.FailMotp=1;
  CHECK(UsbTestRestoreSink(B)==STATUS_DEVICE_NOT_READY);
  UsbTestBoard.Pin86=1;
  CHECK(UsbTestRestoreSink(B)==STATUS_DEVICE_NOT_READY);
  UsbTestBoard.Pin86=0;
  CHECK(UsbTestBoard.ChargerWrites==BeforeRestore && B->Core.SinkIsolationOwned);
  if (UsbFirst) {
    // USB exits while the PD swap is still holding the charger input isolated.
    UsbTcPowerDown(D);
    CHECK(!(UsbTestBoard.Sc[0]&0x80) && !B->Core.SinkIsolationOwned);
    CHECK((UsbTestBoard.Sc[0]&0x3f)<=8 && !B->ClientBound && !B->InputValid);
    UsbTestClock+=MTK_BATTERY_TIMER_TICK_MS*1000U;
    UsbTestBoard.Sc[0x0f]=0x40;
    (void)BatteryChargerPoll(B,&Battery,&State,&SystemMv);
    CHECK(SystemMv==3584 && !B->Core.VsysWaiting);
    CHECK(BatteryChargerStop(B)==STATUS_SUCCESS);
    goto Cleanup;
  }
  CHECK(ChgReportInput(B,B->Token,&Contract)==STATUS_SUCCESS);
  (void)BatteryChargerPoll(B,&Battery,&State,&SystemMv);
  CHECK(!(UsbTestBoard.Sc[0]&0x80) && B->Core.Target.InputMa==2000);
  UsbTestBoard.Partner=BoardNone;
  UsbTestBoard.Sc[0x0b]=0;UsbTestBoard.Sc[0x11]=0;
  (void)BatteryChargerPoll(B,NULL,&State,&SystemMv);
  CHECK(State==MtkBatteryChargerOffline && !B->Core.VbusPresent && !B->InputValid);
  /* Reattach before the next USB tick. Do not reuse the old 9 V limit. */
  UsbTestBoard.Sc[0x0b]=0x14; UsbTestBoard.Sc[0x11]=0x98;
  (void)BatteryChargerPoll(B,&Battery,&State,&SystemMv);
  CHECK(B->Core.Target.InputMa==500 && B->Core.Target.VindpmMv<=4600 && !B->InputValid);
  UsbTestBoard.Sc[0x0b]=0; UsbTestBoard.Sc[0x11]=0;
  UsbTestBoard.FailMotp=1;
  MTK_CHARGER_VBUS_RESULT Result={0};Result.Size=sizeof(Result);
  CHECK(ChgQueryVbusSource(B,B->Token,&Result)!=STATUS_SUCCESS);
  UsbTestBoard.Sc[0x14]=0;
  CHECK(ChgQueryVbusSource(B,B->Token,&Result)==STATUS_NOT_SUPPORTED);
  UsbTestBoard.Sc[0x14]=0x10;
  UsbTestBoard.FailCharger=1;
  CHECK(ChgQueryVbusSource(B,B->Token,&Result)!=STATUS_SUCCESS);
  CHECK(ChgQueryVbusSource(B,B->Token,&Result)==STATUS_SUCCESS);
  // A normal poll relinquished the previous isolation. Stop before the next poll.
  CHECK(!B->Core.SinkIsolationOwned);
  UsbTestBoard.Partner=BoardCharger1;
  UsbTestBoard.Sc[0x0b]=0x14;
  UsbTestBoard.Sc[0x11]=0xc0;
  CHECK(ChgReportInput(B,B->Token,&Suspend)==STATUS_SUCCESS && (UsbTestBoard.Sc[0]&0x80));
  CHECK(BatteryChargerStop(B)==STATUS_SUCCESS);
  CHECK(!(UsbTestBoard.Sc[0]&0x80) && !B->Core.SinkIsolationOwned);
  ULONG Transfers=UsbTestBoard.Transfers;
  CHECK(ChgQueryVbusSource(B,B->Token,&Result)==STATUS_DEVICE_NOT_READY);
  CHECK(UsbTestBoard.Transfers==Transfers);
  UsbTcPowerDown(D);
  CHECK(!B->ClientBound && !B->InputValid && !UsbTestCharger.References && !UsbTestCharger.Created);
Cleanup:
  CHECK(!UsbTestChgLocked && !UsbTestChgInputLocked);
  ChgClose(&B->Pin[1]);ChgClose(&B->Pin[0]);ChgClose(&B->I2c);
  if(Connector) {
    CHECK(UsbTestPowerCallbacks.EvtDeviceD0Exit(TEST_DEVICE,WdfPowerDeviceD3Final)==STATUS_SUCCESS);
    CHECK(UsbTestPowerCallbacks.EvtDeviceReleaseHardware(TEST_DEVICE,TEST_TRANSLATED_RESOURCES)==STATUS_SUCCESS);
    CHECK(!UsbTestUcm.Created&&UsbTestUcm.Detaches==UsbTestUcm.Attaches&&!D->TcEnabled);
    MTK_TYPEC_ROLE_PORT_STATE State={sizeof(State)};
    CHECK(UsbTestRolePort.GetState(D,&State)==STATUS_SUCCESS&&State.Role==MtkTypecRoleUnavailable);
    CHECK(UsbTestRolePort.Unsubscribe(D,RoleToken)==STATUS_SUCCESS);
    CHECK(UsbTestRolePort.Unsubscribe(D,RoleToken)==STATUS_INVALID_PARAMETER);
  } else UsbUnmap(D);
  for(ULONG J=0;J<4;J++) CHECK(UsbTestBoard.Opens[J]==UsbTestBoard.Closes[J]);
  UsbTestBoard.Active=FALSE;
  UsbTestCharger.Real=UsbTestCharger.Present=FALSE;
}
static VOID UsbTestGpioProvider(VOID) {
  USB_CONTROLLER *D=UsbTestTcSetup();
  ULONG I,Queries,Delays;
  UsbTestBoard.Partner=BoardSink1;
  UsbTestIrql=DISPATCH_LEVEL;
  CHECK(!UsbTcOutputReady() && !UsbTestGpioQueries);
  UsbTestIrql=PASSIVE_LEVEL;
  UsbTcPowerUp(D);
  for(I=GpioAbsent;I<=GpioNull;I++) {
    UsbTestGpioMode=I;
    Queries=UsbTestGpioQueries;
    UsbTestTcTick(D);
    CHECK(UsbTestGpioQueries==Queries+1 && !UsbTestGpioList && UsbTestTcDue==WDF_REL_TIMEOUT_IN_MS(USB_TC_IDLE_PROBE_MS));
    CHECK(!UsbTestBoard.Transfers && !UsbTestBoard.MotpCalls && !D->Tc.Probes && !D->Tc.Faults);
    // Releasing a firmware source can be the very first output operation.
    CHECK(UsbTcWritePin(D,48,0) && UsbTcWritePin(D,86,1));
    CHECK(!UsbTestBoard.Opens[USB_TC_PIN48] && !UsbTestBoard.Opens[USB_TC_PIN86] && !UsbTestBoard.PinWrites);
  }
  Queries=UsbTestGpioQueries;Delays=UsbTestDelayCalls;
  UsbTcPowerDown(D);UsbTcPowerDown(D);UsbTcWork(TEST_TC_WORKER);
  CHECK(!D->TcRunning && D->Tc.State==UsbTcStopped && UsbTestTcTimerStops==2 && UsbTestTcFlushes==2);
  CHECK(UsbTestDelayCalls==Delays && UsbTestGpioQueries==Queries && !UsbTestGpioList);
  UsbTcPowerUp(D);UsbTestGpioMode=GpioAbsent;UsbTestTcTick(D);
  UsbTestGpioMode=GpioOne;
  CHECK(UsbTestTcRunUntil(D,UsbTcSourcing,1500) && UsbTestBoardSourcing());
  // Loss while sourcing drops power via owned targets, without a blocking stop.
  UsbTestGpioMode=GpioMultiple;Delays=UsbTestDelayCalls;
  CHECK(UsbTestTcRunUntil(D,UsbTcIdle,1000) && UsbTestBoardCharging() && UsbTestBoardSinkPresentation());
  CHECK(UsbTestDelayCalls==Delays && D->TcRunning && !D->Tc.Faults);
  UsbTestTcTick(D);CHECK(D->Tc.State==UsbTcIdle && !UsbTestBoardVbus());
  UsbTestGpioMode=GpioOne;
  CHECK(UsbTestTcRunUntil(D,UsbTcSourcing,1500) && UsbTestBoardSourcing());
  UsbTestGpioMode=GpioAbsent;UsbTestNonSystem=TRUE;Queries=UsbTestGpioQueries;
  UsbTcPowerDown(D);UsbTestNonSystem=FALSE;
  CHECK(D->Tc.State==UsbTcStopped && UsbTestBoardCharging() && UsbTestBoardSinkPresentation());
  CHECK(UsbTestGpioQueries==Queries);
  CHECK(UsbTestBoard.Opens[USB_TC_PIN48]==1 && UsbTestBoard.Opens[USB_TC_PIN86]==1);
  UsbUnmap(D);

  // An inherited source has no pin handles. Report incomplete shutdown
  // for a missing provider, a non-system thread or a refused GPIO open.
  for(I=0;I<3;I++) {
    ULONG Late=0;
    D=UsbTestTcSetup();UsbTestDiagCount=0;
    UsbTestBoard.Sc[3]=0x2a;UsbTestBoard.Pin48=UsbTestBoard.Pin86=1;
    UsbTestBoard.Tcpc[0x1a]=0x05;UsbTestBoard.Partner=BoardSink1;UsbTestSinkConfigured(D);
    UsbTcPowerUp(D);CHECK(UsbTestTcRunUntil(D,UsbTcSourcing,100) && D->Tc.Adopted);
    UsbTestGpioMode=I?GpioOne:GpioAbsent;Queries=UsbTestGpioQueries;Delays=UsbTestDelayCalls;
    UsbTestNonSystem=(BOOLEAN)(I==1);
    if(I==2) UsbTestBoard.OpenStatus[USB_TC_PIN86]=STATUS_DEVICE_NOT_READY;
    UsbTcPowerDown(D);UsbTcPowerDown(D);
    CHECK(!UsbTestBoardVbus() && !(UsbTestBoard.Sc[3]&0x20) && D->Tc.State==UsbTcFaulted);
    CHECK(D->Tc.Stopping && UsbTestDiagValue(L"TcStopLate",&Late) && Late==UsbTcFaulted);
    /* The worker stopped even if electrical cleanup has to be retried. */
    CHECK(!D->TcRunning && D->AccState.Kind==MtkTypecAccessoryNone &&
          D->AccState.Flags==MTK_TYPEC_ACCESSORY_STOPPED && !D->AccState.CcStatus);
    CHECK(!UsbTestBoard.Opens[USB_TC_PIN48] && UsbTestBoard.Opens[USB_TC_PIN86]==(I==2?1U:0U) && !UsbTestBoard.PinWrites);
    CHECK(UsbTestGpioQueries==Queries+(I==1?0:1) && !UsbTestGpioList && UsbTestDelayCalls==Delays+1);
    UsbTestBoard.OpenStatus[USB_TC_PIN86]=STATUS_SUCCESS;
    UsbTestGpioMode=GpioOne;UsbTestBoard.Partner=BoardNone;
    Queries=UsbTestGpioQueries;UsbTcPowerUp(D);
    CHECK(UsbTestGpioQueries==Queries);
    UsbTestNonSystem=FALSE;
    CHECK(UsbTestTcRunUntil(D,UsbTcIdle,1000) && UsbTestBoardCharging() && UsbTestBoardSinkPresentation());
    CHECK(D->TcRunning && !(D->AccState.Flags&MTK_TYPEC_ACCESSORY_STOPPED));
    UsbTcPowerDown(D);UsbUnmap(D);
  }

  // Remove the interface between the first and second output opens.
  D=UsbTestTcSetup();UsbTestBoard.Partner=BoardSink1;UsbTestBoard.LoseGpioBeforeBoost=TRUE;
  UsbTcPowerUp(D);CHECK(UsbTestTcRunUntil(D,UsbTcProbing,100));
  CHECK(UsbTestTcRunUntil(D,UsbTcIdle,2000));
  CHECK(UsbTestGpioMode==GpioAbsent && UsbTestBoard.Opens[USB_TC_PIN48]==1 && !UsbTestBoard.Opens[USB_TC_PIN86]);
  CHECK(!D->Tc.Attaches && !UsbTestBoardVbus() && UsbTestBoardCharging() && UsbTestBoardSinkPresentation());
  UsbTcPowerDown(D);UsbUnmap(D);

  // A provider lost during debounce must not allow VCONN or charger setup.
  for(I=0;I<2;I++) {
    D=UsbTestTcSetup();UsbTestBoard.Partner=I?BoardAma1:BoardSink2;
    UsbTcPowerUp(D);CHECK(UsbTestTcRunUntil(D,UsbTcProbing,100));
    UsbTestGpioMode=GpioAbsent;
    CHECK(UsbTestTcRunUntil(D,UsbTcIdle,2000));
    CHECK(!UsbTestBoard.ChargerWrites && !UsbTestBoard.PinWrites && !D->Tc.VconnOns && !D->Tc.Attaches);
    CHECK(!UsbTestBoard.Opens[USB_TC_PIN48] && !UsbTestBoard.Opens[USB_TC_PIN86]);
    CHECK(UsbTestBoardCharging() && UsbTestBoardSinkPresentation() && !UsbTestGpioList);
    UsbTcPowerDown(D);UsbUnmap(D);
  }
  UsbTestGpioMode=GpioOne;
}
/* The state machine itself runs against the same board in TypecSourceTest.c.
 * Here the probes and releases go through the driver's own I2C, GPIO, ACPI,
 * timer and work item glue, kept short for the emulator budget. */
/* A stop that ran out of time leaves the engine faulted and stopping, with
 * the state of the old attachment. After hibernation firmware has started the
 * TCPC and the charger again (MSDN System Power States, S4): the engine starts
 * as PrepareHardware bound it and reads the board anew. */
static VOID UsbTestTypecAfterHibernation(VOID) {
  USB_CONTROLLER *D=UsbTestTcSetup();
  ULONG Late=0;
  UsbTestDiagCount=0;
  UsbTestBoard.Sc[3]=0x2a;UsbTestBoard.Pin48=UsbTestBoard.Pin86=1;
  UsbTestBoard.Tcpc[0x1a]=0x05;UsbTestBoard.Partner=BoardSink1;UsbTestSinkConfigured(D);
  UsbTcPowerUp(D);CHECK(UsbTestTcRunUntil(D,UsbTcSourcing,100) && D->Tc.Adopted);
  UsbTestGpioMode=GpioAbsent;
  UsbTcPowerDown(D);
  CHECK(D->Tc.State==UsbTcFaulted && D->Tc.Stopping &&
        UsbTestDiagValue(L"TcStopLate",&Late) && Late==UsbTcFaulted);
  // Firmware: sink presentation, charging, nothing attached.
  UsbTestBoardReset();
  UsbTcRebind(D);
  CHECK(D->Tc.State==UsbTcStopped && !D->Tc.Stopping && !D->Tc.Adopted && !D->Tc.Faults &&
        !D->Tc.Supply && !D->TcPinBlocked);
  UsbTcPowerUp(D);
  CHECK(D->Tc.State==UsbTcInit && D->TcRunning);
  CHECK(UsbTestTcRunUntil(D,UsbTcIdle,1000) && UsbTestBoardCharging() && UsbTestBoardSinkPresentation());
  // Nothing of the old attachment is undone on the new hardware.
  CHECK(!D->Tc.Faults && !UsbTestBoard.PinWrites && !UsbTestBoardVbus());
  UsbTcPowerDown(D);
  CHECK(D->Tc.State==UsbTcStopped);
  UsbUnmap(D);
}

static VOID UsbTestTypecSourceHotplug(VOID) {
  USB_CONTROLLER *D=UsbTestTcSetup();
  ULONG Failed=UsbTestControllerFailed,Value=0;
  UCHAR Device,Register,Data;
  UsbTestDiagCount=0;
  // A bus-powered sink on CC2, such as a USB Ethernet adapter.
  UsbTestBoard.Partner=BoardSink2;
  UsbTcPowerUp(D);
  CHECK(D->TcRunning && UsbTestTcTimerStarts==1 && UsbTestTcDue==WDF_REL_TIMEOUT_IN_MS(1));
  CHECK(UsbTestTcRunUntil(D,UsbTcSourcing,1000));
  CHECK(D->Tc.Attaches==1 && D->Tc.Probes==1 && !D->Tc.Adopted && UsbTestBoardSourcing());
  CHECK(D->Tc.Husb.AttachedCcPin==MTK_HUSB311_TYPEC_CC_PIN_2);
  // OTG_CONFIG is the last write: VBUS follows everything else.
  UsbTestBoardLast(&Device,&Register,&Data);
  CHECK(Device==USB_TC_CHARGER && Register==3 && (Data&0x20));
  CHECK(UsbTestBoard.Opens[USB_TC_PIN48]==1 && UsbTestBoard.Opens[USB_TC_PIN86]==1 && UsbTestBoard.MotpCalls);
  CHECK(UsbTestDiagValue(L"TcState",&Value) && Value==UsbTcSourcing);
  CHECK(UsbTestDiagValue(L"TcAttach",&Value) && Value==1);
  UsbTestTcRun(D,1000);
  // Legacy hardware keeps its original Type-C source behavior.
  CHECK(D->Tc.State==UsbTcSourcing && !D->Tc.PdOn && !UsbTestBoard.PdTransmits);
  // Unplugged: the boost goes off, then charging and Rd come back.
  UsbTestBoard.Partner=BoardNone;
  CHECK(UsbTestTcRunUntil(D,UsbTcIdle,1500));
  CHECK(D->Tc.Detaches==1 && !UsbTestBoardVbus() && UsbTestBoardCharging() && UsbTestBoardSinkPresentation());
  CHECK(UsbTestBoard.Tcpc[0x2e]==0x06 && !UsbTestBoard.Tcpc[0x2f]);
  CHECK(UsbTestDiagValue(L"TcDetach",&Value) && Value==1);
  // D0 exit from idle closes the I2C connections and keeps the GPIO ones.
  UsbTcPowerDown(D);
  CHECK(!D->TcRunning && UsbTestTcTimerStops==2 && UsbTestTcFlushes==2 && D->Tc.State==UsbTcStopped);
  CHECK(!D->TcTargets[USB_TC_TCPC] && !D->TcTargets[USB_TC_CHARGER]);
  CHECK(UsbTestBoard.Closes[USB_TC_TCPC]==1 && UsbTestBoard.Closes[USB_TC_CHARGER]==1);
  // The GPIO connections stay open: connecting an output glitches the pad.
  CHECK(D->TcTargets[USB_TC_PIN48] && D->TcTargets[USB_TC_PIN86] && !UsbTestBoard.Closes[USB_TC_PIN48]);
  // Back in D0 with the sink on CC1: powered again; D0 exit turns it off.
  UsbTestBoard.Partner=BoardSink1;
  UsbTcPowerUp(D);
  CHECK(UsbTestTcRunUntil(D,UsbTcSourcing,1000) && UsbTestBoardSourcing() && D->Tc.Attaches==2);
  CHECK(UsbTestBoard.Opens[USB_TC_TCPC]==2 && UsbTestBoard.Opens[USB_TC_PIN48]==1);
  UsbTcPowerDown(D);
  CHECK(D->Tc.State==UsbTcStopped && !UsbTestBoardVbus() && UsbTestBoardCharging() && UsbTestBoardSinkPresentation());
  // A worker that was already queued does nothing after D0 exit.
  Value=UsbTestTcTimerStarts;
  UsbTcWork(TEST_TC_WORKER);
  CHECK(UsbTestTcTimerStarts==Value && D->Tc.State==UsbTcStopped);
  UsbUnmap(D);
  for(ULONG I=0;I<TEST_BOARD_TARGETS;I++) CHECK(!UsbTestBoard.Targets[I].Created);
  CHECK(UsbTestBoard.Closes[USB_TC_PIN48]==1 && UsbTestBoard.Closes[USB_TC_PIN86]==1);
  CHECK(UsbTestControllerFailed==Failed && !D->Tc.Faults);
}
static VOID UsbTestTypecSourceLateRd(VOID) {
  USB_CONTROLLER *D=UsbTestTcSetup();
  ULONG Value=0,Failed=UsbTestControllerFailed;
  UsbTestDiagCount=0;
  UsbTestBoard.Partner=BoardCable2;
  UsbTcPowerUp(D);
  CHECK(UsbTestTcRunUntil(D,UsbTcProbing,100));
  UsbTestTcRun(D,150);
  CHECK(D->Tc.RaWaits==1 && D->Tc.Probes==1 && D->Tc.State==UsbTcProbing);
  CHECK(UsbTestTcDue==WDF_REL_TIMEOUT_IN_MS(USB_TC_RA_POLL_MS));
  CHECK(!UsbTestBoard.ChargerWrites && !UsbTestBoard.PinWrites && !(UsbTestBoard.Tcpc[0x1c]&1));

  // Four failed attempts of one transfer do not reach the state machine.
  UsbTestBoard.FailRx=4;
  UsbTestTcTick(D);
  CHECK(!UsbTestBoard.FailRx && !UsbTestBoard.Closes[USB_TC_TCPC] && UsbTestBoard.Opens[USB_TC_TCPC]==1);
  CHECK(!UsbTestBoard.Closes[USB_TC_CHARGER] && !UsbTestBoard.Opens[USB_TC_PIN86]);
  CHECK(D->TcI2cRetries==4 && D->TcI2cStatus==STATUS_IO_TIMEOUT);
  UsbTestTcRun(D,100);
  CHECK(D->Tc.State==UsbTcProbing && D->Tc.Probes==1 && !D->Tc.Faults && UsbTcPartner(&D->Tc)==0x03000004);
  CHECK(!UsbTestBoardVbus() && UsbTestBoardCharging() && !(UsbTestBoard.Tcpc[0x1c]&1));

  UsbTestBoard.Partner=BoardAma1;
  UsbTestTcTick(D);
  CHECK(UsbTestTcDue==WDF_REL_TIMEOUT_IN_MS(MTK_HUSB311_TYPEC_SAMPLE_PERIOD_MS));
  CHECK(!D->Tc.Husb.ProbeStableMs && !D->Tc.Attaches);
  CHECK(UsbTestTcRunUntil(D,UsbTcSourcing,500));
  CHECK(D->Tc.Probes==1 && D->Tc.Attaches==1 && D->Tc.VconnOns==1 && UsbTestBoardVbus());
  CHECK(!D->Tc.Faults && !D->Tc.LastError);
  CHECK(UsbTestDiagValue(L"TcRaWait",&Value) && Value==1);
  CHECK(UsbTestDiagValue(L"TcRaTimeout",&Value) && !Value);
  CHECK(UsbTestDiagValue(L"TcRaAttach",&Value) && Value==1);
  CHECK(UsbTestDiagValue(L"TcPartner",&Value) && Value==0x02020106);
  UsbTcPowerDown(D);
  CHECK(D->Tc.State==UsbTcStopped && UsbTestBoardSinkPresentation() && UsbTestBoardCharging());
  CHECK(!(UsbTestBoard.Tcpc[0x1c]&1) && !UsbTestBoard.Tcpc[0x2f]);
  CHECK(UsbTestBoard.Opens[USB_TC_TCPC]==UsbTestBoard.Closes[USB_TC_TCPC]);
  UsbUnmap(D);

  // Five failed attempts end the read, five more the cleanup read. A later
  // rollback must restore Rd before the next cable-only probe.
  D=UsbTestTcSetup();
  UsbTestBoard.Partner=BoardCable2;
  UsbTcPowerUp(D);
  CHECK(UsbTestTcRunUntil(D,UsbTcProbing,100));
  UsbTestTcRun(D,150);
  UsbTestBoard.FailRx=10;
  CHECK(UsbTestTcRunUntil(D,UsbTcFaulted,500));
  CHECK(UsbTestBoard.Closes[USB_TC_TCPC]==2);
  CHECK(UsbTestDiagValue(L"TcI2cStatus",&Value) && Value==(ULONG)STATUS_IO_TIMEOUT);
  CHECK(UsbTestDiagValue(L"TcI2cRetry",&Value) && Value==8);
  CHECK(UsbTestDiagValue(L"TcLast",&Value) && Value==0x05080c2f);
  CHECK(UsbTestDiagValue(L"TcValue",&Value) && Value==0xffff);
  CHECK(UsbTestDiagValue(L"TcPartner",&Value) && Value==0x03000004);
  CHECK(UsbTestTcRunUntil(D,UsbTcIdle,2000) && UsbTestBoardSinkPresentation());
  CHECK(UsbTestTcRunUntil(D,UsbTcProbing,1000) && UsbTestTcRunUntil(D,UsbTcIdle,1000));
  CHECK(UsbTestDiagValue(L"TcRaTimeout",&Value) && Value==1);
  CHECK(!UsbTestBoard.PinWrites && !UsbTestBoard.ChargerWrites && !D->Tc.VconnOns);
  UsbTcPowerDown(D);
  CHECK(UsbTestBoard.Opens[USB_TC_TCPC]==UsbTestBoard.Closes[USB_TC_TCPC]);
  UsbUnmap(D);
  CHECK(UsbTestControllerFailed==Failed);
}
// The firmware left the source running for a sink.
static VOID UsbTestTcInherit(VOID) {
  UsbTestBoard.Sc[3]=0x2a;UsbTestBoard.Pin48=UsbTestBoard.Pin86=1;
  UsbTestBoard.Tcpc[0x1a]=0x05;UsbTestBoard.Tcpc[0x2e]=0x0f;UsbTestBoard.Tcpc[0x2f]=0;
  UsbTestBoard.Partner=BoardSink1;UsbTestBoard.VbusOn=TRUE;
}
static VOID UsbTestTypecSourceInherited(VOID) {
  static const struct {UCHAR Depth,Port,Address,Enabled,Endpoint,Dead,InUse;} Devices[]={
    {1,1,5,1,0x81,0,0}, // the hub on the board
    {2,2,7,1,0x81,0,0}, // the keyboard cover
    {2,1,6,1,0x00,0,0}, // a Type-C device that is not configured yet
    {2,1,6,1,0x81,1,0}, // one that has left
    {2,1,0,0,0x81,0,0}, // one from before a hibernation
    {2,1,0,1,0x81,0,0}, // the same one, without its new address
    {3,1,8,1,0x02,0,1}, // a device behind a hub on the Type-C port
    {2,1,6,1,0x81,0,1}  // a configured Type-C device
  };
  USB_CONTROLLER *D=UsbTestTcSetup();
  ULONG I;
  // The sink gets a new attach.
  UsbTestTcInherit();
  CHECK(!UsbTcSinkInUse(D));
  UsbTcPowerUp(D);
  CHECK(UsbTestTcRunUntil(D,UsbTcIdle,1500) && !UsbTestBoardVbus() && !D->Tc.Adopted && !D->Tc.Attaches);
  CHECK(UsbTestBoardCharging() && UsbTestBoardSinkPresentation());
  CHECK(UsbTestTcRunUntil(D,UsbTcSourcing,4000) && UsbTestBoardVbus() && !D->Tc.Adopted && D->Tc.Attaches==1);
  UsbTcPowerDown(D);UsbUnmap(D);
  // One that Windows uses keeps its power.
  D=UsbTestTcSetup();
  UsbTestTcInherit();
  UsbTestSinkConfigured(D);
  for(I=0;I<ARRAYSIZE(Devices);I++) {
    UsbTestSinkDevice.Path.PortPathDepth=Devices[I].Depth;UsbTestSinkDevice.Path.PortPath[1]=Devices[I].Port;
    UsbTestSinkDevice.Address=Devices[I].Address;UsbTestSinkDevice.Enabled=Devices[I].Enabled;
    UsbTestSinkEndpoint.Address=Devices[I].Endpoint;UsbTestSinkEndpoint.Dead=Devices[I].Dead;
    CHECK(UsbTcSinkInUse(D)==Devices[I].InUse);
  }
  UsbTcPowerUp(D);
  CHECK(UsbTestTcRunUntil(D,UsbTcSourcing,100) && D->Tc.Adopted && D->Tc.Attaches==1 && !D->Tc.Probes);
  UsbTestTcRun(D,1000);
  CHECK(D->Tc.State==UsbTcSourcing && UsbTestBoardVbus() && !UsbTestBoard.ChargerWrites && !UsbTestBoard.PinWrites);
  // The GPIO connections open only when a pin is about to change.
  CHECK(!UsbTestBoard.Opens[USB_TC_PIN48] && !UsbTestBoard.Opens[USB_TC_PIN86]);
  RemoveEntryList(&UsbTestSinkEndpoint.Link);
  UsbTestBoard.Partner=BoardNone;
  CHECK(UsbTestTcRunUntil(D,UsbTcIdle,1500));
  CHECK(D->Tc.Detaches==1 && !D->Tc.Adopted && UsbTestBoardCharging() && UsbTestBoardSinkPresentation());
  CHECK(UsbTestBoard.Tcpc[0x2e]==0x06 && !D->Tc.Probes);
  UsbTcPowerDown(D);UsbUnmap(D);
  // OTG_CONFIG back after a charger reset is turned off before any probe.
  D=UsbTestTcSetup();
  UsbTestBoard.Sc[3]=0x3a;UsbTestBoard.Partner=BoardCharger1;
  UsbTcPowerUp(D);
  UsbTestTcRun(D,1000);
  CHECK(UsbTestBoard.Sc[3]==0x1a && UsbTestBoard.ChargerWrites==1 && !UsbTestBoard.PinWrites && !D->Tc.Probes);
  CHECK(UsbTestBoardVbus() && D->Tc.State==UsbTcIdle);
  UsbTcPowerDown(D);UsbUnmap(D);
  CHECK(!D->Tc.Faults);
}
static VOID UsbTestTypecSourceFaults(VOID) {
  USB_CONTROLLER *D=UsbTestTcSetup();
  ULONG Failed=UsbTestControllerFailed,Value=0;
  // The OTG pin connection cannot open yet: the boost sequence is rolled back
  // and the port probed again, without failing the controller.
  UsbTestDiagCount=0;
  UsbTestBoard.OpenStatus[USB_TC_PIN86]=STATUS_DEVICE_NOT_READY;UsbTestBoard.Partner=BoardSink1;
  UsbTcPowerUp(D);
  CHECK(UsbTestTcRunUntil(D,UsbTcProbing,100) && UsbTestTcRunUntil(D,UsbTcIdle,1000));
  CHECK(!D->Tc.Attaches && (D->Tc.LastError>>24)==UsbTcAtEnable);
  CHECK(UsbTestTcDue==WDF_REL_TIMEOUT_IN_MS(USB_TC_HOLDOFF_MS));
  CHECK(!UsbTestBoardVbus() && UsbTestBoardCharging() && UsbTestBoardSinkPresentation());
  CHECK(UsbTestDiagValue(L"TcLast",&Value) && (Value>>24)==UsbTcAtEnable);
  UsbTestBoard.OpenStatus[USB_TC_PIN86]=STATUS_SUCCESS;
  CHECK(UsbTestTcRunUntil(D,UsbTcSourcing,2000) && UsbTestBoardSourcing());
  // A timed-out SPB transfer closes that connection; the next step reopens it.
  UsbTestBoard.FailCharger=1;
  UsbTestTcRun(D,USB_TC_SOURCE_CHECK_MS);
  CHECK(UsbTestBoard.Closes[USB_TC_CHARGER]==1 && D->Tc.State==UsbTcSourcing);
  UsbTestTcRun(D,USB_TC_SOURCE_CHECK_MS);
  CHECK(UsbTestBoard.Opens[USB_TC_CHARGER]==2 && D->Tc.State==UsbTcSourcing && UsbTestBoardSourcing());
  // A failed pin sample through USB0.MOTP while idle is taken again.
  UsbTestBoard.Partner=BoardNone;
  CHECK(UsbTestTcRunUntil(D,UsbTcIdle,1500));
  UsbTestBoard.Partner=BoardCharger1;
  UsbTestTcRun(D,USB_TC_HOLDOFF_MS);
  UsbTestBoard.FailMotp=1;
  UsbTestTcRun(D,USB_TC_IDLE_PROBE_MS);
  CHECK(!UsbTestBoard.FailMotp && (D->Tc.LastError>>24)==UsbTcAtPins && D->Tc.State==UsbTcIdle);
  UsbTcPowerDown(D);UsbUnmap(D);
  CHECK(UsbTestControllerFailed==Failed && UsbTestBoardCharging());
}
/* The TCPC as an earlier owner can leave it: a vendor alert other than
 * VBUS_80 latched (Ra detach) and a CC-status alert. Nothing is attached at
 * D0; a bus-powered dock plugged in later is probed and powered. */
/* Stage history is available to the next start in the same hive. */
static VOID UsbTestDiagRecords(VOID) {
  USB_CONTROLLER *D=&UsbTestController;
  ULONG Value=0,Failed;
  // The first start after installation: the key does not exist yet.
  UsbTestInitController();UsbTestRegistryReset();
  UsbDiagBegin(D);
  CHECK(UsbTestDiagValue(L"Starts",&Value) && Value==1);
  CHECK(!UsbTestDiagValue(L"PrevStage",&Value) && !UsbTestDiagValue(L"OlderStage",&Value));
  CHECK(UsbTestDiagValue(L"Stage",&Value) && Value==((ULONG)UsbStageAdd<<24));
  CHECK(UsbTestKeyOpens==UsbTestKeyCloses);

  // The adopted host publishes each stage before touching the controller.
  UsbTestStageAtTakeOver=UsbTestStageAtCore=0;
  UsbTestHostFirstAdopt(USB_HANDOFF_PATH_TYPEC_SOURCE,FALSE);
  CHECK(UsbTestStageAtTakeOver==(((ULONG)UsbStageTakeOver<<24)|0x100U|USB_HANDOFF_PATH_TYPEC_SOURCE));
  CHECK(UsbTestStageAtCore==(((ULONG)UsbStageCoreStart<<24)|0x5dU));
  UsbWork(TEST_WORKER);
  CHECK(UsbTestDiagValue(L"Stage",&Value) && (Value>>24)==UsbStageRunning &&
        (Value&MUSB_PORT_CONNECTION));
  // The start stops here; the next one keeps the stage it reached.
  UsbDiagBegin(D);
  CHECK(UsbTestDiagValue(L"PrevStage",&Value) && (Value>>24)==UsbStageRunning);
  CHECK(UsbTestDiagValue(L"Starts",&Value) && Value==2 && !UsbTestDiagValue(L"OlderStage",&Value));
  UsbTestHostFirstFinish();
  CHECK(UsbTestDiagValue(L"Stage",&Value) && Value==((ULONG)UsbStageReleased<<24));
  CHECK(UsbTestDiagValue(L"MtkUsbReleaseStage",&Value) && Value==UsbReleaseDone);
  CHECK(UsbTestDiagValue(L"MtkUsbReleaseStatus",&Value) && Value==(ULONG)STATUS_SUCCESS);
  UsbDiagBegin(D);
  CHECK(UsbTestDiagValue(L"PrevStage",&Value) && Value==((ULONG)UsbStageReleased<<24));
  CHECK(UsbTestDiagValue(L"OlderStage",&Value) && (Value>>24)==UsbStageRunning);

  // A failed D0: status, the stage it failed in, and the controller failure.
  UsbTestInitController();
  Failed=UsbTestControllerFailed;
  CHECK(UsbD0Entry(TEST_DEVICE,WdfPowerDeviceD3Final)==STATUS_DEVICE_NOT_READY);
  CHECK(UsbTestControllerFailed==Failed+1);
  CHECK(UsbTestDiagValue(L"D0Failures",&Value) && Value==1);
  CHECK(UsbTestDiagValue(L"D0Failed",&Value) && Value==(ULONG)STATUS_DEVICE_NOT_READY);
  CHECK(UsbTestDiagValue(L"D0FailedAt",&Value) &&
        Value==(((ULONG)UsbStageD0Entry<<24)|0x100U|WdfPowerDeviceD3Final));
  CHECK(UsbTestDiagValue(L"UcxFailed",&Value) && Value==1);
  CHECK(UsbTestDiagValue(L"UcxFailedAt",&Value) && Value==((1U<<24)|UsbStageD0Entry));
  CHECK(UsbTestDiagValue(L"Stage",&Value) && Value==(((ULONG)UsbStageFailed<<24)|UsbStageD0Entry));
  // The previous start's records move to Prev*; this start's begin at 0.
  UsbDiagBegin(D);
  CHECK(UsbTestDiagValue(L"PrevD0Failed",&Value) && Value==(ULONG)STATUS_DEVICE_NOT_READY);
  CHECK(UsbTestDiagValue(L"PrevUcxFailed",&Value) && Value==1);
  CHECK(UsbTestDiagValue(L"D0Failed",&Value) && !Value);
  CHECK(UsbTestDiagValue(L"UcxFailed",&Value) && !Value);

  // Rapid stage changes must be visible without scheduling another worker.
  const ULONG Enqueues = UsbTestWorkEnqueues;
  for (ULONG I=0; I<50; ++I) {
    UsbStage(D,UsbStageVbusWait,I);
    CHECK(UsbTestDiagValue(L"Stage",&Value) && Value==D->StageValue);
  }
  CHECK(UsbTestWorkEnqueues==Enqueues);
  CHECK(UsbTestKeyCreates==2); // Parameters and Diag once, even across restarts.

  // Interrupt counters are still throttled.
  UsbTestClock+=USB_ISR_DIAG_GAP_US;
  D->IsrMaskFailures=1;D->IsrLastStatus=0x20;D->IsrLastMask=0x2f;
  UsbDiagIsr(D,UsbNow(NULL));
  CHECK(UsbTestDiagValue(L"IsrMaskFailures",&Value) && Value==1);
  CHECK(UsbTestDiagValue(L"IsrLastMask",&Value) && Value==0x2f);
  D->IsrClaims=5;
  UsbDiagIsr(D,UsbNow(NULL));
  CHECK(UsbTestDiagValue(L"IsrClaims",&Value) && !Value);
  UsbTestClock+=USB_ISR_DIAG_GAP_US;
  UsbDiagIsr(D,UsbNow(NULL));
  CHECK(UsbTestDiagValue(L"IsrClaims",&Value) && !Value);
  D->IsrQuiesces++;
  UsbDiagIsr(D,UsbNow(NULL));
  CHECK(UsbTestDiagValue(L"IsrClaims",&Value) && Value==5);
  CHECK(UsbTestKeyOpens==UsbTestKeyCloses);
}

/* The dock case end to end: the host adopted from the firmware keeps running
 * while the USB-C source starts a TCPC with a latched alert (as found on the
 * device), finds nothing, and later powers a sink plugged in; a dock with its
 * own power input is left to that. The firmware's own source gets a new attach
 * for its sink, is adopted when Windows uses that sink already, and is released
 * when no sink is there. */
static VOID UsbTestHostWithTypecSource(VOID) {
  enum { CaseSink, CaseCharger, CaseLateGpio, CaseInherit, CaseAdopt, CaseAdoptNoSink };
  USB_CONTROLLER *D=&UsbTestController;
  ULONG Value=0,I,Case;
  for(Case=CaseSink;Case<=CaseAdoptNoSink;Case++) {
    UsbTestInitController();UsbTestFillResources();UsbTestBoardReset();
    UsbTestTcAddConnections(2,2);
    CHECK(UsbPrepare(TEST_DEVICE,TEST_RAW_RESOURCES,TEST_TRANSLATED_RESOURCES)==STATUS_SUCCESS);
    CHECK(D->TcEnabled);
    D->Phy=(PUCHAR)UsbTestPhy;D->PhyBytes=MTK_MUSB_PLATFORM_PHY_BYTES;
    UsbTestPhy[MTK_MUSB_PLATFORM_PHY_ACR1/4]=0x009c4400;
    UsbTestPhy[MTK_MUSB_PLATFORM_PHY_ACR6/4]=0x50100475;
    UsbTestPhy[MTK_MUSB_PLATFORM_PHY_DTM0/4]=0x02000000;
    UsbTestPhy[MTK_MUSB_PLATFORM_PHY_DTM1/4]=0x00003f2d;
    UsbTestFillHandoff();
    UsbTestHandoff[1]=USB_HANDOFF_REVISION_POWER_PATH;
    UsbTestHandoff[2]=UsbTestExpectedCoreFlags=USB_HANDOFF_FLAGS_TYPEC_SOURCE;
    UsbTestHandoff[15]=USB_HANDOFF_PATH_TYPEC_SOURCE;
    UsbTestHandoff[12]=UsbTestExpectedAdoptStatus=MUSB_PORT_POWER|MUSB_PORT_ENABLE|MUSB_PORT_CONNECTION;
    UsbTestRegisters[USB_DEVCTL_REGISTER]=0x5d;UsbTestRegisters[USB_REG_POWER]=0x21;
    UsbTestUseRealPort=TRUE;
    if(Case>=CaseInherit) {
      // The firmware left its source on for a sink found at boot.
      UsbTestBoard.Sc[3]=0x2a;UsbTestBoard.Pin48=UsbTestBoard.Pin86=1;
      UsbTestBoard.Tcpc[0x1a]=0x05;UsbTestBoard.Tcpc[0x2e]=0x0f;UsbTestBoard.Tcpc[0x2f]=0;
      UsbTestBoard.VbusOn=TRUE;
      UsbTestBoard.Partner=Case==CaseAdoptNoSink?BoardNone:BoardSink1;
    } else {
      UsbTestBoard.Tcpc[0x98]=0x20;UsbTestBoard.Tcpc[0x10]=0x01;
    }
    if(Case==CaseLateGpio) {
      UsbTestHandoff[2]=UsbTestExpectedCoreFlags=USB_HANDOFF_FLAGS_ID_LOW_HUB_POWER;
      UsbTestHandoff[15]=USB_HANDOFF_PATH_ID_LOW_HUB_POWER;
      UsbTestGpioMode=GpioAbsent;
    }
    UsbTestTcStageAtBoost=0;
    CHECK(UsbD0Entry(TEST_DEVICE,WdfPowerDeviceD3Final)==STATUS_SUCCESS);
    CHECK(D->TcRunning && D->Online && !D->WaitingForVbus && D->Core.State==MUSB_HOST_STATE_OPERATIONAL);
    CHECK(UsbTestDiagValue(L"TcStage",&Value) && (Value>>24)==UsbTcMarkStart);
    UsbTestStartPortInterrupt(WdfPowerDeviceD3Final);
    UsbWork(TEST_WORKER);
    if(Case==CaseAdopt) UsbTestSinkConfigured(D);
    if(Case==CaseLateGpio) {
      UsbTestTcTick(D);
      UsbTestHostFirstIgnoresSideband();
      CHECK(!UsbTestBoard.Transfers && !UsbTestBoard.PinWrites);
      UsbTestGpioMode=GpioOne;
    }
    for(I=0;I<3*USB_TC_IDLE_PROBE_MS/10;I++) {
      if(UsbTestBoard.NowMs>=4000 && Case<CaseInherit)
        UsbTestBoard.Partner=Case==CaseCharger?BoardCharger1:BoardSink2;
      UsbTestTcTick(D);
      UsbTestClock+=USB_TYPEC_POLL_US;
      UsbWork(TEST_WORKER);
      // The host never waits for or detaches on the USB-C port.
      CHECK(D->Online && !D->WaitingForVbus && !D->SessionRestart && D->InterruptUnmasked &&
            D->Core.State==MUSB_HOST_STATE_OPERATIONAL && (D->Core.PortStatus&MUSB_PORT_CONNECTION));
      if(UsbTestBoard.NowMs>=4000+3*USB_TC_IDLE_PROBE_MS) break;
    }
    CHECK(!UsbTestControllerFailed && !D->VbusWaits && !D->RouteHalts && !D->D0Failures);
    CHECK(UsbTestDiagValue(L"Stage",&Value) && (Value>>24)==UsbStageRunning);
    switch(Case) {
    case CaseLateGpio:
    case CaseSink:
      CHECK(D->Tc.State==UsbTcSourcing && UsbTestBoardSourcing() && D->Tc.PowerUps>=1 && !D->Tc.LastError);
      CHECK((UsbTestTcStageAtBoost>>24)==UsbTcMarkEnable);
      CHECK(UsbTestDiagValue(L"TcAttach",&Value) && Value==1);
      break;
    case CaseInherit:
      CHECK(D->Tc.State==UsbTcSourcing && !D->Tc.Adopted && UsbTestBoardSourcing() && !D->Tc.LastError);
      CHECK((UsbTestTcStageAtBoost>>24)==UsbTcMarkEnable && D->Tc.Attaches==1 && !D->Tc.Detaches);
      break;
    case CaseCharger:
      CHECK(D->Tc.State==UsbTcIdle && !(UsbTestBoard.Sc[3]&0x20) && UsbTestBoardVbus() && !D->Tc.Attaches);
      CHECK(!UsbTestTcStageAtBoost);
      break;
    case CaseAdopt:
      CHECK(D->Tc.State==UsbTcSourcing && D->Tc.Adopted && UsbTestBoardVbus() && !D->Tc.Probes);
      CHECK(UsbTestDiagValue(L"TcStage",&Value) && (Value>>24)==UsbTcMarkSourcing);
      CHECK(!UsbTestTcStageAtBoost);
      RemoveEntryList(&UsbTestSinkEndpoint.Link);
      break;
    default:
      CHECK(D->Tc.State==UsbTcIdle && !D->Tc.Adopted && !(UsbTestBoard.Sc[3]&0x20) &&
            UsbTestBoardSinkPresentation());
      break;
    }
    UsbTestStopPortInterrupt(WdfPowerDeviceD3Final);
    CHECK(UsbD0Exit(TEST_DEVICE,WdfPowerDeviceD3Final)==STATUS_SUCCESS);
    CHECK(D->Tc.State==UsbTcStopped && !(UsbTestBoard.Sc[3]&0x20) && UsbTestBoardSinkPresentation());
    CHECK(UsbTestDiagValue(L"TcStage",&Value) && (Value>>24)==UsbTcMarkStop);
    CHECK(UsbTestDiagValue(L"Stage",&Value) && (Value>>24)==UsbStageD0Off);
    UsbTestPnpRelease();
  }
}

/* A host whose board route is monitored (as a cold start leaves it) loses
 * its session while the route still supplies the port: the session is
 * restarted as stock does (musb_core.c:800-880), also without a role-switch
 * parent. The restart waits while the route is away. */
static VOID UsbTestMonitoredSessionRestart(VOID) {
  USB_CONTROLLER *D=&UsbTestController;
  ULONG Writes,Calls;
  UsbTestHostFirstAdopt(USB_HANDOFF_PATH_ID_LOW_HUB_POWER,FALSE);
  UsbTestRouteStatus=STATUS_SUCCESS;UsbTestRouteReply=1;
  D->RouteProbe=TRUE;
  UsbTestClock+=USB_TYPEC_POLL_US;UsbWork(TEST_WORKER);
  CHECK(UsbTestRouteCalls && !D->SessionRestart && !D->WaitingForVbus && !D->RouteHalts);
  Writes=UsbTestDevctlWrites;
  UsbTestRegisters[USB_DEVCTL_REGISTER]=0x04; // VBUS and SESSION are down.
  UsbTestClock+=USB_TYPEC_POLL_US;UsbWork(TEST_WORKER);
  CHECK(D->SessionRestart && D->WaitingForVbus && D->Core.State==MUSB_HOST_STATE_HALTED &&
        UsbTestDevctlWrites==Writes+1 && !D->RouteHalts && !UsbTestControllerFailed);
  UsbTestRegisters[USB_DEVCTL_REGISTER]=0x04; // Hardware dropped the re-armed SESSION.
  UsbTestRouteReply=0;
  for(ULONG I=0;I<4;I++) {UsbTestClock+=USB_SESSION_SETTLE_US;UsbWork(TEST_WORKER);}
  CHECK(D->SessionRestart && UsbTestDevctlWrites==Writes+1);
  // The route is asked at the probe rate, not on every worker pass.
  Calls=UsbTestRouteCalls;
  for(ULONG I=0;I<8;I++) {UsbTestClock+=1000;UsbWork(TEST_WORKER);}
  CHECK(UsbTestRouteCalls==Calls);
  UsbTestClock+=USB_TYPEC_POLL_US;UsbWork(TEST_WORKER);
  CHECK(UsbTestRouteCalls>Calls && D->SessionRestart && UsbTestDevctlWrites==Writes+1);
  UsbTestRouteReply=1;
  UsbTestClock+=USB_SESSION_SETTLE_US;UsbWork(TEST_WORKER);
  CHECK(D->SessionRestart && UsbTestDevctlWrites==Writes+2);
  UsbTestRegisters[USB_DEVCTL_REGISTER]=0x5d; // The shared 5 V rail recovered.
  UsbTestClock+=USB_TYPEC_POLL_US;UsbWork(TEST_WORKER);
  CHECK(D->Online && !D->WaitingForVbus && !D->SessionRestart && !UsbTestControllerFailed &&
        D->Core.State==MUSB_HOST_STATE_OPERATIONAL);
  UsbWork(TEST_WORKER);
  CHECK(D->InterruptUnmasked);
  UsbTestHostFirstFinish();
  UsbTestRouteStatus=STATUS_OBJECT_NAME_NOT_FOUND;UsbTestRouteReply=0;
}
/* A connector-gated route (Type-C only, its probes armed): the host halts on
 * VBUS loss, waits, and comes back when VBUS returns; each step is recorded. */
static VOID UsbTestRouteHaltReattach(VOID) {
  USB_CONTROLLER *D=&UsbTestController;
  ULONG Value=0,I;
  UsbTestHostFirstAdopt(USB_HANDOFF_PATH_TYPEC_ONLY,FALSE);
  UsbTestTypecStatus=STATUS_SUCCESS;UsbTestTypecSample=0x0105080c;
  D->TypecProbe=TRUE;D->TypecCc=2;
  UsbTestClock+=2*USB_TYPEC_POLL_US;UsbWork(TEST_WORKER);
  CHECK(UsbTestTypecCalls==1 && !D->WaitingForVbus && !D->RouteHalts);
  UsbTestTypecSample=0x01050808; // VBUS gone
  UsbTestClock+=2*USB_TYPEC_POLL_US;UsbWork(TEST_WORKER);
  CHECK(D->RouteHalts==1 && D->WaitingForVbus && D->Online && !UsbTestControllerFailed &&
        D->Core.State==MUSB_HOST_STATE_HALTED);
  CHECK(UsbTestDiagValue(L"RouteHalts",&Value) && Value==1);
  CHECK(UsbTestDiagValue(L"RouteHalt",&Value) && Value==(((ULONG)UsbSourceAbsent<<16)|(USB_HANDOFF_PATH_TYPEC_ONLY<<8)));
  CHECK(UsbTestDiagValue(L"VbusWait",&Value) && (Value>>24)==UsbVbusWaitRoute);
  CHECK(UsbTestDiagValue(L"VbusLost",&Value) && Value==1);
  CHECK(UsbTestDiagValue(L"Stage",&Value) && (Value>>24)==UsbStageVbusWait);
  for(I=0;I<4;I++) {UsbTestClock+=2*USB_TYPEC_POLL_US;UsbWork(TEST_WORKER);}
  CHECK(D->WaitingForVbus && D->Core.State==MUSB_HOST_STATE_HALTED);
  UsbTestTypecSample=0x0105080c; // back, same CC
  for(I=0;I<4 && D->WaitingForVbus;I++) {UsbTestClock+=2*USB_TYPEC_POLL_US;UsbWork(TEST_WORKER);}
  CHECK(!D->WaitingForVbus && D->Online && D->Core.State==MUSB_HOST_STATE_OPERATIONAL);
  CHECK(!UsbTestControllerFailed && !D->RestoreFailures && !D->D0Failures && D->RouteHalts==1);
  UsbWork(TEST_WORKER);UsbWork(TEST_WORKER);
  CHECK(D->InterruptUnmasked);
  UsbTestHostFirstFinish();
  UsbTestTypecStatus=STATUS_OBJECT_NAME_NOT_FOUND;UsbTestTypecSample=0;
}
static VOID UsbTestTypecSourceLatchedAlert(VOID) {
  USB_CONTROLLER *D=UsbTestTcSetup();
  ULONG Value=0;
  UsbTestDiagCount=0;
  UsbTestBoard.Tcpc[0x98]=0x20;UsbTestBoard.Tcpc[0x10]=0x01;
  UsbTcPowerUp(D);
  UsbTestTcRun(D,3*USB_TC_IDLE_PROBE_MS);
  CHECK(D->Tc.State==UsbTcIdle && D->Tc.PowerUps==1 && D->Tc.Probes>=2 && !D->Tc.LastError);
  CHECK(!UsbTestBoard.Tcpc[0x98] && !UsbTestBoard.Tcpc[0x10] && UsbTestBoardSinkPresentation());
  CHECK(UsbTestDiagValue(L"TcLast",&Value) && !Value);
  UsbTestBoard.Partner=BoardSink2;
  CHECK(UsbTestTcRunUntil(D,UsbTcSourcing,USB_TC_IDLE_PROBE_MS+1000) && UsbTestBoardSourcing());
  CHECK(D->Tc.Attaches==1 && UsbTestDiagValue(L"TcAttach",&Value) && Value==1);
  UsbTcPowerDown(D);
  CHECK(!UsbTestBoardVbus() && UsbTestBoardCharging() && UsbTestBoardSinkPresentation());
  UsbUnmap(D);
}
static VOID UsbTestConnectorPowerSwap(VOID) {
  USB_CONTROLLER *D=&UsbTestController;
  MTK_BATTERY_CHARGER *B=&UsbTestBat;
  MTK_TYPEC_ROLE_PORT_STATE Port={sizeof(Port)};
  const ULONG Request=0x1300C832U;
  const ULONG Caps=0x2601912CU;
  UsbTestInitController();
  UsbTestBoardReset();
  memset(D,0,sizeof(*D));memset(B,0,sizeof(*B));
  memset(&UsbTestCharger,0,sizeof(UsbTestCharger));
  UsbTestCharger.Present=UsbTestCharger.Real=TRUE;
  UsbTestAddActive=2;
  CHECK(UsbConnectorAdd(NULL,(PWDFDEVICE_INIT)(ULONG_PTR)0x400)==STATUS_SUCCESS&&
        UsbTestIdleAssignments==0);
  UsbTestTranslatedCount=UsbTestRawCount=0;
  UsbTestTcAddConnections(1,0);
  CHECK(UsbConnectorPrepare(TEST_DEVICE,TEST_RAW_RESOURCES,TEST_TRANSLATED_RESOURCES)==STATUS_SUCCESS);

  UsbTestTranslatedCount=UsbTestRawCount=0;
  UsbTestTcAddConnections(2,2);
  UsbTestTranslated[0].Type=CmResourceTypeNull;
  B->Device=TEST_DEVICE;
  MtkChargerCoreInitialize(&B->Core);
  CHECK(BatteryChargerPrepare(B,TEST_TRANSLATED_RESOURCES)==STATUS_SUCCESS);
  BatteryChargerStart(B);
  UsbTestBoard.Partner=BoardSink1;
  UsbTestBoard.PdAck=TRUE;
  CHECK(UsbConnectorD0Entry(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_SUCCESS);
  CHECK(UsbTestTcRunUntil(D,UsbTcSourcing,4000));
  UsbTestWaitPd(D,UsbPdSrcWaitRequest,300);
  UsbTestDockReceive(0,2,1,&Request,FALSE);
  UsbTestWaitPd(D,UsbPdSrcReady,100);
  CHECK(B->ClientAskedBoost && UsbTestBoard.Pin86 && UsbTestUcm.Powers==0);
  ULONGLONG Attachment=D->Tc.Token;

  CHECK(UsbConnectorSetPowerRole(TEST_UCM_CONNECTOR,UcmPowerRoleSink)==STATUS_SUCCESS);
  CHECK(UsbConnectorSetDataRole(TEST_UCM_CONNECTOR,UcmDataRoleDfp)==STATUS_DEVICE_BUSY);
  UsbTestWaitPd(D,UsbPdSendRoleSwap,200);
  CHECK((UsbTestBoard.PdTx[1]&0x1f)==10 && UsbTestBoard.Pin86 && UsbTestUcm.Powers==0);
  UsbTestDockReceive(1,4,0,NULL,FALSE);
  UsbTestTcTick(D);
  CHECK(UsbTestUcm.Powers==1 && UsbTestUcm.PowerSwapFailures==1 &&
        UsbTestUcm.PowerRole==UcmPowerRoleSource && UsbTestBoard.Pin86 &&
        D->Tc.Pd.Contract.Valid && !D->ConnectorSwap.Attachment);

  CHECK(UsbConnectorSetPowerRole(TEST_UCM_CONNECTOR,UcmPowerRoleSink)==STATUS_SUCCESS);
  UsbTestWaitPd(D,UsbPdSendRoleSwap,200);
  UsbTestDockReceive(2,3,0,NULL,FALSE);
  UsbTestTcTick(D);
  CHECK(UsbTestUcm.Powers==1 && UsbTestBoard.Pin86 && UsbPdPowerSwapInProgress(&D->Tc.Pd));
  CHECK(UsbTestRolePort.GetState(D,&Port)==STATUS_SUCCESS && Port.Role==MtkTypecRoleUnavailable);
  UsbTestTcRun(D,USB_PD_T_SRC_TRANSITION+UsbTestBoard.DischargeMs+12);
  CHECK(!UsbTestBoard.Pin86 && !B->ClientAskedBoost && D->Tc.Husb.Sink &&
        (UsbTestBoard.PdTx[1]&0x1f)==6 && UsbTestUcm.Powers==1);
  UsbTestDockReceive(3,6,0,NULL,TRUE);
  UsbTestTcTick(D);
  CHECK(UsbTestUcm.Powers==1 && UsbPdPowerSwapInProgress(&D->Tc.Pd));
  UsbTestBoard.Partner=BoardCharger1;
  UsbTestBoard.Sc[0x0b]=0x34;
  UsbTestBoard.Sc[0x11]=0x98;
  UsbTestBoard.ChargerRp=3;
  UsbTestTcTick(D);
  CHECK(UsbTestUcm.Powers==2 && UsbTestUcm.PowerSwapFailures==1 &&
        UsbTestUcm.PowerRole==UcmPowerRoleSink && D->Tc.Token==Attachment &&
        D->Tc.Pd.DataRole==USB_PD_ROLE_DFP && !UsbTestBoard.Pin86);
  UsbTestDockReceive(0,1,1,&Caps,TRUE);
  UsbTestWaitPd(D,UsbPdSnkSelectCap,100);
  UsbTestDockReceive(1,3,0,NULL,TRUE);
  UsbTestWaitPd(D,UsbPdSnkTransition,100);
  UsbTestDockReceive(2,6,0,NULL,TRUE);
  UsbTestWaitPd(D,UsbPdSnkReady,100);
  // BAT0 hears of the new contract once the port has been quiet.
  UsbTestTcQuiet(D);
  CHECK(B->Input.Kind==MtkChargerInputPdFixed && B->Input.VoltageMv==5000);
  CHECK(UsbTestRolePort.GetState(D,&Port)==STATUS_SUCCESS && Port.Role==MtkTypecRoleHost &&
        Port.HostPowerSample==MTK_USB_HOST_EXTERNAL_CC1);

  CHECK(UsbConnectorSetPowerRole(TEST_UCM_CONNECTOR,UcmPowerRoleSource)==STATUS_SUCCESS);
  UsbTestWaitPd(D,UsbPdSendRoleSwap,200);
  CHECK(UsbTestUcm.Powers==2 && !UsbTestBoard.Pin86 && (UsbTestBoard.PdTx[1]&0x1f)==10);
  UsbTestDockReceive(3,3,0,NULL,TRUE);
  UsbTestWaitPd(D,UsbPdPrsSnkWaitOff,100);
  CHECK(D->Charger.Supply.SinkSuspended && (B->Input.Flags&MTK_CHARGER_INPUT_SUSPEND_SINK) &&
        (UsbTestBoard.Sc[0]&0x80) && !UsbTestBoard.Pin86 &&
        UsbTestUcm.Powers==2 && !B->ClientAskedBoost);
  UsbTestDockReceive(4,6,0,NULL,TRUE);
  UsbTestWaitPd(D,UsbPdPrsSnkOn,100);
  UsbTestTcRun(D,20);
  CHECK(!UsbTestBoard.Pin86 && !B->ClientAskedBoost && UsbTestUcm.Powers==2 && D->Tc.Husb.Sink);
  UsbTestBoard.Partner=BoardSink1;
  UsbTestBoard.Sc[0x0b]=0;
  UsbTestBoard.Sc[0x11]=0;
  UsbTestWaitPd(D,UsbPdSrcStartup,280);
  CHECK(UsbTestUcm.Powers==3 && UsbTestUcm.PowerSwapFailures==1 &&
        UsbTestUcm.PowerRole==UcmPowerRoleSource && D->Tc.Token==Attachment &&
        D->Tc.Pd.DataRole==USB_PD_ROLE_DFP && UsbTestBoard.Pin86 && B->ClientAskedBoost);
  CHECK(UsbTestRolePort.GetState(D,&Port)==STATUS_SUCCESS && Port.Role==MtkTypecRoleHost &&
        (Port.HostPowerSample&USB_TYPEC_SAMPLE_MARKER_MASK)==USB_TYPEC_POWER_SAMPLE);

  /* Hibernation: firmware starts the TCPC and the charger again, so the
   * engine begins as PrepareHardware bound it, whatever the stop left. A D3
   * in S0 keeps the engine. */
  for(ULONG Hibernate=0;Hibernate<2;Hibernate++) {
    UsbTestPowerAction=Hibernate?PowerActionHibernate:PowerActionNone;
    CHECK(UsbConnectorD0Exit(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_SUCCESS &&
          D->HardwareLost==(BOOLEAN)Hibernate && !D->TcRunning);
    UsbTestPowerAction=PowerActionNone;
    D->Tc.State=UsbTcFaulted; // a stop that ran out of time (UsbTestTypecAfterHibernation)
    CHECK(UsbConnectorD0Entry(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_SUCCESS && !D->HardwareLost);
    CHECK(D->TcRunning && D->Tc.State==(Hibernate?UsbTcInit:UsbTcFaulted) &&
          D->Tc.Supply==&D->Charger.Supply && D->Tc.UrsData==1);
  }
  CHECK(UsbConnectorD0Exit(TEST_DEVICE,WdfPowerDeviceD3Final)==STATUS_SUCCESS);
  CHECK(UsbConnectorRelease(TEST_DEVICE,TEST_TRANSLATED_RESOURCES)==STATUS_SUCCESS);
  CHECK(!UsbTestUcm.Created && UsbTestUcm.Attaches==1 && UsbTestUcm.Detaches==1 &&
        !UsbTestBoard.Pin86 && !B->ClientBound && !B->Core.SinkIsolationOwned);
  CHECK(BatteryChargerStop(B)==STATUS_SUCCESS);
  ChgClose(&B->Pin[1]);ChgClose(&B->Pin[0]);ChgClose(&B->I2c);
}

/* BAT0 may leave D0 before the connector does (shutdown, hibernation). Its
 * stop turns the boost off and verifies it, and its answer to the connector's
 * own "off" says so (MtkChargerVbusReasonOwnerStop): the Type-C stop ends at
 * once instead of using up its budget (TcStopLate on the tablet). A refused
 * answer is recorded with the late stop. */
static VOID UsbTestProviderStopsFirst(VOID) {
  USB_CONTROLLER *D=&UsbTestController;
  MTK_BATTERY_CHARGER *B=&UsbTestBat;
  for(ULONG Refused=0;Refused<2;Refused++) {
    ULONG Value=0;
    UsbTestInitController();
    UsbTestBoardReset();
    memset(D,0,sizeof(*D));memset(B,0,sizeof(*B));
    memset(&UsbTestCharger,0,sizeof(UsbTestCharger));
    UsbTestCharger.Present=UsbTestCharger.Real=TRUE;
    UsbTestAddActive=2;UsbTestDiagCount=0;
    CHECK(UsbConnectorAdd(NULL,(PWDFDEVICE_INIT)(ULONG_PTR)0x400)==STATUS_SUCCESS&&
          UsbTestIdleAssignments==0);
    UsbTestTranslatedCount=UsbTestRawCount=0;
    UsbTestTcAddConnections(1,0);
    CHECK(UsbConnectorPrepare(TEST_DEVICE,TEST_RAW_RESOURCES,TEST_TRANSLATED_RESOURCES)==STATUS_SUCCESS);
    UsbTestTranslatedCount=UsbTestRawCount=0;
    UsbTestTcAddConnections(2,2);
    UsbTestTranslated[0].Type=CmResourceTypeNull;
    B->Device=TEST_DEVICE;
    MtkChargerCoreInitialize(&B->Core);
    CHECK(BatteryChargerPrepare(B,TEST_TRANSLATED_RESOURCES)==STATUS_SUCCESS);
    BatteryChargerStart(B);
    UsbTestBoard.Partner=BoardSink1;
    CHECK(UsbConnectorD0Entry(TEST_DEVICE,WdfPowerDeviceD3)==STATUS_SUCCESS);
    CHECK(UsbTestTcRunUntil(D,UsbTcSourcing,4000) && B->ClientAskedBoost && UsbTestBoard.Pin86);

    CHECK(BatteryChargerStop(B)==STATUS_SUCCESS && !UsbTestBoard.Pin86 && !(UsbTestBoard.Sc[3]&0x20));
    // Refused: the charger no longer shows the values the stop left.
    if(Refused) B->VbusReason=MtkChargerVbusReasonChargerReset;
    CHECK(UsbConnectorD0Exit(TEST_DEVICE,WdfPowerDeviceD3Final)==STATUS_SUCCESS && !D->TcRunning);
    if(!Refused) {
      CHECK(D->Tc.State==UsbTcStopped && !UsbTestDiagValue(L"TcStopLate",&Value));
    } else {
      CHECK(UsbTestDiagValue(L"TcStopLate",&Value) && Value==UsbTcFaulted);
      CHECK(UsbTestDiagValue(L"TcStopVbus",&Value) && Value==(ULONG)STATUS_DEVICE_NOT_READY);
      CHECK(UsbTestDiagValue(L"TcStopVbusAnswer",&Value) &&
            Value==(((ULONG)MtkChargerVbusOff<<8)|MtkChargerVbusReasonChargerReset));
    }
    CHECK(UsbConnectorRelease(TEST_DEVICE,TEST_TRANSLATED_RESOURCES)==STATUS_SUCCESS);
    CHECK(!UsbTestBoard.Pin86 && !UsbTestUcm.Created);
    ChgClose(&B->Pin[1]);ChgClose(&B->Pin[0]);ChgClose(&B->I2c);
  }
}

static VOID UsbTestLateBoostOwnership(VOID) {
  MTK_BATTERY_CHARGER *B=&UsbTestBat;
  MTK_CHARGER_CLIENT Client={sizeof(Client),&UsbTestController.Tc,UsbTcEvidence,UsbTcConfirm,NULL};
  MTK_BATTERY_CHARGER_STATE State;
  USHORT SystemMv;
  ULONGLONG Token;
  ULONG Writes,Pins;

  UsbTestInitController();
  UsbTestBoardReset();
  memset(B,0,sizeof(*B));
  UsbTestTranslatedCount=UsbTestRawCount=0;
  UsbTestTcAddConnections(2,2);
  UsbTestTranslated[0].Type=CmResourceTypeNull;
  B->Device=TEST_DEVICE;
  MtkChargerCoreInitialize(&B->Core);
  CHECK(BatteryChargerPrepare(B,TEST_TRANSLATED_RESOURCES)==STATUS_SUCCESS && B->OtgReady);

  UsbTestBoard.Sc[0x03]=0x2a;
  UsbTestBoard.Sc[0x0b]=0xe0;
  UsbTestBoard.Pin48=UsbTestBoard.Pin86=1;
  UsbTestBoard.FailMotp=1;
  BatteryChargerStart(B);
  CHECK(B->Otg.State==MtkSc8989xOtgStateIdle && !UsbTestBoard.FailMotp);
  CHECK(ChgBind(B,&Client,&Token)==STATUS_SUCCESS && Token);
  Writes=UsbTestBoard.ChargerWrites;
  Pins=UsbTestBoard.PinWrites;

  UsbTestBoard.FailMotp=1;
  (void)BatteryChargerPoll(B,NULL,&State,&SystemMv);
  CHECK(B->LastResult==MtkChargerCoreBoostUnowned && B->Otg.State==MtkSc8989xOtgStateIdle);
  CHECK(State==MtkBatteryChargerUnknown && UsbTestBoard.ChargerWrites==Writes && UsbTestBoard.PinWrites==Pins);

  MTK_CHARGER_INPUT Suspend={0};
  Suspend.Size=sizeof(Suspend);
  Suspend.Kind=MtkChargerInputNone;
  Suspend.Flags=MTK_CHARGER_INPUT_SUSPEND_SINK;
  CHECK(ChgReportInput(B,Token,&Suspend)==STATUS_DEVICE_NOT_READY);
  CHECK(UsbTestBoard.ChargerWrites==Writes && !B->Core.SinkIsolationOwned);

  UsbTestBoard.Sc[0x03]=0x0a;
  CHECK(ChgSetVbusSource(B,Token,FALSE,0,NULL)==STATUS_DEVICE_NOT_READY);
  UsbTestBoard.Sc[0x0b]=0;
  CHECK(ChgSetVbusSource(B,Token,FALSE,0,NULL)==STATUS_DEVICE_NOT_READY);
  CHECK(UsbTestBoard.ChargerWrites==Writes && UsbTestBoard.PinWrites==Pins);

  UsbTestBoard.Sc[0x03]=0x2a;
  UsbTestBoard.Sc[0x0b]=0xe0;
  (void)BatteryChargerPoll(B,NULL,&State,&SystemMv);
  CHECK(MtkSc8989xOtgIsOutputEnabled(&B->Otg) && B->VbusState==MtkChargerVbusAdopted);
  CHECK(UsbTestBoard.ChargerWrites==Writes && UsbTestBoard.PinWrites==Pins);
  (void)BatteryChargerPoll(B,NULL,&State,&SystemMv);
  CHECK(State==MtkBatteryChargerOffline && B->Core.State==MtkChargerCoreBoosting);
  CHECK(UsbTestBoard.ChargerWrites==Writes && UsbTestBoard.PinWrites==Pins);

  CHECK(ChgSetVbusSource(B,Token,FALSE,0,NULL)==STATUS_SUCCESS && B->VbusState==MtkChargerVbusOff);
  CHECK(UsbTestBoard.Pin48==0 && UsbTestBoard.Pin86==0 && (UsbTestBoard.Sc[0x03]&0x30)==0x10);

  /* A source whose OTG_CONFIG the charger cleared is given up. */
  UsbTestBoard.Sc[0x03]=0x2a;
  UsbTestBoard.Sc[0x0b]=0xe0;
  UsbTestBoard.Pin48=UsbTestBoard.Pin86=1;
  (void)BatteryChargerPoll(B,NULL,&State,&SystemMv);
  CHECK(B->VbusState==MtkChargerVbusAdopted);
  UsbTestBoard.Sc[0x03]=0x0a;
  (void)BatteryChargerPoll(B,NULL,&State,&SystemMv);
  CHECK(B->VbusState==MtkChargerVbusOff && B->VbusReason==MtkChargerVbusReasonChargerReset);
  CHECK(!UsbTestBoard.Pin86 && !(UsbTestBoard.Sc[0x03]&0x20));

  CHECK(ChgUnbind(B,Token,0)==STATUS_SUCCESS);
  CHECK(BatteryChargerStop(B)==STATUS_SUCCESS);
  ChgClose(&B->Pin[1]);ChgClose(&B->Pin[0]);ChgClose(&B->I2c);
}

/* Link a separate entry for the cross-driver tests. Both PE harnesses run
 * with the normal instruction and time limits. */
int TestChargerPair(void) {
  UsbTestFailure=UsbTestChecks=0;UsbTestInstallMocks();
  UsbTestChargerOwner();
  UsbTestLateBoostOwnership();
  UsbTestBatteryAndUsb(FALSE,FALSE);
  UsbTestBatteryAndUsb(TRUE,FALSE);
  UsbTestBatteryAndUsb(FALSE,TRUE);
  UsbTestConnectorPowerSwap();
  UsbTestProviderStopsFirst();
  CHECK(!UsbTestGpioList && UsbTestChecks>100);
  return (int)UsbTestFailure;
}

int TestMain(void) {
  UsbTestFailure=UsbTestChecks=0;UsbTestInstallMocks();
  CHECK(UsbIsochronousTestMain()==0);
  CHECK(UsbIsoSofTestMain()==0);
  {
    UCHAR Storage[sizeof(ACPI_METHOD_ARGUMENT)+sizeof(ULONGLONG)]={0};
    PACPI_METHOD_ARGUMENT A=(PACPI_METHOD_ARGUMENT)Storage;
    ULONG Small=0x89abcdef,Parsed;ULONGLONG Wide=MAXULONG;
    A->Type=ACPI_METHOD_ARGUMENT_INTEGER;A->DataLength=sizeof(Small);for(ULONG J=0;J<sizeof(Small);++J)A->Data[J]=((const UCHAR *)&Small)[J];
    CHECK(UsbFirmwareInteger32(A,&Parsed)&&Parsed==Small);
    A->DataLength=sizeof(Wide);for(ULONG J=0;J<sizeof(Wide);++J)A->Data[J]=((const UCHAR *)&Wide)[J];
    CHECK(UsbFirmwareInteger32(A,&Parsed)&&Parsed==MAXULONG);
    Wide=(ULONGLONG)MAXULONG+1;for(ULONG J=0;J<sizeof(Wide);++J)A->Data[J]=((const UCHAR *)&Wide)[J];
    CHECK(!UsbFirmwareInteger32(A,&Parsed));A->DataLength=6;CHECK(!UsbFirmwareInteger32(A,&Parsed));
    A->Type=ACPI_METHOD_ARGUMENT_BUFFER;A->DataLength=sizeof(Small);CHECK(!UsbFirmwareInteger32(A,&Parsed));
  }
  UsbTestAddAndInterface();
  UsbTestUrsHost();
  UsbTestAccessoryInterface();
  UsbTestHostIoctls();
  UsbTestDeviceEnumeration();
  UsbTestAddressAndConfigure();
  UsbTestEnableRejectsUnavailableEndpoint();
  UsbTestInlineQueueStartDisableAndD0Exit();
  UsbTestControllerResetKeepsActiveStartForLaterDrain();
  UsbTestRetainedControllerReset();
  UsbTestCompletionDpcBound();
  UsbTestD0ExitDrainsDelayedCompletionTimer();
  UsbTestPowerDownWaitsForReset();
  UsbTestResetDeviceAdmissionAndState();
  UsbTestCleanupBeforeLockCreate();
  UsbTestDisableRejectsWrongEndpoint();
  UsbTestDisableWaitsForInflight();
  UsbTestRootHubAndPortZero();
  UsbTestRootRepeatedChange();
  UsbTestActualMusbHostCoreBulkOut();
  UsbTestIsoDataPath();
  UsbTestIsoSofInterrupt();
  UsbTestFastIsoPath(FALSE,FALSE,8,8);
  UsbTestFastIsoPath(TRUE,FALSE,8,8);
  UsbTestFastIsoPath(FALSE,TRUE,8,8);
  UsbTestFastIsoPath(FALSE,FALSE,0x0c00,2048);
  UsbTestFastIsoContinuity(8,8);
  UsbTestFastIsoContinuity(0x1400,3072);
  UsbTestIsoLeaseRetire();
  UsbTestEndpointDescriptorRouteAndMdl();
  UsbTestNakRetryAndCancel();
  UsbTestInterruptOutTimeoutAndBulkZlp();
  UsbTestBulkSlices();
  UsbTestColdFailureRetainsCleanupClock();
  UsbTestColdPhyModeFailureAfterPowerOn();
  UsbTestColdHaltFailureStillClosesTcpc();
  UsbTestPurgeAbortFence();
  UsbTestHandoffPowerPathValidation();
  UsbTestD0CoreFailureClosesAdmission();
  UsbTestResourcesAndD0Gate();
  UsbTestFrameAdmission();
  UsbTestDemandTimer();
  UsbTestWorkSerialization();
  UsbTestPhyResourcesAndState();
  UsbTestRetainedPower();
  UsbTestRetainedVbusLoss();
  UsbTestTypecVbusGate();
  UsbTestHibernateResume();
  UsbTestD0ExitNeverFails();
  UsbTestHibernateWithoutHost();
  UsbTestTypecVbusRecovery();
  UsbTestLiveTypecLoss();
  UsbTestVconnSample();
  UsbTestBoardRouteLoss();
  UsbTestLostRetainedSession();
  UsbTestLostSessionWithDelayedVbus();
  UsbTestPendingSessionD3Resume();
  UsbTestResetRestoresSession();
  UsbTestNativeTcpcAdmission();
  UsbTestFirstD0VbusSettles();
  UsbTestNativeTcpcDetachAndResume();
  UsbTestAttachedRouteReadFailure();
  UsbTestPortInterruptLifecycle();
  UsbTestStartMaskFailure();
  UsbTestIsrBounds();
  UsbTestRootPortSleep(TRUE);
  UsbTestRootPortSleep(FALSE);
  UsbTestRetainedGateRecovery();
  UsbTestRetainedHostMode();
  UsbTestRetainedPhyTuning();
  UsbTestControlFlags();
  UsbTestOtgFirstPogoHotplug();
  UsbTestTypecHandoffWithI2cStarting();
  UsbTestPogoFirstOtgHotplug();
  // USB0 has only the TCPC. An unavailable Type-C bus must not gate the hub.
  UsbTestHostFirstAdopt(USB_HANDOFF_PATH_ID_LOW_HUB_POWER,TRUE);
  UsbTestHostFirstIgnoresSideband();
  UsbTestHostFirstD3Cycle();
  UsbTestHostFirstIgnoresSideband();
  UsbTestHostFirstFinish();
  UsbTestPipeCore();
  UsbTestPipeScheduling();
  UsbTestPipeQuiesceAndExhaustion();
  UsbTestControlBesideOthers();
  UsbTestControlTimeouts();
  UsbTestControlEndings();
  UsbTestControlOrder();
  UsbTestControlData();UsbTestEndpointResets();
  UsbTestCoreLockOwners();
  UsbTestTypecSourceResources();
  UsbTestGpioProvider();
  UsbTestTypecAfterHibernation();
  UsbTestTypecSourceHotplug();
  UsbTestTypecSourceLateRd();
  UsbTestTypecSourceInherited();
  UsbTestTypecSourceFaults();
  UsbTestTypecSourceLatchedAlert();
  UsbTestHostWithTypecSource();
  UsbTestMonitoredSessionRestart();
  UsbTestRouteHaltReattach();
  UsbTestDiagRecords();
  CHECK(!UsbTestGpioList);
  CHECK(UsbTestKeyOpens==UsbTestKeyCloses);
  CHECK(UsbTestChecks>100);
  return (int)UsbTestFailure;
}
