/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <ntddk.h>
#include <initguid.h>
#include <wdmguid.h>
#define T70_TRACE_DRIVER "MtkButtons"
#define T70_TRACE_FAILURES_ONLY
#include "../Tools/T70DriverTrace.h"
#include <wdf.h>
#include <vhf.h>
#include "ButtonsCore.h"
#include "HeadsetInterface.h"
#include "PowerKeyInterface.h"
#include "HeadsetRouteInterface.h"
#include <MtkTypecAccessoryInterface.h>
#include "../MtkGpio/HeadsetPinsInterface.h"
#include "ButtonsDiag.h"
#include "../MtkSpm/PmicPrm.h"
#include "../MtkSpm/PmicWdfClient.h"

#define BUTTONS_KPD_PHYSICAL 0x10010000ULL
#define BUTTONS_KPD_LENGTH   0x1000U
#define BUTTONS_KPD_MEM1     0x04U
#define BUTTONS_KPD_DEBOUNCE 0x18U
#define BUTTONS_KPD_SEL      0x20U
#define BUTTONS_KPD_ENABLE   0x24U
/* Stock DT key-debounce-ms; mtk_kpd probe writes it masked to 14 bits and
   then sets KP_EN = 1 as its last step. */
#define BUTTONS_KPD_DEBOUNCE_VALUE 1024U
#define BUTTONS_KPD_DEBOUNCE_MASK  0x3fffU
#define BUTTONS_KPD_GSIV     138U
#define BUTTONS_PMIC_TOPSTATUS 0x28U
#define BUTTONS_POLL_MS      20U
#define BUTTONS_IDLE_MS     100U
#define BUTTONS_KEY_RETRY_MS 200U
#define BUTTONS_EDGE_SLOTS   16U

#define BUTTONS_WRITE_TIMEOUT_MS 1000U
#define BUTTONS_EXIT_WRITE_TIMEOUT_MS 250U
#define BUTTONS_PMIC_RETRY_MS 1000U
#define BUTTONS_INTERFACE_CHARS 4096U

/* Remote targets: the inbox injection interface and the two headset providers. */
enum { ButtonsInbox = 0, ButtonsPins = 1, ButtonsPort = 2, ButtonsTargets = 3 };
enum {
  ButtonsTargetClosed = 0,
  ButtonsTargetOpen = 1,
  ButtonsTargetClosing = 2,  /* its one closer runs WdfIoTargetClose* without the lock */
  ButtonsTargetRemoving = 3  /* closed for query-remove: cancel or complete follows */
};

typedef struct {
  MTK_BUTTON_KPD_SAMPLE Sample;
  uint32_t AtMs;
} BUTTONS_EDGE;

EVT_WDF_DRIVER_DEVICE_ADD ButtonsDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE ButtonsPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE ButtonsReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY ButtonsD0Entry;
EVT_WDF_DEVICE_D0_EXIT ButtonsD0Exit;
EVT_WDF_TIMER ButtonsTimer;
EVT_WDF_WORKITEM ButtonsWork;
EVT_WDF_WORKITEM ButtonsDiagWork;
EVT_WDF_INTERRUPT_ISR ButtonsInterruptIsr;
EVT_WDF_INTERRUPT_DPC ButtonsInterruptDpc;
EVT_WDF_IO_TARGET_QUERY_REMOVE ButtonsTargetQueryRemove;
EVT_WDF_IO_TARGET_REMOVE_CANCELED ButtonsTargetRemoveCanceled;
EVT_WDF_IO_TARGET_REMOVE_COMPLETE ButtonsTargetRemoveComplete;
DRIVER_NOTIFICATION_CALLBACK_ROUTINE ButtonsInboxChanged;

enum {
  ButtonsPmicUnknown = 0,
  ButtonsPmicLevel = 1,     /* TOPSTATUS reads only */
  ButtonsPmicSnapshot = 2   /* captured key events with a key IRQ lease */
};

typedef struct {
  WDFDEVICE Device;
  WDFIOTARGET Target;
  WDFWORKITEM Work;
  WDFWORKITEM DiagWork;
  WDFTIMER Timer;
  WDFTIMER IdleTimer;        /* screen on, keys on interrupts, no analog accessory */
  WDFTIMER KeyTimer;         /* only while dark and without a working PMIC interrupt */
  WDFTIMER RunningTimer;     /* selected under Lock */
  WDFINTERRUPT Interrupt;
  WDFWAITLOCK Lock;
  PUCHAR Registers;
  MTK_BUTTONS_CORE Core;
  volatile LONG Active;
  volatile LONG WorkQueued;
  volatile LONG SamplePending;
  /* Single producer (exclusive keypad ISR), single consumer (locked
     worker). Interlocked publication protects the snapshot on ARM64. */
  volatile LONG EdgeRead, EdgeWrite, EdgeOverflow;
  BUTTONS_EDGE Edges[BUTTONS_EDGE_SLOTS];
  volatile LONG IsrCalls;
  volatile LONG DpcCalls;
  volatile LONG TimerTicks;
  volatile LONG DiagState;   /* 0 idle, 1 writing, 2 write requested */
  ULONG TranslatedVector;
  BOOLEAN InterruptPresent;
  BOOLEAN KpdWritable;
  BOOLEAN Prepared;
  BOOLEAN InD0;
  UCHAR TargetState[ButtonsTargets]; /* ButtonsTarget*, under Lock */
  UCHAR CloseTargets;        /* bit per target the worker or D0 exit marked Closing */
  PVOID InboxNotify;         /* interface arrival registration, PrepareHardware to ReleaseHardware */
  PVOID DisplayPowerNotify;
  volatile LONG DisplayOff;
  volatile LONG InboxArrived; /* open the inbox interface on the next pass */
  volatile LONG KeyClients;  /* holders of the power key interface (the PMIC wake driver) */
  volatile LONG KeyDelivered; /* a current holder drained a key snapshot in this D0 */
  BOOLEAN KeyInterrupt;      /* power key sampled only in ButtonsDrainCapturedPowerKey */
  BOOLEAN PmicRetryArmed;
  BOOLEAN LeaseHeld;
  BOOLEAN SnapshotPending;
  BOOLEAN EventsClean;       /* PMIC status holds only events since the last sample */
  BOOLEAN LevelSinceCapture; /* a TOPSTATUS-only sample followed the pending snapshot */
  BOOLEAN PmicFirstPending;
  BOOLEAN PmicFailing;
  BOOLEAN KpdInvalid;
  BOOLEAN DiagEventPending;
  ULONG PmicMode;
  uint32_t D0EntryMs;
  uint32_t OpenTriedMs;      /* queue time of the write no further open is forced for */
  uint32_t WriteRetriedMs;   /* queue time of the write that failed once */
  uint32_t PmicRetryAtMs;
  MALI_RESULT LastAckResult;
  MALI_RESULT LastSnapshotResult;
  MALI_RESULT LastLeaseResult;
  uint32_t LastOpenOutcome;
  uint64_t LeaseToken;
  ULONGLONG HeadsetGeneration, HeadsetSession;
  WDFIOTARGET PortTarget, PinsTarget;
  MTK_HEADSET_PINS_INTERFACE Pins;
  ULONGLONG PinsToken;
  uint32_t PinsSequence, PinsSince, PinsRetryAt;
  BOOLEAN PinsReady, PinsRetry;
  uint8_t AccdetRestorePending, PinsPowerFlags;
  BOOLEAN AccdetMicSeen, AccdetDormant;
  uint32_t HeadsetRouteSequence, HeadsetRouteFlags;
  MTK_HEADSET_ROUTE_CHANGED HeadsetRouteChanged;
  PVOID HeadsetRouteChangedContext;
  ULONGLONG HeadsetRouteNotifyToken, HeadsetRouteNextToken;
  uint32_t HeadsetRouteNotifiedFlags;
  MTK_TYPEC_ACCESSORY_INTERFACE Port;
  BOOLEAN PortRetry, PortPolling, AudioAttached;
  uint32_t PortRetryAt, PortSequence, PortBackoffSequence, PortBackoffUntil;
  VHFHANDLE Media;
  BOOLEAN MediaDown, MediaReleasePending;
  BOOLEAN AccdetTrimValid;
  uint8_t AccdetTrim;
  MTK_PMIC_KEY_IRQ_SNAPSHOT Snapshot;
  MTK_BUTTONS_DIAG_RECORD Diag;
} BUTTONS_DEVICE;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(BUTTONS_DEVICE, ButtonsContext)

static VOID ButtonsHeadsetRouteNotifyLocked(BUTTONS_DEVICE *D);
static VOID ButtonsHeadsetRouteRefreshLocked(BUTTONS_DEVICE *D);

/* GPIO buttons inbox notify interface (msgpiowin32 raw child
   "{30ebfbf8-...}\GPIO_Buttons"). */
static const GUID ButtonsNotifyInterfaceGuid = {
  0x30ebfbf8, 0xdf5f, 0x4d4d,
  { 0x9f, 0xc5, 0xa2, 0x6c, 0x7f, 0xd1, 0xdf, 0x4a }
};

static const WCHAR ButtonsDiagValueName[] = L"MtkButtonsDiag";

static uint32_t ButtonsNowMs(void) {
  return (uint32_t)(KeQueryInterruptTime() / 10000ULL);
}

static BOOLEAN ButtonsDue(uint32_t Now, uint32_t At) {
  return (BOOLEAN)((int32_t)(Now - At) >= 0);
}

/* ---- Diagnostic record (PASSIVE_LEVEL, under Lock) ---------------------- */

static VOID ButtonsDiagStage(BUTTONS_DEVICE *D, ULONG Stage) {
  D->Diag.StageMask |= 1UL << Stage;
}

static VOID ButtonsDiagFail(BUTTONS_DEVICE *D, ULONG Stage, NTSTATUS Status) {
  D->Diag.FailStage = Stage;
  D->Diag.FailStatus = (uint32_t)Status;
  D->DiagEventPending = TRUE;
}

static VOID ButtonsDiagEvent(BUTTONS_DEVICE *D, UCHAR Kind, UCHAR Button,
                             UCHAR Pressed, UCHAR Detail, uint32_t Status) {
  MTK_BUTTONS_DIAG_EVENT *E =
    &D->Diag.Events[D->Diag.EventCount % MTK_BUTTONS_DIAG_EVENTS];
  E->Ms = ButtonsNowMs();
  E->Kind = Kind;
  E->Button = Button;
  E->Pressed = Pressed;
  E->Detail = Detail;
  E->Status = Status;
  E->Mem1 = D->Diag.KpdLatest.Mem[0];
  E->TopStatus = D->Diag.PmicLatest.TopStatus;
  ++D->Diag.EventCount;
  D->DiagEventPending = TRUE;
}

/* Called with the lock held; ButtonsDiagWork writes the record. */
static VOID ButtonsDiagWrite(BUTTONS_DEVICE *D, ULONG Reason) {
  MTK_BUTTONS_DIAG_RECORD *R = &D->Diag;
  const MTK_BUTTONS_CORE *C = &D->Core;
  uint32_t Now = ButtonsNowMs();
  ULONG Index;

  R->Magic = MTK_BUTTONS_DIAG_MAGIC;
  R->Version = MTK_BUTTONS_DIAG_VERSION;
  R->Size = (uint32_t)sizeof(*R);
  ++R->Sequence;
  R->Reason = Reason;
  R->Flags = (D->Prepared ? MTK_BUTTONS_DIAG_PREPARED : 0U) |
             (D->InD0 ? MTK_BUTTONS_DIAG_IN_D0 : 0U) |
             (D->InterruptPresent ? MTK_BUTTONS_DIAG_INTERRUPT : 0U) |
             (D->TargetState[ButtonsInbox] == ButtonsTargetOpen ? MTK_BUTTONS_DIAG_TARGET_OPEN : 0U) |
             (D->KeyInterrupt ? MTK_BUTTONS_DIAG_KEY_INTERRUPT : 0U) |
             (InterlockedCompareExchange(&D->DisplayOff, 0, 0) ? MTK_BUTTONS_DIAG_DISPLAY_OFF : 0U) |
             (D->RunningTimer == D->KeyTimer && D->KeyTimer ? MTK_BUTTONS_DIAG_KEY_TIMER : 0U) |
             (D->LeaseHeld ? MTK_BUTTONS_DIAG_PMIC_SNAPSHOT : 0U) |
             (D->EventsClean ? MTK_BUTTONS_DIAG_EVENTS_TRUSTED : 0U) |
             (D->SnapshotPending ? MTK_BUTTONS_DIAG_ACK_PENDING : 0U) |
             (C->ResyncPending ? MTK_BUTTONS_DIAG_RESYNC_PENDING : 0U) |
             (D->PmicFailing ? MTK_BUTTONS_DIAG_PMIC_FAILING : 0U) |
             (D->KpdInvalid ? MTK_BUTTONS_DIAG_KPD_INVALID : 0U);
  R->MsSinceBoot = Now;
  R->MsSinceD0 = D->InD0 ? (uint32_t)(Now - D->D0EntryMs) : MTK_BUTTONS_DIAG_NO_TIME;
  R->IsrCalls = (uint32_t)InterlockedCompareExchange(&D->IsrCalls, 0, 0);
  R->DpcCalls = (uint32_t)InterlockedCompareExchange(&D->DpcCalls, 0, 0);
  R->TimerTicks = (uint32_t)InterlockedCompareExchange(&D->TimerTicks, 0, 0);
  R->PmicMode = (R->PmicMode & ~0xffU) | (uint32_t)(D->PmicMode & 0xffU);
  for (Index = 0; Index < MTK_BUTTON_KEY_COUNT; ++Index) {
    R->Keys[Index].Presses = C->Presses[Index];
    R->Keys[Index].Releases = C->Releases[Index];
    R->Keys[Index].Delivered = C->Delivered[Index];
  }
  R->PowerTaps = C->PowerTaps;
  R->KpdInvalid = C->InvalidKpdSamples;
  R->QueueOverflows = C->QueueOverflows;
  R->StaleDropped = C->StaleDropped;
  R->Resyncs = C->Resyncs;
  R->SuppressedAtBaseline = C->SuppressedAtBaseline;
  R->State = (uint32_t)C->VolumePhysical | ((uint32_t)C->VolumeWanted << 8) |
             ((uint32_t)C->VolumeDelivered << 16) | ((uint32_t)C->PowerPhysical << 24);
  R->State2 = (uint32_t)C->VolumeSuppressed | ((uint32_t)C->PowerSuppressed << 8) |
              ((uint32_t)C->Count << 16) | ((uint32_t)C->ResyncPending << 24);

  D->DiagEventPending = FALSE;
  if (InterlockedExchange(&D->DiagState, 2) == 0) WdfWorkItemEnqueue(D->DiagWork);
}

/* A hive flush "blocks modifications to all keys by all processes" in the hive
   until it completes (MSDN, RegFlushKey): the registry is never written under
   the lock the keys are sampled and delivered with, and never flushed here. */
VOID ButtonsDiagWork(WDFWORKITEM Work) {
  BUTTONS_DEVICE *D = ButtonsContext(WdfWorkItemGetParentObject(Work));
  MTK_BUTTONS_DIAG_RECORD Record;
  UNICODE_STRING Name;
  HANDLE Key;
  NTSTATUS Status;

  Name.Buffer = (PWSTR)ButtonsDiagValueName;
  Name.Length = (USHORT)(sizeof(ButtonsDiagValueName) - sizeof(WCHAR));
  Name.MaximumLength = (USHORT)sizeof(ButtonsDiagValueName);
  do {
    InterlockedExchange(&D->DiagState, 1);
    WdfWaitLockAcquire(D->Lock, NULL);
    RtlCopyMemory(&Record, &D->Diag, sizeof(Record));
    WdfWaitLockRelease(D->Lock);
    Status = IoOpenDeviceRegistryKey(WdfDeviceWdmGetPhysicalDevice(D->Device),
                                     PLUGPLAY_REGKEY_DEVICE, KEY_SET_VALUE, &Key);
    if (NT_SUCCESS(Status)) {
      Status = ZwSetValueKey(Key, &Name, 0, REG_BINARY, &Record, (ULONG)sizeof(Record));
      ZwClose(Key);
    }
    InterlockedExchange((volatile LONG *)&D->Diag.DiagWriteStatus, Status);
  } while (InterlockedCompareExchange(&D->DiagState, 0, 1) != 1);
}

static VOID ButtonsReadKpd(BUTTONS_DEVICE *D, MTK_BUTTONS_DIAG_KPD *S) {
  ULONG Index;
  for (Index = 0; Index < 5U; ++Index) {
    S->Mem[Index] = READ_REGISTER_USHORT(
      (PUSHORT)(D->Registers + BUTTONS_KPD_MEM1 + Index * 4U));
  }
  S->Debounce = READ_REGISTER_USHORT((PUSHORT)(D->Registers + BUTTONS_KPD_DEBOUNCE));
  S->Sel = READ_REGISTER_USHORT((PUSHORT)(D->Registers + BUTTONS_KPD_SEL));
  S->Enable = READ_REGISTER_USHORT((PUSHORT)(D->Registers + BUTTONS_KPD_ENABLE));
  S->Valid = 1;
  S->Reserved = 0;
}

static VOID ButtonsProgramKpd(BUTTONS_DEVICE *D) {
  /* Same programming as the stock mtk_kpd probe: debounce, then KP_EN = 1. */
  WRITE_REGISTER_USHORT((PUSHORT)(D->Registers + BUTTONS_KPD_DEBOUNCE),
                        (USHORT)(BUTTONS_KPD_DEBOUNCE_VALUE & BUTTONS_KPD_DEBOUNCE_MASK));
  WRITE_REGISTER_USHORT((PUSHORT)(D->Registers + BUTTONS_KPD_ENABLE), 1U);
}

/* ---- Interrupt, timer and work admission -------------------------------- */

static VOID ButtonsQueueWork(BUTTONS_DEVICE *D) {
  if (InterlockedCompareExchange(&D->Active, 0, 0) == 0) return;
  InterlockedExchange(&D->SamplePending, 1);
  if (InterlockedCompareExchange(&D->WorkQueued, 1, 0) == 0) {
    /* D0 exit clears Active before it stops the timer and flushes the work. */
    if (InterlockedCompareExchange(&D->Active, 0, 0) == 0) {
      InterlockedExchange(&D->WorkQueued, 0);
      return;
    }
    WdfWorkItemEnqueue(D->Work);
  }
}

BOOLEAN ButtonsInterruptIsr(WDFINTERRUPT Interrupt, ULONG MessageId) {
  BUTTONS_DEVICE *D = ButtonsContext(WdfInterruptGetDevice(Interrupt));
  UNREFERENCED_PARAMETER(MessageId);
  /* The KPD reports levels. A tap can end before the worker sees either
     edge. Capture only MEM1..5 and time here; the passive worker does the
     rest. */
  InterlockedIncrement(&D->IsrCalls);
  if (InterlockedCompareExchange(&D->Active, 0, 0) != 0) {
    LONG Write = InterlockedCompareExchange(&D->EdgeWrite, 0, 0);
    LONG Next = (Write + 1) % BUTTONS_EDGE_SLOTS;
    if (Next == InterlockedCompareExchange(&D->EdgeRead, 0, 0)) {
      InterlockedExchange(&D->EdgeOverflow, 1);
    } else {
      BUTTONS_EDGE *Edge = &D->Edges[Write];
      for (ULONG Index = 0; Index < 5; ++Index)
        Edge->Sample.Mem[Index] = READ_REGISTER_USHORT(
          (PUSHORT)(D->Registers + BUTTONS_KPD_MEM1 + Index * 4U));
      Edge->AtMs = ButtonsNowMs();
      InterlockedExchange(&D->EdgeWrite, Next);
    }
    InterlockedExchange(&D->SamplePending, 1);
    (void)WdfInterruptQueueDpcForIsr(Interrupt);
  }
  return TRUE;
}

VOID ButtonsInterruptDpc(WDFINTERRUPT Interrupt, WDFOBJECT AssociatedObject) {
  BUTTONS_DEVICE *D = ButtonsContext((WDFDEVICE)AssociatedObject);
  UNREFERENCED_PARAMETER(Interrupt);
  InterlockedIncrement(&D->DpcCalls);
  ButtonsQueueWork(D);
}

VOID ButtonsTimer(WDFTIMER Timer) {
  BUTTONS_DEVICE *D = ButtonsContext(WdfTimerGetParentObject(Timer));
  InterlockedIncrement(&D->TimerTicks);
  ButtonsQueueWork(D);
}

/* ---- Injection target ---------------------------------------------------- */

static VOID ButtonsTargetEvent(BUTTONS_DEVICE *D, UCHAR Detail, NTSTATUS Status) {
  ButtonsDiagEvent(D, MtkButtonsEventTarget, 0xff, 0, Detail, (uint32_t)Status);
}

/* Open the inbox injection interface: once for each arrival of the interface
   (ButtonsInboxChanged), D0 entry and newly queued write. Repeated identical
   outcomes are logged once. */
static BOOLEAN ButtonsOpenTarget(BUTTONS_DEVICE *D, BOOLEAN Force) {
  NTSTATUS Status;
  PWSTR List = NULL;
  ULONG Length = 0, Count = 0;
  UNICODE_STRING Name;
  WDF_IO_TARGET_OPEN_PARAMS Open;
  uint32_t Outcome;
  UCHAR Detail;

  if (D->TargetState[ButtonsInbox] == ButtonsTargetOpen) return TRUE;
  if (D->TargetState[ButtonsInbox] != ButtonsTargetClosed) return FALSE;
  if (InterlockedExchange(&D->InboxArrived, 0) == 0 && !Force) return FALSE;
  ++D->Diag.InterfaceQueries;

  Status = IoGetDeviceInterfaces((LPGUID)&ButtonsNotifyInterfaceGuid, NULL, 0, &List);
  D->Diag.InterfaceLastStatus = (uint32_t)Status;
  if (NT_SUCCESS(Status) && List != NULL) {
    ULONG Start = 0;
    /* REG_MULTI_SZ style list: count entries, remember the first one. */
    while (Start < BUTTONS_INTERFACE_CHARS && List[Start] != L'\0') {
      ULONG End = Start;
      while (End < BUTTONS_INTERFACE_CHARS && List[End] != L'\0') ++End;
      if (End >= BUTTONS_INTERFACE_CHARS) break;
      if (Count == 0) Length = End - Start;
      ++Count;
      Start = End + 1U;
    }
  }
  D->Diag.InterfaceCount = Count;

  if (!NT_SUCCESS(Status) || Count != 1U || Length == 0 || Length > 0x7fffU / sizeof(WCHAR)) {
    if (List != NULL) ExFreePool(List);
    Detail = (UCHAR)(NT_SUCCESS(Status) && Count > 1U ? MTK_BUTTONS_TARGET_MANY
                                                       : MTK_BUTTONS_TARGET_NO_INTERFACE);
    Outcome = ((uint32_t)Detail << 24) ^ (uint32_t)Status ^ (Count << 16);
    if (Outcome != D->LastOpenOutcome) {
      D->LastOpenOutcome = Outcome;
      ButtonsDiagFail(D, MtkButtonsStageTargetOpen, NT_SUCCESS(Status) ? STATUS_DEVICE_NOT_READY : Status);
      ButtonsTargetEvent(D, Detail, Status);
    }
    return FALSE;
  }

  Name.Buffer = List;
  Name.Length = (USHORT)(Length * sizeof(WCHAR));
  Name.MaximumLength = Name.Length;
  WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&Open, &Name, FILE_WRITE_DATA);
  /* The raw child is exclusive by default; one writer, no sharing. */
  Open.ShareAccess = 0;
  Open.FileAttributes = FILE_ATTRIBUTE_NORMAL;
  Open.EvtIoTargetQueryRemove = ButtonsTargetQueryRemove;
  Open.EvtIoTargetRemoveCanceled = ButtonsTargetRemoveCanceled;
  Open.EvtIoTargetRemoveComplete = ButtonsTargetRemoveComplete;
  Status = WdfIoTargetOpen(D->Target, &Open);
  ExFreePool(List);
  D->Diag.TargetOpenLastStatus = (uint32_t)Status;
  if (NT_SUCCESS(Status)) {
    D->TargetState[ButtonsInbox] = ButtonsTargetOpen;
    D->LastOpenOutcome = 0;
    ++D->Diag.TargetOpens;
    ButtonsDiagStage(D, MtkButtonsStageTargetOpen);
    ButtonsTargetEvent(D, MTK_BUTTONS_TARGET_OPENED, Status);
    return TRUE;
  }
  Outcome = ((uint32_t)MTK_BUTTONS_TARGET_OPEN_FAILED << 24) ^ (uint32_t)Status;
  if (Outcome != D->LastOpenOutcome) {
    D->LastOpenOutcome = Outcome;
    ButtonsDiagFail(D, MtkButtonsStageTargetOpen, Status);
    ButtonsTargetEvent(D, MTK_BUTTONS_TARGET_OPEN_FAILED, Status);
  }
  return FALSE;
}

/* MSDN, "Registering for Device Interface Change Notification" and "Guidelines
   for Writing PnP Notification Callback Routines": the callback does not open
   the device; it leaves that to the worker. */
NTSTATUS ButtonsInboxChanged(PVOID Notification, PVOID Context) {
  BUTTONS_DEVICE *D = (BUTTONS_DEVICE *)Context;
  PDEVICE_INTERFACE_CHANGE_NOTIFICATION Change = Notification;
  if (RtlEqualMemory(&Change->Event, &GUID_DEVICE_INTERFACE_ARRIVAL, sizeof(GUID))) {
    InterlockedExchange(&D->InboxArrived, 1);
    ButtonsQueueWork(D);
  }
  return STATUS_SUCCESS;
}

/* Under the lock: the worker or D0 exit takes a target out of use;
   ButtonsCloseTargets closes it. One a removal callback is closing stays with
   that callback. */
static VOID ButtonsRetireTarget(BUTTONS_DEVICE *D, ULONG Index) {
  if (D->TargetState[Index] != ButtonsTargetOpen &&
      D->TargetState[Index] != ButtonsTargetRemoving) return;
  D->TargetState[Index] = ButtonsTargetClosing;
  D->CloseTargets |= (UCHAR)(1U << Index);
}

/* WdfIoTargetClose unregisters the removal notification and waits for a callback
   that is running (IoUnregisterPlugPlayNotificationEx, KMDF fxiotargetremotekm.cpp);
   the callbacks take the lock, so no target is closed under it. Close also hands
   the handle to its caller's stack frame (fxiotargetremote.cpp, m_ClearedPointers):
   a target has one closer at a time, the one that set Closing. */
static VOID ButtonsCloseTargets(BUTTONS_DEVICE *D) {
  const WDFIOTARGET Targets[ButtonsTargets] = { D->Target, D->PinsTarget, D->PortTarget };
  UCHAR Close = D->CloseTargets;
  ULONG Index;
  if (Close == 0) return;
  D->CloseTargets = 0;
  WdfWaitLockRelease(D->Lock);
  for (Index = 0; Index < ButtonsTargets; ++Index)
    if (Close & (1U << Index)) WdfIoTargetClose(Targets[Index]);
  WdfWaitLockAcquire(D->Lock, NULL);
  for (Index = 0; Index < ButtonsTargets; ++Index)
    if (Close & (1U << Index)) D->TargetState[Index] = ButtonsTargetClosed;
  if (Close & (1U << ButtonsInbox)) ++D->Diag.TargetCloses;
}

/* Send queued writes in order. A write the inbox driver did not take stays
   queued (it ages out in the core). */
static VOID ButtonsDeliver(BUTTONS_DEVICE *D, uint32_t Now, ULONG TimeoutMs,
                           BOOLEAN Exit) {
  for (;;) {
    MTK_BUTTON_ACTION Action;
    UCHAR Button;
    WDF_MEMORY_DESCRIPTOR Buffer;
    WDF_REQUEST_SEND_OPTIONS Options;
    ULONG_PTR BytesWritten = 0;
    NTSTATUS Status;
    BOOLEAN Delivered;
    uint32_t Stale = D->Core.StaleDropped;
    uint32_t Key;

    if (MtkButtonsCorePeek(&D->Core, Now, &Action) != MtkButtonsCoreSuccess) {
      if (D->Core.StaleDropped != Stale) {
        ButtonsDiagEvent(D, MtkButtonsEventDropped, 0xff, 0,
                         (UCHAR)min(D->Core.StaleDropped - Stale, 0xffU), 0);
      }
      return;
    }
    if (D->Core.StaleDropped != Stale) {
      ButtonsDiagEvent(D, MtkButtonsEventDropped, 0xff, 0,
                       (UCHAR)min(D->Core.StaleDropped - Stale, 0xffU), 0);
    }
    /* A closed target is tried once more for each write that waits. */
    if (!ButtonsOpenTarget(D, (BOOLEAN)(Exit || Action.QueuedMs != D->OpenTriedMs))) {
      D->OpenTriedMs = Action.QueuedMs;
      return;
    }

    Button = Action.Button;
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&Buffer, &Button, sizeof(Button));
    WDF_REQUEST_SEND_OPTIONS_INIT(&Options, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&Options, WDF_REL_TIMEOUT_IN_MS(TimeoutMs));
    Status = WdfIoTargetSendWriteSynchronously(D->Target, NULL, &Buffer, NULL,
                                               &Options, &BytesWritten);
    /* msgpiowin32 completes a one-byte index below 5 with success and
       Information 1; every failure is returned before the index is queued. */
    Delivered = (BOOLEAN)NT_SUCCESS(Status);
    (void)MtkButtonsCoreComplete(&D->Core, &Action, Delivered ? 1U : 0U);
    Key = Action.Button == MtkButtonVolumeUp ? MTK_BUTTON_KEY_VOLUME_UP
        : Action.Button == MtkButtonVolumeDown ? MTK_BUTTON_KEY_VOLUME_DOWN
        : MTK_BUTTON_KEY_POWER;
    ++D->Diag.Writes;
    D->Diag.LastWriteStatus = (uint32_t)Status;
    D->Diag.LastWrite = (uint32_t)Action.Button | ((uint32_t)Action.Pressed << 8) |
                        ((uint32_t)Action.Resync << 16) |
                        ((uint32_t)min(BytesWritten, 0xffU) << 24);
    ButtonsDiagEvent(D, MtkButtonsEventWrite, Action.Button, Action.Pressed,
                     (UCHAR)(Action.Resync | (Exit ? 2U : 0U)), (uint32_t)Status);
    if (Delivered) {
      ButtonsDiagStage(D, MtkButtonsStageWrite);
      if (Exit) ++D->Diag.D0ExitDelivered;
      continue;
    }
    ++D->Diag.WriteFailures;
    ++D->Diag.Keys[Key].WriteFailures;
    ButtonsRetireTarget(D, ButtonsInbox);
    ButtonsTargetEvent(D, MTK_BUTTONS_TARGET_CLOSED, Status);
    /* The write is sent once more through a newly opened target; after that
       it waits for the interface to arrive again or for the next key. */
    if (D->WriteRetriedMs != Action.QueuedMs) D->WriteRetriedMs = Action.QueuedMs;
    else D->OpenTriedMs = Action.QueuedMs;
    return;
  }
}

/* ---- Sampling ------------------------------------------------------------ */

static VOID ButtonsKeyEvents(BUTTONS_DEVICE *D, UCHAR Button, uint8_t Bit,
                             uint8_t Before, uint8_t After, uint8_t Ignored) {
  if (((Before ^ After) & Bit) == 0) return;
  D->Diag.KpdLastEvent = D->Diag.KpdLatest;
  D->Diag.PmicLastEvent = D->Diag.PmicLatest;
  ButtonsDiagStage(D, MtkButtonsStageKeyEvent);
  ButtonsDiagEvent(D, MtkButtonsEventKey, Button, (UCHAR)((After & Bit) != 0),
                   (UCHAR)((Ignored & Bit) != 0), 0);
}

static VOID ButtonsApplyKpd(BUTTONS_DEVICE *D, const MTK_BUTTON_KPD_SAMPLE *Sample, uint32_t Now) {
  uint8_t Before = D->Core.VolumePhysical;
  uint8_t HadBaseline = D->Core.VolumeBaselineValid;
  if (MtkButtonsCoreSampleVolume(&D->Core, Sample, Now) != MtkButtonsCoreSuccess) {
    if (!D->KpdInvalid) {
      D->KpdInvalid = TRUE;
      ButtonsDiagFail(D, MtkButtonsStageKpdSample, STATUS_DEVICE_DATA_ERROR);
    }
  } else {
    D->KpdInvalid = FALSE;
    if (HadBaseline) {
      ButtonsKeyEvents(D, MtkButtonVolumeUp, MTK_BUTTON_STATE_VOLUME_UP, Before,
                       D->Core.VolumePhysical, D->Core.VolumeSuppressed);
      ButtonsKeyEvents(D, MtkButtonVolumeDown, MTK_BUTTON_STATE_VOLUME_DOWN, Before,
                       D->Core.VolumePhysical, D->Core.VolumeSuppressed);
    }
  }
}

/* Returns whether the keypad interrupted since the last pass. */
static BOOLEAN ButtonsDrainEdges(BUTTONS_DEVICE *D) {
  LONG Read = InterlockedCompareExchange(&D->EdgeRead, 0, 0);
  LONG End = InterlockedCompareExchange(&D->EdgeWrite, 0, 0);
  BOOLEAN Any = (BOOLEAN)(Read != End);
  if (InterlockedExchange(&D->EdgeOverflow, 0)) {
    /* A gap makes queued toggles ambiguous. Reconcile from the level
       below rather than replaying a partial sequence of presses. */
    InterlockedExchange(&D->EdgeRead, End);
    ++D->Core.QueueOverflows;
    return TRUE;
  }
  while (Read != End) {
    BUTTONS_EDGE *Edge = &D->Edges[Read];
    for (ULONG I = 0; I < 5; ++I) D->Diag.KpdLatest.Mem[I] = Edge->Sample.Mem[I];
    ++D->Diag.KpdSamples;
    ButtonsApplyKpd(D, &Edge->Sample, Edge->AtMs);
    Read = (Read + 1) % BUTTONS_EDGE_SLOTS;
    InterlockedExchange(&D->EdgeRead, Read);
  }
  return Any;
}

static VOID ButtonsSampleKpd(BUTTONS_DEVICE *D) {
  uint32_t Now;
  MTK_BUTTON_KPD_SAMPLE Sample;
  MTK_BUTTONS_DIAG_KPD *S = &D->Diag.KpdLatest;
  ULONG Index;

  /* The keypad interrupts on every change of a key (stock mtk-kpd.c reads
     KP_MEM only in its interrupt handler). With the interrupt the level is read
     to seed the state and after an interrupt; without one it is polled. */
  if (!ButtonsDrainEdges(D) && D->InterruptPresent && D->Core.VolumeBaselineValid &&
      !D->KpdInvalid) return;
  ButtonsReadKpd(D, S);
  /* If an edge raced the poll, process that ordered history on the next
     pending pass. Do not apply the newer level ahead of an older edge. */
  if (InterlockedCompareExchange(&D->EdgeRead, 0, 0) !=
      InterlockedCompareExchange(&D->EdgeWrite, 0, 0)) return;
  Now = ButtonsNowMs();
  ++D->Diag.KpdSamples;
  ButtonsDiagStage(D, MtkButtonsStageKpdSample);
  for (Index = 0; Index < 5U; ++Index) Sample.Mem[Index] = S->Mem[Index];
  ButtonsApplyKpd(D, &Sample, Now);
}

static VOID ButtonsPmicEvent(BUTTONS_DEVICE *D, UCHAR Detail, MALI_RESULT Result) {
  ButtonsDiagEvent(D, MtkButtonsEventPmic, 0xff, 0, Detail, (uint32_t)Result);
}

static VOID ButtonsPmicFailure(BUTTONS_DEVICE *D, UCHAR Operation, MALI_RESULT Result) {
  ++D->Diag.PmicFailures;
  D->Diag.PmicLastFailure = ((uint32_t)Result << 16) | Operation;
}

static VOID ButtonsPowerSample(BUTTONS_DEVICE *D, uint32_t Now, uint16_t TopStatus,
                               uint8_t Events, BOOLEAN Trusted) {
  uint8_t Before = D->Core.PowerPhysical;
  uint8_t HadBaseline = D->Core.PowerBaselineValid;
  uint32_t Taps = D->Core.PowerTaps;

  ++D->Diag.PmicReads;
  if (D->PmicFirstPending) {
    D->PmicFirstPending = FALSE;
    D->Diag.PmicFirst = D->Diag.PmicLatest;
  }
  ButtonsDiagStage(D, MtkButtonsStagePmicSample);
  if (D->PmicFailing) {
    D->PmicFailing = FALSE;
    ButtonsPmicEvent(D, MTK_BUTTONS_PMIC_LEVEL, MaliOk);
  }
  (void)MtkButtonsCoreSamplePower(&D->Core, TopStatus,
                                  (uint8_t)(Events & MTK_BUTTON_POWER_EVENT_MASK),
                                  Trusted ? 1U : 0U, Now);
  if (HadBaseline) {
    ButtonsKeyEvents(D, MtkButtonPower, MTK_BUTTON_STATE_POWER,
                     (uint8_t)(Before ? MTK_BUTTON_STATE_POWER : 0U),
                     (uint8_t)(D->Core.PowerPhysical ? MTK_BUTTON_STATE_POWER : 0U),
                     (uint8_t)(D->Core.PowerSuppressed ? MTK_BUTTON_STATE_POWER : 0U));
  }
  if (D->Core.PowerTaps != Taps) {
    D->Diag.KpdLastEvent = D->Diag.KpdLatest;
    D->Diag.PmicLastEvent = D->Diag.PmicLatest;
    ButtonsDiagStage(D, MtkButtonsStageKeyEvent);
    ButtonsDiagEvent(D, MtkButtonsEventPowerTap, MtkButtonPower, 1, Events, 0);
  }
}

static MALI_RESULT ButtonsAckSnapshot(BUTTONS_DEVICE *D) {
  MALI_RESULT Result = MtkSpmPmicPrmAckKeyIrqSnapshot(&D->Snapshot);
  BOOLEAN Changed = (BOOLEAN)(Result != D->LastAckResult);
  D->LastAckResult = Result;
  if (Result == MaliOk) {
    /* Only the captured bits were cleared. Events after the capture remain;
       they are new unless a level sample has already seen them. */
    D->SnapshotPending = FALSE;
    D->EventsClean = (BOOLEAN)!D->LevelSinceCapture;
    ++D->Diag.SnapshotAcks;
    if (Changed) ButtonsPmicEvent(D, MTK_BUTTONS_PMIC_ACK, Result); /* recovered */
    return Result;
  }
  D->EventsClean = FALSE;
  if (Result == MaliBusy) {
    /* Another PSC interrupt status bit is pending; the broker leaves the
       shared register alone. Power falls back to TOPSTATUS reads. */
    ++D->Diag.SnapshotAckBusy;
    if (Changed) ButtonsPmicEvent(D, MTK_BUTTONS_PMIC_ACK, Result);
    return Result;
  }
  ++D->Diag.SnapshotAckFailures;
  ButtonsPmicFailure(D, MTK_BUTTONS_PMIC_ACK, Result);
  if (Changed) ButtonsPmicEvent(D, MTK_BUTTONS_PMIC_ACK, Result);
  if (Result == MaliInvalid) {
    /* The client holds no such snapshot; nothing remains to acknowledge. */
    D->SnapshotPending = FALSE;
    RtlZeroMemory(&D->Snapshot, sizeof(D->Snapshot));
  }
  return Result;
}

static MALI_RESULT ButtonsCapturePowerKey(BUTTONS_DEVICE *D, uint32_t Now) {
  MTK_PMIC_KEY_IRQ_SNAPSHOT Snapshot = {0};
  MALI_RESULT Result = MtkSpmPmicPrmReadKeyIrqSnapshot(D->LeaseToken, &Snapshot);
  if (Result == MaliInvalid) {
    /* The firmware holds no such lease: it restarted under this driver (S4,
       Fast Startup). ButtonsSamplePmic acquires a new one. */
    D->LeaseHeld = FALSE;
    D->LeaseToken = 0;
  } else if (Result == MaliOk && Snapshot.Generation == 0) Result = MaliInvalid;
  if (Result != MaliOk) {
    BOOLEAN Changed = (BOOLEAN)(Result != D->LastSnapshotResult);
    D->LastSnapshotResult = Result;
    if (Result != MaliBusy && Result != MaliOffline)
      ButtonsPmicFailure(D, MTK_BUTTONS_PMIC_SNAPSHOT, Result);
    if (Changed) ButtonsPmicEvent(D, MTK_BUTTONS_PMIC_SNAPSHOT, Result);
    return Result;
  }

  BOOLEAN Trusted = D->EventsClean;
  D->LastSnapshotResult = MaliOk;
  D->Snapshot = Snapshot;
  D->SnapshotPending = TRUE;
  D->LevelSinceCapture = FALSE;
  D->Diag.PmicLatest.Result = (uint32_t)Result;
  D->Diag.PmicLatest.TopStatus = Snapshot.TopStatus;
  D->Diag.PmicLatest.GroupStatus = Snapshot.GroupStatus;
  D->Diag.PmicLatest.Generation = (uint32_t)Snapshot.Generation;
  D->Diag.PmicLatest.Source = MTK_BUTTONS_PMIC_SOURCE_SNAPSHOT |
                              (Trusted ? MTK_BUTTONS_PMIC_SOURCE_TRUSTED : 0U);
  ButtonsPowerSample(D, Now, Snapshot.TopStatus,
                     (uint8_t)(Snapshot.GroupStatus & MTK_BUTTON_POWER_EVENT_MASK), Trusted);
  return MaliOk;
}

/* Stock serves the power key from the PMIC interrupt alone (mtk-pmic-keys.c,
   pwrkey and pwrkey_r under mt6358-irq.c). Here the PMIC wake driver owns that
   interrupt and calls ButtonsDrainCapturedPowerKey. That call is the only
   sampler once it has delivered a key snapshot in this D0, while its caller
   holds the key interface and the firmware acknowledges. The key is polled
   until then, on firmware without captured key events, and while the
   acknowledgement is refused (firmware that keeps the key status while another
   PSC bit is latched). */
static BOOLEAN ButtonsKeyInterrupt(BUTTONS_DEVICE *D) {
  BOOLEAN Interrupt = (BOOLEAN)(
    InterlockedCompareExchange(&D->KeyDelivered, 0, 0) && D->LeaseHeld && !D->SnapshotPending &&
    D->Core.PowerBaselineValid && InterlockedCompareExchange(&D->KeyClients, 0, 0) != 0);
  if (Interrupt != D->KeyInterrupt) {
    D->KeyInterrupt = Interrupt;
    ButtonsPmicEvent(D, MTK_BUTTONS_PMIC_PATH, (MALI_RESULT)Interrupt);
  }
  return Interrupt;
}

static VOID ButtonsSamplePmic(BUTTONS_DEVICE *D, uint32_t Now) {
  MALI_RESULT Result;
  uint16_t TopStatus = 0;

  /* Invalid or Unsupported means firmware without captured key events.
     Anything else is asked again; TOPSTATUS level reads stand in below. */
  if (D->PmicMode == ButtonsPmicUnknown &&
      (!D->PmicRetryArmed || ButtonsDue(Now, D->PmicRetryAtMs))) {
    Result = MtkSpmPmicPrmQueryKeyIrq();
    ButtonsDiagStage(D, MtkButtonsStagePmicQuery);
    D->Diag.PmicMode = (D->Diag.PmicMode & ~0xff00U) | (((uint32_t)Result & 0xffU) << 8);
    if (Result == MaliOk) {
      D->PmicMode = ButtonsPmicSnapshot;
      D->PmicRetryArmed = FALSE;
    } else if (Result == MaliInvalid || Result == MaliUnsupported) {
      D->PmicMode = ButtonsPmicLevel;
      ButtonsPmicEvent(D, MTK_BUTTONS_PMIC_QUERY, Result);
    } else {
      D->PmicRetryArmed = TRUE;
      D->PmicRetryAtMs = Now + BUTTONS_PMIC_RETRY_MS;
    }
  }

  if (D->PmicMode == ButtonsPmicSnapshot && !D->LeaseHeld &&
      (!D->PmicRetryArmed || ButtonsDue(Now, D->PmicRetryAtMs))) {
    uint64_t Token = 0;
    Result = MtkSpmPmicPrmAcquireKeyIrqLease(&Token);
    if (Result == MaliOk && Token == 0) Result = MaliInvalid;
    D->Diag.PmicMode = (D->Diag.PmicMode & ~0xff0000U) | (((uint32_t)Result & 0xffU) << 16);
    if (Result == MaliOk) {
      D->LeaseHeld = TRUE;
      D->LeaseToken = Token;
      D->EventsClean = FALSE;
      D->PmicRetryArmed = FALSE;
      ++D->Diag.LeaseAcquires;
      ButtonsDiagStage(D, MtkButtonsStagePmicLease);
    } else {
      ButtonsPmicFailure(D, MTK_BUTTONS_PMIC_LEASE, Result);
      if (Result != D->LastLeaseResult) ButtonsPmicEvent(D, MTK_BUTTONS_PMIC_LEASE, Result);
      if (Result == MaliInvalid || Result == MaliUnsupported) {
        D->PmicMode = ButtonsPmicLevel;
      } else {
        D->PmicRetryArmed = TRUE;
        D->PmicRetryAtMs = Now + BUTTONS_PMIC_RETRY_MS;
      }
    }
    D->LastLeaseResult = Result;
  }

  if (ButtonsKeyInterrupt(D)) return;
  if (D->LeaseHeld) {
    /* When MtkPmicWake holds the key interface and baseline is valid, do not
       hammer PRM every 20 ms or race PmicWakeIsr for PSC_TOP_INT_STATUS0. */
    if (!D->SnapshotPending && D->Core.PowerBaselineValid &&
        InterlockedCompareExchange(&D->KeyClients, 0, 0) != 0) {
      /* Rate-limit the 20 ms display-on worker until the first drain.
         The separate display-off timer already limits these checks. */
      if (!InterlockedCompareExchange(&D->DisplayOff, 0, 0)) {
        if (D->PmicRetryArmed && !ButtonsDue(Now, D->PmicRetryAtMs)) return;
        D->PmicRetryArmed = TRUE;
        D->PmicRetryAtMs = Now + BUTTONS_PMIC_RETRY_MS;
      }
    }
    if (D->SnapshotPending) (void)ButtonsAckSnapshot(D);
    if (!D->SnapshotPending && ButtonsCapturePowerKey(D, Now) == MaliOk) {
      /* The press is in the core queue: clear the captured status now. */
      (void)ButtonsAckSnapshot(D);
      return;
    }
    /* Status bits now also cover what the level read below sees. */
    D->EventsClean = FALSE;
    D->LevelSinceCapture = TRUE;
  }

  Result = MtkSpmPmicPrmRead16(BUTTONS_PMIC_TOPSTATUS, &TopStatus);
  if (Result == MaliOk) {
    D->Diag.PmicLatest.Result = (uint32_t)Result;
    D->Diag.PmicLatest.TopStatus = TopStatus;
    D->Diag.PmicLatest.GroupStatus = 0;
    D->Diag.PmicLatest.Generation = 0;
    D->Diag.PmicLatest.Source = MTK_BUTTONS_PMIC_SOURCE_LEVEL;
    ButtonsPowerSample(D, Now, TopStatus, 0, FALSE);
    return;
  }
  D->Diag.PmicLatest.Result = (uint32_t)Result;
  D->Diag.PmicLatest.Source = MTK_BUTTONS_PMIC_SOURCE_NONE;
  if (D->PmicFirstPending) {
    D->PmicFirstPending = FALSE;
    D->Diag.PmicFirst = D->Diag.PmicLatest;
  }
  ButtonsPmicFailure(D, MTK_BUTTONS_PMIC_LEVEL, Result);
  if (!D->PmicFailing) {
    D->PmicFailing = TRUE;
    ButtonsDiagFail(D, MtkButtonsStagePmicSample, STATUS_DEVICE_NOT_READY);
    ButtonsPmicEvent(D, MTK_BUTTONS_PMIC_LEVEL, Result);
  }
}

static NTSTATUS ButtonsPmicStatusToNtStatus(MALI_RESULT Result) {
  switch (Result) {
    case MaliOk: return STATUS_SUCCESS;
    case MaliInvalid: return STATUS_DATA_ERROR;
    case MaliUnsupported: return STATUS_NOT_SUPPORTED;
    case MaliBusy: return STATUS_DEVICE_BUSY;
    case MaliTimeout: return STATUS_IO_TIMEOUT;
    case MaliOffline: return STATUS_DEVICE_NOT_READY;
    case MaliFault:
    default: return STATUS_IO_DEVICE_ERROR;
  }
}

static NTSTATUS NTAPI ButtonsDrainCapturedPowerKey(PVOID Context) {
  BUTTONS_DEVICE *D = (BUTTONS_DEVICE *)Context;
  LONGLONG LockTimeout = 0;
  NTSTATUS Status;
  MALI_RESULT Result;
  BOOLEAN QueueWork = FALSE;
  uint32_t Now;

  if (KeGetCurrentIrql() != PASSIVE_LEVEL) return STATUS_INVALID_DEVICE_STATE;
  if (D == NULL || D->Lock == NULL) return STATUS_INVALID_PARAMETER;
  if (InterlockedCompareExchange(&D->Active, 0, 0) == 0)
    return STATUS_DEVICE_NOT_READY;

  /* The caller owns a PASSIVE_LEVEL source ISR. Never wait behind polling or
     PnP work; the parent can resample and quarantine this source on BUSY. */
  Status = WdfWaitLockAcquire(D->Lock, &LockTimeout);
  if (Status == STATUS_TIMEOUT) return STATUS_DEVICE_BUSY;
  if (!NT_SUCCESS(Status)) return Status;

  Now = ButtonsNowMs();
  ++D->Diag.KeyDrains;
  if (!D->InD0 || InterlockedCompareExchange(&D->Active, 0, 0) == 0) {
    Status = STATUS_DEVICE_NOT_READY;
    goto Exit;
  }
  if (D->PmicMode != ButtonsPmicSnapshot || !D->LeaseHeld ||
      D->LeaseToken == 0) {
    Status = STATUS_DEVICE_NOT_READY;
    goto Exit;
  }

  /* A prior snapshot may already have reached the key queue but be waiting
     for its ACK. Clear only that owner's retained snapshot before taking one
     new snapshot for this request. */
  if (D->SnapshotPending) {
    Result = ButtonsAckSnapshot(D);
    if (Result != MaliOk) {
      QueueWork = (BOOLEAN)(D->Core.Count != 0 || D->Core.ResyncPending);
      Status = ButtonsPmicStatusToNtStatus(Result);
      goto Exit;
    }
  }

  Result = ButtonsCapturePowerKey(D, Now);
  if (Result != MaliOk) {
    D->EventsClean = FALSE;
    D->LevelSinceCapture = TRUE;
    /* A previous successful drain no longer proves this path is usable.
       Re-evaluate the timer even when there is no key to deliver. */
    QueueWork = (BOOLEAN)(InterlockedExchange(&D->KeyDelivered, FALSE) ||
                          D->Core.Count != 0 || D->Core.ResyncPending);
    Status = ButtonsPmicStatusToNtStatus(Result);
    goto Exit;
  }

  /* The normal worker owns VHF/inbox delivery. This callback only publishes
     the captured key transition and ACKs its exact lease snapshot. */
  InterlockedExchange(&D->KeyDelivered, TRUE);
  Result = ButtonsAckSnapshot(D);
  QueueWork = TRUE;
  Status = ButtonsPmicStatusToNtStatus(Result);

Exit:
  D->Diag.KeyDrainStatus = (uint32_t)Status;
  WdfWaitLockRelease(D->Lock);
  if (QueueWork) ButtonsQueueWork(D);
  return Status;
}

/* A single Consumer Control bit, Play/Pause (0x0c:0xcd). No keyboard,
 * power or volume usages. The report ID is part of the two-byte report. */
static UCHAR MediaDescriptor[] = {
  0x05,0x0c, 0x09,0x01, 0xa1,0x01, 0x85,0x01,
  0x15,0x00, 0x25,0x01, 0x75,0x01, 0x95,0x01,
  0x09,0xcd, 0x81,0x02, 0x95,0x07, 0x81,0x03, 0xc0
};

/* All media operations run under the device wait lock at PASSIVE_LEVEL.
 * With VHF default buffering the packet is reusable when Submit returns. */
static BOOLEAN ButtonsSendMedia(BUTTONS_DEVICE *D, BOOLEAN Down) {
  UCHAR Report[2] = {1, Down ? 1 : 0};
  HID_XFER_PACKET Packet = {0};
  Packet.reportId = 1;
  Packet.reportBuffer = Report;
  Packet.reportBufferLen = sizeof(Report);
  if (VhfReadReportSubmit(D->Media, &Packet) != STATUS_SUCCESS) return FALSE;
  D->MediaDown = Down;
  return TRUE;
}

static void ButtonsSyncMedia(BUTTONS_DEVICE *D, BOOLEAN Wanted) {
  if (!D->Media) return;
  if (D->MediaDown && (!Wanted || D->MediaReleasePending)) {
    D->MediaReleasePending = !ButtonsSendMedia(D, FALSE);
    if (D->MediaReleasePending) return;
  }
  if (Wanted && !D->MediaDown) (void)ButtonsSendMedia(D, TRUE);
}

static void ButtonsOpenMedia(BUTTONS_DEVICE *D) {
  VHF_CONFIG Config;
  VHFHANDLE Handle = NULL;
  if (D->Media) return;
  VHF_CONFIG_INIT(&Config, WdfDeviceWdmGetDeviceObject(D->Device),
                  sizeof(MediaDescriptor), MediaDescriptor);
  Config.ProductID = 0x6790;
  Config.VersionNumber = 1;
  if (VhfCreate(&Config, &Handle) != STATUS_SUCCESS || !Handle) return;
  if (VhfStart(Handle) != STATUS_SUCCESS) {
    VhfDelete(Handle, TRUE);
    return;
  }
  D->Media = Handle;
}

static NTSTATUS HeadsetMeasureLocked(BUTTONS_DEVICE *D, USHORT Trim, PUSHORT Millivolts) {
  NTSTATUS Status;
  uint16_t RawMv = 0;
  MALI_RESULT R = MaliOk;
  if (Trim == MTK_HEADSET_TRIM_AUTO) {
    /* Calibration is immutable for this physical PMIC. Publish only
     * after the client has restored clocks and returned the lease. */
    if (!D->AccdetTrimValid) {
      uint8_t Value = 0;
      R = MtkSpmPmicPrmReadAccdetTrim(&Value);
      if (R == MaliOk && D->Active) {
        D->AccdetTrim = Value;
        D->AccdetTrimValid = TRUE;
      }
    }
    Trim = D->AccdetTrim;
  }
  if (R == MaliOk && D->Active) R = MtkSpmPmicPrmReadAccdetMv(&RawMv);
  if (!D->Active) Status = STATUS_DEVICE_NOT_READY;
  else if (R == MaliOk) {
    /* Stock accdet_get_efuse special-cases 0x80 as +64. For the
     * negative half reproduce arithmetic shift without signed shifts. */
    LONG Offset = (LONG)(Trim >> 1) - (Trim > 128U ? 128 : 0);
    *Millivolts = RawMv < Offset ? 0 : (USHORT)(RawMv - Offset);
    Status = STATUS_SUCCESS;
  } else if (R == MaliUnsupported) Status = STATUS_NOT_SUPPORTED;
  else if (R == MaliBusy) Status = STATUS_DEVICE_BUSY;
  else if (R == MaliTimeout) Status = STATUS_IO_TIMEOUT;
  else if (R == MaliOffline) Status = STATUS_DEVICE_NOT_READY;
  else Status = STATUS_DEVICE_HARDWARE_ERROR;
  return Status;
}

static VOID ButtonsHeadsetRoutePublish(BUTTONS_DEVICE *D,uint32_t Flags) {
  if (Flags & MTK_HEADSET_ROUTE_MIC) Flags |= MTK_HEADSET_ROUTE_OUTPUT;
  if (!D->HeadsetRouteSequence) D->HeadsetRouteSequence=1;
  else if (D->HeadsetRouteFlags!=Flags) {
    if (!++D->HeadsetRouteSequence) ++D->HeadsetRouteSequence;
  }
  D->HeadsetRouteFlags=Flags;
}

/* Use the published snapshot, leaving the callback slot for the codec.
 * All port references and headset state are serialized by D->Lock. */
static VOID ButtonsPortForget(BUTTONS_DEVICE *D) {
  if (D->PortPolling) {
    const MTK_HEADSET_SAMPLE Detached = {0};
    (void)MtkButtonsCoreSampleHeadset(&D->Core, &Detached, ButtonsNowMs());
    D->PortPolling = FALSE;
    D->PortSequence = 0;
  }
}

static BOOLEAN ButtonsIsolate(BUTTONS_DEVICE *D) {
  ButtonsHeadsetRoutePublish(D,0);
  D->PinsReady = D->AccdetMicSeen = D->AccdetDormant = FALSE;
  D->PinsSequence = 0;
  if (D->PinsToken) {
    NTSTATUS S = D->Pins.End(D->Pins.Header.Context, D->PinsToken);
    /* Controller stop revokes outstanding tokens after isolating the pair. */
    if (S == STATUS_SUCCESS || S == STATUS_INVALID_PARAMETER || S == STATUS_DEVICE_REMOVED)
      D->PinsToken = 0;
  }
  if (D->AccdetRestorePending)
    (void)MtkSpmPmicPrmConfigureAccdet(0, &D->AccdetRestorePending);
  return !D->PinsToken && !D->AccdetRestorePending;
}

static VOID ButtonsPinsDrop(BUTTONS_DEVICE *D) {
  ButtonsPortForget(D);
  (void)ButtonsIsolate(D);
  if (D->Pins.Header.InterfaceDereference) {
    D->Pins.Header.InterfaceDereference(D->Pins.Header.Context);
    RtlZeroMemory(&D->Pins, sizeof(D->Pins));
  }
  D->PinsToken = 0;
  D->PinsRetry = FALSE;
}

static VOID ButtonsPortDrop(BUTTONS_DEVICE *D) {
  D->AudioAttached = FALSE;
  (void)ButtonsIsolate(D);
  ButtonsPortForget(D);
  D->PortBackoffSequence = 0;
  if (D->Port.Header.InterfaceDereference) {
    D->Port.Header.InterfaceDereference(D->Port.Header.Context);
    RtlZeroMemory(&D->Port, sizeof(D->Port));
  }
}

/* Removal callbacks of the three targets. The state changes under the lock and
   the WDF call follows without it (MSDN IoUnregisterPlugPlayNotificationEx: a
   callback must not wait for a thread that unregisters). A target that is
   already Closing belongs to the worker, whose close waits for this callback. */
static BOOLEAN ButtonsClaimTarget(BUTTONS_DEVICE *D, WDFIOTARGET Target, UCHAR Detail,
                                  ULONG *Index) {
  BOOLEAN Mine;
  WdfWaitLockAcquire(D->Lock, NULL);
  *Index = Target == D->PinsTarget ? ButtonsPins : Target == D->PortTarget ? ButtonsPort : ButtonsInbox;
  if (*Index == ButtonsPins) ButtonsPinsDrop(D);
  else if (*Index == ButtonsPort) ButtonsPortDrop(D);
  else {
    if (Detail != MTK_BUTTONS_TARGET_REMOVE_CANCEL) ++D->Diag.TargetRemovals;
    ButtonsTargetEvent(D, Detail, STATUS_SUCCESS);
    ButtonsDiagWrite(D, MtkButtonsDiagTarget);
  }
  Mine = (BOOLEAN)(D->TargetState[*Index] == ButtonsTargetOpen ||
                   D->TargetState[*Index] == ButtonsTargetRemoving);
  if (Mine) D->TargetState[*Index] = ButtonsTargetClosing;
  WdfWaitLockRelease(D->Lock);
  return Mine;
}

static VOID ButtonsSettleTarget(BUTTONS_DEVICE *D, ULONG Index, UCHAR State) {
  WdfWaitLockAcquire(D->Lock, NULL);
  D->TargetState[Index] = State;
  if (Index == ButtonsPort) D->PortRetry = FALSE;
  WdfWaitLockRelease(D->Lock);
}

NTSTATUS ButtonsTargetQueryRemove(WDFIOTARGET Target) {
  BUTTONS_DEVICE *D = ButtonsContext(WdfIoTargetGetDevice(Target));
  ULONG Index;
  if (ButtonsClaimTarget(D, Target, MTK_BUTTONS_TARGET_QUERY_REMOVE, &Index)) {
    /* Let the provider go; cancel or complete follows on the kept registration. */
    WdfIoTargetCloseForQueryRemove(Target);
    ButtonsSettleTarget(D, Index, ButtonsTargetRemoving);
  }
  return STATUS_SUCCESS;
}

static VOID ButtonsTargetRemoved(WDFIOTARGET Target, UCHAR Detail) {
  BUTTONS_DEVICE *D = ButtonsContext(WdfIoTargetGetDevice(Target));
  ULONG Index;
  if (!ButtonsClaimTarget(D, Target, Detail, &Index)) return;
  WdfIoTargetClose(Target);
  ButtonsSettleTarget(D, Index, ButtonsTargetClosed);
  if (Index == ButtonsInbox && Detail == MTK_BUTTONS_TARGET_REMOVE_CANCEL) {
    /* The interface never left, so no arrival follows: the worker opens it. */
    InterlockedExchange(&D->InboxArrived, 1);
    ButtonsQueueWork(D);
  }
}

VOID ButtonsTargetRemoveCanceled(WDFIOTARGET Target) {
  ButtonsTargetRemoved(Target, MTK_BUTTONS_TARGET_REMOVE_CANCEL);
}

VOID ButtonsTargetRemoveComplete(WDFIOTARGET Target) {
  ButtonsTargetRemoved(Target, MTK_BUTTONS_TARGET_REMOVED);
}

static BOOLEAN ButtonsOpenProvider(BUTTONS_DEVICE *D, ULONG Index, const GUID *Id) {
  WDFIOTARGET *Target = Index == ButtonsPins ? &D->PinsTarget : &D->PortTarget;
  PWSTR Paths = NULL;
  UNICODE_STRING Name;
  WDF_IO_TARGET_OPEN_PARAMS Open;
  WDF_OBJECT_ATTRIBUTES Attributes;
  NTSTATUS Status;
  Status = IoGetDeviceInterfaces((LPGUID)Id, NULL, 0, &Paths);
  if (Status != STATUS_SUCCESS || !Paths) return FALSE;
  ULONG N = 0;
  while (N < BUTTONS_INTERFACE_CHARS && Paths[N]) ++N;
  if (!N || N >= BUTTONS_INTERFACE_CHARS || Paths[N+1] || N >= 32767U) {
    ExFreePool(Paths);
    return FALSE;
  }
  Name.Buffer = Paths;
  Name.Length = (USHORT)(N * sizeof(WCHAR));
  Name.MaximumLength = Name.Length + sizeof(WCHAR);
  if (!*Target) {
    WDF_OBJECT_ATTRIBUTES_INIT(&Attributes);
    Attributes.ParentObject = D->Device;
    Status = WdfIoTargetCreate(D->Device, &Attributes, Target);
    if (Status != STATUS_SUCCESS) {
      ExFreePool(Paths);
      return FALSE;
    }
  }
  WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&Open, &Name, FILE_READ_ATTRIBUTES);
  Open.ShareAccess = FILE_SHARE_READ | FILE_SHARE_WRITE;
  Open.EvtIoTargetQueryRemove = ButtonsTargetQueryRemove;
  Open.EvtIoTargetRemoveComplete = ButtonsTargetRemoveComplete;
  Open.EvtIoTargetRemoveCanceled = ButtonsTargetRemoveCanceled;
  Status = WdfIoTargetOpen(*Target, &Open);
  ExFreePool(Paths);
  if (Status != STATUS_SUCCESS) return FALSE;
  D->TargetState[Index] = ButtonsTargetOpen;
  return TRUE;
}

static BOOLEAN ButtonsPortConnect(BUTTONS_DEVICE *D, uint32_t Now) {
  MTK_TYPEC_ACCESSORY_INTERFACE Api = {0};
  NTSTATUS Status;
  if (D->Port.QueryState) return TRUE;
  if (D->TargetState[ButtonsPort] != ButtonsTargetClosed ||
      (D->PortRetry && !ButtonsDue(Now, D->PortRetryAt))) return FALSE;
  D->PortRetry = TRUE;
  D->PortRetryAt = Now + 3000U;
  if (!ButtonsOpenProvider(D, ButtonsPort, &GUID_DEVINTERFACE_MTK_TYPEC_ACCESSORY)) return FALSE;
  Status = WdfIoTargetQueryForInterface(D->PortTarget, &GUID_MTK_TYPEC_ACCESSORY_INTERFACE,
      &Api.Header, sizeof(Api), MTK_TYPEC_ACCESSORY_INTERFACE_VERSION, NULL);
  if (Status == STATUS_SUCCESS) {
    if (Api.Header.Size == sizeof(Api) && Api.Header.Version == MTK_TYPEC_ACCESSORY_INTERFACE_VERSION &&
        Api.Header.Context && Api.Header.InterfaceReference && Api.Header.InterfaceDereference && Api.QueryState) {
      D->Port = Api;
      return TRUE;
    }
    if (Api.Header.InterfaceDereference) Api.Header.InterfaceDereference(Api.Header.Context);
  }
  ButtonsRetireTarget(D, ButtonsPort);
  return FALSE;
}

static BOOLEAN ButtonsPinsConnect(BUTTONS_DEVICE *D, uint32_t Now) {
  MTK_HEADSET_PINS_INTERFACE Api = {0};
  if (D->Pins.Begin) return TRUE;
  if (D->TargetState[ButtonsPins] != ButtonsTargetClosed ||
      (D->PinsRetry && !ButtonsDue(Now, D->PinsRetryAt))) return FALSE;
  D->PinsRetry = TRUE;
  D->PinsRetryAt = Now + 3000U;
  if (!ButtonsOpenProvider(D, ButtonsPins, &GUID_DEVINTERFACE_MTK_HEADSET_PINS)) return FALSE;
  if (WdfIoTargetQueryForInterface(D->PinsTarget, &GUID_MTK_HEADSET_PINS_V1,
      &Api.Header, sizeof(Api), 1, NULL) == STATUS_SUCCESS) {
    if (Api.Header.Size == sizeof(Api) && Api.Header.Version == 1 && Api.Header.Context &&
        Api.Header.InterfaceReference && Api.Header.InterfaceDereference &&
        Api.Begin && Api.SelectMic && Api.Check && Api.End) {
      D->Pins = Api;
      return TRUE;
    }
    if (Api.Header.InterfaceDereference) Api.Header.InterfaceDereference(Api.Header.Context);
  }
  ButtonsRetireTarget(D, ButtonsPins);
  return FALSE;
}

static uint32_t ButtonsAudioSequence(BUTTONS_DEVICE *D,uint8_t *PowerFlags) {
  MTK_TYPEC_ACCESSORY_STATE S = {0};
  S.Size = sizeof(S);
  if (D->Port.QueryState(D->Port.Header.Context, &S) != STATUS_SUCCESS ||
      S.Size != sizeof(S) || S.Kind != MtkTypecAccessoryAudio || S.Reserved ||
      S.Orientation != MtkTypecOrientationUnknown || (S.Flags & ~MTK_TYPEC_ACCESSORY_VBUS)) return 0;
  if (PowerFlags) *PowerFlags = S.Flags;
  return S.Sequence;
}

static BOOLEAN ButtonsRouteSnapshotMatches(const BUTTONS_DEVICE *D,uint32_t Sequence,
                                             uint8_t PowerFlags) {
  if (!D->PinsToken || !Sequence || !D->PinsSequence) return FALSE;
  if (Sequence == D->PinsSequence) return TRUE;
  uint32_t Next=D->PinsSequence==UINT32_MAX?1:D->PinsSequence+1;
  /* A single change in a still-attached state can be charge-through VBUS.
   * Missing two or more states could conceal unplug/replug. */
  return D->PinsReady && Sequence==Next &&
         (D->PinsPowerFlags^PowerFlags)==MTK_TYPEC_ACCESSORY_VBUS;
}

static BOOLEAN ButtonsRouteMatches(BUTTONS_DEVICE *D,uint32_t Sequence,uint8_t PowerFlags) {
  if (!ButtonsRouteSnapshotMatches(D,Sequence,PowerFlags)) return FALSE;
  if (Sequence!=D->PinsSequence) {
    D->PinsSequence=Sequence;
    D->PinsPowerFlags=PowerFlags;
  }
  return TRUE;
}


/* Keep route readiness identical for the v1 query and worker notifications. */
static uint32_t ButtonsHeadsetRouteCurrentFlagsLocked(BUTTONS_DEVICE *D) {
  uint32_t Flags=0,Sequence0=0,Sequence1=0;
  uint8_t Power0=0,Power1=0;
  NTSTATUS PinsStatus=STATUS_DEVICE_NOT_READY;
  if (D->InD0 && InterlockedCompareExchange(&D->Active,0,0) &&
      D->PinsReady && D->PinsToken &&
      D->Port.QueryState && D->Pins.Check) {
    Sequence0=ButtonsAudioSequence(D,&Power0);
    if (Sequence0 && ButtonsRouteSnapshotMatches(D,Sequence0,Power0)) {
      PinsStatus=D->Pins.Check(D->Pins.Header.Context,D->PinsToken);
      Sequence1=ButtonsAudioSequence(D,&Power1);
      if (PinsStatus==STATUS_SUCCESS && Sequence1 &&
          ButtonsRouteSnapshotMatches(D,Sequence1,Power1)) {
        Flags=MTK_HEADSET_ROUTE_OUTPUT;
        if (D->AccdetMicSeen) Flags|=MTK_HEADSET_ROUTE_MIC;
      }
    }
  }
  return Flags;
}

static VOID ButtonsHeadsetRouteSnapshotLocked(BUTTONS_DEVICE *D,
                                               MTK_HEADSET_ROUTE_STATE *State) {
  ButtonsHeadsetRoutePublish(D,ButtonsHeadsetRouteCurrentFlagsLocked(D));
  State->Size=sizeof(*State);
  State->Sequence=D->HeadsetRouteSequence;
  State->Flags=D->HeadsetRouteFlags;
  State->Reserved=0;
}

static VOID ButtonsHeadsetRouteNotifyLocked(BUTTONS_DEVICE *D) {
  MTK_HEADSET_ROUTE_CHANGED Changed=D->HeadsetRouteChanged;
  MTK_HEADSET_ROUTE_STATE State;
  if (!Changed || D->HeadsetRouteNotifiedFlags==D->HeadsetRouteFlags) return;
  State.Size=sizeof(State);
  State.Sequence=D->HeadsetRouteSequence;
  State.Flags=D->HeadsetRouteFlags;
  State.Reserved=0;
  D->HeadsetRouteNotifiedFlags=State.Flags;
  Changed(D->HeadsetRouteChangedContext,&State);
}

static VOID ButtonsHeadsetRouteRefreshLocked(BUTTONS_DEVICE *D) {
  MTK_HEADSET_ROUTE_STATE State;
  ButtonsHeadsetRouteSnapshotLocked(D,&State);
  ButtonsHeadsetRouteNotifyLocked(D);
}

/* GPIO46 first. Let the ordinary worker tick cover the stock >=2 ms
 * settle interval without sleeping on the keypad lock. GPIO47 uses the
 * calibrated voltage once per attachment, never a subsequent key press. */
static BOOLEAN ButtonsPrepareRoute(BUTTONS_DEVICE *D, uint32_t Sequence, uint32_t Now,
                                   MALI_RESULT DetectorState,uint8_t PowerFlags) {
  USHORT Mv;
  uint8_t Ab;
  if (D->PinsReady) {
    if (D->Pins.Check(D->Pins.Header.Context, D->PinsToken) == STATUS_SUCCESS) return TRUE;
    goto Failed;
  }
  if (!D->PinsToken) {
    /* End any passive sampling session before moving the microphone. */
    ButtonsPortForget(D);
    if (!D->Active || ButtonsAudioSequence(D,NULL) != Sequence) goto Failed;
    if (DetectorState == MaliOffline) {
      DetectorState = MtkSpmPmicPrmConfigureAccdet(1, &D->AccdetRestorePending);
      if (DetectorState != MaliOk) goto Failed;
    }
    if (!D->Active || ButtonsAudioSequence(D,NULL) != Sequence ||
        D->Pins.Begin(D->Pins.Header.Context, &D->PinsToken) != STATUS_SUCCESS || !D->PinsToken)
      goto Failed;
    D->PinsSequence = Sequence;
    D->PinsPowerFlags = PowerFlags;
    D->PinsSince = ButtonsNowMs();
    if (!D->Active || ButtonsAudioSequence(D,NULL) != Sequence) goto Failed;
    return FALSE;
  }
  if ((uint32_t)(Now - D->PinsSince) < 2U) return FALSE;
  if (HeadsetMeasureLocked(D, MTK_HEADSET_TRIM_AUTO, &Mv) != STATUS_SUCCESS ||
      MtkSpmPmicPrmReadAccdetState(&Ab) != MaliOk ||
      !D->Active || ButtonsAudioSequence(D,NULL) != Sequence ||
      D->Pins.SelectMic(D->Pins.Header.Context, D->PinsToken, (BOOLEAN)(Mv < 400U)) != STATUS_SUCCESS ||
      !D->Active || ButtonsAudioSequence(D,NULL) != Sequence) goto Failed;
  D->PinsReady = TRUE;
  return FALSE; /* Require a fresh AB baseline after switching the mic. */
Failed:
  (void)ButtonsIsolate(D);
  D->PortBackoffSequence = Sequence;
  D->PortBackoffUntil = Now + (DetectorState == MaliUnsupported ? 3000U : 250U);
  return FALSE;
}

static VOID ButtonsPollHeadset(BUTTONS_DEVICE *D, uint32_t Now, BOOLEAN *Published) {
  MTK_HEADSET_SAMPLE Sample = {0};
  uint32_t Sequence;
  uint8_t PowerFlags=0;
  if (D->AccdetRestorePending && !D->PinsSequence && !ButtonsIsolate(D)) return;
  if (D->HeadsetSession || !D->Core.VolumeBaselineValid || !ButtonsPortConnect(D, Now)) return;
  Sequence = ButtonsAudioSequence(D,&PowerFlags);
  D->AudioAttached = Sequence != 0;
  if (Sequence != D->PortSequence) ButtonsPortForget(D);
  if ((D->PinsToken || D->AccdetRestorePending) &&
      !ButtonsRouteMatches(D,Sequence,PowerFlags) && !ButtonsIsolate(D)) {
    ButtonsPortForget(D);
    return;
  }
  if (!Sequence) {
    if (D->Pins.Begin && ButtonsIsolate(D)) {
      ButtonsPinsDrop(D);
      ButtonsRetireTarget(D, ButtonsPins);
    }
    return;
  }
  if (Sequence == D->PortBackoffSequence && !ButtonsDue(Now, D->PortBackoffUntil)) return;
  D->PortBackoffSequence = 0;
  if (D->AccdetDormant) {
    /* The matching port snapshot above precedes the pin check. Finish
     * the same bracket as the route query without checking the pins twice. */
    if (D->Pins.Check(D->Pins.Header.Context, D->PinsToken) != STATUS_SUCCESS) {
      (void)ButtonsIsolate(D);
    } else {
      uint32_t After = ButtonsAudioSequence(D, &PowerFlags);
      ButtonsHeadsetRoutePublish(D, D->InD0 && D->Active && After &&
          ButtonsRouteSnapshotMatches(D, After, PowerFlags)
          ? MTK_HEADSET_ROUTE_OUTPUT : 0);
    }
    *Published = TRUE;
    return;
  }
  /* Avoid contending with the battery on older firmware, a disabled
   * detector or a pending detach. A new attachment bypasses the delay. */
  MALI_RESULT Result = MtkSpmPmicPrmReadAccdetState(&Sample.Ab);
  if ((Result == MaliOk || (Result == MaliOffline && !D->PinsToken)) &&
      (D->TargetState[ButtonsPins] >= ButtonsTargetClosing ||
       (ButtonsPinsConnect(D, Now) && !ButtonsPrepareRoute(D, Sequence, Now, Result, PowerFlags)))) {
    ButtonsPortForget(D);
    return;
  }
  /* The stock no-mic timeout removes bias from a plain headphone. Keep
   * its Type-C audio switch connected while the same GPIO lease is live. */
  if (D->AccdetRestorePending && D->PinsReady && !D->AccdetMicSeen &&
      (uint32_t)(Now-D->PinsSince) >= 6000U && (Result != MaliOk || Sample.Ab != 1)) {
    if (MtkSpmPmicPrmConfigureAccdet(0, &D->AccdetRestorePending) == MaliOk)
      D->AccdetDormant = TRUE;
    ButtonsPortForget(D);
    return;
  }
  if (Result != MaliOk && D->PinsToken && (!D->PinsReady || Result == MaliOffline))
    (void)ButtonsIsolate(D);
  if (Result != MaliOk || Sample.Ab > 1 || (!D->PortPolling && !Sample.Ab)) {
    if (Result != MaliOk || Sample.Ab > 1) {
      D->PortBackoffSequence = Sequence;
      D->PortBackoffUntil = Now + (Result == MaliUnsupported ? 3000U : 250U);
    }
    ButtonsPortForget(D);
    return;
  }
  Sample.Attached = 1;
  if (!Sample.Ab && D->Core.HeadsetArmed) {
    USHORT Mv;
    uint8_t After;
    if (HeadsetMeasureLocked(D, MTK_HEADSET_TRIM_AUTO, &Mv) != STATUS_SUCCESS ||
        MtkSpmPmicPrmReadAccdetState(&After) != MaliOk || After != 0) {
      uint32_t AfterSequence=ButtonsAudioSequence(D,&PowerFlags);
      if (AfterSequence!=Sequence && !ButtonsRouteMatches(D,AfterSequence,PowerFlags))
        (void)ButtonsIsolate(D);
      ButtonsPortForget(D);
      return;
    }
    Sample.Millivolts = Mv;
    Sample.VoltageValid = 1;
  }
  uint32_t AfterSequence=ButtonsAudioSequence(D,&PowerFlags);
  if (!D->Active || AfterSequence!=Sequence ||
      (D->PinsToken && D->Pins.Check(D->Pins.Header.Context, D->PinsToken) != STATUS_SUCCESS)) {
    if (!D->Active || AfterSequence==Sequence || !ButtonsRouteMatches(D,AfterSequence,PowerFlags))
      (void)ButtonsIsolate(D);
    ButtonsPortForget(D);
    return;
  }
  if (Sample.Ab == 1) D->AccdetMicSeen = TRUE;
  if (!D->PortPolling) ButtonsOpenMedia(D);
  D->PortPolling = TRUE;
  D->PortSequence = Sequence;
  (void)MtkButtonsCoreSampleHeadset(&D->Core, &Sample, ButtonsNowMs());
}

/* The screen-on timers cannot wake an idle processor. When both keys
   have an interrupt path, only accessory discovery needs a background
   check. Recover failed input or writes and sample attached headsets at
   the original rate. PWK0 may hold the
   interface with its GPIO quarantined and never drain a single key. In
   that case keep a slower, bounded-delay check of the retained power key
   while the display is off. A working interrupt needs neither timer
   except for the one retry of a failed inbox write. Only D0 entry and
   the passive worker switch timers, under Lock. */
static VOID ButtonsSelectTimer(BUTTONS_DEVICE *D) {
  BOOLEAN Dark = (BOOLEAN)InterlockedCompareExchange(&D->DisplayOff, 0, 0);
  BOOLEAN Retry = D->Core.Count && D->Core.Queue[D->Core.Head].QueuedMs != D->OpenTriedMs;
  WDFTIMER Next = D->Timer;
  ULONG Period = BUTTONS_POLL_MS;
  if (Dark) {
    Next = (!D->KeyInterrupt || Retry) ? D->KeyTimer : NULL;
    Period = BUTTONS_KEY_RETRY_MS;
  } else if (D->IdleTimer && D->KeyInterrupt && D->InterruptPresent &&
             D->Core.VolumeBaselineValid && !D->KpdInvalid && !Retry && !D->AudioAttached &&
             !D->HeadsetSession && !D->PinsToken && !D->AccdetRestorePending) {
    Next = D->IdleTimer;
    Period = BUTTONS_IDLE_MS;
  }
  if (!InterlockedCompareExchange(&D->Active, 0, 0) || Next == D->RunningTimer) return;
  if (D->RunningTimer) WdfTimerStop(D->RunningTimer, FALSE);
  D->RunningTimer = Next;
  D->DiagEventPending = TRUE;
  if (Next) WdfTimerStart(Next, WDF_REL_TIMEOUT_IN_MS(Period));
}

VOID ButtonsWork(WDFWORKITEM Work) {
  BUTTONS_DEVICE *D = ButtonsContext(WdfWorkItemGetParentObject(Work));

  WdfWaitLockAcquire(D->Lock, NULL);
  while (InterlockedCompareExchange(&D->Active, 0, 0) != 0 &&
         InterlockedExchange(&D->SamplePending, 0) != 0) {
    uint32_t Now = ButtonsNowMs();
    ++D->Diag.WorkRuns;
    BOOLEAN Published = FALSE;
    ButtonsSampleKpd(D);
    ButtonsSamplePmic(D, Now);
    if (!InterlockedCompareExchange(&D->DisplayOff, 0, 0))
      ButtonsPollHeadset(D, ButtonsNowMs(), &Published);
    if (Published) ButtonsHeadsetRouteNotifyLocked(D);
    else ButtonsHeadsetRouteRefreshLocked(D);
    ButtonsSyncMedia(D, D->Core.HeadsetKey == MtkHeadsetPlayPause);
    (void)ButtonsOpenTarget(D, FALSE);
    ButtonsDeliver(D, ButtonsNowMs(), BUTTONS_WRITE_TIMEOUT_MS, FALSE);
    ButtonsCloseTargets(D);
    ButtonsSelectTimer(D);
    if (D->DiagEventPending) ButtonsDiagWrite(D, MtkButtonsDiagEvent);
  }
  WdfWaitLockRelease(D->Lock);

  InterlockedExchange(&D->WorkQueued, 0);
  if (InterlockedCompareExchange(&D->SamplePending, 0, 0) != 0) {
    ButtonsQueueWork(D);
  }
}

/* ---- PnP and power ------------------------------------------------------- */

/* The ACPI window is ReadWrite (KP_DEBOUNCE/KP_EN programmed at D0);
   ReadOnly is accepted as well. WriteOnly is not. */
static BOOLEAN ButtonsKpdWritabilityValid(USHORT Flags) {
  USHORT Access = (USHORT)(Flags & CM_RESOURCE_MEMORY_WRITEABILITY_MASK);
  return (BOOLEAN)(Access == CM_RESOURCE_MEMORY_READ_ONLY ||
                   Access == CM_RESOURCE_MEMORY_READ_WRITE);
}

static NTSTATUS ButtonsCheckResources(
  BUTTONS_DEVICE *D,
  WDFCMRESLIST Raw,
  WDFCMRESLIST Translated,
  PCM_PARTIAL_RESOURCE_DESCRIPTOR *TranslatedMemory,
  PCM_PARTIAL_RESOURCE_DESCRIPTOR *RawInterrupt,
  PCM_PARTIAL_RESOURCE_DESCRIPTOR *TranslatedInterrupt
  ) {
  PCM_PARTIAL_RESOURCE_DESCRIPTOR RawMemory = NULL, Descriptor;
  ULONG Index, Count;

  Count = WdfCmResourceListGetCount(Raw);
  D->Diag.ResourceCount = Count;
  if (Count == 0 || Count > 2 || WdfCmResourceListGetCount(Translated) != Count) {
    return STATUS_DEVICE_CONFIGURATION_ERROR;
  }
  for (Index = 0; Index < Count; ++Index) {
    Descriptor = WdfCmResourceListGetDescriptor(Raw, Index);
    if (Descriptor == NULL) return STATUS_DEVICE_CONFIGURATION_ERROR;
    if (Descriptor->Type == CmResourceTypeMemory) {
      D->Diag.MemoryStart = Descriptor->u.Memory.Start.LowPart;
      D->Diag.MemoryLength = Descriptor->u.Memory.Length;
      D->Diag.MemoryFlags = Descriptor->Flags;
      if (RawMemory != NULL ||
          Descriptor->u.Memory.Start.QuadPart != BUTTONS_KPD_PHYSICAL ||
          Descriptor->u.Memory.Length != BUTTONS_KPD_LENGTH ||
          !ButtonsKpdWritabilityValid(Descriptor->Flags)) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
      }
      RawMemory = Descriptor;
    } else if (Descriptor->Type == CmResourceTypeInterrupt) {
      D->Diag.InterruptVector = Descriptor->u.Interrupt.Vector;
      D->Diag.InterruptFlags = (uint32_t)Descriptor->Flags |
                               ((uint32_t)Descriptor->ShareDisposition << 16);
      if (*RawInterrupt != NULL ||
          Descriptor->u.Interrupt.Vector != BUTTONS_KPD_GSIV ||
          (Descriptor->Flags & CM_RESOURCE_INTERRUPT_LATCHED) == 0 ||
          (Descriptor->Flags & CM_RESOURCE_INTERRUPT_MESSAGE) != 0 ||
          Descriptor->ShareDisposition != CmResourceShareDeviceExclusive) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
      }
      *RawInterrupt = Descriptor;
    } else {
      return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
  }
  for (Index = 0; Index < Count; ++Index) {
    Descriptor = WdfCmResourceListGetDescriptor(Translated, Index);
    if (Descriptor == NULL) return STATUS_DEVICE_CONFIGURATION_ERROR;
    if (Descriptor->Type == CmResourceTypeMemory) {
      if (*TranslatedMemory != NULL ||
          Descriptor->u.Memory.Start.QuadPart != BUTTONS_KPD_PHYSICAL ||
          Descriptor->u.Memory.Length != BUTTONS_KPD_LENGTH ||
          !ButtonsKpdWritabilityValid(Descriptor->Flags)) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
      }
      *TranslatedMemory = Descriptor;
    } else if (Descriptor->Type == CmResourceTypeInterrupt) {
      D->Diag.TranslatedVector = Descriptor->u.Interrupt.Vector;
      if (*TranslatedInterrupt != NULL ||
          (Descriptor->Flags & CM_RESOURCE_INTERRUPT_LATCHED) == 0 ||
          (Descriptor->Flags & CM_RESOURCE_INTERRUPT_MESSAGE) != 0 ||
          Descriptor->ShareDisposition != CmResourceShareDeviceExclusive) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
      }
      *TranslatedInterrupt = Descriptor;
    } else {
      return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
  }
  if (RawMemory == NULL || *TranslatedMemory == NULL ||
      ((*RawInterrupt == NULL) != (*TranslatedInterrupt == NULL))) {
    return STATUS_DEVICE_CONFIGURATION_ERROR;
  }
  return STATUS_SUCCESS;
}

#ifndef MTK_BUTTONS_TEST
static const GUID BtnGuidConsoleDisplayState = {
  0x6fe69556, 0x704a, 0x47a0, { 0x8f, 0x24, 0xc2, 0x8d, 0x93, 0x6f, 0xda, 0x47 }
};

static NTSTATUS ButtonsDisplayPowerCallback(
  LPCGUID SettingGuid, PVOID Value, ULONG ValueLength, PVOID Context) {
  BUTTONS_DEVICE *D = Context;
  if (!D || !SettingGuid || !Value || ValueLength < sizeof(ULONG) ||
      !RtlEqualMemory(SettingGuid, &BtnGuidConsoleDisplayState, sizeof(GUID)))
    return STATUS_SUCCESS;
  /* The initial notification can run synchronously in PrepareHardware,
     which holds Lock. Never wait on the worker or start timers here. */
  LONG Dark = *(const ULONG *)Value == 0;
  if (InterlockedExchange(&D->DisplayOff, Dark) != Dark) ButtonsQueueWork(D);
  return STATUS_SUCCESS;
}
#endif

NTSTATUS ButtonsPrepareHardware(
  WDFDEVICE Device,
  WDFCMRESLIST Raw,
  WDFCMRESLIST Translated
  ) {
    T70_TRACE_ENTRY();
  BUTTONS_DEVICE *D = ButtonsContext(Device);
  PCM_PARTIAL_RESOURCE_DESCRIPTOR TranslatedMemory = NULL;
  PCM_PARTIAL_RESOURCE_DESCRIPTOR RawInterrupt = NULL;
  PCM_PARTIAL_RESOURCE_DESCRIPTOR TranslatedInterrupt = NULL;
  NTSTATUS Status;
  ULONG Stage = MtkButtonsStageResources;

  WdfWaitLockAcquire(D->Lock, NULL);
  ++D->Diag.Prepares;
  if (D->Prepared || D->Registers != NULL || Raw == NULL || Translated == NULL) {
    Status = STATUS_DEVICE_CONFIGURATION_ERROR;
    goto Exit;
  }
  Status = ButtonsCheckResources(D, Raw, Translated, &TranslatedMemory,
                                 &RawInterrupt, &TranslatedInterrupt);
  if (!NT_SUCCESS(Status)) goto Exit;
  ButtonsDiagStage(D, MtkButtonsStageResources);

  Stage = MtkButtonsStageMapped;
  /* Respect the more restrictive of the two resource descriptors. */
  D->KpdWritable = (BOOLEAN)(((D->Diag.MemoryFlags | TranslatedMemory->Flags) &
                               CM_RESOURCE_MEMORY_WRITEABILITY_MASK) == CM_RESOURCE_MEMORY_READ_WRITE);
  D->Registers = (PUCHAR)MmMapIoSpaceEx(TranslatedMemory->u.Memory.Start,
                                        BUTTONS_KPD_LENGTH,
                                        (D->KpdWritable ? PAGE_READWRITE : PAGE_READONLY) | PAGE_NOCACHE);
  if (D->Registers == NULL) {
    Status = STATUS_INSUFFICIENT_RESOURCES;
    goto Exit;
  }
  ButtonsDiagStage(D, MtkButtonsStageMapped);

  Stage = MtkButtonsStageInterrupt;
  if (RawInterrupt != NULL && D->Interrupt == NULL) {
    WDF_INTERRUPT_CONFIG InterruptConfig;
    WDFINTERRUPT NewInterrupt = NULL;
    WDF_INTERRUPT_CONFIG_INIT(&InterruptConfig, ButtonsInterruptIsr,
                              ButtonsInterruptDpc);
    InterruptConfig.AutomaticSerialization = FALSE;
    InterruptConfig.PassiveHandling = FALSE;
    InterruptConfig.CanWakeDevice = FALSE;
    InterruptConfig.InterruptRaw = RawInterrupt;
    InterruptConfig.InterruptTranslated = TranslatedInterrupt;
    Status = WdfInterruptCreate(Device, &InterruptConfig,
                                WDF_NO_OBJECT_ATTRIBUTES, &NewInterrupt);
    if (!NT_SUCCESS(Status) || NewInterrupt == NULL) {
      if (NT_SUCCESS(Status)) Status = STATUS_DEVICE_CONFIGURATION_ERROR;
      MmUnmapIoSpace(D->Registers, BUTTONS_KPD_LENGTH);
      D->Registers = NULL;
      goto Exit;
    }
    D->Interrupt = NewInterrupt;
    ButtonsDiagStage(D, MtkButtonsStageInterrupt);
  }
  D->InterruptPresent = (BOOLEAN)(D->Interrupt != NULL);
  D->TranslatedVector = TranslatedInterrupt != NULL
                      ? TranslatedInterrupt->u.Interrupt.Vector : 0U;
  D->Prepared = TRUE;
  ButtonsDiagStage(D, MtkButtonsStagePrepared);
  /* MSDN, "Registering for Device Interface Change Notification": an interface
     that exists already is reported during this call. Without the registration
     the interface is still looked up at D0 entry and for each key write. */
  Status = IoRegisterPlugPlayNotification(
    EventCategoryDeviceInterfaceChange, PNPNOTIFY_DEVICE_INTERFACE_INCLUDE_EXISTING_INTERFACES,
    (PVOID)&ButtonsNotifyInterfaceGuid, WdfDriverWdmGetDriverObject(WdfDeviceGetDriver(Device)),
    ButtonsInboxChanged, D, &D->InboxNotify);
  if (!NT_SUCCESS(Status)) {
    D->InboxNotify = NULL;
    ButtonsDiagFail(D, MtkButtonsStageTargetOpen, Status);
  }
#ifndef MTK_BUTTONS_TEST
  if (D->DisplayPowerNotify == NULL) {
    (void)PoRegisterPowerSettingCallback(
      NULL, &BtnGuidConsoleDisplayState, ButtonsDisplayPowerCallback, D, &D->DisplayPowerNotify);
  }
#endif
  Status = STATUS_SUCCESS;

Exit:
  if (!NT_SUCCESS(Status)) ButtonsDiagFail(D, Stage, Status);
  ButtonsDiagWrite(D, NT_SUCCESS(Status) ? MtkButtonsDiagPrepare
                                         : MtkButtonsDiagPrepareFailed);
  WdfWaitLockRelease(D->Lock);
  return (NTSTATUS)T70_TRACE_RESULT(Status);
}

NTSTATUS ButtonsD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Previous) {
    T70_TRACE_POWER(Previous);
  BUTTONS_DEVICE *D = ButtonsContext(Device);
  uint32_t Now = ButtonsNowMs();
  UNREFERENCED_PARAMETER(Previous);

  WdfWaitLockAcquire(D->Lock, NULL);
  ++D->Diag.D0Entries;
  ButtonsDiagStage(D, MtkButtonsStageD0Entry);
  if (!D->Prepared || D->Registers == NULL) {
    ButtonsDiagFail(D, MtkButtonsStageD0Entry, STATUS_DEVICE_NOT_READY);
    ButtonsDiagWrite(D, MtkButtonsDiagD0Entry);
    WdfWaitLockRelease(D->Lock);
    return (NTSTATUS)T70_TRACE_RESULT(STATUS_DEVICE_NOT_READY);
  }
  D->Diag.InterruptInfo = MTK_BUTTONS_DIAG_NO_TIME;
  if (D->InterruptPresent) {
    WDF_INTERRUPT_INFO Info;
    WDF_INTERRUPT_INFO_INIT(&Info);
    WdfInterruptGetInfo(D->Interrupt, &Info);
    D->Diag.InterruptInfo = ((uint32_t)Info.Mode & 0xffU) |
                            (((uint32_t)Info.Polarity & 0xffU) << 8) |
                            (((uint32_t)Info.ShareDisposition & 0xffU) << 16) |
                            ((Info.Vector == D->TranslatedVector ? 1U : 0U) << 24);
  }

  ButtonsReadKpd(D, &D->Diag.KpdFound);
  if (D->KpdWritable) ButtonsProgramKpd(D);
  ButtonsReadKpd(D, &D->Diag.KpdProgrammed);
  D->Diag.KpdLatest = D->Diag.KpdProgrammed;
  ButtonsDiagStage(D, MtkButtonsStageKpdProgrammed);

  (void)MtkButtonsCoreResetBaseline(&D->Core);
  InterlockedExchange(&D->EdgeRead, 0);
  InterlockedExchange(&D->EdgeWrite, 0);
  InterlockedExchange(&D->EdgeOverflow, 0);
  /* Seed before enabling interrupts. A key already held at resume must
     stay suppressed; the first new edge after entry must not be lost. */
  MTK_BUTTON_KPD_SAMPLE Initial;
  for (ULONG I = 0; I < 5; ++I) Initial.Mem[I] = D->Diag.KpdProgrammed.Mem[I];
  (void)MtkButtonsCoreSampleVolume(&D->Core, &Initial, Now);
  D->EventsClean = FALSE;
  D->PmicFirstPending = TRUE;
  D->PmicFailing = FALSE;
  D->KpdInvalid = FALSE;
  D->PmicRetryArmed = FALSE;
  RtlZeroMemory(&D->Diag.PmicFirst, sizeof(D->Diag.PmicFirst));
  D->D0EntryMs = Now;
  D->InD0 = TRUE;
  InterlockedExchange(&D->InboxArrived, 1);
  InterlockedExchange(&D->SamplePending, 1);
  InterlockedExchange(&D->Active, 1);
  ButtonsSelectTimer(D);
  ButtonsDiagStage(D, MtkButtonsStagePolling);
  ButtonsDiagWrite(D, MtkButtonsDiagD0Entry);
  WdfWaitLockRelease(D->Lock);
  ButtonsQueueWork(D);
  return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

static VOID ButtonsStopWork(BUTTONS_DEVICE *D) {
  InterlockedExchange(&D->Active, 0);
  /* Finish any timer switch already in progress before the synchronous
     stop. Active prevents a racing display notification from restarting it. */
  WdfWaitLockAcquire(D->Lock, NULL);
  D->RunningTimer = NULL;
  WdfWaitLockRelease(D->Lock);
  WdfTimerStop(D->Timer, TRUE);
  if (D->IdleTimer) WdfTimerStop(D->IdleTimer, TRUE);
  WdfTimerStop(D->KeyTimer, TRUE);
  WdfWorkItemFlush(D->Work);
}

/* Best effort, never failing: release what the inbox driver reports down and
   hand the PMIC key interrupt enables back. */
static VOID ButtonsLeaveD0(BUTTONS_DEVICE *D) {
  uint32_t Now = ButtonsNowMs();
  uint32_t Dropped = 0;

  ButtonsHeadsetRoutePublish(D,0);
  ButtonsHeadsetRouteNotifyLocked(D);
  if (D->LeaseHeld && D->SnapshotPending) ButtonsAckSnapshot(D);
  ButtonsSyncMedia(D, FALSE);
  (void)MtkButtonsCoreQueueReleaseAll(&D->Core, Now, &Dropped);
  if (Dropped != 0) {
    ButtonsDiagEvent(D, MtkButtonsEventDropped, 0xff, 0, (UCHAR)min(Dropped, 0xffU), 0);
  }
  if (D->Core.Count != 0) {
    ButtonsDeliver(D, Now, BUTTONS_EXIT_WRITE_TIMEOUT_MS, TRUE);
  }
  D->Diag.D0ExitUndelivered += D->Core.Count;
  (void)MtkButtonsCoreResetBaseline(&D->Core);
  if (D->LeaseHeld && !D->SnapshotPending) {
    MALI_RESULT Result = MtkSpmPmicPrmReleaseKeyIrqLease(D->LeaseToken);
    D->Diag.LeaseReleaseResult = (uint32_t)Result;
    /* MaliInvalid: the firmware holds no such lease (it restarted). */
    if (Result == MaliOk || Result == MaliInvalid) {
      D->LeaseHeld = FALSE;
      D->LeaseToken = 0;
    }
    if (Result != MaliOk) {
      ButtonsPmicFailure(D, MTK_BUTTONS_PMIC_RELEASE, Result);
      ButtonsPmicEvent(D, MTK_BUTTONS_PMIC_RELEASE, Result);
    }
  }
  D->EventsClean = FALSE;
  InterlockedExchange(&D->KeyDelivered, FALSE);
  D->KeyInterrupt = FALSE;
  if (D->Pins.Begin) ButtonsPinsDrop(D);
  if (D->Port.QueryState) ButtonsPortDrop(D);
  for (ULONG Index = 0; Index < ButtonsTargets; ++Index) ButtonsRetireTarget(D, Index);
  if (D->AccdetRestorePending) (void)ButtonsIsolate(D);
  D->PortRetry = FALSE;
  D->HeadsetSession = 0;
  D->InD0 = FALSE;
  ButtonsCloseTargets(D);
}

NTSTATUS ButtonsD0Exit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Target) {
    T70_TRACE_POWER(Target);
  BUTTONS_DEVICE *D = ButtonsContext(Device);
  UNREFERENCED_PARAMETER(Target);

  ButtonsStopWork(D);
  WdfWaitLockAcquire(D->Lock, NULL);
  ButtonsLeaveD0(D);
  ++D->Diag.D0Exits;
  ButtonsDiagWrite(D, MtkButtonsDiagD0Exit);
  WdfWaitLockRelease(D->Lock);
  InterlockedExchange(&D->SamplePending, 0);
  return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

NTSTATUS ButtonsReleaseHardware(WDFDEVICE Device, WDFCMRESLIST Resources) {
    T70_TRACE_ENTRY();
  BUTTONS_DEVICE *D = ButtonsContext(Device);
  UNREFERENCED_PARAMETER(Resources);

  ButtonsStopWork(D);
#ifndef MTK_BUTTONS_TEST
  if (D->DisplayPowerNotify != NULL) {
    (void)PoUnregisterPowerSettingCallback(D->DisplayPowerNotify);
    D->DisplayPowerNotify = NULL;
  }
#endif
  if (D->InboxNotify != NULL) {
    /* Waits for a running ButtonsInboxChanged, which takes no lock. */
    (void)IoUnregisterPlugPlayNotificationEx(D->InboxNotify);
    D->InboxNotify = NULL;
  }
  WdfWaitLockAcquire(D->Lock, NULL);
  if (D->InD0) ButtonsLeaveD0(D);
  else {
    ButtonsHeadsetRoutePublish(D,0);
    ButtonsHeadsetRouteNotifyLocked(D);
  }
  if (D->AccdetRestorePending) (void)ButtonsIsolate(D);
  if (D->LeaseHeld) {
    MALI_RESULT Result;
    if (D->SnapshotPending) ButtonsAckSnapshot(D);
    Result = MtkSpmPmicPrmReleaseKeyIrqLease(D->LeaseToken);
    D->Diag.LeaseReleaseResult = (uint32_t)Result;
    if (Result == MaliOk || Result == MaliInvalid) {
      D->LeaseHeld = FALSE;
      D->LeaseToken = 0;
    }
  }
  if (D->Registers != NULL) {
    MmUnmapIoSpace(D->Registers, BUTTONS_KPD_LENGTH);
    D->Registers = NULL;
  }
  D->Prepared = FALSE;
  /* Created in PrepareHardware: WDF deletes it after this callback returns. */
  D->Interrupt = NULL;
  D->InterruptPresent = FALSE;
  D->TranslatedVector = 0U;
  ++D->Diag.Releases;
  ButtonsDiagWrite(D, MtkButtonsDiagRelease);
  VHFHANDLE Media = D->Media;
  D->Media = NULL;
  D->MediaDown = D->MediaReleasePending = FALSE;
  D->AccdetTrimValid = FALSE;
  D->AccdetTrim = 0;
  WdfWaitLockRelease(D->Lock);
  if (Media) VhfDelete(Media, TRUE);
  return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

/* MSDN, Using Driver-Defined Interfaces: the count must "prevent its device
   from being removed while driver A is using driver B's interface". */
static VOID HeadsetReference(PVOID Context) {
  WDFDEVICE Device = ((BUTTONS_DEVICE *)Context)->Device;
  WdfObjectReference(Device);
  WdfDeviceSetStaticStopRemove(Device, FALSE);
}
static VOID HeadsetDereference(PVOID Context) {
  WDFDEVICE Device = ((BUTTONS_DEVICE *)Context)->Device;
  WdfDeviceSetStaticStopRemove(Device, TRUE);
  WdfObjectDereference(Device);
}

/* A holder of the power key interface is the driver of the PMIC interrupt. */
static VOID PowerKeyReference(PVOID Context) {
  HeadsetReference(Context);
  InterlockedIncrement(&((BUTTONS_DEVICE *)Context)->KeyClients);
}
static VOID PowerKeyDereference(PVOID Context) {
  BUTTONS_DEVICE *D = (BUTTONS_DEVICE *)Context;
  if (InterlockedDecrement(&D->KeyClients) == 0) {
    InterlockedExchange(&D->KeyDelivered, FALSE);
    ButtonsQueueWork(D);
  }
  HeadsetDereference(Context);
}

static NTSTATUS NTAPI HeadsetRouteQuery(PVOID Context,MTK_HEADSET_ROUTE_STATE *State) {
  BUTTONS_DEVICE *D=Context;
  if (KeGetCurrentIrql()!=PASSIVE_LEVEL) return STATUS_INVALID_DEVICE_STATE;
  if (!D || !State) return STATUS_INVALID_PARAMETER;
  if (State->Size!=sizeof(*State) || State->Reserved) return STATUS_INVALID_PARAMETER;
  WdfWaitLockAcquire(D->Lock,NULL);
  ButtonsHeadsetRouteSnapshotLocked(D,State);
  WdfWaitLockRelease(D->Lock);
  return STATUS_SUCCESS;
}

static NTSTATUS NTAPI HeadsetRouteSubscribe(
    PVOID Context,MTK_HEADSET_ROUTE_CHANGED Changed,PVOID ChangedContext,
    PULONGLONG Token,MTK_HEADSET_ROUTE_STATE *State) {
  BUTTONS_DEVICE *D=Context;
  NTSTATUS Status=STATUS_SUCCESS;
  if (KeGetCurrentIrql()!=PASSIVE_LEVEL) return STATUS_INVALID_DEVICE_STATE;
  if (!D || !Changed || !Token || !State) return STATUS_INVALID_PARAMETER;
  if (State->Size!=sizeof(*State) || State->Reserved) return STATUS_INVALID_PARAMETER;
  WdfWaitLockAcquire(D->Lock,NULL);
  if (D->HeadsetRouteChanged) {
    Status=STATUS_DEVICE_BUSY;
  } else {
    ButtonsHeadsetRouteSnapshotLocked(D,State);
    if (!++D->HeadsetRouteNextToken) ++D->HeadsetRouteNextToken;
    D->HeadsetRouteNotifyToken=D->HeadsetRouteNextToken;
    D->HeadsetRouteChanged=Changed;
    D->HeadsetRouteChangedContext=ChangedContext;
    D->HeadsetRouteNotifiedFlags=State->Flags;
    *Token=D->HeadsetRouteNotifyToken;
  }
  WdfWaitLockRelease(D->Lock);
  return Status;
}

static NTSTATUS NTAPI HeadsetRouteUnsubscribe(PVOID Context,ULONGLONG Token) {
  BUTTONS_DEVICE *D=Context;
  NTSTATUS Status=STATUS_SUCCESS;
  if (KeGetCurrentIrql()!=PASSIVE_LEVEL) return STATUS_INVALID_DEVICE_STATE;
  if (!D || !Token) return STATUS_INVALID_PARAMETER;
  WdfWaitLockAcquire(D->Lock,NULL);
  if (!D->HeadsetRouteChanged || D->HeadsetRouteNotifyToken!=Token) {
    Status=STATUS_INVALID_PARAMETER;
  } else {
    D->HeadsetRouteChanged=NULL;
    D->HeadsetRouteChangedContext=NULL;
    D->HeadsetRouteNotifyToken=0;
  }
  WdfWaitLockRelease(D->Lock);
  return Status;
}

static NTSTATUS NTAPI HeadsetBegin(PVOID Context, PULONGLONG Session) {
  BUTTONS_DEVICE *D = Context;
  NTSTATUS Status = STATUS_SUCCESS;
  if (KeGetCurrentIrql() != PASSIVE_LEVEL) return STATUS_INVALID_DEVICE_STATE;
  if (!D || !Session) return STATUS_INVALID_PARAMETER;
  WdfWaitLockAcquire(D->Lock, NULL);
  if (!D->InD0 || !D->Active || !D->Core.VolumeBaselineValid) Status = STATUS_DEVICE_NOT_READY;
  else if (D->HeadsetSession || !ButtonsIsolate(D)) Status = STATUS_DEVICE_BUSY;
  else {
    if (D->PortPolling) {
      ButtonsPortForget(D);
      ButtonsSyncMedia(D, FALSE);
    }
    if (!++D->HeadsetGeneration) ++D->HeadsetGeneration;
    /* A missing media transport must never disable the keypad or volume. */
    ButtonsOpenMedia(D);
    *Session = D->HeadsetSession = D->HeadsetGeneration;
  }
  WdfWaitLockRelease(D->Lock);
  return Status;
}

static NTSTATUS NTAPI HeadsetReport(PVOID Context, ULONGLONG Session,
                                     const MTK_HEADSET_SAMPLE *Sample, PUCHAR Key) {
  BUTTONS_DEVICE *D = Context;
  NTSTATUS Status = STATUS_SUCCESS;
  if (KeGetCurrentIrql() != PASSIVE_LEVEL) return STATUS_INVALID_DEVICE_STATE;
  if (!D || !Session || !Sample || !Key) return STATUS_INVALID_PARAMETER;
  WdfWaitLockAcquire(D->Lock, NULL);
  if (!D->InD0 || !D->Active) Status = STATUS_DEVICE_NOT_READY;
  else if (D->HeadsetSession != Session) Status = STATUS_INVALID_PARAMETER;
  else {
    /* Apply queued matrix edges before combining the two sources. Only
     * the existing worker performs the actual GPIO button writes. */
    (void)ButtonsDrainEdges(D);
    if (MtkButtonsCoreSampleHeadset(&D->Core, Sample, ButtonsNowMs()) != MtkButtonsCoreSuccess)
      Status = STATUS_DEVICE_NOT_READY;
    else {
      *Key = D->Core.HeadsetKey;
      ButtonsSyncMedia(D, *Key == MtkHeadsetPlayPause);
      if (Sample->Attached != 1 || Sample->PendingDetach) D->HeadsetSession = 0;
      if (D->Core.Count || D->Core.ResyncPending) ButtonsQueueWork(D);
    }
  }
  WdfWaitLockRelease(D->Lock);
  return Status;
}

static NTSTATUS NTAPI HeadsetEnd(PVOID Context, ULONGLONG Session) {
  const MTK_HEADSET_SAMPLE Detached = {0};
  UCHAR Key;
  return HeadsetReport(Context, Session, &Detached, &Key);
}

static NTSTATUS NTAPI HeadsetReadMillivolts(PVOID Context, ULONGLONG Session,
                                           USHORT Trim, PUSHORT Millivolts) {
  BUTTONS_DEVICE *D = Context;
  NTSTATUS Status;
  if (KeGetCurrentIrql() != PASSIVE_LEVEL) return STATUS_INVALID_DEVICE_STATE;
  if (!D || !Session || !Millivolts || (Trim > 255U && Trim != MTK_HEADSET_TRIM_AUTO))
    return STATUS_INVALID_PARAMETER;
  WdfWaitLockAcquire(D->Lock, NULL);
  if (!D->InD0 || !D->Active) Status = STATUS_DEVICE_NOT_READY;
  else if (D->HeadsetSession != Session) Status = STATUS_INVALID_PARAMETER;
  else {
    Status = HeadsetMeasureLocked(D, Trim, Millivolts);
  }
  WdfWaitLockRelease(D->Lock);
  return Status;
}

static NTSTATUS ButtonsPowerKeyExpose(BUTTONS_DEVICE *D) {
  static const GUID DeviceGuid = GUID_DEVINTERFACE_MTK_BUTTONS_POWER_KEY;
  static const GUID QueryGuid = GUID_MTK_BUTTONS_POWER_KEY_QUERY_V1;
  MTK_BUTTONS_POWER_KEY_INTERFACE Interface = {0};
  WDF_QUERY_INTERFACE_CONFIG Config;
  NTSTATUS Status;

  Interface.Header.Size = sizeof(Interface);
  Interface.Header.Version = MTK_BUTTONS_POWER_KEY_INTERFACE_VERSION;
  Interface.Header.Context = D;
  Interface.Header.InterfaceReference = PowerKeyReference;
  Interface.Header.InterfaceDereference = PowerKeyDereference;
  Interface.DrainCapturedPowerKey = ButtonsDrainCapturedPowerKey;
  WDF_QUERY_INTERFACE_CONFIG_INIT(&Config, (PINTERFACE)&Interface, &QueryGuid, NULL);
  Status = WdfDeviceAddQueryInterface(D->Device, &Config);
  if (!NT_SUCCESS(Status)) return Status;
  return WdfDeviceCreateDeviceInterface(D->Device, &DeviceGuid, NULL);
}

static NTSTATUS HeadsetExpose(BUTTONS_DEVICE *D) {
  static const GUID DeviceGuid = MTK_HEADSET_KEYS_DEVICE_GUID;
  static const GUID QueryGuid = MTK_HEADSET_KEYS_QUERY_GUID;
  MTK_HEADSET_KEYS_INTERFACE I = {0};
  WDF_QUERY_INTERFACE_CONFIG Config;
  NTSTATUS Status;
  I.Header.Size = sizeof(I);
  I.Header.Version = MTK_HEADSET_KEYS_VERSION;
  I.Header.Context = D;
  I.Header.InterfaceReference = HeadsetReference;
  I.Header.InterfaceDereference = HeadsetDereference;
  I.Begin = HeadsetBegin;
  I.Report = HeadsetReport;
  I.End = HeadsetEnd;
  I.ReadMillivolts = HeadsetReadMillivolts;
  WDF_QUERY_INTERFACE_CONFIG_INIT(&Config, (PINTERFACE)&I, &QueryGuid, NULL);
  Status = WdfDeviceAddQueryInterface(D->Device, &Config);
  if (!NT_SUCCESS(Status)) return Status;
  return WdfDeviceCreateDeviceInterface(D->Device, &DeviceGuid, NULL);
}

static NTSTATUS HeadsetRouteExpose(BUTTONS_DEVICE *D) {
  static const GUID DeviceGuid=MTK_HEADSET_ROUTE_DEVICE_GUID;
  static const GUID QueryGuid=MTK_HEADSET_ROUTE_QUERY_GUID;
  static const GUID NotifyQueryGuid=MTK_HEADSET_ROUTE_NOTIFY_QUERY_GUID;
  MTK_HEADSET_ROUTE_INTERFACE I={0};
  MTK_HEADSET_ROUTE_NOTIFY_INTERFACE Notify={0};
  WDF_QUERY_INTERFACE_CONFIG Config;
  NTSTATUS Status;
  I.Header.Size=sizeof(I);
  I.Header.Version=MTK_HEADSET_ROUTE_VERSION;
  I.Header.Context=D;
  I.Header.InterfaceReference=HeadsetReference;
  I.Header.InterfaceDereference=HeadsetDereference;
  I.Query=HeadsetRouteQuery;
  WDF_QUERY_INTERFACE_CONFIG_INIT(&Config,(PINTERFACE)&I,&QueryGuid,NULL);
  Status=WdfDeviceAddQueryInterface(D->Device,&Config);
  if (!NT_SUCCESS(Status)) return Status;
  Status=WdfDeviceCreateDeviceInterface(D->Device,&DeviceGuid,NULL);
  if (!NT_SUCCESS(Status)) return Status;
  Notify.Header.Size=sizeof(Notify);
  Notify.Header.Version=MTK_HEADSET_ROUTE_NOTIFY_VERSION;
  Notify.Header.Context=D;
  Notify.Header.InterfaceReference=HeadsetReference;
  Notify.Header.InterfaceDereference=HeadsetDereference;
  Notify.Subscribe=HeadsetRouteSubscribe;
  Notify.Unsubscribe=HeadsetRouteUnsubscribe;
  WDF_QUERY_INTERFACE_CONFIG_INIT(&Config,(PINTERFACE)&Notify,&NotifyQueryGuid,NULL);
  return WdfDeviceAddQueryInterface(D->Device,&Config);
}

NTSTATUS ButtonsDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT Init) {
    T70_TRACE_ENTRY();
  WDFDEVICE Device;
  BUTTONS_DEVICE *D;
  WDF_OBJECT_ATTRIBUTES Attributes;
  WDF_PNPPOWER_EVENT_CALLBACKS Pnp;
  WDF_WORKITEM_CONFIG WorkConfig;
  WDF_TIMER_CONFIG TimerConfig;
  NTSTATUS Status;
  UNREFERENCED_PARAMETER(Driver);

  WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&Pnp);
  Pnp.EvtDeviceSelfManagedIoInit = PmicClientIoInit;
  Pnp.EvtDeviceSelfManagedIoCleanup = PmicClientIoCleanup;
  Pnp.EvtDevicePrepareHardware = ButtonsPrepareHardware;
  Pnp.EvtDeviceReleaseHardware = ButtonsReleaseHardware;
  Pnp.EvtDeviceD0Entry = ButtonsD0Entry;
  Pnp.EvtDeviceD0Exit = ButtonsD0Exit;
  WdfDeviceInitSetPnpPowerEventCallbacks(Init, &Pnp);

  WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attributes, BUTTONS_DEVICE);
  Attributes.SynchronizationScope = WdfSynchronizationScopeNone;
  Status = WdfDeviceCreate(&Init, &Attributes, &Device);
  if (!NT_SUCCESS(Status)) return (NTSTATUS)T70_TRACE_RESULT(Status);
  D = ButtonsContext(Device);
  D->Device = Device;
  if (MtkButtonsCoreInitialize(&D->Core) != MtkButtonsCoreSuccess) {
    return (NTSTATUS)T70_TRACE_RESULT(STATUS_DEVICE_CONFIGURATION_ERROR);
  }
  D->Diag.MsSinceD0 = MTK_BUTTONS_DIAG_NO_TIME;
  D->Diag.InterruptInfo = MTK_BUTTONS_DIAG_NO_TIME;
  ButtonsDiagStage(D, MtkButtonsStageDeviceAdd);

  WDF_OBJECT_ATTRIBUTES_INIT(&Attributes);
  Attributes.ParentObject = Device;
  Status = WdfWaitLockCreate(&Attributes, &D->Lock);
  if (!NT_SUCCESS(Status)) return (NTSTATUS)T70_TRACE_RESULT(Status);

  WDF_OBJECT_ATTRIBUTES_INIT(&Attributes);
  Attributes.ParentObject = Device;
  Status = WdfIoTargetCreate(Device, &Attributes, &D->Target);
  if (!NT_SUCCESS(Status)) return (NTSTATUS)T70_TRACE_RESULT(Status);

  WDF_WORKITEM_CONFIG_INIT(&WorkConfig, ButtonsWork);
  WorkConfig.AutomaticSerialization = FALSE;
  WDF_OBJECT_ATTRIBUTES_INIT(&Attributes);
  Attributes.ParentObject = Device;
  Status = WdfWorkItemCreate(&WorkConfig, &Attributes, &D->Work);
  if (!NT_SUCCESS(Status)) return (NTSTATUS)T70_TRACE_RESULT(Status);

  WDF_WORKITEM_CONFIG_INIT(&WorkConfig, ButtonsDiagWork);
  WorkConfig.AutomaticSerialization = FALSE;
  WDF_OBJECT_ATTRIBUTES_INIT(&Attributes);
  Attributes.ParentObject = Device;
  Status = WdfWorkItemCreate(&WorkConfig, &Attributes, &D->DiagWork);
  if (!NT_SUCCESS(Status)) return (NTSTATUS)T70_TRACE_RESULT(Status);

  WDF_TIMER_CONFIG_INIT_PERIODIC(&TimerConfig, ButtonsTimer, BUTTONS_POLL_MS);
  TimerConfig.AutomaticSerialization = FALSE;
  TimerConfig.TolerableDelay = TolerableDelayUnlimited;
  WDF_OBJECT_ATTRIBUTES_INIT(&Attributes);
  Attributes.ParentObject = Device;
  Status = WdfTimerCreate(&TimerConfig, &Attributes, &D->Timer);
  if (!NT_SUCCESS(Status)) return (NTSTATUS)T70_TRACE_RESULT(Status);

  WDF_TIMER_CONFIG_INIT_PERIODIC(&TimerConfig, ButtonsTimer, BUTTONS_IDLE_MS);
  TimerConfig.AutomaticSerialization = FALSE;
  TimerConfig.TolerableDelay = TolerableDelayUnlimited;
  /* If the optional idle timer cannot be created, the existing timer works. */
  (void)WdfTimerCreate(&TimerConfig, &Attributes, &D->IdleTimer);

  WDF_TIMER_CONFIG_INIT_PERIODIC(&TimerConfig, ButtonsTimer, BUTTONS_KEY_RETRY_MS);
  TimerConfig.AutomaticSerialization = FALSE;
  Status = WdfTimerCreate(&TimerConfig, &Attributes, &D->KeyTimer);
  if (!NT_SUCCESS(Status)) return (NTSTATUS)T70_TRACE_RESULT(Status);

  /* Keep the keypad available if a companion interface cannot be published. */
  (void)ButtonsPowerKeyExpose(D);

  /* The physical keypad remains usable without the optional provider. */
  (void)HeadsetExpose(D);
  (void)HeadsetRouteExpose(D);
  /* A record exists even if the device is never started. */
  WdfWaitLockAcquire(D->Lock, NULL);
  ButtonsDiagWrite(D, MtkButtonsDiagDeviceAdd);
  WdfWaitLockRelease(D->Lock);
  return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

NTSTATUS DriverEntry(PDRIVER_OBJECT Driver, PUNICODE_STRING RegistryPath) {
    T70_TRACE_ENTRY();
  WDF_DRIVER_CONFIG Config;
  WDF_DRIVER_CONFIG_INIT(&Config, ButtonsDeviceAdd);
  return (NTSTATUS)T70_TRACE_RESULT(WdfDriverCreate(Driver, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES,
                         &Config, WDF_NO_HANDLE));
}

#undef T70_TRACE_FAILURES_ONLY
#undef T70_TRACE_DRIVER
