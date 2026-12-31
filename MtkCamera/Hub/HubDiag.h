/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_CAMERA_HUB_DIAG_H_
#define MTK_CAMERA_HUB_DIAG_H_
/*
 * Diagnostic record: REG_BINARY "MtkCameraHubDiag" under the CAMS device's
 * Device Parameters key (Enum\ACPI\HANA67AB or HANA67AF).
 * Version 2 appends the auxiliary slot to the original little-endian record,
 * with no padding; the offsets below are checked at compile time and
 * mirrored by Platforms/Teclast/t70proPkg/Tools/decode-camera-diag.py.
 *
 * Written only at PASSIVE_LEVEL. Windows' lazy registry writer handles disk
 * persistence. The current record remains readable during device failures
 * and power transitions without blocking on a flush of the SYSTEM hive.
 * Start-stage markers (reason 7): the first time a stage is reached since
 * DeviceAdd, and at each stage of a slot's start until its first stream
 * ran, the record is written before the stage's hardware access begins.
 * Reading for the record never touches the hardware.
 *
 * Header (0x000): magic "MCHG", version, size, sequence (writes since
 *   DeviceAdd), reason, flags, ms since boot, stage now (StageMask bit).
 * Start (0x020): StageMask (bit n: stage n reached since DeviceAdd), the
 *   last failure (stage, NTSTATUS), PrepareHardware, D0Entry, D0Exit and
 *   ReleaseHardware counts, status of the previous registry write.
 * Resources (0x040): memory, I2C, GPIO and function-config resource counts,
 *   raw interrupt vector and flags, SPM CAM lease status, cache line bytes.
 * Slots (0x060, 0x20 each, rear then front): probe result, sensor ID,
 *   IDs read per candidate, last sensor failure, raw size, CSI route.
 * Hub (0x0a0): active slot, hub and SoC stages and failures, CAMSV status,
 *   result of the last start, starts, line and clock state.
 * Counters (0x0c0): interrupt, frame ring and interface counters since
 *   DeviceAdd (ring counters of the current or last stream), modulo 2^32.
 * Buffers (0x100): count, bytes each, physical addresses.
 * Interface (0x120): interface references, opens, closes, events logged.
 * Events (0x130): ring of the last 16 events, entry EventCount % 16 is next.
 * Auxiliary slot (0x230): the probe and CSI route for cam2.
 *
 * REG_BINARY "MtkCameraHubRegisters" beside it: the registers of the capture
 * path when a start last failed with the camera powered (reason 9), as pairs
 * of physical address and value (MtkCamSocSnapshot).
 */
#include <stdint.h>
#include <stddef.h>

#define MTK_CAMERA_HUB_DIAG_MAGIC 0x4748434dU /* "MCHG" */
#define MTK_CAMERA_HUB_DIAG_VERSION 2U
#define MTK_CAMERA_HUB_DIAG_EVENTS 16U
#define MTK_CAMERA_HUB_DIAG_LAYOUT 1U /* IMGO XSIZE at 0x430 */

typedef enum {
  MtkCameraHubDiagDeviceAdd = 1,
  MtkCameraHubDiagPrepare = 2,
  MtkCameraHubDiagPrepareFailed = 3,
  MtkCameraHubDiagD0Entry = 4,
  MtkCameraHubDiagD0Exit = 5,
  MtkCameraHubDiagRelease = 6,
  MtkCameraHubDiagStage = 7,
  MtkCameraHubDiagStart = 8,
  MtkCameraHubDiagStartFailed = 9,
  MtkCameraHubDiagStop = 10,
  MtkCameraHubDiagInterface = 11,
  MtkCameraHubDiagFlash = 12,
  MtkCameraHubDiagQueryRemove = 13
} MTK_CAMERA_HUB_DIAG_REASON;

/* Flags */
#define MTK_CAMERA_HUB_DIAG_PREPARED   0x0001U
#define MTK_CAMERA_HUB_DIAG_IN_D0      0x0002U
#define MTK_CAMERA_HUB_DIAG_LEASE      0x0004U /* CAM lease held */
#define MTK_CAMERA_HUB_DIAG_STREAMING  0x0008U
#define MTK_CAMERA_HUB_DIAG_FLASH      0x0010U /* flash LED on */
#define MTK_CAMERA_HUB_DIAG_FLASH_TIMER 0x0020U
#define MTK_CAMERA_HUB_DIAG_REAR_OPEN  0x0040U
#define MTK_CAMERA_HUB_DIAG_FRONT_OPEN 0x0080U
#define MTK_CAMERA_HUB_DIAG_STREAMED   0x0100U /* a stream ran since DeviceAdd */
#define MTK_CAMERA_HUB_DIAG_AUX_LAYOUT 0x0200U
#define MTK_CAMERA_HUB_DIAG_AUX_OPEN   0x0400U

/* StageMask bits; hub core stages (MTK_HUB_STAGE) are 16 + stage. */
typedef enum {
  MtkCameraHubStageDeviceAdd = 0,
  MtkCameraHubStageResources = 1,
  MtkCameraHubStageMapped = 2,
  MtkCameraHubStageInterrupt = 3,
  MtkCameraHubStageTargets = 4,
  MtkCameraHubStageLease = 5,
  MtkCameraHubStageQuiesced = 6,
  MtkCameraHubStageProbed = 7,
  MtkCameraHubStageBuffers = 8,
  MtkCameraHubStagePrepared = 9,
  MtkCameraHubStageD0Entry = 10,
  MtkCameraHubStageOpened = 11,
  MtkCameraHubStageFrame = 12,
  MtkCameraHubStageCoreBase = 16
} MTK_CAMERA_HUB_STAGE;

typedef enum {
  MtkCameraHubEventProbe = 1,     /* Status MTK_SENSOR_STATUS, Value sensor ID */
  MtkCameraHubEventStart = 2,     /* Status NTSTATUS, Detail MTK_HUB_STATUS,
                                     Value port | mux << 16 | layout << 24 */
  MtkCameraHubEventStop = 3,      /* Status NTSTATUS, Value frames published */
  MtkCameraHubEventOpen = 4,
  MtkCameraHubEventClose = 5,     /* Value frames still held, released here */
  MtkCameraHubEventFlash = 6,     /* Detail on, Value timeout ms, Status NTSTATUS */
  MtkCameraHubEventLease = 7,     /* Detail 1 query, 2 acquire, 3 query V2, 4 release; Status NTSTATUS */
  MtkCameraHubEventTarget = 8,    /* Detail resource index (I2C 0-6, GPIO 16-24,
                                     clock 32-34), Status NTSTATUS.
                                     GPIO Value 0 open, 1 initial low write. */
  MtkCameraHubEventExposure = 9,  /* Status NTSTATUS, Value lines */
  MtkCameraHubEventBuffers = 10,  /* Status NTSTATUS, Value bytes each */
  MtkCameraHubEventFocus = 11,    /* Detail actuator address, Value focus code */
  MtkCameraHubEventPresence = 12, /* Detail requested ACPI presence, Status NTSTATUS */
  MtkCameraHubEventCamsv = 13, /* Error bits, Detail 1 startup retry, 2 live recovery */
  MtkCameraHubEventCsiTrim = 14, /* Status ACPI evaluation result, Value bit mask of trimmed CSI ports */
  MtkCameraHubEventDmaPool = 15, /* Status firmware reservation result, Value bytes mapped */
  MtkCameraHubEventGeometry = 16, /* first good stream, Detail 0 SENINF or 1 CAMSV, Value measured size */
  MtkCameraHubEventDmaTail = 17,  /* failed rear attempt, Value changed bytes | length per buffer << 16 */
  MtkCameraHubEventDmaTimeline = 18, /* hardware progress could not be reconciled, Value reason */
  MtkCameraHubEventFbcStartup = 19, /* raw FBC_CTL2, Detail attempt << 4 | step */
  MtkCameraHubEventMainIspResources = 20 /* CAM A GSIV | CAM B GSIV << 16, Status CIRS validation */
} MTK_CAMERA_HUB_EVENT_KIND;

typedef struct {
  uint32_t Ms;        /* ms since boot */
  uint8_t Kind;       /* MTK_CAMERA_HUB_EVENT_KIND */
  uint8_t Slot;       /* 0 rear, 1 front, 2 rear auxiliary, 0xff none */
  uint8_t Stage;      /* hub core stage at the event */
  uint8_t Detail;
  uint32_t Status;
  uint32_t Value;
} MTK_CAMERA_HUB_DIAG_EVENT;

typedef struct {
  uint32_t Probe;     /* present | probe status << 8 | address << 16 | Bayer << 24 */
  uint32_t SensorId;
  uint32_t ProbedId[2];
  uint32_t Failed;    /* sensor step | status << 8 | register << 16 */
  uint32_t Size;      /* width | height << 16 */
  uint32_t Route;     /* port | lanes << 16 | packets seen << 24 */
  uint32_t Reserved; /* version 2 CSI data type; zero when no stream mode is available */
} MTK_CAMERA_HUB_DIAG_SLOT;

typedef struct {
  uint32_t Magic, Version, Size, Sequence, Reason, Flags, MsSinceBoot, StageNow;
  uint32_t StageMask, FailStage, FailStatus, Prepares, D0Entries, D0Exits, Releases, DiagWriteStatus;
  uint32_t MemoryCount, I2cCount, GpioCount, FunctionCount;
  uint32_t InterruptVector, InterruptFlags, LeaseStatus, CacheLine;
  MTK_CAMERA_HUB_DIAG_SLOT Slots[2];
  int32_t Active;
  uint32_t HubStage;      /* stage | failed stage << 8 | failed status << 16 | failed slot << 24 */
  uint32_t SocStage;      /* stage | failed stage << 8 | failed status << 16 */
  uint32_t SocFailedValue;
  uint32_t CamsvStatus;
  uint32_t Capture;       /* frame seen | mux << 8 | layout << 16 */
  uint32_t Tries;         /* receiver starts | capture starts << 16 */
  uint32_t Lines;         /* MTK_HUB_LINE bit mask | sensor clocks << 16 */
  uint32_t IsrCalls, DpcCalls, Sofs, Dones, Errors, Overruns, Published, Discarded;
  uint32_t Resyncs, NoBuffer, ArmFailures, Acquired, Starts, StartFailures, Stops, FlashOns;
  uint32_t BufferCount, BufferBytes, BufferPhysical[6];
  uint32_t InterfaceRefs, Opens, Closes, EventCount;
  MTK_CAMERA_HUB_DIAG_EVENT Events[MTK_CAMERA_HUB_DIAG_EVENTS];
  MTK_CAMERA_HUB_DIAG_SLOT AuxSlot;
} MTK_CAMERA_HUB_DIAG_RECORD;

#define MTK_CAMERA_HUB_DIAG_ASSERT(X, M) _Static_assert(X, M)
MTK_CAMERA_HUB_DIAG_ASSERT(sizeof(MTK_CAMERA_HUB_DIAG_EVENT) == 16, "event");
MTK_CAMERA_HUB_DIAG_ASSERT(sizeof(MTK_CAMERA_HUB_DIAG_SLOT) == 32, "slot");
MTK_CAMERA_HUB_DIAG_ASSERT(offsetof(MTK_CAMERA_HUB_DIAG_RECORD, StageMask) == 0x020, "start");
MTK_CAMERA_HUB_DIAG_ASSERT(offsetof(MTK_CAMERA_HUB_DIAG_RECORD, MemoryCount) == 0x040, "resources");
MTK_CAMERA_HUB_DIAG_ASSERT(offsetof(MTK_CAMERA_HUB_DIAG_RECORD, Slots) == 0x060, "slots");
MTK_CAMERA_HUB_DIAG_ASSERT(offsetof(MTK_CAMERA_HUB_DIAG_RECORD, Active) == 0x0a0, "hub");
MTK_CAMERA_HUB_DIAG_ASSERT(offsetof(MTK_CAMERA_HUB_DIAG_RECORD, IsrCalls) == 0x0c0, "counters");
MTK_CAMERA_HUB_DIAG_ASSERT(offsetof(MTK_CAMERA_HUB_DIAG_RECORD, BufferCount) == 0x100, "buffers");
MTK_CAMERA_HUB_DIAG_ASSERT(offsetof(MTK_CAMERA_HUB_DIAG_RECORD, InterfaceRefs) == 0x120, "interface");
MTK_CAMERA_HUB_DIAG_ASSERT(offsetof(MTK_CAMERA_HUB_DIAG_RECORD, Events) == 0x130, "events");
MTK_CAMERA_HUB_DIAG_ASSERT(offsetof(MTK_CAMERA_HUB_DIAG_RECORD, AuxSlot) == 0x230, "aux slot");
MTK_CAMERA_HUB_DIAG_ASSERT(sizeof(MTK_CAMERA_HUB_DIAG_RECORD) == 0x250, "record size");

#endif
