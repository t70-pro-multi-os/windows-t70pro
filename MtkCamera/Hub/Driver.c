/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* MtkCameraHub: owner of the MT6789 camera SoC block on CAMS.
 *
 * The hub maps the camera blocks, takes the CAM power lease from SPM0, opens
 * the sensor I2C targets and the slot GPIO lines, probes the sensor slots
 * and keeps a ring of raw frame buffers. The capture driver on each camera
 * device reaches it through GUID_MTK_CAMERA_HUB_INTERFACE_V1 (CameraHub.h).
 *
 * _CRS contract (order within each kind):
 *   Memory32Fixed  camsys, larb13, SENINF, sub-common, CSI PHY, CAMSV2..4
 *                  (matched by base address)
 *   Interrupt      CAMSV2
 *   I2cSerialBusV2 rear 0x36, rear 0x10, front 0x21, front 0x36, front 0x10
 *   Optional I2C8 lens connections 0x0c and 0x0e follow the five sensors.
 *   HANA67AF appends I2C2 0x40 and 0x21 for the auxiliary sensor.
 *   GpioIo         AVDD, DVDD, DOVDD, AFVDD, rear PDN, rear RST, front PDN,
 *                  front RST, flash enable; then aux PDN, RST, AVDD, DVDD.
 *   MsftFunctionConfig  rear MCLK pin, front MCLK pin; then auxiliary MCLK.
 */
#include <ntddk.h>
#define T70_TRACE_DRIVER "MtkCameraHub"
#include "../../Tools/T70DriverTrace.h"
#include <wdf.h>
#include <reshub.h>
#include <spb.h>
#include <gpio.h>
#include <acpiioct.h>
#include "CameraHub.h"
#include "CameraHubCore.h"
#include "../../MtkSpm/CamPowerInterface.h"
#include "HubDiag.h"
#include "../../Tools/T70Delay.h"
#if defined(MTK_CAMERA_NATIVE_ISP)
#include "CameraDma.h"
#include "../CameraMainIsp.h"
#include "../CameraMainPower.h"
#endif

#define HUB_SENSOR_I2C 5u
#define HUB_LENS_I2C 7u
#define HUB_I2C 9u
#define HUB_DW9714 0x0cu
#define HUB_CN3969 0x0eu
#define HUB_BASE_GPIO MtkHubLineAuxPdn
#define HUB_GPIO MtkHubLines
#define HUB_BASE_FUNCTION MTK_CAMERA_SLOT_AUX_REAR
#define HUB_FUNCTION MTK_CAMERA_SLOTS
#define HUB_BUFFERS 5u
#define HUB_DMA_POOL_BYTES 0x01000000u
#define HUB_DRAM_START 0x40000000u
#define HUB_DMA_LIMIT UINT64_C(0x100000000)
#define HUB_DMA_RESOURCE_BYTES 14u
#define HUB_MEMORY32_FIXED_BYTES 12u
#define HUB_EXTENDED_INTERRUPT_BYTES 9u
#define HUB_MAIN_ISP_CIRS_WINDOWS 8u
#define HUB_MAIN_ISP_WINDOWS 9u
#define HUB_MAIN_ISP_INTERRUPTS 2u
#define HUB_MAIN_ISP_FIFO 32u
#define HUB_MAIN_ISP_RESOURCE_BYTES \
  (HUB_MAIN_ISP_CIRS_WINDOWS * HUB_MEMORY32_FIXED_BYTES + \
   HUB_MAIN_ISP_INTERRUPTS * HUB_EXTENDED_INTERRUPT_BYTES + 2u)
#define HUB_FLASH_MAX_MS 1000u
#define HUB_TARGET_TIMEOUT_MS 50

static const uint8_t HubI2cSlot[HUB_I2C] = {0, 0, 1, 1, 1, 0, 0, MTK_CAMERA_SLOT_AUX_REAR, MTK_CAMERA_SLOT_AUX_REAR};
static const uint8_t HubI2cAddress[HUB_I2C] = {0x36, 0x10, 0x21, 0x36, 0x10, HUB_DW9714, HUB_CN3969, 0x40, 0x21};

#define HUB_DMA_IRQ_CAPACITY 32u

typedef enum {
  HubDmaTimelineOk,
  HubDmaTimelineOverflow,
  HubDmaTimelineUnstable,
  HubDmaTimelineInterruptFailed,
  HubDmaTimelineArmFailed
} HUB_DMA_TIMELINE_FAULT;

enum { HubOutputClean, HubOutputFrameError, HubOutputProgressLost };

struct _HUB_DEVICE;
typedef struct { struct _HUB_DEVICE *Device; ULONG Engine; } HUB_SOC_CONTEXT;
typedef HUB_SOC_CONTEXT HUB_MAIN_CONTEXT;
struct _MTK_CAMERA_CLIENT {
  struct _HUB_DEVICE *Device;
  ULONG Slot;
  BOOLEAN Open;
  MTK_CAMERA_FRAME_READY *Ready;
  PVOID ReadyContext;
};

typedef struct _HUB_DEVICE {
  WDFDEVICE Device;
  WDFINTERRUPT Interrupt;
  WDFDPC FrameDpc;
  WDFWAITLOCK Control;
  KSPIN_LOCK RingLock;
  KIRQL RingIrql;
  KEVENT FrameEvent;
  PVOID Map[MtkCamRegions];
  MTK_CAMSV Camsv;
  /* Assigned only on the paired native profile. Prepared at PASSIVE_LEVEL,
   * consumed by the native engine only after its power domain is on. */
  PVOID MainIspMap[HUB_MAIN_ISP_WINDOWS];
  ULONG MainIspGsiv[HUB_MAIN_ISP_INTERRUPTS];
  ULONG MainIspVector[HUB_MAIN_ISP_INTERRUPTS];
  ULONG MainIspWindowMask, MainIspInterruptMask;
  BOOLEAN MainIspSeen, MainIspAssigned, MainIspMapped;
#if defined(MTK_CAMERA_NATIVE_ISP)
  WDFINTERRUPT MainInterrupt[HUB_MAIN_ISP_INTERRUPTS];
  WDFDPC MainDpc[HUB_MAIN_ISP_INTERRUPTS];
  PCM_PARTIAL_RESOURCE_DESCRIPTOR MainIrqRaw[HUB_MAIN_ISP_INTERRUPTS];
  PCM_PARTIAL_RESOURCE_DESCRIPTOR MainIrqTranslated[HUB_MAIN_ISP_INTERRUPTS];
  volatile LONG MainIrqLive[HUB_MAIN_ISP_INTERRUPTS];
  volatile LONG MainIrqHead[HUB_MAIN_ISP_INTERRUPTS], MainIrqTail[HUB_MAIN_ISP_INTERRUPTS];
  volatile LONG MainIrqDrain[HUB_MAIN_ISP_INTERRUPTS], MainIrqFault[HUB_MAIN_ISP_INTERRUPTS];
  struct {
    MTK_CAM_MAIN_PROGRESS Progress;
    LONGLONG Time;
  } MainIrqEvents[HUB_MAIN_ISP_INTERRUPTS][HUB_MAIN_ISP_FIFO];
  KEVENT MainFrameEvent[HUB_MAIN_ISP_INTERRUPTS];
  volatile LONG MainActiveSlot[HUB_MAIN_ISP_INTERRUPTS];
  volatile LONG MainOutputFault[HUB_MAIN_ISP_INTERRUPTS];
  volatile LONG MainIsrCalls[HUB_MAIN_ISP_INTERRUPTS], MainDpcCalls[HUB_MAIN_ISP_INTERRUPTS];
  ULONGLONG MainSequenceBase[HUB_MAIN_ISP_INTERRUPTS];
  BOOLEAN MainRestarted[HUB_MAIN_ISP_INTERRUPTS];
  MTK_CAMERA_DMA MainDma;
  BOOLEAN MainDmaOpened, MainDmaAcquired, MainQuarantined;
  BOOLEAN MainNativeReady[HUB_MAIN_ISP_INTERRUPTS];
  BOOLEAN MainInterruptsConnected;
  MTK_CAMERA_DMA_BUFFER MainFrameDma[HUB_MAIN_ISP_INTERRUPTS][MTK_HUB_BUFFERS_MAX];
  MTK_CAMERA_DMA_BUFFER MainCqShadowDma[HUB_MAIN_ISP_INTERRUPTS];
  MTK_CAMERA_DMA_BUFFER MainCqEntriesDma[HUB_MAIN_ISP_INTERRUPTS];
  PUCHAR MainBufferVa[HUB_MAIN_ISP_INTERRUPTS][MTK_HUB_BUFFERS_MAX];
  ULONG MainBufferCount[HUB_MAIN_ISP_INTERRUPTS], MainBufferBytes[HUB_MAIN_ISP_INTERRUPTS];
#endif
  ULONGLONG I2cId[HUB_I2C], GpioId[HUB_GPIO], FunctionId[HUB_FUNCTION];
  WDFIOTARGET I2c[HUB_I2C], Gpio[HUB_GPIO], Function[HUB_FUNCTION];
  ULONG MemoryCount, I2cCount, GpioCount, FunctionCount;
  WDFIOTARGET SpmTarget;
  MTK_CAM_POWER_INTERFACE Spm;
#if defined(MTK_CAMERA_NATIVE_ISP)
  HUB_MAIN_CONTEXT MainContext[HUB_MAIN_ISP_INTERRUPTS];
  MTK_CAM_POWER_INTERFACE_V2 SpmV2;
  BOOLEAN SpmV2Queried;
#endif
  BOOLEAN SpmQueried, LeaseHeld;
  ULONGLONG Token;
  MTK_HUB Hub;
  /* Native CAM A/B keep independent core state. Hub remains the legacy CAMSV
   * instance and native A/rear instance for ABI and diagnostic continuity. */
  MTK_HUB HubB;
  HUB_SOC_CONTEXT SocContext[2];
  BOOLEAN CoreReady;
  BOOLEAN MainLinked;
  /* Rear lens state belongs to one powered stream, under Control. */
  UCHAR Lens;
  BOOLEAN LensMoved;
  ULONG FocusPosition, FocusBest, FocusScore, FocusWait;
  BOOLEAN FocusDone, FocusFailed;
  ULONG FocusDropFrames, FocusReference, FocusFloor, FocusHome, FocusCooldown;
  PUCHAR BufferVa[MTK_HUB_BUFFERS_MAX];
  PHYSICAL_ADDRESS BufferPa[MTK_HUB_BUFFERS_MAX];
  ULONG BufferCount, BufferBytes;
  BOOLEAN BuffersReserved;  /* Prepared once for all probed modes, until release. */
  BOOLEAN BuffersFromFirmware;
  PUCHAR DmaPool;
  ULONG DmaPoolBase;
  struct _MTK_CAMERA_CLIENT Clients[MTK_CAMERA_SLOTS];
  volatile LONG InterfaceRefs;
  /* KMDF serializes this exclusive ISR. Publish full records to one DPC
   * consumer. Unsigned distance in this power-of-two queue survives wrap. */
  MTK_HUB_DMA_EVENT IrqEvents[HUB_DMA_IRQ_CAPACITY];
  volatile LONG IrqHead, IrqTail;
  volatile LONG IrqDrain;
  volatile LONG IrqFault;
  LONG LastIrqFault;       /* saved by the passive fence, under Control */
  volatile LONG IsrCalls, DpcCalls;
  volatile LONG OutputFault;    /* IMGO error since last successful frame */
  ULONGLONG SequenceBase;       /* preserve numbering across a pipeline restart */
  BOOLEAN Restarted;           /* at most one recovery per active stream */
  volatile LONG ActiveSlot;  /* for the DPC: streaming slot or -1 */
  WDFTIMER FlashTimer;
  WDFWORKITEM FlashWork;
  BOOLEAN FlashTimed;
  /* Number of the current timed flash pulse (changed under Control), and
   * the number of the pulse whose timeout fired (set by the timer
   * callback). */
  volatile LONG FlashPulse, FlashExpired;
  BOOLEAN InD0, Prepared;
  ULONG StreamedSlots, StartingSlotBit;
  /* The framework has the interrupt connected: from the post-enable D0
   * callback to the end of the pre-disable one. Under Control. */
  BOOLEAN IrqLive;
  ULONG CacheLine;
  ULONG InterruptVector, InterruptFlags;
  NTSTATUS LeaseStatus;
  uint32_t Acquired, Starts, StartFailures, Stops, FlashOns, Opens, Closes;
  MTK_CAMERA_HUB_DIAG_RECORD Diag;
} HUB_DEVICE;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(HUB_DEVICE, HubDevice)

/* Slot ownership is explicit at every entry point: A owns rear and AUX,
 * while a linked native B owns front. The old unpaired CAMSV layout keeps
 * every slot on the original instance. */
static MTK_HUB *HubForSlot(HUB_DEVICE *D, ULONG Slot) {
  return D->MainLinked && Slot == MTK_CAMERA_SLOT_FRONT ? &D->HubB : &D->Hub;
}

static ULONG HubEngineForSlot(HUB_DEVICE *D, ULONG Slot) {
  return HubForSlot(D, Slot) == &D->HubB ? MtkCamMainB : MtkCamMainA;
}

typedef struct {
  ULONG Base, Length;
} HUB_MAIN_ISP_WINDOW;

/* The first eight entries are the CIRS template, in descriptor order. The
 * final common1 window is assigned only by the paired native profile. */
static const HUB_MAIN_ISP_WINDOW HubMainIspWindow[HUB_MAIN_ISP_WINDOWS] = {
  {0x1A030000u, 0x8000u}, {0x1A038000u, 0x8000u}, {0x1A04F000u, 0x1000u}, {0x1A00F000u, 0x1000u},
  {0x1A050000u, 0x8000u}, {0x1A058000u, 0x8000u}, {0x1A06F000u, 0x1000u}, {0x1A010000u, 0x1000u},
  {0x1A00C000u, 0x1000u}
};
static const ULONG HubMainIspGsiv[HUB_MAIN_ISP_INTERRUPTS] = {384u, 385u};

DRIVER_INITIALIZE DriverEntry;
static EVT_WDF_DRIVER_DEVICE_ADD HubDeviceAdd;
static EVT_WDF_DEVICE_PREPARE_HARDWARE HubPrepareHardware;
static EVT_WDF_DEVICE_RELEASE_HARDWARE HubReleaseHardware;
static EVT_WDF_DEVICE_D0_ENTRY_POST_INTERRUPTS_ENABLED HubD0Ready;
static EVT_WDF_DEVICE_D0_EXIT_PRE_INTERRUPTS_DISABLED HubD0Stopping;
static EVT_WDF_DEVICE_QUERY_REMOVE HubQueryRemove;
static EVT_WDF_INTERRUPT_ISR HubIsr;
static EVT_WDF_DPC HubDpc;
static EVT_WDF_INTERRUPT_SYNCHRONIZE HubFenceSync;
static EVT_WDF_TIMER HubFlashTimer;
static EVT_WDF_WORKITEM HubFlashWork;
static EVT_WDF_IO_TARGET_QUERY_REMOVE HubSpmQueryRemove;

static const WCHAR HubDiagValueName[] = L"MtkCameraHubDiag";
static const WCHAR HubRegistersValueName[] = L"MtkCameraHubRegisters";
static const WCHAR HubDmaFaultValueName[] = L"MtkCameraHubDmaFault";
typedef struct {
  uint32_t Version, Size, Slot, MsSinceBoot, Starts;
  MTK_CAM_DMA_FAULT Attempts[2];  /* original attempt first */
} HUB_DMA_FAULT_RECORD;
_Static_assert(sizeof(HUB_DMA_FAULT_RECORD) == 76, "first DMA fault record");

/* ---- Time and cache ------------------------------------------------------ */

static uint32_t HubNowMs(void) {
  ULONGLONG Ticks = KeQueryInterruptTime();
  return (uint32_t)(Ticks / 10000ULL);
}

static ULONG HubCacheLine(void) {
#if defined(_WIN32) && defined(_M_ARM64)
  ULONGLONG Ctr;
  __asm__ volatile("mrs %0, ctr_el0" : "=r"(Ctr));
  return 4UL << ((Ctr >> 16) & 0xF);
#else
  /* The host harness has no ARM64 CTR_EL0; 64 bytes covers the emulated DMA. */
  return 64u;
#endif
}

/* Clean and invalidate to the point of coherency: the camera DMA does not
 * snoop the CPU caches. */
static VOID HubCacheMaintain(HUB_DEVICE *D, PVOID Address, ULONG Bytes) {
  ULONG_PTR Line = D->CacheLine ? D->CacheLine : 64;
  ULONG_PTR P = (ULONG_PTR)Address & ~(Line - 1), End = (ULONG_PTR)Address + Bytes;
  for (; P < End; P += Line) __asm__ volatile("dc civac, %0" : : "r"(P) : "memory");
  __asm__ volatile("dsb sy" : : : "memory");
}

/* ---- Diagnostic record (PASSIVE_LEVEL) ------------------------------------ */

static VOID HubDiagEvent(HUB_DEVICE *D, UCHAR Kind, UCHAR Slot, UCHAR Detail, NTSTATUS Status, uint32_t Value) {
  MTK_CAMERA_HUB_DIAG_EVENT *E = &D->Diag.Events[D->Diag.EventCount % MTK_CAMERA_HUB_DIAG_EVENTS];
  const MTK_HUB *Hub = Slot < MTK_CAMERA_SLOTS ? HubForSlot(D, Slot) : &D->Hub;
  E->Ms = HubNowMs();
  E->Kind = Kind;
  E->Slot = Slot;
  E->Stage = Hub->Stage;
  E->Detail = Detail;
  E->Status = (uint32_t)Status;
  E->Value = Value;
  ++D->Diag.EventCount;
}

static VOID HubDiagStage(HUB_DEVICE *D, ULONG Stage) {
  D->Diag.StageMask |= 1UL << Stage;
  D->Diag.StageNow = Stage;
}

static VOID HubDiagFail(HUB_DEVICE *D, ULONG Stage, NTSTATUS Status) {
  D->Diag.FailStage = Stage;
  D->Diag.FailStatus = (uint32_t)Status;
}

static uint32_t HubRoute(const MTK_CAM_ROUTE *R, uint8_t Found) {
  return (uint32_t)R->Port | ((uint32_t)R->Lanes << 16) | ((uint32_t)Found << 24);
}

static VOID HubDiagSlot(const MTK_HUB *H, ULONG I, MTK_CAMERA_HUB_DIAG_SLOT *Slot) {
  const MTK_SENSOR *S = &H->Sensor[I];
  Slot->Probe = (uint32_t)H->Present[I] | ((uint32_t)H->ProbeStatus[I] << 8) |
                ((uint32_t)S->Address << 16) | ((uint32_t)(S->Desc ? S->Desc->Bayer : 0xFF) << 24);
  Slot->SensorId = S->Desc ? S->Desc->Id : 0;
  Slot->ProbedId[0] = S->ProbedIds[0];
  Slot->ProbedId[1] = S->ProbedIds[1];
  Slot->Failed = (uint32_t)S->FailedStep | ((uint32_t)S->FailedStatus << 8) | ((uint32_t)S->FailedRegister << 16);
  Slot->Size = S->Desc ? (S->Desc->Width | (S->Desc->Height << 16)) : 0;
  Slot->Route = HubRoute(&H->Route[I], H->RouteFound[I]);
  Slot->Reserved = S->Desc ? S->Desc->CsiDataType : 0;
}

/* Registry values remain readable in memory. Leave disk persistence to
 * the registry lazy writer so an error cannot hold the camera control lock
 * while the SYSTEM hive waits on storage. */
static NTSTATUS HubSetValue(HUB_DEVICE *D, PCWSTR Name, PVOID Data, ULONG Bytes) {
  PDEVICE_OBJECT Pdo = WdfDeviceWdmGetPhysicalDevice(D->Device);
  UNICODE_STRING Value;
  HANDLE Key = NULL;
  NTSTATUS Status;
  if (Pdo == NULL) return STATUS_NO_SUCH_DEVICE;
  RtlInitUnicodeString(&Value, Name);
  Status = IoOpenDeviceRegistryKey(Pdo, PLUGPLAY_REGKEY_DEVICE, KEY_SET_VALUE, &Key);
  if (!NT_SUCCESS(Status)) return Status;
  Status = ZwSetValueKey(Key, &Value, 0, REG_BINARY, Data, Bytes);
  ZwClose(Key);
  return Status;
}

static VOID HubDiagWrite(HUB_DEVICE *D, ULONG Reason) {
  MTK_CAMERA_HUB_DIAG_RECORD *R = &D->Diag;
  const MTK_HUB *H = &D->Hub;
  ULONG I;

  if (KeGetCurrentIrql() != PASSIVE_LEVEL) return;
#if defined(MTK_CAMERA_NATIVE_ISP)
  if (D->MainIspAssigned && D->Hub.Active < 0 && D->HubB.Active >= 0) H = &D->HubB;
#endif
  R->Magic = MTK_CAMERA_HUB_DIAG_MAGIC;
  R->Version = MTK_CAMERA_HUB_DIAG_VERSION;
  R->Size = (uint32_t)sizeof(*R);
  ++R->Sequence;
  R->Reason = Reason;
  R->Flags = (D->Prepared ? MTK_CAMERA_HUB_DIAG_PREPARED : 0U) |
             (D->InD0 ? MTK_CAMERA_HUB_DIAG_IN_D0 : 0U) |
             (D->LeaseHeld ? MTK_CAMERA_HUB_DIAG_LEASE : 0U) |
             (H->Active >= 0 ? MTK_CAMERA_HUB_DIAG_STREAMING : 0U) |
             (D->Hub.Lines[MtkHubLineFlash] ? MTK_CAMERA_HUB_DIAG_FLASH : 0U) |
             (D->FlashTimed ? MTK_CAMERA_HUB_DIAG_FLASH_TIMER : 0U) |
             (D->Clients[0].Open ? MTK_CAMERA_HUB_DIAG_REAR_OPEN : 0U) |
             (D->Clients[1].Open ? MTK_CAMERA_HUB_DIAG_FRONT_OPEN : 0U) |
             (D->StreamedSlots ? MTK_CAMERA_HUB_DIAG_STREAMED : 0U) |
             (D->I2cCount == HUB_I2C ? MTK_CAMERA_HUB_DIAG_AUX_LAYOUT : 0U) |
             (D->Clients[MTK_CAMERA_SLOT_AUX_REAR].Open ? MTK_CAMERA_HUB_DIAG_AUX_OPEN : 0U);
  R->MsSinceBoot = HubNowMs();
  R->MemoryCount = D->MemoryCount; R->I2cCount = D->I2cCount;
  R->GpioCount = D->GpioCount; R->FunctionCount = D->FunctionCount;
  R->InterruptVector = D->InterruptVector; R->InterruptFlags = D->InterruptFlags;
  R->LeaseStatus = (uint32_t)D->LeaseStatus; R->CacheLine = D->CacheLine;
  if (D->CoreReady) {
    for (I = 0; I < ARRAYSIZE(R->Slots); ++I) HubDiagSlot(HubForSlot(D, I), I, &R->Slots[I]);
    HubDiagSlot(&D->Hub, MTK_CAMERA_SLOT_AUX_REAR, &R->AuxSlot);
    R->Active = H->Active;
    R->HubStage = (uint32_t)H->Stage | ((uint32_t)H->FailedStage << 8) | ((uint32_t)H->FailedStatus << 16) |
                  ((uint32_t)H->FailedSlot << 24);
    R->SocStage = (uint32_t)H->Soc.Stage | ((uint32_t)H->Soc.FailedStage << 8) | ((uint32_t)H->Soc.FailedStatus << 16);
    R->SocFailedValue = H->Soc.FailedValue;
    R->CamsvStatus = H->Soc.CamsvStatus;
    R->Capture = (uint32_t)H->CaptureFound | (MtkCamsvConfig[D->Camsv].Mux << 8) | (MTK_CAMERA_HUB_DIAG_LAYOUT << 16);
    R->Tries = (uint32_t)H->RouteTries | ((uint32_t)H->CaptureTries << 16);
    R->Lines = 0;
    for (I = 0; I < MtkHubLines; ++I) {
      BOOLEAN On = D->Hub.Lines[I] != 0;
#if defined(MTK_CAMERA_NATIVE_ISP)
      if (D->MainIspAssigned) On |= D->HubB.Lines[I] != 0;
#endif
      R->Lines |= (uint32_t)On << I;
    }
    for (I = 0; I < MTK_CAMERA_SLOTS; ++I) {
      const MTK_HUB *SlotHub = HubForSlot(D, I);
      R->Lines |= (uint32_t)SlotHub->ClockOn[I] << (16 + I);
    }
    R->Sofs = H->Sofs; R->Dones = H->Dones; R->Errors = H->Errors; R->Overruns = H->Overruns;
    R->Published = H->Published; R->Discarded = H->Discarded; R->Resyncs = H->Resyncs;
    R->NoBuffer = H->NoBuffer; R->ArmFailures = H->ArmFailures;
#if defined(MTK_CAMERA_NATIVE_ISP)
    if (D->MainIspAssigned) {
      R->Sofs = D->Hub.Sofs + D->HubB.Sofs; R->Dones = D->Hub.Dones + D->HubB.Dones;
      R->Errors = D->Hub.Errors + D->HubB.Errors; R->Overruns = D->Hub.Overruns + D->HubB.Overruns;
      R->Published = D->Hub.Published + D->HubB.Published;
      R->Discarded = D->Hub.Discarded + D->HubB.Discarded;
      R->Resyncs = D->Hub.Resyncs + D->HubB.Resyncs;
      R->NoBuffer = D->Hub.NoBuffer + D->HubB.NoBuffer;
      R->ArmFailures = D->Hub.ArmFailures + D->HubB.ArmFailures;
    }
#endif
  }
  R->IsrCalls = (uint32_t)InterlockedCompareExchange(&D->IsrCalls, 0, 0);
  R->DpcCalls = (uint32_t)InterlockedCompareExchange(&D->DpcCalls, 0, 0);
#if defined(MTK_CAMERA_NATIVE_ISP)
  if (D->MainIspAssigned) {
    R->IsrCalls = (uint32_t)InterlockedCompareExchange(&D->MainIsrCalls[0], 0, 0) +
                  (uint32_t)InterlockedCompareExchange(&D->MainIsrCalls[1], 0, 0);
    R->DpcCalls = (uint32_t)InterlockedCompareExchange(&D->MainDpcCalls[0], 0, 0) +
                  (uint32_t)InterlockedCompareExchange(&D->MainDpcCalls[1], 0, 0);
  }
#endif
  R->Acquired = D->Acquired; R->Starts = D->Starts; R->StartFailures = D->StartFailures;
  R->Stops = D->Stops; R->FlashOns = D->FlashOns;
  R->BufferCount = D->BufferCount; R->BufferBytes = D->BufferBytes;
#if defined(MTK_CAMERA_NATIVE_ISP)
  if (D->MainIspAssigned) {
    ULONG Engine = H == &D->HubB ? MtkCamMainB : MtkCamMainA;
    R->BufferCount = D->MainBufferCount[Engine];
    R->BufferBytes = D->MainBufferBytes[Engine];
  }
#endif
  for (I = 0; I < 6; ++I) R->BufferPhysical[I] = I < D->BufferCount ? (uint32_t)D->BufferPa[I].QuadPart : 0;
  R->InterfaceRefs = (uint32_t)InterlockedCompareExchange(&D->InterfaceRefs, 0, 0);
  R->Opens = D->Opens; R->Closes = D->Closes;
  R->DiagWriteStatus = (uint32_t)HubSetValue(D, HubDiagValueName, R, (ULONG)sizeof(*R));
}

/* Keep the first start of each sensor visible even if the other sensor
 * streamed earlier in this boot. No per-frame registry work. */
static VOID HubMarkStage(HUB_DEVICE *D, ULONG Stage) {
  BOOLEAN New = (D->Diag.StageMask & (1UL << Stage)) == 0;
  HubDiagStage(D, Stage);
  if (New || (Stage >= MtkCameraHubStageCoreBase &&
              (!D->StreamedSlots || (D->StartingSlotBit & ~D->StreamedSlots))))
    HubDiagWrite(D, MtkCameraHubDiagStage);
}

/* ---- Hub core I/O ---------------------------------------------------------- */

static ULONG HubMapLength(HUB_DEVICE *D, unsigned Region) {
  return Region == MtkCamCamsv ? MtkCamsvConfig[D->Camsv].Length : MtkCamRegionLength[Region];
}

static HUB_DEVICE *HubSocDevice(void *C) {
  return C ? ((HUB_SOC_CONTEXT *)C)->Device : NULL;
}

static int HubSocRead(void *C, unsigned Region, unsigned Offset, uint32_t *Value) {
  HUB_DEVICE *D = HubSocDevice(C);
  if (Region >= MtkCamRegions || !D->Map[Region] || (Offset & 3U) || Offset >= HubMapLength(D, Region))
    return 1;
  *Value = READ_REGISTER_ULONG((volatile ULONG *)((PUCHAR)D->Map[Region] + Offset));
  return 0;
}

static int HubSocWrite(void *C, unsigned Region, unsigned Offset, uint32_t Value) {
  HUB_DEVICE *D = HubSocDevice(C);
  if (Region >= MtkCamRegions || !D->Map[Region] || (Offset & 3U) || Offset >= HubMapLength(D, Region))
    return 1;
  WRITE_REGISTER_ULONG((volatile ULONG *)((PUCHAR)D->Map[Region] + Offset), Value);
  return 0;
}

#if defined(MTK_CAMERA_NATIVE_ISP)
static int HubLeaseRead(void *C, unsigned Region, unsigned Offset, uint32_t *Value);
static int HubLeaseWrite(void *C, unsigned Region, unsigned Offset, uint32_t Value);
static VOID HubDelay(uint32_t Microseconds);
static LONG HubReadInterlocked(volatile LONG *Value);
static void HubPoisonTimeline(HUB_DEVICE *D, HUB_DMA_TIMELINE_FAULT Fault);

static int HubMainIspRead32(void *Context, uint32_t Offset, uint32_t *Value) {
  HUB_MAIN_CONTEXT *Main = Context;
  HUB_DEVICE *D = Main ? Main->Device : NULL;
  ULONG Map = Main && Main->Engine == MtkCamMainB ? 4u : 0u;
  if (!D || !Value || !D->MainIspMap[Map] || (Offset & 3u) || Offset >= MTK_CAM_MAIN_REGISTER_BYTES)
    return 1;
  *Value = READ_REGISTER_ULONG((volatile ULONG *)((PUCHAR)D->MainIspMap[Map] + Offset));
  return 0;
}

static int HubMainIspWrite32(void *Context, uint32_t Offset, uint32_t Value) {
  HUB_MAIN_CONTEXT *Main = Context;
  HUB_DEVICE *D = Main ? Main->Device : NULL;
  ULONG Map = Main && Main->Engine == MtkCamMainB ? 4u : 0u;
  if (!D || !D->MainIspMap[Map] || (Offset & 3u) || Offset >= MTK_CAM_MAIN_REGISTER_BYTES)
    return 1;
  WRITE_REGISTER_ULONG((volatile ULONG *)((PUCHAR)D->MainIspMap[Map] + Offset), Value);
  return 0;
}

static int HubMainIspSyncForDevice(void *Context, const void *Address, size_t Bytes) {
  HUB_MAIN_CONTEXT *Main = Context;
  HUB_DEVICE *D = Main ? Main->Device : NULL;
  if (!D || !Address || Bytes > UINT32_MAX) return 1;
  HubCacheMaintain(D, (PVOID)Address, (ULONG)Bytes);
  return 0;
}

static void HubMainPowerDelayUs(void *Context, unsigned Microseconds) {
  UNREFERENCED_PARAMETER(Context);
  HubDelay(Microseconds);
}

static int HubMainPowerRead(void *Context, MTK_CAM_MAIN_POWER_REGION Region, uint32_t Offset,
    uint32_t *Value) {
  HUB_MAIN_CONTEXT *Main = Context;
  HUB_DEVICE *D = Main ? Main->Device : NULL;
  ULONG Base = Main && Main->Engine == MtkCamMainB ? 4u : 0u;
  ULONG MapIndex, MapBytes;
  if (!D || !Value || (Offset & 3u)) return 1;
  if (Region == MtkCamMainSpm)
    return HubLeaseRead(&D->SocContext[Main->Engine], MtkCamPowerSpm, Offset, Value);
  if (Region == MtkCamMainRawClock) {
    MapIndex = Base + 2u; MapBytes = HubMainIspWindow[MapIndex].Length;
  } else if (Region == MtkCamMainSmiCommon) {
    if (Main->Engine == MtkCamMainB) {
      if (!D->Map[MtkCamSubCommon] || Offset >= MtkCamRegionLength[MtkCamSubCommon]) return 1;
      *Value = READ_REGISTER_ULONG((volatile ULONG *)((PUCHAR)D->Map[MtkCamSubCommon] + Offset));
      return 0;
    }
    MapIndex = 8u; MapBytes = HubMainIspWindow[MapIndex].Length;
  } else if (Region == MtkCamMainLarb) {
    MapIndex = Base + 3u; MapBytes = HubMainIspWindow[MapIndex].Length;
  } else {
    return 1;
  }
  if (!D->MainIspMap[MapIndex] || Offset >= MapBytes) return 1;
  *Value = READ_REGISTER_ULONG((volatile ULONG *)((PUCHAR)D->MainIspMap[MapIndex] + Offset));
  return 0;
}

static int HubMainPowerWrite(void *Context, MTK_CAM_MAIN_POWER_REGION Region, uint32_t Offset,
    uint32_t Value) {
  HUB_MAIN_CONTEXT *Main = Context;
  HUB_DEVICE *D = Main ? Main->Device : NULL;
  ULONG Base = Main && Main->Engine == MtkCamMainB ? 4u : 0u;
  ULONG MapIndex, MapBytes;
  if (!D || (Offset & 3u)) return 1;
  if (Region == MtkCamMainSpm)
    return HubLeaseWrite(&D->SocContext[Main->Engine], MtkCamPowerSpm, Offset, Value);
  if (Region == MtkCamMainRawClock) {
    MapIndex = Base + 2u; MapBytes = HubMainIspWindow[MapIndex].Length;
  } else if (Region == MtkCamMainSmiCommon) {
    if (Main->Engine == MtkCamMainB) {
      if (!D->Map[MtkCamSubCommon] || Offset >= MtkCamRegionLength[MtkCamSubCommon]) return 1;
      WRITE_REGISTER_ULONG((volatile ULONG *)((PUCHAR)D->Map[MtkCamSubCommon] + Offset), Value);
      return 0;
    }
    MapIndex = 8u; MapBytes = HubMainIspWindow[MapIndex].Length;
  } else if (Region == MtkCamMainLarb) {
    MapIndex = Base + 3u; MapBytes = HubMainIspWindow[MapIndex].Length;
  } else {
    return 1;
  }
  if (!D->MainIspMap[MapIndex] || Offset >= MapBytes) return 1;
  WRITE_REGISTER_ULONG((volatile ULONG *)((PUCHAR)D->MainIspMap[MapIndex] + Offset), Value);
  return 0;
}

static int HubMainPowerWriteDomain(void *Context, MTK_CAM_MAIN_ENGINE Engine, uint32_t Value) {
  HUB_MAIN_CONTEXT *Main = Context;
  HUB_DEVICE *D = Main ? Main->Device : NULL;
  const ULONG Mask = (1u << 0) | (1u << 1) | (1u << 2) | (1u << 3) | (1u << 4) | (1u << 8);
  NTSTATUS Status;
  if (!D || !Main || Main->Engine != (ULONG)Engine || (ULONG)Engine > (ULONG)MtkCamMainB ||
      !D->SpmV2Queried || !D->SpmV2.UpdateRawPowerCon ||
      !D->SpmV2.Enter || !D->SpmV2.Leave || !D->LeaseHeld)
    return 1;
  /* Clear/Set are disjoint; the V2 provider preserves live ACK and reserved bits. */
  Status = D->SpmV2.Enter(D->SpmV2.Header.Context, D->Token);
  if (!NT_SUCCESS(Status)) return 1;
  Status = D->SpmV2.UpdateRawPowerCon(D->SpmV2.Header.Context, D->Token,
      Engine == MtkCamMainA ? MtkCamRawA : MtkCamRawB,
      (~Value) & Mask, Value & Mask);
  D->SpmV2.Leave(D->SpmV2.Header.Context, D->Token, FALSE);
  return !NT_SUCCESS(Status);
}

static void HubMainIspArmInterrupt(void *Context, int On) {
  HUB_MAIN_CONTEXT *Main = Context;
  HUB_DEVICE *D = Main ? Main->Device : NULL;
  ULONG Engine = Main ? Main->Engine : MtkCamMainA;
  if (!D || Engine >= HUB_MAIN_ISP_INTERRUPTS) return;
  if (On && (!D->MainNativeReady[Engine] || !D->InD0 || !D->MainInterrupt[Engine])) return;
  InterlockedExchange(&D->MainIrqLive[Engine], On ? 1 : 0);
}

static BOOLEAN HubMainIspIsr(WDFINTERRUPT Interrupt, ULONG MessageId, ULONG Engine) {
  HUB_DEVICE *D = HubDevice(WdfInterruptGetDevice(Interrupt));
  MTK_HUB *Hub = Engine == MtkCamMainB ? &D->HubB : &D->Hub;
  MTK_CAM_MAIN_PROGRESS Progress;
  LONGLONG Time;
  uint32_t Head, Tail;
  UNREFERENCED_PARAMETER(MessageId);
  InterlockedIncrement(&D->MainIsrCalls[Engine]);
  /* ArmInterrupt publishes the completed ring before opening this gate. */
  if (!HubReadInterlocked(&D->MainIrqLive[Engine]) ||
      D->MainInterrupt[Engine] != Interrupt) return FALSE;

  /* Match CAMSV: HubAcquireFrame exposes this value as MTK_CAMERA_FRAME.Qpc,
   * and Capture converts it using its QPC frequency before publishing. */
  Time = KeQueryPerformanceCounter(NULL).QuadPart;
  if (MtkCamMainReadProgress(&Hub->Main, &Progress) != MtkCamOk) {
    (void)InterlockedCompareExchange(&D->MainIrqFault[Engine], HubDmaTimelineInterruptFailed, 0);
    WdfDpcEnqueue(D->MainDpc[Engine]);
    return TRUE;
  }
  /* Keep clearing read-to-clear status while a faulted stream is being
   * stopped; the DPC has already queued the fault for the passive worker. */
  if (InterlockedCompareExchange(&D->MainIrqFault[Engine], 0, 0)) return TRUE;
  if (!(Progress.Interrupt.Signal | Progress.Interrupt.DmaDone | Progress.Interrupt.CqDone |
        Progress.Interrupt.InputDone | Progress.Interrupt.Drops | Progress.Interrupt.Warnings))
    return FALSE;

  Head = (uint32_t)InterlockedCompareExchange(&D->MainIrqHead[Engine], 0, 0);
  Tail = (uint32_t)InterlockedCompareExchange(&D->MainIrqTail[Engine], 0, 0);
  if (Head - Tail >= HUB_MAIN_ISP_FIFO) {
    (void)InterlockedCompareExchange(&D->MainIrqFault[Engine], HubDmaTimelineOverflow, 0);
  } else {
    D->MainIrqEvents[Engine][Head & (HUB_MAIN_ISP_FIFO - 1u)].Progress = Progress;
    D->MainIrqEvents[Engine][Head & (HUB_MAIN_ISP_FIFO - 1u)].Time = Time;
    InterlockedExchange(&D->MainIrqHead[Engine], (LONG)(Head + 1u));
  }
  WdfDpcEnqueue(D->MainDpc[Engine]);
  return TRUE;
}

static BOOLEAN HubMainIspInterruptIsr(WDFINTERRUPT I, ULONG M) { return HubMainIspIsr(I, M, MtkCamMainA); }
static BOOLEAN HubMainIspInterruptBIsr(WDFINTERRUPT I, ULONG M) { return HubMainIspIsr(I, M, MtkCamMainB); }

static VOID HubMainIspDpc(WDFDPC Dpc) {
  HUB_DEVICE *D = HubDevice(WdfDpcGetParentObject(Dpc));
  ULONG Engine = Dpc == D->MainDpc[MtkCamMainB] ? MtkCamMainB : MtkCamMainA;
  MTK_HUB *Hub = Engine == MtkCamMainB ? &D->HubB : &D->Hub;
  BOOLEAN Published = FALSE, Consumed = FALSE;
  if (Dpc != D->MainDpc[Engine]) return;
  InterlockedIncrement(&D->MainDpcCalls[Engine]);
  if (InterlockedCompareExchange(&D->MainIrqDrain[Engine], 1, 0)) return;
  for (ULONG I = 0; I < HUB_MAIN_ISP_FIFO; ++I) {
    uint32_t Tail = (uint32_t)InterlockedCompareExchange(&D->MainIrqTail[Engine], 0, 0);
    uint32_t Head = (uint32_t)InterlockedCompareExchange(&D->MainIrqHead[Engine], 0, 0);
    if (Tail == Head) break;
    MTK_CAM_MAIN_PROGRESS Progress = D->MainIrqEvents[Engine][Tail & (HUB_MAIN_ISP_FIFO - 1u)].Progress;
    LONGLONG Time = D->MainIrqEvents[Engine][Tail & (HUB_MAIN_ISP_FIFO - 1u)].Time;
    InterlockedExchange(&D->MainIrqTail[Engine], (LONG)(Tail + 1u));
    Consumed = TRUE;
    if (MtkCamHubProcessMainEvent(Hub, &Progress, Time)) Published = TRUE;
  }
  BOOLEAN Fault = InterlockedCompareExchange(&D->MainIrqFault[Engine], 0, 0) != 0;
  if (Fault) {
    /* Leave the software gate live so the ISR keeps draining read-to-clear
     * status until passive StopMain masks the raw source and fences this DPC. */
    (void)MtkCamHubProcessMainEvent(Hub, NULL, KeQueryPerformanceCounter(NULL).QuadPart);
    (void)InterlockedCompareExchange(&D->MainOutputFault[Engine], HubOutputProgressLost, HubOutputClean);
  } else if (Consumed && (uint32_t)InterlockedCompareExchange(&D->MainIrqTail[Engine], 0, 0) ==
                         (uint32_t)InterlockedCompareExchange(&D->MainIrqHead[Engine], 0, 0) &&
             MtkCamHubRefillMain(Hub)) {
    (void)InterlockedCompareExchange(&D->MainIrqFault[Engine], HubDmaTimelineArmFailed, 0);
    (void)InterlockedCompareExchange(&D->MainOutputFault[Engine], HubOutputProgressLost, HubOutputClean);
    Fault = TRUE;
  }
  if (Fault && HubReadInterlocked(&D->MainIrqLive[Engine]))
    (void)MtkCamMainMaskInterrupts(&Hub->Main);
  if (Published || Fault) {
    if (Published) InterlockedExchange(&D->MainOutputFault[Engine], HubOutputClean);
    KeSetEvent(&D->MainFrameEvent[Engine], IO_NO_INCREMENT, FALSE);
    LONG Slot = InterlockedCompareExchange(&D->MainActiveSlot[Engine], 0, 0);
    if (Slot >= 0 && Slot < (LONG)MTK_CAMERA_SLOTS) {
      struct _MTK_CAMERA_CLIENT *Client = &D->Clients[Slot];
      if (Client->Open && Client->Ready) Client->Ready(Client->ReadyContext);
    }
  }
  InterlockedExchange(&D->MainIrqDrain[Engine], 0);
  if ((uint32_t)InterlockedCompareExchange(&D->MainIrqTail[Engine], 0, 0) !=
          (uint32_t)InterlockedCompareExchange(&D->MainIrqHead[Engine], 0, 0) ||
      (InterlockedCompareExchange(&D->MainIrqFault[Engine], 0, 0) && !Fault))
    WdfDpcEnqueue(D->MainDpc[Engine]);
}
#endif

static BOOLEAN HubFenceSync(WDFINTERRUPT Interrupt, WDFCONTEXT Context) {
  UNREFERENCED_PARAMETER(Interrupt);
  UNREFERENCED_PARAMETER(Context);
  return TRUE;
}

/* MtkCamSocStop calls this after clearing Streaming, before the CAMSV can be
 * unclocked: an ISR already past its Streaming check finishes its register
 * read first. Called under Control; a disconnected interrupt runs no ISR and
 * cannot be synchronised with. */
static void HubSocFence(void *C) {
  HUB_SOC_CONTEXT *Soc = C;
  HUB_DEVICE *D = Soc ? Soc->Device : NULL;
  if (!D) return;
  if (Soc->Engine < HUB_MAIN_ISP_INTERRUPTS) {
#if defined(MTK_CAMERA_NATIVE_ISP)
    ULONG I = Soc->Engine;
    InterlockedExchange(&D->MainIrqLive[I], 0);
    if (D->MainInterruptsConnected && D->MainInterrupt[I])
      WdfInterruptSynchronize(D->MainInterrupt[I], HubFenceSync, NULL);
    if (D->MainDpc[I]) WdfDpcCancel(D->MainDpc[I], TRUE);
    InterlockedExchange(&D->MainIrqHead[I], 0);
    InterlockedExchange(&D->MainIrqTail[I], 0);
    InterlockedExchange(&D->MainIrqDrain[I], 0);
    InterlockedExchange(&D->MainIrqFault[I], 0);
    InterlockedExchange(&D->MainOutputFault[I], HubOutputClean);
    KeClearEvent(&D->MainFrameEvent[I]);
#endif
  } else if (D->IrqLive && D->Interrupt) {
    WdfInterruptSynchronize(D->Interrupt, HubFenceSync, NULL);
  }
  /* The source is masked and no ISR can enqueue more work for this
   * capture. Wait here even when the first frame timed out and Active
   * was never set. The frame DPC never takes Control. */
  if (Soc->Engine >= HUB_MAIN_ISP_INTERRUPTS) {
    WdfDpcCancel(D->FrameDpc, TRUE);
    D->LastIrqFault = InterlockedExchange(&D->IrqFault, HubDmaTimelineOk);
    InterlockedExchange(&D->IrqHead, 0);
    InterlockedExchange(&D->IrqTail, 0);
    InterlockedExchange(&D->IrqDrain, 0);
    InterlockedExchange(&D->OutputFault, HubOutputClean);
    KeClearEvent(&D->FrameEvent);
  }
}

/* Every lease access enters and leaves the provider's gate on its own:
 * the gate is shared with the CONN and MFG leases. */
static int HubLeaseRead(void *C, unsigned Region, unsigned Offset, uint32_t *Value) {
  HUB_DEVICE *D = HubSocDevice(C);
  NTSTATUS Status;
  ULONG V = 0;
  if (!D->LeaseHeld || Region > MtkCamPowerTopckgen || KeGetCurrentIrql() != PASSIVE_LEVEL) return 1;
  Status = D->Spm.Enter(D->Spm.Header.Context, D->Token);
  if (!NT_SUCCESS(Status)) return 1;
  Status = D->Spm.Read32(D->Spm.Header.Context, D->Token, (MTK_CAM_POWER_REGION)Region, Offset, &V);
  D->Spm.Leave(D->Spm.Header.Context, D->Token, FALSE);
  if (!NT_SUCCESS(Status)) return 1;
  *Value = V;
  return 0;
}

static int HubLeaseWrite(void *C, unsigned Region, unsigned Offset, uint32_t Value) {
  HUB_DEVICE *D = HubSocDevice(C);
  NTSTATUS Status;
  if (!D->LeaseHeld || Region > MtkCamPowerTopckgen || KeGetCurrentIrql() != PASSIVE_LEVEL) return 1;
  Status = D->Spm.Enter(D->Spm.Header.Context, D->Token);
  if (!NT_SUCCESS(Status)) return 1;
  Status = D->Spm.Write32(D->Spm.Header.Context, D->Token, (MTK_CAM_POWER_REGION)Region, Offset, Value);
  D->Spm.Leave(D->Spm.Header.Context, D->Token, FALSE);
  return NT_SUCCESS(Status) ? 0 : 1;
}

/* Short waits spin (the SoC core polls in 10 us and 1 ms steps and counts
 * them); longer ones sleep. */
static VOID HubDelay(uint32_t Microseconds) {
  if (Microseconds <= 2000U || KeGetCurrentIrql() != PASSIVE_LEVEL) {
    KeStallExecutionProcessor(Microseconds);
  } else {
    LARGE_INTEGER Interval;
    Interval.QuadPart = -(LONGLONG)Microseconds * 10;
    T70DelayThread(KernelMode, FALSE, &Interval);
  }
}
static void HubSocDelay(void *C, unsigned Microseconds) { UNREFERENCED_PARAMETER(C); HubDelay(Microseconds); }
static void HubDelayUs(void *C, uint32_t Microseconds) { UNREFERENCED_PARAMETER(C); HubDelay(Microseconds); }

static VOID HubSendOptions(WDF_REQUEST_SEND_OPTIONS *Options) {
  WDF_REQUEST_SEND_OPTIONS_INIT(Options, WDF_REQUEST_SEND_OPTION_TIMEOUT);
  WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(Options, WDF_REL_TIMEOUT_IN_MS(HUB_TARGET_TIMEOUT_MS));
}

static int HubTransfer(void *C, unsigned Slot, uint8_t Address, const uint8_t *Write, uint32_t WriteLength,
                       uint8_t *Read, uint32_t ReadLength) {
  HUB_DEVICE *D = C;
  SPB_TRANSFER_LIST_AND_ENTRIES(2) Sequence;
  WDF_MEMORY_DESCRIPTOR Input;
  WDF_REQUEST_SEND_OPTIONS Options;
  ULONG_PTR Bytes = 0;
  NTSTATUS Status;
  ULONG I;
  for (I = 0; I < HUB_I2C; ++I)
    if (HubI2cSlot[I] == Slot && HubI2cAddress[I] == Address) break;
  if (I == HUB_I2C || !D->I2c[I] || !WriteLength || KeGetCurrentIrql() != PASSIVE_LEVEL) return 1;
  SPB_TRANSFER_LIST_INIT(&Sequence.List, ReadLength ? 2 : 1);
  Sequence.List.Transfers[0] =
      SPB_TRANSFER_LIST_ENTRY_INIT_SIMPLE(SpbTransferDirectionToDevice, 0, (PVOID)Write, WriteLength);
  if (ReadLength)
    Sequence.List.Transfers[1] =
        SPB_TRANSFER_LIST_ENTRY_INIT_SIMPLE(SpbTransferDirectionFromDevice, 0, Read, ReadLength);
  WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&Input, &Sequence, sizeof(Sequence));
  HubSendOptions(&Options);
  Status = WdfIoTargetSendIoctlSynchronously(D->I2c[I], NULL, IOCTL_SPB_EXECUTE_SEQUENCE, &Input, NULL,
                                             &Options, &Bytes);
  return NT_SUCCESS(Status) && Bytes == (ULONG_PTR)WriteLength + ReadLength ? 0 : 1;
}

static NTSTATUS HubWriteLine(HUB_DEVICE *D, MTK_HUB_LINE Line, int High) {
  WDF_MEMORY_DESCRIPTOR Input, Output;
  WDF_REQUEST_SEND_OPTIONS Options;
  UCHAR Data = High ? 1 : 0;
  if ((ULONG)Line >= HUB_GPIO || !D->Gpio[Line] || KeGetCurrentIrql() != PASSIVE_LEVEL)
    return STATUS_INVALID_PARAMETER;
  WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&Input, &Data, sizeof(Data));
  WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&Output, &Data, sizeof(Data));
  HubSendOptions(&Options);
  return WdfIoTargetSendIoctlSynchronously(D->Gpio[Line], NULL, IOCTL_GPIO_WRITE_PINS, &Input,
                                            &Output, &Options, NULL);
}

static int HubSetLine(void *C, MTK_HUB_LINE Line, int High) {
  return HubWriteLine(C, Line, High) != STATUS_SUCCESS;
}

static NTSTATUS HubOpenConnection(HUB_DEVICE *D, ULONGLONG Connection, ULONG Access, ULONG Share,
                                  WDFIOTARGET *Out) {
  static const WCHAR Prefix[] = RESOURCE_HUB_DEVICE_NAME_PREFIX;
  static const WCHAR Hex[] = L"0123456789abcdef";
  WCHAR NameBuffer[RESOURCE_HUB_PATH_CHARS];
  UNICODE_STRING Name = {sizeof(NameBuffer) - sizeof(WCHAR), sizeof(NameBuffer), NameBuffer};
  WDF_IO_TARGET_OPEN_PARAMS Open;
  WDF_OBJECT_ATTRIBUTES Attributes;
  WDFIOTARGET Target;
  NTSTATUS Status;
  ULONG Digit;
  /* The Resource Hub file name is the full, zero-padded hexadecimal connection ID. */
  RtlCopyMemory(NameBuffer, Prefix, sizeof(Prefix) - sizeof(WCHAR));
  for (Digit = 0; Digit < RESOURCE_HUB_FILE_CHARS - 1; ++Digit) {
    ULONG Shift = (ULONG)(RESOURCE_HUB_FILE_CHARS - 2 - Digit) * 4;
    NameBuffer[ARRAYSIZE(Prefix) - 1 + Digit] = Hex[(Connection >> Shift) & 0xf];
  }
  NameBuffer[ARRAYSIZE(NameBuffer) - 1] = UNICODE_NULL;
  WDF_OBJECT_ATTRIBUTES_INIT(&Attributes);
  Attributes.ParentObject = D->Device;
  Status = WdfIoTargetCreate(D->Device, &Attributes, &Target);
  if (!NT_SUCCESS(Status)) return Status;
  WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&Open, &Name, Access);
  Open.ShareAccess = Share;
  Open.CreateDisposition = FILE_OPEN;
  Open.FileAttributes = FILE_ATTRIBUTE_NORMAL;
  Status = WdfIoTargetOpen(Target, &Open);
  if (NT_SUCCESS(Status)) *Out = Target;
  else WdfObjectDelete(Target);
  return Status;
}

static VOID HubCloseTarget(WDFIOTARGET *Target) {
  if (*Target) {
    WdfIoTargetClose(*Target);
    WdfObjectDelete(*Target);
    *Target = NULL;
  }
}

/* The sensor clock pin is muxed to CMMCLK while its MsftFunctionConfig
 * connection is open. */
static int HubClockPin(void *C, unsigned Slot, int On) {
  HUB_DEVICE *D = C;
  NTSTATUS Status;
  if (Slot >= D->FunctionCount || KeGetCurrentIrql() != PASSIVE_LEVEL) return 1;
  if (!On) {
    HubCloseTarget(&D->Function[Slot]);
    return 0;
  }
  if (D->Function[Slot]) return 0;
  Status = HubOpenConnection(D, D->FunctionId[Slot], GENERIC_READ | GENERIC_WRITE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, &D->Function[Slot]);
  if (!NT_SUCCESS(Status)) {
    HubDiagEvent(D, MtkCameraHubEventTarget, (UCHAR)Slot, (UCHAR)(32 + Slot), Status, 0);
    return 1;
  }
  return 0;
}

static int HubWaitFrame(void *C, uint32_t TimeoutUs) {
  HUB_DEVICE *D = C;
  LARGE_INTEGER Timeout;
  Timeout.QuadPart = -(LONGLONG)TimeoutUs * 10;
#if defined(MTK_CAMERA_NATIVE_ISP)
  if (D->MainIspAssigned && D->StartingSlotBit) {
    ULONG Slot = 0;
    while (Slot < MTK_CAMERA_SLOTS && !(D->StartingSlotBit & (1u << Slot))) ++Slot;
    if (Slot < MTK_CAMERA_SLOTS) {
      ULONG Engine = HubEngineForSlot(D, Slot);
      return KeWaitForSingleObject(&D->MainFrameEvent[Engine], Executive, KernelMode, FALSE, &Timeout) ==
          STATUS_SUCCESS ? 0 : 1;
    }
  }
#endif
  return KeWaitForSingleObject(&D->FrameEvent, Executive, KernelMode, FALSE, &Timeout) == STATUS_SUCCESS ? 0 : 1;
}

static void HubCacheInvalidate(void *C, void *Address, uint32_t Bytes) { HubCacheMaintain((HUB_DEVICE *)C, Address, Bytes); }

static void HubLock(void *C) {
  HUB_DEVICE *D = C;
  KIRQL Irql;
  KeAcquireSpinLock(&D->RingLock, &Irql);
  D->RingIrql = Irql;
}
static void HubUnlock(void *C) {
  HUB_DEVICE *D = C;
  KeReleaseSpinLock(&D->RingLock, D->RingIrql);
}

static void HubMarker(void *C, unsigned Stage) {
  HubMarkStage((HUB_DEVICE *)C, MtkCameraHubStageCoreBase + Stage);
}

/* ---- Interrupt ------------------------------------------------------------- */

static LONG HubReadInterlocked(volatile LONG *Value) {
  return InterlockedCompareExchange(Value, 0, 0);
}

static void HubPoisonTimeline(HUB_DEVICE *D, HUB_DMA_TIMELINE_FAULT Fault) {
  (void)InterlockedCompareExchange(&D->IrqFault, (LONG)Fault, HubDmaTimelineOk);
}

/* The interrupt reads status once. Its queue/counter evidence goes with
 * that status, never with the FBC state at some later DPC. */
static BOOLEAN HubIsr(WDFINTERRUPT Interrupt, ULONG MessageId) {
  HUB_DEVICE *D = HubDevice(WdfInterruptGetDevice(Interrupt));
  UNREFERENCED_PARAMETER(MessageId);
  InterlockedIncrement(&D->IsrCalls);
  if (!D->CoreReady || !D->IrqLive) return FALSE;
  MTK_HUB_DMA_EVENT Event = {0};
  Event.Time = KeQueryPerformanceCounter(NULL).QuadPart;
  MTK_CAM_DMA_SAMPLE Progress;
  MTK_CAM_STATUS Sample = MtkCamSocSampleInterrupt(&D->Hub.Soc, &Event.Flags, &Progress);
  if (!(Event.Flags & MTK_CAM_IRQ_CLAIMED)) return FALSE;
  Event.Flags &= ~MTK_CAM_IRQ_CLAIMED;
  if (!Event.Flags || !D->Hub.Soc.Streaming || HubReadInterlocked(&D->IrqFault)) return TRUE;

  const uint32_t Head = (uint32_t)HubReadInterlocked(&D->IrqHead);
  const uint32_t Tail = (uint32_t)HubReadInterlocked(&D->IrqTail);
  if (Event.Flags & MTK_CAM_IRQ_PROGRESS_LOST) {
    HubPoisonTimeline(D, HubDmaTimelineInterruptFailed);
  } else if (Sample != MtkCamOk) {
    HubPoisonTimeline(D, HubDmaTimelineUnstable);
  } else if (Head - Tail >= HUB_DMA_IRQ_CAPACITY) {
    HubPoisonTimeline(D, HubDmaTimelineOverflow);
  } else {
    Event.SampleValid = 1;
    Event.Fbc = Progress.Fbc;
    D->IrqEvents[Head & (HUB_DMA_IRQ_CAPACITY - 1u)] = Event;
    InterlockedExchange(&D->IrqHead, (LONG)(Head + 1u));
  }
  WdfDpcEnqueue(D->FrameDpc);
  return TRUE;
}

static VOID HubDpc(WDFDPC Dpc) {
  HUB_DEVICE *D = HubDevice(WdfDpcGetParentObject(Dpc));
  BOOLEAN Published = FALSE, OutputError = FALSE, Consumed = FALSE;
  InterlockedIncrement(&D->DpcCalls);
  /* A callback queued while this one is active can run on another CPU.
   * The consumer publishes the tail only after it copies the record. */
  if (InterlockedCompareExchange(&D->IrqDrain, 1, 0)) return;

  for (unsigned I = 0; I < HUB_DMA_IRQ_CAPACITY && !HubReadInterlocked(&D->IrqFault); ++I) {
    const uint32_t Tail = (uint32_t)HubReadInterlocked(&D->IrqTail);
    if (Tail == (uint32_t)HubReadInterlocked(&D->IrqHead)) break;
    MTK_HUB_DMA_EVENT Event = D->IrqEvents[Tail & (HUB_DMA_IRQ_CAPACITY - 1u)];
    InterlockedExchange(&D->IrqTail, (LONG)(Tail + 1u));
    Consumed = TRUE;
    if (MtkCamHubProcessEvent(&D->Hub, &Event)) {
      Published = TRUE;
      OutputError = FALSE;
    } else if (Event.Flags & (MTK_CAM_IRQ_ERROR | MTK_CAM_IRQ_OVERRUN)) {
      OutputError = TRUE;
    }
  }

  /* Do not program a new address in the middle of old progress evidence. */
  if (Consumed && !HubReadInterlocked(&D->IrqFault) &&
      HubReadInterlocked(&D->IrqTail) == HubReadInterlocked(&D->IrqHead) &&
      MtkCamHubRefill(&D->Hub))
    HubPoisonTimeline(D, HubDmaTimelineArmFailed);

  BOOLEAN Wake = FALSE;
  const LONG Timeline = HubReadInterlocked(&D->IrqFault);
  if (Timeline) {
    if (InterlockedExchange(&D->OutputFault, HubOutputProgressLost) != HubOutputProgressLost) {
      MTK_HUB_DMA_EVENT Lost = {0};
      Lost.Flags = MTK_CAM_IRQ_PROGRESS_LOST;
      if (Timeline == HubDmaTimelineInterruptFailed) Lost.Flags |= MTK_CAM_IRQ_ERROR;
      (void)MtkCamHubProcessEvent(&D->Hub, &Lost);
      Wake = TRUE;
    }
    InterlockedExchange(&D->IrqTail, HubReadInterlocked(&D->IrqHead));
  } else {
    if (Published) {
      InterlockedExchange(&D->OutputFault, HubOutputClean);
      KeSetEvent(&D->FrameEvent, IO_NO_INCREMENT, FALSE);
      Wake = TRUE;
    }
    if (OutputError)
      Wake |= InterlockedCompareExchange(&D->OutputFault, HubOutputFrameError, HubOutputClean) == HubOutputClean;
  }

  if (Wake) {
    LONG Slot = HubReadInterlocked(&D->ActiveSlot);
    if (Slot >= 0 && Slot < (LONG)MTK_CAMERA_SLOTS) {
      struct _MTK_CAMERA_CLIENT *Client = &D->Clients[Slot];
      if (Client->Open && Client->Ready) Client->Ready(Client->ReadyContext);
    }
  }
  InterlockedExchange(&D->IrqDrain, 0);
  /* Catch a producer whose second DPC invocation found the consumer busy. */
  if (HubReadInterlocked(&D->IrqTail) != HubReadInterlocked(&D->IrqHead) ||
      (HubReadInterlocked(&D->IrqFault) && HubReadInterlocked(&D->OutputFault) != HubOutputProgressLost))
    WdfDpcEnqueue(D->FrameDpc);
}

/* ---- Flash ----------------------------------------------------------------- */

static NTSTATUS HubStatus(MTK_HUB_STATUS S) {
  switch (S) {
  case MtkHubOk: return STATUS_SUCCESS;
  case MtkHubInvalid: return STATUS_INVALID_DEVICE_STATE;
  case MtkHubBusy: return STATUS_DEVICE_BUSY;
  case MtkHubNoSensor: return STATUS_NO_SUCH_DEVICE;
  case MtkHubSensorFailed: return STATUS_DEVICE_PROTOCOL_ERROR;
  case MtkHubSocFailed: return STATUS_DEVICE_HARDWARE_ERROR;
  case MtkHubNoSignal: return STATUS_DEVICE_NOT_CONNECTED;
  case MtkHubNoFrame: return STATUS_IO_TIMEOUT;
  case MtkHubNoEntries: return STATUS_NO_MORE_ENTRIES;
  default: return STATUS_DEVICE_HARDWARE_ERROR;
  }
}

/* Under Control (PASSIVE_LEVEL). A timed pulse ends in the work item that
 * its timer callback queues. Each timed pulse gets a new number, and the
 * work item turns the flash off only when the timeout that fired belongs
 * to the current pulse: a work item still queued for an earlier pulse,
 * which stopping the timer cannot take back, leaves a later pulse alone. */
static NTSTATUS HubFlashLocked(HUB_DEVICE *D, BOOLEAN On, ULONG TimeoutMs) {
  NTSTATUS Status;
  if (D->FlashTimed) {
    /* Also waits for a callback of this pulse's timer that already fired,
     * so that it records this pulse's number, not the next one's. The
     * callback takes no lock. */
    WdfTimerStop(D->FlashTimer, TRUE);
    D->FlashTimed = FALSE;
  }
  if (!D->CoreReady) return STATUS_DEVICE_NOT_READY;
  Status = HubStatus(MtkCamHubFlash(&D->Hub, On));
  if (NT_SUCCESS(Status) && On) {
    ++D->FlashOns;
    if (TimeoutMs) {
      InterlockedIncrement(&D->FlashPulse);
      D->FlashTimed = TRUE;
      WdfTimerStart(D->FlashTimer, WDF_REL_TIMEOUT_IN_MS(TimeoutMs));
    }
  }
  return Status;
}

/* DISPATCH_LEVEL. FlashPulse is still the number of the pulse this timeout
 * was armed for: HubFlashLocked waits for this callback before it numbers
 * another pulse. */
static VOID HubFlashTimer(WDFTIMER Timer) {
  HUB_DEVICE *D = HubDevice(WdfTimerGetParentObject(Timer));
  InterlockedExchange(&D->FlashExpired, InterlockedCompareExchange(&D->FlashPulse, 0, 0));
  WdfWorkItemEnqueue(D->FlashWork);
}

static VOID HubFlashWork(WDFWORKITEM Item) {
  HUB_DEVICE *D = HubDevice(WdfWorkItemGetParentObject(Item));
  WdfWaitLockAcquire(D->Control, NULL);
  if (D->FlashTimed && InterlockedCompareExchange(&D->FlashExpired, 0, 0) == D->FlashPulse) {
    D->FlashTimed = FALSE;
    if (D->CoreReady) MtkCamHubFlash(&D->Hub, 0);
    HubDiagEvent(D, MtkCameraHubEventFlash, 0, 0, STATUS_TIMEOUT, 0);
  }
  WdfWaitLockRelease(D->Control);
}

/* ---- Interface ------------------------------------------------------------- */

static VOID NTAPI HubReference(PVOID Context) {
  InterlockedIncrement(&((HUB_DEVICE *)Context)->InterfaceRefs);
}
static VOID NTAPI HubDereference(PVOID Context) {
  InterlockedDecrement(&((HUB_DEVICE *)Context)->InterfaceRefs);
}

static NTSTATUS NTAPI HubQuery(PVOID Context, ULONG Slot, MTK_CAMERA_SENSOR_INFO *Info) {
  HUB_DEVICE *D = Context;
  MTK_HUB *Hub;
  const MTK_SENSOR_DESC *S;
  uint32_t W, H, Stride, Bytes;
  NTSTATUS Status = STATUS_SUCCESS;
  ULONG I;
  if (!Info || Slot >= MTK_CAMERA_SLOTS || KeGetCurrentIrql() != PASSIVE_LEVEL) return STATUS_INVALID_PARAMETER;
  RtlZeroMemory(Info, sizeof(*Info));
  if (!NT_SUCCESS(WdfDeviceStopIdle(D->Device, TRUE))) return STATUS_DEVICE_NOT_READY;
  WdfWaitLockAcquire(D->Control, NULL);
  Hub = HubForSlot(D, Slot);
  if (!D->CoreReady) Status = STATUS_DEVICE_NOT_READY;
  else if (MtkCamHubMode(Hub, Slot, &W, &H, &Stride, &Bytes) != MtkHubOk) Status = STATUS_NO_SUCH_DEVICE;
  if (NT_SUCCESS(Status)) {
    S = Hub->Sensor[Slot].Desc;
    Info->SensorId = S->Id;
    for (I = 0; I + 1 < sizeof(Info->Name) && S->Name[I]; ++I) Info->Name[I] = S->Name[I];
    Info->Width = W; Info->Height = H; Info->Stride = Stride; Info->Bytes = Bytes;
    /* MediaTek packs 10-bit Bayer low bits first (pixfmt-mtisp-sbggr10.rst, linux-media, 2019-12-19). */
    Info->Layout = MtkIspRawPacked10;
    Info->Order = (MTK_ISP_BAYER)S->Bayer;
    Info->BlackLevel = 64; Info->WhiteLevel = 1023;
    Info->FrameInterval100ns = (ULONG)MtkSensorFrameInterval(S);
    MtkSensorAeLimits(S, &Info->Ae);
    {
      uint32_t Lines, Gain;
      MtkSensorInitialExposure(S, &Lines, &Gain);
      Info->InitialLines = Lines; Info->InitialGain = Gain;
    }
    for (I = 0; I < 9; ++I) Info->Ccm[I] = S->Ccm[I];
    Info->AwbGainR = S->D65GainR; Info->AwbGainB = S->D65GainB;
    /* The flash LED sits next to the rear camera. */
    Info->HasFlash = Slot == MTK_CAMERA_SLOT_REAR && D->Gpio[MtkHubLineFlash] != NULL;
    Info->FlashMaxMs = Info->HasFlash ? HUB_FLASH_MAX_MS : 0;
  }
  WdfWaitLockRelease(D->Control);
  WdfDeviceResumeIdle(D->Device);
  return Status;
}

static NTSTATUS NTAPI HubOpen(PVOID Context, ULONG Slot, MTK_CAMERA_FRAME_READY *Ready, PVOID ReadyContext,
                              PMTK_CAMERA_CLIENT *Client) {
  HUB_DEVICE *D = Context;
  MTK_HUB *Hub;
  uint32_t W, H, Stride, Bytes;
  NTSTATUS Status = STATUS_SUCCESS;
  if (!Client || Slot >= MTK_CAMERA_SLOTS || KeGetCurrentIrql() != PASSIVE_LEVEL) return STATUS_INVALID_PARAMETER;
  *Client = NULL;
  if (!NT_SUCCESS(WdfDeviceStopIdle(D->Device, TRUE))) return STATUS_DEVICE_NOT_READY;
  WdfWaitLockAcquire(D->Control, NULL);
  Hub = HubForSlot(D, Slot);
  if (!D->CoreReady) Status = STATUS_DEVICE_NOT_READY;
  else if (MtkCamHubMode(Hub, Slot, &W, &H, &Stride, &Bytes) != MtkHubOk)
    Status = STATUS_NO_SUCH_DEVICE;
  else if (D->Clients[Slot].Open) Status = STATUS_DEVICE_BUSY;
  if (NT_SUCCESS(Status)) {
    struct _MTK_CAMERA_CLIENT *C = &D->Clients[Slot];
    C->Device = D; C->Slot = Slot; C->Ready = Ready; C->ReadyContext = ReadyContext;
    C->Open = TRUE;
    *Client = C;
    ++D->Opens;
    HubDiagStage(D, MtkCameraHubStageOpened);
  }
  HubDiagEvent(D, MtkCameraHubEventOpen, (UCHAR)Slot, 0, Status, 0);
  HubDiagWrite(D, MtkCameraHubDiagInterface);
  WdfWaitLockRelease(D->Control);
  if (!NT_SUCCESS(Status)) WdfDeviceResumeIdle(D->Device);
  return Status;
}

/* LensList_main of the T70 Pro vendor HAL selects a single actuator per
 * sensor. The DT's camera_main_af address belongs to the Linux dispatcher.
 * Only the selected lens receives traffic while the rear slot owns AFVDD. */
static UCHAR HubLensAddress(ULONG SensorId) {
  switch (SensorId) {
    case OV13B10_SENSOR_ID: return HUB_DW9714;
    case OV13855_SENSOR_ID: return HUB_CN3969;
    default: return 0;
  }
}

static int HubLensMove(HUB_DEVICE *D, ULONG Position) {
  UCHAR Data[3];
  ULONG Bytes;
  if (D->Hub.Active != MTK_CAMERA_SLOT_REAR || !D->Hub.Sensor[0].Powered ||
      !D->Hub.Sensor[0].Desc || !D->Lens ||
      HubLensAddress(D->Hub.Sensor[0].Desc->Id) != D->Lens || Position > 1023) return 1;
  if (D->Lens == HUB_DW9714) {
    Data[0] = (UCHAR)(Position >> 4);
    Data[1] = (UCHAR)(Position << 4);
    Bytes = 2;
  } else {
    /* CN3969PAF_SetI2Cclient_Main and CN3969PAF_Ioctl_Main in mainaf.ko. */
    static const UCHAR Init[][2] = {{2, 2}, {6, 0x81}, {7, 0x39}};
    if (!D->LensMoved) {
      for (ULONG I = 0; I < sizeof(Init) / sizeof(Init[0]); ++I)
        if (HubTransfer(D, 0, D->Lens, Init[I], 2, NULL, 0)) return 1;
    }
    Data[0] = 3;
    Data[1] = (UCHAR)(Position >> 8);
    Data[2] = (UCHAR)Position;
    Bytes = 3;
  }
  if (HubTransfer(D, 0, D->Lens, Data, Bytes, NULL, 0)) return 1;
  D->LensMoved = TRUE;
  D->FocusPosition = Position;
  return 0;
}

/* Compare the same Bayer sites two pixels apart in the central half.
 * The hub hands the capture driver a little-endian packed RAW10 stream.
 * Use the ratio of absolute differences to brightness to limit AE drift. */
static ULONG HubFocusContrast(const UCHAR *Data, ULONG Width, ULONG Height, ULONG Stride) {
  ULONG Difference = 0, Brightness = 0;
  if (!Data || Width < 32 || Height < 32 || Width > 8192 || Height > 8192 ||
      Stride < (Width * 10 + 7) / 8) return 0;
  for (ULONG Y = Height / 4; Y < 3 * Height / 4; Y += 8) {
    const UCHAR *Row = Data + (SIZE_T)Y * Stride;
    for (ULONG X = (Width / 4) & ~3U; X < 3 * Width / 4; X += 8) {
      const UCHAR *Group = Row + (X / 4) * 5;
      ULONG A = Group[0] | ((Group[1] & 3U) << 8);
      ULONG B = (Group[2] >> 4) | ((Group[3] & 63U) << 4);
      Difference += A > B ? A - B : B - A;
      Brightness += A + B;
    }
  }
  return Brightness ? (ULONG)(((ULONGLONG)Difference << 16) / Brightness) : 0;
}

static void HubFocusFrame(HUB_DEVICE *D, const UCHAR *Data) {
  ULONG Score, Next;
  if (!D->Lens || D->FocusFailed || !D->InD0 || D->Hub.Active != MTK_CAMERA_SLOT_REAR) return;
  /* A timed flash changes the contrast measurement and may be exposing a
   * still. Hold position until the pulse and two subsequent frames pass. */
  if (D->FlashTimed) {
    D->FocusWait = 2;
    D->FocusDropFrames = 0;
    return;
  }
  if (D->FocusWait) {
    --D->FocusWait;
    return;
  }
  Score = HubFocusContrast(Data, D->Hub.Stream.Width, D->Hub.Stream.Height, D->Hub.Stream.Stride);
  if (D->FocusDone) {
    /* Track the settled image instead of a transient peak during the
     * sweep. Reject black/flat frames and short disturbances. */
    if (!Score) {
      D->FocusDropFrames = 0;
      return;
    }
    if (!D->FocusReference) D->FocusReference = Score;
    if (D->FocusCooldown) {
      --D->FocusCooldown;
      D->FocusDropFrames = 0;
      return;
    }
    if (Score * 4U >= D->FocusReference * 3U) {
      D->FocusDropFrames = 0;
      if (Score > D->FocusReference)
        D->FocusReference += (Score - D->FocusReference) / 8U;
      return;
    }
    if (++D->FocusDropFrames < 8U) return;
    D->FocusDropFrames = 0;
    D->FocusHome = D->FocusPosition;
    D->FocusFloor = Score;
    D->FocusBest = D->FocusHome;
    D->FocusScore = Score;
    D->FocusDone = FALSE;
    Next = 128;
  } else if (!D->LensMoved) {
    if (!Score) return;
    Next = 128;
  } else {
    if (Score > D->FocusScore) {
      D->FocusScore = Score;
      D->FocusBest = D->FocusPosition;
    }
    if (D->FocusPosition < 896) {
      Next = D->FocusPosition + 128;
    } else {
      /* A change of scene can lower contrast everywhere. Return to the
       * last lock unless the new position improves the score by 10%. */
      Next = D->FocusHome && D->FocusScore * 10U <= D->FocusFloor * 11U ?
          D->FocusHome : D->FocusBest;
      D->FocusBest = Next;
      D->FocusReference = 0;
      D->FocusCooldown = 30;
      D->FocusDone = TRUE;
    }
  }
  if (Next != D->FocusPosition && HubLensMove(D, Next)) {
    HubDiagEvent(D, MtkCameraHubEventFocus, 0, D->Lens, STATUS_DEVICE_HARDWARE_ERROR, Next);
    D->FocusDone = D->FocusFailed = TRUE;
  } else if (D->FocusDone) {
    HubDiagEvent(D, MtkCameraHubEventFocus, 0, D->Lens, STATUS_SUCCESS, Next);
  }
  D->FocusWait = 2;
}

/* Under Control. */
static NTSTATUS HubStopLocked(HUB_DEVICE *D) {
  NTSTATUS Status;
  LONG Slot = D->Hub.Active;
  uint32_t Published = D->Hub.Published;
  if (Slot < 0) return STATUS_SUCCESS;
  HubFlashLocked(D, FALSE, 0);
  InterlockedExchange(&D->ActiveSlot, -1);
  if (D->LensMoved && HubLensMove(D, 128))
    HubDiagEvent(D, MtkCameraHubEventFocus, 0, D->Lens, STATUS_DEVICE_HARDWARE_ERROR, 128);
  D->Lens = 0;
  D->LensMoved = FALSE;
  Status = HubStatus(MtkCamHubStop(&D->Hub));
  ++D->Stops;
  if (D->Hub.Soc.CaptureErrors)
    HubDiagEvent(D, MtkCameraHubEventCamsv, (UCHAR)Slot, 0, Status, D->Hub.Soc.CaptureErrors);
  HubDiagEvent(D, MtkCameraHubEventStop, (UCHAR)Slot, 0, Status, Published);
  HubDiagWrite(D, MtkCameraHubDiagStop);
  return Status;
}

#if defined(MTK_CAMERA_NATIVE_ISP)
static NTSTATUS HubAcquirePowerToken(HUB_DEVICE *D);
static NTSTATUS HubReleaseMainIdlePower(HUB_DEVICE *D);

static NTSTATUS HubStopMainLocked(HUB_DEVICE *D, ULONG Slot) {
  ULONG Engine = HubEngineForSlot(D, Slot);
  MTK_HUB *Hub = HubForSlot(D, Slot);
  NTSTATUS Status;
  LONG Active = Hub->Active;
  uint32_t Published = Hub->Published;
  if (Active < 0) return STATUS_SUCCESS;
  if ((ULONG)Active != Slot) return STATUS_INVALID_DEVICE_STATE;
  if (Slot == MTK_CAMERA_SLOT_REAR) {
    HubFlashLocked(D, FALSE, 0);
    if (D->LensMoved && HubLensMove(D, 128))
      HubDiagEvent(D, MtkCameraHubEventFocus, 0, D->Lens, STATUS_DEVICE_HARDWARE_ERROR, 128);
    D->Lens = 0;
    D->LensMoved = FALSE;
  }
  InterlockedExchange(&D->MainActiveSlot[Engine], -1);
  Status = HubStatus(MtkCamHubStop(Hub));
  if (NT_SUCCESS(Status)) Status = HubReleaseMainIdlePower(D);
  ++D->Stops;
  HubDiagEvent(D, MtkCameraHubEventStop, (UCHAR)Slot, (UCHAR)Engine, Status, Published);
  HubDiagWrite(D, MtkCameraHubDiagStop);
  return Status;
}
#endif

static NTSTATUS HubEnsureBuffers(HUB_DEVICE *D, ULONG Slot);
static BOOLEAN HubDiscardIdleRing(HUB_DEVICE *D);

typedef struct {
  ULONG Offset, Length, Buffers;
} HUB_DMA_TAIL;

/* The OV13855 timing generator measured an extra line. Mark only the
 * padding after the intended image and its separate DMA header. A changed
 * byte there establishes a write beyond both programmed outputs without
 * reading or storing any camera pixels. */
static HUB_DMA_TAIL HubMarkDmaTail(HUB_DEVICE *D, ULONG Slot) {
  HUB_DMA_TAIL Tail = {0};
  uint32_t Width, Height, Stride, Bytes;
  if (Slot != MTK_CAMERA_SLOT_REAR ||
      MtkCamHubMode(&D->Hub, Slot, &Width, &Height, &Stride, &Bytes) != MtkHubOk ||
      D->Hub.Sensor[Slot].Desc->Id != OV13855_SENSOR_ID ||
      MtkCamHubDmaBytes(Bytes) >= D->BufferBytes)
    return Tail;

  Tail.Offset = (ULONG)MtkCamHubDmaBytes(Bytes);
  Tail.Length = D->BufferBytes - Tail.Offset;
  if (Tail.Length > Stride) Tail.Length = Stride;
  if (Tail.Length > PAGE_SIZE) Tail.Length = PAGE_SIZE;
  HubLock(D);
  for (ULONG I = 0; I < D->Hub.BufferCount; ++I)
    if (D->Hub.Buffer[I].State != MtkHubBufferClient) Tail.Buffers |= 1u << I;
  HubUnlock(D);
  for (ULONG I = 0; I < D->BufferCount; ++I) {
    if (!(Tail.Buffers & (1u << I))) continue;
    UCHAR *Guard = D->BufferVa[I] + Tail.Offset;
    for (ULONG J = 0; J < Tail.Length; ++J) Guard[J] = (J & 1u) ? 0x5Au : 0xA5u;
    HubCacheMaintain(D, Guard, Tail.Length);
  }
  return Tail;
}

static ULONG HubCountChangedDmaTail(HUB_DEVICE *D, const HUB_DMA_TAIL *Tail) {
  ULONG Changed = 0;
  for (ULONG I = 0; I < D->BufferCount; ++I) {
    if (!(Tail->Buffers & (1u << I))) continue;
    UCHAR *Guard = D->BufferVa[I] + Tail->Offset;
    HubCacheInvalidate(D, Guard, Tail->Length);
    for (ULONG J = 0; J < Tail->Length; ++J)
      Changed += Guard[J] != ((J & 1u) ? 0x5Au : 0xA5u);
  }
  return Changed;
}

#if defined(MTK_CAMERA_NATIVE_ISP)
static NTSTATUS HubEnsureMainBuffers(HUB_DEVICE *D);

/* Native streams own independent core, interrupt, frame event and DMA state.
 * The device control lock serializes transitions but is never held by either
 * ISR/DPC, so an active peer continues to deliver frames during this call. */
static NTSTATUS HubStartMainLocked(PMTK_CAMERA_CLIENT Client, BOOLEAN Recovering) {
  HUB_DEVICE *D = Client->Device;
  ULONG Engine = HubEngineForSlot(D, Client->Slot);
  MTK_HUB *Hub = HubForSlot(D, Client->Slot);
  NTSTATUS Status;
  if (!D->MainLinked) return STATUS_NOT_SUPPORTED;
  if (!Client->Open || !D->CoreReady) return STATUS_INVALID_DEVICE_STATE;
  if (!D->InD0) return STATUS_DEVICE_NOT_READY;
  if (D->MainQuarantined) return STATUS_DEVICE_HARDWARE_ERROR;
  uint32_t Width, Height, Stride, Bytes;
  if (MtkCamHubMode(Hub, Client->Slot, &Width, &Height, &Stride, &Bytes) != MtkHubOk)
    return STATUS_NO_SUCH_DEVICE;
  if (Hub->Active == (int)Client->Slot) return STATUS_SUCCESS;
  if (Hub->Active >= 0) return STATUS_DEVICE_BUSY;
  Status = HubEnsureMainBuffers(D);
  if (!NT_SUCCESS(Status)) {
    ++D->StartFailures;
    HubDiagFail(D, MtkCameraHubStageBuffers, Status);
    HubDiagWrite(D, MtkCameraHubDiagStartFailed);
    return Status;
  }
  Status = HubAcquirePowerToken(D);
  if (!NT_SUCCESS(Status)) {
    ++D->StartFailures;
    HubDiagFail(D, MtkCameraHubStageLease, Status);
    HubDiagWrite(D, MtkCameraHubDiagStartFailed);
    return Status;
  }
  if (!Recovering) {
    D->MainRestarted[Engine] = FALSE;
    D->MainSequenceBase[Engine] = 0;
  }
  D->StartingSlotBit = 1u << Client->Slot;
  KeClearEvent(&D->MainFrameEvent[Engine]);
  InterlockedExchange(&D->MainIrqFault[Engine], 0);
  InterlockedExchange(&D->MainOutputFault[Engine], HubOutputClean);
  Hub->Soc.StartFbcValid = 0;
  ++D->Starts;
  MTK_HUB_STATUS R = MtkCamHubStart(Hub, Client->Slot);
  D->StartingSlotBit = 0;
  Status = HubStatus(R);
  if (R == MtkHubOk) {
    InterlockedExchange(&D->MainActiveSlot[Engine], (LONG)Client->Slot);
    if (Client->Slot == MTK_CAMERA_SLOT_REAR && D->I2cCount >= HUB_LENS_I2C) {
      D->Lens = HubLensAddress(Hub->Sensor[Client->Slot].Desc->Id);
      D->LensMoved = D->FocusDone = D->FocusFailed = FALSE;
      D->FocusDropFrames = D->FocusReference = D->FocusCooldown = 0;
      D->FocusFloor = D->FocusHome = D->FocusPosition = D->FocusScore = 0;
      D->FocusBest = 128; D->FocusWait = 2;
    }
    D->StreamedSlots |= 1u << Client->Slot;
    HubDiagStage(D, MtkCameraHubStageFrame);
  } else {
    ++D->StartFailures;
    HubDiagFail(D, MtkCameraHubStageCoreBase + Hub->FailedStage, Status);
    /* A failed start may have retired all its power and DMA state. */
    NTSTATUS Cleanup = HubReleaseMainIdlePower(D);
    if (!NT_SUCCESS(Cleanup)) Status = Cleanup;
  }
  HubDiagEvent(D, MtkCameraHubEventStart, (UCHAR)Client->Slot, (UCHAR)R, Status,
               Hub->Route[Client->Slot].Port | (Engine << 16));
  HubDiagWrite(D, R == MtkHubOk ? MtkCameraHubDiagStart : MtkCameraHubDiagStartFailed);
  return Status;
}
#endif

/* Control protects the complete hardware transition. */
static NTSTATUS HubStartLocked(PMTK_CAMERA_CLIENT Client, BOOLEAN Recovering) {
  HUB_DEVICE *D = Client->Device;
  MTK_HUB_STATUS R;
  NTSTATUS Status;
#if defined(MTK_CAMERA_NATIVE_ISP)
  if (D->MainIspAssigned) return HubStartMainLocked(Client, Recovering);
#else
  if (D->MainIspAssigned) return STATUS_NOT_SUPPORTED;
#endif
  if (!Client->Open || !D->CoreReady) {
    Status = STATUS_INVALID_DEVICE_STATE;
  } else if (!D->InD0) {
    Status = STATUS_DEVICE_NOT_READY;
  } else if (D->Hub.Active == (int)Client->Slot) {
    Status = STATUS_SUCCESS;
  } else if (D->Hub.Active >= 0) {
    Status = STATUS_DEVICE_BUSY;
  } else {
    Status = HubEnsureBuffers(D, Client->Slot);
    if (!NT_SUCCESS(Status)) {
      ++D->StartFailures;
      HubDiagFail(D, MtkCameraHubStageBuffers, Status);
      HubDiagWrite(D, MtkCameraHubDiagStartFailed);
      return Status;
    }
    if (!Recovering) {
      D->Restarted = FALSE;
      D->SequenceBase = 0;
    }
    D->StartingSlotBit = 1u << Client->Slot;
    const ULONG RegisterBytes = MTK_CAM_SNAPSHOT_ENTRIES * sizeof(MTK_CAM_REGISTER);
    BOOLEAN RetriedWithSnapshot = FALSE;
    HUB_DMA_FAULT_RECORD DmaFault = {.Version = 1, .Size = sizeof(DmaFault), .Slot = Client->Slot};
    for (ULONG Attempt = 0; ; ++Attempt) {
      HUB_DMA_TAIL Tail = HubMarkDmaTail(D, Client->Slot);
      KeClearEvent(&D->FrameEvent);
      D->LastIrqFault = HubDmaTimelineOk;
      D->Hub.Soc.StartFbcValid = 0;
      ++D->Starts;
      R = MtkCamHubStart(&D->Hub, Client->Slot);
      Status = HubStatus(R);
      if (R != MtkHubOk || !(D->StreamedSlots & (1u << Client->Slot))) {
        for (UCHAR I = 0; I < MtkCamFbcStartSteps; ++I)
          if (D->Hub.Soc.StartFbcValid & (1u << I))
            HubDiagEvent(D, MtkCameraHubEventFbcStartup, (UCHAR)Client->Slot,
                         (UCHAR)(I | (Attempt << 4)), Status, D->Hub.Soc.StartFbc[I]);
      }
      if (D->LastIrqFault)
        HubDiagEvent(D, MtkCameraHubEventDmaTimeline, (UCHAR)Client->Slot, (UCHAR)Attempt,
                     Status, (uint32_t)D->LastIrqFault);
      /* A first-frame failure goes through Stop and fences the ISR.
       * A failure before capture could still have the last attempt's sample. */
      if (R != MtkHubOk && D->Hub.FailedStage == MtkHubStageFirstFrame) {
        DmaFault.Attempts[Attempt] = D->Hub.Soc.FirstDmaFault;
        if (Tail.Buffers && DmaFault.Attempts[Attempt].InterruptStatus &&
            !D->Hub.Soc.PowerStarted && !D->Hub.Soc.Powered) {
          ULONG Changed = HubCountChangedDmaTail(D, &Tail);
          HubDiagEvent(D, MtkCameraHubEventDmaTail, (UCHAR)Client->Slot, (UCHAR)Attempt,
                       STATUS_SUCCESS, Tail.Length << 16 | Changed);
        }
      }
      /* An IMGO fault may consume the first output without DONE. Give
       * normal frames the whole wait first. Only retry a frame timeout
       * after the first attempt has fenced the ISR and DPC, stopped the
       * sensor and completely released CAM power. */
      if (R != MtkHubNoFrame || (!(D->Hub.Soc.CaptureErrors & MTK_CAM_SV_IMGO_ERROR) && !D->LastIrqFault) ||
          Recovering || Attempt != 0 || D->Hub.Soc.PowerStarted || D->Hub.Soc.Powered ||
          D->Hub.Sensor[Client->Slot].Powered || D->Hub.Sensor[Client->Slot].PowerDirty ||
          D->Hub.ClockOn[Client->Slot])
        break;
      ++D->StartFailures;
      if (D->Hub.RegistersValid) {
        RtlCopyMemory(&D->Hub.Registers[MTK_CAM_SNAPSHOT_ENTRIES], D->Hub.Registers, RegisterBytes);
        RetriedWithSnapshot = TRUE;
      }
      HubDiagEvent(D, MtkCameraHubEventCamsv, (UCHAR)Client->Slot, 1, Status, D->Hub.Soc.CaptureErrors);
    }
    D->StartingSlotBit = 0;
    if (R == MtkHubOk) {
      D->Lens = Client->Slot == MTK_CAMERA_SLOT_REAR && D->I2cCount >= HUB_LENS_I2C ?
          HubLensAddress(D->Hub.Sensor[0].Desc->Id) : 0;
      D->LensMoved = D->FocusDone = D->FocusFailed = FALSE;
      D->FocusDropFrames = D->FocusReference = D->FocusCooldown = 0;
      D->FocusFloor = D->FocusHome = 0;
      D->FocusPosition = D->FocusScore = 0;
      D->FocusBest = 128;
      D->FocusWait = 2;
      InterlockedExchange(&D->ActiveSlot, (LONG)Client->Slot);
      if (!(D->StreamedSlots & (1u << Client->Slot))) {
        uint32_t Sizes[2] = {0};
        unsigned Valid = MtkCamSocFrameSizes(&D->Hub.Soc, Sizes);
        for (UCHAR I = 0; I < 2; ++I)
          if (Valid & (1u << I))
            HubDiagEvent(D, MtkCameraHubEventGeometry, (UCHAR)Client->Slot, I, STATUS_SUCCESS, Sizes[I]);
      }
      D->StreamedSlots |= 1u << Client->Slot;
      /* Start waited for a frame written by the camera DMA. */
      HubDiagStage(D, MtkCameraHubStageFrame);
    } else {
      ++D->StartFailures;
      if (D->Hub.FailedStage == MtkHubStageFirstFrame && D->Hub.Soc.CaptureErrors)
        HubDiagEvent(D, MtkCameraHubEventCamsv, (UCHAR)Client->Slot, 0, Status, D->Hub.Soc.CaptureErrors);
      HubDiagFail(D, MtkCameraHubStageCoreBase + D->Hub.FailedStage, Status);
      if (D->Hub.RegistersValid)
        HubSetValue(D, HubRegistersValueName, D->Hub.Registers, RetriedWithSnapshot ? 2u * RegisterBytes : RegisterBytes);
      else if (RetriedWithSnapshot)
        HubSetValue(D, HubRegistersValueName, &D->Hub.Registers[MTK_CAM_SNAPSHOT_ENTRIES], RegisterBytes);
    }
    if (DmaFault.Attempts[0].InterruptStatus || DmaFault.Attempts[1].InterruptStatus) {
      DmaFault.MsSinceBoot = HubNowMs();
      DmaFault.Starts = D->Starts;
      (void)HubSetValue(D, HubDmaFaultValueName, &DmaFault, sizeof(DmaFault));
    }
    HubDiagEvent(D, MtkCameraHubEventStart, (UCHAR)Client->Slot, (UCHAR)R, Status,
                 D->Hub.Route[Client->Slot].Port | (MtkCamsvConfig[D->Camsv].Mux << 16) | (MTK_CAMERA_HUB_DIAG_LAYOUT << 24));
    HubDiagWrite(D, R == MtkHubOk ? MtkCameraHubDiagStart : MtkCameraHubDiagStartFailed);
  }
  return Status;
}

static NTSTATUS NTAPI HubStart(PMTK_CAMERA_CLIENT Client) {
  if (!Client || !Client->Device || KeGetCurrentIrql() != PASSIVE_LEVEL) return STATUS_INVALID_PARAMETER;
  HUB_DEVICE *D = Client->Device;
  WdfWaitLockAcquire(D->Control, NULL);
  NTSTATUS Status = HubStartLocked(Client, FALSE);
  WdfWaitLockRelease(D->Control);
  return Status;
}

#if defined(MTK_CAMERA_NATIVE_ISP)
static NTSTATUS HubRecoverMainOutput(PMTK_CAMERA_CLIENT Client) {
  HUB_DEVICE *D = Client->Device;
  ULONG Engine = HubEngineForSlot(D, Client->Slot);
  MTK_HUB *Hub = HubForSlot(D, Client->Slot);
  NTSTATUS Status = STATUS_SUCCESS;
  WdfWaitLockAcquire(D->Control, NULL);
  if (!D->CoreReady || !D->InD0 || !Client->Open || Hub->Active != (int)Client->Slot) {
    Status = STATUS_DEVICE_NOT_READY;
  } else if (HubReadInterlocked(&D->MainOutputFault[Engine])) {
    KeClearEvent(&D->MainFrameEvent[Engine]);
    if (HubReadInterlocked(&D->MainOutputFault[Engine]) &&
        (HubReadInterlocked(&D->MainIrqFault[Engine]) ||
         KeWaitForSingleObject(&D->MainFrameEvent[Engine], Executive, KernelMode, FALSE,
             &(LARGE_INTEGER){.QuadPart = -(LONGLONG)MTK_HUB_FRAME_WAIT_US * 10}) != STATUS_SUCCESS) &&
        HubReadInterlocked(&D->MainOutputFault[Engine])) {
      ULONG Lines = Hub->Sensor[Client->Slot].Lines;
      ULONG Gain = Hub->Sensor[Client->Slot].Gain * 16u;
      BOOLEAN Torch = Client->Slot == MTK_CAMERA_SLOT_REAR &&
          D->Hub.Lines[MtkHubLineFlash] && !D->FlashTimed;
      uint64_t Sequence = Hub->Sequence;
      Status = HubStopMainLocked(D, Client->Slot);
      if (NT_SUCCESS(Status) && !D->MainRestarted[Engine]) {
        D->MainRestarted[Engine] = TRUE;
        D->MainSequenceBase[Engine] = Sequence;
        Status = HubStartMainLocked(Client, TRUE);
        if (NT_SUCCESS(Status) && Lines && Gain) {
          if (MtkCamHubSetExposure(Hub, Lines, Gain) != MtkHubOk)
            HubDiagEvent(D, MtkCameraHubEventExposure, (UCHAR)Client->Slot, 0,
                         STATUS_DEVICE_PROTOCOL_ERROR, Lines);
          if (Torch) HubFlashLocked(D, TRUE, 0);
        }
      } else if (NT_SUCCESS(Status)) Status = STATUS_IO_TIMEOUT;
    }
  }
  WdfWaitLockRelease(D->Control);
  return Status;
}
#endif

/* Run only on the passive capture worker. A good frame cancels recovery.
 * When no DONE follows the error, reset the stream with the usual DMA and
 * interrupt fences. A held frame remains owned by its original client. */
static NTSTATUS HubRecoverOutput(PMTK_CAMERA_CLIENT Client) {
  HUB_DEVICE *D = Client->Device;
#if defined(MTK_CAMERA_NATIVE_ISP)
  if (D->MainIspAssigned) return HubRecoverMainOutput(Client);
#endif
  NTSTATUS Status = STATUS_SUCCESS;
  WdfWaitLockAcquire(D->Control, NULL);
  if (!D->CoreReady || !D->InD0 || !Client->Open || D->Hub.Active != (int)Client->Slot) {
    Status = STATUS_DEVICE_NOT_READY;
  } else if (InterlockedCompareExchange(&D->OutputFault, 0, 0)) {
    KeClearEvent(&D->FrameEvent);
    if (HubReadInterlocked(&D->OutputFault) &&
        (HubReadInterlocked(&D->IrqFault) || HubWaitFrame(D, MTK_HUB_FRAME_WAIT_US)) &&
        HubReadInterlocked(&D->OutputFault)) {
      const ULONG Lines = D->Hub.Sensor[Client->Slot].Lines;
      const ULONG Gain = D->Hub.Sensor[Client->Slot].Gain * 16u;
      const BOOLEAN Torch = D->Hub.Lines[MtkHubLineFlash] && !D->FlashTimed;
      const ULONG Errors = D->Hub.Soc.CaptureErrors;
      const LONG Timeline = HubReadInterlocked(&D->IrqFault);
      if (Timeline)
        HubDiagEvent(D, MtkCameraHubEventDmaTimeline, (UCHAR)Client->Slot, 2,
                     STATUS_DEVICE_HARDWARE_ERROR, (uint32_t)Timeline);
      Status = HubStopLocked(D);
      if (Status == STATUS_SUCCESS && !D->Restarted) {
        D->Restarted = TRUE;
        D->SequenceBase = D->Hub.Sequence;
        HubDiagEvent(D, MtkCameraHubEventCamsv, (UCHAR)Client->Slot, 2, STATUS_IO_TIMEOUT, Errors);
        Status = HubStartLocked(Client, TRUE);
        if (Status == STATUS_SUCCESS && Lines && Gain) {
          if (MtkCamHubSetExposure(&D->Hub, Lines, Gain) != MtkHubOk)
            HubDiagEvent(D, MtkCameraHubEventExposure, (UCHAR)Client->Slot, 0, STATUS_DEVICE_PROTOCOL_ERROR, Lines);
          if (Torch) HubFlashLocked(D, TRUE, 0);
        }
      } else if (Status == STATUS_SUCCESS) {
        Status = STATUS_IO_TIMEOUT;
      }
    }
  }
  WdfWaitLockRelease(D->Control);
  return Status;
}

static NTSTATUS NTAPI HubAcquireFrame(PMTK_CAMERA_CLIENT Client, MTK_CAMERA_FRAME *Frame) {
  HUB_DEVICE *D;
  uint32_t Index, Bytes, Dropped, Lines, Gain;
  uint64_t Sequence;
  int64_t Time;
  MTK_HUB_STATUS R;
  if (!Client || !Client->Device || !Frame || KeGetCurrentIrql() > DISPATCH_LEVEL) return STATUS_INVALID_PARAMETER;
  D = Client->Device;
#if defined(MTK_CAMERA_NATIVE_ISP)
  if (D->MainIspAssigned) {
    ULONG Engine = HubEngineForSlot(D, Client->Slot);
    MTK_HUB *Hub = HubForSlot(D, Client->Slot);
    if (InterlockedCompareExchange(&D->MainActiveSlot[Engine], 0, 0) != (LONG)Client->Slot)
      return STATUS_NO_MORE_ENTRIES;
    if (KeGetCurrentIrql() == PASSIVE_LEVEL &&
        InterlockedCompareExchange(&D->MainOutputFault[Engine], 0, 0)) {
      NTSTATUS Recover = HubRecoverMainOutput(Client);
      if (!NT_SUCCESS(Recover)) return Recover;
    }
    if (InterlockedCompareExchange(&D->MainOutputFault[Engine], 0, 0)) return STATUS_IO_TIMEOUT;
    R = MtkCamHubAcquire(Hub, Client->Slot, &Index, &Bytes, &Sequence, &Time, &Dropped, &Lines, &Gain);
    if (R != MtkHubOk) return HubStatus(R);
    Frame->Data = D->MainBufferVa[Engine][Index];
    Frame->Bytes = Bytes; Frame->Index = Index;
    Frame->Sequence = D->MainSequenceBase[Engine] + Sequence;
    Frame->Qpc = Time; Frame->Dropped = Dropped; Frame->Lines = Lines; Frame->Gain = Gain;
    if (Client->Slot == MTK_CAMERA_SLOT_REAR && KeGetCurrentIrql() == PASSIVE_LEVEL) {
      LONGLONG TryLock = 0;
      if (WdfWaitLockAcquire(D->Control, &TryLock) == STATUS_SUCCESS) {
        HubFocusFrame(D, Frame->Data);
        WdfWaitLockRelease(D->Control);
      }
    }
    InterlockedIncrement((volatile LONG *)&D->Acquired);
    return STATUS_SUCCESS;
  }
#endif
  if (InterlockedCompareExchange(&D->ActiveSlot, 0, 0) != (LONG)Client->Slot) return STATUS_NO_MORE_ENTRIES;
  if (KeGetCurrentIrql() == PASSIVE_LEVEL && InterlockedCompareExchange(&D->OutputFault, 0, 0)) {
    NTSTATUS Status = HubRecoverOutput(Client);
    if (Status != STATUS_SUCCESS) return Status;
  }
  if (HubReadInterlocked(&D->IrqFault)) return STATUS_NO_MORE_ENTRIES;
  R = MtkCamHubAcquire(&D->Hub, Client->Slot, &Index, &Bytes, &Sequence, &Time, &Dropped, &Lines, &Gain);
  if (R != MtkHubOk) return HubStatus(R);
  Frame->Data = D->BufferVa[Index];
  Frame->Bytes = Bytes;
  if (Client->Slot == MTK_CAMERA_SLOT_REAR && KeGetCurrentIrql() == PASSIVE_LEVEL) {
    WdfWaitLockAcquire(D->Control, NULL);
    HubFocusFrame(D, Frame->Data);
    WdfWaitLockRelease(D->Control);
  }
  Frame->Index = Index;
  Frame->Sequence = D->SequenceBase + Sequence;
  Frame->Qpc = Time;
  Frame->Dropped = Dropped;
  Frame->Lines = Lines;
  Frame->Gain = Gain;
  InterlockedIncrement((volatile LONG *)&D->Acquired);
  return STATUS_SUCCESS;
}

static VOID NTAPI HubReleaseFrame(PMTK_CAMERA_CLIENT Client, ULONG Index) {
  if (!Client || !Client->Device || KeGetCurrentIrql() > DISPATCH_LEVEL) return;
  MtkCamHubRelease(HubForSlot(Client->Device, Client->Slot), Client->Slot, Index);
}

static NTSTATUS NTAPI HubSetExposure(PMTK_CAMERA_CLIENT Client, ULONG Lines, ULONG Gain) {
  HUB_DEVICE *D;
  NTSTATUS Status;
  if (!Client || !Client->Device || KeGetCurrentIrql() != PASSIVE_LEVEL) return STATUS_INVALID_PARAMETER;
  D = Client->Device;
  WdfWaitLockAcquire(D->Control, NULL);
#if defined(MTK_CAMERA_NATIVE_ISP)
  MTK_HUB *Hub = HubForSlot(D, Client->Slot);
  if (!Client->Open || Hub->Active != (int)Client->Slot) Status = STATUS_INVALID_DEVICE_STATE;
  else Status = HubStatus(MtkCamHubSetExposure(Hub, Lines, Gain));
#else
  if (!Client->Open || D->Hub.Active != (int)Client->Slot) Status = STATUS_INVALID_DEVICE_STATE;
  else Status = HubStatus(MtkCamHubSetExposure(&D->Hub, Lines, Gain));
#endif
  if (!NT_SUCCESS(Status)) HubDiagEvent(D, MtkCameraHubEventExposure, (UCHAR)Client->Slot, 0, Status, Lines);
  WdfWaitLockRelease(D->Control);
  return Status;
}

static NTSTATUS NTAPI HubSetFlash(PMTK_CAMERA_CLIENT Client, BOOLEAN On, ULONG TimeoutMs) {
  HUB_DEVICE *D;
  NTSTATUS Status;
  if (!Client || !Client->Device || KeGetCurrentIrql() != PASSIVE_LEVEL) return STATUS_INVALID_PARAMETER;
  D = Client->Device;
  if (Client->Slot != MTK_CAMERA_SLOT_REAR || !D->Gpio[MtkHubLineFlash]) return STATUS_NOT_SUPPORTED;
  if (TimeoutMs > HUB_FLASH_MAX_MS) return STATUS_INVALID_PARAMETER;
  WdfWaitLockAcquire(D->Control, NULL);
  Status = Client->Open ? HubFlashLocked(D, On, On ? TimeoutMs : 0) : STATUS_INVALID_DEVICE_STATE;
  HubDiagEvent(D, MtkCameraHubEventFlash, (UCHAR)Client->Slot, On ? 1 : 0, Status, TimeoutMs);
  HubDiagWrite(D, MtkCameraHubDiagFlash);
  WdfWaitLockRelease(D->Control);
  return Status;
}

static NTSTATUS NTAPI HubStop(PMTK_CAMERA_CLIENT Client) {
  HUB_DEVICE *D;
  NTSTATUS Status = STATUS_SUCCESS;
  if (!Client || !Client->Device || KeGetCurrentIrql() != PASSIVE_LEVEL) return STATUS_INVALID_PARAMETER;
  D = Client->Device;
  WdfWaitLockAcquire(D->Control, NULL);
#if defined(MTK_CAMERA_NATIVE_ISP)
  if (D->MainIspAssigned) {
    if (Client->Slot == MTK_CAMERA_SLOT_REAR) HubFlashLocked(D, FALSE, 0);
    if (HubForSlot(D, Client->Slot)->Active == (int)Client->Slot)
      Status = HubStopMainLocked(D, Client->Slot);
    WdfWaitLockRelease(D->Control);
    return Status;
  }
#endif
  if (Client->Slot == MTK_CAMERA_SLOT_REAR) HubFlashLocked(D, FALSE, 0);
  if (D->Hub.Active == (int)Client->Slot) Status = HubStopLocked(D);
  WdfWaitLockRelease(D->Control);
  return Status;
}

static VOID NTAPI HubClose(PMTK_CAMERA_CLIENT Client) {
  HUB_DEVICE *D;
  uint32_t Held = 0;
  if (!Client || !Client->Device || KeGetCurrentIrql() != PASSIVE_LEVEL) return;
  D = Client->Device;
  WdfWaitLockAcquire(D->Control, NULL);
  MTK_HUB *Hub = HubForSlot(D, Client->Slot);
  if (Client->Slot == MTK_CAMERA_SLOT_REAR) HubFlashLocked(D, FALSE, 0);
  if (Hub->Active == (int)Client->Slot) {
#if defined(MTK_CAMERA_NATIVE_ISP)
    if (D->MainIspAssigned) (void)HubStopMainLocked(D, Client->Slot);
    else
#endif
      (void)HubStopLocked(D);
  }
  /* Release the closing client's frames from its own ring. */
  if (D->CoreReady)
    for (uint32_t I = 0; I < Hub->BufferCount; ++I)
      if (MtkCamHubRelease(Hub, Client->Slot, I) == MtkHubOk) ++Held;
  BOOLEAN WasOpen = Client->Open;
  Client->Open = FALSE;
  Client->Ready = NULL;
  Client->ReadyContext = NULL;
  ++D->Closes;
#if defined(MTK_CAMERA_NATIVE_ISP)
  if (!D->MainIspAssigned)
#endif
    if (D->CoreReady && D->Hub.Active < 0 && !D->BuffersReserved)
      (void)HubDiscardIdleRing(D);
  HubDiagEvent(D, MtkCameraHubEventClose, (UCHAR)Client->Slot,
               (UCHAR)HubEngineForSlot(D, Client->Slot), STATUS_SUCCESS, Held);
  HubDiagWrite(D, MtkCameraHubDiagInterface);
  WdfWaitLockRelease(D->Control);
  if (WasOpen) WdfDeviceResumeIdle(D->Device);
}

/* ---- SPM CAM lease ---------------------------------------------------------- */

static NTSTATUS HubSpmQueryRemove(WDFIOTARGET Target) {
  UNREFERENCED_PARAMETER(Target);
  /* The lease and the camera clocks depend on it while the hub runs. */
  return STATUS_DEVICE_BUSY;
}

static NTSTATUS HubAcquirePowerToken(HUB_DEVICE *D) {
  if (D->LeaseHeld) return STATUS_SUCCESS;
  if (!D->SpmQueried) return STATUS_DEVICE_NOT_READY;
  NTSTATUS Status = D->Spm.Acquire(D->Spm.Header.Context, &D->Token);
  D->LeaseStatus = Status;
  if (!NT_SUCCESS(Status)) {
    HubDiagEvent(D, MtkCameraHubEventLease, 0xFF, 2, Status, 0);
    return Status;
  }
  D->LeaseHeld = TRUE;
  return STATUS_SUCCESS;
}

static NTSTATUS HubAcquireLease(HUB_DEVICE *D) {
  PWSTR Paths = NULL;
  UNICODE_STRING Name;
  WDF_IO_TARGET_OPEN_PARAMS Params;
  WDF_OBJECT_ATTRIBUTES Attributes;
  NTSTATUS Status = IoGetDeviceInterfaces(&GUID_DEVINTERFACE_MTK_CAM_POWER, NULL, 0, &Paths);
  if (!NT_SUCCESS(Status)) return Status;
  if (!Paths || !*Paths) {
    Status = STATUS_DEVICE_NOT_READY;
  } else {
    RtlInitUnicodeString(&Name, Paths);
    if (Paths[Name.Length / sizeof(WCHAR) + 1]) {
      Status = STATUS_DEVICE_CONFIGURATION_ERROR;
    } else {
      WDF_OBJECT_ATTRIBUTES_INIT(&Attributes);
      Attributes.ParentObject = D->Device;
      Status = WdfIoTargetCreate(D->Device, &Attributes, &D->SpmTarget);
      if (NT_SUCCESS(Status)) {
        WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&Params, &Name, FILE_READ_ATTRIBUTES);
        Params.ShareAccess = FILE_SHARE_READ | FILE_SHARE_WRITE;
        Params.EvtIoTargetQueryRemove = HubSpmQueryRemove;
        Status = WdfIoTargetOpen(D->SpmTarget, &Params);
        if (!NT_SUCCESS(Status)) {
          WdfObjectDelete(D->SpmTarget);
          D->SpmTarget = NULL;
        }
      }
    }
  }
  if (Paths) ExFreePool(Paths);
  if (!NT_SUCCESS(Status)) return Status;
  RtlZeroMemory(&D->Spm, sizeof(D->Spm));
#if defined(MTK_CAMERA_NATIVE_ISP)
  RtlZeroMemory(&D->SpmV2, sizeof(D->SpmV2));
  D->SpmV2Queried = FALSE;
  if (D->MainIspAssigned) {
    Status = WdfIoTargetQueryForInterface(D->SpmTarget, &GUID_MTK_CAM_POWER_INTERFACE_V2,
        &D->SpmV2.Header, sizeof(D->SpmV2), MTK_CAM_POWER_INTERFACE_VERSION_2, NULL);
    if (!NT_SUCCESS(Status)) {
      HubDiagEvent(D, MtkCameraHubEventLease, 0xFF, 3, Status, 0);
      return Status;
    }
    if (D->SpmV2.Header.Size < sizeof(D->SpmV2) ||
        D->SpmV2.Header.Version != MTK_CAM_POWER_INTERFACE_VERSION_2 ||
        !D->SpmV2.UpdateRawPowerCon) {
      if (D->SpmV2.Header.InterfaceDereference)
        D->SpmV2.Header.InterfaceDereference(D->SpmV2.Header.Context);
      RtlZeroMemory(&D->SpmV2, sizeof(D->SpmV2));
      HubDiagEvent(D, MtkCameraHubEventLease, 0xFF, 3, STATUS_DEVICE_CONFIGURATION_ERROR, 0);
      return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    RtlCopyMemory(&D->Spm, &D->SpmV2, sizeof(D->Spm)); /* Preserve the V1 prefix. */
    D->SpmV2Queried = TRUE;
    D->SpmQueried = TRUE;
  } else
#endif
  {
  Status = WdfIoTargetQueryForInterface(D->SpmTarget, &GUID_MTK_CAM_POWER_INTERFACE_V1, &D->Spm.Header,
                                        sizeof(D->Spm), MTK_CAM_POWER_INTERFACE_VERSION, NULL);
  if (!NT_SUCCESS(Status)) {
    HubDiagEvent(D, MtkCameraHubEventLease, 0xFF, 1, Status, 0);
    return Status;
  }
  D->SpmQueried = TRUE;
  }
  if (!D->Spm.Acquire || !D->Spm.Enter || !D->Spm.Read32 || !D->Spm.Write32 || !D->Spm.Leave || !D->Spm.Release)
    return STATUS_DEVICE_CONFIGURATION_ERROR;
  return HubAcquirePowerToken(D);
}

static NTSTATUS HubReleasePowerToken(HUB_DEVICE *D) {
  if (!D->LeaseHeld) return STATUS_SUCCESS;
  NTSTATUS Status = D->Spm.Release(D->Spm.Header.Context, D->Token);
  if (!NT_SUCCESS(Status)) {
    HubDiagEvent(D, MtkCameraHubEventLease, 0xFF, 4, Status, 0);
    HubDiagFail(D, MtkCameraHubStageLease, Status);
    return Status;
  }
  D->Token = 0;
  D->LeaseHeld = FALSE;
  return STATUS_SUCCESS;
}

static NTSTATUS HubReleaseLease(HUB_DEVICE *D) {
  NTSTATUS Status = HubReleasePowerToken(D);
  if (!NT_SUCCESS(Status)) return Status;
  if (D->SpmQueried) {
    if (D->Spm.Header.InterfaceDereference) D->Spm.Header.InterfaceDereference(D->Spm.Header.Context);
    D->SpmQueried = FALSE;
  }
#if defined(MTK_CAMERA_NATIVE_ISP)
  D->SpmV2Queried = FALSE;
  RtlZeroMemory(&D->SpmV2, sizeof(D->SpmV2));
#endif
  HubCloseTarget(&D->SpmTarget);
  return STATUS_SUCCESS;
}

/* ---- Resources --------------------------------------------------------------- */

static int HubMainIspWindowIndex(ULONGLONG Base) {
  ULONG I;
  for (I = 0; I < HUB_MAIN_ISP_WINDOWS; ++I)
    if (Base == HubMainIspWindow[I].Base) return (int)I;
  return -1;
}

static int HubMainIspGsivIndex(ULONG Gsiv) {
  ULONG I;
  for (I = 0; I < HUB_MAIN_ISP_INTERRUPTS; ++I)
    if (Gsiv == HubMainIspGsiv[I]) return (int)I;
  return -1;
}

static NTSTATUS HubResources(HUB_DEVICE *D, WDFCMRESLIST Raw, WDFCMRESLIST Translated) {
  ULONG Count = WdfCmResourceListGetCount(Translated), I, Region;
  PCM_PARTIAL_RESOURCE_DESCRIPTOR R, T, IrqRaw = NULL, IrqTranslated = NULL;
  WDF_INTERRUPT_CONFIG Config;
  NTSTATUS Status;
#if defined(MTK_CAMERA_NATIVE_ISP)
  if (D->MainQuarantined) return STATUS_DEVICE_BUSY;
#endif
  for (I = 0; I < HUB_MAIN_ISP_WINDOWS; ++I)
    if (D->MainIspMap[I]) return STATUS_DEVICE_CONFIGURATION_ERROR;
  D->MainIspSeen = FALSE;
  D->MainIspAssigned = FALSE;
  D->MainIspMapped = FALSE;
  D->MainIspWindowMask = D->MainIspInterruptMask = 0;
  RtlZeroMemory(D->MainIspGsiv, sizeof(D->MainIspGsiv));
  RtlZeroMemory(D->MainIspVector, sizeof(D->MainIspVector));
#if defined(MTK_CAMERA_NATIVE_ISP)
  RtlZeroMemory(D->MainIrqRaw, sizeof(D->MainIrqRaw));
  RtlZeroMemory(D->MainIrqTranslated, sizeof(D->MainIrqTranslated));
  InterlockedExchange(&D->MainIrqLive[0], 0);
  InterlockedExchange(&D->MainIrqLive[1], 0);
#endif
  if (WdfCmResourceListGetCount(Raw) != Count) return STATUS_DEVICE_CONFIGURATION_ERROR;
  for (I = 0; I < Count; ++I) {
    R = WdfCmResourceListGetDescriptor(Raw, I);
    T = WdfCmResourceListGetDescriptor(Translated, I);
    if (!R || !T || R->Type != T->Type) return STATUS_DEVICE_CONFIGURATION_ERROR;
    if (T->Type == CmResourceTypeMemory) {
      const ULONGLONG Base = (ULONGLONG)T->u.Memory.Start.QuadPart;
      const ULONGLONG RawBase = (ULONGLONG)R->u.Memory.Start.QuadPart;
      int RawMain = HubMainIspWindowIndex(RawBase);
      int TranslatedMain = HubMainIspWindowIndex(Base);
      if (RawMain >= 0 || TranslatedMain >= 0) {
        ULONG Bit;
        D->MainIspSeen = TRUE;
        if (RawMain < 0 || TranslatedMain != RawMain ||
            R->u.Memory.Length != T->u.Memory.Length ||
            T->u.Memory.Length != HubMainIspWindow[RawMain].Length)
          return STATUS_DEVICE_CONFIGURATION_ERROR;
        Bit = 1u << (ULONG)RawMain;
        if (D->MainIspWindowMask & Bit) return STATUS_DEVICE_CONFIGURATION_ERROR;
        D->MainIspWindowMask |= Bit;
        continue;
      }
      MTK_CAMSV Camsv = MtkCamsv2;
      ULONG Length;
      if (Base == MtkCamsvConfig[MtkCamsv4].Base) {
        Region = MtkCamCamsv;
        Camsv = MtkCamsv4;
      } else {
        for (Region = 0; Region < MtkCamRegions; ++Region)
          if (Base == MtkCamRegionBase[Region]) break;
      }
      if (Region == MtkCamRegions || D->Map[Region]) return STATUS_DEVICE_CONFIGURATION_ERROR;
      Length = Region == MtkCamCamsv ? MtkCamsvConfig[Camsv].Length : MtkCamRegionLength[Region];
      if (T->u.Memory.Length < Length) return STATUS_DEVICE_CONFIGURATION_ERROR;
      D->Map[Region] = MmMapIoSpaceEx(T->u.Memory.Start, Length, PAGE_READWRITE | PAGE_NOCACHE);
      if (!D->Map[Region]) return STATUS_INSUFFICIENT_RESOURCES;
      if (Region == MtkCamCamsv) D->Camsv = Camsv;
      ++D->MemoryCount;
    } else if (T->Type == CmResourceTypeInterrupt) {
      int RawMain = HubMainIspGsivIndex(R->u.Interrupt.Vector);
      int TranslatedMain = HubMainIspGsivIndex(T->u.Interrupt.Vector);
      if (RawMain >= 0 || TranslatedMain >= 0) {
        ULONG Bit;
        D->MainIspSeen = TRUE;
        if (RawMain < 0 || (TranslatedMain >= 0 && TranslatedMain != RawMain) ||
            R->Flags != CM_RESOURCE_INTERRUPT_LEVEL_SENSITIVE ||
            T->Flags != CM_RESOURCE_INTERRUPT_LEVEL_SENSITIVE ||
            R->ShareDisposition != 1u || T->ShareDisposition != 1u ||
            !T->u.Interrupt.Vector)
          return STATUS_DEVICE_CONFIGURATION_ERROR;
        Bit = 1u << (ULONG)RawMain;
        if (D->MainIspInterruptMask & Bit) return STATUS_DEVICE_CONFIGURATION_ERROR;
        for (ULONG J = 0; J < HUB_MAIN_ISP_INTERRUPTS; ++J)
          if ((D->MainIspInterruptMask & (1u << J)) &&
              D->MainIspVector[J] == T->u.Interrupt.Vector)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        D->MainIspInterruptMask |= Bit;
        D->MainIspGsiv[RawMain] = R->u.Interrupt.Vector;
        D->MainIspVector[RawMain] = T->u.Interrupt.Vector;
#if defined(MTK_CAMERA_NATIVE_ISP)
        D->MainIrqRaw[RawMain] = R;
        D->MainIrqTranslated[RawMain] = T;
#endif
        continue;
      }
      if (IrqTranslated || (T->Flags & CM_RESOURCE_INTERRUPT_MESSAGE)) return STATUS_DEVICE_CONFIGURATION_ERROR;
      IrqRaw = R;
      IrqTranslated = T;
      D->InterruptVector = R->u.Interrupt.Vector;
      D->InterruptFlags = R->Flags | ((ULONG)R->ShareDisposition << 16);
    } else if (T->Type == CmResourceTypeConnection) {
      ULONGLONG Id = ((ULONGLONG)T->u.Connection.IdHighPart << 32) | T->u.Connection.IdLowPart;
      if (!Id) return STATUS_DEVICE_CONFIGURATION_ERROR;
      if (T->u.Connection.Class == CM_RESOURCE_CONNECTION_CLASS_SERIAL &&
          T->u.Connection.Type == CM_RESOURCE_CONNECTION_TYPE_SERIAL_I2C && D->I2cCount < HUB_I2C)
        D->I2cId[D->I2cCount++] = Id;
      else if (T->u.Connection.Class == CM_RESOURCE_CONNECTION_CLASS_GPIO &&
               T->u.Connection.Type == CM_RESOURCE_CONNECTION_TYPE_GPIO_IO && D->GpioCount < HUB_GPIO)
        D->GpioId[D->GpioCount++] = Id;
      else if (T->u.Connection.Class == CM_RESOURCE_CONNECTION_CLASS_FUNCTION_CONFIG &&
               T->u.Connection.Type == CM_RESOURCE_CONNECTION_TYPE_FUNCTION_CONFIG && D->FunctionCount < HUB_FUNCTION)
        D->FunctionId[D->FunctionCount++] = Id;
      else
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    } else if (T->Type != CmResourceTypeDevicePrivate) {
      return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
  }
  HubDiagStage(D, MtkCameraHubStageResources);
  if (D->MainIspSeen) {
    if (D->MainIspWindowMask != (1u << HUB_MAIN_ISP_WINDOWS) - 1u ||
        D->MainIspInterruptMask != (1u << HUB_MAIN_ISP_INTERRUPTS) - 1u)
      return STATUS_DEVICE_CONFIGURATION_ERROR;
    D->MainIspAssigned = TRUE;
  }
  if (D->MemoryCount != MtkCamRegions || !IrqTranslated ||
      D->InterruptVector != MtkCamsvConfig[D->Camsv].Gsiv)
    return STATUS_DEVICE_CONFIGURATION_ERROR;
  if (D->I2cCount == HUB_I2C) {
    if (D->GpioCount != HUB_GPIO || D->FunctionCount != HUB_FUNCTION)
      return STATUS_DEVICE_CONFIGURATION_ERROR;
  } else if ((D->I2cCount != HUB_SENSOR_I2C && D->I2cCount != HUB_LENS_I2C) ||
             D->GpioCount != HUB_BASE_GPIO || D->FunctionCount != HUB_BASE_FUNCTION) {
    return STATUS_DEVICE_CONFIGURATION_ERROR;
  }
  HubDiagStage(D, MtkCameraHubStageMapped);
  WDF_INTERRUPT_CONFIG_INIT(&Config, HubIsr, NULL);
  Config.InterruptRaw = IrqRaw;
  Config.InterruptTranslated = IrqTranslated;
  Status = WdfInterruptCreate(D->Device, &Config, WDF_NO_OBJECT_ATTRIBUTES, &D->Interrupt);
  if (NT_SUCCESS(Status)) HubDiagStage(D, MtkCameraHubStageInterrupt);
#if defined(MTK_CAMERA_NATIVE_ISP)
  if (NT_SUCCESS(Status) && D->MainIspAssigned) {
    WDF_OBJECT_ATTRIBUTES Attributes;
    WDF_DPC_CONFIG DpcConfig;
    WDF_INTERRUPT_CONFIG MainConfig;
    WDF_OBJECT_ATTRIBUTES_INIT(&Attributes);
    Attributes.ParentObject = D->Device;
    WDF_DPC_CONFIG_INIT(&DpcConfig, HubMainIspDpc);
    DpcConfig.AutomaticSerialization = FALSE;
    for (ULONG Main = 0; Main < HUB_MAIN_ISP_INTERRUPTS && NT_SUCCESS(Status); ++Main) {
      Status = WdfDpcCreate(&DpcConfig, &Attributes, &D->MainDpc[Main]);
      if (!NT_SUCCESS(Status)) break;
      WDF_INTERRUPT_CONFIG_INIT(&MainConfig,
          Main == MtkCamMainA ? HubMainIspInterruptIsr : HubMainIspInterruptBIsr, NULL);
      MainConfig.InterruptRaw = D->MainIrqRaw[Main];
      MainConfig.InterruptTranslated = D->MainIrqTranslated[Main];
      Status = WdfInterruptCreate(D->Device, &MainConfig, WDF_NO_OBJECT_ATTRIBUTES,
                                  &D->MainInterrupt[Main]);
    }
    if (NT_SUCCESS(Status)) HubDiagEvent(D, MtkCameraHubEventMainIspResources, 0xFF, 4,
        STATUS_SUCCESS, D->MainIspInterruptMask | (D->MainIspWindowMask << 16));
  }
#endif
  return Status;
}

static NTSTATUS HubOpenTargets(HUB_DEVICE *D) {
  NTSTATUS Status;
  ULONG I;
  HubMarkStage(D, MtkCameraHubStageTargets);
  for (I = 0; I < D->GpioCount; ++I) {
    /* GpioClx selects output mode from the access requested on open.
     * Each CAMS GpioIo connection owns one exclusive output. */
    Status = HubOpenConnection(D, D->GpioId[I], GENERIC_WRITE, 0, &D->Gpio[I]);
    if (!NT_SUCCESS(Status)) {
      HubDiagEvent(D, MtkCameraHubEventTarget, 0xFF, (UCHAR)(16 + I), Status, 0);
    } else {
      /* Connecting turns the pad into an output: drive it low at once. */
      Status = HubWriteLine(D, (MTK_HUB_LINE)I, 0);
      if (Status == STATUS_SUCCESS) continue;
      HubDiagEvent(D, MtkCameraHubEventTarget, 0xFF, (UCHAR)(16 + I), Status, 1);
    }
    if (I < HUB_BASE_GPIO) return NT_SUCCESS(Status) ? STATUS_DEVICE_HARDWARE_ERROR : Status;
    for (I = HUB_BASE_GPIO; I < D->GpioCount; ++I) HubCloseTarget(&D->Gpio[I]);
    break;
  }
  for (I = 0; I < D->I2cCount; ++I) {
    if (I >= HUB_LENS_I2C && !D->Gpio[MtkHubLineAuxDvdd]) break;
    Status = HubOpenConnection(D, D->I2cId[I], GENERIC_READ | GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, &D->I2c[I]);
    if (!NT_SUCCESS(Status)) {
      HubDiagEvent(D, MtkCameraHubEventTarget, 0xFF, (UCHAR)I, Status, 0);
      if (I < HUB_SENSOR_I2C) return Status;
    }
  }
  return STATUS_SUCCESS;
}

static VOID HubFreeBuffers(HUB_DEVICE *D) {
  ULONG I;
#if defined(MTK_CAMERA_NATIVE_ISP)
  /* Native pages have fixed PFNs and an IOMMU lifetime. Only
   * HubReleaseMainDma may free them after a successful reset/fence. */
  if (D->MainIspAssigned) return;
#endif
  for (I = 0; I < MTK_HUB_BUFFERS_MAX; ++I) {
    /* On a terminal power or MMIO failure, do not hand pages still
     * reachable by CAMSV back to Windows. The amount is bounded by one
     * ring and Windows recovers the pages at the next boot. Firmware
     * allocations remain reserved with or without a CPU mapping. */
    if (D->BufferVa[I] && !D->BuffersFromFirmware && !D->Hub.Soc.DmaMayWrite)
      MmFreeContiguousMemorySpecifyCache(D->BufferVa[I], D->BufferBytes, MmCached);
    D->BufferVa[I] = NULL;
    D->BufferPa[I].QuadPart = 0;
  }
  D->BufferCount = D->BufferBytes = 0;
  D->BuffersReserved = FALSE;
  D->BuffersFromFirmware = FALSE;
}

/* The streaming and held tests share the acquire/release ring lock.
 * Unpublish addresses before releasing pages at PASSIVE_LEVEL. */
static BOOLEAN HubDiscardIdleRing(HUB_DEVICE *D) {
  if (!D->BufferCount) return TRUE;
  if (D->Hub.Active >= 0 || D->Hub.Soc.Powered || D->Hub.Soc.PowerStarted || D->Hub.Soc.DmaMayWrite ||
      MtkCamHubClearBuffers(&D->Hub) != MtkHubOk)
    return FALSE;
  HubFreeBuffers(D);
  return TRUE;
}

/* Control serializes stream hand-off. No spin lock is held while the
 * allocator searches for low pages. Keep a stopped ring for recovery or
 * reuse by an open client, but never resize a frame still in client hands. */
static NTSTATUS HubEnsureBuffers(HUB_DEVICE *D, ULONG Slot) {
  PHYSICAL_ADDRESS Low, High, Boundary;
  uint8_t *Va[MTK_HUB_BUFFERS_MAX];
  uint32_t Pa[MTK_HUB_BUFFERS_MAX];
  uint32_t W, H, Stride, Bytes;
  ULONG I;

  if (D->Hub.Soc.DmaMayWrite && MtkCamSocPowerOff(&D->Hub.Soc) != MtkCamOk)
    return STATUS_DEVICE_HARDWARE_ERROR;
  if (D->Hub.Soc.DmaMayWrite) return STATUS_DEVICE_HARDWARE_ERROR;
  if (MtkCamHubMode(&D->Hub, Slot, &W, &H, &Stride, &Bytes) != MtkHubOk)
    return STATUS_NO_SUCH_DEVICE;
  if (MtkCamHubDmaBytes(Bytes) + PAGE_SIZE - 1u > UINT32_MAX) return STATUS_INVALID_PARAMETER;
  ULONG Need = ((ULONG)MtkCamHubDmaBytes(Bytes) + PAGE_SIZE - 1u) & ~(PAGE_SIZE - 1u);
  if (D->BufferCount && D->BufferBytes >= Need) return STATUS_SUCCESS;
  if (D->BufferCount && !HubDiscardIdleRing(D)) return STATUS_DEVICE_BUSY;

  D->BufferBytes = Need;
  if (D->DmaPool && HUB_DMA_POOL_BYTES / Need >= MTK_HUB_BUFFERS_MIN) {
    /* The entire region belongs to CAMS. Slice it using this mode's
     * allocation size, including each buffer's frame header. */
    ULONG Count = HUB_DMA_POOL_BYTES / Need;
    if (Count > HUB_BUFFERS) Count = HUB_BUFFERS;
    D->BuffersFromFirmware = TRUE;
    for (I = 0; I < Count; ++I) {
      Va[I] = D->BufferVa[I] = D->DmaPool + I * Need;
      Pa[I] = D->DmaPoolBase + I * Need;
      D->BufferPa[I].QuadPart = Pa[I];
    }
  } else {
    Low.QuadPart = 0; High.QuadPart = (LONGLONG)(HUB_DMA_LIMIT - 1u); Boundary.QuadPart = 0;
    for (I = 0; I < HUB_BUFFERS; ++I) {
      D->BufferVa[I] = MmAllocateContiguousMemorySpecifyCache(Need, Low, High, Boundary, MmCached);
      if (!D->BufferVa[I]) break;
      D->BufferPa[I] = MmGetPhysicalAddress(D->BufferVa[I]);
      Va[I] = D->BufferVa[I];
      Pa[I] = (uint32_t)D->BufferPa[I].QuadPart;
    }
  }
  /* Four slots cover active, armed, ready and one frame in the ISP.
   * The fifth is headroom. Never publish an incomplete minimum ring. */
  NTSTATUS Status = STATUS_SUCCESS;
  if (I < MTK_HUB_BUFFERS_MIN) {
    Status = STATUS_INSUFFICIENT_RESOURCES;
  } else {
    /* Avoid clearing and flushing partial allocations on a failed start. */
    for (ULONG J = 0; J < I; ++J) {
      RtlZeroMemory(Va[J], Need);
      HubCacheMaintain(D, Va[J], Need);
    }
    if (MtkCamHubSetBuffers(&D->Hub, I, Need, Va, Pa) != MtkHubOk)
      Status = STATUS_DEVICE_CONFIGURATION_ERROR;
  }
  HubDiagEvent(D, MtkCameraHubEventBuffers, (UCHAR)Slot, (UCHAR)I, Status, Need);
  if (!NT_SUCCESS(Status)) {
    HubFreeBuffers(D);
    return Status;
  }
  D->BufferCount = I;
  if (D->BuffersFromFirmware)
    D->BuffersReserved = TRUE;
  HubDiagStage(D, MtkCameraHubStageBuffers);
  return STATUS_SUCCESS;
}

/* Below 4 GiB can be fragmented by the time the first client starts.
 * Try once during preparation and keep one ring for all detected modes.
 * Failure here leaves mode discovery and the per-stream allocation usable. */
static VOID HubReserveBuffers(HUB_DEVICE *D) {
  ULONG LargestSlot = 0;
  uint32_t LargestBytes = 0;
  for (ULONG Slot = 0; Slot < D->Hub.SlotCount; ++Slot) {
    uint32_t Width, Height, Stride, Bytes;
    if (MtkCamHubMode(&D->Hub, Slot, &Width, &Height, &Stride, &Bytes) == MtkHubOk &&
        Bytes > LargestBytes) {
      LargestBytes = Bytes;
      LargestSlot = Slot;
    }
  }
  if (!LargestBytes) return;
  /* Firmware-reserved pages cannot fragment. Leave their cache lines
   * untouched until a client starts capture. */
  uint64_t Need = (MtkCamHubDmaBytes(LargestBytes) + PAGE_SIZE - 1u) & ~((uint64_t)PAGE_SIZE - 1u);
  if (D->DmaPool && Need <= HUB_DMA_POOL_BYTES / MTK_HUB_BUFFERS_MIN) return;
  if (NT_SUCCESS(HubEnsureBuffers(D, LargestSlot))) D->BuffersReserved = TRUE;
}

#if defined(MTK_CAMERA_NATIVE_ISP)
static BOOLEAN HubMainHardwareActive(const HUB_DEVICE *D) {
  return D->Hub.MainDmaMayWrite || D->Hub.MainPower.Owned ||
         D->Hub.Soc.DmaMayWrite || D->Hub.Soc.PowerStarted || D->Hub.Soc.Powered ||
         D->HubB.MainDmaMayWrite || D->HubB.MainPower.Owned ||
         D->HubB.Soc.DmaMayWrite || D->HubB.Soc.PowerStarted || D->HubB.Soc.Powered;
}

static BOOLEAN HubMainPowerIdle(const HUB_DEVICE *D) {
  const MTK_HUB *Engines[] = {&D->Hub, &D->HubB};
  ULONG Count = D->MainLinked ? 2 : 1;
  if (HubMainHardwareActive(D)) return FALSE;
  for (ULONG Index = 0; Index < Count; ++Index) {
    const MTK_HUB *Hub = Engines[Index];
    if (Hub->Active >= 0 || Hub->Streaming) return FALSE;
    for (ULONG Slot = 0; Slot < Hub->SlotCount; ++Slot) {
      if (Hub->ClockOn[Slot] || Hub->Sensor[Slot].Powered || Hub->Sensor[Slot].PowerDirty)
        return FALSE;
    }
  }
  return TRUE;
}

/* Both engines share the SPM token. An idle hub keeps the interface
 * reference so the next stream can take a new token. */
static NTSTATUS HubReleaseMainIdlePower(HUB_DEVICE *D) {
  return HubMainPowerIdle(D) ? HubReleasePowerToken(D) : STATUS_SUCCESS;
}

/* Control is held and sensor connections are still accessible. */
static NTSTATUS HubQuiesceMainLocked(HUB_DEVICE *D) {
  (void)HubFlashLocked(D, FALSE, 0);
  NTSTATUS Status = D->Hub.Active >= 0 ? HubStopMainLocked(D, (ULONG)D->Hub.Active) :
      HubStatus(MtkCamHubStop(&D->Hub));
  if (D->MainLinked) {
    NTSTATUS PeerStatus = D->HubB.Active >= 0 ? HubStopMainLocked(D, MTK_CAMERA_SLOT_FRONT) :
        HubStatus(MtkCamHubStop(&D->HubB));
    if (NT_SUCCESS(Status)) Status = PeerStatus;
  }
  if (NT_SUCCESS(Status)) Status = HubStatus(MtkCamHubQuiesce(&D->Hub));
  if (NT_SUCCESS(Status) && D->MainLinked) Status = HubStatus(MtkCamHubQuiesce(&D->HubB));
  if (NT_SUCCESS(Status) && !HubMainPowerIdle(D)) Status = STATUS_DEVICE_HARDWARE_ERROR;
  if (!NT_SUCCESS(Status)) {
    HubDiagFail(D, MtkCameraHubStageCoreBase + MtkHubStageStop, Status);
    return Status;
  }
  return HubReleasePowerToken(D);
}

static NTSTATUS HubReleaseMainDma(HUB_DEVICE *D) {
  NTSTATUS Status;
  if (!D->MainDmaOpened) return STATUS_SUCCESS;
  if (D->Hub.MainDmaMayWrite || D->Hub.MainPower.Owned || D->Hub.Soc.DmaMayWrite ||
      (D->MainLinked && (D->HubB.MainDmaMayWrite || D->HubB.MainPower.Owned || D->HubB.Soc.DmaMayWrite)))
    return STATUS_DEVICE_BUSY;
  if (D->Hub.BufferCount && MtkCamHubClearBuffers(&D->Hub) != MtkHubOk)
    return STATUS_DEVICE_BUSY;
  if (D->MainLinked && D->HubB.BufferCount && MtkCamHubClearBuffers(&D->HubB) != MtkHubOk)
    return STATUS_DEVICE_BUSY;
  if (D->MainDma.LeaseAcquired) {
    Status = MtkCameraDmaRecover(&D->MainDma);
    if (!NT_SUCCESS(Status)) return Status;
  }
  for (ULONG E = 0; E < HUB_MAIN_ISP_INTERRUPTS; ++E) {
    for (ULONG I = 0; I < MTK_HUB_BUFFERS_MAX; ++I) {
      if (D->MainFrameDma[E][I].VirtualAddress) {
        Status = MtkCameraDmaFree(&D->MainDma, &D->MainFrameDma[E][I]);
        if (!NT_SUCCESS(Status)) return Status;
      }
      D->MainBufferVa[E][I] = NULL;
    }
    if (D->MainCqEntriesDma[E].VirtualAddress) {
      Status = MtkCameraDmaFree(&D->MainDma, &D->MainCqEntriesDma[E]);
      if (!NT_SUCCESS(Status)) return Status;
    }
    if (D->MainCqShadowDma[E].VirtualAddress) {
      Status = MtkCameraDmaFree(&D->MainDma, &D->MainCqShadowDma[E]);
      if (!NT_SUCCESS(Status)) return Status;
    }
    D->MainBufferCount[E] = D->MainBufferBytes[E] = 0;
    D->MainNativeReady[E] = FALSE;
  }
  Status = MtkCameraDmaClose(&D->MainDma);
  if (!NT_SUCCESS(Status)) return Status;
  D->MainDmaOpened = D->MainDmaAcquired = FALSE;
  D->MainQuarantined = FALSE;
  D->BufferCount = D->BufferBytes = 0;
  D->BuffersReserved = D->BuffersFromFirmware = FALSE;
  return STATUS_SUCCESS;
}

static VOID HubReleaseMainInterrupts(HUB_DEVICE *D) {
  D->MainInterruptsConnected = FALSE;
  for (ULONG I = 0; I < HUB_MAIN_ISP_INTERRUPTS; ++I) {
    InterlockedExchange(&D->MainIrqLive[I], 0);
    if (D->MainDpc[I]) {
      (void)WdfDpcCancel(D->MainDpc[I], TRUE);
      WdfObjectDelete(D->MainDpc[I]);
      D->MainDpc[I] = NULL;
    }
    if (D->MainInterrupt[I]) {
      WdfObjectDelete(D->MainInterrupt[I]);
      D->MainInterrupt[I] = NULL;
    }
    D->MainIrqRaw[I] = NULL;
    D->MainIrqTranslated[I] = NULL;
  }
  for (ULONG I = 0; I < HUB_MAIN_ISP_INTERRUPTS; ++I) {
    InterlockedExchange(&D->MainIrqHead[I], 0);
    InterlockedExchange(&D->MainIrqTail[I], 0);
    InterlockedExchange(&D->MainIrqDrain[I], 0);
    InterlockedExchange(&D->MainIrqFault[I], 0);
    InterlockedExchange(&D->MainOutputFault[I], HubOutputClean);
    KeClearEvent(&D->MainFrameEvent[I]);
  }
}

static NTSTATUS HubPrepareMainBackend(HUB_DEVICE *D) {
  MTK_CAM_MAIN_IO RawIo = {
    .Read = HubMainIspRead32,
    .Write = HubMainIspWrite32,
    .SyncForDevice = HubMainIspSyncForDevice,
    .DelayUs = HubMainPowerDelayUs,
    .ArmInterrupt = HubMainIspArmInterrupt
  };
  MTK_CAM_MAIN_POWER_IO PowerIo = {
    .Read = HubMainPowerRead,
    .Write = HubMainPowerWrite,
    .WriteDomain = HubMainPowerWriteDomain,
    .DelayUs = HubMainPowerDelayUs
  };
  if (!D->MainIspAssigned || !D->MainIspMapped || !D->MainInterrupt[0] || !D->MainInterrupt[1] ||
      !D->MainDpc[0] || !D->MainDpc[1] || !D->SpmV2Queried)
    return STATUS_DEVICE_NOT_READY;
  for (ULONG I = 0; I < HUB_MAIN_ISP_INTERRUPTS; ++I) {
    D->MainContext[I].Device = D;
    D->MainContext[I].Engine = I;
  }
  RawIo.Context = &D->MainContext[MtkCamMainA];
  PowerIo.Context = &D->MainContext[MtkCamMainA];
  if (MtkCamHubInitializeMain(&D->Hub, MtkCamMainA, &RawIo, &PowerIo) != MtkHubOk)
    return STATUS_DEVICE_CONFIGURATION_ERROR;
  RawIo.Context = &D->MainContext[MtkCamMainB];
  PowerIo.Context = &D->MainContext[MtkCamMainB];
  if (MtkCamHubInitializeMain(&D->HubB, MtkCamMainB, &RawIo, &PowerIo) != MtkHubOk ||
      MtkCamHubLinkMain(&D->Hub, &D->HubB) != MtkHubOk)
    return STATUS_DEVICE_CONFIGURATION_ERROR;
  D->MainLinked = TRUE;
  return STATUS_SUCCESS;
}

static NTSTATUS HubReserveMainBuffers(HUB_DEVICE *D, MTK_HUB *Hub, ULONG Engine) {
  ULONG LargestSlot = 0;
  uint32_t LargestBytes = 0;
  uint32_t Width, Height, Stride;
  uint32_t Count;
  ULONG Need;
  ULONG BufferBytes;
  NTSTATUS Status;
  MTK_CAM_MAIN_CQ Queue = {0};
  uint8_t *Va[MTK_HUB_BUFFERS_MAX] = {0};
  uint64_t Iova[MTK_HUB_BUFFERS_MAX] = {0};

  if (Engine >= HUB_MAIN_ISP_INTERRUPTS || !D->MainDmaOpened || !D->MainDmaAcquired || !Hub->MainEnabled)
    return STATUS_DEVICE_NOT_READY;
  for (ULONG Slot = 0; Slot < Hub->SlotCount; ++Slot) {
    uint32_t Bytes;
    if (MtkCamHubMode(Hub, Slot, &Width, &Height, &Stride, &Bytes) == MtkHubOk &&
        Bytes > LargestBytes) {
      LargestBytes = Bytes;
      LargestSlot = Slot;
    }
  }
  if (!LargestBytes) {
    D->MainBufferCount[Engine] = D->MainBufferBytes[Engine] = 0;
    D->MainNativeReady[Engine] = TRUE;
    return STATUS_SUCCESS;
  }
  Count = LargestBytes <= 2u * 1024u * 1024u ? 6u : MTK_HUB_BUFFERS_MIN;
  if (MtkCamHubDmaBytes(LargestBytes) > MAXULONG) return STATUS_DEVICE_CONFIGURATION_ERROR;
  Need = (ULONG)MtkCamHubDmaBytes(LargestBytes);
  Status = MtkCameraDmaAllocateCq(&D->MainDma, &D->MainCqShadowDma[Engine], &D->MainCqEntriesDma[Engine]);
  if (!NT_SUCCESS(Status)) return Status;
  Queue.Entries = (MTK_CAM_MAIN_CQ_ENTRY *)D->MainCqEntriesDma[Engine].VirtualAddress;
  Queue.Capacity = D->MainCqEntriesDma[Engine].Bytes / sizeof(*Queue.Entries);
  Queue.Shadow = (uint32_t *)D->MainCqShadowDma[Engine].VirtualAddress;
  Queue.ShadowBytes = D->MainCqShadowDma[Engine].Bytes;
  Queue.QueueDma = D->MainCqEntriesDma[Engine].Iova;
  Queue.ShadowDma = D->MainCqShadowDma[Engine].Iova;
  /* The CQ validator subtracts the complete 34-bit CAM bank, not the
   * separately leased VCU subwindow returned as the actual IOVAs. */
  Queue.Aperture = MTK_CAM_MAIN_APERTURE;
  if (!Queue.Entries || !Queue.Shadow || Queue.Capacity < MTK_CAM_MAIN_CQ_ENTRIES ||
      Queue.ShadowBytes < MTK_CAM_MAIN_REGISTER_BYTES) {
    return STATUS_DEVICE_CONFIGURATION_ERROR;
  }
  for (ULONG I = 0; I < Count; ++I) {
    Status = MtkCameraDmaAllocateFrame(&D->MainDma, Need, &D->MainFrameDma[Engine][I]);
    if (!NT_SUCCESS(Status)) return Status;
    if (D->MainFrameDma[Engine][I].Bytes < Need ||
        (I && D->MainFrameDma[Engine][I].Bytes != D->MainFrameDma[Engine][0].Bytes)) {
      return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Va[I] = D->MainFrameDma[Engine][I].VirtualAddress;
    Iova[I] = D->MainFrameDma[Engine][I].Iova;
  }
  BufferBytes = D->MainFrameDma[Engine][0].Bytes;
  for (ULONG I = 0; I < Count; ++I) {
    RtlZeroMemory(Va[I], BufferBytes);
    HubCacheMaintain(D, Va[I], BufferBytes);
  }
  if (MtkCamHubSetMainBuffers(Hub, Count, BufferBytes, Va, Iova, &Queue) != MtkHubOk) {
    return STATUS_DEVICE_CONFIGURATION_ERROR;
  }
  for (ULONG I = 0; I < Count; ++I) D->MainBufferVa[Engine][I] = Va[I];
  for (ULONG I = Count; I < MTK_HUB_BUFFERS_MAX; ++I) D->MainBufferVa[Engine][I] = NULL;
  D->MainBufferCount[Engine] = Count;
  D->MainBufferBytes[Engine] = BufferBytes;
  D->MainNativeReady[Engine] = TRUE;
  HubDiagEvent(D, MtkCameraHubEventBuffers, (UCHAR)LargestSlot, (UCHAR)Count, STATUS_SUCCESS, BufferBytes);
  HubDiagStage(D, MtkCameraHubStageBuffers);
  return STATUS_SUCCESS;
}

/* Take the shared VCU lease and prepare both engines on the first stream.
 * A failure can retire the whole lease here because neither engine has
 * started. Keep the rings across later starts and power transitions. */
static NTSTATUS HubEnsureMainBuffers(HUB_DEVICE *D) {
  if (D->MainDmaAcquired && D->MainNativeReady[MtkCamMainA] &&
      D->MainNativeReady[MtkCamMainB]) return STATUS_SUCCESS;
  if (!D->MainLinked || !D->MainInterruptsConnected || D->MainDmaOpened)
    return STATUS_DEVICE_NOT_READY;
  NTSTATUS Status = MtkCameraDmaOpen(D->Device, &D->MainDma);
  if (!NT_SUCCESS(Status)) return Status;
  D->MainDmaOpened = TRUE;
  Status = MtkCameraDmaAcquire(&D->MainDma);
  if (NT_SUCCESS(Status)) {
    D->MainDmaAcquired = TRUE;
    Status = HubReserveMainBuffers(D, &D->Hub, MtkCamMainA);
    if (NT_SUCCESS(Status)) Status = HubReserveMainBuffers(D, &D->HubB, MtkCamMainB);
  }
  if (NT_SUCCESS(Status)) return Status;
  NTSTATUS Cleanup = HubReleaseMainDma(D);
  if (!NT_SUCCESS(Cleanup)) {
    D->MainQuarantined = TRUE;
    return Cleanup;
  }
  return Status;
}
#endif

static NTSTATUS HubTeardown(HUB_DEVICE *D, BOOLEAN HardwareAvailable) {
  ULONG I;
  NTSTATUS Status;
#if !defined(MTK_CAMERA_NATIVE_ISP)
  UNREFERENCED_PARAMETER(HardwareAvailable);
#endif
  WdfWaitLockAcquire(D->Control, NULL);
  if (D->CoreReady) {
#if defined(MTK_CAMERA_NATIVE_ISP)
    if (D->MainIspAssigned) {
      Status = STATUS_SUCCESS;
      if (HardwareAvailable) {
        Status = HubQuiesceMainLocked(D);
      } else if (!HubMainPowerIdle(D)) {
        /* ReleaseHardware can run with GPIO and I2C already powered down. */
        Status = STATUS_DEVICE_HARDWARE_ERROR;
        HubDiagFail(D, MtkCameraHubStageCoreBase + MtkHubStageStop, Status);
      }
      if (!NT_SUCCESS(Status)) {
        D->MainQuarantined = TRUE;
        WdfWaitLockRelease(D->Control);
        return Status; /* retain the SPM lease, IOMMU mappings and raw windows */
      }
      D->CoreReady = FALSE;
    } else
#endif
    {
      HubStopLocked(D);
      HubFlashLocked(D, FALSE, 0);
      MtkCamHubQuiesce(&D->Hub);
      if (D->Hub.Soc.DmaMayWrite) {
        (void)MtkCamSocPowerOff(&D->Hub.Soc);
        if (D->Hub.Soc.DmaMayWrite)
          HubDiagFail(D, MtkCameraHubStageCoreBase + MtkHubStageStop, STATUS_DEVICE_HARDWARE_ERROR);
      }
      D->CoreReady = FALSE;
    }
  }
  WdfWaitLockRelease(D->Control);
#if defined(MTK_CAMERA_NATIVE_ISP)
  if (D->MainIspAssigned) {
    if (HubMainHardwareActive(D)) {
      D->MainQuarantined = TRUE;
      HubDiagFail(D, MtkCameraHubStageCoreBase + MtkHubStageStop, STATUS_DEVICE_HARDWARE_ERROR);
      return STATUS_DEVICE_HARDWARE_ERROR;
    }
    /* The camera engines are off. VCU owns the IOMMU cleanup and no
     * longer needs this hub's camera power lease to retire translations. */
    Status = HubReleaseLease(D);
    if (!NT_SUCCESS(Status)) return Status;
    Status = HubReleaseMainDma(D);
    if (!NT_SUCCESS(Status)) {
      D->MainQuarantined = TRUE;
      HubDiagFail(D, MtkCameraHubStageBuffers, Status);
      return Status; /* CameraDma retains fixed-PFN records until Recover. */
    }
    HubReleaseMainInterrupts(D);
  }
#endif
  if (D->FlashTimer) WdfTimerStop(D->FlashTimer, TRUE);
  if (D->FlashWork) WdfWorkItemFlush(D->FlashWork);
  for (I = 0; I < HUB_FUNCTION; ++I) HubCloseTarget(&D->Function[I]);
  for (I = 0; I < HUB_I2C; ++I) HubCloseTarget(&D->I2c[I]);
  for (I = 0; I < HUB_GPIO; ++I) HubCloseTarget(&D->Gpio[I]);
#if !defined(MTK_CAMERA_NATIVE_ISP)
  HubFreeBuffers(D);
#else
  if (!D->MainIspAssigned) HubFreeBuffers(D);
#endif
  if (D->DmaPool) {
    MmUnmapIoSpace(D->DmaPool, HUB_DMA_POOL_BYTES);
    D->DmaPool = NULL;
    D->DmaPoolBase = 0;
  }
  if (D->LeaseHeld || D->SpmQueried || D->SpmTarget) {
    Status = HubReleaseLease(D);
    if (!NT_SUCCESS(Status)) return Status;
  }
  for (I = 0; I < HUB_MAIN_ISP_WINDOWS; ++I) {
    if (D->MainIspMap[I]) MmUnmapIoSpace(D->MainIspMap[I], HubMainIspWindow[I].Length);
    D->MainIspMap[I] = NULL;
  }
  D->MainIspMapped = FALSE;
  D->MainIspAssigned = FALSE;
  D->MainIspSeen = FALSE;
  D->MainIspWindowMask = D->MainIspInterruptMask = 0;
  RtlZeroMemory(D->MainIspGsiv, sizeof(D->MainIspGsiv));
  RtlZeroMemory(D->MainIspVector, sizeof(D->MainIspVector));
  for (I = 0; I < MtkCamRegions; ++I) {
    if (D->Map[I]) MmUnmapIoSpace(D->Map[I], HubMapLength(D, I));
    D->Map[I] = NULL;
  }
  D->MemoryCount = D->I2cCount = D->GpioCount = D->FunctionCount = 0;
  D->Interrupt = NULL;
  return STATUS_SUCCESS;
}

/* Read the fixed-size buffer of a camera-specific ACPI method. Evaluate
 * it outside Control, since ACPI requests can synchronously call into PnP. */
static NTSTATUS HubReadAcpiBuffer(HUB_DEVICE *D, const char Method[4], UCHAR *Data, USHORT Bytes) {
  ACPI_EVAL_INPUT_BUFFER In = {0};
  union {
    ACPI_EVAL_OUTPUT_BUFFER Header;
    UCHAR Bytes[sizeof(ACPI_EVAL_OUTPUT_BUFFER) + HUB_MAIN_ISP_RESOURCE_BYTES];
  } Reply = {0};
  const ACPI_EVAL_OUTPUT_BUFFER *Out = &Reply.Header;
  const ULONG Start = FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER, Argument[0].Data);
  WDF_MEMORY_DESCRIPTOR Input, Output;
  WDF_REQUEST_SEND_OPTIONS Options;
  ULONG_PTR Returned = 0;

  In.Signature = ACPI_EVAL_INPUT_BUFFER_SIGNATURE;
  RtlCopyMemory(In.MethodName, Method, sizeof(In.MethodName));
  WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&Input, &In, sizeof(In));
  WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&Output, &Reply, sizeof(Reply));
  WDF_REQUEST_SEND_OPTIONS_INIT(&Options, WDF_REQUEST_SEND_OPTION_TIMEOUT);
  WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&Options, WDF_REL_TIMEOUT_IN_MS(200));
  NTSTATUS Status = WdfIoTargetSendIoctlSynchronously(WdfDeviceGetIoTarget(D->Device), NULL,
      IOCTL_ACPI_EVAL_METHOD, &Input, &Output, &Options, &Returned);
  if (!NT_SUCCESS(Status)) return Status;
  if (Returned < sizeof(*Out) || Returned > sizeof(Reply) ||
      Out->Signature != ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE || Out->Count != 1 ||
      Out->Length > Returned || Out->Length < Start ||
      Out->Argument[0].Type != ACPI_METHOD_ARGUMENT_BUFFER ||
      Out->Argument[0].DataLength > Out->Length - Start)
    return STATUS_DEVICE_PROTOCOL_ERROR;
  if (!Out->Argument[0].DataLength) return STATUS_NOT_SUPPORTED;
  if (Out->Argument[0].DataLength != Bytes) return STATUS_DEVICE_PROTOCOL_ERROR;
  RtlCopyMemory(Data, Out->Argument[0].Data, Bytes);
  return STATUS_SUCCESS;
}

/* Older firmware has no trim method. In that case keep the PHY defaults. */
static NTSTATUS HubReadCsiTrim(HUB_DEVICE *D) {
  UCHAR Trim[MTK_CAM_CSI_TRIM_BYTES];
  NTSTATUS Status = HubReadAcpiBuffer(D, "CTRM", Trim, sizeof(Trim));
  if (!NT_SUCCESS(Status)) return Status;
  if (!MtkCamSocSetCsiTrim(&D->Hub.Soc, Trim, sizeof(Trim))) return STATUS_DEVICE_PROTOCOL_ERROR;
#if defined(MTK_CAMERA_NATIVE_ISP)
  if (D->MainIspAssigned && !MtkCamSocSetCsiTrim(&D->HubB.Soc, Trim, sizeof(Trim)))
    return STATUS_DEVICE_PROTOCOL_ERROR;
#endif
  return STATUS_SUCCESS;
}

static ULONG HubReadLe32(const UCHAR *Data) {
  return (ULONG)Data[0] | (ULONG)Data[1] << 8 | (ULONG)Data[2] << 16 | (ULONG)Data[3] << 24;
}

/* A zero EndTag checksum means that the ACPI template is unchecked. */
static BOOLEAN HubResourceEndTagValid(const UCHAR *Resource, ULONG Bytes) {
  if (Resource[Bytes - 2] != 0x79) return FALSE;
  if (!Resource[Bytes - 1]) return TRUE;
  UCHAR Sum = 0;
  for (ULONG I = 0; I < Bytes; ++I) Sum = (UCHAR)(Sum + Resource[I]);
  return Sum == 0;
}

/* CIRS describes the main acquisition engines. These are firmware
 * reservations, distinct from the translated resources assigned to CAMS.
 * Discovery records the validated interrupts without touching the registers. */
static NTSTATUS HubReadMainIspResources(HUB_DEVICE *D, ULONG *Interrupts) {
  UCHAR Resource[HUB_MAIN_ISP_RESOURCE_BYTES];
  *Interrupts = 0;
  NTSTATUS Status = HubReadAcpiBuffer(D, "CIRS", Resource, sizeof(Resource));
  if (!NT_SUCCESS(Status)) return Status;
  const UCHAR *Descriptor = Resource;
  for (ULONG I = 0; I < HUB_MAIN_ISP_CIRS_WINDOWS; ++I, Descriptor += HUB_MEMORY32_FIXED_BYTES) {
    if (Descriptor[0] != 0x86 || Descriptor[1] != 9 || Descriptor[2] != 0 || Descriptor[3] != 1 ||
        HubReadLe32(Descriptor + 4) != HubMainIspWindow[I].Base ||
        HubReadLe32(Descriptor + 8) != HubMainIspWindow[I].Length)
      return STATUS_DEVICE_CONFIGURATION_ERROR;
  }
  for (ULONG I = 0; I < HUB_MAIN_ISP_INTERRUPTS; ++I, Descriptor += HUB_EXTENDED_INTERRUPT_BYTES) {
    if (Descriptor[0] != 0x89 || Descriptor[1] != 6 || Descriptor[2] != 0 ||
        Descriptor[3] != 1 || Descriptor[4] != 1 || HubReadLe32(Descriptor + 5) != HubMainIspGsiv[I])
      return STATUS_DEVICE_CONFIGURATION_ERROR;
  }
  if (!HubResourceEndTagValid(Resource, sizeof(Resource))) return STATUS_DEVICE_CONFIGURATION_ERROR;
  *Interrupts = HubMainIspGsiv[0] | (HubMainIspGsiv[1] << 16);
  return STATUS_SUCCESS;
}

/* Map only after both the WDF assignment and CIRS template have passed
 * validation. Mapping reserves an address; it performs no register access. */
static NTSTATUS HubMapMainIspResources(HUB_DEVICE *D) {
  for (ULONG I = 0; I < HUB_MAIN_ISP_WINDOWS; ++I) {
    PHYSICAL_ADDRESS Physical = {.QuadPart = HubMainIspWindow[I].Base};
    D->MainIspMap[I] = MmMapIoSpaceEx(Physical, HubMainIspWindow[I].Length,
                                      PAGE_READWRITE | PAGE_NOCACHE);
    if (!D->MainIspMap[I]) return STATUS_INSUFFICIENT_RESOURCES;
  }
  D->MainIspMapped = TRUE;
  return STATUS_SUCCESS;
}

/* CDMA returns the same Memory32Fixed descriptor that the camera's
 * PNP0C02 firmware reservation publishes. Do not map ordinary RAM,
 * even if a malformed table declares it as camera memory. */
static NTSTATUS HubMapDmaPool(HUB_DEVICE *D) {
  UCHAR Resource[HUB_DMA_RESOURCE_BYTES];
  NTSTATUS Status = HubReadAcpiBuffer(D, "CDMA", Resource, sizeof(Resource));
  if (!NT_SUCCESS(Status)) return Status;

  ULONG Base = HubReadLe32(Resource + 4);
  ULONG Length = HubReadLe32(Resource + 8);
  if (Resource[0] != 0x86 || Resource[1] != 9 || Resource[2] != 0 ||
      Resource[3] != 1 || !HubResourceEndTagValid(Resource, sizeof(Resource)) ||
      Length != HUB_DMA_POOL_BYTES || (Base & (PAGE_SIZE - 1u)) ||
      Base < HUB_DRAM_START || (ULONGLONG)Base + Length > HUB_DMA_LIMIT)
    return STATUS_DEVICE_CONFIGURATION_ERROR;

  PPHYSICAL_MEMORY_RANGE Ranges = MmGetPhysicalMemoryRanges();
  if (!Ranges) return STATUS_INSUFFICIENT_RESOURCES;
  BOOLEAN Reserved = Ranges->NumberOfBytes.QuadPart > 0;
  for (const PHYSICAL_MEMORY_RANGE *R = Ranges; Reserved && R->NumberOfBytes.QuadPart; ++R) {
    ULONGLONG First = (ULONGLONG)R->BaseAddress.QuadPart;
    ULONGLONG Size = (ULONGLONG)R->NumberOfBytes.QuadPart;
    if (First < (ULONGLONG)Base + Length && (First >= Base || Size > Base - First))
      Reserved = FALSE;
  }
  ExFreePool(Ranges);
  if (!Reserved) return STATUS_DEVICE_CONFIGURATION_ERROR;

  PHYSICAL_ADDRESS Physical = {.QuadPart = Base};
  /* A single cached CPU view of reserved DRAM. The same cache maintenance
   * used for Windows allocations applies to this non-coherent DMA. */
  D->DmaPool = MmMapIoSpaceEx(Physical, Length, PAGE_READWRITE);
  if (!D->DmaPool) return STATUS_INSUFFICIENT_RESOURCES;
  D->DmaPoolBase = Base;
  return STATUS_SUCCESS;
}

/* ---- PnP and power ------------------------------------------------------------ */

static NTSTATUS HubPrepareHardware(WDFDEVICE Device, WDFCMRESLIST Raw, WDFCMRESLIST Translated) {
    T70_TRACE_ENTRY();
  HUB_DEVICE *D = HubDevice(Device);
  MTK_HUB_IO Io;
  NTSTATUS Status;
  ULONG Slot;
  ++D->Diag.Prepares;
  BOOLEAN NeedsCleanup = D->Prepared || D->CoreReady || D->SpmTarget ||
                         D->SpmQueried || D->LeaseHeld;
#if defined(MTK_CAMERA_NATIVE_ISP)
  NeedsCleanup = NeedsCleanup || D->MainDmaOpened || D->MainIspMapped;
#endif
  if (NeedsCleanup) {
    /* A reprepare can follow an incomplete ReleaseHardware. Retire
     * the prior resources before replacing its targets or interfaces. */
    Status = HubTeardown(D, FALSE);
    if (!NT_SUCCESS(Status)) {
      HubDiagWrite(D, MtkCameraHubDiagPrepareFailed);
      return (NTSTATUS)T70_TRACE_RESULT(Status);
    }
    D->Prepared = FALSE;
  }
  D->CacheLine = HubCacheLine();
  Status = HubResources(D, Raw, Translated);
  if (!NT_SUCCESS(Status) && D->MainIspSeen)
    HubDiagEvent(D, MtkCameraHubEventMainIspResources, 0xFF, 1, Status,
                 D->MainIspWindowMask | (D->MainIspInterruptMask << 16));
  if (NT_SUCCESS(Status)) Status = HubOpenTargets(D);
  if (NT_SUCCESS(Status)) {
    HubMarkStage(D, MtkCameraHubStageLease);
    Status = D->LeaseStatus = HubAcquireLease(D);
  }
  if (NT_SUCCESS(Status)) {
    RtlZeroMemory(&Io, sizeof(Io));
    Io.Context = D;
    D->SocContext[MtkCamMainA].Device = D;
    D->SocContext[MtkCamMainA].Engine = D->MainIspAssigned ? MtkCamMainA : 0xFFFFFFFFu;
    D->SocContext[MtkCamMainB].Device = D;
    D->SocContext[MtkCamMainB].Engine = MtkCamMainB;
    Io.Soc.Context = &D->SocContext[MtkCamMainA];
    Io.Soc.Read = HubSocRead; Io.Soc.Write = HubSocWrite;
    Io.Soc.LeaseRead = HubLeaseRead; Io.Soc.LeaseWrite = HubLeaseWrite;
    Io.Soc.DelayUs = HubSocDelay; Io.Soc.Fence = HubSocFence; Io.Soc.Camsv = D->Camsv;
    Io.Transfer = HubTransfer; Io.SetLine = HubSetLine; Io.ClockPin = HubClockPin; Io.DelayUs = HubDelayUs;
    Io.WaitFrame = HubWaitFrame; Io.CacheInvalidate = HubCacheInvalidate;
    Io.Lock = HubLock; Io.Unlock = HubUnlock; Io.Marker = HubMarker;
    Status = MtkCamHubInitialize(&D->Hub, &Io,
        D->Gpio[MtkHubLineAuxDvdd] ? MTK_CAMERA_SLOTS : MTK_CAMERA_SLOT_AUX_REAR) == MtkHubOk ?
        STATUS_SUCCESS : STATUS_INTERNAL_ERROR;
    if (NT_SUCCESS(Status) && D->MainIspAssigned) {
      MTK_HUB_IO IoB = Io;
      IoB.Soc.Context = &D->SocContext[MtkCamMainB];
      if (MtkCamHubInitialize(&D->HubB, &IoB,
          D->Gpio[MtkHubLineAuxDvdd] ? MTK_CAMERA_SLOTS : MTK_CAMERA_SLOT_AUX_REAR) != MtkHubOk)
        Status = STATUS_INTERNAL_ERROR;
    }
  }
  if (NT_SUCCESS(Status)) {
    NTSTATUS Trim = HubReadCsiTrim(D);
    ULONG TrimPorts = 0;
    for (Slot = 0; Slot < MTK_CAMERA_SLOTS; ++Slot)
      if (D->Hub.Soc.CsiTrim[Slot]) TrimPorts |= 1u << Slot;
    HubDiagEvent(D, MtkCameraHubEventCsiTrim, 0xFF, 0, Trim, TrimPorts);
    ULONG MainIspInterrupts;
    NTSTATUS MainIsp = HubReadMainIspResources(D, &MainIspInterrupts);
    HubDiagEvent(D, MtkCameraHubEventMainIspResources, 0xFF, 0, MainIsp, MainIspInterrupts);
    if (D->MainIspAssigned) {
      NTSTATUS Assigned = NT_SUCCESS(MainIsp) ? HubMapMainIspResources(D) :
          STATUS_DEVICE_CONFIGURATION_ERROR;
      HubDiagEvent(D, MtkCameraHubEventMainIspResources, 0xFF, 1, Assigned,
                   D->MainIspWindowMask | (D->MainIspInterruptMask << 16));
      if (!NT_SUCCESS(Assigned)) Status = Assigned;
#if defined(MTK_CAMERA_NATIVE_ISP)
      else Status = HubPrepareMainBackend(D);
#endif
    }
    if (NT_SUCCESS(Status)) {
#if defined(MTK_CAMERA_NATIVE_ISP)
      if (!D->MainIspAssigned) {
#endif
        NTSTATUS Pool = HubMapDmaPool(D);
        HubDiagEvent(D, MtkCameraHubEventDmaPool, 0xFF, 0, Pool,
                     NT_SUCCESS(Pool) ? HUB_DMA_POOL_BYTES : 0);
#if defined(MTK_CAMERA_NATIVE_ISP)
      }
#endif
      WdfWaitLockAcquire(D->Control, NULL);
      D->CoreReady = TRUE;
      Status = HubStatus(MtkCamHubQuiesce(&D->Hub));
      if (NT_SUCCESS(Status) && D->MainLinked)
        Status = HubStatus(MtkCamHubQuiesce(&D->HubB));
      if (NT_SUCCESS(Status)) {
        HubMarkStage(D, MtkCameraHubStageQuiesced);
        /* No sensor answering is not a hub failure: Query reports it. */
        MtkCamHubProbe(&D->Hub);
        for (Slot = 0; Slot < D->Hub.SlotCount; ++Slot)
          HubDiagEvent(D, MtkCameraHubEventProbe, (UCHAR)Slot, 0, (NTSTATUS)D->Hub.ProbeStatus[Slot],
                       D->Hub.Sensor[Slot].Desc ? D->Hub.Sensor[Slot].Desc->Id : 0);
        if (D->MainLinked) {
          MtkCamHubProbe(&D->HubB);
          for (Slot = 0; Slot < D->HubB.SlotCount; ++Slot)
            HubDiagEvent(D, MtkCameraHubEventProbe, (UCHAR)Slot, MtkCamMainB,
                         (NTSTATUS)D->HubB.ProbeStatus[Slot],
                         D->HubB.Sensor[Slot].Desc ? D->HubB.Sensor[Slot].Desc->Id : 0);
        }
        HubMarkStage(D, MtkCameraHubStageProbed);
#if defined(MTK_CAMERA_NATIVE_ISP)
        if (D->MainIspAssigned) Status = HubReleaseMainIdlePower(D);
        else HubReserveBuffers(D);
#else
        HubReserveBuffers(D);
#endif
      }
      WdfWaitLockRelease(D->Control);
    }
  }
  if (!NT_SUCCESS(Status)) {
    HubDiagFail(D, D->Diag.StageNow, Status);
    HubDiagWrite(D, MtkCameraHubDiagPrepareFailed);
    NTSTATUS Cleanup = HubTeardown(D, TRUE);
    if (!NT_SUCCESS(Cleanup)) Status = Cleanup;
    return (NTSTATUS)T70_TRACE_RESULT(Status);
  }
  D->Prepared = TRUE;
  HubDiagStage(D, MtkCameraHubStagePrepared);
  HubDiagWrite(D, MtkCameraHubDiagPrepare);
  return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

/* C2PR publishes the probed auxiliary slot before ACPI can enumerate its
 * AVStream endpoint. Call outside Control so ACPI can deliver Device Check. */
static NTSTATUS HubSetAuxPresence(HUB_DEVICE *D, ULONG Present) {
  ACPI_EVAL_INPUT_BUFFER_SIMPLE_INTEGER In = {0};
  union {
    ACPI_EVAL_OUTPUT_BUFFER Header;
    UCHAR Bytes[sizeof(ACPI_EVAL_OUTPUT_BUFFER) + sizeof(ULONGLONG)];
  } Reply = {0};
  const ACPI_EVAL_OUTPUT_BUFFER *Out = &Reply.Header;
  const ULONG Start = FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER, Argument[0].Data);
  WDF_MEMORY_DESCRIPTOR Input, Output;
  WDF_REQUEST_SEND_OPTIONS Options;
  ULONG_PTR Returned = 0;
  ULONGLONG Result = 0;
  NTSTATUS Status;
  USHORT Index;

  In.Signature = ACPI_EVAL_INPUT_BUFFER_SIMPLE_INTEGER_SIGNATURE;
  RtlCopyMemory(In.MethodName, "C2PR", 4);
  In.IntegerArgument = Present;
  WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&Input, &In, sizeof(In));
  WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&Output, &Reply, sizeof(Reply));
  WDF_REQUEST_SEND_OPTIONS_INIT(&Options, WDF_REQUEST_SEND_OPTION_TIMEOUT);
  WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&Options, WDF_REL_TIMEOUT_IN_MS(200));
  Status = WdfIoTargetSendIoctlSynchronously(WdfDeviceGetIoTarget(D->Device), NULL,
      IOCTL_ACPI_EVAL_METHOD, &Input, &Output, &Options, &Returned);
  if (!NT_SUCCESS(Status)) return Status;
  if (Returned < sizeof(*Out) || Returned > sizeof(Reply) ||
      Out->Signature != ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE || Out->Count != 1 ||
      Out->Length > Returned || Out->Length < Start ||
      Out->Argument[0].Type != ACPI_METHOD_ARGUMENT_INTEGER ||
      (Out->Argument[0].DataLength != sizeof(ULONG) && Out->Argument[0].DataLength != sizeof(ULONGLONG)) ||
      Out->Argument[0].DataLength > Out->Length - Start)
    return STATUS_DEVICE_PROTOCOL_ERROR;
  for (Index = 0; Index < Out->Argument[0].DataLength; ++Index)
    Result |= (ULONGLONG)Out->Argument[0].Data[Index] << (8u * Index);
  return Result == Present ? STATUS_SUCCESS : STATUS_DEVICE_NOT_READY;
}

static NTSTATUS HubReleaseHardware(WDFDEVICE Device, WDFCMRESLIST Translated) {
    T70_TRACE_ENTRY();
  HUB_DEVICE *D = HubDevice(Device);
  BOOLEAN AuxLayout = D->I2cCount == HUB_I2C;
  NTSTATUS Status;
  UNREFERENCED_PARAMETER(Translated);
  ++D->Diag.Releases;
  Status = HubTeardown(D, FALSE);
  if (!NT_SUCCESS(Status)) {
    HubDiagWrite(D, MtkCameraHubDiagRelease);
    return (NTSTATUS)T70_TRACE_RESULT(Status);
  }
  D->Prepared = FALSE;
  if (AuxLayout)
    HubDiagEvent(D, MtkCameraHubEventPresence, MTK_CAMERA_SLOT_AUX_REAR, 0, HubSetAuxPresence(D, 0), 0);
  HubDiagWrite(D, MtkCameraHubDiagRelease);
  return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

static NTSTATUS HubD0Ready(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Previous) {
    T70_TRACE_POWER(Previous);
  HUB_DEVICE *D = HubDevice(Device);
  ULONG Present = 0;
  uint32_t W, H, Stride, Bytes;
  UNREFERENCED_PARAMETER(Previous);
  ++D->Diag.D0Entries;
  WdfWaitLockAcquire(D->Control, NULL);
  BOOLEAN MainReady = FALSE;
#if defined(MTK_CAMERA_NATIVE_ISP)
  if (D->MainIspAssigned && D->CoreReady && D->MainLinked && !D->MainQuarantined &&
      D->MainInterrupt[0] && D->MainInterrupt[1]) {
    MainReady = TRUE;
    D->MainInterruptsConnected = TRUE;
    InterlockedExchange(&D->MainIrqLive[0], 0);
    InterlockedExchange(&D->MainIrqLive[1], 0);
  }
#endif
  if (D->MainIspAssigned && !MainReady) {
    D->InD0 = FALSE;
    D->IrqLive = FALSE;
    HubDiagEvent(D, MtkCameraHubEventMainIspResources, 0xFF, 3, STATUS_NOT_SUPPORTED,
                 D->MainIspWindowMask | (D->MainIspInterruptMask << 16));
    HubDiagWrite(D, MtkCameraHubDiagD0Entry);
    WdfWaitLockRelease(D->Control);
    return (NTSTATUS)T70_TRACE_RESULT(STATUS_NOT_SUPPORTED);
  }
  D->IrqLive = !MainReady;
  if (D->CoreReady && D->Hub.Active < 0 && (!D->MainLinked || D->HubB.Active < 0)) {
    MTK_HUB_STATUS Quiesce = MtkCamHubQuiesce(&D->Hub);
    if (Quiesce == MtkHubOk && D->MainLinked) Quiesce = MtkCamHubQuiesce(&D->HubB);
    if (Quiesce == MtkHubOk && MtkCamHubMode(&D->Hub, MTK_CAMERA_SLOT_AUX_REAR, &W, &H, &Stride, &Bytes) == MtkHubOk)
      Present = 1;
  }
  if (D->I2cCount == HUB_I2C) {
    NTSTATUS Status;
    WdfWaitLockRelease(D->Control);
    Status = HubSetAuxPresence(D, Present);
    WdfWaitLockAcquire(D->Control, NULL);
    HubDiagEvent(D, MtkCameraHubEventPresence, MTK_CAMERA_SLOT_AUX_REAR, (UCHAR)Present, Status, 0);
  }
  D->InD0 = TRUE;
  /* A client resumed before the hub starts its stream from here. */
  for (ULONG Slot = 0; Slot < MTK_CAMERA_SLOTS; ++Slot)
    if (D->Clients[Slot].Open && D->Clients[Slot].Ready) D->Clients[Slot].Ready(D->Clients[Slot].ReadyContext);
  HubDiagStage(D, MtkCameraHubStageD0Entry);
  HubDiagWrite(D, MtkCameraHubDiagD0Entry);
  WdfWaitLockRelease(D->Control);
  return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

static NTSTATUS HubD0Stopping(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Target) {
    T70_TRACE_POWER(Target);
  HUB_DEVICE *D = HubDevice(Device);
  NTSTATUS Status = STATUS_SUCCESS;
  UNREFERENCED_PARAMETER(Target);
  ++D->Diag.D0Exits;
  WdfWaitLockAcquire(D->Control, NULL);
  D->InD0 = FALSE;
  if (D->CoreReady) {
#if defined(MTK_CAMERA_NATIVE_ISP)
    if (D->MainIspAssigned) {
      Status = HubQuiesceMainLocked(D);
      if (!NT_SUCCESS(Status)) D->MainQuarantined = TRUE;
    } else
#endif
    {
      (void)HubStopLocked(D);
      HubFlashLocked(D, FALSE, 0);
      (void)MtkCamHubQuiesce(&D->Hub);
      if (!D->BuffersReserved) (void)HubDiscardIdleRing(D);
    }
  }
  /* The framework disconnects the interrupt after this callback returns. */
  D->IrqLive = FALSE;
#if defined(MTK_CAMERA_NATIVE_ISP)
  D->MainInterruptsConnected = FALSE;
  InterlockedExchange(&D->MainIrqLive[0], 0);
  InterlockedExchange(&D->MainIrqLive[1], 0);
#endif
  HubDiagWrite(D, MtkCameraHubDiagD0Exit);
  WdfWaitLockRelease(D->Control);
  return (NTSTATUS)T70_TRACE_RESULT(Status);
}

static NTSTATUS HubQueryRemove(WDFDEVICE Device) {
  HUB_DEVICE *D = HubDevice(Device);
  NTSTATUS Status = InterlockedCompareExchange(&D->InterfaceRefs, 0, 0) ? STATUS_DEVICE_BUSY : STATUS_SUCCESS;
  WdfWaitLockAcquire(D->Control, NULL);
#if defined(MTK_CAMERA_NATIVE_ISP)
  if (D->MainQuarantined || D->Hub.MainDmaMayWrite || D->Hub.MainPower.Owned ||
      D->HubB.MainDmaMayWrite || D->HubB.MainPower.Owned)
    Status = STATUS_DEVICE_BUSY;
#endif
  HubDiagWrite(D, MtkCameraHubDiagQueryRemove);
  WdfWaitLockRelease(D->Control);
  return Status;
}

static NTSTATUS HubDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT Init) {
    T70_TRACE_ENTRY();
  WDF_PNPPOWER_EVENT_CALLBACKS Pnp;
  WDF_OBJECT_ATTRIBUTES Attributes;
  WDF_QUERY_INTERFACE_CONFIG Query;
  WDF_TIMER_CONFIG TimerConfig;
  WDF_DPC_CONFIG DpcConfig;
  WDF_WORKITEM_CONFIG WorkConfig;
  MTK_CAMERA_HUB_INTERFACE Interface;
  WDFDEVICE Device;
  HUB_DEVICE *D;
  NTSTATUS Status;
  ULONG I;
  UNREFERENCED_PARAMETER(Driver);

  WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&Pnp);
  Pnp.EvtDevicePrepareHardware = HubPrepareHardware;
  Pnp.EvtDeviceReleaseHardware = HubReleaseHardware;
  /* Start waits for a frame, so advertise hub availability only while the
   * capture interrupt is enabled. */
  Pnp.EvtDeviceD0EntryPostInterruptsEnabled = HubD0Ready;
  Pnp.EvtDeviceD0ExitPreInterruptsDisabled = HubD0Stopping;
  Pnp.EvtDeviceQueryRemove = HubQueryRemove;
  WdfDeviceInitSetPnpPowerEventCallbacks(Init, &Pnp);
  WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attributes, HUB_DEVICE);
  Status = WdfDeviceCreate(&Init, &Attributes, &Device);
  if (!NT_SUCCESS(Status)) return (NTSTATUS)T70_TRACE_RESULT(Status);
  D = HubDevice(Device);
  D->Device = Device;
  D->ActiveSlot = -1;
  KeInitializeSpinLock(&D->RingLock);
  KeInitializeEvent(&D->FrameEvent, SynchronizationEvent, FALSE);
#if defined(MTK_CAMERA_NATIVE_ISP)
  for (I = 0; I < HUB_MAIN_ISP_INTERRUPTS; ++I) {
    D->MainActiveSlot[I] = -1;
    KeInitializeEvent(&D->MainFrameEvent[I], SynchronizationEvent, FALSE);
  }
#endif
  for (I = 0; I < MTK_CAMERA_SLOTS; ++I) { D->Clients[I].Device = D; D->Clients[I].Slot = I; }
  WDF_OBJECT_ATTRIBUTES_INIT(&Attributes);
  Attributes.ParentObject = Device;
  Status = WdfWaitLockCreate(&Attributes, &D->Control);
  if (!NT_SUCCESS(Status)) return (NTSTATUS)T70_TRACE_RESULT(Status);
  WDF_DPC_CONFIG_INIT(&DpcConfig, HubDpc);
  DpcConfig.AutomaticSerialization = FALSE;
  WDF_OBJECT_ATTRIBUTES_INIT(&Attributes);
  Attributes.ParentObject = Device;
  Status = WdfDpcCreate(&DpcConfig, &Attributes, &D->FrameDpc);
  if (!NT_SUCCESS(Status)) return (NTSTATUS)T70_TRACE_RESULT(Status);
  WDF_TIMER_CONFIG_INIT(&TimerConfig, HubFlashTimer);
  WDF_OBJECT_ATTRIBUTES_INIT(&Attributes);
  Attributes.ParentObject = Device;
  Status = WdfTimerCreate(&TimerConfig, &Attributes, &D->FlashTimer);
  if (!NT_SUCCESS(Status)) return (NTSTATUS)T70_TRACE_RESULT(Status);
  WDF_WORKITEM_CONFIG_INIT(&WorkConfig, HubFlashWork);
  WDF_OBJECT_ATTRIBUTES_INIT(&Attributes);
  Attributes.ParentObject = Device;
  Status = WdfWorkItemCreate(&WorkConfig, &Attributes, &D->FlashWork);
  if (!NT_SUCCESS(Status)) return (NTSTATUS)T70_TRACE_RESULT(Status);

  RtlZeroMemory(&Interface, sizeof(Interface));
  Interface.Header.Size = sizeof(Interface);
  Interface.Header.Version = MTK_CAMERA_HUB_INTERFACE_VERSION;
  Interface.Header.Context = D;
  Interface.Header.InterfaceReference = HubReference;
  Interface.Header.InterfaceDereference = HubDereference;
  Interface.Query = HubQuery;
  Interface.Open = HubOpen;
  Interface.Start = HubStart;
  Interface.AcquireFrame = HubAcquireFrame;
  Interface.ReleaseFrame = HubReleaseFrame;
  Interface.SetExposure = HubSetExposure;
  Interface.SetFlash = HubSetFlash;
  Interface.Stop = HubStop;
  Interface.Close = HubClose;
  WDF_QUERY_INTERFACE_CONFIG_INIT(&Query, (PINTERFACE)&Interface, &GUID_MTK_CAMERA_HUB_INTERFACE_V1, NULL);
  Status = WdfDeviceAddQueryInterface(Device, &Query);
  if (!NT_SUCCESS(Status)) return (NTSTATUS)T70_TRACE_RESULT(Status);
  Status = WdfDeviceCreateDeviceInterface(Device, &GUID_DEVINTERFACE_MTK_CAMERA_HUB, NULL);
  if (!NT_SUCCESS(Status)) return (NTSTATUS)T70_TRACE_RESULT(Status);
  {
    WDF_DEVICE_POWER_POLICY_IDLE_SETTINGS Idle;
    WDF_DEVICE_POWER_POLICY_IDLE_SETTINGS_INIT(&Idle, IdleCannotWakeFromS0);
    Idle.IdleTimeout = 2000;
    Idle.DxState = PowerDeviceD3;
    Idle.UserControlOfIdleSettings = IdleDoNotAllowUserControl;
    Status = WdfDeviceAssignS0IdleSettings(Device, &Idle);
    if (!NT_SUCCESS(Status)) return (NTSTATUS)T70_TRACE_RESULT(Status);
  }
  HubDiagStage(D, MtkCameraHubStageDeviceAdd);
  HubDiagWrite(D, MtkCameraHubDiagDeviceAdd);
  return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath) {
    T70_TRACE_ENTRY();
  WDF_DRIVER_CONFIG Config;
  WDF_DRIVER_CONFIG_INIT(&Config, HubDeviceAdd);
  Config.DriverPoolTag = 'bHcM';
  return (NTSTATUS)T70_TRACE_RESULT(WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &Config, WDF_NO_HANDLE));
}

#undef T70_TRACE_DRIVER
