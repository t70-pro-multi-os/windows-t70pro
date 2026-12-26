/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_BUTTONS_DIAG_H_
#define MTK_BUTTONS_DIAG_H_
/*
 * Diagnostic record: REG_BINARY "MtkButtonsDiag" under the KPD0 device's
 * Device Parameters key (Enum\ACPI\HANA6790\<instance>\Device Parameters),
 * rewritten whole at each write. Version 1, little-endian, naturally aligned
 * with no padding; the offsets below are checked at compile time and
 * mirrored by Platforms/Teclast/t70proPkg/Tools/decode-buttons-diag.py.
 *
 * Written only at PASSIVE_LEVEL: at the end of DeviceAdd (9) and
 * PrepareHardware (1, or 2 when it failed), at the end of D0Entry (3), from
 * the worker after a key event, an inbox write or a change of the injection
 * target or PMIC path (4), from the worker as a heartbeat (5: every 2 s for
 * 20 s after D0Entry, then every 60 s), at the end of D0Exit (6), in
 * ReleaseHardware (7) and from the injection target removal callbacks (8).
 * A work item of its own writes the newest state, so records made during a
 * registry write that waits are merged into one; the system flushes the hive.
 * Repeated identical failures are logged as one event. Reading registers for
 * the record never writes the hardware; register snapshots are the driver's
 * own reads.
 *
 * Header (0x000): magic "MBDG", version, size, sequence (writes since
 *   DeviceAdd), reason, flags, ms since boot, ms since D0Entry (NO_TIME when
 *   not in D0).
 * Start (0x020): bit n of StageMask is stage n reached since DeviceAdd;
 *   the last failure (stage, NTSTATUS); PrepareHardware, D0Entry, D0Exit and
 *   ReleaseHardware counts; status of the previous registry write.
 * Resources (0x040): raw resource count, raw memory start/length/flags, raw
 *   interrupt vector, raw interrupt flags | share << 16, translated vector,
 *   WDF interrupt info at D0Entry (mode | polarity << 8 | share << 16 |
 *   vector matched << 24; NO_TIME when not read).
 * KPD (0x060): register snapshots (KP_MEM1-5, KP_DEBOUNCE, KP_SEL, KP_EN)
 *   found at D0Entry before programming, read back after programming, at
 *   the last key event and the latest sample.
 * PMIC (0x0b0): first read after D0Entry, at the last key event, latest.
 * Counters (0x0e0..0x19f): interrupt, sampling, PMIC, per key and
 *   injection counters, modulo 2^32. The power-key path is the flag
 *   KEY_INTERRUPT, an event PMIC_PATH at each change, the calls of the PMIC
 *   wake driver (0x0f8) and the status of the last one (0x0fc); drivers before
 *   0.1.5.17 wrote zero in both words and never set the flag.
 * State (0x1a0): volume physical/wanted/delivered and power level; ignored
 *   keys, queued writes, resynchronization pending; events logged.
 * Events (0x1b0): ring of the last 16 events, entry EventCount % 16 is next.
 */
#include <stdint.h>
#include <stddef.h>

#define MTK_BUTTONS_DIAG_MAGIC 0x4744424dU /* "MBDG" */
#define MTK_BUTTONS_DIAG_VERSION 1U
#define MTK_BUTTONS_DIAG_NO_TIME 0xffffffffU
#define MTK_BUTTONS_DIAG_EVENTS 16U

typedef enum {
  MtkButtonsDiagPrepare = 1,
  MtkButtonsDiagPrepareFailed = 2,
  MtkButtonsDiagD0Entry = 3,
  MtkButtonsDiagEvent = 4,
  MtkButtonsDiagHeartbeat = 5,
  MtkButtonsDiagD0Exit = 6,
  MtkButtonsDiagRelease = 7,
  MtkButtonsDiagTarget = 8,
  MtkButtonsDiagDeviceAdd = 9
} MTK_BUTTONS_DIAG_REASON;

/* Flags */
#define MTK_BUTTONS_DIAG_PREPARED          0x0001U
#define MTK_BUTTONS_DIAG_IN_D0             0x0002U
#define MTK_BUTTONS_DIAG_INTERRUPT         0x0004U /* KPD interrupt resource assigned */
#define MTK_BUTTONS_DIAG_TARGET_OPEN       0x0008U
#define MTK_BUTTONS_DIAG_PMIC_SNAPSHOT     0x0010U /* captured-event lease held */
#define MTK_BUTTONS_DIAG_EVENTS_TRUSTED    0x0020U
#define MTK_BUTTONS_DIAG_ACK_PENDING       0x0040U /* snapshot waits for its acknowledgement */
#define MTK_BUTTONS_DIAG_RESYNC_PENDING    0x0100U
#define MTK_BUTTONS_DIAG_PMIC_FAILING      0x0200U /* last power-key read failed */
#define MTK_BUTTONS_DIAG_KPD_INVALID       0x0400U /* last KPD sample was invalid */
#define MTK_BUTTONS_DIAG_KEY_INTERRUPT     0x0800U /* power key from the PMIC interrupt, not polled */

/* Since 0.1.5.19. Older records leave both bits clear. */
#define MTK_BUTTONS_DIAG_DISPLAY_OFF       0x1000U
#define MTK_BUTTONS_DIAG_KEY_TIMER         0x2000U /* 200 ms fallback or pending delivery retry */

/* StageMask bits */
typedef enum {
  MtkButtonsStageDeviceAdd = 0,
  MtkButtonsStageResources = 1,
  MtkButtonsStageMapped = 2,
  MtkButtonsStageInterrupt = 3,
  MtkButtonsStagePrepared = 4,
  MtkButtonsStageD0Entry = 5,
  MtkButtonsStageKpdProgrammed = 6,
  MtkButtonsStagePolling = 7,
  MtkButtonsStageKpdSample = 8,
  MtkButtonsStagePmicSample = 9,
  MtkButtonsStageTargetOpen = 10,
  MtkButtonsStageWrite = 11,
  MtkButtonsStageKeyEvent = 12,
  MtkButtonsStagePmicQuery = 13,
  MtkButtonsStagePmicLease = 14
} MTK_BUTTONS_STAGE;

/* Event kinds */
typedef enum {
  MtkButtonsEventKey = 1,       /* physical edge; Detail bit0: ignored (held at start) */
  MtkButtonsEventWrite = 2,     /* inbox write; Detail bit0 resync, bit1 D0Exit; Status NTSTATUS */
  MtkButtonsEventDropped = 3,   /* queued writes dropped; Detail count (saturating) */
  MtkButtonsEventPowerTap = 5,  /* captured press between two samples */
  MtkButtonsEventTarget = 6,    /* Detail MTK_BUTTONS_TARGET_*; Status NTSTATUS */
  MtkButtonsEventPmic = 9       /* Detail MTK_BUTTONS_PMIC_*; Status MALI_RESULT */
} MTK_BUTTONS_EVENT_KIND;

#define MTK_BUTTONS_TARGET_OPENED        1U
#define MTK_BUTTONS_TARGET_OPEN_FAILED   2U
#define MTK_BUTTONS_TARGET_CLOSED        3U /* after a failed write */
#define MTK_BUTTONS_TARGET_QUERY_REMOVE  4U
#define MTK_BUTTONS_TARGET_REMOVED       5U
#define MTK_BUTTONS_TARGET_REMOVE_CANCEL 6U
#define MTK_BUTTONS_TARGET_NO_INTERFACE  7U
#define MTK_BUTTONS_TARGET_MANY          8U /* more than one interface: none chosen */

#define MTK_BUTTONS_PMIC_QUERY       1U
#define MTK_BUTTONS_PMIC_LEASE       2U
#define MTK_BUTTONS_PMIC_SNAPSHOT    3U
#define MTK_BUTTONS_PMIC_ACK         4U
#define MTK_BUTTONS_PMIC_LEVEL       5U
#define MTK_BUTTONS_PMIC_RELEASE     6U
#define MTK_BUTTONS_PMIC_PATH        7U /* Status 1: PMIC interrupt, 0: polled */

/* PMIC snapshot sources */
#define MTK_BUTTONS_PMIC_SOURCE_NONE     0U
#define MTK_BUTTONS_PMIC_SOURCE_LEVEL    1U /* TOPSTATUS read */
#define MTK_BUTTONS_PMIC_SOURCE_SNAPSHOT 2U /* captured key snapshot */
#define MTK_BUTTONS_PMIC_SOURCE_TRUSTED  0x100U

/* KP_STA is not read: the stock driver never reads it. */
typedef struct {
  uint16_t Mem[5];  /* KP_MEM1..KP_MEM5 */
  uint16_t Debounce;
  uint16_t Sel;
  uint16_t Enable;
  uint16_t Valid;   /* 1: read */
  uint16_t Reserved;
} MTK_BUTTONS_DIAG_KPD;

typedef struct {
  uint32_t Result;      /* MALI_RESULT of the read */
  uint16_t TopStatus;   /* TOPSTATUS 0x28 */
  uint16_t GroupStatus; /* PSC_TOP_INT_STATUS0 0x91c (snapshot only) */
  uint32_t Generation;  /* snapshot generation, low 32 bits */
  uint32_t Source;      /* MTK_BUTTONS_PMIC_SOURCE_* */
} MTK_BUTTONS_DIAG_PMIC;

typedef struct {
  uint32_t Presses;
  uint32_t Releases;
  uint32_t Delivered;      /* inbox writes accepted */
  uint32_t WriteFailures;
} MTK_BUTTONS_DIAG_KEY;

typedef struct {
  uint32_t Ms;        /* ms since boot */
  uint8_t Kind;       /* MTK_BUTTONS_EVENT_KIND */
  uint8_t Button;     /* MTK_BUTTON_ID, 0xff none */
  uint8_t Pressed;
  uint8_t Detail;
  uint32_t Status;
  uint16_t Mem1;      /* KP_MEM1 of the latest sample */
  uint16_t TopStatus; /* TOPSTATUS of the latest sample */
} MTK_BUTTONS_DIAG_EVENT;

typedef struct {
  uint32_t Magic, Version, Size, Sequence, Reason, Flags, MsSinceBoot, MsSinceD0;
  uint32_t StageMask, FailStage, FailStatus, Prepares, D0Entries, D0Exits, Releases, DiagWriteStatus;
  uint32_t ResourceCount, MemoryStart, MemoryLength, MemoryFlags;
  uint32_t InterruptVector, InterruptFlags, TranslatedVector, InterruptInfo;
  MTK_BUTTONS_DIAG_KPD KpdFound, KpdProgrammed, KpdLastEvent, KpdLatest;
  MTK_BUTTONS_DIAG_PMIC PmicFirst, PmicLastEvent, PmicLatest;
  uint32_t IsrCalls, DpcCalls, TimerTicks, WorkRuns;
  uint32_t KpdSamples, KpdInvalid;
  uint32_t KeyDrains;       /* ButtonsDrainCapturedPowerKey calls that took the lock */
  uint32_t KeyDrainStatus;  /* NTSTATUS of the last one */
  uint32_t PmicReads, PmicFailures, PmicLastFailure, PmicMode;
  uint32_t SnapshotAcks, SnapshotAckBusy, SnapshotAckFailures, LeaseAcquires;
  uint32_t LeaseReleaseResult, PowerTaps;
  MTK_BUTTONS_DIAG_KEY Keys[3];   /* power, volume up, volume down */
  uint32_t InterfaceQueries, InterfaceLastStatus, InterfaceCount, TargetOpens;
  uint32_t TargetOpenLastStatus, TargetCloses, TargetRemovals, Writes;
  uint32_t WriteFailures, LastWriteStatus, LastWrite, QueueOverflows;
  uint32_t StaleDropped, Resyncs, Reserved2, SuppressedAtBaseline;
  uint32_t D0ExitDelivered, D0ExitUndelivered;
  uint32_t State, State2, EventCount, Reserved;
  MTK_BUTTONS_DIAG_EVENT Events[MTK_BUTTONS_DIAG_EVENTS];
} MTK_BUTTONS_DIAG_RECORD;

#define MTK_BUTTONS_DIAG_ASSERT(X, M) _Static_assert(X, M)
MTK_BUTTONS_DIAG_ASSERT(sizeof(MTK_BUTTONS_DIAG_KPD) == 20, "kpd snapshot");
MTK_BUTTONS_DIAG_ASSERT(sizeof(MTK_BUTTONS_DIAG_PMIC) == 16, "pmic snapshot");
MTK_BUTTONS_DIAG_ASSERT(sizeof(MTK_BUTTONS_DIAG_KEY) == 16, "key counters");
MTK_BUTTONS_DIAG_ASSERT(sizeof(MTK_BUTTONS_DIAG_EVENT) == 16, "event");
MTK_BUTTONS_DIAG_ASSERT(offsetof(MTK_BUTTONS_DIAG_RECORD, StageMask) == 0x020, "start");
MTK_BUTTONS_DIAG_ASSERT(offsetof(MTK_BUTTONS_DIAG_RECORD, DiagWriteStatus) == 0x03c, "write status");
MTK_BUTTONS_DIAG_ASSERT(offsetof(MTK_BUTTONS_DIAG_RECORD, ResourceCount) == 0x040, "resources");
MTK_BUTTONS_DIAG_ASSERT(offsetof(MTK_BUTTONS_DIAG_RECORD, InterruptInfo) == 0x05c, "interrupt info");
MTK_BUTTONS_DIAG_ASSERT(offsetof(MTK_BUTTONS_DIAG_RECORD, KpdFound) == 0x060, "kpd found");
MTK_BUTTONS_DIAG_ASSERT(offsetof(MTK_BUTTONS_DIAG_RECORD, KpdProgrammed) == 0x074, "kpd programmed");
MTK_BUTTONS_DIAG_ASSERT(offsetof(MTK_BUTTONS_DIAG_RECORD, KpdLastEvent) == 0x088, "kpd event");
MTK_BUTTONS_DIAG_ASSERT(offsetof(MTK_BUTTONS_DIAG_RECORD, KpdLatest) == 0x09c, "kpd latest");
MTK_BUTTONS_DIAG_ASSERT(offsetof(MTK_BUTTONS_DIAG_RECORD, PmicFirst) == 0x0b0, "pmic first");
MTK_BUTTONS_DIAG_ASSERT(offsetof(MTK_BUTTONS_DIAG_RECORD, PmicLatest) == 0x0d0, "pmic latest");
MTK_BUTTONS_DIAG_ASSERT(offsetof(MTK_BUTTONS_DIAG_RECORD, IsrCalls) == 0x0e0, "counters");
MTK_BUTTONS_DIAG_ASSERT(offsetof(MTK_BUTTONS_DIAG_RECORD, KpdSamples) == 0x0f0, "kpd counters");
MTK_BUTTONS_DIAG_ASSERT(offsetof(MTK_BUTTONS_DIAG_RECORD, KeyDrains) == 0x0f8, "key drains");
MTK_BUTTONS_DIAG_ASSERT(offsetof(MTK_BUTTONS_DIAG_RECORD, PmicReads) == 0x100, "pmic counters");
MTK_BUTTONS_DIAG_ASSERT(offsetof(MTK_BUTTONS_DIAG_RECORD, SnapshotAcks) == 0x110, "ack counters");
MTK_BUTTONS_DIAG_ASSERT(offsetof(MTK_BUTTONS_DIAG_RECORD, LeaseReleaseResult) == 0x120, "lease");
MTK_BUTTONS_DIAG_ASSERT(offsetof(MTK_BUTTONS_DIAG_RECORD, Keys) == 0x128, "keys");
MTK_BUTTONS_DIAG_ASSERT(offsetof(MTK_BUTTONS_DIAG_RECORD, InterfaceQueries) == 0x158, "injection");
MTK_BUTTONS_DIAG_ASSERT(offsetof(MTK_BUTTONS_DIAG_RECORD, WriteFailures) == 0x178, "writes");
MTK_BUTTONS_DIAG_ASSERT(offsetof(MTK_BUTTONS_DIAG_RECORD, StaleDropped) == 0x188, "drops");
MTK_BUTTONS_DIAG_ASSERT(offsetof(MTK_BUTTONS_DIAG_RECORD, D0ExitDelivered) == 0x198, "d0 exit");
MTK_BUTTONS_DIAG_ASSERT(offsetof(MTK_BUTTONS_DIAG_RECORD, State) == 0x1a0, "state");
MTK_BUTTONS_DIAG_ASSERT(offsetof(MTK_BUTTONS_DIAG_RECORD, Events) == 0x1b0, "events");
MTK_BUTTONS_DIAG_ASSERT(sizeof(MTK_BUTTONS_DIAG_RECORD) == 0x2b0, "record size");

#endif
