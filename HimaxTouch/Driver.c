// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <ntddk.h>
#define T70_TRACE_DRIVER "HimaxTouch"
#include "../Tools/T70DriverTrace.h"
#include <wdf.h>
#include <reshub.h>
#include <spb.h>
#include <vhf.h>
#include <wdfregistry.h>
#include <acpiioct.h>
#include <Library/HimaxCore.h>
#include "InputReport.h"
#include "ReportDescriptor.h"

#define EVENT_BYTES HM_EVENT_BYTES /* finger report + pen block */
#define HM_FRAME_QUEUE_DEPTH 4
#define HM_PEN_QUEUE_DEPTH 8
#define HM_FAILURE_LIMIT 3
#define HM_RESUME_BOARD_READY 1UL
#define HM_RESUME_SEQUENCE_MASK 0x00ffffffUL
#define HM_FW_STYLUS_ENABLE 0x1000059cU
#define HM_FW_STYLUS_FORMAT 0x100005fcU
#define HM_PEN_RETRY_INTERVAL_100NS 10000000ULL
#define HM_PEN_RETRY_BUDGET_100NS 200000ULL

typedef enum {
  HmPenModeUnverified,
  HmPenModeTouchOnly,
  HmPenModeFormat2,
  HmPenModeRetry
} HM_PEN_MODE;

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD HmDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE HmPrepare;
EVT_WDF_DEVICE_RELEASE_HARDWARE HmRelease;
EVT_WDF_DEVICE_D0_ENTRY HmD0Entry;
EVT_WDF_DEVICE_D0_EXIT HmD0Exit;
EVT_WDF_WORKITEM HmReadWork;
EVT_WDF_OBJECT_CONTEXT_CLEANUP HmCleanup;
EVT_WDF_INTERRUPT_ISR HmInterruptIsr;
EVT_WDF_INTERRUPT_ENABLE HmInterruptEnable;
EVT_WDF_INTERRUPT_DISABLE HmInterruptDisable;
EVT_VHF_READY_FOR_NEXT_READ_REPORT HmVhfReady;
EVT_VHF_ASYNC_OPERATION HmGetFeature;

/* Diagnostic record: REG_BINARY value HmDiag under the HimaxTouch service key
 * (RTL_REGISTRY_SERVICES). Every field up to 0x94 is a little-endian 32-bit
 * value:
 *   0x00 Version (2)            0x04 Size (160)           0x08 Writes
 *   0x0c D0Entries              0x10 D0Exits              0x14 D0StepStatus
 *   0x18 D0Step                 0x1c LastEnterStatus      0x20 InterruptEnables
 *   0x24 EnableDrainFrames      0x28 D0SnapshotFrames     0x2c IsrCalls
 *   0x30 FramesOk               0x34 FramesEmpty          0x38 FramesChecksum
 *   0x3c FramesUnsupported      0x40 FramesInvalid        0x44 BusFailures
 *   0x48 VhfReadyCallbacks      0x4c ReportsSubmitted     0x50 SubmitFailures
 *   0x54 LastSubmitStatus       0x58 InterruptFaulted     0x5c InterruptDisabled
 *   0x60 PenTails               0x64 PenTailsZero         0x68 PenTailsChecksum
 *   0x6c PenPresent             0x70 PenTipDown           0x74 PenIdFrames
 *   0x78 PenIdMatches           0x7c PenIdMismatches      0x80 PenReportsSubmitted
 *   0x84 PenDropped             0x88 PenLastBattery       0x8c FramesWholeChecksum
 *   0x90 PenInRange             0x94 LastTail (12 bytes)
 * D0Step is the last D0 entry's outcome (HM_D0_STEP_*); D0StepStatus is the
 * status of that step (the ACPI evaluation status for steps 3 and 4).
 * LastEnterStatus is the HM_STATUS of the last HmEnter in that entry, or
 * 0xffffffff when the entry stopped before HmEnter. The Frames and BusFailures
 * counters classify the finger reports of the reads done by the ISR;
 * FramesWholeChecksum counts the accepted ones whose own 56-byte sum fails
 * and which pass only the 68-byte sum. InterruptFaulted and InterruptDisabled
 * are the current state flags. The Pen counters classify the pen blocks of
 * the same reads (decoded, all zero, failed 68-byte sum) and the decoded
 * ones (pen in range, tip down, ID frame). PenIdMatches and PenIdMismatches
 * count completed pen ID checks, PenReportsSubmitted the accepted report 3
 * submissions, PenDropped the samples lost to a full pen queue. PenLastBattery
 * is 0x100 plus the battery byte of the last in-range sample without the ID
 * flag, 0 if none yet. PenInRange is the pen state last reported to the host.
 * LastTail holds the raw bytes of the last pen block that was not all zero.
 * The record is written only at PASSIVE_LEVEL: at the end of every D0 entry,
 * at D0 exit, at interrupt enable, from the passive ISR when IsrCalls reaches
 * a power of two, and from the read work item when ReportsSubmitted reaches a
 * power of two. The VHF ready callback only counts. */
#define HM_DIAG_VERSION 2UL
#define HM_D0_STEP_RESOURCES 1L      /* SPB target, interrupt or bus settings missing */
#define HM_D0_STEP_ACTIVE 2L         /* already active */
#define HM_D0_STEP_FIRMWARE_READY 3L /* HMXR evaluation or value */
#define HM_D0_STEP_RESUME_READY 4L   /* HMRD evaluation or echo */
#define HM_D0_STEP_ENTER 5L          /* HmEnter failed */
#define HM_D0_STEP_DONE 0xffL
#pragma pack(push,1)
typedef struct {
  ULONG Version,Size,Writes,D0Entries,D0Exits;
  LONG D0StepStatus;
  ULONG D0Step,LastEnterStatus,InterruptEnables,EnableDrainFrames,D0SnapshotFrames;
  ULONG IsrCalls,FramesOk,FramesEmpty,FramesChecksum,FramesUnsupported,FramesInvalid,BusFailures;
  ULONG VhfReadyCallbacks,ReportsSubmitted,SubmitFailures;
  LONG LastSubmitStatus;
  ULONG InterruptFaulted,InterruptDisabled;
  ULONG PenTails,PenTailsZero,PenTailsChecksum,PenPresent,PenTipDown,PenIdFrames;
  ULONG PenIdMatches,PenIdMismatches,PenReportsSubmitted,PenDropped,PenLastBattery;
  ULONG FramesWholeChecksum,PenInRange;
  UCHAR LastTail[HM_PEN_BYTES];
} HM_DIAG_RECORD;
#pragma pack(pop)
C_ASSERT(sizeof(HM_DIAG_RECORD)==160);
C_ASSERT(FIELD_OFFSET(HM_DIAG_RECORD,PenTails)==0x60);
C_ASSERT(FIELD_OFFSET(HM_DIAG_RECORD,LastTail)==0x94);
typedef struct {
  volatile LONG Writes,D0Entries,D0Exits,D0StepStatus,D0Step,LastEnterStatus;
  volatile LONG InterruptEnables,EnableDrainFrames,D0SnapshotFrames;
  volatile LONG IsrCalls,FramesOk,FramesEmpty,FramesChecksum,FramesUnsupported,FramesInvalid,BusFailures;
  volatile LONG VhfReadyCallbacks,ReportsSubmitted,SubmitFailures,LastSubmitStatus;
  volatile LONG PenTails,PenTailsZero,PenTailsChecksum,PenPresent,PenTipDown,PenIdFrames;
  volatile LONG PenReportsSubmitted,PenDropped,PenLastBattery,FramesWholeChecksum;
  UCHAR LastTail[HM_PEN_BYTES];
} HM_DIAG;

typedef struct {
  WDFDEVICE Device;
  WDFIOTARGET Spb;
  WDFINTERRUPT Interrupt;
  WDFWORKITEM Work;
  VHFHANDLE Vhf;
  ULONG ConnectionIdLow,ConnectionIdHigh,Speed;
  HM_ORIENTATION Orientation;
  HM_PEN_MODE PenMode;
  ULONGLONG PenModeRetryAfter;
  USHORT Address;
  BOOLEAN InitialEntryCompleted;
  ULONG D0Sequence;
  volatile LONG Active,ReadyValidated,InterruptFaulted,InterruptDisabled,WorkQueued,VhfReady;
  volatile LONG FailureCount,PacketErrorCount,FailureEpoch,ReleasePending,HasPendingFrame;
  volatile LONG PenLeavePending,HasPendingPen,PenErrorCount;
  KSPIN_LOCK FrameLock;
  HM_FRAME Frames[HM_FRAME_QUEUE_DEPTH]; UCHAR FrameHead,FrameCount;
  HM_FRAME PendingFrame;
  HM_HID_STATE HidState;
  /* Pen samples for report 3, under FrameLock. PenQueuedInRange is whether
   * the last queued sample had the pen in range. PendingPen and PenState
   * belong to the work item (and to D0 exit once it is flushed). */
  HM_PEN Pens[HM_PEN_QUEUE_DEPTH]; UCHAR PenHead,PenCount,PenQueuedInRange;
  HM_PEN PendingPen;
  HM_PEN_STATE PenState;
  HM_IO HimaxIo;
  HM_DIAG Diag;
  HM_HID_REPORT Report;
  HID_XFER_PACKET Transfer;
  HM_HID_PEN_REPORT PenReport;
  HID_XFER_PACKET PenTransfer;
} DEVICE_CONTEXT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DEVICE_CONTEXT,DeviceContext)

static BOOLEAN HmPowerOfTwo(LONG Value) {
  return Value>0 && !(Value&(Value-1));
}

/* Skips the write above PASSIVE_LEVEL; callers may be anywhere. */
static VOID HmDiagWrite(DEVICE_CONTEXT *D) {
  HM_DIAG_RECORD R; const HM_DIAG *G=&D->Diag;
  if (KeGetCurrentIrql()!=PASSIVE_LEVEL) return;
  R.Version=HM_DIAG_VERSION; R.Size=sizeof(R);
  R.Writes=(ULONG)InterlockedIncrement(&D->Diag.Writes);
  R.D0Entries=(ULONG)G->D0Entries; R.D0Exits=(ULONG)G->D0Exits;
  R.D0StepStatus=G->D0StepStatus; R.D0Step=(ULONG)G->D0Step;
  R.LastEnterStatus=(ULONG)G->LastEnterStatus;
  R.InterruptEnables=(ULONG)G->InterruptEnables;
  R.EnableDrainFrames=(ULONG)G->EnableDrainFrames;
  R.D0SnapshotFrames=(ULONG)G->D0SnapshotFrames;
  R.IsrCalls=(ULONG)G->IsrCalls; R.FramesOk=(ULONG)G->FramesOk;
  R.FramesEmpty=(ULONG)G->FramesEmpty; R.FramesChecksum=(ULONG)G->FramesChecksum;
  R.FramesUnsupported=(ULONG)G->FramesUnsupported; R.FramesInvalid=(ULONG)G->FramesInvalid;
  R.BusFailures=(ULONG)G->BusFailures; R.VhfReadyCallbacks=(ULONG)G->VhfReadyCallbacks;
  R.ReportsSubmitted=(ULONG)G->ReportsSubmitted; R.SubmitFailures=(ULONG)G->SubmitFailures;
  R.LastSubmitStatus=G->LastSubmitStatus;
  R.InterruptFaulted=(ULONG)InterlockedCompareExchange(&D->InterruptFaulted,0,0);
  R.InterruptDisabled=(ULONG)InterlockedCompareExchange(&D->InterruptDisabled,0,0);
  R.PenTails=(ULONG)G->PenTails; R.PenTailsZero=(ULONG)G->PenTailsZero;
  R.PenTailsChecksum=(ULONG)G->PenTailsChecksum; R.PenPresent=(ULONG)G->PenPresent;
  R.PenTipDown=(ULONG)G->PenTipDown; R.PenIdFrames=(ULONG)G->PenIdFrames;
  R.PenIdMatches=D->PenState.IdMatches; R.PenIdMismatches=D->PenState.IdMismatches;
  R.PenReportsSubmitted=(ULONG)G->PenReportsSubmitted; R.PenDropped=(ULONG)G->PenDropped;
  R.PenLastBattery=(ULONG)G->PenLastBattery; R.FramesWholeChecksum=(ULONG)G->FramesWholeChecksum;
  R.PenInRange=D->PenState.InRange;
  RtlCopyMemory(R.LastTail,G->LastTail,sizeof(R.LastTail));
  (VOID)RtlWriteRegistryValue(RTL_REGISTRY_SERVICES,L"HimaxTouch",L"HmDiag",REG_BINARY,&R,sizeof(R));
}

static VOID HmDiagCountFrame(DEVICE_CONTEXT *D,HM_STATUS S) {
  switch (S) {
    case HmOk: InterlockedIncrement(&D->Diag.FramesOk); break;
    case HmEmpty: InterlockedIncrement(&D->Diag.FramesEmpty); break;
    case HmChecksum: InterlockedIncrement(&D->Diag.FramesChecksum); break;
    case HmUnsupported: InterlockedIncrement(&D->Diag.FramesUnsupported); break;
    case HmInvalid: InterlockedIncrement(&D->Diag.FramesInvalid); break;
    default: InterlockedIncrement(&D->Diag.BusFailures); break;
  }
}

static void HmReportDescriptorFor(HM_ORIENTATION Orientation,
                                  const UCHAR **Descriptor,USHORT *Length) {
  if (Orientation==HmOrientationPortrait) {
    *Descriptor=HmReportDescriptorPortrait;
    *Length=(USHORT)sizeof(HmReportDescriptorPortrait);
  } else {
    *Descriptor=HmReportDescriptorLandscape;
    *Length=(USHORT)sizeof(HmReportDescriptorLandscape);
  }
}

static BOOLEAN HmIsActive(DEVICE_CONTEXT *D) {
  return InterlockedCompareExchange(&D->Active,0,0)!=0 &&
         InterlockedCompareExchange(&D->ReadyValidated,0,0)!=0;
}

static BOOLEAN HmQueueHasFrames(DEVICE_CONTEXT *D) {
  KIRQL OldIrql; BOOLEAN Has;
  KeAcquireSpinLock(&D->FrameLock,&OldIrql); Has=D->FrameCount!=0||D->PenCount!=0;
  KeReleaseSpinLock(&D->FrameLock,OldIrql); return Has;
}

static void HmQueueWork(DEVICE_CONTEXT *D) {
  if (HmIsActive(D) && InterlockedCompareExchange(&D->WorkQueued,1,0)==0)
    WdfWorkItemEnqueue(D->Work);
}

static void HmClearFrames(DEVICE_CONTEXT *D);

static void HmRecordFailure(DEVICE_CONTEXT *D) {
  if (InterlockedIncrement(&D->FailureCount)>=HM_FAILURE_LIMIT) {
    KIRQL OldIrql; LONG Epoch;
    InterlockedExchange(&D->InterruptFaulted,1);
    KeAcquireSpinLock(&D->FrameLock,&OldIrql);
    Epoch=InterlockedIncrement(&D->FailureEpoch);
    if (!Epoch) Epoch=InterlockedIncrement(&D->FailureEpoch);
    InterlockedExchange(&D->ReleasePending,Epoch);
    InterlockedExchange(&D->HasPendingFrame,0);
    D->FrameHead=0; D->FrameCount=0;
    KeReleaseSpinLock(&D->FrameLock,OldIrql);
  }
}

static void HmQueueFrame(DEVICE_CONTEXT *D,const HM_FRAME *Frame) {
  KIRQL OldIrql; UCHAR Tail;
  KeAcquireSpinLock(&D->FrameLock,&OldIrql);
  if (D->FrameCount==HM_FRAME_QUEUE_DEPTH) {
    /* Resynchronize after dropping history: emit all-up before this latest frame. */
    LONG Epoch=InterlockedIncrement(&D->FailureEpoch);
    if (!Epoch) Epoch=InterlockedIncrement(&D->FailureEpoch);
    D->FrameHead=0; D->FrameCount=0;
    InterlockedExchange(&D->HasPendingFrame,0);
    InterlockedExchange(&D->ReleasePending,Epoch);
  }
  Tail=(UCHAR)((D->FrameHead+D->FrameCount)%HM_FRAME_QUEUE_DEPTH);
  D->Frames[Tail]=*Frame; D->FrameCount++;
  KeReleaseSpinLock(&D->FrameLock,OldIrql);
}

static BOOLEAN HmDequeueFrame(DEVICE_CONTEXT *D,HM_FRAME *Frame) {
  KIRQL OldIrql; BOOLEAN Found=FALSE;
  KeAcquireSpinLock(&D->FrameLock,&OldIrql);
  if (D->FrameCount) {
    *Frame=D->Frames[D->FrameHead];
    D->FrameHead=(UCHAR)((D->FrameHead+1)%HM_FRAME_QUEUE_DEPTH); D->FrameCount--; Found=TRUE;
  }
  KeReleaseSpinLock(&D->FrameLock,OldIrql); return Found;
}

static void HmClearFrames(DEVICE_CONTEXT *D) {
  KIRQL OldIrql;
  KeAcquireSpinLock(&D->FrameLock,&OldIrql);
  D->FrameHead=0; D->FrameCount=0;
  KeReleaseSpinLock(&D->FrameLock,OldIrql);
}

/* FrameLock held. Prefer an older move followed by the same button state.
 * Dropping the only leave would join strokes and carry a serial number into
 * a new pen session. At saturation sacrifice a contact before its release. */
static void HmMakePenRoom(DEVICE_CONTEXT *D,const HM_PEN *Incoming) {
  unsigned Drop=0,Best=4;
  for (unsigned I=0;I<HM_PEN_QUEUE_DEPTH;I++) {
    const HM_PEN *P=&D->Pens[(D->PenHead+I)%HM_PEN_QUEUE_DEPTH];
    const HM_PEN *Next=I+1==HM_PEN_QUEUE_DEPTH?Incoming:
      &D->Pens[(D->PenHead+I+1)%HM_PEN_QUEUE_DEPTH];
    unsigned Rank;
    if (!P->Present) Rank=Next->Present?4:0;
    else if (Next->Present && P->Hover==Next->Hover &&
             P->Barrel==Next->Barrel && P->Barrel2==Next->Barrel2)
      Rank=P->IdFrame?1:0;
    else Rank=P->Hover?3:2;
    if (Rank<Best) { Drop=I; Best=Rank; }
    if (!Best) break;
  }
  /* Shift only the prefix. The newest sample always takes the tail. */
  for (unsigned I=Drop;I;I--)
    D->Pens[(D->PenHead+I)%HM_PEN_QUEUE_DEPTH]=D->Pens[(D->PenHead+I-1)%HM_PEN_QUEUE_DEPTH];
  D->PenHead=(UCHAR)((D->PenHead+1)%HM_PEN_QUEUE_DEPTH);
  D->PenCount--;
  InterlockedIncrement(&D->Diag.PenDropped);
}

/* An absent pen is queued once after a sample in range, so finger
 * traffic without a pen adds nothing. */
static BOOLEAN HmQueuePen(DEVICE_CONTEXT *D,const HM_PEN *Pen) {
  KIRQL OldIrql; HM_PEN Sample={0}; BOOLEAN Queued=FALSE;
  if (Pen && Pen->Present) Sample=*Pen;
  KeAcquireSpinLock(&D->FrameLock,&OldIrql);
  if (Sample.Present || D->PenQueuedInRange) {
    if (D->PenCount==HM_PEN_QUEUE_DEPTH) HmMakePenRoom(D,&Sample);
    D->Pens[(D->PenHead+D->PenCount)%HM_PEN_QUEUE_DEPTH]=Sample; D->PenCount++;
    D->PenQueuedInRange=Sample.Present; Queued=TRUE;
  }
  KeReleaseSpinLock(&D->FrameLock,OldIrql);
  return Queued;
}

static BOOLEAN HmDequeuePen(DEVICE_CONTEXT *D,HM_PEN *Pen) {
  KIRQL OldIrql; BOOLEAN Found=FALSE;
  KeAcquireSpinLock(&D->FrameLock,&OldIrql);
  if (D->PenCount) {
    *Pen=D->Pens[D->PenHead];
    D->PenHead=(UCHAR)((D->PenHead+1)%HM_PEN_QUEUE_DEPTH); D->PenCount--; Found=TRUE;
  }
  KeReleaseSpinLock(&D->FrameLock,OldIrql); return Found;
}

/* Drops queued samples; the work item then reports the pen out of range if
 * the host last saw it in range. */
static void HmClearPen(DEVICE_CONTEXT *D,BOOLEAN Leave) {
  KIRQL OldIrql;
  KeAcquireSpinLock(&D->FrameLock,&OldIrql);
  D->PenHead=0; D->PenCount=0; D->PenQueuedInRange=0;
  KeReleaseSpinLock(&D->FrameLock,OldIrql);
  InterlockedExchange(&D->HasPendingPen,0);
  InterlockedExchange(&D->PenLeavePending,Leave?1:0);
}

/* One pen block of a successful bus read. An all-zero block means no pen.
 * A block failing the 68-byte sum carries nothing, but repeated failures
 * take the pen out of range so a lost pen cannot stay in range (Windows
 * ignores touch near an in-range pen). */
static void HmHandlePen(DEVICE_CONTEXT *D,HM_STATUS PenStatus,const HM_PEN *Pen) {
  BOOLEAN Queued=FALSE;
  if (PenStatus==HmOk) {
    InterlockedExchange(&D->PenErrorCount,0);
    InterlockedIncrement(&D->Diag.PenTails);
    if (Pen->Present) {
      InterlockedIncrement(&D->Diag.PenPresent);
      if (!Pen->Hover) InterlockedIncrement(&D->Diag.PenTipDown);
      if (Pen->IdFrame) InterlockedIncrement(&D->Diag.PenIdFrames);
      else InterlockedExchange(&D->Diag.PenLastBattery,(LONG)(0x100U|Pen->Data[0]));
    }
    Queued=HmQueuePen(D,Pen);
  } else if (PenStatus==HmEmpty) {
    InterlockedExchange(&D->PenErrorCount,0);
    InterlockedIncrement(&D->Diag.PenTailsZero);
    Queued=HmQueuePen(D,NULL);
  } else if (PenStatus==HmChecksum) {
    InterlockedIncrement(&D->Diag.PenTailsChecksum);
    if (InterlockedIncrement(&D->PenErrorCount)>=HM_FAILURE_LIMIT) {
      InterlockedExchange(&D->PenErrorCount,0); Queued=HmQueuePen(D,NULL);
    }
  }
  if (Queued) HmQueueWork(D);
}

static LONG HmRequestRelease(DEVICE_CONTEXT *D) {
  KIRQL OldIrql; LONG Epoch;
  KeAcquireSpinLock(&D->FrameLock,&OldIrql);
  Epoch=InterlockedIncrement(&D->FailureEpoch);
  if (!Epoch) Epoch=InterlockedIncrement(&D->FailureEpoch);
  InterlockedExchange(&D->ReleasePending,Epoch);
  KeReleaseSpinLock(&D->FrameLock,OldIrql);
  return Epoch;
}

static VOID CopyAcpiIntegerBytes(PVOID Destination,const __unaligned UCHAR *Source,ULONG Bytes) {
  UCHAR *Output=(UCHAR *)Destination;
  ULONG Index;
  for (Index=0;Index<Bytes;Index++) Output[Index]=Source[Index];
}
static BOOLEAN HmFirmwareInteger32(PACPI_METHOD_ARGUMENT Argument,PULONG Value) {
  ULONGLONG Wide;
  if (!Argument || !Value || Argument->Type!=ACPI_METHOD_ARGUMENT_INTEGER) return FALSE;
  if (Argument->DataLength==sizeof(ULONG)) {
    CopyAcpiIntegerBytes(Value,Argument->Data,sizeof(*Value)); return TRUE;
  }
  if (Argument->DataLength!=sizeof(ULONGLONG)) return FALSE;
  CopyAcpiIntegerBytes(&Wide,Argument->Data,sizeof(Wide));
  if (Wide>MAXULONG) return FALSE;
  *Value=(ULONG)Wide; return TRUE;
}

static NTSTATUS HmFirmwareReady(DEVICE_CONTEXT *D) {
  ACPI_EVAL_INPUT_BUFFER In={0};
  UCHAR Storage[sizeof(ACPI_EVAL_OUTPUT_BUFFER)+sizeof(ULONGLONG)]={0};
  PACPI_EVAL_OUTPUT_BUFFER Out=(PACPI_EVAL_OUTPUT_BUFFER)Storage;
  WDF_MEMORY_DESCRIPTOR Input,Output; WDF_REQUEST_SEND_OPTIONS Options;
  ULONG_PTR Returned=0; ULONG Value; NTSTATUS S;
  In.Signature=ACPI_EVAL_INPUT_BUFFER_SIGNATURE; RtlCopyMemory(In.MethodName,"HMXR",4);
  WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&Input,&In,sizeof(In));
  WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&Output,Storage,sizeof(Storage));
  WDF_REQUEST_SEND_OPTIONS_INIT(&Options,WDF_REQUEST_SEND_OPTION_TIMEOUT);
  WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&Options,WDF_REL_TIMEOUT_IN_SEC(1));
  S=WdfIoTargetSendIoctlSynchronously(WdfDeviceGetIoTarget(D->Device),NULL,
       IOCTL_ACPI_EVAL_METHOD,&Input,&Output,&Options,&Returned);
  if (!NT_SUCCESS(S)) return S;
  if (Returned<sizeof(ACPI_EVAL_OUTPUT_BUFFER) || Returned>sizeof(Storage) ||
      Out->Signature!=ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE || Out->Count!=1 ||
      Out->Length>Returned || Out->Length<sizeof(ACPI_EVAL_OUTPUT_BUFFER) ||
      Out->Length<FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER,Argument[0].Data)+Out->Argument[0].DataLength ||
      Returned<FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER,Argument[0].Data)+Out->Argument[0].DataLength ||
      !HmFirmwareInteger32(&Out->Argument[0],&Value) || Value!=1)
    return STATUS_DEVICE_NOT_READY;
  return STATUS_SUCCESS;
}

/* HMRD samples the retained reset and IRQ pads for this D0 entry. */
static NTSTATUS HmResumeReady(DEVICE_CONTEXT *D) {
  ACPI_EVAL_INPUT_BUFFER_SIMPLE_INTEGER In={0};
  UCHAR Storage[sizeof(ACPI_EVAL_OUTPUT_BUFFER)+sizeof(ULONGLONG)]={0};
  PACPI_EVAL_OUTPUT_BUFFER Out=(PACPI_EVAL_OUTPUT_BUFFER)Storage;
  WDF_MEMORY_DESCRIPTOR Input,Output; WDF_REQUEST_SEND_OPTIONS Options;
  ULONG_PTR Returned=0; ULONG Sequence,Value; ULONGLONG Expected; NTSTATUS S;
  Sequence=(D->D0Sequence+1)&HM_RESUME_SEQUENCE_MASK;
  if (!Sequence) Sequence=1;
  D->D0Sequence=Sequence;
  In.Signature=ACPI_EVAL_INPUT_BUFFER_SIMPLE_INTEGER_SIGNATURE;
  RtlCopyMemory(In.MethodName,"HMRD",4); In.IntegerArgument=Sequence;
  WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&Input,&In,sizeof(In));
  WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&Output,Storage,sizeof(Storage));
  WDF_REQUEST_SEND_OPTIONS_INIT(&Options,WDF_REQUEST_SEND_OPTION_TIMEOUT);
  WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&Options,WDF_REL_TIMEOUT_IN_SEC(1));
  S=WdfIoTargetSendIoctlSynchronously(WdfDeviceGetIoTarget(D->Device),NULL,
       IOCTL_ACPI_EVAL_METHOD,&Input,&Output,&Options,&Returned);
  if (!NT_SUCCESS(S)) return S;
  if (Returned<sizeof(ACPI_EVAL_OUTPUT_BUFFER) || Returned>sizeof(Storage) ||
      Out->Signature!=ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE || Out->Count!=1 ||
      Out->Length>Returned || Out->Length<sizeof(ACPI_EVAL_OUTPUT_BUFFER) ||
      Out->Argument[0].Type!=ACPI_METHOD_ARGUMENT_INTEGER ||
      Out->Length<FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER,Argument[0].Data)+Out->Argument[0].DataLength ||
      Returned<FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER,Argument[0].Data)+Out->Argument[0].DataLength ||
      Out->Length<FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER,Argument[0].Data)+Out->Argument[0].DataLength ||
      Returned<FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER,Argument[0].Data)+Out->Argument[0].DataLength ||
      !HmFirmwareInteger32(&Out->Argument[0],&Value))
    return STATUS_DEVICE_NOT_READY;
  Expected=((ULONGLONG)Sequence<<8)|HM_RESUME_BOARD_READY;
  if ((ULONGLONG)Value!=Expected) return STATUS_DEVICE_NOT_READY;
  return STATUS_SUCCESS;
}

static void HmCloseSpb(DEVICE_CONTEXT *D) {
  if (D->Spb) {
    WdfIoTargetClose(D->Spb); WdfObjectDelete(D->Spb); D->Spb=NULL;
  }
}

static NTSTATUS HmOpenSpb(DEVICE_CONTEXT *D) {
  static const WCHAR Prefix[]=L"\\Device\\RESOURCE_HUB\\";
  static const WCHAR Hex[]=L"0123456789abcdef";
  WCHAR Buffer[64]; UNICODE_STRING Name; WDF_IO_TARGET_OPEN_PARAMS Open;
  WDF_OBJECT_ATTRIBUTES Attributes; NTSTATUS S; ULONGLONG Id;
  ULONG I,Position=(ULONG)(RTL_NUMBER_OF(Prefix)-1);
  BOOLEAN Opened=FALSE;
  if (Position+16+1>RTL_NUMBER_OF(Buffer)) return STATUS_BUFFER_TOO_SMALL;
  RtlCopyMemory(Buffer,Prefix,Position*sizeof(WCHAR));
  Id=((ULONGLONG)D->ConnectionIdHigh<<32)|D->ConnectionIdLow;
  for (I=0;I<16;I++) Buffer[Position+I]=Hex[(Id>>((15-I)*4))&0xf];
  Buffer[Position+16]=0; RtlInitUnicodeString(&Name,Buffer);
  WDF_OBJECT_ATTRIBUTES_INIT(&Attributes); Attributes.ParentObject=D->Device;
  S=WdfIoTargetCreate(D->Device,&Attributes,&D->Spb); if (!NT_SUCCESS(S)) return S;
  WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&Open,&Name,FILE_READ_DATA|FILE_WRITE_DATA);
  S=WdfIoTargetOpen(D->Spb,&Open); if (!NT_SUCCESS(S)) goto Failed;
  Opened=TRUE;
  /* The resource-hub path is reparsed to the MtkI2c SPB target. MtkI2c's
   * TargetConnect validates the ACPI connection descriptor during this open;
   * querying it again on the SPB target sends an unsupported IOCTL to SpbCx. */
  D->Address=0x48; D->Speed=400000;
  return STATUS_SUCCESS;
Failed:
  if (Opened) WdfIoTargetClose(D->Spb);
  WdfObjectDelete(D->Spb); D->Spb=NULL; return S;
}

/* Validate both resource lists before opening SPB or changing controller state. */
static NTSTATUS HmResources(WDFCMRESLIST Raw,WDFCMRESLIST Translated,
  ULONG *Low,ULONG *High,PCM_PARTIAL_RESOURCE_DESCRIPTOR *RawInterrupt,
  PCM_PARTIAL_RESOURCE_DESCRIPTOR *TranslatedInterrupt) {
  ULONG Pass,I,IdLow=0,IdHigh=0;
  if (!Raw || !Translated || !Low || !High || !RawInterrupt || !TranslatedInterrupt)
    return STATUS_DEVICE_CONFIGURATION_ERROR;
  *RawInterrupt=NULL; *TranslatedInterrupt=NULL;
  for (Pass=0;Pass<2;Pass++) {
    WDFCMRESLIST List=Pass?Translated:Raw;
    BOOLEAN Connection=FALSE; PCM_PARTIAL_RESOURCE_DESCRIPTOR Interrupt=NULL;
    if (WdfCmResourceListGetCount(List)!=2) return STATUS_DEVICE_CONFIGURATION_ERROR;
    for (I=0;I<2;I++) {
      PCM_PARTIAL_RESOURCE_DESCRIPTOR R=WdfCmResourceListGetDescriptor(List,I);
      if (!R) return STATUS_DEVICE_CONFIGURATION_ERROR;
      if (R->Type==CmResourceTypeConnection) {
        if (Connection || R->u.Connection.Class!=CM_RESOURCE_CONNECTION_CLASS_SERIAL ||
            R->u.Connection.Type!=CM_RESOURCE_CONNECTION_TYPE_SERIAL_I2C)
          return STATUS_DEVICE_CONFIGURATION_ERROR;
        if (!Pass) { IdLow=R->u.Connection.IdLowPart; IdHigh=R->u.Connection.IdHighPart; }
        else if (IdLow!=R->u.Connection.IdLowPart || IdHigh!=R->u.Connection.IdHighPart)
          return STATUS_DEVICE_CONFIGURATION_ERROR;
        Connection=TRUE;
      } else if (R->Type==CmResourceTypeInterrupt) {
        if (Interrupt) return STATUS_DEVICE_CONFIGURATION_ERROR;
        if (R->ShareDisposition!=CmResourceShareDeviceExclusive &&
            R->ShareDisposition!=CmResourceShareDriverExclusive)
          return STATUS_NOT_SUPPORTED;
        if (!(R->Flags&CM_RESOURCE_INTERRUPT_LATCHED) || (R->Flags&CM_RESOURCE_INTERRUPT_MESSAGE))
          return STATUS_NOT_SUPPORTED;
        Interrupt=R;
      } else return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if (!Connection || !Interrupt) return STATUS_DEVICE_CONFIGURATION_ERROR;
    if (Pass) *TranslatedInterrupt=Interrupt; else *RawInterrupt=Interrupt;
  }
  *Low=IdLow; *High=IdHigh;
  return STATUS_SUCCESS;
}

NTSTATUS HmPrepare(WDFDEVICE Device,WDFCMRESLIST Raw,WDFCMRESLIST Resources) {
    T70_TRACE_ENTRY();
  DEVICE_CONTEXT *D=DeviceContext(Device);
  PCM_PARTIAL_RESOURCE_DESCRIPTOR RawInterrupt=NULL,TranslatedInterrupt=NULL;
  ULONG Low,High; NTSTATUS S;
  if (D->Spb || D->Interrupt) return (NTSTATUS)T70_TRACE_RESULT(STATUS_INVALID_DEVICE_STATE);
  S=HmResources(Raw,Resources,&Low,&High,&RawInterrupt,&TranslatedInterrupt);
  if (!NT_SUCCESS(S)) return (NTSTATUS)T70_TRACE_RESULT(S);
  D->ConnectionIdLow=Low; D->ConnectionIdHigh=High;
  S=HmOpenSpb(D); if (!NT_SUCCESS(S)) return (NTSTATUS)T70_TRACE_RESULT(S);
  {
    WDF_INTERRUPT_CONFIG Config;
    WDF_INTERRUPT_CONFIG_INIT(&Config,HmInterruptIsr,NULL);
    Config.PassiveHandling=TRUE; Config.InterruptRaw=RawInterrupt;
    Config.InterruptTranslated=TranslatedInterrupt;
    Config.EvtInterruptEnable=HmInterruptEnable;
    Config.EvtInterruptDisable=HmInterruptDisable;
    /* Let WDF parent the interrupt to the device. An explicit parent
     * requires AutomaticSerialization, which this passive interrupt does
     * not use. WDF deletes the interrupt after HmRelease. */
    S=WdfInterruptCreate(Device,&Config,WDF_NO_OBJECT_ATTRIBUTES,&D->Interrupt);
  }
  if (!NT_SUCCESS(S)) { HmCloseSpb(D); return (NTSTATUS)T70_TRACE_RESULT(S); }
  return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

NTSTATUS HmRelease(WDFDEVICE Device,WDFCMRESLIST Resources) {
    T70_TRACE_ENTRY();
  DEVICE_CONTEXT *D=DeviceContext(Device); UNREFERENCED_PARAMETER(Resources);
  InterlockedExchange(&D->Active,0); InterlockedExchange(&D->ReadyValidated,0);
  WdfWorkItemFlush(D->Work);
  /* WDF deletes this PrepareHardware interrupt after release returns. */
  D->Interrupt=NULL;
  HmCloseSpb(D); D->Address=0; D->Speed=0; return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

static HM_STATUS HmSpbTransferTimed(DEVICE_CONTEXT *D,const unsigned char *WriteData,
                                    unsigned WriteLength,unsigned char *ReadData,
                                    unsigned ReadLength,LONGLONG Timeout) {
  SPB_TRANSFER_LIST_AND_ENTRIES(2) List={0};
  WDF_MEMORY_DESCRIPTOR Input; WDF_REQUEST_SEND_OPTIONS Options;
  ULONG_PTR Bytes=0; ULONG Count=ReadLength?2:1; NTSTATUS S;
  if (!D || !D->Spb || !WriteData || !WriteLength ||
      WriteLength>HM_BUS_WRITE_MAX_BODY+1 ||
      (ReadLength && !ReadData) || ReadLength>HM_BUS_READ_MAX_BYTES)
    return HmInvalid;
  SPB_TRANSFER_LIST_INIT(&List.List,Count);
  List.List.Transfers[0]=SPB_TRANSFER_LIST_ENTRY_INIT_SIMPLE(
    SpbTransferDirectionToDevice,0,(PUCHAR)WriteData,WriteLength);
  if (ReadLength) List.List.Transfers[1]=SPB_TRANSFER_LIST_ENTRY_INIT_SIMPLE(
    SpbTransferDirectionFromDevice,0,ReadData,ReadLength);
  WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&Input,&List,sizeof(List));
  WDF_REQUEST_SEND_OPTIONS_INIT(&Options,WDF_REQUEST_SEND_OPTION_TIMEOUT);
  WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&Options,Timeout);
  S=WdfIoTargetSendIoctlSynchronously(D->Spb,NULL,IOCTL_SPB_EXECUTE_SEQUENCE,
                                       &Input,NULL,&Options,&Bytes);
  if (!NT_SUCCESS(S) || Bytes!=(ULONG_PTR)(WriteLength+ReadLength))
    return HmIoError;
  return HmOk;
}

static HM_STATUS HmSpbTransfer(void *Context,const unsigned char *WriteData,
                               unsigned WriteLength,unsigned char *ReadData,
                               unsigned ReadLength) {
  return HmSpbTransferTimed(Context,WriteData,WriteLength,ReadData,ReadLength,
                            WDF_REL_TIMEOUT_IN_MS(50));
}

static void HmTransportDelay(void *Context,unsigned MinimumUs,unsigned MaximumUs) {
  LARGE_INTEGER Interval; UNREFERENCED_PARAMETER(Context); UNREFERENCED_PARAMETER(MaximumUs);
  Interval.QuadPart=-((LONGLONG)MinimumUs*10);
  (VOID)KeDelayExecutionThread(KernelMode,FALSE,&Interval);
}

/* The stock himax_mcu_tp_info_check reads these live fields separately
 * from the AP's DT selector. */
static HM_PEN_MODE HmReadPenMode(const HM_IO *Io) {
  UCHAR Value[4];
  HM_STATUS Status=HmRegisterRead(Io,HM_FW_STYLUS_ENABLE,Value,sizeof(Value));
  if (Status==HmOk && !Value[3]) return HmPenModeTouchOnly;
  if (Status==HmOk && Value[3]==1) {
    Status=HmRegisterRead(Io,HM_FW_STYLUS_FORMAT,Value,sizeof(Value));
    if (Status==HmOk && Value[2]==1 && Value[3]==HM_PEN_RATIO) return HmPenModeFormat2;
  }
  return (Status==HmIoError || Status==HmTimeout)?HmPenModeRetry:HmPenModeUnverified;
}

static void HmProbePenMode(DEVICE_CONTEXT *D,const HM_IO *Io) {
  D->PenMode=HmReadPenMode(Io);
  if (D->PenMode==HmPenModeRetry) {
    ULONGLONG Qpc;
    D->PenModeRetryAfter=KeQueryInterruptTimePrecise(&Qpc)+HM_PEN_RETRY_INTERVAL_100NS;
  }
}

typedef struct {
  DEVICE_CONTEXT *Device;
  ULONGLONG Deadline;
} HM_PEN_PROBE;

static HM_STATUS HmPenProbeTransfer(void *Context,const unsigned char *WriteData,
                                    unsigned WriteLength,unsigned char *ReadData,
                                    unsigned ReadLength) {
  HM_PEN_PROBE *Probe=(HM_PEN_PROBE *)Context;
  ULONGLONG Qpc,Now=KeQueryInterruptTimePrecise(&Qpc);
  HM_STATUS Status;
  if (Now>=Probe->Deadline) return HmTimeout;
  Status=HmSpbTransferTimed(Probe->Device,WriteData,WriteLength,ReadData,ReadLength,
                            -(LONGLONG)(Probe->Deadline-Now));
  if (Status!=HmOk) Probe->Deadline=0;
  return Status;
}

static void HmPenProbeDelay(void *Context,unsigned MinimumUs,unsigned MaximumUs) {
  UNREFERENCED_PARAMETER(Context);
  UNREFERENCED_PARAMETER(MinimumUs);
  UNREFERENCED_PARAMETER(MaximumUs);
}

/* A probe performed in an interrupt shares a short request-time budget.
 * Its adapter stops physical transfers on the first error. The next
 * event after the retry interval can start a new probe. */
static void HmRetryPenMode(DEVICE_CONTEXT *D) {
  ULONGLONG Qpc,Now=KeQueryInterruptTimePrecise(&Qpc);
  if (Now>=D->PenModeRetryAfter) {
    HM_PEN_PROBE Probe={D,Now+HM_PEN_RETRY_BUDGET_100NS};
    const HM_IO Io={&Probe,HmPenProbeTransfer,HmPenProbeDelay};
    HmProbePenMode(D,&Io);
  }
}

/* The finger status is returned separately from the pen status. Firmware
 * with stylus disabled uses the short report. For an unverified format,
 * read the existing full frame so touch can still use either checksum. */
static HM_STATUS HmReadEvent(DEVICE_CONTEXT *D,HM_FRAME *Frame,HM_PEN *Pen,HM_STATUS *PenStatus) {
  UCHAR Raw[EVENT_BYTES]; ULONG I,Sum=0,Length;
  HM_STATUS S;

  /* D0 takes its snapshot before interrupts are enabled. The passive
   * interrupt callbacks serialize subsequent register and event reads. */
  if (D->PenMode==HmPenModeRetry) HmRetryPenMode(D);
  Length=D->PenMode==HmPenModeTouchOnly?HM_REPORT_BYTES:EVENT_BYTES;
  S=HmBusRead(&D->HimaxIo,HM_EVENT_COMMAND,Raw,Length);
  *PenStatus=HmIoError;
  if (S!=HmOk) return S;
  if (Length==HM_REPORT_BYTES) {
    *PenStatus=HmUnsupported;
    return HmDecode(Raw,Length,HM_MAX_CONTACTS,HM_RAW_X_MAX,HM_RAW_Y_MAX,Frame);
  }
  S=HmDecodeEvent(Raw,Length,HM_MAX_CONTACTS,HM_RAW_X_MAX,HM_RAW_Y_MAX,Frame,Pen,PenStatus);
  if (S==HmOk) {
    for (I=0;I<HM_REPORT_BYTES;I++) Sum+=Raw[I];
    if (Sum&255U) InterlockedIncrement(&D->Diag.FramesWholeChecksum);
  }
  if (*PenStatus!=HmEmpty) RtlCopyMemory(D->Diag.LastTail,Raw+HM_REPORT_BYTES,HM_PEN_BYTES);
  if (D->PenMode!=HmPenModeFormat2) *PenStatus=HmUnsupported;
  return S;
}

BOOLEAN HmInterruptIsr(WDFINTERRUPT Interrupt,ULONG MessageId) {
  DEVICE_CONTEXT *D=DeviceContext(WdfInterruptGetDevice(Interrupt));
  HM_FRAME Frame={0}; HM_PEN Pen={0}; HM_STATUS S,PenStatus; LONG Calls;
  UNREFERENCED_PARAMETER(MessageId);
  Calls=InterlockedIncrement(&D->Diag.IsrCalls);
  if (!HmIsActive(D) || !D->Spb) goto Done;
  S=HmReadEvent(D,&Frame,&Pen,&PenStatus);
  HmDiagCountFrame(D,S);
  HmHandlePen(D,PenStatus,&Pen);
  if (S==HmOk) {
    InterlockedExchange(&D->FailureCount,0);
    InterlockedExchange(&D->PacketErrorCount,0);
    HmQueueFrame(D,&Frame);
    HmQueueWork(D);
  } else if (S==HmEmpty || S==HmChecksum || S==HmUnsupported || S==HmInvalid) {
    /* I2C bus succeeded: idle/all-zero, ESD, palm, or checksum packets are
       non-fatal on HX83132. Release stuck contacts after repeated bad packets
       without permanently disabling the touch IRQ. */
    InterlockedExchange(&D->FailureCount,0);
    if (InterlockedIncrement(&D->PacketErrorCount)>=HM_FAILURE_LIMIT) {
      InterlockedExchange(&D->PacketErrorCount,0);
      if (S!=HmEmpty || D->HidState.ActiveMask) {
        (VOID)HmRequestRelease(D);
        HmQueueWork(D);
      }
    }
  } else {
    HmRecordFailure(D);
    HmQueueWork(D);
  }
Done:
  /* PassiveHandling: this ISR runs at PASSIVE_LEVEL. */
  if (HmPowerOfTwo(Calls)) HmDiagWrite(D);
  return TRUE;
}

NTSTATUS HmInterruptEnable(WDFINTERRUPT Interrupt,WDFDEVICE Device) {
  DEVICE_CONTEXT *D=DeviceContext(Device);
  HM_FRAME Frame={0}; HM_PEN Pen={0}; HM_STATUS PenStatus; NTSTATUS S=STATUS_SUCCESS;
  UNREFERENCED_PARAMETER(Interrupt);
  InterlockedIncrement(&D->Diag.InterruptEnables);
  if (!HmIsActive(D) || InterlockedCompareExchange(&D->InterruptFaulted,0,0)) {
    S=STATUS_DEVICE_NOT_READY;
  /* Drain any frame latched before GpioClx unmasked falling-edge GPIO9 so an
     already-low IRQ line cannot deadlock edge-triggered EINT9. */
  } else if (D->Spb) {
    if (HmReadEvent(D,&Frame,&Pen,&PenStatus)==HmOk) {
      InterlockedIncrement(&D->Diag.EnableDrainFrames);
      HmQueueFrame(D,&Frame);
      HmQueueWork(D);
    }
    HmHandlePen(D,PenStatus,&Pen);
  }
  /* The enable callback of a passive interrupt runs at PASSIVE_LEVEL. */
  HmDiagWrite(D);
  return S;
}

NTSTATUS HmInterruptDisable(WDFINTERRUPT Interrupt,WDFDEVICE Device) {
  UNREFERENCED_PARAMETER(Interrupt); UNREFERENCED_PARAMETER(Device); return STATUS_SUCCESS;
}

static BOOLEAN HmReportEpochCurrent(DEVICE_CONTEXT *D,LONG Epoch) {
  return !InterlockedCompareExchange(&D->InterruptFaulted,0,0) &&
         !InterlockedCompareExchange(&D->ReleasePending,0,0) &&
         InterlockedCompareExchange(&D->FailureEpoch,0,0)==Epoch;
}

static NTSTATUS HmSubmitReport(DEVICE_CONTEXT *D,const HM_HID_REPORT *Candidate,
                               const HM_HID_STATE *CandidateState,BOOLEAN IsRelease,LONG Epoch) {
  NTSTATUS S;
  if (!IsRelease && !HmReportEpochCurrent(D,Epoch)) return STATUS_DEVICE_NOT_READY;
  if (InterlockedCompareExchange(&D->VhfReady,0,1)!=1) return STATUS_PENDING;
  if (!IsRelease && !HmReportEpochCurrent(D,Epoch)) {
    InterlockedCompareExchange(&D->VhfReady,1,0); return STATUS_DEVICE_NOT_READY;
  }
  D->Report=*Candidate;
  { ULONG64 Qpc; D->Report.ScanTime=(USHORT)((KeQueryInterruptTimePrecise(&Qpc)/1000ULL)&0xffffU); }
  if (!IsRelease && !HmReportEpochCurrent(D,Epoch)) {
    InterlockedCompareExchange(&D->VhfReady,1,0); return STATUS_DEVICE_NOT_READY;
  }
  D->Transfer.reportBuffer=(PUCHAR)&D->Report;
  D->Transfer.reportBufferLen=sizeof(D->Report); D->Transfer.reportId=1;
  S=VhfReadReportSubmit(D->Vhf,&D->Transfer);
  if (S==STATUS_SUCCESS) {
    InterlockedIncrement(&D->Diag.ReportsSubmitted);
    D->HidState=*CandidateState;
    if (IsRelease) {
      InterlockedCompareExchange(&D->ReleasePending,0,Epoch);
    } else {
      InterlockedExchange(&D->HasPendingFrame,0);
    }
    return STATUS_SUCCESS;
  }
  InterlockedIncrement(&D->Diag.SubmitFailures);
  InterlockedExchange(&D->Diag.LastSubmitStatus,S);
  /* A VHF-ready callback permits one submit attempt. Keep data pending and wait for a new callback. */
  return S;
}

/* Pen report 3. Pen and finger reports share the one-report VHF token; a
 * pen that leaves range is reported even after an interrupt fault. */
static NTSTATUS HmSubmitPenReport(DEVICE_CONTEXT *D,const HM_HID_PEN_REPORT *Candidate,
                                  const HM_PEN_STATE *Next) {
  NTSTATUS S;
  if (InterlockedCompareExchange(&D->VhfReady,0,1)!=1) return STATUS_PENDING;
  D->PenReport=*Candidate;
  D->PenTransfer.reportBuffer=(PUCHAR)&D->PenReport;
  D->PenTransfer.reportBufferLen=sizeof(D->PenReport);
  D->PenTransfer.reportId=HM_PEN_REPORT_ID;
  S=VhfReadReportSubmit(D->Vhf,&D->PenTransfer);
  if (S==STATUS_SUCCESS) {
    InterlockedIncrement(&D->Diag.PenReportsSubmitted);
    D->PenState=*Next;
    return S;
  }
  InterlockedIncrement(&D->Diag.SubmitFailures);
  InterlockedExchange(&D->Diag.LastSubmitStatus,S);
  return S;
}

/* Work item (PASSIVE_LEVEL): record the 1st, 2nd, 4th, ... accepted report. */
static VOID HmDiagSubmitted(DEVICE_CONTEXT *D) {
  if (HmPowerOfTwo(InterlockedCompareExchange(&D->Diag.ReportsSubmitted,0,0))) HmDiagWrite(D);
}
static VOID HmDiagPenSubmitted(DEVICE_CONTEXT *D) {
  if (HmPowerOfTwo(InterlockedCompareExchange(&D->Diag.PenReportsSubmitted,0,0))) HmDiagWrite(D);
}

void HmReadWork(WDFWORKITEM Work) {
  DEVICE_CONTEXT *D=DeviceContext(WdfWorkItemGetParentObject(Work));
  HM_FRAME Frame={0},Empty={0}; HM_PEN Pen;
  HM_HID_REPORT Candidate; HM_HID_STATE NextState; NTSTATUS S; LONG Epoch;
  HM_HID_PEN_REPORT PenCandidate; HM_PEN_STATE PenNext;
  BOOLEAN HasReadyWork,NeedsDisable,GotFrame,GotPen;
  if (!HmIsActive(D)) goto Done;
  for (;;) {
    if (!HmIsActive(D)) break;
    if (InterlockedCompareExchange(&D->InterruptFaulted,0,0)) {
      if (D->Interrupt && InterlockedCompareExchange(&D->InterruptDisabled,1,0)==0)
        (VOID)WdfInterruptDisable(D->Interrupt);
      InterlockedExchange(&D->HasPendingFrame,0); HmClearFrames(D);
      HmClearPen(D,D->PenState.InRange!=0);
    }
    if (InterlockedCompareExchange(&D->ReleasePending,0,0) &&
        InterlockedCompareExchange(&D->VhfReady,0,0)) {
      if (!HmBuildHidReport(&Empty,D->Orientation,&D->HidState,&Candidate,&NextState)) break;
      Epoch=InterlockedCompareExchange(&D->ReleasePending,0,0);
      /* Nothing is down, so there is nothing to lift. A report with Contact
       * Count 0 continues the previous frame (hybrid mode), so none is sent. */
      if (!Candidate.ContactCount) {
        InterlockedCompareExchange(&D->ReleasePending,0,Epoch); continue;
      }
      S=HmSubmitReport(D,&Candidate,&NextState,TRUE,Epoch);
      if (!NT_SUCCESS(S)) break;
      if (S==STATUS_SUCCESS) HmDiagSubmitted(D);
      continue;
    }
    /* Pen out of range after a fault or power transition. Samples read
     * before the request are void. */
    if (InterlockedCompareExchange(&D->PenLeavePending,0,0) &&
        InterlockedCompareExchange(&D->VhfReady,0,0)) {
      InterlockedExchange(&D->HasPendingPen,0);
      if (!HmBuildPenReport(NULL,D->Orientation,&D->PenState,&PenCandidate,&PenNext)) {
        InterlockedExchange(&D->PenLeavePending,0); continue;
      }
      S=HmSubmitPenReport(D,&PenCandidate,&PenNext);
      if (S==STATUS_SUCCESS) { InterlockedExchange(&D->PenLeavePending,0); HmDiagPenSubmitted(D); }
      if (!NT_SUCCESS(S)) break;
      continue;
    }
    if (InterlockedCompareExchange(&D->HasPendingFrame,0,0)) {
      if (!InterlockedCompareExchange(&D->VhfReady,0,0)) break;
      Frame=D->PendingFrame;
      if (!HmBuildHidReport(&Frame,D->Orientation,&D->HidState,&Candidate,&NextState)) {
        InterlockedExchange(&D->HasPendingFrame,0); HmRecordFailure(D); continue;
      }
      /* An all-up frame with nothing down changes nothing; see above. */
      if (!Candidate.ContactCount) { InterlockedExchange(&D->HasPendingFrame,0); continue; }
      Epoch=InterlockedCompareExchange(&D->FailureEpoch,0,0);
      S=HmSubmitReport(D,&Candidate,&NextState,FALSE,Epoch);
      if (!NT_SUCCESS(S)) break;
      if (S==STATUS_SUCCESS) HmDiagSubmitted(D);
      continue;
    }
    if (InterlockedCompareExchange(&D->HasPendingPen,0,0)) {
      if (!InterlockedCompareExchange(&D->VhfReady,0,0)) break;
      /* An absent pen that the host already has out of range builds nothing. */
      if (!HmBuildPenReport(&D->PendingPen,D->Orientation,&D->PenState,&PenCandidate,&PenNext)) {
        InterlockedExchange(&D->HasPendingPen,0); continue;
      }
      S=HmSubmitPenReport(D,&PenCandidate,&PenNext);
      if (S==STATUS_SUCCESS) { InterlockedExchange(&D->HasPendingPen,0); HmDiagPenSubmitted(D); }
      if (!NT_SUCCESS(S)) break;
      continue;
    }
    /* One finger frame and one pen sample per round, in read order. */
    GotFrame=HmDequeueFrame(D,&Frame);
    GotPen=!InterlockedCompareExchange(&D->PenLeavePending,0,0) && HmDequeuePen(D,&Pen);
    if (GotFrame) { D->PendingFrame=Frame; InterlockedExchange(&D->HasPendingFrame,1); }
    if (GotPen) { D->PendingPen=Pen; InterlockedExchange(&D->HasPendingPen,1); }
    if (!GotFrame && !GotPen) break;
  }
Done:
  InterlockedExchange(&D->WorkQueued,0);
  if (HmIsActive(D)) {
    NeedsDisable=InterlockedCompareExchange(&D->InterruptFaulted,0,0) &&
                 D->Interrupt &&
                 !InterlockedCompareExchange(&D->InterruptDisabled,0,0);
    HasReadyWork=InterlockedCompareExchange(&D->VhfReady,0,0) &&
                 (HmQueueHasFrames(D) ||
                  InterlockedCompareExchange(&D->ReleasePending,0,0) ||
                  InterlockedCompareExchange(&D->HasPendingFrame,0,0) ||
                  InterlockedCompareExchange(&D->PenLeavePending,0,0) ||
                  InterlockedCompareExchange(&D->HasPendingPen,0,0));
    if (NeedsDisable || HasReadyWork) HmQueueWork(D);
  }
}

/* Records how this D0 entry ended and writes the record (PASSIVE_LEVEL). */
static NTSTATUS HmD0EntryDone(DEVICE_CONTEXT *D,LONG Step,NTSTATUS StepStatus,NTSTATUS Result) {
  InterlockedExchange(&D->Diag.D0Step,Step);
  InterlockedExchange(&D->Diag.D0StepStatus,StepStatus);
  HmDiagWrite(D);
  return Result;
}

static HM_STATUS HmEnterRecorded(DEVICE_CONTEXT *D,HM_ENTRY_REASON Reason) {
  HM_STATUS Status=HmEnter(&D->HimaxIo,Reason);
  /* SenseOn can acknowledge writes even while the firmware stays idle. */
  if (Status==HmOk && Reason==HmEntryInitialHandoff)
    Status=HmEnter(&D->HimaxIo,HmEntryRetainedResume);
  InterlockedExchange(&D->Diag.LastEnterStatus,(LONG)Status);
  return Status;
}

NTSTATUS HmD0Entry(WDFDEVICE Device,WDF_POWER_DEVICE_STATE Previous) {
    T70_TRACE_POWER(Previous);
  DEVICE_CONTEXT *D=DeviceContext(Device); KIRQL OldIrql; NTSTATUS S;
  HM_STATUS HimaxStatus,PenStatus; HM_FRAME Frame={0}; HM_PEN Pen={0};
  UNREFERENCED_PARAMETER(Previous);
  InterlockedIncrement(&D->Diag.D0Entries);
  InterlockedExchange(&D->Diag.LastEnterStatus,-1);
  if (!D->Spb || !D->Interrupt || D->Address!=0x48 || D->Speed!=400000)
    return (NTSTATUS)T70_TRACE_RESULT(HmD0EntryDone(D,HM_D0_STEP_RESOURCES,STATUS_DEVICE_NOT_READY,STATUS_DEVICE_NOT_READY));
  if (HmIsActive(D))
    return (NTSTATUS)T70_TRACE_RESULT(HmD0EntryDone(D,HM_D0_STEP_ACTIVE,STATUS_INVALID_DEVICE_STATE,STATUS_INVALID_DEVICE_STATE));
  D->PenMode=HmPenModeUnverified;
  if (!D->InitialEntryCompleted) {
    /* HMXR is sampled for every failed initial attempt; it is never reused as
     * evidence after a successful D0 entry. */
    S=HmFirmwareReady(D);
    if (!NT_SUCCESS(S)) return (NTSTATUS)T70_TRACE_RESULT(HmD0EntryDone(D,HM_D0_STEP_FIRMWARE_READY,S,STATUS_DEVICE_NOT_READY));
    HimaxStatus=HmEnterRecorded(D,HmEntryInitialHandoff);
  } else {
    /* Check the pads, then verify the chip ID and running firmware over SPB.
     * The KMDF interrupt remains disabled until D0 entry succeeds. */
    S=HmResumeReady(D);
    if (!NT_SUCCESS(S)) return (NTSTATUS)T70_TRACE_RESULT(HmD0EntryDone(D,HM_D0_STEP_RESUME_READY,S,STATUS_DEVICE_NOT_READY));
    HimaxStatus=HmEnterRecorded(D,HmEntryRetainedResume);
    if (HimaxStatus!=HmOk) {
      /* Retry the stock no-reset SenseOn path. Its successful writes
       * do not attest that the firmware resumed. Verify the running
       * state again before enabling the snapshot or IRQ. */
      S=HmFirmwareReady(D);
      if (!NT_SUCCESS(S)) return (NTSTATUS)T70_TRACE_RESULT(HmD0EntryDone(D,HM_D0_STEP_FIRMWARE_READY,S,STATUS_DEVICE_NOT_READY));
      HimaxStatus=HmEnterRecorded(D,HmEntryInitialHandoff);
    }
  }
  if (HimaxStatus!=HmOk) {
    S=HimaxStatus==HmInvalid?STATUS_DEVICE_CONFIGURATION_ERROR:STATUS_DEVICE_NOT_READY;
    return (NTSTATUS)T70_TRACE_RESULT(HmD0EntryDone(D,HM_D0_STEP_ENTER,S,S));
  }
  HmProbePenMode(D,&D->HimaxIo);
  KeAcquireSpinLock(&D->FrameLock,&OldIrql);
  D->FrameHead=0; D->FrameCount=0;
  KeReleaseSpinLock(&D->FrameLock,OldIrql);
  InterlockedExchange(&D->HasPendingFrame,0);
  InterlockedExchange(&D->FailureCount,0);
  InterlockedExchange(&D->PacketErrorCount,0);
  InterlockedExchange(&D->InterruptFaulted,0); InterlockedExchange(&D->InterruptDisabled,0);
  if (D->HidState.ActiveMask) (VOID)HmRequestRelease(D);
  else InterlockedExchange(&D->ReleasePending,0);
  InterlockedExchange(&D->PenErrorCount,0);
  HmClearPen(D,D->PenState.InRange!=0);
  // The GPIO controller can clear an edge that arrived while interrupts were masked.
  // A failed idle snapshot is not an interrupt fault.
  if (HmReadEvent(D,&Frame,&Pen,&PenStatus)==HmOk) {
    InterlockedIncrement(&D->Diag.D0SnapshotFrames); HmQueueFrame(D,&Frame);
  }
  HmHandlePen(D,PenStatus,&Pen);
  InterlockedExchange(&D->ReadyValidated,1); InterlockedExchange(&D->Active,1);
  D->InitialEntryCompleted=TRUE;
  if (InterlockedCompareExchange(&D->VhfReady,0,0)) HmQueueWork(D);
  return (NTSTATUS)T70_TRACE_RESULT(HmD0EntryDone(D,HM_D0_STEP_DONE,STATUS_SUCCESS,STATUS_SUCCESS));
}

NTSTATUS HmD0Exit(WDFDEVICE Device,WDF_POWER_DEVICE_STATE Target) {
    T70_TRACE_POWER(Target);
  DEVICE_CONTEXT *D=DeviceContext(Device); KIRQL OldIrql; NTSTATUS S;
  HM_FRAME Empty={0}; HM_HID_REPORT Candidate; HM_HID_STATE NextState; LONG Epoch;
  HM_HID_PEN_REPORT PenCandidate; HM_PEN_STATE PenNext;
  UNREFERENCED_PARAMETER(Target);
  InterlockedIncrement(&D->Diag.D0Exits);
  InterlockedExchange(&D->Active,0); InterlockedExchange(&D->ReadyValidated,0);
  WdfWorkItemFlush(D->Work);
  KeAcquireSpinLock(&D->FrameLock,&OldIrql); D->FrameHead=0; D->FrameCount=0;
  KeReleaseSpinLock(&D->FrameLock,OldIrql);
  InterlockedExchange(&D->HasPendingFrame,0);
  if (D->HidState.ActiveMask) (VOID)HmRequestRelease(D);
  else InterlockedExchange(&D->ReleasePending,0);
  if (D->HidState.ActiveMask && InterlockedCompareExchange(&D->VhfReady,0,0) &&
      HmBuildHidReport(&Empty,D->Orientation,&D->HidState,&Candidate,&NextState)) {
    Epoch=InterlockedCompareExchange(&D->ReleasePending,0,0);
    S=HmSubmitReport(D,&Candidate,&NextState,TRUE,Epoch);
    UNREFERENCED_PARAMETER(S);
  }
  /* The pen leaves range too; without a token the next D0 entry reports it. */
  HmClearPen(D,D->PenState.InRange!=0);
  if (D->PenState.InRange && InterlockedCompareExchange(&D->VhfReady,0,0) &&
      HmBuildPenReport(NULL,D->Orientation,&D->PenState,&PenCandidate,&PenNext) &&
      HmSubmitPenReport(D,&PenCandidate,&PenNext)==STATUS_SUCCESS)
    InterlockedExchange(&D->PenLeavePending,0);
  HmDiagWrite(D);
  return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

/* May run at DISPATCH_LEVEL: count only, never write the record here. */
void HmVhfReady(PVOID Context) {
  DEVICE_CONTEXT *D=Context;
  InterlockedIncrement(&D->Diag.VhfReadyCallbacks);
  InterlockedExchange(&D->VhfReady,1);
  HmQueueWork(D);
}

void HmGetFeature(PVOID Context,VHFOPERATIONHANDLE Operation,PVOID OperationContext,
                  PHID_XFER_PACKET Packet) {
  NTSTATUS S=STATUS_INVALID_PARAMETER; UNREFERENCED_PARAMETER(Context);
  UNREFERENCED_PARAMETER(OperationContext);
  if (Packet && Packet->reportId==2 &&
      HmBuildMaxContactsFeature(Packet->reportBuffer,Packet->reportBufferLen))
    S=STATUS_SUCCESS;
  (VOID)VhfAsyncOperationComplete(Operation,S);
}

void HmCleanup(WDFOBJECT Object) {
  DEVICE_CONTEXT *D=DeviceContext((WDFDEVICE)Object);
  if (D->Vhf) { VhfDelete(D->Vhf,TRUE); D->Vhf=NULL; }
}

static const UNICODE_STRING HmOrientationValueName =
  RTL_CONSTANT_STRING(L"MtkOrientation");

/* The desktop scans the panel as 2240x1400 landscape while the digitizer keeps
 * the stock portrait frame. The landscape scan is the portrait frame rotated, so
 * the default maps raw Y to X and flips raw X into Y; the device hardware key
 * overrides it for units with a different mounting. */
static HM_ORIENTATION HmReadOrientation(DEVICE_CONTEXT *D) {
  WDFKEY Key; NTSTATUS S; ULONG Value;
  HM_ORIENTATION Orientation=HmOrientationLandscapeXYFlipY;
  S=WdfDeviceOpenRegistryKey(D->Device,PLUGPLAY_REGKEY_DEVICE,KEY_READ,
                             WDF_NO_OBJECT_ATTRIBUTES,&Key);
  if (NT_SUCCESS(S)) {
    S=WdfRegistryQueryULong(Key,&HmOrientationValueName,&Value);
    WdfRegistryClose(Key);
    if (NT_SUCCESS(S) && HmOrientationValid((HM_ORIENTATION)Value))
      Orientation=(HM_ORIENTATION)Value;
  }
  return Orientation;
}

NTSTATUS HmDeviceAdd(WDFDRIVER Driver,PWDFDEVICE_INIT Init) {
    T70_TRACE_ENTRY();
  WDF_PNPPOWER_EVENT_CALLBACKS Pnp; WDF_OBJECT_ATTRIBUTES A; WDFDEVICE Device;
  DEVICE_CONTEXT *D; WDF_WORKITEM_CONFIG WorkConfig;
  VHF_CONFIG VhfConfig; NTSTATUS S;
  UNREFERENCED_PARAMETER(Driver); WdfDeviceInitSetDeviceType(Init,FILE_DEVICE_UNKNOWN);
  WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&Pnp);
  Pnp.EvtDevicePrepareHardware=HmPrepare; Pnp.EvtDeviceReleaseHardware=HmRelease;
  Pnp.EvtDeviceD0Entry=HmD0Entry; Pnp.EvtDeviceD0Exit=HmD0Exit;
  WdfDeviceInitSetPnpPowerEventCallbacks(Init,&Pnp);
  WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&A,DEVICE_CONTEXT);
  A.EvtCleanupCallback=HmCleanup; A.ExecutionLevel=WdfExecutionLevelPassive;
  S=WdfDeviceCreate(&Init,&A,&Device); if (!NT_SUCCESS(S)) return (NTSTATUS)T70_TRACE_RESULT(S);
  D=DeviceContext(Device); D->Device=Device; KeInitializeSpinLock(&D->FrameLock);
  D->HimaxIo.Context=D; D->HimaxIo.Transfer=HmSpbTransfer;
  D->HimaxIo.Delay=HmTransportDelay;
  WDF_WORKITEM_CONFIG_INIT(&WorkConfig,HmReadWork);
  WDF_OBJECT_ATTRIBUTES_INIT(&A); A.ParentObject=Device;
  S=WdfWorkItemCreate(&WorkConfig,&A,&D->Work); if (!NT_SUCCESS(S)) return (NTSTATUS)T70_TRACE_RESULT(S);
  {
    const UCHAR *Descriptor; USHORT DescriptorLength;
    D->Orientation=HmReadOrientation(D);
    HmReportDescriptorFor(D->Orientation,&Descriptor,&DescriptorLength);
    VHF_CONFIG_INIT(&VhfConfig,WdfDeviceWdmGetDeviceObject(Device),
                    DescriptorLength,(PUCHAR)Descriptor);
  }
  VhfConfig.VendorID=0x484d; VhfConfig.ProductID=0x8313; VhfConfig.VersionNumber=0x0001;
  VhfConfig.VhfClientContext=D; VhfConfig.EvtVhfReadyForNextReadReport=HmVhfReady;
  VhfConfig.EvtVhfAsyncOperationGetFeature=HmGetFeature;
  S=VhfCreate(&VhfConfig,&D->Vhf); if (!NT_SUCCESS(S)) return (NTSTATUS)T70_TRACE_RESULT(S);
  return (NTSTATUS)T70_TRACE_RESULT(VhfStart(D->Vhf));
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject,PUNICODE_STRING RegistryPath) {
    T70_TRACE_ENTRY();
  WDF_DRIVER_CONFIG Config; WDF_OBJECT_ATTRIBUTES Attributes;
  WDF_DRIVER_CONFIG_INIT(&Config,HmDeviceAdd); WDF_OBJECT_ATTRIBUTES_INIT(&Attributes);
  return (NTSTATUS)T70_TRACE_RESULT(WdfDriverCreate(DriverObject,RegistryPath,&Attributes,&Config,WDF_NO_HANDLE));
}

#undef T70_TRACE_DRIVER
